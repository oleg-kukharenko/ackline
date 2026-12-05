// SPDX-License-Identifier: Apache-2.0
#include "gatt_objects.h"

#include "log.h"

#include <unistd.h>

#include <cerrno>
#include <string_view>

namespace jp::gatt {
namespace {

int read_options(sd_bus_message* m, RequestOptions& out) {
    int r = sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sv}");
    if (r < 0) return r;
    while ((r = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sv")) > 0) {
        const char* key = nullptr;
        r = sd_bus_message_read(m, "s", &key);
        if (r < 0) return r;
        const char* contents = nullptr;
        r = sd_bus_message_peek_type(m, nullptr, &contents);
        if (r < 0) return r;
        const std::string_view k(key);
        const std::string_view c(contents ? contents : "");

        if ((k == "offset" || k == "mtu") && c == "q") {
            uint16_t v = 0;
            r = sd_bus_message_read(m, "v", "q", &v);
            (k == "offset" ? out.offset : out.mtu) = v;
        } else if (k == "device" && c == "o") {
            const char* s = nullptr;
            r = sd_bus_message_read(m, "v", "o", &s);
            if (r >= 0) out.device = s;
        } else if ((k == "link" || k == "type") && c == "s") {
            const char* s = nullptr;
            r = sd_bus_message_read(m, "v", "s", &s);
            if (r >= 0) (k == "link" ? out.link : out.type) = s;
        } else {
            r = sd_bus_message_skip(m, "v");
        }
        if (r < 0) return r;
        r = sd_bus_message_exit_container(m);
        if (r < 0) return r;
    }
    if (r < 0) return r;
    return sd_bus_message_exit_container(m);
}

}  // namespace

// --- Service -----------------------------------------------------------------

struct ServiceVtable {
    static int uuid(sd_bus*, const char*, const char*, const char*, sd_bus_message* reply,
                    void* userdata, sd_bus_error*) {
        return sd_bus_message_append(reply, "s", static_cast<Service*>(userdata)->uuid_.c_str());
    }
    static int primary(sd_bus*, const char*, const char*, const char*, sd_bus_message* reply,
                       void*, sd_bus_error*) {
        return sd_bus_message_append(reply, "b", 1);
    }
    static const sd_bus_vtable table[];
};

const sd_bus_vtable ServiceVtable::table[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("UUID", "s", ServiceVtable::uuid, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("Primary", "b", ServiceVtable::primary, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_VTABLE_END,
};

Service::Service(sd_bus* bus, std::string path, std::string uuid)
    : path_(std::move(path)), uuid_(std::move(uuid)) {
    sd_bus_slot* slot = nullptr;
    bus::check(sd_bus_add_object_vtable(bus, &slot, path_.c_str(), kServiceIface,
                                        ServiceVtable::table, this),
               "add GattService1 vtable");
    slot_.reset(slot);
}

// --- Characteristic ----------------------------------------------------------

struct CharacteristicVtable {
    static Characteristic* self(void* userdata) { return static_cast<Characteristic*>(userdata); }

    static int uuid(sd_bus*, const char*, const char*, const char*, sd_bus_message* reply,
                    void* userdata, sd_bus_error*) {
        return sd_bus_message_append(reply, "s", self(userdata)->uuid_.c_str());
    }
    static int service(sd_bus*, const char*, const char*, const char*, sd_bus_message* reply,
                       void* userdata, sd_bus_error*) {
        return sd_bus_message_append(reply, "o", self(userdata)->service_path_.c_str());
    }
    static int flags(sd_bus*, const char*, const char*, const char*, sd_bus_message* reply,
                     void* userdata, sd_bus_error*) {
        return bus::append_string_array(reply, self(userdata)->flags_);
    }
    static int value(sd_bus*, const char*, const char*, const char*, sd_bus_message* reply,
                     void* userdata, sd_bus_error*) {
        return bus::append_byte_array(reply, self(userdata)->value_);
    }
    static int notifying(sd_bus*, const char*, const char*, const char*, sd_bus_message* reply,
                         void* userdata, sd_bus_error*) {
        return sd_bus_message_append(reply, "b", self(userdata)->notifying_ ? 1 : 0);
    }
    static int notify_acquired(sd_bus*, const char*, const char*, const char*,
                               sd_bus_message* reply, void* userdata, sd_bus_error*) {
        return sd_bus_message_append(reply, "b", self(userdata)->notify_acquired_ ? 1 : 0);
    }

    static int read_value(sd_bus_message* m, void* userdata, sd_bus_error* error) {
        auto* c = self(userdata);
        RequestOptions opts;
        int r = read_options(m, opts);
        if (r < 0) return r;
        if (c->handlers_.options_seen) c->handlers_.options_seen(opts);
        if (!c->handlers_.read)
            return sd_bus_error_set(error, "org.bluez.Error.NotPermitted", "Read not supported");

        std::vector<uint8_t> v = c->handlers_.read();
        if (opts.offset > v.size())
            return sd_bus_error_set(error, "org.bluez.Error.InvalidOffset", "Offset past end");
        bus::MessagePtr reply;
        sd_bus_message* raw = nullptr;
        r = sd_bus_message_new_method_return(m, &raw);
        if (r < 0) return r;
        reply.reset(raw);
        r = sd_bus_message_append_array(raw, 'y', v.data() + opts.offset, v.size() - opts.offset);
        if (r < 0) return r;
        return sd_bus_send(nullptr, raw, nullptr);
    }

    static int write_value(sd_bus_message* m, void* userdata, sd_bus_error* error) {
        auto* c = self(userdata);
        const void* data = nullptr;
        size_t size = 0;
        int r = sd_bus_message_read_array(m, 'y', &data, &size);
        if (r < 0) return r;
        RequestOptions opts;
        r = read_options(m, opts);
        if (r < 0) return r;
        if (c->handlers_.options_seen) c->handlers_.options_seen(opts);
        if (!c->handlers_.write)
            return sd_bus_error_set(error, "org.bluez.Error.NotPermitted", "Write not supported");
        if (opts.offset != 0)
            return sd_bus_error_set(error, "org.bluez.Error.InvalidOffset", "Offset not supported");

        const auto* bytes = static_cast<const uint8_t*>(data);
        r = c->handlers_.write(std::vector<uint8_t>(bytes, bytes + size), opts, error);
        if (r < 0) return r;
        return sd_bus_reply_method_return(m, "");
    }

    static int set_notifying(Characteristic* c, bool on) {
        if (c->notifying_ != on) {
            c->notifying_ = on;
            sd_bus_emit_properties_changed(c->bus_, c->path_.c_str(), kCharIface, "Notifying",
                                           nullptr);
            if (c->handlers_.notify_changed) c->handlers_.notify_changed(on);
        }
        return 0;
    }
    static int start_notify(sd_bus_message* m, void* userdata, sd_bus_error*) {
        set_notifying(self(userdata), true);
        return sd_bus_reply_method_return(m, "");
    }
    static int stop_notify(sd_bus_message* m, void* userdata, sd_bus_error*) {
        set_notifying(self(userdata), false);
        return sd_bus_reply_method_return(m, "");
    }

    static int acquire_notify(sd_bus_message* m, void* userdata, sd_bus_error* error) {
        auto* c = self(userdata);
        RequestOptions opts;
        int r = read_options(m, opts);
        if (r < 0) return r;
        const int fd = c->handlers_.acquire_notify(opts, error);
        if (fd < 0) return fd;
        // sd-bus duplicates the descriptor when appending it; close our copy.
        r = sd_bus_reply_method_return(m, "hq", fd, opts.mtu);
        close(fd);
        return r;
    }

    static const sd_bus_vtable plain[];
    static const sd_bus_vtable with_acquire[];
};

#define JP_CHAR_COMMON_ENTRIES                                                                   \
    SD_BUS_PROPERTY("UUID", "s", CharacteristicVtable::uuid, 0, SD_BUS_VTABLE_PROPERTY_CONST),   \
        SD_BUS_PROPERTY("Service", "o", CharacteristicVtable::service, 0,                        \
                        SD_BUS_VTABLE_PROPERTY_CONST),                                           \
        SD_BUS_PROPERTY("Flags", "as", CharacteristicVtable::flags, 0,                           \
                        SD_BUS_VTABLE_PROPERTY_CONST),                                           \
        SD_BUS_PROPERTY("Value", "ay", CharacteristicVtable::value, 0,                           \
                        SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),                                    \
        SD_BUS_PROPERTY("Notifying", "b", CharacteristicVtable::notifying, 0,                    \
                        SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),                                    \
        SD_BUS_METHOD("ReadValue", "a{sv}", "ay", CharacteristicVtable::read_value,              \
                      SD_BUS_VTABLE_UNPRIVILEGED),                                               \
        SD_BUS_METHOD("WriteValue", "aya{sv}", "", CharacteristicVtable::write_value,            \
                      SD_BUS_VTABLE_UNPRIVILEGED),                                               \
        SD_BUS_METHOD("StartNotify", "", "", CharacteristicVtable::start_notify,                 \
                      SD_BUS_VTABLE_UNPRIVILEGED),                                               \
        SD_BUS_METHOD("StopNotify", "", "", CharacteristicVtable::stop_notify,                   \
                      SD_BUS_VTABLE_UNPRIVILEGED)

const sd_bus_vtable CharacteristicVtable::plain[] = {
    SD_BUS_VTABLE_START(0),
    JP_CHAR_COMMON_ENTRIES,
    SD_BUS_VTABLE_END,
};

// NotifyAcquired must be present: its presence is what tells bluetoothd that
// the characteristic supports AcquireNotify (see org.bluez.GattCharacteristic(5)).
const sd_bus_vtable CharacteristicVtable::with_acquire[] = {
    SD_BUS_VTABLE_START(0),
    JP_CHAR_COMMON_ENTRIES,
    SD_BUS_PROPERTY("NotifyAcquired", "b", CharacteristicVtable::notify_acquired, 0,
                    SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_METHOD("AcquireNotify", "a{sv}", "hq", CharacteristicVtable::acquire_notify,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END,
};

#undef JP_CHAR_COMMON_ENTRIES

Characteristic::Characteristic(sd_bus* bus, std::string path, std::string service_path,
                               std::string uuid, std::vector<std::string> flags,
                               Handlers handlers)
    : bus_(bus),
      path_(std::move(path)),
      service_path_(std::move(service_path)),
      uuid_(std::move(uuid)),
      flags_(std::move(flags)),
      handlers_(std::move(handlers)) {
    const sd_bus_vtable* table =
        handlers_.acquire_notify ? CharacteristicVtable::with_acquire : CharacteristicVtable::plain;
    sd_bus_slot* slot = nullptr;
    bus::check(sd_bus_add_object_vtable(bus_, &slot, path_.c_str(), kCharIface, table, this),
               "add GattCharacteristic1 vtable");
    slot_.reset(slot);
}

void Characteristic::update_value(std::vector<uint8_t> value) {
    value_ = std::move(value);
    if (notifying_)
        sd_bus_emit_properties_changed(bus_, path_.c_str(), kCharIface, "Value", nullptr);
}

void Characteristic::set_notify_acquired(bool acquired) {
    if (notify_acquired_ == acquired) return;
    notify_acquired_ = acquired;
    sd_bus_emit_properties_changed(bus_, path_.c_str(), kCharIface, "NotifyAcquired", nullptr);
}

// --- Advertisement -----------------------------------------------------------

struct AdvertisementVtable {
    static Advertisement* self(void* userdata) { return static_cast<Advertisement*>(userdata); }

    static int type(sd_bus*, const char*, const char*, const char*, sd_bus_message* reply, void*,
                    sd_bus_error*) {
        return sd_bus_message_append(reply, "s", "peripheral");
    }
    static int service_uuids(sd_bus*, const char*, const char*, const char*,
                             sd_bus_message* reply, void* userdata, sd_bus_error*) {
        return bus::append_string_array(reply, self(userdata)->service_uuids_);
    }
    static int local_name(sd_bus*, const char*, const char*, const char*, sd_bus_message* reply,
                          void* userdata, sd_bus_error*) {
        return sd_bus_message_append(reply, "s", self(userdata)->local_name_.c_str());
    }
    static int discoverable(sd_bus*, const char*, const char*, const char*,
                            sd_bus_message* reply, void*, sd_bus_error*) {
        return sd_bus_message_append(reply, "b", 1);
    }
    static int release(sd_bus_message* m, void* userdata, sd_bus_error*) {
        auto* a = self(userdata);
        if (a->on_release_) a->on_release_();
        return sd_bus_reply_method_return(m, "");
    }
    static const sd_bus_vtable table[];
};

const sd_bus_vtable AdvertisementVtable::table[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("Type", "s", AdvertisementVtable::type, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("ServiceUUIDs", "as", AdvertisementVtable::service_uuids, 0,
                    SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("LocalName", "s", AdvertisementVtable::local_name, 0,
                    SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("Discoverable", "b", AdvertisementVtable::discoverable, 0,
                    SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_METHOD("Release", "", "", AdvertisementVtable::release, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END,
};

Advertisement::Advertisement(sd_bus* bus, std::string path,
                             std::vector<std::string> service_uuids, std::string local_name,
                             std::function<void()> on_release)
    : path_(std::move(path)),
      service_uuids_(std::move(service_uuids)),
      local_name_(std::move(local_name)),
      on_release_(std::move(on_release)) {
    sd_bus_slot* slot = nullptr;
    bus::check(sd_bus_add_object_vtable(bus, &slot, path_.c_str(), kAdvIface,
                                        AdvertisementVtable::table, this),
               "add LEAdvertisement1 vtable");
    slot_.reset(slot);
}

}  // namespace jp::gatt
