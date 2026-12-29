// dex2oat makes the build ids of its files with this.
#pragma once
#include <stdint.h>
#include <string.h>
#define SHA_DIGEST_LENGTH 20
struct SHA_CTX { uint32_t h[5]; uint64_t n; uint8_t b[64]; };
static inline void sha1_block(SHA_CTX* c, const uint8_t* p) {
  uint32_t w[80], a = c->h[0], b = c->h[1], d = c->h[2], e = c->h[3], f = c->h[4];
  auto rol = [](uint32_t v, int s) { return v << s | v >> (32 - s); };
  for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | p[4 * i + 1] << 16 | p[4 * i + 2] << 8 | p[4 * i + 3];
  for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
  for (int i = 0; i < 80; i++) {
    uint32_t g = i < 20 ? (b & d) | (~b & e) : i < 40 ? b ^ d ^ e : i < 60 ? (b & d) | (b & e) | (d & e) : b ^ d ^ e;
    uint32_t k = i < 20 ? 0x5a827999 : i < 40 ? 0x6ed9eba1 : i < 60 ? 0x8f1bbcdc : 0xca62c1d6;
    uint32_t t = rol(a, 5) + g + f + k + w[i];
    f = e; e = d; d = rol(b, 30); b = a; a = t;
  }
  c->h[0] += a; c->h[1] += b; c->h[2] += d; c->h[3] += e; c->h[4] += f;
}
static inline int SHA1_Init(SHA_CTX* c) {
  static const uint32_t h[5] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
  memcpy(c->h, h, sizeof h); c->n = 0; return 1;
}
static inline int SHA1_Update(SHA_CTX* c, const void* data, size_t n) {
  const uint8_t* p = (const uint8_t*)data;
  while (n--) { c->b[c->n++ % 64] = *p++; if (c->n % 64 == 0) sha1_block(c, c->b); }
  return 1;
}
static inline int SHA1_Final(uint8_t* out, SHA_CTX* c) {
  uint64_t bits = c->n * 8; uint8_t one = 0x80, zero = 0, len[8];
  SHA1_Update(c, &one, 1);
  while (c->n % 64 != 56) SHA1_Update(c, &zero, 1);
  for (int i = 0; i < 8; i++) len[i] = bits >> (56 - 8 * i);
  SHA1_Update(c, len, 8);
  for (int i = 0; i < 20; i++) out[i] = c->h[i / 4] >> (24 - 8 * (i % 4));
  return 1;
}
