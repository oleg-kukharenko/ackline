// SPDX-License-Identifier: Apache-2.0
#include "journal.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>

namespace jp {
namespace {

[[noreturn]] void throw_errno(const std::string& what) {
    throw std::runtime_error(what + ": " + std::strerror(errno));
}

JournalScan scan_fd(int fd, const std::string& path) {
    JournalScan scan;
    struct stat st {};
    if (fstat(fd, &st) < 0) throw_errno("stat " + path);
    scan.file_bytes = static_cast<uint64_t>(st.st_size);

    constexpr size_t kChunkRecords = 4096;
    std::vector<uint8_t> buf(kChunkRecords * kRecordSize);
    uint64_t offset = 0;
    uint32_t expected = 1;

    while (offset < scan.file_bytes) {
        const ssize_t n = pread(fd, buf.data(), buf.size(), static_cast<off_t>(offset));
        if (n < 0) {
            if (errno == EINTR) continue;
            throw_errno("read " + path);
        }
        if (n == 0) break;
        const size_t whole = static_cast<size_t>(n) / kRecordSize;
        for (size_t i = 0; i < whole; ++i) {
            const auto rec = decode_record(&buf[i * kRecordSize]);
            if (!rec) {
                scan.stop_reason = "bad CRC in record #" + std::to_string(expected);
                return scan;
            }
            if (rec->seq != expected) {
                scan.stop_reason = "seq " + std::to_string(rec->seq) + " where " +
                                   std::to_string(expected) + " was expected";
                return scan;
            }
            ++scan.valid_records;
            scan.valid_bytes += kRecordSize;
            ++expected;
        }
        offset += whole * kRecordSize;
        if (whole * kRecordSize != static_cast<size_t>(n)) break;  // partial tail
    }
    if (scan.valid_bytes != scan.file_bytes)
        scan.stop_reason = "incomplete record at the end (" +
                           std::to_string(scan.file_bytes - scan.valid_bytes) + " bytes)";
    return scan;
}

}  // namespace

JournalScan scan_journal(const std::string& path) {
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) throw_errno("open " + path);
    try {
        JournalScan s = scan_fd(fd, path);
        close(fd);
        return s;
    } catch (...) {
        close(fd);
        throw;
    }
}

Journal::Journal(std::string path) : path_(std::move(path)) {
    fd_ = open(path_.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd_ < 0) throw_errno("open " + path_);
    try {
        recovery_ = scan_fd(fd_, path_);
        if (recovery_.valid_bytes != recovery_.file_bytes) {
            if (ftruncate(fd_, static_cast<off_t>(recovery_.valid_bytes)) < 0)
                throw_errno("truncate " + path_);
            if (fdatasync(fd_) < 0) throw_errno("sync " + path_);
            truncated_bytes_ = recovery_.file_bytes - recovery_.valid_bytes;
        }
        last_seq_ = recovery_.valid_records;
        // Appends go to the end of the (possibly truncated) file; O_APPEND is
        // not used so that the truncation above is the single source of truth.
        if (lseek(fd_, static_cast<off_t>(recovery_.valid_bytes), SEEK_SET) < 0)
            throw_errno("seek " + path_);
    } catch (...) {
        close(fd_);
        throw;
    }
}

Journal::~Journal() {
    if (fd_ >= 0) close(fd_);
}

bool Journal::append(std::vector<Record>& records) {
    if (records.empty()) return true;
    std::vector<uint8_t> buf(records.size() * kRecordSize);
    uint32_t seq = last_seq_;
    for (size_t i = 0; i < records.size(); ++i) {
        records[i].seq = ++seq;
        const RecordBytes b = encode_record(records[i]);
        std::memcpy(&buf[i * kRecordSize], b.data(), kRecordSize);
    }

    const off_t start = static_cast<off_t>(uint64_t{last_seq_} * kRecordSize);
    size_t done = 0;
    while (done < buf.size()) {
        const ssize_t n = pwrite(fd_, buf.data() + done, buf.size() - done,
                                 start + static_cast<off_t>(done));
        if (n < 0) {
            if (errno == EINTR) continue;
            const int saved = errno;
            // Drop a partially written batch so the file stays a whole number
            // of valid records.
            if (ftruncate(fd_, start) < 0) { /* recovery on next start handles it */ }
            errno = saved;
            return false;
        }
        done += static_cast<size_t>(n);
    }
    last_seq_ = seq;
    return true;
}

bool Journal::read(uint32_t seq, uint32_t count, uint8_t* out) const {
    if (count == 0) return true;
    if (seq < first_seq() || seq > last_seq_ || count > last_seq_ - seq + 1) {
        errno = ERANGE;
        return false;
    }
    const size_t len = size_t{count} * kRecordSize;
    const off_t offset = static_cast<off_t>(uint64_t{seq - 1} * kRecordSize);
    size_t done = 0;
    while (done < len) {
        const ssize_t n = pread(fd_, out + done, len - done, offset + static_cast<off_t>(done));
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) {
            errno = EIO;
            return false;
        }
        done += static_cast<size_t>(n);
    }
    return true;
}

void Journal::sync() {
    if (fd_ >= 0) fdatasync(fd_);
}

}  // namespace jp
