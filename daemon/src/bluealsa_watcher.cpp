#include "bluealsa_watcher.hpp"

#include <cerrno>
#include <string_view>

namespace btai {

BlueAlsaWatcher::~BlueAlsaWatcher() {
    close();
}

#ifdef BTAI_HAVE_SYSTEMD

int BlueAlsaWatcher::on_dbus_event(sd_bus_message*, void* userdata, sd_bus_error*) {
    auto* self = static_cast<BlueAlsaWatcher*>(userdata);
    if (self != nullptr) {
        self->event_received_ = true;
    }
    return 0;
}

bool BlueAlsaWatcher::init() {
    if (bus_ != nullptr) {
        return true;
    }

    if (sd_bus_open_system(&bus_) < 0 || bus_ == nullptr) {
        close();
        return false;
    }

    constexpr char kAddedRule[] =
        "type='signal',"
        "sender='org.bluealsa',"
        "path='/org/bluealsa',"
        "interface='org.freedesktop.DBus.ObjectManager',"
        "member='InterfacesAdded'";

    if (sd_bus_add_match(bus_, &slot_added_, kAddedRule, &BlueAlsaWatcher::on_dbus_event, this) < 0) {
        close();
        return false;
    }

    // Also wake up if bluealsa.service starts or restarts on the system bus.
    constexpr char kOwnerRule[] =
        "type='signal',"
        "sender='org.freedesktop.DBus',"
        "path='/org/freedesktop/DBus',"
        "interface='org.freedesktop.DBus',"
        "member='NameOwnerChanged',"
        "arg0='org.bluealsa'";

    sd_bus_add_match(bus_, &slot_owner_, kOwnerRule, &BlueAlsaWatcher::on_dbus_event, this);

    return true;
}

void BlueAlsaWatcher::close() noexcept {
    if (slot_owner_ != nullptr) {
        sd_bus_slot_unref(slot_owner_);
        slot_owner_ = nullptr;
    }
    if (slot_added_ != nullptr) {
        sd_bus_slot_unref(slot_added_);
        slot_added_ = nullptr;
    }
    if (bus_ != nullptr) {
        sd_bus_unref(bus_);
        bus_ = nullptr;
    }
    event_received_ = false;
}

bool BlueAlsaWatcher::is_available() const noexcept {
    return bus_ != nullptr;
}

bool BlueAlsaWatcher::has_a2dp_sink_source() {
    if (bus_ == nullptr && !init()) {
        return true; // Fallback: allow caller to try ALSA directly if D-Bus unavailable.
    }

    sd_bus_error err{};
    sd_bus_message* reply = nullptr;

    const int rc = sd_bus_call_method(
        bus_,
        "org.bluealsa",
        "/org/bluealsa",
        "org.freedesktop.DBus.ObjectManager",
        "GetManagedObjects",
        &err,
        &reply,
        "");

    if (rc < 0 || reply == nullptr) {
        sd_bus_error_free(&err);
        if (reply != nullptr) {
            sd_bus_message_unref(reply);
        }
        // If bus connection itself broke, reset so next call reconnects cleanly.
        if (rc == -ENOTCONN || rc == -ECONNRESET || rc == -EPIPE) {
            close();
        }
        return false;
    }

    bool found = false;
    if (sd_bus_message_enter_container(reply, 'a', "{oa{sa{sv}}}") >= 0) {
        while (sd_bus_message_enter_container(reply, 'e', "oa{sa{sv}}") > 0) {
            const char* obj_path = nullptr;
            if (sd_bus_message_read(reply, "o", &obj_path) > 0 && obj_path != nullptr) {
                const std::string_view path(obj_path);
                if (path.ends_with("/a2dpsnk/source")) {
                    found = true;
                }
            }
            sd_bus_message_skip(reply, "a{sa{sv}}");
            sd_bus_message_exit_container(reply);
            if (found) {
                break;
            }
        }
        sd_bus_message_exit_container(reply);
    }

    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    return found;
}

bool BlueAlsaWatcher::wait_for_device_event(uint32_t timeout_ms) {
    if (bus_ == nullptr && !init()) {
        return false;
    }

    event_received_ = false;

    while (true) {
        const int p = sd_bus_process(bus_, nullptr);
        if (p < 0) {
            if (p != -EINTR) {
                close();
            }
            return false;
        }
        if (event_received_) {
            return true;
        }
        if (p == 0) {
            break;
        }
    }

    const int w = sd_bus_wait(bus_, static_cast<uint64_t>(timeout_ms) * 1000ull);
    if (w > 0) {
        while (sd_bus_process(bus_, nullptr) > 0) {
        }
    } else if (w < 0 && w != -EINTR) {
        close();
    }

    return event_received_;
}

#else

bool BlueAlsaWatcher::init() { return false; }
void BlueAlsaWatcher::close() noexcept {}
bool BlueAlsaWatcher::is_available() const noexcept { return false; }
bool BlueAlsaWatcher::has_a2dp_sink_source() { return true; }
bool BlueAlsaWatcher::wait_for_device_event(uint32_t) { return false; }

#endif

} // namespace btai
