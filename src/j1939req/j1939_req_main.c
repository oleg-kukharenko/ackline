// SPDX-License-Identifier: Apache-2.0
/* j1939-req: command-line front end of libj1939req over SocketCAN CAN_RAW
 * (docs/test-bench.md).
 *
 *   j1939-req --if main_mcan0 [--tx] [--sa 0xF9] [--min-interval 60] [--allow PGN]...
 *
 * Reads commands from stdin, one per line: "req PGN DST" (decimal PGN, DST
 * decimal or 0x.., 255 = broadcast). Prints one line per request:
 *   <epoch ms> req pgn=P dst=D result=R frames=N ms=T [hours=H | vin=S | data=HEX]
 * It never changes the interface mode or bitrate: the test script does. */
#define _GNU_SOURCE
#include "j1939req.h"

#include <errno.h>
#include <linux/can.h>
#include <linux/can/raw.h>
#include <net/if.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static long long epoch_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int send_can(void *arg, uint32_t id, const uint8_t *d, uint8_t len)
{
    int fd = *(int *)arg;
    struct can_frame f;
    memset(&f, 0, sizeof f);
    f.can_id = (id & CAN_EFF_MASK) | CAN_EFF_FLAG;
    f.can_dlc = len;
    memcpy(f.data, d, len);
    return write(fd, &f, sizeof f) == (ssize_t)sizeof f ? 0 : -1;
}

static void usage(void)
{
    fprintf(stderr, "usage: j1939-req --if IFACE [--tx] [--sa ADDR] [--min-interval S] [--allow PGN]...\n");
    exit(2);
}

static void print_result(uint32_t pgn, unsigned dst, req_result r, unsigned frames, uint64_t ns,
                         const uint8_t *p, size_t n)
{
    printf("%lld req pgn=%u dst=%u result=%s frames=%u ms=%.1f", epoch_ms(), pgn, dst, req_result_name(r), frames,
           ns / 1e6);
    if (r == REQ_OK && pgn == 65253 && n >= 4) {
        uint32_t raw = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
        if (raw >= 0xFAFFFFFFu)
            printf(" hours=n/a");
        else
            printf(" hours=%.2f", raw * 0.05);
    } else if (r == REQ_OK && pgn == 65248 && n >= 8) { /* VD: total in bytes 5-8, 0.125 km/bit */
        uint32_t raw = (uint32_t)p[4] | (uint32_t)p[5] << 8 | (uint32_t)p[6] << 16 | (uint32_t)p[7] << 24;
        if (raw >= 0xFAFFFFFFu)
            printf(" km=n/a");
        else
            printf(" km=%.3f", raw * 0.125);
    } else if (r == REQ_OK && pgn == 65217 && n >= 4) { /* VDHR: total in bytes 1-4, 5 m/bit */
        uint32_t raw = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
        if (raw >= 0xFAFFFFFFu)
            printf(" km=n/a");
        else
            printf(" km=%.3f", raw * 0.005);
    } else if (r == REQ_OK && pgn == 65260) {
        printf(" vin=");
        for (size_t i = 0; i < n && p[i] != '*'; i++) putchar(p[i] >= 32 && p[i] < 127 ? p[i] : '?');
    } else if (r == REQ_OK) {
        printf(" data=");
        for (size_t i = 0; i < n; i++) printf("%02X", p[i]);
    }
    putchar('\n');
    fflush(stdout);
}

int main(int argc, char **argv)
{
    const char *ifname = NULL;
    req_config cfg;
    req_config_default(&cfg);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--if") && i + 1 < argc)
            ifname = argv[++i];
        else if (!strcmp(argv[i], "--tx"))
            cfg.tx_enabled = true;
        else if (!strcmp(argv[i], "--sa") && i + 1 < argc)
            cfg.sa = (uint8_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--min-interval") && i + 1 < argc)
            cfg.min_interval_ns = (uint64_t)(strtod(argv[++i], NULL) * 1e9);
        else if (!strcmp(argv[i], "--allow") && i + 1 < argc && cfg.whitelist_len < REQ_MAX_WHITELIST)
            cfg.whitelist[cfg.whitelist_len++] = (uint32_t)strtoul(argv[++i], NULL, 0);
        else
            usage();
    }
    if (!ifname) usage();

    int fd = socket(PF_CAN, SOCK_RAW, CAN_RAW);
    if (fd < 0) {
        perror("socket");
        return 1;
    }
    struct ifreq ifr;
    memset(&ifr, 0, sizeof ifr);
    snprintf(ifr.ifr_name, sizeof ifr.ifr_name, "%s", ifname);
    if (ioctl(fd, SIOCGIFINDEX, &ifr) < 0) {
        perror(ifname);
        return 1;
    }
    struct sockaddr_can addr = {.can_family = AF_CAN, .can_ifindex = ifr.ifr_ifindex};
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        perror("bind");
        return 1;
    }
    /* Only 29-bit frames matter here; own transmissions are not looped back. */
    int off = 0;
    setsockopt(fd, SOL_CAN_RAW, CAN_RAW_RECV_OWN_MSGS, &off, sizeof off);

    static req_ctx ctx;
    req_init(&ctx, &cfg, send_can, &fd);
    fprintf(stderr, "j1939-req on %s: tx %s, sa 0x%02X, min interval %.0f s, whitelist", ifname,
            cfg.tx_enabled ? "on" : "off", cfg.sa, cfg.min_interval_ns / 1e9);
    for (unsigned i = 0; i < cfg.whitelist_len; i++) fprintf(stderr, " %u", cfg.whitelist[i]);
    fputc('\n', stderr);

    uint32_t cur_pgn = 0;
    unsigned cur_dst = 0;
    uint64_t started = 0;
    bool busy = false, eof = false;
    char line[128];
    size_t line_len = 0;

    while (!eof || busy) {
        struct pollfd pfd[2] = {{.fd = fd, .events = POLLIN}, {.fd = 0, .events = eof ? 0 : POLLIN}};
        int n = poll(pfd, 2, 10);
        if (n < 0 && errno != EINTR) {
            perror("poll");
            return 1;
        }
        uint64_t now = mono_ns();
        if (pfd[0].revents & POLLIN) {
            struct can_frame f;
            if (read(fd, &f, sizeof f) == (ssize_t)sizeof f && (f.can_id & CAN_EFF_FLAG) &&
                !(f.can_id & CAN_ERR_FLAG))
                req_on_frame(&ctx, f.can_id & CAN_EFF_MASK, f.data, f.can_dlc, now);
        }
        req_on_tick(&ctx, now);
        if (busy) {
            const uint8_t *p;
            size_t len;
            req_result r = req_take_result(&ctx, &p, &len);
            if (r != REQ_PENDING && r != REQ_IDLE) {
                print_result(cur_pgn, cur_dst, r, req_frames_sent(&ctx), now - started, p, len);
                busy = false;
            }
        }
        /* Commands are read during a request too: a second request then gets
         * the library's "busy" refusal (docs/test-bench.md) and the running
         * one goes on. */
        if (!eof && (pfd[1].revents & (POLLIN | POLLHUP))) {
            char c;
            ssize_t got = read(0, &c, 1);
            if (got <= 0) {
                eof = true;
            } else if (c != '\n') {
                if (line_len + 1 < sizeof line) line[line_len++] = c;
            } else {
                line[line_len] = 0;
                line_len = 0;
                unsigned long pgn;
                long dst;
                if (sscanf(line, "req %lu %li", &pgn, &dst) == 2 && dst >= 0 && dst <= 255) {
                    uint64_t t = mono_ns();
                    int r = req_start(&ctx, (uint32_t)pgn, (uint8_t)dst, t);
                    if (r == REQ_PENDING) {
                        cur_pgn = (uint32_t)pgn;
                        cur_dst = (unsigned)dst;
                        started = t;
                        busy = true;
                    } else {
                        print_result((uint32_t)pgn, (unsigned)dst, (req_result)r, 0, 0, NULL, 0);
                    }
                } else if (line[0]) {
                    fprintf(stderr, "unknown command: %s\n", line);
                }
            }
        }
    }
    close(fd);
    return 0;
}
