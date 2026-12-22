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
 * The operations layer (vibefs_vfs.h): every operation with the errors
 * the order of its checks gives, permissions with owner, group,
 * supplementary groups and the superuser, the sticky bit, the flags
 * immutable and append-only, setuid and setgid, setattr rules, open
 * files and files deleted while open, appends, limits (names, links,
 * file size), NFS file handles, statvfs, the access time policy, and the
 * read-only state of a failed disk (R30) with what must survive it.
 * Every file system a test leaves is checked with vibefs_check.
 */

#include <sys/stat.h>

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "vibefs_alloc.h"
#include "vibefs_check.h"
#include "vibefs_dir.h"
#include "vibefs_fsread.h"
#include "vibefs_inode.h"
#include "vibefs_inode_priv.h"
#include "vibefs_meta.h"
#include "vibefs_mount.h"
#include "vibefs_vfs.h"

#include "vibefs_test.h"
#include "vibefs_testimg.h"

#define MS		1000000ull
#define MIB		(1ull << 20)
#define BS		4096u
#define NOID		((uint32_t)-1)

static const uint8_t host[16] = { 0xa1, 0xa2, 0xa3, 0xa4, 5, 6, 7, 8,
    9, 10, 11, 12, 13, 14, 15, 16 };

static const uint32_t alice_groups[2] = { 2000, 2001 };
static const struct vibefs_cred ROOT = { 0, 0, NULL, 0, 1 };
static const struct vibefs_cred ALICE = { 1000, 1000, alice_groups, 2, 0 };
static const struct vibefs_cred BOB = { 1001, 1001, NULL, 0, 0 };
/* Carol's main group is one of Alice's supplementary groups. */
static const struct vibefs_cred CAROL = { 1002, 2000, NULL, 0, 0 };

static struct timg ti;
static char msg[256];
static struct vibefs_vfs *V;

static int vm_discard;	/* mount option discard */

static int
vmount_on(struct timg *t, int mflags, int vflags, struct vibefs_vfs **vp)
{
	struct vibefs_mount_args a;
	struct vibefs_vfs_args va;
	int error;

	vibefs_mount_defaults(&a);
	a.ma_flags = mflags;
	a.ma_discard = vm_discard;
	a.ma_writeback_ns = 3600000 * MS;
	a.ma_host_id = host;
	a.ma_host_name = "host-a";
	memset(&va, 0, sizeof(va));
	va.va_flags = vflags;
	*vp = NULL;
	error = vibefs_vfs_mount(t->dev, (unsigned)t->n, &a, &va, vp, msg,
	    sizeof(msg));
	if (error != 0)
		fprintf(stderr, "mount: %s\n", msg);
	return error;
}

static int
vmount(int mflags, int vflags)
{
	return vmount_on(&ti, mflags, vflags, &V);
}

static unsigned probs_n;

static void
report(void *arg, const char *problem)
{
	unsigned *n = arg;

	(*n)++;
	fprintf(stderr, "check: %s\n", problem);
}

/* Problems vibefs_check finds on the disks; -1 if it cannot check. */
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

static void
settle(void)
{
	CHECK(vibefs_vfs_sync(V) == 0);
	CHECK(vibefs_vfs_sync(V) == 0);
}

/* Unmounts, and the disks are consistent. */
static void
vunmount(void)
{
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(fs_problems() == 0);
}

/*
 * Short names for what the tests do.
 */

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

static int
Lk(const struct vibefs_cred *cr, struct vibefs_ic *dir, const char *name,
    struct vibefs_ic **np)
{
	struct vibefs_ic *n = NULL;
	int error = vibefs_vfs_lookup(V, cr, dir, name, strlen(name), &n);

	CHECK((error == 0) == (n != NULL));
	if (np != NULL)
		*np = n;
	else
		P(n);
	return error;
}

static struct vibefs_ic *
Look(const struct vibefs_cred *cr, struct vibefs_ic *dir, const char *name)
{
	struct vibefs_ic *n = NULL;

	CHECK(Lk(cr, dir, name, &n) == 0);
	return n;
}

static int
Cr(const struct vibefs_cred *cr, struct vibefs_ic *dir, const char *name,
    uint16_t mode, struct vibefs_ic **np)
{
	struct vibefs_ic *n = NULL;
	int error = vibefs_vfs_create(V, cr, dir, name, strlen(name), mode, &n);

	CHECK((error == 0) == (n != NULL));
	if (np != NULL)
		*np = n;
	else
		P(n);
	return error;
}

static int
Md(const struct vibefs_cred *cr, struct vibefs_ic *dir, const char *name,
    uint16_t mode, struct vibefs_ic **np)
{
	struct vibefs_ic *n = NULL;
	int error = vibefs_vfs_mkdir(V, cr, dir, name, strlen(name), mode, &n);

	CHECK((error == 0) == (n != NULL));
	if (np != NULL)
		*np = n;
	else
		P(n);
	return error;
}

static int
Un(const struct vibefs_cred *cr, struct vibefs_ic *dir, const char *name)
{
	return vibefs_vfs_unlink(V, cr, dir, name, strlen(name));
}

static int
Rd(const struct vibefs_cred *cr, struct vibefs_ic *dir, const char *name)
{
	return vibefs_vfs_rmdir(V, cr, dir, name, strlen(name));
}

static int
Mv(const struct vibefs_cred *cr, struct vibefs_ic *od, const char *on,
    struct vibefs_ic *nd, const char *nn)
{
	return vibefs_vfs_rename(V, cr, od, on, strlen(on), nd, nn,
	    strlen(nn));
}

static int
Ln(const struct vibefs_cred *cr, struct vibefs_ic *dir, const char *name,
    struct vibefs_ic *t)
{
	return vibefs_vfs_link(V, cr, dir, name, strlen(name), t);
}

static struct vibefs_vattr
At(struct vibefs_ic *n)
{
	struct vibefs_vattr a;

	vibefs_vfs_getattr(V, n, &a);
	return a;
}

/* A directory made by the superuser and given to uid:gid with mode. */
static struct vibefs_ic *
mkdir_for(struct vibefs_ic *parent, const char *name, uint32_t uid,
    uint32_t gid, uint16_t mode)
{
	struct vibefs_ic *d = NULL;
	struct vibefs_vsetattr sa;

	CHECK(Md(&ROOT, parent, name, 0755, &d) == 0);
	if (d == NULL)
		exit(1);
	memset(&sa, 0, sizeof(sa));
	sa.sa_mask = VIBEFS_VA_UID | VIBEFS_VA_GID | VIBEFS_VA_MODE;
	sa.sa_uid = uid;
	sa.sa_gid = gid;
	sa.sa_mode = mode;
	CHECK(vibefs_vfs_setattr(V, &ROOT, d, &sa) == 0);
	return d;
}

static int
Chmod(const struct vibefs_cred *cr, struct vibefs_ic *n, uint16_t mode)
{
	struct vibefs_vsetattr sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_mask = VIBEFS_VA_MODE;
	sa.sa_mode = mode;
	return vibefs_vfs_setattr(V, cr, n, &sa);
}

static int
Chown(const struct vibefs_cred *cr, struct vibefs_ic *n, uint32_t uid,
    uint32_t gid)
{
	struct vibefs_vsetattr sa;

	memset(&sa, 0, sizeof(sa));
	if (uid != NOID)
		sa.sa_mask |= VIBEFS_VA_UID;
	if (gid != NOID)
		sa.sa_mask |= VIBEFS_VA_GID;
	sa.sa_uid = uid;
	sa.sa_gid = gid;
	return vibefs_vfs_setattr(V, cr, n, &sa);
}

static int
Flags(const struct vibefs_cred *cr, struct vibefs_ic *n, uint32_t flags)
{
	struct vibefs_vsetattr sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_mask = VIBEFS_VA_FLAGS;
	sa.sa_flags = flags;
	return vibefs_vfs_setattr(V, cr, n, &sa);
}

static int
Trunc(const struct vibefs_cred *cr, struct vibefs_ic *n, uint64_t size)
{
	struct vibefs_vsetattr sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_mask = VIBEFS_VA_SIZE;
	sa.sa_size = size;
	return vibefs_vfs_setattr(V, cr, n, &sa);
}

static int
Open(const struct vibefs_cred *cr, struct vibefs_ic *n, unsigned fl,
    struct vibefs_vfile **fp)
{
	struct vibefs_vfile *f = NULL;
	int error = vibefs_vfs_open(V, cr, n, fl, &f);

	CHECK((error == 0) == (f != NULL));
	if (fp != NULL)
		*fp = f;
	else if (f != NULL)
		CHECK(vibefs_vfs_close(V, f) == 0);
	return error;
}

static void
Close(struct vibefs_vfile *f)
{
	if (f != NULL)
		CHECK(vibefs_vfs_close(V, f) == 0);
}

/* Writes all of s at off through a fresh open file. */
static int
put_data(const struct vibefs_cred *cr, struct vibefs_ic *n, int64_t off,
    const void *buf, size_t len)
{
	struct vibefs_vfile *f;
	size_t d = 0;
	int error;

	error = Open(cr, n, VIBEFS_OPEN_WRITE, &f);
	if (error != 0)
		return error;
	error = vibefs_vfs_write(V, cr, f, off, buf, len, 0, &d);
	if (error == 0 && d != len)
		error = EIO;
	Close(f);
	return error;
}

static int
get_data(struct vibefs_ic *n, int64_t off, void *buf, size_t len,
    size_t *got)
{
	struct vibefs_vfile *f;
	int error;

	error = Open(&ROOT, n, VIBEFS_OPEN_READ, &f);
	if (error != 0)
		return error;
	error = vibefs_vfs_read(V, f, off, buf, len, got);
	Close(f);
	return error;
}

static int
reads_as(struct vibefs_ic *n, const char *s)
{
	char buf[256];
	size_t got = 0, l = strlen(s);

	if (l > sizeof(buf))
		return 0;
	return get_data(n, 0, buf, sizeof(buf), &got) == 0 && got == l &&
	    memcmp(buf, s, l) == 0;
}

static struct vibefs_ic *
mkfile(const struct vibefs_cred *cr, struct vibefs_ic *dir, const char *name,
    uint16_t mode, const char *data)
{
	struct vibefs_ic *n = NULL;
	int e = Cr(cr, dir, name, mode, &n);

	CHECK(e == 0);
	if (n == NULL) {
		fprintf(stderr, "mkfile %s: errno %d\n", name, e);
		exit(1);
	}
	if (data != NULL)
		CHECK(put_data(cr, n, 0, data, strlen(data)) == 0);
	return n;
}

static uint64_t
free_blocks(void)
{
	struct vibefs_alloc_stats st;

	vibefs_alloc_get_stats(vibefs_vfs_mount_of(V)->mnt_alloc, &st);
	return st.as_free_blocks;
}

static void
new_image(const char *tag, int n, uint64_t mib)
{
	timg_make(&ti, tag, n, mib * MIB, 0);
}

/* Starts a test: an image and a mount. */
static struct vibefs_ic *
begin(const char *tag, int vflags)
{
	struct vibefs_ic *root;

	new_image(tag, 1, 300);
	CHECK(vmount(0, vflags) == 0);
	if (V == NULL)
		exit(1);
	root = root_node();
	/* Everyone may use the root directory, so tests can make files in it. */
	CHECK(Chmod(&ROOT, root, 0777) == 0);
	return root;
}

static void
end(struct vibefs_ic *root)
{
	P(root);
	vunmount();
	timg_close(&ti);
}

/*
 * Tests.
 */

/* Every kind of file, its attributes, readdir, lookup of . and .. */
static int
names_fn(void *arg, const struct vibefs_dirent_info *di)
{
	unsigned *n = arg;

	(void)di;
	(*n)++;
	return 0;
}

static void
test_basic(void)
{
	struct vibefs_ic *root = begin("vfs-basic", 0), *n, *d, *l, *p;
	struct vibefs_vattr a, b;
	struct vibefs_vstat s;
	char buf[64];
	size_t len;
	unsigned cnt = 0;
	int eof;

	a = At(root);
	CHECK((a.va_mode & VIBEFS_S_IFMT) == VIBEFS_S_IFDIR);
	CHECK(a.va_type == VIBEFS_DT_DIR && a.va_nlink == 2);
	CHECK(a.va_size == 4096 && a.va_blksize == 4096);
	n = mkfile(&ALICE, root, "f", 0640, "hello");
	a = At(n);
	CHECK(a.va_mode == (VIBEFS_S_IFREG | 0640) && a.va_nlink == 1);
	CHECK(a.va_uid == 1000 && a.va_gid == 1000 && a.va_size == 5);
	CHECK(a.va_type == VIBEFS_DT_REG && a.va_flags == 0);
	CHECK(a.va_atime.ts_sec != 0 && a.va_btime.ts_sec != 0);
	CHECK(reads_as(n, "hello"));
	CHECK(vibefs_vfs_ino(n) == a.va_ino && a.va_subvol == 0);
	d = NULL;
	CHECK(Md(&ALICE, root, "d", 0750, &d) == 0 && d != NULL);
	b = At(d);
	CHECK(b.va_mode == (VIBEFS_S_IFDIR | 0750) && b.va_nlink == 2);
	CHECK(At(root).va_nlink == 3);
	/* Symbolic link: size is the target, mode 0777. */
	l = NULL;
	CHECK(vibefs_vfs_symlink(V, &ALICE, root, "l", 1, "target", 6, &l) ==
	    0 && l != NULL);
	b = At(l);
	CHECK(b.va_mode == (VIBEFS_S_IFLNK | 0777) && b.va_size == 6);
	CHECK(vibefs_vfs_readlink(V, l, buf, sizeof(buf), &len) == 0 &&
	    len == 6 && memcmp(buf, "target", 6) == 0);
	CHECK(vibefs_vfs_readlink(V, l, buf, 3, &len) == 0 && len == 3 &&
	    memcmp(buf, "tar", 3) == 0);
	CHECK(vibefs_vfs_readlink(V, n, buf, sizeof(buf), &len) == EINVAL);
	P(l);
	/* A link made with a mode (the BSDs apply the umask): only 0777. */
	l = NULL;
	CHECK(vibefs_vfs_symlink_mode(V, &ALICE, root, "lm", 2, "target", 6,
	    07750, &l) == 0 && l != NULL);
	CHECK(At(l).va_mode == (VIBEFS_S_IFLNK | 0750));
	P(l);
	CHECK(vibefs_vfs_unlink(V, &ALICE, root, "lm", 2) == 0);
	/* Devices, FIFO, socket. */
	CHECK(vibefs_vfs_mknod(V, &ROOT, root, "c", 1, VIBEFS_S_IFCHR, 0600,
	    7, 9, &p) == 0);
	b = At(p);
	CHECK(b.va_mode == (VIBEFS_S_IFCHR | 0600) && b.va_rdev_major == 7 &&
	    b.va_rdev_minor == 9 && b.va_uid == 0);
	P(p);
	CHECK(vibefs_vfs_mknod(V, &ROOT, root, "b", 1, VIBEFS_S_IFBLK, 0600,
	    8, 1, &p) == 0);
	P(p);
	CHECK(vibefs_vfs_mknod(V, &ALICE, root, "cx", 2, VIBEFS_S_IFCHR, 0600,
	    1, 1, &p) == EPERM && p == NULL);
	CHECK(vibefs_vfs_mknod(V, &ALICE, root, "bx", 2, VIBEFS_S_IFBLK, 0600,
	    8, 2, &p) == EPERM && p == NULL);
	CHECK(Lk(&ROOT, root, "bx", NULL) == ENOENT);
	CHECK(Lk(&ROOT, root, "cx", NULL) == ENOENT);
	CHECK(vibefs_vfs_mknod(V, &ALICE, root, "p", 1, VIBEFS_S_IFIFO, 0600,
	    0, 0, &p) == 0);
	P(p);
	CHECK(vibefs_vfs_mknod(V, &ROOT, root, "s", 1, VIBEFS_S_IFSOCK, 0600,
	    0, 0, &p) == 0);
	P(p);
	CHECK(vibefs_vfs_mknod(V, &ROOT, root, "r", 1, VIBEFS_S_IFREG, 0600,
	    0, 0, &p) == 0);
	P(p);
	CHECK(vibefs_vfs_mknod(V, &ROOT, root, "x", 1, VIBEFS_S_IFDIR, 0600,
	    0, 0, &p) == EINVAL && p == NULL);
	CHECK(vibefs_vfs_mknod(V, &ROOT, root, "x", 1, VIBEFS_S_IFLNK, 0600,
	    0, 0, &p) == EINVAL);
	CHECK(vibefs_vfs_mknod(V, &ROOT, root, "x", 1, VIBEFS_S_IFIFO, 0600,
	    1, 0, &p) == EINVAL);
	/* readdir sees everything (root reads). */
	CHECK(vibefs_vfs_readdir(V, &ROOT, root, 0, names_fn, &cnt, &eof) ==
	    0 && eof && cnt == 2 + 8);
	/* . and .. */
	p = Look(&ALICE, d, "..");
	CHECK(vibefs_vfs_ino(p) == vibefs_vfs_ino(root));
	P(p);
	p = Look(&ROOT, root, "..");
	CHECK(vibefs_vfs_ino(p) == vibefs_vfs_ino(root));
	P(p);
	p = Look(&ROOT, d, ".");
	CHECK(vibefs_vfs_ino(p) == vibefs_vfs_ino(d));
	P(p);
	/* Not a directory, no such name. */
	CHECK(Lk(&ROOT, n, "x", NULL) == ENOTDIR);
	CHECK(Lk(&ROOT, root, "nothing", NULL) == ENOENT);
	CHECK(Cr(&ROOT, n, "x", 0644, NULL) == ENOTDIR);
	CHECK(Cr(&ROOT, root, "f", 0644, NULL) == EEXIST);
	CHECK(Cr(&ROOT, root, ".", 0644, NULL) == EEXIST);
	CHECK(Cr(&ROOT, root, "..", 0644, NULL) == EEXIST);
	CHECK(Md(&ROOT, root, "d", 0755, NULL) == EEXIST);
	/* statvfs is there. */
	vibefs_vfs_statvfs(V, &s);
	CHECK(s.vs_blocks > 0 && s.vs_namemax == 255);
	P(n);
	P(d);
	end(root);
}

static void
test_access(void)
{
	struct vibefs_ic *root = begin("vfs-access", 0), *d, *f, *x;

	/* alice owns d (0750, group 2000): carol is in the group, bob is not. */
	d = mkdir_for(root, "d", 1000, 2000, 0750);
	CHECK(Lk(&ALICE, d, "none", NULL) == ENOENT);
	CHECK(Lk(&CAROL, d, "none", NULL) == ENOENT);
	CHECK(Lk(&BOB, d, "none", NULL) == EACCES);
	CHECK(Lk(&ROOT, d, "none", NULL) == ENOENT);
	/* Group has r-x: carol cannot create, alice can. */
	CHECK(Cr(&CAROL, d, "c", 0644, NULL) == EACCES);
	CHECK(Cr(&ALICE, d, "a", 0644, NULL) == 0);
	CHECK(Cr(&BOB, d, "b", 0644, NULL) == EACCES);
	CHECK(Chmod(&ALICE, d, 0770) == 0);
	CHECK(Cr(&CAROL, d, "c", 0644, NULL) == 0);
	/* Names in a directory that cannot be searched are not given away. */
	CHECK(Un(&BOB, d, "nothing") == EACCES);
	CHECK(Un(&BOB, d, "a") == EACCES);
	CHECK(Rd(&BOB, d, "nothing") == EACCES);
	CHECK(Mv(&BOB, d, "nothing", d, "x") == EACCES);
	/* Read only, no search: readdir needs r only; lookup needs x. */
	CHECK(Chmod(&ALICE, d, 0640) == 0);
	{
		unsigned cnt = 0;
		int eof;

		CHECK(vibefs_vfs_readdir(V, &CAROL, d, 0, names_fn, &cnt,
		    &eof) == 0 && cnt == 4);
		CHECK(vibefs_vfs_readdir(V, &BOB, d, 0, names_fn, &cnt,
		    &eof) == EACCES);
	}
	CHECK(Lk(&CAROL, d, "a", NULL) == EACCES);
	/* The owner gets the owner bits only, even if the group has more. */
	CHECK(Chmod(&ALICE, d, 0070) == 0);
	CHECK(Lk(&ALICE, d, "a", NULL) == EACCES);
	CHECK(Lk(&CAROL, d, "a", NULL) == 0);
	/* Supplementary groups count. */
	CHECK(Chown(&ROOT, d, 1002, 2001) == 0);
	CHECK(Lk(&ALICE, d, "a", NULL) == 0);	/* alice is in 2001 */
	CHECK(Lk(&CAROL, d, "a", NULL) == EACCES);	/* owner: no bits */
	CHECK(Chmod(&ROOT, d, 0755) == 0);
	/* Superuser: everything but x on a file with no x bit. */
	f = Look(&ROOT, d, "a");
	CHECK(Chmod(&ROOT, f, 0000) == 0);
	CHECK(vibefs_vfs_access(V, &ROOT, f, 0) == 0);
	CHECK(vibefs_vfs_access(V, &ROOT, f, VIBEFS_ACC_R | VIBEFS_ACC_W) ==
	    0);
	CHECK(vibefs_vfs_access(V, &ROOT, f, VIBEFS_ACC_X) == EACCES);
	CHECK(vibefs_vfs_access(V, &ROOT, d, VIBEFS_ACC_X) == 0);
	CHECK(Chmod(&ROOT, f, 0100) == 0);
	CHECK(vibefs_vfs_access(V, &ROOT, f, VIBEFS_ACC_X) == 0);
	/* access: bits, existence, bad mode. */
	CHECK(Chown(&ROOT, f, 1000, 2000) == 0);
	CHECK(Chmod(&ROOT, f, 0640) == 0);
	CHECK(vibefs_vfs_access(V, &ALICE, f, 0) == 0);
	CHECK(vibefs_vfs_access(V, &ALICE, f, VIBEFS_ACC_R |
	    VIBEFS_ACC_W) == 0);
	CHECK(vibefs_vfs_access(V, &ALICE, f, VIBEFS_ACC_X) == EACCES);
	CHECK(vibefs_vfs_access(V, &CAROL, f, VIBEFS_ACC_R) == 0);
	CHECK(vibefs_vfs_access(V, &CAROL, f, VIBEFS_ACC_W) == EACCES);
	CHECK(vibefs_vfs_access(V, &BOB, f, VIBEFS_ACC_R) == EACCES);
	CHECK(vibefs_vfs_access(V, &BOB, f, 0) == 0);
	CHECK(vibefs_vfs_access(V, &BOB, f, 8) == EINVAL);
	/* open uses the same bits. */
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_READ | VIBEFS_OPEN_WRITE, NULL) ==
	    0);
	CHECK(Open(&CAROL, f, VIBEFS_OPEN_READ, NULL) == 0);
	CHECK(Open(&CAROL, f, VIBEFS_OPEN_WRITE, NULL) == EACCES);
	CHECK(Open(&CAROL, f, VIBEFS_OPEN_READ | VIBEFS_OPEN_WRITE, NULL) ==
	    EACCES);
	CHECK(Open(&BOB, f, VIBEFS_OPEN_READ, NULL) == EACCES);
	/* Unlink and rename in a directory the caller cannot write. */
	CHECK(Un(&BOB, d, "a") == EACCES);
	CHECK(Mv(&BOB, d, "a", d, "z") == EACCES);
	CHECK(Mv(&ROOT, d, "a", d, "z") == 0);
	x = NULL;
	CHECK(Md(&BOB, d, "sub", 0755, &x) == EACCES && x == NULL);
	P(f);
	P(d);
	end(root);
}

static void
test_setattr(void)
{
	struct vibefs_ic *root = begin("vfs-setattr", 0), *d, *f, *p;
	struct vibefs_vsetattr sa;
	struct vibefs_vattr a, b;
	char buf[8];
	unsigned i;

	d = mkdir_for(root, "d", 1000, 1000, 0777);
	f = mkfile(&ALICE, d, "f", 0644, "0123456789");
	/* chmod: owner and root; others EPERM. */
	CHECK(Chmod(&BOB, f, 0600) == EPERM);
	CHECK(Chmod(&CAROL, f, 0600) == EPERM);
	CHECK(At(f).va_mode == (VIBEFS_S_IFREG | 0644));
	CHECK(Chmod(&ALICE, f, 0600) == 0);
	CHECK(At(f).va_mode == (VIBEFS_S_IFREG | 0600));
	CHECK(Chmod(&ROOT, f, 07777) == 0);
	CHECK(At(f).va_mode == (VIBEFS_S_IFREG | 07777));
	CHECK(Chmod(&ALICE, f, 0170777) == 0);	/* the type bits are ignored */
	CHECK(At(f).va_mode == (VIBEFS_S_IFREG | 0777));
	/* chmod by a caller outside the group of the file clears setgid. */
	CHECK(Chown(&ROOT, f, 1000, 3000) == 0);
	CHECK(Chmod(&ALICE, f, 02755) == 0);
	CHECK(At(f).va_mode == (VIBEFS_S_IFREG | 0755));
	CHECK(Chmod(&ALICE, f, 04755) == 0);	/* setuid stays */
	CHECK(At(f).va_mode == (VIBEFS_S_IFREG | 04755));
	CHECK(Chmod(&ROOT, f, 02755) == 0);	/* root keeps it */
	CHECK(At(f).va_mode == (VIBEFS_S_IFREG | 02755));
	CHECK(Chown(&ROOT, f, 1000, 2000) == 0);	/* alice is in 2000 */
	CHECK(Chmod(&ALICE, f, 02755) == 0);
	CHECK(At(f).va_mode == (VIBEFS_S_IFREG | 02755));
	/* chown of the uid: root only. Same ids by the owner is fine. */
	CHECK(Chown(&ALICE, f, 1001, NOID) == EPERM);
	CHECK(Chown(&ALICE, f, 1000, NOID) == 0);
	CHECK(Chown(&BOB, f, 1000, NOID) == EPERM);	/* not the owner */
	CHECK(Chown(&BOB, f, NOID, 1001) == EPERM);
	/* chown of the group: the owner, to a group they are in. */
	CHECK(Chown(&ALICE, f, NOID, 2001) == 0);
	CHECK(At(f).va_gid == 2001);
	CHECK(Chown(&ALICE, f, NOID, 1000) == 0);
	CHECK(Chown(&ALICE, f, NOID, 4000) == EPERM);
	CHECK(At(f).va_gid == 1000);
	CHECK(Chown(&ALICE, f, 1000, 1000) == 0);
	CHECK(Chown(&ROOT, f, 1001, 4000) == 0);
	a = At(f);
	CHECK(a.va_uid == 1001 && a.va_gid == 4000);
	/* chown by a caller that is not root clears setuid and setgid. */
	CHECK(Chown(&ROOT, f, 1000, 1000) == 0);
	CHECK(Chmod(&ALICE, f, 06755) == 0);
	CHECK(At(f).va_mode == (VIBEFS_S_IFREG | 06755));
	CHECK(Chown(&ALICE, f, NOID, 2001) == 0);
	CHECK(At(f).va_mode == (VIBEFS_S_IFREG | 0755));
	CHECK(Chmod(&ROOT, f, 06755) == 0);
	CHECK(Chown(&ROOT, f, 1000, 1000) == 0);	/* root: stays */
	CHECK(At(f).va_mode == (VIBEFS_S_IFREG | 06755));
	/* ... but not on a directory. */
	CHECK(Chmod(&ALICE, d, 02777) == 0);
	CHECK(At(d).va_mode == (VIBEFS_S_IFDIR | 02777));
	CHECK(Chown(&ALICE, d, NOID, 2000) == 0);
	CHECK(At(d).va_mode == (VIBEFS_S_IFDIR | 02777));
	CHECK(Chown(&ROOT, d, 1000, 1000) == 0);
	/* chmod and chown in one call: all checked, nothing changes on error. */
	memset(&sa, 0, sizeof(sa));
	sa.sa_mask = VIBEFS_VA_MODE | VIBEFS_VA_GID;
	sa.sa_mode = 0600;
	sa.sa_gid = 4000;
	a = At(f);
	CHECK(vibefs_vfs_setattr(V, &ALICE, f, &sa) == EPERM);
	b = At(f);
	CHECK(b.va_mode == a.va_mode && b.va_gid == a.va_gid &&
	    b.va_ctime.ts_sec == a.va_ctime.ts_sec &&
	    b.va_ctime.ts_nsec == a.va_ctime.ts_nsec);
	sa.sa_gid = 2000;
	CHECK(vibefs_vfs_setattr(V, &ALICE, f, &sa) == 0);
	b = At(f);
	CHECK(b.va_mode == (VIBEFS_S_IFREG | 0600) && b.va_gid == 2000);
	/* Unknown bits in the mask or the flags. */
	sa.sa_mask = 0x8000;
	CHECK(vibefs_vfs_setattr(V, &ROOT, f, &sa) == EINVAL);
	CHECK(Flags(&ROOT, f, 0x100) == EINVAL);
	CHECK(Flags(&ALICE, f, 0x100) == EINVAL);
	sa.sa_mask = 0;
	CHECK(vibefs_vfs_setattr(V, &BOB, f, &sa) == 0);	/* nothing */
	/* Times: explicit ones need the owner; "now" ones accept write. */
	memset(&sa, 0, sizeof(sa));
	sa.sa_mask = VIBEFS_VA_ATIME | VIBEFS_VA_MTIME;
	sa.sa_atime.ts_sec = 1000;
	sa.sa_atime.ts_nsec = 5;
	sa.sa_mtime.ts_sec = 2000;
	sa.sa_mtime.ts_nsec = 999999999;
	CHECK(vibefs_vfs_setattr(V, &BOB, f, &sa) == EPERM);
	CHECK(vibefs_vfs_setattr(V, &CAROL, f, &sa) == EPERM);
	a = At(f);
	CHECK(vibefs_vfs_setattr(V, &ALICE, f, &sa) == 0);
	b = At(f);
	CHECK(b.va_atime.ts_sec == 1000 && b.va_atime.ts_nsec == 5 &&
	    b.va_mtime.ts_sec == 2000 && b.va_mtime.ts_nsec == 999999999);
	CHECK(b.va_ctime.ts_sec > 2000);	/* ctime is now, not set */
	sa.sa_mtime.ts_nsec = 1000000000;
	CHECK(vibefs_vfs_setattr(V, &ALICE, f, &sa) == EINVAL);
	sa.sa_mtime.ts_nsec = 0;
	sa.sa_atime.ts_nsec = 1000000000;
	CHECK(vibefs_vfs_setattr(V, &ALICE, f, &sa) == EINVAL);
	CHECK(At(f).va_atime.ts_nsec == 5);
	sa.sa_mask = VIBEFS_VA_ATIME_NOW | VIBEFS_VA_MTIME_NOW;
	CHECK(vibefs_vfs_setattr(V, &BOB, f, &sa) == EACCES);
	CHECK(Chown(&ROOT, f, 1000, 1000) == 0);
	CHECK(Chmod(&ALICE, f, 0666) == 0);
	CHECK(vibefs_vfs_setattr(V, &BOB, f, &sa) == 0);
	b = At(f);
	CHECK(b.va_atime.ts_sec > 1000000000 && b.va_mtime.ts_sec ==
	    b.va_atime.ts_sec);
	/* The owner may touch a file it cannot write (utimes(NULL)). */
	CHECK(Chmod(&ALICE, f, 0400) == 0);
	sa.sa_mask = VIBEFS_VA_ATIME | VIBEFS_VA_MTIME;
	sa.sa_atime.ts_sec = 1000;
	sa.sa_atime.ts_nsec = 0;
	sa.sa_mtime.ts_nsec = 0;
	sa.sa_mtime.ts_sec = 2000;
	CHECK(vibefs_vfs_setattr(V, &ALICE, f, &sa) == 0);
	sa.sa_mask = VIBEFS_VA_ATIME_NOW | VIBEFS_VA_MTIME_NOW;
	CHECK(vibefs_vfs_setattr(V, &BOB, f, &sa) == EACCES);
	CHECK(At(f).va_atime.ts_sec == 1000 && At(f).va_mtime.ts_sec == 2000);
	CHECK(vibefs_vfs_setattr(V, &ALICE, f, &sa) == 0);
	b = At(f);
	CHECK(b.va_atime.ts_sec > 1000000000 && b.va_mtime.ts_sec > 1000000000);
	sa.sa_mask = VIBEFS_VA_ATIME | VIBEFS_VA_MTIME;
	CHECK(vibefs_vfs_setattr(V, &ALICE, f, &sa) == 0);
	sa.sa_mask = VIBEFS_VA_ATIME_NOW | VIBEFS_VA_MTIME_NOW;
	CHECK(vibefs_vfs_setattr(V, &ROOT, f, &sa) == 0);
	CHECK(At(f).va_atime.ts_sec > 1000000000);
	/* Truncate: write permission, regular files, limits. */
	CHECK(Chmod(&ALICE, f, 0644) == 0);
	CHECK(Trunc(&BOB, f, 3) == EACCES);
	CHECK(At(f).va_size == 10);
	CHECK(Trunc(&ALICE, f, 3) == 0);
	CHECK(At(f).va_size == 3 && reads_as(f, "012"));
	CHECK(Trunc(&ALICE, f, 8) == 0);
	CHECK(At(f).va_size == 8);
	CHECK(get_data(f, 0, buf, 8, &(size_t){ 0 }) == 0);
	CHECK(memcmp(buf, "012\0\0\0\0\0", 8) == 0);
	CHECK(Trunc(&ALICE, f, (uint64_t)INT64_MAX + 1) == EFBIG);
	CHECK(Trunc(&ALICE, f, UINT64_MAX) == EFBIG);
	CHECK(At(f).va_size == 8);
	CHECK(Trunc(&ALICE, d, 0) == EISDIR);
	CHECK(vibefs_vfs_mknod(V, &ROOT, d, "p", 1, VIBEFS_S_IFIFO, 0666, 0,
	    0, &p) == 0);
	CHECK(Trunc(&ROOT, p, 0) == EINVAL);
	P(p);
	CHECK(vibefs_vfs_symlink(V, &ALICE, d, "l", 1, "x", 1, &p) == 0);
	CHECK(Trunc(&ROOT, p, 0) == EINVAL);
	P(p);
	/* Truncate by a non-root caller takes setuid and setgid. */
	CHECK(Chmod(&ALICE, f, 06777) == 0);
	CHECK(Trunc(&BOB, f, 1) == 0);
	CHECK(At(f).va_mode == (VIBEFS_S_IFREG | 0777));
	CHECK(Chmod(&ALICE, f, 06777) == 0);
	CHECK(Trunc(&ROOT, f, 1) == 0);
	CHECK(At(f).va_mode == (VIBEFS_S_IFREG | 06777));
	/* Truncate with the same size does not touch the times. */
	a = At(f);
	CHECK(Trunc(&ROOT, f, 1) == 0);
	b = At(f);
	CHECK(b.va_mtime.ts_sec == a.va_mtime.ts_sec &&
	    b.va_mtime.ts_nsec == a.va_mtime.ts_nsec);
	/* A real change sets mtime and ctime. */
	for (i = 0; i < 2; i++) {
		a = At(f);
		CHECK(Trunc(&ROOT, f, 100 + i) == 0);
		b = At(f);
		CHECK(b.va_size == 100 + i);
		CHECK(b.va_mtime.ts_sec > a.va_mtime.ts_sec ||
		    b.va_mtime.ts_nsec > a.va_mtime.ts_nsec);
		CHECK(b.va_ctime.ts_sec > a.va_ctime.ts_sec ||
		    b.va_ctime.ts_nsec > a.va_ctime.ts_nsec);
	}
	/* truncate and chmod together: the mode asked for wins. */
	memset(&sa, 0, sizeof(sa));
	sa.sa_mask = VIBEFS_VA_SIZE | VIBEFS_VA_MODE;
	sa.sa_size = 7;
	sa.sa_mode = 06755;
	CHECK(Chown(&ROOT, f, 1001, 1001) == 0);
	CHECK(Chown(&ROOT, f, 1000, 1000) == 0);
	CHECK(vibefs_vfs_setattr(V, &ALICE, f, &sa) == 0);
	CHECK(At(f).va_size == 7 && At(f).va_mode == (VIBEFS_S_IFREG | 06755));
	/* chmod keeps the sticky bit on files. */
	CHECK(Chmod(&ALICE, f, 01644) == 0);
	CHECK(At(f).va_mode == (VIBEFS_S_IFREG | 01644));
	P(f);
	P(d);
	end(root);
}

static void
test_flags(void)
{
	struct vibefs_ic *root = begin("vfs-flags", 0), *d, *f, *g, *sub;
	struct vibefs_vfile *of;
	size_t n;

	d = mkdir_for(root, "d", 1000, 1000, 0777);
	f = mkfile(&ALICE, d, "f", 0666, "data");
	g = mkfile(&ALICE, d, "g", 0666, "other");
	/* Flags: owner sets the user ones; the system ones are root's. */
	CHECK(Flags(&BOB, f, VIBEFS_UF_NODUMP) == EPERM);
	CHECK(Flags(&ALICE, f, VIBEFS_UF_NODUMP | VIBEFS_UF_OPAQUE) == 0);
	CHECK(At(f).va_flags == (VIBEFS_UF_NODUMP | VIBEFS_UF_OPAQUE));
	CHECK(Flags(&ALICE, f, VIBEFS_SF_ARCHIVED) == EPERM);
	CHECK(Flags(&ALICE, f, VIBEFS_SF_IMMUTABLE) == EPERM);
	CHECK(Flags(&ROOT, f, VIBEFS_SF_ARCHIVED) == 0);
	CHECK(Flags(&ALICE, f, VIBEFS_SF_ARCHIVED | VIBEFS_UF_NODUMP) == 0);
	CHECK(Flags(&ALICE, f, VIBEFS_UF_NODUMP) == EPERM);	/* drops SF */
	CHECK(Flags(&ROOT, f, 0) == 0);
	/* Immutable (user): nothing changes it. */
	CHECK(Flags(&ALICE, f, VIBEFS_UF_IMMUTABLE) == 0);
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_READ, NULL) == 0);
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_WRITE, NULL) == EPERM);
	CHECK(Open(&ROOT, f, VIBEFS_OPEN_WRITE, NULL) == EPERM);
	CHECK(vibefs_vfs_access(V, &ALICE, f, VIBEFS_ACC_W) == EPERM);
	CHECK(vibefs_vfs_access(V, &ROOT, f, VIBEFS_ACC_W) == EPERM);
	CHECK(vibefs_vfs_access(V, &ALICE, f, VIBEFS_ACC_R) == 0);
	CHECK(Chmod(&ALICE, f, 0600) == EPERM);
	CHECK(Chmod(&ROOT, f, 0600) == EPERM);
	CHECK(Chown(&ROOT, f, 1, 1) == EPERM);
	CHECK(Trunc(&ROOT, f, 0) == EPERM);
	{
		struct vibefs_vsetattr sa;

		memset(&sa, 0, sizeof(sa));
		sa.sa_mask = VIBEFS_VA_MTIME_NOW;
		CHECK(vibefs_vfs_setattr(V, &ALICE, f, &sa) == EPERM);
	}
	CHECK(Un(&ALICE, d, "f") == EPERM);
	CHECK(Un(&ROOT, d, "f") == EPERM);
	CHECK(Mv(&ALICE, d, "f", d, "f2") == EPERM);
	CHECK(Mv(&ALICE, d, "g", d, "f") == EPERM);	/* replaced */
	CHECK(Ln(&ALICE, d, "f3", f) == EPERM);
	CHECK(reads_as(f, "data"));
	CHECK(Flags(&BOB, f, 0) == EPERM);
	CHECK(Flags(&ALICE, f, 0) == 0);	/* the owner can clear it */
	CHECK(put_data(&ALICE, f, 0, "DATA", 4) == 0);
	/* Immutable (system): only root clears it, and no one else touches it. */
	CHECK(Flags(&ROOT, f, VIBEFS_SF_IMMUTABLE) == 0);
	CHECK(Flags(&ALICE, f, 0) == EPERM);
	CHECK(Chmod(&ALICE, f, 0600) == EPERM);
	CHECK(Flags(&ROOT, f, VIBEFS_SF_IMMUTABLE | VIBEFS_UF_NODUMP) == 0);
	CHECK(Flags(&ROOT, f, 0) == 0);
	/* With a system flag immutable or append-only on, the owner changes nothing, user bits included. */
	CHECK(Flags(&ROOT, f, VIBEFS_SF_IMMUTABLE) == 0);
	CHECK(Flags(&ALICE, f, VIBEFS_SF_IMMUTABLE | VIBEFS_UF_NODUMP) == EPERM);
	CHECK(Flags(&ALICE, f, VIBEFS_SF_IMMUTABLE | VIBEFS_UF_IMMUTABLE) == EPERM);
	CHECK(Flags(&ALICE, f, VIBEFS_SF_IMMUTABLE | VIBEFS_UF_APPEND) == EPERM);
	CHECK(At(f).va_flags == VIBEFS_SF_IMMUTABLE);
	CHECK(Flags(&ROOT, f, VIBEFS_SF_APPEND) == 0);
	CHECK(Flags(&ALICE, f, VIBEFS_SF_APPEND | VIBEFS_UF_NODUMP) == EPERM);
	CHECK(Flags(&ALICE, f, VIBEFS_SF_APPEND | VIBEFS_UF_APPEND) == EPERM);
	CHECK(At(f).va_flags == VIBEFS_SF_APPEND);
	CHECK(Flags(&ROOT, f, VIBEFS_SF_APPEND | VIBEFS_UF_NODUMP) == 0);
	CHECK(Flags(&ROOT, f, 0) == 0);
	/* The archived flag alone does not lock the user ones. */
	CHECK(Flags(&ROOT, f, VIBEFS_SF_ARCHIVED) == 0);
	CHECK(Flags(&ALICE, f, VIBEFS_SF_ARCHIVED | VIBEFS_UF_NODUMP) == 0);
	CHECK(Flags(&ROOT, f, 0) == 0);
	/* Append-only. */
	CHECK(Flags(&ALICE, f, VIBEFS_UF_APPEND) == 0);
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_WRITE, NULL) == EPERM);
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_READ | VIBEFS_OPEN_WRITE, NULL) ==
	    EPERM);
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_WRITE | VIBEFS_OPEN_APPEND, &of) ==
	    0);
	CHECK(vibefs_vfs_write(V, &ALICE, of, 0, "++", 2, 0, &n) == 0 &&
	    n == 2);
	CHECK(reads_as(f, "DATA++"));
	Close(of);
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_WRITE, &of) == EPERM);
	CHECK(Trunc(&ROOT, f, 0) == EPERM);
	CHECK(Chmod(&ALICE, f, 0600) == EPERM);
	CHECK(Un(&ALICE, d, "f") == EPERM);
	CHECK(Mv(&ALICE, d, "f", d, "f2") == EPERM);
	CHECK(Mv(&ALICE, d, "g", d, "f") == EPERM);
	CHECK(Ln(&ALICE, d, "f3", f) == EPERM);
	/* A write at an offset to an append-only file is refused whatever the open said. */
	CHECK(Flags(&ALICE, f, 0) == 0);
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_WRITE, &of) == 0);
	CHECK(Flags(&ALICE, f, VIBEFS_UF_APPEND) == 0);
	CHECK(vibefs_vfs_write(V, &ALICE, of, 0, "z", 1, 0, &n) == EPERM &&
	    n == 0);
	CHECK(vibefs_vfs_write(V, &ALICE, of, 0, "z", 1, VIBEFS_IO_APPEND,
	    &n) == 0 && n == 1);
	CHECK(reads_as(f, "DATA++z"));
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, 0, 10, 0) == EPERM);
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, 7, 4096, VIBEFS_FALLOC_KEEP_SIZE)
	    == 0);
	Close(of);
	/* Immutable makes an open file refuse writes too. */
	CHECK(Flags(&ALICE, f, 0) == 0);
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_WRITE, &of) == 0);
	CHECK(Flags(&ALICE, f, VIBEFS_UF_IMMUTABLE) == 0);
	CHECK(vibefs_vfs_write(V, &ALICE, of, 0, "z", 1, 0, &n) == EPERM);
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, 0, 10, 0) == EPERM);
	Close(of);
	CHECK(Flags(&ALICE, f, 0) == 0);
	/* Directories: immutable takes everything, append-only takes removal. */
	sub = mkdir_for(d, "sub", 1000, 1000, 0777);
	CHECK(Flags(&ALICE, sub, VIBEFS_UF_IMMUTABLE) == 0);
	CHECK(Cr(&ALICE, sub, "x", 0644, NULL) == EPERM);
	CHECK(Md(&ALICE, sub, "x", 0755, NULL) == EPERM);
	CHECK(vibefs_vfs_symlink(V, &ALICE, sub, "x", 1, "t", 1, NULL) ==
	    EPERM);
	CHECK(vibefs_vfs_mknod(V, &ROOT, sub, "x", 1, VIBEFS_S_IFIFO, 0600,
	    0, 0, NULL) == EPERM);
	CHECK(Ln(&ALICE, sub, "x", g) == EPERM);
	CHECK(Mv(&ALICE, d, "g", sub, "g") == EPERM);
	CHECK(Rd(&ALICE, d, "sub") == EPERM);
	CHECK(Flags(&ALICE, sub, 0) == 0);
	CHECK(Cr(&ALICE, sub, "x", 0644, NULL) == 0);
	CHECK(Flags(&ALICE, sub, VIBEFS_UF_APPEND) == 0);
	CHECK(Cr(&ALICE, sub, "y", 0644, NULL) == 0);	/* adding is fine */
	CHECK(Un(&ALICE, sub, "x") == EPERM);
	CHECK(Mv(&ALICE, sub, "x", d, "x") == EPERM);
	CHECK(Mv(&ALICE, d, "g", sub, "y") == EPERM);	/* replaces y */
	CHECK(Mv(&ALICE, d, "g", sub, "g") == 0);	/* adds g */
	CHECK(Rd(&ALICE, d, "sub") == EPERM);
	CHECK(Flags(&ALICE, sub, 0) == 0);
	CHECK(Un(&ALICE, sub, "x") == 0);
	/* Append-only directory that is not empty cannot be removed. */
	CHECK(Un(&ALICE, sub, "y") == 0);
	CHECK(Un(&ALICE, sub, "g") == 0);
	CHECK(Flags(&ALICE, sub, VIBEFS_UF_APPEND) == 0);
	CHECK(Rd(&ALICE, d, "sub") == EPERM);
	CHECK(Flags(&ALICE, sub, 0) == 0);
	CHECK(Rd(&ALICE, d, "sub") == 0);
	/* The flags survive a remount. */
	CHECK(Flags(&ALICE, f, VIBEFS_UF_IMMUTABLE | VIBEFS_UF_NODUMP) == 0);
	P(sub);
	P(f);
	P(g);
	P(d);
	end(root);
}

static void
test_flags_persist(void)
{
	struct vibefs_ic *root = begin("vfs-flagsp", 0), *f;

	f = mkfile(&ROOT, root, "f", 0644, "x");
	CHECK(Flags(&ROOT, f, VIBEFS_SF_IMMUTABLE | VIBEFS_UF_NODUMP) == 0);
	P(f);
	P(root);
	vunmount();
	CHECK(vmount(0, 0) == 0);
	root = root_node();
	f = Look(&ROOT, root, "f");
	CHECK(At(f).va_flags == (VIBEFS_SF_IMMUTABLE | VIBEFS_UF_NODUMP));
	CHECK(Open(&ROOT, f, VIBEFS_OPEN_WRITE, NULL) == EPERM);
	CHECK(Un(&ROOT, root, "f") == EPERM);
	CHECK(Flags(&ROOT, f, 0) == 0);
	CHECK(Un(&ROOT, root, "f") == 0);
	P(f);
	end(root);
}

static void
test_sticky(void)
{
	struct vibefs_ic *root = begin("vfs-sticky", 0), *tmp, *other, *f, *sd;

	/* /tmp-like: carol owns it, 1777. */
	tmp = mkdir_for(root, "tmp", 1002, 1002, 01777);
	other = mkdir_for(root, "other", 1002, 1002, 0777);
	f = mkfile(&ALICE, tmp, "af", 0666, "a");
	P(f);
	f = mkfile(&BOB, tmp, "bf", 0666, "b");
	P(f);
	sd = NULL;
	CHECK(Md(&ALICE, tmp, "adir", 0777, &sd) == 0);
	P(sd);
	/* Bob can neither remove nor rename alice's names, nor replace them. */
	CHECK(Un(&BOB, tmp, "af") == EPERM);
	CHECK(Rd(&BOB, tmp, "adir") == EPERM);
	CHECK(Mv(&BOB, tmp, "af", tmp, "x") == EPERM);
	CHECK(Mv(&BOB, tmp, "bf", tmp, "af") == EPERM);	/* replaces hers */
	CHECK(Mv(&BOB, tmp, "af", other, "x") == EPERM);
	CHECK(Mv(&BOB, tmp, "adir", other, "x") == EPERM);
	CHECK(Lk(&BOB, tmp, "af", NULL) == 0);
	/* He can remove and rename his own, and so can the owner of the dir. */
	CHECK(Mv(&BOB, tmp, "bf", tmp, "bf2") == 0);
	CHECK(Un(&BOB, tmp, "bf2") == 0);
	CHECK(Un(&CAROL, tmp, "af") == 0);	/* the directory's owner */
	CHECK(Rd(&CAROL, tmp, "adir") == 0);
	f = mkfile(&ALICE, tmp, "af", 0666, "a");
	P(f);
	CHECK(Un(&ROOT, tmp, "af") == 0);	/* root */
	f = mkfile(&ALICE, tmp, "af", 0666, "a");
	P(f);
	/* Moving into a sticky directory over someone else's file. */
	f = mkfile(&BOB, other, "bo", 0666, "b");
	P(f);
	CHECK(Mv(&BOB, other, "bo", tmp, "af") == EPERM);
	CHECK(Mv(&ALICE, tmp, "af", other, "ao") == 0);	/* out: hers */
	CHECK(Mv(&ALICE, other, "ao", tmp, "af") == 0);
	/* A directory that is not sticky lets anyone with write remove. */
	f = mkfile(&ALICE, other, "ao2", 0666, "a");
	P(f);
	CHECK(Un(&BOB, other, "ao2") == 0);
	/* Sticky is only about directories: set on a file it does nothing. */
	f = mkfile(&ALICE, other, "sf", 01666, "a");
	CHECK(At(f).va_mode == (VIBEFS_S_IFREG | 01666));
	P(f);
	CHECK(Un(&BOB, other, "sf") == 0);
	/* Sticky also stops removal when the directory is not writable by the caller's group... */
	CHECK(Chmod(&CAROL, tmp, 01770) == 0);
	CHECK(Un(&BOB, tmp, "af") == EACCES);	/* no access at all */
	P(tmp);
	P(other);
	end(root);
}

static void
test_moves(void)
{
	struct vibefs_ic *root = begin("vfs-moves", 0), *a, *b, *sub, *f;

	a = mkdir_for(root, "a", 1000, 1000, 0777);
	b = mkdir_for(root, "b", 1000, 1000, 0777);
	sub = mkdir_for(a, "sub", 1001, 1001, 0555);	/* bob's, read-only */
	/* A directory that changes parent needs write on itself. */
	CHECK(Mv(&BOB, a, "sub", b, "sub") == EACCES);
	CHECK(Mv(&ALICE, a, "sub", b, "sub") == EACCES);	/* not alice's */
	CHECK(Mv(&ROOT, a, "sub", b, "sub") == 0);
	CHECK(Chmod(&BOB, sub, 0755) == 0);
	CHECK(Mv(&BOB, b, "sub", a, "sub") == 0);
	/* Within one directory it does not. */
	CHECK(Chmod(&BOB, sub, 0555) == 0);
	CHECK(Mv(&ALICE, a, "sub", a, "sub2") == 0);
	/* Write on both directories. */
	CHECK(Chmod(&ALICE, b, 0755) == 0);
	CHECK(Mv(&BOB, a, "sub2", b, "x") == EACCES);
	CHECK(Chmod(&ALICE, b, 0777) == 0);
	CHECK(Chmod(&ALICE, a, 0755) == 0);
	CHECK(Mv(&BOB, a, "sub2", b, "x") == EACCES);	/* a: no write */
	CHECK(Mv(&BOB, b, "nothing", a, "x") == EACCES);
	CHECK(Chmod(&ALICE, a, 0777) == 0);
	/* Not into itself: EINVAL, after the permission checks. */
	CHECK(Mv(&ROOT, a, "sub2", sub, "in") == EINVAL);
	CHECK(Mv(&BOB, a, "sub2", sub, "in") == EACCES);
	f = mkfile(&ALICE, a, "f", 0666, "x");
	P(f);
	CHECK(Mv(&BOB, a, "f", b, "g") == 0);
	/* Different type, same directory. */
	CHECK(Mv(&BOB, b, "g", a, "sub2") == EISDIR);
	CHECK(Chmod(&BOB, sub, 0755) == 0);
	CHECK(Mv(&BOB, a, "sub2", b, "g") == ENOTDIR);
	P(sub);
	P(a);
	P(b);
	end(root);
}

static void
test_ids(void)
{
	struct vibefs_ic *root = begin("vfs-ids", 0), *d, *f, *s;
	struct vibefs_vattr a;

	/* Owner and group of a new file are the caller's. */
	d = mkdir_for(root, "d", 1002, 3000, 0777);
	f = mkfile(&ALICE, d, "f", 0644, NULL);
	a = At(f);
	CHECK(a.va_uid == 1000 && a.va_gid == 1000);
	P(f);
	/* In a setgid directory the group comes from the directory, and
	   a new directory is setgid too. */
	CHECK(Chmod(&ROOT, d, 02777) == 0);
	f = mkfile(&ALICE, d, "g", 0644, NULL);
	a = At(f);
	CHECK(a.va_uid == 1000 && a.va_gid == 3000 &&
	    (a.va_mode & 07777) == 0644);
	P(f);
	s = NULL;
	CHECK(Md(&ALICE, d, "s", 0755, &s) == 0);
	a = At(s);
	CHECK(a.va_gid == 3000 && (a.va_mode & 07777) == 02755);
	P(s);
	/* A file asked for setgid, in a group the caller is not in, is not setgid. */
	f = mkfile(&ALICE, d, "sg", 02755, NULL);
	CHECK((At(f).va_mode & 07777) == 0755);
	P(f);
	f = mkfile(&ROOT, d, "sg2", 02755, NULL);
	CHECK((At(f).va_mode & 07777) == 02755);
	P(f);
	f = mkfile(&ALICE, root, "sg3", 02755, NULL);	/* group 1000: hers */
	CHECK((At(f).va_mode & 07777) == 02755);
	P(f);
	f = mkfile(&ALICE, root, "su", 04755, NULL);	/* setuid is kept */
	CHECK((At(f).va_mode & 07777) == 04755);
	P(f);
	CHECK(Chmod(&CAROL, d, 0777) == 0);
	/* Symbolic links and mknod follow the same rule. */
	CHECK(Chmod(&ROOT, root, 0777) == 0);
	CHECK(vibefs_vfs_symlink(V, &ALICE, d, "ln", 2, "t", 1, &s) == 0);
	CHECK(At(s).va_uid == 1000 && At(s).va_gid == 1000);
	P(s);
	P(d);
	end(root);
	/* BSD groups: the directory's group, always. */
	root = begin("vfs-ids2", VIBEFS_VFS_BSDGROUPS);
	d = mkdir_for(root, "d", 1002, 3000, 0777);
	f = mkfile(&ALICE, d, "f", 0644, NULL);
	CHECK(At(f).va_uid == 1000 && At(f).va_gid == 3000);
	P(f);
	f = mkfile(&ALICE, d, "g", 02755, NULL);	/* not in 3000 */
	CHECK((At(f).va_mode & 07777) == 0755);
	P(f);
	s = NULL;
	CHECK(Md(&ALICE, d, "s", 02755, &s) == 0);
	CHECK(At(s).va_gid == 3000 && (At(s).va_mode & 07777) == 0755);
	P(s);
	P(d);
	end(root);
}

static void
test_open(void)
{
	struct vibefs_ic *root = begin("vfs-open", 0), *f, *d, *l;
	struct vibefs_vfile *of, *of2;
	char buf[32];
	size_t n;
	unsigned i;

	f = mkfile(&ALICE, root, "f", 0644, "abcdef");
	d = mkdir_for(root, "d", 1000, 1000, 0755);
	CHECK(vibefs_vfs_symlink(V, &ALICE, root, "l", 1, "f", 1, &l) == 0);
	/* Combinations. */
	CHECK(Open(&ALICE, f, 0, NULL) == EINVAL);
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_APPEND, NULL) == EINVAL);
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_READ | VIBEFS_OPEN_APPEND, NULL) ==
	    EINVAL);
	CHECK(Open(&ALICE, f, 0x80, NULL) == EINVAL);
	CHECK(Open(&ALICE, d, VIBEFS_OPEN_WRITE, NULL) == EISDIR);
	CHECK(Open(&ALICE, d, VIBEFS_OPEN_READ, NULL) == 0);
	CHECK(Open(&ALICE, l, VIBEFS_OPEN_READ, NULL) == ELOOP);
	P(l);
	CHECK(vibefs_vfs_mknod(V, &ALICE, d, "p", 1, VIBEFS_S_IFIFO, 0644, 0,
	    0, &l) == 0);
	CHECK(Open(&ALICE, l, VIBEFS_OPEN_READ, NULL) == ENXIO);
	P(l);
	/* Read-only files refuse writing, write-only files refuse reading. */
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_READ, &of) == 0);
	CHECK(vibefs_vfs_write(V, &ALICE, of, 0, "x", 1, 0, &n) == EBADF);
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, 0, 1, 0) == EBADF);
	CHECK(vibefs_vfs_read(V, of, 0, buf, 6, &n) == 0 && n == 6 &&
	    memcmp(buf, "abcdef", 6) == 0);
	CHECK(vibefs_vfs_read(V, of, -1, buf, 6, &n) == EINVAL && n == 0);
	CHECK(vibefs_vfs_read(V, of, 2, buf, 100, &n) == 0 && n == 4 &&
	    memcmp(buf, "cdef", 4) == 0);
	CHECK(vibefs_vfs_read(V, of, 6, buf, 10, &n) == 0 && n == 0);
	CHECK(vibefs_vfs_read(V, of, 1000, buf, 10, &n) == 0 && n == 0);
	CHECK(vibefs_vfs_read(V, of, 0, buf, 0, &n) == 0 && n == 0);
	CHECK(vibefs_vfs_fsync(V, of) == 0);
	Close(of);
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_WRITE, &of) == 0);
	CHECK(vibefs_vfs_read(V, of, 0, buf, 6, &n) == EBADF);
	CHECK(vibefs_vfs_write(V, &ALICE, of, -1, "x", 1, 0, &n) == EINVAL);
	CHECK(vibefs_vfs_write(V, &ALICE, of, 0, "x", 0, 0, &n) == 0 &&
	    n == 0);
	CHECK(vibefs_vfs_write(V, &ALICE, of, 6, "XY", 2, 0, &n) == 0 &&
	    n == 2);
	CHECK(vibefs_vfs_write(V, &ALICE, of, 10, "Z", 1, 0, &n) == 0 &&
	    n == 1);
	Close(of);
	CHECK(At(f).va_size == 11);
	CHECK(get_data(f, 0, buf, 32, &n) == 0 && n == 11 &&
	    memcmp(buf, "abcdefXY\0\0Z", 11) == 0);
	/* A directory is not read as a file. */
	CHECK(Open(&ALICE, d, VIBEFS_OPEN_READ, &of) == 0);
	CHECK(vibefs_vfs_read(V, of, 0, buf, 6, &n) == EISDIR);
	Close(of);
	/* Appends: the offset is ignored, the end is where it is. */
	CHECK(Trunc(&ALICE, f, 0) == 0);
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_WRITE | VIBEFS_OPEN_APPEND, &of) ==
	    0);
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_WRITE | VIBEFS_OPEN_APPEND, &of2) ==
	    0);
	for (i = 0; i < 5; i++) {
		CHECK(vibefs_vfs_write(V, &ALICE, of, 0, "ab", 2, 0, &n) == 0 &&
		    n == 2);
		CHECK(vibefs_vfs_write(V, &ALICE, of2, 1000000, "cd", 2, 0,
		    &n) == 0 && n == 2);
		CHECK(vibefs_vfs_write(V, &ALICE, of2, -5, "e", 1, 0, &n) ==
		    0 && n == 1);
	}
	Close(of);
	Close(of2);
	CHECK(At(f).va_size == 25);
	CHECK(reads_as(f, "abcdeabcdeabcdeabcdeabcde"));
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_WRITE, &of) == 0);
	CHECK(vibefs_vfs_write(V, &ALICE, of, 0, "AB", 2, VIBEFS_IO_APPEND,
	    &n) == 0 && n == 2);
	CHECK(vibefs_vfs_write(V, &ALICE, of, 0, "..", 2, 0, &n) == 0 &&
	    n == 2);
	Close(of);
	CHECK(reads_as(f, "..cdeabcdeabcdeabcdeabcdeAB"));
	P(f);
	P(d);
	end(root);
}

static void
test_deleted_open(void)
{
	struct vibefs_ic *root = begin("vfs-delopen", 0), *f, *g, *d, *x;
	struct vibefs_vfile *of, *of2;
	uint64_t before;
	char buf[64], big[BS * 64];
	size_t n;

	settle();
	before = free_blocks();
	memset(big, 'q', sizeof(big));
	f = mkfile(&ALICE, root, "f", 0644, NULL);
	for (n = 0; n < 16; n++)
		CHECK(put_data(&ALICE, f, (int64_t)(n * sizeof(big)), big,
		    sizeof(big)) == 0);
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_READ | VIBEFS_OPEN_WRITE, &of) == 0);
	/* Two names: the data lives until the last one and the last use. */
	CHECK(Ln(&ALICE, root, "g", f) == 0);
	CHECK(At(f).va_nlink == 2);
	CHECK(Un(&ALICE, root, "f") == 0);
	CHECK(At(f).va_nlink == 1);
	CHECK(Un(&ALICE, root, "g") == 0);
	CHECK(At(f).va_nlink == 0);
	CHECK(Lk(&ALICE, root, "f", NULL) == ENOENT);
	/* Deleted but open: it still reads, writes and grows. */
	CHECK(vibefs_vfs_read(V, of, 5, buf, 3, &n) == 0 && n == 3 &&
	    memcmp(buf, "qqq", 3) == 0);
	CHECK(vibefs_vfs_write(V, &ALICE, of, 0, "HELLO", 5, 0, &n) == 0 &&
	    n == 5);
	CHECK(vibefs_vfs_read(V, of, 0, buf, 8, &n) == 0 && n == 8 &&
	    memcmp(buf, "HELLOqqq", 8) == 0);
	CHECK(At(f).va_size == 16 * sizeof(big));
	/* It cannot get a name again. */
	CHECK(Ln(&ALICE, root, "again", f) == ENOENT);
	/* Its handle is stale. */
	{
		uint8_t fh[VIBEFS_FH_SIZE];
		struct vibefs_ic *y = NULL;

		CHECK(vibefs_vfs_fh_make(f, fh) == 0);
		CHECK(vibefs_vfs_fh_get(V, fh, sizeof(fh), &y) == ESTALE &&
		    y == NULL);
	}
	/* A second open file of the same inode. */
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_READ, &of2) == 0);
	CHECK(vibefs_vfs_unmount(V, 0) == EBUSY);
	P(f);
	CHECK(free_blocks() < before);
	Close(of);
	settle();
	CHECK(free_blocks() < before);	/* of2 still holds it */
	CHECK(vibefs_vfs_read(V, of2, 5, buf, 3, &n) == 0 && n == 3);
	Close(of2);
	settle();
	CHECK(free_blocks() == before);
	/* A deleted directory that is open. */
	d = mkdir_for(root, "d", 1000, 1000, 0777);
	CHECK(Cr(&ALICE, d, "inner", 0644, NULL) == 0);
	CHECK(Rd(&ALICE, root, "d") == ENOTEMPTY);
	CHECK(Un(&ALICE, d, "inner") == 0);
	CHECK(Rd(&ALICE, root, "d") == 0);
	CHECK(At(d).va_nlink == 0);
	CHECK(Cr(&ALICE, d, "x", 0644, NULL) == ENOENT);
	CHECK(Lk(&ALICE, d, "x", NULL) == ENOENT);
	CHECK(Md(&ALICE, d, "x", 0755, NULL) == ENOENT);
	x = NULL;
	CHECK(Lk(&ALICE, d, "..", &x) == ENOENT || x != NULL);
	P(x);
	P(d);
	g = NULL;
	CHECK(Lk(&ALICE, root, "d", &g) == ENOENT);
	/* Closing the last use of a deleted file frees it, with a sync in between. */
	f = mkfile(&ALICE, root, "z", 0644, "zzz");
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_READ, &of) == 0);
	CHECK(Un(&ALICE, root, "z") == 0);
	settle();
	P(f);
	CHECK(vibefs_vfs_read(V, of, 0, buf, 3, &n) == 0 && n == 3 &&
	    memcmp(buf, "zzz", 3) == 0);
	Close(of);
	P(root);
	vunmount();
	CHECK(vmount(0, 0) == 0);
	root = root_node();
	CHECK(Lk(&ALICE, root, "z", NULL) == ENOENT);
	end(root);
}

static void
test_unmount_busy(void)
{
	struct vibefs_ic *root = begin("vfs-busy", 0), *f;
	struct vibefs_vfile *of;

	f = mkfile(&ALICE, root, "f", 0644, "x");
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_READ, &of) == 0);
	P(f);
	P(root);
	CHECK(vibefs_vfs_unmount(V, 0) == EBUSY);	/* one open file */
	Close(of);
	vunmount();
	timg_close(&ti);
	/* A node held is enough to be busy too. */
	new_image("vfs-busy2", 1, 300);
	CHECK(vmount(0, 0) == 0);
	root = root_node();
	CHECK(vibefs_vfs_unmount(V, 0) == EBUSY);
	P(root);
	vunmount();
	timg_close(&ti);
}

static void
test_big_files(void)
{
	struct vibefs_ic *root = begin("vfs-big", 0), *f;
	struct vibefs_vfile *of;
	struct vibefs_vattr a;
	size_t n;
	char buf[4];

	f = mkfile(&ALICE, root, "f", 0644, NULL);
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_READ | VIBEFS_OPEN_WRITE, &of) == 0);
	/* The last byte a file can have. */
	CHECK(vibefs_vfs_write(V, &ALICE, of, INT64_MAX - 1, "ab", 2, 0, &n) ==
	    EFBIG && n == 0);
	CHECK(vibefs_vfs_write(V, &ALICE, of, INT64_MAX, "a", 1, 0, &n) ==
	    EFBIG && n == 0);
	CHECK(vibefs_vfs_write(V, &ALICE, of, INT64_MAX - 1, "a", 1, 0, &n) ==
	    0 && n == 1);
	a = At(f);
	CHECK(a.va_size == (uint64_t)INT64_MAX);
	CHECK(vibefs_vfs_read(V, of, INT64_MAX - 2, buf, 4, &n) == 0 &&
	    n == 2 && buf[0] == 0 && buf[1] == 'a');
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, INT64_MAX - 10, 11, 0) == EFBIG);
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, INT64_MAX, 1, 0) == EFBIG);
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, 0, 0, 0) == EINVAL);
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, 0, -5, 0) == EINVAL);
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, -1, 5, 0) == EINVAL);
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, 0, 5, 0x40) == EINVAL);
	CHECK(vibefs_vfs_write(V, &ALICE, of, 1ll << 40, "m", 1, 0, &n) == 0 &&
	    n == 1);
	CHECK(At(f).va_size == (uint64_t)INT64_MAX);
	CHECK(At(f).va_blocks <= 8 * 8);
	CHECK(Trunc(&ALICE, f, 0) == 0);
	CHECK(At(f).va_size == 0 && At(f).va_blocks == 0);
	/* Appending when the file is at its limit. */
	CHECK(Trunc(&ALICE, f, (uint64_t)INT64_MAX) == 0);
	CHECK(vibefs_vfs_write(V, &ALICE, of, 0, "a", 1, VIBEFS_IO_APPEND,
	    &n) == EFBIG && n == 0);
	CHECK(vibefs_vfs_write(V, &ALICE, of, 0, "a", 0, VIBEFS_IO_APPEND,
	    &n) == 0);
	CHECK(Trunc(&ALICE, f, 10) == 0);
	CHECK(vibefs_vfs_write(V, &ALICE, of, 0, "a", 1, VIBEFS_IO_APPEND,
	    &n) == 0 && n == 1);
	CHECK(At(f).va_size == 11);
	Close(of);
	P(f);
	end(root);
}

static void
test_write_priv(void)
{
	struct vibefs_ic *root = begin("vfs-priv", 0), *f;
	struct vibefs_vfile *of;
	size_t n;

	f = mkfile(&ALICE, root, "f", 0666, "abc");
	CHECK(Chmod(&ALICE, f, 06777) == 0);
	CHECK(Open(&BOB, f, VIBEFS_OPEN_WRITE, &of) == 0);
	/* Nothing written: nothing cleared. */
	CHECK(vibefs_vfs_write(V, &BOB, of, 0, "x", 0, 0, &n) == 0);
	CHECK(At(f).va_mode == (VIBEFS_S_IFREG | 06777));
	CHECK(vibefs_vfs_write(V, &BOB, of, 0, "x", 1, 0, &n) == 0 && n == 1);
	CHECK(At(f).va_mode == (VIBEFS_S_IFREG | 0777));
	Close(of);
	CHECK(Chmod(&ALICE, f, 06777) == 0);
	CHECK(Open(&ROOT, f, VIBEFS_OPEN_WRITE, &of) == 0);
	CHECK(vibefs_vfs_write(V, &ROOT, of, 0, "x", 1, 0, &n) == 0 && n == 1);
	CHECK(At(f).va_mode == (VIBEFS_S_IFREG | 06777));
	Close(of);
	/* The same for an append and for the owner. */
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_WRITE | VIBEFS_OPEN_APPEND, &of) ==
	    0);
	CHECK(vibefs_vfs_write(V, &ALICE, of, 0, "x", 1, 0, &n) == 0 && n == 1);
	CHECK(At(f).va_mode == (VIBEFS_S_IFREG | 0777));
	Close(of);
	P(f);
	end(root);
}

static void
test_fh(void)
{
	struct vibefs_ic *root = begin("vfs-fh", 0), *f, *g, *d, *y;
	uint8_t fh[VIBEFS_FH_SIZE], bad[VIBEFS_FH_SIZE];
	struct vibefs_vattr a;
	vibefs_ino_t ino;
	unsigned i;

	f = mkfile(&ALICE, root, "f", 0644, "x");
	d = mkdir_for(root, "d", 1000, 1000, 0755);
	a = At(f);
	CHECK(vibefs_vfs_fh_make(f, fh) == 0);
	/* Little endian: inode, generation, subvolume. */
	for (i = 0; i < 8; i++) {
		CHECK(fh[i] == (uint8_t)(a.va_ino >> (8 * i)));
		CHECK(fh[8 + i] == (uint8_t)(a.va_gen >> (8 * i)));
	}
	CHECK(fh[16] == 0 && fh[17] == 0 && fh[18] == 0 && fh[19] == 0);
	y = NULL;
	CHECK(vibefs_vfs_fh_get(V, fh, sizeof(fh), &y) == 0 && y == f);
	P(y);
	/* Directories and the root. */
	CHECK(vibefs_vfs_fh_make(d, bad) == 0);
	CHECK(vibefs_vfs_fh_get(V, bad, sizeof(bad), &y) == 0 && y == d);
	P(y);
	CHECK(vibefs_vfs_fh_make(root, bad) == 0);
	CHECK(vibefs_vfs_fh_get(V, bad, sizeof(bad), &y) == 0 && y == root);
	P(y);
	/* Lengths. */
	CHECK(vibefs_vfs_fh_get(V, fh, 19, &y) == ESTALE && y == NULL);
	CHECK(vibefs_vfs_fh_get(V, fh, 0, &y) == ESTALE);
	CHECK(vibefs_vfs_fh_get(V, fh, 21, &y) == ESTALE);
	/* Wrong generation, subvolume, number. */
	memcpy(bad, fh, sizeof(bad));
	bad[8] ^= 1;
	CHECK(vibefs_vfs_fh_get(V, bad, sizeof(bad), &y) == ESTALE);
	memcpy(bad, fh, sizeof(bad));
	bad[15] ^= 0x80;
	CHECK(vibefs_vfs_fh_get(V, bad, sizeof(bad), &y) == ESTALE);
	memcpy(bad, fh, sizeof(bad));
	bad[16] = 1;
	CHECK(vibefs_vfs_fh_get(V, bad, sizeof(bad), &y) == ESTALE);
	memcpy(bad, fh, sizeof(bad));
	bad[19] = 0x80;
	CHECK(vibefs_vfs_fh_get(V, bad, sizeof(bad), &y) == ESTALE);
	memset(bad, 0, sizeof(bad));
	CHECK(vibefs_vfs_fh_get(V, bad, sizeof(bad), &y) == ESTALE);
	memset(bad, 0xff, sizeof(bad));
	CHECK(vibefs_vfs_fh_get(V, bad, sizeof(bad), &y) == ESTALE);
	memcpy(bad, fh, sizeof(bad));
	bad[0] ^= 0x7;	/* another inode of the group: free or not */
	CHECK(vibefs_vfs_fh_get(V, bad, sizeof(bad), &y) == ESTALE);
	/* Deleted and its number used again: the old handle is stale. */
	ino = a.va_ino;
	CHECK(Un(&ALICE, root, "f") == 0);
	CHECK(vibefs_vfs_fh_get(V, fh, sizeof(fh), &y) == ESTALE);	/* held */
	P(f);
	CHECK(vibefs_vfs_fh_get(V, fh, sizeof(fh), &y) == ESTALE);
	g = mkfile(&ALICE, root, "g", 0644, "y");
	CHECK(vibefs_vfs_fh_get(V, fh, sizeof(fh), &y) == ESTALE);
	if (At(g).va_ino == ino)
		CHECK(At(g).va_gen != a.va_gen);
	else
		fprintf(stderr, "note: inode number not reused\n");
	/* The new file is found by its own handle. */
	CHECK(vibefs_vfs_fh_make(g, bad) == 0);
	CHECK(vibefs_vfs_fh_get(V, bad, sizeof(bad), &y) == 0 && y == g);
	P(y);
	/* A handle works after the file left memory and after a remount. */
	P(g);
	P(d);
	P(root);
	vunmount();
	CHECK(vmount(0, 0) == 0);
	CHECK(vibefs_vfs_fh_get(V, bad, sizeof(bad), &y) == 0);
	CHECK(y != NULL && reads_as(y, "y"));
	P(y);
	/* vget. */
	CHECK(vibefs_vfs_vget(V, a.va_ino, &y) == 0 || y == NULL);
	P(y);
	CHECK(vibefs_vfs_vget(V, 0, &y) == ENOENT && y == NULL);
	CHECK(vibefs_vfs_vget(V, vibefs_baddr(7, 1) , &y) == ENOENT);
	root = root_node();
	end(root);
}

static void
test_statvfs(void)
{
	struct vibefs_ic *root = begin("vfs-statvfs", 0), *f;
	struct vibefs_vstat s0, s1, s2, sr;
	struct vibefs_alloc_stats st;
	char big[BS * 64];
	unsigned i;

	memset(big, 'z', sizeof(big));
	settle();
	vibefs_vfs_statvfs(V, &s0);
	CHECK(s0.vs_frsize == 4096 && s0.vs_bsize == 4096);
	CHECK(s0.vs_blocks > 0 && s0.vs_bfree <= s0.vs_blocks);
	CHECK(s0.vs_bfree > 60000);
	CHECK(s0.vs_files > 0 && s0.vs_ffree == s0.vs_files &&
	    s0.vs_favail == s0.vs_ffree);
	CHECK(s0.vs_namemax == 255 && s0.vs_flag == 0);
	CHECK(s0.vs_fsid != 0);
	vibefs_alloc_get_stats(vibefs_vfs_mount_of(V)->mnt_alloc, &st);
	CHECK(s0.vs_bfree == st.as_free_blocks + st.as_pending);
	/* Available is what is free, less the reserve that data cannot take. */
	CHECK(st.as_reserve == vibefs_alloc_reserve_for(s0.vs_blocks) &&
	    st.as_reserve > 0 && s0.vs_bavail == s0.vs_bfree - st.as_reserve);
	CHECK(s0.vs_ffree >= st.as_free_inodes);
	/* The inodes are the free ones plus those new groups could hold. */
	CHECK(s0.vs_bfree == st.as_free_blocks + st.as_pending);
	CHECK(s0.vs_ffree == st.as_free_inodes + (s0.vs_bfree /
	    VIBEFS_INODE_GROUP_BLOCKS) * VIBEFS_INODE_GROUP);
	CHECK(s0.vs_ffree > st.as_free_inodes + 1000);
	/* Usage by disk says what df says, and the disks add up to it. */
	{
		struct vibefs_vusage us;
		uint64_t t = 0, fr = 0, av = 0;
		unsigned k;

		CHECK(vibefs_mount_usage(vibefs_vfs_mount_of(V), &us) == 0);
		CHECK(us.u_total == s0.vs_blocks && us.u_free == s0.vs_bfree &&
		    us.u_avail == s0.vs_bavail && us.u_ndisks >= 1);
		for (k = 0; k < us.u_ndisks; k++) {
			t += us.u_disk[k].ud_total;
			fr += us.u_disk[k].ud_free;
			av += us.u_disk[k].ud_avail;
			CHECK(us.u_disk[k].ud_name[0] != 0 &&
			    us.u_disk[k].ud_avail <= us.u_disk[k].ud_free);
		}
		CHECK(t == us.u_total && fr == us.u_free && av == us.u_avail);
	}
	/* Free space is never more than the space. */
	{
		struct vibefs_fs *fs = vibefs_vfs_mount_of(V)->mnt_fs;
		uint32_t sizes[64], r, nact = 0;

		CHECK(fs->fs_nregions <= 64);
		for (r = 0; r < fs->fs_nregions && r < 64; r++) {
			sizes[r] = vibefs_le32_get(&fs->fs_rmap[r].rm_size);
			if (fs->fs_rmap[r].rm_state == VIBEFS_REGION_ACTIVE) {
				vibefs_le32_set(&fs->fs_rmap[r].rm_size, 1);
				nact++;
			}
		}
		CHECK(nact > 0);
		vibefs_vfs_statvfs(V, &s1);
		CHECK(s1.vs_blocks == nact && s1.vs_bfree == nact &&
		    s1.vs_bavail == 0);
		for (r = 0; r < fs->fs_nregions && r < 64; r++)
			vibefs_le32_set(&fs->fs_rmap[r].rm_size, sizes[r]);
	}
	/* 4 MiB of data take at least 1024 blocks. */
	f = mkfile(&ALICE, root, "f", 0644, NULL);
	for (i = 0; i < 16; i++)
		CHECK(put_data(&ALICE, f, (int64_t)i * (int64_t)sizeof(big),
		    big, sizeof(big)) == 0);
	vibefs_vfs_statvfs(V, &s1);
	CHECK(s1.vs_blocks == s0.vs_blocks);
	CHECK(s1.vs_bfree + 1024 <= s0.vs_bfree);
	CHECK(s1.vs_bfree + 1100 >= s0.vs_bfree);	/* and not much more */
	/* Deleting gives the space back at once, as the layer counts it. */
	CHECK(Un(&ALICE, root, "f") == 0);
	P(f);
	vibefs_vfs_statvfs(V, &s2);
	CHECK(s2.vs_bfree == s0.vs_bfree || s2.vs_bfree + 8 >= s0.vs_bfree);
	CHECK(s2.vs_bfree > s1.vs_bfree + 1000);
	/* A read-only mount reads the same numbers from the region headers. */
	settle();
	vibefs_vfs_statvfs(V, &s2);
	P(root);
	vunmount();
	CHECK(vmount(VIBEFS_MNT_RDONLY, 0) == 0);
	vibefs_vfs_statvfs(V, &sr);
	CHECK(sr.vs_blocks == s2.vs_blocks);
	CHECK(sr.vs_bfree + 8 >= s2.vs_bfree && s2.vs_bfree + 8 >= sr.vs_bfree);
	CHECK(sr.vs_flag == VIBEFS_VS_RDONLY);
	/* Counted from the headers, the inodes are the same too. */
	CHECK(sr.vs_files == s2.vs_files && sr.vs_ffree == s2.vs_ffree &&
	    sr.vs_favail == s2.vs_favail);
	CHECK(sr.vs_files > 1000);
	CHECK(sr.vs_bfree <= sr.vs_blocks && sr.vs_bavail == sr.vs_bfree);
	root = root_node();
	CHECK(vibefs_vfs_access(V, &ROOT, root, VIBEFS_ACC_W) == EROFS);
	CHECK(vibefs_vfs_access(V, &ROOT, root, VIBEFS_ACC_R | VIBEFS_ACC_X) == 0);
	end(root);
}

/* Sets the times of the in-memory inode (the layer below has no way). */
static void
set_times(struct vibefs_ic *n, int64_t atime, int64_t mtime, int64_t ctime)
{
	struct vibefs_timespec t;

	vibefs_mutex_lock(&n->ic_lock);
	t.ts_nsec = 0;
	t.ts_sec = atime;
	vibefs_time_set(&n->ic_di.i_atime, &t);
	t.ts_sec = mtime;
	vibefs_time_set(&n->ic_di.i_mtime, &t);
	t.ts_sec = ctime;
	vibefs_time_set(&n->ic_di.i_ctime, &t);
	vibefs_mutex_unlock(&n->ic_lock);
}

/* The same, with nanoseconds. */
static void
set_times_ns(struct vibefs_ic *n, struct vibefs_timespec a,
    struct vibefs_timespec m, struct vibefs_timespec c)
{
	vibefs_mutex_lock(&n->ic_lock);
	vibefs_time_set(&n->ic_di.i_atime, &a);
	vibefs_time_set(&n->ic_di.i_mtime, &m);
	vibefs_time_set(&n->ic_di.i_ctime, &c);
	vibefs_mutex_unlock(&n->ic_lock);
}

static int64_t
atime_after_read(struct vibefs_ic *n)
{
	struct vibefs_vfile *of;
	char c;
	size_t k;

	CHECK(Open(&ROOT, n, VIBEFS_OPEN_READ, &of) == 0);
	CHECK(vibefs_vfs_read(V, of, 0, &c, 1, &k) == 0);
	Close(of);
	return At(n).va_atime.ts_sec;
}

static void
atime_policy(int vflags, int expect_modes[11])
{
	struct vibefs_ic *root = begin("vfs-atime", vflags), *f;
	struct vibefs_timespec now;
	int64_t t, day = 86400;
	struct vibefs_timespec a, m, c;
	unsigned k = 0;

	vibefs_os_realtime(&now);
	t = now.ts_sec;
	f = mkfile(&ROOT, root, "f", 0644, "abc");
	/* atime newer than mtime and ctime, recent: only strict updates. */
	set_times(f, t - 100, t - 200, t - 150);
	CHECK((atime_after_read(f) != t - 100) == expect_modes[k++]);
	/* atime older than mtime. */
	set_times(f, t - 300, t - 200, t - 400);
	CHECK((atime_after_read(f) != t - 300) == expect_modes[k++]);
	/* atime older than ctime. */
	set_times(f, t - 300, t - 400, t - 200);
	CHECK((atime_after_read(f) != t - 300) == expect_modes[k++]);
	/* atime equal to mtime. */
	set_times(f, t - 300, t - 300, t - 400);
	CHECK((atime_after_read(f) != t - 300) == expect_modes[k++]);
	/* atime more than a day old, but newer than the others. */
	set_times(f, t - 2 * day, t - 3 * day, t - 3 * day);
	CHECK((atime_after_read(f) != t - 2 * day) == expect_modes[k++]);
	/* just under a day. */
	set_times(f, t - day + 600, t - 3 * day, t - 3 * day);
	CHECK((atime_after_read(f) != t - day + 600) == expect_modes[k++]);
	/* exactly a day (and the time to read is not negative): due. */
	set_times(f, t - day, t - 3 * day, t - 3 * day);
	CHECK((atime_after_read(f) != t - day) == expect_modes[k++]);
	/* Same second as mtime, later in it: not older, so not due; earlier: due. */
	a.ts_sec = m.ts_sec = t - 300;
	c.ts_sec = t - 400;
	a.ts_nsec = 20;
	m.ts_nsec = 10;
	c.ts_nsec = 0;
	set_times_ns(f, a, m, c);
	CHECK((atime_after_read(f) != t - 300) == expect_modes[k++]);
	a.ts_nsec = 10;
	m.ts_nsec = 20;
	set_times_ns(f, a, m, c);
	CHECK((atime_after_read(f) != t - 300) == expect_modes[k++]);
	/* The same against ctime. */
	a.ts_nsec = 20;
	m.ts_sec = t - 400;
	m.ts_nsec = 0;
	c.ts_sec = t - 300;
	c.ts_nsec = 10;
	set_times_ns(f, a, m, c);
	CHECK((atime_after_read(f) != t - 300) == expect_modes[k++]);
	c.ts_nsec = 30;
	set_times_ns(f, a, m, c);
	CHECK((atime_after_read(f) != t - 300) == expect_modes[k++]);
	P(f);
	end(root);
}

static void
test_atime(void)
{
	int rel[11] = { 0, 1, 1, 1, 1, 0, 1, 0, 1, 0, 1 };
	int none[11] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
	int strict[11] = { 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1 };
	struct vibefs_ic *root, *f, *l, *d;
	struct vibefs_vfile *of;
	struct vibefs_vattr b;
	unsigned cnt = 0;
	char buf[8];
	int eof;
	size_t n;

	atime_policy(0, rel);
	atime_policy(VIBEFS_VFS_NOATIME, none);
	atime_policy(VIBEFS_VFS_STRICTATIME, strict);
	/* readdir and readlink update it (relatime); a write does not. */
	root = begin("vfs-atime2", 0);
	d = mkdir_for(root, "d", 0, 0, 0755);
	set_times(d, 100, 200, 150);
	CHECK(vibefs_vfs_readdir(V, &ROOT, d, 0, names_fn, &cnt, &eof) == 0);
	CHECK(At(d).va_atime.ts_sec > 1000);
	CHECK(vibefs_vfs_symlink(V, &ROOT, root, "l", 1, "tt", 2, &l) == 0);
	set_times(l, 100, 200, 150);
	CHECK(vibefs_vfs_readlink(V, l, buf, sizeof(buf), &n) == 0 && n == 2);
	CHECK(At(l).va_atime.ts_sec > 1000);
	f = mkfile(&ROOT, root, "f", 0644, NULL);
	set_times(f, 100, 200, 150);
	CHECK(Open(&ROOT, f, VIBEFS_OPEN_WRITE, &of) == 0);
	CHECK(vibefs_vfs_write(V, &ROOT, of, 0, "w", 1, 0, &n) == 0);
	b = At(f);
	CHECK(b.va_atime.ts_sec == 100 && b.va_mtime.ts_sec > 1000 &&
	    b.va_ctime.ts_sec > 1000);
	Close(of);
	/* A lookup does not touch the directory's atime. */
	set_times(d, 100, 200, 150);
	CHECK(Lk(&ROOT, d, "none", NULL) == ENOENT);
	CHECK(At(d).va_atime.ts_sec == 100);
	/* A read-only mount never writes an atime (and does not fail). */
	P(d);
	P(l);
	P(f);
	P(root);
	vunmount();
	CHECK(vmount(VIBEFS_MNT_RDONLY, 0) == 0);
	root = root_node();
	f = Look(&ROOT, root, "f");
	{
		unsigned w = wdev_writes(ti.w[0]);

		set_times(f, 100, 200, 150);
		CHECK(atime_after_read(f) == 100);
		CHECK(vibefs_vfs_sync(V) == 0);
		CHECK(wdev_writes(ti.w[0]) == w);
	}
	P(f);
	end(root);
}

static void
test_limits(void)
{
	struct vibefs_ic *root = begin("vfs-limits", 0), *d, *f, *n;
	char name[300], target[5000];

	memset(name, 'n', sizeof(name));
	memset(target, 't', sizeof(target));
	d = mkdir_for(root, "d", 1000, 1000, 0777);
	/* Names: 255 bytes is the longest, empty and slash are invalid. */
	CHECK(vibefs_vfs_create(V, &ALICE, d, name, 255, 0644, &n) == 0);
	P(n);
	CHECK(vibefs_vfs_create(V, &ALICE, d, name, 256, 0644, &n) ==
	    ENAMETOOLONG && n == NULL);
	CHECK(vibefs_vfs_mkdir(V, &ALICE, d, name, 256, 0755, &n) ==
	    ENAMETOOLONG);
	CHECK(vibefs_vfs_symlink(V, &ALICE, d, name, 256, "t", 1, &n) ==
	    ENAMETOOLONG);
	CHECK(vibefs_vfs_lookup(V, &ALICE, d, name, 256, &n) == ENAMETOOLONG);
	CHECK(vibefs_vfs_lookup(V, &ALICE, d, name, 255, &n) == 0);
	P(n);
	CHECK(vibefs_vfs_unlink(V, &ALICE, d, name, 256) == ENAMETOOLONG);
	CHECK(vibefs_vfs_rmdir(V, &ALICE, d, name, 256) == ENAMETOOLONG);
	CHECK(vibefs_vfs_rename(V, &ALICE, d, name, 256, d, "x", 1) ==
	    ENAMETOOLONG);
	CHECK(vibefs_vfs_rename(V, &ALICE, d, name, 255, d, name, 256) ==
	    ENAMETOOLONG);
	CHECK(vibefs_vfs_create(V, &ALICE, d, "", 0, 0644, &n) == EINVAL);
	CHECK(vibefs_vfs_create(V, &ALICE, d, "a/b", 3, 0644, &n) == EINVAL);
	CHECK(vibefs_vfs_create(V, &ALICE, d, "a\0b", 3, 0644, &n) == EINVAL);
	CHECK(vibefs_vfs_rename(V, &ALICE, d, ".", 1, d, "x", 1) == EINVAL);
	CHECK(vibefs_vfs_rename(V, &ALICE, d, name, 255, d, "..", 2) ==
	    EINVAL);
	/* Link targets: 4095 is the longest. */
	CHECK(vibefs_vfs_symlink(V, &ALICE, d, "l", 1, target, 4095, &n) == 0);
	CHECK(At(n).va_size == 4095);
	{
		char *back = malloc(5000);
		size_t len;

		CHECK(back != NULL && vibefs_vfs_readlink(V, n, back, 5000,
		    &len) == 0 && len == 4095 && memcmp(back, target, 4095) ==
		    0);
		free(back);
	}
	P(n);
	CHECK(vibefs_vfs_symlink(V, &ALICE, d, "l2", 2, target, 4096, &n) ==
	    ENAMETOOLONG);
	CHECK(vibefs_vfs_symlink(V, &ALICE, d, "l2", 2, target, 0, &n) ==
	    EINVAL);
	CHECK(VIBEFS_VFS_PATH_MAX == 4096 && VIBEFS_VFS_NAME_MAX == 255);
	/* ENOTEMPTY, EEXIST, EISDIR, ENOTDIR. */
	f = mkfile(&ALICE, d, "f", 0644, NULL);
	CHECK(Md(&ALICE, d, "dir", 0755, &n) == 0);
	CHECK(Cr(&ALICE, n, "in", 0644, NULL) == 0);
	CHECK(Rd(&ALICE, d, "dir") == ENOTEMPTY);
	CHECK(Rd(&ALICE, d, "f") == ENOTDIR);
	CHECK(Un(&ALICE, d, "dir") == EISDIR);
	CHECK(Rd(&ALICE, d, ".") == EINVAL);
	CHECK(Rd(&ALICE, d, "..") == ENOTEMPTY);
	CHECK(Un(&ALICE, d, ".") == EISDIR);
	CHECK(Un(&ALICE, d, "..") == EISDIR);
	CHECK(Cr(&ALICE, d, "dir", 0644, NULL) == EEXIST);
	CHECK(Md(&ALICE, d, "f", 0755, NULL) == EEXIST);
	CHECK(Ln(&ALICE, d, "f", f) == EEXIST);
	CHECK(Ln(&ALICE, d, "d2", n) == EPERM);	/* a directory */
	CHECK(Mv(&ALICE, d, "f", d, "dir") == EISDIR);
	CHECK(Mv(&ALICE, d, "dir", d, "f") == ENOTDIR);
	CHECK(Mv(&ALICE, d, "dir", d, "dir") == 0);
	P(n);
	/* EMLINK: files and directories at the largest link count. */
	{
		struct vibefs_iattr ia;

		memset(&ia, 0, sizeof(ia));
		ia.ia_nlink = UINT32_MAX;
		CHECK(vibefs_ic_setattr(f, VIBEFS_IA_NLINK, &ia) == 0);
		CHECK(Ln(&ALICE, d, "more", f) == EMLINK);
		ia.ia_nlink = 1;
		CHECK(vibefs_ic_setattr(f, VIBEFS_IA_NLINK, &ia) == 0);
		CHECK(Ln(&ALICE, d, "more", f) == 0);
		CHECK(At(f).va_nlink == 2);
		ia.ia_nlink = UINT32_MAX;
		CHECK(vibefs_ic_setattr(d, VIBEFS_IA_NLINK, &ia) == 0);
		CHECK(Md(&ALICE, d, "sub", 0755, NULL) == EMLINK);
		CHECK(Cr(&ALICE, d, "fine", 0644, NULL) == 0);
		ia.ia_nlink = 3;
		CHECK(vibefs_ic_setattr(d, VIBEFS_IA_NLINK, &ia) == 0);
	}
	/* EXDEV: another mount. */
	{
		struct timg t2;
		struct vibefs_vfs *v2 = NULL;
		struct vibefs_ic *r2, *g;
		struct vibefs_vfs *saved = V;
		int e;

		timg_make(&t2, "vfs-limits2", 1, 300 * MIB, 0);
		CHECK(vmount_on(&t2, 0, 0, &v2) == 0);
		CHECK(vibefs_vfs_root(v2, &r2) == 0);
		g = NULL;
		CHECK(vibefs_vfs_create(v2, &ROOT, r2, "g", 1, 0644, &g) == 0);
		e = vibefs_vfs_link(V, &ROOT, d, "x", 1, g);
		CHECK(e == EXDEV);
		e = vibefs_vfs_rename(V, &ROOT, d, "f", 1, r2, "x", 1);
		CHECK(e == EXDEV);
		CHECK(vibefs_vfs_put(v2, g) == 0);
		CHECK(vibefs_vfs_put(v2, r2) == 0);
		CHECK(vibefs_vfs_unmount(v2, 0) == 0);
		timg_close(&t2);
		V = saved;
	}
	P(f);
	P(d);
	end(root);
}

static void
test_fallocate(void)
{
	struct vibefs_ic *root = begin("vfs-falloc", 0), *f;
	struct vibefs_vfile *of;
	char buf[16];
	size_t n;

	f = mkfile(&ALICE, root, "f", 0644, NULL);
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_READ | VIBEFS_OPEN_WRITE, &of) == 0);
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, 0, 1 << 20, 0) == 0);
	CHECK(At(f).va_size == 1u << 20 && At(f).va_blocks >= 2048);
	/* st_blocks counts 512-byte units: eight to a 4 KiB block. */
	{
		struct vibefs_iattr ia;

		vibefs_ic_getattr(f, &ia);
		CHECK(ia.ia_blocks >= 256 && At(f).va_blocks == ia.ia_blocks * 8);
		CHECK(At(f).va_blocks < 2048 + 8 * 64);
	}
	CHECK(vibefs_vfs_read(V, of, 1000, buf, 16, &n) == 0 && n == 16 &&
	    buf[0] == 0 && buf[15] == 0);
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, 2 << 20, 4096,
	    VIBEFS_FALLOC_KEEP_SIZE) == 0);
	CHECK(At(f).va_size == 1u << 20);
	CHECK(vibefs_vfs_write(V, &ALICE, of, 100, "data", 4, 0, &n) == 0);
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, 0, 1 << 20, 0) == 0);
	CHECK(vibefs_vfs_read(V, of, 100, buf, 4, &n) == 0 &&
	    memcmp(buf, "data", 4) == 0);
	Close(of);
	CHECK(Open(&ALICE, root, VIBEFS_OPEN_READ, &of) == 0);
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, 0, 10, 0) == EBADF);
	Close(of);
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_WRITE, &of) == 0);
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, 0, 0, 0) == EINVAL);
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, 5, 0, 0) == EINVAL);
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, 0, -1, 0) == EINVAL);
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, -1, 10, 0) == EINVAL);
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, 0, 1, 0) == 0);
	Close(of);
	P(f);
	end(root);
}

/*
 * R30: a disk that fails leaves the file system read-only.
 */

static void
test_failed_state(void)
{
	struct vibefs_ic *root = begin("vfs-r30", 0), *f, *d, *g, *fifo, *lnk;
	struct vibefs_vfile *of;
	struct vibefs_vstat s;
	unsigned w;
	size_t n;
	char buf[8];

	f = mkfile(&ALICE, root, "f", 0644, "confirmed");
	d = mkdir_for(root, "d", 1000, 1000, 0755);
	CHECK(vibefs_vfs_symlink(V, &ROOT, root, "lnk", 3, "f", 1, &lnk) == 0);
	CHECK(vibefs_vfs_mknod(V, &ROOT, root, "fifo", 4, VIBEFS_S_IFIFO, 0644,
	    0, 0, &fifo) == 0);
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_READ | VIBEFS_OPEN_WRITE, &of) == 0);
	settle();
	CHECK(vibefs_vfs_access(V, &ROOT, d, VIBEFS_ACC_W) == 0);
	CHECK(vibefs_vfs_access(V, &ROOT, lnk, VIBEFS_ACC_W) == 0);
	CHECK(vibefs_vfs_failed(V) == 0 && vibefs_vfs_rdonly(V) == 0);
	vibefs_vfs_statvfs(V, &s);
	CHECK(s.vs_flag == 0);
	/* The OS layer says a disk went. The first cause stays. */
	vibefs_vfs_fail(V, ENXIO);
	CHECK(vibefs_vfs_failed(V) == ENXIO && vibefs_vfs_rdonly(V));
	vibefs_vfs_fail(V, EIO);
	CHECK(vibefs_vfs_failed(V) == ENXIO);
	vibefs_vfs_statvfs(V, &s);
	CHECK(s.vs_flag == VIBEFS_VS_RDONLY);
	/* Every change is refused before it starts, with no I/O at all. */
	w = wdev_writes(ti.w[0]);
	g = NULL;
	CHECK(Cr(&ROOT, root, "x", 0644, &g) == EROFS && g == NULL);
	CHECK(Md(&ROOT, root, "x", 0755, NULL) == EROFS);
	CHECK(vibefs_vfs_symlink(V, &ROOT, root, "x", 1, "t", 1, NULL) ==
	    EROFS);
	CHECK(vibefs_vfs_mknod(V, &ROOT, root, "x", 1, VIBEFS_S_IFIFO, 0644,
	    0, 0, NULL) == EROFS);
	CHECK(Ln(&ROOT, root, "x", f) == EROFS);
	CHECK(Un(&ROOT, root, "f") == EROFS);
	CHECK(Rd(&ROOT, root, "d") == EROFS);
	CHECK(Mv(&ROOT, root, "f", root, "x") == EROFS);
	CHECK(Chmod(&ROOT, f, 0600) == EROFS);
	CHECK(Trunc(&ROOT, f, 0) == EROFS);
	CHECK(vibefs_vfs_write(V, &ROOT, of, 0, "x", 1, 0, &n) == EROFS &&
	    n == 0);
	CHECK(vibefs_vfs_write(V, &ROOT, of, 0, "x", 1, VIBEFS_IO_APPEND,
	    &n) == EROFS);
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, 0, 10, 0) == EROFS);
	CHECK(Open(&ROOT, f, VIBEFS_OPEN_WRITE, NULL) == EROFS);
	CHECK(vibefs_vfs_access(V, &ROOT, f, VIBEFS_ACC_W) == EROFS);
	CHECK(vibefs_vfs_access(V, &ROOT, d, VIBEFS_ACC_W) == EROFS);
	CHECK(vibefs_vfs_access(V, &ROOT, root, VIBEFS_ACC_W) == EROFS);
	CHECK(vibefs_vfs_access(V, &ROOT, lnk, VIBEFS_ACC_W) == EROFS);
	/* Nodes that carry no data are not read-only for it. */
	CHECK(vibefs_vfs_access(V, &ROOT, fifo, VIBEFS_ACC_W) == 0);
	CHECK(vibefs_vfs_access(V, &ROOT, d, VIBEFS_ACC_R) == 0);
	CHECK(vibefs_vfs_access(V, &ROOT, f, VIBEFS_ACC_R) == 0);
	CHECK(Open(&ROOT, f, VIBEFS_OPEN_READ, NULL) == 0);
	CHECK(wdev_writes(ti.w[0]) == w);
	/* Reading goes on, and no access time is written. */
	CHECK(vibefs_vfs_read(V, of, 0, buf, 4, &n) == 0 && n == 4 &&
	    memcmp(buf, "conf", 4) == 0);
	CHECK(Lk(&ALICE, root, "f", NULL) == 0);
	CHECK(Lk(&ALICE, root, "nope", NULL) == ENOENT);
	{
		unsigned cnt = 0;
		int eof;

		CHECK(vibefs_vfs_readdir(V, &ROOT, root, 0, names_fn, &cnt,
		    &eof) == 0 && eof && cnt == 6);
	}
	CHECK(wdev_writes(ti.w[0]) == w);
	/* The disk is back (this one never really went): sync still works. */
	CHECK(vibefs_vfs_sync(V) == 0);
	Close(of);
	P(f);
	P(d);
	P(lnk);
	P(fifo);
	P(root);
	/* Unmounting writes what the cache has: the labels end clean. */
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(fs_problems() == 0);
	/* A new mount starts over. */
	CHECK(vmount(0, 0) == 0);
	CHECK(vibefs_vfs_failed(V) == 0);
	root = root_node();
	CHECK(Cr(&ROOT, root, "x", 0644, NULL) == 0);
	end(root);
}

/* An error of a device (as the OS reports it) while changing: read-only. */
static void
test_failed_io(void)
{
	struct vibefs_ic *root = begin("vfs-r30io", 0), *f, *g;
	struct vibefs_vfile *of;
	size_t n;
	char buf[16];
	int e;

	f = mkfile(&ALICE, root, "f", 0644, "confirmed");
	settle();
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_READ | VIBEFS_OPEN_WRITE, &of) == 0);
	/* A write that fails with EIO makes it read-only. */
	wdev_set_fail(ti.w[0], 1);
	e = put_data(&ALICE, f, 0, "XXXXXXXXXXXXXXXXXXXX", 20);
	CHECK(e == 0);		/* inline: it only reaches the cache */
	e = vibefs_vfs_sync(V);
	CHECK(e == EIO);
	CHECK(vibefs_vfs_failed(V) == EIO);
	g = NULL;
	CHECK(Cr(&ROOT, root, "x", 0644, &g) == EROFS && g == NULL);
	CHECK(vibefs_vfs_write(V, &ALICE, of, 0, "y", 1, 0, &n) == EROFS);
	/* Reading still gives what is in memory. */
	CHECK(vibefs_vfs_read(V, of, 0, buf, 4, &n) == 0 && n == 4 &&
	    memcmp(buf, "XXXX", 4) == 0);
	Close(of);
	P(f);
	P(root);
	/* The disk stays bad: the unmount cannot write and says so. */
	CHECK(vibefs_vfs_unmount(V, 0) == EIO);
	V = NULL;
	wdev_set_fail(ti.w[0], 0);
	/* Dirty labels: a read-write mount needs -f; read-only works. */
	{
		int e = vmount(0, 0);

		/*
		 * R30 with the journal: the disk is back and the next mount
		 * for writing needs no force, the replay mends the dirty
		 * labels and what was confirmed stays. Without a journal the
		 * labels are dirty and a mount for writing is refused.
		 */
		if (getenv("VIBEFS_TEST_JOURNAL") != NULL) {
			CHECK(e == 0);
			if (e == 0) {
				root = root_node();
				f = Look(&ROOT, root, "f");
				CHECK(reads_as(f, "confirmed"));
				P(f);
				P(root);
			}
		} else
			CHECK(e == EROFS);
		if (e == 0) {
			CHECK(vibefs_vfs_unmount(V, 0) == 0);
			V = NULL;
		}
	}
	CHECK(vmount(VIBEFS_MNT_RDONLY, 0) == 0);
	root = root_node();
	f = Look(&ROOT, root, "f");
	CHECK(reads_as(f, "confirmed"));	/* what was confirmed is there */
	P(f);
	P(root);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(fs_problems() == 0);
	CHECK(vmount(VIBEFS_MNT_FORCE, 0) == 0);
	root = root_node();
	f = Look(&ROOT, root, "f");
	CHECK(reads_as(f, "confirmed"));
	P(f);
	end(root);
}

/* ENXIO (a disk that is not there) maps to EIO and makes it read-only. */
static void
test_enxio(void)
{
	struct vibefs_ic *root = begin("vfs-enxio", 0), *f;
	struct vibefs_vfile *of;
	size_t n;
	char buf[BS], big[BS];
	int e;

	memset(big, 'k', sizeof(big));
	f = mkfile(&ALICE, root, "f", 0644, NULL);
	CHECK(put_data(&ALICE, f, 0, big, sizeof(big)) == 0);
	settle();
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_READ, &of) == 0);
	CHECK(vibefs_vfs_errno(ENXIO) == EIO && vibefs_vfs_errno(ENODEV) == EIO);
	CHECK(vibefs_vfs_errno(EBADMSG) == EIO);
	CHECK(vibefs_vfs_errno(ENOSPC) == ENOSPC &&
	    vibefs_vfs_errno(EROFS) == EROFS && vibefs_vfs_errno(ESTALE) ==
	    ESTALE && vibefs_vfs_errno(0) == 0 &&
	    vibefs_vfs_errno(EIO) == EIO && vibefs_vfs_errno(EINVAL) == EINVAL);
	/* A read failing with EIO: EIO, and the file system stays writable. */
	wdev_set_read_fail(ti.w[0], 1, 0, UINT64_MAX);
	e = vibefs_vfs_read(V, of, 0, buf, sizeof(buf), &n);
	CHECK(e == EIO && n == 0);
	CHECK(vibefs_vfs_failed(V) == 0);
	/* The same read with the device saying ENXIO: EIO to the caller, and read-only. */
	wdev_set_errno(ti.w[0], ENXIO);
	e = vibefs_vfs_read(V, of, 0, buf, sizeof(buf), &n);
	CHECK(e == EIO && n == 0);
	CHECK(vibefs_vfs_failed(V) == ENXIO);
	CHECK(Cr(&ROOT, root, "x", 0644, NULL) == EROFS);
	wdev_set_read_fail(ti.w[0], 0, 0, 0);
	wdev_set_errno(ti.w[0], 0);
	CHECK(vibefs_vfs_read(V, of, 0, buf, sizeof(buf), &n) == 0 &&
	    n == sizeof(buf) && memcmp(buf, big, sizeof(buf)) == 0);
	Close(of);
	P(f);
	P(root);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

/* A write failing with ENODEV: EIO to the caller, read-only afterwards. */
static void
test_enodev_write(void)
{
	struct vibefs_ic *root = begin("vfs-enodev", 0), *f;
	struct vibefs_vfile *of;
	size_t n;
	char big[BS * 4];
	int e;

	memset(big, 'k', sizeof(big));
	f = mkfile(&ALICE, root, "f", 0644, NULL);
	CHECK(put_data(&ALICE, f, 0, big, sizeof(big)) == 0);
	settle();
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_WRITE, &of) == 0);
	wdev_set_errno(ti.w[0], ENODEV);
	wdev_set_fail(ti.w[0], 1);
	/* File data is written straight to the device. */
	e = vibefs_vfs_write(V, &ALICE, of, BS * 8, big, sizeof(big), 0, &n);
	CHECK(e == EIO && n == 0);
	CHECK(vibefs_vfs_failed(V) == ENODEV);
	CHECK(vibefs_vfs_write(V, &ALICE, of, 0, "a", 1, 0, &n) == EROFS);
	Close(of);
	P(f);
	P(root);
	wdev_set_fail(ti.w[0], 0);
	wdev_set_errno(ti.w[0], 0);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

/* Damaged metadata is EIO, and does not make the file system read-only. */
static void
patch_bad(struct vibefs_inode *di, void *arg)
{
	(void)arg;
	vibefs_le32_set(&di->i_crc, vibefs_le32_get(&di->i_crc) ^ 1);
}

static void
test_ebadmsg(void)
{
	struct vibefs_ic *root = begin("vfs-badmsg", 0), *f, *g;
	vibefs_ino_t ino;
	struct vibefs_fs *fs;
	uint8_t *blk = malloc(BS);
	vibefs_baddr_t a;
	struct vibefs_inode *di;

	f = mkfile(&ALICE, root, "f", 0644, "x");
	ino = vibefs_vfs_ino(f);
	P(f);
	P(root);
	vunmount();
	/* Damage the inode on the disk without fixing its checksum. */
	CHECK(vibefs_fs_open(ti.dev, (unsigned)ti.n, &fs, msg, sizeof(msg)) ==
	    0);
	a = vibefs_baddr(vibefs_ino_region(ino), vibefs_ino_block(ino));
	CHECK(blk != NULL && vibefs_fs_read(fs, a, blk) == 0);
	di = (struct vibefs_inode *)(void *)(blk + vibefs_ino_slot(ino) *
	    VIBEFS_INODE_SIZE);
	patch_bad(di, NULL);
	CHECK(vibefs_fs_write(fs, a, blk) == 0);
	vibefs_fs_close(fs);
	free(blk);
	CHECK(vmount(VIBEFS_MNT_FORCE, 0) == 0);
	root = root_node();
	g = NULL;
	CHECK(Lk(&ROOT, root, "f", &g) == EIO && g == NULL);
	CHECK(vibefs_vfs_failed(V) == 0);
	CHECK(Cr(&ROOT, root, "x", 0644, NULL) == 0);
	CHECK(Un(&ROOT, root, "f") == EIO);	/* it cannot be read */
	CHECK(vibefs_vfs_failed(V) == 0);
	CHECK(Cr(&ROOT, root, "y", 0644, NULL) == 0);
	P(root);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	timg_close(&ti);
}

/* The data block is larger than the 4 KiB unit: sizes follow it. */
static void
test_blocksize(void)
{
	struct vibefs_ic *root, *f;
	struct vibefs_vstat s;
	struct vibefs_iattr ia;

	timg_make_ex(&ti, "vfs-dpb", 1, 300 * MIB, 0, 13);
	CHECK(vmount(0, 0) == 0);
	if (V == NULL)
		exit(1);
	root = root_node();
	CHECK(Chmod(&ROOT, root, 0777) == 0);
	vibefs_vfs_statvfs(V, &s);
	CHECK(s.vs_bsize == 8192 && s.vs_frsize == 4096);
	f = mkfile(&ALICE, root, "f", 0644, "abc");
	CHECK(At(f).va_blksize == 8192);
	CHECK(put_data(&ALICE, f, 0, "x", 1) == 0);
	/* Blocks of 512 bytes, whatever the data block is. */
	CHECK(put_data(&ALICE, f, 1 << 20, "end", 3) == 0);
	vibefs_ic_getattr(f, &ia);
	CHECK(At(f).va_blocks == ia.ia_blocks * 8);
	P(f);
	end(root);
}

/* A node of another subvolume is not seen through this one. */
static void
test_subvol(void)
{
	struct vibefs_ic *root = begin("vfs-subvol", 0), *f, *y;
	uint8_t fh[VIBEFS_FH_SIZE], fh5[VIBEFS_FH_SIZE];
	struct vibefs_iattr ia;
	vibefs_ino_t ino;
	unsigned i;

	f = mkfile(&ALICE, root, "f", 0644, "x");
	ino = vibefs_vfs_ino(f);
	CHECK(vibefs_vfs_fh_make(f, fh) == 0);
	for (i = 16; i < 20; i++)
		CHECK(fh[i] == 0);
	y = NULL;
	CHECK(vibefs_vfs_vget(V, ino, &y) == 0 && y == f);
	P(y);
	CHECK(vibefs_vfs_fh_get(V, fh, sizeof(fh), &y) == 0 && y == f);
	P(y);
	/* The inode moves to subvolume 5: its handle says so. */
	memset(&ia, 0, sizeof(ia));
	ia.ia_subvol = 5;
	CHECK(vibefs_ic_setattr(f, VIBEFS_IA_SUBVOL, &ia) == 0);
	CHECK(vibefs_vfs_fh_make(f, fh5) == 0);
	CHECK(fh5[16] == 5 && fh5[17] == 0 && fh5[18] == 0 && fh5[19] == 0);
	CHECK(memcmp(fh, fh5, 16) == 0);
	CHECK(At(f).va_subvol == 5);
	/* Number or old handle: not here. */
	y = f;
	CHECK(vibefs_vfs_vget(V, ino, &y) == ENOENT && y == NULL);
	CHECK(vibefs_vfs_fh_get(V, fh, sizeof(fh), &y) == ESTALE && y == NULL);
	CHECK(vibefs_vfs_fh_get(V, fh5, sizeof(fh5), &y) == ESTALE && y == NULL);
	/* No reference was left behind by the refusals: back it goes. */
	ia.ia_subvol = 0;
	CHECK(vibefs_ic_setattr(f, VIBEFS_IA_SUBVOL, &ia) == 0);
	CHECK(vibefs_vfs_fh_get(V, fh, sizeof(fh), &y) == 0 && y == f);
	P(y);
	P(f);
	end(root);
}

/* An error code of 0 in the state of failure still means failure. */
static void
test_fail_zero(void)
{
	struct vibefs_ic *root = begin("vfs-fail0", 0);

	CHECK(vibefs_vfs_failed(V) == 0);
	vibefs_vfs_fail(V, 0);
	CHECK(vibefs_vfs_failed(V) == EIO && vibefs_vfs_rdonly(V));
	CHECK(Cr(&ROOT, root, "x", 0644, NULL) == EROFS);
	end(root);
}

static uint32_t
iflags_of(struct vibefs_ic *n)
{
	struct vibefs_iattr ia;

	vibefs_ic_getattr(n, &ia);
	return ia.ia_iflags;
}

/* Everything made in a directory with CIO has it, and only those. */
static void
test_cio_inherit(void)
{
	struct vibefs_ic *root = begin("vfs-cio", 0), *d, *plain, *n, *sub;
	struct vibefs_iattr ia;

	d = mkdir_for(root, "d", 1000, 1000, 0777);
	plain = mkdir_for(root, "plain", 1000, 1000, 0777);
	memset(&ia, 0, sizeof(ia));
	ia.ia_iflags = VIBEFS_IF_CIO;
	CHECK(vibefs_ic_setattr(d, VIBEFS_IA_IFLAGS, &ia) == 0);
	CHECK(Cr(&ALICE, d, "f", 0644, &n) == 0);
	CHECK(iflags_of(n) == VIBEFS_IF_CIO);
	P(n);
	CHECK(Md(&ALICE, d, "sub", 0755, &sub) == 0);
	CHECK(iflags_of(sub) == VIBEFS_IF_CIO);
	CHECK(Cr(&ALICE, sub, "g", 0644, &n) == 0);	/* and on down */
	CHECK(iflags_of(n) == VIBEFS_IF_CIO);
	P(n);
	P(sub);
	CHECK(vibefs_vfs_symlink(V, &ALICE, d, "l", 1, "t", 1, &n) == 0);
	CHECK(iflags_of(n) == VIBEFS_IF_CIO);
	P(n);
	CHECK(vibefs_vfs_mknod(V, &ALICE, d, "p", 1, VIBEFS_S_IFIFO, 0644, 0,
	    0, &n) == 0);
	CHECK(iflags_of(n) == VIBEFS_IF_CIO);
	P(n);
	CHECK(vibefs_vfs_mknod(V, &ROOT, d, "c", 1, VIBEFS_S_IFCHR, 0644, 1,
	    2, &n) == 0);
	CHECK(iflags_of(n) == VIBEFS_IF_CIO);
	P(n);
	/* Not in a directory without it, and the directory itself stays. */
	CHECK(Cr(&ALICE, plain, "f", 0644, &n) == 0);
	CHECK(iflags_of(n) == 0);
	P(n);
	CHECK(Md(&ALICE, plain, "sub", 0755, &sub) == 0);
	CHECK(iflags_of(sub) == 0);
	P(sub);
	CHECK(iflags_of(plain) == 0 && iflags_of(d) == VIBEFS_IF_CIO);
	P(plain);
	P(d);
	end(root);
}

/*
 * The last reference of a deleted file is dropped and the disk fails
 * then: the caller hears of it and the file system becomes read-only
 * (R30), by put and by close.
 */
static void
put_fail_case(int by_close)
{
	struct vibefs_ic *root = begin("vfs-putfail", 0), *f;
	struct vibefs_vfile *of = NULL;
	struct vibefs_mount *m;
	vibefs_ino_t ino;
	int e;

	f = mkfile(&ALICE, root, "f", 0644, "hello");
	if (by_close)
		CHECK(Open(&ALICE, f, VIBEFS_OPEN_READ, &of) == 0);
	CHECK(Un(&ALICE, root, "f") == 0);
	settle();
	ino = vibefs_vfs_ino(f);
	m = vibefs_vfs_mount_of(V);
	if (by_close)
		P(f);
	/* The block of the inode is out of the cache, and cannot be read. */
	vibefs_cache_forget(m->mnt_cache, vibefs_baddr(vibefs_ino_region(ino),
	    vibefs_ino_block(ino)));
	wdev_set_read_fail(ti.w[0], 1, 0, UINT64_MAX);
	if (by_close)
		e = vibefs_vfs_close(V, of);
	else
		e = vibefs_vfs_put(V, f);
	wdev_set_read_fail(ti.w[0], 0, 0, 0);
	CHECK(e == EIO);
	CHECK(vibefs_vfs_failed(V) == EIO && vibefs_vfs_rdonly(V));
	CHECK(Cr(&ROOT, root, "x", 0644, NULL) == EROFS);
	P(root);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	timg_close(&ti);
}

static void
test_put_fail(void)
{
	put_fail_case(0);
	put_fail_case(1);
}

/*
 * SEEK_DATA and SEEK_HOLE (vibefs_vfs_seek): the answers for files in
 * every format (inline, extents in the inode, extent tree), against a
 * map of which data blocks exist, at the start, the middle and the end
 * of every block, with data blocks of 4, 8 and 64 KiB; unwritten
 * extents (data), extents past the end (not data), shrinking, and the
 * errors, which must never put the file system in the failed state.
 */
#define SK_MAXB		100

static struct {
	uint64_t	unit;		/* data block, bytes */
	uint64_t	size;
	int		data[SK_MAXB];
} sk;

/* The oracle: -1 stands for ENXIO. */
static int64_t
sk_expect(int64_t off, int whence)
{
	uint64_t nb = (sk.size + sk.unit - 1) / sk.unit, b;

	if ((uint64_t)off >= sk.size)
		return -1;
	b = (uint64_t)off / sk.unit;
	if (whence == VIBEFS_SEEK_DATA) {
		if (sk.data[b])
			return off;
		for (b++; b < nb; b++)
			if (sk.data[b])
				return (int64_t)(b * sk.unit);
		return -1;
	}
	if (!sk.data[b])
		return off;
	while (b < nb && sk.data[b])
		b++;
	return b * sk.unit >= sk.size ? (int64_t)sk.size :
	    (int64_t)(b * sk.unit);
}

static void
sk_one(struct vibefs_vfile *f, int64_t off, int whence)
{
	int64_t want = sk_expect(off, whence), got = -2;
	int e = vibefs_vfs_seek(V, f, off, whence, &got);

	if (want < 0) {
		CHECK(e == ENXIO);
		if (e != ENXIO)
			fprintf(stderr, "seek %lld whence %d: errno %d, want "
			    "ENXIO\n", (long long)off, whence, e);
		return;
	}
	CHECK(e == 0 && got == want);
	if (e != 0 || got != want)
		fprintf(stderr, "seek %lld whence %d: errno %d got %lld want "
		    "%lld\n", (long long)off, whence, e, (long long)got,
		    (long long)want);
}

/* Every interesting offset of the map, both ways. */
static void
sk_all(struct vibefs_vfile *f)
{
	uint64_t nb = sk.size / sk.unit + 2, b;
	int64_t off;

	for (b = 0; b < nb; b++) {
		off = (int64_t)(b * sk.unit);
		sk_one(f, off, VIBEFS_SEEK_DATA);
		sk_one(f, off, VIBEFS_SEEK_HOLE);
		sk_one(f, off + 1, VIBEFS_SEEK_DATA);
		sk_one(f, off + 1, VIBEFS_SEEK_HOLE);
		sk_one(f, off + (int64_t)sk.unit - 1, VIBEFS_SEEK_DATA);
		sk_one(f, off + (int64_t)sk.unit - 1, VIBEFS_SEEK_HOLE);
	}
	for (off = (int64_t)sk.size - 2; off <= (int64_t)sk.size + 1; off++) {
		if (off < 0)
			continue;
		sk_one(f, off, VIBEFS_SEEK_DATA);
		sk_one(f, off, VIBEFS_SEEK_HOLE);
	}
	CHECK(vibefs_vfs_failed(V) == 0);
}

/* The file empty, then one byte at the start of each of the blocks. */
static void
sk_layout(struct vibefs_ic *n, const unsigned *blocks, unsigned nblocks,
    uint64_t size)
{
	unsigned i;

	CHECK(Trunc(&ROOT, n, 0) == 0);
	memset(&sk.data, 0, sizeof(sk.data));
	for (i = 0; i < nblocks; i++) {
		CHECK(put_data(&ROOT, n, (int64_t)(blocks[i] * sk.unit), "x",
		    1) == 0);
		sk.data[blocks[i]] = 1;
	}
	sk.size = size;
	CHECK(Trunc(&ROOT, n, size) == 0);
}

static void
seek_case(unsigned dshift)
{
	static const unsigned few[] = { 2, 5, 6, 9 };
	static const unsigned run[] = { 1, 2, 3, 4, 7, 8, 20, 21, 22, 23, 24,
	    25, 26, 27, 28, 29, 30, 31, 32, 33 };
	unsigned many[40], i;
	struct vibefs_ic *root, *f;
	struct vibefs_vfile *of;
	struct vibefs_iattr ia;
	int64_t r;

	timg_make_ex(&ti, "vfs-seek", 1, 300 * MIB, 0, dshift);
	CHECK(vmount(0, 0) == 0);
	if (V == NULL)
		exit(1);
	root = root_node();
	f = mkfile(&ROOT, root, "f", 0644, NULL);
	sk.unit = At(f).va_blksize;
	CHECK(sk.unit == 1ull << dshift);
	CHECK(Open(&ROOT, f, VIBEFS_OPEN_READ, &of) == 0);

	/* Empty: nothing at 0, whichever way. */
	CHECK(vibefs_vfs_seek(V, of, 0, VIBEFS_SEEK_DATA, &r) == ENXIO);
	CHECK(vibefs_vfs_seek(V, of, 0, VIBEFS_SEEK_HOLE, &r) == ENXIO);
	CHECK(vibefs_vfs_failed(V) == 0);

	/* Inline: all data, the hole is the end. */
	CHECK(put_data(&ROOT, f, 0, "0123456789", 10) == 0);
	sk.size = 10;
	memset(sk.data, 0, sizeof(sk.data));
	sk.data[0] = 1;
	sk_all(of);
	CHECK(vibefs_vfs_seek(V, of, 3, VIBEFS_SEEK_DATA, &r) == 0 && r == 3);
	CHECK(vibefs_vfs_seek(V, of, 3, VIBEFS_SEEK_HOLE, &r) == 0 && r == 10);

	/* Extents in the inode: holes between the data blocks. */
	sk_layout(f, few, 4, 12 * sk.unit);
	sk_all(of);
	/* A last block that is not full is data up to the size. */
	sk_layout(f, few, 4, 10 * sk.unit - 100);
	sk_all(of);
	CHECK(vibefs_vfs_seek(V, of, 9 * (int64_t)sk.unit, VIBEFS_SEEK_HOLE,
	    &r) == 0 && r == (int64_t)sk.size);
	/* The data ends at the size: nothing after the last data block. */
	sk_layout(f, few, 4, 8 * sk.unit);
	sk_all(of);

	/* An extent tree: every other block, more than 13 extents. */
	for (i = 0; i < 40; i++)
		many[i] = 2 * i;
	sk_layout(f, many, 40, 80 * sk.unit - 100);
	sk_all(of);
	vibefs_ic_getattr(f, &ia);
	CHECK(ia.ia_format == VIBEFS_IFMT_EXTTREE);
	/* Shrinking a tree: the map is cut at the new size. */
	CHECK(Trunc(&ROOT, f, 33 * sk.unit + 7) == 0);
	sk.size = 33 * sk.unit + 7;
	sk_all(of);
	/* Adjacent blocks are one run: the hole is where it ends. */
	sk_layout(f, run, 20, 40 * sk.unit);
	sk_all(of);
	CHECK(Trunc(&ROOT, f, 0) == 0);
	Close(of);

	/* Unwritten extents are data; past the end they are nothing. */
	memset(sk.data, 0, sizeof(sk.data));
	CHECK(put_data(&ROOT, f, 0, "x", 1) == 0);
	CHECK(Trunc(&ROOT, f, (int64_t)sk.unit) == 0);
	sk.data[0] = 1;
	sk.size = sk.unit;
	CHECK(Open(&ROOT, f, VIBEFS_OPEN_READ | VIBEFS_OPEN_WRITE, &of) == 0);
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, 3 * (int64_t)sk.unit,
	    2 * (int64_t)sk.unit, VIBEFS_FALLOC_KEEP_SIZE) == 0);
	CHECK(At(f).va_size == sk.unit);
	sk_all(of);
	/* The file grows over them: they are data now, holes around them. */
	CHECK(Trunc(&ROOT, f, 10 * sk.unit) == 0);
	sk.size = 10 * sk.unit;
	sk.data[3] = sk.data[4] = 1;
	sk_all(of);
	CHECK(vibefs_vfs_seek(V, of, (int64_t)sk.unit, VIBEFS_SEEK_DATA, &r) ==
	    0 && r == 3 * (int64_t)sk.unit);
	CHECK(vibefs_vfs_seek(V, of, 3 * (int64_t)sk.unit, VIBEFS_SEEK_HOLE,
	    &r) == 0 && r == 5 * (int64_t)sk.unit);
	/* Allocated all over: no hole but the end. */
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, 0, 6 * (int64_t)sk.unit, 0) == 0);
	for (i = 0; i < 6; i++)
		sk.data[i] = 1;
	sk_all(of);
	CHECK(vibefs_vfs_seek(V, of, 0, VIBEFS_SEEK_HOLE, &r) == 0 &&
	    r == 6 * (int64_t)sk.unit);

	/* Errors: they say nothing about the disks. */
	CHECK(vibefs_vfs_seek(V, of, -1, VIBEFS_SEEK_DATA, &r) == EINVAL);
	CHECK(vibefs_vfs_seek(V, of, 0, 0, &r) == EINVAL);
	CHECK(vibefs_vfs_seek(V, of, 0, 3, &r) == EINVAL);
	CHECK(vibefs_vfs_seek(V, of, INT64_MAX, VIBEFS_SEEK_DATA, &r) == ENXIO);
	CHECK(vibefs_vfs_seek(V, of, INT64_MAX, VIBEFS_SEEK_HOLE, &r) == ENXIO);
	CHECK(vibefs_vfs_failed(V) == 0);
	Close(of);
	CHECK(Open(&ROOT, root, VIBEFS_OPEN_READ, &of) == 0);
	CHECK(vibefs_vfs_seek(V, of, 0, VIBEFS_SEEK_DATA, &r) == EISDIR);
	Close(of);
	CHECK(vibefs_vfs_failed(V) == 0);
	P(f);
	end(root);
}

static void
test_seek(void)
{
	seek_case(12);
	seek_case(13);
	seek_case(16);
}

/*
 * Punching holes, against a copy of the file kept in memory: random
 * writes, punches, truncations and fallocates, with data blocks of 4, 8
 * and 64 KiB, so that extents are cut at every place and the map moves
 * between the inode and a tree.
 */
#define PH_MAX		(2 * MIB)

static uint32_t ph_state;

static uint32_t
ph_rnd(uint32_t n)
{
	ph_state = ph_state * 1103515245u + 12345u;
	return (ph_state >> 8) % n;
}

static void
punch_case(unsigned dshift, uint32_t seed)
{
	struct vibefs_ic *root, *f;
	struct vibefs_vfile *of;
	uint8_t *want, *got, *src;
	uint64_t size = 0, off, len, unit = 1ull << dshift, before;
	unsigned i, k;
	size_t n;

	want = calloc(1, PH_MAX);
	got = malloc(PH_MAX);
	src = malloc(PH_MAX);
	CHECK(want != NULL && got != NULL && src != NULL);
	ph_state = seed;
	timg_make_ex(&ti, "vfs-punch", 1, 300 * MIB, 0, dshift);
	CHECK(vmount(0, 0) == 0);
	if (V == NULL)
		exit(1);
	root = root_node();
	f = mkfile(&ROOT, root, "f", 0644, NULL);
	CHECK(Open(&ROOT, f, VIBEFS_OPEN_READ | VIBEFS_OPEN_WRITE, &of) == 0);

	/* The errors, and a file short enough to live in the inode. */
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, 0, 0,
	    VIBEFS_FALLOC_PUNCH_HOLE) == EINVAL);
	CHECK(put_data(&ROOT, f, 0, "0123456789", 10) == 0);
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, 2, 3,
	    VIBEFS_FALLOC_PUNCH_HOLE) == 0);
	CHECK(At(f).va_size == 10);
	CHECK(vibefs_vfs_read(V, of, 0, got, 20, &n) == 0 && n == 10 &&
	    memcmp(got, "01\0\0\00056789", 10) == 0);
	CHECK(Trunc(&ROOT, f, 0) == 0);

	for (i = 0; i < 1500; i++) {
		off = ph_rnd(PH_MAX - 1);
		len = 1 + ph_rnd(ph_rnd(2) ? 3 * (uint32_t)unit : 300000);
		if (len > PH_MAX - off)
			len = PH_MAX - off;
		if (ph_rnd(3) == 0) {
			off = off / unit * unit;
			len = (len + unit - 1) / unit * unit;
			if (len > PH_MAX - off)
				len = PH_MAX - off;
		}
		switch (ph_rnd(8)) {
		case 0: case 1: case 2:
			for (k = 0; k < len; k++)
				src[k] = (uint8_t)(1 + ph_rnd(255));
			CHECK(put_data(&ROOT, f, (int64_t)off, src, len) == 0);
			memcpy(want + off, src, len);
			if (off + len > size)
				size = off + len;
			break;
		case 3: case 4: case 5:
			CHECK(vibefs_vfs_fallocate(V, &ROOT, of, (int64_t)off,
			    (int64_t)len, VIBEFS_FALLOC_PUNCH_HOLE |
			    VIBEFS_FALLOC_KEEP_SIZE) == 0);
			memset(want + off, 0, len);
			break;
		case 6:
			CHECK(Trunc(&ROOT, f, off) == 0);
			if (off < size)
				memset(want + off, 0, size - off);
			size = off;
			break;
		default:
			CHECK(vibefs_vfs_fallocate(V, &ROOT, of, (int64_t)off,
			    (int64_t)len, 0) == 0);
			if (off + len > size)
				size = off + len;
			break;
		}
		CHECK(At(f).va_size == size);
		if (i % 50 == 49 || i == 1499) {
			CHECK(vibefs_vfs_read(V, of, 0, got, PH_MAX, &n) == 0 &&
			    n == size && memcmp(got, want, size) == 0);
		}
		if (i % 500 == 499) {
			/* The second writes the bitmaps the first released. */
			CHECK(vibefs_vfs_sync(V) == 0);
			CHECK(vibefs_vfs_sync(V) == 0);
			CHECK(fs_problems() == 0);
		}
	}

	/* The blocks come back, and the file is then one hole. */
	CHECK(put_data(&ROOT, f, 0, src, PH_MAX) == 0);
	CHECK(vibefs_vfs_sync(V) == 0);
	before = free_blocks();
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, 0, PH_MAX,
	    VIBEFS_FALLOC_PUNCH_HOLE) == 0);
	CHECK(vibefs_vfs_sync(V) == 0);
	CHECK(free_blocks() >= before + PH_MAX / 4096);
	CHECK(At(f).va_blocks == 0);
	memset(want, 0, PH_MAX);
	CHECK(vibefs_vfs_read(V, of, 0, got, PH_MAX, &n) == 0 && n == PH_MAX &&
	    memcmp(got, want, PH_MAX) == 0);
	CHECK(vibefs_vfs_failed(V) == 0);
	Close(of);
	P(f);
	end(root);
	free(want);
	free(got);
	free(src);
}

static void
test_punch(void)
{
	punch_case(12, 1);
	punch_case(13, 2);
	punch_case(16, 3);
}

/*
 * TRIM, on image files: what is freed leaves the image (mount option
 * discard, and on demand), and nothing that is in use is ever discarded,
 * which the data of the files that stay would show.
 */
#ifdef __linux__
static uint64_t
image_blocks(void)
{
	struct stat st;

	CHECK(stat(ti.path[0], &st) == 0);
	return (uint64_t)st.st_blocks * 512;
}

static void
trim_case(int online)
{
	struct vibefs_ic *root, *keep, *gone;
	uint8_t *a, *b;
	uint64_t full, after, bytes = 0;
	size_t i, n = 8 * MIB;
	int error;

	a = malloc(n);
	b = malloc(n);
	CHECK(a != NULL && b != NULL);
	for (i = 0; i < n; i++)
		a[i] = (uint8_t)(i * 7 + i / 4096 + 1);
	new_image("vfs-trim", 1, 300);
	vm_discard = online;
	CHECK(vmount(0, 0) == 0);
	vm_discard = 0;
	if (V == NULL)
		exit(1);
	root = root_node();
	keep = mkfile(&ROOT, root, "keep", 0644, NULL);
	gone = mkfile(&ROOT, root, "gone", 0644, NULL);
	CHECK(put_data(&ROOT, keep, 0, a, n) == 0);
	CHECK(put_data(&ROOT, gone, 0, a, n) == 0);
	CHECK(vibefs_vfs_sync(V) == 0);
	full = image_blocks();
	P(gone);
	CHECK(Un(&ROOT, root, "gone") == 0);
	CHECK(vibefs_vfs_sync(V) == 0);
	CHECK(vibefs_vfs_sync(V) == 0);
	after = image_blocks();
	if (online)
		CHECK(after + n / 2 < full);
	else
		CHECK(after + n / 2 >= full);
	error = vibefs_vfs_trim(V, &bytes);
	/* The file system that holds the images may have no holes. */
	if (error == EOPNOTSUPP)
		fprintf(stderr, "trim: not supported here, not checked\n");
	else {
		CHECK(error == 0 && bytes > 100 * MIB);
		CHECK(image_blocks() + n / 2 < full);
	}
	CHECK(vibefs_vfs_failed(V) == 0);
	CHECK(get_data(keep, 0, b, n, &i) == 0 && i == n &&
	    memcmp(a, b, n) == 0);
	P(keep);
	P(root);
	vunmount();
	/* All that is in use is still there after a mount. */
	CHECK(vmount(0, 0) == 0);
	if (V == NULL)
		exit(1);
	root = root_node();
	keep = Look(&ROOT, root, "keep");
	CHECK(get_data(keep, 0, b, n, &i) == 0 && i == n &&
	    memcmp(a, b, n) == 0);
	P(keep);
	end(root);
	free(a);
	free(b);
}

#endif

/*
 * Freeze for a snapshot.
 */
struct frozen_op {
	pthread_t	th;
	struct vibefs_ic *dir, *open;
	int		kind, error, done;
	pthread_mutex_t	lock;
};

static void *
frozen_run(void *arg)
{
	struct frozen_op *o = arg;
	struct vibefs_ic *n = NULL;

	if (o->kind == 0) {
		o->error = Cr(&ROOT, o->dir, "while-frozen", 0644, &n);
		P(n);
	} else
		/* The last close of a deleted file frees it. */
		o->error = vibefs_vfs_put(V, o->open);
	pthread_mutex_lock(&o->lock);
	o->done = 1;
	pthread_mutex_unlock(&o->lock);
	return NULL;
}

static void
frozen_start(struct frozen_op *o)
{
	o->done = 0;
	pthread_mutex_init(&o->lock, NULL);
	CHECK(pthread_create(&o->th, NULL, frozen_run, o) == 0);
}

static int
frozen_done(struct frozen_op *o)
{
	int done;

	pthread_mutex_lock(&o->lock);
	done = o->done;
	pthread_mutex_unlock(&o->lock);
	return done;
}

static void
frozen_nap(unsigned ms)
{
	struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000 };

	while (nanosleep(&t, &t) != 0 && errno == EINTR)
		continue;
}

static void
mark_set(struct vibefs_sb *sb)
{
	vibefs_le64_set(&sb->sb_freeze_id, 0x1122334455667788ull);
}

static uint32_t
label_state(int disk)
{
	struct vibefs_fs_disk fd;
	struct vibefs_sb *sb = malloc(sizeof(*sb));
	uint32_t n, state = 0;

	CHECK(sb != NULL);
	if (sb != NULL &&
	    vibefs_fs_probe_dev(ti.dev[disk], &fd, NULL, &n) == 0)
		state = vibefs_le32_get(&fd.fd_sb.sb_state);
	free(sb);
	return state;
}

static void
test_freeze(void)
{
	struct vibefs_mount *m;
	struct vibefs_vfs *v2 = NULL;
	struct vibefs_ic *root, *keep, *gone, *n;
	struct frozen_op mk, cl;
	struct timg one;
	uint8_t buf[100], back[100];
	uint64_t bytes;
	size_t got;
	int i;

	memset(buf, 'f', sizeof(buf));
	new_image("vfs-freeze", 1, 100);
	CHECK(vmount(0, 0) == 0);
	if (V == NULL)
		exit(1);
	m = vibefs_vfs_mount_of(V);
	root = root_node();
	keep = mkfile(&ROOT, root, "keep", 0644, NULL);
	gone = mkfile(&ROOT, root, "gone", 0644, NULL);
	CHECK(put_data(&ROOT, keep, 0, buf, sizeof(buf)) == 0);
	CHECK(put_data(&ROOT, gone, 0, buf, sizeof(buf)) == 0);
	CHECK(Un(&ROOT, root, "gone") == 0);

	CHECK(vibefs_mount_ext_thaw(m) == EINVAL);
	CHECK(vibefs_mount_ext_freeze(m, "backup", VIBEFS_FREEZE_MAX + 1, msg,
	    sizeof(msg)) == EINVAL);
	CHECK(vibefs_mount_ext_freeze(m, "backup", 0, msg, sizeof(msg)) == 0);
	CHECK(vibefs_mount_frozen(m));
	CHECK(vibefs_mount_ext_freeze(m, "again", 0, msg, sizeof(msg)) ==
	    EBUSY);
	CHECK(vibefs_vfs_trim(V, &bytes) == EBUSY);
	CHECK(vibefs_vfs_remount(V, 1, 0, msg, sizeof(msg)) == EBUSY);

	/* Reading goes on, and a sync. */
	n = Look(&ROOT, root, "keep");
	CHECK(get_data(n, 0, back, sizeof(back), &got) == 0 &&
	    got == sizeof(back) && memcmp(back, buf, got) == 0);
	P(n);
	CHECK(vibefs_vfs_sync(V) == 0);

	/*
	 * What the disks hold now is what a snapshot gets: consistent, the
	 * mark keeps it from being written, and it mounts read-only.
	 */
	CHECK(fs_problems() == 0);
	CHECK(vmount_on(&ti, 0, 0, &v2) == EROFS && v2 == NULL);
	CHECK(vmount_on(&ti, VIBEFS_MNT_RDONLY, 0, &v2) == 0);
	if (v2 != NULL)
		CHECK(vibefs_vfs_unmount(v2, 0) == 0);

	/* What changes something waits for the thaw. */
	mk.kind = 0;
	mk.dir = root;
	cl.kind = 1;
	cl.open = gone;
	frozen_start(&mk);
	frozen_start(&cl);
	frozen_nap(200);
	CHECK(!frozen_done(&mk));
	/* The close does not wait: the file is freed after the thaw. */
	CHECK(frozen_done(&cl));
	CHECK(vibefs_mount_ext_thaw(m) == 0);
	CHECK(!vibefs_mount_frozen(m));
	pthread_join(mk.th, NULL);
	pthread_join(cl.th, NULL);
	CHECK(mk.error == 0 && cl.error == 0);

	/* It thaws on its own when the time is up. */
	CHECK(vibefs_mount_ext_freeze(m, NULL, 1, msg, sizeof(msg)) == 0);
	for (i = 0; i < 100 && vibefs_mount_frozen(m); i++)
		frozen_nap(100);
	CHECK(!vibefs_mount_frozen(m));
	CHECK(Cr(&ROOT, root, "after", 0644, NULL) == 0);

	/* An unmount leaves a freeze alone; forced, it thaws. */
	CHECK(vibefs_mount_ext_freeze(m, "x", 0, msg, sizeof(msg)) == 0);
	P(keep);
	P(root);
	CHECK(vibefs_vfs_unmount(V, 0) == EBUSY);
	CHECK(vibefs_mount_frozen(m));
	CHECK(vibefs_vfs_unmount(V, 1) == 0);
	V = NULL;
	CHECK(fs_problems() == 0);
	CHECK(vmount(0, 0) == 0);
	if (V == NULL)
		exit(1);
	root = root_node();
	CHECK(Lk(&ROOT, root, "while-frozen", NULL) == 0);
	CHECK(Lk(&ROOT, root, "after", NULL) == 0);
	CHECK(Lk(&ROOT, root, "gone", NULL) == ENOENT);
	P(root);
	vunmount();

	/* An original that went down frozen: thaw --force. */
	timg_edit_labels(&ti, mark_set);
	CHECK(vmount(0, 0) == EROFS);
	CHECK(vmount(VIBEFS_MNT_THAW, 0) == 0);
	if (V != NULL)
		vunmount();
	CHECK(vmount(0, 0) == 0);
	if (V != NULL)
		vunmount();
	timg_close(&ti);

	/* Frozen with two disks: the labels are those of a clean stop. */
	new_image("vfs-freeze2", 2, 100);
	CHECK(vmount(0, 0) == 0);
	if (V == NULL)
		exit(1);
	m = vibefs_vfs_mount_of(V);
	CHECK(vibefs_mount_ext_freeze(m, "two", 0, msg, sizeof(msg)) == 0);
	CHECK(label_state(0) == VIBEFS_SB_CLEAN &&
	    label_state(1) == VIBEFS_SB_CLEAN);
	CHECK(vibefs_mount_ext_thaw(m) == 0);
	CHECK(label_state(0) == VIBEFS_SB_DIRTY &&
	    label_state(1) == VIBEFS_SB_DIRTY);
	vunmount();
	/* A stop that left the mark on one disk only. */
	one = ti;
	one.n = 1;
	timg_edit_labels(&one, mark_set);
	CHECK(vmount(0, 0) == EINVAL);
	CHECK(vmount(VIBEFS_MNT_RDONLY, 0) == EINVAL);
	CHECK(vmount(VIBEFS_MNT_THAW, 0) == 0);
	if (V != NULL)
		vunmount();
	CHECK(vmount(0, 0) == 0);
	if (V != NULL)
		vunmount();
	timg_close(&ti);
}

static void
test_trim(void)
{
#ifdef __linux__
	trim_case(1);
	trim_case(0);
#endif
}

/*
 * rename with flags: NOREPLACE, and what is refused.
 */
static void
test_rename2(void)
{
	struct vibefs_ic *root = begin("vfs-ren2", 0), *a, *b, *d, *x;
	struct vibefs_vattr va, vb;

	a = mkfile(&ALICE, root, "a", 0644, "AAA");
	b = mkfile(&ALICE, root, "b", 0644, "BBB");
	d = mkdir_for(root, "d", 1000, 1000, 0755);
	/* The new name is there: EEXIST, and nothing moves. */
	CHECK(vibefs_vfs_rename2(V, &ALICE, root, "a", 1, root, "b", 1,
	    VIBEFS_RENAME_NOREPLACE) == EEXIST);
	CHECK(Lk(&ALICE, root, "a", &x) == 0 && x != NULL);
	CHECK(vibefs_vfs_ino(x) == vibefs_vfs_ino(a));
	P(x);
	CHECK(Lk(&ALICE, root, "b", &x) == 0 && vibefs_vfs_ino(x) ==
	    vibefs_vfs_ino(b));
	P(x);
	CHECK(reads_as(b, "BBB"));
	/* Also to another directory, and onto a directory. */
	CHECK(Mv(&ALICE, root, "a", d, "b") == 0);
	CHECK(Lk(&ALICE, d, "b", NULL) == 0);
	CHECK(vibefs_vfs_rename2(V, &ALICE, root, "b", 1, d, "b", 1,
	    VIBEFS_RENAME_NOREPLACE) == EEXIST);
	CHECK(vibefs_vfs_rename2(V, &ALICE, d, "b", 1, root, "d", 1,
	    VIBEFS_RENAME_NOREPLACE) == EEXIST);
	/* Nothing there: it is a rename. */
	CHECK(vibefs_vfs_rename2(V, &ALICE, d, "b", 1, root, "moved", 5,
	    VIBEFS_RENAME_NOREPLACE) == 0);
	CHECK(Lk(&ALICE, d, "b", NULL) == ENOENT);
	x = Look(&ALICE, root, "moved");
	CHECK(x != NULL && reads_as(x, "AAA"));
	P(x);
	/* The same file under both names, and the same name: EEXIST. */
	CHECK(Ln(&ALICE, root, "moved2", b) == 0);
	CHECK(vibefs_vfs_rename2(V, &ALICE, root, "b", 1, root, "moved2", 6,
	    VIBEFS_RENAME_NOREPLACE) == EEXIST);
	CHECK(vibefs_vfs_rename2(V, &ALICE, root, "b", 1, root, "b", 1,
	    VIBEFS_RENAME_NOREPLACE) == EEXIST);
	/* The source is not there. */
	CHECK(vibefs_vfs_rename2(V, &ALICE, root, "nope", 4, root, "z", 1,
	    VIBEFS_RENAME_NOREPLACE) == ENOENT);
	/* Flags that are not supported or not known: EINVAL, first of all. */
	CHECK(vibefs_vfs_rename2(V, &ALICE, root, "b", 1, root, "z", 1,
	    VIBEFS_RENAME_EXCHANGE) == EINVAL);
	CHECK(vibefs_vfs_rename2(V, &ALICE, root, "b", 1, root, "z", 1,
	    VIBEFS_RENAME_EXCHANGE | VIBEFS_RENAME_NOREPLACE) == EINVAL);
	CHECK(vibefs_vfs_rename2(V, &ALICE, root, "b", 1, root, "z", 1, 4) ==
	    EINVAL);
	CHECK(vibefs_vfs_rename2(V, &ALICE, root, "b", 1, root, "z", 1,
	    0x80000000u) == EINVAL);
	CHECK(vibefs_vfs_rename2(V, &ALICE, root, "nope", 4, root, "z", 1,
	    VIBEFS_RENAME_EXCHANGE) == EINVAL);
	CHECK(Lk(&ALICE, root, "z", NULL) == ENOENT);
	/* Flags 0 replace, as rename does. */
	vibefs_vfs_getattr(V, b, &vb);
	CHECK(vibefs_vfs_rename2(V, &ALICE, root, "b", 1, root, "moved", 5,
	    0) == 0);
	x = Look(&ALICE, root, "moved");
	vibefs_vfs_getattr(V, x, &va);
	CHECK(va.va_ino == vb.va_ino);
	P(x);
	/* The permission checks still come: bob may not take alice's name. */
	CHECK(Chmod(&ROOT, root, 01777) == 0);
	CHECK(vibefs_vfs_rename2(V, &BOB, root, "moved", 5, root, "bobs", 4,
	    VIBEFS_RENAME_NOREPLACE) == EPERM);
	/* EEXIST comes before the sticky check of the target. */
	{
		struct vibefs_ic *c = mkfile(&BOB, root, "c", 0644, "C");

		CHECK(vibefs_vfs_rename2(V, &BOB, root, "c", 1, root, "moved",
		    5, VIBEFS_RENAME_NOREPLACE) == EEXIST);
		CHECK(vibefs_vfs_rename2(V, &BOB, root, "c", 1, root, "moved",
		    5, 0) == EPERM);
		P(c);
	}
	P(a);
	P(b);
	P(d);
	end(root);

	/* A read-only mount: EINVAL for a bad flag, EROFS otherwise. */
	timg_make(&ti, "vfs-ren2ro", 1, 300 * MIB, 0);
	CHECK(vmount(0, 0) == 0);
	root = root_node();
	CHECK(Chmod(&ROOT, root, 0777) == 0);
	a = mkfile(&ALICE, root, "a", 0644, "A");
	P(a);
	P(root);
	vunmount();
	CHECK(vmount(VIBEFS_MNT_RDONLY, 0) == 0);
	root = root_node();
	CHECK(vibefs_vfs_rename2(V, &ALICE, root, "a", 1, root, "b", 1,
	    VIBEFS_RENAME_NOREPLACE) == EROFS);
	CHECK(vibefs_vfs_rename2(V, &ALICE, root, "a", 1, root, "b", 1,
	    VIBEFS_RENAME_EXCHANGE) == EINVAL);
	P(root);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	timg_close(&ti);
}

/*
 * Opening a file just created (VIBEFS_OPEN_CREATED) and setattr through
 * an open file (vibefs_vfs_fsetattr): what open(O_CREAT, 0444) and
 * ftruncate after chmod 0 need.
 */
static void
test_created_open(void)
{
	struct vibefs_ic *root = begin("vfs-created", 0), *f;
	struct vibefs_vfile *w, *r;
	struct vibefs_vsetattr sa;
	size_t n;
	char buf[8];

	f = mkfile(&ALICE, root, "ro", 0444, NULL);
	/* An ordinary open for writing is refused: the mode says so. */
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_WRITE, NULL) == EACCES);
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_READ | VIBEFS_OPEN_WRITE, NULL) ==
	    EACCES);
	/* The creator's open is not. */
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_READ | VIBEFS_OPEN_WRITE |
	    VIBEFS_OPEN_CREATED, &w) == 0);
	CHECK(vibefs_vfs_write(V, &ALICE, w, 0, "data", 4, 0, &n) == 0 &&
	    n == 4);
	CHECK(vibefs_vfs_read(V, w, 0, buf, 4, &n) == 0 && n == 4 &&
	    memcmp(buf, "data", 4) == 0);
	/* Without write permission on the file, the descriptor can truncate. */
	memset(&sa, 0, sizeof(sa));
	sa.sa_mask = VIBEFS_VA_SIZE;
	sa.sa_size = 2;
	CHECK(vibefs_vfs_setattr(V, &ALICE, f, &sa) == EACCES);
	CHECK(At(f).va_size == 4);
	CHECK(vibefs_vfs_fsetattr(V, &ALICE, w, &sa) == 0);
	CHECK(At(f).va_size == 2);
	/* A descriptor opened for reading only has no such right. */
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_READ, &r) == 0);
	CHECK(vibefs_vfs_fsetattr(V, &ALICE, r, &sa) == EACCES);
	Close(r);
	/* The permission survives a chmod 0, as POSIX says. */
	CHECK(Chmod(&ALICE, f, 0) == 0);
	sa.sa_size = 1;
	CHECK(vibefs_vfs_fsetattr(V, &ALICE, w, &sa) == 0);
	CHECK(At(f).va_size == 1);
	CHECK(vibefs_vfs_write(V, &ALICE, w, 0, "z", 1, 0, &n) == 0);
	Close(w);
	/* The other rules of setattr are the same through a file. */
	CHECK(Open(&ROOT, f, VIBEFS_OPEN_READ | VIBEFS_OPEN_WRITE, &w) == 0);
	CHECK(Flags(&ROOT, f, VIBEFS_UF_IMMUTABLE) == 0);
	CHECK(vibefs_vfs_fsetattr(V, &ROOT, w, &sa) == EPERM);
	CHECK(vibefs_vfs_write(V, &ROOT, w, 0, "z", 1, 0, &n) == EPERM);
	CHECK(Flags(&ROOT, f, 0) == 0);
	memset(&sa, 0, sizeof(sa));
	sa.sa_mask = VIBEFS_VA_MODE;
	sa.sa_mode = 0600;
	CHECK(vibefs_vfs_fsetattr(V, &BOB, w, &sa) == EPERM);
	CHECK(vibefs_vfs_fsetattr(V, &ALICE, w, &sa) == 0 &&
	    (At(f).va_mode & 07777) == 0600);
	/* Not the owner: the file open for writing is no help for a chown. */
	sa.sa_mask = VIBEFS_VA_UID;
	sa.sa_uid = 1001;
	CHECK(vibefs_vfs_fsetattr(V, &BOB, w, &sa) == EPERM);
	Close(w);
	/* The flag is only for open: it is not kept. */
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_READ, &r) == 0);
	CHECK(vibefs_vfs_write(V, &ALICE, r, 0, "z", 1, 0, &n) == EBADF);
	Close(r);
	/* Other bad flags are still EINVAL. */
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_CREATED, NULL) == EINVAL);
	CHECK(Open(&ALICE, f, 0x10, NULL) == EINVAL);
	P(f);
	end(root);

	/* Read-only wins over created. */
	timg_make(&ti, "vfs-created-ro", 1, 300 * MIB, 0);
	CHECK(vmount(0, 0) == 0);
	root = root_node();
	CHECK(Chmod(&ROOT, root, 0777) == 0);
	f = mkfile(&ALICE, root, "f", 0644, "x");
	P(f);
	P(root);
	vunmount();
	CHECK(vmount(VIBEFS_MNT_RDONLY, 0) == 0);
	root = root_node();
	f = Look(&ALICE, root, "f");
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_WRITE | VIBEFS_OPEN_CREATED, NULL) ==
	    EROFS);
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_READ | VIBEFS_OPEN_CREATED, &r) == 0);
	Close(r);
	P(f);
	P(root);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	timg_close(&ti);
}


/*
 * Multi-block data: the runs of fo_rblocks and fo_wblocks, and the 1 MiB
 * chunk of the callers. pat() is the byte that a file holds at position p
 * when it was written with seed; the tests keep a model in memory.
 */
static void
fill_pat(uint8_t *b, uint64_t pos, size_t n, unsigned seed)
{
	size_t i;

	for (i = 0; i < n; i++)
		b[i] = (uint8_t)((((pos + i) * 2654435761u) >> 7) + seed +
		    ((pos + i) >> 12));
}

/* Reads [off, off + len) in one call and compares it with the model. */
static int
same_as(struct vibefs_vfile *f, const uint8_t *model, uint64_t msize,
    uint64_t off, size_t len)
{
	uint8_t *b = malloc(len + 1);
	size_t got = 0, want = off >= msize ? 0 :
	    (len > msize - off ? (size_t)(msize - off) : len);
	int ok;

	if (b == NULL)
		exit(1);
	memset(b, 0xee, len + 1);
	ok = vibefs_vfs_read(V, f, (int64_t)off, b, len, &got) == 0 &&
	    got == want && memcmp(b, model + off, want) == 0 &&
	    b[want] == 0xee;
	if (!ok)
		fprintf(stderr, "same_as: off %llu len %zu got %zu want %zu\n",
		    (unsigned long long)off, len, got, want);
	free(b);
	CHECK(ok);
	return ok;
}

/*
 * Writes and reads of every alignment, with lengths around 1 MiB (the
 * chunk of VOP_READ/VOP_WRITE and of one core call) and 2 MiB + 4097: a
 * partial first block, whole blocks that go out as one run, a partial last
 * block. Then the same after a remount.
 */
static void
test_runs(void)
{
	static const uint64_t offs[] = { 0, 1, 511, 4095, 4096, 4097, 8191 };
	static const uint64_t lens[] = { 1, 4095, 4096, 4097, 8192, 12289,
	    MIB - 4097, MIB - 1, MIB, MIB + 1, MIB + 4096, 2 * MIB + 4097 };
	struct vibefs_ic *root = begin("vfs-runs", 0), *f;
	struct vibefs_vfile *of;
	const uint64_t cap = 4 * MIB;
	uint8_t *model = calloc(1, cap), *w = malloc(cap);
	uint64_t msize = 0, o, l;
	size_t i, j, got;
	unsigned seed = 1;

	if (model == NULL || w == NULL)
		exit(1);
	f = mkfile(&ALICE, root, "f", 0644, NULL);
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_READ | VIBEFS_OPEN_WRITE, &of) == 0);
	for (i = 0; i < sizeof(offs) / sizeof(offs[0]); i++) {
		for (j = 0; j < sizeof(lens) / sizeof(lens[0]); j++) {
			o = offs[i];
			l = lens[j];
			seed++;
			fill_pat(w, o, (size_t)l, seed);
			got = 0;
			CHECK(vibefs_vfs_write(V, &ALICE, of, (int64_t)o, w,
			    (size_t)l, 0, &got) == 0 && got == l);
			memcpy(model + o, w, (size_t)l);
			if (o + l > msize)
				msize = o + l;
			CHECK(At(f).va_size == msize);
			same_as(of, model, msize, 0, (size_t)msize);
			same_as(of, model, msize, o, (size_t)l);
			if (l > 4096)
				same_as(of, model, msize, o + 1, (size_t)l - 2);
			same_as(of, model, msize, o > 0 ? o - 1 : 0,
			    (size_t)l + 2);
			/* Past the end: a short read, no stale bytes. */
			same_as(of, model, msize, msize - 1, 4097);
			same_as(of, model, msize, msize, 4096);
		}
	}
	Close(of);
	P(f);
	P(root);
	vunmount();
	CHECK(vmount(0, 0) == 0);
	root = root_node();
	f = Look(&ALICE, root, "f");
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_READ, &of) == 0);
	same_as(of, model, msize, 0, (size_t)msize);
	same_as(of, model, msize, 4095, (size_t)MIB + 4098);
	Close(of);
	P(f);
	free(model);
	free(w);
	end(root);
}

/*
 * Holes, unwritten extents (fallocate) and written blocks side by side in
 * one large read: a run must stop at each of them, and the zeros of the
 * first two must not come from the disk.
 */
static void
test_runs_holes(void)
{
	struct vibefs_ic *root = begin("vfs-runs-holes", 0), *f;
	struct vibefs_vfile *of;
	const uint64_t size = 3 * MIB + 4096;
	uint8_t *model = calloc(1, size), *junk = malloc(size);
	size_t n;

	if (model == NULL || junk == NULL)
		exit(1);
	f = mkfile(&ALICE, root, "f", 0644, NULL);
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_READ | VIBEFS_OPEN_WRITE, &of) == 0);
	/* Data at [0, 8 KiB) and [1 MiB, 1 MiB + 12 KiB), a hole between. */
	fill_pat(junk, 0, 8192, 7);
	memcpy(model, junk, 8192);
	CHECK(vibefs_vfs_write(V, &ALICE, of, 0, junk, 8192, 0, &n) == 0 &&
	    n == 8192);
	fill_pat(junk, MIB, 12288, 8);
	memcpy(model + MIB, junk, 12288);
	CHECK(vibefs_vfs_write(V, &ALICE, of, (int64_t)MIB, junk, 12288, 0,
	    &n) == 0 && n == 12288);
	/* [2 MiB, 2 MiB + 256 KiB) unwritten. */
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, (int64_t)(2 * MIB), 256 * 1024,
	    0) == 0);
	CHECK(Trunc(&ALICE, f, size) == 0);
	same_as(of, model, size, 0, (size_t)size);
	/* A few bytes inside the unwritten range: one block becomes written. */
	fill_pat(junk, 2 * MIB + 5 * BS + 17, 100, 9);
	memcpy(model + 2 * MIB + 5 * BS + 17, junk, 100);
	CHECK(vibefs_vfs_write(V, &ALICE, of, (int64_t)(2 * MIB + 5 * BS + 17),
	    junk, 100, 0, &n) == 0 && n == 100);
	/* Three blocks right after the unwritten range. */
	fill_pat(junk, 2 * MIB + 256 * 1024, 3 * BS, 10);
	memcpy(model + 2 * MIB + 256 * 1024, junk, 3 * BS);
	CHECK(vibefs_vfs_write(V, &ALICE, of, (int64_t)(2 * MIB + 256 * 1024),
	    junk, 3 * BS, 0, &n) == 0 && n == 3 * BS);
	same_as(of, model, size, 0, (size_t)size);
	same_as(of, model, size, 4095, (size_t)size - 4097);
	same_as(of, model, size, MIB - 5, 40000);
	same_as(of, model, size, 2 * MIB - 1, 256 * 1024 + 2 * BS);
	same_as(of, model, size, 2 * MIB + 5 * BS, BS);
	/* Cut and grow again: the tail reads as zeros. */
	CHECK(Trunc(&ALICE, f, MIB + 100) == 0);
	CHECK(Trunc(&ALICE, f, size) == 0);
	memset(model + MIB + 100, 0, (size_t)(size - MIB - 100));
	same_as(of, model, size, 0, (size_t)size);
	Close(of);
	P(f);
	free(model);
	free(junk);
	end(root);
}

/*
 * A file that goes from region 0 into region 1 (regions are 256 MiB): an
 * extent ends at the region, so a read across the boundary is more than one
 * run and never a run over the edge.
 */
static void
test_runs_regions(void)
{
	struct vibefs_ic *root, *f;
	struct vibefs_vfile *of;
	const uint64_t size = 270 * MIB;
	uint8_t *b = malloc(2 * MIB + 8192), *e = malloc(2 * MIB + 8192);
	uint64_t o;
	size_t n;

	if (b == NULL || e == NULL)
		exit(1);
	new_image("vfs-runs-reg", 1, 600);
	CHECK(vmount(0, 0) == 0);
	if (V == NULL)
		exit(1);
	root = root_node();
	CHECK(Chmod(&ROOT, root, 0777) == 0);
	f = mkfile(&ALICE, root, "big", 0644, NULL);
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_READ | VIBEFS_OPEN_WRITE, &of) == 0);
	for (o = 0; o < size; o += MIB) {
		fill_pat(b, o, MIB, 3);
		CHECK(vibefs_vfs_write(V, &ALICE, of, (int64_t)o, b, MIB, 0,
		    &n) == 0 && n == MIB);
	}
	/* The data of the file does not fit in region 0. */
	CHECK(At(f).va_blocks >= size / 512);
	for (o = 255 * MIB; o < 257 * MIB; o += 64 * 1024 + 4097) {
		CHECK(vibefs_vfs_read(V, of, (int64_t)o, b, MIB + 4097, &n) ==
		    0 && n == MIB + 4097);
		fill_pat(e, o, MIB + 4097, 3);
		CHECK(memcmp(b, e, MIB + 4097) == 0);
	}
	/* Overwrite across the boundary and read it back. */
	fill_pat(e, 256 * MIB - 3 * BS - 5, 2 * MIB + 3, 4);
	CHECK(vibefs_vfs_write(V, &ALICE, of, (int64_t)(256 * MIB - 3 * BS - 5),
	    e, 2 * MIB + 3, 0, &n) == 0 && n == 2 * MIB + 3);
	CHECK(vibefs_vfs_read(V, of, (int64_t)(256 * MIB - 3 * BS - 5), b,
	    2 * MIB + 3, &n) == 0 && n == 2 * MIB + 3);
	CHECK(memcmp(b, e, 2 * MIB + 3) == 0);
	Close(of);
	P(f);
	free(b);
	free(e);
	end(root);
}

/*
 * The number of requests: a read of whole blocks is a few requests, not one
 * per block (that is the point of the runs), and a failing disk still gives
 * EIO from the middle of a run.
 */
static void
test_runs_requests(void)
{
	struct vibefs_ic *root = begin("vfs-runs-req", 0), *f;
	struct vibefs_vfile *of;
	uint8_t *b = malloc(MIB), *r = malloc(MIB);
	size_t n;
	unsigned rd, wr;

	if (b == NULL || r == NULL)
		exit(1);
	f = mkfile(&ALICE, root, "f", 0644, NULL);
	CHECK(Open(&ALICE, f, VIBEFS_OPEN_READ | VIBEFS_OPEN_WRITE, &of) == 0);
	fill_pat(b, 0, MIB, 5);
	wdev_trace(ti.w[0], 1);
	CHECK(vibefs_vfs_write(V, &ALICE, of, 0, b, MIB, 0, &n) == 0 &&
	    n == MIB);
	wr = ti.w[0]->w_nwtrace;
	wdev_trace(ti.w[0], 0);
	/* 256 blocks of data: far fewer than 256 data writes (the inode and
	 * the bitmaps are metadata and go out later, at the sync). */
	CHECK(wr < 16);
	settle();
	wdev_trace(ti.w[0], 1);
	CHECK(vibefs_vfs_read(V, of, 0, r, MIB, &n) == 0 && n == MIB);
	rd = ti.w[0]->w_nrtrace;
	wdev_trace(ti.w[0], 0);
	CHECK(memcmp(b, r, MIB) == 0);
	CHECK(rd < 16);
	/* A read error in the middle of a run is an error, not zeros. */
	wdev_set_read_fail(ti.w[0], 1, 0, UINT64_MAX);
	CHECK(vibefs_vfs_read(V, of, 0, r, MIB, &n) != 0 || n < MIB);
	wdev_set_read_fail(ti.w[0], 0, 0, 0);
	CHECK(vibefs_vfs_read(V, of, 0, r, MIB, &n) == 0 && n == MIB &&
	    memcmp(b, r, MIB) == 0);
	Close(of);
	P(f);
	free(b);
	free(r);
	end(root);
}

int
main(void)
{
	test_basic();
	test_access();
	test_setattr();
	test_flags();
	test_flags_persist();
	test_sticky();
	test_moves();
	test_ids();
	test_open();
	test_deleted_open();
	test_unmount_busy();
	test_big_files();
	test_write_priv();
	test_fh();
	test_statvfs();
	test_atime();
	test_limits();
	test_fallocate();
	test_failed_state();
	test_failed_io();
	test_enxio();
	test_enodev_write();
	test_ebadmsg();
	test_blocksize();
	test_subvol();
	test_fail_zero();
	test_cio_inherit();
	test_put_fail();
	test_seek();
	test_punch();
	test_trim();
	test_freeze();
	test_rename2();
	test_created_open();
	test_runs();
	test_runs_holes();
	test_runs_regions();
	test_runs_requests();
	return TEST_DONE("test_vfs");
}
