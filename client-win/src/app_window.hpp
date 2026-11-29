#pragma once

#include <windows.h>

#include <string>

namespace nn::client {

// The settings-and-connect window: host address, display mode, stream parameters, and the
// status line. Owns the session and stream window while a stream is running.
class AppWindow {
public:
    explicit AppWindow(HINSTANCE inst);
    ~AppWindow();

    AppWindow(const AppWindow&) = delete;
    AppWindow& operator=(const AppWindow&) = delete;

    // Loads the saved settings, creates and shows the dialog. False when the dialog resource is
    // missing or window creation fails (out_error carries the detail).
    bool Create(std::string& out_error);
    HWND hwnd() const;

    // Applies command-line overrides (only --host pre-fills the address box; --no-input steers
    // the stream window). Call before Create().
    void SetLaunchOptions(bool no_input, const std::string& host_override);

    // Back on the settings screen after a stream ended, showing why.
    void ShowAfterStream(std::wstring status);

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace nn::client
