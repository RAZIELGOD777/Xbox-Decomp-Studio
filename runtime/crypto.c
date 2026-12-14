/* The kernel's crypto helpers games call: SHA-1 (FIPS 180-1), HMAC-SHA1 (RFC 2104) and RC4, written
 * from the public descriptions. The state lives in the game's own buffers (SHA: 116 bytes, RC4: 258).
 * No keys here: games pass their own data. */
#include "xbox.h"
#include <string.h>

typedef struct { u32 h[5]; u32 lo, hi; u8 buf[64]; } Sha;   /* 92 bytes */

static u32 rol(u32 x, int n) { return (x << n) | (x >> (32 - n)); }

static void sha_block(Sha *s, const u8 *p) {
    u32 w[80];
    for (int i = 0; i < 16; i++) w[i] = (u32)p[i * 4] << 24 | (u32)p[i * 4 + 1] << 16 | (u32)p[i * 4 + 2] << 8 | p[i * 4 + 3];
    for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    u32 a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4];
    for (int i = 0; i < 80; i++) {
        u32 f, k;
        if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
        else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
        else { f = b ^ c ^ d; k = 0xCA62C1D6; }
        u32 t = rol(a, 5) + f + e + k + w[i];
        e = d; d = c; c = rol(b, 30); b = a; a = t;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e;
}

void sha_init(void *ctx) {
    Sha *s = ctx;
    memset(s, 0, sizeof *s);
    s->h[0] = 0x67452301; s->h[1] = 0xEFCDAB89; s->h[2] = 0x98BADCFE; s->h[3] = 0x10325476; s->h[4] = 0xC3D2E1F0;
}

void sha_update(void *ctx, const u8 *p, u32 n) {
    Sha *s = ctx;
    u32 have = s->lo & 63;
    u32 lo = s->lo + n;
    if (lo < s->lo) s->hi++;
    s->lo = lo;
    while (n) {
        u32 take = 64 - have < n ? 64 - have : n;
        memcpy(s->buf + have, p, take);
        have += take; p += take; n -= take;
        if (have == 64) { sha_block(s, s->buf); have = 0; }
    }
}

void sha_final(void *ctx, u8 *out) {
    Sha *s = ctx;
    u64 bits = ((u64)s->hi << 32 | s->lo) * 8;
    u8 pad = 0x80, zero = 0;
    sha_update(s, &pad, 1);
    while ((s->lo & 63) != 56) sha_update(s, &zero, 1);
    u8 len[8];
    for (int i = 0; i < 8; i++) len[i] = (u8)(bits >> (56 - i * 8));
    sha_update(s, len, 8);
    for (int i = 0; i < 5; i++) { out[i * 4] = s->h[i] >> 24; out[i * 4 + 1] = s->h[i] >> 16; out[i * 4 + 2] = s->h[i] >> 8; out[i * 4 + 3] = s->h[i]; }
}

/* HMAC-SHA1 over up to two pieces of data */
void hmac_sha1(const u8 *key, u32 klen, const u8 *d1, u32 n1, const u8 *d2, u32 n2, u8 *out) {
    u8 k[64] = {0}, pad[64], inner[20];
    Sha s;
    if (klen > 64) { sha_init(&s); sha_update(&s, key, klen); sha_final(&s, k); }
    else memcpy(k, key, klen);
    for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x36;
    sha_init(&s); sha_update(&s, pad, 64);
    if (d1 && n1) sha_update(&s, d1, n1);
    if (d2 && n2) sha_update(&s, d2, n2);
    sha_final(&s, inner);
    for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x5C;
    sha_init(&s); sha_update(&s, pad, 64); sha_update(&s, inner, 20);
    sha_final(&s, out);
}

/* RC4: S[256], then i and j */
void rc4_key(u8 *st, u32 klen, const u8 *key) {
    for (int i = 0; i < 256; i++) st[i] = (u8)i;
    u8 j = 0;
    for (int i = 0; i < 256; i++) {
        j = (u8)(j + st[i] + key[i % (klen ? klen : 1)]);
        u8 t = st[i]; st[i] = st[j]; st[j] = t;
    }
    st[256] = 0;
    st[257] = 0;
}

void rc4_crypt(u8 *st, u32 n, u8 *data) {
    u8 i = st[256], j = st[257];
    for (u32 k = 0; k < n; k++) {
        i++;
        j = (u8)(j + st[i]);
        u8 t = st[i]; st[i] = st[j]; st[j] = t;
        data[k] ^= st[(u8)(st[i] + st[j])];
    }
    st[256] = i;
    st[257] = j;
}
