#include "video_decoder.hpp"

#include <d3d11.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfobjects.h>
#include <mftransform.h>
#include <codecapi.h>
#include <strmif.h> // ICodecAPI

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

namespace nn::client {
namespace {

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

// A hardware decoder that never asks for input again is wedged, not slow.
constexpr DWORD kNeedInputTimeoutMs = 500;
// Hardware decoders hold a few frames before the first one comes out; once the stream is
// running an output follows each input within a millisecond or two.
constexpr DWORD kHaveOutputTimeoutMs = 200;
constexpr UINT kMaxOutputTypesToTry = 32;
constexpr size_t kMaxFrameBytes = 32 * 1024 * 1024;
// Stand-in picture size for the decoder's input type until the bitstream says otherwise (see
// Impl::Open). Deliberately not a common desktop resolution, so a stream that comes out at this
// size is a sign the real size was never applied.
constexpr UINT kPlaceholderWidth = 1280;
constexpr UINT kPlaceholderHeight = 720;

const char kNoHevcDecoderMessage[] =
    "未找到 HEVC 解码器。请在\"设置 → 应用 → 可选功能 → 添加可选功能\"中安装\"HEVC 视频扩展\"，或安装显卡厂商提供的版本。";
const char kNoAv1DecoderMessage[] =
    "未找到 AV1 解码器。请在\"设置 → 应用 → 可选功能 → 添加可选功能\"中安装\"AV1 视频扩展\"，或升级到 Windows 11。";
// Every Windows ships an H.264 decoder, so a miss here means an unusual system.
const char kNoH264DecoderMessage[] = "未找到 H.264 解码器。请检查系统 Media Foundation 组件是否完整。";

std::string HresultText(HRESULT hr) {
    char text[16];
    std::snprintf(text, sizeof(text), "0x%08lX", static_cast<unsigned long>(hr));
    return std::string("HRESULT ") + text;
}

// Owns the array MFTEnumEx() returns: the activations themselves and the array's memory.
struct ActivateList {
    IMFActivate** items = nullptr;
    UINT32 count = 0;
    ~ActivateList() {
        for (UINT32 i = 0; i < count; ++i) {
            if (items[i]) items[i]->Release();
        }
        CoTaskMemFree(items);
    }
};

// Enumerates the registered decoders for one compressed subtype. For HEVC there is usually
// exactly one, Microsoft's "HEVC Video Extension" decoder: a synchronous MFT that is not flagged
// as hardware by the enumerator but decodes on the GPU once it is handed a Direct3D device.
bool EnumerateDecoders(const GUID& compressed_subtype, ActivateList& out) {
    MFT_REGISTER_TYPE_INFO input{};
    input.guidMajorType = MFMediaType_Video;
    input.guidSubtype = compressed_subtype;
    const UINT32 flags = MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_HARDWARE |
                         MFT_ENUM_FLAG_SORTANDFILTER;
    const HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, flags, &input, nullptr, &out.items, &out.count);
    return SUCCEEDED(hr);
}

enum class OpenResult {
    kFailed, // this decoder cannot be used at all
    kSoftware, // usable in software only
    kHardware, // usable and decoding on the GPU
};

} // namespace

struct VideoDecoder::Impl {
    ComPtr<IMFTransform> transform;
    ComPtr<IMFMediaEventGenerator> events; // asynchronous MFTs only
    ComPtr<IMFDXGIDeviceManager> device_manager;
    ComPtr<ID3D11Device> device; // may be null
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Texture2D> upload_texture; // software path only

    bool asynchronous = false;
    // For an asynchronous MFT, each METransformNeedInput / METransformHaveOutput event is a
    // one-shot permission to call ProcessInput / ProcessOutput once.
    int allowed_inputs = 0;
    int allowed_outputs = 0;
    HRESULT decoder_error = S_OK;
    MFT_OUTPUT_STREAM_INFO output_info{}; // valid only once an output type has been negotiated
    bool output_info_valid = false;
    UINT width = 0; // visible picture size, as reported by the output media type
    UINT height = 0;
    LONGLONG frame_counter = 0;

    // Turns one activated decoder into a ready transform. allow_d3d: hand it the Direct3D device
    // so it decodes on the GPU, if it is capable of that; otherwise it runs in software. Any
    // failure just means "try the next one", so the caller treats kFailed as informational.
    OpenResult Open(IMFActivate* activate, bool allow_d3d, const GUID& compressed_subtype,
                    const char* codec_label, std::string& error) {
        ComPtr<IMFTransform> candidate;
        HRESULT hr = activate->ActivateObject(IID_PPV_ARGS(&candidate));
        if (FAILED(hr)) {
            error = "ActivateObject " + HresultText(hr);
            return OpenResult::kFailed;
        }

        // The capabilities live on the transform itself; the enumeration object does not have them.
        ComPtr<IMFAttributes> attributes;
        UINT32 asynchronous_value = 0;
        UINT32 d3d_capable = 0;
        hr = candidate->GetAttributes(&attributes);
        if (SUCCEEDED(hr) && attributes) {
            attributes->GetUINT32(MF_TRANSFORM_ASYNC, &asynchronous_value);
            if (FAILED(attributes->GetUINT32(MF_SA_D3D11_AWARE, &d3d_capable)) || d3d_capable == 0) {
                attributes->GetUINT32(MF_SA_D3D_AWARE, &d3d_capable);
            }
            // Decoders buffer several frames by default (pipeline/B-frame tuning). Remote
            // streaming needs every input frame out immediately: MF_LOW_LATENCY (async MFTs)
            // plus CODECAPI_AVLowLatencyMode (sync/hardware decoders) turn that buffering off.
            // (Verified OK after the ZakoVDD driver interference was ruled out.)
            attributes->SetUINT32(MF_LOW_LATENCY, TRUE);
        }
        {
            ComPtr<ICodecAPI> codec_api;
            if (SUCCEEDED(candidate.As(&codec_api))) {
                VARIANT low_latency{};
                low_latency.vt = VT_BOOL;
                low_latency.boolVal = VARIANT_TRUE;
                codec_api->SetValue(&CODECAPI_AVLowLatencyMode, &low_latency);
            }
        }
        const bool use_d3d = allow_d3d && d3d_capable != 0 && device != nullptr;

        ComPtr<IMFMediaEventGenerator> event_generator;
        if (asynchronous_value) {
            // An asynchronous MFT refuses everything until it is unlocked, which is done by
            // setting this attribute on it (there is no Unlock method on the transform).
            hr = attributes->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
            if (SUCCEEDED(hr)) hr = candidate.As(&event_generator);
            if (FAILED(hr)) {
                error = "解锁异步解码器 " + HresultText(hr);
                return OpenResult::kFailed;
            }
        }

        ComPtr<IMFDXGIDeviceManager> manager;
        if (use_d3d) {
            UINT reset_token = 0;
            hr = MFCreateDXGIDeviceManager(&reset_token, &manager);
            if (SUCCEEDED(hr)) hr = manager->ResetDevice(device.Get(), reset_token);
            if (SUCCEEDED(hr)) {
                hr = candidate->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(manager.Get()));
            }
            if (FAILED(hr)) {
                // Typical on machines with two GPUs: this decoder sits on the other adapter.
                error = "解码器与显卡设备不兼容 " + HresultText(hr);
                return OpenResult::kFailed;
            }
        }

        ComPtr<IMFMediaType> input_type;
        MFCreateMediaType(&input_type);
        input_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        input_type->SetGUID(MF_MT_SUBTYPE, compressed_subtype); // sequence headers come in the stream
        input_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_MixedInterlaceOrProgressive);
        input_type->SetUINT64(MF_MT_PIXEL_ASPECT_RATIO, (static_cast<UINT64>(1) << 32) | 1);
        input_type->SetUINT32(MF_MT_COMPRESSED, TRUE);
        // The decoder insists on a frame size in the input type before it accepts an output type
        // (MF_E_ATTRIBUTENOTFOUND otherwise), although the real size is only known once it has
        // read the bitstream. So it gets this placeholder now and reports the real size with
        // MF_E_TRANSFORM_STREAM_CHANGE on the first output, which renegotiates the output type.
        input_type->SetUINT64(MF_MT_FRAME_SIZE, (static_cast<UINT64>(kPlaceholderWidth) << 32) | kPlaceholderHeight);
        hr = candidate->SetInputType(0, input_type.Get(), MFT_SET_TYPE_TEST_ONLY);
        if (SUCCEEDED(hr)) hr = candidate->SetInputType(0, input_type.Get(), 0);
        if (FAILED(hr)) {
            error = std::string("解码器不接受 ") + codec_label + " 输入 " + HresultText(hr);
            return OpenResult::kFailed;
        }

        // Tell the decoder a stream is starting. Mandatory for asynchronous MFTs and documented
        // as optional for synchronous ones, but harmless and expected by most.
        candidate->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        if (asynchronous_value) candidate->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

        transform = candidate;
        events = event_generator;
        device_manager = manager;
        asynchronous = asynchronous_value != 0;
        allowed_inputs = 0;
        allowed_outputs = 0;
        decoder_error = S_OK;
        width = 0;
        height = 0;
        frame_counter = 0;
        output_info = MFT_OUTPUT_STREAM_INFO{};
        output_info_valid = false;
        return use_d3d ? OpenResult::kHardware : OpenResult::kSoftware;
    }

    // Drains the event queue of an asynchronous MFT into the permission counters.
    void CollectEvents() {
        if (!events) return;
        for (;;) {
            ComPtr<IMFMediaEvent> event;
            if (FAILED(events->GetEvent(MF_EVENT_FLAG_NO_WAIT, &event))) break; // queue is empty
            MediaEventType type = MEUnknown;
            HRESULT status = S_OK;
            if (FAILED(event->GetType(&type))) continue;
            if (type == METransformNeedInput) {
                ++allowed_inputs;
            } else if (type == METransformHaveOutput) {
                ++allowed_outputs;
            } else if (type == MEError) {
                if (SUCCEEDED(event->GetStatus(&status))) decoder_error = status;
            }
        }
    }

    // Waits until the MFT has granted the requested permission (true) or the time runs out /
    // the MFT reports an error (false). error is only set for a real failure.
    bool WaitForPermission(bool input, DWORD timeout_ms, std::string& error) {
        const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            CollectEvents();
            if (FAILED(decoder_error)) {
                error = "解码器内部错误 " + HresultText(decoder_error);
                return false;
            }
            if ((input ? allowed_inputs : allowed_outputs) > 0) return true;
            if (Clock::now() >= deadline) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    // Picks the NV12 output the decoder offers and records the picture size. Called after every
    // MF_E_TRANSFORM_STREAM_CHANGE, which is also how a resolution change mid-stream shows up.
    bool NegotiateOutput(std::string& error) {
        HRESULT last_hr = MF_E_NO_MORE_TYPES;
        for (UINT i = 0; i < kMaxOutputTypesToTry; ++i) {
            ComPtr<IMFMediaType> type;
            HRESULT hr = transform->GetOutputAvailableType(0, i, &type);
            if (hr == MF_E_NO_MORE_TYPES) break;
            if (FAILED(hr)) {
                last_hr = hr;
                break;
            }
            GUID subtype{};
            if (FAILED(type->GetGUID(MF_MT_SUBTYPE, &subtype)) || subtype != MFVideoFormat_NV12) {
                last_hr = E_FAIL;
                continue;
            }
            hr = transform->SetOutputType(0, type.Get(), 0);
            if (FAILED(hr)) {
                last_hr = hr;
                continue;
            }
            UINT64 frame_size = 0;
            if (FAILED(type->GetUINT64(MF_MT_FRAME_SIZE, &frame_size))) {
                error = "解码器没有报告画面尺寸";
                return false;
            }
            width = static_cast<UINT>(frame_size >> 32);
            height = static_cast<UINT>(frame_size & 0xFFFFFFFFu);
            if (width == 0 || height == 0) {
                error = "解码器报告了无效的画面尺寸";
                return false;
            }
            // Only now is the stream info meaningful. (Microsoft's HEVC decoder faults if it is
            // asked for its output stream info before an output type has been set.)
            output_info_valid = SUCCEEDED(transform->GetOutputStreamInfo(0, &output_info));
            return true;
        }
        error = "解码器没有提供 NV12 输出 " + HresultText(last_hr);
        return false;
    }

    // Hands one access unit to the decoder.
    bool Feed(const uint8_t* annexb, size_t len, bool is_idr, std::string& error) {
        // Microsoft's HEVC decoder refuses input until an output type is in place
        // (MF_E_TRANSFORM_TYPE_NOT_SET), so settle that before the first frame.
        if (!output_info_valid && !NegotiateOutput(error)) return false;
        // Compressed input: the buffer only has to hold this access unit. (The stream info's
        // cbSize is derived from the placeholder frame size and is not a real requirement.)
        const DWORD size = static_cast<DWORD>(len);
        ComPtr<IMFMediaBuffer> buffer;
        HRESULT hr = MFCreateMemoryBuffer(size, &buffer);
        if (FAILED(hr)) {
            error = "无法分配解码输入缓冲 " + HresultText(hr);
            return false;
        }
        BYTE* bytes = nullptr;
        hr = buffer->Lock(&bytes, nullptr, nullptr);
        if (FAILED(hr) || bytes == nullptr) {
            error = "无法写入解码输入缓冲 " + HresultText(hr);
            return false;
        }
        if (size > len) std::memset(bytes + len, 0, size - len);
        std::memcpy(bytes, annexb, len);
        buffer->SetCurrentLength(static_cast<DWORD>(len));
        buffer->Unlock();

        ComPtr<IMFSample> sample;
        MFCreateSample(&sample);
        sample->AddBuffer(buffer.Get());
        // A monotonically increasing timestamp keeps hardware decoders happy.
        sample->SetSampleTime(frame_counter++);
        sample->SetSampleDuration(1);
        sample->SetUINT32(MFSampleExtension_CleanPoint, is_idr ? TRUE : FALSE);

        if (asynchronous) {
            if (!WaitForPermission(true, kNeedInputTimeoutMs, error)) {
                if (error.empty()) error = "解码器不再接受输入";
                return false;
            }
            --allowed_inputs;
        }
        hr = transform->ProcessInput(0, sample.Get(), 0);
        if (hr == MF_E_NOTACCEPTING) {
            // Synchronous decoder with a full output queue: make room by dropping its oldest
            // frame and retry once.
            ComPtr<IMFSample> stale;
            const HRESULT dropped = PullSample(stale, error);
            if (dropped == MF_E_TRANSFORM_STREAM_CHANGE && !NegotiateOutput(error)) return false;
            hr = transform->ProcessInput(0, sample.Get(), 0);
        }
        if (FAILED(hr)) {
            error = "解码器拒绝了这一帧 " + HresultText(hr);
            return false;
        }
        return true;
    }

    // Runs ProcessOutput once. S_OK: *sample holds a frame. Otherwise the MFT's reason.
    HRESULT PullSample(ComPtr<IMFSample>& sample, std::string& error) {
        // The output type has to be in place first (see NegotiateOutput()). Asking again after a
        // stream change is harmless; failing here just leaves output_info_valid false.
        if (!output_info_valid) NegotiateOutput(error);
        const bool provides_samples =
            !output_info_valid || (output_info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;

        // Hardware decoders allocate their own (DirectX-backed) output samples; software decoders
        // want the caller to supply a system-memory one.
        ComPtr<IMFSample> supplied;
        HRESULT hr = S_OK;
        if (!provides_samples) {
            ComPtr<IMFMediaBuffer> buffer;
            hr = MFCreateMemoryBuffer(std::max<DWORD>(output_info.cbSize, 1), &buffer);
            if (FAILED(hr)) {
                error = "无法分配解码输出缓冲 " + HresultText(hr);
                return hr;
            }
            MFCreateSample(&supplied);
            supplied->AddBuffer(buffer.Get());
        }

        MFT_OUTPUT_DATA_BUFFER output{};
        output.dwStreamID = 0;
        output.pSample = supplied.Get();
        DWORD status = 0;
        if (asynchronous) --allowed_outputs;
        hr = transform->ProcessOutput(0, 1, &output, &status);
        if (output.pEvents) output.pEvents->Release();
        if (hr != S_OK) return hr;
        if (output.pSample == supplied.Get()) {
            sample = supplied;
        } else {
            // The MFT handed us a reference of its own; take it over rather than add another.
            sample.Attach(output.pSample);
        }
        return S_OK;
    }

        // Keeps the staging texture at the decoder's current picture size: a host display-mode
        // change resizes the output, and writing into a stale-size texture would go out of
        // bounds.
        bool EnsureUploadTexture(std::string& error) {
            if (upload_texture) {
                D3D11_TEXTURE2D_DESC desc{};
                upload_texture->GetDesc(&desc);
                if (desc.Width == width && desc.Height == height) return true;
                upload_texture = nullptr;
            }
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = width;
            desc.Height = height;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_NV12;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_DECODER;
            HRESULT hr = device->CreateTexture2D(&desc, nullptr, &upload_texture);
            if (FAILED(hr)) {
                error = "无法创建解码输出纹理 " + HresultText(hr);
                return false;
            }
            return true;
        }

        // Copies a system-memory NV12 frame onto a texture. The two planes are gathered into one
        // tightly packed buffer first, which is the layout UpdateSubresource() expects.
        bool UploadSoftwareFrame(IMFMediaBuffer* buffer, ComPtr<ID3D11Texture2D>& texture, std::string& error) {
            if (!device || !context) {
                error = "软件解码需要 Direct3D 11 设备";
                return false;
            }
            if (!EnsureUploadTexture(error)) return false;

        // Row stride and orientation come from the decoder's current output type: Y first, then
        // the interleaved UV plane; a negative stride means the image is stored bottom-up.
        LONG stride = static_cast<LONG>(width);
        ComPtr<IMFMediaType> current;
        if (SUCCEEDED(transform->GetOutputCurrentType(0, &current)) && current) {
            UINT32 reported = 0;
            if (SUCCEEDED(current->GetUINT32(MF_MT_DEFAULT_STRIDE, &reported))) stride = static_cast<LONG>(reported);
        }
        const size_t source_pitch = static_cast<size_t>(stride < 0 ? -static_cast<LONG64>(stride) : stride);
        const size_t y_plane_bytes = source_pitch * height;

        BYTE* data = nullptr;
        DWORD length = 0;
        HRESULT hr = buffer->Lock(&data, nullptr, &length);
        if (FAILED(hr) || data == nullptr) {
            error = "无法读取解码输出 " + HresultText(hr);
            return false;
        }
        if (length < y_plane_bytes + source_pitch * (height / 2)) {
            buffer->Unlock();
            error = "解码输出缓冲过小";
            return false;
        }

        const size_t row_pitch = (static_cast<size_t>(width) + 63u) & ~size_t(63u);
        std::vector<uint8_t> packed(row_pitch * height + row_pitch * (height / 2));
        const size_t copy_bytes = width; // a UV row is width/2 pairs = width bytes
        const auto source_row = [&](size_t plane_offset, UINT row, UINT rows) {
            const size_t stored_row = stride >= 0 ? row : (rows - 1 - row);
            return data + plane_offset + stored_row * source_pitch;
        };
        for (UINT row = 0; row < height; ++row) {
            std::memcpy(packed.data() + row * row_pitch, source_row(0, row, height), copy_bytes);
        }
        for (UINT row = 0; row < height / 2; ++row) {
            std::memcpy(packed.data() + row_pitch * height + row * row_pitch,
                        source_row(y_plane_bytes, row, height / 2), copy_bytes);
        }
        buffer->Unlock();

        context->UpdateSubresource(upload_texture.Get(), 0, nullptr, packed.data(), static_cast<UINT>(row_pitch), 0);
        texture = upload_texture;
        return true;
    }

    // Makes the output sample available as a Direct3D texture.
    bool MakeTexture(IMFSample* sample, ComPtr<ID3D11Texture2D>& texture, std::string& error) {
        ComPtr<IMFMediaBuffer> buffer;
        HRESULT hr = sample->ConvertToContiguousBuffer(&buffer);
        if (FAILED(hr)) {
            error = "无法读取解码输出 " + HresultText(hr);
            return false;
        }
        ComPtr<IMFDXGIBuffer> dxgi_buffer;
        if (SUCCEEDED(buffer.As(&dxgi_buffer))) {
            hr = dxgi_buffer->GetResource(IID_PPV_ARGS(&texture));
            if (FAILED(hr) || !texture) {
                error = "解码器没有返回纹理 " + HresultText(hr);
                return false;
            }
            return true;
        }
        return UploadSoftwareFrame(buffer.Get(), texture, error);
    }
};

VideoDecoder::VideoDecoder() = default;

VideoDecoder::~VideoDecoder() {
    Shutdown();
}

bool VideoDecoder::Initialize(ID3D11Device* device, std::string& out_error, nn::proto::CodecType codec) {
    Shutdown();
    out_error.clear();
    device_ = device;
    codec_ = codec;

    const GUID compressed_subtype = codec == nn::proto::CodecType::H264 ? MFVideoFormat_H264
                                    : codec == nn::proto::CodecType::Av1 ? MFVideoFormat_AV1
                                                                        : MFVideoFormat_HEVC;
    const char* codec_label = codec == nn::proto::CodecType::H264 ? "H.264"
                              : codec == nn::proto::CodecType::Av1 ? "AV1"
                                                                  : "HEVC";

    // Media Foundation objects are COM objects, so both COM and Media Foundation must be started
    // on this thread first. Both calls are reference counted, so it does not matter whether the
    // caller has already done it; Shutdown() balances whatever is started here.
    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    com_initialized_ = SUCCEEDED(com_hr);
    const HRESULT mf_hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    mf_started_ = SUCCEEDED(mf_hr);
    if (FAILED(com_hr) && com_hr != RPC_E_CHANGED_MODE) {
        out_error = "无法初始化解码子系统（COM）" + HresultText(com_hr);
        Shutdown();
        return false;
    }
    if (!mf_started_) {
        out_error = "无法初始化解码子系统（Media Foundation）" + HresultText(mf_hr);
        Shutdown();
        return false;
    }

    // Every registered decoder gets a chance, GPU decoding preferred: take the first one that
    // works on the device, or else remember the first that works in software as a fallback.
    bool any_found = false;
    std::string last_error;
    std::unique_ptr<Impl> software_fallback;
    ActivateList list;
    if (EnumerateDecoders(compressed_subtype, list)) {
        any_found = list.count > 0;
        for (UINT32 i = 0; i < list.count && hardware_ == false; ++i) {
            if (!list.items[i]) continue;
            for (int allow_d3d = device ? 1 : 0; allow_d3d >= 0; --allow_d3d) {
                auto attempt = std::make_unique<Impl>();
                if (device) {
                    attempt->device = device;
                    device->GetImmediateContext(&attempt->context);
                }
                last_error.clear();
                const OpenResult result = attempt->Open(list.items[i], allow_d3d != 0, compressed_subtype,
                                                        codec_label, last_error);
                if (result == OpenResult::kFailed) continue;
                if (result == OpenResult::kHardware) {
                    hardware_ = true;
                    impl_ = std::move(attempt);
                    break;
                }
                if (!software_fallback) software_fallback = std::move(attempt);
                break;
            }
        }
    }
    if (hardware_) return true;
    if (software_fallback) {
        hardware_ = false;
        impl_ = std::move(software_fallback);
        return true;
    }
    if (any_found) {
        out_error = std::string("无法初始化 ") + codec_label + " 解码器：" + last_error;
    } else {
        out_error = codec == nn::proto::CodecType::Av1      ? kNoAv1DecoderMessage
                    : codec == nn::proto::CodecType::H264 ? kNoH264DecoderMessage
                                                          : kNoHevcDecoderMessage;
    }
    return false;
}

bool VideoDecoder::EnsureCodec(nn::proto::CodecType codec, std::string& out_error) {
    if (codec == codec_ && impl_) return true;
    if (!device_) {
        out_error = "解码器尚未初始化，无法切换编码格式";
        return false;
    }
    // Shutdown() tears down COM/MF too; Initialize() starts them again on this same thread.
    return Initialize(device_.Get(), out_error, codec);
}

DecodeStatus VideoDecoder::Submit(const uint8_t* annexb, size_t len, bool is_idr,
                                  ComPtr<ID3D11Texture2D>& out_nv12, UINT& out_width, UINT& out_height,
                                  double& out_decode_ms, std::string& out_error) {
    out_nv12 = nullptr;
    out_width = 0;
    out_height = 0;
    out_decode_ms = 0.0;
    out_error.clear();
    if (!impl_) {
        out_error = "解码器尚未初始化";
        return DecodeStatus::kError;
    }
    if (!annexb || len == 0 || len > kMaxFrameBytes) {
        out_error = "无效的视频帧数据";
        return DecodeStatus::kError;
    }

    const Clock::time_point started = Clock::now();
    Impl& impl = *impl_;
    if (!impl.Feed(annexb, len, is_idr, out_error)) return DecodeStatus::kError;

    // An asynchronous decoder announces every output with an event. None within the grace
    // period simply means the pipeline has not produced a frame for this input yet.
    if (impl.asynchronous && !impl.WaitForPermission(false, kHaveOutputTimeoutMs, out_error)) {
        return out_error.empty() ? DecodeStatus::kNeedMoreInput : DecodeStatus::kError;
    }

    for (int attempt = 0; attempt < 4; ++attempt) {
        ComPtr<IMFSample> sample;
        const HRESULT hr = impl.PullSample(sample, out_error);
        if (hr == S_OK) {
            if (!impl.MakeTexture(sample.Get(), out_nv12, out_error)) return DecodeStatus::kError;
            out_width = impl.width;
            out_height = impl.height;
            out_decode_ms = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
            return DecodeStatus::kGotFrame;
        }
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return DecodeStatus::kNeedMoreInput;
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            // The decoder names its real output type only now (and again whenever the
            // picture size changes); accept it and ask once more.
            if (!impl.NegotiateOutput(out_error)) return DecodeStatus::kError;
            continue;
        }
        if (out_error.empty()) out_error = "解码器输出失败 " + HresultText(hr);
        return DecodeStatus::kError;
    }
    out_error = "解码器输出类型协商失败";
    return DecodeStatus::kError;
}

void VideoDecoder::Shutdown() {
    if (impl_ && impl_->transform) {
        // Drop whatever frames the decoder still holds so it can reclaim its surfaces.
        impl_->transform->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    }
    impl_.reset();
    hardware_ = false;
    // Every COM object is gone by now, so the subsystems can be shut down in reverse order.
    // Call Initialize() and Shutdown() (or the destructor) on the same thread.
    if (mf_started_) {
        MFShutdown();
        mf_started_ = false;
    }
    if (com_initialized_) {
        CoUninitialize();
        com_initialized_ = false;
    }
}

} // namespace nn::client
