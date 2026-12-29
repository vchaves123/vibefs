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
 * vibefs_mkfs: creates file systems on image files with several
 * geometries and reads everything back, checking it against appendix A:
 * protective MBR, both GPT copies, both labels, every region header and
 * bitmap, the system inodes and files, the subvolume table and the root
 * directory. Also checks that bad parameters are refused.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "vibefs_crc.h"
#include "vibefs_dmap.h"
#include "vibefs_gpt.h"
#include "vibefs_label.h"
#include "vibefs_meta.h"
#include "vibefs_mkfs.h"
#include "vibefs_imap.h"
#include "vibefs_region.h"
#include "vibefs_user.h"
#include "vibefs_uuid.h"

#include "vibefs_test.h"

#define MIB		(1ull << 20)
#define GIB		(1ull << 30)
#define MAXDISKS	4
#define NAME		"teste"

struct img {
	int		n;
	char		path[MAXDISKS][160];
	struct vibefs_dev *dev[MAXDISKS];
};

/* What the checks learn about each disk. */
struct disk {
	uint64_t	part_off;
	uint64_t	part_blocks;
	vibefs_uuid_t	dev_uuid;
};

static struct vibefs_member members[VIBEFS_MEMBERS_MAX];
static struct vibefs_member members_b[VIBEFS_MEMBERS_MAX];

static void
img_open(struct img *im, int n, const uint64_t *sizes, uint32_t sector)
{
	const char *dir = getenv("TMPDIR");
	int i;

	if (dir == NULL || strlen(dir) > 100)
		dir = "/tmp";
	im->n = n;
	for (i = 0; i < n; i++) {
		snprintf(im->path[i], sizeof(im->path[i]),
		    "%s/vibefs-test-mkfs-%ld-%d", dir, (long)getpid(), i);
		unlink(im->path[i]);
		CHECK(vibefs_user_image_create(im->path[i], sizes[i]) == 0);
		CHECK(vibefs_user_dev_open(im->path[i], 0, sector,
		    &im->dev[i]) == 0);
	}
}

static void
img_close(struct img *im)
{
	int i;

	for (i = 0; i < im->n; i++) {
		if (im->dev[i] != NULL)
			vibefs_dev_close(im->dev[i]);
		im->dev[i] = NULL;
		unlink(im->path[i]);
	}
}

static int
read_block(struct vibefs_dev *dev, const struct disk *dk, uint64_t pos,
    void *buf)
{
	return vibefs_dev_read(dev, dk->part_off + pos * VIBEFS_META_SIZE, buf,
	    VIBEFS_META_SIZE);
}

/* Reads a system inode: chunk 0 is where the superblock of the test says. */
static uint64_t chunk0_block;

static void
read_inode(struct vibefs_dev *dev, const struct disk *dk, uint64_t r0pos,
    vibefs_ino_t ino, uint32_t seed, struct vibefs_inode *out)
{
	CHECK(ino < VIBEFS_ICHUNK_INODES);
	CHECK(vibefs_dev_read(dev, dk->part_off + (r0pos + chunk0_block +
	    ino / VIBEFS_INODES_PER_BLOCK) * VIBEFS_META_SIZE +
	    VIBEFS_INO_SLOT(ino) * VIBEFS_INODE_SIZE, out,
	    sizeof(*out)) == 0);
	CHECK(vibefs_inode_check(out, seed, ino) == VIBEFS_CHK_OK);
}

/* A system inode with its data in one extent; returns the extent. */
static void
check_sys_vector(const struct vibefs_inode *ino, uint32_t *block,
    uint32_t *n)
{
	const struct vibefs_extent *e = &ino->i_u.ext.ie_ext[0];

	CHECK(vibefs_le16_get(&ino->i_mode) == (VIBEFS_S_IFREG | 0600));
	CHECK(vibefs_le32_get(&ino->i_iflags) == VIBEFS_IF_SYSTEM);
	CHECK(vibefs_le32_get(&ino->i_nlink) == 1);
	CHECK(vibefs_le32_get(&ino->i_subvol) == 0);
	CHECK(ino->i_format == VIBEFS_IFMT_EXTENTS);
	CHECK(vibefs_le16_get(&ino->i_u.ext.ie_count) == 1);
	CHECK(vibefs_le64_get(&e->e_off) == 0);
	CHECK(vibefs_baddr_region(vibefs_le64_get(&e->e_addr)) == 0);
	*block = vibefs_baddr_block(vibefs_le64_get(&e->e_addr));
	*n = vibefs_le32_get(&e->e_len);
	CHECK(vibefs_le64_get(&ino->i_size) == (uint64_t)*n * VIBEFS_META_SIZE);
	CHECK(vibefs_le64_get(&ino->i_blocks) == *n);
}

/* Block i of a vector system file. */
static void
check_sysfile_block(const struct vibefs_sysfile_block *sf, uint32_t seed,
    const vibefs_uuid_t *meta, uint32_t block, uint32_t i,
    vibefs_ino_t owner, uint16_t type, uint16_t entsize, uint16_t perblock)
{
	const struct vibefs_hdr_sysfile *hs =
	    (const struct vibefs_hdr_sysfile *)sf->sf_hdr.h_specific;

	CHECK(vibefs_hdr_check(sf, seed, VIBEFS_MAGIC_SYSFILE,
	    vibefs_baddr(0, block), meta) == VIBEFS_CHK_OK);
	CHECK(vibefs_le64_get(&sf->sf_hdr.h_owner) == owner);
	CHECK(vibefs_le16_get(&sf->sf_hdr.h_type) == type);
	CHECK(vibefs_le16_get(&sf->sf_hdr.h_level) == 0);
	CHECK(vibefs_le32_get(&hs->hs_first) == i * perblock);
	CHECK(vibefs_le16_get(&hs->hs_entsize) == entsize);
	CHECK(vibefs_le16_get(&hs->hs_perblock) == perblock);
}

static void
check_gpt(struct vibefs_dev *dev, uint32_t sector, struct disk *dk)
{
	struct vibefs_gpt_info g1, g2;
	uint8_t mbr[512];
	uint64_t last = dev->dv_size / sector - 1;
	const struct vibefs_mbr *m = (const struct vibefs_mbr *)mbr;

	CHECK(vibefs_dev_read(dev, 0, mbr, sizeof(mbr)) == 0);
	CHECK(mbr[510] == 0x55 && mbr[511] == 0xaa);
	CHECK(m->mbr_part[0].mp_type == VIBEFS_MBR_TYPE_GPT);
	CHECK(vibefs_le32_get(&m->mbr_part[0].mp_lba_first) == 1);
	CHECK(vibefs_le32_get(&m->mbr_part[0].mp_lba_count) ==
	    (last > 0xffffffffu ? 0xffffffffu : last));
	CHECK(m->mbr_part[1].mp_type == 0);

	CHECK(vibefs_gpt_read(dev, sector, 0, &g1) == 0);
	CHECK(vibefs_gpt_read(dev, sector, 1, &g2) == 0);
	CHECK(g1.gi_self == 1 && g1.gi_alt == last);
	CHECK(g2.gi_self == last && g2.gi_alt == 1);
	CHECK(g1.gi_entries_lba == 2);
	CHECK(g2.gi_entries_lba == last - 16384 / sector);
	CHECK(g1.gi_first_usable == 2 + 16384 / sector);
	CHECK(g1.gi_last_usable == last - 1 - 16384 / sector);
	CHECK(g1.gi_last_usable == g2.gi_last_usable);
	CHECK(vibefs_uuid_equal(&g1.gi_disk_guid, &g2.gi_disk_guid));
	CHECK(vibefs_uuid_equal(&g1.gi_part_guid, &g2.gi_part_guid));
	CHECK(g1.gi_index == 0 && g2.gi_index == 0);
	CHECK(strcmp(g1.gi_name, "vibefs:" NAME) == 0);
	CHECK(strcmp(g2.gi_name, g1.gi_name) == 0);
	CHECK(g1.gi_part_first * sector == MIB);
	CHECK(g1.gi_part_first == g2.gi_part_first);
	CHECK(g1.gi_part_last == g2.gi_part_last);
	/* Ends at the last 1 MiB boundary inside the usable area. */
	CHECK((g1.gi_part_last + 1) * sector % MIB == 0);
	CHECK(g1.gi_part_last <= g1.gi_last_usable);
	CHECK((g1.gi_last_usable + 1 - (g1.gi_part_last + 1)) * sector < MIB);

	dk->part_off = g1.gi_part_first * sector;
	dk->part_blocks = (g1.gi_part_last - g1.gi_part_first + 1) * sector /
	    VIBEFS_META_SIZE;
	dk->dev_uuid = g1.gi_part_guid;
}

/* The slot of region r in the maps of the disks; the disk in *disk. */
static int
map_slot(struct img *im, const struct disk *dk, const struct vibefs_sb *sbs,
    uint32_t r, struct vibefs_dmap_entry *e, uint32_t *disk)
{
	static uint8_t blk[2][VIBEFS_META_SIZE];
	uint64_t at[2];
	uint32_t b, i;
	int d;

	for (d = 0; d < im->n; d++)
		for (b = 0; b < vibefs_dmap_nblocks(&sbs[d]); b++) {
			const struct vibefs_sysfile_block *sf =
			    (const struct vibefs_sysfile_block *)blk[0];

			CHECK(vibefs_dmap_where(&sbs[d], b, at) == 0);
			CHECK(read_block(im->dev[d], &dk[d], at[0], blk[0]) ==
			    0);
			CHECK(read_block(im->dev[d], &dk[d], at[1], blk[1]) ==
			    0);
			CHECK(memcmp(blk[0], blk[1], VIBEFS_META_SIZE) == 0);
			for (i = 0; i < VIBEFS_RMAP_PER_BLOCK; i++) {
				const struct vibefs_dmap_entry *s =
				    &sf->sf_u.dmap[i];

				if (s->de_state == VIBEFS_REGION_UNUSED ||
				    vibefs_le32_get(&s->de_region) != r)
					continue;
				*e = *s;
				*disk = (uint32_t)d;
				return 0;
			}
		}
	return ENOENT;
}

static void
check_fs(struct img *im, const struct vibefs_mkfs_params *p,
    const struct vibefs_mkfs_result *res, uint32_t sector)
{
	static uint8_t blk[VIBEFS_META_SIZE];
	static struct vibefs_sb sbs[MAXDISKS];
	struct disk dk[MAXDISKS];
	struct vibefs_sb sb0, sb, sbb;
	struct vibefs_inode ino, inos[VIBEFS_INODE_GROUP];
	struct vibefs_region_img ri;
	struct vibefs_region_hdr rh;
	const struct vibefs_sysfile_block *sf =
	    (const struct vibefs_sysfile_block *)blk;
	const struct vibefs_bt_node *bt = (const struct vibefs_bt_node *)blk;
	const struct vibefs_hdr_btree *hn =
	    (const struct vibefs_hdr_btree *)bt->bt_hdr.h_specific;
	const struct vibefs_subvol_rec *sv;
	const struct vibefs_hb_slot *hb = (const struct vibefs_hb_slot *)blk;
	vibefs_uuid_t meta;
	vibefs_ino_t root, sys[8];
	uint64_t r0pos, full, dpb, align, total = 0, nfree = 0;
	uint64_t prev_end[MAXDISKS];
	uint32_t seed, nm, nmb, n, nb, r, i, fsblk, nfs, dvblk, ndv;
	struct vibefs_dev *d0;
	int chk, d, s;

	memset(&sb0, 0, sizeof(sb0));
	full = 1ull << (p->mp_region_shift - 12);
	dpb = 1ull << (p->mp_data_shift - 12);
	align = dpb > 256 ? dpb : 256;

	/* GPT and labels of every disk. */
	for (d = 0; d < im->n; d++) {
		check_gpt(im->dev[d], sector, &dk[d]);
		CHECK(vibefs_label_read(im->dev[d], dk[d].part_off,
		    VIBEFS_LABEL_PRIMARY, &sb, members, &nm, &chk) == 0);
		CHECK(chk == VIBEFS_CHK_OK);
		CHECK(vibefs_label_read(im->dev[d], dk[d].part_off,
		    vibefs_label_backup_pos(dk[d].part_blocks), &sbb, members_b,
		    &nmb, &chk) == 0);
		CHECK(chk == VIBEFS_CHK_OK);
		/* The two copies differ only in the own address and CRC. */
		CHECK(memcmp((uint8_t *)&sb + 16, (uint8_t *)&sbb + 16,
		    sizeof(sb) - 16) == 0);
		CHECK(vibefs_le64_get(&sb.sb_hdr.h_self) == VIBEFS_LABEL_PRIMARY);
		CHECK(vibefs_le64_get(&sbb.sb_hdr.h_self) ==
		    dk[d].part_blocks - 16);
		CHECK(nm == (uint32_t)im->n && nmb == nm);
		CHECK(memcmp(members, members_b, nm * sizeof(*members)) == 0);

		CHECK(vibefs_uuid_equal(&sb.sb_dev_uuid, &dk[d].dev_uuid));
		CHECK(vibefs_le32_get(&sb.sb_dev_index) == (uint32_t)d);
		CHECK(vibefs_le32_get(&sb.sb_dev_sector) == sector);
		CHECK(vibefs_le64_get(&sb.sb_dev_size) == dk[d].part_blocks);
		CHECK(vibefs_le32_get(&sb.sb_region0_dev) == 0);
		CHECK(vibefs_uuid_equal(&members[d].m_dev_uuid,
		    &dk[d].dev_uuid));
		CHECK(vibefs_le32_get(&members[d].m_index) == (uint32_t)d);
		CHECK(vibefs_le32_get(&members[d].m_state) == VIBEFS_DEV_ACTIVE);
		CHECK(vibefs_le64_get(&members[d].m_size) == dk[d].part_blocks);
		if (d == 0)
			sb0 = sb;
		sbs[d] = sb;
		CHECK(vibefs_dmap_sb_ok(&sb, dk[d].part_blocks));
		CHECK(vibefs_le32_get(&sb.sb_map_next) == 1);
		/* The shared part is the same on every disk. */
		CHECK(memcmp((uint8_t *)&sb + 16, (uint8_t *)&sb0 + 16,
		    1024 - 16) == 0);
		CHECK(vibefs_le64_get(&sb.sb_region0_pos) ==
		    vibefs_le64_get(&sb0.sb_region0_pos));
	}

	/* Superblock fields. */
	CHECK(vibefs_le32_get(&sb0.sb_format) == VIBEFS_FORMAT_VERSION);
	CHECK(vibefs_le64_get(&sb0.sb_hdr.h_version) == 1);
	CHECK(vibefs_uuid_equal(&sb0.sb_fs_uuid, &res->mr_fs_uuid));
	CHECK(vibefs_uuid_equal(&sb0.sb_hdr.h_fs_id, &res->mr_meta_uuid));
	CHECK(memcmp(sb0.sb_name, NAME, sizeof(NAME)) == 0);
	CHECK(sb0.sb_meta_shift == 12 && sb0.sb_inode_shift == 9);
	CHECK(sb0.sb_data_shift == p->mp_data_shift);
	CHECK(sb0.sb_region_shift == p->mp_region_shift);
	CHECK(vibefs_le64_get(&sb0.sb_compat) ==
	    (p->mp_multihost ? VIBEFS_COMPAT_MULTIHOST : 0));
	CHECK(vibefs_le64_get(&sb0.sb_ro_compat) == 0);
	CHECK(vibefs_le64_get(&sb0.sb_incompat) == VIBEFS_INCOMPAT_LOG);
	CHECK(vibefs_le32_get(&sb0.sb_state) == VIBEFS_SB_CLEAN);
	CHECK(vibefs_le32_get(&sb0.sb_ndisks) == (uint32_t)im->n);
	CHECK(vibefs_le32_get(&sb0.sb_nregions) == res->mr_nregions);
	CHECK(vibefs_le64_get(&sb0.sb_inode_gen) == 2);
	CHECK(vibefs_le64_get(&sb0.sb_quotas) == 0);
	CHECK(vibefs_le64_get(&sb0.sb_freeze_id) == 0);

	meta = sb0.sb_hdr.h_fs_id;
	seed = vibefs_meta_crc_seed(&meta);
	d0 = im->dev[0];
	r0pos = vibefs_le64_get(&sb0.sb_region0_pos);
	CHECK(r0pos == align);

	/* System inodes: fixed numbers in chunk 0 of region 0. */
	CHECK(vibefs_baddr_region(vibefs_le64_get(&sb0.sb_inode_chunk0)) == 0);
	chunk0_block = vibefs_baddr_block(vibefs_le64_get(&sb0.sb_inode_chunk0));
	CHECK(vibefs_le64_get(&sb0.sb_imap) == VIBEFS_SINO_IMAP);
	CHECK(vibefs_le64_get(&sb0.sb_grow_seq) == 0);
	sys[0] = VIBEFS_SINO_SPARE;
	sys[1] = vibefs_le64_get(&sb0.sb_free_summary);
	sys[2] = vibefs_le64_get(&sb0.sb_devices);
	sys[3] = vibefs_le64_get(&sb0.sb_subvols);
	sys[4] = vibefs_le64_get(&sb0.sb_orphans);
	sys[5] = vibefs_le64_get(&sb0.sb_logs);
	sys[6] = vibefs_le64_get(&sb0.sb_nodes);
	sys[7] = vibefs_le64_get(&sb0.sb_heartbeat);
	{
		static const unsigned want[8] = { VIBEFS_SINO_SPARE,
		    VIBEFS_SINO_FSUM, VIBEFS_SINO_DEVS, VIBEFS_SINO_SUBVOLS,
		    VIBEFS_SINO_ORPHANS, VIBEFS_SINO_LOGS,
		    VIBEFS_SINO_NODES, VIBEFS_SINO_HB };

		for (s = 0; s < 8; s++)
			CHECK(sys[s] == want[s]);
	}

	/* Free summary and device table, read first for the regions. */
	read_inode(d0, &dk[0], r0pos, sys[1], seed, &ino);
	check_sys_vector(&ino, &fsblk, &nfs);
	CHECK(nfs >= (res->mr_nregions + 251) / 252);
	read_inode(d0, &dk[0], r0pos, sys[2], seed, &ino);
	check_sys_vector(&ino, &dvblk, &ndv);
	CHECK(ndv == (VIBEFS_MEMBERS_MAX + 62) / 63);
	/* The second copy of the critical metadata: last disk. */
	CHECK(vibefs_le32_get(&sb0.sb_crit_dev) == (uint32_t)im->n - 1);
	CHECK(vibefs_le32_get(&sb0.sb_crit_blocks) ==
	    VIBEFS_SINO_BLOCKS + ndv +
	    VIBEFS_IMAP_IDX_BLOCKS);
	CHECK(read_block(d0, &dk[0], r0pos + dvblk, blk) == 0);
	check_sysfile_block(sf, seed, &meta, dvblk, 0, sys[2],
	    VIBEFS_T_DEVICES, 64, 63);
	for (d = 0; d < im->n; d++) {
		const struct vibefs_dev_entry *de = &sf->sf_u.dev[d];

		CHECK(vibefs_uuid_equal(&de->d_dev_uuid, &dk[d].dev_uuid));
		CHECK(vibefs_le32_get(&de->d_index) == (uint32_t)d);
		CHECK(de->d_state == VIBEFS_DEV_ACTIVE);
		CHECK(vibefs_le64_get(&de->d_size) == dk[d].part_blocks);
		CHECK(vibefs_le32_get(&de->d_sector) == sector);
		prev_end[d] = 0;
	}

	/* The region maps: every region, its header and its bitmap. */
	for (r = 0; r < res->mr_nregions; r++) {
		static uint8_t fblk[VIBEFS_META_SIZE];
		const struct vibefs_sysfile_block *fsf =
		    (const struct vibefs_sysfile_block *)fblk;
		struct vibefs_dmap_entry rm;
		const struct vibefs_fsum_entry *fe;
		uint32_t dev = 0, size, nf, largest, mapused;
		uint64_t pos;

		CHECK(map_slot(im, dk, sbs, r, &rm, &dev) == 0);
		size = vibefs_le32_get(&rm.de_size);
		pos = vibefs_le64_get(&rm.de_pos);
		CHECK(rm.de_state == VIBEFS_REGION_ACTIVE);
		CHECK(vibefs_le32_get(&rm.de_seq) == 1);
		/* Both copies of the map are in the first region. */
		mapused = pos == r0pos ? 2 * vibefs_dmap_nblocks(&sbs[dev]) : 0;
		/* Aligned, in order, before the backup label. */
		CHECK(pos % align == 0);
		CHECK(size % dpb == 0 && size <= full);
		CHECK(prev_end[dev] == 0 || pos == prev_end[dev]);
		CHECK(pos + size <= dk[dev].part_blocks - 16);
		prev_end[dev] = pos + size;
		if (r == 0)
			CHECK(dev == 0 && pos == r0pos);

		CHECK(vibefs_region_img_read(&ri, im->dev[dev],
		    dk[dev].part_off + pos * VIBEFS_META_SIZE, r, (uint32_t)full,
		    &meta, &chk) == 0);
		CHECK(chk == VIBEFS_CHK_OK);
		if (chk != VIBEFS_CHK_OK)
			continue;
		CHECK(ri.ri_size == size);
		vibefs_region_img_count(&ri, &nf, &largest);
		CHECK(vibefs_le32_get(&ri.ri_hdr->rh_largest_free) == largest);
		if (r != 0) {
			/*
			 * Only header and bitmap in use, and the second copy of
			 * the critical metadata (R31) at the end of the last
			 * region.
			 */
			CHECK(nf == size - 1 - ri.ri_nbm - mapused -
			    (r == res->mr_nregions - 1 ?
			    VIBEFS_SINO_BLOCKS + ndv +
			    VIBEFS_IMAP_IDX_BLOCKS + 1 : 0));
			CHECK(vibefs_le32_get(&ri.ri_hdr->rh_free_inodes) == 0);
			CHECK(vibefs_le64_get(&ri.ri_hdr->rh_igroup_root) == 0);
		}
		total += size;
		nfree += nf;
		vibefs_region_img_free(&ri);

		CHECK(read_block(d0, &dk[0], r0pos + fsblk + r / 252, fblk) == 0);
		check_sysfile_block(fsf, seed, &meta, fsblk + r / 252, r / 252,
		    sys[1], VIBEFS_T_FREE_SUMMARY, 16, 252);
		fe = &fsf->sf_u.fsum[r % 252];
		CHECK(vibefs_le32_get(&fe->fs_flags) == VIBEFS_FSUM_VALID);
		CHECK(vibefs_le32_get(&fe->fs_free_blocks) == nf);
		CHECK(vibefs_le32_get(&fe->fs_largest_free) == largest);
		CHECK(vibefs_le32_get(&fe->fs_free_inodes) ==
		    (r == 0 ? 51u : 0u));
	}
	CHECK(total == res->mr_total_blocks);
	CHECK(nfree == res->mr_free_blocks);
	/* Every disk is used up to its last whole region or near its end. */
	for (d = 0; d < im->n; d++)
		CHECK(dk[d].part_blocks - 16 - prev_end[d] < full);

	/* Chunk 0: all 64 inodes valid, 2 to 12 in use. */
	CHECK(vibefs_dev_read(d0, dk[0].part_off + (r0pos + chunk0_block) *
	    VIBEFS_META_SIZE, inos, sizeof(inos)) == 0);
	for (s = 0; s < VIBEFS_INODE_GROUP; s++) {
		CHECK(vibefs_inode_check(&inos[s], seed, (uint64_t)s)
		    == VIBEFS_CHK_OK);
		CHECK(vibefs_le64_get(&inos[s].i_gen) == 1);
		/* 12 is the journal's. */
		if (s < VIBEFS_INO_RESERVED || s > VIBEFS_SINO_JOURNAL)
			CHECK(vibefs_le16_get(&inos[s].i_mode) == 0);
		else
			CHECK(vibefs_le16_get(&inos[s].i_mode) != 0);
	}
	CHECK(read_block(d0, &dk[0], r0pos, &rh) == 0);
	CHECK(vibefs_le32_get(&rh.rh_free_inodes) == 51);
	CHECK(vibefs_le64_get(&rh.rh_igroup_root) == 0);

	/* The inode map: both copies of block 0, chunk 0 and no other. */
	read_inode(d0, &dk[0], r0pos, VIBEFS_SINO_IMAP, seed, &ino);
	{
		uint32_t idx, nidx;
		vibefs_baddr_t at[2];
		struct vibefs_imap_block *ib = (struct vibefs_imap_block *)blk;
		unsigned c, e;

		check_sys_vector(&ino, &idx, &nidx);
		CHECK(nidx == VIBEFS_IMAP_IDX_BLOCKS);
		CHECK(read_block(d0, &dk[0], r0pos + idx, blk) == 0);
		check_sysfile_block(sf, seed, &meta, idx, 0, VIBEFS_SINO_IMAP,
		    VIBEFS_T_IMAP_INDEX, sizeof(struct vibefs_imap_idx),
		    VIBEFS_IMAP_IDX_PER_BLOCK);
		at[0] = vibefs_le64_get(&sf->sf_u.imap[0].ix_a);
		at[1] = vibefs_le64_get(&sf->sf_u.imap[0].ix_b);
		CHECK(at[0] != 0 && at[1] != 0 && at[0] != at[1]);
		CHECK(vibefs_le64_get(&sf->sf_u.imap[1].ix_a) == 0);
		/* The second copy is on the last disk. */
		for (c = 0; c < 2; c++) {
			d = c == 0 ? 0 : im->n - 1;
			CHECK(read_block(d0, &dk[0], r0pos, &rh) == 0);
			{
				struct vibefs_dmap_entry rm;
				uint32_t rr = vibefs_baddr_region(at[c]), rd = 0;

				CHECK(map_slot(im, dk, sbs, rr, &rm, &rd) == 0);
				CHECK(rd == (uint32_t)d);
				CHECK(read_block(im->dev[d], &dk[d],
				    vibefs_le64_get(&rm.de_pos) +
				    vibefs_baddr_block(at[c]), blk) == 0);
			}
			CHECK(vibefs_imap_check(ib, 0, at[c], seed, &meta) ==
			    VIBEFS_CHK_OK);
			CHECK(vibefs_le64_get(&ib->ib_ent[0].ie_addr) ==
			    vibefs_le64_get(&sb0.sb_inode_chunk0));
			CHECK(vibefs_le64_get(&ib->ib_ent[0].ie_free) ==
			    ~(uint64_t)0x1fff);
			for (e = 1; e < VIBEFS_IMAP_PER_BLOCK; e++)
				CHECK(vibefs_le64_get(&ib->ib_ent[e].ie_addr) ==
				    0);
		}
	}

	/* Subvolume table: one leaf, subvolume 0 "root". */
	read_inode(d0, &dk[0], r0pos, sys[3], seed, &ino);
	CHECK(vibefs_le32_get(&ino.i_iflags) == VIBEFS_IF_SYSTEM);
	CHECK(ino.i_format == VIBEFS_IFMT_SYSTREE);
	CHECK(vibefs_le16_get(&ino.i_u.root.ir_level) == 1);
	CHECK(vibefs_le16_get(&ino.i_u.root.ir_count) == 1);
	CHECK(vibefs_le64_get(&ino.i_u.root.ir_ptrs[0].p_key) == 0);
	nb = vibefs_baddr_block(vibefs_le64_get(&ino.i_u.root.ir_ptrs[0].p_child));
	CHECK(read_block(d0, &dk[0], r0pos + nb, blk) == 0);
	CHECK(vibefs_hdr_check(bt, seed, VIBEFS_MAGIC_BTNODE,
	    vibefs_baddr(0, nb), &meta) == VIBEFS_CHK_OK);
	CHECK(vibefs_le16_get(&bt->bt_hdr.h_type) == VIBEFS_T_SUBVOLS);
	CHECK(vibefs_le64_get(&bt->bt_hdr.h_owner) == sys[3]);
	CHECK(vibefs_le16_get(&hn->hn_nitems) == 1);
	CHECK(vibefs_le64_get(&bt->bt_u.items[0].it_key) == 0);
	CHECK(vibefs_le16_get(&bt->bt_u.items[0].it_size) == 100);
	sv = (const struct vibefs_subvol_rec *)(blk +
	    vibefs_le16_get(&bt->bt_u.items[0].it_off));
	root = vibefs_le64_get(&sv->sv_root);
	CHECK(root == res->mr_root);
	CHECK(root == VIBEFS_SINO_ROOT);
	CHECK(sv->sv_state == VIBEFS_SUBVOL_ACTIVE);
	CHECK(sv->sv_namelen == 4);
	CHECK(memcmp(sv + 1, "root", 4) == 0);
	CHECK(vibefs_le64_get(&sv->sv_used_inodes) == 1);

	/* Orphan list: empty tree. */
	read_inode(d0, &dk[0], r0pos, sys[4], seed, &ino);
	CHECK(ino.i_format == VIBEFS_IFMT_SYSTREE);
	CHECK(vibefs_le16_get(&ino.i_u.root.ir_level) == 1);
	CHECK(vibefs_le16_get(&ino.i_u.root.ir_count) == 0);
	CHECK(vibefs_le64_get(&ino.i_blocks) == 0);

	/* Log and node tables: one block each, no entries yet. */
	read_inode(d0, &dk[0], r0pos, sys[5], seed, &ino);
	check_sys_vector(&ino, &nb, &n);
	CHECK(n == 1);
	CHECK(read_block(d0, &dk[0], r0pos + nb, blk) == 0);
	check_sysfile_block(sf, seed, &meta, nb, 0, sys[5], VIBEFS_T_LOGS, 64,
	    63);
	read_inode(d0, &dk[0], r0pos, sys[6], seed, &ino);
	check_sys_vector(&ino, &nb, &n);
	CHECK(n == 1);
	CHECK(read_block(d0, &dk[0], r0pos + nb, blk) == 0);
	check_sysfile_block(sf, seed, &meta, nb, 0, sys[6], VIBEFS_T_NODES,
	    128, 31);

	/* Heartbeat: one slot per block. */
	read_inode(d0, &dk[0], r0pos, sys[7], seed, &ino);
	check_sys_vector(&ino, &nb, &n);
	CHECK(n == p->mp_hb_slots);
	for (i = 0; i < n; i++) {
		CHECK(read_block(d0, &dk[0], r0pos + nb + i, blk) == 0);
		CHECK(vibefs_hdr_check(hb, seed, VIBEFS_MAGIC_HEARTBEAT,
		    vibefs_baddr(0, nb + i), &meta) == VIBEFS_CHK_OK);
		CHECK(vibefs_le64_get(&hb->hb_hdr.h_owner) == sys[7]);
		CHECK(vibefs_le16_get(&hb->hb_slot) == i);
		CHECK(vibefs_le64_get(&hb->hb_counter) == 0);
	}

	/* Root directory. */
	read_inode(d0, &dk[0], r0pos, root, seed, &ino);
	CHECK(vibefs_le16_get(&ino.i_mode) == (VIBEFS_S_IFDIR | 0755));
	CHECK(ino.i_format == VIBEFS_IFMT_DIRINLINE);
	CHECK(vibefs_le32_get(&ino.i_nlink) == 2);
	CHECK(vibefs_le32_get(&ino.i_iflags) == 0);
	CHECK(vibefs_le32_get(&ino.i_uid) == p->mp_uid);
	CHECK(vibefs_le32_get(&ino.i_gid) == p->mp_gid);
	CHECK(vibefs_le64_get(&ino.i_parent) == root);
	CHECK(vibefs_le16_get(&ino.i_u.dir.id_count) == 0);
	CHECK(vibefs_les64_get(&ino.i_ctime.t_sec) > 1700000000);
}

static void
run(const char *tag, int n, const uint64_t *sizes, uint32_t sector,
    unsigned data_shift, unsigned region_shift, uint32_t expect_regions)
{
	struct vibefs_mkfs_params p;
	struct vibefs_mkfs_result res;
	struct img im;
	char msg[256];
	int found, error;

	memset(&res, 0, sizeof(res));
	memset(&im, 0, sizeof(im));
	img_open(&im, n, sizes, sector);
	vibefs_mkfs_defaults(&p);
	p.mp_name = NAME;
	p.mp_data_shift = data_shift;
	p.mp_region_shift = region_shift;
	p.mp_uid = 1234;
	p.mp_gid = 567;
	p.mp_multihost = (n % 2) == 1;

	CHECK(vibefs_mkfs_probe(im.dev[0], &found) == 0 && found == 0);
	error = vibefs_mkfs(&p, im.dev, (unsigned)n, &res, msg, sizeof(msg));
	if (error != 0)
		fprintf(stderr, "%s: %s\n", tag, msg);
	CHECK(error == 0);
	if (error == 0) {
		CHECK(res.mr_nregions == expect_regions);
		CHECK(res.mr_journal_blocks >= VIBEFS_MKFS_JOURNAL_MIN);
		check_fs(&im, &p, &res, sector);
		CHECK(vibefs_mkfs_probe(im.dev[0], &found) == 0);
		CHECK(found == (VIBEFS_PROBE_MBR | VIBEFS_PROBE_GPT |
		    VIBEFS_PROBE_LABEL));
	}
	img_close(&im);
	printf("  %s: %u regions\n", tag, res.mr_nregions);
}

static void
refusals(void)
{
	struct vibefs_mkfs_params p;
	struct vibefs_mkfs_disk md;
	struct img im;
	uint64_t size = 64 * MIB, small = 3 * MIB;
	char msg[256];

	CHECK(vibefs_mkfs_check_name("a") == 0);
	CHECK(vibefs_mkfs_check_name("Vendas_2026.v-1") == 0);
	CHECK(vibefs_mkfs_check_name("abcdefghijklmnopqrstuvwxyz012") == 0);
	CHECK(vibefs_mkfs_check_name("abcdefghijklmnopqrstuvwxyz0123") ==
	    EINVAL);
	CHECK(vibefs_mkfs_check_name("") == EINVAL);
	CHECK(vibefs_mkfs_check_name("a b") == EINVAL);
	CHECK(vibefs_mkfs_check_name("a/b") == EINVAL);
	CHECK(vibefs_mkfs_check_name("ação") == EINVAL);
	CHECK(vibefs_mkfs_check_name(NULL) == EINVAL);

	memset(&im, 0, sizeof(im));
	img_open(&im, 1, &size, 512);
	vibefs_mkfs_defaults(&p);
	p.mp_name = "x y";
	CHECK(vibefs_mkfs(&p, im.dev, 1, NULL, msg, sizeof(msg)) == EINVAL);
	p.mp_name = NAME;
	p.mp_data_shift = 24;
	p.mp_region_shift = 28;		/* 16 data blocks per region */
	CHECK(vibefs_mkfs(&p, im.dev, 1, NULL, msg, sizeof(msg)) == EINVAL);
	CHECK(strstr(msg, "64 data blocks") != NULL);
	p.mp_data_shift = 22;
	p.mp_region_shift = 28;		/* exactly 64: accepted */
	CHECK(vibefs_mkfs_layout(&p, im.dev[0], &md, msg, sizeof(msg)) ==
	    ENOSPC);			/* but 64 MiB is too small for it */
	p.mp_data_shift = 11;
	CHECK(vibefs_mkfs(&p, im.dev, 1, NULL, msg, sizeof(msg)) == EINVAL);
	p.mp_data_shift = 25;
	CHECK(vibefs_mkfs(&p, im.dev, 1, NULL, msg, sizeof(msg)) == EINVAL);
	p.mp_data_shift = 12;
	p.mp_region_shift = 27;
	CHECK(vibefs_mkfs(&p, im.dev, 1, NULL, msg, sizeof(msg)) == EINVAL);
	p.mp_region_shift = 37;
	CHECK(vibefs_mkfs(&p, im.dev, 1, NULL, msg, sizeof(msg)) == EINVAL);
	p.mp_region_shift = 28;
	p.mp_hb_slots = 0;
	CHECK(vibefs_mkfs(&p, im.dev, 1, NULL, msg, sizeof(msg)) == EINVAL);
	p.mp_hb_slots = 64;
	CHECK(vibefs_mkfs(&p, im.dev, 0, NULL, msg, sizeof(msg)) == EINVAL);
	/* Every file system has a journal, of 4 MiB at least. */
	p.mp_journal_blocks = 0;
	CHECK(vibefs_mkfs(&p, im.dev, 1, NULL, msg, sizeof(msg)) == EINVAL);
	CHECK(strstr(msg, "journal") != NULL);
	p.mp_journal_blocks = VIBEFS_MKFS_JOURNAL_MIN - 1;
	CHECK(vibefs_mkfs(&p, im.dev, 1, NULL, msg, sizeof(msg)) == EINVAL);
	p.mp_journal_blocks = (1u << 18) + 1;
	CHECK(vibefs_mkfs(&p, im.dev, 1, NULL, msg, sizeof(msg)) == EINVAL);
	p.mp_journal_blocks = VIBEFS_MKFS_JOURNAL_DEFAULT;
	/* Its default: 0.1%, 32 MiB to 1 GiB, an eighth, 4 MiB at least. */
	CHECK(vibefs_mkfs_journal_default(16 * 256) == 1024);
	CHECK(vibefs_mkfs_journal_default(64 * 256) == 2048);
	CHECK(vibefs_mkfs_journal_default(1024 * 256) == 8192);
	CHECK(vibefs_mkfs_journal_default(100ull << 18) == (100ull << 18) / 1000);
	CHECK(vibefs_mkfs_journal_default(8ull << 28) == 1u << 18);
	img_close(&im);

	/* Too small for the GPT and a region. */
	img_open(&im, 1, &small, 512);
	CHECK(vibefs_mkfs(&p, im.dev, 1, NULL, msg, sizeof(msg)) == ENOSPC);
	CHECK(strstr(msg, "too small") != NULL);
	img_close(&im);

	/* Nothing was written to a refused image. */
	img_open(&im, 1, &size, 512);
	p.mp_name = "";
	CHECK(vibefs_mkfs(&p, im.dev, 1, NULL, msg, sizeof(msg)) == EINVAL);
	{
		int found;

		CHECK(vibefs_mkfs_probe(im.dev[0], &found) == 0 && found == 0);
	}
	img_close(&im);
}

static void
layouts(void)
{
	struct vibefs_mkfs_params p;
	struct vibefs_mkfs_disk md;
	struct vibefs_dev dev;
	char msg[256];

	/* Layout only reads dv_size, dv_sector and dv_name. */
	memset(&dev, 0, sizeof(dev));
	snprintf(dev.dv_name, sizeof(dev.dv_name), "fake");
	vibefs_mkfs_defaults(&p);
	p.mp_name = NAME;

	/* 64 MiB, 512-byte sectors: partition 1 MiB to 63 MiB. */
	dev.dv_size = 64 * MIB;
	dev.dv_sector = 512;
	p.mp_region_shift = 28;
	CHECK(vibefs_mkfs_layout(&p, &dev, &md, msg, sizeof(msg)) == 0);
	CHECK(md.md_part_off == MIB);
	CHECK(md.md_part_blocks == 62 * 256);
	CHECK(md.md_first_pos == 256);
	CHECK(md.md_nfull == 0);
	CHECK(md.md_last_blocks == 62 * 256 - 16 - 256);
	CHECK(md.md_nregions == 1);

	/* Exactly two full 1 GiB regions with 16 MiB data blocks. */
	dev.dv_size = 2 * GIB + 100 * MIB;
	p.mp_data_shift = 24;
	p.mp_region_shift = 30;
	CHECK(vibefs_mkfs_layout(&p, &dev, &md, msg, sizeof(msg)) == 0);
	CHECK(md.md_first_pos == 4096);
	CHECK(md.md_nfull == 2);
	CHECK(md.md_last_blocks == 0);
	CHECK(md.md_nregions == 2);

	/*
	 * A last region needs 64 data blocks after its header and bitmap:
	 * with 64K blocks and 256M regions, 16 + 64 * 16 = 1040 blocks.
	 * With 4096-byte sectors the backup GPT takes 5 sectors, so a disk
	 * of N MiB + 20 KiB has a partition of N - 1 MiB.
	 */
	p.mp_data_shift = 16;
	p.mp_region_shift = 28;
	dev.dv_sector = 4096;
	dev.dv_size = 262 * MIB + 20480;
	CHECK(vibefs_mkfs_layout(&p, &dev, &md, msg, sizeof(msg)) == 0);
	CHECK(md.md_part_blocks == 261 * 256);
	CHECK(md.md_nfull == 1);
	CHECK(md.md_last_blocks == 0);		/* 1008 blocks left */
	CHECK(md.md_nregions == 1);
	dev.dv_size = 263 * MIB + 20480;
	CHECK(vibefs_mkfs_layout(&p, &dev, &md, msg, sizeof(msg)) == 0);
	CHECK(md.md_part_blocks == 262 * 256);
	CHECK(md.md_nfull == 1);
	CHECK(md.md_last_blocks == 1264);
	CHECK(md.md_nregions == 2);
	dev.dv_size = 263 * MIB + 20480 - 1;
	CHECK(vibefs_mkfs_layout(&p, &dev, &md, msg, sizeof(msg)) == 0);
	CHECK(md.md_part_blocks == 261 * 256);

	/* Unsupported sector. */
	dev.dv_sector = 1000;
	CHECK(vibefs_mkfs_layout(&p, &dev, &md, msg, sizeof(msg)) == EINVAL);
}

static void
flip(struct vibefs_dev *dev, uint64_t off)
{
	uint8_t b = 0;

	CHECK(vibefs_dev_read(dev, off, &b, 1) == 0);
	b ^= 0x10;
	CHECK(vibefs_dev_write(dev, off, &b, 1) == 0);
}

static void
copy_block(struct vibefs_dev *dev, uint64_t from, uint64_t to)
{
	static uint8_t b[VIBEFS_META_SIZE];

	CHECK(vibefs_dev_read(dev, from, b, sizeof(b)) == 0);
	CHECK(vibefs_dev_write(dev, to, b, sizeof(b)) == 0);
}

/*
 * The checks catch damage: a flipped bit, a block at the wrong place, a
 * block of another file system. Image of 64 MiB with 512-byte sectors:
 * partition at 1 MiB, 62 MiB long; region 0 at position 256, with three
 * bitmap blocks and its inode group at block 4.
 */
static void
corruption(void)
{
	const uint64_t size = 64 * MIB, part_blocks = 62 * 256;
	const uint64_t r0 = MIB + 256 * VIBEFS_META_SIZE;
	struct vibefs_mkfs_params p;
	struct vibefs_mkfs_result res;
	struct vibefs_region_img ri;
	struct vibefs_gpt_info gi;
	struct vibefs_inode ino;
	struct vibefs_sb sb;
	struct img im;
	vibefs_uuid_t other;
	uint32_t nm, seed;
	uint8_t blk[VIBEFS_META_SIZE];
	char msg[256];
	int chk, k;

	memset(&im, 0, sizeof(im));
	img_open(&im, 1, &size, 512);
	vibefs_mkfs_defaults(&p);
	p.mp_name = NAME;
	p.mp_region_shift = 28;
	CHECK(vibefs_mkfs(&p, im.dev, 1, &res, msg, sizeof(msg)) == 0);
	seed = vibefs_meta_crc_seed(&res.mr_meta_uuid);

	/*
	 * The header is read into a block of the heap, and the image is
	 * another allocation: each one that fails is ENOMEM, with nothing
	 * left in ri.
	 */
	for (k = 0; k < 2; k++) {
		vibefs_user_alloc_fail_after = k;
		CHECK(vibefs_region_img_read(&ri, im.dev[0], r0, 0, 65536,
		    &res.mr_meta_uuid, &chk) == ENOMEM);
		CHECK(vibefs_user_alloc_fail_after == -1);
		vibefs_user_alloc_fail_after = -1;
		CHECK(ri.ri_hdr == NULL && ri.ri_bm == NULL);
	}

	/* A block of another file system fails the checksum. */
	CHECK(vibefs_dev_read(im.dev[0], r0, blk, sizeof(blk)) == 0);
	CHECK(vibefs_hdr_check(blk, seed, VIBEFS_MAGIC_REGION, 0,
	    &res.mr_meta_uuid) == VIBEFS_CHK_OK);
	vibefs_uuid_generate(&other);
	CHECK(vibefs_hdr_check(blk, vibefs_meta_crc_seed(&other),
	    VIBEFS_MAGIC_REGION, 0, &other) == VIBEFS_CHK_CRC);
	CHECK(vibefs_hdr_check(blk, seed, VIBEFS_MAGIC_BITMAP, 0,
	    &res.mr_meta_uuid) == VIBEFS_CHK_MAGIC);

	/* A valid block at the wrong place. */
	copy_block(im.dev[0], r0 + 1 * VIBEFS_META_SIZE,
	    r0 + 3 * VIBEFS_META_SIZE);
	CHECK(vibefs_region_img_read(&ri, im.dev[0], r0, 0, 65536,
	    &res.mr_meta_uuid, &chk) == 0);
	CHECK(chk == VIBEFS_CHK_SELF);
	copy_block(im.dev[0], r0 + 2 * VIBEFS_META_SIZE,
	    r0 + 3 * VIBEFS_META_SIZE);
	CHECK(vibefs_region_img_read(&ri, im.dev[0], r0, 0, 65536,
	    &res.mr_meta_uuid, &chk) == 0);
	CHECK(chk == VIBEFS_CHK_SELF);

	/* An inode copied to another slot. */
	CHECK(vibefs_dev_read(im.dev[0], r0 + 12 * VIBEFS_META_SIZE, &ino,
	    sizeof(ino)) == 0);
	CHECK(vibefs_inode_check(&ino, seed, 0) == VIBEFS_CHK_OK);
	CHECK(vibefs_inode_check(&ino, seed, 9) == VIBEFS_CHK_SELF);
	ino.i_reserved1[3] ^= 1;
	CHECK(vibefs_inode_check(&ino, seed, 0) ==
	    VIBEFS_CHK_CRC);

	/* A flipped bit in a region header. */
	flip(im.dev[0], r0 + 81);
	CHECK(vibefs_region_img_read(&ri, im.dev[0], r0, 0, 65536,
	    &res.mr_meta_uuid, &chk) == 0);
	CHECK(chk == VIBEFS_CHK_CRC);

	/* Labels: a member block of the backup, then the primary superblock. */
	flip(im.dev[0], MIB + (part_blocks - 16 + 3) * VIBEFS_META_SIZE + 100);
	CHECK(vibefs_label_read(im.dev[0], MIB, part_blocks - 16, &sb,
	    members, &nm, &chk) == 0);
	CHECK(chk == VIBEFS_CHK_CRC);
	CHECK(vibefs_label_read(im.dev[0], MIB, 16, &sb, members, &nm,
	    &chk) == 0);
	CHECK(chk == VIBEFS_CHK_OK);
	flip(im.dev[0], MIB + 16 * VIBEFS_META_SIZE + 200);
	CHECK(vibefs_label_read(im.dev[0], MIB, 16, &sb, members, &nm,
	    &chk) == 0);
	CHECK(chk == VIBEFS_CHK_CRC);
	/* A label read where there is none. */
	CHECK(vibefs_label_read(im.dev[0], MIB, 17, &sb, members, &nm,
	    &chk) == 0);
	CHECK(chk == VIBEFS_CHK_MAGIC);

	/* GPT: the primary entries, then the backup header. */
	flip(im.dev[0], 2 * 512 + 60);
	CHECK(vibefs_gpt_read(im.dev[0], 512, 0, &gi) == EBADMSG);
	CHECK(vibefs_gpt_read(im.dev[0], 512, 1, &gi) == 0);
	flip(im.dev[0], size - 512 + 40);
	CHECK(vibefs_gpt_read(im.dev[0], 512, 1, &gi) == EBADMSG);
	/* Read with the wrong sector size: no GPT there. */
	CHECK(vibefs_gpt_read(im.dev[0], 4096, 0, &gi) == ENOENT);
	img_close(&im);
}

int
main(void)
{
	const uint64_t one[] = { 64 * MIB };
	const uint64_t three[] = { 600 * MIB, 300 * MIB, GIB + 5 * MIB };
	const uint64_t two[] = { 3 * GIB, 3 * GIB };
	const uint64_t big[] = { 2 * GIB + 100 * MIB };

	layouts();
	refusals();
	corruption();
	run("1 disk, 64 MiB, 4K blocks, 256M regions, 512 sectors", 1, one,
	    512, 12, 28, 1);
	run("3 disks, 4K blocks, 256M regions, 4096 sectors", 3, three, 4096,
	    12, 28, 3 + 2 + 5);
	run("2 disks, 3 GiB, 64K blocks, 1G regions, 512 sectors", 2, two, 512,
	    16, 30, 6);
	run("1 disk, 2 GiB + 100 MiB, 16M blocks, 1G regions", 1, big, 512,
	    24, 30, 2);
	return TEST_DONE("test_mkfs");
}
