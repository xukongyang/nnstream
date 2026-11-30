#include "dxgi_capture.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <iostream>

#include <d3d11_4.h>
#include <dxgi1_5.h>

namespace nn::win {

namespace {

uint64_t NowMicros() {
    using namespace std::chrono;
    return static_cast<uint64_t>(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}

std::string WideToUtf8(const wchar_t* wstr) {
    if (!wstr || !*wstr) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), len, nullptr, nullptr);
    return out;
}

} // namespace

DxgiCapture::~DxgiCapture() {
    Shutdown();
    gpu_copy_tex_.Reset(); // the cached last frame survives Shutdown() across stream restarts
}

GpuAdapterInfo DxgiCapture::QueryPrimaryGpuAdapter() {
    GpuAdapterInfo best{};
    int best_score = -1;

    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        return best;
    }

    for (UINT a = 0;; ++a) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(a, &adapter) == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        DXGI_ADAPTER_DESC1 adesc{};
        if (FAILED(adapter->GetDesc1(&adesc))) {
            continue;
        }
        if (adesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
            continue;
        }

        bool has_active_out = false;
        for (UINT o = 0;; ++o) {
            Microsoft::WRL::ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(o, &output) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            DXGI_OUTPUT_DESC odesc{};
            if (SUCCEEDED(output->GetDesc(&odesc)) && odesc.AttachedToDesktop) {
                has_active_out = true;
                break;
            }
        }

        GpuAdapterInfo info{};
        info.name = WideToUtf8(adesc.Description);
        info.vendor_id = adesc.VendorId;
        info.device_id = adesc.DeviceId;
        info.dedicated_vram_mb = static_cast<uint64_t>(adesc.DedicatedVideoMemory) / (1024ULL * 1024ULL);
        info.has_active_output = has_active_out;

        char hex_buf[64]{};
        std::snprintf(hex_buf, sizeof(hex_buf), "vid=0x%04X did=0x%04X", info.vendor_id, info.device_id);
        std::cout << "[DXGI] Hardware GPU[" << a << "]: '" << info.name << "' (" << hex_buf
                  << ", vram=" << info.dedicated_vram_mb << "MB, active_out=" << (has_active_out ? 1 : 0) << ")\n";

        // Scoring: prefer supported hardware GPU vendors (AMD 0x1002, Intel 0x8086, NVIDIA 0x10DE)
        // over virtual/basic adapters (e.g. QEMU Basic Display 0x1234), then active outputs and larger VRAM.
        int score = 0;
        if (info.vendor_id == 0x1002u || info.vendor_id == 0x8086u || info.vendor_id == 0x10DEu) score += 100;
        if (info.has_active_output) score += 50;
        if (info.dedicated_vram_mb >= 2048) score += 20;

        if (score > best_score || (score == best_score && info.dedicated_vram_mb > best.dedicated_vram_mb)) {
            best_score = score;
            best = std::move(info);
        }
    }

    return best;
}

void DxgiCapture::Shutdown() {
    // gpu_copy_tex_ is deliberately kept: it holds the last desktop image so a fresh stream can
    // emit its first frame instantly even on a still desktop. It is dropped when the D3D11
    // device changes (checked in AcquireFrame) and released by the destructor.
    duplication_.Reset();
    context_.Reset();
    device_.Reset();
    last_cursor_visible_ = true;
    cursor_state_synced_ = false;
    last_cursor_poll_us_ = 0;
}

bool DxgiCapture::Initialize(const std::wstring& target_gdi_device, bool prefer_hdr, std::string& out_error) {
    Shutdown();
    return InitDuplication(target_gdi_device, prefer_hdr, out_error);
}

bool DxgiCapture::InitDuplication(const std::wstring& target_gdi_device, bool prefer_hdr, std::string& out_error) {
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        out_error = "CreateDXGIFactory1 failed";
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter1> chosen_adapter;
    Microsoft::WRL::ComPtr<IDXGIOutput> chosen_output;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> fallback_adapter;
    Microsoft::WRL::ComPtr<IDXGIOutput> fallback_output;
    std::string fallback_adapter_name;
    std::wstring fallback_device_name;
    bool fallback_is_primary = false;

    for (UINT a = 0;; ++a) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(a, &adapter) == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        DXGI_ADAPTER_DESC1 adesc{};
        adapter->GetDesc1(&adesc);
        if (adesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
            continue;
        }
        for (UINT o = 0;; ++o) {
            Microsoft::WRL::ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(o, &output) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            DXGI_OUTPUT_DESC odesc{};
            output->GetDesc(&odesc);
            if (!odesc.AttachedToDesktop) {
                continue;
            }
            const bool is_primary = (odesc.DesktopCoordinates.left == 0 && odesc.DesktopCoordinates.top == 0);
            if (!fallback_output || (is_primary && !fallback_is_primary)) {
                fallback_adapter = adapter;
                fallback_output = output;
                fallback_adapter_name = WideToUtf8(adesc.Description);
                fallback_device_name = odesc.DeviceName;
                fallback_is_primary = is_primary;
            }
            if (target_gdi_device.empty() || target_gdi_device == odesc.DeviceName) {
                chosen_adapter = adapter;
                chosen_output = output;
                adapter_name_ = WideToUtf8(adesc.Description);
                break;
            }
        }
        if (chosen_output) break;
    }

    if ((!chosen_adapter || !chosen_output) && fallback_adapter && fallback_output) {
        std::cout << "[DXGI] Requested display '" << WideToUtf8(target_gdi_device.c_str())
                  << "' is not active; falling back to '" << WideToUtf8(fallback_device_name.c_str()) << "'\n";
        chosen_adapter = fallback_adapter;
        chosen_output = fallback_output;
        adapter_name_ = fallback_adapter_name;
    }

    if (!chosen_adapter || !chosen_output) {
        out_error = "No active desktop DXGI output found";
        return false;
    }

    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    HRESULT hr = D3D11CreateDevice(chosen_adapter.Get(),
                                   D3D_DRIVER_TYPE_UNKNOWN,
                                   nullptr,
                                   flags,
                                   levels,
                                   ARRAYSIZE(levels),
                                   D3D11_SDK_VERSION,
                                   &device_,
                                   nullptr,
                                   &context_);
    if (FAILED(hr)) {
        out_error = "D3D11CreateDevice failed";
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D11Multithread> mt;
    if (SUCCEEDED(device_.As(&mt))) {
        mt->SetMultithreadProtected(TRUE);
    }

    // Prefer DuplicateOutput1 to capture 16-bit floating-point HDR surfaces when HDR is enabled;
    // automatically fall back to standard DuplicateOutput if DuplicateOutput1 is unsupported.
    hr = E_FAIL;
    Microsoft::WRL::ComPtr<IDXGIOutput5> output5;
    if (prefer_hdr && SUCCEEDED(chosen_output.As(&output5))) {
        const DXGI_FORMAT hdr_formats[] = {
            DXGI_FORMAT_R16G16B16A16_FLOAT,
            DXGI_FORMAT_R10G10B10A2_UNORM,
            DXGI_FORMAT_B8G8R8A8_UNORM,
        };
        hr = output5->DuplicateOutput1(device_.Get(), 0, ARRAYSIZE(hdr_formats), hdr_formats, &duplication_);
        if (FAILED(hr)) {
            char hex_buf[32]{};
            std::snprintf(hex_buf, sizeof(hex_buf), "0x%08lX", static_cast<unsigned long>(hr));
            std::cerr << "[DXGI] DuplicateOutput1 failed (" << hex_buf << "), falling back to DuplicateOutput...\n";
        }
    }

    if (FAILED(hr)) {
        Microsoft::WRL::ComPtr<IDXGIOutput1> output1;
        if (FAILED(chosen_output.As(&output1))) {
            out_error = "QueryInterface IDXGIOutput1 failed";
            return false;
        }
        hr = output1->DuplicateOutput(device_.Get(), &duplication_);
    }

    if (FAILED(hr)) {
        char hex_buf[32]{};
        std::snprintf(hex_buf, sizeof(hex_buf), "0x%08lX", static_cast<unsigned long>(hr));
        out_error = std::string("DuplicateOutput failed (hr=") + hex_buf + ", adapter=" + adapter_name_ + ")";
        return false;
    }

    DXGI_ADAPTER_DESC1 chosen_desc{};
    chosen_adapter->GetDesc1(&chosen_desc);
    char chosen_hex[64]{};
    std::snprintf(chosen_hex, sizeof(chosen_hex), "vid=0x%04X did=0x%04X", chosen_desc.VendorId, chosen_desc.DeviceId);

    DXGI_OUTDUPL_DESC ddesc{};
    duplication_->GetDesc(&ddesc);
    width_ = ddesc.ModeDesc.Width;
    height_ = ddesc.ModeDesc.Height;
    format_ = ddesc.ModeDesc.Format;
    std::cout << "[DXGI] Attached output on adapter='" << adapter_name_ << "' (" << chosen_hex
              << ", vram=" << (static_cast<uint64_t>(chosen_desc.DedicatedVideoMemory) / (1024ULL * 1024ULL))
              << "MB) " << width_ << "x" << height_ << " fmt=" << static_cast<int>(format_) << "\n";
    return true;
}

namespace {

void ApplyWhiteOutlineToXorPixels(std::vector<uint8_t>& bgra,
                                  const std::vector<uint8_t>& xor_mask,
                                  uint32_t w,
                                  uint32_t h) {
    if (w == 0 || h == 0 || xor_mask.size() != static_cast<size_t>(w) * h) return;
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t* px = &bgra[(static_cast<size_t>(y) * w + x) * 4];
            if (px[3] != 0) continue; // Already opaque (color or XOR core)
            bool touches_xor = false;
            const uint32_t y0 = (y > 0) ? (y - 1) : 0;
            const uint32_t y1 = (y + 1 < h) ? (y + 1) : (h - 1);
            const uint32_t x0 = (x > 0) ? (x - 1) : 0;
            const uint32_t x1 = (x + 1 < w) ? (x + 1) : (w - 1);
            for (uint32_t ny = y0; ny <= y1 && !touches_xor; ++ny) {
                for (uint32_t nx = x0; nx <= x1; ++nx) {
                    if (xor_mask[static_cast<size_t>(ny) * w + nx] != 0) {
                        touches_xor = true;
                        break;
                    }
                }
            }
            if (touches_xor) {
                px[0] = 255;
                px[1] = 255;
                px[2] = 255;
                px[3] = 255;
            }
        }
    }
}

} // namespace

void DxgiCapture::ExtractCursor(const DXGI_OUTDUPL_FRAME_INFO& info, CursorUpdate& out_cursor) {
    // 1. Sync initial cursor visibility (and catch stationary ShowCursor(FALSE/TRUE) toggles
    //    when reconnecting into an already-running 3D game like GTA5 where DXGI LastMouseUpdateTime == 0).
    const uint64_t now_us = NowMicros();
    if (!cursor_state_synced_ ||
        (info.LastMouseUpdateTime.QuadPart == 0 && now_us >= last_cursor_poll_us_ + 50000ULL)) {
        last_cursor_poll_us_ = now_us;
        CURSORINFO ci{};
        ci.cbSize = sizeof(ci);
        if (GetCursorInfo(&ci)) {
            const bool os_visible = (ci.flags & CURSOR_SHOWING) != 0;
            if (!cursor_state_synced_ || os_visible != last_cursor_visible_) {
                cursor_state_synced_ = true;
                last_cursor_visible_ = os_visible;
                out_cursor.changed = true;
                out_cursor.visible = os_visible;
                std::cout << "[Cursor] Win32 GetCursorInfo sync: visible=" << (os_visible ? 1 : 0)
                          << " flags=0x" << std::hex << ci.flags << std::dec << "\n";
            }
        } else {
            cursor_state_synced_ = true;
        }
    }

    if (info.LastMouseUpdateTime.QuadPart == 0 && info.PointerShapeBufferSize == 0) {
        return;
    }

    // Per DXGI Desktop Duplication spec, PointerPosition.Visible is ONLY valid when LastMouseUpdateTime != 0.
    // On shape-only update frames (LastMouseUpdateTime == 0), retain last_cursor_visible_ so we never
    // falsely tell macOS the cursor became invisible!
    if (info.LastMouseUpdateTime.QuadPart != 0) {
        bool visible = info.PointerPosition.Visible != FALSE;
        cursor_state_synced_ = true;
        if (!visible && last_cursor_visible_) {
            // DXGI reports PointerPosition.Visible=FALSE whenever DWM temporarily falls back to
            // software-composited cursor rendering (common on NVIDIA during window drags), even
            // though the OS cursor is still visible. Cross-check with Win32 GetCursorInfo() so we
            // never falsely trigger FPS relative mouse lock on the client.
            CURSORINFO ci{};
            ci.cbSize = sizeof(ci);
            if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) != 0) {
                visible = true;
            }
        }
        if (visible != last_cursor_visible_) {
            last_cursor_visible_ = visible;
            out_cursor.changed = true;
            out_cursor.visible = visible;
            std::cout << "[Cursor] DXGI visibility changed: visible=" << (visible ? 1 : 0) << "\n";
        }
    }

    if (info.PointerShapeBufferSize == 0) {
        return;
    }

    cursor_raw_buf_.resize(info.PointerShapeBufferSize);
    UINT req_size = 0;
    DXGI_OUTDUPL_POINTER_SHAPE_INFO shape_info{};
    if (FAILED(duplication_->GetFramePointerShape(
            static_cast<UINT>(cursor_raw_buf_.size()), cursor_raw_buf_.data(), &req_size, &shape_info))) {
        return;
    }

    out_cursor.changed = true;
    out_cursor.visible = last_cursor_visible_;
    out_cursor.hotspot_x = static_cast<int16_t>(shape_info.HotSpot.x);
    out_cursor.hotspot_y = static_cast<int16_t>(shape_info.HotSpot.y);

    if (shape_info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) {
        out_cursor.width = static_cast<uint16_t>(shape_info.Width);
        out_cursor.height = static_cast<uint16_t>(shape_info.Height);
        out_cursor.has_bitmap = true;
        out_cursor.bgra_pixels.resize(static_cast<size_t>(out_cursor.width) * out_cursor.height * 4);
        for (uint32_t y = 0; y < out_cursor.height; ++y) {
            std::memcpy(out_cursor.bgra_pixels.data() + y * out_cursor.width * 4,
                        cursor_raw_buf_.data() + y * shape_info.Pitch,
                        out_cursor.width * 4);
        }
    } else if (shape_info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
        // Monochrome pointer stores AND mask in top half and XOR mask in bottom half.
        const uint32_t w = shape_info.Width;
        const uint32_t h = shape_info.Height / 2;
        out_cursor.width = static_cast<uint16_t>(w);
        out_cursor.height = static_cast<uint16_t>(h);
        out_cursor.has_bitmap = true;
        out_cursor.bgra_pixels.assign(static_cast<size_t>(w) * h * 4, 0);
        std::vector<uint8_t> xor_mask(static_cast<size_t>(w) * h, 0);
        bool has_xor = false;
        for (uint32_t y = 0; y < h; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                const uint8_t mask_bit = static_cast<uint8_t>(0x80u >> (x & 7u));
                const uint8_t and_byte = cursor_raw_buf_[y * shape_info.Pitch + (x >> 3)];
                const uint8_t xor_byte = cursor_raw_buf_[(y + h) * shape_info.Pitch + (x >> 3)];
                const bool and_set = (and_byte & mask_bit) != 0;
                const bool xor_set = (xor_byte & mask_bit) != 0;
                uint8_t* px = &out_cursor.bgra_pixels[(static_cast<size_t>(y) * w + x) * 4];
                if (!and_set && !xor_set) {
                    px[0] = px[1] = px[2] = 0;
                    px[3] = 255; // Opaque black
                } else if (!and_set && xor_set) {
                    px[0] = px[1] = px[2] = 255;
                    px[3] = 255; // Opaque white
                } else if (and_set && xor_set) {
                    // Inverted XOR cursor (e.g. I-beam): crisp dark core + 1px white outline below
                    px[0] = px[1] = px[2] = 20;
                    px[3] = 255;
                    xor_mask[static_cast<size_t>(y) * w + x] = 1;
                    has_xor = true;
                } else {
                    px[3] = 0; // Transparent
                }
            }
        }
        if (has_xor) {
            ApplyWhiteOutlineToXorPixels(out_cursor.bgra_pixels, xor_mask, w, h);
        }
    } else if (shape_info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
        // MASKED_COLOR pixel format:
        //   mask (byte 3) == 0x00 -> opaque RGB color pixel
        //   mask (byte 3) != 0x00 && RGB == 0 -> transparent background
        //   mask (byte 3) != 0x00 && RGB != 0 -> XOR inverted visible pixel (Windows 11 I-beam / text cursor!)
        const uint32_t w = shape_info.Width;
        const uint32_t h = shape_info.Height;
        out_cursor.width = static_cast<uint16_t>(w);
        out_cursor.height = static_cast<uint16_t>(h);
        out_cursor.has_bitmap = true;
        out_cursor.bgra_pixels.assign(static_cast<size_t>(w) * h * 4, 0);
        std::vector<uint8_t> xor_mask(static_cast<size_t>(w) * h, 0);
        bool has_xor = false;
        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t* row = cursor_raw_buf_.data() + y * shape_info.Pitch;
            uint8_t* dst = out_cursor.bgra_pixels.data() + static_cast<size_t>(y) * w * 4;
            for (uint32_t x = 0; x < w; ++x) {
                const uint8_t b = row[x * 4 + 0];
                const uint8_t g = row[x * 4 + 1];
                const uint8_t r = row[x * 4 + 2];
                const uint8_t mask = row[x * 4 + 3];
                if (mask == 0) {
                    dst[x * 4 + 0] = b;
                    dst[x * 4 + 1] = g;
                    dst[x * 4 + 2] = r;
                    dst[x * 4 + 3] = 255;
                } else if ((b | g | r) != 0) {
                    // Visible XOR pixel (e.g. Chrome/Notepad I-beam): dark core + white halo for light & dark themes.
                    dst[x * 4 + 0] = 20;
                    dst[x * 4 + 1] = 20;
                    dst[x * 4 + 2] = 20;
                    dst[x * 4 + 3] = 255;
                    xor_mask[static_cast<size_t>(y) * w + x] = 1;
                    has_xor = true;
                } else {
                    dst[x * 4 + 0] = 0;
                    dst[x * 4 + 1] = 0;
                    dst[x * 4 + 2] = 0;
                    dst[x * 4 + 3] = 0;
                }
            }
        }
        if (has_xor) {
            ApplyWhiteOutlineToXorPixels(out_cursor.bgra_pixels, xor_mask, w, h);
        }
    }
}

bool DxgiCapture::AcquireFrame(uint32_t timeout_ms, CapturedFrame& out_frame, bool& out_need_reinit) {
    out_frame = {};
    out_need_reinit = false;
    if (!duplication_) {
        out_need_reinit = true;
        return false;
    }
    // The cached frame is tied to the D3D11 device it was copied on; a capture re-init creates
    // a new device, so a stale cross-device texture must go before anything can reuse it.
    if (gpu_copy_tex_) {
        Microsoft::WRL::ComPtr<ID3D11Device> tex_device;
        gpu_copy_tex_->GetDevice(&tex_device);
        if (tex_device.Get() != device_.Get()) {
            gpu_copy_tex_ = nullptr;
        }
    }

    DXGI_OUTDUPL_FRAME_INFO info{};
    Microsoft::WRL::ComPtr<IDXGIResource> resource;
    HRESULT hr = duplication_->AcquireNextFrame(timeout_ms, &info, &resource);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        if (!cursor_state_synced_) {
            ExtractCursor(info, out_frame.cursor);
        }
        // A still desktop returns no frame at all. Hand back the cached last image (identical
        // pixels, frame_updated=false) so a pending force-IDR — a fresh stream's first frame, or
        // a recovery request — can be encoded immediately instead of waiting for a change.
        if (gpu_copy_tex_) {
            out_frame.texture = gpu_copy_tex_;
            out_frame.width = width_;
            out_frame.height = height_;
            out_frame.is_hdr = (format_ == DXGI_FORMAT_R16G16B16A16_FLOAT || format_ == DXGI_FORMAT_R10G10B10A2_UNORM);
            out_frame.frame_updated = false;
            out_frame.capture_ts_us = NowMicros();
        }
        return true;
    }
    if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_INVALID_CALL) {
        out_need_reinit = true;
        return false;
    }
    if (FAILED(hr)) {
        return false;
    }

    out_frame.capture_ts_us = NowMicros();
    ExtractCursor(info, out_frame.cursor);

    Microsoft::WRL::ComPtr<ID3D11Texture2D> desktop_tex;
    if (SUCCEEDED(resource.As(&desktop_tex))) {
        D3D11_TEXTURE2D_DESC desc{};
        desktop_tex->GetDesc(&desc);
        width_ = desc.Width;
        height_ = desc.Height;
        format_ = desc.Format;

        // A display-mode change invalidates the cached copy: recreate it at the new size.
        if (gpu_copy_tex_) {
            D3D11_TEXTURE2D_DESC cached{};
            gpu_copy_tex_->GetDesc(&cached);
            if (cached.Width != desc.Width || cached.Height != desc.Height ||
                cached.Format != desc.Format) {
                gpu_copy_tex_ = nullptr;
            }
        }
        if (!gpu_copy_tex_) {
            D3D11_TEXTURE2D_DESC copy_desc = desc;
            copy_desc.Usage = D3D11_USAGE_DEFAULT;
            copy_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            copy_desc.CPUAccessFlags = 0;
            copy_desc.MiscFlags = 0;
            device_->CreateTexture2D(&copy_desc, nullptr, &gpu_copy_tex_);
        }
        if (gpu_copy_tex_) {
            // Pure GPU-to-GPU VRAM copy so we can immediately ReleaseFrame() and never stall DWM.
            context_->CopyResource(gpu_copy_tex_.Get(), desktop_tex.Get());
            out_frame.texture = gpu_copy_tex_;
            out_frame.width = width_;
            out_frame.height = height_;
            out_frame.is_hdr = (format_ == DXGI_FORMAT_R16G16B16A16_FLOAT || format_ == DXGI_FORMAT_R10G10B10A2_UNORM);
            out_frame.frame_updated = (info.LastPresentTime.QuadPart != 0);
        }
    }

    duplication_->ReleaseFrame();
    return true;
}

} // namespace nn::win
