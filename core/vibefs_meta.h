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
 * Building and checking metadata: the common header, inodes and region
 * bitmaps.
 *
 * "Seal" fills in the checksum of a finished structure; "check" verifies
 * magic, checksum, own address and file system id of one that was read.
 */

#ifndef VIBEFS_META_H
#define VIBEFS_META_H

#include <stdint.h>

#include "vibefs_format.h"
#include "vibefs_os.h"

/* Results of the check functions. */
#define VIBEFS_CHK_OK		0
#define VIBEFS_CHK_MAGIC	1	/* not this kind of structure */
#define VIBEFS_CHK_CRC		2	/* corrupted, or another file system */
#define VIBEFS_CHK_SELF		3	/* written at the wrong place */
#define VIBEFS_CHK_FSID		4	/* fs_id is not our meta_uuid */
#define VIBEFS_CHK_FIELD	5	/* a field is out of range */

const char *vibefs_chk_str(int chk);

/* Common header of a 4 KiB block: everything but the checksum. */
void	vibefs_hdr_init(struct vibefs_hdr *h, uint32_t magic, uint64_t self,
	    uint64_t version, const vibefs_uuid_t *meta_uuid, uint64_t owner,
	    uint16_t type, uint16_t level);
void	vibefs_hdr_seal(void *block, uint32_t seed);
int	vibefs_hdr_check(const void *block, uint32_t seed, uint32_t magic,
	    uint64_t self, const vibefs_uuid_t *meta_uuid);

/* Inodes (512 bytes). */
void	vibefs_inode_seal(struct vibefs_inode *ino, uint32_t seed);
int	vibefs_inode_check(const struct vibefs_inode *ino, uint32_t seed,
	    vibefs_ino_t expected);

/* Timestamps. */
void	vibefs_time_set(struct vibefs_time *t, const struct vibefs_timespec *ts);
void	vibefs_time16_set(struct vibefs_time16 *t,
	    const struct vibefs_timespec *ts);

/*
 * Region bitmaps, kept in memory as the array of bitmap blocks of one
 * region. Block n of the region is bit n % VIBEFS_BITMAP_BITS of bitmap
 * block n / VIBEFS_BITMAP_BITS.
 */
void	vibefs_bitmap_set(struct vibefs_bitmap_block *bm, uint32_t first,
	    uint32_t count);
int	vibefs_bitmap_test(const struct vibefs_bitmap_block *bm, uint32_t n);

#endif /* !VIBEFS_META_H */
