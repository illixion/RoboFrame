#include "crypto_core.h"

#include <pspkernel.h>
#include <psprtc.h>
#include <psppower.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <mbedtls/hkdf.h>
#include <mbedtls/md.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/sha256.h>

static mbedtls_entropy_context g_entropy;
static mbedtls_ctr_drbg_context g_drbg;
static volatile int g_crypto_inited = 0;
static SceUID g_crypto_sema = -1;

#define SEED_FILE "seed.bin"
#define SEED_BYTES 64

static void mix_u64(unsigned char *dst, size_t *off, size_t max, u64 v) {
    for (int i = 0; i < 8 && *off < max; i++) {
        dst[(*off)++] ^= (unsigned char)(v >> (i * 8));
    }
}

static int pspEntropyPoll(void *data, unsigned char *output,
                          size_t len, size_t *olen) {
    (void)data;
    if (!output || !olen || len == 0) return 0;
    memset(output, 0, len);

    /* Gather timing, power, and memory layout jitter from multiple PSP
     * sources. On MIPS Allegrex there is no hardware TRNG, so we combine
     * microsecond ticks, system time, free heap, stack/heap ASLR-like
     * offsets, and battery ADC readings (when present). */
    size_t off = 0;
    for (int round = 0; round < 8; round++) {
        u64 rtc = 0;
        sceRtcGetCurrentTick(&rtc);
        mix_u64(output, &off, len, rtc ^ ((u64)round * 0x9E3779B97F4A7C15ULL));

        u64 syst = sceKernelGetSystemTimeWide();
        mix_u64(output, &off, len, syst);

        u32 free_mem = (u32)sceKernelTotalFreeMemSize();
        u32 max_blk  = (u32)sceKernelMaxFreeMemSize();
        u64 mem_mix = ((u64)free_mem << 32) | (u64)max_blk;
        mix_u64(output, &off, len, mem_mix ^ (uintptr_t)&rtc);

        /* Small delay introduces oscillator phase drift between calls. */
        sceKernelDelayThread(100);
        if (off >= len) off = 0;
    }

    int volt = scePowerGetBatteryVolt();
    int temp = scePowerGetBatteryTemp();
    u64 pwr = ((u64)(unsigned)volt << 16) ^ (u64)(unsigned)temp;
    for (size_t i = 0; i < len && i < 8; i++)
        output[i] ^= (unsigned char)(pwr >> (i * 8));

    *olen = len;
    return 0;
}

int pspCryptoInit(void) {
    if (g_crypto_inited) return 0;

    if (g_crypto_sema < 0) {
        g_crypto_sema = sceKernelCreateSema("crypto_lock", 0, 1, 1, NULL);
    }
    if (g_crypto_sema >= 0) sceKernelWaitSema(g_crypto_sema, 1, NULL);
    if (g_crypto_inited) {
        if (g_crypto_sema >= 0) sceKernelSignalSema(g_crypto_sema, 1);
        return 0;
    }

    mbedtls_entropy_init(&g_entropy);
    mbedtls_ctr_drbg_init(&g_drbg);

    mbedtls_entropy_add_source(&g_entropy, pspEntropyPoll, NULL, 32,
                               MBEDTLS_ENTROPY_SOURCE_STRONG);

    /* Mix in persisted seed.bin from Memory Stick if present so entropy
     * carries across reboots. */
    unsigned char pers[SEED_BYTES + 16];
    memset(pers, 0, sizeof(pers));
    memcpy(pers, "RoboFramePSP-v2", 15);
    FILE *sf = fopen(SEED_FILE, "rb");
    if (sf) {
        size_t nr = fread(pers + 16, 1, SEED_BYTES, sf);
        (void)nr;
        fclose(sf);
    }

    int rc = mbedtls_ctr_drbg_seed(&g_drbg, mbedtls_entropy_func, &g_entropy,
                                   pers, sizeof(pers));
    pspCryptoZeroize(pers, sizeof(pers));
    if (rc != 0) {
        if (g_crypto_sema >= 0) sceKernelSignalSema(g_crypto_sema, 1);
        return rc;
    }

    /* Immediately rotate seed.bin on disk for the next boot. */
    unsigned char next_seed[SEED_BYTES];
    if (mbedtls_ctr_drbg_random(&g_drbg, next_seed, sizeof(next_seed)) == 0) {
        FILE *wf = fopen(SEED_FILE ".tmp", "wb");
        if (wf) {
            fwrite(next_seed, 1, sizeof(next_seed), wf);
            if (fclose(wf) == 0) {
                remove(SEED_FILE);
                rename(SEED_FILE ".tmp", SEED_FILE);
            }
        }
        pspCryptoZeroize(next_seed, sizeof(next_seed));
    }

    g_crypto_inited = 1;
    if (g_crypto_sema >= 0) sceKernelSignalSema(g_crypto_sema, 1);
    return 0;
}

int pspCryptoRandom(unsigned char *buf, size_t len) {
    if (!buf || len == 0) return 0;
    if (!g_crypto_inited && pspCryptoInit() != 0) return -1;
    if (g_crypto_sema >= 0) sceKernelWaitSema(g_crypto_sema, 1, NULL);
    int rc = mbedtls_ctr_drbg_random(&g_drbg, buf, len);
    if (g_crypto_sema >= 0) sceKernelSignalSema(g_crypto_sema, 1);
    return rc;
}

mbedtls_ctr_drbg_context *pspCryptoDrbg(void) {
    if (!g_crypto_inited) pspCryptoInit();
    return &g_drbg;
}

int pspCryptoCtEqual(const unsigned char *a, const unsigned char *b, size_t len) {
    unsigned char diff = 0;
    for (size_t i = 0; i < len; i++) {
        diff |= (unsigned char)(a[i] ^ b[i]);
    }
    return diff == 0;
}

void pspCryptoZeroize(void *buf, size_t len) {
    if (buf && len > 0) mbedtls_platform_zeroize(buf, len);
}

static int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int pspHexDecode(const char *hex, unsigned char *out, size_t out_len) {
    if (!hex || !out) return -1;
    size_t slen = strlen(hex);
    if (slen != out_len * 2) return -1;
    for (size_t i = 0; i < out_len; i++) {
        int hi = hexVal(hex[i * 2]);
        int lo = hexVal(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[i] = (unsigned char)((hi << 4) | lo);
    }
    return 0;
}

void pspHexEncode(const unsigned char *in, size_t len, char *out) {
    static const char H[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2]     = H[(in[i] >> 4) & 0x0F];
        out[i * 2 + 1] = H[in[i] & 0x0F];
    }
    out[len * 2] = 0;
}

int pspSha256(const unsigned char *data, size_t len, unsigned char out[32]) {
    return mbedtls_sha256_ret(data, len, out, 0);
}

int pspHmacSha256(const unsigned char *key, size_t key_len,
                  const unsigned char *data, size_t data_len,
                  unsigned char out[32]) {
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!md) return -1;
    return mbedtls_md_hmac(md, key, key_len, data, data_len, out);
}

int pspHkdfSha256(const unsigned char *salt, size_t salt_len,
                  const unsigned char *ikm, size_t ikm_len,
                  const unsigned char *info, size_t info_len,
                  unsigned char *okm, size_t okm_len) {
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!md) return -1;
    return mbedtls_hkdf(md, salt, salt_len, ikm, ikm_len,
                        info, info_len, okm, okm_len);
}
