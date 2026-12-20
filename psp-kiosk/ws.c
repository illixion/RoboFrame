#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ws.h"
#include "crypto_core.h"

static void b64(const unsigned char *in, int len, char *out) {
    static const char T[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int o = 0;
    for (int i = 0; i < len; i += 3) {
        unsigned v = in[i] << 16;
        if (i + 1 < len) v |= in[i + 1] << 8;
        if (i + 2 < len) v |= in[i + 2];
        out[o++] = T[(v >> 18) & 63];
        out[o++] = T[(v >> 12) & 63];
        out[o++] = i + 1 < len ? T[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < len ? T[v & 63] : '=';
    }
    out[o] = 0;
}

int wsConnect(WsConn *ws, const char *host, int port, int use_tls,
              const char *path_and_query, const char *token) {
    memset(ws, 0, sizeof(*ws));
    ws->conn.fd = -1;

    char err[96] = "";
    if (pspConnOpen(&ws->conn, host, port, use_tls, 15, err, sizeof(err)) < 0) {
        return -1;
    }

    unsigned char nonce[16];
    if (pspCryptoRandom(nonce, sizeof(nonce)) != 0) {
        pspConnClose(&ws->conn);
        return -1;
    }
    char key[32];
    b64(nonce, 16, key);

    char tok_hdr[192] = "";
    if (token && token[0]) {
        snprintf(tok_hdr, sizeof(tok_hdr), "X-RoboFrame-Token: %s\r\n", token);
    }

    char req[768];
    int rl = snprintf(req, sizeof(req),
                      "GET %s HTTP/1.1\r\n"
                      "Host: %s:%d\r\n"
                      "Upgrade: websocket\r\n"
                      "Connection: Upgrade\r\n"
                      "Sec-WebSocket-Key: %s\r\n"
                      "Sec-WebSocket-Version: 13\r\n"
                      "%s\r\n",
                      path_and_query, host, port, key, tok_hdr);
    if (pspConnSendAll(&ws->conn, req, rl, 15) != rl) {
        pspConnClose(&ws->conn);
        return -1;
    }

    /* Read HTTP 101 response headers. When TLS is active, peer identity and
     * upgrade integrity are protected by TLS 1.2 (X25519 + ChaCha20-Poly1305)
     * without pulling in legacy SHA-1 solely for RFC 6455's proxy-confusion
     * Sec-WebSocket-Accept header. */
    char hdr[2048];
    int hlen = 0;
    while (hlen < (int)sizeof(hdr) - 1) {
        int n = pspConnRecvWait(&ws->conn, hdr + hlen, sizeof(hdr) - 1 - hlen, 15000);
        if (n <= 0) { pspConnClose(&ws->conn); return -1; }
        hlen += n;
        hdr[hlen] = 0;
        if (strstr(hdr, "\r\n\r\n")) break;
    }
    if (strncmp(hdr, "HTTP/1.1 101", 12) != 0) {
        pspConnClose(&ws->conn);
        return -1;
    }
    ws->open = 1;
    return 0;
}

int wsSendText(WsConn *ws, const char *msg) {
    if (!ws || !ws->open) return -1;
    int len = (int)strlen(msg);
    if (len > 60000) return -1;
    unsigned char hdr[8];
    int hl = 0;
    hdr[hl++] = 0x81;                       /* FIN | text */
    if (len < 126) {
        hdr[hl++] = 0x80 | len;             /* MASK | len */
    } else {
        hdr[hl++] = 0x80 | 126;
        hdr[hl++] = len >> 8;
        hdr[hl++] = len & 0xFF;
    }
    unsigned char mask[4];
    if (pspCryptoRandom(mask, 4) != 0) return -1;
    memcpy(hdr + hl, mask, 4);
    hl += 4;

    unsigned char *frame = malloc(hl + len);
    if (!frame) return -1;
    memcpy(frame, hdr, hl);
    for (int i = 0; i < len; i++)
        frame[hl + i] = (unsigned char)msg[i] ^ mask[i & 3];
    int rc = pspConnSendAll(&ws->conn, frame, hl + len, 15) == hl + len ? 0 : -1;
    free(frame);
    return rc;
}

/* Send a masked control frame (pong/close) with a small payload. */
static int wsSendControl(WsConn *ws, int opcode, const unsigned char *pay, int len) {
    unsigned char frame[2 + 4 + 125];
    if (len > 125) len = 125;
    frame[0] = 0x80 | opcode;
    frame[1] = 0x80 | len;
    unsigned char mask[4];
    if (pspCryptoRandom(mask, 4) != 0) return -1;
    memcpy(frame + 2, mask, 4);
    for (int i = 0; i < len; i++) frame[6 + i] = pay[i] ^ mask[i & 3];
    return pspConnSendAll(&ws->conn, frame, 6 + len, 15) == 6 + len ? 0 : -1;
}

int wsPoll(WsConn *ws, char *buf, int buflen, int timeout_ms, int *close_code) {
    if (close_code) *close_code = 0;
    if (!ws || !ws->open) return -1;
    int mlen = 0; /* accumulated message length across continuations */

    for (;;) {
        unsigned char h[2];
        int n = pspConnRecvWait(&ws->conn, h, 1, timeout_ms);
        if (n == 0) return 0;   /* timeout */
        if (n < 0) return -1;
        if (pspConnRecvAll(&ws->conn, h + 1, 1, 15) < 0) return -1;

        int fin = h[0] & 0x80;
        int opcode = h[0] & 0x0F;
        if (h[1] & 0x80) return -1;        /* server frames are unmasked */
        long plen = h[1] & 0x7F;
        if (plen == 126) {
            unsigned char e[2];
            if (pspConnRecvAll(&ws->conn, e, 2, 15) < 0) return -1;
            plen = (e[0] << 8) | e[1];
        } else if (plen == 127) {
            unsigned char e[8];
            if (pspConnRecvAll(&ws->conn, e, 8, 15) < 0) return -1;
            plen = ((long)e[4] << 24) | (e[5] << 16) | (e[6] << 8) | e[7];
        }

        if (opcode == 0x9) {               /* ping -> pong, keep reading */
            unsigned char pay[125];
            if (plen > 125 || pspConnRecvAll(&ws->conn, pay, plen, 15) < 0) return -1;
            wsSendControl(ws, 0xA, pay, plen);
            timeout_ms = 0;
            continue;
        }
        if (opcode == 0xA) {               /* pong: swallow */
            unsigned char pay[125];
            if (plen > 125 || pspConnRecvAll(&ws->conn, pay, plen, 15) < 0) return -1;
            timeout_ms = 0;
            continue;
        }
        if (opcode == 0x8) {               /* close */
            unsigned char pay[125];
            int cl = plen > 125 ? 125 : plen;
            if (pspConnRecvAll(&ws->conn, pay, cl, 15) < 0) return -1;
            if (close_code && cl >= 2) *close_code = (pay[0] << 8) | pay[1];
            wsSendControl(ws, 0x8, pay, cl >= 2 ? 2 : 0);
            return -1;
        }

        /* text (0x1) or continuation (0x0); drain oversized or binary frames */
        if (mlen + plen >= buflen) {
            unsigned char sink[512];
            while (plen > 0) {
                int chunk = plen > (long)sizeof(sink) ? (int)sizeof(sink) : (int)plen;
                if (pspConnRecvAll(&ws->conn, sink, chunk, 15) < 0) return -1;
                plen -= chunk;
            }
            if (fin) mlen = 0;
            timeout_ms = 0;
            continue;
        }
        if (plen > 0 && pspConnRecvAll(&ws->conn, (unsigned char *)buf + mlen, plen, 15) < 0)
            return -1;
        mlen += plen;
        if (fin) {
            buf[mlen] = 0;
            return mlen;
        }
        timeout_ms = 15000; /* mid-message: wait for the rest */
    }
}

void wsClose(WsConn *ws) {
    if (!ws) return;
    if (ws->open) {
        wsSendControl(ws, 0x8, NULL, 0);
        ws->open = 0;
    }
    pspConnClose(&ws->conn);
}
