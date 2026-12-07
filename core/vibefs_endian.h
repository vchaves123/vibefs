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
 * Little-endian on-disk integer types.
 *
 * Every integer field of an on-disk structure is one of the types below:
 * a struct of bytes, alignment 1, that cannot be used as an integer by
 * mistake. Values are read and written only through the accessors, which
 * work byte by byte and therefore do not depend on the host byte order or
 * on the alignment of the buffer.
 */

#ifndef VIBEFS_ENDIAN_H
#define VIBEFS_ENDIAN_H

#include <stdint.h>

typedef struct { uint8_t b[2]; } vibefs_le16_t;
typedef struct { uint8_t b[4]; } vibefs_le32_t;
typedef struct { uint8_t b[8]; } vibefs_le64_t;

_Static_assert(sizeof(vibefs_le16_t) == 2 && _Alignof(vibefs_le16_t) == 1,
    "vibefs_le16_t must be 2 bytes, alignment 1");
_Static_assert(sizeof(vibefs_le32_t) == 4 && _Alignof(vibefs_le32_t) == 1,
    "vibefs_le32_t must be 4 bytes, alignment 1");
_Static_assert(sizeof(vibefs_le64_t) == 8 && _Alignof(vibefs_le64_t) == 1,
    "vibefs_le64_t must be 8 bytes, alignment 1");

static inline uint16_t
vibefs_le16_get(const vibefs_le16_t *p)
{
	return (uint16_t)((uint16_t)p->b[0] | (uint16_t)p->b[1] << 8);
}

static inline void
vibefs_le16_set(vibefs_le16_t *p, uint16_t v)
{
	p->b[0] = (uint8_t)v;
	p->b[1] = (uint8_t)(v >> 8);
}

static inline uint32_t
vibefs_le32_get(const vibefs_le32_t *p)
{
	return (uint32_t)p->b[0] | (uint32_t)p->b[1] << 8 |
	    (uint32_t)p->b[2] << 16 | (uint32_t)p->b[3] << 24;
}

static inline void
vibefs_le32_set(vibefs_le32_t *p, uint32_t v)
{
	p->b[0] = (uint8_t)v;
	p->b[1] = (uint8_t)(v >> 8);
	p->b[2] = (uint8_t)(v >> 16);
	p->b[3] = (uint8_t)(v >> 24);
}

static inline uint64_t
vibefs_le64_get(const vibefs_le64_t *p)
{
	uint64_t v = 0;
	int i;

	for (i = 7; i >= 0; i--)
		v = v << 8 | p->b[i];
	return v;
}

static inline void
vibefs_le64_set(vibefs_le64_t *p, uint64_t v)
{
	int i;

	for (i = 0; i < 8; i++) {
		p->b[i] = (uint8_t)v;
		v >>= 8;
	}
}

/*
 * Signed 64-bit values (seconds of a timestamp) are stored in two's
 * complement. The conversion back is written so that it is defined C for
 * every bit pattern, without relying on implementation-defined casts.
 */
static inline int64_t
vibefs_les64_get(const vibefs_le64_t *p)
{
	uint64_t u = vibefs_le64_get(p);

	if (u <= (uint64_t)INT64_MAX)
		return (int64_t)u;
	return -(int64_t)(~u) - 1;
}

static inline void
vibefs_les64_set(vibefs_le64_t *p, int64_t v)
{
	vibefs_le64_set(p, (uint64_t)v);
}

#endif /* !VIBEFS_ENDIAN_H */
