// SPDX-License-Identifier: Apache-2.0
/* ecu-sim: J1939 engine ECU simulator for the CAN bench (docs/test-bench.md).
 * Runs on the Raspberry Pi on the J1939 bus's second controller in normal
 * mode, address 0x00. Built on the Pi itself:
 *
 *   gcc -std=c11 -O2 -Wall -Wextra -o ecu-sim ecu_sim.c
 *   ecu-sim --if modb [--ctl /run/ackline-sim/ecu-sim.ctl]
 *
 * Answers requests (PGN 59904):
 *   65253 engine hours      single frame 18FEE500 81 C4 03 00 FF FF FF FF (12 345.65 h)
 *   65260 VIN               BAM on a broadcast request, RTS/CTS on an addressed one
 *   65248 distance (VD)     the last VD seen on the bus (the generator sends it), else 123 456 km
 *   65217 distance (VDHR)   the same total in 5 m units
 *   other PGN               NACK (PGN 59392) when addressed, silence when broadcast
 * Sends DM1 (PGN 65226) once a second: three codes through BAM (14 bytes,
 * 2 packets), or one code in a single frame after "dm1 short".
 * Only one BAM at a time from this address; an RTS/CTS session runs in
 * parallel with it. Control FIFO commands (one per line, each logged):
 *   mute | unmute | vin break N | vin slow MS | vin abort |
 *   dm1 short | dm1 long | dm1 break | dm1 off | dm1 on |
 *   hours run (+0.05 h per 180 s of running engine) | hours fixed (12 345.65 h) |
 *   std on | std off (the periodic messages below)
 * Periodic standard messages (absent from bus-gen), values
 * following EEC1 and CCVS read from the bus: LFE 65266 (100 ms), LFC 65257,
 * IO 65244, VDHR 65217 (1 s) from 0x00; TCO1 65132 (50 ms) and TD 65254
 * (1 s) from the tachograph, 0xEE.
 * Log: one line per event on stdout, "<epoch ms> <text>". */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/can.h>
#include <linux/can/raw.h>
#include <net/if.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SA 0x00
#define PGN_REQUEST 59904u
#define PGN_ACK 59392u
#define PGN_TP_CM 60416u
#define PGN_TP_DT 60160u
#define PGN_HOURS 65253u
#define PGN_VIN 65260u
#define PGN_DM1 65226u
#define PGN_VD 65248u   /* vehicle distance: trip, total; 0.125 km/bit */
#define PGN_VDHR 65217u /* high-resolution distance: total, trip; 5 m/bit */
#define PGN_EEC1 61444u
#define PGN_CCVS 65265u

static int fd = -1;
static volatile sig_atomic_t stop;

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void logf_(const char *fmt, ...)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    printf("%lld ", (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
}

static uint32_t make_id(unsigned prio, uint32_t pgn, uint8_t da, uint8_t sa)
{
    uint32_t id = ((uint32_t)prio << 26) | (pgn << 8) | sa;
    if (((pgn >> 8) & 0xFF) < 240) id = (id & ~0xFF00u) | ((uint32_t)da << 8);
    return id;
}

static void tx(uint32_t id, const uint8_t *d, uint8_t len)
{
    struct can_frame f;
    memset(&f, 0, sizeof f);
    f.can_id = id | CAN_EFF_FLAG;
    f.can_dlc = len;
    memcpy(f.data, d, len);
    if (write(fd, &f, sizeof f) != (ssize_t)sizeof f) logf_("tx %08X failed: %s", id, strerror(errno));
}

/* ---- message contents ---- */
static const uint8_t HOURS[8] = {0x81, 0xC4, 0x03, 0x00, 0xFF, 0xFF, 0xFF, 0xFF};

/* Engine hours: 12 345.65 h (raw 246913, 0.05 h/bit) unless "hours run",
 * then +1 bit per 180 s of running engine (EEC1 speed > 0 seen on the bus). */
static uint32_t hours_raw = 246913;
static bool hours_run;
static uint64_t running_ms_acc, last_eec1_ms;

/* Distance: the last VD the bus itself carried (the generator sends it), so
 * that the answer agrees with the broadcast; until one is seen, our own. */
static bool vd_seen;
static uint8_t vd_last[8];
static uint32_t own_total_8th_km = 8 * 123456; /* 123 456 km */

static void send_hours(void)
{
    uint8_t d[8] = {(uint8_t)hours_raw, (uint8_t)(hours_raw >> 8), (uint8_t)(hours_raw >> 16),
                    (uint8_t)(hours_raw >> 24), 0xFF, 0xFF, 0xFF, 0xFF};
    tx(make_id(6, PGN_HOURS, 0xFF, SA), d, 8);
}

static uint32_t total_8th_km(void)
{
    if (vd_seen) return vd_last[4] | vd_last[5] << 8 | vd_last[6] << 16 | (uint32_t)vd_last[7] << 24;
    return own_total_8th_km;
}

static void send_vd(void)
{
    uint8_t d[8];
    if (vd_seen) {
        memcpy(d, vd_last, 8);
    } else {
        uint32_t t = own_total_8th_km;
        const uint8_t own[8] = {0xFF, 0xFF, 0xFF, 0xFF, (uint8_t)t, (uint8_t)(t >> 8), (uint8_t)(t >> 16), (uint8_t)(t >> 24)};
        memcpy(d, own, 8);
    }
    tx(make_id(6, PGN_VD, 0xFF, SA), d, 8);
}

static void send_vdhr(void)
{
    uint32_t m5 = total_8th_km() * 25; /* 0.125 km = 125 m = 25 x 5 m */
    uint8_t d[8] = {(uint8_t)m5, (uint8_t)(m5 >> 8), (uint8_t)(m5 >> 16), (uint8_t)(m5 >> 24), 0xFF, 0xFF, 0xFF, 0xFF};
    tx(make_id(6, PGN_VDHR, 0xFF, SA), d, 8);
}

/* ---- standard periodic messages bus-gen does not send ----
 * Values follow what the generator puts on the bus: engine speed (EEC1) and
 * wheel-based speed (CCVS) are read back from the bus. */
#define SA_TACHO 0xEE
static uint16_t rpm_8;     /* EEC1 engine speed, 0.125 rpm/bit */
static uint16_t speed_256; /* CCVS wheel-based speed, 1/256 km/h/bit */
static bool std_on = true;
static double fuel_total_l = 245678.0; /* LFC total fuel used */
static double idle_fuel_l = 3456.0, idle_hours = 1234.5;

static void put32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/* Fuel rate, L/h: idle about 2.5 L/h, rising with engine speed. */
static double fuel_rate_lph(void)
{
    double rpm = rpm_8 / 8.0;
    if (rpm < 1) return 0;
    double r = 2.5 + (rpm - 600) * 0.025;
    return r < 2.5 ? 2.5 : r;
}

static void send_lfe(void) /* 65266, 100 ms */
{
    double rate = fuel_rate_lph(), kmh = speed_256 / 256.0;
    uint16_t r = (uint16_t)(rate / 0.05);                          /* 0.05 L/h/bit */
    uint16_t eco = rate > 0.1 && kmh > 1 ? (uint16_t)(kmh / rate * 512) : 0xFFFF; /* 1/512 km/L */
    uint8_t throttle = rpm_8 ? (uint8_t)((rpm_8 / 8.0 > 700 ? 30 : 0) / 0.4) : 0; /* 0.4 %/bit */
    uint8_t d[8] = {(uint8_t)r, (uint8_t)(r >> 8), (uint8_t)eco, (uint8_t)(eco >> 8), 0xFF, 0xFF, throttle, 0xFF};
    tx(make_id(6, 65266, 0xFF, SA), d, 8);
}

static void send_lfc(void) /* 65257, 1 s: trip fuel, total fuel; 0.5 L/bit */
{
    uint8_t d[8];
    put32le(d, 0xFFFFFFFF);
    put32le(d + 4, (uint32_t)(fuel_total_l / 0.5));
    tx(make_id(6, 65257, 0xFF, SA), d, 8);
}

static void send_io(void) /* 65244, 1 s: idle fuel 0.5 L/bit, idle hours 0.05 h/bit */
{
    uint8_t d[8];
    put32le(d, (uint32_t)(idle_fuel_l / 0.5));
    put32le(d + 4, (uint32_t)(idle_hours / 0.05));
    tx(make_id(6, 65244, 0xFF, SA), d, 8);
}

static void send_tco1(void) /* 65132, 50 ms, from the tachograph */
{
    uint16_t v = speed_256;
    uint8_t moving = v > 256 ? 1 : 0; /* > 1 km/h */
    /* byte 1: driver 1 working state 3 bits (2 = driving when moving, 0 = rest)
     * byte 2: vehicle motion bits 1-2; bytes 7-8: tachograph vehicle speed */
    uint8_t d[8] = {(uint8_t)(moving ? 0x02 : 0x00), (uint8_t)(0xFC | moving), 0xFF, 0xFF, 0xFF, 0xFF, (uint8_t)v, (uint8_t)(v >> 8)};
    tx(make_id(3, 65132, 0xFF, SA_TACHO), d, 8);
}

static void send_td(void) /* 65254, 1 s: date and time, UTC */
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    gmtime_r(&ts.tv_sec, &tm);
    uint8_t d[8] = {(uint8_t)(tm.tm_sec * 4), (uint8_t)tm.tm_min, (uint8_t)tm.tm_hour, (uint8_t)(tm.tm_mon + 1),
                    (uint8_t)(tm.tm_mday * 4), (uint8_t)(tm.tm_year + 1900 - 1985), 125, 125};
    tx(make_id(6, 65254, 0xFF, SA_TACHO), d, 8);
}

/* Called every loop: integrates fuel and idle time, sends what is due. */
static void std_tick(uint64_t now)
{
    static uint64_t next_50, next_100, next_1000, last;
    if (!last) last = now;
    double dt_h = (now - last) / 3600000.0;
    last = now;
    double rate = fuel_rate_lph();
    fuel_total_l += rate * dt_h;
    if (rpm_8 && speed_256 < 256) {
        idle_fuel_l += rate * dt_h;
        idle_hours += dt_h;
    }
    if (!std_on) return;
    if (now >= next_50) {
        next_50 = now + 50;
        send_tco1();
    }
    if (now >= next_100) {
        next_100 = now + 100;
        send_lfe();
    }
    if (now >= next_1000) {
        next_1000 = now + 1000;
        send_lfc();
        send_io();
        send_vdhr();
        send_td();
    }
}
static const uint8_t VIN[18] = "TESTVIN0123456789*"; /* 17 + '*', no NUL kept */
/* lamps (amber on), then SPN 100 FMI 1, SPN 110 FMI 0, SPN 190 FMI 2, OC 1 */
static const uint8_t DM1_LONG[14] = {0x04, 0xFF, 0x64, 0x00, 0x01, 0x01, 0x6E, 0x00,
                                     0x00, 0x01, 0xBE, 0x00, 0x02, 0x01};
static const uint8_t DM1_SHORT[8] = {0x04, 0xFF, 0x64, 0x00, 0x01, 0x01, 0xFF, 0xFF};

/* ---- behaviour switches (FIFO) ---- */
static bool muted, dm1_on = true, dm1_long = true;
static int vin_break_after;  /* >0: next VIN session stops after this packet */
static int vin_gap_ms = 100; /* gap between data packets */
static bool vin_abort_next, dm1_break_next;

/* ---- one BAM sender ---- */
typedef struct {
    bool active;
    uint32_t pgn;
    uint8_t data[1785];
    int size, packets, next;
    uint64_t due;
    int break_after;
    int gap;
} bam_t;
static bam_t bam;
static bam_t bam_queue[4];
static int bam_queued;

static void bam_begin(uint32_t pgn, const uint8_t *d, int size, int gap, int break_after)
{
    bam_t b = {.active = true, .pgn = pgn, .size = size, .packets = (size + 6) / 7, .next = 1, .gap = gap,
               .break_after = break_after};
    memcpy(b.data, d, (size_t)size);
    if (bam.active) {
        if (bam_queued < 4) bam_queue[bam_queued++] = b;
        return;
    }
    bam = b;
    const uint8_t cm[8] = {0x20, (uint8_t)size, (uint8_t)(size >> 8), (uint8_t)bam.packets, 0xFF,
                           (uint8_t)pgn, (uint8_t)(pgn >> 8), (uint8_t)(pgn >> 16)};
    tx(make_id(7, PGN_TP_CM, 0xFF, SA), cm, 8);
    bam.due = mono_ms() + (uint64_t)gap;
}

static void send_dt(uint32_t id, const uint8_t *data, int size, int seq)
{
    uint8_t d[8];
    memset(d, 0xFF, 8);
    d[0] = (uint8_t)seq;
    int off = (seq - 1) * 7;
    int n = size - off < 7 ? size - off : 7;
    memcpy(d + 1, data + off, (size_t)n);
    tx(id, d, 8);
}

static void bam_tick(uint64_t now)
{
    if (!bam.active || now < bam.due) return;
    send_dt(make_id(7, PGN_TP_DT, 0xFF, SA), bam.data, bam.size, bam.next);
    if (bam.break_after && bam.next == bam.break_after) {
        logf_("BAM pgn %u broken after packet %d", bam.pgn, bam.next);
        bam.active = false;
    } else if (++bam.next > bam.packets) {
        bam.active = false;
    } else {
        bam.due = now + (uint64_t)bam.gap;
    }
    if (!bam.active && bam_queued) {
        bam_t b = bam_queue[0];
        memmove(bam_queue, bam_queue + 1, sizeof bam_queue[0] * (size_t)--bam_queued);
        bam_begin(b.pgn, b.data, b.size, b.gap, b.break_after);
    }
}

/* ---- one RTS/CTS sender (to one requester) ---- */
typedef struct {
    enum { RTS_IDLE, RTS_WAIT_CTS, RTS_SENDING, RTS_WAIT_EOMA } st;
    uint8_t da;
    int size, packets, next, last_allowed;
    uint64_t due, deadline;
    int break_after;
    bool abort_after_first;
    int gap;
} rts_t;
static rts_t rts;

static void rts_begin(uint8_t da)
{
    if (rts.st != RTS_IDLE) {
        logf_("VIN request from 0x%02X while a session runs: ignored", da);
        return;
    }
    rts = (rts_t){.st = RTS_WAIT_CTS, .da = da, .size = 18, .packets = 3, .gap = vin_gap_ms,
                  .break_after = vin_break_after, .abort_after_first = vin_abort_next};
    vin_break_after = 0;
    vin_abort_next = false;
    const uint8_t cm[8] = {0x10, 18, 0, 3, 0xFF, 0xEC, 0xFE, 0x00};
    tx(make_id(7, PGN_TP_CM, da, SA), cm, 8);
    rts.deadline = mono_ms() + 1250; /* T3: wait for CTS */
}

static void rts_abort(uint8_t reason, const char *why)
{
    const uint8_t cm[8] = {0xFF, reason, 0xFF, 0xFF, 0xFF, 0xEC, 0xFE, 0x00};
    tx(make_id(7, PGN_TP_CM, rts.da, SA), cm, 8);
    logf_("RTS/CTS to 0x%02X aborted: %s", rts.da, why);
    rts.st = RTS_IDLE;
}

static void rts_tick(uint64_t now)
{
    if (rts.st == RTS_SENDING && now >= rts.due) {
        send_dt(make_id(7, PGN_TP_DT, rts.da, SA), VIN, rts.size, rts.next);
        if (rts.abort_after_first) {
            rts_abort(0x03, "vin abort");
            return;
        }
        if (rts.break_after && rts.next == rts.break_after) {
            logf_("RTS/CTS to 0x%02X broken after packet %d", rts.da, rts.next);
            rts.st = RTS_IDLE;
            return;
        }
        if (rts.next == rts.packets) {
            rts.st = RTS_WAIT_EOMA;
            rts.deadline = now + 1250;
        } else if (rts.next == rts.last_allowed) {
            rts.st = RTS_WAIT_CTS;
            rts.deadline = now + 1250;
        }
        rts.next++;
        rts.due = now + (uint64_t)rts.gap;
    } else if ((rts.st == RTS_WAIT_CTS || rts.st == RTS_WAIT_EOMA) && now >= rts.deadline) {
        logf_("RTS/CTS to 0x%02X: no %s, dropped", rts.da, rts.st == RTS_WAIT_CTS ? "CTS" : "EndOfMsgAck");
        rts.st = RTS_IDLE;
    }
}

static void on_cm_to_us(uint8_t from, const uint8_t *d)
{
    uint32_t pgn = d[5] | d[6] << 8 | (uint32_t)d[7] << 16;
    if (pgn != PGN_VIN || from != rts.da) return;
    if (d[0] == 0x11 && rts.st == RTS_WAIT_CTS) { /* CTS */
        if (d[1] == 0) {                            /* hold */
            rts.deadline = mono_ms() + 1250;
            return;
        }
        rts.next = d[2];
        rts.last_allowed = d[2] + d[1] - 1;
        rts.st = RTS_SENDING;
        rts.due = mono_ms() + 5;
    } else if (d[0] == 0x13 && rts.st == RTS_WAIT_EOMA) {
        logf_("VIN to 0x%02X by RTS/CTS acknowledged", from);
        rts.st = RTS_IDLE;
    } else if (d[0] == 0xFF) {
        logf_("RTS/CTS aborted by 0x%02X (reason %u)", from, d[1]);
        rts.st = RTS_IDLE;
    }
}

static void on_request(uint8_t from, uint8_t da, const uint8_t *d)
{
    uint32_t pgn = d[0] | d[1] << 8 | (uint32_t)d[2] << 16;
    bool global = da == 0xFF;
    if (muted) {
        logf_("request %u from 0x%02X%s: muted", pgn, from, global ? " (broadcast)" : "");
        return;
    }
    logf_("request %u from 0x%02X%s", pgn, from, global ? " (broadcast)" : "");
    if (pgn == PGN_HOURS) {
        if (hours_run) send_hours();
        else tx(make_id(6, PGN_HOURS, 0xFF, SA), HOURS, 8);
    } else if (pgn == PGN_VD) {
        send_vd();
    } else if (pgn == PGN_VDHR) {
        send_vdhr();
    } else if (pgn == PGN_VIN && global) {
        bam_begin(PGN_VIN, VIN, 18, vin_gap_ms, vin_break_after);
        vin_break_after = 0;
    } else if (pgn == PGN_VIN) {
        rts_begin(from);
    } else if (!global) {
        const uint8_t nack[8] = {0x01, 0xFF, 0xFF, 0xFF, from, d[0], d[1], d[2]};
        tx(make_id(6, PGN_ACK, 0xFF, SA), nack, 8);
    }
}

static void on_ctl(char *line)
{
    int n;
    logf_("ctl: %s", line);
    if (!strcmp(line, "mute")) muted = true;
    else if (!strcmp(line, "unmute")) muted = false;
    else if (sscanf(line, "vin break %d", &n) == 1) vin_break_after = n;
    else if (sscanf(line, "vin slow %d", &n) == 1) vin_gap_ms = n;
    else if (!strcmp(line, "vin abort")) vin_abort_next = true;
    else if (!strcmp(line, "dm1 short")) dm1_long = false;
    else if (!strcmp(line, "dm1 long")) dm1_long = true;
    else if (!strcmp(line, "dm1 break")) dm1_break_next = true;
    else if (!strcmp(line, "dm1 off")) dm1_on = false;
    else if (!strcmp(line, "dm1 on")) dm1_on = true;
    else if (!strcmp(line, "std on")) std_on = true;
    else if (!strcmp(line, "std off")) std_on = false;
    else if (!strcmp(line, "hours run")) hours_run = true;
    else if (!strcmp(line, "hours fixed")) {
        hours_run = false;
        hours_raw = 246913;
    }
    else logf_("ctl: unknown command");
}

static void on_signal(int s) { (void)s; stop = 1; }

int main(int argc, char **argv)
{
    const char *ifname = NULL, *ctl = "/run/ackline-sim/ecu-sim.ctl";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--if") && i + 1 < argc) ifname = argv[++i];
        else if (!strcmp(argv[i], "--ctl") && i + 1 < argc) ctl = argv[++i];
        else {
            fprintf(stderr, "usage: ecu-sim --if IFACE [--ctl FIFO]\n");
            return 2;
        }
    }
    if (!ifname) {
        fprintf(stderr, "usage: ecu-sim --if IFACE [--ctl FIFO]\n");
        return 2;
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);

    fd = socket(PF_CAN, SOCK_RAW, CAN_RAW);
    struct ifreq ifr;
    memset(&ifr, 0, sizeof ifr);
    snprintf(ifr.ifr_name, sizeof ifr.ifr_name, "%s", ifname);
    if (fd < 0 || ioctl(fd, SIOCGIFINDEX, &ifr) < 0) {
        perror(ifname);
        return 1;
    }
    struct sockaddr_can addr = {.can_family = AF_CAN, .can_ifindex = ifr.ifr_ifindex};
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        perror("bind");
        return 1;
    }

    char dir[256];
    snprintf(dir, sizeof dir, "%s", ctl);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = 0;
        mkdir(dir, 0755);
    }
    unlink(ctl);
    if (mkfifo(ctl, 0660) < 0) {
        perror(ctl);
        return 1;
    }
    int cfd = open(ctl, O_RDWR | O_NONBLOCK);
    logf_("ecu-sim on %s, address 0x%02X, control %s", ifname, SA, ctl);

    char cbuf[256];
    size_t clen = 0;
    uint64_t next_dm1 = mono_ms() + 1000;
    while (!stop) {
        struct pollfd p[2] = {{.fd = fd, .events = POLLIN}, {.fd = cfd, .events = POLLIN}};
        poll(p, 2, 5);
        uint64_t now = mono_ms();
        if (p[0].revents & POLLIN) {
            struct can_frame f;
            if (read(fd, &f, sizeof f) == (ssize_t)sizeof f && (f.can_id & CAN_EFF_FLAG) &&
                !(f.can_id & CAN_ERR_FLAG)) {
                uint32_t id = f.can_id & CAN_EFF_MASK;
                uint32_t pf = (id >> 16) & 0xFF;
                uint8_t da = pf < 240 ? (uint8_t)(id >> 8) : 0xFF, from = (uint8_t)id;
                uint32_t pgn = pf < 240 ? ((id >> 8) & 0x3FF00) : ((id >> 8) & 0x3FFFF);
                /* The generator transmits from address 0x00 too; our own frames
                 * never come back on this socket (no CAN_RAW_RECV_OWN_MSGS). */
                if (pgn == PGN_VD && f.can_dlc == 8) {
                    memcpy(vd_last, f.data, 8);
                    vd_seen = true;
                } else if (pgn == PGN_CCVS && f.can_dlc >= 3) {
                    uint16_t raw = (uint16_t)(f.data[1] | f.data[2] << 8);
                    if (raw < 0xFE00) speed_256 = raw;
                } else if (pgn == PGN_EEC1 && f.can_dlc >= 5) {
                    /* engine running: speed bytes 4-5 neither 0 nor "not available" */
                    uint16_t raw = (uint16_t)(f.data[3] | f.data[4] << 8);
                    rpm_8 = raw < 0xFE00 ? raw : 0;
                    if (hours_run && raw != 0 && raw < 0xFE00 && last_eec1_ms) {
                        running_ms_acc += now - last_eec1_ms < 1000 ? now - last_eec1_ms : 0;
                        if (running_ms_acc >= 180000) {
                            running_ms_acc -= 180000;
                            hours_raw++;
                        }
                    }
                    last_eec1_ms = now;
                }
                if (from != SA) {
                    if (pgn == PGN_REQUEST && f.can_dlc >= 3 && (da == SA || da == 0xFF))
                        on_request(from, da, f.data);
                    else if (pgn == PGN_TP_CM && f.can_dlc == 8 && da == SA)
                        on_cm_to_us(from, f.data);
                }
            }
        }
        if (p[1].revents & POLLIN) {
            char c;
            while (read(cfd, &c, 1) == 1) {
                if (c == '\n') {
                    cbuf[clen] = 0;
                    if (clen) on_ctl(cbuf);
                    clen = 0;
                } else if (clen + 1 < sizeof cbuf) {
                    cbuf[clen++] = c;
                }
            }
        }
        if (dm1_on && now >= next_dm1) {
            next_dm1 += 1000;
            if (dm1_long) {
                bam_begin(PGN_DM1, DM1_LONG, 14, 50, dm1_break_next ? 1 : 0);
                dm1_break_next = false;
            } else {
                tx(make_id(6, PGN_DM1, 0xFF, SA), DM1_SHORT, 8);
            }
        } else if (!dm1_on && now >= next_dm1) {
            next_dm1 = now + 1000;
        }
        std_tick(now);
        bam_tick(now);
        rts_tick(now);
    }
    unlink(ctl);
    logf_("ecu-sim stopped");
    return 0;
}
