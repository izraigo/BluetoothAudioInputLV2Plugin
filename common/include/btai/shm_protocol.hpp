#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <ctime>

namespace btai {

inline constexpr char kDefaultShmName[] = "/bt_audio_input_shm";
inline constexpr uint32_t kShmMagic = 0x42544149u; // 'BTAI'
inline constexpr uint32_t kShmVersion = 1u;

inline constexpr uint32_t kDefaultSampleRate = 48000u;
inline constexpr uint32_t kDefaultChannels = 2u;
// 32768 frames @ 44.1 kHz = ~743 ms (~683 ms @ 48 kHz) of stereo float32 audio (256 KiB)
inline constexpr uint32_t kDefaultCapacityFrames = 32768u;
inline constexpr std::size_t kCacheLineSize = 64u;

static_assert(std::atomic<uint32_t>::is_always_lock_free,
              "std::atomic<uint32_t> must be lock-free for shared memory IPC");
static_assert(std::atomic<uint64_t>::is_always_lock_free,
              "std::atomic<uint64_t> must be lock-free for shared memory IPC");

enum class ProducerState : uint32_t {
    Stopped = 0,
    WaitingForDevice = 1,
    Streaming = 2,
    Error = 3,
};

inline const char* producer_state_name(ProducerState state) noexcept {
    switch (state) {
        case ProducerState::Stopped: return "stopped";
        case ProducerState::WaitingForDevice: return "waiting_for_device";
        case ProducerState::Streaming: return "streaming";
        case ProducerState::Error: return "error";
    }
    return "unknown";
}

constexpr bool is_power_of_two(uint32_t value) noexcept {
    return value != 0u && (value & (value - 1u)) == 0u;
}

inline uint64_t monotonic_time_ns() noexcept {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ull +
           static_cast<uint64_t>(ts.tv_nsec);
}

// Shared memory layout:
//   [ShmRingBufferHeader (cache-line aligned)]
//   [float samples[capacity_frames * channels]] (interleaved L, R, L, R, ...)
//
// SPSC ownership contract:
//   - Only the producer writes: write_frame, overrun_count, total_written_frames,
//     producer_state, producer_epoch, producer_heartbeat_ns, and sample slots.
//   - Only the consumer writes: read_frame, underrun_count, total_read_frames,
//     consumer_heartbeat_ns.
struct alignas(kCacheLineSize) ShmRingBufferHeader {
    // --- Cache line 0: immutable format metadata & lifecycle ---
    std::atomic<uint32_t> magic{0};
    uint32_t version{kShmVersion};
    std::atomic<uint32_t> sample_rate{kDefaultSampleRate};
    uint32_t channels{kDefaultChannels};
    uint32_t capacity_frames{kDefaultCapacityFrames};
    uint32_t capacity_mask{kDefaultCapacityFrames - 1u};
    std::atomic<uint32_t> producer_state{static_cast<uint32_t>(ProducerState::Stopped)};
    uint32_t reserved0{0};
    std::atomic<uint64_t> producer_epoch{0};
    std::atomic<uint64_t> producer_heartbeat_ns{0};

    // --- Cache line 1: producer hot fields ---
    alignas(kCacheLineSize) std::atomic<uint64_t> write_frame{0};
    std::atomic<uint64_t> overrun_count{0};
    std::atomic<uint64_t> total_written_frames{0};

    // --- Cache line 2: consumer hot fields ---
    alignas(kCacheLineSize) std::atomic<uint64_t> read_frame{0};
    std::atomic<uint64_t> underrun_count{0};
    std::atomic<uint64_t> total_read_frames{0};
    std::atomic<uint64_t> consumer_heartbeat_ns{0};
};

static_assert(sizeof(ShmRingBufferHeader) % kCacheLineSize == 0,
              "ShmRingBufferHeader size must be a multiple of cache line size");
static_assert(offsetof(ShmRingBufferHeader, write_frame) % kCacheLineSize == 0,
              "write_frame must start on its own cache line");
static_assert(offsetof(ShmRingBufferHeader, read_frame) % kCacheLineSize == 0,
              "read_frame must start on its own cache line");

constexpr std::size_t shm_total_bytes(uint32_t capacity_frames, uint32_t channels) noexcept {
    return sizeof(ShmRingBufferHeader) +
           static_cast<std::size_t>(capacity_frames) *
               static_cast<std::size_t>(channels) * sizeof(float);
}

} // namespace btai
