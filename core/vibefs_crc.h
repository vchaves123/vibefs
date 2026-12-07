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
 * Checksums.
 *
 * CRC32C (Castagnoli) protects every Vibe FS structure. CRC-32 (IEEE
 * 802.3) is only used for the GPT, as UEFI requires.
 *
 * The *_update functions work on the raw register: start from
 * VIBEFS_CRC_INIT, feed any number of pieces, and invert the result at
 * the end. The plain functions do the whole computation at once.
 */

#ifndef VIBEFS_CRC_H
#define VIBEFS_CRC_H

#include <stddef.h>
#include <stdint.h>

#include "vibefs_format.h"

#define VIBEFS_CRC_INIT		0xffffffffu

uint32_t vibefs_crc32c_update(uint32_t crc, const void *buf, size_t len);
uint32_t vibefs_crc32c(const void *buf, size_t len);

uint32_t vibefs_crc32_ieee_update(uint32_t crc, const void *buf, size_t len);
uint32_t vibefs_crc32_ieee(const void *buf, size_t len);

/*
 * Checksum of a Vibe FS structure (appendix A.1):
 *
 *	CRC32C(meta_uuid || structure with the checksum field as zero)
 *
 * vibefs_meta_crc_seed() returns the register after the meta_uuid; it is
 * computed once per mount. vibefs_meta_crc() never modifies the buffer:
 * the four bytes at crc_off are fed to the CRC as zeros.
 */
uint32_t vibefs_meta_crc_seed(const vibefs_uuid_t *meta_uuid);
uint32_t vibefs_meta_crc(uint32_t seed, const void *buf, size_t len,
    size_t crc_off);

/* The checksum field is at offset 4 in the common header and the inode. */
#define VIBEFS_CRC_OFF		4

#endif /* !VIBEFS_CRC_H */
