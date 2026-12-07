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
 * UUID tests: text form, GPT byte order (with the Vibe FS partition type
 * and a well-known UEFI GUID), and random version 4 generation.
 */

#include <string.h>

#include "vibefs_os.h"
#include "vibefs_uuid.h"
#include "vibefs_test.h"

static void
test_text(void)
{
	vibefs_uuid_t u, v;
	char text[VIBEFS_UUID_TEXT_LEN + 1];

	CHECK(vibefs_uuid_parse(VIBEFS_GPT_TYPE_TEXT, &u) == 0);
	CHECK(u.b[0] == 0x34 && u.b[1] == 0x0c && u.b[15] == 0xd5);
	vibefs_uuid_format(&u, text);
	CHECK(strcmp(text, "340ce0fb-831e-4607-98eb-45a4eb1cb6d5") == 0);
	CHECK(vibefs_uuid_parse(text, &v) == 0);
	CHECK(vibefs_uuid_equal(&u, &v));

	/* Malformed text is refused and leaves the output alone. */
	memset(&v, 0x11, sizeof(v));
	CHECK(vibefs_uuid_parse("", &v) == EINVAL);
	CHECK(vibefs_uuid_parse("340CE0FB-831E-4607-98EB-45A4EB1CB6D", &v) ==
	    EINVAL);
	CHECK(vibefs_uuid_parse("340CE0FB-831E-4607-98EB-45A4EB1CB6D5X", &v) ==
	    EINVAL);
	CHECK(vibefs_uuid_parse("340CE0FB0831E-4607-98EB-45A4EB1CB6D5", &v) ==
	    EINVAL);
	CHECK(vibefs_uuid_parse("340CE0FB-831E-4607-98EB-45A4EB1CB6DG", &v) ==
	    EINVAL);
	CHECK(v.b[0] == 0x11 && v.b[15] == 0x11);

	memset(&v, 0, sizeof(v));
	CHECK(vibefs_uuid_is_nil(&v));
	CHECK(!vibefs_uuid_is_nil(&u));
}

static void
test_gpt(void)
{
	/* The Vibe FS type, as stored in a GPT entry. */
	static const uint8_t vibefs_type[16] = {
	    0xfb, 0xe0, 0x0c, 0x34, 0x1e, 0x83, 0x07, 0x46,
	    0x98, 0xeb, 0x45, 0xa4, 0xeb, 0x1c, 0xb6, 0xd5 };
	/* EFI System Partition, C12A7328-F81F-11D2-BA4B-00A0C93EC93B. */
	static const uint8_t esp[16] = {
	    0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
	    0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b };
	vibefs_uuid_t u, v;
	uint8_t g[16];

	CHECK(vibefs_uuid_parse(VIBEFS_GPT_TYPE_TEXT, &u) == 0);
	vibefs_uuid_to_gpt(&u, g);
	CHECK(memcmp(g, vibefs_type, 16) == 0);
	vibefs_uuid_from_gpt(g, &v);
	CHECK(vibefs_uuid_equal(&u, &v));

	CHECK(vibefs_uuid_parse("C12A7328-F81F-11D2-BA4B-00A0C93EC93B", &u) ==
	    0);
	vibefs_uuid_to_gpt(&u, g);
	CHECK(memcmp(g, esp, 16) == 0);
}

#define NGEN	256

static void
test_generate(void)
{
	static vibefs_uuid_t u[NGEN];
	int i, j, dup = 0, badbits = 0;

	for (i = 0; i < NGEN; i++) {
		vibefs_uuid_generate(&u[i]);
		if ((u[i].b[6] >> 4) != 4 || (u[i].b[8] >> 6) != 2)
			badbits++;
	}
	CHECK(badbits == 0);
	for (i = 0; i < NGEN; i++)
		for (j = i + 1; j < NGEN; j++)
			if (vibefs_uuid_equal(&u[i], &u[j]))
				dup++;
	CHECK(dup == 0);
}

int
main(void)
{
	test_text();
	test_gpt();
	test_generate();
	return TEST_DONE("test_uuid");
}
