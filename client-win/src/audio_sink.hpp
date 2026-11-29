#pragma once

#include <cstdint>
#include <string>

#include "audio_jitter.hpp"

namespace nn::client {

// Plays the stream's audio on the default output device: shared-mode, event-driven WASAPI at
// 48 kHz / stereo / PCM16 — exactly what the host sends, so nothing is transcoded. A jitter
// buffer inside smooths out the 5 ms network packets. Audio that is missing (network stall)
// plays as silence instead of crackle.
class AudioSink {
public:
    AudioSink() = default;
    ~AudioSink(); // Stop()

    AudioSink(const AudioSink&) = delete;
    AudioSink& operator=(const AudioSink&) = delete;

    // out_error carries Chinese text ready to show to the user when starting fails (typically:
    // no output device). Starting again while already running is a no-op.
    bool Start(std::string& out_error);
    // Network thread.
    void Submit(const int16_t* pcm, size_t frames);
    void Stop();

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace nn::client
