#pragma once

#include "audio_source.hpp"

#include <chrono>

namespace btai {

// Cross-platform real-time-paced stereo sine wave generator for testing the
// SHM ring buffer and LV2 plugin without an active Bluetooth device.
class TestToneSource final : public AudioSource {
public:
    TestToneSource(double freq_hz, float gain);

    std::string description() const override;
    uint32_t active_sample_rate() const noexcept override { return sample_rate_; }
    uint32_t active_period_frames() const noexcept override { return period_frames_; }
    bool open(uint32_t sample_rate,
              uint32_t channels,
              uint32_t period_frames,
              std::string& error) override;
    void close() noexcept override;
    ReadStatus read_frames(float* interleaved_out, std::size_t max_frames) override;

private:
    double freq_left_hz_{440.0};
    double freq_right_hz_{554.3652619537442}; // C#5 (major third above A4)
    float gain_{0.25f};

    uint32_t sample_rate_{48000};
    uint32_t channels_{2};
    uint32_t period_frames_{256};

    double phase_left_{0.0};
    double phase_right_{0.0};
    bool opened_{false};
    std::chrono::steady_clock::time_point next_wakeup_{};
};

} // namespace btai
