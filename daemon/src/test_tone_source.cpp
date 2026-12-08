#include "test_tone_source.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <sstream>
#include <thread>

namespace btai {

TestToneSource::TestToneSource(double freq_hz, float gain)
    : freq_left_hz_(freq_hz),
      freq_right_hz_(freq_hz * 1.2599210498948732), // +4 semitones so L/R are distinguishable
      gain_(std::clamp(gain, 0.0f, 1.0f)) {}

std::string TestToneSource::description() const {
    std::ostringstream oss;
    oss << "test-tone (L=" << freq_left_hz_ << " Hz, R=" << freq_right_hz_
        << " Hz, gain=" << gain_ << ")";
    return oss.str();
}

bool TestToneSource::open(uint32_t sample_rate,
                          uint32_t channels,
                          uint32_t period_frames,
                          std::string& error) {
    if (sample_rate == 0 || channels == 0 || period_frames == 0) {
        error = "Invalid audio parameters for TestToneSource";
        return false;
    }
    sample_rate_ = sample_rate;
    channels_ = channels;
    period_frames_ = period_frames;
    phase_left_ = 0.0;
    phase_right_ = 0.0;
    next_wakeup_ = std::chrono::steady_clock::now();
    opened_ = true;
    return true;
}

void TestToneSource::close() noexcept {
    opened_ = false;
}

ReadStatus TestToneSource::read_frames(float* interleaved_out, std::size_t max_frames) {
    if (!opened_) {
        return {ReadStatus::Kind::Disconnected, 0, "TestToneSource not open"};
    }

    const std::size_t frames = std::min<std::size_t>(max_frames, period_frames_);
    const auto block_duration = std::chrono::nanoseconds(
        static_cast<int64_t>((static_cast<double>(frames) / static_cast<double>(sample_rate_)) * 1e9));

    next_wakeup_ += block_duration;
    const auto now = std::chrono::steady_clock::now();
    if (next_wakeup_ > now) {
        std::this_thread::sleep_until(next_wakeup_);
    } else if (now - next_wakeup_ > std::chrono::milliseconds(200)) {
        // Re-anchor if the process was paused/suspended for a while.
        next_wakeup_ = now;
    }

    constexpr double kTwoPi = 2.0 * std::numbers::pi_v<double>;
    const double inc_l = kTwoPi * freq_left_hz_ / static_cast<double>(sample_rate_);
    const double inc_r = kTwoPi * freq_right_hz_ / static_cast<double>(sample_rate_);

    for (std::size_t i = 0; i < frames; ++i) {
        const float sample_l = gain_ * static_cast<float>(std::sin(phase_left_));
        const float sample_r = gain_ * static_cast<float>(std::sin(phase_right_));

        for (uint32_t ch = 0; ch < channels_; ++ch) {
            interleaved_out[i * channels_ + ch] = (ch == 0) ? sample_l : sample_r;
        }

        phase_left_ += inc_l;
        if (phase_left_ >= kTwoPi) {
            phase_left_ -= kTwoPi;
        }
        phase_right_ += inc_r;
        if (phase_right_ >= kTwoPi) {
            phase_right_ -= kTwoPi;
        }
    }

    return {ReadStatus::Kind::Ok, frames, {}};
}

} // namespace btai
