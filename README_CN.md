<div align="center">

<img src="assets/icon/nnstream-icon-mac-1024.png" width="128" height="128" alt="nnStream Icon" />

# nnStream

**专为 Windows → macOS 打造的超低延迟局域网游戏与桌面串流软件**  
5K / 4K 144Hz · 10-bit HDR · 原生键鼠手感 · 虚拟屏开箱即用

<p>
  <img src="https://img.shields.io/badge/macOS-14%2B%20Apple%20Silicon-0EA5E9?style=flat-square&logo=apple&logoColor=white" alt="macOS 14+ Apple Silicon" />
  <img src="https://img.shields.io/badge/Windows-10%20%2F%2011%20x64-3B82F6?style=flat-square" alt="Windows 10/11 x64" />
  <img src="https://img.shields.io/badge/硬编支持-AMD%20%7C%20Intel%20%7C%20NVIDIA-8B5CF6?style=flat-square" alt="AMD / Intel / NVIDIA" />
  <a href="https://github.com/nachr-x/nnstream/releases/latest"><img src="https://img.shields.io/badge/版本-v0.2.1-D946EF?style=flat-square" alt="Release v0.2.1" /></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/协议-GPL--3.0-10B981?style=flat-square" alt="License GPL-3.0" /></a>
</p>

<p>
  <a href="README.md">English</a> · <strong>简体中文</strong>
  &nbsp;&nbsp;|&nbsp;&nbsp;
  <a href="#-快速上手">快速上手</a> ·
  <a href="docs/zh-CN/USER_GUIDE.md">使用指南</a> ·
  <a href="docs/zh-CN/ROADMAP.md">路线图</a> ·
  <a href="CHANGELOG_CN.md">更新日志</a>
</p>

</div>

---

## ✨ 为什么选择 nnStream

- **极致画质与丝滑帧率**：支持最高 **5K (5120×2880)** / **4K**、**30~144 Hz** 刷新率与 **20~300 Mbps** 码率；支持 **10-bit HDR**，色彩通透不发灰；普通非 HDR 显示器在客户端一键关闭 HDR 即可切换为标准 **SDR 模式**，同样色彩准确、支持高刷高码率。
- **跟手如本地的键鼠与手柄**：
  - **桌面模式**：采用原生本地硬件光标渲染，移动零拖影，支持 Retina 清晰缩放。
  - **FPS 锁视角模式**：自动跟随游戏隐藏光标切入原始相对位移（绕过 macOS 鼠标加速），也可按 `⌥⌘G` 手动切换。
  - **手柄即插即用**：支持 Xbox / PS5 / PS4 等手柄透传为 Windows 原生 Xbox 360 手柄，带力反馈震动回传。
- **专为无头主机与日常使用打磨**：
  - **虚拟屏独占主显**：内置 WHQL 签名虚拟屏驱动，连接时自动启用虚拟屏并迁移窗口与任务栏，断开后保留 5 分钟暖机以便秒连，超时自动恢复原显示拓扑。
  - **开机自启 + 锁屏/UAC 穿透**：Windows 端以系统服务运行，未登录桌面或弹出 UAC 提示也能正常画面与操作。
- **开箱即用，告别繁琐后台**：Windows 端无需配置 Web 管理界面，所有画质、帧率、外设开关与中英双语界面均在 Mac 端一键调整并自动记住。

---

## 💻 支持的设备与系统

| 平台 | 系统要求 | 硬件要求 |
| :--- | :--- | :--- |
| **Windows 服务端** | Windows 10 / 11（64 位） | 支持 **AMD**（AMF）、**Intel**（Arc / 核显 QSV）、**NVIDIA**（NVENC）硬编显卡 |
| **macOS 客户端** | macOS 14.0 及以上 | Apple Silicon（M1 / M2 / M3 / M4 系列） |
| **Windows 客户端** | Windows 10 / 11（64 位） | 支持 HEVC 解码的显卡（硬解或软解均可） |

> **兼容性说明**：已在 Windows 10 / 11 下的代表性 AMD（AMF）、Intel（Arc / 核显 QSV）与 NVIDIA（RTX NVENC）显卡及 Apple Silicon macOS 上实机验证（按 macOS 14+ 目标构建）。目前仍处于早期版本，尚未覆盖所有代际显卡与全部 macOS 小版本，如在你的设备上遇到问题欢迎提交 Issue 反馈。

---

## 🚀 快速上手

### 1. 安装 Windows 服务端
1. 从 [Releases](https://github.com/nachr-x/nnstream/releases/latest) 下载 `nnStream-Host-Setup-<版本>-x64.exe` 并以管理员身份运行。
2. 安装向导会自动完成程序安装、防火墙放行（`TCP 48990` / `UDP 48991`）、系统服务注册，并可勾选自动安装虚拟屏（ZakoVDD）与虚拟手柄（ViGEmBus）驱动。
3. 安装完成后，右键右下角系统托盘图标可一键复制本机局域网 IP。

### 2. 安装 macOS 客户端
1. 从 [Releases](https://github.com/nachr-x/nnstream/releases/latest) 下载 `nnStream-<版本>-arm64.dmg`，将 `nnStream.app` 拖入「应用程序」。
2. 打开 `nnStream`，输入 Windows 局域网 IP，按需选择分辨率、帧率与码率，点击 **连接并启动串流** 即可。

> **首次打开提示**：当前安装包为未公证版本，如 macOS 提示无法验证开发者，请在「系统设置 → 隐私与安全性」点击「仍要打开」，或执行 `xattr -cr /Applications/nnStream.app`。首次连接时请允许「本地网络」权限。

### 3. Windows 客户端（Windows → Windows）
现已提供原生 Windows 客户端：把 Windows 主机串流到另一台 Windows 10/11 电脑，支持硬解、键鼠转发与音频。
- **当前需从源码构建**（暂未提供下载）：见 [docs/zh-CN/BUILDING.md](docs/zh-CN/BUILDING.md) 的「构建 Windows 客户端」一节（`client-win\build.bat` 产出绿色单文件 `nnstream-client.exe`）。
- 使用方法、热键与安全须知：[docs/zh-CN/USER_GUIDE.md](docs/zh-CN/USER_GUIDE.md) 的「Windows 客户端」章节。

---

## ⌨️ 常用快捷键（macOS 串流中）

| 快捷键 | 功能 |
| :--- | :--- |
| `⌥⌘G` | 手动切换 / 退出 FPS 鼠标锁定模式 |
| `⌥⌘O` | 显示 / 隐藏左上角精简性能角标 |
| `⌥⌘I` | 展开详细串流指标与快捷控制 |
| `⌥⌘R` | 强制刷新关键帧（画面花屏时使用） |
| `⌥⌘E` | 断开远程连接 |

---

## 📚 文档导航

- [使用指南](docs/zh-CN/USER_GUIDE.md)：安装细节、参数建议、卸载方式与常见 FAQ
- [路线图](docs/zh-CN/ROADMAP.md)：已实现功能、近期计划与长期探索方向
- [源码构建](docs/zh-CN/BUILDING.md)：macOS / Windows 编译环境、依赖说明与双端打包脚本
- [技术架构](docs/zh-CN/ARCHITECTURE.md)：端到端管线、多厂商编码后端、HDR 转换、Auto-MTU / RS-FEC 与 `NNS1` 协议
- [更新日志](CHANGELOG_CN.md)：各版本功能演进记录

---

## ⚖️ 开源协议与致谢

Copyright (C) 2026 **nachr** ([nachr.top](https://nachr.top))

本项目基于 **GNU General Public License v3.0 (GPL-3.0)** 开源，完整条款请参见 [LICENSE](LICENSE)。

### 第三方开源组件
- [AMD Advanced Media Framework (AMF)](https://github.com/GPUOpen-LibrariesAndSDKs/AMF)（MIT）
- [Intel oneVPL (libvpl)](https://github.com/intel/libvpl)（MIT）
- [FFmpeg nv-codec-headers](https://github.com/FFmpeg/nv-codec-headers)（MIT）
- [ViGEmClient](https://github.com/nefarius/ViGEmClient) &amp; [ViGEmBus](https://github.com/nefarius/ViGEmBus)（MIT / BSD）
- WHQL 签名虚拟显示驱动（ZakoVDD / MTT VDD）
