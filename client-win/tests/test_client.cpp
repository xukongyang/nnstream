#include "app.hpp"
#include "fake_host.hpp"
#include "json_min.hpp"
#include "messages.hpp"
#include "nnstream/protocol.hpp"
#include "session.hpp"
#include "settings.hpp"
#include "version.hpp"

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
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
           s.audio_enabled;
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
    NN_RUN_TEST(VersionLineIsVersioned);
    NN_RUN_TEST(ParseCommandLineAcceptsAllFlags);
    NN_RUN_TEST(ParseCommandLineRejectsBadFlags);
    NN_RUN_TEST(ParseCommandLineDefaultsToGui);
    NN_RUN_TEST(ParseCommandLineDirectMode);
    std::cout << "All nnStream client tests passed!\n";
    return 0;
}
