// SPDX-License-Identifier: AGPL-3.0-or-later
/* mDNS packets (RFC 6762) for one name with one IPv4 address. Queries come from anyone on the network: every
 * read is bounds checked. Known-answer suppression is not done: a reply a peer already knows is only redundant. */
#include <stdint.h>
#include <string.h>

#include "mdns.h"
#include "tg_network_contract.h"

enum { T_A = 1, T_NSEC = 47, T_AAAA = 28, T_ANY = 255, C_IN = 1, C_FLUSH = 0x8000 };
#define QUESTIONS_MAX 32

int mdns_hostname_ok(const char *s) {
    size_t n = strlen(s);
    if (n < 1 || n > TG_MDNS_HOSTNAME_MAX || s[0] == '-' || s[n - 1] == '-') return 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-')) return 0;
    }
    return 1;
}

static unsigned rd16(const uint8_t *p) { return (unsigned)p[0] << 8 | p[1]; }

static char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }

/* The name at off, lowercase and dot separated, following compression pointers (only backwards, so they end);
 * *next is the offset after the name where it started. -1 when it is malformed or too long. */
static int read_name(const uint8_t *p, size_t len, size_t off, char *out, size_t cap, size_t *next) {
    size_t o = 0, pos = off;
    int jumped = 0;
    for (;;) {
        if (pos >= len) return -1;
        unsigned c = p[pos];
        if ((c & 0xc0) == 0xc0) {
            if (pos + 1 >= len) return -1;
            size_t ptr = (size_t)(c & 0x3f) << 8 | p[pos + 1];
            if (!jumped) *next = pos + 2;
            jumped = 1;
            if (ptr >= pos) return -1;
            pos = ptr;
            continue;
        }
        if (c & 0xc0) return -1;
        if (c == 0) {
            if (!jumped) *next = pos + 1;
            out[o] = 0;
            return 0;
        }
        if (pos + 1 + c > len || o + c + 2 > cap) return -1;
        if (o) out[o++] = '.';
        for (unsigned i = 0; i < c; i++) out[o++] = lower((char)p[pos + 1 + i]);
        pos += 1 + c;
    }
}

typedef struct { uint8_t *p; size_t cap, n; int bad; } wr_t;

static void put(wr_t *w, const void *d, size_t k) {
    if (w->bad || w->n + k > w->cap) { w->bad = 1; return; }
    memcpy(w->p + w->n, d, k);
    w->n += k;
}
static void put16(wr_t *w, unsigned v) { uint8_t b[2] = { (uint8_t)(v >> 8), (uint8_t)v }; put(w, b, 2); }
static void put32(wr_t *w, uint32_t v) { put16(w, v >> 16); put16(w, v & 0xffff); }

/* <host>.<domain>, uncompressed: the NSEC's next name may not be compressed, and the names are short */
static void put_name(wr_t *w, const char *host) {
    uint8_t n = (uint8_t)strlen(host), d = (uint8_t)strlen(TG_MDNS_DOMAIN), end = 0;
    put(w, &n, 1);
    put(w, host, n);
    put(w, &d, 1);
    put(w, TG_MDNS_DOMAIN, d);
    put(w, &end, 1);
}

static size_t name_len(const char *host) { return 1 + strlen(host) + 1 + strlen(TG_MDNS_DOMAIN) + 1; }

static void put_a(wr_t *w, const char *host, uint32_t addr, unsigned cls, uint32_t ttl) {
    put_name(w, host);
    put16(w, T_A);
    put16(w, cls);
    put32(w, ttl);
    put16(w, 4);
    put(w, &addr, 4);
}

/* RFC 6762 6.1: the name has no other type than A (window 0, one bitmap byte, bit for type 1) */
static void put_nsec(wr_t *w, const char *host, unsigned cls, uint32_t ttl) {
    static const uint8_t bitmap[] = { 0, 1, 0x40 };
    put_name(w, host);
    put16(w, T_NSEC);
    put16(w, cls);
    put32(w, ttl);
    put16(w, (unsigned)(name_len(host) + sizeof bitmap));
    put_name(w, host);
    put(w, bitmap, sizeof bitmap);
}

size_t mdns_answer(const uint8_t *q, size_t len, const char *host, uint32_t addr, int legacy, uint8_t *out, size_t cap,
                   int *unicast) {
    *unicast = 0;
    size_t hl = strlen(host);
    if (!hl || hl > TG_MDNS_HOSTNAME_MAX || len < 12) return 0;
    unsigned flags = rd16(q + 2), qd = rd16(q + 4);
    /* a response, another opcode, or no or too many questions: not ours to answer */
    if ((flags & 0x8000) || ((flags >> 11) & 15) || !qd || qd > QUESTIONS_MAX || (legacy && qd != 1)) return 0;

    char want[MDNS_NAME_MAX];
    for (size_t i = 0; i < hl; i++) want[i] = lower(host[i]);
    want[hl] = '.';
    memcpy(want + hl + 1, TG_MDNS_DOMAIN, sizeof TG_MDNS_DOMAIN);

    size_t off = 12, qend = 12;
    int a = 0, nsec = 0, qu = 0;
    for (unsigned i = 0; i < qd; i++) {
        char name[MDNS_NAME_MAX];
        size_t next = 0;
        if (read_name(q, len, off, name, sizeof name, &next) < 0 || next + 4 > len) return 0;
        unsigned type = rd16(q + next), cls = rd16(q + next + 2);
        off = next + 4;
        if (!i) qend = off;
        if (strcmp(name, want) || ((cls & 0x7fff) != C_IN && (cls & 0x7fff) != T_ANY)) continue;
        if (type == T_A || type == T_ANY) a = 1;
        else if (type == T_AAAA) nsec = 1;
        else continue;
        qu |= !!(cls & C_FLUSH);
    }
    if (!a && !nsec) return 0;

    unsigned cls = legacy ? C_IN : C_IN | C_FLUSH;
    uint32_t ttl = legacy && TG_MDNS_LEGACY_TTL < TG_MDNS_TTL ? TG_MDNS_LEGACY_TTL : TG_MDNS_TTL;
    wr_t w = { out, cap, 0, 0 };
    put16(&w, legacy ? rd16(q) : 0);
    put16(&w, 0x8400);
    put16(&w, legacy ? 1 : 0);
    put16(&w, (unsigned)(a + nsec));
    put16(&w, 0);
    put16(&w, !a && nsec);           /* with only the NSEC, the address is a courtesy in the additional section */
    if (legacy) put(&w, q + 12, qend - 12);
    if (a) put_a(&w, host, addr, cls, ttl);
    if (nsec) put_nsec(&w, host, cls, ttl);
    if (!a) put_a(&w, host, addr, cls, ttl);
    *unicast = legacy || qu;
    return w.bad ? 0 : w.n;
}

size_t mdns_announce(const char *host, uint32_t addr, uint32_t ttl, uint8_t *out, size_t cap) {
    size_t hl = strlen(host);
    if (!hl || hl > TG_MDNS_HOSTNAME_MAX) return 0;
    wr_t w = { out, cap, 0, 0 };
    put16(&w, 0);
    put16(&w, 0x8400);
    put16(&w, 0);
    put16(&w, 1);
    put16(&w, 0);
    put16(&w, 0);
    put_a(&w, host, addr, C_IN | C_FLUSH, ttl);
    return w.bad ? 0 : w.n;
}
