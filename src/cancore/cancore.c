// SPDX-License-Identifier: Apache-2.0
/* libcancore — see cancore.h. */
#include "cancore.h"

#include <string.h>

#define MS 1000000ull

typedef struct {
    bool used;
    uint32_t pgn;
    uint8_t sa;
    uint64_t last_ns;
} stream_t;

typedef struct {
    bool active;
    uint8_t sa;
    uint32_t pgn;
    uint8_t packets, next;
    uint64_t last_ns;
} bam_t;

static struct {
    core_config cfg;
    core_port_ops port;
    uint64_t now;
    bool started; /* first tick seen */

    /* bitrate detection */
    uint32_t bitrate;   /* found; 0 while detecting */
    unsigned try_idx;
    uint64_t try_since;
    unsigned valid_run;
    unsigned valid_in_window; /* valid frames since the window started */

    stream_t streams[CORE_MAX_STREAMS];
    bam_t bam[CORE_MAX_BAM];

    /* request window */
    req_ctx req;
    bool window;
    bool closing;          /* result known, waiting for the last frame to leave */
    req_result close_res;
    uint64_t close_at;
    bool had_window;
    uint64_t window_since;
    uint32_t window_pgn;
} S;

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void emit(uint8_t kind, uint32_t id, const uint8_t *data, uint8_t dlc, uint64_t t)
{
    core_msg m;
    memset(&m, 0, sizeof m);
    m.t_ns = t;
    m.can_id = id;
    m.dlc = dlc;
    m.kind = kind;
    if (data && dlc) memcpy(m.data, data, dlc > 8 ? 8 : dlc);
    S.port.emit(&m, sizeof m);
}

static void emit_event(core_bus_event ev, uint32_t param)
{
    uint8_t d[8] = {(uint8_t)ev, 0, 0, 0, 0, 0, 0, 0};
    put32(d + 4, param);
    emit(CORE_MSG_BUS_EVENT, 0, d, 8, S.now);
}

void core_config_default(core_config *c)
{
    static const uint32_t pgns[] = {61444, 65265, 65217, 65248, 65253, 65260, 65226};
    memset(c, 0, sizeof *c);
    for (unsigned i = 0; i < 7; i++) {
        c->pgns[i] = pgns[i];
        c->min_period_ms[i] = pgns[i] == 61444 ? 500 : 1000;
    }
    c->npgns = 7;
    c->filter = true;
    c->bitrates[0] = 250000;
    c->bitrates[1] = 500000;
    c->detect_window_ms = 1000;
    c->detect_frames = 10;
    c->tp_t1_ms = 750;
    c->window_max_ms = 2000;
    c->window_drain_ms = 20;
    c->window_min_interval_ms = 60000;
    req_config_default(&c->req);
}

static int req_send(void *arg, uint32_t id, const uint8_t *d, uint8_t len)
{
    (void)arg;
    return S.port.send(id, d, len);
}

static void start_try(unsigned idx)
{
    S.try_idx = idx;
    S.try_since = S.now;
    S.valid_run = 0;
    S.valid_in_window = 0;
    S.port.set_bitrate(S.cfg.bitrates[idx]);
    emit_event(CORE_EV_BITRATE_TRY, S.cfg.bitrates[idx]);
}

void core_init(const core_config *cfg, const core_port_ops *port)
{
    memset(&S, 0, sizeof S);
    S.cfg = *cfg;
    if (S.cfg.npgns > CORE_MAX_PGNS) S.cfg.npgns = CORE_MAX_PGNS;
    S.port = *port;
    req_init(&S.req, &S.cfg.req, req_send, NULL);
    S.port.set_listen_only(true);
    if (S.cfg.fixed_bitrate) {
        S.bitrate = S.cfg.fixed_bitrate;
        S.port.set_bitrate(S.bitrate);
    } else {
        start_try(0);
    }
}

static int pgn_slot(uint32_t pgn)
{
    for (unsigned i = 0; i < S.cfg.npgns; i++)
        if (S.cfg.pgns[i] == pgn) return (int)i;
    return -1;
}

/* Throttling per (PGN, source address). */
static bool throttle_pass(uint32_t pgn, uint8_t sa, uint32_t period_ms, uint64_t t)
{
    stream_t *free_s = NULL;
    for (unsigned i = 0; i < CORE_MAX_STREAMS; i++) {
        stream_t *s = &S.streams[i];
        if (s->used && s->pgn == pgn && s->sa == sa) {
            if (t - s->last_ns < (uint64_t)period_ms * MS) return false;
            s->last_ns = t;
            return true;
        }
        if (!s->used && !free_s) free_s = s;
    }
    if (free_s) *free_s = (stream_t){.used = true, .pgn = pgn, .sa = sa, .last_ns = t};
    return true; /* first frame, or table full: pass rather than lose data */
}

static void bam_incomplete(bam_t *b)
{
    uint8_t d[8] = {0};
    put32(d, b->pgn);
    d[4] = b->sa;
    emit(CORE_MSG_INCOMPLETE_TP, 0, d, 8, S.now);
    b->active = false;
}

static bam_t *bam_find(uint8_t sa)
{
    for (unsigned i = 0; i < CORE_MAX_BAM; i++)
        if (S.bam[i].active && S.bam[i].sa == sa) return &S.bam[i];
    return NULL;
}

/* Returns true when the frame belongs to a tracked BAM session (and is to be
 * emitted unthrottled). */
static bool bam_track(uint32_t id, const uint8_t *d, uint8_t len, uint64_t t)
{
    uint32_t pgn = req_id_pgn(id);
    uint8_t da = req_id_da(id), sa = req_id_sa(id);
    if (da != REQ_GLOBAL || len < 8) return false;
    if (pgn == REQ_PGN_TP_CM && d[0] == 0x20) {
        bam_t *old = bam_find(sa);
        if (old) bam_incomplete(old); /* a new announcement replaces it */
        uint32_t tpg = (uint32_t)d[5] | (uint32_t)d[6] << 8 | (uint32_t)d[7] << 16;
        if (pgn_slot(tpg) < 0) return false;
        for (unsigned i = 0; i < CORE_MAX_BAM; i++) {
            if (!S.bam[i].active) {
                S.bam[i] = (bam_t){.active = true, .sa = sa, .pgn = tpg, .packets = d[3], .next = 1, .last_ns = t};
                return true;
            }
        }
        return false;
    }
    if (pgn == REQ_PGN_TP_DT) {
        bam_t *b = bam_find(sa);
        if (!b) return false;
        if (d[0] != b->next) {
            bam_incomplete(b);
            return false;
        }
        b->last_ns = t;
        if (++b->next > b->packets) b->active = false;
        return true;
    }
    return false;
}

static void close_window(req_result r)
{
    S.port.set_listen_only(true);
    uint8_t d[8] = {0};
    put32(d, req_frames_sent(&S.req));
    d[4] = (uint8_t)r;
    emit(CORE_MSG_WINDOW_CLOSED, 0, d, 8, S.now);
    S.window = false;
}

void core_on_frame(uint32_t id, const uint8_t *d, uint8_t len, uint64_t t)
{
    S.now = t;
    if (!S.bitrate) {
        S.valid_in_window++;
        if (++S.valid_run >= S.cfg.detect_frames) {
            S.bitrate = S.cfg.bitrates[S.try_idx];
            emit_event(CORE_EV_BITRATE_FOUND, S.bitrate);
        }
        return; /* nothing is passed on before the bitrate is confirmed */
    }

    if (S.window) req_on_frame(&S.req, id, d, len, t);

    if (!S.cfg.filter) {
        emit(CORE_MSG_FRAME, id, d, len, t);
        return;
    }
    if (bam_track(id, d, len, t)) {
        emit(CORE_MSG_FRAME, id, d, len, t);
        return;
    }
    uint32_t pgn = req_id_pgn(id);
    if (S.window) {
        /* answers to our request reach the journal whole and unthrottled */
        bool to_us = req_id_da(id) == S.cfg.req.sa;
        if (pgn == S.window_pgn || ((pgn == REQ_PGN_TP_CM || pgn == REQ_PGN_TP_DT || pgn == REQ_PGN_ACK) && to_us) ||
            pgn == REQ_PGN_ACK) {
            emit(CORE_MSG_FRAME, id, d, len, t);
            return;
        }
    }
    int slot = pgn_slot(pgn);
    if (slot < 0) return;
    if (throttle_pass(pgn, req_id_sa(id), S.cfg.min_period_ms[slot], t)) emit(CORE_MSG_FRAME, id, d, len, t);
}

void core_on_bus_event(core_bus_event ev)
{
    if (!S.bitrate && ev == CORE_EV_BUS_ERROR) S.valid_run = 0;
    if (ev != CORE_EV_BUS_ERROR || S.bitrate) emit_event(ev, 0);
}

void core_on_tick(uint64_t t)
{
    S.now = t;
    if (!S.started) {
        S.started = true;
        S.try_since = t;
    }
    if (!S.bitrate && t - S.try_since >= (uint64_t)S.cfg.detect_window_ms * MS) {
        /* A window without a single valid frame means the wrong bitrate (or a
         * silent bus). A stale frame left from before the switch must not pin
         * the core to this bitrate: only frames of the current window count,
         * and the controller stops reporting errors once it is error-passive. */
        if (S.valid_in_window == 0) {
            start_try((S.try_idx + 1) % 2);
        } else {
            S.try_since = t;
            S.valid_in_window = 0;
        }
    }
    for (unsigned i = 0; i < CORE_MAX_BAM; i++)
        if (S.bam[i].active && t - S.bam[i].last_ns > (uint64_t)S.cfg.tp_t1_ms * MS) bam_incomplete(&S.bam[i]);
    if (S.window && S.closing) {
        if (t >= S.close_at) {
            S.closing = false;
            close_window(S.close_res);
        }
    } else if (S.window) {
        req_on_tick(&S.req, t);
        const uint8_t *p;
        size_t n;
        req_result r = req_take_result(&S.req, &p, &n);
        bool timeout = t - S.window_since >= (uint64_t)S.cfg.window_max_ms * MS;
        if ((r != REQ_PENDING && r != REQ_IDLE) || timeout) {
            /* Stay a transmitter a little longer: the last frame (the
             * end-of-message acknowledgement of RTS/CTS) is still in the
             * controller, and stopping the port now would drop it. */
            S.closing = true;
            S.close_res = (r != REQ_PENDING && r != REQ_IDLE) ? r : REQ_NO_RESPONSE;
            S.close_at = t + (uint64_t)S.cfg.window_drain_ms * MS;
        }
    }
}

int core_request(uint32_t pgn, uint8_t dst)
{
    if (!S.bitrate) return -1;
    if (S.window) return -2;
    if (S.had_window && S.now - S.window_since < (uint64_t)S.cfg.window_min_interval_ms * MS) return -3;
    /* refusals the library would give are checked before leaving listen-only */
    if (!S.cfg.req.tx_enabled) return -(100 + REQ_ERR_TX_DISABLED);
    {
        /* the request whitelist, not the receive filter (EEC1 is read, never requested) */
        bool wl = false;
        for (unsigned i = 0; i < S.cfg.req.whitelist_len; i++) wl |= S.cfg.req.whitelist[i] == pgn;
        if (!wl) return -(100 + REQ_ERR_NOT_WHITELISTED);
    }

    uint8_t d[8] = {0};
    put32(d, pgn);
    d[4] = dst;
    emit(CORE_MSG_WINDOW_OPEN, 0, d, 8, S.now);
    S.window = true;
    S.had_window = true;
    S.window_since = S.now;
    S.window_pgn = pgn;
    S.port.set_listen_only(false);
    int r = req_start(&S.req, pgn, dst, S.now);
    if (r != REQ_PENDING) {
        close_window((req_result)r);
        return -(100 + r);
    }
    return 0;
}

void core_shutdown(void)
{
    S.closing = false;
    if (S.window) close_window(REQ_NO_RESPONSE);
    S.port.set_listen_only(true);
}

uint32_t core_bitrate(void) { return S.bitrate; }
bool core_window_open(void) { return S.window; }
