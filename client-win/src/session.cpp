#include "session.hpp"
#include "log.hpp"
#include "messages.hpp"

#include <windows.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>

namespace nn::client {
namespace {

// The macOS client uses the same deadlines; see client-mac/.../NNStreamBridge.mm.
constexpr int kConnectTimeoutMs = 4000;
constexpr int kHandshakeTimeoutMs = 4000;
constexpr int kSendTimeoutMs = 4000;        // after the handshake: a control send never blocks forever
constexpr int kSocketBufferSize = 8 * 1024 * 1024; // room for 4K bursts at 200 Mbps
constexpr auto kPingInterval = std::chrono::milliseconds(500);
constexpr DWORD kPollTimeoutMs = 250; // receive loops re-check Stop() at least this often
constexpr uint32_t kMaxControlPayloadBytes = 4 * 1024 * 1024; // same cap as the host's own receiver
// The host answers every Ping and streams media continuously, so this much silence on UDP means
// it is gone — even though nothing ever closes the TCP socket from our side.
constexpr auto kHostSilenceTimeout = std::chrono::seconds(4);

uint64_t NowMicros() {
    using namespace std::chrono;
    return static_cast<uint64_t>(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}

std::wstring ToWide(const std::string& utf8) {
    if (utf8.empty()) return std::wstring();
    const int len = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(len > 0 ? len : 0), L'\0');
    if (len > 0) {
        MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), len);
    }
    return out;
}

std::wstring WsaDetail(int code) {
    return L"WSA " + std::to_wstring(code);
}

// First IPv4 result for a literal address or host name.
bool Resolve(const std::string& host, sockaddr_in& out) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* result = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &result) != 0 || result == nullptr) return false;
    std::memcpy(&out, result->ai_addr, sizeof(out));
    freeaddrinfo(result);
    return true;
}

proto::StreamConfig ToProtoConfig(const SessionConfig& c) {
    proto::StreamConfig cfg{};
    cfg.width = c.width;
    cfg.height = c.height;
    cfg.fps = c.fps;
    cfg.fec_percent = c.fec_percent;
    cfg.bitrate_kbps = c.bitrate_kbps;
    cfg.codec = static_cast<uint8_t>(c.codec);
    cfg.intra_refresh_frames = 30;
    cfg.flags = 0;
    // The host only switches to the virtual display when the exclusive bit is set too; without
    // it "use virtual display" retunes the physical monitor's mode instead.
    if (c.use_virtual_display) cfg.flags |= proto::kConfigUseVirtualDisplay | proto::kConfigExclusiveVirtualDisplay;
    if (c.audio_enabled) cfg.flags |= proto::kConfigAudioEnabled;
    // Deliberately never set: HDR, local cursor rendering and gamepad passthrough are out of
    // scope for this client, and the host must not think we handle them.
    return cfg;
}

bool SendAll(SOCKET s, const void* data, size_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
    size_t sent = 0;
    while (sent < len) {
        const int n = send(s, reinterpret_cast<const char*>(p + sent), static_cast<int>(len - sent), 0);
        if (n < 0) {
            if (WSAGetLastError() == WSAEINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool RecvAll(SOCKET s, void* data, size_t len, int* out_error) {
    auto* p = static_cast<uint8_t*>(data);
    size_t got = 0;
    while (got < len) {
        const int n = recv(s, reinterpret_cast<char*>(p + got), static_cast<int>(len - got), 0);
        if (n < 0) {
            const int error = WSAGetLastError();
            if (error == WSAEINTR) continue;
            if (out_error) *out_error = error;
            return false;
        }
        if (n == 0) {
            if (out_error) *out_error = 0; // orderly close by the peer
            return false;
        }
        got += static_cast<size_t>(n);
    }
    return true;
}

} // namespace

Session::~Session() {
    Disconnect();
}

ConnectError Session::Connect(const std::string& host, uint16_t control_port, uint16_t media_port,
                              const SessionConfig& cfg, SessionCallbacks callbacks, std::wstring& out_message) {
    Disconnect();
    out_message.clear();
    const std::wstring host_w = ToWide(host);

    const auto fail = [&](ConnectError error, const std::wstring& detail) {
        out_message = ConnectErrorText(error, host_w, detail);
        return error;
    };

    if (host.empty()) return fail(ConnectError::kEmptyHost, L"");

    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa); // reference-counted per process; harmless when already started

    sockaddr_in addr{};
    if (!Resolve(host, addr)) return fail(ConnectError::kResolveFailed, L"");
    addr.sin_port = htons(control_port);

    tcp_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (tcp_ == INVALID_SOCKET) return fail(ConnectError::kConnectFailed, L"无法创建套接字");

    // Connect under a deadline: non-blocking connect() + select(), so an unreachable host fails
    // in 4 s instead of the ~21 s Windows waits by default.
    u_long non_blocking = 1;
    ioctlsocket(tcp_, FIONBIO, &non_blocking);
    if (connect(tcp_, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        const int immediate = WSAGetLastError();
        if (immediate != WSAEWOULDBLOCK) {
            CloseSockets();
            return fail(ConnectError::kConnectFailed, WsaDetail(immediate));
        }
        fd_set write_fds;
        fd_set except_fds;
        FD_ZERO(&write_fds);
        FD_ZERO(&except_fds);
        FD_SET(tcp_, &write_fds);
        FD_SET(tcp_, &except_fds);
        timeval deadline{};
        deadline.tv_sec = kConnectTimeoutMs / 1000;
        const int ready = select(0, nullptr, &write_fds, &except_fds, &deadline);
        int so_error = 0;
        int so_len = sizeof(so_error);
        getsockopt(tcp_, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_error), &so_len);
        if (ready == 0) {
            CloseSockets();
            return fail(ConnectError::kConnectFailed, L"连接超时");
        }
        if (ready == SOCKET_ERROR || FD_ISSET(tcp_, &except_fds) != 0 || so_error != 0) {
            CloseSockets();
            return fail(ConnectError::kConnectFailed, WsaDetail(so_error != 0 ? so_error : WSAGetLastError()));
        }
    }
    non_blocking = 0;
    ioctlsocket(tcp_, FIONBIO, &non_blocking);
    const int nodelay = 1;
    setsockopt(tcp_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

    // Handshake guard. Windows measures SO_RCVTIMEO / SO_SNDTIMEO in milliseconds (a DWORD),
    // not the timeval the BSD-derived macOS client passes.
    const DWORD handshake_timeout_ms = kHandshakeTimeoutMs;
    setsockopt(tcp_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&handshake_timeout_ms),
               sizeof(handshake_timeout_ms));
    setsockopt(tcp_, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&handshake_timeout_ms),
               sizeof(handshake_timeout_ms));

    udp_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (udp_ == INVALID_SOCKET) {
        CloseSockets();
        return fail(ConnectError::kConnectFailed, L"无法创建套接字");
    }
    const int buffer_size = kSocketBufferSize;
    setsockopt(udp_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&buffer_size), sizeof(buffer_size));
    setsockopt(udp_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&buffer_size), sizeof(buffer_size));
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = INADDR_ANY;
    local.sin_port = 0; // ephemeral port; announced to the host in ClientHello
    if (bind(udp_, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) == SOCKET_ERROR) {
        CloseSockets();
        return fail(ConnectError::kConnectFailed, L"无法绑定本地端口");
    }
    int local_len = sizeof(local);
    getsockname(udp_, reinterpret_cast<sockaddr*>(&local), &local_len);
    const uint16_t local_udp_port = ntohs(local.sin_port);
    non_blocking = 1;
    ioctlsocket(udp_, FIONBIO, &non_blocking);
    server_udp_addr_ = addr;
    server_udp_addr_.sin_port = htons(media_port); // replaced by the host's answer below

    // Handshake: ClientHello -> ServerHello.
    proto::ClientHello hello{};
    hello.protocol_version = proto::kProtocolVersion;
    hello.client_udp_port = local_udp_port; // host byte order, exactly as the host reads it
    static constexpr char kClientName[] = "nnStream-Windows";
    std::memcpy(hello.client_name, kClientName, sizeof(kClientName)); // includes the NUL; rest stays zero
    // Announce the TCP-media ability: an old host ignores the bit and answers without it, which
    // is how the fallback to UDP keeps working.
    if (cfg.use_tcp_media) hello.capabilities |= proto::kClientCapTcpMedia;
    if (!SendControl(proto::ControlMsgType::ClientHello, &hello, sizeof(hello))) {
        CloseSockets();
        return fail(ConnectError::kConnectFailed, L"发送握手请求失败");
    }

    proto::ControlHeader header{};
    proto::ServerHello server_hello{};
    int recv_error = 0;
    if (!RecvAll(tcp_, &header, sizeof(header), &recv_error)) {
        CloseSockets();
        return fail(recv_error == WSAETIMEDOUT ? ConnectError::kHandshakeTimeout : ConnectError::kClosedByHost, L"");
    }
    const bool header_ok = header.magic == proto::kMagic &&
                           header.msg_type == static_cast<uint16_t>(proto::ControlMsgType::ServerHello) &&
                           header.payload_len == sizeof(server_hello);
    if (!header_ok) {
        CloseSockets();
        return fail(ConnectError::kVersionMismatch, L"");
    }
    if (!RecvAll(tcp_, &server_hello, sizeof(server_hello), &recv_error)) {
        CloseSockets();
        return fail(recv_error == WSAETIMEDOUT ? ConnectError::kHandshakeTimeout : ConnectError::kClosedByHost, L"");
    }
    if (server_hello.protocol_version != proto::kProtocolVersion) {
        CloseSockets();
        return fail(ConnectError::kVersionMismatch, L"");
    }
    const bool host_supports_tcp_media =
        (server_hello.capabilities & proto::kServerCapTcpMedia) != 0;
    if (cfg.use_tcp_media && !host_supports_tcp_media) {
        CloseSockets();
        return fail(ConnectError::kTcpMediaUnsupported, L"");
    }

    // Handshake done. The receive loop now polls with a short timeout instead of blocking
    // forever: on Windows shutdown() does not wake a recv() that is already blocked while the
    // peer still holds its end open, so Stop() would otherwise wait for the stack's 120 s
    // half-close timeout — or forever if the host lost power. Sends keep a finite deadline too.
    const DWORD poll_ms = kPollTimeoutMs;
    setsockopt(tcp_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&poll_ms), sizeof(poll_ms));
    const DWORD send_timeout_ms = kSendTimeoutMs;
    setsockopt(tcp_, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&send_timeout_ms), sizeof(send_timeout_ms));

    server_udp_addr_.sin_port = htons(server_hello.server_udp_port);
    server_info_.udp_port = server_hello.server_udp_port;
    server_info_.gpu_name.assign(server_hello.gpu_name,
                                 strnlen(server_hello.gpu_name, sizeof(server_hello.gpu_name)));
    server_info_.has_virtual_display_driver = server_hello.has_virtual_display_driver != 0;
    server_info_.has_vigem_driver = server_hello.has_vigem_driver != 0;
    use_tcp_ = cfg.use_tcp_media && host_supports_tcp_media;
    server_info_.tcp_media = use_tcp_.load();
    // Adaptive bitrate: start at the user's setting and never adapt past it.
    session_cfg_ = cfg;
    bitrate_ceiling_kbps_ = cfg.bitrate_kbps;
    current_bitrate_kbps_ = cfg.bitrate_kbps;
    adapt_last_dropped_ = 0;
    adapt_stable_checks_ = 0;
    adapt_tick_ = 0;
    callbacks_ = std::move(callbacks);
    depacketizer_.Reset();
    {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        stats_ = nn::stats::RollingStats{};
    }
    last_udp_rx_us_ = NowMicros();
    lost_by_host_error_ = false;
    connected_ = true;
    running_ = true;

    // Announce our UDP port right away so the host learns where to send media.
    proto::PingPacket ping{};
    ping.seq = ping_seq_++;
    ping.client_send_ts_us = NowMicros();
    SendUdp(proto::UdpPacketType::Ping, &ping, sizeof(ping));

    // StartStream is what makes the host begin encoding; UpdateConfig only retunes a stream that
    // is already running.
    const proto::StreamConfig stream = ToProtoConfig(cfg);
    if (!SendControl(proto::ControlMsgType::StartStream, &stream, sizeof(stream))) {
        running_ = false;
        connected_ = false;
        CloseSockets();
        callbacks_ = {};
        return fail(ConnectError::kClosedByHost, L"");
    }

    udp_thread_ = std::thread(&Session::UdpRecvLoop, this);
    tcp_thread_ = std::thread(&Session::TcpRecvLoop, this);
    ping_thread_ = std::thread(&Session::PingLoop, this);
    AppendLog("connected to host, threads running");
    return ConnectError::kNone;
}

void Session::Disconnect() {
    if (connected_.exchange(false)) {
        SendControl(proto::ControlMsgType::StopStream, nullptr, 0);
    }
    running_ = false;
    // shutdown() nudges the host's receive loop. The loops stop through their poll timeouts,
    // not through shutdown(): see the note in Connect(). Sockets are closed only once the loops
    // have exited, so a handle can never be reused underneath a loop that still holds it.
    if (tcp_ != INVALID_SOCKET) shutdown(tcp_, SD_BOTH);
    JoinThreads();
    CloseSockets();
    callbacks_ = {};
}

void Session::CloseSockets() {
    if (tcp_ != INVALID_SOCKET) {
        closesocket(tcp_);
        tcp_ = INVALID_SOCKET;
    }
    if (udp_ != INVALID_SOCKET) {
        closesocket(udp_);
        udp_ = INVALID_SOCKET;
    }
}

void Session::JoinThreads() {
    const auto self = std::this_thread::get_id();
    // Callbacks must not call Disconnect(); detaching instead of joining our own thread only
    // turns that misuse into a leak instead of a deadlock.
    const auto join_or_detach = [self](std::thread& thread) {
        if (!thread.joinable()) return;
        if (thread.get_id() == self) {
            thread.detach();
        } else {
            thread.join();
        }
    };
    join_or_detach(udp_thread_);
    join_or_detach(tcp_thread_);
    join_or_detach(ping_thread_);
}

void Session::TcpRecvLoop() {
    std::vector<uint8_t> rx;
    uint8_t chunk[4096];
    while (running_.load()) {
        const int n = recv(tcp_, reinterpret_cast<char*>(chunk), sizeof(chunk), 0);
        if (n == 0) {
            OnConnectionLost(L"与主机的连接已断开"); // the host closed its end
            return;
        }
        if (n < 0) {
            // recv() reports WSAETIMEDOUT every kPollTimeoutMs. That is only the loop's chance to
            // notice Stop(); whatever is half-assembled in `rx` is kept for the next read.
            if (WSAGetLastError() == WSAETIMEDOUT) continue;
            OnConnectionLost(L"与主机的连接已断开");
            return;
        }
        rx.insert(rx.end(), chunk, chunk + n);
        for (;;) {
            if (rx.size() < sizeof(proto::ControlHeader)) break;
            proto::ControlHeader header{};
            std::memcpy(&header, rx.data(), sizeof(header));
            if (header.magic != proto::kMagic || header.payload_len > kMaxControlPayloadBytes) {
                // Dump what actually arrived: the magic/payload values point straight at the
                // culprit (mis-framed host write, interleaved foreign stream, or corruption).
                char hexbuf[160];
                std::snprintf(hexbuf, sizeof(hexbuf),
                              "bad control frame: magic=0x%08X type=%u payload_len=%u rx_bytes=%zu head=",
                              static_cast<unsigned>(header.magic), static_cast<unsigned>(header.msg_type),
                              static_cast<unsigned>(header.payload_len), rx.size());
                std::string dump = hexbuf;
                const size_t dump_n = std::min<size_t>(rx.size(), 16);
                for (size_t i = 0; i < dump_n; ++i) {
                    char b[8];
                    std::snprintf(b, sizeof(b), "%02X ", rx[i]);
                    dump += b;
                }
                AppendLog(dump);
                // Something that is not an nnStream host, or a host that is misbehaving.
                OnConnectionLost(L"主机发来了无法识别的控制消息");
                return;
            }
            if (rx.size() < sizeof(header) + header.payload_len) break;
            const std::vector<uint8_t> payload(rx.begin() + sizeof(header),
                                               rx.begin() + sizeof(header) + header.payload_len);
            rx.erase(rx.begin(), rx.begin() + sizeof(header) + header.payload_len);
            // TCP media: the payload is a whole legacy UDP datagram; feed it through the same
            // decoder the UDP loop uses, so video/audio/ping handling stays in one place.
            if (static_cast<proto::ControlMsgType>(header.msg_type) == proto::ControlMsgType::MediaPacket) {
                HandleUdpDatagram(payload.data(), payload.size());
                continue;
            }
            if (HandleControlMessage(header.msg_type, payload)) return;
        }
    }
}

bool Session::HandleControlMessage(uint16_t msg_type, const std::vector<uint8_t>& payload) {
    if (static_cast<proto::ControlMsgType>(msg_type) == proto::ControlMsgType::ClipboardText) {
        // UTF-8 clipboard text from the host. Never bounced back by the host (anti-loop guard on
        // both ends), so forwarding to the callback is safe.
        if (callbacks_.on_clipboard_text && !payload.empty()) {
            callbacks_.on_clipboard_text(std::string(payload.begin(), payload.end()));
        }
        return false;
    }
    if (static_cast<proto::ControlMsgType>(msg_type) != proto::ControlMsgType::ServerError) {
        // CursorShapeUpdate (the cursor is visible in the video), GamepadRumble (no gamepad
        // passthrough here) and DisplayColorInfo (SDR only): read and ignored.
        return false;
    }
    // The host is telling us the stream cannot start (e.g. this GPU has no AV1 encoder).
    // Marking the loss host-error keeps the GUI from auto-reconnecting: the same request would
    // just fail again.
    std::wstring reason = L"主机报告了错误";
    if (!payload.empty()) reason += L"：" + ToWide(std::string(payload.begin(), payload.end()));
    lost_by_host_error_ = true;
    OnConnectionLost(reason);
    return true;
}

void Session::UdpRecvLoop() {
    // The socket is non-blocking, so the loop waits for readability before each recvfrom()
    // instead of spinning. The bounded wait is also what lets it notice Stop().
    std::vector<uint8_t> buf(2048);
    while (running_.load()) {
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(udp_, &read_fds);
        timeval timeout{};
        timeout.tv_usec = static_cast<long>(kPollTimeoutMs) * 1000;
        if (select(0, &read_fds, nullptr, nullptr, &timeout) <= 0) continue;
        for (;;) {
            const int n = recvfrom(udp_, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0, nullptr, nullptr);
            if (n <= 0) break; // WSAEWOULDBLOCK: drained for now
            HandleUdpDatagram(buf.data(), static_cast<size_t>(n));
        }
    }
}

void Session::HandleUdpDatagram(const uint8_t* data, size_t len) {
    if (len < sizeof(proto::UdpHeader)) return;
    proto::UdpHeader header{};
    std::memcpy(&header, data, sizeof(header));
    if (header.magic != proto::kMagic) return;
    const uint8_t* body = data + sizeof(header);
    // The host states the payload length exactly. A mismatch means the datagram was cut short
    // on the way, so nothing in it can be trusted: drop it rather than parse a partial header.
    if (header.payload_len != len - sizeof(header)) return;
    const size_t payload_len = header.payload_len;
    last_udp_rx_us_ = NowMicros();

    switch (static_cast<proto::UdpPacketType>(header.packet_type)) {
        case proto::UdpPacketType::VideoShard: {
            const nn::net::DepacketizerResult result = depacketizer_.PushDatagram(data, len);
            if (result.request_idr) {
                proto::VideoFeedbackPacket feedback{};
                feedback.last_complete_frame_id = depacketizer_.LastDeliveredFrameId();
                feedback.lost_frame_id = result.dropped_frame_id;
                feedback.request_idr = 1;
                SendUdp(proto::UdpPacketType::VideoFeedback, &feedback, sizeof(feedback));
            }
            if (result.frame_ready) {
                {
                    std::lock_guard<std::mutex> lock(stats_mutex_);
                    stats_.SetLossCounters(depacketizer_.FecRecoveredStripes(), depacketizer_.DroppedFrames());
                }
                if (callbacks_.on_video_frame) {
                    VideoFrame frame;
                    frame.frame_id = result.frame.frame_id;
                    frame.capture_ts_us = result.frame.capture_ts_us;
                    frame.frame_flags = result.frame.frame_flags;
                    frame.host_encode_10us = result.frame.host_encode_10us;
                    frame.codec = result.frame.codec;
                    frame.data = std::move(result.frame.data);
                    callbacks_.on_video_frame(std::move(frame));
                }
            }
            break;
        }
        case proto::UdpPacketType::AudioFrame: {
            if (payload_len < sizeof(proto::AudioPacketHeader)) return;
            proto::AudioPacketHeader audio{};
            std::memcpy(&audio, body, sizeof(audio));
            // The host always sends 48 kHz stereo PCM16 in 5 ms chunks; anything else is skipped.
            if (audio.format != 2 || audio.sample_rate != 48000 || audio.channels != 2) return;
            const size_t frames = (payload_len - sizeof(audio)) / (2 * sizeof(int16_t));
            if (frames > 0 && callbacks_.on_audio) {
                callbacks_.on_audio(reinterpret_cast<const int16_t*>(body + sizeof(audio)), frames);
            }
            break;
        }
        case proto::UdpPacketType::Pong: {
            if (payload_len < sizeof(proto::PingPacket)) return;
            proto::PingPacket pong{};
            std::memcpy(&pong, body, sizeof(pong));
            const uint64_t now = NowMicros();
            if (now >= pong.client_send_ts_us) {
                std::lock_guard<std::mutex> lock(stats_mutex_);
                stats_.RecordRtt(static_cast<double>(now - pong.client_send_ts_us) / 1000.0);
            }
            break;
        }
        default:
            return; // input echo, feedback, other clients' traffic, malformed packets
    }
}

void Session::PingLoop() {
    while (running_.load()) {
        std::this_thread::sleep_for(kPingInterval);
        if (!running_.load()) break;
        proto::PingPacket ping{};
        ping.seq = ping_seq_++;
        ping.client_send_ts_us = NowMicros();
        SendUdp(proto::UdpPacketType::Ping, &ping, sizeof(ping));

        // Adapt once every 2 s (4 ping ticks): slow enough to ignore transient jitter.
        if (++adapt_tick_ >= 4) {
            adapt_tick_ = 0;
            AdaptBitrate();
        }

        // Liveness. A lost host never closes the TCP connection, so without this check the
        // client would sit on a frozen picture forever.
        const uint64_t silence_us = NowMicros() - last_udp_rx_us_.load();
        if (silence_us > static_cast<uint64_t>(kHostSilenceTimeout.count()) * 1000000ULL) {
            OnConnectionLost(L"主机已无响应，网络可能已断开");
            return;
        }
    }
}

void Session::AdaptBitrate() {
    // The user's setting is the ceiling; nothing to do when the link is already at the floor.
    if (bitrate_ceiling_kbps_ == 0) return;
    constexpr uint32_t kFloorKbps = 10000;

    const auto snapshot = StatsSnapshot();
    uint32_t target = current_bitrate_kbps_;
    if (snapshot.dropped_frames > adapt_last_dropped_) {
        // Frames arrived too late to be assembled — the link cannot carry the current rate.
        // Step down hard; recovery is deliberately slower than the fall.
        target = target > kFloorKbps ? std::max(kFloorKbps, target - target / 7) : kFloorKbps;
        adapt_stable_checks_ = 0;
    } else if (current_bitrate_kbps_ < bitrate_ceiling_kbps_ && ++adapt_stable_checks_ >= 3) {
        // ~6 s without drops: creep back up 10% at a time.
        target = std::min(bitrate_ceiling_kbps_, current_bitrate_kbps_ + current_bitrate_kbps_ / 10);
        adapt_stable_checks_ = 0;
    }
    adapt_last_dropped_ = snapshot.dropped_frames;

    if (target != current_bitrate_kbps_) {
        current_bitrate_kbps_ = target;
        proto::StreamConfig stream = ToProtoConfig(session_cfg_);
        stream.bitrate_kbps = target;
        SendControl(proto::ControlMsgType::UpdateConfig, &stream, sizeof(stream));
        AppendLog("adaptive bitrate -> " + std::to_string(target) + " kbps");
    }
}

void Session::SendClipboardText(const std::string& utf8) {
    if (utf8.size() > nn::proto::kMaxClipboardBytes) return;
    SendControl(nn::proto::ControlMsgType::ClipboardText, utf8.data(), static_cast<uint32_t>(utf8.size()));
}

void Session::OnConnectionLost(const std::wstring& reason) {
    // connected_ doubles as the "already reported" flag, so the callback fires exactly once per
    // connection — and not at all when the owner hung up first.
    if (!connected_.exchange(false)) return;
    running_ = false; // stops the other loops; the owner's Disconnect() closes the sockets
    {
        std::string narrow = "session lost: ";
        for (wchar_t c : reason) narrow += c < 128 ? static_cast<char>(c) : '?';
        AppendLog(narrow);
    }
    if (callbacks_.on_disconnected) callbacks_.on_disconnected(reason);
}

bool Session::SendControl(proto::ControlMsgType type, const void* payload, uint32_t len) {
    std::lock_guard<std::mutex> lock(tcp_send_mutex_);
    if (tcp_ == INVALID_SOCKET) return false;
    proto::ControlHeader header{};
    header.magic = proto::kMagic;
    header.msg_type = static_cast<uint16_t>(type);
    header.payload_len = len;
    if (!SendAll(tcp_, &header, sizeof(header))) return false;
    if (len > 0 && payload != nullptr) return SendAll(tcp_, payload, len);
    return true;
}

void Session::SendUdp(proto::UdpPacketType type, const void* payload, uint16_t len) {
    if (!running_.load() || udp_ == INVALID_SOCKET) return;
    uint8_t buf[sizeof(proto::UdpHeader) + 256];
    if (len > 256) return;
    proto::UdpHeader header{};
    header.magic = proto::kMagic;
    header.packet_type = static_cast<uint8_t>(type);
    header.payload_len = len;
    std::memcpy(buf, &header, sizeof(header));
    if (len > 0 && payload != nullptr) std::memcpy(buf + sizeof(header), payload, len);
    if (use_tcp_.load()) {
        // TCP media: the whole legacy datagram travels as one MediaPacket control message.
        SendControl(proto::ControlMsgType::MediaPacket, buf, static_cast<uint32_t>(sizeof(header) + len));
        return;
    }
    // Best effort: the socket is non-blocking, so a full send buffer drops the datagram rather
    // than stalling the caller. Input is "latest state wins", so a drop is harmless.
    sendto(udp_, reinterpret_cast<const char*>(buf), static_cast<int>(sizeof(header) + len), 0,
           reinterpret_cast<const sockaddr*>(&server_udp_addr_), sizeof(server_udp_addr_));
}

void Session::SendMouseAbs(uint16_t norm_x, uint16_t norm_y) {
    proto::MouseMoveAbsPacket packet{};
    packet.seq = input_seq_++;
    packet.norm_x = norm_x;
    packet.norm_y = norm_y;
    SendUdp(proto::UdpPacketType::MouseMoveAbs, &packet, sizeof(packet));
}

void Session::SendMouseButton(uint8_t button, bool pressed) {
    proto::MouseButtonPacket packet{};
    packet.seq = input_seq_++;
    packet.button = button;
    packet.pressed = pressed ? 1 : 0;
    SendUdp(proto::UdpPacketType::MouseButton, &packet, sizeof(packet));
}

void Session::SendMouseWheel(int16_t dx, int16_t dy) {
    proto::MouseWheelPacket packet{};
    packet.seq = input_seq_++;
    packet.delta_x = dx;
    packet.delta_y = dy;
    SendUdp(proto::UdpPacketType::MouseWheel, &packet, sizeof(packet));
}

void Session::SendKey(uint16_t scancode, uint16_t vk_code, bool pressed, bool extended) {
    proto::KeyEventPacket packet{};
    packet.seq = input_seq_++;
    packet.scancode = scancode;
    packet.vk_code = vk_code;
    packet.pressed = pressed ? 1 : 0;
    packet.extended = extended ? 1 : 0;
    SendUdp(proto::UdpPacketType::KeyEvent, &packet, sizeof(packet));
}

void Session::RequestIdr() {
    SendControl(proto::ControlMsgType::RequestIdr, nullptr, 0);
}

void Session::RecordDecodedFrame(size_t frame_bytes, double decode_ms, double host_encode_ms) {
    std::lock_guard<std::mutex> lock(stats_mutex_);
    stats_.RecordFrame(NowMicros(), frame_bytes, decode_ms, host_encode_ms);
}

nn::stats::StreamStatsSnapshot Session::StatsSnapshot() const {
    std::lock_guard<std::mutex> lock(stats_mutex_);
    return stats_.Snapshot(NowMicros());
}

bool IsLoopbackHost(const std::string& host) {
    if (host.empty()) return false;
    std::string lowered = host;
    for (char& c : lowered) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (lowered == "localhost") return true;
    in_addr addr{};
    if (inet_pton(AF_INET, host.c_str(), &addr) != 1) return false; // rejects "1.127.0.1" style typos
    return (ntohl(addr.s_addr) >> 24) == 127;
}

} // namespace nn::client
