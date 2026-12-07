/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Vicente Melo
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/*
 * SipHash-2-4, written from the description in the original paper:
 * two compression rounds per 8-byte word and four finalization rounds.
 * Words are read little-endian, independently of the host.
 */

#include "vibefs_siphash.h"

static inline uint64_t
rotl64(uint64_t x, unsigned b)
{
	return x << b | x >> (64 - b);
}

static inline uint64_t
load_le64(const uint8_t *p)
{
	uint64_t v = 0;
	int i;

	for (i = 7; i >= 0; i--)
		v = v << 8 | p[i];
	return v;
}

#define SIPROUND do {						\
	v0 += v1; v1 = rotl64(v1, 13); v1 ^= v0;		\
	v0 = rotl64(v0, 32);					\
	v2 += v3; v3 = rotl64(v3, 16); v3 ^= v2;		\
	v0 += v3; v3 = rotl64(v3, 21); v3 ^= v0;		\
	v2 += v1; v1 = rotl64(v1, 17); v1 ^= v2;		\
	v2 = rotl64(v2, 32);					\
} while (0)

uint64_t
vibefs_siphash24(const uint8_t key[VIBEFS_SIPHASH_KEY_SIZE],
    const void *data, size_t len)
{
	const uint8_t *p = data;
	uint64_t k0 = load_le64(key);
	uint64_t k1 = load_le64(key + 8);
	uint64_t v0 = k0 ^ 0x736f6d6570736575ull;	/* "somepseu" */
	uint64_t v1 = k1 ^ 0x646f72616e646f6dull;	/* "dorandom" */
	uint64_t v2 = k0 ^ 0x6c7967656e657261ull;	/* "lygenera" */
	uint64_t v3 = k1 ^ 0x7465646279746573ull;	/* "tedbytes" */
	uint64_t m, b;
	size_t left;

	/* Compression: whole 8-byte words. */
	for (left = len; left >= 8; left -= 8, p += 8) {
		m = load_le64(p);
		v3 ^= m;
		SIPROUND;
		SIPROUND;
		v0 ^= m;
	}

	/* Last word: remaining bytes, length (mod 256) in the top byte. */
	b = (uint64_t)(len & 0xff) << 56;
	while (left > 0) {
		left--;
		b |= (uint64_t)p[left] << (8 * left);
	}
	v3 ^= b;
	SIPROUND;
	SIPROUND;
	v0 ^= b;

	/* Finalization. */
	v2 ^= 0xff;
	SIPROUND;
	SIPROUND;
	SIPROUND;
	SIPROUND;
	return v0 ^ v1 ^ v2 ^ v3;
}
