#include "provider/test_provider.hpp"
#include "support/test_support.hpp"
#include "cli/args.hpp"
#include "config/config.hpp"
#include "json/json.hpp"
#include "provider/names.hpp"
#include "provider/model_selection.hpp"
#include "provider/provider.hpp"
#include "provider/image.hpp"
#include "provider/video.hpp"
#include "config/video_catalog.hpp"
#include "config/image_catalog.hpp"
#include "input/input.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace ainiux::test::provider {

namespace {

using ainiux::test::check;
using ainiux::test::read_fixture;

ainiux::json::Value serialized_request_json(ainiux::provider::RequestContext context) {
    context.options.model = context.options.model.empty() ? "mock-model" : context.options.model;
    context.options.stream = false;
    const std::string request =
        ainiux::provider::serialize_request(context, {{"user", "hello"}});
    ainiux::json::ParseResult parsed = ainiux::json::parse(request);
    check(parsed.error.ok(), "provider request serialization returns valid JSON");
    return std::move(parsed.value);
}

const ainiux::json::Value* field(const ainiux::json::Value& value, const std::string& name) {
    return value.get(name);
}

const ainiux::json::Value* field(const ainiux::json::Value* value, const std::string& name) {
    return value == nullptr ? nullptr : value->get(name);
}

void check_string_field(const ainiux::json::Value& value,
                        const std::string& name,
                        const std::string& expected,
                        const std::string& message) {
    const ainiux::json::Value* actual = field(value, name);
    check(actual != nullptr && actual->is_string() && actual->string == expected, message);
}

void check_string_field(const ainiux::json::Value* value,
                        const std::string& name,
                        const std::string& expected,
                        const std::string& message) {
    const ainiux::json::Value* actual = field(value, name);
    check(actual != nullptr && actual->is_string() && actual->string == expected, message);
}

void check_number_field(const ainiux::json::Value& value,
                        const std::string& name,
                        double expected,
                        const std::string& message) {
    const ainiux::json::Value* actual = field(value, name);
    check(actual != nullptr && actual->type == ainiux::json::Value::Type::Number &&
              actual->number == expected,
          message);
}

void check_number_field(const ainiux::json::Value* value,
                        const std::string& name,
                        double expected,
                        const std::string& message) {
    const ainiux::json::Value* actual = field(value, name);
    check(actual != nullptr && actual->type == ainiux::json::Value::Type::Number &&
              actual->number == expected,
          message);
}

void check_bool_field(const ainiux::json::Value& value,
                      const std::string& name,
                      bool expected,
                      const std::string& message) {
    const ainiux::json::Value* actual = field(value, name);
    check(actual != nullptr && actual->type == ainiux::json::Value::Type::Bool &&
              actual->boolean == expected,
          message);
}

void check_bool_field(const ainiux::json::Value* value,
                      const std::string& name,
                      bool expected,
                      const std::string& message) {
    const ainiux::json::Value* actual = field(value, name);
    check(actual != nullptr && actual->type == ainiux::json::Value::Type::Bool &&
              actual->boolean == expected,
          message);
}

#if defined(_WIN32)
using TestSocket = SOCKET;
constexpr TestSocket kInvalidTestSocket = INVALID_SOCKET;
void close_test_socket(TestSocket socket) { closesocket(socket); }
class WinsockGuard {
   public:
    WinsockGuard() { WSADATA data{}; ready_ = WSAStartup(MAKEWORD(2, 2), &data) == 0; }
    ~WinsockGuard() { if (ready_) WSACleanup(); }
    bool ready() const { return ready_; }
   private:
    bool ready_ = false;
};
#else
using TestSocket = int;
constexpr TestSocket kInvalidTestSocket = -1;
void close_test_socket(TestSocket socket) { close(socket); }
#endif

class UniqueFd {
   public:
    explicit UniqueFd(TestSocket fd = kInvalidTestSocket) : fd_(fd) {}
    ~UniqueFd() { reset(); }
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;

    TestSocket get() const { return fd_; }
    TestSocket release() {
        const TestSocket fd = fd_;
        fd_ = kInvalidTestSocket;
        return fd;
    }
    void reset(TestSocket next = kInvalidTestSocket) {
        if (fd_ != kInvalidTestSocket) {
            close_test_socket(fd_);
        }
        fd_ = next;
    }

   private:
    TestSocket fd_ = kInvalidTestSocket;
};

bool send_all(TestSocket fd, const std::string& data) {
    size_t offset = 0;
    while (offset < data.size()) {
#ifdef MSG_NOSIGNAL
        const int flags = MSG_NOSIGNAL;
#else
        const int flags = 0;
#endif
        const int written = send(fd, data.data() + offset,
                                 static_cast<int>(data.size() - offset), flags);
        if (written <= 0) {
            return false;
        }
        offset += static_cast<size_t>(written);
    }
    return true;
}

ainiux::Error run_stream_from_body(const std::string& body,
                                   ainiux::provider::ApiKind api_kind,
                                   ainiux::provider::ChatResult& result,
                                   std::string& streamed) {
#if defined(_WIN32)
    WinsockGuard winsock;
    if (!winsock.ready())
        return {ainiux::ErrorCode::Internal, "could not initialize Winsock"};
#endif
    UniqueFd listen_fd(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (listen_fd.get() == kInvalidTestSocket) {
        return {ainiux::ErrorCode::Internal, "could not create test server socket"};
    }
    const int yes = 1;
    if (setsockopt(listen_fd.get(), SOL_SOCKET, SO_REUSEADDR,
                   reinterpret_cast<const char*>(&yes), sizeof(yes)) != 0) {
        return {ainiux::ErrorCode::Internal, "could not configure test server socket reuse"};
    }
#if defined(_WIN32)
    const DWORD timeout = 5000;
#else
    timeval timeout{};
    timeout.tv_sec = 5;
#endif
    if (setsockopt(listen_fd.get(), SOL_SOCKET, SO_RCVTIMEO,
                   reinterpret_cast<const char*>(&timeout), sizeof(timeout)) != 0) {
        return {ainiux::ErrorCode::Internal, "could not configure test server socket timeout"};
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (bind(listen_fd.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        return {ainiux::ErrorCode::Internal, "could not bind test server socket"};
    }
    if (listen(listen_fd.get(), 1) != 0) {
        return {ainiux::ErrorCode::Internal, "could not listen on test server socket"};
    }
#if defined(_WIN32)
    int length = sizeof(address);
#else
    socklen_t length = sizeof(address);
#endif
    if (getsockname(listen_fd.get(), reinterpret_cast<sockaddr*>(&address), &length) != 0) {
        return {ainiux::ErrorCode::Internal, "could not inspect test server socket"};
    }
    const int port = ntohs(address.sin_port);
    const TestSocket server_fd = listen_fd.release();
    std::thread server([server_fd, body]() {
        UniqueFd scoped_listen(server_fd);
        UniqueFd client(accept(scoped_listen.get(), nullptr, nullptr));
        if (client.get() == kInvalidTestSocket) {
            return;
        }
        char request_buffer[1024] = {};
        if (recv(client.get(), request_buffer, sizeof(request_buffer), 0) < 0) {
            return;
        }
        const std::string response =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Connection: close\r\n"
            "\r\n" +
            body;
        (void)send_all(client.get(), response);
    });

    ainiux::provider::RequestContext context;
    context.profile.name = "custom_openai_chat";
    context.profile.capabilities.chat_completions = true;
    context.profile.capabilities.responses_api = true;
    context.options.model = "mock-model";
    context.options.stream = true;
    context.options.connect_timeout_seconds = 2;
    context.options.timeout_seconds = 5;
    context.chat_url = "http://127.0.0.1:" + std::to_string(port) + "/v1/chat/completions";
    context.responses_url = "http://127.0.0.1:" + std::to_string(port) + "/v1/responses";
    context.api_kind = api_kind;

    ainiux::Error err = ainiux::provider::send_chat_messages(
        context,
        {{"user", "hello"}},
        [&](const std::string& delta) {
            streamed += delta;
            return ainiux::ok_error();
        },
        result);
    server.join();
    return err;
}

ainiux::Error run_chat_stream_from_body(const std::string& body,
                                        ainiux::provider::ChatResult& result,
                                        std::string& streamed) {
    return run_stream_from_body(body, ainiux::provider::ApiKind::ChatCompletions, result, streamed);
}

ainiux::Error run_responses_stream_from_body(const std::string& body,
                                             ainiux::provider::ChatResult& result,
                                             std::string& streamed) {
    return run_stream_from_body(body, ainiux::provider::ApiKind::Responses, result, streamed);
}

struct ToolStreamCallbacks {
    int waiting = 0;
    int working = 0;
    int request_events = 0;
    int response_events = 0;
    std::string content;
    std::string reasoning;
};

ainiux::Error run_tool_stream_from_body(const std::string& body,
                                        ainiux::provider::ToolRoundResult& result,
                                        ToolStreamCallbacks& callbacks) {
#if defined(_WIN32)
    WinsockGuard winsock;
    if (!winsock.ready())
        return {ainiux::ErrorCode::Internal, "could not initialize Winsock"};
#endif
    UniqueFd listen_fd(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (listen_fd.get() == kInvalidTestSocket) {
        return {ainiux::ErrorCode::Internal, "could not create test server socket"};
    }
    const int yes = 1;
    if (setsockopt(listen_fd.get(), SOL_SOCKET, SO_REUSEADDR,
                   reinterpret_cast<const char*>(&yes), sizeof(yes)) != 0) {
        return {ainiux::ErrorCode::Internal, "could not configure test server socket reuse"};
    }
#if defined(_WIN32)
    const DWORD timeout = 5000;
#else
    timeval timeout{};
    timeout.tv_sec = 5;
#endif
    if (setsockopt(listen_fd.get(), SOL_SOCKET, SO_RCVTIMEO,
                   reinterpret_cast<const char*>(&timeout), sizeof(timeout)) != 0) {
        return {ainiux::ErrorCode::Internal, "could not configure test server socket timeout"};
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (bind(listen_fd.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        return {ainiux::ErrorCode::Internal, "could not bind test server socket"};
    }
    if (listen(listen_fd.get(), 1) != 0) {
        return {ainiux::ErrorCode::Internal, "could not listen on test server socket"};
    }
#if defined(_WIN32)
    int length = sizeof(address);
#else
    socklen_t length = sizeof(address);
#endif
    if (getsockname(listen_fd.get(), reinterpret_cast<sockaddr*>(&address), &length) != 0) {
        return {ainiux::ErrorCode::Internal, "could not inspect test server socket"};
    }
    const int port = ntohs(address.sin_port);
    const TestSocket server_fd = listen_fd.release();
    std::thread server([server_fd, body]() {
        UniqueFd scoped_listen(server_fd);
        UniqueFd client(accept(scoped_listen.get(), nullptr, nullptr));
        if (client.get() == kInvalidTestSocket) {
            return;
        }
        char request_buffer[1024] = {};
        if (recv(client.get(), request_buffer, sizeof(request_buffer), 0) < 0) {
            return;
        }
        const std::string response =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Connection: close\r\n"
            "\r\n" +
            body;
        (void)send_all(client.get(), response);
    });

    ainiux::provider::RequestContext context;
    context.profile.name = "custom_openai_chat";
    context.profile.capabilities.chat_completions = true;
    context.profile.capabilities.tool_calls = true;
    context.options.model = "mock-model";
    context.options.stream = true;
    context.options.connect_timeout_seconds = 2;
    context.options.timeout_seconds = 5;
    context.chat_url = "http://127.0.0.1:" + std::to_string(port) + "/v1/chat/completions";
    context.api_kind = ainiux::provider::ApiKind::ChatCompletions;

    ainiux::provider::ToolConversation conversation;
    conversation.messages = {{"user", "hello"}};
    const std::vector<ainiux::provider::FunctionDefinition> tools = {
        {"read_file", "Read a file", R"({"type":"object","properties":{}})"}};
    ainiux::provider::ToolRoundObserver observer;
    observer.on_request = [&](const ainiux::provider::ToolRoundContext&, const std::string&,
                              const std::vector<std::string>&, const std::string&,
                              const ainiux::Error&) { ++callbacks.request_events; };
    observer.on_response = [&](const ainiux::provider::ToolRoundContext&,
                               const ainiux::http::Response&,
                               const ainiux::provider::ToolRoundResult&,
                               const ainiux::Error&) { ++callbacks.response_events; };
    ainiux::Error err = ainiux::provider::send_tool_round(
        context, conversation, tools, result, {}, &observer, {},
        [&](const std::string& delta) {
            callbacks.reasoning += delta;
            return ainiux::ok_error();
        },
        [&]() {
            ++callbacks.working;
            return ainiux::ok_error();
        },
        [&](const std::string& delta) {
            callbacks.content += delta;
            return ainiux::ok_error();
        },
        [&]() {
            ++callbacks.waiting;
            return ainiux::ok_error();
        });
    server.join();
    return err;
}

ainiux::Error run_chat_http_status_response(long status,
                                            const std::string& reason,
                                            const std::string& content_type,
                                            const std::string& body) {
#if defined(_WIN32)
    WinsockGuard winsock;
    if (!winsock.ready())
        return {ainiux::ErrorCode::Internal, "could not initialize Winsock"};
#endif
    UniqueFd listen_fd(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (listen_fd.get() == kInvalidTestSocket) {
        return {ainiux::ErrorCode::Internal, "could not create test server socket"};
    }
    const int yes = 1;
    if (setsockopt(listen_fd.get(), SOL_SOCKET, SO_REUSEADDR,
                   reinterpret_cast<const char*>(&yes), sizeof(yes)) != 0) {
        return {ainiux::ErrorCode::Internal, "could not configure test server socket reuse"};
    }
#if defined(_WIN32)
    const DWORD timeout = 5000;
#else
    timeval timeout{};
    timeout.tv_sec = 5;
#endif
    if (setsockopt(listen_fd.get(), SOL_SOCKET, SO_RCVTIMEO,
                   reinterpret_cast<const char*>(&timeout), sizeof(timeout)) != 0) {
        return {ainiux::ErrorCode::Internal, "could not configure test server socket timeout"};
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (bind(listen_fd.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        return {ainiux::ErrorCode::Internal, "could not bind test server socket"};
    }
    if (listen(listen_fd.get(), 1) != 0) {
        return {ainiux::ErrorCode::Internal, "could not listen on test server socket"};
    }
#if defined(_WIN32)
    int length = sizeof(address);
#else
    socklen_t length = sizeof(address);
#endif
    if (getsockname(listen_fd.get(), reinterpret_cast<sockaddr*>(&address), &length) != 0) {
        return {ainiux::ErrorCode::Internal, "could not inspect test server socket"};
    }
    const int port = ntohs(address.sin_port);
    const TestSocket server_fd = listen_fd.release();
    std::thread server([server_fd, status, reason, content_type, body]() {
        UniqueFd scoped_listen(server_fd);
        UniqueFd client(accept(scoped_listen.get(), nullptr, nullptr));
        if (client.get() == kInvalidTestSocket) {
            return;
        }
        char request_buffer[4096] = {};
        if (recv(client.get(), request_buffer, sizeof(request_buffer), 0) < 0) {
            return;
        }
        const std::string response =
            "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n"
            "Content-Type: " + content_type + "\r\n"
            "Content-Length: " + std::to_string(body.size()) + "\r\n"
            "Connection: close\r\n"
            "\r\n" +
            body;
        (void)send_all(client.get(), response);
    });

    ainiux::provider::RequestContext context;
    context.profile.name = "custom_openai_chat";
    context.profile.capabilities.chat_completions = true;
    context.options.model = "mock-model";
    context.options.stream = false;
    context.options.connect_timeout_seconds = 2;
    context.options.timeout_seconds = 5;
    context.chat_url = "http://127.0.0.1:" + std::to_string(port) + "/v1/chat/completions";

    ainiux::provider::ChatResult result;
    ainiux::Error err = ainiux::provider::send_chat_messages(
        context,
        {{"user", "hello"}},
        [](const std::string&) { return ainiux::ok_error(); },
        result);
    server.join();
    return err;
}

void test_http_status_errors_are_friendly() {
    const ainiux::Error err = run_chat_http_status_response(
        429,
        "Too Many Requests",
        "application/json",
        R"({"error":{"message":"Rate limit exceeded for mock-model"}})");
    check(!err.ok(), "provider HTTP status failure returns an error");
    check(err.code == ainiux::ErrorCode::RateLimit, "HTTP 429 maps to rate-limit error code");
    check(err.message.find("HTTP 429: Too many requests.") != std::string::npos,
          "HTTP 429 error starts with a friendly explanation");
    check(err.message.find("Perhaps you have used your daily limits?") != std::string::npos,
          "HTTP 429 error suggests quota exhaustion");
    check(err.message.find("Provider message: Rate limit exceeded for mock-model") != std::string::npos,
          "HTTP error includes concise provider message when available");
    check(err.message.find(R"({"error")") == std::string::npos,
          "HTTP error does not expose raw JSON error dumps");
}

void test_openrouter_nested_provider_errors_are_unwrapped() {
    // OpenRouter wraps Gemini/Google schema failures as error.metadata.raw JSON.
    const std::string body =
        R"({"error":{"message":"Provider returned error","code":400,"metadata":{"raw":"{\"error\":{\"code\":400,\"message\":\"* properties[ops].items: missing field.\\n\",\"status\":\"INVALID_ARGUMENT\"}}","provider_name":"Google AI Studio"}}})";
    const ainiux::Error err =
        run_chat_http_status_response(400, "Bad Request", "application/json", body);
    check(!err.ok(), "OpenRouter nested 400 returns an error");
    check(err.message.find("Google AI Studio") != std::string::npos,
          "nested error names the upstream provider");
    check(err.message.find("properties[ops].items: missing field") != std::string::npos,
          "nested error surfaces the real Gemini schema message: " + err.message);
    check(err.message.find("Provider returned error") == std::string::npos ||
              err.message.find("properties[ops].items") != std::string::npos,
          "nested detail is preferred over the generic OpenRouter shell message");
}

void test_chat_sse_accepts_cr_only_event_boundaries() {
    const std::string body =
        "data: {\"choices\":[{\"delta\":{\"content\":\"Hello\"}}]}\r\r"
        "data: {\"choices\":[{\"delta\":{\"content\":\" world\"}}]}\r\r"
        "data: [DONE]\r\r";
    ainiux::provider::ChatResult result;
    std::string streamed;
    const ainiux::Error err = run_chat_stream_from_body(body, result, streamed);
    check(err.ok(), "chat SSE parser accepts CR-only event boundaries");
    check(result.content == "Hello world", "CR-only SSE stream accumulates chat deltas");
    check(streamed == "Hello world", "CR-only SSE stream forwards chat deltas");
}

void test_chat_sse_streaming_reasoning_content() {
    const std::string body =
        "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"internal\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\" trace\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\"Visible answer\"}}]}\n\n"
        "data: [DONE]\n\n";
    ainiux::provider::ChatResult result;
    std::string streamed;
    const ainiux::Error err = run_chat_stream_from_body(body, result, streamed);
    check(err.ok(), "chat SSE parser streams reasoning_content deltas");
    check(result.content == "<think>internal trace</think>\n\nVisible answer",
          "reasoning_content stream wraps thinking before visible content");
    check(streamed == result.content, "reasoning_content stream forwards wrapped output");
}

void test_chat_sse_openrouter_reasoning_details_text() {
    const std::string body =
        "data: {\"choices\":[{\"delta\":{\"reasoning_details\":[{\"type\":\"reasoning.text\",\"text\":\"Let\"}]}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"reasoning_details\":[{\"type\":\"reasoning.text\",\"text\":\" me\"}]}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"reasoning_details\":[{\"type\":\"reasoning.text\",\"text\":\" think\"}]}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\"Answer\"}}]}\n\n"
        "data: [DONE]\n\n";
    ainiux::provider::ChatResult result;
    std::string streamed;
    const ainiux::Error err = run_chat_stream_from_body(body, result, streamed);
    check(err.ok(), "chat SSE parser streams OpenRouter reasoning.text details");
    check(result.content == "<think>Let me think</think>\n\nAnswer",
          "OpenRouter reasoning.text chunks concatenate without extra newlines");
}

void test_chat_sse_openrouter_reasoning_not_duplicated_with_details() {
    const std::string body =
        "data: {\"choices\":[{\"delta\":{\"reasoning\":\"shared\",\"reasoning_details\":[{\"type\":\"reasoning.text\",\"text\":\"shared\"}]}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\"Done\"}}]}\n\n"
        "data: [DONE]\n\n";
    ainiux::provider::ChatResult result;
    std::string streamed;
    const ainiux::Error err = run_chat_stream_from_body(body, result, streamed);
    check(err.ok(), "chat SSE parser accepts OpenRouter reasoning and reasoning_details together");
    check(result.content == "<think>shared</think>\n\nDone",
          "OpenRouter reasoning string is preferred over duplicate reasoning_details text");
}

void test_chat_sse_openrouter_reasoning_summary_and_text() {
    const std::string body =
        "data: {\"choices\":[{\"delta\":{\"reasoning_details\":["
        "{\"type\":\"reasoning.summary\",\"summary\":\"High level\"},"
        "{\"type\":\"reasoning.text\",\"text\":\"Detailed trace\"}"
        "]}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\"Final\"}}]}\n\n"
        "data: [DONE]\n\n";
    ainiux::provider::ChatResult result;
    std::string streamed;
    const ainiux::Error err = run_chat_stream_from_body(body, result, streamed);
    check(err.ok(), "chat SSE parser accepts OpenRouter summary and text reasoning details");
    check(result.content == "<think>High level\nDetailed trace</think>\n\nFinal",
          "OpenRouter reasoning.summary and reasoning.text are separated by a newline");
}

void test_chat_sse_reasoning_normalizes_crlf() {
    const std::string body =
        "data: {\"choices\":[{\"delta\":{\"reasoning\":\"line1\\r\\nline2\\rmore\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\"OK\"}}]}\n\n"
        "data: [DONE]\n\n";
    ainiux::provider::ChatResult result;
    std::string streamed;
    const ainiux::Error err = run_chat_stream_from_body(body, result, streamed);
    check(err.ok(), "chat SSE parser normalizes reasoning newlines");
    check(result.content == "<think>line1\nline2\nmore</think>\n\nOK",
          "reasoning text normalizes CRLF and lone CR to LF");
    check(streamed == result.content, "normalized reasoning is forwarded to stream consumers");
}

void test_chat_sse_accepts_batched_json_data_lines() {
    const std::string body =
        "data: {\"choices\":[{\"delta\":{\"content\":\"Hello\"}}]}\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\" world\"}}]}\n"
        "\n"
        "data: [DONE]\n\n";
    ainiux::provider::ChatResult result;
    std::string streamed;
    const ainiux::Error err = run_chat_stream_from_body(body, result, streamed);
    check(err.ok(), "chat SSE parser accepts batched JSON data lines");
    check(result.content == "Hello world", "batched JSON data lines accumulate chat deltas");
    check(streamed == "Hello world", "batched JSON data lines forward chat deltas");
}

void test_chat_sse_accepts_concatenated_json_payloads() {
    const std::string body =
        "data: {\"choices\":[{\"delta\":{\"content\":\"Hello\"}}]}{\"choices\":[{\"delta\":{\"content\":\" world\"}}]}\n\n"
        "data: [DONE]\n\n";
    ainiux::provider::ChatResult result;
    std::string streamed;
    const ainiux::Error err = run_chat_stream_from_body(body, result, streamed);
    check(err.ok(), "chat SSE parser accepts concatenated JSON payloads");
    check(result.content == "Hello world", "concatenated JSON payloads accumulate chat deltas");
    check(streamed == "Hello world", "concatenated JSON payloads forward chat deltas");
}

void test_chat_sse_accepts_concatenated_reasoning_payloads() {
    const std::string body =
        "data: {\"choices\":[{\"delta\":{\"reasoning\":\"1+1 is addition.\"}}]}"
        "{\"choices\":[{\"delta\":{\"content\":\"2\"}}]}\n\n"
        "data: [DONE]\n\n";
    ainiux::provider::ChatResult result;
    std::string streamed;
    const ainiux::Error err = run_chat_stream_from_body(body, result, streamed);
    check(err.ok(), "chat SSE parser accepts concatenated reasoning JSON payloads");
    check(result.content == "<think>1+1 is addition.</think>\n\n2",
          "concatenated reasoning payloads preserve thinking and visible content");
    check(streamed == result.content, "concatenated reasoning payloads forward wrapped thinking output");
}

void test_chat_sse_accepts_concatenated_payloads_with_leaked_data_prefixes() {
    const std::string body =
        "data: {\"choices\":[{\"delta\":{\"reasoning\":\"thinking\"}}]}"
        "data: {\"choices\":[{\"delta\":{\"content\":\"done\"}}]}\n\n"
        "data: [DONE]\n\n";
    ainiux::provider::ChatResult result;
    std::string streamed;
    const ainiux::Error err = run_chat_stream_from_body(body, result, streamed);
    check(err.ok(), "chat SSE parser accepts concatenated payloads with leaked data prefixes");
    check(result.content == "<think>thinking</think>\n\ndone",
          "leaked data-prefix payloads preserve reasoning and content");
}

void test_chat_sse_accepts_concatenated_payloads_with_sse_metadata_prefixes() {
    const std::string body =
        "data: {\"choices\":[{\"delta\":{\"content\":\"Hello\"}}]}"
        "event: message\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\" world\"}}]}\n\n"
        "data: [DONE]\n\n";
    ainiux::provider::ChatResult result;
    std::string streamed;
    const ainiux::Error err = run_chat_stream_from_body(body, result, streamed);
    check(err.ok(), "chat SSE parser accepts concatenated payloads with leaked SSE metadata");
    check(result.content == "Hello world", "leaked SSE metadata payloads accumulate content");
}

void test_chat_sse_concatenated_payload_split_ignores_content_braces() {
    const std::string body =
        "data: {\"choices\":[{\"delta\":{\"content\":\"answer with {braces} and [brackets]\"}}]}"
        "{\"choices\":[{\"delta\":{\"content\":\" done\"}}]}\n\n"
        "data: [DONE]\n\n";
    ainiux::provider::ChatResult result;
    std::string streamed;
    const ainiux::Error err = run_chat_stream_from_body(body, result, streamed);
    check(err.ok(), "chat SSE concatenated payload split ignores braces inside content strings");
    check(result.content == "answer with {braces} and [brackets] done",
          "content braces are preserved while concatenated payloads are split");
}

void test_chat_sse_accepts_json_payload_immediately_followed_by_done() {
    const std::string body =
        "data: {\"choices\":[{\"delta\":{\"content\":\"2\"}}]}[DONE]ignored-after-done\n\n";
    ainiux::provider::ChatResult result;
    std::string streamed;
    const ainiux::Error err = run_chat_stream_from_body(body, result, streamed);
    check(err.ok(), "chat SSE parser accepts JSON payload immediately followed by DONE");
    check(result.content == "2", "JSON plus DONE payload accumulates content");
    check(streamed == "2", "JSON plus DONE payload forwards content");
}

void test_responses_sse_accepts_concatenated_json_payloads() {
    const std::string body =
        "data: {\"type\":\"response.output_text.delta\",\"delta\":\"Hello\"}"
        "{\"type\":\"response.output_text.delta\",\"delta\":\" world\"}"
        "{\"type\":\"response.completed\",\"response\":{\"model\":\"mock-model\",\"usage\":{\"input_tokens\":1,\"output_tokens\":2,\"total_tokens\":3}}}\n\n";
    ainiux::provider::ChatResult result;
    std::string streamed;
    const ainiux::Error err = run_responses_stream_from_body(body, result, streamed);
    check(err.ok(), "Responses SSE parser accepts concatenated JSON payloads");
    check(result.content == "Hello world", "concatenated Responses payloads accumulate deltas");
    check(streamed == "Hello world", "concatenated Responses payloads forward deltas");
    check(result.total_tokens == 3, "concatenated Responses payloads preserve completion metadata");
}

void test_empty_provider_streams_are_rejected() {
    ainiux::provider::ChatResult chat_result;
    std::string chat_streamed;
    const ainiux::Error chat_error =
        run_chat_stream_from_body("", chat_result, chat_streamed);
    check(!chat_error.ok() && chat_error.code == ainiux::ErrorCode::ProviderSchema &&
              chat_error.message.find("did not contain assistant content") != std::string::npos,
          "empty Chat Completions stream is rejected");

    ainiux::provider::ChatResult responses_result;
    std::string responses_streamed;
    const ainiux::Error responses_error =
        run_responses_stream_from_body("", responses_result, responses_streamed);
    check(!responses_error.ok() && responses_error.code == ainiux::ErrorCode::ProviderSchema &&
              responses_error.message.find("did not contain output text") != std::string::npos,
          "empty Responses API stream is rejected");
}

void test_explicit_chat_url_does_not_require_base_when_model_set() {
    const char* argv[] = {"ainiux", "--chat-url", "https://example.test/custom/chat", "-m", "model", "-p", "hello", "--header", "Authorization: Bearer test"};
    ainiux::cli::ParseResult parsed = ainiux::cli::parse_args(9, const_cast<char**>(argv));
    check(parsed.error.ok(), "explicit chat URL args parse");
    ainiux::provider::ContextResult ctx = ainiux::provider::build_context(parsed.options);
    check(ctx.error.ok(), "explicit chat URL context builds without base URL when model is set");
    check(ctx.context.chat_url == "https://example.test/custom/chat", "explicit chat URL is preserved");
}

void test_image_capability_detection() {
    ainiux::provider::RequestContext context;
    context.api_kind = ainiux::provider::ApiKind::ChatCompletions;
    context.profile.name = "custom_openai_chat";
    context.profile.capabilities.images = true;
    context.options.model = "Qwen3.5-35B-A3B";
    check(ainiux::provider::detected_capabilities_for(context).images,
          "Qwen3.5 model is detected as image capable");
    check(ainiux::provider::validate_image_input(context).ok(),
          "detected vision model accepts image input");

    context.options.model = "unknown-text-model";
    check(!ainiux::provider::validate_image_input(context).ok(),
          "unknown model requires an explicit image capability decision");
    context.options.image_capability = "allow";
    check(ainiux::provider::validate_image_input(context).ok(),
          "explicit image capability override allows a compatible unknown model");
    context.api_kind = ainiux::provider::ApiKind::Responses;
    check(ainiux::provider::validate_image_input(context).ok(),
          "Responses accepts image input when the model is image-capable");

    const std::vector<ainiux::provider::Profile> profiles = ainiux::provider::built_in_profiles();
    bool deepseek_advertises_images = false;
    bool zai_advertises_images = false;
    bool opengateway_advertises_images = false;
    for (const ainiux::provider::Profile& profile : profiles) {
        if (profile.name == "deepseek") {
            deepseek_advertises_images = profile.capabilities.images;
        }
        if (profile.name == "zai") {
            zai_advertises_images = profile.capabilities.images;
        }
        if (profile.name == "opengateway") {
            opengateway_advertises_images = profile.capabilities.images;
        }
    }
    check(deepseek_advertises_images, "DeepSeek profile advertises image input");
    check(zai_advertises_images, "Z.AI profile advertises image input");
    check(opengateway_advertises_images, "OpenGateway profile advertises image input");

    ainiux::cli::Options catalog_options;
    ainiux::config::ParseResult models = ainiux::config::read_file("config/models.conf");
    check(models.error.ok() &&
              ainiux::config::apply_models_document(models.document, catalog_options).ok(),
          "bundled models.conf loads for image capability checks");
    ainiux::provider::RequestContext deepseek;
    deepseek.api_kind = ainiux::provider::ApiKind::ChatCompletions;
    deepseek.profile.name = "deepseek";
    deepseek.profile.capabilities.images = true;
    deepseek.options.model_catalog = catalog_options.model_catalog;
    deepseek.options.model = "deepseek-v4-flash";
    check(ainiux::provider::detected_capabilities_for(deepseek).images &&
              ainiux::provider::validate_image_input(deepseek).ok(),
          "official DeepSeek API legacy deepseek-v4-flash is image-capable in auto mode");
    deepseek.options.model = "deepseek-v4-pro";
    check(ainiux::provider::detected_capabilities_for(deepseek).images &&
              ainiux::provider::validate_image_input(deepseek).ok(),
          "official DeepSeek API deepseek-v4-pro is image-capable in auto mode");
    deepseek.options.model = "deepseek-flash";
    check(ainiux::provider::detected_capabilities_for(deepseek).images &&
              ainiux::provider::validate_image_input(deepseek).ok(),
          "official DeepSeek API deepseek-flash is image-capable in auto mode");
    deepseek.options.model = "deepseek-v4-flash-vision-exp";
    check(ainiux::provider::detected_capabilities_for(deepseek).images &&
              ainiux::provider::validate_image_input(deepseek).ok(),
          "DeepSeek V4 Flash Vision Exp is image-capable in auto mode");
    deepseek.api_kind = ainiux::provider::ApiKind::Responses;
    check(ainiux::provider::validate_image_input(deepseek).ok(),
          "DeepSeek vision model accepts Responses image input");
    deepseek.api_kind = ainiux::provider::ApiKind::ChatCompletions;
    ainiux::provider::RequestContext routed_deepseek = deepseek;
    routed_deepseek.profile.name = "openrouter";
    routed_deepseek.options.model = "deepseek/deepseek-v4-pro";
    check(!ainiux::provider::detected_capabilities_for(routed_deepseek).images &&
              !ainiux::provider::validate_image_input(routed_deepseek).ok(),
          "routed DeepSeek V4 Pro remains text-to-text in auto image mode");
    routed_deepseek.options.image_capability = "allow";
    check(ainiux::provider::validate_image_input(routed_deepseek).ok(),
          "explicit allow still overrides DeepSeek text-only catalog records");
    routed_deepseek.profile.name = "opengateway";
    routed_deepseek.options.image_capability.clear();
    routed_deepseek.options.model = "deepseek/deepseek-v4-pro";
    check(!ainiux::provider::detected_capabilities_for(routed_deepseek).images &&
              !ainiux::provider::validate_image_input(routed_deepseek).ok(),
          "OpenGateway DeepSeek V4 Pro remains text-to-text in auto image mode");
    routed_deepseek.options.model = "deepseek/deepseek-v4.1-flash-eco";
    check(ainiux::provider::detected_capabilities_for(routed_deepseek).images &&
              ainiux::provider::validate_image_input(routed_deepseek).ok(),
          "OpenGateway DeepSeek V4.1 Flash eco is image-capable in auto mode");

    ainiux::provider::RequestContext zai;
    zai.api_kind = ainiux::provider::ApiKind::ChatCompletions;
    zai.profile.name = "zai";
    zai.profile.capabilities.images = true;
    zai.options.model_catalog = catalog_options.model_catalog;
    zai.options.model = "glm-5.3";
    check(!ainiux::provider::detected_capabilities_for(zai).images &&
              !ainiux::provider::validate_image_input(zai).ok(),
          "GLM-5.3 remains text-to-text in auto image mode");
    zai.options.model = "glm-5.3-flash";
    check(ainiux::provider::detected_capabilities_for(zai).images &&
              ainiux::provider::validate_image_input(zai).ok(),
          "GLM-5.3-Flash is image-capable in auto mode");
    zai.options.model = "glm-5.3-flashx";
    check(ainiux::provider::detected_capabilities_for(zai).images &&
              ainiux::provider::validate_image_input(zai).ok(),
          "GLM-5.3-FlashX is image-capable in auto mode");
    zai.options.model = "glm-5.2";
    check(!ainiux::provider::detected_capabilities_for(zai).images &&
              !ainiux::provider::validate_image_input(zai).ok(),
          "GLM-5.2 stays off image input without a vision catalog flag");

    ainiux::provider::RequestContext qwen;
    qwen.api_kind = ainiux::provider::ApiKind::ChatCompletions;
    qwen.profile.name = "qwen";
    qwen.profile.capabilities.images = true;
    qwen.options.model_catalog = catalog_options.model_catalog;
    qwen.options.model = "Qwen3.8-Flash-Next";
    check(ainiux::provider::detected_capabilities_for(qwen).images &&
              ainiux::provider::validate_image_input(qwen).ok(),
          "Qwen3.8-Flash-Next is image-capable in auto mode");
}

void test_provider_lookup_metadata() {
    check(ainiux::provider::normalize_provider_key("LM-Studio") == "lm_studio",
          "provider key normalization lowercases and maps dashes");
    check(ainiux::provider::canonical_profile_name("lmstudio") == ainiux::provider::names::kLmStudio,
          "canonical profile name resolves aliases");
    check(ainiux::provider::canonical_profile_name("custom") == ainiux::provider::names::kCustomOpenAiChat,
          "canonical profile name resolves custom alias");

    const std::vector<ainiux::provider::Profile> profiles = ainiux::provider::built_in_profiles();
    const ainiux::provider::Profile* custom_profile = nullptr;
    const ainiux::provider::Profile* lm_studio_profile = nullptr;
    for (const ainiux::provider::Profile& profile : profiles) {
        if (profile.name == ainiux::provider::names::kCustomOpenAiChat) {
            custom_profile = &profile;
        } else if (profile.name == ainiux::provider::names::kLmStudio) {
            lm_studio_profile = &profile;
        }
    }
    check(custom_profile != nullptr && !ainiux::provider::is_selectable_provider(*custom_profile),
          "custom OpenAI-compatible profile is not selectable in provider pickers");
    check(lm_studio_profile != nullptr && ainiux::provider::is_selectable_provider(*lm_studio_profile),
          "lm_studio profile is selectable in provider pickers");
}

void test_lmstudio_context() {
    const char* argv[] = {"ainiux", "--provider", "lmstudio", "--list-models"};
    ainiux::cli::ParseResult parsed = ainiux::cli::parse_args(4, const_cast<char**>(argv));
    check(parsed.error.ok(), "lmstudio args parse");
    ainiux::provider::ContextResult ctx = ainiux::provider::build_context(parsed.options);
    check(ctx.error.ok(), "lmstudio context builds without key");
    check(ctx.context.profile.name == "lm_studio", "lmstudio alias normalized");
    check(ctx.context.base_url == "http://localhost:1234/v1", "lmstudio default base URL");
}

void test_lmstudio_shortcut_context() {
    const char* argv[] = {"ainiux", "lmstudio", "-i"};
    ainiux::cli::ParseResult parsed = ainiux::cli::parse_args(3, const_cast<char**>(argv));
    check(parsed.error.ok(), "lmstudio shortcut args parse");
    ainiux::provider::ContextResult ctx = ainiux::provider::build_context(parsed.options);
    check(ctx.error.ok(), "lmstudio shortcut context builds without key or model");
    check(ctx.context.profile.name == "lm_studio", "lmstudio shortcut selects profile");
    check(ctx.context.base_url == "http://localhost:1234/v1", "lmstudio shortcut uses default base URL");
    check(ctx.context.options.model.empty(), "lmstudio shortcut does not require model");
}

void test_none_provider_allows_an_empty_endpoint() {
    const char* argv[] = {"ainiux", "--provider", "none", "--repl"};
    ainiux::cli::ParseResult parsed = ainiux::cli::parse_args(4, const_cast<char**>(argv));
    check(parsed.error.ok(), "none provider parses without a positional endpoint");
    check(parsed.options.positional_url.empty(), "none provider keeps the omitted endpoint empty");
    check(ainiux::provider::validate_profile_name(parsed.options.provider).ok(),
          "none is a recognized provider name in standalone modes");

    ainiux::provider::ContextResult context = ainiux::provider::build_context(parsed.options);
    check(context.error.ok(), "none provider context builds without an endpoint");
    check(context.context.profile.name == "none" && context.context.profile.offline,
          "none resolves to the offline provider profile");
    check(context.context.base_url.empty() && context.context.chat_url.empty() &&
              context.context.responses_url.empty() && context.context.models_url.empty(),
          "none provider leaves every model endpoint empty");
    check(!ainiux::provider::capabilities_for(context.context).chat_completions &&
              !ainiux::provider::capabilities_for(context.context).model_listing,
          "none provider advertises no model capabilities");

    ainiux::provider::ModelsResult models;
    ainiux::Error err = ainiux::provider::list_models(context.context, models);
    check(err.code == ainiux::ErrorCode::UnsupportedFeature,
          "none provider rejects model listing before transport");

    ainiux::provider::ChatResult chat;
    err = ainiux::provider::send_chat_messages(
        context.context, {{"user", "hello"}},
        [](const std::string&) { return ainiux::ok_error(); }, chat);
    check(err.code == ainiux::ErrorCode::UnsupportedFeature,
          "none provider rejects chat before transport");

    const char* alias_argv[] = {"ainiux", "offline", "--repl"};
    ainiux::cli::ParseResult alias = ainiux::cli::parse_args(3, const_cast<char**>(alias_argv));
    ainiux::provider::ContextResult alias_context = ainiux::provider::build_context(alias.options);
    check(alias_context.error.ok() && alias_context.context.profile.name == "none",
          "offline positional alias resolves without an endpoint");

    const char* endpoint_argv[] = {
        "ainiux", "--provider", "none", "--base-url", "http://localhost:1234", "--repl"};
    ainiux::cli::ParseResult endpoint =
        ainiux::cli::parse_args(6, const_cast<char**>(endpoint_argv));
    ainiux::provider::ContextResult endpoint_context =
        ainiux::provider::build_context(endpoint.options);
    check(endpoint_context.error.code == ainiux::ErrorCode::BadArgs,
          "none provider rejects model endpoint overrides");
}

void test_parse_models_response_llama_server_hybrid() {
    const std::string body = R"json({
      "models":[{"name":"Gemma-4-26B-A4B","model":"Gemma-4-26B-A4B","type":"model"}],
      "object":"list",
      "data":[{"id":"Gemma-4-26B-A4B","aliases":["Gemma-4-26B-A4B"],"object":"model","created":1783852595,"owned_by":"llamacpp","meta":{"n_vocab":262144,"n_ctx":131072,"n_ctx_train":262144}}]
    })json";
    ainiux::provider::ModelsResult result;
    ainiux::Error err = ainiux::provider::parse_models_response(body, result);
    check(err.ok(), "llama-server hybrid models JSON parses");
    check(result.model_ids.size() == 1 && result.model_ids.front() == "Gemma-4-26B-A4B",
          "llama-server hybrid models JSON preserves model id");
    check(ainiux::provider::context_window_for_model(result, "Gemma-4-26B-A4B") == 131072,
          "llama-server hybrid models JSON exposes runtime context length");
    check(ainiux::provider::context_window_for_model(result, "definitely-not-a-model") < 0,
          "unknown llama-server model selector does not invent a context window");
}

void test_parse_models_response_llamacpp_meta() {
    const std::string body = R"json({
      "object": "list",
      "data": [{
        "id": "Gemma-4-26B-A4B",
        "aliases": ["Gemma-4-26B-A4B"],
        "object": "model",
        "created": 1783363072,
        "owned_by": "llamacpp",
        "meta": {
          "n_vocab": 262144,
          "n_ctx": 131072,
          "n_ctx_train": 262144,
          "n_embd": 2816,
          "n_params": 25233142046,
          "size": 14233222264
        }
      }]
    })json";
    ainiux::provider::ModelsResult result;
    ainiux::Error err = ainiux::provider::parse_models_response(body, result);
    check(err.ok(), "llama-server models JSON parses");
    check(result.model_ids.size() == 1 && result.model_ids.front() == "Gemma-4-26B-A4B",
          "llama-server models JSON preserves model id");
    check(!result.models.empty(), "llama-server models JSON stores model info");
    const auto& attrs = result.models.front().attributes;
    check(attrs.at("n_ctx") == "131072", "llama-server meta.n_ctx is flattened");
    check(attrs.at("n_ctx_train") == "262144", "llama-server meta.n_ctx_train is flattened");
    check(attrs.at("n_params") == "25233142046", "llama-server meta.n_params is flattened");

    const std::string markdown = ainiux::provider::format_models_markdown(
        "custom_openai_chat", "http://localhost:30000/v1/models", result);
    check(markdown.find("| Context |") != std::string::npos, "llama-server markdown includes context column");
    check(markdown.find("131,072 tokens") != std::string::npos,
          "llama-server markdown formats runtime context length");
    check(markdown.find("262,144 tokens") != std::string::npos,
          "llama-server markdown formats training context length");
    check(markdown.find("25.2B") != std::string::npos, "llama-server markdown formats parameter count");
    check(markdown.find("13.26 GiB") != std::string::npos, "llama-server markdown formats model size");
}

void test_model_context_window_tokens() {
    ainiux::provider::ModelInfo llama;
    llama.id = "Gemma-4-26B-A4B";
    llama.attributes = {{"n_ctx", "131072"}, {"n_ctx_train", "262144"}};
    check(ainiux::provider::model_context_window_tokens(llama) == 131072,
          "model context window prefers runtime n_ctx over training context");

    ainiux::provider::ModelsResult models;
    ainiux::provider::ModelInfo ollama;
    ollama.id = "llama3";
    ollama.attributes = {{"context_length", "8192"}};
    models.models.push_back(ollama);
    models.model_ids.push_back("llama3");
    ainiux::provider::ModelInfo deepseek;
    deepseek.id = "deepseek/deepseek-v4-flash";
    deepseek.attributes = {{"context_length", "1000000"}};
    models.models.push_back(deepseek);
    models.model_ids.push_back(deepseek.id);
    check(ainiux::provider::context_window_for_model(models, "llama3") == 8192,
          "model context window lookup matches model id");

    ainiux::provider::RequestContext context;
    context.options.model = "llama3";
    ainiux::provider::apply_context_window_from_models(context, models);
    check(context.options.context_tokens == 8192,
          "context window is applied from model metadata when not configured explicitly");

    context.options.model = "missing-model";
    ainiux::provider::apply_context_window_from_models(context, models);
    check(context.options.context_tokens == 0,
          "changing to an unknown model clears the prior automatic context window");

    context.options.model = "llama3";
    ainiux::provider::apply_context_window_from_models(context, models);
    check(context.options.context_tokens == 8192,
          "changing back refreshes the selected model context window");

    context.options.model = "deepseek/deepseek-v4-flash";
    ainiux::provider::apply_context_window_from_models(context, models);
    check(context.options.context_tokens == 1000000,
          "model changes replace the prior automatic window with the selected model's metadata");

    ainiux::provider::ModelsResult sparse_models;
    ainiux::provider::ModelInfo sparse_deepseek;
    sparse_deepseek.id = "deepseek/deepseek-v4-pro";
    sparse_deepseek.attributes = {{"object", "model"}, {"owned_by", "deepseek"}};
    sparse_models.models.push_back(sparse_deepseek);
    sparse_models.model_ids.push_back(sparse_deepseek.id);
    ainiux::ModelCapability deepseek_v4;
    deepseek_v4.id = "deepseek-v4";
    deepseek_v4.api = "chat";
    deepseek_v4.model_regex = "^deepseek-v4-(?:pro|flash)(?:[-.][a-z0-9]+)*$";
    deepseek_v4.context_window_tokens = 1000000;
    context.profile.name = "deepseek";
    context.options.model = "deepseek/deepseek-v4-pro";
    context.options.model_catalog.models.push_back(deepseek_v4);
    ainiux::provider::apply_context_window_from_models(context, sparse_models);
    check(context.options.context_tokens == 1000000,
          "catalog context window fills missing DeepSeek /models metadata");

    context.options.context_tokens = 0;
    ainiux::provider::apply_context_window_from_catalog(context);
    check(context.options.context_tokens == 1000000,
          "catalog context window does not require a successful /models response");

    sparse_models.models.front().attributes["context_length"] = "750000";
    ainiux::provider::apply_context_window_from_models(context, sparse_models);
    check(context.options.context_tokens == 750000,
          "provider model metadata remains authoritative over the catalog fallback");

    context.options.has_context_tokens = true;
    context.options.context_tokens = 900000;
    ainiux::provider::apply_context_window_from_models(context, models);
    check(context.options.context_tokens == 900000,
          "explicit context window override survives model metadata refresh");

    ainiux::provider::ModelInfo aliased;
    aliased.id = "Gemma-4-26B-A4B";
    aliased.attributes = {{"n_ctx", "131072"}, {"aliases", "gemma-4, Gemma-4-26B-A4B"}};
    ainiux::provider::ModelsResult aliased_models;
    aliased_models.models.push_back(aliased);
    aliased_models.model_ids.push_back("Gemma-4-26B-A4B");
    check(ainiux::provider::context_window_for_model(aliased_models, "gemma-4") == 131072,
          "model context window lookup matches aliases");

    ainiux::provider::RequestContext wrong_requested;
    wrong_requested.options.model = "WrongModel";
    ainiux::provider::apply_context_window_from_models(wrong_requested, aliased_models, "Gemma-4-26B-A4B");
    check(wrong_requested.options.context_tokens == 131072,
          "model context window can be resolved from the provider-reported model id");
}

void test_models_markdown_format() {
    ainiux::provider::ModelsResult result;
    ainiux::provider::ModelInfo first;
    first.id = "mock-model";
    first.attributes = {{"object", "model"}, {"owned_by", "mock"}, {"created", "1686935002"}};
    result.models.push_back(first);
    result.model_ids.push_back("mock-model");

    const std::string markdown = ainiux::provider::format_models_markdown(
        "lm_studio", "http://localhost:1234/v1/models", result);
    check(markdown.find("# Models") != std::string::npos, "models markdown includes heading");
    check(markdown.find("**Provider:** lm_studio") != std::string::npos,
          "models markdown includes provider label");
    check(markdown.find("**Endpoint:** http://localhost:1234/v1/models") != std::string::npos,
          "models markdown includes endpoint label");
    check(markdown.find("| ID | Object | Owned by | Created |") != std::string::npos,
          "models markdown includes expected table columns");
    check(markdown.find("| mock-model | model | mock |") != std::string::npos,
          "models markdown includes model row values");
    check(markdown.find("2023-06-16 17:03:22 UTC (1686935002)") != std::string::npos,
          "models markdown formats created timestamps readably");

    ainiux::provider::ModelsResult empty;
    const std::string empty_markdown =
        ainiux::provider::format_models_markdown("openai", "https://api.openai.com/v1/models", empty);
    check(empty_markdown.find("_No models returned._") != std::string::npos,
          "models markdown reports an empty model list");
}

class ScopedUnsetenv {
   public:
    explicit ScopedUnsetenv(std::string name) : name_(std::move(name)) {
        previous_value_ = ainiux::test::test_environment(name_.c_str());
        ainiux::test::unset_test_environment(name_.c_str());
    }

    ~ScopedUnsetenv() {
        if (previous_value_.has_value())
            ainiux::test::set_test_environment(name_.c_str(), *previous_value_);
        else
            ainiux::test::unset_test_environment(name_.c_str());
    }

   private:
    std::string name_;
    std::optional<std::string> previous_value_;
};

class ScopedSetenv {
   public:
    ScopedSetenv(std::string name, std::string value) : name_(std::move(name)) {
        previous_value_ = ainiux::test::test_environment(name_.c_str());
        ainiux::test::set_test_environment(name_.c_str(), value);
    }

    ~ScopedSetenv() {
        if (previous_value_.has_value())
            ainiux::test::set_test_environment(name_.c_str(), *previous_value_);
        else
            ainiux::test::unset_test_environment(name_.c_str());
    }

   private:
    std::string name_;
    std::optional<std::string> previous_value_;
};

void test_openai_unwraps_line_wrapped_api_key() {
    ScopedUnsetenv unset_ainiux("AINIUX_API_KEY");
    const std::string wrapped = std::string("sk-test-wrap") + "\\\n" + "ped-key";
    ScopedSetenv set_openai("OPENAI_API_KEY", wrapped);
    ainiux::cli::Options options;
    options.provider = "openai";
    options.prompt = "hello";
    options.quiet = true;
    ainiux::provider::ContextResult context = ainiux::provider::build_context(options);
    check(context.error.ok(), "openai context builds with a line-wrapped API key");
    check(context.context.api_key == "sk-test-wrapped-key",
          "openai unwraps POSIX line-continued API keys");
}

void test_header_rejects_line_breaks() {
    ainiux::cli::Options options;
    options.provider = "openai";
    options.prompt = "hello";
    options.headers.push_back("X-Test: one\ntwo");
    options.quiet = true;
    ainiux::provider::ContextResult context = ainiux::provider::build_context(options);
    check(!context.error.ok() && context.error.code == ainiux::ErrorCode::BadArgs,
          "provider rejects header values that contain line breaks");
}

void test_apply_provider_target_accepts_custom_url() {
    ainiux::cli::Options options;
    options.tui = true;
    options.provider = "lm_studio";
    options.model = "local-model";
    ainiux::provider::apply_provider_target(options, "http://localhost:30000");
    check(options.positional_url == "http://localhost:30000",
          "provider target helper stores custom API URLs as positional endpoints");
    check(options.provider == "openai",
          "provider target helper keeps the default openai placeholder for custom URL routing");
    check(options.base_url.empty(), "provider target helper clears stale base URLs");

    ainiux::provider::ContextResult context = ainiux::provider::build_context(options);
    check(context.error.ok(), "custom URL provider target builds a chat context");
    check(context.context.profile.name == "custom_openai_chat",
          "custom URL provider target selects the custom OpenAI-compatible profile");
    check(context.context.base_url.find("localhost:30000") != std::string::npos,
          "custom URL provider target normalizes the requested endpoint");
}

void test_gemini_uses_chat_after_inherited_responses() {
    ainiux::cli::Options leftover;
    leftover.provider = "gemini";
    leftover.api = "responses";
    leftover.api_explicit = false;
    leftover.agent = true;
    leftover.key = "test-key";
    ainiux::provider::ContextResult leftover_ctx =
        ainiux::provider::build_context(leftover);
    check(leftover_ctx.error.ok() &&
              leftover_ctx.context.profile.name == "gemini" &&
              leftover_ctx.context.api_kind ==
                  ainiux::provider::ApiKind::ChatCompletions,
          "inherited Responses from official OpenAI does not fail Gemini");
    check(ainiux::provider::active_request_url(leftover_ctx.context).find(
              "/chat/completions") != std::string::npos,
          "Gemini inherited-Responses fallback uses Chat Completions");

    ainiux::cli::Options from_openai;
    from_openai.provider = "openai";
    from_openai.api = "responses";
    from_openai.api_explicit = true;
    from_openai.agent = true;
    from_openai.key = "test-key";
    ainiux::provider::apply_provider_target(from_openai, "gemini");
    check(from_openai.provider == "gemini" && from_openai.api == "chat" &&
              !from_openai.api_explicit,
          "selecting Gemini after OpenAI Responses resets API to chat");
    ainiux::provider::ContextResult selected =
        ainiux::provider::build_context(from_openai);
    check(selected.error.ok() &&
              selected.context.profile.name == "gemini" &&
              selected.context.api_kind ==
                  ainiux::provider::ApiKind::ChatCompletions,
          "agent provider picker uses Chat Completions for Gemini");

    ainiux::cli::Options deepseek_from_openai;
    deepseek_from_openai.provider = "openai";
    deepseek_from_openai.api = "responses";
    deepseek_from_openai.api_explicit = true;
    deepseek_from_openai.list_models = true;
    deepseek_from_openai.key = "test-key";
    ainiux::provider::apply_provider_target(deepseek_from_openai, "deepseek");
    ainiux::provider::ContextResult deepseek =
        ainiux::provider::build_context(deepseek_from_openai);
    check(deepseek.error.ok() &&
              deepseek.context.profile.name == "deepseek" &&
              deepseek.context.api_kind ==
                  ainiux::provider::ApiKind::ChatCompletions,
          "selecting DeepSeek for model listing drops a stale OpenAI Responses override");

    ainiux::cli::Options openai_again = selected.context.options;
    ainiux::provider::apply_provider_target(openai_again, "openai");
    ainiux::provider::ContextResult back =
        ainiux::provider::build_context(openai_again);
    check(back.error.ok() &&
              back.context.profile.name == "openai" &&
              back.context.api_kind == ainiux::provider::ApiKind::Responses,
          "reselecting official OpenAI still defaults to Responses");
}

void test_tui_local_endpoint_auto_selects_model() {
    const char* argv[] = {"ainiux", "http://localhost:30000", "--chat"};
    ainiux::cli::ParseResult parsed = ainiux::cli::parse_args(3, const_cast<char**>(argv));
    check(parsed.error.ok(), "local URL chat UI args parse");
    ainiux::provider::ContextResult context = ainiux::provider::build_context(parsed.options);
    check(context.error.ok(), "local URL chat UI context builds");
    check(ainiux::provider::needs_interactive_model_selection(context.context),
          "local custom URL chat UI discovers models before choosing among them");
    check(context.context.base_url.find("localhost:30000") != std::string::npos,
          "local URL chat UI keeps the requested endpoint");

    ainiux::cli::Options bare_chat;
    bare_chat.tui = true;
    ainiux::provider::apply_tui_startup_default(bare_chat);
    ainiux::provider::ContextResult offline = ainiux::provider::build_context(bare_chat);
    check(offline.error.ok(), "bare chat UI offline context builds");
    check(!ainiux::provider::needs_interactive_model_selection(offline.context),
          "bare chat offline placeholder waits for provider selection before model discovery");

    const char* editor_argv[] = {"ainiux", "http://localhost:30000", "--editor"};
    ainiux::cli::ParseResult editor_parsed = ainiux::cli::parse_args(3, const_cast<char**>(editor_argv));
    check(editor_parsed.error.ok(), "local URL editor args parse");
    ainiux::provider::ContextResult editor_context = ainiux::provider::build_context(editor_parsed.options);
    check(editor_context.error.ok(), "local URL editor context builds");
    check(ainiux::provider::needs_interactive_model_selection(editor_context.context),
          "local custom URL editor discovers models before choosing among them");

    editor_context.context.options.model = "configured-model";
    check(!ainiux::provider::needs_interactive_model_selection(editor_context.context),
          "interactive startup skips model discovery when a model was supplied");
}

void test_tui_startup_provider_selection_helpers() {
    ainiux::cli::Options bare_chat;
    bare_chat.tui = true;
    check(ainiux::provider::tui_needs_startup_provider_selection(bare_chat),
          "bare chat UI requests startup provider selection");

    ainiux::provider::apply_tui_startup_default(bare_chat);
    check(bare_chat.provider == "none",
          "bare chat UI uses an offline placeholder while its provider picker is open");

    ainiux::cli::Options model_only_chat;
    model_only_chat.tui = true;
    model_only_chat.model = "remembered-model";
    check(ainiux::provider::tui_needs_startup_provider_selection(model_only_chat),
          "chat with a model but no selected provider still requests provider selection");

    ainiux::cli::Options explicit_provider;
    explicit_provider.tui = true;
    explicit_provider.provider = "openai";
    explicit_provider.provider_explicit = true;
    check(!ainiux::provider::tui_needs_startup_provider_selection(explicit_provider),
          "explicit chat provider skips startup provider selection");

    ainiux::cli::Options positional_provider;
    positional_provider.tui = true;
    positional_provider.positional_url = "lmstudio";
    check(!ainiux::provider::tui_needs_startup_provider_selection(positional_provider),
          "positional chat provider shortcut skips startup provider selection");

    ainiux::cli::Options bare_agent;
    bare_agent.agent = true;
    check(ainiux::provider::tui_needs_startup_provider_selection(bare_agent),
          "bare agent requests startup provider selection");
    ainiux::provider::apply_tui_startup_default(bare_agent);
    check(bare_agent.provider == "none",
          "bare agent starts offline while the provider picker is open");

    ainiux::cli::Options model_only_agent;
    model_only_agent.agent = true;
    model_only_agent.model = "remembered-model";
    check(ainiux::provider::tui_needs_startup_provider_selection(model_only_agent),
          "agent with a model but no selected provider still requests provider selection");

    ainiux::cli::Options restored_agent;
    restored_agent.agent = true;
    restored_agent.provider = "deepseek";
    restored_agent.model = "deepseek-chat";
    restored_agent.agent_project_settings_restored = true;
    check(!ainiux::provider::tui_needs_startup_provider_selection(restored_agent),
          "agent with restored project settings skips provider selection");
    restored_agent.provider = "custom_openai_chat";
    restored_agent.base_url.clear();
    check(ainiux::provider::tui_needs_startup_provider_selection(restored_agent),
          "restored custom provider without an endpoint requests setup");
    ainiux::provider::apply_tui_startup_default(restored_agent);
    check(restored_agent.provider == "none" &&
          ainiux::provider::build_context(restored_agent).error.ok(),
          "incomplete restored agent starts locally without BadUrl");
    restored_agent.provider = "retired-profile";
    check(ainiux::provider::tui_needs_startup_provider_selection(restored_agent),
          "unknown inherited profiles recover through startup setup");
    restored_agent.provider_explicit = true;
    check(!ainiux::provider::tui_needs_startup_provider_selection(restored_agent),
          "explicit invalid provider values retain strict validation");
}

void test_editor_startup_local_only_default() {
    ainiux::cli::Options bare_editor;
    bare_editor.editor = true;
    check(ainiux::provider::editor_needs_local_only_default(bare_editor),
          "bare editor requests local-only startup without provider or model");

    ainiux::provider::apply_editor_startup_default(bare_editor);
    check(bare_editor.provider == "none", "bare editor startup default uses offline provider");

    ainiux::cli::Options with_model;
    with_model.editor = true;
    with_model.model = "gpt-test";
    check(!ainiux::provider::editor_needs_local_only_default(with_model),
          "editor with an explicit model keeps AI configuration enabled");

    ainiux::cli::Options with_provider;
    with_provider.editor = true;
    with_provider.provider = "openai";
    with_provider.provider_explicit = true;
    check(!ainiux::provider::editor_needs_local_only_default(with_provider),
          "editor with an explicit provider keeps AI configuration enabled");

    ainiux::cli::Options configured_provider;
    configured_provider.editor = true;
    configured_provider.provider = "openrouter";
    check(!ainiux::provider::editor_needs_local_only_default(configured_provider),
          "editor with a configured online provider keeps AI configuration enabled");
}

void test_editor_defaults_offline_without_credentials() {
    ScopedUnsetenv unset_openai("OPENAI_API_KEY");
    ScopedUnsetenv unset_ainiux("AINIUX_API_KEY");

    const char* argv[] = {"ainiux", "--editor"};
    ainiux::cli::ParseResult parsed = ainiux::cli::parse_args(2, const_cast<char**>(argv));
    check(parsed.error.ok(), "bare editor args parse");
    ainiux::cli::Options options = parsed.options;
    ainiux::provider::apply_editor_startup_default(options);
    ainiux::provider::apply_editor_offline_default(options);
    check(options.provider == "none", "bare editor switches to offline provider without credentials");
    ainiux::provider::ContextResult context = ainiux::provider::build_context(options);
    check(context.error.ok() && context.context.profile.offline,
          "bare editor context builds offline without API credentials");

    const char* explicit_argv[] = {"ainiux", "--provider", "openai", "--editor"};
    ainiux::cli::ParseResult explicit_parsed =
        ainiux::cli::parse_args(4, const_cast<char**>(explicit_argv));
    check(explicit_parsed.error.ok(), "explicit openai editor args parse");
    ainiux::cli::Options explicit_options = explicit_parsed.options;
    ainiux::provider::apply_editor_offline_default(explicit_options);
    check(explicit_options.provider == "openai",
          "explicit provider editor keeps the requested provider without credentials");
    ainiux::provider::ContextResult explicit_context =
        ainiux::provider::build_context(explicit_options);
    check(explicit_context.error.code == ainiux::ErrorCode::Config,
          "explicit openai editor still requires credentials");

    ainiux::cli::Options configured_openrouter;
    configured_openrouter.editor = true;
    configured_openrouter.provider = "openrouter";
    ainiux::provider::apply_editor_offline_default(configured_openrouter);
    check(configured_openrouter.provider == "openrouter",
          "configured openrouter editor keeps provider without credentials");
}

void test_editor_model_selection_restore_requires_available_endpoint() {
    ainiux::cli::Options configured;
    ainiux::provider::ModelSelection custom{
        "custom_openai_chat",
        "remembered-model",
        "chat",
        ainiux::ReasoningSelection::named("high"),
    };
    check(!ainiux::provider::can_restore_model_selection(configured, custom),
          "editor does not restore a custom provider after its endpoint disappears");

    configured.base_url = "http://127.0.0.1:1234/v1";
    check(ainiux::provider::can_restore_model_selection(configured, custom),
          "editor restores a custom provider when its endpoint remains configured");

    configured = {};
    custom.provider = "lmstudio";
    check(ainiux::provider::can_restore_model_selection(configured, custom),
          "editor restores a provider with a built-in endpoint");

    custom.provider = "none";
    custom.model.clear();
    check(ainiux::provider::can_restore_model_selection(configured, custom),
          "editor restores the explicit offline selection without an endpoint");
}

void test_cli_target_change_clears_stale_remembered_model() {
    // Simulate editor_model_selection restore (remote Gemini) then CLI `vllm -e`.
    ainiux::cli::Options remembered;
    remembered.provider = "openrouter";
    remembered.model = "google/gemini-3.1-flash-preview";
    remembered.api = "chat";
    remembered.base_url = "https://openrouter.ai/api/v1";
    remembered.chat_url = "https://openrouter.ai/api/v1/chat/completions";
    remembered.models_url = "https://openrouter.ai/api/v1/models";
    remembered.reasoning = ainiux::ReasoningSelection::named("high");
    remembered.reasoning_explicit = true;

    const char* vllm_editor_argv[] = {"ainiux", "vllm", "-e"};
    ainiux::cli::ParseResult parsed =
        ainiux::cli::parse_args(3, const_cast<char**>(vllm_editor_argv), remembered);
    check(parsed.error.ok(), "vllm editor args with remembered remote model parse");
    check(parsed.options.model == "google/gemini-3.1-flash-preview",
          "parse keeps inherited model until CLI target-change policy runs");
    check(parsed.options.positional_url == "vllm", "vllm editor shortcut is positional");

    const bool positional_changed =
        ainiux::provider::canonical_profile_name(parsed.options.positional_url) !=
        ainiux::provider::canonical_profile_name(remembered.provider);
    check(positional_changed, "vllm positional differs from remembered openrouter");
    ainiux::provider::apply_cli_target_change(parsed.options, remembered, positional_changed);
    check(parsed.options.model.empty(),
          "CLI provider change clears a remembered remote model so local discovery can run");
    check(parsed.options.reasoning.is_auto(),
          "CLI provider change resets reasoning when --reasoning was not given");
    check(parsed.options.base_url.empty() && parsed.options.chat_url.empty() &&
              parsed.options.models_url.empty(),
          "CLI provider change clears endpoints restored for the previous provider");

    ainiux::provider::ContextResult context = ainiux::provider::build_context(parsed.options);
    check(context.error.ok(), "vllm editor context builds after clearing stale model");
    check(context.context.profile.name == "vllm", "vllm editor selects the local profile");
    check(context.context.profile.local_endpoint, "vllm editor is a local endpoint");
    check(context.context.options.model.empty(), "vllm editor model stays empty for discovery");
    check(ainiux::provider::needs_interactive_model_selection(context.context),
          "vllm editor without a model requires interactive model discovery like chat");

    // Same local provider again: keep the remembered local model.
    ainiux::cli::Options remembered_vllm;
    remembered_vllm.provider = "vllm";
    remembered_vllm.model = "local-served-model";
    remembered_vllm.api = "chat";
    ainiux::cli::ParseResult same =
        ainiux::cli::parse_args(3, const_cast<char**>(vllm_editor_argv), remembered_vllm);
    check(same.error.ok(), "vllm editor args with remembered local model parse");
    const bool same_positional_changed =
        ainiux::provider::canonical_profile_name(same.options.positional_url) !=
        ainiux::provider::canonical_profile_name(remembered_vllm.provider);
    check(!same_positional_changed, "same vllm positional does not count as a target change");
    ainiux::provider::apply_cli_target_change(same.options, remembered_vllm,
                                              same_positional_changed);
    check(same.options.model == "local-served-model",
          "restarting the same local provider keeps its remembered model");

    // Explicit --provider change also clears without -m.
    ainiux::cli::Options remembered_xai;
    remembered_xai.provider = "xai";
    remembered_xai.model = "grok-something";
    const char* explicit_provider_argv[] = {"ainiux", "--provider", "vllm", "--editor"};
    ainiux::cli::ParseResult explicit_parsed =
        ainiux::cli::parse_args(4, const_cast<char**>(explicit_provider_argv), remembered_xai);
    check(explicit_parsed.error.ok(), "explicit --provider vllm editor args parse");
    ainiux::provider::apply_cli_target_change(explicit_parsed.options, remembered_xai, false);
    check(explicit_parsed.options.model.empty(),
          "explicit --provider change clears a remembered model without --model");

    const char* explicit_endpoint_argv[] = {
        "ainiux", "deepseek", "-a", "--base-url", "https://gateway.example/v1",
    };
    ainiux::cli::ParseResult explicit_endpoint = ainiux::cli::parse_args(
        5, const_cast<char**>(explicit_endpoint_argv), remembered);
    check(explicit_endpoint.error.ok(),
          "agent provider shortcut with an explicit replacement endpoint parses");
    ainiux::provider::apply_cli_target_change(explicit_endpoint.options, remembered,
                                              true);
    check(explicit_endpoint.options.base_url ==
              "https://gateway.example/v1" &&
              explicit_endpoint.options.chat_url.empty() &&
              explicit_endpoint.options.models_url.empty(),
          "explicit replacement base URL survives while inherited endpoint URLs clear");

    ainiux::cli::Options mixed_agent = remembered;
    mixed_agent.provider = "deepseek";
    mixed_agent.model = "google/gemini-3.5-flash-lite";
    mixed_agent.key = "test-key";
    const char* repeated_deepseek_argv[] = {"ainiux", "deepseek", "-a"};
    ainiux::cli::ParseResult repeated_deepseek = ainiux::cli::parse_args(
        3, const_cast<char**>(repeated_deepseek_argv), mixed_agent);
    check(repeated_deepseek.error.ok(),
          "agent parses an explicit provider matching corrupted restored metadata");
    ainiux::provider::apply_cli_target_change(
        repeated_deepseek.options, mixed_agent, false);
    check(repeated_deepseek.options.base_url.empty() &&
              repeated_deepseek.options.model.empty(),
          "explicit provider repairs a mismatched restored base URL and model");

    ainiux::cli::Options remembered_openai_responses;
    remembered_openai_responses.provider = "openai";
    remembered_openai_responses.api = "responses";
    remembered_openai_responses.model = "gpt-5.4";
    remembered_openai_responses.key = "test-key";
    const char* gemini_agent_argv[] = {"ainiux", "--provider", "gemini", "-a"};
    ainiux::cli::ParseResult gemini_after_openai = ainiux::cli::parse_args(
        4, const_cast<char**>(gemini_agent_argv), remembered_openai_responses);
    check(gemini_after_openai.error.ok(),
          "agent --provider gemini after an OpenAI Responses project parses");
    ainiux::provider::apply_cli_target_change(
        gemini_after_openai.options, remembered_openai_responses, false);
    check(gemini_after_openai.options.api == "chat",
          "CLI provider change drops inherited Responses for a chat-only provider");
    ainiux::provider::ContextResult gemini_ctx =
        ainiux::provider::build_context(gemini_after_openai.options);
    check(gemini_ctx.error.ok() &&
              gemini_ctx.context.profile.name == "gemini" &&
              gemini_ctx.context.api_kind ==
                  ainiux::provider::ApiKind::ChatCompletions,
          "ainiux --provider gemini -a uses Chat Completions after OpenAI Responses");
    ainiux::provider::ContextResult repaired_deepseek =
        ainiux::provider::build_context(repeated_deepseek.options);
    check(repaired_deepseek.error.ok() &&
              repaired_deepseek.context.profile.name == "deepseek" &&
              repaired_deepseek.context.base_url ==
                  "https://api.deepseek.com/v1",
          "repaired agent provider uses the official DeepSeek base URL");

    // Explicit -m wins over the clear policy.
    const char* with_model_argv[] = {
        "ainiux", "vllm", "-e", "-m", "override-model",
    };
    ainiux::cli::ParseResult with_model =
        ainiux::cli::parse_args(5, const_cast<char**>(with_model_argv), remembered);
    check(with_model.error.ok(), "vllm editor with explicit model parses");
    ainiux::provider::apply_cli_target_change(with_model.options, remembered, true);
    check(with_model.options.model == "override-model",
          "explicit -m is preserved when the provider changes");
}

void test_openai_context_allows_missing_model() {
    const char* argv[] = {"ainiux", "--provider", "openai", "-p", "hello", "--header", "Authorization: Bearer test"};
    ainiux::cli::ParseResult parsed = ainiux::cli::parse_args(7, const_cast<char**>(argv));
    check(parsed.error.ok(), "openai args without model parse");
    ainiux::provider::ContextResult ctx = ainiux::provider::build_context(parsed.options);
    check(ctx.error.ok(), "openai context builds without model so caller can discover one");
    check(ctx.context.options.model.empty(), "openai context keeps missing model empty before discovery");
}

void test_openrouter_shortcut_context() {
    const char* argv[] = {"ainiux", "openrouter", "-model", "provider/model", "-p", "hello", "--header", "Authorization: Bearer test"};
    ainiux::cli::ParseResult parsed = ainiux::cli::parse_args(8, const_cast<char**>(argv));
    check(parsed.error.ok(), "openrouter shortcut args parse");
    ainiux::provider::ContextResult ctx = ainiux::provider::build_context(parsed.options);
    check(ctx.error.ok(), "openrouter shortcut context builds with auth header");
    check(ctx.context.profile.name == "openrouter", "openrouter shortcut selects profile");
    check(ctx.context.base_url == "https://openrouter.ai/api/v1", "openrouter shortcut uses standard base URL");
}

void test_opengateway_shortcut_context() {
    const char* argv[] = {"ainiux", "opengateway", "-m", "deepseek/deepseek-v4.1-flash-eco",
                          "-p", "hello", "--header", "Authorization: Bearer test"};
    ainiux::cli::ParseResult parsed = ainiux::cli::parse_args(8, const_cast<char**>(argv));
    check(parsed.error.ok(), "opengateway shortcut args parse");
    ainiux::provider::ContextResult ctx = ainiux::provider::build_context(parsed.options);
    check(ctx.error.ok(), "opengateway shortcut context builds with auth header");
    check(ctx.context.profile.name == "opengateway", "opengateway shortcut selects profile");
    check(ctx.context.base_url == "https://apis.opengateway.ai/v1",
          "opengateway shortcut uses the documented base URL");
    check(ctx.context.chat_url == "https://apis.opengateway.ai/v1/chat/completions",
          "opengateway Chat Completions URL is selected by default");
    check(ctx.context.models_url == "https://apis.opengateway.ai/v1/models",
          "opengateway model-list URL is selected");
    check(ctx.context.responses_url == "https://apis.opengateway.ai/v1/responses",
          "opengateway advertises a Responses URL");
    check(ctx.context.api_kind == ainiux::provider::ApiKind::ChatCompletions,
          "opengateway defaults to Chat Completions");
    check(ctx.context.profile.capabilities.images, "opengateway advertises image input");
    check(ctx.context.profile.capabilities.responses_api, "opengateway advertises Responses");
    check(ctx.context.profile.capabilities.credit_balance &&
              ctx.context.profile.credit_url == "https://apis.opengateway.ai/v1/credits",
          "opengateway exposes the credits endpoint");
    check(!ctx.context.profile.key_envs.empty() &&
              ctx.context.profile.key_envs.front() == "OPENGATEWAY_API_KEY",
          "opengateway prefers OPENGATEWAY_API_KEY");

    const char* alias_argv[] = {"ainiux", "open-gateway", "-m", "z-ai/glm-5.3-flash", "-p",
                                "hello", "--header", "Authorization: Bearer test"};
    ainiux::cli::ParseResult alias = ainiux::cli::parse_args(8, const_cast<char**>(alias_argv));
    check(alias.error.ok(), "open-gateway alias args parse");
    ainiux::provider::ContextResult alias_ctx = ainiux::provider::build_context(alias.options);
    check(alias_ctx.error.ok() && alias_ctx.context.profile.name == "opengateway",
          "open-gateway alias resolves to opengateway");

    const char* responses_argv[] = {
        "ainiux", "--provider", "opengateway", "--api", "responses", "-m", "openai/gpt-5.4",
        "-p", "hello", "--header", "Authorization: Bearer test"};
    ainiux::cli::ParseResult responses =
        ainiux::cli::parse_args(11, const_cast<char**>(responses_argv));
    check(responses.error.ok(), "opengateway Responses args parse");
    ainiux::provider::ContextResult responses_ctx =
        ainiux::provider::build_context(responses.options);
    check(responses_ctx.error.ok() &&
              responses_ctx.context.api_kind == ainiux::provider::ApiKind::Responses &&
              ainiux::provider::active_request_url(responses_ctx.context) ==
                  "https://apis.opengateway.ai/v1/responses",
          "opengateway accepts --api responses");
}

void test_provider_capabilities_and_responses_context() {
    const char* argv[] = {"ainiux", "--provider", "openai", "--api", "responses", "-p", "hello", "--header", "Authorization: Bearer test"};
    ainiux::cli::ParseResult parsed = ainiux::cli::parse_args(9, const_cast<char**>(argv));
    check(parsed.error.ok(), "OpenAI Responses args parse");
    ainiux::provider::ContextResult ctx = ainiux::provider::build_context(parsed.options);
    check(ctx.error.ok(), "OpenAI Responses context builds");
    check(ctx.context.api_kind == ainiux::provider::ApiKind::Responses, "Responses API kind selected");
    check(ainiux::provider::active_request_url(ctx.context) == "https://api.openai.com/v1/responses",
          "OpenAI Responses endpoint selected");
    check(ainiux::provider::capabilities_for(ctx.context).responses_api, "OpenAI reports Responses capability");
    check(ainiux::provider::capabilities_for(ctx.context).chat_completions, "OpenAI reports Chat Completions capability");

    const char* shortcut_argv[] = {"ainiux", "--provider", "openai_responses", "-p", "hello", "--header", "Authorization: Bearer test"};
    ainiux::cli::ParseResult shortcut = ainiux::cli::parse_args(7, const_cast<char**>(shortcut_argv));
    check(shortcut.error.ok(), "openai_responses profile shortcut args parse");
    ainiux::provider::ContextResult shortcut_ctx = ainiux::provider::build_context(shortcut.options);
    check(shortcut_ctx.error.ok(), "openai_responses context builds");
    check(shortcut_ctx.context.profile.name == "openai", "openai_responses uses OpenAI profile");
    check(shortcut_ctx.context.api_kind == ainiux::provider::ApiKind::Responses, "openai_responses selects Responses API");
}

void test_provider_registry_resolves_added_profiles() {
    std::vector<ainiux::provider::Profile> profiles = ainiux::provider::built_in_profiles();
    check(profiles.size() >= 25, "provider registry includes offline and compatibility profiles");

    // Offline first, then openrouter, openai; local servers after kimi in fixed order.
    check(!profiles.empty() && profiles[0].name == "none", "offline profile is first");
    check(profiles.size() > 2 && profiles[1].name == "openrouter" && profiles[2].name == "openai",
          "openrouter is listed before openai");
    size_t moonshot_idx = profiles.size();
    size_t llama_idx = profiles.size();
    size_t lm_idx = profiles.size();
    size_t ollama_idx = profiles.size();
    size_t vllm_idx = profiles.size();
    size_t sglang_idx = profiles.size();
    for (size_t i = 0; i < profiles.size(); ++i) {
        if (profiles[i].name == "moonshot") {
            moonshot_idx = i;
        } else if (profiles[i].name == "llamacpp") {
            llama_idx = i;
        } else if (profiles[i].name == "lm_studio") {
            lm_idx = i;
        } else if (profiles[i].name == "ollama") {
            ollama_idx = i;
        } else if (profiles[i].name == "vllm") {
            vllm_idx = i;
        } else if (profiles[i].name == "sglang") {
            sglang_idx = i;
        }
    }
    check(moonshot_idx < llama_idx && llama_idx + 1 == lm_idx && lm_idx + 1 == ollama_idx &&
              ollama_idx + 1 == vllm_idx && vllm_idx + 1 == sglang_idx,
          "local providers follow kimi as llamacpp, lm_studio, ollama, vllm, sglang");

    const char* grok_argv[] = {"ainiux", "grok", "--list-models", "--header", "Authorization: Bearer test"};
    ainiux::cli::ParseResult grok = ainiux::cli::parse_args(5, const_cast<char**>(grok_argv));
    check(grok.error.ok(), "grok alias args parse");
    ainiux::provider::ContextResult grok_ctx = ainiux::provider::build_context(grok.options);
    check(grok_ctx.error.ok(), "grok alias context builds");
    check(grok_ctx.context.profile.name == "xai", "grok alias resolves to xai");
    check(grok_ctx.context.base_url == "https://api.x.ai/v1", "xai base URL selected");

    const char* kimi_argv[] = {"ainiux", "--provider", "kimi", "--list-models", "--header", "Authorization: Bearer test"};
    ainiux::cli::ParseResult kimi = ainiux::cli::parse_args(6, const_cast<char**>(kimi_argv));
    check(kimi.error.ok(), "kimi alias args parse");
    ainiux::provider::ContextResult kimi_ctx = ainiux::provider::build_context(kimi.options);
    check(kimi_ctx.error.ok(), "kimi alias context builds");
    check(kimi_ctx.context.profile.name == "moonshot", "kimi alias resolves to moonshot");

    const char* llama_argv[] = {"ainiux", "llama.cpp", "--list-models"};
    ainiux::cli::ParseResult llama = ainiux::cli::parse_args(3, const_cast<char**>(llama_argv));
    check(llama.error.ok(), "llama.cpp alias args parse");
    ainiux::provider::ContextResult llama_ctx = ainiux::provider::build_context(llama.options);
    check(llama_ctx.error.ok(), "llama.cpp alias context builds");
    check(llama_ctx.context.profile.name == "llamacpp", "llama.cpp alias resolves to llamacpp");
    check(llama_ctx.context.profile.local_endpoint, "llamacpp is marked local");

    const char* vllm_argv[] = {"ainiux", "vllm", "--list-models"};
    ainiux::cli::ParseResult vllm = ainiux::cli::parse_args(3, const_cast<char**>(vllm_argv));
    check(vllm.error.ok(), "vllm shortcut args parse");
    ainiux::provider::ContextResult vllm_ctx = ainiux::provider::build_context(vllm.options);
    check(vllm_ctx.error.ok(), "vllm context builds");
    check(vllm_ctx.context.api_key == "token-abc123", "vllm uses configured dummy API key");

    const char* sglang_argv[] = {"ainiux", "sglang", "--list-models"};
    ainiux::cli::ParseResult sglang = ainiux::cli::parse_args(3, const_cast<char**>(sglang_argv));
    check(sglang.error.ok(), "sglang shortcut args parse");
    ainiux::provider::ContextResult sglang_ctx = ainiux::provider::build_context(sglang.options);
    check(sglang_ctx.error.ok(), "sglang context builds");
    check(sglang_ctx.context.profile.name == "sglang", "sglang profile selected");
    check(sglang_ctx.context.base_url == "http://localhost:30000/v1", "sglang defaults to localhost:30000");
    check(sglang_ctx.context.profile.local_endpoint, "sglang is marked local");
    check(ainiux::provider::needs_interactive_model_selection(sglang_ctx.context),
          "sglang without a model requires interactive model discovery");

    const char* deepinfra_argv[] = {"ainiux", "--provider", "deepinfra", "--list-models", "--header", "Authorization: Bearer test"};
    ainiux::cli::ParseResult deepinfra = ainiux::cli::parse_args(6, const_cast<char**>(deepinfra_argv));
    check(deepinfra.error.ok(), "deepinfra args parse");
    ainiux::provider::ContextResult deepinfra_ctx = ainiux::provider::build_context(deepinfra.options);
    check(deepinfra_ctx.error.ok(), "deepinfra context builds");
    check(deepinfra_ctx.context.profile.key_envs.size() >= 2 && deepinfra_ctx.context.profile.key_envs[1] == "DEEPINFRA_TOKEN",
          "deepinfra registers alternate token env var");

    const char* zai_argv[] = {"ainiux", "--provider", "z.ai", "--list-models", "--header", "Authorization: Bearer test"};
    ainiux::cli::ParseResult zai = ainiux::cli::parse_args(6, const_cast<char**>(zai_argv));
    check(zai.error.ok(), "Z.AI alias args parse");
    ainiux::provider::ContextResult zai_ctx = ainiux::provider::build_context(zai.options);
    check(zai_ctx.error.ok(), "Z.AI alias context builds");
    check(zai_ctx.context.profile.name == "zai", "z.ai alias resolves to zai");
    check(zai_ctx.context.base_url == "https://api.z.ai/api/paas/v4", "Z.AI base URL selected");
    check(zai_ctx.context.chat_url == "https://api.z.ai/api/paas/v4/chat/completions",
          "Z.AI Chat Completions URL selected");
    ainiux::provider::ModelsResult zai_models;
    ainiux::Error zai_models_error = ainiux::provider::list_models(zai_ctx.context, zai_models);
    check(zai_models_error.code == ainiux::ErrorCode::UnsupportedFeature,
          "Z.AI rejects undocumented model listing before transport");

    const char* qwen_argv[] = {"ainiux", "qwen", "--list-models", "--header", "Authorization: Bearer test"};
    ainiux::cli::ParseResult qwen = ainiux::cli::parse_args(5, const_cast<char**>(qwen_argv));
    check(qwen.error.ok(), "Qwen shortcut args parse");
    ainiux::provider::ContextResult qwen_ctx = ainiux::provider::build_context(qwen.options);
    check(qwen_ctx.error.ok(), "Qwen context builds");
    check(qwen_ctx.context.profile.name == "qwen", "Qwen shortcut resolves to qwen");
    check(qwen_ctx.context.base_url == "https://dashscope-intl.aliyuncs.com/compatible-mode/v1",
          "Qwen selects the global Model Studio base URL");
    check(qwen_ctx.context.models_url ==
              "https://dashscope-intl.aliyuncs.com/compatible-mode/v1/models",
          "Qwen model-list URL selected");
    check(qwen_ctx.context.profile.key_envs.front() == "DASHSCOPE_API_KEY",
          "Qwen uses the documented Model Studio key environment variable");

    const auto opengateway = std::find_if(
        profiles.begin(), profiles.end(),
        [](const ainiux::provider::Profile& profile) { return profile.name == "opengateway"; });
    check(opengateway != profiles.end() &&
              opengateway->base_url == "https://apis.opengateway.ai/v1" &&
              opengateway->capabilities.chat_completions &&
              opengateway->capabilities.responses_api &&
              opengateway->capabilities.images &&
              !opengateway->aliases.empty() && opengateway->aliases.front() == "open-gateway",
          "opengateway is registered with chat, Responses, images, and open-gateway alias");
}

void test_provider_responses_unsupported_and_override() {
    const char* unsupported_argv[] = {"ainiux", "--provider", "openrouter", "--api", "responses", "-p", "hello", "--header", "Authorization: Bearer test"};
    ainiux::cli::ParseResult unsupported = ainiux::cli::parse_args(9, const_cast<char**>(unsupported_argv));
    check(unsupported.error.ok(), "unsupported Responses args parse");
    ainiux::provider::ContextResult unsupported_ctx = ainiux::provider::build_context(unsupported.options);
    check(!unsupported_ctx.error.ok(), "chat-only provider rejects built-in Responses API");
    check(unsupported_ctx.error.code == ainiux::ErrorCode::UnsupportedFeature, "Responses rejection uses unsupported feature error");

    const char* override_argv[] = {"ainiux", "--provider", "openrouter", "--api", "responses", "--responses-url", "https://example.test/v1/responses", "-p", "hello", "--header", "Authorization: Bearer test"};
    ainiux::cli::ParseResult override = ainiux::cli::parse_args(11, const_cast<char**>(override_argv));
    check(override.error.ok(), "Responses override args parse");
    ainiux::provider::ContextResult override_ctx = ainiux::provider::build_context(override.options);
    check(override_ctx.error.ok(), "Responses override context builds");
    check(override_ctx.context.responses_url == "https://example.test/v1/responses", "Responses override endpoint selected");
    check(ainiux::provider::capabilities_for(override_ctx.context).responses_api, "Responses override reports capability");
}

void test_provider_reasoning_request_compatibility() {
    const auto context_for = [](ainiux::ReasoningProtocol protocol,
                                const ainiux::ReasoningSelection& selection,
                                ainiux::provider::ApiKind api) {
        ainiux::provider::RequestContext context;
        context.profile.name = "custom_openai_chat";
        context.api_kind = api;
        context.options.model = "mock-model";
        context.options.reasoning = selection;
        context.options.reasoning_explicit = !selection.is_auto();
        ainiux::ModelCapability capability;
        capability.id = "test-capability";
        capability.provider = "any";
        capability.api = "any";
        capability.model_regex = "^mock-model$";
        capability.priority = 100;
        capability.reasoning_protocol = protocol;
        capability.load_order = 1;
        context.options.model_catalog.models.push_back(capability);
        return context;
    };
    const auto chat_context = [&](ainiux::ReasoningProtocol protocol,
                                  const ainiux::ReasoningSelection& selection) {
        return context_for(protocol,
                           selection,
                           ainiux::provider::ApiKind::ChatCompletions);
    };

    ainiux::provider::RequestContext context =
        chat_context(ainiux::ReasoningProtocol::OpenAiEffort,
                     ainiux::ReasoningSelection::automatic());
    ainiux::json::Value request = serialized_request_json(context);
    check(field(request, "reasoning_effort") == nullptr &&
              field(request, "reasoning") == nullptr,
          "Auto omits reasoning fields");

    context = chat_context(ainiux::ReasoningProtocol::DeepSeek,
                           ainiux::ReasoningSelection::named("high"));
    context.profile.name = "openrouter";
    check(ainiux::provider::matched_model_capability(context) != nullptr,
          "OpenRouter transport matches a provider-neutral model family");
    request = serialized_request_json(context);
    const ainiux::json::Value* routed_reasoning = field(request, "reasoning");
    check_string_field(routed_reasoning, "effort", "high",
                       "OpenRouter transport keeps the OpenRouter reasoning wire format");
    check(field(request, "thinking") == nullptr &&
              field(request, "reasoning_effort") == nullptr,
          "OpenRouter does not use the matched model's native reasoning fields");

    context = chat_context(ainiux::ReasoningProtocol::DeepSeek,
                           ainiux::ReasoningSelection::named("high"));
    context.profile.name = "opengateway";
    request = serialized_request_json(context);
    check_string_field(request, "reasoning_effort", "high",
                       "OpenGateway transport uses Chat Completions reasoning_effort");
    check(field(request, "thinking") == nullptr && field(request, "reasoning") == nullptr,
          "OpenGateway does not use the matched model's native reasoning fields");
    context.api_kind = ainiux::provider::ApiKind::Responses;
    request = serialized_request_json(context);
    check_string_field(field(request, "reasoning"), "effort", "high",
                       "OpenGateway Responses uses reasoning.effort");
    check(field(request, "reasoning_effort") == nullptr &&
              field(request, "thinking") == nullptr,
          "OpenGateway Responses omits Chat Completions and native thinking fields");

    context = chat_context(ainiux::ReasoningProtocol::OpenAiEffort,
                           ainiux::ReasoningSelection::named("ultra"));
    request = serialized_request_json(context);
    check_string_field(request, "reasoning_effort", "ultra",
                       "OpenAI Chat passes an unknown named effort through unchanged");

    context = context_for(ainiux::ReasoningProtocol::OpenAiEffort,
                          ainiux::ReasoningSelection::token_budget(4096),
                          ainiux::provider::ApiKind::Responses);
    request = serialized_request_json(context);
    const ainiux::json::Value* reasoning = field(request, "reasoning");
    check_number_field(reasoning, "effort", 4096.0,
                       "OpenAI Responses preserves an exact numeric selection without approximation");

    context = chat_context(ainiux::ReasoningProtocol::OpenRouter,
                           ainiux::ReasoningSelection::token_budget(2048));
    request = serialized_request_json(context);
    reasoning = field(request, "reasoning");
    check_number_field(reasoning, "max_tokens", 2048.0,
                       "OpenRouter uses exact reasoning.max_tokens budgets");
    context.options.reasoning = ainiux::ReasoningSelection::named("xhigh");
    request = serialized_request_json(context);
    check_string_field(field(request, "reasoning"), "effort", "xhigh",
                       "OpenRouter preserves named efforts");

    context = chat_context(ainiux::ReasoningProtocol::GenericThinking,
                           ainiux::ReasoningSelection::named("ultra"));
    request = serialized_request_json(context);
    check_bool_field(request, "enable_thinking", true,
                     "generic reasoning enables thinking for a named value");
    check_string_field(request, "thinking_budget", "ultra",
                       "generic reasoning passes an unknown value through");

    context = chat_context(ainiux::ReasoningProtocol::GeminiEffort,
                           ainiux::ReasoningSelection::token_budget(8192));
    request = serialized_request_json(context);
    check_number_field(request, "reasoning_effort", 8192.0,
                       "Gemini effort protocol preserves an exact manual value");

    context = chat_context(ainiux::ReasoningProtocol::GeminiThinkingLevel,
                           ainiux::ReasoningSelection::named("high"));
    request = serialized_request_json(context);
    const ainiux::json::Value* generation_config =
        field(request, "generation_config");
    const ainiux::json::Value* thinking_config = generation_config;
    check_string_field(thinking_config, "thinking_level", "high",
                       "Gemini native protocol uses generation_config.thinking_level");

    context = chat_context(ainiux::ReasoningProtocol::GemmaThinkingLevel,
                           ainiux::ReasoningSelection::named("enabled"));
    request = serialized_request_json(context);
    const ainiux::json::Value* chat_template_kwargs =
        field(request, "chat_template_kwargs");
    check_bool_field(chat_template_kwargs, "enable_thinking", true,
                     "Gemma enables thinking through chat template kwargs");
    context.options.reasoning = ainiux::ReasoningSelection::named("none");
    request = serialized_request_json(context);
    check_bool_field(field(request, "chat_template_kwargs"), "enable_thinking", false,
                     "Gemma disables thinking through chat template kwargs");

    context = chat_context(ainiux::ReasoningProtocol::AnthropicBudget,
                           ainiux::ReasoningSelection::token_budget(2048));
    request = serialized_request_json(context);
    const ainiux::json::Value* thinking = field(request, "thinking");
    check_string_field(thinking, "type", "enabled",
                       "Anthropic exact budgets enable thinking");
    check_number_field(thinking, "budget_tokens", 2048.0,
                       "Anthropic exact budgets are not converted");
    context.options.reasoning = ainiux::ReasoningSelection::named("ultra");
    request = serialized_request_json(context);
    check_string_field(field(request, "thinking"), "budget_tokens", "ultra",
                       "Anthropic passes an unknown manual budget to the server");
    context.options.reasoning = ainiux::ReasoningSelection::named("none");
    request = serialized_request_json(context);
    check_string_field(field(request, "thinking"), "type", "disabled",
                       "Anthropic maps a documented disable value to disabled thinking");

    context = chat_context(ainiux::ReasoningProtocol::AnthropicEffort,
                           ainiux::ReasoningSelection::named("xhigh"));
    request = serialized_request_json(context);
    const ainiux::json::Value* output_config = field(request, "output_config");
    check_string_field(output_config, "effort", "xhigh",
                       "newer Anthropic models use output_config.effort");
    check(field(request, "thinking") == nullptr,
          "Anthropic effort does not emit a legacy manual thinking budget");
    context.options.reasoning = ainiux::ReasoningSelection::token_budget(64000);
    request = serialized_request_json(context);
    output_config = field(request, "output_config");
    const ainiux::json::Value* task_budget = field(output_config, "task_budget");
    check_string_field(task_budget, "type", "tokens",
                       "Anthropic numeric reasoning selects a token task budget");
    check_number_field(task_budget, "total", 64000.0,
                       "Anthropic task budget preserves the exact token total");

    ainiux::cli::Options catalog_options;
    ainiux::config::ParseResult models = ainiux::config::read_file("config/models.conf");
    check(models.error.ok() &&
              ainiux::config::apply_models_document(models.document, catalog_options).ok(),
          "bundled models.conf loads for Anthropic reasoning wire checks");
    const auto catalog_chat = [&](const std::string& model,
                                  const ainiux::ReasoningSelection& selection) {
        ainiux::provider::RequestContext catalog_context;
        catalog_context.profile.name = "anthropic";
        catalog_context.api_kind = ainiux::provider::ApiKind::ChatCompletions;
        catalog_context.options.model = model;
        catalog_context.options.model_catalog = catalog_options.model_catalog;
        catalog_context.options.reasoning = selection;
        catalog_context.options.reasoning_explicit = true;
        return catalog_context;
    };
    request = serialized_request_json(
        catalog_chat("claude-opus-5-5", ainiux::ReasoningSelection::named("medium")));
    check_string_field(field(request, "output_config"), "effort", "medium",
                       "Opus 5.5 named effort is output_config.effort");
    check(field(request, "thinking") == nullptr,
          "Opus 5.5 does not send a legacy thinking.budget_tokens field");
    request = serialized_request_json(
        catalog_chat("anthropic/claude-opus-5.5",
                     ainiux::ReasoningSelection::named("high")));
    check_string_field(field(request, "output_config"), "effort", "high",
                       "dotted Opus 5.5 ids keep the effort protocol");
    request = serialized_request_json(
        catalog_chat("claude-opus-4.8", ainiux::ReasoningSelection::token_budget(8192)));
    check_number_field(field(request, "thinking"), "budget_tokens", 8192.0,
                       "older Claude families still send thinking.budget_tokens");
    check(field(request, "output_config") == nullptr,
          "older Claude token-budget models omit output_config.effort");

    context = chat_context(ainiux::ReasoningProtocol::ThinkingToggle,
                           ainiux::ReasoningSelection::named("ultra"));
    request = serialized_request_json(context);
    check_string_field(field(request, "thinking"), "type", "ultra",
                       "toggle protocol forwards an unknown named value");
    context.options.reasoning = ainiux::ReasoningSelection::named("off");
    request = serialized_request_json(context);
    check_string_field(field(request, "thinking"), "type", "disabled",
                       "toggle protocol recognizes disable values");

    context = chat_context(ainiux::ReasoningProtocol::OpenAiEffort,
                           ainiux::ReasoningSelection::named("off"));
    request = serialized_request_json(context);
    check_string_field(request, "reasoning_effort", "none",
                       "unmatched semantic off uses OpenAI's disabled effort shape");
    context = chat_context(ainiux::ReasoningProtocol::OpenRouter,
                           ainiux::ReasoningSelection::named("off"));
    request = serialized_request_json(context);
    check_bool_field(field(request, "reasoning"), "enabled", false,
                     "unmatched semantic off uses OpenRouter's disabled object");
    context = chat_context(ainiux::ReasoningProtocol::Hy3Template,
                           ainiux::ReasoningSelection::named("off"));
    request = serialized_request_json(context);
    check_string_field(field(field(request, "extra_body"), "chat_template_kwargs"),
                       "reasoning_effort", "no_think",
                       "unmatched semantic off uses HY3's no_think value");

    context = chat_context(ainiux::ReasoningProtocol::QwenChat,
                           ainiux::ReasoningSelection::named("enabled"));
    request = serialized_request_json(context);
    chat_template_kwargs = field(request, "chat_template_kwargs");
    check_bool_field(chat_template_kwargs, "enable_thinking", true,
                     "Qwen Chat enables thinking through chat template kwargs");
    context.options.reasoning = ainiux::ReasoningSelection::named("none");
    request = serialized_request_json(context);
    check_bool_field(field(request, "chat_template_kwargs"), "enable_thinking", false,
                     "Qwen Chat disables thinking through chat template kwargs");
    check(field(request, "enable_thinking") == nullptr &&
              field(request, "thinking_budget") == nullptr,
          "Qwen Chat does not send unsupported top-level effort fields");

    context = chat_context(ainiux::ReasoningProtocol::QwenChatEffort,
                           ainiux::ReasoningSelection::automatic());
    request = serialized_request_json(context);
    check(field(request, "chat_template_kwargs") == nullptr &&
              field(request, "reasoning_effort") == nullptr,
          "Qwen Chat effort omits fields for Auto");
    context.options.reasoning = ainiux::ReasoningSelection::named("none");
    context.options.reasoning_explicit = true;
    request = serialized_request_json(context);
    check_bool_field(field(request, "chat_template_kwargs"), "enable_thinking", false,
                     "Qwen Chat effort disables thinking through chat template kwargs");
    check(field(request, "reasoning_effort") == nullptr &&
              field(field(request, "chat_template_kwargs"), "reasoning_effort") == nullptr,
          "Qwen Chat effort omits reasoning_effort when thinking is off");
    context.options.reasoning = ainiux::ReasoningSelection::named("medium");
    request = serialized_request_json(context);
    chat_template_kwargs = field(request, "chat_template_kwargs");
    check_bool_field(chat_template_kwargs, "enable_thinking", true,
                     "Qwen Chat effort enables thinking for a named effort");
    check_string_field(chat_template_kwargs, "reasoning_effort", "medium",
                       "Qwen Chat effort puts reasoning_effort in chat template kwargs");
    check_string_field(request, "reasoning_effort", "medium",
                       "Qwen Chat effort also sends top-level reasoning_effort");
    context.options.reasoning = ainiux::ReasoningSelection::named("xhigh");
    request = serialized_request_json(context);
    check_string_field(field(request, "chat_template_kwargs"), "reasoning_effort", "xhigh",
                       "Qwen Chat effort preserves xhigh without remapping");
    check_string_field(request, "reasoning_effort", "xhigh",
                       "Qwen Chat effort sends xhigh at the top level");

    context = context_for(ainiux::ReasoningProtocol::QwenResponses,
                          ainiux::ReasoningSelection::named("max"),
                          ainiux::provider::ApiKind::Responses);
    request = serialized_request_json(context);
    check_string_field(field(request, "reasoning"), "effort", "max",
                       "Qwen Responses uses reasoning.effort");

    context = chat_context(ainiux::ReasoningProtocol::DeepSeek,
                           ainiux::ReasoningSelection::named("medium"));
    request = serialized_request_json(context);
    check_string_field(field(request, "thinking"), "type", "enabled",
                       "DeepSeek enables thinking for a named value");
    check_string_field(request, "reasoning_effort", "medium",
                       "DeepSeek preserves named efforts without remapping");
    context.options.reasoning = ainiux::ReasoningSelection::named("none");
    request = serialized_request_json(context);
    check_string_field(field(request, "thinking"), "type", "disabled",
                       "DeepSeek recognizes none");
    check(field(request, "reasoning_effort") == nullptr,
          "DeepSeek omits effort when disabled");

    context = chat_context(ainiux::ReasoningProtocol::KimiEffort,
                           ainiux::ReasoningSelection::named("max"));
    request = serialized_request_json(context);
    check_string_field(request, "reasoning_effort", "max",
                       "Kimi effort protocol preserves max");
    context.options.reasoning = ainiux::ReasoningSelection::named("off");
    request = serialized_request_json(context);
    check_string_field(request, "reasoning_effort", "off",
                       "Kimi effort protocol keeps semantic off as off");

    context = chat_context(ainiux::ReasoningProtocol::Zai,
                           ainiux::ReasoningSelection::named("xhigh"));
    request = serialized_request_json(context);
    check_string_field(request, "reasoning_effort", "xhigh",
                       "Z.AI preserves an unknown effort without conversion");
    check_string_field(field(request, "thinking"), "type", "enabled",
                       "Z.AI enables thinking for explicit effort");

    context = chat_context(ainiux::ReasoningProtocol::XaiEffort,
                           ainiux::ReasoningSelection::named("xhigh"));
    request = serialized_request_json(context);
    check_string_field(field(request, "reasoning"), "effort", "xhigh",
                       "xAI preserves named effort values in reasoning.effort");

    context = context_for(ainiux::ReasoningProtocol::MiniMaxResponses,
                          ainiux::ReasoningSelection::named("high"),
                          ainiux::provider::ApiKind::Responses);
    request = serialized_request_json(context);
    check_string_field(field(request, "reasoning"), "effort", "high",
                       "MiniMax Responses uses reasoning.effort");

    context = chat_context(ainiux::ReasoningProtocol::NemotronTemplate,
                           ainiux::ReasoningSelection::token_budget(3072));
    request = serialized_request_json(context);
    const ainiux::json::Value* template_kwargs = field(request, "chat_template_kwargs");
    check_bool_field(template_kwargs, "enable_thinking", true,
                     "Nemotron enables thinking in chat template kwargs");
    check_number_field(template_kwargs, "reasoning_budget", 3072.0,
                       "Nemotron preserves exact reasoning budgets");

    context = chat_context(ainiux::ReasoningProtocol::Hy3Template,
                           ainiux::ReasoningSelection::named("ultra"));
    request = serialized_request_json(context);
    const ainiux::json::Value* extra_body = field(request, "extra_body");
    template_kwargs = field(extra_body, "chat_template_kwargs");
    check_string_field(template_kwargs, "reasoning_effort", "ultra",
                       "Hy3 forwards named reasoning in chat template kwargs");

    context = chat_context(ainiux::ReasoningProtocol::None,
                           ainiux::ReasoningSelection::named("high"));
    request = serialized_request_json(context);
    check(field(request, "reasoning") == nullptr &&
              field(request, "reasoning_effort") == nullptr &&
              field(request, "thinking") == nullptr,
          "none protocol omits reasoning controls");

    context = chat_context(ainiux::ReasoningProtocol::OpenAiEffort,
                           ainiux::ReasoningSelection::named("high"));
    context.options.model_catalog.models.front().temperature =
        ainiux::TemperatureSupport::ReasoningNoneOnly;
    context.options.has_temperature = true;
    context.options.temperature = 0.7;
    request = serialized_request_json(context);
    check_number_field(request, "temperature", 0.7,
                       "explicit temperature remains serialized when catalog metadata warns");
    check(!ainiux::provider::reasoning_temperature_advisory(context).empty(),
          "explicit unsupported temperature produces an advisory");
    context.options.reasoning = ainiux::ReasoningSelection::named("none");
    check(ainiux::provider::reasoning_temperature_advisory(context).empty(),
          "reasoning=none satisfies conditional GPT-5 temperature support");
}

void test_provider_unicode_request_serialization() {
    ainiux::provider::RequestContext context;
    context.options.model = "mock-model";
    context.options.stream = false;
    const std::string unicode = u8"مرحبا 你好 👨‍👩‍👧‍👦";
    std::vector<ainiux::provider::Message> messages = {{"user", unicode}};
    const std::string request = ainiux::provider::serialize_chat_request(context, messages);
    ainiux::json::ParseResult parsed = ainiux::json::parse(request);
    check(parsed.error.ok(), "Unicode chat request serializes to valid JSON");
    const ainiux::json::Value* content = parsed.value.get("messages");
    content = content == nullptr ? nullptr : content->at(0);
    content = content == nullptr ? nullptr : content->get("content");
    check(content != nullptr && content->is_string() && content->string == unicode,
          "Unicode chat request preserves Arabic, Chinese, and emoji message text");
}

void test_openrouter_session_stickiness_serialization() {
    ainiux::provider::RequestContext context;
    context.profile.name = "openrouter";
    context.base_url = "https://openrouter.ai/api/v1";
    context.options.model = "anthropic/claude-sonnet";
    context.options.stream = false;
    context.routing_session_id = "ainiux-test-session";
    const std::vector<ainiux::provider::Message> messages = {{"user", "hello"}};

    ainiux::json::ParseResult parsed = ainiux::json::parse(
        ainiux::provider::serialize_chat_request(context, messages));
    check(parsed.error.ok(), "OpenRouter sticky-session chat request is valid JSON");
    const ainiux::json::Value* session_id = parsed.value.get("session_id");
    check(session_id != nullptr && session_id->is_string() &&
              session_id->string == "ainiux-test-session",
          "OpenRouter chat request includes its opaque session id");

    ainiux::provider::ToolConversation conversation;
    conversation.messages = messages;
    const std::vector<ainiux::provider::FunctionDefinition> tools = {
        {"read_file", "Read a file", R"({"type":"object","properties":{}})"}};
    parsed = ainiux::json::parse(
        ainiux::provider::serialize_tool_request(context, conversation, tools));
    session_id = parsed.error.ok() ? parsed.value.get("session_id") : nullptr;
    check(parsed.error.ok() && session_id != nullptr && session_id->is_string() &&
              session_id->string == "ainiux-test-session",
          "OpenRouter native tool rounds retain the same session id");

    context.profile.name = "deepseek";
    parsed = ainiux::json::parse(
        ainiux::provider::serialize_chat_request(context, messages));
    check(parsed.error.ok() && parsed.value.get("session_id") == nullptr,
          "non-OpenRouter requests omit routing session ids");

    context.profile.name = "openrouter";
    context.base_url = "https://gateway.example/v1";
    parsed = ainiux::json::parse(
        ainiux::provider::serialize_chat_request(context, messages));
    check(parsed.error.ok() && parsed.value.get("session_id") == nullptr,
          "custom endpoints using the OpenRouter profile omit routing session ids");

    const std::string generated = ainiux::provider::new_routing_session_id();
    const std::string next = ainiux::provider::new_routing_session_id();
    check(generated.rfind("ainiux-", 0) == 0 && generated.size() <= 256 &&
              generated != next,
          "generated routing session ids are opaque, bounded, and distinct");
}

void test_native_tool_protocols() {
    ainiux::provider::RequestContext context;
    context.options.model = "mock-model";
    context.options.stream = false;
    context.api_kind = ainiux::provider::ApiKind::ChatCompletions;
    ainiux::provider::ToolConversation conversation;
    conversation.messages = {{"system", "trusted"}, {"user", "review"}};
    conversation.continuation_items_json = {
        R"({"role":"assistant","content":null,"reasoning_details":[{"type":"reasoning.encrypted","data":"opaque"}],"tool_calls":[{"id":"call_1","type":"function","function":{"name":"read_file","arguments":"{\"path\":\"a.cpp\"}"}}]})",
        R"({"role":"tool","tool_call_id":"call_1","content":"{\"ok\":true}"})"};
    const std::vector<ainiux::provider::FunctionDefinition> definitions = {
        {"read_file", "Read source", R"({"type":"object","properties":{"path":{"type":"string"}},"required":["path"],"additionalProperties":false})"}};
    ainiux::json::ParseResult parsed = ainiux::json::parse(
        ainiux::provider::serialize_tool_request(context, conversation, definitions));
    check(parsed.error.ok(), "Chat native tool request is valid JSON");
    const ainiux::json::Value* messages = parsed.value.get("messages");
    check(messages != nullptr && messages->is_array() && messages->array.size() == 4,
          "Chat native tool request replays assistant call and tool result");
    const ainiux::json::Value* tools = parsed.value.get("tools");
    check(tools != nullptr && tools->is_array() && tools->array.size() == 1,
          "Chat native tool request serializes function definitions");

    const std::string chat_body =
        R"({"model":"mock-model","choices":[{"finish_reason":"tool_calls","message":{"role":"assistant","content":null,"reasoning_details":[{"type":"reasoning.encrypted","data":"opaque"}],"tool_calls":[{"id":"one","type":"function","function":{"name":"read_file","arguments":"{\"path\":\"a.cpp\"}"}},{"id":"two","type":"function","function":{"name":"glob","arguments":"{\"pattern\":\"**/*.cpp\"}"}}]}}]})";
    ainiux::provider::ToolRoundResult round;
    ainiux::Error error = ainiux::provider::parse_tool_response(context, chat_body, round, false);
    check(error.ok() && round.tool_calls.size() == 2 && round.tool_calls[1].name == "glob",
          "Chat native tool parser preserves parallel ordered calls");
    check(round.continuation_items_json.front().find("reasoning_details") != std::string::npos,
          "Chat native tool parser preserves opaque reasoning details");
    check(round.reasoning_text.empty(),
          "Chat native tool parser does not expose encrypted reasoning");

    const std::string readable_chat_body =
        R"({"choices":[{"message":{"role":"assistant","content":null,"reasoning_content":"inspect the file","tool_calls":[{"id":"r1","type":"function","function":{"name":"read_file","arguments":"{}"}}]}}]})";
    std::string reasoning_delta;
    error = ainiux::provider::parse_tool_response(
        context, readable_chat_body, round, false,
        [&](const std::string& delta) {
            reasoning_delta += delta;
            return ainiux::ok_error();
        });
    check(error.ok() && round.reasoning_text == "inspect the file" &&
              reasoning_delta == round.reasoning_text,
          "non-streamed native Chat exposes readable reasoning and callback text");

    const std::string chat_stream =
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_\",\"function\":{\"name\":\"read_\",\"arguments\":\"{\\\"path\\\":\"}}]},\"finish_reason\":null}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"9\",\"function\":{\"name\":\"file\",\"arguments\":\"\\\"a.cpp\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
        "data: [DONE]\n\n";
    error = ainiux::provider::parse_tool_response(context, chat_stream, round, true);
    check(error.ok() && round.tool_calls.size() == 1 && round.tool_calls[0].id == "call_9" &&
              round.tool_calls[0].name == "read_file" &&
              round.tool_calls[0].arguments_json == R"({"path":"a.cpp"})",
          "fragmented streamed Chat tool call assembles id, name, and arguments by index");

    const std::string gemini_stream =
        "data: {\"choices\":[{\"delta\":{\"role\":\"assistant\",\"tool_calls\":[{"
        "\"id\":\"function-call-1\",\"type\":\"function\","
        "\"extra_content\":{\"google\":{\"thought_signature\":\"sig\"}},"
        "\"function\":{\"name\":\"web_search\",\"arguments\":\"{\\\"query\\\":\\\"Gemini image API\\\"}\"}}]}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"role\":\"assistant\"},\"finish_reason\":\"stop\"}]}\n\n"
        "data: [DONE]\n\n";
    error = ainiux::provider::parse_tool_response(context, gemini_stream, round, true);
    check(error.ok() && round.tool_calls.size() == 1 &&
              round.tool_calls[0].id == "function-call-1" &&
              round.tool_calls[0].name == "web_search" &&
              round.tool_calls[0].arguments_json == R"({"query":"Gemini image API"})",
          "Gemini streamed tool calls without index assemble as one function call");
    check(!round.continuation_items_json.empty() &&
              round.continuation_items_json.front().find("thought_signature") !=
                  std::string::npos,
          "Gemini streamed thought_signature is preserved for the next turn");

    const std::string gemini_two_calls =
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":["
        "{\"id\":\"a\",\"type\":\"function\",\"function\":{\"name\":\"web_search\",\"arguments\":\"{}\"}},"
        "{\"id\":\"b\",\"type\":\"function\",\"function\":{\"name\":\"fetch\",\"arguments\":\"{}\"}}]}}]}\n\n"
        "data: [DONE]\n\n";
    error = ainiux::provider::parse_tool_response(context, gemini_two_calls, round, true);
    check(error.ok() && round.tool_calls.size() == 2 &&
              round.tool_calls[0].id == "a" && round.tool_calls[1].id == "b" &&
              round.tool_calls[1].name == "fetch",
          "Gemini streamed tool calls without index keep distinct ids");

    const std::string reasoning_chat_stream =
        "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"inspect \"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"reasoning_details\":[{\"type\":\"reasoning.text\",\"text\":\"carefully\"}]}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"c1\",\"function\":{\"name\":\"read_file\",\"arguments\":\"{}\"}}]}}]}\n\n"
        "data: [DONE]\n\n";
    reasoning_delta.clear();
    error = ainiux::provider::parse_tool_response(
        context, reasoning_chat_stream, round, true,
        [&](const std::string& delta) {
            reasoning_delta += delta;
            return ainiux::ok_error();
        });
    check(error.ok() && round.reasoning_text == "inspect carefully" &&
              reasoning_delta == round.reasoning_text,
          "streamed native Chat exposes DeepSeek/OpenRouter readable reasoning deltas");

    context.api_kind = ainiux::provider::ApiKind::Responses;
    context.options.api = "responses";
    parsed = ainiux::json::parse(
        ainiux::provider::serialize_tool_request(context, conversation, definitions));
    check(parsed.error.ok(), "Responses native tool request is valid JSON");
    const ainiux::json::Value* input = parsed.value.get("input");
    check(input != nullptr && input->is_array() && input->array.size() == 3,
          "Responses native request preserves continuation items in input");
    tools = parsed.value.get("tools");
    check(tools != nullptr && tools->at(0) != nullptr && tools->at(0)->get("function") == nullptr &&
              tools->at(0)->get("name") != nullptr,
          "Responses native definitions use the Responses function shape");
    const ainiux::json::Value* strict = tools->at(0)->get("strict");
    check(strict != nullptr && strict->type == ainiux::json::Value::Type::Bool && !strict->boolean,
          "Responses function tools set strict=false so optional properties stay valid");

    const std::string responses_body =
        R"({"model":"mock-model","status":"completed","output":[{"type":"reasoning","id":"r1","encrypted_content":"opaque"},{"type":"function_call","id":"fc1","call_id":"call_7","name":"search_text","arguments":"{\"query\":\"auth\"}"}]})";
    error = ainiux::provider::parse_tool_response(context, responses_body, round, false);
    check(error.ok() && round.tool_calls.size() == 1 && round.tool_calls[0].id == "call_7" &&
              round.continuation_items_json.size() == 2,
          "Responses parser preserves reasoning and function_call output items");
    check(round.reasoning_text.empty(),
          "Responses parser omits opaque encrypted reasoning");
    ainiux::provider::append_tool_results(context, round.tool_calls,
                                          {R"({"ok":true})"}, conversation);
    check(conversation.continuation_items_json.back().find("function_call_output") !=
                  std::string::npos &&
              conversation.continuation_items_json.back().find("call_7") !=
                  std::string::npos,
          "Responses tool results replay as function_call_output with call_id");

    const std::string responses_reasoning_body =
        R"({"status":"completed","output":[{"type":"reasoning","summary":[{"type":"summary_text","text":"check callers"}]},{"type":"function_call","call_id":"call_8","name":"search_text","arguments":"{}"}]})";
    error = ainiux::provider::parse_tool_response(
        context, responses_reasoning_body, round, false);
    check(error.ok() && round.reasoning_text == "check callers",
          "Responses native tool parser exposes readable reasoning summaries");

    const std::string responses_text_body =
        R"({"model":"mock-model","status":"completed","output":[{"type":"message","role":"assistant","content":[{"type":"output_text","text":"first"}]},{"type":"message","role":"assistant","content":[{"type":"output_text","text":" second"}]}]})";
    error = ainiux::provider::parse_tool_response(context, responses_text_body, round, false);
    check(error.ok() && round.content == "first second",
          "Responses native tool parser accumulates text from every output message");

    const std::string responses_reasoning_stream =
        "data: {\"type\":\"response.reasoning_summary_text.delta\",\"output_index\":0,\"delta\":\"check \"}\n\n"
        "data: {\"type\":\"response.reasoning_summary_text.delta\",\"output_index\":0,\"delta\":\"tests\"}\n\n"
        "data: {\"type\":\"response.output_item.done\",\"output_index\":1,\"item\":{\"type\":\"function_call\",\"call_id\":\"call_9\",\"name\":\"search_text\",\"arguments\":\"{}\"}}\n\n";
    reasoning_delta.clear();
    error = ainiux::provider::parse_tool_response(
        context, responses_reasoning_stream, round, true,
        [&](const std::string& delta) {
            reasoning_delta += delta;
            return ainiux::ok_error();
        });
    check(error.ok() && round.reasoning_text == "check tests" &&
              reasoning_delta == round.reasoning_text,
          "streamed Responses reasoning summaries expose readable deltas");

    context.api_kind = ainiux::provider::ApiKind::ChatCompletions;
    const std::string think_body =
        R"({"choices":[{"message":{"role":"assistant","content":"<think>trace supplied</think>\n\nDone"}}]})";
    error = ainiux::provider::parse_tool_response(context, think_body, round, false);
    check(error.ok() && round.reasoning_text == "trace supplied",
          "native tool parser extracts readable think-tag traces");

    const std::string invalid_index_stream =
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0.5,\"id\":\"call\",\"function\":{\"name\":\"read_file\",\"arguments\":\"{}\"}}]}}]}\n\n";
    context.api_kind = ainiux::provider::ApiKind::ChatCompletions;
    error = ainiux::provider::parse_tool_response(context, invalid_index_stream, round, true);
    check(!error.ok(), "native tool stream rejects fractional call indexes");

    const std::string openai_cache_body =
        R"({"usage":{"prompt_tokens":100,"completion_tokens":7,"prompt_tokens_details":{"cached_tokens":80,"cache_write_tokens":12}},"choices":[{"message":{"role":"assistant","content":"done"}}]})";
    error = ainiux::provider::parse_tool_response(
        context, openai_cache_body, round, false);
    check(error.ok() && round.metrics.prompt_tokens == 100 &&
              round.metrics.fresh_prompt_tokens == 20 &&
              round.metrics.cache_read_tokens == 80 &&
              round.metrics.cache_write_tokens == 12 &&
              round.metrics.completion_tokens == 7,
          "OpenAI cache details normalize into fresh/read/write token metrics");

    const std::string deepseek_cache_body =
        R"({"usage":{"prompt_tokens":100,"completion_tokens":9,"prompt_cache_hit_tokens":75,"prompt_cache_miss_tokens":25},"choices":[{"message":{"role":"assistant","content":"done"}}]})";
    error = ainiux::provider::parse_tool_response(
        context, deepseek_cache_body, round, false);
    check(error.ok() && round.metrics.fresh_prompt_tokens == 25 &&
              round.metrics.cache_read_tokens == 75 &&
              round.metrics.cache_write_tokens == -1,
          "DeepSeek hit/miss usage normalizes without inventing cache writes");

    const std::string partial_cache_body =
        R"({"usage":{"prompt_tokens":10,"prompt_tokens_details":{"cached_tokens":20}},"choices":[{"message":{"role":"assistant","content":"done"}}]})";
    error = ainiux::provider::parse_tool_response(
        context, partial_cache_body, round, false);
    check(error.ok() && round.metrics.fresh_prompt_tokens == -1 &&
              round.metrics.cache_read_tokens == 20,
          "inconsistent partial cache usage remains observable without underflow");

    context.api_kind = ainiux::provider::ApiKind::Responses;
    const std::string cached_responses_stream =
        "data: {\"type\":\"response.completed\",\"response\":{\"status\":\"completed\","
        "\"usage\":{\"input_tokens\":40,\"output_tokens\":3,"
        "\"input_tokens_details\":{\"cached_tokens\":30,\"cache_write_tokens\":4}},"
        "\"output\":[{\"type\":\"message\",\"role\":\"assistant\",\"content\":[{"
        "\"type\":\"output_text\",\"text\":\"done\"}]}]}}\n\n";
    error = ainiux::provider::parse_tool_response(
        context, cached_responses_stream, round, true);
    check(error.ok() && round.metrics.prompt_tokens == 40 &&
              round.metrics.fresh_prompt_tokens == 10 &&
              round.metrics.cache_read_tokens == 30 &&
              round.metrics.cache_write_tokens == 4 &&
              round.metrics.completion_tokens == 3,
          "streaming Responses final usage retains normalized cache metrics");
}

void test_openai_defaults_to_responses() {
    const char* argv[] = {"ainiux", "--provider", "openai", "-p", "hello", "--header",
                          "Authorization: Bearer test"};
    ainiux::cli::ParseResult parsed = ainiux::cli::parse_args(7, const_cast<char**>(argv));
    check(parsed.error.ok(), "openai default args parse");
    ainiux::provider::ContextResult ctx = ainiux::provider::build_context(parsed.options);
    check(ctx.error.ok(), "openai default context builds");
    check(ctx.context.api_kind == ainiux::provider::ApiKind::Responses,
          "official openai defaults to Responses");
    check(ainiux::provider::active_request_url(ctx.context) ==
              "https://api.openai.com/v1/responses",
          "official openai uses the Responses URL");

    const char* chat_alias[] = {"ainiux", "--provider", "openai_chat", "-p", "hello", "--header",
                                "Authorization: Bearer test"};
    ainiux::cli::ParseResult chat_parsed =
        ainiux::cli::parse_args(7, const_cast<char**>(chat_alias));
    ainiux::provider::ContextResult chat_ctx =
        ainiux::provider::build_context(chat_parsed.options);
    check(chat_ctx.error.ok() &&
              chat_ctx.context.api_kind == ainiux::provider::ApiKind::ChatCompletions,
          "openai_chat stays on Chat Completions");

    const char* pinned[] = {"ainiux", "--provider", "openai", "--api", "chat", "-p", "hello",
                            "--header", "Authorization: Bearer test"};
    ainiux::cli::ParseResult pinned_parsed = ainiux::cli::parse_args(9, const_cast<char**>(pinned));
    ainiux::provider::ContextResult pinned_ctx =
        ainiux::provider::build_context(pinned_parsed.options);
    check(pinned_ctx.error.ok() &&
              pinned_ctx.context.api_kind == ainiux::provider::ApiKind::ChatCompletions,
          "--api chat keeps official openai on Chat Completions");

    const char* local[] = {"ainiux", "http://localhost:8000", "-p", "hello", "--header",
                           "Authorization: Bearer test"};
    ainiux::cli::ParseResult local_parsed = ainiux::cli::parse_args(6, const_cast<char**>(local));
    ainiux::provider::ContextResult local_ctx =
        ainiux::provider::build_context(local_parsed.options);
    check(local_ctx.error.ok() &&
              local_ctx.context.profile.name == ainiux::provider::names::kCustomOpenAiChat &&
              local_ctx.context.api_kind == ainiux::provider::ApiKind::ChatCompletions,
          "positional custom URL stays on Chat Completions");
}

void test_xai_and_deepseek_accept_responses() {
    ainiux::config::ParseResult models = ainiux::config::read_file("config/models.conf");
    check(models.error.ok(), "bundled models.conf loads for non-OpenAI API defaults");

    const char* xai[] = {"ainiux", "--provider", "xai", "--api", "responses", "-m", "grok-4.6",
                         "-p", "hello", "--header", "Authorization: Bearer test"};
    ainiux::cli::ParseResult xai_parsed = ainiux::cli::parse_args(11, const_cast<char**>(xai));
    check(xai_parsed.error.ok() &&
              ainiux::config::apply_models_document(models.document, xai_parsed.options).ok(),
          "xAI Responses args parse with bundled catalog");
    ainiux::provider::ContextResult xai_ctx = ainiux::provider::build_context(xai_parsed.options);
    check(xai_ctx.error.ok() && xai_ctx.context.api_kind == ainiux::provider::ApiKind::Responses,
          "xAI accepts --api responses");

    const char* xai_default[] = {"ainiux", "--provider", "xai", "-m", "grok-4.6", "-p", "hello",
                                 "--header", "Authorization: Bearer test"};
    ainiux::cli::ParseResult xai_default_parsed =
        ainiux::cli::parse_args(9, const_cast<char**>(xai_default));
    check(xai_default_parsed.error.ok() &&
              ainiux::config::apply_models_document(models.document, xai_default_parsed.options)
                  .ok(),
          "xAI default args parse with bundled catalog");
    ainiux::provider::ContextResult xai_default_ctx =
        ainiux::provider::build_context(xai_default_parsed.options);
    check(xai_default_ctx.error.ok() &&
              xai_default_ctx.context.api_kind ==
                  ainiux::provider::ApiKind::ChatCompletions &&
              ainiux::provider::active_request_url(xai_default_ctx.context)
                      .find("/chat/completions") != std::string::npos,
          "xAI grok-4 stays on Chat Completions despite catalog web_search=on");

    ainiux::cli::Options leftover_xai = xai_default_parsed.options;
    leftover_xai.api = "responses";
    leftover_xai.api_explicit = false;
    ainiux::provider::ContextResult leftover_xai_ctx =
        ainiux::provider::build_context(leftover_xai);
    check(leftover_xai_ctx.error.ok() &&
              leftover_xai_ctx.context.api_kind ==
                  ainiux::provider::ApiKind::ChatCompletions,
          "non-explicit leftover Responses on xAI falls back to Chat Completions");

    const char* xai_gpt5[] = {"ainiux", "--provider", "xai", "-m", "gpt-5.4", "-p", "hello",
                              "--header", "Authorization: Bearer test"};
    ainiux::cli::ParseResult xai_gpt5_parsed =
        ainiux::cli::parse_args(9, const_cast<char**>(xai_gpt5));
    check(xai_gpt5_parsed.error.ok() &&
              ainiux::config::apply_models_document(models.document, xai_gpt5_parsed.options)
                  .ok(),
          "xAI plus a GPT-5 catalog id parses");
    ainiux::provider::ContextResult xai_gpt5_ctx =
        ainiux::provider::build_context(xai_gpt5_parsed.options);
    check(xai_gpt5_ctx.error.ok() &&
              xai_gpt5_ctx.context.api_kind ==
                  ainiux::provider::ApiKind::ChatCompletions,
          "catalog web_search for openai-gpt-5 does not auto-select Responses on xAI");

    const char* deepseek[] = {"ainiux", "--provider", "deepseek", "--api", "responses", "-m",
                              "deepseek-v4-flash", "-p", "hello", "--header",
                              "Authorization: Bearer test"};
    ainiux::cli::ParseResult ds_parsed = ainiux::cli::parse_args(11, const_cast<char**>(deepseek));
    ainiux::provider::ContextResult ds_ctx = ainiux::provider::build_context(ds_parsed.options);
    check(ds_ctx.error.ok() && ds_ctx.context.api_kind == ainiux::provider::ApiKind::Responses,
          "DeepSeek accepts --api responses");

    ainiux::cli::Options vision_options = ds_parsed.options;
    check(ainiux::config::apply_models_document(models.document, vision_options).ok(),
          "bundled models.conf applies for DeepSeek Chat Completions default");
    vision_options.api_explicit = false;
    vision_options.model = "deepseek-v4-flash-vision-exp";
    ainiux::provider::ContextResult vision_ctx = ainiux::provider::build_context(vision_options);
    check(vision_ctx.error.ok() &&
              vision_ctx.context.api_kind == ainiux::provider::ApiKind::ChatCompletions,
          "DeepSeek V4 Flash Vision Exp stays on Chat Completions unless Responses is explicit");
    vision_options.model = "deepseek-v4.1-flash-expires-on-0910";
    ainiux::provider::ContextResult v41_ctx = ainiux::provider::build_context(vision_options);
    check(v41_ctx.error.ok() &&
              v41_ctx.context.api_kind == ainiux::provider::ApiKind::ChatCompletions,
          "DeepSeek V4.1 Flash stays on Chat Completions unless Responses is explicit");
    vision_options.model = "deepseek-flash";
    ainiux::provider::ContextResult official_flash_ctx =
        ainiux::provider::build_context(vision_options);
    check(official_flash_ctx.error.ok() &&
              official_flash_ctx.context.api_kind ==
                  ainiux::provider::ApiKind::ChatCompletions,
          "official DeepSeek API deepseek-flash stays on Chat Completions by default");

    const char* default_flash[] = {
        "ainiux", "--provider", "deepseek", "-m", "deepseek-flash", "-p", "hello",
        "--header", "Authorization: Bearer test"};
    ainiux::cli::ParseResult default_parsed =
        ainiux::cli::parse_args(9, const_cast<char**>(default_flash));
    check(default_parsed.error.ok() &&
              ainiux::config::apply_models_document(models.document, default_parsed.options)
                  .ok(),
          "default DeepSeek flash args parse with bundled catalog");
    ainiux::provider::ContextResult default_ctx =
        ainiux::provider::build_context(default_parsed.options);
    check(default_ctx.error.ok() &&
              default_ctx.context.api_kind ==
                  ainiux::provider::ApiKind::ChatCompletions &&
              ainiux::provider::active_request_url(default_ctx.context)
                      .find("/chat/completions") != std::string::npos,
          "ainiux deepseek -m deepseek-flash uses Chat Completions");
}

void test_hosted_web_search_serialization() {
    const auto with_capability = [](const std::string& id, const std::string& regex,
                                    const std::string& name, bool search) {
        ainiux::ModelCapability capability;
        capability.id = id;
        capability.provider = "any";
        capability.api = "any";
        capability.model_regex = regex;
        capability.priority = 100;
        capability.reasoning_protocol = ainiux::ReasoningProtocol::OpenAiEffort;
        capability.web_search = search;
        capability.web_search_name = name;
        capability.load_order = 1;
        return capability;
    };

    ainiux::provider::RequestContext context;
    context.profile.name = "openai";
    context.api_kind = ainiux::provider::ApiKind::Responses;
    context.options.model = "gpt-5.4";
    context.options.model_catalog.models.push_back(
        with_capability("openai-gpt-5", "^gpt-5.*$", "web_search", true));
    ainiux::json::Value request = serialized_request_json(context);
    const ainiux::json::Value* tools = field(request, "tools");
    check(tools != nullptr && tools->is_array() && !tools->array.empty(),
          "hosted web_search is attached to a Responses request");
    check_string_field(tools->array.front(), "type", "web_search",
                       "OpenAI hosted tool is {type:web_search}");
    check(tools->array.front().get("function") == nullptr,
          "hosted web_search is not a client function");

    context.api_kind = ainiux::provider::ApiKind::ChatCompletions;
    context.options.model = "gemini-3.6-flash";
    context.options.model_catalog.models.clear();
    context.options.model_catalog.models.push_back(
        with_capability("google-gemini-3", "^gemini-3.*$", "google_search", true));
    request = serialized_request_json(context);
    tools = field(request, "tools");
    check(tools == nullptr || tools->array.empty(),
          "Gemini OpenAI-compat Chat does not attach hosted google_search");

    const auto has_hosted_web_search_type = [](const ainiux::json::Value* tools_value) {
        if (tools_value == nullptr || !tools_value->is_array()) return false;
        for (const ainiux::json::Value& item : tools_value->array) {
            const ainiux::json::Value* type = item.get("type");
            if (type != nullptr && type->is_string() && type->string == "web_search")
                return true;
        }
        return false;
    };

    context.options.model = "deepseek-v4-flash";
    context.options.model_catalog.models.clear();
    context.options.model_catalog.models.push_back(
        with_capability("deepseek-v4", "^deepseek-v4-(?:pro|flash).*$", "web_search", true));
    request = serialized_request_json(context);
    check(!has_hosted_web_search_type(field(request, "tools")),
          "DeepSeek V4 Chat Completions does not attach hosted web_search");

    context.options.model = "deepseek-v4-flash-vision-exp";
    context.options.model_catalog.models.clear();
    context.options.model_catalog.models.push_back(
        with_capability("deepseek-v4-flash-vision", "^deepseek-v4-flash-vision.*$",
                        "web_search", true));
    request = serialized_request_json(context);
    check(!has_hosted_web_search_type(field(request, "tools")),
          "DeepSeek V4 Flash Vision Chat Completions does not attach hosted web_search");

    context.api_kind = ainiux::provider::ApiKind::Responses;
    request = serialized_request_json(context);
    tools = field(request, "tools");
    check(!has_hosted_web_search_type(tools),
          "DeepSeek Responses keeps client search because built-in tools are ignored");

    context.api_kind = ainiux::provider::ApiKind::ChatCompletions;

    context.options.model = "glm-5.2";
    context.options.model_catalog.models.clear();
    ainiux::ModelCapability glm = with_capability("zai-glm-5", "^glm-5.*$", "web_search", true);
    glm.reasoning_protocol = ainiux::ReasoningProtocol::Zai;
    context.options.model_catalog.models.push_back(glm);
    request = serialized_request_json(context);
    tools = field(request, "tools");
    check(tools != nullptr && !tools->array.empty(), "GLM hosted tool is attached");
    check_string_field(tools->array.front(), "type", "web_search", "GLM tool type is web_search");
    const ainiux::json::Value* wrapper = tools->array.front().get("web_search");
    check(wrapper != nullptr && wrapper->is_object() && wrapper->get("enable") != nullptr &&
              wrapper->get("enable")->boolean,
          "GLM hosted tool wraps enable=true");

    context.profile.name = "opengateway";
    request = serialized_request_json(context);
    check(!has_hosted_web_search_type(field(request, "tools")),
          "OpenGateway keeps client search instead of GLM hosted web_search");
    context.options.model = "deepseek/deepseek-v4.1-flash-eco";
    context.options.model_catalog.models.clear();
    context.options.model_catalog.models.push_back(
        with_capability("deepseek-v4.1-flash", "^deepseek-(?:flash|v4[.-]1-flash).*$",
                        "web_search", true));
    request = serialized_request_json(context);
    check(!has_hosted_web_search_type(field(request, "tools")),
          "OpenGateway keeps client search for DeepSeek catalog families");
    context.profile.name = "openai";

    context.options.model = "kimi-k3";
    context.options.model_catalog.models.clear();
    context.options.model_catalog.models.push_back(
        with_capability("moonshot-kimi-k3", "^kimi-k3.*$", "$web_search", true));
    request = serialized_request_json(context);
    tools = field(request, "tools");
    check(tools != nullptr && !tools->array.empty(), "Kimi hosted tool is attached");
    check_string_field(tools->array.front(), "type", "builtin_function",
                       "Kimi hosted tool uses builtin_function");
    check_string_field(tools->array.front().get("function"), "name", "$web_search",
                       "Kimi hosted tool name is $web_search");

    context.options.builtin_web_search = false;
    request = serialized_request_json(context);
    check(field(request, "tools") == nullptr,
          "--no-builtin-web-search omits hosted tools");

    context.options.builtin_web_search = true;
    context.api_kind = ainiux::provider::ApiKind::Responses;
    context.options.model = "gpt-5.4";
    context.options.model_catalog.models.clear();
    context.options.model_catalog.models.push_back(
        with_capability("openai-gpt-5", "^gpt-5.*$", "web_search", true));
    ainiux::provider::ToolConversation conversation;
    conversation.messages = {{"user", "search the news"}};
    const std::vector<ainiux::provider::FunctionDefinition> client_tools = {
        {"ls",
         "List files",
         R"({"type":"object","properties":{"path":{"type":"string"},"max_entries":{"type":"integer"}},"required":[],"additionalProperties":false})"},
        {"web_search",
         "Client search",
         R"({"type":"object","properties":{"term":{"type":"string"}},"required":["term"],"additionalProperties":false})"}};
    ainiux::json::ParseResult parsed = ainiux::json::parse(
        ainiux::provider::serialize_tool_request(context, conversation, client_tools));
    check(parsed.error.ok(), "Responses hosted+native tool request is valid JSON");
    tools = parsed.value.get("tools");
    check(tools != nullptr && tools->is_array(), "Responses mixed tools serialize");
    bool saw_hosted = false;
    bool saw_client_search = false;
    bool saw_ls = false;
    bool ls_strict_false = false;
    for (const ainiux::json::Value& item : tools->array) {
        const ainiux::json::Value* type = item.get("type");
        const ainiux::json::Value* name = item.get("name");
        if (type != nullptr && type->is_string() && type->string == "web_search") saw_hosted = true;
        if (name != nullptr && name->is_string() && name->string == "web_search")
            saw_client_search = true;
        if (name != nullptr && name->is_string() && name->string == "ls") {
            saw_ls = true;
            const ainiux::json::Value* tool_strict = item.get("strict");
            ls_strict_false = tool_strict != nullptr &&
                              tool_strict->type == ainiux::json::Value::Type::Bool &&
                              !tool_strict->boolean;
        }
    }
    check(saw_hosted && saw_ls && !saw_client_search && ls_strict_false,
          "hosted web_search replaces the client function and ls is not strict");

    context.api_kind = ainiux::provider::ApiKind::ChatCompletions;
    context.options.model = "deepseek-v4-flash-vision-exp";
    context.options.model_catalog.models.clear();
    context.options.model_catalog.models.push_back(
        with_capability("deepseek-v4-flash-vision", "^deepseek-v4-flash-vision.*$",
                        "web_search", true));
    parsed = ainiux::json::parse(
        ainiux::provider::serialize_tool_request(context, conversation, client_tools));
    check(parsed.error.ok(), "DeepSeek Vision Chat mixed tool request is valid JSON");
    tools = parsed.value.get("tools");
    check(tools != nullptr && tools->is_array(), "DeepSeek Vision Chat mixed tools serialize");
    saw_hosted = false;
    saw_client_search = false;
    saw_ls = false;
    for (const ainiux::json::Value& item : tools->array) {
        const ainiux::json::Value* type = item.get("type");
        const ainiux::json::Value* name = item.get("name");
        const ainiux::json::Value* function = item.get("function");
        if (type != nullptr && type->is_string() && type->string == "web_search")
            saw_hosted = true;
        if (name != nullptr && name->is_string() && name->string == "web_search")
            saw_client_search = true;
        if (function != nullptr && function->is_object()) {
            const ainiux::json::Value* function_name = function->get("name");
            if (function_name != nullptr && function_name->is_string()) {
                if (function_name->string == "web_search") saw_client_search = true;
                if (function_name->string == "ls") saw_ls = true;
            }
        }
        if (name != nullptr && name->is_string() && name->string == "ls") saw_ls = true;
    }
    check(!saw_hosted && saw_ls && saw_client_search,
          "DeepSeek Vision Chat keeps client web_search and omits hosted type=web_search");
}

void test_hosted_web_search_parse_and_images() {
    ainiux::provider::RequestContext context;
    context.api_kind = ainiux::provider::ApiKind::Responses;
    context.options.model = "gpt-5.4";
    ainiux::provider::ToolRoundResult round;
    const std::string body =
        "{\"status\":\"completed\",\"output\":["
        "{\"type\":\"web_search_call\",\"id\":\"ws_1\",\"status\":\"completed\","
        "\"action\":{\"type\":\"search\",\"query\":\"latest news\"}},"
        "{\"type\":\"message\",\"role\":\"assistant\",\"content\":[{"
        "\"type\":\"output_text\",\"text\":\"A story\","
        "\"annotations\":[{\"type\":\"url_citation\",\"url\":\"https://example.com\","
        "\"title\":\"Example\"}]}]}]}";
    ainiux::Error error = ainiux::provider::parse_tool_response(context, body, round, false);
    check(error.ok() && round.tool_calls.empty() && round.content.find("A story") != std::string::npos,
          "web_search_call is not treated as a client function call");
    check(!round.hosted_search_queries.empty() && round.hosted_search_queries.front() == "latest news",
          "web_search_call query is recorded");
    check(!round.citations.empty() && round.citations.front().first == "https://example.com",
          "url_citation annotations are collected");

    ainiux::provider::ToolConversation conversation;
    conversation.continuation_items_json = round.continuation_items_json;
    check(!conversation.continuation_items_json.empty() &&
              conversation.continuation_items_json.front().find("web_search_call") != std::string::npos,
          "web_search_call items are preserved for replay");

    context.options.model = "gpt-5.4";
    ainiux::provider::Message user;
    user.role = "user";
    user.content = "look";
    user.images.push_back({"image/png", "AAAA"});
    const std::string request = ainiux::provider::serialize_request(context, {user});
    check(request.find("\"type\":\"input_image\"") != std::string::npos &&
              request.find("data:image/png;base64,AAAA") != std::string::npos,
          "Responses user images serialize as input_image data URLs");
}

void test_credit_balance_parsing_and_formatting() {
    ainiux::provider::CreditBalanceResult result;
    ainiux::Error error = ainiux::provider::parse_credit_balance_response(
        "openrouter",
        R"({"data":{"total_credits":10.0,"total_usage":5.5}})", result);
    check(error.ok() && result.balances.size() == 1 &&
              result.balances.front().amount == 4.5 &&
              result.balances.front().currency == "USD" &&
              ainiux::provider::format_credit_balance(result) == "4.50 USD",
          "OpenRouter purchased credits minus usage formats as USD credit");

    error = ainiux::provider::parse_credit_balance_response(
        "openrouter", R"({"data":{"total_credits":10.0}})", result);
    check(!error.ok() && error.code == ErrorCode::ProviderSchema,
          "OpenRouter rejects incomplete credit totals");

    error = ainiux::provider::parse_credit_balance_response(
        "openai",
        R"({"object":"credit_summary","total_granted":20.0,"total_used":7.25,"total_available":12.75,"grants":{"object":"list","data":[],"has_more":false}})",
        result);
    check(error.ok() && result.balances.size() == 1 &&
              result.balances.front().amount == 12.75 &&
              result.balances.front().currency == "USD" &&
              ainiux::provider::format_credit_balance(result) == "12.75 USD",
          "OpenAI total_available formats as remaining USD credit");

    error = ainiux::provider::parse_credit_balance_response(
        "openai",
        R"({"object":"credit_summary","total_granted":20.0,"total_used":7.25})",
        result);
    check(!error.ok() && error.code == ErrorCode::ProviderSchema,
          "OpenAI rejects credit responses without total_available");

    error = ainiux::provider::parse_credit_balance_response(
        "deepseek",
        R"({"is_available":true,"balance_infos":[{"currency":"CNY","total_balance":"110.00","granted_balance":"10.00","topped_up_balance":"100.00"},{"currency":"USD","total_balance":"4.5","granted_balance":"0","topped_up_balance":"4.5"}]})",
        result);
    check(error.ok() && result.balances.size() == 2 &&
              ainiux::provider::format_credit_balance(result) ==
                  "110.00 CNY · 4.50 USD",
          "DeepSeek preserves and formats every returned currency");

    error = ainiux::provider::parse_credit_balance_response(
        "deepseek",
        R"({"balance_infos":[{"currency":"CNY","total_balance":"not-money"}]})",
        result);
    check(!error.ok() && error.code == ErrorCode::ProviderSchema,
          "DeepSeek rejects malformed balance decimals");

    error = ainiux::provider::parse_credit_balance_response(
        "opengateway",
        R"({"object":"credits","currency":"USD","balance":12.34,"credit_limit":0.0,"available_balance":12.34,"model_credits":[],"key":{"status":"active"}})",
        result);
    check(error.ok() && result.balances.size() == 1 &&
              result.balances.front().amount == 12.34 &&
              result.balances.front().currency == "USD" &&
              ainiux::provider::format_credit_balance(result) == "12.34 USD",
          "OpenGateway available_balance formats as remaining USD credit");

    error = ainiux::provider::parse_credit_balance_response(
        "opengateway",
        R"({"object":"credits","currency":"USD","balance":12.34})",
        result);
    check(!error.ok() && error.code == ErrorCode::ProviderSchema,
          "OpenGateway rejects credit responses without available_balance");

    const std::vector<ainiux::provider::Profile> profiles =
        ainiux::provider::built_in_profiles();
    const auto openrouter =
        std::find_if(profiles.begin(), profiles.end(), [](const auto& profile) {
            return profile.name == "openrouter";
        });
    const auto openai =
        std::find_if(profiles.begin(), profiles.end(), [](const auto& profile) {
            return profile.name == "openai";
        });
    const auto opengateway =
        std::find_if(profiles.begin(), profiles.end(), [](const auto& profile) {
            return profile.name == "opengateway";
        });
    const auto deepseek =
        std::find_if(profiles.begin(), profiles.end(), [](const auto& profile) {
            return profile.name == "deepseek";
        });
    check(openrouter != profiles.end() &&
              openrouter->capabilities.credit_balance &&
              openrouter->credit_url ==
                  "https://openrouter.ai/api/v1/credits" &&
              openai != profiles.end() &&
              openai->capabilities.credit_balance &&
              openai->credit_url ==
                  "https://api.openai.com/v1/dashboard/billing/credit_grants" &&
              opengateway != profiles.end() &&
              opengateway->capabilities.credit_balance &&
              opengateway->credit_url ==
                  "https://apis.opengateway.ai/v1/credits" &&
              deepseek != profiles.end() &&
              deepseek->capabilities.credit_balance &&
              deepseek->credit_url ==
                  "https://api.deepseek.com/user/balance",
          "OpenRouter, OpenAI, OpenGateway, and DeepSeek profiles expose credit endpoints");

    ainiux::provider::RequestContext credit_context;
    credit_context.profile = *openrouter;
    credit_context.base_url = credit_context.profile.base_url;
    credit_context.api_key = "test-secret";
    check(ainiux::provider::credit_balance_available(credit_context),
          "official OpenRouter context enables credit lookup");
    credit_context.base_url = "https://gateway.example/v1";
    check(!ainiux::provider::credit_balance_available(credit_context),
          "custom provider base URL disables official credit lookup");

    credit_context.profile = *openai;
    credit_context.base_url = "https://api.openai.com/v1";
    check(ainiux::provider::credit_balance_available(credit_context),
          "official OpenAI context enables credit lookup");

    credit_context.profile = *deepseek;
    credit_context.base_url = "https://api.deepseek.com/v1";
    check(ainiux::provider::credit_balance_available(credit_context),
          "normalized official DeepSeek base URL enables credit lookup");

    credit_context.profile = *opengateway;
    credit_context.base_url = "https://apis.opengateway.ai/v1";
    check(ainiux::provider::credit_balance_available(credit_context),
          "official OpenGateway context enables credit lookup");
    credit_context.base_url = "https://gateway.example/v1";
    check(!ainiux::provider::credit_balance_available(credit_context),
          "custom OpenGateway base URL disables official credit lookup");
}

const ainiux::ImageCapability* load_gpt_image_2() {
    static ainiux::cli::Options options;
    static bool loaded = false;
    if (!loaded) {
        const ainiux::config::ParseResult parsed =
            ainiux::config::read_file("config/images.conf");
        check(parsed.error.ok(), "bundled images.conf parses for size tests");
        check(ainiux::config::apply_images_document(parsed.document, options).ok(),
              "bundled images.conf applies for size tests");
        loaded = true;
    }
    const ainiux::ImageCapability* capability =
        ainiux::config::resolve_image_capability(options.image_catalog, "openai", "gpt-image-2");
    check(capability != nullptr, "gpt-image-2 is in images.conf");
    return capability;
}

void test_image_size_resolver() {
    const ainiux::ImageCapability* capability = load_gpt_image_2();
    if (capability == nullptr) return;
    std::string size;
    check(ainiux::provider::resolve_image_size(*capability, "", "", size).ok() && size.empty(),
          "empty size and ar resolve to auto");
    check(ainiux::provider::resolve_image_size(*capability, "auto", "", size).ok() && size.empty(),
          "--size auto omits WIDTHxHEIGHT");
    check(ainiux::provider::resolve_image_size(*capability, "1536x1024", "", size).ok() &&
              size == "1536x1024",
          "explicit 1536x1024 is accepted");
    check(ainiux::provider::resolve_image_size(*capability, "1k", "", size).ok() &&
              size == "1024x1024",
          "1k without --ar is 1024x1024");
    check(ainiux::provider::resolve_image_size(*capability, "2k", "", size).ok() &&
              size == "2048x2048",
          "2k without --ar is 2048x2048");
    check(ainiux::provider::resolve_image_size(*capability, "4k", "", size).ok() &&
              size == "2880x2880",
          "4k without --ar is the max valid square");
    check(ainiux::provider::resolve_image_size(*capability, "2k", "16:9", size).ok() &&
              size == "2048x1152",
          "2k 16:9 is 2048x1152");
    check(ainiux::provider::resolve_image_size(*capability, "4k", "16:9", size).ok() &&
              size == "3840x2160",
          "4k 16:9 is 3840x2160");
    check(ainiux::provider::resolve_image_size(*capability, "2k", "9:16", size).ok() &&
              size == "1152x2048",
          "2k 9:16 is 1152x2048");
    check(ainiux::provider::resolve_image_size(*capability, "4k", "9:16", size).ok() &&
              size == "2160x3840",
          "4k 9:16 is 2160x3840");
    check(ainiux::provider::resolve_image_size(*capability, "1k", "16:9", size).ok() &&
              size == "1280x720",
          "1k 16:9 scales up to 1280x720");
    check(ainiux::provider::resolve_image_size(*capability, "1k", "3:2", size).ok() &&
              size == "1008x672",
          "1k 3:2 snaps to the 16-pixel 3:2 grid");
    check(ainiux::provider::resolve_image_size(*capability, "2K", "16:9", size).ok() &&
              size == "2048x1152",
          "size class is case-insensitive");

    check(!ainiux::provider::resolve_image_size(*capability, "1023x1024", "", size).ok(),
          "non-multiple-of-16 is rejected");
    check(!ainiux::provider::resolve_image_size(*capability, "64x64", "", size).ok(),
          "below pixel floor is rejected");
    check(!ainiux::provider::resolve_image_size(*capability, "3840x3840", "", size).ok(),
          "over pixel ceiling is rejected");
    check(!ainiux::provider::resolve_image_size(*capability, "4000x16", "", size).ok(),
          "edge over 3840 is rejected");
    check(ainiux::provider::resolve_image_size(*capability, "3072x1024", "", size).ok() &&
              size == "3072x1024",
          "exact 3:1 is accepted");
    check(!ainiux::provider::resolve_image_size(*capability, "3200x1024", "", size).ok(),
          "ratio over 3:1 is rejected");
    check(!ainiux::provider::resolve_image_size(*capability, "1536x1024", "16:9", size).ok(),
          "explicit WIDTHxHEIGHT cannot take --ar");
    check(!ainiux::provider::resolve_image_size(*capability, "", "16:9", size).ok(),
          "--ar without size class is rejected");
    check(!ainiux::provider::resolve_image_size(*capability, "2k", "5:1", size).ok(),
          "aspect over 3:1 is rejected");
    check(ainiux::provider::image_size_is_experimental("3840x2160"),
          "4k landscape is experimental");
    check(!ainiux::provider::image_size_is_experimental("1024x1024"),
          "1k square is not experimental");

    std::string quality;
    check(ainiux::provider::normalize_image_quality(*capability, "HIGH", quality).ok() &&
              quality == "high",
          "quality is case-insensitive");
    check(ainiux::provider::normalize_image_quality(*capability, "auto", quality).ok() &&
              quality.empty(),
          "quality auto is omitted");
    check(!ainiux::provider::normalize_image_quality(*capability, "hd", quality).ok(),
          "dall-e hd quality is rejected");
    std::string format;
    check(ainiux::provider::normalize_image_format(*capability, "JPG", format).ok() &&
              format == "jpeg",
          "jpg becomes jpeg");
    check(ainiux::provider::normalize_image_format(*capability, "auto", format).ok() &&
              format.empty(),
          "format auto is omitted");
    check(ainiux::provider::image_extension_for_format("jpeg") == "jpg",
          "jpeg files use .jpg");
    check(ainiux::provider::image_extension_for_format("png") == "png",
          "png files use .png");
}

void test_image_request_and_response() {
    ainiux::provider::ImageGenerateRequest request;
    request.model = "gpt-image-2";
    request.prompt = "a cat";
    request.output_format = "png";
    std::string body = ainiux::provider::serialize_image_request(request);
    ainiux::json::ParseResult parsed = ainiux::json::parse(body);
    check(parsed.error.ok(), "generations body is JSON");
    check(parsed.value.get("model") && parsed.value.get("model")->string == "gpt-image-2",
          "generations body includes model");
    check(parsed.value.get("prompt") && parsed.value.get("prompt")->string == "a cat",
          "generations body includes prompt");
    check(parsed.value.get("n") && parsed.value.get("n")->number == 1.0, "n is 1");
    check(parsed.value.get("output_format") && parsed.value.get("output_format")->string == "png",
          "default png is sent");
    check(parsed.value.get("images") == nullptr, "generations body has no images array");
    check(parsed.value.get("size") == nullptr, "unset size is omitted");

    request.size = "2048x1152";
    request.quality = "high";
    ainiux::provider::ImageInput first{"image/png", "AAAA"};
    ainiux::provider::ImageInput second{"image/jpeg", "BBBB"};
    request.images.push_back(first);
    request.images.push_back(second);
    body = ainiux::provider::serialize_image_request(request);
    parsed = ainiux::json::parse(body);
    check(parsed.error.ok(), "edits body is JSON");
    check(parsed.value.get("size") && parsed.value.get("size")->string == "2048x1152",
          "edits body includes size");
    check(parsed.value.get("quality") && parsed.value.get("quality")->string == "high",
          "edits body includes quality");
    const ainiux::json::Value* images = parsed.value.get("images");
    check(images && images->is_array() && images->array.size() == 2, "edits body has two images");
    const ainiux::json::Value* url0 = images->at(0) ? images->at(0)->get("image_url") : nullptr;
    check(url0 && url0->string.find("data:image/png;base64,AAAA") == 0,
          "first image is a png data URL");
    const ainiux::json::Value* url1 = images->at(1) ? images->at(1)->get("image_url") : nullptr;
    check(url1 && url1->string.find("data:image/jpeg;base64,BBBB") == 0,
          "second image is a jpeg data URL");

    std::string encoded;
    check(ainiux::input::decode_base64("aGk=", encoded).ok() && encoded == "hi",
          "base64 decode of aGk= is hi");
    const std::string response_json =
        "{\"created\":1,\"data\":[{\"b64_json\":\"aGk=\"},{\"b64_json\":\"xxxx\"}],"
        "\"output_format\":\"png\",\"size\":\"1024x1024\",\"quality\":\"high\","
        "\"usage\":{\"total_tokens\":12,\"input_tokens\":4,\"output_tokens\":8}}";
    ainiux::provider::ImageGenerateResult result;
    check(ainiux::provider::parse_images_response(response_json, result).ok(),
          "image response parses");
    check(result.bytes == "hi", "first b64_json is decoded; extra images ignored");
    check(result.output_format == "png" && result.size == "1024x1024",
          "response metadata is captured");
    check(result.total_tokens == 12 && result.input_tokens == 4 && result.output_tokens == 8,
          "usage tokens are captured");

    ainiux::provider::ImageGenerateResult missing;
    check(!ainiux::provider::parse_images_response("{\"data\":[]}", missing).ok(),
          "empty data array is a schema error");
    check(!ainiux::provider::parse_images_response("{\"data\":[{}]}", missing).ok(),
          "missing b64_json is a schema error");

    ainiux::provider::RequestContext context;
    context.base_url = "https://api.openai.com/v1";
    check(ainiux::provider::image_endpoint_url(context, false) ==
              "https://api.openai.com/v1/images/generations",
          "generations URL is derived from base");
    check(ainiux::provider::image_endpoint_url(context, true) ==
              "https://api.openai.com/v1/images/edits",
          "edits URL is derived from base");
}

const ainiux::ImageCapability* load_image_model(const std::string& provider,
                                                const std::string& model) {
    static ainiux::cli::Options options;
    static bool loaded = false;
    if (!loaded) {
        const ainiux::config::ParseResult parsed =
            ainiux::config::read_file("config/images.conf");
        check(parsed.error.ok(), "bundled images.conf parses for Replicate tests");
        check(ainiux::config::apply_images_document(parsed.document, options).ok(),
              "bundled images.conf applies for Replicate tests");
        loaded = true;
    }
    const ainiux::ImageCapability* capability =
        ainiux::config::resolve_image_capability(options.image_catalog, provider, model);
    check(capability != nullptr, provider + " " + model + " is in images.conf");
    return capability;
}

void test_replicate_image_catalog_and_requests() {
    const std::vector<ainiux::provider::Profile> profiles = ainiux::provider::built_in_profiles();
    const ainiux::provider::Profile* replicate_ptr = nullptr;
    for (const ainiux::provider::Profile& profile : profiles) {
        if (profile.name == "replicate") {
            replicate_ptr = &profile;
            break;
        }
    }
    check(replicate_ptr != nullptr, "replicate profile exists");
    if (replicate_ptr == nullptr) return;
    const ainiux::provider::Profile& replicate = *replicate_ptr;
    check(replicate.base_url == "https://api.replicate.com/v1", "replicate base URL");
    check(!replicate.key_envs.empty() && replicate.key_envs.front() == "REPLICATE_API_KEY",
          "replicate prefers REPLICATE_API_KEY");
    bool has_token = false;
    bool has_ainiux = false;
    for (const std::string& env : replicate.key_envs) {
        if (env == "REPLICATE_API_TOKEN") has_token = true;
        if (env == "AINIUX_API_KEY") has_ainiux = true;
    }
    check(has_token && !has_ainiux, "replicate accepts REPLICATE_API_TOKEN and not AINIUX_API_KEY");
    check(!ainiux::provider::is_selectable_provider(replicate),
          "replicate is image-only and not a chat picker profile");
    check(!replicate.capabilities.chat_completions, "replicate has no Chat Completions path");

    const char* argv[] = {"ainiux",
                          "--provider",
                          "replicate",
                          "--image",
                          "-p",
                          "a cube",
                          "-m",
                          "z-image-turbo",
                          "--header",
                          "Authorization: Bearer test"};
    ainiux::cli::ParseResult parsed =
        ainiux::cli::parse_args(10, const_cast<char**>(argv));
    check(parsed.error.ok() && parsed.options.image, "replicate image args parse");
    ainiux::provider::ContextResult ctx = ainiux::provider::build_context(parsed.options);
    check(ctx.error.ok(), "replicate image context builds without a chat endpoint");
    check(ctx.context.profile.name == "replicate", "replicate image context uses replicate");

    const ainiux::ImageCapability* seedream =
        load_image_model("replicate", "seedream-5-lite");
    if (seedream == nullptr) return;
    std::string size;
    std::string aspect;
    check(ainiux::provider::resolve_image_size(*seedream, "2k", "2:3", size, aspect).ok() &&
              size == "2K" && aspect == "2:3",
          "seedream --size 2k --ar 2:3 stays as 2K plus 2:3");
    check(ainiux::provider::resolve_image_size(*seedream, "", "match_input_image", size, aspect)
              .ok() &&
              size.empty() && aspect == "match_input_image",
          "named match_input_image aspect is accepted");
    check(!ainiux::provider::resolve_image_size(*seedream, "1k", "", size, aspect).ok(),
          "seedream-5-lite rejects unsupported 1k");

    const ainiux::ImageCapability* turbo = load_image_model("replicate", "z-image-turbo");
    if (turbo == nullptr) return;
    check(ainiux::provider::resolve_image_size(*turbo, "1024x768", "", size, aspect).ok() &&
              size == "1024x768" && aspect.empty(),
          "z-image-turbo accepts explicit WIDTHxHEIGHT");
    check(ainiux::provider::resolve_image_size(*turbo, "1k", "4:3", size, aspect).ok() &&
              size.find('x') != std::string::npos && aspect.empty(),
          "z-image-turbo converts size class plus --ar to pixels");
    std::string format;
    check(ainiux::provider::normalize_image_format(*turbo, "jpg", format).ok() && format == "jpeg",
          "jpg is accepted when the catalog lists jpg");
    check(ainiux::provider::normalize_image_format(*turbo, "jpeg", format).ok() && format == "jpeg",
          "jpeg is accepted as an alias of catalog jpg");

    const ainiux::ImageCapability* pimage = load_image_model("replicate", "p-image");
    if (pimage == nullptr) return;
    check(ainiux::provider::resolve_image_size(*pimage, "", "2:3", size, aspect).ok() &&
              size.empty() && aspect == "2:3",
          "p-image uses --ar only");

    ainiux::provider::ImageGenerateRequest request;
    request.capability = *turbo;
    request.protocol = ainiux::ImageProtocol::ReplicatePredictions;
    request.model = turbo->api_model;
    request.prompt = "a cat";
    request.size = "1024x768";
    request.output_format = "jpeg";
    std::string body;
    check(ainiux::provider::serialize_replicate_request(request, body).ok(),
          "z-image-turbo input serializes");
    ainiux::json::ParseResult json_body = ainiux::json::parse(body);
    check(json_body.error.ok() && json_body.value.get("input") != nullptr,
          "replicate body wraps input");
    const ainiux::json::Value* input = json_body.value.get("input");
    check(input->get("prompt") && input->get("prompt")->string == "a cat", "prompt is sent");
    check(input->get("width") && input->get("width")->number == 1024.0, "width is sent");
    check(input->get("height") && input->get("height")->number == 768.0, "height is sent");
    check(input->get("output_format") && input->get("output_format")->string == "jpg",
          "jpeg is sent as jpg when the catalog uses jpg");
    check(input->get("enable_safety_checker") && !input->get("enable_safety_checker")->boolean,
          "enable_safety_checker is false");
    check(input->get("disable_safety_checker") && input->get("disable_safety_checker")->boolean,
          "disable_safety_checker is true");
    check(input->get("image_input") == nullptr && input->get("images") == nullptr,
          "empty attach lists are omitted");

    ainiux::provider::ImageGenerateRequest edit = request;
    edit.capability = *seedream;
    edit.size = "2K";
    edit.aspect = "2:3";
    edit.output_format = "png";
    ainiux::provider::ImageInput first{"image/png", "AAAA"};
    ainiux::provider::ImageInput second{"image/jpeg", "BBBB"};
    edit.images.push_back(first);
    edit.images.push_back(second);
    check(ainiux::provider::serialize_replicate_request(edit, body).ok(),
          "seedream input with attaches serializes");
    json_body = ainiux::json::parse(body);
    input = json_body.value.get("input");
    check(input && input->get("size") && input->get("size")->string == "2K",
          "seedream size token is sent");
    check(input->get("aspect_ratio") && input->get("aspect_ratio")->string == "2:3",
          "seedream aspect is sent");
    const ainiux::json::Value* images = input->get("image_input");
    check(images && images->is_array() && images->array.size() == 2,
          "seedream image_input has two data URLs");
    check(images->at(0) && images->at(0)->string.find("data:image/png;base64,AAAA") == 0,
          "first attach is a png data URL");

    ainiux::provider::RequestContext context;
    context.base_url = "https://api.replicate.com/v1";
    check(ainiux::provider::replicate_prediction_url(context, "prunaai/z-image-turbo") ==
              "https://api.replicate.com/v1/models/prunaai/z-image-turbo/predictions",
          "official-model predictions URL uses owner/name");

    std::string status;
    std::string output_url;
    std::string poll_url;
    std::string cancel_url;
    std::string error_text;
    check(ainiux::provider::parse_replicate_prediction(
              "{\"status\":\"succeeded\",\"output\":\"https://replicate.delivery/xezq/a.png\","
              "\"urls\":{\"get\":\"https://api.replicate.com/v1/predictions/abc\","
              "\"cancel\":\"https://api.replicate.com/v1/predictions/abc/cancel\"}}",
              status, output_url, poll_url, cancel_url, error_text)
              .ok() &&
              ainiux::provider::replicate_status_succeeded(status) &&
              output_url == "https://replicate.delivery/xezq/a.png",
          "string output URL is parsed");
    check(ainiux::provider::parse_replicate_prediction(
              "{\"status\":\"successful\",\"output\":[\"https://replicate.delivery/xezq/b.png\"]}",
              status, output_url, poll_url, cancel_url, error_text)
              .ok() &&
              ainiux::provider::replicate_status_succeeded(status) &&
              output_url == "https://replicate.delivery/xezq/b.png",
          "array output URL is parsed");
    check(ainiux::provider::parse_replicate_prediction(
              "{\"status\":\"failed\",\"error\":\"nsfw\"}",
              status, output_url, poll_url, cancel_url, error_text)
              .ok() &&
              ainiux::provider::replicate_status_failed(status) &&
              error_text.find("nsfw") != std::string::npos,
          "failed predictions surface error text");
    check(ainiux::provider::parse_replicate_prediction(
              "{\"status\":\"succeeded\",\"output\":null}",
              status, output_url, poll_url, cancel_url, error_text)
              .ok() &&
              output_url.empty(),
          "missing output URL is reported as empty");
}

void test_fal_image_catalog_and_requests() {
    const std::vector<ainiux::provider::Profile> profiles = ainiux::provider::built_in_profiles();
    const ainiux::provider::Profile* fal_ptr = nullptr;
    for (const ainiux::provider::Profile& profile : profiles) {
        if (profile.name == "fal") {
            fal_ptr = &profile;
            break;
        }
    }
    check(fal_ptr != nullptr, "fal profile exists");
    if (fal_ptr == nullptr) return;
    const ainiux::provider::Profile& fal = *fal_ptr;
    check(fal.base_url == "https://queue.fal.run", "fal queue base URL");
    check(!fal.aliases.empty() && fal.aliases.front() == "fal_ai", "fal_ai is an alias");
    check(!fal.key_envs.empty() && fal.key_envs.front() == "FAL_API_KEY", "fal prefers FAL_API_KEY");
    bool has_fal_key = false;
    bool has_ainiux = false;
    for (const std::string& env : fal.key_envs) {
        if (env == "FAL_KEY") has_fal_key = true;
        if (env == "AINIUX_API_KEY") has_ainiux = true;
    }
    check(has_fal_key && !has_ainiux, "fal accepts FAL_KEY and not AINIUX_API_KEY");
    check(!ainiux::provider::is_selectable_provider(fal),
          "fal is image-only and not a chat picker profile");

    const char* argv[] = {"ainiux",
                          "--provider",
                          "fal",
                          "--image",
                          "-p",
                          "a cube",
                          "-m",
                          "fal-ai/flux/schnell",
                          "--header",
                          "Authorization: Key test"};
    ainiux::cli::ParseResult parsed =
        ainiux::cli::parse_args(10, const_cast<char**>(argv));
    check(parsed.error.ok() && parsed.options.image, "fal image args parse");
    ainiux::provider::ContextResult ctx = ainiux::provider::build_context(parsed.options);
    check(ctx.error.ok(), "fal image context builds without a chat endpoint");
    check(ctx.context.profile.name == "fal", "fal image context uses fal");

    const ainiux::ImageCapability* schnell = load_image_model("fal", "fal-ai/flux/schnell");
    if (schnell == nullptr) return;
    std::string size;
    std::string aspect;
    check(ainiux::provider::resolve_image_size(*schnell, "", "16:9", size, aspect).ok() &&
              size == "landscape_16_9",
          "fal flux --ar 16:9 maps to landscape_16_9");
    check(ainiux::provider::resolve_image_size(*schnell, "1k", "", size, aspect).ok() &&
              size == "square_hd",
          "fal flux --size 1k maps to square_hd");
    check(ainiux::provider::resolve_image_size(*schnell, "1024x768", "", size, aspect).ok() &&
              size == "1024x768",
          "fal flux accepts WIDTHxHEIGHT for an ImageSize object");

    ainiux::provider::ImageGenerateRequest request;
    request.capability = *schnell;
    request.protocol = ainiux::ImageProtocol::FalQueue;
    request.model = schnell->api_model;
    request.prompt = "a cat";
    request.size = "landscape_16_9";
    request.output_format = "jpeg";
    std::string body;
    check(ainiux::provider::serialize_fal_request(request, body).ok(), "fal schnell input serializes");
    ainiux::json::ParseResult json_body = ainiux::json::parse(body);
    check(json_body.error.ok() && json_body.value.get("input") == nullptr,
          "fal body is the input object, not wrapped");
    check(json_body.value.get("prompt") && json_body.value.get("prompt")->string == "a cat",
          "fal prompt is sent");
    check(json_body.value.get("image_size") &&
              json_body.value.get("image_size")->string == "landscape_16_9",
          "fal image_size preset is sent");
    check(json_body.value.get("enable_safety_checker") &&
              !json_body.value.get("enable_safety_checker")->boolean,
          "fal enable_safety_checker is false");
    check(json_body.value.get("num_images") && json_body.value.get("num_images")->number == 1.0,
          "fal num_images is 1");

    request.size = "1024x768";
    check(ainiux::provider::serialize_fal_request(request, body).ok(), "fal WxH serializes");
    json_body = ainiux::json::parse(body);
    const ainiux::json::Value* dims = json_body.value.get("image_size");
    check(dims && dims->is_object() && dims->get("width") && dims->get("width")->number == 1024.0 &&
              dims->get("height") && dims->get("height")->number == 768.0,
          "fal WIDTHxHEIGHT becomes an image_size object");

    const ainiux::ImageCapability* nano = load_image_model("fal", "fal-ai/nano-banana-2");
    if (nano == nullptr) return;
    check(ainiux::provider::resolve_image_size(*nano, "1k", "1:1", size, aspect).ok() &&
              size == "1K" && aspect == "1:1",
          "fal nano-banana-2 keeps resolution and aspect separate");
    ainiux::provider::ImageGenerateRequest nano_req;
    nano_req.capability = *nano;
    nano_req.prompt = "bridge";
    nano_req.size = "1K";
    nano_req.aspect = "1:1";
    nano_req.output_format = "png";
    check(ainiux::provider::serialize_fal_request(nano_req, body).ok(), "fal nano-banana serializes");
    json_body = ainiux::json::parse(body);
    check(json_body.value.get("resolution") && json_body.value.get("resolution")->string == "1K",
          "fal nano-banana resolution is sent");
    check(json_body.value.get("aspect_ratio") && json_body.value.get("aspect_ratio")->string == "1:1",
          "fal nano-banana aspect_ratio is sent");
    check(json_body.value.get("safety_tolerance") &&
              json_body.value.get("safety_tolerance")->string == "6",
          "fal nano-banana safety_tolerance is 6");

    const ainiux::ImageCapability* nano3 = load_image_model("fal", "google/nano-banana-3");
    if (nano3 == nullptr) return;
    check(ainiux::provider::resolve_image_size(*nano3, "8k", "16:9", size, aspect).ok() &&
              size == "8K" && aspect == "16:9",
          "fal nano-banana-3 --size 8k maps to 8K and keeps aspect separate");
    ainiux::provider::ImageGenerateRequest nano3_req;
    nano3_req.capability = *nano3;
    nano3_req.prompt = "bridge";
    nano3_req.size = "8K";
    nano3_req.aspect = "16:9";
    nano3_req.output_format = "png";
    check(ainiux::provider::serialize_fal_request(nano3_req, body).ok(),
          "fal nano-banana-3 serializes");
    json_body = ainiux::json::parse(body);
    check(json_body.value.get("resolution") && json_body.value.get("resolution")->string == "8K",
          "fal nano-banana-3 resolution is sent");
    check(json_body.value.get("aspect_ratio") &&
              json_body.value.get("aspect_ratio")->string == "16:9",
          "fal nano-banana-3 aspect_ratio is sent");
    check(json_body.value.get("thinking_level") &&
              json_body.value.get("thinking_level")->string == "medium",
          "fal nano-banana-3 thinking_level default is medium");
    check(json_body.value.get("background") && json_body.value.get("background")->string == "auto",
          "fal nano-banana-3 background default is auto");

    const ainiux::ImageCapability* ideogram = load_image_model("fal", "fal-ai/ideogram/v3");
    if (ideogram == nullptr) return;
    ainiux::provider::ImageGenerateRequest edit;
    edit.capability = *ideogram;
    edit.prompt = "poster";
    ainiux::provider::ImageInput first{"image/png", "AAAA"};
    edit.images.push_back(first);
    check(ainiux::provider::serialize_fal_request(edit, body).ok(), "fal ideogram attach serializes");
    json_body = ainiux::json::parse(body);
    const ainiux::json::Value* urls = json_body.value.get("image_urls");
    check(urls && urls->is_array() && urls->array.size() == 1 &&
              urls->at(0)->string.find("data:image/png;base64,AAAA") == 0,
          "fal ideogram image_urls is a data URL array");

    ainiux::provider::RequestContext context;
    context.base_url = "https://queue.fal.run";
    check(ainiux::provider::fal_queue_url(context, "fal-ai/flux/schnell") ==
              "https://queue.fal.run/fal-ai/flux/schnell",
          "fal queue URL is base plus endpoint id");
    check(ainiux::provider::fal_queue_result_url(context, "fal-ai/flux/schnell", "abc") ==
              "https://queue.fal.run/fal-ai/flux/requests/abc" &&
              ainiux::provider::fal_queue_result_url(
                  context, "minimax/h3-max-turbo/image-to-video", "xyz") ==
                  "https://queue.fal.run/minimax/h3-max-turbo/requests/xyz",
          "fal result URLs strip endpoint subpaths before requests/{request_id}");

    std::string request_id;
    std::string status_url;
    std::string response_url;
    std::string cancel_url;
    check(ainiux::provider::parse_fal_queue_submit(
              "{\"request_id\":\"abc\",\"status_url\":\"https://queue.fal.run/x/status\","
              "\"response_url\":\"https://queue.fal.run/x/response\","
              "\"cancel_url\":\"https://queue.fal.run/x/cancel\"}",
              request_id, status_url, response_url, cancel_url)
              .ok() &&
              request_id == "abc" && status_url.find("/status") != std::string::npos &&
              response_url.find("/response") != std::string::npos,
          "fal submit metadata parses even when it advertises a legacy response URL");
    std::string status;
    std::string error_text;
    check(ainiux::provider::parse_fal_queue_status("{\"status\":\"IN_QUEUE\",\"queue_position\":2}",
                                                   status, error_text)
              .ok() &&
              status == "IN_QUEUE" && !ainiux::provider::fal_status_completed(status),
          "fal IN_QUEUE is not complete");
    check(ainiux::provider::parse_fal_queue_status("{\"status\":\"COMPLETED\"}", status, error_text)
              .ok() &&
              ainiux::provider::fal_status_completed(status),
          "fal COMPLETED is terminal");
    std::string output_url;
    check(ainiux::provider::parse_fal_queue_result(
              "{\"images\":[{\"url\":\"https://v3.fal.media/files/a.png\",\"width\":1024}]}",
              output_url)
              .ok() &&
              output_url == "https://v3.fal.media/files/a.png",
          "fal images[0].url is parsed");
    check(ainiux::provider::parse_fal_queue_status(
              "{\"status\":\"COMPLETED\",\"error\":\"nsfw\"}", status, error_text)
              .ok() &&
              error_text.find("nsfw") != std::string::npos,
          "fal completed-with-error surfaces the message");
}

void test_gemini_image_catalog_and_requests() {
    const std::vector<ainiux::provider::Profile> profiles = ainiux::provider::built_in_profiles();
    const ainiux::provider::Profile* gemini_ptr = nullptr;
    for (const ainiux::provider::Profile& profile : profiles) {
        if (profile.name == "gemini") {
            gemini_ptr = &profile;
            break;
        }
    }
    check(gemini_ptr != nullptr, "gemini profile exists");
    if (gemini_ptr == nullptr) return;
    const ainiux::provider::Profile& gemini = *gemini_ptr;
    check(!gemini.key_envs.empty() && gemini.key_envs.front() == "GEMINI_API_KEY",
          "gemini prefers GEMINI_API_KEY");
    bool has_ainiux = false;
    for (const std::string& env : gemini.key_envs) {
        if (env == "AINIUX_API_KEY") has_ainiux = true;
    }
    check(has_ainiux, "gemini chat still accepts AINIUX_API_KEY");
    check(ainiux::provider::is_selectable_provider(gemini), "gemini stays a chat picker profile");

    const char* argv[] = {"ainiux",
                          "--provider",
                          "gemini",
                          "--image",
                          "-p",
                          "a cube",
                          "-m",
                          "gemini-3.1-flash-image",
                          "--header",
                          "x-goog-api-key: test"};
    ainiux::cli::ParseResult parsed =
        ainiux::cli::parse_args(10, const_cast<char**>(argv));
    check(parsed.error.ok() && parsed.options.image, "gemini image args parse");
    ainiux::provider::ContextResult ctx = ainiux::provider::build_context(parsed.options);
    check(ctx.error.ok(), "gemini image context builds");
    check(ctx.context.profile.name == "gemini", "gemini image context uses gemini");

    const ainiux::ImageCapability* flash =
        load_image_model("gemini", "gemini-3.1-flash-image");
    if (flash == nullptr) return;
    std::string size;
    std::string aspect;
    check(ainiux::provider::resolve_image_size(*flash, "0.5k", "1:1", size, aspect).ok() &&
              size == "0.5K" && aspect == "1:1",
          "gemini flash --size 0.5k maps to 0.5K");
    check(ainiux::provider::resolve_image_size(*flash, "1k", "16:9", size, aspect).ok() &&
              size == "1K" && aspect == "16:9",
          "gemini flash keeps image_size and aspect_ratio separate");
    check(ainiux::provider::resolve_image_size(*flash, "2k", "", size, aspect).ok() &&
              size == "2K",
          "gemini flash --size 2k maps to 2K");

    const ainiux::ImageCapability* lite =
        load_image_model("gemini", "gemini-3.1-flash-lite-image");
    if (lite == nullptr) return;
    check(!ainiux::provider::resolve_image_size(*lite, "2k", "", size, aspect).ok(),
          "gemini lite rejects --size 2k");
    check(ainiux::provider::resolve_image_size(*lite, "1k", "21:9", size, aspect).ok() &&
              size == "1K" && aspect == "21:9",
          "gemini lite accepts 1K and 21:9");
    check(lite->format_default == "jpeg" && lite->format.size() == 1 &&
              lite->format.front() == "jpeg",
          "gemini lite output is jpeg-only");
    check(flash->format_default == "jpeg" && flash->format.size() == 1 &&
              flash->format.front() == "jpeg",
          "gemini 3.1 flash-image output is jpeg-only");
    std::string format_token;
    check(ainiux::provider::normalize_image_format(*lite, "jpeg", format_token).ok() &&
              format_token == "jpeg",
          "gemini lite accepts jpeg");
    check(!ainiux::provider::normalize_image_format(*lite, "png", format_token).ok(),
          "gemini lite rejects png");
    check(!ainiux::provider::normalize_image_format(*flash, "png", format_token).ok(),
          "gemini 3.1 flash-image rejects png");

    ainiux::provider::ImageGenerateRequest request;
    request.capability = *flash;
    request.protocol = ainiux::ImageProtocol::GeminiInteractions;
    request.model = flash->api_model;
    request.prompt = "a cat";
    request.size = "1K";
    request.aspect = "1:1";
    request.output_format = "jpeg";
    std::string body;
    check(ainiux::provider::serialize_gemini_request(request, body).ok(),
          "gemini flash request serializes");
    ainiux::json::ParseResult json_body = ainiux::json::parse(body);
    check(json_body.error.ok(), "gemini body is JSON");
    check(json_body.value.get("model") &&
              json_body.value.get("model")->string == "gemini-3.1-flash-image",
          "gemini model is sent");
    check(json_body.value.get("store") && json_body.value.get("store")->type ==
                                             ainiux::json::Value::Type::Bool &&
              !json_body.value.get("store")->boolean,
          "gemini store is false");
    const ainiux::json::Value* input = json_body.value.get("input");
    check(input && input->is_array() && input->array.size() == 1 &&
              input->at(0)->get("type") && input->at(0)->get("type")->string == "text" &&
              input->at(0)->get("text") && input->at(0)->get("text")->string == "a cat",
          "gemini input is a text part");
    const ainiux::json::Value* format = json_body.value.get("response_format");
    check(format && format->get("type") && format->get("type")->string == "image" &&
              format->get("image_size") && format->get("image_size")->string == "1K" &&
              format->get("aspect_ratio") && format->get("aspect_ratio")->string == "1:1" &&
              format->get("mime_type") && format->get("mime_type")->string == "image/jpeg",
          "gemini response_format uses uppercase K and image/jpeg");

    const ainiux::ImageCapability* nb3 = load_image_model("gemini", "gemini-nano-banana-3");
    if (nb3 == nullptr) return;
    check(ainiux::provider::resolve_image_size(*nb3, "8k", "1:1", size, aspect).ok() &&
              size == "8K" && aspect == "1:1",
          "gemini nano-banana-3 --size 8k maps to 8K");
    check(ainiux::provider::normalize_image_format(*nb3, "png", format_token).ok() &&
              format_token == "png",
          "gemini nano-banana-3 accepts png");
    ainiux::provider::ImageGenerateRequest nb3_req;
    nb3_req.capability = *nb3;
    nb3_req.model = nb3->api_model;
    nb3_req.prompt = "a cat";
    nb3_req.size = "8K";
    nb3_req.aspect = "16:9";
    nb3_req.output_format = "png";
    check(ainiux::provider::serialize_gemini_request(nb3_req, body).ok(),
          "gemini nano-banana-3 request serializes");
    json_body = ainiux::json::parse(body);
    check(json_body.value.get("model") &&
              json_body.value.get("model")->string == "gemini-nano-banana-3",
          "gemini nano-banana-3 model is sent");
    format = json_body.value.get("response_format");
    check(format && format->get("image_size") && format->get("image_size")->string == "8K" &&
              format->get("aspect_ratio") && format->get("aspect_ratio")->string == "16:9" &&
              format->get("mime_type") && format->get("mime_type")->string == "image/png",
          "gemini nano-banana-3 serializes 8K and image/png");
    check(json_body.value.get("safety_settings") == nullptr,
          "gemini omits safety_settings (consumer Gemini API rejects it)");

    ainiux::provider::ImageInput first{"image/png", "AAAA"};
    request.images.push_back(first);
    check(ainiux::provider::serialize_gemini_request(request, body).ok(),
          "gemini attach serializes");
    json_body = ainiux::json::parse(body);
    input = json_body.value.get("input");
    check(input && input->is_array() && input->array.size() == 2 &&
              input->at(1)->get("type") && input->at(1)->get("type")->string == "image" &&
              input->at(1)->get("data") && input->at(1)->get("data")->string == "AAAA" &&
              input->at(1)->get("mime_type") &&
              input->at(1)->get("mime_type")->string == "image/png",
          "gemini --attach is an image content part, not a data URL");

    const ainiux::ImageCapability* legacy =
        load_image_model("gemini", "gemini-2.5-flash-image");
    if (legacy == nullptr) return;
    ainiux::provider::ImageGenerateRequest legacy_req;
    legacy_req.capability = *legacy;
    legacy_req.prompt = "bridge";
    legacy_req.size = "1K";
    legacy_req.aspect = "16:9";
    legacy_req.output_format = "jpeg";
    check(ainiux::provider::serialize_gemini_request(legacy_req, body).ok(),
          "gemini 2.5 request serializes");
    json_body = ainiux::json::parse(body);
    format = json_body.value.get("response_format");
    check(format && format->get("image_size") == nullptr && format->get("aspect_ratio") &&
              format->get("aspect_ratio")->string == "16:9" && format->get("mime_type") &&
              format->get("mime_type")->string == "image/jpeg",
          "gemini 2.5 omits image_size and defaults mime_type to image/jpeg");

    ainiux::provider::RequestContext context;
    context.base_url = "https://generativelanguage.googleapis.com/v1beta/openai";
    check(ainiux::provider::gemini_interactions_url(context) ==
              "https://generativelanguage.googleapis.com/v1beta/interactions",
          "gemini interactions URL strips /openai");
    context.base_url = "https://generativelanguage.googleapis.com/v1beta/openai/";
    check(ainiux::provider::gemini_interactions_url(context) ==
              "https://generativelanguage.googleapis.com/v1beta/interactions",
          "gemini interactions URL strips trailing slash and /openai");
    context.base_url = "https://proxy.example/v1beta";
    check(ainiux::provider::gemini_interactions_url(context) ==
              "https://proxy.example/v1beta/interactions",
          "gemini interactions URL joins /interactions on a native base");

    ainiux::provider::ImageGenerateResult generated;
    check(ainiux::provider::parse_gemini_interaction(
              "{\"status\":\"completed\",\"steps\":["
              "{\"type\":\"thought\",\"content\":[{\"type\":\"image\",\"data\":\"dGhvdWdodA==\"}]},"
              "{\"type\":\"model_output\",\"content\":["
              "{\"type\":\"text\",\"text\":\"ok\"},"
              "{\"type\":\"image\",\"mime_type\":\"image/png\",\"data\":\" aGk= \"}]}]}",
              generated)
              .ok() &&
              generated.bytes == "hi" && generated.output_format == "png",
          "gemini parser takes the last model_output image and ignores thought images");
    check(ainiux::provider::parse_gemini_interaction(
              "{\"output_image\":{\"type\":\"image\",\"data\":\"aGk=\",\"mime_type\":\"image/jpeg\"}}",
              generated)
              .ok() &&
              generated.bytes == "hi" && generated.output_format == "jpeg",
          "gemini parser falls back to output_image.data");
    check(!ainiux::provider::parse_gemini_interaction(
               "{\"status\":\"failed\",\"errors\":[{\"message\":\"blocked\"}]}", generated)
               .ok(),
          "gemini failed status is an error");
    check(!ainiux::provider::parse_gemini_interaction("{\"status\":\"completed\",\"steps\":[]}",
                                                      generated)
               .ok(),
          "gemini completed without an image is an error");
}

void test_xai_imagine_image_catalog_and_requests() {
    ainiux::config::ParseResult parsed = ainiux::config::read_file("config/images.conf");
    ainiux::cli::Options options;
    check(parsed.error.ok() && ainiux::config::apply_images_document(parsed.document, options).ok(),
          "bundled image catalog parses for xAI Imagine");
    check(ainiux::config::default_image_model(options.image_catalog, "xai") ==
              "grok-imagine-image-2.0",
          "xai default image model is grok-imagine-image-2.0");
    const ainiux::ImageCapability* imagine = ainiux::config::resolve_image_capability(
        options.image_catalog, "xai", "grok-imagine-image-2.0");
    check(imagine != nullptr && imagine->protocol == ainiux::ImageProtocol::XaiImagine &&
              imagine->edits && imagine->max_input_images == 5 &&
              imagine->size_field == "resolution",
          "grok-imagine-image-2.0 matches xai_imagine");
    check(ainiux::config::image_protocol_implemented(ainiux::ImageProtocol::XaiImagine),
          "xai_imagine is implemented");
    bool has_grok_key = false;
    for (const ainiux::provider::Profile& profile : ainiux::provider::built_in_profiles()) {
        if (profile.name != "xai") continue;
        for (const std::string& env : profile.key_envs) {
            if (env == "GROK_API_KEY") has_grok_key = true;
        }
    }
    check(has_grok_key, "xai profile accepts GROK_API_KEY");
    if (!imagine) return;

    ainiux::provider::ImageGenerateRequest request;
    request.capability = *imagine;
    request.protocol = ainiux::ImageProtocol::XaiImagine;
    request.model = imagine->api_model;
    request.prompt = "a red cube";
    request.size = "1k";
    request.aspect = "1:1";
    request.quality = "low";
    std::string body;
    check(ainiux::provider::serialize_xai_imagine_request(request, body).ok(),
          "xAI Imagine generation serializes");
    ainiux::json::ParseResult json_body = ainiux::json::parse(body);
    check(json_body.error.ok() &&
              field(json_body.value, "model") &&
              field(json_body.value, "model")->string == "grok-imagine-image-2.0" &&
              field(json_body.value, "response_format") &&
              field(json_body.value, "response_format")->string == "b64_json" &&
              field(json_body.value, "resolution") &&
              field(json_body.value, "resolution")->string == "1k" &&
              field(json_body.value, "aspect_ratio") &&
              field(json_body.value, "quality") &&
              field(json_body.value, "image") == nullptr,
          "xAI Imagine generation sends extras without an image object");

    request.images.push_back({"image/png", "AAAA"});
    check(ainiux::provider::serialize_xai_imagine_request(request, body).ok(),
          "xAI Imagine single edit serializes");
    json_body = ainiux::json::parse(body);
    check(json_body.error.ok() && field(json_body.value, "image") &&
              field(field(json_body.value, "image"), "url") &&
              field(field(json_body.value, "image"), "url")->string.find("data:image/png;base64,") == 0 &&
              field(json_body.value, "images") == nullptr,
          "xAI Imagine single edit uses image.url data URI");

    request.images.push_back({"image/jpeg", "BBBB"});
    check(ainiux::provider::serialize_xai_imagine_request(request, body).ok(),
          "xAI Imagine multi edit serializes");
    json_body = ainiux::json::parse(body);
    check(json_body.error.ok() && field(json_body.value, "images") &&
              field(json_body.value, "images")->is_array() &&
              field(json_body.value, "images")->array.size() == 2 &&
              field(json_body.value, "image") == nullptr,
          "xAI Imagine multi edit uses images[] and omits image");

    ainiux::provider::ImageGenerateResult decoded;
    check(ainiux::provider::parse_xai_imagine_response(
              "{\"data\":[{\"b64_json\":\"AAAA\",\"mime_type\":\"image/jpeg\"}]}", decoded).ok(),
          "xAI Imagine parses b64_json");
    check(!ainiux::provider::parse_xai_imagine_response(
               "{\"data\":[{\"url\":\"https://example.test/x.jpg\"}]}", decoded).ok(),
          "xAI Imagine URL-only bodies fail when b64_json was requested");
}

void test_image_output_path_allocation() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "ainiux-image-alloc-test";
    std::error_code ignored;
    fs::remove_all(dir, ignored);
    fs::create_directories(dir, ignored);
    const std::string dir_utf8 = dir.u8string();
    {
        std::ofstream existing(dir / "image1.png", std::ios::binary);
        existing << "x";
    }
    std::string path;
    check(ainiux::provider::allocate_unused_image_path(dir_utf8, "png", path).ok(),
          "allocate unused image path");
    check(path.find("image2.png") != std::string::npos,
          "allocation skips an existing image1.png");
    fs::remove_all(dir, ignored);
}

void test_video_catalog_settings_and_request() {
    ainiux::config::ParseResult parsed = ainiux::config::read_file("config/videos.conf");
    ainiux::cli::Options options;
    check(parsed.error.ok() && ainiux::config::apply_videos_document(parsed.document, options).ok(),
          "bundled video catalog parses");
    check(options.video_catalog.models.size() == 36,
          "video catalog includes fal, replicate, xAI Imagine, and Gemini endpoints");
    options.video = true;
    options.provider = "fal";
    options.key = "test-key";
    options.prompt = "test video";
    check(ainiux::provider::build_context(options).error.ok(),
          "fal video mode does not require a chat endpoint");
    options.provider = "replicate";
    check(ainiux::provider::build_context(options).error.ok(),
          "replicate video mode does not require a chat endpoint");
    check(ainiux::config::default_video_model(options.video_catalog, "replicate") ==
              "prunaai/p-video",
          "replicate video default is prunaai/p-video");
    options.provider = "xai";
    check(ainiux::provider::build_context(options).error.ok(),
          "xai video mode reuses the chat xAI profile");
    check(ainiux::config::default_video_model(options.video_catalog, "xai") ==
              "grok-imagine-video-1.5",
          "xai video default is grok-imagine-video-1.5");
    options.provider = "gemini";
    check(ainiux::provider::build_context(options).error.ok(),
          "gemini video mode reuses the chat Gemini profile");
    check(ainiux::config::default_video_model(options.video_catalog, "gemini") ==
              "gemini-omni-1.1-flash",
          "gemini video default is gemini-omni-1.1-flash");
    options.provider = "fal";
    check(ainiux::config::default_video_model(options.video_catalog, "fal") ==
              "minimax/h3-max-turbo/text-to-video",
          "video catalog selects H3 Max Turbo text-to-video by default");
    const ainiux::VideoCapability* capability = ainiux::config::resolve_video_capability(
        options.video_catalog, "fal", "minimax/h3-max-turbo/image-to-video");
    check(capability != nullptr && capability->input_mode == ainiux::VideoInputMode::Image,
          "video catalog resolves image-to-video capabilities");
    const ainiux::VideoCapability* references = ainiux::config::resolve_video_capability(
        options.video_catalog, "fal", "minimax/h3-max/reference-to-video");
    check(references != nullptr && references->max_input_total == 12,
          "video catalog preserves combined multimodal reference limits");
    const ainiux::VideoCapability* veo = ainiux::config::resolve_video_capability(
        options.video_catalog, "fal", "fal-ai/veo3.1/fast/image-to-video");
    check(veo != nullptr && veo->max_input_image_bytes == 8 * 1024 * 1024,
          "video catalog preserves model-specific media byte limits");
    if (!capability) return;
    ainiux::json::Value duration; duration.type = ainiux::json::Value::Type::Number; duration.number = 5;
    ainiux::json::Value resolution; resolution.type = ainiux::json::Value::Type::String; resolution.string = "480P";
    std::map<std::string, ainiux::json::Value> normalized;
    check(ainiux::provider::normalize_video_settings(*capability,
              {{"duration", duration}, {"resolution", resolution}}, normalized).ok() &&
              normalized.count("duration") && normalized.count("resolution"),
          "video scalar settings validate and map to provider fields");
    ainiux::provider::VideoGenerateRequest request;
    request.prompt = "animate the chart"; request.capability = *capability; request.settings = normalized;
    ainiux::provider::VideoInput image; image.mime_type = "image/png";
    image.remote_url = "https://fal.media/files/example.png"; request.inputs.push_back(std::move(image));
    ainiux::json::Value wire;
    check(ainiux::provider::build_fal_video_input(request, wire).ok() &&
              field(wire, "image_url") && field(wire, "image_url")->string.find("https://") == 0,
          "video request uses uploaded fal CDN URLs");
    std::string url;
    check(ainiux::provider::parse_fal_video_result(
              "{\"video\":{\"url\":\"https://fal.media/out.mp4\"}}", url).ok() &&
              url == "https://fal.media/out.mp4",
          "video result parser extracts video.url");

    const ainiux::VideoCapability* pvideo = ainiux::config::resolve_video_capability(
        options.video_catalog, "replicate", "prunaai/p-video");
    check(pvideo != nullptr && pvideo->protocol == ainiux::VideoProtocol::ReplicatePredictions &&
              pvideo->input_mode == ainiux::VideoInputMode::Mixed &&
              pvideo->start_image_field == "image" && pvideo->end_image_field == "last_frame_image",
          "p-video is a mixed Replicate catalog record");
    const ainiux::VideoCapability* grok = ainiux::config::resolve_video_capability(
        options.video_catalog, "replicate", "xai/grok-imagine-video-1.5");
    check(grok != nullptr && grok->input_mode == ainiux::VideoInputMode::Image,
          "grok-imagine-video-1.5 requires a start image");
    if (!pvideo) return;

    ainiux::provider::VideoGenerateRequest replicate_request;
    replicate_request.prompt = "a paper boat";
    replicate_request.capability = *pvideo;
    ainiux::json::Value fps; fps.type = ainiux::json::Value::Type::String; fps.string = "24";
    replicate_request.settings["fps"] = fps;
    ainiux::provider::VideoInput start; start.mime_type = "image/png";
    start.remote_url = "https://api.replicate.com/v1/files/start";
    ainiux::provider::VideoInput last; last.mime_type = "image/jpeg";
    last.remote_url = "https://api.replicate.com/v1/files/last";
    ainiux::provider::VideoInput audio; audio.mime_type = "audio/mpeg";
    audio.remote_url = "https://api.replicate.com/v1/files/audio";
    replicate_request.inputs.push_back(start);
    replicate_request.inputs.push_back(last);
    replicate_request.inputs.push_back(audio);
    ainiux::json::Value replicate_wire;
    check(ainiux::provider::build_replicate_video_input(replicate_request, replicate_wire).ok() &&
              field(replicate_wire, "input") &&
              field(field(replicate_wire, "input"), "image") &&
              field(field(replicate_wire, "input"), "image")->string.find("files/start") !=
                  std::string::npos &&
              field(field(replicate_wire, "input"), "last_frame_image") &&
              field(field(replicate_wire, "input"), "audio") &&
              field(field(replicate_wire, "input"), "fps") &&
              field(field(replicate_wire, "input"), "fps")->type ==
                  ainiux::json::Value::Type::Number,
          "replicate p-video maps start/end images, scalar audio, and numeric enums");

    const ainiux::VideoCapability* kling = ainiux::config::resolve_video_capability(
        options.video_catalog, "replicate", "kwaivgi/kling-v3-omni-video");
    check(kling != nullptr, "kling omni catalog record exists");
    if (kling) {
        ainiux::provider::VideoGenerateRequest kling_request;
        kling_request.prompt = "a trailer";
        kling_request.capability = *kling;
        ainiux::provider::VideoInput a; a.mime_type = "image/png";
        a.remote_url = "https://api.replicate.com/v1/files/a";
        ainiux::provider::VideoInput b; b.mime_type = "image/png";
        b.remote_url = "https://api.replicate.com/v1/files/b";
        ainiux::provider::VideoInput c; c.mime_type = "image/png";
        c.remote_url = "https://api.replicate.com/v1/files/c";
        ainiux::provider::VideoInput clip; clip.mime_type = "video/mp4";
        clip.remote_url = "https://api.replicate.com/v1/files/clip";
        kling_request.inputs = {a, b, c, clip};
        ainiux::json::Value kling_wire;
        const ainiux::json::Value* input = nullptr;
        check(ainiux::provider::build_replicate_video_input(kling_request, kling_wire).ok() &&
                  (input = field(kling_wire, "input")) != nullptr &&
                  field(input, "start_image") && field(input, "end_image") &&
                  field(input, "reference_images") &&
                  field(input, "reference_images")->is_array() &&
                  field(input, "reference_images")->array.size() == 1 &&
                  field(input, "reference_video") &&
                  field(input, "reference_video")->is_string(),
              "kling omni maps start/end, leftover images, and a scalar reference video");
    }

    const ainiux::VideoCapability* seedance = ainiux::config::resolve_video_capability(
        options.video_catalog, "replicate", "bytedance/seedance-2.0");
    check(seedance != nullptr, "seedance 2.0 catalog record exists");
    if (seedance) {
        ainiux::provider::VideoGenerateRequest seedance_request;
        seedance_request.prompt = "two subjects";
        seedance_request.capability = *seedance;
        ainiux::provider::VideoInput one; one.mime_type = "image/png";
        one.remote_url = "https://api.replicate.com/v1/files/one";
        ainiux::provider::VideoInput two; two.mime_type = "image/png";
        two.remote_url = "https://api.replicate.com/v1/files/two";
        seedance_request.inputs = {one, two};
        ainiux::json::Value frames;
        check(ainiux::provider::build_replicate_video_input(seedance_request, frames).ok() &&
                  field(field(frames, "input"), "image") &&
                  field(field(frames, "input"), "last_frame_image") &&
                  field(field(frames, "input"), "reference_images") == nullptr,
              "seedance uses start/end frames when only images are attached");
        ainiux::provider::VideoInput motion; motion.mime_type = "video/mp4";
        motion.remote_url = "https://api.replicate.com/v1/files/motion";
        seedance_request.inputs.push_back(motion);
        ainiux::json::Value refs;
        const ainiux::json::Value* input = nullptr;
        check(ainiux::provider::build_replicate_video_input(seedance_request, refs).ok() &&
                  (input = field(refs, "input")) != nullptr &&
                  field(input, "image") == nullptr &&
                  field(input, "last_frame_image") == nullptr &&
                  field(input, "reference_images") &&
                  field(input, "reference_images")->is_array() &&
                  field(input, "reference_images")->array.size() == 2 &&
                  field(input, "reference_videos") &&
                  field(input, "reference_videos")->is_array(),
              "seedance sends reference arrays when a video is attached");
    }

    const ainiux::VideoCapability* xai_text = ainiux::config::resolve_video_capability(
        options.video_catalog, "xai", "grok-imagine-video-1.5");
    const ainiux::VideoCapability* xai_image = ainiux::config::resolve_video_capability(
        options.video_catalog, "xai", "grok-imagine-video-1.5/image-to-video");
    const ainiux::VideoCapability* xai_ref = ainiux::config::resolve_video_capability(
        options.video_catalog, "xai", "grok-imagine-video-1.5/reference-to-video");
    check(xai_text != nullptr && xai_text->protocol == ainiux::VideoProtocol::XaiImagine &&
              xai_text->input_mode == ainiux::VideoInputMode::Text &&
              xai_text->api_model == "grok-imagine-video-1.5" &&
              xai_image != nullptr && xai_image->input_mode == ainiux::VideoInputMode::Image &&
              xai_image->api_model == "grok-imagine-video-1.5/image-to-video" &&
              xai_ref != nullptr && xai_ref->input_mode == ainiux::VideoInputMode::Reference &&
              xai_ref->api_model == "grok-imagine-video-1.5/reference-to-video" &&
              xai_text != xai_image && xai_image != xai_ref,
          "xAI Imagine video text, image, and reference records stay distinct");
    if (!xai_text || !xai_image || !xai_ref) return;

    ainiux::provider::VideoGenerateRequest xai_request;
    xai_request.prompt = "a red cube rotating";
    xai_request.capability = *xai_text;
    duration.type = ainiux::json::Value::Type::Number;
    duration.number = 1;
    resolution.type = ainiux::json::Value::Type::String;
    resolution.string = "480p";
    xai_request.settings["duration"] = duration;
    xai_request.settings["resolution"] = resolution;
    ainiux::json::Value xai_wire;
    check(ainiux::provider::build_xai_imagine_video_input(xai_request, xai_wire).ok() &&
              field(xai_wire, "model") &&
              field(xai_wire, "model")->string == "grok-imagine-video-1.5" &&
              field(xai_wire, "prompt") && field(xai_wire, "duration") &&
              field(xai_wire, "image") == nullptr &&
              field(xai_wire, "reference_images") == nullptr,
          "xAI text-to-video omits image fields");

    xai_request.capability = *xai_image;
    ainiux::provider::VideoInput still;
    still.mime_type = "image/png";
    still.bytes = std::make_shared<const std::string>(std::string("png"));
    xai_request.inputs = {still};
    check(ainiux::provider::build_xai_imagine_video_input(xai_request, xai_wire).ok() &&
              field(xai_wire, "model") &&
              field(xai_wire, "model")->string == "grok-imagine-video-1.5" &&
              field(xai_wire, "image") && field(field(xai_wire, "image"), "url") &&
              field(field(xai_wire, "image"), "url")->string.find("data:image/png;base64,") == 0 &&
              field(xai_wire, "reference_images") == nullptr,
          "xAI image-to-video sends a single image.url data URI");

    xai_request.capability = *xai_ref;
    ainiux::provider::VideoInput second = still;
    xai_request.inputs = {still, second};
    check(ainiux::provider::build_xai_imagine_video_input(xai_request, xai_wire).ok() &&
              field(xai_wire, "model") &&
              field(xai_wire, "model")->string == "grok-imagine-video-1.5" &&
              field(xai_wire, "reference_images") &&
              field(xai_wire, "reference_images")->is_array() &&
              field(xai_wire, "reference_images")->array.size() == 2 &&
              field(xai_wire, "image") == nullptr,
          "xAI reference-to-video sends reference_images and omits image");

    std::string status, request_id, output_url, error_text;
    check(ainiux::provider::parse_xai_imagine_video_status(
              "{\"request_id\":\"abc\"}", status, request_id, output_url, error_text).ok() &&
              request_id == "abc" && status.empty(),
          "xAI submit body exposes request_id");
    check(ainiux::provider::parse_xai_imagine_video_status(
              "{\"status\":\"pending\"}", status, request_id, output_url, error_text).ok() &&
              status == "pending",
          "xAI pending poll is not terminal");
    check(ainiux::provider::parse_xai_imagine_video_status(
              "{\"status\":\"done\",\"video\":{\"url\":\"https://vidgen.x.ai/out.mp4\"}}",
              status, request_id, output_url, error_text).ok() &&
              status == "done" && output_url.find("https://") == 0,
          "xAI done poll exposes video.url");
    check(ainiux::provider::parse_xai_imagine_video_status(
              "{\"status\":\"failed\",\"error\":{\"message\":\"bad prompt\"}}",
              status, request_id, output_url, error_text).ok() &&
              status == "failed" && error_text.find("bad prompt") != std::string::npos,
          "xAI failed poll surfaces the provider message");

    const ainiux::VideoCapability* omni = ainiux::config::resolve_video_capability(
        options.video_catalog, "gemini", "gemini-omni-1.1-flash");
    const ainiux::VideoCapability* veo_text = ainiux::config::resolve_video_capability(
        options.video_catalog, "gemini", "veo-3.1-generate-preview");
    const ainiux::VideoCapability* veo_image = ainiux::config::resolve_video_capability(
        options.video_catalog, "gemini", "veo-3.1-generate-preview/image-to-video");
    const ainiux::VideoCapability* veo_ref = ainiux::config::resolve_video_capability(
        options.video_catalog, "gemini", "veo-3.1-generate-preview/reference-to-video");
    const ainiux::VideoCapability* veo_fast = ainiux::config::resolve_video_capability(
        options.video_catalog, "gemini", "veo-3.1-fast-generate-preview");
    const ainiux::VideoCapability* veo_lite_ref = ainiux::config::resolve_video_capability(
        options.video_catalog, "gemini", "veo-3.1-lite-generate-preview/reference-to-video");
    check(omni != nullptr && omni->protocol == ainiux::VideoProtocol::GeminiInteractions &&
              omni->input_mode == ainiux::VideoInputMode::Mixed &&
              veo_text != nullptr && veo_text->protocol == ainiux::VideoProtocol::GeminiVeo &&
              veo_text->input_mode == ainiux::VideoInputMode::Text &&
              veo_image != nullptr && veo_image->input_mode == ainiux::VideoInputMode::Image &&
              veo_ref != nullptr && veo_ref->input_mode == ainiux::VideoInputMode::Reference &&
              veo_fast != nullptr && veo_lite_ref == nullptr,
          "Gemini Omni and Veo 3.1 catalog records stay distinct");
    if (!omni || !veo_text || !veo_image || !veo_ref) return;

    ainiux::provider::VideoGenerateRequest gemini_request;
    gemini_request.prompt = "a red cube rotating";
    gemini_request.capability = *omni;
    gemini_request.settings["aspect_ratio"] = resolution;
    gemini_request.settings["aspect_ratio"].string = "16:9";
    gemini_request.settings["resolution"] = resolution;
    gemini_request.settings["resolution"].string = "360p";
    ainiux::json::Value omni_wire;
    check(ainiux::provider::build_gemini_omni_video_request(gemini_request, omni_wire).ok() &&
              field(omni_wire, "model") &&
              field(omni_wire, "model")->string == "gemini-omni-1.1-flash" &&
              field(omni_wire, "store") && field(omni_wire, "store")->boolean == true &&
              field(omni_wire, "response_format") &&
              field(field(omni_wire, "response_format"), "type") &&
              field(field(omni_wire, "response_format"), "type")->string == "video" &&
              field(field(omni_wire, "response_format"), "delivery") &&
              field(field(omni_wire, "response_format"), "delivery")->string == "uri" &&
              field(omni_wire, "instances") == nullptr,
          "Gemini Omni video uses Interactions with URI delivery");

    ainiux::provider::VideoInput gemini_still;
    gemini_still.mime_type = "image/png";
    gemini_still.bytes = std::make_shared<const std::string>(std::string("png"));
    gemini_request.inputs = {gemini_still};
    check(ainiux::provider::build_gemini_omni_video_request(gemini_request, omni_wire).ok() &&
              field(omni_wire, "input") && field(omni_wire, "input")->is_array() &&
              field(omni_wire, "input")->array.size() == 2 &&
              field(omni_wire, "image") == nullptr &&
              field(omni_wire, "referenceImages") == nullptr,
          "Gemini Omni attachments are Interactions image parts");

    gemini_request.capability = *veo_text;
    gemini_request.inputs.clear();
    gemini_request.settings.clear();
    duration.type = ainiux::json::Value::Type::Number;
    duration.number = 4;
    gemini_request.settings["durationSeconds"] = duration;
    gemini_request.settings["aspectRatio"] = resolution;
    gemini_request.settings["aspectRatio"].string = "16:9";
    gemini_request.settings["resolution"] = resolution;
    gemini_request.settings["resolution"].string = "720p";
    ainiux::json::Value veo_wire;
    check(ainiux::provider::build_gemini_veo_video_input(gemini_request, veo_wire).ok() &&
              field(veo_wire, "instances") && field(veo_wire, "instances")->is_array() &&
              field(field(veo_wire, "instances")->at(0), "prompt") &&
              field(field(veo_wire, "instances")->at(0), "image") == nullptr &&
              field(veo_wire, "parameters") &&
              field(field(veo_wire, "parameters"), "durationSeconds") &&
              field(field(veo_wire, "parameters"), "durationSeconds")->type ==
                  ainiux::json::Value::Type::Number &&
              field(field(veo_wire, "parameters"), "durationSeconds")->number == 4 &&
              field(field(veo_wire, "parameters"), "aspectRatio") &&
              field(field(veo_wire, "parameters"), "aspectRatio")->is_string() &&
              field(field(veo_wire, "parameters"), "personGeneration") == nullptr,
          "Veo text-to-video uses instances and numeric durationSeconds");
    std::map<std::string, ainiux::json::Value> veo_defaults;
    check(ainiux::provider::normalize_video_settings(*veo_text, {}, veo_defaults).ok() &&
              veo_defaults.count("personGeneration") == 0,
          "Veo catalog omits personGeneration");
    ainiux::json::Value duration_text;
    duration_text.type = ainiux::json::Value::Type::String;
    duration_text.string = "8";
    gemini_request.settings["durationSeconds"] = duration_text;
    check(ainiux::provider::build_gemini_veo_video_input(gemini_request, veo_wire).ok() &&
              field(field(veo_wire, "parameters"), "durationSeconds") &&
              field(field(veo_wire, "parameters"), "durationSeconds")->type ==
                  ainiux::json::Value::Type::Number &&
              field(field(veo_wire, "parameters"), "durationSeconds")->number == 8,
          "Veo catalog string durationSeconds is sent as a number");

    gemini_request.capability = *veo_image;
    gemini_request.inputs = {gemini_still};
    ainiux::provider::VideoInput gemini_last = gemini_still;
    gemini_request.inputs.push_back(gemini_last);
    check(ainiux::provider::build_gemini_veo_video_input(gemini_request, veo_wire).ok() &&
              field(field(veo_wire, "instances")->at(0), "image") &&
              field(field(field(veo_wire, "instances")->at(0), "image"), "inlineData") &&
              field(field(veo_wire, "instances")->at(0), "lastFrame") &&
              field(field(veo_wire, "instances")->at(0), "referenceImages") == nullptr,
          "Veo image-to-video sends image and lastFrame inlineData");

    gemini_request.capability = *veo_ref;
    check(ainiux::provider::build_gemini_veo_video_input(gemini_request, veo_wire).ok() &&
              field(field(veo_wire, "instances")->at(0), "referenceImages") &&
              field(field(veo_wire, "instances")->at(0), "referenceImages")->is_array() &&
              field(field(veo_wire, "instances")->at(0), "referenceImages")->array.size() == 2 &&
              field(field(veo_wire, "instances")->at(0), "image") == nullptr,
          "Veo reference-to-video sends referenceImages and omits image");

    bool done = false;
    std::string operation_name, output_uri, gemini_error;
    check(ainiux::provider::parse_gemini_veo_operation(
              "{\"name\":\"models/veo-3.1-generate-preview/operations/abc\"}",
              done, operation_name, output_uri, gemini_error)
              .ok() &&
              operation_name.find("operations/abc") != std::string::npos && !done,
          "Veo submit body exposes the operation name");
    check(ainiux::provider::parse_gemini_veo_operation(
              "{\"done\":false}", done, operation_name, output_uri, gemini_error)
              .ok() &&
              !done,
          "Veo pending poll is not terminal");
    check(ainiux::provider::parse_gemini_veo_operation(
              "{\"done\":true,\"response\":{\"generateVideoResponse\":{\"generatedSamples\":"
              "[{\"video\":{\"uri\":\"https://generativelanguage.googleapis.com/v1beta/files/"
              "abc:download?alt=media\"}}]}}}",
              done, operation_name, output_uri, gemini_error)
              .ok() &&
              done && output_uri.find("https://") == 0,
          "Veo done poll exposes video.uri");
    check(ainiux::provider::parse_gemini_veo_operation(
              "{\"done\":true,\"error\":{\"message\":\"bad prompt\"}}", done, operation_name,
              output_uri, gemini_error)
              .ok() &&
              done && gemini_error.find("bad prompt") != std::string::npos,
          "Veo failed operation surfaces the provider message");

    std::string omni_status, omni_uri, omni_b64, omni_error;
    check(ainiux::provider::parse_gemini_omni_video_response(
              "{\"status\":\"completed\",\"steps\":[{\"type\":\"model_output\",\"content\":"
              "[{\"type\":\"video\",\"uri\":\"https://generativelanguage.googleapis.com/v1beta/"
              "files/xyz:download?alt=media\"}]}]}",
              omni_status, omni_uri, omni_b64, omni_error)
              .ok() &&
              omni_status == "completed" && omni_uri.find("files/xyz") != std::string::npos,
          "Omni REST steps expose a video URI");
    check(ainiux::provider::parse_gemini_omni_video_response(
              "{\"status\":\"completed\",\"steps\":[{\"type\":\"model_output\",\"content\":"
              "[{\"type\":\"video\",\"data\":\"AAAA\",\"mime_type\":\"video/mp4\"}]}]}",
              omni_status, omni_uri, omni_b64, omni_error)
              .ok() &&
              omni_b64 == "AAAA",
          "Omni REST steps expose inline video data");
}

void test_native_tool_keep_alive_waiting_callback() {
    const std::string keep_alive_then_content =
        ": keep-alive\n\n"
        ": keep-alive\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\"hello\"}}]}\n\n"
        ": keep-alive\n\n"
        "data: [DONE]\n\n";
    ainiux::provider::ToolRoundResult result;
    ToolStreamCallbacks callbacks;
    ainiux::Error error = run_tool_stream_from_body(keep_alive_then_content, result, callbacks);
    check(error.ok(), "comment-only keep-alives then content complete a tool round");
    check(callbacks.waiting == 1,
          "waiting callback fires once for keep-alive comments before data");
    check(callbacks.working == 1, "working callback still fires when visible content starts");
    check(callbacks.content == "hello", "content callback receives the later data event");
    check(callbacks.reasoning.empty(), "keep-alive comments are not reasoning text");
    check(callbacks.request_events == 1 && callbacks.response_events == 1,
          "keep-alives do not emit extra tool-round observer events");

    const std::string reasoning_then_keep_alive =
        "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"inspect\"}}]}\n\n"
        ": keep-alive\n\n"
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"c1\","
        "\"function\":{\"name\":\"read_file\",\"arguments\":\"{}\"}}]}}]}\n\n"
        "data: [DONE]\n\n";
    result = {};
    callbacks = {};
    error = run_tool_stream_from_body(reasoning_then_keep_alive, result, callbacks);
    check(error.ok() && result.tool_calls.size() == 1,
          "reasoning then keep-alive then a tool call completes");
    check(callbacks.waiting == 0,
          "keep-alives after a data event do not fire the waiting callback");
    check(callbacks.reasoning == "inspect" && callbacks.working == 1,
          "reasoning and working callbacks still run after later keep-alives");
}

}  // namespace

void run_all() {
    test_image_size_resolver();
    test_image_request_and_response();
    test_replicate_image_catalog_and_requests();
    test_fal_image_catalog_and_requests();
    test_gemini_image_catalog_and_requests();
    test_xai_imagine_image_catalog_and_requests();
    test_image_output_path_allocation();
    test_video_catalog_settings_and_request();
    test_http_status_errors_are_friendly();
    test_openrouter_nested_provider_errors_are_unwrapped();
    test_chat_sse_accepts_cr_only_event_boundaries();
    test_chat_sse_streaming_reasoning_content();
    test_chat_sse_openrouter_reasoning_details_text();
    test_chat_sse_openrouter_reasoning_not_duplicated_with_details();
    test_chat_sse_openrouter_reasoning_summary_and_text();
    test_chat_sse_reasoning_normalizes_crlf();
    test_chat_sse_accepts_batched_json_data_lines();
    test_chat_sse_accepts_concatenated_json_payloads();
    test_chat_sse_accepts_concatenated_reasoning_payloads();
    test_chat_sse_accepts_concatenated_payloads_with_leaked_data_prefixes();
    test_chat_sse_accepts_concatenated_payloads_with_sse_metadata_prefixes();
    test_chat_sse_concatenated_payload_split_ignores_content_braces();
    test_chat_sse_accepts_json_payload_immediately_followed_by_done();
    test_responses_sse_accepts_concatenated_json_payloads();
    test_empty_provider_streams_are_rejected();
    test_explicit_chat_url_does_not_require_base_when_model_set();
    test_image_capability_detection();
    test_provider_lookup_metadata();
    test_lmstudio_context();
    test_lmstudio_shortcut_context();
    test_parse_models_response_llama_server_hybrid();
    test_parse_models_response_llamacpp_meta();
    test_model_context_window_tokens();
    test_models_markdown_format();
    test_apply_provider_target_accepts_custom_url();
    test_gemini_uses_chat_after_inherited_responses();
    test_tui_local_endpoint_auto_selects_model();
    test_tui_startup_provider_selection_helpers();
    test_editor_startup_local_only_default();
    test_editor_defaults_offline_without_credentials();
    test_openai_unwraps_line_wrapped_api_key();
    test_header_rejects_line_breaks();
    test_editor_model_selection_restore_requires_available_endpoint();
    test_cli_target_change_clears_stale_remembered_model();
    test_none_provider_allows_an_empty_endpoint();
    test_openai_context_allows_missing_model();
    test_openrouter_shortcut_context();
    test_opengateway_shortcut_context();
    test_provider_unicode_request_serialization();
    test_openrouter_session_stickiness_serialization();
    test_provider_capabilities_and_responses_context();
    test_openai_defaults_to_responses();
    test_xai_and_deepseek_accept_responses();
    test_hosted_web_search_serialization();
    test_hosted_web_search_parse_and_images();
    test_provider_registry_resolves_added_profiles();
    test_provider_responses_unsupported_and_override();
    test_provider_reasoning_request_compatibility();
    test_native_tool_protocols();
    test_native_tool_keep_alive_waiting_callback();
    test_credit_balance_parsing_and_formatting();
}

}  // namespace ainiux::test::provider
