#include "app.hpp"
#include "version.hpp"

#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <iostream>
#include <string>
#include <vector>

#define NN_CHECK(expr)                                                                                      \
    do {                                                                                                    \
        if (!(expr)) {                                                                                      \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " << #expr << "\n";                \
            std::exit(1);                                                                                   \
        }                                                                                                   \
    } while (0)

#define NN_CHECK_MSG(expr, msg)                                                                             \
    do {                                                                                                    \
        if (!(expr)) {                                                                                      \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " << #expr << " -- " << (msg) << "\n"; \
            std::exit(1);                                                                                   \
        }                                                                                                   \
    } while (0)

#define NN_RUN_TEST(name)                                                                                   \
    do {                                                                                                    \
        name();                                                                                             \
        std::cout << "[PASS] " #name << "\n";                                                               \
    } while (0)

namespace {

using nn::client::LaunchOptions;

// Builds a wchar_t* argv array with argv[0] prepended, keeping every pointer alive for the test.
class Args {
public:
    explicit Args(std::initializer_list<const wchar_t*> items) {
        argv_.push_back(const_cast<wchar_t*>(L"nnstream-client.exe"));
        for (const wchar_t* item : items) {
            argv_.push_back(const_cast<wchar_t*>(item));
        }
    }
    int argc() const { return static_cast<int>(argv_.size()); }
    wchar_t** argv() { return argv_.data(); }

private:
    std::vector<wchar_t*> argv_;
};

bool Contains(const std::wstring& text, const wchar_t* needle) {
    return text.find(needle) != std::wstring::npos;
}

void VersionLineIsVersioned() {
    NN_CHECK(nn::client::VersionLine() == "nnStream Client 0.2.1");
    NN_CHECK(nn::client::VersionLine() == std::string("nnStream Client ") + nn::client::kClientVersion);
}

void ParseCommandLineAcceptsAllFlags() {
    Args args{L"--headless", L"--host",     L"127.0.0.1",     L"--seconds",    L"3",           L"--no-audio",
              L"--fps",     L"30",          L"--fec",         L"0",           L"--bitrate-mbps", L"50",
              L"--vdd",     L"--width",     L"2560",          L"--height",     L"1440"};
    const LaunchOptions opt = nn::client::ParseCommandLine(args.argc(), args.argv());
    NN_CHECK(opt.error.empty());
    NN_CHECK(opt.mode == LaunchOptions::Mode::kHeadless);
    NN_CHECK(opt.host == "127.0.0.1");
    NN_CHECK(opt.seconds == 3);
    NN_CHECK(!opt.audio_enabled);
    NN_CHECK(opt.fps == 30);
    NN_CHECK(opt.fec_percent == 0);
    NN_CHECK(opt.bitrate_kbps == 50000);
    NN_CHECK(opt.use_virtual_display);
    NN_CHECK(opt.width == 2560);
    NN_CHECK(opt.height == 1440);
    // Flags that were not given keep their defaults.
    NN_CHECK(!opt.no_input);
    NN_CHECK(!opt.start_windowed);
}

void ParseCommandLineRejectsBadFlags() {
    {
        Args args{L"--headless", L"--fps", L"abc"};
        const LaunchOptions opt = nn::client::ParseCommandLine(args.argc(), args.argv());
        NN_CHECK(Contains(opt.error, L"--fps"));
    }
    {
        Args args{L"--bogus"};
        const LaunchOptions opt = nn::client::ParseCommandLine(args.argc(), args.argv());
        NN_CHECK(Contains(opt.error, L"--bogus"));
    }
    {
        // A value option with no value left on the line.
        Args args{L"--host"};
        const LaunchOptions opt = nn::client::ParseCommandLine(args.argc(), args.argv());
        NN_CHECK(Contains(opt.error, L"--host"));
    }
    {
        // Numbers that overflow their target type are rejected rather than wrapped.
        Args args{L"--width", L"99999999999"};
        const LaunchOptions opt = nn::client::ParseCommandLine(args.argc(), args.argv());
        NN_CHECK(Contains(opt.error, L"--width"));
    }
}

void ParseCommandLineDefaultsToGui() {
    Args args{};
    const LaunchOptions opt = nn::client::ParseCommandLine(args.argc(), args.argv());
    NN_CHECK(opt.error.empty());
    NN_CHECK(opt.mode == LaunchOptions::Mode::kGui);
    NN_CHECK(opt.fps == 60 && opt.bitrate_kbps == 30000 && opt.fec_percent == 10);
    NN_CHECK(opt.audio_enabled && !opt.use_virtual_display);
}

void ParseCommandLineDirectMode() {
    Args args{L"--connect", L"192.168.1.10", L"--windowed", L"--no-input"};
    const LaunchOptions opt = nn::client::ParseCommandLine(args.argc(), args.argv());
    NN_CHECK(opt.error.empty());
    NN_CHECK(opt.mode == LaunchOptions::Mode::kDirect);
    NN_CHECK(opt.host == "192.168.1.10");
    NN_CHECK(opt.start_windowed);
    NN_CHECK(opt.no_input);
}

} // namespace

int main() {
    NN_RUN_TEST(VersionLineIsVersioned);
    NN_RUN_TEST(ParseCommandLineAcceptsAllFlags);
    NN_RUN_TEST(ParseCommandLineRejectsBadFlags);
    NN_RUN_TEST(ParseCommandLineDefaultsToGui);
    NN_RUN_TEST(ParseCommandLineDirectMode);
    std::cout << "All nnStream client tests passed!\n";
    return 0;
}
