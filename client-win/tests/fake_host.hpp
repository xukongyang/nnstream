#pragma once

#include "nnstream/protocol.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace nn::test {

constexpr uint16_t kMsgMediaPacket = static_cast<uint16_t>(nn::proto::ControlMsgType::MediaPacket);

// Test-only stand-in for nnStream Host, bound to loopback ephemeral ports so tests never touch
// the real host service and never collide with each other. Serves a single client per Start().
class FakeHost {
public:
    FakeHost() {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
    }
    ~FakeHost() { Stop(); }

    // behavior:
    //   "normal"            reply to ClientHello with a valid ServerHello, answer every Ping
    //   "silent"            accept TCP but never send a byte
    //   "badversion"        reply with ServerHello.protocol_version = 99
    //   "close_after_hello" reply with a valid ServerHello, then close the connection
    //   "blackhole"         complete the handshake, then never send another UDP packet — the
    //                       process is alive but unreachable, as after a power or network loss
    bool Start(std::string_view behavior) {
        Stop();
        behavior_ = std::string(behavior);

        listen_sock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        udp_sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (listen_sock_ == INVALID_SOCKET || udp_sock_ == INVALID_SOCKET) {
            Stop();
            return false;
        }
        SetNonBlocking(listen_sock_);
        SetNonBlocking(udp_sock_);

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (bind(listen_sock_, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR ||
            listen(listen_sock_, 4) == SOCKET_ERROR) {
            Stop();
            return false;
        }
        int len = sizeof(addr);
        getsockname(listen_sock_, reinterpret_cast<sockaddr*>(&addr), &len);
        control_port_ = ntohs(addr.sin_port);

        addr.sin_port = 0;
        if (bind(udp_sock_, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
            Stop();
            return false;
        }
        len = sizeof(addr);
        getsockname(udp_sock_, reinterpret_cast<sockaddr*>(&addr), &len);
        media_port_ = ntohs(addr.sin_port);

        running_ = true;
        tcp_thread_ = std::thread(&FakeHost::TcpLoop, this);
        udp_thread_ = std::thread(&FakeHost::UdpLoop, this);
        return true;
    }

    uint16_t control_port() const { return control_port_; }
    uint16_t media_port() const { return media_port_; }

    // Source port of the most recent UDP datagram from the client (0 if none arrived yet).
    uint16_t last_udp_src_port() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return last_udp_src_port_;
    }

    // Waits for the next queued control message of the given type. Other types stay queued.
    bool WaitControl(uint16_t msg_type, std::vector<uint8_t>* payload, int timeout_ms) {
        std::unique_lock<std::mutex> lock(mutex_);
        return Wait(queue_control_, msg_type, payload, timeout_ms, lock);
    }

    // Waits for the next queued UDP packet of the given type; *body is the part after UdpHeader.
    // Ping never lands here: it is answered with a Pong instead.
    bool WaitUdp(uint8_t packet_type, std::vector<uint8_t>* body, int timeout_ms) {
        std::unique_lock<std::mutex> lock(mutex_);
        return Wait(queue_udp_, packet_type, body, timeout_ms, lock);
    }

    void SendUdpToClient(const void* data, size_t len) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (udp_sock_ == INVALID_SOCKET || client_udp_port_ == 0) return;
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        to.sin_port = htons(client_udp_port_);
        sendto(udp_sock_, static_cast<const char*>(data), static_cast<int>(len), 0,
               reinterpret_cast<const sockaddr*>(&to), sizeof(to));
    }

    // Makes the client see an orderly close of the control connection (its recv() returns 0).
    void CloseControl() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (tcp_sock_ != INVALID_SOCKET) shutdown(tcp_sock_, SD_BOTH);
    }

    // Writes raw bytes to the control connection: lets a test send a malformed header, or send
    // one message in several pieces with delays in between.
    bool SendControlBytes(const void* data, size_t len) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (tcp_sock_ == INVALID_SOCKET) return false;
        return SendAll(tcp_sock_, data, len);
    }

    // Sends one well-formed control message (header + payload) that expects no processing.
    bool SendControlMessage(uint16_t msg_type, const void* payload, size_t len) {
        proto::ControlHeader header{};
        header.magic = proto::kMagic;
        header.msg_type = msg_type;
        header.payload_len = static_cast<uint32_t>(len);
        return SendControlBytes(&header, sizeof(header)) &&
               (len == 0 || SendControlBytes(payload, len));
    }

    // TCP media: sends a whole legacy UDP datagram (UdpHeader + body) to the client wrapped in
    // a MediaPacket control message — what a TCP-media host does for every video shard.
    bool SendMediaToClient(const void* data, size_t len) {
        return SendControlMessage(kMsgMediaPacket, data, len);
    }

    void Stop() {
        running_ = false;
        if (listen_sock_ != INVALID_SOCKET) shutdown(listen_sock_, SD_BOTH);
        // Sockets are closed only after the loops have exited, so a handle can never be reused
        // underneath a loop that still holds it.
        if (tcp_thread_.joinable()) tcp_thread_.join();
        if (udp_thread_.joinable()) udp_thread_.join();
        if (listen_sock_ != INVALID_SOCKET) {
            closesocket(listen_sock_);
            listen_sock_ = INVALID_SOCKET;
        }
        if (udp_sock_ != INVALID_SOCKET) {
            closesocket(udp_sock_);
            udp_sock_ = INVALID_SOCKET;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (tcp_sock_ != INVALID_SOCKET) {
            closesocket(tcp_sock_);
            tcp_sock_ = INVALID_SOCKET;
        }
        queue_control_.clear();
        queue_udp_.clear();
        client_udp_port_ = 0;
        last_udp_src_port_ = 0;
        control_port_ = 0;
        media_port_ = 0;
    }

private:
    // Copies a short literal into a zero-initialised fixed-size protocol field (NUL-terminated).
    template <size_t N>
    static void CopyToFixedField(char (&field)[N], const char* text) {
        std::memset(field, 0, N);
        std::memcpy(field, text, std::min(std::strlen(text), N - 1));
    }

    static void SetNonBlocking(SOCKET s) {
        u_long non_blocking = 1;
        ioctlsocket(s, FIONBIO, &non_blocking);
    }

    // Every wait caps at 250 ms so the loops notice Stop() promptly without busy-spinning.
    static bool WaitReadable(SOCKET s) {
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(s, &read_fds);
        timeval timeout{};
        timeout.tv_usec = 250000;
        return select(0, &read_fds, nullptr, nullptr, &timeout) > 0;
    }

    // Waits for the first queued item with the given key. Items with other keys stay queued.
    template <typename Key>
    bool Wait(std::deque<std::pair<Key, std::vector<uint8_t>>>& queue, Key key, std::vector<uint8_t>* payload,
              int timeout_ms, std::unique_lock<std::mutex>& lock) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            for (auto it = queue.begin(); it != queue.end(); ++it) {
                if (it->first != key) continue;
                if (payload) *payload = std::move(it->second);
                queue.erase(it);
                return true;
            }
            if (cv_.wait_until(lock, deadline) == std::cv_status::timeout) return false;
        }
    }

    static bool SendAll(SOCKET s, const void* data, size_t len) {
        const auto* p = static_cast<const uint8_t*>(data);
        size_t sent = 0;
        while (sent < len) {
            const int n = send(s, reinterpret_cast<const char*>(p + sent), static_cast<int>(len - sent), 0);
            if (n <= 0) return false;
            sent += static_cast<size_t>(n);
        }
        return true;
    }

    void TcpLoop() {
        while (running_) {
            if (!WaitReadable(listen_sock_)) continue;
            sockaddr_in peer{};
            int len = sizeof(peer);
            const SOCKET client = accept(listen_sock_, reinterpret_cast<sockaddr*>(&peer), &len);
            if (client == INVALID_SOCKET) continue;
            ServeClient(client);
            return;
        }
    }

    void ServeClient(SOCKET client) {
        const int nodelay = 1;
        setsockopt(client, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
        // The accepted socket inherits the listener's non-blocking mode; switch it back to
        // blocking with a short timeout so "nothing to read yet" is reported as a timeout.
        u_long blocking = 0;
        ioctlsocket(client, FIONBIO, &blocking);
        const DWORD timeout_ms = 250;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
        {
            std::lock_guard<std::mutex> lock(mutex_);
            tcp_sock_ = client;
        }

        std::vector<uint8_t> rx;
        uint8_t chunk[4096];
        bool closed = false;
        proto::ControlHeader header{};
        while (running_ && !closed) {
            // Deliver every complete message already buffered before reading more.
            for (;;) {
                if (rx.size() < sizeof(header)) break;
                std::memcpy(&header, rx.data(), sizeof(header));
                if (header.magic != proto::kMagic || header.payload_len > 4 * 1024 * 1024) {
                    shutdown(client, SD_BOTH);
                    return;
                }
                if (rx.size() < sizeof(header) + header.payload_len) break;
                const std::vector<uint8_t> payload(rx.begin() + sizeof(header),
                                                   rx.begin() + sizeof(header) + header.payload_len);
                rx.erase(rx.begin(), rx.begin() + sizeof(header) + header.payload_len);
                OnControl(client, header.msg_type, payload);
            }
            const int n = recv(client, reinterpret_cast<char*>(chunk), sizeof(chunk), 0);
            if (n == 0) {
                closed = true; // the client closed the connection
            } else if (n > 0) {
                rx.insert(rx.end(), chunk, chunk + n);
            } else {
                const int error = WSAGetLastError();
                if (error != WSAETIMEDOUT && error != WSAEWOULDBLOCK) closed = true;
            }
        }
    }

    void OnControl(SOCKET client, uint16_t msg_type, const std::vector<uint8_t>& payload) {
        if (msg_type == static_cast<uint16_t>(proto::ControlMsgType::ClientHello) &&
            payload.size() == sizeof(proto::ClientHello) && behavior_ != "silent") {
            proto::ClientHello hello{};
            std::memcpy(&hello, payload.data(), sizeof(hello));

            proto::ServerHello reply{};
            reply.protocol_version = behavior_ == "badversion" ? 99 : proto::kProtocolVersion;
            reply.server_udp_port = media_port_;
            reply.has_virtual_display_driver = 1;
            CopyToFixedField(reply.gpu_name, "FakeGPU");
            // A modern host echoes the TCP-media capability when the client offered it; a
            // "legacy" host never does, which is how the client's fallback path gets exercised.
            if (behavior_ != "legacy" && (hello.capabilities & proto::kClientCapTcpMedia) != 0) {
                reply.capabilities |= proto::kServerCapTcpMedia;
                tcp_media_agreed_ = true;
            }

            proto::ControlHeader header{};
            header.magic = proto::kMagic;
            header.msg_type = static_cast<uint16_t>(proto::ControlMsgType::ServerHello);
            header.payload_len = sizeof(reply);
            SendAll(client, &header, sizeof(header));
            SendAll(client, &reply, sizeof(reply));

            std::lock_guard<std::mutex> lock(mutex_);
            client_udp_port_ = hello.client_udp_port;
            cv_.notify_all();
        }

        // TCP media: a MediaPacket carries one whole legacy UDP datagram. Feed its body through
        // the same handling as the UDP loop (queues for tests, Pong answered over TCP when the
        // behaviour does that), so client code paths stay identical. Answered pings stop here —
        // they are transport noise, not something a test waits for.
        if (msg_type == kMsgMediaPacket && payload.size() >= sizeof(proto::UdpHeader)) {
            proto::UdpHeader uh{};
            std::memcpy(&uh, payload.data(), sizeof(uh));
            if (uh.magic == proto::kMagic) {
                const size_t body_len = payload.size() - sizeof(uh);
                const auto* body = payload.data() + sizeof(uh);
                bool answered = false;
                if (tcp_media_agreed_ && uh.packet_type == static_cast<uint8_t>(proto::UdpPacketType::Ping) &&
                    body_len == sizeof(proto::PingPacket)) {
                    std::vector<uint8_t> pong(sizeof(proto::UdpHeader) + sizeof(proto::PingPacket));
                    proto::UdpHeader ph = uh;
                    ph.packet_type = static_cast<uint8_t>(proto::UdpPacketType::Pong);
                    std::memcpy(pong.data(), &ph, sizeof(ph));
                    std::memcpy(pong.data() + sizeof(ph), body, sizeof(proto::PingPacket));
                    SendControlMessage(kMsgMediaPacket, pong.data(), pong.size());
                    answered = true;
                }
                if (!answered) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    queue_udp_.emplace_back(uh.packet_type,
                                            std::vector<uint8_t>(body, body + body_len));
                    cv_.notify_all();
                }
            }
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            queue_control_.emplace_back(msg_type, payload);
            cv_.notify_all();
        }

        if (behavior_ == "close_after_hello" && msg_type == static_cast<uint16_t>(proto::ControlMsgType::ClientHello)) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (tcp_sock_ != INVALID_SOCKET) shutdown(tcp_sock_, SD_BOTH);
        }
    }

    void UdpLoop() {
        std::vector<uint8_t> buf(2048);
        while (running_) {
            if (!WaitReadable(udp_sock_)) continue;
            sockaddr_in from{};
            int len = sizeof(from);
            const int n = recvfrom(udp_sock_, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
                                   reinterpret_cast<sockaddr*>(&from), &len);
            if (n < static_cast<int>(sizeof(proto::UdpHeader))) continue;
            proto::UdpHeader uh{};
            std::memcpy(&uh, buf.data(), sizeof(uh));
            if (uh.magic != proto::kMagic) continue;
            const size_t body_len = static_cast<size_t>(n) - sizeof(uh);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                last_udp_src_port_ = ntohs(from.sin_port);
                if (client_udp_port_ == 0) client_udp_port_ = last_udp_src_port_;
            }

            if (behavior_ != "blackhole" && uh.packet_type == static_cast<uint8_t>(proto::UdpPacketType::Ping) &&
                body_len == sizeof(proto::PingPacket)) {
                uint8_t pong[sizeof(proto::UdpHeader) + sizeof(proto::PingPacket)];
                proto::UdpHeader ph = uh;
                ph.packet_type = static_cast<uint8_t>(proto::UdpPacketType::Pong);
                std::memcpy(pong, &ph, sizeof(ph));
                std::memcpy(pong + sizeof(ph), buf.data() + sizeof(uh), sizeof(proto::PingPacket));
                sendto(udp_sock_, reinterpret_cast<const char*>(pong), sizeof(pong), 0,
                       reinterpret_cast<const sockaddr*>(&from), len);
                continue;
            }

            std::lock_guard<std::mutex> lock(mutex_);
            queue_udp_.emplace_back(uh.packet_type,
                                    std::vector<uint8_t>(buf.begin() + sizeof(uh), buf.begin() + sizeof(uh) + body_len));
            cv_.notify_all();
        }
    }

    std::string behavior_;
    SOCKET listen_sock_ = INVALID_SOCKET;
    SOCKET tcp_sock_ = INVALID_SOCKET; // the accepted client connection; owned by Stop()
    SOCKET udp_sock_ = INVALID_SOCKET;
    uint16_t control_port_ = 0;
    uint16_t media_port_ = 0;
    std::atomic<bool> running_{false};
    bool tcp_media_agreed_ = false; // ClientHello offered the TCP-media capability and echoed

    mutable std::mutex mutex_; // mutable: the const accessors read state under it
    std::condition_variable cv_;
    uint16_t client_udp_port_ = 0;
    uint16_t last_udp_src_port_ = 0;
    std::deque<std::pair<uint16_t, std::vector<uint8_t>>> queue_control_;
    std::deque<std::pair<uint8_t, std::vector<uint8_t>>> queue_udp_;
    std::thread tcp_thread_;
    std::thread udp_thread_;
};

} // namespace nn::test
