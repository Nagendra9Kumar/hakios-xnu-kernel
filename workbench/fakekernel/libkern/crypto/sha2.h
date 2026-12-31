/* Host stand-in for the kernel's <libkern/crypto/sha2.h> (the UFS data probe headers name it): the
 * declarations the driver includes, and a small self-contained SHA-256 so a test that ever runs it
 * gets the real digest. Only the interfaces ufs_data_probe.h and ufs_data32.h use are here. */
#ifndef _FAKEKERNEL_LIBKERN_CRYPTO_SHA2_H
#define _FAKEKERNEL_LIBKERN_CRYPTO_SHA2_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#define SHA256_DIGEST_LENGTH 32
#define SHA256_BLOCK_LENGTH 64

typedef struct {
	uint32_t state[8];
	uint64_t count;
	uint8_t buf[SHA256_BLOCK_LENGTH];
} SHA256_CTX;

static inline void
_fk_sha256_block(SHA256_CTX *c, const uint8_t *p)
{
	static const uint32_t k[64] = {
		0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
		0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
		0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
		0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
		0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
		0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
		0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
		0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
	};
	uint32_t w[64], a, b, cc, d, e, f, g, h, t1, t2;
	int i;

	for (i = 0; i < 16; i++) {
		w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
	}
	for (; i < 64; i++) {
		uint32_t s0 = (w[i - 15] >> 7 | w[i - 15] << 25) ^ (w[i - 15] >> 18 | w[i - 15] << 14) ^ (w[i - 15] >> 3);
		uint32_t s1 = (w[i - 2] >> 17 | w[i - 2] << 15) ^ (w[i - 2] >> 19 | w[i - 2] << 13) ^ (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	a = c->state[0]; b = c->state[1]; cc = c->state[2]; d = c->state[3];
	e = c->state[4]; f = c->state[5]; g = c->state[6]; h = c->state[7];
	for (i = 0; i < 64; i++) {
		uint32_t S1 = (e >> 6 | e << 26) ^ (e >> 11 | e << 21) ^ (e >> 25 | e << 7);
		uint32_t ch = (e & f) ^ (~e & g);
		uint32_t S0 = (a >> 2 | a << 30) ^ (a >> 13 | a << 19) ^ (a >> 22 | a << 10);
		uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
		t1 = h + S1 + ch + k[i] + w[i];
		t2 = S0 + maj;
		h = g; g = f; f = e; e = d + t1; d = cc; cc = b; b = a; a = t1 + t2;
	}
	c->state[0] += a; c->state[1] += b; c->state[2] += cc; c->state[3] += d;
	c->state[4] += e; c->state[5] += f; c->state[6] += g; c->state[7] += h;
}

static inline void
SHA256_Init(SHA256_CTX *c)
{
	static const uint32_t iv[8] = {
		0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
	};
	memcpy(c->state, iv, sizeof(iv));
	c->count = 0;
}

static inline void
SHA256_Update(SHA256_CTX *c, const void *data, size_t len)
{
	const uint8_t *p = data;
	size_t used = (size_t)(c->count & 63);

	c->count += len;
	if (used) {
		size_t take = SHA256_BLOCK_LENGTH - used;
		if (len < take) { memcpy(c->buf + used, p, len); return; }
		memcpy(c->buf + used, p, take);
		_fk_sha256_block(c, c->buf);
		p += take; len -= take;
	}
	while (len >= SHA256_BLOCK_LENGTH) { _fk_sha256_block(c, p); p += SHA256_BLOCK_LENGTH; len -= SHA256_BLOCK_LENGTH; }
	if (len) memcpy(c->buf, p, len);
}

static inline void
SHA256_Final(uint8_t digest[SHA256_DIGEST_LENGTH], SHA256_CTX *c)
{
	uint64_t bits = c->count << 3;
	uint8_t pad = 0x80, zero = 0, lenb[8];
	int i;

	SHA256_Update(c, &pad, 1);
	while ((c->count & 63) != 56) SHA256_Update(c, &zero, 1);
	for (i = 0; i < 8; i++) lenb[i] = (uint8_t)(bits >> (56 - i * 8));
	SHA256_Update(c, lenb, 8);
	for (i = 0; i < 8; i++) {
		digest[i * 4] = (uint8_t)(c->state[i] >> 24);
		digest[i * 4 + 1] = (uint8_t)(c->state[i] >> 16);
		digest[i * 4 + 2] = (uint8_t)(c->state[i] >> 8);
		digest[i * 4 + 3] = (uint8_t)c->state[i];
	}
}

#endif
