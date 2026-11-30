#include "app.hpp"
#include "parse_util.hpp"
#include "version.hpp"

#include <limits>
#include <string>
#include <windows.h>

namespace nn::client {
namespace {

// Decimal digits only: no sign, no whitespace, no trailing garbage. Rejects values that would
// overflow unsigned long long instead of wrapping around.
bool ParseUnsigned(const wchar_t* text, unsigned long long& out) {
    if (!text || !*text) return false;
    unsigned long long value = 0;
    for (const wchar_t* p = text; *p; ++p) {
        if (*p < L'0' || *p > L'9') return false;
        const unsigned long long digit = static_cast<unsigned long long>(*p - L'0');
        if (value > (std::numeric_limits<unsigned long long>::max() - digit) / 10) return false;
        value = value * 10 + digit;
    }
    out = value;
    return true;
}

template <typename T>
bool FitAssign(unsigned long long value, T& target) {
    if (value > (std::numeric_limits<T>::max)()) return false;
    target = static_cast<T>(value);
    return true;
}

std::string Narrow(const wchar_t* text) {
    const int len = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return std::string();
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), len, nullptr, nullptr);
    return out;
}

} // namespace

std::string VersionLine() {
    return std::string("nnStream Client ") + kClientVersion;
}

LaunchOptions ParseCommandLine(int argc, wchar_t** argv) {
    LaunchOptions opt;
    for (int i = 1; i < argc; ++i) {
        const std::wstring key = argv[i] ? argv[i] : L"";

        if (key == L"--version") {
            opt.mode = LaunchOptions::Mode::kVersion;
        } else if (key == L"--headless") {
            opt.mode = LaunchOptions::Mode::kHeadless;
        } else if (key == L"--no-input") {
            opt.no_input = true;
        } else if (key == L"--port") {
            unsigned long long value = 0;
            bool ok = (i + 1 < argc) && ParseUnsigned(argv[i + 1], value);
            ++i;
            if (ok) ok = FitAssign(value, opt.control_port);
            if (!ok) {
                opt.error = L"无效的参数: " + key;
                return opt;
            }
        } else if (key == L"--tcp-media") {
            opt.use_tcp_media = true;
        } else if (key == L"--codec") {
            const wchar_t* value = (i + 1 < argc) ? argv[i + 1] : nullptr;
            const std::wstring name = value ? value : L"";
            if (name == L"h264" || name == L"264") {
                opt.codec = 3;
            } else if (name == L"hevc" || name == L"h265" || name == L"265") {
                opt.codec = 1;
            } else if (name == L"av1") {
                opt.codec = 4;
            } else {
                opt.error = L"无效的参数: --codec (h264 / hevc / av1)";
                return opt;
            }
            ++i;
        } else if (key == L"--vdd") {
            opt.use_virtual_display = true;
        } else if (key == L"--no-audio") {
            opt.audio_enabled = false;
        } else if (key == L"--keep-active") {
            opt.keep_active = true;
        } else if (key == L"--connect" || key == L"--host") {
            const wchar_t* value = (i + 1 < argc) ? argv[i + 1] : nullptr;
            if (!value || !value[0]) {
                opt.error = L"无效的参数: " + key;
                return opt;
            }
            // --connect means "straight into the stream window", but an explicit mode flag wins:
            // `--headless --connect host` runs the headless probe against that host.
            if (key == L"--connect" && opt.mode == LaunchOptions::Mode::kGui) {
                opt.mode = LaunchOptions::Mode::kDirect;
            }
            opt.host = Narrow(value);
            ++i;
        } else if (key == L"--seconds" || key == L"--width" || key == L"--height" || key == L"--fps" ||
                   key == L"--fec") {
            unsigned long long value = 0;
            bool ok = (i + 1 < argc) && ParseUnsigned(argv[i + 1], value);
            ++i;
            if (ok) {
                if (key == L"--seconds") {
                    ok = FitAssign(value, opt.seconds);
                } else if (key == L"--width") {
                    ok = FitAssign(value, opt.width);
                } else if (key == L"--height") {
                    ok = FitAssign(value, opt.height);
                } else if (key == L"--fps") {
                    ok = FitAssign(value, opt.fps);
                } else {
                    ok = FitAssign(value, opt.fec_percent);
                }
            }
            if (!ok) {
                opt.error = L"无效的参数: " + key;
                return opt;
            }
        } else if (key == L"--bitrate-mbps") {
            double mbps = 0.0;
            bool ok = (i + 1 < argc) && ParseNonNegativeDecimal(argv[i + 1], mbps);
            ++i;
            const double kbps = mbps * 1000.0;
            if (ok) ok = kbps + 0.5 <= (std::numeric_limits<uint32_t>::max)();
            if (!ok) {
                opt.error = L"无效的参数: " + key;
                return opt;
            }
            opt.bitrate_kbps = static_cast<uint32_t>(kbps + 0.5);
        } else {
            opt.error = L"未知参数: " + key;
            return opt;
        }
    }
    return opt;
}

} // namespace nn::client
