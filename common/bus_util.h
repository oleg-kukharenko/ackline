// SPDX-License-Identifier: Apache-2.0
// RAII wrappers and small helpers around sd-bus / sd-event.
#pragma once

#include <systemd/sd-bus.h>
#include <systemd/sd-event.h>

#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace jp::bus {

inline constexpr const char* kBluez = "org.bluez";
inline constexpr const char* kPropertiesIface = "org.freedesktop.DBus.Properties";

struct BusDeleter {
    void operator()(sd_bus* b) const noexcept { sd_bus_flush_close_unref(b); }
};
struct EventDeleter {
    void operator()(sd_event* e) const noexcept { sd_event_unref(e); }
};
struct SlotDeleter {
    void operator()(sd_bus_slot* s) const noexcept { sd_bus_slot_unref(s); }
};
struct SourceDeleter {
    void operator()(sd_event_source* s) const noexcept { sd_event_source_disable_unref(s); }
};
struct MessageDeleter {
    void operator()(sd_bus_message* m) const noexcept { sd_bus_message_unref(m); }
};

using BusPtr = std::unique_ptr<sd_bus, BusDeleter>;
using EventPtr = std::unique_ptr<sd_event, EventDeleter>;
using SlotPtr = std::unique_ptr<sd_bus_slot, SlotDeleter>;
using SourcePtr = std::unique_ptr<sd_event_source, SourceDeleter>;
using MessagePtr = std::unique_ptr<sd_bus_message, MessageDeleter>;

class ScopedError {
public:
    ScopedError() = default;
    ScopedError(const ScopedError&) = delete;
    ScopedError& operator=(const ScopedError&) = delete;
    ~ScopedError() { sd_bus_error_free(&err_); }

    sd_bus_error* get() { return &err_; }
    const char* name() const { return err_.name ? err_.name : "(none)"; }
    const char* message() const { return err_.message ? err_.message : ""; }

private:
    sd_bus_error err_ = SD_BUS_ERROR_NULL;
};

// Throws std::runtime_error for a negative sd-* return code.
inline int check(int r, const char* what) {
    if (r < 0) throw std::runtime_error(std::string(what) + ": " + std::strerror(-r));
    return r;
}

inline int append_string_array(sd_bus_message* m, const std::vector<std::string>& items) {
    int r = sd_bus_message_open_container(m, SD_BUS_TYPE_ARRAY, "s");
    if (r < 0) return r;
    for (const auto& s : items) {
        r = sd_bus_message_append_basic(m, SD_BUS_TYPE_STRING, s.c_str());
        if (r < 0) return r;
    }
    return sd_bus_message_close_container(m);
}

inline int append_byte_array(sd_bus_message* m, const std::vector<uint8_t>& bytes) {
    return sd_bus_message_append_array(m, 'y', bytes.data(), bytes.size());
}

}  // namespace jp::bus
