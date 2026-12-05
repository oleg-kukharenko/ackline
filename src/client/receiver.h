// SPDX-License-Identifier: Apache-2.0
// Client-side stream logic, independent of D-Bus so it can be unit-tested:
// in-order acceptance with CRC check, duplicate and gap detection, and the
// ACK policy (every N records or every T ms, whichever comes first, at most
// one ACK in flight).
#pragma once

#include "journal_proto.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace jp {

struct AckPolicy {
    uint32_t every_records = 128;  // N; must not exceed W/2 (enforced by the caller)
    uint32_t interval_ms = 200;    // T
};

class Receiver {
public:
    explicit Receiver(uint32_t next_expected, AckPolicy policy = {})
        : next_(next_expected), last_acked_(next_expected - 1), policy_(policy) {}

    struct PacketResult {
        uint32_t accepted = 0;
        uint32_t duplicates = 0;    // seq < expected (already held)
        uint32_t discarded = 0;     // ahead of expected while a restart is pending
        bool need_restart = false;  // caller must send START next_expected()
    };

    // Feeds one notification payload. Accepted records are appended to `out`.
    PacketResult on_packet(const uint8_t* data, size_t len, std::vector<Record>& out);

    uint32_t next_expected() const { return next_; }
    uint32_t last_in_order() const { return next_ - 1; }

    // A restart (START next_expected) has been sent; records ahead of the
    // expected one are stale in-flight data until the expected one arrives.
    void restart_sent(uint64_t now_ms) {
        restart_pending_ = true;
        restart_sent_ms_ = now_ms;
        ++restarts_;
    }
    bool restart_pending() const { return restart_pending_; }
    // True if a pending restart got no answer for `timeout_ms` (resend it).
    bool restart_overdue(uint64_t now_ms, uint64_t timeout_ms) const {
        return restart_pending_ && now_ms - restart_sent_ms_ >= timeout_ms;
    }

    void set_policy(AckPolicy p) { policy_ = p; }
    const AckPolicy& policy() const { return policy_; }
    bool ack_due(uint64_t now_ms) const;
    void ack_sent(uint64_t now_ms) {
        ack_in_flight_ = true;
        last_acked_ = last_in_order();
        last_ack_ms_ = now_ms;
        ++acks_sent_;
    }
    void ack_done() { ack_in_flight_ = false; }
    bool ack_in_flight() const { return ack_in_flight_; }
    void reset_ack_clock(uint64_t now_ms) { last_ack_ms_ = now_ms; }

    // A new connection: START next_expected() acknowledges everything before
    // it, and nothing from the previous link is still in flight.
    void new_session(uint64_t now_ms) {
        ack_in_flight_ = false;
        restart_pending_ = false;
        last_acked_ = next_ - 1;
        last_ack_ms_ = now_ms;
    }
    uint32_t last_acked() const { return last_acked_; }

    // Totals since construction.
    uint64_t accepted() const { return accepted_; }
    uint64_t duplicates() const { return duplicates_; }
    uint64_t discarded() const { return discarded_; }
    uint64_t gaps() const { return gaps_; }
    uint64_t bad_crc() const { return bad_crc_; }
    uint64_t bad_length() const { return bad_length_; }
    uint64_t restarts() const { return restarts_; }
    uint64_t acks_sent() const { return acks_sent_; }

private:
    uint32_t next_;
    uint32_t last_acked_;
    AckPolicy policy_;
    bool ack_in_flight_ = false;
    uint64_t last_ack_ms_ = 0;
    bool restart_pending_ = false;
    uint64_t restart_sent_ms_ = 0;

    uint64_t accepted_ = 0;
    uint64_t duplicates_ = 0;
    uint64_t discarded_ = 0;
    uint64_t gaps_ = 0;
    uint64_t bad_crc_ = 0;
    uint64_t bad_length_ = 0;
    uint64_t restarts_ = 0;
    uint64_t acks_sent_ = 0;
};

}  // namespace jp
