#include "amf_encoder.hpp"

#include "hdr_converter.hpp"

#include <algorithm>
#include <cstring>
#include <iostream>

#include <dxgi.h>
#include <wrl/client.h>

#if NN_HAS_AMF
#include "components/ColorSpace.h"
#include "components/VideoConverter.h"
#include "components/VideoEncoderAV1.h"
#include "components/VideoEncoderHEVC.h"
#include "components/VideoEncoderVCE.h"
#include "core/Factory.h"
#endif

namespace nn::win {

namespace {

std::string WideToUtf8(const wchar_t* wstr) {
    if (!wstr || !*wstr) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), len, nullptr, nullptr);
    return out;
}

void QueryD3D11AdapterInfo(ID3D11Device* device, std::string& out_name, uint32_t& out_vendor_id) {
    out_name.clear();
    out_vendor_id = 0;
    if (!device) return;
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi_dev;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi_dev))) || !dxgi_dev) return;
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgi_dev->GetAdapter(&adapter)) || !adapter) return;
    DXGI_ADAPTER_DESC desc{};
    if (SUCCEEDED(adapter->GetDesc(&desc))) {
        out_name = WideToUtf8(desc.Description);
        out_vendor_id = desc.VendorId;
    }
}

} // namespace

struct AmfEncoder::Impl {
#if NN_HAS_AMF
    HMODULE amf_dll = nullptr;
    amf::AMFFactory* factory = nullptr;
    amf::AMFContextPtr context;
    amf::AMFComponentPtr converter;
    amf::AMFComponentPtr encoder;
    ID3D11DeviceContext* d3d11_ctx = nullptr;
    HdrP010Converter hdr_converter;
    bool use_custom_hdr_shader = false;

    void ResetComponents() {
        hdr_converter.Shutdown();
        use_custom_hdr_shader = false;
        if (d3d11_ctx) {
            d3d11_ctx->Release();
            d3d11_ctx = nullptr;
        }
        if (encoder) {
            encoder->Terminate();
            encoder = nullptr;
        }
        if (converter) {
            converter->Terminate();
            converter = nullptr;
        }
    }
#endif
};

AmfEncoder::AmfEncoder() : impl_(new Impl()) {}

AmfEncoder::~AmfEncoder() {
    Shutdown();
    delete impl_;
    impl_ = nullptr;
}

void AmfEncoder::Shutdown() {
#if NN_HAS_AMF
    impl_->ResetComponents();
    if (impl_->context) {
        impl_->context->Terminate();
        impl_->context = nullptr;
    }
    if (impl_->amf_dll) {
        FreeLibrary(impl_->amf_dll);
        impl_->amf_dll = nullptr;
    }
    impl_->factory = nullptr;
#endif
}

bool AmfEncoder::Initialize(ID3D11Device* d3d11_device, const EncoderConfig& cfg, std::string& out_error) {
    Shutdown();
    cfg_ = cfg;
    pending_idr_ = true;

#if !NN_HAS_AMF
    (void)d3d11_device;
    out_error = "Built without AMD AMF SDK headers (NN_HAS_AMF=0)";
    return false;
#else
    std::string gpu_name;
    uint32_t gpu_vendor_id = 0;
    QueryD3D11AdapterInfo(d3d11_device, gpu_name, gpu_vendor_id);
    if (gpu_vendor_id != 0 && gpu_vendor_id != 0x1002u) {
        out_error = "Adapter '" + gpu_name + "' is not an AMD GPU (AMF encoder requires an AMD Radeon GPU)";
        return false;
    }

    impl_->amf_dll = LoadLibraryW(L"amfrt64.dll");
    if (!impl_->amf_dll) {
        out_error = "Failed to load amfrt64.dll (ensure AMD Adrenalin driver is installed)";
        return false;
    }

    auto init_fn = reinterpret_cast<AMFInit_Fn>(GetProcAddress(impl_->amf_dll, AMF_INIT_FUNCTION_NAME));
    if (!init_fn || init_fn(AMF_FULL_VERSION, &impl_->factory) != AMF_OK || !impl_->factory) {
        out_error = "AMFInit failed";
        return false;
    }

    if (impl_->factory->CreateContext(&impl_->context) != AMF_OK ||
        impl_->context->InitDX11(d3d11_device) != AMF_OK) {
        out_error = "AMFContext InitDX11 failed on '" + gpu_name + "'";
        return false;
    }

    const bool src_is_f16 = (cfg.input_format == DXGI_FORMAT_R16G16B16A16_FLOAT);
    const bool src_is_10bit = (cfg.input_format == DXGI_FORMAT_R10G10B10A2_UNORM);
    // HDR stays HEVC-only; H.264/AV1 always encode 8-bit NV12.
    const bool hdr_capable = (cfg.codec == nn::proto::CodecType::Hevc8Bit) ||
                             (cfg.codec == nn::proto::CodecType::Hevc10BitHdr);
    const bool want_hdr10 = cfg.hdr_10bit && hdr_capable && (src_is_f16 || src_is_10bit);
    const bool want_av1 = (cfg.codec == nn::proto::CodecType::Av1);
    const bool want_h264 = (cfg.codec == nn::proto::CodecType::H264);
    const wchar_t* encoder_component = want_av1   ? AMFVideoEncoder_AV1
                                       : want_h264 ? AMFVideoEncoderVCE_AVC
                                                   : AMFVideoEncoder_HEVC;
    const char* codec_name = want_av1 ? "AV1" : want_h264 ? "H.264" : "HEVC";

    const amf::AMF_SURFACE_FORMAT src_amf_fmt =
        src_is_f16 ? amf::AMF_SURFACE_RGBA_F16
                   : (src_is_10bit ? amf::AMF_SURFACE_R10G10B10A2 : amf::AMF_SURFACE_BGRA);

    auto try_init = [&](bool try_hdr10,
                        bool ultra_low_latency,
                        bool high_tier,
                        bool enable_intra_refresh,
                        const char* profile_tag,
                        std::string& attempt_err) -> bool {
        impl_->ResetComponents();
        const amf::AMF_SURFACE_FORMAT enc_fmt = try_hdr10 ? amf::AMF_SURFACE_P010 : amf::AMF_SURFACE_NV12;

        // 1. Color conversion:
        // For Windows scRGB RGBA16F HDR, bypass AMFVideoConverter and use our exact,
        // zero-clamp D3D11 HLSL scRGB -> BT.2020 ST.2084 PQ P010 shader.
        if (try_hdr10 && src_is_f16) {
            d3d11_device->GetImmediateContext(&impl_->d3d11_ctx);
            if (!impl_->hdr_converter.Initialize(d3d11_device, cfg.width, cfg.height, attempt_err)) {
                return false;
            }
            impl_->use_custom_hdr_shader = true;
        } else {
            if (impl_->factory->CreateComponent(impl_->context, AMFVideoConverter, &impl_->converter) != AMF_OK) {
                attempt_err = "Failed to create AMFVideoConverter";
                return false;
            }
            impl_->converter->SetProperty(AMF_VIDEO_CONVERTER_MEMORY_TYPE, amf::AMF_MEMORY_DX11);
            impl_->converter->SetProperty(AMF_VIDEO_CONVERTER_OUTPUT_FORMAT, enc_fmt);
            impl_->converter->SetProperty(AMF_VIDEO_CONVERTER_OUTPUT_SIZE, AMFConstructSize(cfg.width, cfg.height));
            impl_->converter->SetProperty(AMF_VIDEO_CONVERTER_COLOR_PROFILE,
                                          try_hdr10 ? AMF_VIDEO_CONVERTER_COLOR_PROFILE_2020
                                                    : AMF_VIDEO_CONVERTER_COLOR_PROFILE_709);
            if (try_hdr10) {
                impl_->converter->SetProperty(AMF_VIDEO_CONVERTER_OUTPUT_TONEMAPPING,
                                              AMF_VIDEO_CONVERTER_TONEMAPPING_COPY);
                impl_->converter->SetProperty(AMF_VIDEO_CONVERTER_INPUT_TRANSFER_CHARACTERISTIC,
                                              AMF_COLOR_TRANSFER_CHARACTERISTIC_SMPTE2084);
                impl_->converter->SetProperty(AMF_VIDEO_CONVERTER_INPUT_COLOR_PRIMARIES, AMF_COLOR_PRIMARIES_BT2020);
                impl_->converter->SetProperty(AMF_VIDEO_CONVERTER_OUTPUT_TRANSFER_CHARACTERISTIC,
                                              AMF_COLOR_TRANSFER_CHARACTERISTIC_SMPTE2084);
                impl_->converter->SetProperty(AMF_VIDEO_CONVERTER_OUTPUT_COLOR_PRIMARIES, AMF_COLOR_PRIMARIES_BT2020);
                impl_->converter->SetProperty(AMF_VIDEO_CONVERTER_OUTPUT_COLOR_RANGE, AMF_COLOR_RANGE_STUDIO);
            }
            if (impl_->converter->Init(src_amf_fmt, cfg.width, cfg.height) != AMF_OK) {
                attempt_err = "AMFVideoConverter Init failed";
                return false;
            }
        }

        // 2. AMD AMF hardware encoder; component and properties differ per codec, with graceful
        // capability fallbacks across VCN/RDNA generations (AV1 needs VCN 4.0 / RDNA 2+).
        if (impl_->factory->CreateComponent(impl_->context, encoder_component, &impl_->encoder) != AMF_OK) {
            attempt_err = std::string("Failed to create ") + codec_name + " encoder component";
            return false;
        }

        const amf_int64 bps = static_cast<amf_int64>(cfg.bitrate_kbps) * 1000LL;
        if (want_av1) {
            // AV1 (VCN 4.0 / RDNA 2+): low-latency usage, CBR, no intra-refresh (GOP fallback).
            const amf_int64 target_usage = ultra_low_latency ? AMF_VIDEO_ENCODER_AV1_USAGE_ULTRA_LOW_LATENCY
                                                             : AMF_VIDEO_ENCODER_AV1_USAGE_LOW_LATENCY;
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_USAGE, target_usage);
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_QUALITY_PRESET,
                                        AMF_VIDEO_ENCODER_AV1_QUALITY_PRESET_SPEED);
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_FRAMESIZE, AMFConstructSize(cfg.width, cfg.height));
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_FRAMERATE, AMFConstructRate(cfg.fps, 1));
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_PROFILE, AMF_VIDEO_ENCODER_AV1_PROFILE_MAIN);
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_COLOR_BIT_DEPTH, AMF_COLOR_BIT_DEPTH_8);
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_METHOD,
                                        AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_METHOD_CBR);
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_TARGET_BITRATE, bps);
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_VBV_BUFFER_SIZE,
                                        bps / std::max<uint32_t>(cfg.fps / 2, 1));
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_QUERY_TIMEOUT, 50);
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_GOP_SIZE,
                                        static_cast<amf_int64>(std::max<uint32_t>(cfg.fps * 2, 60)));
        } else if (want_h264) {
            // H.264 High profile via the classic VCE component; CBR + tight VBV, macroblock-based
            // intra refresh.
            const amf_int64 target_usage = ultra_low_latency ? AMF_VIDEO_ENCODER_USAGE_ULTRA_LOW_LATENCY
                                                             : AMF_VIDEO_ENCODER_USAGE_LOW_LATENCY;
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_USAGE, target_usage);
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_QUALITY_PRESET, AMF_VIDEO_ENCODER_QUALITY_PRESET_SPEED);
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_FRAMESIZE, AMFConstructSize(cfg.width, cfg.height));
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_FRAMERATE, AMFConstructRate(cfg.fps, 1));
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_PROFILE, AMF_VIDEO_ENCODER_PROFILE_HIGH);
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD,
                                        AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_CBR);
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_TARGET_BITRATE, bps);
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_PEAK_BITRATE, bps);
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_VBV_BUFFER_SIZE,
                                        bps / std::max<uint32_t>(cfg.fps / 2, 1));
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_FILLER_DATA_ENABLE, false);
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_RATE_CONTROL_SKIP_FRAME_ENABLE, false);
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_LOWLATENCY_MODE, true);
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_QUERY_TIMEOUT, 50);
            bool intra_refresh_ok = false;
            if (enable_intra_refresh && cfg.intra_refresh_frames > 0) {
                const amf_int64 mbs = static_cast<amf_int64>((cfg.width / 16) * (cfg.height / 16));
                const amf_int64 mbs_per_slot = std::max<amf_int64>(1, mbs / cfg.intra_refresh_frames);
                intra_refresh_ok = (impl_->encoder->SetProperty(
                                        AMF_VIDEO_ENCODER_INTRA_REFRESH_NUM_MBS_PER_SLOT, mbs_per_slot) == AMF_OK);
            }
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_IDR_PERIOD,
                                        intra_refresh_ok ? 0 : static_cast<amf_int64>(std::max<uint32_t>(cfg.fps * 2, 60)));
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_HEADER_INSERTION_SPACING, static_cast<amf_int64>(0));
        } else {
        const amf_int64 target_usage = ultra_low_latency ? AMF_VIDEO_ENCODER_HEVC_USAGE_ULTRA_LOW_LATENCY
                                                         : AMF_VIDEO_ENCODER_HEVC_USAGE_LOW_LATENCY;
        if (impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_USAGE, target_usage) != AMF_OK && ultra_low_latency) {
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_USAGE, AMF_VIDEO_ENCODER_HEVC_USAGE_LOW_LATENCY);
        }
        impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET, AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET_SPEED);
        impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMESIZE, AMFConstructSize(cfg.width, cfg.height));
        impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMERATE, AMFConstructRate(cfg.fps, 1));
        impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_COLOR_BIT_DEPTH,
                                    try_hdr10 ? AMF_COLOR_BIT_DEPTH_10 : AMF_COLOR_BIT_DEPTH_8);
        impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_PROFILE,
                                    try_hdr10 ? AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN_10
                                              : AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN);
        const amf_int64 target_tier = high_tier ? AMF_VIDEO_ENCODER_HEVC_TIER_HIGH : AMF_VIDEO_ENCODER_HEVC_TIER_MAIN;
        if (impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_TIER, target_tier) != AMF_OK && high_tier) {
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_TIER, AMF_VIDEO_ENCODER_HEVC_TIER_MAIN);
        }

        // Rate control: CBR with tight VBV buffer for steady LAN pacing without keyframe spikes.
        impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD,
                                    AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_CBR);
        impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_TARGET_BITRATE, bps);
        impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_PEAK_BITRATE, bps);
        impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_VBV_BUFFER_SIZE, bps / std::max<uint32_t>(cfg.fps / 2, 1));
        impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_FILLER_DATA_ENABLE, false);
        impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_SKIP_FRAME_ENABLE, false);
        impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_LOWLATENCY_MODE, true);
        impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_QUERY_TIMEOUT, 50);

        // Prefer Intra-Refresh + on-demand IDR; fall back to periodic GOP if Intra-Refresh is disabled/unsupported.
        bool intra_refresh_ok = false;
        if (enable_intra_refresh && cfg.intra_refresh_frames > 0) {
            const amf_int64 ctu_cols = (cfg.width + 63) / 64;
            const amf_int64 ctu_rows = (cfg.height + 63) / 64;
            const amf_int64 ctus_per_slot = std::max<amf_int64>(1, (ctu_cols * ctu_rows) / cfg.intra_refresh_frames);
            intra_refresh_ok = (impl_->encoder->SetProperty(
                                    AMF_VIDEO_ENCODER_HEVC_INTRA_REFRESH_NUM_CTBS_PER_SLOT, ctus_per_slot) == AMF_OK);
        }
        impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_GOP_SIZE,
                                    intra_refresh_ok ? 0 : static_cast<amf_int64>(std::max<uint32_t>(cfg.fps * 2, 60)));
        impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE,
                                    AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE_IDR_ALIGNED);

        if (try_hdr10) {
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PROFILE,
                                        AMF_VIDEO_CONVERTER_COLOR_PROFILE_2020);
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_TRANSFER_CHARACTERISTIC,
                                        AMF_COLOR_TRANSFER_CHARACTERISTIC_SMPTE2084);
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PRIMARIES, AMF_COLOR_PRIMARIES_BT2020);
        }
        }

        const AMF_RESULT init_res = impl_->encoder->Init(enc_fmt, cfg.width, cfg.height);
        if (init_res != AMF_OK) {
            attempt_err = std::string("AMF ") + codec_name + " Init failed (res=" +
                          std::to_string(static_cast<int>(init_res)) + ", profile=" + profile_tag + ")";
            return false;
        }

        cfg_.hdr_10bit = try_hdr10;
        if (impl_->use_custom_hdr_shader) {
            std::cout << "[AMF] Using custom zero-clamp HLSL scRGB RGBA16F -> BT.2020 PQ P010 converter.\n";
        }
        std::cout << "[AMF] Initialized " << codec_name << " encoder on '" << gpu_name << "' (" << profile_tag << ", "
                  << (try_hdr10 ? "10-bit P010 HDR" : "8-bit NV12 SDR") << ").\n";
        return true;
    };

    std::string last_err;
    // Attempt 1: Full-speed Ultra-Low-Latency + High Tier + Intra-Refresh (RDNA 2/3/4 default).
    if (try_init(want_hdr10, true, true, true, "ULL+HighTier+IR", last_err)) {
        return true;
    }
    std::cerr << "[AMF] Primary init attempt failed: " << last_err << "; retrying compatible low-latency profile...\n";

    // Attempt 2: Compatible Low-Latency + Main Tier without Intra-Refresh (older VCN/VCE drivers).
    if (try_init(want_hdr10, false, false, false, "LL+MainTier", last_err)) {
        return true;
    }

    // Attempt 3: If 10-bit HDR (P010) was requested and failed, gracefully fall back to 8-bit SDR (NV12)
    // so legacy GPUs without HEVC Main10 hardware support (e.g. Polaris) can still stream.
    if (want_hdr10) {
        std::cerr << "[AMF] 10-bit HDR (P010) init failed on '" << gpu_name << "': " << last_err
                  << "; falling back to 8-bit SDR (NV12)...\n";
        if (try_init(false, false, false, false, "LL+MainTier+SDRFallback", last_err)) {
            return true;
        }
    }

    impl_->ResetComponents();
    out_error = std::string("AMF ") + codec_name +
                " hardware encoder failed on '" + gpu_name + "' (" + last_err +
                "). Note: GPUs without a hardware encoder for this codec (e.g. RX 6500 XT / RX 6400, "
                "pre-RDNA2 for AV1) or outdated Adrenalin drivers are unsupported.";
    return false;
#endif
}

void AmfEncoder::UpdateBitrate(uint32_t bitrate_kbps) {
    cfg_.bitrate_kbps = bitrate_kbps;
#if NN_HAS_AMF
    if (impl_->encoder) {
        const amf_int64 bps = static_cast<amf_int64>(bitrate_kbps) * 1000LL;
        if (cfg_.codec == nn::proto::CodecType::Av1) {
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_TARGET_BITRATE, bps);
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_VBV_BUFFER_SIZE,
                                        bps / std::max<uint32_t>(cfg_.fps / 2, 1));
        } else if (cfg_.codec == nn::proto::CodecType::H264) {
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_TARGET_BITRATE, bps);
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_PEAK_BITRATE, bps);
        } else {
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_TARGET_BITRATE, bps);
            impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_PEAK_BITRATE, bps);
        }
    }
#endif
}

bool AmfEncoder::EncodeTexture(ID3D11Texture2D* src_texture,
                               uint64_t capture_ts_us,
                               bool force_idr,
                               EncodedFrame& out_frame) {
    out_frame = {};
#if !NN_HAS_AMF
    (void)src_texture;
    (void)capture_ts_us;
    (void)force_idr;
    return false;
#else
    if (!impl_->context || !impl_->encoder || !src_texture) {
        return false;
    }

    amf::AMFDataPtr enc_input;
    if (impl_->use_custom_hdr_shader) {
        ID3D11Texture2D* p010_tex = impl_->hdr_converter.Convert(impl_->d3d11_ctx, src_texture);
        if (!p010_tex) {
            return false;
        }
        amf::AMFSurfacePtr p010_surface;
        if (impl_->context->CreateSurfaceFromDX11Native(p010_tex, &p010_surface, nullptr) != AMF_OK) {
            return false;
        }
        p010_surface->SetPts(static_cast<amf_pts>(capture_ts_us));
        enc_input = p010_surface;
    } else {
        if (!impl_->converter) return false;
        amf::AMFSurfacePtr input_surface;
        if (impl_->context->CreateSurfaceFromDX11Native(src_texture, &input_surface, nullptr) != AMF_OK) {
            return false;
        }
        input_surface->SetPts(static_cast<amf_pts>(capture_ts_us));

        if (impl_->converter->SubmitInput(input_surface) != AMF_OK) {
            return false;
        }
        if (impl_->converter->QueryOutput(&enc_input) != AMF_OK || !enc_input) {
            return false;
        }
    }

    if (force_idr || pending_idr_) {
        if (cfg_.codec == nn::proto::CodecType::Av1) {
            enc_input->SetProperty(AMF_VIDEO_ENCODER_AV1_FORCE_FRAME_TYPE,
                                   AMF_VIDEO_ENCODER_AV1_FORCE_FRAME_TYPE_KEY);
        } else if (cfg_.codec == nn::proto::CodecType::H264) {
            enc_input->SetProperty(AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE, AMF_VIDEO_ENCODER_PICTURE_TYPE_IDR);
        } else {
            enc_input->SetProperty(AMF_VIDEO_ENCODER_HEVC_FORCE_PICTURE_TYPE,
                                   AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_IDR);
            enc_input->SetProperty(AMF_VIDEO_ENCODER_HEVC_INSERT_HEADER, true);
        }
        pending_idr_ = false;
    }

    if (impl_->encoder->SubmitInput(enc_input) != AMF_OK) {
        return false;
    }

    amf::AMFDataPtr enc_data;
    AMF_RESULT res = impl_->encoder->QueryOutput(&enc_data);
    while (res == AMF_REPEAT) {
        res = impl_->encoder->QueryOutput(&enc_data);
    }
    if (res != AMF_OK || !enc_data) {
        return false;
    }

    amf::AMFBufferPtr buffer(enc_data);
    if (!buffer || buffer->GetSize() == 0) {
        return false;
    }

    const uint8_t* ptr = static_cast<const uint8_t*>(buffer->GetNative());
    out_frame.annexb_data.assign(ptr, ptr + buffer->GetSize());
    out_frame.capture_ts_us = static_cast<uint64_t>(buffer->GetPts());
    out_frame.is_hdr = cfg_.hdr_10bit;

    amf_int64 data_type = 0;
    if (buffer->GetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_DATA_TYPE, &data_type) == AMF_OK) {
        out_frame.is_idr = (data_type == AMF_VIDEO_ENCODER_HEVC_OUTPUT_DATA_TYPE_IDR);
    }
    return true;
#endif
}

} // namespace nn::win
