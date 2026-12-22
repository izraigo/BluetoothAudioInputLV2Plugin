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

enum class WaitResult {
    NotSupported, // Source does not support event-driven waiting; caller should sleep reconnect_ms
    StillWaiting, // Passively waited up to timeout_ms; no device yet, keep waiting without calling open()
    ReadyToRetry, // Device event arrived (or periodic safety check); caller should call open() now
};

class AudioSource {
public:
    virtual ~AudioSource() = default;

    virtual std::string description() const = 0;
    virtual uint32_t active_sample_rate() const noexcept = 0;
    virtual uint32_t active_period_frames() const noexcept = 0;
    virtual bool open(uint32_t sample_rate,
                      uint32_t channels,
                      uint32_t period_frames,
                      std::string& error) = 0;
    virtual void close() noexcept = 0;

    // Optional passive event-driven wait while no device is available.
    virtual WaitResult wait_for_available(uint32_t timeout_ms) {
        (void)timeout_ms;
        return WaitResult::NotSupported;
    }

    // Reads up to max_frames interleaved float32 samples into interleaved_out.
    // Should return periodically (e.g. <= 250ms timeout) with Kind::Ok and frames == 0
    // when paused/idle so the daemon can update heartbeats and handle shutdown signals.
    virtual ReadStatus read_frames(float* interleaved_out, std::size_t max_frames) = 0;
};

} // namespace btai
