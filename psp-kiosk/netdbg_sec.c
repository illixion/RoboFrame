#include "netdbg_sec.h"
#include "crypto_core.h"

#include <sys/socket.h>
#include <sys/select.h>
#include <errno.h>
#include <string.h>

#include <mbedtls/ecp.h>
#include <mbedtls/ecdh.h>
#include <mbedtls/bignum.h>

static const unsigned char RFS_MAGIC[4] = { 'R', 'F', 'S', '1' };
static const unsigned char RFS_INFO[]   = "roboframe-netdbg-v1";

static void put_be32(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)(v);
}

static uint32_t get_be32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}

static void put_be64(unsigned char *p, uint64_t v) {
    p[0] = (unsigned char)(v >> 56);
    p[1] = (unsigned char)(v >> 48);
    p[2] = (unsigned char)(v >> 40);
    p[3] = (unsigned char)(v >> 32);
    p[4] = (unsigned char)(v >> 24);
    p[5] = (unsigned char)(v >> 16);
    p[6] = (unsigned char)(v >> 8);
    p[7] = (unsigned char)(v);
}

static void make_nonce_aad(uint32_t len, uint64_t seq,
                           unsigned char nonce[12], unsigned char aad[12]) {
    nonce[0] = nonce[1] = nonce[2] = nonce[3] = 0;
    put_be64(nonce + 4, seq);
    put_be32(aad, len);
    put_be64(aad + 4, seq);
}

static int rawSendAll(int fd, const void *data, int len, int timeout_ms) {
    const unsigned char *p = data;
    int off = 0;
    while (off < len) {
        fd_set wf;
        FD_ZERO(&wf);
        FD_SET(fd, &wf);
        struct timeval tv = {
            .tv_sec = timeout_ms / 1000,
            .tv_usec = (timeout_ms % 1000) * 1000
        };
        int r = select(fd + 1, NULL, &wf, NULL, &tv);
        if (r <= 0) return -1;
        int n = send(fd, p + off, len - off, 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) return -1;
        off += n;
    }
    return 0;
}

static int rawRecvWait(int fd, unsigned char *buf, int len, int timeout_ms) {
    for (;;) {
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(fd, &rf);
        struct timeval tv = {
            .tv_sec = timeout_ms / 1000,
            .tv_usec = (timeout_ms % 1000) * 1000
        };
        int r = select(fd + 1, &rf, NULL, NULL, &tv);
        if (r == 0) return 0;
        if (r < 0) return -1;
        int n = recv(fd, buf, len, 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) return -1;
        return n;
    }
}

static int rawRecvExact(int fd, unsigned char *buf, int len, int timeout_ms) {
    int got = 0;
    while (got < len) {
        int n = rawRecvWait(fd, buf + got, len - got, timeout_ms);
        if (n <= 0) return -1;
        got += n;
    }
    return 0;
}

void netdbgSecPlain(NetDbgSession *sess, int fd) {
    memset(sess, 0, sizeof(*sess));
    sess->fd = fd;
    sess->encrypted = 0;
}

int netdbgSecAccept(NetDbgSession *sess, int fd, const unsigned char psk[NETDBG_PSK_LEN]) {
    memset(sess, 0, sizeof(*sess));
    sess->fd = fd;
    sess->encrypted = 0;

    if (pspCryptoInit() != 0) return -1;

    /* 1. ClientHello: "RFS1" (4B) || cli_eph_pub (32B) || cli_nonce (16B) */
    unsigned char ch[52];
    if (rawRecvExact(fd, ch, sizeof(ch), 5000) != 0) return -1;
    if (memcmp(ch, RFS_MAGIC, 4) != 0) return -1;

    const unsigned char *cli_pub   = ch + 4;
    const unsigned char *cli_nonce = ch + 36;

    /* 2. Generate server ephemeral X25519 keypair and compute shared secret */
    mbedtls_ecp_group grp;
    mbedtls_mpi srv_priv, cli_z, ss_mpi;
    mbedtls_ecp_point srv_pub_pt, cli_pub_pt;
    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&srv_priv);
    mbedtls_mpi_init(&cli_z);
    mbedtls_mpi_init(&ss_mpi);
    mbedtls_ecp_point_init(&srv_pub_pt);
    mbedtls_ecp_point_init(&cli_pub_pt);

    unsigned char srv_pub[32], ss[32], srv_nonce[16];
    unsigned char salt[32], ikm[64], okm[64];
    unsigned char transcript[100];
    unsigned char srv_auth[32], cli_auth_exp[32], cli_auth_got[32];
    int rc = -1;

    if (mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_CURVE25519) != 0) goto cleanup;
    if (mbedtls_ecdh_gen_public(&grp, &srv_priv, &srv_pub_pt,
                                mbedtls_ctr_drbg_random, pspCryptoDrbg()) != 0)
        goto cleanup;

    /* Export server X25519 public key in RFC 7748 little-endian byte order */
    if (mbedtls_mpi_write_binary_le(&srv_pub_pt.X, srv_pub, 32) != 0) goto cleanup;

    /* Import client X25519 public key (little-endian) */
    if (mbedtls_mpi_read_binary_le(&cli_pub_pt.X, cli_pub, 32) != 0) goto cleanup;
    if (mbedtls_mpi_lset(&cli_pub_pt.Z, 1) != 0) goto cleanup;

    if (mbedtls_ecdh_compute_shared(&grp, &ss_mpi, &cli_pub_pt, &srv_priv,
                                    mbedtls_ctr_drbg_random, pspCryptoDrbg()) != 0)
        goto cleanup;
    if (mbedtls_mpi_write_binary_le(&ss_mpi, ss, 32) != 0) goto cleanup;

    /* Reject all-zero X25519 shared secret (low-order point attack) */
    unsigned char zeros[32] = {0};
    if (pspCryptoCtEqual(ss, zeros, 32)) goto cleanup;

    if (pspCryptoRandom(srv_nonce, sizeof(srv_nonce)) != 0) goto cleanup;

    /* 3. Derive s2c_key (0..31) and c2s_key (32..63) via HKDF-SHA256 */
    memcpy(salt, cli_nonce, 16);
    memcpy(salt + 16, srv_nonce, 16);
    memcpy(ikm, psk, 32);
    memcpy(ikm + 32, ss, 32);
    if (pspHkdfSha256(salt, sizeof(salt), ikm, sizeof(ikm),
                      RFS_INFO, sizeof(RFS_INFO) - 1,
                      okm, sizeof(okm)) != 0)
        goto cleanup;

    /* Transcript = ch (52B) || srv_pub (32B) || srv_nonce (16B) */
    memcpy(transcript, ch, 52);
    memcpy(transcript + 52, srv_pub, 32);
    memcpy(transcript + 84, srv_nonce, 16);

    if (pspHmacSha256(okm, 32, transcript, sizeof(transcript), srv_auth) != 0)
        goto cleanup;
    if (pspHmacSha256(okm + 32, 32, transcript, sizeof(transcript), cli_auth_exp) != 0)
        goto cleanup;

    /* 4. ServerHello: "RFS1" (4B) || srv_pub (32B) || srv_nonce (16B) || srv_auth (32B) */
    unsigned char sh[84];
    memcpy(sh, RFS_MAGIC, 4);
    memcpy(sh + 4, srv_pub, 32);
    memcpy(sh + 36, srv_nonce, 16);
    memcpy(sh + 52, srv_auth, 32);
    if (rawSendAll(fd, sh, sizeof(sh), 5000) != 0) goto cleanup;

    /* 5. ClientFinish: cli_auth (32B) */
    if (rawRecvExact(fd, cli_auth_got, sizeof(cli_auth_got), 5000) != 0)
        goto cleanup;
    if (!pspCryptoCtEqual(cli_auth_got, cli_auth_exp, 32))
        goto cleanup;

    /* 6. Activate ChaCha20-Poly1305 AEAD session contexts */
    mbedtls_chachapoly_init(&sess->tx_ctx);
    mbedtls_chachapoly_init(&sess->rx_ctx);
    if (mbedtls_chachapoly_setkey(&sess->tx_ctx, okm) != 0 ||
        mbedtls_chachapoly_setkey(&sess->rx_ctx, okm + 32) != 0) {
        mbedtls_chachapoly_free(&sess->tx_ctx);
        mbedtls_chachapoly_free(&sess->rx_ctx);
        goto cleanup;
    }
    sess->tx_seq = 0;
    sess->rx_seq = 0;
    sess->encrypted = 1;
    rc = 0;

cleanup:
    pspCryptoZeroize(ss, sizeof(ss));
    pspCryptoZeroize(ikm, sizeof(ikm));
    pspCryptoZeroize(okm, sizeof(okm));
    pspCryptoZeroize(srv_auth, sizeof(srv_auth));
    pspCryptoZeroize(cli_auth_exp, sizeof(cli_auth_exp));
    pspCryptoZeroize(cli_auth_got, sizeof(cli_auth_got));
    mbedtls_ecp_point_free(&cli_pub_pt);
    mbedtls_ecp_point_free(&srv_pub_pt);
    mbedtls_mpi_free(&ss_mpi);
    mbedtls_mpi_free(&cli_z);
    mbedtls_mpi_free(&srv_priv);
    mbedtls_ecp_group_free(&grp);
    return rc;
}

int netdbgSecSend(NetDbgSession *sess, const void *data, int len, int timeout_ms) {
    if (!sess || sess->fd < 0 || len <= 0) return len == 0 ? 0 : -1;
    if (!sess->encrypted) {
        return rawSendAll(sess->fd, data, len, timeout_ms);
    }

    const unsigned char *p = data;
    unsigned char wire[4 + NETDBG_MAX_FRAME + NETDBG_TAG_LEN];
    while (len > 0) {
        int chunk = len > NETDBG_MAX_FRAME ? NETDBG_MAX_FRAME : len;
        unsigned char nonce[12], aad[12];
        make_nonce_aad((uint32_t)chunk, sess->tx_seq, nonce, aad);
        put_be32(wire, (uint32_t)chunk);
        int rc = mbedtls_chachapoly_encrypt_and_tag(
            &sess->tx_ctx, (size_t)chunk, nonce, aad, sizeof(aad),
            p, wire + 4, wire + 4 + chunk);
        if (rc != 0) return -1;
        if (rawSendAll(sess->fd, wire, 4 + chunk + NETDBG_TAG_LEN, timeout_ms) != 0)
            return -1;
        sess->tx_seq++;
        p += chunk;
        len -= chunk;
    }
    return 0;
}

static int recvNextFrame(NetDbgSession *sess, int timeout_ms) {
    unsigned char hdr[4];
    int n = rawRecvWait(sess->fd, hdr, 1, timeout_ms);
    if (n <= 0) return n; /* 0 = timeout, -1 = error/EOF */
    if (rawRecvExact(sess->fd, hdr + 1, 3, 5000) != 0) return -1;

    uint32_t flen = get_be32(hdr);
    if (flen > NETDBG_MAX_FRAME) return -1;

    unsigned char ct[NETDBG_MAX_FRAME + NETDBG_TAG_LEN];
    if (rawRecvExact(sess->fd, ct, (int)flen + NETDBG_TAG_LEN, 30000) != 0)
        return -1;

    unsigned char nonce[12], aad[12];
    make_nonce_aad(flen, sess->rx_seq, nonce, aad);
    int rc = mbedtls_chachapoly_auth_decrypt(
        &sess->rx_ctx, (size_t)flen, nonce, aad, sizeof(aad),
        ct + flen, ct, sess->rx_buf);
    if (rc != 0) return -1;

    sess->rx_seq++;
    sess->rx_pos = 0;
    sess->rx_len = (int)flen;
    return (int)flen;
}

int netdbgSecRecv(NetDbgSession *sess, unsigned char *buf, int len, int timeout_ms) {
    if (!sess || sess->fd < 0 || len <= 0) return -1;
    if (!sess->encrypted) {
        return rawRecvWait(sess->fd, buf, len, timeout_ms);
    }
    if (sess->rx_pos >= sess->rx_len) {
        int r = recvNextFrame(sess, timeout_ms);
        if (r <= 0) return r;
    }
    int avail = sess->rx_len - sess->rx_pos;
    int take = avail < len ? avail : len;
    memcpy(buf, sess->rx_buf + sess->rx_pos, take);
    sess->rx_pos += take;
    return take;
}

int netdbgSecRecvExact(NetDbgSession *sess, unsigned char *buf, int len, int timeout_s) {
    int got = 0;
    int tms = timeout_s * 1000;
    while (got < len) {
        int n = netdbgSecRecv(sess, buf + got, len - got, tms);
        if (n <= 0) return -1;
        got += n;
    }
    return got;
}

int netdbgSecHasPending(const NetDbgSession *sess) {
    return sess && sess->encrypted && (sess->rx_pos < sess->rx_len);
}

void netdbgSecFree(NetDbgSession *sess) {
    if (!sess) return;
    if (sess->encrypted) {
        mbedtls_chachapoly_free(&sess->tx_ctx);
        mbedtls_chachapoly_free(&sess->rx_ctx);
        sess->encrypted = 0;
    }
    pspCryptoZeroize(sess->rx_buf, sizeof(sess->rx_buf));
    sess->rx_pos = sess->rx_len = 0;
    sess->fd = -1;
}
