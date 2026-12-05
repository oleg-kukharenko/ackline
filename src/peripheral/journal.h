// SPDX-License-Identifier: Apache-2.0
// Append-only journal of fixed 24-byte records (see journal_proto.h).
//
// Record N (seq = N) lives at byte offset (N - 1) * 24, so random access for
// streaming is a single pread(). On open the file is scanned from the start;
// everything from the first record with a bad CRC, an out-of-order seq or an
// incomplete tail is cut off with ftruncate(), and numbering continues after
// the last valid record.
//
// Durability target: survive a crash of this process (kill -9). Records are
// written with write(2) and live in the page cache; power-loss durability of
// the flash medium is out of scope (spec, section 2).
#pragma once

#include "journal_proto.h"

#include <cstdint>
#include <string>
#include <vector>

namespace jp {

struct JournalScan {
    uint64_t file_bytes = 0;
    uint32_t valid_records = 0;
    uint64_t valid_bytes = 0;   // valid_records * kRecordSize
    std::string stop_reason;    // empty if the whole file is valid
};

// Read-only scan of a journal file; does not modify it. Throws on I/O errors.
JournalScan scan_journal(const std::string& path);

class Journal {
public:
    // Opens or creates the journal, truncating an invalid tail. Throws on errors.
    explicit Journal(std::string path);
    ~Journal();
    Journal(const Journal&) = delete;
    Journal& operator=(const Journal&) = delete;

    const std::string& path() const { return path_; }
    const JournalScan& recovery() const { return recovery_; }
    uint64_t truncated_bytes() const { return truncated_bytes_; }

    uint32_t first_seq() const { return 1; }
    uint32_t last_seq() const { return last_seq_; }  // 0 if empty

    // Appends records; their seq fields are assigned here. Returns false on a
    // write error (errno preserved), in which case the journal is unchanged.
    bool append(std::vector<Record>& records);

    // Reads `count` records starting at `seq` into `out` (count * 24 bytes).
    // The range must lie within [first_seq, last_seq].
    bool read(uint32_t seq, uint32_t count, uint8_t* out) const;

    // fdatasync(); used on clean shutdown.
    void sync();

private:
    std::string path_;
    int fd_ = -1;
    uint32_t last_seq_ = 0;
    JournalScan recovery_;
    uint64_t truncated_bytes_ = 0;
};

}  // namespace jp
