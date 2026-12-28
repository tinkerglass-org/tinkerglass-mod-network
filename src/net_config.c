// SPDX-License-Identifier: AGPL-3.0-or-later
/* The mod's config file (key=value lines; the first of a key wins), and what hostapd and wpa_supplicant
 * accept unescaped. */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "net_internal.h"
#include "tg_contract.h"
#include "tg_network_contract.h"

#define DEFAULT_SSID "tinkerglass"
#define DEFAULT_PSK "tinkerglass"
#define DEFAULT_CHANNEL 0           /* ap_channel() picks one */
static const int CHANNELS_5G[] = { 36, 40, 44, 48 };
#define CONFIG_MAX 8192

int cfg_value(const char *text, const char *key, char *out, size_t n) {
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

/* digits only, else -1: strtol alone would take "+11" or " 11", which the panel (settings.ts) reads as unset */
static long number(const char *s) {
    char *end;
    long v = strtol(s, &end, 10);
    return isdigit((unsigned char)*s) && !*end ? v : -1;
}

static int channel_or(const char *s, int def) {
    long v = number(s);
    if (v < 0) return def;
    return v < TG_WIFI_CHANNEL_MIN ? TG_WIFI_CHANNEL_MIN : v > TG_WIFI_CHANNEL_MAX ? TG_WIFI_CHANNEL_MAX : (int)v;
}

static int is_5g(int ch) {
    for (size_t i = 0; i < sizeof CHANNELS_5G / sizeof *CHANNELS_5G; i++)
        if (CHANNELS_5G[i] == ch) return 1;
    return 0;
}

static int country_ok(const char *s) {
    return strlen(s) == 2 && s[0] != ' ' && s[1] != ' ' && strstr(TG_WIFI_ISO_COUNTRIES, s) != NULL;
}

const char *mode_name(net_mode_t m) { return m == NET_JOIN ? "join" : "hotspot"; }

/* "off" (a mode until the Network mod's 0.3.0), "ap" (the hotspot's old stored name) and anything else unknown read as the hotspot, the default */
net_mode_t mode_parse(const char *s) { return !strcmp(s, "join") ? NET_JOIN : NET_AP; }

static cfg_source_t config_text(const char *path, char *text, size_t cap) {
    text[0] = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) return errno == ENOENT ? CFG_ABSENT : CFG_UNREADABLE;
    struct stat st;
    size_t used = 0;
    int ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
    while (ok && used < cap) {
        ssize_t n = read(fd, text + used, cap - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { ok = !n; break; }
        used += (size_t)n;
    }
    close(fd);
    if (!ok || used == cap || memchr(text, 0, used)) return CFG_UNREADABLE;
    text[used] = 0;
    return CFG_SAVED;
}

static void config_load(net_cfg_t *c, int mode) {
    memset(c, 0, sizeof *c);
    c->channel = DEFAULT_CHANNEL;
    c->band = BAND_24;

    char path[NET_PATH_MAX], text[CONFIG_MAX], v[128];
    const char *env = getenv("TG_CONFIG_FILE");
    if (env && *env) snprintf(path, sizeof path, "%s", env);
    else sys_path(path, sizeof path, "%s/" TG_NETWORK_MOD ".conf", TG_PATH_CONFIG);
    c->source = config_text(path, text, sizeof text);
    if (c->source == CFG_UNREADABLE) return;
    c->mode = mode >= 0 ? (net_mode_t)mode : cfg_value(text, "mode", v, sizeof v) ? mode_parse(v) : NET_AP;
    int ap = c->mode == NET_AP;
    snprintf(c->ssid, sizeof c->ssid, "%s", ap ? DEFAULT_SSID : "");
    snprintf(c->psk, sizeof c->psk, "%s", ap ? DEFAULT_PSK : "");
    cfg_value(text, ap ? "ap_ssid" : "ssid", c->ssid, sizeof c->ssid);
    cfg_value(text, ap ? "ap_psk" : "psk", c->psk, sizeof c->psk);
    if (cfg_value(text, "channel", v, sizeof v)) c->channel = channel_or(v, c->channel);
    int have = cfg_value(text, "channel_5g", v, sizeof v);
    int ch = have && is_5g((int)number(v)) ? (int)number(v) : TG_WIFI_HOTSPOT_5G_CHANNEL;
    int five = 0;
    if (cfg_value(text, "hotspot_5g", v, sizeof v)) five = !strcmp(v, "1") || !strcmp(v, "true") || !strcmp(v, "on");
    if (ap && five) c->channel = ch;
    if (cfg_value(text, "band", v, sizeof v)) band_parse(v, &c->band);
    if (!cfg_value(text, "country", v, sizeof v) || !*v) strcpy(v, TG_WIFI_FALLBACK_COUNTRY);
    if (country_ok(v)) memcpy(c->country, v, sizeof c->country);
}

void net_config_mode(net_cfg_t *c, net_mode_t mode) { config_load(c, (int)mode); }

void net_config(net_cfg_t *c) { config_load(c, -1); }

static int bad_text(const char *s, int ascii) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (*p < 0x20 || *p == 0x7f || *p == '"' || *p == '\\' || (ascii && *p > 0x7e)) return 1;
    return 0;
}

int net_cfg_check(const net_cfg_t *c, char *err, size_t n) {
    if (c->source == CFG_UNREADABLE) return net_fail(err, n, "cannot read the complete network settings");
    size_t sl = strlen(c->ssid), pl = strlen(c->psk);
    if (sl < 1 || sl > TG_WIFI_SSID_MAX) return net_fail(err, n, "ssid must be 1 to %d bytes", TG_WIFI_SSID_MAX);
    if (bad_text(c->ssid, 0)) return net_fail(err, n, "ssid cannot contain quotes, backslashes or control characters");
    if (pl && (pl < TG_WIFI_PSK_MIN || pl > TG_WIFI_PSK_MAX))
        return net_fail(err, n, "psk must be empty (open network) or %d to %d characters", TG_WIFI_PSK_MIN, TG_WIFI_PSK_MAX);
    if (bad_text(c->psk, 1)) return net_fail(err, n, "psk cannot contain quotes, backslashes, control or non-ASCII characters");
    if (c->mode != NET_AP) return 0;
    if (!is_5g(c->channel) && (c->channel < TG_WIFI_CHANNEL_MIN || c->channel > TG_WIFI_CHANNEL_MAX))
        return net_fail(err, n, "channel must be %d (automatic) to %d (2.4 GHz) or 36, 40, 44 or 48 (5 GHz)", TG_WIFI_CHANNEL_MIN, TG_WIFI_CHANNEL_MAX);
    if (c->channel > 14 && !country_ok(c->country))
        return net_fail(err, n, "a 5 GHz hotspot (channel %d) needs country, the two-letter code of where you are (US, DE, JP …): the driver starts none without it",
                        c->channel);
    return 0;
}

int net_cfg_same(const net_cfg_t *a, const net_cfg_t *b) {
    if (a->mode != b->mode || strcmp(a->ssid, b->ssid) || strcmp(a->psk, b->psk) || (a->mode == NET_JOIN && a->band != b->band)) return 0;
    return a->mode != NET_AP || (a->channel == b->channel && (a->channel <= 14 || !strcmp(a->country, b->country)));
}
