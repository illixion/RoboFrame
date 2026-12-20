#ifndef PSPKIOSK_CRYPTO_CORE_H
#define PSPKIOSK_CRYPTO_CORE_H

#include <stddef.h>
#include <stdint.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>

/* Initialize global CSPRNG (mbedTLS CTR-DRBG seeded from PSP hardware/RTC
 * entropy plus an optional persisted seed.bin on Memory Stick). Safe to call
 * multiple times; subsequent calls are no-ops. Returns 0 on success. */
int pspCryptoInit(void);

/* Fill buf with len cryptographically strong random bytes. */
int pspCryptoRandom(unsigned char *buf, size_t len);

/* Accessor for the shared CTR-DRBG context (used by mbedTLS SSL/ECDH). */
mbedtls_ctr_drbg_context *pspCryptoDrbg(void);

/* Constant-time byte comparison. Returns 1 if equal, 0 otherwise. */
int pspCryptoCtEqual(const unsigned char *a, const unsigned char *b, size_t len);

/* Securely zeroize memory (compiler cannot optimize away). */
void pspCryptoZeroize(void *buf, size_t len);

/* Decode exact hex string into out_len bytes. Returns 0 on success. */
int pspHexDecode(const char *hex, unsigned char *out, size_t out_len);

/* Encode len bytes into lowercase NUL-terminated hex (out >= len*2+1). */
void pspHexEncode(const unsigned char *in, size_t len, char *out);

/* SHA-256 one-shot digest (out is 32 bytes). */
int pspSha256(const unsigned char *data, size_t len, unsigned char out[32]);

/* HMAC-SHA256 one-shot MAC (out is 32 bytes). */
int pspHmacSha256(const unsigned char *key, size_t key_len,
                  const unsigned char *data, size_t data_len,
                  unsigned char out[32]);

/* HKDF-SHA256 key derivation (RFC 5869). */
int pspHkdfSha256(const unsigned char *salt, size_t salt_len,
                  const unsigned char *ikm, size_t ikm_len,
                  const unsigned char *info, size_t info_len,
                  unsigned char *okm, size_t okm_len);

#endif
