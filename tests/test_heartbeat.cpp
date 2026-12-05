// SPDX-License-Identifier: Apache-2.0
// Unit tests for the client-side state rules (docs/protocol.md),
// driven by synthetic notification times: one scenario per H test.
#include "heartbeat.h"

#include <cstdio>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

using jp::LinkState;

constexpr uint32_t kEec1 = 0x0CF00400;
constexpr uint32_t kCcvs = 0x18FEF117;

jp::Status status(uint32_t age_ms, jp::EngineState es) {
    jp::Status st;
    st.frame_age_ms = age_ms;
    st.bus_state = age_ms == jp::kNoFrameAge ? jp::BusState::NoData : jp::BusState::Active;
    st.engine_state = es;
    return st;
}

jp::Record live(uint32_t id) {
    jp::Record r;
    r.id = id;
    return r;
}

// Heartbeat every 500 ms with a growing frame age once frames stop at
// `stop_ms` (0: never); live values every second for `ids` until stop_ms.
void feed(jp::HeartbeatMonitor& m, uint64_t from, uint64_t to, uint64_t stop_ms,
          jp::EngineState es) {
    for (uint64_t t = from; t <= to; t += 100) {
        if (t % 500 == 0) {
            const uint32_t age = stop_ms && t >= stop_ms ? static_cast<uint32_t>(t - stop_ms) : 20;
            m.on_status(status(age, es), t);
        }
        if (t % 1000 == 0 && !(stop_ms && t >= stop_ms)) {
            m.on_live(live(kEec1), t);
            m.on_live(live(kCcvs), t);
        }
    }
}

void test_fresh_and_learning() {
    jp::HeartbeatMonitor m;
    m.start_session(0);
    CHECK(m.evaluate(0) == LinkState::Waiting);
    feed(m, 0, 10000, 0, jp::EngineState::Running);
    CHECK(m.evaluate(10000) == LinkState::Fresh);
    CHECK(m.live_ids().size() == 2);
}

void test_h1_engine_off_then_bus_silent() {
    jp::HeartbeatMonitor m;
    m.start_session(0);
    feed(m, 0, 10000, 0, jp::EngineState::Running);
    // Speed reaches 0 at 10.5 s; frames continue 3 s more, then stop at 13.5 s.
    feed(m, 10100, 13500, 0, jp::EngineState::Stopped);
    CHECK(m.evaluate(13500) == LinkState::EngineOffBusActive);
    feed(m, 13600, 16900, 13500, jp::EngineState::Stopped);
    // Never "bus not visible": the engine was stopped first.
    CHECK(m.evaluate(16900) == LinkState::EngineOffBusActive);  // age 3.4 s < T
    feed(m, 17000, 17100, 13500, jp::EngineState::Stopped);
    CHECK(m.evaluate(17100) == LinkState::EngineOffBusSilent);
    feed(m, 17200, 30000, 13500, jp::EngineState::Stopped);
    CHECK(m.evaluate(30000) == LinkState::EngineOffBusSilent);
    CHECK(m.detail(30000) == "last frame 16.5 s ago");
}

void test_h1b_bus_cut() {
    jp::HeartbeatMonitor m;
    m.start_session(0);
    feed(m, 0, 10000, 0, jp::EngineState::Running);
    feed(m, 10100, 13400, 10000, jp::EngineState::Running);
    // Age is extrapolated between heartbeats (Status at 13.0 s said 3000).
    CHECK(m.evaluate(13400) == LinkState::Fresh);
    CHECK(m.evaluate(13499) == LinkState::Fresh);
    CHECK(m.evaluate(13500) == LinkState::BusNotVisible);  // before the 13.5 s Status
    feed(m, 13500, 20000, 10000, jp::EngineState::Running);
    CHECK(m.evaluate(20000) == LinkState::BusNotVisible);
}

void test_h1b_extrapolation_between_heartbeats() {
    jp::HeartbeatMonitor m;
    m.start_session(0);
    m.on_status(status(3000, jp::EngineState::Running), 1000);
    CHECK(m.evaluate(1400) == LinkState::SignalMissing || m.evaluate(1400) == LinkState::Fresh);
    m.on_live(live(kEec1), 1400);  // keep the link alive without a new Status
    CHECK(m.evaluate(1500) == LinkState::BusNotVisible);  // 3000 + 500
}

void test_h2_resume() {
    jp::HeartbeatMonitor m;
    m.start_session(0);
    feed(m, 0, 10000, 0, jp::EngineState::Running);
    feed(m, 10100, 20000, 10000, jp::EngineState::Running);
    CHECK(m.evaluate(20000) == LinkState::BusNotVisible);
    feed(m, 20100, 22000, 0, jp::EngineState::Running);
    CHECK(m.evaluate(22000) == LinkState::Fresh);
}

void test_h3_link_lost_and_reconnect() {
    jp::HeartbeatMonitor m;
    m.start_session(0);
    feed(m, 0, 10000, 0, jp::EngineState::Running);
    CHECK(m.evaluate(12000) != LinkState::LinkLost);
    CHECK(m.evaluate(12001) == LinkState::LinkLost);  // display after 2 s
    CHECK(!m.reconnect_due(15999));
    CHECK(m.reconnect_due(16000));                    // action after 6 s
    // A late notification within the grace period brings the state back.
    m.on_status(status(20, jp::EngineState::Running), 13000);
    CHECK(m.evaluate(13000) != LinkState::LinkLost);
    m.on_disconnect();
    CHECK(m.evaluate(13000) == LinkState::LinkLost);
    CHECK(m.detail(13000) == "disconnected");
}

void test_h4_data_keeps_link_alive() {
    // During a drain Status may be delayed in bluetoothd's queue; journal
    // notifications alone keep the link "alive".
    jp::HeartbeatMonitor m;
    m.start_session(0);
    m.on_status(status(20, jp::EngineState::Running), 0);
    for (uint64_t t = 0; t <= 10000; t += 50) m.on_journal_data(t);
    CHECK(m.evaluate(10000) != LinkState::LinkLost);
    CHECK(!m.reconnect_due(10000));
}

void test_h9_one_signal_missing() {
    jp::HeartbeatMonitor m;
    m.start_session(0);
    feed(m, 0, 10000, 0, jp::EngineState::Running);
    auto run = [&](uint64_t from, uint64_t to) {
        for (uint64_t t = from; t <= to; t += 100) {
            if (t % 500 == 0) m.on_status(status(20, jp::EngineState::Running), t);
            if (t % 1000 == 0) m.on_live(live(kEec1), t);  // CCVS dropped after 10 s
        }
    };
    run(10100, 13400);
    CHECK(m.evaluate(13400) == LinkState::Fresh);
    run(13500, 13500);
    CHECK(m.evaluate(13500) == LinkState::SignalMissing);
    run(13600, 20000);
    CHECK(m.detail(20000) == "no 18FEF117");
}

void test_engine_unknown_is_not_fresh() {
    jp::HeartbeatMonitor m;
    m.start_session(0);
    feed(m, 0, 5000, 0, jp::EngineState::Unknown);
    CHECK(m.evaluate(5000) == LinkState::SignalMissing);
    CHECK(m.detail(5000) == "engine state unknown");
}

void test_no_frames_since_start() {
    jp::HeartbeatMonitor m;
    m.start_session(0);
    m.on_status(status(jp::kNoFrameAge, jp::EngineState::Unknown), 500);
    CHECK(m.evaluate(500) == LinkState::BusNotVisible);
    CHECK(m.detail(500) == "no frame since the peripheral started");
}

void test_fixed_ids_and_reconnect_grace() {
    jp::HeartbeatMonitor m({}, {kEec1, kCcvs});
    m.start_session(0);
    m.on_status(status(20, jp::EngineState::Running), 0);
    m.on_live(live(kEec1), 0);
    CHECK(m.evaluate(3600) == LinkState::LinkLost);  // nothing for 3.6 s
    m.start_session(50000);                           // reconnected
    m.on_status(status(20, jp::EngineState::Running), 50000);
    CHECK(m.evaluate(50000) == LinkState::Fresh);     // live ages restart
    CHECK(m.live_ids().size() == 2);
}

void test_relearn_after_peripheral_restart() {
    // Session 1 learns EEC1, CCVS and a one-off answer (engine hours) that
    // never comes again, so the state ends as "signal missing".
    constexpr uint32_t kHours = 0x18FEE500;
    jp::HeartbeatMonitor m;
    auto st = [](uint32_t up) {
        jp::Status s = status(20, jp::EngineState::Running);
        s.uptime_s = up;
        return s;
    };
    m.start_session(0);
    m.on_status(st(100), 0);
    m.on_live(live(kEec1), 0);
    m.on_live(live(kHours), 500);
    m.on_live(live(kCcvs), 1000);
    for (uint64_t t = 1500; t <= 10000; t += 500) {
        m.on_status(st(100 + static_cast<uint32_t>(t / 1000)), t);
        if (t % 1000 == 0) { m.on_live(live(kEec1), t); m.on_live(live(kCcvs), t); }
    }
    CHECK(m.live_ids().size() == 3);
    CHECK(m.evaluate(10000) == LinkState::SignalMissing);
    // Reconnect to the same process (uptime goes on): the list is kept and
    // the missing signal is still reported.
    m.on_disconnect();
    m.start_session(20000);
    for (uint64_t t = 20000; t <= 26000; t += 500) {
        m.on_status(st(120 + static_cast<uint32_t>((t - 20000) / 1000)), t);
        if (t % 1000 == 0) { m.on_live(live(kEec1), t); m.on_live(live(kCcvs), t); }
    }
    CHECK(m.live_ids().size() == 3);
    CHECK(m.evaluate(26000) == LinkState::SignalMissing);
    // The peripheral restarted (uptime back to 2 s): the list is learned again.
    m.on_disconnect();
    m.start_session(40000);
    for (uint64_t t = 40000; t <= 46000; t += 500) {
        m.on_status(st(2 + static_cast<uint32_t>((t - 40000) / 1000)), t);
        if (t % 1000 == 0) { m.on_live(live(kEec1), t); m.on_live(live(kCcvs), t); }
    }
    CHECK(m.live_ids().size() == 2);
    CHECK(m.evaluate(46000) == LinkState::Fresh);
}

}  // namespace

int main() {
    test_fresh_and_learning();
    test_h1_engine_off_then_bus_silent();
    test_h1b_bus_cut();
    test_h1b_extrapolation_between_heartbeats();
    test_h2_resume();
    test_h3_link_lost_and_reconnect();
    test_h4_data_keeps_link_alive();
    test_h9_one_signal_missing();
    test_engine_unknown_is_not_fresh();
    test_no_frames_since_start();
    test_fixed_ids_and_reconnect_grace();
    test_relearn_after_peripheral_restart();
    if (g_failures) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("test_heartbeat: all checks passed\n");
    return 0;
}
