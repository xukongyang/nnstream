#include "log.hpp"

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <string>

namespace nn::client {

void AppendLog(std::string_view line) {
    char path[MAX_PATH]{};
    if (!GetTempPathA(MAX_PATH, path)) return;
    std::string file = std::string(path) + "nnstream-client.log";

    FILE* f = nullptr;
    if (fopen_s(&f, file.c_str(), "a") != 0 || !f) return;
    const auto now = std::chrono::system_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
    std::tm local{};
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    localtime_s(&local, &t);
    char stamp[32];
    std::snprintf(stamp, sizeof(stamp), "%02d:%02d:%02d.%03d", local.tm_hour, local.tm_min, local.tm_sec,
                  static_cast<int>(ms));
    std::fprintf(f, "[%s] %.*s\n", stamp, static_cast<int>(line.size()), line.data());
    std::fflush(f);
    std::fclose(f);
}

} // namespace nn::client
