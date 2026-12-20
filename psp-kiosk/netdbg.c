#include "netdbg.h"

#include <pspkernel.h>
#include <psprtc.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <unistd.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Ring buffer of recent log lines, replayed to each connecting client. */
#define LOG_BUF_SIZE 16384

static char g_log[LOG_BUF_SIZE];
static int  g_log_head = 0;   /* next write offset */
static int  g_log_full = 0;   /* buffer has wrapped */

static int g_port = 0;
static NetDbgCmdHandler g_handler = NULL;
static const volatile int *g_running = NULL;
static const volatile int *g_net_ready = NULL;
static volatile int g_relaunch = 0;
static volatile int g_client_fd = -1;

static void sendAllNonblock(int fd, const char *data, int len) {
    if (fd < 0 || len <= 0) return;
    int off = 0;
    while (off < len) {
        fd_set wf;
        FD_ZERO(&wf);
        FD_SET(fd, &wf);
        struct timeval tv = { .tv_sec = 0, .tv_usec = 200 * 1000 };
        int r = select(fd + 1, NULL, &wf, NULL, &tv);
        if (r <= 0) return;
        int n = send(fd, data + off, len - off, 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) return;
        off += n;
    }
}

static void ringAppend(const char *s, int len) {
    for (int i = 0; i < len; i++) {
        g_log[g_log_head++] = s[i];
        if (g_log_head >= LOG_BUF_SIZE) {
            g_log_head = 0;
            g_log_full = 1;
        }
    }
}

static void replayLog(int fd) {
    if (g_log_full) {
        sendAllNonblock(fd, g_log + g_log_head, LOG_BUF_SIZE - g_log_head);
    }
    if (g_log_head > 0) {
        sendAllNonblock(fd, g_log, g_log_head);
    }
}

void netdbgInit(int port, NetDbgCmdHandler handler) {
    g_port = port;
    g_handler = handler;
}

void netdbgLog(const char *fmt, ...) {
    ScePspDateTime t;
    sceRtcGetCurrentClockLocalTime(&t);

    char line[320];
    int prefix = snprintf(line, sizeof(line), "[%02d:%02d:%02d] ",
                          t.hour, t.minute, t.second);
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line + prefix, sizeof(line) - prefix - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    int total = prefix + n;
    if (total > (int)sizeof(line) - 2) total = (int)sizeof(line) - 2;
    line[total++] = '\n';
    line[total] = 0;

    ringAppend(line, total);
    if (g_client_fd >= 0) {
        sendAllNonblock(g_client_fd, line, total);
    }
}

void netdbgRequestRelaunch(void) {
    g_relaunch = 1;
}

int netdbgShouldRelaunch(void) {
    return g_relaunch;
}

static int allowedUploadName(const char *name) {
    return !strcmp(name, "EBOOT.PBP") ||
           !strcmp(name, "kdisp.prx") ||
           !strcmp(name, "config.txt") ||
           !strcmp(name, "alarms.cfg");
}

static int recvExact(int fd, unsigned char *buf, int len, int timeout_s) {
    int got = 0;
    while (got < len) {
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(fd, &rf);
        struct timeval tv = { .tv_sec = timeout_s, .tv_usec = 0 };
        int r = select(fd + 1, &rf, NULL, NULL, &tv);
        if (r <= 0) return -1;
        int n = recv(fd, buf + got, len - got, 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) return -1;
        got += n;
    }
    return got;
}

/* Receive `put <filename> <size>` followed immediately by <size> raw bytes.
 * Writes to <filename>.tmp, verifies exact length, then renames into place. */
static void handleUpload(int fd, const char *args) {
    char name[64] = "";
    long size = 0;
    if (sscanf(args, "%63s %ld", name, &size) != 2 || size <= 0 ||
        size > 8 * 1024 * 1024 || !allowedUploadName(name)) {
        const char *err = "ERR usage: put <EBOOT.PBP|kdisp.prx|config.txt|alarms.cfg> <bytes>\n";
        sendAllNonblock(fd, err, (int)strlen(err));
        return;
    }
    char tmp[80];
    snprintf(tmp, sizeof(tmp), "%s.tmp", name);
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        const char *err = "ERR fopen failed\n";
        sendAllNonblock(fd, err, (int)strlen(err));
        return;
    }

    const char *ready = "READY\n";
    sendAllNonblock(fd, ready, (int)strlen(ready));

    unsigned char chunk[4096];
    long rem = size;
    while (rem > 0) {
        int want = rem > (long)sizeof(chunk) ? (int)sizeof(chunk) : (int)rem;
        if (recvExact(fd, chunk, want, 30) != want) {
            fclose(f);
            remove(tmp);
            const char *err = "ERR upload truncated\n";
            sendAllNonblock(fd, err, (int)strlen(err));
            netdbgLog("netdbg: upload %s truncated (%ld left)", name, rem);
            return;
        }
        if ((int)fwrite(chunk, 1, want, f) != want) {
            fclose(f);
            remove(tmp);
            const char *err = "ERR write failed\n";
            sendAllNonblock(fd, err, (int)strlen(err));
            return;
        }
        rem -= want;
    }
    fclose(f);
    remove(name);
    if (rename(tmp, name) != 0) {
        const char *err = "ERR rename failed\n";
        sendAllNonblock(fd, err, (int)strlen(err));
        return;
    }
    char ok[128];
    int n = snprintf(ok, sizeof(ok), "OK uploaded %s (%ld bytes)\n", name, size);
    sendAllNonblock(fd, ok, n);
    netdbgLog("netdbg: uploaded %s (%ld bytes)", name, size);
}

static void handleClient(int fd) {
    g_client_fd = fd;
    const char *banner =
        "=== RoboFramePSP netdbg ===\n"
        "Type 'help' for commands.\n"
        "--- recent log ---\n";
    sendAllNonblock(fd, banner, (int)strlen(banner));
    replayLog(fd);
    const char *sep = "--- live ---\n";
    sendAllNonblock(fd, sep, (int)strlen(sep));

    char line[256];
    int llen = 0;

    while (!g_running || *g_running) {
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(fd, &rf);
        struct timeval tv = { .tv_sec = 0, .tv_usec = 250 * 1000 };
        int r = select(fd + 1, &rf, NULL, NULL, &tv);
        if (r == 0) continue;
        if (r < 0) break;

        char ch;
        int n = recv(fd, &ch, 1, 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) break;

        if (ch == '\r') continue;
        if (ch != '\n') {
            if (llen < (int)sizeof(line) - 1) line[llen++] = ch;
            continue;
        }
        line[llen] = 0;
        llen = 0;
        if (!line[0]) continue;

        if (!strcmp(line, "quit") || !strcmp(line, "exit")) {
            const char *bye = "bye\n";
            sendAllNonblock(fd, bye, (int)strlen(bye));
            break;
        } else if (!strncmp(line, "put ", 4)) {
            handleUpload(fd, line + 4);
        } else if (!strcmp(line, "relaunch") || !strcmp(line, "reboot")) {
            const char *msg = "OK relaunching\n";
            sendAllNonblock(fd, msg, (int)strlen(msg));
            netdbgLog("netdbg: relaunch requested");
            g_relaunch = 1;
            break;
        } else if (g_handler) {
            char reply[1024];
            reply[0] = 0;
            g_handler(line, reply, sizeof(reply));
            if (reply[0]) sendAllNonblock(fd, reply, (int)strlen(reply));
        }
    }

    g_client_fd = -1;
    close(fd);
}

static int netdbgThread(SceSize args, void *argp) {
    while ((!g_running || *g_running) && (!g_net_ready || !*g_net_ready)) {
        sceKernelDelayThread(200 * 1000);
    }
    if (g_running && !*g_running) return 0;

    int ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls < 0) {
        netdbgLog("netdbg: socket() failed errno=%d", errno);
        return 0;
    }

    int opt = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(g_port);
    sin.sin_addr.s_addr = INADDR_ANY;

    if (bind(ls, (struct sockaddr *)&sin, sizeof(sin)) < 0 ||
        listen(ls, 2) < 0) {
        netdbgLog("netdbg: bind/listen :%d failed errno=%d", g_port, errno);
        close(ls);
        return 0;
    }

    netdbgLog("netdbg: listening on tcp/%d", g_port);

    while (!g_running || *g_running) {
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(ls, &rf);
        struct timeval tv = { .tv_sec = 0, .tv_usec = 500 * 1000 };
        int r = select(ls + 1, &rf, NULL, NULL, &tv);
        if (r <= 0) continue;

        struct sockaddr_in cli;
        socklen_t clilen = sizeof(cli);
        int cfd = accept(ls, (struct sockaddr *)&cli, &clilen);
        if (cfd < 0) continue;
        handleClient(cfd);
    }

    close(ls);
    return 0;
}

void netdbgStart(const volatile int *running_flag,
                 const volatile int *net_ready_flag) {
    if (g_port <= 0) return;
    g_running = running_flag;
    g_net_ready = net_ready_flag;
    SceUID th = sceKernelCreateThread("netdbg", netdbgThread, 0x28,
                                      0x6000, PSP_THREAD_ATTR_USER, 0);
    if (th >= 0) sceKernelStartThread(th, 0, 0);
}
