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
#include "vibefs_dmap.h"
#include "vibefs_journal.h"
#include "vibefs_label.h"
#include "vibefs_meta.h"
#include "vibefs_mkfs.h"
#include "vibefs_imap.h"
#include "vibefs_region.h"
#include "vibefs_uuid.h"

#define DIV_UP(a, b)	(((a) + (b) - 1) / (b))

/* Blocks of region 0 after its bitmap, in this order (A.16). */
struct r0_layout {
	uint32_t	start;		/* first block after the bitmap */
	uint32_t	ig;		/* chunk 0 of the inode file, 8 blocks */
	uint32_t	imap;		/* block 0 of the inode map, copy A */
	uint32_t	idx, nidx;	/* the index of the map */
	uint32_t	fsum, nfsum;
	uint32_t	devs, ndevs;
	uint32_t	svleaf;		/* subvolume table, one leaf */
	uint32_t	logs;		/* one block */
	uint32_t	nodes;		/* one block */
	uint32_t	hb, nhb;
	uint32_t	end;		/* first block after all of them */
	uint32_t	jrnl, njrnl;	/* the journal, after end */
	uint32_t	jend;		/* first block after the journal */
	unsigned	nused;		/* system inodes in use, from 2 on */
};

void
vibefs_mkfs_defaults(struct vibefs_mkfs_params *p)
{
	memset(p, 0, sizeof(*p));
	p->mp_data_shift = VIBEFS_DATA_SHIFT_MIN;
	p->mp_region_shift = VIBEFS_MKFS_REGION_AUTO;
	p->mp_multihost = 1;
	p->mp_hb_slots = VIBEFS_HB_SLOTS_DEF;
	p->mp_journal_blocks = VIBEFS_MKFS_JOURNAL_DEFAULT;
}

unsigned
vibefs_mkfs_region_shift(uint64_t bytes)
{
	unsigned shift = VIBEFS_REGION_SHIFT_DEF;

	while (shift < VIBEFS_REGION_SHIFT_MAX &&
	    bytes >> shift >= VIBEFS_MKFS_REGIONS_PER_DISK +
	    ((bytes & ((1ull << shift) - 1)) == 0))
		shift++;
	return shift;
}

uint64_t
vibefs_mkfs_journal_default(uint64_t total_blocks)
{
	uint64_t n = total_blocks / 1000, small = total_blocks / 8;

	if (n < VIBEFS_LOG_MIN / VIBEFS_META_SIZE)
		n = VIBEFS_LOG_MIN / VIBEFS_META_SIZE;
	if (n > VIBEFS_LOG_MAX / VIBEFS_META_SIZE)
		n = VIBEFS_LOG_MAX / VIBEFS_META_SIZE;
	/* A small file system does not give it more than an eighth. */
	if (n > small)
		n = small;
	if (n < VIBEFS_MKFS_JOURNAL_MIN)
		n = VIBEFS_MKFS_JOURNAL_MIN;
	return n;
}

int
vibefs_mkfs_check_name(const char *name)
{
	size_t i, n;
	char c;

	if (name == NULL)
		return EINVAL;
	n = strlen(name);
	if (n == 0 || n > VIBEFS_FS_NAME_MAX)
		return EINVAL;
	for (i = 0; i < n; i++) {
		c = name[i];
		if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
		    (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'))
			return EINVAL;
	}
	return 0;
}

static int
check_params(const struct vibefs_mkfs_params *p, char *msg, size_t msglen)
{
	if (vibefs_mkfs_check_name(p->mp_name) != 0) {
		snprintf(msg, msglen, "invalid name: 1 to %d characters "
		    "from A-Z a-z 0-9 . _ -", VIBEFS_FS_NAME_MAX);
		return EINVAL;
	}
	if (p->mp_data_shift < VIBEFS_DATA_SHIFT_MIN ||
	    p->mp_data_shift > VIBEFS_DATA_SHIFT_MAX) {
		snprintf(msg, msglen, "the data block must be a power of two "
		    "from 4 KiB to 16 MiB");
		return EINVAL;
	}
	if (p->mp_region_shift < VIBEFS_REGION_SHIFT_MIN ||
	    p->mp_region_shift > VIBEFS_REGION_SHIFT_MAX) {
		snprintf(msg, msglen, "the region must be a power of two "
		    "from 256 MiB to 64 GiB");
		return EINVAL;
	}
	if ((1ull << p->mp_region_shift) <
	    VIBEFS_REGION_MIN_DATA_BLOCKS * (1ull << p->mp_data_shift)) {
		snprintf(msg, msglen, "a region must hold at least %d data "
		    "blocks", VIBEFS_REGION_MIN_DATA_BLOCKS);
		return EINVAL;
	}
	if (p->mp_journal_blocks != VIBEFS_MKFS_JOURNAL_DEFAULT &&
	    (p->mp_journal_blocks < (p->mp_journal_small ? 8 :
	    VIBEFS_MKFS_JOURNAL_MIN) ||
	    p->mp_journal_blocks > VIBEFS_LOG_MAX / VIBEFS_META_SIZE)) {
		snprintf(msg, msglen, "the journal must be from 4 MiB to "
		    "1 GiB");
		return EINVAL;
	}
	if (p->mp_hb_slots < 1 || p->mp_hb_slots > VIBEFS_MKFS_HB_SLOTS_MAX) {
		snprintf(msg, msglen, "heartbeat slots must be 1 to %d",
		    VIBEFS_MKFS_HB_SLOTS_MAX);
		return EINVAL;
	}
	return 0;
}

int
vibefs_mkfs_layout(const struct vibefs_mkfs_params *p,
    const struct vibefs_dev *dev, struct vibefs_mkfs_disk *md, char *msg,
    size_t msglen)
{
	struct vibefs_mkfs_params q;
	uint64_t full, dpb, end, avail, rem, need, size;
	int error;

	if (p->mp_region_shift == VIBEFS_MKFS_REGION_AUTO) {
		q = *p;
		q.mp_region_shift = vibefs_mkfs_region_shift(dev->dv_size);
		p = &q;
	}
	error = check_params(p, msg, msglen);
	if (error != 0)
		return error;
	memset(md, 0, sizeof(*md));
	if (dev->dv_part) {
		/* No GPT: the file system is the whole device given. */
		error = dev->dv_sector < 512 || dev->dv_sector > 4096 ||
		    (dev->dv_sector & (dev->dv_sector - 1)) != 0 ? EINVAL : 0;
		md->md_gpt.gl_sector = dev->dv_sector;
	} else
		error = vibefs_gpt_layout(dev->dv_size, dev->dv_sector,
		    &md->md_gpt);
	if (error == EINVAL) {
		snprintf(msg, msglen, "%s: unsupported sector size %u",
		    dev->dv_name, dev->dv_sector);
		return error;
	}
	if (error != 0)
		goto small;
	if (dev->dv_part) {
		md->md_part_off = 0;
		md->md_part_blocks = dev->dv_size / VIBEFS_META_SIZE;
	} else {
		md->md_part_off = vibefs_gpt_part_offset(&md->md_gpt);
		md->md_part_blocks = vibefs_gpt_part_bytes(&md->md_gpt) /
		    VIBEFS_META_SIZE;
	}

	full = 1ull << (p->mp_region_shift - VIBEFS_META_SHIFT);
	dpb = 1ull << (p->mp_data_shift - VIBEFS_META_SHIFT);
	md->md_first_pos = vibefs_dmap_first_pos((uint32_t)dpb);
	if (md->md_part_blocks < md->md_first_pos + VIBEFS_LABEL_BLOCKS)
		goto small;
	end = vibefs_label_backup_pos(md->md_part_blocks);
	avail = end - md->md_first_pos;
	md->md_nfull = avail / full;

	/*
	 * The last region holds whole data blocks only, and exists if at
	 * least 64 of them fit after its header and bitmap.
	 */
	rem = (avail - md->md_nfull * full) / dpb * dpb;
	need = DIV_UP(1 + vibefs_bitmap_blocks((uint32_t)full), dpb) * dpb +
	    VIBEFS_REGION_MIN_DATA_BLOCKS * dpb;
	md->md_last_blocks = rem >= need ? (uint32_t)rem : 0;
	md->md_nregions = md->md_nfull + (md->md_last_blocks != 0);
	if (md->md_nregions == 0)
		goto small;
	/*
	 * The first region also holds both copies of the region map: a full
	 * one has to keep a data block besides them, a smaller one what any
	 * region has at least.
	 */
	md->md_map_blocks = vibefs_dmap_initial(md->md_nregions);
	size = md->md_nfull != 0 ? full : md->md_last_blocks;
	need = DIV_UP(1 + vibefs_bitmap_blocks((uint32_t)full) +
	    2 * (uint64_t)md->md_map_blocks, dpb) * dpb +
	    (md->md_nfull != 0 ? 1 : VIBEFS_REGION_MIN_DATA_BLOCKS) * dpb;
	if (size < need)
		goto small;
	return 0;
small:
	snprintf(msg, msglen, "%s: too small for a region with %d data "
	    "blocks", dev->dv_name, VIBEFS_REGION_MIN_DATA_BLOCKS);
	return ENOSPC;
}

static uint32_t
region_size(const struct vibefs_mkfs_disk *md, uint64_t k, uint32_t full)
{
	return k < md->md_nfull ? full : md->md_last_blocks;
}

static void
r0_plan(struct r0_layout *l, uint32_t start, uint32_t nfsum,
    uint32_t hb_slots, uint32_t njrnl)
{
	uint32_t b = start;

	l->start = start;
	l->ig = b;
	b += VIBEFS_INODE_GROUP_BLOCKS;
	l->imap = b++;
	l->idx = b;
	l->nidx = VIBEFS_IMAP_IDX_BLOCKS;
	b += l->nidx;
	l->fsum = b;
	l->nfsum = nfsum;
	b += l->nfsum;
	l->devs = b;
	/* At its largest: nothing enlarges it later. */
	l->ndevs = DIV_UP((uint32_t)VIBEFS_MEMBERS_MAX,
	    (uint32_t)VIBEFS_DEVS_PER_BLOCK);
	b += l->ndevs;
	l->svleaf = b++;
	l->logs = b++;
	l->nodes = b++;
	l->hb = b;
	l->nhb = hb_slots;
	b += hb_slots;
	l->end = b;
	l->jrnl = b;
	l->njrnl = njrnl;
	l->jend = b + njrnl;
	l->nused = VIBEFS_SINO_JOURNAL + 1 - VIBEFS_INO_RESERVED;
}

/* Header of block i of a vector system file. */
static void
sysfile_init(struct vibefs_sysfile_block *sf, uint32_t block, uint32_t i,
    const vibefs_uuid_t *meta_uuid, vibefs_ino_t owner, uint16_t type,
    uint16_t entsize, uint16_t perblock)
{
	struct vibefs_hdr_sysfile *hs;

	vibefs_hdr_init(&sf->sf_hdr, VIBEFS_MAGIC_SYSFILE, vibefs_baddr(0, block),
	    1, meta_uuid, owner, type, 0);
	hs = (struct vibefs_hdr_sysfile *)sf->sf_hdr.h_specific;
	vibefs_le32_set(&hs->hs_first, i * perblock);
	vibefs_le16_set(&hs->hs_entsize, entsize);
	vibefs_le16_set(&hs->hs_perblock, perblock);
}

/* The header is not sealed: the caller does it. */
void
vibefs_mkfs_log_table(void *buf, vibefs_baddr_t addr, uint64_t version,
    const vibefs_uuid_t *meta_uuid, uint64_t blocks)
{
	struct vibefs_sysfile_block *sf = buf;
	struct vibefs_hdr_sysfile *hs;

	memset(sf, 0, VIBEFS_META_SIZE);
	vibefs_hdr_init(&sf->sf_hdr, VIBEFS_MAGIC_SYSFILE, addr, version,
	    meta_uuid, VIBEFS_SINO_LOGS, VIBEFS_T_LOGS, 0);
	hs = (struct vibefs_hdr_sysfile *)sf->sf_hdr.h_specific;
	vibefs_le16_set(&hs->hs_entsize, sizeof(struct vibefs_log_entry));
	vibefs_le16_set(&hs->hs_perblock, VIBEFS_LOGS_PER_BLOCK);
	vibefs_le64_set(&sf->sf_u.log[0].l_ino, VIBEFS_SINO_JOURNAL);
	vibefs_le64_set(&sf->sf_u.log[0].l_size, blocks);
}

static void
inode_times(struct vibefs_inode *ino, const struct vibefs_timespec *now)
{
	vibefs_time_set(&ino->i_atime, now);
	vibefs_time_set(&ino->i_mtime, now);
	vibefs_time_set(&ino->i_ctime, now);
	vibefs_time_set(&ino->i_btime, now);
}

/* A system inode: S_IFREG 0600, nlink 1, subvolume 0, flag SYSTEM. */
static void
sys_inode(struct vibefs_inode *ino, uint8_t format,
    const struct vibefs_timespec *now)
{
	vibefs_le16_set(&ino->i_mode, VIBEFS_S_IFREG | 0600);
	ino->i_format = format;
	vibefs_le32_set(&ino->i_nlink, 1);
	vibefs_le32_set(&ino->i_iflags, VIBEFS_IF_SYSTEM);
	inode_times(ino, now);
}

/* A vector system file: one extent of n blocks starting at block. */
static void
sys_inode_vector(struct vibefs_inode *ino, uint32_t block, uint32_t n,
    const struct vibefs_timespec *now)
{
	struct vibefs_extent *e = &ino->i_u.ext.ie_ext[0];

	sys_inode(ino, VIBEFS_IFMT_EXTENTS, now);
	vibefs_le64_set(&ino->i_size, (uint64_t)n * VIBEFS_META_SIZE);
	vibefs_le64_set(&ino->i_blocks, n);
	vibefs_le16_set(&ino->i_u.ext.ie_count, 1);
	vibefs_le64_set(&e->e_off, 0);
	vibefs_le64_set(&e->e_addr, vibefs_baddr(0, block));
	vibefs_le32_set(&e->e_len, n);
	vibefs_le32_set(&e->e_flags, 0);
}

/* A system tree with a single leaf, or empty (leaf = 0). */
static void
sys_inode_tree(struct vibefs_inode *ino, uint32_t leaf,
    const struct vibefs_timespec *now)
{
	struct vibefs_ino_btroot *r = &ino->i_u.root;

	sys_inode(ino, VIBEFS_IFMT_SYSTREE, now);
	vibefs_le16_set(&r->ir_level, 1);
	if (leaf != 0) {
		vibefs_le64_set(&ino->i_blocks, 1);
		vibefs_le16_set(&r->ir_count, 1);
		vibefs_le64_set(&r->ir_ptrs[0].p_key, 0);
		vibefs_le64_set(&r->ir_ptrs[0].p_child, vibefs_baddr(0, leaf));
	}
}

/* A leaf with one record at the end of the block. */
static void
leaf_one(struct vibefs_bt_node *n, uint32_t block,
    const vibefs_uuid_t *meta_uuid, uint64_t owner, uint16_t type,
    uint64_t key, const void *rec, uint16_t size)
{
	struct vibefs_hdr_btree *hn;
	uint16_t off = (uint16_t)(VIBEFS_META_SIZE - size);

	vibefs_hdr_init(&n->bt_hdr, VIBEFS_MAGIC_BTNODE, vibefs_baddr(0, block),
	    1, meta_uuid, owner, type, 0);
	hn = (struct vibefs_hdr_btree *)n->bt_hdr.h_specific;
	vibefs_le16_set(&hn->hn_nitems, 1);
	vibefs_le16_set(&hn->hn_data_start, off);
	vibefs_le64_set(&n->bt_u.items[0].it_key, key);
	vibefs_le16_set(&n->bt_u.items[0].it_off, off);
	vibefs_le16_set(&n->bt_u.items[0].it_size, size);
	memcpy((uint8_t *)n + off, rec, size);
}

/*
 * Region 0's metadata after the bitmap: inode group, inode group tree,
 * system files and subvolume table. Region map and free summary entries
 * are filled in by the caller; everything here is sealed by
 * r0_seal() once they are.
 */
static int
r0_build(uint8_t *meta, const struct r0_layout *l,
    const struct vibefs_mkfs_params *p, const vibefs_uuid_t *meta_uuid,
    const struct vibefs_member *members, unsigned ndevs,
    const struct vibefs_mkfs_disk *md, const struct vibefs_timespec *now,
    vibefs_baddr_t imap_b)
{
#define BLK(b)	(meta + (size_t)((b) - l->start) * VIBEFS_META_SIZE)
	struct vibefs_inode *inos = (struct vibefs_inode *)BLK(l->ig);
	struct vibefs_inode *root = &inos[VIBEFS_SINO_ROOT];
	struct vibefs_imap map;
	vibefs_ino_t ino;
	int error;
	struct vibefs_sysfile_block *sf;
	struct vibefs_hb_slot *hb;
	struct {
		struct vibefs_subvol_rec r;
		char name[sizeof(VIBEFS_SUBVOL_ROOT_NAME) - 1];
	} sv;
	unsigned d, s;
	uint32_t i;

	/* All 64 inodes of the chunk exist; the unused ones are free. */
	for (s = 0; s < VIBEFS_INODE_GROUP; s++) {
		vibefs_le32_set(&inos[s].i_magic, VIBEFS_MAGIC_INODE);
		vibefs_le64_set(&inos[s].i_ino, s);
		vibefs_le64_set(&inos[s].i_version, 1);
		vibefs_le64_set(&inos[s].i_gen, 1);
	}
	sys_inode(&inos[VIBEFS_SINO_SPARE], VIBEFS_IFMT_EXTENTS, now);
	sys_inode_vector(&inos[VIBEFS_SINO_FSUM], l->fsum, l->nfsum, now);
	sys_inode_vector(&inos[VIBEFS_SINO_DEVS], l->devs, l->ndevs, now);
	sys_inode_tree(&inos[VIBEFS_SINO_SUBVOLS], l->svleaf, now);
	sys_inode_tree(&inos[VIBEFS_SINO_ORPHANS], 0, now);
	sys_inode_vector(&inos[VIBEFS_SINO_LOGS], l->logs, 1, now);
	sys_inode_vector(&inos[VIBEFS_SINO_NODES], l->nodes, 1, now);
	sys_inode_vector(&inos[VIBEFS_SINO_HB], l->hb, l->nhb, now);
	sys_inode_vector(&inos[VIBEFS_SINO_JOURNAL], l->jrnl, l->njrnl,
	    now);
	sys_inode_vector(&inos[VIBEFS_SINO_IMAP], l->idx, l->nidx, now);

	/* Root directory of subvolume 0: empty, inline, its own parent. */
	vibefs_le16_set(&root->i_mode, VIBEFS_S_IFDIR | 0755);
	root->i_format = VIBEFS_IFMT_DIRINLINE;
	vibefs_le32_set(&root->i_uid, p->mp_uid);
	vibefs_le32_set(&root->i_gid, p->mp_gid);
	vibefs_le32_set(&root->i_nlink, 2);
	vibefs_le64_set(&root->i_parent, VIBEFS_SINO_ROOT);
	inode_times(root, now);

	/* The inode map: chunk 0, with the system inodes taken. */
	vibefs_imap_init(&map);
	error = vibefs_imap_add_block(&map);
	if (error == 0)
		error = vibefs_imap_place(&map, 0, vibefs_baddr(0, l->ig));
	for (s = 0; s < l->nused && error == 0; s++)
		error = vibefs_imap_alloc(&map, 0, &ino);
	if (error != 0) {
		vibefs_imap_destroy(&map);
		return error;
	}
	vibefs_imap_encode(&map, 0, (struct vibefs_imap_block *)BLK(l->imap),
	    vibefs_baddr(0, l->imap), 1, meta_uuid);
	vibefs_imap_destroy(&map);

	/* Its index: map block 0 and no other. */
	for (i = 0; i < l->nidx; i++)
		sysfile_init((struct vibefs_sysfile_block *)BLK(l->idx + i),
		    l->idx + i, i, meta_uuid, VIBEFS_SINO_IMAP,
		    VIBEFS_T_IMAP_INDEX, sizeof(struct vibefs_imap_idx),
		    VIBEFS_IMAP_IDX_PER_BLOCK);
	sf = (struct vibefs_sysfile_block *)BLK(l->idx);
	vibefs_le64_set(&sf->sf_u.imap[0].ix_a, vibefs_baddr(0, l->imap));
	vibefs_le64_set(&sf->sf_u.imap[0].ix_b, imap_b);

	/* Subvolume table: subvolume 0, "root". */
	memset(&sv, 0, sizeof(sv));
	vibefs_le64_set(&sv.r.sv_root, VIBEFS_SINO_ROOT);
	sv.r.sv_state = VIBEFS_SUBVOL_ACTIVE;
	sv.r.sv_kind = VIBEFS_SVKIND_SUBVOL;
	sv.r.sv_namelen = sizeof(sv.name);
	vibefs_le64_set(&sv.r.sv_used_inodes, 1);
	vibefs_time16_set(&sv.r.sv_ctime, now);
	memcpy(sv.name, VIBEFS_SUBVOL_ROOT_NAME, sizeof(sv.name));
	_Static_assert(sizeof(sv) == sizeof(sv.r) + sizeof(sv.name),
	    "subvolume record without padding");
	leaf_one((struct vibefs_bt_node *)BLK(l->svleaf), l->svleaf,
	    meta_uuid, VIBEFS_SINO_SUBVOLS, VIBEFS_T_SUBVOLS,
	    VIBEFS_SUBVOL_ROOT_ID, &sv, sizeof(sv));

	/* Vector system files. */
	for (i = 0; i < l->nfsum; i++)
		sysfile_init((struct vibefs_sysfile_block *)BLK(l->fsum + i),
		    l->fsum + i, i, meta_uuid, VIBEFS_SINO_FSUM,
		    VIBEFS_T_FREE_SUMMARY, sizeof(struct vibefs_fsum_entry),
		    VIBEFS_FSUM_PER_BLOCK);
	for (i = 0; i < l->ndevs; i++)
		sysfile_init((struct vibefs_sysfile_block *)BLK(l->devs + i),
		    l->devs + i, i, meta_uuid, VIBEFS_SINO_DEVS,
		    VIBEFS_T_DEVICES, sizeof(struct vibefs_dev_entry),
		    VIBEFS_DEVS_PER_BLOCK);
	for (d = 0; d < ndevs; d++) {
		struct vibefs_dev_entry *de;

		sf = (struct vibefs_sysfile_block *)BLK(l->devs +
		    d / VIBEFS_DEVS_PER_BLOCK);
		de = &sf->sf_u.dev[d % VIBEFS_DEVS_PER_BLOCK];
		de->d_dev_uuid = members[d].m_dev_uuid;
		vibefs_le32_set(&de->d_index, d);
		de->d_state = VIBEFS_DEV_ACTIVE;
		de->d_role = VIBEFS_ROLE_DATA;
		vibefs_le64_set(&de->d_size, md[d].md_part_blocks);
		vibefs_le32_set(&de->d_sector, md[d].md_gpt.gl_sector);
	}

	/* Log table: entry 0 for node slot 0; it is sealed with the rest. */
	vibefs_mkfs_log_table(BLK(l->logs), vibefs_baddr(0, l->logs), 1,
	    meta_uuid, l->njrnl);
	/* Node table: no nodes yet. */
	sysfile_init((struct vibefs_sysfile_block *)BLK(l->nodes), l->nodes, 0,
	    meta_uuid, VIBEFS_SINO_NODES, VIBEFS_T_NODES,
	    sizeof(struct vibefs_node_entry), VIBEFS_NODES_PER_BLOCK);

	/* Heartbeat: one slot per block, counter 0. */
	for (i = 0; i < l->nhb; i++) {
		hb = (struct vibefs_hb_slot *)BLK(l->hb + i);
		vibefs_hdr_init(&hb->hb_hdr, VIBEFS_MAGIC_HEARTBEAT,
		    vibefs_baddr(0, l->hb + i), 1, meta_uuid,
		    VIBEFS_SINO_HB, VIBEFS_T_NONE, 0);
		vibefs_le16_set(&hb->hb_slot, (uint16_t)i);
	}
#undef BLK
	return 0;
}

static void
r0_seal(uint8_t *meta, const struct r0_layout *l, uint32_t seed)
{
	struct vibefs_inode *inos;
	uint32_t b;
	unsigned s;

	for (b = l->start; b < l->end; b++) {
		if (b >= l->ig && b < l->ig + VIBEFS_INODE_GROUP_BLOCKS)
			continue;
		vibefs_hdr_seal(meta + (size_t)(b - l->start) *
		    VIBEFS_META_SIZE, seed);
	}
	inos = (struct vibefs_inode *)(meta + (size_t)(l->ig - l->start) *
	    VIBEFS_META_SIZE);
	for (s = 0; s < VIBEFS_INODE_GROUP; s++)
		vibefs_inode_seal(&inos[s], seed);
}

/* Records a finished region in the free summary. */
static void
r0_account(uint8_t *meta, const struct r0_layout *l, uint32_t r,
    uint32_t nfree, uint32_t free_inodes, uint32_t largest)
{
	struct vibefs_sysfile_block *sf;
	struct vibefs_fsum_entry *fs;

	sf = (struct vibefs_sysfile_block *)(meta + (size_t)(l->fsum - l->start +
	    r / VIBEFS_FSUM_PER_BLOCK) * VIBEFS_META_SIZE);
	fs = &sf->sf_u.fsum[r % VIBEFS_FSUM_PER_BLOCK];
	vibefs_le32_set(&fs->fs_free_blocks, nfree);
	vibefs_le32_set(&fs->fs_free_inodes, free_inodes);
	vibefs_le32_set(&fs->fs_largest_free, largest);
	vibefs_le32_set(&fs->fs_flags, VIBEFS_FSUM_VALID);
}

/*
 * The region map of disk d: one extent, copy A after the bitmap of its
 * first region and copy B at the end of that region. sb gets the label
 * part that says so.
 */
static void
disk_map_place(struct vibefs_sb *sb, const struct vibefs_mkfs_disk *md,
    uint32_t full)
{
	uint32_t size = region_size(md, 0, full);

	vibefs_le32_set(&sb->sb_map_next, 0);
	memset(sb->sb_map_ext, 0, sizeof(sb->sb_map_ext));
	(void)vibefs_dmap_add_extent(sb, md->md_first_pos + 1 +
	    vibefs_bitmap_blocks(full), md->md_first_pos + size -
	    md->md_map_blocks, md->md_map_blocks);
}

/* Writes both copies of the map of disk d. */
static int
disk_map_write(const struct vibefs_mkfs_disk *md, unsigned d,
    struct vibefs_dev *dev, const vibefs_uuid_t *meta_uuid, uint32_t full,
    struct vibefs_sb *sb)
{
	uint32_t seed = vibefs_meta_crc_seed(meta_uuid);
	struct vibefs_sysfile_block *sf;
	uint32_t b, i;
	uint64_t k, at[2];
	int c, error = 0;

	disk_map_place(sb, md, full);
	sf = vibefs_os_alloc(VIBEFS_META_SIZE);
	if (sf == NULL)
		return ENOMEM;
	for (b = 0; b < md->md_map_blocks && error == 0; b++) {
		vibefs_dmap_block_init(sf, meta_uuid, d, b);
		for (i = 0; i < VIBEFS_RMAP_PER_BLOCK; i++) {
			struct vibefs_dmap_entry *de = &sf->sf_u.dmap[i];

			k = (uint64_t)b * VIBEFS_RMAP_PER_BLOCK + i;
			if (k >= md->md_nregions)
				break;
			vibefs_le32_set(&de->de_region,
			    md->md_first_region + (uint32_t)k);
			vibefs_le32_set(&de->de_size,
			    region_size(md, k, full));
			vibefs_le64_set(&de->de_pos,
			    md->md_first_pos + k * full);
			de->de_state = VIBEFS_REGION_ACTIVE;
			de->de_type = VIBEFS_RTYPE_MIXED;
			vibefs_le32_set(&de->de_seq, 1);
		}
		vibefs_hdr_seal(sf, seed);
		error = vibefs_dmap_where(sb, b, at);
		for (c = 0; c < 2 && error == 0; c++)
			error = vibefs_dev_write(dev, md->md_part_off +
			    at[c] * VIBEFS_META_SIZE, sf, VIBEFS_META_SIZE);
	}
	vibefs_os_free(sf, VIBEFS_META_SIZE);
	return error;
}

static void
sb_build(struct vibefs_sb *sb, const struct vibefs_mkfs_params *p,
    const vibefs_uuid_t *fs_uuid, const vibefs_uuid_t *meta_uuid,
    const struct r0_layout *l, unsigned ndevs, uint32_t nregions,
    const struct vibefs_timespec *now, unsigned crit_dev, uint64_t crit_pos,
    uint32_t crit_blocks)
{
	memset(sb, 0, sizeof(*sb));
	/* Own address: set by vibefs_label_write. Generation 1. */
	vibefs_hdr_init(&sb->sb_hdr, VIBEFS_MAGIC_SB, 0, 1, meta_uuid, 0,
	    VIBEFS_T_NONE, 0);
	vibefs_le32_set(&sb->sb_format, VIBEFS_FORMAT_VERSION);
	sb->sb_fs_uuid = *fs_uuid;
	memcpy(sb->sb_name, p->mp_name, strlen(p->mp_name));
	vibefs_time16_set(&sb->sb_ctime, now);

	sb->sb_meta_shift = VIBEFS_META_SHIFT;
	sb->sb_data_shift = (uint8_t)p->mp_data_shift;
	sb->sb_region_shift = (uint8_t)p->mp_region_shift;
	sb->sb_inode_shift = VIBEFS_INODE_SHIFT;

	vibefs_le64_set(&sb->sb_compat,
	    p->mp_multihost ? VIBEFS_COMPAT_MULTIHOST : 0);
	vibefs_le64_set(&sb->sb_ro_compat, 0);
	vibefs_le64_set(&sb->sb_incompat,
	    VIBEFS_INCOMPAT_LOG);

	vibefs_le64_set(&sb->sb_free_summary, VIBEFS_SINO_FSUM);
	vibefs_le64_set(&sb->sb_devices, VIBEFS_SINO_DEVS);
	vibefs_le64_set(&sb->sb_subvols, VIBEFS_SINO_SUBVOLS);
	vibefs_le64_set(&sb->sb_orphans, VIBEFS_SINO_ORPHANS);
	vibefs_le64_set(&sb->sb_logs, VIBEFS_SINO_LOGS);
	vibefs_le64_set(&sb->sb_nodes, VIBEFS_SINO_NODES);
	vibefs_le64_set(&sb->sb_heartbeat, VIBEFS_SINO_HB);
	vibefs_le64_set(&sb->sb_inode_chunk0, vibefs_baddr(0, l->ig));
	vibefs_le64_set(&sb->sb_imap, VIBEFS_SINO_IMAP);

	/* Second copy of the critical metadata of region 0 (R31). */
	vibefs_le32_set(&sb->sb_crit_dev, crit_dev);
	vibefs_le32_set(&sb->sb_crit_blocks, crit_blocks);
	vibefs_le64_set(&sb->sb_crit_pos, crit_pos);

	vibefs_le32_set(&sb->sb_state, VIBEFS_SB_CLEAN);
	vibefs_le32_set(&sb->sb_ndisks, ndevs);
	vibefs_le32_set(&sb->sb_nregions, nregions);
	/* Generation 1 is taken by the inodes of chunk 0. */
	vibefs_le64_set(&sb->sb_inode_gen, 2);
	vibefs_os_random(sb->sb_hash_seed, sizeof(sb->sb_hash_seed));
	vibefs_time16_set(&sb->sb_write_time, now);
}

/*
 * The second copy of the critical metadata: the block of system inodes,
 * the blocks of the device table and those of the inode map index, in
 * this order, as they are in meta (already sealed).
 */
static int
write_crit(const struct r0_layout *l, const uint8_t *meta,
    struct vibefs_dev *dev, uint64_t off)
{
#define BLK(b)	(meta + (size_t)((b) - l->start) * VIBEFS_META_SIZE)
	int error;

	error = vibefs_dev_write(dev, off, BLK(l->ig),
	    VIBEFS_SINO_BLOCKS * VIBEFS_META_SIZE);
	off += VIBEFS_SINO_BLOCKS * VIBEFS_META_SIZE;
	if (error == 0)
		error = vibefs_dev_write(dev, off, BLK(l->devs),
		    (size_t)l->ndevs * VIBEFS_META_SIZE);
	if (error == 0)
		error = vibefs_dev_write(dev, off + (uint64_t)l->ndevs *
		    VIBEFS_META_SIZE, BLK(l->idx),
		    (size_t)l->nidx * VIBEFS_META_SIZE);
#undef BLK
	return error;
}

static int
io_fail(int error, const char *what, const struct vibefs_dev *dev,
    char *msg, size_t msglen)
{
	snprintf(msg, msglen, "%s: %s failed (errno %d)", dev->dv_name, what,
	    error);
	return error;
}

int
vibefs_mkfs(const struct vibefs_mkfs_params *p,
    struct vibefs_dev *const *devs, unsigned ndevs,
    struct vibefs_mkfs_result *res, char *msg, size_t msglen)
{
	struct vibefs_mkfs_disk *md = NULL;
	struct vibefs_member *members = NULL;
	struct vibefs_sb *sb = NULL;
	struct vibefs_mkfs_params q;
	struct vibefs_region_img ri;
	struct vibefs_timespec now;
	struct r0_layout l;
	vibefs_uuid_t fs_uuid, meta_uuid, disk_guid;
	uint8_t *meta = NULL, *zero = NULL, *jsb = NULL;
	size_t metabytes = 0;
	uint64_t nregions = 0, k, pos, total = 0, nfree_all = 0, dpb, jblocks;
	uint32_t full, size, r, seed, nfree, largest;
	uint32_t crit_n, crit_region, crit_start = 0, crit_size, crit_tail;
	uint32_t nfsum, map_start, r0_size;
	uint64_t crit_pos = 0;
	unsigned crit_dev;
	unsigned d;
	int error;

	msg[0] = '\0';
	if (ndevs == 0 || ndevs > VIBEFS_MEMBERS_MAX) {
		snprintf(msg, msglen, "1 to %d devices", (int)VIBEFS_MEMBERS_MAX);
		return EINVAL;
	}
	md = vibefs_os_alloc(ndevs * sizeof(*md));
	members = vibefs_os_alloc(ndevs * sizeof(*members));
	sb = vibefs_os_alloc(sizeof(*sb));
	zero = vibefs_os_alloc(VIBEFS_LABEL_SIZE);
	if (md == NULL || members == NULL || sb == NULL || zero == NULL) {
		error = ENOMEM;
		snprintf(msg, msglen, "out of memory");
		goto out;
	}

	/* One region size for the file system: what its largest disk needs. */
	if (p->mp_region_shift == VIBEFS_MKFS_REGION_AUTO) {
		q = *p;
		for (d = 0; d < ndevs; d++) {
			unsigned s = vibefs_mkfs_region_shift(devs[d]->dv_size);

			if (s > q.mp_region_shift)
				q.mp_region_shift = s;
		}
		p = &q;
	}

	/* Layout of every device; regions numbered across them in order. */
	for (d = 0; d < ndevs; d++) {
		error = vibefs_mkfs_layout(p, devs[d], &md[d], msg, msglen);
		if (error != 0)
			goto out;
		md[d].md_first_region = (uint32_t)nregions;
		nregions += md[d].md_nregions;
		if (nregions > VIBEFS_NREGIONS_MAX) {
			error = EINVAL;
			snprintf(msg, msglen, "too many regions; use larger "
			    "regions");
			goto out;
		}
	}
	full = 1u << (p->mp_region_shift - VIBEFS_META_SHIFT);
	jblocks = p->mp_journal_blocks;
	if (jblocks == VIBEFS_MKFS_JOURNAL_DEFAULT) {
		for (d = 0, total = 0; d < ndevs; d++)
			total += md[d].md_nfull * full + md[d].md_last_blocks;
		jblocks = vibefs_mkfs_journal_default(total);
		total = 0;
		/*
		 * The journal is one extent of region 0: it takes at most
		 * half of it, but never less than the smallest journal.
		 */
		if (jblocks > region_size(&md[0], 0, full) / 2)
			jblocks = region_size(&md[0], 0, full) / 2;
		if (jblocks < VIBEFS_MKFS_JOURNAL_MIN)
			jblocks = VIBEFS_MKFS_JOURNAL_MIN;
	}
	dpb = 1ull << (p->mp_data_shift - VIBEFS_META_SHIFT);

	/*
	 * Region 0 must hold the system files and a data block. The free
	 * summary is only a hint: it gets room to spare for regions that
	 * come later, and those past it are read from their headers.
	 */
	r0_size = region_size(&md[0], 0, full);
	nfsum = r0_size / 256 < 32 ? r0_size / 256 : 32;
	if (nfsum < DIV_UP((uint32_t)nregions, (uint32_t)VIBEFS_FSUM_PER_BLOCK))
		nfsum = DIV_UP((uint32_t)nregions,
		    (uint32_t)VIBEFS_FSUM_PER_BLOCK);
	map_start = 1 + vibefs_bitmap_blocks(full);
	r0_plan(&l, map_start + md[0].md_map_blocks, nfsum, p->mp_hb_slots,
	    (uint32_t)jblocks);
	if (DIV_UP((uint64_t)l.jend, dpb) * dpb + dpb >
	    r0_size - md[0].md_map_blocks) {
		error = ENOSPC;
		snprintf(msg, msglen, "%s: the journal does not fit the first "
		    "region; use a smaller journal, a larger disk or a larger "
		    "region", devs[0]->dv_name);
		goto out;
	}

	/*
	 * Second copy of the critical metadata (R31): the last blocks of
	 * the last region of the last disk, so that it is on another disk
	 * when there are two or more, and far from region 0 when there are
	 * two or more regions. With a single region, it ends region 0.
	 */
	crit_n = VIBEFS_SINO_BLOCKS + l.ndevs + l.nidx;
	crit_dev = ndevs - 1;
	crit_region = md[crit_dev].md_first_region +
	    (uint32_t)md[crit_dev].md_nregions - 1;
	crit_size = region_size(&md[crit_dev], md[crit_dev].md_nregions - 1,
	    full);
	/*
	 * The block before the area takes copy B of map block 0. In the
	 * first region of a disk, the area ends where copy B of the region
	 * map starts, and copy A of it follows the bitmap.
	 */
	crit_tail = 0;
	map_start = 1 + vibefs_bitmap_blocks(full);
	if (md[crit_dev].md_nregions == 1) {
		crit_tail = md[crit_dev].md_map_blocks;
		map_start += md[crit_dev].md_map_blocks;
	}
	if (crit_size < crit_n + 1 + crit_tail ||
	    (crit_region == 0 ? DIV_UP((uint64_t)l.jend, dpb) * dpb + dpb :
	    map_start) > crit_size - crit_tail - crit_n - 1) {
		error = ENOSPC;
		snprintf(msg, msglen, "%s: last region too small for the "
		    "second copy of the critical metadata",
		    devs[crit_dev]->dv_name);
		goto out;
	}
	crit_start = crit_size - crit_tail - crit_n;
	crit_pos = md[crit_dev].md_first_pos +
	    (uint64_t)(md[crit_dev].md_nregions - 1) * full + crit_start;
	metabytes = (size_t)(l.end - l.start) * VIBEFS_META_SIZE;
	meta = vibefs_os_alloc(metabytes);
	if (meta == NULL) {
		error = ENOMEM;
		snprintf(msg, msglen, "out of memory");
		goto out;
	}

	/*
	 * Identity. meta_uuid starts equal to fs_uuid and never changes;
	 * fs_uuid changes with vibefsctl recreate.
	 */
	vibefs_uuid_generate(&fs_uuid);
	meta_uuid = fs_uuid;
	seed = vibefs_meta_crc_seed(&meta_uuid);
	vibefs_os_realtime(&now);
	for (d = 0; d < ndevs; d++) {
		vibefs_uuid_generate(&members[d].m_dev_uuid);
		vibefs_le32_set(&members[d].m_index, d);
		vibefs_le32_set(&members[d].m_state, VIBEFS_DEV_ACTIVE);
		vibefs_le64_set(&members[d].m_size, md[d].md_part_blocks);
	}

	/* Old labels go first, so that a failure leaves no valid label. */
	for (d = 0; d < ndevs; d++) {
		error = vibefs_mkfs_clear(devs[d], zero);
		if (error != 0) {
			io_fail(error, "write", devs[d], msg, msglen);
			goto out;
		}
		error = vibefs_dev_write(devs[d], md[d].md_part_off +
		    VIBEFS_LABEL_PRIMARY * VIBEFS_META_SIZE, zero,
		    VIBEFS_LABEL_SIZE);
		if (error == 0)
			error = vibefs_dev_write(devs[d], md[d].md_part_off +
			    vibefs_label_backup_pos(md[d].md_part_blocks) *
			    VIBEFS_META_SIZE, zero, VIBEFS_LABEL_SIZE);
		if (error != 0) {
			io_fail(error, "write", devs[d], msg, msglen);
			goto out;
		}
	}

	error = r0_build(meta, &l, p, &meta_uuid, members, ndevs, md, &now,
	    vibefs_baddr(crit_region, crit_start - 1));
	if (error != 0) {
		snprintf(msg, msglen, "out of memory");
		goto out;
	}

	/* Every region: header and bitmap; region 0 also its metadata. */
	for (d = 0; d < ndevs; d++) {
		for (k = 0; k < md[d].md_nregions; k++) {
			r = md[d].md_first_region + (uint32_t)k;
			size = region_size(&md[d], k, full);
			pos = md[d].md_first_pos + k * full;
			error = vibefs_region_img_init(&ri, r, size, full);
			if (error != 0) {
				snprintf(msg, msglen, "out of memory");
				goto out;
			}
			/* The two copies of the map of this disk. */
			if (k == 0) {
				vibefs_region_img_mark(&ri, 1 +
				    vibefs_bitmap_blocks(full),
				    md[d].md_map_blocks);
				vibefs_region_img_mark(&ri,
				    size - md[d].md_map_blocks,
				    md[d].md_map_blocks);
			}
			if (r == 0)
				vibefs_region_img_mark(&ri, l.start,
				    l.jend - l.start);
			if (r == crit_region)
				vibefs_region_img_mark(&ri, crit_start - 1,
				    crit_n + 1);
			if (r == 0)
				vibefs_region_img_finish(&ri, &meta_uuid,
				    VIBEFS_INODE_GROUP -
				    VIBEFS_INO_RESERVED - l.nused, 0);
			else
				vibefs_region_img_finish(&ri, &meta_uuid, 0, 0);
			vibefs_region_img_count(&ri, &nfree, &largest);
			r0_account(meta, &l, r, nfree,
			    r == 0 ? VIBEFS_INODE_GROUP -
			    VIBEFS_INO_RESERVED - l.nused : 0,
			    largest);
			total += size;
			nfree_all += nfree;
			error = vibefs_region_img_write(&ri, devs[d],
			    md[d].md_part_off + pos * VIBEFS_META_SIZE);
			vibefs_region_img_free(&ri);
			if (error != 0) {
				io_fail(error, "write", devs[d], msg, msglen);
				goto out;
			}
		}
	}
	r0_seal(meta, &l, seed);
	error = vibefs_dev_write(devs[0], md[0].md_part_off +
	    (md[0].md_first_pos + l.start) * VIBEFS_META_SIZE, meta, metabytes);
	if (error != 0) {
		io_fail(error, "write", devs[0], msg, msglen);
		goto out;
	}
	jsb = vibefs_os_alloc(VIBEFS_META_SIZE);
	if (jsb == NULL) {
		error = ENOMEM;
		snprintf(msg, msglen, "out of memory");
		goto out;
	}
	vibefs_journal_mkfs_sb(jsb, l.njrnl, &meta_uuid);
	error = vibefs_dev_write(devs[0], md[0].md_part_off +
	    (md[0].md_first_pos + l.jrnl) * VIBEFS_META_SIZE, jsb,
	    VIBEFS_META_SIZE);
	if (error != 0) {
		io_fail(error, "write", devs[0], msg, msglen);
		goto out;
	}
	error = write_crit(&l, meta, devs[crit_dev], md[crit_dev].md_part_off +
	    crit_pos * VIBEFS_META_SIZE);
	if (error != 0) {
		io_fail(error, "write", devs[crit_dev], msg, msglen);
		goto out;
	}
	/* Copy B of map block 0, next to the second copy. */
	{
		struct vibefs_imap_block *ib = (struct vibefs_imap_block *)
		    (void *)(meta + (size_t)(l.imap - l.start) *
		    VIBEFS_META_SIZE);

		/* Copy A is written: its buffer makes copy B. */
		vibefs_le64_set(&ib->ib_hdr.h_self,
		    vibefs_baddr(crit_region, crit_start - 1));
		vibefs_hdr_seal(ib, seed);
		error = vibefs_dev_write(devs[crit_dev],
		    md[crit_dev].md_part_off + (crit_pos - 1) *
		    VIBEFS_META_SIZE, ib, VIBEFS_META_SIZE);
		if (error != 0) {
			io_fail(error, "write", devs[crit_dev], msg, msglen);
			goto out;
		}
	}
	for (d = 0; d < ndevs; d++) {
		error = disk_map_write(&md[d], d, devs[d], &meta_uuid, full,
		    sb);
		if (error != 0) {
			io_fail(error, "write", devs[d], msg, msglen);
			goto out;
		}
		error = vibefs_dev_flush(devs[d]);

		if (error != 0) {
			io_fail(error, "flush", devs[d], msg, msglen);
			goto out;
		}
	}

	/* Labels and GPT: with them, the devices hold a file system. */
	sb_build(sb, p, &fs_uuid, &meta_uuid, &l, ndevs, (uint32_t)nregions,
	    &now, crit_dev, crit_pos, crit_n);
	for (d = 0; d < ndevs; d++) {
		sb->sb_dev_uuid = members[d].m_dev_uuid;
		vibefs_le32_set(&sb->sb_dev_index, d);
		vibefs_le32_set(&sb->sb_dev_sector, md[d].md_gpt.gl_sector);
		vibefs_le64_set(&sb->sb_dev_size, md[d].md_part_blocks);
		vibefs_le32_set(&sb->sb_region0_dev, 0);
		vibefs_le64_set(&sb->sb_region0_pos, md[0].md_first_pos);
		disk_map_place(sb, &md[d], full);
		error = vibefs_label_write(devs[d], md[d].md_part_off,
		    VIBEFS_LABEL_PRIMARY, sb, members, ndevs);
		if (error == 0)
			error = vibefs_label_write(devs[d], md[d].md_part_off,
			    vibefs_label_backup_pos(md[d].md_part_blocks), sb,
			    members, ndevs);
		if (error == 0 && !devs[d]->dv_part) {
			vibefs_uuid_generate(&disk_guid);
			error = vibefs_gpt_write(devs[d], &md[d].md_gpt,
			    &disk_guid, &members[d].m_dev_uuid, p->mp_name);
		}
		if (error == 0)
			error = vibefs_dev_flush(devs[d]);
		if (error != 0) {
			io_fail(error, "write", devs[d], msg, msglen);
			goto out;
		}
	}

	if (res != NULL) {
		res->mr_fs_uuid = fs_uuid;
		res->mr_meta_uuid = meta_uuid;
		res->mr_nregions = (uint32_t)nregions;
		res->mr_total_blocks = total;
		res->mr_free_blocks = nfree_all;
		res->mr_root = VIBEFS_SINO_ROOT;
		res->mr_journal_blocks = l.njrnl;
		res->mr_region_shift = p->mp_region_shift;
	}
	error = 0;
out:
	if (meta != NULL)
		vibefs_os_free(meta, metabytes);
	if (jsb != NULL)
		vibefs_os_free(jsb, VIBEFS_META_SIZE);
	if (zero != NULL)
		vibefs_os_free(zero, VIBEFS_LABEL_SIZE);
	if (sb != NULL)
		vibefs_os_free(sb, sizeof(*sb));
	if (members != NULL)
		vibefs_os_free(members, ndevs * sizeof(*members));
	if (md != NULL)
		vibefs_os_free(md, ndevs * sizeof(*md));
	return error;
}

/*
 * What an earlier use of the device could leave that vibefs_fs_open would
 * take for this file system's: the label of one without a GPT, at 64 KiB,
 * and, when there will be no GPT, the pieces of an old one at both ends.
 * zero holds VIBEFS_LABEL_SIZE zeros.
 */
int
vibefs_mkfs_clear(struct vibefs_dev *dev, const void *zero)
{
	const uint64_t at = (uint64_t)VIBEFS_LABEL_PRIMARY * VIBEFS_META_SIZE;
	uint64_t tail;
	int error = 0;

	if (dev->dv_size < at + VIBEFS_LABEL_SIZE)
		return 0;
	if (!dev->dv_part)
		return vibefs_dev_write(dev, at, zero, VIBEFS_LABEL_SIZE);
	error = vibefs_dev_write(dev, 0, zero, (size_t)at);
	if (error == 0)
		error = vibefs_dev_write(dev, at, zero, VIBEFS_LABEL_SIZE);
	tail = dev->dv_size % VIBEFS_META_SIZE;
	if (error == 0 && tail != 0)
		error = vibefs_dev_write(dev, dev->dv_size - tail, zero,
		    (size_t)tail);
	return error;
}

/* Signatures of what a partition or a volume is likely to hold. */
static int
probe_other(struct vibefs_dev *dev, uint64_t base, uint64_t size,
    const uint8_t *first, uint8_t *buf, int *found)
{
	static const uint8_t ffs1[4] = { 0x54, 0x19, 0x01, 0x00 };
	static const uint8_t ffs2[4] = { 0x19, 0x01, 0x54, 0x19 };
	static const uint8_t md[4] = { 0xfc, 0x4e, 0x2b, 0xa9 };
	static const uint8_t f2fs[4] = { 0x10, 0x20, 0xf5, 0xf2 };
	uint64_t at[3];
	int error, i;

	if ((first[1080] == 0x53 && first[1081] == 0xef) ||	/* ext */
	    memcmp(first, "XFSB", 4) == 0 ||
	    memcmp(first + 3, "NTFS    ", 8) == 0 ||
	    memcmp(first + 512, "LABELONE", 8) == 0 ||	/* LVM */
	    memcmp(first + 4086, "SWAPSPACE2", 10) == 0 ||
	    memcmp(first, "LUKS\xba\xbe", 6) == 0 ||
	    memcmp(first, md, 4) == 0 ||	/* Linux RAID 1.1 */
	    memcmp(first + 1024, f2fs, 4) == 0)
		*found |= VIBEFS_PROBE_OTHER;
	/* A Linux RAID member: superblock 1.2, then 1.0 and 0.90 at the end. */
	at[0] = 4096;
	at[1] = size >= 16 * 512 ?
	    ((size / 512 - 16) & ~7ull) * 512 : 0;
	at[2] = size >= 128 * 1024 ?
	    (size & ~65535ull) - 65536 : 0;
	for (i = 0; i < 3; i++) {
		if (at[i] == 0 || at[i] + VIBEFS_META_SIZE > size)
			continue;
		error = vibefs_dev_read(dev, base + at[i], buf, VIBEFS_META_SIZE);
		if (error != 0)
			return error;
		if (memcmp(buf, md, 4) == 0)
			*found |= VIBEFS_PROBE_OTHER;
	}
	if (size >= 8192 + VIBEFS_META_SIZE) {
		error = vibefs_dev_read(dev, base + 8192, buf, VIBEFS_META_SIZE);
		if (error != 0)
			return error;
		if (memcmp(buf + 1372, ffs1, 4) == 0)
			*found |= VIBEFS_PROBE_OTHER;
	}
	if (size >= 65536 + VIBEFS_META_SIZE) {
		error = vibefs_dev_read(dev, base + 65536, buf, VIBEFS_META_SIZE);
		if (error != 0)
			return error;
		if (memcmp(buf + 1372, ffs2, 4) == 0 ||
		    memcmp(buf + 64, "_BHRfS_M", 8) == 0)
			*found |= VIBEFS_PROBE_OTHER;
		if (vibefs_le32_get(&((const struct vibefs_hdr *)
		    (const void *)buf)->h_magic) == VIBEFS_MAGIC_SB)
			*found |= VIBEFS_PROBE_LABEL;
	}
	return 0;
}

/*
 * Another file system inside the partition that starts at byte base: what
 * probe looks for on a whole device, and a boot sector.
 */
int
vibefs_mkfs_probe_part(struct vibefs_dev *dev, uint64_t base, uint64_t size,
    int *found)
{
	uint8_t *buf;
	int error;

	*found = 0;
	if (size < 2 * VIBEFS_META_SIZE || base > dev->dv_size ||
	    size > dev->dv_size - base)
		return 0;
	buf = vibefs_os_alloc(3 * VIBEFS_META_SIZE);
	if (buf == NULL)
		return ENOMEM;
	error = vibefs_dev_read(dev, base, buf, 2 * VIBEFS_META_SIZE);
	if (error == 0) {
		if (buf[510] == 0x55 && buf[511] == 0xaa)
			*found |= VIBEFS_PROBE_OTHER;
		error = probe_other(dev, base, size, buf,
		    buf + VIBEFS_META_SIZE * 2, found);
	}
	vibefs_os_free(buf, 3 * VIBEFS_META_SIZE);
	return error;
}

int
vibefs_mkfs_probe(struct vibefs_dev *dev, int *found)
{
	const uint64_t label = VIBEFS_PART_START_BYTES +
	    VIBEFS_LABEL_PRIMARY * VIBEFS_META_SIZE;
	struct vibefs_hdr *h;
	uint8_t *buf;
	int error = 0;

	*found = 0;
	buf = vibefs_os_alloc(3 * VIBEFS_META_SIZE);
	if (buf == NULL)
		return ENOMEM;
	if (dev->dv_size >= 2 * VIBEFS_META_SIZE) {
		error = vibefs_dev_read(dev, 0, buf, 2 * VIBEFS_META_SIZE);
		if (error != 0)
			goto out;
		if (buf[510] == 0x55 && buf[511] == 0xaa)
			*found |= VIBEFS_PROBE_MBR;
		if (memcmp(buf + 512, "EFI PART", 8) == 0 ||
		    memcmp(buf + 4096, "EFI PART", 8) == 0)
			*found |= VIBEFS_PROBE_GPT;
		error = probe_other(dev, 0, dev->dv_size, buf,
		    buf + VIBEFS_META_SIZE * 2, found);
		if (error != 0)
			goto out;
	}
	if (dev->dv_size >= label + VIBEFS_META_SIZE) {
		error = vibefs_dev_read(dev, label, buf, VIBEFS_META_SIZE);
		if (error != 0)
			goto out;
		h = (struct vibefs_hdr *)buf;
		if (vibefs_le32_get(&h->h_magic) == VIBEFS_MAGIC_SB)
			*found |= VIBEFS_PROBE_LABEL;
	}
out:
	vibefs_os_free(buf, 3 * VIBEFS_META_SIZE);
	return error;
}
