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

#include "vibefs_os.h"
#include "vibefs_uuid.h"

/* Byte index of each pair of hex digits in the text form. */
static const uint8_t text_pos[16] = {
	0, 2, 4, 6, 9, 11, 14, 16, 19, 21, 24, 26, 28, 30, 32, 34
};

/* Text order to GPT order, and back: the same permutation. */
static const uint8_t gpt_swap[16] = {
	3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15
};

void
vibefs_uuid_generate(vibefs_uuid_t *u)
{
	vibefs_os_random(u->b, sizeof(u->b));
	u->b[6] = (uint8_t)((u->b[6] & 0x0f) | 0x40);	/* version 4 */
	u->b[8] = (uint8_t)((u->b[8] & 0x3f) | 0x80);	/* RFC 4122 variant */
}

void
vibefs_uuid_format(const vibefs_uuid_t *u, char out[VIBEFS_UUID_TEXT_LEN + 1])
{
	static const char hex[] = "0123456789abcdef";
	int i;

	for (i = 0; i < VIBEFS_UUID_TEXT_LEN; i++)
		out[i] = '-';
	for (i = 0; i < 16; i++) {
		out[text_pos[i]] = hex[u->b[i] >> 4];
		out[text_pos[i] + 1] = hex[u->b[i] & 0x0f];
	}
	out[VIBEFS_UUID_TEXT_LEN] = '\0';
}

static int
hexdigit(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

int
vibefs_uuid_parse(const char *text, vibefs_uuid_t *u)
{
	vibefs_uuid_t tmp;
	int i, hi, lo;

	for (i = 0; i < VIBEFS_UUID_TEXT_LEN; i++)
		if (text[i] == '\0')
			return EINVAL;
	if (text[VIBEFS_UUID_TEXT_LEN] != '\0' || text[8] != '-' ||
	    text[13] != '-' || text[18] != '-' || text[23] != '-')
		return EINVAL;
	for (i = 0; i < 16; i++) {
		hi = hexdigit(text[text_pos[i]]);
		lo = hexdigit(text[text_pos[i] + 1]);
		if (hi < 0 || lo < 0)
			return EINVAL;
		tmp.b[i] = (uint8_t)(hi << 4 | lo);
	}
	*u = tmp;
	return 0;
}

void
vibefs_uuid_to_gpt(const vibefs_uuid_t *u, uint8_t gpt[16])
{
	int i;

	for (i = 0; i < 16; i++)
		gpt[i] = u->b[gpt_swap[i]];
}

void
vibefs_uuid_from_gpt(const uint8_t gpt[16], vibefs_uuid_t *u)
{
	int i;

	for (i = 0; i < 16; i++)
		u->b[gpt_swap[i]] = gpt[i];
}

int
vibefs_uuid_is_nil(const vibefs_uuid_t *u)
{
	int i;

	for (i = 0; i < 16; i++)
		if (u->b[i] != 0)
			return 0;
	return 1;
}

int
vibefs_uuid_equal(const vibefs_uuid_t *a, const vibefs_uuid_t *b)
{
	int i;

	for (i = 0; i < 16; i++)
		if (a->b[i] != b->b[i])
			return 0;
	return 1;
}
