#pragma once

#include "session.hpp"
#include "video_renderer.hpp"

#include <windows.h>

#include <functional>
#include <string>

namespace nn::client {

struct StreamWindowOptions {
    bool enable_input = true;         // actual forwarding is wired up by the input task
    bool quit_on_destroy = false;     // true only for --connect mode: destroying the stream
                                      // window ends the process; in GUI mode the app returns
                                      // to the main window instead
    std::wstring title = L"nnStream";
    // The window always starts maximized (windowed); fullscreen remains a runtime toggle.
};

// The streaming window: owns the renderer and the video thread (frame queue → decoder →
// present). Input forwarding and the interactive overlay arrive with their own tasks; this
// window already shows the picture, follows resizes and reports when it closes.
class StreamWindow {
public:
    StreamWindow() = default;
    ~StreamWindow(); // Destroy()

    StreamWindow(const StreamWindow&) = delete;
    StreamWindow& operator=(const StreamWindow&) = delete;

    bool Create(HINSTANCE inst, StreamWindowOptions opt, std::string& out_error);

    // A line shown at the top of the stats HUD (e.g. the loopback notice). Call before Show().
    void SetNotice(std::wstring text);

    // Callbacks that push frames into this window's queue. Must be handed to Session::Connect()
    // — before connecting — because that is where the session binds them.
    SessionCallbacks MakeCallbacks();

    // Starts the video thread. Call after Connect() succeeded.
    void AttachSession(Session* session);

    void Show();
    void Destroy();
    HWND hwnd() const;

    // Called by the owner when the session reports a lost connection (safe from any thread:
    // the window teardown is posted to the UI thread).
    void OnConnectionLost(std::wstring reason);

    // Invoked on the UI thread once the window is gone (user close or lost connection), with a
    // user-facing reason.
    void SetOnClosed(std::function<void(std::wstring reason)> cb);

    // Message pump for standalone (direct-connect) use: runs until the window is destroyed.
    static int RunMessageLoop();

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace nn::client
