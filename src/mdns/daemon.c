// SPDX-License-Identifier: AGPL-3.0-or-later
/* The responder process: one UDP socket on the mDNS port, a membership of the group on every interface that has
 * an IPv4 address, and for each of them an announcement of <hostname>.local with that interface's own address.
 * The interfaces are rescanned every tick_ms and at once when the kernel reports a link or address change
 * (netlink, Linux); the hostname is read from the mod's config file on every tick, so a change applies live. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <limits.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#endif

#include "mdns.h"
#include "tg_contract.h"
#include "tg_network_contract.h"
#include "tg_status.h"

#define MAX_IFACES 16
#define PACKET_MAX 2048
#define CONFIG_MAX 8192

typedef struct {
    char name[IFNAMSIZ];
    unsigned idx;
    uint32_t addr, mask;        /* network byte order */
    int joined;                 /* member of the group on this interface */
    int join_failed;            /* the failure to join is logged once */
    int sent;                   /* announcements sent for the current name and address */
    long long next;             /* when the next one is due, 0 for none */
    long long replied;          /* when the last multicast reply went out */
} iface_t;

static iface_t g_if[MAX_IFACES];
static int g_n;
static char g_host[TG_MDNS_HOSTNAME_MAX + 1];
static int g_sock = -1, g_nl = -1, g_sig[2] = { -1, -1 };
static volatile sig_atomic_t g_stop;
static FILE *g_log;
static int g_foreground;
static size_t g_logged;
static char g_state[1024];

/* the host test (TG_MDNS_HOST_TEST): another port, and the loopback interface counts */
#ifdef TG_MDNS_HOST_TEST
static int test_port(void) {
    const char *p = getenv("TG_MDNS_PORT");
    return p && *p ? atoi(p) : TG_MDNS_PORT;
}
static int test_loopback(void) {
    const char *p = getenv("TG_MDNS_LOOPBACK");
    return p && *p;
}
#else
static int test_port(void) { return TG_MDNS_PORT; }
static int test_loopback(void) { return 0; }
#endif

void mdns_run_path(char *out, size_t n, const char *name) {
    const char *dir = getenv("TG_RUN_DIR");
    if (dir && *dir) snprintf(out, n, "%s/%s", dir, name);
    else snprintf(out, n, "%s/" TG_NETWORK_MOD "/%s", TG_PATH_RUN, name);
}

static long long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...) {
    char b[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (g_foreground) fprintf(stderr, "network_mdns: %s\n", b);
    if (!g_log || g_logged >= TG_MDNS_LOG_MAX_BYTES) return;
    char line[320];
    int k = snprintf(line, sizeof line, "%lld %s\n", (long long)time(NULL), b);
    if (k < 0 || g_logged + (size_t)k > TG_MDNS_LOG_MAX_BYTES) {
        k = snprintf(line, sizeof line, "%lld log full, no more lines\n", (long long)time(NULL));
        g_logged = TG_MDNS_LOG_MAX_BYTES;
    } else {
        g_logged += (size_t)k;
    }
    fputs(line, g_log);
    fflush(g_log);
}

static void on_signal(int sig) {
    (void)sig;
    int e = errno;
    g_stop = 1;
    if (write(g_sig[1], "x", 1) < 0) {}
    errno = e;
}

/* key's value in key=value text (the first line of it); 1 when there */
static int cfg_value(const char *text, const char *key, char *out, size_t n) {
    size_t kl = strlen(key);
    for (const char *l = text; *l;) {
        if (!strncmp(l, key, kl) && l[kl] == '=') {
            size_t len = strcspn(l + kl + 1, "\r\n");
            if (len >= n) len = n - 1;
            memcpy(out, l + kl + 1, len);
            out[len] = 0;
            return 1;
        }
        const char *nl = strchr(l, '\n');
        if (!nl) break;
        l = nl + 1;
    }
    return 0;
}

/* The hostname setting: missing or malformed is the default, empty is none (the responder idles). -1 when the
 * file cannot be read now: the name stays as it is. */
static int read_hostname(char *out, size_t n) {
    char path[256], text[CONFIG_MAX], v[TG_MDNS_HOSTNAME_MAX + 2];
    const char *env = getenv("TG_CONFIG_FILE");
    if (env && *env) snprintf(path, sizeof path, "%s", env);
    else snprintf(path, sizeof path, "%s/" TG_NETWORK_MOD ".conf", TG_PATH_CONFIG);
    snprintf(out, n, "%s", TG_MDNS_DEFAULT_HOSTNAME);
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT ? 0 : -1;
    ssize_t r = read(fd, text, sizeof text - 1);
    close(fd);
    if (r < 0 || (size_t)r == sizeof text - 1) return -1;
    text[r] = 0;
    if (cfg_value(text, "hostname", v, sizeof v)) {
        if (!*v) out[0] = 0;
        else if (mdns_hostname_ok(v)) snprintf(out, n, "%s", v);
    }
    return 0;
}

static int fd_flags(int fd) {
    return fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 && fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) == 0 ? 0 : -1;
}

static int sock_open(char *err, size_t n) {
    int s = socket(AF_INET, SOCK_DGRAM, 0), on = 1, off = 0, ttl = 255;
    if (s < 0 || fd_flags(s) < 0) {
        snprintf(err, n, "cannot open a socket: %s", strerror(errno));
        return -1;
    }
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)test_port()) };
    /* other responders (Avahi, a PC Display bridge) may hold the port too */
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
#ifdef SO_REUSEPORT
    setsockopt(s, SOL_SOCKET, SO_REUSEPORT, &on, sizeof on);
#endif
    setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
    setsockopt(s, IPPROTO_IP, IP_MULTICAST_LOOP, &off, sizeof off);
    if (setsockopt(s, IPPROTO_IP, IP_PKTINFO, &on, sizeof on) < 0 || bind(s, (struct sockaddr *)&a, sizeof a) < 0) {
        snprintf(err, n, "cannot listen on UDP port %d: %s", test_port(), strerror(errno));
        close(s);
        return -1;
    }
    return s;
}

/* the kernel's word that a link or an address changed; -1 where there is none */
static int netlink_open(void) {
#ifdef __linux__
    int s = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    if (s < 0) return -1;
    struct sockaddr_nl a = { .nl_family = AF_NETLINK, .nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR };
    if (fd_flags(s) < 0 || bind(s, (struct sockaddr *)&a, sizeof a) < 0) {
        close(s);
        return -1;
    }
    return s;
#else
    return -1;
#endif
}

static int netlink_drain(void) {
    int got = 0;
    char b[4096];
    for (;;) {
        ssize_t r = recv(g_nl, b, sizeof b, MSG_DONTWAIT);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && errno != EAGAIN) got = 1;      /* ENOBUFS: events were lost, scan anyway */
        if (r <= 0) return got;
        got = 1;
    }
}

/* The interfaces to answer on: up, running, multicast-capable, not loopback, with an IPv4 address (the first). */
static int scan(iface_t *out, int max) {
    struct ifaddrs *all;
    if (getifaddrs(&all) < 0) return -1;
    int n = 0;
    for (const struct ifaddrs *a = all; a && n < max; a = a->ifa_next) {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET || !a->ifa_netmask) continue;
        unsigned fl = a->ifa_flags;
        int lo = fl & IFF_LOOPBACK;
        if (!(fl & IFF_UP) || !(fl & IFF_RUNNING) || (lo ? !test_loopback() : !(fl & IFF_MULTICAST))) continue;
        uint32_t addr = ((const struct sockaddr_in *)a->ifa_addr)->sin_addr.s_addr;
        if (!addr) continue;
        int seen = 0;
        for (int i = 0; i < n; i++) seen |= !strcmp(out[i].name, a->ifa_name);
        if (seen) continue;
        iface_t *f = &out[n++];
        memset(f, 0, sizeof *f);
        snprintf(f->name, sizeof f->name, "%s", a->ifa_name);
        f->idx = if_nametoindex(a->ifa_name);
        f->addr = addr;
        f->mask = ((const struct sockaddr_in *)a->ifa_netmask)->sin_addr.s_addr;
    }
    freeifaddrs(all);
    return n;
}

static int send_group(const iface_t *f, const uint8_t *p, size_t n) {
    struct in_addr src = { .s_addr = f->addr };
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons((uint16_t)test_port()) };
    inet_pton(AF_INET, TG_MDNS_GROUP, &to.sin_addr);
    setsockopt(g_sock, IPPROTO_IP, IP_MULTICAST_IF, &src, sizeof src);
    return sendto(g_sock, p, n, 0, (struct sockaddr *)&to, sizeof to) == (ssize_t)n ? 0 : -1;
}

static struct ip_mreq group_of(const iface_t *f) {
    struct ip_mreq m = { .imr_interface.s_addr = f->addr };
    inet_pton(AF_INET, TG_MDNS_GROUP, &m.imr_multiaddr);
    return m;
}

/* retried on every scan until it works */
static void join_group(iface_t *f) {
    if (f->joined) return;
    struct ip_mreq m = group_of(f);
    f->joined = setsockopt(g_sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m) == 0 || errno == EADDRINUSE;
    if (!f->joined && !f->join_failed) {
        f->join_failed = 1;
        say("%s: cannot join %s: %s (still answering queries sent to it)", f->name, TG_MDNS_GROUP, strerror(errno));
    }
}

static void goodbye(const iface_t *f, const char *host) {
    uint8_t b[PACKET_MAX];
    size_t n = mdns_announce(host, f->addr, 0, b, sizeof b);
    if (n && f->sent) send_group(f, b, n);
}

static void announce(iface_t *f, long long now) {
    uint8_t b[PACKET_MAX];
    size_t n = mdns_announce(g_host, f->addr, TG_MDNS_TTL, b, sizeof b);
    if (n && send_group(f, b, n) < 0 && !f->sent) say("%s: cannot announce %s.%s: %s", f->name, g_host, TG_MDNS_DOMAIN, strerror(errno));
    f->sent++;
    f->next = f->sent < TG_MDNS_ANNOUNCE_COUNT ? now + TG_MDNS_ANNOUNCE_MS : 0;
}

static void retire(iface_t *f) {
    if (g_host[0]) goodbye(f, g_host);
    if (f->joined) {
        struct ip_mreq m = group_of(f);
        setsockopt(g_sock, IPPROTO_IP, IP_DROP_MEMBERSHIP, &m, sizeof m);
    }
}

static void state_publish(void) {
    char b[sizeof g_state];
    int k = tg_status_self(b, sizeof b);
    k += snprintf(b + k, sizeof b - (size_t)k, "tone=%s\nvalue=%s\n", g_host[0] ? "green" : "grey", g_host[0] ? "Announcing" : "Idle");
    if (g_host[0]) k += snprintf(b + k, sizeof b - (size_t)k, "detail=%s.%s\nhostname=%s.%s\n", g_host, TG_MDNS_DOMAIN, g_host, TG_MDNS_DOMAIN);
    for (int i = 0; i < g_n && (size_t)k < sizeof b; i++) {
        char ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &g_if[i].addr, ip, sizeof ip);
        k += snprintf(b + k, sizeof b - (size_t)k, "interface=%s\t%s\n", g_if[i].name, ip);
    }
    if ((size_t)k >= sizeof b || !strcmp(b, g_state)) return;
    char path[256];
    mdns_run_path(path, sizeof path, TG_MDNS_STATE_FILE);
    if (tg_status_store(path, b) == 0) snprintf(g_state, sizeof g_state, "%s", b);
    else say("cannot write %s: %s", path, strerror(errno));
}

static void apply_host(const char *host, long long now) {
    if (!strcmp(host, g_host)) return;
    say("hostname %s -> %s", g_host[0] ? g_host : "(none)", host[0] ? host : "(none)");
    for (int i = 0; i < g_n; i++) {
        if (g_host[0]) goodbye(&g_if[i], g_host);
        g_if[i].sent = 0;
    }
    snprintf(g_host, sizeof g_host, "%s", host);
    for (int i = 0; i < g_n; i++) g_if[i].next = g_host[0] ? now : 0;
}

/* Brings the list up to date: an interface that went or has another address is withdrawn, a new one joins the
 * group and is announced. */
static void sync_ifaces(long long now) {
    iface_t cur[MAX_IFACES];
    int n = scan(cur, MAX_IFACES);
    if (n < 0) {
        say("cannot list the interfaces: %s", strerror(errno));
        return;
    }
    for (int i = 0; i < g_n;) {
        int k = -1;
        for (int j = 0; j < n; j++)
            if (!strcmp(cur[j].name, g_if[i].name) && cur[j].addr == g_if[i].addr && cur[j].idx == g_if[i].idx) k = j;
        if (k >= 0) {
            g_if[i].mask = cur[k].mask;
            i++;
            continue;
        }
        char ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &g_if[i].addr, ip, sizeof ip);
        say("%s %s is gone or changed", g_if[i].name, ip);
        retire(&g_if[i]);
        memmove(&g_if[i], &g_if[i + 1], (size_t)(g_n - i - 1) * sizeof *g_if);
        g_n--;
    }
    for (int j = 0; j < n && g_n < MAX_IFACES; j++) {
        int have = 0;
        for (int i = 0; i < g_n; i++) have |= !strcmp(cur[j].name, g_if[i].name);
        if (have) continue;
        iface_t *f = &g_if[g_n++];
        *f = cur[j];
        char ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &f->addr, ip, sizeof ip);
        say("%s %s: answering for %s.%s", f->name, ip, g_host[0] ? g_host : "(no name)", TG_MDNS_DOMAIN);
        f->next = g_host[0] ? now : 0;
    }
    for (int i = 0; i < g_n; i++) join_group(&g_if[i]);
}

static void announce_due(long long now) {
    for (int i = 0; i < g_n; i++)
        if (g_host[0] && g_if[i].next && g_if[i].next <= now) announce(&g_if[i], now);
}

static iface_t *by_index(unsigned idx) {
    for (int i = 0; i < g_n; i++)
        if (g_if[i].idx == idx) return &g_if[i];
    return NULL;
}

/* Queries from the network. A reply goes to the group (rate limited per interface), or to the asker when it
 * asked for that (QU) or does not speak mDNS on port 5353 (legacy; capped). Only askers on the interface's own
 * subnet are answered (RFC 6762 11): a spoofed off-link source gets nothing. */
static void serve(long long now) {
    static long long window;
    static int unicasts;
    for (int burst = 0; burst < 32; burst++) {
        uint8_t buf[PACKET_MAX], ctl[256], out[PACKET_MAX];
        struct sockaddr_in from;
        struct iovec iov = { buf, sizeof buf };
        struct msghdr m = { .msg_name = &from, .msg_namelen = sizeof from, .msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof ctl };
        ssize_t n = recvmsg(g_sock, &m, 0);
        if (n < 0) return;
        if ((m.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) || !g_host[0]) continue;
        iface_t *f = NULL;
        for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
            if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO) {
                struct in_pktinfo pi;
                memcpy(&pi, CMSG_DATA(c), sizeof pi);
                f = by_index((unsigned)pi.ipi_ifindex);
            }
        if (!f || (from.sin_addr.s_addr & f->mask) != (f->addr & f->mask)) continue;
        int unicast;
        size_t r = mdns_answer(buf, (size_t)n, g_host, f->addr, ntohs(from.sin_port) != test_port(), out, sizeof out, &unicast);
        if (!r) continue;
        if (unicast) {
            if (now - window >= 1000) { window = now; unicasts = 0; }
            if (++unicasts > TG_MDNS_UNICAST_PER_S) continue;
            sendto(g_sock, out, r, 0, (struct sockaddr *)&from, sizeof from);
        } else {
            if (f->replied && now - f->replied < TG_MDNS_REPLY_MS) continue;
            f->replied = now;
            send_group(f, out, r);
        }
    }
}

static void ready(int fd, const char *err) {
    if (fd < 0) return;
    if (err) {
        if (write(fd, err, strlen(err)) < 0) {}
    } else if (write(fd, "ok\n", 3) < 0) {}
    close(fd);
}

int mdns_daemon(int ready_fd, int foreground) {
    g_foreground = foreground;
    char path[256], err[160], h[TG_MDNS_HOSTNAME_MAX + 2];
    mdns_run_path(path, sizeof path, TG_MDNS_LOG_FILE);
    int lf = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
    g_log = lf >= 0 ? fdopen(lf, "w") : NULL;
    if (pipe(g_sig) < 0 || fd_flags(g_sig[0]) < 0 || fd_flags(g_sig[1]) < 0) {
        snprintf(err, sizeof err, "cannot make a pipe: %s", strerror(errno));
        say("%s", err);
        ready(ready_fd, err);
        return 1;
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    g_sock = sock_open(err, sizeof err);
    if (g_sock < 0) {
        say("%s", err);
        ready(ready_fd, err);
        return 1;
    }
    g_nl = netlink_open();
    if (g_nl < 0) say("no netlink: interface changes are found by the %d ms scan only", TG_MDNS_TICK_MS);

    long long now = now_ms();
    if (read_hostname(h, sizeof h) == 0) apply_host(h, now);
    sync_ifaces(now);
    announce_due(now);
    state_publish();
    say("up, port %d", test_port());
    ready(ready_fd, NULL);

    long long tick = now + TG_MDNS_TICK_MS;
    int rescan = 0;
    while (!g_stop) {
        now = now_ms();
        long long wake = tick;
        for (int i = 0; i < g_n; i++)
            if (g_host[0] && g_if[i].next && g_if[i].next < wake) wake = g_if[i].next;
        struct pollfd fds[3] = { { g_sock, POLLIN, 0 }, { g_sig[0], POLLIN, 0 }, { g_nl, POLLIN, 0 } };
        int r = poll(fds, g_nl >= 0 ? 3 : 2, wake > now ? (int)(wake - now) : 0);
        if (r < 0 && errno != EINTR) {
            say("poll: %s", strerror(errno));
            break;
        }
        now = now_ms();
        if (r > 0) {
            if (fds[0].revents & POLLIN) serve(now);
            if (g_nl >= 0 && (fds[2].revents & POLLIN) && netlink_drain()) rescan = 1;
        }
        if (g_stop) break;
        if (rescan || now >= tick) {
            if (read_hostname(h, sizeof h) == 0) apply_host(h, now);
            sync_ifaces(now);
            state_publish();
            tick = now + TG_MDNS_TICK_MS;
            rescan = 0;
        }
        announce_due(now);
    }

    say("stopping");
    for (int i = 0; i < g_n; i++) retire(&g_if[i]);
    mdns_run_path(path, sizeof path, TG_MDNS_STATE_FILE);
    unlink(path);
    return 0;
}
