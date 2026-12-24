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

/* Validate a path strictly under ms0:/ (rejects flash0:/, host0:/, traversal,
 * control chars). When allow_root is 0, refuses bare "ms0:/". */
static int safeMs0Path(const char *in, char *out, size_t cap, int allow_root) {
    if (!in || strncmp(in, "ms0:/", 5) != 0) return -1;
    size_t len = strlen(in);
    while (len > 5 && in[len - 1] == '/') len--;
    if (!allow_root && len == 5) return -1;
    if (len == 0 || len >= cap) return -1;

    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c < 0x20 || c == 0x7f) return -1;
    }

    const char *p = in + 5;
    const char *end = in + len;
    while (p < end) {
        const char *slash = p;
        while (slash < end && *slash != '/') slash++;
        size_t seg = (size_t)(slash - p);
        if (seg == 2 && p[0] == '.' && p[1] == '.') return -1;
        p = slash < end ? slash + 1 : end;
    }

    memcpy(out, in, len);
    out[len] = 0;
    return 0;
}

static void handleLs(const char *args) {
    char path[256];
    const char *target = (args && args[0]) ? args : "ms0:/";
    if (safeMs0Path(target, path, sizeof(path), 1) != 0) {
        const char *err = "ERR path must be under ms0:/ without '..'\n";
        sessSend(err, (int)strlen(err));
        return;
    }
    SceUID dfd = sceIoDopen(path);
    if (dfd < 0) {
        char err[96];
        int n = snprintf(err, sizeof(err), "ERR dopen failed (0x%08X)\n", (unsigned)dfd);
        sessSend(err, n);
        return;
    }
    SceIoDirent ent;
    memset(&ent, 0, sizeof(ent));
    while (sceIoDread(dfd, &ent) > 0) {
        if (!strcmp(ent.d_name, ".") || !strcmp(ent.d_name, "..")) {
            memset(&ent, 0, sizeof(ent));
            continue;
        }
        int is_dir = FIO_S_ISDIR(ent.d_stat.st_mode);
        char line[320];
        int n = snprintf(line, sizeof(line), "%c %lld %s\n",
                         is_dir ? 'd' : 'f',
                         is_dir ? 0LL : (long long)ent.d_stat.st_size,
                         ent.d_name);
        if (sessSend(line, n) != 0) break;
        memset(&ent, 0, sizeof(ent));
    }
    sceIoDclose(dfd);
    const char *end = "END\n";
    sessSend(end, (int)strlen(end));
}

static void handleGet(const char *args) {
    char path[256];
    if (safeMs0Path(args, path, sizeof(path), 0) != 0) {
        const char *err = "ERR usage: get <ms0:/path>\n";
        sessSend(err, (int)strlen(err));
        return;
    }
    SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    if (fd < 0) {
        char err[96];
        int n = snprintf(err, sizeof(err), "ERR open failed (0x%08X)\n", (unsigned)fd);
        sessSend(err, n);
        return;
    }
    SceOff size = sceIoLseek(fd, 0, PSP_SEEK_END);
    sceIoLseek(fd, 0, PSP_SEEK_SET);
    if (size < 0 || size > 32 * 1024 * 1024) {
        sceIoClose(fd);
        const char *err = "ERR invalid size (max 32 MB)\n";
        sessSend(err, (int)strlen(err));
        return;
    }
    char head[64];
    int hn = snprintf(head, sizeof(head), "DATA %lld\n", (long long)size);
    if (sessSend(head, hn) != 0) {
        sceIoClose(fd);
        return;
    }
    unsigned char chunk[4096];
    SceOff rem = size;
    while (rem > 0) {
        int want = rem > (SceOff)sizeof(chunk) ? (int)sizeof(chunk) : (int)rem;
        int got = sceIoRead(fd, chunk, (SceSize)want);
        if (got <= 0) break;
        if (sessSend(chunk, got) != 0) break;
        rem -= got;
    }
    sceIoClose(fd);
}

static void handleRm(const char *args) {
    char path[256];
    if (safeMs0Path(args, path, sizeof(path), 0) != 0) {
        const char *err = "ERR usage: rm <ms0:/path>\n";
        sessSend(err, (int)strlen(err));
        return;
    }
    int rc = sceIoRemove(path);
    if (rc < 0) rc = sceIoRmdir(path);
    if (rc < 0) {
        char err[96];
        int n = snprintf(err, sizeof(err), "ERR rm failed (0x%08X)\n", (unsigned)rc);
        sessSend(err, n);
        return;
    }
    const char *ok = "OK removed\n";
    sessSend(ok, (int)strlen(ok));
    netdbgLog("netdbg: removed %s", path);
}

static void handleMkdir(const char *args) {
    char path[256];
    if (safeMs0Path(args, path, sizeof(path), 0) != 0) {
        const char *err = "ERR usage: mkdir <ms0:/path>\n";
        sessSend(err, (int)strlen(err));
        return;
    }
    int rc = sceIoMkdir(path, 0777);
    if (rc < 0) {
        char err[96];
        int n = snprintf(err, sizeof(err), "ERR mkdir failed (0x%08X)\n", (unsigned)rc);
        sessSend(err, n);
        return;
    }
    const char *ok = "OK created\n";
    sessSend(ok, (int)strlen(ok));
    netdbgLog("netdbg: mkdir %s", path);
}

static void handleMv(const char *args) {
    char raw_src[256] = "", raw_dst[256] = "";
    char src[256], dst[256];
    if (sscanf(args, "%255s %255s", raw_src, raw_dst) != 2 ||
        safeMs0Path(raw_src, src, sizeof(src), 0) != 0 ||
        safeMs0Path(raw_dst, dst, sizeof(dst), 0) != 0) {
        const char *err = "ERR usage: mv <ms0:/src> <ms0:/dst>\n";
        sessSend(err, (int)strlen(err));
        return;
    }
    int rc = sceIoRename(src, dst);
    if (rc < 0) {
        char err[96];
        int n = snprintf(err, sizeof(err), "ERR mv failed (0x%08X)\n", (unsigned)rc);
        sessSend(err, n);
        return;
    }
    const char *ok = "OK moved\n";
    sessSend(ok, (int)strlen(ok));
    netdbgLog("netdbg: mv %s -> %s", src, dst);
}

/* Receive `put <filename|ms0:/path> <size>` followed immediately by <size> raw bytes.
 * Writes to <path>.tmp, verifies exact length, then renames into place. */
static void handleUpload(const char *args) {
    char raw_name[256] = "";
    char name[256] = "";
    long size = 0;
    if (sscanf(args, "%255s %ld", raw_name, &size) != 2 || size <= 0) {
        const char *err = "ERR usage: put <EBOOT.PBP|kdisp.prx|config.txt|alarms.cfg|ms0:/path> <bytes>\n";
        sessSend(err, (int)strlen(err));
        return;
    }
    long max_size = 8 * 1024 * 1024;
    if (allowedUploadName(raw_name)) {
        snprintf(name, sizeof(name), "%s", raw_name);
    } else if (safeMs0Path(raw_name, name, sizeof(name), 0) == 0) {
        max_size = 32 * 1024 * 1024;
    } else {
        const char *err = "ERR usage: put <EBOOT.PBP|kdisp.prx|config.txt|alarms.cfg|ms0:/path> <bytes>\n";
        sessSend(err, (int)strlen(err));
        return;
    }
    if (size > max_size) {
        const char *err = "ERR file too large\n";
        sessSend(err, (int)strlen(err));
        return;
    }
    char tmp[264];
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
        } else if (!strcmp(line, "ls")) {
            g_quiet = 1;
            handleLs("ms0:/");
            g_quiet = 0;
        } else if (!strncmp(line, "ls ", 3)) {
            g_quiet = 1;
            handleLs(line + 3);
            g_quiet = 0;
        } else if (!strncmp(line, "get ", 4)) {
            g_quiet = 1;
            handleGet(line + 4);
            g_quiet = 0;
        } else if (!strncmp(line, "rm ", 3)) {
            handleRm(line + 3);
        } else if (!strncmp(line, "mkdir ", 6)) {
            handleMkdir(line + 6);
        } else if (!strncmp(line, "mv ", 3)) {
            handleMv(line + 3);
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
