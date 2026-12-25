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
 * A file system that had subvolumes (the implementation was removed, the
 * format was not): the SUBVOL feature is set and the table holds a second,
 * populated subvolume, built here with the layers below. It is mounted
 * read-only only, shows the first tree only, nothing that writes touches
 * it (fsck, grow, remove, journal, recreate), and the check finds nothing
 * wrong with it.
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vibefs_alloc.h"
#include "vibefs_btree.h"
#include "vibefs_cache.h"
#include "vibefs_check.h"
#include "vibefs_ctl.h"
#include "vibefs_fsck.h"
#include "vibefs_fsread.h"
#include "vibefs_inode.h"
#include "vibefs_inode_priv.h"
#include "vibefs_journal.h"
#include "vibefs_meta.h"
#include "vibefs_mount.h"
#include "vibefs_vfs.h"

#include "vibefs_test.h"
#include "vibefs_testimg.h"

#define MS		1000000ull
#define MIB		(1ull << 20)

static const uint8_t host[16] = { 0xf1, 0xf2, 0xf3, 0xf4, 5, 6, 7, 8,
    9, 10, 11, 12, 13, 14, 15, 16 };
static const struct vibefs_cred ROOT = { 0, 0, NULL, 0, 1 };

static struct timg ti;
static char msg[256];
static struct vibefs_vfs *V;
static vibefs_ino_t other_ino;		/* a file of the second subvolume */

static int
vmount(int mflags)
{
	struct vibefs_mount_args a;
	struct vibefs_vfs_args va;

	vibefs_mount_defaults(&a);
	a.ma_flags = mflags;
	a.ma_writeback_ns = 3600000 * MS;
	a.ma_host_id = host;
	a.ma_host_name = "host-s";
	memset(&va, 0, sizeof(va));
	V = NULL;
	return vibefs_vfs_mount(ti.dev, (unsigned)ti.n, &a, &va, &V, msg,
	    sizeof(msg));
}

static void
quiet(void *arg, const char *problem)
{
	(void)arg;
	if (getenv("FSCK_TEST_VERBOSE") != NULL)
		fprintf(stderr, "problem: %s\n", problem);
}

static int
problems(void)
{
	struct vibefs_fs *fs;
	unsigned n = 0;

	if (vibefs_fs_open(ti.dev, (unsigned)ti.n, &fs, msg, sizeof(msg)) != 0)
		return -1;
	if (vibefs_check(fs, quiet, NULL, &n) != 0)
		n = (unsigned)-1;
	vibefs_fs_close(fs);
	return (int)n;
}

static unsigned
writes(void)
{
	unsigned n = 0;
	int i;

	for (i = 0; i < ti.n; i++)
		n += ((struct wdev *)ti.dev[i]->dv_priv)->w_writes;
	return n;
}

static void
mkfile(struct vibefs_ic *dir, const char *name, size_t len)
{
	struct vibefs_ic *n = NULL;
	struct vibefs_vfile *f = NULL;
	uint8_t *buf = calloc(1, len);
	size_t d = 0;

	CHECK(vibefs_vfs_create(V, &ROOT, dir, name, strlen(name), 0644, &n) ==
	    0 && n != NULL);
	if (n == NULL)
		exit(1);
	memset(buf, 0x5a, len);
	CHECK(vibefs_vfs_open(V, &ROOT, n, VIBEFS_OPEN_WRITE, &f) == 0);
	CHECK(vibefs_vfs_write(V, &ROOT, f, 0, buf, len, 0, &d) == 0 &&
	    d == len);
	CHECK(vibefs_vfs_close(V, f) == 0);
	free(buf);
	other_ino = vibefs_ic_ino(n);
	CHECK(vibefs_vfs_put(V, n) == 0);
}

/* The tree of the subvolume table, to add a record to. */
struct svt {
	struct vibefs_cache_store st;
	struct vibefs_bt_tree t;
	struct vibefs_ictx *ix;
	unsigned	nalloc;
};

static int
svt_alloc(void *arg, vibefs_baddr_t hint, vibefs_baddr_t *addr)
{
	struct svt *o = arg;

	o->nalloc++;
	return vibefs_alloc_bt_alloc(o->ix->ix_alloc, hint, addr);
}

static void
svt_free(void *arg, vibefs_baddr_t addr)
{
	struct svt *o = arg;

	vibefs_alloc_bt_free(o->ix->ix_alloc, addr);
}

static void
add_record(struct vibefs_mount *m, uint32_t id, const char *name,
    vibefs_ino_t root, int state)
{
	struct {
		struct vibefs_subvol_rec r;
		char name[VIBEFS_SUBVOL_NAME_MAX];
	} sr;
	struct vibefs_inode si;
	struct svt o;
	vibefs_ino_t sino = vibefs_le64_get(&m->mnt_fs->fs_sb.sb_subvols);
	size_t nl = strlen(name);

	memset(&sr, 0, sizeof(sr));
	vibefs_le64_set(&sr.r.sv_root, root);
	sr.r.sv_state = (uint8_t)state;
	sr.r.sv_kind = VIBEFS_SVKIND_SUBVOL;
	sr.r.sv_namelen = (uint8_t)nl;
	memcpy(sr.name, name, nl);

	CHECK(vibefs_cache_read_inode(m->mnt_cache, sino, &si) == 0);
	memset(&o, 0, sizeof(o));
	o.ix = m->mnt_ictx;
	vibefs_cache_store_init(&o.st, m->mnt_cache, svt_alloc, svt_free, &o);
	o.t.bt_store = &o.st.cs_store;
	o.t.bt_meta = &m->mnt_fs->fs_meta;
	o.t.bt_owner = sino;
	o.t.bt_type = VIBEFS_T_SUBVOLS;
	o.t.bt_iroot = &si.i_u.root;
	CHECK(vibefs_bt_insert(&o.t, id, &sr, sizeof(sr.r) + nl) == 0);
	vibefs_le64_set(&si.i_blocks, vibefs_le64_get(&si.i_blocks) + o.nalloc);
	CHECK(vibefs_cache_write_inode(m->mnt_cache, sino, &si) == 0);
	vibefs_cache_store_release(&o.st);
}

/* A file in the first tree, and a second subvolume with a tree of its own. */
static void
build(uint64_t jblocks)
{
	struct vibefs_ic *root = NULL, *sv = NULL, *d = NULL;
	struct vibefs_icreate cr;
	struct vibefs_iattr ia;
	struct vibefs_mount *m;

	ti_journal_blocks = (long)jblocks;
	timg_make(&ti, "svro", 2, 200 * MIB, 0);
	CHECK(vmount(0) == 0);
	m = vibefs_vfs_mount_of(V);
	CHECK(vibefs_vfs_root(V, &root) == 0);
	mkfile(root, "mine", 5000);

	memset(&cr, 0, sizeof(cr));
	cr.cr_mode = VIBEFS_S_IFDIR | 0755;
	cr.cr_nlink = 2;
	cr.cr_subvol = 1;
	CHECK(vibefs_ic_create(m->mnt_ictx, &cr, &sv) == 0);
	if (sv == NULL)
		exit(1);
	memset(&ia, 0, sizeof(ia));
	ia.ia_parent = vibefs_ic_ino(sv);
	CHECK(vibefs_ic_setattr(sv, VIBEFS_IA_PARENT, &ia) == 0);
	add_record(m, 1, "other", vibefs_ic_ino(sv), VIBEFS_SUBVOL_ACTIVE);
	CHECK(vibefs_vfs_mkdir(V, &ROOT, sv, "d", 1, 0755, &d) == 0);
	mkfile(d, "theirs", 70000);
	mkfile(sv, "also", 100);
	CHECK(vibefs_vfs_put(V, d) == 0);
	CHECK(vibefs_ic_put(sv) == 0);
	CHECK(vibefs_vfs_put(V, root) == 0);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
}

static void
set_feature(struct vibefs_sb *sb)
{
	vibefs_le64_set(&sb->sb_ro_compat, VIBEFS_RO_COMPAT_SUBVOL);
}

/* Everything that writes refuses, and writes nothing. */
static void
refused(void)
{
	struct vibefs_fsck_args fa;
	struct vibefs_fsck_result fr;
	struct vibefs_remove_result rr;
	struct vibefs_grow_args ga;
	struct vibefs_grow_result gr;
	struct vibefs_recreate_args ra;
	struct vibefs_recreate_result rcr;
	uint64_t size;
	unsigned w = writes();

	memset(&fa, 0, sizeof(fa));
	fa.fa_report = quiet;
	CHECK(vibefs_fsck(ti.dev, (unsigned)ti.n, &fa, &fr, msg,
	    sizeof(msg)) == EROFS);
	CHECK(strstr(msg, "ro_compat") != NULL);
	CHECK(!fr.fr_mounted && fr.fr_journal_blocks == 0 &&
	    fr.fr_regions_fixed == 0);
	CHECK(vmount(0) == EROFS);
	memset(&ga, 0, sizeof(ga));
	CHECK(vibefs_grow_offline(ti.dev, (unsigned)ti.n, &ga, &gr, msg,
	    sizeof(msg)) == EROFS);
	CHECK(vibefs_remove_offline(ti.dev, (unsigned)ti.n, ti.dev[1], 0, &rr,
	    msg, sizeof(msg)) == EROFS);
	CHECK(vibefs_journal_add(ti.dev, (unsigned)ti.n, 1024, &size, msg,
	    sizeof(msg)) != 0);
	CHECK(vibefs_journal_remove(ti.dev, (unsigned)ti.n, msg,
	    sizeof(msg)) != 0);
	memset(&ra, 0, sizeof(ra));
	ra.ra_flags = VIBEFS_RECREATE_FORCE;
	CHECK(vibefs_recreate(ti.dev, (unsigned)ti.n, &ra, &rcr, msg,
	    sizeof(msg)) == EROFS);
	CHECK(writes() == w);
}

static void
test_read_only(uint64_t jblocks)
{
	struct vibefs_fsck_args fa;
	struct vibefs_fsck_result fr;
	struct vibefs_ic *root = NULL, *n = NULL, *t = NULL;
	unsigned w;

	build(jblocks);
	/* The check sees the second subvolume: without the feature it says. */
	CHECK(problems() == 1);
	timg_edit_labels(&ti, set_feature);
	CHECK(problems() == 0);
	refused();

	memset(&fa, 0, sizeof(fa));
	fa.fa_nowrite = 1;
	fa.fa_report = quiet;
	w = writes();
	CHECK(vibefs_fsck(ti.dev, (unsigned)ti.n, &fa, &fr, msg,
	    sizeof(msg)) == 0 && fr.fr_problems == 0 && fr.fr_left == 0);

	CHECK(vmount(VIBEFS_MNT_RDONLY) == 0);
	CHECK(vibefs_vfs_root(V, &root) == 0);
	CHECK(vibefs_vfs_lookup(V, &ROOT, root, "mine", 4, &n) == 0);
	CHECK(vibefs_vfs_put(V, n) == 0);
	/* What is in the other subvolume is not reached by number. */
	CHECK(vibefs_vfs_vget(V, other_ino, &t) == ENOENT && t == NULL);
	CHECK(vibefs_vfs_create(V, &ROOT, root, "new", 3, 0644, &t) == EROFS);
	CHECK(vibefs_vfs_remount(V, 0, 0, msg, sizeof(msg)) == EROFS);
	CHECK(vibefs_vfs_put(V, root) == 0);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(writes() == w);
	CHECK(problems() == 0);
	timg_close(&ti);
}

/* A committed transaction waiting in the journal is not applied either. */
static void
test_journal_waiting(void)
{
	struct vibefs_fs *fs;
	struct vibefs_journal *j;
	struct vibefs_ic *root = NULL;
	struct vibefs_fsck_args fa;
	struct vibefs_fsck_result fr;
	long k;
	int pending = 0;
	unsigned w;

	for (k = 0; k < 80 && !pending; k++) {
		build(1024);
		CHECK(vmount(0) == 0);
		CHECK(vibefs_vfs_root(V, &root) == 0);
		mkfile(root, "late", 30000);
		CHECK(vibefs_vfs_put(V, root) == 0);
		ti_budget = k;
		(void)vibefs_vfs_sync(V);
		ti_budget = -1;
		vibefs_vfs_drop(V);
		V = NULL;
		CHECK(vibefs_fs_open(ti.dev, (unsigned)ti.n, &fs, msg,
		    sizeof(msg)) == 0);
		CHECK(vibefs_journal_open(fs, &j) == 0);
		CHECK(vibefs_journal_pending(j, &pending, NULL, NULL) == 0);
		vibefs_journal_close(j);
		vibefs_fs_close(fs);
		if (!pending)
			timg_close(&ti);
	}
	CHECK(pending);
	if (!pending)
		return;
	timg_edit_labels(&ti, set_feature);
	w = writes();
	memset(&fa, 0, sizeof(fa));
	fa.fa_report = quiet;
	CHECK(vibefs_fsck(ti.dev, (unsigned)ti.n, &fa, &fr, msg,
	    sizeof(msg)) == EROFS);
	CHECK(vmount(VIBEFS_MNT_RDONLY) == EBUSY);
	CHECK(strstr(msg, "does not write") != NULL);
	CHECK(writes() == w);
	timg_close(&ti);
}

/* A removal that a stop left after the root went: not damage. */
static void
test_half_removed(void)
{
	struct vibefs_mount *m;

	build(0);
	CHECK(vmount(0) == 0);
	m = vibefs_vfs_mount_of(V);
	/* A record whose root is an inode that is not in use. */
	add_record(m, 2, "gone", other_ino + 40, VIBEFS_SUBVOL_DELETING);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	timg_edit_labels(&ti, set_feature);
	CHECK(problems() == 0);
	timg_close(&ti);
}

int
main(void)
{
	test_read_only(0);
	test_read_only(1024);
	test_journal_waiting();
	test_half_removed();
	return TEST_DONE("test_subvol_ro");
}
