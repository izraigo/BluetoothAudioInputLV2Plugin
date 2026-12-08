#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace btai {

struct ReadStatus {
    enum class Kind {
        Ok,
        Disconnected,
        RetryableError,
        FatalError,
    };

    Kind kind{Kind::Ok};
    std::size_t frames{0};
    std::string message;
};

class AudioSource {
public:
    virtual ~AudioSource() = default;

    virtual std::string description() const = 0;
    virtual bool open(uint32_t sample_rate,
                      uint32_t channels,
                      uint32_t period_frames,
                      std::string& error) = 0;
    virtual void close() noexcept = 0;

    // Reads up to max_frames interleaved float32 samples into interleaved_out.
    // Should return periodically (e.g. <= 250ms timeout) with Kind::Ok and frames == 0
    // when paused/idle so the daemon can update heartbeats and handle shutdown signals.
    virtual ReadStatus read_frames(float* interleaved_out, std::size_t max_frames) = 0;
};

} // namespace btai
