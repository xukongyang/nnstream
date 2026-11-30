#include "nvenc_encoder.hpp"

#include "hdr_converter.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <vector>

#include <dxgi.h>
#include <wrl/client.h>

#if NN_HAS_NVENC
#include <ffnvcodec/nvEncodeAPI.h>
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

#if NN_HAS_NVENC
const char* NvencStatusToString(NVENCSTATUS st) {
    switch (st) {
        case NV_ENC_SUCCESS: return "NV_ENC_SUCCESS";
        case NV_ENC_ERR_NO_ENCODE_DEVICE: return "NV_ENC_ERR_NO_ENCODE_DEVICE";
        case NV_ENC_ERR_UNSUPPORTED_DEVICE: return "NV_ENC_ERR_UNSUPPORTED_DEVICE";
        case NV_ENC_ERR_INVALID_ENCODERDEVICE: return "NV_ENC_ERR_INVALID_ENCODERDEVICE";
        case NV_ENC_ERR_INVALID_DEVICE: return "NV_ENC_ERR_INVALID_DEVICE";
        case NV_ENC_ERR_DEVICE_NOT_EXIST: return "NV_ENC_ERR_DEVICE_NOT_EXIST";
        case NV_ENC_ERR_INVALID_PTR: return "NV_ENC_ERR_INVALID_PTR";
        case NV_ENC_ERR_INVALID_EVENT: return "NV_ENC_ERR_INVALID_EVENT";
        case NV_ENC_ERR_INVALID_PARAM: return "NV_ENC_ERR_INVALID_PARAM";
        case NV_ENC_ERR_INVALID_CALL: return "NV_ENC_ERR_INVALID_CALL";
        case NV_ENC_ERR_OUT_OF_MEMORY: return "NV_ENC_ERR_OUT_OF_MEMORY";
        case NV_ENC_ERR_ENCODER_NOT_INITIALIZED: return "NV_ENC_ERR_ENCODER_NOT_INITIALIZED";
        case NV_ENC_ERR_UNSUPPORTED_PARAM: return "NV_ENC_ERR_UNSUPPORTED_PARAM";
        case NV_ENC_ERR_LOCK_BUSY: return "NV_ENC_ERR_LOCK_BUSY";
        case NV_ENC_ERR_NOT_ENOUGH_BUFFER: return "NV_ENC_ERR_NOT_ENOUGH_BUFFER";
        case NV_ENC_ERR_INVALID_VERSION: return "NV_ENC_ERR_INVALID_VERSION";
        case NV_ENC_ERR_MAP_FAILED: return "NV_ENC_ERR_MAP_FAILED";
        case NV_ENC_ERR_NEED_MORE_INPUT: return "NV_ENC_ERR_NEED_MORE_INPUT";
        case NV_ENC_ERR_ENCODER_BUSY: return "NV_ENC_ERR_ENCODER_BUSY";
        case NV_ENC_ERR_EVENT_NOT_REGISTERD: return "NV_ENC_ERR_EVENT_NOT_REGISTERD";
        case NV_ENC_ERR_GENERIC: return "NV_ENC_ERR_GENERIC";
        case NV_ENC_ERR_INCOMPATIBLE_CLIENT_KEY: return "NV_ENC_ERR_INCOMPATIBLE_CLIENT_KEY";
        case NV_ENC_ERR_UNIMPLEMENTED: return "NV_ENC_ERR_UNIMPLEMENTED";
        case NV_ENC_ERR_RESOURCE_REGISTER_FAILED: return "NV_ENC_ERR_RESOURCE_REGISTER_FAILED";
        case NV_ENC_ERR_RESOURCE_NOT_REGISTERED: return "NV_ENC_ERR_RESOURCE_NOT_REGISTERED";
        case NV_ENC_ERR_RESOURCE_NOT_MAPPED: return "NV_ENC_ERR_RESOURCE_NOT_MAPPED";
        case NV_ENC_ERR_NEED_MORE_OUTPUT: return "NV_ENC_ERR_NEED_MORE_OUTPUT";
        default: return "NV_ENC_ERR_UNKNOWN";
    }
}

bool GuidEquals(const GUID& a, const GUID& b) {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

uint32_t ComputeVbvBufferBits(uint32_t bitrate_bps, uint32_t fps) {
    const uint32_t safe_fps = std::max<uint32_t>(fps, 1u);
    const uint64_t two_frame_bits = (static_cast<uint64_t>(bitrate_bps) * 2ULL) / safe_fps;
    return static_cast<uint32_t>(std::clamp<uint64_t>(two_frame_bits, 131072ULL, 64ULL * 1024ULL * 1024ULL));
}
#endif

} // namespace

struct NvencEncoder::Impl {
#if NN_HAS_NVENC
    HMODULE nvenc_dll = nullptr;
    NV_ENCODE_API_FUNCTION_LIST api{};
    void* encoder = nullptr;

    ID3D11Device* d3d11_device = nullptr;
    ID3D11DeviceContext* d3d11_ctx = nullptr;

    HdrP010Converter hdr_converter;
    SdrNv12Converter sdr_converter;
    bool use_hdr_shader = false;
    bool use_sdr_shader = false;
    NV_ENC_BUFFER_FORMAT input_buf_fmt = NV_ENC_BUFFER_FORMAT_NV12;

    NV_ENC_OUTPUT_PTR bitstream_buf = nullptr;
    ID3D11Texture2D* registered_tex = nullptr;
    NV_ENC_REGISTERED_PTR registered_ptr = nullptr;

    NV_ENC_INITIALIZE_PARAMS init_params{};
    NV_ENC_CONFIG encode_config{};
    uint32_t frame_idx = 0;

    std::string LastErrorSuffix() const {
        if (encoder && api.nvEncGetLastErrorString) {
            const char* detail = api.nvEncGetLastErrorString(encoder);
            if (detail && *detail) {
                return std::string(" (") + detail + ")";
            }
        }
        return {};
    }

    void UnregisterCachedTexture() {
        if (registered_ptr && encoder && api.nvEncUnregisterResource) {
            api.nvEncUnregisterResource(encoder, registered_ptr);
        }
        registered_ptr = nullptr;
        registered_tex = nullptr;
    }

    void ResetSession() {
        UnregisterCachedTexture();
        if (bitstream_buf && encoder && api.nvEncDestroyBitstreamBuffer) {
            api.nvEncDestroyBitstreamBuffer(encoder, bitstream_buf);
            bitstream_buf = nullptr;
        }
        if (encoder && api.nvEncDestroyEncoder) {
            api.nvEncDestroyEncoder(encoder);
            encoder = nullptr;
        }
        hdr_converter.Shutdown();
        sdr_converter.Shutdown();
        use_hdr_shader = false;
        use_sdr_shader = false;
        if (d3d11_ctx) {
            d3d11_ctx->Release();
            d3d11_ctx = nullptr;
        }
        d3d11_device = nullptr;
        frame_idx = 0;
    }
#endif
};

NvencEncoder::NvencEncoder() : impl_(new Impl()) {}

NvencEncoder::~NvencEncoder() {
    Shutdown();
    delete impl_;
    impl_ = nullptr;
}

void NvencEncoder::Shutdown() {
#if NN_HAS_NVENC
    impl_->ResetSession();
    std::memset(&impl_->api, 0, sizeof(impl_->api));
    if (impl_->nvenc_dll) {
        FreeLibrary(impl_->nvenc_dll);
        impl_->nvenc_dll = nullptr;
    }
#endif
    active_hdr10_ = false;
}

bool NvencEncoder::Initialize(ID3D11Device* d3d11_device, const EncoderConfig& cfg, std::string& out_error) {
    Shutdown();
    cfg_ = cfg;
    pending_idr_ = true;

#if !NN_HAS_NVENC
    (void)d3d11_device;
    out_error = "Built without NVIDIA nv-codec-headers (NN_HAS_NVENC=0)";
    return false;
#else
    if (!d3d11_device || cfg.width == 0 || cfg.height == 0) {
        out_error = "Invalid NvencEncoder arguments";
        return false;
    }

    std::string gpu_name;
    uint32_t gpu_vendor_id = 0;
    QueryD3D11AdapterInfo(d3d11_device, gpu_name, gpu_vendor_id);
    if (gpu_vendor_id != 0 && gpu_vendor_id != 0x10DEu) {
        out_error = "Adapter '" + gpu_name + "' is not an NVIDIA GPU (NVENC requires an NVIDIA GPU)";
        return false;
    }

    impl_->nvenc_dll = LoadLibraryW(L"nvEncodeAPI64.dll");
    if (!impl_->nvenc_dll) {
        out_error = "Failed to load nvEncodeAPI64.dll (ensure an NVIDIA driver with NVENC support is installed)";
        return false;
    }

    using FnGetMaxSupportedVersion = NVENCSTATUS(NVENCAPI*)(uint32_t*);
    using FnCreateInstance = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);

    auto fn_max_ver = reinterpret_cast<FnGetMaxSupportedVersion>(
        GetProcAddress(impl_->nvenc_dll, "NvEncodeAPIGetMaxSupportedVersion"));
    auto fn_create = reinterpret_cast<FnCreateInstance>(
        GetProcAddress(impl_->nvenc_dll, "NvEncodeAPICreateInstance"));
    if (!fn_create) {
        out_error = "NvEncodeAPICreateInstance symbol not found in nvEncodeAPI64.dll";
        return false;
    }

    if (fn_max_ver) {
        uint32_t max_ver = 0;
        if (fn_max_ver(&max_ver) == NV_ENC_SUCCESS) {
            const uint32_t drv_major = max_ver >> 4;
            const uint32_t drv_minor = max_ver & 0xFu;
            std::cout << "[NVENC] Driver max supported NVENC API: " << drv_major << "." << drv_minor
                      << " (client compiled with " << NVENCAPI_MAJOR_VERSION << "." << NVENCAPI_MINOR_VERSION << ")\n";
            if (drv_major < NVENCAPI_MAJOR_VERSION ||
                (drv_major == NVENCAPI_MAJOR_VERSION && drv_minor < NVENCAPI_MINOR_VERSION)) {
                char msg[256]{};
                std::snprintf(msg,
                              sizeof(msg),
                              "NVIDIA driver NVENC API %u.%u is older than required %u.%u; please update the NVIDIA driver",
                              drv_major,
                              drv_minor,
                              static_cast<unsigned>(NVENCAPI_MAJOR_VERSION),
                              static_cast<unsigned>(NVENCAPI_MINOR_VERSION));
                out_error = msg;
                return false;
            }
        }
    }

    std::memset(&impl_->api, 0, sizeof(impl_->api));
    impl_->api.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    NVENCSTATUS st = fn_create(&impl_->api);
    if (st != NV_ENC_SUCCESS || !impl_->api.nvEncOpenEncodeSessionEx || !impl_->api.nvEncInitializeEncoder) {
        out_error = std::string("NvEncodeAPICreateInstance failed: ") + NvencStatusToString(st);
        return false;
    }

    const bool src_is_f16 = (cfg.input_format == DXGI_FORMAT_R16G16B16A16_FLOAT);
    const bool src_is_10bit = (cfg.input_format == DXGI_FORMAT_R10G10B10A2_UNORM);
    const bool want_hdr10 = cfg.hdr_10bit && (src_is_f16 || src_is_10bit);

    auto try_init = [&](bool try_hdr10,
                        const GUID& preset_guid,
                        NV_ENC_TUNING_INFO tuning_info,
                        bool high_tier,
                        bool enable_intra_refresh,
                        const char* profile_tag,
                        std::string& attempt_err) -> bool {
        impl_->ResetSession();
        impl_->d3d11_device = d3d11_device;
        d3d11_device->GetImmediateContext(&impl_->d3d11_ctx);

        // 1. Open NVENC D3D11 session.
        NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open_params{};
        open_params.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
        open_params.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
        open_params.device = d3d11_device;
        open_params.apiVersion = NVENCAPI_VERSION;

        NVENCSTATUS s = impl_->api.nvEncOpenEncodeSessionEx(&open_params, &impl_->encoder);
        if (s != NV_ENC_SUCCESS || !impl_->encoder) {
            attempt_err = std::string("nvEncOpenEncodeSessionEx failed on '") + gpu_name + "': " +
                          NvencStatusToString(s);
            return false;
        }

        // 2. Verify the requested codec is supported on this NVIDIA GPU (filters out non-NVENC
        // GPUs like MX150; AV1 needs RTX 40+).
        const GUID codec_guid = cfg.codec == nn::proto::CodecType::Av1    ? NV_ENC_CODEC_AV1_GUID
                                : cfg.codec == nn::proto::CodecType::H264 ? NV_ENC_CODEC_H264_GUID
                                                                         : NV_ENC_CODEC_HEVC_GUID;
        const char* codec_name = cfg.codec == nn::proto::CodecType::Av1    ? "AV1"
                                 : cfg.codec == nn::proto::CodecType::H264 ? "H.264"
                                                                          : "HEVC";
        // HDR stays HEVC-only; H.264/AV1 encode 8-bit SDR.
        try_hdr10 = try_hdr10 && cfg.codec == nn::proto::CodecType::Hevc10BitHdr;
        uint32_t guid_count = 0;
        s = impl_->api.nvEncGetEncodeGUIDCount(impl_->encoder, &guid_count);
        if (s != NV_ENC_SUCCESS || guid_count == 0) {
            attempt_err = std::string("nvEncGetEncodeGUIDCount failed: ") + NvencStatusToString(s);
            return false;
        }
        std::vector<GUID> guids(guid_count);
        uint32_t actual_guids = 0;
        s = impl_->api.nvEncGetEncodeGUIDs(impl_->encoder, guids.data(), guid_count, &actual_guids);
        if (s != NV_ENC_SUCCESS) {
            attempt_err = std::string("nvEncGetEncodeGUIDs failed: ") + NvencStatusToString(s);
            return false;
        }
        bool codec_supported = false;
        for (uint32_t i = 0; i < actual_guids; ++i) {
            if (GuidEquals(guids[i], codec_guid)) {
                codec_supported = true;
                break;
            }
        }
        if (!codec_supported) {
            attempt_err = "NVIDIA GPU '" + gpu_name + "' does not support " + codec_name +
                          " hardware encoding";
            return false;
        }

        // 3. Configure vendor-neutral D3D11 HLSL color converter so colorimetry matches AMD/Intel exactly.
        if (try_hdr10 && src_is_f16) {
            if (!impl_->hdr_converter.Initialize(d3d11_device, cfg.width, cfg.height, attempt_err)) {
                return false;
            }
            impl_->use_hdr_shader = true;
            impl_->input_buf_fmt = NV_ENC_BUFFER_FORMAT_YUV420_10BIT;
        } else if (try_hdr10 && src_is_10bit) {
            // DXGI_FORMAT_R10G10B10A2_UNORM has R in LSB..A in MSB, matching NV_ENC_BUFFER_FORMAT_ABGR10.
            impl_->input_buf_fmt = NV_ENC_BUFFER_FORMAT_ABGR10;
        } else {
            if (!impl_->sdr_converter.Initialize(d3d11_device, cfg.width, cfg.height, src_is_f16, attempt_err)) {
                return false;
            }
            impl_->use_sdr_shader = true;
            impl_->input_buf_fmt = NV_ENC_BUFFER_FORMAT_NV12;
        }

        // 4. Seed preset configuration from driver via nvEncGetEncodePresetConfigEx.
        NV_ENC_PRESET_CONFIG preset_cfg{};
        preset_cfg.version = NV_ENC_PRESET_CONFIG_VER;
        preset_cfg.presetCfg.version = NV_ENC_CONFIG_VER;
        if (impl_->api.nvEncGetEncodePresetConfigEx) {
            s = impl_->api.nvEncGetEncodePresetConfigEx(
                impl_->encoder, codec_guid, preset_guid, tuning_info, &preset_cfg);
        } else {
            s = impl_->api.nvEncGetEncodePresetConfig(
                impl_->encoder, codec_guid, preset_guid, &preset_cfg);
        }
        if (s != NV_ENC_SUCCESS) {
            attempt_err = std::string("nvEncGetEncodePresetConfigEx failed: ") + NvencStatusToString(s) +
                          impl_->LastErrorSuffix();
            return false;
        }

        impl_->encode_config = preset_cfg.presetCfg;
        impl_->encode_config.version = NV_ENC_CONFIG_VER;
        impl_->encode_config.profileGUID =
            cfg.codec == nn::proto::CodecType::Av1    ? NV_ENC_AV1_PROFILE_MAIN_GUID
            : cfg.codec == nn::proto::CodecType::H264 ? NV_ENC_H264_PROFILE_HIGH_GUID
            : try_hdr10 ? NV_ENC_HEVC_PROFILE_MAIN10_GUID
                        : NV_ENC_HEVC_PROFILE_MAIN_GUID;
        impl_->encode_config.gopLength = NVENC_INFINITE_GOPLENGTH;
        impl_->encode_config.frameIntervalP = 1; // Strict IPPP, zero B-frames for minimum latency.
        impl_->encode_config.frameFieldMode = NV_ENC_PARAMS_FRAME_FIELD_MODE_FRAME;

        const uint32_t fps = std::max<uint32_t>(cfg.fps, 1u);
        const uint32_t bitrate_bps =
            static_cast<uint32_t>(std::min<uint64_t>(static_cast<uint64_t>(cfg.bitrate_kbps) * 1000ULL, 350000000ULL));
        const uint32_t vbv_bits = ComputeVbvBufferBits(bitrate_bps, fps);

        auto& rc = impl_->encode_config.rcParams;
        rc.version = NV_ENC_RC_PARAMS_VER;
        rc.rateControlMode = NV_ENC_PARAMS_RC_CBR;
        rc.multiPass = NV_ENC_MULTI_PASS_DISABLED;
        rc.averageBitRate = bitrate_bps;
        rc.maxBitRate = bitrate_bps;
        rc.vbvBufferSize = vbv_bits;
        rc.vbvInitialDelay = vbv_bits;
        rc.enableLookahead = 0;
        rc.lookaheadDepth = 0;
        rc.zeroReorderDelay = 1;
        rc.lowDelayKeyFrameScale = 2;

        if (cfg.codec == nn::proto::CodecType::H264) {
            auto& h264 = impl_->encode_config.encodeCodecConfig.h264Config;
            h264.idrPeriod = NVENC_INFINITE_GOPLENGTH;
            h264.chromaFormatIDC = 1; // YUV 4:2:0
            h264.repeatSPSPPS = 1;
            h264.disableSPSPPS = 0;
            h264.outputAUD = 0;
            h264.sliceMode = 0;
            h264.sliceModeData = 0;
            h264.level = NV_ENC_LEVEL_AUTOSELECT;
            h264.enableIntraRefresh = 0; // keep the codec matrix small; GOP covers recovery
            auto& vui = h264.h264VUIParameters;
            vui.videoSignalTypePresentFlag = 1;
            vui.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
            vui.videoFullRangeFlag = 0;
            vui.colourDescriptionPresentFlag = 1;
            vui.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
            vui.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
            vui.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
        } else if (cfg.codec == nn::proto::CodecType::Av1) {
            auto& av1 = impl_->encode_config.encodeCodecConfig.av1Config;
            av1.chromaFormatIDC = 1; // YUV 4:2:0
            av1.pixelBitDepthMinus8 = 0;
            av1.level = NV_ENC_LEVEL_AV1_AUTOSELECT;
            av1.idrPeriod = NVENC_INFINITE_GOPLENGTH;
        } else {
            auto& hevc = impl_->encode_config.encodeCodecConfig.hevcConfig;
            hevc.idrPeriod = NVENC_INFINITE_GOPLENGTH;
            hevc.chromaFormatIDC = 1; // YUV 4:2:0
            hevc.pixelBitDepthMinus8 = try_hdr10 ? 2 : 0;
            hevc.repeatSPSPPS = 1;
            hevc.disableSPSPPS = 0;
            hevc.outputAUD = 0;
            hevc.sliceMode = 0;
            hevc.sliceModeData = 0;
            hevc.level = NV_ENC_LEVEL_AUTOSELECT;
            hevc.tier = high_tier ? NV_ENC_TIER_HEVC_HIGH : NV_ENC_TIER_HEVC_MAIN;
            hevc.enableIntraRefresh = (enable_intra_refresh && cfg.intra_refresh_frames > 0) ? 1 : 0;
            if (hevc.enableIntraRefresh) {
                hevc.intraRefreshCnt = cfg.intra_refresh_frames;
                hevc.intraRefreshPeriod = std::max<uint32_t>(fps * 2u, static_cast<uint32_t>(cfg.intra_refresh_frames) + 1u);
            } else {
                hevc.intraRefreshCnt = 0;
                hevc.intraRefreshPeriod = 0;
            }

            auto& vui = hevc.hevcVUIParameters;
            vui.videoSignalTypePresentFlag = 1;
            vui.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
            vui.videoFullRangeFlag = 0; // Studio/limited range matching HdrP010Converter & SdrNv12Converter.
            vui.colourDescriptionPresentFlag = 1;
            if (try_hdr10) {
                vui.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT2020;
                vui.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_SMPTE2084;
                vui.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT2020_NCL;
            } else {
                vui.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
                vui.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
                vui.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
            }
        }

        std::memset(&impl_->init_params, 0, sizeof(impl_->init_params));
        impl_->init_params.version = NV_ENC_INITIALIZE_PARAMS_VER;
        impl_->init_params.encodeGUID = codec_guid;
        impl_->init_params.presetGUID = preset_guid;
        impl_->init_params.tuningInfo = tuning_info;
        impl_->init_params.encodeWidth = cfg.width;
        impl_->init_params.encodeHeight = cfg.height;
        impl_->init_params.darWidth = cfg.width;
        impl_->init_params.darHeight = cfg.height;
        impl_->init_params.frameRateNum = fps;
        impl_->init_params.frameRateDen = 1;
        impl_->init_params.enableEncodeAsync = 0;
        impl_->init_params.enablePTD = 1;
        impl_->init_params.maxEncodeWidth = cfg.width;
        impl_->init_params.maxEncodeHeight = cfg.height;
        impl_->init_params.encodeConfig = &impl_->encode_config;

        s = impl_->api.nvEncInitializeEncoder(impl_->encoder, &impl_->init_params);
        if (s != NV_ENC_SUCCESS) {
            attempt_err = std::string("nvEncInitializeEncoder failed: ") + NvencStatusToString(s) +
                          impl_->LastErrorSuffix();
            return false;
        }

        // 5. Allocate reusable output bitstream buffer.
        NV_ENC_CREATE_BITSTREAM_BUFFER bs_params{};
        bs_params.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
        s = impl_->api.nvEncCreateBitstreamBuffer(impl_->encoder, &bs_params);
        if (s != NV_ENC_SUCCESS || !bs_params.bitstreamBuffer) {
            attempt_err = std::string("nvEncCreateBitstreamBuffer failed: ") + NvencStatusToString(s) +
                          impl_->LastErrorSuffix();
            return false;
        }
        impl_->bitstream_buf = bs_params.bitstreamBuffer;

        active_hdr10_ = try_hdr10;
        std::cout << "[NVENC] Initialized " << codec_name << " " << (try_hdr10 ? "10-bit Main10 HDR" : "8-bit Main SDR")
                  << " on '" << gpu_name << "' [" << profile_tag << "] "
                  << cfg.width << "x" << cfg.height << "@" << fps << "Hz "
                  << (cfg.bitrate_kbps / 1000) << "Mbps"
                  << (impl_->use_hdr_shader ? " (Zero-Clamp HLSL scRGB->PQ P010)"
                                            : (impl_->use_sdr_shader ? " (HLSL BT.709 NV12)" : " (Direct D3D11)"))
                  << "\n";
        return true;
    };

    std::string err1, err2, err3;
    if (try_init(want_hdr10,
                 NV_ENC_PRESET_P4_GUID,
                 NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY,
                 /*high_tier=*/true,
                 /*enable_intra_refresh=*/true,
                 "P4+ULL+HighTier+IR",
                 err1)) {
        return true;
    }
    std::cerr << "[NVENC] Primary init failed (" << err1 << "); retrying P1+LL+MainTier...\n";

    if (try_init(want_hdr10,
                 NV_ENC_PRESET_P1_GUID,
                 NV_ENC_TUNING_INFO_LOW_LATENCY,
                 /*high_tier=*/false,
                 /*enable_intra_refresh=*/false,
                 "P1+LL+MainTier",
                 err2)) {
        return true;
    }

    if (want_hdr10) {
        std::cerr << "[NVENC] HDR10 init failed (" << err2 << "); falling back to 8-bit SDR NV12...\n";
        if (try_init(false,
                     NV_ENC_PRESET_P1_GUID,
                     NV_ENC_TUNING_INFO_LOW_LATENCY,
                     /*high_tier=*/false,
                     /*enable_intra_refresh=*/false,
                     "P1+LL+SDRFallback",
                     err3)) {
            return true;
        }
    }

    out_error = "NVENC init failed on '" + gpu_name + "': " + (!err3.empty() ? err3 : (!err2.empty() ? err2 : err1));
    Shutdown();
    return false;
#endif
}

bool NvencEncoder::EncodeTexture(ID3D11Texture2D* src_texture,
                                 uint64_t capture_ts_us,
                                 bool force_idr,
                                 EncodedFrame& out_frame) {
#if !NN_HAS_NVENC
    (void)src_texture;
    (void)capture_ts_us;
    (void)force_idr;
    (void)out_frame;
    return false;
#else
    if (!impl_->encoder || !impl_->bitstream_buf || !src_texture) {
        return false;
    }

    ID3D11Texture2D* enc_tex = src_texture;
    if (impl_->use_hdr_shader) {
        enc_tex = impl_->hdr_converter.Convert(impl_->d3d11_ctx, src_texture);
    } else if (impl_->use_sdr_shader) {
        enc_tex = impl_->sdr_converter.Convert(impl_->d3d11_ctx, src_texture);
    }
    if (!enc_tex) {
        return false;
    }

    // Register the D3D11 input texture once and reuse across frames when pointer is stable.
    if (impl_->registered_tex != enc_tex || !impl_->registered_ptr) {
        impl_->UnregisterCachedTexture();
        NV_ENC_REGISTER_RESOURCE reg{};
        reg.version = NV_ENC_REGISTER_RESOURCE_VER;
        reg.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
        reg.width = cfg_.width;
        reg.height = cfg_.height;
        reg.pitch = 0; // Must be 0 for DirectX resources per NVENC API spec.
        reg.subResourceIndex = 0;
        reg.resourceToRegister = enc_tex;
        reg.bufferFormat = impl_->input_buf_fmt;
        reg.bufferUsage = NV_ENC_INPUT_IMAGE;

        NVENCSTATUS s = impl_->api.nvEncRegisterResource(impl_->encoder, &reg);
        if (s != NV_ENC_SUCCESS || !reg.registeredResource) {
            std::cerr << "[NVENC] nvEncRegisterResource failed: " << NvencStatusToString(s)
                      << impl_->LastErrorSuffix() << "\n";
            return false;
        }
        impl_->registered_tex = enc_tex;
        impl_->registered_ptr = reg.registeredResource;
    }

    NV_ENC_MAP_INPUT_RESOURCE map{};
    map.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    map.registeredResource = impl_->registered_ptr;
    NVENCSTATUS s = impl_->api.nvEncMapInputResource(impl_->encoder, &map);
    if (s != NV_ENC_SUCCESS || !map.mappedResource) {
        std::cerr << "[NVENC] nvEncMapInputResource failed: " << NvencStatusToString(s)
                  << impl_->LastErrorSuffix() << "\n";
        return false;
    }

    const bool need_idr = force_idr || pending_idr_.exchange(false);
    NV_ENC_PIC_PARAMS pic{};
    pic.version = NV_ENC_PIC_PARAMS_VER;
    pic.inputWidth = cfg_.width;
    pic.inputHeight = cfg_.height;
    pic.inputPitch = cfg_.width;
    pic.inputBuffer = map.mappedResource;
    pic.outputBitstream = impl_->bitstream_buf;
    pic.bufferFmt = map.mappedBufferFmt;
    pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pic.inputTimeStamp = capture_ts_us;
    pic.frameIdx = impl_->frame_idx++;
    if (need_idr) {
        pic.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
    }

    s = impl_->api.nvEncEncodePicture(impl_->encoder, &pic);
    if (s != NV_ENC_SUCCESS) {
        impl_->api.nvEncUnmapInputResource(impl_->encoder, map.mappedResource);
        if (s != NV_ENC_ERR_NEED_MORE_INPUT) {
            std::cerr << "[NVENC] nvEncEncodePicture failed: " << NvencStatusToString(s)
                      << impl_->LastErrorSuffix() << "\n";
        }
        return false;
    }

    NV_ENC_LOCK_BITSTREAM lock{};
    lock.version = NV_ENC_LOCK_BITSTREAM_VER;
    lock.outputBitstream = impl_->bitstream_buf;
    lock.doNotWait = 0;
    s = impl_->api.nvEncLockBitstream(impl_->encoder, &lock);
    if (s != NV_ENC_SUCCESS) {
        impl_->api.nvEncUnmapInputResource(impl_->encoder, map.mappedResource);
        std::cerr << "[NVENC] nvEncLockBitstream failed: " << NvencStatusToString(s)
                  << impl_->LastErrorSuffix() << "\n";
        return false;
    }

    bool ok = false;
    if (lock.bitstreamBufferPtr && lock.bitstreamSizeInBytes > 0) {
        out_frame.annexb_data.resize(lock.bitstreamSizeInBytes);
        std::memcpy(out_frame.annexb_data.data(), lock.bitstreamBufferPtr, lock.bitstreamSizeInBytes);
        out_frame.capture_ts_us = capture_ts_us;
        out_frame.is_hdr = active_hdr10_;
        out_frame.is_idr = need_idr ||
                           lock.pictureType == NV_ENC_PIC_TYPE_IDR ||
                           lock.pictureType == NV_ENC_PIC_TYPE_I;
        ok = true;
    }

    impl_->api.nvEncUnlockBitstream(impl_->encoder, impl_->bitstream_buf);
    impl_->api.nvEncUnmapInputResource(impl_->encoder, map.mappedResource);
    return ok;
#endif
}

void NvencEncoder::UpdateBitrate(uint32_t bitrate_kbps) {
    cfg_.bitrate_kbps = bitrate_kbps;
#if NN_HAS_NVENC
    if (!impl_->encoder || !impl_->api.nvEncReconfigureEncoder) {
        return;
    }
    const uint32_t fps = std::max<uint32_t>(cfg_.fps, 1u);
    const uint32_t bitrate_bps =
        static_cast<uint32_t>(std::min<uint64_t>(static_cast<uint64_t>(bitrate_kbps) * 1000ULL, 350000000ULL));
    const uint32_t vbv_bits = ComputeVbvBufferBits(bitrate_bps, fps);

    impl_->encode_config.rcParams.averageBitRate = bitrate_bps;
    impl_->encode_config.rcParams.maxBitRate = bitrate_bps;
    impl_->encode_config.rcParams.vbvBufferSize = vbv_bits;
    impl_->encode_config.rcParams.vbvInitialDelay = vbv_bits;
    impl_->init_params.encodeConfig = &impl_->encode_config;

    NV_ENC_RECONFIGURE_PARAMS reconf{};
    reconf.version = NV_ENC_RECONFIGURE_PARAMS_VER;
    reconf.reInitEncodeParams = impl_->init_params;
    reconf.resetEncoder = 0;
    reconf.forceIDR = 0;

    NVENCSTATUS s = impl_->api.nvEncReconfigureEncoder(impl_->encoder, &reconf);
    if (s != NV_ENC_SUCCESS) {
        std::cerr << "[NVENC] nvEncReconfigureEncoder(bitrate=" << bitrate_kbps << "kbps) failed: "
                  << NvencStatusToString(s) << impl_->LastErrorSuffix() << "\n";
    }
#endif
}

} // namespace nn::win
