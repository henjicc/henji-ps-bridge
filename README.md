# henji-ps-bridge

Standalone native bridge plugin for Adobe Photoshop (Photoshop 2021 / 22.0 and newer), licensed under [MPL-2.0](./LICENSE).

It exposes a local Unix domain socket that lets an external desktop companion evaluate ExtendScript on Photoshop's main thread, read merged composite pixels / selection masks / ICC profiles directly from Photoshop memory, and receive Photoshop Action events (`crop` descriptors, `henjiOpen`, `henjiReplaced`).

> **License boundary**: This repository is standalone MPL-2.0 and contains zero GPL/LGPL code and zero Adobe Photoshop SDK files. Adobe Photoshop SDK headers and tools must be supplied locally via `PS_SDK_DIR`.

## Protocol (v1, Bridge v0.5.3)

- **Socket path**:
  - Windows: `%LOCALAPPDATA%\HenjiAI\ps-bridge\<pid>.sock`
  - macOS: `~/Library/Caches/HenjiAI/ps-bridge/<pid>.sock`
- **Menu launcher path file**: `<cache-root>/HenjiAI/companion-path.txt`
- **Frame format**: `[uint32_le len][uint8 type][uint32_le id][payload]` (`len = 5 + payload.size()`)
  - `1` (`Eval`): client -> bridge UTF-8 ExtendScript
  - `2` (`Result`): bridge -> client UTF-8 script return value
  - `3` (`Error`): bridge -> client UTF-8 error message
  - `4` (`Busy`): bridge -> client Photoshop modal/script busy (caller retries)
  - `5` (`Event`): bridge -> client Photoshop event name or JSON envelope (`{"event":"crop","descriptor":{...}}`), plus `henjiOpen` (menu click) and `henjiReplaced` (displaced by another client)
  - `6` (`Hello`): bridge -> client JSON `{"protocol":1,"version":"0.5.0","pid":<pid>}`
  - `7` (`Pixels`): bridge -> client raw memory capture binary payload (precedes `Result`):
    - **Mode `0` (default merged capture)**: 24-byte header (`int32[4] bounds`, `uint16 depth`, `uint8 planes`, `uint8 hasMask`, `uint32 iccSize`) + planar channels + optional 8-bit selection mask + ICC profile.
    - **Mode `1` (`hjMd=1`, batch layer thumbnails) / Mode `2` (`hjMd=2`, single layer capture)**: `'HJLT'` layer pack — 24-byte header (`char[4] "HJLT"`, `uint16 version=1`, `uint16 flags`, `uint32 docWidth`, `uint32 docHeight`, `uint32 iccSize`, `uint32 count`) + document ICC + `count` entries (`uint32 sheetID` where `0xFFFFFFFF` = scaled merged composite and `0..N-1` = 0-based `ReadLayerDesc::sheetID` stack index, `int32[4] bounds`, `uint16 width`, `uint16 height`, `uint8 planes` 3/4, `uint8 flags`, `uint16 reserved` + 8-bit chunky RGB/RGBA pixels). Reads `ReadLayerDesc` directly from Photoshop memory via `ChannelPortProcs` with native `PSScaling` (includes background/bottom layers, hidden layers, Smart Objects, text, and multi-artboard layers with zero `doc.duplicate()`).
  - `8` (`Control`, v0.5.0+, fire-and-forget): client -> bridge JSON commands (`registerCompanion`, `armShield`, `releaseShield`) driving the targeted Windows deactivation shield on Photoshop's main window so selection marching ants remain visible and animating while typing in the external companion window.

## Build Instructions

### Why Adobe Photoshop SDK Is Not Included

All source code written for `henji-ps-bridge` is open source under [MPL-2.0](./LICENSE), but the **Adobe Photoshop C++ SDK** is governed by Adobe's proprietary SDK license, which prohibits redistributing SDK headers or tools in public repositories.

- **If you only develop or build [`henji-ai-ps`](https://github.com/henjicc/henji-ai-ps)**, you do **not** need the Adobe SDK — the main repository downloads the prebuilt, SHA-256-verified bridge artifacts from this repository's public Releases.
- **If you want to compile `henji-ps-bridge` from source**, download the official Adobe Photoshop C++ SDK from Adobe's developer portal (free for developers), extract it locally, and point `PS_SDK_DIR` to its `pluginsdk` directory.

### Automated CI Builds (For Maintainers & Forks)

[`.github/workflows/release.yml`](./.github/workflows/release.yml) builds both Windows x64 (`HenjiBridge.8li`) and macOS Universal (`HenjiBridge.plugin.zip`) automatically on `windows-latest` and `macos-15`. Because SDK files cannot live in a public repository, CI pulls the minimal required `pluginsdk/` directories (`photoshopapi/`, `samplecode/common/includes/`, `samplecode/common/resources/`, and `samplecode/resources/`) from a **private repository** via a read-only SSH Deploy Key:

1. Create a private GitHub repository containing `pluginsdk/` from your own copy of the Adobe Photoshop SDK.
2. Add a read-only SSH Deploy Key to that private repository.
3. In your fork of `henji-ps-bridge`, configure:
   - Repository variable `PS_SDK_REPO` (e.g. `<owner>/<private-sdk-repo>`)
   - Repository secret `PS_SDK_DEPLOY_KEY` (the matching SSH private key)

### Local Build

Set `PS_SDK_DIR` to your local Adobe Photoshop SDK `pluginsdk` directory.

### Windows x64 (Verified)

```powershell
$env:PS_SDK_DIR = "<path-to-photoshop-sdk>/pluginsdk"
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
# Output: build/Release/HenjiBridge.8li + build/Release/fake_host.exe
```

### Windows ARM64 (PiPL Verified, Unbuilt — Requires MSVC ARM64 Build Tools & Hardware)

`src/bridge.r` uses `CodeEntryPointWin64`, which the Photoshop SDK (`PIResourceDefines.h`) expands to `CodeWin64ARM` (`'wa64'`) automatically when compiled with MSVC ARM64 (`_M_ARM64`).

```powershell
$env:PS_SDK_DIR = "<path-to-photoshop-sdk>/pluginsdk"
cmake -S . -B build-arm64 -G "Visual Studio 17 2022" -A ARM64
cmake --build build-arm64 --config Release
```

### macOS Universal (`arm64;x86_64`, Verified with `fake_host`)

Uses POSIX Unix domain sockets, GCD `dispatch_async_f(dispatch_get_main_queue(), ...)`, and macOS `Rez` PiPL compilation (`CodeMacARM64` + `CodeMacIntel64` + UTF-8 `ZStringName`).

```bash
export PS_SDK_DIR="<path-to-photoshop-sdk>/pluginsdk"
cmake -S . -B build-macos -DCMAKE_BUILD_TYPE=Release
cmake --build build-macos
# Output: build-macos/HenjiBridge.plugin (universal arm64 + x86_64 bundle) + build-macos/fake_host
```

## Platform Verification Matrix

| Target | Build Status | Runtime Status |
| --- | --- | --- |
| Windows x64 (`HenjiBridge.8li`) | Built & verified with `fake_host.exe` | Verified on PS 2021 / 2026 |
| Windows ARM64 (`HenjiBridge.8li`) | PiPL macro verified; unbuilt (missing MSVC ARM64 component on dev host) | Unverified (no ARM64 device) |
| macOS Universal (`HenjiBridge.plugin`) | Built & verified with `fake_host` (`arm64` + `x86_64`) | Ready for Photoshop 2021+ on macOS |
