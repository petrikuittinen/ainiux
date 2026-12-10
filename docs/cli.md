# CLI and scripting

Ainiux reserves `stdout` for intentional model or conversion output. Status, warnings, progress, and errors use `stderr`. This makes the default one-shot mode suitable for pipes and command substitution.

Other agents calling Ainiux from a shell should follow the [CLI skill](skills/ainiux-cli/SKILL.md).

## Major modes

The principal interactive entry points are `-i` / `--repl`, `-c` / `--chat`,
`-e` / `--editor`, `-d` / `--dired`, `-a` / `--agent`, and `-w` / `--webui`.
The WebUI can also be started as `ainiux webserver`; its workspace defaults to
the current directory, the same as `--workspace .`. See the [WebUI guide](web-mode.md).

## One-shot chat and REPL

```sh
ainiux lmstudio -p "What is RAII?"
ainiux openai -m MODEL --prompt-file prompt.txt
ainiux openrouter -m MODEL -i
```

Use `-s` for a system prompt, `-t` for temperature, `--reasoning` for provider-mapped reasoning selection, and `--no-stream` for a complete response. `--purpose general|coding|instruct|creative` applies catalog presets where available. Run `ainiux --help` for all generation controls.

`--save-chat PATH` writes a JSON transcript after a successful response. `--load-chat PATH` loads prior messages before the next prompt. These explicit files are separate from the SQLite thread library used by `-c`.

## Independent agent tasks

Use `ainiux -r "task"`, `ainiux --run "task"`, or `ainiux run -r "task"` from the intended workspace. `--run-file PATH` (or `-` for stdin) supplies a task from a file. Each invocation uses private in-memory conversation storage: it neither loads nor saves interactive agent history or snapshots in `.ainiux-pr/agent.sqlite`. Tool/model rounds and compaction remain available during the task. Normal configuration, instructions, logs, indexes, and file backups still apply. Headless approval requests are denied. Final text goes to stdout; redirect it instead of using `--output` or alternate output formats.

## Output formats

- `--format text` emits response text.
- `--format json` emits one response object.
- `--format ndjson` or `jsonl` emits event records.
- `--output-format md|html|plaintext|pdf|docx|xlsx|pptx` renders assistant Markdown or writes a binary document.
- `--output-format json|jsond|ndjson` selects machine-readable response output.
- Binary `pdf`, `docx`, `xlsx`, and `pptx` output cannot be combined with `--format json|ndjson`.
- `--output PATH` writes intentional output to a file; `stdout` is accepted explicitly.

HTML written to a file is a complete document. HTML on `stdout` is a fragment. Model-generated HTML is not sanitized for hostile browser contexts.

## Local conversion

Without a chat prompt, `--input`, `--fetch-url`, and `--search` perform extraction or conversion:

```sh
ainiux --input article.html --output-format md
ainiux --input notes.md --output-format plaintext
ainiux --input notes.md --output-format pdf --output notes.pdf
ainiux --input page.html --output-format pdf --output page.pdf
ainiux --input report.pdf --output-format md --output report.md
ainiux --input report.docx --output-format md --output report.md
ainiux --input notes.md --output-format docx --output notes.docx
ainiux --input sheet.xlsx --output-format md --output sheet.md
ainiux --input notes.md --output-format xlsx --output notes.xlsx
ainiux --input deck.pptx --output-format md --output deck.md
ainiux --input slides.md --output-format pptx --output slides.pptx
ainiux --fetch-url https://example.com --output-format md
ainiux --fetch-url https://example.com/report.pdf --output-format md
ainiux --fetch-url https://example.com/report.docx --output-format md
ainiux --fetch-url https://example.com/sheet.xlsx --output-format md
ainiux --fetch-url https://example.com/deck.pptx --output-format md
ainiux --input data.csv
ainiux --input payload.json
ainiux --fetch-url https://example.com/data.csv --output-format md
ainiux --fetch-url https://example.com/api.json --output-format md
ainiux --search "portable C++ terminal UI" --output-format json
printf 'plain text' | ainiux --input stdin --output stdout
```

Text, Markdown, HTML, PDF, DOCX, XLSX, PPTX, CSV, and JSON are supported. Local `.csv` and `.json` files are passed through as UTF-8 text. Fetched CSV becomes a GitHub-flavored table and fetched JSON a fenced, pretty-printed block. `--output-format json` is the machine-readable response envelope, not a JSON writer. PDF and OOXML formats use Markdown as the canonical interchange, so compound conversion is normalized rather than lossless. The local C++17 DOCX, XLSX, and PPTX converters use only the already-linked zlib. Binary `docx`, `xlsx`, and `pptx` output, like PDF, cannot be combined with `--format json` or `ndjson`.

For PPTX, a top-level line containing exactly `---` outside fenced code is the only slide delimiter. Every segment is one slide, including blank segments; empty Markdown makes one blank slide. The first heading in a segment becomes the title, later headings remain content, and a final quote block beginning `> **Speaker notes:**` becomes speaker notes. The reader retains presentation dimensions in an ignored `ainiux-pptx` comment; new Markdown defaults to widescreen 16:9. Slide order, titles, paragraphs, common run formatting, hard breaks, nested lists, hyperlinks, GFM tables, supported images, and notes are preserved. Merged table continuations become empty cells. Charts, SmartArt, OLE, audio/video, unsupported shapes, effects, and missing relationships produce bounded warnings and visible placeholders. Content is never moved automatically to another slide.

`--input deck.pptx --output-format md --output deck.md` extracts exact deduplicated image bytes into `deck.media/` and writes content-addressed links. Existing byte-identical hashes are reused; conflicting paths fail. Stdout and prompt-context conversions use `[image omitted: ALT]` placeholders and write no sidecars. Direct PPTX→PPTX keeps collected images in memory; PPTX→PDF/DOCX/XLSX follows the placeholder path, so images are intentionally lost. Markdown→PPTX embeds local PNG, JPEG, GIF, BMP, TIFF, WMF, or EMF paths relative to the source Markdown, or absolute paths for local CLI/editor use. HTTP/data URLs are not fetched. SVG can be extracted byte-for-byte, but writing requires a raster fallback and otherwise uses alt text. Generated PPTX is deterministic and normalized; themes, animation, exact layout, font embedding, chart/SmartArt semantics, macros, encryption, `.ppt`, `.pptm`, `.ppsx`, and `.potx` are unsupported.

Generated XLSX is a new workbook from GitHub-flavored tables; drawings, charts, comments, pivots, macros, encryption, and Excel layout are omitted, and legacy `.xls` is rejected. Generated DOCX is deterministic and normalized but does not retain images, recurring stories, comments, macros, themes, or arbitrary Word layout. This is conversion, not lossless Office editing.

The PDF writer uses PDF 1.4, Core-14 Helvetica/Courier (including BoldOblique), 1 inch print margins, and WinAnsi for Latin. CJK (Han/Kana/Hangul), Hebrew, and Arabic are embedded from a TrueType glyf font: `--font PATH`, then `AINIUX_PDF_FONT`, then a small system allowlist (DroidSansFallback, Noto Naskh Arabic, Noto Sans Hebrew, WenQuanYi, Microsoft YaHei, …). Arabic is shaped to Presentation Forms-B and RTL paragraphs are right-aligned; Hebrew does not join. CFF OpenType CJK collections such as NotoSansCJK `.ttc` are skipped; pass a `.ttf`. Other characters outside those encodings are replaced with `?` and counted on stderr. A `---` thematic break is a hairline rule, not a page break; PDF-to-Markdown joins source pages with a blank line so a round-trip reflows instead of copying original page boundaries. UTF-8 is accepted as-is. UTF-16 (BOM or a strong no-BOM heuristic) is converted automatically. Declared HTML/HTTP charsets and `--encoding NAME` convert Windows-1250/1251/1252, ISO-8859-1/2, KOI8-R/U, and (via `iconv` when installed) CJK names such as `gbk` or `big5`. Unlabeled 8-bit files fail with a hint to pass `--encoding`. `.pdf`, `.docx`, `.xlsx`, `.pptx`, `.csv`, and `.json` endings are accepted case-insensitively.

```sh
ainiux --input report.pdf --output-format md --output report.md
ainiux --input Paper.PDF --output-format plaintext
ainiux --input notes.pdf --output-format html --output notes.html
ainiux --input notes.md --output-format pdf --output notes.pdf
ainiux --input notes.md --output-format pdf --font /usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf --output notes.pdf
ainiux --input report.pdf --output-format pdf --output report-reflow.pdf
ainiux --input report.docx --output-format html --output report.html
ainiux --input report.docx --output-format pdf --output report.pdf
ainiux --input report.pdf --output-format docx --output report.docx
ainiux --input sheet.xlsx --output-format md --output sheet.md
ainiux --input notes.md --output-format xlsx --output notes.xlsx
ainiux --input deck.pptx --output-format md --output deck.md
ainiux --input deck.pptx --output-format pptx --output normalized.pptx
```

The default `--max-input-bytes` limit is 10 MiB (10485760). Larger documents need an explicit higher cap.

```sh
ainiux --input letter.txt --encoding cp1251 --output-format plaintext
ainiux --input export.txt --encoding utf-16 --output-format md
```

## Prompt context and attachments

Combine a prompt with converted input, repeatable attachments, fetches, or search:

```sh
ainiux lmstudio -p "Summarize" --attach notes.md
ainiux lmstudio -p "Summarize this paper" --attach report.pdf
ainiux openai -m MODEL -p "Describe this" --input photo.png
ainiux deepseek -m deepseek-flash -p "Describe this" \
  --input tests/image_files/China_EV_sales_March_2024.png
ainiux lmstudio -p "Compare the sources" --fetch-url https://example.com --search "related topic"
```

Text, Markdown, HTML, PDF, DOCX, XLSX, PPTX, CSV, and JSON attachments are bounded and validated. PDF and OOXML documents are converted to Markdown before they are sent; PPTX images become placeholders and are never extracted into chat state. Local CSV and JSON stay native text. PNG, JPEG, and GIF are supported only when the selected Chat Completions model accepts image content. Raw base64 is not persisted in chat JSON. Use `--image-capability allow` only after verifying an unknown custom model.

Fetching and searching are explicit. Prompt URLs are never fetched automatically. URL fetch applies byte and timeout limits and blocks private, loopback, link-local, multicast, and metadata addresses unless `--allow-private-url-fetch` is set. HTML, PDF, DOCX, XLSX, PPTX, CSV, and JSON MIME types are converted to Markdown. PDF and OOXML served as `application/octet-stream` are recognized from bounded signatures; generic ZIP bodies are accepted only after OPC relationships identify a Word document, workbook, or presentation. Octet-stream CSV/JSON uses the URL path ending (`.csv` / `.json`). The default `--max-fetch-bytes` limit is 10 MiB (10485760); larger documents need an explicit higher cap. Search provider details are in [Configuration](configuration.md#web-search).

## Context management

`--context TOKENS` supplies a model context-window size. `--max-context-bytes` sets a request text budget, and `--context-policy` chooses `error`, `truncate-oldest`, `truncate-middle`, `summarize-oldest`, `summarize-middle`, or `provider-auto`.

Compaction changes only the request sent to the model; saved transcripts remain complete. The CLI reports compaction rather than silently rewriting history. Agent compaction is a separate workflow described in [Agent workflows](agent.md#compaction).

## Providers and endpoints

A provider shortcut or raw URL may be positional:

```sh
ainiux deepseek -m MODEL -p "Hello"
ainiux http://localhost:8000/v1 -m MODEL -p "Hello"
```

Override individual paths with `--base-url`, `--chat-url`, `--models-url`, or `--responses-url`. Official `--provider openai` is the only profile that defaults to Responses. `--api chat`, `openai_chat`, and a user `api = chat` setting stay on Chat Completions. `--api responses` and `--responses` still select Responses explicitly. xAI, DeepSeek, custom URLs, and every other provider stay on Chat Completions. Selecting a chat-only provider such as Gemini uses Chat Completions even if the previous provider used Responses. Catalog `web_search = on` does not switch the API. Endpoint normalization is deterministic and reports surprising rewrites unless `--quiet` is set.

`--search QUERY` with a model request uses hosted provider `web_search` when `models.conf` marks the model `web_search=on` and the current adapter can emit that tool. Chat Completions sessions for GPT-5, Grok 4, and DeepSeek V4 / Vision stay on client search. `--no-builtin-web-search` forces the client Tavily/Firecrawl/Exa/Searxng/DuckDuckGo path. Standalone `--search` without a model request still uses client search.

## Script reliability

Use `--quiet` to suppress ordinary status and `-v` for timing. `--debug` prints configuration diagnostics with credentials redacted. Network, API, configuration, cancellation, and argument failures map to distinct exit codes. Errors include a safe provider response and next step where available.

Avoid `-k`: keys in process arguments may be visible locally. Prefer environment variables, `--key-env NAME`, `--key-file PATH`, or `--key-stdin`.

Native Windows uses the same stdout/stderr and exit-code contract. UCRT64 build,
portable package, PowerShell, profile paths, and supported console details are in
[Native Windows](windows.md).

Related documentation: [documentation index](README.md), [getting started](getting-started.md), [API compatibility](api-compatibility.md), [security](security.md).

## Skill management

`--add-skill FOLDER` copies an entire skill folder containing `SKILL.md` into
`~/.ainiux/skills/`, replacing an existing copy of the same directory name.
`--remove-skill NAME` removes only the user installation. `--list-skills` lists
the effective user/project catalog for the current directory, with locations;
`--format json` returns `{"skills":[...]}` and `--format ndjson` emits one object
per skill. Each object contains `name`, `description`, `source`, and `path`.
These management commands are standalone and need no provider configuration.

Terminal and WebUI agents discover user skills first and workspace `skills/`
second; project directory names override user names. They read instructions and
supporting documents when relevant. In terminal Agent or one-shot `run`, repeat
`--load-skill PATH` to immediately load selected instructions from a directory or
its `SKILL.md`. One-shot `run` uses only explicit selections. See
[Agent skills](agent.md#skills) for the format, limits, and permissions.

## MCP server management

Install and manage Model Context Protocol servers for agent modes (not used by plain chat). Registry: `~/.ainiux/mcp/registry.json`.

```sh
ainiux --list-mcp
ainiux --add-mcp catalog --mcp-url https://awesome-mcp.tools/mcp
ainiux --add-mcp mock --mcp-url http://127.0.0.1:8765/mcp --mcp-allow-private
ainiux --add-mcp time --mcp-transport stdio -- npx -y @modelcontextprotocol/server-time
ainiux --enable-mcp NAME
ainiux --disable-mcp NAME
ainiux --remove-mcp NAME
```

These flags cannot be combined with `--agent` / `--run` / chat / editor. After install, run agent or `-r` so tools load as `mcp__<name>__<tool>`.

Full guide: [MCP servers](mcp.md).

## Image generation

`ainiux image` (or `--image`) generates **one** image from a prompt. The catalog in `images.conf` selects the protocol and model. This is a single-turn CLI mode: there is no TUI/REPL `/image`, no batch `n>1`, and no multi-turn editing.

| `--provider` | Protocol | Default `-m` | Credentials |
| --- | --- | --- | --- |
| `openai` | `openai_images` | `gpt-image-2` | `OPENAI_API_KEY` |
| `replicate` | `replicate_predictions` | `prunaai/z-image-turbo` | `REPLICATE_API_KEY` or `REPLICATE_API_TOKEN` (not `AINIUX_API_KEY`) |
| `fal` / `fal_ai` | `fal_queue` | `fal-ai/flux/schnell` | `FAL_API_KEY` or `FAL_KEY` (not `AINIUX_API_KEY`) |
| `gemini` | `gemini_interactions` | `gemini-3.1-flash-image` | `GEMINI_API_KEY` then `AINIUX_API_KEY` |
| `xai` / `grok` | `xai_imagine` | `grok-imagine-image-2.0` | `XAI_API_KEY` then `GROK_API_KEY` then `AINIUX_API_KEY` |

Google’s native Gemini image models (Nano Banana) use `--provider gemini`. That is the Gemini Interactions API, not classic Imagen `:predict`. The same Nano Banana names also appear as Replicate (`google/nano-banana-3`, `google/nano-banana-2.1`, `google/nano-banana-2`) and fal (`google/nano-banana-3`, `google/nano-banana-2.1`, `fal-ai/nano-banana-2`) catalog records; those still use Replicate or fal credentials.

```sh
# OpenAI Images (default provider/model)
ainiux image -p "a quiet terminal at night" --size 1536x1024 --output night.png
ainiux image -p "gift basket from these items" --attach lotion.png --attach soap.jpg --size 2k --ar 16:9
ainiux image -p "otter" --format webp --output stdout > otter.webp

# Replicate
ainiux image --provider replicate -m prunaai/z-image-turbo -p "a red cube"
ainiux image --provider replicate -m p-image -p "a cute chubby cat sitting on a windowsill"
ainiux image --provider replicate -m google/nano-banana-3 -p "make it night" --attach photo.png --size 1k --ar 1:1

# fal
ainiux image --provider fal -m fal-ai/flux/schnell -p "a cute cat" --ar 1:1
ainiux image --provider fal -m google/nano-banana-3 -p "a ramen shop at night" --size 1k --ar 1:1

# xAI Grok Imagine
ainiux image --provider xai -m grok-imagine-image-2.0 -p "a red cube" --size 1k --ar 1:1 --quality low
ainiux image --provider grok -p "make it night" --attach photo.png --size 1k

# Gemini native image (Nano Banana)
ainiux image --provider gemini -p "a cute chubby cat" --size 1k --ar 1:1
ainiux image --provider gemini -m gemini-nano-banana-3 -p "a ramen shop at night" --size 1k --ar 1:1
ainiux image --provider gemini -m gemini-3.1-flash-lite-image -p "a ramen shop at night"
ainiux image --provider gemini -m gemini-3-pro-image -p "edit this photo" --attach photo.png --size 2k --ar 16:9
```

Bundled `-m` values (short names and owner/name ids both work where matching allows):

- **OpenAI:** `gpt-image-2`
- **Replicate:** `prunaai/z-image-turbo`, `bytedance/seedream-5-lite`, `bytedance/seedream-5-pro`, `wan-video/wan-2.7-image`, `black-forest-labs/flux-2-flex`, `black-forest-labs/flux-2-pro`, `prunaai/p-image`, `google/nano-banana-pro`, `google/nano-banana-2`, `google/nano-banana-2.1`, `google/nano-banana-3`
- **fal:** `fal-ai/flux/schnell`, `fal-ai/flux/dev`, `fal-ai/flux-2-pro`, `fal-ai/z-image/turbo`, `fal-ai/nano-banana-2`, `google/nano-banana-2.1`, `google/nano-banana-3`, `fal-ai/nano-banana-pro`, `openai/gpt-image-2`, `bytedance/seedream/v5/pro/text-to-image`, `xai/grok-imagine-image`, `xai/grok-imagine-image/v2.0/text-to-image`, `fal-ai/ideogram/v3`, `krea/v2/large/text-to-image`, `fal-ai/recraft/v3/text-to-image`
- **Gemini:** `gemini-nano-banana-3`, `gemini-nano-banana-2.1`, `gemini-3.1-flash-image`, `gemini-3.1-flash-lite-image`, `gemini-3-pro-image`, `gemini-2.5-flash-image`
- **xAI Imagine:** `grok-imagine-image-2.0`

- Prompt: `-p` / `--prompt` / `--prompt-file` (required)
- Input images: repeatable `--attach` PNG or JPEG when the matched record sets `edits = on`. OpenAI uses `/v1/images/edits`; Replicate and fal put data URLs in the model’s image array field; Gemini sends Interactions `image` content parts; xAI Imagine posts JSON to `/v1/images/edits` with one `image` or two to five `images[]` data URIs.
Image models and size/quality/format limits come from layered `images.conf` (not `models.conf`). Unknown `-m` values fail before HTTP. Replicate matching uses the final slash component, so `-m z-image-turbo` and `-m prunaai/z-image-turbo` both work. fal matching also accepts the full endpoint id (`fal-ai/flux/schnell`, `bytedance/seedream/v5/pro/text-to-image`). Credentials: Replicate `REPLICATE_API_KEY` or `REPLICATE_API_TOKEN`; fal `FAL_API_KEY` or `FAL_KEY` (not `AINIUX_API_KEY`); Gemini `GEMINI_API_KEY` (then `AINIUX_API_KEY`, same as Gemini chat); xAI Imagine `XAI_API_KEY` or `GROK_API_KEY` (then `AINIUX_API_KEY`). OpenAI uses `OPENAI_API_KEY`.

- `--size`: `WIDTHxHEIGHT`, or `1k` / `2k` / `4k` / `auto` (`0.5k` on Gemini 3.1 Flash Image; `8k` on Nano Banana 3). OpenAI maps `2k`+`16:9` to `2048x1152`. Replicate and Gemini enum models send the catalog token (`2K`, `1K`, `8K`) and keep `--ar` separate. Gemini requires an uppercase `K` on the wire (`1K`, not `1k`).
- `--ar W:H` (and named values such as `match_input_image` when listed)
- `--quality low|medium|high|auto` (default auto; OpenAI Images)
- `--format png|jpeg|webp|auto` (codec; default from the catalog record). Gemini defaults to JPEG; `gemini-3.1-flash-lite-image` accepts JPEG only.
- `--output PATH` writes that file; `stdout` writes raw bytes. If omitted, the first unused `imageN.EXT` in the current directory is used.
- `--force` overwrites an existing `--output` file.

Stdout prints the saved path (or raw bytes for `--output stdout`). Status goes to stderr. GPT Image models may require OpenAI organization verification. Ordinary chat never generates images from a text prompt.

## Video generation

`ainiux video` (or `--video`) generates one MP4. The effective `videos.conf`
selects the protocol, endpoint, accepted references, defaults, and scalar
settings. FAL `minimax/h3-max-turbo/text-to-video` is the bundled default.
Replicate models use `--provider replicate` and `REPLICATE_API_KEY` or
`REPLICATE_API_TOKEN`. Native Grok Imagine uses `--provider xai` (or `grok`)
and `XAI_API_KEY` or `GROK_API_KEY`. Native Gemini Omni Flash and Veo 3.1 use
`--provider gemini` and `GEMINI_API_KEY`.

```sh
ainiux video -p "a paper boat drifting through rain" --duration 5 --resolution 768P
ainiux video -m minimax/h3-max-turbo/image-to-video \
  -p "the chart bars rise smoothly" --attach chart.png \
  --duration 5 --resolution 480P --output chart.mp4
ainiux video -m minimax/h3-max/reference-to-video \
  -p "Image 1 and Video 1 meet in the same scene" \
  --attach subject.png --attach motion.mp4 --audio off
ainiux video --provider replicate -m prunaai/p-video \
  -p "a paper boat in rain" --duration 5
ainiux video --provider replicate -m xai/grok-imagine-video-1.5 \
  -p "slow cinematic push-in" --attach still.png --duration 6 --resolution 720p
ainiux video --provider xai -m grok-imagine-video-1.5 \
  -p "a red cube rotating slowly" --duration 1 --resolution 480p
ainiux video --provider xai -m grok-imagine-video-1.5/image-to-video \
  -p "slow push-in" --attach still.png --duration 1 --resolution 480p
ainiux video --provider gemini -m gemini-omni-1.1-flash \
  -p "a red cube rotating slowly" --resolution 360p --ar 16:9
ainiux video --provider gemini -m veo-3.1-fast-generate-preview \
  -p "a red cube rotating slowly" --duration 4 --resolution 720p
```

The bundled catalog contains these FAL endpoint ids:

- MiniMax H3 Max and H3 Max Turbo text-to-video and image-to-video, plus H3 Max reference-to-video
- Kling Video v3 Pro text-to-video, and Pro/Standard image-to-video
- Seedance 2.5 reference-to-video and image-to-video
- Seedance 2.0 text-to-video and Fast image-to-video
- Veo 3.1 Fast image-to-video and Grok Imagine Video image-to-video

and these Replicate `owner/name` ids (short names also match):

- `prunaai/p-video` (Replicate default)
- `alibaba/wan-3`, `alibaba/happyhorse-1.0`
- `xai/grok-imagine-video-1.5` (requires a start image)
- `kwaivgi/kling-v3-omni-video`
- `bytedance/seedance-2.0`, `bytedance/seedance-2.0-fast`
- `runwayml/gen-4.5`
- `google/veo-3.1-fast`, `google/veo-3.1`

and these native xAI Imagine ids:

- `grok-imagine-video-1.5` (text-to-video, xAI default)
- `grok-imagine-video-1.5/image-to-video`
- `grok-imagine-video-1.5/reference-to-video`

and these native Gemini ids:

- `gemini-omni-1.1-flash` (Gemini default; text or optional images)
- `veo-3.1-generate-preview`, `.../image-to-video`, `.../reference-to-video`
- `veo-3.1-fast-generate-preview` with the same mode suffixes
- `veo-3.1-lite-generate-preview` and `.../image-to-video` (no reference mode)

Native xAI records keep a unique `-m` / WebUI id per mode
(`grok-imagine-video-1.5`, `.../image-to-video`, `.../reference-to-video`) and
send `grok-imagine-video-1.5` on the wire. Veo mode suffixes work the same way
and send `veo-3.1-*-generate-preview` on the wire. FAL and Replicate records
whose ids contain `xai/` or `google/veo` still use FAL or Replicate credentials,
not `XAI_API_KEY` or `GEMINI_API_KEY`.

Common options are `--resolution`, `--duration`, `--ar`, `--seed`,
`--negative-prompt`, and `--audio on|off`. Repeatable
`--video-setting NAME=VALUE` reaches any scalar descriptor exposed by the
selected catalog record. Values are validated locally against that record;
unknown settings and unsupported enum values fail before a provider request.
Nested Kling `multi_prompt` and `elements` objects are not part of this first
scalar setting surface.

Use repeatable `--attach` for the selected model's ordered image, video, or
audio files. Text-to-video records reject attachments; image-to-video records
map the first two images to start/end frames where supported; mixed records
accept optional media up to the catalog maxima; reference models preserve each
modality's order. Images are limited to 30 MiB, audio to 15 MiB, videos to
200 MiB, with catalog count limits. FAL uploads files to short-lived CDN
objects; Replicate uploads them through the Files API. Both paths then poll a
cancellable prediction/queue until the MP4 is downloaded.

`--output PATH` writes the MP4 atomically and refuses an existing path unless
`--force` is present. If omitted, Ainiux selects the first unused `videoN.mp4`.
`--output stdout` emits raw MP4 bytes; progress and errors remain on stderr.
Generation and downloads are cancellable. The generated download is capped at
1 GiB and must have an MP4 `ftyp` signature. FAL credentials are `FAL_API_KEY`
or `FAL_KEY`. Replicate credentials are `REPLICATE_API_KEY` or
`REPLICATE_API_TOKEN`. Native xAI Imagine credentials are `XAI_API_KEY` or
`GROK_API_KEY`. Native Gemini Omni/Veo credentials are `GEMINI_API_KEY`.
Do not put a key on the command line.
