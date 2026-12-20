// SPDX-License-Identifier: AGPL-3.0-or-later
/* The mDNS packet code on hand-built packets: exits 0 and prints "ok" when every check holds. */
#include <arpa/inet.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mdns.h"

static int failed;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "line %d: %s\n", __LINE__, #c); failed = 1; } } while (0)

static uint32_t ADDR;
static unsigned rd16(const uint8_t *p) { return (unsigned)p[0] << 8 | p[1]; }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)rd16(p) << 16 | rd16(p + 2); }

typedef struct { uint8_t b[512]; size_t n; } pkt_t;

static void p8(pkt_t *p, unsigned v) { p->b[p->n++] = (uint8_t)v; }
static void p16(pkt_t *p, unsigned v) { p8(p, v >> 8); p8(p, v); }
static void label(pkt_t *p, const char *s) { p8(p, (unsigned)strlen(s)); memcpy(p->b + p->n, s, strlen(s)); p->n += strlen(s); }

static void header(pkt_t *p, unsigned id, unsigned flags, unsigned qd) {
    p->n = 0;
    p16(p, id);
    p16(p, flags);
    p16(p, qd);
    p16(p, 0);
    p16(p, 0);
    p16(p, 0);
}

static void question(pkt_t *p, const char *host, const char *domain, unsigned type, unsigned cls) {
    label(p, host);
    label(p, domain);
    p8(p, 0);
    p16(p, type);
    p16(p, cls);
}

static pkt_t query(const char *host, unsigned type, unsigned cls) {
    pkt_t p;
    header(&p, 0, 0, 1);
    question(&p, host, "local", type, cls);
    return p;
}

static size_t answer(const pkt_t *q, int legacy, uint8_t *out, size_t cap, int *unicast) {
    return mdns_answer(q->b, q->n, "tinkerglass", ADDR, legacy, out, cap, unicast);
}

/* the first record after the header and the echoed questions: name length, type, class, ttl, rdata */
typedef struct { size_t name; unsigned type, cls; uint32_t ttl; const uint8_t *rdata; unsigned rdlen; size_t end; } rr_t;

static rr_t record(const uint8_t *p, size_t off) {
    rr_t r;
    size_t o = off;
    while (p[o]) o += 1 + p[o];
    r.name = o + 1 - off;
    o++;
    r.type = rd16(p + o);
    r.cls = rd16(p + o + 2);
    r.ttl = rd32(p + o + 4);
    r.rdlen = rd16(p + o + 8);
    r.rdata = p + o + 10;
    r.end = o + 10 + r.rdlen;
    return r;
}

int main(void) {
    ADDR = inet_addr("192.168.4.1");
    uint8_t out[512];
    int uni;

    /* a multicast question for A: the address, with the cache-flush bit, from id 0 */
    pkt_t q = query("tinkerglass", 1, 1);
    size_t n = answer(&q, 0, out, sizeof out, &uni);
    CHECK(n > 12 && !uni);
    CHECK(rd16(out) == 0 && rd16(out + 2) == 0x8400 && rd16(out + 4) == 0 && rd16(out + 6) == 1 && rd16(out + 10) == 0);
    rr_t r = record(out, 12);
    CHECK(r.type == 1 && r.cls == 0x8001 && r.ttl == 120 && r.rdlen == 4 && !memcmp(r.rdata, &ADDR, 4) && r.end == n);
    CHECK(!memcmp(out + 12, "\x0btinkerglass\x05local\x00", 19));

    /* QU: the asker wants a unicast reply; ANY is A too; the name is case-insensitive */
    q = query("TinkerGlass", 255, 0x8001);
    CHECK(answer(&q, 0, out, sizeof out, &uni) == n && uni);

    /* AAAA: no IPv6 address, said with an NSEC for type A only, the address alongside */
    q = query("tinkerglass", 28, 1);
    n = answer(&q, 0, out, sizeof out, &uni);
    CHECK(n && rd16(out + 6) == 1 && rd16(out + 10) == 1);
    r = record(out, 12);
    CHECK(r.type == 47 && r.rdlen == 19 + 3 && !memcmp(r.rdata + 19, "\x00\x01\x40", 3) && !memcmp(r.rdata, "\x0btinkerglass\x05local\x00", 19));
    rr_t extra = record(out, r.end);
    CHECK(extra.type == 1 && !memcmp(extra.rdata, &ADDR, 4) && extra.end == n);

    /* not ours: another name, another type, another class, a response, another opcode, a subdomain */
    q = query("other", 1, 1);
    CHECK(answer(&q, 0, out, sizeof out, &uni) == 0);
    q = query("tinkerglass", 16, 1);
    CHECK(answer(&q, 0, out, sizeof out, &uni) == 0);
    q = query("tinkerglass", 1, 3);
    CHECK(answer(&q, 0, out, sizeof out, &uni) == 0);
    q = query("tinkerglass", 1, 1);
    q.b[2] = 0x84;
    CHECK(answer(&q, 0, out, sizeof out, &uni) == 0);
    q = query("tinkerglass", 1, 1);
    q.b[2] = 0x10;
    CHECK(answer(&q, 0, out, sizeof out, &uni) == 0);
    header(&q, 0, 0, 1);
    label(&q, "a");
    question(&q, "tinkerglass", "local", 1, 1);
    CHECK(answer(&q, 0, out, sizeof out, &uni) == 0);
    q = query("tinkerglass", 1, 1);
    CHECK(mdns_answer(q.b, q.n, "", ADDR, 0, out, sizeof out, &uni) == 0);

    /* two questions, the second compressed against the first ("local" at offset 12 + 6) */
    header(&q, 0, 0, 2);
    question(&q, "other", "local", 1, 1);
    label(&q, "tinkerglass");
    p8(&q, 0xc0);
    p8(&q, 12 + 6);
    p16(&q, 1);
    p16(&q, 1);
    n = answer(&q, 0, out, sizeof out, &uni);
    CHECK(n && rd16(out + 6) == 1 && record(out, 12).type == 1);

    /* a legacy resolver (not port 5353): unicast, its id and question echoed, no cache-flush, a short ttl */
    q = query("tinkerglass", 1, 1);
    q.b[0] = 0x12;
    q.b[1] = 0x34;
    n = answer(&q, 1, out, sizeof out, &uni);
    CHECK(n && uni && rd16(out) == 0x1234 && rd16(out + 4) == 1 && rd16(out + 6) == 1);
    CHECK(!memcmp(out + 12, q.b + 12, q.n - 12));
    r = record(out, q.n);
    CHECK(r.type == 1 && r.cls == 1 && r.ttl == 10 && !memcmp(r.rdata, &ADDR, 4));
    header(&q, 1, 0, 2);
    question(&q, "tinkerglass", "local", 1, 1);
    question(&q, "tinkerglass", "local", 1, 1);
    CHECK(answer(&q, 1, out, sizeof out, &uni) == 0);

    /* a reply that does not fit is none, not a cut one */
    q = query("tinkerglass", 1, 1);
    for (size_t cap = 0; cap < 40; cap++) CHECK(answer(&q, 0, out, cap, &uni) == 0 || cap >= 12 + 19 + 10 + 4);

    /* malformed input: every prefix of valid queries, loops and forward pointers, then noise */
    header(&q, 0, 0, 2);
    question(&q, "other", "local", 1, 1);
    label(&q, "tinkerglass");
    p8(&q, 0xc0);
    p8(&q, 12 + 6);
    p16(&q, 28);
    p16(&q, 1);
    for (size_t k = 0; k <= q.n; k++) {
        size_t r2 = mdns_answer(q.b, k, "tinkerglass", ADDR, 0, out, sizeof out, &uni);
        CHECK(k == q.n ? r2 > 0 : r2 == 0);
    }
    header(&q, 0, 0, 1);
    p8(&q, 0xc0);
    p8(&q, 12);
    p16(&q, 1);
    p16(&q, 1);
    CHECK(answer(&q, 0, out, sizeof out, &uni) == 0);
    header(&q, 0, 0, 1);
    p8(&q, 0xc0);
    p8(&q, 40);
    p16(&q, 1);
    p16(&q, 1);
    CHECK(answer(&q, 0, out, sizeof out, &uni) == 0);
    header(&q, 0, 0, 1);
    p8(&q, 0x80);
    p16(&q, 1);
    p16(&q, 1);
    CHECK(answer(&q, 0, out, sizeof out, &uni) == 0);
    header(&q, 0, 0, 1);
    for (int i = 0; i < 6; i++) { p8(&q, 63); memset(q.b + q.n, 'a', 63); q.n += 63; if (q.n > 400) break; }
    CHECK(answer(&q, 0, out, sizeof out, &uni) == 0);
    unsigned seed = 1;
    for (int i = 0; i < 200000; i++) {
        uint8_t noise[300];
        size_t len = (seed = seed * 1103515245 + 12345) >> 16 & 255;
        for (size_t j = 0; j < len; j++) noise[j] = (uint8_t)((seed = seed * 1103515245 + 12345) >> 16);
        if (len > 12 && i % 2) { noise[2] &= 0x7f; noise[3] = 0; noise[4] = 0; noise[5] = 1 + (uint8_t)(i % 3); }
        mdns_answer(noise, len, "tinkerglass", ADDR, i % 5 == 0, out, sizeof out, &uni);
    }

    /* announcements: the address, or its withdrawal (ttl 0); nothing without a name */
    n = mdns_announce("tinkerglass", ADDR, 120, out, sizeof out);
    r = record(out, 12);
    CHECK(n && rd16(out + 2) == 0x8400 && rd16(out + 6) == 1 && r.type == 1 && r.cls == 0x8001 && r.ttl == 120 && r.end == n);
    n = mdns_announce("tinkerglass", ADDR, 0, out, sizeof out);
    CHECK(n && record(out, 12).ttl == 0);
    CHECK(mdns_announce("", ADDR, 120, out, sizeof out) == 0);
    CHECK(mdns_announce("tinkerglass", ADDR, 120, out, 20) == 0);

    CHECK(mdns_hostname_ok("tinkerglass") && mdns_hostname_ok("a") && mdns_hostname_ok("Goggles-3") && mdns_hostname_ok("3d"));
    char l63[64], l64[65];
    memset(l63, 'a', 63); l63[63] = 0;
    memset(l64, 'a', 64); l64[64] = 0;
    CHECK(mdns_hostname_ok(l63) && !mdns_hostname_ok(l64));
    const char *bad[] = { "", "-a", "a-", "a b", "a.b", "a_b", "ä", "a\n", "a/b" };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) CHECK(!mdns_hostname_ok(bad[i]));

    if (!failed) puts("ok");
    return failed;
}
