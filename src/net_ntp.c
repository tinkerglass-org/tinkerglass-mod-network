// SPDX-License-Identifier: AGPL-3.0-or-later
/* `network ntp`: asks a public NTP server for the time and sets the goggles' clock with the SDK's
 * tg_clock_set_at, which keeps their time zone. A join adds no default route and the goggles have no resolver,
 * so the servers are fixed addresses, each reached by a route of its own for as long as it is asked. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "net_internal.h"
#include "tg_clock.h"
#include "tg_network_contract.h"

#define PACKET 48
#define NTP_TO_UNIX_S 2208988800LL      /* 1900 to 1970 */

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* NTP's seconds start again in 2036: a time before floor_s is one after that */
static long long stamp_ms(const uint8_t *p) {
    long long s = (long long)be32(p) - NTP_TO_UNIX_S;
    if (s < TG_NTP_FLOOR_S) s += 1LL << 32;
    return s * 1000 + (((long long)be32(p + 4) * 1000) >> 32);
}

/* RFC 4330, section 5. tx: the transmit field of the request, which the reply must echo; rtt_ms: from the
 * request to the reply. The time is right at the reply. */
static int reply_time(const uint8_t tx[8], const uint8_t *r, ssize_t n, long long rtt_ms, long long *utc_ms, char *err, size_t en) {
    if (n < PACKET || (r[0] & 7) != 4) return net_fail(err, en, "not an NTP reply");
    if (memcmp(r + 24, tx, 8)) return net_fail(err, en, "the reply is not for this request");
    if (r[0] >> 6 == 3 || r[1] < 1 || r[1] > 15) return net_fail(err, en, "the server has no time to give");
    if (!be32(r + 40) && !be32(r + 44)) return net_fail(err, en, "the server has no time to give");     /* 0 is no time, not one in 2036 */
    const long long got = stamp_ms(r + 32), sent = stamp_ms(r + 40);
    if (sent > (TG_NTP_FLOOR_S + (long long)TG_NTP_SPAN_S) * 1000) return net_fail(err, en, "the server's time is wrong");
    const long long held = sent - got;
    *utc_ms = sent + (held >= 0 && held < rtt_ms ? rtt_ms - held : rtt_ms) / 2;
    return 0;
}

static int ask(const struct sockaddr_in *to, long long *utc_ms, long long *at_ms, char *err, size_t en) {
    uint8_t req[PACKET] = { 4 << 3 | 3 }, r[128];     /* version 4, client */
    int rnd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    const int random = rnd >= 0 && read(rnd, req + 40, 8) == 8;
    if (rnd >= 0) close(rnd);
    if (!random) return net_fail(err, en, "no random number for the request");
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return net_fail(err, en, "%s", strerror(errno));
    /* connected: the kernel drops what comes from any other address */
    const long long sent = sys_ms();
    if (connect(fd, (const struct sockaddr *)to, sizeof *to) < 0 || send(fd, req, sizeof req, 0) < 0) {
        net_fail(err, en, "%s", strerror(errno));
        close(fd);
        return -1;
    }
    struct pollfd p = { .fd = fd, .events = POLLIN };
    const int ready = poll(&p, 1, TG_NTP_TIMEOUT_MS);
    const ssize_t n = ready > 0 ? recv(fd, r, sizeof r, 0) : -1;
    *at_ms = sys_ms();
    close(fd);
    if (ready <= 0) return net_fail(err, en, "no answer");
    if (n < 0) return net_fail(err, en, "%s", strerror(errno));
    return reply_time(req + 40, r, n, *at_ms - sent, utc_ms, err, en);
}

static int ask_through(const char *server, const char *router, const char *ifname, long long *utc_ms, long long *at_ms, char *left, size_t ln, char *err, size_t en) {
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(TG_NTP_PORT) };
    inet_pton(AF_INET, server, &to.sin_addr);
#ifdef TG_WIFI_HOST_TEST
    if (getenv("TG_TEST_NTP_PORT")) {
        to.sin_port = htons((uint16_t)atoi(getenv("TG_TEST_NTP_PORT")));
        inet_pton(AF_INET, "127.0.0.1", &to.sin_addr);
    }
#endif
    char host[INET_ADDRSTRLEN + 4];
    snprintf(host, sizeof host, "%s/32", server);
    const char *add[] = { TG_WIFI_IP, "route", "replace", host, "via", router, "dev", ifname, NULL };
    const char *del[] = { TG_WIFI_IP, "route", "del", host, "via", router, "dev", ifname, NULL };
    if (sys_step("the route to the time server", add, TG_WIFI_CMD_MS, err, en)) return -1;
    const int rc = ask(&to, utc_ms, at_ms, err, en);
    sys_step("removing the route to the time server", del, TG_WIFI_CMD_MS, left, ln);
    return rc;
}

int net_ntp(const char *ifname, const volatile sig_atomic_t *stop, char *err, size_t en) {
    static const char *const servers[] = TG_NTP_SERVERS;
    char router[INET_ADDRSTRLEN], why[160] = "", left[160] = "";
    long long utc_ms = 0, at_ms = 0;
    if (join_router(ifname, router, sizeof router)) return net_fail(err, en, "the joined network has no router");
    int rc = -1;
    for (size_t i = 0; rc && !*stop && i < sizeof servers / sizeof servers[0]; i++)
        rc = ask_through(servers[i], router, ifname, &utc_ms, &at_ms, left, sizeof left, why, sizeof why);
    if (*stop) return net_fail(err, en, "stopped%s%s", *left ? "; " : "", left);
    if (rc) return net_fail(err, en, "no time from the internet (%s%s%s)", why, *left ? "; " : "", left);
    const int set = tg_clock_set_at(utc_ms, TG_CLOCK_KEEP_ZONE, at_ms);
    if (set != TG_CLOCK_OK) {
        net_fail(err, en, "%s%s%s", tg_clock_strerror(set), *left ? "; " : "", left);
        return set == TG_CLOCK_UNCONFIRMED ? 1 : -1;
    }
    snprintf(err, en, "%s", left);
    return 0;
}
