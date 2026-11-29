#pragma once

#include "nnstream/protocol.hpp"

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
    uint16_t width = 1920, height = 1080, fps = 60, fec_percent = 10;
    uint32_t bitrate_kbps = 30000;
    bool use_virtual_display = false; // true → kConfigUseVirtualDisplay | kConfigExclusiveVirtualDisplay
    bool audio_enabled = true;
};

// Facts from the host's ServerHello. Valid after a successful Connect().
struct ServerInfo {
    uint16_t udp_port = 0;
    std::string gpu_name;
    bool has_virtual_display_driver = false;
    bool has_vigem_driver = false;
};

enum class ConnectError {
    kNone,
    kEmptyHost,
    kResolveFailed,
    kConnectFailed,
    kHandshakeTimeout,
    kVersionMismatch,
    kClosedByHost,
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
    // Invoked on the UDP receive thread; 48 kHz stereo PCM16, interleaved.
    std::function<void(const int16_t* stereo_pcm, size_t frames)> on_audio;
    // Invoked on the TCP receive thread. Must not call Disconnect() — post a message instead.
    std::function<void(std::wstring reason)> on_disconnected;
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

    void SendMouseAbs(uint16_t norm_x, uint16_t norm_y);
    void SendMouseButton(uint8_t button, bool pressed); // button: proto::MouseButtonId
    void SendMouseWheel(int16_t dx, int16_t dy);
    void SendKey(uint16_t scancode, uint16_t vk_code, bool pressed, bool extended);
    void RequestIdr();

private:
    bool SendControl(proto::ControlMsgType type, const void* payload, uint32_t len);
    void SendUdp(proto::UdpPacketType type, const void* payload, uint16_t len);
    void CloseSockets();
    void JoinThreads();
    void TcpRecvLoop();
    void UdpRecvLoop();
    void PingLoop();

    std::atomic<bool> running_{false};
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
};

// True for 127.x.x.x addresses and "localhost" (case-insensitive): connecting to the machine
// itself. Used to switch keyboard/mouse forwarding off, because the host's injected input would
// be picked up again by this same client and loop forever.
bool IsLoopbackHost(const std::string& host);

} // namespace nn::client
