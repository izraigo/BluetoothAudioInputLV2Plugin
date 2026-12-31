#include "bt_audio_engine.hpp"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <vector>

namespace {

void require(bool condition, const char* msg) {
    if (!condition) {
        std::cerr << "TEST FAILED: " << msg << "\n";
        std::exit(1);
    }
}

void test_inplace_passthrough_without_shm() {
    btai::BtAudioEngine engine(48000.0);
    std::vector<float> l(128), r(128);
    for (std::size_t i = 0; i < 128; ++i) {
        l[i] = 0.25f * static_cast<float>(i) / 128.0f;
        r[i] = -0.25f * static_cast<float>(i) / 128.0f;
    }
    const auto orig_l = l;
    const auto orig_r = r;

    // In-place: out aliases in.
    engine.process(nullptr, l.data(), r.data(), l.data(), r.data(), 128, 0.0f, 1'000'000'000ull);
    require(l == orig_l, "in-place left passthrough preserved");
    require(r == orig_r, "in-place right passthrough preserved");
}

void test_mix_gain_and_inf_mute() {
    btai::ShmRingBuffer ring;
    require(ring.create_local_for_test(48000, 2, 16384).ok, "create ring");

    // Pre-fill 8192 frames (> 120 ms = 5760 prefill) with constant L=+0.5, R=-0.5.
    std::vector<float> bt_in(8192 * 2);
    for (std::size_t i = 0; i < 8192; ++i) {
        bt_in[i * 2] = 0.5f;
        bt_in[i * 2 + 1] = -0.5f;
    }
    require(ring.write_interleaved(bt_in.data(), 8192) == 8192, "prefill write");

    btai::BtAudioEngine engine(48000.0);
    // Do NOT skip_to_latest here so we start with 4096 buffered frames (> 1920 prefill).
    std::vector<float> dry_l(512, 0.2f);
    std::vector<float> dry_r(512, -0.1f);
    std::vector<float> out_l(512, 0.0f);
    std::vector<float> out_r(512, 0.0f);

    const uint64_t hb = ring.header()->producer_heartbeat_ns.load();

    // First block triggers epoch sync -> fast-forwards to ~1920 frames, then transitions to Playing.
    engine.process(&ring, dry_l.data(), dry_r.data(), out_l.data(), out_r.data(), 512, 0.0f, hb + 1000);
    require(engine.is_playing(), "engine entered Playing state");

    // After 512 samples (> 240-sample 5ms fade-in), output should be dry + bt (0.2 + 0.5 = 0.7, -0.1 - 0.5 = -0.6).
    require(std::abs(out_l.back() - 0.7f) < 1e-3f, "left mixed output ~0.7");
    require(std::abs(out_r.back() - (-0.6f)) < 1e-3f, "right mixed output ~-0.6");

    // Verify smooth fade-in at sample 0 (no instant 0.5 step jump!).
    require(std::abs(out_l[0] - dry_l[0]) < 0.02f, "fade-in starts smoothly near dry signal");

    // Now test -INF (-40 dB) mute: keep feeding audio while gain smoother (~10 ms tau) settles.
    for (int b = 0; b < 14; ++b) {
        ring.write_interleaved(bt_in.data(), 256);
        engine.process(&ring, dry_l.data(), dry_r.data(), out_l.data(), out_r.data(), 256, -40.0f, hb + 2000);
    }
    require(engine.is_playing(), "still playing while muted");
    require(std::abs(out_l[255] - dry_l[255]) < 1e-3f, "left muted to dry");
    require(std::abs(out_r[255] - dry_r[255]) < 1e-3f, "right muted to dry");
}

void test_smooth_fadeout_on_underrun() {
    btai::ShmRingBuffer ring;
    require(ring.create_local_for_test(48000, 2, 16384).ok, "create ring underrun");

    // Write 6000 frames of constant 0.8 -> enough to exceed ~120 ms (5760) prefill, then run dry.
    std::vector<float> bt_in(6000 * 2, 0.8f);
    require(ring.write_interleaved(bt_in.data(), 6000) == 6000, "write 6000");

    btai::BtAudioEngine engine(48000.0);
    std::vector<float> zeros(256, 0.0f);
    std::vector<float> out_l(256, 0.0f);
    std::vector<float> out_r(256, 0.0f);

    const uint64_t hb = ring.header()->producer_heartbeat_ns.load();
    float prev_sample = 0.0f;
    float max_step = 0.0f;
    bool saw_playing = false;

    for (int block = 0; block < 30; ++block) {
        engine.process(&ring, zeros.data(), zeros.data(), out_l.data(), out_r.data(), 256, 0.0f, hb + 1000);
        if (engine.is_playing()) {
            saw_playing = true;
        }
        for (float s : out_l) {
            max_step = std::max(max_step, std::abs(s - prev_sample));
            prev_sample = s;
        }
    }

    require(saw_playing, "was playing before underrun");
    require(!engine.is_playing(), "returned to Idle after fade-out");
    require(std::abs(out_l.back()) < 1e-6f, "faded cleanly to exact zero");
    // 0.8 over 240 samples = ~0.0033 per sample; check no click jump (> 0.02)!
    require(max_step < 0.02f, "no click/discontinuity during fade-in or fade-out");
}

void run_drift_simulation(double drift_ppm, uint32_t shm_rate, double host_rate, double duration_sec) {
    btai::ShmRingBuffer ring;
    require(ring.create_local_for_test(shm_rate, 2, 32768).ok, "create ring drift");

    btai::BtAudioEngine engine(host_rate);

    constexpr uint32_t kHostBlock = 128;
    const double src_rate = static_cast<double>(shm_rate) * (1.0 + drift_ppm * 1e-6);
    const int total_blocks = static_cast<int>((duration_sec * host_rate) / kHostBlock);

    // Pre-fill 220 ms at shm_rate.
    const std::size_t target = static_cast<std::size_t>(0.220 * shm_rate);
    std::vector<float> init_frames(target * 2, 0.25f);
    ring.write_interleaved(init_frames.data(), target);
    engine.sync_on_activate(ring);

    std::vector<float> prod_buf(512 * 2, 0.25f);
    std::vector<float> zeros(kHostBlock, 0.0f);
    std::vector<float> out_l(kHostBlock, 0.0f);
    std::vector<float> out_r(kHostBlock, 0.0f);

    double prod_accum = 0.0;
    uint64_t sim_time_ns = 1'000'000'000ull;

    for (int b = 0; b < total_blocks; ++b) {
        const double block_sec = static_cast<double>(kHostBlock) / host_rate;
        sim_time_ns += static_cast<uint64_t>(block_sec * 1e9);

        // Simulate Bluetooth A2DP bursts arriving with exact drifted rate.
        prod_accum += src_rate * block_sec;
        const std::size_t to_produce = static_cast<std::size_t>(prod_accum);
        if (to_produce > 0) {
            prod_accum -= static_cast<double>(to_produce);
            ring.header()->producer_heartbeat_ns.store(sim_time_ns, std::memory_order_release);
            const std::size_t written = ring.write_interleaved(prod_buf.data(), to_produce);
            require(written == to_produce, "drift sim had zero producer overruns");
        }

        engine.process(&ring, zeros.data(), zeros.data(), out_l.data(), out_r.data(), kHostBlock, 0.0f, sim_time_ns);
    }

    require(engine.is_playing(), "drift sim stayed playing");
    require(ring.header()->overrun_count.load() == 0, "drift sim zero overruns");
    require(ring.header()->underrun_count.load() == 0, "drift sim zero underruns");

    const std::size_t final_fill = ring.readable_frames() + engine.staged_frames();
    // Target is 220 ms at shm_rate; should stay tightly bounded around target (+/- 25 ms).
    require(final_fill > target - 1200 && final_fill < target + 1200, "drift sim kept buffer centered near target");
}

void test_bluetooth_burst_stall_resilience() {
    btai::ShmRingBuffer ring;
    require(ring.create_local_for_test(44100, 2, 32768).ok, "create ring burst");

    btai::BtAudioEngine engine(48000.0);
    const std::size_t target = static_cast<std::size_t>(0.220 * 44100.0);
    std::vector<float> init_frames(target * 2, 0.25f);
    ring.write_interleaved(init_frames.data(), target);
    engine.sync_on_activate(ring);

    constexpr uint32_t kHostBlock = 128;
    std::vector<float> prod_buf(16384 * 2, 0.25f);
    std::vector<float> zeros(kHostBlock, 0.0f);
    std::vector<float> out_l(kHostBlock, 0.0f);
    std::vector<float> out_r(kHostBlock, 0.0f);

    double held_frames = 0.0;
    double elapsed_sec = 0.0;
    uint64_t sim_time_ns = 1'000'000'000ull;

    // Simulate 30s of 44.1 kHz BT -> 48 kHz PiPedal with a 180 ms RF stall every 5 seconds
    // followed by the delayed burst arriving all at once.
    const int total_blocks = static_cast<int>((30.0 * 48000.0) / kHostBlock);
    for (int b = 0; b < total_blocks; ++b) {
        const double block_sec = static_cast<double>(kHostBlock) / 48000.0;
        elapsed_sec += block_sec;
        sim_time_ns += static_cast<uint64_t>(block_sec * 1e9);
        held_frames += 44100.0 * block_sec;

        const double cycle_pos = std::fmod(elapsed_sec, 5.0);
        const bool in_rf_stall = (cycle_pos >= 4.0 && cycle_pos < 4.18); // 180 ms blackout

        if (!in_rf_stall && held_frames >= 441.0) {
            const std::size_t deliver = static_cast<std::size_t>(held_frames);
            held_frames -= static_cast<double>(deliver);
            ring.header()->producer_heartbeat_ns.store(sim_time_ns, std::memory_order_release);
            require(ring.write_interleaved(prod_buf.data(), deliver) == deliver, "burst write ok");
        }

        engine.process(&ring, zeros.data(), zeros.data(), out_l.data(), out_r.data(), kHostBlock, 0.0f, sim_time_ns);
    }

    require(engine.is_playing(), "stayed playing through 180ms RF stalls");
    require(ring.header()->overrun_count.load() == 0, "zero overruns during burst stalls");
    require(ring.header()->underrun_count.load() == 0, "zero underruns during 180ms RF stalls");
}

} // namespace

int main() {
    test_inplace_passthrough_without_shm();
    std::cout << "[PASS] test_inplace_passthrough_without_shm\n";

    test_mix_gain_and_inf_mute();
    std::cout << "[PASS] test_mix_gain_and_inf_mute\n";

    test_smooth_fadeout_on_underrun();
    std::cout << "[PASS] test_smooth_fadeout_on_underrun\n";

    run_drift_simulation(+200.0, 48000, 48000.0, 120.0);
    std::cout << "[PASS] drift_simulation (+200 ppm @ 48 kHz for 120s: 0 xruns)\n";

    run_drift_simulation(-200.0, 48000, 48000.0, 120.0);
    std::cout << "[PASS] drift_simulation (-200 ppm @ 48 kHz for 120s: 0 xruns)\n";

    run_drift_simulation(0.0, 44100, 48000.0, 60.0);
    std::cout << "[PASS] cross_rate_resampling (44.1 kHz BT -> 48 kHz PiPedal for 60s: 0 xruns)\n";

    run_drift_simulation(0.0, 48000, 44100.0, 30.0);
    std::cout << "[PASS] cross_rate_resampling (48 kHz BT -> 44.1 kHz host for 30s: 0 xruns)\n";

    test_bluetooth_burst_stall_resilience();
    std::cout << "[PASS] test_bluetooth_burst_stall_resilience (180ms RF stalls every 5s: 0 xruns)\n";

    std::cout << "All BtAudioEngine tests passed!\n";
    return 0;
}
