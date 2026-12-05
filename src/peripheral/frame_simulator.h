// SPDX-License-Identifier: Apache-2.0
// Produces plausible-looking J1939 frames for the journal. Only the record
// layout matters for the prototype; payloads follow the SAE J1939-71 scaling
// of a few common PGNs so that a dump is readable, nothing more.
//
// Bus scenarios for the heartbeat tests (docs/protocol.md), driven
// by the peripheral's control FIFO:
//   engine off [DELAY_MS]  speed falls to 0 over 1 s, frames go on for
//                          DELAY_MS more (-1: forever, ignition on), then stop
//   engine on              frames resume, speed rises over 1 s
//   bus cut / restore      all frames stop at once / resume
//   drop / undrop ID       one identifier stops / resumes
#pragma once

#include "journal_proto.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <set>

namespace jp {

inline constexpr uint32_t kPgnEec1 = 61444;

class FrameSimulator {
public:
    static constexpr uint64_t kRampMs = 1000;

    // seq is assigned by the journal on append. Returns nothing when the
    // frame due now is not on the bus (engine off and silent, bus cut, or
    // its identifier dropped); the caller still counts it as generated, so
    // the cadence of the other frames does not change.
    std::optional<Record> next(uint64_t timestamp_ms) {
        const uint32_t slot = counter_++ % 5;
        if (!emitting(timestamp_ms)) return std::nullopt;
        const double t = static_cast<double>(timestamp_ms) / 1000.0;
        const double load = engine_factor(timestamp_ms);  // 0 = stopped, 1 = running
        Record r;
        r.timestamp_ms = timestamp_ms;
        r.dlc = 8;
        r.data.fill(0xFF);  // J1939: "not available"
        // Priorities and source addresses as on a typical truck: engine #1
        // (0x00), transmission (0x03), instrument cluster (0x17); the
        // non-zero ones exercise the source-address bits of the id field.
        switch (slot) {
            case 0: {  // EEC1, engine speed 0.125 rpm/bit in bytes 4-5
                r.id = j1939_id(3, kPgnEec1, 0x00);
                const auto rpm = static_cast<uint16_t>(
                    std::lround((1400.0 + 600.0 * std::sin(t / 7.0)) * 8.0 * load));
                r.data[3] = static_cast<uint8_t>(rpm);
                r.data[4] = static_cast<uint8_t>(rpm >> 8);
                break;
            }
            case 1: {  // CCVS, wheel-based speed 1/256 km/h per bit in bytes 2-3
                r.id = j1939_id(6, 65265, 0x17);
                const auto speed =
                    static_cast<uint16_t>((60.0 + 30.0 * std::sin(t / 23.0)) * 256.0 * load);
                r.data[1] = static_cast<uint8_t>(speed);
                r.data[2] = static_cast<uint8_t>(speed >> 8);
                break;
            }
            case 2: {  // ET1, coolant temperature 1 degC/bit, offset -40, byte 1
                r.id = j1939_id(6, 65262, 0x00);
                r.data[0] = static_cast<uint8_t>(40 + 88 + static_cast<int>(3.0 * std::sin(t / 60.0)));
                break;
            }
            case 3: {  // LFE, fuel rate 0.05 L/h per bit in bytes 1-2
                r.id = j1939_id(6, 65266, 0x00);
                const auto rate = static_cast<uint16_t>((18.0 + 8.0 * std::sin(t / 11.0)) * 20.0 * load);
                r.data[0] = static_cast<uint8_t>(rate);
                r.data[1] = static_cast<uint8_t>(rate >> 8);
                break;
            }
            default: {  // EEC2, accelerator pedal position 0.4 %/bit, byte 2
                r.id = j1939_id(3, 61443, 0x03);
                r.data[1] = static_cast<uint8_t>((40.0 + 30.0 * std::sin(t / 5.0)) / 0.4 * load);
                break;
            }
        }
        if (dropped_.count(r.id)) return std::nullopt;
        return r;
    }

    // --- scenario control (now_ms: the clock passed to next()) --------------

    void engine_off(int64_t delay_ms, uint64_t now_ms) {
        if (engine_ == Engine::Running) {
            // Start the ramp from the current speed if it was still rising.
            const double f = engine_factor(now_ms);
            change_ms_ = now_ms - static_cast<uint64_t>((1.0 - f) * kRampMs);
        }
        engine_ = Engine::Off;
        silence_delay_ms_ = delay_ms;
    }

    void engine_on(uint64_t now_ms) {
        if (engine_ == Engine::Running) return;
        const double f = engine_factor(now_ms);
        engine_ = Engine::Running;
        change_ms_ = now_ms - static_cast<uint64_t>(f * kRampMs);
    }

    void bus_cut() { cut_ = true; }
    void bus_restore() { cut_ = false; }
    bool drop(uint32_t id) { return dropped_.insert(id).second; }
    bool undrop(uint32_t id) { return dropped_.erase(id) > 0; }

    bool emitting(uint64_t now_ms) const {
        if (cut_) return false;
        if (engine_ == Engine::Running || silence_delay_ms_ < 0) return true;
        return now_ms < change_ms_ + kRampMs + static_cast<uint64_t>(silence_delay_ms_);
    }

    bool engine_running() const { return engine_ == Engine::Running; }
    bool cut() const { return cut_; }

private:
    enum class Engine { Running, Off };

    // 1 while running (rising from a small value over kRampMs after engine
    // on), falling to exactly 0 over kRampMs after engine off.
    double engine_factor(uint64_t now_ms) const {
        const double x =
            now_ms <= change_ms_ ? 0.0 : static_cast<double>(now_ms - change_ms_) / kRampMs;
        if (engine_ == Engine::Running)
            return change_ms_ == 0 ? 1.0 : std::clamp(x, 0.05, 1.0);
        return std::clamp(1.0 - x, 0.0, 1.0);
    }

    uint32_t counter_ = 0;
    Engine engine_ = Engine::Running;
    uint64_t change_ms_ = 0;  // 0: running since start-up
    int64_t silence_delay_ms_ = 3000;
    bool cut_ = false;
    std::set<uint32_t> dropped_;
};

}  // namespace jp
