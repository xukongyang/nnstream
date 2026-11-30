#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace nn::client {

enum class DisplayMode { kPhysicalPrimary, kVirtualDisplay };

struct Settings {
    std::string host = "127.0.0.1";            // last connected host address; pre-filled default
    std::vector<std::string> recent_hosts;     // most recent first, deduplicated, at most kMaxRecentHosts
    DisplayMode display_mode = DisplayMode::kPhysicalPrimary;
    uint16_t width = 1920, height = 1080;      // only used with DisplayMode::kVirtualDisplay
    uint16_t fps = 30, fec_percent = 10;
    uint32_t bitrate_kbps = 30000;
    uint8_t codec = 1;                         // nn::proto::CodecType; 1 = Hevc8Bit (the default pick)
    bool audio_enabled = true;
    bool tcp_media = true;                   // media inside the TCP control connection (SSH tunnels etc.);
                                             // the planned main use, so it starts checked
};

inline constexpr size_t kMaxRecentHosts = 5;
inline constexpr uint16_t kFpsChoices[] = {30, 60, 120};
inline constexpr uint16_t kFecChoices[] = {0, 10, 15, 20};
inline constexpr uint16_t kResolutionChoices[][2] = {{1920, 1080}, {2560, 1440}, {3840, 2160}};
inline constexpr uint32_t kBitrateMinKbps = 5000, kBitrateMaxKbps = 300000, kBitrateDefaultKbps = 30000;

// %APPDATA%\nnStream\client.json
std::filesystem::path DefaultSettingsPath();

// A missing, corrupt or hand-edited file yields the default for each field that is absent or
// outside its allowed choices, so one bad value never costs the user the rest of their settings.
Settings LoadSettings(const std::filesystem::path& path);

// Writes <path>.tmp first and then replaces <path>, so an interrupted save cannot leave a
// truncated file behind. Creates missing directories. Returns false if the file could not be written.
bool SaveSettings(const std::filesystem::path& path, const Settings& s);

// Trims the address, moves it to the front of recent_hosts (deduplicated, trimmed to
// kMaxRecentHosts) and records it as the current host. A blank address changes nothing.
void RememberHost(Settings& s, const std::string& host);

// User-typed bitrate in Mbps → kbps, or nullopt when the text is not a number or falls outside
// [kBitrateMinKbps, kBitrateMaxKbps]. Surrounding whitespace is tolerated.
std::optional<uint32_t> ParseBitrateKbps(std::wstring_view text);

} // namespace nn::client
