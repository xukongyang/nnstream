#pragma once

#include "nnstream/protocol.hpp"
#include "nnstream/stats.hpp"
#include "nnstream/video_packetizer.hpp"

#include <winsock2.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace nn::client {

// What the client asks the host to stream.
struct SessionConfig {
    uint16_t width = 1920, height = 1080, fps = 30, fec_percent = 10;
    uint32_t bitrate_kbps = 30000;
    // Wire codec for the host's encoder. An older host ignores this and keeps sending HEVC; the
    // decoder then follows the codec tagged on each arriving frame.
    proto::CodecType codec = proto::CodecType::H264;
    bool use_virtual_display = false; // true → kConfigUseVirtualDisplay | kConfigExclusiveVirtualDisplay
    bool audio_enabled = true;
    // Run video/audio/input over the TCP control connection (ControlMsgType::MediaPacket)
    // instead of the UDP media port — for links that cannot carry UDP, e.g. an SSH tunnel.
    // Requires a host that announces kServerCapTcpMedia; otherwise Connect fails.
    bool use_tcp_media = false;
};

// Facts from the host's ServerHello. Valid after a successful Connect().
struct ServerInfo {
    uint16_t udp_port = 0;
    std::string gpu_name;
    bool has_virtual_display_driver = false;
    bool has_vigem_driver = false;
    bool tcp_media = false; // TCP media was negotiated and is in use for this connection
};

enum class ConnectError {
    kNone,
    kEmptyHost,
    kResolveFailed,
    kConnectFailed,
    kHandshakeTimeout,
    kVersionMismatch,
    kClosedByHost,
    kTcpMediaUnsupported,
};

// One reassembled encoded frame, exactly as the host produced it.
struct VideoFrame {
    uint32_t frame_id = 0;
    uint64_t capture_ts_us = 0;
    uint16_t frame_flags = 0; // proto::VideoFrameFlags
    uint16_t host_encode_10us = 0;
    proto::CodecType codec = proto::CodecType::Hevc8Bit;
    std::vector<uint8_t> data; // Annex B
};

struct SessionCallbacks {
    // Invoked on the UDP receive thread. Must return promptly (enqueue the frame); blocking here
    // drops packets.
    std::function<void(VideoFrame&&)> on_video_frame;
    // Invoked on the UDP receive thread; 48 kHz stereo PCM16, interleaved. The pointer refers to
    // the receive buffer and is only valid until the callback returns — copy what is needed.
    std::function<void(const int16_t* stereo_pcm, size_t frames)> on_audio;
    // Invoked at most once per connection when the host goes away, on the TCP receive thread or
    // the ping thread. Must not call Disconnect() from inside — tell the owner instead.
    std::function<void(std::wstring reason)> on_disconnected;
    // Clipboard text (UTF-8, ≤ kMaxClipboardBytes) from the host, on the TCP receive thread.
    std::function<void(const std::string&)> on_clipboard_text;
};

// One connection to an nnStream host: the TCP control channel, the UDP media channel and the
// threads that service them. Safe to call the Send* methods from any thread while connected.
class Session {
public:
    Session() = default;
    ~Session(); // Disconnect()

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // Blocks until the handshake completes or fails (at most ~8 s). On success the background
    // threads are running and StartStream has been sent. out_message carries Chinese text that
    // is ready to show to the user; it is empty on success.
    ConnectError Connect(const std::string& host, uint16_t control_port, uint16_t media_port,
                         const SessionConfig& cfg, SessionCallbacks callbacks, std::wstring& out_message);

    // Sends StopStream, stops the threads and closes the sockets. May be called from any thread
    // except from inside a callback. Idempotent.
    void Disconnect();

    bool IsConnected() const { return connected_.load(); }
    const ServerInfo& server_info() const { return server_info_; } // valid once connected
    // True when the last session ended because the host refused the request (ServerError, e.g.
    // an unsupported codec): auto-reconnect would just repeat the failure.
    bool lost_by_host_error() const { return lost_by_host_error_.load(); }

    void SendMouseAbs(uint16_t norm_x, uint16_t norm_y);
    void SendMouseButton(uint8_t button, bool pressed); // button: proto::MouseButtonId
    void SendMouseWheel(int16_t dx, int16_t dy);
    void SendKey(uint16_t scancode, uint16_t vk_code, bool pressed, bool extended);
    // Clipboard text (UTF-8) to the host's clipboard. Silently ignored above
    // nn::proto::kMaxClipboardBytes.
    void SendClipboardText(const std::string& utf8);
    void RequestIdr();

    // Feeds the FPS / bitrate / decode-time figures: call once per presented frame, with
    // decode_ms = how long that frame took to decode and host_encode_ms taken from VideoFrame.
    void RecordDecodedFrame(size_t frame_bytes, double decode_ms, double host_encode_ms);

    // The stream as this client sees it. Safe from any thread.
    nn::stats::StreamStatsSnapshot StatsSnapshot() const;

private:
    bool SendControl(proto::ControlMsgType type, const void* payload, uint32_t len);
    void SendUdp(proto::UdpPacketType type, const void* payload, uint16_t len);    void CloseSockets();
    void JoinThreads();
    void TcpRecvLoop();
    void UdpRecvLoop();
    void PingLoop();
    void AdaptBitrate();
    void HandleUdpDatagram(const uint8_t* data, size_t len);
    bool HandleControlMessage(uint16_t msg_type, const std::vector<uint8_t>& payload); // true = drop the link
    void OnConnectionLost(const std::wstring& reason);

    std::atomic<bool> running_{false};
    std::atomic<bool> use_tcp_{false}; // media travels inside the TCP control connection
    std::atomic<bool> connected_{false};
    SOCKET tcp_ = INVALID_SOCKET;
    SOCKET udp_ = INVALID_SOCKET;
    sockaddr_in server_udp_addr_{};
    std::mutex tcp_send_mutex_;
    std::atomic<uint32_t> input_seq_{1};
    std::atomic<uint32_t> ping_seq_{1};
    ServerInfo server_info_;
    SessionCallbacks callbacks_;
    std::thread tcp_thread_;
    std::thread udp_thread_;
    std::thread ping_thread_;

    // Adaptive bitrate. The user's setting is the ceiling; late frames (dropped by the
    // depacketizer) step it down, a clean stretch steps it back up. Ping thread only.
    SessionConfig session_cfg_;                    // the Connect() config, for UpdateConfig copies
    uint32_t bitrate_ceiling_kbps_ = 0;
    uint32_t current_bitrate_kbps_ = 0;
    uint64_t adapt_last_dropped_ = 0;
    int adapt_stable_checks_ = 0;
    int adapt_tick_ = 0;

    mutable std::mutex stats_mutex_;
    nn::stats::RollingStats stats_; // guarded by stats_mutex_
    nn::net::VideoDepacketizer depacketizer_{3}; // UDP receive thread only
    std::atomic<uint64_t> last_udp_rx_us_{0}; // liveness: last valid datagram from the host
    std::atomic<bool> lost_by_host_error_{false}; // set just before a ServerError-driven disconnect
};

// True for 127.x.x.x addresses and "localhost" (case-insensitive): connecting to the machine
// itself. Used to switch keyboard/mouse forwarding off, because the host's injected input would
// be picked up again by this same client and loop forever.
bool IsLoopbackHost(const std::string& host);


} // namespace nn::client
