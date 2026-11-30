#include "video_renderer.hpp"
#include "layout.hpp"
#include "log.hpp"

#include <d3d11.h>
#include <d2d1_1.h>
#include <d2d1helper.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>

namespace nn::client {
namespace {

using Microsoft::WRL::ComPtr;

std::string HresultText(HRESULT hr) {
    char text[16];
    std::snprintf(text, sizeof(text), "0x%08lX", static_cast<unsigned long>(hr));
    return std::string("HRESULT ") + text;
}

// Overlay geometry, in 96-DPI logical pixels (scaled by the window DPI before drawing).
constexpr float kPanelWidth = 420.0f;
constexpr float kButtonHeight = 44.0f;
constexpr float kPadding = 16.0f;
constexpr float kButtonGap = 10.0f;

// Converts logical overlay coordinates to physical pixels for the current window DPI.
struct DpiScale {
    float x = 1.0f, y = 1.0f;
};

DpiScale GetDpiScale(HWND hwnd) {
    const UINT dpi = GetDpiForWindow(hwnd); // per-monitor v2 manifest: follows the monitor
    if (dpi == 0) return {1.0f, 1.0f};
    return {static_cast<float>(dpi) / 96.0f, static_cast<float>(dpi) / 96.0f};
}

// Lays out the overlay panel centred in the window and fills each button's client-area rect.
void LayoutOverlay(OverlayState& state, UINT window_w, UINT window_h, float dpi_x, float dpi_y) {
    const size_t count = state.buttons.size();
    if (count == 0) return;
    const float panel_h = kPadding + count * (kButtonHeight + kButtonGap) - kButtonGap;
    const float panel_w = kPanelWidth * dpi_x;
    const float left = (static_cast<float>(window_w) - panel_w) / 2.0f;
    const float top = (static_cast<float>(window_h) - panel_h * dpi_y) / 2.0f;
    for (size_t i = 0; i < count; ++i) {
        RECT& r = state.buttons[i].rect;
        r.left = static_cast<LONG>(left + kPadding * dpi_x);
        r.right = static_cast<LONG>(left + panel_w - kPadding * dpi_x);
        r.top = static_cast<LONG>(top + (kPadding + static_cast<float>(i) * (kButtonHeight + kButtonGap)) * dpi_y);
        r.bottom = static_cast<LONG>(r.top + kButtonHeight * dpi_y);
    }
}

} // namespace

struct VideoRenderer::Impl {
    // Serialises every public entry point: the video thread presents at up to 60 fps while the
    // UI thread resizes, swaps overlays and repaints. One mutex, no lock ordering concerns.
    std::mutex render_mutex;
    HWND hwnd = nullptr;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain1> swapchain;
    UINT backbuffer_w = 0;
    UINT backbuffer_h = 0;
    UINT pending_w = 0;
    UINT pending_h = 0;

    ComPtr<ID3D11VideoDevice> video_device;
    ComPtr<ID3D11VideoContext> video_context;
    ComPtr<ID3D11VideoProcessorEnumerator> vp_enumerator;
    ComPtr<ID3D11VideoProcessor> video_processor;
    ComPtr<ID3D11VideoProcessorOutputView> output_view;

    ComPtr<ID2D1Device> d2d_device;
    ComPtr<ID2D1DeviceContext> d2d_context;
    ComPtr<ID2D1Bitmap1> backbuffer_bitmap;
    ComPtr<IDWriteFactory> dwrite;

    RECT picture_rect{};
    UINT last_src_w = 0;
    UINT last_src_h = 0;

    OverlayState overlay;
    bool overlay_dirty = false;

    // True after a resize has discarded the backbuffer contents, so the next present must fill
    // the whole background even if the picture already covers the window.
    bool background_dirty = true;

    bool CreateBackbufferViews(std::string& error) {
        ComPtr<ID3D11Texture2D> backbuffer;
        HRESULT hr = swapchain->GetBuffer(0, IID_PPV_ARGS(&backbuffer));
        if (FAILED(hr)) {
            error = "无法获取交换链缓冲 " + HresultText(hr);
            return false;
        }
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC view_desc{};
        view_desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        hr = video_device->CreateVideoProcessorOutputView(backbuffer.Get(), vp_enumerator.Get(), &view_desc,
                                                          &output_view);
        if (FAILED(hr)) {
            error = "无法创建视频输出视图 " + HresultText(hr);
            return false;
        }
        ComPtr<IDXGISurface> surface;
        hr = backbuffer.As(&surface);
        if (FAILED(hr)) {
            error = "无法获取交换链表面 " + HresultText(hr);
            return false;
        }
        D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(DXGI_FORMAT_R8G8B8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
        hr = d2d_context->CreateBitmapFromDxgiSurface(surface.Get(), &props, &backbuffer_bitmap);
        if (FAILED(hr)) {
            error = "无法创建 Direct2D 后台缓冲位图 " + HresultText(hr);
            return false;
        }
        d2d_context->SetTarget(backbuffer_bitmap.Get());
        return true;
    }

    void ReleaseBackbufferViews() {
        backbuffer_bitmap = nullptr;
        output_view = nullptr;
    }

    bool ApplyPendingResize(std::string& error) {
        if (pending_w == 0 || pending_h == 0) return true;
        if (pending_w == backbuffer_w && pending_h == backbuffer_h) return true;
        ReleaseBackbufferViews();
        HRESULT hr = swapchain->ResizeBuffers(0, pending_w, pending_h, DXGI_FORMAT_UNKNOWN, 0);
        if (FAILED(hr)) {
            error = "无法调整交换链尺寸 " + HresultText(hr);
            return false;
        }
        backbuffer_w = pending_w;
        backbuffer_h = pending_h;
        background_dirty = true;
        if (!CreateBackbufferViews(error)) return false;
        return true;
    }

    void DrawOverlay() {
        const DpiScale dpi = GetDpiScale(hwnd);
        d2d_context->BeginDraw();
        // Everything is drawn in physical pixels.
        d2d_context->SetTransform(D2D1::Matrix3x2F::Identity());

        if (overlay.visible && !overlay.buttons.empty()) {
            // Panel behind the buttons, derived from their laid-out rects.
            const size_t count = overlay.buttons.size();
            RECT first = overlay.buttons[0].rect;
            RECT last = overlay.buttons[count - 1].rect;
            D2D1_RECT_F panel = D2D1::RectF(
                static_cast<float>(first.left) - kPadding * dpi.x,
                static_cast<float>(first.top) - kPadding * dpi.y,
                static_cast<float>(last.right) + kPadding * dpi.x,
                static_cast<float>(last.bottom) + kPadding * dpi.y);
            ComPtr<ID2D1SolidColorBrush> panel_brush;
            d2d_context->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.72f), &panel_brush);
            if (panel_brush) {
                d2d_context->FillRectangle(panel, panel_brush.Get());
            }
            ComPtr<ID2D1SolidColorBrush> text_brush;
            d2d_context->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), &text_brush);
            if (text_brush && dwrite) {
                for (const OverlayButton& button : overlay.buttons) {
                    D2D1_RECT_F area =
                        D2D1::RectF(static_cast<float>(button.rect.left), static_cast<float>(button.rect.top),
                                    static_cast<float>(button.rect.right), static_cast<float>(button.rect.bottom));
                    const float text_size = 16.0f * dpi.y;
                    d2d_context->DrawTextW(button.label.c_str(), static_cast<UINT32>(button.label.size()),
                                           dwrite_text_format(text_size).Get(), area, text_brush.Get(),
                                           D2D1_DRAW_TEXT_OPTIONS_NONE, DWRITE_MEASURING_MODE_NATURAL);
                }
            }
        }
        if (!overlay.hint.empty()) {
            // Centred hint below the panel area.
            ComPtr<ID2D1SolidColorBrush> hint_brush;
            d2d_context->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.85f), &hint_brush);
            if (hint_brush && dwrite) {
                D2D1_RECT_F area = D2D1::RectF(0.0f, static_cast<float>(backbuffer_h) * 0.72f,
                                               static_cast<float>(backbuffer_w), static_cast<float>(backbuffer_h) * 0.86f);
                d2d_context->DrawTextW(overlay.hint.c_str(), static_cast<UINT32>(overlay.hint.size()),
                                       dwrite_text_format(15.0f * dpi.y).Get(), area, hint_brush.Get(),
                                       D2D1_DRAW_TEXT_OPTIONS_NONE, DWRITE_MEASURING_MODE_NATURAL);
            }
        }
        if (overlay.show_stats && !overlay.stats_text.empty()) {
            ComPtr<ID2D1SolidColorBrush> stats_brush;
            d2d_context->CreateSolidColorBrush(D2D1::ColorF(0.2f, 1.0f, 0.3f, 0.9f), &stats_brush);
            if (stats_brush && dwrite) {
                D2D1_RECT_F area = D2D1::RectF(12.0f * dpi.x, 12.0f * dpi.y,
                                               static_cast<float>(backbuffer_w), static_cast<float>(backbuffer_h) / 2.0f);
                d2d_context->DrawTextW(overlay.stats_text.c_str(), static_cast<UINT32>(overlay.stats_text.size()),
                                       dwrite_text_format(14.0f * dpi.y).Get(), area, stats_brush.Get(),
                                       D2D1_DRAW_TEXT_OPTIONS_NONE, DWRITE_MEASURING_MODE_NATURAL);
            }
        }

        d2d_context->EndDraw();
    }

    // A shared text format; rebuilt on demand because it depends on the size being drawn.
    ComPtr<IDWriteTextFormat> dwrite_text_format(float size) {
        ComPtr<IDWriteTextFormat> format;
        if (dwrite) {
            dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                     DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", &format);
        }
        return format;
    }
};

VideoRenderer::VideoRenderer() = default;

VideoRenderer::~VideoRenderer() = default;

bool VideoRenderer::Initialize(HWND hwnd, std::string& out_error) {
    out_error.clear();
    auto impl = std::make_unique<Impl>();
    impl->hwnd = hwnd;

    UINT create_flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL feature_levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL got_level = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, create_flags, feature_levels,
                                   ARRAYSIZE(feature_levels), D3D11_SDK_VERSION, &impl->device, &got_level,
                                   &impl->context);
    if (FAILED(hr)) {
        out_error = "无法创建 Direct3D 11 设备 " + HresultText(hr);
        return false;
    }

    ComPtr<IDXGIDevice2> dxgi_device;
    hr = impl->device.As(&dxgi_device);
    if (SUCCEEDED(hr)) {
        ComPtr<IDXGIAdapter> adapter;
        hr = dxgi_device->GetAdapter(&adapter);
        if (SUCCEEDED(hr)) {
            // The legacy factory/CreateSwapChain pair is required for the BitBlt model:
            // CreateSwapChainForHwnd only accepts the flip effects.
            ComPtr<IDXGIFactory> factory;
            hr = adapter->GetParent(IID_PPV_ARGS(&factory));
            if (SUCCEEDED(hr)) {
                RECT client{};
                GetClientRect(hwnd, &client);
                DXGI_SWAP_CHAIN_DESC desc{};
                desc.BufferDesc.Width = static_cast<UINT>(std::max<LONG>(client.right - client.left, 1));
                desc.BufferDesc.Height = static_cast<UINT>(std::max<LONG>(client.bottom - client.top, 1));
                desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                desc.BufferDesc.RefreshRate.Numerator = 60;
                desc.BufferDesc.RefreshRate.Denominator = 1;
                desc.SampleDesc.Count = 1;
                desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                desc.BufferCount = 1;
                desc.OutputWindow = hwnd;
                desc.Windowed = TRUE;
                desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD; // BitBlt model: stable back buffer
                hr = factory->CreateSwapChain(impl->device.Get(), &desc,
                                              reinterpret_cast<IDXGISwapChain**>(impl->swapchain.ReleaseAndGetAddressOf()));
                if (SUCCEEDED(hr)) {
                    // The Alt+Enter fullscreen shortcut belongs to the client, not the system.
                    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
                }
            }
        }
    }
    if (FAILED(hr) || !impl->swapchain) {
        out_error = "无法创建交换链 " + HresultText(hr);
        return false;
    }

    const HRESULT as_video_device = impl->device.As(&impl->video_device);
    const HRESULT as_video_context = impl->context.As(&impl->video_context);
    if (FAILED(as_video_device) || FAILED(as_video_context) || !impl->video_device || !impl->video_context) {
        out_error = "无法获取 Direct3D 视频接口 " + HresultText(FAILED(as_video_device) ? as_video_device : as_video_context);
        return false;
    }
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC content_desc{};
    content_desc.InputWidth = 1920;
    content_desc.InputHeight = 1080;
    content_desc.OutputWidth = 1920;
    content_desc.OutputHeight = 1080;
    content_desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    hr = impl->video_device->CreateVideoProcessorEnumerator(&content_desc, &impl->vp_enumerator);
    if (SUCCEEDED(hr)) {
        hr = impl->video_device->CreateVideoProcessor(impl->vp_enumerator.Get(), 0, &impl->video_processor);
    }
    if (FAILED(hr) || !impl->video_processor) {
        out_error = "无法创建视频处理器 " + HresultText(hr);
        return false;
    }

    ComPtr<IDXGIDevice> dxgi_for_d2d;
    hr = impl->device.As(&dxgi_for_d2d);
    if (SUCCEEDED(hr)) {
        ComPtr<ID2D1Factory1> d2d_factory;
        if (SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), nullptr,
                                        reinterpret_cast<void**>(d2d_factory.ReleaseAndGetAddressOf())))) {
            d2d_factory->CreateDevice(dxgi_for_d2d.Get(), &impl->d2d_device);
        }
    }
    if (impl->d2d_device) {
        hr = impl->d2d_device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &impl->d2d_context);
    }
    if (SUCCEEDED(hr)) {
        hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                 reinterpret_cast<IUnknown**>(impl->dwrite.GetAddressOf()));
    }
    if (!impl->d2d_context) {
        out_error = "无法初始化 Direct2D " + HresultText(hr);
        return false;
    }

    RECT client{};
    GetClientRect(hwnd, &client);
    impl->backbuffer_w = static_cast<UINT>(std::max<LONG>(client.right - client.left, 1));
    impl->backbuffer_h = static_cast<UINT>(std::max<LONG>(client.bottom - client.top, 1));
    impl->pending_w = impl->backbuffer_w;
    impl->pending_h = impl->backbuffer_h;
    // Create the views right here: ApplyPendingResize() short-circuits when pending matches the
    // backbuffer, so relying on it would skip creation forever (blank window).
    if (!impl->CreateBackbufferViews(out_error)) return false;

    impl_ = std::move(impl);
    return true;
}

ID3D11Device* VideoRenderer::device() const {
    return impl_ ? impl_->device.Get() : nullptr;
}

void VideoRenderer::SetBackbufferSize(UINT width, UINT height) {
    if (!impl_) return;
    std::lock_guard<std::mutex> lock(impl_->render_mutex);
    impl_->pending_w = width;
    impl_->pending_h = height;
}

bool VideoRenderer::PresentFrame(ID3D11Texture2D* nv12, UINT src_w, UINT src_h, std::string& out_error) {
    if (!impl_) {
        out_error = "渲染器尚未初始化";
        return false;
    }
    Impl& impl = *impl_;
    std::lock_guard<std::mutex> lock(impl.render_mutex);
    if (!impl.ApplyPendingResize(out_error)) return false;
    if (src_w > 0 && src_h > 0) {
        impl.last_src_w = src_w;
        impl.last_src_h = src_h;
        impl.picture_rect = ComputePictureRect(impl.backbuffer_w, impl.backbuffer_h, src_w, src_h);
    }

    if (impl.background_dirty) {
        // A resize left the backbuffer undefined: paint the whole area black once.
        impl.d2d_context->BeginDraw();
        impl.d2d_context->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f));
        impl.d2d_context->EndDraw();
        impl.background_dirty = false;
    }

    if (nv12 && impl.last_src_w > 0 && impl.last_src_h > 0) {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC input_desc{};
        input_desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        input_desc.Texture2D.MipSlice = 0;
        ComPtr<ID3D11VideoProcessorInputView> input_view;
        HRESULT hr = impl.video_device->CreateVideoProcessorInputView(nv12, impl.vp_enumerator.Get(), &input_desc,
                                                                      &input_view);
        if (SUCCEEDED(hr)) {
            // Limited-range BT.709 YCbCr in, full-range RGB out (what a screen expects).
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_color{};
            in_color.Usage = 0;
            in_color.RGB_Range = 0;    // input is YCbCr, not RGB
            in_color.YCbCr_Matrix = 1; // BT.709
            in_color.YCbCr_xvYCC = 0;  // limited range
            in_color.Nominal_Range = 1; // 16-235
            impl.video_context->VideoProcessorSetStreamColorSpace(impl.video_processor.Get(), 0, &in_color);
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_color{};
            out_color.Usage = 0;
            out_color.RGB_Range = 1; // full-range RGB out
            impl.video_context->VideoProcessorSetOutputColorSpace(impl.video_processor.Get(), &out_color);
            D3D11_VIDEO_PROCESSOR_STREAM stream{};
            stream.Enable = TRUE;
            stream.pInputSurface = input_view.Get();
            RECT src_rect{0, 0, static_cast<LONG>(src_w), static_cast<LONG>(src_h)};
            impl.video_context->VideoProcessorSetStreamSourceRect(impl.video_processor.Get(), 0, TRUE, &src_rect);
            impl.video_context->VideoProcessorSetStreamDestRect(impl.video_processor.Get(), 0, TRUE,
                                                                &impl.picture_rect);
            RECT target_rect{0, 0, static_cast<LONG>(impl.backbuffer_w), static_cast<LONG>(impl.backbuffer_h)};
            impl.video_context->VideoProcessorSetOutputTargetRect(impl.video_processor.Get(), TRUE, &target_rect);
            impl.video_context->VideoProcessorBlt(impl.video_processor.Get(), impl.output_view.Get(), 0, 1, &stream);
        } else {
            out_error = "无法创建视频输入视图 " + HresultText(hr);
            return false;
        }
    }

    impl.DrawOverlay();
    HRESULT hr = impl.swapchain->Present(1, 0);
    if (hr == DXGI_STATUS_OCCLUDED) return true; // window hidden; nothing to do until it is back
    if (FAILED(hr)) {
        out_error = "交换链呈现失败 " + HresultText(hr);
        return false;
    }
    return true;
}

void VideoRenderer::Present(std::string& out_error) {
    if (!impl_) return;
    Impl& impl = *impl_;
    std::lock_guard<std::mutex> lock(impl.render_mutex);
    if (!impl.ApplyPendingResize(out_error)) return;
    impl.DrawOverlay();
    impl.swapchain->Present(1, 0);
}

RECT VideoRenderer::PictureRect() const {
    if (!impl_) return RECT{0, 0, 0, 0};
    std::lock_guard<std::mutex> lock(impl_->render_mutex);
    return impl_->picture_rect;
}

bool VideoRenderer::ReadBackCenter(uint8_t& out_r, uint8_t& out_g, uint8_t& out_b, std::string& out_error) {
    if (!impl_) {
        out_error = "渲染器尚未初始化";
        return false;
    }
    Impl& impl = *impl_;
    std::lock_guard<std::mutex> lock(impl.render_mutex);
    ComPtr<ID3D11Texture2D> back;
    HRESULT hr = impl.swapchain->GetBuffer(0, IID_PPV_ARGS(&back));
    if (FAILED(hr)) {
        out_error = "无法获取后台缓冲 " + HresultText(hr);
        return false;
    }
    D3D11_TEXTURE2D_DESC desc{};
    back->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    hr = impl.device->CreateTexture2D(&desc, nullptr, &staging);
    if (FAILED(hr)) {
        out_error = "无法创建暂存纹理 " + HresultText(hr);
        return false;
    }
    impl.context->CopyResource(staging.Get(), back.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = impl.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        out_error = "无法读取后台缓冲 " + HresultText(hr);
        return false;
    }
    const auto* row = static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(mapped.RowPitch) * (desc.Height / 2);
    const auto* pixel = row + static_cast<size_t>(desc.Width / 2) * 4; // BGRA
    out_b = pixel[0];
    out_g = pixel[1];
    out_r = pixel[2];
    impl.context->Unmap(staging.Get(), 0);
    return true;
}

void VideoRenderer::SetOverlay(OverlayState state) {
    if (!impl_) return;
    std::lock_guard<std::mutex> lock(impl_->render_mutex);
    const DpiScale dpi = GetDpiScale(impl_->hwnd);
    LayoutOverlay(state, impl_->pending_w, impl_->pending_h, dpi.x, dpi.y);
    impl_->overlay = std::move(state);
    impl_->overlay_dirty = true;
}

} // namespace nn::client
