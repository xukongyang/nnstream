> [English](CHANGELOG.md) | **简体中文**

# 更新日志（Changelog）

本文件记录 `nnStream` 各版本的主要功能与重要修复。

## [Unreleased]

### 新增
- **原生 Windows 客户端（Windows → Windows）**：以零依赖单文件程序从另一台 Windows 10/11 电脑连接 Windows 主机——Media Foundation 硬解 HEVC、D3D11 渲染（全屏与窗口切换）、WASAPI 音频、带卡键保护的键鼠转发、断线检测与实时统计 HUD。使用 `client-win\build.bat` 构建；用法见 [docs/zh-CN/USER_GUIDE.md](docs/zh-CN/USER_GUIDE.md)。
- **TCP 媒体模式（SSH 隧道）**：可选模式，把画面、声音与键鼠改走 TCP 控制连接而非 UDP，只需转发一个端口（`ssh -L 48990:...`）即可访问 SSH 隧道另一端的主机。连接时自动协商，与新旧主机、客户端完全兼容。

## [0.2.1] - 2026-11-28

### 修复与调整
- 修复 Windows 端（尤其是 NVIDIA 显卡）拖动窗口时 DXGI 误报光标隐藏导致反复锁鼠与回弹卡顿的问题。
- 统一 Windows 安装包命名规范，追加 `-x64` 架构后缀（`nnStream-Host-Setup-0.2.1-x64.exe`）。

## [0.2.0] - 2026-11-28

### 新增功能
- **品牌与图标**：项目定名为 `nnStream`（协议魔数 `NNS1`），上线 macOS / Windows 官方图标及托盘三色状态灯。
- **三家 GPU 硬件编码**：支持 **AMD AMF**、**NVIDIA NVENC** 与 **Intel QSV**（兼容旧代 Intel 核显回退）。
- **10-bit HDR 与色彩校准**：支持 10-bit HDR 直出、自动同步 Windows 桌面 SDR 亮度及客户端亮度微调（非 HDR 显示器可一键关闭切换 SDR）。
- **网络传输优化**：支持局域网 Auto-MTU 探测（1500B / 9000B 巨帧）与可调 RS-FEC 抗丢包。
- **双端安装包与构建**：提供 Windows 一键安装/卸载包（集成 ZakoVDD / ViGEmBus 驱动与开机服务）、macOS `.dmg` 拖拽镜像，以及 Windows 端免 Git 自动拉取依赖的 CMake 构建。
- **macOS 客户端与双语界面**：支持 1080p–5K / 30–144Hz 与配置持久化、悬浮性能角标与状态栏菜单，双端全面支持中英双语切换。
- **日志与开源规范**：新增 macOS 客户端持久化日志与 Windows 毫秒级时间戳日志；采用 GNU GPL v3.0 协议并完善双语文档与路线图。

### 体验优化与修复
- 串流中按 `⌘W` / 关闭按钮增加断开确认，`⌘Q` 先断开返回主界面再确认退出，防止误关。
- 全屏串流断开返回主界面时自动退出全屏，恢复常规窗口尺寸。
- 精简 macOS 顶部菜单栏，统一串流快捷键为无冲突的 `⌥⌘` 组合（鼠标锁定 `⌥⌘G`、断开连接 `⌥⌘E`）。
- 修复外接切屏黑屏、重连游戏双鼠标、切窗后手柄失联及修饰键卡死等问题。
- 修复 macOS 远程光标缩放/不可见、顶栏遮挡远程窗口，以及重连时 Win11 自动隐藏任务栏异常（虚拟屏 5 分钟暖机复用）。
- 修正 macOS 分辨率下拉菜单 5K / 4K 排序，并清空首次启动默认主机 IP。
