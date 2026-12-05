// SPDX-License-Identifier: Apache-2.0
/* libj1939req — see j1939req.h. */
#include "j1939req.h"

#include <string.h>

#define CM_RTS 0x10u
#define CM_CTS 0x11u
#define CM_EOMA 0x13u
#define CM_BAM 0x20u
#define CM_ABORT 0xFFu

uint32_t req_id_pgn(uint32_t id)
{
    uint32_t dp = (id >> 24) & 0x3u; /* EDP + DP */
    uint32_t pf = (id >> 16) & 0xFFu;
    uint32_t ps = (id >> 8) & 0xFFu;
    return pf < 240u ? (dp << 16) | (pf << 8) : (dp << 16) | (pf << 8) | ps;
}

uint8_t req_id_da(uint32_t id)
{
    uint32_t pf = (id >> 16) & 0xFFu;
    return pf < 240u ? (uint8_t)((id >> 8) & 0xFFu) : REQ_GLOBAL;
}

uint8_t req_id_sa(uint32_t id) { return (uint8_t)(id & 0xFFu); }

uint32_t req_make_id(uint8_t prio, uint32_t pgn, uint8_t da, uint8_t sa)
{
    uint32_t id = ((uint32_t)(prio & 7u) << 26) | ((pgn & 0x3FFFFu) << 8) | sa;
    if (((pgn >> 8) & 0xFFu) < 240u) id = (id & ~0xFF00u) | ((uint32_t)da << 8);
    return id;
}

static uint32_t pgn_at(const uint8_t *d) { return (uint32_t)d[0] | (uint32_t)d[1] << 8 | (uint32_t)d[2] << 16; }

void req_config_default(req_config *cfg)
{
    memset(cfg, 0, sizeof *cfg);
    cfg->tx_enabled = false;
    cfg->sa = 0xF9;
    cfg->whitelist[0] = 65253; /* engine hours */
    cfg->whitelist[1] = 65260; /* VIN */
    cfg->whitelist_len = 2;
    cfg->min_interval_ns = 60ull * 1000000000ull;
}

void req_init(req_ctx *c, const req_config *cfg, req_send_fn send, void *arg)
{
    memset(c, 0, sizeof *c);
    c->cfg = *cfg;
    if (c->cfg.whitelist_len > REQ_MAX_WHITELIST) c->cfg.whitelist_len = REQ_MAX_WHITELIST;
    c->send = send;
    c->send_arg = arg;
    c->state = REQ_ST_IDLE;
    c->result = REQ_IDLE;
}

static int send_frame(req_ctx *c, uint32_t id, const uint8_t *d, uint8_t len)
{
    int r = c->send(c->send_arg, id, d, len);
    if (r == 0) c->frames_sent++;
    return r;
}

static void finish(req_ctx *c, req_result r)
{
    c->state = REQ_ST_DONE;
    c->result = r;
}

int req_start(req_ctx *c, uint32_t pgn, uint8_t dst, uint64_t now_ns)
{
    if (!c->cfg.tx_enabled) return REQ_ERR_TX_DISABLED;
    int slot = -1;
    for (unsigned i = 0; i < c->cfg.whitelist_len; i++)
        if (c->cfg.whitelist[i] == pgn) slot = (int)i;
    if (slot < 0) return REQ_ERR_NOT_WHITELISTED;
    if (c->state == REQ_ST_WAIT || c->state == REQ_ST_BAM || c->state == REQ_ST_RTS) return REQ_ERR_BUSY;
    if (c->has_last[slot] && now_ns - c->last_start_ns[slot] < c->cfg.min_interval_ns) return REQ_ERR_TOO_SOON;

    c->pgn = pgn;
    c->dst = dst;
    c->src = dst;
    c->frames_sent = 0;
    c->len = 0;
    const uint8_t d[3] = {(uint8_t)pgn, (uint8_t)(pgn >> 8), (uint8_t)(pgn >> 16)};
    if (send_frame(c, req_make_id(6, REQ_PGN_REQUEST, dst, c->cfg.sa), d, 3) != 0) {
        c->state = REQ_ST_IDLE;
        c->result = REQ_IDLE;
        return REQ_ERR_SEND;
    }
    c->has_last[slot] = true;
    c->last_start_ns[slot] = now_ns;
    c->state = REQ_ST_WAIT;
    c->result = REQ_PENDING;
    c->deadline_ns = now_ns + REQ_T_RESPONSE_NS;
    return REQ_PENDING;
}

/* Is a frame from SA an answer to our request (addressed or broadcast)? */
static bool from_target(const req_ctx *c, uint8_t sa) { return c->dst == REQ_GLOBAL || sa == c->dst; }

static void on_cm_wait(req_ctx *c, uint8_t da, uint8_t sa, const uint8_t *d, uint64_t now)
{
    if (pgn_at(d + 5) != c->pgn || !from_target(c, sa)) return;
    uint16_t size = (uint16_t)(d[1] | d[2] << 8);
    uint8_t packets = d[3];
    switch (d[0]) {
    case CM_BAM:
        if (da != REQ_GLOBAL) return;
        break;
    case CM_RTS:
        if (da != c->cfg.sa || c->dst == REQ_GLOBAL) return;
        break;
    case CM_ABORT:
        if (da == c->cfg.sa) finish(c, REQ_ABORTED);
        return;
    default:
        return;
    }
    if (size < 9 || size > REQ_MAX_PAYLOAD || packets == 0 || packets != (size + 6) / 7) {
        finish(c, REQ_SEQUENCE_ERROR);
        return;
    }
    c->src = sa;
    c->size = size;
    c->packets = packets;
    c->next_seq = 1;
    c->len = 0;
    if (d[0] == CM_BAM) {
        c->state = REQ_ST_BAM;
        c->deadline_ns = now + REQ_T1_NS;
        return;
    }
    /* RTS: clear to send all packets at once, starting with 1. */
    const uint8_t cts[8] = {CM_CTS, packets, 1, 0xFF, 0xFF, d[5], d[6], d[7]};
    if (send_frame(c, req_make_id(7, REQ_PGN_TP_CM, sa, c->cfg.sa), cts, 8) != 0) {
        finish(c, REQ_BROKEN);
        return;
    }
    c->state = REQ_ST_RTS;
    c->deadline_ns = now + REQ_T2_NS;
}

static void on_dt(req_ctx *c, const uint8_t *d, uint8_t len, uint64_t now)
{
    if (len < 8) return;
    if (d[0] != c->next_seq) {
        finish(c, REQ_SEQUENCE_ERROR);
        return;
    }
    size_t take = c->size - c->len;
    if (take > 7) take = 7;
    memcpy(c->buf + c->len, d + 1, take);
    c->len += take;
    if (c->next_seq == c->packets) {
        if (c->state == REQ_ST_RTS) {
            const uint8_t eoma[8] = {CM_EOMA, (uint8_t)c->size, (uint8_t)(c->size >> 8), c->packets, 0xFF,
                                     (uint8_t)c->pgn, (uint8_t)(c->pgn >> 8), (uint8_t)(c->pgn >> 16)};
            send_frame(c, req_make_id(7, REQ_PGN_TP_CM, c->src, c->cfg.sa), eoma, 8);
        }
        finish(c, REQ_OK);
        return;
    }
    c->next_seq++;
    c->deadline_ns = now + REQ_T1_NS;
}

void req_on_frame(req_ctx *c, uint32_t id, const uint8_t *d, uint8_t len, uint64_t now_ns)
{
    if (c->state != REQ_ST_WAIT && c->state != REQ_ST_BAM && c->state != REQ_ST_RTS) return;
    uint32_t pgn = req_id_pgn(id);
    uint8_t da = req_id_da(id), sa = req_id_sa(id);

    if (c->state == REQ_ST_WAIT) {
        if (pgn == c->pgn && from_target(c, sa) && (da == REQ_GLOBAL || da == c->cfg.sa)) {
            if (len > 8) len = 8;
            memcpy(c->buf, d, len);
            c->len = len;
            finish(c, REQ_OK);
        } else if (pgn == REQ_PGN_ACK && len == 8 && c->dst != REQ_GLOBAL && sa == c->dst && d[0] >= 1 && d[0] <= 3 &&
                   /* a broadcast request is answered or ignored, never NACKed */
                   (d[4] == c->cfg.sa || d[4] == REQ_GLOBAL) && pgn_at(d + 5) == c->pgn) {
            finish(c, REQ_NACK);
        } else if (pgn == REQ_PGN_TP_CM && len == 8) {
            on_cm_wait(c, da, sa, d, now_ns);
        }
        return;
    }

    /* Receiving a session: only frames of that session count. */
    if (sa != c->src) return;
    bool to_us = c->state == REQ_ST_BAM ? da == REQ_GLOBAL : da == c->cfg.sa;
    if (!to_us) return;
    if (pgn == REQ_PGN_TP_DT) {
        on_dt(c, d, len, now_ns);
    } else if (pgn == REQ_PGN_TP_CM && len == 8 && d[0] == CM_ABORT && pgn_at(d + 5) == c->pgn) {
        finish(c, REQ_ABORTED);
    } else if (pgn == REQ_PGN_TP_CM && len == 8 && (d[0] == CM_BAM || d[0] == CM_RTS)) {
        /* A new announcement from the same source to the same destination
         * replaces the session (J1939-21): ours stopped before its end. */
        finish(c, REQ_BROKEN);
    }
}

void req_on_tick(req_ctx *c, uint64_t now_ns)
{
    if (c->state == REQ_ST_WAIT && now_ns >= c->deadline_ns)
        finish(c, REQ_NO_RESPONSE);
    else if ((c->state == REQ_ST_BAM || c->state == REQ_ST_RTS) && now_ns >= c->deadline_ns)
        finish(c, REQ_BROKEN);
}

req_result req_take_result(req_ctx *c, const uint8_t **payload, size_t *len)
{
    req_result r = c->result;
    if (payload) *payload = NULL;
    if (len) *len = 0;
    if (c->state != REQ_ST_DONE) return r;
    if (r == REQ_OK) {
        if (payload) *payload = c->buf;
        if (len) *len = c->len;
    } else {
        c->len = 0; /* a partial message is never handed out */
    }
    c->state = REQ_ST_IDLE;
    c->result = REQ_IDLE;
    return r;
}

unsigned req_frames_sent(const req_ctx *c) { return c->frames_sent; }

const char *req_result_name(req_result r)
{
    switch (r) {
    case REQ_IDLE: return "idle";
    case REQ_PENDING: return "pending";
    case REQ_OK: return "ok";
    case REQ_NACK: return "nack";
    case REQ_NO_RESPONSE: return "no-response";
    case REQ_BROKEN: return "broken";
    case REQ_ABORTED: return "aborted";
    case REQ_SEQUENCE_ERROR: return "sequence-error";
    case REQ_ERR_TX_DISABLED: return "refused-tx-disabled";
    case REQ_ERR_NOT_WHITELISTED: return "refused-not-whitelisted";
    case REQ_ERR_TOO_SOON: return "refused-too-soon";
    case REQ_ERR_BUSY: return "refused-busy";
    case REQ_ERR_SEND: return "send-failed";
    }
    return "?";
}
