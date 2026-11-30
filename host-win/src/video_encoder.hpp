#pragma once

#include "nnstream/protocol.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <d3d11.h>

namespace nn::win {

struct EncoderConfig {
    uint32_t width = 3840;
    uint32_t height = 2160;
    uint32_t fps = 120;
    uint32_t bitrate_kbps = 200000;
    DXGI_FORMAT input_format = DXGI_FORMAT_B8G8R8A8_UNORM;
    bool hdr_10bit = false;
    uint8_t intra_refresh_frames = 30;
    // The wire codec the client asked for. HDR remains HEVC-only; AV1 and H.264 always encode
    // 8-bit SDR regardless of this flag.
    nn::proto::CodecType codec = nn::proto::CodecType::Hevc8Bit;
};

struct EncodedFrame {
    std::vector<uint8_t> annexb_data;
    bool is_idr = false;
    bool is_hdr = false;
    uint64_t capture_ts_us = 0;
};

// Vendor-neutral D3D11 zero-copy hardware video encoder interface.
// Implemented by AMD AMF (amf_encoder.cpp), Intel OneVPL QSV (qsv_encoder.cpp),
// and NVIDIA NVENC (nvenc_encoder.cpp).
class IVideoEncoder {
public:
    virtual ~IVideoEncoder() = default;

    virtual bool Initialize(ID3D11Device* d3d11_device, const EncoderConfig& cfg, std::string& out_error) = 0;
    virtual void Shutdown() = 0;

    virtual bool EncodeTexture(ID3D11Texture2D* src_texture,
                               uint64_t capture_ts_us,
                               bool force_idr,
                               EncodedFrame& out_frame) = 0;

    virtual void UpdateBitrate(uint32_t bitrate_kbps) = 0;
    virtual void RequestIdr() = 0;
    virtual bool IsHdr10() const = 0;
    virtual const char* BackendName() const = 0;
};

// Selects the appropriate native hardware encoder backend for the given D3D11 device
// based on DXGI adapter VendorId (0x1002 AMD -> AMF, 0x8086 Intel -> QSV, 0x10DE NVIDIA -> NVENC).
std::unique_ptr<IVideoEncoder> CreateVideoEncoderForDevice(ID3D11Device* d3d11_device, std::string& out_error);

} // namespace nn::win
