// SPDX-License-Identifier: Apache-2.0
// Unit tests for the client-side Receiver (ordering, duplicates, gaps, ACK policy).
#include "receiver.h"

#include <cstdio>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                                 \
        }                                                                                 \
    } while (0)

std::vector<uint8_t> packet(uint32_t first, uint32_t count) {
    std::vector<uint8_t> p;
    for (uint32_t s = first; s < first + count; ++s) {
        jp::Record r;
        r.seq = s;
        const auto b = jp::encode_record(r);
        p.insert(p.end(), b.begin(), b.end());
    }
    return p;
}

void test_in_order() {
    jp::Receiver rx(1);
    std::vector<jp::Record> out;
    auto p = packet(1, 21);
    auto r = rx.on_packet(p.data(), p.size(), out);
    CHECK(r.accepted == 21 && !r.need_restart);
    p = packet(22, 21);
    rx.on_packet(p.data(), p.size(), out);
    CHECK(rx.next_expected() == 43);
    CHECK(out.size() == 42 && out.front().seq == 1 && out.back().seq == 42);
}

void test_duplicates_after_resume() {
    jp::Receiver rx(1);
    std::vector<jp::Record> out;
    auto p = packet(1, 10);
    rx.on_packet(p.data(), p.size(), out);
    p = packet(6, 10);  // 6..10 already held, 11..15 new
    auto r = rx.on_packet(p.data(), p.size(), out);
    CHECK(r.duplicates == 5 && r.accepted == 5);
    CHECK(rx.next_expected() == 16 && rx.duplicates() == 5);
}

void test_gap_and_restart() {
    jp::Receiver rx(1);
    std::vector<jp::Record> out;
    auto p = packet(1, 10);
    rx.on_packet(p.data(), p.size(), out);
    p = packet(15, 5);  // 11..14 lost
    auto r = rx.on_packet(p.data(), p.size(), out);
    CHECK(r.need_restart && r.accepted == 0 && r.discarded == 5);
    CHECK(rx.gaps() == 1 && rx.next_expected() == 11);

    rx.restart_sent(1000);
    p = packet(20, 5);  // stale in-flight data, silently discarded
    r = rx.on_packet(p.data(), p.size(), out);
    CHECK(!r.need_restart && r.discarded == 5 && rx.gaps() == 1);
    CHECK(rx.restart_overdue(3000, 2000) && !rx.restart_overdue(2999, 2000));

    p = packet(11, 10);  // restart answered
    r = rx.on_packet(p.data(), p.size(), out);
    CHECK(r.accepted == 10 && !rx.restart_pending() && rx.next_expected() == 21);
}

void test_bad_crc_and_length() {
    jp::Receiver rx(1);
    std::vector<jp::Record> out;
    auto p = packet(1, 3);
    p[24 + 5] ^= 0xFF;  // corrupt record 2
    auto r = rx.on_packet(p.data(), p.size(), out);
    CHECK(r.accepted == 1 && r.need_restart && rx.bad_crc() == 1 && rx.next_expected() == 2);

    jp::Receiver rx2(1);
    p = packet(1, 2);
    r = rx2.on_packet(p.data(), p.size() - 1, out);
    CHECK(r.need_restart && rx2.bad_length() == 1 && rx2.next_expected() == 1);
}

void test_ack_policy() {
    jp::Receiver rx(1, {128, 200});
    std::vector<jp::Record> out;
    rx.reset_ack_clock(0);
    CHECK(!rx.ack_due(10000));  // nothing to acknowledge

    auto p = packet(1, 100);
    rx.on_packet(p.data(), p.size(), out);
    CHECK(!rx.ack_due(100));  // 100 < N and 100 ms < T
    CHECK(rx.ack_due(200));   // T elapsed

    p = packet(101, 28);  // 128 unacked
    rx.on_packet(p.data(), p.size(), out);
    CHECK(rx.ack_due(150));
    rx.ack_sent(150);
    CHECK(rx.last_acked() == 128);

    p = packet(129, 200);
    rx.on_packet(p.data(), p.size(), out);
    CHECK(!rx.ack_due(1000));  // previous ACK still in flight
    rx.ack_done();
    CHECK(rx.ack_due(160));
}

}  // namespace

int main() {
    test_in_order();
    test_duplicates_after_resume();
    test_gap_and_restart();
    test_bad_crc_and_length();
    test_ack_policy();
    if (g_failures) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::puts("all receiver tests passed");
    return 0;
}
