#pragma once

#include <cstdint>

#ifdef BTAI_HAVE_SYSTEMD
#include <systemd/sd-bus.h>
#endif

namespace btai {

// Event-driven system D-Bus watcher for BlueALSA (org.bluealsa).
// Lets bt-audio-daemon check whether an A2DP Sink capture PCM exists and sleep
// passively on sd_bus_wait() until a Bluetooth device connects — completely
// eliminating idle ALSA/BlueALSA polling and journald log spam.
class BlueAlsaWatcher {
public:
    BlueAlsaWatcher() = default;
    ~BlueAlsaWatcher();

    BlueAlsaWatcher(const BlueAlsaWatcher&) = delete;
    BlueAlsaWatcher& operator=(const BlueAlsaWatcher&) = delete;

    // Initializes system D-Bus connection & ObjectManager.InterfacesAdded subscription.
    // Returns false if D-Bus / libsystemd is unavailable (caller can fall back to polling).
    bool init();
    void close() noexcept;
    bool is_available() const noexcept;

    // Queries org.bluealsa GetManagedObjects() for any active ".../a2dpsnk/source" PCM.
    bool has_a2dp_sink_source();

    // Passively waits up to timeout_ms for BlueALSA InterfacesAdded D-Bus signal.
    // Returns true if a signal arrived (meaning a device may have connected).
    bool wait_for_device_event(uint32_t timeout_ms);

private:
#ifdef BTAI_HAVE_SYSTEMD
    static int on_dbus_event(sd_bus_message* msg, void* userdata, sd_bus_error* ret_error);

    sd_bus* bus_{nullptr};
    sd_bus_slot* slot_added_{nullptr};
    sd_bus_slot* slot_owner_{nullptr};
    bool event_received_{false};
#endif
};

} // namespace btai
