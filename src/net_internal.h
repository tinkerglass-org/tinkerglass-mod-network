// SPDX-License-Identifier: AGPL-3.0-or-later
/* Paths, tools and limits: contract "network" and "wifi". */
#ifndef TG_NETWORK_INTERNAL_H
#define TG_NETWORK_INTERNAL_H

#include <arpa/inet.h>
#include <net/if.h>
#include <signal.h>
#include <stddef.h>
#include <stdlib.h>
#include <sys/types.h>

typedef enum { NET_AP, NET_JOIN } net_mode_t;
typedef enum { CFG_SAVED, CFG_ABSENT, CFG_UNREADABLE } cfg_source_t;

/* where the Wi-Fi radio may scan, join and host (wifi_band.c); both: anywhere the driver allows */
typedef enum { BAND_AUTO, BAND_5LOW, BAND_5, BAND_24 } wifi_band_t;

typedef struct {
    net_mode_t mode;
    cfg_source_t source;
    char ssid[64];
    char psk[96];
    int channel;                /* ap only: channel_5g when set, else channel */
    wifi_band_t band;
    char country[3];            /* a 5 GHz hotspot's regulatory country (hostapd country_code); "" when unset */
} net_cfg_t;

typedef struct {
    char ifname[IFNAMSIZ];
    char ip[INET_ADDRSTRLEN];
} net_addr_t;

/* One kind of link. Each mode names the link that brings it up: ap and join are Wi-Fi; a USB
 * Ethernet link (CDC NCM) would add a mode and an entry here (net_link.c, README "Links"). */
/* What a failed up returns: the goggles' status tells the user what to do where the cause is known */
enum {
    NET_FAIL = -1,            /* anything else: the reason is all there is */
    NET_FAIL_SETTINGS = -2,   /* the settings cannot start a link (a missing network name, a bad password) */
    NET_FAIL_BUSY = -3,       /* DJI's Wi-Fi holds the radio: nothing was touched */
    NET_FAIL_JOIN = -4,       /* the network was not joined in time (wrong password, out of range, not on the band) */
};

typedef struct {
    const char *name;
    /* 0 with the interface and its address, or a NET_FAIL_* with the reason in err and everything undone */
    int (*up)(const net_cfg_t *c, const volatile sig_atomic_t *stop, net_addr_t *a, char *err, size_t n);
    void (*down)(void);
    /* 1 while the link holds for c; 0 with the reason why it no longer does */
    int (*alive)(const net_cfg_t *c, char *why, size_t n);
    /* the interface a holder that died without its teardown had configured (the state file's record): the
     * next down resets it like its own, with the same check for another owner (DJI's Wi-Fi) */
    void (*adopt)(const char *ifname);
} net_link_t;

const net_link_t *link_of(net_mode_t mode);
/* the link of that name (the state file's link=), or NULL */
const net_link_t *link_named(const char *name);
/* every link down, also what an earlier run left; idempotent */
void links_down(void);
const char *mode_name(net_mode_t mode);
net_mode_t mode_parse(const char *s);

#define NET_PATH_MAX 320
#define NET_CONF_MAX 1024

/* The host test (TG_WIFI_HOST_TEST) with $TG_WIFI_DRY_RUN set: commands and signals are appended to that
 * file instead of run; device paths are under $TG_WIFI_ROOT. */
#ifdef TG_WIFI_HOST_TEST
static inline int wifi_dry_run(void) {
    const char *p = getenv("TG_WIFI_DRY_RUN");
    return p && *p;
}
#else
static inline int wifi_dry_run(void) { return 0; }
#endif

/* net_cli.c */
int net_cli(int argc, char **argv);

/* net_ntp.c: sets the goggles' clock over the network joined on ifname. 0 (err: a route that could not be removed, or
 * empty); -1 not set, 1 sent but not confirmed, both with the reason. stop ends it, without its route. */
int net_ntp(const char *ifname, const volatile sig_atomic_t *stop, char *err, size_t n);

/* net_config.c: $TG_CONFIG_FILE (config/network.conf); a missing or malformed value keeps the default.
 * net_config_mode: the settings as they would be in that mode. */
void net_config_mode(net_cfg_t *c, net_mode_t mode);
void net_config(net_cfg_t *c);
int net_cfg_check(const net_cfg_t *c, char *err, size_t n);
int net_cfg_same(const net_cfg_t *a, const net_cfg_t *b);
/* key's value in key=value text (the first line of it); 1 when there */
int cfg_value(const char *text, const char *key, char *out, size_t n);

/* wifi_sys.c */
int net_fail(char *err, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void sys_path(char *out, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void sys_run_path(char *out, size_t n, const char *name);
int sys_read(const char *path, char *buf, size_t n);
int sys_write(const char *path, mode_t mode, const char *text, size_t len);
/* tmp, fsync, rename (link when exclusive): readers see the whole file or the old one. The directory sync after
 * it is best effort: success does not prove the new entry survives a power cut. */
int sys_publish(const char *path, mode_t mode, const char *text, size_t len, int exclusive);
void sys_mkdirs(const char *path, mode_t mode);
int sys_write_conf(const char *path, const char *text, int len, int for_daemon, char *err, size_t n);
/* the daemons' control socket directory; sys_sockets_prepare makes it (once per bring-up), -1 with the reason */
void sys_sockets_dir(char *out, size_t n);
int sys_sockets_prepare(char *err, size_t n);
long long sys_ms(void);
void sys_stop_on(const volatile sig_atomic_t *flag);
int sys_nap(int ms);
void sys_test_pause(const char *name);

enum { RUN_FAILED = -1, RUN_TIMEOUT = -2, RUN_SIGNALED = -3, RUN_STOPPED = -4 };
int sys_run(const char *const argv[], int ms, char *out, size_t n);
int sys_run_stoppable(const char *const argv[], int ms, char *out, size_t n);
int sys_failed(const char *what, int rc, int ms, const char *out, char *err, size_t n);
int sys_step(const char *what, const char *const argv[], int ms, char *err, size_t n);
/* udhcpc's script: commands run in its caller's process group (a kill of the DHCP run reaches them) */
void sys_share_group(void);

pid_t proc_find(const char *comm);
/* start time of pid (clock ticks since boot) in the /proc directory proc; 0 when it is gone */
unsigned long long proc_start(const char *proc, pid_t pid);
int daemon_alive(const char *comm);
int daemon_start(const char *comm, const char *const argv[], char *err, size_t n);
void daemon_pidfile(char *out, size_t n, const char *comm);
/* stops our daemons (by pidfile, proved by name, start time and config); how many were ours */
int daemons_stop(int ms);

/* wifi_iface.c */
int iface_find(char *out, size_t n);
/* the name is one iface_find could pick: interface_prefix + digits, wireless */
int iface_wifi(const char *ifname);
int iface_bring(char *out, size_t n, char *err, size_t en);
int iface_addr(const char *ifname, char *out, size_t n);
int iface_prefix(const char *ifname);
int iface_flush(const char *ifname, char *err, size_t n);
int iface_add(const char *ifname, const char *cidr, char *err, size_t n);
int iface_up(const char *ifname, char *err, size_t n);
void iface_reset(const char *ifname);

/* wifi.c: refuses, touching nothing, while a hostapd or wpa_supplicant runs. alive: the daemon runs and a join
 * is associated (or reassociating for a bounded time) and still inside its band (the firmware roams without
 * asking wpa_supplicant). */
int wifi_up(const net_cfg_t *c, const volatile sig_atomic_t *stop, net_addr_t *a, char *err, size_t n);
void wifi_down(void);
int wifi_alive(const net_cfg_t *c, char *why, size_t n);
void wifi_adopt(const char *ifname);

/* wifi_ap.c, wifi_join.c: a->ifname is set; they set a->ip */
int ap_up(const net_cfg_t *c, net_addr_t *a, char *err, size_t n);
int join_up(const net_cfg_t *c, net_addr_t *a, char *err, size_t n);
int join_keep(void);
/* wpa_supplicant reports wpa_state=COMPLETED */
int join_associated(const char *ifname);
/* the router DHCP named for the joined network; -1 when it named none */
int join_router(const char *ifname, char *out, size_t n);
/* the frequency (MHz) wpa_supplicant reports the join on, 0 when it reports none; lo and hi: the channel it
 * occupies (its width around its centre, signal_poll), else 20 MHz around it */
int join_freq(const char *ifname, int *lo, int *hi);
/* 1 with the link's signal (dBm, signal_poll's AVG_RSSI, else RSSI); 0 without a reading */
int join_rssi(const char *ifname, int *dbm);

/* wifi_band.c: the band setting as frequencies */
#define WIFI_FREQS_MAX 32
const char *band_name(wifi_band_t b);
int band_parse(const char *s, wifi_band_t *out);
/* the frequencies (MHz) band b allows; 0 for auto (no restriction) */
int band_freqs(wifi_band_t b, int out[WIFI_FREQS_MAX]);
int band_allows(wifi_band_t b, int mhz);
int band_allows_span(wifi_band_t b, int mhz, int hi);
/* "5 GHz channels 36 to 48 (5180 to 5240 MHz)" */
const char *band_text(wifi_band_t b);
/* the allowed frequencies separated by sep; 0 chars for auto */
int band_list(wifi_band_t b, char sep, char *out, size_t n);
int chan_freq(int channel);
int freq_chan(int mhz);
/* why a channel from lo to hi MHz is a bad place for the goggles' Wi-Fi (5 GHz: README, Band), or NULL */
const char *band_warning(int lo, int hi, char *out, size_t n);
/* -1 with the reason when `wpa_cli scan_results` shows c->ssid only on channels its band does not allow; else 0 */
int band_seen(const net_cfg_t *c, const char *scan_results, char *err, size_t n);

/* wifi_signal.c: where the radio is and how strong the link is (`network signal`) */
typedef struct {
    char band[4];
    int channel;
    int freq_mhz;
    int lo_mhz, hi_mhz;         /* the occupied channel; 0 when unknown (20 MHz around freq_mhz) */
    int rssi;
    int have_rssi;
    int link_mbps;
    char error[64];
} wifi_signal_t;
/* mode hotspot: the station at peer (an IPv4 address, through the ARP table), else the weakest; join: the access point */
void wifi_signal(const char *mode, const char *ifname, const char *peer, wifi_signal_t *s);
/* signal_poll's FREQUENCY, WIDTH ("80 MHz", "20 MHz (no HT)") and CENTER_FRQ1/2: 0 without a frequency */
int poll_span(const char *text, int *mhz, int *lo, int *hi);

/* wifi_dhcp.c: udhcpc runs this program as its script: the exit status for the event in argv[1], or -1
 * when it is none. The lease it got, in the run dir: "<interface> <address> <seconds> <sys_ms() then> <router>", the router "-" without one. */
#define DHCP_LEASE_FILE "dhcp.lease"
int wifi_dhcp_event(int argc, char **argv);

#endif
