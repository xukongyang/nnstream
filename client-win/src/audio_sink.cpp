#include "audio_sink.hpp"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <chrono>
#include <cstring>
#include <thread>

namespace nn::client {
namespace {

using Microsoft::WRL::ComPtr;

constexpr int kSampleRate = 48000;
constexpr int kChannels = 2;
constexpr REFERENCE_TIME kBufferDuration = 20 * 10000i64; // 20 ms of device-side buffering

std::string HresultText(HRESULT hr) {
    char text[16];
    std::snprintf(text, sizeof(text), "0x%08lX", static_cast<unsigned long>(hr));
    return std::string("HRESULT ") + text;
}

} // namespace

struct AudioSink::Impl {
    JitterBuffer jitter;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> render;
    HANDLE event = nullptr;
    std::thread render_thread;
    std::atomic<bool> running{false};
    UINT32 frame_size_samples = 0; // one frame = kChannels int16 samples

    void RenderLoop() {
        // COM for this thread; the sink may outlive whoever called Start().
        HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool com_here = SUCCEEDED(com_hr) || com_hr == RPC_E_CHANGED_MODE;
        client->Start();
        while (running.load()) {
            if (WaitForSingleObject(event, 250) != WAIT_OBJECT_0) continue;
            UINT32 padding = 0;
            if (FAILED(client->GetCurrentPadding(&padding))) break;
            UINT32 want = kBufferSamplesTotal > padding ? kBufferSamplesTotal - padding : 0;
            while (want > 0 && running.load()) {
                BYTE* dst = nullptr;
                if (FAILED(render->GetBuffer(want, &dst))) return;
                const size_t got = jitter.Read(reinterpret_cast<int16_t*>(dst), want);
                if (got < want) {
                    // Silence rather than stale bytes: the device buffer must stay full-length.
                    std::memset(dst + got * frame_size_samples * sizeof(int16_t), 0,
                                (want - got) * frame_size_samples * sizeof(int16_t));
                }
                render->ReleaseBuffer(want, 0);
                want = 0;
            }
        }
        client->Stop();
        if (com_here) CoUninitialize();
    }

    static constexpr UINT32 kBufferSamplesTotal = kSampleRate / 50; // 20 ms worth of frames
};

AudioSink::~AudioSink() {
    Stop();
}

bool AudioSink::Start(std::string& out_error) {
    if (impl_) return true;
    out_error.clear();

    auto impl = std::make_unique<Impl>();
    CoInitializeEx(nullptr, COINIT_MULTITHREADED); // the render thread runs after this scope ends
    impl->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!impl->event) {
        out_error = "无法创建音频事件 " + HresultText(GetLastError());
        return false;
    }

    ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (SUCCEEDED(hr)) {
        ComPtr<IMMDevice> device;
        hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
        if (SUCCEEDED(hr)) hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                                 reinterpret_cast<void**>(impl->client.GetAddressOf()));
    }
    if (SUCCEEDED(hr)) {
        WAVEFORMATEX format{};
        format.wFormatTag = WAVE_FORMAT_PCM;
        format.nChannels = kChannels;
        format.nSamplesPerSec = kSampleRate;
        format.wBitsPerSample = 16;
        format.nBlockAlign = static_cast<WORD>(kChannels * 2);
        format.nAvgBytesPerSec = kSampleRate * format.nBlockAlign;
        hr = impl->client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, kBufferDuration, 0,
                                      &format, nullptr);
    }
    if (SUCCEEDED(hr)) hr = impl->client->SetEventHandle(impl->event);
    if (SUCCEEDED(hr)) hr = impl->client->GetService(IID_PPV_ARGS(&impl->render));
    if (SUCCEEDED(hr)) {
        impl->frame_size_samples = kChannels;
        impl->running = true;
        impl_ = impl.release();
        impl_->render_thread = std::thread([impl = impl_] { impl->RenderLoop(); });
        return true;
    }
    out_error = "无法启动音频播放 " + HresultText(hr);
    CloseHandle(impl->event);
    return false;
}

void AudioSink::Submit(const int16_t* pcm, size_t frames) {
    if (!impl_) return;
    impl_->jitter.Push(pcm, frames);
}

void AudioSink::Stop() {
    if (!impl_) return;
    Impl* impl = impl_;
    impl_ = nullptr;
    impl->running = false;
    if (impl->event) SetEvent(impl->event); // wake the render loop so it sees running == false
    if (impl->render_thread.joinable()) {
        if (impl->render_thread.get_id() == std::this_thread::get_id()) {
            impl->render_thread.detach();
        } else {
            impl->render_thread.join();
        }
    }
    if (impl->event) CloseHandle(impl->event);
    delete impl;
}

} // namespace nn::client
