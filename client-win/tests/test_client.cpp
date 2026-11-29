#include "app.hpp"
#include "json_min.hpp"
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

int main() {
    NN_RUN_TEST(JsonRoundTrip);
    NN_RUN_TEST(JsonParseRejectsMalformed);
    NN_RUN_TEST(JsonTypeMismatchFallsBack);
    NN_RUN_TEST(JsonParsesEscapes);
    NN_RUN_TEST(VersionLineIsVersioned);
    NN_RUN_TEST(ParseCommandLineAcceptsAllFlags);
    NN_RUN_TEST(ParseCommandLineRejectsBadFlags);
    NN_RUN_TEST(ParseCommandLineDefaultsToGui);
    NN_RUN_TEST(ParseCommandLineDirectMode);
    std::cout << "All nnStream client tests passed!\n";
    return 0;
}
