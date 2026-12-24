#define FD_SETSIZE 256  /* PSP firmware sceNetInetSelect writes 32 bytes; newlib default is 64 (8 bytes). */
#include "tls_client.h"
#include "crypto_core.h"
#include "config.h"
#include "netdbg.h"

#include <pspkernel.h>
#include <pspnet_inet.h>
#include <pspnet_resolver.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

_Static_assert(sizeof(fd_set) == 32, "sceNetInetSelect writes 32 bytes");

#include <mbedtls/ssl.h>
#include <mbedtls/ssl_ciphersuites.h>
#include <mbedtls/x509_crt.h>
#include <mbedtls/error.h>
#include <mbedtls/ecp.h>

/* Strictly modern AEAD + PFS cipher suites only, ordered for 32-bit MIPS
 * Allegrex performance (ChaCha20-Poly1305 first: constant-time ARX, no AES
 * hardware on PSP). Zero CBC, SHA-1, static RSA, RC4, or 3DES. */
static const int g_ciphersuites[] = {
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,
    MBEDTLS_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256,
    MBEDTLS_TLS_ECDHE_PSK_WITH_CHACHA20_POLY1305_SHA256,
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
    MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
    0
};

static const mbedtls_ecp_group_id g_curves[] = {
    MBEDTLS_ECP_DP_CURVE25519,
    MBEDTLS_ECP_DP_SECP256R1,
    MBEDTLS_ECP_DP_NONE
};

static mbedtls_ssl_config g_ssl_conf;
static mbedtls_x509_crt g_ca_chain;
static mbedtls_ssl_session g_cached_sess;
static int g_has_cached_sess = 0;
static char g_cached_host[128] = "";
static int g_cached_port = 0;
static unsigned char g_pin_bytes[32];
static int g_has_pin = 0;
static int g_has_ca = 0;
static int g_has_psk = 0;
static volatile int g_tls_inited = 0;
static SceUID g_tls_sema = -1;

static int waitFd(int fd, int want_write, uint32_t timeout_ms) {
    fd_set fds, efds;
    FD_ZERO(&fds);
    FD_ZERO(&efds);
    FD_SET(fd, &fds);
    FD_SET(fd, &efds);
    struct SceNetInetTimeval tv = {
        .tv_sec = (long)(timeout_ms / 1000),
        .tv_usec = (long)((timeout_ms % 1000) * 1000)
    };
    int r = want_write
        ? sceNetInetSelect(fd + 1, NULL, &fds, &efds, &tv)
        : sceNetInetSelect(fd + 1, &fds, NULL, &efds, &tv);
    if (r <= 0) return r;
    if (FD_ISSET(fd, &efds)) return -1;
    return FD_ISSET(fd, &fds) ? 1 : 0;
}

static int netWouldBlock(void) {
    int e = sceNetInetGetErrno();
    return e == EAGAIN || e == EWOULDBLOCK || e == EINTR;
}

/* Custom mbedTLS bio callbacks wired to PSP firmware sockets. */
static int pspBioSend(void *ctx, const unsigned char *buf, size_t len) {
    PspConn *c = (PspConn *)ctx;
    int fd = c->fd;
    if (waitFd(fd, 1, 10000) <= 0) return MBEDTLS_ERR_SSL_WANT_WRITE;
    int n = (int)sceNetInetSend(fd, buf, len, 0);
    if (n < 0) {
        if (netWouldBlock()) return MBEDTLS_ERR_SSL_WANT_WRITE;
        return -1;
    }
    return n;
}

static int pspBioRecvTimeout(void *ctx, unsigned char *buf, size_t len, uint32_t timeout_ms) {
    PspConn *c = (PspConn *)ctx;
    int fd = c->fd;
    if (c->read_timeout_ms > 0) timeout_ms = c->read_timeout_ms;
    int r = waitFd(fd, 0, timeout_ms);
    if (r == 0) return MBEDTLS_ERR_SSL_TIMEOUT;
    if (r < 0) return -1;
    int n = (int)sceNetInetRecv(fd, buf, len, 0);
    if (n < 0) {
        if (netWouldBlock()) return MBEDTLS_ERR_SSL_WANT_READ;
        return -1;
    }
    if (n == 0) return MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY;
    return n;
}

static int pspBioRecv(void *ctx, unsigned char *buf, size_t len) {
    return pspBioRecvTimeout(ctx, buf, len, 10000);
}

static int resolveHostTls(const char *host, struct in_addr *out) {
    if (inet_aton(host, out)) return 0;
    int rid = -1;
    char rbuf[1024];
    if (sceNetResolverCreate(&rid, rbuf, sizeof(rbuf)) < 0) return -1;
    int rc = sceNetResolverStartNtoA(rid, host, out, 5 * 1000 * 1000, 3);
    sceNetResolverDelete(rid);
    return rc;
}

/* Verify optional SHA-256 leaf certificate pin in constant time. */
static int verifyLeafPin(const mbedtls_x509_crt *peer) {
    if (!g_has_pin) return 0;
    if (!peer || !peer->raw.p || peer->raw.len == 0) return -1;
    unsigned char digest[32];
    if (pspSha256(peer->raw.p, peer->raw.len, digest) != 0) return -1;
    int ok = pspCryptoCtEqual(digest, g_pin_bytes, 32);
    pspCryptoZeroize(digest, sizeof(digest));
    return ok ? 0 : -1;
}

int pspTlsInit(void) {
    if (g_tls_inited) return 0;
    if (pspCryptoInit() != 0) return -1;

    if (g_tls_sema < 0) {
        g_tls_sema = sceKernelCreateSema("tls_lock", 0, 1, 1, NULL);
    }
    if (g_tls_sema >= 0) sceKernelWaitSema(g_tls_sema, 1, NULL);
    if (g_tls_inited) {
        if (g_tls_sema >= 0) sceKernelSignalSema(g_tls_sema, 1);
        return 0;
    }

    mbedtls_ssl_config_init(&g_ssl_conf);
    mbedtls_x509_crt_init(&g_ca_chain);
    mbedtls_ssl_session_init(&g_cached_sess);

    int rc = mbedtls_ssl_config_defaults(&g_ssl_conf,
                                         MBEDTLS_SSL_IS_CLIENT,
                                         MBEDTLS_SSL_TRANSPORT_STREAM,
                                         MBEDTLS_SSL_PRESET_DEFAULT);
    if (rc != 0) {
        if (g_tls_sema >= 0) sceKernelSignalSema(g_tls_sema, 1);
        return rc;
    }

    /* Enforce TLS 1.2 minimum and strict AEAD+PFS ciphersuite/curve lists */
    mbedtls_ssl_conf_min_version(&g_ssl_conf,
                                 MBEDTLS_SSL_MAJOR_VERSION_3,
                                 MBEDTLS_SSL_MINOR_VERSION_3);
    mbedtls_ssl_conf_ciphersuites(&g_ssl_conf, g_ciphersuites);
    mbedtls_ssl_conf_curves(&g_ssl_conf, g_curves);
    mbedtls_ssl_conf_rng(&g_ssl_conf, mbedtls_ctr_drbg_random, pspCryptoDrbg());
    mbedtls_ssl_conf_read_timeout(&g_ssl_conf, 15000);

    /* Load optional SHA-256 leaf cert pin */
    g_has_pin = 0;
    if (cfg.tls_pin[0]) {
        if (pspHexDecode(cfg.tls_pin, g_pin_bytes, sizeof(g_pin_bytes)) == 0) {
            g_has_pin = 1;
        } else {
            netdbgLog("tls: invalid tls_pin (expected 64 hex chars)");
        }
    }

    /* Load optional CA bundle for X.509 chain verification */
    g_has_ca = 0;
    if (cfg.tls_ca[0]) {
        int crc = mbedtls_x509_crt_parse_file(&g_ca_chain, cfg.tls_ca);
        if (crc == 0) {
            mbedtls_ssl_conf_ca_chain(&g_ssl_conf, &g_ca_chain, NULL);
            g_has_ca = 1;
        } else {
            netdbgLog("tls: failed to load tls_ca '%s' (err=-0x%04X)",
                      cfg.tls_ca, -crc);
        }
    }

    /* Load optional ECDHE-PSK credentials (zero-cert LAN mode) */
    g_has_psk = 0;
    if (cfg.tls_psk[0]) {
        unsigned char psk[32];
        if (pspHexDecode(cfg.tls_psk, psk, sizeof(psk)) == 0) {
            const char *id = cfg.tls_psk_id[0] ? cfg.tls_psk_id : cfg.device_id;
            if (mbedtls_ssl_conf_psk(&g_ssl_conf, psk, sizeof(psk),
                                     (const unsigned char *)id, strlen(id)) == 0) {
                g_has_psk = 1;
            }
            pspCryptoZeroize(psk, sizeof(psk));
        } else {
            netdbgLog("tls: invalid tls_psk (expected 64 hex chars)");
        }
    }

    /* Fail-closed verification policy:
     *   - CA loaded: full chain + hostname check (REQUIRED)
     *   - Pin only (no CA): mbedTLS accepts chain then we check exact SHA-256
     *     leaf pin in constant time immediately after handshake
     *   - PSK only: mutual auth happens in ECDHE-PSK key exchange
     *   - Explicit tls_insecure=1: skip cert verification (opt-in only) */
    if (g_has_ca) {
        mbedtls_ssl_conf_authmode(&g_ssl_conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    } else if (g_has_pin || cfg.tls_insecure) {
        mbedtls_ssl_conf_authmode(&g_ssl_conf, MBEDTLS_SSL_VERIFY_NONE);
    } else {
        mbedtls_ssl_conf_authmode(&g_ssl_conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    }

    g_tls_inited = 1;
    if (g_tls_sema >= 0) sceKernelSignalSema(g_tls_sema, 1);
    return 0;
}

int pspConnOpen(PspConn *c, const char *host, int port, int use_tls,
                int timeout_s, char *errbuf, int errlen) {
    memset(c, 0, sizeof(*c));
    c->fd = -1;
    c->is_tls = 0;

    if (use_tls && pspTlsInit() != 0) {
        if (errbuf && errlen > 0) snprintf(errbuf, errlen, "tls init failed");
        return -1;
    }

    /* Fail closed if TLS requested without any authentication mechanism */
    if (use_tls && !g_has_ca && !g_has_pin && !g_has_psk && !cfg.tls_insecure) {
        if (errbuf && errlen > 0)
            snprintf(errbuf, errlen, "tls requires tls_ca, tls_pin, or tls_psk");
        return -1;
    }

    struct in_addr addr;
    if (resolveHostTls(host, &addr) < 0) {
        if (errbuf && errlen > 0) snprintf(errbuf, errlen, "dns lookup failed");
        return -1;
    }

    int s = sceNetInetSocket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        if (errbuf && errlen > 0) snprintf(errbuf, errlen, "socket() failed");
        return -1;
    }

    unsigned int timeout_us = (unsigned int)timeout_s * 1000 * 1000;
    sceNetInetSetsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &timeout_us, sizeof(timeout_us));
    sceNetInetSetsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &timeout_us, sizeof(timeout_us));

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(port);
    sin.sin_addr = addr;
    if (sceNetInetConnect(s, (struct sockaddr *)&sin, sizeof(sin)) < 0) {
        int e = sceNetInetGetErrno();
        if (e == EINPROGRESS || e == EAGAIN || e == EWOULDBLOCK) {
            if (waitFd(s, 1, (uint32_t)timeout_s * 1000) <= 0) {
                sceNetInetClose(s);
                if (errbuf && errlen > 0) snprintf(errbuf, errlen, "connect timeout");
                return -1;
            }
            int so_err = 0;
            socklen_t so_len = sizeof(so_err);
            if (sceNetInetGetsockopt(s, SOL_SOCKET, SO_ERROR, &so_err, &so_len) < 0 || so_err) {
                sceNetInetClose(s);
                if (errbuf && errlen > 0) snprintf(errbuf, errlen, "connect failed");
                return -1;
            }
        } else {
            sceNetInetClose(s);
            if (errbuf && errlen > 0) snprintf(errbuf, errlen, "connect failed");
            return -1;
        }
    }

    c->fd = s;
    if (!use_tls) return 0;

    mbedtls_ssl_init(&c->ssl);
    if (mbedtls_ssl_setup(&c->ssl, &g_ssl_conf) != 0) {
        mbedtls_ssl_free(&c->ssl);
        sceNetInetClose(s);
        c->fd = -1;
        if (errbuf && errlen > 0) snprintf(errbuf, errlen, "tls setup failed");
        return -1;
    }
    if (mbedtls_ssl_set_hostname(&c->ssl, host) != 0) {
        mbedtls_ssl_free(&c->ssl);
        sceNetInetClose(s);
        c->fd = -1;
        if (errbuf && errlen > 0) snprintf(errbuf, errlen, "tls hostname failed");
        return -1;
    }
    c->read_timeout_ms = (unsigned int)timeout_s * 1000;
    mbedtls_ssl_set_bio(&c->ssl, c, pspBioSend, pspBioRecv, pspBioRecvTimeout);

    /* Attempt TLS session resumption to avoid full ECDHE on every HTTP fetch */
    if (g_tls_sema >= 0) sceKernelWaitSema(g_tls_sema, 1, NULL);
    if (g_has_cached_sess && g_cached_port == port && !strcmp(g_cached_host, host)) {
        mbedtls_ssl_set_session(&c->ssl, &g_cached_sess);
    }
    if (g_tls_sema >= 0) sceKernelSignalSema(g_tls_sema, 1);

    int rc;
    while ((rc = mbedtls_ssl_handshake(&c->ssl)) != 0) {
        if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE) {
            if (errbuf && errlen > 0)
                snprintf(errbuf, errlen, "tls handshake -0x%04X", -rc);
            mbedtls_ssl_free(&c->ssl);
            sceNetInetClose(s);
            c->fd = -1;
            return -1;
        }
    }

    /* Enforce SHA-256 certificate pin if configured (in addition to CA/PSK) */
    if (g_has_pin && verifyLeafPin(mbedtls_ssl_get_peer_cert(&c->ssl)) != 0) {
        if (errbuf && errlen > 0) snprintf(errbuf, errlen, "tls cert pin mismatch");
        mbedtls_ssl_close_notify(&c->ssl);
        mbedtls_ssl_free(&c->ssl);
        sceNetInetClose(s);
        c->fd = -1;
        return -1;
    }

    /* Save session for fast resumption on subsequent requests */
    if (g_tls_sema >= 0) sceKernelWaitSema(g_tls_sema, 1, NULL);
    if (mbedtls_ssl_get_session(&c->ssl, &g_cached_sess) == 0) {
        g_has_cached_sess = 1;
        snprintf(g_cached_host, sizeof(g_cached_host), "%s", host);
        g_cached_port = port;
    }
    if (g_tls_sema >= 0) sceKernelSignalSema(g_tls_sema, 1);

    c->is_tls = 1;
    return 0;
}

int pspConnSendAll(PspConn *c, const void *buf, int len, int timeout_s) {
    if (!c || c->fd < 0) return -1;
    const unsigned char *p = buf;
    int left = len;
    while (left > 0) {
        int n;
        if (c->is_tls) {
            n = mbedtls_ssl_write(&c->ssl, p, (size_t)left);
            if (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE)
                continue;
            if (n <= 0) return -1;
        } else {
            if (waitFd(c->fd, 1, (uint32_t)timeout_s * 1000) <= 0) return -1;
            n = (int)sceNetInetSend(c->fd, p, (size_t)left, 0);
            if (n < 0 && netWouldBlock()) continue;
            if (n <= 0) return -1;
        }
        p += n;
        left -= n;
    }
    return len;
}

int pspConnRecvWait(PspConn *c, void *buf, int len, int timeout_ms) {
    if (!c || c->fd < 0 || len <= 0) return -1;
    if (c->is_tls) {
        /* If mbedTLS already has buffered plaintext, read it immediately. */
        if (mbedtls_ssl_get_bytes_avail(&c->ssl) > 0) {
            int n = mbedtls_ssl_read(&c->ssl, buf, (size_t)len);
            return n > 0 ? n : -1;
        }
        c->read_timeout_ms = timeout_ms > 0 ? (unsigned int)timeout_ms : 1;
        int n = mbedtls_ssl_read(&c->ssl, buf, (size_t)len);
        if (n == MBEDTLS_ERR_SSL_TIMEOUT || n == MBEDTLS_ERR_SSL_WANT_READ ||
            n == MBEDTLS_ERR_SSL_WANT_WRITE) {
            return 0;
        }
        if (n == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || n == 0) return -1;
        return n > 0 ? n : -1;
    }
    for (;;) {
        int r = waitFd(c->fd, 0, (uint32_t)timeout_ms);
        if (r == 0) return 0;
        if (r < 0) return -1;
        int n = (int)sceNetInetRecv(c->fd, buf, (size_t)len, 0);
        if (n < 0 && netWouldBlock()) continue;
        if (n <= 0) return -1;
        return n;
    }
}

int pspConnRecvAll(PspConn *c, unsigned char *buf, int len, int timeout_s) {
    int got = 0;
    int tms = timeout_s * 1000;
    while (got < len) {
        int n = pspConnRecvWait(c, buf + got, len - got, tms);
        if (n <= 0) return -1;
        got += n;
    }
    return len;
}

const char *pspConnCipherName(const PspConn *c) {
    if (!c || !c->is_tls) return "plain-tcp";
    return mbedtls_ssl_get_ciphersuite(&c->ssl);
}

void pspConnClose(PspConn *c) {
    if (!c) return;
    if (c->is_tls) {
        mbedtls_ssl_close_notify(&c->ssl);
        mbedtls_ssl_free(&c->ssl);
        c->is_tls = 0;
    }
    if (c->fd >= 0) {
        sceNetInetClose(c->fd);
        c->fd = -1;
    }
}
