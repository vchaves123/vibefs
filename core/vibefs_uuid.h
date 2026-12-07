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
 * UUIDs: random generation (version 4), text form and the GPT byte order.
 *
 * vibefs_uuid_t holds the 16 bytes in text (RFC 4122) order. UEFI stores
 * the first three fields of a GUID little-endian, so the GPT conversion
 * swaps bytes 0-3, 4-5 and 6-7.
 */

#ifndef VIBEFS_UUID_H
#define VIBEFS_UUID_H

#include <stdint.h>

#include "vibefs_format.h"

#define VIBEFS_UUID_TEXT_LEN	36	/* without the NUL */

void	vibefs_uuid_generate(vibefs_uuid_t *u);

/* Lower-case text, 37 bytes with the NUL. */
void	vibefs_uuid_format(const vibefs_uuid_t *u,
	    char out[VIBEFS_UUID_TEXT_LEN + 1]);

/* Accepts upper and lower case. Returns 0, or EINVAL. */
int	vibefs_uuid_parse(const char *text, vibefs_uuid_t *u);

void	vibefs_uuid_to_gpt(const vibefs_uuid_t *u, uint8_t gpt[16]);
void	vibefs_uuid_from_gpt(const uint8_t gpt[16], vibefs_uuid_t *u);

int	vibefs_uuid_is_nil(const vibefs_uuid_t *u);
int	vibefs_uuid_equal(const vibefs_uuid_t *a, const vibefs_uuid_t *b);

#endif /* !VIBEFS_UUID_H */
