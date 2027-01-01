# Minima

A small, fast browser for Windows that blocks ads, remembers what you read, and answers
questions with an AI that runs on your own PC. It is written in C++ directly on WebView2, the
Chromium engine built into Windows, so the whole browser is one 1.9 MB file.

**[Website](https://g-halcyon.github.io/minima/)** · **[Download for Windows](https://github.com/g-halcyon/minima/releases/latest/download/minima.exe)** · [All releases](https://github.com/g-halcyon/minima/releases)

![Minima with the Wikipedia article on tides open and the Ask this page panel explaining spring and neap tides](docs/img/window.webp)

The download isn't code-signed yet, so Windows may warn you the first time (More info → Run
anyway). You can also [build it yourself](#build).

## Features

### Reading and remembering

- **Memory** (off until you turn it on) keeps the *text* of pages you read in a local SQLite
  index. Search it from the address bar, the palette or History (Ctrl+H).
- **Ask the pages you've read**: a question gets a short answer with numbered links to the
  pages it came from. If nothing you've read covers it, Minima says so instead of guessing.
- Sign-in, payment and account pages, pages with password fields, and mail or chat sites are
  never kept. You can forget a page, a site, or everything.
- **Reader view** (F9): size, serif or sans, light/sepia/dark, and read aloud with the
  device's own voices.

### On-device AI

- **Ask this page**: a side panel that summarizes the current page or answers questions on it.
- **Command palette** (Ctrl+K): commands, open tabs, Memory and one-line questions in one box.
- Runs Gemma 3 1B in a local `llama-server`, downloaded (about 800 MB) only if you turn AI on.
  It is a small model and it makes mistakes; check anything that matters.
- Starts on first use and unloads after 10 idle minutes to give back about 1 GB of memory. On
  PCs with a Vulkan driver the GPU reads the page and the CPU writes the answer, which starts
  page summaries 2.5-3x sooner (measured on an Iris Xe laptop).
- The local server needs a per-launch key that only Minima's own pages get, so websites can't
  use your model. One switch in Settings turns every AI feature off.

### Privacy

- **Ad and tracker blocking** with the full EasyList and EasyPrivacy lists (about 144,000
  rules, refreshed every four days). Hides leftover ad boxes, blocks pop-ups you didn't ask
  for, and counts blocked requests on the shield. Click the shield to pause it for a site.
- **Private tabs** (Ctrl+Shift+N) sit beside normal ones with their own cookies and leave no
  history, Memory, session or password entries behind.
- No account and no usage tracking. Minima itself connects only to your search engine,
  easylist.to, and, when you ask for them, GitHub and Hugging Face downloads. WebView2 makes
  some connections of its own, such as SmartScreen checks.

### Every day

- **Tabs**: pin, mute, drag, duplicate, reopen (Ctrl+Shift+T); session restore; tabs unused for
  10 minutes go to sleep.
- **Zoom** remembered per site; find in page (Ctrl+F); print or save as PDF (Ctrl+P);
  downloads (Ctrl+J).
- **Import** bookmarks and history from Edge, Chrome, Brave, Vivaldi and Firefox; saved
  passwords, encrypted by Windows.
- **Extensions**: one-click uBlock Origin Lite, Stylus and Violentmonkey from their official
  releases, or load any unpacked Chrome extension.
- Can be your default browser; follows the Windows light or dark theme; checks for a new
  version when you ask it to.

## Build

Requires: Windows 10/11 with the WebView2 Runtime (preinstalled on Win 11) and
Visual Studio 2022 Build Tools (C++ workload).

```bat
build.bat        # produces build\minima.exe
build\minima.exe                     # run
build\minima.exe https://example.com # open a URL at startup
```

To install it like a real browser (per-user, no admin):

```powershell
powershell -ExecutionPolicy Bypass -File scripts\install.ps1
```

This copies the exe to `%LOCALAPPDATA%\Programs\Minima`, adds a Start-menu shortcut and
uninstall entry, and registers Minima in Windows **Default apps** so you can choose it for
http/https links. (`installer\minima.iss` builds a distributable setup.exe with Inno Setup.)

The WebView2 SDK lives in `vendor/webview2-pkg` (from NuGet, checked in for
reproducible builds).
SQLite 3.54.1 (amalgamation, public domain) is vendored in `vendor/sqlite` for Memory and
browser import; `build.bat` compiles it once to `build\sqlite3.obj`.

## Architecture

`src/main.cpp` (the whole Windows browser; being split into a portable `core/` +
`platform/windows/` per PORTING.md):

- One top-level Win32 window
- A **chrome** WebView2 controller (88 px strip): tabs + address bar as embedded
  HTML/JS, talking to C++ over `postMessage`; C++ pushes tab state back as JSON
- One WebView2 controller **per tab** below the strip; only the active one is visible
- Native events drive everything: `DocumentTitleChanged`, `SourceChanged`,
  `NavigationStarting/Completed` (loading + back/forward state),
  `NewWindowRequested` (popups→tabs), `AcceleratorKeyPressed` (global shortcuts)
- Per-monitor DPI aware; profile data in `%LOCALAPPDATA%\Minima`

## Cross-platform

Minima runs from **one portable C++ core** (models, storage, the entire HTML/JS UI,
adblock, catalogs — `src/core/`, proven platform-free by `src/core/selftest.cpp`) behind
small per-OS shells — no Rust/Tauri, no second copy of Chromium:

| Platform | Shell | Status |
|---|---|---|
| Windows | `src/main.cpp` (Win32 + WebView2) | **Full-featured, shipping** |
| **Android** | `android/` (Kotlin + WebView + **the C++ core and llama.cpp over NDK/JNI**) | **Builds & runs** — Minima-styled UI (light/dark), tabs, private search, adblock, find-in-page, downloads, bookmarks/history, session restore, **on-device AI with the inline answer under the search bar** |
| Linux | `src/platform/linux/shell.cpp` (GTK3 + WebKitGTK) | Code-complete (core browsing, same chrome UI via a `chrome.webview` shim); not yet compiled on Linux |
| macOS | `src/platform/macos/shell.mm` (Cocoa + WKWebView) | Code-complete (core browsing); not yet compiled on macOS |

See **[PORTING.md](PORTING.md)** for the architecture; `cmake -B build -S .` selects the
right desktop shell, `cd android && gradle assembleDebug` builds the APK.

> Note: the curated extension catalog is Windows-only — it needs the Chromium engine's
> extensions API, which the macOS/Linux system webviews (WebKit) don't expose. Ad/tracker
> blocking and everything else are portable.

## Roadmap

1. Compile + polish the Linux/macOS shells on real machines (they are code-complete)
2. Android: bring over Memory, reader view and the full filter lists
3. AI sidecar on Linux/macOS
4. A signed Windows download that updates itself

The previous Tauri/Rust prototype is archived at `D:\minima-tauri-backup.zip`
(reference for the search scraping + Ollama/llama.cpp integration logic).

## License & Commercial Use

Minima is source-available software licensed under the **[PolyForm Noncommercial License 1.0](LICENSE)**.

- **Non-Commercial Use**: Free for personal, non-commercial, educational, hobby, and research purposes.
- **Commercial Use**: Any commercial use, embedding in paid products, enterprise deployment, or monetization requires a separate **Commercial License** from **[g-halcyon](https://github.com/g-halcyon)**.

See **[LICENSE-COMMERCIAL.md](LICENSE-COMMERCIAL.md)** for details on commercial licensing options and inquiries. Third-party libraries located under `vendor/` (such as `llama.cpp`) retain their respective original licenses (`llama.cpp`: MIT; SQLite: public domain).

