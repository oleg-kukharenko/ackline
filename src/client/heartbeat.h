// SPDX-License-Identifier: Apache-2.0
// What the client tells its user about the vehicle side (docs/protocol.md,
// section 9): fresh data, a missing signal, engine off, bus not visible, or
// link lost. Pure logic over notification arrival times and Status contents,
// so it can be unit-tested without Bluetooth; the phone app implements the
// same rules in Dart.
#pragma once

#include "journal_proto.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace jp {

enum class LinkState {
    Waiting,             // subscribed, no Status yet
    Fresh,               // engine running, frames and every live value younger than T
    SignalMissing,       // bus active, but a live value is older than T (or engine unknown)
    EngineOffBusActive,  // engine stopped, bus still active: observed now
    EngineOffBusSilent,  // engine stopped, bus silent since: last known, not observed
    BusNotVisible,       // no frame for T or longer and the engine was not stopped
    LinkLost,            // no notification of any kind for link_lost_ms, or disconnected
};

const char* state_name(LinkState s);

struct HeartbeatConfig {
    uint32_t link_lost_ms = 2000;  // show "link lost"
    uint32_t reconnect_ms = 6000;  // drop the link and reconnect
    uint32_t freshness_ms = 3500;  // T = 5000 ms requirement - 1500 ms queue margin
    uint32_t learn_ms = 3000;      // live identifiers are collected this long
};

class HeartbeatMonitor {
public:
    // live_ids empty: learn them from Live Data during the first learn_ms
    // after the first subscription.
    explicit HeartbeatMonitor(HeartbeatConfig cfg = {}, std::vector<uint32_t> live_ids = {});

    // A new session has subscribed (or re-subscribed) at `now`.
    void start_session(uint64_t now_ms);
    void on_status(const Status& st, uint64_t now_ms);
    void on_live(const Record& rec, uint64_t now_ms);
    void on_journal_data(uint64_t now_ms);
    void on_disconnect();

    LinkState evaluate(uint64_t now_ms) const;
    // Human-readable reason for the state, e.g. "no 18FEF117 for 3.6 s".
    std::string detail(uint64_t now_ms) const;
    bool reconnect_due(uint64_t now_ms) const;

    // frame_age_ms from the last Status plus the time since it arrived;
    // nullopt if no Status yet or no frame since the peripheral started.
    std::optional<uint64_t> frame_age(uint64_t now_ms) const;
    uint64_t silence_ms(uint64_t now_ms) const { return now_ms - last_notification_ms_; }
    const std::vector<uint32_t>& live_ids() const { return ids_; }

private:
    struct Live {
        uint32_t id;
        uint64_t last_ms;
    };
    std::vector<uint32_t> missing(uint64_t now_ms) const;

    HeartbeatConfig cfg_;
    bool fixed_ids_;
    std::vector<uint32_t> ids_;
    std::vector<Live> live_;
    uint64_t learn_until_ms_ = 0;
    bool learning_started_ = false;
    bool have_uptime_ = false;   // peripheral uptime from the last Status, across sessions
    uint32_t last_uptime_ = 0;
    bool connected_ = false;
    uint64_t last_notification_ms_ = 0;
    std::optional<Status> status_;
    uint64_t status_ms_ = 0;
};

}  // namespace jp
