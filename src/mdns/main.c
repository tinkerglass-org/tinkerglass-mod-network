// SPDX-License-Identifier: AGPL-3.0-or-later
/* network_mdns: the mDNS responder's switch. `toggle` (the menu entry) starts the responder, or stops it when it
 * runs; `up`, `down` and `status` are the same for scripts. The responder is a process of its own, independent of
 * the Network link: the interfaces it answers on come and go (Wi-Fi, USB), it only needs the ones there are.
 * `run` stays in the foreground (tests, debugging). State file: contract "mdns" (pid and start time, then what it
 * announces). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "mdns.h"
#include "tg_contract.h"
#include "tg_network_contract.h"

#define PROGRAM "network_mdns"
enum { EXIT_FAIL = 1, EXIT_USAGE = 2 };

static long long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* field 22 of /proc/<pid>/stat, 0 when it is gone or a zombie */
static unsigned long long proc_start(long pid) {
    char p[64], b[512];
    snprintf(p, sizeof p, "/proc/%ld/stat", pid);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, b, sizeof b - 1);
    close(fd);
    if (n <= 0) return 0;
    b[n] = 0;
    char *s = strrchr(b, ')');
    if (!s || s[1] != ' ' || s[2] == 'Z') return 0;
    s += 2;
    for (int field = 3; field < 22; field++) {
        s = strchr(s, ' ');
        if (!s) return 0;
        s++;
    }
    return strtoull(s, NULL, 10);
}

static int comm_is_us(long pid) {
    char p[64], b[32];
    snprintf(p, sizeof p, "/proc/%ld/comm", pid);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, b, sizeof b - 1);
    close(fd);
    if (n <= 0) return 0;
    b[n] = 0;
    b[strcspn(b, "\n")] = 0;
    return !strcmp(b, PROGRAM);
}

static int read_text(const char *path, char *b, size_t n) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    ssize_t r = read(fd, b, n - 1);
    close(fd);
    if (r < 0) return -1;
    b[r] = 0;
    return (int)r;
}

/* the pid of the running responder, or 0: the state file names it and it is still that process (a pid reused
 * after a crash or a power cut has another start time or name) */
static long running(void) {
    char p[256], b[1024];
    mdns_run_path(p, sizeof p, TG_MDNS_STATE_FILE);
    if (read_text(p, b, sizeof b) < 0) return 0;
    const char *a = strstr(b, "pid="), *s = strstr(b, "start=");
    long pid = a && (a == b || a[-1] == '\n') ? strtol(a + 4, NULL, 10) : 0;
    unsigned long long start = s && (s == b || s[-1] == '\n') ? strtoull(s + 6, NULL, 10) : 0;
    if (pid <= 1 || !comm_is_us(pid)) return 0;
    return !start || proc_start(pid) == start ? pid : 0;
}

/* up and down are one at a time */
static int lock_take(void) {
    char p[256];
    mdns_run_path(p, sizeof p, TG_MDNS_LOCK_FILE);
    int fd = open(p, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    for (long long end = now_ms() + TG_MDNS_START_WAIT_MS + TG_MDNS_STOP_WAIT_MS; flock(fd, LOCK_EX | LOCK_NB) < 0;) {
        if (errno != EWOULDBLOCK || now_ms() >= end) {
            close(fd);
            return -1;
        }
        usleep(50000);
    }
    return fd;
}

static void run_dir(void) {
    char p[256];
    mdns_run_path(p, sizeof p, "");
    size_t n = strlen(p);
    if (n > 1) p[n - 1] = 0;
    mkdir(p, 0771);
}

static int cmd_up(void) {
    run_dir();
    int lock = lock_take();
    if (lock < 0) {
        fprintf(stderr, PROGRAM ": cannot lock the state: %s\n", strerror(errno));
        return EXIT_FAIL;
    }
    long pid = running();
    if (pid) {
        close(lock);
        printf("running=1\npid=%ld\nchanged=0\n", pid);
        return 0;
    }
    int p[2];
    if (pipe(p) < 0) {
        close(lock);
        fprintf(stderr, PROGRAM ": cannot make a pipe: %s\n", strerror(errno));
        return EXIT_FAIL;
    }
    fflush(NULL);
    pid = fork();
    if (pid < 0) {
        close(lock);
        fprintf(stderr, PROGRAM ": cannot start: %s\n", strerror(errno));
        return EXIT_FAIL;
    }
    if (pid == 0) {
        /* the responder outlives this command and must not keep the lock */
        close(lock);
        close(p[0]);
        setsid();
        int null = open("/dev/null", O_RDWR);
        if (null >= 0) {
            dup2(null, 0);
            dup2(null, 1);
            dup2(null, 2);
            if (null > 2) close(null);
        }
        _exit(mdns_daemon(p[1], 0));
    }
    close(p[1]);
    char b[200] = "";
    struct pollfd pf = { p[0], POLLIN, 0 };
    int ready = poll(&pf, 1, TG_MDNS_START_WAIT_MS) > 0;
    ssize_t n = ready ? read(p[0], b, sizeof b - 1) : 0;
    close(p[0]);
    b[n > 0 ? n : 0] = 0;
    if (n > 0 && !strcmp(b, "ok\n")) {
        close(lock);
        printf("running=1\npid=%ld\nchanged=1\n", (long)pid);
        return 0;
    }
    if (!n || n < 0) snprintf(b, sizeof b, "did not answer within %d s", TG_MDNS_START_WAIT_MS / 1000);
    kill(pid, SIGTERM);
    waitpid(pid, NULL, 0);
    close(lock);
    fprintf(stderr, PROGRAM ": %s\n", b);
    return EXIT_FAIL;
}

static int cmd_down(void) {
    run_dir();
    int lock = lock_take();
    if (lock < 0) {
        fprintf(stderr, PROGRAM ": cannot lock the state: %s\n", strerror(errno));
        return EXIT_FAIL;
    }
    long pid = running();
    char p[256];
    mdns_run_path(p, sizeof p, TG_MDNS_STATE_FILE);
    if (pid) {
        kill((pid_t)pid, SIGTERM);
        long long end = now_ms() + TG_MDNS_STOP_WAIT_MS;
        while (running() == pid && now_ms() < end) usleep(20000);
        if (running() == pid) {
            kill((pid_t)pid, SIGKILL);
            usleep(100000);
        }
    }
    if (!running()) unlink(p);
    close(lock);
    printf("running=0\nchanged=%d\n", pid ? 1 : 0);
    return 0;
}

static int cmd_status(void) {
    char p[256], b[1024];
    mdns_run_path(p, sizeof p, TG_MDNS_STATE_FILE);
    if (running() && read_text(p, b, sizeof b) >= 0) printf("running=1\n%s", b);
    else printf("running=0\n");
    return 0;
}

int main(int argc, char **argv) {
    const char *cmd = argc > 1 ? argv[1] : "";
    if (argc == 2 && !strcmp(cmd, "up")) return cmd_up();
    if (argc == 2 && !strcmp(cmd, "down")) return cmd_down();
    if (argc == 2 && !strcmp(cmd, "toggle")) return running() ? cmd_down() : cmd_up();
    if (argc == 2 && !strcmp(cmd, "status")) return cmd_status();
    if (argc == 2 && !strcmp(cmd, "run")) return mdns_daemon(-1, 1);
    fprintf(stderr, "usage: " PROGRAM " up | down | toggle | status | run\n");
    return EXIT_USAGE;
}
