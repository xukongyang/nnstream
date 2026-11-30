#include "input.hpp"
#include "log.hpp"

#include <algorithm>
#include <vector>

namespace nn::client {
namespace {

// Stable identity of a physical key across press and release.
uint64_t KeyId(uint16_t scancode, uint16_t vk_code, bool extended) {
    return (static_cast<uint64_t>(scancode) << 32) | (static_cast<uint64_t>(vk_code) << 16) |
           static_cast<uint64_t>(extended ? 1 : 0);
}

uint16_t MapTo16(uint32_t value, uint32_t span) {
    // Clamp instead of wrapping: a point one pixel inside the last column must not become 0.
    if (span == 0) return 0;
    const uint64_t scaled = static_cast<uint64_t>(value) * 65535u / span;
    return static_cast<uint16_t>(scaled > 65535u ? 65535u : scaled);
}

constexpr USHORT kAnyButtonEvent =
    RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_LEFT_BUTTON_UP | RI_MOUSE_RIGHT_BUTTON_DOWN | RI_MOUSE_RIGHT_BUTTON_UP |
    RI_MOUSE_MIDDLE_BUTTON_DOWN | RI_MOUSE_MIDDLE_BUTTON_UP | RI_MOUSE_BUTTON_4_DOWN | RI_MOUSE_BUTTON_4_UP | RI_MOUSE_BUTTON_5_DOWN | RI_MOUSE_BUTTON_5_UP |
    RI_MOUSE_WHEEL | RI_MOUSE_HWHEEL;

constexpr USHORT kAnyButtonDown =
    RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_RIGHT_BUTTON_DOWN | RI_MOUSE_MIDDLE_BUTTON_DOWN |
    RI_MOUSE_BUTTON_4_DOWN | RI_MOUSE_BUTTON_5_DOWN;

} // namespace

std::optional<NormalizedPoint> MapToRemote(POINT client_pt, RECT picture) {
    const LONG w = picture.right - picture.left;
    const LONG h = picture.bottom - picture.top;
    if (w <= 0 || h <= 0) return std::nullopt;
    if (client_pt.x < picture.left || client_pt.x >= picture.right) return std::nullopt;
    if (client_pt.y < picture.top || client_pt.y >= picture.bottom) return std::nullopt;
    NormalizedPoint point{};
    point.x = MapTo16(static_cast<uint32_t>(client_pt.x - picture.left), static_cast<uint32_t>(w - 1));
    point.y = MapTo16(static_cast<uint32_t>(client_pt.y - picture.top), static_cast<uint32_t>(h - 1));
    return point;
}

bool IsOverlayHotkey(bool ctrl, bool alt, uint16_t vk) {
    return ctrl && alt && vk == VK_HOME;
}

bool IsFullscreenHotkey(bool ctrl, bool alt, uint16_t vk) {
    return ctrl && alt && vk == VK_RETURN;
}

void HeldKeys::KeyDown(uint16_t scancode, uint16_t vk_code, bool extended) {
    const uint64_t id = KeyId(scancode, vk_code, extended);
    if (std::any_of(keys_.begin(), keys_.end(), [id](const HeldKey& k) { return KeyId(k.packet.scancode, k.packet.vk_code, k.packet.extended) == id; })) {
        return; // auto-repeat: already tracked
    }
    proto::KeyEventPacket packet{};
    packet.scancode = scancode;
    packet.vk_code = vk_code;
    packet.extended = extended ? 1 : 0;
    packet.pressed = 1;
    keys_.push_back(HeldKey{packet});
}

void HeldKeys::KeyUp(uint16_t scancode, uint16_t vk_code, bool extended) {
    const uint64_t id = KeyId(scancode, vk_code, extended);
    keys_.erase(std::remove_if(keys_.begin(), keys_.end(),
                               [id](const HeldKey& k) {
                                   return KeyId(k.packet.scancode, k.packet.vk_code, k.packet.extended) == id;
                               }),
                keys_.end());
}

void HeldKeys::ButtonDown(uint8_t button) {
    if (std::find(buttons_.begin(), buttons_.end(), button) == buttons_.end()) buttons_.push_back(button);
}

void HeldKeys::ButtonUp(uint8_t button) {
    buttons_.erase(std::remove(buttons_.begin(), buttons_.end(), button), buttons_.end());
}

std::vector<proto::KeyEventPacket> HeldKeys::TakeReleasedKeyEvents(uint32_t first_seq) {
    std::vector<proto::KeyEventPacket> out;
    out.reserve(keys_.size());
    for (const HeldKey& held : keys_) {
        proto::KeyEventPacket packet = held.packet;
        packet.pressed = 0;
        packet.seq = first_seq++;
        out.push_back(packet);
    }
    keys_.clear();
    return out;
}

std::vector<uint8_t> HeldKeys::TakeReleasedButtons() {
    std::vector<uint8_t> out = buttons_;
    buttons_.clear();
    return out;
}

void InputSource::Register(HWND hwnd) {
    RAWINPUTDEVICE devices[2]{};
    devices[0].usUsagePage = 1; // Generic Desktop
    devices[0].usUsage = 6;     // Keyboard
    devices[0].dwFlags = RIDEV_INPUTSINK; // keep receiving while unfocused (hotkeys must work)
    devices[0].hwndTarget = hwnd;
    devices[1].usUsagePage = 1;
    devices[1].usUsage = 2; // Mouse
    devices[1].dwFlags = RIDEV_INPUTSINK;
    devices[1].hwndTarget = hwnd;
    RegisterRawInputDevices(devices, 2, sizeof(devices[0]));
    max_data_size_ = 0;
}

void InputSource::Unregister(HWND hwnd) {
    RAWINPUTDEVICE devices[2]{};
    devices[0].usUsagePage = 1;
    devices[0].usUsage = 6;
    devices[0].dwFlags = RIDEV_REMOVE;
    devices[0].hwndTarget = hwnd;
    devices[1].usUsagePage = 1;
    devices[1].usUsage = 2;
    devices[1].dwFlags = RIDEV_REMOVE;
    devices[1].hwndTarget = hwnd;
    RegisterRawInputDevices(devices, 2, sizeof(devices[0]));
}

int InputSource::HandleRawInput(LPARAM lparam, const InputContext& ctx, HeldKeys& held) {
    const HRAWINPUT handle = reinterpret_cast<HRAWINPUT>(lparam);
    // First call with a null buffer returns the required size, which we cache for next time.
    UINT size = max_data_size_;
    if (size == 0) {
        GetRawInputData(handle, RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER));
        max_data_size_ = size;
        AppendLog(size > 0 ? "first raw input event seen" : "first raw input size query failed");
    }
    static thread_local std::vector<BYTE> buffer;
    buffer.resize(size); // the size query above only returns a number: without this, the first
                         // event would hand the OS an empty buffer and crash the process
    UINT retry = 0;
    for (;;) {
        if (GetRawInputData(handle, RID_INPUT, buffer.data(), &size, sizeof(RAWINPUTHEADER)) != static_cast<UINT>(-1)) {
            break;
        }
        // The cached size was too small for this device (keyboard and mouse differ): re-query,
        // grow the cache and try once more — otherwise one input kind silently dies.
        if (++retry > 2) return 0;
        UINT needed = 0;
        if (GetRawInputData(handle, RID_INPUT, nullptr, &needed, sizeof(RAWINPUTHEADER)) == static_cast<UINT>(-1)) {
            return 0;
        }
        buffer.resize(needed);
        size = needed;
        max_data_size_ = needed;
    }
    const RAWINPUT* raw = reinterpret_cast<const RAWINPUT*>(buffer.data());
    if (raw->header.dwType != RIM_TYPEKEYBOARD && raw->header.dwType != RIM_TYPEMOUSE) return 0;

    int forwarded = 0;
    if (!ctx.session) return 0;

    if (raw->header.dwType == RIM_TYPEKEYBOARD) {
        const RAWKEYBOARD& key = raw->data.keyboard;
        if (key.MakeCode == 0xFF) return 0; // Pause key's fake pre-event, not a real keystroke
        const bool pressed = (key.Flags & RI_KEY_BREAK) == 0;
        const bool extended = (key.Flags & RI_KEY_E0) != 0;
        // Local shortcuts swallow the whole press (the later releases of the modifiers still go
        // through the normal path, so the host never keeps a stuck Ctrl/Alt).
        if (pressed && ctx.hotkey_handler) {
            // GetAsyncKeyState, not GetKeyState: the INPUTSINK window receives no legacy
            // keyboard messages when unfocused, so the thread key-state table would be stale
            // exactly when the hotkeys are needed most.
            const bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
            if (IsOverlayHotkey(ctrl, alt, key.VKey)) {
                if (ctx.hotkey_handler(kHotkeyOverlay)) return forwarded;
            } else if (IsFullscreenHotkey(ctrl, alt, key.VKey)) {
                if (ctx.hotkey_handler(kHotkeyFullscreen)) return forwarded;
            } else if (key.VKey == VK_ESCAPE) {
                // Consumed only while the overlay is up; otherwise Esc belongs to the host.
                if (ctx.hotkey_handler(kHotkeyOverlayClose)) return forwarded;
            }
        }
        if (pressed) {
            held.KeyDown(key.MakeCode, key.VKey, extended);
        } else {
            held.KeyUp(key.MakeCode, key.VKey, extended);
        }
        if (ctx.forward) {
            ctx.session->SendKey(key.MakeCode, key.VKey, pressed, extended);
            ++forwarded;
        }
        return forwarded;
    }

    // Mouse. Buttons and wheel are explicit events; any datagram without them is movement.
    // Buttons/wheel only fire when the cursor is over the picture: clicks on the title bar,
    // borders or letterbox belong to the local window UI (e.g. the title-bar context menu)
    // and must not reach the host. Movement keeps its own picture check below.
    const RAWMOUSE& mouse = raw->data.mouse;
    const USHORT flags = mouse.usButtonFlags;
    POINT cursor{};
    GetCursorPos(&cursor);
    const bool in_client = ctx.hwnd && ScreenToClient(ctx.hwnd, &cursor);
    const auto over_picture = in_client ? MapToRemote(cursor, ctx.picture) : std::nullopt;
    if (!over_picture) return forwarded;

    // A button or wheel event lands at the host cursor's current position. Movement packets are
    // best-effort and a stationary mouse emits none, so that position can lag where the cursor
    // actually stopped (packets lost on the way) and the click lands high by exactly that lag.
    // Re-send the exact event position first: adjacent packets on the same channel arrive
    // together, so the host cursor is already there when the button hits.
    if (ctx.forward && ctx.session &&
        (flags & (kAnyButtonDown | RI_MOUSE_WHEEL | RI_MOUSE_HWHEEL))) {
        ctx.session->SendMouseAbs(over_picture->x, over_picture->y);
    }

    if (flags & RI_MOUSE_LEFT_BUTTON_DOWN) {
        held.ButtonDown(proto::kMouseLeft);
        if (ctx.forward) ctx.session->SendMouseButton(proto::kMouseLeft, true), ++forwarded;
    }
    if (flags & RI_MOUSE_LEFT_BUTTON_UP) {
        held.ButtonUp(proto::kMouseLeft);
        if (ctx.forward) ctx.session->SendMouseButton(proto::kMouseLeft, false), ++forwarded;
    }
    if (flags & RI_MOUSE_RIGHT_BUTTON_DOWN) {
        held.ButtonDown(proto::kMouseRight);
        if (ctx.forward) ctx.session->SendMouseButton(proto::kMouseRight, true), ++forwarded;
    }
    if (flags & RI_MOUSE_RIGHT_BUTTON_UP) {
        held.ButtonUp(proto::kMouseRight);
        if (ctx.forward) ctx.session->SendMouseButton(proto::kMouseRight, false), ++forwarded;
    }
    if (flags & RI_MOUSE_MIDDLE_BUTTON_DOWN) {
        held.ButtonDown(proto::kMouseMiddle);
        if (ctx.forward) ctx.session->SendMouseButton(proto::kMouseMiddle, true), ++forwarded;
    }
    if (flags & RI_MOUSE_MIDDLE_BUTTON_UP) {
        held.ButtonUp(proto::kMouseMiddle);
        if (ctx.forward) ctx.session->SendMouseButton(proto::kMouseMiddle, false), ++forwarded;
    }
    if (flags & RI_MOUSE_BUTTON_4_DOWN) {
        held.ButtonDown(proto::kMouseX1);
        if (ctx.forward) ctx.session->SendMouseButton(proto::kMouseX1, true), ++forwarded;
    }
    if (flags & RI_MOUSE_BUTTON_4_UP) {
        held.ButtonUp(proto::kMouseX1);
        if (ctx.forward) ctx.session->SendMouseButton(proto::kMouseX1, false), ++forwarded;
    }
    if (flags & RI_MOUSE_BUTTON_5_DOWN) {
        held.ButtonDown(proto::kMouseX2);
        if (ctx.forward) ctx.session->SendMouseButton(proto::kMouseX2, true), ++forwarded;
    }
    if (flags & RI_MOUSE_BUTTON_5_UP) {
        held.ButtonUp(proto::kMouseX2);
        if (ctx.forward) ctx.session->SendMouseButton(proto::kMouseX2, false), ++forwarded;
    }
    if (flags & RI_MOUSE_WHEEL) {
        if (ctx.forward) ctx.session->SendMouseWheel(0, static_cast<int16_t>(mouse.usButtonData)), ++forwarded;
    }
    if (flags & RI_MOUSE_HWHEEL) {
        if (ctx.forward) ctx.session->SendMouseWheel(static_cast<int16_t>(mouse.usButtonData), 0), ++forwarded;
    }

    if ((flags & kAnyButtonEvent) == 0 && ctx.hwnd) {
        // Movement: the cursor's client position, mapped onto the picture, or nothing when the
        // cursor sits on a letterbox bar.
        POINT pt = cursor;
        if (ScreenToClient(ctx.hwnd, &pt)) {
            const auto point = MapToRemote(pt, ctx.picture);
            if (point && ctx.forward) {
                ctx.session->SendMouseAbs(point->x, point->y);
                ++forwarded;
            }
        }
    }
    return forwarded;
}

} // namespace nn::client
