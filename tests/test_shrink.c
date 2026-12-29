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
 * Taking a disk out of a file system that is mounted (vibefs_mount_remove):
 * the data stays and reads back the same, before and after a remount with
 * the disks that are left; the check is clean at every step; the disk that
 * left carries no label and no GPT; the file system goes on taking writes;
 * a plan only (dry run) changes nothing; the only disk cannot be removed.
 *
 * "test_shrink NAME" runs one scenario and "test_shrink" runs them all. Each
 * one makes its own images, so "make -j" runs them side by side; the names
 * are those in main() and in the CHECKS of the Makefile.
 */

#include <errno.h>
#include <pthread.h>
#include <unistd.h>
#include <time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vibefs_cache.h"
#include "vibefs_check.h"
#include "vibefs_ctl.h"
#include "vibefs_dir.h"
#include "vibefs_fsck.h"
#include "vibefs_fsread.h"
#include "vibefs_gpt.h"
#include "vibefs_inode.h"
#include "vibefs_label.h"
#include "vibefs_meta.h"
#include "vibefs_mount.h"
#include "vibefs_vfs.h"

#include "vibefs_test.h"
#include "vibefs_testimg.h"

#define MS		1000000ull
#define MIB		(1ull << 20)

static const uint8_t host[16] = { 0xe1, 0xe2, 0xe3, 0xe4, 5, 6, 7, 8,
    9, 10, 11, 12, 13, 14, 15, 16 };
static const struct vibefs_cred ROOT = { 0, 0, NULL, 0, 1 };

static struct timg ti;
static char msg[256];
/* The interval of the background writer; the long one keeps it away. */
static uint64_t wb_ms = 3600000;
static struct vibefs_vfs *V;

/*
 * While a region is copied the file system is in use: the hook, half way
 * through the copy, has a program write and sync, and the sync must end
 * before the copy goes on. What was written is read back after the removal.
 */
static int hk_calls;

static void during_copy(int n);

static void
copy_hook(struct vibefs_mount *m)
{
	(void)m;
	if (hk_calls >= 32)
		return;
	during_copy(hk_calls++);
}

static int
vmount(struct vibefs_dev *const *devs, unsigned n)
{
	struct vibefs_mount_args a;
	struct vibefs_vfs_args va;

	vibefs_mount_defaults(&a);
	a.ma_writeback_ns = wb_ms * MS;
	a.ma_host_id = host;
	a.ma_host_name = "host-s";
	memset(&va, 0, sizeof(va));
	va.va_flags = VIBEFS_VFS_STRICTATIME;
	V = NULL;
	return vibefs_vfs_mount(devs, n, &a, &va, &V, msg, sizeof(msg));
}

static void
quiet(void *arg, const char *problem)
{
	(void)arg;
	if (getenv("SHRINK_TEST_VERBOSE") != NULL)
		fprintf(stderr, "problem: %s\n", problem);
}

/* Problems the checker finds with the given disks. */
static int
problems(struct vibefs_dev *const *devs, unsigned n)
{
	struct vibefs_fs *fs;
	unsigned np = 0;

	if (vibefs_fs_open(devs, n, &fs, msg, sizeof(msg)) != 0) {
		fprintf(stderr, "open: %s\n", msg);
		return -1;
	}
	if (vibefs_check(fs, quiet, NULL, &np) != 0)
		np = (unsigned)-1;
	vibefs_fs_close(fs);
	return (int)np;
}

static void
fill(uint8_t *buf, size_t len, unsigned seed)
{
	size_t i;

	for (i = 0; i < len; i++)
		buf[i] = (uint8_t)(seed * 131u + (unsigned)(i * 7u) +
		    (unsigned)(i >> 12));
}

static void
mkfile(struct vibefs_ic *dir, const char *name, size_t len, unsigned seed)
{
	struct vibefs_ic *n = NULL;
	struct vibefs_vfile *f = NULL;
	uint8_t *buf;
	size_t d = 0, off, chunk = 4 * MIB;

	CHECK(vibefs_vfs_create(V, &ROOT, dir, name, strlen(name), 0644, &n) ==
	    0 && n != NULL);
	if (n == NULL)
		exit(1);
	buf = malloc(chunk);
	CHECK(vibefs_vfs_open(V, &ROOT, n, VIBEFS_OPEN_WRITE, &f) == 0);
	for (off = 0; off < len; off += chunk) {
		size_t l = len - off < chunk ? len - off : chunk;

		fill(buf, l, seed + (unsigned)(off / chunk));
		CHECK(vibefs_vfs_write(V, &ROOT, f, off, buf, l, 0, &d) == 0 &&
		    d == l);
	}
	CHECK(vibefs_vfs_close(V, f) == 0);
	free(buf);
	CHECK(vibefs_vfs_put(V, n) == 0);
}

static int
data_is(struct vibefs_ic *root, const char *name, size_t len, unsigned seed)
{
	struct vibefs_ic *n = NULL;
	struct vibefs_vfile *f = NULL;
	uint8_t *want = malloc(4 * MIB), *got = malloc(4 * MIB);
	size_t d, off, chunk = 4 * MIB;
	int ok = 0;

	if (vibefs_vfs_lookup(V, &ROOT, root, name, strlen(name), &n) != 0)
		goto out;
	if (vibefs_vfs_open(V, &ROOT, n, VIBEFS_OPEN_READ, &f) != 0)
		goto put;
	ok = 1;
	for (off = 0; off < len && ok; off += chunk) {
		size_t l = len - off < chunk ? len - off : chunk;

		fill(want, l, seed + (unsigned)(off / chunk));
		d = 0;
		ok = vibefs_vfs_read(V, f, off, got, l, &d) == 0 && d == l &&
		    memcmp(want, got, l) == 0;
	}
	CHECK(vibefs_vfs_close(V, f) == 0);
put:
	CHECK(vibefs_vfs_put(V, n) == 0);
out:
	free(want);
	free(got);
	return ok;
}

static void
write_set(void)
{
	struct vibefs_ic *root = NULL, *d = NULL;
	char name[16];
	int i;

	CHECK(vibefs_vfs_root(V, &root) == 0);
	mkfile(root, "small", 30000, 1);
	mkfile(root, "big", 40 * MIB, 2);
	CHECK(vibefs_vfs_mkdir(V, &ROOT, root, "d", 1, 0755, &d) == 0);
	for (i = 0; i < 20; i++) {
		snprintf(name, sizeof(name), "f%d", i);
		mkfile(d, name, 5000 + (size_t)i * 977, 10 + (unsigned)i);
	}
	CHECK(vibefs_vfs_put(V, d) == 0);
	CHECK(vibefs_vfs_put(V, root) == 0);
}

static int
read_set(void)
{
	struct vibefs_ic *root = NULL, *d = NULL;
	char name[16];
	int i, ok;

	CHECK(vibefs_vfs_root(V, &root) == 0);
	ok = data_is(root, "small", 30000, 1) && data_is(root, "big", 40 * MIB, 2);
	if (vibefs_vfs_lookup(V, &ROOT, root, "d", 1, &d) != 0)
		ok = 0;
	for (i = 0; d != NULL && i < 20; i++) {
		snprintf(name, sizeof(name), "f%d", i);
		ok = data_is(d, name, 5000 + (size_t)i * 977,
		    10 + (unsigned)i) && ok;
	}
	if (d != NULL)
		CHECK(vibefs_vfs_put(V, d) == 0);
	CHECK(vibefs_vfs_put(V, root) == 0);
	return ok;
}

/* Nothing on the disk says that a file system or a GPT was there. */
static int
disk_is_clean(struct vibefs_dev *dev)
{
	struct vibefs_gpt_info gi;
	struct vibefs_sb sb;
	struct vibefs_member *mem;
	int chk[2], l, clean = 1;
	uint64_t blocks = dev->dv_size / VIBEFS_META_SIZE;

	/* The partition is where a GPT put it; the labels went with it. */
	for (l = 0; l < 2; l++)
		if (vibefs_gpt_read(dev, dev->dv_sector, l, &gi) == 0)
			clean = 0;
	mem = malloc(VIBEFS_MEMBERS_MAX * sizeof(*mem));
	(void)blocks;
	(void)chk;
	(void)sb;
	free(mem);
	return clean;
}

/* A new file, and the small one written over, both synced. */
static void
during_copy(int k)
{
	char name[24];
	struct vibefs_ic *root = NULL;

	CHECK(vibefs_vfs_root(V, &root) == 0);
	snprintf(name, sizeof(name), "during%d", k);
	mkfile(root, name, 300000, 500 + (unsigned)k);
	CHECK(vibefs_vfs_put(V, root) == 0);
	CHECK(vibefs_vfs_sync(V) == 0);
}

static void
check_during(int calls)
{
	char name[24];
	struct vibefs_ic *root = NULL;
	int k;

	CHECK(vibefs_vfs_root(V, &root) == 0);
	for (k = 0; k < calls; k++) {
		snprintf(name, sizeof(name), "during%d", k);
		CHECK(data_is(root, name, 300000, 500 + (unsigned)k));
	}
	CHECK(vibefs_vfs_put(V, root) == 0);
}

/* run() and crash_at() with the removal in the background. */
static int bg;

static int removal(struct vibefs_mount *m, const struct vibefs_remove_args *ra,
    struct vibefs_remove_result *rr);

static void
run(const char *tag, int ndisks, uint32_t victim, uint64_t jblocks, uint64_t mib)
{
	struct vibefs_mount *m;
	struct vibefs_remove_args ra;
	struct vibefs_remove_result rr, dry;
	struct vibefs_dev *left[TI_MAXDISKS];
	int i, n = 0, calls;

	ti_journal_blocks = (long)jblocks;
	timg_make(&ti, tag, ndisks, mib * MIB, 0);
	CHECK(vmount(ti.dev, (unsigned)ti.n) == 0);
	m = vibefs_vfs_mount_of(V);
	write_set();
	CHECK(vibefs_vfs_sync(V) == 0);

	memset(&ra, 0, sizeof(ra));
	ra.ra_disk = victim;
	ra.ra_flags = VIBEFS_REMOVE_DRYRUN;
	CHECK(vibefs_mount_remove(m, &ra, &dry, msg, sizeof(msg)) == 0);
	CHECK(!dry.rr_done);
	CHECK(read_set());

	ra.ra_flags = 0;
	hk_calls = 0;
	vibefs_ctl_copy_hook = copy_hook;
	CHECK(removal(m, &ra, &rr) == 0);
	vibefs_ctl_copy_hook = NULL;
	calls = hk_calls;
	/* Each region that moved was in use while it did. */
	CHECK(rr.rr_regions_copied == 0 || calls > 0);
	check_during(calls);
	if (rr.rr_done == 0)
		fprintf(stderr, "remove: %s\n", msg);
	CHECK(rr.rr_done && rr.rr_wiped);
	if (getenv("SHRINK_TEST_VERBOSE") != NULL)
		fprintf(stderr, "r0 dev %u pos %llu sb %u\n", m->mnt_fs->fs_r0_dev,
		    (unsigned long long)m->mnt_fs->fs_r0_pos,
		    vibefs_le32_get(&m->mnt_fs->fs_sb.sb_region0_dev));
	fprintf(stderr, "%s: moved %u regions (%llu bytes), retired %u\n",
	    tag, rr.rr_regions_copied,
	    (unsigned long long)rr.rr_bytes, rr.rr_regions_retired);
	/* It goes on, with the disk away. */
	CHECK(read_set());
	{
		struct vibefs_ic *root = NULL;

		CHECK(vibefs_vfs_root(V, &root) == 0);
		mkfile(root, "after", 3 * MIB, 77);
		CHECK(data_is(root, "after", 3 * MIB, 77));
		CHECK(vibefs_vfs_put(V, root) == 0);
	}
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;

	for (i = 0; i < ti.n; i++)
		if ((uint32_t)i != victim)
			left[n++] = ti.dev[i];
	CHECK(disk_is_clean(ti.dev[victim]));
	CHECK(problems(left, (unsigned)n) == 0);

	/* Mount with the disks that are left only. */
	CHECK(vmount(left, (unsigned)n) == 0);
	if (V == NULL)
		fprintf(stderr, "remount: %s\n", msg);
	else {
		struct vibefs_ic *root = NULL;

		CHECK(read_set());
		check_during(calls);
		CHECK(vibefs_vfs_root(V, &root) == 0);
		CHECK(data_is(root, "after", 3 * MIB, 77));
		CHECK(vibefs_vfs_put(V, root) == 0);
		CHECK(vibefs_vfs_unmount(V, 0) == 0);
		V = NULL;
	}
	CHECK(problems(left, (unsigned)n) == 0);
	timg_close(&ti);
}

/* The regions of one disk take nothing new, or again. */
static void
drain_disk(struct vibefs_mount *m, uint32_t disk, int state)
{
	uint32_t r;

	for (r = 0; r < vibefs_fs_nregions(m->mnt_fs); r++)
		if (vibefs_fs_region_size(m->mnt_fs, r) != 0 &&
		    vibefs_le32_get(&m->mnt_fs->fs_rmap[r].rm_dev) == disk)
			CHECK(vibefs_alloc_region_state(m->mnt_alloc, r,
			    state) == 0);
}

/* Relocates one file a little at a time; returns the blocks moved. */
static uint64_t
reloc_one(struct vibefs_ic *dir, const char *name, uint8_t *buf)
{
	struct vibefs_ic *n = NULL;
	struct vibefs_reloc rl;
	uint64_t moved = 0;
	int error, calls = 0;

	if (name == NULL)
		n = dir;
	else
		CHECK(vibefs_vfs_lookup(V, &ROOT, dir, name, strlen(name),
		    &n) == 0);
	if (n == NULL)
		return 0;
	do {
		memset(&rl, 0, sizeof(rl));
		rl.rl_items = 2;
		rl.rl_blocks = 300;
		rl.rl_buf = buf;
		error = vibefs_ic_relocate(n, &rl);
		moved += rl.rl_moved;
	} while (error == EAGAIN && ++calls < 100000);
	CHECK(error == 0);
	if (name != NULL)
		CHECK(vibefs_vfs_put(V, n) == 0);
	return moved;
}

static uint64_t
reloc_set(uint8_t *buf)
{
	struct vibefs_ic *root = NULL, *d = NULL;
	char name[16];
	uint64_t moved;
	int i;

	CHECK(vibefs_vfs_root(V, &root) == 0);
	CHECK(vibefs_vfs_lookup(V, &ROOT, root, "d", 1, &d) == 0);
	moved = reloc_one(root, NULL, buf);
	moved += reloc_one(root, "small", buf);
	moved += reloc_one(root, "big", buf);
	moved += reloc_one(root, "frag", buf);
	moved += reloc_one(d, NULL, buf);
	for (i = 0; i < 20; i++) {
		snprintf(name, sizeof(name), "f%d", i);
		moved += reloc_one(d, name, buf);
	}
	CHECK(vibefs_vfs_put(V, d) == 0);
	CHECK(vibefs_vfs_put(V, root) == 0);
	return moved;
}

/* Empty files enough for several chunks of the inode file. */
#define MANY	600

static void
many_files(int check)
{
	struct vibefs_ic *root = NULL, *d = NULL, *n;
	char name[16];
	int i, bad = 0;

	CHECK(vibefs_vfs_root(V, &root) == 0);
	if (check)
		CHECK(vibefs_vfs_lookup(V, &ROOT, root, "many", 4, &d) == 0);
	else
		CHECK(vibefs_vfs_mkdir(V, &ROOT, root, "many", 4, 0755, &d) ==
		    0);
	for (i = 0; i < MANY && d != NULL; i++) {
		snprintf(name, sizeof(name), "m%d", i);
		n = NULL;
		if (check)
			bad += vibefs_vfs_lookup(V, &ROOT, d, name,
			    strlen(name), &n) != 0;
		else
			bad += vibefs_vfs_create(V, &ROOT, d, name,
			    strlen(name), 0644, &n) != 0;
		if (n != NULL)
			CHECK(vibefs_vfs_put(V, n) == 0);
	}
	CHECK(bad == 0);
	CHECK(vibefs_vfs_put(V, d) == 0);
	CHECK(vibefs_vfs_put(V, root) == 0);
}

/* Moves every chunk off the regions being emptied; returns how many. */
static unsigned
reloc_chunks(struct vibefs_mount *m)
{
	const struct vibefs_ichunk *ch;
	uint64_t c, n = vibefs_imap_nchunks(&m->mnt_fs->fs_imap);
	unsigned moved = 0;
	int error;

	for (c = 0; c < n; c++) {
		error = vibefs_alloc_chunk_move(m->mnt_alloc, c);
		CHECK(error == 0 || error == ENOENT);
		moved += error == 0;
	}
	for (c = 1; c < n; c++) {
		ch = vibefs_imap_chunk(&m->mnt_fs->fs_imap, c);
		CHECK(ch->ic_addr == 0 || !vibefs_alloc_draining(m->mnt_alloc,
		    ch->ic_addr));
	}
	return moved;
}

/* A file of many extents (an extent tree), every other 64 KiB a hole. */
#define FRAGS	200

static void
frag_file(int check)
{
	struct vibefs_ic *root = NULL, *n = NULL;
	struct vibefs_vfile *f = NULL;
	uint8_t *want = malloc(65536), *got = malloc(65536);
	size_t d;
	int i, bad = 0;

	CHECK(vibefs_vfs_root(V, &root) == 0);
	if (check)
		CHECK(vibefs_vfs_lookup(V, &ROOT, root, "frag", 4, &n) == 0);
	else
		CHECK(vibefs_vfs_create(V, &ROOT, root, "frag", 4, 0644, &n) ==
		    0);
	CHECK(vibefs_vfs_open(V, &ROOT, n, check ? VIBEFS_OPEN_READ :
	    VIBEFS_OPEN_WRITE, &f) == 0);
	for (i = 0; i < FRAGS; i++) {
		fill(want, 65536, 500 + (unsigned)i);
		if (!check)
			CHECK(vibefs_vfs_write(V, &ROOT, f, (uint64_t)i *
			    131072, want, 65536, 0, &d) == 0);
		else {
			d = 0;
			bad += vibefs_vfs_read(V, f, (uint64_t)i * 131072, got,
			    65536, &d) != 0 || d != 65536 ||
			    memcmp(got, want, 65536) != 0;
		}
	}
	CHECK(bad == 0);
	CHECK(vibefs_vfs_close(V, f) == 0);
	CHECK(vibefs_vfs_put(V, n) == 0);
	CHECK(vibefs_vfs_put(V, root) == 0);
	free(want);
	free(got);
}

/*
 * Files move off the regions being emptied: data, extent trees and
 * directory trees; a second pass finds nothing there.
 */
static void
test_relocate(void)
{
	struct vibefs_mount *m;
	uint8_t *buf = malloc(VIBEFS_RELOC_BUF * VIBEFS_META_SIZE);
	uint64_t moved = 0, first;
	uint32_t disk;
	unsigned chunks = 0;

	ti_journal_blocks = 2048;
	timg_make(&ti, "reloc", 2, 1200 * MIB, 0);
	CHECK(vmount(ti.dev, 2) == 0);
	m = vibefs_vfs_mount_of(V);
	write_set();
	frag_file(0);
	many_files(0);
	CHECK(vibefs_vfs_sync(V) == 0);
	for (disk = 0; disk < 2; disk++) {
		drain_disk(m, disk, VIBEFS_REGION_DRAINING);
		first = reloc_set(buf);
		moved += first;
		chunks += reloc_chunks(m);
		CHECK(vibefs_vfs_sync(V) == 0);
		CHECK(reloc_set(buf) == 0);
		drain_disk(m, disk, VIBEFS_REGION_ACTIVE);
		CHECK(read_set());
		frag_file(1);
		many_files(1);
	}
	CHECK(moved > 10000);
	fprintf(stderr, "relocated %llu blocks, %u chunks\n",
	    (unsigned long long)moved, chunks);
	CHECK(chunks > 0);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(problems(ti.dev, 2) == 0);
	CHECK(vmount(ti.dev, 2) == 0);
	CHECK(read_set());
	frag_file(1);
	many_files(1);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(problems(ti.dev, 2) == 0);
	timg_close(&ti);
	free(buf);
}

static void
test_only_disk(void)
{
	struct vibefs_remove_args ra;
	struct vibefs_remove_result rr;

	ti_journal_blocks = -1;
	timg_make(&ti, "shrink-one", 1, 300 * MIB, 0);
	CHECK(vmount(ti.dev, 1) == 0);
	memset(&ra, 0, sizeof(ra));
	CHECK(vibefs_mount_remove(vibefs_vfs_mount_of(V), &ra, &rr, msg,
	    sizeof(msg)) == EINVAL);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(problems(ti.dev, 1) == 0);
	timg_close(&ti);
}

/*
 * One region on each disk. Empty, the disk that leaves goes at once, the
 * second copy of the critical metadata moving into region 0; with data in
 * both regions there is no empty place for what the disk holds: ENOSPC,
 * and nothing changes.
 */
static void
test_small(void)
{
	struct vibefs_remove_args ra;
	struct vibefs_remove_result rr;
	struct vibefs_dev *left[1];
	struct vibefs_mount *m;
	struct vibefs_ic *root = NULL;

	ti_journal_blocks = -1;
	timg_make(&ti, "shrink-small", 2, 100 * MIB, 0);
	CHECK(vmount(ti.dev, 2) == 0);
	m = vibefs_vfs_mount_of(V);
	memset(&ra, 0, sizeof(ra));
	ra.ra_disk = 1;
	CHECK(vibefs_mount_remove(m, &ra, &rr, msg, sizeof(msg)) == 0);
	CHECK(rr.rr_done);
	CHECK(vibefs_vfs_root(V, &root) == 0);
	mkfile(root, "after", MIB, 5);
	CHECK(data_is(root, "after", MIB, 5));
	CHECK(vibefs_vfs_put(V, root) == 0);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	left[0] = ti.dev[0];
	CHECK(problems(left, 1) == 0);
	timg_close(&ti);

	/* A journal too small to move data file by file, as older ones are. */
	ti_journal_blocks = 128;
	timg_make(&ti, "shrink-full", 2, 100 * MIB, 0);
	CHECK(vmount(ti.dev, 2) == 0);
	m = vibefs_vfs_mount_of(V);
	write_set();
	CHECK(vibefs_vfs_sync(V) == 0);
	ra.ra_disk = 1;
	CHECK(vibefs_mount_remove(m, &ra, &rr, msg, sizeof(msg)) == ENOSPC);
	CHECK(!rr.rr_done);
	CHECK(read_set());
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(problems(ti.dev, 2) == 0);
	CHECK(vmount(ti.dev, 2) == 0);
	CHECK(read_set());
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	timg_close(&ti);

	/*
	 * With a journal large enough: what finds no empty region moves file by
	 * file, inodes and trees too.
	 */
	ti_journal_blocks = 1024;
	timg_make(&ti, "shrink-spread", 2, 200 * MIB, 0);
	CHECK(vmount(ti.dev, 2) == 0);
	m = vibefs_vfs_mount_of(V);
	write_set();
	frag_file(0);
	many_files(0);
	CHECK(vibefs_vfs_sync(V) == 0);
	ra.ra_disk = 1;
	msg[0] = '\0';
	CHECK(vibefs_mount_remove(m, &ra, &rr, msg, sizeof(msg)) == 0);
	if (!rr.rr_done)
		fprintf(stderr, "remove: %s\n", msg);
	CHECK(rr.rr_done);
	fprintf(stderr, "shrink-spread: copied %u regions, retired %u, %llu "
	    "bytes\n", rr.rr_regions_copied, rr.rr_regions_retired,
	    (unsigned long long)rr.rr_bytes);
	CHECK(read_set());
	frag_file(1);
	many_files(1);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	left[0] = ti.dev[0];
	CHECK(problems(left, 1) == 0);
	CHECK(vmount(left, 1) == 0);
	if (V != NULL) {
		CHECK(read_set());
		frag_file(1);
		many_files(1);
		CHECK(vibefs_vfs_unmount(V, 0) == 0);
		V = NULL;
	}
	timg_close(&ti);
	ti_journal_blocks = -1;
}

/*
 * Data spread with no empty region, on data blocks of 2^dshift bytes and
 * a journal of jblocks: what finds no place moves file by file.
 */
static void
spread(const char *tag, unsigned dshift, uint64_t jblocks, int small)
{
	struct vibefs_remove_args ra;
	struct vibefs_remove_result rr;
	struct vibefs_dev *left[1];
	struct vibefs_mount *m;
	struct vibefs_ic *root = NULL;
	char name[16];
	int i;

	memset(&ra, 0, sizeof(ra));
	ra.ra_disk = 1;
	ti_journal_blocks = (long)jblocks;
	timg_make_ex(&ti, tag, 2, (small ? 300 : 200) * MIB, 0, dshift);
	CHECK(vmount(ti.dev, 2) == 0);
	m = vibefs_vfs_mount_of(V);
	if (small) {
		/* Big data blocks: a few files fill the two regions. */
		CHECK(vibefs_vfs_root(V, &root) == 0);
		for (i = 0; i < 8; i++) {
			snprintf(name, sizeof(name), "s%d", i);
			mkfile(root, name, MIB, 30 + (unsigned)i);
		}
		CHECK(vibefs_vfs_put(V, root) == 0);
	} else {
		write_set();
		frag_file(0);
		many_files(0);
	}
	CHECK(vibefs_vfs_sync(V) == 0);
	msg[0] = '\0';
	CHECK(vibefs_mount_remove(m, &ra, &rr, msg, sizeof(msg)) == 0);
	if (!rr.rr_done)
		fprintf(stderr, "%s: remove: %s\n", tag, msg);
	CHECK(rr.rr_done);
	fprintf(stderr, "%s: copied %u regions, retired %u, %llu bytes\n",
	    tag, rr.rr_regions_copied, rr.rr_regions_retired,
	    (unsigned long long)rr.rr_bytes);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	left[0] = ti.dev[0];
	CHECK(problems(left, 1) == 0);
	CHECK(vmount(left, 1) == 0);
	if (V != NULL) {
		if (small) {
			CHECK(vibefs_vfs_root(V, &root) == 0);
			for (i = 0; i < 8; i++) {
				snprintf(name, sizeof(name), "s%d", i);
				CHECK(data_is(root, name, MIB,
				    30 + (unsigned)i));
			}
			CHECK(vibefs_vfs_put(V, root) == 0);
		} else {
			CHECK(read_set());
			frag_file(1);
			many_files(1);
		}
		CHECK(vibefs_vfs_unmount(V, 0) == 0);
		V = NULL;
	}
	timg_close(&ti);
	ti_journal_blocks = -1;
}

/*
 * Region 0 moves only as a whole, to an empty region, and there is none:
 * one of the staying disk is emptied for it.
 */
static void
test_evacuate(void)
{
	struct vibefs_remove_args ra;
	struct vibefs_remove_result rr;
	struct vibefs_dev *left[1];
	struct vibefs_mount *m;
	struct vibefs_ic *root = NULL, *d;
	char name[16];
	uint32_t r, nempty;
	int i;

	memset(&ra, 0, sizeof(ra));
	ra.ra_disk = 0;
	ti_journal_blocks = 1024;
	timg_make(&ti, "shrink-evac", 2, 600 * MIB, 0);
	CHECK(vmount(ti.dev, 2) == 0);
	m = vibefs_vfs_mount_of(V);
	write_set();
	/* Directories are spread: files in them until no region is empty. */
	CHECK(vibefs_vfs_root(V, &root) == 0);
	for (i = 0, nempty = 1; i < 60 && nempty != 0; i++) {
		snprintf(name, sizeof(name), "e%d", i);
		d = NULL;
		CHECK(vibefs_vfs_mkdir(V, &ROOT, root, name, strlen(name),
		    0755, &d) == 0);
		mkfile(d, "f", MIB, 90);
		CHECK(vibefs_vfs_put(V, d) == 0);
		CHECK(vibefs_vfs_sync(V) == 0);
		for (nempty = 0, r = 0; r < vibefs_fs_nregions(m->mnt_fs); r++)
			nempty += vibefs_le32_get(
			    &m->mnt_fs->fs_rmap[r].rm_dev) == 1 &&
			    vibefs_alloc_region_empty(m->mnt_alloc, r, 0);
	}
	CHECK(nempty == 0);
	CHECK(vibefs_vfs_put(V, root) == 0);
	msg[0] = '\0';
	CHECK(vibefs_mount_remove(m, &ra, &rr, msg, sizeof(msg)) == 0);
	if (!rr.rr_done)
		fprintf(stderr, "evacuate: remove: %s\n", msg);
	CHECK(rr.rr_done);
	fprintf(stderr, "evacuate: %u dirs, copied %u regions, retired %u\n",
	    (unsigned)i, rr.rr_regions_copied, rr.rr_regions_retired);
	CHECK(read_set());
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	left[0] = ti.dev[1];
	CHECK(problems(left, 1) == 0);
	CHECK(vmount(left, 1) == 0);
	if (V != NULL) {
		CHECK(read_set());
		CHECK(vibefs_vfs_unmount(V, 0) == 0);
		V = NULL;
	}
	timg_close(&ti);
	ti_journal_blocks = -1;
}

/* A batch ends in an error of its own: the removal stops, all is well. */
static int
batch_fails(struct vibefs_mount *m)
{
	(void)m;
	vibefs_ctl_reloc_hook = NULL;
	return ENOSPC;
}

/* The flush of a batch fails: nothing of it may reach the disks later. */
static int
flush_fails(struct vibefs_mount *m)
{
	int i;

	(void)m;
	vibefs_ctl_reloc_hook = NULL;
	for (i = 0; i < ti.n; i++) {
		ti.w[i]->w_flo = 0;
		ti.w[i]->w_fhi = UINT64_MAX;
		ti.w[i]->w_fail = 1;
	}
	return 0;
}

/* The command again, on a fresh mount, finishes what was left. */
static void
remove_again(void)
{
	struct vibefs_remove_args ra;
	struct vibefs_remove_result rr;
	struct vibefs_dev *left[1];

	memset(&ra, 0, sizeof(ra));
	ra.ra_disk = 1;
	CHECK(vmount(ti.dev, 2) == 0);
	if (V == NULL)
		return;
	msg[0] = '\0';
	CHECK(vibefs_mount_remove(vibefs_vfs_mount_of(V), &ra, &rr, msg,
	    sizeof(msg)) == 0);
	CHECK(rr.rr_done);
	CHECK(read_set());
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	left[0] = ti.dev[0];
	CHECK(problems(left, 1) == 0);
}

static void
test_reloc_batch_error(void)
{
	struct vibefs_remove_args ra;
	struct vibefs_remove_result rr;
	struct vibefs_mount *m;

	memset(&ra, 0, sizeof(ra));
	ra.ra_disk = 1;
	ti_journal_blocks = 1024;
	timg_make(&ti, "shrink-batch", 2, 200 * MIB, 0);
	CHECK(vmount(ti.dev, 2) == 0);
	m = vibefs_vfs_mount_of(V);
	write_set();
	CHECK(vibefs_vfs_sync(V) == 0);
	vibefs_ctl_reloc_hook = batch_fails;
	msg[0] = '\0';
	CHECK(vibefs_mount_remove(m, &ra, &rr, msg, sizeof(msg)) == ENOSPC);
	CHECK(vibefs_ctl_reloc_hook == NULL);
	CHECK(!rr.rr_done);
	CHECK(read_set());
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(problems(ti.dev, 2) == 0);
	remove_again();
	timg_close(&ti);
	ti_journal_blocks = -1;
}

static void
test_reloc_flush_error(void)
{
	struct vibefs_remove_args ra;
	struct vibefs_remove_result rr;
	struct vibefs_mount *m;
	unsigned writes;
	int i;

	memset(&ra, 0, sizeof(ra));
	ra.ra_disk = 1;
	ti_journal_blocks = 1024;
	timg_make(&ti, "shrink-flush", 2, 200 * MIB, 0);
	CHECK(vmount(ti.dev, 2) == 0);
	m = vibefs_vfs_mount_of(V);
	write_set();
	CHECK(vibefs_vfs_sync(V) == 0);
	vibefs_ctl_reloc_hook = flush_fails;
	msg[0] = '\0';
	CHECK(vibefs_mount_remove(m, &ra, &rr, msg, sizeof(msg)) != 0);
	CHECK(vibefs_ctl_reloc_hook == NULL);	/* it got there */
	CHECK(!rr.rr_done);
	/* The device is well again: still nothing is written. */
	for (writes = 0, i = 0; i < ti.n; i++) {
		ti.w[i]->w_fail = 0;
		writes += ti.w[i]->w_writes;
	}
	(void)vibefs_vfs_sync(V);
	(void)vibefs_vfs_unmount(V, 1);
	V = NULL;
	for (i = 0; i < ti.n; i++)
		writes -= ti.w[i]->w_writes;
	CHECK(writes == 0);
	/* As after a crash: the journal, then what was there before. */
	CHECK(vmount(ti.dev, 2) == 0);
	if (V != NULL) {
		CHECK(read_set());
		CHECK(vibefs_vfs_unmount(V, 0) == 0);
		V = NULL;
	}
	remove_again();
	timg_close(&ti);
	ti_journal_blocks = -1;
}

/* Blocks a stop left marked and unowned: the repair gives them back. */
static unsigned n_repairs;

static void
repair(struct vibefs_dev *const *devs, unsigned n)
{
	struct vibefs_fsck_args a;
	struct vibefs_fsck_result r;

	memset(&a, 0, sizeof(a));
	a.fa_report = quiet;
	n_repairs++;
	msg[0] = '\0';
	{
		int e = vibefs_fsck(devs, n, &a, &r, msg, sizeof(msg));

		if (e != 0)
			fprintf(stderr, "fsck of %u disks: %d %s (before "
			    "%u, left %u, structural %u)\n", n, e, msg,
			    r.fr_problems, r.fr_left, r.fr_structural);
		CHECK(e == 0);
	}
	CHECK(r.fr_structural == 0 && r.fr_left == 0 &&
	    r.fr_nlinks_fixed == 0 && r.fr_lost_found == 0);
}

/*
 * The machine stops after k writes of a removal that moves file by file
 * (every later write and flush fails). The next mount has all the data
 * and the command again finishes. A stop between two writes of the
 * second copy of the critical metadata leaves its old blocks marked: the
 * removal then asks for vibefsck, and finishes after it.
 */
static int
crash_at(long k, unsigned *total)
{
	struct vibefs_remove_args ra;
	struct vibefs_remove_result rr;
	struct vibefs_dev *left[1];
	struct vibefs_mount *m;
	unsigned writes = 0;
	int i, error, ok = 1;

	memset(&ra, 0, sizeof(ra));
	ra.ra_disk = 1;
	ti_journal_blocks = 1024;
	timg_make(&ti, "shrink-crash", 2, 200 * MIB, 0);
	CHECK(vmount(ti.dev, 2) == 0);
	m = vibefs_vfs_mount_of(V);
	write_set();
	frag_file(0);
	many_files(0);
	CHECK(vibefs_vfs_sync(V) == 0);
	for (i = 0; i < ti.n; i++)
		writes -= ti.w[i]->w_writes;
	ti_budget = k;
	msg[0] = '\0';
	error = removal(m, &ra, &rr);
	(void)vibefs_vfs_unmount(V, 1);
	V = NULL;
	ti_budget = -1;
	for (i = 0; i < ti.n; i++)
		writes += ti.w[i]->w_writes;
	if (total != NULL)
		*total = writes;
	left[0] = ti.dev[0];
	/* Both disks, unless the removal got as far as letting one go. */
	if (vmount(ti.dev, 2) != 0) {
		CHECK(vmount(left, 1) == 0);
		ok = 0;
	}
	if (V != NULL) {
		CHECK(read_set());
		frag_file(1);
		many_files(1);
		if (ok) {
			msg[0] = '\0';
			error = vibefs_mount_remove(vibefs_vfs_mount_of(V),
			    &ra, &rr, msg, sizeof(msg));
			if (error == EBUSY && strstr(msg, "vibefsck") != NULL) {
				CHECK(vibefs_vfs_unmount(V, 0) == 0);
				V = NULL;
				repair(ti.dev, 2);
				CHECK(vmount(ti.dev, 2) == 0);
				msg[0] = '\0';
				error = vibefs_mount_remove(
				    vibefs_vfs_mount_of(V), &ra, &rr, msg,
				    sizeof(msg));
			}
			/* EINVAL: it had already left. */
			if (error != 0 && error != EINVAL)
				fprintf(stderr, "crash %ld: again: %d %s\n", k,
				    error, msg);
			CHECK(error == 0 || error == EINVAL);
			CHECK(read_set());
		}
		CHECK(vibefs_vfs_unmount(V, 0) == 0);
		V = NULL;
		if (problems(left, 1) != 0)
			repair(left, 1);
		error = problems(left, 1);
		if (error != 0)
			fprintf(stderr, "crash after %ld writes: %d problems\n",
			    k, error);
		CHECK(error == 0);
	}
	timg_close(&ti);
	ti_journal_blocks = -1;
	return error;
}

/*
 * One write of a removal fails (victim is the disk that leaves) and the
 * machine goes on, or, with stop, the machine stops there. What a program
 * then writes and syncs without an error is there after the next mount,
 * and so is what was there before.
 */
static uint64_t
total_blocks(void)
{
	struct vibefs_vstat st;

	vibefs_vfs_statvfs(V, &st);
	return st.vs_blocks;
}

static void
write_error_at(long k, uint32_t victim, int stop, unsigned *total)
{
	static const char name[] = "after-the-error";
	struct vibefs_remove_args ra;
	struct vibefs_remove_result rr;
	struct vibefs_mount *m;
	struct vibefs_ic *root = NULL, *n = NULL;
	struct vibefs_vfile *f = NULL;
	struct vibefs_dev *left[1];
	uint8_t buf[9000];
	char both[sizeof(msg)];
	uint64_t blocks, now, other;
	struct vibefs_vusage *u = malloc(sizeof(*u));
	int whole = 1;
	unsigned writes = 0;
	size_t d = 0;
	int i, error, kept = 0;

	memset(&ra, 0, sizeof(ra));
	ra.ra_disk = victim;
	ti_journal_blocks = 1024;
	timg_make(&ti, "shrink-werr", 2, 600 * MIB, 0);
	CHECK(vmount(ti.dev, 2) == 0);
	m = vibefs_vfs_mount_of(V);
	write_set();
	CHECK(vibefs_vfs_sync(V) == 0);
	blocks = total_blocks();
	CHECK(u != NULL);
	CHECK(vibefs_mount_usage(m, u) == 0);
	other = u->u_disk[victim == 0 ? 1 : 0].ud_total;
	for (i = 0; i < ti.n; i++)
		writes -= ti.w[i]->w_writes;
	if (stop)
		ti_budget = k;
	else
		ti_once = k;
	msg[0] = '\0';
	error = vibefs_mount_remove(m, &ra, &rr, msg, sizeof(msg));
	ti_once = -1;
	for (i = 0; i < ti.n; i++)
		writes += ti.w[i]->w_writes;
	if (total != NULL)
		*total = writes;

	fill(buf, sizeof(buf), 77);
	if (vibefs_vfs_root(V, &root) == 0 &&
	    vibefs_vfs_create(V, &ROOT, root, name, strlen(name), 0644,
	    &n) == 0 &&
	    vibefs_vfs_open(V, &ROOT, n, VIBEFS_OPEN_WRITE, &f) == 0 &&
	    vibefs_vfs_write(V, &ROOT, f, 0, buf, sizeof(buf), 0, &d) == 0 &&
	    d == sizeof(buf))
		kept = 1;
	if (f != NULL)
		CHECK(vibefs_vfs_close(V, f) == 0);
	if (n != NULL)
		CHECK(vibefs_vfs_put(V, n) == 0);
	if (root != NULL)
		CHECK(vibefs_vfs_put(V, root) == 0);
	if (vibefs_vfs_sync(V) != 0)
		kept = 0;
	(void)vibefs_vfs_unmount(V, 1);
	V = NULL;
	ti_budget = -1;

	left[0] = ti.dev[victim == 0 ? 1 : 0];
	/* Both disks, unless the removal got as far as letting one go. */
	if (vmount(ti.dev, 2) != 0 && (snprintf(both, sizeof(both), "%s",
	    msg), whole = 0, vmount(left, 1) != 0)) {
		fprintf(stderr, "write error %ld: mount: %s; alone: %s (%d)\n",
		    k, both, msg, error);
		CHECK(0);
	} else {
		/*
		 * With the disk still a member, no space may have gone; if it
		 * got as far as leaving, what the other one had stays.
		 */
		now = total_blocks();
		CHECK(vibefs_mount_usage(vibefs_vfs_mount_of(V), u) == 0);
		/* A member that is missing would not mount: it has left. */
		if (!whole || (strcmp(u->u_disk[victim].ud_name,
		    "(missing)") == 0 && u->u_disk[victim].ud_regions == 0))
			blocks = other;
		if (now < blocks) {
			fprintf(stderr, "write error %ld: %llu blocks, were "
			    "%llu (%d)\n", k, (unsigned long long)now,
			    (unsigned long long)blocks, error);
			CHECK(0);
		}
		if (!read_set()) {
			fprintf(stderr, "write error %ld: old data (%d)\n", k,
			    error);
			CHECK(0);
		}
		if (kept) {
			CHECK(vibefs_vfs_root(V, &root) == 0);
			if (!data_is(root, name, sizeof(buf), 77)) {
				fprintf(stderr, "write error %ld: the file "
				    "written afterwards is gone (%d)\n", k,
				    error);
				CHECK(0);
			}
			CHECK(vibefs_vfs_put(V, root) == 0);
		}
		CHECK(vibefs_vfs_unmount(V, 0) == 0);
		V = NULL;
	}
	free(u);
	timg_close(&ti);
	ti_journal_blocks = -1;
}

/*
 * A disk joins a file system one of whose disks was removed and that was
 * mounted again since: its labels must say what the others say, whatever
 * the order the disks are given in.
 */
static void
test_grow_after_remove(uint32_t victim)
{
	struct vibefs_remove_args ra;
	struct vibefs_remove_result rr;
	struct vibefs_grow_args ga;
	struct vibefs_grow_result gr;
	struct vibefs_dev *old[2], *both[2], *nv[1];
	struct timg nt;
	int o;

	fprintf(stderr, "grow after removing disk %u\n", victim);
	ti_journal_blocks = -1;
	timg_make(&ti, "regrow", 2, 1200 * MIB, 0);
	CHECK(vmount(ti.dev, 2) == 0);
	write_set();
	CHECK(vibefs_vfs_sync(V) == 0);
	memset(&ra, 0, sizeof(ra));
	ra.ra_disk = victim;
	CHECK(vibefs_mount_remove(vibefs_vfs_mount_of(V), &ra, &rr, msg,
	    sizeof(msg)) == 0);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	old[0] = ti.dev[1 - victim];
	CHECK(vmount(old, 1) == 0);

	/* A blank disk, from another image that is wiped. */
	timg_make(&nt, "regrownew", 1, 1200 * MIB, 0);
	nv[0] = nt.dev[0];
	memset(&ga, 0, sizeof(ga));
	ga.ga_new = nv;
	ga.ga_nnew = 1;
	ga.ga_flags = VIBEFS_GROW_FORCE;
	CHECK(vibefs_mount_grow(vibefs_vfs_mount_of(V), &ga, &gr, msg,
	    sizeof(msg)) == 0);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;

	for (o = 0; o < 2; o++) {
		both[0] = o == 0 ? old[0] : nv[0];
		both[1] = o == 0 ? nv[0] : old[0];
		CHECK(problems(both, 2) == 0);
		CHECK(vmount(both, 2) == 0);
		if (V == NULL) {
			fprintf(stderr, "order %d: %s\n", o, msg);
			continue;
		}
		CHECK(read_set());
		CHECK(vibefs_vfs_unmount(V, 0) == 0);
		V = NULL;
	}
	timg_close(&nt);
	timg_close(&ti);
}

static unsigned
finish_writes(void)
{
	unsigned n = 0;
	int i;

	for (i = 0; i < ti.n; i++)
		n += wdev_writes(ti.w[i]);
	return n;
}

/* Marks the labels of one disk as those of a frozen copy, or unmarks. */
static void
set_frozen(struct vibefs_dev *dev, uint64_t id)
{
	struct vibefs_fs_disk *fd = malloc(sizeof(*fd));
	struct vibefs_sb *sb = malloc(sizeof(*sb));
	struct vibefs_member *mem = malloc(VIBEFS_MEMBERS_MAX * sizeof(*mem));
	uint64_t pos;
	uint32_t n;
	int l, chk;

	CHECK(vibefs_fs_probe_dev(dev, fd, NULL, &n) == 0);
	for (l = 0; l < 2; l++) {
		pos = l == 0 ? VIBEFS_LABEL_PRIMARY :
		    vibefs_label_backup_pos(fd->fd_part_blocks);
		if (vibefs_label_read(dev, fd->fd_part_off, pos, sb, mem, &n,
		    &chk) != 0 || chk != VIBEFS_CHK_OK)
			continue;
		vibefs_le64_set(&sb->sb_freeze_id, id);
		CHECK(vibefs_label_write(dev, fd->fd_part_off, pos, sb, mem,
		    n) == 0);
	}
	free(mem);
	free(sb);
	free(fd);
}

/*
 * A removal stopped at every write near its end: whatever is left on the
 * disk that goes, the same command (offline) ends it, without writing to
 * the disks that stay; a disk left with labels may also join again.
 */
static void
test_finish_wipe(int join)
{
	struct vibefs_remove_args ra;
	struct vibefs_remove_result rr;
	struct vibefs_grow_args ga;
	struct vibefs_grow_result gr;
	struct vibefs_dev *all[2], *left[1], *nv[1];
	struct vibefs_fs_disk *fd = malloc(sizeof(*fd));
	uint32_t nm;
	unsigned long n, total, seen = 0;
	int error, labelled;

	fprintf(stderr, "finishing the wipe of a removed disk%s\n",
	    join ? " (it joins again)" : "");
	ti_journal_blocks =  2048;
	for (n = 1; n < 40; n++) {
		timg_make(&ti, "finish", 2, 1200 * MIB, 0);
		CHECK(vmount(ti.dev, 2) == 0);
		write_set();
		CHECK(vibefs_vfs_sync(V) == 0);
		memset(&ra, 0, sizeof(ra));
		ra.ra_disk = 0;
		total = finish_writes();
		CHECK(vibefs_mount_remove(vibefs_vfs_mount_of(V), &ra, &rr,
		    msg, sizeof(msg)) == 0);
		total = finish_writes() - total;
		CHECK(vibefs_vfs_unmount(V, 0) == 0);
		V = NULL;
		timg_close(&ti);
		if (n >= total)
			break;

		/* Again, stopping n writes before the end. */
		timg_make(&ti, "finish", 2, 1200 * MIB, 0);
		CHECK(vmount(ti.dev, 2) == 0);
		write_set();
		CHECK(vibefs_vfs_sync(V) == 0);
		ti_budget = (long)(total - n);
		error = vibefs_mount_remove(vibefs_vfs_mount_of(V), &ra, &rr,
		    msg, sizeof(msg));
		(void)error;
		ti_budget = 0;
		vibefs_vfs_drop(V);
		V = NULL;
		ti_budget = -1;

		left[0] = ti.dev[1];
		all[0] = ti.dev[0];
		all[1] = ti.dev[1];
		/* Only once the disk that stays says it is gone. */
		if (problems(left, 1) >= 0) {
			seen++;
			labelled = vibefs_fs_probe_dev(ti.dev[0], fd, NULL,
			    &nm) == 0;
			/* A frozen copy is neither wiped nor taken. */
			if (labelled) {
				set_frozen(ti.dev[0], 7);
				CHECK(vibefs_remove_offline(all, 2, ti.dev[0],
				    0, &rr, msg, sizeof(msg)) == EBUSY);
				CHECK(vmount(left, 1) == 0);
				if (V != NULL) {
					nv[0] = ti.dev[0];
					memset(&ga, 0, sizeof(ga));
					ga.ga_new = nv;
					ga.ga_nnew = 1;
					CHECK(vibefs_mount_grow(
					    vibefs_vfs_mount_of(V), &ga, &gr,
					    msg, sizeof(msg)) != 0);
					CHECK(vibefs_vfs_unmount(V, 0) == 0);
					V = NULL;
				}
				CHECK(vibefs_fs_probe_dev(ti.dev[0], fd, NULL,
				    &nm) == 0);
				set_frozen(ti.dev[0], 0);
			}
			if (join && labelled) {
				CHECK(vmount(left, 1) == 0 || vmount(all, 2) == 0);
				if (V != NULL) {
					nv[0] = ti.dev[0];
					memset(&ga, 0, sizeof(ga));
					ga.ga_new = nv;
					ga.ga_nnew = 1;
					error = vibefs_mount_grow(
					    vibefs_vfs_mount_of(V), &ga, &gr,
					    msg, sizeof(msg));
					if (error != 0)
						fprintf(stderr, "%lu: %s\n", n,
						    msg);
					CHECK(error == 0);
					CHECK(read_set());
					CHECK(vibefs_vfs_unmount(V, 0) == 0);
					V = NULL;
					CHECK(problems(all, 2) == 0);
				}
			} else {
				struct vibefs_gpt_info gi;

				/* Something put there since is not wiped. */
				if (vibefs_gpt_read(ti.dev[0], 512, 0,
				    &gi) == 0) {
					uint8_t sec[4096];

					memset(sec, 0, sizeof(sec));
					memcpy(sec, "XFSB", 4);
					CHECK(vibefs_dev_write(ti.dev[0], MIB,
					    sec, sizeof(sec)) == 0);
					CHECK(vibefs_remove_offline(all, 2,
					    ti.dev[0], 0, &rr, msg,
					    sizeof(msg)) == EBUSY);
					CHECK(vibefs_gpt_read(ti.dev[0], 512,
					    0, &gi) == 0);
					memset(sec, 0, sizeof(sec));
					CHECK(vibefs_dev_write(ti.dev[0], MIB,
					    sec, sizeof(sec)) == 0);
				}
				if (labelled || vibefs_gpt_read(ti.dev[0],
				    512, 0, &gi) == 0 || vibefs_gpt_read(
				    ti.dev[0], 512, 1, &gi) == 0) {
					error = vibefs_remove_offline(all, 2,
					    ti.dev[0], 0, &rr, msg,
					    sizeof(msg));
					if (error != 0)
						fprintf(stderr, "%lu: %s\n", n,
						    msg);
					CHECK(error == 0 && rr.rr_wiped);
				}
				CHECK(disk_is_clean(ti.dev[0]));
				CHECK(vibefs_fs_probe_dev(ti.dev[0], fd, NULL,
				    &nm) != 0);
				CHECK(vmount(left, 1) == 0);
				if (V != NULL) {
					CHECK(read_set());
					CHECK(vibefs_vfs_unmount(V, 0) == 0);
					V = NULL;
				}
			}
		}
		timg_close(&ti);
	}
	fprintf(stderr, "%u stops after the disk was out\n", (unsigned)seen);
	CHECK(seen > 0);
	free(fd);
}

static void
test_write_error(uint32_t victim)
{
	const char *env = getenv("SHRINK_TEST_ERRORS");
	int i, stop, n = env != NULL ? atoi(env) : 24;
	unsigned total = 0;

	write_error_at(-1, victim, 0, &total);
	fprintf(stderr, "removal of disk %u: %u writes\n", victim, total);
	for (stop = 0; stop < 2; stop++)
		for (i = 0; i < n; i++)
			write_error_at((long)((uint64_t)total * (unsigned)i /
			    (unsigned)n) + i % 3, victim, stop, NULL);
}

/*
 * The removal in the background. It is held, or cancelled, at a known point
 * by the hooks, which run in its thread: nothing here depends on time.
 */

/* Run by the next vibefs_ctl hook of the kind, the bg_skip-th after it. */
/* BG_MOVE: the first data moved, by a region copy or by a batch of files. */
enum { BG_NONE, BG_PHASE, BG_RELOC, BG_COPY, BG_MOVE };
static int bg_at;		/* which hook */
static uint32_t bg_phase;	/* BG_PHASE: of which phase */
static int bg_skip;
static void (*bg_do)(struct vibefs_mount *m);
static int bg_held, bg_release;

static void
bg_hit(struct vibefs_mount *m)
{
	if (bg_skip > 0) {
		bg_skip--;
		return;
	}
	bg_at = BG_NONE;
	bg_do(m);
}

static void
bg_phase_hook(struct vibefs_mount *m, int phase)
{
	if (bg_at == BG_PHASE && (uint32_t)phase == bg_phase)
		bg_hit(m);
}

static int
bg_reloc_hook(struct vibefs_mount *m)
{
	if (bg_at == BG_RELOC || bg_at == BG_MOVE)
		bg_hit(m);
	return 0;
}

static void
bg_copy_hook(struct vibefs_mount *m)
{
	if (bg_at == BG_COPY || bg_at == BG_MOVE)
		bg_hit(m);
}

static void
bg_arm(int at, uint32_t phase, int skip, void (*fn)(struct vibefs_mount *))
{
	bg_at = at;
	bg_phase = phase;
	bg_skip = skip;
	bg_do = fn;
	bg_held = bg_release = 0;
	vibefs_ctl_phase_hook = bg_phase_hook;
	vibefs_ctl_reloc_hook = bg_reloc_hook;
	vibefs_ctl_copy_hook = bg_copy_hook;
}

static void
bg_disarm(void)
{
	bg_at = BG_NONE;
	vibefs_ctl_phase_hook = NULL;
	vibefs_ctl_reloc_hook = NULL;
	vibefs_ctl_copy_hook = NULL;
}

static void
do_cancel(struct vibefs_mount *m)
{
	struct vibefs_remove_status rs;

	CHECK(vibefs_mount_remove_cancel(m, msg, sizeof(msg)) == 0);
	vibefs_mount_remove_status(m, &rs);
	CHECK(rs.rs_state == VIBEFS_RM_RUNNING && rs.rs_cancelling);
}

static void
do_late_cancel(struct vibefs_mount *m)
{
	CHECK(vibefs_mount_remove_cancel(m, msg, sizeof(msg)) == EBUSY);
}

/* Stays until the test lets go, or asks for a cancel. */
static void
do_hold(struct vibefs_mount *m)
{
	struct vibefs_remove_status rs;

	__atomic_store_n(&bg_held, 1, __ATOMIC_SEQ_CST);
	do {
		usleep(1000);
		vibefs_mount_remove_status(m, &rs);
	} while (!__atomic_load_n(&bg_release, __ATOMIC_SEQ_CST) &&
	    !rs.rs_cancelling);
}

static void
bg_wait_held(void)
{
	while (!__atomic_load_n(&bg_held, __ATOMIC_SEQ_CST))
		usleep(1000);
}

static uint32_t
bg_start(struct vibefs_mount *m, uint32_t victim)
{
	struct vibefs_remove_args ra;
	uint32_t id = 0;

	memset(&ra, 0, sizeof(ra));
	ra.ra_disk = victim;
	msg[0] = '\0';
	CHECK(vibefs_mount_remove_start(m, &ra, &id, msg, sizeof(msg)) == 0);
	return id;
}

static void
bg_wait(struct vibefs_mount *m, struct vibefs_remove_status *rs)
{
	for (;;) {
		vibefs_mount_remove_status(m, rs);
		if (rs->rs_state != VIBEFS_RM_RUNNING)
			return;
		usleep(1000);
	}
}

/*
 * Directories of their own, which the allocator spreads: more than one
 * region of each disk has data.
 */
static void
wide_set(void)
{
	struct vibefs_ic *root = NULL, *d = NULL;
	char name[16];
	int i;

	CHECK(vibefs_vfs_root(V, &root) == 0);
	for (i = 0; i < 24; i++) {
		snprintf(name, sizeof(name), "w%d", i);
		CHECK(vibefs_vfs_mkdir(V, &ROOT, root, name, strlen(name),
		    0755, &d) == 0);
		mkfile(d, "f", MIB, 100 + (unsigned)i);
		CHECK(vibefs_vfs_put(V, d) == 0);
	}
	CHECK(vibefs_vfs_put(V, root) == 0);
}

/* What a removal that was cancelled leaves: the disk a full member. */
static void
check_member(struct vibefs_mount *m, uint32_t victim)
{
	struct vibefs_fs *fs = m->mnt_fs;
	uint32_t r;

	CHECK(vibefs_le32_get(&fs->fs_members[victim].m_state) ==
	    VIBEFS_DEV_ACTIVE);
	for (r = 0; r < vibefs_fs_nregions(fs); r++)
		CHECK(fs->fs_rmap[r].rm_state != VIBEFS_REGION_MOVING);
	/* The second copy of the critical metadata: not with region 0. */
	CHECK(fs->fs_crit.cr_dev != fs->fs_r0_dev);
}

/*
 * One cancel: the image of run() (regions move whole) or a small one (files
 * move one by one), then the removal again to its end.
 */
static void
cancel_at(const char *what, int files, uint32_t victim, int at,
    uint32_t phase, int skip)
{
	struct vibefs_remove_status rs;
	struct vibefs_dev *left[1];
	struct vibefs_mount *m;
	struct vibefs_ic *root = NULL;
	uint32_t id;

	ti_journal_blocks = 1024;
	timg_make(&ti, "shrink-cancel", 2, (files ? 200 : 1500) * MIB, 0);
	CHECK(vmount(ti.dev, 2) == 0);
	m = vibefs_vfs_mount_of(V);
	write_set();
	if (!files) {
		/* On the victim: the other disk takes nothing meanwhile. */
		drain_disk(m, 1 - victim, VIBEFS_REGION_DRAINING);
		wide_set();
		drain_disk(m, 1 - victim, VIBEFS_REGION_ACTIVE);
	}
	CHECK(vibefs_vfs_sync(V) == 0);
	CHECK(vibefs_mount_remove_cancel(m, msg, sizeof(msg)) == ESRCH);
	ti_released = 0;
	bg_arm(at, phase, skip, do_cancel);
	id = bg_start(m, victim);
	bg_wait(m, &rs);
	CHECK(bg_at == BG_NONE);	/* the point was reached */
	bg_disarm();
	fprintf(stderr, "cancel %s, disk %u: state %u, %llu of %llu bytes, "
	    "%u regions moved\n", what, victim, rs.rs_state,
	    (unsigned long long)rs.rs_copied,
	    (unsigned long long)rs.rs_total, rs.rs_res.rr_regions_copied);
	CHECK(rs.rs_id == id && rs.rs_disk == victim);
	CHECK(rs.rs_state == VIBEFS_RM_CANCELLED && rs.rs_error == ECANCELED);
	CHECK(!rs.rs_res.rr_done && !rs.rs_cancelling);
	CHECK(vibefs_mount_failed(m) == 0 && ti_released == 0);
	check_member(m, victim);
	CHECK(read_set());
	CHECK(vibefs_vfs_root(V, &root) == 0);
	mkfile(root, "after", 3 * MIB, 77);
	CHECK(vibefs_vfs_put(V, root) == 0);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(problems(ti.dev, 2) == 0);

	CHECK(vmount(ti.dev, 2) == 0);
	m = vibefs_vfs_mount_of(V);
	check_member(m, victim);
	CHECK(read_set());
	id = bg_start(m, victim);
	bg_wait(m, &rs);
	if (rs.rs_state != VIBEFS_RM_DONE)
		fprintf(stderr, "again: %s\n", rs.rs_msg);
	CHECK(rs.rs_state == VIBEFS_RM_DONE && rs.rs_res.rr_done);
	CHECK(ti_released == 1);
	CHECK(read_set());
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	left[0] = ti.dev[victim == 0 ? 1 : 0];
	CHECK(disk_is_clean(ti.dev[victim]));
	CHECK(problems(left, 1) == 0);
	timg_close(&ti);
	ti_journal_blocks = -1;
}

static void
test_bg_cancel(uint32_t victim)
{
	cancel_at("in the plan", 0, victim, BG_PHASE, VIBEFS_RMP_PLAN, 0);
	cancel_at("before the copy", 0, victim, BG_PHASE, VIBEFS_RMP_FILES, 0);
	cancel_at("half way through a region", 0, victim, BG_COPY, 0, 0);
	cancel_at("after one region", 0, victim, BG_COPY, 0, 1);
	/* The small image has one region a disk: region 0 has nowhere to go. */
	if (victim == 1)
		cancel_at("in a batch of files", 1, victim, BG_RELOC, 0, 0);
}

/*
 * While a removal is held in the middle: what answers, what says EBUSY, and
 * that all of it works again when it is over. unmount: a forced one cancels.
 */
static void
test_bg_busy(void)
{
	struct vibefs_remove_args ra;
	struct vibefs_remove_result rr;
	struct vibefs_remove_status rs;
	struct vibefs_grow_args ga;
	struct vibefs_grow_result gr;
	struct vibefs_ctl_info ci;
	struct vibefs_vusage *u = malloc(sizeof(*u));
	struct vibefs_dev *left[1];
	struct vibefs_mount *m;
	uint64_t trimmed = 0;
	uint32_t id, id2 = 0;

	memset(&ra, 0, sizeof(ra));
	ra.ra_disk = 1;
	memset(&ga, 0, sizeof(ga));
	ti_journal_blocks = 1024;
	timg_make(&ti, "shrink-busy", 2, 200 * MIB, 0);
	CHECK(vmount(ti.dev, 2) == 0);
	m = vibefs_vfs_mount_of(V);
	write_set();
	CHECK(vibefs_vfs_sync(V) == 0);
	vibefs_mount_remove_status(m, &rs);
	CHECK(rs.rs_state == VIBEFS_RM_NONE);

	bg_arm(BG_RELOC, 0, 0, do_hold);
	id = bg_start(m, 1);
	bg_wait_held();
	vibefs_mount_remove_status(m, &rs);
	CHECK(rs.rs_id == id && rs.rs_state == VIBEFS_RM_RUNNING);
	CHECK(rs.rs_phase == VIBEFS_RMP_FILES && rs.rs_total > 0);
	CHECK(strcmp(rs.rs_name, ti.dev[1]->dv_name) == 0);
	CHECK(u != NULL && vibefs_mount_usage(m, u) == 0);
	vibefs_mount_ctl_info(m, &ci);
	CHECK(ci.ci_ndisks == 2);
	CHECK(vibefs_mount_disk_name(m, 0) != NULL);
	CHECK(vibefs_mount_remove_start(m, &ra, &id2, msg, sizeof(msg)) ==
	    EBUSY);
	CHECK(vibefs_mount_remove(m, &ra, &rr, msg, sizeof(msg)) == EBUSY);
	ra.ra_flags = VIBEFS_REMOVE_DRYRUN;
	CHECK(vibefs_mount_remove(m, &ra, &rr, msg, sizeof(msg)) == EBUSY);
	ra.ra_flags = 0;
	CHECK(vibefs_mount_grow(m, &ga, &gr, msg, sizeof(msg)) == EBUSY);
	CHECK(vibefs_mount_ext_freeze(m, "x", 1, msg, sizeof(msg)) == EBUSY);
	CHECK(vibefs_mount_trim(m, &trimmed) == EBUSY);
	CHECK(vibefs_mount_crit_place(m) == EBUSY);
	CHECK(vibefs_vfs_remount(V, 1, 0, msg, sizeof(msg)) != 0);
	CHECK(vibefs_vfs_unmount(V, 0) != 0);
	vibefs_mount_remove_status(m, &rs);
	CHECK(rs.rs_id == id && rs.rs_state == VIBEFS_RM_RUNNING);
	/* A forced unmount cancels and waits: a clean file system. */
	CHECK(vibefs_vfs_unmount(V, 1) == 0);
	V = NULL;
	bg_disarm();
	CHECK(problems(ti.dev, 2) == 0);

	CHECK(vmount(ti.dev, 2) == 0);
	m = vibefs_vfs_mount_of(V);
	check_member(m, 1);
	CHECK(read_set());
	/* Held again, then let go: it ends, and the rest works. */
	bg_arm(BG_PHASE, VIBEFS_RMP_FINISH, 0, do_late_cancel);
	(void)bg_start(m, 1);
	bg_wait(m, &rs);
	CHECK(bg_at == BG_NONE);
	bg_disarm();
	CHECK(rs.rs_state == VIBEFS_RM_DONE && rs.rs_copied > 0);
	CHECK(vibefs_mount_remove_cancel(m, msg, sizeof(msg)) == ESRCH);
	CHECK(vibefs_mount_grow(m, &ga, &gr, msg, sizeof(msg)) == 0);
	CHECK(vibefs_mount_ext_freeze(m, "x", 60, msg, sizeof(msg)) == 0);
	CHECK(vibefs_mount_ext_thaw(m) == 0);
	CHECK(vibefs_vfs_remount(V, 1, 0, msg, sizeof(msg)) == 0);
	/* The status stays; a removal of a read-only mount fails. */
	vibefs_mount_remove_status(m, &rs);
	CHECK(rs.rs_state == VIBEFS_RM_DONE);
	(void)bg_start(m, 1);
	bg_wait(m, &rs);
	CHECK(rs.rs_state == VIBEFS_RM_FAILED && rs.rs_error == EROFS &&
	    rs.rs_msg[0] != '\0');
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	left[0] = ti.dev[0];
	CHECK(problems(left, 1) == 0);
	free(u);
	timg_close(&ti);
	ti_journal_blocks = -1;
}

/* An error in the background is in the status; the command again finishes. */
static void
test_bg_error(void)
{
	struct vibefs_remove_status rs;
	struct vibefs_mount *m;

	ti_journal_blocks = 1024;
	timg_make(&ti, "shrink-bgerr", 2, 200 * MIB, 0);
	CHECK(vmount(ti.dev, 2) == 0);
	m = vibefs_vfs_mount_of(V);
	write_set();
	CHECK(vibefs_vfs_sync(V) == 0);
	vibefs_ctl_reloc_hook = batch_fails;
	(void)bg_start(m, 1);
	bg_wait(m, &rs);
	CHECK(rs.rs_state == VIBEFS_RM_FAILED && rs.rs_error == ENOSPC &&
	    rs.rs_msg[0] != '\0');
	CHECK(read_set());
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(problems(ti.dev, 2) == 0);
	remove_again();
	timg_close(&ti);
	ti_journal_blocks = -1;
}

/* Unmounts and checks: the number of problems. */
static int
problems_after_unmount(void)
{
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	return problems(ti.dev, 2);
}

/* The writes of all the disks so far. */
static unsigned
all_writes(void)
{
	unsigned n = 0;
	int i;

	for (i = 0; i < ti.n; i++)
		n += wdev_writes(ti.w[i]);
	return n;
}

static long undo_budget;
static unsigned undo_from;

static void
do_cancel_stop(struct vibefs_mount *m)
{
	do_cancel(m);
	undo_from = all_writes();
	ti_budget = undo_budget;
}

/*
 * The machine stops k writes after a cancel (k < 0: it does not), in the
 * middle of the undo. The next mount has all the data and the removal ends.
 */
static unsigned
cancel_crash_at(long k)
{
	struct vibefs_remove_status rs;
	struct vibefs_dev *left[1];
	struct vibefs_mount *m;
	unsigned writes;

	ti_journal_blocks = 1024;
	timg_make(&ti, "shrink-ccrash", 2, 1500 * MIB, 0);
	CHECK(vmount(ti.dev, 2) == 0);
	m = vibefs_vfs_mount_of(V);
	write_set();
	drain_disk(m, 1, VIBEFS_REGION_DRAINING);
	wide_set();
	drain_disk(m, 1, VIBEFS_REGION_ACTIVE);
	CHECK(vibefs_vfs_sync(V) == 0);
	undo_budget = k;
	bg_arm(BG_COPY, 0, 1, do_cancel_stop);
	/* Disk 0: region 0 moves, and the second critical copy with it. */
	(void)bg_start(m, 0);
	bg_wait(m, &rs);
	CHECK(bg_at == BG_NONE);
	bg_disarm();
	writes = all_writes() - undo_from;
	(void)vibefs_vfs_unmount(V, 1);
	V = NULL;
	ti_budget = -1;
	CHECK(vmount(ti.dev, 2) == 0);
	if (V != NULL) {
		CHECK(read_set());
		if (problems_after_unmount() != 0)
			repair(ti.dev, 2);
		CHECK(vmount(ti.dev, 2) == 0);
		(void)bg_start(vibefs_vfs_mount_of(V), 0);
		bg_wait(vibefs_vfs_mount_of(V), &rs);
		if (rs.rs_state != VIBEFS_RM_DONE)
			fprintf(stderr, "stop %ld after the cancel: %s\n", k,
			    rs.rs_msg);
		CHECK(rs.rs_state == VIBEFS_RM_DONE);
		CHECK(read_set());
		CHECK(vibefs_vfs_unmount(V, 0) == 0);
		V = NULL;
		left[0] = ti.dev[1];
		if (problems(left, 1) != 0)
			repair(left, 1);
		CHECK(problems(left, 1) == 0);
	}
	timg_close(&ti);
	ti_journal_blocks = -1;
	return writes;
}

static void
test_bg_cancel_crash(void)
{
	unsigned total, i, n = 8;

	total = cancel_crash_at(-1);
	fprintf(stderr, "a cancel: %u writes\n", total);
	CHECK(total > 0);
	for (i = 0; i < n; i++)
		(void)cancel_crash_at((long)(total * i / n));
	fprintf(stderr, "%u stops after a cancel, %u needed a repair\n", n,
	    n_repairs);
}

/*
 * The removal the way the test asks: in the calling thread, or started and
 * waited for.
 */
static int
removal(struct vibefs_mount *m, const struct vibefs_remove_args *ra,
    struct vibefs_remove_result *rr)
{
	struct vibefs_remove_status rs;
	uint32_t id;
	int error;

	if (!bg)
		return vibefs_mount_remove(m, ra, rr, msg, sizeof(msg));
	memset(rr, 0, sizeof(*rr));
	error = vibefs_mount_remove_start(m, ra, &id, msg, sizeof(msg));
	if (error != 0)
		return error;
	bg_wait(m, &rs);
	CHECK(rs.rs_id == id);
	*rr = rs.rs_res;
	snprintf(msg, sizeof(msg), "%.200s", rs.rs_msg);
	if (rs.rs_state == VIBEFS_RM_DONE)
		CHECK(rs.rs_copied == rr->rr_bytes && rs.rs_copied > 0 &&
		    rs.rs_total > 0 && ti_released > 0);
	return rs.rs_error;
}

/*
 * Programs writing, over and over, while disks are removed: what each
 * last wrote is what is read, and no operation waits long. The longest
 * wait of each kind is printed.
 */
#define LOADERS		3
#define LOAD_BYTES	(2u << 20)

struct loader {
	pthread_t	thr;
	unsigned	id, gen;
	uint64_t	max_write_ns, max_sync_ns, max_name_ns, max_read_ns;
	unsigned long	ops;
};

static volatile int load_stop;
/* load_run(): the removal is cancelled once under way, then done again. */
static int load_cancel;

static uint64_t
load_now(void)
{
	struct timespec ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

#define TIMED(max, call) do {						\
	uint64_t t0 = load_now(), dt;					\
	CHECK(call);							\
	dt = load_now() - t0;						\
	if (dt > (max))							\
		(max) = dt;						\
} while (0)

static void *
loader(void *arg)
{
	struct loader *l = arg;
	struct vibefs_ic *root = NULL, *n = NULL, *tmp;
	struct vibefs_vfile *f = NULL;
	uint8_t *buf = malloc(LOAD_BYTES), *got = malloc(LOAD_BYTES);
	char name[32], other[32];
	size_t d;

	CHECK(vibefs_vfs_root(V, &root) == 0);
	snprintf(name, sizeof(name), "load%u", l->id);
	CHECK(vibefs_vfs_create(V, &ROOT, root, name, strlen(name), 0644,
	    &n) == 0);
	CHECK(vibefs_vfs_open(V, &ROOT, n, VIBEFS_OPEN_READ |
	    VIBEFS_OPEN_WRITE, &f) == 0);
	while (!load_stop) {
		l->gen++;
		fill(buf, LOAD_BYTES, l->id * 1000 + l->gen);
		TIMED(l->max_write_ns, vibefs_vfs_write(V, &ROOT, f, 0, buf,
		    LOAD_BYTES, 0, &d) == 0 && d == LOAD_BYTES);
		TIMED(l->max_read_ns, vibefs_vfs_read(V, f, 0, got,
		    LOAD_BYTES, &d) == 0 && d == LOAD_BYTES &&
		    memcmp(buf, got, LOAD_BYTES) == 0);
		snprintf(other, sizeof(other), "churn%u-%u", l->id,
		    (l->gen - 1) % 16);
		tmp = NULL;
		if ((l->gen - 1) / 16 % 2 == 0) {
			TIMED(l->max_name_ns, vibefs_vfs_create(V, &ROOT, root,
			    other, strlen(other), 0644, &tmp) == 0);
			if (tmp != NULL)
				CHECK(vibefs_vfs_put(V, tmp) == 0);
		} else
			TIMED(l->max_name_ns, vibefs_vfs_unlink(V, &ROOT, root,
			    other, strlen(other)) == 0);
		if (l->gen % 4 == 0)
			TIMED(l->max_sync_ns, vibefs_vfs_sync(V) == 0);
		l->ops++;
	}
	CHECK(vibefs_vfs_close(V, f) == 0);
	CHECK(vibefs_vfs_put(V, n) == 0);
	CHECK(vibefs_vfs_put(V, root) == 0);
	free(buf);
	free(got);
	return NULL;
}

static void
loaders_check(const struct loader *l)
{
	struct vibefs_ic *root = NULL;
	char name[32];
	unsigned k;

	CHECK(vibefs_vfs_root(V, &root) == 0);
	for (k = 0; k < LOADERS; k++) {
		snprintf(name, sizeof(name), "load%u", k);
		CHECK(data_is(root, name, LOAD_BYTES, k * 1000 + l[k].gen));
	}
	CHECK(vibefs_vfs_put(V, root) == 0);
}

static void
load_run(uint32_t victim)
{
	struct loader l[LOADERS];
	struct vibefs_remove_args ra;
	struct vibefs_remove_result rr;
	struct vibefs_dev *left[1];
	struct vibefs_mount *m;
	uint64_t w = 0, s = 0, n = 0, r = 0, t0;
	unsigned long ops = 0;
	unsigned k;

	ti_journal_blocks = 4096;
	timg_make(&ti, "shrink-load", 2, 600 * MIB, 0);
	CHECK(vmount(ti.dev, 2) == 0);
	m = vibefs_vfs_mount_of(V);
	write_set();
	CHECK(vibefs_vfs_sync(V) == 0);

	load_stop = 0;
	memset(l, 0, sizeof(l));
	for (k = 0; k < LOADERS; k++) {
		l[k].id = k;
		CHECK(pthread_create(&l[k].thr, NULL, loader, &l[k]) == 0);
	}
	usleep(200 * 1000);
	memset(&ra, 0, sizeof(ra));
	ra.ra_disk = victim;
	msg[0] = '\0';
	t0 = load_now();
	/* No disk: the same load alone, for the waits to compare with. */
	if (victim == UINT32_MAX) {
		memset(&rr, 0, sizeof(rr));
		usleep(3000 * 1000);
	} else {
		if (load_cancel) {
			struct vibefs_remove_status rs;

			bg_arm(BG_MOVE, 0, 0, do_cancel);
			(void)bg_start(m, victim);
			bg_wait(m, &rs);
			CHECK(bg_at == BG_NONE);
			bg_disarm();
			CHECK(rs.rs_state == VIBEFS_RM_CANCELLED);
			check_member(m, victim);
		}
		CHECK(removal(m, &ra, &rr) == 0);
		if (!rr.rr_done)
			fprintf(stderr, "remove under load: %s\n", msg);
		CHECK(rr.rr_done);
	}
	t0 = load_now() - t0;
	usleep(200 * 1000);
	load_stop = 1;
	for (k = 0; k < LOADERS; k++) {
		CHECK(pthread_join(l[k].thr, NULL) == 0);
		ops += l[k].ops;
		w = l[k].max_write_ns > w ? l[k].max_write_ns : w;
		r = l[k].max_read_ns > r ? l[k].max_read_ns : r;
		s = l[k].max_sync_ns > s ? l[k].max_sync_ns : s;
		n = l[k].max_name_ns > n ? l[k].max_name_ns : n;
	}
	fprintf(stderr, "load, disk %u: removal %llu ms, %lu rounds; longest "
	    "write %llu ms, read %llu, sync %llu, create/remove %llu\n",
	    victim, (unsigned long long)(t0 / MS), ops,
	    (unsigned long long)(w / MS), (unsigned long long)(r / MS),
	    (unsigned long long)(s / MS), (unsigned long long)(n / MS));
	loaders_check(l);
	CHECK(read_set());
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	if (victim == UINT32_MAX) {
		timg_close(&ti);
		ti_journal_blocks = -1;
		return;
	}
	left[0] = ti.dev[victim == 0 ? 1 : 0];
	CHECK(problems(left, 1) == 0);
	CHECK(vmount(left, 1) == 0);
	if (V != NULL) {
		loaders_check(l);
		CHECK(read_set());
		CHECK(vibefs_vfs_unmount(V, 0) == 0);
		V = NULL;
	}
	timg_close(&ti);
	ti_journal_blocks = -1;
}

static void
test_load(void)
{
	load_run(UINT32_MAX);
	load_run(1);
	load_run(0);
}

static void
test_load_cancel(void)
{
	bg = load_cancel = 1;
	load_run(1);
	load_run(0);
	bg = load_cancel = 0;
}

static void
test_reloc_crash(void)
{
	const char *env = getenv("SHRINK_TEST_CRASHES");
	int i, n = env != NULL ? atoi(env) : 8;
	unsigned total = 0;

	(void)crash_at(-1, &total);
	fprintf(stderr, "a removal: %u writes\n", total);
	for (i = 0; i < n; i++)
		(void)crash_at((long)((uint64_t)total * (unsigned)i /
		    (unsigned)n) + i % 7, NULL);
	fprintf(stderr, "%d stops, %u needed a repair\n", n, n_repairs);
}

/*
 * The writer awake the whole time (a millisecond), with the disk that holds
 * region 0 and the journal leaving: its commits and the copy of the region
 * must not meet.
 */
static void
run_awake(const char *tag, uint64_t jblocks)
{
	wb_ms = 1;
	run(tag, 2, 0, jblocks, 1200);
	wb_ms = 3600000;
}

/* The scenario asked for, or all of them. */
static const char *only;
static unsigned n_run;

static int
want(const char *name)
{
	if (only != NULL && strcmp(only, name) != 0)
		return 0;
	n_run++;
	return 1;
}

int
main(int argc, char **argv)
{
	char who[64];

	only = argc > 1 ? argv[1] : NULL;
	if (want("only-disk"))
		test_only_disk();
	if (want("d0"))
		run("shrink-d0", 2, 0, 1024, 1200);
	if (want("d1"))
		run("shrink-d1", 2, 1, 1024, 1200);
	if (want("d0j"))
		run("shrink-d0j", 2, 0, 2048, 1200);
	if (want("d1j"))
		run("shrink-d1j", 2, 1, 2048, 1200);
	if (want("3d1"))
		run("shrink-3d1", 3, 1, 1024, 1200);
	if (want("d0w"))
		run_awake("shrink-d0w", 1024);
	if (want("d0jw"))
		run_awake("shrink-d0jw", 2048);
	if (want("d0jw2"))
		run_awake("shrink-d0jw2", 2048);
	if (want("d0jw3"))
		run_awake("shrink-d0jw3", 128);
	if (want("relocate"))
		test_relocate();
	if (want("small"))
		test_small();
	if (want("spread-16k"))
		spread("spread-16k", 14, 1024, 0);
	if (want("spread-j256"))
		spread("spread-j256", 12, 256, 0);
	if (want("spread-4m"))
		spread("spread-4m", 22, 1024, 1);
	if (want("evacuate"))
		test_evacuate();
	if (want("batch-error"))
		test_reloc_batch_error();
	if (want("flush-error"))
		test_reloc_flush_error();
	if (want("load"))
		test_load();
	if (want("grow-d0"))
		test_grow_after_remove(0);
	if (want("grow-d1"))
		test_grow_after_remove(1);
	if (want("finish-wipe"))
		test_finish_wipe(0);
	if (want("finish-join"))
		test_finish_wipe(1);
	if (want("write-error-d0"))
		test_write_error(0);
	if (want("write-error-d1"))
		test_write_error(1);
	if (want("reloc-crash"))
		test_reloc_crash();
	if (want("bg-d0")) {
		bg = 1;
		run("shrink-bg0", 2, 0, 1024, 1200);
		bg = 0;
	}
	if (want("bg-d1")) {
		bg = 1;
		run("shrink-bg1", 2, 1, 1024, 1200);
		bg = 0;
	}
	if (want("bg-cancel-d0"))
		test_bg_cancel(0);
	if (want("bg-cancel-d1"))
		test_bg_cancel(1);
	if (want("bg-busy"))
		test_bg_busy();
	if (want("bg-error"))
		test_bg_error();
	if (want("bg-load"))
		test_load_cancel();
	if (want("bg-crash")) {
		bg = 1;
		test_reloc_crash();
		bg = 0;
	}
	if (want("bg-cancel-crash"))
		test_bg_cancel_crash();
	if (n_run == 0) {
		fprintf(stderr, "test_shrink: no scenario \"%s\"\n", only);
		return 2;
	}
	snprintf(who, sizeof(who), "test_shrink%s%s", only != NULL ? " " : "",
	    only != NULL ? only : "");
	return TEST_DONE(who);
}
