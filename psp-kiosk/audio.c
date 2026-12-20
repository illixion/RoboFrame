#include "audio.h"
#include "config.h"
#include "netdbg.h"

#include <pspkernel.h>
#include <pspaudio.h>
#include <pspnet_resolver.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <unistd.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <mpg123.h>

#define AUDIO_SAMPLE_RATE 44100
#define AUDIO_SAMPLES_PER_BUF 2048
#define MAX_AUDIO_BYTES (2 * 1024 * 1024)
#define MAX_PLAY_SECONDS 30

static const volatile int *g_running = NULL;
static volatile int g_alarm_on = 0;
static volatile int g_stop_url = 0;
static volatile int g_playing_url = 0;
static volatile int g_url_pending = 0;
static char g_url_buf[512];

void audioSetAlarmRinging(int on) {
    g_alarm_on = on ? 1 : 0;
}

void audioPlayUrl(const char *url) {
    if (!url || !url[0]) return;
    snprintf(g_url_buf, sizeof(g_url_buf), "%s", url);
    g_stop_url = 1;
    g_url_pending = 1;
    netdbgLog("audio: queued %s", g_url_buf);
}

void audioStopUrl(void) {
    g_stop_url = 1;
    g_url_pending = 0;
}

int audioIsPlayingUrl(void) {
    return g_playing_url;
}

static int parseUrl(const char *url, char *host, int hostlen, int *port,
                    char *path, int pathlen) {
    if (url[0] == '/') {
        snprintf(host, hostlen, "%s", cfg.host);
        *port = cfg.port;
        snprintf(path, pathlen, "%s", url);
        return 0;
    }
    const char *p = NULL;
    if (!strncmp(url, "http://", 7)) p = url + 7;
    else return -1; /* PSP has no TLS stack here for arbitrary HTTPS audio */

    const char *slash = strchr(p, '/');
    const char *host_end = slash ? slash : p + strlen(p);
    const char *colon = memchr(p, ':', (size_t)(host_end - p));
    if (colon) {
        int hlen = (int)(colon - p);
        if (hlen >= hostlen) hlen = hostlen - 1;
        memcpy(host, p, hlen);
        host[hlen] = 0;
        *port = atoi(colon + 1);
        if (*port <= 0) *port = 80;
    } else {
        int hlen = (int)(host_end - p);
        if (hlen >= hostlen) hlen = hostlen - 1;
        memcpy(host, p, hlen);
        host[hlen] = 0;
        *port = 80;
    }
    snprintf(path, pathlen, "%s", slash ? slash : "/");
    return 0;
}

static int audioResolve(const char *host, struct in_addr *out) {
    if (inet_aton(host, out)) return 0;
    int rid = -1;
    char rbuf[1024];
    if (sceNetResolverCreate(&rid, rbuf, sizeof(rbuf)) < 0) return -1;
    int rc = sceNetResolverStartNtoA(rid, host, out, 5 * 1000 * 1000, 3);
    sceNetResolverDelete(rid);
    return rc;
}

static int recvWait(int s, void *buf, int len) {
    for (;;) {
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(s, &rf);
        struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
        int r = select(s + 1, &rf, NULL, NULL, &tv);
        if (r <= 0) return -1;
        int n = recv(s, buf, len, 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        return n;
    }
}

static char *findHeaderCI(char *h, const char *needle) {
    size_t nl = strlen(needle);
    for (char *p = h; *p; p++)
        if (!strncasecmp(p, needle, nl)) return p;
    return NULL;
}

static int httpFetchAudio(const char *url, unsigned char **out_buf, int *out_len,
                          char *ctype, int ctype_len) {
    *out_buf = NULL; *out_len = 0;
    if (ctype_len > 0) ctype[0] = 0;

    char host[128], path[512];
    int port = 80;
    if (parseUrl(url, host, sizeof(host), &port, path, sizeof(path)) < 0) {
        netdbgLog("audio: unsupported URL scheme: %s", url);
        return -1;
    }

    struct in_addr addr;
    if (audioResolve(host, &addr) < 0) {
        netdbgLog("audio: DNS failed for %s", host);
        return -1;
    }

    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(port);
    sin.sin_addr = addr;
    if (connect(s, (struct sockaddr *)&sin, sizeof(sin)) < 0) {
        if (errno == EINPROGRESS || errno == EAGAIN || errno == EWOULDBLOCK) {
            fd_set wf;
            FD_ZERO(&wf);
            FD_SET(s, &wf);
            struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
            if (select(s + 1, NULL, &wf, NULL, &tv) <= 0) { close(s); return -1; }
        } else {
            close(s);
            return -1;
        }
    }

    char req[768];
    int rl = snprintf(req, sizeof(req),
                      "GET %s HTTP/1.1\r\nHost: %s:%d\r\n"
                      "User-Agent: RoboFramePSP/1.0\r\nConnection: close\r\n\r\n",
                      path, host, port);
    send(s, req, rl, 0);

    char hdr[4096];
    int hlen = 0, body_start = -1;
    while (hlen < (int)sizeof(hdr) - 1) {
        int n = recvWait(s, hdr + hlen, sizeof(hdr) - 1 - hlen);
        if (n <= 0) break;
        hlen += n;
        hdr[hlen] = 0;
        char *sep = strstr(hdr, "\r\n\r\n");
        if (sep) { body_start = (int)(sep - hdr) + 4; break; }
    }
    if (body_start < 0) { close(s); return -1; }

    int status = atoi(hdr + 9);
    if (status != 200) {
        netdbgLog("audio: HTTP %d fetching %s", status, path);
        close(s);
        return -1;
    }

    int clen = -1;
    char *p;
    if ((p = findHeaderCI(hdr, "\r\ncontent-length:"))) clen = atoi(p + 17);
    if ((p = findHeaderCI(hdr, "\r\ncontent-type:")) && ctype_len > 0) {
        p += 15;
        while (*p == ' ') p++;
        int i = 0;
        while (p[i] && p[i] != '\r' && i < ctype_len - 1) { ctype[i] = p[i]; i++; }
        ctype[i] = 0;
    }

    int cap = clen > 0 ? clen : 128 * 1024;
    if (cap > MAX_AUDIO_BYTES) {
        netdbgLog("audio: file too large (%d bytes)", cap);
        close(s);
        return -1;
    }
    unsigned char *body = malloc(cap);
    if (!body) { close(s); return -1; }

    int blen = hlen - body_start;
    if (blen > cap) blen = cap;
    memcpy(body, hdr + body_start, blen);

    while (clen < 0 || blen < clen) {
        if (g_stop_url && !g_url_pending) { free(body); close(s); return -1; }
        if (blen == cap) {
            if (cap >= MAX_AUDIO_BYTES) break;
            cap *= 2;
            if (cap > MAX_AUDIO_BYTES) cap = MAX_AUDIO_BYTES;
            unsigned char *nb = realloc(body, cap);
            if (!nb) { free(body); close(s); return -1; }
            body = nb;
        }
        int n = recvWait(s, body + blen, cap - blen);
        if (n <= 0) break;
        blen += n;
    }
    close(s);

    *out_buf = body;
    *out_len = blen;
    return 0;
}

static void playWavBuffer(int ch, const unsigned char *buf, int len, int vol) {
    if (len < 44 || memcmp(buf, "RIFF", 4) || memcmp(buf + 8, "WAVE", 4)) return;
    int off = 12;
    int fmt_ch = 0, fmt_rate = 0, fmt_bits = 0;
    const unsigned char *pcm = NULL;
    int pcm_len = 0;

    while (off + 8 <= len) {
        const unsigned char *cid = buf + off;
        unsigned int csz = (unsigned int)buf[off + 4] |
                           ((unsigned int)buf[off + 5] << 8) |
                           ((unsigned int)buf[off + 6] << 16) |
                           ((unsigned int)buf[off + 7] << 24);
        off += 8;
        if (off + (int)csz > len) break;
        if (!memcmp(cid, "fmt ", 4) && csz >= 16) {
            fmt_ch = buf[off + 2] | (buf[off + 3] << 8);
            fmt_rate = buf[off + 4] | (buf[off + 5] << 8) |
                       (buf[off + 6] << 16) | (buf[off + 7] << 24);
            fmt_bits = buf[off + 14] | (buf[off + 15] << 8);
        } else if (!memcmp(cid, "data", 4)) {
            pcm = buf + off;
            pcm_len = (int)csz;
            break;
        }
        off += csz + (csz & 1);
    }

    if (!pcm || pcm_len <= 0 || fmt_rate <= 0 || (fmt_ch != 1 && fmt_ch != 2) ||
        (fmt_bits != 8 && fmt_bits != 16)) {
        netdbgLog("audio: unsupported WAV format (ch=%d rate=%d bits=%d)",
                  fmt_ch, fmt_rate, fmt_bits);
        return;
    }

    int bytes_per_sample = (fmt_bits / 8) * fmt_ch;
    int total_frames = pcm_len / bytes_per_sample;
    double step = (double)fmt_rate / (double)AUDIO_SAMPLE_RATE;
    double src_pos = 0.0;
    int max_out_frames = AUDIO_SAMPLE_RATE * MAX_PLAY_SECONDS;
    int out_frames = 0;

    static short __attribute__((aligned(64))) out[2][AUDIO_SAMPLES_PER_BUF * 2];
    int bi = 0;
    while ((int)src_pos < total_frames && out_frames < max_out_frames &&
           !g_stop_url && !g_alarm_on && (!g_running || *g_running)) {
        short *dst = out[bi];
        int i = 0;
        if (fmt_rate == AUDIO_SAMPLE_RATE && fmt_bits == 16 && fmt_ch == 2) {
            int rem = total_frames - (int)src_pos;
            int chunk = rem < AUDIO_SAMPLES_PER_BUF ? rem : AUDIO_SAMPLES_PER_BUF;
            memcpy(dst, pcm + (int)src_pos * 4, (size_t)chunk * 4);
            src_pos += chunk;
            i = chunk;
        } else {
            for (; i < AUDIO_SAMPLES_PER_BUF && (int)src_pos < total_frames; i++) {
                int si = (int)src_pos;
                const unsigned char *sp = pcm + si * bytes_per_sample;
                short l = 0, r = 0;
                if (fmt_bits == 16) {
                    l = (short)(sp[0] | (sp[1] << 8));
                    r = (fmt_ch == 2) ? (short)(sp[2] | (sp[3] << 8)) : l;
                } else {
                    l = (short)(((int)sp[0] - 128) << 8);
                    r = (fmt_ch == 2) ? (short)(((int)sp[1] - 128) << 8) : l;
                }
                dst[i * 2] = l;
                dst[i * 2 + 1] = r;
                src_pos += step;
            }
        }
        if (i < AUDIO_SAMPLES_PER_BUF)
            memset(dst + i * 2, 0, (size_t)(AUDIO_SAMPLES_PER_BUF - i) * 4);
        sceAudioOutputBlocking(ch, vol, dst);
        bi ^= 1;
        out_frames += AUDIO_SAMPLES_PER_BUF;
    }
}

static void playMp3Buffer(int ch, const unsigned char *buf, int len, int vol) {
    if (mpg123_init() != MPG123_OK) return;
    int err = 0;
    mpg123_handle *mh = mpg123_new(NULL, &err);
    if (!mh) { mpg123_exit(); return; }

    if (mpg123_open_feed(mh) != MPG123_OK ||
        mpg123_feed(mh, buf, (size_t)len) != MPG123_OK) {
        mpg123_delete(mh);
        mpg123_exit();
        return;
    }

    long rate = 0;
    int channels = 0, encoding = 0;
    static short __attribute__((aligned(64))) out[2][AUDIO_SAMPLES_PER_BUF * 2];
    int bi = 0;
    int max_out_frames = AUDIO_SAMPLE_RATE * MAX_PLAY_SECONDS;
    int out_frames = 0;

    while (!g_stop_url && !g_alarm_on && out_frames < max_out_frames &&
           (!g_running || *g_running)) {
        short *dst = out[bi];
        size_t done = 0;
        int rc = mpg123_read(mh, (unsigned char *)dst, sizeof(out[0]), &done);
        if (rc == MPG123_NEW_FORMAT) {
            mpg123_getformat(mh, &rate, &channels, &encoding);
            mpg123_format_none(mh);
            mpg123_format(mh, AUDIO_SAMPLE_RATE, MPG123_STEREO, MPG123_ENC_SIGNED_16);
            continue;
        }
        if (done > 0) {
            if (done < sizeof(out[0])) memset((unsigned char *)dst + done, 0, sizeof(out[0]) - done);
            sceAudioOutputBlocking(ch, vol, dst);
            bi ^= 1;
            out_frames += AUDIO_SAMPLES_PER_BUF;
        }
        if (rc == MPG123_DONE || rc == MPG123_NEED_MORE || rc < 0) break;
    }

    mpg123_close(mh);
    mpg123_delete(mh);
    mpg123_exit();
}

/* Synthesize one chunk of a pleasant pulsing alarm chime (C5-E5-G5 chord arpeggio). */
static void fillAlarmChunk(short *out, int samples, int *sample_cursor) {
    static const float FREQS[] = { 523.25f, 659.25f, 783.99f, 1046.50f };
    int pos = *sample_cursor;
    for (int i = 0; i < samples; i++) {
        int cycle = pos % (AUDIO_SAMPLE_RATE * 2); /* 2-second bar */
        float val = 0.0f;
        if (cycle < AUDIO_SAMPLE_RATE) {
            int note_idx = (cycle / (AUDIO_SAMPLE_RATE / 4)) & 3;
            int note_pos = cycle % (AUDIO_SAMPLE_RATE / 4);
            float t = (float)note_pos / (float)AUDIO_SAMPLE_RATE;
            float env = 1.0f - (float)note_pos / (float)(AUDIO_SAMPLE_RATE / 4);
            if (note_pos < 220) env *= (float)note_pos / 220.0f;
            float freq = FREQS[note_idx];
            val = (sinf(2.0f * 3.14159265f * freq * t) +
                   0.25f * sinf(4.0f * 3.14159265f * freq * t)) * env * 0.65f;
        }
        short s = (short)(val * 32000.0f);
        out[i * 2] = s;
        out[i * 2 + 1] = s;
        pos++;
    }
    *sample_cursor = pos;
}

static int audioThread(SceSize args, void *argp) {
    int ch = sceAudioChReserve(PSP_AUDIO_NEXT_CHANNEL,
                               AUDIO_SAMPLES_PER_BUF,
                               PSP_AUDIO_FORMAT_STEREO);
    if (ch < 0) {
        netdbgLog("audio: sceAudioChReserve failed 0x%08X", ch);
        return 0;
    }

    static short __attribute__((aligned(64))) chime_buf[2][AUDIO_SAMPLES_PER_BUF * 2];
    int chime_bi = 0;
    int alarm_cursor = 0;

    while (!g_running || *g_running) {
        if (g_alarm_on) {
            int vol = (cfg.alarm_volume * PSP_AUDIO_VOLUME_MAX) / 100;
            short *dst = chime_buf[chime_bi];
            fillAlarmChunk(dst, AUDIO_SAMPLES_PER_BUF, &alarm_cursor);
            sceAudioOutputBlocking(ch, vol, dst);
            chime_bi ^= 1;
            continue;
        }
        alarm_cursor = 0;

        if (g_url_pending) {
            char url[512];
            snprintf(url, sizeof(url), "%s", g_url_buf);
            g_url_pending = 0;
            g_stop_url = 0;
            g_playing_url = 1;

            unsigned char *data = NULL;
            int dlen = 0;
            char ctype[64];
            if (httpFetchAudio(url, &data, &dlen, ctype, sizeof(ctype)) == 0) {
                int vol = (cfg.audio_volume * PSP_AUDIO_VOLUME_MAX) / 100;
                netdbgLog("audio: playing %d bytes (%s)", dlen, ctype);
                if (dlen >= 12 && !memcmp(data, "RIFF", 4)) {
                    playWavBuffer(ch, data, dlen, vol);
                } else {
                    playMp3Buffer(ch, data, dlen, vol);
                }
                free(data);
            }
            g_playing_url = 0;
            continue;
        }

        sceKernelDelayThread(40 * 1000);
    }

    sceAudioChRelease(ch);
    return 0;
}

void audioStart(const volatile int *running_flag) {
    g_running = running_flag;
    SceUID th = sceKernelCreateThread("audio", audioThread, 0x12,
                                      0x10000, PSP_THREAD_ATTR_USER | PSP_THREAD_ATTR_VFPU, 0);
    if (th >= 0) sceKernelStartThread(th, 0, 0);
}
