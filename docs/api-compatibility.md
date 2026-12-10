# API Compatibility

Current provider selection, credentials, and CLI examples are in the [README](../README.md#provider-profiles-and-credentials) and [CLI guide](cli.md). This document records protocol details and quirks.

## OpenAI-Compatible Chat Completions

Implemented for built-in OpenAI-compatible profiles:

- `GET /models` under the selected base URL, usually `GET /v1/models`
- `POST /chat/completions` under the selected base URL, usually `POST /v1/chat/completions`
- non-streaming responses with `choices[0].message.content`
- streaming responses with SSE `data:` events and `choices[0].delta.content`
- local PNG/JPEG/GIF input using user content arrays with `text` and `image_url` data-URL parts

If the user does not provide `-m/--model`, `ainiux` calls the models endpoint before chat starts and uses the first returned model id. If the response has no model ids, the chat request omits the model field and user-facing startup status reports `Model: unknown`.

Image request formatting supports multiple input images. In `auto` mode, the client combines registry-level provider capability with a matched `models.conf` `images` flag when present, then recognized vision-model names. Catalog `images = off` keeps a family text-to-text (DeepSeek V4 Pro and legacy `deepseek-v4-flash`, GLM-5.3, Amazon Ergo-1.0); `images = on` marks text-image-to-text (official DeepSeek `deepseek-flash` / `deepseek-v4.1-flash*`, `deepseek-v4-flash-vision-exp`, GLM-5.3-Flash, Qwen3.8-Flash-Next, Qwen4-Max, Qwen4-35B-A3B, Inkling 2 Mini/Small, Muse Ember 1.1, MiniMax M4, Claude Opus/Sonnet/Haiku 5.5, Mistral Large 4). Unknown compatible models require `--image-capability allow`, while `deny` disables image input. This is conservative client-side detection rather than a live provider capability protocol; endpoints can still reject formats their active model cannot decode.

## Image generation API

`ainiux image` selects a compiled protocol from `images.conf`. `openai_images` posts JSON to `{base}/images/generations` or `{base}/images/edits` (when `--attach` PNG/JPEG files are present). The OpenAI default model is `gpt-image-2`. GPT Image models always return `data[0].b64_json`; this slice does not download OpenAI `url` results or stream partial images. OpenAI may require organization verification.

`replicate_predictions` posts `{ "input": { ... } }` to `{base}/models/{owner}/{name}/predictions` with `Prefer: wait=60`, polls `urls.get` if needed, cancels on interrupt, and downloads the first output file URL (Authorization required). Image `--attach` files are `data:` URLs in the catalog `images_field`. Video attachments are uploaded first through `{base}/files` (multipart `content`) and the returned HTTPS file URL is placed in the catalog start/end or reference fields. Safety inputs are the most permissive field each model documents (`disable_safety_checker`, `enable_safety_checker: false`, `disable_safety_filter: true`, `safety_tolerance: 5`, or `safety_filter_level: block_only_high`). Replicate credentials are `REPLICATE_API_KEY` then `REPLICATE_API_TOKEN`; `AINIUX_API_KEY` is not used. Video records live in `videos.conf` with `protocol = replicate_predictions`.

`fal_queue` posts the catalog input object to `{base}/{endpoint_id}` (`https://queue.fal.run/fal-ai/flux/schnell`) with `Authorization: Key …`, polls `status_url` until `COMPLETED`, cancels with `PUT cancel_url`, then downloads `images[0].url`. fal credentials are `FAL_API_KEY` then `FAL_KEY`. Safety uses `enable_safety_checker: false` or the highest documented `safety_tolerance`. WIDTHxHEIGHT becomes fal’s `{width,height}` object when `size_field` is `image_size`. This path is independent of Chat Completions vs Responses (`--api`). Other OpenAI Images, Replicate, or fal models can be added as `[image]` records without new C++.

`xai_imagine` reuses `--provider xai` (`https://api.x.ai/v1`). Image generation posts JSON to `{base}/images/generations` with `response_format: b64_json`, `resolution` (`1k`/`2k`), `aspect_ratio`, and `quality`. Edits post to `{base}/images/edits`: one `--attach` becomes `image.url` as a data URI; two to five become `images[]`. Video generation posts `{model, prompt, duration, aspect_ratio, resolution}` to `{base}/videos/generations`, then polls `{base}/videos/{request_id}` until `done`, `failed`, or `expired`. Image-to-video adds `image.url`; reference-to-video adds `reference_images`. Credentials are `XAI_API_KEY` then `GROK_API_KEY` then `AINIUX_API_KEY`.

Gemini video generation reuses `--provider gemini`. `gemini_interactions` video records (`gemini-omni-1.1-flash`) post `{model, input, response_format:{type:video,delivery:uri}, store:true}` to `{native_base}/interactions` and parse `steps` for a video `uri` or `data`. URI delivery requires `store: true`. `gemini_veo` posts `{instances, parameters}` to `{native_base}/models/{model}:predictLongRunning`, polls the returned operation until `done`, and downloads `generateVideoResponse.generatedSamples[0].video.uri` with `x-goog-api-key`. Image-to-video uses `image` plus optional `lastFrame`; reference-to-video uses `referenceImages` with `referenceType: asset`. Mode suffixes in `-m` are stripped before the wire model. Credentials are `GEMINI_API_KEY` then `AINIUX_API_KEY`.

`gemini_interactions` image generation posts `{model, input, response_format, store:false}` to `{native_base}/interactions` with `x-goog-api-key` (not Bearer). The existing `--provider gemini` chat base `https://generativelanguage.googleapis.com/v1beta/openai` is rewritten by stripping `/openai`. `--size` tokens are sent as uppercase `K` (`1K`, `0.5K`) in `response_format.image_size`; `--ar` is `aspect_ratio`; `--format` becomes `response_format.mime_type`. Consumer Gemini image models default to `image/jpeg`; `gemini-3.1-flash-lite-image` accepts only JPEG (`image/png` returns HTTP 400). `--attach` PNG/JPEG files become extra `input` `{type:image, mime_type, data}` parts. REST responses are parsed from `steps` (`model_output` image blocks; thought images ignored); SDK-only `output_image.data` is a fallback. Credentials are the Gemini chat keys `GEMINI_API_KEY` then `AINIUX_API_KEY`. `safety_settings` is omitted: the consumer Gemini API rejects it (`The parameter 'safety_settings' is not available on the Gemini API`). Classic Imagen `:predict` is not implemented. Bundled Gemini models are `gemini-3.1-flash-image` (default), `gemini-nano-banana-3`, `gemini-nano-banana-2.1`, `gemini-3.1-flash-lite-image`, `gemini-3-pro-image`, and `gemini-2.5-flash-image`. `--size 8k` on Nano Banana 3 is sent as `image_size: "8K"`; PNG is `mime_type: "image/png"`.

CLI examples and the bundled OpenAI / Replicate / fal / Gemini / xAI Imagine `-m` lists are in [CLI and scripting](cli.md#image-generation).

## Responses API

Official `--provider openai` now defaults to Responses (`POST https://api.openai.com/v1/responses`). Keep Chat Completions with `--api chat`, `openai_chat`, or a user `api = chat` setting. `--api responses`, `--responses`, and `openai_responses` still select Responses explicitly. Custom base URLs and `custom_openai_chat` stay on Chat Completions unless the user asks for Responses. Switching to a chat-only profile such as Gemini, Anthropic, or OpenRouter uses Chat Completions even if the previous provider or project session left `api=responses`. An explicit `--api responses` on a chat-only profile still returns `AINIUX_ERR_UNSUPPORTED_FEATURE` unless the user supplies `--responses-url URL`. xAI, DeepSeek, and OpenGateway advertise a built-in `/responses` path but default to Chat Completions; catalog `web_search = on` does not auto-select Responses. Official OpenAI is the only profile that defaults to Responses. Streamed DeepSeek Chat Completions and Responses requests have been observed to stall on SSE `: keep-alive` comments with no output. Interactive agent shows a display-only `Waiting for provider:` heartbeat on the first comment-only event of a round; later keep-alives do not write SQLite, JSONL, or extra control-API events. Esc cancels the open stream. `--api responses` still selects Responses explicitly on profiles that advertise it.

A line break or `\`-newline wrap inside `OPENAI_API_KEY` is not a Responses schema failure. libcurl/nghttp2 refuses that `Authorization` header on HTTP/2 (`CURLE_BAD_FUNCTION_ARGUMENT` / `Failed sending HTTP POST request`) while HTTP/1.1 may still send it and then get `401 Incorrect API key`. Ainiux unwraps those keys before building the request.

Current Responses support maps `output_text` and streaming `response.output_text.delta` into the same internal assistant message/delta model used by Chat Completions. Reasoning summary deltas are rendered as `<think>...</think>` blocks when providers emit them. User image input uses Responses `input_image` data URLs. Hosted `web_search` tools are catalog-selected (see below). Native and MCP function tools are sent with `strict: false` because their schemas have optional properties; OpenAI strict mode requires every property in `required`. Files, `previous_response_id` / server-side conversations, `file_search`, `code_interpreter`, and live capability probing are not implemented yet.

Interactive Agent credit display currently supports OpenRouter `GET https://openrouter.ai/api/v1/credits` (`data.total_credits - data.total_usage`, displayed as USD), OpenAI `GET https://api.openai.com/v1/dashboard/billing/credit_grants` (`total_available`, displayed as USD), OpenGateway `GET https://apis.opengateway.ai/v1/credits` (`available_balance`, displayed as USD), and DeepSeek `GET https://api.deepseek.com/user/balance` (`balance_infos[].total_balance` plus its returned currency). OpenAI's dashboard endpoint can reject project-scoped keys even when those keys can make model requests. These authenticated lookups use the selected provider key, are bounded and cancellable, never persist the response or credential, and do not change inference endpoint compatibility.

## Unified Reasoning Control

`--reasoning auto|off|VALUE|TOKENS` is the public CLI control. Chat and editor expose `/reasoning`, `/reasoning VALUE`, and `/setting reasoning=VALUE`. Auto omits the override. `off` resolves to a matched model's catalog disable choice and otherwise uses the provider protocol's disabled wire shape. A non-negative integer is retained exactly, and other bounded ASCII tokens are retained verbatim; no approximate effort-label/token-budget conversion occurs.

The layered `models.conf` catalog selects one registered protocol after matching the API and a case-insensitive model-family regular expression against only the final slash-separated component of the model ID. Transport or vendor prefixes are ignored. Bundled family records are provider-neutral, although user records may opt into provider scoping for a transport-specific override. The catalog also supplies model-aware selector choices from one pipe-separated `value` list, the documented default, and an optional `context_window` fallback for endpoints whose `/models` entries omit that metadata. Explicit context overrides take precedence, followed by usable endpoint metadata, then the catalog fallback. Direct reasoning values remain accepted when absent from the selector so a newer provider value can work without waiting for a catalog update, but the one-shot CLI warns and interactive chat/editor commands require confirmation before applying one. The endpoint remains authoritative and may reject an unsupported reasoning value.

```text
catalog protocol            outgoing request fields
openai_effort, chat         reasoning_effort: VALUE
openai_effort, responses    reasoning: { effort: VALUE }
openrouter                  reasoning: { effort: VALUE } or { max_tokens: TOKENS }
opengateway                 openai_effort on the wire (chat reasoning_effort; Responses reasoning.effort)
gemini_effort               reasoning_effort: VALUE
gemini_thinking_level       generation_config: { thinking_level: VALUE }
gemma_thinking_level        chat_template_kwargs: { enable_thinking: BOOLEAN }
anthropic_budget            thinking: { type: enabled, budget_tokens: TOKENS|VALUE }
anthropic_effort, VALUE     output_config: { effort: VALUE }
anthropic_effort, TOKENS    output_config: { task_budget: { type: tokens, total: TOKENS } }
thinking_toggle             thinking: { type: enabled|disabled|VALUE }
qwen_chat                   chat_template_kwargs: { enable_thinking: BOOLEAN }
qwen_chat_effort            chat_template_kwargs enable_thinking plus reasoning_effort; top-level reasoning_effort when thinking is on
qwen_responses              reasoning: { effort: VALUE }
deepseek, zai               thinking.type plus unmodified reasoning_effort
kimi_effort                 reasoning_effort: VALUE
xai_effort                  reasoning: { effort: VALUE }
minimax_responses           reasoning: { effort: VALUE }
nemotron_template           chat_template_kwargs enable_thinking/reasoning_budget
hy3_template                extra_body.chat_template_kwargs.reasoning_effort
generic_thinking            enable_thinking plus exact thinking_budget
```

Disable spellings such as `none`, `off`, and numeric `0` are recognized where a protocol has an enable/disable shape. Other names—including `minimal`—are not globally rewritten because their meaning is model-specific. Auto is always omitted rather than converted to a guessed default. OpenRouter and OpenGateway keep their gateway wire format even when the matched catalog record names a native protocol such as `deepseek` or `zai`; the catalog still supplies reasoning values, image flags, and context fallbacks.

Catalog entries currently cover GPT-6 Astra/Sol/Luna, model-specific GPT-5 generations, Gemini/Gemma, Claude token budgets, Claude Opus 5/5.5, Sonnet 5.5, and Haiku 5.5 effort and task-budget request fields, Grok, Mistral Large 4 (multimodal; `none|high`, default `none`; 1M context), DeepSeek V4 text on third-party routes (`deepseek-v4-pro` and dated `deepseek-v4-flash`), official DeepSeek API `deepseek-flash`, `deepseek-v4-pro`, and legacy `deepseek-v4-flash` (served as V4.1 Flash, text-image-to-text), `deepseek-v4-flash-vision-exp`, `deepseek-v4.1-flash-expires-on-0910`, and OpenGateway `deepseek-v4.1-flash-eco` / `deepseek-v4.1-flash-ultrafast`, Kimi, GLM-5/5.2 (thinking still disableable, including `glm-5.2-ultrafast`), GLM-5.3, GLM-5.3-Flash, and GLM-5.3-FlashX (always-on thinking with `reasoning_effort` `low|high|max`, default `max`; Flash, FlashX, and OpenGateway `glm-5.3-flash-ultrafast` are text-image-to-text; `glm-5.3-ultrafast` stays text-only), Qwen 3.5/3.6 Chat/Responses, Qwen 3.8 Chat effort, Qwen3.8-Flash-Next (multimodal; `none|low|medium|xhigh`, default `xhigh`; 256K context fallback; thinking vs instruct sampling presets), Qwen4-Max and Qwen4-35B-A3B (multimodal; `none|low|high|xhigh`, default `high`; 1M context), Inkling 2 Mini and Inkling 2 Small (multimodal; `none|minimal|low|medium|high|xhigh|max`, default `high`; 1M context), Amazon Ergo-1.0 (text-to-text; always-on `low|medium|high|xhigh|max`, default `medium`; 1M context), Muse Ember 1.1 (multimodal; always-on `minimal|low|medium|high|xhigh|max`, default `max`; 1M context), MiniMax M3 Chat/Responses, MiniMax M4 (multimodal; always-on `low|medium|high|xhigh|max`, default `max`; 1M context), MiMo V2.5 and V2.6 Chat/Responses (text-image-to-text; V2.6-Distill-Qwen-9B uses the Qwen thinking toggle), Stepfun Step 3.7 Flash and Step 5 Preview (Step 5 is text-image-to-text), Nemotron, Hy3, Hy4 preview, Llama 3.x presets, and both 20B/120B gpt-oss variants. Model matching checks only the final component, so arbitrarily nested prefixes such as `gateway/vendor/GEMINI-...` work without becoming part of the family expression. Anthropic [task budgets](https://platform.claude.com/docs/en/build-with-claude/task-budgets) are beta and require the documented beta header. Native Anthropic Messages is still not implemented; `anthropic_effort` only supplies request-side fields to endpoints that accept that pass-through, and cannot add native response semantics by itself.

## Hosted web_search

`models.conf` may mark a family `web_search = on` and optionally `web_search_name`. When the matched model has that flag and `web_search.builtin` is on (the default), Ainiux attaches the **provider-hosted** search tool and does not run Tavily/Firecrawl/Exa/Searxng/DuckDuckGo. `--no-builtin-web-search` or user `web_search.builtin = off` restores the client path. `--web-search-provider` does not disable hosted search. OpenGateway keeps the client search path because its Chat Completions adapter accepts function tools only.

```text
family              name            wire                                         API
GPT-5               web_search      { "type": "web_search" }                     Responses (OpenAI default)
Claude              web_search      { "type": "web_search" }                     Chat (OpenAI-compat; native Messages is not this slice)
Grok 4              web_search      { "type": "web_search" }                     Responses
Kimi K2/K3          $web_search     { "type": "builtin_function", "function": { "name": "$web_search" } }  Chat; client echoes arguments
GLM-5 / 5.3 / Flash web_search      { "type": "web_search", "web_search": { "enable": true } }  Chat
```

Gemini official grounding is native `google_search` on generateContent/Interactions. The official OpenAI-compat Chat adapter rejects `{ "type": "google_search" }` with HTTP 400, so Ainiux does not attach that hosted tool and keeps the client `web_search` path. GPT-5 and Grok 4 host search only on Responses; a live Chat Completions session keeps the client `web_search` function instead of sending a hosted type that the adapter rejects. DeepSeek's native web search is exposed on its Anthropic-compatible API; its OpenAI Chat schema has no hosted search type, and its Responses API ignores built-in tools. Because native Anthropic Messages is not implemented, Ainiux keeps client search for DeepSeek on both current adapters rather than sending an invalid or ignored tool. Gemini streamed `tool_calls` often omit the OpenAI `index` field and may include `extra_content.google.thought_signature`; Ainiux assigns a stable index and echoes those extras on the next turn. Anthropic hosted search on native Messages (`web_search_20250305`) is not implemented; client search remains the reliable Claude path. Hosted `web_search_call` output items are replayed and not executed locally. Citations from `url_citation` annotations are collected for display.

Temperature metadata is advisory for explicit overrides. Purpose presets omit temperature when the matched model/reasoning combination marks it unsupported. Explicit CLI, configuration, chat, or editor temperature values remain serialized and produce a warning because the provider may reject them. In particular, the bundled catalog distinguishes older GPT-5 models that reject temperature from GPT-5.4/GPT-5.2 models that permit it only with `reasoning=none`; see [OpenAI's current GPT-5 parameter compatibility](https://developers.openai.com/api/docs/guides/latest-model?model=gpt-5.4).

Native agent tool rounds also expose provider-supplied readable reasoning to the interactive agent UI. Chat Completions accepts streamed or non-streamed `reasoning_content`, textual `reasoning` and `reasoning_details`, and `<think>...</think>` traces. Responses accepts readable reasoning summaries/text and their delta events. Encrypted reasoning details and opaque Responses reasoning state are preserved only where protocol continuation requires them and are never rendered as previews. This display path does not synthesize reasoning when the provider supplies none and does not change one-shot agent output.

## Built-In Profiles

```text
provider       aliases                 base URL                                               chat  responses  key default              local
none           offline                 none                                                   no    no         none                   n/a
openrouter                             https://openrouter.ai/api/v1                          yes   no         OPENROUTER_API_KEY     no
openai         openai_chat,            https://api.openai.com/v1                              yes   yes        OPENAI_API_KEY          no
               openai_responses*
opengateway    open-gateway            https://apis.opengateway.ai/v1                        yes   yes        OPENGATEWAY_API_KEY    no
deepseek                               https://api.deepseek.com                              yes   yes        DEEPSEEK_API_KEY       no
gemini                                 https://generativelanguage.googleapis.com/v1beta/openai yes  no         GEMINI_API_KEY         no
anthropic                              https://api.anthropic.com/v1                          yes   no         ANTHROPIC_API_KEY      no
xai            grok                    https://api.x.ai/v1                                   yes   yes        XAI_API_KEY            no
moonshot       kimi                    https://api.moonshot.ai/v1                            yes   no         MOONSHOT_API_KEY       no
llamacpp       llama_cpp, llama.cpp    http://localhost:8080/v1                              yes   no         none                   yes
lm_studio      lmstudio, lm-studio     http://localhost:1234/v1                              yes   no         optional               yes
ollama                                 http://localhost:11434/v1                             yes   no         none                   yes
vllm                                   http://localhost:8000/v1                              yes   no         token-abc123           yes
sglang         sg_lang, sg-lang        http://localhost:30000/v1                             yes   no         none                   yes
groq                                   https://api.groq.com/openai/v1                        yes   no         GROQ_API_KEY           no
mistral                                https://api.mistral.ai/v1                             yes   no         MISTRAL_API_KEY        no
together                               https://api.together.ai/v1                            yes   no         TOGETHER_API_KEY       no
perplexity                             https://api.perplexity.ai                             yes   no         PERPLEXITY_API_KEY     no
cerebras                               https://api.cerebras.ai/v1                            yes   no         CEREBRAS_API_KEY       no
fireworks                              https://api.fireworks.ai/inference/v1                 yes   no         FIREWORKS_API_KEY      no
deepinfra                              https://api.deepinfra.com/v1/openai                   yes   no         DEEPINFRA_API_KEY      no
nvidia_nim                             https://integrate.api.nvidia.com/v1                   yes   no         NVIDIA_NIM_API_KEY     no
zai            z.ai, z_ai              https://api.z.ai/api/paas/v4                         yes   no         ZAI_API_KEY            no
qwen           dashscope_intl          https://dashscope-intl.aliyuncs.com/compatible-mode/v1 yes no         DASHSCOPE_API_KEY      no
dashscope                              https://dashscope.aliyuncs.com/compatible-mode/v1    yes   no         DASHSCOPE_API_KEY      no
custom_openai_chat custom              user supplied                                         yes   yes**      AINIUX_API_KEY optional yes/no
```

The `none` profile is an explicit model-offline mode. It accepts no model endpoint, performs no model discovery or chat HTTP requests, and returns `AINIUX_ERR_UNSUPPORTED_FEATURE` for those operations. Standalone editor, local HTML/Markdown/plaintext conversion, URL extraction, and non-model REPL/TUI commands remain available without configuring an endpoint. Explicit URL fetching still performs the requested non-model HTTP operation.

Official `openai` now defaults to Responses. `openai_chat` and `--api chat` select Chat Completions. `openai_responses` still selects the OpenAI profile and Responses.

`custom_openai_chat` can use `/responses` from the supplied base URL when `--api responses` is selected, or any explicit endpoint passed with `--responses-url`.

Anthropic's OpenAI compatibility layer is mainly for testing/comparison. Perplexity's canonical Sonar endpoint is `/v1/sonar`; `/chat/completions` is the OpenAI SDK-compatible alias.

OpenGateway is a multi-model OpenAI-compatible gateway. Model IDs use the `creator/model` pattern (`deepseek/deepseek-v4.1-flash-eco`, `z-ai/glm-5.3-flash`). Chat Completions is the default; `--api responses` selects `/v1/responses` for models that list that endpoint. Native Anthropic Messages (`/v1/messages`), embeddings, decisions, and image generation are not implemented on this profile. Hosted provider `web_search` stays off; client search remains available.

Z.AI uses its general OpenAI-compatible endpoint. Its published API specification does not expose a model-list route, so pass `--model MODEL`; `--list-models` returns an unsupported-feature error without making an HTTP request. Qwen uses Alibaba Cloud Model Studio's Singapore endpoint by default, while `dashscope` retains the China (Beijing) endpoint. Override `--base-url` for another Model Studio region.

## LM Studio

Provider aliases:

- `lm_studio`
- `lmstudio`
- `lm-studio`

Default base URL: `http://localhost:1234/v1`.

LM Studio keys are optional. If `LMSTUDIO_API_KEY`, `LM_STUDIO_API_KEY`, `AINIUX_API_KEY`, or an explicit key option is configured, `ainiux` sends a Bearer token.

If LM Studio or another local server is bound to a LAN-visible address, protect it with appropriate local network controls.
