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
 * with a committed transaction that is not in place says so; a journal
 * too small for what is dirty splits its commits; and threads that work
 * while others sync leave a file system that checks.
 */

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vibefs_check.h"
#include "vibefs_dir.h"
#include "vibefs_fsread.h"
#include "vibefs_journal.h"
#include "vibefs_meta.h"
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

/* Without a journal: nothing changed. */
static void
test_nojournal(void)
{
	struct vibefs_fs *fs;
	struct vibefs_journal *j;

	new_image("jn", 0);
	CHECK(vibefs_fs_open(ti.dev, 1, &fs, msg, sizeof(msg)) == 0);
	CHECK(vibefs_journal_open(fs, &j) == ENOENT);
	vibefs_fs_close(fs);
	CHECK(vmount(0) == 0);
	do_phase(0);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(fs_problems() == 0);
	timg_close(&ti);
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
 * A journal too small for what is dirty splits the commits: still a
 * file system that checks.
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

int
main(void)
{
	test_basic();
	test_nojournal();
	test_crash();
	test_small();
	test_threads();
	return TEST_DONE("test_journal");
}
