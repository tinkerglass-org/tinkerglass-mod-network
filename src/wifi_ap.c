// SPDX-License-Identifier: AGPL-3.0-or-later
/* ap: hostapd serves the hotspot, dnsmasq hands out addresses (no gateway, no DNS). */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>

#include "net_internal.h"
#include "tg_contract.h"
#include "tg_network_contract.h"

#define DNSMASQ_WAIT_MS 2000

/* The automatic 2.4 GHz channel. The rule was measured with a Screen Cast beside a home network 40 MHz wide (primary
 * channel 3, second half 7): on 3 or 7 itself the two take turns (28 and 27 Mbit/s); on a channel that only overlaps
 * the primary neither hears the other's frames, and both lose them (4 on 1, 13 on 6). */
#define SCAN_MS 5000
#define PICK_MAX 11             /* 12 and 13 are not allowed everywhere */
#define FAINT_DBM (-85)         /* weaker than this, a network neither disturbs a link in the same room nor holds it up */

/* The strongest network of each primary channel (one access point often has several names), and the strongest of those
 * 40 MHz wide whose other half is 4 channels below, above */
typedef struct { int dbm, half[2]; } wifi_heard_t[TG_WIFI_CHANNEL_MAX + 1];

/* second: where the other half is, -4, 4 or 0 */
static void hear(wifi_heard_t on, int ch, int second, int dbm) {
    if (ch < 1 || ch > TG_WIFI_CHANNEL_MAX) return;
    if (dbm > on[ch].dbm) on[ch].dbm = dbm;
    if (second && dbm > on[ch].half[second > 0]) on[ch].half[second > 0] = dbm;
}

static void hear_scan(wifi_heard_t on, const char *scan) {
    int ch = 0, second = 0, freq;
    double dbm = FAINT_DBM;
    for (const char *l = scan; l; l = strchr(l, '\n'), l = l ? l + 1 : NULL) {
        if (!strncmp(l, "BSS ", 4)) {
            hear(on, ch, second, (int)dbm);
            ch = second = 0;
            dbm = FAINT_DBM;
        }
        if (sscanf(l, " freq: %d", &freq) == 1) ch = freq_chan(freq);
        sscanf(l, " signal: %lf", &dbm);
        if (strstr(l, "secondary channel offset: above") == l + strspn(l, "\t *")) second = 4;
        if (strstr(l, "secondary channel offset: below") == l + strspn(l, "\t *")) second = -4;
    }
    hear(on, ch, second, (int)dbm);
}

/* A sender `apart` channels away: on the same channel the two take turns; on the three beside it they only disturb each
 * other, the nearest most. Four apart is 20 MHz, a channel's whole width. */
static int disturbs(int apart) {
    if (apart == 0) return 1;
    return apart < 4 ? 4 - apart : 0;
}

static int channel_cost(const wifi_heard_t on, int ch) {
    int cost = 0;
    for (int i = 1; i <= TG_WIFI_CHANNEL_MAX; i++) {
        const int strength = on[i].dbm - FAINT_DBM;
        cost += 4 * strength * disturbs(abs(ch - i));
        cost += (on[i].half[0] - FAINT_DBM) * disturbs(abs(ch - (i - 4)));
        cost += (on[i].half[1] - FAINT_DBM) * disturbs(abs(ch - (i + 4)));
    }
    return cost;
}

/* DJI's 2.4 GHz module for its remotes, which no scan shows: it hops at 2460 to 2472 MHz (its log, measured), with or
 * without a remote, and on 11 4 of 16 first joins failed. While its service runs it counts as a strong network on 12. */
#define MODULE_CHANNEL 12
#define MODULE_DBM (-30)
static int dji_module_on(void) {
    const char *argv[] = { TG_WIFI_GETPROP, TG_WIFI_GFSK_SERVICE, NULL };
    char v[64] = "";
    return sys_run_stoppable(argv, 1000, v, sizeof v) || strncmp(v, "stopped", 7);
}

/* Before hostapd: this driver finds nothing while it is an access point. Of equal channels the first here. */
static int ap_channel(const char *ifname) {
    static const int channels[PICK_MAX] = { 1, 6, 11, 2, 3, 4, 5, 7, 8, 9, 10 };
    static char scan[65536];
    wifi_heard_t on;
    const char *argv[32] = { TG_WIFI_IW, "dev", ifname, "scan", "freq" };
    char freqs[TG_WIFI_CHANNEL_MAX][8], err[160], costs[160] = "";
    for (int i = 0; i <= TG_WIFI_CHANNEL_MAX; i++) on[i].dbm = on[i].half[0] = on[i].half[1] = FAINT_DBM;
    for (int i = 0; i < TG_WIFI_CHANNEL_MAX; i++) {
        snprintf(freqs[i], sizeof freqs[i], "%d", chan_freq(i + 1));
        argv[5 + i] = freqs[i];
    }
    const int scanned = !iface_up(ifname, err, sizeof err) && !sys_run_stoppable(argv, SCAN_MS, scan, sizeof scan);
    if (scanned) hear_scan(on, scan);
    const int module = dji_module_on();
    if (module) hear(on, MODULE_CHANNEL, 0, MODULE_DBM);
    int best = channels[0];
    for (int i = 0; i < PICK_MAX; i++) {
        const int cost = channel_cost(on, channels[i]);
        const size_t len = strlen(costs);
        snprintf(costs + len, sizeof costs - len, " %d:%d", channels[i], cost);
        if (cost < channel_cost(on, best)) best = channels[i];
    }
    net_log("wifi hotspot: channel %d, the least disturbed (%s, DJI's 2.4 GHz module %s;%s)", best,
            scanned ? "scanned" : "the scan failed", module ? "on" : "silent", costs);
    return best;
}

/* hostapd refuses a 5 GHz channel in the world regulatory domain the driver starts in; a country lifts that */
static int hostapd_conf(char *buf, size_t n, const char *ifname, const char *sock, const net_cfg_t *c) {
    const char *wpa = *c->psk ? "wpa=2\nwpa_key_mgmt=WPA-PSK\nrsn_pairwise=CCMP\nwpa_passphrase=" : "";
    char five[48] = "";
    if (c->channel > 14) snprintf(five, sizeof five, "country_code=%s\nieee80211d=1\n", c->country);
    return snprintf(buf, n,
                    "interface=%s\ndriver=nl80211\nctrl_interface=%s\nssid=%s\nhw_mode=%s\nchannel=%d\n%s"
                    "ieee80211n=1\nwmm_enabled=1\nauth_algs=1\n%s%s%s",
                    ifname, sock, c->ssid, *five ? "a" : "g", c->channel, five, wpa, c->psk,
                    *c->psk ? "\n" : "");
}

static int start_hostapd(const net_cfg_t *c, const char *ifname, const char *sock, char *err, size_t n) {
    char conf[NET_PATH_MAX], text[NET_CONF_MAX];
    sys_run_path(conf, sizeof conf, "hostapd.conf");
    if (sys_write_conf(conf, text, hostapd_conf(text, sizeof text, ifname, sock, c), 1, err, n)) return -1;
    if (iface_flush(ifname, err, n)) return -1;
    const char *argv[] = { TG_WIFI_HOSTAPD, "-B", conf, NULL };
    return daemon_start("hostapd", argv, err, n);
}

/* state=ENABLED at the start of a line (the ssid[0]= line may hold any text); when hostapd_cli never answers,
 * carry on */
static int wait_enabled(const char *ifname, const char *sock, char *err, size_t n) {
    char st[512], state[64] = "no state";
    const char *argv[] = { TG_WIFI_HOSTAPD_CLI, "-p", sock, "-s", sock, "-i", ifname, "status", NULL };
    long long end = sys_ms() + TG_WIFI_AP_WAIT_MS;
    int answered = 0;
    for (;;) {
        if (sys_run(argv, 1000, st, sizeof st) == 0) {
            char v[48];
            answered = 1;
            if (cfg_value(st, "state", v, sizeof v)) {
                if (!strcmp(v, "ENABLED")) return 0;
                snprintf(state, sizeof state, "state=%s", v);
            }
        }
        if (!daemon_alive("hostapd"))
            return net_fail(err, n, "hostapd exited right after starting (its log: logcat -s hostapd)");
        if (sys_ms() >= end)
            return answered ? net_fail(err, n, "hostapd did not reach ENABLED within %d s (%s)", TG_WIFI_AP_WAIT_MS / 1000, state) : 0;
        if (sys_nap(250)) return net_fail(err, n, "interrupted");
    }
}

static int set_address(const char *ifname, char *err, size_t n) {
    char cidr[32];
    snprintf(cidr, sizeof cidr, "%s/%d", TG_WIFI_AP_ADDRESS, TG_WIFI_AP_PREFIX);
    return iface_flush(ifname, err, n) || iface_add(ifname, cidr, err, n) || iface_up(ifname, err, n) ? -1 : 0;
}

static int start_dnsmasq(const char *ifname, char *err, size_t n) {
    char conf[NET_PATH_MAX], leases[NET_PATH_MAX], pid[NET_PATH_MAX], text[NET_CONF_MAX];
    sys_run_path(conf, sizeof conf, "dnsmasq.conf");
    sys_run_path(leases, sizeof leases, "dnsmasq.leases");
    daemon_pidfile(pid, sizeof pid, "dnsmasq");
    int len = snprintf(text, sizeof text,
                       "interface=%s\nbind-interfaces\nport=0\nuser=root\ndhcp-authoritative\nno-resolv\nno-hosts\n"
                       "dhcp-range=%s,%s,%s,%s\ndhcp-option=3\ndhcp-option=6\ndhcp-leasefile=%s\npid-file=%s\n",
                       ifname, TG_WIFI_DHCP_FIRST, TG_WIFI_DHCP_LAST, TG_WIFI_AP_NETMASK, TG_WIFI_DHCP_LEASE, leases, pid);
    if (sys_write_conf(conf, text, len, 0, err, n)) return -1;
    const char *argv[] = { TG_WIFI_DNSMASQ, "-C", conf, NULL };
    return daemon_start("dnsmasq", argv, err, n);
}

/* what the host test cannot see: hostapd and dnsmasq stay up, the address is there */
static int check_running(const char *ifname, char *err, size_t n) {
    long long end = sys_ms() + DNSMASQ_WAIT_MS;
    while (!daemon_alive("dnsmasq")) {
        if (sys_ms() >= end) return net_fail(err, n, "dnsmasq is not running after start");
        if (sys_nap(100)) return net_fail(err, n, "interrupted");
    }
    if (!daemon_alive("hostapd")) return net_fail(err, n, "hostapd exited during setup (its log: logcat -s hostapd)");
    char got[INET_ADDRSTRLEN];
    if (iface_addr(ifname, got, sizeof got) < 0 || strcmp(got, TG_WIFI_AP_ADDRESS))
        return net_fail(err, n, "%s does not have %s after setup", ifname, TG_WIFI_AP_ADDRESS);
    return 0;
}

int ap_up(const net_cfg_t *c, net_addr_t *a, char *err, size_t n) {
    const char *ifname = a->ifname;
    char sock[NET_PATH_MAX];
    net_cfg_t run = *c;
    sys_sockets_dir(sock, sizeof sock);
    if (!run.channel) run.channel = ap_channel(ifname);
    if (start_hostapd(&run, ifname, sock, err, n) || wait_enabled(ifname, sock, err, n) || set_address(ifname, err, n) ||
        start_dnsmasq(ifname, err, n) || (!wifi_dry_run() && check_running(ifname, err, n)))
        return -1;
    snprintf(a->ip, sizeof a->ip, "%s", TG_WIFI_AP_ADDRESS);
    return 0;
}
