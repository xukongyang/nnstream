#include "parse_util.hpp"

#include <limits>

#include <windows.h>

namespace nn::client {
namespace {

// Decimal digits only. Rejects values that would overflow unsigned long long instead of wrapping.
bool ParseUnsigned(std::wstring_view text, unsigned long long& out) {
    if (text.empty()) return false;
    unsigned long long value = 0;
    for (const wchar_t c : text) {
        if (c < L'0' || c > L'9') return false;
        const unsigned long long digit = static_cast<unsigned long long>(c - L'0');
        if (value > (std::numeric_limits<unsigned long long>::max() - digit) / 10) return false;
        value = value * 10 + digit;
    }
    out = value;
    return true;
}

} // namespace

bool ParseNonNegativeDecimal(std::wstring_view text, double& out) {
    const size_t dot = text.find(L'.');
    if (dot == std::wstring_view::npos) {
        unsigned long long whole = 0;
        if (!ParseUnsigned(text, whole)) return false;
        out = static_cast<double>(whole);
        return true;
    }
    if (text.find(L'.', dot + 1) != std::wstring_view::npos) return false;
    unsigned long long whole = 0;
    unsigned long long fraction = 0;
    if (!ParseUnsigned(text.substr(0, dot), whole)) return false; // rejects ".5"
    if (!ParseUnsigned(text.substr(dot + 1), fraction)) return false; // rejects "5."
    double scale = 1.0;
    for (size_t i = dot + 1; i < text.size(); ++i) scale *= 10.0;
    out = static_cast<double>(whole) + static_cast<double>(fraction) / scale;
    return true;
}

std::wstring_view Trim(std::wstring_view text) {
    constexpr std::wstring_view kWhitespace = L" \t\r\n";
    const size_t begin = text.find_first_not_of(kWhitespace);
    if (begin == std::wstring_view::npos) return std::wstring_view();
    const size_t end = text.find_last_not_of(kWhitespace);
    return text.substr(begin, end - begin + 1);
}

std::string WideToUtf8(std::wstring_view wide) {
    if (wide.empty()) return std::string();
    const int len = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    std::string out;
    out.resize(static_cast<size_t>(len > 0 ? len : 0));
    if (len > 0) {
        WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), len, nullptr, nullptr);
    }
    return out;
}

std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) return std::wstring();
    const int len = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(len > 0 ? len : 0), L'\0');
    if (len > 0) {
        MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), len);
    }
    return out;
}

} // namespace nn::client
