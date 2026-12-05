// SPDX-License-Identifier: Apache-2.0
// Loading the acknowledged number against a journal that may have lost its
// tail in a power cut.
//
// An acknowledged number past the journal end means the client holds records
// the disk lost (a power cut before they were synced; with --sync-ms > 0 this
// cannot happen, but the journal must stay consistent whatever the cause).
// Those numbers are taken: they are filled with "records lost" events
// (EventCode::RecordsLost, data[0..3] = first lost seq, data[4..7] = count) so
// that new records continue after them and no number is ever issued twice.
#pragma once

#include "ack_store.h"
#include "journal.h"

#include <cstdint>

namespace jp {

struct LostRecords {
    uint32_t first = 0;  // first filled seq; 0 if nothing was lost
    uint32_t count = 0;
};

// Loads `acks`; fills lost numbers as described above, syncs the journal and
// saves the ack file. Throws if the placeholders cannot be written. A failed
// ack save is not fatal: errno is set and *ack_saved (optional) is false.
LostRecords load_acks_filling_lost(AckStore& acks, Journal& journal, uint64_t now_ms,
                                   bool* ack_saved = nullptr);

}  // namespace jp
