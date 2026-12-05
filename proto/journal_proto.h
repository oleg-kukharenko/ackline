// SPDX-License-Identifier: Apache-2.0
// Wire and on-disk format shared by ackline-peripheral and ackline-client.
// All multi-byte fields are little-endian. See docs/protocol.md.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace jp {

// --- GATT identifiers -------------------------------------------------------

inline constexpr const char* kServiceUuid = "7c480000-4605-4808-8f71-c12dd631d5e8";
inline constexpr const char* kJournalDataUuid = "7c480001-4605-4808-8f71-c12dd631d5e8";
inline constexpr const char* kControlUuid = "7c480002-4605-4808-8f71-c12dd631d5e8";
inline constexpr const char* kStatusUuid = "7c480003-4605-4808-8f71-c12dd631d5e8";
inline constexpr const char* kLiveDataUuid = "7c480004-4605-4808-8f71-c12dd631d5e8";
// Live Data carries copies of journal frames with seq = 0 (not acknowledged,
// outside the window, never resent).
inline constexpr size_t kMaxLiveIds = 8;
inline constexpr const char* kDefaultDeviceName = "ACKLINE";

// --- CRC ---------------------------------------------------------------------

// CRC-16/CCITT-FALSE: poly 0x1021, init 0xFFFF, no reflection, no final XOR.
// Check value for "123456789" is 0x29B1.
uint16_t crc16_ccitt_false(const uint8_t* data, size_t len);

// --- Journal record (24 bytes) ----------------------------------------------
//
// offset size field
//      0    4 seq        0 = not a journal record (Live Data copy)
//      4    6 timestamp  bits 47-44: DLC (frames only, else 0);
//                        bits 43-0: creation time, ms since the Unix epoch
//     10    4 id         bits 31-29: record type; bits 28-0: 29-bit CAN
//                        identifier (frames) or event code (other types)
//     14    8 data       frame payload, 0xFF beyond the DLC; or event data
//     22    2 crc        CRC-16/CCITT-FALSE over bytes 0-21

inline constexpr size_t kRecordSize = 24;
inline constexpr size_t kRecordCrcOffset = 22;
inline constexpr uint64_t kTimestampMask = (uint64_t{1} << 44) - 1;
inline constexpr uint32_t kId29Mask = (uint32_t{1} << 29) - 1;
inline constexpr uint8_t kMaxDlc = 8;

enum class RecordType : uint8_t { Frame = 0, Event = 1, TimeAnchor = 2 };

// Event codes (RecordType::Event, stored in the low 29 bits of id).
enum class EventCode : uint32_t {
    ProcessStart = 1,      // data[0..3]: start counter
    BusSilent = 2,         // data[0..3]: age of the last frame, ms; data[4]: cause
    BusResumed = 3,        // data[0..3]: silence duration, ms
    JournalRecovered = 4,  // data[0..3]: bytes of torn tail dropped
    EngineStopped = 5,     // data[0..1]: last non-zero raw engine speed (SPN 190)
    EngineStarted = 6,     // data[0..3]: stop duration, ms
    // docs/test-bench.md: events of the bus-reading process (source unix:)
    RequestWindowOpen = 7,     // data[0..3]: requested PGN, data[4]: destination
    RequestWindowClosed = 8,   // data[0..3]: frames sent in the window, data[4]: result
    SourceQueueLoss = 9,       // data[0..3]: messages lost in the source's queue
    IncompleteTransport = 10,  // data[0..3]: PGN, data[4]: source address
    RecordsLost = 11,      // placeholder for a number the client already holds but the disk lost
                           // after a power cut; data[0..3]: first lost seq, data[4..7]: count
};

struct Record {
    uint32_t seq = 0;
    uint64_t timestamp_ms = 0;  // only the low 44 bits are stored
    RecordType type = RecordType::Frame;
    uint32_t id = 0;            // 29-bit CAN identifier or event code
    uint8_t dlc = kMaxDlc;      // frames only; stored as 0 for other types
    std::array<uint8_t, 8> data{};
};

// 29-bit J1939 identifier: priority (3 bits), PGN (18 bits), source address.
// For PDU1 PGNs (PF < 240) the low PGN byte carries the destination address.
constexpr uint32_t j1939_id(uint8_t priority, uint32_t pgn, uint8_t source) {
    return ((uint32_t{priority} & 7u) << 26) | ((pgn & 0x3FFFFu) << 8) | source;
}
constexpr uint32_t j1939_pgn(uint32_t id) {
    const uint32_t pgn = (id >> 8) & 0x3FFFFu;
    return ((pgn >> 8) & 0xFFu) < 240 ? (pgn & 0x3FF00u) : pgn;  // drop DA of PDU1
}
constexpr uint8_t j1939_source(uint32_t id) { return static_cast<uint8_t>(id & 0xFFu); }

// Field-level sanity beyond the CRC: known type, DLC within 0..8 for frames
// and 0 for the others.
bool record_well_formed(const Record& rec);

using RecordBytes = std::array<uint8_t, kRecordSize>;

// Serialises the record and appends a freshly computed CRC.
RecordBytes encode_record(const Record& rec);

// Returns std::nullopt if the stored CRC does not match the first 22 bytes.
std::optional<Record> decode_record(const uint8_t* bytes);

// Number of whole records that fit into one notification (ATT MTU - 3).
constexpr size_t records_per_notification(uint16_t att_mtu) {
    return att_mtu <= 3 ? 0 : (static_cast<size_t>(att_mtu) - 3) / kRecordSize;
}

// Smallest ATT MTU for streaming: a Status notification (the heartbeat) must
// fit, which also covers one record.

// --- Control characteristic ---------------------------------------------------
//
// START / ACK / STOP: 5 bytes, opcode + seq (4).
// TIME_ANCHOR: 7 bytes, opcode + client time in ms since the Unix epoch (6);
// the peripheral journals it as a RecordType::TimeAnchor record.

enum class Command : uint8_t { Start = 0x01, Ack = 0x02, Stop = 0x03, TimeAnchor = 0x04 };

struct ControlMsg {
    Command cmd = Command::Stop;
    uint32_t seq = 0;
    uint64_t time_ms = 0;  // TimeAnchor only (48 bits on the wire)
};

inline constexpr size_t kControlSize = 5;
inline constexpr size_t kTimeAnchorSize = 7;

// Wire length of a command, 0 for an unknown opcode.
constexpr size_t control_size(uint8_t opcode) {
    return opcode >= 0x01 && opcode <= 0x03 ? kControlSize
                                            : (opcode == 0x04 ? kTimeAnchorSize : 0);
}

std::array<uint8_t, kControlSize> encode_control(const ControlMsg& msg);
std::array<uint8_t, kTimeAnchorSize> encode_time_anchor(uint64_t client_ms);

enum class ControlError { None, UnknownOpcode, WrongLength };

// Returns std::nullopt for an unknown opcode or a length that does not match
// the opcode; *error (optional) tells which.
std::optional<ControlMsg> parse_control(const uint8_t* bytes, size_t len,
                                        ControlError* error = nullptr);

const char* command_name(Command cmd);

// --- Status characteristic (31 bytes, read + notify) --------------------------
//
// offset size field
//      0    4 first_seq     first record in the journal (always 1, no rotation)
//      4    4 last_seq      last record in the journal (0 if empty)
//      8    4 acked_seq     last cumulatively acknowledged record
//     12    2 window        send window W, in records
//     14    2 mtu           ATT MTU of the current connection (0 if unknown)
//     16    4 retransmits   records sent more than once since start-up
//     20    1 flags         see kStatusFlag*
//     21    4 frame_age_ms  since the last generated frame; kNoFrameAge if none
//     25    1 bus_state     BusState (informational)
//     26    1 engine_state  EngineState, from the last EEC1 frame
//     27    4 uptime_s      seconds since the peripheral started

inline constexpr size_t kStatusSize = 31;
inline constexpr uint16_t kMinStreamingMtu = kStatusSize + 3;  // 34
inline constexpr uint8_t kStatusFlagMtuTooSmall = 0x01;  // MTU < kMinStreamingMtu
inline constexpr uint8_t kStatusFlagStreaming = 0x02;    // a client holds the data socket
inline constexpr uint32_t kNoFrameAge = 0xFFFFFFFF;

enum class BusState : uint8_t { NoData = 0, Active = 1, Silent = 2 };
enum class EngineState : uint8_t { Unknown = 0, Running = 1, Stopped = 2 };

// Engine state from a raw EEC1 engine speed (SPN 190, 0.125 rpm/bit, bytes
// 4-5 of PGN 61444): 0xFE00 and above are "error" / "not available".
constexpr EngineState engine_state_from_speed(uint16_t raw) {
    return raw >= 0xFE00 ? EngineState::Unknown
                         : (raw == 0 ? EngineState::Stopped : EngineState::Running);
}

// Cause byte of EventCode::BusSilent.
enum class SilenceCause : uint8_t { Unknown = 0, AfterEngineStop = 1, Abrupt = 2 };

struct Status {
    uint32_t first_seq = 1;
    uint32_t last_seq = 0;
    uint32_t acked_seq = 0;
    uint16_t window = 0;
    uint16_t mtu = 0;
    uint32_t retransmits = 0;
    uint8_t flags = 0;
    uint32_t frame_age_ms = kNoFrameAge;
    BusState bus_state = BusState::NoData;
    EngineState engine_state = EngineState::Unknown;
    uint32_t uptime_s = 0;
};

std::array<uint8_t, kStatusSize> encode_status(const Status& st);
std::optional<Status> decode_status(const uint8_t* bytes, size_t len);

}  // namespace jp
