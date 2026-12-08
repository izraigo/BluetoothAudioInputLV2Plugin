#include "btai/shm_ring_buffer.hpp"

#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

void require(bool condition, const char* msg) {
    if (!condition) {
        std::cerr << "TEST FAILED: " << msg << "\n";
        std::exit(1);
    }
}

void test_wraparound_interleaved() {
    btai::ShmRingBuffer rb;
    require(rb.create_local_for_test(48000, 2, 16).ok, "create_local_for_test");

    // Write 10 frames, read 10 frames to move cursor to 10 (near wrap boundary 16).
    std::vector<float> in(20);
    for (std::size_t i = 0; i < 10; ++i) {
        in[i * 2] = static_cast<float>(i);
        in[i * 2 + 1] = static_cast<float>(i) + 0.5f;
    }
    require(rb.write_interleaved(in.data(), 10) == 10, "first write 10");
    require(rb.readable_frames() == 10, "readable 10");

    std::vector<float> out(20, -1.0f);
    require(rb.read_interleaved(out.data(), 10) == 10, "first read 10");
    require(out == in, "first read matches");
    require(rb.readable_frames() == 0, "readable 0");

    // Now write 12 frames starting at index 10 -> wraps across 16 (6 frames at end + 6 at start).
    std::vector<float> in2(24);
    for (std::size_t i = 0; i < 12; ++i) {
        in2[i * 2] = 100.0f + static_cast<float>(i);
        in2[i * 2 + 1] = 200.0f + static_cast<float>(i);
    }
    require(rb.write_interleaved(in2.data(), 12) == 12, "wrap write 12");
    require(rb.readable_frames() == 12, "readable 12");

    std::vector<float> out2(24, -1.0f);
    require(rb.read_interleaved(out2.data(), 12) == 12, "wrap read 12");
    require(out2 == in2, "wrap read matches");
}

void test_planar_stereo_wraparound() {
    btai::ShmRingBuffer rb;
    require(rb.create_local_for_test(48000, 2, 16).ok, "create_local_for_test planar");

    // Advance cursor to 12.
    std::vector<float> dummy(24, 0.0f);
    require(rb.write_interleaved(dummy.data(), 12) == 12, "prime write");
    require(rb.read_interleaved(dummy.data(), 12) == 12, "prime read");

    // Write 10 stereo frames wrapping across boundary (4 + 6).
    std::vector<float> interleaved(20);
    for (std::size_t i = 0; i < 10; ++i) {
        interleaved[i * 2] = static_cast<float>(i + 1);
        interleaved[i * 2 + 1] = -static_cast<float>(i + 1);
    }
    require(rb.write_interleaved(interleaved.data(), 10) == 10, "write planar test");

    std::vector<float> left(10, 0.0f);
    std::vector<float> right(10, 0.0f);
    require(rb.read_planar_stereo(left.data(), right.data(), 10) == 10, "read_planar_stereo");

    for (std::size_t i = 0; i < 10; ++i) {
        require(left[i] == static_cast<float>(i + 1), "left channel match");
        require(right[i] == -static_cast<float>(i + 1), "right channel match");
    }
}

void test_overrun_underrun_and_skip() {
    btai::ShmRingBuffer rb;
    require(rb.create_local_for_test(48000, 2, 16).ok, "create_local_for_test overrun");

    std::vector<float> data(40, 1.0f);
    // Attempting to write 20 into capacity 16 writes 16 and records 4 overrun frames.
    require(rb.write_interleaved(data.data(), 20) == 16, "capped write 16");
    require(rb.header()->overrun_count.load() == 4, "overrun count == 4");
    require(rb.writable_frames() == 0, "writable == 0");

    // Skip to latest keeping 4 frames.
    const uint64_t skipped = rb.skip_to_latest(4);
    require(skipped == 12, "skipped 12 frames");
    require(rb.readable_frames() == 4, "4 frames remain");

    // Attempt to read 10 frames -> reads 4 and records 6 underrun frames.
    std::vector<float> out(20, 0.0f);
    require(rb.read_interleaved(out.data(), 10) == 4, "partial read 4");
    require(rb.header()->underrun_count.load() == 6, "underrun count == 6");
}

void test_posix_shm_and_producer_reconnect() {
    const std::string shm_name = "/btai_test_" + std::to_string(::getpid());
    btai::ShmRingBuffer::unlink_shm(shm_name);

    btai::ShmRingBuffer producer;
    auto res = producer.open_or_create_producer(shm_name, 48000, 2, 1024, 0666);
    require(res.ok, ("producer open failed: " + res.error).c_str());

    btai::ShmRingBuffer consumer;
    res = consumer.open_consumer(shm_name);
    require(res.ok, ("consumer open failed: " + res.error).c_str());

    const uint64_t epoch1 = consumer.header()->producer_epoch.load();
    std::vector<float> in = {0.25f, -0.25f, 0.5f, -0.5f};
    require(producer.write_interleaved(in.data(), 2) == 2, "posix write 2");

    std::vector<float> out(4, 0.0f);
    require(consumer.read_interleaved(out.data(), 2) == 2, "posix read 2");
    require(out == in, "posix data match");

    // Simulate daemon restart while consumer stays mapped to the same POSIX SHM segment.
    producer.close();
    require(consumer.producer_state() == btai::ProducerState::Stopped, "state stopped after close");

    res = producer.open_or_create_producer(shm_name, 48000, 2, 1024, 0666);
    require(res.ok, ("producer re-open failed: " + res.error).c_str());
    require(consumer.header()->producer_epoch.load() == epoch1 + 1, "epoch incremented on re-attach");

    std::vector<float> in2 = {0.75f, -0.75f, 1.0f, -1.0f};
    require(producer.write_interleaved(in2.data(), 2) == 2, "post-restart write");
    require(consumer.read_interleaved(out.data(), 2) == 2, "post-restart read");
    require(out == in2, "post-restart data match");

    consumer.close();
    producer.close();
    btai::ShmRingBuffer::unlink_shm(shm_name);
}

void test_concurrent_spsc_stress() {
    btai::ShmRingBuffer rb;
    require(rb.create_local_for_test(48000, 2, 1024).ok, "create stress ring");

    constexpr uint64_t kTotalFrames = 500'000;
    constexpr std::size_t kChunk = 128;

    std::thread producer_thread([&] {
        std::vector<float> buf(kChunk * 2);
        uint64_t seq = 0;
        while (seq < kTotalFrames) {
            const std::size_t n = static_cast<std::size_t>(
                std::min<uint64_t>(kChunk, kTotalFrames - seq));
            for (std::size_t i = 0; i < n; ++i) {
                const float val = static_cast<float>((seq + i) & 0xFFFFu);
                buf[i * 2] = val;
                buf[i * 2 + 1] = -val;
            }
            std::size_t offset = 0;
            while (offset < n) {
                const std::size_t w = rb.write_interleaved(buf.data() + offset * 2, n - offset);
                if (w == 0) {
                    std::this_thread::yield();
                } else {
                    offset += w;
                }
            }
            seq += n;
        }
    });

    std::thread consumer_thread([&] {
        std::vector<float> left(kChunk);
        std::vector<float> right(kChunk);
        uint64_t seq = 0;
        while (seq < kTotalFrames) {
            const std::size_t n = static_cast<std::size_t>(
                std::min<uint64_t>(kChunk, kTotalFrames - seq));
            const std::size_t r = rb.read_planar_stereo(left.data(), right.data(), n);
            if (r == 0) {
                std::this_thread::yield();
                continue;
            }
            for (std::size_t i = 0; i < r; ++i) {
                const float expected = static_cast<float>((seq + i) & 0xFFFFu);
                require(left[i] == expected, "stress left sample mismatch");
                require(right[i] == -expected, "stress right sample mismatch");
            }
            seq += r;
        }
    });

    producer_thread.join();
    consumer_thread.join();
    require(rb.readable_frames() == 0, "stress ring drained cleanly");
}

} // namespace

int main(int argc, char** argv) {
    bool run_posix_shm = true;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--local-only") {
            run_posix_shm = false;
        }
    }

    test_wraparound_interleaved();
    std::cout << "[PASS] test_wraparound_interleaved\n";

    test_planar_stereo_wraparound();
    std::cout << "[PASS] test_planar_stereo_wraparound\n";

    test_overrun_underrun_and_skip();
    std::cout << "[PASS] test_overrun_underrun_and_skip\n";

    test_concurrent_spsc_stress();
    std::cout << "[PASS] test_concurrent_spsc_stress (500,000 stereo frames)\n";

    if (run_posix_shm) {
        test_posix_shm_and_producer_reconnect();
        std::cout << "[PASS] test_posix_shm_and_producer_reconnect\n";
    }

    std::cout << "All ShmRingBuffer tests passed!\n";
    return 0;
}
