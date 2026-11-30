> **English** | [简体中文](CHANGELOG_CN.md)

# Changelog

All notable changes to `nnStream` are documented in this file.

## [Unreleased]

### Added
- **Native Windows Client (Windows → Windows)**: connect from another Windows 10/11 PC to a Windows host with a zero-dependency single executable — Media Foundation hardware HEVC decoding, D3D11 rendering (fullscreen ↔ windowed toggle), WASAPI audio, mouse/keyboard forwarding with stuck-key protection, connection-loss detection and a live stats HUD. Build with `client-win\build.bat`; usage in [docs/USER_GUIDE.md](docs/USER_GUIDE.md).
- **TCP media mode (SSH tunnels)**: an optional mode that carries video, audio and input over the TCP control connection instead of UDP, so a single forwarded port (`ssh -L 48990:...`) is enough to reach a host behind an SSH tunnel. Negotiated automatically at connect time and fully backward compatible with older hosts and clients.

## [0.2.1] - 2026-11-28

### Fixed & Changed
- Fixed false FPS relative-mouse lock and window-drag stutter on Windows (especially NVIDIA GPUs) by cross-checking DXGI cursor visibility with `GetCursorInfo()`.
- Aligned the Windows installer filename with the `-x64` architecture suffix (`nnStream-Host-Setup-0.2.1-x64.exe`).

## [0.2.0] - 2026-11-28

### Added
- **Rebrand & Icons**: Renamed to `nnStream` (protocol magic `NNS1`) with official macOS / Windows icons and three-state tray status indicator.
- **Multi-Vendor Hardware Encoding**: Added **AMD AMF**, **NVIDIA NVENC**, and **Intel QSV** (with Legacy Intel Media SDK fallback).
- **10-bit HDR & Calibration**: Added 10-bit HDR streaming with automatic Windows SDR brightness sync and client brightness adjustment (plus one-click SDR toggle for non-HDR displays).
- **Transport Resilience**: Added LAN Auto-MTU probing (1500B / 9000B jumbo frames) and configurable RS-FEC packet recovery.
- **Installers & Git-Free Build**: Added Windows one-click installer/uninstaller (bundling ZakoVDD / ViGEmBus drivers and auto-start service), macOS `.dmg` drag-to-install image, and Git-free CMake dependency fetching on Windows.
- **macOS Client & Bilingual UI**: Added 1080p–5K / 30–144Hz presets with persistent preferences, floating performance pill, menu bar controls, and full English / Simplified Chinese localization on both platforms.
- **Logging & Open-Source Release**: Added persistent macOS client logs and millisecond timestamps in Windows `host.log`; licensed under GNU GPL v3.0 with bilingual documentation and roadmap.

### Improved & Fixed
- Added disconnect/quit confirmation guards for `⌘W`, close button, and `⌘Q` during active macOS streaming.
- Automatically exit native full screen on macOS when disconnecting from a full-screen stream back to the home screen.
- Streamlined the macOS menu bar and unified stream hotkeys under conflict-free `⌥⌘` shortcuts (`⌥⌘G` mouse lock, `⌥⌘E` disconnect).
- Fixed black screen on display topology changes, duplicate cursors on game reconnect, gamepad disconnect after window switching, and stuck Windows modifier keys.
- Fixed Retina cursor scaling/visibility, macOS titlebar/HUD clipping, and Windows 11 auto-hide taskbar races on reconnect (via 5-minute virtual display warm standby).
- Fixed 5K / 4K ordering in the macOS resolution dropdown and cleared the default first-run host IP field.
