#include <windows.h>
#include <shellapi.h>

#include <cstdio>

#include "app.hpp"
#include "stream_window.hpp"

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return 2;
    const nn::client::LaunchOptions opt = nn::client::ParseCommandLine(argc, argv);
    LocalFree(argv);

    if (!opt.error.empty()) {
        // No message box: --headless runs unattended and must never block on a dialog.
        std::fwprintf(stderr, L"%ls\n", opt.error.c_str());
        return 3;
    }

    switch (opt.mode) {
        case nn::client::LaunchOptions::Mode::kVersion:
            return nn::client::RunVersion();
        case nn::client::LaunchOptions::Mode::kHeadless:
            return nn::client::RunHeadless(opt);
        case nn::client::LaunchOptions::Mode::kDirect:
            return nn::client::RunDirect(instance, opt);
        case nn::client::LaunchOptions::Mode::kGui:
            return 0; // Wired up by the task that implements the main window.
    }
    return 0;
}
