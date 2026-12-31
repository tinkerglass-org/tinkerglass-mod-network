// SPDX-License-Identifier: AGPL-3.0-or-later
/* `up` brings a link up, then leaves a process of the same name behind (the holder, its pid in the state
 * file) that takes it down on SIGTERM (`down`, or tgd stopping the session) or when the link's daemon dies.
 * State file format and exit codes: README. */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "net_internal.h"
#include "tg_contract.h"
#include "tg_network_contract.h"
#include "tg_status.h"

enum { EXIT_FAIL = 1, EXIT_USAGE = 2 };
enum { ST_NONE, ST_STARTING, ST_UP, ST_STOPPING };
/* the new holder's answer when it could not take the lock at all: never a start time */
#define NOT_TAKEN ULLONG_MAX

typedef struct {
    int kind;
    char link[16];
    char mode[8];
    long pid;
    unsigned long long start;
    long starter_pid;
    unsigned long long starter_start;
    char ifname[IFNAMSIZ];
    char address[INET_ADDRSTRLEN];
    char ssid[64];
    long since;
    char band[8];               /* the Wi-Fi band setting the link came up with */
    char country[3];
} state_t;

static volatile sig_atomic_t g_stop;
static FILE *g_log;

static void status_publish(int measure);
static void status_failed(const char *value, const char *why, int exclusive);

static void on_term(int sig) { (void)sig; g_stop = 1; }

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...) {
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    fprintf(stderr, "network: %s\n", b);
    if (g_log) {
        fprintf(g_log, "%lld %s\n", (long long)time(NULL), b);
        fflush(g_log);
    }
}

/* never through a symlink planted in the run dir */
static FILE *log_file(int flags) {
    char p[NET_PATH_MAX];
    sys_run_path(p, sizeof p, TG_NETWORK_LOG_FILE);
    int fd = open(p, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC | flags, 0644);
    FILE *f = fd < 0 ? NULL : fdopen(fd, "a");
    if (fd >= 0 && !f) close(fd);
    return f;
}

/* a new startup, reserved under the lock, gets a log of its own; the previous one is kept as .1 */
static void log_rotate(void) {
    char p[NET_PATH_MAX], old[NET_PATH_MAX + 4];
    sys_run_path(p, sizeof p, TG_NETWORK_LOG_FILE);
    snprintf(old, sizeof old, "%s.1", p);
    rename(p, old);
    if (g_log) fclose(g_log);
    g_log = log_file(O_TRUNC);
}

/* appends: an up that waits for or reuses another's startup leaves that startup's log alone (log_rotate); one
 * that has grown past its limit (an up that refuses the settings, downs) is rotated all the same */
static void log_open(void) {
    struct stat st;
    g_log = log_file(O_APPEND);
    if (g_log && fstat(fileno(g_log), &st) == 0 && st.st_size > TG_NETWORK_LOG_MAX_BYTES) log_rotate();
}

static void state_path(char *out, size_t n) { sys_run_path(out, n, TG_NETWORK_STATE_FILE); }

static int same_holder(const state_t *a, const state_t *b) { return a->pid == b->pid && a->start == b->start; }

static int replaced_attempt(const state_t *joined, const state_t *now) {
    long pid = now->starter_pid ? now->starter_pid : now->pid;
    unsigned long long start = now->starter_pid ? now->starter_start : now->start;
    if (!joined->pid || (joined->pid == pid && joined->start == start)) return 0;
    say("another network up (pid %ld) was replaced before its link could be shared", joined->pid);
    return 1;
}

/* the process the state file names, not a later one that got its pid, nor its zombie (proc_start) */
static int proc_is_holder(const state_t *s) {
    char p[64], b[32];
    snprintf(p, sizeof p, "/proc/%ld/comm", s->pid);
    int n = sys_read(p, b, sizeof b);
    if (n <= 0 || !s->start) return 0;
    b[strcspn(b, "\r\n")] = 0;
    return !strcmp(b, TG_NETWORK_MOD) && proc_start("/proc", (pid_t)s->pid) == s->start && kill((pid_t)s->pid, 0) == 0;
}

static int state_read(state_t *s) {
    char p[NET_PATH_MAX], text[1024];
    memset(s, 0, sizeof *s);
    state_path(p, sizeof p);
    if (sys_read(p, text, sizeof text) < 0) return ST_NONE;
    for (char *l = strtok(text, "\n"); l; l = strtok(NULL, "\n")) {
        char *eq = strchr(l, '=');
        if (!eq) continue;
        *eq++ = 0;
        if (!strcmp(l, "state"))
            s->kind = !strcmp(eq, "up") ? ST_UP : !strcmp(eq, "starting") ? ST_STARTING : !strcmp(eq, "stopping") ? ST_STOPPING : ST_NONE;
        else if (!strcmp(l, "link")) snprintf(s->link, sizeof s->link, "%s", eq);
        else if (!strcmp(l, "mode")) snprintf(s->mode, sizeof s->mode, "%s", eq);
        else if (!strcmp(l, "pid")) s->pid = strtol(eq, NULL, 10);
        else if (!strcmp(l, "start")) s->start = strtoull(eq, NULL, 10);
        else if (!strcmp(l, "starter_pid")) s->starter_pid = strtol(eq, NULL, 10);
        else if (!strcmp(l, "starter_start")) s->starter_start = strtoull(eq, NULL, 10);
        else if (!strcmp(l, "interface")) snprintf(s->ifname, sizeof s->ifname, "%s", eq);
        else if (!strcmp(l, "address")) snprintf(s->address, sizeof s->address, "%s", eq);
        else if (!strcmp(l, "ssid")) snprintf(s->ssid, sizeof s->ssid, "%s", eq);
        else if (!strcmp(l, "since")) s->since = strtol(eq, NULL, 10);
        else if (!strcmp(l, "band")) snprintf(s->band, sizeof s->band, "%s", eq);
        else if (!strcmp(l, "country")) snprintf(s->country, sizeof s->country, "%s", eq);
    }
    return s->kind;
}

/* a state whose holder is gone is no state; s keeps what the file said */
static int state_live(state_t *s) {
    int k = state_read(s);
    if (k == ST_NONE || !proc_is_holder(s)) return ST_NONE;
    return k;
}

/* the state file still names me (pid and start time), in any state */
static int state_names(const state_t *me, state_t *cur) { return state_read(cur) != ST_NONE && same_holder(cur, me); }

static const char *kind_name(int k) {
    return k == ST_UP ? "up" : k == ST_STARTING ? "starting" : k == ST_STOPPING ? "stopping" : "down";
}

static int state_text(char *b, size_t n, const state_t *s) {
    return snprintf(b, n, "state=%s\nlink=%s\nmode=%s\npid=%ld\nstart=%llu\ninterface=%s\naddress=%s\nssid=%s\nsince=%ld\nband=%s\ncountry=%s\n",
                    kind_name(s->kind), s->link, s->mode, s->pid, s->start, s->ifname, s->address, s->ssid, s->since, s->band, s->country);
}

static int state_store(const state_t *s, int exclusive) {
    char p[NET_PATH_MAX], text[1024];
    int len = state_text(text, sizeof text, s);
    if (len < 0 || (size_t)len >= sizeof text) return -1;
    if (s->starter_pid) {
        int extra = snprintf(text + len, sizeof text - (size_t)len, "starter_pid=%ld\nstarter_start=%llu\n",
                             s->starter_pid, s->starter_start);
        if (extra < 0 || (size_t)extra >= sizeof text - (size_t)len) return -1;
        len += extra;
    }
    state_path(p, sizeof p);
    int rc = sys_publish(p, 0644, text, (size_t)len, exclusive), e = errno;
    if (rc == 0) status_publish(0);
    errno = e;
    return rc;
}

/* One `up` or `down` at a time decides what the state file means: a stale state is removed and a new one
 * created under this lock, so two callers cannot both reserve the link; the holder publishes itself and marks
 * its teardown under it too. ms: how long to wait (0 one try, -1 no limit); stoppable: a stop gives up.
 * -1 when not taken. */
static int lock_take(int ms, int stoppable) {
    char p[NET_PATH_MAX + 8];
    state_path(p, sizeof p);
    strncat(p, ".lock", sizeof p - strlen(p) - 1);
    int fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    long long end = sys_ms() + ms;
    while (flock(fd, LOCK_EX | LOCK_NB) < 0) {
        if ((errno != EWOULDBLOCK && errno != EINTR) || (stoppable && g_stop) || (ms >= 0 && sys_ms() >= end)) {
            int e = errno;
            close(fd);
            errno = e;
            return -1;
        }
        usleep(20000);
    }
    if (stoppable && g_stop) {      /* a stop during the last wait still means: change nothing */
        close(fd);
        return -1;
    }
    return fd;
}

static void state_unlink(void) {
    char p[NET_PATH_MAX];
    state_path(p, sizeof p);
    unlink(p);
}

static void state_remove(void) {
    state_unlink();
    status_publish(0);
}

static void start_failed(const char *why) {
    status_failed("Could not start", why, 0);
    state_unlink();
}

/* A link that did not come up: the status says what to do where the cause is known (rc, net_link_t's up),
 * the log keeps err. */
static void link_failed(int rc, const net_cfg_t *cfg, const char *err) {
    if (rc == NET_FAIL_SETTINGS && cfg->mode == NET_JOIN && !*cfg->ssid)
        status_failed("Not connected", "Set the network name and password in the web app", 0);
    else if (rc == NET_FAIL_SETTINGS) status_failed("Check the settings", err, 0);
    else if (rc == NET_FAIL_BUSY) status_failed("DJI's Wi-Fi is on", "Turn the goggles' own Wi-Fi off first; nothing was touched", 0);
    else if (rc == NET_FAIL_JOIN) status_failed("Not connected", err, 0);
    else status_failed("Could not start", err, 0);
    state_unlink();
}

static void install_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
}

/* DHCP may have changed the address since the holder last published it. */
static void current_address(state_t *s) {
    if (s->kind == ST_UP && !wifi_dry_run() && iface_addr(s->ifname, s->address, sizeof s->address) < 0)
        s->address[0] = 0;
}

static void print_state(const state_t *s, const char *extra) {
    char b[1024];
    state_text(b, sizeof b, s);
    fputs(b, stdout);
    if (extra) fputs(extra, stdout);
    fflush(stdout);
}

/* Before its teardown the holder makes sure the link is still its own (else a down or a newer up has it:
 * touch nothing) and marks it stopping, so that an up meanwhile waits for the teardown instead of reporting
 * the link. A down that signalled it holds the lock and has marked it already. When the mark cannot be
 * written, *held keeps the lock through the teardown instead: an up then waits for it on the lock. */
static int holder_release(const state_t *me, int *held) {
    long long end = sys_ms() + TG_NETWORK_STOP_WAIT_MS;
    *held = -1;
    for (;;) {
        state_t cur;
        if (!state_names(me, &cur)) return 0;
        if (cur.kind == ST_STOPPING) return 1;
        int lock = lock_take(0, 0);
        if (lock >= 0) {
            int mine = state_names(me, &cur);
            if (mine) {
                cur.kind = ST_STOPPING;
                if (state_store(&cur, 0) < 0) {
                    say("cannot mark the link stopping (%s): holding the state lock while it goes down", strerror(errno));
                    *held = lock;
                    return 1;
                }
            }
            close(lock);
            return mine;
        }
        if (sys_ms() >= end) return 1;
        usleep(20000);
    }
}

/* A link restarted with new settings: the holder hands the state to a new `up` under the lock (state starting,
 * the new process's pid and start time), so a down that comes meanwhile stops it like any up that is starting
 * instead of finding nothing and being undone by it. want: the mode the link was asked for, NULL for the
 * configured one; held: the lock when the holder kept it (holder_release), else -1; was: the configured mode the
 * link came up under. 0 when there is no restart; the caller then removes the state. */
static int restart(const state_t *me, const char *want, int held, net_mode_t was) {
    char self[NET_PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", self, sizeof self - 1);
    if (len <= 0) {
        say("cannot bring the link up with the new settings: %s", strerror(errno));
        return 0;
    }
    self[len] = 0;
    int lock = held >= 0 ? held : lock_take(-1, 1);    /* a down signals me while it holds the lock: then there is no restart */
    if (lock < 0) return 0;
    state_t cur;
    int ok = 0;
    if (!g_stop && state_names(me, &cur)) {
        pid_t pid = fork();
        if (pid == 0) {
            /* with a mode named: the configured mode it came up under, so that a mode change saved meanwhile
             * overrides the name (cmd_up) as it does in hold() */
            char prev[24];
            snprintf(prev, sizeof prev, "--restart=%s", mode_name(was));
            execl(self, TG_NETWORK_MOD, "up", want ? want : "--restart", want ? prev : (char *)NULL, (char *)NULL);
            _exit(127);
        }
        if (pid > 0) {
            state_t next = { .kind = ST_STARTING, .pid = pid, .start = proc_start("/proc", pid), .since = (long)time(NULL) };
            ok = next.start && state_store(&next, 0) == 0;
            if (!ok) kill(pid, SIGKILL);
        }
    }
    if (held < 0) close(lock);
    return ok;
}

/* the address the link has now, published: a DHCP renewal may have changed it */
static void publish_address(state_t *me) {
    char ip[INET_ADDRSTRLEN];
    if (wifi_dry_run() || !me->ifname[0] || iface_addr(me->ifname, ip, sizeof ip) || !strcmp(ip, me->address)) return;
    int lock = lock_take(0, 0);     /* busy: the next poll tries again */
    if (lock < 0) return;
    state_t cur;
    if (state_names(me, &cur) && cur.kind == ST_UP) {
        snprintf(cur.address, sizeof cur.address, "%s", ip);
        if (state_store(&cur, 0) == 0) snprintf(me->address, sizeof me->address, "%s", ip);
    }
    close(lock);
}

/* cfg: the settings the link came up with; asked: the configured ones then; want: the mode `up` named, if any.
 * A change of the configured mode restarts in that mode; otherwise only the running mode's settings count. */
static void hold(const state_t *held, const net_link_t *link, const net_cfg_t *cfg, const net_cfg_t *asked, const char *want) {
    sys_stop_on(&g_stop);
    state_t me = *held;
    long long next = sys_ms() + TG_NETWORK_HOLD_POLL_MS;
    int restarting = 0;
    while (!g_stop) {
        sys_nap(200);
        if (g_stop || sys_ms() < next) continue;
        next = sys_ms() + TG_NETWORK_HOLD_POLL_MS;
        state_t cur;
        if (!state_names(&me, &cur)) _exit(0);
        net_cfg_t now, eff;
        net_config(&now);
        int moved = now.mode != asked->mode;
        eff = now;
        if (!moved && want) net_config_mode(&eff, cfg->mode);
        if (now.source == CFG_UNREADABLE || eff.source == CFG_UNREADABLE ||
            (now.source == CFG_ABSENT && asked->source == CFG_SAVED) || (eff.source == CFG_ABSENT && cfg->source == CFG_SAVED)) {
            say("cannot read the complete network settings, taking the link down");
            break;
        }
        if (moved || !net_cfg_same(cfg, &eff)) {
            restarting = 1;
            if (moved) want = NULL;
            say("%s %s: the settings changed (mode %s), taking it down to bring it up with them", me.link, me.mode,
                mode_name(moved ? now.mode : cfg->mode));
            break;
        }
        char why[160];
        if (!link->alive(cfg, why, sizeof why)) {
            say("%s %s: %s, taking it down", me.link, me.mode, why);
            break;
        }
        publish_address(&me);
        status_publish(1);
    }
    int lock;
    if (holder_release(&me, &lock)) {
        link->down();
        state_t cur;
        if (!(restarting && restart(&me, want, lock, asked->mode)) && state_names(&me, &cur)) state_remove();
    }
    if (lock >= 0) close(lock);
    _exit(0);
}

/* The child publishes itself as the holder under the lock, and only while the state still names the starter.
 * A down that came meanwhile has marked it stopping or removed it and takes the link down itself, and a newer
 * up may own the link by now: then it touches nothing. A failed publication is undone before it answers, so the
 * starter stays the owner until the rollback is done. A down holds the lock while it waits for the starter, and
 * the starter waits for this answer: a reservation that is no longer the starter's is answered without the lock.
 * -2 when the lock cannot be taken at all: nothing is published or undone without it, the starter undoes its own. */
static int handoff(const state_t *mine, const state_t *starter, const net_link_t *link) {
    int lock;
    state_t cur;
    sys_test_pause("handoff");
    while ((lock = lock_take(0, 0)) < 0) {
        if (errno != EWOULDBLOCK && errno != EINTR) return -2;
        if (state_read(&cur) != ST_STARTING || !same_holder(&cur, starter)) return -1;
        usleep(20000);
    }
    int ours = state_read(&cur) == ST_STARTING && same_holder(&cur, starter);
    int rc = ours && state_store(mine, 0) == 0 ? 0 : -1;
    if (rc && ours) {
        link->down();
        start_failed("cannot publish the link holder");
    }
    close(lock);
    return rc;
}

/* The child died before it answered: whatever it brought up or published is undone, unless the state names
 * someone else by now. */
static void handoff_lost(pid_t child, const state_t *starter, const net_link_t *link) {
    waitpid(child, NULL, 0);
    int lock = lock_take(TG_NETWORK_STOP_WAIT_MS, 0);
    if (lock < 0) return;
    state_t cur;
    int k = state_read(&cur);
    if (k == ST_NONE || same_holder(&cur, starter) || cur.pid == child) {
        link->down();
        start_failed("the process that holds the link up did not start");
    }
    close(lock);
}

/* Both modes default to 2.4 GHz (README, Band): a 5 GHz choice saved before they did is set back, once.
 * The mark gets its name only when that is done: an attempt that fails or is killed is made again by the next
 * up. It is written first: when it cannot be, nothing is set back, rather than every up doing it again.
 * note: what was done, for the log of this startup. */
static void band_reset_once(char *note, size_t n) {
    char mark[NET_PATH_MAX], pending[NET_PATH_MAX + 8], tgd[NET_PATH_MAX];
    sys_path(mark, sizeof mark, "%s/" TG_NETWORK_MOD "/" TG_NETWORK_BAND_RESET_MARK, TG_PATH_DATA);
    if (access(mark, F_OK) == 0) return;
    net_cfg_t c;
    net_config_mode(&c, NET_AP);        /* the hotspot's channel; the join band is read in either mode */
    if (c.source == CFG_UNREADABLE) return;
    snprintf(pending, sizeof pending, "%s.new", mark);
    int fd = open(pending, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) return;
    close(fd);
    sys_path(tgd, sizeof tgd, "%s/" TG_FILE_TGD, TG_PATH_CURRENT);
    const char *argv[7] = { tgd, "config", "set", TG_NETWORK_MOD };
    int args = 4;
    if (c.channel > 14) argv[args++] = "hotspot_5g=0";
    if (c.band != BAND_24) argv[args++] = "band=24";
    if (args > 4) {
        sys_stop_on(&g_stop);
        int rc = sys_step("setting a saved 5 GHz choice back to 2.4 GHz", argv, TG_WIFI_CMD_MS, note, n);
        sys_stop_on(NULL);
        if (rc) return;
        snprintf(note, n, "a 5 GHz choice saved before 2.4 GHz became the default was set back to 2.4 GHz");
    }
    rename(pending, mark);
}

/* 0 and the state printed; 1 failed. restart: the holder of a link whose settings changed
 * reserved the state for this process (hold); a down has cancelled it when the state names someone else. was:
 * with a restart of a named mode, the configured mode the old link came up under, else -1. */
static int cmd_up(const char *want, int restarting, int was) {
    net_cfg_t cfg;
    state_t s;
    install_handlers();
    log_open();
    char dir[NET_PATH_MAX], reset[400] = "";
    sys_run_path(dir, sizeof dir, "");
    sys_mkdirs(dir, 0771);
    state_t joined = {0};
    for (int tries = 0;; tries++) {
        int lock = lock_take(-1, 1);
        if (lock < 0) {
            char why[160];
            snprintf(why, sizeof why, "cannot lock the network state: %s", strerror(errno));
            say("%s", g_stop ? "stopped" : why);
            if (!g_stop) status_failed("Could not start", why, 1);
            return EXIT_FAIL;
        }
        const state_t self = { .pid = getpid(), .start = proc_start("/proc", getpid()) };
        int reserved = 0;
        if (restarting) {
            reserved = state_read(&s) == ST_STARTING && self.start && same_holder(&s, &self);
            if (!reserved) {
                close(lock);
                say("not brought up again with the new settings: a network down came first");
                return EXIT_FAIL;
            }
            restarting = 0;
        } else {
            int k = state_live(&s);
            if (k != ST_NONE && replaced_attempt(&joined, &s)) {
                close(lock);
                return EXIT_FAIL;
            }
            if (k == ST_UP) {
                current_address(&s);
                close(lock);
                if (want && strcmp(want, s.mode)) {
                    say("already up as %s: run `network down` before `network up %s`", s.mode, want);
                    return EXIT_FAIL;
                }
                if (!s.address[0]) {
                    say("%s has no IPv4 address", s.ifname);
                    return EXIT_FAIL;
                }
                print_state(&s, "changed=0\n");
                return 0;
            }
            if (k == ST_STARTING || k == ST_STOPPING) {
                if (!joined.pid && k == ST_STARTING) joined = s;
                close(lock);
                sys_test_pause("up.wait");
                long long end = sys_ms() + TG_NETWORK_UP_MS;
                int last = k;
                long other = s.pid;
                for (;;) {
                    k = state_live(&s);
                    if (k != ST_NONE && replaced_attempt(&joined, &s)) return EXIT_FAIL;
                    if (k != ST_STARTING && k != ST_STOPPING) break;
                    last = k;
                    if (!joined.pid && k == ST_STARTING) joined = s;
                    other = s.pid;
                    if (g_stop || sys_ms() >= end) break;
                    sys_nap(200);
                }
                if (g_stop) return EXIT_FAIL;
                if (k == ST_STARTING || k == ST_STOPPING) {
                    say("another network up or down (pid %ld) did not finish within %d s", other, TG_NETWORK_UP_MS / 1000);
                    return EXIT_FAIL;
                }
                if (k == ST_NONE && joined.pid) {
                    say(last == ST_STARTING ? "another network up (pid %ld) did not bring the link up (the log says why)"
                                            : "another network up (pid %ld) was taken down by a network down", other);
                    return EXIT_FAIL;
                }
                continue;
            }
        }
        if (joined.pid) {
            close(lock);
            say("the link another network up brought up went down again before it could be shared");
            return EXIT_FAIL;
        }
        if (tries > 20) {
            status_failed("Could not start", "cannot reserve the network state", 0);
            say("cannot reserve the network state");
            close(lock);
            return EXIT_FAIL;
        }
        band_reset_once(reset, sizeof reset);
        net_config(&cfg);
        /* the configured mode changed since the old link came up: as in hold(), that overrides the named mode */
        if (was >= 0 && cfg.mode != (net_mode_t)was) want = NULL;
        was = -1;
        const net_cfg_t asked = cfg;
        if (want && cfg.source != CFG_UNREADABLE) net_config_mode(&cfg, mode_parse(want));
        const net_link_t *link = link_of(cfg.mode);
        state_t mine = { .kind = ST_STARTING, .pid = self.pid, .start = self.start, .since = (long)time(NULL) };
        snprintf(mine.link, sizeof mine.link, "%s", link->name);
        snprintf(mine.mode, sizeof mine.mode, "%s", mode_name(cfg.mode));
        snprintf(mine.ssid, sizeof mine.ssid, "%s", cfg.ssid);
        snprintf(mine.band, sizeof mine.band, "%s", band_name(cfg.mode == NET_JOIN ? cfg.band : BAND_AUTO));
        if (reserved && state_store(&mine, 0) < 0) {
            int e = errno;
            start_failed("cannot write the network state");
            close(lock);
            say("cannot write the network state: %s", strerror(e));
            return EXIT_FAIL;
        }
        if (!reserved && state_store(&mine, 1) < 0) {
            int e = errno;
            state_t other;
            if (e == EEXIST && state_live(&other) == ST_NONE) state_remove();
            if (e != EEXIST) status_failed("Could not start", "cannot write the network state", 0);
            close(lock);
            if (e == EEXIST) continue;
            say("cannot write the network state: %s", strerror(e));
            return EXIT_FAIL;
        }
        log_rotate();
        if (reset[0]) say("%s", reset);
        close(lock);
        const state_t starter = mine;
        char err[400];
        net_addr_t addr;
        int rc = link->up(&cfg, &g_stop, &addr, err, sizeof err);
        if (rc == 0 && g_stop) {
            link->down();
            rc = -1;
        }
        if (rc) {
            say("%s", g_stop ? "stopped while the link came up" : err);
            if (g_stop) state_remove();
            else link_failed(rc, &cfg, err);
            return EXIT_FAIL;
        }
        snprintf(mine.ifname, sizeof mine.ifname, "%s", addr.ifname);
        snprintf(mine.address, sizeof mine.address, "%s", addr.ip);
        if (cfg.mode == NET_AP && cfg.channel > 14) memcpy(mine.country, cfg.country, sizeof mine.country);
        mine.kind = ST_UP;
        mine.starter_pid = starter.pid;
        mine.starter_start = starter.start;
        /* From here a stop must reach whoever holds the link: block it, so it is neither lost in the fork nor
         * missed between the check and the handoff, and act on it once the holder runs. */
        sigset_t stopsig, before;
        sigemptyset(&stopsig);
        sigaddset(&stopsig, SIGTERM);
        sigaddset(&stopsig, SIGINT);
        sigprocmask(SIG_BLOCK, &stopsig, &before);
        if (g_stop) {
            link->down();
            state_remove();
            say("stopped while the link came up");
            return EXIT_FAIL;
        }
        int pfd[2];
        if (pipe2(pfd, O_CLOEXEC) < 0) {
            int e = errno;
            link->down();
            start_failed("cannot open the link holder's pipe");
            say("pipe: %s", strerror(e));
            return EXIT_FAIL;
        }
        pid_t pid = fork();
        if (pid < 0) {
            int e = errno;
            link->down();
            start_failed("cannot start the link holder");
            say("fork: %s", strerror(e));
            return EXIT_FAIL;
        }
        if (pid == 0) {
            setsid();
            int nul = open("/dev/null", O_RDWR | O_CLOEXEC);
            if (nul >= 0) {
                dup2(nul, 0);
                dup2(nul, 1);
                dup2(nul, 2);
                if (nul > 2) close(nul);
            }
            mine.pid = getpid();
            mine.start = proc_start("/proc", getpid());
            /* the answer is the holder's start time, 0 when it undid the link, NOT_TAKEN when the starter must */
            int h = mine.start ? handoff(&mine, &starter, link) : -1;
            unsigned long long ack = h == 0 ? mine.start : h == -2 ? NOT_TAKEN : 0;
            if (!mine.start) link->down();
            if (write(pfd[1], &ack, sizeof ack) < 0) {}
            close(pfd[1]);
            if (ack == 0 || ack == NOT_TAKEN) _exit(1);
            /* a stop that arrived since the fork is delivered here and ends hold() at once */
            sigprocmask(SIG_SETMASK, &before, NULL);
            hold(&mine, link, &cfg, &asked, want);
        }
        close(pfd[1]);
        unsigned long long holder = 0;
        ssize_t got;
        while ((got = read(pfd[0], &holder, sizeof holder)) < 0 && errno == EINTR) {}
        close(pfd[0]);
        if (holder == NOT_TAKEN) {
            /* no process can take the lock now, so nobody else can have reserved or released the link meanwhile */
            waitpid(pid, NULL, 0);
            link->down();
            state_t cur;
            if (state_read(&cur) != ST_NONE && same_holder(&cur, &starter)) start_failed("cannot lock the network state to hand the link over");
            say("cannot lock the network state to hand the link over: it was taken down again");
            return EXIT_FAIL;
        }
        if (got == (ssize_t)sizeof holder && !holder) {
            /* Cancelled by a down (it marked the state stopping and waits for this process under the lock, so no
             * replacement can exist yet), or the holder undid it already: only this process knows the interface. */
            state_t cur;
            waitpid(pid, NULL, 0);
            int k = state_read(&cur);
            if (k != ST_NONE && same_holder(&cur, &starter)) {
                link->down();
                if (k == ST_STARTING) start_failed("cannot identify the link holder");
            }
            say("the link was taken down before it was handed over (a network down, or the log says why)");
            return EXIT_FAIL;
        }
        if (got != (ssize_t)sizeof holder) {
            handoff_lost(pid, &starter, link);
            say("the process that holds the link up did not start");
            return EXIT_FAIL;
        }
        sigprocmask(SIG_SETMASK, &before, NULL);       /* a stop that came meanwhile is delivered now */
        if (g_stop) {
            kill(pid, SIGTERM);        /* the holder takes the link down; wait for it so nothing is left behind */
            for (long long end = sys_ms() + TG_NETWORK_STOP_WAIT_MS; sys_ms() < end && waitpid(pid, NULL, WNOHANG) == 0;) usleep(50000);
            say("stopped while the link came up");
            return EXIT_FAIL;
        }
        mine.pid = pid;
        mine.start = holder;
        say("up %s %s on %s, address %s", mine.link, mine.mode, mine.ifname, mine.address);
        print_state(&mine, "changed=1\n");
        return 0;
    }
}

/* want: release only the link that holder (pid and start time, as `up` printed them) still holds; NULL: the
 * link, whoever holds it. The check is made under the lock, so a replacement link is never taken down. */
static int cmd_down(const state_t *want) {
    state_t s;
    install_handlers();
    log_open();
    int lock = lock_take(-1, 1);
    if (lock < 0 && g_stop) {
        say("stopped while waiting for another network up or down: nothing changed");
        return EXIT_FAIL;
    }
    /* without a run directory there is no state and no link of ours; anything else unlocked could undo a
     * replacement link that came up meanwhile */
    if (lock < 0 && errno == ENOENT) {
        puts(want ? "changed=0" : "already down");
        return 0;
    }
    if (lock < 0) {
        say("cannot lock the network state: %s: nothing changed", strerror(errno));
        return EXIT_FAIL;
    }
    int k = state_live(&s);
    if (want && (k == ST_NONE || !same_holder(&s, want))) {
        if (k == ST_NONE) say("no link is up: nothing to release");
        else say("the link is held by %ld:%llu now, not %ld:%llu: left up", s.pid, s.start, want->pid, want->start);
        close(lock);
        puts("changed=0");
        return 0;
    }
    if (k != ST_NONE) {
        /* Without the mark a holder taking over (handoff) could not tell its reservation is cancelled and would
         * wait for this lock while its starter waits for it: change nothing instead */
        sys_test_pause("down.mark");
        if (k != ST_STOPPING) {
            s.kind = ST_STOPPING;
            if (state_store(&s, 0) < 0) {
                say("cannot mark the link stopping (%s): nothing changed", strerror(errno));
                close(lock);
                return EXIT_FAIL;
            }
        }
        /* the identity is checked again right before each signal: the stopping mark was synced to flash between */
        if (proc_is_holder(&s)) kill((pid_t)s.pid, SIGTERM);
        long long end = sys_ms() + TG_NETWORK_STOP_WAIT_MS;
        while (proc_is_holder(&s) && sys_ms() < end) usleep(50000);
        if (proc_is_holder(&s)) kill((pid_t)s.pid, SIGKILL);
    }
    /* A holder removes the state once its teardown is done; one killed (here, or by a session stop) before it
     * left its interface configured: it is reset here, as after a holder that died. Nobody can have configured
     * it since: this down holds the lock. */
    state_t after;
    if (k != ST_NONE && !(state_read(&after) != ST_NONE && same_holder(&after, &s))) s.ifname[0] = 0;
    if (s.kind != ST_NONE && s.ifname[0]) {
        const net_link_t *l = link_named(s.link);
        if (l) l->adopt(s.ifname);
    }
    links_down();
    state_remove();
    close(lock);
    puts(want ? "changed=1" : k != ST_NONE ? "down" : "already down");
    return 0;
}

/* --holder=<pid>:<start> */
static int parse_holder(const char *arg, state_t *want) {
    static const char opt[] = "--holder=";
    memset(want, 0, sizeof *want);
    if (strncmp(arg, opt, sizeof opt - 1)) return -1;
    const char *p = arg + sizeof opt - 1;
    char *end;
    if (!isdigit((unsigned char)*p)) return -1;
    want->pid = strtol(p, &end, 10);
    if (*end != ':' || !isdigit((unsigned char)end[1])) return -1;
    p = end + 1;
    want->start = strtoull(p, &end, 10);
    return *end || want->pid <= 1 || !want->start ? -1 : 0;
}

static void json_text(const char *k, const char *v, const char *sep) {
    if (!*v) {
        printf("\"%s\":null%s", k, sep);
        return;
    }
    printf("\"%s\":\"", k);
    for (const unsigned char *p = (const unsigned char *)v; *p; p++) {
        if (*p == '"' || *p == '\\') printf("\\%c", *p);
        else if (*p < 0x20) printf("\\u%04x", *p);
        else putchar(*p);
    }
    printf("\"%s", sep);
}

static void json_int(const char *k, int has, long v) {
    if (has) printf("\"%s\":%ld,", k, v);
    else printf("\"%s\":null,", k);
}

/* the band the link came up with (the state's), else the configured one */
static wifi_band_t band_now(const state_t *s, const net_cfg_t *cfg) {
    wifi_band_t b = cfg->band;
    if (s->kind != ST_NONE) band_parse(s->band, &b);
    return b;
}

/* the radio's place: the band setting, what it allows (null: anything), where it is and why that is a bad place */
static void json_band(wifi_band_t b, const wifi_signal_t *g) {
    int f[WIFI_FREQS_MAX], n = band_freqs(b, f);
    char warn[160];
    json_text("band_setting", band_name(b), ",");
    if (n) {
        printf("\"allowed_mhz\":[");
        for (int i = 0; i < n; i++) printf("%s%d", i ? "," : "", f[i]);
        printf("],");
    } else {
        printf("\"allowed_mhz\":null,");
    }
    json_text("band", g->band, ",");
    json_int("channel", g->channel > 0, g->channel);
    json_int("freq_mhz", g->freq_mhz > 0, g->freq_mhz);
    json_text("band_warning", g->freq_mhz > 0 && band_warning(g->lo_mhz, g->hi_mhz, warn, sizeof warn) ? warn : "", ",");
}

static int is_wifi(const state_t *s) { return s->kind == ST_UP && !strcmp(s->link, "wifi"); }

/* dnsmasq.leases: "<expiry> <mac> <ip> <hostname|*> <client id>"; the name it has for ip, "" without one */
static void lease_name(const char *leases, const char *ip, char *out, size_t n) {
    out[0] = 0;
    for (const char *l = leases; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
        char a[INET_ADDRSTRLEN], host[48];
        if (sscanf(l, "%*s %*s %15s %47s", a, host) == 2 && !strcmp(a, ip) && strcmp(host, "*")) {
            snprintf(out, n, "%s", host);
            return;
        }
    }
}

/* the hotspot's devices as status lines (complete ARP rows on its interface, named from the DHCP leases);
 * how many there are */
static int ap_devices(const char *ifname, char *out, size_t n) {
    char p[NET_PATH_MAX], arp[4096], leases[2048];
    size_t at = 0;
    int count = 0;
    out[0] = 0;
    sys_run_path(p, sizeof p, "dnsmasq.leases");
    if (sys_read(p, leases, sizeof leases) < 0) leases[0] = 0;
    sys_path(p, sizeof p, "%s", TG_WIFI_PROC_ARP);
    if (sys_read(p, arp, sizeof arp) <= 0) return 0;
    for (char *save = NULL, *l = strtok_r(arp, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        char ip[48], flags[16], dev[32], name[48];
        if (sscanf(l, "%47s %*s %15s %*s %*s %31s", ip, flags, dev) != 3 || strcmp(dev, ifname) ||
            !(strtoul(flags, NULL, 16) & 2))
            continue;
        lease_name(leases, ip, name, sizeof name);
        int k = count++ < TG_HOME_PEERS ? snprintf(out + at, n - at, "device=%s\t%s\n", ip, name) : 0;
        if (k > 0 && (size_t)k < n - at) at += (size_t)k;
        else out[at] = 0;
    }
    return count;
}

static int signal_bars(int dbm) { return dbm >= -55 ? 4 : dbm >= -65 ? 3 : dbm >= -75 ? 2 : 1; }

/* Home's row and card, the LIVE footer and the pills (mod.json home, tg_status.h). Whoever changes the state
 * publishes it; the holder also each poll, with measure set: only it asks the radio for the signal, never under
 * the state lock. Down: no file, so Home shows the idle reading and grey pills. */
static void status_publish(int measure) {
    char p[NET_PATH_MAX], text[TG_HOME_STATUS_MAX], old[TG_HOME_STATUS_MAX], devices[1024];
    state_t s;
    int k = state_live(&s), n;
    sys_run_path(p, sizeof p, TG_HOME_STATUS);
    if (k == ST_NONE) {
        unlink(p);
        return;
    }
    if (!*s.mode) {     /* a restart's reservation names no mode yet */
        net_cfg_t cfg;
        net_config(&cfg);
        snprintf(s.mode, sizeof s.mode, "%s", mode_name(cfg.mode));
    }
    const int ap = !strcmp(s.mode, "hotspot");
    const char *net = ap ? "router" : "signal", *addr = *s.address ? s.address : "no address yet";
    /* the state of a hotspot has a country only on 5 GHz; that of a join has its band setting */
    int five = s.country[0] != 0;
    if (!ap) five = strcmp(s.band, band_name(BAND_24)) != 0;
    /* right after the address: the line is cut after about 28 characters on Home and 65 on the mod's page
     * (seen on Goggles 3) */
    const char *warn = five ? "  ·  5 GHz may disturb DJI and analog" : "";
    if (k == ST_UP && ap) {
        const char *tone = five ? "amber" : "green";
        int nd = ap_devices(s.ifname, devices, sizeof devices);
        n = snprintf(text, sizeof text,
                     "pid=%ld\nstart=%llu\ntone=%s\nvalue=%s\ndetail=%s%s  ·  %d device%s\nshort=Hotspot\ntag=AP\n"
                     "glyph=router\npill=router %s -\npill=person %s %d\n%s",
                     s.pid, s.start, tone, s.ssid, addr, warn, nd, nd == 1 ? "" : "s", tone, nd ? "green" : "grey", nd,
                     devices);
    } else if (k == ST_UP) {
        int rssi = 0, have = measure && is_wifi(&s) && join_rssi(s.ifname, &rssi);
        int bars = have ? signal_bars(rssi) : 0;
        const char *tone = have && rssi < TG_NETWORK_WEAK_DBM ? "amber" : "green";
        if (five) tone = "amber";
        char dbm[24] = "";
        if (have) snprintf(dbm, sizeof dbm, "  ·  %d dBm", rssi);
        n = snprintf(text, sizeof text,
                     "pid=%ld\nstart=%llu\ntone=%s\nvalue=%s\ndetail=%s%s%s\nshort=Joined\ntag=JOIN\nglyph=signal\nlevel=%d\n"
                     "pill=signal %s - %d\npill=person grey -\n",
                     s.pid, s.start, tone, s.ssid, addr, warn, dbm, bars, tone, bars);
    } else {
        int starting = k == ST_STARTING;
        n = snprintf(text, sizeof text,
                     "pid=%ld\nstart=%llu\ntone=amber\nvalue=%s\ndetail=%s\nshort=%s\nglyph=%s\npill=%s amber -\n"
                     "pill=person grey -\n",
                     s.pid, s.start, !starting ? "Turning off…" : ap ? "Starting the hotspot…" : "Joining…", s.ssid,
                     starting ? "Starting" : "Stopping", net, net);
    }
    if (n < 0 || (size_t)n >= sizeof text) return;
    if (sys_read(p, old, sizeof old) == n && !strcmp(old, text)) return;
    tg_status_store(p, text);
}

static void status_failed(const char *value, const char *why, int exclusive) {
    sys_test_pause("home.fail");
    char p[NET_PATH_MAX], text[TG_HOME_STATUS_MAX], detail[TG_STATUS_TEXT];
    snprintf(detail, sizeof detail, "%.*s", (int)sizeof detail - 1, why);
    for (char *c = detail; *c; c++)
        if ((unsigned char)*c < 0x20) *c = ' ';
    int n = snprintf(text, sizeof text,
                     "tone=red\nvalue=%s\ndetail=%s\nshort=Failed\ntag=ERROR\nglyph=signal\npill=signal red -\n"
                     "pill=person grey -\n",
                     value, detail);
    if (n < 0 || (size_t)n >= sizeof text) return;
    sys_run_path(p, sizeof p, TG_HOME_STATUS);
    sys_publish(p, 0644, text, (size_t)n, exclusive);
}

static int cmd_status(int json) {
    state_t s;
    net_cfg_t cfg;
    int k = state_live(&s);
    if (k == ST_NONE) memset(&s, 0, sizeof s);
    s.kind = k;
    current_address(&s);
    net_config(&cfg);
    const char *configured = cfg.source == CFG_UNREADABLE ? "" : mode_name(cfg.mode);
    if (!json) {
        char extra[64];
        snprintf(extra, sizeof extra, "configured=%s\n", configured);
        print_state(&s, extra);
        return 0;
    }
    wifi_signal_t g;
    memset(&g, 0, sizeof g);
    if (is_wifi(&s)) wifi_signal(s.mode, s.ifname, NULL, &g);
    putchar('{');
    json_text("state", kind_name(k), ",");
    json_text("link", s.link, ",");
    json_text("mode", s.mode, ",");
    json_int("pid", k != ST_NONE, s.pid);
    json_text("interface", s.ifname, ",");
    json_text("address", s.address, ",");
    json_text("ssid", s.ssid, ",");
    json_int("since", k != ST_NONE, s.since);
    json_band(band_now(&s, &cfg), &g);
    json_text("country", s.country, ",");
    json_text("configured", configured, "}\n");
    return 0;
}

/* always JSON; the Wi-Fi fields are null on another link */
static int cmd_signal(const char *peer) {
    state_t s;
    wifi_signal_t g;
    net_cfg_t cfg;
    int k = state_live(&s);
    if (k == ST_NONE) memset(&s, 0, sizeof s);
    s.kind = k;
    memset(&g, 0, sizeof g);
    if (is_wifi(&s)) wifi_signal(s.mode, s.ifname, peer, &g);
    else snprintf(g.error, sizeof g.error, "%s", k == ST_UP ? "not a Wi-Fi link" : "the link is down");
    net_config(&cfg);
    putchar('{');
    json_text("link", k == ST_UP ? s.link : "", ",");
    json_text("mode", k == ST_UP ? s.mode : "", ",");
    json_band(band_now(&s, &cfg), &g);
    json_int("rssi_dbm", g.have_rssi, g.rssi);
    json_int("link_mbps", g.link_mbps > 0, g.link_mbps);
    json_text("signal_error", g.error, "}\n");
    return 0;
}

static int peer_ok(const char *p) {
    size_t n = strlen(p);
    return n > 0 && n < 16 && strspn(p, "0123456789.") == n;
}

/* The answer to a press on the goggles, on the mod's status card for a while: a link's holder writes its own over it. Under
 * our pid, so nothing is left if we die. Without a link the card may say why one did not come up: that comes back, and a newer
 * one stays. */
static void ntp_show(const char *tone, const char *value, const char *detail) {
    const char *by = getenv("TG_LAUNCHED_BY");
    if (!by || strcmp(by, "menu")) return;
    char p[NET_PATH_MAX], self[64], text[TG_HOME_STATUS_MAX], old[TG_HOME_STATUS_MAX], before[TG_HOME_STATUS_MAX];
    state_t s;
    sys_run_path(p, sizeof p, TG_HOME_STATUS);
    const int had = sys_read(p, before, sizeof before);
    tg_status_self(self, sizeof self);
    const int n = snprintf(text, sizeof text, "%stone=%s\nvalue=%s\ndetail=%s\nshort=Clock\n", self, tone, value, detail);
    if (n < 0 || (size_t)n >= sizeof text) return;
    tg_status_store(p, text);
    for (int i = 0; i < TG_NTP_SHOW_MS / 200 && !g_stop; i++) {
        usleep(200000);
        if (sys_read(p, old, sizeof old) == n && !strcmp(old, text)) continue;
        if (state_live(&s) == ST_NONE) return;
        tg_status_store(p, text);
    }
    if (state_live(&s) == ST_NONE && had > 0) tg_status_store(p, before);
    else status_publish(0);
}

/* the clock jumps: only when asked, never on connecting */
static int cmd_ntp(void) {
    state_t s;
    char err[300] = "";
    int rc = -1;
    install_handlers();
    char p[NET_PATH_MAX];
    sys_run_path(p, sizeof p, "");
    sys_mkdirs(p, 0771);
    log_open();
    sys_run_path(p, sizeof p, "ntp.lock");      /* held until we end: a second press would take our notice for the card to put back */
    const int lock = open(p, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (lock < 0) {
        say("clock not set: cannot open %s: %s", p, strerror(errno));
        return EXIT_FAIL;
    }
    if (flock(lock, LOCK_EX | LOCK_NB) < 0) {
        say("the clock is being set already");
        return EXIT_FAIL;
    }
    if (state_live(&s) != ST_UP || strcmp(s.mode, "join"))
        snprintf(err, sizeof err, "join a network first (Mode: join, then the Network switch)");
    else rc = net_ntp(s.ifname, &g_stop, err, sizeof err);
    if (rc == 0) {
        say("clock set from the internet");
        if (*err) say("%s", err);
        ntp_show("green", "Clock set", "From the internet");
        return 0;
    }
    say("%s: %s", rc > 0 ? "clock not confirmed" : "clock not set", err);
    if (!g_stop) ntp_show(rc > 0 ? "amber" : "red", rc > 0 ? "Check the clock" : "Clock not set", err);
    return EXIT_FAIL;
}

static int cmd_toggle(void) {
    state_t s;
    return state_live(&s) != ST_NONE ? cmd_down(NULL) : cmd_up(NULL, 0, -1);
}

int net_cli(int argc, char **argv) {
    const char *cmd = argc > 1 ? argv[1] : "";
    /* --restart[=<mode>]: internal, the holder's own restart with new settings (restart()) */
    const char *last = argc > 2 ? argv[argc - 1] : "";
    int restarting = !strcmp(last, "--restart") || !strncmp(last, "--restart=", 10);
    int was = !strncmp(last, "--restart=", 10) ? (int)mode_parse(last + 10) : -1;
    int upc = argc - restarting;
    if (!strcmp(cmd, "up") && upc == 2) return cmd_up(NULL, restarting, was);
    if (!strcmp(cmd, "up") && upc == 3 && (!strcmp(argv[2], "hotspot") || !strcmp(argv[2], "join"))) return cmd_up(argv[2], restarting, was);
    if (!strcmp(cmd, "down") && argc == 2) return cmd_down(NULL);
    state_t want;
    if (!strcmp(cmd, "down") && argc == 3 && parse_holder(argv[2], &want) == 0) return cmd_down(&want);
    if (!strcmp(cmd, "toggle") && argc == 2) return cmd_toggle();
    if (!strcmp(cmd, "ntp") && argc == 2) return cmd_ntp();
    if (!strcmp(cmd, "status") && argc == 2) return cmd_status(0);
    if (!strcmp(cmd, "status") && argc == 3 && !strcmp(argv[2], "--json")) return cmd_status(1);
    if (!strcmp(cmd, "signal")) {
        const char *peer = NULL;
        int json = 0, ok = 1;
        for (int i = 2; i < argc && ok; i++) {
            if (!strcmp(argv[i], "--json") && !json) json = 1;
            else if (!strcmp(argv[i], "--peer") && !peer && i + 1 < argc && peer_ok(argv[i + 1])) peer = argv[++i];
            else ok = 0;
        }
        if (ok) return cmd_signal(peer);
    }
    fprintf(stderr, "usage: network up [hotspot|join] | down [--holder=PID:START] | status [--json] | signal [--json] [--peer <ip>] | toggle | ntp\n");
    return EXIT_USAGE;
}
