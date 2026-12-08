#include "btai/shm_ring_buffer.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

std::atomic<bool> g_stop{false};

void handle_signal(int) {
    g_stop.store(true, std::memory_order_release);
}

double linear_to_dbfs(double amp) {
    if (amp <= 1e-9) {
        return -120.0;
    }
    return 20.0 * std::log10(amp);
}

struct WavWriter {
    std::ofstream file;
    uint32_t sample_rate{48000};
    uint32_t channels{2};
    uint32_t data_bytes{0};

    bool open(const std::string& path, uint32_t rate, uint32_t ch) {
        sample_rate = rate;
        channels = ch;
        data_bytes = 0;
        file.open(path, std::ios::binary | std::ios::trunc);
        if (!file.is_open()) {
            return false;
        }
        write_header();
        return file.good();
    }

    void write_frames(const float* interleaved, std::size_t frames) {
        if (!file.is_open() || frames == 0) {
            return;
        }
        const std::size_t bytes = frames * channels * sizeof(float);
        file.write(reinterpret_cast<const char*>(interleaved), static_cast<std::streamsize>(bytes));
        data_bytes += static_cast<uint32_t>(bytes);
    }

    void close() {
        if (!file.is_open()) {
            return;
        }
        file.seekp(0, std::ios::beg);
        write_header();
        file.close();
    }

private:
    void write_u16(uint16_t v) {
        file.write(reinterpret_cast<const char*>(&v), sizeof(v));
    }
    void write_u32(uint32_t v) {
        file.write(reinterpret_cast<const char*>(&v), sizeof(v));
    }
    void write_header() {
        const uint16_t audio_format_ieee_float = 3;
        const uint16_t bits_per_sample = 32;
        const uint16_t block_align = static_cast<uint16_t>(channels * (bits_per_sample / 8));
        const uint32_t byte_rate = sample_rate * block_align;
        const uint32_t riff_size = 36u + data_bytes;

        file.write("RIFF", 4);
        write_u32(riff_size);
        file.write("WAVE", 4);
        file.write("fmt ", 4);
        write_u32(16u);
        write_u16(audio_format_ieee_float);
        write_u16(static_cast<uint16_t>(channels));
        write_u32(sample_rate);
        write_u32(byte_rate);
        write_u16(block_align);
        write_u16(bits_per_sample);
        file.write("data", 4);
        write_u32(data_bytes);
    }
};

void print_usage(const char* argv0) {
    std::cout
        << "Usage: " << argv0 << " [options]\n"
        << "\n"
        << "Diagnostic monitor and consumer for the bt-audio-daemon shared memory ring buffer.\n"
        << "\n"
        << "Options:\n"
        << "  --shm-name <name>    POSIX SHM path (default: " << btai::kDefaultShmName << ")\n"
        << "  --inspect            Read-only status monitor (does not consume audio)\n"
        << "  --drain              Consume audio at real-time pace and display RMS/peak meters (default)\n"
        << "  --wav <path>         Record drained audio into a 32-bit float WAV file (implies --drain)\n"
        << "  --seconds <n>        Exit after N seconds (0 = run until Ctrl+C)\n"
        << "  -h, --help           Show this help\n";
}

} // namespace

int main(int argc, char** argv) {
    std::string shm_name = btai::kDefaultShmName;
    bool drain_mode = true;
    std::string wav_path;
    double duration_sec = 0.0;

    for (int i = 1; i < argc; ++i) {
        const std::string arg(argv[i]);
        if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return 0;
        } else if (arg == "--shm-name" && i + 1 < argc) {
            shm_name = argv[++i];
        } else if (arg == "--inspect") {
            drain_mode = false;
        } else if (arg == "--drain") {
            drain_mode = true;
        } else if (arg == "--wav" && i + 1 < argc) {
            wav_path = argv[++i];
            drain_mode = true;
        } else if (arg == "--seconds" && i + 1 < argc) {
            duration_sec = std::stod(argv[++i]);
        } else {
            std::cerr << "Unknown or incomplete argument: " << arg << "\n";
            print_usage(argv[0]);
            return 1;
        }
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    btai::ShmRingBuffer ring;
    const auto res = ring.open_consumer(shm_name);
    if (!res.ok) {
        std::cerr << "[btai-shm-monitor] Failed to open SHM: " << res.error << "\n";
        return 1;
    }

    const uint32_t rate = ring.sample_rate();
    const uint32_t ch = ring.channels();
    const uint32_t cap = ring.capacity_frames();

    std::cout << "[btai-shm-monitor] Connected to " << shm_name
              << " | " << rate << " Hz, " << ch << " ch, capacity=" << cap
              << " | mode=" << (drain_mode ? "drain" : "inspect") << "\n";

    WavWriter wav;
    if (!wav_path.empty()) {
        if (!wav.open(wav_path, rate, ch)) {
            std::cerr << "[btai-shm-monitor] Failed to open WAV output: " << wav_path << "\n";
            return 1;
        }
        std::cout << "[btai-shm-monitor] Recording float32 WAV to: " << wav_path << "\n";
    }

    const auto start_time = std::chrono::steady_clock::now();

    if (!drain_mode) {
        while (!g_stop.load(std::memory_order_acquire)) {
            const auto* hdr = ring.header();
            const uint64_t hb_ns = hdr->producer_heartbeat_ns.load(std::memory_order_acquire);
            const uint64_t now_ns = btai::monotonic_time_ns();
            const double hb_age_ms = (now_ns >= hb_ns) ? static_cast<double>(now_ns - hb_ns) / 1e6 : 0.0;
            const std::size_t avail = ring.readable_frames();

            std::cout << "state=" << btai::producer_state_name(ring.producer_state())
                      << " epoch=" << hdr->producer_epoch.load(std::memory_order_acquire)
                      << " buffered=" << avail << "/" << cap
                      << " (" << std::fixed << std::setprecision(1)
                      << (100.0 * static_cast<double>(avail) / cap) << "%)"
                      << " written=" << hdr->total_written_frames.load(std::memory_order_relaxed)
                      << " read=" << hdr->total_read_frames.load(std::memory_order_relaxed)
                      << " overruns=" << hdr->overrun_count.load(std::memory_order_relaxed)
                      << " underruns=" << hdr->underrun_count.load(std::memory_order_relaxed)
                      << " hb_age=" << hb_age_ms << "ms\n";

            if (duration_sec > 0.0 &&
                std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time).count() >=
                    duration_sec) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        return 0;
    }

    // Drain mode: simulates an LV2 consumer reading 256-frame blocks at real-time cadence.
    ring.skip_to_latest(1024);

    constexpr std::size_t kBlockFrames = 256;
    std::vector<float> block(kBlockFrames * ch);
    const auto block_period = std::chrono::nanoseconds(
        static_cast<int64_t>((static_cast<double>(kBlockFrames) / static_cast<double>(rate)) * 1e9));

    auto next_tick = std::chrono::steady_clock::now();
    auto last_report = next_tick;

    double sum_sq_l = 0.0;
    double sum_sq_r = 0.0;
    double peak_l = 0.0;
    double peak_r = 0.0;
    uint64_t meter_frames = 0;

    while (!g_stop.load(std::memory_order_acquire)) {
        next_tick += block_period;
        std::this_thread::sleep_until(next_tick);
        ring.touch_consumer_heartbeat();

        const std::size_t got = ring.read_interleaved(block.data(), kBlockFrames);
        if (got > 0) {
            if (!wav_path.empty()) {
                wav.write_frames(block.data(), got);
            }
            for (std::size_t i = 0; i < got; ++i) {
                const double l = block[i * ch];
                const double r = (ch >= 2) ? block[i * ch + 1] : l;
                sum_sq_l += l * l;
                sum_sq_r += r * r;
                peak_l = std::max(peak_l, std::abs(l));
                peak_r = std::max(peak_r, std::abs(r));
            }
            meter_frames += got;
        }

        const auto now = std::chrono::steady_clock::now();
        if (now - last_report >= std::chrono::milliseconds(500)) {
            const double rms_l = (meter_frames > 0) ? std::sqrt(sum_sq_l / meter_frames) : 0.0;
            const double rms_r = (meter_frames > 0) ? std::sqrt(sum_sq_r / meter_frames) : 0.0;
            const auto* hdr = ring.header();
            const std::size_t avail = ring.readable_frames();

            std::cout << "state=" << btai::producer_state_name(ring.producer_state())
                      << " buf=" << avail << "/" << cap
                      << " L_rms=" << std::fixed << std::setprecision(1) << linear_to_dbfs(rms_l) << "dB"
                      << " R_rms=" << linear_to_dbfs(rms_r) << "dB"
                      << " peak=(" << linear_to_dbfs(peak_l) << "," << linear_to_dbfs(peak_r) << ")dB"
                      << " xrun=(ov:" << hdr->overrun_count.load(std::memory_order_relaxed)
                      << ",un:" << hdr->underrun_count.load(std::memory_order_relaxed) << ")\n";

            sum_sq_l = sum_sq_r = peak_l = peak_r = 0.0;
            meter_frames = 0;
            last_report = now;
        }

        if (duration_sec > 0.0 &&
            std::chrono::duration<double>(now - start_time).count() >= duration_sec) {
            break;
        }
    }

    wav.close();
    return 0;
}
