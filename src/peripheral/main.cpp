// SPDX-License-Identifier: Apache-2.0
// ackline-peripheral: BLE GATT server that serves a frame journal to one central.
//
// GATT application and advertisement, the on-disk journal with crash
// recovery, the frame generator with bus scenarios driven through a control
// FIFO, the persistent acknowledged-record number, streaming with START/ACK
// and a send window, and the Status heartbeat (docs/protocol.md).
#include "ack_store.h"
#include "bus_util.h"
#include "frame_simulator.h"
#include "gatt_objects.h"
#include "journal.h"
#include "journal_proto.h"
#include "log.h"
#include "lost_records.h"

#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

using jp::logf;
namespace bus = jp::bus;
namespace gatt = jp::gatt;

constexpr const char* kAppPath = "/org/ackline/app";
constexpr const char* kServicePath = "/org/ackline/app/service0";
constexpr const char* kDataPath = "/org/ackline/app/service0/char0";
constexpr const char* kControlPath = "/org/ackline/app/service0/char1";
constexpr const char* kStatusPath = "/org/ackline/app/service0/char2";
constexpr const char* kLivePath = "/org/ackline/app/service0/char3";
constexpr const char* kAdvPath = "/org/ackline/adv0";

constexpr uint64_t kHousekeepingUsec = 1000000;  // ack flush, progress log, re-advertising
constexpr uint64_t kStatusTickUsec = 100000;     // bus silence check
constexpr unsigned kHeartbeatTicks = 5;          // Status notification every 500 ms
constexpr uint64_t kReadvertiseUsec = 60000000;  // advertisement refresh while idle

struct Options {
    std::string adapter = "hci0";
    std::string name = jp::kDefaultDeviceName;
    std::string journal = "journal.bin";
    uint16_t window = 256;
    uint32_t rate = 50;     // generated records per second, 0 = generator off
    uint32_t prefill = 0;   // > 0: append this many records and exit
    uint32_t coalesce_ms = 50;  // min spacing of partially filled notifications
    uint32_t bus_silence_ms = 2000;  // bus counts as silent past this frame age
    bool live = true;                // Live Data characteristic
    uint32_t live_interval_ms = 1000;
    std::vector<uint32_t> live_ids;  // empty: first kMaxLiveIds identifiers seen
    std::string source_socket;       // empty: built-in generator ("gen")
    uint32_t sync_ms = 100;          // > 0: fdatasync every status tick, stream only synced records
};

// "18FEF117,CF00400" -> identifiers; false on a malformed list.
bool parse_id_list(const char* text, std::vector<uint32_t>& out) {
    out.clear();
    std::string s(text);
    size_t pos = 0;
    while (pos <= s.size()) {
        const size_t comma = s.find(',', pos);
        const std::string item = s.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        char* end = nullptr;
        const unsigned long v = std::strtoul(item.c_str(), &end, 16);
        if (item.empty() || *end != '\0' || v > jp::kId29Mask) return false;
        out.push_back(static_cast<uint32_t>(v));
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return !out.empty() && out.size() <= jp::kMaxLiveIds;
}

void usage(FILE* out, const char* argv0) {
    std::fprintf(out,
                 "Usage: %s [options]\n"
                 "  -j, --journal PATH   journal file (default journal.bin); the\n"
                 "                       acknowledged number is kept in PATH.ack\n"
                 "  -r, --rate N         generator rate, records/s, 0 = off (default 50)\n"
                 "  -p, --prefill N      append N records (timestamps spaced by 1/rate,\n"
                 "                       ending now), then exit without Bluetooth\n"
                 "  -w, --window N       send window in records, 1..65535 (default 256)\n"
                 "  -c, --coalesce-ms MS send a partially filled notification at most once per\n"
                 "                       MS ms (live mode); full ones go at once (default 50,\n"
                 "                       0 = send every record immediately)\n"
                 "  -s, --bus-silence-ms MS  journal a \"bus silent\" event once the last frame\n"
                 "                       is older than MS (default 2000)\n"
                 "  -L, --live-ids LIST  Live Data identifiers, comma-separated hex, up to 8\n"
                 "                       (default: the first 8 identifiers the generator emits)\n"
                 "  -i, --live-interval-ms MS  Live Data: at most one record per identifier\n"
                 "                       per MS (default 1000)\n"
                 "      --no-live        do not send Live Data (comparison runs, H8)\n"
                 "      --sync-ms MS     0: stream records as soon as they are written (no\n"
                 "                       fdatasync; a power cut can then lose records the client\n"
                 "                       already holds); otherwise sync every 100 ms and stream\n"
                 "                       only synced records (default 100)\n"
                 "      --source SRC     frame source: gen (built-in generator, default) or\n"
                 "                       unix:PATH (SOCK_SEQPACKET of can-host, 24-byte\n"
                 "                       messages); with unix: there is no generator FIFO\n"
                 "  -a, --adapter NAME   Bluetooth adapter (default hci0)\n"
                 "  -n, --name NAME      advertised local name (default %s)\n"
                 "  -h, --help           show this help\n",
                 argv0, jp::kDefaultDeviceName);
}

bool parse_uint(const char* text, const char* name, unsigned long min, unsigned long max,
                unsigned long& out) {
    char* end = nullptr;
    errno = 0;
    const unsigned long v = std::strtoul(text, &end, 10);
    if (*text == '\0' || *text == '-' || *end != '\0' || errno == ERANGE || v < min || v > max) {
        std::fprintf(stderr, "invalid %s: %s (expected %lu..%lu)\n", name, text, min, max);
        return false;
    }
    out = v;
    return true;
}

bool parse_args(int argc, char** argv, Options& opt) {
    static const option longopts[] = {
        {"journal", required_argument, nullptr, 'j'},
        {"rate", required_argument, nullptr, 'r'},
        {"prefill", required_argument, nullptr, 'p'},
        {"window", required_argument, nullptr, 'w'},
        {"coalesce-ms", required_argument, nullptr, 'c'},
        {"bus-silence-ms", required_argument, nullptr, 's'},
        {"live-ids", required_argument, nullptr, 'L'},
        {"live-interval-ms", required_argument, nullptr, 'i'},
        {"no-live", no_argument, nullptr, 'N'},
        {"source", required_argument, nullptr, 'S'},
        {"sync-ms", required_argument, nullptr, 'Y'},
        {"adapter", required_argument, nullptr, 'a'},
        {"name", required_argument, nullptr, 'n'},
        {"help", no_argument, nullptr, 'h'},
        {nullptr, 0, nullptr, 0},
    };
    int c;
    unsigned long v = 0;
    while ((c = getopt_long(argc, argv, "j:r:p:w:c:s:L:i:a:n:h", longopts, nullptr)) != -1) {
        switch (c) {
            case 'c':
                if (!parse_uint(optarg, "--coalesce-ms", 0, 10000, v)) return false;
                opt.coalesce_ms = static_cast<uint32_t>(v);
                break;
            case 's':
                if (!parse_uint(optarg, "--bus-silence-ms", 100, 600000, v)) return false;
                opt.bus_silence_ms = static_cast<uint32_t>(v);
                break;
            case 'L':
                if (!parse_id_list(optarg, opt.live_ids)) {
                    std::fprintf(stderr, "invalid --live-ids: %s (1..8 hex identifiers)\n", optarg);
                    return false;
                }
                break;
            case 'i':
                if (!parse_uint(optarg, "--live-interval-ms", 100, 60000, v)) return false;
                opt.live_interval_ms = static_cast<uint32_t>(v);
                break;
            case 'N': opt.live = false; break;
            case 'Y':
                if (!parse_uint(optarg, "--sync-ms", 0, 10000, v)) return false;
                opt.sync_ms = static_cast<uint32_t>(v);
                break;
            case 'S':
                if (std::strcmp(optarg, "gen") == 0) {
                    opt.source_socket.clear();
                } else if (std::strncmp(optarg, "unix:", 5) == 0 && optarg[5] != '\0' &&
                           std::strlen(optarg + 5) < sizeof(sockaddr_un{}.sun_path)) {
                    opt.source_socket = optarg + 5;
                } else {
                    std::fprintf(stderr, "invalid --source: %s (gen or unix:PATH)\n", optarg);
                    return false;
                }
                break;
            case 'j': opt.journal = optarg; break;
            case 'r':
                if (!parse_uint(optarg, "--rate", 0, 100000, v)) return false;
                opt.rate = static_cast<uint32_t>(v);
                break;
            case 'p':
                if (!parse_uint(optarg, "--prefill", 1, 10000000, v)) return false;
                opt.prefill = static_cast<uint32_t>(v);
                break;
            case 'w':
                if (!parse_uint(optarg, "--window", 1, 65535, v)) return false;
                opt.window = static_cast<uint16_t>(v);
                break;
            case 'a': opt.adapter = optarg; break;
            case 'n': opt.name = optarg; break;
            case 'h': usage(stdout, argv[0]); std::exit(0);
            default: usage(stderr, argv[0]); return false;
        }
    }
    if (optind != argc) {
        usage(stderr, argv[0]);
        return false;
    }
    return true;
}

class Peripheral {
public:
    Peripheral(sd_event* event, sd_bus* bus, Options opt, jp::Journal& journal, jp::AckStore& acks)
        : event_(event),
          bus_(bus),
          opt_(std::move(opt)),
          adapter_path_("/org/bluez/" + opt_.adapter),
          journal_(journal),
          acks_(acks) {
        status_.window = opt_.window;
        status_.first_seq = journal_.first_seq();
        durable_seq_ = journal_.last_seq();  // the start events were synced
        status_.last_seq = durable_seq_;
        status_.acked_seq = acks_.value();
        start_mono_usec_ = now_usec(CLOCK_MONOTONIC);
    }

    Peripheral(const Peripheral&) = delete;
    Peripheral& operator=(const Peripheral&) = delete;
    ~Peripheral() { close_data_socket(nullptr); }

    void start() {
        check_adapter();
        drop_stale_peer();

        sd_bus_slot* slot = nullptr;
        bus::check(sd_bus_add_object_manager(bus_, &slot, kAppPath), "add object manager");
        object_manager_slot_.reset(slot);

        service_ = std::make_unique<gatt::Service>(bus_, kServicePath, jp::kServiceUuid);

        gatt::Characteristic::Handlers data_h;
        data_h.acquire_notify = [this](const gatt::RequestOptions& o, sd_bus_error* e) {
            return on_acquire_notify(o, e);
        };
        data_h.notify_changed = [](bool on) {
            // Should never happen: NotifyAcquired makes bluetoothd use AcquireNotify.
            logf("WARNING: Journal Data %s via StartNotify path; AcquireNotify was not used",
                 on ? "subscribed" : "unsubscribed");
        };
        data_ = std::make_unique<gatt::Characteristic>(bus_, kDataPath, kServicePath,
                                                       jp::kJournalDataUuid,
                                                       std::vector<std::string>{"notify"}, data_h);

        gatt::Characteristic::Handlers control_h;
        control_h.write = [this](const std::vector<uint8_t>& v, const gatt::RequestOptions& o,
                                 sd_bus_error* e) { return on_control_write(v, o, e); };
        control_h.options_seen = [this](const gatt::RequestOptions& o) { note_mtu(o.mtu); };
        control_ = std::make_unique<gatt::Characteristic>(bus_, kControlPath, kServicePath,
                                                          jp::kControlUuid,
                                                          std::vector<std::string>{"write"},
                                                          control_h);

        gatt::Characteristic::Handlers status_h;
        status_h.read = [this] { return status_bytes(); };
        status_h.options_seen = [this](const gatt::RequestOptions& o) { note_mtu(o.mtu); };
        status_h.notify_changed = [](bool on) {
            logf("Status notifications %s", on ? "enabled" : "disabled");
        };
        status_char_ = std::make_unique<gatt::Characteristic>(
            bus_, kStatusPath, kServicePath, jp::kStatusUuid,
            std::vector<std::string>{"read", "notify"}, status_h);
        status_char_->update_value(status_bytes());

        if (opt_.live) {
            gatt::Characteristic::Handlers live_h;
            live_h.notify_changed = [](bool on) {
                logf("Live Data notifications %s", on ? "enabled" : "disabled");
            };
            live_char_ = std::make_unique<gatt::Characteristic>(
                bus_, kLivePath, kServicePath, jp::kLiveDataUuid,
                std::vector<std::string>{"notify"}, live_h);
            for (uint32_t id : opt_.live_ids) live_.push_back(LiveSlot{id});
        }
        if (opt_.source_socket.empty()) open_control_fifo();

        adv_ = std::make_unique<gatt::Advertisement>(
            bus_, kAdvPath, std::vector<std::string>{jp::kServiceUuid}, opt_.name,
            [] { logf("advertisement released by BlueZ"); });

        bus::check(sd_bus_match_signal(bus_, &slot, bus::kBluez, nullptr, bus::kPropertiesIface,
                                       "PropertiesChanged", &Peripheral::on_bluez_properties,
                                       this),
                   "match PropertiesChanged");
        props_match_slot_.reset(slot);

        // A first-time central appears as a new Device1 object that is already
        // connected, so it shows up in InterfacesAdded, not PropertiesChanged.
        bus::check(sd_bus_match_signal(bus_, &slot, bus::kBluez, "/",
                                       "org.freedesktop.DBus.ObjectManager", "InterfacesAdded",
                                       &Peripheral::on_bluez_interfaces_added, this),
                   "match InterfacesAdded");
        interfaces_match_slot_.reset(slot);

        bus::check(sd_bus_call_method_async(bus_, &slot, bus::kBluez, adapter_path_.c_str(),
                                            "org.bluez.GattManager1", "RegisterApplication",
                                            &Peripheral::on_register_app_reply, this, "oa{sv}",
                                            kAppPath, 0),
                   "RegisterApplication");
        register_app_slot_.reset(slot);

        start_timers();
    }

    // Best-effort clean unregistration; bluetoothd also cleans up when our
    // bus connection goes away (e.g. after kill -9).
    void shutdown() {
        generator_source_.reset();
        source_io_.reset();
        source_retry_.reset();
        housekeeping_source_.reset();
        status_source_.reset();
        close_control_fifo();
        flush_acks();
        journal_.sync();
        logf("journal: last seq %u, generated %llu this run, %llu Live Data records sent",
             journal_.last_seq(), static_cast<unsigned long long>(generated_),
             static_cast<unsigned long long>(live_records_sent_));
        close_data_socket("shutdown");
        if (adv_registered_) {
            bus::ScopedError err;
            sd_bus_call_method(bus_, bus::kBluez, adapter_path_.c_str(),
                               "org.bluez.LEAdvertisingManager1", "UnregisterAdvertisement",
                               err.get(), nullptr, "o", kAdvPath);
        }
        if (app_registered_) {
            bus::ScopedError err;
            sd_bus_call_method(bus_, bus::kBluez, adapter_path_.c_str(), "org.bluez.GattManager1",
                               "UnregisterApplication", err.get(), nullptr, "o", kAppPath);
        }
        logf("unregistered, exiting");
    }

private:
    static uint64_t now_usec(clockid_t clock) {
        timespec ts{};
        clock_gettime(clock, &ts);
        return uint64_t(ts.tv_sec) * 1000000 + uint64_t(ts.tv_nsec) / 1000;
    }

    void start_timers() {
        sd_event_source* src = nullptr;
        bus::check(sd_event_add_time_relative(event_, &src, CLOCK_MONOTONIC, kHousekeepingUsec,
                                              100000, &Peripheral::on_housekeeping, this),
                   "housekeeping timer");
        housekeeping_source_.reset(src);
        bus::check(sd_event_source_set_enabled(src, SD_EVENT_ON), "enable housekeeping timer");

        bus::check(sd_event_add_time_relative(event_, &src, CLOCK_MONOTONIC, kStatusTickUsec,
                                              10000, &Peripheral::on_status_tick, this),
                   "status timer");
        status_source_.reset(src);
        bus::check(sd_event_source_set_enabled(src, SD_EVENT_ON), "enable status timer");

        if (!opt_.source_socket.empty()) {
            logf("source: %s (generator off)", opt_.source_socket.c_str());
            connect_source();
            return;
        }
        if (opt_.rate == 0) {
            logf("generator off");
            return;
        }
        gen_start_usec_ = now_usec(CLOCK_MONOTONIC);
        // Accuracy 1 us: the default (250 ms) would let sd-event batch the ticks.
        bus::check(sd_event_add_time(event_, &src, CLOCK_MONOTONIC, gen_start_usec_, 1,
                                     &Peripheral::on_generator_tick, this),
                   "generator timer");
        generator_source_.reset(src);
        logf("generator: %u records/s", opt_.rate);
    }

    // Generates every record that is due by `now` so that the average rate is
    // exact even if the loop was busy, then re-arms for the next record.
    static int on_generator_tick(sd_event_source* src, uint64_t now, void* userdata) {
        auto* self = static_cast<Peripheral*>(userdata);
        const uint64_t elapsed = now - self->gen_start_usec_;
        const uint64_t due = elapsed * self->opt_.rate / 1000000 + 1;
        if (due > self->generated_) {
            const uint64_t n = std::min<uint64_t>(due - self->generated_, 10000);
            const uint64_t ts_ms = now_usec(CLOCK_REALTIME) / 1000;
            // The actual time, not the timer's scheduled `now`: frame times
            // are compared with the status timer's clock reading.
            const uint64_t mono_now = now_usec(CLOCK_MONOTONIC);
            std::vector<jp::Record> batch;
            batch.reserve(n + 2);
            for (uint64_t i = 0; i < n; ++i) {
                // A frame that is not on the bus (scenario) still counts as
                // generated, so the cadence of the others does not change.
                if (auto frame = self->sim_.next(ts_ms))
                    self->observe_frame(*frame, mono_now, ts_ms, batch);
            }
            self->generated_ += n;
            if (!batch.empty() && !self->append(batch)) {
                self->generator_source_.reset();
                return 0;
            }
            if (self->state_changed_) self->publish_heartbeat();
        }
        const uint64_t next =
            self->gen_start_usec_ + (self->generated_ * 1000000 + self->opt_.rate - 1) / self->opt_.rate;
        sd_event_source_set_time(src, next);
        sd_event_source_set_enabled(src, SD_EVENT_ONESHOT);
        return 0;
    }

    // --- external frame source: can-host (docs/test-bench.md) ---------
    //
    // Messages of 24 bytes, little-endian: t_real_ns u64, can_id u32, dlc u8,
    // kind u8, reserved u16, data[8]. kind 0 frame, 1 bus event, 2 request
    // window open, 3 window closed, 4 queue loss, 5 incomplete multi-packet.

    void connect_source() {
        const int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, opt_.source_socket.c_str(), sizeof addr.sun_path - 1);
        if (fd < 0 || connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0) {
            if (!source_waiting_logged_) logf("source %s: %s; retrying every second", opt_.source_socket.c_str(), std::strerror(errno));
            source_waiting_logged_ = true;
            if (fd >= 0) close(fd);
            sd_event_source* src = nullptr;
            sd_event_add_time_relative(event_, &src, CLOCK_MONOTONIC, 1000000, 100000,
                                       [](sd_event_source*, uint64_t, void* u) {
                                           static_cast<Peripheral*>(u)->connect_source();
                                           return 0;
                                       },
                                       this);
            source_retry_.reset(src);
            return;
        }
        sd_event_source* src = nullptr;
        if (sd_event_add_io(event_, &src, fd, EPOLLIN | EPOLLRDHUP, &Peripheral::on_source_io, this) < 0) {
            close(fd);
            return;
        }
        sd_event_source_set_io_fd_own(src, 1);
        source_io_.reset(src);
        source_waiting_logged_ = false;
        logf("source %s connected", opt_.source_socket.c_str());
    }

    static int on_source_io(sd_event_source*, int fd, uint32_t revents, void* userdata) {
        auto* self = static_cast<Peripheral*>(userdata);
        std::vector<jp::Record> batch;
        uint8_t m[24];
        const uint64_t mono_now = now_usec(CLOCK_MONOTONIC);
        for (int i = 0; i < 4096; ++i) {
            const ssize_t n = recv(fd, m, sizeof m, 0);
            if (n == static_cast<ssize_t>(sizeof m)) {
                self->source_message(m, mono_now, batch);
                continue;
            }
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) revents |= EPOLLHUP;
            break;
        }
        if (!batch.empty()) self->append(batch);
        if (self->state_changed_) self->publish_heartbeat();
        if (revents & (EPOLLHUP | EPOLLRDHUP | EPOLLERR)) {
            logf("source %s disconnected", self->opt_.source_socket.c_str());
            self->source_io_.reset();
            self->connect_source();
        }
        return 0;
    }

    void source_message(const uint8_t* m, uint64_t mono_now, std::vector<jp::Record>& batch) {
        uint64_t t_ns = 0;
        for (int i = 7; i >= 0; --i) t_ns = (t_ns << 8) | m[i];
        const uint32_t can_id = uint32_t(m[8]) | uint32_t(m[9]) << 8 | uint32_t(m[10]) << 16 | uint32_t(m[11]) << 24;
        const uint8_t dlc = m[12] > 8 ? 8 : m[12];
        const uint8_t kind = m[13];
        const uint8_t* d = m + 16;
        const uint64_t ts_ms = t_ns / 1000000;
        auto param = [d] { return uint32_t(d[0]) | uint32_t(d[1]) << 8 | uint32_t(d[2]) << 16 | uint32_t(d[3]) << 24; };
        switch (kind) {
            case 0: {
                jp::Record r;
                r.timestamp_ms = ts_ms;
                r.type = jp::RecordType::Frame;
                r.id = can_id & jp::kId29Mask;
                r.dlc = dlc;
                r.data.fill(0xFF);
                std::memcpy(r.data.data(), d, dlc);
                observe_frame(r, mono_now, ts_ms, batch);
                break;
            }
            case 1:
                logf("source bus event %u (param %u)", d[0], uint32_t(d[4]) | uint32_t(d[5]) << 8 | uint32_t(d[6]) << 16 | uint32_t(d[7]) << 24);
                break;
            case 2: {
                jp::Record ev = make_event(jp::EventCode::RequestWindowOpen, ts_ms, param());
                ev.data[4] = d[4];
                batch.push_back(ev);
                logf("request window open: PGN %u from 0x%02X", param(), d[4]);
                break;
            }
            case 3: {
                jp::Record ev = make_event(jp::EventCode::RequestWindowClosed, ts_ms, param());
                ev.data[4] = d[4];
                batch.push_back(ev);
                logf("request window closed: %u frame(s) sent, result %u", param(), d[4]);
                break;
            }
            case 4:
                batch.push_back(make_event(jp::EventCode::SourceQueueLoss, ts_ms, param()));
                logf("source queue lost %u message(s)", param());
                break;
            case 5: {
                jp::Record ev = make_event(jp::EventCode::IncompleteTransport, ts_ms, param());
                ev.data[4] = d[4];
                batch.push_back(ev);
                logf("incomplete multi-packet session: PGN %u from 0x%02X", param(), d[4]);
                break;
            }
            default:
                logf("source: unknown message kind %u", kind);
        }
    }

    // Records reach the client only once they are on the disk (fdatasync):
    // after a power cut the phone never holds a record the device has lost,
    // so a record number is never issued twice. Called every status tick
    // (100 ms); the journal data therefore lags the bus by up to ~0.1 s plus
    // the sync time, the Live Data values do not.
    void make_durable() {
        const uint32_t last = journal_.last_seq();
        if (last == durable_seq_) return;
        journal_.sync();
        durable_seq_ = last;
        status_.last_seq = durable_seq_;
        pump();
    }

    void on_journal_appended() {
        if (opt_.sync_ms == 0) {  // --sync-ms 0: old behaviour, stream what is written
            durable_seq_ = journal_.last_seq();
            status_.last_seq = durable_seq_;
            pump();
        }
    }

    bool append(std::vector<jp::Record>& records) {
        if (!journal_.append(records)) {
            logf("journal write failed: %s; generator stopped", std::strerror(errno));
            return false;
        }
        on_journal_appended();
        return true;
    }

    // --- bus and engine state (docs/protocol.md) -----------

    // Adds `frame` to `batch` with the events it causes: "bus resumed" before
    // it, "engine stopped" / "engine started" after an EEC1 frame.
    void observe_frame(const jp::Record& frame, uint64_t mono_usec, uint64_t ts_ms,
                       std::vector<jp::Record>& batch) {
        if (bus_state_ == jp::BusState::Silent) {
            const uint64_t silent_ms = (mono_usec - last_frame_usec_) / 1000;
            batch.push_back(make_event(jp::EventCode::BusResumed, ts_ms, clamp32(silent_ms)));
            logf("bus resumed after %llu ms", static_cast<unsigned long long>(silent_ms));
        }
        if (bus_state_ != jp::BusState::Active) {
            bus_state_ = jp::BusState::Active;
            state_changed_ = true;
        }
        last_frame_usec_ = mono_usec;
        batch.push_back(frame);
        note_live(frame, mono_usec);

        if (jp::j1939_pgn(frame.id) != jp::kPgnEec1) return;
        const auto raw = static_cast<uint16_t>(frame.data[3] | (frame.data[4] << 8));
        const jp::EngineState es = jp::engine_state_from_speed(raw);
        if (es == engine_state_) {
            if (es == jp::EngineState::Running) last_running_speed_ = raw;
            return;
        }
        if (engine_state_ == jp::EngineState::Running && es == jp::EngineState::Stopped) {
            batch.push_back(make_event(jp::EventCode::EngineStopped, ts_ms, last_running_speed_, 2));
            engine_stopped_usec_ = mono_usec;
            logf("engine stopped (last speed %.0f rpm)", last_running_speed_ * 0.125);
        } else if (engine_state_ == jp::EngineState::Stopped && es == jp::EngineState::Running) {
            const uint64_t stopped_ms = (mono_usec - engine_stopped_usec_) / 1000;
            batch.push_back(make_event(jp::EventCode::EngineStarted, ts_ms, clamp32(stopped_ms)));
            logf("engine started after %llu ms", static_cast<unsigned long long>(stopped_ms));
        } else {
            logf("engine state %u -> %u", static_cast<unsigned>(engine_state_),
                 static_cast<unsigned>(es));
        }
        if (es == jp::EngineState::Running) last_running_speed_ = raw;
        engine_state_ = es;
        state_changed_ = true;
    }

    static uint32_t clamp32(uint64_t v) {
        return static_cast<uint32_t>(std::min<uint64_t>(v, 0xFFFFFFFEu));
    }

    static jp::Record make_event(jp::EventCode code, uint64_t ts_ms, uint32_t value,
                                 int value_bytes = 4) {
        jp::Record r;
        r.timestamp_ms = ts_ms;
        r.type = jp::RecordType::Event;
        r.id = static_cast<uint32_t>(code);
        r.dlc = 0;
        for (int i = 0; i < value_bytes; ++i) r.data[i] = static_cast<uint8_t>(value >> (8 * i));
        return r;
    }

    uint32_t frame_age_ms(uint64_t mono_usec) const {
        if (bus_state_ == jp::BusState::NoData) return jp::kNoFrameAge;
        if (mono_usec <= last_frame_usec_) return 0;
        return clamp32((mono_usec - last_frame_usec_) / 1000);
    }

    // Every 100 ms: detects bus silence; Status goes out every 500 ms and at
    // once when bus or engine state changes.
    static int on_status_tick(sd_event_source* src, uint64_t scheduled, void* userdata) {
        auto* self = static_cast<Peripheral*>(userdata);
        // sd-event passes the scheduled time; a frame may have been stamped
        // after it, so compare with the clock read now.
        const uint64_t now = now_usec(CLOCK_MONOTONIC);
        if (self->opt_.sync_ms) self->make_durable();
        if (self->bus_state_ == jp::BusState::Active &&
            self->frame_age_ms(now) > self->opt_.bus_silence_ms) {
            const uint32_t age = self->frame_age_ms(now);
            const auto cause = self->engine_state_ == jp::EngineState::Stopped
                                   ? jp::SilenceCause::AfterEngineStop
                               : self->engine_state_ == jp::EngineState::Running
                                   ? jp::SilenceCause::Abrupt
                                   : jp::SilenceCause::Unknown;
            jp::Record ev = make_event(jp::EventCode::BusSilent, now_usec(CLOCK_REALTIME) / 1000, age);
            ev.data[4] = static_cast<uint8_t>(cause);
            std::vector<jp::Record> batch{ev};
            self->bus_state_ = jp::BusState::Silent;
            self->state_changed_ = true;
            logf("bus silent: last frame %u ms ago, cause %u", age, static_cast<unsigned>(cause));
            self->append(batch);
        }
        if (self->state_changed_ || ++self->status_ticks_ % kHeartbeatTicks == 0)
            self->publish_heartbeat();
        self->send_live(now);
        sd_event_source_set_time(src, scheduled + kStatusTickUsec);
        sd_event_source_set_enabled(src, SD_EVENT_ON);
        return 0;
    }

    void publish_heartbeat() {
        state_changed_ = false;
        status_ticks_ = 0;
        publish_status();
    }

    // --- Live Data (docs/protocol.md) ------------------------------

    struct LiveSlot {
        uint32_t id = 0;
        jp::Record last{};       // latest frame, seq 0
        bool fresh = false;      // a frame arrived since the last send
        uint64_t sent_usec = 0;  // CLOCK_MONOTONIC of the last send, 0 = never
    };

    // Without -L the Live Data list is learned from the traffic: an identifier
    // qualifies only if it is periodic broadcast data, i.e. not a J1939
    // network message (transport protocol, request, acknowledgement, address
    // claim), not addressed to one node, and seen three times in a row less than
    // 2 s apart. One-off answers to requests (engine hours, VIN sessions) would
    // otherwise become "signals" that the client then misses.
    static bool live_candidate_pgn(uint32_t id) {
        const uint32_t pf = (id >> 16) & 0xFF;
        if (pf < 240) return false;  // PDU1: addressed (TP.CM, TP.DT, request, ACK, claim)
        return true;
    }

    void note_live(const jp::Record& frame, uint64_t mono_usec) {
        if (!live_char_) return;
        auto it = std::find_if(live_.begin(), live_.end(),
                               [&](const LiveSlot& s) { return s.id == frame.id; });
        if (it == live_.end()) {
            if (!opt_.live_ids.empty() || live_.size() >= jp::kMaxLiveIds) return;
            if (!live_candidate_pgn(frame.id)) return;
            LiveCandidate& c = live_candidates_[frame.id];
            c.count = (c.count > 0 && mono_usec - c.last_usec <= 2000000) ? c.count + 1 : 1;
            c.last_usec = mono_usec;
            if (c.count < 3) return;
            live_candidates_.erase(frame.id);
            live_.push_back(LiveSlot{frame.id});
            it = live_.end() - 1;
            logf("Live Data: identifier %08X", frame.id);
        }
        it->last = frame;
        it->last.seq = 0;
        it->fresh = true;
    }

    // Records due now (fresh and not sent within the interval) go out packed
    // into as few notifications as the MTU allows.
    void send_live(uint64_t now) {
        if (!live_char_ || !live_char_->notifying()) return;
        const size_t per_packet =
            std::max<size_t>(1, jp::records_per_notification(status_.mtu ? status_.mtu : 23));
        std::vector<uint8_t> value;
        for (LiveSlot& s : live_) {
            if (!s.fresh || (s.sent_usec && now - s.sent_usec < uint64_t{opt_.live_interval_ms} * 1000))
                continue;
            const auto bytes = jp::encode_record(s.last);
            value.insert(value.end(), bytes.begin(), bytes.end());
            s.fresh = false;
            s.sent_usec = now;
            ++live_records_sent_;
            if (value.size() / jp::kRecordSize == per_packet) {
                live_char_->update_value(std::move(value));
                value.clear();
            }
        }
        if (!value.empty()) live_char_->update_value(std::move(value));
    }

    // --- control FIFO (docs/protocol.md) ---------------------------

    std::string ctl_path() const { return journal_.path() + ".ctl"; }

    void open_control_fifo() {
        const std::string path = ctl_path();
        struct stat st{};
        if (lstat(path.c_str(), &st) == 0 && !S_ISFIFO(st.st_mode)) unlink(path.c_str());
        if (mkfifo(path.c_str(), 0660) < 0 && errno != EEXIST) {
            logf("control FIFO %s: %s; scenarios unavailable", path.c_str(), std::strerror(errno));
            return;
        }
        // Read-write: opened read-only, the FIFO would report end-of-file after
        // every writer closes it and the event loop would spin.
        ctl_fd_ = open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (ctl_fd_ < 0) {
            logf("control FIFO %s: %s; scenarios unavailable", path.c_str(), std::strerror(errno));
            return;
        }
        sd_event_source* src = nullptr;
        if (sd_event_add_io(event_, &src, ctl_fd_, EPOLLIN, &Peripheral::on_control_fifo, this) < 0) {
            close(ctl_fd_);
            ctl_fd_ = -1;
            return;
        }
        ctl_source_.reset(src);
        logf("control FIFO %s", path.c_str());
    }

    void close_control_fifo() {
        if (ctl_fd_ < 0) return;
        ctl_source_.reset();
        close(ctl_fd_);
        ctl_fd_ = -1;
        // Removed so that a writer does not block on a FIFO nobody reads.
        unlink(ctl_path().c_str());
    }

    static int on_control_fifo(sd_event_source*, int fd, uint32_t, void* userdata) {
        auto* self = static_cast<Peripheral*>(userdata);
        char buf[512];
        for (;;) {
            const ssize_t n = read(fd, buf, sizeof buf);
            if (n <= 0) break;
            self->ctl_buf_.append(buf, static_cast<size_t>(n));
        }
        size_t nl;
        while ((nl = self->ctl_buf_.find('\n')) != std::string::npos) {
            std::string line = self->ctl_buf_.substr(0, nl);
            self->ctl_buf_.erase(0, nl + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty()) self->run_control_command(line);
        }
        if (self->ctl_buf_.size() > 4096) self->ctl_buf_.clear();
        return 0;
    }

    void run_control_command(const std::string& line) {
        char word1[16] = {}, word2[16] = {};
        long long arg = 0;
        unsigned long id = 0;
        const uint64_t ts_ms = now_usec(CLOCK_REALTIME) / 1000;
        const int n = std::sscanf(line.c_str(), "%15s %15s", word1, word2);
        const std::string a(word1), b(n >= 2 ? word2 : "");
        bool ok = true;
        if (a == "engine" && b == "off") {
            int64_t delay = 3000;
            if (std::sscanf(line.c_str(), "%*s %*s %lld", &arg) == 1) {
                if (arg < -1) ok = false;
                delay = arg;
            }
            if (ok) sim_.engine_off(delay, ts_ms);
        } else if (a == "engine" && b == "on" && n == 2) {
            sim_.engine_on(ts_ms);
        } else if (a == "bus" && b == "cut" && n == 2) {
            sim_.bus_cut();
        } else if (a == "bus" && b == "restore" && n == 2) {
            sim_.bus_restore();
        } else if ((a == "drop" || a == "undrop") && n == 2 &&
                   std::sscanf(word2, "%lx", &id) == 1 && id <= jp::kId29Mask) {
            if (a == "drop") sim_.drop(static_cast<uint32_t>(id));
            else sim_.undrop(static_cast<uint32_t>(id));
        } else {
            ok = false;
        }
        if (ok)
            logf("ctl: %s%s", line.c_str(), opt_.rate == 0 ? " (generator is off)" : "");
        else
            logf("ctl: rejected \"%s\"", line.c_str());
    }

    static int on_housekeeping(sd_event_source* src, uint64_t now, void* userdata) {
        auto* self = static_cast<Peripheral*>(userdata);
        self->flush_acks();
        if (self->streaming_ && ++self->progress_ticks_ % 5 == 0) {
            logf("streaming: next %u, acked %u, in flight %u, journal last %u, sent %llu records "
                 "in %llu notifications, retransmitted %u",
                 self->next_send_, self->session_acked_,
                 self->next_send_ - 1 - self->session_acked_, self->journal_.last_seq(),
                 static_cast<unsigned long long>(self->sent_records_),
                 static_cast<unsigned long long>(self->sent_packets_), self->status_.retransmits);
        }
        // Periodic safety net for a controller reset that happened while no
        // client was connected (no disconnect event to react to).
        if (self->data_fd_ < 0 && now - self->last_readvertise_usec_ >= kReadvertiseUsec)
            self->readvertise("periodic");
        sd_event_source_set_time(src, now + kHousekeepingUsec);
        sd_event_source_set_enabled(src, SD_EVENT_ON);
        return 0;
    }

    void flush_acks() {
        if (acks_.dirty() && !acks_.flush())
            logf("cannot save %s: %s", acks_.path().c_str(), std::strerror(errno));
    }

    void check_adapter() {
        bus::ScopedError err;
        int powered = 0;
        int r = sd_bus_get_property_trivial(bus_, bus::kBluez, adapter_path_.c_str(),
                                            "org.bluez.Adapter1", "Powered", err.get(), 'b',
                                            &powered);
        if (r < 0)
            throw std::runtime_error("adapter " + adapter_path_ + " not available: " +
                                     err.message());
        if (!powered) throw std::runtime_error("adapter " + opt_.adapter + " is powered off");
        char* address = nullptr;
        r = sd_bus_get_property_string(bus_, bus::kBluez, adapter_path_.c_str(),
                                       "org.bluez.Adapter1", "Address", err.get(), &address);
        logf("adapter %s %s, window W=%u, coalesce %u ms", opt_.adapter.c_str(),
             r >= 0 ? address : "?", opt_.window, opt_.coalesce_ms);
        std::free(address);
    }

    // Live fields are filled in at the moment of reading or notifying.
    std::vector<uint8_t> status_bytes() const {
        const uint64_t now = now_usec(CLOCK_MONOTONIC);
        jp::Status st = status_;
        st.frame_age_ms = frame_age_ms(now);
        st.bus_state = bus_state_;
        st.engine_state = engine_state_;
        st.uptime_s = static_cast<uint32_t>((now - start_mono_usec_) / 1000000);
        const auto a = jp::encode_status(st);
        return {a.begin(), a.end()};
    }

    void publish_status() { status_char_->update_value(status_bytes()); }

    void note_mtu(uint16_t mtu) {
        if (mtu == 0 || mtu == status_.mtu) return;
        logf("ATT MTU %u", mtu);
        status_.mtu = mtu;
        publish_status();
    }

    int on_control_write(const std::vector<uint8_t>& value, const gatt::RequestOptions& o,
                         sd_bus_error* error) {
        jp::ControlError perr = jp::ControlError::None;
        const auto msg = jp::parse_control(value.data(), value.size(), &perr);
        if (!msg && perr == jp::ControlError::UnknownOpcode) {
            logf("Control: rejected unknown opcode 0x%02x", value[0]);
            return sd_bus_error_set(error, "org.bluez.Error.Failed", "Unknown opcode");
        }
        if (!msg) {
            logf("Control: rejected %zu-byte write (opcode 0x%02x needs %zu)", value.size(),
                 value.empty() ? 0 : value[0], value.empty() ? 0 : jp::control_size(value[0]));
            return sd_bus_error_set(error, "org.bluez.Error.InvalidValueLength",
                                    "Wrong length for this command");
        }
        (void)o;
        const uint32_t last = durable_seq_;
        switch (msg->cmd) {
            case jp::Command::Start: {
                if (msg->seq == 0 || msg->seq > last + 1) {
                    logf("Control: rejected START %u (journal is 1..%u)", msg->seq, last);
                    return sd_bus_error_set(error, "org.bluez.Error.Failed", "START out of range");
                }
                // START n also says "I hold everything before n".
                streaming_ = true;
                next_send_ = msg->seq;
                session_acked_ = msg->seq - 1;
                if (acks_.advance(session_acked_)) status_.acked_seq = acks_.value();
                logf("Control: START %u (journal last %u, %u to send)%s", msg->seq, last,
                     last + 1 - msg->seq, data_fd_ < 0 ? ", waiting for subscription" : "");
                drain_ = DrainStats{};
                if (last >= msg->seq) {
                    drain_.active = true;
                    drain_.start_seq = msg->seq;
                    drain_.target_seq = last;
                    drain_.start_usec = now_usec(CLOCK_MONOTONIC);
                    drain_.socket_full = socket_full_events_;
                }
                pump();
                return 0;
            }
            case jp::Command::Ack: {
                if (msg->seq >= next_send_) {
                    logf("Control: rejected ACK %u (last sent %u)", msg->seq, next_send_ - 1);
                    return sd_bus_error_set(error, "org.bluez.Error.Failed",
                                            "ACK beyond last sent record");
                }
                ++acks_received_;
                if (msg->seq > session_acked_) {
                    measure_ack(msg->seq);
                    session_acked_ = msg->seq;
                    if (acks_.advance(msg->seq)) status_.acked_seq = acks_.value();
                        pump();
                }
                return 0;
            }
            case jp::Command::Stop:
                logf("Control: STOP at next %u, acked %u", next_send_, session_acked_);
                streaming_ = false;
                flush_acks();
                return 0;
            case jp::Command::TimeAnchor: {
                // Journalled with the peripheral's own clock in the timestamp
                // and the client's in the data; the peripheral clock is not set.
                jp::Record r;
                r.timestamp_ms = now_usec(CLOCK_REALTIME) / 1000;
                r.type = jp::RecordType::TimeAnchor;
                r.dlc = 0;
                for (int i = 0; i < 6; ++i) r.data[i] = static_cast<uint8_t>(msg->time_ms >> (8 * i));
                std::vector<jp::Record> batch{r};
                if (!append(batch))
                    return sd_bus_error_set(error, "org.bluez.Error.Failed", "journal write failed");
                logf("Control: TIME_ANCHOR client %llu ms, peripheral %llu ms (%+lld ms), seq %u",
                     static_cast<unsigned long long>(msg->time_ms),
                     static_cast<unsigned long long>(r.timestamp_ms),
                     static_cast<long long>(r.timestamp_ms) - static_cast<long long>(msg->time_ms),
                     journal_.last_seq());
                return 0;
            }
        }
        return 0;
    }

    // Sends as many notifications as the window, the journal and the socket
    // allow. Called on START, ACK, new journal records and socket writability.
    void pump() {
        if (!streaming_ || data_fd_ < 0 || waiting_writable_) return;
        const size_t per_packet = jp::records_per_notification(session_mtu_);
        if (per_packet == 0) return;
        send_buf_.resize(per_packet * jp::kRecordSize);

        for (;;) {
            const uint32_t in_flight = next_send_ - 1 - session_acked_;
            const uint32_t last = durable_seq_;
            if (in_flight >= opt_.window && next_send_ <= last && drain_.active &&
                !drain_.stalled) {
                drain_.stalled = true;
                drain_.stall_start_usec = now_usec(CLOCK_MONOTONIC);
            }
            if (in_flight >= opt_.window || next_send_ > last) return;
            const uint64_t room = uint64_t{opt_.window} - in_flight;
            const uint64_t available = uint64_t{last} - next_send_ + 1;
            const uint32_t n =
                static_cast<uint32_t>(std::min<uint64_t>({per_packet, room, available}));

            // Live mode: the link is limited by packets per connection event,
            // not bytes, so a notification carrying one record wastes most of
            // a packet. Hold back a partial notification (journal-limited, not
            // window-limited) until coalesce_ms after the previous partial one.
            if (n < per_packet && available < per_packet && available <= room &&
                opt_.coalesce_ms) {
                const uint64_t now = now_usec(CLOCK_MONOTONIC);
                const uint64_t due = last_partial_usec_ + uint64_t{opt_.coalesce_ms} * 1000;
                if (now < due) {
                    arm_coalesce_timer(due);
                    return;
                }
                last_partial_usec_ = now;
            }

            if (!journal_.read(next_send_, n, send_buf_.data())) {
                logf("journal read %u+%u failed: %s; streaming stopped", next_send_, n,
                     std::strerror(errno));
                streaming_ = false;
                return;
            }
            const ssize_t r = send(data_fd_, send_buf_.data(), size_t{n} * jp::kRecordSize,
                                   MSG_DONTWAIT | MSG_NOSIGNAL);
            if (r < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    // bluetoothd is not draining the socket: wait for EPOLLOUT.
                    waiting_writable_ = true;
                    ++socket_full_events_;
                    sd_event_source_set_io_events(data_source_.get(),
                                                  EPOLLIN | EPOLLRDHUP | EPOLLOUT);
                    return;
                }
                close_data_socket(std::strerror(errno));
                return;
            }
            const uint32_t first = next_send_;
            const uint32_t end = next_send_ + n - 1;
            if (highest_sent_ >= first)
                status_.retransmits += std::min(highest_sent_, end) - first + 1;
            highest_sent_ = std::max(highest_sent_, end);
            next_send_ = end + 1;
            sent_records_ += n;
            ++sent_packets_;
            if (drain_.active) {
                const uint64_t t = now_usec(CLOCK_MONOTONIC);
                for (uint32_t s = first; s <= end; ++s) sent_usec_[s & (kSentRing - 1)] = t;
                drain_.records += n;
                ++drain_.packets;
            }
        }
    }

    // Measurement only: ACK latency, window stalls, and the summary line once
    // the backlog present at START is acknowledged.
    void measure_ack(uint32_t seq) {
        if (!drain_.active) return;
        const uint64_t now = now_usec(CLOCK_MONOTONIC);
        ++drain_.acks;
        const uint64_t sent = sent_usec_[seq & (kSentRing - 1)];
        if (sent && now >= sent) drain_.ack_lat_us.push_back(static_cast<uint32_t>(now - sent));
        if (drain_.stalled) {
            drain_.stalled = false;
            drain_.stalls_us.push_back(static_cast<uint32_t>(now - drain_.stall_start_usec));
        }
        if (seq < drain_.target_seq) return;
        drain_.active = false;
        auto pct = [](std::vector<uint32_t>& v, double p) -> double {
            if (v.empty()) return 0;
            const size_t i = std::min(v.size() - 1, static_cast<size_t>(p * (v.size() - 1) + 0.5));
            std::nth_element(v.begin(), v.begin() + static_cast<long>(i), v.end());
            return v[i] / 1000.0;
        };
        uint64_t idle = 0;
        for (uint32_t s : drain_.stalls_us) idle += s;
        const double secs = (now - drain_.start_usec) / 1e6;
        const uint64_t bytes = uint64_t{drain_.target_seq - drain_.start_seq + 1} * jp::kRecordSize;
        auto& st = drain_.stalls_us;
        auto& al = drain_.ack_lat_us;
        const double st_min = st.empty() ? 0 : *std::min_element(st.begin(), st.end()) / 1000.0;
        const double st_max = st.empty() ? 0 : *std::max_element(st.begin(), st.end()) / 1000.0;
        const double al_min = al.empty() ? 0 : *std::min_element(al.begin(), al.end()) / 1000.0;
        const double al_max = al.empty() ? 0 : *std::max_element(al.begin(), al.end()) / 1000.0;
        logf("drain stats: seq %u..%u, %.3f s, %.2f kB/s, W %u, MTU %u, notifications %llu, "
             "acks %llu, stalls %zu (min %.1f / median %.1f / max %.1f ms, idle %.3f s), "
             "ack latency min %.1f / median %.1f / p90 %.1f / max %.1f ms, socket full %llu",
             drain_.start_seq, drain_.target_seq, secs, bytes / 1000.0 / secs, opt_.window,
             session_mtu_, static_cast<unsigned long long>(drain_.packets),
             static_cast<unsigned long long>(drain_.acks), st.size(), st_min, pct(st, 0.5),
             st_max, idle / 1e6, al_min, pct(al, 0.5), pct(al, 0.9), al_max,
             static_cast<unsigned long long>(socket_full_events_ - drain_.socket_full));
    }

    void arm_coalesce_timer(uint64_t when_usec) {
        if (coalesce_source_) {
            int enabled = SD_EVENT_OFF;
            sd_event_source_get_enabled(coalesce_source_.get(), &enabled);
            if (enabled != SD_EVENT_OFF) return;  // already armed
            sd_event_source_set_time(coalesce_source_.get(), when_usec);
            sd_event_source_set_enabled(coalesce_source_.get(), SD_EVENT_ONESHOT);
            return;
        }
        sd_event_source* src = nullptr;
        if (sd_event_add_time(event_, &src, CLOCK_MONOTONIC, when_usec, 1000,
                              &Peripheral::on_coalesce_timer, this) >= 0)
            coalesce_source_.reset(src);
    }

    static int on_coalesce_timer(sd_event_source*, uint64_t, void* userdata) {
        static_cast<Peripheral*>(userdata)->pump();
        return 0;
    }

    // The last central is remembered in PATH.peer so that a restart after
    // kill -9 can drop exactly that link if bluetoothd kept it open; other
    // connected devices (headsets, mice) are left alone.
    std::string peer_file() const { return journal_.path() + ".peer"; }

    void remember_peer(const std::string& device_path) {
        if (device_path.empty() || device_path == remembered_peer_) return;
        remembered_peer_ = device_path;
        FILE* f = std::fopen(peer_file().c_str(), "w");
        if (!f) return;
        std::fprintf(f, "%s\n", device_path.c_str());
        std::fclose(f);
    }

    void drop_stale_peer() {
        FILE* f = std::fopen(peer_file().c_str(), "r");
        if (!f) return;
        char line[256] = {};
        const bool ok = std::fgets(line, sizeof line, f) != nullptr;
        std::fclose(f);
        if (!ok) return;
        std::string path(line);
        while (!path.empty() && (path.back() == '\n' || path.back() == '\r')) path.pop_back();
        if (path.rfind(adapter_path_ + "/dev_", 0) != 0) return;
        remembered_peer_ = path;

        bus::ScopedError err;
        int connected = 0;
        if (sd_bus_get_property_trivial(bus_, bus::kBluez, path.c_str(), "org.bluez.Device1",
                                        "Connected", err.get(), 'b', &connected) < 0 ||
            !connected)
            return;
        logf("previous central %s is still connected (stale link after a crash?); disconnecting",
             path.c_str());
        bus::ScopedError derr;
        if (sd_bus_call_method(bus_, bus::kBluez, path.c_str(), "org.bluez.Device1", "Disconnect",
                               derr.get(), nullptr, "") < 0)
            logf("Disconnect failed: %s: %s", derr.name(), derr.message());
    }

    int on_acquire_notify(const gatt::RequestOptions& o, sd_bus_error* error) {
        if (data_fd_ >= 0) close_data_socket("replaced by a new AcquireNotify");

        int sv[2];
        if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) < 0) {
            const int err = errno;
            logf("AcquireNotify: socketpair failed: %s", std::strerror(err));
            return sd_bus_error_set_errno(error, err);
        }
        sd_event_source* src = nullptr;
        const int r = sd_event_add_io(event_, &src, sv[0], EPOLLIN | EPOLLRDHUP,
                                      &Peripheral::on_data_socket_event, this);
        if (r < 0) {
            close(sv[0]);
            close(sv[1]);
            return sd_bus_error_set_errno(error, -r);
        }
        data_source_.reset(src);
        data_fd_ = sv[0];
        data_device_ = o.device;
        session_mtu_ = o.mtu;
        waiting_writable_ = false;
        data_->set_notify_acquired(true);
        remember_peer(o.device);

        status_.flags |= jp::kStatusFlagStreaming;
        if (o.mtu < jp::kMinStreamingMtu)
            status_.flags |= jp::kStatusFlagMtuTooSmall;
        else
            status_.flags &= static_cast<uint8_t>(~jp::kStatusFlagMtuTooSmall);
        note_mtu(o.mtu);
        publish_status();

        logf("AcquireNotify: device=%s link=%s mtu=%u -> %zu record(s) per notification%s",
             o.device.c_str(), o.link.c_str(), o.mtu, jp::records_per_notification(o.mtu),
             o.mtu < jp::kMinStreamingMtu ? " (MTU too small, streaming disabled)" : "");
        // A START may have arrived before the subscription. Data written now
        // waits in the socket buffer until BlueZ receives the other end.
        pump();
        return sv[1];
    }

    void close_data_socket(const char* reason) {
        if (data_fd_ < 0) return;
        data_source_.reset();
        close(data_fd_);
        data_fd_ = -1;
        if (reason)
            logf("Journal Data socket closed: %s (next %u, acked %u, sent %llu records, %u "
                 "retransmitted, socket full %llu times)",
                 reason, next_send_, session_acked_,
                 static_cast<unsigned long long>(sent_records_), status_.retransmits,
                 static_cast<unsigned long long>(socket_full_events_));
        data_device_.clear();
        streaming_ = false;
        waiting_writable_ = false;
        flush_acks();
        if (data_) data_->set_notify_acquired(false);
        status_.flags &= static_cast<uint8_t>(~jp::kStatusFlagStreaming);
        if (status_char_) publish_status();
    }

    static int on_data_socket_event(sd_event_source* src, int fd, uint32_t revents,
                                    void* userdata) {
        auto* self = static_cast<Peripheral*>(userdata);
        if (revents & (EPOLLHUP | EPOLLRDHUP | EPOLLERR)) {
            self->close_data_socket("peer hung up (unsubscribe or disconnect)");
            return 0;
        }
        if (revents & EPOLLOUT) {
            self->waiting_writable_ = false;
            sd_event_source_set_io_events(src, EPOLLIN | EPOLLRDHUP);
            self->pump();
        }
        if (revents & EPOLLIN) {
            // BlueZ never writes to this socket; drain anything unexpected.
            char buf[64];
            const ssize_t n = read(fd, buf, sizeof buf);
            if (n == 0) self->close_data_socket("peer closed");
        }
        return 0;
    }

    static int on_register_app_reply(sd_bus_message* m, void* userdata, sd_bus_error*) {
        auto* self = static_cast<Peripheral*>(userdata);
        if (sd_bus_message_is_method_error(m, nullptr)) {
            const sd_bus_error* e = sd_bus_message_get_error(m);
            logf("RegisterApplication failed: %s: %s", e->name, e->message);
            sd_event_exit(self->event_, 1);
            return 0;
        }
        self->app_registered_ = true;
        logf("GATT application registered (service %s)", jp::kServiceUuid);

        sd_bus_slot* slot = nullptr;
        const int r = sd_bus_call_method_async(
            self->bus_, &slot, bus::kBluez, self->adapter_path_.c_str(),
            "org.bluez.LEAdvertisingManager1", "RegisterAdvertisement",
            &Peripheral::on_register_adv_reply, self, "oa{sv}", kAdvPath, 0);
        if (r < 0) {
            logf("RegisterAdvertisement call failed: %s", std::strerror(-r));
            sd_event_exit(self->event_, 1);
            return 0;
        }
        self->register_adv_slot_.reset(slot);
        return 0;
    }

    static int on_register_adv_reply(sd_bus_message* m, void* userdata, sd_bus_error*) {
        auto* self = static_cast<Peripheral*>(userdata);
        if (sd_bus_message_is_method_error(m, nullptr)) {
            const sd_bus_error* e = sd_bus_message_get_error(m);
            logf("RegisterAdvertisement failed: %s: %s", e->name, e->message);
            sd_event_exit(self->event_, 1);
            return 0;
        }
        self->adv_registered_ = true;
        self->last_readvertise_usec_ = now_usec(CLOCK_MONOTONIC);
        logf("advertising as \"%s\"", self->opt_.name.c_str());
        return 0;
    }

    // Re-registers the advertisement so that bluetoothd programs parameters
    // and data into the controller again. Needed because after a controller
    // reset (Intel firmware "Hardware Error" seen on the T495s) the kernel
    // re-enables the advertising set without re-sending its data: the
    // controller then advertises empty packets, the registration still looks
    // active and no central filtering by service UUID can find us. Done on
    // every client disconnect and periodically while no client is connected.
    void readvertise(const char* why) {
        if (!adv_registered_ || readvertise_busy_) return;
        readvertise_busy_ = true;
        readvertise_reason_ = why;
        last_readvertise_usec_ = now_usec(CLOCK_MONOTONIC);
        sd_bus_slot* slot = nullptr;
        if (sd_bus_call_method_async(bus_, &slot, bus::kBluez, adapter_path_.c_str(),
                                     "org.bluez.LEAdvertisingManager1", "UnregisterAdvertisement",
                                     &Peripheral::on_readvertise_unregistered, this, "o",
                                     kAdvPath) < 0) {
            readvertise_busy_ = false;
            return;
        }
        readvertise_slot_.reset(slot);
    }

    static int on_readvertise_unregistered(sd_bus_message*, void* userdata, sd_bus_error*) {
        // An error here (e.g. already unregistered) is harmless; register anew.
        auto* self = static_cast<Peripheral*>(userdata);
        sd_bus_slot* slot = nullptr;
        if (sd_bus_call_method_async(self->bus_, &slot, bus::kBluez, self->adapter_path_.c_str(),
                                     "org.bluez.LEAdvertisingManager1", "RegisterAdvertisement",
                                     &Peripheral::on_readvertise_registered, self, "oa{sv}",
                                     kAdvPath, 0) < 0) {
            self->readvertise_busy_ = false;
            return 0;
        }
        self->readvertise_slot_.reset(slot);
        return 0;
    }

    static int on_readvertise_registered(sd_bus_message* m, void* userdata, sd_bus_error*) {
        auto* self = static_cast<Peripheral*>(userdata);
        self->readvertise_busy_ = false;
        if (sd_bus_message_is_method_error(m, nullptr)) {
            const sd_bus_error* e = sd_bus_message_get_error(m);
            logf("re-advertising (%s) failed: %s: %s", self->readvertise_reason_, e->name,
                 e->message);
            // The kernel and the controller disagree about advertising state
            // (e.g. the controller was reset behind the kernel's back). A
            // power cycle of the adapter resynchronises them; then retry.
            self->readvertise_failed_ = true;
            self->power_cycle_adapter();
            return 0;
        }
        if (self->readvertise_failed_) {
            logf("advertising restored (%s)", self->readvertise_reason_);
            self->readvertise_failed_ = false;
        } else if (std::string_view(self->readvertise_reason_) != "periodic") {
            logf("advertisement re-registered (%s)", self->readvertise_reason_);
        }
        return 0;
    }

    // Powered=false, then Powered=true, via org.freedesktop.DBus.Properties.
    // The next re-advertise attempt is scheduled 3 s after power-on.
    void power_cycle_adapter() {
        if (power_cycle_busy_) return;
        power_cycle_busy_ = true;
        logf("power-cycling adapter %s to recover advertising", opt_.adapter.c_str());
        set_powered(false);
    }

    void set_powered(bool on) {
        sd_bus_slot* slot = nullptr;
        if (sd_bus_call_method_async(bus_, &slot, bus::kBluez, adapter_path_.c_str(),
                                     bus::kPropertiesIface, "Set",
                                     on ? &Peripheral::on_powered_on : &Peripheral::on_powered_off,
                                     this, "ssv", "org.bluez.Adapter1", "Powered", "b",
                                     on ? 1 : 0) < 0) {
            power_cycle_busy_ = false;
            return;
        }
        power_slot_.reset(slot);
    }

    static int on_powered_off(sd_bus_message* m, void* userdata, sd_bus_error*) {
        auto* self = static_cast<Peripheral*>(userdata);
        if (sd_bus_message_is_method_error(m, nullptr))
            logf("adapter power off failed: %s", sd_bus_message_get_error(m)->message);
        self->set_powered(true);
        return 0;
    }

    static int on_powered_on(sd_bus_message* m, void* userdata, sd_bus_error*) {
        auto* self = static_cast<Peripheral*>(userdata);
        self->power_cycle_busy_ = false;
        if (sd_bus_message_is_method_error(m, nullptr)) {
            logf("adapter power on failed: %s", sd_bus_message_get_error(m)->message);
            return 0;
        }
        // Re-advertise from housekeeping in about 3 s.
        self->last_readvertise_usec_ = now_usec(CLOCK_MONOTONIC) - kReadvertiseUsec + 3000000;
        return 0;
    }

    // Logs Device1 connection changes and advertising instance counts, and
    // re-registers the advertisement when a client disconnects.
    static int on_bluez_properties(sd_bus_message* m, void* userdata, sd_bus_error*) {
        auto* self = static_cast<Peripheral*>(userdata);
        const char* iface = nullptr;
        if (sd_bus_message_read(m, "s", &iface) < 0) return 0;
        const std::string_view ifc(iface);
        const bool is_device = ifc == "org.bluez.Device1";
        const bool is_adv_mgr = ifc == "org.bluez.LEAdvertisingManager1";
        if (!is_device && !is_adv_mgr) return 0;
        const char* path = sd_bus_message_get_path(m);
        if (is_adv_mgr && path && self->adapter_path_ != path) return 0;

        if (sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sv}") < 0) return 0;
        while (sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sv") > 0) {
            const char* key = nullptr;
            const char* contents = nullptr;
            if (sd_bus_message_read(m, "s", &key) < 0) return 0;
            if (sd_bus_message_peek_type(m, nullptr, &contents) < 0) return 0;
            const std::string_view k(key);
            const std::string_view c(contents ? contents : "");
            int r;
            if (is_device && (k == "Connected" || k == "ServicesResolved") && c == "b") {
                int b = 0;
                r = sd_bus_message_read(m, "v", "b", &b);
                logf("device %s: %s=%s", path, key, b ? "true" : "false");
                if (r >= 0 && k == "Connected" && !b) self->readvertise("client disconnected");
            } else if (is_adv_mgr && k == "ActiveInstances" && c == "y") {
                uint8_t n = 0;
                r = sd_bus_message_read(m, "v", "y", &n);
                logf("advertising: ActiveInstances=%u", n);
            } else {
                r = sd_bus_message_skip(m, "v");
            }
            if (r < 0) return 0;
            sd_bus_message_exit_container(m);
        }
        return 0;
    }

    static int on_bluez_interfaces_added(sd_bus_message* m, void*, sd_bus_error*) {
        const char* path = nullptr;
        if (sd_bus_message_read(m, "o", &path) < 0) return 0;
        if (sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sa{sv}}") < 0) return 0;
        while (sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sa{sv}") > 0) {
            const char* iface = nullptr;
            if (sd_bus_message_read(m, "s", &iface) < 0) return 0;
            if (std::string_view(iface) != "org.bluez.Device1") {
                if (sd_bus_message_skip(m, "a{sv}") < 0) return 0;
                sd_bus_message_exit_container(m);
                continue;
            }
            if (sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sv}") < 0) return 0;
            while (sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sv") > 0) {
                const char* key = nullptr;
                const char* contents = nullptr;
                if (sd_bus_message_read(m, "s", &key) < 0) return 0;
                if (sd_bus_message_peek_type(m, nullptr, &contents) < 0) return 0;
                int r;
                if (std::string_view(key) == "Connected" && contents &&
                    std::string_view(contents) == "b") {
                    int b = 0;
                    r = sd_bus_message_read(m, "v", "b", &b);
                    if (r >= 0 && b) logf("device %s: Connected=true (new device)", path);
                } else {
                    r = sd_bus_message_skip(m, "v");
                }
                if (r < 0) return 0;
                sd_bus_message_exit_container(m);
            }
            return 0;
        }
        return 0;
    }

    sd_event* event_;
    sd_bus* bus_;
    Options opt_;
    std::string adapter_path_;
    jp::Journal& journal_;
    jp::AckStore& acks_;
    jp::Status status_;
    uint64_t start_mono_usec_ = 0;

    // Bus and engine state seen by the generator (Status heartbeat).
    jp::BusState bus_state_ = jp::BusState::NoData;
    jp::EngineState engine_state_ = jp::EngineState::Unknown;
    uint64_t last_frame_usec_ = 0;      // CLOCK_MONOTONIC of the last frame
    uint64_t engine_stopped_usec_ = 0;
    uint16_t last_running_speed_ = 0;   // raw EEC1 speed while running
    bool state_changed_ = false;
    unsigned status_ticks_ = 0;
    bus::SourcePtr status_source_;

    int ctl_fd_ = -1;
    bus::SourcePtr ctl_source_;
    std::string ctl_buf_;

    jp::FrameSimulator sim_;
    uint64_t gen_start_usec_ = 0;
    uint64_t generated_ = 0;
    bus::SourcePtr generator_source_;
    bus::SourcePtr source_io_;      // can-host socket (--source unix:)
    bus::SourcePtr source_retry_;   // reconnect timer
    bool source_waiting_logged_ = false;
    bus::SourcePtr housekeeping_source_;

    bus::SlotPtr object_manager_slot_;
    bus::SlotPtr props_match_slot_;
    bus::SlotPtr interfaces_match_slot_;
    bus::SlotPtr register_app_slot_;
    bus::SlotPtr register_adv_slot_;
    bool app_registered_ = false;
    bool adv_registered_ = false;
    bool readvertise_busy_ = false;
    const char* readvertise_reason_ = "";
    uint64_t last_readvertise_usec_ = 0;
    bus::SlotPtr readvertise_slot_;
    bool readvertise_failed_ = false;
    bool power_cycle_busy_ = false;
    bus::SlotPtr power_slot_;

    std::unique_ptr<gatt::Service> service_;
    std::unique_ptr<gatt::Characteristic> data_;
    std::unique_ptr<gatt::Characteristic> control_;
    std::unique_ptr<gatt::Characteristic> status_char_;
    std::unique_ptr<gatt::Characteristic> live_char_;
    std::vector<LiveSlot> live_;
    struct LiveCandidate {
        unsigned count = 0;
        uint64_t last_usec = 0;
    };
    std::map<uint32_t, LiveCandidate> live_candidates_;  // ids not yet periodic enough
    uint64_t live_records_sent_ = 0;
    std::unique_ptr<gatt::Advertisement> adv_;

    int data_fd_ = -1;
    bus::SourcePtr data_source_;
    std::string data_device_;
    std::string remembered_peer_;

    // Streaming session (reset by START; socket state by AcquireNotify).
    uint16_t session_mtu_ = 0;
    bool streaming_ = false;
    bool waiting_writable_ = false;
    uint32_t next_send_ = 1;
    uint32_t session_acked_ = 0;
    uint32_t durable_seq_ = 0;  // last record known to be on the disk
    uint32_t highest_sent_ = 0;
    std::vector<uint8_t> send_buf_;
    uint64_t sent_records_ = 0;
    uint64_t sent_packets_ = 0;
    uint64_t acks_received_ = 0;
    uint64_t socket_full_events_ = 0;
    uint64_t progress_ticks_ = 0;
    uint64_t last_partial_usec_ = 0;
    bus::SourcePtr coalesce_source_;

    // Measurement only (does not affect sending): per-download window stalls
    // and ACK latency, logged once when a START's backlog is fully acknowledged.
    // Times are when the peripheral handed a record to bluetoothd's socket and
    // when bluetoothd delivered the ACK write, not air times.
    static constexpr uint32_t kSentRing = 1u << 17;  // >= max window (65535)
    std::vector<uint64_t> sent_usec_ = std::vector<uint64_t>(kSentRing, 0);
    struct DrainStats {
        bool active = false;
        uint32_t start_seq = 0;
        uint32_t target_seq = 0;  // journal end at START
        uint64_t start_usec = 0;
        uint64_t records = 0, packets = 0, acks = 0, socket_full = 0;
        bool stalled = false;
        uint64_t stall_start_usec = 0;
        std::vector<uint32_t> stalls_us;     // window full -> ACK that reopened it
        std::vector<uint32_t> ack_lat_us;    // acked record handed to socket -> ACK
    } drain_;
};

void log_recovery(const jp::Journal& journal) {
    const jp::JournalScan& r = journal.recovery();
    if (journal.truncated_bytes() == 0) {
        logf("journal %s: %u valid records, last seq %u", journal.path().c_str(), r.valid_records,
             journal.last_seq());
        return;
    }
    logf("journal %s: %u valid records; cut %llu bytes after seq %u (%s)", journal.path().c_str(),
         r.valid_records, static_cast<unsigned long long>(journal.truncated_bytes()),
         journal.last_seq(), r.stop_reason.c_str());
}

// See lost_records.h: lost numbers the client already holds are filled with
// "records lost" events, so no number is ever issued twice.
void load_acks(jp::AckStore& acks, jp::Journal& journal) {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    bool saved = true;
    const auto lost = jp::load_acks_filling_lost(
        acks, journal, uint64_t(ts.tv_sec) * 1000 + uint64_t(ts.tv_nsec) / 1000000, &saved);
    if (lost.count) {
        const uint32_t last = lost.first + lost.count - 1;
        logf("WARNING: acknowledged seq %u is past the journal end %u: %u lost record(s) %u..%u "
             "replaced by \"records lost\" events; numbering goes on after %u",
             last, lost.first - 1, lost.count, lost.first, last, last);
        if (!saved) logf("cannot save %s: %s", acks.path().c_str(), std::strerror(errno));
    } else {
        logf("acknowledged seq %u (%s)", acks.value(), acks.path().c_str());
    }
}

// Journals "journal recovered" (if a torn tail was cut on open) and "process
// start" with a counter = earlier "process start" events + 1. The count comes
// from the journal itself: no separate file while there is no rotation.
bool journal_start_events(jp::Journal& journal) {
    uint32_t starts = 0;
    constexpr uint32_t kChunk = 4096;
    std::vector<uint8_t> buf(size_t{kChunk} * jp::kRecordSize);
    const uint32_t last = journal.last_seq();
    for (uint32_t seq = journal.first_seq(); last && seq <= last;) {
        const uint32_t n = std::min(kChunk, last - seq + 1);
        if (!journal.read(seq, n, buf.data())) return false;
        for (uint32_t i = 0; i < n; ++i) {
            const auto r = jp::decode_record(&buf[size_t{i} * jp::kRecordSize]);
            if (r && r->type == jp::RecordType::Event &&
                r->id == static_cast<uint32_t>(jp::EventCode::ProcessStart))
                ++starts;
        }
        seq += n;
    }
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    const uint64_t now_ms = uint64_t(ts.tv_sec) * 1000 + uint64_t(ts.tv_nsec) / 1000000;
    auto event = [now_ms](jp::EventCode code, uint32_t value) {
        jp::Record r;
        r.timestamp_ms = now_ms;
        r.type = jp::RecordType::Event;
        r.id = static_cast<uint32_t>(code);
        r.dlc = 0;
        for (int i = 0; i < 4; ++i) r.data[i] = static_cast<uint8_t>(value >> (8 * i));
        return r;
    };
    std::vector<jp::Record> events;
    if (journal.truncated_bytes())
        events.push_back(event(jp::EventCode::JournalRecovered,
                               static_cast<uint32_t>(std::min<uint64_t>(journal.truncated_bytes(),
                                                                        0xFFFFFFFEu))));
    events.push_back(event(jp::EventCode::ProcessStart, starts + 1));
    if (!journal.append(events)) return false;
    journal.sync();
    logf("journal: process start #%u%s, last seq %u", starts + 1,
         journal.truncated_bytes() ? " (with a recovery event)" : "", journal.last_seq());
    return true;
}

// --prefill: appends records whose timestamps are spaced by 1/rate and end
// now, as if the generator had been running while no central was connected.
int prefill(const Options& opt) {
    jp::Journal journal(opt.journal);
    log_recovery(journal);
    const uint32_t rate = opt.rate ? opt.rate : 50;
    const uint64_t now_ms = [] {
        timespec ts{};
        clock_gettime(CLOCK_REALTIME, &ts);
        return uint64_t(ts.tv_sec) * 1000 + uint64_t(ts.tv_nsec) / 1000000;
    }();
    const uint64_t span_ms = uint64_t{opt.prefill - 1} * 1000 / rate;

    jp::FrameSimulator sim;
    std::vector<jp::Record> batch;
    constexpr uint32_t kBatch = 8192;
    for (uint32_t done = 0; done < opt.prefill;) {
        const uint32_t n = std::min(kBatch, opt.prefill - done);
        batch.clear();
        for (uint32_t i = 0; i < n; ++i) {
            const uint64_t k = done + i;
            if (auto frame = sim.next(now_ms - span_ms + k * 1000 / rate)) batch.push_back(*frame);
        }
        if (!journal.append(batch)) {
            logf("journal write failed: %s", std::strerror(errno));
            return 1;
        }
        done += n;
    }
    journal.sync();
    logf("prefill: appended %u records at %u/s spacing, journal last seq %u", opt.prefill, rate,
         journal.last_seq());
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    if (!parse_args(argc, argv, opt)) return 2;

    if (opt.prefill) {
        try {
            return prefill(opt);
        } catch (const std::exception& e) {
            logf("fatal: %s", e.what());
            return 1;
        }
    }

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    sigprocmask(SIG_BLOCK, &mask, nullptr);

    try {
        sd_event* raw_event = nullptr;
        bus::check(sd_event_default(&raw_event), "sd_event_default");
        bus::EventPtr event(raw_event);
        // A NULL handler makes sd-event exit the loop with code 0.
        bus::check(sd_event_add_signal(event.get(), nullptr, SIGINT, nullptr, nullptr), "SIGINT");
        bus::check(sd_event_add_signal(event.get(), nullptr, SIGTERM, nullptr, nullptr), "SIGTERM");

        sd_bus* raw_bus = nullptr;
        bus::check(sd_bus_open_system(&raw_bus), "connect to system bus");
        bus::BusPtr system_bus(raw_bus);
        bus::check(sd_bus_attach_event(system_bus.get(), event.get(), SD_EVENT_PRIORITY_NORMAL),
                   "attach bus to event loop");

        jp::Journal journal(opt.journal);
        log_recovery(journal);
        // Acknowledgements first: numbers the client already holds must not be
        // taken by the start events.
        jp::AckStore acks(opt.journal + ".ack");
        load_acks(acks, journal);
        if (!journal_start_events(journal))
            throw std::runtime_error(std::string("cannot write start events: ") + std::strerror(errno));

        Peripheral peripheral(event.get(), system_bus.get(), opt, journal, acks);
        peripheral.start();
        const int rc = sd_event_loop(event.get());
        peripheral.shutdown();
        return rc == 0 ? 0 : 1;
    } catch (const std::exception& e) {
        logf("fatal: %s", e.what());
        return 1;
    }
}
