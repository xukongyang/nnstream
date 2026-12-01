#include "net_server.hpp"
#include "host_ipc.hpp"

#include <chrono>
#include <cstring>
#include <iostream>

#include <avrt.h>
#include <iphlpapi.h>
#include <netioapi.h>

namespace nn::win {

namespace {

uint64_t NowMicros() {
    using namespace std::chrono;
    return static_cast<uint64_t>(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}

} // namespace

NetServer::NetServer() {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
}

NetServer::~NetServer() {
    Stop();
    WSACleanup();
}

bool NetServer::Start(uint16_t control_port,
                      uint16_t media_port,
                      const nn::proto::ServerHello& server_hello,
                      ServerCallbacks callbacks,
                      std::string& out_error) {
    Stop();
    server_hello_ = server_hello;
    callbacks_ = std::move(callbacks);

    // 1. Create TCP control listener (TCP_NODELAY enabled).
    tcp_listen_sock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (tcp_listen_sock_ == INVALID_SOCKET) {
        out_error = "Failed to create TCP socket";
        return false;
    }
    int reuse = 1;
    setsockopt(tcp_listen_sock_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    sockaddr_in tcp_addr{};
    tcp_addr.sin_family = AF_INET;
    tcp_addr.sin_addr.s_addr = INADDR_ANY;
    tcp_addr.sin_port = htons(control_port);
    if (bind(tcp_listen_sock_, reinterpret_cast<sockaddr*>(&tcp_addr), sizeof(tcp_addr)) == SOCKET_ERROR ||
        listen(tcp_listen_sock_, 2) == SOCKET_ERROR) {
        out_error = "Failed to bind/listen TCP control port";
        return false;
    }

    // 2. Create high-throughput UDP socket (8MB buffers for 200Mbps 4K bursts).
    udp_sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (udp_sock_ == INVALID_SOCKET) {
        out_error = "Failed to create UDP socket";
        return false;
    }
    int buf_size = 8 * 1024 * 1024;
    setsockopt(udp_sock_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&buf_size), sizeof(buf_size));
    setsockopt(udp_sock_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&buf_size), sizeof(buf_size));

    sockaddr_in udp_addr{};
    udp_addr.sin_family = AF_INET;
    udp_addr.sin_addr.s_addr = INADDR_ANY;
    udp_addr.sin_port = htons(media_port);
    if (bind(udp_sock_, reinterpret_cast<sockaddr*>(&udp_addr), sizeof(udp_addr)) == SOCKET_ERROR) {
        out_error = "Failed to bind UDP media port";
        return false;
    }

    running_ = true;
    tcp_thread_ = std::thread(&NetServer::TcpAcceptLoop, this);
    udp_thread_ = std::thread(&NetServer::UdpRecvLoop, this);
    return true;
}

void NetServer::Stop() {
    running_ = false;
    client_connected_ = false;

    if (tcp_client_sock_ != INVALID_SOCKET) {
        closesocket(tcp_client_sock_);
        tcp_client_sock_ = INVALID_SOCKET;
    }
    if (tcp_listen_sock_ != INVALID_SOCKET) {
        closesocket(tcp_listen_sock_);
        tcp_listen_sock_ = INVALID_SOCKET;
    }
    if (udp_sock_ != INVALID_SOCKET) {
        closesocket(udp_sock_);
        udp_sock_ = INVALID_SOCKET;
    }

    if (tcp_thread_.joinable()) tcp_thread_.join();
    if (udp_thread_.joinable()) udp_thread_.join();
}

bool NetServer::RecvAll(SOCKET sock, void* buf, size_t len) {
    auto* p = static_cast<char*>(buf);
    size_t got = 0;
    while (got < len) {
        int r = recv(sock, p + got, static_cast<int>(len - got), 0);
        if (r <= 0) return false;
        got += static_cast<size_t>(r);
    }
    return true;
}

bool NetServer::SendAll(SOCKET sock, const void* buf, size_t len) {
    const auto* p = static_cast<const char*>(buf);
    size_t sent = 0;
    while (sent < len) {
        int s = send(sock, p + sent, static_cast<int>(len - sent), 0);
        if (s <= 0) return false;
        sent += static_cast<size_t>(s);
    }
    return true;
}

bool NetServer::SendControlMessage(nn::proto::ControlMsgType type, const void* payload, uint32_t payload_len) {
    std::lock_guard<std::mutex> lock(tcp_send_mutex_);
    if (tcp_client_sock_ == INVALID_SOCKET) {
        return false;
    }
    nn::proto::ControlHeader hdr{};
    hdr.magic = nn::proto::kMagic;
    hdr.msg_type = static_cast<uint16_t>(type);
    hdr.payload_len = payload_len;
    if (!SendAll(tcp_client_sock_, &hdr, sizeof(hdr))) {
        return false;
    }
    if (payload_len > 0 && payload) {
        return SendAll(tcp_client_sock_, payload, payload_len);
    }
    return true;
}

bool NetServer::SendCursorShape(const nn::proto::CursorShapeHeader& hdr,
                                const std::vector<uint8_t>& bgra_pixels) {
    std::vector<uint8_t> buf(sizeof(hdr) + bgra_pixels.size());
    std::memcpy(buf.data(), &hdr, sizeof(hdr));
    if (!bgra_pixels.empty()) {
        std::memcpy(buf.data() + sizeof(hdr), bgra_pixels.data(), bgra_pixels.size());
    }
    return SendControlMessage(nn::proto::ControlMsgType::CursorShapeUpdate,
                              buf.data(),
                              static_cast<uint32_t>(buf.size()));
}

bool NetServer::SendGamepadRumble(const nn::proto::GamepadRumble& rumble) {
    return SendControlMessage(nn::proto::ControlMsgType::GamepadRumble, &rumble, sizeof(rumble));
}

bool NetServer::SendDisplayColorInfo(const nn::proto::DisplayColorInfo& info) {
    return SendControlMessage(nn::proto::ControlMsgType::DisplayColorInfo, &info, sizeof(info));
}

bool NetServer::SendUdpToClient(const uint8_t* data, size_t len) {
    {
        std::lock_guard<std::mutex> lock(client_udp_mutex_);
        if (tcp_media_) {
            // TCP media: wrap the legacy datagram in a MediaPacket control message. SendControl
            // Message takes the tcp_send_mutex, so video/audio senders stay serialized.
            return SendControlMessage(nn::proto::ControlMsgType::MediaPacket, data,
                                      static_cast<uint32_t>(len));
        }
        if (!has_client_udp_addr_) return false;
    }
    sockaddr_in dst{};
    {
        std::lock_guard<std::mutex> lock(client_udp_mutex_);
        dst = client_udp_addr_;
    }
    int sent = sendto(udp_sock_,
                      reinterpret_cast<const char*>(data),
                      static_cast<int>(len),
                      0,
                      reinterpret_cast<const sockaddr*>(&dst),
                      sizeof(dst));
    return sent == static_cast<int>(len);
}

// Shared by the UDP receive loop and TCP-media mode: one place decides what a legacy datagram
// means (input injection, ping→pong, video feedback).
void NetServer::DispatchUdpDatagram(const uint8_t* data, size_t len) {
    if (len < sizeof(nn::proto::UdpHeader)) return;
    nn::proto::UdpHeader uh{};
    std::memcpy(&uh, data, sizeof(uh));
    if (uh.magic != nn::proto::kMagic) return;
    const uint8_t* body = data + sizeof(uh);
    const size_t body_len = len - sizeof(uh);
    const auto dispatch = [&](nn::proto::UdpPacketType type, const uint8_t* p, size_t n) {
        switch (type) {
            case nn::proto::UdpPacketType::MouseMoveAbs:
                if (n == sizeof(nn::proto::MouseMoveAbsPacket) && callbacks_.on_mouse_abs) {
                    nn::proto::MouseMoveAbsPacket pkt{};
                    std::memcpy(&pkt, p, sizeof(pkt));
                    callbacks_.on_mouse_abs(pkt);
                }
                break;
            case nn::proto::UdpPacketType::MouseMoveRel:
                if (n == sizeof(nn::proto::MouseMoveRelPacket) && callbacks_.on_mouse_rel) {
                    nn::proto::MouseMoveRelPacket pkt{};
                    std::memcpy(&pkt, p, sizeof(pkt));
                    callbacks_.on_mouse_rel(pkt);
                }
                break;
            case nn::proto::UdpPacketType::MouseButton:
                if (n == sizeof(nn::proto::MouseButtonPacket) && callbacks_.on_mouse_btn) {
                    nn::proto::MouseButtonPacket pkt{};
                    std::memcpy(&pkt, p, sizeof(pkt));
                    callbacks_.on_mouse_btn(pkt);
                }
                break;
            case nn::proto::UdpPacketType::MouseWheel:
                if (n == sizeof(nn::proto::MouseWheelPacket) && callbacks_.on_mouse_wheel) {
                    nn::proto::MouseWheelPacket pkt{};
                    std::memcpy(&pkt, p, sizeof(pkt));
                    callbacks_.on_mouse_wheel(pkt);
                }
                break;
            case nn::proto::UdpPacketType::KeyEvent:
                if (n == sizeof(nn::proto::KeyEventPacket) && callbacks_.on_key) {
                    nn::proto::KeyEventPacket pkt{};
                    std::memcpy(&pkt, p, sizeof(pkt));
                    callbacks_.on_key(pkt);
                }
                break;
            case nn::proto::UdpPacketType::GamepadState:
                if (n == sizeof(nn::proto::GamepadStatePacket) && callbacks_.on_gamepad) {
                    nn::proto::GamepadStatePacket pkt{};
                    std::memcpy(&pkt, p, sizeof(pkt));
                    callbacks_.on_gamepad(pkt);
                }
                break;
            case nn::proto::UdpPacketType::VideoFeedback:
                if (n == sizeof(nn::proto::VideoFeedbackPacket) && callbacks_.on_request_idr) {
                    nn::proto::VideoFeedbackPacket pkt{};
                    std::memcpy(&pkt, p, sizeof(pkt));
                    if (pkt.request_idr) callbacks_.on_request_idr();
                }
                break;
            case nn::proto::UdpPacketType::Ping: {
                if (n != sizeof(nn::proto::PingPacket)) break;
                uint8_t pong_buf[sizeof(nn::proto::UdpHeader) + sizeof(nn::proto::PingPacket)];
                nn::proto::UdpHeader ph = uh;
                ph.packet_type = static_cast<uint8_t>(nn::proto::UdpPacketType::Pong);
                nn::proto::PingPacket pp{};
                std::memcpy(&pp, body, sizeof(pp));
                pp.server_recv_ts_us = NowMicros();
                std::memcpy(pong_buf, &ph, sizeof(ph));
                std::memcpy(pong_buf + sizeof(ph), &pp, sizeof(pp));
                SendUdpToClient(pong_buf, sizeof(pong_buf));
                break;
            }
            default:
                break;
        }
    };
    (void)body;
    dispatch(static_cast<nn::proto::UdpPacketType>(uh.packet_type), body, body_len);
}

void NetServer::TcpAcceptLoop() {
    while (running_) {
        sockaddr_in client_addr{};
        int addr_len = sizeof(client_addr);
        SOCKET c = accept(tcp_listen_sock_, reinterpret_cast<sockaddr*>(&client_addr), &addr_len);
        if (c == INVALID_SOCKET) {
            if (!running_) break;
            continue;
        }
        int nodelay = 1;
        setsockopt(c, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
        HandleTcpClient(c, client_addr);
    }
}

void NetServer::HandleTcpClient(SOCKET client_sock, const sockaddr_in& client_addr) {
    {
        std::lock_guard<std::mutex> lock(tcp_send_mutex_);
        tcp_client_sock_ = client_sock;
    }
    client_connected_ = true;

    char ip_str[INET_ADDRSTRLEN]{};
    inet_ntop(AF_INET, &client_addr.sin_addr, ip_str, sizeof(ip_str));
    {
        std::lock_guard<std::mutex> lock(client_udp_mutex_);
        client_ip_ = ip_str;
    }
    std::cout << "[NetServer] Client connected from " << ip_str << "\n";

    while (running_) {
        nn::proto::ControlHeader hdr{};
        if (!RecvAll(client_sock, &hdr, sizeof(hdr))) {
            break;
        }
        if (hdr.magic != nn::proto::kMagic || hdr.payload_len > 4 * 1024 * 1024) {
            break;
        }

        std::vector<uint8_t> payload(hdr.payload_len);
        if (hdr.payload_len > 0 && !RecvAll(client_sock, payload.data(), payload.size())) {
            break;
        }

        switch (static_cast<nn::proto::ControlMsgType>(hdr.msg_type)) {
            case nn::proto::ControlMsgType::ClientHello: {
                if (payload.size() == sizeof(nn::proto::ClientHello)) {
                    nn::proto::ClientHello hello{};
                    std::memcpy(&hello, payload.data(), sizeof(hello));
                    {
                        std::lock_guard<std::mutex> lock(client_udp_mutex_);
                        client_udp_addr_ = client_addr;
                        client_udp_addr_.sin_port = htons(hello.client_udp_port);
                        has_client_udp_addr_ = true;
                        // TCP media: when the client offered the capability and this host
                        // supports it, every "UDP datagram" (media + input) travels inside a
                        // MediaPacket control message on this very connection.
                        tcp_media_ = (hello.capabilities & nn::proto::kClientCapTcpMedia) != 0;
                    }
                    nn::proto::ServerHello reply = server_hello_;
                    if (tcp_media_) reply.capabilities |= nn::proto::kServerCapTcpMedia;
                    SendControlMessage(nn::proto::ControlMsgType::ServerHello, &reply, sizeof(reply));
                }
                break;
            }
            case nn::proto::ControlMsgType::MediaPacket: {
                // TCP media inbound: unwrap the legacy UDP datagram and run the exact same
                // dispatch the UDP loop uses, so input/ping/feedback behave identically.
                if (payload.size() >= sizeof(nn::proto::UdpHeader)) {
                    DispatchUdpDatagram(payload.data(), payload.size());
                }
                break;
            }
            case nn::proto::ControlMsgType::StartStream: {
                if (payload.size() == sizeof(nn::proto::StreamConfig) && callbacks_.on_start_stream) {
                    nn::proto::StreamConfig cfg{};
                    std::memcpy(&cfg, payload.data(), sizeof(cfg));
                    callbacks_.on_start_stream(cfg);
                }
                break;
            }
            case nn::proto::ControlMsgType::StopStream: {
                if (callbacks_.on_stop_stream) {
                    callbacks_.on_stop_stream();
                }
                break;
            }
            case nn::proto::ControlMsgType::UpdateConfig: {
                if (payload.size() == sizeof(nn::proto::StreamConfig) && callbacks_.on_update_config) {
                    nn::proto::StreamConfig cfg{};
                    std::memcpy(&cfg, payload.data(), sizeof(cfg));
                    callbacks_.on_update_config(cfg);
                }
                break;
            }
            case nn::proto::ControlMsgType::RequestIdr: {
                if (callbacks_.on_request_idr) {
                    callbacks_.on_request_idr();
                }
                break;
            }
            case nn::proto::ControlMsgType::ClipboardText: {
                // UTF-8 text from the client's clipboard (size-capped by the sender).
                if (callbacks_.on_clipboard_text && !payload.empty() &&
                    payload.size() <= nn::proto::kMaxClipboardBytes) {
                    callbacks_.on_clipboard_text(std::string(payload.begin(), payload.end()));
                }
                break;
            }
            default:
                break;
        }
    }

    std::cout << "[NetServer] Client disconnected.\n";
    client_connected_ = false;
    {
        std::lock_guard<std::mutex> lock(client_udp_mutex_);
        has_client_udp_addr_ = false;
        client_ip_.clear();
    }
    if (callbacks_.on_stop_stream) {
        callbacks_.on_stop_stream();
    }
    {
        std::lock_guard<std::mutex> lock(tcp_send_mutex_);
        closesocket(client_sock);
        tcp_client_sock_ = INVALID_SOCKET;
    }
}

std::string NetServer::ConnectedClientIp() const {
    std::lock_guard<std::mutex> lock(client_udp_mutex_);
    return client_ip_;
}

uint32_t NetServer::QueryClientRouteMtu() const {
    sockaddr_in dst{};
    {
        std::lock_guard<std::mutex> lock(client_udp_mutex_);
        if (!has_client_udp_addr_) {
            return 1500;
        }
        dst = client_udp_addr_;
    }

    DWORD if_index = 0;
    if (GetBestInterfaceEx(reinterpret_cast<sockaddr*>(&dst), &if_index) != NO_ERROR || if_index == 0) {
        return 1500;
    }

    // Prefer IPv4 layer NlMtu: Windows Wintun/WireGuard/Tailscale interfaces store the tunnel MTU
    // (e.g. 1420 / 1280) in MIB_IPINTERFACE_ROW::NlMtu, while link-layer MIB_IF_ROW2::Mtu may report 1500/65535.
    MIB_IPINTERFACE_ROW ip_row{};
    InitializeIpInterfaceEntry(&ip_row);
    ip_row.Family = AF_INET;
    ip_row.InterfaceIndex = if_index;
    if (GetIpInterfaceEntry(&ip_row) == NO_ERROR && ip_row.NlMtu >= 576 && ip_row.NlMtu <= 65535) {
        return static_cast<uint32_t>(ip_row.NlMtu);
    }

    MIB_IF_ROW2 row{};
    row.InterfaceIndex = if_index;
    if (GetIfEntry2(&row) == NO_ERROR && row.Mtu >= 576 && row.Mtu <= 65535) {
        return static_cast<uint32_t>(row.Mtu);
    }
    return 1500;
}

void NetServer::UdpRecvLoop() {
    // Elevate input/ping receiver thread to real-time Games MMCSS priority.
    DWORD task_idx = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Games", &task_idx);
    SyncThreadToInputDesktop();
    uint64_t last_desk_sync_us = NowMicros();

    std::vector<uint8_t> buf(2048);
    while (running_) {
        sockaddr_in from{};
        int from_len = sizeof(from);
        int n = recvfrom(udp_sock_,
                         reinterpret_cast<char*>(buf.data()),
                         static_cast<int>(buf.size()),
                         0,
                         reinterpret_cast<sockaddr*>(&from),
                         &from_len);
        if (n < static_cast<int>(sizeof(nn::proto::UdpHeader))) {
            if (!running_) break;
            continue;
        }

        const uint64_t now_us = NowMicros();
        if (now_us >= last_desk_sync_us + 250000ULL) {
            last_desk_sync_us = now_us;
            SyncThreadToInputDesktop();
        }

        nn::proto::UdpHeader uh{};
        std::memcpy(&uh, buf.data(), sizeof(uh));
        if (uh.magic != nn::proto::kMagic) {
            continue;
        }

        // Refresh client UDP endpoint automatically on first incoming packet (handles NAT/ephemeral ports).
        {
            std::lock_guard<std::mutex> lock(client_udp_mutex_);
            if (client_connected_) {
                client_udp_addr_ = from;
                has_client_udp_addr_ = true;
            }
        }

        DispatchUdpDatagram(buf.data(), static_cast<size_t>(n));
    }

    if (mmcss) {
        AvRevertMmThreadCharacteristics(mmcss);
    }
}

} // namespace nn::win
