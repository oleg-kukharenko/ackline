// SPDX-License-Identifier: Apache-2.0
#include "receiver.h"

namespace jp {

Receiver::PacketResult Receiver::on_packet(const uint8_t* data, size_t len,
                                           std::vector<Record>& out) {
    PacketResult res;
    if (len == 0 || len % kRecordSize != 0) {
        ++bad_length_;
        if (!restart_pending_) {
            ++gaps_;
            res.need_restart = true;
        }
        return res;
    }
    for (size_t off = 0; off < len; off += kRecordSize) {
        const auto rec = decode_record(data + off);
        if (!rec) {
            // Corrupted record: the rest of this packet cannot be trusted
            // either; ask for everything from the expected record again.
            ++bad_crc_;
            if (!restart_pending_) {
                ++gaps_;
                res.need_restart = true;
            }
            return res;
        }
        if (rec->seq < next_) {
            ++duplicates_;
            ++res.duplicates;
            continue;
        }
        if (rec->seq > next_) {
            if (restart_pending_) {
                ++discarded_;
                ++res.discarded;
                continue;
            }
            ++gaps_;
            res.need_restart = true;
            // Everything after a gap is discarded until the restart answers.
            res.discarded += static_cast<uint32_t>((len - off) / kRecordSize);
            discarded_ += (len - off) / kRecordSize;
            return res;
        }
        restart_pending_ = false;
        out.push_back(*rec);
        ++next_;
        ++accepted_;
        ++res.accepted;
    }
    return res;
}

bool Receiver::ack_due(uint64_t now_ms) const {
    if (ack_in_flight_) return false;
    const uint32_t unacked = last_in_order() - last_acked_;
    if (unacked == 0) return false;
    return unacked >= policy_.every_records || now_ms - last_ack_ms_ >= policy_.interval_ms;
}

}  // namespace jp
