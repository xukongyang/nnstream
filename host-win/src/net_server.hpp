#pragma once

#include "nnstream/protocol.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <winsock2.h>
#include <ws2tcpip.h>

namespace nn::win {

struct ServerCallbacks {
    std::function<void(const nn::proto::StreamConfig&)> on_start_stream;
    std::function<void()> on_stop_stream;
    std::function<void(const nn::proto::StreamConfig&)> on_update_config;
    std::function<void()> on_request_idr;
    std::function<void(const nn::proto::MouseMoveAbsPacket&)> on_mouse_abs;
    std::function<void(const nn::proto::MouseMoveRelPacket&)> on_mouse_rel;
    std::function<void(const nn::proto::MouseButtonPacket&)> on_mouse_btn;
    std::function<void(const nn::proto::MouseWheelPacket&)> on_mouse_wheel;
    std::function<void(const nn::proto::KeyEventPacket&)> on_key;
    std::function<void(const nn::proto::GamepadStatePacket&)> on_gamepad;
    // Clipboard text (UTF-8) sent by the client.
    std::function<void(const std::string&)> on_clipboard_text;
};

class NetServer {
public:
    NetServer();
    ~NetServer();

    bool Start(uint16_t control_port,
               uint16_t media_port,
               const nn::proto::ServerHello& server_hello,
               ServerCallbacks callbacks,
               std::string& out_error);
    void Stop();

    bool SendUdpToClient(const uint8_t* data, size_t len);
    bool SendControlMessage(nn::proto::ControlMsgType type, const void* payload, uint32_t payload_len);
    bool SendCursorShape(const nn::proto::CursorShapeHeader& hdr, const std::vector<uint8_t>& bgra_pixels);
    bool SendGamepadRumble(const nn::proto::GamepadRumble& rumble);
    bool SendDisplayColorInfo(const nn::proto::DisplayColorInfo& info);

    bool HasConnectedClient() const { return client_connected_.load(); }
    // True when the negotiated transport carries media inside the TCP control connection.
    bool tcp_media() const { return tcp_media_; }
    std::string ConnectedClientIp() const;
    // Queries the Windows outgoing network interface MTU for the currently connected client.
    // Returns 1500 if unavailable.
    uint32_t QueryClientRouteMtu() const;

private:
    void TcpAcceptLoop();
    void HandleTcpClient(SOCKET client_sock, const sockaddr_in& client_addr);
    void UdpRecvLoop();
    void DispatchUdpDatagram(const uint8_t* data, size_t len);
    static bool RecvAll(SOCKET sock, void* buf, size_t len);
    static bool SendAll(SOCKET sock, const void* buf, size_t len);

    std::atomic<bool> running_{false};
    std::atomic<bool> client_connected_{false};

    SOCKET tcp_listen_sock_ = INVALID_SOCKET;
    SOCKET tcp_client_sock_ = INVALID_SOCKET;
    SOCKET udp_sock_ = INVALID_SOCKET;

    std::mutex tcp_send_mutex_;
    mutable std::mutex client_udp_mutex_;
    sockaddr_in client_udp_addr_{};
    bool has_client_udp_addr_ = false;
    bool tcp_media_ = false; // negotiated per connection from ClientHello capabilities
    std::string client_ip_;

    nn::proto::ServerHello server_hello_{};
    ServerCallbacks callbacks_{};

    std::thread tcp_thread_;
    std::thread udp_thread_;
};

} // namespace nn::win
