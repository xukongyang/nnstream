#include "video_encoder.hpp"
#include "audio_capture.hpp"
#include "display_manager.hpp"
#include "dxgi_capture.hpp"
#include "clipboard_text.hpp"
#include "host_ipc.hpp"
#include "input_injector.hpp"
#include "net_server.hpp"
#include "nnstream/protocol.hpp"
#include "nnstream/video_packetizer.hpp"
#include "service_host.hpp"
#include "tray_app.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <deque>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <avrt.h>
#include <mmsystem.h>
#include <shellapi.h>

namespace {

constexpr uint64_t kVirtualDisplayIdleGraceMs = 5ULL * 60ULL * 1000ULL; // 5 minutes keep-warm grace period

std::atomic<bool> g_quit{false};

void SignalHandler(int) {
    g_quit = true;
}

uint64_t NowMicros() {
    using namespace std::chrono;
    return static_cast<uint64_t>(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}

void BusyWaitMicros(uint32_t us) {
    if (us == 0) return;
    const auto end = std::chrono::steady_clock::now() + std::chrono::microseconds(us);
    while (std::chrono::steady_clock::now() < end) {
        _mm_pause();
    }
}

struct SendJob {
    uint32_t frame_id = 0;
    nn::win::EncodedFrame encoded;
    nn::proto::StreamConfig cfg{};
    uint16_t host_encode_10us = 0;
};

class HostApp {
public:
    uint16_t control_port_ = nn::proto::kDefaultControlPort;
    uint16_t media_port_ = nn::proto::kDefaultMediaPort;
    // Lives across stream restarts on purpose: its cached last frame is what lets a fresh
    // stream produce its first frame instantly on a still desktop.
    nn::win::DxgiCapture capture_;

    bool Start() {
        timeBeginPeriod(1);
        nn::win::SyncThreadToInputDesktop();

        status_writer_.Initialize();
        local_ip_ = nn::win::QueryLocalIpv4();

        injector_ = nn::win::CreateDefaultInputInjector();
        injector_->Initialize([this](const nn::proto::GamepadRumble& rumble) {
            server_.SendGamepadRumble(rumble);
        });

        const auto gpu_info = nn::win::DxgiCapture::QueryPrimaryGpuAdapter();
        std::string detected_gpu_label;
        if (!gpu_info.name.empty()) {
            if (gpu_info.vendor_id == 0x1002u) {
                detected_gpu_label = gpu_info.name + " (AMF)";
            } else if (gpu_info.vendor_id == 0x8086u) {
                detected_gpu_label = gpu_info.name + " (QSV)";
            } else if (gpu_info.vendor_id == 0x10DEu) {
                detected_gpu_label = gpu_info.name + " (NVENC)";
            } else {
                detected_gpu_label = gpu_info.name;
            }
        } else {
            detected_gpu_label = "Hardware GPU";
        }

        nn::proto::ServerHello hello{};
        hello.protocol_version = nn::proto::kProtocolVersion;
        hello.server_udp_port = nn::proto::kDefaultMediaPort;
        hello.has_virtual_display_driver = display_mgr_.HasVirtualDisplayDriver() ? 1 : 0;
        hello.has_vigem_driver = injector_->HasGamepadDriver() ? 1 : 0;
        std::snprintf(hello.gpu_name, sizeof(hello.gpu_name), "%s", detected_gpu_label.c_str());
        std::cout << "[Host] Primary GPU reported to clients: " << hello.gpu_name << "\n";
        has_vdd_ = hello.has_virtual_display_driver != 0;
        has_vigem_ = hello.has_vigem_driver != 0;

        nn::win::ServerCallbacks cbs{};
        cbs.on_start_stream = [this](const nn::proto::StreamConfig& cfg) { StartStream(cfg); };
        cbs.on_stop_stream = [this]() { StopStream(); };
        cbs.on_update_config = [this](const nn::proto::StreamConfig& cfg) { UpdateConfig(cfg); };
        cbs.on_request_idr = [this]() { force_idr_ = true; };
        cbs.on_mouse_abs = [this](const auto& p) {
            ++stat_mouse_abs_;
            injector_->InjectMouseAbs(p);
        };
        cbs.on_mouse_rel = [this](const auto& p) {
            ++stat_mouse_rel_;
            injector_->InjectMouseRel(p);
        };
        cbs.on_mouse_btn = [this](const auto& p) {
            ++stat_mouse_btn_;
            injector_->InjectMouseButton(p);
        };
        cbs.on_mouse_wheel = [this](const auto& p) { injector_->InjectMouseWheel(p); };
        cbs.on_key = [this](const auto& p) {
            ++stat_keys_;
            injector_->InjectKey(p);
        };
        cbs.on_gamepad = [this](const auto& p) { injector_->InjectGamepad(p); };
        cbs.on_clipboard_text = [this](const std::string& text) {
            // From the client's clipboard onto ours. Record it as the last local set so the
            // poller does not bounce the same text straight back.
            std::string set_err;
            if (nn::win::SetClipboardTextUtf8(text, set_err)) {
                std::lock_guard<std::mutex> lock(clipboard_mutex_);
                last_clipboard_text_ = text;
            } else {
                std::cerr << "[Clipboard] Set failed: " << set_err << "\n";
            }
        };

        std::string err;
        if (!server_.Start(control_port_, media_port_, hello, std::move(cbs), err)) {
            std::cerr << "[Host] Failed to start NetServer: " << err << "\n";
            return false;
        }

        PublishStatus();

        std::cout << "[nnstream-host] Listening on TCP " << nn::proto::kDefaultControlPort
                  << " / UDP " << nn::proto::kDefaultMediaPort << " (LAN IP: " << local_ip_ << ")\n"
                  << "  Virtual Display Driver detected: " << (hello.has_virtual_display_driver ? "YES" : "NO") << "\n"
                  << "  ViGEmBus Xbox Gamepad Driver:    " << (hello.has_vigem_driver ? "YES" : "NO") << "\n";
        return true;
    }

    // Tells the connected client why the encoder could not start (e.g. this GPU has no AV1
    // hardware) and that the stream is going away, instead of leaving it on a black screen.
    void NotifyClientOfEncoderFailure(const std::string& reason) {
        const std::string text =
            "编码器初始化失败：" + reason + "（请在客户端改用其他编码格式，如 HEVC）";
        if (!server_.SendControlMessage(nn::proto::ControlMsgType::ServerError, text.data(),
                                        static_cast<uint32_t>(text.size()))) {
            std::cerr << "[Stream] Could not deliver encoder failure to the client\n";
        }
    }

    void PublishStatus() {
        nn::win::HostStatusSnapshot snap{};
        snap.worker_pid = GetCurrentProcessId();
        snap.control_port = nn::proto::kDefaultControlPort;
        snap.media_port = nn::proto::kDefaultMediaPort;
        snap.client_connected = server_.HasConnectedClient() ? 1 : 0;
        snap.streaming = streaming_.load() ? 1 : 0;
        snap.has_vdd = has_vdd_ ? 1 : 0;
        snap.has_vigem = has_vigem_ ? 1 : 0;
        snap.hdr_active = active_hdr_.load() ? 1 : 0;
        snap.vdd_warm_standby = (!streaming_.load() && display_mgr_.HasPendingVirtualDisplay()) ? 1 : 0;
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            snap.width = active_width_.load();
            snap.height = active_height_.load();
            snap.fps = active_cfg_.fps;
            snap.bitrate_kbps = active_cfg_.bitrate_kbps;
        }
        const std::string cip = server_.ConnectedClientIp();
        std::snprintf(snap.client_ip, sizeof(snap.client_ip), "%s", cip.c_str());
        std::snprintf(snap.local_ip, sizeof(snap.local_ip), "%s", local_ip_.c_str());
        status_writer_.Update(snap);
    }

    void RefreshLocalIpIfNeeded() {
        if (local_ip_.empty() || local_ip_ == "127.0.0.1") {
            local_ip_ = nn::win::QueryLocalIpv4();
        }
    }

    void Stop() {
        StopStream(/*immediate_restore=*/true);
        server_.Stop();
        if (injector_) {
            injector_->Shutdown();
        }
        status_writer_.Shutdown();
        timeEndPeriod(1);
    }

    void TickIdleDisplayRestore() {
        if (streaming_.load()) {
            return;
        }
        const uint64_t deadline = vdd_restore_deadline_ms_.load();
        if (deadline != 0 && GetTickCount64() >= deadline) {
            if (vdd_restore_deadline_ms_.exchange(0) != 0 && !streaming_.load()) {
                std::cout << "[Host] Virtual display 5-minute idle grace expired; restoring original display topology...\n";
                nn::win::SyncThreadToInputDesktop();
                display_mgr_.RestoreOriginalTopology();
                PublishStatus();
            }
        }
    }

    void RestoreDisplayNowIfIdle() {
        if (streaming_.load()) {
            std::cout << "[Host] Ignoring manual display restore while stream is active.\n";
            return;
        }
        vdd_restore_deadline_ms_ = 0;
        if (display_mgr_.HasPendingVirtualDisplay()) {
            std::cout << "[Host] Manual display restore requested; restoring original display topology...\n";
            nn::win::SyncThreadToInputDesktop();
            display_mgr_.RestoreOriginalTopology();
            PublishStatus();
        }
    }

public:
    void StartClipboardSync() {
        clipboard_thread_ = std::thread([this]() {
            uint32_t last_sequence = nn::win::GetClipboardSequence();
            std::string err;
            while (!clipboard_stop_.load()) {
                for (int i = 0; i < 15 && !clipboard_stop_.load(); ++i) Sleep(100);
                if (clipboard_stop_.load()) break;
                const uint32_t sequence = nn::win::GetClipboardSequence();
                if (sequence == last_sequence) continue;
                last_sequence = sequence;
                if (!streaming_.load() || !server_.HasConnectedClient()) continue;
                nn::win::SyncThreadToInputDesktop();
                std::string text;
                if (!nn::win::GetClipboardTextUtf8(text, err)) {
                    err.clear(); // no text on the clipboard: nothing to sync
                    continue;
                }
                std::lock_guard<std::mutex> lock(clipboard_mutex_);
                if (text == last_clipboard_text_ || text.empty() ||
                    text.size() > nn::proto::kMaxClipboardBytes) {
                    continue;
                }
                last_clipboard_text_ = text;
                server_.SendControlMessage(nn::proto::ControlMsgType::ClipboardText, text.data(),
                                           static_cast<uint32_t>(text.size()));
            }
        });
    }

    void StopClipboardSync() {
        clipboard_stop_ = true;
        if (clipboard_thread_.joinable()) clipboard_thread_.join();
        clipboard_thread_ = {};
    }

    // Keeps the capture's cached last frame alive and fresh while no stream is running, so a
    // client connecting to a still desktop gets its first frame instantly instead of waiting for
    // the desktop to happen to change.
    void StartWarmup() {
        warmup_thread_ = std::thread([this]() {
            std::string err;
            nn::win::CapturedFrame frame{};
            bool reinit = false;
            while (!warmup_stop_.load()) {
                if (!streaming_.load()) {
                    std::lock_guard<std::mutex> lock(capture_mutex_);
                    if (!streaming_.load() &&
                        capture_.Initialize(display_mgr_.ActivePrimaryDeviceName(), /*prefer_hdr=*/false, err)) {
                        reinit = false;
                        capture_.AcquireFrame(1500, frame, reinit); // builds/refreshes the cache
                    }
                }
                for (int i = 0; i < 30 && !warmup_stop_.load(); ++i) Sleep(100);
            }
        });
    }

    void StopWarmup() {
        warmup_stop_ = true;
        if (warmup_thread_.joinable()) warmup_thread_.join();
    }

private:
    void StartStream(const nn::proto::StreamConfig& cfg) {
        // Cancel any pending idle display teardown so we reuse the warm virtual display instantaneously.
        vdd_restore_deadline_ms_ = 0;
        StopStream(/*immediate_restore=*/false);
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            active_cfg_ = cfg;
        }
        active_width_ = cfg.width;
        active_height_ = cfg.height;
        active_hdr_ = (cfg.flags & nn::proto::kConfigHdrEnabled) != 0;
        streaming_ = true;
        force_idr_ = true;
        PublishStatus();
        if ((cfg.flags & nn::proto::kConfigAudioEnabled) != 0) {
            audio_capture_.Start([this](const uint8_t* data, size_t len) {
                server_.SendUdpToClient(data, len);
            });
        }
        stream_thread_ = std::thread(&HostApp::StreamLoop, this);
    }

    void StopStream(bool immediate_restore = false) {
        streaming_ = false;
        active_hdr_ = false;
        audio_capture_.Stop();
        if (injector_) {
            nn::win::SyncThreadToInputDesktop();
            injector_->ReleaseAllKeys();
        }
        if (stream_thread_.joinable()) {
            stream_thread_.join();
        }
        if (immediate_restore) {
            vdd_restore_deadline_ms_ = 0;
            nn::win::SyncThreadToInputDesktop();
            display_mgr_.RestoreOriginalTopology();
        } else if (display_mgr_.HasPendingVirtualDisplay()) {
            // Keep Zako HDR warm for 5 minutes so rapid disconnect/reconnect skips display hotplug churn
            // (eliminating Windows 11 Explorer auto-hide taskbar AppBar bugs & cutting reconnect to <0.2s).
            vdd_restore_deadline_ms_ = GetTickCount64() + kVirtualDisplayIdleGraceMs;
            std::cout << "[Host] Keeping virtual display warm for 5 minutes before auto-restoring original topology.\n";
        }
        PublishStatus();
    }

    void UpdateConfig(const nn::proto::StreamConfig& cfg) {
        std::lock_guard<std::mutex> lock(cfg_mutex_);
        const bool resolution_or_fps_changed =
            (cfg.width != active_cfg_.width || cfg.height != active_cfg_.height || cfg.fps != active_cfg_.fps ||
             cfg.codec != active_cfg_.codec);
        active_cfg_ = cfg;
        if (resolution_or_fps_changed) {
            need_pipeline_reinit_ = true;
        } else {
            pending_bitrate_kbps_ = cfg.bitrate_kbps;
        }
    }

    void StreamLoop() {
        DWORD task_idx = 0;
        HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_idx);

        // Attach to the active input desktop (supports Default desktop, Winlogon Lock Screen, and UAC prompts).
        nn::win::SyncThreadToInputDesktop();

        nn::proto::StreamConfig cfg{};
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            cfg = active_cfg_;
        }

        const bool want_vdd = (cfg.flags & nn::proto::kConfigUseVirtualDisplay) != 0;
        const bool exclusive_vdd = (cfg.flags & nn::proto::kConfigExclusiveVirtualDisplay) != 0;
        const bool want_hdr = (cfg.flags & nn::proto::kConfigHdrEnabled) != 0 &&
                              cfg.codec == static_cast<uint8_t>(nn::proto::CodecType::Hevc10BitHdr);
        const bool local_cursor = (cfg.flags & nn::proto::kConfigLocalCursorEnabled) != 0;

        std::string err;
        if (want_vdd) {
            nn::win::DisplayModeRequest dreq{};
            dreq.width = cfg.width;
            dreq.height = cfg.height;
            dreq.fps = cfg.fps;
            dreq.exclusive_virtual_display = exclusive_vdd;
            dreq.enable_hdr = want_hdr;
            if (!display_mgr_.ApplyStreamDisplay(dreq, err)) {
                std::cerr << "[Stream] DisplayManager warning: " << err << "\n";
            }
        }

        nn::win::DxgiCapture& capture = capture_;
        std::unique_ptr<nn::win::IVideoEncoder> encoder;
        uint32_t active_display_hz = cfg.fps;

        auto init_pipeline = [&]() -> bool {
            nn::win::SyncThreadToInputDesktop();
            if (encoder) {
                encoder->Shutdown();
                encoder.reset();
            }
            bool capture_ok = false;
            {
                // Serializes with the idle warm-up thread, which also touches the capture.
                std::lock_guard<std::mutex> lock(capture_mutex_);
                capture_ok = capture_.Initialize(display_mgr_.ActivePrimaryDeviceName(), want_hdr, err);
            }
            if (!capture_ok) {
                std::cerr << "[Stream] DXGI init failed: " << err << "\n";
                return false;
            }
            const uint32_t queried_hz = display_mgr_.QueryActivePrimaryRefreshHz();
            active_display_hz = queried_hz > 0 ? queried_hz : cfg.fps;
            nn::win::EncoderConfig ecfg{};
            ecfg.width = capture.Width();
            ecfg.height = capture.Height();
            ecfg.fps = cfg.fps;
            ecfg.bitrate_kbps = cfg.bitrate_kbps;
            ecfg.input_format = capture.Format();
            ecfg.hdr_10bit = want_hdr;
            ecfg.intra_refresh_frames = cfg.intra_refresh_frames;
            ecfg.codec = static_cast<nn::proto::CodecType>(cfg.codec);
            encoder = nn::win::CreateVideoEncoderForDevice(capture.Device(), err);
            if (!encoder) {
                std::cerr << "[Stream] Encoder selection failed: " << err << "\n";
                NotifyClientOfEncoderFailure(err);
                return false;
            }
            if (!encoder->Initialize(capture.Device(), ecfg, err)) {
                std::cerr << "[Stream] " << encoder->BackendName() << " init failed: " << err << "\n";
                NotifyClientOfEncoderFailure(err);
                return false;
            }
            active_width_ = static_cast<uint16_t>(ecfg.width);
            active_height_ = static_cast<uint16_t>(ecfg.height);
            active_hdr_ = encoder->IsHdr10();
            PublishStatus();

            const char* codec_label = ecfg.codec == nn::proto::CodecType::Av1    ? "AV1"
                                      : ecfg.codec == nn::proto::CodecType::H264 ? "H.264"
                                      : encoder->IsHdr10()                                       ? "HEVC-10bit-HDR"
                                                                                                : "HEVC-8bit-SDR";
            std::cout << "[Stream] Pipeline active [" << encoder->BackendName() << "]: " << ecfg.width << "x"
                      << ecfg.height << "@" << ecfg.fps << "Hz (display=" << active_display_hz << "Hz"
                      << (active_display_hz > ecfg.fps + 1 ? ", pacer=ON" : ", pacer=OFF") << ") "
                      << (ecfg.bitrate_kbps / 1000) << "Mbps " << codec_label << "\n";

            nn::proto::DisplayColorInfo color_info{};
            color_info.sdr_white_nits = display_mgr_.QueryPrimarySdrWhiteNits();
            color_info.max_luminance_nits = 1000;
            color_info.hdr_active = encoder->IsHdr10() ? 1 : 0;
            server_.SendDisplayColorInfo(color_info);
            return true;
        };

        if (!init_pipeline()) {
            streaming_ = false;
            if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
            return;
        }

        // Detect outgoing interface MTU once per stream session (LAN 1500B -> 1360B unchanged;
        // VPN/WireGuard e.g. 1420B -> 1340B to avoid UDP IP fragmentation).
        const uint32_t route_mtu = server_.QueryClientRouteMtu();
        const uint16_t max_shard_payload = nn::net::ComputeVideoShardPayloadForMtu(route_mtu);
        std::cout << "[Stream] Route interface MTU=" << route_mtu << "B -> video shard payload="
                  << max_shard_payload << "B\n";

        // Dedicated async packetize + paced UDP sender thread so network pacing NEVER stalls DXGI/encoder!
        std::mutex send_mtx;
        std::condition_variable send_cv;
        std::deque<SendJob> send_queue;
        std::atomic<bool> sender_running{true};

        // Set before the sender thread starts, i.e. after the handshake: TCP media is a reliable
        // in-order stream, so RS parity shreds cost ~10% of the bandwidth for nothing and the
        // paced busy-wait only delays writes the socket would absorb anyway.
        const bool tcp_media = server_.tcp_media();

        std::thread sender_thread([&, max_shard_payload]() {
            DWORD send_task_idx = 0;
            HANDLE send_mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &send_task_idx);
            nn::net::VideoPacketizer packetizer;

            while (sender_running.load()) {
                SendJob job;
                {
                    std::unique_lock<std::mutex> lk(send_mtx);
                    send_cv.wait(lk, [&]() { return !send_queue.empty() || !sender_running.load(); });
                    if (!sender_running.load() && send_queue.empty()) break;
                    job = std::move(send_queue.front());
                    send_queue.pop_front();
                }

                uint16_t flags = nn::proto::kVideoFlagNone;
                if (job.encoded.is_idr) flags |= nn::proto::kVideoFlagIdr;
                if (job.encoded.is_hdr) flags |= nn::proto::kVideoFlagHdr10;

                // Tag the frame with the codec actually being encoded (HEVC keeps the HDR split;
                // H.264/AV1 are always 8-bit SDR) so the client picks the right decoder.
                const auto cfg_codec = static_cast<nn::proto::CodecType>(job.cfg.codec);
                const auto wire_codec = cfg_codec == nn::proto::CodecType::H264    ? nn::proto::CodecType::H264
                                        : cfg_codec == nn::proto::CodecType::Av1    ? nn::proto::CodecType::Av1
                                        : job.encoded.is_hdr                       ? nn::proto::CodecType::Hevc10BitHdr
                                                                                   : nn::proto::CodecType::Hevc8Bit;

                auto packetized = packetizer.Packetize(
                    job.frame_id,
                    job.encoded.annexb_data.data(),
                    job.encoded.annexb_data.size(),
                    job.encoded.capture_ts_us,
                    flags,
                    wire_codec,
                    tcp_media ? 0 : job.cfg.fec_percent,
                    job.cfg.bitrate_kbps,
                    job.cfg.fps,
                    job.host_encode_10us,
                    max_shard_payload);

                for (size_t i = 0; i < packetized.datagrams.size() && sender_running.load(); ++i) {
                    server_.SendUdpToClient(packetized.datagrams[i].bytes.data(),
                                            packetized.datagrams[i].bytes.size());
                    if (!tcp_media && packetized.pacing_interval_us > 0 && i + 1 < packetized.datagrams.size()) {
                        BusyWaitMicros(packetized.pacing_interval_us);
                    }
                }
            }
            if (send_mmcss) AvRevertMmThreadCharacteristics(send_mmcss);
        });

        uint32_t frame_id = 1;
        uint64_t last_log_us = NowMicros();
        uint64_t next_paced_frame_us = 0;
        // For the first ~1.2 s after start, keep encoding the (possibly still) desktop even
        // without updates: H.264 hardware decoders buffer the first frames and produce nothing
        // until several have arrived, so a single startup IDR on a still desktop would leave the
        // client staring at an empty window. Afterwards the change-driven loop takes over.
        const uint64_t stream_started_ms = GetTickCount64();
        auto in_startup_window = [&]() {
            return GetTickCount64() - stream_started_ms < 1200ULL;
        };
        // Set when the pacer skipped an updated frame; the still-desktop branch flushes it so the
        // final state of a click/interaction always reaches the client.
        bool skipped_update_pending = false;
        const uint32_t timeout_ms = std::clamp<uint32_t>(1000 / std::max<uint16_t>(cfg.fps, 30), 4, 16);

        while (streaming_ && !g_quit) {
            if (need_pipeline_reinit_.exchange(false)) {
                {
                    std::lock_guard<std::mutex> lock(cfg_mutex_);
                    cfg = active_cfg_;
                }
                next_paced_frame_us = 0;
                if (!init_pipeline()) {
                    Sleep(200);
                    continue;
                }
            }

            const uint32_t new_bps = pending_bitrate_kbps_.exchange(0);
            if (new_bps > 0 && encoder) {
                encoder->UpdateBitrate(new_bps);
            }

            nn::win::CapturedFrame frame{};
            bool need_reinit = false;
            bool acquired = false;
            {
                std::lock_guard<std::mutex> lock(capture_mutex_);
                acquired = capture_.AcquireFrame(timeout_ms, frame, need_reinit);
            }
            if (!acquired) {
                if (need_reinit) {
                    std::cout << "[Stream] DXGI access lost (desktop switch / UAC / mode change), reinitializing...\n";
                    Sleep(100);
                    next_paced_frame_us = 0;
                    init_pipeline();
                }
                continue;
            }

            const uint64_t now_us = NowMicros();
            if (now_us >= last_log_us + 5000000ULL) {
                last_log_us = now_us;
                std::cout << "[HostStats] acq_upd=" << stat_acq_updated_.exchange(0)
                          << " enc_ok=" << stat_enc_ok_.exchange(0)
                          << " enc_fail=" << stat_enc_fail_.exchange(0)
                          << " mouse_abs=" << stat_mouse_abs_.exchange(0)
                          << " mouse_btn=" << stat_mouse_btn_.exchange(0)
                          << " keys=" << stat_keys_.exchange(0) << "\n";
            }

            // Send hardware cursor shape/visibility change over reliable TCP for 0ms local macOS cursor.
            if (local_cursor && frame.cursor.changed) {
                nn::proto::CursorShapeHeader chdr{};
                chdr.visible = frame.cursor.visible ? 1 : 0;
                chdr.has_bitmap = frame.cursor.has_bitmap ? 1 : 0;
                chdr.width = frame.cursor.width;
                chdr.height = frame.cursor.height;
                chdr.hotspot_x = frame.cursor.hotspot_x;
                chdr.hotspot_y = frame.cursor.hotspot_y;
                server_.SendCursorShape(chdr, frame.cursor.bgra_pixels);
            }

            if (!frame.texture) {
                continue;
            }
            const bool startup_feed = !frame.frame_updated && in_startup_window();
            if (!frame.frame_updated && !force_idr_ && !startup_feed) {
                // Desktop went still. If frames were skipped by the pacer while things were
                // moving, the texture now holds the FINAL state that the user's last click
                // produced — encode it, or that result never reaches the client and the click
                // looks like it did nothing.
                if (skipped_update_pending) {
                    skipped_update_pending = false;
                } else {
                    continue;
                }
            } else {
                ++stat_acq_updated_;
            }

            const bool want_idr = force_idr_.exchange(false);
            // Software frame pacer: active ONLY when the display's actual refresh rate exceeds the
            // requested target_fps (e.g. user chose 30Hz/90Hz while virtual display runs at 60Hz/120Hz).
            // Never delays local cursor updates or IDR keyframes, and adds 0ms latency on idle wakeups.
            if (!want_idr && !startup_feed && cfg.fps > 0 &&
                active_display_hz > static_cast<uint32_t>(cfg.fps) + 1u) {
                const uint64_t interval_us = 1000000ULL / static_cast<uint64_t>(cfg.fps);
                constexpr uint64_t kJitterToleranceUs = 800ULL;
                if (next_paced_frame_us > 0 && now_us + kJitterToleranceUs < next_paced_frame_us) {
                    if (frame.frame_updated) {
                        skipped_update_pending = true; // final state must be flushed once still
                    }
                    continue;
                }
                if (next_paced_frame_us == 0 || now_us > next_paced_frame_us + interval_us * 2ULL) {
                    next_paced_frame_us = now_us + interval_us;
                } else {
                    next_paced_frame_us += interval_us;
                }
            }

            const uint64_t enc_start_us = NowMicros();
            nn::win::EncodedFrame encoded{};
            if (!encoder || !encoder->EncodeTexture(frame.texture.Get(), frame.capture_ts_us, want_idr, encoded)) {
                ++stat_enc_fail_;
                continue;
            }
            ++stat_enc_ok_;
            const uint64_t enc_end_us = NowMicros();
            const uint64_t pipeline_us = (enc_end_us >= frame.capture_ts_us)
                                             ? (enc_end_us - frame.capture_ts_us)
                                             : (enc_end_us - enc_start_us);
            const uint16_t encode_10us = static_cast<uint16_t>(std::min<uint64_t>(65535ULL, pipeline_us / 10ULL));

            {
                std::lock_guard<std::mutex> lk(send_mtx);
                // Keep queue depth <= 2 so sender never builds latency backlog.
                if (send_queue.size() >= 2 && !send_queue.front().encoded.is_idr) {
                    send_queue.pop_front();
                }
                send_queue.push_back(SendJob{frame_id++, std::move(encoded), cfg, encode_10us});
            }
            send_cv.notify_one();
        }

        sender_running = false;
        send_cv.notify_all();
        if (sender_thread.joinable()) {
            sender_thread.join();
        }

        if (encoder) {
            encoder->Shutdown();
            encoder.reset();
        }
        {
            std::lock_guard<std::mutex> lock(capture_mutex_);
            capture.Shutdown(); // keeps the cached frame; duplication/device are re-created later
        }
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    }

    nn::win::DisplayManager display_mgr_;
    nn::win::AudioCapture audio_capture_;
    std::unique_ptr<nn::win::IInputInjector> injector_;
    nn::win::NetServer server_;
    nn::win::StatusSharedMemWriter status_writer_;
    // Clipboard text sync: poll the local clipboard, push changes to the client; client changes
    // land via on_clipboard_text. The anti-loop guard compares content, not sequence numbers.
    std::mutex clipboard_mutex_;
    std::string last_clipboard_text_;
    std::thread clipboard_thread_;
    std::atomic<bool> clipboard_stop_{false};

    // Idle-time capture warm-up: refreshes the cached last frame while no stream is running so a
    // client connecting to a still desktop gets its first frame instantly.
    std::mutex capture_mutex_;
    std::thread warmup_thread_;
    std::atomic<bool> warmup_stop_{false};

    std::string local_ip_;
    bool has_vdd_ = false;
    bool has_vigem_ = false;

    std::mutex cfg_mutex_;
    nn::proto::StreamConfig active_cfg_{};
    std::atomic<uint16_t> active_width_{0};
    std::atomic<uint16_t> active_height_{0};
    std::atomic<bool> active_hdr_{false};
    std::atomic<bool> streaming_{false};
    std::atomic<uint64_t> vdd_restore_deadline_ms_{0};
    std::atomic<bool> force_idr_{false};
    std::atomic<bool> need_pipeline_reinit_{false};
    std::atomic<uint32_t> pending_bitrate_kbps_{0};
    std::atomic<uint32_t> stat_acq_updated_{0};
    std::atomic<uint32_t> stat_enc_ok_{0};
    std::atomic<uint32_t> stat_enc_fail_{0};
    std::atomic<uint32_t> stat_mouse_abs_{0};
    std::atomic<uint32_t> stat_mouse_rel_{0};
    std::atomic<uint32_t> stat_mouse_btn_{0};
    std::atomic<uint32_t> stat_keys_{0};
    std::thread stream_thread_;
};

void AttachParentConsoleIfAvailable() {
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* f_out = nullptr;
        FILE* f_err = nullptr;
        freopen_s(&f_out, "CONOUT$", "w", stdout);
        freopen_s(&f_err, "CONOUT$", "w", stderr);
        std::cout << std::unitbuf;
        std::cerr << std::unitbuf;
    }
}

int RunWorkerMode(bool redirect_to_log, uint16_t control_port = nn::proto::kDefaultControlPort,
                  uint16_t media_port = nn::proto::kDefaultMediaPort) {
    HostApp app;
    app.control_port_ = control_port;
    app.media_port_ = media_port;
    if (redirect_to_log) {
        nn::win::RedirectStandardStreamsToLog(nn::win::GetLogFilePath(L"host.log"), true);
    }
    std::cout << std::unitbuf;
    std::cerr << std::unitbuf;

    // Required by IDXGIOutput5::DuplicateOutput1 and accurate SendInput coordinates on scaled displays.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    std::signal(SIGINT, SignalHandler);
    std::signal(SIGTERM, SignalHandler);

    HANDLE stop_evt = OpenEventW(SYNCHRONIZE, FALSE, nn::win::kWorkerStopEventName);
    HANDLE restore_evt = OpenEventW(SYNCHRONIZE, FALSE, nn::win::kWorkerRestoreDisplayEventName);

    if (!app.Start()) {
        if (restore_evt) CloseHandle(restore_evt);
        if (stop_evt) CloseHandle(stop_evt);
        return 1;
    }
    app.StartClipboardSync();

    uint64_t last_status_ms = GetTickCount64();
    while (!g_quit) {
        HANDLE waits[2]{};
        DWORD wait_count = 0;
        DWORD stop_idx = 0xFFFFFFFFu;
        DWORD restore_idx = 0xFFFFFFFFu;
        if (stop_evt) {
            stop_idx = wait_count;
            waits[wait_count++] = stop_evt;
        }
        if (restore_evt) {
            restore_idx = wait_count;
            waits[wait_count++] = restore_evt;
        }

        if (wait_count > 0) {
            DWORD w = WaitForMultipleObjects(wait_count, waits, FALSE, 250);
            if (stop_idx != 0xFFFFFFFFu && w == WAIT_OBJECT_0 + stop_idx) {
                std::cout << "[nnstream-host] Stop event received from service, shutting down cleanly...\n";
                break;
            }
            if (restore_idx != 0xFFFFFFFFu && w == WAIT_OBJECT_0 + restore_idx) {
                app.RestoreDisplayNowIfIdle();
            }
        } else {
            Sleep(250);
        }

        app.TickIdleDisplayRestore();

        const uint64_t now_ms = GetTickCount64();
        if (now_ms >= last_status_ms + 1000ULL) {
            last_status_ms = now_ms;
            app.RefreshLocalIpIfNeeded();
            app.PublishStatus();
        }
    }

    app.StopWarmup();
    app.StopClipboardSync();
    app.Stop();
    if (restore_evt) CloseHandle(restore_evt);
    if (stop_evt) CloseHandle(stop_evt);
    return 0;
}

bool ElevateSelfAndWait(const wchar_t* params) {
    const std::wstring exe = nn::win::GetExecutablePath();
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = exe.c_str();
    sei.lpParameters = params;
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei)) {
        return false;
    }
    if (sei.hProcess) {
        WaitForSingleObject(sei.hProcess, 10000);
        CloseHandle(sei.hProcess);
    }
    return true;
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> args;
    if (argv) {
        for (int i = 1; i < argc; ++i) {
            args.emplace_back(argv[i]);
        }
        LocalFree(argv);
    }

    if (!args.empty()) {
        const std::wstring& mode = args[0];
        if (mode == L"--service") {
            return nn::win::RunServiceMode();
        }
        if (mode == L"--worker") {
            return RunWorkerMode(/*redirect_to_log=*/true);
        }
        if (mode == L"--tray") {
            SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            return nn::win::RunTrayMode();
        }
        if (mode == L"--console" || mode == L"--port") {
            // "--port N" is a shorthand for a console host on non-default ports, useful when a
            // service instance already owns 48990/48991.
            uint16_t control_port = nn::proto::kDefaultControlPort;
            uint16_t media_port = nn::proto::kDefaultMediaPort;
            for (size_t i = 0; i < args.size(); ++i) {
                if (args[i] == L"--port" && i + 1 < args.size()) {
                    const int parsed = _wtoi(args[i + 1].c_str());
                    if (parsed > 0 && parsed < 65536) control_port = static_cast<uint16_t>(parsed);
                    if (parsed > 0 && parsed < 65530) media_port = static_cast<uint16_t>(parsed + 1);
                }
            }
            AttachParentConsoleIfAvailable();
            return RunWorkerMode(/*redirect_to_log=*/false, control_port, media_port);
        }
        if (mode == L"--install-service" || mode == L"--install-service-manual") {
            AttachParentConsoleIfAvailable();
            const bool auto_start = (mode == L"--install-service");
            std::string err;
            if (!nn::win::InstallWindowsService(auto_start, err)) {
                std::cerr << "[Service] Install failed: " << err << "\n";
                return 1;
            }
            if (!nn::win::StartWindowsService(err)) {
                std::cerr << "[Service] Installed, but Start failed: " << err << "\n";
                return 1;
            }
            std::cout << "[Service] nnStreamService installed and started (autostart="
                      << (auto_start ? "ON" : "OFF") << ").\n";
            return 0;
        }
        if (mode == L"--uninstall-service") {
            AttachParentConsoleIfAvailable();
            std::string err;
            if (!nn::win::UninstallWindowsService(err)) {
                std::cerr << "[Service] Uninstall failed: " << err << "\n";
                return 1;
            }
            std::cout << "[Service] nnStreamService uninstalled.\n";
            return 0;
        }
        if (mode == L"--start-service") {
            AttachParentConsoleIfAvailable();
            std::string err;
            if (!nn::win::StartWindowsService(err)) {
                std::cerr << "[Service] Start failed: " << err << "\n";
                return 1;
            }
            return 0;
        }
        if (mode == L"--stop-service") {
            AttachParentConsoleIfAvailable();
            std::string err;
            if (!nn::win::StopWindowsService(err)) {
                std::cerr << "[Service] Stop failed: " << err << "\n";
                return 1;
            }
            return 0;
        }
        if (mode == L"--set-autostart" && args.size() >= 2) {
            AttachParentConsoleIfAvailable();
            const bool enable = (args[1] == L"1" || args[1] == L"true" || args[1] == L"on");
            std::string err;
            if (!nn::win::SetWindowsServiceAutoStart(enable, err)) {
                std::cerr << "[Service] SetAutoStart failed: " << err << "\n";
                return 1;
            }
            return 0;
        }
    }

    // Default interactive launch (double-clicked nnstream-host.exe):
    // Ensure Windows Service is installed & running, then show the minimal system tray icon.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (!nn::win::IsWindowsServiceInstalled()) {
        ElevateSelfAndWait(L"--install-service");
    } else if (!nn::win::IsWindowsServiceRunning()) {
        std::string err;
        if (!nn::win::StartWindowsService(err)) {
            ElevateSelfAndWait(L"--start-service");
        }
    }
    return nn::win::RunTrayMode();
}
