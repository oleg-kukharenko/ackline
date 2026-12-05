// SPDX-License-Identifier: Apache-2.0
// D-Bus objects that BlueZ expects from a GATT server application:
// org.bluez.GattService1, org.bluez.GattCharacteristic1, org.bluez.LEAdvertisement1.
// The objects only translate D-Bus calls into handler callbacks; protocol logic
// lives in the Peripheral class.
#pragma once

#include "bus_util.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace jp::gatt {

inline constexpr const char* kServiceIface = "org.bluez.GattService1";
inline constexpr const char* kCharIface = "org.bluez.GattCharacteristic1";
inline constexpr const char* kAdvIface = "org.bluez.LEAdvertisement1";

// Options BlueZ passes to ReadValue / WriteValue / AcquireNotify (a{sv}).
struct RequestOptions {
    uint16_t offset = 0;
    uint16_t mtu = 0;
    std::string device;  // object path of the remote device
    std::string link;    // "LE" or "BR/EDR"
    std::string type;    // WriteValue only: "command", "request", "reliable"
};

class Service {
public:
    Service(sd_bus* bus, std::string path, std::string uuid);
    const std::string& path() const { return path_; }

private:
    friend struct ServiceVtable;
    std::string path_;
    std::string uuid_;
    bus::SlotPtr slot_;
};

class Characteristic {
public:
    struct Handlers {
        // Returns the full current value; the offset is applied by the object.
        std::function<std::vector<uint8_t>()> read;
        // Returns 0 or a negative errno after filling *error (sd_bus_error_set).
        std::function<int(const std::vector<uint8_t>&, const RequestOptions&, sd_bus_error*)> write;
        // AcquireNotify: returns a socket fd that BlueZ will read notifications
        // from (ownership passes to the caller, which closes it after the reply),
        // or a negative errno after filling *error.
        std::function<int(const RequestOptions&, sd_bus_error*)> acquire_notify;
        // StartNotify / StopNotify on the Value-property path.
        std::function<void(bool)> notify_changed;
        // Called with the options of every ReadValue / WriteValue (MTU tracking).
        std::function<void(const RequestOptions&)> options_seen;
    };

    // With acquire_notify set in handlers the object exports NotifyAcquired and
    // AcquireNotify; BlueZ then uses the socket path instead of StartNotify.
    Characteristic(sd_bus* bus, std::string path, std::string service_path, std::string uuid,
                   std::vector<std::string> flags, Handlers handlers);

    const std::string& path() const { return path_; }
    bool notifying() const { return notifying_; }

    // Updates the cached Value; if a client subscribed via StartNotify, emits
    // PropertiesChanged so that BlueZ sends a notification.
    void update_value(std::vector<uint8_t> value);
    void set_notify_acquired(bool acquired);

private:
    friend struct CharacteristicVtable;
    sd_bus* bus_;
    std::string path_;
    std::string service_path_;
    std::string uuid_;
    std::vector<std::string> flags_;
    Handlers handlers_;
    std::vector<uint8_t> value_;
    bool notifying_ = false;
    bool notify_acquired_ = false;
    bus::SlotPtr slot_;
};

class Advertisement {
public:
    Advertisement(sd_bus* bus, std::string path, std::vector<std::string> service_uuids,
                  std::string local_name, std::function<void()> on_release);
    const std::string& path() const { return path_; }

private:
    friend struct AdvertisementVtable;
    std::string path_;
    std::vector<std::string> service_uuids_;
    std::string local_name_;
    std::function<void()> on_release_;
    bus::SlotPtr slot_;
};

}  // namespace jp::gatt
