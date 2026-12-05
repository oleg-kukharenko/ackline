// SPDX-License-Identifier: Apache-2.0
/* libcancore: the bus-reading core of the camera agent (docs/test-bench.md).
 *
 * Portable C11, libc only; includes libj1939req unchanged. No sockets,
 * threads, files or clocks, no allocation after core_init: the host process
 * (can-host on the bench, the camera vendor's process in the product) feeds
 * frames, bus events and time, and supplies the port operations.
 *
 *  - bitrate detection without transmitting: listen-only, 250 kbit/s, then
 *    500 kbit/s after a window without valid frames; found after N valid
 *    frames in a row; while the bus is silent the cycle continues;
 *  - filter: PGN whitelist (default: the seven PGNs of section 6.1);
 *  - throttling: minimum output period per PGN and source address (default
 *    1 s, EEC1 500 ms);
 *  - multi-packet without transmitting: BAM sessions whose PGN is in the
 *    whitelist pass unthrottled (the client assembles them); packet count and
 *    T1 are checked, an incomplete session is reported with its PGN;
 *  - request window: leave listen-only, run one libj1939req request, return
 *    to listen-only on the result (plus 20 ms for the last frame to leave) or
 *    after 2 s; at most one window per 60 s.
 *
 * Output: 24-byte messages (struct core_msg) through port->emit. */
#ifndef CANCORE_H
#define CANCORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "j1939req.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CORE_MAX_PGNS 16u
#define CORE_MAX_STREAMS 64u /* (PGN, source) pairs tracked for throttling */
#define CORE_MAX_BAM 8u      /* concurrent BAM sessions tracked */

enum core_kind {
    CORE_MSG_FRAME = 0,
    CORE_MSG_BUS_EVENT = 1,      /* data[0] = core_bus_event; for BITRATE data[4..7] = bit/s */
    CORE_MSG_WINDOW_OPEN = 2,    /* data[0..3] = PGN, data[4] = destination */
    CORE_MSG_WINDOW_CLOSED = 3,  /* data[0..3] = frames sent, data[4] = req_result */
    CORE_MSG_QUEUE_LOSS = 4,     /* emitted by the host, not the core */
    CORE_MSG_INCOMPLETE_TP = 5,  /* data[0..3] = PGN, data[4] = source */
};

typedef enum {
    CORE_EV_BITRATE_FOUND = 1,
    CORE_EV_BITRATE_TRY = 2,     /* data[4..7] = bit/s being tried */
    CORE_EV_ERROR_WARNING = 3,
    CORE_EV_ERROR_PASSIVE = 4,
    CORE_EV_BUS_OFF = 5,
    CORE_EV_ERROR_ACTIVE = 6,    /* back to normal */
    CORE_EV_BUS_ERROR = 7,       /* a bus error frame (wrong bitrate, noise) */
    CORE_EV_RX_OVERFLOW = 8,
} core_bus_event;

/* 24 bytes, little-endian on the bench (the host copies it as is). */
typedef struct {
    uint64_t t_ns;   /* time given to core_on_frame/core_on_tick; the host converts */
    uint32_t can_id; /* 29-bit identifier, no flags */
    uint8_t dlc;
    uint8_t kind;    /* enum core_kind */
    uint16_t reserved;
    uint8_t data[8];
} core_msg;

typedef struct {
    int (*set_bitrate)(uint32_t bps);
    int (*set_listen_only)(bool on);
    int (*send)(uint32_t can_id, const uint8_t *data, uint8_t len);
    void (*emit)(const void *msg, size_t len);
} core_port_ops;

typedef struct {
    uint32_t pgns[CORE_MAX_PGNS];           /* whitelist */
    uint32_t min_period_ms[CORE_MAX_PGNS];  /* per entry of pgns */
    uint8_t npgns;
    bool filter;                            /* false: every frame, no throttling (test B6) */
    uint32_t bitrates[2];                   /* tried in order */
    uint32_t detect_window_ms;              /* default 1000 */
    uint8_t detect_frames;                  /* valid frames in a row, default 10 */
    uint32_t fixed_bitrate;                 /* non-zero: no detection */
    uint32_t tp_t1_ms;                      /* default 750 */
    uint32_t window_max_ms;                 /* default 2000 */
    uint32_t window_drain_ms;               /* stay in normal mode this long after the result, default 20 */
    uint32_t window_min_interval_ms;        /* default 60000 */
    req_config req;                         /* libj1939req settings (tx_enabled etc.) */
} core_config;

void core_config_default(core_config *cfg);

void core_init(const core_config *cfg, const core_port_ops *port);
void core_on_frame(uint32_t can_id, const uint8_t *data, uint8_t len, uint64_t t_mono_ns);
void core_on_bus_event(core_bus_event ev);
void core_on_tick(uint64_t t_mono_ns);

/* Opens a request window. Returns 0, or a negative refusal (nothing sent):
 * -1 bitrate not found yet, -2 a window is open, -3 less than
 * window_min_interval_ms since the last window, or -(100 + req_result) when
 * libj1939req refuses (disabled, not whitelisted, too soon). */
int core_request(uint32_t pgn, uint8_t dst);
void core_shutdown(void);

/* State for the host and tests. */
uint32_t core_bitrate(void); /* 0 while detecting */
bool core_window_open(void);

#ifdef __cplusplus
}
#endif
#endif
