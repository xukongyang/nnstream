> **English** | [简体中文](zh-CN/BUILDING.md)

# Building & Packaging from Source

This guide covers building `shared/`, `client-mac/`, and `host-win/` from source, as well as producing release installers.

---

## 1. Cross-Platform Protocol Unit Tests (macOS)

```bash
clang++ -std=c++20 -O2 -Ishared/include \
  shared/src/*.cpp shared/tests/test_shared.cpp \
  -o /tmp/nn_shared_tests && /tmp/nn_shared_tests
```

---

## 2. macOS Client (`.app` / `.dmg`)

**Requirements**: Apple Silicon Mac, macOS 14+, Command Line Tools (Swift 5.10+).

```bash
# Build Release bundle -> dist/nnStream.app
./scripts/build-mac-app.sh release --version 0.2.1

# Build read-only drag-to-install image -> dist/nnStream-0.2.1-arm64.dmg
./packaging/macos/build-mac-dmg.sh --version 0.2.1
```

- Signs ad-hoc (`-`) by default; set `CODESIGN_IDENTITY="Developer ID Application: ..."` to sign with a Developer ID certificate.
- Finder `.DS_Store` layout is generated deterministically in pure Python ([make_ds_store.py](../packaging/macos/make_ds_store.py)) with zero external dependencies and no Finder Automation popups.

---

## 3. Windows Host (`.exe` / Installer)

**Requirements**: Windows 10/11 x64, Visual Studio 2022 Build Tools (MSVC C++20), CMake 3.20+, Ninja (recommended), Inno Setup 6 (for installer packaging).

### 3.1 Third-Party Dependencies
- **GPU encoder headers** (AMD AMF, Intel oneVPL, NVIDIA nv-codec-headers): `host-win/CMakeLists.txt` checks `third_party/` first and automatically falls back to CMake `FetchContent` when online.
- **ViGEmClient (optional, gamepad passthrough)**: checks `third_party/ViGEmClient/` first and automatically falls back to CMake `FetchContent` from [ViGEmClient](https://github.com/nefarius/ViGEmClient) when online. Pass `-DNN_ENABLE_VIGEM=OFF` (or `-DNN_FETCH_VIGEM=OFF` offline) to build cleanly without gamepad injection.
- **Pre-built driver payloads (not fetched by CMake; required only for building the Inno Setup installer, not for compiling `nnstream-host.exe`)**:
  - `third_party/drivers/ZakoVDD/{ZakoVDD.inf, ZakoVDD.dll, ZakoVDD.cat}` — Windows 11 [ZakoVDD](https://github.com/qiin2333/zako-vdd/releases) package (`v0.18.2+`)
  - `third_party/drivers/ZakoVDD-win10/{ZakoVDD.inf, ZakoVDD.dll, ZakoVDD.cat}` — Windows 10 [ZakoVDD](https://github.com/qiin2333/zako-vdd/releases) package (`v0.15.10+`, `win10` branch)
  - `third_party/drivers/ViGEmBus/ViGEmBus_1.22.0_x64_x86_arm64.exe` — download from [ViGEmBus Releases](https://github.com/nefarius/ViGEmBus/releases)

### 3.2 Compile Release Binary
From an **x64 Native Tools Command Prompt for VS 2022**:

```bat
cmake -S host-win -B host-win\build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build host-win\build
```

> Uses static CRT (`/MT`) by default so `host-win\build\nnstream-host.exe` runs standalone without external VC++ Redistributable dependencies.

### 3.3 Build Windows One-Click Installer
```powershell
.\packaging\windows\build-win-installer.ps1 -AppVersion 0.2.1
```
Output: `dist\nnStream-Host-Setup-0.2.1-x64.exe`.

### 3.4 Manual Service Commands (Without Installer)
```powershell
nnstream-host.exe --install-service      # Register & start nnStreamService + tray
nnstream-host.exe --uninstall-service    # Stop & remove service
nnstream-host.exe --set-autostart 0      # Disable boot autostart (1 = enable)
```

---

## 4. Windows Client (Windows → Windows)

Uses the same toolchain as the host (Visual Studio 2022 C++, CMake, Ninja).

- Build: `client-win\build.bat` (Release) — output `client-win\build\nnstream-client.exe`.
- Unit tests: `client-win\build\nn_client_tests.exe`.
- `nnstream-client.exe` is a standalone portable binary (static CRT, no installer, no third-party dependencies).

---

## 5. Icons & Unified Release Script

```bash
# Regenerate AppIcon.icns and 32-bit RGBA nnstream.ico from assets/icon/ masters
./scripts/build-icons.sh

# Build macOS .dmg + remote Windows .exe (via SSH alias WIN_HOST) and dist/SHA256SUMS.txt
./scripts/build-release.sh --version 0.2.1

# Single-platform builds
./scripts/build-release.sh --version 0.2.1 --mac-only
./scripts/build-release.sh --version 0.2.1 --win-only --win-host win
```
