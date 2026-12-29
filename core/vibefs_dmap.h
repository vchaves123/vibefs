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
 * The region maps, one for each disk ("Per-disk region maps" in
 * docs/architecture.md).
 *
 * The map of a disk is a list of blocks of 126 slots, in the extents
 * that the label of the disk lists (by physical position): the first in
 * the region at the first region position of the disk, the others, made
 * when the disk grew past its map, outside of every region. Each block
 * has two copies, at the two places of its extent; they are the same
 * bytes. A block is written to the first copy, flushed, then to the
 * second, flushed, and read from both: the valid one with the higher
 * version counts.
 *
 * A slot holds a region of the disk, or nothing. Of two slots with one
 * region number (a region moving between disks), the one with the higher
 * sequence counts.
 */

#ifndef VIBEFS_DMAP_H
#define VIBEFS_DMAP_H

#include <stdint.h>

#include "vibefs_format.h"
#include "vibefs_os.h"

struct vibefs_fs;

/* Where the first region of a disk starts; dpb: blocks of a data block. */
static inline uint64_t
vibefs_dmap_first_pos(uint32_t dpb)
{
	return dpb > VIBEFS_REGIONS_START ? dpb : VIBEFS_REGIONS_START;
}

/* Blocks of each copy of the map made for a disk of nregions regions. */
uint32_t vibefs_dmap_initial(uint64_t nregions);

/* Blocks of one copy of the map of the disk whose label part is in sb. */
uint32_t vibefs_dmap_nblocks(const struct vibefs_sb *sb);

/* Are the extents possible in a partition of part_blocks blocks? */
int	vibefs_dmap_sb_ok(const struct vibefs_sb *sb, uint64_t part_blocks);

/* The two places of block b of the map; EINVAL past its end. */
int	vibefs_dmap_where(const struct vibefs_sb *sb, uint32_t b,
	    uint64_t pos[2]);

/* The header of block b of the map of disk d: an empty block, not sealed. */
void	vibefs_dmap_block_init(struct vibefs_sysfile_block *sf,
	    const vibefs_uuid_t *meta_uuid, uint32_t d, uint32_t b);

/* What adds an extent to the label part of sb; EFBIG if there is no room. */
int	vibefs_dmap_add_extent(struct vibefs_sb *sb, uint64_t pos,
	    uint64_t copy, uint32_t blocks);

/*
 * Writes empty blocks, both copies, of the extents from the given one on
 * of the map of disk d, on the device whose partition starts at part_off.
 * The first copies are on stable storage before the second ones are
 * written.
 */
int	vibefs_dmap_format(struct vibefs_dev *dev, uint64_t part_off,
	    const struct vibefs_sb *sb, const vibefs_uuid_t *meta_uuid,
	    uint32_t d, unsigned first_ext);

/* Both copies of one block of a map. 8 KiB and more: allocate it. */
struct vibefs_dmap_look {
	struct vibefs_sysfile_block dl_sf[2];
	int		dl_err[2];	/* errno of reading copy c */
	int		dl_chk[2];	/* VIBEFS_CHK_* */
	int		dl_win;		/* the copy that counts */
};

/*
 * Reads block b of the map of disk d. 0, the errno of the read if neither
 * copy can be read, or EBADMSG if neither is good.
 */
int	vibefs_dmap_look(struct vibefs_fs *fs, uint32_t d, uint32_t b,
	    struct vibefs_dmap_look *l);

/*
 * Makes the maps of the disks that are there say what map[] says (n
 * entries, by region number): first every entry that is new or changed,
 * with a sequence higher than any before, then the removal of the slots
 * that no longer count. A region that changes disks is so in one map or
 * the other at every instant. ENOSPC if a map has no free slot.
 */
int	vibefs_dmap_sync(struct vibefs_fs *fs,
	    const struct vibefs_rmap_entry *map, uint32_t n);

/*
 * Rewrites the copy of each map block that is bad or older. *fixed counts
 * them.
 */
int	vibefs_dmap_repair(struct vibefs_fs *fs, uint32_t *fixed);

/* Regions that the map of disk d still has room for, given map[]. */
uint32_t vibefs_dmap_room(struct vibefs_fs *fs,
	    const struct vibefs_rmap_entry *map, uint32_t n, uint32_t d);

#endif /* !VIBEFS_DMAP_H */
