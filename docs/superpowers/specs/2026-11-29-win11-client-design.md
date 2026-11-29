# nnStream Windows 客户端（Win11 → Win11）设计文档

日期：2026-11-29
状态：待批准（已按实现者审查修订，修订内容见 §6）

## 1. 背景与意图

nnStream 目前只有 macOS 客户端（`client-mac/`，Swift + VideoToolbox/Metal）连接 Windows 主机（`host-win/`）。用户希望从一台 Windows 11 机器连接另一台 Windows 11 主机，主要用途是**远程办公/跨网访问**（如在家连公司电脑），次要可覆盖局域网场景。

## 2. 目标 / 非目标 / 反目标

### 目标（MVP 范围，用户已确认"MVP 先跑通"）
- 新建 `client-win/`：Win32 原生 C++ 客户端，单 exe（静态 CRT，无第三方依赖）
- 输入主机 IP → 连接 → 串流：视频（HEVC 8bit SDR 硬解 + D3D11 渲染）+ 音频（WASAPI）+ 鼠标键盘输入回传
- **全屏 ↔ 窗口**一键切换（覆盖层按钮或 Ctrl+Alt+Enter），窗口模式下可同时处理本地事务
- **Ctrl+Alt+Home** 呼出/隐藏覆盖层（断开连接、统计信息、全屏切换）。Esc **不是**本地热键，始终原样转发给远端——关闭对话框、退出远端全屏视频等远程办公基本操作都依赖它
- 设置项：显示模式（物理主屏 / 虚拟显示器）、分辨率（仅虚拟显示器模式有效）、帧率、码率、FEC 冗余、音频开关、最近连接过的主机；持久化到 `%APPDATA%\nnStream\client.json`
- 默认**物理主屏 + 全屏**：不改动主机的显示状态，主机未安装虚拟显示器驱动也能使用
- 本机自测能力：同一台机器 host + client 走 localhost 全链路验证

### 非目标（二期迭代）
- 协议级加密（控制 TLS + 媒体 AES-GCM）——MVP 假设走 Tailscale/VPN 隧道，文档明确警示勿在公网裸用
- HDR（10bit Main10）解码渲染——MVP 仅 SDR 8bit
- 手柄透传（XInput → GamepadState）——协议已预留，实现留二期
- 远程光标形状渲染（CursorShapeUpdate）——MVP 直接显示远端画面中的光标（`localCursorEnabled=0`）
- 运行中修改串流参数的界面——改参数需断开重连（会话层保留 `UpdateConfig` 发送能力）
- 全屏时的本地系统快捷键接管（Win 键 / Alt+Tab 作用于远端）——见 §5.5，核心跑通后的增强项，时间紧则顺延二期；窗口模式下这些快捷键本来就该作用于本地
- 剪贴板同步、文件传输、多显示器选择

### 反目标（明确不做）
- 引入 Qt/Electron 等第三方 UI 框架（用户已选 Win32 原生）
- 修改协议或 host 端行为（协议 v1 不动；host 不感知客户端平台，客户端须适应 host 现状，见 §5.8）

## 3. 约束

- 工具链：MSVC 2022（C++20）+ CMake + Ninja，与 host-win 一致；静态 CRT `/MT`
- 仅依赖系统库：Winsock2、D3D11、DXGI、Media Foundation（HEVC 解码 MFT）、WASAPI、Raw Input
- 客户端需运行在 Win10 1903+ / Win11
- 网络：TCP 48990（控制）+ UDP 48991（媒体），协议 `shared/include/nnstream/protocol.hpp` v1 不可变

## 4. 方案对比与选择

| 方案 | 优点 | 缺点 | 结论 |
|------|------|------|------|
| A. Win32 原生 C++ | 零第三方依赖、单 exe、与 host 同工具链、协议层 C++ 直接复用 | UI 手写代码量中等 | **用户已选** |
| B. Qt6 | 界面控件齐全 | ~50MB 依赖、与项目轻量风格冲突、Qt 只服务这一个客户端 | 否决 |

安全处理：**MVP 走隧道，加密二期**（用户已选）。README/用户指南注明：跨公网使用必须经 Tailscale/WireGuard 等加密隧道，明文协议直连公网会暴露画面与键盘输入。

## 5. 详细设计

### 5.1 目录结构

```
client-win/
├─ CMakeLists.txt            # 与 host-win 同构；链接 shared/ 的 nnstream_shared
├─ res/
│  ├─ app.ico                # 复用 host-win/res 已有图标
│  └─ app.manifest           # DPI awareness（per-monitor v2）
└─ src/
   ├─ main.cpp               # WinMain：COM/Winsock 初始化、消息循环
   ├─ settings.hpp/.cpp      # %APPDATA%\nnStream\client.json 读写
   ├─ session.hpp/.cpp       # 协议会话（移植自 NNStreamBridge.mm，Winsock2）
   ├─ video_sink.hpp/.cpp    # MF HEVC 解码 MFT(D3D11 硬解) + D3D11 渲染
   ├─ audio_sink.hpp/.cpp    # WASAPI 共享模式播放
   ├─ input_source.hpp/.cpp  # Raw Input 采集 → 协议输入包
   ├─ stream_window.hpp/.cpp # 流窗口（全屏/窗口）+ 覆盖层 + 统计 HUD
   └─ app_window.hpp/.cpp    # 主窗口（连接页 + 设置控件）
```

预计 ~2700–3700 行 C++。

### 5.2 协议会话（`session.cpp`）

移植 `client-mac/Sources/NNStreamCoreBridge/NNStreamBridge.mm`（713 行 POSIX）为纯 C++ 类 `nn::client::Session`：

- TCP：`socket + TCP_NODELAY`，4s 连接/握手超时（非阻塞 connect + `select`），握手期间 `SO_RCVTIMEO=4s`，握手成功后清零为阻塞
- UDP：绑定临时端口，`SO_RCVBUF/SO_SNDBUF = 8MB`
- 主机地址：`getaddrinfo` 解析（支持 IPv4 字面量与主机名）
- 握手序列（与 Mac 完全一致，见 §5.7）：`ClientHello` → `ServerHello` → UDP `Ping` → **`StartStream`** → 启动三个后台线程（UDP 接收、TCP 控制接收、Ping 定时）
- 解包：直接复用 `shared` 的 `VideoDepacketizer`（含 RS-FEC 恢复、丢帧检测）；`frame_ready` 时投递解码回调；`res.request_idr` 时回发 `VideoFeedbackPacket{request_idr=1}`
- 控制通道消息处理：`DisplayColorInfo` / `CursorShapeUpdate` / `GamepadRumble`（MVP 忽略载荷）、`ServerError`（防御性处理为断开并显示载荷文本——当前 host 从不发送，见 §5.8）、TCP 对端关闭（触发断开）
- 错误信息中文化，按 `WSAGetLastError()` 映射为三类文案：
  1. **握手超时**：主机未运行 / IP 有误 / 被代理或 VPN 劫持 / **主机正被另一个客户端占用**（host 一次只服务一个客户端，第二个会卡在此处，见 §5.8）
  2. **协议版本不匹配**
  3. **连接被关闭**（握手阶段对端主动断开）
- UI 语言见 §7 开放点 3

### 5.3 视频管线（`video_sink.cpp`）

- 解码：`IMFTransform`（枚举系统/vendor HEVC 解码 MFT），`IMFDXGIDeviceManager` 绑定 D3D11 device 实现硬解；输入 AnnexB；`MF_E_NOTACCEPTING` 时丢弃当前帧并触发 request_idr 逻辑
- 渲染：解码输出 NV12 → `ID3D11VideoProcessor` 或 shader 路径转 RGBA8 → 交换链（`DXGI_FORMAT_R8G8B8A8_UNORM`，`DXGI_FLIP_DISCARD`）；远端画面**等比缩放**居中显示，其余区域为黑边
- **全屏实现为无边框全屏窗口**，与窗口模式共用同一套交换链；窗口尺寸变化（全屏切换、用户拖拽缩放、DPI 变化）时 `ResizeBuffers`。不用独占全屏，避免切换时的显示模式切换和黑屏
- **按解码器实际输出尺寸重建缩放参数**：这是健壮性必需而非死代码——物理主屏模式下若主机显示模式改变，host 会重建编码管线，输出尺寸随之变化
- 帧节奏：以收到的帧驱动 `Present`；统计解码耗时进 `nn::Stats`

### 5.4 音频（`audio_sink.cpp`）

- WASAPI 共享模式、事件驱动：`IAudioClient` 48kHz/2ch/16bit（与 host `AudioPacketHeader{format=2, 48000, 2}` 一致，无需转码）
- 简易 jitter buffer：目标 ~30ms（6 包 × 5ms），下溢静音、溢出丢最旧

### 5.5 输入（`input_source.cpp`）

- Raw Input：流窗口拥有焦点时采集键盘 + 鼠标
- 键盘：`VKey→scancode(Set-1)+VK+extended` 与协议 `KeyEventPacket` 字段一一对应（host 的 `input_injector` 就吃这套）
- **热键与 Esc**：
  - Ctrl+Alt+Home：切换覆盖层显示，客户端吞掉不转发
  - Ctrl+Alt+Enter：切换全屏 / 窗口，客户端吞掉不转发
  - Esc：普通按键，始终转发；覆盖层打开时按 Esc 等同"继续串流"（隐藏覆盖层）
  - **覆盖层显示期间暂停键鼠转发**；呼出覆盖层的瞬间向远端补发所有仍处于按下状态的键/鼠标按钮的**释放事件**，防止远端卡键；隐藏后恢复转发
- **焦点丢失**（窗口模式下点击了其他窗口，或被 Alt+Tab 切走）：同样补发释放事件并停止转发，画面上提示"点击此处继续控制远端"；点回流窗口后恢复
- 鼠标：绝对坐标，按远端画面在窗口内的**实际显示矩形**（等比缩放后）映射到 0..65535；左/中/右/X1/X2 键；滚轮（notch=120）
- 本地光标：鼠标位于流窗口内时隐藏（避免与画面中的远端光标重影），移出窗口后恢复
- **全屏时的本地系统快捷键（增强项，可顺延二期）**：默认情况下 Win 键、Alt+Tab 等组合由本地 Windows 处理（Ctrl+Alt+Del、Win+L 属系统安全序列，任何方案都无法拦截，为固有限制）。增强项为：全屏且流窗口前台时安装 `WH_KEYBOARD_LL` 钩子，将 Win / Alt+Tab / Alt+Esc / Win+Tab 转发为远端按键
- 发送：非阻塞 `sendto`（协议语义即最新态，无需重传）

### 5.6 UI（`app_window` + `stream_window`）

主窗口（约 480×560，系统对话框字体）：
```
┌─ nnStream ──────────────────────────────────┐
│ 主机地址  [ 192.168.1.100              ▾ ]  │ ← 最近 5 个
│                                             │
│ 显示模式  (•) 物理主屏    ( ) 虚拟显示器    │
│ 分辨率    [ 跟随主机显示器（灰色不可改） ]  │ ← 选虚拟显示器后可选 1080p/1440p/4K
│ 帧率 [60 ▾]   码率 [30 ▾] Mbps   FEC [10% ▾]│
│ [x] 音频                                    │
│                                             │
│                [ 连接 ]                     │
│ 状态: 就绪 / 连接中… / 失败原因              │
└─────────────────────────────────────────────┘
```
- **分辨率下拉仅在虚拟显示器模式下可用**：物理主屏模式下主机按其显示器当前模式捕获，客户端请求的分辨率不生效（§5.8），故置灰并注明"跟随主机显示器"
- 「虚拟显示器」旁有一行小字说明：需主机已安装虚拟显示器驱动；串流期间主机本地屏幕会被虚拟显示器接管
- 连接中禁用控件；失败在状态栏显示 §5.2 的中文原因
- 连接成功后主窗口隐藏，进入流窗口（默认全屏）；断开后回到主窗口

流窗口：
- **全屏**（默认）：无边框覆盖客户端主显示器，远端画面等比铺满
- **窗口**：普通带边框窗口，初始大小为远端画面等比缩放到屏幕工作区约 80%，可自由拖动缩放
- Ctrl+Alt+Home 呼出半透明覆盖层：**继续串流**（隐藏覆盖层）、**退出全屏 / 切换全屏**、**断开连接**（二次确认，防误触）、**统计信息**开关
- 统计 HUD：FPS、码率、RTT（来自 Ping/Pong）、丢帧数、FEC 恢复数（数据源 `nn::Stats` + 会话快照）

### 5.7 与 host 的交互时序

1. TCP 连接 → 发送 `ClientHello` → 收到 `ServerHello`（取得 `server_udp_port`、`gpu_name`、`has_virtual_display_driver`、`has_vigem_driver`）
2. 发送 UDP `Ping`（让主机立即学到客户端 UDP 端口）；启动接收线程
3. **发送 `StartStream(StreamConfig)`** —— 必须用 `StartStream`：host 只在此时置 `streaming_`、启动音频采集并拉起编码线程；`UpdateConfig` 只修改已运行管线的参数，不会开始串流
4. 首个 IDR 到达 → 解码呈现
5. 断开：发送 `StopStream` 后关闭 TCP；host 随即 `StopStream()`——虚拟显示器保热 5 分钟后才恢复原拓扑（主机托盘"Restore Physical Display Now"可立即恢复）

`StreamConfig` 取值（MVP）：`codec=Hevc8Bit`、`flags` = `audioEnabled`（按开关）｜`useVirtualDisplay`+`exclusiveVirtualDisplay`（选虚拟显示器时同时置位，原因见 §5.8）；**不置** HDR / `localCursorEnabled` / `gamepadEnabled`；`fps`、`bitrate_kbps`、`fec_percent` 取自设置。

### 5.8 host 现状对客户端的约束（已对照 `host-win/src` 核实）

MVP 不改 host，客户端须适应以下既有行为：

| host 行为 | 代码位置 | 对客户端的要求 |
|-----------|----------|----------------|
| 串流仅由 `StartStream` 启动；`UpdateConfig` 不启动 | `main.cpp` `StartStream`/`UpdateConfig` | 初始配置走 `StartStream` |
| `useVirtualDisplay=0` 时完全不调用显示切换，按当前主显示器模式捕获；`width/height` 被忽略，`fps`、`bitrate_kbps` 生效 | `main.cpp` `StreamLoop` | 物理主屏模式下分辨率控件置灰；按解码实际输出尺寸渲染 |
| 虚拟显示器的路径选择、Zako 显示器创建、拓扑切换**全部**以 `exclusive` 标志为条件；只置 `useVirtualDisplay` 不置 `exclusive` 时，会转为对**当前物理主屏**套用请求的显示模式 | `display_manager.cpp` `ApplyStreamDisplay` | 「虚拟显示器」开关同时置位两个标志 |
| 虚拟显示器为独占：它是唯一活动显示器，主机物理屏被禁用；断开后保热 5 分钟才恢复 | `display_manager.cpp`、`main.cpp` `StopStream` | UI 明示该副作用 |
| 一次只服务一个客户端：`TcpAcceptLoop` 串行处理，第二个客户端 TCP 能连上但收不到 `ServerHello` | `net_server.cpp` `TcpAcceptLoop`/`HandleTcpClient` | 表现为握手超时，文案提示"可能被占用" |
| 从不发送 `ServerError` | 全目录无引用 | 仅做防御性处理，不设计依赖它的流程 |

### 5.9 测试与验收

- 单元：`settings` 读写；`session` 握手错误分支（回环模拟超时 / 坏 magic / 版本不符）
- 集成（本机自测，localhost；之后局域网第二台 Win11 机器）：
  1. 连接 → 串流 SDR 画面流畅无花屏（物理主屏模式；虚拟显示器模式另测一轮）
  2. 键鼠往返正确（含 Esc、extended 键、滚轮、右键）；呼出覆盖层后远端无卡键
  3. 全屏 ↔ 窗口来回切换、窗口拖拽缩放后画面和鼠标映射正常；窗口模式失焦后远端无卡键，点回后恢复控制
  4. 覆盖层断开 → 回到主窗口；host 行为符合预期（虚拟显示器模式下保热/恢复）
  5. 主机已被占用时第二个客户端给出握手超时提示
  6. 丢包场景（`clumsy` 注入）验证 FEC + IDR 恢复
  7. 稳定性：连续串流 30 分钟
- 验收即 §2 的 MVP 目标清单

## 6. 决策记录

### 用户决策
用途 = 远程办公/跨网访问；范围 = MVP 先跑通；实现 = Win32 原生；安全 = 先隧道后加密；**全屏 ↔ 窗口切换纳入 MVP**（用户审阅设计时提出）。

### AI 决策（可纠正）
初始设计：
- 默认串物理主屏、默认全屏；手柄 / HDR / 远程光标 / 剪贴板均推迟
- 设置存 `%APPDATA%` JSON；本地热键 Ctrl+Alt+Home；MVP 仅简体中文 UI；交付绿色单 exe（后续可并入现有 Inno Setup 打包）

**实现者审查后修订**（审查提出 4 个问题 + 1 个文档错误，逐条对照 host 代码核实后定夺）：
1. **修正文档错误**：初始配置由 `UpdateConfig` 改为 `StartStream`（原文照做会连上却没有画面）
2. **Esc 始终转发远端**，覆盖层只由 Ctrl+Alt+Home 切换——远程办公离不开 Esc；若 Esc 既转发又呼出覆盖层，远端每次按 Esc 都会弹本地覆盖层
3. **全屏 ↔ 窗口切换**：初稿一方面有"退出全屏"按钮、一方面又把窗口化列为非目标，自相矛盾；审查指出后曾删掉按钮，用户审阅时要求加回。实现上全屏为无边框窗口、与窗口模式共用交换链，切换成本很低；新增的行为只有"失焦时释放远端按键并提示点击继续"。快捷键定为 Ctrl+Alt+Enter。运行中改参数的界面仍不在 MVP
4. **分辨率下拉仅虚拟显示器模式可用**——物理主屏模式下主机忽略该值
5. **虚拟显示器开关同时置位 `useVirtualDisplay` + `exclusiveVirtualDisplay`**——只置前者会让主机去改物理屏的显示模式
6. **不做"被其他客户端顶掉"的检测**：host 串行处理连接，该场景不会发生；只在握手超时文案中提示可能被占用
7. **默认参数面向跨网办公**：帧率 60、码率 30 Mbps、FEC 10%（Mac 端默认 4K/120Hz/200Mbps 是为有线局域网设的）；码率下拉 10–300 Mbps 可编辑
8. **全屏时的本地系统快捷键接管列为"核心跑通后的增强项"**，时间紧则顺延二期
9. 审查建议的"最近 5 个主机地址"从建议转为采纳
10. **鼠标在流窗口内时隐藏本地光标**——MVP 不做本地光标渲染，远端光标已在画面里，不隐藏会重影

## 7. 留给实现者的开放点

1. HEVC 解码 MFT 的获取方式（已在计划中定）：用 `MFTEnumEx` 枚举 HEVC 解码器，硬件优先、软件兜底；一个都枚举不到则报错，提示安装"HEVC 视频扩展"。原先写的退路 `CLSID_CMSHEVCDecoder` 不可用——已装 HEVC 扩展的 Win11 上该 CLSID 并不存在于注册表（2026-11-29 实测）
2. NV12→RGB 用 `ID3D11VideoProcessor`（推荐，零 shader 代码）还是自写采样 shader，由实现者按 HDR 二期兼容性取舍
3. UI 语言：首版中文硬编码即可，若复用 Mac 的 `Localization.swift` 键值成本低则顺手支持 en/zh
4. 覆盖层样式、控件间距等视觉细节；窗口模式下窗口位置是否跨会话记忆
