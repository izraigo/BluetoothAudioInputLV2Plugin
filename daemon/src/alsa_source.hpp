#pragma once

#include "audio_source.hpp"
#include "bluealsa_watcher.hpp"

#include <string>

#ifdef BTAI_HAVE_ALSA
#include <alsa/asoundlib.h>
#endif

namespace btai {

// Linux ALSA capture source targeting BlueALSA A2DP Sink PCM (e.g. "btai_in" or "auto").
// Uses ALSA's "plug" layer to convert incoming Bluetooth formats (S16_LE / 44.1 kHz)
// to 48 kHz stereo float32 automatically.
// When compiled with libsystemd, uses D-Bus (BlueAlsaWatcher) to wait passively for
// Bluetooth A2DP connections without polling ALSA or spamming journald.
class AlsaAudioSource final : public AudioSource {
public:
    explicit AlsaAudioSource(std::string device_name);
    ~AlsaAudioSource() override;

    std::string description() const override;
    uint32_t active_sample_rate() const noexcept override;
    uint32_t active_period_frames() const noexcept override;
    bool open(uint32_t sample_rate,
              uint32_t channels,
              uint32_t period_frames,
              std::string& error) override;
    void close() noexcept override;
    WaitResult wait_for_available(uint32_t timeout_ms) override;
    ReadStatus read_frames(float* interleaved_out, std::size_t max_frames) override;

private:
    bool uses_bluealsa_watcher() const noexcept;
    bool try_open_device(const std::string& pcm_name,
                         uint32_t sample_rate,
                         uint32_t channels,
                         uint32_t period_frames,
                         int& open_rc,
                         std::string& error);

    std::string requested_device_;
    std::string active_device_;

#ifdef BTAI_HAVE_ALSA
    BlueAlsaWatcher watcher_;
    bool waiting_for_bluealsa_device_{false};
    uint32_t sample_rate_{48000};
    uint32_t channels_{2};
    uint32_t period_frames_{256};
    snd_pcm_t* pcm_{nullptr};
#endif
};

} // namespace btai
