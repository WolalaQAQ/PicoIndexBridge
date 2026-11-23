#pragma once
// Self-contained SHA-256 and HMAC-SHA256 for LAN UDP packet authentication.
// Header-only C/C++ compatible, zero external dependencies.

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t state[8];
    uint64_t bitcount;
    uint8_t buffer[64];
} PibSha256Ctx;

static inline uint32_t pib_rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

static inline void pib_sha256_transform(PibSha256Ctx* ctx, const uint8_t block[64]) {
    static const uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = ((uint32_t)block[i * 4] << 24) | ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) | ((uint32_t)block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = pib_rotr32(w[i - 15], 7) ^ pib_rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = pib_rotr32(w[i - 2], 17) ^ pib_rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = pib_rotr32(e, 6) ^ pib_rotr32(e, 11) ^ pib_rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + S1 + ch + k[i] + w[i];
        uint32_t S0 = pib_rotr32(a, 2) ^ pib_rotr32(a, 13) ^ pib_rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = S0 + maj;
        h = g; g = f; f = e; e = d + temp1;
        d = c; c = b; b = a; a = temp1 + temp2;
    }
    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static inline void pib_sha256_init(PibSha256Ctx* ctx) {
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
    ctx->bitcount = 0;
}

static inline void pib_sha256_update(PibSha256Ctx* ctx, const void* data, size_t len) {
    const uint8_t* p = (const uint8_t*)data;
    size_t idx = (size_t)((ctx->bitcount >> 3) & 63u);
    ctx->bitcount += (uint64_t)len * 8u;
    if (idx > 0 && idx + len >= 64) {
        size_t take = 64 - idx;
        memcpy(ctx->buffer + idx, p, take);
        pib_sha256_transform(ctx, ctx->buffer);
        p += take;
        len -= take;
        idx = 0;
    }
    while (len >= 64) {
        pib_sha256_transform(ctx, p);
        p += 64;
        len -= 64;
    }
    if (len > 0) {
        memcpy(ctx->buffer + idx, p, len);
    }
}

static inline void pib_sha256_final(PibSha256Ctx* ctx, uint8_t out[32]) {
    uint64_t bits = ctx->bitcount;
    size_t idx = (size_t)((bits >> 3) & 63u);
    ctx->buffer[idx++] = 0x80u;
    if (idx > 56) {
        memset(ctx->buffer + idx, 0, 64 - idx);
        pib_sha256_transform(ctx, ctx->buffer);
        idx = 0;
    }
    memset(ctx->buffer + idx, 0, 56 - idx);
    for (int i = 0; i < 8; ++i) {
        ctx->buffer[56 + i] = (uint8_t)(bits >> (56 - i * 8));
    }
    pib_sha256_transform(ctx, ctx->buffer);
    for (int i = 0; i < 8; ++i) {
        out[i * 4]     = (uint8_t)(ctx->state[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(ctx->state[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(ctx->state[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(ctx->state[i]);
    }
}

static inline void pib_hmac_sha256(const uint8_t* key, size_t key_len,
                                   const void* msg, size_t msg_len,
                                   uint8_t out[32]) {
    uint8_t k_pad[64];
    memset(k_pad, 0, sizeof(k_pad));
    if (key_len > 64) {
        PibSha256Ctx h;
        pib_sha256_init(&h);
        pib_sha256_update(&h, key, key_len);
        pib_sha256_final(&h, k_pad);
    } else if (key_len > 0) {
        memcpy(k_pad, key, key_len);
    }
    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; ++i) {
        ipad[i] = k_pad[i] ^ 0x36u;
        opad[i] = k_pad[i] ^ 0x5cu;
    }
    uint8_t inner[32];
    PibSha256Ctx ctx;
    pib_sha256_init(&ctx);
    pib_sha256_update(&ctx, ipad, 64);
    if (msg_len > 0) pib_sha256_update(&ctx, msg, msg_len);
    pib_sha256_final(&ctx, inner);

    pib_sha256_init(&ctx);
    pib_sha256_update(&ctx, opad, 64);
    pib_sha256_update(&ctx, inner, 32);
    pib_sha256_final(&ctx, out);
}

static inline uint64_t pib_hmac_tag64(const uint8_t key[32], const void* msg, size_t msg_len) {
    uint8_t mac[32];
    pib_hmac_sha256(key, 32, msg, msg_len, mac);
    uint64_t tag = 0;
    for (int i = 0; i < 8; ++i) {
        tag |= ((uint64_t)mac[i]) << (i * 8);
    }
    return tag;
}

static inline int pib_consttime_eq64(uint64_t a, uint64_t b) {
    uint64_t d = a ^ b;
    return d == 0;
}

static inline int pib_parse_hex_key(const char* hex, uint8_t out[32]) {
    if (!hex) return 0;
    size_t n = strlen(hex);
    while (n > 0 && (hex[n - 1] == '\n' || hex[n - 1] == '\r' || hex[n - 1] == ' ' || hex[n - 1] == '\t')) {
        --n;
    }
    if (n != 64) return 0;
    for (int i = 0; i < 32; ++i) {
        unsigned hi = 0, lo = 0;
        char c0 = hex[i * 2], c1 = hex[i * 2 + 1];
        if (c0 >= '0' && c0 <= '9') hi = (unsigned)(c0 - '0');
        else if (c0 >= 'a' && c0 <= 'f') hi = (unsigned)(c0 - 'a' + 10);
        else if (c0 >= 'A' && c0 <= 'F') hi = (unsigned)(c0 - 'A' + 10);
        else return 0;
        if (c1 >= '0' && c1 <= '9') lo = (unsigned)(c1 - '0');
        else if (c1 >= 'a' && c1 <= 'f') lo = (unsigned)(c1 - 'a' + 10);
        else if (c1 >= 'A' && c1 <= 'F') lo = (unsigned)(c1 - 'A' + 10);
        else return 0;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 1;
}

#ifdef __cplusplus
}
#endif
