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
 * CRC tests: published check values, a bit-by-bit reference computation
 * over many lengths, incremental use, and the metadata checksum rule of
 * appendix A.1.
 */

#include <stdint.h>
#include <string.h>

#include "vibefs_crc.h"
#include "vibefs_test.h"

/* Reference: one bit at a time, straight from the definition. */
static uint32_t
crc_bitwise(uint32_t poly, const uint8_t *p, size_t len)
{
	uint32_t crc = 0xffffffffu;
	int k;

	while (len-- > 0) {
		crc ^= *p++;
		for (k = 0; k < 8; k++)
			crc = (crc & 1) ? (crc >> 1) ^ poly : crc >> 1;
	}
	return ~crc;
}

/* Deterministic pseudo-random bytes, so failures are reproducible. */
static void
fill(uint8_t *p, size_t len, uint32_t seed)
{
	while (len-- > 0) {
		seed = seed * 1103515245u + 12345u;
		*p++ = (uint8_t)(seed >> 16);
	}
}

static void
test_check_values(void)
{
	static const char check[] = "123456789";
	static const uint8_t zeros[32];
	static const uint8_t ones[32] = {
	    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

	/* The standard check values of both polynomials. */
	CHECK(vibefs_crc32c(check, 9) == 0xe3069283u);
	CHECK(vibefs_crc32_ieee(check, 9) == 0xcbf43926u);

	/* RFC 3720 (iSCSI), appendix B.4: 32 bytes of zeros and of ones. */
	CHECK(vibefs_crc32c(zeros, sizeof(zeros)) == 0x8a9136aau);
	CHECK(vibefs_crc32c(ones, sizeof(ones)) == 0x62a8ab43u);

	CHECK(vibefs_crc32c("", 0) == 0);
	CHECK(vibefs_crc32_ieee("", 0) == 0);
}

static void
test_against_bitwise(void)
{
	uint8_t buf[4096 + 7];
	size_t len;

	fill(buf, sizeof(buf), 1);
	for (len = 0; len <= sizeof(buf); len += (len < 64 ? 1 : 509)) {
		CHECK(vibefs_crc32c(buf, len) ==
		    crc_bitwise(0x82f63b78u, buf, len));
		CHECK(vibefs_crc32_ieee(buf, len) ==
		    crc_bitwise(0xedb88320u, buf, len));
	}
	/* Unaligned start. */
	CHECK(vibefs_crc32c(buf + 3, 4000) ==
	    crc_bitwise(0x82f63b78u, buf + 3, 4000));
}

static void
test_incremental(void)
{
	uint8_t buf[1000];
	uint32_t crc;

	fill(buf, sizeof(buf), 2);
	crc = vibefs_crc32c_update(VIBEFS_CRC_INIT, buf, 1);
	crc = vibefs_crc32c_update(crc, buf + 1, 498);
	crc = vibefs_crc32c_update(crc, buf + 499, 501);
	CHECK(~crc == vibefs_crc32c(buf, sizeof(buf)));

	crc = vibefs_crc32_ieee_update(VIBEFS_CRC_INIT, buf, 700);
	crc = vibefs_crc32_ieee_update(crc, buf + 700, 300);
	CHECK(~crc == vibefs_crc32_ieee(buf, sizeof(buf)));
}

static void
test_meta_crc(void)
{
	uint8_t block[VIBEFS_META_SIZE];
	uint8_t concat[16 + VIBEFS_META_SIZE];
	uint8_t copy[VIBEFS_META_SIZE];
	vibefs_uuid_t u1, u2;
	uint32_t seed1, seed2, c1;

	fill(u1.b, sizeof(u1.b), 3);
	fill(u2.b, sizeof(u2.b), 4);
	fill(block, sizeof(block), 5);
	memcpy(copy, block, sizeof(block));
	seed1 = vibefs_meta_crc_seed(&u1);
	seed2 = vibefs_meta_crc_seed(&u2);

	/* Definition: CRC32C(meta_uuid || block with the field zeroed). */
	memcpy(concat, u1.b, 16);
	memcpy(concat + 16, block, sizeof(block));
	memset(concat + 16 + VIBEFS_CRC_OFF, 0, 4);
	c1 = vibefs_meta_crc(seed1, block, sizeof(block), VIBEFS_CRC_OFF);
	CHECK(c1 == vibefs_crc32c(concat, sizeof(concat)));

	/* The buffer is not modified. */
	CHECK(memcmp(block, copy, sizeof(block)) == 0);

	/* The stored checksum does not take part in its own computation. */
	memset(block + VIBEFS_CRC_OFF, 0xa5, 4);
	CHECK(vibefs_meta_crc(seed1, block, sizeof(block), VIBEFS_CRC_OFF) ==
	    c1);

	/* Another file system (another meta_uuid) gives another checksum. */
	CHECK(vibefs_meta_crc(seed2, block, sizeof(block), VIBEFS_CRC_OFF) !=
	    c1);

	/* Any changed byte is detected. */
	block[VIBEFS_META_SIZE - 1] ^= 1;
	CHECK(vibefs_meta_crc(seed1, block, sizeof(block), VIBEFS_CRC_OFF) !=
	    c1);

	/* Same rule on a 512-byte inode. */
	memcpy(concat, u1.b, 16);
	memcpy(concat + 16, block, VIBEFS_INODE_SIZE);
	memset(concat + 16 + VIBEFS_CRC_OFF, 0, 4);
	CHECK(vibefs_meta_crc(seed1, block, VIBEFS_INODE_SIZE, VIBEFS_CRC_OFF)
	    == vibefs_crc32c(concat, 16 + VIBEFS_INODE_SIZE));
}

int
main(void)
{
	test_check_values();
	test_against_bitwise();
	test_incremental();
	test_meta_crc();
	return TEST_DONE("test_crc");
}
