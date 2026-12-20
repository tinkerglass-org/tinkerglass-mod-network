// SPDX-License-Identifier: AGPL-3.0-or-later
/* The mDNS responder: contract "mdns". packet.c is pure (no sockets), daemon.c is the process. */
#ifndef TG_MDNS_H
#define TG_MDNS_H

#include <stddef.h>
#include <stdint.h>

#define MDNS_NAME_MAX 256

/* a DNS label usable as a host name (RFC 1123): 1 to hostname_max of letters, digits and '-', not starting or ending with '-' */
int mdns_hostname_ok(const char *s);

/* The reply to the query in q (a UDP payload from outside: any bytes), or 0 for none. It answers A (and ANY)
 * questions for <host>.local with addr (network byte order) and AAAA ones with an NSEC saying there is none: only
 * IPv4 is announced. legacy: the sender does not use port 5353 and gets a unicast reply that echoes its question
 * (RFC 6762 6.7). *unicast: the reply goes to the sender, not the group. */
size_t mdns_answer(const uint8_t *q, size_t len, const char *host, uint32_t addr, int legacy, uint8_t *out, size_t cap,
                   int *unicast);

/* an unsolicited response with the A record; ttl 0 withdraws it */
size_t mdns_announce(const char *host, uint32_t addr, uint32_t ttl, uint8_t *out, size_t cap);

/* daemon.c: the responder in this process until SIGTERM. ready_fd (or -1) gets "ok\n" once it answers, else the
 * reason; foreground: the log also goes to stderr. 0 or 1. */
int mdns_daemon(int ready_fd, int foreground);

/* a file in the network mod's run dir ($TG_RUN_DIR) */
void mdns_run_path(char *out, size_t n, const char *name);

#endif
