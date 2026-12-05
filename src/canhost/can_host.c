// SPDX-License-Identifier: Apache-2.0
/* can-host: the "camera vendor's process" of the bench (docs/test-bench.md).
 * Loads libcancore and connects it to SocketCAN; sends the core's messages to
 * the agent (ackline-peripheral --source unix:...).
 *
 *   can-host --if mcu_mcan0 [--bitrate auto|N] [--tx] [--no-filter]
 *            [--min-interval S] [--window-interval S] [--allow PGN]...
 *            (request whitelist: 65253, 65260 plus each --allow, e.g. 65248 65217)
 *            [--pgn PGN[:MS]]... (receive whitelist: the seven PGNs of 6.1 plus
 *            each --pgn with its output period, default 1000 ms; e.g. fuel
 *            65266:1000 65257:1000)
 *            [--sock /run/ackline/can.sock] [--ctl /run/ackline/can.ctl]
 *
 * Port: bitrate and listen-only through netlink (libsocketcan); receive times
 * from the kernel (SO_TIMESTAMPNS); error frames become bus events.
 * Agent socket: SOCK_SEQPACKET, one client, 24-byte messages (struct
 * core_msg) with t_ns in CLOCK_REALTIME. Queue of 1024 messages; on overflow
 * the oldest is dropped and a kind-4 message reports the count.
 * Control: datagram socket, "req PGN DST" opens a request window;
 *   can-host --send "req 65253 0" [--ctl PATH] sends one such command.
 * Log: "<epoch ms> <text>" lines on stdout. */
#define _GNU_SOURCE
#include "cancore.h"

#include <errno.h>
#include <libsocketcan.h>
#include <linux/can.h>
#include <linux/can/error.h>
#include <linux/can/raw.h>
#include <net/if.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define QCAP 1024

static const char *ifname;
static int can_fd = -1, lis_fd = -1, cli_fd = -1, ctl_fd = -1;
static volatile sig_atomic_t stop;
static int64_t real_minus_mono; /* ns, refreshed every loop */

static core_msg queue[QCAP];
static unsigned q_head, q_len;
static uint32_t q_lost;          /* not yet reported */
static unsigned long long total_lost, total_sent;

static uint64_t clock_ns(clockid_t c)
{
    struct timespec ts;
    clock_gettime(c, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void logf_(const char *fmt, ...)
{
    printf("%llu ", (unsigned long long)(clock_ns(CLOCK_REALTIME) / 1000000));
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
}

/* ---- port operations for the core ---- */
static uint32_t cur_bitrate;
static bool cur_listen = true;

static int apply(uint32_t bitrate, bool listen)
{
    struct can_ctrlmode cm = {.mask = CAN_CTRLMODE_LISTENONLY, .flags = listen ? CAN_CTRLMODE_LISTENONLY : 0};
    int r = can_do_stop(ifname);
    if (r == 0 && bitrate) r = can_set_bitrate(ifname, bitrate);
    if (r == 0) r = can_set_ctrlmode(ifname, &cm);
    if (r == 0) can_set_restart_ms(ifname, 100);
    /* start in any case: a failed setting must not leave the port down
     * (vcan, for one, has no bitrate) */
    int s = can_do_start(ifname);
    if (r == 0) r = s;
    if (r != 0) logf_("port %s: setting %u bit/s, listen-only %s failed", ifname, bitrate, listen ? "on" : "off");
    return r;
}

static int p_bitrate(uint32_t bps)
{
    cur_bitrate = bps;
    return apply(bps, cur_listen);
}

static int p_listen(bool on)
{
    if (on == cur_listen) return 0;
    cur_listen = on;
    return apply(cur_bitrate, on);
}

static int p_send(uint32_t id, const uint8_t *d, uint8_t len)
{
    struct can_frame f;
    memset(&f, 0, sizeof f);
    f.can_id = (id & CAN_EFF_MASK) | CAN_EFF_FLAG;
    f.can_dlc = len;
    memcpy(f.data, d, len);
    /* Right after the port is restarted for a request window the first write
     * can fail (ENETDOWN left on the socket, or the link not up yet): retry
     * for up to 100 ms. */
    for (int i = 0; i < 20; i++) {
        if (write(can_fd, &f, sizeof f) == (ssize_t)sizeof f) return 0;
        if (errno != ENETDOWN && errno != ENOBUFS && errno != EAGAIN && errno != ENXIO) break;
        usleep(5000);
    }
    logf_("send %08X failed: %s", id, strerror(errno));
    return -1;
}

static void p_emit(const void *msg, size_t len)
{
    if (len != sizeof(core_msg)) return;
    core_msg m;
    memcpy(&m, msg, sizeof m);
    m.t_ns = (uint64_t)((int64_t)m.t_ns + real_minus_mono); /* monotonic -> CLOCK_REALTIME */
    if (m.kind == CORE_MSG_BUS_EVENT) {
        uint32_t p = m.data[4] | m.data[5] << 8 | m.data[6] << 16 | (uint32_t)m.data[7] << 24;
        if (m.data[0] == CORE_EV_BITRATE_FOUND) logf_("bitrate found: %u bit/s", p);
        else if (m.data[0] == CORE_EV_BITRATE_TRY) logf_("trying %u bit/s", p);
        else logf_("bus event %u", m.data[0]);
    } else if (m.kind == CORE_MSG_WINDOW_OPEN) {
        logf_("window open: PGN %u from 0x%02X", m.data[0] | m.data[1] << 8 | m.data[2] << 16, m.data[4]);
    } else if (m.kind == CORE_MSG_WINDOW_CLOSED) {
        logf_("window closed: %u frame(s) sent, result %s", m.data[0] | m.data[1] << 8, req_result_name(m.data[4]));
    } else if (m.kind == CORE_MSG_INCOMPLETE_TP) {
        logf_("incomplete multi-packet: PGN %u from 0x%02X", m.data[0] | m.data[1] << 8 | m.data[2] << 16, m.data[4]);
    }
    if (q_len == QCAP) { /* drop the oldest */
        q_head = (q_head + 1) % QCAP;
        q_len--;
        q_lost++;
        total_lost++;
    }
    queue[(q_head + q_len) % QCAP] = m;
    q_len++;
}

static void flush_queue(void)
{
    if (cli_fd < 0) return;
    if (q_lost) {
        core_msg m;
        memset(&m, 0, sizeof m);
        m.t_ns = clock_ns(CLOCK_REALTIME);
        m.kind = CORE_MSG_QUEUE_LOSS;
        m.data[0] = (uint8_t)q_lost;
        m.data[1] = (uint8_t)(q_lost >> 8);
        m.data[2] = (uint8_t)(q_lost >> 16);
        m.data[3] = (uint8_t)(q_lost >> 24);
        if (send(cli_fd, &m, sizeof m, MSG_DONTWAIT | MSG_NOSIGNAL) != (ssize_t)sizeof m) return;
        logf_("queue: %u message(s) lost reported", q_lost);
        q_lost = 0;
    }
    while (q_len) {
        ssize_t n = send(cli_fd, &queue[q_head], sizeof(core_msg), MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n != (ssize_t)sizeof(core_msg)) {
            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                logf_("agent disconnected (%s)", strerror(errno));
                close(cli_fd);
                cli_fd = -1;
            }
            return;
        }
        q_head = (q_head + 1) % QCAP;
        q_len--;
        total_sent++;
    }
}

static int unix_socket(const char *path, int type)
{
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    char dir[sizeof a.sun_path];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir) {
        *slash = 0;
        mkdir(dir, 0755);
    }
    unlink(path);
    int fd = socket(AF_UNIX, type | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || (type == SOCK_SEQPACKET && listen(fd, 1) < 0)) {
        perror(path);
        exit(1);
    }
    return fd;
}

static void on_error_frame(const struct can_frame *f)
{
    canid_t e = f->can_id;
    if (e & (CAN_ERR_PROT | CAN_ERR_BUSERROR)) core_on_bus_event(CORE_EV_BUS_ERROR);
    if (e & CAN_ERR_BUSOFF) core_on_bus_event(CORE_EV_BUS_OFF);
    if (e & CAN_ERR_RESTARTED) core_on_bus_event(CORE_EV_ERROR_ACTIVE);
    if (e & CAN_ERR_CRTL) {
        uint8_t c = f->data[1];
        if (c & (CAN_ERR_CRTL_RX_OVERFLOW | CAN_ERR_CRTL_TX_OVERFLOW)) core_on_bus_event(CORE_EV_RX_OVERFLOW);
        if (c & (CAN_ERR_CRTL_RX_PASSIVE | CAN_ERR_CRTL_TX_PASSIVE)) core_on_bus_event(CORE_EV_ERROR_PASSIVE);
        else if (c & (CAN_ERR_CRTL_RX_WARNING | CAN_ERR_CRTL_TX_WARNING)) core_on_bus_event(CORE_EV_ERROR_WARNING);
#ifdef CAN_ERR_CRTL_ACTIVE
        if (c & CAN_ERR_CRTL_ACTIVE) core_on_bus_event(CORE_EV_ERROR_ACTIVE);
#endif
    }
}

static void read_can(void)
{
    for (int i = 0; i < 256; i++) {
        struct can_frame f;
        char cbuf[CMSG_SPACE(sizeof(struct timespec))];
        struct iovec iov = {.iov_base = &f, .iov_len = sizeof f};
        struct msghdr mh = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof cbuf};
        ssize_t n = recvmsg(can_fd, &mh, MSG_DONTWAIT);
        if (n != (ssize_t)sizeof f) return; /* EAGAIN, or ENETDOWN while the port is reconfigured */
        uint64_t t_mono = clock_ns(CLOCK_MONOTONIC);
        for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SO_TIMESTAMPNS) {
                struct timespec ts;
                memcpy(&ts, CMSG_DATA(c), sizeof ts);
                uint64_t real = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
                t_mono = (uint64_t)((int64_t)real - real_minus_mono);
            }
        }
        if (f.can_id & CAN_ERR_FLAG) {
            on_error_frame(&f);
        } else if (f.can_id & CAN_EFF_FLAG) {
            core_on_frame(f.can_id & CAN_EFF_MASK, f.data, f.can_dlc, t_mono);
        }
    }
}

static void read_ctl(void)
{
    char buf[128];
    ssize_t n = recv(ctl_fd, buf, sizeof buf - 1, MSG_DONTWAIT);
    if (n <= 0) return;
    buf[n] = 0;
    unsigned long pgn;
    long dst;
    if (sscanf(buf, "req %lu %li", &pgn, &dst) == 2 && dst >= 0 && dst <= 255) {
        int r = core_request((uint32_t)pgn, (uint8_t)dst);
        if (r != 0) logf_("request %lu from 0x%02lX refused: %d", pgn, (unsigned long)dst, r);
    } else {
        logf_("ctl: unknown command: %s", buf);
    }
}

static void on_signal(int s)
{
    (void)s;
    stop = 1;
}

static void usage(void)
{
    fprintf(stderr, "usage: can-host --if IFACE [--bitrate auto|N] [--tx] [--no-filter] [--min-interval S]\n"
                    "                [--window-interval S] [--allow PGN]... [--pgn PGN[:MS]]...\n                [--sock PATH] [--ctl PATH]\n");
    exit(2);
}

int main(int argc, char **argv)
{
    core_config cfg;
    core_config_default(&cfg);
    const char *sock_path = "/run/ackline/can.sock", *ctl_path = "/run/ackline/can.ctl";
    const char *send_cmd = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--if") && i + 1 < argc) ifname = argv[++i];
        else if (!strcmp(argv[i], "--bitrate") && i + 1 < argc) {
            i++;
            cfg.fixed_bitrate = strcmp(argv[i], "auto") ? (uint32_t)strtoul(argv[i], NULL, 10) : 0;
        } else if (!strcmp(argv[i], "--tx")) cfg.req.tx_enabled = true;
        else if (!strcmp(argv[i], "--no-filter")) cfg.filter = false;
        else if (!strcmp(argv[i], "--min-interval") && i + 1 < argc)
            cfg.req.min_interval_ns = (uint64_t)(strtod(argv[++i], NULL) * 1e9);
        else if (!strcmp(argv[i], "--window-interval") && i + 1 < argc)
            cfg.window_min_interval_ms = (uint32_t)(strtod(argv[++i], NULL) * 1000);
        else if (!strcmp(argv[i], "--pgn") && i + 1 < argc && cfg.npgns < CORE_MAX_PGNS) {
            char *end;
            uint32_t pgn = (uint32_t)strtoul(argv[++i], &end, 0);
            cfg.pgns[cfg.npgns] = pgn;
            cfg.min_period_ms[cfg.npgns++] = *end == ':' ? (uint32_t)strtoul(end + 1, NULL, 10) : 1000;
        }
        else if (!strcmp(argv[i], "--allow") && i + 1 < argc && cfg.req.whitelist_len < REQ_MAX_WHITELIST)
            cfg.req.whitelist[cfg.req.whitelist_len++] = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--send") && i + 1 < argc) send_cmd = argv[++i];
        else if (!strcmp(argv[i], "--sock") && i + 1 < argc) sock_path = argv[++i];
        else if (!strcmp(argv[i], "--ctl") && i + 1 < argc) ctl_path = argv[++i];
        else usage();
    }
    if (send_cmd) { /* client mode: one command to a running can-host */
        int s = socket(AF_UNIX, SOCK_DGRAM, 0);
        struct sockaddr_un a = {.sun_family = AF_UNIX};
        snprintf(a.sun_path, sizeof a.sun_path, "%s", ctl_path);
        if (s < 0 || sendto(s, send_cmd, strlen(send_cmd), 0, (struct sockaddr *)&a, sizeof a) < 0) {
            perror(ctl_path);
            return 1;
        }
        return 0;
    }
    if (!ifname) usage();
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);

    can_fd = socket(PF_CAN, SOCK_RAW | SOCK_CLOEXEC, CAN_RAW);
    struct ifreq ifr;
    memset(&ifr, 0, sizeof ifr);
    snprintf(ifr.ifr_name, sizeof ifr.ifr_name, "%s", ifname);
    if (can_fd < 0 || ioctl(can_fd, SIOCGIFINDEX, &ifr) < 0) {
        perror(ifname);
        return 1;
    }
    struct sockaddr_can addr = {.can_family = AF_CAN, .can_ifindex = ifr.ifr_ifindex};
    can_err_mask_t emask = CAN_ERR_MASK;
    int on = 1, off = 0;
    setsockopt(can_fd, SOL_CAN_RAW, CAN_RAW_ERR_FILTER, &emask, sizeof emask);
    setsockopt(can_fd, SOL_CAN_RAW, CAN_RAW_RECV_OWN_MSGS, &off, sizeof off);
    setsockopt(can_fd, SOL_SOCKET, SO_TIMESTAMPNS, &on, sizeof on);
    if (bind(can_fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        perror("bind");
        return 1;
    }
    lis_fd = unix_socket(sock_path, SOCK_SEQPACKET);
    ctl_fd = unix_socket(ctl_path, SOCK_DGRAM);

    real_minus_mono = (int64_t)clock_ns(CLOCK_REALTIME) - (int64_t)clock_ns(CLOCK_MONOTONIC);
    static const core_port_ops port = {p_bitrate, p_listen, p_send, p_emit};
    logf_("can-host on %s: bitrate %s, filter %s, requests %s; agent %s, control %s", ifname,
          cfg.fixed_bitrate ? "fixed" : "auto", cfg.filter ? "on" : "off", cfg.req.tx_enabled ? "enabled" : "disabled",
          sock_path, ctl_path);
    cur_listen = false; /* force the first apply */
    if (cfg.fixed_bitrate) cur_bitrate = cfg.fixed_bitrate;
    core_init(&cfg, &port);

    while (!stop) {
        struct pollfd p[4] = {{.fd = can_fd, .events = POLLIN},
                              {.fd = lis_fd, .events = POLLIN},
                              {.fd = ctl_fd, .events = POLLIN},
                              {.fd = cli_fd, .events = q_len || q_lost ? POLLOUT : 0}};
        poll(p, cli_fd >= 0 ? 4 : 3, 10);
        real_minus_mono = (int64_t)clock_ns(CLOCK_REALTIME) - (int64_t)clock_ns(CLOCK_MONOTONIC);
        if (p[0].revents & POLLIN) read_can();
        if (p[1].revents & POLLIN) {
            int fd = accept4(lis_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (fd >= 0) {
                if (cli_fd >= 0) close(cli_fd);
                cli_fd = fd;
                logf_("agent connected");
            }
        }
        if (p[2].revents & POLLIN) read_ctl();
        if (cli_fd >= 0 && (p[3].revents & (POLLHUP | POLLERR))) {
            logf_("agent disconnected");
            close(cli_fd);
            cli_fd = -1;
        }
        core_on_tick(clock_ns(CLOCK_MONOTONIC));
        flush_queue();
    }
    core_shutdown();
    logf_("stopped: %llu message(s) sent to the agent, %llu lost", total_sent, total_lost);
    unlink(sock_path);
    unlink(ctl_path);
    return 0;
}
