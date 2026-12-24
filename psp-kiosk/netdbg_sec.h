#ifndef PSPKIOSK_NETDBG_SEC_H
#define PSPKIOSK_NETDBG_SEC_H

#include <stdint.h>
#include <mbedtls/chachapoly.h>

#define NETDBG_PSK_LEN    32
#define NETDBG_MAX_FRAME  4096
#define NETDBG_TAG_LEN    16

/* Authenticated encrypted session state for netdbg (RFS1):
 *   - Ephemeral X25519 ECDHE for forward secrecy
 *   - 256-bit PSK mixed into HKDF-SHA256 for mutual auth
 *   - ChaCha20-Poly1305 AEAD framing with monotonic 64-bit seq counters */
typedef struct {
    int fd;
    int encrypted;
    mbedtls_chachapoly_context tx_ctx;
    mbedtls_chachapoly_context rx_ctx;
    uint64_t tx_seq;
    uint64_t rx_seq;
    /* Buffered decrypted bytes from the last received frame */
    unsigned char rx_buf[NETDBG_MAX_FRAME];
    int rx_pos;
    int rx_len;
} NetDbgSession;

int netdbgMustWait(void);

/* Perform server-side RFS1 handshake over fd using 32-byte PSK.
 * Returns 0 on success, -1 on auth/protocol/transport failure. */
int netdbgSecAccept(NetDbgSession *sess, int fd, const unsigned char psk[NETDBG_PSK_LEN]);

/* Wrap an unencrypted fd (only used when netdbg_insecure=1 opt-in is set). */
void netdbgSecPlain(NetDbgSession *sess, int fd);

/* Send all len bytes as one or more AEAD frames (or raw if !encrypted).
 * Non-blocking friendly via select() with timeout. Returns 0 or -1. */
int netdbgSecSend(NetDbgSession *sess, const void *data, int len, int timeout_ms);

/* Read up to len decrypted bytes into buf, blocking up to timeout_ms for
 * the first byte. Returns bytes read (>0), 0 on timeout, -1 on error/EOF. */
int netdbgSecRecv(NetDbgSession *sess, unsigned char *buf, int len, int timeout_ms);

/* Read exactly len decrypted bytes (with per-frame timeout_s). */
int netdbgSecRecvExact(NetDbgSession *sess, unsigned char *buf, int len, int timeout_s);

/* Check if decrypted bytes are already buffered or socket is readable. */
int netdbgSecHasPending(const NetDbgSession *sess);

/* Zeroize keys and free contexts. Does not close fd. */
void netdbgSecFree(NetDbgSession *sess);

#endif
