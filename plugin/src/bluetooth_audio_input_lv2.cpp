#include "bt_audio_engine.hpp"
#include "btai/shm_ring_buffer.hpp"

#include <lv2/core/lv2.h>

#include <cstdint>
#include <new>

namespace {

constexpr char kPluginUri[] =
    "https://github.com/izraigo/BluetoothAudioInputLV2Plugin#bt-audio-input";

enum PortIndex : uint32_t {
    kPortInL = 0,
    kPortInR = 1,
    kPortOutL = 2,
    kPortOutR = 3,
    kPortBtLevel = 4,
};

struct BluetoothAudioInputPlugin {
    btai::ShmRingBuffer ring;
    btai::BtAudioEngine engine;

    const float* in_l{nullptr};
    const float* in_r{nullptr};
    float* out_l{nullptr};
    float* out_r{nullptr};
    const float* bt_level{nullptr};

    double sample_rate{48000.0};
    uint64_t reconnect_samples{0};

    explicit BluetoothAudioInputPlugin(double rate)
        : engine(rate), sample_rate(rate) {
        if (ring.open_consumer(btai::kDefaultShmName).ok) {
            engine.sync_on_activate(ring);
        }
    }
};

LV2_Handle lv2_instantiate(const LV2_Descriptor*,
                           double rate,
                           const char*,
                           const LV2_Feature* const*) {
    return new (std::nothrow) BluetoothAudioInputPlugin(rate);
}

void lv2_connect_port(LV2_Handle instance, uint32_t port, void* data) {
    auto* self = static_cast<BluetoothAudioInputPlugin*>(instance);
    switch (static_cast<PortIndex>(port)) {
        case kPortInL:
            self->in_l = static_cast<const float*>(data);
            break;
        case kPortInR:
            self->in_r = static_cast<const float*>(data);
            break;
        case kPortOutL:
            self->out_l = static_cast<float*>(data);
            break;
        case kPortOutR:
            self->out_r = static_cast<float*>(data);
            break;
        case kPortBtLevel:
            self->bt_level = static_cast<const float*>(data);
            break;
    }
}

void lv2_activate(LV2_Handle instance) {
    auto* self = static_cast<BluetoothAudioInputPlugin*>(instance);
    if (!self->ring.is_open()) {
        self->ring.open_consumer(btai::kDefaultShmName);
    }
    self->engine.sync_on_activate(self->ring);
    self->reconnect_samples = 0;
}

void lv2_run(LV2_Handle instance, uint32_t n_samples) {
    auto* self = static_cast<BluetoothAudioInputPlugin*>(instance);
    if (self->out_l == nullptr || self->out_r == nullptr) {
        return;
    }

    // If bt-audio-daemon had not created /dev/shm/bt_audio_input_shm yet at instantiate/activate,
    // retry attaching at most once every ~2 seconds. Once attached, run() makes zero syscalls.
    if (!self->ring.is_open()) {
        self->reconnect_samples += n_samples;
        const uint64_t retry_interval = static_cast<uint64_t>(self->sample_rate * 2.0);
        if (self->reconnect_samples >= retry_interval) {
            self->reconnect_samples = 0;
            if (self->ring.open_consumer(btai::kDefaultShmName).ok) {
                self->engine.sync_on_activate(self->ring);
            }
        }
    }

    const float level_db = (self->bt_level != nullptr) ? *self->bt_level : 0.0f;
    self->engine.process(&self->ring,
                         self->in_l,
                         self->in_r,
                         self->out_l,
                         self->out_r,
                         n_samples,
                         level_db);
}

void lv2_deactivate(LV2_Handle instance) {
    auto* self = static_cast<BluetoothAudioInputPlugin*>(instance);
    self->engine.reset();
}

void lv2_cleanup(LV2_Handle instance) {
    auto* self = static_cast<BluetoothAudioInputPlugin*>(instance);
    delete self;
}

const void* lv2_extension_data(const char*) {
    return nullptr;
}

const LV2_Descriptor kDescriptor = {
    kPluginUri,
    lv2_instantiate,
    lv2_connect_port,
    lv2_activate,
    lv2_run,
    lv2_deactivate,
    lv2_cleanup,
    lv2_extension_data,
};

} // namespace

extern "C" {

LV2_SYMBOL_EXPORT const LV2_Descriptor* lv2_descriptor(uint32_t index) {
    return (index == 0) ? &kDescriptor : nullptr;
}

} // extern "C"
