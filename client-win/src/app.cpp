#include "app.hpp"
#include "app_window.hpp"
#include "log.hpp"
#include "parse_util.hpp"
#include "session.hpp"
#include "settings.hpp"
#include "stream_window.hpp"
#include "video_decoder.hpp"

#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>

namespace nn::client {
namespace {

using Clock = std::chrono::steady_clock;

// Enough to absorb a burst without letting the client fall behind the host; when decoding is
// too slow the oldest frames are dropped rather than letting latency grow.
constexpr size_t kFrameQueueCapacity = 3;

std::string Utf8(const std::wstring& wide) {
    const int len = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string out(len > 1 ? static_cast<size_t>(len - 1) : 0, '\0');
    if (!out.empty()) WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, out.data(), len, nullptr, nullptr);
    return out;
}

template <typename T, size_t N>
bool IsOneOf(T value, const T (&choices)[N]) {
    return std::find(choices, choices + N, value) != choices + N;
}

bool IsResolutionChoice(uint16_t width, uint16_t height) {
    for (const auto& resolution : kResolutionChoices) {
        if (resolution[0] == width && resolution[1] == height) return true;
    }
    return false;
}

// Checks the parsed command line against the choices the GUI offers. Returns an English sentence
// for stdout, or empty when everything is in range.
std::string ValidateOptions(const LaunchOptions& opt) {
    if (opt.host.empty()) return "--host <address> is required";
    if (opt.seconds <= 0) return "--seconds must be at least 1";
    if (!IsOneOf(opt.fps, kFpsChoices)) return "--fps must be one of 30, 60, 120";
    if (!IsOneOf(opt.fec_percent, kFecChoices)) return "--fec must be one of 0, 10, 15, 20";
    if (opt.bitrate_kbps < kBitrateMinKbps || opt.bitrate_kbps > kBitrateMaxKbps) return "--bitrate-mbps must be 5 to 300";
    if (opt.use_virtual_display && !IsResolutionChoice(opt.width, opt.height)) {
        return "--width/--height must be one of 1920x1080, 2560x1440, 3840x2160";
    }
    return std::string();
}

// Bounded hand-over between the session's receive thread and the decoding loop.
class FrameQueue {
public:
    void Push(VideoFrame&& frame) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (frames_.size() >= kFrameQueueCapacity) {
            // Keep keyframes: dropping one would cost a whole group of pictures.
            auto victim = std::find_if(frames_.begin(), frames_.end(), [](const VideoFrame& f) {
                return (f.frame_flags & proto::kVideoFlagIdr) == 0;
            });
            if (victim == frames_.end()) victim = frames_.begin();
            frames_.erase(victim);
            ++dropped_;
        }
        frames_.push_back(std::move(frame));
        cv_.notify_all();
    }

    // Waits up to timeout_ms for a frame. False only when the queue was cancelled (the host went
    // away); a timeout simply returns false with cancelled() still false.
    bool Pop(VideoFrame& out, int timeout_ms) {
        std::unique_lock<std::mutex> lock(mutex_);
        const bool signalled =
            cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return cancelled_ || !frames_.empty(); });
        if (!signalled) return false;
        if (frames_.empty()) return false; // cancelled
        out = std::move(frames_.front());
        frames_.pop_front();
        return true;
    }

    void Cancel() {
        std::lock_guard<std::mutex> lock(mutex_);
        cancelled_ = true;
        cv_.notify_all();
    }
    bool cancelled() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return cancelled_;
    }
    uint64_t dropped() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return dropped_;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<VideoFrame> frames_;
    bool cancelled_ = false;
    uint64_t dropped_ = 0;
};

struct HeadlessCounters {
    std::atomic<uint64_t> received{0};
    std::atomic<uint64_t> decoded{0};
    std::atomic<uint64_t> decode_errors{0};
    std::atomic<uint64_t> need_more{0};
    std::atomic<uint64_t> decode_ms_sum_micros{0};
    std::atomic<uint64_t> audio_packets{0};
    std::atomic<uint64_t> audio_frames{0};
    std::atomic<int> first_received_ms{-1}; // ms from Connect() start to the first frame arriving
    std::atomic<int> first_decoded_ms{-1};  // ms from Connect() start to the first decoded frame
    std::mutex mutex; // guards the two strings below
    std::string first_decode_error;
    std::wstring disconnect_reason;
};

} // namespace

int RunVersion() {
    std::printf("%s\n", VersionLine().c_str());
    return 0;
}

int RunHeadless(const LaunchOptions& opt) {
    // A GUI-subsystem process has no console of its own, so printf alone can vanish depending
    // on how the process was launched. Every report line therefore also lands in the client
    // log, which automated runs can read regardless of stdout.
    const auto report = [](const std::string& line) {
        std::printf("%s\n", line.c_str());
        AppendLog("headless: " + line);
    };

    const std::string problem = ValidateOptions(opt);
    if (!problem.empty()) {
        report("ERROR: " + problem);
        return 3;
    }

    // VideoDecoder::Initialize() starts COM and Media Foundation for this thread and must be
    // followed by Submit() on the same thread, so the decoding loop runs right here.
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                      D3D11_SDK_VERSION, &device, nullptr, nullptr);
    VideoDecoder decoder;
    std::string decoder_error;
    if (!decoder.Initialize(device.Get(), decoder_error)) {
        report("ERROR: " + decoder_error);
        return 3;
    }

    SessionConfig cfg{};
    cfg.width = opt.width;
    cfg.height = opt.height;
    cfg.fps = opt.fps;
    cfg.fec_percent = opt.fec_percent;
    cfg.bitrate_kbps = opt.bitrate_kbps;
    cfg.codec = static_cast<nn::proto::CodecType>(opt.codec);
    cfg.use_virtual_display = opt.use_virtual_display;
    cfg.audio_enabled = opt.audio_enabled;
    cfg.use_tcp_media = opt.use_tcp_media;

    HeadlessCounters counters;
    FrameQueue queue;
    SessionCallbacks callbacks;
    // Measured from the moment Connect() starts, so the numbers line up with connect_ms and with
    // what a user perceives as "time to picture".
    const Clock::time_point connect_begin = Clock::now();
    callbacks.on_video_frame = [&](VideoFrame&& frame) {
        if (counters.first_received_ms.load() < 0) {
            counters.first_received_ms.store(static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - connect_begin).count()));
        }
        counters.received.fetch_add(1, std::memory_order_relaxed);
        queue.Push(std::move(frame));
    };
    callbacks.on_audio = [&](const int16_t*, size_t frames) {
        counters.audio_packets.fetch_add(1, std::memory_order_relaxed);
        counters.audio_frames.fetch_add(frames, std::memory_order_relaxed);
    };
    callbacks.on_disconnected = [&](std::wstring reason) {
        {
            std::lock_guard<std::mutex> lock(counters.mutex);
            counters.disconnect_reason = std::move(reason);
        }
        queue.Cancel();
    };

    Session session;
    std::wstring message;
    const ConnectError connect_error =
        session.Connect(opt.host, opt.control_port, proto::kDefaultMediaPort, cfg, callbacks, message);
    const auto connect_ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - connect_begin).count();
    if (connect_error != ConnectError::kNone) {
        report("ERROR: " + Utf8(message));
        return 2;
    }

    const ServerInfo& server = session.server_info();
    report("host=" + opt.host + " connect_ms=" + std::to_string(connect_ms) + " decoder=" +
           (decoder.is_hardware() ? "hardware" : "software"));
    report("server: gpu=" + server.gpu_name + " vdd_driver=" + std::to_string(server.has_virtual_display_driver ? 1 : 0) +
           " vigem_driver=" + std::to_string(server.has_vigem_driver ? 1 : 0) +
           " tcp_media=" + std::to_string(server.tcp_media ? 1 : 0));

    UINT width = 0;
    UINT height = 0;
    const Clock::time_point deadline = Clock::now() + std::chrono::seconds(opt.seconds);
    Clock::time_point next_poke = Clock::now();
    bool poked = false;
    while (Clock::now() < deadline && !queue.cancelled()) {
        // A still desktop sends no frames and triggers no audio (the host skips silent chunks),
        // so with --keep-active this pokes the remote desktop: the Start menu toggling makes
        // video change, a volume key beeps and shows its overlay.
        if (opt.keep_active && Clock::now() >= next_poke) {
            next_poke = Clock::now() + std::chrono::milliseconds(700);
            // The volume OSD fades over ~1 s: re-sending the key every tick keeps real pixels
            // changing (cursor motion alone never shows up — DXGI duplication excludes the
            // cursor layer), so the change-driven encoder keeps producing frames.
            session.SendKey(0x30, 0xAF, true, true); // volume up: beep + on-screen overlay
            session.SendKey(0x30, 0xAF, false, true);
            if (poked) {
                session.SendKey(0x01, 0x1B, true, false); // Esc closes the Start menu
                session.SendKey(0x01, 0x1B, false, false);
            } else {
                session.SendKey(0x5B, 0x5B, true, true); // Win opens it
                session.SendKey(0x5B, 0x5B, false, true);
            }
            poked = !poked;
        }
        const auto remaining_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        VideoFrame frame;
        if (!queue.Pop(frame, static_cast<int>(std::min<long long>(remaining_ms, 200)))) continue;

        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        UINT frame_width = 0;
        UINT frame_height = 0;
        double decode_ms = 0.0;
        std::string error;
        // Follow the frame's codec (an older host ignores the request and keeps sending HEVC).
        if (!decoder.EnsureCodec(frame.codec, error)) {
            report("ERROR: " + error);
            return 3;
        }
        const DecodeStatus status =
            decoder.Submit(frame.data.data(), frame.data.size(), (frame.frame_flags & proto::kVideoFlagIdr) != 0, texture,
                           frame_width, frame_height, decode_ms, error);
        if (status == DecodeStatus::kGotFrame) {
            if (counters.first_decoded_ms.load() < 0) {
                counters.first_decoded_ms.store(static_cast<int>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - connect_begin).count()));
            }
            counters.decoded.fetch_add(1, std::memory_order_relaxed);
            counters.decode_ms_sum_micros.fetch_add(static_cast<uint64_t>(decode_ms * 1000.0), std::memory_order_relaxed);
            width = frame_width;
            height = frame_height;
            // Give the decoder its surface back at once; nothing is rendered here.
            texture = nullptr;
            session.RecordDecodedFrame(frame.data.size(), decode_ms, frame.host_encode_10us / 100.0);
        } else if (status == DecodeStatus::kError) {
            counters.decode_errors.fetch_add(1, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lock(counters.mutex);
                if (counters.first_decode_error.empty()) counters.first_decode_error = error;
            }
            // Same as the windowed client: a frame the decoder could not take leaves the
            // decoder without a reference picture, so ask the host for a fresh keyframe.
            session.RequestIdr();
        } else {
            counters.need_more.fetch_add(1, std::memory_order_relaxed);
        }
    }

    const nn::stats::StreamStatsSnapshot net = session.StatsSnapshot();
    session.Disconnect();

    const uint64_t decoded = counters.decoded.load();
    const double avg_decode_ms = decoded > 0 ? static_cast<double>(counters.decode_ms_sum_micros.load()) / 1000.0 / static_cast<double>(decoded) : 0.0;
    {
        char buf[256]{};
        std::snprintf(buf, sizeof(buf),
                      "video: received=%llu decoded=%llu decode_errors=%llu width=%u height=%u avg_decode_ms=%.1f",
                      static_cast<unsigned long long>(counters.received.load()),
                      static_cast<unsigned long long>(decoded),
                      static_cast<unsigned long long>(counters.decode_errors.load()), width, height, avg_decode_ms);
        report(buf);
    }
    {
        char buf[128]{};
        std::snprintf(buf, sizeof(buf), "audio: packets=%llu frames=%llu",
                      static_cast<unsigned long long>(counters.audio_packets.load()),
                      static_cast<unsigned long long>(counters.audio_frames.load()));
        report(buf);
    }
    {
        char buf[320]{};
        std::snprintf(buf, sizeof(buf),
                      "net: fps=%.1f bitrate_mbps=%.1f rtt_ms=%.1f dropped_frames=%llu fec_recovered_stripes=%llu\n"
                      "timing: first_received_ms=%d first_decoded_ms=%d avg_frame_interval_ms=%.1f "
                      "p95_frame_interval_ms=%.1f host_encode_ms=%.1f",
                      net.fps, net.bitrate_mbps, net.rtt_ms, static_cast<unsigned long long>(net.dropped_frames),
                      static_cast<unsigned long long>(net.fec_recovered_stripes),
                      counters.first_received_ms.load(), counters.first_decoded_ms.load(),
                      net.avg_frame_interval_ms, net.p95_frame_interval_ms, net.host_encode_ms);
        report(buf);
    }
    {
        std::lock_guard<std::mutex> lock(counters.mutex);
        if (!counters.first_decode_error.empty()) {
            report("first_decode_error: " + counters.first_decode_error);
        }
        if (!counters.disconnect_reason.empty()) {
            report("disconnected: " + Utf8(counters.disconnect_reason));
        }
    }

    const bool enough_frames = counters.received.load() >= 10ULL * static_cast<unsigned long long>(opt.seconds);
    // The host skips silent chunks by design, so remote silence means zero audio packets no
    // matter how healthy the client is. --keep-active runs exist precisely for those still
    // remote desktops, so there the audio count is reported but not graded (Task 8 verifies
    // audio end-to-end with music actually playing on the host).
    const bool audio_ok = !opt.audio_enabled || opt.keep_active || counters.audio_packets.load() > 0;
    std::lock_guard<std::mutex> lock(counters.mutex);
    const bool stayed_connected = counters.disconnect_reason.empty();
    const bool pass = enough_frames && counters.decode_errors.load() == 0 && audio_ok && stayed_connected;
    std::printf("RESULT: %s\n", pass ? "PASS" : "FAIL");
    if (!audio_ok) std::printf("note: no audio packets (nothing was playing on the host)\n");
    return pass ? 0 : 1;
}

int RunGui(HINSTANCE inst, int n_show, const LaunchOptions& opt) {
    (void)n_show;
    AppWindow window(inst);
    window.SetLaunchOptions(opt.no_input, opt.host);
    std::string error;
    if (!window.Create(error)) {
        MessageBoxW(nullptr, Utf8ToWide(error).c_str(), L"nnStream", MB_ICONERROR);
        return 1;
    }
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        // IsDialogMessage keeps tab navigation working in the settings dialog.
        if (window.hwnd() && IsDialogMessageW(window.hwnd(), &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

} // namespace nn::client
