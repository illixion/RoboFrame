#ifndef PSPKIOSK_TLS_CLIENT_H
#define PSPKIOSK_TLS_CLIENT_H

#include <mbedtls/ssl.h>

/* Unified TCP / TLS 1.2 stream connection for HTTP, WebSocket, and audio.
 * Uses ChaCha20-Poly1305 + X25519 as first choice for optimal speed and
 * constant-time safety on the 333 MHz MIPS Allegrex CPU. */
typedef struct {
    int fd;
    int is_tls;
    unsigned int read_timeout_ms;
    mbedtls_ssl_context ssl;
} PspConn;

/* Initialize global TLS configuration from KioskConfig (CA / pin / PSK).
 * Safe to call repeatedly; returns 0 on success. */
int pspTlsInit(void);

/* Open a TCP connection to host:port and, if use_tls != 0, perform a strict
 * TLS 1.2 handshake with session resumption when available.
 * Returns 0 on success, -1 on failure (errbuf optional). */
int pspConnOpen(PspConn *c, const char *host, int port, int use_tls,
                int timeout_s, char *errbuf, int errlen);

/* Write all len bytes (timeout_s per operation). Returns len or -1. */
int pspConnSendAll(PspConn *c, const void *buf, int len, int timeout_s);

/* Wait up to timeout_ms for readable data.
 * Returns >0 bytes read, 0 on timeout, -1 on EOF/error. */
int pspConnRecvWait(PspConn *c, void *buf, int len, int timeout_ms);

/* Read exactly len bytes (timeout_s cap). Returns len or -1. */
int pspConnRecvAll(PspConn *c, unsigned char *buf, int len, int timeout_s);

/* Active ciphersuite name (or "plain-tcp"). */
const char *pspConnCipherName(const PspConn *c);

/* Gracefully close TLS (if active) and TCP socket. */
void pspConnClose(PspConn *c);

#endif
