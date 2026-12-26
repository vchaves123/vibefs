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
 * fsck_vibefs (vibefs_fsck.h): a clean file system is left alone; link
 * counts that are wrong are corrected; a file in use that no directory
 * names goes to lost+found with its data; a bitmap that leaks blocks, or
 * marks free what is used, is rewritten; a transaction of the journal that
 * is committed and not in place is applied; -n changes nothing.
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vibefs_check.h"
#include "vibefs_dir.h"
#include "vibefs_fsck.h"
#include "vibefs_fsread.h"
#include "vibefs_journal.h"
#include "vibefs_meta.h"
#include "vibefs_mount.h"
#include "vibefs_region.h"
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
vmount(int mflags)
{
	struct vibefs_mount_args a;
	struct vibefs_vfs_args va;

	vibefs_mount_defaults(&a);
	a.ma_flags = mflags;
	a.ma_writeback_ns = 3600000 * MS;
	a.ma_host_id = host;
	a.ma_host_name = "host-f";
	memset(&va, 0, sizeof(va));
	va.va_flags = VIBEFS_VFS_STRICTATIME;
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
fsck(int nowrite, struct vibefs_fsck_result *r)
{
	struct vibefs_fsck_args fa;

	memset(&fa, 0, sizeof(fa));
	fa.fa_nowrite = nowrite;
	fa.fa_report = quiet;
	return vibefs_fsck(ti.dev, (unsigned)ti.n, &fa, r, msg, sizeof(msg));
}

/* Problems the checker finds now. */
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

static void
fill(uint8_t *buf, size_t len, unsigned seed)
{
	size_t i;

	for (i = 0; i < len; i++)
		buf[i] = (uint8_t)(seed * 131u + (unsigned)(i * 7u));
}

static struct vibefs_ic *
mkfile(struct vibefs_ic *dir, const char *name, size_t len, unsigned seed)
{
	struct vibefs_ic *n = NULL;
	struct vibefs_vfile *f = NULL;
	uint8_t *buf;
	size_t d = 0;

	CHECK(vibefs_vfs_create(V, &ROOT, dir, name, strlen(name), 0644, &n) ==
	    0 && n != NULL);
	if (n == NULL)
		exit(1);
	if (len != 0) {
		buf = malloc(len);
		fill(buf, len, seed);
		CHECK(vibefs_vfs_open(V, &ROOT, n, VIBEFS_OPEN_WRITE, &f) == 0);
		CHECK(vibefs_vfs_write(V, &ROOT, f, 0, buf, len, 0, &d) == 0 &&
		    d == len);
		CHECK(vibefs_vfs_close(V, f) == 0);
		free(buf);
	}
	return n;
}

static int
set_nlink_fn(void *arg, const struct vibefs_iattr *cur, unsigned *mask,
    struct vibefs_iattr *next)
{
	(void)cur;
	*mask = VIBEFS_IA_NLINK;
	next->ia_nlink = *(uint32_t *)arg;
	return 0;
}

static void
set_nlink(struct vibefs_ic *ic, uint32_t n)
{
	CHECK(vibefs_ic_modify(ic, set_nlink_fn, &n) == 0);
}

static void
new_image(const char *tag, uint64_t jblocks)
{
	ti_journal_blocks = (long)jblocks;
	timg_make(&ti, tag, 1, 200 * MIB, 0);
}

/* The file whose name is in dir has this data. */
static int
data_is(struct vibefs_ic *n, size_t len, unsigned seed)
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

static void
test_clean(uint64_t jblocks)
{
	struct vibefs_fsck_result r;
	struct vibefs_ic *root = NULL, *f;

	new_image("fsck-clean", jblocks);
	CHECK(vmount(0) == 0);
	CHECK(vibefs_vfs_root(V, &root) == 0);
	f = mkfile(root, "f", 20000, 1);
	CHECK(vibefs_vfs_put(V, f) == 0);
	CHECK(vibefs_vfs_put(V, root) == 0);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(fsck(1, &r) == 0 && r.fr_problems == 0 && r.fr_left == 0);
	CHECK(fsck(0, &r) == 0 && r.fr_problems == 0 && !r.fr_mounted &&
	    r.fr_regions_fixed == 0);
	CHECK(problems() == 0);
	timg_close(&ti);
}

/* Link counts and a file that nothing names. */
static void
test_namespace(uint64_t jblocks)
{
	struct vibefs_fsck_result r;
	struct vibefs_ic *root = NULL, *f, *g, *d, *lf = NULL, *h = NULL;
	struct vibefs_mount *m;
	vibefs_ino_t gino;
	char name[40];

	new_image("fsck-ns", jblocks);
	CHECK(vmount(0) == 0);
	m = vibefs_vfs_mount_of(V);
	CHECK(vibefs_vfs_root(V, &root) == 0);
	f = mkfile(root, "f", 7000, 2);
	g = mkfile(root, "g", 30000, 3);
	CHECK(vibefs_vfs_mkdir(V, &ROOT, root, "d", 1, 0755, &d) == 0);
	set_nlink(f, 5);			/* too many */
	gino = vibefs_ic_ino(g);
	set_nlink(g, 2);			/* will be left with one */
	set_nlink(d, 7);
	CHECK(vibefs_vfs_unlink(V, &ROOT, root, "g", 1) == 0);
	CHECK(vibefs_vfs_put(V, g) == 0);
	CHECK(vibefs_vfs_put(V, f) == 0);
	CHECK(vibefs_vfs_put(V, d) == 0);
	CHECK(vibefs_vfs_put(V, root) == 0);
	(void)m;
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;

	CHECK(problems() >= 3);
	/* -n looks and touches nothing. */
	{
		int before = problems();

		/* The fsck also follows the files nothing names, so it may count differently. */
		CHECK(fsck(1, &r) == EBADMSG && r.fr_left > 0);
		CHECK(problems() == before);
	}
	CHECK(fsck(0, &r) == 0);
	CHECK(r.fr_problems >= 3 && r.fr_left == 0);
	CHECK(r.fr_nlinks_fixed >= 2 && r.fr_lost_found == 1);
	CHECK(problems() == 0);
	/* Again: nothing to do. */
	CHECK(fsck(0, &r) == 0 && r.fr_problems == 0 && !r.fr_mounted);

	/* g is in lost+found with its data. */
	CHECK(vmount(0) == 0);
	CHECK(vibefs_vfs_root(V, &root) == 0);
	CHECK(vibefs_vfs_lookup(V, &ROOT, root, "lost+found", 10, &lf) == 0);
	snprintf(name, sizeof(name), "#%llu", (unsigned long long)gino);
	CHECK(vibefs_vfs_lookup(V, &ROOT, lf, name, strlen(name), &h) == 0);
	if (h != NULL) {
		CHECK(data_is(h, 30000, 3));
		CHECK(vibefs_vfs_put(V, h) == 0);
	}
	CHECK(vibefs_vfs_put(V, lf) == 0);
	CHECK(vibefs_vfs_put(V, root) == 0);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(problems() == 0);
	timg_close(&ti);
}

/* The bitmap of a region: a block leaked, a used block marked free. */
static void
test_bitmap(uint64_t jblocks)
{
	struct vibefs_fsck_result r;
	struct vibefs_fs *fs;
	struct vibefs_region_img ri;
	const struct vibefs_fs_disk *fd;
	struct vibefs_ic *root = NULL, *f;
	uint32_t b, leak = 0, victim = 0;
	uint64_t off;
	int chk;

	new_image("fsck-bm", jblocks);
	CHECK(vmount(0) == 0);
	CHECK(vibefs_vfs_root(V, &root) == 0);
	f = mkfile(root, "f", 90000, 4);
	CHECK(vibefs_vfs_put(V, f) == 0);
	CHECK(vibefs_vfs_put(V, root) == 0);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(problems() == 0);

	CHECK(vibefs_fs_open(ti.dev, (unsigned)ti.n, &fs, msg, sizeof(msg)) ==
	    0);
	fd = &fs->fs_disks[vibefs_le32_get(&fs->fs_rmap[0].rm_dev)];
	off = fd->fd_part_off + vibefs_le64_get(&fs->fs_rmap[0].rm_pos) *
	    VIBEFS_META_SIZE;
	CHECK(vibefs_region_img_read(&ri, fd->fd_dev, off, 0, fs->fs_full,
	    &fs->fs_meta, &chk) == 0 && chk == VIBEFS_CHK_OK);
	/* The last free block, marked used; the first used past the system
	 * files (data of the file), marked free. */
	for (b = ri.ri_size; b-- > 0;)
		if (!vibefs_bitmap_test(ri.ri_bm, b)) {
			leak = b;
			break;
		}
	for (b = ri.ri_size - 1; b > 0; b--)
		if (vibefs_bitmap_test(ri.ri_bm, b) && b < leak) {
			victim = b;
			break;
		}
	CHECK(leak != 0 && victim != 0);
	vibefs_bitmap_set(ri.ri_bm, leak, 1);
	ri.ri_bm[victim / VIBEFS_BITMAP_BITS].bm_bits[(victim %
	    VIBEFS_BITMAP_BITS) / 8] &= (uint8_t)~(1u << (victim % 8));
	vibefs_region_img_finish(&ri, &fs->fs_meta,
	    vibefs_le32_get(&ri.ri_hdr->rh_free_inodes),
	    vibefs_le64_get(&ri.ri_hdr->rh_igroup_root));
	CHECK(vibefs_region_img_write(&ri, fd->fd_dev, off) == 0);
	vibefs_region_img_free(&ri);
	vibefs_fs_close(fs);

	CHECK(problems() >= 1);
	CHECK(fsck(0, &r) == 0);
	CHECK(r.fr_regions_fixed >= 1 && r.fr_left == 0);
	CHECK(problems() == 0);
	timg_close(&ti);
}

/* A transaction committed and not in place: fsck puts it there. */
static void
test_journal_pending(void)
{
	struct vibefs_fsck_result r;
	struct vibefs_fs *fs;
	struct vibefs_journal *j;
	struct vibefs_ic *root = NULL, *f;
	long k;
	int pending = 0, e;

	for (k = 0; k < 80 && !pending; k++) {
		new_image("fsck-j", 1024);
		CHECK(vmount(0) == 0);
		CHECK(vibefs_vfs_root(V, &root) == 0);
		f = mkfile(root, "f", 30000, 5);
		CHECK(vibefs_vfs_put(V, f) == 0);
		CHECK(vibefs_vfs_put(V, root) == 0);
		ti_budget = k;
		e = vibefs_vfs_sync(V);
		ti_budget = -1;
		(void)e;
		vibefs_vfs_drop(V);
		V = NULL;
		CHECK(vibefs_fs_open(ti.dev, 1, &fs, msg, sizeof(msg)) == 0);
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
	CHECK(fsck(1, &r) != 0 && r.fr_journal_pending);
	CHECK(fsck(0, &r) == 0 && r.fr_journal_pending &&
	    r.fr_journal_blocks > 0 && r.fr_left == 0);
	CHECK(problems() == 0);
	CHECK(fsck(0, &r) == 0 && r.fr_problems == 0);
	timg_close(&ti);
}

/*
 * A damaged primary label is repaired by the mount cycle: it is not one of
 * the problems that hold back the repair of the link counts, and it is not
 * reported as left.
 */
static void
test_label(void)
{
	struct vibefs_fsck_result r;
	struct vibefs_fs_disk fd;
	struct vibefs_ic *root = NULL, *f;
	uint8_t junk[VIBEFS_META_SIZE];
	uint32_t nm;

	new_image("fsck-l", 1024);
	CHECK(vmount(0) == 0);
	CHECK(vibefs_vfs_root(V, &root) == 0);
	f = mkfile(root, "f", 30000, 5);
	set_nlink(f, 3);
	CHECK(vibefs_vfs_put(V, f) == 0);
	CHECK(vibefs_vfs_put(V, root) == 0);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	CHECK(vibefs_fs_probe_dev(ti.dev[0], &fd, NULL, &nm) == 0);
	memset(junk, 0, sizeof(junk));
	CHECK(vibefs_dev_write(ti.dev[0], fd.fd_part_off +
	    VIBEFS_LABEL_PRIMARY * VIBEFS_META_SIZE, junk,
	    sizeof(junk)) == 0);
	CHECK(fsck(0, &r) == 0);
	CHECK(r.fr_problems == 2 && r.fr_structural == 0 &&
	    r.fr_nlinks_fixed == 1 && r.fr_left == 0);
	CHECK(problems() == 0);
	timg_close(&ti);
}

int
main(void)
{
	test_label();
	test_clean(128);	/* a journal as older ones had */
	test_clean(1024);
	test_namespace(128);	/* a journal as older ones had */
	test_namespace(1024);
	test_bitmap(128);	/* a journal as older ones had */
	test_bitmap(1024);
	test_journal_pending();
	return TEST_DONE("test_fsck");
}
