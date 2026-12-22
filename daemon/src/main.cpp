#include "alsa_source.hpp"
#include "audio_source.hpp"
#include "btai/shm_ring_buffer.hpp"
#include "test_tone_source.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

std::atomic<bool> g_stop_requested{false};

void signal_handler(int) {
    g_stop_requested.store(true, std::memory_order_release);
}

struct DaemonConfig {
#ifdef BTAI_HAVE_ALSA
    std::string source_type{"alsa"};
#else
    std::string source_type{"tone"};
#endif
    std::string alsa_device{"auto"};
    std::string shm_name{btai::kDefaultShmName};
    uint32_t sample_rate{btai::kDefaultSampleRate};
    uint32_t channels{btai::kDefaultChannels};
    uint32_t capacity_frames{btai::kDefaultCapacityFrames};
    uint32_t period_frames{256};
    double tone_freq_hz{440.0};
    float tone_gain{0.25f};
    uint32_t reconnect_ms{2000};
    uint32_t stats_interval_sec{5};
    bool unlink_on_exit{false};
};

void print_usage(const char* argv0) {
    std::cout
        << "Usage: " << argv0 << " [options]\n"
        << "\n"
        << "Receives Bluetooth audio (via BlueALSA/ALSA) or a test tone and writes\n"
        << "48 kHz float32 stereo audio into a lock-free POSIX shared memory ring buffer.\n"
        << "\n"
        << "Options:\n"
        << "  --source <alsa|tone>     Audio input backend (default: "
#ifdef BTAI_HAVE_ALSA
        << "alsa"
#else
        << "tone"
#endif
        << ")\n"
        << "  --device <name>          ALSA PCM device or 'auto' (default: auto)\n"
        << "  --shm-name <name>        POSIX SHM path starting with '/' (default: "
        << btai::kDefaultShmName << ")\n"
        << "  --rate <hz>              Sample rate in Hz (default: "
        << btai::kDefaultSampleRate << ")\n"
        << "  --channels <n>           Number of channels (default: "
        << btai::kDefaultChannels << ")\n"
        << "  --capacity <frames>      Ring buffer capacity, power of 2 (default: "
        << btai::kDefaultCapacityFrames << ")\n"
        << "  --period <frames>        Capture period in frames (default: 256)\n"
        << "  --tone-freq <hz>         Test tone base frequency (default: 440.0)\n"
        << "  --tone-gain <0..1>       Test tone gain (default: 0.25)\n"
        << "  --reconnect-ms <ms>      Fallback retry delay when waiting for Bluetooth (default: 2000)\n"
        << "  --stats-interval <sec>   Periodic stats log interval, 0=off (default: 5)\n"
        << "  --unlink-on-exit         Remove /dev/shm segment on clean exit (default: keep)\n"
        << "  -h, --help               Show this help\n";
}

bool parse_args(int argc, char** argv, DaemonConfig& cfg) {
    auto next_arg = [&](int& i, const char* flag) -> const char* {
        if (i + 1 >= argc) {
            std::cerr << "Missing value for " << flag << "\n";
            return nullptr;
        }
        return argv[++i];
    };

    for (int i = 1; i < argc; ++i) {
        const std::string arg(argv[i]);
        if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            std::exit(0);
        } else if (arg == "--source") {
            const char* val = next_arg(i, "--source");
            if (!val) return false;
            cfg.source_type = val;
        } else if (arg == "--device") {
            const char* val = next_arg(i, "--device");
            if (!val) return false;
            cfg.alsa_device = val;
        } else if (arg == "--shm-name") {
            const char* val = next_arg(i, "--shm-name");
            if (!val) return false;
            cfg.shm_name = val;
        } else if (arg == "--rate") {
            const char* val = next_arg(i, "--rate");
            if (!val) return false;
            cfg.sample_rate = static_cast<uint32_t>(std::stoul(val));
        } else if (arg == "--channels") {
            const char* val = next_arg(i, "--channels");
            if (!val) return false;
            cfg.channels = static_cast<uint32_t>(std::stoul(val));
        } else if (arg == "--capacity") {
            const char* val = next_arg(i, "--capacity");
            if (!val) return false;
            cfg.capacity_frames = static_cast<uint32_t>(std::stoul(val));
        } else if (arg == "--period") {
            const char* val = next_arg(i, "--period");
            if (!val) return false;
            cfg.period_frames = static_cast<uint32_t>(std::stoul(val));
        } else if (arg == "--tone-freq") {
            const char* val = next_arg(i, "--tone-freq");
            if (!val) return false;
            cfg.tone_freq_hz = std::stod(val);
        } else if (arg == "--tone-gain") {
            const char* val = next_arg(i, "--tone-gain");
            if (!val) return false;
            cfg.tone_gain = std::stof(val);
        } else if (arg == "--reconnect-ms") {
            const char* val = next_arg(i, "--reconnect-ms");
            if (!val) return false;
            cfg.reconnect_ms = static_cast<uint32_t>(std::stoul(val));
        } else if (arg == "--stats-interval") {
            const char* val = next_arg(i, "--stats-interval");
            if (!val) return false;
            cfg.stats_interval_sec = static_cast<uint32_t>(std::stoul(val));
        } else if (arg == "--unlink-on-exit") {
            cfg.unlink_on_exit = true;
        } else {
            std::cerr << "Unknown argument: " << arg << "\n";
            return false;
        }
    }

    if (cfg.source_type != "alsa" && cfg.source_type != "tone") {
        std::cerr << "Invalid --source '" << cfg.source_type << "' (expected 'alsa' or 'tone')\n";
        return false;
    }
    if (!btai::is_power_of_two(cfg.capacity_frames)) {
        std::cerr << "--capacity must be a power of two\n";
        return false;
    }
    if (cfg.period_frames == 0 || cfg.period_frames > cfg.capacity_frames / 2u) {
        std::cerr << "--period must be > 0 and <= capacity/2\n";
        return false;
    }
    return true;
}

void sleep_interruptible(uint32_t total_ms, btai::ShmRingBuffer& ring) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(total_ms);
    while (!g_stop_requested.load(std::memory_order_acquire)) {
        ring.touch_producer_heartbeat();
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            break;
        }
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
        std::this_thread::sleep_for(std::min(remaining, std::chrono::milliseconds(50)));
    }
}

void wait_for_reconnect(btai::AudioSource& source, btai::ShmRingBuffer& ring, uint32_t fallback_ms) {
    // Prefer passive event-driven wait (e.g. BlueALSA D-Bus InterfacesAdded) so we do
    // 0 ALSA calls and 0 journald logs while no Bluetooth device is connected.
    while (!g_stop_requested.load(std::memory_order_acquire)) {
        ring.touch_producer_heartbeat();
        const auto wait_res = source.wait_for_available(250);
        if (wait_res == btai::WaitResult::ReadyToRetry) {
            return;
        }
        if (wait_res == btai::WaitResult::NotSupported) {
            sleep_interruptible(fallback_ms, ring);
            return;
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    // Flush stdout lines immediately so systemd/journald shows connect/disconnect logs in real time.
    std::cout << std::unitbuf;

    DaemonConfig cfg;
    try {
        if (!parse_args(argc, argv, cfg)) {
            print_usage(argv[0]);
            return 1;
        }
    } catch (const std::exception& ex) {
        std::cerr << "Argument parse error: " << ex.what() << "\n";
        return 1;
    }

    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    btai::ShmRingBuffer ring;
    const auto shm_res = ring.open_or_create_producer(
        cfg.shm_name, cfg.sample_rate, cfg.channels, cfg.capacity_frames, 0666);
    if (!shm_res.ok) {
        std::cerr << "[bt-audio-daemon] Failed to open SHM ring buffer: " << shm_res.error << "\n";
        return 1;
    }

    std::unique_ptr<btai::AudioSource> source;
    if (cfg.source_type == "alsa") {
        source = std::make_unique<btai::AlsaAudioSource>(cfg.alsa_device);
    } else {
        source = std::make_unique<btai::TestToneSource>(cfg.tone_freq_hz, cfg.tone_gain);
    }

    std::cout << "[bt-audio-daemon] Started | shm=" << cfg.shm_name
              << " | format=" << cfg.sample_rate << " Hz, " << cfg.channels << " ch, float32"
              << " | capacity=" << cfg.capacity_frames << " frames ("
              << std::fixed << std::setprecision(1)
              << (1000.0 * static_cast<double>(cfg.capacity_frames) / cfg.sample_rate) << " ms)"
              << " | source=" << source->description() << "\n";

    std::vector<float> capture_buf(static_cast<std::size_t>(cfg.period_frames) * cfg.channels);

    bool logged_waiting = false;
    std::string last_open_error;

    while (!g_stop_requested.load(std::memory_order_acquire)) {
        ring.set_producer_state(btai::ProducerState::WaitingForDevice);
        ring.touch_producer_heartbeat();

        std::string open_err;
        if (!source->open(cfg.sample_rate, cfg.channels, cfg.period_frames, open_err)) {
            if (!logged_waiting || open_err != last_open_error) {
                std::cout << "[bt-audio-daemon] Waiting for audio source (" << source->description()
                          << "): " << open_err << "\n";
                logged_waiting = true;
                last_open_error = open_err;
            }
            wait_for_reconnect(*source, ring, cfg.reconnect_ms);
            continue;
        }

        logged_waiting = false;
        last_open_error.clear();

        const uint32_t stream_rate = source->active_sample_rate();
        const uint32_t stream_period = std::max(cfg.period_frames, source->active_period_frames());
        capture_buf.resize(static_cast<std::size_t>(stream_period) * cfg.channels);

        ring.set_sample_rate(stream_rate);
        ring.bump_producer_epoch();
        ring.set_producer_state(btai::ProducerState::Streaming);
        ring.touch_producer_heartbeat();

        std::cout << "[bt-audio-daemon] Streaming from " << source->description()
                  << " at " << stream_rate << " Hz (period=" << stream_period
                  << " frames, epoch="
                  << ring.header()->producer_epoch.load(std::memory_order_relaxed)
                  << ")\n";

        auto last_stats_time = std::chrono::steady_clock::now();
        uint64_t stats_written_frames = 0;
        uint64_t stats_dropped_frames = 0;

        while (!g_stop_requested.load(std::memory_order_acquire)) {
            const auto status = source->read_frames(capture_buf.data(), stream_period);
            ring.touch_producer_heartbeat();

            if (status.kind == btai::ReadStatus::Kind::Ok) {
                if (status.frames > 0) {
                    const std::size_t written =
                        ring.write_interleaved(capture_buf.data(), status.frames);
                    stats_written_frames += written;
                    stats_dropped_frames += (status.frames - written);
                }
            } else if (status.kind == btai::ReadStatus::Kind::RetryableError) {
                if (!status.message.empty() && !g_stop_requested.load(std::memory_order_acquire)) {
                    std::cerr << "[bt-audio-daemon] Recoverable capture warning: "
                              << status.message << "\n";
                }
            } else if (status.kind == btai::ReadStatus::Kind::Disconnected) {
                std::cout << "[bt-audio-daemon] Source disconnected: " << status.message << "\n";
                break;
            } else {
                std::cerr << "[bt-audio-daemon] Fatal source error: " << status.message << "\n";
                ring.set_producer_state(btai::ProducerState::Error);
                source->close();
                return 1;
            }

            if (cfg.stats_interval_sec > 0) {
                const auto now = std::chrono::steady_clock::now();
                if (now - last_stats_time >= std::chrono::seconds(cfg.stats_interval_sec)) {
                    const std::size_t buffered = ring.readable_frames();
                    const double fill_pct =
                        100.0 * static_cast<double>(buffered) / static_cast<double>(cfg.capacity_frames);
                    std::cout << "[bt-audio-daemon] Stats: written=" << stats_written_frames
                              << " dropped=" << stats_dropped_frames
                              << " buffered=" << buffered << "/" << cfg.capacity_frames
                              << " (" << std::fixed << std::setprecision(1) << fill_pct << "%)\n";
                    stats_written_frames = 0;
                    stats_dropped_frames = 0;
                    last_stats_time = now;
                }
            }
        }

        source->close();
        if (!g_stop_requested.load(std::memory_order_acquire)) {
            sleep_interruptible(cfg.reconnect_ms, ring);
        }
    }

    std::cout << "[bt-audio-daemon] Shutting down cleanly.\n";
    ring.close();
    if (cfg.unlink_on_exit) {
        btai::ShmRingBuffer::unlink_shm(cfg.shm_name);
    }
    return 0;
}
