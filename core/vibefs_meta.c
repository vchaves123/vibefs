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

#include "vibefs_crc.h"
#include "vibefs_meta.h"
#include "vibefs_uuid.h"

const char *
vibefs_chk_str(int chk)
{
	switch (chk) {
	case VIBEFS_CHK_OK:
		return "ok";
	case VIBEFS_CHK_MAGIC:
		return "bad magic";
	case VIBEFS_CHK_CRC:
		return "bad checksum";
	case VIBEFS_CHK_SELF:
		return "wrong own address";
	case VIBEFS_CHK_FSID:
		return "belongs to another file system";
	case VIBEFS_CHK_FIELD:
		return "field out of range";
	default:
		return "unknown";
	}
}

void
vibefs_hdr_init(struct vibefs_hdr *h, uint32_t magic, uint64_t self,
    uint64_t version, const vibefs_uuid_t *meta_uuid, uint64_t owner,
    uint16_t type, uint16_t level)
{
	vibefs_le32_set(&h->h_magic, magic);
	vibefs_le32_set(&h->h_crc, 0);
	vibefs_le64_set(&h->h_self, self);
	vibefs_le64_set(&h->h_version, version);
	h->h_fs_id = *meta_uuid;
	vibefs_le64_set(&h->h_owner, owner);
	vibefs_le16_set(&h->h_type, type);
	vibefs_le16_set(&h->h_level, level);
}

void
vibefs_hdr_seal(void *block, uint32_t seed)
{
	struct vibefs_hdr *h = block;

	vibefs_le32_set(&h->h_crc, vibefs_meta_crc(seed, block,
	    VIBEFS_META_SIZE, VIBEFS_CRC_OFF));
}

int
vibefs_hdr_check(const void *block, uint32_t seed, uint32_t magic,
    uint64_t self, const vibefs_uuid_t *meta_uuid)
{
	const struct vibefs_hdr *h = block;

	if (vibefs_le32_get(&h->h_magic) != magic)
		return VIBEFS_CHK_MAGIC;
	if (vibefs_le32_get(&h->h_crc) != vibefs_meta_crc(seed, block,
	    VIBEFS_META_SIZE, VIBEFS_CRC_OFF))
		return VIBEFS_CHK_CRC;
	/* The checksum covers fs_id indirectly; still say which is wrong. */
	if (!vibefs_uuid_equal(&h->h_fs_id, meta_uuid))
		return VIBEFS_CHK_FSID;
	if (vibefs_le64_get(&h->h_self) != self)
		return VIBEFS_CHK_SELF;
	return VIBEFS_CHK_OK;
}

void
vibefs_inode_seal(struct vibefs_inode *ino, uint32_t seed)
{
	vibefs_le32_set(&ino->i_crc, vibefs_meta_crc(seed, ino,
	    VIBEFS_INODE_SIZE, VIBEFS_CRC_OFF));
}

int
vibefs_inode_check(const struct vibefs_inode *ino, uint32_t seed,
    vibefs_ino_t expected)
{
	if (vibefs_le32_get(&ino->i_magic) != VIBEFS_MAGIC_INODE)
		return VIBEFS_CHK_MAGIC;
	if (vibefs_le32_get(&ino->i_crc) != vibefs_meta_crc(seed, ino,
	    VIBEFS_INODE_SIZE, VIBEFS_CRC_OFF))
		return VIBEFS_CHK_CRC;
	if (vibefs_le64_get(&ino->i_ino) != expected)
		return VIBEFS_CHK_SELF;
	return VIBEFS_CHK_OK;
}

void
vibefs_time_set(struct vibefs_time *t, const struct vibefs_timespec *ts)
{
	vibefs_les64_set(&t->t_sec, ts->ts_sec);
	vibefs_le32_set(&t->t_nsec, ts->ts_nsec);
}

void
vibefs_time16_set(struct vibefs_time16 *t, const struct vibefs_timespec *ts)
{
	vibefs_time_set(&t->t_time, ts);
	vibefs_le32_set(&t->t_reserved, 0);
}

void
vibefs_bitmap_set(struct vibefs_bitmap_block *bm, uint32_t first,
    uint32_t count)
{
	uint64_t n, end = (uint64_t)first + count;
	uint32_t bit;

	for (n = first; n < end; n++) {
		bit = (uint32_t)(n % VIBEFS_BITMAP_BITS);
		bm[n / VIBEFS_BITMAP_BITS].bm_bits[bit / 8] |=
		    (uint8_t)(1u << (bit % 8));
	}
}

int
vibefs_bitmap_test(const struct vibefs_bitmap_block *bm, uint32_t n)
{
	uint32_t bit = n % VIBEFS_BITMAP_BITS;

	return (bm[n / VIBEFS_BITMAP_BITS].bm_bits[bit / 8] >> (bit % 8)) & 1;
}
