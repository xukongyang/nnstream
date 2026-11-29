#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>

namespace nn::client {

// Holds 48 kHz stereo PCM16 audio for a few tens of milliseconds so that network jitter stays
// inaudible: playback waits until `target_frames` have accumulated, then drains continuously;
// when the buffer runs dry it re-arms instead of playing crackling gaps. Overflow (the network
// arriving faster than playback) drops the oldest frames, which costs a click but never latency
// growth. Thread-safe.
class JitterBuffer {
public:
    explicit JitterBuffer(size_t target_frames = 1440, size_t max_frames = 9600) // 30 ms / 200 ms
        : target_frames_(target_frames), max_frames_(max_frames) {}

    void Push(const int16_t* stereo_interleaved, size_t frames) {
        std::lock_guard<std::mutex> lock(mutex_);
        const size_t samples = frames * 2;
        samples_.insert(samples_.end(), stereo_interleaved, stereo_interleaved + samples);
        const size_t cap = max_frames_ * 2;
        if (samples_.size() > cap) {
            const size_t excess = samples_.size() - cap;
            samples_.erase(samples_.begin(), samples_.begin() + static_cast<ptrdiff_t>(excess));
        }
    }

    // Starts only after the gate has been reached (fresh buffer or after a full drain); once
    // playing, returns min(frames_wanted, buffered).
    size_t Read(int16_t* out, size_t frames_wanted) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!playing_) {
            if (samples_.size() < target_frames_ * 2) return 0;
            playing_ = true;
        }
        const size_t samples = std::min(frames_wanted * 2, samples_.size());
        std::copy_n(samples_.begin(), samples, out);
        samples_.erase(samples_.begin(), samples_.begin() + static_cast<ptrdiff_t>(samples));
        if (samples_.empty()) playing_ = false; // drained: re-arm the gate
        return samples / 2;
    }

    void Reset() {
        std::lock_guard<std::mutex> lock(mutex_);
        samples_.clear();
        playing_ = false;
    }

    size_t buffered_frames() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return samples_.size() / 2;
    }

private:
    mutable std::mutex mutex_;
    std::deque<int16_t> samples_; // interleaved stereo
    size_t target_frames_;
    size_t max_frames_;
    bool playing_ = false;
};

} // namespace nn::client
