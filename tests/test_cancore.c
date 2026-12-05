// SPDX-License-Identifier: Apache-2.0
/* Unit tests of libcancore without a bus (docs/test-bench.md): the port is a
 * stub, time is an argument. */
#include "cancore.h"

#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                                     \
            failures++;                                                                                                \
        }                                                                                                              \
    } while (0)

#define MS 1000000ull

/* ---- stub port ---- */
static uint32_t bitrate_set[16];
static int nbitrate;
static bool listen_only;
static int listen_changes;
static core_msg out[256];
static int nout;
static uint32_t sent_id[16];
static uint8_t sent_d[16][8];
static int nsent;

static int p_bitrate(uint32_t b)
{
    if (nbitrate < 16) bitrate_set[nbitrate] = b;
    nbitrate++;
    return 0;
}
static int p_listen(bool on)
{
    listen_only = on;
    listen_changes++;
    return 0;
}
static int p_send(uint32_t id, const uint8_t *d, uint8_t len)
{
    CHECK(!listen_only); /* the core must never send while listen-only */
    if (nsent < 16) {
        sent_id[nsent] = id;
        memcpy(sent_d[nsent], d, len);
    }
    nsent++;
    return 0;
}
static void p_emit(const void *m, size_t len)
{
    CHECK(len == sizeof(core_msg) && len == 24);
    if (nout < 256) memcpy(&out[nout], m, sizeof(core_msg));
    nout++;
}
static const core_port_ops port = {p_bitrate, p_listen, p_send, p_emit};

static void reset_stub(void) { nbitrate = nout = nsent = listen_changes = 0; }

static const uint8_t ANY[8] = {1, 2, 3, 4, 5, 6, 7, 8};

static int count_kind(int kind)
{
    int n = 0;
    for (int i = 0; i < nout && i < 256; i++) n += out[i].kind == kind;
    return n;
}
static int count_frames(uint32_t id)
{
    int n = 0;
    for (int i = 0; i < nout && i < 256; i++) n += out[i].kind == CORE_MSG_FRAME && out[i].can_id == id;
    return n;
}

/* Start a core on a fixed bitrate (no detection) */
static void start_fixed(core_config *c)
{
    reset_stub();
    c->fixed_bitrate = 250000;
    core_init(c, &port);
    core_on_tick(0);
}

static void test_detection(void)
{
    core_config c;
    core_config_default(&c);
    reset_stub();
    core_init(&c, &port);
    CHECK(listen_only && nbitrate == 1 && bitrate_set[0] == 250000);
    core_on_tick(0);
    /* silent bus: the cycle goes on, 250 -> 500 -> 250 */
    core_on_tick(1000 * MS);
    CHECK(nbitrate == 2 && bitrate_set[1] == 500000);
    core_on_tick(2000 * MS);
    CHECK(nbitrate == 3 && bitrate_set[2] == 250000);
    CHECK(core_bitrate() == 0);
    /* traffic appears at 250: 9 frames are not enough, an error resets the run */
    uint64_t t = 2100 * MS;
    for (int i = 0; i < 9; i++) core_on_frame(0x0CF00400, ANY, 8, t += 10 * MS);
    core_on_bus_event(CORE_EV_BUS_ERROR);
    CHECK(core_bitrate() == 0);
    for (int i = 0; i < 10; i++) core_on_frame(0x0CF00400, ANY, 8, t += 10 * MS);
    CHECK(core_bitrate() == 250000);
    CHECK(count_frames(0x0CF00400) == 0); /* nothing passed before confirmation */
    CHECK(nsent == 0 && listen_only);
    /* found event carries the bitrate */
    bool found = false;
    for (int i = 0; i < nout; i++)
        if (out[i].kind == CORE_MSG_BUS_EVENT && out[i].data[0] == CORE_EV_BITRATE_FOUND)
            found = (out[i].data[4] | out[i].data[5] << 8 | out[i].data[6] << 16 | (uint32_t)out[i].data[7] << 24) == 250000;
    CHECK(found);

    /* one stale frame right after the switch, then nothing valid (wrong
     * bitrate, controller error-passive and silent): the core must move on
     * (found on the bench, B2) */
    reset_stub();
    core_init(&c, &port);
    core_on_tick(0);
    core_on_frame(0x0CF00400, ANY, 8, 5 * MS);
    core_on_tick(1000 * MS);
    CHECK(nbitrate == 1); /* this window had a frame: stay one more window */
    core_on_tick(2000 * MS);
    CHECK(nbitrate == 2 && bitrate_set[1] == 500000);

    /* a 500 kbit/s bus: found on the second try */
    reset_stub();
    core_init(&c, &port);
    core_on_tick(0);
    core_on_tick(1000 * MS);
    t = 1000 * MS;
    for (int i = 0; i < 10; i++) core_on_frame(0x18FEF100, ANY, 8, t += 5 * MS);
    CHECK(core_bitrate() == 500000);
}

static void test_filter_and_throttle(void)
{
    core_config c;
    core_config_default(&c);
    start_fixed(&c);
    /* EEC1 every 10 ms for 2 s: one every 500 ms passes */
    uint64_t t = 0;
    for (int i = 0; i < 200; i++) core_on_frame(0x0CF00400, ANY, 8, t += 10 * MS);
    CHECK(count_frames(0x0CF00400) == 4);
    /* CCVS every 100 ms for 2 s: one per second */
    for (int i = 0; i < 20; i++) core_on_frame(0x18FEF100, ANY, 8, t += 100 * MS);
    CHECK(count_frames(0x18FEF100) == 2);
    /* the same PGN from another source has its own slot */
    core_on_frame(0x18FEF117, ANY, 8, t += 1 * MS);
    CHECK(count_frames(0x18FEF117) == 1);
    /* not whitelisted: EEC2, ETC2 */
    core_on_frame(0x0CF00300, ANY, 8, t += 1 * MS);
    core_on_frame(0x18F00500, ANY, 8, t += 1 * MS);
    CHECK(count_frames(0x0CF00300) == 0 && count_frames(0x18F00500) == 0);

    /* filter off (test B6): every frame */
    core_config_default(&c);
    c.filter = false;
    start_fixed(&c);
    for (int i = 0; i < 50; i++) core_on_frame(0x0CF00300, ANY, 8, (uint64_t)i * MS);
    CHECK(count_frames(0x0CF00300) == 50);
}

static void test_bam_tracking(void)
{
    core_config c;
    core_config_default(&c);
    start_fixed(&c);
    const uint8_t dm1_cm[8] = {0x20, 0x0E, 0x00, 0x02, 0xFF, 0xCA, 0xFE, 0x00};
    const uint8_t dt1[8] = {0x01, 0x04, 0xFF, 0x64, 0x00, 0x01, 0x01, 0x6E};
    const uint8_t dt2[8] = {0x02, 0x00, 0x00, 0x01, 0xBE, 0x00, 0x02, 0x01};
    /* two complete DM1 sessions 1 s apart: all frames pass, unthrottled */
    uint64_t t = 0;
    for (int s = 0; s < 2; s++) {
        core_on_frame(0x1CECFF00, dm1_cm, 8, t += 1000 * MS);
        core_on_frame(0x1CEBFF00, dt1, 8, t += 50 * MS);
        core_on_frame(0x1CEBFF00, dt2, 8, t += 50 * MS);
        core_on_tick(t);
    }
    CHECK(count_frames(0x1CECFF00) == 2 && count_frames(0x1CEBFF00) == 4);
    CHECK(count_kind(CORE_MSG_INCOMPLETE_TP) == 0);
    /* broken after packet 1: reported after T1 */
    core_on_frame(0x1CECFF00, dm1_cm, 8, t += 1000 * MS);
    core_on_frame(0x1CEBFF00, dt1, 8, t += 50 * MS);
    core_on_tick(t + 700 * MS);
    CHECK(count_kind(CORE_MSG_INCOMPLETE_TP) == 0);
    core_on_tick(t + 760 * MS);
    CHECK(count_kind(CORE_MSG_INCOMPLETE_TP) == 1);
    for (int i = 0; i < nout; i++)
        if (out[i].kind == CORE_MSG_INCOMPLETE_TP)
            CHECK((out[i].data[0] | out[i].data[1] << 8 | out[i].data[2] << 16) == 65226 && out[i].data[4] == 0x00);
    /* a BAM of a PGN outside the whitelist is ignored entirely */
    const uint8_t other_cm[8] = {0x20, 0x0E, 0x00, 0x02, 0xFF, 0x00, 0xFE, 0x00}; /* 65024 */
    int before = count_frames(0x1CEBFF00);
    core_on_frame(0x1CECFF00, other_cm, 8, t += 2000 * MS);
    core_on_frame(0x1CEBFF00, dt1, 8, t += 50 * MS);
    CHECK(count_frames(0x1CEBFF00) == before);
    /* sequence gap -> incomplete */
    core_on_frame(0x1CECFF00, dm1_cm, 8, t += 1000 * MS);
    core_on_frame(0x1CEBFF00, dt2, 8, t += 50 * MS);
    CHECK(count_kind(CORE_MSG_INCOMPLETE_TP) == 2);
    CHECK(nsent == 0);
}

static void test_window(void)
{
    core_config c;
    core_config_default(&c);
    c.req.tx_enabled = true;
    start_fixed(&c);
    uint64_t t = 10 * MS;
    core_on_tick(t);
    int changes0 = listen_changes;
    CHECK(core_request(65253, 0x00) == 0);
    CHECK(!listen_only && core_window_open());
    CHECK(nsent == 1 && sent_id[0] == 0x18EA00F9 && sent_d[0][0] == 0xE5 && sent_d[0][1] == 0xFE);
    CHECK(count_kind(CORE_MSG_WINDOW_OPEN) == 1);
    const uint8_t hours[8] = {0x81, 0xC4, 0x03, 0x00, 0xFF, 0xFF, 0xFF, 0xFF};
    core_on_frame(0x18FEE500, hours, 8, t += 5 * MS);
    core_on_tick(t += 10 * MS);
    CHECK(!listen_only && core_window_open()); /* the last frame gets 20 ms to leave */
    core_on_tick(t += 20 * MS);
    CHECK(listen_only && !core_window_open() && listen_changes == changes0 + 2);
    CHECK(count_kind(CORE_MSG_WINDOW_CLOSED) == 1 && count_frames(0x18FEE500) == 1);
    for (int i = 0; i < nout; i++)
        if (out[i].kind == CORE_MSG_WINDOW_CLOSED) CHECK(out[i].data[0] == 1 && out[i].data[4] == REQ_OK);
    /* a second window within 60 s is refused without leaving listen-only */
    CHECK(core_request(65260, 0x00) == -3 && listen_only && nsent == 1);
    /* after 60 s: VIN by RTS/CTS through the window, 3 frames */
    t += 60000 * MS;
    core_on_tick(t);
    CHECK(core_request(65260, 0x00) == 0);
    const uint8_t rts[8] = {0x10, 0x12, 0x00, 0x03, 0xFF, 0xEC, 0xFE, 0x00};
    const uint8_t d1[8] = {0x01, 'T', 'E', 'S', 'T', 'V', 'I', 'N'};
    const uint8_t d2[8] = {0x02, '0', '1', '2', '3', '4', '5', '6'};
    const uint8_t d3[8] = {0x03, '7', '8', '9', '*', 0xFF, 0xFF, 0xFF};
    core_on_frame(0x1CECF900, rts, 8, t += 10 * MS);
    core_on_frame(0x1CEBF900, d1, 8, t += 10 * MS);
    core_on_frame(0x1CEBF900, d2, 8, t += 10 * MS);
    core_on_frame(0x1CEBF900, d3, 8, t += 10 * MS);
    core_on_tick(t += 10 * MS);
    CHECK(nsent == 4 && !listen_only); /* EndOfMsgAck written, port still normal */
    core_on_tick(t += 20 * MS);
    CHECK(nsent == 4 && listen_only && !core_window_open());
    CHECK(count_frames(0x1CECF900) == 1 && count_frames(0x1CEBF900) == 3); /* answer journaled whole */
    int closed = 0;
    for (int i = 0; i < nout; i++)
        if (out[i].kind == CORE_MSG_WINDOW_CLOSED && ++closed == 2) CHECK(out[i].data[0] == 3 && out[i].data[4] == REQ_OK);
    /* no answer: listen-only again within 2 s */
    t += 60000 * MS;
    core_on_tick(t);
    CHECK(core_request(65253, 0x00) == 0);
    core_on_tick(t + 1249 * MS);
    CHECK(core_window_open());
    core_on_tick(t + 1250 * MS);
    core_on_tick(t + 1270 * MS);
    CHECK(listen_only && !core_window_open());
}

static void test_refusals(void)
{
    core_config c;
    core_config_default(&c); /* tx disabled by default */
    start_fixed(&c);
    core_on_tick(10 * MS);
    CHECK(core_request(65253, 0) == -(100 + REQ_ERR_TX_DISABLED));
    c.req.tx_enabled = true;
    start_fixed(&c);
    core_on_tick(10 * MS);
    CHECK(core_request(61444, 0) == -(100 + REQ_ERR_NOT_WHITELISTED));
    CHECK(nsent == 0 && listen_only && count_kind(CORE_MSG_WINDOW_OPEN) == 0);
    /* before the bitrate is known */
    c.fixed_bitrate = 0;
    reset_stub();
    core_init(&c, &port);
    CHECK(core_request(65253, 0) == -1 && nsent == 0);
}

int main(void)
{
    CHECK(sizeof(core_msg) == 24);
    test_detection();
    test_filter_and_throttle();
    test_bam_tracking();
    test_window();
    test_refusals();
    if (failures) {
        printf("%d check(s) failed\n", failures);
        return 1;
    }
    printf("all cancore tests passed\n");
    return 0;
}
