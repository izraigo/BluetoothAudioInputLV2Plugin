#include "alsa_source.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <iostream>
#include <utility>
#include <vector>

namespace btai {

namespace {

#ifdef BTAI_HAVE_ALSA
// Suppress repetitive ALSA stderr messages when polling for a disconnected Bluetooth device.
void silent_alsa_error_handler(const char*, int, const char*, int, const char*, ...) {}

// Scans ALSA PCM hints for any currently active BlueALSA A2DP capture PCM
// (useful as a fallback when wildcard 00:00:00:00:00:00 or /etc/asound.conf isn't configured).
std::vector<std::string> discover_bluealsa_a2dp_pcms() {
    std::vector<std::string> found;
    void** hints = nullptr;
    if (snd_device_name_hint(-1, "pcm", &hints) != 0 || hints == nullptr) {
        return found;
    }

    for (void** it = hints; *it != nullptr; ++it) {
        char* name = snd_device_name_get_hint(*it, "NAME");
        char* ioid = snd_device_name_get_hint(*it, "IOID");

        if (name != nullptr) {
            const std::string pcm_name(name);
            const bool is_capture = (ioid == nullptr || std::strcmp(ioid, "Input") == 0);
            const bool is_bluealsa = (pcm_name.rfind("bluealsa:", 0) == 0);
            const bool is_a2dp = (pcm_name.find("PROFILE=a2dp") != std::string::npos ||
                                  pcm_name.find("profile=a2dp") != std::string::npos);

            if (is_capture && is_bluealsa && is_a2dp) {
                // Wrap in ALSA plug plugin so format/rate conversion to float32 48kHz works.
                found.push_back("plug:'" + pcm_name + "'");
            }
        }

        std::free(name);
        std::free(ioid);
    }

    snd_device_name_free_hint(hints);
    return found;
}
#endif

} // namespace

AlsaAudioSource::AlsaAudioSource(std::string device_name)
    : requested_device_(std::move(device_name)) {}

AlsaAudioSource::~AlsaAudioSource() {
    close();
}

std::string AlsaAudioSource::description() const {
    if (!active_device_.empty()) {
        return "alsa (" + active_device_ + ")";
    }
    return "alsa (" + requested_device_ + ")";
}

#ifdef BTAI_HAVE_ALSA

bool AlsaAudioSource::try_open_device(const std::string& pcm_name,
                                      uint32_t sample_rate,
                                      uint32_t channels,
                                      uint32_t period_frames,
                                      std::string& error) {
    close();

    snd_pcm_t* handle = nullptr;
    int rc = snd_pcm_open(&handle, pcm_name.c_str(), SND_PCM_STREAM_CAPTURE, 0);
    if (rc < 0) {
        error = "snd_pcm_open('" + pcm_name + "') failed: " + snd_strerror(rc);
        return false;
    }

    snd_pcm_hw_params_t* hw = nullptr;
    snd_pcm_hw_params_alloca(&hw);

    rc = snd_pcm_hw_params_any(handle, hw);
    if (rc < 0) {
        error = std::string("snd_pcm_hw_params_any failed: ") + snd_strerror(rc);
        snd_pcm_close(handle);
        return false;
    }

    // Enable software resampling in ALSA plug layer (e.g. 44.1 kHz A2DP -> 48 kHz).
    snd_pcm_hw_params_set_rate_resample(handle, hw, 1);

    rc = snd_pcm_hw_params_set_access(handle, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
    if (rc < 0) {
        error = std::string("Failed to set interleaved access: ") + snd_strerror(rc);
        snd_pcm_close(handle);
        return false;
    }

    rc = snd_pcm_hw_params_set_format(handle, hw, SND_PCM_FORMAT_FLOAT_LE);
    if (rc < 0) {
        error = std::string("Failed to set FLOAT_LE format (ensure ALSA 'plug' wrapper is used): ") +
                snd_strerror(rc);
        snd_pcm_close(handle);
        return false;
    }

    rc = snd_pcm_hw_params_set_channels(handle, hw, channels);
    if (rc < 0) {
        error = std::string("Failed to set channels: ") + snd_strerror(rc);
        snd_pcm_close(handle);
        return false;
    }

    unsigned int actual_rate = sample_rate;
    rc = snd_pcm_hw_params_set_rate_near(handle, hw, &actual_rate, nullptr);
    if (rc < 0) {
        error = std::string("Failed to set sample rate: ") + snd_strerror(rc);
        snd_pcm_close(handle);
        return false;
    }
    if (actual_rate != sample_rate) {
        std::cerr << "[bt-audio-daemon] Warning: requested " << sample_rate
                  << " Hz, ALSA negotiated " << actual_rate << " Hz on " << pcm_name << "\n";
    }

    snd_pcm_uframes_t period = period_frames;
    rc = snd_pcm_hw_params_set_period_size_near(handle, hw, &period, nullptr);
    if (rc < 0) {
        error = std::string("Failed to set period size: ") + snd_strerror(rc);
        snd_pcm_close(handle);
        return false;
    }

    snd_pcm_uframes_t buffer_size = period * 4u;
    rc = snd_pcm_hw_params_set_buffer_size_near(handle, hw, &buffer_size);
    if (rc < 0) {
        error = std::string("Failed to set buffer size: ") + snd_strerror(rc);
        snd_pcm_close(handle);
        return false;
    }

    rc = snd_pcm_hw_params(handle, hw);
    if (rc < 0) {
        error = std::string("snd_pcm_hw_params failed: ") + snd_strerror(rc);
        snd_pcm_close(handle);
        return false;
    }

    rc = snd_pcm_prepare(handle);
    if (rc < 0) {
        error = std::string("snd_pcm_prepare failed: ") + snd_strerror(rc);
        snd_pcm_close(handle);
        return false;
    }

    rc = snd_pcm_start(handle);
    if (rc < 0) {
        error = std::string("snd_pcm_start failed: ") + snd_strerror(rc);
        snd_pcm_close(handle);
        return false;
    }

    pcm_ = handle;
    active_device_ = pcm_name;
    sample_rate_ = actual_rate;
    channels_ = channels;
    period_frames_ = static_cast<uint32_t>(period);
    return true;
}

bool AlsaAudioSource::open(uint32_t sample_rate,
                           uint32_t channels,
                           uint32_t period_frames,
                           std::string& error) {
    snd_lib_error_set_handler(silent_alsa_error_handler);

    if (requested_device_ != "auto") {
        return try_open_device(requested_device_, sample_rate, channels, period_frames, error);
    }

    // Auto discovery priority:
    //   1. Configured named PCM "btai_in" (from deploy/asound.conf.btai)
    //   2. Direct BlueALSA wildcard A2DP capture wrapped in ALSA plug
    //   3. Dynamic scan of currently connected BlueALSA A2DP capture hints
    std::vector<std::string> candidates = {
        "btai_in",
        "plug:'bluealsa:DEV=00:00:00:00:00:00,PROFILE=a2dp'",
    };

    auto discovered = discover_bluealsa_a2dp_pcms();
    candidates.insert(candidates.end(), discovered.begin(), discovered.end());

    std::string last_error;
    for (const auto& candidate : candidates) {
        if (try_open_device(candidate, sample_rate, channels, period_frames, last_error)) {
            return true;
        }
    }

    error = last_error.empty() ? "No active BlueALSA A2DP capture device found" : last_error;
    return false;
}

void AlsaAudioSource::close() noexcept {
    if (pcm_ != nullptr) {
        snd_pcm_close(pcm_);
        pcm_ = nullptr;
    }
    active_device_.clear();
}

ReadStatus AlsaAudioSource::read_frames(float* interleaved_out, std::size_t max_frames) {
    if (pcm_ == nullptr) {
        return {ReadStatus::Kind::Disconnected, 0, "ALSA PCM not open"};
    }

    // For ALSA capture streams, snd_pcm_wait() will NOT auto-start a PREPARED stream;
    // ensure capture is actively running (both initially and after EPIPE/ESTRPIPE recovery).
    if (snd_pcm_state(pcm_) == SND_PCM_STATE_PREPARED) {
        const int start_rc = snd_pcm_start(pcm_);
        if (start_rc < 0) {
            if (start_rc == -EAGAIN || start_rc == -EINTR) {
                return {ReadStatus::Kind::RetryableError, 0, snd_strerror(start_rc)};
            }
            return {ReadStatus::Kind::Disconnected, 0,
                    std::string("snd_pcm_start failed: ") + snd_strerror(start_rc)};
        }
    }

    // Wait up to 200ms for audio frames so the daemon loop stays responsive to
    // SIGTERM/SIGINT and continues updating producer_heartbeat_ns while paused.
    const int wait_rc = snd_pcm_wait(pcm_, 200);
    if (wait_rc == 0) {
        return {ReadStatus::Kind::Ok, 0, {}};
    }
    if (wait_rc < 0) {
        if (wait_rc == -EINTR) {
            return {ReadStatus::Kind::RetryableError, 0, "interrupted"};
        }
        if (wait_rc == -EPIPE) {
            snd_pcm_prepare(pcm_);
            return {ReadStatus::Kind::RetryableError, 0, "ALSA overrun (EPIPE) during wait"};
        }
        if (wait_rc == -ESTRPIPE) {
            if (snd_pcm_resume(pcm_) < 0) {
                snd_pcm_prepare(pcm_);
            }
            return {ReadStatus::Kind::RetryableError, 0, "ALSA suspended (ESTRPIPE)"};
        }
        return {ReadStatus::Kind::Disconnected, 0,
                std::string("snd_pcm_wait failed: ") + snd_strerror(wait_rc)};
    }

    const snd_pcm_uframes_t to_read =
        std::min<snd_pcm_uframes_t>(max_frames, period_frames_);
    const snd_pcm_sframes_t rc = snd_pcm_readi(pcm_, interleaved_out, to_read);

    if (rc > 0) {
        return {ReadStatus::Kind::Ok, static_cast<std::size_t>(rc), {}};
    }
    if (rc == 0) {
        return {ReadStatus::Kind::Disconnected, 0, "Bluetooth stream ended (EOF)"};
    }
    if (rc == -EAGAIN || rc == -EINTR) {
        return {ReadStatus::Kind::RetryableError, 0, snd_strerror(static_cast<int>(rc))};
    }
    if (rc == -EPIPE) {
        const int prep_rc = snd_pcm_prepare(pcm_);
        if (prep_rc < 0) {
            return {ReadStatus::Kind::Disconnected, 0,
                    std::string("ALSA overrun recovery failed: ") + snd_strerror(prep_rc)};
        }
        return {ReadStatus::Kind::RetryableError, 0, "ALSA capture overrun recovered"};
    }
    if (rc == -ESTRPIPE) {
        int res_rc = snd_pcm_resume(pcm_);
        if (res_rc < 0) {
            res_rc = snd_pcm_prepare(pcm_);
        }
        if (res_rc < 0) {
            return {ReadStatus::Kind::Disconnected, 0,
                    std::string("ALSA resume failed: ") + snd_strerror(res_rc)};
        }
        return {ReadStatus::Kind::RetryableError, 0, "ALSA stream resumed"};
    }

    return {ReadStatus::Kind::Disconnected, 0,
            std::string("snd_pcm_readi failed: ") + snd_strerror(static_cast<int>(rc))};
}

#else

bool AlsaAudioSource::try_open_device(const std::string&, uint32_t, uint32_t, uint32_t, std::string& error) {
    error = "ALSA support was not compiled in (Linux libasound2-dev required)";
    return false;
}

bool AlsaAudioSource::open(uint32_t, uint32_t, uint32_t, std::string& error) {
    error = "ALSA support is not available on this platform. Use --source tone for local testing.";
    return false;
}

void AlsaAudioSource::close() noexcept {}

ReadStatus AlsaAudioSource::read_frames(float*, std::size_t) {
    return {ReadStatus::Kind::FatalError, 0, "ALSA support is not compiled in"};
}

#endif

} // namespace btai
