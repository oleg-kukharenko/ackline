// SPDX-License-Identifier: Apache-2.0
#include "journal_proto.h"

namespace jp {
namespace {

void put_le(uint8_t* out, uint64_t value, size_t bytes) {
    for (size_t i = 0; i < bytes; ++i) out[i] = static_cast<uint8_t>(value >> (8 * i));
}

uint64_t get_le(const uint8_t* in, size_t bytes) {
    uint64_t value = 0;
    for (size_t i = 0; i < bytes; ++i) value |= uint64_t{in[i]} << (8 * i);
    return value;
}

}  // namespace

uint16_t crc16_ccitt_false(const uint8_t* data, size_t len) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint16_t>(data[i]) << 8;
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc & 0x8000) ? static_cast<uint16_t>((crc << 1) ^ 0x1021)
                                 : static_cast<uint16_t>(crc << 1);
    }
    return crc;
}

RecordBytes encode_record(const Record& rec) {
    RecordBytes out{};
    const uint64_t dlc = rec.type == RecordType::Frame ? (rec.dlc & 0x0Fu) : 0;
    put_le(&out[0], rec.seq, 4);
    put_le(&out[4], (dlc << 44) | (rec.timestamp_ms & kTimestampMask), 6);
    put_le(&out[10], (uint32_t{static_cast<uint8_t>(rec.type)} << 29) | (rec.id & kId29Mask), 4);
    for (size_t i = 0; i < rec.data.size(); ++i) out[14 + i] = rec.data[i];
    put_le(&out[kRecordCrcOffset], crc16_ccitt_false(out.data(), kRecordCrcOffset), 2);
    return out;
}

std::optional<Record> decode_record(const uint8_t* bytes) {
    const auto stored = static_cast<uint16_t>(get_le(&bytes[kRecordCrcOffset], 2));
    if (stored != crc16_ccitt_false(bytes, kRecordCrcOffset)) return std::nullopt;
    Record rec;
    rec.seq = static_cast<uint32_t>(get_le(&bytes[0], 4));
    const uint64_t ts = get_le(&bytes[4], 6);
    rec.timestamp_ms = ts & kTimestampMask;
    rec.dlc = static_cast<uint8_t>(ts >> 44);
    const auto id = static_cast<uint32_t>(get_le(&bytes[10], 4));
    rec.type = static_cast<RecordType>(id >> 29);
    rec.id = id & kId29Mask;
    for (size_t i = 0; i < rec.data.size(); ++i) rec.data[i] = bytes[14 + i];
    return rec;
}

bool record_well_formed(const Record& rec) {
    switch (rec.type) {
        case RecordType::Frame: return rec.dlc <= kMaxDlc;
        case RecordType::Event:
        case RecordType::TimeAnchor: return rec.dlc == 0;
    }
    return false;  // reserved types 3-7
}

std::array<uint8_t, kControlSize> encode_control(const ControlMsg& msg) {
    std::array<uint8_t, kControlSize> out{};
    out[0] = static_cast<uint8_t>(msg.cmd);
    put_le(&out[1], msg.seq, 4);
    return out;
}

std::array<uint8_t, kTimeAnchorSize> encode_time_anchor(uint64_t client_ms) {
    std::array<uint8_t, kTimeAnchorSize> out{};
    out[0] = static_cast<uint8_t>(Command::TimeAnchor);
    put_le(&out[1], client_ms, 6);
    return out;
}

std::optional<ControlMsg> parse_control(const uint8_t* bytes, size_t len, ControlError* error) {
    auto fail = [error](ControlError e) {
        if (error) *error = e;
        return std::nullopt;
    };
    if (error) *error = ControlError::None;
    if (len == 0) return fail(ControlError::WrongLength);
    const size_t want = control_size(bytes[0]);
    if (want == 0) return fail(ControlError::UnknownOpcode);
    if (len != want) return fail(ControlError::WrongLength);
    ControlMsg msg;
    msg.cmd = static_cast<Command>(bytes[0]);
    if (msg.cmd == Command::TimeAnchor)
        msg.time_ms = get_le(&bytes[1], 6);
    else
        msg.seq = static_cast<uint32_t>(get_le(&bytes[1], 4));
    return msg;
}

const char* command_name(Command cmd) {
    switch (cmd) {
        case Command::Start: return "START";
        case Command::Ack: return "ACK";
        case Command::Stop: return "STOP";
        case Command::TimeAnchor: return "TIME_ANCHOR";
    }
    return "?";
}

std::array<uint8_t, kStatusSize> encode_status(const Status& st) {
    std::array<uint8_t, kStatusSize> out{};
    put_le(&out[0], st.first_seq, 4);
    put_le(&out[4], st.last_seq, 4);
    put_le(&out[8], st.acked_seq, 4);
    put_le(&out[12], st.window, 2);
    put_le(&out[14], st.mtu, 2);
    put_le(&out[16], st.retransmits, 4);
    out[20] = st.flags;
    put_le(&out[21], st.frame_age_ms, 4);
    out[25] = static_cast<uint8_t>(st.bus_state);
    out[26] = static_cast<uint8_t>(st.engine_state);
    put_le(&out[27], st.uptime_s, 4);
    return out;
}

std::optional<Status> decode_status(const uint8_t* bytes, size_t len) {
    if (len != kStatusSize) return std::nullopt;
    if (bytes[25] > static_cast<uint8_t>(BusState::Silent) ||
        bytes[26] > static_cast<uint8_t>(EngineState::Stopped))
        return std::nullopt;
    Status st;
    st.first_seq = static_cast<uint32_t>(get_le(&bytes[0], 4));
    st.last_seq = static_cast<uint32_t>(get_le(&bytes[4], 4));
    st.acked_seq = static_cast<uint32_t>(get_le(&bytes[8], 4));
    st.window = static_cast<uint16_t>(get_le(&bytes[12], 2));
    st.mtu = static_cast<uint16_t>(get_le(&bytes[14], 2));
    st.retransmits = static_cast<uint32_t>(get_le(&bytes[16], 4));
    st.flags = bytes[20];
    st.frame_age_ms = static_cast<uint32_t>(get_le(&bytes[21], 4));
    st.bus_state = static_cast<BusState>(bytes[25]);
    st.engine_state = static_cast<EngineState>(bytes[26]);
    st.uptime_s = static_cast<uint32_t>(get_le(&bytes[27], 4));
    return st;
}

}  // namespace jp
