#include "settings.hpp"
#include "json_min.hpp"
#include "parse_util.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iterator>
#include <shlobj.h>
#include <windows.h>

namespace nn::client {
namespace {

template <typename T, size_t N>
bool IsOneOf(uint64_t value, const T (&choices)[N]) {
    for (const T choice : choices) {
        if (static_cast<uint64_t>(choice) == value) return true;
    }
    return false;
}

bool IsResolutionChoice(uint64_t width, uint64_t height) {
    for (const auto& resolution : kResolutionChoices) {
        if (resolution[0] == width && resolution[1] == height) return true;
    }
    return false;
}

// Reads a key that must be a whole number in [0, max]. False when the key is missing, has the
// wrong type, is fractional, or is out of range — the caller then keeps the default.
bool ReadWholeNumber(const nn::json::Value& value, const char* key, uint64_t max, uint64_t& out) {
    const double number = value.GetNumber(key, -1.0);
    if (number < 0.0 || number > static_cast<double>(max) || number != std::floor(number)) return false;
    out = static_cast<uint64_t>(number);
    return true;
}

} // namespace

std::filesystem::path DefaultSettingsPath() {
    std::filesystem::path base;
    PWSTR roaming = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &roaming))) {
        base = roaming;
        CoTaskMemFree(roaming);
    }
    if (base.empty()) {
        // No roaming profile (e.g. some service accounts): fall back to %APPDATA%, then to temp.
        wchar_t appdata[MAX_PATH] = {};
        const DWORD len = GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            base = appdata;
        } else {
            std::error_code ec;
            base = std::filesystem::temp_directory_path(ec);
        }
    }
    return base / "nnStream" / "client.json";
}

Settings LoadSettings(const std::filesystem::path& path) {
    Settings settings;
    std::ifstream in(path, std::ios::binary);
    if (!in) return settings;
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const auto value = nn::json::Value::Parse(text);
    if (!value) return settings;

    settings.host = value->GetString("host", "192.168.1.198");
    if (settings.host.empty()) settings.host = "192.168.1.198";
    settings.recent_hosts = value->GetStringArray("recent_hosts");
    if (settings.recent_hosts.size() > kMaxRecentHosts) settings.recent_hosts.resize(kMaxRecentHosts);
    settings.display_mode = value->GetString("display_mode", "physical") == "virtual"
                                ? DisplayMode::kVirtualDisplay
                                : DisplayMode::kPhysicalPrimary;
    settings.audio_enabled = value->GetBool("audio_enabled", true);
    settings.tcp_media = value->GetBool("tcp_media", true);
    {
        uint64_t codec = 0;
        // Unknown or pre-0.2.4 settings files fall back to H.264, the default pick.
        if (ReadWholeNumber(*value, "codec", 255, codec) &&
            (codec == 1 || codec == 3 || codec == 4)) { // Hevc8Bit / H264 / Av1
            settings.codec = static_cast<uint8_t>(codec);
        } else {
            settings.codec = 3;
        }
    }

    uint64_t fps = 0;
    if (ReadWholeNumber(*value, "fps", 65535, fps) && IsOneOf(fps, kFpsChoices)) {
        settings.fps = static_cast<uint16_t>(fps);
    }
    uint64_t fec = 0;
    if (ReadWholeNumber(*value, "fec_percent", 65535, fec) && IsOneOf(fec, kFecChoices)) {
        settings.fec_percent = static_cast<uint16_t>(fec);
    }
    uint64_t width = 0;
    uint64_t height = 0;
    if (ReadWholeNumber(*value, "width", 65535, width) && ReadWholeNumber(*value, "height", 65535, height) &&
        IsResolutionChoice(width, height)) {
        settings.width = static_cast<uint16_t>(width);
        settings.height = static_cast<uint16_t>(height);
    }
    uint64_t bitrate = 0;
    if (ReadWholeNumber(*value, "bitrate_kbps", kBitrateMaxKbps, bitrate) && bitrate >= kBitrateMinKbps) {
        settings.bitrate_kbps = static_cast<uint32_t>(bitrate);
    }
    return settings;
}

bool SaveSettings(const std::filesystem::path& path, const Settings& s) {
    std::error_code ec;
    const std::filesystem::path dir = path.parent_path();
    if (!dir.empty()) std::filesystem::create_directories(dir, ec);

    nn::json::Value value;
    value.SetString("host", s.host);
    value.SetStringArray("recent_hosts", s.recent_hosts);
    value.SetString("display_mode", s.display_mode == DisplayMode::kVirtualDisplay ? "virtual" : "physical");
    value.SetNumber("width", s.width);
    value.SetNumber("height", s.height);
    value.SetNumber("fps", s.fps);
    value.SetNumber("fec_percent", s.fec_percent);
    value.SetNumber("bitrate_kbps", static_cast<double>(s.bitrate_kbps));
    value.SetBool("audio_enabled", s.audio_enabled);
    value.SetBool("tcp_media", s.tcp_media);
    value.SetNumber("codec", static_cast<double>(s.codec));

    std::filesystem::path tmp = path;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out << value.Dump();
        out.flush();
        if (!out) {
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }

    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        // rename() replaces an existing file on Windows, but if that was refused (file locked by
        // another reader), drop the old file and retry once. Until it lands, LoadSettings sees the
        // default, which is harmless.
        std::filesystem::remove(path, ec);
        std::filesystem::rename(tmp, path, ec);
    }
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
}

void RememberHost(Settings& s, const std::string& host) {
    const size_t begin = host.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return;
    const size_t end = host.find_last_not_of(" \t\r\n");
    const std::string trimmed = host.substr(begin, end - begin + 1);

    auto& hosts = s.recent_hosts;
    hosts.erase(std::remove(hosts.begin(), hosts.end(), trimmed), hosts.end());
    hosts.insert(hosts.begin(), trimmed);
    if (hosts.size() > kMaxRecentHosts) hosts.resize(kMaxRecentHosts);
    s.host = trimmed;
}

std::optional<uint32_t> ParseBitrateKbps(std::wstring_view text) {
    double mbps = 0.0;
    if (!ParseNonNegativeDecimal(Trim(text), mbps)) return std::nullopt;
    // Judge the range on the rounded result, so the bounds themselves (10 and 300) are accepted.
    const double rounded = std::floor(mbps * 1000.0 + 0.5);
    if (rounded < static_cast<double>(kBitrateMinKbps) || rounded > static_cast<double>(kBitrateMaxKbps)) {
        return std::nullopt;
    }
    return static_cast<uint32_t>(rounded);
}

} // namespace nn::client
