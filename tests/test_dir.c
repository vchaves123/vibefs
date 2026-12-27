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
 * Directories and names: the root made by the mkfs, every operation
 * with its errors, names at the limits, the inline form and the tree and
 * the changes between them, forced hash collisions, readdir with
 * cookies while the directory changes, rename in all its combinations,
 * deleted files and directories that are still open, running out of
 * space and I/O errors in the middle of an operation, damage the check
 * must find, a random model against a tree of names in memory, and
 * threads. Every state is checked with vibefs_check.
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vibefs_alloc.h"
#include "vibefs_cache.h"
#include "vibefs_check.h"
#include "vibefs_dir.h"
#include "vibefs_fsread.h"
#include "vibefs_inode.h"
#include "vibefs_inode_priv.h"
#include "vibefs_meta.h"
#include "vibefs_mount.h"
#include "vibefs_siphash.h"

#include "vibefs_test.h"
#include "vibefs_imap.h"
#include "t_ino.h"
#include "vibefs_testimg.h"

#define MS		1000000ull
#define MIB		(1ull << 20)
#define BS		4096u
#define FILE_MODE	(VIBEFS_S_IFREG | 0644)
#define DIR_MODE	(VIBEFS_S_IFDIR | 0755)
#define LNK_MODE	(VIBEFS_S_IFLNK | 0777)

static const uint8_t host[16] = { 0xa1, 0xa2, 0xa3, 0xa4, 5, 6, 7, 8,
    9, 10, 11, 12, 13, 14, 15, 16 };

static struct timg ti;
static char msg[256];

/* The hash of directory names under test (NULL: the real one). */
static uint64_t (*test_hash)(const uint8_t *, size_t);

static int
mnt_on(struct timg *t, int flags, uint64_t cache_bytes,
    struct vibefs_mount **mp)
{
	struct vibefs_mount_args a;
	int error;

	vibefs_mount_defaults(&a);
	a.ma_flags = flags;
	a.ma_cache_bytes = cache_bytes;
	a.ma_no_reserve = 1;	/* the tests below count every block */
	a.ma_writeback_ns = 3600000 * MS;
	a.ma_host_id = host;
	a.ma_host_name = "host-a";
	*mp = NULL;
	error = vibefs_mount(t->dev, (unsigned)t->n, &a, mp, msg, sizeof(msg));
	if (error != 0)
		fprintf(stderr, "mount: %s\n", msg);
	else
		(*mp)->mnt_fs->fs_dirhash_test = test_hash;
	return error;
}

static int
mnt_cache(int flags, uint64_t cache_bytes, struct vibefs_mount **mp)
{
	return mnt_on(&ti, flags, cache_bytes, mp);
}

static int
mnt(int flags, struct vibefs_mount **mp)
{
	return mnt_cache(flags, 0, mp);
}

static int quiet_report;
/* What the last check said, one problem to a line. */
static char probs[16384];

static void
report(void *arg, const char *problem)
{
	unsigned *n = arg;
	size_t l = strlen(probs), p = strlen(problem);

	if (l + p + 2 < sizeof(probs)) {
		memcpy(probs + l, problem, p);
		probs[l + p] = '\n';
		probs[l + p + 1] = '\0';
	}
	(*n)++;
	if (!quiet_report)
		fprintf(stderr, "check: %s\n", problem);
}

/* The last check said something with this in it. */
static int
said(const char *what)
{
	return strstr(probs, what) != NULL;
}

/* Problems vibefs_check finds on the disks; -1 if it cannot check. */
static int
fs_problems(void)
{
	struct vibefs_fs *fs;
	unsigned n = 0, np;
	int error;

	probs[0] = '\0';
	if (vibefs_fs_open(ti.dev, (unsigned)ti.n, &fs, msg, sizeof(msg)) != 0) {
		fprintf(stderr, "open: %s\n", msg);
		return -1;
	}
	fs->fs_dirhash_test = test_hash;
	error = vibefs_check(fs, report, &n, &np);
	vibefs_fs_close(fs);
	return error != 0 ? -1 : (int)n;
}

/* Everything written, and the blocks freed meanwhile released. */
static void
settle(struct vibefs_mount *m)
{
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
}

/* The mounted file system, written out, has no problem. */
static int
check_now(struct vibefs_mount *m)
{
	settle(m);
	return fs_problems();
}

static uint64_t
free_blocks(struct vibefs_mount *m)
{
	struct vibefs_alloc_stats st;

	vibefs_alloc_get_stats(m->mnt_alloc, &st);
	return st.as_free_blocks;
}

/* Blocks the inode map took since newfs: they are not given back. */
static uint64_t
map_blocks(struct vibefs_mount *m)
{
	return 2 * ((uint64_t)m->mnt_fs->fs_imap.im_nblocks - 1);
}

static uint64_t
free_inodes(struct vibefs_mount *m)
{
	struct vibefs_alloc_stats st;

	vibefs_alloc_get_stats(m->mnt_alloc, &st);
	return st.as_free_inodes;
}

/* The inode as it is on the disk, after the mount wrote everything. */
static int
disk_inode(vibefs_ino_t ino, struct vibefs_inode *di)
{
	struct vibefs_fs *fs;
	int chk = -1;

	if (vibefs_fs_open(ti.dev, (unsigned)ti.n, &fs, msg, sizeof(msg)) != 0)
		return -1;
	if (vibefs_fs_read_inode(fs, ino, di, &chk) != 0)
		chk = -1;
	vibefs_fs_close(fs);
	return chk;
}

/* Rewrites an inode on the disk (not mounted), sealed. */
static void
patch_inode(vibefs_ino_t ino, void (*fn)(struct vibefs_inode *, void *),
    void *arg)
{
	struct vibefs_fs *fs;
	uint8_t *blk = malloc(BS);
	struct vibefs_inode *di;
	vibefs_baddr_t a;

	CHECK(vibefs_fs_open(ti.dev, (unsigned)ti.n, &fs, msg,
	    sizeof(msg)) == 0 && blk != NULL);
	a = t_ino_addr(fs, ino);
	CHECK(vibefs_fs_read(fs, a, blk) == 0);
	di = (struct vibefs_inode *)(void *)(blk + VIBEFS_INO_SLOT(ino) *
	    VIBEFS_INODE_SIZE);
	fn(di, arg);
	vibefs_inode_seal(di, fs->fs_seed);
	CHECK(vibefs_fs_write(fs, a, blk) == 0);
	CHECK(vibefs_fs_flush(fs) == 0);
	free(blk);
	vibefs_fs_close(fs);
}

/*
 * Short names for what the tests do.
 */

static struct vibefs_ic *
root_of(struct vibefs_mount *m)
{
	struct vibefs_ic *ic = NULL;

	CHECK(vibefs_dir_root(m->mnt_ictx, 0, &ic) == 0 && ic != NULL);
	return ic;
}

static int
mk_ex(struct vibefs_ic *dir, const char *name, size_t len, uint16_t mode,
    struct vibefs_ic **icp)
{
	struct vibefs_icreate cr;
	struct vibefs_ic *ic = NULL;
	int error;

	memset(&cr, 0, sizeof(cr));
	cr.cr_mode = mode;
	cr.cr_uid = 1000;
	cr.cr_gid = 100;
	if ((mode & VIBEFS_S_IFMT) == VIBEFS_S_IFCHR ||
	    (mode & VIBEFS_S_IFMT) == VIBEFS_S_IFBLK) {
		cr.cr_rdev_major = 7;
		cr.cr_rdev_minor = 9;
	}
	error = vibefs_dir_create(dir, name, len, &cr, &ic);
	if (error == 0) {
		CHECK(ic != NULL);
		if (icp != NULL)
			*icp = ic;
		else if (ic != NULL)
			CHECK(vibefs_ic_put(ic) == 0);
	} else
		CHECK(ic == NULL);
	return error;
}

static int
mk(struct vibefs_ic *dir, const char *name, uint16_t mode)
{
	return mk_ex(dir, name, strlen(name), mode, NULL);
}

static int
lk(struct vibefs_ic *dir, const char *name, struct vibefs_ic **icp)
{
	struct vibefs_ic *ic = NULL;
	int error = vibefs_dir_lookup(dir, name, strlen(name), &ic);

	if (error == 0) {
		CHECK(ic != NULL);
		if (icp != NULL)
			*icp = ic;
		else if (ic != NULL)
			CHECK(vibefs_ic_put(ic) == 0);
	} else
		CHECK(ic == NULL);
	return error;
}

static int
rm(struct vibefs_ic *dir, const char *name)
{
	return vibefs_dir_unlink(dir, name, strlen(name));
}

static int
rmd(struct vibefs_ic *dir, const char *name)
{
	return vibefs_dir_rmdir(dir, name, strlen(name));
}

static int
mv(struct vibefs_ic *od, const char *on, struct vibefs_ic *nd, const char *nn)
{
	return vibefs_dir_rename(od, on, strlen(on), nd, nn, strlen(nn));
}

static int
ln(struct vibefs_ic *dir, const char *name, struct vibefs_ic *t)
{
	return vibefs_dir_link(dir, name, strlen(name), t);
}

/* A directory, made and returned. */
static struct vibefs_ic *
mkd(struct vibefs_ic *dir, const char *name)
{
	struct vibefs_ic *ic = NULL;

	CHECK(mk_ex(dir, name, strlen(name), DIR_MODE, &ic) == 0);
	return ic;
}

static void
put(struct vibefs_ic *ic)
{
	if (ic != NULL)
		CHECK(vibefs_ic_put(ic) == 0);
}

static struct vibefs_iattr
attr(struct vibefs_ic *ic)
{
	struct vibefs_iattr a;

	vibefs_ic_getattr(ic, &a);
	return a;
}

static vibefs_ino_t
ino_of(struct vibefs_ic *dir, const char *name)
{
	struct vibefs_ic *ic = NULL;
	vibefs_ino_t ino = 0;

	if (lk(dir, name, &ic) == 0 && ic != NULL) {
		ino = vibefs_ic_ino(ic);
		put(ic);
	}
	return ino;
}

/* The name is there and is the inode given. */
static int
names(struct vibefs_ic *dir, const char *name, vibefs_ino_t ino)
{
	return ino != 0 && ino_of(dir, name) == ino;
}

/*
 * readdir into an array.
 */

struct lent {
	char		name[VIBEFS_NAME_MAX + 1];
	uint64_t	cookie;
	vibefs_ino_t	ino;
	unsigned	type;
};

struct lst {
	struct lent	*e;
	unsigned	n, cap;
	unsigned	limit;		/* entries per call, 0 = all */
	unsigned	taken;
	int		bad;
};

static int
lst_fn(void *arg, const struct vibefs_dirent_info *di)
{
	struct lst *l = arg;
	struct lent *e;

	if (l->limit != 0 && l->taken == l->limit)
		return 1;
	if (l->n == l->cap) {
		l->cap = l->cap == 0 ? 64 : l->cap * 2;
		l->e = realloc(l->e, l->cap * sizeof(*l->e));
		if (l->e == NULL)
			exit(1);
	}
	e = &l->e[l->n++];
	if (di->de_namelen > VIBEFS_NAME_MAX)
		l->bad++;
	memcpy(e->name, di->de_name, di->de_namelen);
	e->name[di->de_namelen] = '\0';
	e->cookie = di->de_cookie;
	e->ino = di->de_ino;
	e->type = di->de_type;
	l->taken++;
	return 0;
}

/* Reads the whole directory, step entries per call (0: all in one). */
static int
list_dir(struct vibefs_ic *dir, unsigned step, struct lst *l)
{
	uint64_t cookie = 0;
	int eof = 0, error = 0, calls = 0;

	memset(l, 0, sizeof(*l));
	l->limit = step;
	while (!eof && error == 0) {
		l->taken = 0;
		error = vibefs_dir_read(dir, cookie, lst_fn, l, &eof);
		if (error == 0 && l->n > 0)
			cookie = l->e[l->n - 1].cookie;
		if (++calls > 1000000) {
			CHECK(0);
			break;
		}
	}
	return error;
}

static void
lst_free(struct lst *l)
{
	free(l->e);
	memset(l, 0, sizeof(*l));
}

static const struct lent *
lst_find(const struct lst *l, const char *name)
{
	unsigned i;

	for (i = 0; i < l->n; i++)
		if (strcmp(l->e[i].name, name) == 0)
			return &l->e[i];
	return NULL;
}

/* The cookies go up and the names are all different. */
static int
lst_sane(const struct lst *l)
{
	unsigned i, j;

	if (l->bad != 0)
		return 0;
	for (i = 1; i < l->n; i++)
		if (l->e[i].cookie <= l->e[i - 1].cookie)
			return 0;
	if (l->n > 400)
		return 1;
	for (i = 0; i < l->n; i++)
		for (j = i + 1; j < l->n; j++)
			if (strcmp(l->e[i].name, l->e[j].name) == 0)
				return 0;
	return 1;
}

/* The entries of a directory are exactly these names (plus . and ..). */
static int
dir_has_only(struct vibefs_ic *dir, unsigned n, const char *const *want)
{
	struct lst l;
	unsigned i;
	int ok = 1;

	if (list_dir(dir, 0, &l) != 0)
		return 0;
	if (l.n != n + 2 || !lst_sane(&l) || strcmp(l.e[0].name, ".") != 0 ||
	    strcmp(l.e[1].name, "..") != 0)
		ok = 0;
	for (i = 0; ok && i < n; i++)
		if (lst_find(&l, want[i]) == NULL)
			ok = 0;
	lst_free(&l);
	return ok;
}

static unsigned
fmt_of(struct vibefs_ic *ic)
{
	return attr(ic).ia_format;
}

/*
 * The root the mkfs made.
 */

static void
test_root(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *root, *r2, *f, *d, *p;
	struct vibefs_iattr a;
	struct lst l;
	struct vibefs_iattr before;

	timg_make(&ti, "dir-root", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	root = root_of(m);
	a = attr(root);
	CHECK((a.ia_mode & VIBEFS_S_IFMT) == VIBEFS_S_IFDIR);
	CHECK(a.ia_nlink == 2 && a.ia_parent == a.ia_ino);
	CHECK(a.ia_format == VIBEFS_IFMT_DIRINLINE && a.ia_blocks == 0);
	CHECK(vibefs_dir_root(m->mnt_ictx, 1, &r2) == ENOENT && r2 == NULL);
	/* The scratch of the lookup comes from the heap: ENOMEM, no root. */
	vibefs_user_alloc_fail_after = 0;
	CHECK(vibefs_dir_root(m->mnt_ictx, 0, &r2) == ENOMEM && r2 == NULL);
	CHECK(vibefs_user_alloc_fail_after == -1);
	vibefs_user_alloc_fail_after = -1;
	/* Empty: only . and .. */
	CHECK(list_dir(root, 0, &l) == 0);
	CHECK(l.n == 2 && strcmp(l.e[0].name, ".") == 0 &&
	    strcmp(l.e[1].name, "..") == 0);
	CHECK(l.e[0].ino == a.ia_ino && l.e[1].ino == a.ia_ino);
	CHECK(l.e[0].cookie == 1 && l.e[1].cookie == 2);
	CHECK(l.e[0].type == VIBEFS_DT_DIR && l.e[1].type == VIBEFS_DT_DIR);
	lst_free(&l);
	CHECK(lk(root, "x", NULL) == ENOENT);
	CHECK(lk(root, ".", &r2) == 0 && r2 == root);
	put(r2);
	CHECK(lk(root, "..", &r2) == 0 && r2 == root);
	put(r2);
	CHECK(check_now(m) == 0);

	/* A file, a directory in it, and the numbers that follow. */
	before = attr(root);
	ti_sleep_ms(3);
	CHECK(mk_ex(root, "f", 1, FILE_MODE, &f) == 0);
	CHECK(mk_ex(root, "d", 1, DIR_MODE, &d) == 0);
	a = attr(root);
	CHECK(a.ia_nlink == 3);
	CHECK(a.ia_mtime.ts_sec * 1000000000ll + a.ia_mtime.ts_nsec >
	    before.ia_mtime.ts_sec * 1000000000ll + before.ia_mtime.ts_nsec);
	CHECK(a.ia_ctime.ts_sec * 1000000000ll + a.ia_ctime.ts_nsec >
	    before.ia_ctime.ts_sec * 1000000000ll + before.ia_ctime.ts_nsec);
	a = attr(f);
	CHECK(a.ia_nlink == 1 && a.ia_parent == vibefs_ic_ino(root) &&
	    a.ia_uid == 1000 && a.ia_gid == 100 &&
	    (a.ia_mode & VIBEFS_S_IFMT) == VIBEFS_S_IFREG &&
	    (a.ia_mode & 07777) == 0644 && a.ia_size == 0);
	a = attr(d);
	CHECK(a.ia_nlink == 2 && a.ia_parent == vibefs_ic_ino(root) &&
	    a.ia_format == VIBEFS_IFMT_DIRINLINE);
	/* In a listing too: .. is the parent, . the directory. */
	CHECK(list_dir(d, 0, &l) == 0 && l.n == 2 && l.e[0].ino == vibefs_ic_ino(d) &&
	    l.e[1].ino == vibefs_ic_ino(root) && l.e[1].ino != l.e[0].ino);
	lst_free(&l);
	/* .. of the subdirectory is the root. */
	CHECK(lk(d, "..", &p) == 0 && p == root);
	put(p);
	CHECK(lk(d, ".", &p) == 0 && p == d);
	put(p);
	CHECK(lk(root, "f", &p) == 0 && p == f);
	put(p);
	CHECK(lk(root, "d", &p) == 0 && p == d);
	put(p);
	CHECK(list_dir(root, 0, &l) == 0 && l.n == 4 && lst_sane(&l));
	CHECK(lst_find(&l, "f") != NULL &&
	    lst_find(&l, "f")->type == VIBEFS_DT_REG &&
	    lst_find(&l, "f")->ino == vibefs_ic_ino(f));
	CHECK(lst_find(&l, "d") != NULL &&
	    lst_find(&l, "d")->type == VIBEFS_DT_DIR);
	lst_free(&l);
	/* A file is not a directory. */
	CHECK(lk(f, "x", NULL) == ENOTDIR);
	CHECK(mk(f, "x", FILE_MODE) == ENOTDIR);
	CHECK(rm(f, "x") == ENOTDIR);
	CHECK(rmd(f, "x") == ENOTDIR);
	CHECK(mv(f, "x", root, "y") == ENOTDIR);
	CHECK(mv(root, "f", f, "y") == ENOTDIR);
	{
		int eof;

		memset(&l, 0, sizeof(l));
		CHECK(vibefs_dir_read(f, 0, lst_fn, &l, &eof) == ENOTDIR);
		lst_free(&l);
	}
	put(f);
	put(d);
	CHECK(check_now(m) == 0);
	put(root);

	/* It all survives a remount. */
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	CHECK(mnt(0, &m) == 0);
	if (m != NULL) {
		root = root_of(m);
		CHECK(lk(root, "f", NULL) == 0 && lk(root, "d", NULL) == 0);
		CHECK(attr(root).ia_nlink == 3);
		put(root);
		CHECK(vibefs_unmount(m) == 0);
	}
	timg_close(&ti);
}

/*
 * Names: the limits, what is refused, bytes that are not ASCII.
 */

static void
test_names(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *root, *ic, *d;
	char big[300];
	char nm[3];
	size_t i;

	timg_make(&ti, "dir-names", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	root = root_of(m);
	memset(big, 'a', sizeof(big));
	/* 255 bytes is the longest; 256 is not. */
	CHECK(mk_ex(root, big, 255, FILE_MODE, &ic) == 0);
	CHECK(vibefs_dir_lookup(root, big, 255, &d) == 0 && d == ic);
	put(d);
	put(ic);
	CHECK(mk_ex(root, big, 256, FILE_MODE, NULL) == ENAMETOOLONG);
	CHECK(mk_ex(root, big, 300, DIR_MODE, NULL) == ENAMETOOLONG);
	CHECK(vibefs_dir_lookup(root, big, 256, &d) == ENAMETOOLONG);
	CHECK(vibefs_dir_unlink(root, big, 256) == ENAMETOOLONG);
	CHECK(vibefs_dir_rmdir(root, big, 256) == ENAMETOOLONG);
	CHECK(vibefs_dir_rename(root, big, 256, root, "x", 1) ==
	    ENAMETOOLONG);
	CHECK(vibefs_dir_rename(root, "x", 1, root, big, 256) ==
	    ENAMETOOLONG);
	/* The longest name differs from its neighbours in the last byte. */
	big[254] = 'b';
	CHECK(lk(root, "x", NULL) == ENOENT);
	CHECK(vibefs_dir_lookup(root, big, 255, &d) == ENOENT);
	big[254] = 'a';
	/* Empty, with a slash or a NUL. */
	CHECK(mk_ex(root, "", 0, FILE_MODE, NULL) == EINVAL);
	CHECK(mk_ex(root, "a/b", 3, FILE_MODE, NULL) == EINVAL);
	CHECK(mk_ex(root, "/", 1, FILE_MODE, NULL) == EINVAL);
	CHECK(mk_ex(root, "a\0b", 3, FILE_MODE, NULL) == EINVAL);
	CHECK(vibefs_dir_lookup(root, "", 0, &d) == EINVAL);
	CHECK(vibefs_dir_lookup(root, "a/b", 3, &d) == EINVAL);
	CHECK(vibefs_dir_unlink(root, "a/b", 3) == EINVAL);
	CHECK(vibefs_dir_unlink(root, "", 0) == EINVAL);
	/* . and .. cannot be made, removed or moved. */
	CHECK(mk(root, ".", FILE_MODE) == EEXIST);
	CHECK(mk(root, "..", DIR_MODE) == EEXIST);
	CHECK(rm(root, ".") == EISDIR && rm(root, "..") == EISDIR);
	CHECK(rmd(root, ".") == EINVAL && rmd(root, "..") == ENOTEMPTY);
	CHECK(mv(root, ".", root, "z") == EINVAL);
	CHECK(mv(root, "..", root, "z") == EINVAL);
	CHECK(mk(root, "q", FILE_MODE) == 0);
	CHECK(mv(root, "q", root, ".") == EINVAL);
	CHECK(mv(root, "q", root, "..") == EINVAL);
	/* Names that look alike. */
	CHECK(mk(root, "...", FILE_MODE) == 0);
	CHECK(mk(root, ".a", FILE_MODE) == 0);
	CHECK(mk(root, "a.", FILE_MODE) == 0);
	CHECK(mk(root, "A", FILE_MODE) == 0 && mk(root, "a", FILE_MODE) == 0);
	CHECK(mk(root, "A", FILE_MODE) == EEXIST);
	/* Bytes above 127, and every byte but 0 and '/'. */
	CHECK(mk(root, "\xc3\xa9", FILE_MODE) == 0);
	CHECK(mk(root, "\xff\xfe", FILE_MODE) == 0);
	CHECK(lk(root, "\xc3\xa9", NULL) == 0 && lk(root, "\xff\xfe", NULL) == 0);
	for (i = 1; i < 256; i++) {
		if (i == '/' || i == '.')
			continue;
		nm[0] = 'b';
		nm[1] = (char)i;
		nm[2] = 0;
		CHECK(mk_ex(root, nm, 2, FILE_MODE, NULL) == 0);
	}
	for (i = 1; i < 256; i++) {
		if (i == '/' || i == '.')
			continue;
		nm[0] = 'b';
		nm[1] = (char)i;
		CHECK(vibefs_dir_lookup(root, nm, 2, &ic) == 0);
		put(ic);
	}
	CHECK(fmt_of(root) == VIBEFS_IFMT_DIRTREE);
	CHECK(check_now(m) == 0);
	put(root);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

/*
 * The kinds of file, and links.
 */

static void
test_types(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *root, *ic;
	struct vibefs_icreate cr;
	struct lst l;
	struct vibefs_iattr a;
	char tgt[VIBEFS_SYMLINK_MAX + 8], back[VIBEFS_SYMLINK_MAX + 8];
	size_t done, n, k;
	static const uint16_t kinds[] = { VIBEFS_S_IFREG, VIBEFS_S_IFCHR,
	    VIBEFS_S_IFBLK, VIBEFS_S_IFIFO, VIBEFS_S_IFSOCK };
	static const char *const kn[] = { "reg", "chr", "blk", "fifo", "sock" };
	static const unsigned dt[] = { VIBEFS_DT_REG, VIBEFS_DT_CHR,
	    VIBEFS_DT_BLK, VIBEFS_DT_FIFO, VIBEFS_DT_SOCK };

	timg_make(&ti, "dir-types", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	root = root_of(m);
	for (k = 0; k < 5; k++) {
		CHECK(mk_ex(root, kn[k], strlen(kn[k]),
		    (uint16_t)(kinds[k] | 0600), &ic) == 0);
		a = attr(ic);
		CHECK((a.ia_mode & VIBEFS_S_IFMT) == kinds[k]);
		if (kinds[k] == VIBEFS_S_IFCHR || kinds[k] == VIBEFS_S_IFBLK)
			CHECK(a.ia_rdev_major == 7 && a.ia_rdev_minor == 9);
		put(ic);
	}
	CHECK(list_dir(root, 0, &l) == 0 && l.n == 7);
	for (k = 0; k < 5; k++)
		CHECK(lst_find(&l, kn[k]) != NULL &&
		    lst_find(&l, kn[k])->type == dt[k]);
	lst_free(&l);
	/* Not a type. */
	memset(&cr, 0, sizeof(cr));
	cr.cr_mode = 0100;
	CHECK(vibefs_dir_create(root, "bad", 3, &cr, &ic) == EINVAL);
	CHECK(lk(root, "bad", NULL) == ENOENT);
	cr.cr_mode = VIBEFS_S_IFREG | 0644;
	cr.cr_rdev_major = 1;
	CHECK(vibefs_dir_create(root, "bad", 3, &cr, &ic) == EINVAL);
	CHECK(lk(root, "bad", NULL) == ENOENT);
	cr.cr_rdev_major = 0;
	cr.cr_flags = 0x80000000u;
	CHECK(vibefs_dir_create(root, "bad", 3, &cr, &ic) == EINVAL);
	CHECK(lk(root, "bad", NULL) == ENOENT);
	/* A link has to be made with its target. */
	cr.cr_flags = 0;
	cr.cr_mode = LNK_MODE;
	CHECK(vibefs_dir_create(root, "ln", 2, &cr, &ic) == EINVAL);
	CHECK(vibefs_dir_symlink(root, "ln", 2, "", 0, &cr, &ic) == EINVAL);
	cr.cr_mode = FILE_MODE;
	CHECK(vibefs_dir_symlink(root, "ln", 2, "x", 1, &cr, &ic) == EINVAL);
	CHECK(lk(root, "ln", NULL) == ENOENT);
	/* Targets from 1 byte to the longest, around the inline limit. */
	cr.cr_mode = LNK_MODE;
	memset(tgt, 0, sizeof(tgt));
	for (n = 0; n < sizeof(tgt); n++)
		tgt[n] = (char)('a' + n % 26);
	{
		static const size_t sizes[] = { 1, 2, 319, 320, 321, 1000,
		    4095 };

		for (k = 0; k < sizeof(sizes) / sizeof(sizes[0]); k++) {
			char nm[16];

			snprintf(nm, sizeof(nm), "l%zu", sizes[k]);
			CHECK(vibefs_dir_symlink(root, nm, strlen(nm), tgt,
			    sizes[k], &cr, &ic) == 0);
			a = attr(ic);
			CHECK((a.ia_mode & VIBEFS_S_IFMT) == VIBEFS_S_IFLNK &&
			    a.ia_size == sizes[k] && a.ia_nlink == 1);
			CHECK(a.ia_format == (sizes[k] <= 320 ?
			    VIBEFS_IFMT_INLINE : VIBEFS_IFMT_EXTENTS));
			memset(back, 0, sizeof(back));
			CHECK(vibefs_ic_read(ic, 0, back, sizeof(back), &done) ==
			    0 && done == sizes[k] &&
			    memcmp(back, tgt, sizes[k]) == 0);
			put(ic);
		}
	}
	CHECK(vibefs_dir_symlink(root, "toolong", 7, tgt,
	    VIBEFS_SYMLINK_MAX + 1, &cr, &ic) == ENAMETOOLONG);
	CHECK(lk(root, "toolong", NULL) == ENOENT);
	CHECK(check_now(m) == 0);
	/* A long link frees its data with the name. */
	{
		uint64_t before = free_blocks(m);

		CHECK(rm(root, "l4095") == 0 && rm(root, "l1000") == 0);
		settle(m);
		CHECK(free_blocks(m) == before + 2);
	}
	CHECK(check_now(m) == 0);
	/* A name that exists is not made again, whatever the type. */
	CHECK(mk(root, "reg", DIR_MODE) == EEXIST);
	CHECK(vibefs_dir_symlink(root, "reg", 3, "x", 1, &cr, &ic) == EEXIST);
	CHECK(check_now(m) == 0);
	put(root);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

/*
 * Inline to tree and back, and big directories.
 */

static void
ename(char *buf, unsigned i)
{
	snprintf(buf, 16, "e%05u", i);
}

static void
test_tree(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *root, *ic;
	struct lst l;
	struct vibefs_iattr a;
	char nm[16];
	uint64_t free0;
	unsigned i, n, big = 20000;

	timg_make(&ti, "dir-tree", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	root = root_of(m);
	settle(m);
	free0 = free_blocks(m);
	/* 24 bytes each: 13 fit in the 312 of the inode, the 14th does not. */
	for (i = 0; i < 13; i++) {
		ename(nm, i);
		CHECK(mk(root, nm, FILE_MODE) == 0);
		CHECK(fmt_of(root) == VIBEFS_IFMT_DIRINLINE);
	}
	CHECK(attr(root).ia_blocks == 0);
	ename(nm, 13);
	CHECK(mk(root, nm, FILE_MODE) == 0);
	a = attr(root);
	CHECK(a.ia_format == VIBEFS_IFMT_DIRTREE && a.ia_blocks == 1);
	CHECK(check_now(m) == 0);
	/* Down again: stays a tree until 6 entries (144 bytes) are left. */
	for (i = 13; i >= 6; i--) {
		ename(nm, i);
		CHECK(rm(root, nm) == 0);
		CHECK(fmt_of(root) == (i > 6 ? VIBEFS_IFMT_DIRTREE :
		    VIBEFS_IFMT_DIRINLINE));
	}
	/* Seven entries (168 bytes) are too many to go back; six are not. */
	CHECK(attr(root).ia_blocks == 0);
	CHECK(list_dir(root, 0, &l) == 0 && l.n == 8);
	lst_free(&l);
	CHECK(check_now(m) == 0);
	/* Empty: a tree of one leaf that loses its last entry is inline. */
	for (i = 0; i < 14; i++) {
		ename(nm, i);
		(void)mk(root, nm, FILE_MODE);
	}
	CHECK(fmt_of(root) == VIBEFS_IFMT_DIRTREE);
	for (i = 0; i < 14; i++) {
		ename(nm, i);
		CHECK(rm(root, nm) == 0);
	}
	CHECK(fmt_of(root) == VIBEFS_IFMT_DIRINLINE && attr(root).ia_blocks == 0);
	CHECK(list_dir(root, 0, &l) == 0 && l.n == 2);
	lst_free(&l);
	CHECK(check_now(m) == 0);
	CHECK(free_blocks(m) == free0);

	/* A big one: three levels. */
	for (i = 0; i < big; i++) {
		ename(nm, i);
		CHECK(mk(root, nm, FILE_MODE) == 0);
		if (i % 5000 == 4999)
			CHECK(attr(root).ia_blocks > 1);
		/* No gate here: a sync before the journal is full. */
		if (i % 1000 == 999)
			CHECK(vibefs_mount_sync(m) == 0);
	}
	a = attr(root);
	CHECK(a.ia_format == VIBEFS_IFMT_DIRTREE && a.ia_nlink == 2);
	CHECK(a.ia_blocks > 100);
	CHECK(list_dir(root, 0, &l) == 0 && l.n == big + 2 && lst_sane(&l));
	n = 0;
	for (i = 0; i < l.n; i++)
		if (l.e[i].name[0] == 'e')
			n++;
	CHECK(n == big);
	lst_free(&l);
	/* Every name is found, one that is not there is not. */
	for (i = 0; i < big; i += 7) {
		ename(nm, i);
		CHECK(lk(root, nm, NULL) == 0);
	}
	ename(nm, big);
	CHECK(lk(root, nm, NULL) == ENOENT);
	CHECK(check_now(m) == 0);
	put(root);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	root = root_of(m);
	CHECK(list_dir(root, 100, &l) == 0 && l.n == big + 2 && lst_sane(&l));
	lst_free(&l);
	/* Remove in an order that differs from the one made. */
	for (i = 0; i < big; i++) {
		ename(nm, (i * 7919u) % big);
		CHECK(rm(root, nm) == 0);
		if (i % 500 == 499)
			CHECK(vibefs_mount_sync(m) == 0);
		if (i == big / 2) {
			CHECK(attr(root).ia_blocks > 1);
			CHECK(check_now(m) == 0);
		}
	}
	a = attr(root);
	CHECK(a.ia_format == VIBEFS_IFMT_DIRINLINE && a.ia_blocks == 0);
	CHECK(check_now(m) == 0);
	CHECK(free_blocks(m) + map_blocks(m) == free0);
	/* Two names of 255 bytes do not fit inline; one does. */
	{
		char big1[255], big2[255];

		memset(big1, 'x', sizeof(big1));
		memset(big2, 'y', sizeof(big2));
		CHECK(mk_ex(root, big1, 255, FILE_MODE, NULL) == 0);
		CHECK(fmt_of(root) == VIBEFS_IFMT_DIRINLINE);
		CHECK(mk_ex(root, big2, 255, FILE_MODE, NULL) == 0);
		CHECK(fmt_of(root) == VIBEFS_IFMT_DIRTREE);
		CHECK(vibefs_dir_unlink(root, big1, 255) == 0);
		CHECK(fmt_of(root) == VIBEFS_IFMT_DIRTREE);	/* 273 > 160 */
		CHECK(vibefs_dir_unlink(root, big2, 255) == 0);
		CHECK(fmt_of(root) == VIBEFS_IFMT_DIRINLINE);
	}
	/* The same through a subdirectory, which has a parent to keep. */
	ic = mkd(root, "sub");
	for (i = 0; i < 300; i++) {
		ename(nm, i);
		CHECK(mk(ic, nm, i % 3 == 0 ? DIR_MODE : FILE_MODE) == 0);
	}
	CHECK(attr(ic).ia_nlink == 2 + 100 && attr(ic).ia_parent ==
	    vibefs_ic_ino(root));
	CHECK(check_now(m) == 0);
	for (i = 0; i < 300; i++) {
		ename(nm, i);
		CHECK((i % 3 == 0 ? rmd(ic, nm) : rm(ic, nm)) == 0);
	}
	CHECK(attr(ic).ia_nlink == 2 && attr(ic).ia_blocks == 0);
	put(ic);
	CHECK(rmd(root, "sub") == 0);
	CHECK(attr(root).ia_nlink == 2);
	CHECK(check_now(m) == 0);
	CHECK(free_blocks(m) + map_blocks(m) == free0);
	put(root);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

/*
 * Names with the same hash.
 */

static uint64_t
hash_len(const uint8_t *name, size_t len)
{
	(void)name;
	return (uint64_t)len << 20;
}

static uint64_t
hash_zero(const uint8_t *name, size_t len)
{
	(void)name;
	(void)len;
	return 0;
}

static uint64_t
hash_max(const uint8_t *name, size_t len)
{
	(void)name;
	(void)len;
	return UINT64_MAX;
}

/* Two groups: names that start with 'a' or not. */
static uint64_t
hash_two(const uint8_t *name, size_t len)
{
	(void)len;
	return name[0] == 'a' ? (5ull << 30) : (6ull << 30);
}

static void
collide_run(uint64_t (*fn)(const uint8_t *, size_t), unsigned n)
{
	struct vibefs_mount *m;
	struct vibefs_ic *root, *ic, *sub;
	struct lst l;
	char nm[16];
	unsigned i, k;
	uint64_t cookie[600];
	const struct lent *e;

	test_hash = fn;
	timg_make(&ti, "dir-collide", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL || n > 600) {
		timg_close(&ti);
		test_hash = NULL;
		return;
	}
	root = root_of(m);
	for (i = 0; i < n; i++) {
		snprintf(nm, sizeof(nm), "a%05u", i);	/* same length */
		CHECK(mk(root, nm, i % 4 == 3 ? DIR_MODE : FILE_MODE) == 0);
		/* Present at once, and the one before it still is. */
		CHECK(lk(root, nm, NULL) == 0);
	}
	snprintf(nm, sizeof(nm), "a%05u", n);
	CHECK(lk(root, nm, NULL) == ENOENT);
	CHECK(mk(root, "a00000", FILE_MODE) == EEXIST);
	CHECK(list_dir(root, 0, &l) == 0 && l.n == n + 2 && lst_sane(&l));
	/* Same hash: the sequence orders them as they were made. */
	for (i = 0; i < n; i++) {
		snprintf(nm, sizeof(nm), "a%05u", i);
		e = lst_find(&l, nm);
		CHECK(e != NULL);
		if (e != NULL) {
			cookie[i] = e->cookie;
			if (fn == hash_len || fn == hash_zero || fn == hash_max)
				CHECK(e->cookie % 65536 == i);
		}
	}
	lst_free(&l);
	CHECK(check_now(m) == 0);
	/* Remove every third: the rest stays found, the others do not. */
	for (i = 0; i < n; i += 3) {
		snprintf(nm, sizeof(nm), "a%05u", i);
		CHECK((i % 4 == 3 ? rmd(root, nm) : rm(root, nm)) == 0);
	}
	for (i = 0; i < n; i++) {
		snprintf(nm, sizeof(nm), "a%05u", i);
		CHECK(lk(root, nm, NULL) == (i % 3 == 0 ? ENOENT : 0));
	}
	CHECK(check_now(m) == 0);
	/* New names take the lowest sequences that are free. */
	if (fn == hash_len || fn == hash_zero || fn == hash_max) {
		for (k = 0; k < 3 && k * 3 < n; k++) {
			snprintf(nm, sizeof(nm), "b%05u", k);
			CHECK(mk_ex(root, nm, 6, FILE_MODE, &ic) == 0);
			put(ic);
		}
		CHECK(list_dir(root, 0, &l) == 0 && lst_sane(&l));
		for (k = 0; k < 3 && k * 3 < n; k++) {
			snprintf(nm, sizeof(nm), "b%05u", k);
			e = lst_find(&l, nm);
			CHECK(e != NULL && e->cookie == cookie[k * 3]);
		}
		lst_free(&l);
	}
	/* Moving a name inside the group and out of it. */
	CHECK(mv(root, "a00001", root, "a99999") == 0);
	CHECK(lk(root, "a00001", NULL) == ENOENT &&
	    lk(root, "a99999", NULL) == 0);
	CHECK(mv(root, "a99999", root, "a00002") == 0);	/* replaces */
	CHECK(lk(root, "a99999", NULL) == ENOENT &&
	    lk(root, "a00002", NULL) == 0);
	CHECK(mv(root, "a00002", root, "short") == 0);
	CHECK(lk(root, "short", NULL) == 0 && lk(root, "a00002", NULL) ==
	    ENOENT);
	sub = mkd(root, "dirx");
	CHECK(mv(root, "a00005", sub, "a00005") == 0);
	CHECK(lk(sub, "a00005", NULL) == 0 && lk(root, "a00005", NULL) ==
	    ENOENT);
	put(sub);
	CHECK(check_now(m) == 0);
	/* A name that is a prefix of another, in the same group. */
	CHECK(mk(root, "a0000", FILE_MODE) == 0);
	CHECK(mk(root, "a000000", FILE_MODE) == 0);
	CHECK(lk(root, "a0000", NULL) == 0 && lk(root, "a000000", NULL) == 0);
	CHECK(rm(root, "a0000") == 0 && lk(root, "a000000", NULL) == 0);
	/* Remount, then take everything out. */
	put(root);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		test_hash = NULL;
		return;
	}
	root = root_of(m);
	{
		struct vibefs_ic *dx;

		if (lk(root, "dirx", &dx) == 0) {
			CHECK(rm(dx, "a00005") == 0);
			put(dx);
		}
	}
	CHECK(list_dir(root, 7, &l) == 0 && lst_sane(&l));
	for (i = 0; i < l.n; i++) {
		if (strcmp(l.e[i].name, ".") == 0 ||
		    strcmp(l.e[i].name, "..") == 0)
			continue;
		CHECK((l.e[i].type == VIBEFS_DT_DIR ? rmd(root, l.e[i].name) :
		    rm(root, l.e[i].name)) == 0);
	}
	lst_free(&l);
	CHECK(check_now(m) == 0);
	put(root);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
	test_hash = NULL;
}

static void
test_collide(void)
{
	/* Few (inline), many (tree). */
	collide_run(hash_len, 9);
	collide_run(hash_len, 400);
	collide_run(hash_zero, 120);
	collide_run(hash_max, 120);
	collide_run(hash_two, 150);
}

/* The sequence of a hash runs out. */
static void
test_seqfull(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *root, *ic;
	char nm[16];
	unsigned i;

	test_hash = hash_zero;
	timg_make(&ti, "dir-seq", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		test_hash = NULL;
		return;
	}
	m->mnt_fs->fs_dirseq_max_test = 4;
	root = root_of(m);
	for (i = 0; i < 5; i++) {
		snprintf(nm, sizeof(nm), "n%u", i);
		CHECK(mk(root, nm, FILE_MODE) == 0);
	}
	{
		uint64_t f0 = free_inodes(m);

		CHECK(mk(root, "n5", FILE_MODE) == ENOSPC);
		CHECK(mk(root, "n6", DIR_MODE) == ENOSPC);
		CHECK(attr(root).ia_nlink == 2);
		CHECK(free_inodes(m) == f0);
	}
	/* A free sequence is reused, and that is the only way in. */
	CHECK(rm(root, "n2") == 0);
	CHECK(mk(root, "n5", FILE_MODE) == 0);
	CHECK(mk(root, "n6", FILE_MODE) == ENOSPC);
	CHECK(lk(root, "n5", &ic) == 0);
	put(ic);
	CHECK(check_now(m) == 0);
	put(root);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
	test_hash = NULL;
}

/*
 * readdir: cookies, resuming, changes during the walk.
 */

struct stopper {
	unsigned	calls;
};

static int
stop_now(void *arg, const struct vibefs_dirent_info *di)
{
	struct stopper *s = arg;

	(void)di;
	s->calls++;
	return 1;
}

static void
readdir_dir(struct vibefs_ic *dir, unsigned n)
{
	struct lst all, part;
	struct stopper st;
	char nm[16];
	unsigned i, step;
	int eof;

	for (i = 0; i < n; i++) {
		snprintf(nm, sizeof(nm), "k%04u", i);
		CHECK(mk(dir, nm, FILE_MODE) == 0);
	}
	CHECK(list_dir(dir, 0, &all) == 0 && all.n == n + 2 && lst_sane(&all));
	/* Any step gives the same entries in the same order. */
	for (step = 1; step < 40; step += step < 4 ? 1 : 9) {
		CHECK(list_dir(dir, step, &part) == 0);
		CHECK(part.n == all.n);
		for (i = 0; i < part.n && i < all.n; i++)
			CHECK(strcmp(part.e[i].name, all.e[i].name) == 0 &&
			    part.e[i].cookie == all.e[i].cookie &&
			    part.e[i].ino == all.e[i].ino);
		lst_free(&part);
	}
	/* Resuming from the cookie of any entry gives the ones after it. */
	for (i = 0; i < all.n; i += all.n / 10 + 1) {
		memset(&part, 0, sizeof(part));
		eof = 0;
		CHECK(vibefs_dir_read(dir, all.e[i].cookie, lst_fn, &part,
		    &eof) == 0 && eof == 1);
		CHECK(part.n == all.n - i - 1);
		if (part.n > 0)
			CHECK(strcmp(part.e[0].name, all.e[i + 1].name) == 0);
		lst_free(&part);
	}
	/* A cookie that names no entry: the ones above it. */
	if (all.n > 4) {
		memset(&part, 0, sizeof(part));
		CHECK(vibefs_dir_read(dir, all.e[3].cookie + 1, lst_fn, &part,
		    &eof) == 0 && eof == 1);
		for (i = 4, step = 0; i < all.n; i++)
			if (all.e[i].cookie > all.e[3].cookie + 1)
				step++;
		CHECK(part.n == step);
		lst_free(&part);
	}
	memset(&part, 0, sizeof(part));
	CHECK(vibefs_dir_read(dir, UINT64_MAX, lst_fn, &part, &eof) == 0 &&
	    eof == 1 && part.n == 0);
	CHECK(vibefs_dir_read(dir, UINT64_MAX - 1, lst_fn, &part, &eof) == 0 &&
	    eof == 1 && part.n == 0);
	CHECK(vibefs_dir_read(dir, 2, lst_fn, &part, &eof) == 0 && eof == 1 &&
	    part.n == all.n - 2);
	lst_free(&part);
	memset(&part, 0, sizeof(part));
	CHECK(vibefs_dir_read(dir, 1, lst_fn, &part, &eof) == 0 && eof == 1 &&
	    part.n == all.n - 1 && strcmp(part.e[0].name, "..") == 0);
	lst_free(&part);
	/* Stopping at the first entry takes none and is not the end. */
	st.calls = 0;
	eof = 1;
	CHECK(vibefs_dir_read(dir, 0, stop_now, &st, &eof) == 0 &&
	    st.calls == 1 && eof == 0);
	lst_free(&all);
	for (i = 0; i < n; i++) {
		snprintf(nm, sizeof(nm), "k%04u", i);
		CHECK(rm(dir, nm) == 0);
	}
}

/* The directory changes between the calls of one walk. */
static void
readdir_churn(struct vibefs_ic *dir, unsigned n, unsigned step,
    uint32_t seed)
{
	struct lst l;
	uint8_t *alive, *always, *seen;
	unsigned i, j, round, nfresh = 0, cap = n + 400;
	uint64_t cookie = 0;
	char nm[16];
	int eof = 0;
	uint32_t r = seed;

	alive = calloc(cap, 1);
	always = calloc(cap, 1);
	seen = calloc(cap, 1);
	CHECK(alive != NULL && always != NULL && seen != NULL);
	if (alive == NULL || always == NULL || seen == NULL)
		return;
	for (i = 0; i < n; i++) {
		snprintf(nm, sizeof(nm), "c%04u", i);
		CHECK(mk(dir, nm, FILE_MODE) == 0);
		alive[i] = always[i] = 1;
	}
	for (round = 0; !eof && round < 100000; round++) {
		memset(&l, 0, sizeof(l));
		l.limit = step;
		CHECK(vibefs_dir_read(dir, cookie, lst_fn, &l, &eof) == 0);
		for (i = 0; i < l.n; i++) {
			unsigned idx;

			cookie = l.e[i].cookie;
			if (l.e[i].name[0] != 'c')
				continue;
			idx = (unsigned)atoi(l.e[i].name + 1);
			CHECK(idx < cap && alive[idx]);	/* alive now */
			CHECK(seen[idx] == 0);		/* once */
			seen[idx] = 1;
		}
		lst_free(&l);
		/* Between calls: remove some (before and after the cookie), add. */
		for (j = 0; j < 3; j++) {
			r = r * 1103515245u + 12345u;
			i = (r >> 8) % n;
			if (alive[i] && !seen[i]) {
				snprintf(nm, sizeof(nm), "c%04u", i);
				CHECK(rm(dir, nm) == 0);
				alive[i] = always[i] = 0;
			}
		}
		if (nfresh < 400) {
			snprintf(nm, sizeof(nm), "c%04u", n + nfresh);
			CHECK(mk(dir, nm, FILE_MODE) == 0);
			alive[n + nfresh] = 1;
			nfresh++;
		}
		if (round % 3 == 0)
			for (j = 0; j < n; j++)
				if (seen[j] && alive[j] && (j & 3) == (round &
				    3)) {
					snprintf(nm, sizeof(nm), "c%04u", j);
					CHECK(rm(dir, nm) == 0);
					alive[j] = 0;
					break;
				}
	}
	CHECK(eof);
	/* What was there all along was seen. */
	for (i = 0; i < n; i++)
		CHECK(!always[i] || seen[i]);
	for (i = 0; i < cap; i++) {
		if (alive[i]) {
			snprintf(nm, sizeof(nm), "c%04u", i);
			CHECK(rm(dir, nm) == 0);
		}
	}
	free(alive);
	free(always);
	free(seen);
}

static void
test_readdir(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *root, *d;

	timg_make(&ti, "dir-readdir", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	root = root_of(m);
	d = mkd(root, "small");
	readdir_dir(d, 5);
	readdir_dir(d, 0);
	CHECK(fmt_of(d) == VIBEFS_IFMT_DIRINLINE);
	put(d);
	d = mkd(root, "big");
	readdir_dir(d, 700);
	put(d);
	d = mkd(root, "churn");
	readdir_churn(d, 12, 2, 7);
	readdir_churn(d, 600, 5, 9);
	readdir_churn(d, 600, 1, 11);
	CHECK(attr(d).ia_nlink == 2);
	put(d);
	CHECK(check_now(m) == 0);
	put(root);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);

	/* The same with names that collide. */
	test_hash = hash_len;
	timg_close(&ti);
	timg_make(&ti, "dir-readdir2", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m != NULL) {
		root = root_of(m);
		d = mkd(root, "c");
		readdir_dir(d, 300);
		readdir_churn(d, 300, 4, 5);
		put(d);
		CHECK(check_now(m) == 0);
		put(root);
		CHECK(vibefs_unmount(m) == 0);
		CHECK(fs_problems() == 0);
	}
	test_hash = NULL;
	timg_close(&ti);
}

/*
 * Rename, in all its combinations.
 */

static int64_t
tns(struct vibefs_timespec t)
{
	return (int64_t)t.ts_sec * 1000000000ll + t.ts_nsec;
}

static int
count_fn(void *arg, const struct vibefs_orphan_info *oi)
{
	(void)oi;
	(*(unsigned *)arg)++;
	return 0;
}

static unsigned
olist_count(struct vibefs_mount *m)
{
	unsigned n = 0;

	CHECK(vibefs_orphans_list(m->mnt_ictx, count_fn, &n) == 0);
	return n;
}

/* The inode in memory is deleted when the last reference is dropped. */
static int
is_gone(struct vibefs_mount *m, vibefs_ino_t ino)
{
	struct vibefs_ic *ic = NULL;
	int error = vibefs_ic_get(m->mnt_ictx, ino, &ic);

	if (error == 0)
		put(ic);
	return error == ENOENT;
}

static void
write_all(struct vibefs_ic *f, uint64_t off, const char *s)
{
	size_t done = 0;

	CHECK(vibefs_ic_write(f, off, s, strlen(s), &done) == 0 &&
	    done == strlen(s));
}

static int
reads_as(struct vibefs_ic *f, const char *s)
{
	char buf[64];
	size_t done = 0;

	memset(buf, 0, sizeof(buf));
	return vibefs_ic_read(f, 0, buf, sizeof(buf), &done) == 0 &&
	    done == strlen(s) && memcmp(buf, s, done) == 0;
}

static void
test_rename_files(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *root, *a, *b, *f, *g, *h, *p;
	struct vibefs_iattr ra, fa, before;
	vibefs_ino_t fino, gino;
	uint64_t fi;

	timg_make(&ti, "dir-ren1", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	root = root_of(m);
	a = mkd(root, "a");
	b = mkd(root, "b");
	CHECK(mk_ex(a, "f", 1, FILE_MODE, &f) == 0);
	write_all(f, 0, "file f");
	fino = vibefs_ic_ino(f);
	settle(m);
	fi = free_inodes(m);

	/* A new name in the same directory. */
	before = attr(a);
	fa = attr(f);
	ti_sleep_ms(3);
	CHECK(mv(a, "f", a, "g") == 0);
	CHECK(lk(a, "f", NULL) == ENOENT && names(a, "g", fino));
	ra = attr(a);
	CHECK(tns(ra.ia_mtime) > tns(before.ia_mtime) &&
	    tns(ra.ia_ctime) > tns(before.ia_ctime));
	CHECK(attr(f).ia_nlink == 1 && tns(attr(f).ia_ctime) > tns(fa.ia_ctime));
	CHECK(tns(attr(f).ia_mtime) == tns(fa.ia_mtime));
	CHECK(attr(f).ia_parent == vibefs_ic_ino(a));
	/* Nothing changes when the name is its own. */
	before = attr(a);
	fa = attr(f);
	ti_sleep_ms(3);
	CHECK(mv(a, "g", a, "g") == 0);
	CHECK(tns(attr(a).ia_mtime) == tns(before.ia_mtime) &&
	    tns(attr(a).ia_ctime) == tns(before.ia_ctime) &&
	    tns(attr(f).ia_ctime) == tns(fa.ia_ctime));
	/* To another directory: the parent of a file is where it was made. */
	CHECK(mv(a, "g", b, "h") == 0);
	CHECK(lk(a, "g", NULL) == ENOENT && names(b, "h", fino));
	CHECK(reads_as(f, "file f"));
	CHECK(dir_has_only(a, 0, NULL));

	/* Replacing a file: the old one goes (we hold none). */
	CHECK(mk_ex(a, "x", 1, FILE_MODE, &g) == 0);
	write_all(g, 0, "file g");
	gino = vibefs_ic_ino(g);
	put(g);
	settle(m);
	before = attr(a);
	ra = attr(b);
	ti_sleep_ms(3);
	CHECK(mv(b, "h", a, "x") == 0);
	CHECK(names(a, "x", fino) && lk(b, "h", NULL) == ENOENT);
	/* Both directories changed, the one that was replaced into too. */
	CHECK(tns(attr(a).ia_mtime) > tns(before.ia_mtime) &&
	    tns(attr(a).ia_ctime) > tns(before.ia_ctime));
	CHECK(tns(attr(b).ia_mtime) > tns(ra.ia_mtime) &&
	    tns(attr(b).ia_ctime) > tns(ra.ia_ctime));
	CHECK(is_gone(m, gino));
	settle(m);
	CHECK(free_inodes(m) == fi);
	CHECK(reads_as(f, "file f"));

	/* Replacing a file that is open: it lives until it is put. */
	CHECK(mk_ex(b, "y", 1, FILE_MODE, &g) == 0);
	write_all(g, 0, "file g");
	gino = vibefs_ic_ino(g);
	CHECK(mv(a, "x", b, "y") == 0);
	CHECK(names(b, "y", fino));
	fa = attr(g);
	CHECK(fa.ia_nlink == 0 && reads_as(g, "file g"));
	CHECK(olist_count(m) == 1);
	write_all(g, 6, "!");
	CHECK(vibefs_ic_get_gen(m->mnt_ictx, gino, fa.ia_gen, &p) == ESTALE);
	CHECK(ln(a, "z", g) == ENOENT);
	put(g);
	CHECK(olist_count(m) == 0 && is_gone(m, gino));
	CHECK(check_now(m) == 0);

	/* Replacing one name of a file that has two: both stay. */
	CHECK(ln(a, "l1", f) == 0);
	CHECK(attr(f).ia_nlink == 2);
	CHECK(mk_ex(a, "l2", 2, FILE_MODE, &g) == 0);
	CHECK(ln(root, "l2b", g) == 0);
	put(g);
	CHECK(mv(a, "l1", root, "l2b") == 0);	/* replaces the file g */
	CHECK(attr(f).ia_nlink == 2 && names(root, "l2b", fino) &&
	    names(b, "y", fino));
	CHECK(lk(a, "l2", &g) == 0);
	CHECK(attr(g).ia_nlink == 1);
	put(g);
	/* Two names of the same file: nothing is done, both remain. */
	before = attr(root);
	ti_sleep_ms(3);
	CHECK(mv(root, "l2b", b, "y") == 0);
	CHECK(names(root, "l2b", fino) && names(b, "y", fino));
	CHECK(attr(f).ia_nlink == 2);
	CHECK(tns(attr(root).ia_mtime) == tns(before.ia_mtime));
	CHECK(check_now(m) == 0);

	/* A file and a directory do not replace each other. */
	h = mkd(root, "dd");
	CHECK(mv(root, "l2b", root, "dd") == EISDIR);
	CHECK(mv(root, "dd", root, "l2b") == ENOTDIR);
	CHECK(mv(root, "dd", b, "y") == ENOTDIR);
	CHECK(names(root, "l2b", fino) && lk(root, "dd", NULL) == 0);
	/* Missing source or directories that are gone. */
	CHECK(mv(root, "nope", root, "q") == ENOENT);
	CHECK(mv(a, "nope", b, "q") == ENOENT);
	put(h);
	CHECK(rmd(root, "dd") == 0);
	CHECK(check_now(m) == 0);
	put(f);
	put(a);
	put(b);
	put(root);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

static void
test_rename_dirs(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *root, *a, *b, *c, *d, *e, *p;
	struct vibefs_iattr aa, ba;
	vibefs_ino_t cino, dino;

	timg_make(&ti, "dir-ren2", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	root = root_of(m);
	a = mkd(root, "a");
	b = mkd(root, "b");
	c = mkd(a, "c");
	cino = vibefs_ic_ino(c);
	CHECK(mk(c, "inside", FILE_MODE) == 0);
	CHECK(attr(root).ia_nlink == 4 && attr(a).ia_nlink == 3 &&
	    attr(b).ia_nlink == 2 && attr(c).ia_nlink == 2);

	/* A directory to a new name in its own directory. */
	CHECK(mv(a, "c", a, "c2") == 0);
	CHECK(names(a, "c2", cino) && attr(a).ia_nlink == 3);
	CHECK(attr(c).ia_parent == vibefs_ic_ino(a));
	/* To another directory: counts and parent follow. */
	CHECK(mv(a, "c2", b, "c3") == 0);
	CHECK(attr(a).ia_nlink == 2 && attr(b).ia_nlink == 3 &&
	    attr(c).ia_nlink == 2 && attr(c).ia_parent == vibefs_ic_ino(b));
	CHECK(lk(c, "..", &p) == 0 && p == b);
	put(p);
	CHECK(lk(c, "inside", NULL) == 0);
	{
		struct lst l;

		CHECK(list_dir(c, 0, &l) == 0 && l.n == 3 &&
		    l.e[0].ino == cino && l.e[1].ino == vibefs_ic_ino(b));
		lst_free(&l);
	}
	CHECK(check_now(m) == 0);
	/* Into itself and below itself. */
	CHECK(mv(root, "b", b, "x") == EINVAL);
	CHECK(mv(root, "b", c, "x") == EINVAL);
	CHECK(mv(b, "c3", c, "x") == EINVAL);
	CHECK(mv(root, "b", root, "b") == 0);
	d = mkd(c, "d");
	dino = vibefs_ic_ino(d);
	CHECK(mv(root, "b", d, "x") == EINVAL);
	CHECK(mv(root, "b", d, "inside") == EINVAL);
	CHECK(attr(root).ia_nlink == 4 && attr(b).ia_nlink == 3 &&
	    attr(c).ia_nlink == 3 && attr(d).ia_nlink == 2);
	/* Up, out of the deep. */
	CHECK(mv(c, "d", root, "d") == 0);
	CHECK(attr(c).ia_nlink == 2 && attr(root).ia_nlink == 5 &&
	    attr(d).ia_parent == vibefs_ic_ino(root));
	CHECK(names(root, "d", dino));
	/* A directory over an empty directory: the old one is gone. */
	e = mkd(b, "e");
	ba = attr(b);
	ti_sleep_ms(3);
	CHECK(mv(root, "d", b, "e") == 0);
	CHECK(names(b, "e", dino) && attr(root).ia_nlink == 4 &&
	    attr(b).ia_nlink == 4);
	CHECK(tns(attr(b).ia_mtime) > tns(ba.ia_mtime) &&
	    tns(attr(b).ia_ctime) > tns(ba.ia_ctime));
	CHECK(attr(e).ia_nlink == 0);
	CHECK(lk(e, "x", NULL) == ENOENT && mk(e, "x", FILE_MODE) == ENOENT &&
	    mk(e, "x", DIR_MODE) == ENOENT);
	CHECK(rm(e, "x") == ENOENT && rmd(e, "x") == ENOENT);
	CHECK(mv(e, "x", root, "y") == ENOENT && mv(root, "d", e, "y") == ENOENT);
	{
		struct lst l;
		int eof;

		memset(&l, 0, sizeof(l));
		CHECK(vibefs_dir_read(e, 0, lst_fn, &l, &eof) == ENOENT);
		lst_free(&l);
	}
	CHECK(olist_count(m) == 1);
	put(e);
	CHECK(olist_count(m) == 0);
	/* Over a directory that is not empty. */
	CHECK(mk_ex(b, "f", 1, FILE_MODE, NULL) == 0);
	e = mkd(root, "e2");
	CHECK(mv(root, "e2", b, "c3") == ENOTEMPTY);
	CHECK(lk(b, "e", &p) == 0 && mk(p, "k", FILE_MODE) == 0);
	put(p);
	CHECK(mv(root, "e2", b, "e") == ENOTEMPTY);
	CHECK(mv(root, "e2", b, "f") == ENOTDIR);
	CHECK(attr(e).ia_nlink == 2 && attr(root).ia_nlink == 5);
	put(e);
	/* A directory over an empty one in the same directory. */
	put(mkd(root, "e3"));
	CHECK(mv(root, "e3", root, "e2") == 0 &&
	    lk(root, "e3", NULL) == ENOENT);
	CHECK(attr(root).ia_nlink == 5);
	/* The root has no name to be moved by. */
	CHECK(mv(root, "a", root, "..") == EINVAL);
	CHECK(check_now(m) == 0);
	aa = attr(a);
	ba = attr(b);
	(void)aa;
	(void)ba;
	put(d);
	put(c);
	put(a);
	put(b);
	put(root);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

/*
 * A rename between a small and a large directory changes the format of
 * both, and the times and counts are the same.
 */

static void
test_rename_formats(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *root, *big, *small, *x;
	char nm[16];
	unsigned i;

	timg_make(&ti, "dir-ren3", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	root = root_of(m);
	big = mkd(root, "big");
	small = mkd(root, "small");
	for (i = 0; i < 12; i++) {
		snprintf(nm, sizeof(nm), "nnnnnn%02u", i);
		CHECK(mk(big, nm, i % 2 ? FILE_MODE : DIR_MODE) == 0);
	}
	CHECK(fmt_of(big) == VIBEFS_IFMT_DIRINLINE);
	CHECK(attr(big).ia_nlink == 2 + 6);
	/* The 13th name comes by rename and takes the directory to a tree. */
	CHECK(mk_ex(small, "s0", 2, DIR_MODE, &x) == 0);
	put(x);
	CHECK(mv(small, "s0", big, "nnnnnn12") == 0);
	CHECK(fmt_of(big) == VIBEFS_IFMT_DIRTREE && attr(big).ia_nlink == 9);
	CHECK(attr(small).ia_nlink == 2);
	for (i = 0; i < 13; i++) {
		snprintf(nm, sizeof(nm), "nnnnnn%02u", i);
		CHECK(lk(big, nm, NULL) == 0);
	}
	CHECK(check_now(m) == 0);
	/* Leaving takes it back (with the hysteresis). */
	for (i = 0; i < 13; i++) {
		char n2[16];

		snprintf(nm, sizeof(nm), "nnnnnn%02u", i);
		snprintf(n2, sizeof(n2), "mmmmmm%02u", i);
		CHECK(mv(big, nm, small, n2) == 0);
	}
	CHECK(fmt_of(big) == VIBEFS_IFMT_DIRINLINE &&
	    attr(big).ia_nlink == 2);
	CHECK(fmt_of(small) == VIBEFS_IFMT_DIRTREE &&
	    attr(small).ia_nlink == 2 + 7);
	CHECK(check_now(m) == 0);
	put(big);
	put(small);
	put(root);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

/*
 * Names with the same hash, renamed to and from each other.
 */

static void
test_rename_collide(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *root, *d1, *d2, *ic;
	char nm[16];
	unsigned i, n = 40;
	vibefs_ino_t ino[40];

	test_hash = hash_zero;
	timg_make(&ti, "dir-ren4", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		test_hash = NULL;
		timg_close(&ti);
		return;
	}
	root = root_of(m);
	d1 = mkd(root, "d1");
	d2 = mkd(root, "d2");
	for (i = 0; i < n; i++) {
		snprintf(nm, sizeof(nm), "a%u", i);
		CHECK(mk_ex(d1, nm, strlen(nm), FILE_MODE, &ic) == 0);
		ino[i] = vibefs_ic_ino(ic);
		put(ic);
	}
	/* Swap them around: each goes over the next. */
	for (i = 0; i + 1 < n; i += 2) {
		char n2[16];

		snprintf(nm, sizeof(nm), "a%u", i);
		snprintf(n2, sizeof(n2), "a%u", i + 1);
		CHECK(mv(d1, nm, d1, n2) == 0);
		CHECK(names(d1, n2, ino[i]) && lk(d1, nm, NULL) == ENOENT);
	}
	for (i = 1; i < n; i += 2) {
		char n2[16];

		snprintf(nm, sizeof(nm), "a%u", i);
		snprintf(n2, sizeof(n2), "b%u", i);
		CHECK(mv(d1, nm, d2, n2) == 0);
		CHECK(names(d2, n2, ino[i - 1]));
	}
	CHECK(check_now(m) == 0);
	put(d1);
	put(d2);
	put(root);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	test_hash = NULL;
	timg_close(&ti);
}

/*
 * Removing names, with the files open or not; read-only mounts.
 */

static void
test_unlink(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *root, *d, *f, *f2, *x;
	struct vibefs_iattr fa, da, before;
	vibefs_ino_t fino, dino;
	uint64_t fi, fb;
	char buf[BS];

	timg_make(&ti, "dir-unlink", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	root = root_of(m);
	d = mkd(root, "d");
	settle(m);
	fi = free_inodes(m);
	fb = free_blocks(m);

	/* The errors. */
	CHECK(rm(d, "nope") == ENOENT && rmd(d, "nope") == ENOENT);
	CHECK(mk(d, "f", FILE_MODE) == 0 && mk(d, "sub", DIR_MODE) == 0);
	CHECK(rm(root, "d") == EISDIR && rm(d, "sub") == EISDIR);
	CHECK(rmd(d, "f") == ENOTDIR);
	CHECK(rmd(root, "d") == ENOTEMPTY);
	CHECK(rmd(d, "sub") == 0 && rm(d, "f") == 0);
	CHECK(rmd(d, "sub") == ENOENT);
	settle(m);
	CHECK(free_inodes(m) == fi && free_blocks(m) == fb);

	/* A file nobody holds goes with its name, data and all. */
	CHECK(mk_ex(d, "f", 1, FILE_MODE, &f) == 0);
	memset(buf, 7, sizeof(buf));
	{
		size_t done;

		CHECK(vibefs_ic_write(f, 0, buf, sizeof(buf), &done) == 0);
		CHECK(vibefs_ic_write(f, 3 * BS, buf, sizeof(buf), &done) == 0);
	}
	fino = vibefs_ic_ino(f);
	put(f);
	CHECK(rm(d, "f") == 0 && is_gone(m, fino));
	settle(m);
	CHECK(free_inodes(m) == fi && free_blocks(m) == fb);
	CHECK(olist_count(m) == 0);

	/* A file held open stays: it is an orphan until it is put. */
	CHECK(mk_ex(d, "f", 1, FILE_MODE, &f) == 0);
	write_all(f, 0, "open file");
	fino = vibefs_ic_ino(f);
	fa = attr(f);
	before = attr(d);
	ti_sleep_ms(3);
	CHECK(rm(d, "f") == 0);
	CHECK(attr(f).ia_nlink == 0 && reads_as(f, "open file") &&
	    tns(attr(f).ia_ctime) > tns(fa.ia_ctime));
	CHECK(tns(attr(d).ia_mtime) > tns(before.ia_mtime) &&
	    tns(attr(d).ia_ctime) > tns(before.ia_ctime));
	CHECK(lk(d, "f", NULL) == ENOENT && olist_count(m) == 1);
	CHECK(ln(d, "again", f) == ENOENT);
	write_all(f, 9, " and more");
	CHECK(reads_as(f, "open file and more"));
	/* Another reference of the same file: still one record. */
	vibefs_ic_ref(f);
	CHECK(olist_count(m) == 1);
	put(f);
	CHECK(olist_count(m) == 1 && !is_gone(m, fino));
	put(f);
	CHECK(olist_count(m) == 0 && is_gone(m, fino));
	settle(m);
	CHECK(free_inodes(m) == fi && free_blocks(m) == fb);

	/* A file with two names: the first removal keeps it. */
	CHECK(mk_ex(d, "f", 1, FILE_MODE, &f) == 0);
	CHECK(ln(d, "f2", f) == 0 && ln(root, "f3", f) == 0);
	CHECK(attr(f).ia_nlink == 3);
	fa = attr(f);
	ti_sleep_ms(3);
	CHECK(rm(d, "f") == 0 && attr(f).ia_nlink == 2 &&
	    tns(attr(f).ia_ctime) > tns(fa.ia_ctime));
	CHECK(olist_count(m) == 0);
	CHECK(rm(d, "f2") == 0 && rm(root, "f3") == 0);
	CHECK(attr(f).ia_nlink == 0 && olist_count(m) == 1);
	put(f);
	CHECK(olist_count(m) == 0);

	/* A directory removed while it is open: dead, but there. */
	x = mkd(d, "x");
	dino = vibefs_ic_ino(x);
	da = attr(d);
	CHECK(da.ia_nlink == 3);
	CHECK(mk(x, "in", FILE_MODE) == 0);
	CHECK(rmd(d, "x") == ENOTEMPTY);
	CHECK(rm(x, "in") == 0);
	ti_sleep_ms(3);
	CHECK(rmd(d, "x") == 0);
	CHECK(attr(d).ia_nlink == 2 && lk(d, "x", NULL) == ENOENT);
	CHECK(tns(attr(d).ia_mtime) > tns(da.ia_mtime));
	CHECK(attr(x).ia_nlink == 0 && olist_count(m) == 1);
	CHECK(lk(x, "in", NULL) == ENOENT && mk(x, "n", FILE_MODE) == ENOENT);
	CHECK(rm(x, "in") == ENOENT && rmd(x, "in") == ENOENT);
	CHECK(mv(d, "nope", x, "q") == ENOENT);
	put(x);
	CHECK(olist_count(m) == 0 && is_gone(m, dino));
	settle(m);
	CHECK(free_inodes(m) == fi && free_blocks(m) == fb);
	CHECK(check_now(m) == 0);

	/* The same, after a crash: the next mount reaps both. */
	CHECK(mk_ex(d, "f", 1, FILE_MODE, &f) == 0);
	write_all(f, 0, "lost");
	CHECK(mk_ex(d, "g", 1, FILE_MODE, &f2) == 0);
	{
		size_t done;

		CHECK(vibefs_ic_write(f2, 0, buf, sizeof(buf), &done) == 0);
		CHECK(vibefs_ic_write(f2, 5 * BS, buf, sizeof(buf), &done) == 0);
	}
	x = mkd(d, "x");
	CHECK(rm(d, "f") == 0 && rm(d, "g") == 0 && rmd(d, "x") == 0);
	CHECK(olist_count(m) == 3);
	CHECK(vibefs_mount_sync(m) == 0 && vibefs_mount_sync(m) == 0);
	/* The references still held are dropped with the mount: a warning. */
	vibefs_user_log_level = VIBEFS_LOG_ERR;
	vibefs_mount_drop(m);
	vibefs_user_log_level = VIBEFS_LOG_INFO;
	CHECK(mnt(VIBEFS_MNT_FORCE, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	CHECK(olist_count(m) == 0);
	settle(m);
	CHECK(free_inodes(m) == fi && free_blocks(m) == fb);
	root = root_of(m);
	CHECK(lk(root, "d", &d) == 0);
	CHECK(dir_has_only(d, 0, NULL) && attr(d).ia_nlink == 2);
	CHECK(check_now(m) == 0);
	put(d);
	put(root);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

static void
test_readonly(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *root, *d, *f;
	struct vibefs_iattr ra;
	vibefs_ino_t fino;

	timg_make(&ti, "dir-ro", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	root = root_of(m);
	d = mkd(root, "d");
	CHECK(mk_ex(d, "f", 1, FILE_MODE, &f) == 0);
	fino = vibefs_ic_ino(f);
	put(f);
	CHECK(mk(root, "g", FILE_MODE) == 0);
	put(d);
	put(root);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(mnt(VIBEFS_MNT_RDONLY, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	root = root_of(m);
	ra = attr(root);
	CHECK(lk(root, "d", &d) == 0 && lk(d, "f", &f) == 0);
	CHECK(vibefs_ic_ino(f) == fino);
	CHECK(mk(root, "n", FILE_MODE) == EROFS && mk(d, "n", DIR_MODE) == EROFS);
	CHECK(rm(d, "f") == EROFS && rmd(root, "d") == EROFS);
	CHECK(mv(d, "f", root, "f") == EROFS && ln(root, "l", f) == EROFS);
	{
		struct vibefs_icreate cr;
		struct vibefs_ic *ic;

		memset(&cr, 0, sizeof(cr));
		cr.cr_mode = LNK_MODE;
		CHECK(vibefs_dir_symlink(root, "s", 1, "t", 1, &cr, &ic) ==
		    EROFS);
	}
	{
		struct lst l;

		CHECK(list_dir(root, 0, &l) == 0 && l.n == 4);
		lst_free(&l);
	}
	CHECK(lk(root, "n", NULL) == ENOENT);
	CHECK(tns(attr(root).ia_mtime) == tns(ra.ia_mtime));
	put(f);
	put(d);
	put(root);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

/*
 * Hard links.
 */

static void
test_link(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *root, *d, *f, *s;
	struct vibefs_iattr fa;
	struct vibefs_icreate cr;
	struct vibefs_iattr ia;
	vibefs_ino_t fino;
	uint64_t fi;

	timg_make(&ti, "dir-link", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	root = root_of(m);
	d = mkd(root, "d");
	CHECK(mk_ex(root, "f", 1, FILE_MODE, &f) == 0);
	fino = vibefs_ic_ino(f);
	settle(m);
	fi = free_inodes(m);
	fa = attr(f);
	ti_sleep_ms(3);
	CHECK(ln(d, "f1", f) == 0);
	CHECK(attr(f).ia_nlink == 2 && tns(attr(f).ia_ctime) > tns(fa.ia_ctime));
	CHECK(names(d, "f1", fino) && names(root, "f", fino));
	CHECK(attr(f).ia_parent == vibefs_ic_ino(root));
	CHECK(ln(d, "f1", f) == EEXIST && ln(d, ".", f) == EEXIST &&
	    ln(d, "..", f) == EEXIST);
	CHECK(ln(d, "", f) == EINVAL && ln(d, "a/b", f) == EINVAL);
	CHECK(ln(root, "d2", d) == EPERM);
	CHECK(ln(root, "f", f) == EEXIST);
	{
		char big[260];

		memset(big, 'x', sizeof(big));
		CHECK(vibefs_dir_link(d, big, 256, f) == ENAMETOOLONG);
		CHECK(vibefs_dir_link(d, big, 255, f) == 0);
		CHECK(attr(f).ia_nlink == 3);
		CHECK(vibefs_dir_unlink(d, big, 255) == 0);
	}
	/* Links to the other kinds of file. */
	memset(&cr, 0, sizeof(cr));
	cr.cr_mode = LNK_MODE;
	CHECK(vibefs_dir_symlink(root, "s", 1, "target", 6, &cr, &s) == 0);
	CHECK(ln(d, "s2", s) == 0 && attr(s).ia_nlink == 2);
	put(s);
	CHECK(mk_ex(root, "fifo", 4, VIBEFS_S_IFIFO | 0600, &s) == 0);
	CHECK(ln(d, "fifo2", s) == 0);
	put(s);
	/* The count is shared: it goes down with each name. */
	CHECK(rm(root, "f") == 0 && attr(f).ia_nlink == 1);
	CHECK(rm(d, "f1") == 0 && attr(f).ia_nlink == 0);
	CHECK(ln(d, "back", f) == ENOENT);
	put(f);
	/* The ceiling of the count. */
	CHECK(mk_ex(root, "m", 1, FILE_MODE, &f) == 0);
	memset(&ia, 0, sizeof(ia));
	ia.ia_nlink = UINT32_MAX;
	CHECK(vibefs_ic_setattr(f, VIBEFS_IA_NLINK, &ia) == 0);
	CHECK(ln(d, "m2", f) == EMLINK && lk(d, "m2", NULL) == ENOENT);
	CHECK(attr(f).ia_nlink == UINT32_MAX);
	ia.ia_nlink = 1;
	CHECK(vibefs_ic_setattr(f, VIBEFS_IA_NLINK, &ia) == 0);
	CHECK(ln(d, "m2", f) == 0);
	put(f);
	/* A directory that has the most subdirectories it can have. */
	ia.ia_nlink = UINT32_MAX;
	CHECK(vibefs_ic_setattr(d, VIBEFS_IA_NLINK, &ia) == 0);
	CHECK(mk(d, "sub", DIR_MODE) == EMLINK && lk(d, "sub", NULL) == ENOENT);
	CHECK(mk(d, "file", FILE_MODE) == 0);
	CHECK(mk_ex(root, "y", 1, DIR_MODE, &f) == 0);
	CHECK(mv(root, "y", d, "y") == EMLINK && lk(root, "y", NULL) == 0 &&
	    lk(d, "y", NULL) == ENOENT);
	CHECK(attr(f).ia_parent == vibefs_ic_ino(root));
	put(f);
	CHECK(attr(d).ia_nlink == UINT32_MAX);
	ia.ia_nlink = 2;
	CHECK(vibefs_ic_setattr(d, VIBEFS_IA_NLINK, &ia) == 0);
	CHECK(rm(d, "file") == 0 && rm(d, "m2") == 0 && rm(d, "s2") == 0 &&
	    rm(d, "fifo2") == 0);
	CHECK(rm(root, "m") == 0 && rm(root, "s") == 0 && rm(root, "fifo") == 0);
	CHECK(rmd(root, "y") == 0);
	settle(m);
	CHECK(free_inodes(m) == fi + 1);	/* f is gone, d is not */
	put(d);
	CHECK(check_now(m) == 0);
	put(root);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

/*
 * Running out of space in the middle of an operation.
 */

/* Takes every free block with one file; returns its size. */
static uint64_t
fill_disk(struct vibefs_mount *m, struct vibefs_ic *h)
{
	uint64_t hsize = 0, step;
	int error = 0;

	for (step = 4 * MIB; step >= BS; step /= 4) {
		for (;;) {
			error = vibefs_ic_fallocate(h, hsize, step, 0);
			if (error != 0)
				break;
			hsize += step;
		}
		CHECK(error == ENOSPC);
	}
	settle(m);
	return hsize;
}

static void
test_enospc(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *root, *d, *h, *t, *x;
	struct vibefs_icreate cr;
	struct lst l;
	uint64_t hsize, fb, fi;
	char nm[16], tgt[4000];
	unsigned i, made;
	int error;

	timg_make(&ti, "dir-enospc", 1, 300 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	root = root_of(m);
	d = mkd(root, "d");
	t = mkd(root, "t");
	for (i = 0; i < 12; i++) {
		snprintf(nm, sizeof(nm), "nnnnnn%02u", i);
		CHECK(mk(d, nm, FILE_MODE) == 0);
	}
	CHECK(fmt_of(d) == VIBEFS_IFMT_DIRINLINE);
	for (i = 0; i < 200; i++) {
		snprintf(nm, sizeof(nm), "t%04u", i);
		CHECK(mk(t, nm, FILE_MODE) == 0);
	}
	CHECK(fmt_of(t) == VIBEFS_IFMT_DIRTREE);
	CHECK(mk_ex(root, "h", 1, FILE_MODE, &h) == 0);
	hsize = fill_disk(m, h);
	CHECK(hsize > 100 * MIB);
	fb = free_blocks(m);
	fi = free_inodes(m);
	CHECK(fb == 0);

	/* The 13th name needs a block for the tree: nothing is left behind. */
	CHECK(mk(d, "nnnnnn12", FILE_MODE) == ENOSPC);
	CHECK(mk(d, "nnnnnn12", DIR_MODE) == ENOSPC);
	CHECK(lk(d, "nnnnnn12", NULL) == ENOENT && fmt_of(d) ==
	    VIBEFS_IFMT_DIRINLINE && attr(d).ia_nlink == 2);
	settle(m);
	CHECK(free_inodes(m) == fi && free_blocks(m) == fb);
	CHECK(list_dir(d, 0, &l) == 0 && l.n == 14 && lst_sane(&l));
	lst_free(&l);
	/* A link whose target needs a data block. */
	memset(tgt, 'q', sizeof(tgt));
	memset(&cr, 0, sizeof(cr));
	cr.cr_mode = LNK_MODE;
	CHECK(vibefs_dir_symlink(root, "sl", 2, tgt, sizeof(tgt), &cr, &x) ==
	    ENOSPC && x == NULL);
	CHECK(lk(root, "sl", NULL) == ENOENT);
	settle(m);
	CHECK(free_inodes(m) == fi && free_blocks(m) == fb);
	/* A rename into the full directory, from another one. */
	CHECK(mv(t, "t0001", d, "nnnnnn12") == ENOSPC);
	CHECK(lk(t, "t0001", NULL) == 0 && lk(d, "nnnnnn12", NULL) == ENOENT);
	settle(m);
	CHECK(free_inodes(m) == fi);
	CHECK(check_now(m) == 0);

	/* Names that fit in the tree keep going until a node is needed. */
	made = 0;
	for (i = 0; i < 3000; i++) {
		snprintf(nm, sizeof(nm), "z%05u", i);
		error = mk(t, nm, FILE_MODE);
		if (error != 0)
			break;
		made++;
	}
	/* Nothing is free at all, so the first new inode needs a block. */
	CHECK(error == ENOSPC);
	settle(m);
	CHECK(free_blocks(m) == fb);
	CHECK(list_dir(t, 0, &l) == 0 && l.n == 202 + made && lst_sane(&l));
	lst_free(&l);
	/* Removing and renaming need no new block. */
	CHECK(rm(t, "t0000") == 0);
	CHECK(mv(t, "t0002", t, "t0002b") == 0);
	CHECK(mv(t, "t0003", t, "t0004") == 0);
	CHECK(check_now(m) == 0);

	/* Free some space: the operations that failed now work. */
	CHECK(vibefs_ic_truncate(h, hsize - 64 * BS) == 0);
	hsize -= 64 * BS;
	settle(m);
	CHECK(mk(d, "nnnnnn12", FILE_MODE) == 0);
	CHECK(fmt_of(d) == VIBEFS_IFMT_DIRTREE);
	CHECK(vibefs_dir_symlink(root, "sl", 2, tgt, sizeof(tgt), &cr, &x) == 0);
	put(x);
	CHECK(check_now(m) == 0);
	put(h);
	put(t);
	put(d);
	put(root);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

/*
 * I/O errors in the middle of an operation. Each scenario is run once
 * with the device tracing what it reads and writes; then it is run
 * again, on a cold cache, once for each of those places failing. Whatever
 * the result, the file system must pass vibefs_check afterwards (nothing
 * lost, nothing dangling) and every name must lead to a file.
 */

#define NSCN	12

static unsigned eio_k;

static const char *const scn_name[NSCN] = {
	"create in a tree", "mkdir in a tree", "create, inline to tree",
	"symlink with data", "unlink with data", "rmdir", "rename a file",
	"rename a directory", "rename over a file", "rename over a directory",
	"link", "unlink, tree to inline"
};

static struct vibefs_ic *
sub_of(struct vibefs_ic *root, const char *name)
{
	struct vibefs_ic *ic = NULL;

	CHECK(lk(root, name, &ic) == 0);
	return ic;
}

static void
nm_k(char *buf, size_t n, char c, unsigned k)
{
	snprintf(buf, n, "%c%u", c, k);
}

static void
file_with_data(struct vibefs_ic *dir, const char *name)
{
	struct vibefs_ic *f = NULL;
	char buf[BS];
	size_t done;

	CHECK(mk_ex(dir, name, strlen(name), FILE_MODE, &f) == 0);
	if (f == NULL)
		return;
	memset(buf, 3, sizeof(buf));
	CHECK(vibefs_ic_write(f, 0, buf, sizeof(buf), &done) == 0);
	CHECK(vibefs_ic_write(f, 4 * BS, buf, sizeof(buf), &done) == 0);
	put(f);
}

static void
scn_setup(struct vibefs_mount *m, int op, unsigned k)
{
	struct vibefs_ic *root = root_of(m), *t = sub_of(root, "T");
	struct vibefs_ic *s = NULL, *c = NULL;
	char a[24], b[24], nm[16];
	unsigned i;

	nm_k(a, sizeof(a), 'a', k);
	nm_k(b, sizeof(b), 'b', k);
	switch (op) {
	case 2:
		c = mkd(root, a);
		for (i = 0; i < 12; i++) {
			snprintf(nm, sizeof(nm), "nnnnnn%02u", i);
			CHECK(mk(c, nm, FILE_MODE) == 0);
		}
		break;
	case 4:
		file_with_data(t, a);
		break;
	case 5:
		CHECK(mk(t, a, DIR_MODE) == 0);
		break;
	case 6:
		file_with_data(t, a);
		break;
	case 7:
		s = mkd(t, a);
		CHECK(mk(s, "in", FILE_MODE) == 0);
		break;
	case 8:
		file_with_data(t, a);
		file_with_data(t, b);
		break;
	case 9:
		CHECK(mk(t, a, DIR_MODE) == 0 && mk(t, b, DIR_MODE) == 0);
		break;
	case 10:
		file_with_data(t, a);
		break;
	case 11:
		c = mkd(root, a);
		for (i = 0; i < 13; i++) {
			snprintf(nm, sizeof(nm), "nnnnnn%02u", i);
			CHECK(mk(c, nm, FILE_MODE) == 0);
		}
		CHECK(fmt_of(c) == VIBEFS_IFMT_DIRTREE);
		for (i = 0; i < 6; i++) {
			snprintf(nm, sizeof(nm), "nnnnnn%02u", i);
			CHECK(rm(c, nm) == 0);
		}
		CHECK(fmt_of(c) == VIBEFS_IFMT_DIRTREE);
		break;
	default:
		break;
	}
	put(s);
	put(c);
	put(t);
	put(root);
}

/* A put that fails with an I/O error is the operation's error too. */
static void
uput(struct vibefs_ic *ic, int *error)
{
	int e;

	if (ic == NULL)
		return;
	e = vibefs_ic_put(ic);
	if (*error == 0)
		*error = e;
}

static int
scn_run(struct vibefs_mount *m, int op, unsigned k)
{
	struct vibefs_ic *root = NULL, *t = NULL, *s = NULL, *c = NULL;
	struct vibefs_ic *x = NULL;
	struct vibefs_icreate cr;
	char a[24], b[24], tgt[4000];
	int error;

	/* Even finding the directories can fail. */
	error = vibefs_dir_root(m->mnt_ictx, 0, &root);
	if (error == 0)
		error = lk(root, "T", &t);
	if (error == 0)
		error = lk(root, "S", &s);
	if (error != 0)
		goto out;
	nm_k(a, sizeof(a), 'a', k);
	nm_k(b, sizeof(b), 'b', k);
	switch (op) {
	case 0:
		error = mk(t, a, FILE_MODE);
		break;
	case 1:
		error = mk(t, a, DIR_MODE);
		break;
	case 2:
		error = vibefs_dir_lookup(root, a, strlen(a), &c);
		if (error == 0)
			error = mk(c, "nnnnnn12", FILE_MODE);
		break;
	case 3:
		memset(tgt, 'q', sizeof(tgt));
		memset(&cr, 0, sizeof(cr));
		cr.cr_mode = LNK_MODE;
		error = vibefs_dir_symlink(t, a, strlen(a), tgt, sizeof(tgt),
		    &cr, &x);
		CHECK((error == 0) == (x != NULL));
		uput(x, &error);
		break;
	case 4:
		error = rm(t, a);
		break;
	case 5:
		error = rmd(t, a);
		break;
	case 6:
		error = mv(t, a, s, a);
		break;
	case 7:
		error = mv(t, a, s, a);
		break;
	case 8:
		error = mv(t, a, t, b);
		break;
	case 9:
		error = mv(t, a, t, b);
		break;
	case 10:
		error = lk(t, a, &x);
		if (error == 0)
			error = ln(t, b, x);
		uput(x, &error);
		break;
	case 11:
		error = vibefs_dir_lookup(root, a, strlen(a), &c);
		if (error == 0)
			error = rm(c, "nnnnnn06");
		break;
	}
out:
	uput(c, &error);
	uput(s, &error);
	uput(t, &error);
	uput(root, &error);
	return error;
}

/* Every name of a directory leads to a file that is there. */
static void
names_lead(struct vibefs_ic *dir)
{
	struct lst l;
	struct vibefs_ic *ic;
	unsigned i;

	CHECK(list_dir(dir, 0, &l) == 0 && lst_sane(&l));
	for (i = 2; i < l.n; i++) {
		if (vibefs_dir_lookup(dir, l.e[i].name, strlen(l.e[i].name),
		    &ic) == 0) {
			CHECK(vibefs_ic_ino(ic) == l.e[i].ino);
			put(ic);
		} else
			CHECK(0);
	}
	lst_free(&l);
}

static int
cold_mount(struct vibefs_mount **mp)
{
	return mnt_cache(0, (uint64_t)VIBEFS_CACHE_BLOCKS_MIN * BS, mp);
}

/* Scenario op on a fresh state, with fail (reads or writes) at off. */
static int
eio_trial(int op, int writes, uint64_t off, int arm, uint64_t *rt,
    unsigned *nrt, uint64_t *wt, unsigned *nwt)
{
	struct vibefs_mount *m;
	struct vibefs_ic *root, *t, *s;
	unsigned k = ++eio_k;
	int error, serr;

	CHECK(cold_mount(&m) == 0);
	if (m == NULL)
		return -1;
	scn_setup(m, op, k);
	CHECK(vibefs_mount_sync(m) == 0 && vibefs_mount_sync(m) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(cold_mount(&m) == 0);
	if (m == NULL)
		return -1;
	if (arm) {
		if (writes)
			wdev_set_fail_range(ti.w[0], 1, off, off + 1);
		else
			wdev_set_read_fail(ti.w[0], 1, off, off + 1);
	} else
		wdev_trace(ti.w[0], 1);
	error = scn_run(m, op, k);
	serr = vibefs_mount_sync(m);
	if (!arm) {
		wdev_trace(ti.w[0], 0);
		*nrt = ti.w[0]->w_nrtrace;
		*nwt = ti.w[0]->w_nwtrace;
		memcpy(rt, ti.w[0]->w_rtrace, *nrt * sizeof(*rt));
		memcpy(wt, ti.w[0]->w_wtrace, *nwt * sizeof(*wt));
		CHECK(error == 0 && serr == 0);
	} else {
		wdev_set_fail_range(ti.w[0], 0, 0, 0);
		wdev_set_read_fail(ti.w[0], 0, 0, 0);
		CHECK(error == 0 || error == EIO);
		CHECK(serr == 0 || serr == EIO);
	}
	/* Whatever happened, the mount goes on and the disk is right. */
	CHECK(vibefs_mount_sync(m) == 0);
	root = root_of(m);
	t = sub_of(root, "T");
	s = sub_of(root, "S");
	names_lead(root);
	names_lead(t);
	names_lead(s);
	put(s);
	put(t);
	put(root);
	/*
	 * The labels may differ until the unmount writes them again (a
	 * label that could not be written), so the check is of the disk
	 * after it.
	 */
	CHECK(vibefs_unmount(m) == 0);
	if (fs_problems() != 0) {
		fprintf(stderr, "eio: scenario \"%s\", %s at %#llx: op gave %d, sync %d\n",
		    scn_name[op], writes ? "write" : "read",
		    (unsigned long long)off, error, serr);
		CHECK(0);
	}
	return error != 0 ? error : serr;
}

static int
seen_before(const uint64_t *v, unsigned n, uint64_t x)
{
	unsigned i;

	for (i = 0; i < n; i++)
		if (v[i] == x)
			return 1;
	return 0;
}

static void
test_eio(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *root, *t, *s;
	uint64_t rt[WDEV_TRACE_MAX], wt[WDEV_TRACE_MAX];
	uint64_t ru[WDEV_TRACE_MAX], wu[WDEV_TRACE_MAX];
	unsigned nrt, nwt, nru, nwu, i, j, failed, trials = 0;
	char nm[16];
	int op, level = vibefs_user_log_level;

	timg_make(&ti, "dir-eio", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	root = root_of(m);
	t = mkd(root, "T");
	s = mkd(root, "S");
	for (i = 0; i < 150; i++) {
		snprintf(nm, sizeof(nm), "t%04u", i);
		CHECK(mk(t, nm, i % 5 == 0 ? DIR_MODE : FILE_MODE) == 0);
	}
	for (i = 0; i < 4; i++) {
		snprintf(nm, sizeof(nm), "s%u", i);
		CHECK(mk(s, nm, FILE_MODE) == 0);
	}
	CHECK(fmt_of(t) == VIBEFS_IFMT_DIRTREE);
	put(s);
	put(t);
	put(root);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);

	/* The errors injected are logged by the layers below: not here. */
	vibefs_user_log_level = -1;
	for (op = 0; op < NSCN; op++) {
		failed = 0;
		/* What the scenario touches, with nothing failing. */
		CHECK(eio_trial(op, 0, 0, 0, rt, &nrt, wt, &nwt) == 0);
		nru = nwu = 0;
		for (i = 0; i < nrt; i++)
			if (!seen_before(ru, nru, rt[i]))
				ru[nru++] = rt[i];
		for (i = 0; i < nwt; i++)
			if (!seen_before(wu, nwu, wt[i]))
				wu[nwu++] = wt[i];
		CHECK(nru > 0 && nwu > 0);
		for (j = 0; j < nru; j++) {
			if (eio_trial(op, 0, ru[j], 1, rt, &nrt, wt, &nwt) != 0)
				failed++;
			trials++;
		}
		for (j = 0; j < nwu; j++) {
			if (eio_trial(op, 1, wu[j], 1, rt, &nrt, wt, &nwt) != 0)
				failed++;
			trials++;
		}
		/* A read that fails must reach the caller at least once. */
		if (failed == 0)
			fprintf(stderr, "eio: %s: no trial failed\n",
			    scn_name[op]);
		CHECK(failed > 0);
	}
	vibefs_user_log_level = level;
	CHECK(trials > 100);
	timg_close(&ti);
}

/*
 * The edge of the hysteresis. A tree that is one leaf goes back into the
 * inode when its entries take up to 160 bytes, not 161. An entry takes 18
 * bytes and its name, so five names of 14 bytes make exactly 160.
 */

static void
bname(char *buf, char c, unsigned len, unsigned idx)
{
	snprintf(buf, 32, "%c%0*u", c, (int)len - 1, idx);
}

/* Four names of 14 bytes and one of lastlen stay; five of 14 come and go. */
static void
back_run(unsigned lastlen, int want_inline)
{
	struct vibefs_mount *m;
	struct vibefs_ic *root;
	char nm[32];
	unsigned i;

	timg_make(&ti, "dir-back", 1, 300 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	root = root_of(m);
	for (i = 0; i < 4; i++) {
		bname(nm, 's', 14, i);
		CHECK(mk(root, nm, FILE_MODE) == 0);
	}
	bname(nm, 's', lastlen, 9);
	CHECK(mk(root, nm, FILE_MODE) == 0);
	for (i = 0; i < 5; i++) {
		CHECK(fmt_of(root) == VIBEFS_IFMT_DIRINLINE);
		bname(nm, 'f', 14, i);
		CHECK(mk(root, nm, FILE_MODE) == 0);
	}
	CHECK(fmt_of(root) == VIBEFS_IFMT_DIRTREE);
	for (i = 0; i < 5; i++) {
		CHECK(fmt_of(root) == VIBEFS_IFMT_DIRTREE);
		bname(nm, 'f', 14, i);
		CHECK(rm(root, nm) == 0);
	}
	/* 159 and 160 bytes are back in the inode, 161 is not. */
	CHECK(fmt_of(root) == (want_inline ? VIBEFS_IFMT_DIRINLINE :
	    VIBEFS_IFMT_DIRTREE));
	CHECK(attr(root).ia_blocks == (want_inline ? 0u : 1u));
	CHECK(check_now(m) == 0);
	if (!want_inline) {
		/* One name less is 129 bytes: now it goes. */
		bname(nm, 's', 14, 0);
		CHECK(rm(root, nm) == 0);
		CHECK(fmt_of(root) == VIBEFS_IFMT_DIRINLINE);
		CHECK(check_now(m) == 0);
	}
	put(root);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

static void
test_back(void)
{
	back_run(13, 1);	/* 159 bytes */
	back_run(14, 1);	/* 160 */
	back_run(15, 0);	/* 161 */
}

/*
 * A step that fails, and the step that takes it back fails too. The
 * layer can be told to fail the steps of an operation (ix_fail_*): step
 * k is the k-th change to a directory or to the inode of a file since it
 * was armed.
 */

static void
arm(struct vibefs_mount *m, unsigned pre, unsigned store)
{
	m->mnt_ictx->ix_fail_step = 0;
	m->mnt_ictx->ix_fail_pre = pre;
	m->mnt_ictx->ix_fail_store = store;
}

#define STEP(k)		(1u << (k))

static void
fill_dir(struct vibefs_ic *dir, unsigned n)
{
	char nm[16];
	unsigned i;

	for (i = 0; i < n; i++) {
		snprintf(nm, sizeof(nm), "p%04u", i);
		CHECK(mk(dir, nm, i % 5 == 0 ? DIR_MODE : FILE_MODE) == 0);
	}
}

/* create and mkdir: step 0 adds the name, step 1 takes it back. */
static void
undo_create(struct vibefs_mount *m, struct vibefs_ic *dir, int isdir)
{
	struct vibefs_iattr before;
	struct vibefs_ic *c;
	uint64_t fi;
	unsigned pre;
	uint16_t mode = isdir ? DIR_MODE : FILE_MODE;

	settle(m);
	fi = free_inodes(m);
	before = attr(dir);
	/* The store of the directory fails (0), or the change does (1). */
	for (pre = 0; pre < 2; pre++) {
		arm(m, pre ? STEP(0) : 0, pre ? 0 : STEP(0));
		CHECK(mk(dir, "u", mode) == EIO);
		arm(m, 0, 0);
		CHECK(lk(dir, "u", NULL) == ENOENT);
		CHECK(attr(dir).ia_nlink == before.ia_nlink &&
		    attr(dir).ia_format == before.ia_format);
		settle(m);
		CHECK(free_inodes(m) == fi);
		CHECK(check_now(m) == 0);
	}
	/* Taking the name back fails too: the file stays, named, whole. */
	arm(m, STEP(1), STEP(0));
	CHECK(mk(dir, "u", mode) == EIO);
	arm(m, 0, 0);
	CHECK(lk(dir, "u", &c) == 0);
	CHECK(attr(c).ia_nlink == (isdir ? 2u : 1u));
	CHECK(attr(dir).ia_nlink == before.ia_nlink + (isdir ? 1u : 0u));
	put(c);
	names_lead(dir);
	CHECK(check_now(m) == 0);
	CHECK((isdir ? rmd(dir, "u") : rm(dir, "u")) == 0);
	CHECK(attr(dir).ia_nlink == before.ia_nlink);
	settle(m);
	CHECK(free_inodes(m) == fi);
	CHECK(check_now(m) == 0);
}

/* link: step 0 counts it, 1 adds the name, 2 takes it back, 3 the count. */
static void
undo_link(struct vibefs_mount *m, struct vibefs_ic *dir, struct vibefs_ic *t)
{
	struct vibefs_iattr dbefore = attr(dir);
	uint32_t n = attr(t).ia_nlink;
	static const unsigned pre[] = { 0, STEP(1), 0 };
	static const unsigned store[] = { STEP(0), 0, STEP(1) };
	unsigned i;

	CHECK(n == 1);
	for (i = 0; i < 3; i++) {
		arm(m, pre[i], store[i]);
		CHECK(ln(dir, "u", t) == EIO);
		arm(m, 0, 0);
		CHECK(lk(dir, "u", NULL) == ENOENT);
		CHECK(attr(t).ia_nlink == n);
		CHECK(attr(dir).ia_nlink == dbefore.ia_nlink);
		CHECK(check_now(m) == 0);
	}
	/* The name cannot be taken back: the link stands, counted. */
	arm(m, STEP(2), STEP(1));
	CHECK(ln(dir, "u", t) == EIO);
	arm(m, 0, 0);
	CHECK(names(dir, "u", vibefs_ic_ino(t)));
	CHECK(attr(t).ia_nlink == n + 1);
	CHECK(check_now(m) == 0);
	CHECK(rm(dir, "u") == 0);
	CHECK(attr(t).ia_nlink == n);
	CHECK(check_now(m) == 0);
}

/*
 * rename of "s" in a to "t" in nd: step 0 makes the new name, 1 removes
 * the old, 2 takes the new one back.
 */
static void
undo_rename(struct vibefs_mount *m, struct vibefs_ic *a, struct vibefs_ic *b,
    int srcdir, int same, int hastgt)
{
	struct vibefs_ic *nd = same ? a : b, *s;
	struct vibefs_iattr sa, sb, ss;
	vibefs_ino_t sino, tino = 0;
	uint16_t mode = srcdir ? DIR_MODE : FILE_MODE;

	CHECK(mk_ex(a, "s", 1, mode, &s) == 0);
	sino = vibefs_ic_ino(s);
	if (hastgt) {
		CHECK(mk(nd, "t", mode) == 0);
		tino = ino_of(nd, "t");
	}
	settle(m);
	sa = attr(a);
	sb = attr(nd);
	ss = attr(s);
	/* The old name cannot go (a read of the directory fails, say). */
	arm(m, STEP(1), 0);
	CHECK(mv(a, "s", nd, "t") == EIO);
	arm(m, 0, 0);
	CHECK(names(a, "s", sino));
	if (hastgt)
		CHECK(names(nd, "t", tino));
	else
		CHECK(lk(nd, "t", NULL) == ENOENT);
	CHECK(attr(a).ia_nlink == sa.ia_nlink);
	CHECK(attr(nd).ia_nlink == sb.ia_nlink);
	CHECK(attr(s).ia_nlink == ss.ia_nlink &&
	    attr(s).ia_parent == ss.ia_parent);
	CHECK(check_now(m) == 0);
	/* The same when the new name was made but its store failed. */
	arm(m, STEP(1), STEP(0));
	CHECK(mv(a, "s", nd, "t") == EIO);
	arm(m, 0, 0);
	CHECK(names(a, "s", sino));
	if (hastgt)
		CHECK(names(nd, "t", tino));
	else
		CHECK(lk(nd, "t", NULL) == ENOENT);
	CHECK(attr(a).ia_nlink == sa.ia_nlink &&
	    attr(nd).ia_nlink == sb.ia_nlink);
	CHECK(check_now(m) == 0);
	if (!srcdir) {
		/*
		 * And the new name cannot be taken back: both stay, the file
		 * with a link more, what was replaced with none.
		 */
		arm(m, STEP(1) | STEP(2), 0);
		CHECK(mv(a, "s", nd, "t") == EIO);
		arm(m, 0, 0);
		CHECK(names(a, "s", sino) && names(nd, "t", sino));
		CHECK(attr(s).ia_nlink == ss.ia_nlink + 1);
		if (hastgt) {
			settle(m);
			CHECK(is_gone(m, tino));
		}
		CHECK(attr(a).ia_nlink == sa.ia_nlink &&
		    attr(nd).ia_nlink == sb.ia_nlink);
		CHECK(check_now(m) == 0);
		CHECK(rm(nd, "t") == 0 && attr(s).ia_nlink == ss.ia_nlink);
	} else if (hastgt)
		CHECK(rmd(nd, "t") == 0);
	put(s);
	CHECK((srcdir ? rmd(a, "s") : rm(a, "s")) == 0);
	CHECK(check_now(m) == 0);
}

/* unlink and rmdir: step 0 removes the name, step 1 changes the file. */
static void
undo_remove(struct vibefs_mount *m, struct vibefs_ic *dir, int isdir)
{
	uint64_t fi;
	unsigned k;

	for (k = 0; k < 2; k++) {
		if (isdir)
			CHECK(mk(dir, "w", DIR_MODE) == 0);
		else
			file_with_data(dir, "w");
		settle(m);
		fi = free_inodes(m);
		arm(m, 0, STEP(k));
		CHECK((isdir ? rmd(dir, "w") : rm(dir, "w")) == EIO);
		arm(m, 0, 0);
		/* The error says the store failed; the work is done. */
		CHECK(lk(dir, "w", NULL) == ENOENT);
		settle(m);
		CHECK(free_inodes(m) == fi + 1);
		CHECK(check_now(m) == 0);
	}
}

static void
undo_dirs(struct vibefs_mount *m, struct vibefs_ic *a, struct vibefs_ic *b)
{
	struct vibefs_ic *f;
	unsigned srcdir, same, hastgt;

	undo_create(m, a, 0);
	undo_create(m, a, 1);
	CHECK(mk_ex(b, "lt", 2, FILE_MODE, &f) == 0);
	undo_link(m, a, f);
	put(f);
	CHECK(rm(b, "lt") == 0);
	for (srcdir = 0; srcdir < 2; srcdir++)
		for (same = 0; same < 2; same++)
			for (hastgt = 0; hastgt < 2; hastgt++)
				undo_rename(m, a, b, (int)srcdir, (int)same,
				    (int)hastgt);
	undo_remove(m, a, 0);
	undo_remove(m, a, 1);
}

static void
test_undo(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *root, *a, *b, *a0, *b0;
	int level = vibefs_user_log_level;

	timg_make(&ti, "dir-undo", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	/* The errors injected and the ones they cause are logged: not here. */
	vibefs_user_log_level = -1;
	root = root_of(m);
	a0 = mkd(root, "A0");
	b0 = mkd(root, "B0");
	a = mkd(root, "A");
	b = mkd(root, "B");
	fill_dir(a, 300);
	fill_dir(b, 300);
	CHECK(fmt_of(a0) == VIBEFS_IFMT_DIRINLINE &&
	    fmt_of(a) == VIBEFS_IFMT_DIRTREE);
	/* Small directories, then big ones. */
	undo_dirs(m, a0, b0);
	undo_dirs(m, a, b);
	CHECK(fmt_of(a) == VIBEFS_IFMT_DIRTREE);
	put(b0);
	put(a0);
	put(b);
	put(a);
	put(root);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	vibefs_user_log_level = level;
	timg_close(&ti);
}

/*
 * A directory that moves and cannot be put back: it has two names. The
 * counts are those of the names that are there, and nothing is freed.
 */
static void
test_undo_dir(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *root, *a, *b, *s;
	vibefs_ino_t sino;
	int level = vibefs_user_log_level;

	timg_make(&ti, "dir-undo2", 1, 300 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	vibefs_user_log_level = -1;
	root = root_of(m);
	a = mkd(root, "A");
	b = mkd(root, "B");
	s = mkd(a, "s");
	sino = vibefs_ic_ino(s);
	arm(m, STEP(1) | STEP(2), 0);
	CHECK(mv(a, "s", b, "t") == EIO);
	arm(m, 0, 0);
	CHECK(names(a, "s", sino) && names(b, "t", sino));
	CHECK(attr(a).ia_nlink == 3 && attr(b).ia_nlink == 3);
	CHECK(attr(s).ia_nlink == 2 && attr(s).ia_parent == vibefs_ic_ino(a));
	put(s);
	put(b);
	put(a);
	put(root);
	vibefs_mount_drop(m);
	vibefs_user_log_level = level;
	timg_close(&ti);
}

/* Two mounts: nothing is shared between them. */
static void
test_xmount(void)
{
	struct timg t2;
	struct vibefs_mount *m1, *m2;
	struct vibefs_ic *r1, *r2, *f;

	timg_make(&ti, "dir-xm1", 1, 300 * MIB, 0);
	timg_make(&t2, "dir-xm2", 1, 300 * MIB, 0);
	CHECK(mnt(0, &m1) == 0);
	CHECK(mnt_on(&t2, 0, 0, &m2) == 0);
	if (m1 == NULL || m2 == NULL) {
		if (m1 != NULL)
			CHECK(vibefs_unmount(m1) == 0);
		if (m2 != NULL)
			CHECK(vibefs_unmount(m2) == 0);
		timg_close(&t2);
		timg_close(&ti);
		return;
	}
	r1 = root_of(m1);
	r2 = root_of(m2);
	CHECK(mk_ex(r1, "f", 1, FILE_MODE, &f) == 0);
	CHECK(mk(r2, "g", FILE_MODE) == 0);
	CHECK(ln(r2, "x", f) == EXDEV);
	CHECK(mv(r1, "f", r2, "f") == EXDEV);
	CHECK(lk(r2, "x", NULL) == ENOENT && lk(r2, "f", NULL) == ENOENT);
	CHECK(names(r1, "f", vibefs_ic_ino(f)) && attr(f).ia_nlink == 1);
	put(f);
	put(r2);
	put(r1);
	CHECK(vibefs_unmount(m2) == 0);
	CHECK(vibefs_unmount(m1) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&t2);
	timg_close(&ti);
}

/*
 * Damage that vibefs_check must find in directories, made by patching
 * the inodes of a file system this layer built.
 */

struct fx {
	vibefs_ino_t	root, d, f, s, t, ln, sys, subv;
};

/* root: d (f, g (a second name of f), s), T (40 names), ln (a link). */
static void
fx_build(struct fx *x)
{
	struct vibefs_mount *m;
	struct vibefs_ic *root, *d, *f, *s, *t, *l;
	struct vibefs_icreate cr;
	struct vibefs_inode di;
	char nm[16];
	unsigned i;

	memset(x, 0, sizeof(*x));
	timg_make(&ti, "dir-damage", 1, 300 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL)
		exit(1);
	root = root_of(m);
	d = mkd(root, "d");
	t = mkd(root, "T");
	CHECK(mk_ex(d, "f", 1, FILE_MODE, &f) == 0);
	write_all(f, 0, "some data");
	CHECK(ln(d, "g", f) == 0);
	s = mkd(d, "s");
	for (i = 0; i < 40; i++) {
		snprintf(nm, sizeof(nm), "t%04u", i);
		CHECK(mk(t, nm, FILE_MODE) == 0);
	}
	memset(&cr, 0, sizeof(cr));
	cr.cr_mode = LNK_MODE;
	CHECK(vibefs_dir_symlink(root, "ln", 2, "x", 1, &cr, &l) == 0);
	x->ln = vibefs_ic_ino(l);
	x->root = vibefs_ic_ino(root);
	x->d = vibefs_ic_ino(d);
	x->f = vibefs_ic_ino(f);
	x->s = vibefs_ic_ino(s);
	x->t = vibefs_ic_ino(t);
	x->sys = vibefs_le64_get(&m->mnt_fs->fs_sb.sb_orphans);
	x->subv = vibefs_le64_get(&m->mnt_fs->fs_sb.sb_subvols);
	put(l);
	put(s);
	put(f);
	put(t);
	put(d);
	put(root);
	CHECK(vibefs_unmount(m) == 0);
	quiet_report = 1;
	CHECK(fs_problems() == 0);
	CHECK(disk_inode(x->t, &di) == VIBEFS_CHK_OK &&
	    di.i_format == VIBEFS_IFMT_DIRTREE);
	CHECK(disk_inode(x->d, &di) == VIBEFS_CHK_OK &&
	    di.i_format == VIBEFS_IFMT_DIRINLINE);
}

/* The check must now find a problem and say this. */
static void
fx_expect(const char *what, const char *say)
{
	CHECK(fs_problems() > 0);
	if (!said(say)) {
		fprintf(stderr, "damage \"%s\": expected \"%s\", got:\n%s",
		    what, say, probs);
		CHECK(0);
	}
	quiet_report = 0;
	timg_close(&ti);
}

static void
pf_nlink(struct vibefs_inode *di, void *arg)
{
	vibefs_le32_set(&di->i_nlink, *(uint32_t *)arg);
}

static void
pf_parent(struct vibefs_inode *di, void *arg)
{
	vibefs_le64_set(&di->i_parent, *(uint64_t *)arg);
}

static void
pf_size(struct vibefs_inode *di, void *arg)
{
	vibefs_le64_set(&di->i_size, *(uint64_t *)arg);
}

static void
pf_blocks(struct vibefs_inode *di, void *arg)
{
	vibefs_le64_set(&di->i_blocks, vibefs_le64_get(&di->i_blocks) +
	    *(uint64_t *)arg);
}

static void
pf_wipe(struct vibefs_inode *di, void *arg)
{
	(void)arg;
	memset(&di->i_u.dir, 0, sizeof(di->i_u.dir));
}

static void
pf_used(struct vibefs_inode *di, void *arg)
{
	vibefs_le16_set(&di->i_u.dir.id_used,
	    (uint16_t)(vibefs_le16_get(&di->i_u.dir.id_used) +
	    *(unsigned *)arg));
}

enum { E_TYPE, E_INO, E_KEY, E_KEYSET, E_NAME, E_NAMELEN };

struct epatch {
	const char	*name;		/* the entry to change */
	int		what;
	uint64_t	val;
	const char	*newname;	/* E_NAME: as long as the old one */
};

/* Changes one entry of an inline directory. */
static void
pf_entry(struct vibefs_inode *di, void *arg)
{
	struct epatch *p = arg;
	struct vibefs_dirent_inline e;
	uint8_t *data = di->i_u.dir.id_data;
	unsigned count = vibefs_le16_get(&di->i_u.dir.id_count);
	unsigned pos = 0, i;

	for (i = 0; i < count; i++) {
		memcpy(&e, data + pos, sizeof(e));
		if (e.di_ent.de_namelen == strlen(p->name) &&
		    memcmp(data + pos + sizeof(e), p->name,
		    e.di_ent.de_namelen) == 0)
			break;
		pos += (unsigned)sizeof(e) + e.di_ent.de_namelen;
	}
	CHECK(i < count);
	if (i == count)
		return;
	switch (p->what) {
	case E_TYPE:
		e.di_ent.de_type = (uint8_t)p->val;
		break;
	case E_INO:
		vibefs_le64_set(&e.di_ent.de_ino, p->val);
		break;
	case E_KEY:
		vibefs_le64_set(&e.di_key, vibefs_le64_get(&e.di_key) ^
		    p->val);
		break;
	case E_KEYSET:
		vibefs_le64_set(&e.di_key, p->val);
		break;
	case E_NAME:
		memcpy(data + pos + sizeof(e), p->newname, e.di_ent.de_namelen);
		break;
	case E_NAMELEN:
		e.di_ent.de_namelen = (uint8_t)p->val;
		break;
	}
	memcpy(data + pos, &e, sizeof(e));
}

/* The key of an inline entry, as it is on the disk now. */
static uint64_t
key_of(vibefs_ino_t dir, const char *name)
{
	struct vibefs_inode di;
	struct vibefs_dirent_inline e;
	const uint8_t *data;
	unsigned count, pos = 0, i;

	CHECK(disk_inode(dir, &di) == VIBEFS_CHK_OK);
	data = di.i_u.dir.id_data;
	count = vibefs_le16_get(&di.i_u.dir.id_count);
	for (i = 0; i < count; i++) {
		memcpy(&e, data + pos, sizeof(e));
		if (e.di_ent.de_namelen == strlen(name) &&
		    memcmp(data + pos + sizeof(e), name,
		    e.di_ent.de_namelen) == 0)
			return vibefs_le64_get(&e.di_key);
		pos += (unsigned)sizeof(e) + e.di_ent.de_namelen;
	}
	CHECK(0);
	return 0;
}

/* One damage: patch an inode, expect the message. */
static void
dmg(const char *what, vibefs_ino_t ino, void (*fn)(struct vibefs_inode *,
    void *), void *arg, const char *say)
{
	patch_inode(ino, fn, arg);
	fx_expect(what, say);
}

/* One damage to the entry of a directory. */
static void
dmg_entry(const char *what, struct fx *x, const char *name, int kind,
    uint64_t val, const char *newname, const char *say)
{
	struct epatch ep;

	ep.name = name;
	ep.what = kind;
	ep.val = val;
	ep.newname = newname;
	dmg(what, x->d, pf_entry, &ep, say);
}

static void
test_damage(void)
{
	struct fx x;
	uint32_t n9 = 9, n3 = 3, n0 = 0;
	uint64_t five = 5, one = 1, par;
	unsigned plus1 = 1;

	/* Counts and sizes of directories. */
	fx_build(&x);
	dmg("directory nlink", x.d, pf_nlink, &n9, "nlink 9, expected 3");
	fx_build(&x);
	dmg("directory size", x.d, pf_size, &five, "size 5, expected 0");
	fx_build(&x);
	dmg("inline directory blocks", x.d, pf_blocks, &one,
	    "inode says 1 blocks, the tree has 0");
	fx_build(&x);
	dmg("tree directory blocks", x.t, pf_blocks, &one,
	    "blocks, the tree has");
	fx_build(&x);
	dmg("inline size", x.d, pf_used, &plus1,
	    "inline entries do not match");
	/* Files and links: count against names. */
	fx_build(&x);
	dmg("file nlink up", x.f, pf_nlink, &n3, "nlink 3, named by 2 entries");
	fx_build(&x);
	dmg("file nlink zero", x.f, pf_nlink, &n0,
	    "nlink 0, named by 2 entries");
	fx_build(&x);
	dmg("link nlink", x.ln, pf_nlink, &n3, "nlink 3, named by 1 entries");
	/* Parents. */
	fx_build(&x);
	par = x.t;
	dmg("parent of a subdirectory", x.s, pf_parent, &par, "parent");
	fx_build(&x);
	par = x.t;
	dmg("parent of the root", x.root, pf_parent, &par, "parent");
	/* Directories whose entries are gone: what they named is lost. */
	fx_build(&x);
	dmg("entries gone, file", x.d, pf_wipe, NULL,
	    "in use but not named");
	fx_build(&x);
	dmg("entries gone, subdirectory", x.d, pf_wipe, NULL,
	    "not reachable");
	/* The entries themselves. */
	fx_build(&x);
	dmg_entry("entry type", &x, "f", E_TYPE, VIBEFS_DT_DIR, NULL,
	    "type 4, inode has 8");
	fx_build(&x);
	dmg_entry("entry key", &x, "g", E_KEY, 1ull << 20, NULL,
	    "is not its hash");
	fx_build(&x);
	dmg_entry("entry to a free inode", &x, "g", E_INO,
	    100000, NULL, "not in use");
	fx_build(&x);
	dmg_entry("entry to a system inode", &x, "g", E_INO, x.sys, NULL,
	    "names a system inode");
	fx_build(&x);
	dmg_entry("directory with two names", &x, "g", E_INO, x.s, NULL,
	    "named by 2 entries");
	fx_build(&x);
	dmg_entry("slash in a name", &x, "g", E_NAME, 0, "/", "'/' or NUL");
	fx_build(&x);
	dmg_entry("dot as a name", &x, "g", E_NAME, 0, ".",
	    "entry with name");
	fx_build(&x);
	dmg_entry("key below the minimum", &x, "g", E_KEYSET, 5, NULL,
	    "key below");
	/* Same hash, so the entries are in the order they were made: f, g, s. */
	test_hash = hash_zero;
	fx_build(&x);
	dmg_entry("same name twice", &x, "g", E_NAME, 0, "f",
	    "two entries named");
	fx_build(&x);
	dmg_entry("keys out of order", &x, "f", E_KEYSET,
	    key_of(x.d, "s") + 1, NULL, "keys out of order");
	test_hash = NULL;
}

/*
 * More damage, and what the operations do when they meet it.
 */

static void
pf_count(struct vibefs_inode *di, void *arg)
{
	vibefs_le16_set(&di->i_u.dir.id_count,
	    (uint16_t)(vibefs_le16_get(&di->i_u.dir.id_count) +
	    *(unsigned *)arg));
}

/* A byte after the inline entries is not zero. */
static void
pf_tail(struct vibefs_inode *di, void *arg)
{
	unsigned used = vibefs_le16_get(&di->i_u.dir.id_used);

	(void)arg;
	CHECK(used < sizeof(di->i_u.dir.id_data));
	di->i_u.dir.id_data[used] = 0x55;
}

static void
pf_iflags(struct vibefs_inode *di, void *arg)
{
	vibefs_le32_set(&di->i_iflags, vibefs_le32_get(&di->i_iflags) |
	    *(uint32_t *)arg);
}

static void
pf_subvol(struct vibefs_inode *di, void *arg)
{
	vibefs_le32_set(&di->i_subvol, *(uint32_t *)arg);
}

static void
pf_ptrkey(struct vibefs_inode *di, void *arg)
{
	vibefs_le64_set(&di->i_u.root.ir_ptrs[0].p_key, *(uint64_t *)arg);
}

/*
 * Changes the records of a tree held in an inode, when the tree is one
 * leaf (the file system is not mounted): fn is called for each item with
 * the item and its record until it returns nonzero. The leaf is sealed
 * again.
 */
static void
patch_leaf(vibefs_ino_t ino, int (*fn)(struct vibefs_bt_item *, uint8_t *,
    void *), void *arg)
{
	struct vibefs_fs *fs;
	struct vibefs_inode di;
	struct vibefs_bt_node *n = malloc(sizeof(*n));
	const struct vibefs_hdr_btree *hb;
	vibefs_baddr_t leaf;
	unsigned count, i;
	int chk = -1, done = 0;

	CHECK(n != NULL);
	if (n == NULL)
		return;
	CHECK(vibefs_fs_open(ti.dev, (unsigned)ti.n, &fs, msg, sizeof(msg)) == 0);
	CHECK(vibefs_fs_read_inode(fs, ino, &di, &chk) == 0 &&
	    chk == VIBEFS_CHK_OK);
	CHECK(vibefs_le16_get(&di.i_u.root.ir_level) == 1 &&
	    vibefs_le16_get(&di.i_u.root.ir_count) == 1);
	leaf = vibefs_le64_get(&di.i_u.root.ir_ptrs[0].p_child);
	CHECK(vibefs_fs_read(fs, leaf, n) == 0);
	hb = (const struct vibefs_hdr_btree *)(const void *)n->bt_hdr.h_specific;
	count = vibefs_le16_get(&hb->hn_nitems);
	CHECK(count <= 336);
	for (i = 0; i < count && i < 336 && !done; i++) {
		struct vibefs_bt_item *it = &n->bt_u.items[i];
		unsigned off = vibefs_le16_get(&it->it_off);

		CHECK(off + vibefs_le16_get(&it->it_size) <= VIBEFS_META_SIZE);
		if (off + vibefs_le16_get(&it->it_size) > VIBEFS_META_SIZE)
			break;
		done = fn(it, (uint8_t *)n + off, arg);
	}
	CHECK(done);
	vibefs_hdr_seal(n, fs->fs_seed);
	CHECK(vibefs_fs_write(fs, leaf, n) == 0);
	CHECK(vibefs_fs_flush(fs) == 0);
	free(n);
	vibefs_fs_close(fs);
}

enum { LP_NAMELEN, LP_KEY };

struct leafp {
	const char	*name;
	int		what;
	uint64_t	val;
};

/* A directory record, found by name. */
static int
lp_dirent(struct vibefs_bt_item *it, uint8_t *rec, void *arg)
{
	struct leafp *p = arg;
	struct vibefs_dirent de;
	size_t nl = strlen(p->name);

	if (vibefs_le16_get(&it->it_size) != sizeof(de) + nl)
		return 0;
	if (memcmp(rec + sizeof(de), p->name, nl) != 0)
		return 0;
	memcpy(&de, rec, sizeof(de));
	if (p->what == LP_NAMELEN) {
		de.de_namelen = (uint8_t)p->val;
		memcpy(rec, &de, sizeof(de));
	} else
		vibefs_le64_set(&it->it_key, p->val);
	return 1;
}

/* The record of the subvolume with this key: another state or root. */
struct svp {
	uint64_t	key;
	int		state;
	vibefs_ino_t	root;
};

static int
lp_subvol(struct vibefs_bt_item *it, uint8_t *rec, void *arg)
{
	struct svp *p = arg;
	struct vibefs_subvol_rec sr;

	if (vibefs_le64_get(&it->it_key) != p->key)
		return 0;
	memcpy(&sr, rec, sizeof(sr));
	if (p->state != 0)
		sr.sv_state = (uint8_t)p->state;
	if (p->root != 0)
		vibefs_le64_set(&sr.sv_root, p->root);
	memcpy(rec, &sr, sizeof(sr));
	return 1;
}

/* One damage to the entry of any inline directory. */
static void
dmg_entry_in(const char *what, vibefs_ino_t dir, const char *name, int kind,
    uint64_t val, const char *newname, const char *say)
{
	struct epatch ep;

	ep.name = name;
	ep.what = kind;
	ep.val = val;
	ep.newname = newname;
	dmg(what, dir, pf_entry, &ep, say);
}

/* The check must say this and must not say that. */
static void
fx_expect_not(const char *what, const char *say, const char *not)
{
	CHECK(fs_problems() > 0);
	if (!said(say) || said(not)) {
		fprintf(stderr, "damage \"%s\": expected \"%s\" and not \"%s\","
		    " got:\n%s", what, say, not, probs);
		CHECK(0);
	}
	quiet_report = 0;
	timg_close(&ti);
}


/* Damage the inode, then the check must say this and not that. */
static void
dmg_not(const char *what, vibefs_ino_t ino, void (*fn)(struct vibefs_inode *,
    void *), void *arg, const char *say, const char *not)
{
	patch_inode(ino, fn, arg);
	fx_expect_not(what, say, not);
}

/* The names of one hash are compared by length too. */
static void
test_check_names(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *root;

	test_hash = hash_zero;
	timg_make(&ti, "dir-names2", 1, 300 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		test_hash = NULL;
		timg_close(&ti);
		return;
	}
	root = root_of(m);
	/* One is the start of another, the longer first. */
	CHECK(mk(root, "ab", FILE_MODE) == 0);
	CHECK(mk(root, "a", FILE_MODE) == 0);
	CHECK(mk(root, "abc", FILE_MODE) == 0);
	CHECK(mk(root, "b", FILE_MODE) == 0);
	CHECK(check_now(m) == 0);
	put(root);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	test_hash = NULL;
	timg_close(&ti);
}

/* Sets the key of the first item of the leaf. */
static int
lp_first_key(struct vibefs_bt_item *it, uint8_t *rec, void *arg)
{
	(void)rec;
	vibefs_le64_set(&it->it_key, *(uint64_t *)arg);
	return 1;
}

static void
test_damage2(void)
{
	struct fx x;
	struct leafp lp;
	struct epatch ep;
	uint32_t sysf = VIBEFS_IF_SYSTEM;
	uint64_t low = 5;
	unsigned plus1 = 1, plus400 = 400, minus1 = (unsigned)-1;
	unsigned minus9 = (unsigned)-9;

	/* Same hash, so the entries are in the order they were made: f, g, s. */
	test_hash = hash_zero;
	fx_build(&x);
	dmg_entry("same key twice", &x, "g", E_KEYSET, key_of(x.d, "f"), NULL,
	    "keys out of order");
	fx_build(&x);
	dmg_entry("empty name", &x, "g", E_NAMELEN, 0, NULL,
	    "entry with name \"\"");
	/* An entry more than there are: that is all that is wrong. */
	fx_build(&x);
	dmg_not("count above the entries", x.d, pf_count, &plus1,
	    "do not match", "entry with name");
	/* The last entry cut short: in its name, or in its header. */
	fx_build(&x);
	dmg("name past the end", x.d, pf_used, &minus1, "not reachable");
	fx_build(&x);
	dmg("header past the end", x.d, pf_used, &minus9, "not reachable");
	test_hash = NULL;
	/* Names. */
	fx_build(&x);
	dmg_entry_in("dotdot as a name", x.root, "ln", E_NAME, 0, "..",
	    "entry with name \"..\"");
	fx_build(&x);
	dmg_entry("NUL in a name", &x, "g", E_NAME, 0, "\0", "'/' or NUL");
	/* The same name under another hash is not the same name twice. */
	fx_build(&x);
	ep.name = "g";
	ep.what = E_NAME;
	ep.val = 0;
	ep.newname = "f";
	dmg_not("same name, other hash", x.d, pf_entry, &ep, "is not its hash",
	    "two entries named");
	/* The inline area. */
	fx_build(&x);
	dmg("SYSTEM directory", x.d, pf_iflags, &sysf, "has the SYSTEM flag");
	fx_build(&x);
	dmg("inline area too big", x.d, pf_used, &plus400, "inline area of");
	fx_build(&x);
	dmg("bytes after the entries", x.d, pf_tail, NULL,
	    "bytes after the inline entries not zero");
	/* Records of a tree. */
	fx_build(&x);
	lp.name = "t0007";
	lp.what = LP_NAMELEN;
	lp.val = 9;
	patch_leaf(x.t, lp_dirent, &lp);
	fx_expect("size of a tree record", "bad entry size");
	fx_build(&x);
	patch_leaf(x.t, lp_first_key, &low);
	patch_inode(x.t, pf_ptrkey, &low);
	fx_expect("key of a tree record", "key below");
}

/*
 * What the operations do when they meet damage: an error, never an
 * answer that is not true.
 */

static void
bad_close(struct vibefs_mount *m)
{
	CHECK(vibefs_unmount(m) == 0);
	quiet_report = 0;
	timg_close(&ti);
}

static void
test_bad_ops(void)
{
	struct fx x;
	struct vibefs_mount *m;
	struct vibefs_ic *root, *d, *t;
	struct epatch ep;
	struct leafp lp;
	struct lst l;
	unsigned minus1 = (unsigned)-1;
	int level = vibefs_user_log_level;

	vibefs_user_log_level = -1;
	/* An entry says a type that the inode does not have. */
	fx_build(&x);
	ep.name = "f";
	ep.what = E_TYPE;
	ep.val = VIBEFS_DT_DIR;
	ep.newname = NULL;
	patch_inode(x.d, pf_entry, &ep);
	CHECK(mnt(0, &m) == 0);
	if (m != NULL) {
		root = root_of(m);
		d = sub_of(root, "d");
		CHECK(lk(d, "f", NULL) == EBADMSG);
		CHECK(rm(d, "f") == EBADMSG);
		CHECK(rmd(d, "f") == EBADMSG);
		CHECK(mv(d, "f", d, "h") == EBADMSG);
		CHECK(lk(d, "g", NULL) == 0);
		put(d);
		put(root);
		bad_close(m);
	}
	/* An inline directory cut in the middle of an entry. */
	test_hash = hash_zero;
	fx_build(&x);
	patch_inode(x.d, pf_used, &minus1);
	CHECK(mnt(0, &m) == 0);
	if (m != NULL) {
		root = root_of(m);
		d = sub_of(root, "d");
		CHECK(lk(d, "zz", NULL) == EBADMSG);
		CHECK(mk(d, "zz", FILE_MODE) == EBADMSG);
		CHECK(list_dir(d, 0, &l) == EBADMSG);
		lst_free(&l);
		put(d);
		put(root);
		bad_close(m);
	}
	test_hash = NULL;
	/* A tree with a record that is not whole. */
	fx_build(&x);
	lp.name = "t0007";
	lp.what = LP_NAMELEN;
	lp.val = 9;
	patch_leaf(x.t, lp_dirent, &lp);
	CHECK(mnt(0, &m) == 0);
	if (m != NULL) {
		root = root_of(m);
		t = sub_of(root, "T");
		CHECK(lk(t, "t0007", NULL) == EBADMSG);
		CHECK(rm(t, "t0007") == EBADMSG);
		/* A list that stops short is not a list. */
		CHECK(list_dir(t, 0, &l) == EBADMSG);
		lst_free(&l);
		put(t);
		put(root);
		bad_close(m);
	}
	vibefs_user_log_level = level;
}

/* A subvolume that is not active or whose root is not a directory. */
static void
test_root_bad(void)
{
	struct fx x;
	struct svp sp;
	struct vibefs_mount *m;
	struct vibefs_ic *r = NULL;
	int level = vibefs_user_log_level;

	vibefs_user_log_level = -1;
	fx_build(&x);
	sp.key = 0;
	sp.state = VIBEFS_SUBVOL_DELETING;
	sp.root = 0;
	patch_leaf(x.subv, lp_subvol, &sp);
	CHECK(mnt(0, &m) == 0);
	if (m != NULL) {
		CHECK(vibefs_dir_root(m->mnt_ictx, 0, &r) == ENOENT && r == NULL);
		bad_close(m);
	}
	fx_build(&x);
	sp.state = 0;
	sp.root = x.f;
	patch_leaf(x.subv, lp_subvol, &sp);
	CHECK(mnt(0, &m) == 0);
	if (m != NULL) {
		CHECK(vibefs_dir_root(m->mnt_ictx, 0, &r) == EBADMSG && r == NULL);
		bad_close(m);
	}
	vibefs_user_log_level = level;
}

/*
 * Link counts that cannot move, and two subvolumes.
 */
static void
test_damage_counts(void)
{
	struct fx x;
	struct vibefs_mount *m;
	struct vibefs_ic *root, *d, *f, *t;
	uint32_t n0 = 0, nmax = UINT32_MAX, sv1 = 1;
	int level = vibefs_user_log_level;

	vibefs_user_log_level = -1;
	/* A file named twice that says it has no links: it stays at 0. */
	fx_build(&x);
	patch_inode(x.f, pf_nlink, &n0);
	CHECK(mnt(0, &m) == 0);
	if (m != NULL) {
		root = root_of(m);
		d = sub_of(root, "d");
		CHECK(lk(d, "f", &f) == 0);
		if (f != NULL) {
			CHECK(attr(f).ia_nlink == 0);
			CHECK(rm(d, "f") == 0);
			CHECK(attr(f).ia_nlink == 0);
			put(f);
		}
		put(d);
		put(root);
		bad_close(m);
	}
	/* One that says it has all the links there can be: it stays there. */
	fx_build(&x);
	patch_inode(x.f, pf_nlink, &nmax);
	CHECK(mnt(0, &m) == 0);
	if (m != NULL) {
		root = root_of(m);
		d = sub_of(root, "d");
		CHECK(lk(d, "f", &f) == 0);
		if (f != NULL) {
			CHECK(attr(f).ia_nlink == UINT32_MAX);
			CHECK(ln(d, "h", f) == EMLINK);
			/* A rename that cannot be taken back counts a link. */
			arm(m, STEP(1) | STEP(2), 0);
			CHECK(mv(d, "f", d, "h") == EIO);
			arm(m, 0, 0);
			CHECK(attr(f).ia_nlink == UINT32_MAX);
			CHECK(names(d, "f", vibefs_ic_ino(f)) &&
			    names(d, "h", vibefs_ic_ino(f)));
			CHECK(rm(d, "h") == 0);
			CHECK(attr(f).ia_nlink == UINT32_MAX - 1);
			put(f);
		}
		put(d);
		put(root);
		bad_close(m);
	}
	/* A directory in another subvolume: nothing crosses to it. */
	fx_build(&x);
	patch_inode(x.t, pf_subvol, &sv1);
	CHECK(mnt(0, &m) == 0);
	if (m != NULL) {
		root = root_of(m);
		d = sub_of(root, "d");
		t = sub_of(root, "T");
		CHECK(lk(d, "f", &f) == 0);
		if (f != NULL) {
			CHECK(ln(t, "zz", f) == EXDEV);
			CHECK(mv(d, "f", t, "zz") == EXDEV);
			CHECK(mv(t, "t0000", d, "zz") == EXDEV);
			CHECK(lk(t, "zz", NULL) == ENOENT &&
			    lk(d, "zz", NULL) == ENOENT);
			CHECK(attr(f).ia_nlink == 2);
			put(f);
		}
		put(t);
		put(d);
		put(root);
		bad_close(m);
	}
	vibefs_user_log_level = level;
}

/*
 * A random model: the operations are done on a tree of names in memory
 * and on the file system, and must give the same errors and the same
 * names, counts and parents. Directories are held open, removed while
 * held, and the file system is checked, remounted and "crashed" along
 * the way.
 */

#define MN	1500		/* nodes in the model */
#define MNAMES	26
#define MHOLD	24

enum { T_FILE, T_DIR, T_LINK, T_FIFO };

struct oent {
	int	name;
	int	node;
};

struct onode {
	int		used;
	int		type;
	unsigned	nlink;
	vibefs_ino_t	ino;
	int		parent;		/* directories */
	int		nent;
	struct oent	ent[MNAMES];
	int		held;
};

struct hold {
	int		node;
	struct vibefs_ic *ic;
};

struct model {
	struct onode	n[MN];
	struct hold	h[MHOLD];
	unsigned	nh;
	struct vibefs_mount *m;
	struct vibefs_ic *root;
	uint64_t	rng;
	unsigned	ops;
};

enum { K_CREATE, K_MKDIR, K_LINK, K_UNLINK, K_RMDIR, K_RENAME, K_NK };
enum { RS_OK, RS_NOENT, RS_EXIST, RS_NOTEMPTY, RS_INVAL, RS_TYPE, RS_NR };

/* How many operations of each kind ended each way, over all the runs. */
static unsigned mstats[K_NK][RS_NR];

static void
mnote(int kind, int error)
{
	int r;

	switch (error) {
	case 0:
		r = RS_OK;
		break;
	case ENOENT:
		r = RS_NOENT;
		break;
	case EEXIST:
		r = RS_EXIST;
		break;
	case ENOTEMPTY:
		r = RS_NOTEMPTY;
		break;
	case EINVAL:
		r = RS_INVAL;
		break;
	default:
		r = RS_TYPE;
		break;
	}
	mstats[kind][r]++;
}

static char nmtab[MNAMES][256];
static size_t nmlen[MNAMES];

static void
names_init(void)
{
	unsigned i;
	size_t len;

	for (i = 0; i < MNAMES; i++) {
		len = i < 12 ? 1 : i < 18 ? 20 : i < 22 ? 100 : i < 24 ? 255 :
		    2;
		memset(nmtab[i], 'a' + (int)(i % 26), len);
		/* Different names of one length differ in the first bytes. */
		nmtab[i][0] = (char)('a' + (int)i);
		if (len > 1)
			nmtab[i][1] = (char)('A' + (int)i);
		nmlen[i] = len;
	}
}

static uint64_t
rnd(struct model *mo, uint64_t n)
{
	uint64_t x = mo->rng;

	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	mo->rng = x;
	return (x >> 11) % n;
}

static int
mnode_new(struct model *mo, int type, vibefs_ino_t ino)
{
	int i;

	for (i = 1; i < MN; i++)
		if (!mo->n[i].used) {
			memset(&mo->n[i], 0, sizeof(mo->n[i]));
			mo->n[i].used = 1;
			mo->n[i].type = type;
			mo->n[i].nlink = type == T_DIR ? 2 : 1;
			mo->n[i].ino = ino;
			return i;
		}
	return -1;
}

static int
ment_find(const struct onode *d, int name)
{
	int i;

	for (i = 0; i < d->nent; i++)
		if (d->ent[i].name == name)
			return i;
	return -1;
}

static void
ment_add(struct onode *d, int name, int node)
{
	d->ent[d->nent].name = name;
	d->ent[d->nent].node = node;
	d->nent++;
}

static void
ment_del(struct onode *d, int name)
{
	int i = ment_find(d, name);

	CHECK(i >= 0);
	if (i >= 0)
		d->ent[i] = d->ent[--d->nent];
}

static int
mdir_empty(const struct onode *d)
{
	return d->nent == 0;
}

/* Is node a the node d, or above it? */
static int
mabove(struct model *mo, int a, int d)
{
	int n = 0;

	while (n++ < MN) {
		if (d == a)
			return 1;
		if (d == 0)
			return 0;
		d = mo->n[d].parent;
	}
	CHECK(0);
	return 0;
}

/* Frees what nobody names and nobody holds. */
static void
mreap(struct model *mo)
{
	int i;

	for (i = 1; i < MN; i++)
		if (mo->n[i].used && mo->n[i].nlink == 0 && mo->n[i].held == 0)
			mo->n[i].used = 0;
}

/* A reference to a directory of the model, or NULL if there is none. */
static struct vibefs_ic *
mgetdir(struct model *mo, int node, int *owned)
{
	struct vibefs_ic *ic = NULL, *next;
	int path[64], np = 0, i, x;
	unsigned h;

	*owned = 0;
	for (h = 0; h < mo->nh; h++)
		if (mo->h[h].node == node)
			return mo->h[h].ic;
	if (mo->n[node].nlink == 0)
		return NULL;
	/* From the root, by the names. */
	for (x = node; x != 0 && np < 64; x = mo->n[x].parent)
		path[np++] = x;
	ic = mo->root;
	vibefs_ic_ref(ic);
	for (i = np - 1; i >= 0; i--) {
		struct onode *p = &mo->n[mo->n[path[i]].parent];
		int e, k;

		e = -1;
		for (k = 0; k < p->nent; k++)
			if (p->ent[k].node == path[i])
				e = k;
		CHECK(e >= 0);
		if (e < 0 || vibefs_dir_lookup(ic, nmtab[p->ent[e].name],
		    nmlen[p->ent[e].name], &next) != 0) {
			CHECK(0);
			put(ic);
			return NULL;
		}
		put(ic);
		ic = next;
	}
	*owned = 1;
	return ic;
}

/* A node's reference, for a file: through its directory and name. */
static struct vibefs_ic *
mgetany(struct model *mo, int node)
{
	struct vibefs_ic *d, *ic = NULL;
	int owned, i, k;

	for (i = 0; i < MN; i++) {
		struct onode *p = &mo->n[i];

		if (!p->used || p->type != T_DIR || p->nlink == 0)
			continue;
		for (k = 0; k < p->nent; k++)
			if (p->ent[k].node == node) {
				d = mgetdir(mo, i, &owned);
				if (d == NULL)
					return NULL;
				CHECK(vibefs_dir_lookup(d,
				    nmtab[p->ent[k].name],
				    nmlen[p->ent[k].name], &ic) == 0);
				if (owned)
					put(d);
				return ic;
			}
	}
	return NULL;
}

/*
 * Verification.
 */

static void
mverify_dir(struct model *mo, int di, struct vibefs_ic *ic)
{
	struct onode *d = &mo->n[di];
	struct lst l;
	const struct lent *e;
	int k, nsub = 0;

	if (d->nlink == 0) {
		struct lst bad;
		int eof;

		memset(&bad, 0, sizeof(bad));
		CHECK(vibefs_dir_read(ic, 0, lst_fn, &bad, &eof) == ENOENT);
		lst_free(&bad);
		return;
	}
	CHECK(list_dir(ic, 0, &l) == 0 && lst_sane(&l));
	CHECK(l.n == (unsigned)d->nent + 2);
	for (k = 0; k < d->nent; k++) {
		const struct onode *c = &mo->n[d->ent[k].node];
		char nm[256];

		memcpy(nm, nmtab[d->ent[k].name], nmlen[d->ent[k].name]);
		nm[nmlen[d->ent[k].name]] = '\0';
		e = lst_find(&l, nm);
		CHECK(e != NULL);
		if (e != NULL) {
			CHECK(e->ino == c->ino);
			CHECK(e->type == (c->type == T_DIR ? VIBEFS_DT_DIR :
			    c->type == T_LINK ? VIBEFS_DT_LNK :
			    c->type == T_FIFO ? VIBEFS_DT_FIFO : VIBEFS_DT_REG));
		}
		if (c->type == T_DIR)
			nsub++;
	}
	CHECK(d->nlink == 2 + (unsigned)nsub);
	lst_free(&l);
}

static void
mverify(struct model *mo)
{
	int i, owned;
	struct vibefs_ic *ic;
	struct vibefs_iattr a;
	unsigned k;
	static unsigned refs[MN];

	memset(refs, 0, sizeof(refs));
	for (i = 0; i < MN; i++)
		if (mo->n[i].used && mo->n[i].type == T_DIR &&
		    mo->n[i].nlink != 0)
			for (k = 0; k < (unsigned)mo->n[i].nent; k++)
				refs[mo->n[i].ent[k].node]++;
	for (i = 0; i < MN; i++) {
		struct onode *n = &mo->n[i];

		if (!n->used)
			continue;
		if (n->type == T_DIR) {
			ic = mgetdir(mo, i, &owned);
			CHECK(ic != NULL);
			if (ic == NULL)
				continue;
			a = attr(ic);
			CHECK(a.ia_ino == n->ino && a.ia_nlink == n->nlink);
			if (n->nlink != 0)
				CHECK(a.ia_parent == mo->n[n->parent].ino ||
				    i == 0);
			mverify_dir(mo, i, ic);
			if (owned)
				put(ic);
		} else if (n->held > 0) {
			for (k = 0; k < mo->nh; k++)
				if (mo->h[k].node == i) {
					a = attr(mo->h[k].ic);
					CHECK(a.ia_nlink == n->nlink &&
					    a.ia_ino == n->ino);
				}
		}
		/* A file's count is the number of names it has. */
		if (n->type != T_DIR)
			CHECK(refs[i] == n->nlink);
	}
}

/*
 * One operation.
 */

static void
mhold(struct model *mo, int node, struct vibefs_ic *ic)
{
	if (mo->nh == MHOLD) {
		put(ic);
		return;
	}
	mo->h[mo->nh].node = node;
	mo->h[mo->nh].ic = ic;
	mo->nh++;
	mo->n[node].held++;
}

static void
mrelease(struct model *mo, unsigned k)
{
	int node = mo->h[k].node;

	put(mo->h[k].ic);
	mo->n[node].held--;
	mo->h[k] = mo->h[--mo->nh];
	mreap(mo);
}

static int
mrandom_dir(struct model *mo)
{
	int pick[MN], n = 0, i;

	for (i = 0; i < MN; i++)
		if (mo->n[i].used && mo->n[i].type == T_DIR && (i == 0 ||
		    mo->n[i].nlink != 0 || mo->n[i].held > 0))
			pick[n++] = i;
	return pick[rnd(mo, (uint64_t)n)];
}

static int
mrandom_node(struct model *mo)
{
	int pick[MN], n = 0, i;

	for (i = 1; i < MN; i++)
		if (mo->n[i].used)
			pick[n++] = i;
	return n == 0 ? -1 : pick[rnd(mo, (uint64_t)n)];
}

static void
mop_create(struct model *mo, int di, int name, int type)
{
	static const uint16_t mode[] = { VIBEFS_S_IFREG | 0644, DIR_MODE,
	    LNK_MODE, VIBEFS_S_IFIFO | 0600 };
	struct onode *d = &mo->n[di];
	struct vibefs_ic *dic, *ic = NULL;
	struct vibefs_icreate cr;
	int owned, want, got, node;

	dic = mgetdir(mo, di, &owned);
	if (dic == NULL)
		return;
	want = d->nlink == 0 ? ENOENT : ment_find(d, name) >= 0 ? EEXIST : 0;
	memset(&cr, 0, sizeof(cr));
	cr.cr_mode = mode[type];
	if (type == T_LINK)
		got = vibefs_dir_symlink(dic, nmtab[name], nmlen[name], "tgt",
		    3, &cr, &ic);
	else
		got = vibefs_dir_create(dic, nmtab[name], nmlen[name], &cr,
		    &ic);
	mnote(type == T_DIR ? K_MKDIR : K_CREATE, want);
	CHECK(got == want);
	if (got == 0 && want == 0 && ic != NULL) {
		node = mnode_new(mo, type, vibefs_ic_ino(ic));
		CHECK(node > 0);
		if (node > 0) {
			ment_add(d, name, node);
			if (type == T_DIR) {
				mo->n[node].parent = di;
				d->nlink++;
			}
			if (rnd(mo, 5) == 0)
				mhold(mo, node, ic);
			else
				put(ic);
		} else
			put(ic);
	} else if (ic != NULL)
		put(ic);
	if (owned)
		put(dic);
}

static void
mop_link(struct model *mo, int di, int name, int target)
{
	struct onode *d = &mo->n[di], *t = &mo->n[target];
	struct vibefs_ic *dic, *tic;
	int owned, want, got;

	if (t->type == T_DIR) {
		/* A directory is linked through a handle if it is held. */
		unsigned k;

		tic = NULL;
		for (k = 0; k < mo->nh; k++)
			if (mo->h[k].node == target)
				tic = mo->h[k].ic;
		if (tic == NULL)
			return;
		dic = mgetdir(mo, di, &owned);
		if (dic == NULL)
			return;
		want = d->nlink == 0 ? ENOENT : EPERM;
		got = vibefs_dir_link(dic, nmtab[name], nmlen[name], tic);
		CHECK(got == want);
		mnote(K_LINK, want);
		if (owned)
			put(dic);
		return;
	}
	tic = NULL;
	{
		unsigned k;

		for (k = 0; k < mo->nh && tic == NULL; k++)
			if (mo->h[k].node == target) {
				tic = mo->h[k].ic;
				vibefs_ic_ref(tic);
			}
	}
	if (tic == NULL)
		tic = mgetany(mo, target);
	if (tic == NULL)
		return;
	dic = mgetdir(mo, di, &owned);
	if (dic == NULL) {
		put(tic);
		return;
	}
	want = d->nlink == 0 ? ENOENT : t->nlink == 0 ? ENOENT :
	    ment_find(d, name) >= 0 ? EEXIST : 0;
	got = vibefs_dir_link(dic, nmtab[name], nmlen[name], tic);
	CHECK(got == want);
	mnote(K_LINK, want);
	if (got == 0 && want == 0) {
		ment_add(d, name, target);
		t->nlink++;
	}
	put(tic);
	if (owned)
		put(dic);
}

static void
mop_unlink(struct model *mo, int di, int name, int dirs)
{
	struct onode *d = &mo->n[di];
	struct vibefs_ic *dic;
	int owned, want, got, e, c;

	dic = mgetdir(mo, di, &owned);
	if (dic == NULL)
		return;
	e = ment_find(d, name);
	c = e >= 0 ? d->ent[e].node : -1;
	if (d->nlink == 0)
		want = ENOENT;
	else if (e < 0)
		want = ENOENT;
	else if (dirs)
		want = mo->n[c].type != T_DIR ? ENOTDIR :
		    !mdir_empty(&mo->n[c]) ? ENOTEMPTY : 0;
	else
		want = mo->n[c].type == T_DIR ? EISDIR : 0;
	got = dirs ? vibefs_dir_rmdir(dic, nmtab[name], nmlen[name]) :
	    vibefs_dir_unlink(dic, nmtab[name], nmlen[name]);
	mnote(dirs ? K_RMDIR : K_UNLINK, want);
	CHECK(got == want);
	if (got == 0 && want == 0) {
		ment_del(d, name);
		if (dirs) {
			mo->n[c].nlink = 0;
			d->nlink--;
		} else
			mo->n[c].nlink--;
		mreap(mo);
	}
	if (owned)
		put(dic);
}

static void
mop_rename(struct model *mo, int od, int on, int nd, int nn)
{
	struct onode *o = &mo->n[od], *n = &mo->n[nd];
	struct vibefs_ic *oic, *nic = NULL;
	int oowned, nowned = 0, want, got, same = od == nd;
	int se, te, s = -1, t = -1, srcdir = 0, tgtdir = 0;

	oic = mgetdir(mo, od, &oowned);
	if (oic == NULL)
		return;
	nic = same ? oic : mgetdir(mo, nd, &nowned);
	if (nic == NULL) {
		if (oowned)
			put(oic);
		return;
	}
	se = o->nlink == 0 ? -1 : ment_find(o, on);
	te = n->nlink == 0 ? -1 : ment_find(n, nn);
	if (se >= 0)
		s = o->ent[se].node;
	if (te >= 0)
		t = n->ent[te].node;
	if (o->nlink == 0 || n->nlink == 0)
		want = ENOENT;
	else if (se < 0)
		want = ENOENT;
	else if (te >= 0 && t == s)
		want = 0;
	else {
		srcdir = mo->n[s].type == T_DIR;
		want = 0;
		if (srcdir && mabove(mo, s, nd))
			want = EINVAL;
		else if (te >= 0) {
			tgtdir = mo->n[t].type == T_DIR;
			if (srcdir && !tgtdir)
				want = ENOTDIR;
			else if (!srcdir && tgtdir)
				want = EISDIR;
			else if (tgtdir && !mdir_empty(&mo->n[t]))
				want = ENOTEMPTY;
		}
	}
	got = vibefs_dir_rename(oic, nmtab[on], nmlen[on], nic, nmtab[nn],
	    nmlen[nn]);
	mnote(K_RENAME, want);
	CHECK(got == want);
	if (got == 0 && want == 0 && !(te >= 0 && t == s)) {
		if (te >= 0) {
			ment_del(n, nn);
			if (tgtdir) {
				mo->n[t].nlink = 0;
				n->nlink--;
			} else
				mo->n[t].nlink--;
		}
		ment_del(o, on);
		ment_add(n, nn, s);
		if (srcdir && !same) {
			o->nlink--;
			n->nlink++;
			mo->n[s].parent = nd;
		}
		mreap(mo);
	}
	if (nowned)
		put(nic);
	if (oowned)
		put(oic);
}

static void
mop_lookup(struct model *mo, int di, int name)
{
	struct onode *d = &mo->n[di];
	struct vibefs_ic *dic, *ic = NULL;
	int owned, e, got;

	dic = mgetdir(mo, di, &owned);
	if (dic == NULL)
		return;
	e = ment_find(d, name);
	got = vibefs_dir_lookup(dic, nmtab[name], nmlen[name], &ic);
	if (d->nlink == 0 || e < 0)
		CHECK(got == ENOENT && ic == NULL);
	else {
		CHECK(got == 0 && ic != NULL);
		if (ic != NULL) {
			CHECK(vibefs_ic_ino(ic) == mo->n[d->ent[e].node].ino);
			put(ic);
		}
	}
	if (owned)
		put(dic);
}

static void
mop_hold(struct model *mo)
{
	int node = mrandom_node(mo);
	struct vibefs_ic *ic;
	int owned;

	if (node < 0 || mo->nh == MHOLD || mo->n[node].nlink == 0)
		return;
	if (mo->n[node].type == T_DIR) {
		ic = mgetdir(mo, node, &owned);
		if (ic != NULL && owned)
			mhold(mo, node, ic);
		return;
	}
	ic = mgetany(mo, node);
	if (ic != NULL)
		mhold(mo, node, ic);
}

static void
mclose(struct model *mo)
{
	while (mo->nh > 0)
		mrelease(mo, mo->nh - 1);
}

/* Everything written, the disk checked, the file system mounted again. */
static void
mremount(struct model *mo, int crash)
{
	int i;

	if (!crash)
		mclose(mo);
	put(mo->root);
	mo->root = NULL;
	if (crash) {
		CHECK(vibefs_mount_sync(mo->m) == 0 &&
		    vibefs_mount_sync(mo->m) == 0);
		vibefs_user_log_level = VIBEFS_LOG_ERR;
		vibefs_mount_drop(mo->m);
		vibefs_user_log_level = VIBEFS_LOG_INFO;
		mo->nh = 0;
		for (i = 0; i < MN; i++) {
			mo->n[i].held = 0;
			if (i != 0 && mo->n[i].used && mo->n[i].nlink == 0)
				mo->n[i].used = 0;
		}
		CHECK(mnt(VIBEFS_MNT_FORCE, &mo->m) == 0);
	} else {
		CHECK(vibefs_unmount(mo->m) == 0);
		CHECK(fs_problems() == 0);
		CHECK(mnt(0, &mo->m) == 0);
	}
	if (mo->m == NULL)
		exit(1);
	mo->root = root_of(mo->m);
	CHECK(olist_count(mo->m) == 0);
	mverify(mo);
}

/* A name that the directory has, most of the time (any name otherwise). */
static int
mname(struct model *mo, int di, int bias)
{
	const struct onode *d = &mo->n[di];

	if (d->nent > 0 && (int)rnd(mo, 100) < bias)
		return d->ent[rnd(mo, (uint64_t)d->nent)].name;
	return (int)rnd(mo, MNAMES);
}

/* A directory chosen among the held ones that were removed, if any. */
static int
mdead_dir(struct model *mo)
{
	int pick[MHOLD], n = 0;
	unsigned k;

	for (k = 0; k < mo->nh; k++)
		if (mo->n[mo->h[k].node].type == T_DIR &&
		    mo->n[mo->h[k].node].nlink == 0)
			pick[n++] = mo->h[k].node;
	return n == 0 ? -1 : pick[rnd(mo, (uint64_t)n)];
}

/* The directory below node d, a few steps down (d itself if none). */
static int
mdescend(struct model *mo, int d)
{
	int steps = (int)rnd(mo, 3), i, k, c;

	for (i = 0; i < steps; i++) {
		for (k = 0, c = -1; k < mo->n[d].nent; k++)
			if (mo->n[mo->n[d].ent[k].node].type == T_DIR &&
			    rnd(mo, 2) == 0)
				c = mo->n[d].ent[k].node;
		if (c < 0)
			break;
		d = c;
	}
	return d;
}

static void
mstep(struct model *mo)
{
	unsigned r = (unsigned)rnd(mo, 100);
	int d1, d2, n1, n2, t;
	unsigned k, nused;

	mo->ops++;
	for (k = 0, nused = 0; k < MN; k++)
		nused += mo->n[k].used;
	d1 = rnd(mo, 6) == 0 && mdead_dir(mo) >= 0 ? mdead_dir(mo) :
	    mrandom_dir(mo);
	d2 = rnd(mo, 3) == 0 ? mrandom_dir(mo) : d1;
	n1 = mname(mo, d1, r < 31 ? 10 : 85);
	/* A directory moved into itself or below: now and then. */
	if (r >= 61 && r < 83 && rnd(mo, 4) == 0) {
		int e = ment_find(&mo->n[d1], n1);

		if (e >= 0 && mo->n[mo->n[d1].ent[e].node].type == T_DIR)
			d2 = mdescend(mo, mo->n[d1].ent[e].node);
	}
	n2 = mname(mo, d2, 50);
	/* Too many nodes: only take names away for a while. */
	if (nused > MN / 2)
		r = 41 + r % 20;
	if (r < 12)
		mop_create(mo, d1, n1, T_FILE);
	else if (r < 26)
		mop_create(mo, d1, n1, T_DIR);
	else if (r < 29)
		mop_create(mo, d1, n1, T_LINK);
	else if (r < 31)
		mop_create(mo, d1, n1, T_FIFO);
	else if (r < 41) {
		t = mrandom_node(mo);
		if (t > 0)
			mop_link(mo, d1, n1, t);
	} else if (r < 53)
		mop_unlink(mo, d1, n1, 0);
	else if (r < 61)
		mop_unlink(mo, d1, n1, 1);
	else if (r < 83)
		mop_rename(mo, d1, n1, d2, n2);
	else if (r < 90)
		mop_lookup(mo, d1, n1);
	else if (r < 95)
		mop_hold(mo);
	else if (r < 99) {
		if (mo->nh > 0) {
			k = (unsigned)rnd(mo, mo->nh);
			mrelease(mo, k);
		}
	} else if (rnd(mo, 3) == 0)
		CHECK(vibefs_mount_sync(mo->m) == 0);
	/* The directories that were touched. */
	if (mo->ops % 8 == 0) {
		struct vibefs_ic *ic;
		int owned;

		if (mo->n[d1].used) {
			ic = mgetdir(mo, d1, &owned);
			if (ic != NULL) {
				mverify_dir(mo, d1, ic);
				if (owned)
					put(ic);
			}
		}
	}
}

static void
model_run(uint64_t seed, uint64_t (*hash)(const uint8_t *, size_t),
    unsigned nops, const char *tag)
{
	struct model *mo;
	unsigned i;

	mo = calloc(1, sizeof(*mo));
	CHECK(mo != NULL);
	if (mo == NULL)
		return;
	mo->rng = seed * 0x9e3779b97f4a7c15ull + 1;
	test_hash = hash;
	names_init();
	timg_make(&ti, tag, 1, 300 * MIB, 0);
	CHECK(mnt(0, &mo->m) == 0);
	if (mo->m == NULL) {
		timg_close(&ti);
		free(mo);
		return;
	}
	mo->root = root_of(mo->m);
	mo->n[0].used = 1;
	mo->n[0].type = T_DIR;
	mo->n[0].nlink = 2;
	mo->n[0].ino = vibefs_ic_ino(mo->root);
	mo->n[0].parent = 0;
	for (i = 0; i < nops; i++) {
		mstep(mo);
		if (i % 250 == 249)
			mverify(mo);
		if (i % 700 == 699)
			CHECK(check_now(mo->m) == 0);
		if (i % 1500 == 1499)
			mremount(mo, (i / 1500) % 2);
	}
	mverify(mo);
	mclose(mo);
	CHECK(check_now(mo->m) == 0);
	/* Take everything out: the disk has what it had. */
	put(mo->root);
	CHECK(vibefs_unmount(mo->m) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
	test_hash = NULL;
	free(mo);
}

static void
test_model(void)
{
	model_run(1, NULL, 6000, "dir-model1");
	model_run(2, hash_len, 6000, "dir-model2");
	model_run(3, hash_two, 6000, "dir-model3");
	model_run(4, hash_zero, 6000, "dir-model4");
	model_run(5, NULL, 6000, "dir-model5");
	/* Every kind of operation must have done and failed in each way. */
	CHECK(mstats[K_CREATE][RS_OK] > 100 && mstats[K_CREATE][RS_EXIST] > 20);
	CHECK(mstats[K_MKDIR][RS_OK] > 100 && mstats[K_MKDIR][RS_EXIST] > 20);
	CHECK(mstats[K_CREATE][RS_NOENT] > 0 && mstats[K_MKDIR][RS_NOENT] > 0);
	CHECK(mstats[K_LINK][RS_OK] > 50 && mstats[K_LINK][RS_EXIST] > 5 &&
	    mstats[K_LINK][RS_TYPE] > 5);
	CHECK(mstats[K_UNLINK][RS_OK] > 100 && mstats[K_UNLINK][RS_NOENT] > 20 &&
	    mstats[K_UNLINK][RS_TYPE] > 5);
	CHECK(mstats[K_RMDIR][RS_OK] > 20 && mstats[K_RMDIR][RS_NOTEMPTY] > 5 &&
	    mstats[K_RMDIR][RS_TYPE] > 5);
	CHECK(mstats[K_RENAME][RS_OK] > 200 && mstats[K_RENAME][RS_NOENT] > 50 &&
	    mstats[K_RENAME][RS_NOTEMPTY] > 5 && mstats[K_RENAME][RS_INVAL] > 3 &&
	    mstats[K_RENAME][RS_TYPE] > 10);
	if (getenv("VIBEFS_TEST_VERBOSE") != NULL) {
		unsigned a, b;

		for (a = 0; a < K_NK; a++) {
			for (b = 0; b < RS_NR; b++)
				printf(" %6u", mstats[a][b]);
			printf("\n");
		}
	}
}

/*
 * Threads. One test has each thread work on names of its own in one
 * directory, so that the end state is known; the other lets them fight
 * over the same names and directories, moving directories into each
 * other, with files held open, while readers list the directories.
 */

#define TH_N		4
#define TH_NAMES	400

struct tw {
	vibefs_thread_t	t;
	struct vibefs_ic *dir;
	unsigned	id;
	unsigned	errors;
	uint64_t	rs;
	/* What is expected to be left: one flag per name made. */
	unsigned char	left[TH_NAMES];
};

static void
tname(char *buf, size_t n, unsigned id, unsigned i, int moved)
{
	snprintf(buf, n, "%c%u_%05u", moved ? 'm' : 't', id, i);
}

static int
tmk(struct tw *w, const char *name, uint16_t mode)
{
	struct vibefs_icreate cr;
	struct vibefs_ic *ic = NULL;
	int error;

	memset(&cr, 0, sizeof(cr));
	cr.cr_mode = mode;
	error = vibefs_dir_create(w->dir, name, strlen(name), &cr, &ic);
	if (error == 0 && ic != NULL)
		error = vibefs_ic_put(ic);
	return error;
}

/* Makes, renames, links and unlinks names of its own, all in one directory. */
static void
own_worker(void *arg)
{
	struct tw *w = arg;
	char a[24], b[24];
	unsigned i;
	int e;

	for (i = 0; i < TH_NAMES; i++) {
		tname(a, sizeof(a), w->id, i, 0);
		if (tmk(w, a, i % 7 == 0 ? DIR_MODE : FILE_MODE) != 0)
			w->errors++;
		w->left[i] = 1;
	}
	/* Every second one moves to another name, in the same directory. */
	for (i = 0; i < TH_NAMES; i += 2) {
		tname(a, sizeof(a), w->id, i, 0);
		tname(b, sizeof(b), w->id, i, 1);
		if (vibefs_dir_rename(w->dir, a, strlen(a), w->dir, b,
		    strlen(b)) != 0)
			w->errors++;
		w->left[i] = 2;
	}
	/* Every third is removed, whatever name it has now. */
	for (i = 0; i < TH_NAMES; i += 3) {
		tname(a, sizeof(a), w->id, i, w->left[i] == 2);
		e = i % 7 == 0 ? vibefs_dir_rmdir(w->dir, a, strlen(a)) :
		    vibefs_dir_unlink(w->dir, a, strlen(a));
		if (e != 0)
			w->errors++;
		w->left[i] = 0;
	}
	/* Names are reused: the removed ones come back as files. */
	for (i = 0; i < TH_NAMES; i += 6) {
		tname(a, sizeof(a), w->id, i, 0);
		if (tmk(w, a, FILE_MODE) != 0)
			w->errors++;
		w->left[i] = 1;
	}
}

static void
test_threads_own(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *root, *d, *ic;
	struct tw ws[TH_N];
	struct lst l;
	unsigned i, j, want = 0;
	char nm[24];

	timg_make(&ti, "dir-thr1", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	root = root_of(m);
	d = mkd(root, "d");
	for (i = 0; i < TH_N; i++) {
		memset(&ws[i], 0, sizeof(ws[i]));
		ws[i].dir = d;
		ws[i].id = i;
	}
	for (i = 0; i < TH_N; i++)
		CHECK(vibefs_thread_create(&ws[i].t, own_worker, &ws[i],
		    "dir-own") == 0);
	for (i = 0; i < TH_N; i++)
		vibefs_thread_join(&ws[i].t);
	CHECK(list_dir(d, 0, &l) == 0 && lst_sane(&l));
	for (i = 0; i < TH_N; i++) {
		CHECK(ws[i].errors == 0);
		for (j = 0; j < TH_NAMES; j++) {
			if (ws[i].left[j] == 0)
				continue;
			want++;
			tname(nm, sizeof(nm), i, j, ws[i].left[j] == 2);
			CHECK(lst_find(&l, nm) != NULL);
			CHECK(lk(d, nm, &ic) == 0);
			if (ic != NULL) {
				/* Made as directories, but not those made again. */
				CHECK(attr(ic).ia_nlink == (j % 7 == 0 &&
				    j % 6 != 0 ? 2 : 1));
				put(ic);
			}
		}
	}
	CHECK(l.n == want + 2);
	lst_free(&l);
	CHECK(fmt_of(d) == VIBEFS_IFMT_DIRTREE);
	put(d);
	CHECK(check_now(m) == 0);
	put(root);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

/*
 * Everything at once.
 */

#define FW_DIRS		4
#define FW_OPS		2500
#define FW_HELD		4

struct fw {
	vibefs_thread_t	t;
	struct vibefs_ic *dirs[FW_DIRS];
	struct vibefs_ic *held[FW_HELD];
	unsigned	errors;
	unsigned	lstbad;
	unsigned	last;
	uint64_t	rs;
};

static uint64_t
frnd(struct fw *w, uint64_t n)
{
	w->rs = w->rs * 6364136223846793005ull + 1442695040888963407ull;
	return (w->rs >> 33) % n;
}

/* Errors that a race may give: others are bugs. */
static int
fight_ok(int error)
{
	switch (error) {
	case 0:
	case ENOENT:
	case EEXIST:
	case ENOTEMPTY:
	case EINVAL:
	case EISDIR:
	case ENOTDIR:
	case EPERM:
		return 1;
	}
	return 0;
}

static void
fight_worker(void *arg)
{
	struct fw *w = arg;
	char a[8], b[8];
	struct vibefs_ic *d1, *d2, *x;
	struct vibefs_icreate cr;
	unsigned i, k;
	int error;

	for (i = 0; i < FW_OPS; i++) {
		d1 = w->dirs[frnd(w, FW_DIRS)];
		d2 = w->dirs[frnd(w, FW_DIRS)];
		snprintf(a, sizeof(a), "n%u", (unsigned)frnd(w, 8));
		snprintf(b, sizeof(b), "n%u", (unsigned)frnd(w, 8));
		x = NULL;
		switch (frnd(w, 12)) {
		case 0:
		case 1:
			memset(&cr, 0, sizeof(cr));
			cr.cr_mode = FILE_MODE;
			error = vibefs_dir_create(d1, a, strlen(a), &cr, &x);
			break;
		case 2:
		case 3:
			memset(&cr, 0, sizeof(cr));
			cr.cr_mode = DIR_MODE;
			error = vibefs_dir_create(d1, a, strlen(a), &cr, &x);
			break;
		case 4:
			error = vibefs_dir_unlink(d1, a, strlen(a));
			break;
		case 5:
			error = vibefs_dir_rmdir(d1, a, strlen(a));
			break;
		case 6:
		case 7:
		case 8:
			error = vibefs_dir_rename(d1, a, strlen(a), d2, b,
			    strlen(b));
			break;
		case 9:
			error = vibefs_dir_lookup(d1, a, strlen(a), &x);
			/* A hard link to it (a directory is refused). */
			if (error == 0 && x != NULL) {
				error = vibefs_dir_link(d2, b, strlen(b), x);
				if (error == EEXIST || error == ENOENT)
					error = 0;
			}
			break;
		case 10: {
			struct lst l;

			error = list_dir(d1, 3, &l);
			if (error == 0 && !lst_sane(&l))
				w->lstbad++;
			lst_free(&l);
			break;
		}
		default:
			error = 0;
			break;
		}
		if (!fight_ok(error)) {
			w->errors++;
			w->last = (unsigned)error;
		}
		/* Hold what came back for a while: files die while open. */
		if (x != NULL) {
			k = (unsigned)frnd(w, FW_HELD);
			if (frnd(w, 3) == 0 && w->held[k] == NULL)
				w->held[k] = x;
			else if (vibefs_ic_put(x) != 0)
				w->errors++;
		}
		if (frnd(w, 6) == 0) {
			k = (unsigned)frnd(w, FW_HELD);
			if (w->held[k] != NULL) {
				if (vibefs_ic_put(w->held[k]) != 0)
					w->errors++;
				w->held[k] = NULL;
			}
		}
	}
	for (k = 0; k < FW_HELD; k++)
		if (w->held[k] != NULL) {
			if (vibefs_ic_put(w->held[k]) != 0)
				w->errors++;
			w->held[k] = NULL;
		}
}

static void
test_threads_fight(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *root, *dirs[FW_DIRS];
	struct fw ws[6];
	char nm[8];
	unsigned i, j;

	timg_make(&ti, "dir-thr2", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	root = root_of(m);
	for (i = 0; i < FW_DIRS; i++) {
		snprintf(nm, sizeof(nm), "d%u", i);
		dirs[i] = mkd(root, nm);
	}
	for (i = 0; i < 6; i++) {
		memset(&ws[i], 0, sizeof(ws[i]));
		ws[i].rs = 77 + i * 1000003;
		for (j = 0; j < FW_DIRS; j++)
			ws[i].dirs[j] = dirs[j];
	}
	for (i = 0; i < 6; i++)
		CHECK(vibefs_thread_create(&ws[i].t, fight_worker, &ws[i],
		    "dir-fight") == 0);
	for (i = 0; i < 6; i++) {
		vibefs_thread_join(&ws[i].t);
		if (ws[i].errors != 0)
			fprintf(stderr, "fight: thread %u: %u errors, last %u\n",
			    i, ws[i].errors, ws[i].last);
		CHECK(ws[i].errors == 0 && ws[i].lstbad == 0);
	}
	for (i = 0; i < FW_DIRS; i++)
		put(dirs[i]);
	CHECK(check_now(m) == 0);
	put(root);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

/*
 * Directories moved into each other: whatever the order, there is no
 * loop, so that every directory can still be reached from the root.
 */

struct cw {
	vibefs_thread_t	t;
	struct vibefs_ic *root;
	struct vibefs_ic *dirs[3];
	unsigned	id;
	unsigned	errors;
};

static void
cycle_worker(void *arg)
{
	struct cw *w = arg;
	static const char *const nm[3] = { "a", "b", "c" };
	unsigned i, x, y;
	int e;

	for (i = 0; i < 1500; i++) {
		x = (i + w->id) % 3;
		y = (i * 7 + w->id * 5) % 3;
		/* Each of a, b, c is under the root or under another one. */
		e = vibefs_dir_rename(w->root, nm[x], 1, w->dirs[y], nm[x], 1);
		if (e != 0 && e != ENOENT && e != EINVAL && e != EEXIST &&
		    e != ENOTEMPTY)
			w->errors++;
		e = vibefs_dir_rename(w->dirs[y], nm[x], 1, w->root, nm[x], 1);
		if (e != 0 && e != ENOENT && e != EINVAL && e != EEXIST &&
		    e != ENOTEMPTY)
			w->errors++;
		e = vibefs_dir_rename(w->dirs[x], nm[y], 1, w->dirs[y],
		    nm[x], 1);
		if (e != 0 && e != ENOENT && e != EINVAL && e != EEXIST &&
		    e != ENOTEMPTY)
			w->errors++;
	}
}

static void
test_threads_cycle(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *root;
	struct cw ws[4];
	unsigned i, j;
	static const char *const nm[3] = { "a", "b", "c" };

	timg_make(&ti, "dir-thr3", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	root = root_of(m);
	for (i = 0; i < 4; i++) {
		memset(&ws[i], 0, sizeof(ws[i]));
		ws[i].root = root;
		ws[i].id = i;
	}
	for (j = 0; j < 3; j++) {
		struct vibefs_ic *d = mkd(root, nm[j]);

		for (i = 0; i < 4; i++)
			ws[i].dirs[j] = d;
	}
	for (i = 0; i < 4; i++)
		CHECK(vibefs_thread_create(&ws[i].t, cycle_worker, &ws[i],
		    "dir-cycle") == 0);
	for (i = 0; i < 4; i++) {
		vibefs_thread_join(&ws[i].t);
		CHECK(ws[i].errors == 0);
	}
	for (j = 0; j < 3; j++)
		put(ws[0].dirs[j]);
	CHECK(check_now(m) == 0);
	put(root);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

static void
test_threads(void)
{
	test_threads_own();
	test_threads_fight();
	test_threads_cycle();
}

int
main(void)
{
	test_root();
	test_names();
	test_types();
	test_tree();
	test_collide();
	test_seqfull();
	test_readdir();
	test_rename_files();
	test_rename_dirs();
	test_rename_formats();
	test_rename_collide();
	test_unlink();
	test_readonly();
	test_link();
	test_enospc();
	test_eio();
	test_back();
	test_undo();
	test_undo_dir();
	test_xmount();
	test_damage();
	test_check_names();
	test_damage2();
	test_bad_ops();
	test_root_bad();
	test_damage_counts();
	test_model();
	test_threads();
	return TEST_DONE("test_dir");
}
