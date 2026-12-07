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
#include "vibefs_label.h"
#include "vibefs_meta.h"

int
vibefs_label_write(struct vibefs_dev *dev, uint64_t part_off, uint64_t pos,
    const struct vibefs_sb *sb, const struct vibefs_member *members,
    uint32_t nmembers)
{
	struct vibefs_sb *lsb;
	struct vibefs_member_block *mb;
	struct vibefs_hdr_members *hm;
	const vibefs_uuid_t *meta_uuid = &sb->sb_hdr.h_fs_id;
	uint64_t gen = vibefs_le64_get(&sb->sb_hdr.h_version);
	uint32_t seed, first, cnt;
	uint8_t *buf;
	unsigned i;
	int error;

	if (nmembers > VIBEFS_MEMBERS_MAX)
		return EINVAL;
	buf = vibefs_os_alloc(VIBEFS_LABEL_SIZE);
	if (buf == NULL)
		return ENOMEM;
	seed = vibefs_meta_crc_seed(meta_uuid);

	lsb = (struct vibefs_sb *)buf;
	memcpy(lsb, sb, sizeof(*lsb));
	vibefs_le64_set(&lsb->sb_hdr.h_self, pos);
	vibefs_hdr_seal(lsb, seed);

	for (i = 1; i < VIBEFS_LABEL_BLOCKS; i++) {
		mb = (struct vibefs_member_block *)(buf + i * VIBEFS_META_SIZE);
		first = (i - 1) * VIBEFS_MEMBERS_PER_BLOCK;
		cnt = nmembers > first ? nmembers - first : 0;
		if (cnt > VIBEFS_MEMBERS_PER_BLOCK)
			cnt = VIBEFS_MEMBERS_PER_BLOCK;
		vibefs_hdr_init(&mb->mb_hdr, VIBEFS_MAGIC_MEMBERS, pos + i, gen,
		    meta_uuid, 0, VIBEFS_T_NONE, 0);
		hm = (struct vibefs_hdr_members *)mb->mb_hdr.h_specific;
		vibefs_le32_set(&hm->hm_first, first);
		vibefs_le16_set(&hm->hm_count, (uint16_t)cnt);
		if (cnt > 0)
			memcpy(mb->mb_members, members + first,
			    cnt * sizeof(*members));
		vibefs_hdr_seal(mb, seed);
	}

	error = vibefs_dev_write(dev, part_off + pos * VIBEFS_META_SIZE, buf,
	    VIBEFS_LABEL_SIZE);
	vibefs_os_free(buf, VIBEFS_LABEL_SIZE);
	return error;
}

static int
zero_bytes(const uint8_t *p, size_t n)
{
	while (n-- > 0)
		if (*p++ != 0)
			return 0;
	return 1;
}

int
vibefs_label_read(struct vibefs_dev *dev, uint64_t part_off, uint64_t pos,
    struct vibefs_sb *sb, struct vibefs_member *members, uint32_t *nmembers,
    int *chk)
{
	const struct vibefs_member_block *mb;
	const struct vibefs_hdr_members *hm;
	vibefs_uuid_t meta_uuid;
	uint32_t seed, first, cnt, total = 0;
	uint8_t *buf;
	unsigned i;
	int error, c;

	*chk = VIBEFS_CHK_OK;
	*nmembers = 0;
	buf = vibefs_os_alloc(VIBEFS_LABEL_SIZE);
	if (buf == NULL)
		return ENOMEM;
	error = vibefs_dev_read(dev, part_off + pos * VIBEFS_META_SIZE, buf,
	    VIBEFS_LABEL_SIZE);
	if (error != 0)
		goto out;
	memcpy(sb, buf, sizeof(*sb));

	/* The superblock names its own file system. */
	meta_uuid = sb->sb_hdr.h_fs_id;
	seed = vibefs_meta_crc_seed(&meta_uuid);
	c = vibefs_hdr_check(buf, seed, VIBEFS_MAGIC_SB, pos, &meta_uuid);
	if (c != VIBEFS_CHK_OK) {
		*chk = c;
		goto out;
	}

	/* Member blocks: same generation, entries packed from block 1. */
	for (i = 1; i < VIBEFS_LABEL_BLOCKS; i++) {
		mb = (const struct vibefs_member_block *)(buf +
		    i * VIBEFS_META_SIZE);
		c = vibefs_hdr_check(mb, seed, VIBEFS_MAGIC_MEMBERS, pos + i,
		    &meta_uuid);
		if (c != VIBEFS_CHK_OK) {
			*chk = c;
			goto out;
		}
		hm = (const struct vibefs_hdr_members *)mb->mb_hdr.h_specific;
		first = vibefs_le32_get(&hm->hm_first);
		cnt = vibefs_le16_get(&hm->hm_count);
		if (vibefs_le64_get(&mb->mb_hdr.h_version) !=
		    vibefs_le64_get(&sb->sb_hdr.h_version) ||
		    first != (i - 1) * VIBEFS_MEMBERS_PER_BLOCK ||
		    cnt > VIBEFS_MEMBERS_PER_BLOCK ||
		    (cnt > 0 && total != first) ||
		    !zero_bytes(hm->hm_reserved, sizeof(hm->hm_reserved)) ||
		    !zero_bytes((const uint8_t *)&mb->mb_members[cnt],
		    (VIBEFS_MEMBERS_PER_BLOCK - cnt) * sizeof(*members))) {
			*chk = VIBEFS_CHK_FIELD;
			goto out;
		}
		if (members != NULL && cnt > 0)
			memcpy(members + first, mb->mb_members,
			    cnt * sizeof(*members));
		total += cnt;
	}
	*nmembers = total;
out:
	vibefs_os_free(buf, VIBEFS_LABEL_SIZE);
	return error;
}
