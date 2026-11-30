#include "qsv_encoder.hpp"

#include "hdr_converter.hpp"

#include <algorithm>
#include <cstring>
#include <iostream>
#include <vector>

#include <dxgi.h>
#include <wrl/client.h>

#if NN_HAS_ONEVPL
#include <vpl/mfx.h>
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

uint16_t Align16(uint32_t v) {
    return static_cast<uint16_t>((v + 15u) & ~15u);
}

#if NN_HAS_ONEVPL
struct VplApi {
    // oneVPL 2.x entry points (libvpl.dll)
    using FnMFXLoad = mfxLoader(MFX_CDECL*)();
    using FnMFXUnload = void(MFX_CDECL*)(mfxLoader);
    using FnMFXCreateConfig = mfxConfig(MFX_CDECL*)(mfxLoader);
    using FnMFXSetConfigFilterProperty = mfxStatus(MFX_CDECL*)(mfxConfig, const mfxU8*, mfxVariant);
    using FnMFXCreateSession = mfxStatus(MFX_CDECL*)(mfxLoader, mfxU32, mfxSession*);
    using FnMFXMemory_GetSurfaceForEncode = mfxStatus(MFX_CDECL*)(mfxSession, mfxFrameSurface1**);

    // Legacy Media SDK 1.x entry points (libmfxhw64.dll)
    using FnMFXInitEx = mfxStatus(MFX_CDECL*)(mfxInitParam, mfxSession*);
    using FnMFXVideoCORE_SetFrameAllocator = mfxStatus(MFX_CDECL*)(mfxSession, mfxFrameAllocator*);

    // Common entry points shared by both oneVPL 2.x and Media SDK 1.x
    using FnMFXClose = mfxStatus(MFX_CDECL*)(mfxSession);
    using FnMFXVideoCORE_SetHandle = mfxStatus(MFX_CDECL*)(mfxSession, mfxHandleType, mfxHDL);
    using FnMFXVideoCORE_SyncOperation = mfxStatus(MFX_CDECL*)(mfxSession, mfxSyncPoint, mfxU32);
    using FnMFXVideoENCODE_Query = mfxStatus(MFX_CDECL*)(mfxSession, mfxVideoParam*, mfxVideoParam*);
    using FnMFXVideoENCODE_Init = mfxStatus(MFX_CDECL*)(mfxSession, mfxVideoParam*);
    using FnMFXVideoENCODE_Reset = mfxStatus(MFX_CDECL*)(mfxSession, mfxVideoParam*);
    using FnMFXVideoENCODE_Close = mfxStatus(MFX_CDECL*)(mfxSession);
    using FnMFXVideoENCODE_EncodeFrameAsync =
        mfxStatus(MFX_CDECL*)(mfxSession, mfxEncodeCtrl*, mfxFrameSurface1*, mfxBitstream*, mfxSyncPoint*);

    FnMFXLoad Load = nullptr;
    FnMFXUnload Unload = nullptr;
    FnMFXCreateConfig CreateConfig = nullptr;
    FnMFXSetConfigFilterProperty SetConfigFilterProperty = nullptr;
    FnMFXCreateSession CreateSession = nullptr;
    FnMFXMemory_GetSurfaceForEncode GetSurfaceForEncode = nullptr;

    FnMFXInitEx InitEx = nullptr;
    FnMFXVideoCORE_SetFrameAllocator SetFrameAllocator = nullptr;

    FnMFXClose Close = nullptr;
    FnMFXVideoCORE_SetHandle SetHandle = nullptr;
    FnMFXVideoCORE_SyncOperation SyncOperation = nullptr;
    FnMFXVideoENCODE_Query EncodeQuery = nullptr;
    FnMFXVideoENCODE_Init EncodeInit = nullptr;
    FnMFXVideoENCODE_Reset EncodeReset = nullptr;
    FnMFXVideoENCODE_Close EncodeClose = nullptr;
    FnMFXVideoENCODE_EncodeFrameAsync EncodeFrameAsync = nullptr;

    bool ResolveCommon(HMODULE dll) {
        auto get = [&](auto& fn, const char* name) {
            fn = reinterpret_cast<std::decay_t<decltype(fn)>>(GetProcAddress(dll, name));
            return fn != nullptr;
        };
        return get(Close, "MFXClose") &&
               get(SetHandle, "MFXVideoCORE_SetHandle") &&
               get(SyncOperation, "MFXVideoCORE_SyncOperation") &&
               get(EncodeQuery, "MFXVideoENCODE_Query") &&
               get(EncodeInit, "MFXVideoENCODE_Init") &&
               get(EncodeReset, "MFXVideoENCODE_Reset") &&
               get(EncodeClose, "MFXVideoENCODE_Close") &&
               get(EncodeFrameAsync, "MFXVideoENCODE_EncodeFrameAsync");
    }

    bool ResolveVpl2(HMODULE dll) {
        auto get = [&](auto& fn, const char* name) {
            fn = reinterpret_cast<std::decay_t<decltype(fn)>>(GetProcAddress(dll, name));
            return fn != nullptr;
        };
        return ResolveCommon(dll) &&
               get(Load, "MFXLoad") &&
               get(Unload, "MFXUnload") &&
               get(CreateConfig, "MFXCreateConfig") &&
               get(SetConfigFilterProperty, "MFXSetConfigFilterProperty") &&
               get(CreateSession, "MFXCreateSession") &&
               get(GetSurfaceForEncode, "MFXMemory_GetSurfaceForEncode");
    }

    bool ResolveLegacyMfx(HMODULE dll) {
        auto get = [&](auto& fn, const char* name) {
            fn = reinterpret_cast<std::decay_t<decltype(fn)>>(GetProcAddress(dll, name));
            return fn != nullptr;
        };
        return ResolveCommon(dll) &&
               get(InitEx, "MFXInitEx") &&
               get(SetFrameAllocator, "MFXVideoCORE_SetFrameAllocator");
    }
};

// Lightweight D3D11 frame allocator for legacy Intel Media SDK 1.x (libmfxhw64.dll)
// on 6th-10th Gen Intel Core iGPUs (e.g. UHD Graphics 620) that do not ship libvpl.dll.
class LegacyD3D11Allocator {
public:
    struct AllocBlock {
        std::vector<Microsoft::WRL::ComPtr<ID3D11Resource>> resources;
        std::vector<mfxHDLPair> pairs;
        std::vector<mfxMemId> mids;
    };

    void Init(ID3D11Device* device) {
        Shutdown();
        device_ = device;
        alloc_ = {};
        alloc_.pthis = this;
        alloc_.Alloc = &AllocCb;
        alloc_.Lock = &LockCb;
        alloc_.Unlock = &UnlockCb;
        alloc_.GetHDL = &GetHdlCb;
        alloc_.Free = &FreeCb;
    }

    void Shutdown() {
        for (auto* blk : blocks_) {
            delete blk;
        }
        blocks_.clear();
        device_ = nullptr;
    }

    mfxFrameAllocator* Interface() { return &alloc_; }

    static DXGI_FORMAT FourccToDxgi(mfxU32 fourcc) {
        switch (fourcc) {
            case MFX_FOURCC_NV12: return DXGI_FORMAT_NV12;
            case MFX_FOURCC_P010: return DXGI_FORMAT_P010;
            case MFX_FOURCC_RGB4: return DXGI_FORMAT_B8G8R8A8_UNORM;
            default: return DXGI_FORMAT_UNKNOWN;
        }
    }

private:
    static mfxStatus MFX_CDECL AllocCb(mfxHDL pthis, mfxFrameAllocRequest* req, mfxFrameAllocResponse* resp) {
        auto* self = static_cast<LegacyD3D11Allocator*>(pthis);
        if (!self || !self->device_ || !req || !resp) return MFX_ERR_NULL_PTR;
        if (req->Type & MFX_MEMTYPE_SYSTEM_MEMORY) return MFX_ERR_UNSUPPORTED;

        const mfxU16 count = std::max<mfxU16>(1, req->NumFrameSuggested);
        auto* blk = new AllocBlock();
        blk->resources.reserve(count);
        blk->pairs.reserve(count);
        blk->mids.reserve(count);

        if (req->Info.FourCC == MFX_FOURCC_P8) {
            D3D11_BUFFER_DESC bdesc{};
            bdesc.ByteWidth = static_cast<UINT>(req->Info.Width) * static_cast<UINT>(req->Info.Height);
            bdesc.Usage = D3D11_USAGE_STAGING;
            bdesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            for (mfxU16 i = 0; i < count; ++i) {
                Microsoft::WRL::ComPtr<ID3D11Buffer> buf;
                if (FAILED(self->device_->CreateBuffer(&bdesc, nullptr, &buf))) {
                    delete blk;
                    return MFX_ERR_MEMORY_ALLOC;
                }
                blk->pairs.push_back(mfxHDLPair{buf.Get(), nullptr});
                blk->resources.push_back(buf);
            }
        } else {
            const DXGI_FORMAT fmt = FourccToDxgi(req->Info.FourCC);
            if (fmt == DXGI_FORMAT_UNKNOWN) {
                delete blk;
                return MFX_ERR_UNSUPPORTED;
            }
            D3D11_TEXTURE2D_DESC tdesc{};
            tdesc.Width = req->Info.Width;
            tdesc.Height = req->Info.Height;
            tdesc.MipLevels = 1;
            tdesc.ArraySize = 1;
            tdesc.Format = fmt;
            tdesc.SampleDesc.Count = 1;
            tdesc.Usage = D3D11_USAGE_DEFAULT;
            tdesc.MiscFlags = 0;

            const UINT bind_candidates[] = {
                (req->Type & MFX_MEMTYPE_INTERNAL_FRAME)
                    ? static_cast<UINT>(D3D11_BIND_DECODER)
                    : static_cast<UINT>(D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE),
                static_cast<UINT>(D3D11_BIND_DECODER),
                0u,
            };

            for (mfxU16 i = 0; i < count; ++i) {
                Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
                HRESULT hr = E_FAIL;
                for (UINT bf : bind_candidates) {
                    tdesc.BindFlags = bf;
                    hr = self->device_->CreateTexture2D(&tdesc, nullptr, &tex);
                    if (SUCCEEDED(hr)) break;
                }
                if (FAILED(hr) || !tex) {
                    delete blk;
                    return MFX_ERR_MEMORY_ALLOC;
                }
                blk->pairs.push_back(mfxHDLPair{tex.Get(), nullptr});
                blk->resources.push_back(tex);
            }
        }

        for (size_t i = 0; i < blk->pairs.size(); ++i) {
            blk->mids.push_back(&blk->pairs[i]);
        }

        self->blocks_.push_back(blk);
        resp->mids = blk->mids.data();
        resp->NumFrameActual = count;
        return MFX_ERR_NONE;
    }

    static mfxStatus MFX_CDECL LockCb(mfxHDL, mfxMemId, mfxFrameData*) {
        return MFX_ERR_UNSUPPORTED;
    }

    static mfxStatus MFX_CDECL UnlockCb(mfxHDL, mfxMemId, mfxFrameData*) {
        return MFX_ERR_UNSUPPORTED;
    }

    static mfxStatus MFX_CDECL GetHdlCb(mfxHDL, mfxMemId mid, mfxHDL* handle) {
        if (!mid || !handle) return MFX_ERR_NULL_PTR;
        auto* src = static_cast<mfxHDLPair*>(mid);
        auto* dst = reinterpret_cast<mfxHDLPair*>(handle);
        *dst = *src;
        return MFX_ERR_NONE;
    }

    static mfxStatus MFX_CDECL FreeCb(mfxHDL pthis, mfxFrameAllocResponse* resp) {
        auto* self = static_cast<LegacyD3D11Allocator*>(pthis);
        if (!self || !resp || !resp->mids) return MFX_ERR_NONE;
        for (auto it = self->blocks_.begin(); it != self->blocks_.end(); ++it) {
            if ((*it)->mids.data() == resp->mids) {
                delete *it;
                self->blocks_.erase(it);
                break;
            }
        }
        resp->mids = nullptr;
        resp->NumFrameActual = 0;
        return MFX_ERR_NONE;
    }

    ID3D11Device* device_ = nullptr;
    mfxFrameAllocator alloc_{};
    std::vector<AllocBlock*> blocks_;
};

void SetFilterU32(const VplApi& api, mfxLoader loader, const char* name, mfxU32 value) {
    mfxConfig cfg = api.CreateConfig(loader);
    if (!cfg) return;
    mfxVariant v{};
    v.Type = MFX_VARIANT_TYPE_U32;
    v.Data.U32 = value;
    api.SetConfigFilterProperty(cfg, reinterpret_cast<const mfxU8*>(name), v);
}

void PopulateBitrate(mfxInfoMFX& mfx, uint32_t bitrate_kbps, uint32_t fps) {
    // mfxInfoMFX::TargetKbps / MaxKbps / BufferSizeInKB are 16-bit (max 65535).
    // Use BRCParamMultiplier whenever bitrate exceeds 60 Mbps (e.g. 200-300 Mbps LAN streaming).
    const uint16_t mult = (bitrate_kbps > 60000u)
                              ? static_cast<uint16_t>((bitrate_kbps + 59999u) / 60000u)
                              : 1u;
    mfx.BRCParamMultiplier = mult;
    const uint16_t scaled_kbps = static_cast<uint16_t>(std::clamp<uint32_t>(bitrate_kbps / mult, 100u, 65000u));
    mfx.TargetKbps = scaled_kbps;
    mfx.MaxKbps = scaled_kbps;

    // Compact VBV buffer (~2 frames worth) to prevent LAN micro-bursts while keeping quality crisp.
    const uint32_t target_buf_kb = std::max<uint32_t>(128u, (bitrate_kbps / 8u) / std::max<uint32_t>(fps / 2u, 1u));
    mfx.BufferSizeInKB = static_cast<uint16_t>(std::clamp<uint32_t>((target_buf_kb + mult - 1u) / mult, 32u, 65000u));
    mfx.InitialDelayInKB = static_cast<uint16_t>(std::max<uint32_t>(16u, mfx.BufferSizeInKB / 2u));
}
#endif

} // namespace

struct QsvEncoder::Impl {
#if NN_HAS_ONEVPL
    HMODULE vpl_dll = nullptr;
    VplApi api{};
    bool legacy_mfx_mode = false;
    mfxLoader loader = nullptr;
    mfxSession session = nullptr;
    bool encode_initialized = false;

    LegacyD3D11Allocator legacy_alloc;
    std::vector<Microsoft::WRL::ComPtr<ID3D11Texture2D>> legacy_pool_tex;
    std::vector<mfxHDLPair> legacy_pool_pairs;
    std::vector<mfxFrameSurface1> legacy_pool_surfs;

    ID3D11DeviceContext* d3d11_ctx = nullptr;
    HdrP010Converter hdr_converter;
    SdrNv12Converter sdr_converter;
    bool use_hdr_shader = false;
    bool logged_surface_desc = false;

    mfxVideoParam enc_param{};
    mfxExtCodingOption ext_co{};
    mfxExtCodingOption2 ext_co2{};
    mfxExtCodingOption3 ext_co3{};
    mfxExtVideoSignalInfo ext_vsi{};
    std::vector<mfxExtBuffer*> ext_bufs;

    std::vector<uint8_t> bs_storage;

    void ResetEncoderAndConverters() {
        if (encode_initialized && session && api.EncodeClose) {
            api.EncodeClose(session);
        }
        encode_initialized = false;
        logged_surface_desc = false;
        legacy_pool_surfs.clear();
        legacy_pool_pairs.clear();
        legacy_pool_tex.clear();
        hdr_converter.Shutdown();
        sdr_converter.Shutdown();
        use_hdr_shader = false;
        if (d3d11_ctx) {
            d3d11_ctx->Release();
            d3d11_ctx = nullptr;
        }
    }
#endif
};

QsvEncoder::QsvEncoder() : impl_(new Impl()) {}

QsvEncoder::~QsvEncoder() {
    Shutdown();
    delete impl_;
    impl_ = nullptr;
}

void QsvEncoder::Shutdown() {
#if NN_HAS_ONEVPL
    impl_->ResetEncoderAndConverters();
    if (impl_->session && impl_->api.Close) {
        impl_->api.Close(impl_->session);
        impl_->session = nullptr;
    }
    impl_->legacy_alloc.Shutdown();
    if (impl_->loader && impl_->api.Unload) {
        impl_->api.Unload(impl_->loader);
        impl_->loader = nullptr;
    }
    if (impl_->vpl_dll) {
        FreeLibrary(impl_->vpl_dll);
        impl_->vpl_dll = nullptr;
    }
    impl_->legacy_mfx_mode = false;
    impl_->bs_storage.clear();
#endif
}

bool QsvEncoder::Initialize(ID3D11Device* d3d11_device, const EncoderConfig& cfg, std::string& out_error) {
    Shutdown();
    cfg_ = cfg;
    pending_idr_ = true;

#if !NN_HAS_ONEVPL
    (void)d3d11_device;
    out_error = "Built without Intel oneVPL SDK headers (NN_HAS_ONEVPL=0)";
    return false;
#else
    std::string gpu_name;
    uint32_t gpu_vendor_id = 0;
    QueryD3D11AdapterInfo(d3d11_device, gpu_name, gpu_vendor_id);
    if (gpu_vendor_id != 0 && gpu_vendor_id != 0x8086u) {
        out_error = "Adapter '" + gpu_name + "' is not an Intel GPU (QSV requires Intel Arc / Core GPU)";
        return false;
    }

    const mfxU32 want_codec_id = cfg.codec == nn::proto::CodecType::Av1    ? MFX_CODEC_AV1
                                 : cfg.codec == nn::proto::CodecType::H264 ? MFX_CODEC_AVC
                                                                          : MFX_CODEC_HEVC;
    const bool want_av1 = (cfg.codec == nn::proto::CodecType::Av1);
    const bool want_h264 = (cfg.codec == nn::proto::CodecType::H264);
    const char* codec_name = want_codec_id == MFX_CODEC_AV1    ? "AV1"
                             : want_codec_id == MFX_CODEC_AVC  ? "H.264"
                                                              : "HEVC";
    // AV1 hardware encode only exists on oneVPL 2.x (11th+ Gen / Arc); the legacy Media SDK path
    // cannot serve it.
    const bool want_legacy_fallback = !want_av1;

    // 1. Prefer modern Intel oneVPL 2.x (libvpl.dll, Intel Arc / 11th+ Gen).
    bool session_ready = false;
    impl_->vpl_dll = LoadLibraryW(L"libvpl.dll");
    if (impl_->vpl_dll && impl_->api.ResolveVpl2(impl_->vpl_dll)) {
        impl_->loader = impl_->api.Load();
        if (impl_->loader) {
            SetFilterU32(impl_->api, impl_->loader, "mfxImplDescription.Impl", MFX_IMPL_TYPE_HARDWARE);
            SetFilterU32(impl_->api, impl_->loader, "mfxImplDescription.AccelerationMode", MFX_ACCEL_MODE_VIA_D3D11);
            SetFilterU32(impl_->api, impl_->loader, "mfxImplDescription.mfxEncoderDescription.encoder.CodecID",
                         want_codec_id);
            mfxStatus sts = impl_->api.CreateSession(impl_->loader, 0, &impl_->session);
            if (sts == MFX_ERR_NONE && impl_->session) {
                impl_->legacy_mfx_mode = false;
                session_ready = true;
            }
        }
    }

    // 2. Fallback to legacy Intel Media SDK 1.x (libmfxhw64.dll, 6th-10th Gen Core iGPUs like UHD 620).
    if (!session_ready && want_legacy_fallback) {
        Shutdown();
        impl_->vpl_dll = LoadLibraryW(L"libmfxhw64.dll");
        if (!impl_->vpl_dll) {
            out_error = "Failed to load libvpl.dll or libmfxhw64.dll (ensure Intel Graphics driver is installed)";
            return false;
        }
        if (!impl_->api.ResolveLegacyMfx(impl_->vpl_dll)) {
            out_error = "libmfxhw64.dll is missing required Media SDK entry points";
            return false;
        }

        mfxInitParam init_par{};
        init_par.Implementation = MFX_IMPL_HARDWARE_ANY | MFX_IMPL_VIA_D3D11;
        init_par.Version.Major = 1;
        init_par.Version.Minor = 19; // Broadly supported across 6th-10th Gen Intel HEVC drivers
        mfxStatus sts = impl_->api.InitEx(init_par, &impl_->session);
        if (sts != MFX_ERR_NONE || !impl_->session) {
            init_par.Version.Major = 1;
            init_par.Version.Minor = 0;
            sts = impl_->api.InitEx(init_par, &impl_->session);
        }
        if (sts != MFX_ERR_NONE || !impl_->session) {
            out_error = "Legacy Media SDK MFXInitEx(HW/D3D11) failed on '" + gpu_name +
                        "' (status=" + std::to_string(sts) + ")";
            return false;
        }
        impl_->legacy_mfx_mode = true;
        impl_->legacy_alloc.Init(d3d11_device);
        sts = impl_->api.SetFrameAllocator(impl_->session, impl_->legacy_alloc.Interface());
        if (sts != MFX_ERR_NONE) {
            out_error = "Legacy Media SDK MFXVideoCORE_SetFrameAllocator failed (status=" + std::to_string(sts) + ")";
            return false;
        }
        std::cout << "[QSV] Using legacy Intel Media SDK 1.x runtime (libmfxhw64.dll) on '" << gpu_name << "'.\n";
    }

    mfxStatus sts = impl_->api.SetHandle(impl_->session, MFX_HANDLE_D3D11_DEVICE, d3d11_device);
    if (sts != MFX_ERR_NONE) {
        out_error = "MFXVideoCORE_SetHandle(D3D11) failed (status=" + std::to_string(sts) + ")";
        return false;
    }

    const bool src_is_f16 = (cfg.input_format == DXGI_FORMAT_R16G16B16A16_FLOAT);
    const bool src_is_10bit = (cfg.input_format == DXGI_FORMAT_R10G10B10A2_UNORM);
    // HDR stays HEVC-only: H.264 has no 10-bit path here and AV1 would need PQ metadata plumbing.
    const bool hdr_capable = (cfg.codec == nn::proto::CodecType::Hevc8Bit) ||
                             (cfg.codec == nn::proto::CodecType::Hevc10BitHdr);
    const bool want_hdr10 = cfg.hdr_10bit && hdr_capable && (src_is_f16 || src_is_10bit);

    auto try_init = [&](bool try_hdr10,
                        bool try_low_power,
                        bool enable_low_delay_brc,
                        const char* profile_tag,
                        std::string& err) -> bool {
        impl_->ResetEncoderAndConverters();
        d3d11_device->GetImmediateContext(&impl_->d3d11_ctx);

        if (try_hdr10) {
            if (!impl_->hdr_converter.Initialize(d3d11_device, cfg.width, cfg.height, err)) {
                return false;
            }
            impl_->use_hdr_shader = true;
        } else {
            if (!impl_->sdr_converter.Initialize(d3d11_device, cfg.width, cfg.height, src_is_f16, err)) {
                return false;
            }
            impl_->use_hdr_shader = false;
        }

        impl_->enc_param = {};
        impl_->enc_param.AsyncDepth = 1;
        impl_->enc_param.IOPattern = MFX_IOPATTERN_IN_VIDEO_MEMORY;

        auto& mfx = impl_->enc_param.mfx;
        mfx.CodecId = want_av1 ? MFX_CODEC_AV1 : want_h264 ? MFX_CODEC_AVC : MFX_CODEC_HEVC;
        mfx.CodecProfile = want_av1 ? static_cast<mfxU16>(MFX_PROFILE_AV1_MAIN)
                          : want_h264 ? static_cast<mfxU16>(MFX_PROFILE_AVC_HIGH)
                                      : static_cast<mfxU16>(try_hdr10 ? MFX_PROFILE_HEVC_MAIN10 : MFX_PROFILE_HEVC_MAIN);
        // 4K H.264 needs an explicit level (5.2 is the highest AVC level); HEVC/AV1 let Query pick.
        mfx.CodecLevel = want_h264 ? static_cast<mfxU16>(MFX_LEVEL_AVC_52) : MFX_LEVEL_UNKNOWN;
        mfx.LowPower = static_cast<mfxU16>(try_low_power ? MFX_CODINGOPTION_ON : MFX_CODINGOPTION_UNKNOWN);
        mfx.TargetUsage = MFX_TARGETUSAGE_BEST_SPEED;
        // VBR capped at MaxKbps=TargetKbps prevents CABAC bloat/filler overhead on static/desktop
        // frames (critical on older Intel iGPUs like UHD 620 and Wi-Fi links) while preserving peak quality.
        mfx.RateControlMethod = MFX_RATECONTROL_VBR;
        mfx.GopPicSize = static_cast<mfxU16>(std::min<uint32_t>(std::max<uint32_t>(cfg.fps * 4u, 120u), 60000u));
        mfx.GopRefDist = 1; // Strictly P-frames only (zero B-frame reorder latency)
        mfx.NumRefFrame = 1; // Single reference frame for minimal motion-search latency
        mfx.IdrInterval = 1;
        mfx.NumSlice = 1;
        PopulateBitrate(mfx, cfg.bitrate_kbps, cfg.fps);

        auto& fi = mfx.FrameInfo;
        fi.FourCC = try_hdr10 ? MFX_FOURCC_P010 : MFX_FOURCC_NV12;
        fi.ChromaFormat = MFX_CHROMAFORMAT_YUV420;
        fi.BitDepthLuma = try_hdr10 ? 10 : 8;
        fi.BitDepthChroma = try_hdr10 ? 10 : 8;
        fi.Shift = try_hdr10 ? 1 : 0; // DXGI_FORMAT_P010 stores 10-bit samples in upper 10 bits
        fi.PicStruct = MFX_PICSTRUCT_PROGRESSIVE;
        fi.CropX = 0;
        fi.CropY = 0;
        fi.CropW = static_cast<mfxU16>(cfg.width);
        fi.CropH = static_cast<mfxU16>(cfg.height);
        fi.Width = Align16(cfg.width);
        fi.Height = Align16(cfg.height);
        fi.FrameRateExtN = cfg.fps;
        fi.FrameRateExtD = 1;

        impl_->ext_co = {};
        impl_->ext_co.Header.BufferId = MFX_EXTBUFF_CODING_OPTION;
        impl_->ext_co.Header.BufferSz = sizeof(impl_->ext_co);
        impl_->ext_co.NalHrdConformance = MFX_CODINGOPTION_OFF;
        impl_->ext_co.VuiNalHrdParameters = MFX_CODINGOPTION_OFF;
        impl_->ext_co.PicTimingSEI = MFX_CODINGOPTION_OFF;

        impl_->ext_co2 = {};
        impl_->ext_co2.Header.BufferId = MFX_EXTBUFF_CODING_OPTION2;
        impl_->ext_co2.Header.BufferSz = sizeof(impl_->ext_co2);
        impl_->ext_co2.RepeatPPS = MFX_CODINGOPTION_ON;

        impl_->ext_co3 = {};
        impl_->ext_co3.Header.BufferId = MFX_EXTBUFF_CODING_OPTION3;
        impl_->ext_co3.Header.BufferSz = sizeof(impl_->ext_co3);
        impl_->ext_co3.LowDelayBRC = static_cast<mfxU16>(enable_low_delay_brc ? MFX_CODINGOPTION_ON : MFX_CODINGOPTION_OFF);

        impl_->ext_vsi = {};
        impl_->ext_vsi.Header.BufferId = MFX_EXTBUFF_VIDEO_SIGNAL_INFO;
        impl_->ext_vsi.Header.BufferSz = sizeof(impl_->ext_vsi);
        impl_->ext_vsi.VideoFormat = 5; // Unspecified
        impl_->ext_vsi.VideoFullRange = 0; // Studio/limited range
        impl_->ext_vsi.ColourDescriptionPresent = 1;
        if (try_hdr10) {
            impl_->ext_vsi.ColourPrimaries = 9;         // BT.2020
            impl_->ext_vsi.TransferCharacteristics = 16; // SMPTE ST.2084 PQ
            impl_->ext_vsi.MatrixCoefficients = 9;       // BT.2020 NCL
        } else {
            impl_->ext_vsi.ColourPrimaries = 1;         // BT.709
            impl_->ext_vsi.TransferCharacteristics = 1; // BT.709
            impl_->ext_vsi.MatrixCoefficients = 1;       // BT.709
        }

        impl_->ext_bufs.clear();
        impl_->ext_bufs.push_back(&impl_->ext_co.Header);
        impl_->ext_bufs.push_back(&impl_->ext_co2.Header);
        if (enable_low_delay_brc) {
            impl_->ext_bufs.push_back(&impl_->ext_co3.Header);
        }
        impl_->ext_bufs.push_back(&impl_->ext_vsi.Header);

        impl_->enc_param.ExtParam = impl_->ext_bufs.data();
        impl_->enc_param.NumExtParam = static_cast<mfxU16>(impl_->ext_bufs.size());

        mfxStatus qsts = impl_->api.EncodeQuery(impl_->session, &impl_->enc_param, &impl_->enc_param);
        if (qsts < MFX_ERR_NONE) {
            err = "MFXVideoENCODE_Query failed (status=" + std::to_string(qsts) + ", profile=" + profile_tag + ")";
            return false;
        }

        mfxStatus ists = impl_->api.EncodeInit(impl_->session, &impl_->enc_param);
        if (ists < MFX_ERR_NONE) {
            err = "MFXVideoENCODE_Init failed (status=" + std::to_string(ists) + ", profile=" + profile_tag + ")";
            return false;
        }
        impl_->encode_initialized = true;

        if (impl_->legacy_mfx_mode) {
            constexpr size_t kLegacyPoolSize = 4;
            impl_->legacy_pool_tex.clear();
            impl_->legacy_pool_pairs.clear();
            impl_->legacy_pool_surfs.clear();
            impl_->legacy_pool_tex.reserve(kLegacyPoolSize);
            impl_->legacy_pool_pairs.reserve(kLegacyPoolSize);
            impl_->legacy_pool_surfs.reserve(kLegacyPoolSize);

            D3D11_TEXTURE2D_DESC tdesc{};
            tdesc.Width = impl_->enc_param.mfx.FrameInfo.Width;
            tdesc.Height = impl_->enc_param.mfx.FrameInfo.Height;
            tdesc.MipLevels = 1;
            tdesc.ArraySize = 1;
            tdesc.Format = try_hdr10 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
            tdesc.SampleDesc.Count = 1;
            tdesc.Usage = D3D11_USAGE_DEFAULT;
            tdesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

            for (size_t i = 0; i < kLegacyPoolSize; ++i) {
                Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
                HRESULT hr = d3d11_device->CreateTexture2D(&tdesc, nullptr, &tex);
                if (FAILED(hr)) {
                    tdesc.BindFlags = D3D11_BIND_DECODER;
                    hr = d3d11_device->CreateTexture2D(&tdesc, nullptr, &tex);
                }
                if (FAILED(hr) || !tex) {
                    err = "Failed to create legacy QSV D3D11 input surface pool";
                    return false;
                }
                impl_->legacy_pool_pairs.push_back(mfxHDLPair{tex.Get(), nullptr});
                impl_->legacy_pool_tex.push_back(tex);
                mfxFrameSurface1 s{};
                s.Info = impl_->enc_param.mfx.FrameInfo;
                s.Data.MemId = &impl_->legacy_pool_pairs.back();
                impl_->legacy_pool_surfs.push_back(s);
            }
        }

        const size_t min_bs_bytes =
            std::max<size_t>(4u * 1024u * 1024u, static_cast<size_t>(cfg.bitrate_kbps) * 128u);
        impl_->bs_storage.resize(min_bs_bytes);

        cfg_.hdr_10bit = try_hdr10;
        std::cout << "[QSV] Initialized Intel " << (impl_->legacy_mfx_mode ? "Media SDK 1.x" : "oneVPL 2.x")
                  << " " << codec_name << " encoder on '" << gpu_name << "' (" << profile_tag << ", "
                  << (try_hdr10 ? "10-bit P010 HDR" : "8-bit NV12 SDR")
                  << ", mult=" << impl_->enc_param.mfx.BRCParamMultiplier
                  << ", targetKbps=" << (static_cast<uint32_t>(impl_->enc_param.mfx.TargetKbps) *
                                          std::max<uint32_t>(1u, impl_->enc_param.mfx.BRCParamMultiplier))
                  << ", initStatus=" << ists << ").\n";
        return true;
    };

    std::string last_err;
    // Attempt 1: Fixed-function VDENC (LowPower=ON) + LowDelayBRC (fastest on Intel Arc / Gen11+).
    if (try_init(want_hdr10, true, true, "VDENC+LowDelayVBR", last_err)) {
        return true;
    }
    // Attempt 2: Standard VME/Auto + LowDelayBRC (covers Gen9.5 UHD 620 HEVC).
    if (try_init(want_hdr10, false, true, "LowDelayVBR", last_err)) {
        return true;
    }
    std::cerr << "[QSV] Primary init failed: " << last_err << "; retrying standard VBR profile...\n";

    if (try_init(want_hdr10, false, false, "StandardVBR", last_err)) {
        return true;
    }

    if (want_hdr10) {
        std::cerr << "[QSV] 10-bit HDR (P010) failed on '" << gpu_name << "': " << last_err
                  << "; falling back to 8-bit SDR (NV12)...\n";
        if (try_init(false, false, false, "SDRFallback", last_err)) {
            return true;
        }
    }

    impl_->ResetEncoderAndConverters();
    out_error = std::string("Intel QSV ") + codec_name +
                " hardware encoder failed on '" + gpu_name + "' (" + last_err + ")";
    return false;
#endif
}

void QsvEncoder::UpdateBitrate(uint32_t bitrate_kbps) {
    cfg_.bitrate_kbps = bitrate_kbps;
#if NN_HAS_ONEVPL
    if (impl_->encode_initialized && impl_->session && impl_->api.EncodeReset) {
        PopulateBitrate(impl_->enc_param.mfx, bitrate_kbps, cfg_.fps);
        mfxStatus sts = impl_->api.EncodeReset(impl_->session, &impl_->enc_param);
        if (sts < MFX_ERR_NONE) {
            std::cerr << "[QSV] MFXVideoENCODE_Reset(bitrate=" << bitrate_kbps << "kbps) failed: " << sts << "\n";
        }
    }
#endif
}

bool QsvEncoder::EncodeTexture(ID3D11Texture2D* src_texture,
                               uint64_t capture_ts_us,
                               bool force_idr,
                               EncodedFrame& out_frame) {
    out_frame = {};
#if !NN_HAS_ONEVPL
    (void)src_texture;
    (void)capture_ts_us;
    (void)force_idr;
    return false;
#else
    if (!impl_->encode_initialized || !impl_->session || !impl_->d3d11_ctx || !src_texture) {
        return false;
    }

    ID3D11Texture2D* yuv_tex = impl_->use_hdr_shader
                                   ? impl_->hdr_converter.Convert(impl_->d3d11_ctx, src_texture)
                                   : impl_->sdr_converter.Convert(impl_->d3d11_ctx, src_texture);
    if (!yuv_tex) {
        return false;
    }

    mfxFrameSurface1* surf = nullptr;
    ID3D11Texture2D* dst_tex = nullptr;
    mfxStatus sts = MFX_ERR_NONE;

    struct SurfaceReleaser {
        mfxFrameSurface1* s = nullptr;
        ~SurfaceReleaser() {
            if (s && s->FrameInterface && s->FrameInterface->Release) {
                s->FrameInterface->Release(s);
            }
        }
    } releaser{};

    if (!impl_->legacy_mfx_mode) {
        sts = impl_->api.GetSurfaceForEncode(impl_->session, &surf);
        if (sts != MFX_ERR_NONE || !surf || !surf->FrameInterface || !surf->FrameInterface->GetNativeHandle) {
            return false;
        }
        releaser.s = surf;

        mfxHDL native_hdl = nullptr;
        mfxResourceType res_type = MFX_RESOURCE_SYSTEM_SURFACE;
        sts = surf->FrameInterface->GetNativeHandle(surf, &native_hdl, &res_type);
        if (sts != MFX_ERR_NONE || res_type != MFX_RESOURCE_DX11_TEXTURE || !native_hdl) {
            std::cerr << "[QSV] GetNativeHandle returned unexpected resource type=" << static_cast<int>(res_type)
                      << " sts=" << sts << "\n";
            return false;
        }
        dst_tex = static_cast<ID3D11Texture2D*>(native_hdl);
    } else {
        for (size_t i = 0; i < impl_->legacy_pool_surfs.size(); ++i) {
            if (impl_->legacy_pool_surfs[i].Data.Locked == 0) {
                surf = &impl_->legacy_pool_surfs[i];
                dst_tex = impl_->legacy_pool_tex[i].Get();
                break;
            }
        }
        if (!surf || !dst_tex) {
            return false;
        }
    }

    if (!impl_->logged_surface_desc) {
        D3D11_TEXTURE2D_DESC ddesc{};
        dst_tex->GetDesc(&ddesc);
        std::cout << "[QSV] " << (impl_->legacy_mfx_mode ? "Legacy" : "Internal")
                  << " D3D11 encode surface: " << ddesc.Width << "x" << ddesc.Height
                  << " fmt=" << static_cast<int>(ddesc.Format) << " array=" << ddesc.ArraySize << "\n";
        impl_->logged_surface_desc = true;
    }

    D3D11_BOX src_box{};
    src_box.left = 0;
    src_box.top = 0;
    src_box.front = 0;
    src_box.right = cfg_.width;
    src_box.bottom = cfg_.height;
    src_box.back = 1;
    impl_->d3d11_ctx->CopySubresourceRegion(dst_tex, 0, 0, 0, 0, yuv_tex, 0, &src_box);
    impl_->d3d11_ctx->Flush();

    surf->Data.TimeStamp = static_cast<mfxU64>(capture_ts_us);

    mfxEncodeCtrl ctrl{};
    mfxEncodeCtrl* ctrl_ptr = nullptr;
    if (force_idr || pending_idr_) {
        ctrl.FrameType = static_cast<mfxU16>(MFX_FRAMETYPE_I | MFX_FRAMETYPE_REF | MFX_FRAMETYPE_IDR);
        ctrl_ptr = &ctrl;
        pending_idr_ = false;
    }

    mfxBitstream bs{};
    bs.Data = impl_->bs_storage.data();
    bs.MaxLength = static_cast<mfxU32>(impl_->bs_storage.size());
    bs.DataOffset = 0;
    bs.DataLength = 0;

    mfxSyncPoint syncp = nullptr;
    for (int attempt = 0; attempt < 16; ++attempt) {
        sts = impl_->api.EncodeFrameAsync(impl_->session, ctrl_ptr, surf, &bs, &syncp);
        if (sts == MFX_WRN_DEVICE_BUSY) {
            Sleep(1);
            continue;
        }
        if (sts == MFX_ERR_NOT_ENOUGH_BUFFER) {
            impl_->bs_storage.resize(impl_->bs_storage.size() * 2u);
            bs.Data = impl_->bs_storage.data();
            bs.MaxLength = static_cast<mfxU32>(impl_->bs_storage.size());
            bs.DataOffset = 0;
            bs.DataLength = 0;
            continue;
        }
        break;
    }

    if (sts < MFX_ERR_NONE || !syncp) {
        if (sts != MFX_ERR_MORE_DATA) {
            std::cerr << "[QSV] EncodeFrameAsync failed: " << sts << "\n";
        }
        return false;
    }

    sts = impl_->api.SyncOperation(impl_->session, syncp, 1000);
    if (sts != MFX_ERR_NONE || bs.DataLength == 0) {
        return false;
    }

    const uint8_t* start = bs.Data + bs.DataOffset;
    out_frame.annexb_data.assign(start, start + bs.DataLength);
    out_frame.capture_ts_us = capture_ts_us;
    out_frame.is_hdr = cfg_.hdr_10bit;
    out_frame.is_idr = (bs.FrameType & MFX_FRAMETYPE_IDR) != 0;
    return true;
#endif
}

} // namespace nn::win
