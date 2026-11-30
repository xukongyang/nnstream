#include "app.hpp"
#include "audio_jitter.hpp"
#include "fake_host.hpp"
#include "input.hpp"
#include "json_min.hpp"
#include "layout.hpp"
#include "messages.hpp"
#include "nnstream/protocol.hpp"
#include "nnstream/video_packetizer.hpp"
#include "session.hpp"
#include "settings.hpp"
#include "version.hpp"
#include "video_decoder.hpp"
#include "video_renderer.hpp"

#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <random>
#include <string>
#include <thread>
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

// Optional argv[1]: only run the tests whose name contains this text.
const char* g_filter = "";

#define NN_RUN_TEST(name)                                                                                   \
    do {                                                                                                    \
        if (g_filter[0] != '\0' && std::strstr(#name, g_filter) == nullptr) break;                          \
        const auto started = std::chrono::steady_clock::now();                                              \
        name();                                                                                             \
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(                      \
                                    std::chrono::steady_clock::now() - started)                              \
                                    .count();                                                               \
        std::cout << "[PASS] " #name " (" << elapsed_ms << " ms)\n";                                        \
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
    NN_CHECK(nn::client::VersionLine() == "nnStream Client 0.2.2");
    NN_CHECK(nn::client::VersionLine() == std::string("nnStream Client ") + nn::client::kClientVersion);
}

void ParseCommandLineAcceptsAllFlags() {
    Args args{L"--headless",  L"--host",       L"127.0.0.1",     L"--seconds",    L"3",           L"--no-audio",
              L"--fps",      L"30",           L"--fec",         L"0",            L"--bitrate-mbps", L"50",
              L"--vdd",      L"--width",      L"2560",          L"--height",     L"1440",        L"--keep-active"};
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
    NN_CHECK(opt.keep_active);
    NN_CHECK(opt.control_port == 48990); // --port not given: the default
    // Flags that were not given keep their defaults.
    NN_CHECK(!opt.no_input);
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

void ParseCommandLineAcceptsPort() {
    Args args{L"--connect", L"127.0.0.1", L"--port", L"48999", L"--tcp-media"};
    const LaunchOptions opt = nn::client::ParseCommandLine(args.argc(), args.argv());
    NN_CHECK(opt.error.empty());
    NN_CHECK(opt.control_port == 48999);
    NN_CHECK(opt.use_tcp_media);
    // A port that overflows uint16 is rejected up front instead of wrapping.
    Args bad{L"--connect", L"127.0.0.1", L"--port", L"70000"};
    NN_CHECK(!nn::client::ParseCommandLine(bad.argc(), bad.argv()).error.empty());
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
    Args args{L"--connect", L"192.168.1.10", L"--no-input"};
    const LaunchOptions opt = nn::client::ParseCommandLine(args.argc(), args.argv());
    NN_CHECK(opt.error.empty());
    NN_CHECK(opt.mode == LaunchOptions::Mode::kDirect);
    NN_CHECK(opt.host == "192.168.1.10");
    NN_CHECK(opt.no_input);
}

void JsonRoundTrip() {
    nn::json::Value v;
    v.SetString("host", "192.168.1.10");
    v.SetString("name", "中文 \"引号\" \\ 换行\n");
    v.SetNumber("fps", 60);
    v.SetBool("audio", true);
    v.SetStringArray("hosts", {"a", "b"});

    // Compact: no whitespace is inserted between tokens. (The embedded newline and tab are
    // escaped on output, so no literal control byte may appear either.)
    const std::string dumped = v.Dump();
    NN_CHECK(dumped.find("\": \"") == std::string::npos);
    NN_CHECK(dumped.find("\", \"") == std::string::npos);
    NN_CHECK(dumped.find('\n') == std::string::npos);
    NN_CHECK(dumped.find('\t') == std::string::npos);
    // Non-ASCII text is emitted verbatim so the settings file stays human-readable.
    NN_CHECK(dumped.find("中文") != std::string::npos);

    const auto back = nn::json::Value::Parse(dumped);
    NN_CHECK(back.has_value());
    NN_CHECK(back->GetString("host", "") == "192.168.1.10");
    NN_CHECK(back->GetString("name", "") == "中文 \"引号\" \\ 换行\n");
    NN_CHECK(back->GetNumber("fps", 0) == 60);
    NN_CHECK(back->GetBool("audio", false));
    NN_CHECK(back->GetStringArray("hosts") == std::vector<std::string>({"a", "b"}));
}

void JsonParseRejectsMalformed() {
    NN_CHECK(!nn::json::Value::Parse(R"({"a":1)").has_value());     // truncated object
    NN_CHECK(!nn::json::Value::Parse(R"({"a":1}x)").has_value());   // trailing garbage
    // Kept out of the NN_CHECK argument: stringizing a raw string literal trips MSVC's
    // traditional preprocessor (C4129 on the backslash inside it).
    const std::string invalid_escape = R"({"a":"\q"})";
    NN_CHECK(!nn::json::Value::Parse(invalid_escape).has_value());
    NN_CHECK(!nn::json::Value::Parse("[1,2]").has_value());         // top level is not an object
    NN_CHECK(!nn::json::Value::Parse("").has_value());
    NN_CHECK(!nn::json::Value::Parse(R"({"a":tru})").has_value());  // truncated literal
    NN_CHECK(!nn::json::Value::Parse(R"({"a":1,)})").has_value());  // trailing comma
    NN_CHECK(!nn::json::Value::Parse(R"({"a":{"b":1}})").has_value()); // nested object: unsupported
    NN_CHECK(!nn::json::Value::Parse(R"({"a":[1,2]})").has_value());   // non-string array: unsupported
}

void JsonTypeMismatchFallsBack() {
    const auto v = nn::json::Value::Parse(R"({"n":"60","s":5,"z":null,"arr":["x"]})");
    NN_CHECK(v.has_value());
    NN_CHECK(v->GetNumber("n", 7) == 7);           // string where a number was asked for
    NN_CHECK(v->GetString("s", "x") == "x");       // number where a string was asked for
    NN_CHECK(!v->GetBool("s", false));             // number where a bool was asked for
    NN_CHECK(v->GetStringArray("arr") == std::vector<std::string>({"x"}));
    NN_CHECK(v->GetStringArray("s").empty());      // scalar where an array was asked for
    NN_CHECK(v->GetString("missing", "fallback") == "fallback");
    NN_CHECK(v->GetNumber("missing", 1.5) == 1.5);
    NN_CHECK(!v->GetBool("missing", false));
    NN_CHECK(!v->Has("missing"));
    // null counts as absent.
    NN_CHECK(!v->Has("z"));
    NN_CHECK(v->GetString("z", "fallback") == "fallback");
    NN_CHECK(v->Has("n"));
}

// A fresh scratch directory under the system temp dir, so tests never touch the real settings file.
std::filesystem::path MakeTempDir() {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    auto dir = std::filesystem::temp_directory_path() / ("nnstream_client_tests_" + std::to_string(stamp));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

void WriteText(const std::filesystem::path& path, std::string_view text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    NN_CHECK_MSG(out.is_open(), "test fixture could not be created");
    out << text;
    out.flush();
    NN_CHECK_MSG(out.good(), "test fixture could not be written");
}

bool IsDefault(const nn::client::Settings& s) {
    return s.host.empty() && s.recent_hosts.empty() && s.display_mode == nn::client::DisplayMode::kPhysicalPrimary &&
           s.width == 1920 && s.height == 1080 && s.fps == 60 && s.fec_percent == 10 && s.bitrate_kbps == 30000 &&
           s.audio_enabled && !s.tcp_media;
}

void SettingsRoundTrip() {
    const auto dir = MakeTempDir();
    const auto path = dir / "sub" / "client.json"; // "sub" does not exist yet: SaveSettings must create it
    nn::client::Settings saved;
    saved.host = "192.168.1.10";
    saved.recent_hosts = {"b", "a"};
    saved.display_mode = nn::client::DisplayMode::kVirtualDisplay;
    saved.width = 2560;
    saved.height = 1440;
    saved.fps = 120;
    saved.fec_percent = 20;
    saved.bitrate_kbps = 80000;
    saved.audio_enabled = false;
    saved.tcp_media = true;
    NN_CHECK(nn::client::SaveSettings(path, saved));
    NN_CHECK(std::filesystem::exists(path));

    const auto loaded = nn::client::LoadSettings(path);
    NN_CHECK(loaded.host == saved.host);
    NN_CHECK(loaded.recent_hosts == saved.recent_hosts);
    NN_CHECK(loaded.display_mode == nn::client::DisplayMode::kVirtualDisplay);
    NN_CHECK(loaded.width == 2560 && loaded.height == 1440);
    NN_CHECK(loaded.fps == 120 && loaded.fec_percent == 20);
    NN_CHECK(loaded.bitrate_kbps == 80000);
    NN_CHECK(!loaded.audio_enabled);
    NN_CHECK(loaded.tcp_media);

    // Saving again over the existing file must succeed as well.
    saved.fps = 30;
    NN_CHECK(nn::client::SaveSettings(path, saved));
    NN_CHECK(nn::client::LoadSettings(path).fps == 30);
    std::filesystem::remove_all(dir);
}

void SettingsLoadFallsBackToDefaults() {
    const auto dir = MakeTempDir();
    const auto missing = nn::client::LoadSettings(dir / "nope" / "client.json");
    NN_CHECK(IsDefault(missing));

    const auto path = dir / "client.json";
    // Out-of-range values fall back field by field; valid fields are kept.
    WriteText(path,
              R"({"fps":45,"bitrate_kbps":5000,"width":1234,"height":567,"fec_percent":7,"display_mode":"weird","host":"kept"})");
    const auto bad = nn::client::LoadSettings(path);
    NN_CHECK(bad.fps == 60 && bad.bitrate_kbps == 30000 && bad.fec_percent == 10);
    NN_CHECK(bad.width == 1920 && bad.height == 1080);
    NN_CHECK(bad.display_mode == nn::client::DisplayMode::kPhysicalPrimary);
    NN_CHECK(bad.host == "kept");

    // Each resolution number is a valid choice, but not as a pair.
    WriteText(path, R"({"width":1920,"height":1440})");
    const auto mixed = nn::client::LoadSettings(path);
    NN_CHECK(mixed.width == 1920 && mixed.height == 1080);

    // Right number, wrong type.
    WriteText(path, R"({"fps":"120","audio_enabled":"yes"})");
    const auto typed = nn::client::LoadSettings(path);
    NN_CHECK(typed.fps == 60 && typed.audio_enabled);

    // The bitrate bounds themselves are accepted.
    WriteText(path, R"({"bitrate_kbps":10000})");
    NN_CHECK(nn::client::LoadSettings(path).bitrate_kbps == 10000);
    WriteText(path, R"({"bitrate_kbps":300000})");
    NN_CHECK(nn::client::LoadSettings(path).bitrate_kbps == 300000);

    WriteText(path, "not json");
    NN_CHECK(IsDefault(nn::client::LoadSettings(path)));
    WriteText(path, "{}");
    NN_CHECK(IsDefault(nn::client::LoadSettings(path)));
    WriteText(path, "");
    NN_CHECK(IsDefault(nn::client::LoadSettings(path)));
    std::filesystem::remove_all(dir);
}

void RememberHostDedupesAndTrims() {
    nn::client::Settings s;
    for (const char* host : {"a", "b", "c", "a", "d", "e", "f"}) {
        nn::client::RememberHost(s, host);
    }
    NN_CHECK(s.recent_hosts == std::vector<std::string>({"f", "e", "d", "a", "c"}));
    NN_CHECK(s.host == "f");

    // A blank address changes nothing.
    nn::client::RememberHost(s, "   ");
    nn::client::RememberHost(s, "");
    NN_CHECK(s.recent_hosts == std::vector<std::string>({"f", "e", "d", "a", "c"}));
    NN_CHECK(s.host == "f");

    // Surrounding whitespace is not part of the address.
    nn::client::RememberHost(s, "  a \t");
    NN_CHECK(s.recent_hosts.front() == "a");
    NN_CHECK(s.host == "a");
    NN_CHECK(s.recent_hosts.size() == nn::client::kMaxRecentHosts);
    NN_CHECK(s.recent_hosts == std::vector<std::string>({"a", "f", "e", "d", "c"}));
}

void ParseBitrateRejectsBadInput() {
    NN_CHECK(nn::client::ParseBitrateKbps(L"30").value_or(0) == 30000);
    NN_CHECK(nn::client::ParseBitrateKbps(L" 50 ").value_or(0) == 50000);
    NN_CHECK(nn::client::ParseBitrateKbps(L"30.5").value_or(0) == 30500);
    NN_CHECK(nn::client::ParseBitrateKbps(L"10").value_or(0) == 10000);   // lower bound
    NN_CHECK(nn::client::ParseBitrateKbps(L"300").value_or(0) == 300000); // upper bound
    for (const wchar_t* bad : {L"", L"abc", L"9", L"301", L"-5", L"3 0", L"30Mbps", L"1.2.3", L".5", L"5."}) {
        // NN_CHECK_MSG prints through a narrow stream, so the label is converted first (ASCII only).
        std::string label;
        for (const wchar_t* p = bad; *p; ++p) label += static_cast<char>(*p);
        NN_CHECK_MSG(!nn::client::ParseBitrateKbps(bad).has_value(), label);
    }
}

std::string Utf8(const std::wstring& wide) {
    const int len = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string out(len > 1 ? static_cast<size_t>(len - 1) : 0, '\0');
    if (!out.empty()) WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, out.data(), len, nullptr, nullptr);
    return out;
}

constexpr uint16_t kMsgClientHello = static_cast<uint16_t>(nn::proto::ControlMsgType::ClientHello);
constexpr uint16_t kMsgStartStream = static_cast<uint16_t>(nn::proto::ControlMsgType::StartStream);
constexpr uint16_t kMsgStopStream = static_cast<uint16_t>(nn::proto::ControlMsgType::StopStream);
constexpr uint16_t kMsgMediaPacket = static_cast<uint16_t>(nn::proto::ControlMsgType::MediaPacket);
constexpr uint8_t kUdpKeyEvent = static_cast<uint8_t>(nn::proto::UdpPacketType::KeyEvent);
constexpr uint8_t kUdpMouseMoveAbs = static_cast<uint8_t>(nn::proto::UdpPacketType::MouseMoveAbs);
constexpr uint8_t kUdpMouseButton = static_cast<uint8_t>(nn::proto::UdpPacketType::MouseButton);
constexpr uint8_t kUdpMouseWheel = static_cast<uint8_t>(nn::proto::UdpPacketType::MouseWheel);

// Connects to the fake host and returns its decoded StartStream payload. Fails the test when the
// handshake does not succeed.
nn::proto::StreamConfig ConnectAndCaptureStartStream(nn::client::Session& session, nn::test::FakeHost& host,
                                                      const nn::client::SessionConfig& cfg) {
    std::wstring message;
    const auto err = session.Connect("127.0.0.1", host.control_port(), host.media_port(), cfg, {}, message);
    NN_CHECK_MSG(err == nn::client::ConnectError::kNone, Utf8(message));
    NN_CHECK(session.IsConnected());
    std::vector<uint8_t> payload;
    NN_CHECK(host.WaitControl(kMsgStartStream, &payload, 2000));
    NN_CHECK(payload.size() == sizeof(nn::proto::StreamConfig));
    nn::proto::StreamConfig sc{};
    std::memcpy(&sc, payload.data(), sizeof(sc));
    return sc;
}

void ConnectSendsHelloAndStartStream() {
    nn::test::FakeHost host;
    NN_CHECK(host.Start("normal"));
    nn::client::Session session;
    const nn::client::SessionConfig cfg{1920, 1080, 30, 0, 20000, false, false};
    const auto sc = ConnectAndCaptureStartStream(session, host, cfg);
    NN_CHECK(sc.width == 1920 && sc.height == 1080);
    NN_CHECK(sc.fps == 30 && sc.fec_percent == 0 && sc.bitrate_kbps == 20000);
    NN_CHECK(sc.codec == static_cast<uint8_t>(nn::proto::CodecType::Hevc8Bit));
    NN_CHECK(sc.intra_refresh_frames == 30);
    NN_CHECK(sc.flags == nn::proto::kConfigNone);

    std::vector<uint8_t> payload;
    NN_CHECK(host.WaitControl(kMsgClientHello, &payload, 2000));
    NN_CHECK(payload.size() == sizeof(nn::proto::ClientHello));
    nn::proto::ClientHello hello{};
    std::memcpy(&hello, payload.data(), sizeof(hello));
    NN_CHECK(hello.protocol_version == nn::proto::kProtocolVersion);
    NN_CHECK(std::string(hello.client_name) == "nnStream-Windows");

    // client_udp_port must be the port the client's later UDP traffic really comes from.
    session.SendKey(0x1E, 'A', true, false);
    NN_CHECK(host.WaitUdp(kUdpKeyEvent, nullptr, 2000));
    NN_CHECK(hello.client_udp_port != 0);
    NN_CHECK(hello.client_udp_port == host.last_udp_src_port());

    NN_CHECK(session.server_info().gpu_name == "FakeGPU");
    NN_CHECK(session.server_info().has_virtual_display_driver);
    NN_CHECK(session.server_info().udp_port == host.media_port());
}

void StartStreamFlagsFollowConfig() {
    struct Case {
        bool audio;
        bool virtual_display;
        uint32_t expected_flags;
    };
    const Case cases[] = {
        {true, false, nn::proto::kConfigAudioEnabled},
        {true, true, nn::proto::kConfigAudioEnabled | nn::proto::kConfigUseVirtualDisplay | nn::proto::kConfigExclusiveVirtualDisplay},
        {false, false, nn::proto::kConfigNone},
    };
    for (const Case& c : cases) {
        nn::test::FakeHost host;
        NN_CHECK(host.Start("normal"));
        nn::client::Session session;
        nn::client::SessionConfig cfg{};
        cfg.audio_enabled = c.audio;
        cfg.use_virtual_display = c.virtual_display;
        const auto sc = ConnectAndCaptureStartStream(session, host, cfg);
        NN_CHECK(sc.flags == c.expected_flags);
        // The client never asks for HDR, a locally rendered cursor, or gamepad passthrough.
        NN_CHECK((sc.flags & (nn::proto::kConfigHdrEnabled | nn::proto::kConfigLocalCursorEnabled |
                              nn::proto::kConfigGamepadEnabled)) == 0);
    }
}

void ConnectRejectsEmptyAndUnresolvableHost() {
    nn::client::Session session;
    std::wstring message;
    NN_CHECK(session.Connect("", 48990, 48991, {}, {}, message) == nn::client::ConnectError::kEmptyHost);
    NN_CHECK(!session.IsConnected());
    NN_CHECK(message == L"请输入主机地址");

    message.clear();
    NN_CHECK(session.Connect("no.such.host.invalid", 48990, 48991, {}, {}, message) ==
             nn::client::ConnectError::kResolveFailed);
    NN_CHECK(!session.IsConnected());
    NN_CHECK(message.find(L"no.such.host.invalid") != std::wstring::npos);
}

void ConnectTimesOutWhenHostIsSilent() {
    nn::test::FakeHost host;
    NN_CHECK(host.Start("silent"));
    nn::client::Session session;
    std::wstring message;
    const auto begin = std::chrono::steady_clock::now();
    const auto err = session.Connect("127.0.0.1", host.control_port(), host.media_port(), {}, {}, message);
    const auto elapsed = std::chrono::steady_clock::now() - begin;
    NN_CHECK(err == nn::client::ConnectError::kHandshakeTimeout);
    NN_CHECK(!session.IsConnected());
    NN_CHECK(elapsed >= std::chrono::milliseconds(3500) && elapsed <= std::chrono::milliseconds(6000));
    NN_CHECK(message.find(L"超时") != std::wstring::npos);
    // The user is told that a busy host looks the same as a silent one.
    NN_CHECK(message.find(L"另一个客户端") != std::wstring::npos);
}

void ConnectRejectsVersionMismatch() {
    nn::test::FakeHost host;
    NN_CHECK(host.Start("badversion"));
    nn::client::Session session;
    std::wstring message;
    const auto err = session.Connect("127.0.0.1", host.control_port(), host.media_port(), {}, {}, message);
    NN_CHECK(err == nn::client::ConnectError::kVersionMismatch);
    NN_CHECK(!session.IsConnected());
    NN_CHECK(message.find(L"版本") != std::wstring::npos);
}

void ConnectFailsWhenNothingListens() {
    // An unused loopback port. Windows reports the refusal after retrying the connection for
    // about two seconds; the point is that it fails before the 4 s connect deadline and that
    // the user is told why.
    nn::client::Session session;
    std::wstring message;
    const auto begin = std::chrono::steady_clock::now();
    const auto err = session.Connect("127.0.0.1", 1, 48991, {}, {}, message);
    const auto elapsed = std::chrono::steady_clock::now() - begin;
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
    NN_CHECK_MSG(err == nn::client::ConnectError::kConnectFailed,
                 std::string("err=") + std::to_string(static_cast<int>(err)) + " msg=" + Utf8(message));
    NN_CHECK_MSG(elapsed < std::chrono::milliseconds(3500),
                 std::string("took ") + std::to_string(elapsed_ms) + " ms, message: " + Utf8(message));
    NN_CHECK(message.find(L"127.0.0.1") != std::wstring::npos);
    NN_CHECK(message.find(L"10061") != std::wstring::npos); // WSAECONNREFUSED, surfaced to the user
    NN_CHECK(message.find(L"48990") != std::wstring::npos); // the port the user must open
    NN_CHECK(!session.IsConnected());
}

void InputPacketsReachHostUdp() {
    nn::test::FakeHost host;
    NN_CHECK(host.Start("normal"));
    nn::client::Session session;
    ConnectAndCaptureStartStream(session, host, {});

    session.SendKey(0x1E, 'A', true, false);
    session.SendKey(0x1E, 'A', false, false);
    session.SendMouseAbs(32768, 16384);
    session.SendMouseButton(nn::proto::kMouseLeft, true);
    session.SendMouseButton(nn::proto::kMouseLeft, false);
    session.SendMouseWheel(0, 120);

    std::vector<uint8_t> body;
    NN_CHECK(host.WaitUdp(kUdpKeyEvent, &body, 2000));
    NN_CHECK(body.size() == sizeof(nn::proto::KeyEventPacket));
    nn::proto::KeyEventPacket key_down{};
    std::memcpy(&key_down, body.data(), sizeof(key_down));
    NN_CHECK(key_down.scancode == 0x1E && key_down.vk_code == 'A');
    NN_CHECK(key_down.pressed == 1 && key_down.extended == 0);
    const uint32_t seq0 = key_down.seq;
    NN_CHECK(seq0 != 0);

    NN_CHECK(host.WaitUdp(kUdpKeyEvent, &body, 2000));
    nn::proto::KeyEventPacket key_up{};
    std::memcpy(&key_up, body.data(), sizeof(key_up));
    NN_CHECK(key_up.pressed == 0 && key_up.scancode == 0x1E);
    NN_CHECK(key_up.seq == seq0 + 1);

    NN_CHECK(host.WaitUdp(kUdpMouseMoveAbs, &body, 2000));
    nn::proto::MouseMoveAbsPacket move{};
    std::memcpy(&move, body.data(), sizeof(move));
    NN_CHECK(move.norm_x == 32768 && move.norm_y == 16384);
    NN_CHECK(move.seq == seq0 + 2);

    NN_CHECK(host.WaitUdp(kUdpMouseButton, &body, 2000));
    nn::proto::MouseButtonPacket button{};
    std::memcpy(&button, body.data(), sizeof(button));
    NN_CHECK(button.button == nn::proto::kMouseLeft && button.pressed == 1);
    NN_CHECK(button.seq == seq0 + 3);

    NN_CHECK(host.WaitUdp(kUdpMouseButton, &body, 2000));
    std::memcpy(&button, body.data(), sizeof(button));
    NN_CHECK(button.pressed == 0);
    NN_CHECK(button.seq == seq0 + 4);

    NN_CHECK(host.WaitUdp(kUdpMouseWheel, &body, 2000));
    nn::proto::MouseWheelPacket wheel{};
    std::memcpy(&wheel, body.data(), sizeof(wheel));
    NN_CHECK(wheel.delta_x == 0 && wheel.delta_y == 120);
    NN_CHECK(wheel.seq == seq0 + 5);
}

void DisconnectIsPromptOnceTrafficHasFlowed() {
    // Regression: on Windows shutdown() does not wake a receive thread that is already blocked
    // in recv(), so Disconnect() used to sit for the stack's 120 s half-close timeout whenever
    // the receive thread had started waiting (i.e. whenever any traffic had flowed).
    nn::test::FakeHost host;
    NN_CHECK(host.Start("normal"));
    nn::client::Session session;
    ConnectAndCaptureStartStream(session, host, {});
    session.SendKey(0x1E, 'A', true, false);
    NN_CHECK(host.WaitUdp(kUdpKeyEvent, nullptr, 2000));
    std::this_thread::sleep_for(std::chrono::milliseconds(700)); // receive thread is blocked, a Ping has gone out
    const auto begin = std::chrono::steady_clock::now();
    session.Disconnect();
    const auto elapsed = std::chrono::steady_clock::now() - begin;
    NN_CHECK_MSG(elapsed < std::chrono::milliseconds(2000), "Disconnect took too long after traffic flowed");
    NN_CHECK(!session.IsConnected());
}

void DisconnectSendsStopStream() {
    nn::test::FakeHost host;
    NN_CHECK(host.Start("normal"));
    nn::client::Session session;
    ConnectAndCaptureStartStream(session, host, {});
    session.Disconnect();
    NN_CHECK(!session.IsConnected());
    std::vector<uint8_t> payload;
    NN_CHECK(host.WaitControl(kMsgStopStream, &payload, 2000));
    NN_CHECK(payload.empty());
    // Disconnect is idempotent.
    session.Disconnect();
    NN_CHECK(!session.IsConnected());
}

// ---- TCP media mode (ControlMsgType::MediaPacket over the control connection) ----

void LoopbackHostDetection() {
    for (const char* loopback : {"127.0.0.1", "127.5.6.7", "LOCALHOST", "localhost", "LocalHost"}) {
        NN_CHECK_MSG(nn::client::IsLoopbackHost(loopback), loopback);
    }
    for (const char* remote : {"192.168.1.10", "localhost.example", "", "1.127.0.1", "0127.0.0.1"}) {
        NN_CHECK_MSG(!nn::client::IsLoopbackHost(remote), remote);
    }
}

void ConnectErrorTextCoversAllValues() {
    const nn::client::ConnectError errors[] = {
        nn::client::ConnectError::kEmptyHost,      nn::client::ConnectError::kResolveFailed,
        nn::client::ConnectError::kConnectFailed,  nn::client::ConnectError::kHandshakeTimeout,
        nn::client::ConnectError::kVersionMismatch, nn::client::ConnectError::kClosedByHost,
    };
    const std::wstring host = L"192.168.1.10";
    const std::wstring detail = L"WSA 10061";
    std::vector<std::wstring> seen;
    for (const auto error : errors) {
        const std::wstring text = nn::client::ConnectErrorText(error, host, detail);
        NN_CHECK(!text.empty());
        // No unfilled "<host>" / "<detail>" placeholder is ever shown to the user.
        NN_CHECK(text.find(L'<') == std::wstring::npos && text.find(L'>') == std::wstring::npos);
        for (const auto& previous : seen) NN_CHECK(previous != text);
        seen.push_back(text);
    }
    NN_CHECK(nn::client::ConnectErrorText(nn::client::ConnectError::kNone, host, detail).empty());
    NN_CHECK(nn::client::ConnectErrorText(nn::client::ConnectError::kResolveFailed, host, L"").find(host) !=
             std::wstring::npos);
    const std::wstring connect_failed = nn::client::ConnectErrorText(nn::client::ConnectError::kConnectFailed, host, detail);
    NN_CHECK(connect_failed.find(host) != std::wstring::npos && connect_failed.find(detail) != std::wstring::npos);
}

// ---- Session receive path ----

constexpr uint8_t kUdpVideoShard = static_cast<uint8_t>(nn::proto::UdpPacketType::VideoShard);
constexpr uint8_t kUdpAudioFrame = static_cast<uint8_t>(nn::proto::UdpPacketType::AudioFrame);
constexpr uint8_t kUdpVideoFeedback = static_cast<uint8_t>(nn::proto::UdpPacketType::VideoFeedback);
constexpr uint16_t kMsgServerError = static_cast<uint16_t>(nn::proto::ControlMsgType::ServerError);
constexpr uint16_t kMsgGamepadRumble = static_cast<uint16_t>(nn::proto::ControlMsgType::GamepadRumble);
constexpr uint16_t kMsgCursorShape = static_cast<uint16_t>(nn::proto::ControlMsgType::CursorShapeUpdate);
constexpr uint16_t kMsgDisplayColor = static_cast<uint16_t>(nn::proto::ControlMsgType::DisplayColorInfo);

// Records everything the session callbacks deliver, with a condition variable to wait on.
struct CallbackLog {
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<nn::client::VideoFrame> video;
    std::vector<size_t> audio_frames;
    std::vector<int16_t> first_audio_samples; // first 8 samples of the first audio callback
    std::vector<std::wstring> disconnects;
};

nn::client::SessionCallbacks MakeCallbacks(CallbackLog& log) {
    nn::client::SessionCallbacks callbacks;
    callbacks.on_video_frame = [&log](nn::client::VideoFrame&& frame) {
        std::lock_guard<std::mutex> lock(log.mutex);
        log.video.push_back(std::move(frame));
        log.cv.notify_all();
    };
    callbacks.on_audio = [&log](const int16_t* pcm, size_t frames) {
        std::lock_guard<std::mutex> lock(log.mutex);
        log.audio_frames.push_back(frames);
        if (log.first_audio_samples.empty()) {
            for (size_t i = 0; i < frames && i < 8; ++i) log.first_audio_samples.push_back(pcm[i]);
        }
        log.cv.notify_all();
    };
    callbacks.on_disconnected = [&log](std::wstring reason) {
        std::lock_guard<std::mutex> lock(log.mutex);
        log.disconnects.push_back(std::move(reason));
        log.cv.notify_all();
    };
    return callbacks;
}

// Blocks until ready() holds (evaluated under the log's lock) or the timeout expires.
template <typename Predicate>
bool WaitFor(CallbackLog& log, Predicate ready, int timeout_ms) {
    std::unique_lock<std::mutex> lock(log.mutex);
    return log.cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return ready(); });
}

// Connects with callbacks that record into `log`, then drains StartStream from the host's queue.
void ConnectRecording(nn::client::Session& session, nn::test::FakeHost& host, CallbackLog& log) {
    std::wstring message;
    const auto err = session.Connect("127.0.0.1", host.control_port(), host.media_port(), {}, MakeCallbacks(log), message);
    NN_CHECK_MSG(err == nn::client::ConnectError::kNone, Utf8(message));
    NN_CHECK(host.WaitControl(kMsgStartStream, nullptr, 2000));
}

// Manual tool, not part of the regression suite: unlocks a real host's lock screen by typing
// into it through the nnStream protocol, exercising the host's lock-screen input injection.
// Run explicitly with `nn_client_tests.exe Unlock` and the password in the NN_UNLOCK_PASSWORD
// environment variable (never in code); NN_UNLOCK_HOST overrides the default host. The tool
// never prints the password.
std::string EnvOr(const char* name, const char* fallback) {
    char value[256] = {};
    const DWORD len = GetEnvironmentVariableA(name, value, sizeof(value));
    if (len == 0 || len >= sizeof(value)) return fallback;
    return value;
}

void ManualUnlockHostViaKeys() {
    const std::string password = EnvOr("NN_UNLOCK_PASSWORD", "");
    if (password.empty()) {
        std::cout << "[SKIP] Unlock: set NN_UNLOCK_PASSWORD (env) to use this manual tool\n";
        return;
    }
    const std::string host = EnvOr("NN_UNLOCK_HOST", "192.168.1.128");

    nn::client::Session session;
    CallbackLog log;
    std::wstring message;
    const auto err =
        session.Connect(host, nn::proto::kDefaultControlPort, nn::proto::kDefaultMediaPort, {}, MakeCallbacks(log), message);
    NN_CHECK_MSG(err == nn::client::ConnectError::kNone, Utf8(message));
    std::printf("[unlock] connected to %s\n", host.c_str());

    // One key event per physical press. Delays are generous because the lock screen processes
    // input more slowly than an interactive desktop.
    const auto tap = [&](uint16_t scancode, uint16_t vk) {
        session.SendKey(scancode, vk, true, false);
        session.SendKey(scancode, vk, false, false);
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
    };
    const auto shift = [&](bool pressed) {
        session.SendKey(0x2A, 0x10, pressed, false);
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
    };
    // US layout: character → (virtual key, set-1 scancode). Anything else fails loudly instead
    // of typing the wrong key into a password prompt.
    const auto type_char = [&](char c) {
        switch (c) {
            case 'n': tap(0x31, 'N'); break;
            case 'N': shift(true); tap(0x31, 'N'); shift(false); break;
            case '1': tap(0x02, '1'); break;
            case '!': shift(true); tap(0x02, '1'); shift(false); break;
            case '2': tap(0x03, '2'); break;
            case '3': tap(0x04, '3'); break;
            case '4': tap(0x05, '4'); break;
            case '5': tap(0x06, '5'); break;
            case '%': shift(true); tap(0x06, '5'); shift(false); break;
            case '6': tap(0x07, '6'); break;
            case '7': tap(0x08, '7'); break;
            case '8': tap(0x09, '8'); break;
            case '9': tap(0x0A, '9'); break;
            case '0': tap(0x0B, '0'); break;
            default:
                session.Disconnect();
                NN_CHECK_MSG(false, std::string("password contains a character this tool cannot type: ") + c);
        }
    };

    // Frame counts mark how far the sequence got: the logon animation of a successful unlock
    // keeps producing frames for seconds, while a rejected credential only twitches briefly.
    const auto frame_count = [&] {
        std::lock_guard<std::mutex> lock(log.mutex);
        return log.video.size();
    };

    // Reset to the background page first. ESC does that whether the screen is showing the
    // background, a half-typed credential box, or a "wrong password" notice — so the credential
    // page this pass opens is guaranteed clean (the first attempt may have typed a stray space
    // into an already-open credential box).
    const size_t before_reset = frame_count();
    tap(0x01, 0x1B); // Esc
    tap(0x01, 0x1B); // Esc
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    std::printf("[unlock] after Esc reset: %zu -> %zu frames\n", before_reset, frame_count());

    // Wake the credential page and type the password. A Backspace first clears anything that a
    // previous attempt may have left in the box; the typing is deliberately slow because the
    // lock-screen UI drops keystrokes that arrive too fast.
    tap(0x39, 0x20); // space
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    std::printf("[unlock] after wake: %zu frames\n", frame_count());
    for (int i = 0; i < 32; ++i) tap(0x0E, 0x08); // Backspace ×32: clear whatever is in the box
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    for (const char p : password) type_char(p);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    std::printf("[unlock] after typing %zu chars: %zu frames\n", password.size(), frame_count());
    const size_t before_enter = frame_count();
    tap(0x1C, 0x0D); // enter
    std::printf("[unlock] credentials sent; waiting for the desktop to come up...\n");

    // A successful logon animates for seconds (welcome / desktop load); a rejected credential
    // twitches once and goes still.
    for (int second = 0; second < 8; ++second) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        std::printf("[unlock] t+%ds: %zu video frames\n", second + 1, frame_count());
    }
    session.Disconnect();
    const size_t total = frame_count();
    const size_t after_enter = total - before_enter;
    std::printf("[unlock] frames after Enter: %zu (total %zu) — %s\n", after_enter, total,
                after_enter > 15 ? "LOOKS UNLOCKED" : "credentials rejected or PIN page (STILL LOCKED)");
}

// `size` bytes with a non-trivial pattern, so a reassembly mistake cannot go unnoticed.
std::vector<uint8_t> MakeFrameBytes(size_t size) {
    std::vector<uint8_t> data(size);
    for (size_t i = 0; i < size; ++i) data[i] = static_cast<uint8_t>(i * 7 + 3);
    return data;
}

void TcpMediaNegotiatesWhenRequested() {
    nn::test::FakeHost host;
    NN_CHECK(host.Start("normal"));
    nn::client::Session session;
    nn::client::SessionConfig cfg{};
    cfg.use_tcp_media = true;
    std::wstring message;
    const auto err = session.Connect("127.0.0.1", host.control_port(), host.media_port(), cfg, {}, message);
    NN_CHECK_MSG(err == nn::client::ConnectError::kNone, Utf8(message));
    NN_CHECK(session.server_info().tcp_media);
    // Ping/Pong flow over TCP media too, so the RTT stays live in this mode.
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    NN_CHECK(session.StatsSnapshot().rtt_ms > 0.0);
    session.Disconnect();
    NN_CHECK(host.WaitControl(kMsgStopStream, nullptr, 2000));
}

void TcpMediaRejectedWhenHostLacksSupport() {
    nn::test::FakeHost host;
    NN_CHECK(host.Start("legacy")); // echoes no TCP-media capability
    nn::client::Session session;
    nn::client::SessionConfig cfg{};
    cfg.use_tcp_media = true;
    std::wstring message;
    const auto err = session.Connect("127.0.0.1", host.control_port(), host.media_port(), cfg, {}, message);
    NN_CHECK(err == nn::client::ConnectError::kTcpMediaUnsupported);
    NN_CHECK(!session.IsConnected());
    NN_CHECK(message.find(L"TCP") != std::wstring::npos);
}

void KeyTravelsOverTcpMedia() {
    nn::test::FakeHost host;
    NN_CHECK(host.Start("normal"));
    nn::client::Session session;
    CallbackLog log;
    nn::client::SessionConfig cfg{};
    cfg.use_tcp_media = true;
    std::wstring message;
    const auto err =
        session.Connect("127.0.0.1", host.control_port(), host.media_port(), cfg, MakeCallbacks(log), message);
    NN_CHECK_MSG(err == nn::client::ConnectError::kNone, Utf8(message));

    session.SendKey(0x1E, 'A', true, false);
    // Ping packets also travel as MediaPackets (transport noise): skip them until the key shows.
    std::vector<uint8_t> payload;
    bool got_key = false;
    nn::proto::KeyEventPacket key{};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!got_key) {
        if (std::chrono::steady_clock::now() >= deadline) break;
        if (!host.WaitControl(kMsgMediaPacket, &payload, 500)) continue;
        if (payload.size() != sizeof(nn::proto::UdpHeader) + sizeof(nn::proto::KeyEventPacket)) continue;
        const auto* uh = reinterpret_cast<const nn::proto::UdpHeader*>(payload.data());
        if (uh->magic != nn::proto::kMagic || uh->packet_type != kUdpKeyEvent) continue;
        std::memcpy(&key, payload.data() + sizeof(nn::proto::UdpHeader), sizeof(key));
        got_key = true;
    }
    NN_CHECK_MSG(got_key, "no KeyEvent MediaPacket within 2 s");
    NN_CHECK(key.scancode == 0x1E && key.vk_code == 'A' && key.pressed == 1);
}

void VideoShardArrivesOverTcpMedia() {
    nn::test::FakeHost host;
    NN_CHECK(host.Start("normal"));
    nn::client::Session session;
    CallbackLog log;
    nn::client::SessionConfig cfg{};
    cfg.use_tcp_media = true;
    std::wstring message;
    const auto err =
        session.Connect("127.0.0.1", host.control_port(), host.media_port(), cfg, MakeCallbacks(log), message);
    NN_CHECK_MSG(err == nn::client::ConnectError::kNone, Utf8(message));
    NN_CHECK(host.WaitControl(kMsgStartStream, nullptr, 2000));

    const std::vector<uint8_t> frame_data = MakeFrameBytes(4000);
    nn::net::VideoPacketizer packetizer;
    const auto packets = packetizer.Packetize(9, frame_data.data(), frame_data.size(), 777, nn::proto::kVideoFlagIdr,
                                              nn::proto::CodecType::Hevc8Bit, 0, 20000, 30, 0);
    for (const auto& datagram : packets.datagrams) {
        NN_CHECK(host.SendMediaToClient(datagram.bytes.data(), datagram.bytes.size()));
    }

    NN_CHECK(WaitFor(log, [&] { return !log.video.empty(); }, 2000));
    NN_CHECK(log.video.size() == 1);
    NN_CHECK(log.video[0].frame_id == 9);
    NN_CHECK(log.video[0].data == frame_data);
    session.Disconnect();
}

// One AudioFrame datagram carrying `frames` stereo PCM16 samples; sample i of a channel is i - 240.
std::vector<uint8_t> MakeAudioPacket(uint32_t seq, size_t frames) {
    const size_t pcm_bytes = frames * 2 * sizeof(int16_t);
    std::vector<uint8_t> packet(sizeof(nn::proto::UdpHeader) + sizeof(nn::proto::AudioPacketHeader) + pcm_bytes);
    auto* header = reinterpret_cast<nn::proto::UdpHeader*>(packet.data());
    header->magic = nn::proto::kMagic;
    header->packet_type = kUdpAudioFrame;
    header->payload_len = static_cast<uint16_t>(sizeof(nn::proto::AudioPacketHeader) + pcm_bytes);
    auto* audio = reinterpret_cast<nn::proto::AudioPacketHeader*>(packet.data() + sizeof(nn::proto::UdpHeader));
    audio->seq = seq;
    audio->timestamp_us = 999;
    audio->sample_rate = 48000;
    audio->channels = 2;
    audio->format = 2; // PCM16
    auto* pcm = reinterpret_cast<int16_t*>(packet.data() + sizeof(nn::proto::UdpHeader) +
                                           sizeof(nn::proto::AudioPacketHeader));
    for (size_t i = 0; i < frames * 2; ++i) pcm[i] = static_cast<int16_t>(i / 2 - 240);
    return packet;
}

void VideoFrameIsReassembled() {
    nn::test::FakeHost host;
    NN_CHECK(host.Start("normal"));
    nn::client::Session session;
    CallbackLog log;
    ConnectRecording(session, host, log);

    const std::vector<uint8_t> frame_data = MakeFrameBytes(4000);
    nn::net::VideoPacketizer packetizer;
    const auto packets = packetizer.Packetize(7, frame_data.data(), frame_data.size(), 12345,
                                              nn::proto::kVideoFlagIdr, nn::proto::CodecType::Hevc8Bit, 0, 20000, 30, 250);
    NN_CHECK(packets.datagrams.size() > 1);
    for (const auto& datagram : packets.datagrams) {
        host.SendUdpToClient(datagram.bytes.data(), datagram.bytes.size());
    }

    NN_CHECK(WaitFor(log, [&] { return !log.video.empty(); }, 2000));
    NN_CHECK(log.video.size() == 1);
    const auto& frame = log.video[0];
    NN_CHECK(frame.frame_id == 7);
    NN_CHECK(frame.capture_ts_us == 12345);
    NN_CHECK(frame.frame_flags == nn::proto::kVideoFlagIdr);
    NN_CHECK(frame.host_encode_10us == 250);
    NN_CHECK(frame.codec == nn::proto::CodecType::Hevc8Bit);
    NN_CHECK(frame.data == frame_data);
    NN_CHECK(log.disconnects.empty());
}

void LostShardTriggersIdrRequest() {
    nn::test::FakeHost host;
    NN_CHECK(host.Start("normal"));
    nn::client::Session session;
    CallbackLog log;
    ConnectRecording(session, host, log);

    const std::vector<uint8_t> data = MakeFrameBytes(4000);
    nn::net::VideoPacketizer packetizer;
    // Frame 10 arrives without its second shard and cannot be repaired (no FEC parity).
    const auto partial = packetizer.Packetize(10, data.data(), data.size(), 1000, 0,
                                              nn::proto::CodecType::Hevc8Bit, 0, 20000, 30, 0);
    NN_CHECK(partial.datagrams.size() > 1);
    host.SendUdpToClient(partial.datagrams[0].bytes.data(), partial.datagrams[0].bytes.size());
    // The next complete frame evicts the gap, which must make the client ask for a keyframe.
    const auto complete = packetizer.Packetize(11, data.data(), data.size(), 1033, 0,
                                               nn::proto::CodecType::Hevc8Bit, 0, 20000, 30, 0);
    for (const auto& datagram : complete.datagrams) {
        host.SendUdpToClient(datagram.bytes.data(), datagram.bytes.size());
    }

    NN_CHECK(WaitFor(log, [&] { return !log.video.empty(); }, 2000));
    NN_CHECK(log.video.size() == 1);
    NN_CHECK(log.video[0].frame_id == 11);

    std::vector<uint8_t> body;
    NN_CHECK(host.WaitUdp(kUdpVideoFeedback, &body, 2000));
    NN_CHECK(body.size() == sizeof(nn::proto::VideoFeedbackPacket));
    nn::proto::VideoFeedbackPacket feedback{};
    std::memcpy(&feedback, body.data(), sizeof(feedback));
    NN_CHECK(feedback.request_idr == 1);
    NN_CHECK(feedback.lost_frame_id == 10);
}

void AudioFrameIsDelivered() {
    nn::test::FakeHost host;
    NN_CHECK(host.Start("normal"));
    nn::client::Session session;
    CallbackLog log;
    ConnectRecording(session, host, log);

    const std::vector<uint8_t> packet = MakeAudioPacket(3, 240); // 240 frames = 960 bytes
    NN_CHECK(packet.size() == sizeof(nn::proto::UdpHeader) + sizeof(nn::proto::AudioPacketHeader) + 960);
    host.SendUdpToClient(packet.data(), packet.size());

    NN_CHECK(WaitFor(log, [&] { return !log.audio_frames.empty(); }, 2000));
    NN_CHECK(log.audio_frames.size() == 1);
    NN_CHECK(log.audio_frames[0] == 240);
    NN_CHECK(log.first_audio_samples.size() == 8);
    // Both channels carry the same ramp: interleaved sample j is (j / 2) - 240.
    for (size_t j = 0; j < 8; ++j) {
        const auto expected = static_cast<int16_t>(static_cast<int>(j / 2) - 240);
        NN_CHECK(log.first_audio_samples[j] == expected);
    }
}

void PongUpdatesRtt() {
    nn::test::FakeHost host;
    NN_CHECK(host.Start("normal"));
    nn::client::Session session;
    CallbackLog log;
    ConnectRecording(session, host, log);

    // The client pings every 500 ms; two round trips is enough for one smoothed sample.
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    const auto stats = session.StatsSnapshot();
    NN_CHECK(stats.rtt_ms > 0.0);
    NN_CHECK(stats.rtt_ms < 50.0);
}

void TcpCloseInvokesDisconnected() {
    nn::test::FakeHost host;
    NN_CHECK(host.Start("normal"));
    nn::client::Session session;
    CallbackLog log;
    ConnectRecording(session, host, log);

    host.CloseControl();
    NN_CHECK(WaitFor(log, [&] { return !log.disconnects.empty(); }, 2000));
    NN_CHECK(log.disconnects.size() == 1);
    NN_CHECK(log.disconnects[0] == L"与主机的连接已断开");
    NN_CHECK(!session.IsConnected());

    // Reported exactly once, even though the pings keep going out until the owner disconnects.
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    NN_CHECK(log.disconnects.size() == 1);
    session.Disconnect();
}

void MalformedUdpIsIgnored() {
    nn::test::FakeHost host;
    NN_CHECK(host.Start("normal"));
    nn::client::Session session;
    CallbackLog log;
    ConnectRecording(session, host, log);

    // Random junk of every length up to 600 bytes. The first four bytes are zeroed so that by
    // sheer chance none of it can look like the protocol magic.
    std::mt19937 rng(1234);
    std::vector<uint8_t> junk(600);
    for (int i = 0; i < 1000; ++i) {
        const size_t len = rng() % (junk.size() + 1);
        for (size_t k = 0; k < len; ++k) junk[k] = static_cast<uint8_t>(rng() & 0xFF);
        if (len >= 4) junk[0] = junk[1] = junk[2] = junk[3] = 0;
        host.SendUdpToClient(junk.data(), len);
    }
    // A video shard with the wrong magic.
    std::vector<uint8_t> shard(64);
    auto* bad_header = reinterpret_cast<nn::proto::UdpHeader*>(shard.data());
    bad_header->magic = 0xDEADBEEFu;
    bad_header->packet_type = kUdpVideoShard;
    bad_header->payload_len = 56;
    host.SendUdpToClient(shard.data(), shard.size());
    // An audio packet whose header is cut off after four bytes.
    std::vector<uint8_t> cut(sizeof(nn::proto::UdpHeader) + 4);
    auto* cut_header = reinterpret_cast<nn::proto::UdpHeader*>(cut.data());
    cut_header->magic = nn::proto::kMagic;
    cut_header->packet_type = kUdpAudioFrame;
    cut_header->payload_len = 4;
    host.SendUdpToClient(cut.data(), cut.size());
    // An audio packet that claims more payload than the datagram carries.
    std::vector<uint8_t> inflated = MakeAudioPacket(4, 240);
    reinterpret_cast<nn::proto::UdpHeader*>(inflated.data())->payload_len += 64;
    host.SendUdpToClient(inflated.data(), inflated.size());

    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    NN_CHECK(session.IsConnected());
    NN_CHECK(log.video.empty());
    NN_CHECK(log.audio_frames.empty());
    NN_CHECK(log.disconnects.empty());
}

void OversizedControlPayloadDisconnects() {
    nn::test::FakeHost host;
    NN_CHECK(host.Start("normal"));
    nn::client::Session session;
    CallbackLog log;
    ConnectRecording(session, host, log);

    // Announces 2 GB of payload and sends none: the client must refuse it, not wait for it.
    nn::proto::ControlHeader header{};
    header.magic = nn::proto::kMagic;
    header.msg_type = kMsgDisplayColor;
    header.payload_len = 0x7FFFFFFFu;
    NN_CHECK(host.SendControlBytes(&header, sizeof(header)));

    NN_CHECK(WaitFor(log, [&] { return !log.disconnects.empty(); }, 2000));
    NN_CHECK(log.disconnects.size() == 1);
    NN_CHECK(!session.IsConnected());
    session.Disconnect();
}

void BadMagicControlHeaderDisconnects() {
    nn::test::FakeHost host;
    NN_CHECK(host.Start("normal"));
    nn::client::Session session;
    CallbackLog log;
    ConnectRecording(session, host, log);

    nn::proto::ControlHeader header{};
    header.magic = 0x12345678u; // not nnStream's "NNS1": something else is on this port
    header.msg_type = kMsgDisplayColor;
    header.payload_len = 0;
    NN_CHECK(host.SendControlBytes(&header, sizeof(header)));

    NN_CHECK(WaitFor(log, [&] { return !log.disconnects.empty(); }, 2000));
    NN_CHECK(log.disconnects.size() == 1);
    NN_CHECK(!session.IsConnected());
    session.Disconnect();
}

void ServerErrorDisconnectsWithHostText() {
    nn::test::FakeHost host;
    NN_CHECK(host.Start("normal"));
    nn::client::Session session;
    CallbackLog log;
    ConnectRecording(session, host, log);

    const std::string text = "encoder init failed";
    NN_CHECK(host.SendControlMessage(kMsgServerError, text.data(), text.size()));

    NN_CHECK(WaitFor(log, [&] { return !log.disconnects.empty(); }, 2000));
    NN_CHECK(log.disconnects.size() == 1);
    NN_CHECK(log.disconnects[0].find(L"encoder init failed") != std::wstring::npos);
    NN_CHECK(!session.IsConnected());
    session.Disconnect();
}

void GarbageControlMessageIsIgnored() {
    nn::test::FakeHost host;
    NN_CHECK(host.Start("normal"));
    nn::client::Session session;
    CallbackLog log;
    ConnectRecording(session, host, log);

    nn::proto::GamepadRumble rumble{1, 200, 100, 0};
    NN_CHECK(host.SendControlMessage(kMsgGamepadRumble, &rumble, sizeof(rumble)));
    nn::proto::CursorShapeHeader cursor{};
    cursor.visible = 1;
    cursor.has_bitmap = 0;
    cursor.width = 32;
    cursor.height = 32;
    cursor.hotspot_x = 1;
    cursor.hotspot_y = 2;
    NN_CHECK(host.SendControlMessage(kMsgCursorShape, &cursor, sizeof(cursor)));
    nn::proto::DisplayColorInfo color{};
    color.sdr_white_nits = 80;
    color.max_luminance_nits = 1000;
    NN_CHECK(host.SendControlMessage(kMsgDisplayColor, &color, sizeof(color)));

    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    NN_CHECK(session.IsConnected());
    NN_CHECK(log.disconnects.empty());
}

void SplitControlMessageSurvivesPollTimeout() {
    nn::test::FakeHost host;
    NN_CHECK(host.Start("normal"));
    nn::client::Session session;
    CallbackLog log;
    ConnectRecording(session, host, log);

    // One message in two halves, further apart than the receive loop's 250 ms poll timeout: the
    // half that was read first must be kept, not thrown away when recv() reports a timeout.
    std::vector<uint8_t> message(sizeof(nn::proto::ControlHeader) + sizeof(nn::proto::CursorShapeHeader));
    auto* header = reinterpret_cast<nn::proto::ControlHeader*>(message.data());
    header->magic = nn::proto::kMagic;
    header->msg_type = kMsgCursorShape;
    header->payload_len = sizeof(nn::proto::CursorShapeHeader);
    const size_t first = message.size() / 2;
    NN_CHECK(host.SendControlBytes(message.data(), first));
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    NN_CHECK(host.SendControlBytes(message.data() + first, message.size() - first));
    // Then a complete message, so a mis-framed stream would be caught by the parser.
    const nn::proto::GamepadRumble rumble{};
    NN_CHECK(host.SendControlMessage(kMsgGamepadRumble, &rumble, sizeof(rumble)));

    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    NN_CHECK(session.IsConnected());
    NN_CHECK(log.disconnects.empty());
}

void HostGoingSilentIsDetected() {
    // The host process is alive and the TCP socket stays open, but nothing comes back on UDP —
    // what a power loss or a dropped network looks like from the client.
    nn::test::FakeHost host;
    NN_CHECK(host.Start("blackhole"));
    nn::client::Session session;
    CallbackLog log;
    ConnectRecording(session, host, log);

    const auto begin = std::chrono::steady_clock::now();
    NN_CHECK(WaitFor(log, [&] { return !log.disconnects.empty(); }, 7000));
    const auto elapsed = std::chrono::steady_clock::now() - begin;
    NN_CHECK(elapsed >= std::chrono::milliseconds(3000) && elapsed <= std::chrono::milliseconds(7000));
    NN_CHECK(log.disconnects.size() == 1);
    NN_CHECK(log.disconnects[0].find(L"无响应") != std::wstring::npos);
    NN_CHECK(!session.IsConnected());
    session.Disconnect();
}

void StatsRecordDecodedFrames() {
    // Statistics need no connection.
    nn::client::Session session;
    for (int i = 0; i < 30; ++i) {
        session.RecordDecodedFrame(1000, 2.0, 1.0);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const auto snapshot = session.StatsSnapshot();
    NN_CHECK(snapshot.fps > 0.0);
    NN_CHECK(snapshot.decode_ms > 0.0 && snapshot.decode_ms <= 5.0);
    NN_CHECK(snapshot.host_encode_ms > 0.0 && snapshot.host_encode_ms <= 5.0);
}

// Manual probe, companion to ManualUnlockHostViaKeys: taps the Windows key once and reports how
// many frames the host sends. A logged-in desktop opens the Start menu (a burst of frames); a
// lock screen does not react. Types nothing, so it is safe at any time — but it does talk to a
// real host, so it only runs when NN_UNLOCK_HOST is set explicitly.
void ManualProbeLockState() {
    const std::string host = EnvOr("NN_UNLOCK_HOST", "");
    if (host.empty()) {
        std::cout << "[SKIP] Probe: set NN_UNLOCK_HOST to use this manual tool\n";
        return;
    }
    nn::client::Session session;
    CallbackLog log;
    std::wstring message;
    const auto err =
        session.Connect(host, nn::proto::kDefaultControlPort, nn::proto::kDefaultMediaPort, {}, MakeCallbacks(log), message);
    NN_CHECK_MSG(err == nn::client::ConnectError::kNone, Utf8(message));
    std::printf("[probe] connected to %s\n", host.c_str());

    const auto frame_count = [&] {
        std::lock_guard<std::mutex> lock(log.mutex);
        return log.video.size();
    };
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    const size_t before = frame_count();
    std::printf("[probe] quiet: %zu frames\n", before);
    // Left Windows key: extended key, set-1 scancode 0x5B.
    session.SendKey(0x5B, 0x5B, true, true);
    session.SendKey(0x5B, 0x5B, false, true);
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));
    const size_t after = frame_count();
    std::printf("[probe] after Win key: %zu frames (%zu new)\n", after, after - before);
    session.SendKey(0x01, 0x1B, true, false); // Esc closes the Start menu
    session.SendKey(0x01, 0x1B, false, false);
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    session.Disconnect();
    std::printf("[probe] %s\n", after - before > 3 ? "DESKTOP IS LOGGED IN (Start menu animated)"
                                                   : "STILL LOCKED or very still (no reaction to the Win key)");
}

void DecoderRejectsGarbageWithoutCrashing() {
    // A hardware device when there is one, so the hardware decode path is what gets exercised.
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                      nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr);
    nn::client::VideoDecoder dec;
    std::string err;
    bool ok = dec.Initialize(device.Get(), err);
    if (!ok && device) ok = dec.Initialize(nullptr, err);
    NN_CHECK_MSG(ok, err.c_str());
    if (device) {
        // With a hardware device on this machine the decoder must actually use it.
        NN_CHECK_MSG(dec.is_hardware(), "hardware device given but software decoder selected");
    }

    // 100 frames of random bytes: never a crash, never a frame, and the decoder stays usable
    // afterwards (it must not be left wedged after being fed nonsense).
    std::mt19937 rng(7);
    std::vector<uint8_t> junk(70000);
    for (int i = 0; i < 100; ++i) {
        for (auto& b : junk) b = static_cast<uint8_t>(rng() & 0xFF);
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        UINT w = 0, h = 0;
        double ms = 0;
        std::string e;
        const auto st = dec.Submit(junk.data(), junk.size(), (i % 10) == 0, tex, w, h, ms, e);
        NN_CHECK(st == nn::client::DecodeStatus::kError || st == nn::client::DecodeStatus::kNeedMoreInput);
    }
    // Empty input is rejected without touching the decoder.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
    UINT w = 0, h = 0;
    double ms = 0;
    std::string e;
    NN_CHECK(dec.Submit(nullptr, 0, true, tex, w, h, ms, e) == nn::client::DecodeStatus::kError);
    NN_CHECK(tex == nullptr);
}

bool RectEquals(const RECT& r, LONG left, LONG top, LONG right, LONG bottom) {
    return r.left == left && r.top == top && r.right == right && r.bottom == bottom;
}

void PictureRectFillsMatchingAspect() {
    const RECT full = nn::client::ComputePictureRect(1920, 1080, 1920, 1080);
    NN_CHECK(RectEquals(full, 0, 0, 1920, 1080));
    // A window slightly narrower than 16:9: fills vertically, centred horizontally. The scale
    // is floored, so the right edge may be one pixel short.
    const RECT narrow = nn::client::ComputePictureRect(1000, 562, 1920, 1080);
    NN_CHECK(narrow.top == 0 && narrow.bottom == 562 && narrow.left == 0);
    NN_CHECK(narrow.right == 999 || narrow.right == 1000);
}

void PictureRectLetterboxesMismatchedAspect() {
    // Wider picture in a square window: bars top and bottom.
    NN_CHECK(RectEquals(nn::client::ComputePictureRect(1000, 1000, 1920, 1080), 0, 219, 1000, 781));
    // Portrait picture (e.g. a phone as the host) in the same square window: bars left and right.
    NN_CHECK(RectEquals(nn::client::ComputePictureRect(1000, 1000, 1080, 1920), 219, 0, 781, 1000));
}

void PictureRectUsesNewSourceSize() {
    // The source size follows the decoder's output: same client area, new picture size, new rect.
    NN_CHECK(RectEquals(nn::client::ComputePictureRect(1600, 900, 1920, 1080), 0, 0, 1600, 900));
    NN_CHECK(RectEquals(nn::client::ComputePictureRect(1600, 900, 2560, 1440), 0, 0, 1600, 900));
    NN_CHECK(RectEquals(nn::client::ComputePictureRect(1600, 900, 1920, 1200), 80, 0, 1520, 900));
}

void PictureRectZeroSize() {
    NN_CHECK(RectEquals(nn::client::ComputePictureRect(0, 1080, 1920, 1080), 0, 0, 0, 0));
    NN_CHECK(RectEquals(nn::client::ComputePictureRect(1920, 0, 1920, 1080), 0, 0, 0, 0));
    NN_CHECK(RectEquals(nn::client::ComputePictureRect(1920, 1080, 0, 1080), 0, 0, 0, 0));
    NN_CHECK(RectEquals(nn::client::ComputePictureRect(1920, 1080, 1920, 0), 0, 0, 0, 0));
    NN_CHECK(RectEquals(nn::client::ComputePictureRect(0, 0, 0, 0), 0, 0, 0, 0));
}

void JitterBufferWaitsForTarget() {
    nn::client::JitterBuffer jb; // default: 1440-frame start threshold, 9600 cap
    std::vector<int16_t> out(4000, 0);
    NN_CHECK(jb.Read(out.data(), 240) == 0); // nothing buffered: silent
    // 1000 frames is below the 30 ms gate (1440): still silent.
    std::vector<int16_t> first(1000 * 2, 100);
    jb.Push(first.data(), 1000);
    NN_CHECK(jb.Read(out.data(), 240) == 0);
    // Cross the gate: the first read yields the oldest frames, in order.
    std::vector<int16_t> second(500 * 2, 55);
    jb.Push(second.data(), 500);
    const size_t got = jb.Read(out.data(), 240);
    NN_CHECK(got == 240);
    NN_CHECK(out[0] == 100 && out[479] == 100);
    // Once playing, output continues below the gate: 1500 - 240 = 1260 frames left.
    NN_CHECK(jb.Read(out.data(), 2000) == 1260);
    // Drained completely: silent again, and the gate re-arms.
    NN_CHECK(jb.Read(out.data(), 240) == 0);
    NN_CHECK(jb.buffered_frames() == 0);
}

void JitterBufferPreservesOrder() {
    nn::client::JitterBuffer jb(240, 4800);
    for (int16_t fill : {int16_t{1}, int16_t{2}, int16_t{3}}) {
        std::vector<int16_t> chunk(240 * 2, fill);
        jb.Push(chunk.data(), 240);
    }
    std::vector<int16_t> out(720 * 2, 0);
    NN_CHECK(jb.Read(out.data(), 720) == 720);
    // Interleaved samples: each 240-frame segment is 480 samples of one fill value.
    for (size_t i = 0; i < out.size(); ++i) {
        const int16_t expected = static_cast<int16_t>(1 + i / 480);
        NN_CHECK_MSG(out[i] == expected, std::to_string(i));
    }
}

void JitterBufferDropsOldestWhenOverflowing() {
    nn::client::JitterBuffer jb(240, 480);
    // 600 frames with every sample = its own frame index.
    std::vector<int16_t> chunk(600 * 2);
    for (size_t i = 0; i < 600 * 2; ++i) chunk[i] = static_cast<int16_t>(i / 2);
    jb.Push(chunk.data(), 600);
    NN_CHECK(jb.buffered_frames() == 480);
    std::vector<int16_t> out(480 * 2, 0);
    NN_CHECK(jb.Read(out.data(), 480) == 480);
    NN_CHECK(out[0] == 120); // the oldest 120 frames were dropped, frames 120..599 remain
    NN_CHECK(out[out.size() - 1] == 599);
}

void JitterBufferReset() {
    nn::client::JitterBuffer jb(240, 4800);
    std::vector<int16_t> chunk(500 * 2, 7);
    jb.Push(chunk.data(), 500);
    jb.Reset();
    NN_CHECK(jb.buffered_frames() == 0);
    std::vector<int16_t> out(240 * 2, 0);
    NN_CHECK(jb.Read(out.data(), 240) == 0);
}

void MapToRemoteCoversPictureRect() {
    const RECT picture{100, 50, 1100, 610};
    const auto top_left = nn::client::MapToRemote({100, 50}, picture);
    NN_CHECK(top_left.has_value());
    NN_CHECK(top_left->x == 0 && top_left->y == 0);

    const auto bottom_inside = nn::client::MapToRemote({1099, 609}, picture);
    NN_CHECK(bottom_inside.has_value());
    NN_CHECK(bottom_inside->x >= 65000 && bottom_inside->y >= 65000);

    const auto centre = nn::client::MapToRemote({600, 330}, picture);
    NN_CHECK(centre.has_value());
    NN_CHECK(centre->x >= 32000 && centre->x <= 33500);
    NN_CHECK(centre->y >= 32000 && centre->y <= 33500);
}

void MapToRemoteRejectsLetterbox() {
    const RECT picture{100, 50, 1100, 610};
    // The rect is half-open: [left, right), [top, bottom). Anything outside maps nowhere —
    // those are the letterbox bars, and the host must not see the cursor jump there.
    for (const POINT off : {POINT{99, 50}, POINT{100, 49}, POINT{1100, 330}, POINT{600, 610}}) {
        NN_CHECK_MSG(!nn::client::MapToRemote(off, picture).has_value(), "point outside the picture");
    }
}

void HeldKeysReleasesEverythingOnce() {
    nn::client::HeldKeys held;
    held.KeyDown(0x1E, 'A', false);
    held.KeyDown(0x48, VK_UP, true);
    held.ButtonDown(nn::proto::kMouseLeft);

    const auto key_events = held.TakeReleasedKeyEvents(100);
    NN_CHECK(key_events.size() == 2);
    NN_CHECK(key_events[0].scancode == 0x1E && key_events[0].vk_code == 'A' && key_events[0].extended == 0 &&
             key_events[0].pressed == 0 && key_events[0].seq == 100);
    NN_CHECK(key_events[1].scancode == 0x48 && key_events[1].vk_code == VK_UP && key_events[1].extended == 1 &&
             key_events[1].pressed == 0 && key_events[1].seq == 101);

    const auto buttons = held.TakeReleasedButtons();
    NN_CHECK(buttons.size() == 1 && buttons[0] == nn::proto::kMouseLeft);

    // Both queues are cleared: a second take is empty, so keys are never double-released.
    NN_CHECK(held.TakeReleasedKeyEvents(200).empty());
    NN_CHECK(held.TakeReleasedButtons().empty());
}

void HeldKeysForgetsReleasedKey() {
    nn::client::HeldKeys held;
    held.KeyDown(0x1E, 'A', false);
    held.KeyUp(0x1E, 'A', false);
    NN_CHECK(held.TakeReleasedKeyEvents(1).empty());
}

void HotkeysNeedCtrlAndAlt() {
    NN_CHECK(nn::client::IsOverlayHotkey(true, true, VK_HOME));
    NN_CHECK(!nn::client::IsOverlayHotkey(false, true, VK_HOME));
    NN_CHECK(!nn::client::IsOverlayHotkey(true, false, VK_HOME));
    NN_CHECK(!nn::client::IsOverlayHotkey(true, true, VK_END));
    NN_CHECK(nn::client::IsFullscreenHotkey(true, true, VK_RETURN));
    NN_CHECK(!nn::client::IsFullscreenHotkey(true, false, VK_RETURN));
    NN_CHECK(!nn::client::IsFullscreenHotkey(false, true, VK_RETURN));
    NN_CHECK(!nn::client::IsFullscreenHotkey(true, true, VK_HOME));
}

// Renders a solid-grey NV12 frame through the real pipeline (a shown window, real swap chain),
// then reads the back buffer's centre pixel back. This is the end-to-end guard against
// "the window shows black" regressions — the swap-chain model bugs (FLIP rotation, BitBlt
// target mismatch) all surfaced as a black picture with everything else reporting success.
void RenderedFrameReachesTheBackBuffer() {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"nnStreamRenderTest";
    RegisterClassExW(&wc);
    // Visible on purpose: a hidden window is never composited, and Present to it may be skipped.
    HWND hwnd = CreateWindowExW(0, L"nnStreamRenderTest", L"t", WS_OVERLAPPEDWINDOW, 0, 0, 640, 480, nullptr,
                                nullptr, wc.hInstance, nullptr);
    NN_CHECK(hwnd != nullptr);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);

    nn::client::VideoRenderer renderer;
    std::string err;
    NN_CHECK_MSG(renderer.Initialize(hwnd, err), err.c_str());

    // Grey NV12 64x64: Y = 200 everywhere, UV = 128 (neutral chroma) → decodes to mid-grey.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> nv12;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = 64;
    desc.Height = 64;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_DECODER; // what a decoder MFT output actually carries
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    renderer.device()->QueryInterface(IID_PPV_ARGS(&device));
    NN_CHECK(device != nullptr);
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    device->GetImmediateContext(&context);
    const UINT row_pitch = 64;
    std::vector<uint8_t> nv12_data(row_pitch * 64 + row_pitch * 32, 128); // UV plane all neutral
    for (UINT y = 0; y < 64; ++y) std::memset(nv12_data.data() + y * row_pitch, 200, 64); // Y plane
    D3D11_SUBRESOURCE_DATA init{nv12_data.data(), static_cast<UINT>(row_pitch), 0};
    NN_CHECK(SUCCEEDED(device->CreateTexture2D(&desc, &init, &nv12)) && nv12 != nullptr);

    NN_CHECK_MSG(renderer.PresentFrame(nv12.Get(), 64, 64, err), err.c_str());
    std::this_thread::sleep_for(std::chrono::milliseconds(150)); // let DWM composite the frame

    uint8_t r = 0, g = 0, b = 0;
    NN_CHECK_MSG(renderer.ReadBackCenter(r, g, b, err), err.c_str());
    // Grey 200 in limited-range BT.709 maps to roughly 210-220 in full-range RGB. The letterbox
    // bars are pure black; anything below 60 at the centre means the frame never landed.
    NN_CHECK_MSG(r > 60 && g > 60 && b > 60,
                 std::string("centre pixel is ") + std::to_string(static_cast<int>(r)) + "," +
                     std::to_string(static_cast<int>(g)) + "," + std::to_string(static_cast<int>(b)));
    NN_CHECK(r < 250 && g < 250 && b < 250); // grey, not blown-out white

    DestroyWindow(hwnd);
    UnregisterClassW(L"nnStreamRenderTest", wc.hInstance);
}

void JsonParsesEscapes() {
    const auto v = nn::json::Value::Parse(R"({"k":"a\/b\\c\"d\be\ff\ng\rh\ti\u4e2d\ud83d\ude00"})");
    NN_CHECK(v.has_value());
    // \/ \\ \" \b \f \n \r \t, a BMP code point (中) and a surrogate pair (U+1F600).
    NN_CHECK(v->GetString("k", "") == "a/b\\c\"d\be\ff\ng\rh\ti" "\xe4\xb8\xad" "\xf0\x9f\x98\x80");
    // Whitespace around tokens is tolerated.
    const auto w = nn::json::Value::Parse(" \t{\n \"a\" : 1 ,\r\n \"b\" : [ \"x\" , \"y\" ] \n}\n");
    NN_CHECK(w.has_value());
    NN_CHECK(w->GetNumber("a", 0) == 1);
    NN_CHECK(w->GetStringArray("b") == std::vector<std::string>({"x", "y"}));
    // Numbers: negative, fractional, exponent.
    const auto n = nn::json::Value::Parse(R"({"a":-12,"b":3.5,"c":1e3,"d":-2.5E-1})");
    NN_CHECK(n.has_value());
    NN_CHECK(n->GetNumber("a", 0) == -12);
    NN_CHECK(n->GetNumber("b", 0) == 3.5);
    NN_CHECK(n->GetNumber("c", 0) == 1000);
    NN_CHECK(n->GetNumber("d", 0) == -0.25);
}

} // namespace

int main(int argc, char** argv) {
    if (argc > 1) g_filter = argv[1];
    NN_RUN_TEST(JsonRoundTrip);
    NN_RUN_TEST(JsonParseRejectsMalformed);
    NN_RUN_TEST(JsonTypeMismatchFallsBack);
    NN_RUN_TEST(JsonParsesEscapes);
    NN_RUN_TEST(SettingsRoundTrip);
    NN_RUN_TEST(SettingsLoadFallsBackToDefaults);
    NN_RUN_TEST(RememberHostDedupesAndTrims);
    NN_RUN_TEST(ParseBitrateRejectsBadInput);
    NN_RUN_TEST(ConnectSendsHelloAndStartStream);
    NN_RUN_TEST(StartStreamFlagsFollowConfig);
    NN_RUN_TEST(ConnectRejectsEmptyAndUnresolvableHost);
    NN_RUN_TEST(ConnectTimesOutWhenHostIsSilent);
    NN_RUN_TEST(ConnectRejectsVersionMismatch);
    NN_RUN_TEST(ConnectFailsWhenNothingListens);
    NN_RUN_TEST(InputPacketsReachHostUdp);
    NN_RUN_TEST(DisconnectSendsStopStream);
    NN_RUN_TEST(DisconnectIsPromptOnceTrafficHasFlowed);
    NN_RUN_TEST(LoopbackHostDetection);
    NN_RUN_TEST(ConnectErrorTextCoversAllValues);
    NN_RUN_TEST(TcpMediaNegotiatesWhenRequested);
    NN_RUN_TEST(TcpMediaRejectedWhenHostLacksSupport);
    NN_RUN_TEST(KeyTravelsOverTcpMedia);
    NN_RUN_TEST(VideoShardArrivesOverTcpMedia);
    NN_RUN_TEST(ManualUnlockHostViaKeys); // manual tool: prints [SKIP] unless enabled via env
    NN_RUN_TEST(ManualProbeLockState); // manual tool: types nothing, safe any time
    NN_RUN_TEST(PictureRectFillsMatchingAspect);
    NN_RUN_TEST(PictureRectLetterboxesMismatchedAspect);
    NN_RUN_TEST(PictureRectUsesNewSourceSize);
    NN_RUN_TEST(PictureRectZeroSize);
    NN_RUN_TEST(RenderedFrameReachesTheBackBuffer);
    NN_RUN_TEST(JitterBufferWaitsForTarget);
    NN_RUN_TEST(JitterBufferPreservesOrder);
    NN_RUN_TEST(JitterBufferDropsOldestWhenOverflowing);
    NN_RUN_TEST(JitterBufferReset);
    NN_RUN_TEST(MapToRemoteCoversPictureRect);
    NN_RUN_TEST(MapToRemoteRejectsLetterbox);
    NN_RUN_TEST(HeldKeysReleasesEverythingOnce);
    NN_RUN_TEST(HeldKeysForgetsReleasedKey);
    NN_RUN_TEST(HotkeysNeedCtrlAndAlt);
    NN_RUN_TEST(VideoFrameIsReassembled);
    NN_RUN_TEST(LostShardTriggersIdrRequest);
    NN_RUN_TEST(AudioFrameIsDelivered);
    NN_RUN_TEST(PongUpdatesRtt);
    NN_RUN_TEST(TcpCloseInvokesDisconnected);
    NN_RUN_TEST(MalformedUdpIsIgnored);
    NN_RUN_TEST(OversizedControlPayloadDisconnects);
    NN_RUN_TEST(BadMagicControlHeaderDisconnects);
    NN_RUN_TEST(ServerErrorDisconnectsWithHostText);
    NN_RUN_TEST(GarbageControlMessageIsIgnored);
    NN_RUN_TEST(SplitControlMessageSurvivesPollTimeout);
    NN_RUN_TEST(HostGoingSilentIsDetected);
    NN_RUN_TEST(StatsRecordDecodedFrames);
    NN_RUN_TEST(DecoderRejectsGarbageWithoutCrashing);
    NN_RUN_TEST(VersionLineIsVersioned);
    NN_RUN_TEST(ParseCommandLineAcceptsAllFlags);
    NN_RUN_TEST(ParseCommandLineRejectsBadFlags);
    NN_RUN_TEST(ParseCommandLineAcceptsPort);
    NN_RUN_TEST(ParseCommandLineDefaultsToGui);
    NN_RUN_TEST(ParseCommandLineDirectMode);
    std::cout << "All nnStream client tests passed!\n";
    return 0;
}
