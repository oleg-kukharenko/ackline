// SPDX-License-Identifier: Apache-2.0
/* Unit tests of libj1939req without a bus (docs/test-bench.md). Frames and
 * times are passed as arguments; transmitted frames are captured. Every
 * exchange of section 6.2 is typed in here byte by byte, not produced by the
 * library. */
#include "j1939req.h"

#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);               \
            failures++;                                                          \
        }                                                                        \
    } while (0)

#define MS 1000000ull

/* ---- captured transmissions ---- */
typedef struct {
    uint32_t id;
    uint8_t d[8];
    uint8_t len;
} frame;
static frame sent[16];
static int nsent;
static int fail_send;

static int capture(void *arg, uint32_t id, const uint8_t *d, uint8_t len)
{
    (void)arg;
    if (fail_send) return -1;
    if (nsent < 16) {
        sent[nsent].id = id;
        memcpy(sent[nsent].d, d, len);
        sent[nsent].len = len;
    }
    nsent++;
    return 0;
}

static bool sent_is(int i, uint32_t id, const uint8_t *d, uint8_t len)
{
    return i < nsent && sent[i].id == id && sent[i].len == len && memcmp(sent[i].d, d, len) == 0;
}

static req_ctx ctx;

static void setup(void)
{
    req_config cfg;
    req_config_default(&cfg);
    cfg.tx_enabled = true;
    req_init(&ctx, &cfg, capture, NULL);
    nsent = 0;
    fail_send = 0;
}

static void rx(uint32_t id, const uint8_t *d, uint8_t len, uint64_t t) { req_on_frame(&ctx, id, d, len, t); }

/* Section 6.2 frames */
static const uint8_t REQ_HOURS[3] = {0xE5, 0xFE, 0x00};
static const uint8_t REQ_VIN[3] = {0xEC, 0xFE, 0x00};
static const uint8_t HOURS[8] = {0x81, 0xC4, 0x03, 0x00, 0xFF, 0xFF, 0xFF, 0xFF};
static const uint8_t BAM_VIN[8] = {0x20, 0x12, 0x00, 0x03, 0xFF, 0xEC, 0xFE, 0x00};
static const uint8_t RTS_VIN[8] = {0x10, 0x12, 0x00, 0x03, 0xFF, 0xEC, 0xFE, 0x00};
static const uint8_t CTS_VIN[8] = {0x11, 0x03, 0x01, 0xFF, 0xFF, 0xEC, 0xFE, 0x00};
static const uint8_t EOMA_VIN[8] = {0x13, 0x12, 0x00, 0x03, 0xFF, 0xEC, 0xFE, 0x00};
/* "TESTVIN0123456789*" in three packets, tail padded with FF */
static const uint8_t DT1[8] = {0x01, 'T', 'E', 'S', 'T', 'V', 'I', 'N'};
static const uint8_t DT2[8] = {0x02, '0', '1', '2', '3', '4', '5', '6'};
static const uint8_t DT3[8] = {0x03, '7', '8', '9', '*', 0xFF, 0xFF, 0xFF};
static const char VIN[] = "TESTVIN0123456789*";

static void test_engine_hours(void)
{
    setup();
    CHECK(req_start(&ctx, 65253, 0x00, 0) == REQ_PENDING);
    CHECK(sent_is(0, 0x18EA00F9, REQ_HOURS, 3));
    rx(0x18FEE500, HOURS, 8, 40 * MS);
    const uint8_t *p;
    size_t n;
    CHECK(req_take_result(&ctx, &p, &n) == REQ_OK);
    CHECK(n == 8 && memcmp(p, HOURS, 8) == 0);
    uint32_t raw = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
    CHECK(raw == 246913u); /* x 0.05 h = 12 345.65 h */
    CHECK(req_frames_sent(&ctx) == 1 && nsent == 1);
}

static void run_bam(uint32_t cm, uint32_t dt)
{
    setup();
    CHECK(req_start(&ctx, 65260, 0xFF, 0) == REQ_PENDING);
    CHECK(sent_is(0, 0x18EAFFF9, REQ_VIN, 3));
    rx(cm, BAM_VIN, 8, 10 * MS);
    rx(dt, DT1, 8, 60 * MS);
    rx(dt, DT2, 8, 110 * MS);
    CHECK(req_take_result(&ctx, NULL, NULL) == REQ_PENDING);
    rx(dt, DT3, 8, 160 * MS);
    const uint8_t *p;
    size_t n;
    CHECK(req_take_result(&ctx, &p, &n) == REQ_OK);
    CHECK(n == 18 && memcmp(p, VIN, 18) == 0);
    CHECK(nsent == 1);
}

static void test_vin_bam(void)
{
    run_bam(0x18ECFF00, 0x18EBFF00); /* priority 6 */
    run_bam(0x1CECFF00, 0x1CEBFF00); /* priority 7 */
    /* VIN from another unit (body controller 0x21, tachograph 0xEE) on a broadcast request */
    setup();
    req_start(&ctx, 65260, 0xFF, 0);
    rx(0x18ECFFEE, BAM_VIN, 8, 10 * MS);
    rx(0x18EBFFEE, DT1, 8, 60 * MS);
    rx(0x18EBFFEE, DT2, 8, 110 * MS);
    rx(0x18EBFFEE, DT3, 8, 160 * MS);
    CHECK(req_take_result(&ctx, NULL, NULL) == REQ_OK);
}

static void run_rts(uint32_t cm_from_ecu, uint32_t dt_from_ecu, uint32_t cm_to_ecu)
{
    setup();
    CHECK(req_start(&ctx, 65260, 0x00, 0) == REQ_PENDING);
    CHECK(sent_is(0, 0x18EA00F9, REQ_VIN, 3));
    rx(cm_from_ecu, RTS_VIN, 8, 20 * MS);
    CHECK(sent_is(1, cm_to_ecu, CTS_VIN, 8));
    rx(dt_from_ecu, DT1, 8, 40 * MS);
    rx(dt_from_ecu, DT2, 8, 60 * MS);
    rx(dt_from_ecu, DT3, 8, 80 * MS);
    CHECK(sent_is(2, cm_to_ecu, EOMA_VIN, 8));
    const uint8_t *p;
    size_t n;
    CHECK(req_take_result(&ctx, &p, &n) == REQ_OK);
    CHECK(n == 18 && memcmp(p, VIN, 18) == 0);
    CHECK(req_frames_sent(&ctx) == 3 && nsent == 3);
}

static void test_vin_rts(void)
{
    run_rts(0x1CECF900, 0x1CEBF900, 0x1CEC00F9); /* priority 7 */
    run_rts(0x18ECF900, 0x18EBF900, 0x1CEC00F9); /* priority 6 from the ECU */
}

static void test_nack(void)
{
    setup();
    ctx.cfg.whitelist[ctx.cfg.whitelist_len++] = 65259; /* unknown to the ECU */
    CHECK(req_start(&ctx, 65259, 0x00, 0) == REQ_PENDING);
    const uint8_t nack[8] = {0x01, 0xFF, 0xFF, 0xFF, 0xF9, 0xEB, 0xFE, 0x00};
    rx(0x18E8FF00, nack, 8, 30 * MS);
    CHECK(req_take_result(&ctx, NULL, NULL) == REQ_NACK);
    CHECK(nsent == 1);

    /* A NACK from another node is not ours; on a broadcast request a NACK
     * ends nothing: another node may still answer, silence means "no". */
    setup();
    ctx.cfg.whitelist[ctx.cfg.whitelist_len++] = 65259;
    req_start(&ctx, 65259, 0x00, 0);
    rx(0x18E8FF17, nack, 8, 30 * MS);
    CHECK(req_take_result(&ctx, NULL, NULL) == REQ_PENDING);
    setup();
    req_start(&ctx, 65253, 0xFF, 0);
    const uint8_t nack_hours[8] = {0x01, 0xFF, 0xFF, 0xFF, 0xF9, 0xE5, 0xFE, 0x00};
    rx(0x18E8FF17, nack_hours, 8, 30 * MS);
    CHECK(req_take_result(&ctx, NULL, NULL) == REQ_PENDING);
    rx(0x18FEE500, HOURS, 8, 60 * MS);
    CHECK(req_take_result(&ctx, NULL, NULL) == REQ_OK);
}

static void test_no_response(void)
{
    setup();
    CHECK(req_start(&ctx, 65253, 0x00, 1000 * MS) == REQ_PENDING);
    req_on_tick(&ctx, 1000 * MS + REQ_T_RESPONSE_NS - 1);
    CHECK(req_take_result(&ctx, NULL, NULL) == REQ_PENDING);
    req_on_tick(&ctx, 1000 * MS + REQ_T_RESPONSE_NS);
    CHECK(req_take_result(&ctx, NULL, NULL) == REQ_NO_RESPONSE);
    /* an answer arriving late is ignored */
    rx(0x18FEE500, HOURS, 8, 3000 * MS);
    CHECK(req_take_result(&ctx, NULL, NULL) == REQ_IDLE);
}

static void test_broken_t1_t2(void)
{
    const uint8_t *p;
    size_t n;
    /* T1: packet 1, then nothing */
    setup();
    req_start(&ctx, 65260, 0x00, 0);
    rx(0x1CECF900, RTS_VIN, 8, 10 * MS);
    rx(0x1CEBF900, DT1, 8, 30 * MS);
    req_on_tick(&ctx, 30 * MS + REQ_T1_NS - 1);
    CHECK(req_take_result(&ctx, NULL, NULL) == REQ_PENDING);
    req_on_tick(&ctx, 30 * MS + REQ_T1_NS);
    CHECK(req_take_result(&ctx, &p, &n) == REQ_BROKEN);
    CHECK(p == NULL && n == 0);
    /* T2: CTS sent, no packet */
    setup();
    req_start(&ctx, 65260, 0x00, 0);
    rx(0x1CECF900, RTS_VIN, 8, 10 * MS);
    req_on_tick(&ctx, 10 * MS + REQ_T2_NS);
    CHECK(req_take_result(&ctx, NULL, NULL) == REQ_BROKEN);
    /* BAM broken after packet 2 */
    setup();
    req_start(&ctx, 65260, 0xFF, 0);
    rx(0x1CECFF00, BAM_VIN, 8, 10 * MS);
    rx(0x1CEBFF00, DT1, 8, 60 * MS);
    rx(0x1CEBFF00, DT2, 8, 110 * MS);
    req_on_tick(&ctx, 110 * MS + REQ_T1_NS);
    CHECK(req_take_result(&ctx, &p, &n) == REQ_BROKEN && n == 0);
    /* BAM of VIN stopped after packet 2, then the same ECU starts a DM1 BAM:
     * the new announcement ends our session as broken, and DM1's packet 1 is
     * never taken for VIN's packet 3 (found on the bench, A6). */
    setup();
    req_start(&ctx, 65260, 0xFF, 0);
    rx(0x1CECFF00, BAM_VIN, 8, 10 * MS);
    rx(0x1CEBFF00, DT1, 8, 60 * MS);
    rx(0x1CEBFF00, DT2, 8, 110 * MS);
    const uint8_t dm1_bam2[8] = {0x20, 0x0E, 0x00, 0x02, 0xFF, 0xCA, 0xFE, 0x00};
    const uint8_t dm1_pkt1[8] = {0x01, 0x04, 0xFF, 0x64, 0x00, 0x01, 0x01, 0x6E};
    rx(0x1CECFF00, dm1_bam2, 8, 300 * MS);
    rx(0x1CEBFF00, dm1_pkt1, 8, 350 * MS);
    CHECK(req_take_result(&ctx, &p, &n) == REQ_BROKEN && n == 0);
    /* slow sender: 900 ms between packets breaks, 150 ms does not */
    setup();
    req_start(&ctx, 65260, 0x00, 0);
    rx(0x1CECF900, RTS_VIN, 8, 0);
    rx(0x1CEBF900, DT1, 8, 100 * MS);
    req_on_tick(&ctx, 1000 * MS);
    CHECK(req_take_result(&ctx, NULL, NULL) == REQ_BROKEN);
    setup();
    req_start(&ctx, 65260, 0x00, 0);
    rx(0x1CECF900, RTS_VIN, 8, 0);
    uint64_t t = 150 * MS;
    rx(0x1CEBF900, DT1, 8, t);
    req_on_tick(&ctx, t += 150 * MS);
    rx(0x1CEBF900, DT2, 8, t);
    req_on_tick(&ctx, t += 150 * MS);
    rx(0x1CEBF900, DT3, 8, t);
    CHECK(req_take_result(&ctx, NULL, NULL) == REQ_OK);
}

static void test_abort_and_sequence(void)
{
    setup();
    req_start(&ctx, 65260, 0x00, 0);
    rx(0x1CECF900, RTS_VIN, 8, 10 * MS);
    rx(0x1CEBF900, DT1, 8, 20 * MS);
    const uint8_t abort_[8] = {0xFF, 0x03, 0xFF, 0xFF, 0xFF, 0xEC, 0xFE, 0x00};
    rx(0x1CECF900, abort_, 8, 30 * MS);
    CHECK(req_take_result(&ctx, NULL, NULL) == REQ_ABORTED);

    setup();
    req_start(&ctx, 65260, 0x00, 0);
    rx(0x1CECF900, RTS_VIN, 8, 10 * MS);
    rx(0x1CEBF900, DT1, 8, 20 * MS);
    rx(0x1CEBF900, DT3, 8, 30 * MS);
    CHECK(req_take_result(&ctx, NULL, NULL) == REQ_SEQUENCE_ERROR);
}

static void test_foreign_sessions(void)
{
    /* A BAM of the same PGN from another address during our RTS/CTS
     * session, and a DM1 BAM (PGN 65226) in between: neither touches our VIN. */
    setup();
    req_start(&ctx, 65260, 0x00, 0);
    rx(0x1CECF900, RTS_VIN, 8, 10 * MS);
    rx(0x1CECFF17, BAM_VIN, 8, 12 * MS);
    const uint8_t xdt1[8] = {0x01, 'X', 'X', 'X', 'X', 'X', 'X', 'X'};
    const uint8_t dm1_bam[8] = {0x20, 0x0E, 0x00, 0x02, 0xFF, 0xCA, 0xFE, 0x00};
    const uint8_t dm1_dt1[8] = {0x01, 0x00, 0xFF, 0x64, 0x00, 0x03, 0x01, 0x6E};
    rx(0x1CEBFF17, xdt1, 8, 14 * MS);
    rx(0x1CECFF00, dm1_bam, 8, 15 * MS);
    rx(0x1CEBF900, DT1, 8, 20 * MS);
    rx(0x1CEBFF00, dm1_dt1, 8, 25 * MS);
    rx(0x1CEBF900, DT2, 8, 30 * MS);
    rx(0x1CEBFF17, xdt1, 8, 32 * MS);
    rx(0x1CEBF900, DT3, 8, 40 * MS);
    const uint8_t *p;
    size_t n;
    CHECK(req_take_result(&ctx, &p, &n) == REQ_OK);
    CHECK(n == 18 && memcmp(p, VIN, 18) == 0);

    /* Broadcast request: a DM1 BAM before the VIN BAM is ignored. */
    setup();
    req_start(&ctx, 65260, 0xFF, 0);
    rx(0x1CECFF00, dm1_bam, 8, 5 * MS);
    rx(0x1CEBFF00, dm1_dt1, 8, 10 * MS);
    rx(0x1CECFF00, BAM_VIN, 8, 20 * MS);
    rx(0x1CEBFF00, DT1, 8, 70 * MS);
    rx(0x1CEBFF00, DT2, 8, 120 * MS);
    rx(0x1CEBFF00, DT3, 8, 170 * MS);
    CHECK(req_take_result(&ctx, &p, &n) == REQ_OK && n == 18 && memcmp(p, VIN, 18) == 0);

    /* Addressed request: a single frame of the same PGN from another node is not the answer. */
    setup();
    req_start(&ctx, 65253, 0x00, 0);
    rx(0x18FEE517, HOURS, 8, 10 * MS);
    CHECK(req_take_result(&ctx, NULL, NULL) == REQ_PENDING);
}

static void test_refusals(void)
{
    req_config cfg;
    req_config_default(&cfg);
    CHECK(!cfg.tx_enabled && cfg.sa == 0xF9 && cfg.whitelist_len == 2 && cfg.min_interval_ns == 60000 * MS);
    req_init(&ctx, &cfg, capture, NULL);
    nsent = 0;
    CHECK(req_start(&ctx, 65253, 0x00, 0) == REQ_ERR_TX_DISABLED);

    setup();
    CHECK(req_start(&ctx, 61444, 0x00, 0) == REQ_ERR_NOT_WHITELISTED);
    CHECK(nsent == 0);

    setup();
    CHECK(req_start(&ctx, 65253, 0x00, 0) == REQ_PENDING);
    CHECK(req_start(&ctx, 65260, 0x00, 1 * MS) == REQ_ERR_BUSY);
    rx(0x18FEE500, HOURS, 8, 20 * MS);
    req_take_result(&ctx, NULL, NULL);
    CHECK(req_start(&ctx, 65253, 0x00, 59999 * MS) == REQ_ERR_TOO_SOON);
    CHECK(nsent == 1);
    CHECK(req_start(&ctx, 65260, 0x00, 30 * MS) == REQ_PENDING); /* other PGN: own interval */
    req_on_tick(&ctx, 2000 * MS);
    req_take_result(&ctx, NULL, NULL);
    CHECK(req_start(&ctx, 65253, 0x00, 60000 * MS) == REQ_PENDING);

    setup();
    fail_send = 1;
    CHECK(req_start(&ctx, 65253, 0x00, 0) == REQ_ERR_SEND);
    fail_send = 0;
    CHECK(req_start(&ctx, 65253, 0x00, 1 * MS) == REQ_PENDING); /* failed send is not counted */
}

static void test_ids(void)
{
    CHECK(req_id_pgn(0x18EA00F9) == 59904 && req_id_da(0x18EA00F9) == 0x00 && req_id_sa(0x18EA00F9) == 0xF9);
    CHECK(req_id_pgn(0x18FEE500) == 65253 && req_id_da(0x18FEE500) == 0xFF);
    CHECK(req_id_pgn(0x0CF00400) == 61444);
    CHECK(req_make_id(6, 59904, 0xFF, 0xF9) == 0x18EAFFF9);
    CHECK(req_make_id(7, 60416, 0x00, 0xF9) == 0x1CEC00F9);
}

int main(void)
{
    test_ids();
    test_engine_hours();
    test_vin_bam();
    test_vin_rts();
    test_nack();
    test_no_response();
    test_broken_t1_t2();
    test_abort_and_sequence();
    test_foreign_sessions();
    test_refusals();
    if (failures) {
        printf("%d check(s) failed\n", failures);
        return 1;
    }
    printf("all j1939req tests passed\n");
    return 0;
}
