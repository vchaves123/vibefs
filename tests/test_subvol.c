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
 * Subvolumes: made, listed, mounted by number, kept apart (EXDEV),
 * removed with everything in them, and the removal of one that a stop
 * left half done going on at the next read-write mount. The check is
 * clean at every step and the space comes back.
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vibefs_check.h"
#include "vibefs_dir.h"
#include "vibefs_fsread.h"
#include "vibefs_meta.h"
#include "vibefs_mount.h"
#include "vibefs_subvol.h"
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

static int
vmount(uint32_t subvol)
{
	struct vibefs_mount_args a;
	struct vibefs_vfs_args va;

	vibefs_mount_defaults(&a);
	a.ma_writeback_ns = 3600000 * MS;
	a.ma_host_id = host;
	a.ma_host_name = "host-v";
	memset(&va, 0, sizeof(va));
	va.va_subvol = subvol;
	V = NULL;
	{
		int e = vibefs_vfs_mount(ti.dev, (unsigned)ti.n, &a, &va, &V,
		    msg, sizeof(msg));

		if (e != 0 && e != ENOENT)
			fprintf(stderr, "mount: %s\n", msg);
		return e;
	}
}

static void
vumount(void)
{
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
}

static void
quiet(void *arg, const char *problem)
{
	(void)arg;
	fprintf(stderr, "problem: %s\n", problem);
}

static int
problems(void)
{
	struct vibefs_fs *fs;
	unsigned np = 0;

	if (vibefs_fs_open(ti.dev, (unsigned)ti.n, &fs, msg, sizeof(msg)) != 0) {
		fprintf(stderr, "open: %s\n", msg);
		return -1;
	}
	if (vibefs_check(fs, quiet, NULL, &np) != 0)
		np = (unsigned)-1;
	vibefs_fs_close(fs);
	return (int)np;
}

static uint64_t
freeblocks(void)
{
	struct vibefs_vstat s;

	vibefs_vfs_statvfs(V, &s);
	return s.vs_bfree;
}

static void
mkfile(struct vibefs_ic *dir, const char *name, size_t len)
{
	struct vibefs_ic *n = NULL;
	struct vibefs_vfile *f = NULL;
	uint8_t *buf = calloc(1, len ? len : 1);
	size_t d = 0;

	CHECK(vibefs_vfs_create(V, &ROOT, dir, name, strlen(name), 0644, &n) ==
	    0 && n != NULL);
	if (n == NULL)
		exit(1);
	memset(buf, 0x5a, len);
	CHECK(vibefs_vfs_open(V, &ROOT, n, VIBEFS_OPEN_WRITE, &f) == 0);
	CHECK(vibefs_vfs_write(V, &ROOT, f, 0, buf, len, 0, &d) == 0 && d == len);
	CHECK(vibefs_vfs_close(V, f) == 0);
	free(buf);
	CHECK(vibefs_vfs_put(V, n) == 0);
}

/* A tree: nd directories of nf files, one 3 MiB file, a nested chain. */
static void
populate(int nd, int nf)
{
	struct vibefs_ic *root = NULL, *d = NULL, *c = NULL, *t;
	char name[32];
	int i, j;

	CHECK(vibefs_vfs_root(V, &root) == 0);
	for (i = 0; i < nd; i++) {
		snprintf(name, sizeof(name), "dir%d", i);
		CHECK(vibefs_vfs_mkdir(V, &ROOT, root, name, strlen(name), 0755,
		    &d) == 0);
		for (j = 0; j < nf; j++) {
			snprintf(name, sizeof(name), "file-with-a-long-name-%d", j);
			mkfile(d, name, 100 + (size_t)j * 37);
		}
		CHECK(vibefs_vfs_put(V, d) == 0);
	}
	mkfile(root, "big", 3 * MIB);
	t = root;
	vibefs_ic_ref(t);
	for (i = 0; i < 20; i++) {
		CHECK(vibefs_vfs_mkdir(V, &ROOT, t, "n", 1, 0755, &c) == 0);
		CHECK(vibefs_vfs_put(V, t) == 0);
		t = c;
	}
	CHECK(vibefs_vfs_symlink(V, &ROOT, t, "l", 1, "target", 6, &c) == 0);
	CHECK(vibefs_vfs_put(V, c) == 0);
	CHECK(vibefs_vfs_put(V, t) == 0);
	CHECK(vibefs_vfs_put(V, root) == 0);
}

struct lst {
	unsigned n;
	uint32_t id[8];
	int state[8];
	char name[8][VIBEFS_SUBVOL_NAME_MAX + 1];
};

static int
lst_fn(void *arg, const struct vibefs_subvol_info *si)
{
	struct lst *l = arg;

	if (l->n < 8) {
		l->id[l->n] = si->si_id;
		l->state[l->n] = si->si_state;
		snprintf(l->name[l->n], sizeof(l->name[0]), "%s", si->si_name);
	}
	l->n++;
	return 0;
}

static void
test_all(const char *tag, uint64_t jblocks)
{
	struct vibefs_ictx *ix;
	struct lst l;
	struct vibefs_ic *r0 = NULL, *r1 = NULL, *f = NULL;
	uint32_t id = 99;
	uint64_t before, mid, after;

	ti_journal_blocks = (long)jblocks;
	timg_make(&ti, tag, 2, 700 * MIB, 0);
	CHECK(vmount(0) == 0);
	ix = vibefs_vfs_mount_of(V)->mnt_ictx;
	before = freeblocks();

	/* Make. */
	CHECK(vibefs_vfs_subvol_create(V, "alpha", &id) == 0 && id == 1);
	CHECK(vibefs_vfs_subvol_create(V, "beta.2_x-y", &id) == 0 && id == 2);
	CHECK(vibefs_vfs_subvol_create(V, "alpha", &id) == EEXIST);
	CHECK(vibefs_vfs_subvol_create(V, "root", &id) == EEXIST);
	CHECK(vibefs_vfs_subvol_create(V, "", &id) == EINVAL);
	CHECK(vibefs_vfs_subvol_create(V, "a/b", &id) == EINVAL);
	CHECK(vibefs_vfs_subvol_create(V, "a b", &id) == EINVAL);
	CHECK(vibefs_vfs_subvol_create(V, "0123456789012345678901234567890123456789"
	    "01234567890123456789012345", &id) == EINVAL);
	memset(&l, 0, sizeof(l));
	CHECK(vibefs_vfs_subvol_list(V, lst_fn, &l) == 0 && l.n == 3);
	CHECK(l.id[0] == 0 && strcmp(l.name[0], "root") == 0);
	CHECK(l.id[1] == 1 && strcmp(l.name[1], "alpha") == 0 &&
	    l.state[1] == VIBEFS_SUBVOL_ACTIVE);
	CHECK(l.id[2] == 2 && strcmp(l.name[2], "beta.2_x-y") == 0);
	CHECK(vibefs_vfs_subvol_find(V, "alpha", &id) == 0 && id == 1);
	CHECK(vibefs_vfs_subvol_find(V, "nothing", &id) == ENOENT);
	CHECK(vibefs_vfs_subvol_delete(V, 0) == EBUSY);
	CHECK(vibefs_vfs_subvol_delete(V, 77) == ENOENT);

	/* Apart: no link or rename across. */
	CHECK(vibefs_dir_root(ix, 0, &r0) == 0);
	CHECK(vibefs_dir_root(ix, 1, &r1) == 0);
	mkfile(r0, "file0", 1000);
	CHECK(vibefs_vfs_lookup(V, &ROOT, r0, "file0", 5, &f) == 0);
	CHECK(vibefs_vfs_link(V, &ROOT, r1, "x", 1, f) == EXDEV);
	CHECK(vibefs_vfs_put(V, f) == 0);
	CHECK(vibefs_vfs_put(V, r1) == 0);
	CHECK(vibefs_vfs_put(V, r0) == 0);
	CHECK(vibefs_vfs_sync(V) == 0);
	vumount();
	CHECK(problems() == 0);

	/* Mount the new one, fill it. */
	CHECK(vmount(1) == 0);
	{
		struct vibefs_ic *root = NULL, *g = NULL;

		CHECK(vibefs_vfs_root(V, &root) == 0);
		CHECK(vibefs_vfs_lookup(V, &ROOT, root, "file0", 5, &g) == ENOENT);
		CHECK(vibefs_vfs_put(V, root) == 0);
	}
	mid = freeblocks();
	populate(12, 40);
	CHECK(vibefs_vfs_sync(V) == 0);
	CHECK(freeblocks() < mid);
	vumount();
	CHECK(problems() == 0);
	CHECK(vmount(7) == ENOENT);

	/* Remove it from the root one; the second goes on. */
	CHECK(vmount(0) == 0);
	CHECK(vibefs_vfs_subvol_delete(V, 1) == 0);
	CHECK(vibefs_vfs_subvol_find(V, "alpha", &id) == ENOENT);
	memset(&l, 0, sizeof(l));
	CHECK(vibefs_vfs_subvol_list(V, lst_fn, &l) == 0 && l.n == 2);
	CHECK(vibefs_vfs_subvol_delete(V, 1) == ENOENT);
	CHECK(vibefs_vfs_sync(V) == 0);
	vumount();
	CHECK(problems() == 0);
	CHECK(vmount(1) == ENOENT);

	/* The space is back; the numbers are not used again while there is a higher one. */
	CHECK(vmount(0) == 0);
	CHECK(vibefs_vfs_sync(V) == 0);
	after = freeblocks();
	CHECK(after + 64 >= before && after <= before + 64);
	CHECK(vibefs_vfs_subvol_create(V, "alpha", &id) == 0 && id == 3);
	vumount();

	/* A chain of directories deeper than any fixed limit of the walk. */
	CHECK(vmount(0) == 0);
	CHECK(vibefs_vfs_subvol_create(V, "deep", &id) == 0);
	vumount();
	CHECK(vmount(id) == 0);
	{
		struct vibefs_ic *t = NULL, *c = NULL;
		int i;

		CHECK(vibefs_vfs_root(V, &t) == 0);
		for (i = 0; i < 5000; i++) {
			CHECK(vibefs_vfs_mkdir(V, &ROOT, t, "d", 1, 0755, &c) == 0);
			CHECK(vibefs_vfs_put(V, t) == 0);
			t = c;
		}
		CHECK(vibefs_vfs_put(V, t) == 0);
	}
	CHECK(vibefs_vfs_sync(V) == 0);
	vumount();
	CHECK(vmount(0) == 0);
	CHECK(vibefs_vfs_subvol_delete(V, id) == 0);
	CHECK(vibefs_vfs_sync(V) == 0);
	vumount();
	CHECK(problems() == 0);

	/* A removal that a stop interrupted: marked, tree still there. */
	CHECK(vmount(3) == 0);
	populate(3, 10);
	CHECK(vibefs_vfs_sync(V) == 0);
	vumount();
	CHECK(vmount(0) == 0);
	ix = vibefs_vfs_mount_of(V)->mnt_ictx;
	CHECK(vibefs_subvol_set_state(ix, 3, VIBEFS_SUBVOL_DELETING) == 0);
	CHECK(vibefs_vfs_subvol_find(V, "alpha", &id) == ENOENT);
	CHECK(vibefs_vfs_sync(V) == 0);
	vumount();
	CHECK(vmount(3) == ENOENT);
	CHECK(vmount(0) == 0);	/* the removal goes on at this mount */
	memset(&l, 0, sizeof(l));
	CHECK(vibefs_vfs_subvol_list(V, lst_fn, &l) == 0 && l.n == 2);
	CHECK(vibefs_vfs_sync(V) == 0);
	vumount();
	CHECK(problems() == 0);
	CHECK(vmount(0) == 0);
	CHECK(vibefs_vfs_sync(V) == 0);
	after = freeblocks();
	CHECK(after + 64 >= before && after <= before + 64);
	vumount();
	timg_close(&ti);
}

int
main(void)
{
	test_all("sv-nojournal", 0);
	test_all("sv-journal", 1024);
	return TEST_DONE("test_subvol");
}
