#pragma once

#include "btai/shm_protocol.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <new>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace btai {

struct ShmResult {
    bool ok{false};
    std::string error;

    static ShmResult success() { return {true, {}}; }
    static ShmResult failure(std::string msg) { return {false, std::move(msg)}; }
};

// Lock-free SPSC audio ring buffer backed by POSIX shared memory (or heap memory for tests).
class ShmRingBuffer {
public:
    ShmRingBuffer() = default;
    ~ShmRingBuffer() { close(); }

    ShmRingBuffer(const ShmRingBuffer&) = delete;
    ShmRingBuffer& operator=(const ShmRingBuffer&) = delete;

    ShmRingBuffer(ShmRingBuffer&& other) noexcept { *this = std::move(other); }
    ShmRingBuffer& operator=(ShmRingBuffer&& other) noexcept {
        if (this != &other) {
            close();
            base_ = std::exchange(other.base_, nullptr);
            mapped_bytes_ = std::exchange(other.mapped_bytes_, 0);
            is_mmap_ = std::exchange(other.is_mmap_, false);
            is_producer_ = std::exchange(other.is_producer_, false);
            shm_name_ = std::move(other.shm_name_);
        }
        return *this;
    }

    // Producer: creates or attaches to an existing POSIX shared memory ring buffer.
    // Reusing an existing valid SHM segment allows restarting the daemon without
    // forcing PiPedal / the LV2 plugin to remap /dev/shm.
    ShmResult open_or_create_producer(
        const std::string& shm_name = kDefaultShmName,
        uint32_t sample_rate = kDefaultSampleRate,
        uint32_t channels = kDefaultChannels,
        uint32_t capacity_frames = kDefaultCapacityFrames,
        mode_t permissions = 0666) {
        close();

        if (shm_name.empty() || shm_name[0] != '/') {
            return ShmResult::failure("SHM name must start with '/' (got '" + shm_name + "')");
        }
        if (!is_power_of_two(capacity_frames)) {
            return ShmResult::failure("capacity_frames must be a power of two");
        }
        if (sample_rate == 0 || channels == 0) {
            return ShmResult::failure("sample_rate and channels must be non-zero");
        }

        const std::size_t expected_bytes = shm_total_bytes(capacity_frames, channels);

        int fd = ::shm_open(shm_name.c_str(), O_CREAT | O_RDWR, permissions);
        if (fd < 0) {
            return ShmResult::failure("shm_open('" + shm_name + "') failed: " + std::strerror(errno));
        }

        struct stat st {};
        if (::fstat(fd, &st) != 0) {
            const int err = errno;
            ::close(fd);
            return ShmResult::failure("fstat failed: " + std::string(std::strerror(err)));
        }

        bool needs_init = false;
        if (st.st_size == 0) {
            if (::ftruncate(fd, static_cast<off_t>(expected_bytes)) != 0) {
                const int err = errno;
                ::close(fd);
                return ShmResult::failure("ftruncate failed: " + std::string(std::strerror(err)));
            }
            needs_init = true;
        } else if (static_cast<std::size_t>(st.st_size) != expected_bytes) {
            // Incompatible existing segment size: recreate cleanly.
            ::close(fd);
            ::shm_unlink(shm_name.c_str());
            fd = ::shm_open(shm_name.c_str(), O_CREAT | O_RDWR, permissions);
            if (fd < 0) {
                return ShmResult::failure("shm_open recreate failed: " + std::string(std::strerror(errno)));
            }
            if (::ftruncate(fd, static_cast<off_t>(expected_bytes)) != 0) {
                const int err = errno;
                ::close(fd);
                return ShmResult::failure("ftruncate after recreate failed: " + std::string(std::strerror(err)));
            }
            needs_init = true;
        }

        // Ensure cross-user access (e.g., pipedald running as pipedal_d) regardless of umask.
        // Ignore EINVAL on macOS where fchmod on POSIX shm may not be supported.
        if (::fchmod(fd, permissions) != 0 && errno != EINVAL) {
            const int err = errno;
            ::close(fd);
            return ShmResult::failure("fchmod failed: " + std::string(std::strerror(err)));
        }

        void* ptr = ::mmap(nullptr, expected_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        const int mmap_err = errno;
        ::close(fd);

        if (ptr == MAP_FAILED) {
            return ShmResult::failure("mmap failed: " + std::string(std::strerror(mmap_err)));
        }

        base_ = static_cast<uint8_t*>(ptr);
        mapped_bytes_ = expected_bytes;
        is_mmap_ = true;
        is_producer_ = true;
        shm_name_ = shm_name;

        auto* hdr = header();
        if (!needs_init) {
            const bool valid_existing =
                hdr->magic.load(std::memory_order_acquire) == kShmMagic &&
                hdr->version == kShmVersion &&
                hdr->channels == channels &&
                hdr->capacity_frames == capacity_frames &&
                hdr->capacity_mask == (capacity_frames - 1u);
            if (!valid_existing) {
                needs_init = true;
            }
        }

        if (needs_init) {
            std::memset(base_, 0, expected_bytes);
            auto* initialized = new (base_) ShmRingBufferHeader();
            initialized->version = kShmVersion;
            initialized->sample_rate.store(sample_rate, std::memory_order_relaxed);
            initialized->channels = channels;
            initialized->capacity_frames = capacity_frames;
            initialized->capacity_mask = capacity_frames - 1u;
            initialized->producer_state.store(static_cast<uint32_t>(ProducerState::WaitingForDevice),
                                              std::memory_order_relaxed);
            initialized->producer_epoch.store(1u, std::memory_order_relaxed);
            initialized->producer_heartbeat_ns.store(monotonic_time_ns(), std::memory_order_relaxed);
            initialized->write_frame.store(0u, std::memory_order_relaxed);
            initialized->read_frame.store(0u, std::memory_order_relaxed);
            // Publish header last with release semantics so consumers see initialized metadata.
            initialized->magic.store(kShmMagic, std::memory_order_release);
        } else {
            // Re-attaching to an existing live segment: keep consumer's read_frame intact
            // and align write_frame to at least read_frame so the buffer starts clean.
            const uint64_t r = hdr->read_frame.load(std::memory_order_acquire);
            const uint64_t w = hdr->write_frame.load(std::memory_order_relaxed);
            if (w < r) {
                hdr->write_frame.store(r, std::memory_order_release);
            }
            hdr->producer_epoch.fetch_add(1u, std::memory_order_acq_rel);
            hdr->producer_state.store(static_cast<uint32_t>(ProducerState::WaitingForDevice),
                                      std::memory_order_release);
            hdr->producer_heartbeat_ns.store(monotonic_time_ns(), std::memory_order_release);
        }

        return ShmResult::success();
    }

    // Consumer: opens an existing POSIX shared memory ring buffer (read-write for read_frame updates).
    ShmResult open_consumer(const std::string& shm_name = kDefaultShmName) {
        close();

        if (shm_name.empty() || shm_name[0] != '/') {
            return ShmResult::failure("SHM name must start with '/' (got '" + shm_name + "')");
        }

        int fd = ::shm_open(shm_name.c_str(), O_RDWR, 0);
        if (fd < 0) {
            return ShmResult::failure("shm_open('" + shm_name + "') failed: " + std::strerror(errno));
        }

        struct stat st {};
        if (::fstat(fd, &st) != 0) {
            const int err = errno;
            ::close(fd);
            return ShmResult::failure("fstat failed: " + std::string(std::strerror(err)));
        }

        if (static_cast<std::size_t>(st.st_size) < sizeof(ShmRingBufferHeader)) {
            ::close(fd);
            return ShmResult::failure("SHM segment smaller than header");
        }

        const std::size_t total_size = static_cast<std::size_t>(st.st_size);
        void* ptr = ::mmap(nullptr, total_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        const int mmap_err = errno;
        ::close(fd);

        if (ptr == MAP_FAILED) {
            return ShmResult::failure("mmap failed: " + std::string(std::strerror(mmap_err)));
        }

        base_ = static_cast<uint8_t*>(ptr);
        mapped_bytes_ = total_size;
        is_mmap_ = true;
        is_producer_ = false;
        shm_name_ = shm_name;

        const auto* hdr = header();
        if (hdr->magic.load(std::memory_order_acquire) != kShmMagic) {
            close();
            return ShmResult::failure("Invalid SHM magic (producer not initialized)");
        }
        if (hdr->version != kShmVersion) {
            close();
            return ShmResult::failure("Unsupported SHM protocol version");
        }
        if (!is_power_of_two(hdr->capacity_frames) ||
            hdr->capacity_mask != (hdr->capacity_frames - 1u) ||
            hdr->channels == 0 ||
            hdr->sample_rate.load(std::memory_order_acquire) == 0) {
            close();
            return ShmResult::failure("Corrupt SHM header metadata");
        }
        if (total_size < shm_total_bytes(hdr->capacity_frames, hdr->channels)) {
            close();
            return ShmResult::failure("SHM segment truncated relative to header capacity");
        }

        return ShmResult::success();
    }

    // Heap-backed ring buffer for unit testing without touching /dev/shm.
    ShmResult create_local_for_test(
        uint32_t sample_rate = kDefaultSampleRate,
        uint32_t channels = kDefaultChannels,
        uint32_t capacity_frames = kDefaultCapacityFrames) {
        close();
        if (!is_power_of_two(capacity_frames) || sample_rate == 0 || channels == 0) {
            return ShmResult::failure("Invalid test ring buffer parameters");
        }
        const std::size_t bytes = shm_total_bytes(capacity_frames, channels);
        base_ = static_cast<uint8_t*>(::operator new(bytes, std::align_val_t(kCacheLineSize)));
        std::memset(base_, 0, bytes);
        mapped_bytes_ = bytes;
        is_mmap_ = false;
        is_producer_ = true;

        auto* hdr = new (base_) ShmRingBufferHeader();
        hdr->version = kShmVersion;
        hdr->sample_rate.store(sample_rate, std::memory_order_relaxed);
        hdr->channels = channels;
        hdr->capacity_frames = capacity_frames;
        hdr->capacity_mask = capacity_frames - 1u;
        hdr->producer_state.store(static_cast<uint32_t>(ProducerState::Streaming),
                                  std::memory_order_relaxed);
        hdr->producer_epoch.store(1u, std::memory_order_relaxed);
        hdr->producer_heartbeat_ns.store(monotonic_time_ns(), std::memory_order_relaxed);
        hdr->magic.store(kShmMagic, std::memory_order_release);
        return ShmResult::success();
    }

    void close() noexcept {
        if (base_ != nullptr) {
            if (is_producer_) {
                header()->producer_state.store(static_cast<uint32_t>(ProducerState::Stopped),
                                               std::memory_order_release);
            }
            if (is_mmap_) {
                ::munmap(base_, mapped_bytes_);
            } else {
                ::operator delete(base_, std::align_val_t(kCacheLineSize));
            }
            base_ = nullptr;
            mapped_bytes_ = 0;
            is_mmap_ = false;
            is_producer_ = false;
        }
    }

    static bool unlink_shm(const std::string& shm_name = kDefaultShmName) noexcept {
        return ::shm_unlink(shm_name.c_str()) == 0;
    }

    bool is_open() const noexcept { return base_ != nullptr; }
    const std::string& shm_name() const noexcept { return shm_name_; }

    ShmRingBufferHeader* header() noexcept {
        return reinterpret_cast<ShmRingBufferHeader*>(base_);
    }
    const ShmRingBufferHeader* header() const noexcept {
        return reinterpret_cast<const ShmRingBufferHeader*>(base_);
    }

    float* sample_data() noexcept {
        return reinterpret_cast<float*>(base_ + sizeof(ShmRingBufferHeader));
    }
    const float* sample_data() const noexcept {
        return reinterpret_cast<const float*>(base_ + sizeof(ShmRingBufferHeader));
    }

    uint32_t sample_rate() const noexcept {
        return header()->sample_rate.load(std::memory_order_acquire);
    }
    void set_sample_rate(uint32_t rate) noexcept {
        if (rate != 0u) {
            header()->sample_rate.store(rate, std::memory_order_release);
        }
    }
    uint32_t channels() const noexcept { return header()->channels; }
    uint32_t capacity_frames() const noexcept { return header()->capacity_frames; }

    // --- Producer API (lock-free, RT-safe) ---

    std::size_t writable_frames() const noexcept {
        const auto* hdr = header();
        const uint64_t w = hdr->write_frame.load(std::memory_order_relaxed);
        const uint64_t r = hdr->read_frame.load(std::memory_order_acquire);
        const uint64_t used = (w >= r) ? (w - r) : 0u;
        if (used >= hdr->capacity_frames) {
            return 0u;
        }
        return static_cast<std::size_t>(hdr->capacity_frames - used);
    }

    // Writes up to frame_count interleaved float frames into the ring buffer.
    // Returns the number of frames written; drops excess frames and increments overrun_count.
    std::size_t write_interleaved(const float* interleaved_frames, std::size_t frame_count) noexcept {
        if (frame_count == 0u) {
            return 0u;
        }

        auto* hdr = header();
        const uint32_t ch = hdr->channels;
        const uint32_t cap = hdr->capacity_frames;
        const uint32_t mask = hdr->capacity_mask;

        const uint64_t w = hdr->write_frame.load(std::memory_order_relaxed);
        const uint64_t r = hdr->read_frame.load(std::memory_order_acquire);
        const uint64_t used = (w >= r) ? (w - r) : 0u;
        const std::size_t free_frames = (used >= cap) ? 0u : static_cast<std::size_t>(cap - used);

        const std::size_t to_write = std::min(frame_count, free_frames);
        if (to_write > 0u) {
            const std::size_t start_idx = static_cast<std::size_t>(w & mask);
            const std::size_t first_part = std::min(to_write, static_cast<std::size_t>(cap) - start_idx);
            const std::size_t second_part = to_write - first_part;

            float* dst = sample_data();
            std::memcpy(dst + start_idx * ch,
                        interleaved_frames,
                        first_part * ch * sizeof(float));

            if (second_part > 0u) {
                std::memcpy(dst,
                            interleaved_frames + first_part * ch,
                            second_part * ch * sizeof(float));
            }

            hdr->write_frame.store(w + to_write, std::memory_order_release);
            hdr->total_written_frames.fetch_add(to_write, std::memory_order_relaxed);
        }

        if (to_write < frame_count) {
            hdr->overrun_count.fetch_add(frame_count - to_write, std::memory_order_relaxed);
        }

        return to_write;
    }

    void set_producer_state(ProducerState state) noexcept {
        header()->producer_state.store(static_cast<uint32_t>(state), std::memory_order_release);
    }

    ProducerState producer_state() const noexcept {
        return static_cast<ProducerState>(
            header()->producer_state.load(std::memory_order_acquire));
    }

    void touch_producer_heartbeat() noexcept {
        header()->producer_heartbeat_ns.store(monotonic_time_ns(), std::memory_order_release);
    }

    void bump_producer_epoch() noexcept {
        header()->producer_epoch.fetch_add(1u, std::memory_order_acq_rel);
    }

    // --- Consumer API (lock-free, RT-safe) ---

    std::size_t readable_frames() const noexcept {
        const auto* hdr = header();
        const uint64_t w = hdr->write_frame.load(std::memory_order_acquire);
        const uint64_t r = hdr->read_frame.load(std::memory_order_relaxed);
        if (w <= r) {
            return 0u;
        }
        const uint64_t diff = w - r;
        return static_cast<std::size_t>(
            std::min<uint64_t>(diff, static_cast<uint64_t>(hdr->capacity_frames)));
    }

    // Reads up to frame_count interleaved float frames from the ring buffer.
    // Returns the number of frames actually read.
    std::size_t read_interleaved(float* out_interleaved, std::size_t frame_count) noexcept {
        if (frame_count == 0u) {
            return 0u;
        }

        auto* hdr = header();
        const uint32_t ch = hdr->channels;
        const uint32_t cap = hdr->capacity_frames;
        const uint32_t mask = hdr->capacity_mask;

        const uint64_t w = hdr->write_frame.load(std::memory_order_acquire);
        const uint64_t r = hdr->read_frame.load(std::memory_order_relaxed);
        const uint64_t avail = (w > r) ? (w - r) : 0u;

        const std::size_t to_read = std::min<std::size_t>(frame_count, static_cast<std::size_t>(avail));
        if (to_read > 0u) {
            const std::size_t start_idx = static_cast<std::size_t>(r & mask);
            const std::size_t first_part = std::min(to_read, static_cast<std::size_t>(cap) - start_idx);
            const std::size_t second_part = to_read - first_part;

            const float* src = sample_data();
            std::memcpy(out_interleaved,
                        src + start_idx * ch,
                        first_part * ch * sizeof(float));

            if (second_part > 0u) {
                std::memcpy(out_interleaved + first_part * ch,
                            src,
                            second_part * ch * sizeof(float));
            }

            hdr->read_frame.store(r + to_read, std::memory_order_release);
            hdr->total_read_frames.fetch_add(to_read, std::memory_order_relaxed);
        }

        if (to_read < frame_count) {
            hdr->underrun_count.fetch_add(frame_count - to_read, std::memory_order_relaxed);
        }

        return to_read;
    }

    // Reads up to frame_count stereo frames directly into separate left/right buffers (for LV2 run()).
    std::size_t read_planar_stereo(float* out_left, float* out_right, std::size_t frame_count) noexcept {
        if (frame_count == 0u) {
            return 0u;
        }

        auto* hdr = header();
        if (hdr->channels != 2u) {
            return 0u;
        }

        const uint32_t cap = hdr->capacity_frames;
        const uint32_t mask = hdr->capacity_mask;

        const uint64_t w = hdr->write_frame.load(std::memory_order_acquire);
        const uint64_t r = hdr->read_frame.load(std::memory_order_relaxed);
        const uint64_t avail = (w > r) ? (w - r) : 0u;

        const std::size_t to_read = std::min<std::size_t>(frame_count, static_cast<std::size_t>(avail));
        if (to_read > 0u) {
            const float* src = sample_data();
            const std::size_t start_idx = static_cast<std::size_t>(r & mask);
            const std::size_t first_part = std::min(to_read, static_cast<std::size_t>(cap) - start_idx);
            const std::size_t second_part = to_read - first_part;

            const float* p1 = src + start_idx * 2u;
            for (std::size_t i = 0; i < first_part; ++i) {
                out_left[i] = p1[i * 2u];
                out_right[i] = p1[i * 2u + 1u];
            }

            const float* p2 = src;
            for (std::size_t i = 0; i < second_part; ++i) {
                out_left[first_part + i] = p2[i * 2u];
                out_right[first_part + i] = p2[i * 2u + 1u];
            }

            hdr->read_frame.store(r + to_read, std::memory_order_release);
            hdr->total_read_frames.fetch_add(to_read, std::memory_order_relaxed);
        }

        if (to_read < frame_count) {
            hdr->underrun_count.fetch_add(frame_count - to_read, std::memory_order_relaxed);
        }

        return to_read;
    }

    // Consumer fast-forward: discards buffered audio older than keep_frames.
    // Call when consumer connects/activates or wants to drop accumulated latency.
    uint64_t skip_to_latest(std::size_t keep_frames = 0u) noexcept {
        auto* hdr = header();
        const uint64_t w = hdr->write_frame.load(std::memory_order_acquire);
        const uint64_t r = hdr->read_frame.load(std::memory_order_relaxed);
        const uint64_t target = (w > keep_frames) ? (w - keep_frames) : 0u;
        if (target > r) {
            hdr->read_frame.store(target, std::memory_order_release);
            return target - r;
        }
        return 0u;
    }

    void touch_consumer_heartbeat() noexcept {
        header()->consumer_heartbeat_ns.store(monotonic_time_ns(), std::memory_order_release);
    }

private:
    uint8_t* base_{nullptr};
    std::size_t mapped_bytes_{0};
    bool is_mmap_{false};
    bool is_producer_{false};
    std::string shm_name_;
};

} // namespace btai
