#pragma once

#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include "nnstream/protocol.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace nn::client {

enum class DecodeStatus {
    kNeedMoreInput, // accepted, but no frame is ready yet (decoders buffer a few frames)
    kGotFrame,
    kError,
};

// H.264 / HEVC / AV1 (Annex B or bare OBU) decoder built on a Media Foundation transform.
// Prefers a hardware decoder on the given Direct3D 11 device and falls back to a software
// decoder; both yield NV12 textures on that device, so the renderer never needs to know which
// one is in use.
//
// Not thread-safe: use it from one thread only (the video thread). Initialize() and Shutdown()
// (or the destructor) must run on that same thread, because COM is initialised per thread.
class VideoDecoder {
public:
    // Defined out of line: the default constructor still has to destroy the (incomplete here)
    // Impl member if construction fails part-way.
    VideoDecoder();
    ~VideoDecoder();

    VideoDecoder(const VideoDecoder&) = delete;
    VideoDecoder& operator=(const VideoDecoder&) = delete;

    // device: where decoded frames live and where a hardware decoder is looked for. May be
    // null to allow the software decoder only — but then Submit() can never produce a frame,
    // because a frame is returned as a Direct3D texture. Fails when no decoder for the codec
    // exists at all (e.g. the "HEVC Video Extensions" / "AV1 Video Extensions" package is not
    // installed); out_error is Chinese text that is ready to show to the user. H.264 always
    // resolves: every Windows ships an H.264 decoder.
    bool Initialize(ID3D11Device* device, std::string& out_error,
                    nn::proto::CodecType codec = nn::proto::CodecType::Hevc8Bit);

    // Rebuilds the decoder when the stream's codec differs from what it was built for (the
    // host re-initialises its pipeline after an UpdateConfig that changes the codec). Cheap
    // no-op while the codec matches; keeps the device. Returns false when the new codec has no
    // usable decoder on this machine.
    bool EnsureCodec(nn::proto::CodecType codec, std::string& out_error);

    // Submits one access unit and returns the frame it produced, if any. Decoders pipeline
    // their work: the first frames come back as kNeedMoreInput until the pipeline fills, and a
    // kGotFrame usually corresponds to an access unit submitted earlier. out_nv12 / out_width /
    // out_height / out_decode_ms are only set for kGotFrame; the texture may be padded to an
    // alignment, so use out_width and out_height for the visible picture.
    DecodeStatus Submit(const uint8_t* annexb, size_t len, bool is_idr,
                        Microsoft::WRL::ComPtr<ID3D11Texture2D>& out_nv12, UINT& out_width, UINT& out_height,
                        double& out_decode_ms, std::string& out_error);

    bool is_hardware() const { return hardware_; }

    // Releases the decoder. Initialize() may be called again afterwards.
    void Shutdown();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    Microsoft::WRL::ComPtr<ID3D11Device> device_; // remembered so EnsureCodec() can rebuild
    nn::proto::CodecType codec_ = nn::proto::CodecType::Hevc8Bit;
    bool hardware_ = false;
    bool com_initialized_ = false; // COM started by Initialize(), released by Shutdown()
    bool mf_started_ = false; // Media Foundation started by Initialize(), released by Shutdown()
};

} // namespace nn::client
