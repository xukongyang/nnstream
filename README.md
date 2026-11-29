<div align="center">

<img src="assets/icon/nnstream-icon-mac-1024.png" width="128" height="128" alt="nnStream Icon" />

# nnStream

**Ultra-Low-Latency Windows → macOS LAN Game & Desktop Streaming**  
5K / 4K 144Hz · 10-bit HDR · Native-Feel Input · Zero-Config Virtual Display

<p>
  <img src="https://img.shields.io/badge/macOS-14%2B%20Apple%20Silicon-0EA5E9?style=flat-square&logo=apple&logoColor=white" alt="macOS 14+ Apple Silicon" />
  <img src="https://img.shields.io/badge/Windows-10%20%2F%2011%20x64-3B82F6?style=flat-square" alt="Windows 10/11 x64" />
  <img src="https://img.shields.io/badge/Encoders-AMD%20%7C%20Intel%20%7C%20NVIDIA-8B5CF6?style=flat-square" alt="AMD / Intel / NVIDIA" />
  <a href="https://github.com/nachr-x/nnstream/releases/latest"><img src="https://img.shields.io/badge/Release-v0.2.1-D946EF?style=flat-square" alt="Release v0.2.1" /></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-GPL--3.0-10B981?style=flat-square" alt="License GPL-3.0" /></a>
</p>

<p>
  <strong>English</strong> · <a href="README_CN.md">简体中文</a>
  &nbsp;&nbsp;|&nbsp;&nbsp;
  <a href="#-quick-start">Quick Start</a> ·
  <a href="docs/USER_GUIDE.md">User Guide</a> ·
  <a href="docs/ROADMAP.md">Roadmap</a> ·
  <a href="CHANGELOG.md">Changelog</a>
</p>

</div>

---

## ✨ Why nnStream

- **Sharp Picture & Silky Frame Rates**: Up to **5K (5120×2880)** / **4K**, **30–144 Hz**, and **20–300 Mbps** bitrate. Supports **10-bit HDR** for vivid highlights without washed-out colors; on standard non-HDR displays, simply toggle HDR off in the client for accurate **SDR mode** at full resolution and refresh rate.
- **Native-Feel Mouse, Keyboard & Gamepads**:
  - **Desktop Mode**: Native local hardware cursor rendering on macOS with sharp Retina scaling — zero cursor lag.
  - **FPS Mouse-Lock Mode**: Automatically switches to raw relative mouse input (bypassing macOS acceleration) whenever a game hides the cursor, or toggle manually with `⌥⌘G`.
  - **Plug-and-Play Controllers**: Xbox / PlayStation controllers pass through as a native virtual Xbox 360 gamepad on Windows with force-feedback rumble.
- **Built for Headless PCs & Everyday Use**:
  - **Exclusive Virtual Display**: Automatically activates a WHQL-signed virtual primary display on connect, migrates open windows and the taskbar, keeps a 5-minute warm standby for instant reconnects, and restores your physical monitor automatically when idle.
  - **Windows Service + Lock/UAC Support**: Runs as a boot-time system service — works seamlessly through the Windows lock screen and UAC prompts.
- **Zero Web Dashboard Hassle**: Configure resolution, refresh rate, bitrate, HDR, input, and interface language (English / Chinese) directly from the Mac client; all settings sync to Windows on connect and persist automatically.

---

## 💻 Supported Platforms & Hardware

| Platform | OS Requirement | Hardware Requirement |
| :--- | :--- | :--- |
| **Windows Host** | Windows 10 / 11 (64-bit) | Hardware encoder on **AMD** (AMF), **Intel** (Arc / iGPU QSV), or **NVIDIA** (NVENC) |
| **macOS Client** | macOS 14.0 or later | Apple Silicon (M1 / M2 / M3 / M4) |
| **Windows Client** | Windows 10 / 11 (64-bit) | Any GPU with HEVC decoding (hardware or software) |

> **Compatibility Note**: Verified on representative AMD (AMF), Intel (Arc / iGPU QSV), and NVIDIA (RTX NVENC) GPUs on Windows 10 & 11, and on Apple Silicon macOS (built targeting macOS 14+). As an early release, not every GPU generation or macOS version has been exhaustively tested — bug reports and hardware feedback are very welcome!

---

## 🚀 Quick Start

### 1. Install Windows Host
1. Download `nnStream-Host-Setup-<version>-x64.exe` from [Releases](https://github.com/nachr-x/nnstream/releases/latest) and run as Administrator.
2. The installer automatically sets up the host binary, Windows Firewall rules (`TCP 48990` / `UDP 48991`), the boot-time `nnStreamService`, and optional WHQL-signed virtual display (ZakoVDD) and virtual Xbox controller (ViGEmBus) drivers.
3. Click the nnStream icon in the Windows system tray to copy your LAN IP.

### 2. Install macOS Client
1. Download `nnStream-<version>-arm64.dmg` from [Releases](https://github.com/nachr-x/nnstream/releases/latest) and drag `nnStream.app` into **Applications**.
2. Launch `nnStream`, enter your Windows LAN IP, pick your resolution / frame rate / bitrate, and click **Connect & Stream**.

> **First Launch Note**: Releases are currently ad-hoc signed (not notarized). If macOS Gatekeeper blocks first launch, allow it in **System Settings → Privacy & Security → Open Anyway**, or run `xattr -cr /Applications/nnStream.app`. Allow **Local Network** access when prompted.

### 3. Windows Client (Windows → Windows)
A native Windows client is also available: stream a Windows host to another Windows 10/11 PC, with hardware HEVC decoding, mouse/keyboard forwarding and audio.
- **Build from source for now** (no release download yet): see [docs/BUILDING.md](docs/BUILDING.md) → *Windows Client* (`client-win\build.bat` produces a standalone `nnstream-client.exe`).
- Usage, hotkeys and security notes: [docs/USER_GUIDE.md](docs/USER_GUIDE.md) → *Windows Client*.

---

## ⌨️ Shortcuts (While Streaming on macOS)

| Shortcut | Action |
| :--- | :--- |
| `⌥⌘G` | Toggle / release FPS mouse-lock mode |
| `⌥⌘O` | Show / hide top-left minimal performance pill |
| `⌥⌘I` | Open detailed stream metrics & controls popover |
| `⌥⌘R` | Force keyframe refresh (IDR) |
| `⌥⌘E` | Disconnect |

---

## 📚 Documentation

- [User Guide](docs/USER_GUIDE.md) — installation details, recommended settings, uninstallation, and troubleshooting
- [Roadmap](docs/ROADMAP.md) — implemented features, planned work, and future ideas
- [Building](docs/BUILDING.md) — building from source on macOS & Windows and release scripts
- [Architecture](docs/ARCHITECTURE.md) — end-to-end pipeline, multi-GPU encoders, HDR conversion, Auto-MTU / RS-FEC, and `NNS1` protocol
- [Changelog](CHANGELOG.md) — release history

---

## ⚖️ License & Credits

Copyright (C) 2026 **nachr** ([nachr.top](https://nachr.top))

`nnStream` is licensed under the **GNU General Public License v3.0** — see [LICENSE](LICENSE) for full terms.

### Third-Party Components
- [AMD Advanced Media Framework (AMF)](https://github.com/GPUOpen-LibrariesAndSDKs/AMF) (MIT)
- [Intel oneVPL (libvpl)](https://github.com/intel/libvpl) (MIT)
- [FFmpeg nv-codec-headers](https://github.com/FFmpeg/nv-codec-headers) (MIT)
- [ViGEmClient](https://github.com/nefarius/ViGEmClient) &amp; [ViGEmBus](https://github.com/nefarius/ViGEmBus) (MIT / BSD)
- WHQL-signed Virtual Display Driver (ZakoVDD / MTT VDD)
