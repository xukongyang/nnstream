#include "app.hpp"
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

// Non-negative decimal with an optional single fractional part ("50", "30.5").
bool ParseDecimal(const wchar_t* text, double& out) {
    if (!text) return false;
    const wchar_t* dot = wcschr(text, L'.');
    if (!dot) {
        unsigned long long whole = 0;
        if (!ParseUnsigned(text, whole)) return false;
        out = static_cast<double>(whole);
        return true;
    }
    if (wcschr(dot + 1, L'.')) return false;
    unsigned long long whole = 0;
    unsigned long long frac = 0;
    if (dot == text || !ParseUnsigned(std::wstring(text, dot).c_str(), whole)) return false;
    if (!dot[1] || !ParseUnsigned(dot + 1, frac)) return false;
    double scale = 1.0;
    for (const wchar_t* p = dot + 1; *p; ++p) scale *= 10.0;
    out = static_cast<double>(whole) + static_cast<double>(frac) / scale;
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
        } else if (key == L"--windowed") {
            opt.start_windowed = true;
        } else if (key == L"--vdd") {
            opt.use_virtual_display = true;
        } else if (key == L"--no-audio") {
            opt.audio_enabled = false;
        } else if (key == L"--connect" || key == L"--host") {
            const wchar_t* value = (i + 1 < argc) ? argv[i + 1] : nullptr;
            if (!value || !value[0]) {
                opt.error = L"无效的参数: " + key;
                return opt;
            }
            if (key == L"--connect") opt.mode = LaunchOptions::Mode::kDirect;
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
            bool ok = (i + 1 < argc) && ParseDecimal(argv[i + 1], mbps);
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
