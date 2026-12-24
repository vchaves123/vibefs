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
 * Block and inode allocator. Specific cases first: deferred free, data
 * block alignment and packing, falling back to other regions, running
 * out of space, inode groups and generations, the free summary after a
 * crash and a region header corrected from its bitmap. Then a random
 * model checked against the disk at intervals, and threads.
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vibefs_alloc.h"
#include "vibefs_cache.h"
#include "vibefs_check.h"
#include "vibefs_fsread.h"
#include "vibefs_meta.h"
#include "vibefs_mount.h"
#include "vibefs_region.h"

#include "vibefs_test.h"
#include "t_ino.h"
#include "vibefs_imap.h"
#include "vibefs_fsck.h"
#include "vibefs_testimg.h"

#define ROOT_INO	VIBEFS_SINO_ROOT
#define MS		1000000ull
#define META		VIBEFS_ALLOC_META
#define DATA		VIBEFS_ALLOC_DATA
#define MAXREG		8
#define FILE_MODE	(VIBEFS_S_IFREG | 0644)

static const uint8_t host[16] = { 0xa1, 0xa2, 0xa3, 0xa4, 5, 6, 7, 8,
    9, 10, 11, 12, 13, 14, 15, 16 };

static struct timg ti;
static char msg[256];

/* Background writer: 0 means one hour, so only syncs write. */
static int
mnt(int flags, uint32_t batch, uint64_t wb_ns, struct vibefs_mount **mp)
{
	struct vibefs_mount_args a;
	int error;

	vibefs_mount_defaults(&a);
	a.ma_flags = flags;
	a.ma_writeback_ns = wb_ns != 0 ? wb_ns : 3600000 * MS;
	a.ma_host_id = host;
	a.ma_host_name = "host-a";
	a.ma_gen_batch = batch;
	*mp = NULL;
	error = vibefs_mount(ti.dev, (unsigned)ti.n, &a, mp, msg, sizeof(msg));
	if (error != 0)
		fprintf(stderr, "mount: %s\n", msg);
	return error;
}

static struct vibefs_fs *
fs_open(void)
{
	struct vibefs_fs *fs;

	if (vibefs_fs_open(ti.dev, (unsigned)ti.n, &fs, msg, sizeof(msg)) != 0) {
		fprintf(stderr, "open: %s\n", msg);
		return NULL;
	}
	return fs;
}

/*
 * Header and bitmap of region r from the disk: the check result, or -1.
 * With VIBEFS_CHK_OK the caller frees ri.
 */
static int
region_read(struct vibefs_fs *fs, uint32_t r, struct vibefs_region_img *ri)
{
	const struct vibefs_fs_disk *fd;
	int chk;

	fd = &fs->fs_disks[vibefs_le32_get(&fs->fs_rmap[r].rm_dev)];
	if (vibefs_region_img_read(ri, fd->fd_dev, fd->fd_part_off +
	    vibefs_le64_get(&fs->fs_rmap[r].rm_pos) * VIBEFS_META_SIZE, r,
	    fs->fs_full, &fs->fs_meta, &chk) != 0)
		return -1;
	return chk;
}

static int
ri_bit(const struct vibefs_region_img *ri, uint32_t b)
{
	return (ri->ri_bm[b / VIBEFS_BITMAP_BITS].bm_bits[(b %
	    VIBEFS_BITMAP_BITS) / 8] >> (b % 8)) & 1;
}

/* Bit b of region r on the disk: 1 used, 0 free, -1 cannot tell. */
static int
disk_bit(uint32_t r, uint32_t b)
{
	struct vibefs_fs *fs = fs_open();
	struct vibefs_region_img ri;
	int bit = -1;

	if (fs == NULL)
		return -1;
	if (region_read(fs, r, &ri) == VIBEFS_CHK_OK) {
		bit = ri_bit(&ri, b);
		vibefs_region_img_free(&ri);
	}
	vibefs_fs_close(fs);
	return bit;
}

/* Free blocks of region r in its header on the disk; -1 if unreadable. */
static int64_t
disk_free(uint32_t r)
{
	struct vibefs_fs *fs = fs_open();
	struct vibefs_region_img ri;
	int64_t n = -1;

	if (fs == NULL)
		return -1;
	if (region_read(fs, r, &ri) == VIBEFS_CHK_OK) {
		n = vibefs_le32_get(&ri.ri_hdr->rh_free_blocks);
		vibefs_region_img_free(&ri);
	}
	vibefs_fs_close(fs);
	return n;
}

struct problems {
	int		tolerant;	/* blocks and inodes held by the test */
	unsigned	n;
};

static void
report(void *arg, const char *problem)
{
	struct problems *p = arg;

	if (p->tolerant && (strstr(problem, "marked in use but used by "
	    "nothing") != NULL || strstr(problem, "more block ranges wrong") !=
	    NULL || strstr(problem, "in use but not named by any directory") !=
	    NULL))
		return;
	p->n++;
	fprintf(stderr, "check: %s\n", problem);
}

/*
 * Problems vibefs_check finds; tolerant: not counting the blocks and
 * inodes in use by nothing (held by the test). -1 if it cannot check.
 */
static int
fs_problems(int tolerant)
{
	struct vibefs_fs *fs = fs_open();
	struct problems p;
	unsigned np;
	int error;

	if (fs == NULL)
		return -1;
	p.tolerant = tolerant;
	p.n = 0;
	error = vibefs_check(fs, report, &p, &np);
	vibefs_fs_close(fs);
	return error != 0 ? -1 : (int)p.n;
}

/* Inode generation counter in the primary label of disk 0. */
static uint64_t
label_gen(void)
{
	struct vibefs_sb *sb = malloc(sizeof(*sb));
	struct vibefs_member *mem = malloc(VIBEFS_MEMBERS_MAX * sizeof(*mem));
	uint32_t nm;
	uint64_t gen = 0;

	if (timg_label(ti.dev[0], 0, sb, mem, &nm) == VIBEFS_CHK_OK)
		gen = vibefs_le64_get(&sb->sb_inode_gen);
	free(mem);
	free(sb);
	return gen;
}

/* State in the primary label of disk 0; UINT32_MAX if unreadable. */
static uint32_t
label_state(void)
{
	struct vibefs_sb *sb = malloc(sizeof(*sb));
	struct vibefs_member *mem = malloc(VIBEFS_MEMBERS_MAX * sizeof(*mem));
	uint32_t nm, state = UINT32_MAX;

	if (timg_label(ti.dev[0], 0, sb, mem, &nm) == VIBEFS_CHK_OK)
		state = vibefs_le32_get(&sb->sb_state);
	free(mem);
	free(sb);
	return state;
}

/* Flips a byte of the block at addr on the disk: it no longer checks. */
static void
damage_block(vibefs_baddr_t addr, unsigned off)
{
	struct vibefs_fs *fs = fs_open();
	uint8_t *buf = malloc(VIBEFS_META_SIZE);

	CHECK(fs != NULL);
	if (fs != NULL) {
		CHECK(vibefs_fs_read(fs, addr, buf) == 0);
		buf[off] ^= 0x5a;
		CHECK(vibefs_fs_write(fs, addr, buf) == 0);
		CHECK(vibefs_fs_flush(fs) == 0);
		vibefs_fs_close(fs);
	}
	free(buf);
}

/* The region of the chunk of an inode in use. */
static uint32_t
reg(struct vibefs_mount *m, vibefs_ino_t ino)
{
	return vibefs_baddr_region(t_ino_addr(m->mnt_fs, ino));
}

/* The block of an inode, as the map on the disk has it. */
static vibefs_baddr_t
disk_ino_addr(vibefs_ino_t ino)
{
	struct vibefs_fs *fs = fs_open();
	vibefs_baddr_t a = 0;

	if (fs == NULL)
		return 0;
	a = t_ino_addr(fs, ino);
	vibefs_fs_close(fs);
	return a;
}

/* Version of an inode on the disk; 0 if unreadable. */
static uint64_t
disk_version(vibefs_ino_t ino)
{
	struct vibefs_fs *fs = fs_open();
	struct vibefs_inode in;
	uint64_t v = 0;
	int chk;

	if (fs == NULL)
		return 0;
	if (vibefs_fs_read_inode(fs, ino, &in, &chk) == 0 &&
	    chk == VIBEFS_CHK_OK)
		v = vibefs_le64_get(&in.i_version);
	vibefs_fs_close(fs);
	return v;
}

/* Version in the header of the metadata block at addr on the disk. */
static uint64_t
disk_block_version(vibefs_baddr_t addr)
{
	struct vibefs_fs *fs = fs_open();
	uint8_t *buf = malloc(VIBEFS_META_SIZE);
	uint64_t v = 0;

	if (fs != NULL && buf != NULL && vibefs_fs_read(fs, addr, buf) == 0)
		v = vibefs_le64_get(&((const struct vibefs_hdr *)(const void *)
		    buf)->h_version);
	if (fs != NULL)
		vibefs_fs_close(fs);
	free(buf);
	return v;
}

/* Byte offset of a block on disk 0; 0 if it is not there. */
static uint64_t
blk_off(vibefs_baddr_t addr)
{
	struct vibefs_fs *fs = fs_open();
	uint32_t r = vibefs_baddr_region(addr);
	uint64_t off = 0;

	if (fs == NULL)
		return 0;
	if (r < fs->fs_nregions && vibefs_le32_get(&fs->fs_rmap[r].rm_dev) == 0)
		off = fs->fs_disks[0].fd_part_off +
		    (vibefs_le64_get(&fs->fs_rmap[r].rm_pos) +
		    vibefs_baddr_block(addr)) * VIBEFS_META_SIZE;
	vibefs_fs_close(fs);
	return off;
}

/* The free summary inode. */
static vibefs_ino_t
summary_ino(void)
{
	struct vibefs_fs *fs = fs_open();
	vibefs_ino_t ino;

	if (fs == NULL)
		return 0;
	ino = vibefs_le64_get(&fs->fs_sb.sb_free_summary);
	vibefs_fs_close(fs);
	return ino;
}

/* Block i of the free summary. */
static vibefs_baddr_t
summary_block(uint32_t i)
{
	struct vibefs_fs *fs = fs_open();
	struct vibefs_inode in;
	vibefs_baddr_t addr = 0;
	int chk;

	if (fs == NULL)
		return 0;
	if (vibefs_fs_read_inode(fs, vibefs_le64_get(
	    &fs->fs_sb.sb_free_summary), &in, &chk) != 0 ||
	    chk != VIBEFS_CHK_OK ||
	    vibefs_fs_bmap(fs, &in, i, &addr, NULL) != 0)
		addr = 0;
	vibefs_fs_close(fs);
	return addr;
}

static struct vibefs_alloc_stats
stats(struct vibefs_mount *m)
{
	struct vibefs_alloc_stats s;

	vibefs_alloc_get_stats(m->mnt_alloc, &s);
	return s;
}

/* A new inode, written in use as a regular file. No CHECK: threads. */
static int
inode_new(struct vibefs_mount *m, vibefs_ino_t near, vibefs_ino_t *ino,
    uint64_t *gen)
{
	struct vibefs_inode in;
	int error;

	error = vibefs_alloc_inode(m->mnt_alloc, near, &in);
	if (error != 0)
		return error;
	*ino = vibefs_le64_get(&in.i_ino);
	*gen = vibefs_le64_get(&in.i_gen);
	if (vibefs_le32_get(&in.i_magic) != VIBEFS_MAGIC_INODE ||
	    vibefs_le16_get(&in.i_mode) != 0 || *ino == 0)
		return EBADMSG;
	vibefs_le16_set(&in.i_mode, FILE_MODE);
	vibefs_le32_set(&in.i_nlink, 1);
	return vibefs_cache_write_inode(m->mnt_cache, *ino, &in);
}

/* The free blocks each region's header has on the disk. */
static void
headers_free(uint32_t *free_blocks, uint32_t *nreg)
{
	struct vibefs_fs *fs = fs_open();
	struct vibefs_region_img ri;
	uint32_t r;

	*nreg = 0;
	if (fs == NULL)
		return;
	for (r = 0; r < fs->fs_nregions && r < MAXREG; r++) {
		free_blocks[r] = 0;
		if (region_read(fs, r, &ri) != VIBEFS_CHK_OK)
			continue;
		free_blocks[r] = vibefs_le32_get(&ri.ri_hdr->rh_free_blocks);
		vibefs_region_img_free(&ri);
	}
	*nreg = r;
	vibefs_fs_close(fs);
}

/* The region with the most free blocks (lowest on a tie), skipping one. */
static uint32_t
most_free(const uint32_t *free_blocks, uint32_t nreg, uint32_t skip)
{
	uint32_t r, best = UINT32_MAX;

	for (r = 0; r < nreg; r++)
		if (r != skip && (best == UINT32_MAX ||
		    free_blocks[r] > free_blocks[best]))
			best = r;
	return best;
}

/*
 * Deferred free: a run freed after it reached the disk is not reused
 * before the next sync, and reaches the disk free only with the sync
 * after that; a fresh run is free at once.
 */
static void
test_deferred(void)
{
	struct vibefs_mount *m;
	struct vibefs_alloc *a;
	vibefs_baddr_t x, y, z, w;
	uint32_t got;

	timg_make(&ti, "alloc-defer", 1, 600 * TI_MIB, 0);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	a = m->mnt_alloc;
	CHECK(m->mnt_fs->fs_nregions >= 2 &&
	    vibefs_fs_region_size(m->mnt_fs, 1) == m->mnt_fs->fs_full);

	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 1000), 4, 4, META, &x,
	    &got) == 0 && x == vibefs_baddr(1, 1000) && got == 4);
	CHECK(vibefs_mount_sync(m) == 0);
	vibefs_alloc_free(a, x, 4, META);
	CHECK(stats(m).as_pending == 4);
	CHECK(vibefs_alloc_blocks(a, x, 4, 4, META, &y, &got) == 0 &&
	    y == vibefs_baddr(1, 1004));

	/* One sync frees them; the disk says so after the next one. */
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(stats(m).as_pending == 0);
	/* Bitmap blocks cannot be freed: refused, not deferred. */
	vibefs_alloc_free(a, vibefs_baddr(1, 1), 1, META);
	vibefs_alloc_free(a, vibefs_baddr(1,
	    vibefs_bitmap_blocks(m->mnt_fs->fs_full)), 1, META);
	CHECK(stats(m).as_pending == 0);
	CHECK(disk_bit(1, 1000) == 1 && disk_bit(1, 1004) == 1);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(disk_bit(1, 1000) == 0 && disk_bit(1, 1003) == 0 &&
	    disk_bit(1, 1004) == 1);
	CHECK(vibefs_alloc_blocks(a, x, 4, 4, META, &x, &got) == 0 &&
	    x == vibefs_baddr(1, 1000));

	/* Fresh: allocated and freed with nothing written in between. */
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 2000), 3, 3, META, &z,
	    &got) == 0 && z == vibefs_baddr(1, 2000));
	vibefs_alloc_free(a, z, 3, META);
	CHECK(stats(m).as_pending == 0);
	CHECK(vibefs_alloc_blocks(a, z, 3, 3, META, &z, &got) == 0 &&
	    z == vibefs_baddr(1, 2000));
	vibefs_alloc_free(a, z + 1, 1, META);
	CHECK(stats(m).as_pending == 0);
	CHECK(vibefs_alloc_blocks(a, z + 1, 1, 1, META, &w, &got) == 0 &&
	    w == z + 1);
	/* A write in between: no longer fresh. */
	CHECK(vibefs_mount_sync(m) == 0);
	vibefs_alloc_free(a, z, 3, META);
	CHECK(stats(m).as_pending == 3);
	CHECK(vibefs_alloc_blocks(a, z, 1, 1, META, &w, &got) == 0 &&
	    w == z + 3);
	vibefs_alloc_free(a, w, 1, META);	/* fresh */
	CHECK(stats(m).as_pending == 3);

	/* A sync that fails frees nothing; the next one does. */
	wdev_set_fail(ti.w[0], 1);
	CHECK(vibefs_mount_sync(m) != 0);
	CHECK(stats(m).as_pending == 3);
	wdev_set_fail(ti.w[0], 0);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(stats(m).as_pending == 0);

	/* Unmounting frees what is pending before the labels say clean. */
	vibefs_alloc_free(a, x, 4, META);
	vibefs_alloc_free(a, y, 4, META);
	CHECK(stats(m).as_pending == 8);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) == 0);
	CHECK(disk_bit(1, 1000) == 0 && disk_bit(1, 2000) == 0);
	timg_close(&ti);
}

/*
 * Data runs are whole aligned data blocks; single metadata blocks go
 * first into data blocks already partly used. Also the arguments that
 * are refused.
 */
static void
test_data(void)
{
	struct vibefs_mount *m;
	struct vibefs_alloc *a;
	vibefs_baddr_t d, x, b[6];
	uint32_t got, full;

	timg_make_ex(&ti, "alloc-data", 1, 600 * TI_MIB, 0, 16);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	a = m->mnt_alloc;
	full = m->mnt_fs->fs_full;
	CHECK(m->mnt_fs->fs_dpb == 16 && m->mnt_fs->fs_nregions >= 2 &&
	    vibefs_fs_region_size(m->mnt_fs, 1) == full);
	CHECK(vibefs_bitmap_blocks(full) == 3);	/* blocks 0-3 in use */

	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 5), 48, 16, DATA, &d,
	    &got) == 0 && d == vibefs_baddr(1, 16) && got == 48);

	CHECK(vibefs_alloc_blocks(a, 0, 17, 16, DATA, &x, &got) == EINVAL);
	CHECK(vibefs_alloc_blocks(a, 0, 32, 8, DATA, &x, &got) == EINVAL);
	CHECK(vibefs_alloc_blocks(a, 0, 1, 0, META, &x, &got) == EINVAL);
	CHECK(vibefs_alloc_blocks(a, 0, 1, 2, META, &x, &got) == EINVAL);
	CHECK(vibefs_alloc_blocks(a, 0, full + 1, 1, META, &x, &got) ==
	    EINVAL);
	CHECK(vibefs_alloc_blocks(a, 0, 1, 1, 7, &x, &got) == EINVAL);

	/* Blocks 4-15 share a data block with the data run: filled first. */
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 64), 1, 1, META, &b[0],
	    &got) == 0 && b[0] == vibefs_baddr(1, 4));
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 64), 1, 1, META, &b[1],
	    &got) == 0 && b[1] == vibefs_baddr(1, 5));
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 6), 10, 10, META, &b[2],
	    &got) == 0 && b[2] == vibefs_baddr(1, 6));
	/* No data block partly used left: the goal; then its data block. */
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 64), 1, 1, META, &b[3],
	    &got) == 0 && b[3] == vibefs_baddr(1, 64));
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 64), 1, 1, META, &b[4],
	    &got) == 0 && b[4] == vibefs_baddr(1, 65));
	/*
	 * Goal 100 is in a data block wholly free (96-111): it is not split
	 * while the one partly used (64-79) has room.
	 */
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 100), 1, 1, META, &x,
	    &got) == 0 && x == vibefs_baddr(1, 66) && got == 1);
	vibefs_alloc_free(a, x, 1, META);
	/* A range of sizes is plain first fit. */
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 200), 4, 1, META, &b[5],
	    &got) == 0 && b[5] == vibefs_baddr(1, 200) && got == 4);
	/* Data skips the data block that holds 200-203. */
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 192), 16, 16, DATA, &x,
	    &got) == 0 && x == vibefs_baddr(1, 208) && got == 16);
	vibefs_alloc_free(a, x, 16, DATA);
	/*
	 * Goal 104 with 96-103 free: taking it would split the free data
	 * block 96-111, so the block goes to the end of the run, into the
	 * data block 192-207 that 200-203 already use.
	 */
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 104), 1, 1, META, &x,
	    &got) == 0 && x == vibefs_baddr(1, 199) && got == 1);
	vibefs_alloc_free(a, x, 1, META);

	/* Freed fresh, the data run is found again. */
	vibefs_alloc_free(a, d, 48, DATA);
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 5), 48, 16, DATA, &x,
	    &got) == 0 && x == d && got == 48);
	vibefs_alloc_free(a, x, 48, DATA);

	vibefs_alloc_free(a, b[0], 1, META);
	vibefs_alloc_free(a, b[1], 1, META);
	vibefs_alloc_free(a, b[2], 10, META);
	vibefs_alloc_free(a, b[3], 1, META);
	vibefs_alloc_free(a, b[4], 1, META);
	vibefs_alloc_free(a, b[5], 4, META);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) == 0);
	timg_close(&ti);
}

/*
 * A free run across the goal is seen whole; a region that cannot give
 * the run keeps its header and the summary in step with the longest run
 * the search saw.
 */
static void
test_wrap(void)
{
	struct vibefs_mount *m;
	struct vibefs_alloc *a;
	vibefs_baddr_t fill, x, y;
	uint32_t got, size;

	timg_make(&ti, "alloc-wrap", 1, 600 * TI_MIB, 0);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	a = m->mnt_alloc;
	size = vibefs_fs_region_size(m->mnt_fs, 1);
	CHECK(size == m->mnt_fs->fs_full);
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 0), size, 1, META, &fill,
	    &got) == 0 && fill == vibefs_baddr(1, 4) && got == size - 4);

	/* Free only 100-115; the goal in its middle. */
	vibefs_alloc_free(a, vibefs_baddr(1, 100), 16, META);
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 108), 16, 16, META, &y,
	    &got) == 0 && y == vibefs_baddr(1, 100) && got == 16);

	/* Two runs freed apart make one of 8; the hint said 4. */
	vibefs_alloc_free(a, vibefs_baddr(1, 200), 4, META);
	vibefs_alloc_free(a, vibefs_baddr(1, 204), 4, META);
	vibefs_alloc_free(a, vibefs_baddr(1, 500), 2, META);
	/*
	 * The hint stays a lower bound: 4 here, not 4 + 4 + 2 (the longest
	 * run is 8). Seen on the disk before a failed search sets it.
	 */
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(disk_free(1) == 10);
	CHECK(fs_problems(1) == 0);
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 0), 9, 9, META, &x,
	    &got) == 0 && vibefs_baddr_region(x) != 1);
	vibefs_alloc_free(a, x, 9, META);
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 0), 8, 8, META, &x,
	    &got) == 0 && x == vibefs_baddr(1, 200));
	vibefs_alloc_free(a, x, 8, META);
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 0), 9, 9, META, &x,
	    &got) == 0 && vibefs_baddr_region(x) != 1);
	vibefs_alloc_free(a, x, 9, META);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(fs_problems(1) == 0);

	vibefs_alloc_free(a, vibefs_baddr(1, 4), 96, META);
	vibefs_alloc_free(a, y, 16, META);
	vibefs_alloc_free(a, vibefs_baddr(1, 116), 84, META);
	vibefs_alloc_free(a, vibefs_baddr(1, 208), 292, META);
	vibefs_alloc_free(a, vibefs_baddr(1, 502), size - 502, META);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) == 0);

	/* Unmounted right after a failed search: still in step. */
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m != NULL) {
		a = m->mnt_alloc;
		CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 0), size, 1, META,
		    &fill, &got) == 0 && got == size - 4);
		vibefs_alloc_free(a, vibefs_baddr(1, 300), 2, META);
		vibefs_alloc_free(a, vibefs_baddr(1, 302), 2, META);
		vibefs_alloc_free(a, vibefs_baddr(1, 400), 2, META);
		CHECK(vibefs_mount_sync(m) == 0);
		CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 0), 5, 5, META, &x,
		    &got) == 0 && vibefs_baddr_region(x) != 1);
		vibefs_alloc_free(a, x, 5, META);
		/* Nothing else touches region 1: its blocks stay held. */
		CHECK(vibefs_unmount(m) == 0);
		CHECK(fs_problems(1) == 0);
	}
	timg_close(&ti);
}

/*
 * A goal region that cannot give the run sends it to the region with
 * the most free blocks; so does an inode with no room for a group.
 */
static void
test_regions(void)
{
	struct vibefs_mount *m;
	struct vibefs_alloc *a;
	struct vibefs_alloc_stats s0;
	uint32_t fr[MAXREG], nreg, best, second, got, n = 0, i, lens[8];
	uint64_t taken = 0;
	vibefs_baddr_t x, runs[8];
	vibefs_ino_t ino;
	uint64_t gen;
	int error;

	timg_make(&ti, "alloc-regions", 1, 600 * TI_MIB, 0);
	headers_free(fr, &nreg);
	CHECK(nreg >= 3);
	best = most_free(fr, nreg, UINT32_MAX);
	second = most_free(fr, nreg, best);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m == NULL || nreg < 3) {
		if (m != NULL)
			CHECK(vibefs_unmount(m) == 0);
		timg_close(&ti);
		return;
	}
	a = m->mnt_alloc;
	s0 = stats(m);

	CHECK(vibefs_alloc_blocks(a, 0, 1, 1, META, &x, &got) == 0 &&
	    vibefs_baddr_region(x) == best);
	vibefs_alloc_free(a, x, 1, META);

	/* Fill the best region from its start; then it goes elsewhere. */
	while (n < 8) {
		error = vibefs_alloc_blocks(a, vibefs_baddr(best, 0),
		    m->mnt_fs->fs_full, 1, META, &x, &got);
		CHECK(error == 0);
		if (error != 0)
			break;
		runs[n] = x;
		lens[n++] = got;
		if (vibefs_baddr_region(x) != best)
			break;
		taken += got;
	}
	CHECK(n >= 2 && n < 8 && vibefs_baddr_region(runs[n - 1]) == second);
	CHECK(taken == fr[best]);
	CHECK(stats(m).as_free_blocks == s0.as_free_blocks - taken -
	    lens[n - 1]);
	n--;
	vibefs_alloc_free(a, runs[n], lens[n], META);

	/* No room for an inode group in it either. */
	CHECK(inode_new(m, 0, &ino, &gen) == 0 && reg(m, ino) == second);
	CHECK(vibefs_alloc_free_inode(a, ino) == 0);

	for (i = 0; i < n; i++)
		vibefs_alloc_free(a, runs[i], lens[i], META);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(stats(m).as_free_blocks == s0.as_free_blocks &&
	    stats(m).as_free_inodes == s0.as_free_inodes &&
	    stats(m).as_pending == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) == 0);
	timg_close(&ti);
}

/*
 * Out of space: every free block can be taken; a run freed but pending
 * is reused through a sync; inodes come from the groups there are.
 */
static void
test_enospc(void)
{
	struct vibefs_mount *m;
	struct vibefs_alloc *a;
	struct vibefs_alloc_stats s0;
	vibefs_baddr_t *runs, x;
	uint32_t *lens, got, nruns = 0, i, finodes;
	vibefs_ino_t *inos;
	uint64_t gen;
	uint32_t ninos = 0;
	int error;

	timg_make(&ti, "alloc-enospc", 1, 600 * TI_MIB, 0);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	a = m->mnt_alloc;
	s0 = stats(m);
	runs = calloc(4096, sizeof(*runs));
	lens = calloc(4096, sizeof(*lens));
	while (nruns < 4096) {
		error = vibefs_alloc_blocks(a, 0, m->mnt_fs->fs_full, 1, META,
		    &runs[nruns], &lens[nruns]);
		if (error != 0) {
			CHECK(error == ENOSPC);
			break;
		}
		nruns++;
	}
	CHECK(nruns > 0 && nruns < 4096);
	CHECK(stats(m).as_free_blocks == 0);
	CHECK(vibefs_alloc_blocks(a, 0, 1, 1, META, &x, &got) == ENOSPC);
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 77), 1, 1, META, &x,
	    &got) == ENOSPC);

	/* Pending: the search syncs and finds it. */
	CHECK(vibefs_mount_sync(m) == 0);
	vibefs_alloc_free(a, runs[0], lens[0], META);
	CHECK(stats(m).as_pending == lens[0]);
	CHECK(vibefs_alloc_blocks(a, 0, lens[0], lens[0], META, &x, &got) ==
	    0 && x == runs[0] && got == lens[0]);
	CHECK(stats(m).as_pending == 0);

	/* Inodes: only the free ones of existing groups. */
	finodes = (uint32_t)stats(m).as_free_inodes;
	CHECK(finodes > 0);
	inos = calloc(finodes + 1, sizeof(*inos));
	while (ninos <= finodes) {
		error = inode_new(m, 0, &inos[ninos], &gen);
		if (error != 0) {
			CHECK(error == ENOSPC);
			break;
		}
		ninos++;
	}
	CHECK(ninos == finodes && stats(m).as_free_inodes == 0);
	for (i = 0; i < ninos; i++)
		CHECK(vibefs_alloc_free_inode(a, inos[i]) == 0);
	CHECK(stats(m).as_free_inodes == finodes);

	for (i = 0; i < nruns; i++)
		vibefs_alloc_free(a, runs[i], lens[i], META);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) == 0);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m != NULL) {
		CHECK(stats(m).as_free_blocks == s0.as_free_blocks &&
		    stats(m).as_free_inodes == s0.as_free_inodes);
		CHECK(vibefs_unmount(m) == 0);
	}
	free(inos);
	free(lens);
	free(runs);
	timg_close(&ti);
}

/*
 * Inode groups: made when needed, given back when empty; inodes near
 * another one; the free form; generations unique, batches reserved in
 * the labels, the next one kept at a clean unmount and never reused
 * after a crash.
 */
static void
test_inodes(void)
{
	struct vibefs_mount *m;
	struct vibefs_alloc *a;
	struct vibefs_alloc_stats s0;
	struct vibefs_inode in;
	vibefs_ino_t inos[70], x, held;
	uint64_t gens[70], gen, g0;
	uint32_t r, first, i;
	uint64_t ceiling, next, version;
	uint8_t *hb;

	timg_make(&ti, "alloc-inodes", 1, 600 * TI_MIB, 0);
	CHECK(mnt(0, 8, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	a = m->mnt_alloc;
	s0 = stats(m);
	g0 = (uint32_t)label_gen();
	CHECK(g0 >= 2 && s0.as_gen_next == g0);

	/* A new directory: the region with the most free blocks. */
	CHECK(inode_new(m, 0, &inos[0], &gens[0]) == 0);
	r = reg(m, inos[0]);
	CHECK(r != 0 && gens[0] == g0 && label_gen() == g0 + 8);
	CHECK(stats(m).as_free_inodes == s0.as_free_inodes + 63);
	first = (uint32_t)(inos[0] / VIBEFS_ICHUNK_INODES);
	for (i = 1; i < 64; i++) {
		CHECK(inode_new(m, inos[i - 1], &inos[i], &gens[i]) == 0);
		CHECK(reg(m, inos[i]) == r &&
		    inos[i] / VIBEFS_ICHUNK_INODES == first &&
		    inos[i] != inos[i - 1]);
		CHECK(gens[i] == gens[i - 1] + 1);
	}
	CHECK(label_gen() == g0 + 64);
	/* The group is full: another one. */
	CHECK(inode_new(m, inos[63], &inos[64], &gens[64]) == 0);
	CHECK(reg(m, inos[64]) == r &&
	    inos[64] / VIBEFS_ICHUNK_INODES != first);
	CHECK(stats(m).as_free_inodes == s0.as_free_inodes + 63);
	CHECK(label_gen() == g0 + 72);

	/* Near the root: its chunk in region 0. */
	CHECK(inode_new(m, ROOT_INO, &inos[65], &gens[65]) == 0);
	CHECK(reg(m, inos[65]) == 0);

	/* The free form keeps the generation; twice is refused. */
	CHECK(vibefs_alloc_free_inode(a, inos[10]) == 0);
	CHECK(vibefs_cache_read_inode(m->mnt_cache, inos[10], &in) == 0 &&
	    vibefs_le16_get(&in.i_mode) == 0 &&
	    vibefs_le64_get(&in.i_gen) == gens[10]);
	CHECK(vibefs_alloc_free_inode(a, inos[10]) == EINVAL);
	CHECK(vibefs_alloc_free_inode(a, 100000) ==
	    EINVAL);
	CHECK(vibefs_alloc_free_inode(a, (vibefs_ino_t)1 << 40) ==
	    EINVAL);
	/* Taken again, with a new generation and a newer version. */
	CHECK(vibefs_alloc_inode(a, inos[11], &in) == 0 &&
	    vibefs_le64_get(&in.i_ino) == inos[10] &&
	    vibefs_le64_get(&in.i_gen) == gens[65] + 1);
	vibefs_le16_set(&in.i_mode, FILE_MODE);
	vibefs_le32_set(&in.i_nlink, 1);
	CHECK(vibefs_cache_write_inode(m->mnt_cache, inos[10], &in) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(fs_problems(1) == 0);

	/* A copy read before a sync: the version still goes up. */
	CHECK(vibefs_cache_read_inode(m->mnt_cache, inos[12], &in) == 0);
	version = vibefs_le64_get(&in.i_version);
	vibefs_le32_set(&in.i_gid, 77);
	CHECK(vibefs_cache_write_inode(m->mnt_cache, inos[12], &in) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(disk_version(inos[12]) == version + 1);
	vibefs_le32_set(&in.i_gid, 78);
	CHECK(vibefs_cache_write_inode(m->mnt_cache, inos[12], &in) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(disk_version(inos[12]) == version + 2);

	/* The same for a block: a header copy read before a sync. */
	hb = malloc(VIBEFS_META_SIZE);
	CHECK(hb != NULL);
	if (hb != NULL) {
		CHECK(vibefs_cache_read(m->mnt_cache, vibefs_baddr(r, 0),
		    VIBEFS_MAGIC_REGION, hb) == 0);
		version = vibefs_le64_get(&((const struct vibefs_hdr *)
		    (const void *)hb)->h_version);
		CHECK(vibefs_cache_write(m->mnt_cache, vibefs_baddr(r, 0),
		    hb) == 0);
		CHECK(vibefs_mount_sync(m) == 0);
		CHECK(disk_block_version(vibefs_baddr(r, 0)) == version + 1);
		CHECK(vibefs_cache_write(m->mnt_cache, vibefs_baddr(r, 0),
		    hb) == 0);
		CHECK(vibefs_mount_sync(m) == 0);
		CHECK(disk_block_version(vibefs_baddr(r, 0)) == version + 2);
		free(hb);
	}

	/* Every inode freed: both groups go back. */
	for (i = 0; i < 66; i++)
		CHECK(vibefs_alloc_free_inode(a, inos[i]) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(stats(m).as_free_inodes == s0.as_free_inodes &&
	    stats(m).as_free_blocks == s0.as_free_blocks);
	next = stats(m).as_gen_next;
	CHECK(next == g0 + 67);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(label_gen() == next);
	CHECK(fs_problems(0) == 0);

	/* The next generation after a clean unmount. */
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	/* The labels cannot take a new ceiling: no generation is given. */
	wdev_set_fail(ti.w[0], 1);
	CHECK(vibefs_alloc_inode(m->mnt_alloc, 0, &in) != 0);
	wdev_set_fail(ti.w[0], 0);
	CHECK(label_gen() == next && stats(m).as_gen_next == next);
	CHECK(inode_new(m, 0, &held, &gen) == 0 && gen == next);
	ceiling = label_gen();
	CHECK(ceiling == next + VIBEFS_ALLOC_GEN_BATCH);
	CHECK(vibefs_mount_sync(m) == 0);
	vibefs_mount_drop(m);

	/* After a crash the batch is not reused. */
	CHECK(mnt(0, 0, 0, &m) != 0 && m == NULL);
	if (m != NULL)
		vibefs_mount_drop(m);
	CHECK(mnt(VIBEFS_MNT_FORCE, 0, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	CHECK(inode_new(m, held, &x, &gen) == 0 && gen == ceiling);
	CHECK(vibefs_alloc_free_inode(m->mnt_alloc, x) == 0);
	CHECK(vibefs_alloc_free_inode(m->mnt_alloc, held) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(label_gen() == ceiling + 1);
	CHECK(fs_problems(0) == 0);
	timg_close(&ti);
}

/*
 * After a crash the free summary is rebuilt from the region headers; a
 * header that disagrees with its bitmap is corrected on first use.
 */
/*
 * The header of region r is made to count delta more free blocks;
 * returns what it counted before, or -1.
 */
static int64_t
hdr_add_free(uint32_t r, int delta)
{
	struct vibefs_fs *fs = fs_open();
	struct vibefs_region_hdr *rh;
	int64_t was = -1;

	if (fs == NULL)
		return -1;
	rh = malloc(sizeof(*rh));
	if (rh != NULL && vibefs_fs_read(fs, vibefs_baddr(r, 0), rh) == 0) {
		was = vibefs_le32_get(&rh->rh_free_blocks);
		vibefs_le32_set(&rh->rh_free_blocks, (uint32_t)(was + delta));
		vibefs_hdr_seal(rh, fs->fs_seed);
		CHECK(vibefs_fs_write(fs, vibefs_baddr(r, 0), rh) == 0);
		CHECK(vibefs_fs_flush(fs) == 0);
	}
	free(rh);
	vibefs_fs_close(fs);
	return was;
}

static void
test_crash(void)
{
	struct vibefs_mount *m;
	struct vibefs_alloc *a;
	struct vibefs_alloc_stats s0;
	uint32_t fr[MAXREG], nreg, r, got;
	uint64_t sum;
	vibefs_baddr_t h1, h2, x;
	vibefs_ino_t sino;
	int64_t f1;

	timg_make(&ti, "alloc-crash", 1, 600 * TI_MIB, 0);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	a = m->mnt_alloc;
	s0 = stats(m);
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 500), 100, 100, META,
	    &h1, &got) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 700), 50, 50, META,
	    &h2, &got) == 0);
	/* The headers reach the disk, the summary does not. */
	CHECK(vibefs_cache_sync(m->mnt_cache) == 0);
	vibefs_mount_drop(m);

	CHECK(mnt(VIBEFS_MNT_FORCE, 0, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	headers_free(fr, &nreg);
	for (r = 0, sum = 0; r < nreg; r++)
		sum += fr[r];
	CHECK(sum == s0.as_free_blocks - 150);
	CHECK(stats(m).as_free_blocks == sum);
	vibefs_alloc_free(m->mnt_alloc, h1, 100, META);
	vibefs_alloc_free(m->mnt_alloc, h2, 50, META);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) == 0);

	/* Region 1's header counts 7 free blocks too many. */
	f1 = hdr_add_free(1, 7);
	CHECK(f1 > 0);

	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	CHECK(vibefs_alloc_blocks(m->mnt_alloc, vibefs_baddr(1, 0), 1, 1, META,
	    &x, &got) == 0 && vibefs_baddr_region(x) == 1);
	vibefs_alloc_free(m->mnt_alloc, x, 1, META);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(disk_free(1) == f1);
	CHECK(stats(m).as_free_blocks == s0.as_free_blocks);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) == 0);

	/* After a crash the summary comes from the headers: same count. */
	CHECK(hdr_add_free(1, 7) == f1);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m != NULL)
		vibefs_mount_drop(m);
	CHECK(mnt(VIBEFS_MNT_FORCE, 0, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	/* More than the region holds is not believed past its size. */
	CHECK(stats(m).as_free_blocks > s0.as_free_blocks &&
	    stats(m).as_free_blocks <= s0.as_free_blocks + 7);
	CHECK(vibefs_alloc_blocks(m->mnt_alloc, vibefs_baddr(1, 0), 1, 1, META,
	    &x, &got) == 0 && vibefs_baddr_region(x) == 1);
	vibefs_alloc_free(m->mnt_alloc, x, 1, META);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(disk_free(1) == f1);
	CHECK(stats(m).as_free_blocks == s0.as_free_blocks);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) == 0);

	/* A damaged free summary block is made again by the next sync. */
	x = summary_block(0);
	CHECK(x != 0);
	damage_block(x, 300);
	CHECK(fs_problems(0) > 0);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m != NULL) {
		CHECK(vibefs_unmount(m) == 0);
		CHECK(fs_problems(0) == 0);
	}

	/* A forced mount that fails leaves the labels dirty. */
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m != NULL)
		vibefs_mount_drop(m);
	CHECK(label_state() == VIBEFS_SB_DIRTY);
	sino = summary_ino();
	damage_block(disk_ino_addr(sino),
	    VIBEFS_INO_SLOT(sino) * VIBEFS_INODE_SIZE + 100);
	CHECK(mnt(VIBEFS_MNT_FORCE, 0, 0, &m) != 0 && m == NULL);
	CHECK(label_state() == VIBEFS_SB_DIRTY);
	timg_close(&ti);
}

/*
 * Random model: runs of blocks and inodes taken and given back in a
 * random order, checked as they come and against the disk at intervals.
 */

#define M_FREE		0
#define M_HELD		1
#define M_BASE		2	/* in use by the file system */
#define MODEL_OPS	4000
#define MODEL_EVERY	250
#define MODEL_RUNS	400
#define MODEL_INOS	300

struct run {
	vibefs_baddr_t	addr;
	uint32_t	n;
	int		kind;
};

struct hino {
	vibefs_ino_t	ino;
	uint64_t	gen;
};

static struct {
	struct vibefs_mount *m;
	uint32_t	nreg, nbm, dpb, full;
	uint32_t	size[MAXREG];
	uint8_t		*st[MAXREG];
	uint32_t	*freed[MAXREG];	/* 1 + syncs when freed; 0 never */
	uint32_t	*born[MAXREG];	/* syncs when allocated */
	uint32_t	syncs;
	struct run	runs[MODEL_RUNS];
	unsigned	nruns;
	struct hino	inos[MODEL_INOS];
	unsigned	ninos;
	uint64_t	last_gen;
	int		have_gen;
	unsigned	bad;
} md;

static uint64_t rstate;

static uint32_t
rnd(void)
{
	rstate = rstate * 6364136223846793005ull + 1442695040888963407ull;
	return (uint32_t)(rstate >> 33);
}

static uint32_t
rnd_below(uint32_t n)
{
	return n == 0 ? 0 : rnd() % n;
}

/* Every block's state from the disk, after two syncs. */
static void
model_refresh(int full_check)
{
	struct vibefs_alloc_stats s;
	struct vibefs_region_img ri;
	struct vibefs_inode in;
	struct vibefs_fs *fs;
	uint64_t sfree = 0, sifree = 0;
	uint32_t r, b, nfree, largest;
	unsigned i, bad = 0;
	int chk, used;

	CHECK(vibefs_mount_sync(md.m) == 0);
	md.syncs++;
	CHECK(vibefs_mount_sync(md.m) == 0);
	md.syncs++;
	s = stats(md.m);
	CHECK(s.as_pending == 0);
	fs = fs_open();
	CHECK(fs != NULL);
	if (fs == NULL)
		return;
	for (r = 0; r < md.nreg; r++) {
		chk = region_read(fs, r, &ri);
		CHECK(chk == VIBEFS_CHK_OK);
		if (chk != VIBEFS_CHK_OK)
			continue;
		vibefs_region_img_count(&ri, &nfree, &largest);
		CHECK(vibefs_le32_get(&ri.ri_hdr->rh_free_blocks) == nfree);
		CHECK(vibefs_le32_get(&ri.ri_hdr->rh_largest_free) <= largest);
		sfree += nfree;
		sifree += vibefs_le32_get(&ri.ri_hdr->rh_free_inodes);
		for (b = 0; b < md.size[r]; b++) {
			used = ri_bit(&ri, b);
			if (md.st[r][b] == M_HELD) {
				if (!used)
					bad++;
			} else
				md.st[r][b] = used ? M_BASE : M_FREE;
		}
		vibefs_region_img_free(&ri);
	}
	CHECK(bad == 0);
	CHECK(s.as_free_blocks == sfree && s.as_free_inodes == sifree);
	for (i = 0, bad = 0; i < md.ninos; i++) {
		if (vibefs_fs_read_inode(fs, md.inos[i].ino, &in, &chk) != 0 ||
		    chk != VIBEFS_CHK_OK ||
		    vibefs_le16_get(&in.i_mode) != FILE_MODE ||
		    vibefs_le64_get(&in.i_gen) != md.inos[i].gen)
			bad++;
	}
	CHECK(bad == 0);
	vibefs_fs_close(fs);
	if (full_check)
		CHECK(fs_problems(1) == 0);
}

static void
model_init(struct vibefs_mount *m)
{
	uint32_t r;

	memset(&md, 0, sizeof(md));
	md.m = m;
	md.nreg = m->mnt_fs->fs_nregions;
	md.full = m->mnt_fs->fs_full;
	md.nbm = vibefs_bitmap_blocks(md.full);
	md.dpb = m->mnt_fs->fs_dpb;
	CHECK(md.nreg <= MAXREG);
	if (md.nreg > MAXREG)
		md.nreg = MAXREG;
	for (r = 0; r < md.nreg; r++) {
		md.size[r] = vibefs_fs_region_size(m->mnt_fs, r);
		md.st[r] = calloc(md.size[r], 1);
		md.freed[r] = calloc(md.size[r], sizeof(uint32_t));
		md.born[r] = calloc(md.size[r], sizeof(uint32_t));
	}
	model_refresh(0);
}

static void
model_done(void)
{
	uint32_t r;

	for (r = 0; r < md.nreg; r++) {
		free(md.st[r]);
		free(md.freed[r]);
		free(md.born[r]);
	}
}

/* A run just allocated: where it may be, and that it was free. */
static void
model_take(vibefs_baddr_t addr, uint32_t n, uint32_t want, uint32_t min,
    int kind)
{
	uint32_t r = vibefs_baddr_region(addr), b = vibefs_baddr_block(addr);
	uint32_t i, f;
	unsigned bad = 0;

	CHECK(n >= min && n <= want);
	CHECK(r < md.nreg && b >= 1 + md.nbm && n <= md.size[r] - b);
	if (r >= md.nreg || b < 1 + md.nbm || n > md.size[r] - b)
		return;
	if (kind == DATA)
		CHECK(b % md.dpb == 0 && n % md.dpb == 0);
	for (i = b; i < b + n; i++) {
		if (md.st[r][i] != M_FREE)
			bad++;
		if (md.freed[r][i] != 0) {
			/* Pending, unless allocated since the last sync. */
			f = md.freed[r][i] - 1;
			if (md.syncs <= f && md.born[r][i] != f)
				bad++;
		}
		md.st[r][i] = M_HELD;
		md.born[r][i] = md.syncs;
		md.freed[r][i] = 0;
	}
	CHECK(bad == 0);
	if (bad != 0 && md.bad++ < 5)
		fprintf(stderr, "model: run %#llx+%u was not free\n",
		    (unsigned long long)addr, n);
}

static void
model_give(vibefs_baddr_t addr, uint32_t n, int kind)
{
	uint32_t r = vibefs_baddr_region(addr), b = vibefs_baddr_block(addr);
	uint32_t i;
	unsigned bad = 0;

	for (i = b; i < b + n; i++) {
		if (md.st[r][i] != M_HELD)
			bad++;
		md.st[r][i] = M_FREE;
		md.freed[r][i] = md.syncs + 1;
	}
	CHECK(bad == 0);
	vibefs_alloc_free(md.m->mnt_alloc, addr, n, kind);
}

static vibefs_baddr_t
model_goal(void)
{
	const struct run *x;
	uint32_t r;

	switch (rnd_below(4)) {
	case 0:
		return 0;
	case 1:
		if (md.nruns > 0) {
			x = &md.runs[rnd_below(md.nruns)];
			return x->addr + x->n;
		}
		return 0;
	default:
		r = rnd_below(md.nreg);
		return vibefs_baddr(r, rnd_below(md.size[r]));
	}
}

static void
model_alloc(int kind)
{
	vibefs_baddr_t addr;
	uint32_t want, min, got;
	int error;

	if (kind == DATA) {
		want = md.dpb * (1 + rnd_below(rnd_below(4) == 0 ? 64 : 8));
		min = md.dpb * (1 + rnd_below(want / md.dpb));
	} else {
		want = 1 + rnd_below(rnd_below(4) == 0 ? 64 : 8);
		min = rnd_below(2) ? want : 1 + rnd_below(want);
	}
	error = vibefs_alloc_blocks(md.m->mnt_alloc, model_goal(), want, min,
	    kind, &addr, &got);
	CHECK(error == 0);
	if (error != 0)
		return;
	model_take(addr, got, want, min, kind);
	md.runs[md.nruns].addr = addr;
	md.runs[md.nruns].n = got;
	md.runs[md.nruns].kind = kind;
	md.nruns++;
}

/* Part of a run, whole data blocks for data. */
static void
model_free(void)
{
	struct run *x;
	uint32_t unit, units, off, len;

	if (md.nruns == 0)
		return;
	x = &md.runs[rnd_below(md.nruns)];
	unit = x->kind == DATA ? md.dpb : 1;
	units = x->n / unit;
	off = rnd_below(units);
	len = rnd_below(3) == 0 ? units - off : 1 + rnd_below(units - off);
	model_give(x->addr + (uint64_t)off * unit, len * unit, x->kind);
	if (off + len < units && off > 0 && md.nruns < MODEL_RUNS) {
		md.runs[md.nruns].addr = x->addr + (uint64_t)(off + len) * unit;
		md.runs[md.nruns].n = (units - off - len) * unit;
		md.runs[md.nruns].kind = x->kind;
		md.nruns++;
		x->n = off * unit;
	} else if (off + len < units && off > 0) {
		/* No room to split: give back the tail too. */
		model_give(x->addr + (uint64_t)(off + len) * unit,
		    (units - off - len) * unit, x->kind);
		x->n = off * unit;
	} else if (off > 0) {
		x->n = off * unit;
	} else if (len < units) {
		x->addr += (uint64_t)len * unit;
		x->n -= len * unit;
	} else
		*x = md.runs[--md.nruns];
}

static void
model_inode(void)
{
	vibefs_ino_t near = 0, ino;
	uint64_t gen;
	unsigned i;
	int error;

	switch (rnd_below(4)) {
	case 0:
		break;
	case 1:
		near = ROOT_INO;
		break;
	case 2:
		near = (vibefs_ino_t)1 << 40;	/* no such inode */
		break;
	default:
		if (md.ninos > 0)
			near = md.inos[rnd_below(md.ninos)].ino;
	}
	error = inode_new(md.m, near, &ino, &gen);
	CHECK(error == 0);
	if (error != 0)
		return;
	if (near != 0 && near < ((vibefs_ino_t)1 << 40))
		CHECK(reg(md.m, ino) == reg(md.m, near));
	if (md.have_gen)
		CHECK(gen == md.last_gen + 1);
	md.last_gen = gen;
	md.have_gen = 1;
	for (i = 0; i < md.ninos; i++)
		CHECK(md.inos[i].ino != ino);
	md.inos[md.ninos].ino = ino;
	md.inos[md.ninos].gen = gen;
	md.ninos++;
}

static void
model_free_inode(void)
{
	unsigned i;
	vibefs_ino_t ino;

	if (md.ninos == 0)
		return;
	i = rnd_below(md.ninos);
	ino = md.inos[i].ino;
	md.inos[i] = md.inos[--md.ninos];
	CHECK(vibefs_alloc_free_inode(md.m->mnt_alloc, ino) == 0);
	if (rnd_below(8) == 0)
		CHECK(vibefs_alloc_free_inode(md.m->mnt_alloc, ino) == EINVAL);
}

static void
test_model(void)
{
	struct vibefs_mount *m;
	struct vibefs_alloc_stats s0;
	unsigned i, op;

	timg_make_ex(&ti, "alloc-model", 2, 320 * TI_MIB, 0, 13);
	CHECK(mnt(0, 16, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	s0 = stats(m);
	model_init(m);
	CHECK(md.dpb == 2 && md.nreg >= 3);
	rstate = 20261207;
	for (i = 0; i < MODEL_OPS; i++) {
		op = rnd_below(100);
		if (op < 30 && md.nruns < MODEL_RUNS)
			model_alloc(META);
		else if (op < 45 && md.nruns < MODEL_RUNS)
			model_alloc(DATA);
		else if (op < 70)
			model_free();
		else if (op < 82 && md.ninos < MODEL_INOS)
			model_inode();
		else if (op < 96)
			model_free_inode();
		else
			model_refresh(0);
		if ((i + 1) % MODEL_EVERY == 0)
			model_refresh(1);
	}
	while (md.nruns > 0) {
		model_give(md.runs[md.nruns - 1].addr, md.runs[md.nruns - 1].n,
		    md.runs[md.nruns - 1].kind);
		md.nruns--;
	}
	while (md.ninos > 0)
		CHECK(vibefs_alloc_free_inode(m->mnt_alloc,
		    md.inos[--md.ninos].ino) == 0);
	model_refresh(1);
	CHECK(fs_problems(0) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) == 0);
	model_done();
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m != NULL) {
		CHECK(stats(m).as_free_blocks == s0.as_free_blocks &&
		    stats(m).as_free_inodes == s0.as_free_inodes);
		CHECK(vibefs_unmount(m) == 0);
	}
	timg_close(&ti);
}

/*
 * Threads allocating and freeing at once, with the background writer
 * and syncs running: no block or inode is given twice.
 */

#define TH_N		4
#define TH_OPS		1500
#define TH_RUNS		64
#define TH_INOS		32

static struct {
	struct vibefs_mount *m;
	vibefs_mutex_t	lock;
	uint8_t		*st[MAXREG];
	uint32_t	size[MAXREG], nreg;
	vibefs_ino_t	inos[TH_N * TH_INOS];
	unsigned	ninos;
} sh;

struct worker {
	vibefs_thread_t	t;
	unsigned	id;
	uint64_t	rs;
	unsigned	errors, doubles;
	struct run	runs[TH_RUNS];
	unsigned	nruns;
	vibefs_ino_t	inos[TH_INOS];
	unsigned	ninos;
	uint64_t	*gens;
	unsigned	ngens;
};

static uint32_t
w_rnd(struct worker *w, uint32_t n)
{
	w->rs = w->rs * 6364136223846793005ull + 1442695040888963407ull;
	return n == 0 ? 0 : (uint32_t)(w->rs >> 33) % n;
}

static void
sh_mark(struct worker *w, vibefs_baddr_t addr, uint32_t n, int held)
{
	uint32_t r = vibefs_baddr_region(addr), b = vibefs_baddr_block(addr);
	uint32_t i;

	vibefs_mutex_lock(&sh.lock);
	if (r >= sh.nreg || n > sh.size[r] || b > sh.size[r] - n) {
		w->errors++;
		vibefs_mutex_unlock(&sh.lock);
		return;
	}
	for (i = b; i < b + n; i++) {
		if (held && sh.st[r][i])
			w->doubles++;
		sh.st[r][i] = (uint8_t)held;
	}
	vibefs_mutex_unlock(&sh.lock);
}

static void
sh_inode(struct worker *w, vibefs_ino_t ino, int held)
{
	unsigned i;

	vibefs_mutex_lock(&sh.lock);
	for (i = 0; i < sh.ninos; i++)
		if (sh.inos[i] == ino)
			break;
	if (held) {
		if (i < sh.ninos)
			w->doubles++;
		else
			sh.inos[sh.ninos++] = ino;
	} else if (i < sh.ninos)
		sh.inos[i] = sh.inos[--sh.ninos];
	vibefs_mutex_unlock(&sh.lock);
}

static void
worker(void *arg)
{
	struct worker *w = arg;
	struct vibefs_alloc *a = sh.m->mnt_alloc;
	struct run *x;
	vibefs_baddr_t addr;
	vibefs_ino_t ino;
	uint32_t want, got, r, unit;
	uint64_t gen;
	unsigned i, op;
	int error, kind;

	for (i = 0; i < TH_OPS; i++) {
		op = w_rnd(w, 100);
		if (op < 35 && w->nruns < TH_RUNS) {
			kind = w_rnd(w, 3) == 0 ? DATA : META;
			unit = kind == DATA ? sh.m->mnt_fs->fs_dpb : 1;
			want = unit * (1 + w_rnd(w, 16));
			r = w_rnd(w, sh.nreg);
			error = vibefs_alloc_blocks(a, w_rnd(w, 2) ? 0 :
			    vibefs_baddr(r, w_rnd(w, sh.size[r])), want,
			    unit * (1 + w_rnd(w, want / unit)), kind, &addr,
			    &got);
			if (error != 0) {
				w->errors++;
				continue;
			}
			sh_mark(w, addr, got, 1);
			x = &w->runs[w->nruns++];
			x->addr = addr;
			x->n = got;
			x->kind = kind;
		} else if (op < 70 && w->nruns > 0) {
			x = &w->runs[w_rnd(w, w->nruns)];
			sh_mark(w, x->addr, x->n, 0);
			vibefs_alloc_free(a, x->addr, x->n, x->kind);
			*x = w->runs[--w->nruns];
		} else if (op < 82 && w->ninos < TH_INOS) {
			error = inode_new(sh.m, w->ninos > 0 && w_rnd(w, 2) ?
			    w->inos[w_rnd(w, w->ninos)] : 0, &ino, &gen);
			if (error != 0) {
				w->errors++;
				continue;
			}
			sh_inode(w, ino, 1);
			w->inos[w->ninos++] = ino;
			w->gens[w->ngens++] = gen;
		} else if (op < 97 && w->ninos > 0) {
			op = w_rnd(w, w->ninos);
			ino = w->inos[op];
			w->inos[op] = w->inos[--w->ninos];
			sh_inode(w, ino, 0);
			if (vibefs_alloc_free_inode(a, ino) != 0)
				w->errors++;
		} else if (w->id == 0) {
			if (vibefs_mount_sync(sh.m) != 0)
				w->errors++;
		}
	}
	while (w->nruns > 0) {
		x = &w->runs[--w->nruns];
		sh_mark(w, x->addr, x->n, 0);
		vibefs_alloc_free(a, x->addr, x->n, x->kind);
	}
	while (w->ninos > 0) {
		ino = w->inos[--w->ninos];
		sh_inode(w, ino, 0);
		if (vibefs_alloc_free_inode(a, ino) != 0)
			w->errors++;
	}
}

static int
cmp_u64(const void *x, const void *y)
{
	uint64_t a = *(const uint64_t *)x, b = *(const uint64_t *)y;

	return a < b ? -1 : a > b;
}

static void
test_threads(void)
{
	struct worker *ws;
	struct vibefs_alloc_stats s0;
	uint64_t *all;
	uint32_t r;
	unsigned i, j, n = 0, dup = 0;

	timg_make_ex(&ti, "alloc-threads", 1, 600 * TI_MIB, 0, 13);
	CHECK(mnt(0, 32, 2 * MS, &sh.m) == 0);
	if (sh.m == NULL) {
		timg_close(&ti);
		return;
	}
	s0 = stats(sh.m);
	vibefs_mutex_init(&sh.lock);
	sh.nreg = sh.m->mnt_fs->fs_nregions;
	if (sh.nreg > MAXREG)
		sh.nreg = MAXREG;
	sh.ninos = 0;
	for (r = 0; r < sh.nreg; r++) {
		sh.size[r] = vibefs_fs_region_size(sh.m->mnt_fs, r);
		sh.st[r] = calloc(sh.size[r], 1);
	}
	ws = calloc(TH_N, sizeof(*ws));
	for (i = 0; i < TH_N; i++) {
		ws[i].id = i;
		ws[i].rs = 1000 + i;
		ws[i].gens = calloc(TH_OPS, sizeof(uint64_t));
		CHECK(vibefs_thread_create(&ws[i].t, worker, &ws[i],
		    "alloc-test") == 0);
	}
	for (i = 0; i < TH_N; i++)
		vibefs_thread_join(&ws[i].t);
	all = calloc(TH_N * TH_OPS, sizeof(uint64_t));
	for (i = 0; i < TH_N; i++) {
		CHECK(ws[i].errors == 0 && ws[i].doubles == 0);
		for (j = 0; j < ws[i].ngens; j++)
			all[n++] = ws[i].gens[j];
		free(ws[i].gens);
	}
	qsort(all, n, sizeof(*all), cmp_u64);
	for (i = 1; i < n; i++)
		if (all[i] == all[i - 1])
			dup++;
	CHECK(n > 0 && dup == 0);
	free(all);
	free(ws);
	CHECK(vibefs_mount_sync(sh.m) == 0);
	CHECK(vibefs_mount_sync(sh.m) == 0);
	CHECK(stats(sh.m).as_pending == 0 &&
	    stats(sh.m).as_free_blocks == s0.as_free_blocks &&
	    stats(sh.m).as_free_inodes == s0.as_free_inodes);
	CHECK(vibefs_unmount(sh.m) == 0);
	CHECK(fs_problems(0) == 0);
	for (r = 0; r < sh.nreg; r++)
		free(sh.st[r]);
	vibefs_mutex_destroy(&sh.lock);
	timg_close(&ti);
}

/*
 * A sync whose allocator flush fails still syncs the cache: what is
 * dirty reaches the disk and the blocks waiting for a sync are freed.
 * The flush is made to fail by caching its summary block as inodes.
 */
static void
test_sync_partial(void)
{
	struct vibefs_mount *m;
	struct vibefs_alloc *a;
	struct vibefs_inode in;
	vibefs_baddr_t x, y, sb;
	uint32_t got, yr, yb;

	timg_make(&ti, "alloc-syncpart", 1, 600 * TI_MIB, 0);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	a = m->mnt_alloc;
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 1000), 4, 4, META, &x,
	    &got) == 0 && x == vibefs_baddr(1, 1000) && got == 4);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(disk_bit(1, 1000) == 1);
	vibefs_alloc_free(a, x, 4, META);	/* on the disk: deferred */
	CHECK(stats(m).as_pending == 4);
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 2000), 1, 1, META, &y,
	    &got) == 0 && got == 1);
	yr = vibefs_baddr_region(y);
	yb = vibefs_baddr_block(y);
	CHECK(disk_bit(yr, yb) == 0);	/* only in the cache */

	/* The summary block cached as an inode block: wrong kind. */
	sb = summary_block(0);
	CHECK(sb != 0);
	vibefs_cache_forget(m->mnt_cache, sb);
	CHECK(vibefs_imap_place(&m->mnt_fs->fs_imap, 100, sb) == 0);
	CHECK(vibefs_cache_read_inode(m->mnt_cache,
	    100 * VIBEFS_ICHUNK_INODES, &in) == EBADMSG);
	CHECK(vibefs_imap_drop(&m->mnt_fs->fs_imap, 100) == 0);

	/* The flush fails, but the cache is synced all the same. */
	CHECK(vibefs_mount_sync(m) == EINVAL);
	CHECK(disk_bit(yr, yb) == 1);
	CHECK(stats(m).as_pending == 0);

	/* Back to normal; y goes too, so the checker finds nothing held. */
	vibefs_cache_forget(m->mnt_cache, sb);
	vibefs_alloc_free(a, y, 1, META);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) == 0);
	CHECK(disk_bit(yr, yb) == 0);
	timg_close(&ti);
}

/* A mount with a cache of the smallest size. */
static int
mnt_small(struct vibefs_mount **mp)
{
	struct vibefs_mount_args ma;

	vibefs_mount_defaults(&ma);
	ma.ma_cache_bytes = (uint64_t)VIBEFS_CACHE_BLOCKS_MIN *
	    VIBEFS_META_SIZE;
	ma.ma_writeback_ns = 3600000 * MS;
	ma.ma_host_id = host;
	ma.ma_host_name = "host-a";
	*mp = NULL;
	return vibefs_mount(ti.dev, (unsigned)ti.n, &ma, mp, msg, sizeof(msg));
}

/*
 * A region that cannot be loaded for a passing reason (an I/O error
 * making room in a full cache) is not marked damaged: once the disk
 * works again, the region is used.
 */
static void
test_load_eio(void)
{
	struct vibefs_mount *m;
	struct vibefs_alloc *a;
	struct vibefs_hdr *h;
	vibefs_baddr_t fill, x = 0;
	uint8_t *buf;
	uint32_t got, i;

	timg_make(&ti, "alloc-loadeio", 1, 600 * TI_MIB, 0);
	CHECK(mnt_small(&m) == 0);
	if (m == NULL) {
		fprintf(stderr, "mount: %s\n", msg);
		timg_close(&ti);
		return;
	}
	a = m->mnt_alloc;
	CHECK(m->mnt_fs->fs_nregions >= 2 &&
	    vibefs_fs_region_size(m->mnt_fs, 1) == m->mnt_fs->fs_full);

	/* Every buffer of the cache dirty, none of region 1 among them. */
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(0, 1000),
	    VIBEFS_CACHE_BLOCKS_MIN, VIBEFS_CACHE_BLOCKS_MIN, META, &fill,
	    &got) == 0 && vibefs_baddr_region(fill) == 0 &&
	    got == VIBEFS_CACHE_BLOCKS_MIN);
	buf = calloc(1, VIBEFS_META_SIZE);
	CHECK(buf != NULL);
	if (buf != NULL) {
		h = (struct vibefs_hdr *)(void *)buf;
		vibefs_le32_set(&h->h_magic, VIBEFS_MAGIC_BITMAP);
		for (i = 0; i < VIBEFS_CACHE_BLOCKS_MIN; i++)
			CHECK(vibefs_cache_write(m->mnt_cache, fill + i,
			    buf) == 0);
		free(buf);
	}

	/* Loading region 1 needs a write to make room: it fails. */
	wdev_set_fail(ti.w[0], 1);
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 1000), 4, 4, META, &x,
	    &got) == EIO);
	wdev_set_fail(ti.w[0], 0);

	/* Not damaged: the next use loads it and allocates at the goal. */
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 1000), 4, 4, META, &x,
	    &got) == 0 && x == vibefs_baddr(1, 1000) && got == 4);

	vibefs_alloc_free(a, x, 4, META);
	vibefs_alloc_free(a, fill, VIBEFS_CACHE_BLOCKS_MIN, META);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) == 0);
	timg_close(&ti);
}

/*
 * A region header the cache cannot take (full of dirty blocks, the
 * disk failing) is written again by the next sync, even if nothing
 * uses the region before it.
 */
static void
test_hdr_retry(void)
{
	struct vibefs_mount *m;
	struct vibefs_alloc *a;
	struct vibefs_cache_stats cs;
	vibefs_baddr_t f, y;
	uint32_t got, i, nfill = VIBEFS_CACHE_BLOCKS_MIN - 1;
	int64_t before;
	uint8_t *buf = calloc(1, VIBEFS_META_SIZE);

	CHECK(buf != NULL);
	timg_make(&ti, "alloc-hdr", 1, 600 * TI_MIB, 0);
	CHECK(mnt_small(&m) == 0);
	if (m == NULL || buf == NULL) {
		if (m != NULL)
			vibefs_mount_drop(m);
		free(buf);
		timg_close(&ti);
		return;
	}
	a = m->mnt_alloc;
	CHECK(m->mnt_fs->fs_nregions >= 2 &&
	    vibefs_fs_region_size(m->mnt_fs, 1) == m->mnt_fs->fs_full);

	/* Region 1 loaded, with room for the fillers; then all clean. */
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 2000), nfill, nfill,
	    META, &f, &got) == 0 && f == vibefs_baddr(1, 2000) &&
	    got == nfill);
	CHECK(vibefs_mount_sync(m) == 0);
	before = disk_free(1);
	CHECK(before > 0);

	/*
	 * Dirty fillers leave room for one clean block; reading bitmap
	 * block 0 of region 1 then makes it that one, so the region header
	 * is out.
	 */
	memset(buf, 0, VIBEFS_META_SIZE);
	for (i = 0; i < nfill; i++)
		CHECK(vibefs_cache_write(m->mnt_cache, f + i, buf) == 0);
	CHECK(vibefs_cache_read(m->mnt_cache, vibefs_baddr(1, 1),
	    VIBEFS_MAGIC_BITMAP, buf) == 0);
	vibefs_cache_get_stats(m->mnt_cache, &cs);
	CHECK(cs.cs_blocks == VIBEFS_CACHE_BLOCKS_MIN &&
	    cs.cs_dirty == nfill);

	/* The bitmap is a hit; the header needs room, and that write fails. */
	wdev_set_fail(ti.w[0], 1);
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 3000), 1, 1, META, &y,
	    &got) == 0 && y == vibefs_baddr(1, 3000) && got == 1);
	wdev_set_fail(ti.w[0], 0);
	CHECK(disk_free(1) == before);

	/* Nothing uses region 1 again: the sync itself writes the header. */
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(disk_bit(1, 3000) == 1);
	CHECK(disk_free(1) == before - 1);

	vibefs_alloc_free(a, y, 1, META);
	vibefs_alloc_free(a, f, nfill, META);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) == 0);
	free(buf);
	timg_close(&ti);
}

/*
 * A bitmap block that becomes full is skipped by later searches without
 * being read: even out of the cache, it costs no disk read.
 */
static void
test_bmfull(void)
{
	struct vibefs_mount *m;
	struct vibefs_alloc *a;
	struct vibefs_cache_stats c0, c1;
	vibefs_baddr_t run, x;
	uint32_t got, size;

	timg_make(&ti, "alloc-bmfull", 1, 600 * TI_MIB, 0);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	a = m->mnt_alloc;
	size = vibefs_fs_region_size(m->mnt_fs, 1);
	CHECK(vibefs_bitmap_blocks(size) >= 2 &&
	    size > VIBEFS_BITMAP_BITS + 2);

	/* Blocks 4 to VIBEFS_BITMAP_BITS: bitmap block 0 full, one bit in 1. */
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 0), VIBEFS_BITMAP_BITS - 3,
	    VIBEFS_BITMAP_BITS - 3, META, &run, &got) == 0 &&
	    run == vibefs_baddr(1, 4) && got == VIBEFS_BITMAP_BITS - 3);
	CHECK(vibefs_mount_sync(m) == 0);
	/* Bitmap block 0 on the disk only, as if evicted. */
	vibefs_cache_forget(m->mnt_cache, vibefs_baddr(1, 1));

	vibefs_cache_get_stats(m->mnt_cache, &c0);
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 0), 1, 1, META, &x,
	    &got) == 0 && x == vibefs_baddr(1, VIBEFS_BITMAP_BITS + 1) &&
	    got == 1);
	vibefs_cache_get_stats(m->mnt_cache, &c1);
	CHECK(c1.cs_reads == c0.cs_reads);

	vibefs_alloc_free(a, x, 1, META);
	vibefs_alloc_free(a, run, VIBEFS_BITMAP_BITS - 3, META);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) == 0);
	timg_close(&ti);
}

/*
 * Two regions with the same free blocks: the lowest number wins. Region
 * 1 is cut down to the free blocks of region 0.
 */
static void
test_tie(void)
{
	struct vibefs_mount *m;
	struct vibefs_alloc *a;
	uint32_t fr[MAXREG], nreg, got, d, r;
	uint64_t sum = 0;
	vibefs_baddr_t cut = 0, x = 0;
	int ok;

	timg_make(&ti, "alloc-tie", 1, 600 * TI_MIB, 0);
	headers_free(fr, &nreg);
	ok = nreg >= 3 && fr[1] > fr[0];
	for (r = 2; r < nreg && ok; r++)
		ok = fr[r] < fr[0];
	CHECK(ok);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m == NULL || !ok) {
		if (m != NULL)
			CHECK(vibefs_unmount(m) == 0);
		timg_close(&ti);
		return;
	}
	a = m->mnt_alloc;
	for (r = 0; r < nreg; r++)
		sum += fr[r];
	CHECK(stats(m).as_free_blocks == sum);

	d = fr[1] - fr[0];
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 0), d, d, META, &cut,
	    &got) == 0 && vibefs_baddr_region(cut) == 1 && got == d);
	/* Regions 0 and 1 now both have fr[0] free; region 0 wins. */
	CHECK(vibefs_alloc_blocks(a, 0, 1, 1, META, &x, &got) == 0 &&
	    vibefs_baddr_region(x) == 0);

	vibefs_alloc_free(a, x, 1, META);
	vibefs_alloc_free(a, cut, d, META);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) == 0);
	timg_close(&ti);
}

/*
 * A new chunk needs its 8 blocks in a row: with fewer free, an inode
 * near one of the region goes to another region.
 */
static void
test_group_need(void)
{
	struct vibefs_mount *m;
	struct vibefs_alloc *a;
	vibefs_baddr_t fill;
	vibefs_ino_t ino[66];
	uint32_t got, size, i;
	uint64_t gen;

	timg_make(&ti, "alloc-gneed", 1, 600 * TI_MIB, 0);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	a = m->mnt_alloc;
	size = vibefs_fs_region_size(m->mnt_fs, 1);
	CHECK(size == m->mnt_fs->fs_full);
	/* A chunk of region 1, all taken: blocks 4-11. */
	CHECK(inode_new(m, 0, &ino[0], &gen) == 0 && reg(m, ino[0]) == 1);
	for (i = 1; i < 64; i++)
		CHECK(inode_new(m, ino[i - 1], &ino[i], &gen) == 0);
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 0), size, 1, META, &fill,
	    &got) == 0 && fill == vibefs_baddr(1, 12) && got == size - 12);

	/* 7 free: no chunk fits. */
	vibefs_alloc_free(a, vibefs_baddr(1, 100), 7, META);
	CHECK(stats(m).as_pending == 0);
	CHECK(inode_new(m, ino[0], &ino[64], &gen) == 0 &&
	    reg(m, ino[64]) != 1);

	/* 8 free: just enough, the chunk is made in region 1. */
	vibefs_alloc_free(a, vibefs_baddr(1, 107), 1, META);
	CHECK(stats(m).as_pending == 0);
	CHECK(inode_new(m, ino[0], &ino[65], &gen) == 0 &&
	    reg(m, ino[65]) == 1);

	for (i = 0; i < 66; i++)
		CHECK(vibefs_alloc_free_inode(a, ino[i]) == 0);
	vibefs_alloc_free(a, vibefs_baddr(1, 12), 88, META);
	vibefs_alloc_free(a, vibefs_baddr(1, 108), size - 108, META);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) == 0);
	timg_close(&ti);
}

/*
 * Near an inode: its chunk, when that has room; when it is full, the
 * chunk the cursor of the region names.
 */
static void
test_inode_near(void)
{
	struct vibefs_mount *m;
	struct vibefs_alloc *a;
	vibefs_ino_t ino[65], x, y;
	uint64_t gen;
	uint32_t i;

	timg_make(&ti, "alloc-near", 1, 600 * TI_MIB, 0);
	CHECK(mnt(0, 8, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	a = m->mnt_alloc;

	/* Chunk A filled, then chunk B with one inode taken. */
	CHECK(inode_new(m, 0, &ino[0], &gen) == 0);
	for (i = 1; i < 65; i++)
		CHECK(inode_new(m, ino[i - 1], &ino[i], &gen) == 0);
	CHECK(reg(m, ino[64]) == reg(m, ino[0]) && ino[64] % 64 == 0 &&
	    ino[64] / 64 != ino[0] / 64);

	/* One inode of A freed: the cursor names A. */
	CHECK(vibefs_alloc_free_inode(a, ino[0]) == 0);
	CHECK(inode_new(m, ino[64], &x, &gen) == 0 && x / 64 == ino[64] / 64);
	CHECK(vibefs_alloc_free_inode(a, ino[1]) == 0);
	CHECK(inode_new(m, ino[2], &y, &gen) == 0 && y / 64 == ino[2] / 64);
	CHECK(vibefs_alloc_free_inode(a, x) == 0);
	CHECK(vibefs_alloc_free_inode(a, y) == 0);

	for (i = 2; i < 65; i++)
		CHECK(vibefs_alloc_free_inode(a, ino[i]) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) == 0);
	timg_close(&ti);
}

/*
 * The map grows past one block and keeps its blocks; the chunks that
 * empty give theirs back.
 */
static void
test_map_grow(void)
{
	enum { N = 9000 };
	static vibefs_ino_t ino[N];
	struct vibefs_mount *m;
	struct vibefs_alloc_stats s0;
	uint64_t gen;
	unsigned i;

	timg_make(&ti, "alloc-mapgrow", 1, 600 * TI_MIB, 0);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	s0 = stats(m);
	CHECK(m->mnt_fs->fs_imap.im_nblocks == 1);
	for (i = 0; i < N; i++)
		if (inode_new(m, i != 0 ? ino[i - 1] : 0, &ino[i], &gen) != 0)
			break;
	CHECK(i == N && m->mnt_fs->fs_imap.im_nblocks == 2);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	CHECK(m->mnt_fs->fs_imap.im_nblocks == 2);
	for (i = 0; i < N; i++)
		CHECK(vibefs_alloc_free_inode(m->mnt_alloc, ino[i]) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(stats(m).as_free_inodes == s0.as_free_inodes &&
	    stats(m).as_free_blocks == s0.as_free_blocks - 2);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) == 0);
	timg_close(&ti);
}

/*
 * The same through the nodes of the index: with 2 entries for map blocks
 * and nodes of 3, map blocks 2-4 hang from one level, 5-13 from two and
 * the next ones from three.
 */
static void
test_map_tree(void)
{
	enum { N = 126000 };
	static vibefs_ino_t ino[N];
	struct vibefs_mount *m;
	uint64_t gen;
	unsigned i;

	vibefs_imap_test_direct = 2;
	vibefs_imap_test_fan = 3;
	timg_make(&ti, "alloc-maptree", 1, 600 * TI_MIB, 0);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m != NULL) {
		for (i = 0; i < N; i++)
			if (inode_new(m, i != 0 ? ino[i - 1] : 0, &ino[i],
			    &gen) != 0)
				break;
		CHECK(i == N && m->mnt_fs->fs_imap.im_nblocks == 16);
		CHECK(vibefs_unmount(m) == 0);
		CHECK(mnt(0, 0, 0, &m) == 0);
	}
	if (m != NULL) {
		CHECK(m->mnt_fs->fs_imap.im_nblocks == 16);
		for (i = 0; i < N; i++)
			if (t_ino_addr(m->mnt_fs, ino[i]) == 0 ||
			    vibefs_alloc_free_inode(m->mnt_alloc, ino[i]) != 0)
				break;
		CHECK(i == N);
		CHECK(vibefs_unmount(m) == 0);
		CHECK(fs_problems(0) == 0);
	}
	timg_close(&ti);
	vibefs_imap_test_direct = 0;
	vibefs_imap_test_fan = 0;
}

/*
 * R32: an entry of the region map that cannot be right, sealed with a good
 * checksum as who made the image would, is refused at open.
 */
static void
test_hostile_rmap(void)
{
	static const struct {
		unsigned entry;
		uint32_t dev, size;
		uint64_t pos;
		unsigned state, field;
	} bad[] = {
		{ 1, 0, UINT32_MAX, 0, 0, 1 },	/* larger than a region */
		{ 1, 0, 3, 0, 0, 1 },		/* no room for its bitmap */
		{ 1, 7, 0, 0, 0, 0 },		/* no such disk */
		{ 1, 0, 0, UINT64_MAX - 100, 0, 2 },	/* wraps */
		{ 1, 0, 0, 8, 0, 2 },		/* over the label */
		{ 1, 0, 0, 1u << 20, 0, 2 },	/* past the disk */
		{ 1, 0, 0, 256, 0, 2 },		/* over region 0 */
		{ 1, 0, 0, 0, 9, 3 },		/* no such state */
		{ 0, 0, 0, 512, 0, 2 },		/* region 0 elsewhere */
		{ 0, 0, 0, 0, VIBEFS_REGION_RETIRED, 3 },
	};
	struct vibefs_sysfile_block sf, orig;
	struct vibefs_rmap_entry *e;
	struct vibefs_inode in;
	struct vibefs_fs *fs;
	vibefs_baddr_t at = 0;
	uint32_t seed = 0;
	unsigned i;
	int chk;

	timg_make(&ti, "alloc-hostile", 1, 600 * TI_MIB, 0);
	fs = fs_open();
	CHECK(fs != NULL);
	if (fs == NULL)
		return;
	seed = fs->fs_seed;
	CHECK(vibefs_fs_read_inode(fs, VIBEFS_SINO_RMAP, &in, &chk) == 0 &&
	    vibefs_fs_bmap(fs, &in, 0, &at, NULL) == 0 &&
	    vibefs_fs_read(fs, at, &orig) == 0 && fs->fs_nregions >= 2);
	vibefs_fs_close(fs);
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		memcpy(&sf, &orig, sizeof(sf));
		e = &sf.sf_u.rmap[bad[i].entry];
		if (bad[i].field == 0)
			vibefs_le32_set(&e->rm_dev, bad[i].dev);
		else if (bad[i].field == 1)
			vibefs_le32_set(&e->rm_size, bad[i].size);
		else if (bad[i].field == 2)
			vibefs_le64_set(&e->rm_pos, bad[i].pos);
		else
			e->rm_state = (uint8_t)bad[i].state;
		vibefs_hdr_seal(&sf, seed);
		fs = fs_open();
		CHECK(fs != NULL);
		if (fs == NULL)
			return;
		CHECK(vibefs_fs_write(fs, at, &sf) == 0 &&
		    vibefs_fs_flush(fs) == 0);
		vibefs_fs_close(fs);
		fs = fs_open();
		CHECK(fs == NULL);
		if (fs != NULL) {
			fprintf(stderr, "hostile entry %u accepted\n", i);
			vibefs_fs_close(fs);
		}
		/* The good map back, written through the disk. */
		timg_close(&ti);
		timg_make(&ti, "alloc-hostile", 1, 600 * TI_MIB, 0);
		fs = fs_open();
		CHECK(fs != NULL);
		if (fs == NULL)
			return;
		seed = fs->fs_seed;
		CHECK(vibefs_fs_read(fs, at, &orig) == 0);
		vibefs_fs_close(fs);
	}
	timg_close(&ti);
}

/* The pair of the first index node, with 2 direct entries and nodes of 3. */
static void
first_node(vibefs_baddr_t pair[2])
{
	struct vibefs_fs *fs = fs_open();
	struct vibefs_sysfile_block sf;
	struct vibefs_inode in;
	vibefs_baddr_t at = 0;
	int chk;

	pair[0] = pair[1] = 0;
	CHECK(fs != NULL);
	if (fs == NULL)
		return;
	CHECK(vibefs_fs_read_inode(fs, VIBEFS_SINO_IMAP, &in, &chk) == 0 &&
	    vibefs_fs_bmap(fs, &in, 0, &at, NULL) == 0 &&
	    vibefs_fs_read(fs, at, &sf) == 0);
	pair[0] = vibefs_le64_get(&sf.sf_u.imap[2].ix_a);
	pair[1] = vibefs_le64_get(&sf.sf_u.imap[2].ix_b);
	vibefs_fs_close(fs);
}

static void
quiet_report(void *arg, const char *line)
{
	(void)arg;
	(void)line;
}

/* vibefs_fsck with repairs; 0 when the file system is consistent after. */
static int
repair_copies(void)
{
	struct vibefs_fsck_args a;
	struct vibefs_fsck_result r;
	char msg[256];

	memset(&a, 0, sizeof(a));
	a.fa_report = quiet_report;
	return vibefs_fsck(ti.dev, (unsigned)ti.n, &a, &r, msg, sizeof(msg));
}

/*
 * A node of the index bad in both copies: not mounted for writing, but
 * read-only what comes before it is there, and the checker says so. A bad
 * copy of a map block is rewritten from the good one by a repair.
 */
static void
test_map_damage(void)
{
	enum { N = 20000 };
	static vibefs_ino_t ino[N];
	struct vibefs_mount *m;
	struct vibefs_fs *fs;
	vibefs_baddr_t node[2], a = 0;
	uint64_t gen;
	unsigned i;

	vibefs_imap_test_direct = 2;
	vibefs_imap_test_fan = 3;
	timg_make(&ti, "alloc-mapdmg", 1, 600 * TI_MIB, 0);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m != NULL) {
		for (i = 0; i < N; i++)
			if (inode_new(m, i != 0 ? ino[i - 1] : 0, &ino[i],
			    &gen) != 0)
				break;
		CHECK(i == N && m->mnt_fs->fs_imap.im_nblocks == 3);
		for (i = 0; i < N; i++)
			if (vibefs_alloc_free_inode(m->mnt_alloc, ino[i]) != 0)
				break;
		CHECK(vibefs_unmount(m) == 0);
	}
	first_node(node);
	CHECK(node[0] != 0 && node[1] != 0);
	damage_block(node[0], 300);
	damage_block(node[1], 300);
	m = NULL;
	CHECK(mnt(0, 0, 0, &m) != 0 && m == NULL);
	if (m != NULL)
		vibefs_mount_drop(m);
	CHECK(mnt(VIBEFS_MNT_RDONLY, 0, 0, &m) == 0);
	if (m != NULL)
		CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) > 0);
	damage_block(node[0], 300);
	damage_block(node[1], 300);
	CHECK(fs_problems(0) == 0);

	/* One copy of a node, then of a map block: the repair rewrites it. */
	damage_block(node[1], 300);
	CHECK(fs_problems(0) == 1);
	CHECK(repair_copies() == 0);
	CHECK(fs_problems(0) == 0);
	fs = fs_open();
	CHECK(fs != NULL);
	if (fs != NULL) {
		a = fs->fs_imap_loc[0].il_a;
		vibefs_fs_close(fs);
	}
	damage_block(a, 300);
	CHECK(fs_problems(0) == 1);
	CHECK(repair_copies() == 0);
	CHECK(fs_problems(0) == 0);
	timg_close(&ti);
	vibefs_imap_test_direct = 0;
	vibefs_imap_test_fan = 0;
}

/*
 * A region being drained takes nothing new, but what is deleted there is
 * given back: a disk is removed with the file system in use.
 */
static void
test_drain_free(void)
{
	struct vibefs_mount *m;
	struct vibefs_alloc *a;
	struct vibefs_alloc_stats s0;
	vibefs_baddr_t x = 0, y = 0;
	vibefs_ino_t ino[2];
	uint64_t gen;
	uint32_t got, r;

	timg_make(&ti, "alloc-drain", 1, 600 * TI_MIB, 0);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	a = m->mnt_alloc;
	CHECK(vibefs_mount_sync(m) == 0);
	s0 = stats(m);
	CHECK(inode_new(m, 0, &ino[0], &gen) == 0);
	r = reg(m, ino[0]);
	CHECK(inode_new(m, ino[0], &ino[1], &gen) == 0);
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(r, 1000), 8, 8, META, &x,
	    &got) == 0 && vibefs_baddr_region(x) == r);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(vibefs_alloc_region_state(a, r, VIBEFS_REGION_DRAINING) == 0);
	CHECK(vibefs_alloc_blocks(a, x, 1, 1, META, &y, &got) == 0 &&
	    vibefs_baddr_region(y) != r);
	vibefs_alloc_free(a, y, 1, META);
	vibefs_alloc_free(a, x, 8, META);
	CHECK(vibefs_alloc_free_inode(a, ino[1]) == 0);
	CHECK(vibefs_alloc_free_inode(a, ino[0]) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(vibefs_alloc_region_empty(a, r, 0));
	CHECK(vibefs_alloc_region_state(a, r, VIBEFS_REGION_ACTIVE) == 0);
	CHECK(stats(m).as_free_blocks == s0.as_free_blocks &&
	    stats(m).as_free_inodes == s0.as_free_inodes);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) == 0);
	timg_close(&ti);
}

/*
 * A refused generation and an inode block that cannot be read leave the
 * map as it was.
 */
static void
test_map_undo(void)
{
	struct vibefs_mount *m;
	struct vibefs_alloc *a;
	struct vibefs_alloc_stats s0;
	struct vibefs_inode in;
	vibefs_ino_t ino[11];
	vibefs_baddr_t at;
	uint64_t gen, off;
	uint32_t i;

	timg_make(&ti, "alloc-mapundo", 1, 600 * TI_MIB, 0);
	CHECK(mnt(0, 8, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	a = m->mnt_alloc;
	for (i = 0; i < 8; i++)
		CHECK(inode_new(m, i != 0 ? ino[i - 1] : 0, &ino[i], &gen) ==
		    0);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	s0 = stats(m);

	/* The ninth needs a new ceiling, and the labels refuse it. */
	wdev_set_fail(ti.w[0], 1);
	CHECK(vibefs_alloc_inode(a, ino[7], &in) != 0);
	wdev_set_fail(ti.w[0], 0);
	CHECK(stats(m).as_damaged == 0 && stats(m).as_lost == 0);
	CHECK(stats(m).as_free_inodes == s0.as_free_inodes);
	for (i = 8; i < 11; i++)
		CHECK(inode_new(m, ino[i - 1], &ino[i], &gen) == 0 &&
		    ino[i] == ino[i - 1] + 1);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(vibefs_mount_sync(m) == 0);

	/* Its inode block cannot be read to be written free. */
	at = t_ino_addr(m->mnt_fs, ino[9]);
	off = blk_off(at);
	CHECK(off != 0);
	vibefs_cache_forget(m->mnt_cache, at);
	s0 = stats(m);
	wdev_set_read_fail(ti.w[0], 1, off, off + VIBEFS_META_SIZE);
	CHECK(vibefs_alloc_free_inode(a, ino[9]) != 0);
	wdev_set_read_fail(ti.w[0], 0, 0, 0);
	CHECK(stats(m).as_damaged == 0 && stats(m).as_lost == 0);
	CHECK(stats(m).as_free_inodes == s0.as_free_inodes);
	for (i = 0; i < 11; i++)
		CHECK(vibefs_alloc_free_inode(a, ino[i]) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) == 0);
	timg_close(&ti);
}

/*
 * One bad copy of a map block is served by the other; with both bad the
 * file system is not mounted for writing.
 */
static void
test_map_bad(void)
{
	struct vibefs_mount *m;
	struct vibefs_fs *fs;
	vibefs_baddr_t a = 0, b = 0;
	vibefs_ino_t ino;
	uint64_t gen;

	timg_make(&ti, "alloc-mapbad", 1, 600 * TI_MIB, 0);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	CHECK(inode_new(m, 0, &ino, &gen) == 0);
	CHECK(vibefs_unmount(m) == 0);
	fs = fs_open();
	CHECK(fs != NULL);
	if (fs != NULL) {
		a = fs->fs_imap_loc[0].il_a;
		b = fs->fs_imap_loc[0].il_b;
		vibefs_fs_close(fs);
	}
	damage_block(a, 300);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m != NULL)
		CHECK(vibefs_unmount(m) == 0);
	damage_block(b, 300);
	m = NULL;
	CHECK(mnt(0, 0, 0, &m) != 0 && m == NULL);
	if (m != NULL)
		vibefs_mount_drop(m);
	damage_block(b, 300);
	damage_block(a, 300);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m != NULL) {
		CHECK(vibefs_alloc_free_inode(m->mnt_alloc, ino) == 0);
		CHECK(vibefs_unmount(m) == 0);
	}
	CHECK(fs_problems(0) == 0);
	timg_close(&ti);
}

/*
 * A release across two bitmap blocks whose second block cannot be read:
 * the bits already cleared in the first are put back, the run stays
 * pending, and once the block reads again the whole run is freed.
 */
static void
test_bits_undo(void)
{
	struct vibefs_mount *m;
	struct vibefs_alloc *a;
	struct vibefs_alloc_stats s0;
	vibefs_baddr_t x, bm1 = vibefs_baddr(1, 2);	/* bitmap block 1 */
	uint32_t got, b = VIBEFS_BITMAP_BITS;

	timg_make(&ti, "alloc-undo", 1, 600 * TI_MIB, 0);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	a = m->mnt_alloc;
	CHECK(vibefs_fs_region_size(m->mnt_fs, 1) > 2 * b);
	s0 = stats(m);

	/* 6 blocks in bitmap block 0, 6 in bitmap block 1. */
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, b - 6), 12, 12, META,
	    &x, &got) == 0 && x == vibefs_baddr(1, b - 6) && got == 12);
	CHECK(vibefs_mount_sync(m) == 0);
	vibefs_alloc_free(a, x, 12, META);
	CHECK(stats(m).as_pending == 12);

	/* Bitmap block 1 no longer checks and is not cached. */
	damage_block(bm1, 300);
	vibefs_cache_forget(m->mnt_cache, bm1);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(stats(m).as_pending == 12);
	CHECK(stats(m).as_free_blocks == s0.as_free_blocks - 12);

	/* Repaired (the same flip again): the retry frees all 12. */
	damage_block(bm1, 300);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(stats(m).as_pending == 0);
	CHECK(stats(m).as_free_blocks == s0.as_free_blocks);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) == 0);
	timg_close(&ti);
}

/*
 * A region that cannot be read (an I/O error each time) does not stop
 * allocation: the next region is used. Once it reads again, it is used.
 */
static void
test_region_eio(void)
{
	struct vibefs_mount *m;
	struct vibefs_alloc *a;
	struct vibefs_inode in;
	vibefs_baddr_t x = 0, y = 0;
	uint64_t off;
	uint32_t got, fr[MAXREG], nreg;

	timg_make(&ti, "alloc-regeio", 1, 600 * TI_MIB, 0);
	headers_free(fr, &nreg);
	CHECK(most_free(fr, nreg, UINT32_MAX) == 1);
	off = blk_off(vibefs_baddr(1, 0));
	CHECK(off != 0);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	a = m->mnt_alloc;
	/* The header of region 1, the region with the most room, unreadable. */
	vibefs_cache_forget(m->mnt_cache, vibefs_baddr(1, 0));
	wdev_set_read_fail(ti.w[0], 1, off, off + VIBEFS_META_SIZE);
	CHECK(vibefs_alloc_blocks(a, 0, 4, 4, META, &x, &got) == 0 &&
	    vibefs_baddr_region(x) != 1 && got == 4);
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 1000), 4, 4, META, &y,
	    &got) == 0 && vibefs_baddr_region(y) != 1);
	CHECK(vibefs_alloc_inode(a, 0, &in) == 0 &&
	    reg(m, vibefs_le64_get(&in.i_ino)) != 1);
	wdev_set_read_fail(ti.w[0], 0, 0, 0);

	/* It reads again: not damaged, it is used. */
	vibefs_alloc_free(a, y, 4, META);
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 1000), 4, 4, META, &y,
	    &got) == 0 && y == vibefs_baddr(1, 1000));
	vibefs_alloc_free(a, x, 4, META);
	vibefs_alloc_free(a, y, 4, META);
	CHECK(vibefs_alloc_free_inode(a, vibefs_le64_get(&in.i_ino)) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) == 0);
	timg_close(&ti);
}

/*
 * After a crash the free summary is made from the region headers; a
 * header that cannot be read for now leaves its region out until the
 * next sync reads it, not for the whole mount.
 */
static void
test_header_eio(void)
{
	struct vibefs_mount *m;
	struct vibefs_alloc_stats s0;
	uint64_t off;

	timg_make(&ti, "alloc-hdreio", 1, 600 * TI_MIB, 0);
	off = blk_off(vibefs_baddr(1, 0));
	CHECK(off != 0);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	s0 = stats(m);
	vibefs_mount_drop(m);		/* a crash */
	wdev_set_read_fail(ti.w[0], 1, off, off + VIBEFS_META_SIZE);
	CHECK(mnt(VIBEFS_MNT_FORCE, 0, 0, &m) == 0);
	wdev_set_read_fail(ti.w[0], 0, 0, 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	CHECK(stats(m).as_free_blocks < s0.as_free_blocks);
	/* The sync reads the header: the region counts again. */
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(stats(m).as_free_blocks == s0.as_free_blocks);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) == 0);
	timg_close(&ti);
}

/*
 * A file system with one region, whose header cannot be read when it is
 * mounted after a crash: once it reads, the region is used, with no goal
 * and without waiting for a sync.
 */
static void
test_one_region(void)
{
	struct vibefs_mount *m;
	vibefs_baddr_t x;
	uint64_t off;
	uint32_t got;

	timg_make(&ti, "alloc-onereg", 1, 100 * TI_MIB, 0);
	off = blk_off(vibefs_baddr(0, 0));
	CHECK(off != 0);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	vibefs_mount_drop(m);
	wdev_set_read_fail(ti.w[0], 1, off, off + VIBEFS_META_SIZE);
	CHECK(mnt(VIBEFS_MNT_FORCE, 0, 0, &m) == 0);
	wdev_set_read_fail(ti.w[0], 0, 0, 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	CHECK(vibefs_alloc_blocks(m->mnt_alloc, 0, 4, 4, META, &x, &got) == 0
	    && got == 4);
	vibefs_alloc_free(m->mnt_alloc, x, 4, META);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) == 0);
	timg_close(&ti);
}

/*
 * The goal region has only runs shorter than the least asked for: it
 * does not give one, another region does.
 */
static void
test_short_run(void)
{
	struct vibefs_mount *m;
	struct vibefs_alloc *a;
	vibefs_baddr_t x = 0, y = 0;
	uint32_t fr[MAXREG], nreg, got;

	timg_make(&ti, "alloc-short", 1, 600 * TI_MIB, 0);
	headers_free(fr, &nreg);
	CHECK(most_free(fr, nreg, UINT32_MAX) == 1);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	a = m->mnt_alloc;
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 0), fr[1] - 3, fr[1] - 3,
	    META, &x, &got) == 0 && vibefs_baddr_region(x) == 1 &&
	    got == fr[1] - 3);
	CHECK(vibefs_alloc_blocks(a, vibefs_baddr(1, 0), 8, 4, META, &y,
	    &got) == 0 && got >= 4 && got <= 8 && vibefs_baddr_region(y) != 1);
	vibefs_alloc_free(a, y, got, META);
	vibefs_alloc_free(a, x, fr[1] - 3, META);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) == 0);
	timg_close(&ti);
}

/* The generation counter does not wrap at 32 bits (R16). */
static void
set_gen_high(struct vibefs_sb *sb)
{
	vibefs_le64_set(&sb->sb_inode_gen, 0xfffffffeull);
}

static void
test_gen64(void)
{
	struct vibefs_mount *m;
	vibefs_ino_t ino[4];
	uint64_t gen, want = 0xfffffffeull;
	unsigned i;

	timg_make(&ti, "alloc-gen64", 1, 600 * TI_MIB, 0);
	timg_edit_labels(&ti, set_gen_high);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	for (i = 0; i < 4; i++) {
		CHECK(inode_new(m, 0, &ino[i], &gen) == 0 && gen == want + i);
	}
	CHECK(gen == 0x100000001ull);
	CHECK(stats(m).as_gen_next == 0x100000002ull);
	for (i = 0; i < 4; i++)
		CHECK(vibefs_alloc_free_inode(m->mnt_alloc, ino[i]) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(label_gen() == 0x100000002ull);
	CHECK(fs_problems(0) == 0);
	timg_close(&ti);
}

/*
 * A free summary block with a good checksum but a field the checker
 * refuses (entries per block) is made again whole.
 */
static void
test_sumfields(void)
{
	struct vibefs_mount *m;
	struct vibefs_hdr_sysfile *hs;
	vibefs_baddr_t sb, x;
	uint8_t *buf = malloc(VIBEFS_META_SIZE);
	uint32_t got;

	timg_make(&ti, "alloc-sumfld", 1, 600 * TI_MIB, 0);
	sb = summary_block(0);
	CHECK(sb != 0 && buf != NULL);
	CHECK(mnt(0, 0, 0, &m) == 0);
	if (m == NULL || buf == NULL) {
		if (m != NULL)
			CHECK(vibefs_unmount(m) == 0);
		free(buf);
		timg_close(&ti);
		return;
	}
	CHECK(vibefs_cache_read(m->mnt_cache, sb, VIBEFS_MAGIC_SYSFILE,
	    buf) == 0);
	hs = (struct vibefs_hdr_sysfile *)((struct vibefs_sysfile_block *)
	    (void *)buf)->sf_hdr.h_specific;
	vibefs_le16_set(&hs->hs_perblock, 7);
	CHECK(vibefs_cache_write(m->mnt_cache, sb, buf) == 0);
	/* An allocation makes the summary dirty. */
	CHECK(vibefs_alloc_blocks(m->mnt_alloc, vibefs_baddr(1, 100), 1, 1,
	    META, &x, &got) == 0);
	vibefs_alloc_free(m->mnt_alloc, x, 1, META);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems(0) == 0);
	free(buf);
	timg_close(&ti);
}

int
main(void)
{
	/* These tests count blocks and writes of an unjournaled file system, or
	 * need a dirty one to be refused: test_journal covers the journal. */
	ti_journal_blocks = 0;
	test_deferred();
	test_sync_partial();
	test_load_eio();
	test_hdr_retry();
	test_data();
	test_wrap();
	test_bmfull();
	test_regions();
	test_tie();
	test_group_need();
	test_enospc();
	test_inodes();
	test_inode_near();
	test_map_grow();
	test_map_tree();
	test_drain_free();
	test_map_damage();
	test_hostile_rmap();
	test_map_undo();
	test_map_bad();
	test_crash();
	test_bits_undo();
	test_region_eio();
	test_header_eio();
	test_one_region();
	test_short_run();
	test_gen64();
	test_sumfields();
	test_model();
	test_threads();
	return TEST_DONE("test_alloc");
}
