> [English](../BUILDING.md) | **简体中文**

# 从源码构建与打包指南

本文面向开发者，介绍如何从源码编译 `shared/`、`client-mac/`、`host-win/`，以及如何生成双端正式安装包。

---

## 1. 运行跨平台协议单元测试（macOS）

```bash
clang++ -std=c++20 -O2 -Ishared/include \
  shared/src/*.cpp shared/tests/test_shared.cpp \
  -o /tmp/nn_shared_tests && /tmp/nn_shared_tests
```

---

## 2. 构建 macOS 客户端（`.app` / `.dmg`）

**环境要求**：Apple Silicon Mac、macOS 14+、Command Line Tools（Swift 5.10+）。

```bash
# 编译 Release 并生成 dist/nnStream.app
./scripts/build-mac-app.sh release --version 0.2.1

# 打包为标准拖拽镜像 dist/nnStream-0.2.1-arm64.dmg
./packaging/macos/build-mac-dmg.sh --version 0.2.1
```

- 默认使用 ad-hoc 签名（`-`）；如需使用 Apple Developer ID 签名，设置环境变量 `CODESIGN_IDENTITY="Developer ID Application: ..."`。
- 打包脚本内置零依赖 `.DS_Store` 生成器（[make_ds_store.py](../../packaging/macos/make_ds_store.py)），无需 Finder AppleScript 弹窗即可稳定写入窗口布局与 Retina 背景。

---

## 3. 构建 Windows 服务端（`.exe` / 安装包）

**环境要求**：Windows 10/11 x64、Visual Studio 2022 Build Tools（MSVC C++20）、CMake 3.20+、Ninja（推荐）、Inno Setup 6（仅打包安装器需要）。

### 3.1 第三方依赖说明
- **GPU 编码头文件**（AMF / Intel oneVPL / NVIDIA nv-codec-headers）：`host-win/CMakeLists.txt` 优先读取本地 `third_party/`，本地不存在且联网时自动通过 CMake `FetchContent` 拉取。
- **ViGEmClient（可选，手柄透传）**：同样优先读取本地 `third_party/ViGEmClient/`，本地不存在且联网时自动通过 CMake `FetchContent` 从 [ViGEmClient](https://github.com/nefarius/ViGEmClient) 拉取；离线或无需手柄支持时可传入 `-DNN_ENABLE_VIGEM=OFF`（或 `-DNN_FETCH_VIGEM=OFF`）自动降级为无手柄编译。
- **预编译驱动文件（不走 CMake 拉取；仅打包 Inno Setup 安装器需要，单独编译 `nnstream-host.exe` 无需准备）**：
  - `third_party/drivers/ZakoVDD/{ZakoVDD.inf, ZakoVDD.dll, ZakoVDD.cat}`：Windows 11 版 [ZakoVDD](https://github.com/qiin2333/zako-vdd/releases) 驱动（`v0.18.2+`）
  - `third_party/drivers/ZakoVDD-win10/{ZakoVDD.inf, ZakoVDD.dll, ZakoVDD.cat}`：Windows 10 专用版 [ZakoVDD](https://github.com/qiin2333/zako-vdd/releases) 驱动（`v0.15.10+`，`win10` 分支）
  - `third_party/drivers/ViGEmBus/ViGEmBus_1.22.0_x64_x86_arm64.exe`：从 [ViGEmBus Releases](https://github.com/nefarius/ViGEmBus/releases) 手动下载放入

### 3.2 编译 Release 可执行文件
在 **x64 Native Tools Command Prompt for VS 2022** 中执行：

```bat
cmake -S host-win -B host-win\build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build host-win\build
```

> 默认启用静态运行库（`/MT`），产出的 `host-win\build\nnstream-host.exe` 零 VC++ Redistributable 依赖，可直接在任意 Win10/11 机器运行。

### 3.3 打包 Windows 一键安装器
```powershell
.\packaging\windows\build-win-installer.ps1 -AppVersion 0.2.1
```
产物位于 `dist\nnStream-Host-Setup-0.2.1-x64.exe`。

### 3.4 手动注册/管理 Windows 服务（免安装器调试）
```powershell
nnstream-host.exe --install-service      # 注册并启动 nnStreamService + 托盘
nnstream-host.exe --uninstall-service    # 停止并移除服务
nnstream-host.exe --set-autostart 0      # 关闭开机自启（1 为开启）
```

---

## 4. 构建 Windows 客户端（Windows → Windows）

与主机端使用同一套工具链（Visual Studio 2022 C++、CMake、Ninja）。

- 构建：`client-win\build.bat`（Release），产物 `client-win\build\nnstream-client.exe`。
- 单元测试：`client-win\build\nn_client_tests.exe`。
- `nnstream-client.exe` 为绿色单文件程序（静态 CRT，无需安装，无第三方依赖）。

---

## 5. 图标重生成与双端一键发布

```bash
# 修改 assets/icon/ 下 1024px 主图后，重新生成 AppIcon.icns 与 32-bit nnstream.ico
./scripts/build-icons.sh

# 一键构建双端安装包并生成 dist/SHA256SUMS.txt（Windows 端通过 SSH 别名 WIN_HOST 远程构建）
./scripts/build-release.sh --version 0.2.1

# 仅构建单端
./scripts/build-release.sh --version 0.2.1 --mac-only
./scripts/build-release.sh --version 0.2.1 --win-only --win-host win
```
