#pragma once

#include "nnstream/protocol.hpp"
#include "session.hpp"

#include <windows.h>

#include <cstdint>
#include <optional>
#include <vector>

namespace nn::client {

struct NormalizedPoint {
    uint16_t x, y;
};

// Client-area coordinates → host-normalized coordinates (0..65535 over the host's primary
// monitor). The picture rect is half-open: [left, right), [top, bottom). Points on the
// letterbox bars map to nothing, so the remote cursor never jumps there.
std::optional<NormalizedPoint> MapToRemote(POINT client_pt, RECT picture);

// Local shortcuts, recognised before anything is forwarded to the host.
bool IsOverlayHotkey(bool ctrl, bool alt, uint16_t vk);    // Ctrl+Alt+Home
bool IsFullscreenHotkey(bool ctrl, bool alt, uint16_t vk); // Ctrl+Alt+Enter

// Remembers what is currently held down so that focus loss or the overlay can release it on the
// host: a stuck key there is far worse than a lost keystroke here.
class HeldKeys {
public:
    void KeyDown(uint16_t scancode, uint16_t vk_code, bool extended);
    void KeyUp(uint16_t scancode, uint16_t vk_code, bool extended);
    void ButtonDown(uint8_t button);
    void ButtonUp(uint8_t button);
    // Clears and returns release packets; seq numbers start at first_seq and increment.
    std::vector<proto::KeyEventPacket> TakeReleasedKeyEvents(uint32_t first_seq);
    std::vector<uint8_t> TakeReleasedButtons();

private:
    // (scancode << 32) | (vk << 16) | extended identifies a physical key across its press.
    struct HeldKey {
        proto::KeyEventPacket packet; // as pressed; sent back with pressed = 0
    };
    std::vector<HeldKey> keys_;
    std::vector<uint8_t> buttons_;
};

struct InputContext {
    Session* session = nullptr;   // null or forward == false: nothing is sent to the host
    HWND hwnd = nullptr;          // the stream window, for screen→client coordinate conversion
    RECT picture{};               // client-area pixels
    bool forward = false;
};

// Raw Input capture for the stream window. Register once; feed every WM_INPUT to
// HandleRawInput. It never synthesises local input and only touches the session when
// ctx.forward says so.
class InputSource {
public:
    void Register(HWND hwnd);
    void Unregister(HWND hwnd);

    // Handles one WM_INPUT. Returns the number of events forwarded to the host. Always returns
    // the message as handled (never DefWindowProc it — Raw Input is consumed by design).
    int HandleRawInput(LPARAM lparam, const InputContext& ctx, HeldKeys& held);

private:
    UINT max_data_size_ = 0;
};

} // namespace nn::client
