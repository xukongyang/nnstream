#include "app.hpp"
#include "audio_sink.hpp"
#include "input.hpp"
#include "layout.hpp"
#include "log.hpp"
#include "stream_window.hpp"
#include "messages.hpp"
#include "parse_util.hpp"
#include "video_decoder.hpp"

#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

namespace nn::client {
namespace {

constexpr wchar_t kWindowClass[] = L"nnStreamStreamWindow";
constexpr size_t kFrameQueueCapacity = 3;

constexpr UINT WM_APP_DISCONNECTED = WM_APP + 1;

std::string HresultText(HRESULT hr) {
    char text[16];
    std::snprintf(text, sizeof(text), "0x%08lX", static_cast<unsigned long>(hr));
    return std::string("HRESULT ") + text;
}

// Bounded hand-over from the session's receive thread to the video thread. Newest wins: when
// full, the oldest non-keyframe is dropped (losing a keyframe costs a whole group of pictures).
class FrameQueue {
public:
    void Push(VideoFrame&& frame) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (frames_.size() >= kFrameQueueCapacity) {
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

    bool Pop(VideoFrame& out, int timeout_ms) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (!cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return cancelled_ || !frames_.empty(); })) {
            return false;
        }
        if (frames_.empty()) return false;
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

} // namespace

// Defined outside the anonymous namespace so it is the same entity the header declares.
struct StreamWindow::Impl {
    static constexpr UINT kStatsTimerId = 1;

    HWND hwnd = nullptr;
    HINSTANCE instance = nullptr;
    StreamWindowOptions options;
    VideoRenderer renderer;
    VideoDecoder decoder; // created and used on the video thread only
    FrameQueue queue;
    AudioSink audio; // network thread pushes into it; its own render thread plays out
    Session* session = nullptr;
    std::function<void(std::wstring)> on_closed;
    std::thread video_thread;

    InputSource input;
    HeldKeys held;
    bool forwarding = false;   // keyboard/mouse go to the host
    bool show_stats = false;
    bool fullscreen = false;
    bool got_first_frame = false;
    RECT windowed_rect{};      // window geometry to restore after leaving fullscreen
    OverlayState overlay;      // last applied state
    UINT picture_w = 0;        // from the decoder; drives the picture rect
    UINT picture_h = 0;
    std::wstring notice;       // first line of the stats HUD (e.g. the loopback note)
    // Clipboard text sync. The anti-loop guard is content-based: when we set the clipboard
    // ourselves (from the host's text) the resulting WM_CLIPBOARDUPDATE reads back the same
    // string and is dropped instead of being bounced to the host.
    std::mutex clipboard_mutex;
    std::string last_clipboard_text;
    void ApplyOverlay() {
        OverlayState state;
        state.visible = false;
        state.show_stats = show_stats;
        // What the user sees instead of a bare black frame: the first-pixel wait explains
        // itself, because a hung-looking window with no feedback is how trust in the whole
        // app dies.
        if (!got_first_frame) state.hint = L"正在等待主机画面…";
        else if (!forwarding && options.enable_input) state.hint = L"点击此处继续控制远端";
        state.stats_text = notice.empty() ? StatsText() : notice + L"\n" + StatsText();
        overlay = state;
        renderer.SetOverlay(state);
        std::string overlay_error;
        renderer.Present(overlay_error); // must show even without a new frame arriving
    }

    std::wstring StatsText() const {
        if (!session) return std::wstring();
        const auto stats = session->StatsSnapshot();
        wchar_t lines[256];
        swprintf_s(lines, L"FPS %5.1f\n码率 %5.1f Mbps\nRTT %5.1f ms\n解码 %4.1f ms\n丢帧 %llu\nFEC 恢复 %llu",
                   stats.fps, stats.bitrate_mbps, stats.rtt_ms, stats.decode_ms,
                   static_cast<unsigned long long>(stats.dropped_frames),
                   static_cast<unsigned long long>(stats.fec_recovered_stripes));
        return lines;
    }

    void VideoThread() {
        std::string error;
        // COM and Media Foundation are thread-bound: the decoder is created here and never
        // leaves this thread.
        if (!renderer.device() || !decoder.Initialize(renderer.device(), error)) {
            Finish(L"解码器初始化失败：" + Utf8ToWide(error));
            return;
        }

    UINT last_w = 0;
    UINT last_h = 0;
    std::chrono::steady_clock::time_point last_frame{};
    bool has_frame = false;
    bool stall_logged = false;
    // Present-side latency probe: PresentFrame blocks through DXGI vsync wait, so a growing
    // average points at render-side queueing (decode producing faster than vsync consumes).
    double present_min = 1e9;
    double present_max = 0.0;
    double present_sum = 0.0;
    int present_count = 0;
    double c2p_sum = 0.0; // capture -> present trend (same-host only)
    double c2p_max = 0.0;
    int c2p_count = 0;
    auto last_present_log = std::chrono::steady_clock::now();
    while (!queue.cancelled()) {
            VideoFrame frame;
            if (!queue.Pop(frame, 200)) continue;
            Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
            UINT w = 0;
            UINT h = 0;
            double decode_ms = 0.0;
            std::string submit_error;
            const bool is_idr = (frame.frame_flags & proto::kVideoFlagIdr) != 0;
            // Follow the codec tagged on the frame: an older host keeps sending HEVC even when
            // H.264 was requested, and an UpdateConfig codec change swaps it mid-stream.
            if (!decoder.EnsureCodec(frame.codec, submit_error)) {
                Finish(L"解码器切换失败：" + Utf8ToWide(submit_error));
                return;
            }
            const DecodeStatus status = decoder.Submit(frame.data.data(), frame.data.size(), is_idr, texture, w, h,
                                                       decode_ms, submit_error);
            if (status == DecodeStatus::kGotFrame) {
                if (!got_first_frame) {
                    got_first_frame = true;
                    AppendLog("first frame decoded and presented");
                    ApplyOverlay(); // the waiting hint goes away with the first picture
                }
                if (w != last_w || h != last_h) {
                    last_w = w;
                    last_h = h;
                    AppendLog("picture size changed to " + std::to_string(w) + "x" + std::to_string(h));
                    ApplyOverlay(); // re-centre the overlay panel for the new picture size
                }
                last_frame = std::chrono::steady_clock::now();
                has_frame = true;
                // Present latency probe: PresentFrame blocks through the DXGI vsync wait, so its
                // duration is the render-side queueing the other probes cannot see. A growing
                // average means frames are piling up at presentation.
                const auto present_started = std::chrono::steady_clock::now();
                if (!renderer.PresentFrame(texture.Get(), w, h, error)) {
                    Finish(L"画面呈现失败：" + Utf8ToWide(error));
                    return;
                }
                {
                    const double present_ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - present_started).count();
                    present_min = std::min(present_min, present_ms);
                    present_max = std::max(present_max, present_ms);
                    present_sum += present_ms;
                    ++present_count;
                    const double capture_to_present_ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now().time_since_epoch()).count() -
                        (frame.capture_ts_us / 1000.0);
                    if (capture_to_present_ms >= 0) {
                        c2p_sum += capture_to_present_ms;
                        c2p_max = std::max(c2p_max, capture_to_present_ms);
                        ++c2p_count;
                    }
                }
                session->RecordDecodedFrame(frame.data.size(), decode_ms, frame.host_encode_10us / 100.0);
            } else if (status == DecodeStatus::kError) {
                // Without a reference picture every following frame turns to noise, so the host
                // must restart with a keyframe.
                session->RequestIdr();
            }
            if (std::chrono::steady_clock::now() - last_present_log > std::chrono::seconds(5) && present_count > 0) {
                char pbuf[160];
                std::snprintf(pbuf, sizeof(pbuf),
                              "present: avg=%.1f ms min=%.1f max=%.1f (n=%d)%s capture->present max=%.0f ms",
                              present_sum / present_count, present_min, present_max, present_count,
                              c2p_count > 0 ? "" : " [cross-clock]",
                              c2p_count > 0 ? c2p_max : 0.0);
                AppendLog(pbuf);
                present_min = 1e9;
                present_max = 0.0;
                present_sum = 0.0;
                present_count = 0;
                c2p_sum = 0.0;
                c2p_max = 0.0;
                c2p_count = 0;
                last_present_log = std::chrono::steady_clock::now();
            }
            // Make a stalled picture visible in the log: no frame for 2 s means the host has
            // nothing new to send (a still remote desktop) or the link is dying.
            if (has_frame && std::chrono::steady_clock::now() - last_frame > std::chrono::seconds(2) && !stall_logged) {
                stall_logged = true;
                AppendLog("no video frames for 2 s (remote desktop is still or the link stalled)");
            }
            if (has_frame && std::chrono::steady_clock::now() - last_frame <= std::chrono::seconds(2)) stall_logged = false;
            texture = nullptr; // hand the surface back immediately
        }
    }

    // ---- Fullscreen ----

    void SetFullscreen(bool full) {
        if (fullscreen == full) return;
        if (full) {
            WINDOWPLACEMENT placement{sizeof(placement)};
            GetWindowPlacement(hwnd, &placement);
            windowed_rect = placement.rcNormalPosition;
            HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFO info{sizeof(info)};
            GetMonitorInfoW(monitor, &info);
            SetWindowLongPtrW(hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
            SetWindowPos(hwnd, HWND_TOP, info.rcMonitor.left, info.rcMonitor.top,
                         info.rcMonitor.right - info.rcMonitor.left, info.rcMonitor.bottom - info.rcMonitor.top,
                         SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
        } else {
            SetWindowLongPtrW(hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
            RECT adjusted{};
            AdjustWindowRect(&adjusted, WS_OVERLAPPEDWINDOW, FALSE);
            SetWindowPos(hwnd, nullptr, windowed_rect.left, windowed_rect.top,
                         windowed_rect.right - windowed_rect.left + (adjusted.right - adjusted.left),
                         windowed_rect.bottom - windowed_rect.top + (adjusted.bottom - adjusted.top),
                         SWP_FRAMECHANGED | SWP_NOZORDER);
        }
        fullscreen = full;
        ApplyOverlay();
    }

    // ---- Input state machine ----

    // Sends release events for everything the host still sees as held, then stops forwarding.
    void ReleaseAllToHost() {
        if (!session) return;
        uint32_t seq = 1;
        const auto keys = held.TakeReleasedKeyEvents(seq);
        const auto buttons = held.TakeReleasedButtons();
        if (forwarding) {
            AppendLog("forwarding off: releasing " + std::to_string(keys.size()) + " keys, " +
                      std::to_string(buttons.size()) + " buttons");
        }
        for (const auto& packet : keys) {
            session->SendKey(packet.scancode, packet.vk_code, false, packet.extended != 0);
        }
        for (const uint8_t button : buttons) session->SendMouseButton(button, false);
        forwarding = false;
    }

    // ---- Clipboard text sync ----

    // Reads CF_UNICODETEXT off the clipboard. Returns false when there is nothing textual.
    bool ReadLocalClipboard(std::string& out_utf8) {
        if (!OpenClipboard(hwnd)) return false;
        bool ok = false;
        HANDLE handle = GetClipboardData(CF_UNICODETEXT);
        if (handle) {
            const wchar_t* wide = static_cast<const wchar_t*>(GlobalLock(handle));
            if (wide) {
                out_utf8 = WideToUtf8(wide);
                GlobalUnlock(handle);
                ok = true;
            }
        }
        CloseClipboard();
        return ok;
    }

    bool WriteLocalClipboardUtf8(const std::string& utf8) {
        const std::wstring wide = Utf8ToWide(utf8);
        const size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
        if (!OpenClipboard(hwnd)) return false;
        bool ok = false;
        if (EmptyClipboard()) {
            HGLOBAL handle = GlobalAlloc(GMEM_MOVEABLE, bytes);
            if (handle) {
                void* mem = GlobalLock(handle);
                if (mem) {
                    std::memcpy(mem, wide.c_str(), bytes);
                    GlobalUnlock(handle);
                    if (SetClipboardData(CF_UNICODETEXT, handle) != nullptr) {
                        ok = true; // ownership transferred to the clipboard
                    } else {
                        GlobalFree(handle);
                    }
                } else {
                    GlobalFree(handle);
                }
            }
        }
        CloseClipboard();
        return ok;
    }

    // WM_CLIPBOARDUPDATE handler (UI thread). Anything equal to what we last pushed is our own
    // echo coming back and is dropped; anything new travels to the host.
    void OnLocalClipboardChanged() {
        std::string text;
        if (!ReadLocalClipboard(text) || text.empty()) return;
        if (text.size() > nn::proto::kMaxClipboardBytes) return;
        {
            std::lock_guard<std::mutex> lock(clipboard_mutex);
            if (text == last_clipboard_text) return; // echo of our own SetClipboard
            last_clipboard_text = text;
        }
        if (session && session->IsConnected()) session->SendClipboardText(text);
    }

    // ClipboardText from the host (TCP recv thread): place it on the local clipboard. The
    // resulting WM_CLIPBOARDUPDATE reads back the same string and is dropped by the guard above.
    void SetLocalClipboardUtf8(const std::string& utf8) {
        std::string set_err;
        {
            std::lock_guard<std::mutex> lock(clipboard_mutex);
            if (WriteLocalClipboardUtf8(utf8)) {
                last_clipboard_text = utf8;
            } else {
                set_err = "failed";
            }
        }
        if (!set_err.empty()) AppendLog("clipboard set failed");
    }

    // The whole gate for host-directed input, in one place.
    InputContext MakeInputContext() {
        InputContext ctx;
        ctx.session = session;
        ctx.hwnd = hwnd;
        ctx.picture = renderer.PictureRect();
        ctx.forward = options.enable_input && forwarding && GetForegroundWindow() == hwnd;
        return ctx;
    }

    void CenterWindow() {
        RECT rect{};
        GetWindowRect(hwnd, &rect);
        HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO info{sizeof(info)};
        GetMonitorInfoW(monitor, &info);
        const LONG x = info.rcWork.left + ((info.rcWork.right - info.rcWork.left) - (rect.right - rect.left)) / 2;
        const LONG y = info.rcWork.top + ((info.rcWork.bottom - info.rcWork.top) - (rect.bottom - rect.top)) / 2;
        SetWindowPos(hwnd, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    }

    // Tears the stream down and reports why the window is going away. Safe to call twice.
    void Finish(std::wstring reason) {
        {
            std::string narrow = "finish: ";
            for (wchar_t c : reason) narrow += c < 128 ? static_cast<char>(c) : '?';
            AppendLog(narrow);
        }
        queue.Cancel();
        if (session && session->IsConnected()) session->Disconnect();
        PostMessageW(hwnd, WM_APP_DISCONNECTED, 0, reinterpret_cast<LPARAM>(new std::wstring(std::move(reason))));
    }

    static Impl* FromHwnd(HWND hwnd) {
        return reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        Impl* impl = FromHwnd(hwnd);
        switch (msg) {
            case WM_SIZE:
                if (impl && wparam != SIZE_MINIMIZED) {
                    impl->renderer.SetBackbufferSize(LOWORD(lparam), HIWORD(lparam));
                }
                return 0;
            case WM_TIMER:
                if (impl && wparam == Impl::kStatsTimerId && impl->overlay.show_stats) {
                    impl->ApplyOverlay(); // refresh the HUD figures
                }
                return 0;
            case WM_INPUT:
                if (impl) {
                    impl->input.HandleRawInput(lparam, impl->MakeInputContext(), impl->held);
                    return 0;
                }
                break;
            case WM_ACTIVATE:
                if (impl) {
                    AppendLog(LOWORD(wparam) == WA_INACTIVE ? "WM_ACTIVATE inactive" : "WM_ACTIVATE active");
                    if (LOWORD(wparam) == WA_INACTIVE) {
                        // Name whoever took the foreground: this log line identified the focus
                        // steal pattern the first time it was investigated.
                        HWND fg = GetForegroundWindow();
                        wchar_t title[128]{};
                        GetWindowTextW(fg, title, 128);
                        wchar_t cls[128]{};
                        GetClassNameW(fg, cls, 128);
                        std::string narrow_title;
                        std::string narrow_cls;
                        for (wchar_t c : title) narrow_title += c < 128 ? static_cast<char>(c) : '?';
                        for (wchar_t c : cls) narrow_cls += c < 128 ? static_cast<char>(c) : '?';
                        AppendLog("foreground taken by class='" + narrow_cls + "' title='" + narrow_title + "'");
                        // The user is working elsewhere: never leave keys stuck down on the host.
                        impl->ReleaseAllToHost();
                        impl->ApplyOverlay();
                    }
                }
                break;
            case WM_KILLFOCUS:
                if (impl) {
                    AppendLog("WM_KILLFOCUS");
                    impl->ReleaseAllToHost();
                    impl->ApplyOverlay();
                }
                break;
            case WM_LBUTTONDOWN:
                if (!impl) break;
                if (!impl->forwarding && impl->options.enable_input) {
                    // The click that re-focuses us is spent locally, not forwarded.
                    AppendLog("click resumes forwarding");
                    impl->forwarding = true;
                    impl->ApplyOverlay();
                    return 0;
                }
                break;
            case WM_SETCURSOR:
                // The local cursor stays visible: zero latency and easier to aim than the
                // remote pointer inside a downscaled 4K picture (ToDesk-style).
                break;
            case WM_SYSKEYDOWN:
                if (impl && (GetKeyState(VK_MENU) & 0x8000)) {
                    if (wparam == VK_F4) {
                        // Not swallowed: Alt+F4 is the user's way out of a picture-less window.
                        // It goes through the same confirmation as the overlay's disconnect.
                        SendMessageW(hwnd, WM_CLOSE, 0, 0);
                        return 0;
                    }
                    if (wparam == VK_SPACE) return 0; // the window has no system menu to open
                }
                break;
            case WM_CLOSE:
                if (impl) {
                    if (MessageBoxW(hwnd, L"断开与主机的连接？", L"nnStream", MB_YESNO | MB_ICONQUESTION) == IDYES) {
                        DestroyWindow(hwnd);
                    }
                    return 0;
                }
                break;
            case WM_APP_DISCONNECTED: {
                if (!impl) return 0;
                std::unique_ptr<std::wstring> reason(reinterpret_cast<std::wstring*>(lparam));
                DestroyWindow(hwnd);
                if (impl->on_closed) impl->on_closed(reason ? *reason : L"已断开连接");
                return 0;
            }
            case WM_CLIPBOARDUPDATE:
                if (impl) impl->OnLocalClipboardChanged();
                return 0;
            case WM_DESTROY:
                if (impl) {
                    KillTimer(hwnd, Impl::kStatsTimerId);
                    impl->input.Unregister(nullptr);
                    impl->ReleaseAllToHost();
                    impl->queue.Cancel();
                    if (impl->session && impl->session->IsConnected()) impl->session->Disconnect();
                    if (impl->video_thread.joinable()) impl->video_thread.join();
                    if (impl->on_closed) {
                        auto cb = std::move(impl->on_closed);
                        impl->on_closed = nullptr;
                        cb(L"已断开连接");
                    }
                }
                if (!impl || impl->options.quit_on_destroy) PostQuitMessage(0);
                return 0;
            default:
                break;
        }
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
};

namespace {
} // namespace

StreamWindow::~StreamWindow() {
    Destroy();
}

SessionCallbacks StreamWindow::MakeCallbacks() {
    SessionCallbacks callbacks;
    if (!impl_) return callbacks;
    // The video hook feeds this window's queue and the audio hook its jitter buffer; the
    // disconnect hook is installed by the owner (RunDirect) because it also needs to tear the
    // window down.
    callbacks.on_video_frame = [impl = impl_](VideoFrame&& frame) { impl->queue.Push(std::move(frame)); };
    callbacks.on_audio = [impl = impl_](const int16_t* pcm, size_t frames) { impl->audio.Submit(pcm, frames); };
    // Host clipboard text -> local clipboard. Runs on the TCP recv thread; the clipboard write is
    // thread-safe (OpenClipboard/CloseClipboard) and the anti-loop guard is mutex-protected.
    callbacks.on_clipboard_text = [impl = impl_](const std::string& text) { impl->SetLocalClipboardUtf8(text); };
    return callbacks;
}

bool StreamWindow::Create(HINSTANCE inst, StreamWindowOptions opt, std::string& out_error) {
    Destroy();
    auto impl = std::make_unique<Impl>();
    impl->instance = inst;
    impl->options = opt;

    WNDCLASSEXW wc{sizeof(wc)};
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = Impl::WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr; // the flip-model swap chain paints everything
    wc.lpszClassName = kWindowClass;
    RegisterClassExW(&wc); // idempotent; the class survives several windows

    // Start invisible and size after creation, so fullscreen setup does not flash a default
    // window first.
    HWND hwnd = CreateWindowExW(0, kWindowClass, opt.title.c_str(),
                                WS_OVERLAPPEDWINDOW | WS_MAXIMIZEBOX | WS_MAXIMIZE, CW_USEDEFAULT, CW_USEDEFAULT,
                                CW_USEDEFAULT, CW_USEDEFAULT, nullptr, nullptr, inst, nullptr);
    if (!hwnd) {
        out_error = "无法创建窗口 " + HresultText(GetLastError());
        return false;
    }
    impl->hwnd = hwnd;
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(impl.get()));

    if (!impl->renderer.Initialize(hwnd, out_error)) {
        DestroyWindow(hwnd);
        return false;
    }
    RECT client{};
    GetClientRect(hwnd, &client);
    impl->renderer.SetBackbufferSize(static_cast<UINT>(client.right - client.left),
                                     static_cast<UINT>(client.bottom - client.top));
    // Hotkeys must work from the very first moment — including during the connect phase, when
    // a black fullscreen window may be all the user sees.
    impl->input.Register(hwnd);
    impl->ApplyOverlay(); // paints the "waiting for the host" hint instead of bare black
    impl_ = impl.release();
    return true;
}

void StreamWindow::AttachSession(Session* session) {
    if (!impl_ || !session) return;
    impl_->session = session;
    // Audio failure is not fatal to the stream: report it and continue video-only.
    std::string audio_error;
    if (!impl_->audio.Start(audio_error)) {
        OutputDebugStringW((L"[audio] " + Utf8ToWide(audio_error)).c_str());
    }
    // Connected and focused: control goes straight to the host (unless disabled for this host).
    impl_->forwarding = impl_->options.enable_input;
    SetTimer(impl_->hwnd, Impl::kStatsTimerId, 1000, nullptr);
    // Clipboard text sync: the listener posts WM_CLIPBOARDUPDATE whenever the local clipboard
    // changes; host-side changes arrive as ClipboardText control messages (see DlgProc).
    AddClipboardFormatListener(impl_->hwnd);
    impl_->video_thread = std::thread([impl = impl_] { impl->VideoThread(); });
}

void StreamWindow::OnConnectionLost(std::wstring reason) {
    if (!impl_) return;
    impl_->queue.Cancel();
    PostMessageW(impl_->hwnd, WM_APP_DISCONNECTED, 0, reinterpret_cast<LPARAM>(new std::wstring(std::move(reason))));
}

void StreamWindow::Show() {
    if (impl_) {
        ShowWindow(impl_->hwnd, SW_SHOW);
        // Take focus immediately: keyboard forwarding requires the stream window to be the
        // foreground window, and the user expects to type (e.g. a lock-screen password on the
        // host) the moment the picture shows up.
        SetForegroundWindow(impl_->hwnd);
        SetFocus(impl_->hwnd);
    }
}

void StreamWindow::SetNotice(std::wstring text) {
    if (!impl_) return;
    impl_->notice = std::move(text);
    impl_->ApplyOverlay();
}

void StreamWindow::Destroy() {
    if (!impl_) return;
    Impl* impl = impl_;
    impl_ = nullptr;
    HWND hwnd = impl->hwnd;
    RemoveClipboardFormatListener(hwnd);
    impl->queue.Cancel();
    if (impl->session && impl->session->IsConnected()) impl->session->Disconnect();
    if (hwnd) DestroyWindow(hwnd);
    if (impl->video_thread.joinable()) {
        if (impl->video_thread.get_id() == std::this_thread::get_id()) {
            impl->video_thread.detach();
        } else {
            impl->video_thread.join();
        }
    }
    delete impl;
}

HWND StreamWindow::hwnd() const {
    return impl_ ? impl_->hwnd : nullptr;
}

void StreamWindow::SetOnClosed(std::function<void(std::wstring reason)> cb) {
    if (impl_) impl_->on_closed = std::move(cb);
}

int StreamWindow::RunMessageLoop() {
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

int RunDirect(HINSTANCE inst, const LaunchOptions& opt) {
    if (opt.host.empty()) {
        std::fwprintf(stderr, L"ERROR: --connect requires an address\n");
        return 3;
    }

    StreamWindowOptions options;
    // Loopback means the self-loop test in UDP mode; through TCP media it is the SSH tunnel.
    options.enable_input = !opt.no_input && (!IsLoopbackHost(opt.host) || opt.use_tcp_media);
    options.quit_on_destroy = true; // --connect mode: the stream window is the whole process
    options.title = L"nnStream — " + Utf8ToWide(opt.host);

    // Declared before the window on purpose: the window's teardown touches the session during
    // destruction, so the session must outlive it.
    Session session;
    StreamWindow window;
    std::string error;
    if (!window.Create(inst, options, error)) {
        std::fwprintf(stderr, L"ERROR: %hs\n", error.c_str());
        return 1;
    }

    SessionConfig cfg{};
    cfg.width = opt.width;
    cfg.height = opt.height;
    cfg.fps = opt.fps;
    cfg.fec_percent = opt.fec_percent;
    cfg.bitrate_kbps = opt.bitrate_kbps;
    cfg.use_virtual_display = opt.use_virtual_display;
    cfg.audio_enabled = opt.audio_enabled;
    cfg.use_tcp_media = opt.use_tcp_media;
    std::wstring message;
    SessionCallbacks callbacks = window.MakeCallbacks();
    callbacks.on_disconnected = [&window](std::wstring reason) { window.OnConnectionLost(std::move(reason)); };
    const ConnectError connect_error =
        session.Connect(opt.host, opt.control_port, proto::kDefaultMediaPort, cfg, callbacks, message);
    if (connect_error != ConnectError::kNone) {
        std::fwprintf(stderr, L"ERROR: %ls\n", message.c_str());
        return 2;
    }

    bool closed = false;
    std::wstring closed_reason;
    window.SetOnClosed([&](std::wstring reason) {
        closed = true;
        closed_reason = std::move(reason);
    });
    window.AttachSession(&session);
    window.Show();
    StreamWindow::RunMessageLoop();
    session.Disconnect();
    return closed ? 0 : 1;
}

} // namespace nn::client
