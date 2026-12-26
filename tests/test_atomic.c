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
 * split: one fallocate dirties more blocks than the journal holds.  Not
 *        fixed yet: it needs operations made of several transactions, so
 *        it runs only when asked for by name.
 */

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vibefs_cache.h"
#include "vibefs_check.h"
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
	error = vibefs_dev_write(below, off, buf, len);
	n = __atomic_add_fetch(&nwrites, 1, __ATOMIC_SEQ_CST);
	if (error == 0 && off == jsb_off && nmarks < MAXMARKS)
		marks[nmarks++] = n;
	return error;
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

/* ---- split ----------------------------------------------------------- */

#define SPLIT_DISK	(128 * GIB)	/* sparse */
#define SPLIT_LEN	(100 * GIB)

/* fallocate and sync; the power goes after cut writes of the sync (-1: no). */
static void
split_run(long cut)
{
	struct vibefs_mount_args a;
	struct vibefs_vfs_args va;
	struct vibefs_vfs *v = NULL;
	struct vibefs_ic *root = NULL, *n = NULL;
	struct vibefs_vfile *f = NULL;

	new_image("asplit", SPLIT_DISK, VIBEFS_MKFS_JOURNAL_MIN);
	margs(&a, 0);
	memset(&va, 0, sizeof(va));
	CHECK(vibefs_vfs_mount(ti.dev, 1, &a, &va, &v, msg, sizeof(msg)) == 0);
	CHECK(vibefs_vfs_root(v, &root) == 0);
	CHECK(vibefs_vfs_create(v, &ROOT, root, "big", 3, 0644, &n) == 0);
	CHECK(vibefs_vfs_sync(v) == 0);
	CHECK(vibefs_vfs_open(v, &ROOT, n, VIBEFS_OPEN_WRITE, &f) == 0);
	CHECK(vibefs_vfs_fallocate(v, &ROOT, f, 0, SPLIT_LEN, 0) == 0);
	nwrites = 0;
	nmarks = 0;
	nfmarks = 0;
	ti_budget = cut;
	(void)vibefs_vfs_sync(v);
	vibefs_vfs_drop(v);	/* the machine stops */
	ti_budget = -1;
}

static void
test_split(void)
{
	static long cuts[MAXMARKS];
	struct probs p;
	int i, ncuts, bad = 0;

	split_run(-1);
	ncuts = nmarks;
	memcpy(cuts, marks, sizeof(cuts));
	timg_close(&ti);
	fprintf(stderr, "split: %d writes of the journal superblock in one "
	    "sync\n", ncuts);
	for (i = 0; i < ncuts; i++) {
		split_run(cuts[i]);
		restart();
		p = check();
		if (p.n != 0) {
			bad++;
			fprintf(stderr, "split: cut after write %ld: %u "
			    "problems\n", cuts[i], p.n);
			(void)run_fsck();
			p = check();
			fprintf(stderr, "split:   after fsck: %u problems\n",
			    p.n);
		}
		timg_close(&ti);
	}
	CHECK(bad == 0);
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

	new_image("apile", 300 * TI_MIB, 16);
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

	if (strcmp(which, "split") == 0)
		test_split();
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
