#pragma once

#include "btai/shm_ring_buffer.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace btai {

// Real-time safe (lock-free, zero-allocation) Bluetooth audio reader & mixer engine.
// Designed to run inside an LV2 audio callback (`run()`):
//   - Passes stereo guitar input through 1:1 (safe for in-place buffers)
//   - Pulls stereo float32 audio from ShmRingBuffer in batches (minimal atomic traffic)
//   - Compensates clock drift automatically using a PI-controlled cubic Hermite resampler
//     (clamped to +/-0.15% around nominal ratio, completely inaudible)
//   - Smooths BT Level gain (~10 ms 1-pole) and applies ~5 ms fade-in/fade-out on pauses,
//     underruns, disconnects, or epoch restarts to eliminate clicks/pops.
class BtAudioEngine {
public:
    static constexpr float kMinLevelDb = -40.0f; // Treated as -INF (exact 0.0)
    static constexpr float kMaxLevelDb = 12.0f;

    explicit BtAudioEngine(double host_sample_rate = 48000.0) noexcept {
        set_host_sample_rate(host_sample_rate);
        reset();
    }

    void set_host_sample_rate(double host_sample_rate) noexcept {
        host_rate_ = (host_sample_rate > 1000.0) ? host_sample_rate : 48000.0;
        // ~5 ms linear fade envelope for click-free start/stop/underrun
        env_step_ = static_cast<float>(1.0 / std::max(1.0, 0.005 * host_rate_));
        // ~10 ms 1-pole exponential smoothing for BT Level knob (zipper-free)
        gain_coeff_ = static_cast<float>(1.0 - std::exp(-1.0 / std::max(1.0, 0.010 * host_rate_)));
    }

    void reset() noexcept {
        state_ = State::Idle;
        env_ = 0.0f;
        gain_initialized_ = false;
        last_l_ = 0.0f;
        last_r_ = 0.0f;
        stage_read_pos_ = 0;
        stage_count_ = 0;
        hist_l_.fill(0.0f);
        hist_r_.fill(0.0f);
        hist_primed_ = false;
        frac_ = 0.0;
        filtered_err_ = 0.0;
        drift_integral_ = 0.0;
        last_epoch_ = 0;
        resync_needed_ = true;
    }

    // Call from LV2 activate() (non-RT) or when first attaching to a live SHM ring.
    void sync_on_activate(ShmRingBuffer& ring) noexcept {
        reset();
        if (ring.is_open()) {
            const double src_rate = static_cast<double>(ring.sample_rate());
            const std::size_t target = target_fill_frames(src_rate, ring.capacity_frames());
            ring.skip_to_latest(target);
            last_epoch_ = ring.header()->producer_epoch.load(std::memory_order_acquire);
            resync_needed_ = false;
        }
    }

    static float db_to_linear(float db) noexcept {
        if (db <= kMinLevelDb) {
            return 0.0f;
        }
        const float clamped = std::min(db, kMaxLevelDb);
        return std::pow(10.0f, clamped / 20.0f);
    }

    // Processes one audio block of `n_samples` stereo frames.
    // `in_l`/`in_r` may alias `out_l`/`out_r` (in-place safe).
    // `in_l`/`in_r` may also be nullptr (treated as silence).
    void process(ShmRingBuffer* ring,
                 const float* in_l,
                 const float* in_r,
                 float* out_l,
                 float* out_r,
                 uint32_t n_samples,
                 float bt_level_db,
                 uint64_t now_ns = 0) noexcept {
        if (n_samples == 0) {
            return;
        }

        const float target_gain = db_to_linear(bt_level_db);
        if (!gain_initialized_) {
            current_gain_ = target_gain;
            gain_initialized_ = true;
        }

        // If SHM is not attached yet (or incompatible channel count), cleanly fade out and pass through.
        if (ring == nullptr || !ring->is_open() || ring->channels() != 2u) {
            if (state_ == State::Playing) {
                state_ = State::FadingOut;
            }
            render_passthrough_or_fadeout(in_l, in_r, out_l, out_r, n_samples, target_gain);
            return;
        }

        const auto* hdr = ring->header();
        const double src_rate = static_cast<double>(ring->sample_rate());
        const std::size_t target_fill = target_fill_frames(src_rate, hdr->capacity_frames);
        const std::size_t max_fill = max_fill_frames(src_rate, hdr->capacity_frames);

        const uint64_t epoch = hdr->producer_epoch.load(std::memory_order_acquire);
        if (resync_needed_ || epoch != last_epoch_) {
            last_epoch_ = epoch;
            resync_needed_ = false;
            clear_local_staging();
            ring->skip_to_latest(target_fill);
            if (state_ == State::Playing) {
                state_ = State::FadingOut;
            }
        }

        const ProducerState pstate = ring->producer_state();
        const uint64_t hb_ns = hdr->producer_heartbeat_ns.load(std::memory_order_acquire);
        const uint64_t current_ns = (now_ns != 0) ? now_ns : monotonic_time_ns();
        // Heartbeat is updated at least every ~200 ms by bt-audio-daemon; allow 1.5 s margin.
        constexpr uint64_t kHeartbeatTimeoutNs = 1'500'000'000ull;
        const bool heartbeat_alive = (hb_ns != 0) &&
                                     (current_ns <= hb_ns || (current_ns - hb_ns) < kHeartbeatTimeoutNs);
        const bool producer_healthy = (pstate == ProducerState::Streaming) && heartbeat_alive;

        ring->touch_consumer_heartbeat();

        // Check total buffered frames (SHM + our small local staging cache).
        std::size_t total_buffered = ring->readable_frames() + staged_frames();

        // If latency accumulated too far (e.g. host paused or extreme burst), fast-forward cleanly.
        if (total_buffered > max_fill) {
            clear_local_staging();
            ring->skip_to_latest(target_fill);
            total_buffered = ring->readable_frames();
            filtered_err_ = 0.0;
            if (state_ == State::Playing) {
                state_ = State::FadingOut;
            }
        }

        if (!producer_healthy && total_buffered == 0) {
            if (state_ == State::Playing) {
                state_ = State::FadingOut;
            }
        }

        // State transitions at block start.
        if (state_ == State::Idle) {
            if (producer_healthy && total_buffered >= target_fill) {
                if (prime_history(*ring)) {
                    state_ = State::Playing;
                    filtered_err_ = 0.0;
                    // Keep learned drift_integral_ across short pauses so lock re-acquires faster.
                }
            } else {
                // Nothing to play yet: pure passthrough.
                render_passthrough_or_fadeout(in_l, in_r, out_l, out_r, n_samples, target_gain);
                return;
            }
        }

        if (state_ == State::FadingOut) {
            render_passthrough_or_fadeout(in_l, in_r, out_l, out_r, n_samples, target_gain);
            return;
        }

        // --- State::Playing ---
        // Compute adaptive resampling step (nominal ratio + tiny PI drift correction).
        const double nominal_ratio = src_rate / host_rate_;
        const double step = compute_adaptive_step(nominal_ratio, total_buffered, target_fill, n_samples);

        for (uint32_t i = 0; i < n_samples; ++i) {
            current_gain_ += gain_coeff_ * (target_gain - current_gain_);

            const float dry_l = (in_l != nullptr) ? in_l[i] : 0.0f;
            const float dry_r = (in_r != nullptr) ? in_r[i] : 0.0f;

            if (state_ == State::Playing) {
                bool ok = true;
                while (frac_ >= 1.0) {
                    float nl = 0.0f;
                    float nr = 0.0f;
                    if (!pop_frame(*ring, nl, nr)) {
                        ok = false;
                        break;
                    }
                    push_history(nl, nr);
                    frac_ -= 1.0;
                }

                if (!ok) {
                    // Underrun mid-block: immediately switch to smooth fade-out from last sample.
                    state_ = State::FadingOut;
                    clear_local_staging();
                } else {
                    const float t = static_cast<float>(frac_);
                    const float bt_l = cubic_hermite(hist_l_[0], hist_l_[1], hist_l_[2], hist_l_[3], t);
                    const float bt_r = cubic_hermite(hist_r_[0], hist_r_[1], hist_r_[2], hist_r_[3], t);
                    frac_ += step;

                    env_ = std::min(1.0f, env_ + env_step_);
                    last_l_ = bt_l;
                    last_r_ = bt_r;

                    const float wet_scale = env_ * current_gain_;
                    out_l[i] = dry_l + bt_l * wet_scale;
                    out_r[i] = dry_r + bt_r * wet_scale;
                    continue;
                }
            }

            // FadingOut or Idle fallback within the same block after mid-block underrun.
            if (state_ == State::FadingOut) {
                env_ = std::max(0.0f, env_ - env_step_);
                const float wet_scale = env_ * current_gain_;
                out_l[i] = dry_l + last_l_ * wet_scale;
                out_r[i] = dry_r + last_r_ * wet_scale;
                if (env_ <= 0.0f) {
                    state_ = State::Idle;
                    last_l_ = 0.0f;
                    last_r_ = 0.0f;
                }
            } else {
                out_l[i] = dry_l;
                out_r[i] = dry_r;
            }
        }
    }

    // Diagnostic getters for unit tests.
    bool is_playing() const noexcept { return state_ == State::Playing; }
    double current_drift_integral() const noexcept { return drift_integral_; }
    std::size_t staged_frames() const noexcept { return stage_count_ - stage_read_pos_; }

private:
    enum class State {
        Idle,
        Playing,
        FadingOut,
    };

    static constexpr std::size_t kStageCapacityFrames = 256;

    static std::size_t target_fill_frames(double src_rate, uint32_t ring_capacity) noexcept {
        // ~220 ms target jitter buffer (~9702 frames @ 44.1 kHz, clamped to ring_capacity / 3):
        // Apple/Android A2DP power-saving bursts and occasional RF retransmissions can stall
        // packet delivery for 100-180 ms. 220 ms absorbs these cleanly with zero underruns
        // while guitar passthrough remains 0 ms latency.
        const std::size_t desired = static_cast<std::size_t>(std::max(256.0, 0.220 * src_rate));
        const std::size_t cap_limit = (ring_capacity >= 1024u) ? (ring_capacity / 3u) : (ring_capacity / 2u);
        return std::min(desired, cap_limit);
    }

    static std::size_t max_fill_frames(double src_rate, uint32_t ring_capacity) noexcept {
        const std::size_t desired_max = static_cast<std::size_t>(0.550 * src_rate);
        const std::size_t cap_limit = (ring_capacity > 512u) ? (ring_capacity * 3u) / 4u : ring_capacity;
        return std::min(desired_max, cap_limit);
    }

    static float cubic_hermite(float y0, float y1, float y2, float y3, float t) noexcept {
        const float c0 = y1;
        const float c1 = 0.5f * (y2 - y0);
        const float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
        const float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
        return ((c3 * t + c2) * t + c1) * t + c0;
    }

    double compute_adaptive_step(double nominal_ratio,
                                 std::size_t total_buffered,
                                 std::size_t target_fill,
                                 uint32_t n_samples) noexcept {
        const double dt = static_cast<double>(n_samples) / host_rate_;
        const double raw_err = std::clamp(
            (static_cast<double>(total_buffered) - static_cast<double>(target_fill)) /
                static_cast<double>(target_fill),
            -1.0,
            1.0);

        // Smooth out Bluetooth packet burstiness (~1.0 s time constant).
        const double alpha = 1.0 - std::exp(-dt / 1.0);
        filtered_err_ += alpha * (raw_err - filtered_err_);

        // Slow PI controller tracks steady crystal frequency offset without audible pitch wobble.
        constexpr double kKp = 0.0010;  // Max proportional trim +/-0.10%
        constexpr double kKi = 0.00015; // Integral trim rate per second
        constexpr double kMaxTrim = 0.0015; // Hard clamp +/-0.15% (~2.6 cents, inaudible)

        drift_integral_ = std::clamp(drift_integral_ + kKi * filtered_err_ * dt, -kMaxTrim, kMaxTrim);
        const double trim = std::clamp(kKp * filtered_err_ + drift_integral_, -kMaxTrim, kMaxTrim);
        return nominal_ratio * (1.0 + trim);
    }

    void clear_local_staging() noexcept {
        stage_read_pos_ = 0;
        stage_count_ = 0;
        hist_primed_ = false;
        frac_ = 0.0;
    }

    void push_history(float l, float r) noexcept {
        hist_l_[0] = hist_l_[1];
        hist_l_[1] = hist_l_[2];
        hist_l_[2] = hist_l_[3];
        hist_l_[3] = l;

        hist_r_[0] = hist_r_[1];
        hist_r_[1] = hist_r_[2];
        hist_r_[2] = hist_r_[3];
        hist_r_[3] = r;
    }

    bool pop_frame(ShmRingBuffer& ring, float& out_l, float& out_r) noexcept {
        if (stage_read_pos_ >= stage_count_) {
            const std::size_t avail = ring.readable_frames();
            if (avail == 0) {
                ring.header()->underrun_count.fetch_add(1u, std::memory_order_relaxed);
                return false;
            }
            const std::size_t to_pull = std::min(avail, kStageCapacityFrames);
            const std::size_t got = ring.read_interleaved(stage_buf_.data(), to_pull);
            stage_read_pos_ = 0;
            stage_count_ = got;
            if (got == 0) {
                return false;
            }
        }
        const std::size_t idx = stage_read_pos_ * 2u;
        out_l = stage_buf_[idx];
        out_r = stage_buf_[idx + 1u];
        ++stage_read_pos_;
        return true;
    }

    bool prime_history(ShmRingBuffer& ring) noexcept {
        clear_local_staging();
        float f0l = 0.0f, f0r = 0.0f;
        float f1l = 0.0f, f1r = 0.0f;
        float f2l = 0.0f, f2r = 0.0f;
        if (!pop_frame(ring, f0l, f0r) ||
            !pop_frame(ring, f1l, f1r) ||
            !pop_frame(ring, f2l, f2r)) {
            return false;
        }
        hist_l_ = {f0l, f0l, f1l, f2l};
        hist_r_ = {f0r, f0r, f1r, f2r};
        hist_primed_ = true;
        frac_ = 0.0;
        return true;
    }

    void render_passthrough_or_fadeout(const float* in_l,
                                       const float* in_r,
                                       float* out_l,
                                       float* out_r,
                                       uint32_t n_samples,
                                       float target_gain) noexcept {
        for (uint32_t i = 0; i < n_samples; ++i) {
            current_gain_ += gain_coeff_ * (target_gain - current_gain_);
            const float dry_l = (in_l != nullptr) ? in_l[i] : 0.0f;
            const float dry_r = (in_r != nullptr) ? in_r[i] : 0.0f;

            if (state_ == State::FadingOut) {
                env_ = std::max(0.0f, env_ - env_step_);
                const float wet_scale = env_ * current_gain_;
                out_l[i] = dry_l + last_l_ * wet_scale;
                out_r[i] = dry_r + last_r_ * wet_scale;
                if (env_ <= 0.0f) {
                    state_ = State::Idle;
                    last_l_ = 0.0f;
                    last_r_ = 0.0f;
                }
            } else {
                out_l[i] = dry_l;
                out_r[i] = dry_r;
            }
        }
    }

    double host_rate_{48000.0};
    float env_step_{1.0f / 240.0f};
    float gain_coeff_{1.0f / 480.0f};

    State state_{State::Idle};
    float env_{0.0f};
    float current_gain_{1.0f};
    bool gain_initialized_{false};
    float last_l_{0.0f};
    float last_r_{0.0f};

    std::array<float, kStageCapacityFrames * 2u> stage_buf_{};
    std::size_t stage_read_pos_{0};
    std::size_t stage_count_{0};

    std::array<float, 4> hist_l_{};
    std::array<float, 4> hist_r_{};
    bool hist_primed_{false};
    double frac_{0.0};

    double filtered_err_{0.0};
    double drift_integral_{0.0};

    uint64_t last_epoch_{0};
    bool resync_needed_{true};
};

} // namespace btai
