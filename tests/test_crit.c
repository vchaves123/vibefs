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
 * The second copy of the critical metadata of region 0 (R31,
 * vibefs_crit.h), on images of one region, of several regions on one
 * disk, and of two and three disks, with data blocks of 4 and 64 KiB:
 *
 *  - where mkfs puts the copy, and that it is accounted for;
 *  - one copy damaged (flipped byte, zeroed, unreadable), every
 *    critical block and each of its copies: reading, vibefs_check, a
 *    read-only mount that writes nothing, a read-write mount that
 *    rewrites the bad copy;
 *  - both copies damaged;
 *  - the inode block judged inode by inode;
 *  - the rules of reading (greater version wins, the original on a tie),
 *    and a copy with a right checksum that is not the block it should be
 *    (another file, owner, place, file system or inode) refused;
 *  - a stop between the two writes, at every point of the write;
 *  - the order of writes and flushes across disks;
 *  - the copies kept equal by a real workload, also across a crash;
 *  - a disk missing: the one of region 0, the one of the copy;
 *  - a superblock that places the copy wrongly, or points to system
 *    inodes that cannot be right; system inodes malformed with a right
 *    checksum (every condition of the decoding on its own);
 *  - a block with one copy unreadable and the other bad, and the errno
 *    when neither can be read;
 *  - the bounds of the disk-level access;
 *  - system files in several extents (a description made by hand);
 *  - the size at which mkfs refuses for lack of room for the copy, to
 *    the block.
 */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vibefs_dmap.h"
#include "vibefs_check.h"
#include "vibefs_crit.h"
#include "vibefs_dir.h"
#include "vibefs_fsread.h"
#include "vibefs_imap.h"
#include "vibefs_inode.h"
#include "vibefs_meta.h"
#include "vibefs_mount.h"

#include "vibefs_test.h"
#include "vibefs_testimg.h"

/* The device table is made at its largest. */
#define NDEVS_BLOCKS	((VIBEFS_MEMBERS_MAX + VIBEFS_DEVS_PER_BLOCK - 1) / \
			    VIBEFS_DEVS_PER_BLOCK)

#define MIB		(1ull << 20)
#define BS		4096u
#define MS		1000000ull

static const uint8_t host[16] = { 0xa1, 0xa2, 0xa3, 0xa4, 5, 6, 7, 8,
    9, 10, 11, 12, 13, 14, 15, 16 };

struct cfg {
	const char	*name;
	int		n;		/* disks */
	uint64_t	size;		/* bytes of each */
	unsigned	dshift;		/* log2 of the data block */
	uint32_t	nregions;	/* expected */
};

static const struct cfg cfgs[] = {
	{ "1 disk, 1 region", 1, 200 * MIB, 12, 1 },
	{ "1 disk, 1 region, 64 KiB data blocks", 1, 200 * MIB, 16, 1 },
	{ "1 disk, 3 regions", 1, 600 * MIB, 12, 3 },
	{ "2 disks", 2, 300 * MIB, 12, 4 },
	{ "3 disks, 64 KiB data blocks", 3, 200 * MIB, 16, 3 },
};
#define NCFG	(sizeof(cfgs) / sizeof(cfgs[0]))

static struct timg ti;
static char msg[256];
static char probs[16384];

static void
report(void *arg, const char *problem)
{
	unsigned *n = arg;
	size_t l = strlen(probs), p = strlen(problem);

	if (l + p + 2 < sizeof(probs)) {
		memcpy(probs + l, problem, p);
		probs[l + p] = '\n';
		probs[l + p + 1] = '\0';
	}
	(*n)++;
}

static int
said(const char *what)
{
	return strstr(probs, what) != NULL;
}

/* Problems vibefs_check finds on the disks, in probs; -1 if it cannot run. */
static int
fs_problems(void)
{
	struct vibefs_fs *fs;
	unsigned n = 0, np;
	int error;

	probs[0] = '\0';
	if (vibefs_fs_open(ti.dev, (unsigned)ti.n, &fs, msg, sizeof(msg)) != 0)
		return -1;
	error = vibefs_check(fs, report, &n, &np);
	vibefs_fs_close(fs);
	return error != 0 ? -1 : (int)n;
}

static int
open_fs(struct vibefs_fs **fsp)
{
	return vibefs_fs_open(ti.dev, (unsigned)ti.n, fsp, msg, sizeof(msg));
}

static int
mount_cycle(int flags)
{
	struct vibefs_mount_args a;
	struct vibefs_mount *m;
	int error;

	vibefs_mount_defaults(&a);
	a.ma_flags = flags;
	a.ma_writeback_ns = 3600000 * MS;
	a.ma_host_id = host;
	a.ma_host_name = "host-a";
	error = vibefs_mount(ti.dev, (unsigned)ti.n, &a, &m, msg, sizeof(msg));
	if (error != 0)
		return error;
	return vibefs_unmount(m);
}

static unsigned
all_writes(void)
{
	unsigned n = 0;
	int i;

	for (i = 0; i < ti.n; i++)
		n += wdev_writes(ti.w[i]);
	return n;
}

/* Where copy c (0 the original, 1 the second) of critical block i is. */
static void
loc(struct vibefs_fs *fs, uint32_t i, int c, uint32_t *d, uint64_t *off)
{
	struct vibefs_crit_blk cb;
	uint64_t pos;
	uint32_t r;

	CHECK(vibefs_crit_get(fs, i, &cb) == 0);
	if (c == 0) {
		r = vibefs_baddr_region(cb.cb_addr);
		*d = vibefs_le32_get(&fs->fs_rmap[r].rm_dev);
		pos = vibefs_le64_get(&fs->fs_rmap[r].rm_pos) +
		    vibefs_baddr_block(cb.cb_addr);
	} else {
		*d = fs->fs_crit.cr_dev;
		pos = fs->fs_crit.cr_pos + cb.cb_mirror;
	}
	*off = fs->fs_disks[*d].fd_part_off + pos * BS;
}

static void
raw_read(uint32_t d, uint64_t off, void *buf)
{
	CHECK(vibefs_dev_read(ti.dev[d], off, buf, BS) == 0);
}

static void
raw_write(uint32_t d, uint64_t off, const void *buf)
{
	CHECK(vibefs_dev_write(ti.dev[d], off, buf, BS) == 0);
	CHECK(vibefs_dev_flush(ti.dev[d]) == 0);
}

/* Both copies of block i, raw. */
static void
raw_both(struct vibefs_fs *fs, uint32_t i, uint8_t *c0, uint8_t *c1)
{
	uint32_t d;
	uint64_t off;

	loc(fs, i, 0, &d, &off);
	raw_read(d, off, c0);
	loc(fs, i, 1, &d, &off);
	raw_read(d, off, c1);
}

enum { DM_FLIP, DM_ZERO, DM_IOERR, DM_NKINDS };

/*
 * Damages copy c of block i. unit: one inode of the block of inodes, or
 * -1 for all of it (the only choice for DM_IOERR and other blocks).
 */
static void
damage(struct vibefs_fs *fs, uint32_t i, int c, int kind, int unit)
{
	uint8_t b[BS];
	uint32_t d;
	uint64_t off;
	size_t lo = unit < 0 ? 0 : (size_t)unit * 512;
	size_t hi = unit < 0 ? BS : lo + 512;

	loc(fs, i, c, &d, &off);
	if (kind == DM_IOERR) {
		/* Several blocks of one disk may fail at once. */
		if (ti.w[d]->w_rfail)
			wdev_add_read_fail(ti.w[d], off, off + BS);
		else
			wdev_set_read_fail(ti.w[d], 1, off, off + BS);
		return;
	}
	/* In the inode block, aim at an inode that opening needs. */
	if (i == 0 && unit < 0 && kind == DM_FLIP)
		lo = VIBEFS_SINO_DEVS * 512;
	raw_read(d, off, b);
	if (kind == DM_FLIP)
		b[lo + 100] ^= 0xff;
	else
		memset(b + lo, 0, hi - lo);
	raw_write(d, off, b);
}

static void
clear_ioerr(void)
{
	int i;

	for (i = 0; i < ti.n; i++)
		wdev_set_read_fail(ti.w[i], 0, 0, 0);
}

/* Every critical block has two good identical copies. */
static void
all_ok(struct vibefs_fs *fs, const char *what)
{
	struct vibefs_crit_look *l = malloc(sizeof(*l));
	struct vibefs_crit_blk cb;
	uint32_t i;
	int bad = 0;

	CHECK(l != NULL);
	for (i = 0; i < vibefs_crit_count(fs); i++) {
		CHECK(vibefs_crit_get(fs, i, &cb) == 0);
		vibefs_crit_look(fs, &cb, l);
		if (vibefs_crit_state(l) != VIBEFS_CRIT_OK ||
		    memcmp(l->cl_raw[0], l->cl_raw[1], BS) != 0) {
			bad++;
			fprintf(stderr, "%s: block %u is %s\n", what, i,
			    vibefs_crit_state_str(vibefs_crit_state(l)));
		}
	}
	CHECK(bad == 0);
	free(l);
}

/* The state of block i, as vibefs_crit_look judges it. */
static int
state_of(struct vibefs_fs *fs, uint32_t i)
{
	struct vibefs_crit_look *l = malloc(sizeof(*l));
	struct vibefs_crit_blk cb;
	int s;

	CHECK(l != NULL);
	CHECK(vibefs_crit_get(fs, i, &cb) == 0);
	vibefs_crit_look(fs, &cb, l);
	s = vibefs_crit_state(l);
	free(l);
	return s;
}

static uint32_t
region_home(struct vibefs_fs *fs)
{
	uint32_t r;

	for (r = 0; r < fs->fs_nregions; r++) {
		uint64_t pos = vibefs_le64_get(&fs->fs_rmap[r].rm_pos);

		if (vibefs_le32_get(&fs->fs_rmap[r].rm_dev) ==
		    fs->fs_crit.cr_dev && fs->fs_crit.cr_pos >= pos &&
		    fs->fs_crit.cr_pos < pos + vibefs_le32_get(
		    &fs->fs_rmap[r].rm_size))
			return r;
	}
	return UINT32_MAX;
}

/*
 * Where mkfs puts the copy, and what it covers.
 */
static void
t_layout(const struct cfg *c)
{
	uint32_t ni;
	struct vibefs_fs *fs;
	struct vibefs_crit_blk cb;
	uint32_t home, i, nd;
	uint8_t c0[BS], c1[BS];

	CHECK(open_fs(&fs) == 0);
	CHECK(fs->fs_nregions == c->nregions);
	nd = NDEVS_BLOCKS;
	CHECK(vibefs_crit_count(fs) == 1 + nd + VIBEFS_IMAP_IDX_BLOCKS);
	CHECK(vibefs_le32_get(&fs->fs_sb.sb_crit_blocks) ==
	    1 + nd + VIBEFS_IMAP_IDX_BLOCKS);
	CHECK(vibefs_le32_get(&fs->fs_sb.sb_crit_dev) == (uint32_t)c->n - 1);
	CHECK(fs->fs_crit.cr_dev == (uint32_t)c->n - 1);

	home = region_home(fs);
	CHECK(home != UINT32_MAX);
	if (home != UINT32_MAX) {
		uint64_t pos = vibefs_le64_get(&fs->fs_rmap[home].rm_pos);
		uint32_t size = vibefs_le32_get(&fs->fs_rmap[home].rm_size);

		/*
		 * The last blocks of the last region of the last disk, before
		 * the copy of its map if that region is also its first one.
		 */
		CHECK(fs->fs_crit.cr_pos + vibefs_crit_count(fs) +
		    (pos == vibefs_dmap_first_pos(fs->fs_dpb) ?
		    vibefs_dmap_nblocks(&fs->fs_disks[fs->fs_crit.cr_dev].fd_sb) :
		    0) == pos + size);
		CHECK(home == fs->fs_nregions - 1);
	}
	if (c->n >= 2) {
		/* R31: another disk. */
		CHECK(fs->fs_crit.cr_dev != fs->fs_r0_dev);
		CHECK(home != 0);
	}
	if (c->n == 1 && c->nregions > 1)
		CHECK(home != 0);
	if (c->n == 1 && c->nregions == 1)
		CHECK(home == 0);

	/* What the area covers, in order. */
	CHECK(vibefs_crit_get(fs, 0, &cb) == 0);
	CHECK(cb.cb_kind == VIBEFS_CRIT_K_INODES);
	CHECK(cb.cb_addr == vibefs_le64_get(&fs->fs_sb.sb_inode_chunk0));
	for (i = 1; i < vibefs_crit_count(fs); i++) {
		CHECK(vibefs_crit_get(fs, i, &cb) == 0);
		CHECK(cb.cb_mirror == i);
		ni = VIBEFS_IMAP_IDX_BLOCKS;
		nd = vibefs_crit_count(fs) - 1 - ni;
		CHECK(cb.cb_kind == (i <= nd ? VIBEFS_CRIT_K_DEVS :
		    VIBEFS_CRIT_K_IMAP));
		CHECK(cb.cb_index == (i <= nd ? i - 1 : i - 1 - nd));
		CHECK(vibefs_baddr_region(cb.cb_addr) == 0);
	}
	CHECK(vibefs_crit_get(fs, vibefs_crit_count(fs), &cb) == EINVAL);
	for (i = 0; i < vibefs_crit_count(fs); i++) {
		raw_both(fs, i, c0, c1);
		CHECK(memcmp(c0, c1, BS) == 0);
	}
	all_ok(fs, "fresh");
	vibefs_fs_close(fs);

	/* Accounted for: the bitmap and the check agree. */
	CHECK(fs_problems() == 0);
}

static void
t_single(const struct cfg *c)
{
	static const char *const kinds[] = { "flip", "zero", "ioerr" };
	struct vibefs_fs *fs;
	uint32_t i, n;
	int cp, kind, unit;

	CHECK(open_fs(&fs) == 0);
	n = vibefs_crit_count(fs);
	vibefs_fs_close(fs);

	for (i = 0; i < n; i++) {
	for (cp = 0; cp < 2; cp++) {
	for (kind = 0; kind < DM_NKINDS; kind++) {
		struct vibefs_crit_blk cb;
		uint8_t exp[BS], got[BS], o0[BS], o1[BS];
		unsigned w0, np, expect;
		int units, state;

		CHECK(open_fs(&fs) == 0);
		CHECK(vibefs_crit_get(fs, i, &cb) == 0);
		raw_both(fs, i, o0, o1);
		memcpy(exp, o0, BS);
		/* Blocks of inodes: damage one inode, except zero: all. */
		unit = cb.cb_kind == VIBEFS_CRIT_K_INODES && kind == DM_FLIP ?
		    3 : -1;
		units = unit < 0 && cb.cb_kind == VIBEFS_CRIT_K_INODES ?
		    VIBEFS_CRIT_UNITS : 1;
		expect = (unsigned)units;
		damage(fs, i, cp, kind, unit);
		vibefs_fs_close(fs);

		/* Opens, reads the good copy, and says what is wrong. */
		CHECK(open_fs(&fs) == 0);
		CHECK(vibefs_fs_read(fs, cb.cb_addr, got) == 0);
		if (memcmp(got, exp, BS) != 0) {
			fprintf(stderr, "%s: block %u copy %d %s: wrong "
			    "bytes read\n", c->name, i, cp, kinds[kind]);
			CHECK(0);
		}
		state = state_of(fs, i);
		CHECK(state == (cp == 0 ? VIBEFS_CRIT_BAD0 :
		    VIBEFS_CRIT_BAD1));
		vibefs_fs_close(fs);
		np = (unsigned)fs_problems();
		if (np != expect) {
			fprintf(stderr, "%s: block %u copy %d %s: %u "
			    "problems, expected %u:\n%s", c->name, i, cp,
			    kinds[kind], np, expect, probs);
			CHECK(0);
		}
		CHECK(said(cp == 0 ? "the original is bad" :
		    "the second copy is bad"));
		CHECK(said("critical "));

		/* Read-only: nothing is written, nothing is repaired. */
		w0 = all_writes();
		CHECK(mount_cycle(VIBEFS_MNT_RDONLY) == 0);
		CHECK(all_writes() == w0);
		CHECK(open_fs(&fs) == 0);
		CHECK(state_of(fs, i) == (cp == 0 ? VIBEFS_CRIT_BAD0 :
		    VIBEFS_CRIT_BAD1));
		vibefs_fs_close(fs);

		/* Read-write: the bad copy is rewritten from the good one. */
		CHECK(mount_cycle(0) == 0);
		clear_ioerr();
		CHECK(open_fs(&fs) == 0);
		all_ok(fs, kinds[kind]);
		CHECK(vibefs_fs_read(fs, cb.cb_addr, got) == 0);
		/* Same version and bytes as before: nothing else changed. */
		CHECK(memcmp(got, exp, BS) == 0);
		vibefs_fs_close(fs);
		CHECK(fs_problems() == 0);
	}
	}
	}
}

/*
 * Both copies bad.
 */
static void
t_both(const struct cfg *c)
{
	struct vibefs_fs *fs;
	struct vibefs_crit_blk cb;
	uint32_t i, n;
	int error, kind, w0;
	uint8_t buf[BS];

	CHECK(open_fs(&fs) == 0);
	n = vibefs_crit_count(fs);
	vibefs_fs_close(fs);

	for (i = 0; i < n; i++) {
		for (kind = 0; kind < DM_NKINDS; kind++) {
			CHECK(open_fs(&fs) == 0);
			CHECK(vibefs_crit_get(fs, i, &cb) == 0);
			damage(fs, i, 0, kind, -1);
			damage(fs, i, 1, kind, -1);
			vibefs_fs_close(fs);

			error = open_fs(&fs);
			/* Index blocks past the last one used are not read. */
			if (cb.cb_kind == VIBEFS_CRIT_K_DEVS ||
			    (cb.cb_kind == VIBEFS_CRIT_K_IMAP &&
			    cb.cb_index > 0)) {
				/* Needed only by tools: opens. */
				CHECK(error == 0);
				if (error != 0)
					continue;
				CHECK(state_of(fs, i) == VIBEFS_CRIT_LOST ||
				    kind == DM_IOERR);
				error = vibefs_fs_read(fs, cb.cb_addr, buf);
				if (kind == DM_IOERR)
					CHECK(error == EIO);
				vibefs_fs_close(fs);
				if (kind != DM_IOERR) {
					CHECK(fs_problems() >= 1);
					CHECK(said("bad in both copies"));
				}
				/* Not mounted for writing without force. */
				w0 = (int)all_writes();
				error = mount_cycle(0);
				CHECK(error == EIO || (error != 0 &&
				    kind == DM_IOERR));
				CHECK(strstr(msg, "both copies") != NULL ||
				    kind == DM_IOERR);
				(void)w0;
				/* Read-only is fine; so is forcing. */
				CHECK(mount_cycle(VIBEFS_MNT_RDONLY) == 0);
				if (kind != DM_IOERR)
					CHECK(mount_cycle(VIBEFS_MNT_FORCE) ==
					    0);
				clear_ioerr();
			} else {
				/* Without them there is no way to the rest. */
				if (error == 0)
					fprintf(stderr, "%s: block %u kind %d "
					    "opened\n", c->name, i, kind);
				CHECK(error != 0);
				CHECK(msg[0] != '\0');
				if (error == 0)
					vibefs_fs_close(fs);
				CHECK(mount_cycle(VIBEFS_MNT_RDONLY) != 0);
				clear_ioerr();
			}
			/* Put it back: the other copies are untouched. */
			if (kind != DM_IOERR) {
				/* Rebuild: each test starts from a new image. */
			}
			timg_close(&ti);
			timg_make_ex(&ti, "crit", c->n, c->size, 0, c->dshift);
		}
	}
}

/*
 * The block of inodes is judged inode by inode.
 */
static void
t_units(const struct cfg *c)
{
	struct vibefs_fs *fs;
	struct vibefs_crit_look *l;
	struct vibefs_crit_blk cb;
	uint8_t o0[BS], o1[BS], got[BS], a[BS], b[BS], s0[BS], s1[BS];
	struct vibefs_inode *ia, *ib;
	uint32_t d0, d1;
	uint64_t off0, off1;
	unsigned u;
	int ok = 1;

	(void)c;
	l = malloc(sizeof(*l));
	CHECK(l != NULL);
	CHECK(open_fs(&fs) == 0);
	raw_both(fs, 0, o0, o1);

	/* Different inodes bad in each copy: nothing is lost. */
	damage(fs, 0, 0, DM_FLIP, 3);
	damage(fs, 0, 1, DM_ZERO, 5);
	vibefs_fs_close(fs);
	CHECK(open_fs(&fs) == 0);
	CHECK(vibefs_crit_get(fs, 0, &cb) == 0);
	vibefs_crit_look(fs, &cb, l);
	CHECK(vibefs_crit_state(l) == VIBEFS_CRIT_MIXED);
	for (u = 0; u < 8; u++)
		CHECK(l->cl_state[u] == (u == 3 ? VIBEFS_CRIT_BAD0 :
		    u == 5 ? VIBEFS_CRIT_BAD1 : VIBEFS_CRIT_OK));
	CHECK(vibefs_fs_read(fs, cb.cb_addr, got) == 0);
	CHECK(memcmp(got, o0, BS) == 0);
	vibefs_fs_close(fs);
	CHECK(fs_problems() == 2);
	CHECK(mount_cycle(0) == 0);
	CHECK(open_fs(&fs) == 0);
	all_ok(fs, "units");
	raw_both(fs, 0, a, b);
	CHECK(memcmp(a, o0, BS) == 0);
	vibefs_fs_close(fs);

	/*
	 * The original unreadable, the second copy bad in one inode: that
	 * inode is lost, the rest is good, and the repair writes nothing
	 * (it would have to invent the lost inode).
	 */
	CHECK(open_fs(&fs) == 0);
	damage(fs, 0, 1, DM_FLIP, 7);
	raw_both(fs, 0, s0, s1);
	damage(fs, 0, 0, DM_IOERR, -1);
	CHECK(vibefs_crit_get(fs, 0, &cb) == 0);
	vibefs_crit_look(fs, &cb, l);
	CHECK(vibefs_crit_state(l) == VIBEFS_CRIT_LOST);
	CHECK(l->cl_state[7] == VIBEFS_CRIT_LOST);
	CHECK(l->cl_state[3] == VIBEFS_CRIT_BAD0);
	{
		struct vibefs_crit_repair rp;

		CHECK(vibefs_crit_repair(fs, &rp) == 0);
		CHECK(rp.rp_lost == 1 && rp.rp_fixed == 0 &&
		    rp.rp_failed == 0);
		clear_ioerr();
		raw_both(fs, 0, a, b);
		CHECK(memcmp(a, s0, BS) == 0 && memcmp(b, s1, BS) == 0);
	}
	loc(fs, 0, 0, &d0, &off0);
	loc(fs, 0, 1, &d1, &off1);
	raw_write(d0, off0, o0);
	raw_write(d1, off1, o1);
	vibefs_fs_close(fs);

	/* Greater version wins, inode by inode; a tie goes to the original. */
	CHECK(open_fs(&fs) == 0);
	loc(fs, 0, 0, &d0, &off0);
	loc(fs, 0, 1, &d1, &off1);
	memcpy(a, o0, BS);
	memcpy(b, o0, BS);
	ia = (struct vibefs_inode *)(void *)a;
	ib = (struct vibefs_inode *)(void *)b;
	/* Slot 2: the second copy is newer. */
	vibefs_le64_set(&ib[2].i_version, vibefs_le64_get(&ib[2].i_version) +
	    1);
	vibefs_le32_set(&ib[2].i_uid, 77);
	vibefs_inode_seal(&ib[2], fs->fs_seed);
	/* Slot 6: the original is newer. */
	vibefs_le64_set(&ia[6].i_version, vibefs_le64_get(&ia[6].i_version) +
	    1);
	vibefs_le32_set(&ia[6].i_uid, 66);
	vibefs_inode_seal(&ia[6], fs->fs_seed);
	/* Slot 7: same version, different bytes: the original. */
	vibefs_le32_set(&ia[7].i_uid, 55);
	vibefs_inode_seal(&ia[7], fs->fs_seed);
	vibefs_le32_set(&ib[7].i_uid, 44);
	vibefs_inode_seal(&ib[7], fs->fs_seed);
	raw_write(d0, off0, a);
	raw_write(d1, off1, b);
	CHECK(vibefs_crit_get(fs, 0, &cb) == 0);
	CHECK(vibefs_fs_read(fs, cb.cb_addr, got) == 0);
	ok = vibefs_le32_get(&((struct vibefs_inode *)(void *)got)[2].i_uid) ==
	    77 &&
	    vibefs_le32_get(&((struct vibefs_inode *)(void *)got)[6].i_uid) ==
	    66 &&
	    vibefs_le32_get(&((struct vibefs_inode *)(void *)got)[7].i_uid) ==
	    55 &&
	    vibefs_le32_get(&((struct vibefs_inode *)(void *)got)[0].i_uid) ==
	    vibefs_le32_get(&((struct vibefs_inode *)(void *)o0)[0].i_uid);
	CHECK(ok);
	vibefs_crit_look(fs, &cb, l);
	CHECK(l->cl_state[2] == VIBEFS_CRIT_DIFF && l->cl_win[2] == 1);
	CHECK(l->cl_state[6] == VIBEFS_CRIT_DIFF && l->cl_win[6] == 0);
	CHECK(l->cl_state[7] == VIBEFS_CRIT_DIFF && l->cl_win[7] == 0);
	CHECK(vibefs_crit_state(l) == VIBEFS_CRIT_DIFF);
	vibefs_fs_close(fs);
	CHECK(fs_problems() >= 3);
	CHECK(said("both valid but differ"));

	/* The winners go to both copies. */
	CHECK(mount_cycle(0) == 0);
	CHECK(open_fs(&fs) == 0);
	all_ok(fs, "versions");
	raw_both(fs, 0, a, b);
	CHECK(memcmp(a, got, BS) == 0);
	vibefs_fs_close(fs);
	free(l);
}

/* Changes a block of the device table (an unused entry) and seals it. */
static void
modify(struct vibefs_fs *fs, uint8_t *blk, uint8_t tag)
{
	struct vibefs_sysfile_block *sf = (struct vibefs_sysfile_block *)
	    (void *)blk;

	vibefs_le64_set(&sf->sf_hdr.h_version,
	    vibefs_le64_get(&sf->sf_hdr.h_version) + 1);
	blk[4088] = tag;
	vibefs_hdr_seal(blk, fs->fs_seed);
}

/*
 * A stop between the writes of a block, and torn writes: at no point
 * are both copies bad, and what is read is the old or the new block.
 */
static void
t_crash(const struct cfg *c)
{
	struct vibefs_fs *fs;
	struct vibefs_crit_blk cb;
	uint8_t old[BS], nw[BS], got[BS], r0[BS], r1[BS];
	uint32_t d0, d1;
	uint64_t o0, o1;
	int error;

	(void)c;
	CHECK(open_fs(&fs) == 0);
	CHECK(vibefs_crit_get(fs, 1, &cb) == 0);	/* the device table */
	CHECK(vibefs_fs_read(fs, cb.cb_addr, old) == 0);
	memcpy(nw, old, BS);
	modify(fs, nw, 0x5a);
	loc(fs, 1, 0, &d0, &o0);
	loc(fs, 1, 1, &d1, &o1);

	/* Whole write: both copies, new. */
	CHECK(vibefs_fs_write(fs, cb.cb_addr, nw) == 0);
	raw_both(fs, 1, r0, r1);
	CHECK(memcmp(r0, nw, BS) == 0 && memcmp(r1, nw, BS) == 0);
	CHECK(state_of(fs, 1) == VIBEFS_CRIT_OK);
	raw_write(d0, o0, old);
	raw_write(d1, o1, old);

	/* The second copy cannot be written: stopped after the original. */
	wdev_set_fail_range(ti.w[d1], 1, o1, o1 + BS);
	error = vibefs_fs_write(fs, cb.cb_addr, nw);
	wdev_set_fail_range(ti.w[d1], 0, 0, 0);
	CHECK(error == EIO);
	raw_both(fs, 1, r0, r1);
	CHECK(memcmp(r0, nw, BS) == 0 && memcmp(r1, old, BS) == 0);
	CHECK(state_of(fs, 1) == VIBEFS_CRIT_DIFF);
	CHECK(vibefs_fs_read(fs, cb.cb_addr, got) == 0 &&
	    memcmp(got, nw, BS) == 0);
	CHECK(fs_problems() >= 1);
	CHECK(said("both valid but differ"));
	/* ... and torn original at that point: the old block is whole. */
	damage(fs, 1, 0, DM_FLIP, -1);
	CHECK(state_of(fs, 1) == VIBEFS_CRIT_BAD0);
	CHECK(vibefs_fs_read(fs, cb.cb_addr, got) == 0 &&
	    memcmp(got, old, BS) == 0);
	raw_write(d0, o0, nw);
	/* Repair: the newer one goes to the second copy. */
	{
		struct vibefs_crit_repair rp;

		CHECK(vibefs_crit_repair(fs, &rp) == 0);
		CHECK(rp.rp_fixed == 1 && rp.rp_failed == 0 && rp.rp_lost == 0);
	}
	raw_both(fs, 1, r0, r1);
	CHECK(memcmp(r0, nw, BS) == 0 && memcmp(r1, nw, BS) == 0);
	raw_write(d0, o0, old);
	raw_write(d1, o1, old);

	/* The original cannot be written: the write stops before it. */
	wdev_set_fail_range(ti.w[d0], 1, o0, o0 + BS);
	error = vibefs_fs_write(fs, cb.cb_addr, nw);
	wdev_set_fail_range(ti.w[d0], 0, 0, 0);
	CHECK(error == EIO);
	raw_both(fs, 1, r0, r1);
	CHECK(memcmp(r0, old, BS) == 0 && memcmp(r1, old, BS) == 0);
	CHECK(state_of(fs, 1) == VIBEFS_CRIT_OK);

	/* A torn second copy after the whole write: the original is good. */
	CHECK(vibefs_fs_write(fs, cb.cb_addr, nw) == 0);
	damage(fs, 1, 1, DM_FLIP, -1);
	CHECK(state_of(fs, 1) == VIBEFS_CRIT_BAD1);
	CHECK(vibefs_fs_read(fs, cb.cb_addr, got) == 0 &&
	    memcmp(got, nw, BS) == 0);
	raw_write(d0, o0, old);
	raw_write(d1, o1, old);

	/* The second copy is the newer one (the original lost a write). */
	raw_write(d1, o1, nw);
	CHECK(state_of(fs, 1) == VIBEFS_CRIT_DIFF);
	CHECK(vibefs_fs_read(fs, cb.cb_addr, got) == 0 &&
	    memcmp(got, nw, BS) == 0);
	{
		struct vibefs_crit_repair rp;

		CHECK(vibefs_crit_repair(fs, &rp) == 0);
		CHECK(rp.rp_fixed == 1);
	}
	raw_both(fs, 1, r0, r1);
	CHECK(memcmp(r0, nw, BS) == 0 && memcmp(r1, nw, BS) == 0);
	raw_write(d0, o0, old);
	raw_write(d1, o1, old);

	/* The repair never touches the only good copy when it fails. */
	raw_write(d1, o1, nw);			/* the second one is newer */
	wdev_set_fail_range(ti.w[d0], 1, o0, o0 + BS);
	{
		struct vibefs_crit_repair rp;

		CHECK(vibefs_crit_repair(fs, &rp) == 0);
		CHECK(rp.rp_failed == 1 && rp.rp_error == EIO);
		CHECK(rp.rp_fixed == 0);
	}
	wdev_set_fail_range(ti.w[d0], 0, 0, 0);
	raw_both(fs, 1, r0, r1);
	CHECK(memcmp(r0, old, BS) == 0 && memcmp(r1, nw, BS) == 0);
	raw_write(d1, o1, old);

	/* Original bad, and unwritable: the second copy stays as it is. */
	damage(fs, 1, 0, DM_FLIP, -1);
	wdev_set_fail_range(ti.w[d0], 1, o0, o0 + BS);
	{
		struct vibefs_crit_repair rp;

		CHECK(vibefs_crit_repair(fs, &rp) == 0);
		CHECK(rp.rp_failed == 1);
	}
	wdev_set_fail_range(ti.w[d0], 0, 0, 0);
	raw_read(d1, o1, r1);
	CHECK(memcmp(r1, old, BS) == 0);
	raw_write(d0, o0, old);

	/* Both unreadable: an error, not stale data. */
	damage(fs, 1, 0, DM_IOERR, -1);
	damage(fs, 1, 1, DM_IOERR, -1);
	CHECK(vibefs_fs_read(fs, cb.cb_addr, got) == EIO);
	clear_ioerr();
	vibefs_fs_close(fs);
	CHECK(fs_problems() == 0);
}

/*
 * A copy whose checksum is right but is not the block it should be (the
 * stale copy of another block, a block of another file, the wrong place
 * in its file) is bad, however high its version.
 */
static void
t_identity(const struct cfg *c)
{
	struct vibefs_fs *fs;
	struct vibefs_crit_blk cb;
	uint8_t old[BS], bad[BS], got[BS];
	uint32_t d, last, idx;
	uint64_t off;
	int cp, v, k;

	(void)c;
	CHECK(open_fs(&fs) == 0);
	last = vibefs_crit_count(fs) - 1;	/* a block of the inode map index */
	for (k = 0; k < 2; k++) {
		idx = k == 0 ? 1 : last;
		CHECK(vibefs_crit_get(fs, idx, &cb) == 0);
		CHECK(vibefs_fs_read(fs, cb.cb_addr, old) == 0);
		for (cp = 0; cp < 2; cp++) {
			for (v = 0; v < 6; v++) {
				struct vibefs_sysfile_block *sf =
				    (struct vibefs_sysfile_block *)(void *)bad;
				struct vibefs_hdr_sysfile *hs =
				    (struct vibefs_hdr_sysfile *)
				    sf->sf_hdr.h_specific;

				memcpy(bad, old, BS);
				vibefs_le64_set(&sf->sf_hdr.h_version,
				    vibefs_le64_get(&sf->sf_hdr.h_version) +
				    5);
				switch (v) {
				case 0:		/* a block of another file */
					vibefs_le16_set(&sf->sf_hdr.h_type,
					    k == 0 ? VIBEFS_T_REGION_MAP :
					    VIBEFS_T_DEVICES);
					break;
				case 1:		/* another owner */
					vibefs_le64_set(&sf->sf_hdr.h_owner,
					    vibefs_le64_get(
					    &sf->sf_hdr.h_owner) + 1);
					break;
				case 2:		/* another place in the file */
					vibefs_le32_set(&hs->hs_first,
					    vibefs_le32_get(&hs->hs_first) +
					    1000);
					break;
				case 3:		/* another entry size */
					vibefs_le16_set(&hs->hs_entsize,
					    vibefs_le16_get(&hs->hs_entsize) +
					    1);
					break;
				case 4:		/* another number per block */
					vibefs_le16_set(&hs->hs_perblock,
					    vibefs_le16_get(&hs->hs_perblock) -
					    1);
					break;
				default:	/* another file system */
					bad[offsetof(struct vibefs_hdr, h_fs_id)]
					    ^= 0x5a;
					break;
				}
				vibefs_hdr_seal(bad, fs->fs_seed);
				loc(fs, idx, cp, &d, &off);
				raw_write(d, off, bad);
				if (state_of(fs, idx) != (cp == 0 ?
				    VIBEFS_CRIT_BAD0 : VIBEFS_CRIT_BAD1)) {
					fprintf(stderr, "identity: block %u "
					    "copy %d variant %d accepted\n",
					    idx, cp, v);
					CHECK(0);
				}
				CHECK(vibefs_fs_read(fs, cb.cb_addr, got) == 0);
				CHECK(memcmp(got, old, BS) == 0);
				raw_write(d, off, old);
			}
		}
	}

	/* An inode that is another one, in the slot of the first. */
	{
		struct vibefs_inode *ib;
		uint8_t blk[BS], inodes[BS];

		CHECK(vibefs_crit_get(fs, 0, &cb) == 0);
		CHECK(vibefs_fs_read(fs, cb.cb_addr, inodes) == 0);
		memcpy(blk, inodes, BS);
		ib = (struct vibefs_inode *)(void *)blk;
		memcpy(&ib[0], &ib[1], sizeof(ib[0]));
		vibefs_le64_set(&ib[0].i_version,
		    vibefs_le64_get(&ib[0].i_version) + 9);
		vibefs_inode_seal(&ib[0], fs->fs_seed);
		loc(fs, 0, 1, &d, &off);
		raw_write(d, off, blk);
		CHECK(state_of(fs, 0) == VIBEFS_CRIT_BAD1);
		CHECK(vibefs_fs_read(fs, cb.cb_addr, got) == 0);
		CHECK(memcmp(got, inodes, BS) == 0);
		raw_write(d, off, inodes);
	}
	vibefs_fs_close(fs);
	CHECK(fs_problems() == 0);
}

/* Index of the first event on disk d with the given kind and offset. */
static int
ev_find(struct wdev *w, int flush, uint64_t off, int from)
{
	unsigned i;

	for (i = (unsigned)from; i < w->w_nev; i++)
		if (w->w_ev[i].we_flush == flush &&
		    (flush || w->w_ev[i].we_off == off))
			return (int)i;
	return -1;
}

/* The order of writes and flushes of a critical block, across disks. */
static void
t_order(const struct cfg *c)
{
	struct vibefs_fs *fs;
	struct vibefs_crit_blk cb;
	uint8_t nw[BS], old[BS];
	uint32_t d0, d1, i;
	uint64_t o0, o1;
	int wp, fp, wm, fm, nev = 0;

	CHECK(open_fs(&fs) == 0);
	CHECK(vibefs_crit_get(fs, 1, &cb) == 0);
	CHECK(vibefs_fs_read(fs, cb.cb_addr, old) == 0);
	memcpy(nw, old, BS);
	modify(fs, nw, 0x33);
	loc(fs, 1, 0, &d0, &o0);
	loc(fs, 1, 1, &d1, &o1);

	for (i = 0; i < (uint32_t)c->n; i++)
		wdev_trace(ti.w[i], 1);
	CHECK(vibefs_fs_write(fs, cb.cb_addr, nw) == 0);
	for (i = 0; i < (uint32_t)c->n; i++) {
		wdev_trace(ti.w[i], 0);
		nev += (int)ti.w[i]->w_nev;
	}
	/* Original, its flush, second copy, its flush: in this order. */
	wp = ev_find(ti.w[d0], 0, o0, 0);
	CHECK(wp >= 0);
	wm = ev_find(ti.w[d1], 0, o1, 0);
	CHECK(wm >= 0);
	if (wp >= 0 && wm >= 0) {
		fp = ev_find(ti.w[d0], 1, 0, wp);
		fm = ev_find(ti.w[d1], 1, 0, wm);
		CHECK(fp >= 0 && fm >= 0);
		if (fp >= 0 && fm >= 0) {
			CHECK(ti.w[d0]->w_ev[wp].we_seq <
			    ti.w[d0]->w_ev[fp].we_seq);
			CHECK(ti.w[d0]->w_ev[fp].we_seq <
			    ti.w[d1]->w_ev[wm].we_seq);
			CHECK(ti.w[d1]->w_ev[wm].we_seq <
			    ti.w[d1]->w_ev[fm].we_seq);
		}
	}
	CHECK(nev == 4);	/* nothing else is written or flushed */

	/* A block that is not critical: one write, no flush. */
	for (i = 0; i < (uint32_t)c->n; i++)
		wdev_trace(ti.w[i], 1);
	{
		uint8_t z[BS];
		vibefs_baddr_t a = vibefs_baddr(0, vibefs_fs_region_size(fs, 0)
		    / 2);

		memset(z, 0, sizeof(z));
		CHECK(vibefs_fs_write(fs, a, z) == 0);
	}
	nev = 0;
	for (i = 0; i < (uint32_t)c->n; i++) {
		wdev_trace(ti.w[i], 0);
		nev += (int)ti.w[i]->w_nev;
	}
	CHECK(nev == 1);
	CHECK(ti.w[d0]->w_nev == 1 && !ti.w[d0]->w_ev[0].we_flush);

	/* Reading a critical block writes nothing. */
	for (i = 0; i < (uint32_t)c->n; i++)
		wdev_trace(ti.w[i], 1);
	CHECK(vibefs_fs_read(fs, cb.cb_addr, old) == 0);
	nev = 0;
	for (i = 0; i < (uint32_t)c->n; i++) {
		wdev_trace(ti.w[i], 0);
		nev += (int)ti.w[i]->w_nev;
	}
	CHECK(nev == 0);

	/*
	 * Repair of a block where each copy lost a different inode: the
	 * original is rewritten and flushed first, then the second copy.
	 */
	damage(fs, 0, 0, DM_FLIP, 5);
	damage(fs, 0, 1, DM_FLIP, 2);
	loc(fs, 0, 0, &d0, &o0);
	loc(fs, 0, 1, &d1, &o1);
	for (i = 0; i < (uint32_t)c->n; i++)
		wdev_trace(ti.w[i], 1);
	{
		struct vibefs_crit_repair rp;

		CHECK(vibefs_crit_repair(fs, &rp) == 0);
		CHECK(rp.rp_fixed == 1 && rp.rp_failed == 0);
	}
	nev = 0;
	for (i = 0; i < (uint32_t)c->n; i++) {
		wdev_trace(ti.w[i], 0);
		nev += (int)ti.w[i]->w_nev;
	}
	CHECK(nev == 4);
	wp = ev_find(ti.w[d0], 0, o0, 0);
	wm = ev_find(ti.w[d1], 0, o1, 0);
	CHECK(wp >= 0 && wm >= 0);
	if (wp >= 0 && wm >= 0) {
		fp = ev_find(ti.w[d0], 1, 0, wp);
		fm = ev_find(ti.w[d1], 1, 0, wm);
		CHECK(fp >= 0 && fm >= 0);
		if (fp >= 0 && fm >= 0) {
			CHECK(ti.w[d0]->w_ev[wp].we_seq <
			    ti.w[d0]->w_ev[fp].we_seq);
			CHECK(ti.w[d0]->w_ev[fp].we_seq <
			    ti.w[d1]->w_ev[wm].we_seq);
			CHECK(ti.w[d1]->w_ev[wm].we_seq <
			    ti.w[d1]->w_ev[fm].we_seq);
		}
	}
	CHECK(state_of(fs, 0) == VIBEFS_CRIT_OK);
	vibefs_fs_close(fs);
}

static int
count_orphan(void *arg, const struct vibefs_orphan_info *oi)
{
	(void)oi;
	(*(unsigned *)arg)++;
	return 0;
}

/* The copies follow a real workload, and a crash in the middle of it. */

/*
 * vibefs_fs_read_run and vibefs_fs_write_run over the critical blocks of
 * region 0 (two copies): a run that holds one must give what the block by
 * block read gives (the good copy, when the original is damaged) and write
 * both copies, original first, with the flushes between.
 */
static void
t_runs(const struct cfg *c)
{
	struct vibefs_fs *fs;
	struct vibefs_crit_blk cb;
	struct vibefs_crit_repair rp;
	uint8_t run[4 * BS], one[BS], c0[BS], c1[BS], old[BS], nw[BS];
	uint32_t d0, d1, i, sz;
	uint64_t o0, o1;
	vibefs_baddr_t a, mid;
	int wp, wm, fp, fm;

	CHECK(open_fs(&fs) == 0);
	CHECK(vibefs_crit_get(fs, 1, &cb) == 0);
	CHECK(vibefs_baddr_region(cb.cb_addr) == 0 &&
	    vibefs_baddr_block(cb.cb_addr) > 0);
	a = cb.cb_addr - 1;		/* [a, a + 4) holds critical block 1 */
	sz = vibefs_fs_region_size(fs, 0);
	mid = vibefs_baddr(0, sz / 2);
	CHECK(vibefs_crit_overlaps(fs, a, 4) == 1);
	CHECK(vibefs_crit_overlaps(fs, cb.cb_addr, 1) == 1);
	CHECK(vibefs_crit_overlaps(fs, a, 1) == 0 ||
	    vibefs_crit_overlaps(fs, a, 1) == 1);
	CHECK(vibefs_crit_overlaps(fs, mid, 4) == 0);

	/* The same bytes as one block at a time. */
	CHECK(vibefs_fs_read_run(fs, a, 4, run) == 0);
	for (i = 0; i < 4; i++) {
		CHECK(vibefs_fs_read(fs, a + i, one) == 0);
		CHECK(memcmp(one, run + (size_t)i * BS, BS) == 0);
	}
	CHECK(vibefs_fs_read_run(fs, a, 0, run) == 0);
	CHECK(vibefs_fs_read_run(fs, mid, 4, run) == 0);
	for (i = 0; i < 4; i++) {
		CHECK(vibefs_fs_read(fs, mid + i, one) == 0);
		CHECK(memcmp(one, run + (size_t)i * BS, BS) == 0);
	}

	/* The original is damaged: the run gives the other copy. */
	raw_both(fs, 1, c0, c1);
	CHECK(memcmp(c0, c1, BS) == 0);
	damage(fs, 1, 0, DM_FLIP, -1);
	CHECK(vibefs_fs_read_run(fs, a, 4, run) == 0);
	CHECK(memcmp(run + BS, c1, BS) == 0);
	CHECK(vibefs_fs_read(fs, cb.cb_addr, one) == 0 &&
	    memcmp(one, c1, BS) == 0);
	CHECK(vibefs_crit_repair(fs, &rp) == 0 && rp.rp_fixed == 1);
	all_ok(fs, "after the repair");

	/* A write of a run with a critical block: both copies, in order. */
	CHECK(vibefs_fs_read_run(fs, a, 4, run) == 0);
	memcpy(old, run + BS, BS);
	memcpy(nw, old, BS);
	modify(fs, nw, 0x44);
	memcpy(run + BS, nw, BS);
	loc(fs, 1, 0, &d0, &o0);
	loc(fs, 1, 1, &d1, &o1);
	for (i = 0; i < (uint32_t)c->n; i++)
		wdev_trace(ti.w[i], 1);
	CHECK(vibefs_fs_write_run(fs, a, 4, run) == 0);
	for (i = 0; i < (uint32_t)c->n; i++)
		wdev_trace(ti.w[i], 0);
	wp = ev_find(ti.w[d0], 0, o0, 0);
	wm = ev_find(ti.w[d1], 0, o1, 0);
	CHECK(wp >= 0 && wm >= 0);
	if (wp >= 0 && wm >= 0) {
		fp = ev_find(ti.w[d0], 1, 0, wp);
		fm = ev_find(ti.w[d1], 1, 0, wm);
		CHECK(fp >= 0 && fm >= 0);
		if (fp >= 0 && fm >= 0) {
			CHECK(ti.w[d0]->w_ev[wp].we_seq <
			    ti.w[d0]->w_ev[fp].we_seq);
			CHECK(ti.w[d0]->w_ev[fp].we_seq <
			    ti.w[d1]->w_ev[wm].we_seq);
			CHECK(ti.w[d1]->w_ev[wm].we_seq <
			    ti.w[d1]->w_ev[fm].we_seq);
		}
	}
	raw_both(fs, 1, c0, c1);
	CHECK(memcmp(c0, nw, BS) == 0 && memcmp(c1, nw, BS) == 0);
	/* The neighbours of it are what they were. */
	CHECK(vibefs_fs_read(fs, a, one) == 0 && memcmp(one, run, BS) == 0);
	CHECK(vibefs_fs_read(fs, a + 2, one) == 0 &&
	    memcmp(one, run + 2 * BS, BS) == 0);
	CHECK(vibefs_fs_write(fs, cb.cb_addr, old) == 0);
	all_ok(fs, "after the restore");

	/* A run that runs off the end of the region fails like the blocks. */
	CHECK(vibefs_fs_read_run(fs, vibefs_baddr(0, sz - 2), 4, run) ==
	    EINVAL);
	CHECK(vibefs_fs_read(fs, vibefs_baddr(0, sz), one) == EINVAL);
	CHECK(vibefs_fs_read_run(fs, vibefs_baddr(0, sz - 4), 4, run) == 0);
	vibefs_fs_close(fs);
	CHECK(fs_problems() == 0);
}

static void
t_ops(const struct cfg *c)
{
	struct vibefs_mount_args a;
	struct vibefs_mount *m;
	struct vibefs_fs *fs;
	struct vibefs_ic *root, *f1, *f2, *d;
	struct vibefs_icreate cr;
	uint8_t b0[BS], b1[BS], before[BS], after[BS];
	unsigned n = 0;
	int i;

	(void)c;
	CHECK(open_fs(&fs) == 0);
	raw_both(fs, 0, before, b1);
	vibefs_fs_close(fs);

	vibefs_mount_defaults(&a);
	a.ma_writeback_ns = 3600000 * MS;
	a.ma_host_id = host;
	a.ma_host_name = "host-a";
	CHECK(vibefs_mount(ti.dev, (unsigned)ti.n, &a, &m, msg,
	    sizeof(msg)) == 0);
	CHECK(vibefs_dir_root(m->mnt_ictx, 0, &root) == 0);
	memset(&cr, 0, sizeof(cr));
	cr.cr_mode = VIBEFS_S_IFREG | 0644;
	cr.cr_uid = 1000;
	cr.cr_gid = 100;
	for (i = 0; i < 20; i++) {
		char name[16];

		snprintf(name, sizeof(name), "f%d", i);
		CHECK(vibefs_dir_create(root, name, strlen(name), &cr, &f1) ==
		    0);
		CHECK(vibefs_ic_put(f1) == 0);
	}
	cr.cr_mode = VIBEFS_S_IFDIR | 0755;
	CHECK(vibefs_dir_create(root, "dir", 3, &cr, &d) == 0);
	CHECK(vibefs_ic_put(d) == 0);
	/* Deleted while open: the orphan list, a system inode, changes. */
	cr.cr_mode = VIBEFS_S_IFREG | 0644;
	CHECK(vibefs_dir_create(root, "open1", 5, &cr, &f1) == 0);
	CHECK(vibefs_dir_create(root, "open2", 5, &cr, &f2) == 0);
	CHECK(vibefs_dir_unlink(root, "open1", 5) == 0);
	CHECK(vibefs_dir_unlink(root, "open2", 5) == 0);
	CHECK(vibefs_orphans_list(m->mnt_ictx, count_orphan, &n) == 0);
	CHECK(n == 2);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(vibefs_mount_sync(m) == 0);

	CHECK(open_fs(&fs) == 0);
	all_ok(fs, "after sync");
	raw_both(fs, 0, after, b1);
	/* The workload did change the block of inodes. */
	CHECK(memcmp(before, after, BS) != 0);
	CHECK(memcmp(after, b1, BS) == 0);
	{
		uint32_t k;

		for (k = 1; k < vibefs_crit_count(fs); k++) {
			raw_both(fs, k, b0, b1);
			CHECK(memcmp(b0, b1, BS) == 0);
		}
	}
	vibefs_fs_close(fs);

	/* A crash with the files still open and deleted. */
	vibefs_mount_drop(m);
	CHECK(open_fs(&fs) == 0);
	all_ok(fs, "after crash");
	vibefs_fs_close(fs);
	CHECK(mount_cycle(0) == 0);		/* dirty: the journal */
	CHECK(mount_cycle(VIBEFS_MNT_FORCE) == 0);
	CHECK(fs_problems() == 0);
	CHECK(open_fs(&fs) == 0);
	all_ok(fs, "after recovery");
	vibefs_fs_close(fs);
}

/* A disk missing. */
static void
t_degraded(const struct cfg *c)
{
	struct vibefs_dev *sub[TI_MAXDISKS];
	struct vibefs_fs *full, *fs;
	uint32_t miss, k, j;
	uint8_t a[BS], b[BS];
	int error;

	if (c->n < 2)
		return;
	CHECK(open_fs(&full) == 0);
	CHECK(vibefs_crit_get(full, 1, &(struct vibefs_crit_blk){ 0 }) == 0);

	/* The disk of region 0 gone: the copy carries the device table. */
	miss = full->fs_r0_dev;
	for (k = 0, j = 0; k < (uint32_t)c->n; k++)
		if (k != miss)
			sub[j++] = ti.dev[k];
	error = vibefs_fs_open(sub, j, &fs, msg, sizeof(msg));
	CHECK(error == ENXIO);
	CHECK(fs == NULL);
	error = vibefs_fs_open_flags(sub, j, VIBEFS_FS_DEGRADED, &fs, msg,
	    sizeof(msg));
	CHECK(error == 0);
	{
		struct vibefs_mount_args a;
		struct vibefs_mount *m;
		int me;

		vibefs_mount_defaults(&a);
		a.ma_flags = VIBEFS_MNT_DEGRADED;
		a.ma_host_id = host;
		a.ma_host_name = "host-a";
		/*
		 * The mount comes up, read-only, with the maps there are and the
		 * device table; what lives in region 0 itself (the subvolume
		 * table, the root directory) is on the disk that is gone.
		 */
		me = vibefs_mount(sub, j, &a, &m, msg, sizeof(msg));
		CHECK(me == 0);
		if (me == 0) {
			struct vibefs_ic *root = NULL;

			CHECK(m->mnt_rdonly);
			CHECK(m->mnt_fs->fs_missing == 1);
			CHECK(vibefs_dir_root(m->mnt_ictx, 0, &root) != 0);
			CHECK(root == NULL);
			CHECK(vibefs_unmount(m) == 0);
		}
	}
	if (error == 0) {
		CHECK(fs->fs_nregions == full->fs_nregions);
		/* The map of the disk that is gone went with it. */
		for (k = 0; k < fs->fs_nregions; k++) {
			const struct vibefs_rmap_entry *fe = &full->fs_rmap[k];

			if (vibefs_le32_get(&fe->rm_dev) != miss)
				CHECK(memcmp(&fs->fs_rmap[k], fe,
				    sizeof(*fe)) == 0);
			else if (k != 0)
				CHECK(fs->fs_rmap[k].rm_state ==
				    VIBEFS_REGION_RETIRED);
		}
		for (k = 0; k < vibefs_crit_count(fs); k++) {
			struct vibefs_crit_blk cb;

			CHECK(vibefs_crit_get(fs, k, &cb) == 0);
			CHECK(vibefs_fs_read(fs, cb.cb_addr, a) == 0);
			CHECK(vibefs_fs_read(full, cb.cb_addr, b) == 0);
			CHECK(memcmp(a, b, BS) == 0);
			CHECK(state_of(fs, k) == VIBEFS_CRIT_BAD0);
		}
		/* Writing a critical block needs both copies. */
		{
			struct vibefs_crit_blk cb;

			CHECK(vibefs_crit_get(fs, 1, &cb) == 0);
			CHECK(vibefs_fs_write(fs, cb.cb_addr, a) == ENXIO);
			/* Original on the disk that is gone, the copy fails. */
			damage(fs, 1, 1, DM_IOERR, -1);
			CHECK(vibefs_fs_read(fs, cb.cb_addr, a) == EIO);
			clear_ioerr();
		}
		vibefs_fs_close(fs);
	}

	/* The disk of the copy gone: the original is enough. */
	miss = full->fs_crit.cr_dev;
	for (k = 0, j = 0; k < (uint32_t)c->n; k++)
		if (k != miss)
			sub[j++] = ti.dev[k];
	CHECK(vibefs_fs_open(sub, j, &fs, msg, sizeof(msg)) == ENXIO);
	error = vibefs_fs_open_flags(sub, j, VIBEFS_FS_DEGRADED, &fs, msg,
	    sizeof(msg));
	CHECK(error == 0);
	if (error == 0) {
		for (k = 0; k < vibefs_crit_count(fs); k++)
			CHECK(state_of(fs, k) == VIBEFS_CRIT_BAD1);
		/* A write is refused before the original is touched. */
		{
			struct vibefs_crit_blk cb;
			uint8_t nw[BS], r0[BS];
			uint32_t d0;
			uint64_t o0;

			CHECK(vibefs_crit_get(fs, 1, &cb) == 0);
			CHECK(vibefs_fs_read(fs, cb.cb_addr, a) == 0);
			memcpy(nw, a, BS);
			modify(fs, nw, 0x77);
			CHECK(vibefs_fs_write(fs, cb.cb_addr, nw) == ENXIO);
			loc(fs, 1, 0, &d0, &o0);
			raw_read(d0, o0, r0);
			CHECK(memcmp(r0, a, BS) == 0);
			/* Copy on the disk that is gone, the original fails. */
			damage(fs, 1, 0, DM_IOERR, -1);
			CHECK(vibefs_fs_read(fs, cb.cb_addr, a) == EIO);
			clear_ioerr();
		}
		vibefs_fs_close(fs);
	}

	/* Both gone: nothing to read the device table from. */
	if (c->n >= 3) {
		for (k = 0, j = 0; k < (uint32_t)c->n; k++)
			if (k != full->fs_r0_dev && k != full->fs_crit.cr_dev)
				sub[j++] = ti.dev[k];
		error = vibefs_fs_open_flags(sub, j, VIBEFS_FS_DEGRADED, &fs,
		    msg, sizeof(msg));
		CHECK(error == ENXIO);
		CHECK(strstr(msg, "second copy") != NULL);
	}

	/*
	 * One disk gone and the block of inodes of the other unreadable:
	 * the error is the one of the read, not "disk missing".
	 */
	for (k = 0; k < 2; k++) {
		uint32_t d, gone = k == 0 ? full->fs_r0_dev : full->fs_crit.cr_dev;
		uint64_t off;

		for (j = 0, d = 0; d < (uint32_t)c->n; d++)
			if (d != gone)
				sub[j++] = ti.dev[d];
		/* The other copy: the copy when the original's disk is gone. */
		loc(full, 0, k == 0 ? 1 : 0, &d, &off);
		wdev_set_read_fail(ti.w[d], 1, off, off + BS);
		fs = NULL;
		msg[0] = '\0';
		error = vibefs_fs_open_flags(sub, j, VIBEFS_FS_DEGRADED, &fs,
		    msg, sizeof(msg));
		clear_ioerr();
		CHECK(error == EIO);
		CHECK(strstr(msg, "read failed") != NULL);
		if (error == 0)
			vibefs_fs_close(fs);
	}
	vibefs_fs_close(full);
}

static struct {
	uint32_t	dev, blocks;
	uint64_t	pos;
	uint64_t	dino;			/* inode of the devices */
	uint32_t	mdisk;			/* disk whose member size changes */
	uint64_t	msize;
} tamper;

static void
tamper_reset(void)
{
	tamper.dev = tamper.blocks = UINT32_MAX;
	tamper.pos = tamper.dino = tamper.msize = UINT64_MAX;
	tamper.mdisk = 0;
}

static void
tamper_fn(struct vibefs_sb *sb)
{
	if (tamper.dev != UINT32_MAX)
		vibefs_le32_set(&sb->sb_crit_dev, tamper.dev);
	if (tamper.blocks != UINT32_MAX)
		vibefs_le32_set(&sb->sb_crit_blocks, tamper.blocks);
	if (tamper.pos != UINT64_MAX)
		vibefs_le64_set(&sb->sb_crit_pos, tamper.pos);
	if (tamper.dino != UINT64_MAX)
		vibefs_le64_set(&sb->sb_devices, tamper.dino);
}

static void
tamper_mfn(struct vibefs_member *mem, uint32_t n)
{
	if (tamper.msize != UINT64_MAX && tamper.mdisk < n)
		vibefs_le64_set(&mem[tamper.mdisk].m_size, tamper.msize);
}

/* A new image whose labels are edited as in tamper; opens it. */
static int
tamper_run(const struct cfg *c, struct vibefs_fs **fsp)
{
	timg_close(&ti);
	timg_make_ex(&ti, "crit", c->n, c->size, 0, c->dshift);
	timg_edit_labels_ex(&ti, tamper_fn, tamper_mfn);
	*fsp = NULL;
	msg[0] = '\0';
	return open_fs(fsp);
}

/*
 * A new image whose labels place the copy as given (UINT32_MAX and
 * UINT64_MAX leave a field alone), and the result of opening it. On 0
 * the file system is in *fsp.
 */
static int
tampered(const struct cfg *c, uint32_t dev, uint32_t blocks, uint64_t pos,
    struct vibefs_fs **fsp)
{
	tamper_reset();
	tamper.dev = dev;
	tamper.blocks = blocks;
	tamper.pos = pos;
	return tamper_run(c, fsp);
}

/* A superblock that places the copy wrongly. */
static void
t_sb(const struct cfg *c)
{
	struct vibefs_fs *fs;
	uint32_t nc, home;
	uint64_t cpos, hpos, r0end;
	int error;

	CHECK(open_fs(&fs) == 0);
	r0end = vibefs_le64_get(&fs->fs_rmap[0].rm_pos) +
	    vibefs_le32_get(&fs->fs_rmap[0].rm_size);
	nc = vibefs_crit_count(fs);
	cpos = fs->fs_crit.cr_pos;
	home = region_home(fs);
	hpos = vibefs_le64_get(&fs->fs_rmap[home].rm_pos);
	vibefs_fs_close(fs);

	/* No copy described. */
	CHECK(tampered(c, UINT32_MAX, 0, UINT64_MAX, &fs) == EBADMSG);
	CHECK(strstr(msg, "no second copy") != NULL);
	CHECK(mount_cycle(VIBEFS_MNT_RDONLY) == EBADMSG);

	/* A disk that does not exist. */
	CHECK(tampered(c, (uint32_t)c->n, UINT32_MAX, UINT64_MAX, &fs) ==
	    EBADMSG);
	CHECK(strstr(msg, "does not exist") != NULL);

	/* The wrong size: the files say how many blocks they have. */
	CHECK(tampered(c, UINT32_MAX, nc + 1, UINT64_MAX, &fs) == EBADMSG);
	/*
	 * The area ends at the end of the disk, unless a copy of a map follows:
	 * one more block does not fit, or is one too many.
	 */
	CHECK(strstr(msg, "does not fit") != NULL ||
	    strstr(msg, "the second copy has") != NULL);
	CHECK(tampered(c, UINT32_MAX, nc - 1, UINT64_MAX, &fs) == EBADMSG);
	/* Fewer than three blocks never fit; otherwise the size is wrong. */
	CHECK(strstr(msg, nc > 3 ? "the second copy has" :
	    "does not fit") != NULL);
	CHECK(tampered(c, UINT32_MAX, nc + 1, cpos - 1, &fs) == EBADMSG);
	CHECK(strstr(msg, "the second copy has") != NULL);
	CHECK(tampered(c, UINT32_MAX, 2, UINT64_MAX, &fs) == EBADMSG);
	CHECK(tampered(c, UINT32_MAX, 0x7fffffffu, UINT64_MAX, &fs) ==
	    EBADMSG);
	CHECK(strstr(msg, "does not fit") != NULL);

	/* Before the first region, and past the end of the disk. */
	CHECK(tampered(c, UINT32_MAX, UINT32_MAX, VIBEFS_REGIONS_START - 1,
	    &fs) == EBADMSG);
	CHECK(strstr(msg, "does not fit") != NULL);
	CHECK(tampered(c, UINT32_MAX, UINT32_MAX, (uint64_t)1 << 40, &fs) ==
	    EBADMSG);
	CHECK(strstr(msg, "does not fit") != NULL);

	/*
	 * Not the real place, so the area holds garbage: the original is
	 * enough to open, and the check says the copies are bad.
	 */
	error = tampered(c, UINT32_MAX, UINT32_MAX, cpos - 1, &fs);
	CHECK(error == 0);
	if (error == 0) {
		vibefs_fs_close(fs);
		CHECK(fs_problems() > 0);
		CHECK(said("critical "));
	}
	/* On top of the header and bitmap of its region. */
	error = tampered(c, UINT32_MAX, UINT32_MAX, hpos + 1, &fs);
	CHECK(error == 0);
	if (error == 0) {
		vibefs_fs_close(fs);
		CHECK(fs_problems() > 0);
		CHECK(said("also used by another structure"));
	}
	/* In no region: past the last one, inside the backup label gap. */
	if (c->n == 1) {
		error = tampered(c, UINT32_MAX, UINT32_MAX, cpos - hpos, &fs);
		if (error == 0) {
			vibefs_fs_close(fs);
			CHECK(fs_problems() > 0);
		}
	}

	/* R31: with one disk and several regions, not in region 0. */
	if (c->n == 1 && c->nregions > 1) {
		error = tampered(c, UINT32_MAX, UINT32_MAX, r0end - nc, &fs);
		CHECK(error == 0);
		if (error == 0) {
			vibefs_fs_close(fs);
			CHECK(fs_problems() > 0);
			CHECK(said("the second copy is in region 0"));
		}
	}

	/* R31: not on the disk of region 0 when there are others. */
	if (c->n >= 2) {
		error = tampered(c, 0, UINT32_MAX, UINT64_MAX, &fs);
		CHECK(error == 0);
		if (error == 0) {
			vibefs_fs_close(fs);
			CHECK(fs_problems() > 0);
			CHECK(said("the disk of region 0"));
		}
	}
}

/*
 * A system inode that is malformed but whose checksum is right (both
 * copies of the block of inodes rewritten): refused, and for the reason
 * that is the right one.
 */
static void
put_inodes(struct vibefs_fs *fs, const uint8_t *blk)
{
	uint32_t d;
	uint64_t off;
	int cp;

	for (cp = 0; cp < 2; cp++) {
		loc(fs, 0, cp, &d, &off);
		raw_write(d, off, blk);
	}
}

static void
t_sysino(const struct cfg *c)
{
	static const char *const names[] = { "device table" };
	struct vibefs_fs *fs, *f2;
	uint8_t orig[BS], blk[BS];
	uint64_t inos[1];
	uint32_t full;
	int k, v, cp, error;

	(void)c;
	CHECK(open_fs(&fs) == 0);
	full = fs->fs_full;
	inos[0] = vibefs_le64_get(&fs->fs_sb.sb_devices);
	CHECK(vibefs_fs_read(fs, fs->fs_crit.cr_ino_addr, orig) == 0);

	for (k = 0; k < 1; k++) {
		for (v = 0; v < 14; v++) {
			struct vibefs_inode *ino;
			struct vibefs_extent *e;
			const char *want = "is not in region 0";
			uint64_t nb, a;

			memcpy(blk, orig, BS);
			ino = (struct vibefs_inode *)(void *)blk +
			    VIBEFS_INO_SLOT(inos[k]);
			e = &ino->i_u.ext.ie_ext[0];
			nb = vibefs_le64_get(&ino->i_size) / BS;
			a = vibefs_le64_get(&e->e_addr);
			CHECK(ino->i_format == VIBEFS_IFMT_EXTENTS);
			CHECK(vibefs_le16_get(&ino->i_u.ext.ie_count) == 1);
			CHECK(vibefs_le64_get(&e->e_off) == 0);
			CHECK(vibefs_le32_get(&e->e_len) == nb);
			switch (v) {
			case 0:		/* not a file with extents */
				ino->i_format = VIBEFS_IFMT_EXTTREE;
				want = "inode is not";
				break;
			case 1:		/* no extent */
				vibefs_le16_set(&ino->i_u.ext.ie_count, 0);
				want = "inode is not";
				break;
			case 2:		/* more than fit in the inode */
				vibefs_le16_set(&ino->i_u.ext.ie_count,
				    VIBEFS_CRIT_EXT_MAX + 1);
				want = "inode is not";
				break;
			case 3:		/* empty */
				vibefs_le64_set(&ino->i_size, 0);
				want = "inode is not";
				break;
			case 4:		/* not a whole number of blocks */
				vibefs_le64_set(&ino->i_size, nb * BS + 1);
				want = "inode is not";
				break;
			case 5:		/* more blocks than a 32-bit count */
				vibefs_le64_set(&ino->i_size,
				    ((uint64_t)UINT32_MAX + 1) * BS);
				want = "inode is not";
				break;
			case 6:		/* does not start at the start */
				vibefs_le64_set(&e->e_off, 1);
				break;
			case 7:		/* empty extent */
				vibefs_le32_set(&e->e_len, 0);
				break;
			case 8:		/* flags */
				vibefs_le32_set(&e->e_flags, 1);
				break;
			case 9:		/* not in region 0 */
				vibefs_le64_set(&e->e_addr, vibefs_baddr(1,
				    vibefs_baddr_block(a)));
				break;
			case 10:	/* starts past the end of region 0 */
				vibefs_le64_set(&e->e_addr, vibefs_baddr(0,
				    full + 5));
				break;
			case 11:	/* starts inside, ends past the end */
				vibefs_le64_set(&ino->i_size, 2 * BS);
				vibefs_le64_set(&e->e_addr, vibefs_baddr(0,
				    full - 1));
				vibefs_le32_set(&e->e_len, 2);
				break;
			case 12:	/* longer than the file */
				vibefs_le32_set(&e->e_len, (uint32_t)nb + 1);
				break;
			default:	/* shorter than the file */
				vibefs_le64_set(&ino->i_size, (nb + 1) * BS);
				want = "do not cover";
				break;
			}
			vibefs_inode_seal(ino, fs->fs_seed);
			put_inodes(fs, blk);

			f2 = NULL;
			msg[0] = '\0';
			error = open_fs(&f2);
			if (error != EBADMSG || strstr(msg, want) == NULL ||
			    strstr(msg, names[k]) == NULL) {
				fprintf(stderr, "sysino: %s variant %d: error %d, "
				    "message \"%s\"\n", names[k], v, error, msg);
				CHECK(0);
			}
			if (error == 0)
				vibefs_fs_close(f2);
		}
		/* Damaged in both copies. */
		for (cp = 0; cp < 2; cp++)
			damage(fs, 0, cp, DM_ZERO, (int)VIBEFS_INO_SLOT(inos[k]));
		f2 = NULL;
		msg[0] = '\0';
		error = open_fs(&f2);
		CHECK(error == EBADMSG);
		CHECK(strstr(msg, "damaged in both") != NULL);
		CHECK(strstr(msg, names[k]) != NULL);
		if (error == 0)
			vibefs_fs_close(f2);
		put_inodes(fs, orig);
	}
	vibefs_fs_close(fs);
	CHECK(fs_problems() == 0);
}

/* A superblock that points to system inodes that cannot be right. */
static void
t_sbino(const struct cfg *c)
{
	struct vibefs_fs *fs;
	uint64_t dino;
	int error;

	CHECK(open_fs(&fs) == 0);
	dino = vibefs_le64_get(&fs->fs_sb.sb_devices);
	vibefs_fs_close(fs);
	/* System inodes have fixed numbers: any other one is refused. */
	{
		const uint64_t bad[] = { 0, 1, VIBEFS_SINO_SPARE, 1000,
		    (uint64_t)1 << 40 };
		unsigned b;

		for (b = 0; b < sizeof(bad) / sizeof(bad[0]); b++) {
			if (bad[b] == dino)
				continue;
			tamper_reset();
			tamper.dino = bad[b];
			error = tamper_run(c, &fs);
			CHECK(error == EBADMSG);
			CHECK(strstr(msg, "bad system inode numbers") != NULL);
		}
	}

}

/*
 * The copy on a disk that is gone is described by its member size: one
 * that cannot even hold the labels is refused, not trusted.
 */
static void
t_sbmember(const struct cfg *c)
{
	struct vibefs_dev *sub[TI_MAXDISKS];
	struct vibefs_fs *fs;
	uint32_t k, j, cd;
	int error;

	if (c->n < 2)
		return;
	cd = (uint32_t)c->n - 1;
	for (k = 0, j = 0; k < (uint32_t)c->n; k++)
		if (k != cd)
			sub[j++] = ti.dev[k];
	tamper_reset();
	tamper.mdisk = cd;
	tamper.msize = VIBEFS_LABEL_BLOCKS - 1;
	timg_edit_labels_ex(&ti, tamper_fn, tamper_mfn);
	fs = NULL;
	msg[0] = '\0';
	error = vibefs_fs_open_flags(sub, j, VIBEFS_FS_DEGRADED, &fs, msg,
	    sizeof(msg));
	CHECK(error == EBADMSG);
	CHECK(strstr(msg, "does not fit") != NULL);
	if (error == 0)
		vibefs_fs_close(fs);
}

/*
 * A block with one copy that cannot be read and the other bad is handed
 * out as read (what could be), not as zeros and not as an error; the
 * original wins when both can be read and neither is good.
 */
static void
t_lost(const struct cfg *c)
{
	struct vibefs_fs *fs;
	struct vibefs_crit_blk cb;
	uint8_t got[BS], o[2][BS], fl[BS];
	uint32_t i, d, idx[2];
	uint64_t off;
	int k, cp;

	(void)c;
	CHECK(open_fs(&fs) == 0);
	idx[0] = 1;
	idx[1] = vibefs_crit_count(fs) - 1;
	for (k = 0; k < 2; k++) {
		i = idx[k];
		CHECK(vibefs_crit_get(fs, i, &cb) == 0);
		raw_both(fs, i, o[0], o[1]);
		for (cp = 0; cp < 2; cp++) {
			/* Copy cp cannot be read, the other is flipped. */
			damage(fs, i, cp, DM_IOERR, -1);
			damage(fs, i, 1 - cp, DM_FLIP, -1);
			loc(fs, i, 1 - cp, &d, &off);
			raw_read(d, off, fl);
			CHECK(memcmp(fl, o[1 - cp], BS) != 0);
			CHECK(state_of(fs, i) == VIBEFS_CRIT_LOST);
			memset(got, 0, BS);
			CHECK(vibefs_fs_read(fs, cb.cb_addr, got) == 0);
			if (memcmp(got, fl, BS) != 0) {
				fprintf(stderr, "lost: block %u copy %d "
				    "unreadable: wrong bytes\n", i, cp);
				CHECK(0);
			}
			clear_ioerr();
			raw_write(d, off, o[1 - cp]);
			CHECK(state_of(fs, i) == VIBEFS_CRIT_OK);
		}
		/* Both can be read, neither is good: the original. */
		damage(fs, i, 0, DM_FLIP, -1);
		damage(fs, i, 1, DM_ZERO, -1);
		loc(fs, i, 0, &d, &off);
		raw_read(d, off, fl);
		CHECK(memcmp(fl, o[0], BS) != 0);
		CHECK(state_of(fs, i) == VIBEFS_CRIT_LOST);
		CHECK(vibefs_fs_read(fs, cb.cb_addr, got) == 0);
		CHECK(memcmp(got, fl, BS) == 0);
		raw_write(d, off, o[0]);
		loc(fs, i, 1, &d, &off);
		raw_write(d, off, o[1]);
	}
	all_ok(fs, "lost");
	vibefs_fs_close(fs);
	CHECK(fs_problems() == 0);
}

/* The bounds of the disk-level access and the count of a description. */
static void
t_limits(const struct cfg *c)
{
	struct vibefs_fs *fs;
	struct vibefs_crit_blk cb;
	uint8_t b[BS];
	uint64_t pb;
	int on;

	(void)c;
	CHECK(open_fs(&fs) == 0);
	memset(b, 0, BS);
	CHECK(vibefs_fs_disk_read(fs, fs->fs_ndisks, 0, b) == EINVAL);
	CHECK(vibefs_fs_disk_write(fs, fs->fs_ndisks, 0, b) == EINVAL);
	CHECK(vibefs_fs_disk_flush(fs, fs->fs_ndisks) == EINVAL);
	CHECK(vibefs_fs_disk_flush(fs, UINT32_MAX) == EINVAL);
	pb = fs->fs_disks[0].fd_part_blocks;
	CHECK(vibefs_fs_disk_read(fs, 0, pb, b) == EINVAL);
	CHECK(vibefs_fs_disk_write(fs, 0, pb, b) == EINVAL);
	CHECK(vibefs_fs_disk_read(fs, 0, UINT64_MAX, b) == EINVAL);
	CHECK(vibefs_fs_disk_write(fs, 0, UINT64_MAX, b) == EINVAL);
	CHECK(vibefs_fs_disk_read(fs, 0, pb - 1, b) == 0);
	CHECK(vibefs_fs_disk_flush(fs, 0) == 0);

	/* A description that is not valid counts nothing, gives nothing. */
	CHECK(vibefs_crit_count(fs) > 0);
	on = fs->fs_crit.cr_on;
	fs->fs_crit.cr_on = 0;
	CHECK(fs->fs_crit.cr_blocks > 0);
	CHECK(vibefs_crit_count(fs) == 0);
	CHECK(vibefs_crit_get(fs, 0, &cb) == EINVAL);
	fs->fs_crit.cr_on = on;
	CHECK(vibefs_crit_count(fs) == fs->fs_crit.cr_blocks);
	vibefs_fs_close(fs);
}

static int
is_crit(struct vibefs_fs *fs, vibefs_baddr_t addr)
{
	struct vibefs_crit_blk cb;
	uint32_t i;

	for (i = 0; i < vibefs_crit_count(fs); i++)
		if (vibefs_crit_get(fs, i, &cb) == 0 && cb.cb_addr == addr)
			return 1;
	return 0;
}

/* The block next to a critical one, before and after, is not critical. */
static void
t_neighbours(const struct cfg *c)
{
	struct vibefs_fs *fs;
	struct vibefs_crit_blk cb;
	uint8_t b[BS];
	uint32_t i;
	int handled;

	(void)c;
	CHECK(open_fs(&fs) == 0);
	for (i = 0; i < vibefs_crit_count(fs); i++) {
		vibefs_baddr_t a[3];
		int j;

		CHECK(vibefs_crit_get(fs, i, &cb) == 0);
		a[0] = cb.cb_addr - 1;
		a[1] = cb.cb_addr;
		a[2] = cb.cb_addr + 1;
		for (j = 0; j < 3; j++) {
			handled = -1;
			(void)vibefs_crit_read(fs, a[j], b, &handled);
			CHECK(handled == is_crit(fs, a[j]));
		}
	}
	vibefs_fs_close(fs);
}

/*
 * System files in more than one extent, which mkfs does not make yet:
 * a description made by hand in an open file system. The device table is
 * taken as 3 blocks, in two extents, the second at the block of the
 * device table and starting at block 1 of the file; block 2 of the file
 * is mapped by nothing.
 */
static void
t_multiext(const struct cfg *c)
{
	struct vibefs_fs *fs;
	struct vibefs_crit save, *cr;
	struct vibefs_crit_blk cb;
	vibefs_baddr_t arm, adev;
	uint8_t pat[BS], sdev[BS], sarea[BS], got[BS], b[BS];
	uint32_t d, i, n, cd, adev_idx;
	uint64_t off, aoff;
	int handled;

	(void)c;
	CHECK(open_fs(&fs) == 0);
	cr = &fs->fs_crit;
	save = *cr;
	CHECK(vibefs_crit_count(fs) == 1 + NDEVS_BLOCKS +
	    VIBEFS_IMAP_IDX_BLOCKS);
	n = 3;
	CHECK(vibefs_crit_get(fs, 1, &cb) == 0);
	arm = cb.cb_addr;
	/* The last block of the device table. */
	adev_idx = NDEVS_BLOCKS;
	CHECK(vibefs_crit_get(fs, adev_idx, &cb) == 0);
	adev = cb.cb_addr;
	loc(fs, adev_idx, 0, &d, &off);
	raw_read(d, off, sdev);
	cd = cr->cr_dev;
	aoff = fs->fs_disks[cd].fd_part_off + (cr->cr_pos + 2) * BS;
	raw_read(cd, aoff, sarea);

	cr->cr_blocks = 5;
	cr->cr_file[VIBEFS_CRIT_DEVS].cf_nblocks = 3;
	cr->cr_file[VIBEFS_CRIT_DEVS].cf_next = 2;
	cr->cr_file[VIBEFS_CRIT_DEVS].cf_ext[0] = (struct vibefs_crit_ext)
	    { 0, arm, 1 };
	cr->cr_file[VIBEFS_CRIT_DEVS].cf_ext[1] = (struct vibefs_crit_ext)
	    { 1, adev, 1 };
	cr->cr_file[VIBEFS_CRIT_IMAP].cf_nblocks = 1;
	cr->cr_file[VIBEFS_CRIT_IMAP].cf_next = 1;
	cr->cr_file[VIBEFS_CRIT_IMAP].cf_ext[0] = (struct vibefs_crit_ext)
	    { 0, adev, 1 };

	CHECK(vibefs_crit_get(fs, 1, &cb) == 0);
	CHECK(cb.cb_kind == VIBEFS_CRIT_K_DEVS && cb.cb_index == 0 &&
	    cb.cb_mirror == 1 && cb.cb_addr == arm);
	CHECK(vibefs_crit_get(fs, 2, &cb) == 0);
	CHECK(cb.cb_kind == VIBEFS_CRIT_K_DEVS && cb.cb_index == 1 &&
	    cb.cb_mirror == 2 && cb.cb_addr == adev);
	/* Block 2 of the file is past the extents. */
	CHECK(vibefs_crit_get(fs, 3, &cb) == EINVAL);
	CHECK(vibefs_crit_get(fs, 4, &cb) == 0);
	CHECK(cb.cb_kind == VIBEFS_CRIT_K_IMAP && cb.cb_index == 0 &&
	    cb.cb_mirror == 4 && cb.cb_addr == adev);
	CHECK(vibefs_crit_get(fs, 5, &cb) == EINVAL);

	/* Neighbours of the extents are not critical. */
	handled = -1;
	(void)vibefs_crit_read(fs, arm - 1, b, &handled);
	CHECK(handled == 0);
	(void)vibefs_crit_read(fs, arm + 1, b, &handled);
	CHECK(handled == 0);
	(void)vibefs_crit_read(fs, adev - 1, b, &handled);
	CHECK(handled == 0);
	(void)vibefs_crit_read(fs, adev + 1, b, &handled);
	CHECK(handled == 0);

	/*
	 * Writing the block of the second extent puts the copy where block
	 * 1 of that file goes: block 2 of the area.
	 */
	memset(pat, 0xc3, BS);
	CHECK(vibefs_crit_write(fs, adev, pat, &handled) == 0);
	CHECK(handled == 1);
	raw_read(cd, aoff, got);
	CHECK(memcmp(got, pat, BS) == 0);
	raw_read(d, off, got);
	CHECK(memcmp(got, pat, BS) == 0);
	for (i = 0; i < n; i++) {
		if (i == 2)
			continue;
		raw_read(cd, fs->fs_disks[cd].fd_part_off +
		    (cr->cr_pos + i) * BS, got);
		CHECK(memcmp(got, pat, BS) != 0);
	}

	/* Put everything back. */
	*cr = save;
	raw_write(cd, aoff, sarea);
	raw_write(d, off, sdev);
	all_ok(fs, "multiext");
	vibefs_fs_close(fs);
	CHECK(fs_problems() == 0);
}

/*
 * The last region has to hold the second copy as well as what it holds
 * anyway. With one region (region 0 is the last), the size is exactly
 * what the system files, a data block and the copy need: the number of
 * heartbeat slots moves the line one block at a time.
 */
#define DIV_UP(a, b)	(((a) + (b) - 1) / (b))
/* The smallest journal that opens: these images have a few MiB. */
#define EDGE_JOURNAL	8

static int
edge_fits(uint64_t region, uint32_t full, uint64_t dpb, uint32_t hb,
    int with_copy)
{
	/*
	 * The same plan as mkfs, with one region and one disk: header and
	 * bitmap, map of the disk, chunk 0, map block, map index, free
	 * summary, device table, three tables of one block, heartbeat,
	 * journal. The second copy of the map of the disk ends the region.
	 */
	uint64_t mapb = vibefs_dmap_initial(1);
	uint64_t nfsum = region / 256 < 1 ? 1 :
	    region / 256 > 32 ? 32 : region / 256;
	uint64_t end = 1 + vibefs_bitmap_blocks(full) + mapb +
	    VIBEFS_INODE_GROUP_BLOCKS + 1 + VIBEFS_IMAP_IDX_BLOCKS +
	    nfsum + NDEVS_BLOCKS + 3 + hb + EDGE_JOURNAL;
	/* The second copy: inode block, devices, map index. */
	unsigned copy = VIBEFS_SINO_BLOCKS + NDEVS_BLOCKS +
	    VIBEFS_IMAP_IDX_BLOCKS;

	/* The other copy of the map block goes right before it. */
	return DIV_UP(end, dpb) * dpb + dpb + (with_copy ? copy + 1 : 0) +
	    mapb <= region;
}

static void
edge_image(uint64_t size)
{
	const char *dir = getenv("TMPDIR");

	timg_close(&ti);
	if (dir == NULL || strlen(dir) > 100)
		dir = "/tmp";
	memset(&ti, 0, sizeof(ti));
	ti.n = 1;
	snprintf(ti.path[0], sizeof(ti.path[0]), "%s/vibefs-edge-%ld-0", dir,
	    (long)getpid());
	unlink(ti.path[0]);
	CHECK(vibefs_user_image_create(ti.path[0], size) == 0);
	ti.w[0] = wdev_open(ti.path[0], 512);
	CHECK(ti.w[0] != NULL);
	if (ti.w[0] == NULL)
		exit(1);
	ti.dev[0] = &ti.w[0]->w_dev;
}

static void
t_mkfs_edge(unsigned dshift)
{
	struct vibefs_mkfs_params p;
	struct vibefs_mkfs_result res;
	struct vibefs_mkfs_disk md;
	uint64_t mib, dpb = 1ull << (dshift - 12);
	uint32_t full, hb, lo;
	int sizes = 0, edges = 0;

	memset(&ti, 0, sizeof(ti));
	vibefs_mkfs_defaults(&p);
	p.mp_name = "test";
	p.mp_region_shift = 28;
	p.mp_data_shift = dshift;
	p.mp_journal_blocks = EDGE_JOURNAL;
	p.mp_journal_small = 1;
	full = 1u << (p.mp_region_shift - VIBEFS_META_SHIFT);
	for (mib = 2; mib <= 12; mib++) {
		uint64_t region;

		edge_image(mib * MIB);
		if (vibefs_mkfs_layout(&p, ti.dev[0], &md, msg, sizeof(msg)) !=
		    0 || md.md_nregions != 1)
			continue;
		region = md.md_last_blocks;
		sizes++;
		/* The largest number of slots that fits, by the formula. */
		for (hb = 1; hb + 1 < VIBEFS_MKFS_HB_SLOTS_MAX &&
		    edge_fits(region, full, dpb, hb + 1, 1); hb++)
			;
		if (!edge_fits(region, full, dpb, hb, 1) ||
		    hb + 1 >= VIBEFS_MKFS_HB_SLOTS_MAX)
			continue;	/* no line to test on this size */
		edges++;
		/* Every side of the line. */
		for (lo = hb > 4 ? hb - 4 : 1; lo <= hb + 6; lo++) {
			int fits = edge_fits(region, full, dpb, lo, 1), error;

			edge_image(mib * MIB);
			p.mp_hb_slots = lo;
			memset(&res, 0, sizeof(res));
			msg[0] = '\0';
			error = vibefs_mkfs(&p, ti.dev, 1, &res, msg,
			    sizeof(msg));
			if (fits) {
				if (error != 0)
					fprintf(stderr, "edge: %u MiB, %u slots, "
					    "should fit: %s\n", (unsigned)mib, lo,
					    msg);
				CHECK(error == 0);
				if (error == 0) {
					CHECK(res.mr_nregions == 1);
					if (fs_problems() != 0)
						fprintf(stderr, "edge: %u MiB, %u "
						    "slots:\n%s", (unsigned)mib, lo,
						    probs);
					CHECK(fs_problems() == 0);
				}
			} else {
				if (error != ENOSPC)
					fprintf(stderr, "edge: %u MiB, %u slots, "
					    "should not fit (error %d)\n",
					    (unsigned)mib, lo, error);
				CHECK(error == ENOSPC);
				/* Fits without the copy: it is the copy. */
				if (edge_fits(region, full, dpb, lo, 0))
					CHECK(strstr(msg, "second copy") != NULL);
			}
		}
	}
	CHECK(sizes > 0);
	CHECK(edges > 0);
	timg_close(&ti);
}

static void
run_cfg(const struct cfg *c)
{
	printf("  %s\n", c->name);
	timg_make_ex(&ti, "crit", c->n, c->size, 0, c->dshift);
	t_layout(c);
	timg_close(&ti);

	timg_make_ex(&ti, "crit", c->n, c->size, 0, c->dshift);
	t_single(c);
	timg_close(&ti);

	timg_make_ex(&ti, "crit", c->n, c->size, 0, c->dshift);
	t_both(c);
	timg_close(&ti);

	timg_make_ex(&ti, "crit", c->n, c->size, 0, c->dshift);
	t_units(c);
	timg_close(&ti);

	timg_make_ex(&ti, "crit", c->n, c->size, 0, c->dshift);
	t_crash(c);
	timg_close(&ti);

	timg_make_ex(&ti, "crit", c->n, c->size, 0, c->dshift);
	t_identity(c);
	timg_close(&ti);

	timg_make_ex(&ti, "crit", c->n, c->size, 0, c->dshift);
	t_order(c);
	timg_close(&ti);

	timg_make_ex(&ti, "crit", c->n, c->size, 0, c->dshift);
	t_runs(c);
	timg_close(&ti);

	timg_make_ex(&ti, "crit", c->n, c->size, 0, c->dshift);
	t_ops(c);
	timg_close(&ti);

	timg_make_ex(&ti, "crit", c->n, c->size, 0, c->dshift);
	t_degraded(c);
	timg_close(&ti);

	timg_make_ex(&ti, "crit", c->n, c->size, 0, c->dshift);
	t_sb(c);
	timg_close(&ti);

	timg_make_ex(&ti, "crit", c->n, c->size, 0, c->dshift);
	t_sbino(c);
	timg_close(&ti);

	timg_make_ex(&ti, "crit", c->n, c->size, 0, c->dshift);
	t_sbmember(c);
	timg_close(&ti);

	timg_make_ex(&ti, "crit", c->n, c->size, 0, c->dshift);
	t_sysino(c);
	timg_close(&ti);

	timg_make_ex(&ti, "crit", c->n, c->size, 0, c->dshift);
	t_lost(c);
	timg_close(&ti);

	timg_make_ex(&ti, "crit", c->n, c->size, 0, c->dshift);
	t_limits(c);
	timg_close(&ti);

	timg_make_ex(&ti, "crit", c->n, c->size, 0, c->dshift);
	t_neighbours(c);
	timg_close(&ti);

	timg_make_ex(&ti, "crit", c->n, c->size, 0, c->dshift);
	t_multiext(c);
	timg_close(&ti);
}

int
main(void)
{
	size_t i;

	vibefs_user_log_level = -1;
	for (i = 0; i < NCFG; i++)
		run_cfg(&cfgs[i]);
	t_mkfs_edge(12);
	t_mkfs_edge(16);
	return TEST_DONE("test_crit");
}
