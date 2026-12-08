#pragma once

#include "audio_source.hpp"

#include <string>

#ifdef BTAI_HAVE_ALSA
#include <alsa/asoundlib.h>
#endif

namespace btai {

// Linux ALSA capture source targeting BlueALSA A2DP Sink PCM (e.g. "btai_in" or "auto").
// Uses ALSA's "plug" layer to convert incoming Bluetooth formats (S16_LE / 44.1 kHz)
// to 48 kHz stereo float32 automatically.
class AlsaAudioSource final : public AudioSource {
public:
    explicit AlsaAudioSource(std::string device_name);
    ~AlsaAudioSource() override;

    std::string description() const override;
    bool open(uint32_t sample_rate,
              uint32_t channels,
              uint32_t period_frames,
              std::string& error) override;
    void close() noexcept override;
    ReadStatus read_frames(float* interleaved_out, std::size_t max_frames) override;

private:
    bool try_open_device(const std::string& pcm_name,
                         uint32_t sample_rate,
                         uint32_t channels,
                         uint32_t period_frames,
                         std::string& error);

    std::string requested_device_;
    std::string active_device_;

#ifdef BTAI_HAVE_ALSA
    uint32_t sample_rate_{48000};
    uint32_t channels_{2};
    uint32_t period_frames_{256};
    snd_pcm_t* pcm_{nullptr};
#endif
};

} // namespace btai
