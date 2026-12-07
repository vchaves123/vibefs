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
 * Platform assumptions the Vibe FS core and its user-space tools rely on.
 * Almost everything is checked at compile time: if this file builds, the
 * platform is fine. The run-time part only checks what the compiler
 * cannot fold.
 */

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>

/* Bytes are octets: on-disk structures are defined byte by byte. */
_Static_assert(CHAR_BIT == 8, "bytes must have 8 bits");

/* Exact-width types used by every on-disk structure. */
_Static_assert(sizeof(uint8_t) == 1, "uint8_t");
_Static_assert(sizeof(uint16_t) == 2, "uint16_t");
_Static_assert(sizeof(uint32_t) == 4, "uint32_t");
_Static_assert(sizeof(uint64_t) == 8, "uint64_t");

/* Two's complement signed integers (64-bit seconds in timestamps). */
_Static_assert((-1 & 3) == 3, "two's complement required");
_Static_assert(INT64_MIN == -INT64_MAX - 1, "two's complement int64_t");

/* File offsets up to 8 EiB (R04). */
_Static_assert(sizeof(off_t) == 8, "off_t must have 64 bits");

/* size_t holds at least any 32-bit length (a whole label, a bitmap). */
_Static_assert(SIZE_MAX >= UINT32_MAX, "size_t must have 32 bits or more");

int
main(void)
{
	/*
	 * Byte order is never assumed: on-disk fields are always read and
	 * written byte by byte. Report the host order only for the log.
	 */
	uint32_t probe = 0x01020304;
	uint8_t first;

	memcpy(&first, &probe, 1);
	printf("test_platform: ok (host %s-endian, %zu-bit pointers)\n",
	    first == 0x04 ? "little" : "big", sizeof(void *) * CHAR_BIT);
	return 0;
}
