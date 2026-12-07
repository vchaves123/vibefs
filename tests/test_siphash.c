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
 * SipHash-2-4 tests.
 *
 * Reference values: key 00 01 ... 0f, message 00 01 ... (n-1) for n = 0
 * to 64; each value is the 8 output bytes, as produced by OpenSSL 3.5
 * ("openssl mac -macopt hexkey:... -macopt size:8 SIPHASH"). Lengths 0
 * and 15 also match the examples of the original paper.
 */

#include <stdint.h>
#include <string.h>

#include "vibefs_format.h"
#include "vibefs_siphash.h"
#include "vibefs_test.h"

static const char *const vectors[65] = {
	"310E0EDD47DB6F72", "FD67DC93C539F874", "5A4FA9D909806C0D",
	"2D7EFBD796666785", "B7877127E09427CF", "8DA699CD64557618",
	"CEE3FE586E46C9CB", "37D1018BF50002AB", "6224939A79F5F593",
	"B0E4A90BDF82009E", "F3B9DD94C5BB5D7A", "A7AD6B22462FB3F4",
	"FBE50E86BC8F1E75", "903D84C02756EA14", "EEF27A8E90CA23F7",
	"E545BE4961CA29A1", "DB9BC2577FCC2A3F", "9447BE2CF5E99A69",
	"9CD38D96F0B3C14B", "BD6179A71DC96DBB", "98EEA21AF25CD6BE",
	"C7673B2EB0CBF2D0", "883EA3E395675393", "C8CE5CCD8C030CA8",
	"94AF49F6C650ADB8", "EAB8858ADE92E1BC", "F315BB5BB835D817",
	"ADCF6B0763612E2F", "A5C91DA7ACAA4DDE", "716595876650A2A6",
	"28EF495C53A387AD", "42C341D8FA92D832", "CE7CF2722F512771",
	"E37859F94623F3A7", "381205BB1AB0E012", "AE97A10FD434E015",
	"B4A31508BEFF4D31", "81396229F0907902", "4D0CF49EE5D4DCCA",
	"5C73336A76D8BF9A", "D0A704536BA93E0E", "925958FCD6420CAD",
	"A915C29BC8067318", "952B79F3BC0AA6D4", "F21DF2E41D4535F9",
	"87577519048F53A9", "10A56CF5DFCD9ADB", "EB75095CCD986CD0",
	"51A9CB9ECBA312E6", "96AFADFC2CE666C7", "72FE52975A4364EE",
	"5A1645B276D592A1", "B274CB8EBF87870A", "6F9BB4203DE7B381",
	"EAECB2A30B22A87F", "9924A43CC1315724", "BD838D3AAFBF8DB7",
	"0B1A2A3265D51AEA", "135079A3231CE660", "932B2846E4D70666",
	"E1915F5CB1ECA46C", "F325965CA16D629F", "575FF28E60381BE5",
	"724506EB4C328A95", "D8CA02850BC4D2AC",
};

static unsigned
hexval(char c)
{
	return (unsigned)(c <= '9' ? c - '0' : c - 'A' + 10);
}

/* The 8 output bytes are the result in little-endian order. */
static uint64_t
vector_value(const char *hex)
{
	uint64_t v = 0;
	int i;

	for (i = 7; i >= 0; i--)
		v = v << 8 | (hexval(hex[2 * i]) << 4 | hexval(hex[2 * i + 1]));
	return v;
}

static void
test_vectors(void)
{
	uint8_t key[16], msg[64];
	size_t i;

	for (i = 0; i < 16; i++)
		key[i] = (uint8_t)i;
	for (i = 0; i < 64; i++)
		msg[i] = (uint8_t)i;

	for (i = 0; i <= 64; i++)
		CHECK(vibefs_siphash24(key, msg, i) == vector_value(vectors[i]));

	/* The two examples of the paper, as numbers. */
	CHECK(vibefs_siphash24(key, msg, 0) == 0x726fdb47dd0e0e31ull);
	CHECK(vibefs_siphash24(key, msg, 15) == 0xa129ca6149be45e5ull);
}

static void
test_unaligned(void)
{
	uint8_t key[16], buf[1 + 40];
	size_t i;

	for (i = 0; i < 16; i++)
		key[i] = (uint8_t)(0xf0 ^ i);
	for (i = 0; i < 40; i++)
		buf[1 + i] = (uint8_t)(i * 7);
	memmove(buf, buf + 1, 40);
	{
		uint64_t aligned = vibefs_siphash24(key, buf, 40);

		memmove(buf + 1, buf, 40);
		CHECK(vibefs_siphash24(key, buf + 1, 40) == aligned);
	}
}

static void
test_dirkeys(void)
{
	static const char *const names[] = {
	    "a", "b", "README", "readme", "Makefile", "x.c", "x.o",
	    "a-much-longer-file-name-with-more-than-sixteen-bytes" };
	uint8_t seed1[16], seed2[16];
	uint64_t k[8];
	size_t i, j, n = sizeof(names) / sizeof(names[0]);
	int differ = 0;

	for (i = 0; i < 16; i++) {
		seed1[i] = (uint8_t)(i + 1);
		seed2[i] = (uint8_t)(i + 2);
	}

	for (i = 0; i < n; i++) {
		k[i] = vibefs_dirkey(vibefs_siphash24(seed1, names[i],
		    strlen(names[i])), 0);
		CHECK(k[i] >= VIBEFS_DIRKEY_MIN);
		CHECK((k[i] >> 63) == 0);
		CHECK((k[i] & 0xffff) == 0);
	}
	/* Byte-by-byte names: case matters (R13). */
	for (i = 0; i < n; i++)
		for (j = i + 1; j < n; j++)
			CHECK(k[i] != k[j]);

	/* Another file system (another seed) orders names differently. */
	for (i = 0; i < n; i++)
		if (vibefs_dirkey(vibefs_siphash24(seed2, names[i],
		    strlen(names[i])), 0) != k[i])
			differ++;
	CHECK(differ == (int)n);
}

int
main(void)
{
	test_vectors();
	test_unaligned();
	test_dirkeys();
	return TEST_DONE("test_siphash");
}
