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
 * Writing through a cache: map, write, conclude (vibefs_inode.h). The test
 * plays the part of the operating system: it keeps the data, writes it at
 * the addresses bmap gives and concludes.
 */

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vibefs_alloc.h"
#include "vibefs_check.h"
#include "vibefs_inode.h"
#include "vibefs_inode_priv.h"
#include "vibefs_meta.h"
#include "vibefs_mount.h"
#include "vibefs_vfs.h"

#include "vibefs_test.h"
#include "t_ino.h"
#include "vibefs_testimg.h"

#define MS		1000000ull
#define MIB		(1ull << 20)
#define BS		4096u
#define MAXIO		(1u << 20)

static const uint8_t host[16] = { 0xd1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12,
    13, 14, 15, 16 };
static const struct vibefs_cred ROOT = { 0, 0, NULL, 0, 1 };

static struct timg ti;
static char msg[256];
static struct vibefs_vfs *V;
static struct vibefs_ic *root;
static uint32_t unit = BS;	/* bytes of a data block */

static void
report(void *arg, const char *problem)
{
	unsigned *n = arg;

	(*n)++;
	fprintf(stderr, "check: %s\n", problem);
}

static int
fs_problems(void)
{
	struct vibefs_fs *fs;
	unsigned n = 0, np;
	int error;

	if (vibefs_fs_open(ti.dev, (unsigned)ti.n, &fs, msg, sizeof(msg)) != 0) {
		fprintf(stderr, "open: %s\n", msg);
		return -1;
	}
	error = vibefs_check(fs, report, &n, &np);
	vibefs_fs_close(fs);
	return error != 0 ? -1 : (int)n;
}

static void
vmount(int mflags)
{
	struct vibefs_mount_args a;
	struct vibefs_vfs_args va;

	vibefs_mount_defaults(&a);
	a.ma_flags = mflags;
	a.ma_writeback_ns = 3600000 * MS;
	a.ma_host_id = host;
	a.ma_host_name = "host-d";
	memset(&va, 0, sizeof(va));
	if (vibefs_vfs_mount(ti.dev, (unsigned)ti.n, &a, &va, &V, msg,
	    sizeof(msg)) != 0) {
		fprintf(stderr, "mount: %s\n", msg);
		exit(1);
	}
	CHECK(vibefs_vfs_root(V, &root) == 0);
}

static void
vunmount(void)
{
	CHECK(vibefs_vfs_put(V, root) == 0);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(fs_problems() == 0);
}

/* The machine stops: what is only in memory is lost. */
static void
crash(void)
{
	ti_budget = 0;
	(void)vibefs_vfs_put(V, root);
	(void)vibefs_vfs_unmount(V, 1);
	V = NULL;
	ti_budget = -1;
	vmount(VIBEFS_MNT_FORCE);
}

static void
begin(const char *tag, uint64_t mib)
{
	timg_make(&ti, tag, 1, mib * MIB, 0);
	vmount(0);
}

static void
end(void)
{
	vunmount();
	timg_close(&ti);
}

static struct vibefs_ic *
mkfile(const char *name)
{
	struct vibefs_ic *ic = NULL;

	CHECK(vibefs_vfs_create(V, &ROOT, root, name, strlen(name), 0644,
	    &ic) == 0);
	return ic;
}

static struct vibefs_ic *
look(const char *name)
{
	struct vibefs_ic *ic = NULL;

	CHECK(vibefs_vfs_lookup(V, &ROOT, root, name, strlen(name),
	    &ic) == 0);
	return ic;
}

static uint64_t
size_of(struct vibefs_ic *ic)
{
	struct vibefs_iattr a;

	vibefs_ic_getattr(ic, &a);
	return a.ia_size;
}

static uint64_t
disk_size(struct vibefs_ic *ic)
{
	return vibefs_le64_get(&ic->ic_di.i_size);
}

static struct vibefs_alloc_stats
stats(void)
{
	struct vibefs_alloc_stats st;

	vibefs_alloc_get_stats(vibefs_vfs_mount_of(V)->mnt_alloc, &st);
	return st;
}

static void
fill(uint8_t *p, size_t len, uint64_t off, unsigned seed)
{
	size_t i;

	for (i = 0; i < len; i++)
		p[i] = (uint8_t)((off + i) / 7 + seed);
}

static size_t
map(struct vibefs_ic *ic, uint64_t off, size_t len, int want)
{
	size_t mapped = 0;
	int inlined = 0, error;

	error = vibefs_vfs_map(V, &ROOT, ic, off, len, &mapped, &inlined);
	if (error != want)
		fprintf(stderr, "map %llu+%zu: error %d\n",
		    (unsigned long long)off, len, error);
	CHECK(error == want);
	CHECK(!inlined);
	return mapped;
}

struct cio_arg {
	struct vibefs_ic *ic;
	unsigned	t;
};

static void
written(void *arg, int error)
{
	CHECK(error == 0);
	(*(unsigned *)arg)++;
}

/* A run written without waiting, block by block if it must be. */
static void
write_run(struct vibefs_fs *fs, vibefs_baddr_t addr, uint32_t n,
    const uint8_t *p)
{
	unsigned done = 0, asked = 0;
	uint32_t i;
	int error;

	error = vibefs_fs_write_async(fs, addr, n, p, written, &done);
	if (error == 0)
		asked = 1;
	else {
		CHECK(error == EAGAIN);
		for (i = 0; i < n; i++, asked++)
			CHECK(vibefs_fs_write_async(fs, addr + i, 1,
			    p + (size_t)i * BS, written, &done) == 0);
	}
	if (!ti_hold)
		CHECK(done == asked);
}

/*
 * Writes whole data blocks at [off, off + len) of what was mapped, as the
 * operating system would from its pages: off at a data block, zeros after
 * len to the end of the block.
 */
static void
put(struct vibefs_ic *ic, uint64_t off, const void *buf, size_t len)
{
	struct vibefs_fs *fs = vibefs_vfs_mount_of(V)->mnt_fs;
	size_t all = (len + unit - 1) / unit * unit, done;
	uint8_t *p = calloc(1, all);
	vibefs_baddr_t addr;
	uint32_t n, flags, take;

	memcpy(p, buf, len);
	CHECK(off % unit == 0);
	for (done = 0; done < all; done += (size_t)take * BS) {
		if (vibefs_ic_bmap(ic, (off + done) / BS, &addr, &n,
		    &flags) != 0) {
			CHECK(0);
			break;
		}
		take = (uint32_t)((all - done) / BS);
		if (take > n)
			take = n;
		write_run(fs, addr, take, p + done);
	}
	free(p);
}

static int
conclude(struct vibefs_ic *ic, uint64_t off, uint64_t len)
{
	return vibefs_vfs_conclude(V, ic, off, len, 0);
}

/* The file has len bytes of the pattern from off (seed 0: zeros). */
static int
has(struct vibefs_ic *ic, uint64_t off, size_t len, unsigned seed)
{
	uint8_t *got = malloc(len), *want = calloc(1, len);
	size_t done = 0;
	int ok;

	if (seed != 0)
		fill(want, len, off, seed);
	ok = vibefs_ic_read(ic, off, got, len, &done) == 0 && done == len &&
	    memcmp(got, want, len) == 0;
	free(got);
	free(want);
	return ok;
}

/* map, write and conclude of the pattern. */
static void
whole(struct vibefs_ic *ic, uint64_t off, size_t len, unsigned seed)
{
	uint8_t *p = malloc(len);

	fill(p, len, off, seed);
	CHECK(map(ic, off, len, 0) == len);
	put(ic, off, p, len);
	CHECK(conclude(ic, off, len) == 0);
	free(p);
}

static void
test_basic(void)
{
	struct vibefs_ic *ic;
	uint8_t p[5 * BS];

	begin("basic", 300);
	ic = mkfile("a");
	fill(p, sizeof(p), 0, 3);
	CHECK(map(ic, 0, sizeof(p) - 100, 0) == sizeof(p) - 100);
	CHECK(size_of(ic) == sizeof(p) - 100);
	CHECK(disk_size(ic) == 0);
	CHECK(vibefs_ictx_pending(ic->ic_ix) == 1);
	CHECK(stats().as_resv > 0);
	/* Unwritten until concluded. */
	CHECK(has(ic, 0, sizeof(p) - 100, 0));
	put(ic, 0, p, sizeof(p) - 100);
	CHECK(conclude(ic, 0, sizeof(p) - 100) == 0);
	CHECK(size_of(ic) == sizeof(p) - 100);
	CHECK(disk_size(ic) == sizeof(p) - 100);
	CHECK(vibefs_ictx_pending(ic->ic_ix) == 0);
	CHECK(stats().as_resv == 0);
	CHECK(has(ic, 0, sizeof(p) - 100, 3));
	CHECK(vibefs_vfs_put(V, ic) == 0);
	vunmount();
	vmount(0);
	ic = look("a");
	CHECK(size_of(ic) == sizeof(p) - 100);
	CHECK(has(ic, 0, sizeof(p) - 100, 3));
	CHECK(vibefs_vfs_put(V, ic) == 0);
	end();
}

/* Concluded in pieces and out of order. */
static void
test_pieces(void)
{
	struct vibefs_ic *ic;
	uint8_t *p = malloc(64 * unit);
	int i;

	begin("pieces", 300);
	ic = mkfile("a");
	fill(p, 64 * unit, 0, 5);
	CHECK(map(ic, 0, 64 * unit, 0) == 64 * unit);
	put(ic, 0, p, 64 * unit);
	for (i = 7; i >= 0; i--) {
		CHECK(conclude(ic, (uint64_t)i * 8 * unit, 8 * unit) == 0);
		CHECK(size_of(ic) == 64 * unit);
		CHECK(disk_size(ic) == 64 * unit);
	}
	CHECK(vibefs_ictx_pending(ic->ic_ix) == 0);
	CHECK(has(ic, 0, 64 * unit, 5));
	/* A late or stray conclude does nothing. */
	CHECK(conclude(ic, 0, 64 * unit) == 0);
	/* A part of a block that is not the end is refused. */
	CHECK(map(ic, 64 * unit, 2 * unit, 0) == 2 * unit);
	CHECK(conclude(ic, 64 * unit, 100) == EINVAL);
	CHECK(conclude(ic, 64 * unit + 1, unit) == EINVAL);
	put(ic, 64 * unit, p, 2 * unit);
	CHECK(conclude(ic, 64 * unit, 2 * unit) == 0);
	CHECK(vibefs_vfs_put(V, ic) == 0);
	free(p);
	end();
}

/* Preallocated and left unwritten: the map makes it pending too. */
static void
test_prealloc(void)
{
	struct vibefs_ic *ic;
	int i;

	begin("prealloc", 300);
	ic = mkfile("a");
	CHECK(vibefs_ic_fallocate(ic, 0, 600 * unit, 0) == 0);
	CHECK(disk_size(ic) == 600 * unit);
	/* One block here and there: the extent tree grows at conclude. */
	for (i = 0; i < 600; i += 3)
		whole(ic, (uint64_t)i * unit, unit, 9);
	for (i = 0; i < 600; i++)
		CHECK(has(ic, (uint64_t)i * unit, unit, i % 3 == 0 ? 9 : 0));
	CHECK(vibefs_ictx_pending(ic->ic_ix) == 0);
	CHECK(vibefs_vfs_put(V, ic) == 0);
	end();
}

/* A crash before the conclude, and after it with and without a sync. */
static void
test_crash(void)
{
	struct vibefs_ic *ic;
	uint8_t p[8 * BS];

	begin("crash", 300);
	ic = mkfile("a");
	whole(ic, 0, 5000, 1);
	CHECK(vibefs_vfs_sync(V) == 0);
	/* An append inside a written block and past it, not concluded. */
	fill(p, sizeof(p), 0, 1);
	CHECK(map(ic, 0, sizeof(p), 0) == sizeof(p));
	put(ic, 0, p, sizeof(p));
	CHECK(vibefs_vfs_sync(V) == 0);
	CHECK(vibefs_vfs_put(V, ic) == 0);
	crash();
	ic = look("a");
	CHECK(size_of(ic) == 5000);
	CHECK(has(ic, 0, 5000, 1));
	CHECK(fs_problems() == 0);
	/* The same, concluded and synced. */
	CHECK(map(ic, 0, sizeof(p), 0) == sizeof(p));
	put(ic, 0, p, sizeof(p));
	CHECK(conclude(ic, 0, sizeof(p)) == 0);
	CHECK(vibefs_vfs_sync(V) == 0);
	CHECK(vibefs_vfs_put(V, ic) == 0);
	crash();
	ic = look("a");
	CHECK(size_of(ic) == sizeof(p));
	CHECK(has(ic, 0, sizeof(p), 1));
	CHECK(vibefs_vfs_put(V, ic) == 0);
	end();
}

/* A crash at every write of the sync that follows a conclude. */
static void
test_crash_sync(void)
{
	struct vibefs_ic *ic;
	uint8_t p[40 * BS];
	int k, cut, done = 0;
	uint64_t size;

	ti_journal_blocks = 2048;
	fill(p, sizeof(p), 0, 4);
	for (k = 0; !done && k < 200; k++) {
		begin("sweep", 300);
		ic = mkfile("a");
		CHECK(vibefs_vfs_sync(V) == 0);
		CHECK(map(ic, 0, sizeof(p), 0) == sizeof(p));
		put(ic, 0, p, sizeof(p));
		CHECK(conclude(ic, 0, sizeof(p)) == 0);
		ti_budget = k;
		cut = vibefs_vfs_sync(V) != 0;
		ti_budget = -1;
		done = !cut;
		CHECK(vibefs_vfs_put(V, ic) == 0 || cut);
		crash();
		ic = look("a");
		size = size_of(ic);
		CHECK(size == 0 || size == sizeof(p));
		if (size != 0)
			CHECK(has(ic, 0, sizeof(p), 4));
		CHECK(vibefs_vfs_put(V, ic) == 0);
		end();
	}
	CHECK(done);
	ti_journal_blocks = -1;
}

/* Truncate, punch and delete with data pending. */
static void
test_cut(void)
{
	struct vibefs_ic *ic;

	begin("cut", 300);
	ic = mkfile("a");
	CHECK(map(ic, 0, 10 * unit, 0) == 10 * unit);
	/* A write from the system call path does not go over it. */
	{
		uint8_t c = 1;
		size_t done = 0;

		CHECK(vibefs_ic_write(ic, unit, &c, 1, &done) == EBUSY);
	}
	/* A cut block must have been concluded. */
	CHECK(vibefs_ic_truncate(ic, unit / 2 * 3) == EBUSY);
	CHECK(vibefs_ic_fallocate(ic, 100, 50, VIBEFS_FALLOC_PUNCH_HOLE |
	    VIBEFS_FALLOC_KEEP_SIZE) == EBUSY);
	CHECK(size_of(ic) == 10 * unit);
	/* Whole blocks go, with what was pending there. */
	CHECK(vibefs_ic_truncate(ic, 4 * unit) == 0);
	CHECK(size_of(ic) == 4 * unit && disk_size(ic) == 4 * unit);
	CHECK(vibefs_ictx_pending(ic->ic_ix) == 1);
	CHECK(vibefs_ic_fallocate(ic, 0, 2 * unit, VIBEFS_FALLOC_PUNCH_HOLE |
	    VIBEFS_FALLOC_KEEP_SIZE) == 0);
	whole(ic, 2 * unit, 2 * unit, 6);
	CHECK(vibefs_ictx_pending(ic->ic_ix) == 0);
	CHECK(stats().as_resv == 0);
	CHECK(has(ic, 0, 2 * unit, 0));
	CHECK(has(ic, 2 * unit, 2 * unit, 6));

	/* A punch of the pending end: the size stays. */
	CHECK(map(ic, 4 * unit, 4 * unit, 0) == 4 * unit);
	CHECK(vibefs_ic_fallocate(ic, 4 * unit, 4 * unit,
	    VIBEFS_FALLOC_PUNCH_HOLE | VIBEFS_FALLOC_KEEP_SIZE) == 0);
	CHECK(size_of(ic) == 8 * unit && disk_size(ic) == 8 * unit);
	CHECK(vibefs_ictx_pending(ic->ic_ix) == 0);

	/* A truncate to nothing. */
	CHECK(map(ic, 8 * unit, 4 * unit, 0) == 4 * unit);
	CHECK(vibefs_ic_truncate(ic, 0) == 0);
	CHECK(size_of(ic) == 0 && disk_size(ic) == 0);
	CHECK(vibefs_ictx_pending(ic->ic_ix) == 0);
	CHECK(stats().as_resv == 0);

	/* Unmap gives up: the size in memory goes back. */
	CHECK(map(ic, 0, 3 * unit, 0) == 3 * unit);
	CHECK(vibefs_vfs_unmap(V, ic, 2 * unit, unit, 2 * unit) == 0);
	CHECK(size_of(ic) == 2 * unit);
	CHECK(vibefs_vfs_unmap(V, ic, 0, 2 * unit, 0) == 0);
	CHECK(size_of(ic) == 0);
	CHECK(vibefs_ictx_pending(ic->ic_ix) == 0);

	/* Given up past a gap: the size of before, not where it began. */
	CHECK(map(ic, 0, unit + 10, 0) == unit + 10);
	CHECK(map(ic, 4 * unit, unit, 0) == unit);
	CHECK(vibefs_vfs_unmap(V, ic, 4 * unit, unit, unit + 10) == 0);
	CHECK(size_of(ic) == unit + 10);
	CHECK(vibefs_vfs_unmap(V, ic, 0, 2 * unit, 0) == 0);
	CHECK(size_of(ic) == 0);

	/* Deleted and closed while pending: it goes at the conclude. */
	CHECK(map(ic, 0, 2 * unit, 0) == 2 * unit);
	CHECK(vibefs_vfs_unlink(V, &ROOT, root, "a", 1) == 0);
	CHECK(vibefs_vfs_put(V, ic) == 0);
	CHECK(vibefs_vfs_unmount(V, 0) == EBUSY);
	CHECK(conclude(ic, 0, 2 * unit) == 0);
	end();
}

/* A conclude in the middle of a write to another part of the same extent. */
static void
mid_conclude(void *arg)
{
	CHECK(vibefs_ic_conclude(arg, 0, unit, 0) == 0);
}

static void
test_split_under_write(void)
{
	struct vibefs_ic *ic;
	uint8_t p[BS];
	size_t done = 0;

	begin("split", 300);
	ic = mkfile("a");
	CHECK(vibefs_ic_fallocate(ic, 0, 10 * unit, 0) == 0);
	CHECK(map(ic, 0, unit, 0) == unit);
	fill(p, unit, 0, 11);
	put(ic, 0, p, unit);
	fill(p, unit, 5 * unit, 12);
	ti_after_fn = mid_conclude;
	ti_after_arg = ic;
	ti_after = 0;
	CHECK(vibefs_ic_write(ic, 5 * unit, p, unit, &done) == 0 &&
	    done == unit);
	CHECK(ti_after == -1);
	ti_after_fn = NULL;
	CHECK(vibefs_ictx_pending(ic->ic_ix) == 0);
	CHECK(has(ic, 0, unit, 11));
	CHECK(has(ic, unit, 4 * unit, 0));
	CHECK(has(ic, 5 * unit, unit, 12));
	CHECK(vibefs_vfs_put(V, ic) == 0);
	end();
}

/* Writes that end later, the last first: concluded as each one ends. */
static unsigned async_n;

static void
async_done(void *arg, int error)
{
	CHECK(error == 0);
	*(uint64_t *)arg |= 1ull << 63;
	async_n++;
}

static void
test_async(void)
{
	struct vibefs_ic *ic;
	struct vibefs_fs *fs;
	uint8_t *p = malloc(8 * BS);
	uint64_t off[8];
	vibefs_baddr_t addr;
	uint32_t n, flags;
	int i;

	begin("async", 300);
	fs = vibefs_vfs_mount_of(V)->mnt_fs;
	ic = mkfile("a");
	fill(p, 8 * BS, 0, 13);
	CHECK(map(ic, 0, 8 * BS, 0) == 8 * BS);
	ti_hold = 1;
	for (i = 0; i < 8; i++) {
		off[i] = (uint64_t)i * BS;
		CHECK(vibefs_ic_bmap(ic, (uint64_t)i, &addr, &n, &flags) == 0);
		CHECK(vibefs_fs_write_async(fs, addr, 1, p + i * BS,
		    async_done, &off[i]) == 0);
	}
	CHECK(async_n == 0 && ti_nheld == 8);
	/* Not on the disk yet: still unwritten. */
	CHECK(has(ic, 0, 8 * BS, 0));
	ti_hold = 0;
	ti_complete();
	CHECK(async_n == 8);
	for (i = 7; i >= 0; i--) {
		CHECK(off[i] >> 63);
		CHECK(conclude(ic, off[i] & ~(1ull << 63), BS) == 0);
	}
	CHECK(vibefs_ictx_pending(ic->ic_ix) == 0);
	CHECK(has(ic, 0, 8 * BS, 13));
	CHECK(vibefs_vfs_put(V, ic) == 0);
	free(p);
	end();
}

/* Data hooks: a freeze flushes and stops, a failed one resumes at once. */
static int hook_stopped, hook_flushed, hook_fail;

static int
h_flush(void *arg)
{
	(void)arg;
	hook_flushed++;
	return hook_fail ? EIO : 0;
}

static void
h_stop(void *arg)
{
	(void)arg;
	hook_stopped++;
}

static void
h_resume(void *arg)
{
	(void)arg;
	hook_stopped--;
}

static int
same_time(const struct vibefs_timespec *a, const struct vibefs_timespec *b)
{
	return a->ts_sec == b->ts_sec && a->ts_nsec == b->ts_nsec;
}

static void
test_hooks(void)
{
	struct vibefs_vattr a, b;
	struct vibefs_mount *m;
	struct vibefs_ic *ic;
	char msg[128];
	size_t mapped;
	int inlined;

	begin("hooks", 300);
	m = vibefs_vfs_mount_of(V);
	vibefs_mount_set_data_hooks(m, h_flush, h_stop, h_resume, NULL);
	CHECK(vibefs_mount_ext_freeze(m, "t", 60, msg, sizeof(msg)) == 0);
	CHECK(hook_flushed == 1 && hook_stopped == 1);
	CHECK(vibefs_mount_ext_thaw(m) == 0);
	CHECK(hook_stopped == 0);
	hook_fail = 1;
	CHECK(vibefs_mount_ext_freeze(m, "t", 60, msg, sizeof(msg)) != 0);
	CHECK(hook_flushed == 2 && hook_stopped == 0);
	CHECK(!vibefs_mount_frozen(m));
	vibefs_mount_set_data_hooks(m, NULL, NULL, NULL, NULL);

	/*
	 * Writing back keeps the times of the write, unless the page may
	 * have been stored into through a mapping; a time set by hand stays.
	 */
	ic = mkfile("t");
	CHECK(map(ic, 0, unit, 0) == unit);
	vibefs_vfs_getattr(V, ic, &a);
	(void)usleep(20000);
	CHECK(vibefs_vfs_remap(V, ic, 0, unit, 0, &mapped, &inlined) == 0);
	vibefs_vfs_getattr(V, ic, &b);
	CHECK(same_time(&a.va_mtime, &b.va_mtime));
	CHECK(same_time(&a.va_ctime, &b.va_ctime));
	CHECK(vibefs_vfs_remap(V, ic, 0, unit, 1, &mapped, &inlined) == 0);
	vibefs_vfs_getattr(V, ic, &b);
	CHECK(!same_time(&a.va_mtime, &b.va_mtime));
	vibefs_ic_keep_mtime(ic);
	(void)usleep(20000);
	CHECK(vibefs_vfs_remap(V, ic, 0, unit, 1, &mapped, &inlined) == 0);
	vibefs_vfs_getattr(V, ic, &a);
	CHECK(same_time(&a.va_mtime, &b.va_mtime));
	vibefs_vfs_forget(V, ic);
	CHECK(vibefs_vfs_put(V, ic) == 0);

	/* remap never makes the file longer; forget gives up the memory. */
	ic = mkfile("a");
	CHECK(map(ic, 0, 2 * unit, 0) == 2 * unit);
	CHECK(vibefs_vfs_remap(V, ic, unit, 4 * unit, 0, &mapped,
	    &inlined) == 0);
	CHECK(mapped == unit && size_of(ic) == 2 * unit);
	CHECK(vibefs_vfs_remap(V, ic, 8 * unit, unit, 0, &mapped,
	    &inlined) == 0);
	CHECK(mapped == 0 && size_of(ic) == 2 * unit);
	CHECK(vibefs_ictx_pending(ic->ic_ix) == 1);
	vibefs_vfs_forget(V, ic);
	CHECK(vibefs_ictx_pending(ic->ic_ix) == 0);
	CHECK(size_of(ic) == 0);
	vibefs_vfs_forget(V, ic);
	CHECK(vibefs_vfs_put(V, ic) == 0);
	end();
}

/* An inline file is left to vibefs_ic_write until it outgrows the inode. */
static void
test_inline(void)
{
	struct vibefs_ic *ic;
	uint8_t p[2 * BS];
	size_t mapped = 0, done = 0;
	int inlined = 0;

	begin("inline", 300);
	ic = mkfile("a");
	CHECK(vibefs_vfs_map(V, &ROOT, ic, 0, 10, &mapped, &inlined) == 0);
	CHECK(inlined && mapped == 10);
	CHECK(vibefs_ictx_pending(ic->ic_ix) == 0);
	fill(p, sizeof(p), 0, 8);
	CHECK(vibefs_ic_write(ic, 0, p, 10, &done) == 0 && done == 10);
	CHECK(map(ic, 0, sizeof(p), 0) == sizeof(p));
	/* The old bytes are still there, and on the disk size. */
	CHECK(disk_size(ic) == 10 && size_of(ic) == sizeof(p));
	CHECK(has(ic, 0, 10, 8));
	put(ic, 0, p, sizeof(p));
	CHECK(conclude(ic, 0, sizeof(p)) == 0);
	CHECK(has(ic, 0, sizeof(p), 8));
	CHECK(vibefs_vfs_put(V, ic) == 0);
	end();
}

/*
 * A full disk: map says no space, what was accepted is concluded, and the
 * reserved blocks are not taken by others meanwhile.
 */
static void
test_full(void)
{
	struct vibefs_ic *a, *b, *ic[64];
	uint8_t *p = malloc(MAXIO);
	uint64_t off = 0, avail;
	size_t n;
	int i, error, inlined;
	char name[16];

	begin("full", 64);
	/* Files with holes between their blocks: many pending ranges. */
	a = mkfile("a");
	b = mkfile("b");
	CHECK(vibefs_ic_fallocate(a, 0, 2000ull * BS, 0) == 0);
	for (i = 0; i < 63; i++) {
		snprintf(name, sizeof(name), "f%d", i);
		ic[i] = mkfile(name);
	}
	for (i = 0; i < 63; i++)
		CHECK(map(ic[i], 0, 16 * BS, 0) == 16 * BS);
	fill(p, MAXIO, 0, 2);
	for (;;) {
		error = vibefs_vfs_map(V, &ROOT, b, off, MAXIO, &n, &inlined);
		if (error != 0 || n == 0)
			break;
		put(b, off, p, n);
		CHECK(conclude(b, off, n) == 0);
		off += n;
		if (n < MAXIO)
			break;
	}
	CHECK(error == 0 || error == ENOSPC);
	CHECK(off > 16 * MIB);
	avail = stats().as_free_blocks;
	CHECK(avail >= stats().as_resv);
	/* A first write into preallocated space. */
	for (i = 0; i < 2000; i += 2) {
		error = vibefs_vfs_map(V, &ROOT, a, (uint64_t)i * BS, BS, &n,
		    &inlined);
		if (error != 0)
			break;
		put(a, (uint64_t)i * BS, p, BS);
		CHECK(conclude(a, (uint64_t)i * BS, BS) == 0);
	}
	CHECK(error == 0 || error == ENOSPC);
	/* An overwrite of what is written needs nothing. */
	CHECK(map(b, 0, BS, 0) == BS);
	CHECK(vibefs_ictx_pending(b->ic_ix) == 63);
	for (i = 0; i < 63; i++) {
		put(ic[i], 0, p, 16 * BS);
		CHECK(conclude(ic[i], 0, 16 * BS) == 0);
		CHECK(has(ic[i], 0, 16 * BS, 2));
		CHECK(vibefs_vfs_put(V, ic[i]) == 0);
	}
	CHECK(vibefs_vfs_data_error(V) == 0);
	CHECK(stats().as_resv == 0);
	CHECK(vibefs_vfs_put(V, a) == 0);
	CHECK(vibefs_vfs_put(V, b) == 0);
	free(p);
	end();
}

/* A data write that failed: everyone that asks is told, until unmount. */
static void
test_error(void)
{
	struct vibefs_ic *ic;
	struct vibefs_vfile *f = NULL;

	begin("error", 300);
	ic = mkfile("a");
	whole(ic, 0, unit, 1);
	CHECK(vibefs_vfs_sync(V) == 0);
	CHECK(vibefs_vfs_open(V, &ROOT, ic, VIBEFS_OPEN_READ, &f) == 0);
	CHECK(map(ic, unit, unit, 0) == unit);
	CHECK(vibefs_vfs_conclude(V, ic, unit, unit, 1) == 0);
	CHECK(size_of(ic) == unit);
	CHECK(vibefs_ictx_pending(ic->ic_ix) == 0);
	CHECK(vibefs_vfs_data_error(V) == EIO);
	CHECK(vibefs_vfs_sync(V) == EIO);
	CHECK(vibefs_vfs_sync(V) == EIO);
	CHECK(vibefs_vfs_close(V, f) == EIO);
	CHECK(vibefs_vfs_rdonly(V));
	CHECK(vibefs_vfs_put(V, ic) == 0);
	CHECK(vibefs_vfs_put(V, root) == 0);
	CHECK(vibefs_vfs_unmount(V, 0) == EIO);
	V = NULL;
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

/* A forced unmount with data pending leaves a consistent file system. */
static void
test_forced(void)
{
	struct vibefs_ic *ic;

	begin("forced", 300);
	ic = mkfile("a");
	CHECK(map(ic, 0, 32 * unit, 0) == 32 * unit);
	CHECK(vibefs_vfs_put(V, root) == 0);
	CHECK(vibefs_vfs_unmount(V, 1) == 0);
	V = NULL;
	CHECK(fs_problems() == 0);
	vmount(0);
	ic = look("a");
	CHECK(size_of(ic) == 0);
	CHECK(vibefs_vfs_put(V, ic) == 0);
	end();
}

#define CIO_THREADS	4
#define CIO_BLOCKS	256	/* of each thread */

static void *
cio_writer(void *arg)
{
	struct vibefs_ic *ic = ((struct cio_arg *)arg)->ic;
	unsigned t = ((struct cio_arg *)arg)->t, i, r;
	uint8_t p[2 * BS];

	for (r = 0; r < 3; r++)
		for (i = 0; i + 2 <= CIO_BLOCKS; i += 2) {
			uint64_t off = (uint64_t)(t * CIO_BLOCKS + i) * BS;

			fill(p, sizeof(p), off, r + t);
			CHECK(vibefs_vfs_write_shared(V, &ROOT, ic, off, p,
			    sizeof(p)) == 0);
		}
	return NULL;
}

/* Writes under the shared lock: what they accept and what they leave. */
static void
test_concurrent(void)
{
	size_t len = (size_t)CIO_THREADS * CIO_BLOCKS * BS, done = 0;
	uint8_t *p = malloc(len), *q = malloc(len);
	struct cio_arg arg[CIO_THREADS];
	pthread_t th[CIO_THREADS];
	struct vibefs_vfile *f = NULL;
	struct vibefs_ic *ic;
	unsigned t;

	begin("cio", 64);
	ic = mkfile("db");
	CHECK(vibefs_vfs_open(V, &ROOT, ic, VIBEFS_OPEN_WRITE |
	    VIBEFS_OPEN_READ, &f) == 0);
	/* A hole, past the end, unaligned: not this kind of write. */
	fill(p, len, 0, 9);
	CHECK(vibefs_vfs_write_shared(V, &ROOT, ic, 0, p, BS) == EAGAIN);
	CHECK(vibefs_vfs_write(V, &ROOT, f, 0, p, len, 0, &done) == 0 &&
	    done == len);
	CHECK(vibefs_vfs_write_shared(V, &ROOT, ic, len, p, BS) == EAGAIN);
	CHECK(vibefs_vfs_write_shared(V, &ROOT, ic, 512, p, BS) == EAGAIN);
	CHECK(vibefs_vfs_write_shared(V, &ROOT, ic, 0, p, 512) == EAGAIN);
	/* Each thread its own part of the file, all at once. */
	for (t = 0; t < CIO_THREADS; t++) {
		arg[t].ic = ic;
		arg[t].t = t;
		CHECK(pthread_create(&th[t], NULL, cio_writer, &arg[t]) == 0);
	}
	for (t = 0; t < CIO_THREADS; t++)
		CHECK(pthread_join(th[t], NULL) == 0);
	for (t = 0; t < CIO_THREADS; t++)
		fill(p + (size_t)t * CIO_BLOCKS * BS, (size_t)CIO_BLOCKS * BS,
		    (uint64_t)t * CIO_BLOCKS * BS, 2 + t);
	CHECK(vibefs_vfs_read(V, f, 0, q, len, &done) == 0 && done == len);
	CHECK(memcmp(p, q, len) == 0);
	CHECK(size_of(ic) == len);
	/* The flag, and the files that a directory with it makes. */
	CHECK(vibefs_vfs_set_cio(V, &ROOT, ic, 1) == 0);
	CHECK(vibefs_vfs_set_cio(V, &ROOT, root, 1) == 0);
	{
		struct vibefs_vattr a;
		struct vibefs_ic *in = mkfile("inherits");

		vibefs_vfs_getattr(V, ic, &a);
		CHECK(a.va_cio);
		vibefs_vfs_getattr(V, in, &a);
		CHECK(a.va_cio);
		CHECK(vibefs_vfs_put(V, in) == 0);
	}
	CHECK(vibefs_vfs_set_cio(V, &ROOT, root, 0) == 0);
	CHECK(vibefs_vfs_close(V, f) == 0);
	CHECK(vibefs_vfs_put(V, ic) == 0);
	vunmount();
	vmount(0);
	ic = look("db");
	CHECK(vibefs_vfs_open(V, &ROOT, ic, VIBEFS_OPEN_READ, &f) == 0);
	CHECK(vibefs_vfs_read(V, f, 0, q, len, &done) == 0 && done == len);
	CHECK(memcmp(p, q, len) == 0);
	CHECK(vibefs_vfs_close(V, f) == 0);
	CHECK(vibefs_vfs_put(V, ic) == 0);
	end();
	free(p);
	free(q);
}

/* The disk of the first data block of a file, and of its inode. */
static uint32_t
data_disk(struct vibefs_ic *ic)
{
	vibefs_baddr_t addr = 0;
	uint32_t n = 0, flags = 0;

	CHECK(vibefs_ic_bmap(ic, 0, &addr, &n, &flags) == 0 && n > 0);
	return vibefs_fs_region_dev(vibefs_vfs_mount_of(V)->mnt_fs,
	    vibefs_baddr_region(addr), NULL);
}

static uint32_t
inode_disk(struct vibefs_ic *ic)
{
	struct vibefs_iattr a;

	vibefs_ic_getattr(ic, &a);
	return vibefs_fs_region_dev(vibefs_vfs_mount_of(V)->mnt_fs,
	    vibefs_baddr_region(t_ino_addr(vibefs_vfs_mount_of(V)->mnt_fs,
	    a.ia_ino)), NULL);
}

static struct vibefs_ic *
mkfile_of(const char *name, size_t len)
{
	struct vibefs_vfile *f = NULL;
	uint8_t *p = malloc(len);
	struct vibefs_ic *ic;
	size_t done = 0;

	ic = mkfile(name);
	fill(p, len, 0, 3);
	CHECK(vibefs_vfs_open(V, &ROOT, ic, VIBEFS_OPEN_WRITE, &f) == 0);
	CHECK(vibefs_vfs_write(V, &ROOT, f, 0, p, len, 0, &done) == 0 &&
	    done == len);
	CHECK(vibefs_vfs_close(V, f) == 0);
	free(p);
	return ic;
}

/*
 * Two disks: a new file stays with its directory while the disks are about
 * as full; once one is much fuller, new directories and the data of new
 * files go to the other.
 */
static void
test_balance(void)
{
	struct vibefs_ic *ic, *dir = NULL;
	uint32_t home;

	timg_make(&ti, "balance", 2, 300 * MIB, 0);
	vmount(0);
	home = inode_disk(root);
	ic = mkfile_of("first", 4 * BS);
	CHECK(inode_disk(ic) == home && data_disk(ic) == home);
	CHECK(vibefs_vfs_put(V, ic) == 0);
	ic = mkfile_of("big", 90 * MIB);
	CHECK(data_disk(ic) == home);
	CHECK(vibefs_vfs_put(V, ic) == 0);
	vunmount();
	vmount(0);
	CHECK(vibefs_vfs_mkdir(V, &ROOT, root, "d", 1, 0755, &dir) == 0);
	CHECK(inode_disk(dir) != home);
	ic = mkfile_of("second", 4 * BS);
	CHECK(inode_disk(ic) == home && data_disk(ic) != home);
	CHECK(vibefs_vfs_put(V, ic) == 0);
	/* What a file already has stays together, past a hole too. */
	ic = look("first");
	CHECK(data_disk(ic) == home);
	{
		vibefs_baddr_t addr = 0;
		uint32_t n = 0, flags = 0;
		size_t done = 0;
		uint8_t p[BS];

		fill(p, BS, 0, 5);
		CHECK(vibefs_ic_write(ic, 1000 * BS, p, BS, &done) == 0);
		CHECK(vibefs_ic_bmap(ic, 1000, &addr, &n, &flags) == 0);
		CHECK(vibefs_fs_region_dev(vibefs_vfs_mount_of(V)->mnt_fs,
		    vibefs_baddr_region(addr), NULL) == home);
	}
	CHECK(vibefs_vfs_put(V, ic) == 0);
	CHECK(vibefs_vfs_put(V, dir) == 0);
	end();
}

int
main(void)
{
	test_basic();
	test_pieces();
	test_prealloc();
	test_crash();
	test_crash_sync();
	test_cut();
	test_split_under_write();
	test_async();
	test_hooks();
	test_inline();
	test_full();
	test_error();
	test_forced();
	test_concurrent();
	test_balance();
	return TEST_DONE("test_delalloc");
}
