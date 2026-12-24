#include "netdbg.h"
#include "netdbg_sec.h"
#include "crypto_core.h"
#include "time_sync.h"

#include <pspkernel.h>
#include <psprtc.h>
#include <pspnet_inet.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Ring buffer of recent log lines, replayed to each connecting client. */
#define LOG_BUF_SIZE 16384
#define NETDBG_IDLE_TIMEOUT_S 300

static char g_log[LOG_BUF_SIZE];
static int  g_log_head = 0;   /* next write offset */
static int  g_log_full = 0;   /* buffer has wrapped */

static int g_port = 0;
static unsigned char g_psk[NETDBG_PSK_LEN];
static int g_has_psk = 0;
static int g_allow_insecure = 0;
static NetDbgCmdHandler g_handler = NULL;
static const volatile int *g_running = NULL;
static const volatile int *g_net_ready = NULL;
static volatile int g_relaunch = 0;
/* Set while a binary transfer owns the connection so async logs cannot interleave. */
static volatile int g_quiet = 0;

static NetDbgSession g_sess;
static volatile int g_sess_active = 0;
static SceUID g_send_sema = -1;

static int sessSend(const void *data, int len) {
    if (!g_sess_active || len <= 0) return -1;
    if (g_send_sema >= 0) sceKernelWaitSema(g_send_sema, 1, NULL);
    int rc = g_sess_active ? netdbgSecSend(&g_sess, data, len, 2000) : -1;
    if (g_send_sema >= 0) sceKernelSignalSema(g_send_sema, 1);
    return rc;
}

static void ringAppend(const char *s, int len) {
    for (int i = 0; i < len; i++) {
        int at = g_log_head;
        g_log[at] = s[i];
        if (++at >= LOG_BUF_SIZE) {
            at = 0;
            g_log_full = 1;
        }
        g_log_head = at;
    }
}

static void replayLog(void) {
    if (g_log_full) {
        sessSend(g_log + g_log_head, LOG_BUF_SIZE - g_log_head);
    }
    if (g_log_head > 0) {
        sessSend(g_log, g_log_head);
    }
}

void netdbgInit(int port, const char *psk_hex, int allow_insecure,
                NetDbgCmdHandler handler) {
    g_port = port;
    g_handler = handler;
    g_allow_insecure = allow_insecure ? 1 : 0;
    g_has_psk = 0;
    memset(g_psk, 0, sizeof(g_psk));
    if (psk_hex && psk_hex[0]) {
        if (pspHexDecode(psk_hex, g_psk, sizeof(g_psk)) == 0) {
            g_has_psk = 1;
        }
    }
    if (g_send_sema < 0) {
        g_send_sema = sceKernelCreateSema("netdbg_tx", 0, 1, 1, NULL);
    }
}

int netdbgIsEncrypted(void) {
    return g_has_psk;
}

void netdbgLog(const char *fmt, ...) {
    ScePspDateTime t;
    timeSyncGetLocal(&t);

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
    if (g_sess_active && !g_quiet) {
        sessSend(line, total);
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

/* Receive `put <filename> <size>` followed immediately by <size> raw bytes.
 * Writes to <filename>.tmp, verifies exact length, then renames into place. */
static void handleUpload(const char *args) {
    char name[64] = "";
    long size = 0;
    if (sscanf(args, "%63s %ld", name, &size) != 2 || size <= 0 ||
        size > 8 * 1024 * 1024 || !allowedUploadName(name)) {
        const char *err = "ERR usage: put <EBOOT.PBP|kdisp.prx|config.txt|alarms.cfg> <bytes>\n";
        sessSend(err, (int)strlen(err));
        return;
    }
    char tmp[80];
    snprintf(tmp, sizeof(tmp), "%s.tmp", name);
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        const char *err = "ERR fopen failed\n";
        sessSend(err, (int)strlen(err));
        return;
    }

    const char *ready = "READY\n";
    sessSend(ready, (int)strlen(ready));

    unsigned char chunk[4096];
    long rem = size;
    while (rem > 0) {
        int want = rem > (long)sizeof(chunk) ? (int)sizeof(chunk) : (int)rem;
        if (netdbgSecRecvExact(&g_sess, chunk, want, 30) != want) {
            fclose(f);
            remove(tmp);
            const char *err = "ERR upload truncated\n";
            sessSend(err, (int)strlen(err));
            netdbgLog("netdbg: upload %s truncated (%ld left)", name, rem);
            return;
        }
        if ((int)fwrite(chunk, 1, want, f) != want) {
            fclose(f);
            remove(tmp);
            const char *err = "ERR write failed\n";
            sessSend(err, (int)strlen(err));
            return;
        }
        rem -= want;
    }
    fclose(f);
    remove(name);
    if (rename(tmp, name) != 0) {
        const char *err = "ERR rename failed\n";
        sessSend(err, (int)strlen(err));
        return;
    }
    char ok[128];
    int n = snprintf(ok, sizeof(ok), "OK uploaded %s (%ld bytes)\n", name, size);
    sessSend(ok, n);
    netdbgLog("netdbg: uploaded %s (%ld bytes)", name, size);
}

static void handleClient(int fd, const char *peer_ip) {
    if (g_has_psk) {
        if (netdbgSecAccept(&g_sess, fd, g_psk) != 0) {
            netdbgLog("netdbg: auth/handshake failed from %s", peer_ip);
            netdbgSecFree(&g_sess);
            sceNetInetClose(fd);
            /* Rate-limit failed auth attempts on the 333 MHz CPU */
            sceKernelDelayThread(1000 * 1000);
            return;
        }
    } else if (g_allow_insecure) {
        netdbgSecPlain(&g_sess, fd);
    } else {
        sceNetInetClose(fd);
        return;
    }

    if (g_send_sema >= 0) sceKernelWaitSema(g_send_sema, 1, NULL);
    g_sess_active = 1;
    if (g_send_sema >= 0) sceKernelSignalSema(g_send_sema, 1);

    const char *banner = g_sess.encrypted
        ? "=== RoboFramePSP netdbg (RFS1 X25519+ChaCha20-Poly1305) ===\n"
          "Type 'help' for commands.\n"
          "--- recent log ---\n"
        : "=== RoboFramePSP netdbg (INSECURE plaintext) ===\n"
          "Type 'help' for commands.\n"
          "--- recent log ---\n";
    sessSend(banner, (int)strlen(banner));
    replayLog();
    const char *sep = "--- live ---\n";
    sessSend(sep, (int)strlen(sep));

    char line[256];
    int llen = 0;
    u64 last_act = 0, now = 0, freq = sceRtcGetTickResolution();
    sceRtcGetCurrentTick(&last_act);

    while (!g_running || *g_running) {
        unsigned char ch;
        int n = netdbgSecRecv(&g_sess, &ch, 1, 250);
        if (n == 0) {
            sceRtcGetCurrentTick(&now);
            if ((now - last_act) / freq > NETDBG_IDLE_TIMEOUT_S) {
                netdbgLog("netdbg: idle timeout for %s", peer_ip);
                break;
            }
            continue;
        }
        if (n < 0) break;
        sceRtcGetCurrentTick(&last_act);

        if (ch == '\r') continue;
        if (ch != '\n') {
            if (llen < (int)sizeof(line) - 1) line[llen++] = (char)ch;
            continue;
        }
        line[llen] = 0;
        llen = 0;
        if (!line[0]) continue;

        if (!strcmp(line, "quit") || !strcmp(line, "exit")) {
            const char *bye = "bye\n";
            sessSend(bye, (int)strlen(bye));
            break;
        } else if (!strncmp(line, "put ", 4)) {
            g_quiet = 1;
            handleUpload(line + 4);
            g_quiet = 0;
        } else if (!strcmp(line, "relaunch") || !strcmp(line, "reboot")) {
            const char *msg = "OK relaunching\n";
            sessSend(msg, (int)strlen(msg));
            netdbgLog("netdbg: relaunch requested");
            g_relaunch = 1;
            break;
        } else if (g_handler) {
            char reply[1024];
            reply[0] = 0;
            g_handler(line, reply, sizeof(reply));
            if (reply[0]) sessSend(reply, (int)strlen(reply));
        }
    }

    if (g_send_sema >= 0) sceKernelWaitSema(g_send_sema, 1, NULL);
    g_sess_active = 0;
    netdbgSecFree(&g_sess);
    if (g_send_sema >= 0) sceKernelSignalSema(g_send_sema, 1);
    sceNetInetClose(fd);
}

static int nonblocking(int fd) {
    int on = 1;
    return sceNetInetSetsockopt(fd, SOL_SOCKET, SO_NONBLOCK, &on, sizeof(on));
}

static int listenOn(void) {
    int ls = sceNetInetSocket(AF_INET, SOCK_STREAM, 0);
    if (ls < 0) return -1;
    int opt = 1;
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(g_port);
    sin.sin_addr.s_addr = INADDR_ANY;
    sceNetInetSetsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    if (nonblocking(ls) < 0 ||
        sceNetInetBind(ls, (struct sockaddr *)&sin, sizeof(sin)) < 0 ||
        sceNetInetListen(ls, 2) < 0) {
        sceNetInetClose(ls);
        return -1;
    }
    return ls;
}

static int netdbgThread(SceSize args, void *argp) {
    if (!g_has_psk && !g_allow_insecure) {
        netdbgLog("netdbg: disabled (set 64-hex netdbg_key in config.txt)");
        return 0;
    }

    int ls = -1, told = 0;
    while (!g_running || *g_running) {
        /* Network drops invalidate the listening socket; wait and reopen it. */
        if (g_net_ready && !*g_net_ready) {
            if (ls >= 0) {
                sceNetInetClose(ls);
                ls = -1;
            }
            sceKernelDelayThread(200 * 1000);
            continue;
        }
        if (ls < 0) {
            if ((ls = listenOn()) < 0) {
                if (!told++) netdbgLog("netdbg: cannot listen on :%d (%d)", g_port, sceNetInetGetErrno());
                sceKernelDelayThread(2000 * 1000);
                continue;
            }
            told = 0;
            netdbgLog("netdbg: listening on tcp/%d (%s)", g_port,
                      g_has_psk ? "RFS1 encrypted" : "INSECURE plaintext");
        }

        struct sockaddr_in cli;
        socklen_t clilen = sizeof(cli);
        int cfd = sceNetInetAccept(ls, (struct sockaddr *)&cli, &clilen);
        if (cfd < 0) {
            if (!netdbgMustWait()) {
                netdbgLog("netdbg: accept failed (%d)", sceNetInetGetErrno());
                sceNetInetClose(ls);
                ls = -1;
                sceKernelDelayThread(2000 * 1000);
                continue;
            }
            sceKernelDelayThread(100 * 1000);
            continue;
        }
        if (nonblocking(cfd) < 0) {
            sceNetInetClose(cfd);
            continue;
        }
        char ipbuf[32];
        snprintf(ipbuf, sizeof(ipbuf), "%s", inet_ntoa(cli.sin_addr));
        handleClient(cfd, ipbuf);
    }

    if (ls >= 0) sceNetInetClose(ls);
    return 0;
}

void netdbgStart(const volatile int *running_flag,
                 const volatile int *net_ready_flag) {
    if (g_port <= 0) return;
    g_running = running_flag;
    g_net_ready = net_ready_flag;
    /* Larger stack (32 KB) for X25519 scalar multiply + ChaCha20-Poly1305 */
    SceUID th = sceKernelCreateThread("netdbg", netdbgThread, 0x28,
                                      0x8000, PSP_THREAD_ATTR_USER, 0);
    if (th >= 0) sceKernelStartThread(th, 0, 0);
}
