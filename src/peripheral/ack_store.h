// SPDX-License-Identifier: Apache-2.0
// Persistent "last acknowledged record" number.
//
// Stored as a decimal number in its own file, replaced atomically:
// write temp file -> fsync -> rename -> fsync directory. Saving on every ACK
// would make T2 measure the disk instead of the radio link, so set() only marks
// the value dirty and flush() is called at most once per second by the owner
// (and on disconnect / clean shutdown). Losing up to a second of ACKs on
// kill -9 is harmless: the client's START is the source of truth for resume.
#pragma once

#include <cstdint>
#include <string>

namespace jp {

class AckStore {
public:
    explicit AckStore(std::string path) : path_(std::move(path)) {}

    // Loads the stored value; a missing file means 0. If the value exceeds
    // `last_seq` (journal tail was cut off), it is clamped and `clamped_from`
    // is set to the original value. Throws on unreadable/garbled content.
    void load(uint32_t last_seq, uint32_t* clamped_from = nullptr);

    uint32_t value() const { return value_; }
    bool dirty() const { return dirty_; }

    // Raises the value (lower values are ignored); returns true if it changed.
    bool advance(uint32_t seq);

    // Writes the value if dirty. Returns false on an I/O error (errno set).
    bool flush();

    const std::string& path() const { return path_; }

private:
    std::string path_;
    uint32_t value_ = 0;
    bool dirty_ = false;
};

}  // namespace jp
