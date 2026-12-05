// SPDX-License-Identifier: Apache-2.0
/* bus-gen: plain J1939 traffic generator for the CAN bench (docs/test-bench.md,
 * 7.7). No route, no vehicle model: just the frames an ELD reads, with the
 * commands of docs/protocol.md. Runs on the Raspberry Pi on the bus's first
 * controller, built there:
 *
 *   gcc -std=c11 -O2 -Wall -Wextra -o bus-gen bus_gen.c
 *   bus-gen --if hat0 [--ctl ackline-sim/bus-gen.ctl]
 *
 * Sends from address 0x00: EEC1 61444 every 20 ms (engine speed), CCVS 65265
 * every 100 ms (wheel speed), VD 65248 every 1 s (distance, integrated from
 * the speed); plus a test frame 18FF00F0 every 10 ms with a running 32-bit
 * counter in bytes 1-4 (read gaps are measured from it, test B6; "seq off"
 * stops it).
 * FIFO commands, one per line, each logged with its time:
 *   engine off [DELAY_MS]  rpm ramps to 0 in 1 s; the bus goes silent
 *                          DELAY_MS later (default 3000; -1: bus stays up)
 *   engine on              bus back, rpm ramps up
 *   bus cut | bus restore  all frames stop at once / resume
 *   drop ID | undrop ID    stop / resume one identifier (hex)
 *   seq on | seq off
 * Every command is preceded on the bus by a marker frame 18FF01F0 (even
 * while the bus is "cut"), so the receiver can time the command itself.
 * Log: "<epoch ms> <text>" on stdout. */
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

#define ID_EEC1 0x0CF00400u
#define ID_CCVS 0x18FEF100u
#define ID_VD 0x18FEE000u
#define ID_SEQ 0x18FF00F0u
#define ID_MARK 0x18FF01F0u /* one frame per FIFO command */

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

static bool bus_on = true, seq_on = true;
static uint32_t dropped[8];
static int ndropped;
static unsigned long long tx_fail;

static void tx(uint32_t id, const uint8_t *d)
{
    if (!bus_on) return;
    for (int i = 0; i < ndropped; i++)
        if (dropped[i] == id) return;
    struct can_frame f;
    memset(&f, 0, sizeof f);
    f.can_id = id | CAN_EFF_FLAG;
    f.can_dlc = 8;
    memcpy(f.data, d, 8);
    if (write(fd, &f, sizeof f) != (ssize_t)sizeof f) tx_fail++;
}

/* engine model: target rpm, 1 s linear ramp */
static double rpm = 1200, rpm_target = 1200, kmh = 60, kmh_target = 60, km = 123456.0;
static uint64_t silence_at; /* 0: none; time at which the bus goes silent */

/* A marker frame for every command, sent whatever the bus state: the device
 * under test timestamps it with its own clock, so command times need no
 * clock comparison between machines. Data: running command number. */
static void marker(void)
{
    static uint32_t n;
    struct can_frame f;
    memset(&f, 0, sizeof f);
    f.can_id = ID_MARK | CAN_EFF_FLAG;
    f.can_dlc = 8;
    n++;
    memcpy(f.data, &n, 4);
    if (write(fd, &f, sizeof f) != (ssize_t)sizeof f) tx_fail++;
}

static void on_ctl(char *line)
{
    long n;
    unsigned id;
    logf_("ctl: %s", line);
    marker();
    if (!strncmp(line, "engine off", 10)) {
        n = 3000;
        sscanf(line + 10, "%ld", &n);
        rpm_target = 0;
        kmh_target = 0;
        silence_at = n < 0 ? 0 : mono_ms() + 1000 + (uint64_t)n;
    } else if (!strcmp(line, "engine on")) {
        silence_at = 0;
        bus_on = true;
        rpm_target = 1200;
        kmh_target = 60;
    } else if (!strcmp(line, "bus cut")) bus_on = false;
    else if (!strcmp(line, "bus restore")) bus_on = true;
    else if (sscanf(line, "drop %x", &id) == 1) {
        if (ndropped < 8) dropped[ndropped++] = id;
    } else if (sscanf(line, "undrop %x", &id) == 1) {
        for (int i = 0; i < ndropped; i++)
            if (dropped[i] == id) dropped[i--] = dropped[--ndropped];
    } else if (!strcmp(line, "seq on")) seq_on = true;
    else if (!strcmp(line, "seq off")) seq_on = false;
    else logf_("ctl: unknown command");
}

static void on_signal(int s)
{
    (void)s;
    stop = 1;
}

int main(int argc, char **argv)
{
    const char *ifname = NULL, *ctl = "bus-gen.ctl";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--if") && i + 1 < argc) ifname = argv[++i];
        else if (!strcmp(argv[i], "--ctl") && i + 1 < argc) ctl = argv[++i];
        else ifname = NULL, i = argc;
    }
    if (!ifname) {
        fprintf(stderr, "usage: bus-gen --if IFACE [--ctl FIFO]\n");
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
    setsockopt(fd, SOL_CAN_RAW, CAN_RAW_FILTER, NULL, 0); /* transmit only */
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        perror("bind");
        return 1;
    }
    unlink(ctl);
    if (mkfifo(ctl, 0660) < 0) {
        perror(ctl);
        return 1;
    }
    int cfd = open(ctl, O_RDWR | O_NONBLOCK);
    logf_("bus-gen on %s, control %s", ifname, ctl);

    char cbuf[128];
    size_t clen = 0;
    uint64_t t0 = mono_ms(), tick = 0;
    uint32_t seq = 0;
    while (!stop) {
        /* 10 ms ticks on an absolute schedule */
        uint64_t due = t0 + (tick + 1) * 10, now = mono_ms();
        struct pollfd p = {.fd = cfd, .events = POLLIN};
        poll(&p, 1, due > now ? (int)(due - now) : 0);
        if (p.revents & POLLIN) {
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
        now = mono_ms();
        if (now < due) continue;
        tick++;
        if (silence_at && now >= silence_at) {
            silence_at = 0;
            bus_on = false;
            logf_("bus silent (ignition off)");
        }
        /* ramps: full range in 1 s = 100 ticks */
        double step = 1200.0 / 100, vstep = 60.0 / 100;
        rpm += rpm < rpm_target ? (rpm_target - rpm < step ? rpm_target - rpm : step)
                                : (rpm - rpm_target < step ? rpm_target - rpm : -step);
        kmh += kmh < kmh_target ? (kmh_target - kmh < vstep ? kmh_target - kmh : vstep)
                                : (kmh - kmh_target < vstep ? kmh_target - kmh : -vstep);
        km += kmh / 360000.0; /* per 10 ms */

        if (seq_on) {
            uint8_t d[8] = {(uint8_t)seq, (uint8_t)(seq >> 8), (uint8_t)(seq >> 16), (uint8_t)(seq >> 24), 0xFF, 0xFF, 0xFF, 0xFF};
            tx(ID_SEQ, d);
            if (bus_on) seq++;
        }
        if (tick % 2 == 0) {
            uint16_t r = (uint16_t)(rpm * 8);
            uint8_t d[8] = {0xFF, 0xFF, 0xFF, (uint8_t)r, (uint8_t)(r >> 8), 0xFF, 0xFF, 0xFF};
            tx(ID_EEC1, d);
        }
        if (tick % 10 == 0) {
            uint16_t v = (uint16_t)(kmh * 256);
            uint8_t d[8] = {0xFF, (uint8_t)v, (uint8_t)(v >> 8), 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
            tx(ID_CCVS, d);
        }
        if (tick % 100 == 0) {
            uint32_t t = (uint32_t)(km * 8);
            uint8_t d[8] = {0xFF, 0xFF, 0xFF, 0xFF, (uint8_t)t, (uint8_t)(t >> 8), (uint8_t)(t >> 16), (uint8_t)(t >> 24)};
            tx(ID_VD, d);
        }
    }
    unlink(ctl);
    logf_("bus-gen stopped, %llu failed writes", tx_fail);
    return 0;
}
