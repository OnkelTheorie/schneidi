# Privacy in schneidi

schneidi has no server of its own, no accounts, no ads and no usage statistics. Your videos, projects and recordings
stay on your computer. This page lists everything schneidi sends over the network at all, and it only does so when you
start it or leave it switched on. Everything that always stays local is listed at the bottom.

The same text is in the app under **Help › Privacy…**.

## AI chat and AI features (only if you set up a provider)

- With a cloud provider, your messages go to that provider, together with what the AI needs for its work: the
  project's content (clips, file names, titles, subtitles), the results of its tools, transcripts and still frames from
  your videos. When you translate subtitles, their text goes there.
- Providers to choose from: Claude (Anthropic, `api.anthropic.com`), OpenAI (`api.openai.com`), OpenRouter
  (`openrouter.ai`), or an address of your own.
- You use your own key and your own contract with the provider; it processes the data under its own terms. schneidi
  itself receives none of it.
- Before data goes to a cloud provider for the first time, schneidi asks (separately for the chat and for subtitles).
  "Test connection" and "Load models" in the settings only send your key and a test word. With a local server (for
  example Ollama on this computer) nothing leaves the computer.
- Your key is kept in the system keychain (otherwise in the settings) and only goes to the provider you chose.
- The chat itself stays in memory and is not saved.

## Updates

At most once a day schneidi asks GitHub (`api.github.com`) for the latest version. Only the version number is sent.
Switch it off under Settings › General › Updates.

## Extensions and models (only if you install them)

Speech recognition, voices, encoders, face detection and cut-outs are downloaded when you ask for them: from GitHub
(`github.com`, `raw.githubusercontent.com`, `media.githubusercontent.com`) and Hugging Face (`huggingface.co`); ONNX
Runtime falls back to NuGet (`api.nuget.org`) when GitHub does not answer. As with any download, these sites see your
IP address.

## When AIs or other devices control schneidi

- Programs like Claude Code control schneidi through the command line or MCP. What goes to their provider is decided by
  that program, not by schneidi.
- `schneidi-cli serve` opens a server that you start yourself. Reachable only on this computer, programs here can use it
  without a key; from other devices only someone with its key (token) gets in. With its `upload` command it downloads
  files from addresses a connected program gives it.

## Stays on your computer (unless you give it to a cloud AI yourself, see above)

- Your videos, pictures and sound recordings – schneidi uploads none of them anywhere
- Projects, timelines, backups and the automatic backup
- Editing, preview, export, color, sound and effects – all computed on your computer
- Proxies, render cache, waveforms and thumbnails
- Speech recognition (Whisper) and transcripts, voices (Piper), face and sound detection, cut-outs – all of it runs
  locally
- The material index, descriptions and tags of your recordings, beat and scene analysis
- Brand kit, templates, shortcuts and all settings
- Rules and notes for AIs and your learned style (stored locally; in the AI chat they go along as instructions)
- Logs and crash reports: only stored locally; you send them yourself if you want to (for example attached to a bug
  report)
- "Report a bug" only opens a prefilled page in your browser; nothing is sent until you submit it there

schneidi is open source: every one of these connections can be checked in the source code (network code:
`src/app/AiClient.cpp`, `src/app/UpdateCheck.cpp`, `src/engine/Extensions.cpp`, `src/cli/Serve.cpp`).
