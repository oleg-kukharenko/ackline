// SPDX-License-Identifier: Apache-2.0
#include "lost_records.h"

#include <stdexcept>
#include <vector>

namespace jp {

LostRecords load_acks_filling_lost(AckStore& acks, Journal& journal, uint64_t now_ms,
                                   bool* ack_saved) {
    if (ack_saved) *ack_saved = true;
    uint32_t clamped_from = 0;
    acks.load(journal.last_seq(), &clamped_from);
    if (!clamped_from) return {};

    LostRecords lost{journal.last_seq() + 1, clamped_from - journal.last_seq()};
    Record r;
    r.timestamp_ms = now_ms;
    r.type = RecordType::Event;
    r.id = static_cast<uint32_t>(EventCode::RecordsLost);
    r.dlc = 0;
    for (int i = 0; i < 4; ++i) {
        r.data[i] = static_cast<uint8_t>(lost.first >> (8 * i));
        r.data[4 + i] = static_cast<uint8_t>(lost.count >> (8 * i));
    }
    std::vector<Record> fill(lost.count, r);
    if (!journal.append(fill)) throw std::runtime_error("cannot write records-lost events");
    journal.sync();
    acks.advance(clamped_from);
    const bool saved = acks.flush();
    if (ack_saved) *ack_saved = saved;
    return lost;
}

}  // namespace jp
