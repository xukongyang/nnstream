#pragma once

#include <windows.h>

#include <cstdint>
#include <string>

namespace nn::client {

// Everything the launcher can take from the command line. Values are parsed only; range
// checks belong to whichever mode consumes them.
struct LaunchOptions {
    enum class Mode { kVersion, kHeadless, kDirect, kGui };
    Mode mode = Mode::kGui;                 // --version / --headless / --connect <addr> / default
    std::string host;                       // --host <addr> (headless) or --connect <addr>
    uint16_t control_port = 48990;           // --port N (e.g. the local end of an SSH tunnel)
    int seconds = 5;                        // --seconds N (headless run length)
    bool no_input = false;                  // --no-input
    bool use_tcp_media = false;             // --tcp-media: media inside the TCP control connection (SSH tunnels etc.)
    bool use_virtual_display = false;       // --vdd
    bool audio_enabled = true;              // --no-audio
    bool keep_active = false;               // --keep-active (headless: poke the remote desktop so it keeps sending frames)
    uint16_t width = 1920, height = 1080;   // --width / --height
    uint16_t fps = 30, fec_percent = 10;    // --fps / --fec
    uint32_t bitrate_kbps = 30000;          // --bitrate-mbps (x1000)
    uint8_t codec = 3;                      // --codec h264|hevc|av1 (nn::proto::CodecType value)
    std::wstring error;                     // non-empty = an argument was invalid
};

// The single line printed by --version, e.g. "nnStream Client 0.2.1".
std::string VersionLine();

// argv[0] is skipped. On an invalid argument, error carries a user-facing Chinese message.
LaunchOptions ParseCommandLine(int argc, wchar_t** argv);

// Prints VersionLine() to stdout and returns 0.
int RunVersion();

// Self-test without any window: connects to the host, decodes the stream for opt.seconds and
// prints a report to stdout. Sends no input of any kind. Exit codes: 0 pass, 1 fail, 2 could not
// connect, 3 bad arguments or no usable decoder.
int RunHeadless(const LaunchOptions& opt);

// `--connect <addr>` mode: create the stream window, connect, pump until closed. Returns the
// process exit code (0 ok, 1 window failure, 2 connect failure, 3 bad arguments).
int RunDirect(HINSTANCE inst, const LaunchOptions& opt);

// Default mode: the settings window, which then owns the stream. LaunchOptions overrides the
// saved settings (--host pre-fills; --no-input and --windowed steer the stream window).
int RunGui(HINSTANCE inst, int n_show, const LaunchOptions& opt);

} // namespace nn::client
