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
 * The region maps of the disks; see vibefs_dmap.h. No lock of its own:
 * the maps are written by the grow and the removal of a disk, which hold
 * the lock of the labels, and by the mount before anything else runs.
 */

#include "vibefs_crc.h"
#include "vibefs_dmap.h"
#include "vibefs_fsread.h"
#include "vibefs_label.h"
#include "vibefs_meta.h"
#include "vibefs_os.h"

uint32_t
vibefs_dmap_initial(uint64_t nregions)
{
	uint64_t n;

	/* Room for four times the regions, so that the disk can grow. */
	n = (4 * nregions + VIBEFS_RMAP_PER_BLOCK - 1) / VIBEFS_RMAP_PER_BLOCK;
	if (n < VIBEFS_MAP_BLOCKS_MIN)
		n = VIBEFS_MAP_BLOCKS_MIN;
	if (n > VIBEFS_MAP_BLOCKS_MAX / 2)
		n = VIBEFS_MAP_BLOCKS_MAX / 2;
	return (uint32_t)n;
}

uint32_t
vibefs_dmap_nblocks(const struct vibefs_sb *sb)
{
	uint32_t i, n = 0, next = vibefs_le32_get(&sb->sb_map_next);

	for (i = 0; i < next && i < VIBEFS_MAP_EXT_MAX; i++)
		n += vibefs_le32_get(&sb->sb_map_ext[i].mx_blocks);
	return n;
}

int
vibefs_dmap_sb_ok(const struct vibefs_sb *sb, uint64_t part_blocks)
{
	uint32_t i, k, next = vibefs_le32_get(&sb->sb_map_next);
	uint64_t total = 0, end;

	if (next < 1 || next > VIBEFS_MAP_EXT_MAX ||
	    part_blocks < VIBEFS_LABEL_BLOCKS)
		return 0;
	end = vibefs_label_backup_pos(part_blocks);
	for (i = 0; i < next; i++) {
		const struct vibefs_map_ext *x = &sb->sb_map_ext[i];
		uint32_t n = vibefs_le32_get(&x->mx_blocks);

		total += n;
		if (n == 0 || total > VIBEFS_MAP_BLOCKS_MAX)
			return 0;
		for (k = 0; k < 2; k++) {
			uint64_t pos = vibefs_le64_get(k == 0 ? &x->mx_pos :
			    &x->mx_copy);

			if (pos < VIBEFS_REGIONS_START || pos >= end ||
			    n > end - pos)
				return 0;
		}
	}
	return 1;
}

int
vibefs_dmap_where(const struct vibefs_sb *sb, uint32_t b, uint64_t pos[2])
{
	uint32_t i, next = vibefs_le32_get(&sb->sb_map_next);

	for (i = 0; i < next && i < VIBEFS_MAP_EXT_MAX; i++) {
		const struct vibefs_map_ext *x = &sb->sb_map_ext[i];
		uint32_t n = vibefs_le32_get(&x->mx_blocks);

		if (b < n) {
			pos[0] = vibefs_le64_get(&x->mx_pos) + b;
			pos[1] = vibefs_le64_get(&x->mx_copy) + b;
			return 0;
		}
		b -= n;
	}
	return EINVAL;
}

int
vibefs_dmap_add_extent(struct vibefs_sb *sb, uint64_t pos, uint64_t copy,
    uint32_t blocks)
{
	uint32_t next = vibefs_le32_get(&sb->sb_map_next);
	struct vibefs_map_ext *x;

	if (next >= VIBEFS_MAP_EXT_MAX ||
	    (uint64_t)vibefs_dmap_nblocks(sb) + blocks > VIBEFS_MAP_BLOCKS_MAX)
		return EFBIG;
	x = &sb->sb_map_ext[next];
	memset(x, 0, sizeof(*x));
	vibefs_le64_set(&x->mx_pos, pos);
	vibefs_le64_set(&x->mx_copy, copy);
	vibefs_le32_set(&x->mx_blocks, blocks);
	vibefs_le32_set(&sb->sb_map_next, next + 1);
	return 0;
}

void
vibefs_dmap_block_init(struct vibefs_sysfile_block *sf,
    const vibefs_uuid_t *meta_uuid, uint32_t d, uint32_t b)
{
	struct vibefs_hdr_sysfile *hs;

	memset(sf, 0, VIBEFS_META_SIZE);
	/* The address of a map block is its number: both copies are alike. */
	vibefs_hdr_init(&sf->sf_hdr, VIBEFS_MAGIC_SYSFILE, b, 1, meta_uuid, d,
	    VIBEFS_T_REGION_MAP, 0);
	hs = (struct vibefs_hdr_sysfile *)sf->sf_hdr.h_specific;
	vibefs_le32_set(&hs->hs_first, b * VIBEFS_RMAP_PER_BLOCK);
	vibefs_le16_set(&hs->hs_entsize, sizeof(struct vibefs_dmap_entry));
	vibefs_le16_set(&hs->hs_perblock, VIBEFS_RMAP_PER_BLOCK);
}

int
vibefs_dmap_format(struct vibefs_dev *dev, uint64_t part_off,
    const struct vibefs_sb *sb, const vibefs_uuid_t *meta_uuid, uint32_t d,
    unsigned first_ext)
{
	uint32_t next = vibefs_le32_get(&sb->sb_map_next);
	uint32_t seed = vibefs_meta_crc_seed(meta_uuid);
	uint32_t i, j, b = 0;
	struct vibefs_sysfile_block *sf;
	unsigned c;
	int error = 0;

	sf = vibefs_os_alloc(VIBEFS_META_SIZE);
	if (sf == NULL)
		return ENOMEM;
	for (c = 0; c < 2 && error == 0; c++) {
		b = 0;
		for (i = 0; i < next && i < VIBEFS_MAP_EXT_MAX && error == 0;
		    i++) {
			const struct vibefs_map_ext *x = &sb->sb_map_ext[i];
			uint64_t pos = vibefs_le64_get(c == 0 ? &x->mx_pos :
			    &x->mx_copy);
			uint32_t n = vibefs_le32_get(&x->mx_blocks);

			for (j = 0; j < n && i >= first_ext && error == 0;
			    j++) {
				vibefs_dmap_block_init(sf, meta_uuid, d, b + j);
				vibefs_hdr_seal(sf, seed);
				error = vibefs_dev_write(dev, part_off +
				    (pos + j) * VIBEFS_META_SIZE, sf,
				    VIBEFS_META_SIZE);
			}
			b += n;
		}
		if (error == 0)
			error = vibefs_dev_flush(dev);
	}
	vibefs_os_free(sf, VIBEFS_META_SIZE);
	return error;
}

static int
block_check(const struct vibefs_fs *fs, const struct vibefs_sysfile_block *sf,
    uint32_t d, uint32_t b)
{
	const struct vibefs_hdr_sysfile *hs =
	    (const struct vibefs_hdr_sysfile *)sf->sf_hdr.h_specific;
	int chk;

	chk = vibefs_hdr_check(sf, fs->fs_seed, VIBEFS_MAGIC_SYSFILE, b,
	    &fs->fs_meta);
	if (chk != VIBEFS_CHK_OK)
		return chk;
	if (vibefs_le64_get(&sf->sf_hdr.h_owner) != d ||
	    vibefs_le16_get(&sf->sf_hdr.h_type) != VIBEFS_T_REGION_MAP ||
	    vibefs_le32_get(&hs->hs_first) !=
	    (uint64_t)b * VIBEFS_RMAP_PER_BLOCK ||
	    vibefs_le16_get(&hs->hs_entsize) !=
	    sizeof(struct vibefs_dmap_entry) ||
	    vibefs_le16_get(&hs->hs_perblock) != VIBEFS_RMAP_PER_BLOCK)
		return VIBEFS_CHK_FIELD;
	return VIBEFS_CHK_OK;
}

int
vibefs_dmap_look(struct vibefs_fs *fs, uint32_t d, uint32_t b,
    struct vibefs_dmap_look *l)
{
	uint64_t pos[2];
	int c, ok[2], error;

	error = vibefs_dmap_where(&fs->fs_disks[d].fd_sb, b, pos);
	if (error != 0)
		return error;
	for (c = 0; c < 2; c++) {
		l->dl_err[c] = vibefs_fs_disk_read(fs, d, pos[c],
		    &l->dl_sf[c]);
		l->dl_chk[c] = l->dl_err[c] == 0 ?
		    block_check(fs, &l->dl_sf[c], d, b) : -1;
		ok[c] = l->dl_chk[c] == VIBEFS_CHK_OK;
	}
	l->dl_win = !ok[0] || (ok[1] && vibefs_le64_get(
	    &l->dl_sf[1].sf_hdr.h_version) > vibefs_le64_get(
	    &l->dl_sf[0].sf_hdr.h_version));
	if (ok[0] || ok[1])
		return 0;
	if (l->dl_err[0] != 0 && l->dl_err[1] != 0)
		return l->dl_err[0];
	return EBADMSG;
}

/* Writes a block of the map of disk d, both copies, with a new version. */
static int
block_write(struct vibefs_fs *fs, uint32_t d, uint32_t b,
    struct vibefs_sysfile_block *sf)
{
	uint64_t pos[2];
	int c, error;

	error = vibefs_dmap_where(&fs->fs_disks[d].fd_sb, b, pos);
	vibefs_le64_set(&sf->sf_hdr.h_version,
	    vibefs_le64_get(&sf->sf_hdr.h_version) + 1);
	vibefs_hdr_seal(sf, fs->fs_seed);
	for (c = 0; c < 2 && error == 0; c++) {
		error = vibefs_fs_disk_write(fs, d, pos[c], sf);
		if (error == 0)
			error = vibefs_fs_disk_flush(fs, d);
	}
	return error;
}

static int
live(const struct vibefs_rmap_entry *map, uint32_t n, uint32_t q, uint32_t d)
{
	return q < n && (map[q].rm_state == VIBEFS_REGION_ACTIVE ||
	    map[q].rm_state == VIBEFS_REGION_DRAINING ||
	    map[q].rm_state == VIBEFS_REGION_MOVING) &&
	    vibefs_le32_get(&map[q].rm_dev) == d;
}

/* The slot that says what e says about region q; the sequence is zero. */
static void
slot_make(struct vibefs_dmap_entry *s, uint32_t q,
    const struct vibefs_rmap_entry *e)
{
	memset(s, 0, sizeof(*s));
	vibefs_le32_set(&s->de_region, q);
	s->de_size = e->rm_size;
	s->de_pos = e->rm_pos;
	s->de_state = e->rm_state;
	s->de_type = e->rm_type;
	if (e->rm_state == VIBEFS_REGION_MOVING)
		vibefs_le16_set(&s->de_moving_dev,
		    (uint16_t)vibefs_moving_dev(e));
	s->de_progress = e->rm_progress;
}

#define BIT_TEST(v, i)	((v)[(i) / 8] & (1u << ((i) % 8)))
#define BIT_SET(v, i)	((v)[(i) / 8] |= (uint8_t)(1u << ((i) % 8)))

/*
 * One pass over the map of disk d. SYNC_UPDATE brings the slots of
 * regions that stay up to date; SYNC_ADD puts the others in free slots;
 * SYNC_DROP frees the slots that count for nothing. done has a bit for
 * each region that has a slot.
 */
enum { SYNC_UPDATE, SYNC_ADD, SYNC_DROP };

static int
sync_pass(struct vibefs_fs *fs, const struct vibefs_rmap_entry *map,
    uint32_t n, uint32_t d, int pass, uint8_t *done, uint32_t *nextp,
    struct vibefs_dmap_look *l)
{
	uint32_t nb = vibefs_dmap_nblocks(&fs->fs_disks[d].fd_sb);
	struct vibefs_dmap_entry s;
	uint32_t b, i, q;
	int error, changed;

	for (b = 0; b < nb; b++) {
		error = vibefs_dmap_look(fs, d, b, l);
		if (error != 0)
			return error;
		struct vibefs_sysfile_block *sf = &l->dl_sf[l->dl_win];

		changed = 0;
		for (i = 0; i < VIBEFS_RMAP_PER_BLOCK; i++) {
			struct vibefs_dmap_entry *e = &sf->sf_u.dmap[i];

			q = vibefs_le32_get(&e->de_region);
			if (pass == SYNC_ADD) {
				if (e->de_state != VIBEFS_REGION_UNUSED)
					continue;
				while (*nextp < n && (!live(map, n, *nextp, d) ||
				    BIT_TEST(done, *nextp)))
					(*nextp)++;
				if (*nextp == n)
					break;
				slot_make(e, *nextp, &map[*nextp]);
				vibefs_le32_set(&e->de_seq, ++fs->fs_map_seq);
				BIT_SET(done, *nextp);
				changed = 1;
				continue;
			}
			if (e->de_state == VIBEFS_REGION_UNUSED)
				continue;
			if (!live(map, n, q, d) || BIT_TEST(done, q)) {
				if (pass == SYNC_DROP) {
					memset(e, 0, sizeof(*e));
					changed = 1;
				}
				continue;
			}
			BIT_SET(done, q);
			if (pass != SYNC_UPDATE)
				continue;
			slot_make(&s, q, &map[q]);
			s.de_seq = e->de_seq;
			if (memcmp(&s, e, sizeof(s)) == 0)
				continue;
			vibefs_le32_set(&s.de_seq, ++fs->fs_map_seq);
			*e = s;
			changed = 1;
		}
		if (changed) {
			error = block_write(fs, d, b, sf);
			if (error != 0)
				return error;
		}
	}
	return 0;
}

int
vibefs_dmap_sync(struct vibefs_fs *fs, const struct vibefs_rmap_entry *map,
    uint32_t n)
{
	size_t bytes = (size_t)n / 8 + 1;
	struct vibefs_dmap_look *l;
	uint8_t *done;
	uint32_t d, next, q;
	int error = 0;

	l = vibefs_os_alloc(sizeof(*l));
	done = vibefs_os_alloc(bytes);
	if (l == NULL || done == NULL) {
		error = ENOMEM;
		goto out;
	}
	for (d = 0; d < fs->fs_ndisks && error == 0; d++) {
		if (fs->fs_disks[d].fd_dev == NULL)
			continue;
		memset(done, 0, bytes);
		error = sync_pass(fs, map, n, d, SYNC_UPDATE, done, NULL, l);
		next = 0;
		if (error == 0)
			error = sync_pass(fs, map, n, d, SYNC_ADD, done, &next,
			    l);
		if (error != 0)
			break;
		for (q = next; q < n; q++)
			if (live(map, n, q, d) && !BIT_TEST(done, q)) {
				vibefs_os_log(VIBEFS_LOG_ERR, "the region map "
				    "of disk %u is full", d);
				error = ENOSPC;
				break;
			}
	}
	/* Everything new is written: now what is left over goes. */
	for (d = 0; d < fs->fs_ndisks && error == 0; d++) {
		if (fs->fs_disks[d].fd_dev == NULL)
			continue;
		memset(done, 0, bytes);
		error = sync_pass(fs, map, n, d, SYNC_DROP, done, NULL, l);
	}
out:
	if (done != NULL)
		vibefs_os_free(done, bytes);
	if (l != NULL)
		vibefs_os_free(l, sizeof(*l));
	return error;
}

int
vibefs_dmap_repair(struct vibefs_fs *fs, uint32_t *fixed)
{
	struct vibefs_dmap_look *l;
	uint32_t d, b, nb;
	uint64_t pos[2];
	int c, error = 0, e;

	*fixed = 0;
	l = vibefs_os_alloc(sizeof(*l));
	if (l == NULL)
		return ENOMEM;
	for (d = 0; d < fs->fs_ndisks; d++) {
		if (fs->fs_disks[d].fd_dev == NULL)
			continue;
		nb = vibefs_dmap_nblocks(&fs->fs_disks[d].fd_sb);
		for (b = 0; b < nb; b++) {
			e = vibefs_dmap_look(fs, d, b, l);
			if (e == 0)
				e = vibefs_dmap_where(&fs->fs_disks[d].fd_sb,
				    b, pos);
			if (e != 0) {
				if (error == 0)
					error = e;
				continue;
			}
			c = !l->dl_win;
			if (l->dl_chk[c] == VIBEFS_CHK_OK && memcmp(
			    &l->dl_sf[c], &l->dl_sf[l->dl_win],
			    VIBEFS_META_SIZE) == 0)
				continue;
			e = vibefs_fs_disk_write(fs, d, pos[c],
			    &l->dl_sf[l->dl_win]);
			if (e == 0)
				e = vibefs_fs_disk_flush(fs, d);
			if (e == 0)
				(*fixed)++;
			else if (error == 0)
				error = e;
		}
	}
	vibefs_os_free(l, sizeof(*l));
	return error;
}

uint32_t
vibefs_dmap_room(struct vibefs_fs *fs, const struct vibefs_rmap_entry *map,
    uint32_t n, uint32_t d)
{
	uint64_t cap = (uint64_t)vibefs_dmap_nblocks(&fs->fs_disks[d].fd_sb) *
	    VIBEFS_RMAP_PER_BLOCK;
	uint32_t q, used = 0;

	for (q = 0; q < n; q++)
		used += live(map, n, q, d);
	return cap > used ? (uint32_t)(cap - used) : 0;
}
