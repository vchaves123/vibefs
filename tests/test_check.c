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
 * The checker: no problems on fresh file systems, the expected problem
 * for each kind of damage, and no crash on random damage.
 *
 * Most cases use one image of 64 MiB with 512-byte sectors: partition
 * at 1 MiB, region 0 at position 256. Region 0 holds, in order: header
 * (0), bitmap (1-3), region map (4-11), chunk 0 of the inode file (12-19), inode map block
 * (20), map index (21-36), free summary (37-68), device
 * table (69-98), subvolume leaf (99), log table (100), node table (101),
 * heartbeat (102-165). The root directory is inode 11, in block 13.
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "vibefs_check.h"
#include "vibefs_crc.h"
#include "vibefs_fsread.h"
#include "vibefs_imap.h"
#include "vibefs_label.h"
#include "vibefs_meta.h"
#include "vibefs_mkfs.h"
#include "vibefs_region.h"
#include "vibefs_siphash.h"
#include "vibefs_user.h"

#include "vibefs_test.h"

#define MIB		(1ull << 20)
#define MAXDISKS	3
#define R0		(MIB + 256 * VIBEFS_META_SIZE)	/* region 0, bytes */
#define B_IGROUP	12
#define B_IMAP		20
#define B_FSUM		37
#define B_DEVS		69
#define B_SVLEAF	99
#define B_LAST		165			/* last metadata block */
#define ROOT_INO	VIBEFS_SINO_ROOT
#define DIR_INO		13
#define FILE_INO	14
#define SPARE_INO	15

struct img {
	int		n;
	char		path[MAXDISKS][160];
	struct vibefs_dev *dev[MAXDISKS];
	vibefs_uuid_t	meta;
	uint32_t	seed;
};

static struct img im;
static char reports[64 * 1024];
static size_t nreports;
static unsigned nproblems;
static int quiet;

static void
img_make(int n, const uint64_t *sizes, uint32_t sector, unsigned data_shift)
{
	struct vibefs_mkfs_params p;
	struct vibefs_mkfs_result res;
	const char *dir = getenv("TMPDIR");
	char msg[256];
	int i;

	if (dir == NULL || strlen(dir) > 100)
		dir = "/tmp";
	memset(&im, 0, sizeof(im));
	im.n = n;
	for (i = 0; i < n; i++) {
		snprintf(im.path[i], sizeof(im.path[i]),
		    "%s/vibefs-test-check-%ld-%d", dir, (long)getpid(), i);
		unlink(im.path[i]);
		CHECK(vibefs_user_image_create(im.path[i], sizes[i]) == 0);
		CHECK(vibefs_user_dev_open(im.path[i], 0, sector,
		    &im.dev[i]) == 0);
	}
	vibefs_mkfs_defaults(&p);
	p.mp_name = "check";
	/*
	 * A journal as small ones of older versions were: the blocks the
	 * cases below damage and take (250 on) stay free.
	 */
	p.mp_journal_blocks = 64;
	p.mp_journal_small = 1;
	p.mp_region_shift = 28;
	p.mp_data_shift = data_shift;
	CHECK(vibefs_mkfs(&p, im.dev, (unsigned)n, &res, msg, sizeof(msg)) ==
	    0);
	im.meta = res.mr_meta_uuid;
	im.seed = vibefs_meta_crc_seed(&im.meta);
}

/* The 64 MiB image most cases use. */
static void
img_small(void)
{
	const uint64_t size = 64 * MIB;

	img_make(1, &size, 512, 12);
}

static void
img_close(void)
{
	int i;

	for (i = 0; i < im.n; i++) {
		if (im.dev[i] != NULL)
			vibefs_dev_close(im.dev[i]);
		im.dev[i] = NULL;
		unlink(im.path[i]);
	}
}

static void
report(void *arg, const char *problem)
{
	size_t n = strlen(problem);

	(void)arg;
	if (nreports + n + 2 < sizeof(reports)) {
		memcpy(reports + nreports, problem, n);
		reports[nreports + n] = '\n';
		nreports += n + 1;
		reports[nreports] = '\0';
	}
}

/* Opens and checks the file system; returns the error of the open. */
static int
run_check(void)
{
	struct vibefs_fs *fs;
	char msg[256];
	int error;

	nreports = 0;
	reports[0] = '\0';
	nproblems = 0;
	error = vibefs_fs_open(im.dev, (unsigned)im.n, &fs, msg, sizeof(msg));
	if (error != 0) {
		report(NULL, msg);
		return error;
	}
	CHECK(vibefs_check(fs, report, NULL, &nproblems) == 0);
	vibefs_fs_close(fs);
	return 0;
}

static int
found(const char *s)
{
	if (strstr(reports, s) != NULL)
		return 1;
	if (!quiet)
		fprintf(stderr, "expected \"%s\"; reports:\n%s", s, reports);
	return 0;
}

static void
expect_clean(void)
{
	CHECK(run_check() == 0);
	CHECK(nproblems == 0);
	if (nproblems != 0)
		fprintf(stderr, "reports:\n%s", reports);
}

/* Region 0 blocks of the small image. */
static void
blk_read(uint32_t b, void *buf)
{
	CHECK(vibefs_dev_read(im.dev[0], R0 + (uint64_t)b * VIBEFS_META_SIZE,
	    buf, VIBEFS_META_SIZE) == 0);
}

static void
blk_write(uint32_t b, const void *buf)
{
	CHECK(vibefs_dev_write(im.dev[0], R0 + (uint64_t)b * VIBEFS_META_SIZE,
	    buf, VIBEFS_META_SIZE) == 0);
}

static void
flip(uint64_t off, uint8_t mask)
{
	uint8_t b = 0;

	CHECK(vibefs_dev_read(im.dev[0], off, &b, 1) == 0);
	b ^= mask;
	CHECK(vibefs_dev_write(im.dev[0], off, &b, 1) == 0);
}

/* Changes the free inode count in the region header and free summary. */
static void
free_inodes_add(int delta)
{
	static uint8_t b[VIBEFS_META_SIZE];
	struct vibefs_region_hdr *rh = (void *)b;
	struct vibefs_sysfile_block *sf = (void *)b;

	blk_read(0, b);
	vibefs_le32_set(&rh->rh_free_inodes,
	    vibefs_le32_get(&rh->rh_free_inodes) + (uint32_t)delta);
	vibefs_hdr_seal(b, im.seed);
	blk_write(0, b);
	blk_read(B_FSUM, b);
	vibefs_le32_set(&sf->sf_u.fsum[0].fs_free_inodes,
	    vibefs_le32_get(&sf->sf_u.fsum[0].fs_free_inodes) +
	    (uint32_t)delta);
	vibefs_hdr_seal(b, im.seed);
	blk_write(B_FSUM, b);
}

/* Copies the counters of the region header to the free summary. */
static void
fsum_sync(void)
{
	static uint8_t h[VIBEFS_META_SIZE], b[VIBEFS_META_SIZE];
	struct vibefs_region_hdr *rh = (void *)h;
	struct vibefs_sysfile_block *sf = (void *)b;

	blk_read(0, h);
	blk_read(B_FSUM, b);
	sf->sf_u.fsum[0].fs_free_blocks = rh->rh_free_blocks;
	sf->sf_u.fsum[0].fs_free_inodes = rh->rh_free_inodes;
	sf->sf_u.fsum[0].fs_largest_free = rh->rh_largest_free;
	vibefs_hdr_seal(b, im.seed);
	blk_write(B_FSUM, b);
}

/* Marks inodes of chunk 0 in use, in both copies of its map block. */
static void
map_use(unsigned first, unsigned count)
{
	static uint8_t b[VIBEFS_META_SIZE];
	struct vibefs_imap_block *ib = (void *)b;
	struct vibefs_fs *fs;
	vibefs_baddr_t at[2];
	uint64_t mask;
	char msg[256];
	int i;

	CHECK(vibefs_fs_open(im.dev, (unsigned)im.n, &fs, msg,
	    sizeof(msg)) == 0);
	at[0] = fs->fs_imap_loc[0].il_a;
	at[1] = fs->fs_imap_loc[0].il_b;
	for (i = 0; i < 2; i++) {
		CHECK(vibefs_fs_read(fs, at[i], b) == 0);
		mask = vibefs_le64_get(&ib->ib_ent[0].ie_free);
		mask &= ~(((1ull << count) - 1) << first);
		vibefs_le64_set(&ib->ib_ent[0].ie_free, mask);
		vibefs_hdr_seal(b, im.seed);
		CHECK(vibefs_fs_write(fs, at[i], b) == 0);
	}
	CHECK(vibefs_fs_flush(fs) == 0);
	vibefs_fs_close(fs);
	free_inodes_add(-(int)count);
}

/* Region 0 bitmap: sets or clears blocks, then fixes the counters. */
static void
bitmap_edit(uint32_t first, uint32_t count, int used)
{
	struct vibefs_region_img ri;
	uint32_t b, nfree;
	int chk;

	CHECK(vibefs_region_img_read(&ri, im.dev[0], R0, 0, 65536, &im.meta,
	    &chk) == 0);
	CHECK(chk == VIBEFS_CHK_OK);
	if (chk != VIBEFS_CHK_OK)
		return;
	nfree = vibefs_le32_get(&ri.ri_hdr->rh_free_inodes);
	for (b = first; b < first + count; b++) {
		uint8_t *byte = &ri.ri_bm[b / VIBEFS_BITMAP_BITS].
		    bm_bits[(b % VIBEFS_BITMAP_BITS) / 8];

		if (used)
			*byte |= (uint8_t)(1u << (b % 8));
		else
			*byte &= (uint8_t)~(1u << (b % 8));
	}
	vibefs_region_img_finish(&ri, &im.meta, nfree, 0);
	CHECK(vibefs_region_img_write(&ri, im.dev[0], R0) == 0);
	vibefs_region_img_free(&ri);
}

/*
 * Adds to the root directory a subdirectory "sub" (inode 12) and a file
 * "f.txt" (inode 13). The file is inline, or with ext_len > 0 has one
 * extent at region 0 block ext_block.
 */
struct pop {
	int		ext_len;
	uint32_t	ext_block;
	int		file_nlink;
	int		root_nlink;
	unsigned	file_type;	/* in the entry */
	int		bad_hash;	/* name changed after hashing */
	vibefs_ino_t	file_ino;	/* entry points here */
	int		spare;		/* inode 14 in use, named by nobody */
};

static void
pop_defaults(struct pop *o)
{
	memset(o, 0, sizeof(*o));
	o->file_nlink = 1;
	o->root_nlink = 3;
	o->file_type = VIBEFS_DT_REG;
	o->file_ino = FILE_INO;
}

static unsigned
put_entry(uint8_t *p, const uint8_t seed[16], vibefs_ino_t ino,
    unsigned type, const char *name, int bad_hash)
{
	struct vibefs_dirent_inline di;
	size_t len = strlen(name);

	memset(&di, 0, sizeof(di));
	vibefs_le64_set(&di.di_key, vibefs_dirkey(vibefs_siphash24(seed,
	    (const uint8_t *)name, len), 0));
	vibefs_le64_set(&di.di_ent.de_ino, ino);
	di.di_ent.de_type = (uint8_t)type;
	di.di_ent.de_namelen = (uint8_t)len;
	memcpy(p, &di, sizeof(di));
	memcpy(p + sizeof(di), name, len);
	if (bad_hash)
		p[sizeof(di)] ^= 0x01;
	return (unsigned)(sizeof(di) + len);
}

static void
populate(const struct pop *o)
{
	static uint8_t b[VIBEFS_META_SIZE];
	struct vibefs_inode *ino = (void *)b;
	struct vibefs_inode *root = &ino[3], *dir = &ino[DIR_INO % 8], *file = &ino[FILE_INO % 8];
	struct vibefs_sb sb;
	uint8_t ents[2][128];
	unsigned len[2], used;
	uint64_t key[2];
	uint32_t nm;
	int chk, first;

	CHECK(vibefs_label_read(im.dev[0], MIB, VIBEFS_LABEL_PRIMARY, &sb,
	    NULL, &nm, &chk) == 0 && chk == VIBEFS_CHK_OK);
	blk_read(B_IGROUP + 1, b);

	*dir = *root;
	vibefs_le64_set(&dir->i_ino, DIR_INO);
	memset(&dir->i_u, 0, sizeof(dir->i_u));
	vibefs_le64_set(&dir->i_parent, ROOT_INO);

	*file = *root;
	vibefs_le64_set(&file->i_ino, FILE_INO);
	vibefs_le16_set(&file->i_mode, VIBEFS_S_IFREG | 0644);
	vibefs_le32_set(&file->i_nlink, (uint32_t)o->file_nlink);
	vibefs_le64_set(&file->i_parent, ROOT_INO);
	memset(&file->i_u, 0, sizeof(file->i_u));
	if (o->ext_len > 0) {
		file->i_format = VIBEFS_IFMT_EXTENTS;
		vibefs_le64_set(&file->i_size,
		    (uint64_t)o->ext_len * VIBEFS_META_SIZE);
		vibefs_le64_set(&file->i_blocks, (uint64_t)o->ext_len);
		vibefs_le16_set(&file->i_u.ext.ie_count, 1);
		vibefs_le64_set(&file->i_u.ext.ie_ext[0].e_addr,
		    vibefs_baddr(0, o->ext_block));
		vibefs_le32_set(&file->i_u.ext.ie_ext[0].e_len,
		    (uint32_t)o->ext_len);
	} else {
		file->i_format = VIBEFS_IFMT_INLINE;
		vibefs_le64_set(&file->i_size, 5);
		memcpy(file->i_u.raw, "hello", 5);
	}

	/* Root: two inline entries in key order. */
	len[0] = put_entry(ents[0], sb.sb_hash_seed, DIR_INO, VIBEFS_DT_DIR,
	    "sub", 0);
	len[1] = put_entry(ents[1], sb.sb_hash_seed, o->file_ino,
	    o->file_type, "f.txt", o->bad_hash);
	key[0] = vibefs_le64_get((vibefs_le64_t *)ents[0]);
	key[1] = vibefs_le64_get((vibefs_le64_t *)ents[1]);
	first = key[0] < key[1] ? 0 : 1;
	used = 0;
	memcpy(root->i_u.dir.id_data, ents[first], len[first]);
	used += len[first];
	memcpy(root->i_u.dir.id_data + used, ents[!first], len[!first]);
	used += len[!first];
	vibefs_le16_set(&root->i_u.dir.id_count, 2);
	vibefs_le16_set(&root->i_u.dir.id_used, (uint16_t)used);
	vibefs_le32_set(&root->i_nlink, (uint32_t)o->root_nlink);

	if (o->spare) {
		ino[SPARE_INO % 8] = *file;
		vibefs_le64_set(&ino[SPARE_INO % 8].i_ino, SPARE_INO);
		vibefs_inode_seal(&ino[SPARE_INO % 8], im.seed);
	}
	vibefs_inode_seal(root, im.seed);
	vibefs_inode_seal(dir, im.seed);
	vibefs_inode_seal(file, im.seed);
	blk_write(B_IGROUP + 1, b);
	map_use(DIR_INO, o->spare ? 3 : 2);
	if (o->ext_len > 0 && o->ext_block > B_LAST) {
		bitmap_edit(o->ext_block, (uint32_t)o->ext_len, 1);
		fsum_sync();
	}
}

/* Fresh file systems of several shapes have no problems. */
static void
clean(void)
{
	const uint64_t two[] = { 300 * MIB, 400 * MIB };
	const uint64_t one[] = { 1024 * MIB };
	const uint64_t three[] = { 200 * MIB, 64 * MIB, 300 * MIB };
	struct vibefs_fs *fs;
	struct vibefs_dev *devs[2];
	char msg[256];

	img_small();
	expect_clean();
	img_close();

	img_make(2, two, 4096, 12);
	expect_clean();
	/* Either disk alone: the other is missing. */
	CHECK(vibefs_fs_open(&im.dev[1], 1, &fs, msg, sizeof(msg)) == ENXIO);
	CHECK(strstr(msg, "missing disk(s): 0") != NULL);
	/* The same disk twice. */
	devs[0] = devs[1] = im.dev[0];
	CHECK(vibefs_fs_open(devs, 2, &fs, msg, sizeof(msg)) == EINVAL);
	img_close();

	img_make(1, one, 512, 16);		/* 64 KiB data blocks */
	expect_clean();
	img_close();

	img_make(3, three, 512, 12);
	expect_clean();
	img_close();
}

/* Directories and files that are right. */
static void
populated(void)
{
	struct pop o;

	img_small();
	pop_defaults(&o);
	populate(&o);
	expect_clean();
	img_close();

	/* A file with one extent, its blocks marked in the bitmap. */
	img_small();
	pop_defaults(&o);
	o.ext_len = 3;
	o.ext_block = 250;
	populate(&o);
	expect_clean();
	img_close();
}

/* Damage to the structures of directories and files. */
static void
damaged_tree(void)
{
	struct pop o;

	/* Link counts. */
	img_small();
	pop_defaults(&o);
	o.file_nlink = 2;
	o.root_nlink = 2;
	populate(&o);
	CHECK(run_check() == 0);
	CHECK(nproblems == 2);
	CHECK(found("inode 14: nlink 2, named by 1 entries"));
	CHECK(found("directory 11: nlink 2, expected 3"));
	img_close();

	/* The entry says directory, the inode is a file. */
	img_small();
	pop_defaults(&o);
	o.file_type = VIBEFS_DT_DIR;
	populate(&o);
	CHECK(run_check() == 0);
	CHECK(nproblems == 1);
	CHECK(found("\"f.txt\": type 4, inode has 8"));
	img_close();

	/* A name whose key is not its hash. */
	img_small();
	pop_defaults(&o);
	o.bad_hash = 1;
	populate(&o);
	CHECK(run_check() == 0);
	CHECK(nproblems == 1);
	CHECK(found("is not its hash"));
	img_close();

	/* An entry naming a free inode; the file is left unnamed. */
	img_small();
	pop_defaults(&o);
	o.file_ino = SPARE_INO;
	populate(&o);
	CHECK(run_check() == 0);
	CHECK(found("names inode 15, which is not in use"));
	CHECK(found("inode 14: in use but not named by any directory"));
	img_close();

	/* An inode in use that nobody names. */
	img_small();
	pop_defaults(&o);
	o.spare = 1;
	populate(&o);
	CHECK(run_check() == 0);
	CHECK(nproblems == 1);
	CHECK(found("inode 15: in use but not named by any directory"));
	img_close();

	/* A file extent over the subvolume table leaf. */
	img_small();
	pop_defaults(&o);
	o.ext_len = 1;
	o.ext_block = B_SVLEAF;
	populate(&o);
	CHECK(run_check() == 0);
	CHECK(found("1 block(s) at 0:99 also used by another structure"));
	img_close();

	/* A file extent whose blocks the bitmap says are free. */
	img_small();
	pop_defaults(&o);
	o.ext_len = 2;
	o.ext_block = 300;
	populate(&o);
	bitmap_edit(300, 2, 0);
	CHECK(run_check() == 0);
	CHECK(found("region 0: blocks 300-301 used but marked free"));
	img_close();
}

/*
 * An allocation that fails inside the check is an error of the check, never
 * a clean report: with a leak in the image, every point of failure ends in
 * ENOMEM or in the report of the leak (the bitmap pass used to skip the
 * region it could not read and say nothing).
 */
static void
check_nomem(void)
{
	struct vibefs_fs *fs;
	char msg[256];
	unsigned n, enomem = 0;
	long k;
	int error, fired;

	img_small();
	bitmap_edit(1000, 4, 1);
	CHECK(vibefs_fs_open(im.dev, (unsigned)im.n, &fs, msg, sizeof(msg)) ==
	    0);
	for (k = 0; k < 4000; k++) {
		nreports = 0;
		reports[0] = '\0';
		n = 0;
		vibefs_user_alloc_fail_after = k;
		error = vibefs_check(fs, report, NULL, &n);
		fired = vibefs_user_alloc_fail_after == -1;
		vibefs_user_alloc_fail_after = -1;
		if (!fired) {
			/* Past the last allocation: the whole check ran. */
			CHECK(error == 0 && n > 0);
			break;
		}
		CHECK(error == ENOMEM || (error == 0 && n > 0 &&
		    found("marked in use but used by nothing")));
		if (error == ENOMEM)
			enomem++;
	}
	CHECK(k < 4000 && enomem > 0);
	vibefs_fs_close(fs);
	img_close();
}

/* Damage to the file system structures. */
static void
damaged_fs(void)
{
	static uint8_t a[VIBEFS_META_SIZE], b[VIBEFS_META_SIZE];
	struct vibefs_region_hdr *rh = (void *)a;

	/* A flipped bit in an inode. */
	img_small();
	flip(R0 + (B_IGROUP + 1) * VIBEFS_META_SIZE + 3 * VIBEFS_INODE_SIZE + 100, 0x04);
	CHECK(run_check() == 0);
	CHECK(found("inode 11: bad checksum"));
	img_close();

	/* Two blocks swapped. */
	img_small();
	blk_read(B_FSUM, a);
	blk_read(B_DEVS, b);
	blk_write(B_FSUM, b);
	blk_write(B_DEVS, a);
	CHECK(run_check() == 0);
	CHECK(nproblems == 2);
	CHECK(found("free summary: block 0 (0:37): wrong own address"));
	/* The device table is read from its second copy (R31). */
	CHECK(found("critical device table 0:69 (block): the original is bad "
	    "(wrong own address); the second copy is good"));
	img_close();

	/* A bitmap bit cleared under a used block. */
	img_small();
	bitmap_edit(B_SVLEAF, 1, 0);
	CHECK(run_check() == 0);
	CHECK(found("region 0: blocks 99-99 used but marked free"));
	CHECK(found("free summary: entry 0 differs from the region header"));
	img_close();

	/* A bitmap bit set where nothing is. */
	img_small();
	bitmap_edit(1000, 4, 1);
	CHECK(run_check() == 0);
	CHECK(found("region 0: blocks 1000-1003 marked in use but used by "
	    "nothing"));
	img_close();

	/* A wrong counter in the region header. */
	img_small();
	blk_read(0, a);
	vibefs_le32_set(&rh->rh_free_inodes,
	    vibefs_le32_get(&rh->rh_free_inodes) + 1);
	vibefs_hdr_seal(a, im.seed);
	blk_write(0, a);
	CHECK(run_check() == 0);
	CHECK(nproblems == 2);
	CHECK(found("region 0: header says 52 free inodes, the inode map "
	    "has 51"));
	CHECK(found("free summary: entry 0 differs from the region header"));
	img_close();

	/* The first copy of the inode map block: the other one serves. */
	img_small();
	flip(R0 + B_IMAP * VIBEFS_META_SIZE + 2000, 0x80);
	CHECK(run_check() == 0);
	CHECK(nproblems == 1);
	CHECK(found("inode map block 0, copy 0 at 0:20: "));
	img_close();

	/* Labels and partition tables. */
	img_small();
	flip(MIB + (62 * 256 - 16) * VIBEFS_META_SIZE + 300, 0x01);
	flip(2 * 512 + 60, 0x01);
	CHECK(run_check() == 0);
	CHECK(nproblems == 2);
	CHECK(found("disk 0: backup label: bad checksum"));
	CHECK(found("disk 0: primary GPT damaged"));
	img_close();

	/* The primary label, older than the backup. */
	img_small();
	flip(MIB + VIBEFS_LABEL_PRIMARY * VIBEFS_META_SIZE + 300, 0x01);
	CHECK(run_check() == 0);
	CHECK(found("disk 0: primary label: bad checksum"));
	img_close();

	/* The device table: the file system opens from the second copy (R31). */
	img_small();
	flip(R0 + B_DEVS * VIBEFS_META_SIZE + 100, 0x01);
	CHECK(run_check() == 0);
	CHECK(nproblems == 1);
	CHECK(found("critical device table 0:69 (block): the original is bad "
	    "(bad checksum); the second copy is good"));
	img_close();

	/* Both labels: nothing to open. */
	img_small();
	flip(MIB + (62 * 256 - 16) * VIBEFS_META_SIZE + 300, 0x01);
	flip(MIB + VIBEFS_LABEL_PRIMARY * VIBEFS_META_SIZE + 300, 0x01);
	CHECK(run_check() == ENOENT);
	img_close();
}

/*
 * Random damage to the metadata of region 0. Every byte there is under
 * a checksum, so each run must find something, and none may crash (the
 * sanitizer build checks memory).
 */
static void
random_damage(void)
{
	struct pop o;
	uint64_t state = 0x5eed1234abcdull, off;
	int run, k, nflips, error, missed = 0;

	quiet = 1;
	for (run = 0; run < 60; run++) {
		img_small();
		pop_defaults(&o);
		populate(&o);
		nflips = 1 + run % 8;
		for (k = 0; k < nflips; k++) {
			state = state * 6364136223846793005ull +
			    1442695040888963407ull;
			off = (state >> 33) % ((B_LAST + 1) * VIBEFS_META_SIZE);
			flip(R0 + off, (uint8_t)(1u << ((state >> 20) % 8)));
		}
		error = run_check();
		CHECK(error == 0 || error == EBADMSG);
		if (error == 0 && nproblems == 0) {
			missed++;
			fprintf(stderr, "random damage run %d: nothing found\n",
			    run);
		}
		img_close();
	}
	CHECK(missed == 0);

	/*
	 * Now each damaged block is sealed again, so the checker gets past
	 * the checksums into the fields. Some of these changes are
	 * harmless (a timestamp); the point is that nothing crashes.
	 */
	for (run = 0; run < 400; run++) {
		static uint8_t blk[VIBEFS_META_SIZE];
		uint32_t bn;

		img_small();
		pop_defaults(&o);
		populate(&o);
		nflips = 1 + run % 4;
		for (k = 0; k < nflips; k++) {
			state = state * 6364136223846793005ull +
			    1442695040888963407ull;
			off = (state >> 33) % ((B_LAST + 1) * VIBEFS_META_SIZE);
			bn = (uint32_t)(off / VIBEFS_META_SIZE);
			blk_read(bn, blk);
			blk[off % VIBEFS_META_SIZE] ^=
			    (uint8_t)(1u << ((state >> 20) % 8));
			if (bn >= B_IGROUP && bn < B_IGROUP + 8)
				vibefs_inode_seal((struct vibefs_inode *)(blk +
				    off % VIBEFS_META_SIZE / VIBEFS_INODE_SIZE *
				    VIBEFS_INODE_SIZE), im.seed);
			else
				vibefs_hdr_seal(blk, im.seed);
			blk_write(bn, blk);
		}
		error = run_check();
		CHECK(error == 0 || error == EBADMSG || error == ENXIO ||
		    error == EINVAL);
		img_close();
	}
	quiet = 0;
}

int
main(void)
{
	clean();
	populated();
	damaged_tree();
	damaged_fs();
	check_nomem();
	random_damage();
	return TEST_DONE("test_check");
}
