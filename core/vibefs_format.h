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
 * Vibe FS on-disk format, version 1.
 *
 * This header implements appendix A of docs/architecture.md field by
 * field. Section numbers in the comments (A.n) refer to that appendix;
 * if the two ever disagree, the specification wins.
 *
 * All integers are little-endian and use the byte types of
 * vibefs_endian.h, so every structure has alignment 1 and no implicit
 * padding. The size of every structure and the offset of every field are
 * checked at compile time at the end of this file.
 */

#ifndef VIBEFS_FORMAT_H
#define VIBEFS_FORMAT_H

#include <stddef.h>
#include <stdint.h>

#include "vibefs_endian.h"

/*
 * Basic types (A.1).
 */

/* UUID, 16 bytes in RFC 4122 (text) order. Mixed order only in the GPT. */
typedef struct { uint8_t b[16]; } vibefs_uuid_t;

/* Timestamp: signed seconds since 1970 and nanoseconds, 12 bytes. */
struct vibefs_time {
	vibefs_le64_t	t_sec;		/* signed */
	vibefs_le32_t	t_nsec;
};

/* Timestamp padded to 16 bytes, used outside the inode. */
struct vibefs_time16 {
	struct vibefs_time t_time;
	vibefs_le32_t	t_reserved;
};

/*
 * Units and limits.
 */

#define VIBEFS_FORMAT_VERSION	1

#define VIBEFS_META_SHIFT	12
#define VIBEFS_META_SIZE	(1u << VIBEFS_META_SHIFT)	/* 4 KiB */

#define VIBEFS_DATA_SHIFT_MIN	12				/* 4 KiB */
#define VIBEFS_DATA_SHIFT_MAX	24				/* 16 MiB */
#define VIBEFS_REGION_SHIFT_MIN	28				/* 256 MiB */
#define VIBEFS_REGION_SHIFT_MAX	36				/* 64 GiB */
#define VIBEFS_REGION_SHIFT_DEF	30				/* 1 GiB */
#define VIBEFS_REGION_MIN_DATA_BLOCKS	64

#define VIBEFS_INODE_SHIFT	9
#define VIBEFS_INODE_SIZE	(1u << VIBEFS_INODE_SHIFT)	/* 512 */
#define VIBEFS_INODE_HDR_SIZE	192
#define VIBEFS_INODE_DATA_SIZE	320
#define VIBEFS_INODES_PER_BLOCK	(VIBEFS_META_SIZE / VIBEFS_INODE_SIZE)
#define VIBEFS_INODE_GROUP	64		/* inodes per group */
#define VIBEFS_INODE_GROUP_BLOCKS \
	(VIBEFS_INODE_GROUP / VIBEFS_INODES_PER_BLOCK)

#define VIBEFS_HDR_SIZE		64		/* common header */
#define VIBEFS_PAYLOAD_SIZE	(VIBEFS_META_SIZE - VIBEFS_HDR_SIZE)

#define VIBEFS_FS_NAME_MAX	29		/* fits "vibefs:" in GPT */
#define VIBEFS_FS_NAME_FIELD	32
#define VIBEFS_NAME_MAX		255		/* directory entry */
/* Most 4 KiB blocks an inode can have; past it the inode is damaged. */
#define VIBEFS_IBLOCKS_MAX	(1ull << 50)
#define VIBEFS_SUBVOL_NAME_MAX	64
#define VIBEFS_SUBVOL_MNT_MAX	1023
#define VIBEFS_SUBVOL_OPTS_MAX	255
#define VIBEFS_FREEZE_TEXT_MAX	64
#define VIBEFS_HOSTNAME_FIELD	64
#define VIBEFS_NODE_NAME_FIELD	64

#define VIBEFS_BT_RECORD_MAX	2000		/* largest leaf record */
#define VIBEFS_HB_SLOTS_DEF	64		/* heartbeat slots at newfs */
#define VIBEFS_LOG_MIN		(32ull << 20)
#define VIBEFS_LOG_MAX		(1ull << 30)

/*
 * Disk layout (A.3, A.15). Positions are in 4 KiB blocks from the start
 * of the partition, unless they say otherwise.
 */
#define VIBEFS_PART_START_BYTES	(1ull << 20)	/* partition at 1 MiB */
#define VIBEFS_LABEL_BLOCKS	16		/* 64 KiB */
#define VIBEFS_LABEL_SIZE	(VIBEFS_LABEL_BLOCKS * VIBEFS_META_SIZE)
#define VIBEFS_LABEL_PRIMARY	16		/* at 64 KiB */
#define VIBEFS_REGIONS_START	256		/* first region at 1 MiB */
/*
 * Most regions a file system can have, retired ones included: 4 PiB with
 * regions of 1 GiB, 256 PiB with the largest. What is on a disk past it is
 * not believed (the region map and the allocator are sized by it).
 */
#define VIBEFS_NREGIONS_MAX	(1u << 22)
#define VIBEFS_REGION_ALIGN_BYTES (1ull << 20)	/* or data block, if larger */

/*
 * Magics (A.2): four ASCII characters, stored in this order.
 */
#define VIBEFS_MAGIC4(a, b, c, d) \
	((uint32_t)(a) | (uint32_t)(b) << 8 | \
	 (uint32_t)(c) << 16 | (uint32_t)(d) << 24)

#define VIBEFS_MAGIC_SB		VIBEFS_MAGIC4('V', 'I', 'B', 'E')
#define VIBEFS_MAGIC_MEMBERS	VIBEFS_MAGIC4('V', 'M', 'E', 'M')
#define VIBEFS_MAGIC_REGION	VIBEFS_MAGIC4('V', 'R', 'E', 'G')
#define VIBEFS_MAGIC_BITMAP	VIBEFS_MAGIC4('V', 'B', 'M', 'P')
#define VIBEFS_MAGIC_BTNODE	VIBEFS_MAGIC4('V', 'B', 'T', 'N')
#define VIBEFS_MAGIC_SYSFILE	VIBEFS_MAGIC4('V', 'S', 'Y', 'S')
#define VIBEFS_MAGIC_IMAP	VIBEFS_MAGIC4('V', 'I', 'M', 'P')
#define VIBEFS_MAGIC_INODE	VIBEFS_MAGIC4('V', 'I', 'N', 'O')
#define VIBEFS_MAGIC_HEARTBEAT	VIBEFS_MAGIC4('V', 'H', 'B', 'T')

/*
 * Block addresses and inode numbers (A.1). Zero means "none".
 */
typedef uint64_t vibefs_baddr_t;
typedef uint64_t vibefs_ino_t;

static inline vibefs_baddr_t
vibefs_baddr(uint32_t region, uint32_t block)
{
	return (uint64_t)region << 32 | block;
}

static inline uint32_t
vibefs_baddr_region(vibefs_baddr_t a)
{
	return (uint32_t)(a >> 32);
}

static inline uint32_t
vibefs_baddr_block(vibefs_baddr_t a)
{
	return (uint32_t)a;
}

/*
 * An inode number is a position in the inode file, not a place on disk:
 * the inode map says where each chunk of 64 inodes is (vibefs_imap.h).
 * Of the address, the number only fixes the slot in the block.
 */
#define VIBEFS_INO_SLOT(ino)	((unsigned)((ino) % VIBEFS_INODES_PER_BLOCK))
/* The first inode of the block that holds ino. */
#define VIBEFS_INO_FIRST(ino)	((ino) - VIBEFS_INO_SLOT(ino))

/*
 * Common header of every 4 KiB metadata block except inode blocks (A.2).
 */
struct vibefs_hdr {
	vibefs_le32_t	h_magic;
	vibefs_le32_t	h_crc;
	vibefs_le64_t	h_self;		/* own address; label: position */
	vibefs_le64_t	h_version;	/* label: superblock generation */
	vibefs_uuid_t	h_fs_id;	/* meta_uuid */
	vibefs_le64_t	h_owner;
	vibefs_le16_t	h_type;		/* VIBEFS_T_* */
	vibefs_le16_t	h_level;	/* tree level, 0 = leaf */
	uint8_t		h_specific[12];	/* depends on the magic */
};

/* h_type values. */
#define VIBEFS_T_NONE		0
#define VIBEFS_T_EXTENTS	1
#define VIBEFS_T_DIR		2
#define VIBEFS_T_INODE_GROUPS	3
#define VIBEFS_T_SUBVOLS	4
#define VIBEFS_T_ORPHANS	5
#define VIBEFS_T_XATTR		6	/* reserved */
#define VIBEFS_T_DEADLIST	7	/* reserved, snapshots */
#define VIBEFS_T_IMAP		8	/* block of the inode map */
#define VIBEFS_T_REGION_MAP	16
#define VIBEFS_T_FREE_SUMMARY	17
#define VIBEFS_T_DEVICES	18
#define VIBEFS_T_LOGS		19
#define VIBEFS_T_NODES		20
#define VIBEFS_T_IMAP_INDEX	21	/* system file: the map index */
#define VIBEFS_T_IMAP_NODE	22	/* a node of the map index */

/* h_specific of label member blocks (A.5). */
struct vibefs_hdr_members {
	vibefs_le32_t	hm_first;	/* index of the first entry */
	vibefs_le16_t	hm_count;	/* entries in this block */
	uint8_t		hm_reserved[6];
};

/* h_specific of vector system file blocks (A.8). */
struct vibefs_hdr_sysfile {
	vibefs_le32_t	hs_first;	/* index of the first entry */
	vibefs_le16_t	hs_entsize;	/* entry size */
	vibefs_le16_t	hs_perblock;	/* entries per block */
	vibefs_le32_t	hs_reserved;
};

/* h_specific of bitmap blocks (A.7). */
struct vibefs_hdr_bitmap {
	vibefs_le32_t	hb_first;	/* region block of the first bit */
	uint8_t		hb_reserved[8];
};

/* h_specific of B+ tree nodes (A.12). */
struct vibefs_hdr_btree {
	vibefs_le16_t	hn_nitems;
	vibefs_le16_t	hn_data_start;	/* leaves: start of the records */
	uint8_t		hn_reserved[8];
};

/*
 * Superblock (A.4): block 0 of each label. Shared fields come first; the
 * part from offset 1024 belongs to the disk that holds the label.
 */
struct vibefs_sb {
	struct vibefs_hdr sb_hdr;

	/* Identity. */
	vibefs_le32_t	sb_format;		/* VIBEFS_FORMAT_VERSION */
	vibefs_le32_t	sb_reserved0;
	vibefs_uuid_t	sb_fs_uuid;
	uint8_t		sb_name[VIBEFS_FS_NAME_FIELD];
	struct vibefs_time16 sb_ctime;

	/* Geometry, as log2 of the size in bytes. */
	uint8_t		sb_meta_shift;
	uint8_t		sb_data_shift;
	uint8_t		sb_region_shift;
	uint8_t		sb_inode_shift;
	vibefs_le32_t	sb_reserved1;

	/* Features. */
	vibefs_le64_t	sb_compat;
	vibefs_le64_t	sb_ro_compat;
	vibefs_le64_t	sb_incompat;

	/* Roots: inode numbers of the system files. */
	vibefs_le64_t	sb_grow_seq;		/* grows committed */
	vibefs_le64_t	sb_free_summary;
	vibefs_le64_t	sb_devices;
	vibefs_le64_t	sb_subvols;
	vibefs_le64_t	sb_orphans;
	vibefs_le64_t	sb_logs;
	vibefs_le64_t	sb_nodes;
	vibefs_le64_t	sb_heartbeat;
	vibefs_le64_t	sb_quotas;		/* reserved */
	/* The inode file (see vibefs_imap.h). */
	vibefs_le64_t	sb_inode_chunk0;	/* first block of chunk 0 */
	vibefs_le64_t	sb_imap;		/* inode of the map index */

	/* State. */
	vibefs_le32_t	sb_state;		/* VIBEFS_SB_* */
	vibefs_le32_t	sb_ndisks;
	vibefs_le32_t	sb_nregions;		/* region map length */
	vibefs_le32_t	sb_reserved3;
	vibefs_le64_t	sb_inode_gen;		/* global generation counter */
	uint8_t		sb_hash_seed[16];
	vibefs_le64_t	sb_snap_epoch;		/* reserved */
	struct vibefs_time16 sb_mount_time;
	struct vibefs_time16 sb_write_time;
	vibefs_le32_t	sb_mount_count;
	vibefs_le32_t	sb_reserved4;

	/* Storage copies: freeze mark. */
	vibefs_le64_t	sb_freeze_id;		/* 0 = no mark */
	struct vibefs_time16 sb_freeze_time;
	vibefs_uuid_t	sb_freeze_host;
	uint8_t		sb_freeze_text[VIBEFS_FREEZE_TEXT_MAX];

	/* Storage copies: origin of this copy. */
	vibefs_uuid_t	sb_origin_fs_uuid;
	vibefs_le64_t	sb_origin_freeze_id;
	struct vibefs_time16 sb_origin_time;

	/* recreate in progress: the identity being written. */
	vibefs_uuid_t	sb_pending_fs_uuid;
	uint8_t		sb_pending_name[VIBEFS_FS_NAME_FIELD];

	/* Second copy of the critical metadata of region 0 (R31, A.4). */
	vibefs_le32_t	sb_crit_dev;		/* disk index of the copy */
	vibefs_le32_t	sb_crit_blocks;		/* length of the area, 4 KiB blocks */
	vibefs_le64_t	sb_crit_pos;		/* physical position on that disk */

	uint8_t		sb_reserved5[472];

	/* Part of the disk that holds this label. */
	vibefs_uuid_t	sb_dev_uuid;
	vibefs_le32_t	sb_dev_index;
	vibefs_le32_t	sb_dev_sector;		/* logical sector, bytes */
	vibefs_le64_t	sb_dev_size;		/* partition, 4 KiB blocks */
	vibefs_le32_t	sb_region0_dev;		/* disk index of region 0 */
	vibefs_le32_t	sb_reserved6;
	vibefs_le64_t	sb_region0_pos;		/* physical position */
	vibefs_uuid_t	sb_last_host;
	uint8_t		sb_last_hostname[VIBEFS_HOSTNAME_FIELD];
	vibefs_uuid_t	sb_pending_dev_uuid;

	/*
	 * The region map of this disk (vibefs_dmap.h): its extents, the
	 * first of them in the region at the first region position.
	 */
	vibefs_le32_t	sb_reserved_map;	/* 0 */
	vibefs_le32_t	sb_map_next;		/* extents in use */
	struct vibefs_map_ext {
		vibefs_le64_t	mx_pos;		/* physical, first copy */
		vibefs_le64_t	mx_copy;	/* physical, second copy */
		vibefs_le32_t	mx_blocks;	/* blocks of each copy */
		vibefs_le32_t	mx_reserved;
	} sb_map_ext[8];

	uint8_t		sb_reserved7[2728];
};

#define VIBEFS_MAP_EXT_MAX	8
/* Blocks of one copy of a map, all extents: more is a damaged label. */
#define VIBEFS_MAP_BLOCKS_MAX	(1u << 17)
/* Smallest map made for a disk, in blocks of each copy. */
#define VIBEFS_MAP_BLOCKS_MIN	8

/* sb_state */
#define VIBEFS_SB_CLEAN		0
#define VIBEFS_SB_DIRTY		1

/* Feature flags (A.4). */
#define VIBEFS_COMPAT_MULTIHOST		(1ull << 0)
#define VIBEFS_RO_COMPAT_SUBVOL		(1ull << 0)
#define VIBEFS_RO_COMPAT_XATTR		(1ull << 1)
#define VIBEFS_INCOMPAT_LOG		(1ull << 0)
#define VIBEFS_INCOMPAT_RECOVER		(1ull << 1)
#define VIBEFS_INCOMPAT_CLUSTER		(1ull << 2)

/* Features this version of the code knows. */
#define VIBEFS_COMPAT_KNOWN	(VIBEFS_COMPAT_MULTIHOST)
#define VIBEFS_RO_COMPAT_KNOWN	(VIBEFS_RO_COMPAT_SUBVOL | \
				 VIBEFS_RO_COMPAT_XATTR)
#define VIBEFS_INCOMPAT_KNOWN	(VIBEFS_INCOMPAT_LOG | \
				 VIBEFS_INCOMPAT_RECOVER | \
				 VIBEFS_INCOMPAT_CLUSTER)

/*
 * Label member list (A.5): blocks 1 to 15 of each label.
 */
struct vibefs_member {
	vibefs_uuid_t	m_dev_uuid;
	vibefs_le32_t	m_index;
	vibefs_le32_t	m_state;		/* VIBEFS_DEV_* */
	vibefs_le64_t	m_size;			/* partition, 4 KiB blocks */
};

#define VIBEFS_MEMBERS_PER_BLOCK \
	(VIBEFS_PAYLOAD_SIZE / sizeof(struct vibefs_member))
#define VIBEFS_MEMBER_BLOCKS	(VIBEFS_LABEL_BLOCKS - 1)
#define VIBEFS_MEMBERS_MAX	(VIBEFS_MEMBERS_PER_BLOCK * VIBEFS_MEMBER_BLOCKS)

struct vibefs_member_block {
	struct vibefs_hdr mb_hdr;		/* specific: vibefs_hdr_members */
	struct vibefs_member mb_members[126];
};

/* Disk states, in the member list and in the device table. */
#define VIBEFS_DEV_ACTIVE	1
#define VIBEFS_DEV_LEAVING	2
#define VIBEFS_DEV_REMOVED	3	/* device table only */

/*
 * Region header (A.6): block 0 of each region.
 */
struct vibefs_region_hdr {
	struct vibefs_hdr rh_hdr;
	vibefs_le32_t	rh_region;
	vibefs_le32_t	rh_size;		/* 4 KiB blocks */
	uint8_t		rh_state;		/* VIBEFS_REGION_* */
	uint8_t		rh_type;		/* reserved: VIBEFS_RTYPE_MIXED */
	vibefs_le16_t	rh_owner;		/* node slot, reserved */
	vibefs_le32_t	rh_bitmap_blocks;
	vibefs_le32_t	rh_free_blocks;
	vibefs_le32_t	rh_free_inodes;
	vibefs_le32_t	rh_largest_free;	/* hint, 4 KiB blocks */
	vibefs_le32_t	rh_reserved0;
	vibefs_le64_t	rh_igroup_root;		/* 0 = empty tree */
	uint8_t		rh_reserved1[3992];
};

/* Region states, in the header and in the region map. */
#define VIBEFS_REGION_UNUSED	0	/* region map only: never used */
#define VIBEFS_REGION_ACTIVE	1
#define VIBEFS_REGION_DRAINING	2
#define VIBEFS_REGION_RETIRED	3
/*
 * An empty region whose place is receiving another one (removal of a disk).
 * The entry keeps its own place and size; rm_reserved holds the number of
 * the region that moves in (32 bits) and the disk it was on (16 bits), and
 * rm_progress its size less one (high 24 bits) and position there (low 40).
 * The move is one write, of the entry of the region that moves, which takes
 * the place and the size of this one. Whether it happened or not, this
 * region is then made empty again: with the place and size left behind, or
 * with its own. No block is lost either way.
 */
#define VIBEFS_REGION_MOVING	4
#define VIBEFS_MOVING_POS_BITS	40

#define VIBEFS_RTYPE_MIXED	0

/*
 * Bitmap block (A.7). Bit n of byte k covers region block first + 8k + n;
 * 1 = in use.
 */
#define VIBEFS_BITMAP_BITS	(VIBEFS_PAYLOAD_SIZE * 8)	/* 32256 */

/* Bitmap blocks needed to cover a region of the given size. */
static inline uint32_t
vibefs_bitmap_blocks(uint32_t region_blocks)
{
	return (uint32_t)((region_blocks + (uint64_t)VIBEFS_BITMAP_BITS - 1) /
	    VIBEFS_BITMAP_BITS);
}

struct vibefs_bitmap_block {
	struct vibefs_hdr bm_hdr;		/* specific: vibefs_hdr_bitmap */
	uint8_t		bm_bits[VIBEFS_PAYLOAD_SIZE];
};

/*
 * Vector system files (A.8), and the blocks of the region maps.
 */
/* A region in memory: what the maps of the disks say, by region number. */
struct vibefs_rmap_entry {
	vibefs_le32_t	rm_dev;			/* device index */
	vibefs_le32_t	rm_size;		/* 4 KiB blocks */
	vibefs_le64_t	rm_pos;			/* physical position */
	uint8_t		rm_state;		/* VIBEFS_REGION_* */
	uint8_t		rm_type;		/* reserved */
	uint8_t		rm_reserved[6];
	vibefs_le64_t	rm_progress;		/* draining cursor */
};

static inline uint32_t
vibefs_moving_src(const struct vibefs_rmap_entry *e)
{
	const uint8_t *p = e->rm_reserved;

	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
	    (uint32_t)p[3] << 24;
}

static inline uint32_t
vibefs_moving_dev(const struct vibefs_rmap_entry *e)
{
	return (uint32_t)e->rm_reserved[4] | (uint32_t)e->rm_reserved[5] << 8;
}

static inline uint64_t
vibefs_moving_pos(const struct vibefs_rmap_entry *e)
{
	return vibefs_le64_get(&e->rm_progress) &
	    ((1ull << VIBEFS_MOVING_POS_BITS) - 1);
}

static inline uint32_t
vibefs_moving_size(const struct vibefs_rmap_entry *e)
{
	return (uint32_t)(vibefs_le64_get(&e->rm_progress) >>
	    VIBEFS_MOVING_POS_BITS) + 1;
}

/* t takes in the region src, whose entry is *s now. */
static inline void
vibefs_moving_set(struct vibefs_rmap_entry *t, uint32_t src,
    const struct vibefs_rmap_entry *s)
{
	uint32_t dev = vibefs_le32_get(&s->rm_dev);

	t->rm_state = VIBEFS_REGION_MOVING;
	t->rm_reserved[0] = (uint8_t)src;
	t->rm_reserved[1] = (uint8_t)(src >> 8);
	t->rm_reserved[2] = (uint8_t)(src >> 16);
	t->rm_reserved[3] = (uint8_t)(src >> 24);
	t->rm_reserved[4] = (uint8_t)dev;
	t->rm_reserved[5] = (uint8_t)(dev >> 8);
	vibefs_le64_set(&t->rm_progress,
	    (uint64_t)(vibefs_le32_get(&s->rm_size) - 1) <<
	    VIBEFS_MOVING_POS_BITS | vibefs_le64_get(&s->rm_pos));
}

/* Did the other region move into the place of t? */
static inline int
vibefs_moving_done(const struct vibefs_rmap_entry *t,
    const struct vibefs_rmap_entry *src)
{
	return vibefs_le32_get(&src->rm_dev) == vibefs_le32_get(&t->rm_dev) &&
	    vibefs_le64_get(&src->rm_pos) == vibefs_le64_get(&t->rm_pos);
}

/*
 * A slot of the region map of a disk; all zero: free. The disk is the one
 * that holds the map. Of two entries with one region number, the one with
 * the higher sequence counts.
 */
struct vibefs_dmap_entry {
	vibefs_le32_t	de_region;		/* logical number */
	vibefs_le32_t	de_size;		/* 4 KiB blocks */
	vibefs_le64_t	de_pos;			/* physical position */
	uint8_t		de_state;		/* VIBEFS_REGION_* */
	uint8_t		de_type;		/* see vibefs_dmap_uncommitted() */
	vibefs_le16_t	de_moving_dev;		/* MOVING: as rm_reserved */
	vibefs_le32_t	de_seq;
	vibefs_le64_t	de_progress;		/* as rm_progress */
};

/*
 * A region that a removal moved away from the first position of its disk
 * carries the blocks that the map of that disk took in it, until they are
 * freed: rm_progress of an active region is this bit, the offset of the
 * second copy (the first is right after the bitmap) and the blocks of
 * each.
 */
/*
 * A slot that a grow writes for a new region carries, in de_type, the low
 * byte of sb_grow_seq as the labels that commit the grow will have it
 * (never zero). Until a label with that number is on a disk, the slot
 * counts for nothing: a grow that stopped before the labels added no
 * region. Every other slot has zero there (VIBEFS_RTYPE_MIXED).
 */
static inline int
vibefs_dmap_uncommitted(const struct vibefs_sb *sb,
    const struct vibefs_dmap_entry *e)
{
	return e->de_type != 0 &&
	    e->de_type != (uint8_t)vibefs_le64_get(&sb->sb_grow_seq);
}

#define VIBEFS_DEAD_MAP		(1ull << 63)

static inline uint64_t
vibefs_dead_map(uint32_t copy_off, uint32_t nblocks)
{
	return VIBEFS_DEAD_MAP | (uint64_t)copy_off << 32 | nblocks;
}

static inline int
vibefs_is_dead_map(uint64_t progress)
{
	return (progress & VIBEFS_DEAD_MAP) != 0;
}

static inline uint32_t
vibefs_dead_map_off(uint64_t progress)
{
	return (uint32_t)(progress >> 32) & 0x7fffffff;
}

static inline uint32_t
vibefs_dead_map_blocks(uint64_t progress)
{
	return (uint32_t)progress;
}

struct vibefs_fsum_entry {
	vibefs_le32_t	fs_free_blocks;
	vibefs_le32_t	fs_free_inodes;
	vibefs_le32_t	fs_largest_free;
	vibefs_le32_t	fs_flags;		/* VIBEFS_FSUM_VALID */
};

#define VIBEFS_FSUM_VALID	0x1u

struct vibefs_dev_entry {
	vibefs_uuid_t	d_dev_uuid;
	vibefs_le32_t	d_index;
	uint8_t		d_state;		/* VIBEFS_DEV_* */
	uint8_t		d_role;			/* reserved: VIBEFS_ROLE_DATA */
	vibefs_le16_t	d_reserved0;
	vibefs_le64_t	d_size;			/* partition, 4 KiB blocks */
	vibefs_le32_t	d_sector;		/* logical sector, bytes */
	uint8_t		d_reserved1[28];
};

#define VIBEFS_ROLE_DATA	0

struct vibefs_log_entry {
	vibefs_le64_t	l_ino;			/* 0 = no log yet */
	vibefs_le64_t	l_size;			/* 4 KiB blocks */
	vibefs_le64_t	l_ckpt_pos;
	vibefs_le64_t	l_ckpt_seq;
	vibefs_le16_t	l_slot;
	vibefs_le16_t	l_state;
	uint8_t		l_reserved[28];
};

struct vibefs_node_entry {
	vibefs_uuid_t	n_uuid;
	vibefs_le16_t	n_slot;
	vibefs_le16_t	n_state;
	vibefs_le32_t	n_reserved0;
	uint8_t		n_name[VIBEFS_NODE_NAME_FIELD];
	uint8_t		n_addr1[16];		/* IPv6 or IPv4-mapped */
	uint8_t		n_addr2[16];
	vibefs_le16_t	n_port;
	uint8_t		n_reserved1[6];
};

#define VIBEFS_RMAP_PER_BLOCK \
	(VIBEFS_PAYLOAD_SIZE / sizeof(struct vibefs_rmap_entry))
#define VIBEFS_FSUM_PER_BLOCK \
	(VIBEFS_PAYLOAD_SIZE / sizeof(struct vibefs_fsum_entry))
#define VIBEFS_DEVS_PER_BLOCK \
	(VIBEFS_PAYLOAD_SIZE / sizeof(struct vibefs_dev_entry))
#define VIBEFS_LOGS_PER_BLOCK \
	(VIBEFS_PAYLOAD_SIZE / sizeof(struct vibefs_log_entry))
#define VIBEFS_NODES_PER_BLOCK \
	(VIBEFS_PAYLOAD_SIZE / sizeof(struct vibefs_node_entry))

/* Entry k of the map index: where the two copies of map block k are. */
struct vibefs_imap_idx {
	vibefs_le64_t	ix_a;		/* 0 = no map block */
	vibefs_le64_t	ix_b;
};
#define VIBEFS_IMAP_IDX_PER_BLOCK \
	(VIBEFS_PAYLOAD_SIZE / sizeof(struct vibefs_imap_idx))

struct vibefs_sysfile_block {
	struct vibefs_hdr sf_hdr;		/* specific: vibefs_hdr_sysfile */
	union {
		uint8_t	raw[VIBEFS_PAYLOAD_SIZE];
		struct vibefs_dmap_entry dmap[126];
		struct vibefs_fsum_entry fsum[252];
		struct vibefs_dev_entry dev[63];
		struct vibefs_log_entry log[63];
		struct vibefs_node_entry node[31];
		struct vibefs_imap_idx imap[252];
	} sf_u;
};

/*
 * Heartbeat slot (A.9): one 4 KiB block per node slot, never journaled.
 */
struct vibefs_hb_slot {
	struct vibefs_hdr hb_hdr;
	vibefs_le64_t	hb_counter;
	struct vibefs_time16 hb_time;
	vibefs_uuid_t	hb_node;
	vibefs_le16_t	hb_slot;
	vibefs_le16_t	hb_state;
	vibefs_le32_t	hb_reserved0;
	uint8_t		hb_hostname[VIBEFS_HOSTNAME_FIELD];
	uint8_t		hb_reserved1[3920];
};

/*
 * Extent (A.11).
 */
struct vibefs_extent {
	vibefs_le64_t	e_off;			/* file offset, 4 KiB blocks */
	vibefs_le64_t	e_addr;			/* block address */
	vibefs_le32_t	e_len;			/* 4 KiB blocks */
	vibefs_le32_t	e_flags;		/* flags + birth epoch */
};

#define VIBEFS_EXT_UNWRITTEN	0x1u
/* Largest file size, and limit of extent offsets (in 4 KiB units). */
#define VIBEFS_FILE_SIZE_MAX	((uint64_t)INT64_MAX)
#define VIBEFS_EXT_OFF_MAX	(1ull << 51)
#define VIBEFS_EXT_FLAGS_MASK	0xffu
#define VIBEFS_EXT_EPOCH_SHIFT	8		/* 24-bit birth epoch */

/*
 * B+ tree (A.12).
 */

/* Internal node entry, also used by the root kept inside an inode. */
struct vibefs_bt_ptr {
	vibefs_le64_t	p_key;			/* smallest key of the child */
	vibefs_le64_t	p_child;		/* block address */
};

/* Leaf item: the record lives at it_off from the start of the block. */
struct vibefs_bt_item {
	vibefs_le64_t	it_key;
	vibefs_le16_t	it_off;
	vibefs_le16_t	it_size;
};

#define VIBEFS_BT_PTRS_PER_NODE \
	(VIBEFS_PAYLOAD_SIZE / sizeof(struct vibefs_bt_ptr))	/* 252 */

struct vibefs_bt_node {
	struct vibefs_hdr bt_hdr;		/* specific: vibefs_hdr_btree */
	union {
		uint8_t	raw[VIBEFS_PAYLOAD_SIZE];
		struct vibefs_bt_ptr ptrs[252];
		struct vibefs_bt_item items[336];
	} bt_u;
};

/* Inode group tree record: bit i set = inode i of the group is free. */
struct vibefs_igroup_rec {
	vibefs_le64_t	ig_free;
};

/* Orphan list record. */
struct vibefs_orphan_rec {
	vibefs_le32_t	or_op;			/* VIBEFS_ORPHAN_* */
	vibefs_le32_t	or_reserved;
	vibefs_le64_t	or_arg;			/* final size or progress */
};

#define VIBEFS_ORPHAN_DELETE	1
#define VIBEFS_ORPHAN_TRUNCATE	2

/*
 * Directories (A.13).
 */
#define VIBEFS_DIRKEY_SEQ_BITS	16
#define VIBEFS_DIRKEY_HASH_SHIFT 17	/* SipHash-2-4 >> 17 = 47 bits */
#define VIBEFS_DIRKEY_MIN	(1ull << VIBEFS_DIRKEY_SEQ_BITS)

static inline uint64_t
vibefs_dirkey(uint64_t siphash, uint16_t seq)
{
	uint64_t h = siphash >> VIBEFS_DIRKEY_HASH_SHIFT;

	if (h == 0)
		h = 1;
	return h << VIBEFS_DIRKEY_SEQ_BITS | seq;
}

/* Directory record (tree leaf); the name follows, without NUL. */
struct vibefs_dirent {
	vibefs_le64_t	de_ino;
	uint8_t		de_type;		/* VIBEFS_DT_* */
	uint8_t		de_namelen;
	/* uint8_t	de_name[de_namelen]; */
};

/* Inline directory entry: key in front of the same record. */
struct vibefs_dirent_inline {
	vibefs_le64_t	di_key;
	struct vibefs_dirent di_ent;
	/* uint8_t	di_name[di_ent.de_namelen]; */
};

#define VIBEFS_DT_UNKNOWN	0
#define VIBEFS_DT_FIFO		1
#define VIBEFS_DT_CHR		2
#define VIBEFS_DT_DIR		4
#define VIBEFS_DT_BLK		6
#define VIBEFS_DT_REG		8
#define VIBEFS_DT_LNK		10
#define VIBEFS_DT_SOCK		12

/*
 * Subvolume table record (A.14); name, mount point and options follow
 * the fixed part, without NUL.
 */
struct vibefs_subvol_rec {
	vibefs_le64_t	sv_root;		/* root directory inode */
	uint8_t		sv_state;		/* VIBEFS_SUBVOL_* */
	uint8_t		sv_kind;		/* VIBEFS_SVKIND_* */
	uint8_t		sv_namelen;
	uint8_t		sv_reserved0;
	vibefs_le16_t	sv_mntlen;
	vibefs_le16_t	sv_optslen;
	vibefs_le64_t	sv_used_blocks;
	vibefs_le64_t	sv_used_inodes;
	vibefs_le64_t	sv_deadlist;		/* reserved */
	vibefs_le64_t	sv_snap_epoch;		/* reserved */
	struct vibefs_time16 sv_ctime;
	uint8_t		sv_reserved1[32];
};

#define VIBEFS_SUBVOL_ACTIVE	1
#define VIBEFS_SUBVOL_DELETING	2
#define VIBEFS_SVKIND_SUBVOL	0
#define VIBEFS_SVKIND_SNAPSHOT	1	/* reserved */
#define VIBEFS_SUBVOL_ROOT_ID	0
#define VIBEFS_SUBVOL_ROOT_NAME	"root"

/*
 * Inode (A.10 and the "Inodes" section).
 */

/* Data area, format 2: extents inside the inode. */
struct vibefs_ino_extents {
	vibefs_le16_t	ie_count;
	uint8_t		ie_reserved[6];
	struct vibefs_extent ie_ext[13];
};

/* Data area, formats 3 and 5: internal root of a B+ tree. */
struct vibefs_ino_btroot {
	vibefs_le16_t	ir_level;		/* 1 or more */
	vibefs_le16_t	ir_count;
	vibefs_le32_t	ir_reserved0;
	struct vibefs_bt_ptr ir_ptrs[19];
	uint8_t		ir_reserved1[8];
};

/* Data area, format 4: inline directory, entries packed by key. */
struct vibefs_ino_dir {
	vibefs_le16_t	id_count;
	vibefs_le16_t	id_used;		/* bytes used in id_data */
	vibefs_le32_t	id_reserved;
	uint8_t		id_data[312];
};

/* The inode map (see vibefs_imap.h). */
#define VIBEFS_IMAP_PER_BLOCK	126
/*
 * System inodes, at fixed numbers in chunk 0 (region 0). Inode 0 is
 * "none" and inode 1 is kept free.
 */
#define VIBEFS_SINO_SPARE	2	/* was the region map: unused */
#define VIBEFS_SINO_DEVS	3
#define VIBEFS_SINO_IMAP	4	/* the index of the inode map */
#define VIBEFS_SINO_FSUM	5
#define VIBEFS_SINO_SUBVOLS	6
#define VIBEFS_SINO_ORPHANS	7
#define VIBEFS_SINO_LOGS	8
#define VIBEFS_SINO_NODES	9
#define VIBEFS_SINO_HB		10
#define VIBEFS_SINO_ROOT	11	/* root directory of subvolume 0 */
#define VIBEFS_SINO_JOURNAL	12
/*
 * Blocks of chunk 0 that are critical: the first, which holds the inodes
 * of the device table and the map index.  The root
 * directory is in the second, so that changing it costs no double write.
 */
#define VIBEFS_SINO_BLOCKS	1
/*
 * The map index is a tree shaped like the indirect pointers of the FFS.
 * The entries of its system file name map blocks, but the last
 * VIBEFS_IMAP_LEVELS of them name index nodes of 1, 2, ... levels, so it
 * grows without moving what is there. A node is a block like those of
 * the system file, type VIBEFS_T_IMAP_NODE, in two copies.
 */
#define VIBEFS_IMAP_LEVELS	7

/* Blocks of the map index made by newfs: 2 million inodes each. */
#define VIBEFS_IMAP_IDX_BLOCKS	16


struct vibefs_imap_ent {
	vibefs_le64_t	ie_addr;	/* first block of the chunk; 0 = none */
	vibefs_le64_t	ie_free;	/* bit n: inode n of the chunk free */
	vibefs_le32_t	ie_epoch;	/* raised when placed or moved */
	vibefs_le32_t	ie_flags;
	uint8_t		ie_reserved[8];
};

struct vibefs_imap_block {
	struct vibefs_hdr ib_hdr;	/* owner: number of the map block */
	struct vibefs_imap_ent ib_ent[VIBEFS_IMAP_PER_BLOCK];
};

#define VIBEFS_INO_EXTENTS_MAX	13
#define VIBEFS_INO_ROOT_PTRS	19

struct vibefs_inode {
	vibefs_le32_t	i_magic;
	vibefs_le32_t	i_crc;
	vibefs_le64_t	i_ino;
	vibefs_le64_t	i_version;
	vibefs_le64_t	i_gen;
	vibefs_le16_t	i_mode;
	uint8_t		i_format;		/* VIBEFS_IFMT_* */
	uint8_t		i_reserved0;
	vibefs_le32_t	i_flags;		/* VIBEFS_UF_*, VIBEFS_SF_* */
	vibefs_le32_t	i_uid;
	vibefs_le32_t	i_gid;
	vibefs_le32_t	i_nlink;
	vibefs_le32_t	i_iflags;		/* VIBEFS_IF_* */
	vibefs_le64_t	i_size;
	vibefs_le64_t	i_blocks;		/* 4 KiB blocks */
	struct vibefs_time i_atime;
	struct vibefs_time i_mtime;
	struct vibefs_time i_ctime;
	struct vibefs_time i_btime;
	vibefs_le32_t	i_rdev_major;
	vibefs_le32_t	i_rdev_minor;
	vibefs_le64_t	i_parent;
	vibefs_le64_t	i_xattr_root;		/* reserved */
	vibefs_le64_t	i_snap_epoch;		/* reserved */
	vibefs_le32_t	i_subvol;
	uint8_t		i_reserved1[36];
	union {
		uint8_t	raw[VIBEFS_INODE_DATA_SIZE];
		struct vibefs_ino_extents ext;
		struct vibefs_ino_btroot root;
		struct vibefs_ino_dir dir;
	} i_u;
};

/* i_format */
#define VIBEFS_IFMT_NONE	0	/* devices, FIFOs, sockets */
#define VIBEFS_IFMT_INLINE	1
#define VIBEFS_IFMT_EXTENTS	2
#define VIBEFS_IFMT_EXTTREE	3
#define VIBEFS_IFMT_DIRINLINE	4
#define VIBEFS_IFMT_DIRTREE	5
#define VIBEFS_IFMT_SYSTREE	6	/* subvolume table, orphan list */

/* i_mode: traditional Unix values. Mode 0 = free inode. */
#define VIBEFS_S_IFMT		0170000
#define VIBEFS_S_IFIFO		0010000
#define VIBEFS_S_IFCHR		0020000
#define VIBEFS_S_IFDIR		0040000
#define VIBEFS_S_IFBLK		0060000
#define VIBEFS_S_IFREG		0100000
#define VIBEFS_S_IFLNK		0120000
#define VIBEFS_S_IFSOCK		0140000
#define VIBEFS_S_PERMS		07777

/* i_flags: same bit numbers as NetBSD chflags. */
#define VIBEFS_UF_NODUMP	(1u << 0)
#define VIBEFS_UF_IMMUTABLE	(1u << 1)
#define VIBEFS_UF_APPEND	(1u << 2)
#define VIBEFS_UF_OPAQUE	(1u << 3)
#define VIBEFS_SF_ARCHIVED	(1u << 16)
#define VIBEFS_SF_IMMUTABLE	(1u << 17)
#define VIBEFS_SF_APPEND	(1u << 18)

/* i_iflags: Vibe FS internal flags. */
#define VIBEFS_IF_CIO		(1u << 0)
#define VIBEFS_IF_SYSTEM	(1u << 1)	/* never reachable by users */

/*
 * GPT (A.15), as defined by UEFI. GUIDs here are in the UEFI mixed byte
 * order, not in the text order of vibefs_uuid_t.
 */
#define VIBEFS_GPT_TYPE_TEXT	"340CE0FB-831E-4607-98EB-45A4EB1CB6D5"
#define VIBEFS_GPT_ENTRIES	128
#define VIBEFS_GPT_ENTRY_SIZE	128
#define VIBEFS_GPT_NAME_CHARS	36
#define VIBEFS_GPT_NAME_PREFIX	"vibefs:"
#define VIBEFS_GPT_REVISION	0x00010000u
#define VIBEFS_MBR_TYPE_GPT	0xee

struct vibefs_mbr_part {
	uint8_t		mp_status;
	uint8_t		mp_chs_first[3];
	uint8_t		mp_type;
	uint8_t		mp_chs_last[3];
	vibefs_le32_t	mp_lba_first;
	vibefs_le32_t	mp_lba_count;
};

struct vibefs_mbr {
	uint8_t		mbr_boot[440];
	vibefs_le32_t	mbr_disk_sig;
	vibefs_le16_t	mbr_reserved;
	struct vibefs_mbr_part mbr_part[4];
	uint8_t		mbr_sig[2];		/* 0x55 0xaa */
};

struct vibefs_gpt_hdr {
	uint8_t		gh_sig[8];		/* "EFI PART" */
	vibefs_le32_t	gh_revision;
	vibefs_le32_t	gh_size;		/* 92 */
	vibefs_le32_t	gh_crc;			/* CRC-32 (IEEE) */
	vibefs_le32_t	gh_reserved;
	vibefs_le64_t	gh_lba_self;
	vibefs_le64_t	gh_lba_alt;
	vibefs_le64_t	gh_lba_first;		/* first usable */
	vibefs_le64_t	gh_lba_last;		/* last usable */
	uint8_t		gh_disk_guid[16];
	vibefs_le64_t	gh_lba_entries;
	vibefs_le32_t	gh_nentries;
	vibefs_le32_t	gh_entsize;
	vibefs_le32_t	gh_entries_crc;		/* CRC-32 (IEEE) */
};

struct vibefs_gpt_entry {
	uint8_t		ge_type[16];
	uint8_t		ge_guid[16];
	vibefs_le64_t	ge_lba_first;
	vibefs_le64_t	ge_lba_last;		/* inclusive */
	vibefs_le64_t	ge_attrs;
	vibefs_le16_t	ge_name[VIBEFS_GPT_NAME_CHARS];	/* UTF-16LE */
};

/*
 * Compile-time checks: size of every structure and offset of every field,
 * as in appendix A.
 */
#define VIBEFS_SIZE(s, n) \
	_Static_assert(sizeof(struct s) == (n), "size of " #s)
#define VIBEFS_OFF(s, f, n) \
	_Static_assert(offsetof(struct s, f) == (n), "offset of " #s "." #f)

_Static_assert(sizeof(vibefs_uuid_t) == 16, "size of vibefs_uuid_t");
VIBEFS_SIZE(vibefs_time, 12);
VIBEFS_SIZE(vibefs_time16, 16);

VIBEFS_SIZE(vibefs_hdr, VIBEFS_HDR_SIZE);
VIBEFS_OFF(vibefs_hdr, h_magic, 0);
VIBEFS_OFF(vibefs_hdr, h_crc, 4);
VIBEFS_OFF(vibefs_hdr, h_self, 8);
VIBEFS_OFF(vibefs_hdr, h_version, 16);
VIBEFS_OFF(vibefs_hdr, h_fs_id, 24);
VIBEFS_OFF(vibefs_hdr, h_owner, 40);
VIBEFS_OFF(vibefs_hdr, h_type, 48);
VIBEFS_OFF(vibefs_hdr, h_level, 50);
VIBEFS_OFF(vibefs_hdr, h_specific, 52);
/* h_specific starts at offset 52 of the block. */
VIBEFS_SIZE(vibefs_hdr_members, 12);
VIBEFS_OFF(vibefs_hdr_members, hm_first, 0);		/* 52 */
VIBEFS_OFF(vibefs_hdr_members, hm_count, 4);		/* 56 */
VIBEFS_SIZE(vibefs_hdr_sysfile, 12);
VIBEFS_OFF(vibefs_hdr_sysfile, hs_first, 0);		/* 52 */
VIBEFS_OFF(vibefs_hdr_sysfile, hs_entsize, 4);		/* 56 */
VIBEFS_OFF(vibefs_hdr_sysfile, hs_perblock, 6);	/* 58 */
VIBEFS_SIZE(vibefs_hdr_bitmap, 12);
VIBEFS_OFF(vibefs_hdr_bitmap, hb_first, 0);		/* 52 */
VIBEFS_SIZE(vibefs_hdr_btree, 12);
VIBEFS_OFF(vibefs_hdr_btree, hn_nitems, 0);		/* 52 */
VIBEFS_OFF(vibefs_hdr_btree, hn_data_start, 2);	/* 54 */

VIBEFS_SIZE(vibefs_sb, VIBEFS_META_SIZE);
VIBEFS_OFF(vibefs_sb, sb_format, 64);
VIBEFS_OFF(vibefs_sb, sb_reserved0, 68);
VIBEFS_OFF(vibefs_sb, sb_fs_uuid, 72);
VIBEFS_OFF(vibefs_sb, sb_name, 88);
VIBEFS_OFF(vibefs_sb, sb_ctime, 120);
VIBEFS_OFF(vibefs_sb, sb_meta_shift, 136);
VIBEFS_OFF(vibefs_sb, sb_data_shift, 137);
VIBEFS_OFF(vibefs_sb, sb_region_shift, 138);
VIBEFS_OFF(vibefs_sb, sb_inode_shift, 139);
VIBEFS_OFF(vibefs_sb, sb_reserved1, 140);
VIBEFS_OFF(vibefs_sb, sb_compat, 144);
VIBEFS_OFF(vibefs_sb, sb_ro_compat, 152);
VIBEFS_OFF(vibefs_sb, sb_incompat, 160);
VIBEFS_OFF(vibefs_sb, sb_grow_seq, 168);
VIBEFS_OFF(vibefs_sb, sb_free_summary, 176);
VIBEFS_OFF(vibefs_sb, sb_devices, 184);
VIBEFS_OFF(vibefs_sb, sb_subvols, 192);
VIBEFS_OFF(vibefs_sb, sb_orphans, 200);
VIBEFS_OFF(vibefs_sb, sb_logs, 208);
VIBEFS_OFF(vibefs_sb, sb_nodes, 216);
VIBEFS_OFF(vibefs_sb, sb_heartbeat, 224);
VIBEFS_OFF(vibefs_sb, sb_quotas, 232);
VIBEFS_OFF(vibefs_sb, sb_inode_chunk0, 240);
VIBEFS_OFF(vibefs_sb, sb_imap, 248);
VIBEFS_OFF(vibefs_sb, sb_state, 256);
VIBEFS_OFF(vibefs_sb, sb_ndisks, 260);
VIBEFS_OFF(vibefs_sb, sb_nregions, 264);
VIBEFS_OFF(vibefs_sb, sb_reserved3, 268);
VIBEFS_OFF(vibefs_sb, sb_inode_gen, 272);
VIBEFS_OFF(vibefs_sb, sb_hash_seed, 280);
VIBEFS_OFF(vibefs_sb, sb_snap_epoch, 296);
VIBEFS_OFF(vibefs_sb, sb_mount_time, 304);
VIBEFS_OFF(vibefs_sb, sb_write_time, 320);
VIBEFS_OFF(vibefs_sb, sb_mount_count, 336);
VIBEFS_OFF(vibefs_sb, sb_reserved4, 340);
VIBEFS_OFF(vibefs_sb, sb_freeze_id, 344);
VIBEFS_OFF(vibefs_sb, sb_freeze_time, 352);
VIBEFS_OFF(vibefs_sb, sb_freeze_host, 368);
VIBEFS_OFF(vibefs_sb, sb_freeze_text, 384);
VIBEFS_OFF(vibefs_sb, sb_origin_fs_uuid, 448);
VIBEFS_OFF(vibefs_sb, sb_origin_freeze_id, 464);
VIBEFS_OFF(vibefs_sb, sb_origin_time, 472);
VIBEFS_OFF(vibefs_sb, sb_pending_fs_uuid, 488);
VIBEFS_OFF(vibefs_sb, sb_pending_name, 504);
VIBEFS_OFF(vibefs_sb, sb_crit_dev, 536);
VIBEFS_OFF(vibefs_sb, sb_crit_blocks, 540);
VIBEFS_OFF(vibefs_sb, sb_crit_pos, 544);
VIBEFS_OFF(vibefs_sb, sb_reserved5, 552);
VIBEFS_OFF(vibefs_sb, sb_dev_uuid, 1024);
VIBEFS_OFF(vibefs_sb, sb_dev_index, 1040);
VIBEFS_OFF(vibefs_sb, sb_dev_sector, 1044);
VIBEFS_OFF(vibefs_sb, sb_dev_size, 1048);
VIBEFS_OFF(vibefs_sb, sb_region0_dev, 1056);
VIBEFS_OFF(vibefs_sb, sb_reserved6, 1060);
VIBEFS_OFF(vibefs_sb, sb_region0_pos, 1064);
VIBEFS_OFF(vibefs_sb, sb_last_host, 1072);
VIBEFS_OFF(vibefs_sb, sb_last_hostname, 1088);
VIBEFS_OFF(vibefs_sb, sb_pending_dev_uuid, 1152);
VIBEFS_OFF(vibefs_sb, sb_reserved_map, 1168);
VIBEFS_OFF(vibefs_sb, sb_map_next, 1172);
VIBEFS_OFF(vibefs_sb, sb_map_ext, 1176);
VIBEFS_OFF(vibefs_sb, sb_reserved7, 1368);
VIBEFS_SIZE(vibefs_map_ext, 24);
VIBEFS_SIZE(vibefs_dmap_entry, 32);
VIBEFS_OFF(vibefs_dmap_entry, de_state, 16);
VIBEFS_OFF(vibefs_dmap_entry, de_seq, 20);
VIBEFS_OFF(vibefs_dmap_entry, de_progress, 24);

VIBEFS_SIZE(vibefs_member, 32);
VIBEFS_OFF(vibefs_member, m_dev_uuid, 0);
VIBEFS_OFF(vibefs_member, m_index, 16);
VIBEFS_OFF(vibefs_member, m_state, 20);
VIBEFS_OFF(vibefs_member, m_size, 24);
VIBEFS_SIZE(vibefs_member_block, VIBEFS_META_SIZE);
_Static_assert(VIBEFS_MEMBERS_PER_BLOCK == 126, "members per block");
_Static_assert(VIBEFS_MEMBERS_MAX == 1890, "members in a label");

VIBEFS_SIZE(vibefs_region_hdr, VIBEFS_META_SIZE);
VIBEFS_OFF(vibefs_region_hdr, rh_region, 64);
VIBEFS_OFF(vibefs_region_hdr, rh_size, 68);
VIBEFS_OFF(vibefs_region_hdr, rh_state, 72);
VIBEFS_OFF(vibefs_region_hdr, rh_type, 73);
VIBEFS_OFF(vibefs_region_hdr, rh_owner, 74);
VIBEFS_OFF(vibefs_region_hdr, rh_bitmap_blocks, 76);
VIBEFS_OFF(vibefs_region_hdr, rh_free_blocks, 80);
VIBEFS_OFF(vibefs_region_hdr, rh_free_inodes, 84);
VIBEFS_OFF(vibefs_region_hdr, rh_largest_free, 88);
VIBEFS_OFF(vibefs_region_hdr, rh_reserved0, 92);
VIBEFS_OFF(vibefs_region_hdr, rh_igroup_root, 96);
VIBEFS_OFF(vibefs_region_hdr, rh_reserved1, 104);

VIBEFS_SIZE(vibefs_bitmap_block, VIBEFS_META_SIZE);
_Static_assert(VIBEFS_BITMAP_BITS == 32256, "bits per bitmap block");

VIBEFS_SIZE(vibefs_rmap_entry, 32);
VIBEFS_OFF(vibefs_rmap_entry, rm_dev, 0);
VIBEFS_OFF(vibefs_rmap_entry, rm_size, 4);
VIBEFS_OFF(vibefs_rmap_entry, rm_pos, 8);
VIBEFS_OFF(vibefs_rmap_entry, rm_state, 16);
VIBEFS_OFF(vibefs_rmap_entry, rm_type, 17);
VIBEFS_OFF(vibefs_rmap_entry, rm_reserved, 18);
VIBEFS_OFF(vibefs_rmap_entry, rm_progress, 24);

VIBEFS_SIZE(vibefs_fsum_entry, 16);
VIBEFS_OFF(vibefs_fsum_entry, fs_free_blocks, 0);
VIBEFS_OFF(vibefs_fsum_entry, fs_free_inodes, 4);
VIBEFS_OFF(vibefs_fsum_entry, fs_largest_free, 8);
VIBEFS_OFF(vibefs_fsum_entry, fs_flags, 12);

VIBEFS_SIZE(vibefs_dev_entry, 64);
VIBEFS_OFF(vibefs_dev_entry, d_dev_uuid, 0);
VIBEFS_OFF(vibefs_dev_entry, d_index, 16);
VIBEFS_OFF(vibefs_dev_entry, d_state, 20);
VIBEFS_OFF(vibefs_dev_entry, d_role, 21);
VIBEFS_OFF(vibefs_dev_entry, d_reserved0, 22);
VIBEFS_OFF(vibefs_dev_entry, d_size, 24);
VIBEFS_OFF(vibefs_dev_entry, d_sector, 32);
VIBEFS_OFF(vibefs_dev_entry, d_reserved1, 36);

VIBEFS_SIZE(vibefs_log_entry, 64);
VIBEFS_OFF(vibefs_log_entry, l_ino, 0);
VIBEFS_OFF(vibefs_log_entry, l_size, 8);
VIBEFS_OFF(vibefs_log_entry, l_ckpt_pos, 16);
VIBEFS_OFF(vibefs_log_entry, l_ckpt_seq, 24);
VIBEFS_OFF(vibefs_log_entry, l_slot, 32);
VIBEFS_OFF(vibefs_log_entry, l_state, 34);
VIBEFS_OFF(vibefs_log_entry, l_reserved, 36);

VIBEFS_SIZE(vibefs_node_entry, 128);
VIBEFS_OFF(vibefs_node_entry, n_uuid, 0);
VIBEFS_OFF(vibefs_node_entry, n_slot, 16);
VIBEFS_OFF(vibefs_node_entry, n_state, 18);
VIBEFS_OFF(vibefs_node_entry, n_reserved0, 20);
VIBEFS_OFF(vibefs_node_entry, n_name, 24);
VIBEFS_OFF(vibefs_node_entry, n_addr1, 88);
VIBEFS_OFF(vibefs_node_entry, n_addr2, 104);
VIBEFS_OFF(vibefs_node_entry, n_port, 120);
VIBEFS_OFF(vibefs_node_entry, n_reserved1, 122);

VIBEFS_SIZE(vibefs_sysfile_block, VIBEFS_META_SIZE);
_Static_assert(VIBEFS_RMAP_PER_BLOCK == 126, "region map per block");
_Static_assert(sizeof(struct vibefs_dmap_entry) ==
    sizeof(struct vibefs_rmap_entry), "a slot and a region in memory");
_Static_assert(VIBEFS_FSUM_PER_BLOCK == 252, "free summary per block");
_Static_assert(VIBEFS_DEVS_PER_BLOCK == 63, "devices per block");
_Static_assert(VIBEFS_LOGS_PER_BLOCK == 63, "logs per block");
_Static_assert(VIBEFS_NODES_PER_BLOCK == 31, "nodes per block");

VIBEFS_SIZE(vibefs_hb_slot, VIBEFS_META_SIZE);
VIBEFS_OFF(vibefs_hb_slot, hb_counter, 64);
VIBEFS_OFF(vibefs_hb_slot, hb_time, 72);
VIBEFS_OFF(vibefs_hb_slot, hb_node, 88);
VIBEFS_OFF(vibefs_hb_slot, hb_slot, 104);
VIBEFS_OFF(vibefs_hb_slot, hb_state, 106);
VIBEFS_OFF(vibefs_hb_slot, hb_reserved0, 108);
VIBEFS_OFF(vibefs_hb_slot, hb_hostname, 112);
VIBEFS_OFF(vibefs_hb_slot, hb_reserved1, 176);

VIBEFS_SIZE(vibefs_extent, 24);
VIBEFS_OFF(vibefs_extent, e_off, 0);
VIBEFS_OFF(vibefs_extent, e_addr, 8);
VIBEFS_OFF(vibefs_extent, e_len, 16);
VIBEFS_OFF(vibefs_extent, e_flags, 20);

VIBEFS_SIZE(vibefs_bt_ptr, 16);
VIBEFS_SIZE(vibefs_bt_item, 12);
VIBEFS_OFF(vibefs_bt_item, it_key, 0);
VIBEFS_OFF(vibefs_bt_item, it_off, 8);
VIBEFS_OFF(vibefs_bt_item, it_size, 10);
VIBEFS_SIZE(vibefs_bt_node, VIBEFS_META_SIZE);
_Static_assert(VIBEFS_BT_PTRS_PER_NODE == 252, "pointers per node");
_Static_assert(2 * (VIBEFS_BT_RECORD_MAX + sizeof(struct vibefs_bt_item)) <=
    VIBEFS_PAYLOAD_SIZE, "two maximal records must fit in a leaf");

VIBEFS_SIZE(vibefs_igroup_rec, 8);
VIBEFS_SIZE(vibefs_orphan_rec, 16);

VIBEFS_SIZE(vibefs_dirent, 10);
VIBEFS_SIZE(vibefs_dirent_inline, 18);
_Static_assert(sizeof(struct vibefs_dirent) + VIBEFS_NAME_MAX <=
    VIBEFS_BT_RECORD_MAX, "largest directory record");

VIBEFS_SIZE(vibefs_subvol_rec, 96);
VIBEFS_OFF(vibefs_subvol_rec, sv_root, 0);
VIBEFS_OFF(vibefs_subvol_rec, sv_state, 8);
VIBEFS_OFF(vibefs_subvol_rec, sv_kind, 9);
VIBEFS_OFF(vibefs_subvol_rec, sv_namelen, 10);
VIBEFS_OFF(vibefs_subvol_rec, sv_reserved0, 11);
VIBEFS_OFF(vibefs_subvol_rec, sv_mntlen, 12);
VIBEFS_OFF(vibefs_subvol_rec, sv_optslen, 14);
VIBEFS_OFF(vibefs_subvol_rec, sv_used_blocks, 16);
VIBEFS_OFF(vibefs_subvol_rec, sv_used_inodes, 24);
VIBEFS_OFF(vibefs_subvol_rec, sv_deadlist, 32);
VIBEFS_OFF(vibefs_subvol_rec, sv_snap_epoch, 40);
VIBEFS_OFF(vibefs_subvol_rec, sv_ctime, 48);
VIBEFS_OFF(vibefs_subvol_rec, sv_reserved1, 64);
_Static_assert(sizeof(struct vibefs_subvol_rec) + VIBEFS_SUBVOL_NAME_MAX +
    VIBEFS_SUBVOL_MNT_MAX + VIBEFS_SUBVOL_OPTS_MAX <= VIBEFS_BT_RECORD_MAX,
    "largest subvolume record");

VIBEFS_SIZE(vibefs_ino_extents, VIBEFS_INODE_DATA_SIZE);
VIBEFS_SIZE(vibefs_ino_btroot, VIBEFS_INODE_DATA_SIZE);
VIBEFS_SIZE(vibefs_ino_dir, VIBEFS_INODE_DATA_SIZE);
VIBEFS_OFF(vibefs_ino_extents, ie_ext, 8);
VIBEFS_OFF(vibefs_ino_btroot, ir_ptrs, 8);
VIBEFS_OFF(vibefs_ino_btroot, ir_reserved1, 312);
VIBEFS_OFF(vibefs_ino_dir, id_data, 8);

VIBEFS_SIZE(vibefs_inode, VIBEFS_INODE_SIZE);
VIBEFS_OFF(vibefs_inode, i_magic, 0);
VIBEFS_OFF(vibefs_inode, i_crc, 4);
VIBEFS_OFF(vibefs_inode, i_ino, 8);
VIBEFS_OFF(vibefs_inode, i_version, 16);
VIBEFS_OFF(vibefs_inode, i_gen, 24);
VIBEFS_OFF(vibefs_inode, i_mode, 32);
VIBEFS_OFF(vibefs_inode, i_format, 34);
VIBEFS_OFF(vibefs_inode, i_reserved0, 35);
VIBEFS_OFF(vibefs_inode, i_flags, 36);
VIBEFS_OFF(vibefs_inode, i_uid, 40);
VIBEFS_OFF(vibefs_inode, i_gid, 44);
VIBEFS_OFF(vibefs_inode, i_nlink, 48);
VIBEFS_OFF(vibefs_inode, i_iflags, 52);
VIBEFS_OFF(vibefs_inode, i_size, 56);
VIBEFS_OFF(vibefs_inode, i_blocks, 64);
VIBEFS_OFF(vibefs_inode, i_atime, 72);
VIBEFS_OFF(vibefs_inode, i_mtime, 84);
VIBEFS_OFF(vibefs_inode, i_ctime, 96);
VIBEFS_OFF(vibefs_inode, i_btime, 108);
VIBEFS_OFF(vibefs_inode, i_rdev_major, 120);
VIBEFS_OFF(vibefs_inode, i_rdev_minor, 124);
VIBEFS_OFF(vibefs_inode, i_parent, 128);
VIBEFS_OFF(vibefs_inode, i_xattr_root, 136);
VIBEFS_OFF(vibefs_inode, i_snap_epoch, 144);
VIBEFS_OFF(vibefs_inode, i_subvol, 152);
VIBEFS_OFF(vibefs_inode, i_reserved1, 156);
_Static_assert(sizeof(struct vibefs_imap_ent) == 32, "imap entry");
_Static_assert(sizeof(struct vibefs_imap_block) == VIBEFS_META_SIZE,
    "imap block");
VIBEFS_OFF(vibefs_inode, i_u, VIBEFS_INODE_HDR_SIZE);

VIBEFS_SIZE(vibefs_mbr_part, 16);
VIBEFS_SIZE(vibefs_mbr, 512);
VIBEFS_OFF(vibefs_mbr, mbr_disk_sig, 440);
VIBEFS_OFF(vibefs_mbr, mbr_part, 446);
VIBEFS_OFF(vibefs_mbr, mbr_sig, 510);

VIBEFS_SIZE(vibefs_gpt_hdr, 92);
VIBEFS_OFF(vibefs_gpt_hdr, gh_revision, 8);
VIBEFS_OFF(vibefs_gpt_hdr, gh_size, 12);
VIBEFS_OFF(vibefs_gpt_hdr, gh_crc, 16);
VIBEFS_OFF(vibefs_gpt_hdr, gh_lba_self, 24);
VIBEFS_OFF(vibefs_gpt_hdr, gh_lba_alt, 32);
VIBEFS_OFF(vibefs_gpt_hdr, gh_lba_first, 40);
VIBEFS_OFF(vibefs_gpt_hdr, gh_lba_last, 48);
VIBEFS_OFF(vibefs_gpt_hdr, gh_disk_guid, 56);
VIBEFS_OFF(vibefs_gpt_hdr, gh_lba_entries, 72);
VIBEFS_OFF(vibefs_gpt_hdr, gh_nentries, 80);
VIBEFS_OFF(vibefs_gpt_hdr, gh_entsize, 84);
VIBEFS_OFF(vibefs_gpt_hdr, gh_entries_crc, 88);

VIBEFS_SIZE(vibefs_gpt_entry, VIBEFS_GPT_ENTRY_SIZE);
VIBEFS_OFF(vibefs_gpt_entry, ge_guid, 16);
VIBEFS_OFF(vibefs_gpt_entry, ge_lba_first, 32);
VIBEFS_OFF(vibefs_gpt_entry, ge_lba_last, 40);
VIBEFS_OFF(vibefs_gpt_entry, ge_attrs, 48);
VIBEFS_OFF(vibefs_gpt_entry, ge_name, 56);

#undef VIBEFS_SIZE
#undef VIBEFS_OFF

/*
 * May a name on the disk be given to the system? Not one that is a path
 * ('/'), ends early (NUL) or names the directory itself or its parent: a
 * copy of the tree would write outside of its destination.
 */
static inline int
vibefs_name_ok(const void *name, unsigned len)
{
	const uint8_t *p = name;
	unsigned i;

	for (i = 0; i < len; i++)
		if (p[i] == '/' || p[i] == '\0')
			return 0;
	return len != 0 && !(p[0] == '.' &&
	    (len == 1 || (len == 2 && p[1] == '.')));
}

#endif /* !VIBEFS_FORMAT_H */
