#pragma once

#include <cstddef>
#include <cstdint>

namespace nn::proto {

inline constexpr uint32_t kMagic = 0x4E4E5331u; // "NNS1"
inline constexpr uint16_t kProtocolVersion = 1;
inline constexpr uint16_t kDefaultControlPort = 48990;
inline constexpr uint16_t kDefaultMediaPort = 48991;

// Conservative MTU payload to guarantee zero IP fragmentation on standard 1500B LAN Ethernet.
inline constexpr uint16_t kMaxUdpDatagramSize = 1440;
inline constexpr uint16_t kVideoShardPayloadSize = 1360;

enum class CodecType : uint8_t {
    Hevc8Bit = 1,
    Hevc10BitHdr = 2,
    H264 = 3,   // AVC High profile: lowest decode requirements (built into every Windows)
    Av1 = 4,    // AV1 Main profile 8-bit: needs AV1-capable encoders (RTX 40 / Arc / RDNA2+) and the AV1 codec on the client
};

// ClientHello::capabilities bits. Unknown bits must be ignored by the peer, so adding a bit is
// always backward compatible: an old peer sees 0/unknown and keeps the legacy behaviour.
enum ClientCapabilities : uint32_t {
    // Client can receive video/audio and send input over the TCP control connection
    // (ControlMsgType::MediaPacket) instead of the UDP media port.
    kClientCapTcpMedia = 1u << 0,
};

enum class ControlMsgType : uint16_t {
    ClientHello = 1,
    ServerHello = 2,
    StartStream = 3,
    StopStream = 4,
    UpdateConfig = 5,
    RequestIdr = 6,
    CursorShapeUpdate = 7,
    GamepadRumble = 8,
    ServerError = 9,
    DisplayColorInfo = 10,
    // Payload is a whole legacy UDP media packet (UdpHeader + body). Used when the peers agree
    // on TCP media (ClientHello/ServerHello capabilities): everything that would have been one
    // UDP datagram travels as one control message instead, so no media-specific framing is
    // needed on the TCP stream. Peers that predate this just ignore the unknown type.
    MediaPacket = 11,
    // Payload is UTF-8 text (truncated to kMaxClipboardBytes): a clipboard text change from the
    // peer. Bidirectional; peers that predate this ignore the unknown type.
    ClipboardText = 12,
};

// Clipboard sync: text payload cap. Larger clipboard contents are dropped (a remote-control
// session rarely needs to mirror multi-megabyte pastes; keeps one bad peer from flooding).
inline constexpr uint32_t kMaxClipboardBytes = 1 * 1024 * 1024;

enum class UdpPacketType : uint8_t {
    VideoShard = 1,
    AudioFrame = 2,
    MouseMoveAbs = 3,
    MouseMoveRel = 4,
    MouseButton = 5,
    MouseWheel = 6,
    KeyEvent = 7,
    GamepadState = 8,
    Ping = 9,
    Pong = 10,
    VideoFeedback = 11,
};

enum VideoFrameFlags : uint16_t {
    kVideoFlagNone = 0,
    kVideoFlagIdr = 1u << 0,
    kVideoFlagHdr10 = 1u << 1,
    kVideoFlagEndOfStream = 1u << 2,
};

enum StreamConfigFlags : uint32_t {
    kConfigNone = 0,
    kConfigHdrEnabled = 1u << 0,
    kConfigUseVirtualDisplay = 1u << 1,
    kConfigExclusiveVirtualDisplay = 1u << 2, // Disable dummy plug & force virtual display primary
    kConfigLocalCursorEnabled = 1u << 3,      // Hide cursor in video, render locally on macOS
    kConfigAudioEnabled = 1u << 4,
    kConfigGamepadEnabled = 1u << 5,
};

enum MouseButtonId : uint8_t {
    kMouseLeft = 1,
    kMouseRight = 2,
    kMouseMiddle = 3,
    kMouseX1 = 4,
    kMouseX2 = 5,
};

// Standard XInput / Xbox 360 bitmask layout (matches ViGEmBus XUSB_REPORT::wButtons)
enum GamepadButtons : uint16_t {
    kPadDpadUp = 0x0001,
    kPadDpadDown = 0x0002,
    kPadDpadLeft = 0x0004,
    kPadDpadRight = 0x0008,
    kPadStart = 0x0010,
    kPadBack = 0x0020,
    kPadLeftThumb = 0x0040,
    kPadRightThumb = 0x0080,
    kPadLeftShoulder = 0x0100,
    kPadRightShoulder = 0x0200,
    kPadGuide = 0x0400,
    kPadA = 0x1000,
    kPadB = 0x2000,
    kPadX = 0x4000,
    kPadY = 0x8000,
};

#if defined(_MSC_VER)
#define NN_PACKED_BEGIN __pragma(pack(push, 1))
#define NN_PACKED_END __pragma(pack(pop))
#else
#define NN_PACKED_BEGIN
#define NN_PACKED_END
#endif

NN_PACKED_BEGIN

struct
#if !defined(_MSC_VER)
    __attribute__((packed))
#endif
    ControlHeader {
    uint32_t magic = kMagic;
    uint16_t msg_type = 0;
    uint16_t flags = 0;
    uint32_t payload_len = 0;
};

struct
#if !defined(_MSC_VER)
    __attribute__((packed))
#endif
    ClientHello {
    uint16_t protocol_version = kProtocolVersion;
    uint16_t client_udp_port = kDefaultMediaPort;
    uint32_t capabilities = 0;
    char client_name[32]{};
};

struct
#if !defined(_MSC_VER)
    __attribute__((packed))
#endif
    ServerHello {
    uint16_t protocol_version = kProtocolVersion;
    uint16_t server_udp_port = kDefaultMediaPort;
    uint32_t capabilities = 0;
    uint8_t has_virtual_display_driver = 0;
    uint8_t has_vigem_driver = 0;
    uint16_t reserved = 0;
    char gpu_name[64]{};
};

// ServerHello::capabilities bits (echoed per request).
enum ServerCapabilities : uint32_t {
    // Host can send/receive media over the TCP control connection when the client asked for it.
    kServerCapTcpMedia = 1u << 0,
};

struct
#if !defined(_MSC_VER)
    __attribute__((packed))
#endif
    StreamConfig {
    uint16_t width = 3840;
    uint16_t height = 2160;
    uint16_t fps = 120;
    uint16_t fec_percent = 10;       // 0..25% FEC parity ratio
    uint32_t bitrate_kbps = 200000;  // 200 Mbps default, configurable 10..300 Mbps
    uint8_t codec = static_cast<uint8_t>(CodecType::Hevc10BitHdr);
    uint8_t intra_refresh_frames = 30;
    uint16_t reserved = 0;
    uint32_t flags = kConfigHdrEnabled | kConfigUseVirtualDisplay |
                     kConfigExclusiveVirtualDisplay | kConfigLocalCursorEnabled |
                     kConfigAudioEnabled | kConfigGamepadEnabled;
};

// Followed immediately by width * height * 4 bytes of BGRA cursor pixels (when visible && has_bitmap).
struct
#if !defined(_MSC_VER)
    __attribute__((packed))
#endif
    CursorShapeHeader {
    uint8_t visible = 1;
    uint8_t has_bitmap = 0;
    uint16_t width = 0;
    uint16_t height = 0;
    int16_t hotspot_x = 0;
    int16_t hotspot_y = 0;
    uint16_t reserved = 0;
};

struct
#if !defined(_MSC_VER)
    __attribute__((packed))
#endif
    GamepadRumble {
    uint8_t controller_index = 0;
    uint8_t large_motor = 0; // Low-frequency rumble (0..255)
    uint8_t small_motor = 0; // High-frequency rumble (0..255)
    uint8_t reserved = 0;
};

struct
#if !defined(_MSC_VER)
    __attribute__((packed))
#endif
    DisplayColorInfo {
    uint16_t sdr_white_nits = 80;       // Windows SDR content brightness in nits (e.g. 80..480)
    uint16_t max_luminance_nits = 1000; // Peak HDR luminance of virtual display
    uint8_t hdr_active = 0;
    uint8_t reserved[3]{};
};

// Common 8-byte UDP framing header
struct
#if !defined(_MSC_VER)
    __attribute__((packed))
#endif
    UdpHeader {
    uint32_t magic = kMagic;
    uint8_t packet_type = 0;
    uint8_t flags = 0;
    uint16_t payload_len = 0;
};

// Video shard header placed directly after UdpHeader.
// A video frame is partitioned into [0..stripe_count-1] FEC stripes.
// Each stripe has data_shards payload shards and parity_shards RS parity shards.
struct
#if !defined(_MSC_VER)
    __attribute__((packed))
#endif
    VideoPacketHeader {
    uint32_t frame_id = 0;
    uint32_t frame_byte_size = 0;
    uint64_t capture_ts_us = 0;
    uint16_t frame_flags = 0;
    uint16_t shard_bytes = 0; // Exact payload size of all shards in this stripe
    uint8_t stripe_idx = 0;
    uint8_t stripe_count = 0;
    uint8_t shard_idx = 0;    // [0..data_shards-1] = data, [data_shards..data+parity-1] = parity
    uint8_t data_shards = 0;
    uint8_t parity_shards = 0;
    uint8_t codec = static_cast<uint8_t>(CodecType::Hevc10BitHdr);
    uint16_t host_encode_10us = 0; // Host capture+encode duration in units of 10 microseconds (0.01ms)
};

struct
#if !defined(_MSC_VER)
    __attribute__((packed))
#endif
    AudioPacketHeader {
    uint32_t seq = 0;
    uint64_t timestamp_us = 0;
    uint16_t sample_rate = 48000;
    uint8_t channels = 2;
    uint8_t format = 1; // 1 = Opus, 2 = PCM16
};

struct
#if !defined(_MSC_VER)
    __attribute__((packed))
#endif
    MouseMoveAbsPacket {
    uint32_t seq = 0;
    uint16_t norm_x = 0; // 0..65535 mapped onto active stream display
    uint16_t norm_y = 0;
};

struct
#if !defined(_MSC_VER)
    __attribute__((packed))
#endif
    MouseMoveRelPacket {
    uint32_t seq = 0;
    int16_t dx = 0; // Raw unaccelerated delta X
    int16_t dy = 0; // Raw unaccelerated delta Y
};

struct
#if !defined(_MSC_VER)
    __attribute__((packed))
#endif
    MouseButtonPacket {
    uint32_t seq = 0;
    uint8_t button = 0;  // MouseButtonId
    uint8_t pressed = 0; // 1=down, 0=up
    uint16_t reserved = 0;
};

struct
#if !defined(_MSC_VER)
    __attribute__((packed))
#endif
    MouseWheelPacket {
    uint32_t seq = 0;
    int16_t delta_x = 0; // Standard wheel notch = 120
    int16_t delta_y = 0;
};

struct
#if !defined(_MSC_VER)
    __attribute__((packed))
#endif
    KeyEventPacket {
    uint32_t seq = 0;
    uint16_t scancode = 0; // Windows PS/2 Set-1 scancode
    uint16_t vk_code = 0;  // Fallback Windows VK code
    uint8_t pressed = 0;   // 1=down, 0=up
    uint8_t extended = 0;  // 1 if KEYEVENTF_EXTENDEDKEY
    uint16_t reserved = 0;
};

struct
#if !defined(_MSC_VER)
    __attribute__((packed))
#endif
    GamepadStatePacket {
    uint32_t seq = 0;
    uint8_t controller_index = 0;
    uint8_t left_trigger = 0;
    uint8_t right_trigger = 0;
    uint8_t reserved = 0;
    uint16_t buttons = 0; // GamepadButtons bitmask
    int16_t thumb_lx = 0; // -32768..32767
    int16_t thumb_ly = 0;
    int16_t thumb_rx = 0;
    int16_t thumb_ry = 0;
};

struct
#if !defined(_MSC_VER)
    __attribute__((packed))
#endif
    PingPacket {
    uint32_t seq = 0;
    uint64_t client_send_ts_us = 0;
    uint64_t server_recv_ts_us = 0;
};

struct
#if !defined(_MSC_VER)
    __attribute__((packed))
#endif
    VideoFeedbackPacket {
    uint32_t last_complete_frame_id = 0;
    uint32_t lost_frame_id = 0;
    uint8_t request_idr = 0;
    uint8_t reserved[3]{};
};

NN_PACKED_END

static_assert(sizeof(ControlHeader) == 12);
static_assert(sizeof(ClientHello) == 40);
static_assert(sizeof(ServerHello) == 76);
static_assert(sizeof(StreamConfig) == 20);
static_assert(sizeof(CursorShapeHeader) == 12);
static_assert(sizeof(GamepadRumble) == 4);
static_assert(sizeof(DisplayColorInfo) == 8);
static_assert(sizeof(UdpHeader) == 8);
static_assert(sizeof(VideoPacketHeader) == 28);
static_assert(sizeof(AudioPacketHeader) == 16);
static_assert(sizeof(MouseMoveAbsPacket) == 8);
static_assert(sizeof(MouseMoveRelPacket) == 8);
static_assert(sizeof(MouseButtonPacket) == 8);
static_assert(sizeof(MouseWheelPacket) == 8);
static_assert(sizeof(KeyEventPacket) == 12);
static_assert(sizeof(GamepadStatePacket) == 18);
static_assert(sizeof(PingPacket) == 20);
static_assert(sizeof(VideoFeedbackPacket) == 12);

static_assert(sizeof(UdpHeader) + sizeof(VideoPacketHeader) + kVideoShardPayloadSize <= kMaxUdpDatagramSize);

} // namespace nn::proto
