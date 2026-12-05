// SPDX-License-Identifier: Apache-2.0
/* libj1939req: one bounded J1939 request (PGN 59904) and the reception of
 * its answer — a single frame, a BAM session or an RTS/CTS session
 * (docs/test-bench.md).
 *
 * Portable C11, libc only. The library opens no sockets, reads no clocks,
 * starts no threads and allocates nothing: the caller passes every received
 * frame and the time, and a send callback for the frames it must transmit.
 * One request at a time. Transmission is off by default, limited to a
 * whitelist of PGNs and to one request of each PGN per interval; every refusal
 * happens before anything is sent.
 *
 * CAN identifiers are 29-bit values without the EFF flag. Transport frames
 * are matched by PGN, destination and source address, never by priority
 * (real ECUs send them with priority 6 or 7). */
#ifndef J1939REQ_H
#define J1939REQ_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define REQ_MAX_PAYLOAD 1785u   /* J1939-21 TP limit: 255 packets x 7 bytes */
#define REQ_MAX_WHITELIST 8u

#define REQ_T_RESPONSE_NS 1250000000ull /* request -> answer */
#define REQ_T1_NS 750000000ull          /* between data packets */
#define REQ_T2_NS 1250000000ull         /* CTS -> first data packet */

#define REQ_PGN_REQUEST 59904u /* 0xEA00 */
#define REQ_PGN_ACK 59392u     /* 0xE800, ACK/NACK */
#define REQ_PGN_TP_CM 60416u   /* 0xEC00 */
#define REQ_PGN_TP_DT 60160u   /* 0xEB00 */
#define REQ_GLOBAL 0xFFu

typedef enum {
    /* req_take_result() */
    REQ_IDLE = 0,          /* no request started */
    REQ_PENDING,           /* request in progress */
    REQ_OK,                /* answer received, payload available */
    REQ_NACK,              /* ECU refused (ACK PGN with control 1..3) */
    REQ_NO_RESPONSE,       /* nothing within REQ_T_RESPONSE_NS */
    REQ_BROKEN,            /* transport session stopped: T1 or T2 expired */
    REQ_ABORTED,           /* ECU sent a TP Connection Abort */
    REQ_SEQUENCE_ERROR,    /* data packet out of order, or bad announcement */
    /* req_start() refusals (nothing sent) */
    REQ_ERR_TX_DISABLED,
    REQ_ERR_NOT_WHITELISTED,
    REQ_ERR_TOO_SOON,
    REQ_ERR_BUSY,
    REQ_ERR_SEND           /* the send callback failed */
} req_result;

typedef int (*req_send_fn)(void *arg, uint32_t can_id, const uint8_t *data, uint8_t len);

typedef struct {
    bool tx_enabled;                        /* default false */
    uint8_t sa;                             /* own address, default 0xF9 */
    uint32_t whitelist[REQ_MAX_WHITELIST];  /* default 65253, 65260 */
    uint8_t whitelist_len;
    uint64_t min_interval_ns;               /* per PGN, default 60 s */
} req_config;

typedef enum { REQ_ST_IDLE, REQ_ST_WAIT, REQ_ST_BAM, REQ_ST_RTS, REQ_ST_DONE } req_state;

typedef struct {
    req_config cfg;
    req_send_fn send;
    void *send_arg;
    uint64_t last_start_ns[REQ_MAX_WHITELIST];
    bool has_last[REQ_MAX_WHITELIST];

    req_state state;
    req_result result;
    uint32_t pgn;          /* requested */
    uint8_t dst;           /* requested from (REQ_GLOBAL: anyone) */
    uint8_t src;           /* source of the session being received */
    uint64_t deadline_ns;
    uint16_t size;         /* announced message size */
    uint8_t packets;       /* announced packet count */
    uint8_t next_seq;
    unsigned frames_sent;  /* frames this request put on the bus */
    size_t len;
    uint8_t buf[REQ_MAX_PAYLOAD];
} req_ctx;

/* Fills the defaults listed in req_config. */
void req_config_default(req_config *cfg);

void req_init(req_ctx *c, const req_config *cfg, req_send_fn send, void *arg);

/* Starts a request of PGN from DST (REQ_GLOBAL for a broadcast request).
 * Returns REQ_PENDING, or a REQ_ERR_* refusal with nothing sent. */
int req_start(req_ctx *c, uint32_t pgn, uint8_t dst, uint64_t now_ns);

/* Every received frame, in order, with its receive time. */
void req_on_frame(req_ctx *c, uint32_t can_id, const uint8_t *data, uint8_t len, uint64_t now_ns);

/* Called periodically (every 10-50 ms) to expire timers. */
void req_on_tick(req_ctx *c, uint64_t now_ns);

/* Returns the outcome of the current request. For a final result (anything
 * but REQ_IDLE/REQ_PENDING) the context becomes idle again; with REQ_OK
 * *payload and *len point into the context and stay valid until req_start. */
req_result req_take_result(req_ctx *c, const uint8_t **payload, size_t *len);

/* Frames the last (or current) request transmitted. */
unsigned req_frames_sent(const req_ctx *c);

const char *req_result_name(req_result r);

/* J1939 identifier helpers. */
uint32_t req_id_pgn(uint32_t can_id);   /* PGN; destination removed for PDU1 */
uint8_t req_id_da(uint32_t can_id);     /* destination; REQ_GLOBAL for PDU2 */
uint8_t req_id_sa(uint32_t can_id);
uint32_t req_make_id(uint8_t prio, uint32_t pgn, uint8_t da, uint8_t sa);

#ifdef __cplusplus
}
#endif
#endif
