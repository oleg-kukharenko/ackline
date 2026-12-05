// SPDX-License-Identifier: Apache-2.0
// Unit tests for journal_proto. Reference vectors are written out byte by byte
// (computed by an independent implementation), never produced by encode_*(),
// so a shared bug in the format code cannot hide on both sides of the link.
#include "journal_proto.h"

#include <cstdio>
#include <cstring>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

// docs/protocol.md. Bytes assembled from the field tables and the
// CRC computed by a separate Python implementation.

// Frame, DLC 8: seq=1, ts=1763700000123, id=0x0CF00401 (prio 3, EEC1 PGN 0xF004,
// source 0x01), data=01..08. Timestamp field 0x819AA4B6457B (DLC 8 in bits 47-44).
const uint8_t kFrame8[jp::kRecordSize] = {
    0x01, 0x00, 0x00, 0x00, 0x7B, 0x45, 0xB6, 0xA4, 0x9A, 0x81, 0x01, 0x04,
    0xF0, 0x0C, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x18, 0xFD};

// Frame, DLC 3: Request (PGN 59904) from 0xF9 to 0x00 for VIN (PGN 65260):
// seq=2, ts=1763700000250, id=0x18EA00F9, data=EC FE 00 then 0xFF padding.
const uint8_t kRequest3[jp::kRecordSize] = {
    0x02, 0x00, 0x00, 0x00, 0xFA, 0x45, 0xB6, 0xA4, 0x9A, 0x31, 0xF9, 0x00,
    0xEA, 0x18, 0xEC, 0xFE, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xC8, 0xB0};

// Event "process start": seq=3, ts=1763700001000, id=0x20000001 (type 1, code 1),
// data: counter 7, rest 0.
const uint8_t kEventStart[jp::kRecordSize] = {
    0x03, 0x00, 0x00, 0x00, 0xE8, 0x48, 0xB6, 0xA4, 0x9A, 0x01, 0x01, 0x00,
    0x00, 0x20, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x4A, 0x9B};

// Time anchor: seq=4, ts=1763700002000, id=0x40000000 (type 2),
// data: client time 1763700001999 (6 bytes), 2 bytes reserved.
const uint8_t kAnchor[jp::kRecordSize] = {
    0x04, 0x00, 0x00, 0x00, 0xD0, 0x4C, 0xB6, 0xA4, 0x9A, 0x01, 0x00, 0x00,
    0x00, 0x40, 0xCF, 0x4C, 0xB6, 0xA4, 0x9A, 0x01, 0x00, 0x00, 0xD3, 0x12};

void test_crc() {
    const char* check = "123456789";
    CHECK(jp::crc16_ccitt_false(reinterpret_cast<const uint8_t*>(check), 9) == 0x29B1);
    CHECK(jp::crc16_ccitt_false(nullptr, 0) == 0xFFFF);
}

void check_vector(const jp::Record& r, const uint8_t* bytes) {
    CHECK(std::memcmp(jp::encode_record(r).data(), bytes, jp::kRecordSize) == 0);
    auto d = jp::decode_record(bytes);
    CHECK(d.has_value());
    if (!d) return;
    CHECK(d->seq == r.seq);
    CHECK(d->timestamp_ms == r.timestamp_ms);
    CHECK(d->type == r.type);
    CHECK(d->id == r.id);
    CHECK(d->dlc == (r.type == jp::RecordType::Frame ? r.dlc : 0));
    CHECK(d->data == r.data);
    CHECK(jp::record_well_formed(*d));
}

void test_record_vectors() {
    jp::Record f8;
    f8.seq = 1;
    f8.timestamp_ms = 1763700000123ULL;
    f8.id = jp::j1939_id(3, 0xF004, 0x01);
    f8.dlc = 8;
    f8.data = {1, 2, 3, 4, 5, 6, 7, 8};
    CHECK(f8.id == 0x0CF00401);
    check_vector(f8, kFrame8);

    jp::Record rq;
    rq.seq = 2;
    rq.timestamp_ms = 1763700000250ULL;
    rq.id = jp::j1939_id(6, 59904, 0xF9);  // PDU1: destination 0x00 in the low PGN byte
    rq.dlc = 3;
    rq.data = {0xEC, 0xFE, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    CHECK(rq.id == 0x18EA00F9);
    check_vector(rq, kRequest3);

    jp::Record ev;
    ev.seq = 3;
    ev.timestamp_ms = 1763700001000ULL;
    ev.type = jp::RecordType::Event;
    ev.id = static_cast<uint32_t>(jp::EventCode::ProcessStart);
    ev.data = {7, 0, 0, 0, 0, 0, 0, 0};
    check_vector(ev, kEventStart);

    jp::Record an;
    an.seq = 4;
    an.timestamp_ms = 1763700002000ULL;
    an.type = jp::RecordType::TimeAnchor;
    an.data = {0xCF, 0x4C, 0xB6, 0xA4, 0x9A, 0x01, 0, 0};
    check_vector(an, kAnchor);
}

void test_j1939_fields() {
    CHECK(jp::j1939_pgn(0x0CF00401) == 0xF004);    // PDU2: PGN as is
    CHECK(jp::j1939_source(0x0CF00401) == 0x01);
    CHECK(jp::j1939_pgn(0x18EA00F9) == 0xEA00);    // PDU1: destination byte dropped
    CHECK(jp::j1939_pgn(0x18EA17F9) == 0xEA00);
    CHECK(jp::j1939_source(0x18EA00F9) == 0xF9);
}

void test_well_formed() {
    jp::Record r;
    r.dlc = 9;
    CHECK(!jp::record_well_formed(r));
    r.dlc = 0;
    CHECK(jp::record_well_formed(r));               // a frame may be empty
    r.type = jp::RecordType::Event;
    CHECK(jp::record_well_formed(r));
    auto bytes = jp::encode_record(r);
    bytes[13] = static_cast<uint8_t>(bytes[13] | 0x60);  // type 3 (reserved)
    const auto crc = jp::crc16_ccitt_false(bytes.data(), jp::kRecordCrcOffset);
    bytes[22] = static_cast<uint8_t>(crc);
    bytes[23] = static_cast<uint8_t>(crc >> 8);
    auto d = jp::decode_record(bytes.data());
    CHECK(d && !jp::record_well_formed(*d));
    // A non-frame never carries a DLC, even if the struct says so.
    jp::Record e;
    e.type = jp::RecordType::Event;
    e.dlc = 8;
    auto de = jp::decode_record(jp::encode_record(e).data());
    CHECK(de && de->dlc == 0);
}

void test_record_corruption() {
    for (const uint8_t* v : {kFrame8, kRequest3, kEventStart, kAnchor}) {
        for (size_t i = 0; i < jp::kRecordSize; ++i) {
            uint8_t bad[jp::kRecordSize];
            std::memcpy(bad, v, sizeof bad);
            bad[i] ^= 0x10;
            CHECK(!jp::decode_record(bad).has_value());
        }
    }
}

void test_timestamp_truncated_to_44_bits() {
    jp::Record r;
    r.timestamp_ms = 0xFFFF000000000001ULL;
    r.dlc = 5;
    auto d = jp::decode_record(jp::encode_record(r).data());
    CHECK(d && d->timestamp_ms == 1 && d->dlc == 5);
}

void test_records_per_notification() {
    CHECK(jp::records_per_notification(23) == 0);
    CHECK(jp::records_per_notification(26) == 0);
    CHECK(jp::records_per_notification(27) == 1);
    CHECK(jp::records_per_notification(185) == 7);
    CHECK(jp::records_per_notification(247) == 10);
    CHECK(jp::records_per_notification(517) == 21);
    CHECK(jp::kMinStreamingMtu == 34);  // a 31-byte Status notification must fit
}

void test_control() {
    const uint8_t start[] = {0x01, 0x10, 0x27, 0x00, 0x00};  // START 10000
    auto m = jp::parse_control(start, sizeof start);
    CHECK(m && m->cmd == jp::Command::Start && m->seq == 10000);

    const uint8_t ack[] = {0x02, 0x04, 0x03, 0x02, 0x01};
    m = jp::parse_control(ack, sizeof ack);
    CHECK(m && m->cmd == jp::Command::Ack && m->seq == 0x01020304);

    auto enc = jp::encode_control({jp::Command::Ack, 0x01020304});
    CHECK(std::memcmp(enc.data(), ack, sizeof ack) == 0);

    const uint8_t bad_op[] = {0x07, 0, 0, 0, 0};
    jp::ControlError err = jp::ControlError::None;
    CHECK(!jp::parse_control(bad_op, sizeof bad_op, &err));
    CHECK(err == jp::ControlError::UnknownOpcode);
    CHECK(!jp::parse_control(start, 4, &err));
    CHECK(err == jp::ControlError::WrongLength);
    CHECK(!jp::parse_control(start, 0));

    // TIME_ANCHOR 1763700001999 ms: 0x04 + 6 bytes little-endian.
    const uint8_t anchor[] = {0x04, 0xCF, 0x4C, 0xB6, 0xA4, 0x9A, 0x01};
    m = jp::parse_control(anchor, sizeof anchor);
    CHECK(m && m->cmd == jp::Command::TimeAnchor && m->time_ms == 1763700001999ULL);
    CHECK(std::memcmp(jp::encode_time_anchor(1763700001999ULL).data(), anchor, sizeof anchor) == 0);
    CHECK(!jp::parse_control(anchor, 5, &err) && err == jp::ControlError::WrongLength);
    const uint8_t start7[] = {0x01, 0x10, 0x27, 0x00, 0x00, 0x00, 0x00};
    CHECK(!jp::parse_control(start7, sizeof start7, &err) && err == jp::ControlError::WrongLength);
}

void test_status() {
    // first=1 last=100000 acked=4660 window=512 mtu=517 retx=7 flags=0x02
    // frame_age=1234 ms, bus active, engine stopped, uptime 3600 s
    const uint8_t ref[jp::kStatusSize] = {
        0x01, 0x00, 0x00, 0x00, 0xA0, 0x86, 0x01, 0x00, 0x34, 0x12, 0x00,
        0x00, 0x00, 0x02, 0x05, 0x02, 0x07, 0x00, 0x00, 0x00, 0x02,
        0xD2, 0x04, 0x00, 0x00, 0x01, 0x02, 0x10, 0x0E, 0x00, 0x00};
    jp::Status st;
    st.first_seq = 1;
    st.last_seq = 100000;
    st.acked_seq = 0x1234;
    st.window = 512;
    st.mtu = 517;
    st.retransmits = 7;
    st.flags = jp::kStatusFlagStreaming;
    st.frame_age_ms = 1234;
    st.bus_state = jp::BusState::Active;
    st.engine_state = jp::EngineState::Stopped;
    st.uptime_s = 3600;
    CHECK(std::memcmp(jp::encode_status(st).data(), ref, sizeof ref) == 0);

    auto d = jp::decode_status(ref, sizeof ref);
    CHECK(d && d->last_seq == 100000 && d->window == 512 && d->mtu == 517 &&
          d->flags == jp::kStatusFlagStreaming && d->frame_age_ms == 1234 &&
          d->bus_state == jp::BusState::Active && d->engine_state == jp::EngineState::Stopped &&
          d->uptime_s == 3600);
    CHECK(!jp::decode_status(ref, 21));  // the pre-heartbeat size
    uint8_t bad[jp::kStatusSize];
    std::memcpy(bad, ref, sizeof bad);
    bad[26] = 3;  // no such engine state
    CHECK(!jp::decode_status(bad, sizeof bad));

    jp::Status fresh;
    CHECK(fresh.frame_age_ms == jp::kNoFrameAge && fresh.bus_state == jp::BusState::NoData);
}

void test_engine_state_from_speed() {
    CHECK(jp::engine_state_from_speed(0) == jp::EngineState::Stopped);
    CHECK(jp::engine_state_from_speed(1) == jp::EngineState::Running);
    CHECK(jp::engine_state_from_speed(0xFAFF) == jp::EngineState::Running);
    CHECK(jp::engine_state_from_speed(0xFE00) == jp::EngineState::Unknown);  // error
    CHECK(jp::engine_state_from_speed(0xFFFF) == jp::EngineState::Unknown);  // not available
}

}  // namespace

int main() {
    test_crc();
    test_record_vectors();
    test_record_corruption();
    test_j1939_fields();
    test_well_formed();
    test_timestamp_truncated_to_44_bits();
    test_records_per_notification();
    test_control();
    test_status();
    test_engine_state_from_speed();
    if (g_failures) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::puts("all journal_proto tests passed");
    return 0;
}
