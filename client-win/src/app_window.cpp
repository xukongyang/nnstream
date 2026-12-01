#include "app_window.hpp"
#include "log.hpp"
#include "messages.hpp"
#include "parse_util.hpp"
#include "session.hpp"
#include "settings.hpp"
#include "stream_window.hpp"

#include "resource.h"

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>

#include <chrono>
#include <cstring>
#include <memory>
#include <string>
#include <thread>

namespace nn::client {
namespace {

constexpr UINT WM_APP_CONNECT_RESULT = WM_APP + 1; // wparam: 1 = ok; lparam: unused
constexpr UINT WM_APP_STREAM_ENDED = WM_APP + 2;   // lparam: std::wstring* reason (owned by UI)

// Rounding a 9pt dialog font means control rects need a little slack; the dialog is fixed-size.
void EnableAllControls(HWND hwnd, bool enabled) {
    for (const int id : {IDC_HOST_COMBO, IDC_MODE_PHYSICAL, IDC_MODE_VDD, IDC_RESOLUTION_COMBO, IDC_FPS_COMBO,
                         IDC_BITRATE_COMBO, IDC_FEC_COMBO, IDC_AUDIO_CHECK, IDC_TCP_MEDIA_CHECK, IDC_CODEC_COMBO,
                         IDC_CONNECT_BUTTON}) {
        EnableWindow(GetDlgItem(hwnd, id), enabled ? TRUE : FALSE);
    }
}

void CenterOnScreen(HWND hwnd) {
    RECT rect{};
    if (!GetWindowRect(hwnd, &rect)) return;
    HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info{sizeof(info)};
    GetMonitorInfoW(monitor, &info);
    const LONG x = info.rcWork.left + ((info.rcWork.right - info.rcWork.left) - (rect.right - rect.left)) / 2;
    const LONG y = info.rcWork.top + ((info.rcWork.bottom - info.rcWork.top) - (rect.bottom - rect.top)) / 2;
    SetWindowPos(hwnd, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
}

} // namespace

struct AppWindow::Impl {
    HINSTANCE inst = nullptr;
    HWND hwnd = nullptr;
    Settings settings;
    bool opt_no_input = false;
    std::string opt_host_override;

    std::unique_ptr<Session> session;
    std::unique_ptr<StreamWindow> stream;
    std::thread connect_thread;
    bool streaming = false;

    // Auto-reconnect: set when the session died on its own (not when the user closed the
    // stream window), consumed by the on_closed hook through a one-shot timer.
    static constexpr int kReconnectMaxAttempts = 3;
    static constexpr UINT kReconnectTimerId = 1;
    static constexpr UINT kReconnectDelayMs = 2000;
    bool session_lost = false;
    int reconnect_left = 0;

    // Scratch for the connect thread; read by the UI thread after joining it.
    std::string connect_host;
    SessionConfig connect_cfg;
    bool connect_ok = false;
    std::wstring connect_message;

    std::wstring ConnectFailureText() const {
        return L"连接失败：" + connect_message;
    }

    void SetStatus(const std::wstring& text) {
        SetWindowTextW(GetDlgItem(hwnd, IDC_STATUS_TEXT), text.c_str());
    }

    std::wstring HostBoxText() const {
        wchar_t buf[256]{};
        GetWindowTextW(GetDlgItem(hwnd, IDC_HOST_COMBO), buf, 256);
        return buf;
    }

    void SelectResolutionUi(uint16_t width, uint16_t height) {
        const HWND combo = GetDlgItem(hwnd, IDC_RESOLUTION_COMBO);
        wchar_t wanted[32];
        swprintf_s(wanted, L"%ux%u", width, height);
        wchar_t item[32]{};
        for (int i = 0; i < ComboBox_GetCount(combo); ++i) {
            if (ComboBox_GetLBText(combo, i, item) > 0 && item == std::wstring(wanted)) {
                ComboBox_SetCurSel(combo, i);
                return;
            }
        }
        ComboBox_SetCurSel(combo, 0);
    }

    bool ResolutionUiSelected(uint16_t& width, uint16_t& height) const {
        const HWND combo = GetDlgItem(hwnd, IDC_RESOLUTION_COMBO);
        wchar_t item[32]{};
        if (ComboBox_GetLBText(combo, ComboBox_GetCurSel(combo), item) <= 0) return false;
        unsigned w = 0, h = 0;
        if (swscanf_s(item, L"%ux%u", &w, &h) != 2) return false;
        width = static_cast<uint16_t>(w);
        height = static_cast<uint16_t>(h);
        return true;
    }

    void UpdateResolutionEnabled() {
        const bool virtual_mode = IsDlgButtonChecked(hwnd, IDC_MODE_VDD) == BST_CHECKED;
        const HWND combo = GetDlgItem(hwnd, IDC_RESOLUTION_COMBO);
        EnableWindow(combo, virtual_mode ? TRUE : FALSE);
        if (!virtual_mode) SetWindowTextW(combo, L"跟随主机显示器");
    }

    // The host drops FEC parity on the TCP media path (TCP retransmits anyway), so the selector
    // is only meaningful for plain UDP; grey it out while TCP media is ticked.
    void UpdateFecEnabled() {
        const bool tcp_media = IsDlgButtonChecked(hwnd, IDC_TCP_MEDIA_CHECK) == BST_CHECKED;
        EnableWindow(GetDlgItem(hwnd, IDC_FEC_COMBO), tcp_media ? FALSE : TRUE);
    }

    void PopulateFromSettings() {
        const HWND host_combo = GetDlgItem(hwnd, IDC_HOST_COMBO);
        // Fixed startup state per the user's workflow: the box always opens at the loopback host,
        // the home tunnel entry is the second choice, and other recently used addresses follow.
        // The last-connected host is deliberately NOT restored as the visible value.
        SetWindowTextW(host_combo, L"127.0.0.1");
        ComboBox_ResetContent(host_combo);
        ComboBox_AddString(host_combo, L"127.0.0.1");
        ComboBox_AddString(host_combo, L"192.168.1.198");
        for (const std::string& recent : settings.recent_hosts) {
            const std::wstring w = Utf8ToWide(recent);
            if (w != L"127.0.0.1" && w != L"192.168.1.198") ComboBox_AddString(host_combo, w.c_str());
        }
        // The dialog template cannot carry combo items, so every list is filled in code — without
        // this the resolution/fps/bitrate/fec boxes are empty and nothing can be picked.
        const auto fill_combo = [](HWND combo, const std::initializer_list<const wchar_t*>& items) {
            ComboBox_ResetContent(combo);
            for (const wchar_t* item : items) ComboBox_AddString(combo, item);
        };
        fill_combo(GetDlgItem(hwnd, IDC_RESOLUTION_COMBO), {L"1920x1080", L"2560x1440", L"3840x2160"});
        fill_combo(GetDlgItem(hwnd, IDC_FPS_COMBO), {L"30", L"60", L"120"});
        fill_combo(GetDlgItem(hwnd, IDC_FEC_COMBO), {L"0", L"10", L"15", L"20"});
        // Preset Mbps values; the box stays editable for anything else in range.
        fill_combo(GetDlgItem(hwnd, IDC_BITRATE_COMBO), {L"5", L"10", L"20", L"30"});
        // H.264 first and always the startup default (decodes on every Windows); switching to
        // HEVC/AV1 is a per-session choice and is not restored on the next launch.
        fill_combo(GetDlgItem(hwnd, IDC_CODEC_COMBO), {L"H.264 (兼容)", L"HEVC (默认画质)", L"AV1 (高效压缩)"});
        ComboBox_SetCurSel(GetDlgItem(hwnd, IDC_CODEC_COMBO), 0);
        CheckRadioButton(hwnd, IDC_MODE_PHYSICAL, IDC_MODE_VDD,
                         settings.display_mode == DisplayMode::kVirtualDisplay ? IDC_MODE_VDD : IDC_MODE_PHYSICAL);
        SelectResolutionUi(settings.width, settings.height);
        const auto select_number = [](HWND combo, int value) {
            wchar_t wanted[16];
            swprintf_s(wanted, L"%d", value);
            wchar_t item[16]{};
            for (int i = 0; i < ComboBox_GetCount(combo); ++i) {
                if (ComboBox_GetLBText(combo, i, item) > 0 && item == std::wstring(wanted)) {
                    ComboBox_SetCurSel(combo, i);
                    return;
                }
            }
            ComboBox_SetCurSel(combo, 0);
        };
        select_number(GetDlgItem(hwnd, IDC_FPS_COMBO), settings.fps);
        select_number(GetDlgItem(hwnd, IDC_FEC_COMBO), settings.fec_percent);
        // The bitrate box holds editable Mbps text; start from the saved value.
        SetWindowTextW(GetDlgItem(hwnd, IDC_BITRATE_COMBO),
                       std::to_wstring(settings.bitrate_kbps / 1000).c_str());
        CheckDlgButton(hwnd, IDC_AUDIO_CHECK, settings.audio_enabled ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(hwnd, IDC_TCP_MEDIA_CHECK, settings.tcp_media ? BST_CHECKED : BST_UNCHECKED);
        UpdateResolutionEnabled();
        UpdateFecEnabled();
    }

    // Collects everything the dialog says into a SessionConfig. false = invalid input; the
    // status line then explains why.
    bool CollectConfig(SessionConfig& cfg) {
        const std::wstring host_w(Trim(HostBoxText()));
        if (host_w.empty()) {
            SetStatus(L"请输入主机地址");
            return false;
        }
        wchar_t bitrate_text[64]{};
        GetWindowTextW(GetDlgItem(hwnd, IDC_BITRATE_COMBO), bitrate_text, 64);
        const auto bitrate = ParseBitrateKbps(bitrate_text);
        if (!bitrate) {
            SetStatus(L"码率需为 5 到 300 之间的数字");
            return false;
        }
        cfg.fps = static_cast<uint16_t>(ComboBox_GetCurSel(GetDlgItem(hwnd, IDC_FPS_COMBO)) == 0
                                            ? 30
                                            : ComboBox_GetCurSel(GetDlgItem(hwnd, IDC_FPS_COMBO)) == 1 ? 60 : 120);
        cfg.fec_percent = static_cast<uint16_t>(ComboBox_GetCurSel(GetDlgItem(hwnd, IDC_FEC_COMBO)) == 0
                                                   ? 0
                                                   : ComboBox_GetCurSel(GetDlgItem(hwnd, IDC_FEC_COMBO)) == 1 ? 10
                                                           : ComboBox_GetCurSel(GetDlgItem(hwnd, IDC_FEC_COMBO)) == 2
                                                               ? 15
                                                               : 20);
        cfg.bitrate_kbps = *bitrate;
        // 0 = HEVC (default), 1 = H.264, 2 = AV1 — matching the combo fill order above.
        const LONG codec_sel = ComboBox_GetCurSel(GetDlgItem(hwnd, IDC_CODEC_COMBO));
        cfg.codec = codec_sel <= 0   ? nn::proto::CodecType::Hevc8Bit
                    : codec_sel == 1 ? nn::proto::CodecType::H264
                                     : nn::proto::CodecType::Av1;
        cfg.audio_enabled = IsDlgButtonChecked(hwnd, IDC_AUDIO_CHECK) == BST_CHECKED;
        cfg.use_tcp_media = IsDlgButtonChecked(hwnd, IDC_TCP_MEDIA_CHECK) == BST_CHECKED;
        cfg.use_virtual_display = IsDlgButtonChecked(hwnd, IDC_MODE_VDD) == BST_CHECKED;
        if (cfg.use_virtual_display) {
            if (!ResolutionUiSelected(cfg.width, cfg.height)) {
                SetStatus(L"请选择虚拟显示器分辨率");
                return false;
            }
        }
        return true;
    }

    void OnConnect() {
        if (streaming || connect_thread.joinable()) return;
        SessionConfig cfg{};
        const std::wstring host_display(Trim(HostBoxText()));
        if (!CollectConfig(cfg)) return;
        connect_host = Narrow(host_display);
        connect_cfg = cfg;

        SetStatus(L"正在连接 " + host_display + L"…");
        EnableAllControls(hwnd, false);
        if (!stream) {
            stream = std::make_unique<StreamWindow>();
            StreamWindowOptions options;
            // A loopback address normally means the self-loop test on this machine, where
            // forwarding input would move the local cursor. Through TCP media, though, 127.0.0.1
            // is the SSH tunnel pointing at the remote host, and forwarding is the whole point.
            options.enable_input = !opt_no_input &&
                                   (!IsLoopbackHost(connect_host) || connect_cfg.use_tcp_media);
            options.title = L"nnStream — " + Utf8ToWide(connect_host);
        std::string error;
        if (!stream->Create(inst, options, error)) {
            AppendLog("stream window creation failed: " + error);
            stream.reset();
            EnableAllControls(hwnd, true);
            SetStatus(L"连接失败：无法创建串流窗口");
            return;
        }
        }

        SessionCallbacks callbacks = stream->MakeCallbacks();
        StreamWindow* stream_ptr = stream.get();
        session = std::make_unique<Session>();
        Session* session_ptr = session.get();
        callbacks.on_disconnected = [this, stream_ptr, session_ptr](std::wstring reason) {
            // A loss reconnects automatically; a host-refused request (ServerError, e.g. an
            // unsupported codec) would just fail again, so it shows the error instead.
            session_lost = !session_ptr->lost_by_host_error();
            stream_ptr->OnConnectionLost(std::move(reason));
        };
        connect_thread = std::thread([this, session_ptr, callbacks, host = connect_host]() {
            std::wstring message;
            const auto started = std::chrono::steady_clock::now();
            const ConnectError error = session_ptr->Connect(host, proto::kDefaultControlPort, proto::kDefaultMediaPort,
                                                            connect_cfg, callbacks, message);
            // A refused connection retries internally for ~2 s and a silent one times out at 4 s;
            // make sure the busy marker has time to show before the result arrives.
            const auto elapsed = std::chrono::steady_clock::now() - started;
            if (elapsed < std::chrono::milliseconds(800)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(800) - elapsed);
            }
            connect_message = std::move(message);
            connect_ok = error == ConnectError::kNone;
            PostMessageW(hwnd, WM_APP_CONNECT_RESULT, connect_ok ? 1 : 0, 0);
        });
    }

    void OnConnectResult(bool ok) {
        if (connect_thread.joinable()) connect_thread.join();
        EnableAllControls(hwnd, true);
        AppendLog(ok ? "connect succeeded" : "connect failed: " + Narrow(connect_message));
        if (!ok) {
            stream.reset();
            session.reset();
            SetStatus(ConnectFailureText());
            return;
        }
        RememberHost(settings, connect_host);
        // The display mode, resolution, fps, fec, bitrate and audio check all flow into settings.
        settings.display_mode = IsDlgButtonChecked(hwnd, IDC_MODE_VDD) == BST_CHECKED ? DisplayMode::kVirtualDisplay
                                                                                      : DisplayMode::kPhysicalPrimary;
        uint16_t width = 0;
        uint16_t height = 0;
        if (ResolutionUiSelected(width, height)) {
            settings.width = width;
            settings.height = height;
        }
        settings.fps = connect_cfg.fps;
        settings.fec_percent = connect_cfg.fec_percent;
        settings.bitrate_kbps = connect_cfg.bitrate_kbps;
        settings.codec = static_cast<uint8_t>(connect_cfg.codec);
        settings.audio_enabled = connect_cfg.audio_enabled;
        settings.tcp_media = connect_cfg.use_tcp_media;
        SaveSettings(DefaultSettingsPath(), settings);

        if (IsLoopbackHost(connect_host) && !connect_cfg.use_tcp_media) {
            stream->SetNotice(L"连接的是本机：键鼠转发已关闭");
        }

        ShowWindow(hwnd, SW_HIDE);
        streaming = true;
        reconnect_left = kReconnectMaxAttempts;
        stream->SetOnClosed([this](std::wstring reason) {
            streaming = false;
            stream.reset();  // window teardown reads the session, so it must go first
            session.reset();
            ::ShowWindow(hwnd, SW_SHOW);
            if (session_lost && reconnect_left > 0) {
                --reconnect_left;
                SetStatus(reason + L"\n连接丢失，2 秒后自动重连（剩 " + std::to_wstring(reconnect_left) + L" 次）");
                SetTimer(hwnd, kReconnectTimerId, kReconnectDelayMs, nullptr);
                return;
            }
            session_lost = false;
            SetStatus(std::move(reason));
        });
        stream->AttachSession(session.get());
        stream->Show();
    }

    static std::string Narrow(const std::wstring& wide) {
        const int len = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
        std::string out(len > 1 ? static_cast<size_t>(len - 1) : 0, '\0');
        if (!out.empty()) WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, out.data(), len, nullptr, nullptr);
        return out;
    }

    static INT_PTR CALLBACK DlgProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        switch (msg) {
            case WM_INITDIALOG:
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, lparam);
                CenterOnScreen(hwnd);
                return TRUE;
            case WM_COMMAND:
                if (Impl* impl = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA))) {
                    if (LOWORD(wparam) == IDC_CONNECT_BUTTON && HIWORD(wparam) == BN_CLICKED) {
                        impl->OnConnect();
                        return TRUE;
                    }
                    if ((LOWORD(wparam) == IDC_MODE_PHYSICAL || LOWORD(wparam) == IDC_MODE_VDD) &&
                        HIWORD(wparam) == BN_CLICKED) {
                        impl->UpdateResolutionEnabled();
                        return TRUE;
                    }
                    if (LOWORD(wparam) == IDC_TCP_MEDIA_CHECK && HIWORD(wparam) == BN_CLICKED) {
                        impl->UpdateFecEnabled();
                        return TRUE;
                    }
                }
                break;
            case WM_TIMER:
                if (wparam == Impl::kReconnectTimerId) {
                    KillTimer(hwnd, Impl::kReconnectTimerId);
                    if (Impl* impl = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA))) {
                        impl->OnConnect();
                    }
                    return TRUE;
                }
                break;
            case WM_APP_CONNECT_RESULT: {
                if (Impl* impl = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA))) {
                    impl->OnConnectResult(wparam != 0);
                }
                return TRUE;
            }
            case WM_APP_STREAM_ENDED: {
                if (Impl* impl = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA))) {
                    std::unique_ptr<std::wstring> reason(reinterpret_cast<std::wstring*>(lparam));
                    // stream/session are already reset by the on_closed hook before this lands.
                    ::ShowWindow(hwnd, SW_SHOW);
                    impl->SetStatus(reason ? *reason : L"已断开连接");
                }
                return TRUE;
            }
            case WM_CLOSE:
                DestroyWindow(hwnd);
                return TRUE;
            case WM_NCDESTROY:
                PostQuitMessage(0);
                return TRUE;
            default:
                break;
        }
        return FALSE;
    }
};

AppWindow::AppWindow(HINSTANCE inst) {
    impl_ = new Impl{inst};
}

AppWindow::~AppWindow() {
    if (impl_) {
        // A Connect() in flight takes at most ~8 s (connect + handshake deadlines). Waiting is
        // the price of not writing into freed memory; the thread only touches impl_ members and
        // posts to a possibly-dead hwnd, which fails harmlessly after DestroyWindow.
        if (impl_->connect_thread.joinable()) impl_->connect_thread.join();
        if (impl_->hwnd) DestroyWindow(impl_->hwnd);
        delete impl_;
        impl_ = nullptr;
    }
}

bool AppWindow::Create(std::string& out_error) {
    HWND hwnd = CreateDialogParamW(impl_->inst, MAKEINTRESOURCEW(IDD_MAIN), nullptr, Impl::DlgProc,
                                   reinterpret_cast<LPARAM>(impl_));
    if (!hwnd) {
        out_error = "无法创建主窗口 " + std::to_string(GetLastError());
        return false;
    }
    impl_->hwnd = hwnd;
    impl_->PopulateFromSettings();
    if (!impl_->opt_host_override.empty()) {
        SetWindowTextW(GetDlgItem(hwnd, IDC_HOST_COMBO), Utf8ToWide(impl_->opt_host_override).c_str());
    }
    ShowWindow(hwnd, SW_SHOW);
    return true;
}

HWND AppWindow::hwnd() const {
    return impl_ ? impl_->hwnd : nullptr;
}

void AppWindow::SetLaunchOptions(bool no_input, const std::string& host_override) {
    impl_->opt_no_input = no_input;
    impl_->opt_host_override = host_override;
}

void AppWindow::ShowAfterStream(std::wstring status) {
    if (!impl_) return;
    ShowWindow(impl_->hwnd, SW_SHOW);
    impl_->SetStatus(std::move(status));
}

} // namespace nn::client
