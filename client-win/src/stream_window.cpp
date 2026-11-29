#include "app.hpp"
#include "audio_sink.hpp"
#include "layout.hpp"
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
    bool window_tracking = true; // first window-mode resize adjusts the window to the picture

    void VideoThread() {
        std::string error;
        // COM and Media Foundation are thread-bound: the decoder is created here and never
        // leaves this thread.
        if (!renderer.device() || !decoder.Initialize(renderer.device(), error)) {
            Finish(L"解码器初始化失败：" + Utf8ToWide(error));
            return;
        }

        UINT picture_w = 0;
        UINT picture_h = 0;
        while (!queue.cancelled()) {
            VideoFrame frame;
            if (!queue.Pop(frame, 200)) continue;
            Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
            UINT w = 0;
            UINT h = 0;
            double decode_ms = 0.0;
            std::string submit_error;
            const bool is_idr = (frame.frame_flags & proto::kVideoFlagIdr) != 0;
            const DecodeStatus status = decoder.Submit(frame.data.data(), frame.data.size(), is_idr, texture, w, h,
                                                       decode_ms, submit_error);
            if (status == DecodeStatus::kGotFrame) {
                if (w != picture_w || h != picture_h) {
                    picture_w = w;
                    picture_h = h;
                    OnPictureSizeChanged(w, h);
                }
                if (!renderer.PresentFrame(texture.Get(), w, h, error)) {
                    Finish(L"画面呈现失败：" + Utf8ToWide(error));
                    return;
                }
                session->RecordDecodedFrame(frame.data.size(), decode_ms, frame.host_encode_10us / 100.0);
            } else if (status == DecodeStatus::kError) {
                // Without a reference picture every following frame turns to noise, so the host
                // must restart with a keyframe.
                session->RequestIdr();
            }
            texture = nullptr; // hand the surface back immediately
        }
    }

    void OnPictureSizeChanged(UINT w, UINT h) {
        if (window_tracking && !options.start_fullscreen) {
            // Size the window once to the picture (capped to 80% of the work area).
            HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFO info{sizeof(info)};
            GetMonitorInfoW(monitor, &info);
            const LONG max_w = (info.rcWork.right - info.rcWork.left) * 8 / 10;
            const LONG max_h = (info.rcWork.bottom - info.rcWork.top) * 8 / 10;
            const RECT fit = ComputePictureRect(static_cast<UINT>(max_w), static_cast<UINT>(max_h), w, h);
            const LONG win_w = fit.right - fit.left;
            const LONG win_h = fit.bottom - fit.top;
            RECT adjusted{};
            AdjustWindowRect(&adjusted, WS_OVERLAPPEDWINDOW, FALSE);
            SetWindowPos(hwnd, nullptr, 0, 0, win_w + (adjusted.right - adjusted.left),
                         win_h + (adjusted.bottom - adjusted.top), SWP_NOMOVE | SWP_NOZORDER);
            CenterWindow();
            window_tracking = false;
        }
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
            case WM_KEYDOWN:
                // Temporary for this task: Esc closes the window. The overlay task replaces it.
                if (impl && wparam == VK_ESCAPE) {
                    impl->Finish(L"已断开连接");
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
            case WM_DESTROY:
                if (impl) {
                    impl->queue.Cancel();
                    if (impl->session && impl->session->IsConnected()) impl->session->Disconnect();
                    if (impl->video_thread.joinable()) impl->video_thread.join();
                    if (impl->on_closed) {
                        auto cb = std::move(impl->on_closed);
                        impl->on_closed = nullptr;
                        cb(L"已断开连接");
                    }
                }
                PostQuitMessage(0);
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
    HWND hwnd = CreateWindowExW(0, kWindowClass, opt.title.c_str(), WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                                CW_USEDEFAULT, CW_USEDEFAULT, nullptr, nullptr, inst, nullptr);
    if (!hwnd) {
        out_error = "无法创建窗口 " + HresultText(GetLastError());
        return false;
    }
    impl->hwnd = hwnd;
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(impl.get()));

    if (opt.start_fullscreen) {
        HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO info{sizeof(info)};
        GetMonitorInfoW(monitor, &info);
        SetWindowLongPtrW(hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(hwnd, HWND_TOP, info.rcMonitor.left, info.rcMonitor.top, info.rcMonitor.right - info.rcMonitor.left,
                     info.rcMonitor.bottom - info.rcMonitor.top, SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
    }

    if (!impl->renderer.Initialize(hwnd, out_error)) {
        DestroyWindow(hwnd);
        return false;
    }
    RECT client{};
    GetClientRect(hwnd, &client);
    impl->renderer.SetBackbufferSize(static_cast<UINT>(client.right - client.left),
                                     static_cast<UINT>(client.bottom - client.top));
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
    impl_->video_thread = std::thread([impl = impl_] { impl->VideoThread(); });
}

void StreamWindow::OnConnectionLost(std::wstring reason) {
    if (!impl_) return;
    impl_->queue.Cancel();
    PostMessageW(impl_->hwnd, WM_APP_DISCONNECTED, 0, reinterpret_cast<LPARAM>(new std::wstring(std::move(reason))));
}

void StreamWindow::Show() {
    if (impl_) ShowWindow(impl_->hwnd, SW_SHOW);
}

void StreamWindow::Destroy() {
    if (!impl_) return;
    Impl* impl = impl_;
    impl_ = nullptr;
    HWND hwnd = impl->hwnd;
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
    options.enable_input = !opt.no_input && !IsLoopbackHost(opt.host);
    options.start_fullscreen = !opt.start_windowed;
    options.title = L"nnStream — " + Utf8ToWide(opt.host);

    StreamWindow window;
    std::string error;
    if (!window.Create(inst, options, error)) {
        std::fwprintf(stderr, L"ERROR: %hs\n", error.c_str());
        return 1;
    }

    Session session;
    SessionConfig cfg{};
    cfg.width = opt.width;
    cfg.height = opt.height;
    cfg.fps = opt.fps;
    cfg.fec_percent = opt.fec_percent;
    cfg.bitrate_kbps = opt.bitrate_kbps;
    cfg.use_virtual_display = opt.use_virtual_display;
    cfg.audio_enabled = opt.audio_enabled;
    std::wstring message;
    SessionCallbacks callbacks = window.MakeCallbacks();
    callbacks.on_disconnected = [&window](std::wstring reason) { window.OnConnectionLost(std::move(reason)); };
    const ConnectError connect_error =
        session.Connect(opt.host, proto::kDefaultControlPort, proto::kDefaultMediaPort, cfg, callbacks, message);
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
