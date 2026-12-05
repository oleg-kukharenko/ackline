// SPDX-License-Identifier: Apache-2.0
// ackline-client: BLE central that pulls the journal from ackline-peripheral and
// checks it: CRC, continuity, duplicates; measures throughput and latency.
//
// Received records are appended to an output journal (same format as the
// peripheral's); on start the client resumes from its last record + 1.
//
// Sessions: discover, connect, subscribe (Journal Data via AcquireNotify,
// Status and Live Data via StartNotify), TIME_ANCHOR, START, receive, ACK,
// restart on gaps; automatic reconnect. The vehicle-side state (fresh data,
// signal missing, engine off, bus not visible, link lost) follows
// docs/protocol.md; every change is logged with a timestamp.
#include "bus_util.h"
#include "heartbeat.h"
#include "journal.h"
#include "journal_proto.h"
#include "log.h"
#include "receiver.h"

#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using jp::logf;
namespace bus = jp::bus;

constexpr const char* kDeviceIface = "org.bluez.Device1";
constexpr const char* kAdapterIface = "org.bluez.Adapter1";
constexpr const char* kCharIface = "org.bluez.GattCharacteristic1";
constexpr uint64_t kCallTimeoutUsec = 10 * 1000000ULL;
constexpr uint64_t kTickUsec = 20000;               // ACK policy / end checks
constexpr uint64_t kRestartTimeoutMs = 2000;        // resend START if unanswered
constexpr uint64_t kRediscoverMs = 3000;            // restart discovery if not found
constexpr uint64_t kProgressMs = 5000;

uint64_t clock_ms(clockid_t clk) {
    timespec ts{};
    clock_gettime(clk, &ts);
    return uint64_t(ts.tv_sec) * 1000 + uint64_t(ts.tv_nsec) / 1000000;
}
uint64_t mono_ms() { return clock_ms(CLOCK_MONOTONIC); }
uint64_t real_ms() { return clock_ms(CLOCK_REALTIME); }

struct Options {
    std::string adapter = "hci0";
    std::string address;  // empty: find by service UUID
    std::string out = "received.bin";
    uint32_t ack_every = 128;
    uint32_t ack_interval_ms = 200;
    bool drain = false;       // stop when the journal (as of session start) is received
    uint32_t stop_at = 0;     // stop after this seq
    uint32_t duration_s = 0;  // stop after streaming this long
    uint32_t find_timeout_s = 60;
    std::string trace;        // CSV: seq,timestamp_ms,rx_ms,packet_records
    uint32_t silence_s = 6;   // no notification of any kind this long -> reconnect
    std::vector<uint32_t> live_ids;  // empty: learn from Live Data
    uint32_t give_up_s = 300; // no new record this long across reconnects -> exit 4
    uint32_t settle_s = 0;    // first session: wait this long between subscribe and START
};

void usage(FILE* out, const char* argv0) {
    std::fprintf(out,
                 "Usage: %s [options]\n"
                 "  -o, --out PATH          output journal (default received.bin); resumes from it\n"
                 "  -d, --drain             stop once every record that existed at START is received\n"
                 "  -s, --stop-at SEQ       stop after receiving SEQ\n"
                 "  -t, --duration SEC      stop after streaming SEC seconds\n"
                 "  -x, --trace PATH        write seq,timestamp_ms,rx_ms,packet_records per record\n"
                 "  -S, --silence SEC       no notification of any kind (data, Status heartbeat,\n"
                 "                          Live Data) for SEC s: drop the link and reconnect\n"
                 "                          (default 6; \"link lost\" is shown after 2 s)\n"
                 "  -L, --live-ids LIST     live identifiers to watch, comma-separated hex\n"
                 "                          (default: learned in the first 3 s)\n"
                 "  -W, --settle SEC        first session only: wait SEC s after subscribing\n"
                 "                          before START (lets a test change link parameters)\n"
                 "  -G, --give-up SEC       exit (code 4) after SEC s without a new record across\n"
                 "                          reconnect attempts (default 300)\n"
                 "  -N, --ack-every N       ACK every N records (default 128, capped at W/2)\n"
                 "  -T, --ack-interval MS   ...or every MS milliseconds (default 200)\n"
                 "  -b, --address ADDR      peripheral address (default: scan for the service UUID)\n"
                 "  -a, --adapter NAME      Bluetooth adapter (default hci0)\n"
                 "  -h, --help\n",
                 argv0);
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
        {"out", required_argument, nullptr, 'o'},
        {"drain", no_argument, nullptr, 'd'},
        {"stop-at", required_argument, nullptr, 's'},
        {"duration", required_argument, nullptr, 't'},
        {"trace", required_argument, nullptr, 'x'},
        {"silence", required_argument, nullptr, 'S'},
        {"live-ids", required_argument, nullptr, 'L'},
        {"give-up", required_argument, nullptr, 'G'},
        {"settle", required_argument, nullptr, 'W'},
        {"ack-every", required_argument, nullptr, 'N'},
        {"ack-interval", required_argument, nullptr, 'T'},
        {"address", required_argument, nullptr, 'b'},
        {"adapter", required_argument, nullptr, 'a'},
        {"help", no_argument, nullptr, 'h'},
        {nullptr, 0, nullptr, 0},
    };
    int c;
    unsigned long v = 0;
    while ((c = getopt_long(argc, argv, "o:ds:t:x:S:L:G:W:N:T:b:a:h", longopts, nullptr)) != -1) {
        switch (c) {
            case 'W':
                if (!parse_uint(optarg, "--settle", 0, 600, v)) return false;
                opt.settle_s = static_cast<uint32_t>(v);
                break;
            case 'x': opt.trace = optarg; break;
            case 'L': {
                opt.live_ids.clear();
                std::string list(optarg);
                size_t pos = 0;
                for (;;) {
                    const size_t comma = list.find(',', pos);
                    const std::string item = list.substr(pos, comma - pos);
                    char* end = nullptr;
                    const unsigned long id = std::strtoul(item.c_str(), &end, 16);
                    if (item.empty() || *end || id > jp::kId29Mask) {
                        std::fprintf(stderr, "invalid --live-ids: %s\n", optarg);
                        return false;
                    }
                    opt.live_ids.push_back(static_cast<uint32_t>(id));
                    if (comma == std::string::npos) break;
                    pos = comma + 1;
                }
                if (opt.live_ids.size() > jp::kMaxLiveIds) {
                    std::fprintf(stderr, "--live-ids: at most %zu\n", jp::kMaxLiveIds);
                    return false;
                }
                break;
            }
            case 'S':
                if (!parse_uint(optarg, "--silence", 1, 3600, v)) return false;
                opt.silence_s = static_cast<uint32_t>(v);
                break;
            case 'G':
                if (!parse_uint(optarg, "--give-up", 1, 86400, v)) return false;
                opt.give_up_s = static_cast<uint32_t>(v);
                break;
            case 'o': opt.out = optarg; break;
            case 'd': opt.drain = true; break;
            case 's':
                if (!parse_uint(optarg, "--stop-at", 1, UINT32_MAX, v)) return false;
                opt.stop_at = static_cast<uint32_t>(v);
                break;
            case 't':
                if (!parse_uint(optarg, "--duration", 1, 86400, v)) return false;
                opt.duration_s = static_cast<uint32_t>(v);
                break;
            case 'N':
                if (!parse_uint(optarg, "--ack-every", 1, 65535, v)) return false;
                opt.ack_every = static_cast<uint32_t>(v);
                break;
            case 'T':
                if (!parse_uint(optarg, "--ack-interval", 1, 60000, v)) return false;
                opt.ack_interval_ms = static_cast<uint32_t>(v);
                break;
            case 'b': opt.address = optarg; break;
            case 'a': opt.adapter = optarg; break;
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

// Walks a GetManagedObjects reply (a{oa{sa{sv}}}). The callback must consume
// the variant (read it) and return 1, or return 0 to have it skipped.
using PropertyVisitor =
    std::function<int(const char* path, const char* iface, const char* prop, sd_bus_message* m)>;

int walk_managed_objects(sd_bus_message* m, const PropertyVisitor& visit) {
    int r = sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{oa{sa{sv}}}");
    if (r < 0) return r;
    while ((r = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "oa{sa{sv}}")) > 0) {
        const char* path = nullptr;
        if ((r = sd_bus_message_read(m, "o", &path)) < 0) return r;
        if ((r = sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sa{sv}}")) < 0) return r;
        while ((r = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sa{sv}")) > 0) {
            const char* iface = nullptr;
            if ((r = sd_bus_message_read(m, "s", &iface)) < 0) return r;
            if ((r = sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sv}")) < 0) return r;
            while ((r = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sv")) > 0) {
                const char* prop = nullptr;
                if ((r = sd_bus_message_read(m, "s", &prop)) < 0) return r;
                r = visit(path, iface, prop, m);
                if (r < 0) return r;
                if (r == 0 && (r = sd_bus_message_skip(m, "v")) < 0) return r;
                if ((r = sd_bus_message_exit_container(m)) < 0) return r;
            }
            if (r < 0) return r;
            if ((r = sd_bus_message_exit_container(m)) < 0) return r;  // a{sv}
            if ((r = sd_bus_message_exit_container(m)) < 0) return r;  // dict entry
        }
        if (r < 0) return r;
        if ((r = sd_bus_message_exit_container(m)) < 0) return r;  // a{sa{sv}}
        if ((r = sd_bus_message_exit_container(m)) < 0) return r;  // dict entry
    }
    if (r < 0) return r;
    return sd_bus_message_exit_container(m);
}

// Reads a variant holding "as" and reports whether it contains `needle`.
int variant_strv_contains(sd_bus_message* m, std::string_view needle, bool& found) {
    found = false;
    int r = sd_bus_message_enter_container(m, SD_BUS_TYPE_VARIANT, "as");
    if (r < 0) return r;
    if ((r = sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "s")) < 0) return r;
    const char* s = nullptr;
    while ((r = sd_bus_message_read(m, "s", &s)) > 0)
        if (needle == s) found = true;
    if (r < 0) return r;
    if ((r = sd_bus_message_exit_container(m)) < 0) return r;
    return sd_bus_message_exit_container(m);
}

bool variant_is(sd_bus_message* m, const char* type) {
    const char* contents = nullptr;
    return sd_bus_message_peek_type(m, nullptr, &contents) >= 0 && contents &&
           std::strcmp(contents, type) == 0;
}

double percentile(std::vector<float> v, double p) {
    if (v.empty()) return 0;
    const size_t k = static_cast<size_t>(p * static_cast<double>(v.size() - 1) + 0.5);
    std::nth_element(v.begin(), v.begin() + static_cast<long>(k), v.end());
    return v[k];
}

class Client {
public:
    Client(sd_event* event, sd_bus* bus, Options opt, jp::Journal& out)
        : event_(event),
          bus_(bus),
          opt_(std::move(opt)),
          adapter_path_("/org/bluez/" + opt_.adapter),
          out_(out),
          rx_(out.last_seq() + 1, {opt_.ack_every, opt_.ack_interval_ms}),
          monitor_(make_heartbeat_config(opt_), opt_.live_ids) {
        load_known_path();
    }

    ~Client() {
        close_data();
        if (trace_) std::fclose(trace_);
    }

    bool open_trace() {
        if (opt_.trace.empty()) return true;
        trace_ = std::fopen(opt_.trace.c_str(), "w");
        if (!trace_) {
            logf("cannot open %s: %s", opt_.trace.c_str(), std::strerror(errno));
            return false;
        }
        std::fputs("seq,timestamp_ms,rx_ms,packet_records\n", trace_);
        return true;
    }

    void interrupt() { interrupted_ = true; }

    // Runs sessions until the stop condition is met, reconnecting after a lost
    // link or a failed setup. Gives up only after --give-up seconds without
    // receiving a single new record.
    int run() {
        if (!open_trace()) return 1;
        int rc = 0;
        uint64_t last_new_ms = mono_ms();
        uint32_t last_seen = rx_.last_in_order();
        for (;;) {
            const SessionEnd end = run_session();
            if (end == SessionEnd::Fatal) {
                rc = 1;
                break;
            }
            if (done_ || interrupted_) break;

            const uint64_t now = mono_ms();
            if (rx_.last_in_order() != last_seen) {
                last_seen = rx_.last_in_order();
                last_new_ms = now;
            }
            if (now - last_new_ms >= uint64_t{opt_.give_up_s} * 1000) {
                logf("no new records for %u s; giving up", opt_.give_up_s);
                rc = 4;
                break;
            }
            if (end == SessionEnd::LinkLost && outage_start_ms_ == 0)
                outage_start_ms_ = last_rx_ms_ ? last_rx_ms_ : now;
            ++reconnects_;
            logf("reconnecting (attempt %llu) in 1 s",
                 static_cast<unsigned long long>(reconnects_));
            run_until([] { return false; }, 1000);
        }
        if (interrupted_) rc = 130;
        print_summary();
        return rc;
    }

private:
    enum class SessionEnd { Done, LinkLost, SetupFailed, Fatal };

    static jp::HeartbeatConfig make_heartbeat_config(const Options& opt) {
        jp::HeartbeatConfig c;
        c.reconnect_ms = opt.silence_s * 1000;
        return c;
    }

    SessionEnd run_session() {
        reset_session();
        if (!wait_adapter_powered() || !locate_device() || !connect_device() ||
            !wait_services_resolved() || !find_characteristics()) {
            end_session(false);
            return SessionEnd::SetupFailed;
        }

        jp::Status st;
        if (!read_status(st, kCallTimeoutUsec)) {
            end_session(false);
            return SessionEnd::SetupFailed;
        }
        logf("Status: journal %u..%u, acked %u, W=%u, MTU %u, retransmits %u, flags 0x%02x",
             st.first_seq, st.last_seq, st.acked_seq, st.window, st.mtu, st.retransmits, st.flags);
        if (rx_.next_expected() > st.last_seq + 1) {
            logf("output journal ends at %u but the peripheral has only %u records: wrong %s?",
                 rx_.last_in_order(), st.last_seq, opt_.out.c_str());
            end_session(false);
            return SessionEnd::Fatal;
        }
        if (st.window && opt_.ack_every > st.window / 2u) {
            const uint32_t n = std::max<uint32_t>(1, st.window / 2u);
            logf("WARNING: --ack-every %u exceeds W/2 = %u; using %u", opt_.ack_every, n, n);
            rx_.set_policy({n, opt_.ack_interval_ms});
        }
        if (sessions_ == 0) {
            // The drain target is the journal as it was when the test began.
            target_ = opt_.stop_at ? opt_.stop_at : (opt_.drain ? st.last_seq : 0);
            start_seq_ = rx_.next_expected();
        }
        ++sessions_;

        if (!acquire_notify()) {
            end_session(false);
            return SessionEnd::SetupFailed;
        }
        subscribe_heartbeat();
        send_time_anchor();
        monitor_.start_session(mono_ms());
        if (sessions_ == 1 && opt_.settle_s) {
            logf("settling %u s before START", opt_.settle_s);
            run_until([] { return false; }, uint64_t{opt_.settle_s} * 1000);
        }
        const uint32_t from = rx_.next_expected();
        if (!write_control_sync(jp::Command::Start, from)) {
            end_session(false);
            return SessionEnd::SetupFailed;
        }
        const uint64_t now = mono_ms();
        if (start_ms_ == 0) start_ms_ = now;
        session_start_ms_ = now;
        last_packet_ms_ = now;
        rx_.new_session(now);
        last_progress_ms_ = now;
        progress_records_ = session_records_;
        logf("session %llu: START %u sent%s", static_cast<unsigned long long>(sessions_), from,
             target_ ? (" (stop at " + std::to_string(target_) + ")").c_str() : "");

        if (target_ && from > target_) done_ = true;
        sd_event_source* src = nullptr;
        bus::check(sd_event_add_time_relative(event_, &src, CLOCK_MONOTONIC, kTickUsec, 1000,
                                              &Client::on_tick, this),
                   "tick timer");
        tick_.reset(src);
        sd_event_source_set_enabled(src, SD_EVENT_ON);

        run_until([this] { return done_ || link_lost_; }, 0);

        if (link_lost_) {
            monitor_.on_disconnect();
            update_state(mono_ms());
            logf("session %llu: link lost at seq %u (%s)", static_cast<unsigned long long>(sessions_),
                 rx_.last_in_order(), link_lost_reason_.c_str());
            end_session(false);
            return SessionEnd::LinkLost;
        }
        finish_session();
        return SessionEnd::Done;
    }

    void reset_session() {
        device_path_.clear();
        data_path_.clear();
        control_path_.clear();
        status_path_.clear();
        live_path_.clear();
        status_match_.reset();
        live_match_.reset();
        close_data();
        tick_.reset();
        mtu_ = 0;
        link_lost_ = false;
        link_lost_reason_.clear();
    }

    // Releases the link after a failed or lost session so the next attempt
    // starts from a clean state.
    void end_session(bool) {
        tick_.reset();
        close_data();
        if (device_path_.empty()) return;
        bus::ScopedError err;
        sd_bus_call_method(bus_, bus::kBluez, device_path_.c_str(), kDeviceIface, "Disconnect",
                           err.get(), nullptr, "");
    }

    // ---- event-loop helper ---------------------------------------------------

    // Runs the event loop until pred() is true; timeout 0 means no timeout.
    bool run_until(const std::function<bool()>& pred, uint64_t timeout_ms) {
        const uint64_t deadline = timeout_ms ? mono_ms() + timeout_ms : 0;
        while (!pred()) {
            if (interrupted_) return false;
            if (deadline && mono_ms() >= deadline) return false;
            const int r = sd_event_run(event_, 100000);
            if (r < 0) {
                logf("event loop: %s", std::strerror(-r));
                return false;
            }
        }
        return true;
    }

    // ---- setup -----------------------------------------------------------------

    bool wait_adapter_powered() {
        auto powered = [this] {
            bus::ScopedError err;
            int p = 0;
            return sd_bus_get_property_trivial(bus_, bus::kBluez, adapter_path_.c_str(),
                                               kAdapterIface, "Powered", err.get(), 'b', &p) >= 0 &&
                   p;
        };
        if (powered()) return true;
        logf("waiting for adapter %s to be powered", opt_.adapter.c_str());
        return run_until(powered, 0);
    }

    struct DeviceInfo {
        std::string path;
        bool connected = false;
        bool has_service = false;
        bool has_rssi = false;  // heard during the current discovery
    };

    std::vector<DeviceInfo> list_devices() {
        std::vector<DeviceInfo> devices;
        bus::ScopedError err;
        sd_bus_message* reply = nullptr;
        if (sd_bus_call_method(bus_, bus::kBluez, "/", "org.freedesktop.DBus.ObjectManager",
                               "GetManagedObjects", err.get(), &reply, "") < 0) {
            logf("GetManagedObjects: %s", err.message());
            return devices;
        }
        bus::MessagePtr hold(reply);
        const std::string prefix = adapter_path_ + "/dev_";
        walk_managed_objects(reply, [&](const char* path, const char* iface, const char* prop,
                                        sd_bus_message* m) -> int {
            if (std::strcmp(iface, kDeviceIface) != 0) return 0;
            if (std::string_view(path).rfind(prefix, 0) != 0) return 0;
            if (devices.empty() || devices.back().path != path) devices.push_back({path});
            if (std::strcmp(prop, "Connected") == 0 && variant_is(m, "b")) {
                int b = 0;
                const int r = sd_bus_message_read(m, "v", "b", &b);
                devices.back().connected = b;
                return r < 0 ? r : 1;
            }
            if (std::strcmp(prop, "RSSI") == 0) {
                devices.back().has_rssi = true;
                return 0;  // value not needed; skipped by the walker
            }
            if (std::strcmp(prop, "UUIDs") == 0 && variant_is(m, "as")) {
                bool found = false;
                const int r = variant_strv_contains(m, jp::kServiceUuid, found);
                devices.back().has_service = found;
                return r < 0 ? r : 1;
            }
            return 0;
        });
        return devices;
    }

    std::string address_path(const std::string& addr) const {
        std::string p = adapter_path_ + "/dev_";
        for (char c : addr) p += (c == ':') ? '_' : static_cast<char>(std::toupper(c));
        return p;
    }

    // The peripheral's device path is kept in OUT.peer so that a restarted
    // client can still recognise (and drop from the cache) a device whose
    // cached UUIDs no longer list the service; see is_peripheral().
    std::string peer_file() const { return opt_.out + ".peer"; }

    void load_known_path() {
        FILE* f = std::fopen(peer_file().c_str(), "r");
        if (!f) return;
        char line[256] = {};
        if (std::fgets(line, sizeof line, f)) {
            std::string p(line);
            while (!p.empty() && (p.back() == '\n' || p.back() == '\r')) p.pop_back();
            if (p.rfind(adapter_path_ + "/dev_", 0) == 0) known_path_ = p;
        }
        std::fclose(f);
    }

    void remember_path(const std::string& path) {
        if (path == known_path_) return;
        known_path_ = path;
        FILE* f = std::fopen(peer_file().c_str(), "w");
        if (!f) return;
        std::fprintf(f, "%s\n", path.c_str());
        std::fclose(f);
    }

    // The peripheral is identified by its advertised service UUID, by --address,
    // or by the device path remembered from an earlier session. The last one
    // matters after the peripheral restarts: bluetoothd drops the vanished
    // service from the cached device's UUIDs (Service Changed) and, because
    // that device's services were resolved, does not put the advertised UUID
    // back, so a UUID-only match would never find it again.
    bool is_peripheral(const DeviceInfo& d) const {
        if (!opt_.address.empty()) return d.path == address_path(opt_.address);
        return d.has_service || (!known_path_.empty() && d.path == known_path_);
    }

    bool locate_device() {
        const auto devices = list_devices();
        for (const auto& d : devices) {
            if (is_peripheral(d) && d.connected && d.has_service) {
                device_path_ = d.path;
                logf("using already connected %s", device_path_.c_str());
                remember_path(device_path_);
                return true;
            }
        }
        // Drop cached entries so that discovery reports the device afresh and
        // the GATT database is re-read (handles change when the peripheral
        // restarts).
        for (const auto& d : devices) {
            if (!is_peripheral(d)) continue;
            bus::ScopedError err;
            if (sd_bus_call_method(bus_, bus::kBluez, adapter_path_.c_str(), kAdapterIface,
                                   "RemoveDevice", err.get(), nullptr, "o", d.path.c_str()) < 0)
                logf("RemoveDevice %s: %s", d.path.c_str(), err.message());
        }
        return discover();
    }

    bool set_discovery_filter() {
        sd_bus_message* m = nullptr;
        int r = sd_bus_message_new_method_call(bus_, &m, bus::kBluez, adapter_path_.c_str(),
                                               kAdapterIface, "SetDiscoveryFilter");
        if (r < 0) return false;
        bus::MessagePtr hold(m);
        r = sd_bus_message_append(m, "a{sv}", 2, "UUIDs", "as", 1, jp::kServiceUuid, "Transport",
                                  "s", "le");
        if (r < 0) return false;
        bus::ScopedError err;
        if (sd_bus_call(bus_, m, kCallTimeoutUsec, err.get(), nullptr) < 0) {
            logf("SetDiscoveryFilter: %s", err.message());
            return false;
        }
        return true;
    }

    void discovery(bool on) {
        bus::ScopedError err;
        sd_bus_call_method(bus_, bus::kBluez, adapter_path_.c_str(), kAdapterIface,
                           on ? "StartDiscovery" : "StopDiscovery", err.get(), nullptr, "");
    }

    bool discover() {
        if (!set_discovery_filter()) return false;
        const uint64_t t0 = mono_ms();
        const uint64_t deadline = t0 + uint64_t{opt_.find_timeout_s} * 1000;
        logf("scanning for service %s", jp::kServiceUuid);
        while (mono_ms() < deadline && !interrupted_) {
            discovery(true);
            std::string stale_note;
            const bool found = run_until(
                [this, &stale_note] {
                    for (const auto& d : list_devices()) {
                        // A device known only by its path must have been heard
                        // in this discovery (RSSI set), not just be cached.
                        if (!is_peripheral(d) || (!d.has_service && !d.has_rssi)) continue;
                        if (!d.has_service)
                            stale_note = " (advertising, but the cached device lacks the "
                                         "service UUID)";
                        device_path_ = d.path;
                        return true;
                    }
                    return false;
                },
                kRediscoverMs);
            discovery(false);
            if (found) {
                logf("found %s in %llu ms%s", device_path_.c_str(),
                     static_cast<unsigned long long>(mono_ms() - t0), stale_note.c_str());
                remember_path(device_path_);
                return true;
            }
            logf("not found yet, restarting discovery");
        }
        logf("peripheral not found within %u s", opt_.find_timeout_s);
        return false;
    }

    bool connect_device() {
        for (int attempt = 1; attempt <= 3 && !interrupted_; ++attempt) {
            const uint64_t t0 = mono_ms();
            bus::ScopedError err;
            sd_bus_message* m = nullptr;
            int r = sd_bus_message_new_method_call(bus_, &m, bus::kBluez, device_path_.c_str(),
                                                   kDeviceIface, "Connect");
            if (r < 0) return false;
            bus::MessagePtr hold(m);
            r = sd_bus_call(bus_, m, 30 * 1000000ULL, err.get(), nullptr);
            if (r >= 0) {
                logf("connected in %llu ms", static_cast<unsigned long long>(mono_ms() - t0));
                return true;
            }
            logf("Connect attempt %d failed: %s: %s", attempt, err.name(), err.message());
        }
        return false;
    }

    bool wait_services_resolved() {
        const uint64_t t0 = mono_ms();
        const bool ok = run_until(
            [this] {
                bus::ScopedError err;
                int b = 0;
                return sd_bus_get_property_trivial(bus_, bus::kBluez, device_path_.c_str(),
                                                   kDeviceIface, "ServicesResolved", err.get(),
                                                   'b', &b) >= 0 &&
                       b;
            },
            20000);
        if (ok) logf("services resolved in %llu ms", static_cast<unsigned long long>(mono_ms() - t0));
        else logf("services not resolved within 20 s");
        return ok;
    }

    bool find_characteristics() {
        bus::ScopedError err;
        sd_bus_message* reply = nullptr;
        if (sd_bus_call_method(bus_, bus::kBluez, "/", "org.freedesktop.DBus.ObjectManager",
                               "GetManagedObjects", err.get(), &reply, "") < 0)
            return false;
        bus::MessagePtr hold(reply);
        const std::string prefix = device_path_ + "/";
        walk_managed_objects(reply, [&](const char* path, const char* iface, const char* prop,
                                        sd_bus_message* m) -> int {
            if (std::strcmp(iface, kCharIface) != 0 || std::strcmp(prop, "UUID") != 0) return 0;
            if (std::string_view(path).rfind(prefix, 0) != 0 || !variant_is(m, "s")) return 0;
            const char* uuid = nullptr;
            const int r = sd_bus_message_read(m, "v", "s", &uuid);
            if (r < 0) return r;
            if (std::strcmp(uuid, jp::kJournalDataUuid) == 0) data_path_ = path;
            else if (std::strcmp(uuid, jp::kControlUuid) == 0) control_path_ = path;
            else if (std::strcmp(uuid, jp::kStatusUuid) == 0) status_path_ = path;
            else if (std::strcmp(uuid, jp::kLiveDataUuid) == 0) live_path_ = path;
            return 1;
        });
        if (data_path_.empty() || control_path_.empty() || status_path_.empty()) {
            logf("Ackline service characteristics not found under %s", device_path_.c_str());
            return false;
        }
        return true;
    }

    bool read_status(jp::Status& st, uint64_t timeout_usec) {
        sd_bus_message* m = nullptr;
        if (sd_bus_message_new_method_call(bus_, &m, bus::kBluez, status_path_.c_str(), kCharIface,
                                           "ReadValue") < 0)
            return false;
        bus::MessagePtr hold(m);
        sd_bus_message_append(m, "a{sv}", 0);
        bus::ScopedError err;
        sd_bus_message* reply = nullptr;
        if (sd_bus_call(bus_, m, timeout_usec, err.get(), &reply) < 0) {
            logf("read Status: %s: %s", err.name(), err.message());
            return false;
        }
        bus::MessagePtr hold_reply(reply);
        const void* data = nullptr;
        size_t size = 0;
        if (sd_bus_message_read_array(reply, 'y', &data, &size) < 0) return false;
        const auto s = jp::decode_status(static_cast<const uint8_t*>(data), size);
        if (!s) {
            logf("Status has %zu bytes, expected %zu", size, jp::kStatusSize);
            return false;
        }
        st = *s;
        return true;
    }

    bool acquire_notify() {
        sd_bus_message* m = nullptr;
        if (sd_bus_message_new_method_call(bus_, &m, bus::kBluez, data_path_.c_str(), kCharIface,
                                           "AcquireNotify") < 0)
            return false;
        bus::MessagePtr hold(m);
        sd_bus_message_append(m, "a{sv}", 0);
        bus::ScopedError err;
        sd_bus_message* reply = nullptr;
        if (sd_bus_call(bus_, m, kCallTimeoutUsec, err.get(), &reply) < 0) {
            logf("AcquireNotify: %s: %s", err.name(), err.message());
            return false;
        }
        bus::MessagePtr hold_reply(reply);
        int fd = -1;
        uint16_t mtu = 0;
        if (sd_bus_message_read(reply, "hq", &fd, &mtu) < 0) return false;
        // The descriptor belongs to the message; keep our own copy.
        data_fd_ = fcntl(fd, F_DUPFD_CLOEXEC, 3);
        if (data_fd_ < 0) return false;
        mtu_ = mtu;
        sd_event_source* src = nullptr;
        if (sd_event_add_io(event_, &src, data_fd_, EPOLLIN | EPOLLRDHUP, &Client::on_data, this) <
            0)
            return false;
        data_source_.reset(src);
        logf("AcquireNotify: MTU %u, %zu record(s) per notification", mtu_,
             jp::records_per_notification(mtu_));
        return true;
    }

    // ---- heartbeat: Status and Live Data notifications, TIME_ANCHOR -----------

    // StartNotify on Status (heartbeat) and, if the peripheral has it, Live
    // Data; BlueZ reports each notification as PropertiesChanged(Value).
    void subscribe_heartbeat() {
        auto subscribe = [this](const std::string& path, bus::SlotPtr& slot,
                                sd_bus_message_handler_t handler, const char* what) {
            if (path.empty()) return;
            sd_bus_slot* sl = nullptr;
            if (sd_bus_match_signal(bus_, &sl, bus::kBluez, path.c_str(), bus::kPropertiesIface,
                                    "PropertiesChanged", handler, this) < 0) {
                logf("%s: cannot watch notifications", what);
                return;
            }
            slot.reset(sl);
            bus::ScopedError err;
            if (sd_bus_call_method(bus_, bus::kBluez, path.c_str(), kCharIface, "StartNotify",
                                   err.get(), nullptr, "") < 0)
                logf("%s StartNotify: %s: %s", what, err.name(), err.message());
        };
        subscribe(status_path_, status_match_, &Client::on_status_changed, "Status");
        subscribe(live_path_, live_match_, &Client::on_live_changed, "Live Data");
        if (live_path_.empty() && sessions_ == 1) logf("peripheral has no Live Data characteristic");
    }

    // Reads the new Value (ay) out of PropertiesChanged; false if absent.
    static bool changed_value(sd_bus_message* m, const void** data, size_t* size) {
        const char* iface = nullptr;
        if (sd_bus_message_read(m, "s", &iface) < 0 || std::strcmp(iface, kCharIface) != 0)
            return false;
        if (sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sv}") < 0) return false;
        while (sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sv") > 0) {
            const char* key = nullptr;
            if (sd_bus_message_read(m, "s", &key) < 0) return false;
            if (std::strcmp(key, "Value") == 0 && variant_is(m, "ay")) {
                if (sd_bus_message_enter_container(m, SD_BUS_TYPE_VARIANT, "ay") < 0) return false;
                return sd_bus_message_read_array(m, 'y', data, size) >= 0;
            }
            if (sd_bus_message_skip(m, "v") < 0) return false;
            sd_bus_message_exit_container(m);
        }
        return false;
    }

    static int on_status_changed(sd_bus_message* m, void* userdata, sd_bus_error*) {
        auto* self = static_cast<Client*>(userdata);
        const void* data = nullptr;
        size_t size = 0;
        if (!changed_value(m, &data, &size)) return 0;
        const auto st = jp::decode_status(static_cast<const uint8_t*>(data), size);
        const uint64_t now = mono_ms();
        if (!st) {
            ++self->bad_status_;
            return 0;
        }
        if (self->last_status_ms_) {
            const uint64_t gap = now - self->last_status_ms_;
            self->max_status_gap_ms_ = std::max(self->max_status_gap_ms_, gap);
        }
        self->last_status_ms_ = now;
        ++self->status_notifications_;
        self->monitor_.on_status(*st, now);
        self->update_state(now);
        return 0;
    }

    static int on_live_changed(sd_bus_message* m, void* userdata, sd_bus_error*) {
        auto* self = static_cast<Client*>(userdata);
        const void* data = nullptr;
        size_t size = 0;
        if (!changed_value(m, &data, &size)) return 0;
        const auto* bytes = static_cast<const uint8_t*>(data);
        const uint64_t now = mono_ms();
        if (size == 0 || size % jp::kRecordSize) {
            ++self->bad_live_;
            return 0;
        }
        for (size_t off = 0; off < size; off += jp::kRecordSize) {
            const auto r = jp::decode_record(bytes + off);
            if (!r || r->seq != 0 || r->type != jp::RecordType::Frame) {
                ++self->bad_live_;
                continue;
            }
            ++self->live_records_;
            self->monitor_.on_live(*r, now);
        }
        self->update_state(now);
        return 0;
    }

    // Logs every change of the vehicle-side state; tests time transitions
    // from these lines (docs/protocol.md).
    void update_state(uint64_t now) {
        const jp::LinkState s = monitor_.evaluate(now);
        if (s == state_ && state_known_) return;
        const std::string why = monitor_.detail(now);
        logf("state: %s%s%s%s", state_known_ ? jp::state_name(state_) : "-",
             " -> ", jp::state_name(s), why.empty() ? "" : (" (" + why + ")").c_str());
        state_ = s;
        state_known_ = true;
        ++state_changes_;
    }

    // TIME_ANCHOR before START: the peripheral journals it and the record
    // comes back in the stream, where it is checked (H6).
    void send_time_anchor() {
        sd_bus_message* m = nullptr;
        if (sd_bus_message_new_method_call(bus_, &m, bus::kBluez, control_path_.c_str(),
                                           kCharIface, "WriteValue") < 0)
            return;
        bus::MessagePtr msg(m);
        const uint64_t now = real_ms();
        const auto bytes = jp::encode_time_anchor(now);
        if (sd_bus_message_append_array(m, 'y', bytes.data(), bytes.size()) < 0 ||
            sd_bus_message_append(m, "a{sv}", 1, "type", "s", "request") < 0)
            return;
        bus::ScopedError err;
        if (sd_bus_call(bus_, m, kCallTimeoutUsec, err.get(), nullptr) < 0) {
            logf("TIME_ANCHOR: %s: %s", err.name(), err.message());
            return;
        }
        anchors_sent_.push_back(now);
    }

    // Device events and time anchors arriving in the journal stream.
    void note_journal_record(const jp::Record& r) {
        if (!jp::record_well_formed(r)) {
            ++malformed_;
            return;
        }
        if (r.type == jp::RecordType::Frame) return;
        if (r.type == jp::RecordType::TimeAnchor) {
            ++anchors_received_;
            uint64_t client_ms = 0;
            for (int i = 5; i >= 0; --i) client_ms = (client_ms << 8) | r.data[i];
            const bool ours = std::find(anchors_sent_.begin(), anchors_sent_.end(), client_ms) !=
                              anchors_sent_.end();
            if (ours) ++anchors_matched_;
            logf("time anchor seq %u: client %llu ms, peripheral %llu ms (%+lld ms)%s", r.seq,
                 static_cast<unsigned long long>(client_ms),
                 static_cast<unsigned long long>(r.timestamp_ms),
                 static_cast<long long>(r.timestamp_ms) - static_cast<long long>(client_ms),
                 ours ? ", sent by this client" : "");
            return;
        }
        ++events_;
        uint32_t v = 0;
        for (int i = 3; i >= 0; --i) v = (v << 8) | r.data[i];
        static const char* const names[] = {"?", "process start", "bus went silent",
                                             "bus resumed", "journal recovered",
                                             "engine stopped", "engine started",
                                             "request window open", "request window closed",
                                             "source queue loss", "incomplete transport",
                                             "records lost"};
        const char* name = r.id < 12 ? names[r.id] : "unknown event";
        if (r.id == static_cast<uint32_t>(jp::EventCode::RecordsLost)) {
            uint32_t count = 0;
            for (int i = 7; i >= 4; --i) count = (count << 8) | r.data[i];
            if (r.seq == v)  // one line per lost range, not per placeholder
                logf("event seq %u: records lost after a power cut, %u..%u", r.seq, v,
                     v + count - 1);
        } else if (r.id == static_cast<uint32_t>(jp::EventCode::BusSilent))
            logf("event seq %u: %s, last frame %u ms ago, cause %u", r.seq, name, v, r.data[4]);
        else
            logf("event seq %u: %s (%u)", r.seq, name, v);
    }

    // ---- Control writes --------------------------------------------------------

    bus::MessagePtr control_message(jp::Command cmd, uint32_t seq) {
        sd_bus_message* m = nullptr;
        if (sd_bus_message_new_method_call(bus_, &m, bus::kBluez, control_path_.c_str(),
                                           kCharIface, "WriteValue") < 0)
            return nullptr;
        bus::MessagePtr msg(m);
        const auto bytes = jp::encode_control({cmd, seq});
        if (sd_bus_message_append_array(m, 'y', bytes.data(), bytes.size()) < 0 ||
            sd_bus_message_append(m, "a{sv}", 1, "type", "s", "request") < 0)
            return nullptr;
        return msg;
    }

    bool write_control_sync(jp::Command cmd, uint32_t seq) {
        auto m = control_message(cmd, seq);
        if (!m) return false;
        bus::ScopedError err;
        if (sd_bus_call(bus_, m.get(), kCallTimeoutUsec, err.get(), nullptr) < 0) {
            logf("write %s %u: %s: %s", jp::command_name(cmd), seq, err.name(), err.message());
            return false;
        }
        return true;
    }

    void write_control_async(jp::Command cmd, uint32_t seq) {
        auto m = control_message(cmd, seq);
        if (!m) return;
        const bool is_ack = cmd == jp::Command::Ack;
        const int r = sd_bus_call_async(bus_, nullptr, m.get(),
                                        is_ack ? &Client::on_ack_reply : &Client::on_start_reply,
                                        this, kCallTimeoutUsec);
        if (r < 0) logf("send %s %u: %s", jp::command_name(cmd), seq, std::strerror(-r));
    }

    static int on_ack_reply(sd_bus_message* m, void* userdata, sd_bus_error*) {
        auto* self = static_cast<Client*>(userdata);
        self->rx_.ack_done();
        if (sd_bus_message_is_method_error(m, nullptr)) {
            const sd_bus_error* e = sd_bus_message_get_error(m);
            logf("ACK rejected: %s: %s", e->name, e->message);
            ++self->ack_errors_;
        }
        return 0;
    }

    static int on_start_reply(sd_bus_message* m, void*, sd_bus_error*) {
        if (sd_bus_message_is_method_error(m, nullptr)) {
            const sd_bus_error* e = sd_bus_message_get_error(m);
            logf("START rejected: %s: %s", e->name, e->message);
        }
        return 0;
    }

    // ---- streaming -------------------------------------------------------------

    static int on_data(sd_event_source*, int fd, uint32_t revents, void* userdata) {
        auto* self = static_cast<Client*>(userdata);
        if (revents & EPOLLIN) self->drain_socket(fd);
        if (revents & (EPOLLHUP | EPOLLRDHUP | EPOLLERR)) {
            self->drain_socket(fd);
            self->close_data();
            self->link_lost_ = true;
            self->link_lost_reason_ = "notification socket closed";
        }
        return 0;
    }

    void drain_socket(int fd) {
        uint8_t buf[1024];
        for (;;) {
            const ssize_t n = recv(fd, buf, sizeof buf, MSG_DONTWAIT);
            if (n <= 0) return;
            const uint64_t now_real = real_ms();
            const uint64_t now_mono = mono_ms();
            ++packets_;
            last_packet_ms_ = now_mono;
            monitor_.on_journal_data(now_mono);
            accepted_buf_.clear();
            const auto res = rx_.on_packet(buf, static_cast<size_t>(n), accepted_buf_);
            if (!accepted_buf_.empty()) {
                if (first_rx_ms_ == 0) first_rx_ms_ = now_mono;
                if (outage_start_ms_) {
                    const uint64_t gap = now_mono - outage_start_ms_;
                    outages_ms_.push_back(gap);
                    logf("resumed at seq %u after %.1f s without data", accepted_buf_.front().seq,
                         static_cast<double>(gap) / 1000.0);
                    outage_start_ms_ = 0;
                }
                last_rx_ms_ = now_mono;
                session_records_ += accepted_buf_.size();
                for (const auto& r : accepted_buf_) {
                    note_journal_record(r);
                    lat_t_.push_back(static_cast<float>(now_mono - start_ms_) / 1000.0f);
                    lat_ms_.push_back(static_cast<float>(static_cast<int64_t>(now_real) -
                                                         static_cast<int64_t>(r.timestamp_ms)));
                    if (trace_)
                        std::fprintf(trace_, "%u,%llu,%llu,%zd\n", r.seq,
                                     static_cast<unsigned long long>(r.timestamp_ms),
                                     static_cast<unsigned long long>(now_real),
                                     n / static_cast<ssize_t>(jp::kRecordSize));
                }
                if (!out_.append(accepted_buf_)) {
                    logf("cannot write %s: %s", opt_.out.c_str(), std::strerror(errno));
                    done_ = true;
                    return;
                }
            }
            if (res.need_restart) {
                logf("gap: expected %u; restarting (START %u)", rx_.next_expected(),
                     rx_.next_expected());
                write_control_async(jp::Command::Start, rx_.next_expected());
                rx_.restart_sent(now_mono);
            }
            if (target_ && rx_.last_in_order() >= target_) done_ = true;
        }
    }

    static int on_tick(sd_event_source* src, uint64_t now_usec, void* userdata) {
        auto* self = static_cast<Client*>(userdata);
        const uint64_t now = mono_ms();
        if (self->rx_.ack_due(now)) {
            self->write_control_async(jp::Command::Ack, self->rx_.last_in_order());
            self->rx_.ack_sent(now);
        }
        if (self->rx_.restart_overdue(now, kRestartTimeoutMs)) {
            logf("restart unanswered for %llu ms; resending START %u",
                 static_cast<unsigned long long>(kRestartTimeoutMs), self->rx_.next_expected());
            self->write_control_async(jp::Command::Start, self->rx_.next_expected());
            self->rx_.restart_sent(now);
        }
        if (self->opt_.duration_s && now - self->start_ms_ >= uint64_t{self->opt_.duration_s} * 1000)
            self->done_ = true;
        self->update_state(now);
        if (!self->done_ && !self->link_lost_ && self->monitor_.reconnect_due(now)) {
            self->link_lost_ = true;
            self->link_lost_reason_ = "no notification for " + std::to_string(self->opt_.silence_s) +
                                      " s (data, Status, Live Data)";
        }
        if (self->link_lost_ || !self->tick_) return 0;
        if (now - self->last_progress_ms_ >= kProgressMs) {
            const uint64_t recs = self->session_records_ - self->progress_records_;
            const double secs = static_cast<double>(now - self->last_progress_ms_) / 1000.0;
            logf("progress: next %u, %.0f records/s, %.1f kB/s, dup %llu, gaps %llu",
                 self->rx_.next_expected(), static_cast<double>(recs) / secs,
                 static_cast<double>(recs) * jp::kRecordSize / 1000.0 / secs,
                 static_cast<unsigned long long>(self->rx_.duplicates()),
                 static_cast<unsigned long long>(self->rx_.gaps()));
            self->last_progress_ms_ = now;
            self->progress_records_ = self->session_records_;
        }
        sd_event_source_set_time(src, now_usec + kTickUsec);
        return 0;
    }

    void finish_session() {
        // Final cumulative ACK and STOP, synchronously, then release the link.
        // BlueZ allows one outstanding write per characteristic, so let an
        // asynchronous ACK still in flight complete first (its response can
        // queue behind notifications inside bluetoothd for over a second).
        tick_.reset();
        const bool was_interrupted = interrupted_;
        interrupted_ = false;
        run_until([this] { return !rx_.ack_in_flight() || link_lost_; }, 10000);
        interrupted_ = was_interrupted;
        if (link_lost_) return;
        if (rx_.last_in_order() > rx_.last_acked() || rx_.acks_sent() == 0)
            write_control_sync(jp::Command::Ack, rx_.last_in_order());
        write_control_sync(jp::Command::Stop, 0);
        close_data();
        bus::ScopedError err;
        sd_bus_call_method(bus_, bus::kBluez, device_path_.c_str(), kDeviceIface, "Disconnect",
                           err.get(), nullptr, "");
    }

    void close_data() {
        data_source_.reset();
        if (data_fd_ >= 0) close(data_fd_);
        data_fd_ = -1;
    }

    void print_summary() {
        out_.sync();
        if (trace_) std::fflush(trace_);
        const double secs =
            last_rx_ms_ > first_rx_ms_ ? static_cast<double>(last_rx_ms_ - first_rx_ms_) / 1000.0 : 0;
        const double secs_from_start =
            last_rx_ms_ > start_ms_ ? static_cast<double>(last_rx_ms_ - start_ms_) / 1000.0 : 0;
        const double bytes = static_cast<double>(session_records_) * jp::kRecordSize;

        std::printf("RESULT records=%llu bytes=%.0f first_seq=%u last_seq=%u mtu=%u "
                    "seconds=%.3f seconds_from_start=%.3f kB_s=%.2f records_s=%.1f "
                    "packets=%llu duplicates=%llu discarded=%llu gaps=%llu restarts=%llu "
                    "bad_crc=%llu acks=%llu ack_errors=%llu\n",
                    static_cast<unsigned long long>(session_records_), bytes, start_seq_,
                    rx_.last_in_order(), mtu_, secs, secs_from_start,
                    secs > 0 ? bytes / 1000.0 / secs : 0,
                    secs > 0 ? static_cast<double>(session_records_) / secs : 0,
                    static_cast<unsigned long long>(packets_),
                    static_cast<unsigned long long>(rx_.duplicates()),
                    static_cast<unsigned long long>(rx_.discarded()),
                    static_cast<unsigned long long>(rx_.gaps()),
                    static_cast<unsigned long long>(rx_.restarts()),
                    static_cast<unsigned long long>(rx_.bad_crc()),
                    static_cast<unsigned long long>(rx_.acks_sent()),
                    static_cast<unsigned long long>(ack_errors_));
        uint64_t outage_total = 0, outage_max = 0;
        for (uint64_t o : outages_ms_) {
            outage_total += o;
            outage_max = std::max(outage_max, o);
        }
        std::printf("SESSIONS sessions=%llu reconnect_attempts=%llu outages=%zu "
                    "outage_total_s=%.1f outage_max_s=%.1f complete=%s\n",
                    static_cast<unsigned long long>(sessions_),
                    static_cast<unsigned long long>(reconnects_), outages_ms_.size(),
                    static_cast<double>(outage_total) / 1000.0,
                    static_cast<double>(outage_max) / 1000.0,
                    target_ ? (rx_.last_in_order() >= target_ ? "yes" : "no") : "n/a");
        std::printf("HEARTBEAT status_notifications=%llu max_status_gap_ms=%llu live_records=%llu "
                    "live_ids=%zu events=%llu anchors_sent=%zu anchors_received=%llu "
                    "anchors_matched=%llu malformed=%llu bad_status=%llu bad_live=%llu "
                    "state_changes=%llu final_state=\"%s\"\n",
                    static_cast<unsigned long long>(status_notifications_),
                    static_cast<unsigned long long>(max_status_gap_ms_),
                    static_cast<unsigned long long>(live_records_), monitor_.live_ids().size(),
                    static_cast<unsigned long long>(events_), anchors_sent_.size(),
                    static_cast<unsigned long long>(anchors_received_),
                    static_cast<unsigned long long>(anchors_matched_),
                    static_cast<unsigned long long>(malformed_),
                    static_cast<unsigned long long>(bad_status_),
                    static_cast<unsigned long long>(bad_live_),
                    static_cast<unsigned long long>(state_changes_), jp::state_name(state_));
        print_latency();
        std::fflush(stdout);
    }

    // Delivery latency = receive wall-clock time on this host minus the record
    // timestamp (peripheral clock); meaningful for live streaming (T1) with
    // both clocks synchronised. Slope of a least-squares fit over the run
    // shows whether a queue builds up.
    void print_latency() {
        const size_t n = lat_ms_.size();
        if (n < 2) return;
        double st = 0, sl = 0, stt = 0, stl = 0;
        for (size_t i = 0; i < n; ++i) {
            st += lat_t_[i];
            sl += lat_ms_[i];
            stt += double(lat_t_[i]) * lat_t_[i];
            stl += double(lat_t_[i]) * lat_ms_[i];
        }
        const double denom = double(n) * stt - st * st;
        const double slope_ms_per_s = denom != 0 ? (double(n) * stl - st * sl) / denom : 0;

        const double median = percentile(lat_ms_, 0.5);
        if (median > 60000) {
            std::printf("LATENCY skipped: records are historic (median age %.0f s), not live\n",
                        median / 1000.0);
            return;
        }
        const float t_end = lat_t_.back();
        std::vector<float> first_min, last_min;
        for (size_t i = 0; i < n; ++i) {
            if (lat_t_[i] <= lat_t_.front() + 60.0f) first_min.push_back(lat_ms_[i]);
            if (lat_t_[i] >= t_end - 60.0f) last_min.push_back(lat_ms_[i]);
        }
        std::printf("LATENCY samples=%zu median_ms=%.1f p99_ms=%.1f max_ms=%.1f "
                    "slope_us_per_s=%.1f p99_first_min_ms=%.1f p99_last_min_ms=%.1f\n",
                    n, median, percentile(lat_ms_, 0.99),
                    *std::max_element(lat_ms_.begin(), lat_ms_.end()), slope_ms_per_s * 1000.0,
                    percentile(first_min, 0.99), percentile(last_min, 0.99));
    }

    sd_event* event_;
    sd_bus* bus_;
    Options opt_;
    std::string adapter_path_;
    jp::Journal& out_;
    jp::Receiver rx_;

    std::string device_path_, data_path_, control_path_, status_path_, live_path_;
    bus::SlotPtr status_match_, live_match_;
    jp::HeartbeatMonitor monitor_;
    jp::LinkState state_ = jp::LinkState::Waiting;
    bool state_known_ = false;
    uint64_t state_changes_ = 0;
    uint64_t last_status_ms_ = 0, max_status_gap_ms_ = 0, status_notifications_ = 0;
    uint64_t live_records_ = 0, bad_status_ = 0, bad_live_ = 0;
    uint64_t events_ = 0, anchors_received_ = 0, anchors_matched_ = 0, malformed_ = 0;
    std::vector<uint64_t> anchors_sent_;
    std::string known_path_;  // peripheral found in an earlier session
    int data_fd_ = -1;
    uint16_t mtu_ = 0;
    bus::SourcePtr data_source_;
    bus::SourcePtr tick_;

    bool interrupted_ = false;
    bool done_ = false;
    bool link_lost_ = false;
    uint32_t target_ = 0;
    uint32_t start_seq_ = 0;

    std::string link_lost_reason_;
    uint64_t sessions_ = 0, reconnects_ = 0;
    uint64_t session_start_ms_ = 0, last_packet_ms_ = 0, outage_start_ms_ = 0;
    std::vector<uint64_t> outages_ms_;
    uint64_t start_ms_ = 0, first_rx_ms_ = 0, last_rx_ms_ = 0;
    uint64_t last_progress_ms_ = 0, progress_records_ = 0;
    uint64_t session_records_ = 0, packets_ = 0, ack_errors_ = 0;
    std::vector<jp::Record> accepted_buf_;
    std::vector<float> lat_t_, lat_ms_;
    FILE* trace_ = nullptr;
};

Client* g_client = nullptr;

int on_signal(sd_event_source*, const signalfd_siginfo*, void*) {
    if (g_client) g_client->interrupt();
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    if (!parse_args(argc, argv, opt)) return 2;

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    sigprocmask(SIG_BLOCK, &mask, nullptr);

    try {
        sd_event* raw_event = nullptr;
        bus::check(sd_event_default(&raw_event), "sd_event_default");
        bus::EventPtr event(raw_event);
        bus::check(sd_event_add_signal(event.get(), nullptr, SIGINT, on_signal, nullptr), "SIGINT");
        bus::check(sd_event_add_signal(event.get(), nullptr, SIGTERM, on_signal, nullptr), "SIGTERM");

        sd_bus* raw_bus = nullptr;
        bus::check(sd_bus_open_system(&raw_bus), "connect to system bus");
        bus::BusPtr system_bus(raw_bus);
        bus::check(sd_bus_attach_event(system_bus.get(), event.get(), SD_EVENT_PRIORITY_NORMAL),
                   "attach bus to event loop");

        jp::Journal out(opt.out);
        if (out.truncated_bytes())
            logf("output %s: cut %llu damaged bytes (%s)", opt.out.c_str(),
                 static_cast<unsigned long long>(out.truncated_bytes()),
                 out.recovery().stop_reason.c_str());
        logf("output %s holds %u records; resuming from %u", opt.out.c_str(), out.last_seq(),
             out.last_seq() + 1);

        Client client(event.get(), system_bus.get(), opt, out);
        g_client = &client;
        const int rc = client.run();
        g_client = nullptr;
        return rc;
    } catch (const std::exception& e) {
        logf("fatal: %s", e.what());
        return 1;
    }
}
