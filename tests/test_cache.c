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
 * The metadata cache against a fresh 64 MiB image: blocks and inodes
 * in and out, versions and checksums on the way to the disk, damaged
 * blocks kept out, eviction, write errors, the background writer, the
 * B+ tree on top of it, and several threads at once.
 *
 * Scratch blocks come from region 0 above SCRATCH, checked free in the
 * bitmap first; nothing points to them, so the file system stays valid.
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vibefs_btree.h"
#include "vibefs_cache.h"
#include "vibefs_user.h"
#include "vibefs_fsread.h"
#include "vibefs_journal.h"
#include "vibefs_meta.h"

#include "vibefs_test.h"
#include "vibefs_testimg.h"

#define SCRATCH		3000		/* first scratch block, past the journal */
#define NSCRATCH	6000
#define ROOT_INO	VIBEFS_SINO_ROOT
#define RS		VIBEFS_INO_SLOT(VIBEFS_SINO_ROOT)
/* Inode k of the block of the root, which is block 13 of region 0. */
#define BLK5_INO(k)	(VIBEFS_INODES_PER_BLOCK + (k))
#define OWNER		0x777

static struct timg ti;
static struct vibefs_fs *fs;
static struct vibefs_journal *jn;

static vibefs_baddr_t
sa(uint32_t i)
{
	return vibefs_baddr(0, SCRATCH + i);
}

static void
fs_up(void)
{
	char msg[256];

	CHECK(vibefs_fs_open(ti.dev, 1, &fs, msg, sizeof(msg)) == 0);
	CHECK(vibefs_journal_open(fs, &jn) == 0);
}

static struct vibefs_cache *
cache_new(uint64_t blocks, uint64_t interval, int rdonly)
{
	struct vibefs_cache_params p;
	struct vibefs_cache *c = NULL;

	memset(&p, 0, sizeof(p));
	p.cp_bytes = blocks * VIBEFS_META_SIZE;
	p.cp_interval_ns = interval;
	p.cp_rdonly = rdonly;
	p.cp_journal = rdonly ? NULL : jn;
	CHECK(vibefs_cache_create(fs, &p, &c) == 0);
	return c;
}

/* A node-like block: header, then bytes from seed. */
static void
make_block(uint8_t *b, vibefs_baddr_t addr, uint64_t version, uint32_t seed)
{
	unsigned i;

	memset(b, 0, VIBEFS_META_SIZE);
	vibefs_hdr_init((struct vibefs_hdr *)(void *)b, VIBEFS_MAGIC_BTNODE,
	    addr, version, &fs->fs_meta, OWNER, VIBEFS_T_EXTENTS, 0);
	for (i = VIBEFS_HDR_SIZE; i < VIBEFS_META_SIZE; i++) {
		seed = seed * 1103515245u + 12345u;
		b[i] = (uint8_t)(seed >> 16);
	}
}

static int
same_payload(const uint8_t *a, const uint8_t *b)
{
	return memcmp(a + VIBEFS_HDR_SIZE, b + VIBEFS_HDR_SIZE,
	    VIBEFS_PAYLOAD_SIZE) == 0;
}

static uint64_t
version_of(const uint8_t *b)
{
	return vibefs_le64_get(&((const struct vibefs_hdr *)(const void *)b)->
	    h_version);
}

/* The on-disk block is sealed, with this version and payload. */
static int
on_disk(vibefs_baddr_t addr, uint64_t version, const uint8_t *want)
{
	uint8_t b[VIBEFS_META_SIZE];

	if (vibefs_fs_read(fs, addr, b) != 0)
		return 0;
	return vibefs_hdr_check(b, fs->fs_seed, VIBEFS_MAGIC_BTNODE, addr,
	    &fs->fs_meta) == VIBEFS_CHK_OK && version_of(b) == version &&
	    (want == NULL || same_payload(b, want));
}

static void
test_scratch_free(void)
{
	struct vibefs_bitmap_block bm;
	uint32_t i, bad = 0;

	CHECK(vibefs_fs_read(fs, vibefs_baddr(0, 1), &bm) == 0);
	for (i = 0; i < NSCRATCH; i++)
		if (vibefs_bitmap_test(&bm, SCRATCH + i))
			bad++;
	CHECK(bad == 0);
}

static void
test_blocks(void)
{
	struct vibefs_cache *c = cache_new(64, 0, 0);
	struct vibefs_cache_stats st;
	uint8_t w[VIBEFS_META_SIZE], r[VIBEFS_META_SIZE], d[VIBEFS_META_SIZE];
	unsigned fl;

	/* In and back out, not on the disk until synced. */
	make_block(w, sa(0), 0, 1);
	CHECK(vibefs_cache_write(c, sa(0), w) == 0);
	CHECK(vibefs_cache_read(c, sa(0), VIBEFS_MAGIC_BTNODE, r) == 0);
	CHECK(memcmp(w, r, sizeof(w)) == 0);
	CHECK(!on_disk(sa(0), 1, NULL));
	vibefs_cache_get_stats(c, &st);
	CHECK(st.cs_dirty == 1 && st.cs_writes == 0);
	CHECK(vibefs_cache_read(c, sa(0), VIBEFS_MAGIC_INODE, r) == EBADMSG);

	/* Sync: version 1, sealed, flushed; the cached copy says the same. */
	fl = wdev_flushes(ti.w[0]);
	CHECK(vibefs_cache_sync(c) == 0);
	CHECK(wdev_flushes(ti.w[0]) > fl);
	CHECK(on_disk(sa(0), 1, w));
	CHECK(vibefs_cache_read(c, sa(0), VIBEFS_MAGIC_BTNODE, r) == 0);
	CHECK(version_of(r) == 1);
	vibefs_cache_get_stats(c, &st);
	CHECK(st.cs_dirty == 0 && st.cs_writes == 1);

	/* Changed with the version read: version 2. */
	make_block(w, sa(0), version_of(r), 2);
	CHECK(vibefs_cache_write(c, sa(0), w) == 0);
	CHECK(vibefs_cache_sync(c) == 0);
	CHECK(on_disk(sa(0), 2, w));

	/* A freed block never reaches the disk. */
	make_block(w, sa(1), 0, 3);
	CHECK(vibefs_cache_write(c, sa(1), w) == 0);
	vibefs_cache_forget(c, sa(1));
	CHECK(vibefs_cache_sync(c) == 0);
	CHECK(vibefs_fs_read(fs, sa(1), d) == 0);
	CHECK(!same_payload(d, w));

	/* Damaged on the disk: refused and not kept. */
	make_block(w, sa(2), 5, 4);
	CHECK(vibefs_fs_write(fs, sa(2), w) == 0);	/* not sealed */
	CHECK(vibefs_cache_read(c, sa(2), VIBEFS_MAGIC_BTNODE, r) == EBADMSG);
	vibefs_hdr_seal(w, fs->fs_seed);
	CHECK(vibefs_fs_write(fs, sa(2), w) == 0);
	CHECK(vibefs_cache_read(c, sa(2), VIBEFS_MAGIC_BTNODE, r) == 0);
	CHECK(memcmp(w, r, sizeof(w)) == 0);
	/* Sealed, but written at another address. */
	make_block(w, sa(4), 0, 5);
	vibefs_hdr_seal(w, fs->fs_seed);
	CHECK(vibefs_fs_write(fs, sa(3), w) == 0);
	CHECK(vibefs_cache_read(c, sa(3), VIBEFS_MAGIC_BTNODE, r) == EBADMSG);

	/* An inode block is not a header block, and the other way round. */
	CHECK(vibefs_cache_read(c, vibefs_baddr(0, 13), VIBEFS_MAGIC_BTNODE,
	    r) != 0);
	vibefs_cache_destroy(c);

	/* Read-only. */
	c = cache_new(64, 0, 1);
	CHECK(vibefs_cache_write(c, sa(0), w) == EROFS);
	CHECK(vibefs_cache_read(c, sa(0), VIBEFS_MAGIC_BTNODE, r) == 0);
	CHECK(vibefs_cache_set_rdonly(c, 0) == EROFS);
	vibefs_cache_destroy(c);
	{
		struct vibefs_cache_params p;

		memset(&p, 0, sizeof(p));
		c = NULL;
		CHECK(vibefs_cache_create(fs, &p, &c) == EINVAL &&
		    c == NULL);
	}
}

static void
test_inodes(void)
{
	struct vibefs_cache *c = cache_new(64, 0, 0);
	struct vibefs_inode a, b, disk[VIBEFS_INODES_PER_BLOCK];
	struct vibefs_inode before[VIBEFS_INODES_PER_BLOCK];
	vibefs_ino_t ino3 = BLK5_INO(VIBEFS_INO_SLOT(VIBEFS_SINO_ROOT) + 1);
	uint64_t v0;
	int chk;

	CHECK(vibefs_fs_read(fs, vibefs_baddr(0, 13), before) == 0);
	CHECK(vibefs_cache_read_inode(c, ROOT_INO, &a) == 0);
	CHECK(vibefs_fs_read_inode(fs, ROOT_INO, &b, &chk) == 0 &&
	    chk == VIBEFS_CHK_OK);
	CHECK(memcmp(&a, &b, sizeof(a)) == 0);
	v0 = vibefs_le64_get(&a.i_version);

	vibefs_le32_set(&a.i_uid, 4242);
	CHECK(vibefs_cache_write_inode(c, ino3, &a) == EINVAL);	/* i_ino */
	CHECK(vibefs_cache_write_inode(c, ROOT_INO, &a) == 0);
	CHECK(vibefs_cache_read_inode(c, ROOT_INO, &b) == 0);
	CHECK(vibefs_le32_get(&b.i_uid) == 4242);
	CHECK(vibefs_cache_sync(c) == 0);

	/* Only the changed inode moves: new version, sealed. */
	CHECK(vibefs_fs_read(fs, vibefs_baddr(0, 13), disk) == 0);
	CHECK(vibefs_inode_check(&disk[RS], fs->fs_seed, ROOT_INO) ==
	    VIBEFS_CHK_OK);
	CHECK(vibefs_le64_get(&disk[RS].i_version) == v0 + 1);
	CHECK(vibefs_le32_get(&disk[RS].i_uid) == 4242);
	CHECK(memcmp(&disk[0], &before[0], RS * sizeof(disk[0])) == 0);
	CHECK(memcmp(&disk[RS + 1], &before[RS + 1],
	    (7 - RS) * sizeof(disk[0])) == 0);
	CHECK(vibefs_cache_read(c, vibefs_baddr(0, 13), VIBEFS_MAGIC_BTNODE,
	    disk) == EINVAL);
	vibefs_cache_destroy(c);

	/* One damaged inode does not hide the others of its block. */
	disk[RS + 1].i_reserved1[0] ^= 1;
	CHECK(vibefs_fs_write(fs, vibefs_baddr(0, 13), disk) == 0);
	c = cache_new(64, 0, 0);
	CHECK(vibefs_cache_read_inode(c, ino3, &a) == EBADMSG);
	CHECK(vibefs_cache_read_inode(c, BLK5_INO(0), &a) == 0);
	/* Writing it whole repairs it. */
	disk[RS + 1].i_reserved1[0] ^= 1;
	CHECK(vibefs_cache_write_inode(c, ino3, &disk[RS + 1]) == 0);
	CHECK(vibefs_cache_read_inode(c, ino3, &a) == 0);
	CHECK(vibefs_cache_sync(c) == 0);
	CHECK(vibefs_fs_read_inode(fs, ino3, &a, &chk) == 0 &&
	    chk == VIBEFS_CHK_OK);
	vibefs_cache_destroy(c);
}

/*
 * Dirty blocks leave only through a transaction: a cache full of them
 * grows.  Once on the disk they make room for others.
 */
static void
test_eviction(void)
{
	struct vibefs_cache *c = cache_new(VIBEFS_CACHE_BLOCKS_MIN, 0, 0);
	struct vibefs_cache_stats st;
	uint8_t w[VIBEFS_META_SIZE], r[VIBEFS_META_SIZE];
	uint32_t i, bad = 0;

	for (i = 100; i < 1100; i++) {
		make_block(w, sa(i), 0, i);
		CHECK(vibefs_cache_write(c, sa(i), w) == 0);
	}
	vibefs_cache_get_stats(c, &st);
	CHECK(st.cs_blocks == 1000 && st.cs_writes == 0);
	CHECK(st.cs_evictions == 0);
	CHECK(vibefs_cache_sync(c) == 0);
	for (i = 100; i < 1100; i++) {
		make_block(w, sa(i), 0, i);
		if (!on_disk(sa(i), 1, w))
			bad++;
	}
	CHECK(bad == 0);
	/* Clean: the next ones take their buffers. */
	for (i = 1100; i < 1800; i++) {
		make_block(w, sa(i), 0, i);
		CHECK(vibefs_cache_write(c, sa(i), w) == 0);
		if (i % 100 == 99)
			CHECK(vibefs_cache_sync(c) == 0);
	}
	vibefs_cache_get_stats(c, &st);
	CHECK(st.cs_evictions > 0);
	for (i = 100; i < 1800; i++) {
		make_block(w, sa(i), 0, i);
		if (vibefs_cache_read(c, sa(i), VIBEFS_MAGIC_BTNODE, r) != 0 ||
		    !same_payload(w, r))
			bad++;
	}
	CHECK(bad == 0);
	vibefs_cache_destroy(c);
}

/* A sealed block on the disk, for reads that do not go through writes. */
static void
disk_block(uint32_t i)
{
	uint8_t w[VIBEFS_META_SIZE];

	make_block(w, sa(i), 1, i);
	vibefs_hdr_seal(w, fs->fs_seed);
	CHECK(vibefs_fs_write(fs, sa(i), w) == 0);
}

static int
cread(struct vibefs_cache *c, uint32_t i)
{
	uint8_t r[VIBEFS_META_SIZE];

	return vibefs_cache_read(c, sa(i), VIBEFS_MAGIC_BTNODE, r);
}

static uint64_t
disk_reads(struct vibefs_cache *c)
{
	struct vibefs_cache_stats st;

	vibefs_cache_get_stats(c, &st);
	return st.cs_reads;
}

/*
 * 2Q with 64 blocks of room: 16 on probation, 32 ghosts. Blocks used
 * again after leaving probation outlive a pass over many others, each of
 * them used 8 times in a row.
 */
static void
test_scan(void)
{
	struct vibefs_cache *c = cache_new(64, 0, 1);
	uint32_t i, j, bad = 0;
	uint64_t r0;

	for (i = 100; i < 400; i++)
		disk_block(i);
	/* 0 to 7 hot: read, pushed out by 64 others, read again. */
	for (i = 100; i < 108; i++)
		bad += cread(c, i) != 0;
	for (i = 108; i < 172; i++)
		bad += cread(c, i) != 0;
	r0 = disk_reads(c);
	for (i = 100; i < 108; i++)
		bad += cread(c, i) != 0;
	CHECK(disk_reads(c) == r0 + 8);
	/* Freed and used again: not taken for a block used twice. */
	for (i = 172; i < 236; i++)
		bad += cread(c, i) != 0;
	vibefs_cache_forget(c, sa(172));
	CHECK(cread(c, 172) == 0);

	/* The pass. */
	for (i = 236; i < 400; i++)
		for (j = 0; j < 8; j++)
			bad += cread(c, i) != 0;
	r0 = disk_reads(c);
	for (i = 100; i < 108; i++)
		bad += cread(c, i) != 0;
	CHECK(disk_reads(c) == r0);
	CHECK(cread(c, 172) == 0);
	CHECK(disk_reads(c) == r0 + 1);
	CHECK(bad == 0);
	vibefs_cache_destroy(c);
}

/* Failed writes keep the blocks dirty until a sync goes through. */
static int short_of_memory;

static int
mem_short(void)
{
	return short_of_memory;
}

/* Grows to the ceiling, stops and gives back under pressure, new ceiling. */
static void
test_size(void)
{
	struct vibefs_cache_params p;
	struct vibefs_cache *c = NULL;
	struct vibefs_cache_stats st;
	uint8_t w[VIBEFS_META_SIZE], r[VIBEFS_META_SIZE];
	uint32_t i, bad = 0;

	memset(&p, 0, sizeof(p));
	p.cp_bytes = 512ull * VIBEFS_META_SIZE;
	p.cp_min_bytes = 64ull * VIBEFS_META_SIZE;
	p.cp_rdonly = 1;
	CHECK(vibefs_cache_create(fs, &p, &c) == 0);
	vibefs_user_mem_short_hook = mem_short;
	/* A read-only cache: the ceiling is what was asked for. */
	for (i = 100; i < 400; i++) {
		disk_block(i);
		CHECK(cread(c, i) == 0);
	}
	vibefs_cache_get_stats(c, &st);
	CHECK(st.cs_min == 64 && st.cs_max == 512 && st.cs_bufs == 300);

	/* A round of trimming gives back a step, down to the floor. */
	short_of_memory = 1;
	vibefs_cache_trim(c);
	vibefs_cache_get_stats(c, &st);
	CHECK(st.cs_bufs < 300 && st.cs_bufs >= 64);
	for (i = 0; i < 20; i++)
		vibefs_cache_trim(c);
	vibefs_cache_get_stats(c, &st);
	CHECK(st.cs_bufs == 64 && st.cs_blocks <= 64);

	/* Short of memory: at the floor the cache reuses, not grows. */
	for (i = 100; i < 400; i++) {
		make_block(w, sa(i), 1, i);
		CHECK(vibefs_cache_read(c, sa(i), VIBEFS_MAGIC_BTNODE, r) == 0);
		bad += !same_payload(r, w);
	}
	CHECK(bad == 0);
	vibefs_cache_get_stats(c, &st);
	CHECK(st.cs_bufs == 64);

	short_of_memory = 0;
	for (i = 100; i < 400; i++)
		CHECK(vibefs_cache_read(c, sa(i), VIBEFS_MAGIC_BTNODE, r) == 0);
	vibefs_cache_get_stats(c, &st);
	CHECK(st.cs_bufs > 64);

	/* The ceiling moves on a cache in use, both ways. */
	CHECK(vibefs_cache_set_max(c, 0) == EINVAL);
	CHECK(vibefs_cache_set_max(c, 32ull * VIBEFS_META_SIZE) == 0);
	vibefs_cache_get_stats(c, &st);
	CHECK(st.cs_max == 32 && st.cs_min == 32 && st.cs_bufs == 32);
	CHECK(vibefs_cache_set_max(c, 2048ull * VIBEFS_META_SIZE) == 0);
	/* The floor asked for at the start comes back with the room. */
	vibefs_cache_get_stats(c, &st);
	CHECK(st.cs_min == 64 && st.cs_max == 2048);
	for (i = 100, bad = 0; i < 400; i++) {
		make_block(w, sa(i), 1, i);
		CHECK(vibefs_cache_read(c, sa(i), VIBEFS_MAGIC_BTNODE, r) == 0);
		bad += !same_payload(r, w);
	}
	CHECK(bad == 0);
	vibefs_cache_get_stats(c, &st);
	CHECK(st.cs_bufs == 300);
	vibefs_user_mem_short_hook = NULL;
	vibefs_cache_destroy(c);
}

static void
test_write_errors(void)
{
	struct vibefs_cache *c = cache_new(64, 0, 0);
	struct vibefs_cache_stats st;
	uint8_t w[VIBEFS_META_SIZE];
	uint32_t i;

	for (i = 400; i < 410; i++) {
		make_block(w, sa(i), 0, i);
		CHECK(vibefs_cache_write(c, sa(i), w) == 0);
	}
	wdev_set_fail(ti.w[0], 1);
	CHECK(vibefs_cache_sync(c) == EIO);
	vibefs_cache_get_stats(c, &st);
	CHECK(st.cs_dirty == 10 && st.cs_writes == 0);
	wdev_set_fail(ti.w[0], 0);
	CHECK(vibefs_cache_sync(c) == 0);
	vibefs_cache_get_stats(c, &st);
	CHECK(st.cs_dirty == 0 && st.cs_writes == 10);
	/* The failed attempt raised the version once more. */
	make_block(w, sa(400), 0, 400);
	CHECK(on_disk(sa(400), 2, w));
	vibefs_cache_destroy(c);
}

static void
test_writer(void)
{
	struct vibefs_cache *c = cache_new(64, 20000000u, 0);	/* 20 ms */
	struct vibefs_cache_stats st;
	uint8_t w[VIBEFS_META_SIZE];
	int i;

	CHECK(vibefs_cache_start(c) == 0);
	make_block(w, sa(500), 0, 500);
	CHECK(vibefs_cache_write(c, sa(500), w) == 0);
	for (i = 0; i < 250; i++) {
		vibefs_cache_get_stats(c, &st);
		/* The count drops before the write ends: wait for the write. */
		if (st.cs_dirty == 0 && st.cs_writes >= 1)
			break;
		ti_sleep_ms(20);
	}
	CHECK(st.cs_dirty == 0 && st.cs_writes >= 1);
	CHECK(on_disk(sa(500), 1, w));
	vibefs_cache_stop(c);
	vibefs_cache_destroy(c);
}

/* The B+ tree on the cache, with scratch blocks as its allocator. */
struct salloc {
	uint8_t		used[NSCRATCH];
	unsigned	n;
};

static int
sa_alloc(void *arg, vibefs_baddr_t hint, vibefs_baddr_t *addr)
{
	struct salloc *s = arg;
	uint32_t i;

	(void)hint;
	for (i = 1000; i < NSCRATCH; i++)
		if (!s->used[i]) {
			s->used[i] = 1;
			s->n++;
			*addr = sa(i);
			return 0;
		}
	return ENOSPC;
}

static void
sa_free(void *arg, vibefs_baddr_t addr)
{
	struct salloc *s = arg;
	uint32_t i = vibefs_baddr_block(addr) - SCRATCH;

	CHECK(i < NSCRATCH && s->used[i]);
	s->used[i] = 0;
	s->n--;
}

static void
rec_fill(uint8_t *r, uint64_t key, unsigned size)
{
	unsigned i;

	for (i = 0; i < size; i++)
		r[i] = (uint8_t)(key * 7 + i);
}

struct itctx {
	uint64_t	next;
	unsigned	n, bad;
	uint8_t		want[VIBEFS_BT_RECORD_MAX];
};

static int
it_check(void *arg, uint64_t key, const uint8_t *rec, unsigned size)
{
	struct itctx *x = arg;

	rec_fill(x->want, key, 1 + key % 300);
	if (key != x->next || size != 1 + key % 300 ||
	    memcmp(rec, x->want, size) != 0)
		x->bad++;
	x->next += 3;
	x->n++;
	return 0;
}

static int
v_bad(void *arg, vibefs_baddr_t addr, int chk, const char *why)
{
	(void)addr;
	(void)chk;
	fprintf(stderr, "tree node: %s\n", why);
	(*(unsigned *)arg)++;
	return 0;
}

static void
test_tree(void)
{
	static struct salloc al;
	struct vibefs_cache_store cs;
	struct vibefs_bt_tree t;
	struct vibefs_bt_ctx ctx;
	struct vibefs_bt_visit v;
	struct vibefs_cache *c = cache_new(32, 0, 0);
	struct itctx x;
	uint8_t rec[VIBEFS_BT_RECORD_MAX];
	vibefs_baddr_t root;
	unsigned bad = 0;
	uint64_t k;

	memset(&al, 0, sizeof(al));
	vibefs_cache_store_init(&cs, c, sa_alloc, sa_free, &al);
	memset(&t, 0, sizeof(t));
	t.bt_store = &cs.cs_store;
	t.bt_meta = &fs->fs_meta;
	t.bt_owner = OWNER;
	t.bt_type = VIBEFS_T_EXTENTS;
	for (k = 0; k < 6000; k += 3) {
		rec_fill(rec, k, 1 + k % 300);
		if (vibefs_bt_insert(&t, k, rec, 1 + k % 300) != 0)
			bad++;
	}
	CHECK(bad == 0);
	CHECK(al.n > 32);		/* more nodes than the cache holds */
	CHECK(vibefs_cache_sync(c) == 0);
	root = t.bt_root;
	vibefs_cache_destroy(c);

	/* From the disk: every node sealed, every record there. */
	vibefs_fs_bt_ctx(fs, &ctx, OWNER, VIBEFS_T_EXTENTS);
	memset(&v, 0, sizeof(v));
	v.bv_bad = v_bad;
	v.bv_arg = &bad;
	CHECK(vibefs_bt_walk_block(&ctx, root, &v) == 0);
	CHECK(bad == 0);
	c = cache_new(32, 0, 0);
	cs.cs_cache = c;
	memset(&x, 0, sizeof(x));
	CHECK(vibefs_bt_iterate(&t, 0, it_check, &x) == 0);
	CHECK(x.n == 2000 && x.bad == 0);

	/* Emptied: every block back to the allocator, none left dirty. */
	for (k = 0; k < 6000; k += 3)
		if (vibefs_bt_delete(&t, k) != 0)
			bad++;
	CHECK(bad == 0);
	CHECK(t.bt_root == 0 && al.n == 0);
	CHECK(vibefs_cache_sync(c) == 0);
	vibefs_cache_destroy(c);
}

/* Threads on their own blocks and inodes, a small cache, syncs. */
#define NTHREADS	4

struct worker {
	struct vibefs_cache *c;
	unsigned	id, bad;
	vibefs_thread_t	t;
};

static void
work(void *arg)
{
	struct worker *wk = arg;
	uint8_t w[VIBEFS_META_SIZE], r[VIBEFS_META_SIZE];
	struct vibefs_inode ino;
	vibefs_ino_t in = BLK5_INO(4 + wk->id);
	uint32_t i, round, b;

	for (round = 0; round < 4; round++) {
		for (i = 0; i < 50; i++) {
			b = 1000 + wk->id * 100 + i;
			if (round > 0) {
				/* What the previous round left. */
				make_block(w, sa(b), 0, b * 10 + round - 1);
				if (vibefs_cache_read(wk->c, sa(b),
				    VIBEFS_MAGIC_BTNODE, r) != 0 ||
				    !same_payload(r, w))
					wk->bad++;
			}
			make_block(w, sa(b), round > 0 ? version_of(r) : 0,
			    b * 10 + round);
			if (vibefs_cache_write(wk->c, sa(b), w) != 0)
				wk->bad++;
		}
		if (vibefs_cache_read_inode(wk->c, in, &ino) != 0)
			wk->bad++;
		vibefs_le32_set(&ino.i_gid, wk->id * 100 + round);
		if (vibefs_cache_write_inode(wk->c, in, &ino) != 0)
			wk->bad++;
		if (wk->id == 0 && vibefs_cache_sync(wk->c) != 0)
			wk->bad++;
	}
}

static void
test_threads(void)
{
	struct vibefs_cache *c = cache_new(VIBEFS_CACHE_BLOCKS_MIN, 5000000u,
	    0);
	struct worker wk[NTHREADS];
	struct vibefs_inode ino;
	unsigned i, bad = 0;
	int chk;

	CHECK(vibefs_cache_start(c) == 0);
	for (i = 0; i < NTHREADS; i++) {
		wk[i].c = c;
		wk[i].id = i;
		wk[i].bad = 0;
		CHECK(vibefs_thread_create(&wk[i].t, work, &wk[i], "w") == 0);
	}
	for (i = 0; i < NTHREADS; i++) {
		vibefs_thread_join(&wk[i].t);
		bad += wk[i].bad;
	}
	CHECK(bad == 0);
	vibefs_cache_stop(c);
	CHECK(vibefs_cache_sync(c) == 0);
	vibefs_cache_destroy(c);
	for (i = 0; i < NTHREADS; i++) {
		CHECK(vibefs_fs_read_inode(fs, BLK5_INO(4 + i), &ino,
		    &chk) == 0 && chk == VIBEFS_CHK_OK);
		CHECK(vibefs_le32_get(&ino.i_gid) == i * 100 + 3);
	}
}

int
main(void)
{
	timg_make(&ti, "test-cache", 1, 64 * TI_MIB, 1);
	fs_up();
	test_scratch_free();
	test_blocks();
	test_inodes();
	test_eviction();
	test_scan();
	test_size();
	test_write_errors();
	test_writer();
	test_tree();
	test_threads();
	vibefs_journal_close(jn);
	vibefs_fs_close(fs);
	timg_close(&ti);
	return TEST_DONE("test_cache");
}
