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
 * The journal (vibefs_journal.h and the transaction of the cache): a file
 * system made with one mounts, works and unmounts clean; one that "crashes"
 * (every write fails from some point) is replayed at the next mount to
 * the state of the last transaction that was whole, at every point of
 * the commit, the checkpoint and the journal superblock; a read-only mount
 * with a committed transaction that is not in place says so; with a journal
 * too small for what is dirty the operations wait for commits; a missing,
 * unknown or damaged journal is refused and repaired as it should; and threads
 * that work while others sync leave a file system that checks.
 */

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vibefs_check.h"
#include "vibefs_ctl.h"
#include "vibefs_dir.h"
#include "vibefs_fsread.h"
#include "vibefs_journal.h"
#include "vibefs_meta.h"
#include "vibefs_inode.h"
#include "vibefs_fsck.h"
#include "vibefs_mount.h"
#include "vibefs_vfs.h"

#include "vibefs_test.h"
#include "vibefs_testimg.h"

#define MS		1000000ull
#define MIB		(1ull << 20)

static const uint8_t host[16] = { 0xc1, 0xc2, 0xc3, 0xc4, 5, 6, 7, 8,
    9, 10, 11, 12, 13, 14, 15, 16 };
static const struct vibefs_cred ROOT = { 0, 0, NULL, 0, 1 };

static struct timg ti;
static char msg[256];
static struct vibefs_vfs *V;

static int
vmount(int mflags)
{
	struct vibefs_mount_args a;
	struct vibefs_vfs_args va;
	int error;

	vibefs_mount_defaults(&a);
	a.ma_flags = mflags;
	a.ma_writeback_ns = 3600000 * MS;	/* only the syncs of the test */
	a.ma_host_id = host;
	a.ma_host_name = "host-j";
	memset(&va, 0, sizeof(va));
	va.va_flags = VIBEFS_VFS_STRICTATIME;
	V = NULL;
	error = vibefs_vfs_mount(ti.dev, (unsigned)ti.n, &a, &va, &V, msg,
	    sizeof(msg));
	return error;
}

static unsigned probs_n;
/* Did the last crash leave a committed transaction in the log? */
static int last_pending;

static void
report(void *arg, const char *problem)
{
	(*(unsigned *)arg)++;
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
	probs_n = n;
	return error != 0 ? -1 : (int)n;
}

static struct vibefs_ic *
root_node(void)
{
	struct vibefs_ic *r = NULL;

	CHECK(vibefs_vfs_root(V, &r) == 0 && r != NULL);
	return r;
}

static void
P(struct vibefs_ic *n)
{
	if (n != NULL)
		CHECK(vibefs_vfs_put(V, n) == 0);
}

static void
fill(uint8_t *buf, size_t len, unsigned seed)
{
	size_t i;

	for (i = 0; i < len; i++)
		buf[i] = (uint8_t)(seed * 131u + (unsigned)(i * 7u) +
		    (unsigned)(i >> 8));
}

static int
put_data(struct vibefs_ic *n, const void *buf, size_t len)
{
	struct vibefs_vfile *f = NULL;
	size_t d = 0;
	int error;

	error = vibefs_vfs_open(V, &ROOT, n, VIBEFS_OPEN_WRITE, &f);
	if (error != 0)
		return error;
	error = vibefs_vfs_write(V, &ROOT, f, 0, buf, len, 0, &d);
	if (error == 0 && d != len)
		error = EIO;
	CHECK(vibefs_vfs_close(V, f) == 0);
	return error;
}

static int
file_is(struct vibefs_ic *n, size_t len, unsigned seed)
{
	struct vibefs_vfile *f = NULL;
	uint8_t *want = malloc(len), *got = malloc(len);
	size_t d = 0;
	int ok = 0;

	fill(want, len, seed);
	if (vibefs_vfs_open(V, &ROOT, n, VIBEFS_OPEN_READ, &f) == 0) {
		ok = vibefs_vfs_read(V, f, 0, got, len, &d) == 0 && d == len &&
		    memcmp(want, got, len) == 0;
		CHECK(vibefs_vfs_close(V, f) == 0);
	}
	free(want);
	free(got);
	return ok;
}

static struct vibefs_ic *
mkfile(struct vibefs_ic *dir, const char *name, size_t len, unsigned seed)
{
	struct vibefs_ic *n = NULL;
	uint8_t *buf;
	int e;

	e = vibefs_vfs_create(V, &ROOT, dir, name, strlen(name), 0644, &n);
	if (e != 0 || n == NULL) {
		fprintf(stderr, "create %s: errno %d\n", name, e);
		exit(1);
	}
	if (len != 0) {
		buf = malloc(len);
		fill(buf, len, seed);
		CHECK(put_data(n, buf, len) == 0);
		free(buf);
	}
	return n;
}

/* The node of a name, or NULL. */
static struct vibefs_ic *
find(struct vibefs_ic *dir, const char *name)
{
	struct vibefs_ic *n = NULL;

	if (vibefs_vfs_lookup(V, &ROOT, dir, name, strlen(name), &n) != 0)
		return NULL;
	return n;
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

static void
new_image(const char *tag, uint64_t jblocks)
{
	ti_journal_blocks = (long)jblocks;
	timg_make(&ti, tag, 1, 300 * MIB, 0);
}

/*
 * Phases of work, each ended by a sync that makes it one transaction:
 * phase p makes the directory d<p> and the file f<p> (with data) in it
 * and removes f<p-1> from the root; phase 3 also renames and truncates.
 */
#define NPHASE	4
#define FLEN(p)	(5000u + 3000u * (unsigned)(p))

static void
do_phase(int p)
{
	struct vibefs_ic *root = root_node(), *d = NULL, *pd, *n;
	char name[32], pname[32];

	snprintf(name, sizeof(name), "d%d", p);
	CHECK(vibefs_vfs_mkdir(V, &ROOT, root, name, strlen(name), 0755,
	    &d) == 0);
	snprintf(name, sizeof(name), "f%d", p);
	n = mkfile(d, name, FLEN(p), (unsigned)p + 1);
	P(n);
	if (p > 0) {
		/* The file of the last phase gets a name here and loses its own. */
		snprintf(pname, sizeof(pname), "d%d", p - 1);
		pd = find(root, pname);
		CHECK(pd != NULL);
		snprintf(pname, sizeof(pname), "f%d", p - 1);
		n = find(pd, pname);
		CHECK(n != NULL);
		CHECK(vibefs_vfs_link(V, &ROOT, d, "old", 3, n) == 0);
		CHECK(vibefs_vfs_unlink(V, &ROOT, pd, pname, strlen(pname)) == 0);
		P(n);
		P(pd);
	}
	if (p == 3)
		CHECK(vibefs_vfs_rename(V, &ROOT, d, "f3", 2, root, "moved", 5) == 0);
	P(d);
	P(root);
}

/*
 * After a crash in the sync of phase P: phases before P are all there,
 * phase P is all there or not at all, phases after P are not.
 */
static void
verify_phases(int P_, int *committed)
{
	struct vibefs_ic *root = root_node(), *d[NPHASE], *f;
	char name[32];
	int p, there[NPHASE];

	for (p = 0; p < NPHASE; p++) {
		snprintf(name, sizeof(name), "d%d", p);
		d[p] = find(root, name);
		there[p] = d[p] != NULL;
	}
	for (p = 0; p < NPHASE; p++) {
		if (p < P_)
			CHECK(there[p]);
		if (p > P_)
			CHECK(!there[p]);
		if (!there[p])
			continue;
		/* Its own file, at its own name or (phase 3) at the root. */
		if (p == 3) {
			f = find(root, "moved");
			CHECK(find(d[p], "f3") == NULL);
		} else {
			snprintf(name, sizeof(name), "f%d", p);
			f = find(d[p], name);
			/* Phase p+1 took this name away if it was whole. */
			if (f == NULL)
				CHECK(p + 1 < NPHASE && there[p + 1]);
		}
		if (f != NULL) {
			CHECK(file_is(f, FLEN(p), (unsigned)p + 1));
			P(f);
			/* So phase p+1 is not there. */
			if (p + 1 < NPHASE && p != 3)
				CHECK(!there[p + 1]);
		}
		if (p > 0) {
			f = find(d[p], "old");
			CHECK(f != NULL);
			if (f != NULL) {
				CHECK(file_is(f, FLEN(p - 1), (unsigned)p));
				P(f);
			}
		}
	}
	for (p = 0; p < NPHASE; p++)
		P(d[p]);
	*committed = there[P_];
	P(root);
}

/* One run: phases 0..P-1 synced, phase P cut at the k-th write of its sync. */
static int
crash_run(int target, long k, int jblocks, int *ranout, int corrupt,
    int *corrupt_hit)
{
	int p, committed = 0, e;
	unsigned w0;

	new_image("jr", (uint64_t)jblocks);
	CHECK(vmount(0) == 0);
	for (p = 0; p < target; p++) {
		do_phase(p);
		CHECK(vibefs_vfs_sync(V) == 0);
	}
	do_phase(target);
	w0 = all_writes();
	ti_budget = k;
	e = vibefs_vfs_sync(V);
	ti_budget = -1;
	if (k >= 0 && e == 0 && ranout != NULL && all_writes() - w0 <= (unsigned)k)
		*ranout = 1;
	/* The machine stops: nothing more is written. */
	vibefs_vfs_drop(V);
	V = NULL;
	{
		/* Is a committed transaction waiting, and (corrupt) damage it? */
		struct vibefs_fs *fs;
		struct vibefs_journal *j;
		uint8_t *blk = malloc(4096);
		int pending = 0;

		CHECK(vibefs_fs_open(ti.dev, 1, &fs, msg, sizeof(msg)) == 0);
		CHECK(vibefs_journal_open(fs, &j) == 0);
		CHECK(vibefs_journal_pending(j, &pending, NULL, NULL) == 0);
		last_pending = pending;
		if (pending && corrupt) {
			vibefs_baddr_t a = vibefs_journal_base(j) + 2;

			CHECK(vibefs_fs_read(fs, a, blk) == 0);
			blk[100] ^= 0x5a;
			CHECK(vibefs_fs_write(fs, a, blk) == 0);
			*corrupt_hit += 1;
		}
		vibefs_journal_close(j);
		vibefs_fs_close(fs);
		free(blk);
	}

	/* Read-only: refuses if a committed transaction is not in place. */
	e = vmount(VIBEFS_MNT_RDONLY);
	if (e == 0) {
		verify_phases(target, &committed);
		CHECK(vibefs_vfs_unmount(V, 0) == 0);
		V = NULL;
	} else
		CHECK(e == EBUSY);
	/* Read-write: replays, with no force. */
	e = vmount(0);
	CHECK(e == 0);
	if (e == 0) {
		verify_phases(target, &committed);
		CHECK(vibefs_vfs_unmount(V, 0) == 0);
		V = NULL;
	}
	CHECK(fs_problems() == 0);
	timg_close(&ti);
	return committed;
}

static void
test_basic(void)
{
	struct vibefs_fs *fs;
	struct vibefs_journal *j;
	int p, e;

	new_image("jb", 1024);
	e = vibefs_fs_open(ti.dev, 1, &fs, msg, sizeof(msg));
	CHECK(e == 0);
	CHECK(vibefs_journal_open(fs, &j) == 0);
	CHECK(vibefs_journal_size(j) == 1024);
	CHECK(vibefs_journal_last(j) == 0);
	CHECK(vibefs_journal_capacity(j) > 900);
	vibefs_journal_close(j);
	vibefs_fs_close(fs);
	CHECK(fs_problems() == 0);

	CHECK(vmount(0) == 0);
	for (p = 0; p < NPHASE; p++) {
		do_phase(p);
		CHECK(vibefs_vfs_sync(V) == 0);
	}
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(fs_problems() == 0);
	CHECK(vmount(0) == 0);
	{
		int c;

		verify_phases(NPHASE - 1, &c);
		CHECK(c);
	}
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(fs_problems() == 0);

	/* The journal has been used: its sequence moved. */
	e = vibefs_fs_open(ti.dev, 1, &fs, msg, sizeof(msg));
	CHECK(e == 0);
	CHECK(vibefs_journal_open(fs, &j) == 0);
	CHECK(vibefs_journal_last(j) >= NPHASE);
	vibefs_journal_close(j);
	vibefs_fs_close(fs);
	timg_close(&ti);
}

static void
drop_log_feature(struct vibefs_sb *sb)
{
	vibefs_le64_set(&sb->sb_incompat,
	    vibefs_le64_get(&sb->sb_incompat) & ~VIBEFS_INCOMPAT_LOG);
}

static int
fsck(int nowrite, int rebuild, struct vibefs_fsck_result *res)
{
	struct vibefs_fsck_args fa;

	memset(&fa, 0, sizeof(fa));
	fa.fa_nowrite = nowrite;
	fa.fa_rebuild = rebuild;
	return vibefs_fsck(ti.dev, (unsigned)ti.n, &fa, res, msg, sizeof(msg));
}

/*
 * A file system without a journal, as older versions made them: nothing
 * mounts or repairs it, and nothing is written to it.
 */
static void
test_nojournal(void)
{
	struct vibefs_fsck_result res;
	struct vibefs_fs *fs;
	struct vibefs_journal *j;
	unsigned w;

	new_image("jn", -1);
	timg_edit_labels(&ti, drop_log_feature);
	w = all_writes();
	CHECK(vibefs_fs_open(ti.dev, 1, &fs, msg, sizeof(msg)) == 0);
	CHECK(vibefs_journal_open(fs, &j) == ENOENT);
	vibefs_fs_close(fs);
	CHECK(vmount(0) == ENOTSUP && strstr(msg, "no journal") != NULL);
	CHECK(vmount(VIBEFS_MNT_RDONLY) == ENOTSUP);
	CHECK(vmount(VIBEFS_MNT_RDONLY | VIBEFS_MNT_FORCE) == ENOTSUP);
	CHECK(fsck(0, 0, &res) == ENOTSUP && strstr(msg, "no journal") != NULL);
	CHECK(fsck(0, 1, &res) == ENOTSUP);
	CHECK(fs_problems() > 0);
	CHECK(all_writes() == w);
	timg_close(&ti);
}

/* Block 0 of the journal and the block of the log table. */
static void
journal_where(vibefs_baddr_t *base, vibefs_baddr_t *logtab)
{
	struct vibefs_inode ino;
	struct vibefs_journal *j = NULL;
	struct vibefs_fs *fs;
	int chk;

	CHECK(vibefs_fs_open(ti.dev, 1, &fs, msg, sizeof(msg)) == 0);
	CHECK(vibefs_journal_open(fs, &j) == 0);
	*base = vibefs_journal_base(j);
	vibefs_journal_close(j);
	CHECK(vibefs_fs_read_inode(fs, vibefs_le64_get(&fs->fs_sb.sb_logs),
	    &ino, &chk) == 0 && chk == VIBEFS_CHK_OK);
	CHECK(vibefs_fs_bmap(fs, &ino, 0, logtab, NULL) == 0);
	vibefs_fs_close(fs);
}

/* One byte of a metadata block changed behind everyone's back. */
static void
damage(vibefs_baddr_t a)
{
	struct vibefs_fs *fs;
	uint8_t blk[VIBEFS_META_SIZE];

	CHECK(vibefs_fs_open(ti.dev, 1, &fs, msg, sizeof(msg)) == 0);
	CHECK(vibefs_fs_read(fs, a, blk) == 0);
	blk[100] ^= 0x5a;
	CHECK(vibefs_fs_write(fs, a, blk) == 0);
	vibefs_fs_close(fs);
}

/* A phase synced, then the machine stops: the labels stay dirty. */
static void
dirty_image(const char *tag)
{
	new_image(tag, 512);
	CHECK(vmount(0) == 0);
	do_phase(0);
	CHECK(vibefs_vfs_sync(V) == 0);
	vibefs_vfs_drop(V);
	V = NULL;
}

/* The phase 0 of do_phase is there. */
static void
phase0_there(void)
{
	struct vibefs_ic *root = root_node(), *d, *f = NULL;

	d = find(root, "d0");
	CHECK(d != NULL);
	if (d != NULL)
		f = find(d, "f0");
	CHECK(f != NULL && file_is(f, FLEN(0), 1));
	P(f);
	P(d);
	P(root);
}

/* The read-only mount of a damaged journal: the data, and no write. */
static void
rescue(int flags)
{
	unsigned w = all_writes();

	CHECK(vmount(VIBEFS_MNT_RDONLY | flags) == 0);
	if (V == NULL)
		return;
	phase0_there();
	CHECK(vibefs_vfs_remount(V, 0, 0, msg, sizeof(msg)) == EROFS);
	CHECK(vibefs_vfs_remount(V, 0, VIBEFS_MNT_FORCE, msg,
	    sizeof(msg)) == EROFS);
	CHECK(vibefs_vfs_sync(V) == 0);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(all_writes() == w);
}

/* After the repair: whole, the data there, and writable. */
static void
repaired(void)
{
	CHECK(fs_problems() == 0);
	CHECK(vmount(0) == 0);
	if (V == NULL)
		return;
	phase0_there();
	do_phase(1);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(fs_problems() == 0);
}

/* Nothing applied, and nothing of an old transaction left to apply. */
static void
check_empty_journal(vibefs_baddr_t base)
{
	struct vibefs_journal *j = NULL;
	struct vibefs_fs *fs;
	uint8_t blk[VIBEFS_META_SIZE];
	uint64_t i, size = 0;
	int pending = 1;

	CHECK(vibefs_fs_open(ti.dev, 1, &fs, msg, sizeof(msg)) == 0);
	CHECK(vibefs_journal_open(fs, &j) == 0);
	CHECK(vibefs_journal_last(j) == 0);
	CHECK(vibefs_journal_pending(j, &pending, NULL, NULL) == 0 && !pending);
	size = vibefs_journal_size(j);
	vibefs_journal_close(j);
	for (i = 1; i < size; i++) {
		CHECK(vibefs_fs_read(fs, base + i, blk) == 0);
		CHECK(blk[0] == 0 && memcmp(blk, blk + 1,
		    sizeof(blk) - 1) == 0);
	}
	vibefs_fs_close(fs);
}

/*
 * A damaged journal superblock: no read-write mount; a read-only one if
 * the labels are clean, or with force; fsck puts an empty journal in its
 * place, after a stop without unmount only when asked.
 */
static void
test_damaged(void)
{
	struct vibefs_fsck_result res;
	vibefs_baddr_t base, logtab;
	unsigned w;

	new_image("jd", 512);
	CHECK(vmount(0) == 0);
	do_phase(0);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	journal_where(&base, &logtab);
	damage(base);
	w = all_writes();
	CHECK(vmount(0) == EBADMSG && strstr(msg, "fsck_vibefs") != NULL);
	CHECK(all_writes() == w);
	rescue(0);
	CHECK(fsck(1, 0, &res) == EBADMSG && res.fr_left > 0);
	CHECK(all_writes() == w);
	CHECK(fsck(0, 0, &res) == 0);
	CHECK(res.fr_journal_damaged && res.fr_journal_rebuilt &&
	    !res.fr_logtab_fixed);
	check_empty_journal(base);
	repaired();
	timg_close(&ti);

	dirty_image("je");
	journal_where(&base, &logtab);
	damage(base);
	w = all_writes();
	CHECK(vmount(0) == EBADMSG);
	CHECK(vmount(VIBEFS_MNT_FORCE) == EBADMSG);
	CHECK(vmount(VIBEFS_MNT_RDONLY) == EBADMSG &&
	    strstr(msg, "ro,force") != NULL);
	rescue(VIBEFS_MNT_FORCE);
	CHECK(fsck(0, 0, &res) == EIO && strstr(msg, "-J") != NULL);
	CHECK(res.fr_journal_damaged && !res.fr_journal_rebuilt);
	CHECK(all_writes() == w);
	CHECK(fsck(0, 1, &res) == 0);
	CHECK(res.fr_journal_rebuilt);
	repaired();
	timg_close(&ti);
}

/*
 * fsck of a damaged journal, each allocation failing in turn: out of memory
 * is never told as a journal that is lost.
 */
static void
test_damaged_nomem(void)
{
	struct vibefs_fsck_result res;
	vibefs_baddr_t base, logtab;
	int error;
	long k;

	new_image("jm", 512);
	journal_where(&base, &logtab);
	damage(base);
	/* Some failures are absorbed: the repair goes on, damaged again. */
	for (k = 0; k < 64; k++) {
		vibefs_user_alloc_fail_after = k;
		error = fsck(0, 0, &res);
		vibefs_user_alloc_fail_after = -1;
		if (error != 0 && strstr(msg, "is lost") != NULL) {
			fprintf(stderr, "allocation %ld: %s\n", k, msg);
			CHECK(0);
		}
		if (error != 0 && strstr(msg, "copy the data out") != NULL) {
			fprintf(stderr, "allocation %ld: %s\n", k, msg);
			CHECK(error != ENOMEM);
		}
		if (res.fr_journal_rebuilt)
			damage(base);
	}
	CHECK(fsck(0, 0, &res) == 0 && res.fr_journal_rebuilt);
	timg_close(&ti);
}

/*
 * The log table damaged with a transaction waiting: it is rewritten from
 * the inode of the journal and the transaction replayed, without asking.
 * A damaged superblock with the same: the new journal replays nothing of
 * what the old one held.
 */
static void
test_damaged_pending(void)
{
	struct vibefs_fsck_result res;
	struct vibefs_journal *j;
	struct vibefs_fs *fs;
	vibefs_baddr_t base, logtab;
	int table, pending;
	long k;

	for (table = 0; table < 2; table++) {
		/* The first cut of a sync that leaves it committed. */
		pending = 0;
		for (k = 0; k < 400 && !pending; k++) {
			dirty_image("jq");
			CHECK(vmount(0) == 0);
			do_phase(1);
			ti_budget = k;
			(void)vibefs_vfs_sync(V);
			ti_budget = -1;
			vibefs_vfs_drop(V);
			V = NULL;
			CHECK(vibefs_fs_open(ti.dev, 1, &fs, msg,
			    sizeof(msg)) == 0);
			CHECK(vibefs_journal_open(fs, &j) == 0);
			CHECK(vibefs_journal_pending(j, &pending, NULL,
			    NULL) == 0);
			vibefs_journal_close(j);
			vibefs_fs_close(fs);
			if (!pending)
				timg_close(&ti);
		}
		CHECK(pending);
		if (!pending)
			return;
		journal_where(&base, &logtab);
		damage(table ? logtab : base);
		if (table) {
			CHECK(fsck(0, 0, &res) == 0);
			CHECK(res.fr_logtab_fixed && res.fr_journal_pending &&
			    res.fr_journal_blocks > 0 &&
			    !res.fr_journal_rebuilt);
		} else {
			CHECK(fsck(0, 1, &res) == 0);
			CHECK(res.fr_journal_rebuilt &&
			    res.fr_journal_blocks == 0);
		}
		CHECK(fs_problems() == 0);
		/*
		 * The cut left nothing in place: the phase is there if its
		 * transaction was replayed, and gone with the old journal.
		 */
		CHECK(vmount(0) == 0);
		if (V != NULL) {
			int c;

			verify_phases(1, &c);
			CHECK(c == table);
			CHECK(vibefs_vfs_unmount(V, 0) == 0);
			V = NULL;
		}
		timg_close(&ti);
	}
}

/* A journal of a version this one does not know is left alone. */
static void
test_version(void)
{
	struct vibefs_fsck_result res;
	struct vibefs_journal *j;
	struct vibefs_jhdr *h;
	struct vibefs_fs *fs;
	vibefs_baddr_t base, logtab;
	uint8_t blk[VIBEFS_META_SIZE];
	unsigned w;

	new_image("jv", 512);
	journal_where(&base, &logtab);
	CHECK(vibefs_fs_open(ti.dev, 1, &fs, msg, sizeof(msg)) == 0);
	CHECK(vibefs_fs_read(fs, base, blk) == 0);
	h = (struct vibefs_jhdr *)(void *)blk;
	vibefs_le32_set(&h->jh_version, VIBEFS_JVERSION + 1);
	vibefs_le32_set(&h->jh_crc, vibefs_meta_crc(fs->fs_seed, blk,
	    VIBEFS_META_SIZE, VIBEFS_CRC_OFF));
	CHECK(vibefs_fs_write(fs, base, blk) == 0);
	CHECK(vibefs_journal_open(fs, &j) == ENOTSUP);
	vibefs_fs_close(fs);
	w = all_writes();
	CHECK(vmount(0) == ENOTSUP && strstr(msg, "version") != NULL);
	CHECK(vmount(VIBEFS_MNT_RDONLY) == ENOTSUP);
	CHECK(fsck(0, 0, &res) == ENOTSUP);
	CHECK(fsck(0, 1, &res) == ENOTSUP && !res.fr_journal_rebuilt);
	CHECK(all_writes() == w);
	timg_close(&ti);
}

/* The rebuild stopped at every write: run again, it finishes. */
static void
test_rebuild_cut(void)
{
	struct vibefs_fsck_result res;
	vibefs_baddr_t base, logtab;
	long k;
	int e = EIO;

	for (k = 0; k < 200 && e != 0; k++) {
		new_image("jx", 64);
		CHECK(vmount(0) == 0);
		do_phase(0);
		CHECK(vibefs_vfs_unmount(V, 0) == 0);
		V = NULL;
		journal_where(&base, &logtab);
		damage(base);
		ti_budget = k;
		e = fsck(0, 0, &res);
		ti_budget = -1;
		CHECK(fsck(0, 0, &res) == 0);
		repaired();
		timg_close(&ti);
	}
	CHECK(e == 0 && k > 64);
	fprintf(stderr, "rebuild: %ld cut points\n", k);
}

/*
 * Crash at every write of the sync of a phase, for several phases: after
 * the replay the file system checks and holds a whole prefix of the work.
 */
static void
test_crash(void)
{
	int target, ranout, committed, ncommit = 0, nlost = 0, hit, hits = 0;
	long k, firstpend;

	for (target = 0; target < NPHASE; target++) {
		ranout = 0;
		firstpend = -1;
		for (k = 0; k < 400 && !ranout; k++) {
			committed = crash_run(target, k, 1024, &ranout, 0, &hit);
			if (last_pending && firstpend < 0)
				firstpend = k;
			if (committed)
				ncommit++;
			else
				nlost++;
		}
		/*
		 * The write of the log that stopped half way: at the first cut
		 * where the commit is whole (nothing is in place yet) an image is
		 * bad, and the transaction must not count.
		 */
		if (firstpend >= 0) {
			hit = 0;
			committed = crash_run(target, firstpend, 1024, &ranout, 1,
			    &hit);
			if (hit) {
				hits++;
				CHECK(!committed);
			}
		}
		fprintf(stderr, "crash sweep phase %d: %ld cut points\n",
		    target, k);
	}
	/* Both outcomes happened: cut before the commit, and after it. */
	CHECK(ncommit > 0 && nlost > 0);
	CHECK(hits > 0);
}

/*
 * What these operations dirty together does not fit in the journal: they wait
 * for a commit where it is needed (it is never split: see test_atomic).
 */
static void
test_small(void)
{
	struct vibefs_ic *root, *n;
	char name[32];
	int i;

	new_image("js", 64);
	CHECK(vmount(0) == 0);
	root = root_node();
	for (i = 0; i < 300; i++) {
		snprintf(name, sizeof(name), "file%d", i);
		n = mkfile(root, name, 100, (unsigned)i);
		P(n);
	}
	CHECK(vibefs_vfs_sync(V) == 0);
	for (i = 0; i < 300; i += 2) {
		snprintf(name, sizeof(name), "file%d", i);
		CHECK(vibefs_vfs_unlink(V, &ROOT, root, name, strlen(name)) == 0);
	}
	P(root);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

struct thr {
	int	t_id;
	int	t_stop;
	int	t_err;
};

static void *
worker(void *arg)
{
	struct thr *t = arg;
	struct vibefs_ic *root = root_node(), *d = NULL, *n;
	char dn[32], fn[32];
	int i = 0, e;

	snprintf(dn, sizeof(dn), "w%d", t->t_id);
	e = vibefs_vfs_mkdir(V, &ROOT, root, dn, strlen(dn), 0755, &d);
	if (e != 0) {
		t->t_err = e;
		return NULL;
	}
	while (!__atomic_load_n(&t->t_stop, __ATOMIC_SEQ_CST)) {
		snprintf(fn, sizeof(fn), "x%d", i % 40);
		n = NULL;
		e = vibefs_vfs_create(V, &ROOT, d, fn, strlen(fn), 0644, &n);
		if (e == 0) {
			uint8_t buf[3000];

			fill(buf, sizeof(buf), (unsigned)i);
			(void)put_data(n, buf, sizeof(buf));
			(void)vibefs_vfs_put(V, n);
		} else if (e == EEXIST)
			(void)vibefs_vfs_unlink(V, &ROOT, d, fn, strlen(fn));
		else {
			t->t_err = e;
			break;
		}
		i++;
	}
	(void)vibefs_vfs_put(V, d);
	(void)vibefs_vfs_put(V, root);
	return NULL;
}

static void
test_threads(void)
{
	pthread_t th[4];
	struct thr t[4];
	int i;

	new_image("jt", 2048);
	CHECK(vmount(0) == 0);
	for (i = 0; i < 4; i++) {
		memset(&t[i], 0, sizeof(t[i]));
		t[i].t_id = i;
		CHECK(pthread_create(&th[i], NULL, worker, &t[i]) == 0);
	}
	for (i = 0; i < 30; i++) {
		CHECK(vibefs_vfs_sync(V) == 0);
		ti_sleep_ms(10);
	}
	for (i = 0; i < 4; i++)
		__atomic_store_n(&t[i].t_stop, 1, __ATOMIC_SEQ_CST);
	for (i = 0; i < 4; i++) {
		pthread_join(th[i], NULL);
		CHECK(t[i].t_err == 0);
	}
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

/*
 * A directory whose parent is not the one that names it is not reached by
 * that name, until vibefsck sets the parent right.
 */
static void
test_parent_fix(void)
{
	struct vibefs_icreate cr;
	struct vibefs_fsck_result res;
	struct vibefs_fsck_args fa;
	struct vibefs_mount_args a;
	struct vibefs_mount *m = NULL;
	struct vibefs_ic *root = NULL, *x = NULL, *y = NULL, *s = NULL;

	new_image("jp", 1024);
	vibefs_mount_defaults(&a);
	CHECK(vibefs_mount(ti.dev, 1, &a, &m, msg, sizeof(msg)) == 0);
	CHECK(vibefs_dir_root(m->mnt_ictx, 0, &root) == 0);
	memset(&cr, 0, sizeof(cr));
	cr.cr_mode = VIBEFS_S_IFDIR | 0755;
	CHECK(vibefs_dir_create(root, "x", 1, &cr, &x) == 0);
	CHECK(vibefs_dir_create(root, "y", 1, &cr, &y) == 0);
	CHECK(vibefs_dir_create(x, "s", 1, &cr, &s) == 0);
	CHECK(vibefs_dir_set_parent(s, vibefs_ic_ino(y)) == 0);
	(void)vibefs_ic_put(s);
	s = NULL;
	CHECK(vibefs_dir_lookup(x, "s", 1, &s) == EBADMSG && s == NULL);
	(void)vibefs_ic_put(x);
	(void)vibefs_ic_put(y);
	(void)vibefs_ic_put(root);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 1);

	memset(&fa, 0, sizeof(fa));
	CHECK(vibefs_fsck(ti.dev, 1, &fa, &res, msg, sizeof(msg)) == 0);
	CHECK(fs_problems() == 0);
	CHECK(vibefs_mount(ti.dev, 1, &a, &m, msg, sizeof(msg)) == 0);
	CHECK(vibefs_dir_root(m->mnt_ictx, 0, &root) == 0);
	CHECK(vibefs_dir_lookup(root, "x", 1, &x) == 0);
	CHECK(vibefs_dir_lookup(x, "s", 1, &s) == 0);
	(void)vibefs_ic_put(s);
	(void)vibefs_ic_put(x);
	/* A root that is not its own parent is not used. */
	x = NULL;
	CHECK(vibefs_dir_set_parent(root, 13) == 0);
	(void)vibefs_ic_put(root);
	root = NULL;
	CHECK(vibefs_dir_root(m->mnt_ictx, 0, &root) == EBADMSG &&
	    root == NULL);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 1);
	CHECK(vibefs_fsck(ti.dev, 1, &fa, &res, msg, sizeof(msg)) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

/*
 * A transaction that is in the journal and cannot be put in place: who
 * frees one of its blocks must not wait for it for ever.
 */
static void
test_stuck_checkpoint(void)
{
	struct vibefs_icreate cr;
	struct vibefs_mount_args a;
	struct vibefs_mount *m = NULL;
	struct vibefs_ic *root = NULL, *d = NULL, *n;
	struct vibefs_inode ino;
	struct vibefs_fs *fs;
	uint64_t lo = 0, jlo = 0;
	char name[64];
	unsigned i;
	int chk;

	new_image("jk", 512);
	CHECK(vibefs_fs_open(ti.dev, 1, &fs, msg, sizeof(msg)) == 0);
	CHECK(vibefs_fs_read_inode(fs, VIBEFS_SINO_JOURNAL, &ino, &chk) == 0);
	lo = fs->fs_disks[0].fd_part_off + (fs->fs_r0_pos +
	    vibefs_baddr_block(vibefs_le64_get(&ino.i_u.ext.ie_ext[0].e_addr)) +
	    vibefs_le32_get(&ino.i_u.ext.ie_ext[0].e_len)) * VIBEFS_META_SIZE;
	/* The first block is the journal superblock; transactions follow. */
	jlo = lo - (vibefs_le32_get(&ino.i_u.ext.ie_ext[0].e_len) - 1) *
	    (uint64_t)VIBEFS_META_SIZE;
	vibefs_fs_close(fs);

	alarm(120);
	vibefs_mount_defaults(&a);
	CHECK(vibefs_mount(ti.dev, 1, &a, &m, msg, sizeof(msg)) == 0);
	CHECK(vibefs_dir_root(m->mnt_ictx, 0, &root) == 0);
	memset(&cr, 0, sizeof(cr));
	cr.cr_mode = VIBEFS_S_IFDIR | 0755;
	CHECK(vibefs_dir_create(root, "d", 1, &cr, &d) == 0);
	cr.cr_mode = VIBEFS_S_IFREG | 0644;
	for (i = 0; i < 300; i++) {
		snprintf(name, sizeof(name), "a-long-enough-name-%03u", i);
		n = NULL;
		CHECK(vibefs_dir_create(d, name, strlen(name), &cr, &n) == 0);
		(void)vibefs_ic_put(n);
	}

	ti.w[0]->w_flo = lo;
	ti.w[0]->w_fhi = UINT64_MAX - 1;
	ti.w[0]->w_fail = 1;
	CHECK(vibefs_mount_sync(m) != 0);
	/* The names go: the nodes of the directory are merged and freed. */
	for (i = 0; i < 300; i++) {
		snprintf(name, sizeof(name), "a-long-enough-name-%03u", i);
		(void)vibefs_dir_unlink(d, name, strlen(name));
	}
	/*
	 * The stuck transaction can be written again, the next one cannot
	 * be committed, and the power goes: what is on the disk must be the
	 * whole of the first, freed blocks included.
	 */
	ti.w[0]->w_flo = jlo;
	ti.w[0]->w_fhi = lo;
	CHECK(vibefs_mount_sync(m) != 0);
	ti.w[0]->w_flo = 0;
	ti.w[0]->w_fhi = UINT64_MAX;
	CHECK(fs_problems() == 0);
	ti.w[0]->w_fail = 0;
	(void)vibefs_ic_put(d);
	(void)vibefs_ic_put(root);
	CHECK(vibefs_unmount(m) == 0);
	alarm(0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

int
main(void)
{
	test_basic();
	test_nojournal();
	test_stuck_checkpoint();
	test_damaged();
	test_damaged_nomem();
	test_damaged_pending();
	test_version();
	test_rebuild_cut();
	test_parent_fix();
	test_crash();
	test_small();
	test_threads();
	return TEST_DONE("test_journal");
}
