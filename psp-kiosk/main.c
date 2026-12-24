/*
 * RoboFrame PSP kiosk — native slideshow, weather, alarm clock, motion-wake
 * and full kiosk API client for imagemirror.
 */
#include <pspkernel.h>
#include <pspdisplay.h>
#include <pspctrl.h>
#include <pspgu.h>
#include <psprtc.h>
#include <psppower.h>
#include <psputility.h>
#include <pspsuspend.h>
#include <pspnet.h>
#include <pspnet_inet.h>
#include <pspnet_apctl.h>
#include <pspnet_resolver.h>
#include <pspwlan.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <unistd.h>
#include <errno.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <turbojpeg.h>
#include <gif_lib.h>
#include <intraFont.h>
#include <cjson/cJSON.h>

#include "config.h"
#include "crypto_core.h"
#include "tls_client.h"
#include "time_sync.h"
#include "ws.h"
#include "netdbg.h"
#include "weather.h"
#include "alarm.h"
#include "camera.h"
#include "audio.h"
#include "ui.h"
#include "wifi_select.h"

/* kdisp.prx syscall exports (weak import — only call when g_hw_display). */
int kdispSetDisplay(int on);
int kdispHasLcdPower(void);
int kdispGetBrightness(void);
int kdispSetBrightness(int level);
int kdispRelaunch(const char *path);
int kdispWlanInfo(char *out, int outlen);
int kdispWlanSetTxPower(int level);
int kdispWlanSetPsMode(int mode, int param);

PSP_MODULE_INFO("RoboFramePSP", 0, 2, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER | THREAD_ATTR_VFPU);
/* Fixed 14 MB heap so thread stacks, kdisp.prx, net PRXs, and USB CAM PRXs
 * all have room in remaining user memory on real PSP hardware. */
PSP_HEAP_SIZE_KB(14 * 1024);

/* ------------------------------------------------------------ exit hooks */

static volatile int g_running = 1;

static int exitCallback(int arg1, int arg2, void *common) {
    g_running = 0;
    return 0;
}
static int callbackThread(SceSize args, void *argp) {
    int cbid = sceKernelCreateCallback("exit_cb", exitCallback, NULL);
    sceKernelRegisterExitCallback(cbid);
    sceKernelSleepThreadCB();
    return 0;
}
static void setupCallbacks(void) {
    int thid = sceKernelCreateThread("cb_thread", callbackThread,
                                     0x11, 0xFA0, 0, 0);
    if (thid >= 0) sceKernelStartThread(thid, 0, 0);
}

/* ----------------------------------------------------------------- state */

typedef struct {
    unsigned int *pixels;   /* BUF_W * TEX_H RGBA, 16-byte aligned */
    int w, h;
    long id;
    unsigned char *anim;
    unsigned int *delays_ms;
    unsigned char *mjpeg;
    unsigned int *mjpeg_off;
    int mjpeg_len;
    int frame_ms;
    int nframes, frame;
    u64 next_frame_tick;
} Slot;

#define MAX_ANIM_BYTES (5 * 1024 * 1024)

static void slotFreeAnim(Slot *s) {
    free(s->anim);
    free(s->delays_ms);
    free(s->mjpeg);
    free(s->mjpeg_off);
    s->anim = NULL;
    s->delays_ms = NULL;
    s->mjpeg = NULL;
    s->mjpeg_off = NULL;
    s->mjpeg_len = 0;
    s->nframes = 1;
    s->frame = 0;
}

static void slotShowFrame(Slot *s, int n) {
    if (!s->anim || n >= s->nframes) return;
    const unsigned char *src = s->anim + (size_t)n * s->w * s->h * 4;
    for (int y = 0; y < s->h; y++)
        memcpy(s->pixels + y * BUF_W, src + (size_t)y * s->w * 4, s->w * 4);
    sceKernelDcacheWritebackRange(s->pixels, BUF_W * s->h * 4);
    s->frame = n;
}

static int mjpegShowFrame(Slot *s, int n) {
    if (!s->mjpeg || n >= s->nframes) return -1;
    unsigned int start = s->mjpeg_off[n];
    unsigned int end = n + 1 < s->nframes ? s->mjpeg_off[n + 1]
                                          : (unsigned int)s->mjpeg_len;
    tjhandle tj = tjInitDecompress();
    if (!tj) return -1;
    int rc = tjDecompress2(tj, s->mjpeg + start, end - start,
                           (unsigned char *)s->pixels, s->w, BUF_W * 4, s->h,
                           TJPF_RGBA, TJFLAG_FASTDCT);
    tjDestroy(tj);
    if (rc < 0) return -1;
    for (int y = 0; y < s->h; y++) {
        unsigned int *row = s->pixels + y * BUF_W;
        for (int x = 0; x < s->w; x++) row[x] |= 0xFF000000;
    }
    sceKernelDcacheWritebackRange(s->pixels, BUF_W * s->h * 4);
    s->frame = n;
    return 0;
}

static Slot g_slot[2];
static volatile int g_front = 0;
static volatile int g_incoming = 0;
static volatile int g_incoming_replay = 0;
static volatile int g_want_next = 1;
static volatile int g_have_image = 0;
static char g_status[128] = "starting";
static volatile int g_status_is_error = 0;
static volatile u64 g_status_until = 0;

static void setStatus(const char *msg, int is_error) {
    snprintf(g_status, sizeof(g_status), "%s", msg);
    g_status_is_error = is_error;
    g_status_until = 0;
    if (msg && msg[0]) netdbgLog("%s%s", is_error ? "ERR: " : "", msg);
}

static void setToast(const char *msg, int is_error, int ms) {
    u64 now, freq = sceRtcGetTickResolution();
    sceRtcGetCurrentTick(&now);
    snprintf(g_status, sizeof(g_status), "%s", msg);
    g_status_is_error = is_error;
    g_status_until = now + (u64)ms * (freq / 1000);
    if (msg && msg[0]) netdbgLog("toast: %s", msg);
}

/* --- navigation / remote-action mailboxes --- */

static volatile long g_req_id = -1;
static volatile int g_req_replay = 0;

#define ACT_NONE  0
#define ACT_SAVE  1
#define ACT_BLOCK 2
#define ACT_LISTS 3
#define ACT_ALERT_IMG 4
static volatile int g_action = ACT_NONE;
static volatile long g_action_id = 0;

#define HIST_MAX 64
static long g_hist[HIST_MAX];
static int g_hist_len = 0, g_hist_pos = -1;

static void histAppend(long id) {
    if (g_hist_len == HIST_MAX) {
        memmove(g_hist, g_hist + 1, (HIST_MAX - 1) * sizeof(long));
        g_hist_len--;
    }
    g_hist[g_hist_len++] = id;
    g_hist_pos = g_hist_len - 1;
}

static void histPurge(long id) {
    int w = 0;
    for (int i = 0; i < g_hist_len; i++)
        if (g_hist[i] != id) g_hist[w++] = g_hist[i];
    if (g_hist_pos >= w) g_hist_pos = w - 1;
    g_hist_len = w;
}

/* --- tag-list picker state --- */

#define LISTS_MAX 32
static volatile int g_lists_count = -1;
static char g_list_preview[LISTS_MAX][48];
static volatile int g_active_list = -1;

/* --- UI overlay mode --- */

#define UI_SLIDESHOW 0
#define UI_WEATHER   1
#define UI_ALARMS    2
#define UI_TAGLISTS  3
#define UI_HELP      4
#define UI_SETTINGS  5
static volatile int g_ui_mode = UI_SLIDESHOW;
static int g_weather_tab = 0;   /* 0 = hourly, 1 = daily */
static int g_alarm_sel = 0;
static int g_alarm_edit = 0;    /* 0 = browse, 1 = hour, 2 = min, 3 = days */
static int g_settings_sel = 0;

/* --- showText alert overlay state --- */

static volatile int g_alert_active = 0;
static char g_alert_text[256];
static unsigned int g_alert_bg = 0xFF000000u;
static char g_alert_img_url[256];
static unsigned int *g_alert_img_pixels = NULL;
static volatile int g_alert_img_w = 0, g_alert_img_h = 0;

/* --- WebSocket / display / power state --- */

#define SESSION_ID "main"
static volatile int g_ws_up = 0;
static volatile int g_ws_denied = 0;
static volatile int g_we_are_driver = 0;
static volatile long g_last_ready_id = 0;
static volatile int g_display_on = 1;
static volatile int g_brightness = 255;       /* 0..255 */
static volatile int g_suppressed = 0;         /* HA setSuppress */
static volatile int g_last_cam_vis = -1;      /* last reported visibility */
static int g_hw_display = 0;
static volatile int g_net_ready = 0;
static char g_local_ip[32] = "unknown";
static volatile int g_wifi_strength = 0;
static volatile int g_wifi_channel = 0;
static u64 g_wifi_up_tick = 0;
static WifiSel g_wifi;
static int g_net_modules = 0;
static int g_wifi_rounds = 0;
static volatile unsigned int g_apctl_error = 0;
static int g_apctl_handler_added = 0;

/* Outgoing WS message queue (thread-safe SPSC-style ring). */
#define OUTQ_N 12
static char g_outq[OUTQ_N][384];
static volatile int g_outq_w = 0, g_outq_r = 0;

static void wsEnqueue(const char *msg) {
    int next = (g_outq_w + 1) % OUTQ_N;
    if (next == g_outq_r) return;
    snprintf(g_outq[g_outq_w], sizeof(g_outq[0]), "%s", msg);
    g_outq_w = next;
}

static unsigned int parseHexColorABGR(const char *hex) {
    if (!hex || !hex[0]) return 0xFF000000u;
    if (*hex == '#') hex++;
    unsigned int rgb = 0;
    if (strlen(hex) == 6) {
        rgb = (unsigned int)strtoul(hex, NULL, 16);
    } else if (strlen(hex) == 3) {
        unsigned int r = (unsigned int)(hex[0] >= 'a' ? hex[0] - 'a' + 10 : hex[0] >= 'A' ? hex[0] - 'A' + 10 : hex[0] - '0');
        unsigned int g = (unsigned int)(hex[1] >= 'a' ? hex[1] - 'a' + 10 : hex[1] >= 'A' ? hex[1] - 'A' + 10 : hex[1] - '0');
        unsigned int b = (unsigned int)(hex[2] >= 'a' ? hex[2] - 'a' + 10 : hex[2] >= 'A' ? hex[2] - 'A' + 10 : hex[2] - '0');
        rgb = ((r * 17) << 16) | ((g * 17) << 8) | (b * 17);
    } else {
        return 0xFF000000u;
    }
    unsigned int r = (rgb >> 16) & 0xFF;
    unsigned int g = (rgb >> 8) & 0xFF;
    unsigned int b = rgb & 0xFF;
    return 0xFF000000u | (b << 16) | (g << 8) | r;
}

/* ------------------------------------------------------------------- net */

/* What sceUtilityLoadNetModule returns when a module is already loaded.
 * 0x80110802 was observed on PSP-1000 6.60 alongside 0x80110F02. */
static int netModuleAlreadyLoaded(int rc) {
    return rc == (int)0x80110F02 || rc == (int)0x80110802;
}

static void apctlEventHandler(int was, int is, int event, int error, void *arg) {
    (void)was; (void)is; (void)event; (void)arg;
    if (error) g_apctl_error = (unsigned int)error;
}

static void netDown(void) {
    if (g_net_modules == 6) {
        sceNetApctlDisconnect();
        sceKernelDelayThread(200 * 1000);
        sceNetApctlTerm();
    }
    if (g_net_modules >= 5) sceNetResolverTerm();
    if (g_net_modules >= 4) sceNetInetTerm();
    if (g_net_modules >= 3) sceNetTerm();
    g_net_modules = 0;
    g_apctl_handler_added = 0;
}

static int netLoadModule(int id) {
    int rc = -1;
    for (int try = 0; try < 5; try++) {
        rc = sceUtilityLoadNetModule(id);
        if (rc >= 0 || netModuleAlreadyLoaded(rc)) return 0;
        sceKernelDelayThread(400 * 1000);
    }
    return rc;
}

static int netStepInit(int step_idx, const char **step) {
    switch (step_idx) {
    case 0: *step = "utility common"; return netLoadModule(PSP_NET_MODULE_COMMON);
    case 1: *step = "utility inet";   return netLoadModule(PSP_NET_MODULE_INET);
    case 2: *step = "sceNetInit";     return sceNetInit(128 * 1024, 42, 4 * 1024, 42, 4 * 1024);
    case 3: *step = "sceNetInetInit"; return sceNetInetInit();
    case 4: *step = "sceNetResolverInit"; return sceNetResolverInit();
    default: *step = "sceNetApctlInit";   return sceNetApctlInit(0x8000, 48);
    }
}

static int netInitOnce(const char **step) {
    int tz = 0;
    sceUtilityGetSystemParamInt(PSP_SYSTEMPARAM_ID_INT_TIMEZONE, &tz);
    sceKernelVolatileMemUnlock(0);
    for (int rc; g_net_modules < 6; g_net_modules++) {
        if ((rc = netStepInit(g_net_modules, step)) < 0) {
            netdbgLog("wifi: net init failed at %s (0x%08X)", *step, (unsigned)rc);
            netDown();
            return rc;
        }
    }
    if (!g_apctl_handler_added) {
        sceNetApctlAddHandler(apctlEventHandler, NULL);
        g_apctl_handler_added = 1;
    }
    return 0;
}

/* Enumerate saved infrastructure profiles without reading keys or passwords. */
static void wifiRefreshSaved(void) {
    static WifiSaved all[WIFI_SEL_MOST];
    int n = 0;
    memset(all, 0, sizeof(all));
    for (int i = 1; i <= 32 && n < WIFI_SEL_MOST; i++) {
        netData name, network, kind;
        if (sceUtilityCheckNetParam(i) < 0) continue;
        memset(&name, 0, sizeof(name));
        memset(&network, 0, sizeof(network));
        memset(&kind, 0, sizeof(kind));
        sceUtilityGetNetParam(i, PSP_NETPARAM_NAME, &name);
        sceUtilityGetNetParam(i, PSP_NETPARAM_SSID, &network);
        sceUtilityGetNetParam(i, PSP_NETPARAM_SECURE, &kind);
        name.asString[sizeof(name.asString) - 1] = 0;
        network.asString[sizeof(network.asString) - 1] = 0;
        all[n].number = i;
        all[n].kind = (int)kind.asUint;
        wifiSelCleanText(name.asString, all[n].name, sizeof(all[n].name));
        wifiSelCleanText(network.asString, all[n].network, sizeof(all[n].network));
        netdbgLog("wifi: saved slot %d (kind=%d)", i, all[n].kind);
        n++;
    }
    wifiSelSetList(&g_wifi, all, n);
    if (!n) netdbgLog("wifi: no saved profiles found");
}

static int wifiConnectSlot(int idx) {
    int number = g_wifi.saved[idx].number;
    g_apctl_error = 0;
    int furthest = 0;
    wifiSelTry(&g_wifi, idx);
    int rc = sceNetApctlConnect(number);
    if (rc < 0) {
        int sw = sceWlanGetSwitchState();
        WifiWhy why = wifiSelWhy(0, (unsigned)rc, sw);
        wifiSelFailed(&g_wifi, why);
        netdbgLog("wifi: slot %d connect error 0x%08X (%s)",
                  number, (unsigned)rc, wifiSelReason(why, g_wifi.saved[idx].kind != 0));
        return rc;
    }
    int last_state = -1;
    int tries = 0;
    while (g_running) {
        int state = 0;
        if ((rc = sceNetApctlGetState(&state)) < 0) {
            int sw = sceWlanGetSwitchState();
            wifiSelFailed(&g_wifi, wifiSelWhy(furthest, (unsigned)rc, sw));
            return rc;
        }
        if (state == PSP_NET_APCTL_STATE_GOT_IP) {
            wifiSelUp(&g_wifi, idx);
            g_wifi_rounds = 0;
            return 0;
        }
        if (state == PSP_NET_APCTL_STATE_DISCONNECTED && last_state > 0) break;
        if (state != last_state) {
            char buf[64];
            snprintf(buf, sizeof(buf), "wifi[%d]: state %d/4", number, state);
            setStatus(buf, 0);
            last_state = state;
        }
        furthest = wifiSelFurther(furthest, state);
        int max_tries = (sceWlanGetSwitchState() || furthest) ? 200 : 80;
        if (tries++ >= max_tries) break;
        sceKernelDelayThread(100 * 1000);
    }
    int sw = sceWlanGetSwitchState();
    unsigned err = g_apctl_error;
    WifiWhy why = wifiSelWhy(furthest, err, sw);
    wifiSelFailed(&g_wifi, why);
    netdbgLog("wifi: slot %d failed at state %d err=0x%08X (%s)",
              number, furthest, err, wifiSelReason(why, g_wifi.saved[idx].kind != 0));
    sceNetApctlDisconnect();
    sceKernelDelayThread(500 * 1000);
    return err ? (int)err : -1;
}

static int wifiConnect(void) {
    wifiRefreshSaved();
    if (g_wifi.count == 0) {
        setStatus("no saved WiFi profiles on PSP", 1);
        return -1;
    }
    if (wifiSelHasOnlyProhibitedOpen(&g_wifi)) {
        setStatus("refusing open WiFi (same SSID or multiple profiles)", 1);
        netdbgLog("wifi: all %d saved profile(s) are prohibited open networks", g_wifi.count);
        return -1;
    }
    int last_rc = -1;
    int idx;
    while (g_running && (idx = wifiSelNext(&g_wifi)) >= 0) {
        int slot = g_wifi.saved[idx].number;
        char msg[64];
        snprintf(msg, sizeof(msg), "wifi: trying slot %d", slot);
        setStatus(msg, 0);
        int rc = wifiConnectSlot(idx);
        if (rc == 0) return 0;
        last_rc = rc;
    }
    wifiSelRoundReset(&g_wifi);
    if (++g_wifi_rounds % 3 == 0 && g_running) {
        const char *step = "?";
        netdbgLog("wifi: resetting network stack after %d failed rounds", g_wifi_rounds);
        netDown();
        netInitOnce(&step);
    }
    return last_rc;
}

static char *findHeader(char *haystack, const char *needle) {
    size_t nlen = strlen(needle);
    for (char *p = haystack; *p; p++)
        if (!strncasecmp(p, needle, nlen)) return p;
    return NULL;
}

static int httpGetHost(const char *host, int port, int use_tls, const char *path,
                       unsigned char **body_out, int *len_out,
                       int *http_status, char *ctype, int ctype_len) {
    *body_out = NULL; *len_out = 0; *http_status = 0;
    if (ctype_len > 0) ctype[0] = 0;

    PspConn conn;
    char err[96] = "";
    if (pspConnOpen(&conn, host, port, use_tls, 15, err, sizeof(err)) < 0) {
        setStatus(err[0] ? err : "connect failed", 1);
        return -1;
    }

    char tok_hdr[192] = "";
    if (cfg.token[0] && !strcmp(host, cfg.host) && port == cfg.port) {
        snprintf(tok_hdr, sizeof(tok_hdr), "X-RoboFrame-Token: %s\r\n", cfg.token);
    }

    char req[1216];
    int rl = snprintf(req, sizeof(req),
                      "GET %s HTTP/1.1\r\nHost: %s:%d\r\n"
                      "User-Agent: RoboFramePSP/2.0\r\n%sConnection: close\r\n\r\n",
                      path, host, port, tok_hdr);
    if (pspConnSendAll(&conn, req, rl, 15) != rl) {
        pspConnClose(&conn);
        setStatus("send failed", 1);
        return -1;
    }

    char hdr[8192];
    int hlen = 0, body_start = -1;
    while (hlen < (int)sizeof(hdr) - 1) {
        int n = pspConnRecvWait(&conn, hdr + hlen, sizeof(hdr) - 1 - hlen, 15000);
        if (n <= 0) break;
        hlen += n;
        hdr[hlen] = 0;
        char *sep = strstr(hdr, "\r\n\r\n");
        if (sep) { body_start = (int)(sep - hdr) + 4; break; }
    }
    if (body_start < 0) {
        char msg[64];
        snprintf(msg, sizeof(msg), "bad http response (errno %d)", errno);
        pspConnClose(&conn);
        setStatus(msg, 1);
        return -1;
    }

    *http_status = atoi(hdr + 9);

    int content_length = -1;
    char *p;
    if ((p = findHeader(hdr, "\r\ncontent-length:"))) content_length = atoi(p + 17);
    if ((p = findHeader(hdr, "\r\ndate:")) &&
        !strcmp(host, cfg.host) && port == cfg.port) {
        char dbuf[64];
        p += 7;
        while (*p == ' ') p++;
        int i = 0;
        while (p[i] && p[i] != '\r' && p[i] != '\n' && i < (int)sizeof(dbuf) - 1) {
            dbuf[i] = p[i];
            i++;
        }
        dbuf[i] = 0;
        timeSyncFromHttpDate(dbuf, conn.is_tls);
    }
    if ((p = findHeader(hdr, "\r\ncontent-type:")) && ctype_len > 0) {
        p += 15;
        while (*p == ' ') p++;
        int i = 0;
        while (p[i] && p[i] != '\r' && i < ctype_len - 1) { ctype[i] = p[i]; i++; }
        ctype[i] = 0;
    }

    int cap = content_length > 0 ? content_length : 256 * 1024;
    if (cap > 6 * 1024 * 1024) { pspConnClose(&conn); setStatus("response too large", 1); return -1; }
    unsigned char *body = malloc(cap);
    if (!body) { pspConnClose(&conn); setStatus("out of memory", 1); return -1; }

    int blen = hlen - body_start;
    if (blen > cap) blen = cap;
    memcpy(body, hdr + body_start, blen);

    while (content_length < 0 || blen < content_length) {
        if (blen == cap) {
            if (cap >= 6 * 1024 * 1024) break;
            cap *= 2;
            unsigned char *nb = realloc(body, cap);
            if (!nb) { free(body); pspConnClose(&conn); setStatus("out of memory", 1); return -1; }
            body = nb;
        }
        int n = pspConnRecvWait(&conn, body + blen, cap - blen, 15000);
        if (n <= 0) break;
        blen += n;
    }
    pspConnClose(&conn);

    if (content_length > 0 && blen < content_length) {
        free(body);
        setStatus("truncated response", 1);
        return -1;
    }
    *body_out = body;
    *len_out = blen;
    return 0;
}

static int httpGet(const char *path, unsigned char **body_out, int *len_out,
                   int *http_status, char *ctype, int ctype_len) {
    return httpGetHost(cfg.host, cfg.port, cfg.tls, path, body_out, len_out,
                       http_status, ctype, ctype_len);
}

/* ---------------------------------------------------------------- fetcher */

#define VIDEO_FPS 12
#define VIDEO_MAX_SEC 15

static long pickPostId(void) {
    char list_q[24] = "";
    if (g_active_list >= 0)
        snprintf(list_q, sizeof(list_q), "&list=%d", g_active_list);
    char path[768];
    snprintf(path, sizeof(path),
             "/random?json=1&width=%d&height=%d%s%s",
             SCR_W, SCR_H, list_q, cfg.extra_query);
    unsigned char *body; int blen, status;
    if (httpGet(path, &body, &blen, &status, NULL, 0) < 0) return -1;
    if (status != 200) {
        char msg[64];
        snprintf(msg, sizeof(msg), "server: HTTP %d on /random", status);
        setStatus(msg, 1);
        free(body);
        return -1;
    }
    char json[256] = {0};
    memcpy(json, body, blen < 255 ? blen : 255);
    free(body);
    cJSON *root = cJSON_Parse(json);
    if (!root) { setStatus("bad /random json", 1); return -1; }
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "id");
    long val = cJSON_IsNumber(id) ? (long)id->valuedouble : -1;
    cJSON_Delete(root);
    return val;
}

/* ------------------------------------------------------------ gif decode */

typedef struct { const unsigned char *buf; int len, pos; } GifMem;

static int gifMemRead(GifFileType *g, GifByteType *out, int n) {
    GifMem *m = g->UserData;
    if (n > m->len - m->pos) n = m->len - m->pos;
    memcpy(out, m->buf + m->pos, n);
    m->pos += n;
    return n;
}

static void gifBlitFrame(unsigned int *canvas, int cw, int ch,
                         GifFileType *gif, SavedImage *img, int transparent) {
    GifImageDesc *d = &img->ImageDesc;
    ColorMapObject *cmap = d->ColorMap ? d->ColorMap : gif->SColorMap;
    if (!cmap) return;
    static const int ipass_start[] = { 0, 4, 2, 1 };
    static const int ipass_step[]  = { 8, 8, 4, 2 };
    int row = 0;
    for (int pass = 0; pass < (d->Interlace ? 4 : 1); pass++) {
        int ystart = d->Interlace ? ipass_start[pass] : 0;
        int ystep  = d->Interlace ? ipass_step[pass] : 1;
        for (int y = ystart; y < d->Height; y += ystep, row++) {
            int cy = d->Top + y;
            if (cy < 0 || cy >= ch) continue;
            const GifByteType *src = img->RasterBits + (size_t)row * d->Width;
            unsigned int *dst = canvas + (size_t)cy * cw;
            for (int x = 0; x < d->Width; x++) {
                int cx = d->Left + x;
                int ci = src[x];
                if (cx < 0 || cx >= cw || ci == transparent ||
                    ci >= cmap->ColorCount)
                    continue;
                GifColorType c = cmap->Colors[ci];
                dst[cx] = 0xFF000000u | ((unsigned int)c.Blue << 16) |
                          ((unsigned int)c.Green << 8) | c.Red;
            }
        }
        if (!d->Interlace) break;
    }
}

static int decodeGif(Slot *slot, const unsigned char *buf, int len) {
    GifMem mem = { buf, len, 0 };
    int gerr = 0;
    GifFileType *gif = DGifOpen(&mem, gifMemRead, &gerr);
    if (!gif) { setStatus("gif open failed", 1); return -1; }
    if (DGifSlurp(gif) != GIF_OK || gif->ImageCount < 1) {
        DGifCloseFile(gif, &gerr);
        setStatus("gif decode failed", 1);
        return -1;
    }
    int w = gif->SWidth, h = gif->SHeight;
    if (w <= 0 || h <= 0 || w > BUF_W || h > TEX_H) {
        DGifCloseFile(gif, &gerr);
        setStatus("gif too large", 1);
        return -1;
    }

    size_t frame_bytes = (size_t)w * h * 4;
    int max_frames = (int)(MAX_ANIM_BYTES / frame_bytes);
    int nframes = gif->ImageCount < max_frames ? gif->ImageCount : max_frames;
    if (nframes < 1) nframes = 1;

    slotFreeAnim(slot);
    unsigned char *anim = NULL;
    while (nframes >= 1) {
        anim = malloc((size_t)nframes * frame_bytes);
        if (anim) break;
        if (nframes == 1) break;
        nframes /= 2;
    }
    unsigned int *delays = anim ? malloc(nframes * sizeof(unsigned int)) : NULL;
    unsigned int *canvas = anim ? malloc(frame_bytes) : NULL;
    if (!anim || !delays || !canvas) {
        free(anim); free(delays); free(canvas);
        DGifCloseFile(gif, &gerr);
        setStatus("gif: out of memory", 1);
        return -1;
    }
    for (size_t i = 0; i < frame_bytes / 4; i++) canvas[i] = 0xFF000000u;

    for (int i = 0; i < nframes; i++) {
        GraphicsControlBlock gcb = { .DelayTime = 10, .TransparentColor = -1,
                                     .DisposalMode = DISPOSAL_UNSPECIFIED };
        DGifSavedExtensionToGCB(gif, i, &gcb);
        gifBlitFrame(canvas, w, h, gif, &gif->SavedImages[i], gcb.TransparentColor);
        memcpy(anim + (size_t)i * frame_bytes, canvas, frame_bytes);
        unsigned int ms = (unsigned int)gcb.DelayTime * 10;
        delays[i] = ms < 20 ? 100 : ms;
        if (gcb.DisposalMode == DISPOSE_BACKGROUND ||
            gcb.DisposalMode == DISPOSE_PREVIOUS) {
            GifImageDesc *d = &gif->SavedImages[i].ImageDesc;
            for (int y = d->Top; y < d->Top + d->Height && y < h; y++)
                for (int x = d->Left; x < d->Left + d->Width && x < w; x++)
                    if (y >= 0 && x >= 0) canvas[(size_t)y * w + x] = 0xFF000000u;
        }
    }
    free(canvas);
    DGifCloseFile(gif, &gerr);

    slot->anim = anim;
    slot->delays_ms = delays;
    slot->nframes = nframes;
    slot->w = w;
    slot->h = h;
    memset(slot->pixels, 0, BUF_W * TEX_H * 4);
    slotShowFrame(slot, 0);
    return 0;
}

static int decodeMjpeg(Slot *slot, unsigned char *body, int blen) {
    if (blen > MAX_ANIM_BYTES) { free(body); return -2; }
    int cap = 64, n = 1;
    unsigned int *off = malloc(cap * sizeof(unsigned int));
    if (!off) { free(body); return -1; }
    off[0] = 0;
    for (int i = 0; i + 3 < blen; i++) {
        if (body[i] == 0xFF && body[i + 1] == 0xD9 &&
            body[i + 2] == 0xFF && body[i + 3] == 0xD8) {
            if (n == cap) {
                cap *= 2;
                unsigned int *no = realloc(off, cap * sizeof(unsigned int));
                if (!no) { free(off); free(body); return -1; }
                off = no;
            }
            off[n++] = i + 2;
            i += 2;
        }
    }

    tjhandle tj = tjInitDecompress();
    int w = 0, h = 0, subsamp = 0, colorspace = 0;
    if (!tj || tjDecompressHeader3(tj, body, blen, &w, &h, &subsamp,
                                   &colorspace) < 0 ||
        w <= 0 || h <= 0 || w > BUF_W || h > TEX_H) {
        if (tj) tjDestroy(tj);
        free(off); free(body);
        return -2;
    }
    tjDestroy(tj);

    slotFreeAnim(slot);
    memset(slot->pixels, 0, BUF_W * TEX_H * 4);
    slot->w = w;
    slot->h = h;
    slot->mjpeg = body;
    slot->mjpeg_off = off;
    slot->mjpeg_len = blen;
    slot->nframes = n;
    slot->frame_ms = 1000 / VIDEO_FPS;
    slot->frame = 0;
    slot->next_frame_tick = 0;
    if (mjpegShowFrame(slot, 0) < 0) {
        slotFreeAnim(slot);
        return -2;
    }
    return 0;
}

static int fetchImage(Slot *slot, long want_id, int replay) {
    long id = want_id >= 0 ? want_id : pickPostId();
    if (id < 0) return -1;

    char path[768];
    snprintf(path, sizeof(path),
             "/get?id=%ld&width=%d&height=%d&lowmem=%d&gif=1&deviceId=%s"
             "&vcodec=mjpeg&fps=%d&vmaxsec=%d%s",
             id, SCR_W, SCR_H, cfg.lowmem, cfg.device_id,
             VIDEO_FPS, VIDEO_MAX_SEC, replay ? "&record=0" : "");
    unsigned char *body; int blen, status;
    char ctype[64];
    if (httpGet(path, &body, &blen, &status, ctype, sizeof(ctype)) < 0) return -1;
    if (status == 503) { free(body); return -2; }
    if (status != 200) {
        char msg[64];
        snprintf(msg, sizeof(msg), "server: HTTP %d on /get", status);
        setStatus(msg, 1);
        free(body);
        return -1;
    }
    if (strncasecmp(ctype, "video/x-motion-jpeg", 19) == 0) {
        int rc = decodeMjpeg(slot, body, blen);
        if (rc == 0) { slot->id = id; setStatus("", 0); }
        return rc;
    }
    if (strncasecmp(ctype, "image/gif", 9) == 0) {
        int rc = decodeGif(slot, body, blen);
        free(body);
        if (rc == 0) { slot->id = id; setStatus("", 0); }
        return rc;
    }
    if (strncasecmp(ctype, "image/jpeg", 10) != 0) {
        free(body);
        return -2;
    }

    tjhandle tj = tjInitDecompress();
    if (!tj) { free(body); setStatus("tj init failed", 1); return -1; }
    int w = 0, h = 0, subsamp = 0, colorspace = 0;
    if (tjDecompressHeader3(tj, body, blen, &w, &h, &subsamp, &colorspace) < 0 ||
        w <= 0 || h <= 0 || w > BUF_W || h > TEX_H) {
        tjDestroy(tj); free(body);
        setStatus("jpeg header rejected", 1);
        return -1;
    }
    slotFreeAnim(slot);
    memset(slot->pixels, 0, BUF_W * TEX_H * 4);
    int rc = tjDecompress2(tj, body, blen, (unsigned char *)slot->pixels,
                           w, BUF_W * 4, h, TJPF_RGBA, TJFLAG_FASTDCT);
    tjDestroy(tj);
    free(body);
    if (rc < 0) { setStatus("jpeg decode failed", 1); return -1; }

    for (int y = 0; y < h; y++) {
        unsigned int *row = slot->pixels + y * BUF_W;
        for (int x = 0; x < w; x++) row[x] |= 0xFF000000;
    }
    sceKernelDcacheWritebackRange(slot->pixels, BUF_W * TEX_H * 4);
    slot->w = w;
    slot->h = h;
    slot->id = id;
    setStatus("", 0);
    return 0;
}

static void fetchAlertImage(const char *url) {
    if (!url || !url[0]) return;
    int use_tls = 0, def_port = 80;
    const char *p = NULL;
    if (!strncmp(url, "https://", 8)) { p = url + 8; use_tls = 1; def_port = 443; }
    else if (!strncmp(url, "http://", 7)) { p = url + 7; use_tls = 0; def_port = 80; }
    else return;
    const char *slash = strchr(p, '/');
    const char *host_end = slash ? slash : p + strlen(p);
    const char *colon = memchr(p, ':', (size_t)(host_end - p));
    char host[128] = "", path[256] = "/";
    int port = def_port;
    if (colon) {
        int hl = (int)(colon - p);
        if (hl >= (int)sizeof(host)) hl = sizeof(host) - 1;
        memcpy(host, p, hl); host[hl] = 0;
        port = atoi(colon + 1);
    } else {
        int hl = (int)(host_end - p);
        if (hl >= (int)sizeof(host)) hl = sizeof(host) - 1;
        memcpy(host, p, hl); host[hl] = 0;
    }
    if (slash) snprintf(path, sizeof(path), "%s", slash);

    unsigned char *body; int blen, status;
    char ctype[64];
    if (httpGetHost(host, port, use_tls, path, &body, &blen, &status, ctype, sizeof(ctype)) < 0) return;
    if (status != 200 || strncasecmp(ctype, "image/jpeg", 10) != 0) {
        free(body);
        return;
    }
    if (!g_alert_img_pixels) {
        g_alert_img_pixels = memalign(16, BUF_W * TEX_H * 4);
        if (!g_alert_img_pixels) { free(body); return; }
    }
    tjhandle tj = tjInitDecompress();
    int w = 0, h = 0, subsamp = 0, colorspace = 0;
    if (tj && tjDecompressHeader3(tj, body, blen, &w, &h, &subsamp, &colorspace) == 0 &&
        w > 0 && h > 0 && w <= BUF_W && h <= 160) {
        memset(g_alert_img_pixels, 0, BUF_W * TEX_H * 4);
        if (tjDecompress2(tj, body, blen, (unsigned char *)g_alert_img_pixels,
                          w, BUF_W * 4, h, TJPF_RGBA, TJFLAG_FASTDCT) == 0) {
            for (int y = 0; y < h; y++) {
                unsigned int *row = g_alert_img_pixels + y * BUF_W;
                for (int x = 0; x < w; x++) row[x] |= 0xFF000000;
            }
            sceKernelDcacheWritebackRange(g_alert_img_pixels, BUF_W * TEX_H * 4);
            g_alert_img_w = w;
            g_alert_img_h = h;
        }
    }
    if (tj) tjDestroy(tj);
    free(body);
}

static void parseTagLists(const char *json_str) {
    cJSON *root = cJSON_Parse(json_str);
    if (!root) return;
    const cJSON *arr = cJSON_IsArray(root) ? root
                     : cJSON_GetObjectItemCaseSensitive(root, "payload");
    if (!cJSON_IsArray(arr)) { cJSON_Delete(root); return; }

    int count = 0;
    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, arr) {
        if (count >= LISTS_MAX) break;
        char *dst = g_list_preview[count];
        dst[0] = 0;
        if (cJSON_IsString(item) && item->valuestring) {
            snprintf(dst, 48, "%s", item->valuestring);
        } else if (cJSON_IsArray(item)) {
            int pos = 0;
            const cJSON *tag = NULL;
            cJSON_ArrayForEach(tag, item) {
                if (cJSON_IsString(tag) && tag->valuestring && pos < 45) {
                    if (pos > 0) dst[pos++] = ' ';
                    int n = snprintf(dst + pos, 48 - pos, "%s", tag->valuestring);
                    if (n > 0) pos += n;
                }
            }
        }
        count++;
    }
    g_lists_count = count;
    cJSON_Delete(root);
}

static void fetchTagLists(void) {
    unsigned char *body; int blen, status;
    char path[256];
    snprintf(path, sizeof(path), "/rpc/tags.json");
    if (httpGet(path, &body, &blen, &status, NULL, 0) < 0) return;
    if (status == 200) {
        char *s = malloc(blen + 1);
        if (s) {
            memcpy(s, body, blen);
            s[blen] = 0;
            parseTagLists(s);
            free(s);
        }
    }
    free(body);
}

static void runAction(void) {
    int act = g_action;
    long id = g_action_id;
    g_action = ACT_NONE;
    if (act == ACT_LISTS) { fetchTagLists(); return; }
    if (act == ACT_ALERT_IMG) { fetchAlertImage(g_alert_img_url); return; }
    if (id <= 0) return;

    char path[256];
    snprintf(path, sizeof(path), "/%s?id=%ld",
             act == ACT_SAVE ? "save" : "block", id);
    unsigned char *body; int blen, status;
    if (httpGet(path, &body, &blen, &status, NULL, 0) < 0) {
        setToast(act == ACT_SAVE ? "save failed" : "block failed", 1, 3000);
        return;
    }
    free(body);
    if (status != 200) {
        char msg[48];
        snprintf(msg, sizeof(msg), "%s: HTTP %d",
                 act == ACT_SAVE ? "save" : "block", status);
        setToast(msg, 1, 3000);
        return;
    }
    if (act == ACT_SAVE) {
        setToast("saved", 0, 2000);
    } else {
        setToast("blocked", 0, 2000);
        histPurge(id);
        if (!g_ws_up) {
            g_req_id = -1;
            g_req_replay = 0;
            g_want_next = 1;
        }
    }
}

/* ------------------------------------------------------------ display/ws */

static void applyDisplayPower(int on, int report_ws) {
    if (g_display_on == on) return;
    g_display_on = on;
    int rc = 0;
    int hwb = -1;
    if (g_hw_display) {
        rc = kdispSetDisplay(on);
        hwb = kdispGetBrightness();
    }
    netdbgLog("display: %s (hw=%d rc=0x%08X hwb=%d)", on ? "ON" : "OFF",
              g_hw_display, (unsigned)rc, hwb);
    if (!report_ws) return;
    char msg[224];
    snprintf(msg, sizeof(msg),
             "{\"sessionId\":\"" SESSION_ID "\",\"action\":\"present\","
             "\"payload\":{\"deviceId\":\"%s\",\"present\":%s}}",
             cfg.device_id, on ? "true" : "false");
    wsEnqueue(msg);
    snprintf(msg, sizeof(msg),
             "{\"action\":\"reportDisplay\",\"payload\":{\"deviceId\":\"%s\","
             "\"state\":\"%s\",\"brightness\":%d}}",
             cfg.device_id, on ? "on" : "off", (int)g_brightness);
    wsEnqueue(msg);
}

static void reportSuppressState(int on) {
    char msg[192];
    snprintf(msg, sizeof(msg),
             "{\"action\":\"reportSuppress\",\"payload\":{\"deviceId\":\"%s\",\"state\":\"%s\"}}",
             cfg.device_id, on ? "on" : "off");
    wsEnqueue(msg);
}

static void reportVisibility(int visible) {
    char msg[192];
    snprintf(msg, sizeof(msg),
             "{\"action\":\"visibility\",\"payload\":{\"deviceId\":\"%s\",\"visible\":%s}}",
             cfg.device_id, visible ? "true" : "false");
    wsEnqueue(msg);
}

static void handleWsFrame(const char *json) {
    cJSON *root = cJSON_Parse(json);
    if (!root) return;

    const cJSON *act_j = cJSON_GetObjectItemCaseSensitive(root, "action");
    if (!cJSON_IsString(act_j) || !act_j->valuestring) {
        cJSON_Delete(root);
        return;
    }
    const char *action = act_j->valuestring;
    const cJSON *payload = cJSON_GetObjectItemCaseSensitive(root, "payload");

    if (!strcmp(action, "playback") && cJSON_IsObject(payload)) {
        const cJSON *drv = cJSON_GetObjectItemCaseSensitive(payload, "mergeDriver");
        g_we_are_driver = cJSON_IsString(drv) && drv->valuestring &&
                          !strcmp(drv->valuestring, cfg.device_id);
        const cJSON *cur = cJSON_GetObjectItemCaseSensitive(payload, "current");
        const cJSON *id_j = cJSON_IsObject(cur)
                          ? cJSON_GetObjectItemCaseSensitive(cur, "id") : NULL;
        long id = cJSON_IsNumber(id_j) ? (long)id_j->valuedouble : 0;
        if (id > 0 && id != g_slot[g_front].id && id != g_req_id) {
            g_req_id = id;
            g_req_replay = 0;
            g_want_next = 1;
        }
    } else if (!strcmp(action, "tagLists")) {
        parseTagLists(json);
    } else if (!strcmp(action, "weather")) {
        if (weatherParseFrame(json) == 0) {
            netdbgLog("weather: %s %.1f%s (h=%d d=%d)",
                      g_weather.condition, g_weather.temp, g_weather.temp_unit,
                      g_weather.hourly_count, g_weather.daily_count);
        }
    } else if (!strcmp(action, "displayState") && cJSON_IsObject(payload)) {
        const cJSON *tgt = cJSON_GetObjectItemCaseSensitive(payload, "target");
        if (!cJSON_IsString(tgt) || strcmp(tgt->valuestring, cfg.device_id) != 0) goto done;
        const cJSON *st = cJSON_GetObjectItemCaseSensitive(payload, "state");
        int on = -1;
        if (cJSON_IsBool(st)) on = cJSON_IsTrue(st);
        else if (cJSON_IsString(st) && st->valuestring)
            on = strcasecmp(st->valuestring, "off") != 0;
        if (on >= 0) applyDisplayPower(on, 1);
    } else if (!strcmp(action, "setBrightness") && cJSON_IsObject(payload)) {
        const cJSON *tgt = cJSON_GetObjectItemCaseSensitive(payload, "target");
        if (!cJSON_IsString(tgt) || strcmp(tgt->valuestring, cfg.device_id) != 0) goto done;
        const cJSON *br = cJSON_GetObjectItemCaseSensitive(payload, "brightness");
        if (cJSON_IsNumber(br)) {
            int b = (int)br->valuedouble;
            if (b < 0) b = 0;
            if (b > 255) b = 255;
            g_brightness = b;
            int hwb = -1;
            if (g_hw_display && g_display_on)
                hwb = kdispSetBrightness((b * 100) / 255);
            netdbgLog("display: brightness=%d (hwb=%d)", b, hwb);
            char msg[192];
            snprintf(msg, sizeof(msg),
                     "{\"action\":\"reportDisplay\",\"payload\":{\"deviceId\":\"%s\","
                     "\"state\":\"%s\",\"brightness\":%d}}",
                     cfg.device_id, g_display_on ? "on" : "off", b);
            wsEnqueue(msg);
        }
    } else if (!strcmp(action, "setSuppress") && cJSON_IsObject(payload)) {
        const cJSON *tgt = cJSON_GetObjectItemCaseSensitive(payload, "target");
        if (!cJSON_IsString(tgt) || strcmp(tgt->valuestring, cfg.device_id) != 0) goto done;
        const cJSON *st = cJSON_GetObjectItemCaseSensitive(payload, "state");
        int sup = -1;
        if (cJSON_IsBool(st)) sup = cJSON_IsTrue(st);
        else if (cJSON_IsString(st) && st->valuestring)
            sup = strcasecmp(st->valuestring, "on") == 0;
        if (sup >= 0) {
            g_suppressed = sup;
            netdbgLog("display: suppress=%s", sup ? "on" : "off");
            if (sup) applyDisplayPower(0, 1);
            reportSuppressState(sup);
        }
    } else if (!strcmp(action, "showText") && cJSON_IsObject(payload)) {
        const cJSON *txt = cJSON_GetObjectItemCaseSensitive(payload, "text");
        const cJSON *bg  = cJSON_GetObjectItemCaseSensitive(payload, "bgColorHex");
        const cJSON *img = cJSON_GetObjectItemCaseSensitive(payload, "imageUrl");
        if (cJSON_IsString(txt) && txt->valuestring) {
            snprintf(g_alert_text, sizeof(g_alert_text), "%s", txt->valuestring);
            g_alert_bg = parseHexColorABGR(cJSON_IsString(bg) ? bg->valuestring : NULL);
            g_alert_img_w = 0;
            g_alert_img_h = 0;
            if (cJSON_IsString(img) && img->valuestring && img->valuestring[0]) {
                snprintf(g_alert_img_url, sizeof(g_alert_img_url), "%s", img->valuestring);
                g_action = ACT_ALERT_IMG;
            } else {
                g_alert_img_url[0] = 0;
            }
            g_alert_active = 1;
            applyDisplayPower(1, 1); /* alerts bypass suppress */
            netdbgLog("alert: showText '%s'", g_alert_text);
        }
    } else if (!strcmp(action, "dismissText")) {
        g_alert_active = 0;
        netdbgLog("alert: dismissText");
    } else if (!strcmp(action, "playAudio") && cJSON_IsObject(payload)) {
        const cJSON *url = cJSON_GetObjectItemCaseSensitive(payload, "url");
        if (cJSON_IsString(url) && url->valuestring && url->valuestring[0]) {
            audioPlayUrl(url->valuestring);
        }
    } else if (!strcmp(action, "stopAudio")) {
        audioStopUrl();
        netdbgLog("audio: stopAudio");
    } else if (!strcmp(action, "searchEmpty") && cJSON_IsObject(payload)) {
        const cJSON *q = cJSON_GetObjectItemCaseSensitive(payload, "query");
        char msg[96];
        snprintf(msg, sizeof(msg), "search empty: %.60s",
                 (cJSON_IsString(q) && q->valuestring) ? q->valuestring : "");
        setToast(msg, 1, 4000);
    } else if (!strcmp(action, "refresh")) {
        netdbgLog("ws: refresh requested");
        g_req_id = -1;
        g_req_replay = 0;
        g_want_next = 1;
    } else if (!strcmp(action, "playVideo") || !strcmp(action, "playScene")) {
        netdbgLog("ws: %s ignored (not supported on PSP)", action);
    } else if (!strcmp(action, "stopVideo") || !strcmp(action, "stopScene") ||
               !strcmp(action, "pong") || !strcmp(action, "update") ||
               !strcmp(action, "displayDisconnect")) {
        /* recognized & handled as no-op */
    }

done:
    cJSON_Delete(root);
}

static void enqueueSlideshowConfig(void) {
    if (!g_ws_up) return;
    char cfgmsg[384];
    snprintf(cfgmsg, sizeof(cfgmsg),
             "{\"sessionId\":\"" SESSION_ID "\",\"action\":\"slideshowConfig\","
             "\"payload\":{\"deviceId\":\"%s\",\"interval\":%d,"
             "\"ratio\":%.3f,\"width\":%d,\"height\":%d,"
             "\"lowmem\":%s,\"gif\":true}}",
             cfg.device_id, cfg.dwell_sec * 1000,
             cfg.ratio_mode == 0 ? 1.765 : 0.0,
             SCR_W, SCR_H, cfg.lowmem ? "true" : "false");
    wsEnqueue(cfgmsg);
}

static void enqueueDisplaySync(int enabled) {
    if (!g_ws_up) return;
    char msg[128];
    snprintf(msg, sizeof(msg),
             "{\"sessionId\":\"" SESSION_ID "\","
             "\"action\":\"displaySync\","
             "\"payload\":{\"enabled\":%s}}",
             enabled ? "true" : "false");
    wsEnqueue(msg);
}

static void applySettingDelta(int idx, int dir) {
    static const float CLOCK_SIZES[] = { 1.0f, 1.2f, 1.4f, 1.8f };
    switch (idx) {
    case 0: /* Display Sync */
        cfg.display_sync = !cfg.display_sync;
        enqueueDisplaySync(cfg.display_sync);
        break;
    case 1: /* Ratio Mode */
        cfg.ratio_mode = !cfg.ratio_mode;
        enqueueSlideshowConfig();
        break;
    case 2: /* Clock HUD */
        cfg.clock_on = !cfg.clock_on;
        break;
    case 3: /* Weather HUD */
        cfg.weather_on = !cfg.weather_on;
        break;
    case 4: { /* Clock Size */
        int cur = 2;
        for (int i = 0; i < 4; i++)
            if (cfg.clock_size <= CLOCK_SIZES[i] + 0.05f) { cur = i; break; }
        cur = (cur + dir + 4) % 4;
        cfg.clock_size = CLOCK_SIZES[cur];
        break;
    }
    case 5: { /* Brightness (%) */
        int pct = (g_brightness * 100 + 127) / 255;
        pct = ((pct + 5) / 10) * 10 + dir * 10;
        if (pct < 10) pct = 10;
        if (pct > 100) pct = 100;
        g_brightness = (pct * 255 + 50) / 100;
        if (g_hw_display && g_display_on) kdispSetBrightness(pct);
        if (g_ws_up) {
            char msg[192];
            snprintf(msg, sizeof(msg),
                     "{\"action\":\"reportDisplay\",\"payload\":{\"deviceId\":\"%s\","
                     "\"state\":\"%s\",\"brightness\":%d}}",
                     cfg.device_id, g_display_on ? "on" : "off", (int)g_brightness);
            wsEnqueue(msg);
        }
        break;
    }
    case 6: /* Slide Interval (s) */
        if (dir > 0) {
            cfg.dwell_sec += cfg.dwell_sec < 10 ? 1 : (cfg.dwell_sec < 60 ? 5 : 15);
        } else {
            cfg.dwell_sec -= cfg.dwell_sec <= 10 ? 1 : (cfg.dwell_sec <= 60 ? 5 : 15);
        }
        if (cfg.dwell_sec < 3) cfg.dwell_sec = 3;
        if (cfg.dwell_sec > 300) cfg.dwell_sec = 300;
        enqueueSlideshowConfig();
        break;
    case 7: /* Fade Duration */
        cfg.fade_ms += dir * 100;
        if (cfg.fade_ms < 0) cfg.fade_ms = 0;
        if (cfg.fade_ms > 1500) cfg.fade_ms = 1500;
        break;
    case 8: /* Ken Burns */
        cfg.ken_burns = !cfg.ken_burns;
        break;
    case 9: /* Camera Motion */
        cfg.cam_enabled = !cfg.cam_enabled;
        if (cfg.cam_enabled) cameraStart(&g_running);
        break;
    case 10: /* Cam Pixel Thresh */
        cfg.cam_pixel_thresh += dir * 2;
        if (cfg.cam_pixel_thresh < 4) cfg.cam_pixel_thresh = 4;
        if (cfg.cam_pixel_thresh > 200) cfg.cam_pixel_thresh = 200;
        break;
    case 11: /* Cam Motion % */
        cfg.cam_motion_pct += dir;
        if (cfg.cam_motion_pct < 1) cfg.cam_motion_pct = 1;
        if (cfg.cam_motion_pct > 50) cfg.cam_motion_pct = 50;
        break;
    case 12: /* Cam Idle Sleep */
        cfg.cam_idle_sec += dir * 5;
        if (cfg.cam_idle_sec < 5) cfg.cam_idle_sec = 5;
        if (cfg.cam_idle_sec > 300) cfg.cam_idle_sec = 300;
        break;
    case 13: /* Alarm Volume */
        cfg.alarm_volume += dir * 5;
        if (cfg.alarm_volume < 0) cfg.alarm_volume = 0;
        if (cfg.alarm_volume > 100) cfg.alarm_volume = 100;
        break;
    case 14: /* Audio Volume */
        cfg.audio_volume += dir * 5;
        if (cfg.audio_volume < 0) cfg.audio_volume = 0;
        if (cfg.audio_volume > 100) cfg.audio_volume = 100;
        break;
    case 15: /* Snooze Minutes */
        cfg.alarm_snooze_min += dir;
        if (cfg.alarm_snooze_min < 1) cfg.alarm_snooze_min = 1;
        if (cfg.alarm_snooze_min > 30) cfg.alarm_snooze_min = 30;
        break;
    }
}

static int wsThread(SceSize args, void *argp) {
    while (g_running && !g_net_ready) sceKernelDelayThread(200 * 1000);

    int backoff_s = 2;
    while (g_running && !g_ws_denied) {
        while (g_running && !g_net_ready) sceKernelDelayThread(200 * 1000);
        if (!g_running || g_ws_denied) break;
        WsConn ws;
        if (wsConnect(&ws, cfg.host, cfg.port, cfg.tls, "/rpc/ws", cfg.token) < 0) {
            sceKernelDelayThread(backoff_s * 1000 * 1000);
            if (backoff_s < 30) backoff_s *= 2;
            continue;
        }
        backoff_s = 2;

        char cfgmsg[384];
        snprintf(cfgmsg, sizeof(cfgmsg),
                 "{\"sessionId\":\"" SESSION_ID "\",\"action\":\"slideshowConfig\","
                 "\"payload\":{\"deviceId\":\"%s\",\"interval\":%d,"
                 "\"ratio\":%.3f,\"width\":%d,\"height\":%d,"
                 "\"lowmem\":%s,\"gif\":true}}",
                 cfg.device_id, cfg.dwell_sec * 1000,
                 cfg.ratio_mode == 0 ? 1.765 : 0.0,
                 SCR_W, SCR_H, cfg.lowmem ? "true" : "false");
        if (wsSendText(&ws, cfgmsg) < 0) { wsClose(&ws); continue; }
        g_ws_up = 1;
        setToast("sync: connected", 0, 2000);
        if (cfg.display_sync) enqueueDisplaySync(1);

        /* Proactively report initial state so HA/MQTT discovery creates all
         * entities (backlight, suppress, motion, connected) immediately. */
        {
            char msg[224];
            if (g_hw_display && g_display_on) {
                int hwb = kdispGetBrightness();
                if (hwb >= 0 && hwb <= 100)
                    g_brightness = (hwb * 255 + 50) / 100;
            }
            snprintf(msg, sizeof(msg),
                     "{\"sessionId\":\"" SESSION_ID "\",\"action\":\"present\","
                     "\"payload\":{\"deviceId\":\"%s\",\"present\":%s}}",
                     cfg.device_id, g_display_on ? "true" : "false");
            wsEnqueue(msg);
            snprintf(msg, sizeof(msg),
                     "{\"action\":\"reportDisplay\",\"payload\":{\"deviceId\":\"%s\","
                     "\"state\":\"%s\",\"brightness\":%d}}",
                     cfg.device_id, g_display_on ? "on" : "off", (int)g_brightness);
            wsEnqueue(msg);
            reportSuppressState(g_suppressed);
            int vis = cameraWantDisplayOn();
            if (vis >= 0) {
                g_last_cam_vis = vis;
                reportVisibility(vis);
            }
        }

        static char rxbuf[32 * 1024];
        u64 last_rx, now, freq = sceRtcGetTickResolution();
        sceRtcGetCurrentTick(&last_rx);

        while (g_running) {
            while (g_outq_r != g_outq_w) {
                if (wsSendText(&ws, g_outq[g_outq_r]) < 0) goto drop;
                g_outq_r = (g_outq_r + 1) % OUTQ_N;
            }
            int code = 0;
            int n = wsPoll(&ws, rxbuf, sizeof(rxbuf), 200, &code);
            if (n < 0) {
                if (code == 1008) g_ws_denied = 1;
                break;
            }
            sceRtcGetCurrentTick(&now);
            if (n > 0) {
                last_rx = now;
                handleWsFrame(rxbuf);
            } else if ((now - last_rx) / freq > 45) {
                break;
            }
        }
drop:
        g_ws_up = 0;
        g_we_are_driver = 0;
        wsClose(&ws);
        if (g_ws_denied) {
            setStatus("ws: token rejected (1008)", 1);
        } else if (g_running) {
            setToast("sync: reconnecting", 1, 3000);
            sceKernelDelayThread(2 * 1000 * 1000);
        }
    }
    return 0;
}

static void updateWifiTelemetry(void) {
    union SceNetApctlInfo info;
    if (sceNetApctlGetInfo(PSP_NET_APCTL_INFO_STRENGTH, &info) == 0)
        g_wifi_strength = (int)info.strength;
    if (sceNetApctlGetInfo(PSP_NET_APCTL_INFO_CHANNEL, &info) == 0)
        g_wifi_channel = (int)info.channel;
}

static void applyWlanLowPower(void) {
    if (!g_hw_display) return;
    int txrc = kdispWlanSetTxPower(0);
    int psrc = kdispWlanSetPsMode(1, 1);
    netdbgLog("wifi: low-power tx=0(3dBm) rc=0x%X psm=1,1 rc=0x%X",
              (unsigned)txrc, (unsigned)psrc);
}

static int wifiEnsureConnected(void) {
    int state = 0;
    if (g_net_modules == 6 &&
        sceNetApctlGetState(&state) == 0 && state == PSP_NET_APCTL_STATE_GOT_IP) {
        if (!g_net_ready) {
            union SceNetApctlInfo info;
            if (sceNetApctlGetInfo(PSP_NET_APCTL_INFO_IP, &info) == 0)
                snprintf(g_local_ip, sizeof(g_local_ip), "%s", info.ip);
            sceRtcGetCurrentTick(&g_wifi_up_tick);
            g_net_ready = 1;
            applyWlanLowPower();
        }
        updateWifiTelemetry();
        return 0;
    }

    g_net_ready = 0;
    g_wifi_up_tick = 0;
    g_wifi_strength = 0;
    g_wifi_channel = 0;
    setToast("wifi: reconnecting", 1, 3000);
    if (g_net_modules < 6) {
        const char *step = "?";
        int irc = netInitOnce(&step);
        if (irc < 0) return irc;
    }
    if (g_net_modules == 6) {
        sceNetApctlDisconnect();
        sceKernelDelayThread(800 * 1000);
    }

    int rc = wifiConnect();
    if (rc < 0) {
        char err[96];
        snprintf(err, sizeof(err), "wifi connect failed 0x%08X%s", rc,
                 (rc & 0xFFFF0000) == (int)0x80410000 ? " (WLAN switch?)" : "");
        setStatus(err, 1);
        return rc;
    }

    union SceNetApctlInfo info;
    if (sceNetApctlGetInfo(PSP_NET_APCTL_INFO_IP, &info) == 0) {
        snprintf(g_local_ip, sizeof(g_local_ip), "%s", info.ip);
        char msg[64];
        snprintf(msg, sizeof(msg), "connected: %s", info.ip);
        setStatus(msg, 0);
    }
    sceRtcGetCurrentTick(&g_wifi_up_tick);
    updateWifiTelemetry();
    g_net_ready = 1;
    applyWlanLowPower();
    return 0;
}

static int fetchThread(SceSize args, void *argp) {
    setStatus("connecting to wifi", 0);
    while (g_running && wifiEnsureConnected() < 0) {
        sceKernelDelayThread(5 * 1000 * 1000);
    }
    if (!g_running) return 0;

    int unsupported_streak = 0;
    long fail_id = -1;
    int fail_streak = 0;
    int wifi_check_ticks = 0;
    while (g_running) {
        if (++wifi_check_ticks >= 40) { /* ~2 s at 50 ms idle sleep */
            wifi_check_ticks = 0;
            if (wifiEnsureConnected() < 0) {
                sceKernelDelayThread(3 * 1000 * 1000);
                continue;
            }
        }
        if (g_action != ACT_NONE) runAction();
        if (!g_want_next || g_incoming) {
            sceKernelDelayThread(50 * 1000);
            continue;
        }
        int back = g_front ^ 1;
        long want_id = g_req_id;
        int replay = g_req_replay;
        int frc = fetchImage(&g_slot[back], want_id, replay);
        if (frc == 0) {
            g_incoming_replay = replay;
            g_req_id = -1;
            g_req_replay = 0;
            g_want_next = 0;
            g_incoming = 1;
            fail_id = -1;
            fail_streak = 0;
        } else if (frc == -2 || (want_id >= 0 && g_ws_up && want_id == fail_id && ++fail_streak >= 2)) {
            fail_id = -1;
            fail_streak = 0;
            g_req_id = -1;
            g_req_replay = 0;
            if (want_id >= 0 && g_ws_up) {
                if (g_last_ready_id != want_id) {
                    g_last_ready_id = want_id;
                    char msg[160];
                    snprintf(msg, sizeof(msg),
                             "{\"sessionId\":\"" SESSION_ID "\","
                             "\"action\":\"imageReady\","
                             "\"payload\":{\"id\":%ld}}", want_id);
                    wsEnqueue(msg);
                }
                g_want_next = 0;
                continue;
            }
            if (++unsupported_streak >= 4) {
                unsupported_streak = 0;
                sceKernelDelayThread(5 * 1000 * 1000);
            }
            continue;
        } else {
            if (want_id >= 0) {
                if (want_id != fail_id) { fail_id = want_id; fail_streak = 1; }
            }
            sceKernelDelayThread(5 * 1000 * 1000);
        }
        unsupported_streak = 0;
    }
    return 0;
}

/* ----------------------------------------------------- netdbg commands */

static void handleDebugCmd(const char *cmd, char *reply, int rlen) {
    if (!strcmp(cmd, "help")) {
        snprintf(reply, rlen,
                 "commands:\n"
                 "  status            - overall kiosk status\n"
                 "  mem               - free/max heap memory\n"
                 "  cam               - camera status & thresholds\n"
                 "  cam thresh <n>    - set pixel diff threshold (4..200)\n"
                 "  cam pct <n>       - set motion %% threshold (1..100)\n"
                 "  cam idle <sec>    - set idle sleep timeout\n"
                 "  cam sim           - simulate motion event\n"
                 "  display on|off    - toggle display power\n"
                 "  bright <0..255>   - set software brightness\n"
                 "  suppress on|off   - toggle wake suppressor\n"
                 "  next | reshuffle  - advance / reshuffle slideshow\n"
                 "  text <msg>        - show alert overlay\n"
                 "  dismiss           - dismiss alert overlay\n"
                 "  play <url>        - play WAV/MP3 via speaker\n"
                 "  stop              - stop audio playback\n"
                 "  alarm list|test|dismiss|add HH:MM\n"
                 "  weather           - print current weather\n"
                 "  time              - print synced clock status\n"
                 "  ui slideshow|weather|alarms\n"
                 "  ls [ms0:/path]    - list directory on memory card\n"
                 "  get <ms0:/path>   - download file from memory card\n"
                 "  put <file> <size> - upload app file or ms0:/path (max 32 MB)\n"
                 "  rm|mkdir <ms0:/>  - delete file/dir or create dir\n"
                 "  mv <src> <dst>    - rename/move under ms0:/\n"
                 "  relaunch | quit\n");
    } else if (!strcmp(cmd, "status")) {
        int hwb = g_hw_display ? kdispGetBrightness() : -1;
        u64 snow = 0, sfreq = sceRtcGetTickResolution();
        sceRtcGetCurrentTick(&snow);
        unsigned long wup = (g_net_ready && g_wifi_up_tick && snow >= g_wifi_up_tick)
            ? (unsigned long)((snow - g_wifi_up_tick) / sfreq) : 0;
        snprintf(reply, rlen,
                 "ip=%s rssi=%d%% ch=%d up=%lus ws=%d tls=%d sec=%s tsync=%d display=%d bright=%d hwb=%d suppress=%d hw_kdisp=%d\n"
                 "cam=%s active=%d motion=%d (%d%%) frames=%lu\n"
                 "front_id=%ld ui=%d alert=%d alarm_ringing=%d audio=%d\n",
                 g_local_ip, g_wifi_strength, g_wifi_channel, wup,
                 g_ws_up, cfg.tls, netdbgIsEncrypted() ? "rfs1" : "plain",
                 timeSyncIsSynced(),
                 g_display_on, g_brightness, hwb, g_suppressed, g_hw_display,
                 g_cam_status.state, g_cam_status.active, g_cam_status.motion_detected,
                 g_cam_status.last_motion_pct, g_cam_status.frames,
                 g_slot[g_front].id, g_ui_mode, g_alert_active,
                 g_alarms.ringing, audioIsPlayingUrl());
    } else if (!strcmp(cmd, "mem")) {
        snprintf(reply, rlen, "free=%d KB  max_block=%d KB\n",
                 sceKernelTotalFreeMemSize() / 1024,
                 sceKernelMaxFreeMemSize() / 1024);
    } else if (!strcmp(cmd, "wlaninfo")) {
        if (!g_hw_display) snprintf(reply, rlen, "ERR no kdisp\n");
        else kdispWlanInfo(reply, rlen);
    } else if (!strncmp(cmd, "wlan txpower ", 13)) {
        if (!g_hw_display) snprintf(reply, rlen, "ERR no kdisp\n");
        else {
            int lvl = atoi(cmd + 13);
            int rc = kdispWlanSetTxPower(lvl);
            snprintf(reply, rlen, "wlan txpower level=%d (%d dBm) rc=0x%08X\n",
                     lvl, lvl + 3, (unsigned)rc);
        }
    } else if (!strncmp(cmd, "wlan psm ", 9)) {
        if (!g_hw_display) snprintf(reply, rlen, "ERR no kdisp\n");
        else {
            int mode = 0, param = 0;
            sscanf(cmd + 9, "%d %d", &mode, &param);
            int rc = kdispWlanSetPsMode(mode, param);
            snprintf(reply, rlen, "wlan psm mode=%d param=%d rc=0x%08X\n",
                     mode, param, (unsigned)rc);
        }
    } else if (!strcmp(cmd, "power")) {
        snprintf(reply, rlen,
                 "ac=%d chg=%d bat=%d%% volt=%dmV temp=%dC cpu=%dMHz bus=%dMHz\n",
                 scePowerIsPowerOnline(), scePowerIsBatteryCharging(),
                 scePowerGetBatteryLifePercent(), scePowerGetBatteryVolt(),
                 scePowerGetBatteryTemp(), scePowerGetCpuClockFrequency(),
                 scePowerGetBusClockFrequency());
    } else if (!strcmp(cmd, "cam")) {
        snprintf(reply, rlen,
                 "state=%s active=%d err=0x%08X frames=%lu pct=%d%% idle=%ds/%ds thresh=%d req=%d%%\n",
                 g_cam_status.state, g_cam_status.active, g_cam_status.error_code,
                 g_cam_status.frames, g_cam_status.last_motion_pct,
                 g_cam_status.sec_since_motion, cfg.cam_idle_sec,
                 cfg.cam_pixel_thresh, cfg.cam_motion_pct);
    } else if (!strncmp(cmd, "cam thresh ", 11)) {
        cfg.cam_pixel_thresh = atoi(cmd + 11);
        snprintf(reply, rlen, "OK cam_pixel_thresh=%d\n", cfg.cam_pixel_thresh);
    } else if (!strncmp(cmd, "cam pct ", 8)) {
        cfg.cam_motion_pct = atoi(cmd + 8);
        snprintf(reply, rlen, "OK cam_motion_pct=%d\n", cfg.cam_motion_pct);
    } else if (!strncmp(cmd, "cam idle ", 9)) {
        cfg.cam_idle_sec = atoi(cmd + 9);
        snprintf(reply, rlen, "OK cam_idle_sec=%d\n", cfg.cam_idle_sec);
    } else if (!strcmp(cmd, "cam sim")) {
        cameraSimulateMotion();
        snprintf(reply, rlen, "OK simulated motion\n");
    } else if (!strcmp(cmd, "display on")) {
        applyDisplayPower(1, 1);
        snprintf(reply, rlen, "OK display on\n");
    } else if (!strcmp(cmd, "display off")) {
        applyDisplayPower(0, 1);
        snprintf(reply, rlen, "OK display off\n");
    } else if (!strncmp(cmd, "bright ", 7)) {
        int b = atoi(cmd + 7);
        if (b < 0) b = 0;
        if (b > 255) b = 255;
        g_brightness = b;
        int hwb = -1;
        if (g_hw_display && g_display_on)
            hwb = kdispSetBrightness((b * 100) / 255);
        snprintf(reply, rlen, "OK brightness=%d hwb=%d\n", b, hwb);
    } else if (!strcmp(cmd, "suppress on")) {
        g_suppressed = 1; applyDisplayPower(0, 1); reportSuppressState(1);
        snprintf(reply, rlen, "OK suppress on\n");
    } else if (!strcmp(cmd, "suppress off")) {
        g_suppressed = 0; reportSuppressState(0);
        snprintf(reply, rlen, "OK suppress off\n");
    } else if (!strcmp(cmd, "next")) {
        if (g_ws_up) wsEnqueue("{\"sessionId\":\"" SESSION_ID "\",\"action\":\"requestNext\",\"payload\":{}}");
        else { g_req_id = -1; g_want_next = 1; }
        snprintf(reply, rlen, "OK next\n");
    } else if (!strcmp(cmd, "reshuffle")) {
        if (g_ws_up) wsEnqueue("{\"sessionId\":\"" SESSION_ID "\",\"action\":\"reshuffle\",\"payload\":{}}");
        snprintf(reply, rlen, "OK reshuffle\n");
    } else if (!strncmp(cmd, "text ", 5)) {
        snprintf(g_alert_text, sizeof(g_alert_text), "%s", cmd + 5);
        g_alert_bg = 0xFF502010u;
        g_alert_img_w = g_alert_img_h = 0;
        g_alert_active = 1;
        applyDisplayPower(1, 1);
        snprintf(reply, rlen, "OK alert shown\n");
    } else if (!strcmp(cmd, "dismiss")) {
        g_alert_active = 0;
        snprintf(reply, rlen, "OK alert dismissed\n");
    } else if (!strncmp(cmd, "play ", 5)) {
        audioPlayUrl(cmd + 5);
        snprintf(reply, rlen, "OK playing\n");
    } else if (!strcmp(cmd, "stop")) {
        audioStopUrl();
        snprintf(reply, rlen, "OK stopped\n");
    } else if (!strcmp(cmd, "alarm list")) {
        int pos = 0;
        for (int i = 0; i < g_alarms.count && pos < rlen - 64; i++) {
            char db[16];
            alarmFormatDays(g_alarms.items[i].days_mask, db, sizeof(db));
            pos += snprintf(reply + pos, rlen - pos, "#%d %s %02d:%02d %s %s\n",
                            i, g_alarms.items[i].enabled ? "ON " : "OFF",
                            g_alarms.items[i].hour, g_alarms.items[i].minute,
                            db, g_alarms.items[i].label);
        }
        if (g_alarms.count == 0) snprintf(reply, rlen, "(no alarms)\n");
    } else if (!strcmp(cmd, "time")) {
        char tbuf[128];
        timeSyncStatus(tbuf, sizeof(tbuf));
        snprintf(reply, rlen, "%s\n", tbuf);
    } else if (!strcmp(cmd, "alarm test")) {
        ScePspDateTime now;
        timeSyncGetLocal(&now);
        alarmTriggerTest(&now, "Debug test alarm");
        audioSetAlarmRinging(1);
        applyDisplayPower(1, 1);
        snprintf(reply, rlen, "OK alarm ringing\n");
    } else if (!strcmp(cmd, "alarm dismiss")) {
        alarmDismiss();
        audioSetAlarmRinging(0);
        snprintf(reply, rlen, "OK alarm dismissed\n");
    } else if (!strncmp(cmd, "alarm add ", 10)) {
        int hh = 7, mm = 30;
        if (sscanf(cmd + 10, "%d:%d", &hh, &mm) == 2 &&
            hh >= 0 && hh <= 23 && mm >= 0 && mm <= 59) {
            int idx = alarmAddDefault();
            if (idx >= 0) {
                g_alarms.items[idx].hour = hh;
                g_alarms.items[idx].minute = mm;
                alarmSave();
                snprintf(reply, rlen, "OK added alarm #%d %02d:%02d\n", idx, hh, mm);
            } else {
                snprintf(reply, rlen, "ERR alarm list full\n");
            }
        } else {
            snprintf(reply, rlen, "ERR usage: alarm add HH:MM\n");
        }
    } else if (!strcmp(cmd, "weather")) {
        if (g_weather.valid) {
            snprintf(reply, rlen, "%s %.1f%s hum=%d%% wind=%.1fm/s h=%d d=%d\n",
                     g_weather.condition, g_weather.temp, g_weather.temp_unit,
                     g_weather.humidity, g_weather.wind_ms,
                     g_weather.hourly_count, g_weather.daily_count);
        } else {
            snprintf(reply, rlen, "(no weather data)\n");
        }
    } else if (!strcmp(cmd, "ui slideshow")) {
        g_ui_mode = UI_SLIDESHOW; snprintf(reply, rlen, "OK\n");
    } else if (!strcmp(cmd, "ui weather")) {
        g_ui_mode = UI_WEATHER; snprintf(reply, rlen, "OK\n");
    } else if (!strcmp(cmd, "ui alarms")) {
        g_ui_mode = UI_ALARMS; snprintf(reply, rlen, "OK\n");
    } else if (!strcmp(cmd, "ui settings")) {
        g_ui_mode = UI_SETTINGS; snprintf(reply, rlen, "OK\n");
    } else if (!strcmp(cmd, "save")) {
        int ok = configSave() == 0;
        snprintf(reply, rlen, ok ? "OK saved config.txt\n" : "ERR save failed\n");
    } else {
        snprintf(reply, rlen, "ERR unknown cmd '%s' (try 'help')\n", cmd);
    }
}

/* -------------------------------------------------------------- rendering */

static unsigned int __attribute__((aligned(16))) g_list[256 * 1024 / 4];

static void guInit(void) {
    sceGuInit();
    sceGuStart(GU_DIRECT, g_list);
    sceGuDrawBuffer(GU_PSM_8888, (void *)0, BUF_W);
    sceGuDispBuffer(SCR_W, SCR_H, (void *)(BUF_W * SCR_H * 4), BUF_W);
    sceGuDepthBuffer((void *)(BUF_W * SCR_H * 4 * 2), BUF_W);
    sceGuOffset(2048 - SCR_W / 2, 2048 - SCR_H / 2);
    sceGuViewport(2048, 2048, SCR_W, SCR_H);
    sceGuDepthRange(65535, 0);
    sceGuScissor(0, 0, SCR_W, SCR_H);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuDepthMask(GU_TRUE);
    sceGuShadeModel(GU_SMOOTH);
    sceGuFrontFace(GU_CW);
    sceGuDisable(GU_CULL_FACE);
    sceGuEnable(GU_TEXTURE_2D);
    sceGuEnable(GU_BLEND);
    sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
    sceGuClearColor(0xFF000000);
    sceGuClearDepth(0);
    sceGuFinish();
    sceGuSync(0, 0);
    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_TRUE);
}

typedef struct {
    float u, v;
    unsigned int color;
    short x, y, z;
    short pad;
} SlotVertex;

#define SLOT_VFMT (GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D)

static void drawSlot(const Slot *s, int alpha, float kb_progress) {
    if (!s->w || !s->h || alpha <= 0) return;
    int dst_x0 = (SCR_W - s->w) / 2;
    int dst_y0 = (SCR_H - s->h) / 2;
    int dst_w = s->w;
    int dst_h = s->h;
    unsigned int color = ((unsigned int)alpha << 24) | 0x00FFFFFF;

    float u0 = 0.0f, v0 = 0.0f;
    float u1 = (float)s->w, v1 = (float)s->h;
    if (cfg.ken_burns && !s->anim && !s->mjpeg && s->w >= 64 && s->h >= 64) {
        float p = kb_progress;
        if (p < 0.0f) p = 0.0f;
        if (p > 1.0f) p = 1.0f;
        float e = p * p * (3.0f - 2.0f * p); /* smoothstep */

        /* Fill the full 480x272 screen using aspect-preserving cover crop for
         * landscape/near-landscape images; keep portraits aspect-fit. */
        float src_aspect = (float)s->w / (float)s->h;
        float dst_aspect = (float)SCR_W / (float)SCR_H;
        float base_cw = (float)s->w;
        float base_ch = (float)s->h;
        if (src_aspect >= 1.15f) {
            dst_x0 = 0;
            dst_y0 = 0;
            dst_w = SCR_W;
            dst_h = SCR_H;
            if (src_aspect > dst_aspect) {
                base_ch = (float)s->h;
                base_cw = base_ch * dst_aspect;
            } else {
                base_cw = (float)s->w;
                base_ch = base_cw / dst_aspect;
            }
        }

        unsigned int h = (unsigned int)((unsigned long)s->id * 2654435761u);
        int zoom_in = (h & 1u) == 0u;
        int dx_bits = (int)((h >> 1) & 3u);
        int dy_bits = (int)((h >> 3) & 3u);
        int dir_x = dx_bits == 0 ? -1 : (dx_bits == 1 ? 1 : 0);
        int dir_y = dy_bits == 0 ? -1 : (dy_bits == 1 ? 1 : 0);
        if (dir_x == 0 && dir_y == 0) dir_x = 1;

        const float max_zoom = 1.28f;
        float z = zoom_in ? (1.0f + (max_zoom - 1.0f) * e)
                          : (max_zoom - (max_zoom - 1.0f) * e);
        float cw = base_cw / z;
        float ch = base_ch / z;
        float max_ox = (float)s->w - cw;
        float max_oy = (float)s->h - ch;
        if (max_ox < 0.0f) max_ox = 0.0f;
        if (max_oy < 0.0f) max_oy = 0.0f;
        float px = dir_x > 0 ? e : (dir_x < 0 ? (1.0f - e) : 0.5f);
        float py = dir_y > 0 ? e : (dir_y < 0 ? (1.0f - e) : 0.5f);
        u0 = px * max_ox;
        v0 = py * max_oy;
        u1 = u0 + cw;
        v1 = v0 + ch;
    }

    sceGuEnable(GU_TEXTURE_2D);
    sceGuTexMode(GU_PSM_8888, 0, 0, 0);
    sceGuTexImage(0, BUF_W, TEX_H, BUF_W, s->pixels);
    sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGBA);
    sceGuTexFilter(GU_LINEAR, GU_LINEAR);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    sceGuTexScale(1.0f, 1.0f);
    sceGuTexOffset(0.0f, 0.0f);
    sceGuTexFlush();

    const int STRIP = 32;
    int nstrips = (dst_w + STRIP - 1) / STRIP;
    SlotVertex *v = sceGuGetMemory(nstrips * 2 * sizeof(SlotVertex));
    float du = (u1 - u0) / (float)dst_w;
    int i = 0;
    for (int sx = 0; sx < dst_w; sx += STRIP) {
        int sw = dst_w - sx < STRIP ? dst_w - sx : STRIP;
        v[i].u = u0 + (float)sx * du;        v[i].v = v0;
        v[i].color = color;
        v[i].x = dst_x0 + sx;                v[i].y = dst_y0;         v[i].z = 0; v[i].pad = 0;
        i++;
        v[i].u = u0 + (float)(sx + sw) * du; v[i].v = v1;
        v[i].color = color;
        v[i].x = dst_x0 + sx + sw;           v[i].y = dst_y0 + dst_h; v[i].z = 0; v[i].pad = 0;
        i++;
    }
    sceKernelDcacheWritebackRange(v, i * sizeof(SlotVertex));
    sceGuDrawArray(GU_SPRITES, SLOT_VFMT, i, 0, v);
}

/* ------------------------------------------------------------------- main */

int main(void) {
    setupCallbacks();
    configLoad();
    pspCryptoInit();
    alarmLoad();
    netdbgInit(cfg.debug_port, cfg.netdbg_key, cfg.netdbg_insecure, handleDebugCmd);
    netdbgLog("RoboFramePSP v2.0 starting (device=%s debug=%d sec=%s tls=%d cam=%d)",
              cfg.device_id, cfg.debug_port,
              netdbgIsEncrypted() ? "rfs1" : (cfg.netdbg_insecure ? "insecure" : "off"),
              cfg.tls, cfg.cam_enabled);
    scePowerSetClockFrequency(222, 222, 111);

    for (int i = 0; i < 2; i++) {
        g_slot[i].pixels = memalign(16, BUF_W * TEX_H * 4);
        if (!g_slot[i].pixels) sceKernelExitGame();
        memset(g_slot[i].pixels, 0, BUF_W * TEX_H * 4);
        g_slot[i].w = g_slot[i].h = 0;
    }

    guInit();
    intraFontInit();
    intraFont *font = intraFontLoad("flash0:/font/ltn0.pgf", 0);
    if (!font) font = intraFontLoad("ltn0.pgf", 0);

    sceCtrlSetSamplingCycle(0);
    sceCtrlSetSamplingMode(PSP_CTRL_MODE_ANALOG);

    wifiSelInit(&g_wifi, cfg.wifi_profile);
    setStatus("loading net modules", 0);
    const char *step = "?";
    int net_ok = 0;
    int rc = netInitOnce(&step);
    if (rc < 0) {
        char err[96];
        snprintf(err, sizeof(err), "net init failed: %s 0x%08X (free %dK max %dK)",
                 step, rc, sceKernelTotalFreeMemSize() / 1024,
                 sceKernelMaxFreeMemSize() / 1024);
        setStatus(err, 1);
    } else {
        net_ok = 1;
    }

    SceUID kmod = sceKernelLoadModule("kdisp.prx", 0, NULL);
    if (kmod >= 0) {
        int st;
        if (sceKernelStartModule(kmod, 0, NULL, &st, NULL) >= 0) {
            g_hw_display = 1;
            int hwb = kdispGetBrightness();
            if (hwb >= 0 && hwb <= 100)
                g_brightness = (hwb * 255 + 50) / 100;
        }
    }
    setToast(!g_hw_display          ? "display: soft blank (no kdisp)"
             : kdispHasLcdPower()   ? "display: backlight control"
                                    : "display: engine only", 0, 4000);

    /* Always start audio (offline alarms work even without WiFi). */
    audioStart(&g_running);

    if (!cfg.host[0]) {
        setStatus("config.txt missing host= — see README", 1);
    } else if (net_ok) {
        SceUID thid = sceKernelCreateThread("fetch", fetchThread, 0x25,
                                            0x20000, PSP_THREAD_ATTR_USER, 0);
        if (thid >= 0) sceKernelStartThread(thid, 0, 0);
        SceUID wsid = sceKernelCreateThread("ws", wsThread, 0x26,
                                            0x10000, PSP_THREAD_ATTR_USER, 0);
        if (wsid >= 0) sceKernelStartThread(wsid, 0, 0);
        netdbgStart(&g_running, &g_net_ready);
    }

    /* Start Go!Cam motion detection thread (gracefully no-ops if absent). */
    cameraStart(&g_running);

    u64 dwell_start = 0, tick_freq = sceRtcGetTickResolution();
    sceRtcGetCurrentTick(&dwell_start);
    int fade_frames = cfg.fade_ms / 17;
    if (fade_frames < 1) fade_frames = 1;
    int fade_step = -1;
    int paused = 0;
    unsigned int prev_buttons = 0;
    int power_tick = 0;
    int frame_count = 0;
    int list_sel = -1;
    long block_arm_id = 0;
    int last_alarm_sec = -1;

    while (g_running && !netdbgShouldRelaunch()) {
        frame_count++;
        ScePspDateTime rtc_now;
        timeSyncGetLocal(&rtc_now);

        /* --- alarm check (once per second) --- */
        if (rtc_now.second != last_alarm_sec) {
            last_alarm_sec = rtc_now.second;
            if (alarmTick(&rtc_now)) {
                audioSetAlarmRinging(1);
                applyDisplayPower(1, 1); /* bypass suppress & motion sleep */
            }
        }

        /* --- camera motion gating (edge-triggered so manual off sticks) --- */
        int cam_want = cameraWantDisplayOn();
        if (cam_want >= 0 && cam_want != g_last_cam_vis) {
            g_last_cam_vis = cam_want;
            if (g_ws_up) reportVisibility(cam_want);
            if (!g_alarms.ringing && !g_alert_active) {
                if (cam_want == 1 && !g_display_on && !g_suppressed) {
                    applyDisplayPower(1, 1);
                } else if (cam_want == 0 && g_display_on) {
                    applyDisplayPower(0, 1);
                }
            }
        }

        /* --- input --- */
        SceCtrlData pad;
        sceCtrlPeekBufferPositive(&pad, 1);
        unsigned int pressed = pad.Buttons & ~prev_buttons;
        prev_buttons = pad.Buttons;
        int idle = fade_step < 0 && !g_want_next && !g_incoming;

        if (g_alarms.ringing) {
            if (pressed & PSP_CTRL_CROSS) {
                alarmSnooze(cfg.alarm_snooze_min, &rtc_now);
                audioSetAlarmRinging(0);
                setToast("alarm snoozed", 0, 2500);
            } else if (pressed & (PSP_CTRL_CIRCLE | PSP_CTRL_START)) {
                alarmDismiss();
                audioSetAlarmRinging(0);
                setToast("alarm dismissed", 0, 2000);
            }
        } else if (g_alert_active) {
            if (pressed & (PSP_CTRL_CROSS | PSP_CTRL_CIRCLE)) {
                g_alert_active = 0;
            }
        } else if (pressed && !g_display_on) {
            /* Any button wakes the screen when off. */
            cameraSimulateMotion();
            applyDisplayPower(1, 1);
        } else if (g_ui_mode == UI_TAGLISTS) {
            int n = g_lists_count;
            if (n > 0 && (pressed & PSP_CTRL_UP))
                list_sel = list_sel >= n - 1 ? -1 : list_sel + 1;
            if (n > 0 && (pressed & PSP_CTRL_DOWN))
                list_sel = list_sel <= -1 ? n - 1 : list_sel - 1;
            if (pressed & PSP_CTRL_CROSS) {
                g_active_list = list_sel;
                g_ui_mode = UI_SLIDESHOW;
                char msg[96];
                if (g_ws_up && list_sel >= 0) {
                    snprintf(msg, sizeof(msg),
                             "{\"sessionId\":\"" SESSION_ID "\","
                             "\"action\":\"setTagList\","
                             "\"payload\":{\"listNumber\":%d}}", list_sel);
                    wsEnqueue(msg);
                    setToast("list sent to server", 0, 2000);
                } else {
                    snprintf(msg, sizeof(msg), list_sel < 0 ? "list: auto" : "list %d selected", list_sel);
                    setToast(msg, 0, 2000);
                    if (idle) { g_req_id = -1; g_req_replay = 0; g_want_next = 1; }
                }
            }
            if (pressed & (PSP_CTRL_CIRCLE | PSP_CTRL_TRIANGLE)) g_ui_mode = UI_SLIDESHOW;
        } else if (g_ui_mode == UI_WEATHER) {
            if (pressed & (PSP_CTRL_LEFT | PSP_CTRL_RIGHT)) g_weather_tab ^= 1;
            if (pressed & PSP_CTRL_LTRIGGER) g_ui_mode = UI_ALARMS;
            if (pressed & (PSP_CTRL_RTRIGGER | PSP_CTRL_CIRCLE)) g_ui_mode = UI_SLIDESHOW;
        } else if (g_ui_mode == UI_ALARMS) {
            if (g_alarm_edit == 0) {
                if (g_alarms.count > 0) {
                    if (pressed & PSP_CTRL_UP) g_alarm_sel = (g_alarm_sel + g_alarms.count - 1) % g_alarms.count;
                    if (pressed & PSP_CTRL_DOWN) g_alarm_sel = (g_alarm_sel + 1) % g_alarms.count;
                    if (pressed & PSP_CTRL_START) {
                        g_alarms.items[g_alarm_sel].enabled ^= 1;
                        alarmSave();
                    }
                    if (pressed & PSP_CTRL_CROSS) g_alarm_edit = 1;
                    if (pressed & PSP_CTRL_SQUARE) {
                        alarmDelete(g_alarm_sel);
                        if (g_alarm_sel >= g_alarms.count && g_alarms.count > 0)
                            g_alarm_sel = g_alarms.count - 1;
                    }
                }
                if (pressed & PSP_CTRL_TRIANGLE) {
                    int ni = alarmAddDefault();
                    if (ni >= 0) { g_alarm_sel = ni; g_alarm_edit = 1; }
                }
                if (pressed & PSP_CTRL_RTRIGGER) g_ui_mode = UI_WEATHER;
                if (pressed & (PSP_CTRL_LTRIGGER | PSP_CTRL_CIRCLE)) g_ui_mode = UI_SLIDESHOW;
            } else {
                AlarmEntry *a = &g_alarms.items[g_alarm_sel];
                static unsigned int rep_btn = 0;
                static u64 rep_next = 0;
                static int rep_count = 0;
                u64 rnow = 0;
                sceRtcGetCurrentTick(&rnow);
                u64 rfreq = sceRtcGetTickResolution();

                if (pressed & PSP_CTRL_LEFT) g_alarm_edit = g_alarm_edit <= 1 ? 3 : g_alarm_edit - 1;
                if (pressed & PSP_CTRL_RIGHT) g_alarm_edit = g_alarm_edit >= 3 ? 1 : g_alarm_edit + 1;

                unsigned int step_dir = 0;
                if (pressed & (PSP_CTRL_UP | PSP_CTRL_DOWN)) {
                    step_dir = (pressed & PSP_CTRL_UP) ? PSP_CTRL_UP : PSP_CTRL_DOWN;
                    rep_btn = step_dir;
                    rep_count = 0;
                    rep_next = rnow + (rfreq * 380) / 1000;
                } else if (rep_btn && (pad.Buttons & rep_btn) && (g_alarm_edit == 1 || g_alarm_edit == 2)) {
                    if (rnow >= rep_next) {
                        step_dir = rep_btn;
                        rep_count++;
                        unsigned int delay_ms = rep_count >= 8 ? 55 : 110;
                        rep_next = rnow + (rfreq * delay_ms) / 1000;
                    }
                } else {
                    rep_btn = 0;
                }

                if (step_dir == PSP_CTRL_UP) {
                    if (g_alarm_edit == 1) a->hour = (a->hour + 1) % 24;
                    else if (g_alarm_edit == 2) a->minute = (a->minute + 1) % 60;
                    else a->days_mask = alarmNextDaysPreset(a->days_mask);
                } else if (step_dir == PSP_CTRL_DOWN) {
                    if (g_alarm_edit == 1) a->hour = (a->hour + 23) % 24;
                    else if (g_alarm_edit == 2) a->minute = (a->minute + 59) % 60;
                    else a->days_mask = alarmNextDaysPreset(a->days_mask);
                }
                if (pressed & PSP_CTRL_CROSS) {
                    alarmSave();
                    rep_btn = 0;
                    g_alarm_edit = g_alarm_edit >= 3 ? 0 : g_alarm_edit + 1;
                }
                if (pressed & PSP_CTRL_CIRCLE) {
                    alarmSave();
                    rep_btn = 0;
                    g_alarm_edit = 0;
                }
            }
        } else if (g_ui_mode == UI_HELP) {
            if (pressed & PSP_CTRL_SQUARE) g_ui_mode = UI_SETTINGS;
            if (pressed & PSP_CTRL_CROSS) {
                cfg.clock_on = !cfg.clock_on;
                cfg.weather_on = cfg.clock_on;
                configSave();
            }
            if (pressed & PSP_CTRL_LTRIGGER) {
                g_ui_mode = UI_ALARMS;
                g_alarm_edit = 0;
                if (g_alarm_sel >= g_alarms.count) g_alarm_sel = 0;
            }
            if (pressed & PSP_CTRL_RTRIGGER) g_ui_mode = UI_WEATHER;
            if (pressed & (PSP_CTRL_SELECT | PSP_CTRL_CIRCLE)) g_ui_mode = UI_SLIDESHOW;
        } else if (g_ui_mode == UI_SETTINGS) {
            static unsigned int srep_btn = 0;
            static u64 srep_next = 0;
            static int srep_count = 0;
            u64 snow = 0;
            sceRtcGetCurrentTick(&snow);
            u64 sfreq = sceRtcGetTickResolution();
            unsigned int sdir = 0;
            const unsigned int SMASK = PSP_CTRL_UP | PSP_CTRL_DOWN | PSP_CTRL_LEFT | PSP_CTRL_RIGHT;

            if (pressed & SMASK) {
                if (pressed & PSP_CTRL_UP) sdir = PSP_CTRL_UP;
                else if (pressed & PSP_CTRL_DOWN) sdir = PSP_CTRL_DOWN;
                else if (pressed & PSP_CTRL_LEFT) sdir = PSP_CTRL_LEFT;
                else sdir = PSP_CTRL_RIGHT;
                srep_btn = sdir;
                srep_count = 0;
                srep_next = snow + (sfreq * 360) / 1000;
            } else if (srep_btn && (pad.Buttons & srep_btn)) {
                if (snow >= srep_next) {
                    sdir = srep_btn;
                    srep_count++;
                    unsigned int dms = srep_count >= 6 ? 60 : 120;
                    srep_next = snow + (sfreq * dms) / 1000;
                }
            } else {
                srep_btn = 0;
            }

            if (sdir == PSP_CTRL_UP)
                g_settings_sel = (g_settings_sel + SETTINGS_COUNT - 1) % SETTINGS_COUNT;
            else if (sdir == PSP_CTRL_DOWN)
                g_settings_sel = (g_settings_sel + 1) % SETTINGS_COUNT;
            else if (sdir == PSP_CTRL_LEFT)
                applySettingDelta(g_settings_sel, -1);
            else if (sdir == PSP_CTRL_RIGHT)
                applySettingDelta(g_settings_sel, 1);

            if (pressed & PSP_CTRL_CROSS) {
                applySettingDelta(g_settings_sel, 1);
                configSave();
            }
            if (pressed & (PSP_CTRL_CIRCLE | PSP_CTRL_SELECT)) {
                srep_btn = 0;
                int ok = configSave() == 0;
                setToast(ok ? "settings saved" : "settings save failed", !ok, 2000);
                g_ui_mode = UI_SLIDESHOW;
            }
        } else {
            /* Slideshow mode controls. */
            if (pressed & PSP_CTRL_RTRIGGER) g_ui_mode = UI_WEATHER;
            if (pressed & PSP_CTRL_LTRIGGER) {
                g_ui_mode = UI_ALARMS;
                g_alarm_edit = 0;
                if (g_alarm_sel >= g_alarms.count) g_alarm_sel = 0;
            }
            if ((pressed & PSP_CTRL_RIGHT) && idle) {
                if (g_hist_pos < g_hist_len - 1) {
                    g_hist_pos++;
                    g_req_id = g_hist[g_hist_pos];
                    g_req_replay = 1;
                    g_want_next = 1;
                } else if (g_ws_up) {
                    wsEnqueue("{\"sessionId\":\"" SESSION_ID "\","
                              "\"action\":\"requestNext\",\"payload\":{}}");
                } else {
                    g_req_id = -1; g_req_replay = 0; g_want_next = 1;
                }
            }
            if ((pressed & PSP_CTRL_LEFT) && idle) {
                if (g_hist_pos > 0) {
                    g_hist_pos--;
                    g_req_id = g_hist[g_hist_pos];
                    g_req_replay = 1;
                    g_want_next = 1;
                } else {
                    setToast("start of history", 0, 1500);
                }
            }
            if ((pressed & PSP_CTRL_CROSS) && g_have_image && g_action == ACT_NONE) {
                g_action_id = g_slot[g_front].id;
                g_action = ACT_SAVE;
            }
            if ((pressed & PSP_CTRL_CIRCLE) && g_have_image && g_action == ACT_NONE) {
                if (block_arm_id == g_slot[g_front].id) {
                    g_action_id = g_slot[g_front].id;
                    g_action = ACT_BLOCK;
                    block_arm_id = 0;
                } else {
                    block_arm_id = g_slot[g_front].id;
                    setToast("press O again to block", 0, 3000);
                }
            }
            if (pressed & PSP_CTRL_TRIANGLE) {
                g_ui_mode = UI_TAGLISTS;
                list_sel = g_active_list;
                if (g_lists_count < 0 && g_action == ACT_NONE) g_action = ACT_LISTS;
            }
            if (pressed & PSP_CTRL_SQUARE) {
                if (g_ws_up) {
                    char msg[128];
                    snprintf(msg, sizeof(msg),
                             "{\"sessionId\":\"" SESSION_ID "\","
                             "\"action\":\"displaySync\","
                             "\"payload\":{\"enabled\":%s}}",
                             g_we_are_driver ? "false" : "true");
                    wsEnqueue(msg);
                    setToast(g_we_are_driver ? "releasing display sync"
                                             : "claiming display sync", 0, 2500);
                } else {
                    setToast("display sync needs the ws session", 1, 2500);
                }
            }
            if (pressed & PSP_CTRL_START) paused = !paused;
            if (pressed & PSP_CTRL_SELECT) g_ui_mode = UI_HELP;
        }

        /* --- dwell timer (standalone mode) --- */
        u64 now;
        sceRtcGetCurrentTick(&now);
        if (!g_ws_up && g_display_on && !paused && g_have_image &&
            !g_want_next && !g_incoming && fade_step < 0 &&
            (now - dwell_start) / tick_freq >= (u64)cfg.dwell_sec)
            g_want_next = 1;

        if (g_incoming && fade_step < 0)
            fade_step = g_have_image ? 0 : fade_frames;

        /* --- advance GIF/MJPEG animation --- */
        Slot *front = &g_slot[g_front];
        if (g_display_on && (front->anim || front->mjpeg) &&
            front->nframes > 1 && fade_step < 0) {
            unsigned int cur_ms = front->delays_ms
                ? front->delays_ms[front->frame] : (unsigned int)front->frame_ms;
            if (front->next_frame_tick == 0)
                front->next_frame_tick = now + (u64)cur_ms * (tick_freq / 1000);
            if (now >= front->next_frame_tick) {
                int nf = (front->frame + 1) % front->nframes;
                if (front->anim) slotShowFrame(front, nf);
                else mjpegShowFrame(front, nf);
                unsigned int nxt_ms = front->delays_ms
                    ? front->delays_ms[nf] : (unsigned int)front->frame_ms;
                front->next_frame_tick = now + (u64)nxt_ms * (tick_freq / 1000);
            }
        }

        {
            static int fast_clock = 0;
            int want_fast = front->mjpeg != NULL;
            if (want_fast != fast_clock) {
                fast_clock = want_fast;
                if (want_fast) scePowerSetClockFrequency(333, 333, 166);
                else scePowerSetClockFrequency(222, 222, 111);
            }
        }

        if (g_display_on && !(power_tick++ % 300)) scePowerTick(PSP_POWER_TICK_DISPLAY);

        /* --- draw --- */
        sceGuStart(GU_DIRECT, g_list);
        sceGuDisable(GU_DEPTH_TEST);
        sceGuClearColor(0xFF000000);
        sceGuClear(GU_COLOR_BUFFER_BIT);

        if (!g_display_on) {
            /* panel off */
        } else if (g_alarms.ringing) {
            uiDrawAlarmRinging(font, frame_count, cfg.alarm_snooze_min);
        } else if (g_alert_active) {
            uiDrawAlertOverlay(font, g_alert_text, g_alert_bg,
                               g_alert_img_pixels, g_alert_img_w, g_alert_img_h);
        } else {
            float kb_p = 0.0f;
            if (cfg.dwell_sec > 0 && now >= dwell_start) {
                kb_p = (float)(now - dwell_start) / (float)(tick_freq * (u64)cfg.dwell_sec);
                if (kb_p > 1.0f) kb_p = 1.0f;
            }
            static float fade_kb_p = 0.0f;
            if (fade_step == 0) fade_kb_p = kb_p;

            if (fade_step >= 0) {
                int a = fade_step * 255 / fade_frames;
                drawSlot(&g_slot[g_front], 255 - a, fade_kb_p);
                drawSlot(&g_slot[g_front ^ 1], a, 0.0f);
                if (fade_step++ >= fade_frames) {
                    g_front ^= 1;
                    g_incoming = 0;
                    g_want_next = 0;
                    g_have_image = 1;
                    fade_step = -1;
                    g_slot[g_front].next_frame_tick = 0;
                    if (!g_incoming_replay) {
                        histAppend(g_slot[g_front].id);
                        if (g_ws_up && g_last_ready_id != g_slot[g_front].id) {
                            g_last_ready_id = g_slot[g_front].id;
                            char msg[160];
                            snprintf(msg, sizeof(msg),
                                     "{\"sessionId\":\"" SESSION_ID "\","
                                     "\"action\":\"imageReady\","
                                     "\"payload\":{\"id\":%ld}}",
                                     g_slot[g_front].id);
                            wsEnqueue(msg);
                        }
                    }
                    g_incoming_replay = 0;
                    block_arm_id = 0;
                    sceRtcGetCurrentTick(&dwell_start);
                }
            } else {
                drawSlot(&g_slot[g_front], 255, kb_p);
            }

            if (g_status[0] && g_status_until && now >= g_status_until) {
                g_status[0] = 0;
                g_status_until = 0;
            }

            if (g_ui_mode == UI_WEATHER) {
                uiDrawWeatherOverlay(font, g_weather_tab);
            } else if (g_ui_mode == UI_ALARMS) {
                uiDrawAlarmOverlay(font, g_alarm_sel, g_alarm_edit);
            } else if (g_ui_mode == UI_TAGLISTS) {
                uiDrawTagListOverlay(font, g_lists_count, list_sel,
                                     (list_sel >= 0 && list_sel < LISTS_MAX)
                                         ? g_list_preview[list_sel] : NULL);
            } else if (g_ui_mode == UI_HELP) {
                unsigned long wup = (g_net_ready && g_wifi_up_tick && now >= g_wifi_up_tick)
                    ? (unsigned long)((now - g_wifi_up_tick) / tick_freq) : 0;
                uiDrawHelpOverlay(font, cfg.clock_on, cfg.weather_on,
                                  g_net_ready, g_wifi_strength, g_wifi_channel, wup);
            } else if (g_ui_mode == UI_SETTINGS) {
                int bpct = (g_brightness * 100 + 127) / 255;
                uiDrawSettingsOverlay(font, g_settings_sel, bpct, g_we_are_driver);
            } else {
                uiDrawHud(font, cfg.clock_on, cfg.clock_size, cfg.weather_on);
                if (font && (g_status[0] || paused)) {
                    intraFontActivate(font);
                    intraFontSetStyle(font, 0.78f,
                                      g_status_is_error ? 0xFF5555FF : 0xFFFFFFFF,
                                      0xFF000000, 0.0f, INTRAFONT_ALIGN_LEFT);
                    if (g_status[0]) {
                        intraFontPrint(font, 8, cfg.weather_on && g_weather.valid ? 50 : 18, g_status);
                        if (paused) intraFontPrint(font, 8, cfg.weather_on && g_weather.valid ? 66 : 34, "paused");
                    } else if (paused) {
                        intraFontPrint(font, 8, cfg.weather_on && g_weather.valid ? 50 : 18, "paused");
                    }
                }
            }
        }

        /* Software brightness dimming overlay (only needed without kdisp). */
        if (g_display_on && !g_hw_display && g_brightness < 255) {
            unsigned int dim_a = (unsigned int)(255 - g_brightness);
            uiDrawRect(0, 0, SCR_W, SCR_H, dim_a << 24);
        }

        sceGuFinish();
        sceGuSync(0, 0);
        sceDisplayWaitVblankStart();
        sceGuSwapBuffers();
    }

    int relaunch = netdbgShouldRelaunch();
    g_running = 0;
    audioSetAlarmRinging(0);
    audioStopUrl();
    sceKernelDelayThread(400 * 1000);
    if (font) intraFontUnload(font);
    intraFontShutdown();
    if (g_hw_display && !g_display_on) kdispSetDisplay(1);
    sceGuTerm();
    if (relaunch) {
        netDown();
        static char exec_path[] = "ms0:/PSP/GAME/pspkiosk/EBOOT.PBP";
        if (g_hw_display) kdispRelaunch(exec_path);
        struct SceKernelLoadExecParam param;
        memset(&param, 0, sizeof(param));
        param.size = sizeof(param);
        param.args = (SceSize)(strlen(exec_path) + 1);
        param.argp = exec_path;
        param.key = "game";
        sceKernelLoadExec(exec_path, &param);
    }
    sceKernelExitGame();
    return 0;
}
