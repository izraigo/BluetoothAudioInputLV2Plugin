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
// Suppress repetitive ALSA stderr messages when opening/closing capture streams.
void silent_alsa_error_handler(const char*, int, const char*, int, const char*, ...) {}

// Scans ALSA PCM hints for any currently active BlueALSA A2DP capture PCM
// (fallback when /etc/alsa/conf.d/99-btai-bluealsa.conf is not installed).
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

uint32_t AlsaAudioSource::active_sample_rate() const noexcept {
#ifdef BTAI_HAVE_ALSA
    return sample_rate_;
#else
    return 48000u;
#endif
}

uint32_t AlsaAudioSource::active_period_frames() const noexcept {
#ifdef BTAI_HAVE_ALSA
    return period_frames_;
#else
    return 256u;
#endif
}

bool AlsaAudioSource::uses_bluealsa_watcher() const noexcept {
    return requested_device_ == "auto" ||
           requested_device_ == "btai_in" ||
           requested_device_.find("bluealsa") != std::string::npos;
}

#ifdef BTAI_HAVE_ALSA

bool AlsaAudioSource::try_open_device(const std::string& pcm_name,
                                      uint32_t sample_rate,
                                      uint32_t channels,
                                      uint32_t period_frames,
                                      int& open_rc,
                                      std::string& error) {
    close();

    snd_pcm_t* handle = nullptr;
    int rc = snd_pcm_open(&handle, pcm_name.c_str(), SND_PCM_STREAM_CAPTURE, 0);
    open_rc = rc;
    if (rc < 0) {
        error = "snd_pcm_open('" + pcm_name + "') failed: " + snd_strerror(rc);
        return false;
    }

    snd_pcm_hw_params_t* hw = nullptr;
    snd_pcm_hw_params_alloca(&hw);

    rc = snd_pcm_hw_params_any(handle, hw);
    if (rc < 0) {
        open_rc = rc;
        error = std::string("snd_pcm_hw_params_any failed: ") + snd_strerror(rc);
        snd_pcm_close(handle);
        return false;
    }

    // Disable ALSA's software rate resampler so BlueALSA opens at the phone's native A2DP
    // sample rate (e.g. 44.1 kHz or 48 kHz). This avoids ALSA pcm_rate calling sw_params()
    // on every period (which causes BlueALSA debug spam in journald) and lets the LV2
    // plugin's cubic Hermite resampler convert directly to the PiPedal host rate in one pass.
    snd_pcm_hw_params_set_rate_resample(handle, hw, 0);

    rc = snd_pcm_hw_params_set_access(handle, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
    if (rc < 0) {
        open_rc = rc;
        error = std::string("Failed to set interleaved access: ") + snd_strerror(rc);
        snd_pcm_close(handle);
        return false;
    }

    rc = snd_pcm_hw_params_set_format(handle, hw, SND_PCM_FORMAT_FLOAT_LE);
    if (rc < 0) {
        open_rc = rc;
        error = std::string("Failed to set FLOAT_LE format (ensure ALSA 'plug' wrapper is used): ") +
                snd_strerror(rc);
        snd_pcm_close(handle);
        return false;
    }

    rc = snd_pcm_hw_params_set_channels(handle, hw, channels);
    if (rc < 0) {
        open_rc = rc;
        error = std::string("Failed to set channels: ") + snd_strerror(rc);
        snd_pcm_close(handle);
        return false;
    }

    unsigned int actual_rate = sample_rate;
    rc = snd_pcm_hw_params_set_rate_near(handle, hw, &actual_rate, nullptr);
    if (rc < 0) {
        open_rc = rc;
        error = std::string("Failed to set sample rate: ") + snd_strerror(rc);
        snd_pcm_close(handle);
        return false;
    }

    snd_pcm_uframes_t period = period_frames;
    rc = snd_pcm_hw_params_set_period_size_near(handle, hw, &period, nullptr);
    if (rc < 0) {
        open_rc = rc;
        error = std::string("Failed to set period size: ") + snd_strerror(rc);
        snd_pcm_close(handle);
        return false;
    }

    snd_pcm_uframes_t buffer_size = std::max<snd_pcm_uframes_t>(period * 4u, 4096u);
    rc = snd_pcm_hw_params_set_buffer_size_near(handle, hw, &buffer_size);
    if (rc < 0) {
        open_rc = rc;
        error = std::string("Failed to set buffer size: ") + snd_strerror(rc);
        snd_pcm_close(handle);
        return false;
    }

    rc = snd_pcm_hw_params(handle, hw);
    if (rc < 0) {
        open_rc = rc;
        error = std::string("snd_pcm_hw_params failed: ") + snd_strerror(rc);
        snd_pcm_close(handle);
        return false;
    }

    rc = snd_pcm_prepare(handle);
    if (rc < 0) {
        open_rc = rc;
        error = std::string("snd_pcm_prepare failed: ") + snd_strerror(rc);
        snd_pcm_close(handle);
        return false;
    }

    rc = snd_pcm_start(handle);
    if (rc < 0) {
        open_rc = rc;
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
    waiting_for_bluealsa_device_ = false;

    // Avoid touching ALSA / BlueALSA PCM plugin at all when no Bluetooth A2DP device is connected.
    // This completely prevents libasound_module_pcm_bluealsa.so from spamming journald.
    if (uses_bluealsa_watcher() && watcher_.init()) {
        if (!watcher_.has_a2dp_sink_source()) {
            waiting_for_bluealsa_device_ = true;
            error = "No Bluetooth A2DP device connected";
            return false;
        }
    }

    int open_rc = 0;
    if (requested_device_ != "auto") {
        return try_open_device(requested_device_, sample_rate, channels, period_frames, open_rc, error);
    }

    // Auto discovery priority:
    //   1. Configured named PCM "btai_in" (from /etc/alsa/conf.d/99-btai-bluealsa.conf)
    //   2. Only if "btai_in" is not defined (-ENOENT), fall back to direct wildcard or ALSA hints.
    std::string last_error;
    if (try_open_device("btai_in", sample_rate, channels, period_frames, open_rc, last_error)) {
        return true;
    }

    // If btai_in exists and reached BlueALSA (-ENODEV / -EBUSY), don't hammer BlueALSA
    // with duplicate wildcard open attempts in the same cycle.
    if (open_rc != -ENOENT) {
        error = last_error;
        return false;
    }

    std::vector<std::string> fallbacks = {
        "plug:'bluealsa:DEV=00:00:00:00:00:00,PROFILE=a2dp'",
    };
    auto discovered = discover_bluealsa_a2dp_pcms();
    fallbacks.insert(fallbacks.end(), discovered.begin(), discovered.end());

    for (const auto& candidate : fallbacks) {
        if (try_open_device(candidate, sample_rate, channels, period_frames, open_rc, last_error)) {
            return true;
        }
    }

    error = last_error.empty() ? "No active BlueALSA A2DP capture device found" : last_error;
    return false;
}

WaitResult AlsaAudioSource::wait_for_available(uint32_t timeout_ms) {
    if (!waiting_for_bluealsa_device_ || !watcher_.is_available()) {
        return WaitResult::NotSupported;
    }
    if (watcher_.wait_for_device_event(timeout_ms)) {
        waiting_for_bluealsa_device_ = false;
        return WaitResult::ReadyToRetry;
    }
    return WaitResult::StillWaiting;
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

bool AlsaAudioSource::try_open_device(const std::string&, uint32_t, uint32_t, uint32_t, int& open_rc, std::string& error) {
    open_rc = -ENOSYS;
    error = "ALSA support was not compiled in (Linux libasound2-dev required)";
    return false;
}

bool AlsaAudioSource::open(uint32_t, uint32_t, uint32_t, std::string& error) {
    error = "ALSA support is not available on this platform. Use --source tone for local testing.";
    return false;
}

WaitResult AlsaAudioSource::wait_for_available(uint32_t) {
    return WaitResult::NotSupported;
}

void AlsaAudioSource::close() noexcept {}

ReadStatus AlsaAudioSource::read_frames(float*, std::size_t) {
    return {ReadStatus::Kind::FatalError, 0, "ALSA support is not compiled in"};
}

#endif

} // namespace btai
