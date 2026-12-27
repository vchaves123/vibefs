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
 * Atomicity of metadata transactions.  Each case cuts the power at a point
 * where one operation is, or may be, only partly in the journal, replays,
 * and requires the file system to check.  Journals have the minimum size
 * newfs accepts, or less where only that makes a transaction overflow (older
 * file systems have such journals).
 *
 * reap:  the commit the background writer makes on its timer runs while
 *        the orphan list is being processed at a remount to read-write.
 * flush: the same while a sync deletes a file it holds the last
 *        reference of.
 * fsck:  the name repairs of fsck dirty more than the journal holds.
 * orphans: a mount processes more orphans than one transaction holds.
 * pile:  one sync deletes more files than one transaction holds.
 * split, fallocate, truncate, delete, rename, write: one operation that
 *        dirties more blocks than the journal holds, which is made of
 *        several transactions.  After a cut at any of them the file is as
 *        the operation found it, or as it leaves it, or part of the way
 *        where that is allowed, and its data is right.
 * sum:   the same for operations at the same time that fit one by one.
 * overflow: what is dirtied outside the rules is never written in part.
 * mix:   the long operations with freezes and remounts in between.
 * tail:  a truncation frees every block past the size, on the journals of
 *        a few blocks where that is close to what one transaction holds.
 * gate:  the operations enter in order of arrival; who lets them in for a
 *        moment returns; an operation enters only with room for it; a big
 *        file deleted is freed by who deleted it, before it returns.
 * trim:  a TRIM and a remount to read-only at the same time.
 * labels: two cuts in a row, each in the middle of the write of a label.
 */

#include <errno.h>
#include <pthread.h>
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
#include "vibefs_inode.h"
#include "vibefs_inode_priv.h"	/* to forge the state of flush */
#include "vibefs_meta.h"
#include "vibefs_mount.h"
#include "vibefs_vfs.h"

#include "vibefs_test.h"
#include "vibefs_testimg.h"

#define MS		1000000ull
#define GIB		(1ull << 30)
#define NSHOW		6
#define MAXMARKS	1024
#define MAXCUTS		6	/* cuts tried of a long run */
#define NFLUSHCUTS	32

static const uint8_t host[16] = { 0xa1, 0xa2, 0xa3, 0xa4, 5, 6, 7, 8,
    9, 10, 11, 12, 13, 14, 15, 16 };
static const struct vibefs_cred ROOT = { 0, 0, NULL, 0, 1 };

static struct timg ti;
static char msg[256];

/* ---- A device on top of the test one: marks and a read hook ---------- */

static struct vibefs_dev *below;
static struct vibefs_dev hdev;
static struct vibefs_dev_ops hops;
static uint64_t jsb_off;		/* the journal superblock */
static long nwrites;			/* writes since the last reset */
static long marks[MAXMARKS];		/* writes after which jsb changed */
static int nmarks;
static long fmarks[MAXMARKS];		/* writes done at each flush */
static int nfmarks;
static void (*read_hook)(void);
static void (*jsb_hook)(void);		/* after a write of jsb */
static void (*label_hook)(void);	/* before a write of a label */
static void (*discard_hook)(void);
static int tear_at = -1;		/* this label write, from 0, is cut */
static size_t tear_len;			/* after so many bytes */
static int h_dead;			/* and nothing is written after it */
static void	undo_note(uint64_t off, size_t len);

static int
h_read(struct vibefs_dev *d, uint64_t off, void *buf, size_t len)
{
	(void)d;
	if (read_hook != NULL)
		read_hook();
	return vibefs_dev_read(below, off, buf, len);
}

static int
h_write(struct vibefs_dev *d, uint64_t off, const void *buf, size_t len)
{
	long n;
	int error;

	(void)d;
	if (h_dead)
		return EIO;
	if (len == VIBEFS_LABEL_SIZE && label_hook != NULL)
		label_hook();
	if (len == VIBEFS_LABEL_SIZE && tear_at >= 0 && tear_at-- == 0) {
		h_dead = 1;
		CHECK(vibefs_dev_write(below, off, buf, tear_len) == 0);
		return EIO;
	}
	undo_note(off, len);
	error = vibefs_dev_write(below, off, buf, len);
	n = __atomic_add_fetch(&nwrites, 1, __ATOMIC_SEQ_CST);
	if (error == 0 && off == jsb_off && nmarks < MAXMARKS)
		marks[nmarks++] = n;
	if (off == jsb_off && jsb_hook != NULL)
		jsb_hook();
	return error;
}

static int
h_discard(struct vibefs_dev *d, uint64_t off, uint64_t len)
{
	(void)d;
	(void)off;
	(void)len;
	if (discard_hook != NULL)
		discard_hook();
	return 0;
}

static int
h_flush(struct vibefs_dev *d)
{
	(void)d;
	if (nfmarks < MAXMARKS)
		fmarks[nfmarks++] = __atomic_load_n(&nwrites, __ATOMIC_SEQ_CST);
	return 0;		/* a crash is ti_budget: no fsync needed */
}

static void
h_close(struct vibefs_dev *d)
{
	(void)d;
	vibefs_dev_close(below);
}

static void
new_image(const char *tag, uint64_t size, uint64_t jblocks)
{
	struct vibefs_inode ino;
	struct vibefs_fs *fs;
	int chk;

	ti_journal_blocks = (long)jblocks;
	timg_make(&ti, tag, 1, size, 0);
	CHECK(vibefs_fs_open(ti.dev, 1, &fs, msg, sizeof(msg)) == 0);
	CHECK(vibefs_fs_read_inode(fs, VIBEFS_SINO_JOURNAL, &ino, &chk) == 0);
	jsb_off = fs->fs_disks[0].fd_part_off + (fs->fs_r0_pos +
	    vibefs_baddr_block(vibefs_le64_get(&ino.i_u.ext.ie_ext[0].e_addr)))
	    * VIBEFS_META_SIZE;
	vibefs_fs_close(fs);
	below = ti.dev[0];
	hdev = *below;
	hops = *below->dv_ops;
	hops.d_read = h_read;
	hops.d_write = h_write;
	hops.d_flush = h_flush;
	hops.d_close = h_close;
	hops.d_write_async = NULL;
	hops.d_discard = h_discard;
	hdev.dv_ops = &hops;
	ti.dev[0] = &hdev;
	nwrites = 0;
	nmarks = 0;
	nfmarks = 0;
}

static void
margs(struct vibefs_mount_args *a, int flags)
{
	vibefs_mount_defaults(a);
	a->ma_flags = flags;
	a->ma_writeback_ns = 3600000 * MS;	/* only the syncs of the test */
	a->ma_host_id = host;
	a->ma_host_name = "host-a";
}

/* ---- The check ------------------------------------------------------- */

struct probs {
	unsigned	n, other;	/* other: not an unnamed inode */
};

static void
report(void *arg, const char *problem)
{
	struct probs *p = arg;

	p->n++;
	if (strstr(problem, "not named by any directory") == NULL &&
	    strstr(problem, "too many problems") == NULL) {
		if (p->other++ < NSHOW)
			fprintf(stderr, "    check: %s\n", problem);
	}
}

static struct probs
check(void)
{
	struct probs p = { 0, 0 };
	struct vibefs_fs *fs;
	unsigned np;

	if (vibefs_fs_open(ti.dev, 1, &fs, msg, sizeof(msg)) != 0) {
		fprintf(stderr, "    open: %s\n", msg);
		p.n = p.other = 1;
		return p;
	}
	CHECK(vibefs_check(fs, report, &p, &np) == 0);
	vibefs_fs_close(fs);
	return p;
}

/* The next start: replay and whatever a mount does, then unmount. */
static void
restart(void)
{
	struct vibefs_mount_args a;
	struct vibefs_mount *m = NULL;
	int error;

	margs(&a, 0);
	error = vibefs_mount(ti.dev, 1, &a, &m, msg, sizeof(msg));
	if (error != 0)
		fprintf(stderr, "    mount: %s\n", msg);
	CHECK(error == 0);
	if (error == 0)
		CHECK(vibefs_unmount(m) == 0);
}

static int
run_fsck(void)
{
	struct vibefs_fsck_args fa;
	struct vibefs_fsck_result res;
	int error;

	memset(&fa, 0, sizeof(fa));
	error = vibefs_fsck(ti.dev, 1, &fa, &res, msg, sizeof(msg));
	if (error != 0)
		fprintf(stderr, "    fsck: errno %d %s\n", error, msg);
	return error;
}

/* The i-th of the cuts tried, spread over all n of them. */
static int
ncuts_tried(int n)
{
	return n < MAXCUTS ? n : MAXCUTS;
}

static long
cut_tried(const long *cuts, int n, int i)
{
	return cuts[i * n / ncuts_tried(n)];
}

/* ---- Operations bigger than a transaction ---------------------------- */

/*
 * The image is made once; what a run writes on it is taken back after it,
 * so that each cut starts from the same file system.
 */
struct undo {
	struct undo	*next;
	uint64_t	off;
	size_t		len;
	uint8_t		old[];
};

static struct undo *undo_log;
static int undo_on;
static pthread_mutex_t undo_lock = PTHREAD_MUTEX_INITIALIZER;

static void
undo_note(uint64_t off, size_t len)
{
	struct undo *u;

	if (!undo_on)
		return;
	u = malloc(sizeof(*u) + len);
	if (u == NULL)
		abort();
	u->off = off;
	u->len = len;
	pthread_mutex_lock(&undo_lock);
	if (vibefs_dev_read(below, off, u->old, len) != 0)
		abort();
	u->next = undo_log;
	undo_log = u;
	pthread_mutex_unlock(&undo_lock);
}

static void
undo_all(void)
{
	struct undo *u;

	while ((u = undo_log) != NULL) {
		CHECK(vibefs_dev_write(below, u->off, u->old, u->len) == 0);
		undo_log = u->next;
		free(u);
	}
}

/*
 * A journal of LJ_BLOCKS holds 125 blocks of metadata: 125 bitmap blocks are
 * 15 GiB of a file. split keeps the smallest journal that newfs makes.
 */
#define LJ_BLOCKS	128
#define LCUTS		8
#define LTHREADS	4
#define PAT		(2 * TI_MIB)	/* bytes of data in the files */
#define UNIT		4096u

static uint8_t pat[PAT], got[PAT];
static uint64_t lbig;			/* size of "big" */

static void
pat_fill(uint8_t seed)
{
	size_t i;

	for (i = 0; i < PAT; i++)
		pat[i] = (uint8_t)(seed + i / UNIT * 7 + i % 251);
}

static struct vibefs_vfs *
lmount(void)
{
	struct vibefs_mount_args a;
	struct vibefs_vfs_args va;
	struct vibefs_vfs *v = NULL;

	margs(&a, 0);
	memset(&va, 0, sizeof(va));
	CHECK(vibefs_vfs_mount(ti.dev, 1, &a, &va, &v, msg, sizeof(msg)) == 0);
	if (v == NULL) {
		fprintf(stderr, "    mount: %s\n", msg);
		exit(1);
	}
	return v;
}

/* Opens name, made if make is set; NULL: no such file. */
static struct vibefs_vfile *
lopen(struct vibefs_vfs *v, const char *name, int make)
{
	struct vibefs_ic *root = NULL, *n = NULL;
	struct vibefs_vfile *f = NULL;
	int error;

	CHECK(vibefs_vfs_root(v, &root) == 0);
	if (make)
		error = vibefs_vfs_create(v, &ROOT, root, name, strlen(name),
		    0644, &n);
	else
		error = vibefs_vfs_lookup(v, &ROOT, root, name, strlen(name),
		    &n);
	(void)vibefs_vfs_put(v, root);
	if (error != 0)
		return NULL;
	error = vibefs_vfs_open(v, &ROOT, n, VIBEFS_OPEN_READ |
	    VIBEFS_OPEN_WRITE, &f);
	CHECK(error == 0 || error == EROFS);	/* a remount, in mix */
	(void)vibefs_vfs_put(v, n);
	return error == 0 ? f : NULL;
}

static uint64_t
lsize(struct vibefs_vfs *v, struct vibefs_vfile *f, uint64_t *bytes)
{
	struct vibefs_vattr va;

	vibefs_vfs_getattr(v, vibefs_vfs_file_node(f), &va);
	if (bytes != NULL)
		*bytes = va.va_blocks * 512;
	return va.va_size;
}

static int
lsetsize(struct vibefs_vfs *v, struct vibefs_vfile *f, uint64_t size)
{
	struct vibefs_vsetattr sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_mask = VIBEFS_VA_SIZE;
	sa.sa_size = size;
	return vibefs_vfs_fsetattr(v, &ROOT, f, &sa);
}

static void
lread(struct vibefs_vfs *v, struct vibefs_vfile *f, uint64_t off, size_t len)
{
	size_t done = 0;

	memset(got, 0xaa, len);
	CHECK(vibefs_vfs_read(v, f, (int64_t)off, got, len, &done) == 0);
	CHECK(done == len);
}

static void
lwrite(struct vibefs_vfs *v, struct vibefs_vfile *f, const uint8_t *buf,
    size_t len)
{
	size_t done = 0;

	CHECK(vibefs_vfs_write(v, &ROOT, f, 0, buf, len, 0, &done) == 0);
	CHECK(done == len);
}

/* "big": PAT bytes of data and then blocks not written, size bytes. */
static void
lprep(const char *tag, uint64_t disk, uint64_t jblocks, uint64_t size)
{
	struct vibefs_vfs *v;
	struct vibefs_vfile *f;

	new_image(tag, disk, jblocks);
	v = lmount();
	f = lopen(v, "keep", 1);
	pat_fill(3);
	lwrite(v, f, pat, PAT);
	(void)vibefs_vfs_close(v, f);
	lbig = size;
	if (size != 0) {
		f = lopen(v, "big", 1);
		pat_fill(1);
		lwrite(v, f, pat, PAT);
		/* In pieces that also the old code took in one transaction. */
		for (; size > 0; size -= size < GIB ? size : GIB) {
			uint64_t n = size < GIB ? size : GIB;

			CHECK(vibefs_vfs_fallocate(v, &ROOT, f,
			    (int64_t)(size - n), (int64_t)n,
			    VIBEFS_FALLOC_KEEP_SIZE) == 0);
			CHECK(vibefs_vfs_sync(v) == 0);
		}
		CHECK(lsetsize(v, f, lbig) == 0);
		(void)vibefs_vfs_close(v, f);
	}
	CHECK(vibefs_vfs_unmount(v, 0) == 0);
}

/* What is there in every run: the other file, and the space adds up. */
static void
lcommon(struct vibefs_vfs *v)
{
	struct vibefs_vfile *f = lopen(v, "keep", 0);

	CHECK(f != NULL);
	if (f == NULL)
		return;
	CHECK(lsize(v, f, NULL) == PAT);
	pat_fill(3);
	lread(v, f, 0, PAT);
	CHECK(memcmp(got, pat, PAT) == 0);
	(void)vibefs_vfs_close(v, f);
}

struct lcase {
	const char	*tag;
	void		(*prep)(void);
	void		(*op)(struct vibefs_vfs *v, int whole);
	/* After the crash and the next mount; whole: there was no crash. */
	void		(*see)(struct vibefs_vfs *v, int whole);
};

static void
lrun(const struct lcase *c, long cut)
{
	struct vibefs_vfs *v = lmount();

	/* Nothing pending of the mount itself. */
	CHECK(vibefs_vfs_sync(v) == 0);
	nwrites = 0;
	nmarks = 0;
	nfmarks = 0;
	ti_budget = cut;
	c->op(v, cut < 0);
	/* The second frees what the first had pending. */
	(void)vibefs_vfs_sync(v);
	(void)vibefs_vfs_sync(v);
	vibefs_vfs_drop(v);		/* the machine stops */
	ti_budget = -1;
}

static void
test_large(const struct lcase *c)
{
	static long cuts[MAXMARKS];
	struct vibefs_vfs *v;
	struct probs p;
	int i, n, ncuts = 0, bad = 0;
	long cut;

	c->prep();
	undo_on = 1;
	n = 0;
	for (i = -1; i < n; i++) {
		cut = i < 0 ? -1 : cuts[(i + 1) * ncuts / (n + 1)];
		lrun(c, cut);
		if (i < 0) {
			ncuts = nfmarks;
			memcpy(cuts, fmarks, sizeof(cuts));
			CHECK(ncuts > 1);
			n = ncuts - 1 < LCUTS ? ncuts - 1 : LCUTS;
			fprintf(stderr, "%s: %d flushes\n", c->tag, ncuts);
		}
		v = lmount();
		lcommon(v);
		c->see(v, i < 0);
		CHECK(vibefs_vfs_unmount(v, 0) == 0);
		p = check();
		if (p.n != 0 && bad++ < NSHOW)
			fprintf(stderr, "%s: cut after write %ld: %u "
			    "problems after the next mount\n", c->tag, cut,
			    p.n);
		undo_all();
	}
	CHECK(bad == 0);
	undo_on = 0;
	timg_close(&ti);
}

/* fallocate: the size changes when all the blocks are there. */

static void
falloc_prep(void)
{
	lprep("afalloc", 24 * GIB, LJ_BLOCKS, 0);
	lbig = 20 * GIB;
}

/* The same with the smallest journal of newfs. */
static void
split_prep(void)
{
	lprep("asplit", 128 * GIB, VIBEFS_MKFS_JOURNAL_MIN, 0);
	lbig = 100 * GIB;
}

static void
falloc_op(struct vibefs_vfs *v, int whole)
{
	struct vibefs_vfile *f = lopen(v, "big", 1);
	int error;

	if (f == NULL)
		return;
	error = vibefs_vfs_fallocate(v, &ROOT, f, 0, (int64_t)lbig, 0);
	CHECK(!whole || error == 0);
	(void)vibefs_vfs_close(v, f);
}

static void
falloc_see(struct vibefs_vfs *v, int whole)
{
	struct vibefs_vfile *f = lopen(v, "big", 0);
	uint64_t size, bytes;

	CHECK(!whole || f != NULL);
	if (f == NULL)
		return;
	size = lsize(v, f, &bytes);
	CHECK(size == lbig || (size == 0 && !whole));
	CHECK(size == 0 || bytes >= size);
	if (size != 0) {
		static const uint8_t zero[UNIT];

		lread(v, f, size - UNIT, UNIT);
		CHECK(memcmp(got, zero, UNIT) == 0);
	}
	/* What a crash left half done can be done again, or deleted. */
	CHECK(vibefs_vfs_fallocate(v, &ROOT, f, 0, (int64_t)lbig, 0) == 0);
	(void)vibefs_vfs_close(v, f);
}

/* truncate: the old size with the old data, or the new one. */

#define TRUNC_TO	(TI_MIB + 5)

static void
trunc_prep(void)
{
	lprep("atrunc", 24 * GIB, LJ_BLOCKS, 20 * GIB);
}

static void
trunc_op(struct vibefs_vfs *v, int whole)
{
	struct vibefs_vfile *f = lopen(v, "big", 0);
	int error;

	error = lsetsize(v, f, TRUNC_TO);
	CHECK(!whole || error == 0);
	(void)vibefs_vfs_close(v, f);
}

static void
trunc_see(struct vibefs_vfs *v, int whole)
{
	struct vibefs_vfile *f = lopen(v, "big", 0);
	uint64_t size, bytes;
	size_t i, left = 0;

	CHECK(f != NULL);
	if (f == NULL)
		return;
	size = lsize(v, f, &bytes);
	CHECK(size == TRUNC_TO || (size == lbig && !whole));
	pat_fill(1);
	if (size == lbig) {
		CHECK(bytes >= lbig);
		lread(v, f, 0, PAT);
		CHECK(memcmp(got, pat, PAT) == 0);
	} else {
		/* The mount ended it: no block past the end. */
		CHECK(bytes == TI_MIB + UNIT);
		/* Grown again, it does not show what was there. */
		CHECK(lsetsize(v, f, PAT) == 0);
		lread(v, f, 0, PAT);
		CHECK(memcmp(got, pat, TRUNC_TO) == 0);
		for (i = TRUNC_TO; i < PAT; i++)
			left += got[i] != 0;
		CHECK(left == 0);
	}
	(void)vibefs_vfs_close(v, f);
}

/* delete: the whole file under its name, or no file and the space back. */

static uint64_t lfree0;			/* free with "big" there */

static uint64_t
lfree(struct vibefs_vfs *v)
{
	struct vibefs_vstat s;

	CHECK(vibefs_vfs_sync(v) == 0);
	CHECK(vibefs_vfs_sync(v) == 0);
	vibefs_vfs_statvfs(v, &s);
	return s.vs_bfree * UNIT;
}

static void
delete_prep(void)
{
	struct vibefs_vfs *v;

	lprep("adelete", 24 * GIB, LJ_BLOCKS, 20 * GIB);
	v = lmount();
	lfree0 = lfree(v);
	CHECK(vibefs_vfs_unmount(v, 0) == 0);
}

static void
delete_op(struct vibefs_vfs *v, int whole)
{
	struct vibefs_ic *root = NULL;
	int error;

	CHECK(vibefs_vfs_root(v, &root) == 0);
	error = vibefs_vfs_unlink(v, &ROOT, root, "big", 3);
	CHECK(!whole || error == 0);
	(void)vibefs_vfs_put(v, root);
}

static void
big_whole(struct vibefs_vfs *v, struct vibefs_vfile *f)
{
	uint64_t bytes;

	CHECK(lsize(v, f, &bytes) == lbig && bytes >= lbig);
	pat_fill(1);
	lread(v, f, 0, PAT);
	CHECK(memcmp(got, pat, PAT) == 0);
}

static void
delete_see(struct vibefs_vfs *v, int whole)
{
	struct vibefs_vfile *f = lopen(v, "big", 0);

	if (f != NULL) {
		CHECK(!whole);
		big_whole(v, f);
		(void)vibefs_vfs_close(v, f);
		CHECK(lfree(v) == lfree0);
	} else
		CHECK(lfree(v) >= lfree0 + lbig);
}

/* rename over a big file: one or the other under the name. */

static void
rename_prep(void)
{
	struct vibefs_vfs *v;
	struct vibefs_vfile *f;

	delete_prep();
	v = lmount();
	f = lopen(v, "new", 1);
	pat_fill(9);
	lwrite(v, f, pat, PAT);
	(void)vibefs_vfs_close(v, f);
	lfree0 = lfree(v);
	CHECK(vibefs_vfs_unmount(v, 0) == 0);
}

static void
rename_op(struct vibefs_vfs *v, int whole)
{
	struct vibefs_ic *root = NULL;
	int error;

	CHECK(vibefs_vfs_root(v, &root) == 0);
	error = vibefs_vfs_rename(v, &ROOT, root, "new", 3, root, "big", 3);
	CHECK(!whole || error == 0);
	(void)vibefs_vfs_put(v, root);
}

static void
rename_see(struct vibefs_vfs *v, int whole)
{
	struct vibefs_vfile *f = lopen(v, "big", 0), *n = lopen(v, "new", 0);

	CHECK(f != NULL);
	if (f == NULL)
		return;
	if (n != NULL) {
		CHECK(!whole);
		big_whole(v, f);
		(void)vibefs_vfs_close(v, n);
		(void)vibefs_vfs_close(v, f);
		CHECK(lfree(v) == lfree0);
		return;
	}
	CHECK(lsize(v, f, NULL) == PAT);
	pat_fill(9);
	lread(v, f, 0, PAT);
	CHECK(memcmp(got, pat, PAT) == 0);
	(void)vibefs_vfs_close(v, f);
	CHECK(lfree(v) >= lfree0 + lbig);
}

/*
 * One write into free space in pieces of one block: a tree of extents as
 * big as the data. The free blocks had data, which must not be seen.
 */
#define FRAG_WRITE	(32 * TI_MIB)

static uint8_t *wbuf;

static void
write_prep(void)
{
	struct vibefs_vfs *v;
	struct vibefs_vfile *f;
	struct vibefs_vstat s;
	uint64_t off, end;
	size_t i, done;

	/* 61 blocks: the write makes more nodes than that. */
	new_image("awrite", 160 * TI_MIB, 64);
	v = lmount();
	f = lopen(v, "keep", 1);
	pat_fill(3);
	lwrite(v, f, pat, PAT);
	(void)vibefs_vfs_close(v, f);
	f = lopen(v, "frag", 1);
	memset(got, 0xee, sizeof(got));
	for (off = 0; ; off += done) {
		vibefs_vfs_statvfs(v, &s);
		if (s.vs_bavail * UNIT < 2 * PAT)
			break;
		CHECK(vibefs_vfs_write(v, &ROOT, f, (int64_t)off, got, PAT, 0,
		    &done) == 0);
		CHECK(done == PAT);
		CHECK(vibefs_vfs_sync(v) == 0);
	}
	end = off;
	for (off = 0, i = 0; off < 2 * FRAG_WRITE + 8 * TI_MIB && off < end;
	    off += 2 * UNIT, i++) {
		CHECK(vibefs_vfs_fallocate(v, &ROOT, f, (int64_t)off, UNIT,
		    VIBEFS_FALLOC_PUNCH_HOLE | VIBEFS_FALLOC_KEEP_SIZE) == 0);
		if (i % 2048 == 2047)
			CHECK(vibefs_vfs_sync(v) == 0);
	}
	(void)vibefs_vfs_close(v, f);
	/* The room that was left in one piece goes too. */
	f = lopen(v, "rest", 1);
	vibefs_vfs_statvfs(v, &s);
	(void)vibefs_vfs_fallocate(v, &ROOT, f, 0, 2 * PAT, 0);
	(void)vibefs_vfs_close(v, f);
	CHECK(vibefs_vfs_unmount(v, 0) == 0);
	wbuf = malloc(FRAG_WRITE);
	if (wbuf == NULL)
		abort();
	for (i = 0; i < FRAG_WRITE; i++)
		wbuf[i] = (uint8_t)(1 + i / UNIT % 200);
}

static void
write_op(struct vibefs_vfs *v, int whole)
{
	struct vibefs_vfile *f = lopen(v, "big", 1);
	size_t done = 0;
	int error;

	if (f == NULL)
		return;
	error = vibefs_vfs_write(v, &ROOT, f, 0, wbuf, FRAG_WRITE, 0, &done);
	CHECK(!whole || (error == 0 && done == FRAG_WRITE));
	(void)vibefs_vfs_close(v, f);
}

static void
write_see(struct vibefs_vfs *v, int whole)
{
	struct vibefs_vfile *f = lopen(v, "big", 0);
	static const uint8_t zero[UNIT];
	uint64_t size, off;
	size_t n, k, bad = 0;

	CHECK(!whole || f != NULL);
	if (f == NULL)
		return;
	size = lsize(v, f, NULL);
	CHECK(size == FRAG_WRITE || (size < FRAG_WRITE && !whole));
	for (off = 0; off < size; off += n) {
		n = size - off < PAT ? (size_t)(size - off) : PAT;
		lread(v, f, off, n);
		for (k = 0; k < n; k += UNIT)
			bad += memcmp(got + k, wbuf + off + k, n - k < UNIT ?
			    n - k : UNIT) != 0 && (whole || memcmp(got + k,
			    zero, n - k < UNIT ? n - k : UNIT) != 0);
	}
	CHECK(bad == 0);
	(void)vibefs_vfs_close(v, f);
}

/* Operations that fit one by one, and not together. */

#define SUM_LEN		(6 * GIB)	/* 50 bitmap blocks */

static pthread_barrier_t sum_bar;
static int sum_whole;

struct sumarg {
	struct vibefs_vfs *v;
	int		k;
};

static void *
sum_thread(void *arg)
{
	struct sumarg *x = arg;
	struct vibefs_vfile *f;
	char name[8];
	int error;

	snprintf(name, sizeof(name), "s%d", x->k);
	f = lopen(x->v, name, 1);
	pthread_barrier_wait(&sum_bar);
	if (f == NULL)
		return NULL;
	error = vibefs_vfs_fallocate(x->v, &ROOT, f, 0, (int64_t)SUM_LEN, 0);
	CHECK(!sum_whole || error == 0);
	(void)vibefs_vfs_close(x->v, f);
	return NULL;
}

static void
sum_prep(void)
{
	lprep("asum", 32 * GIB, LJ_BLOCKS, 0);
}

static void
sum_op(struct vibefs_vfs *v, int whole)
{
	struct sumarg x[LTHREADS];
	pthread_t th[LTHREADS];
	int i;

	sum_whole = whole;
	CHECK(pthread_barrier_init(&sum_bar, NULL, LTHREADS) == 0);
	for (i = 0; i < LTHREADS; i++) {
		x[i].v = v;
		x[i].k = i;
		CHECK(pthread_create(&th[i], NULL, sum_thread, &x[i]) == 0);
	}
	for (i = 0; i < LTHREADS; i++)
		CHECK(pthread_join(th[i], NULL) == 0);
	pthread_barrier_destroy(&sum_bar);
}

static void
sum_see(struct vibefs_vfs *v, int whole)
{
	struct vibefs_vfile *f;
	char name[8];
	uint64_t size;
	int i;

	for (i = 0; i < LTHREADS; i++) {
		snprintf(name, sizeof(name), "s%d", i);
		f = lopen(v, name, 0);
		CHECK(!whole || f != NULL);
		if (f == NULL)
			continue;
		size = lsize(v, f, NULL);
		CHECK(size == SUM_LEN || (size == 0 && !whole));
		(void)vibefs_vfs_close(v, f);
	}
}

static const struct lcase lcases[] = {
	{ "split", split_prep, falloc_op, falloc_see },
	{ "fallocate", falloc_prep, falloc_op, falloc_see },
	{ "truncate", trunc_prep, trunc_op, trunc_see },
	{ "delete", delete_prep, delete_op, delete_see },
	{ "rename", rename_prep, rename_op, rename_see },
	{ "write", write_prep, write_op, write_see },
	{ "sum", sum_prep, sum_op, sum_see },
};

/* ---- overflow -------------------------------------------------------- */

/*
 * Somebody dirties more than a transaction holds, outside the gate (a bug):
 * nothing of it is written, the file system fails, and the disk keeps the
 * last commit.
 */
static void
test_overflow(void)
{
	struct vibefs_mount_args a;
	struct vibefs_mount *m = NULL;
	struct vibefs_ic *root = NULL, *n;
	struct vibefs_icreate cr;
	struct vibefs_vfs *v;
	struct vibefs_vfile *f;
	char name[16];
	long w;
	int i, len;

	new_image("aover", 300 * TI_MIB, 64);
	margs(&a, 0);
	CHECK(vibefs_mount(ti.dev, 1, &a, &m, msg, sizeof(msg)) == 0);
	CHECK(vibefs_dir_root(m->mnt_ictx, 0, &root) == 0);
	memset(&cr, 0, sizeof(cr));
	cr.cr_mode = VIBEFS_S_IFREG | 0644;
	for (i = 0; i < 2000; i++) {
		len = snprintf(name, sizeof(name), "f%d", i);
		n = NULL;
		CHECK(vibefs_dir_create(root, name, (size_t)len, &cr, &n) ==
		    0);
		CHECK(vibefs_ic_put(n) == 0);
		if (i == 0)
			CHECK(vibefs_mount_sync(m) == 0);
	}
	(void)vibefs_ic_put(root);
	w = nwrites;
	CHECK(vibefs_mount_sync(m) != 0);
	CHECK(vibefs_mount_failed(m) != 0);
	CHECK(vibefs_mount_sync(m) != 0);
	CHECK(nwrites == w);
	vibefs_mount_drop(m);
	restart();
	CHECK(check().n == 0);
	v = lmount();
	f = lopen(v, "f0", 0);
	CHECK(f != NULL);
	if (f != NULL)
		(void)vibefs_vfs_close(v, f);
	CHECK(lopen(v, "f1", 0) == NULL);
	CHECK(vibefs_vfs_unmount(v, 0) == 0);
	timg_close(&ti);
}

/* ---- mix ------------------------------------------------------------- */

/*
 * The long operations with freezes, remounts and syncs in between, and
 * small ones beside them: nobody waits for ever, and every file ends as its
 * operation says. A remount to read-only may refuse them half way.
 */
#define MIX_MS		4000
#define MIX_LEN		(4 * GIB)

static int mix_stop;

static void *
mix_long(void *arg)
{
	struct sumarg *x = arg;
	struct vibefs_ic *root = NULL;
	struct vibefs_vfile *f;
	char name[8];
	uint64_t size;
	int error;

	CHECK(vibefs_vfs_root(x->v, &root) == 0);
	snprintf(name, sizeof(name), "m%d", x->k);
	while (!__atomic_load_n(&mix_stop, __ATOMIC_SEQ_CST)) {
		f = lopen(x->v, name, 1);
		if (f == NULL)
			f = lopen(x->v, name, 0);
		if (f == NULL) {
			ti_sleep_ms(1);		/* read-only now */
			continue;
		}
		error = vibefs_vfs_fallocate(x->v, &ROOT, f, 0,
		    (int64_t)MIX_LEN, 0);
		CHECK(error == 0 || error == EROFS);
		if (x->k % 2 == 0) {
			size = lsize(x->v, f, NULL);
			error = lsetsize(x->v, f, 5);
			CHECK(error == 0 || error == EROFS);
			CHECK(lsize(x->v, f, NULL) == (error == 0 ? 5 : size));
		}
		error = vibefs_vfs_unlink(x->v, &ROOT, root, name,
		    strlen(name));
		CHECK(error == 0 || error == EROFS);
		CHECK(vibefs_vfs_close(x->v, f) == 0);
	}
	(void)vibefs_vfs_put(x->v, root);
	return NULL;
}

static void *
mix_small(void *arg)
{
	struct sumarg *x = arg;
	struct vibefs_vfile *f;
	char name[16];
	int i;

	for (i = 0; !__atomic_load_n(&mix_stop, __ATOMIC_SEQ_CST); i++) {
		snprintf(name, sizeof(name), "n%d", i);
		f = lopen(x->v, name, 1);
		if (f != NULL)
			CHECK(vibefs_vfs_close(x->v, f) == 0);
	}
	return NULL;
}

static void
test_mix(void)
{
	struct sumarg x[LTHREADS + 1];
	pthread_t th[LTHREADS + 1];
	struct vibefs_vfs *v;
	int i, nro = 0, nfrz = 0, error;
	uint64_t t0;

	new_image("amix", 24 * GIB, LJ_BLOCKS);
	v = lmount();
	mix_stop = 0;
	for (i = 0; i <= LTHREADS; i++) {
		x[i].v = v;
		x[i].k = i;
		CHECK(pthread_create(&th[i], NULL, i < LTHREADS ? mix_long :
		    mix_small, &x[i]) == 0);
	}
	t0 = vibefs_os_monotime_ns();
	for (i = 0; vibefs_os_monotime_ns() - t0 < MIX_MS * MS; i++) {
		ti_sleep_ms(20);
		if (i % 3 == 0) {
			error = vibefs_mount_ext_freeze(vibefs_vfs_mount_of(v),
			    "test", 10, msg, sizeof(msg));
			CHECK(error == 0);
			ti_sleep_ms(10);
			CHECK(vibefs_mount_ext_thaw(vibefs_vfs_mount_of(v)) ==
			    0);
			nfrz++;
		} else if (i % 3 == 1) {
			error = vibefs_vfs_remount(v, 1, 0, msg, sizeof(msg));
			CHECK(error == 0);
			ti_sleep_ms(5);
			CHECK(vibefs_vfs_remount(v, 0, 0, msg, sizeof(msg)) ==
			    0);
			nro++;
		} else
			CHECK(vibefs_vfs_sync(v) == 0);
	}
	__atomic_store_n(&mix_stop, 1, __ATOMIC_SEQ_CST);
	for (i = 0; i <= LTHREADS; i++)
		CHECK(pthread_join(th[i], NULL) == 0);
	fprintf(stderr, "mix: %d freezes, %d remounts\n", nfrz, nro);
	CHECK(vibefs_vfs_unmount(v, 0) == 0);
	CHECK(check().n == 0);
	timg_close(&ti);
}

/* ---- tail ------------------------------------------------------------ */

static void
tail_one(struct vibefs_vfs *v, const char *name, uint64_t alloc, uint64_t size)
{
	static const uint8_t zero[UNIT];
	struct vibefs_vfile *f = lopen(v, name, 1);
	uint64_t bytes = 0;

	CHECK(f != NULL);
	if (f == NULL)
		return;
	pat_fill(5);
	if (alloc != 0)
		CHECK(vibefs_vfs_fallocate(v, &ROOT, f, 0, (int64_t)alloc,
		    0) == 0);
	else
		lwrite(v, f, pat, TI_MIB);
	CHECK(lsetsize(v, f, size) == 0);
	CHECK(lsize(v, f, &bytes) == size);
	CHECK(bytes == (size + UNIT - 1) / UNIT * UNIT);
	/* What was past the size does not come back. */
	CHECK(lsetsize(v, f, TI_MIB) == 0);
	lread(v, f, TI_MIB - UNIT, UNIT);
	CHECK(memcmp(got, zero, UNIT) == 0);
	CHECK(vibefs_vfs_close(v, f) == 0);
}

static void
test_tail(void)
{
	struct vibefs_vfs *v;
	uint64_t j;

	for (j = 24; j <= 48; j++) {
		new_image("atail", 300 * TI_MIB, j);
		v = lmount();
		tail_one(v, "a", 0, 16384);
		tail_one(v, "b", 0, 18944);
		CHECK(vibefs_vfs_unmount(v, 0) == 0);
		CHECK(check().n == 0);
		timg_close(&ti);
	}
	/* One long extent, whose last piece is the rest. */
	for (j = 95; j <= 112; j++) {
		new_image("atail", 8000 * TI_MIB, j);
		v = lmount();
		tail_one(v, "a", (18ull * VIBEFS_BITMAP_BITS + 30000) * UNIT,
		    16384);
		CHECK(vibefs_vfs_unmount(v, 0) == 0);
		CHECK(check().n == 0);
		timg_close(&ti);
	}
}

/* ---- gate ------------------------------------------------------------ */

#define GATE_THREADS	16
#define GATE_LEN	(24 * GIB)
#define GATE_HOLD_MS	200u		/* for what must not happen */
#define GATE_WAIT_MS	30000u		/* for what must happen */

/* Waits for the flag, so long at most. */
static void
wait_flag(int *flag, unsigned ms)
{
	uint64_t t0 = vibefs_os_monotime_ns();

	while (!__atomic_load_n(flag, __ATOMIC_SEQ_CST) &&
	    vibefs_os_monotime_ns() - t0 < ms * MS)
		ti_sleep_ms(1);
}

static struct vibefs_mount *gate_m;
static int gate_order[4], gate_n, gate_stop, gate_let;

struct gatearg {
	unsigned	n;
	int		k;
};

static void *
gate_one(void *arg)
{
	const struct gatearg *g = arg;

	vibefs_mount_txn_enter_n(gate_m, g->n);
	gate_order[__atomic_fetch_add(&gate_n, 1, __ATOMIC_SEQ_CST)] = g->k;
	vibefs_mount_txn_leave_n(gate_m, g->n);
	return NULL;
}

static int
gate_queued(void)
{
	int n;

	vibefs_mutex_lock(&gate_m->mnt_txn_lock);
	n = gate_m->mnt_txn_queue != NULL;
	vibefs_mutex_unlock(&gate_m->mnt_txn_lock);
	return n;
}

/* Until there is an arrival after number seq, or somebody entered. */
static void
gate_wait_seq(uint64_t seq)
{
	uint64_t now;

	do {
		ti_sleep_ms(1);
		vibefs_mutex_lock(&gate_m->mnt_txn_lock);
		now = gate_m->mnt_txn_seq;
		vibefs_mutex_unlock(&gate_m->mnt_txn_lock);
	} while (now == seq && __atomic_load_n(&gate_n, __ATOMIC_SEQ_CST) == 0);
}

/* One is inside; a big one waits; a small one, that fits, comes after it. */
static void
gate_in_order(void)
{
	struct gatearg big = { VIBEFS_TXN_ALL, 1 }, small = { 1, 2 };
	pthread_t tb, ts;
	uint64_t seq = gate_m->mnt_txn_seq;

	gate_n = 0;
	vibefs_mount_txn_enter_n(gate_m, 1);
	CHECK(pthread_create(&tb, NULL, gate_one, &big) == 0);
	gate_wait_seq(seq);
	CHECK(gate_queued());
	CHECK(pthread_create(&ts, NULL, gate_one, &small) == 0);
	gate_wait_seq(seq + 1);
	CHECK(__atomic_load_n(&gate_n, __ATOMIC_SEQ_CST) == 0);
	vibefs_mount_txn_leave_n(gate_m, 1);
	CHECK(pthread_join(tb, NULL) == 0);
	CHECK(pthread_join(ts, NULL) == 0);
	CHECK(gate_n == 2 && gate_order[0] == 1 && gate_order[1] == 2);
}

static void *
gate_loop(void *arg)
{
	(void)arg;
	while (!__atomic_load_n(&gate_stop, __ATOMIC_SEQ_CST)) {
		vibefs_mount_txn_enter_n(gate_m, VIBEFS_TXN_ALL);
		vibefs_mount_txn_leave_n(gate_m, VIBEFS_TXN_ALL);
	}
	return NULL;
}

static void *
gate_let_in(void *arg)
{
	(void)arg;
	vibefs_mount_let_in(gate_m, 1);
	__atomic_store_n(&gate_let, 1, __ATOMIC_SEQ_CST);
	return NULL;
}

/* One at a time goes through the gate, so there is always one waiting. */
static void
gate_let_in_returns(void)
{
	pthread_t th[GATE_THREADS], tl;
	unsigned i;

	gate_stop = 0;
	gate_let = 0;
	for (i = 0; i < GATE_THREADS; i++)
		CHECK(pthread_create(&th[i], NULL, gate_loop, NULL) == 0);
	while (!gate_queued())
		ti_sleep_ms(1);
	CHECK(pthread_create(&tl, NULL, gate_let_in, NULL) == 0);
	wait_flag(&gate_let, GATE_WAIT_MS);
	CHECK(__atomic_load_n(&gate_let, __ATOMIC_SEQ_CST));
	__atomic_store_n(&gate_stop, 1, __ATOMIC_SEQ_CST);
	for (i = 0; i < GATE_THREADS; i++)
		CHECK(pthread_join(th[i], NULL) == 0);
	CHECK(pthread_join(tl, NULL) == 0);
}

/* Every commit leaves something dirty again, for a while. */
static struct vibefs_ic *gate_ic;
static int gate_dirt;

static void
gate_dirty(void)
{
	struct vibefs_iattr a;

	if (gate_dirt-- <= 0) {
		jsb_hook = NULL;
		return;
	}
	memset(&a, 0, sizeof(a));
	a.ia_mode = 0600 + (unsigned)gate_dirt % 8;
	CHECK(vibefs_ic_setattr(gate_ic, VIBEFS_IA_MODE, &a) == 0);
}

static void
gate_has_room(void)
{
	struct vibefs_cache *c = gate_m->mnt_cache;

	gate_dirt = 20;
	gate_dirty();
	CHECK(vibefs_cache_room(c) < vibefs_cache_capacity(c));
	jsb_hook = gate_dirty;
	vibefs_mount_txn_enter_n(gate_m, VIBEFS_TXN_ALL);
	CHECK(vibefs_cache_room(c) == vibefs_cache_capacity(c));
	vibefs_mount_txn_leave_n(gate_m, VIBEFS_TXN_ALL);
	jsb_hook = NULL;
}

/* Makes "gone", with GATE_LEN of blocks, and takes its name away. */
static struct vibefs_vfile *
gate_gone(struct vibefs_vfs *v)
{
	struct vibefs_ic *root = NULL;
	struct vibefs_vfile *f = lopen(v, "gone", 1);

	if (f == NULL)
		exit(1);
	CHECK(vibefs_vfs_fallocate(v, &ROOT, f, 0, (int64_t)GATE_LEN, 0) == 0);
	CHECK(vibefs_vfs_root(v, &root) == 0);
	CHECK(vibefs_vfs_unlink(v, &ROOT, root, "gone", 4) == 0);
	CHECK(vibefs_vfs_put(v, root) == 0);
	return f;
}

static void *
gate_look(void *arg)
{
	struct vibefs_vfile *f = lopen(arg, "keep", 0);

	CHECK(f != NULL);
	if (f != NULL)
		CHECK(vibefs_vfs_close(arg, f) == 0);
	return NULL;
}

static void *
gate_sync(void *arg)
{
	CHECK(vibefs_vfs_sync(arg) == 0);
	return NULL;
}

static int
gate_busy(struct vibefs_ic *n)
{
	int busy;

	vibefs_mutex_lock(&n->ic_ix->ix_lock);
	busy = n->ic_rbusy;
	vibefs_mutex_unlock(&n->ic_ix->ix_lock);
	return busy;
}

/* Keeps the step of another thread from its end, until a while after seen. */
static int gate_held, gate_seen;

static void *
gate_hold(void *arg)
{
	struct vibefs_ic *n = arg;

	vibefs_mutex_lock(&n->ic_lock);
	__atomic_store_n(&gate_held, 1, __ATOMIC_SEQ_CST);
	while (!__atomic_load_n(&gate_seen, __ATOMIC_SEQ_CST))
		ti_sleep_ms(1);
	ti_sleep_ms(GATE_HOLD_MS);
	__atomic_store_n(&gate_held, 0, __ATOMIC_SEQ_CST);
	vibefs_mutex_unlock(&n->ic_lock);
	return NULL;
}

static uint64_t
gate_free(struct vibefs_vfs *v)
{
	struct vibefs_vstat st;

	CHECK(vibefs_vfs_sync(v) == 0);
	CHECK(vibefs_vfs_sync(v) == 0);
	vibefs_vfs_statvfs(v, &st);
	return st.vs_bfree;
}

/* On the list, and who put it there (this thread) has not come back to it. */
static struct vibefs_ic *
gate_listed(struct vibefs_vfs *v)
{
	struct vibefs_vfile *f = gate_gone(v);
	struct vibefs_ic *n = vibefs_vfs_file_node(f);

	vibefs_ic_ref(n);
	CHECK(vibefs_vfs_close(v, f) == 0);
	vibefs_mount_txn_enter(gate_m);
	CHECK(vibefs_ic_put(n) == 0);
	vibefs_mount_txn_leave(gate_m);
	CHECK(vibefs_ictx_reclaim_last(gate_m->mnt_ictx) != 0);
	return n;
}

static void
gate_delete(struct vibefs_vfs *v)
{
	struct vibefs_ictx *ix = gate_m->mnt_ictx;
	struct vibefs_vfile *f;
	struct vibefs_ic *n;
	uint64_t before = gate_free(v);
	pthread_t th[2];

	(void)gate_listed(v);
	/* Not the work of who only looks at another file... */
	CHECK(pthread_create(&th[0], NULL, gate_look, v) == 0);
	CHECK(pthread_join(th[0], NULL) == 0);
	CHECK(vibefs_ictx_reclaim_last(ix) != 0);
	/* ...but a sync does it. */
	CHECK(gate_free(v) == before);
	CHECK(vibefs_ictx_reclaim_last(ix) == 0);

	/* A close does it before it returns. */
	f = gate_gone(v);
	CHECK(vibefs_vfs_close(v, f) == 0);
	CHECK(vibefs_ictx_reclaim_last(ix) == 0);

	/* Also with a step in the hands of another thread: it waits. */
	n = gate_listed(v);
	CHECK(pthread_create(&th[0], NULL, gate_hold, n) == 0);
	while (!__atomic_load_n(&gate_held, __ATOMIC_SEQ_CST))
		ti_sleep_ms(1);
	CHECK(pthread_create(&th[1], NULL, gate_sync, v) == 0);
	while (!gate_busy(n))
		ti_sleep_ms(1);
	__atomic_store_n(&gate_seen, 1, __ATOMIC_SEQ_CST);
	(void)vibefs_ictx_reclaim_next(ix, VIBEFS_RECLAIM_MINE);
	CHECK(!__atomic_load_n(&gate_held, __ATOMIC_SEQ_CST));
	CHECK(pthread_join(th[0], NULL) == 0);
	CHECK(pthread_join(th[1], NULL) == 0);
	CHECK(gate_free(v) == before);
}

static void
test_gate(void)
{
	struct vibefs_vfs *v;
	struct vibefs_vfile *f;

	lprep("agate", 32 * GIB, LJ_BLOCKS, 0);
	v = lmount();
	gate_m = vibefs_vfs_mount_of(v);
	CHECK(vibefs_vfs_sync(v) == 0);
	gate_in_order();
	gate_let_in_returns();
	f = lopen(v, "keep", 0);
	CHECK(f != NULL);
	if (f != NULL) {
		gate_ic = vibefs_vfs_file_node(f);
		gate_has_room();
		CHECK(vibefs_vfs_close(v, f) == 0);
	}
	gate_delete(v);
	CHECK(vibefs_vfs_unmount(v, 0) == 0);
	CHECK(check().n == 0);
	timg_close(&ti);
}

/* ---- trim ------------------------------------------------------------ */

#define TRIM_TRY_MS	500u		/* for what must not happen */

static pthread_t trim_th;
static int trim_error, trim_in, trim_go;

static void *
trim_thread(void *arg)
{
	uint64_t bytes;

	trim_error = vibefs_mount_trim(arg, &bytes);
	return NULL;
}

/* In a step of the TRIM, which goes on after the remount if that ends. */
static void
trim_step(void)
{
	__atomic_store_n(&trim_in, 1, __ATOMIC_SEQ_CST);
	wait_flag(&trim_go, 4 * TRIM_TRY_MS);
}

/* The remount writes the clean labels: a TRIM comes. */
static void
trim_start(void)
{
	label_hook = NULL;
	CHECK(pthread_create(&trim_th, NULL, trim_thread, gate_m) == 0);
	wait_flag(&trim_in, TRIM_TRY_MS);
}

static void
test_trim(void)
{
	struct vibefs_vfs *v;
	uint64_t bytes = 0;

	new_image("atrim", 300 * TI_MIB, LJ_BLOCKS);
	v = lmount();
	gate_m = vibefs_vfs_mount_of(v);
	CHECK(vibefs_vfs_sync(v) == 0);
	label_hook = trim_start;
	discard_hook = trim_step;
	CHECK(vibefs_vfs_remount(v, 1, 0, msg, sizeof(msg)) == 0);
	__atomic_store_n(&trim_go, 1, __ATOMIC_SEQ_CST);
	CHECK(pthread_join(trim_th, NULL) == 0);
	CHECK(trim_in == 0);
	CHECK(trim_error == EROFS);
	CHECK(vibefs_vfs_remount(v, 0, 0, msg, sizeof(msg)) == 0);
	CHECK(vibefs_mount_trim(gate_m, &bytes) == 0);
	CHECK(trim_in == 1 && bytes != 0);
	discard_hook = NULL;
	CHECK(vibefs_vfs_unmount(v, 0) == 0);
	CHECK(check().n == 0);
	timg_close(&ti);
}

/* ---- labels ---------------------------------------------------------- */

/* A mount, or a recreate, whose label write number at stops after len bytes. */
static void
labels_cut(int at, size_t len, int recreate)
{
	struct vibefs_recreate_args ra;
	struct vibefs_recreate_result rr;
	struct vibefs_mount_args a;
	struct vibefs_mount *m = NULL;
	int error;

	tear_at = at;
	tear_len = len;
	if (recreate) {
		memset(&ra, 0, sizeof(ra));
		ra.ra_name = "copy";
		ra.ra_flags = VIBEFS_RECREATE_FORCE;
		error = vibefs_recreate(ti.dev, 1, &ra, &rr, msg, sizeof(msg));
	} else {
		margs(&a, 0);
		error = vibefs_mount(ti.dev, 1, &a, &m, msg, sizeof(msg));
	}
	CHECK(error != 0 && h_dead);
	h_dead = 0;
	tear_at = -1;
}

static void
test_labels(void)
{
	static const size_t lens[] = { 512, 4096, 32768 };
	struct vibefs_recreate_args ra;
	struct vibefs_recreate_result rr;
	unsigned i, first, second;

	for (i = 0; i < 3 * 2 * 4; i++) {
		first = i / 3 % 2;
		second = i / 6;
		new_image("alabel", 300 * TI_MIB, LJ_BLOCKS);
		labels_cut((int)first, lens[i % 3], 0);
		labels_cut((int)(second % 2), lens[i % 3], second >= 2);
		if (second >= 2) {
			memset(&ra, 0, sizeof(ra));
			ra.ra_name = "copy";
			ra.ra_flags = VIBEFS_RECREATE_FORCE;
			CHECK(vibefs_recreate(ti.dev, 1, &ra, &rr, msg,
			    sizeof(msg)) == 0);
		}
		restart();
		CHECK(check().n == 0);
		timg_close(&ti);
	}
}

/* ---- reap ------------------------------------------------------------ */

#define REAP_EXTENTS	3000

static struct vibefs_mount *reap_m;
static long reap_reads, reap_at;
static int reap_hooked, reap_committed;
static pthread_t reap_th;
static int reap_done;

static void *
reap_sync(void *arg)
{
	/* What the writer thread does on its timer. */
	(void)vibefs_cache_sync(arg);
	__atomic_store_n(&reap_done, 1, __ATOMIC_SEQ_CST);
	return NULL;
}

static void
reap_hook(void)
{
	int i;

	/* Only the reads of the orphan pass: the mount is read-write. */
	if (vibefs_mount_rdonly(reap_m) || reap_hooked ||
	    reap_reads++ != reap_at)
		return;
	reap_hooked = 1;
	read_hook = NULL;
	CHECK(pthread_create(&reap_th, NULL, reap_sync, reap_m->mnt_cache)
	    == 0);
	/* A gate around the pass would keep the commit waiting. */
	for (i = 0; i < 200 && !__atomic_load_n(&reap_done, __ATOMIC_SEQ_CST);
	    i++)
		ti_sleep_ms(10);
	if (__atomic_load_n(&reap_done, __ATOMIC_SEQ_CST)) {
		ti_budget = 0;	/* and then the power goes */
		reap_committed = 1;
	}
}

/* A large fragmented file in the root of a new file system, mounted. */
static struct vibefs_mount *
big_file(const char *tag)
{
	struct vibefs_mount_args a;
	struct vibefs_mount *m = NULL;
	struct vibefs_ic *root = NULL, *n = NULL;
	struct vibefs_icreate cr;
	static uint8_t buf[4096];
	size_t done;
	unsigned i;

	new_image(tag, 300 * TI_MIB, VIBEFS_MKFS_JOURNAL_MIN);
	margs(&a, 0);
	CHECK(vibefs_mount(ti.dev, 1, &a, &m, msg, sizeof(msg)) == 0);
	CHECK(vibefs_dir_root(m->mnt_ictx, 0, &root) == 0);
	memset(&cr, 0, sizeof(cr));
	cr.cr_mode = VIBEFS_S_IFREG | 0644;
	CHECK(vibefs_dir_create(root, "f", 1, &cr, &n) == 0);
	for (i = 0; i < REAP_EXTENTS; i++) {
		CHECK(vibefs_ic_write(n, (uint64_t)i * 8192, buf, sizeof(buf), &done)
		    == 0);
		if (i % 256 == 255)
			CHECK(vibefs_mount_sync(m) == 0);
	}
	CHECK(vibefs_ic_put(n) == 0);
	CHECK(vibefs_ic_put(root) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	return m;
}

/* The file deleted while open, and then a crash. */
static void
reap_prepare(void)
{
	struct vibefs_mount *m = big_file("areap");
	struct vibefs_ic *root = NULL, *n = NULL;

	CHECK(vibefs_dir_root(m->mnt_ictx, 0, &root) == 0);
	CHECK(vibefs_dir_lookup(root, "f", 1, &n) == 0);
	CHECK(vibefs_dir_unlink(root, "f", 1) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	vibefs_mount_drop(m);
}

static void
test_reap(void)
{
	struct vibefs_mount_args a;
	struct probs p;
	long k;
	int fired = 1, bad = 0, committed = 0;

	for (k = 0; fired; k += k < 8 ? 1 : 7) {
		reap_prepare();
		margs(&a, VIBEFS_MNT_RDONLY);
		CHECK(vibefs_mount(ti.dev, 1, &a, &reap_m, msg, sizeof(msg))
		    == 0);
		reap_reads = 0;
		reap_at = k;
		reap_hooked = reap_committed = reap_done = 0;
		read_hook = reap_hook;
		(void)vibefs_mount_remount(reap_m, 0, 0, msg, sizeof(msg));
		read_hook = NULL;
		fired = reap_hooked;
		if (reap_hooked)
			CHECK(pthread_join(reap_th, NULL) == 0);
		vibefs_mount_drop(reap_m);
		ti_budget = -1;
		if (reap_committed) {
			committed++;
			restart();
			p = check();
			if (p.n != 0) {
				bad++;
				fprintf(stderr, "reap: commit at read %ld: %u "
				    "problems after the next mount\n", k, p.n);
				(void)run_fsck();
				p = check();
				fprintf(stderr, "reap:   after fsck: %u "
				    "problems\n", p.n);
			}
		}
		timg_close(&ti);
	}
	/* A commit between two orphans is good; inside one it is not. */
	fprintf(stderr, "reap: %d commits landed during the orphan pass, %d "
	    "gave a bad file system\n", committed, bad);
	CHECK(bad == 0);
}

/* ---- flush ----------------------------------------------------------- */

/*
 * A sync finds an inode whose store had failed and ends with its last
 * reference, the name gone: it deletes the file.
 */
static void
test_flush(void)
{
	struct vibefs_mount_args a;
	struct vibefs_ic *root, *n;
	struct vibefs_mount *m;
	struct probs p;
	long k;
	int fired = 1, bad = 0;

	for (k = 0; fired; k += k < 8 ? 1 : 7) {
		m = big_file("aflush");
		CHECK(vibefs_unmount(m) == 0);
		/* Mounted anew: the extent tree is read by the delete. */
		margs(&a, 0);
		CHECK(vibefs_mount(ti.dev, 1, &a, &reap_m, msg, sizeof(msg))
		    == 0);
		root = n = NULL;
		CHECK(vibefs_dir_root(reap_m->mnt_ictx, 0, &root) == 0);
		CHECK(vibefs_dir_lookup(root, "f", 1, &n) == 0);
		CHECK(vibefs_dir_unlink(root, "f", 1) == 0);
		CHECK(vibefs_ic_put(root) == 0);
		CHECK(vibefs_mount_sync(reap_m) == 0);
		n->ic_dirty = 1;
		n->ic_ix->ix_ndirty++;
		n->ic_refs = 0;
		reap_reads = 0;
		reap_at = k;
		reap_hooked = reap_committed = reap_done = 0;
		read_hook = reap_hook;
		(void)vibefs_mount_sync(reap_m);
		read_hook = NULL;
		fired = reap_hooked;
		if (reap_hooked)
			CHECK(pthread_join(reap_th, NULL) == 0);
		vibefs_mount_drop(reap_m);
		ti_budget = -1;
		if (fired) {
			restart();
			p = check();
			if (p.n != 0) {
				bad++;
				fprintf(stderr, "flush: commit at read %ld: %u "
				    "problems after the next mount\n", k, p.n);
			}
		}
		timg_close(&ti);
	}
	CHECK(k > 1);
	CHECK(bad == 0);
}

/* ---- fsck ------------------------------------------------------------ */

#define NLOST		12000

/* Inodes in use that no directory names: fsck puts them in lost+found. */
static void
fsck_prepare(void)
{
	struct vibefs_mount_args a;
	struct vibefs_mount *m = NULL;
	struct vibefs_ic *root = NULL, *n;
	struct vibefs_icreate cr;
	unsigned i;

	new_image("afsck", 300 * TI_MIB, VIBEFS_MKFS_JOURNAL_MIN);
	margs(&a, 0);
	CHECK(vibefs_mount(ti.dev, 1, &a, &m, msg, sizeof(msg)) == 0);
	CHECK(vibefs_dir_root(m->mnt_ictx, 0, &root) == 0);
	memset(&cr, 0, sizeof(cr));
	cr.cr_mode = VIBEFS_S_IFREG | 0644;
	cr.cr_nlink = 1;
	cr.cr_near = vibefs_ic_ino(root);
	cr.cr_parent = vibefs_ic_ino(root);
	for (i = 0; i < NLOST; i++) {
		n = NULL;
		CHECK(vibefs_ic_create(m->mnt_ictx, &cr, &n) == 0);
		if (n == NULL)
			break;
		CHECK(vibefs_ic_put(n) == 0);
		if (i % 500 == 499)
			CHECK(vibefs_mount_sync(m) == 0);
	}
	(void)vibefs_ic_put(root);
	CHECK(vibefs_unmount(m) == 0);
	nwrites = 0;
	nmarks = 0;
	nfmarks = 0;
}

static void
test_fsck_repairs(void)
{
	static long cuts[MAXMARKS];
	struct probs p;
	int i, ncuts, bad = 0;
	long cut;

	fsck_prepare();
	CHECK(run_fsck() == 0);
	ncuts = nmarks;
	memcpy(cuts, marks, sizeof(cuts));
	CHECK(check().n == 0);
	timg_close(&ti);
	fprintf(stderr, "fsck: %d writes of the journal superblock\n", ncuts);
	for (i = 0; i < ncuts_tried(ncuts); i++) {
		cut = cut_tried(cuts, ncuts, i);
		fsck_prepare();
		ti_budget = cut;
		(void)run_fsck();
		ti_budget = -1;
		restart();
		/* Cut short, files may still be unnamed; nothing else. */
		p = check();
		if (p.other != 0) {
			bad++;
			fprintf(stderr, "fsck: cut after write %ld: %u "
			    "problems of a half-done repair\n", cut,
			    p.other);
			(void)run_fsck();
			p = check();
			fprintf(stderr, "fsck:   after a second fsck: %u "
			    "problems\n", p.n);
		}
		timg_close(&ti);
	}
	CHECK(bad == 0);
}

/* ---- orphans and pile ------------------------------------------------ */

#define NHELD		96

/*
 * A mounted file system with NHELD files of one block deleted while open;
 * their nodes, one reference each, are left in held[].
 */
static struct vibefs_mount *
held_files(struct vibefs_ic **held)
{
	struct vibefs_mount_args a;
	struct vibefs_mount *m = NULL;
	struct vibefs_ic *root = NULL;
	struct vibefs_icreate cr;
	static uint8_t buf[4096];
	char name[16];
	size_t done;
	unsigned i;
	int len;

	/*
	 * What one of these operations dirties must fit (17 blocks), and what
	 * the pile does must not.
	 */
	new_image("apile", 300 * TI_MIB, 64);
	margs(&a, 0);
	CHECK(vibefs_mount(ti.dev, 1, &a, &m, msg, sizeof(msg)) == 0);
	CHECK(vibefs_dir_root(m->mnt_ictx, 0, &root) == 0);
	memset(&cr, 0, sizeof(cr));
	cr.cr_mode = VIBEFS_S_IFREG | 0644;
	for (i = 0; i < NHELD; i++) {
		len = snprintf(name, sizeof(name), "f%u", i);
		held[i] = NULL;
		vibefs_mount_txn_enter(m);
		CHECK(vibefs_dir_create(root, name, (size_t)len, &cr,
		    &held[i]) == 0);
		vibefs_mount_txn_leave(m);
		vibefs_mount_txn_enter(m);
		CHECK(vibefs_ic_write(held[i], 0, buf, sizeof(buf),
		    &done) == 0);
		vibefs_mount_txn_leave(m);
	}
	for (i = 0; i < NHELD; i++) {
		len = snprintf(name, sizeof(name), "f%u", i);
		vibefs_mount_txn_enter(m);
		CHECK(vibefs_dir_unlink(root, name, (size_t)len) == 0);
		vibefs_mount_txn_leave(m);
	}
	CHECK(vibefs_ic_put(root) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	return m;
}

/*
 * NORPH files, subdirectories and symlinks of several shapes in four
 * directories, four of each five deleted while open, and then a crash.
 */
#define NORPH		400
#define ORPH_EXTENTS	8

static void
orphans_prepare(void)
{
	static struct vibefs_ic *held[NORPH];
	static char target[600];
	struct vibefs_mount_args a;
	struct vibefs_mount *m = NULL;
	struct vibefs_ic *root = NULL, *d[4] = { NULL }, *dir;
	struct vibefs_icreate cr, dcr;
	static uint8_t buf[4096];
	char name[16];
	size_t done;
	unsigned i, k, nx, kind;
	int len;

	new_image("aorphan", 300 * TI_MIB, 32);
	margs(&a, 0);
	CHECK(vibefs_mount(ti.dev, 1, &a, &m, msg, sizeof(msg)) == 0);
	CHECK(vibefs_dir_root(m->mnt_ictx, 0, &root) == 0);
	memset(&cr, 0, sizeof(cr));
	cr.cr_mode = VIBEFS_S_IFREG | 0644;
	dcr = cr;
	dcr.cr_mode = VIBEFS_S_IFDIR | 0755;
	memset(target, 'x', sizeof(target));
	for (i = 0; i < 4; i++) {
		len = snprintf(name, sizeof(name), "d%u", i);
		vibefs_mount_txn_enter(m);
		CHECK(vibefs_dir_create(root, name, (size_t)len, &dcr,
		    &d[i]) == 0);
		vibefs_mount_txn_leave(m);
	}
	for (i = 0; i < NORPH; i++) {
		len = snprintf(name, sizeof(name), "f%u", i);
		dir = d[i % 4];
		kind = i % 7;
		held[i] = NULL;
		vibefs_mount_txn_enter(m);
		if (kind == 5)
			CHECK(vibefs_dir_create(dir, name, (size_t)len, &dcr,
			    &held[i]) == 0);
		else if (kind == 6) {
			struct vibefs_icreate lcr = cr;

			lcr.cr_mode = VIBEFS_S_IFLNK | 0755;
			CHECK(vibefs_dir_symlink(dir, name, (size_t)len,
			    target, i % 2 ? 40 : 600, &lcr, &held[i]) == 0);
		} else
			CHECK(vibefs_dir_create(dir, name, (size_t)len, &cr,
			    &held[i]) == 0);
		vibefs_mount_txn_leave(m);
		/* Empty, tiny, one block, fragmented, contiguous. */
		nx = kind == 1 || kind == 2 ? 1 : kind == 3 ? ORPH_EXTENTS :
		    kind == 4 ? 2 * ORPH_EXTENTS : 0;
		for (k = 0; k < nx; k++) {
			vibefs_mount_txn_enter(m);
			CHECK(vibefs_ic_write(held[i],
			    (uint64_t)k * (kind == 3 ? 8192 : 4096), buf,
			    kind == 1 ? 4 : sizeof(buf), &done) == 0);
			vibefs_mount_txn_leave(m);
		}
	}
	for (i = 0; i < NORPH; i++) {
		len = snprintf(name, sizeof(name), "f%u", i);
		vibefs_mount_txn_enter(m);
		if (i % 5 == 0)
			CHECK(vibefs_ic_put(held[i]) == 0);
		else if (i % 7 == 5)
			CHECK(vibefs_dir_rmdir(d[i % 4], name,
			    (size_t)len) == 0);
		else
			CHECK(vibefs_dir_unlink(d[i % 4], name,
			    (size_t)len) == 0);
		vibefs_mount_txn_leave(m);
	}
	CHECK(vibefs_mount_sync(m) == 0);
	vibefs_mount_drop(m);
}

/* The mount after a crash, the power cut after cut writes of it (-1: no). */
static void
orphans_run(long cut)
{
	struct vibefs_mount_args a;
	struct vibefs_mount *m;

	orphans_prepare();
	nwrites = 0;
	nmarks = 0;
	nfmarks = 0;
	ti_budget = cut;
	margs(&a, 0);
	m = NULL;
	(void)vibefs_mount(ti.dev, 1, &a, &m, msg, sizeof(msg));
	if (m != NULL) {
		(void)vibefs_mount_sync(m);
		vibefs_mount_drop(m);
	}
	ti_budget = -1;
}

/*
 * A sync finds NHELD inodes whose store had failed and holds the last
 * reference of each: it deletes them all.
 */
static void
pile_run(long cut)
{
	static struct vibefs_ic *held[NHELD];
	struct vibefs_mount *m;
	unsigned i;

	m = held_files(held);
	for (i = 0; i < NHELD; i++) {
		held[i]->ic_dirty = 1;
		held[i]->ic_ix->ix_ndirty++;
		held[i]->ic_refs = 0;
	}
	nwrites = 0;
	nmarks = 0;
	nfmarks = 0;
	ti_budget = cut;
	(void)vibefs_mount_sync(m);
	vibefs_mount_drop(m);
	ti_budget = -1;
}

/* Cuts at flushes spread over what run() writes. */
static void
test_cuts(const char *tag, void (*run)(long cut))
{
	static long cuts[MAXMARKS];
	struct probs p;
	long cut;
	int i, n, ncuts, bad = 0;

	run(-1);
	ncuts = nfmarks;
	memcpy(cuts, fmarks, sizeof(cuts));
	timg_close(&ti);
	CHECK(ncuts > 1);
	fprintf(stderr, "%s: %d flushes\n", tag, ncuts);
	n = ncuts < NFLUSHCUTS ? ncuts : NFLUSHCUTS;
	for (i = 0; i < n; i++) {
		cut = cuts[i * ncuts / n];
		run(cut);
		restart();
		p = check();
		if (p.n != 0 && bad++ < NSHOW)
			fprintf(stderr, "%s: cut after write %ld: %u "
			    "problems after the next mount\n", tag, cut,
			    p.n);
		timg_close(&ti);
	}
	CHECK(bad == 0);
}

int
main(int argc, char **argv)
{
	const char *which = argc > 1 ? argv[1] : "all";
	unsigned i;

	/* A disk without power does not come back: no need to wait for it. */
	vibefs_mount_room_pause = MS;
	for (i = 0; i < sizeof(lcases) / sizeof(lcases[0]); i++)
		if (strcmp(which, "all") == 0 ||
		    strcmp(which, lcases[i].tag) == 0)
			test_large(&lcases[i]);
	if (strcmp(which, "all") == 0 || strcmp(which, "overflow") == 0)
		test_overflow();
	if (strcmp(which, "all") == 0 || strcmp(which, "mix") == 0)
		test_mix();
	if (strcmp(which, "all") == 0 || strcmp(which, "tail") == 0)
		test_tail();
	if (strcmp(which, "all") == 0 || strcmp(which, "gate") == 0)
		test_gate();
	if (strcmp(which, "all") == 0 || strcmp(which, "trim") == 0)
		test_trim();
	if (strcmp(which, "all") == 0 || strcmp(which, "labels") == 0)
		test_labels();
	if (strcmp(which, "all") == 0 || strcmp(which, "reap") == 0)
		test_reap();
	if (strcmp(which, "all") == 0 || strcmp(which, "flush") == 0)
		test_flush();
	if (strcmp(which, "all") == 0 || strcmp(which, "fsck") == 0)
		test_fsck_repairs();
	if (strcmp(which, "all") == 0 || strcmp(which, "orphans") == 0)
		test_cuts("orphans", orphans_run);
	if (strcmp(which, "all") == 0 || strcmp(which, "pile") == 0)
		test_cuts("pile", pile_run);
	return TEST_DONE("test_atomic");
}
