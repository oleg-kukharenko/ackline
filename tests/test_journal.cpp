// SPDX-License-Identifier: Apache-2.0
// Unit tests for journal recovery and the acknowledged-number store.
#include "ack_store.h"
#include "journal.h"
#include "lost_records.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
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

std::string g_dir;

std::string fresh(const char* name) {
    const std::string p = g_dir + "/" + name;
    unlink(p.c_str());
    unlink((p + ".ack").c_str());
    return p;
}

off_t file_size(const std::string& p) {
    struct stat st {};
    return stat(p.c_str(), &st) == 0 ? st.st_size : -1;
}

void append_n(jp::Journal& j, uint32_t n) {
    std::vector<jp::Record> batch(n);
    for (uint32_t i = 0; i < n; ++i) {
        batch[i].timestamp_ms = 1763700000000ULL + i;
        batch[i].id = jp::j1939_id(3, 61444, 0x00);
    }
    CHECK(j.append(batch));
}

void patch(const std::string& p, off_t offset, const void* data, size_t len) {
    const int fd = open(p.c_str(), O_WRONLY);
    CHECK(fd >= 0);
    CHECK(pwrite(fd, data, len, offset) == static_cast<ssize_t>(len));
    close(fd);
}

void test_new_and_reopen() {
    const auto p = fresh("a.bin");
    {
        jp::Journal j(p);
        CHECK(j.last_seq() == 0);
        CHECK(j.truncated_bytes() == 0);
        append_n(j, 100);
        CHECK(j.last_seq() == 100);
    }
    jp::Journal j(p);
    CHECK(j.last_seq() == 100);
    CHECK(j.truncated_bytes() == 0);
    append_n(j, 5);
    CHECK(j.last_seq() == 105);
    CHECK(file_size(p) == 105 * 24);
}

void test_partial_tail() {
    const auto p = fresh("b.bin");
    { jp::Journal j(p); append_n(j, 100); }
    const uint8_t junk[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    patch(p, 100 * 24, junk, sizeof junk);
    CHECK(jp::scan_journal(p).valid_records == 100);  // read-only scan
    CHECK(file_size(p) == 100 * 24 + 10);

    jp::Journal j(p);
    CHECK(j.last_seq() == 100);
    CHECK(j.truncated_bytes() == 10);
    CHECK(file_size(p) == 100 * 24);
    append_n(j, 1);
    uint8_t rec[24];
    CHECK(j.read(101, 1, rec));
    auto d = jp::decode_record(rec);
    CHECK(d && d->seq == 101);
}

void test_bad_crc_cuts_rest() {
    const auto p = fresh("c.bin");
    { jp::Journal j(p); append_n(j, 100); }
    const uint8_t flip = 0x5A;
    patch(p, 49 * 24 + 12, &flip, 1);  // record #50 corrupted
    jp::Journal j(p);
    CHECK(j.last_seq() == 49);
    CHECK(j.truncated_bytes() == 51 * 24);
    CHECK(j.recovery().stop_reason.find("CRC") != std::string::npos);
}

void test_out_of_order_seq() {
    const auto p = fresh("d.bin");
    { jp::Journal j(p); append_n(j, 20); }
    jp::Record r;
    r.seq = 7;  // valid CRC, wrong place
    const auto bytes = jp::encode_record(r);
    patch(p, 10 * 24, bytes.data(), bytes.size());
    jp::Journal j(p);
    CHECK(j.last_seq() == 10);
    CHECK(j.recovery().stop_reason.find("seq 7") != std::string::npos);
}

void test_read_range() {
    const auto p = fresh("e.bin");
    jp::Journal j(p);
    append_n(j, 30);
    std::vector<uint8_t> buf(30 * 24);
    CHECK(j.read(1, 30, buf.data()));
    for (uint32_t i = 0; i < 30; ++i) {
        auto d = jp::decode_record(&buf[i * 24]);
        CHECK(d && d->seq == i + 1);
    }
    CHECK(!j.read(0, 1, buf.data()));
    CHECK(!j.read(30, 2, buf.data()));
    CHECK(!j.read(31, 1, buf.data()));
}

void test_ack_store() {
    const auto p = fresh("f.bin") + ".ack";
    jp::AckStore a(p);
    a.load(100);
    CHECK(a.value() == 0 && !a.dirty());
    CHECK(a.advance(40));
    CHECK(!a.advance(39));
    CHECK(a.dirty());
    CHECK(a.flush());
    CHECK(!a.dirty());
    CHECK(file_size(p + ".tmp") == -1);

    jp::AckStore b(p);
    uint32_t clamped = 123;
    b.load(100, &clamped);
    CHECK(b.value() == 40 && clamped == 0);

    jp::AckStore c(p);
    c.load(25, &clamped);  // journal tail was cut below the stored ack
    CHECK(c.value() == 25 && clamped == 40 && c.dirty());

    patch(p, 0, "x9\n", 3);
    jp::AckStore g(p);
    bool threw = false;
    try {
        g.load(100);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);
}

// V6 hard reboot: the client acknowledged 42, the disk kept only 30 records.
// Numbers 31..42 must become "records lost" events and the next record 43.
void test_records_lost_fill() {
    const auto p = fresh("g.bin");
    {
        jp::Journal j(p);
        append_n(j, 30);
        jp::AckStore a(p + ".ack");
        a.load(j.last_seq());
        a.advance(42);  // as if the journal had 42 when the ack was saved
        CHECK(a.flush());
    }
    {
        jp::Journal j(p);
        jp::AckStore a(p + ".ack");
        bool saved = false;
        const auto lost = jp::load_acks_filling_lost(a, j, 1234567, &saved);
        CHECK(saved);
        CHECK(lost.first == 31 && lost.count == 12);
        CHECK(j.last_seq() == 42 && a.value() == 42);
        std::vector<uint8_t> buf(12 * 24);
        CHECK(j.read(31, 12, buf.data()));
        for (uint32_t i = 0; i < 12; ++i) {
            auto d = jp::decode_record(&buf[i * 24]);
            CHECK(d && d->seq == 31 + i && d->type == jp::RecordType::Event);
            CHECK(d && d->id == static_cast<uint32_t>(jp::EventCode::RecordsLost));
            CHECK(d && d->timestamp_ms == 1234567);
            CHECK(d && d->data[0] == 31 && d->data[1] == 0 && d->data[4] == 12 && d->data[5] == 0);
        }
        append_n(j, 1);
        CHECK(j.last_seq() == 43);  // numbering goes on after the lost range
    }
    {
        jp::Journal j(p);  // the next start: placeholders are on disk, nothing to fill
        jp::AckStore a(p + ".ack");
        const auto lost = jp::load_acks_filling_lost(a, j, 0);
        CHECK(lost.count == 0 && j.last_seq() == 43 && a.value() == 42);
    }
    {
        const auto q = fresh("h.bin");  // ack within the journal: untouched
        jp::Journal j(q);
        append_n(j, 10);
        jp::AckStore a(q + ".ack");
        a.load(10);
        a.advance(7);
        CHECK(a.flush());
        jp::AckStore b(q + ".ack");
        const auto lost = jp::load_acks_filling_lost(b, j, 0);
        CHECK(lost.count == 0 && j.last_seq() == 10 && b.value() == 7);
    }
}

}  // namespace

int main() {
    char tmpl[] = "/tmp/ackline-test-XXXXXX";
    const char* dir = mkdtemp(tmpl);
    if (!dir) {
        std::perror("mkdtemp");
        return 1;
    }
    g_dir = dir;

    test_new_and_reopen();
    test_partial_tail();
    test_bad_crc_cuts_rest();
    test_out_of_order_seq();
    test_read_range();
    test_ack_store();
    test_records_lost_fill();

    if (std::system(("rm -rf '" + g_dir + "'").c_str()) != 0)
        std::fprintf(stderr, "warning: could not remove %s\n", g_dir.c_str());
    if (g_failures) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::puts("all journal tests passed");
    return 0;
}
