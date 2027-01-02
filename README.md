<p align="center"><img src="assets/vein.png" alt="vein logo" width="160"></p>

<h1 align="center"><img src="assets/vein-wordmark.svg" alt="vein." height="64"></h1>

<p align="center">A lightweight, native Windows screen recorder and livestream studio written in <a href="https://github.com/anomalyco/blood">Blood</a> and C23 — no FFmpeg, Qt, Electron, or external plugins required.</p>

<p align="center"><img src="assets/screenshot.jpg" alt="vein studio UI" width="900"></p>

## What It Is

**vein** is an experimental, single-binary (~3.0 MB) Windows 10/11 desktop recorder and livestream studio built on Blood `0.0.29` and a small C23 native layer (`DXGI`, `D3D11`, `Media Foundation`, `WASAPI`, `WinSock2` / `Schannel`, `WIC`). It is inspired by Tinycorder and RustKam and is actively being built toward full studio parity.

## Features (Working Today)

- **Screen, Window, Camera, Image, Text & Browser Sources:** Display capture via DXGI Desktop Duplication, window capture via `PrintWindow`, webcam capture via Media Foundation (with horizontal flip), image overlays via Windows WIC (4-slot LRU cache, >4K auto-scaling, `IFileDialog` picker), text overlays (15 built-in system fonts with floating dropdown + interactive GPU Color Picker with Hue×Sat square, swatch preview, brightness slider, `#RRGGBB` hex, and RGB inputs), and live Browser Sources via headless Microsoft Edge CDP.
- **16:9 & 9:16 Vertical Canvas:** Switch between Landscape (`Native`, `1440p`, `1080p`, `720p`) and Vertical 9:16 (`720×1280`, `1080×1920`) in **Settings → Video**. On 9:16, choose **Fit + Blur Background** (3-pass 1/10th-res tent blur with dynamic cover UVs), **Fit (Black Bars)**, or **Fill / Crop**. Sources automatically fit the active canvas with true pixel aspect ratio.
- **D3D11 Compositor & Transitions:** Multi-layer HLSL shader compositor with per-layer anti-aliased SDF rounded corners & colored borders, monotonic staging readback, `Cut`, `Fade`, and `Slide` scene transitions, and an interactive 8-handle drag/resize/Alt-crop gizmo with magnetic snap guides.
- **Hardware Video & Multi-Track Audio:** GPU H.264, HEVC, and AV1 encoding via Media Foundation (with software fallback), CBR/VBR rate control, configurable keyframe interval, and 1–4 AAC audio tracks.
- **Crash-Safe MP4 & Replay Buffer:** Streams fragmented MP4 straight to disk (defaulting to the user's Windows **Videos** folder) with startup repair for incomplete recordings, pause/resume, configurable Replay Buffer (`15s`–`120s`), and PNG screenshots.
- **Live Streaming & Multistream:** RTMP/RTMPS streaming to Twitch, YouTube, Facebook Live, Kick, TikTok LIVE, or custom servers (up to 4 simultaneous targets) with optional stream delay (`0–60 s`), live status reporting (`Connecting`, `Live`, `Failed`), bitrate history sparkline, and Windows DPAPI-encrypted stream keys.
- **TikTok LIVE Integration:** Launches an isolated Microsoft Edge window via CDP for sign-in and executes `room/create` and `room/finish` over the authenticated session.
- **Audio Mixer & Filters:** Desktop loopback, microphone, and per-app audio with GPU stereo peak-hold meters, draggable volume sliders, channel hiding, RustKam-style `•••` device menu, monitoring cycle, noise gate, compressor, and sidechain ducking.
- **Studio UI & OS Integration:** Pure red-and-black native UI with Palatino titles, floating **Add Source** popover, source-scoped Source Properties, floating Settings dropdowns, 12 full-name languages, live/recording settings lock (keeps Scenes, Sources, Layers, and Audio editable), bottom status bar with live `Disk`, `CPU`, and `GPU` readouts, persistent settings, profiles (`Dup`, `Export`, `Del`), global 2-key hotkeys (`Alt+<Key>`), system tray icon with toast notifications, confirm start/stop stream dialogs, auto-record on stream, replay at launch, and **Hide vein from screen capture** (`WDA_EXCLUDEFROMCAPTURE`).

## Known Limitations / Still In Progress

To be upfront about what is scaffolded or not finished yet:

- **Phone Mirroring:** The Phone Companion QR modal exists, but USB/Wi-Fi phone stream decoding is not wired yet.
- **Audio Device Picker & RNNoise DSP:** The audio device dropdowns currently show the default device with `"No other option"` (full WASAPI device enumeration and switching are pending). The RNNoise checkbox persists state, but the RNNoise DSP filter itself is not wired into capture yet.
- **Companion Tool Runtimes:** **Font Browser**, **Post-Record Upscaler**, and **Check for Updates** have working UI/models/command builders, but background `ffmpeg.exe` execution, runtime `.ttf` downloads, and live HTTPS auto-updating are not wired yet.
- **Localization:** All 12 language codes are selectable and tested in layout rendering, but most UI labels are still English.
- **Windows Only:** Tested on 64-bit Windows 10/11 only; no Linux or macOS backend.

## Requirements

- Windows 10 or Windows 11 (64-bit)
- [Blood](https://github.com/anomalyco/blood) `0.0.29`
- LLVM / Clang 23 (`clang.exe`, `lld-link.exe`)
- Visual C++ runtime (`VCRUNTIME140.dll`)

## Build from Source

1. **Clone the repository**

   ```powershell
   git clone https://github.com/codexversailles/vein.git
   cd vein
   ```

2. **Point your PowerShell session at Blood `0.0.29` and Clang 23**

   ```powershell
   $env:PATH = "$HOME\.blood\0.0.29\bin;$HOME\.llvm\LLVM\bin;$env:PATH"
   $env:BLOOD_CC = "$HOME\.llvm\LLVM\bin\clang.exe"
   ```

3. **Type-check and run the test suite**

   ```powershell
   blood check
   blood test
   ```

4. **Build the release executable**

   ```powershell
   New-Item -ItemType Directory -Force -Path dist | Out-Null
   blood build vein.main --release --lto=thin -o dist/vein.exe
   ```

5. **Patch the PE subsystem to GUI (hides the console window on launch)**

   ```powershell
   $exe = (Resolve-Path "dist\vein.exe").Path
   $bytes = [System.IO.File]::ReadAllBytes($exe)
   $pe = [BitConverter]::ToInt32($bytes, 0x3C)
   $subOff = $pe + 24 + 68
   $bytes[$subOff] = 2
   $bytes[$subOff + 1] = 0
   [System.IO.File]::WriteAllBytes($exe, $bytes)
   ```

6. **Run**

   ```powershell
   .\dist\vein.exe
   ```

## Usage

```powershell
.\dist\vein.exe                 # launch the studio
.\dist\vein.exe --version       # show version and hardware info
.\dist\vein.exe --selftest 3 dist/test.mp4 preview=10 shot tracks=2
```

- **Going live:** Open **Settings → Stream**, choose a platform, enter your server URL and stream key, then click **Start Streaming**.
- **Where files go:** Settings are stored in `%APPDATA%\vein\settings.json` (or next to `vein.exe` for portable mode). Recordings default to your Windows **Videos** folder (`%USERPROFILE%\Videos`) as `vein-<timestamp>.mp4` and replays as `replay-<timestamp>.mp4`.
- **Self-test flags (`--selftest`):** `<seconds> <out.mp4>`, `pause`, `720`, `1080`, `1440`, `4k`, `native`, `60`, `br=<mbps>`, `replay`, `preview[=N]`, `shot`, `region`, `webcam`, `tracks=1..4`, `codec=h264|hevc|av1`.

## Project Layout

| Path | What's inside |
|---|---|
| `src/main.blood` | App startup, CLI options, and self-test harness |
| `src/ui/` | Studio window, theme, docks, floating dropdowns, and dialogs |
| `pkg/bc_core/` | Domain logic: config, profiles, scenes, hotkeys, QR encoder, and i18n keys |
| `pkg/bc_proto/` | MP4 writer/repair, replay buffer, RTMP/ingest, TikTok, font/upscale/update/phone modules |
| `pkg/bc_ffi/` | C23 Windows engine (`DXGI`, `D3D11`, `MF`, `WASAPI`, `WinSock2`/`Schannel`, Edge CDP) |
| `installer/` | WiX v6 MSI manifest and VC++ runtime check scripts |

## Status

Active development — **38/38** automated tests passing.

## Credits

**vein** builds on the design and engineering foundation of these open-source MIT-licensed projects:

- **[Blood](https://github.com/anomalyco/blood)** — the systems programming language, native UI toolkit (`pkg/ui`), and compiler toolchain powering **vein**.
- **[Tinycorder](https://github.com/25Dark25/Tinycorder)** by **Darkk** ([@25Dark25](https://github.com/25Dark25)) — lightweight screen recorder foundation (hardware H.264 to MP4, desktop audio and mic, replay buffer, and global hotkeys).
- **[RustKam](https://github.com/IbnkbarProject/RustKam)** by **ibnkbar_** ([@IbnkbarProject](https://github.com/IbnkbarProject)) — lightweight native screen recorder and livestream studio foundation (multi-scene studio workflow, GPU capture pipeline, 3-pass tent blur fill, hardware encoding, audio mixer, and live streaming).

## License

Licensed under the [MIT License](LICENSE) © 2027 Lance Andre G. Fermo ([@codexversailles](https://github.com/codexversailles)).
