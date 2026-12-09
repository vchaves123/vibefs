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
 * The table of nodes of the FUSE driver (os/fuse/vibefs_fnode.h):
 * node ids (the root is 1, the others are inode numbers), counts of
 * lookups and forget, the reference each node keeps (a leak or a
 * double put shows as EBUSY or as a damaged file system at the
 * unmount), files unlinked while the kernel knows them, the export
 * hook, and many threads adopting, getting and forgetting at once.
 */

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vibefs_alloc.h"
#include "vibefs_check.h"
#include "vibefs_dir.h"
#include "vibefs_fnode.h"
#include "vibefs_fsread.h"
#include "vibefs_inode.h"
#include "vibefs_meta.h"
#include "vibefs_mount.h"
#include "vibefs_vfs.h"

#include "vibefs_test.h"
#include "vibefs_testimg.h"
#include "vibefs_user.h"

#define MS		1000000ull
#define MIB		(1ull << 20)

static const uint8_t host[16] = { 0xa1, 0xa2, 0xa3, 0xa4, 5, 6, 7, 8,
    9, 10, 11, 12, 13, 14, 15, 16 };
static const struct vibefs_cred ROOT = { 0, 0, NULL, 0, 1 };

static struct timg ti;
static char msg[256];
static struct vibefs_vfs *V;
static struct vibefs_ftab *T;

static void
start(const char *tag, int export_mode)
{
	struct vibefs_mount_args a;
	struct vibefs_vfs_args va;

	timg_make(&ti, tag, 1, 300 * MIB, 0);
	vibefs_mount_defaults(&a);
	a.ma_writeback_ns = 3600000 * MS;
	a.ma_host_id = host;
	a.ma_host_name = "host-a";
	memset(&va, 0, sizeof(va));
	if (vibefs_vfs_mount(ti.dev, (unsigned)ti.n, &a, &va, &V, msg,
	    sizeof(msg)) != 0) {
		fprintf(stderr, "mount: %s\n", msg);
		exit(1);
	}
	CHECK(vibefs_ftab_create(V, export_mode, &T) == 0);
	if (T == NULL)
		exit(1);
}

static unsigned probs;

static void
report(void *arg, const char *problem)
{
	(void)arg;
	probs++;
	fprintf(stderr, "check: %s\n", problem);
}

static void
finish(void)
{
	struct vibefs_fs *fs;
	unsigned np;

	/* Held nodes make the unmount refuse; none are left after destroy. */
	CHECK(vibefs_ftab_destroy(T) == 0);
	T = NULL;
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	probs = 0;
	CHECK(vibefs_fs_open(ti.dev, (unsigned)ti.n, &fs, msg,
	    sizeof(msg)) == 0);
	CHECK(vibefs_check(fs, report, &probs, &np) == 0 && probs == 0);
	vibefs_fs_close(fs);
	timg_close(&ti);
}

/* A new file in the root, as the driver does it: create, then adopt. */
static uint64_t
mk(const char *name, struct vibefs_ic **keep)
{
	struct vibefs_ic *root, *ic = NULL;
	uint64_t id = 0;

	CHECK(vibefs_ftab_get(T, VIBEFS_FUSE_ROOT_ID, &root) == 0);
	CHECK(vibefs_vfs_create(V, &ROOT, root, name, strlen(name), 0644,
	    &ic) == 0);
	CHECK(vibefs_vfs_put(V, root) == 0);
	if (ic == NULL)
		exit(1);
	if (keep != NULL) {
		vibefs_ic_ref(ic);
		*keep = ic;
	}
	CHECK(vibefs_ftab_adopt(T, ic, NULL, &id) == 0);
	return id;
}

/* Another lookup of a name, adopted: the node id and a new count. */
static uint64_t
look(const char *name, int *errp)
{
	struct vibefs_ic *root, *ic = NULL;
	uint64_t id = 0;
	int e;

	CHECK(vibefs_ftab_get(T, VIBEFS_FUSE_ROOT_ID, &root) == 0);
	e = vibefs_vfs_lookup(V, &ROOT, root, name, strlen(name), &ic);
	CHECK(vibefs_vfs_put(V, root) == 0);
	if (e == 0)
		e = vibefs_ftab_adopt(T, ic, NULL, &id);
	if (errp != NULL)
		*errp = e;
	return id;
}

static void
test_basic(void)
{
	struct vibefs_ic *ic, *kept;
	uint64_t a, b, a2;
	struct vibefs_vattr va;
	int e;

	start("fnode-basic", 0);
	/* The root: id 1, count 1, and a node. */
	CHECK(vibefs_ftab_count(T) == 1);
	CHECK(vibefs_ftab_lookups(T, VIBEFS_FUSE_ROOT_ID) == 1);
	CHECK(vibefs_ftab_get(T, VIBEFS_FUSE_ROOT_ID, &ic) == 0 && ic != NULL);
	CHECK(vibefs_ftab_nodeid(T, vibefs_vfs_ino(ic)) == VIBEFS_FUSE_ROOT_ID);
	CHECK(vibefs_vfs_put(V, ic) == 0);
	/* Ids that were never given are stale. */
	CHECK(vibefs_ftab_get(T, 0, &ic) == ESTALE && ic == NULL);
	CHECK(vibefs_ftab_get(T, 12345, &ic) == ESTALE && ic == NULL);
	CHECK(vibefs_ftab_get(T, UINT64_MAX, &ic) == ESTALE);

	/* A file: its id is its inode number, never 1, with count 1. */
	a = mk("a", &kept);
	CHECK(a == vibefs_vfs_ino(kept) && a != VIBEFS_FUSE_ROOT_ID);
	CHECK(vibefs_ftab_count(T) == 2 && vibefs_ftab_lookups(T, a) == 1);
	CHECK(vibefs_vfs_put(V, kept) == 0);
	b = mk("b", NULL);
	CHECK(b != a && vibefs_ftab_count(T) == 3);

	/* The same file looked up again is the same node, one count more. */
	a2 = look("a", &e);
	CHECK(e == 0 && a2 == a && vibefs_ftab_count(T) == 3);
	CHECK(vibefs_ftab_lookups(T, a) == 2);
	a2 = look("a", &e);
	CHECK(e == 0 && a2 == a && vibefs_ftab_lookups(T, a) == 3);

	/* A hard link is the same node. */
	{
		struct vibefs_ic *root, *t;

		CHECK(vibefs_ftab_get(T, VIBEFS_FUSE_ROOT_ID, &root) == 0);
		CHECK(vibefs_ftab_get(T, a, &t) == 0);
		CHECK(vibefs_vfs_link(V, &ROOT, root, "a-link", 6, t) == 0);
		CHECK(vibefs_ftab_adopt(T, t, NULL, &a2) == 0 && a2 == a);
		CHECK(vibefs_vfs_put(V, root) == 0);
	}
	CHECK(vibefs_ftab_lookups(T, a) == 4 && vibefs_ftab_count(T) == 3);

	/* ".." of the root is the root: id 1, a lookup more. */
	{
		struct vibefs_ic *root, *up = NULL;
		uint64_t id = 0;

		CHECK(vibefs_ftab_get(T, VIBEFS_FUSE_ROOT_ID, &root) == 0);
		CHECK(vibefs_vfs_lookup(V, &ROOT, root, "..", 2, &up) == 0);
		CHECK(vibefs_ftab_adopt(T, up, NULL, &id) == 0 &&
		    id == VIBEFS_FUSE_ROOT_ID);
		CHECK(vibefs_ftab_lookups(T, VIBEFS_FUSE_ROOT_ID) == 2);
		CHECK(vibefs_vfs_put(V, root) == 0);
	}

	/* Forget: partly, then all; the node is gone at zero, not before. */
	vibefs_ftab_forget(T, a, 3);
	CHECK(vibefs_ftab_lookups(T, a) == 1 && vibefs_ftab_count(T) == 3);
	CHECK(vibefs_ftab_get(T, a, &ic) == 0);
	vibefs_vfs_getattr(V, ic, &va);
	CHECK(va.va_nlink == 2);
	CHECK(vibefs_vfs_put(V, ic) == 0);
	vibefs_ftab_forget(T, a, 1);
	CHECK(vibefs_ftab_lookups(T, a) == 0 && vibefs_ftab_count(T) == 2);
	CHECK(vibefs_ftab_get(T, a, &ic) == ESTALE);
	/* The file itself is still there. */
	CHECK(look("a", &e) == a && e == 0);
	CHECK(vibefs_ftab_lookups(T, a) == 1);

	/* Forgetting what is not there is ignored; the root is never lost. */
	vibefs_ftab_forget(T, 987654, 1);
	vibefs_ftab_forget(T, a + 1000, 5);
	vibefs_ftab_forget(T, VIBEFS_FUSE_ROOT_ID, 100);
	CHECK(vibefs_ftab_lookups(T, VIBEFS_FUSE_ROOT_ID) == 2);
	CHECK(vibefs_ftab_count(T) == 3);
	/* More than the count: the node goes, nothing else. */
	vibefs_ftab_forget(T, a, 50);
	CHECK(vibefs_ftab_lookups(T, a) == 0 && vibefs_ftab_count(T) == 2);
	CHECK(vibefs_ftab_get(T, b, &ic) == 0 && vibefs_vfs_put(V, ic) == 0);

	/* A name that is not there is no node. */
	CHECK(look("nope", &e) == 0 && e == ENOENT);
	CHECK(vibefs_ftab_count(T) == 2);
	finish();
}

/* An unlinked file lives until the last forget; then it is deleted. */
static void
test_unlinked(void)
{
	struct vibefs_ic *root, *ic;
	struct vibefs_vfile *f;
	struct vibefs_vattr va;
	struct vibefs_alloc_stats st;
	uint64_t id, free_before, ino;
	char buf[16];
	size_t n;
	int e;

	start("fnode-unlinked", 0);
	id = mk("victim", NULL);
	(void)look("victim", &e);
	CHECK(vibefs_ftab_get(T, id, &ic) == 0);
	ino = vibefs_vfs_ino(ic);
	CHECK(vibefs_vfs_open(V, &ROOT, ic, VIBEFS_OPEN_READ |
	    VIBEFS_OPEN_WRITE, &f) == 0);
	CHECK(vibefs_vfs_write(V, &ROOT, f, 0, "0123456789", 10, 0, &n) == 0 &&
	    n == 10);
	CHECK(vibefs_vfs_put(V, ic) == 0);
	/* Data past the inline limit, so that blocks are taken. */
	{
		char big[8192];

		memset(big, 'x', sizeof(big));
		CHECK(vibefs_vfs_write(V, &ROOT, f, 4096, big, sizeof(big), 0,
		    &n) == 0 && n == sizeof(big));
	}
	CHECK(vibefs_vfs_sync(V) == 0);
	vibefs_alloc_get_stats(vibefs_vfs_mount_of(V)->mnt_alloc, &st);
	free_before = st.as_free_blocks;

	CHECK(vibefs_ftab_get(T, VIBEFS_FUSE_ROOT_ID, &root) == 0);
	CHECK(vibefs_vfs_unlink(V, &ROOT, root, "victim", 6) == 0);
	CHECK(vibefs_vfs_put(V, root) == 0);
	CHECK(look("victim", &e) == 0 && e == ENOENT);

	/* The kernel still has it: attributes and data are there. */
	CHECK(vibefs_ftab_get(T, id, &ic) == 0);
	vibefs_vfs_getattr(V, ic, &va);
	CHECK(va.va_nlink == 0 && va.va_size == 4096 + 8192);
	CHECK(vibefs_vfs_put(V, ic) == 0);
	CHECK(vibefs_vfs_read(V, f, 0, buf, 10, &n) == 0 && n == 10 &&
	    memcmp(buf, "0123456789", 10) == 0);
	CHECK(vibefs_vfs_close(V, f) == 0);
	/* Two lookups were counted: one forget leaves it. */
	vibefs_ftab_forget(T, id, 1);
	CHECK(vibefs_ftab_get(T, id, &ic) == 0 && vibefs_vfs_put(V, ic) == 0);
	CHECK(vibefs_vfs_vget(V, ino, &ic) == 0 && vibefs_vfs_put(V, ic) == 0);
	vibefs_ftab_forget(T, id, 1);
	CHECK(vibefs_ftab_get(T, id, &ic) == ESTALE);
	/* The last reference deleted it: the inode is free, the space is back. */
	CHECK(vibefs_vfs_vget(V, ino, &ic) == ENOENT);
	CHECK(vibefs_vfs_sync(V) == 0 && vibefs_vfs_sync(V) == 0);
	vibefs_alloc_get_stats(vibefs_vfs_mount_of(V)->mnt_alloc, &st);
	CHECK(st.as_free_blocks > free_before);
	finish();
}

/* A table destroyed with nodes in it drops their references. */
static void
test_destroy(void)
{
	uint64_t a, i;
	char name[16];
	int e;

	start("fnode-destroy", 0);
	for (i = 0; i < 40; i++) {
		snprintf(name, sizeof(name), "f%u", (unsigned)i);
		a = mk(name, NULL);
		(void)look(name, &e);
	}
	CHECK(vibefs_ftab_count(T) == 41);
	/* Nodes held: the file system will not unmount until they go. */
	CHECK(vibefs_vfs_unmount(V, 0) == EBUSY);
	finish();
	(void)a;
}

/* A vget that answers with another inode than the one asked for. */
static int
vget_wrong(struct vibefs_vfs *v, vibefs_ino_t ino, struct vibefs_ic **np)
{
	(void)ino;
	return vibefs_vfs_root(v, np);
}

/* The hook for NFS: node ids from file handles. */
static void
test_export(void)
{
	struct vibefs_ic *root, *ic, *got;
	uint64_t id, ino, ino_y, gone;
	int e;

	/* Without it, an id the kernel was not given is stale. */
	start("fnode-noexport", 0);
	id = mk("x", NULL);
	vibefs_ftab_forget(T, id, 1);
	CHECK(vibefs_ftab_get(T, id, &ic) == ESTALE);
	finish();

	start("fnode-export", 1);
	id = mk("x", NULL);
	CHECK(vibefs_ftab_get(T, id, &ic) == 0);
	ino = vibefs_vfs_ino(ic);
	CHECK(vibefs_vfs_put(V, ic) == 0);
	vibefs_ftab_forget(T, id, 1);
	CHECK(vibefs_ftab_count(T) == 1);
	/*
	 * Not in the table, but a real inode: the request gets it, and the
	 * table does not (no forget would ever come for a count of 0).
	 */
	CHECK(vibefs_ftab_get(T, ino, &got) == 0 && got != NULL);
	CHECK(vibefs_vfs_ino(got) == ino);
	CHECK(vibefs_ftab_count(T) == 1 && vibefs_ftab_lookups(T, ino) == 0);
	/* The lookup of "." that follows counts it, and the node is made. */
	CHECK(vibefs_ftab_adopt(T, got, NULL, &id) == 0 && id == ino);
	CHECK(vibefs_ftab_lookups(T, ino) == 1 && vibefs_ftab_count(T) == 2);
	/* Another handle request is the node that is there, no new count. */
	CHECK(vibefs_ftab_get(T, ino, &got) == 0 && vibefs_vfs_ino(got) == ino);
	CHECK(vibefs_vfs_put(V, got) == 0);
	CHECK(vibefs_ftab_lookups(T, ino) == 1 && vibefs_ftab_count(T) == 2);
	vibefs_ftab_forget(T, ino, 1);
	CHECK(vibefs_ftab_count(T) == 1);
	/* An inode that does not exist, ids that are not inodes. */
	ic = NULL;
	CHECK(vibefs_ftab_get(T, vibefs_ino(1, 500, 3), &ic) != 0 && ic == NULL);
	CHECK(vibefs_ftab_get(T, 0, &ic) == ESTALE);
	CHECK(vibefs_ftab_get(T, 1, &ic) == 0 && vibefs_vfs_put(V, ic) == 0);
	CHECK(vibefs_ftab_get(T, 5, &ic) != 0);
	/* The root by its inode number is not a node id. */
	CHECK(vibefs_ftab_get(T, VIBEFS_FUSE_ROOT_ID, &root) == 0);
	CHECK(vibefs_ftab_get(T, vibefs_vfs_ino(root), &ic) == ESTALE);
	CHECK(vibefs_vfs_put(V, root) == 0);
	/* A file that was deleted does not come back from a stale id. */
	gone = mk("y", NULL);
	CHECK(vibefs_ftab_get(T, VIBEFS_FUSE_ROOT_ID, &root) == 0);
	CHECK(vibefs_vfs_unlink(V, &ROOT, root, "y", 1) == 0);
	CHECK(vibefs_vfs_put(V, root) == 0);
	vibefs_ftab_forget(T, gone, 1);
	CHECK(vibefs_ftab_get(T, gone, &ic) == ENOENT);

	/*
	 * A handle that is asked for and never followed by a lookup, of a
	 * file that is then removed: nothing holds the inode, it is deleted
	 * when the request is done (a node of count 0 in the table would
	 * have kept it until the unmount).
	 */
	ino_y = mk("z", &got);
	ino = vibefs_vfs_ino(got);
	CHECK(vibefs_vfs_put(V, got) == 0);
	vibefs_ftab_forget(T, ino_y, 1);
	CHECK(vibefs_ftab_get(T, ino, &got) == 0);
	CHECK(vibefs_ftab_count(T) == 1);
	CHECK(vibefs_ftab_get(T, VIBEFS_FUSE_ROOT_ID, &root) == 0);
	CHECK(vibefs_vfs_unlink(V, &ROOT, root, "z", 1) == 0);
	CHECK(vibefs_vfs_put(V, root) == 0);
	CHECK(vibefs_vfs_vget(V, ino, &ic) == 0 && vibefs_vfs_put(V, ic) == 0);
	CHECK(vibefs_vfs_put(V, got) == 0);
	CHECK(vibefs_vfs_vget(V, ino, &ic) == ENOENT);

	/* A vget that answers with another inode: stale, nothing kept. */
	vibefs_ftab_set_vget(T, vget_wrong);
	ino_y = mk("w", &got);
	ino = vibefs_vfs_ino(got);
	CHECK(vibefs_vfs_put(V, got) == 0);
	vibefs_ftab_forget(T, ino_y, 1);
	ic = NULL;
	CHECK(vibefs_ftab_get(T, ino, &ic) == ESTALE && ic == NULL);
	CHECK(vibefs_ftab_count(T) == 1);
	vibefs_ftab_set_vget(T, vibefs_vfs_vget);
	CHECK(vibefs_ftab_get(T, ino, &ic) == 0 && vibefs_vfs_put(V, ic) == 0);
	(void)look("x", &e);
	finish();
}

/* The count of a node does not wrap around. */
static void
test_overflow(void)
{
	struct vibefs_ic *root, *ic = NULL;
	uint64_t id;

	start("fnode-overflow", 0);
	id = mk("o", NULL);
	vibefs_ftab_set_lookups(T, id, UINT64_MAX);
	CHECK(vibefs_ftab_get(T, VIBEFS_FUSE_ROOT_ID, &root) == 0);
	CHECK(vibefs_vfs_lookup(V, &ROOT, root, "o", 1, &ic) == 0);
	CHECK(vibefs_vfs_put(V, root) == 0);
	/* Refused, the count stays, and the reference is put (finish checks). */
	CHECK(vibefs_ftab_adopt(T, ic, NULL, &id) == EOVERFLOW);
	CHECK(vibefs_ftab_lookups(T, id) == UINT64_MAX);
	CHECK(vibefs_ftab_count(T) == 2);
	finish();
}

/* Memory for a node is taken before the change, and cannot run out after. */
static void
test_spare(void)
{
	struct vibefs_ic *root, *ic = NULL, *ic2 = NULL;
	struct vibefs_ftab *t2 = NULL;
	struct fnode *sp;
	uint64_t id = 0, id2 = 0;
	long i;
	int e;

	start("fnode-spare", 0);
	vibefs_fnode_release(NULL);
	sp = vibefs_fnode_reserve();
	CHECK(sp != NULL);
	vibefs_fnode_release(sp);
	vibefs_user_alloc_fail_after = 0;
	CHECK(vibefs_fnode_reserve() == NULL);
	CHECK(vibefs_user_alloc_fail_after == -1);

	CHECK(vibefs_ftab_get(T, VIBEFS_FUSE_ROOT_ID, &root) == 0);
	CHECK(vibefs_vfs_create(V, &ROOT, root, "s1", 2, 0644, &ic) == 0);
	CHECK(vibefs_vfs_create(V, &ROOT, root, "s2", 2, 0644, &ic2) == 0);
	CHECK(vibefs_vfs_put(V, root) == 0);

	/* Without a spare memory can be missing: ENOMEM, the reference is put. */
	vibefs_user_alloc_fail_after = 0;
	CHECK(vibefs_ftab_adopt(T, ic, NULL, &id) == ENOMEM);
	CHECK(vibefs_user_alloc_fail_after == -1);
	CHECK(vibefs_ftab_count(T) == 1);

	/* With a spare the adoption allocates nothing, so it cannot fail. */
	sp = vibefs_fnode_reserve();
	CHECK(sp != NULL);
	vibefs_user_alloc_fail_after = 0;
	CHECK(vibefs_ftab_adopt(T, ic2, sp, &id2) == 0);
	CHECK(vibefs_user_alloc_fail_after == 0);
	vibefs_user_alloc_fail_after = -1;
	CHECK(vibefs_ftab_count(T) == 2 && vibefs_ftab_lookups(T, id2) == 1);

	/* A spare is used up when the node is there already (ASan: no leak). */
	CHECK(vibefs_ftab_get(T, id2, &ic2) == 0);
	sp = vibefs_fnode_reserve();
	CHECK(sp != NULL);
	CHECK(vibefs_ftab_adopt(T, ic2, sp, &id) == 0 && id == id2);
	CHECK(vibefs_ftab_lookups(T, id2) == 2 && vibefs_ftab_count(T) == 2);

	/* The overflow with a spare: refused, spare and reference given back. */
	vibefs_ftab_set_lookups(T, id2, UINT64_MAX);
	CHECK(vibefs_ftab_get(T, id2, &ic2) == 0);
	sp = vibefs_fnode_reserve();
	CHECK(sp != NULL);
	CHECK(vibefs_ftab_adopt(T, ic2, sp, &id) == EOVERFLOW);
	CHECK(vibefs_ftab_lookups(T, id2) == UINT64_MAX);
	vibefs_ftab_set_lookups(T, id2, 1);

	/* A table that cannot be made leaves nothing behind. */
	for (i = 0; i < 6; i++) {
		vibefs_user_alloc_fail_after = i;
		e = vibefs_ftab_create(V, 0, &t2);
		vibefs_user_alloc_fail_after = -1;
		if (e == 0) {
			CHECK(t2 != NULL && vibefs_ftab_destroy(t2) == 0);
		} else
			CHECK(e == ENOMEM && t2 == NULL);
	}
	finish();
}

/*
 * Threads: each one makes lookups of the same few files, gets and
 * puts, and forgets what it counted; the counts must come out exactly.
 */
#define NTHREADS	6
#define NFILES		5
#define ROUNDS		3000

static uint64_t ids[NFILES];
static unsigned long adopted[NTHREADS];

static void *
hammer(void *arg)
{
	unsigned t = (unsigned)(uintptr_t)arg;
	uint32_t s = 12345u + t * 7919u;
	struct vibefs_ic *root, *ic;
	uint64_t id, held[NFILES] = { 0 };
	char name[8];
	unsigned i, f;
	int e;

	for (i = 0; i < ROUNDS; i++) {
		s = s * 1103515245u + 12345u;
		f = (s >> 16) % NFILES;
		switch ((s >> 8) % 4) {
		case 0:
		case 1:
			if (vibefs_ftab_get(T, VIBEFS_FUSE_ROOT_ID, &root) != 0)
				abort();
			snprintf(name, sizeof(name), "h%u", f);
			ic = NULL;
			e = vibefs_vfs_lookup(V, &ROOT, root, name,
			    strlen(name), &ic);
			if (vibefs_vfs_put(V, root) != 0)
				abort();
			if (e != 0 || vibefs_ftab_adopt(T, ic, NULL, &id) != 0)
				abort();
			if (id != ids[f])
				abort();
			held[f]++;
			adopted[t]++;
			break;
		case 2:
			/* The node is in the table while this thread counts it. */
			if (held[f] > 0) {
				if (vibefs_ftab_get(T, ids[f], &ic) != 0)
					abort();
				if (vibefs_vfs_put(V, ic) != 0)
					abort();
			}
			break;
		default:
			if (held[f] > 0) {
				uint64_t n = 1 + (s >> 4) % held[f];

				vibefs_ftab_forget(T, ids[f], n);
				held[f] -= n;
			}
			break;
		}
	}
	for (f = 0; f < NFILES; f++)
		if (held[f] > 0)
			vibefs_ftab_forget(T, ids[f], held[f]);
	return NULL;
}

static void
test_threads(void)
{
	pthread_t th[NTHREADS];
	unsigned t, f;
	char name[8];
	struct vibefs_ic *ic;

	start("fnode-threads", 0);
	/* Each file has one count of its own, which keeps it in the table. */
	for (f = 0; f < NFILES; f++) {
		snprintf(name, sizeof(name), "h%u", f);
		ids[f] = mk(name, NULL);
	}
	for (t = 0; t < NTHREADS; t++)
		CHECK(pthread_create(&th[t], NULL, hammer,
		    (void *)(uintptr_t)t) == 0);
	for (t = 0; t < NTHREADS; t++)
		CHECK(pthread_join(th[t], NULL) == 0);
	CHECK(vibefs_ftab_count(T) == 1 + NFILES);
	for (f = 0; f < NFILES; f++) {
		CHECK(vibefs_ftab_lookups(T, ids[f]) == 1);
		CHECK(vibefs_ftab_get(T, ids[f], &ic) == 0 &&
		    vibefs_vfs_put(V, ic) == 0);
	}
	for (t = 0; t < NTHREADS; t++)
		CHECK(adopted[t] > 0);
	/* And one forget each takes them out. */
	for (f = 0; f < NFILES; f++)
		vibefs_ftab_forget(T, ids[f], 1);
	CHECK(vibefs_ftab_count(T) == 1);
	finish();
}

int
main(void)
{
	test_basic();
	test_unlinked();
	test_destroy();
	test_export();
	test_overflow();
	test_spare();
	test_threads();
	return TEST_DONE("test_fnode");
}
