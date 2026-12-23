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
 * The operations of the FUSE driver (os/fuse/vibefs_fuse.c), called
 * directly with requests made here: the libfuse functions that the driver
 * uses to read a request and to answer it are replaced by ones that
 * record the answer, so the test needs no kernel, no /dev/fuse and no
 * libfuse (only its headers), and can do what the kernel never would
 * (create over a name that exists, answer with a request that failed,
 * run as any user with any list of groups, run out of memory in the middle
 * of an operation, make the disk fail).
 *
 * What it checks: the answers of every operation (types, modes, device
 * numbers, owners, times, timeouts, open flags, directory entries and
 * their types, statfs, access), the counts of lookups of the nodes, that
 * every operation answers once, that no reference is left behind (the
 * unmount at the end refuses with EBUSY if one is), that a change that
 * was made is never answered with ENOMEM, that a failed fsync or fsyncdir
 * reaches the caller, partial writes and reads, and the credentials
 * (supplementary groups, more than the 64 on the stack, the superuser).
 */

#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <sys/types.h>

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "vibefs_alloc.h"
#include "vibefs_check.h"
#include "vibefs_fsread.h"
#include "vibefs_fuse.h"
#include "vibefs_meta.h"
#include "vibefs_mount.h"
#include "vibefs_user.h"

#include "vibefs_test.h"
#include "vibefs_testimg.h"

#define MS		1000000ull
#define MIB		(1ull << 20)
#define ATTR_TO		7.5
#define ENTRY_TO	3.25
#define ROOT_ID		VIBEFS_FUSE_ROOT_ID

static const uint8_t host[16] = { 0xa1, 0xa2, 0xa3, 0xa4, 5, 6, 7, 8,
    9, 10, 11, 12, 13, 14, 15, 16 };

/*
 * The request and the recording of its answer.
 */
enum { K_NONE, K_ERR, K_ENTRY, K_CREATE, K_ATTR, K_LINK, K_OPEN, K_BUF,
    K_WRITE, K_STATFS, K_LSEEK, K_FORGET };

struct fuse_req {
	struct fuse_ctx	ctx;
	int		ngroups;	/* what fuse_req_getgroups says */
	gid_t		groups[256];
	int		rc;		/* what the reply functions return */
	int		nreplies;
	int		kind;
	int		err;
	struct fuse_entry_param e;
	struct fuse_file_info fi;
	struct stat	st;
	double		timeout;
	char		*buf;
	size_t		len;
	struct statvfs	sv;
	off_t		off;
};

static struct fuse_req R;
static struct vibefs_fuse VX;
static const struct fuse_lowlevel_ops *O;
static struct timg ti;
static char msg[256];
static struct vibefs_vfs *V;

const struct fuse_ctx *
fuse_req_ctx(fuse_req_t req)
{
	return &req->ctx;
}

void *
fuse_req_userdata(fuse_req_t req)
{
	(void)req;
	return &VX;
}

int
fuse_req_getgroups(fuse_req_t req, int size, gid_t list[])
{
	int n = req->ngroups;

	if (n < 0)
		return n;
	memcpy(list, req->groups, (size_t)(n < size ? n : size) *
	    sizeof(gid_t));
	return n;
}

static int
answered(fuse_req_t req, int kind)
{
	req->nreplies++;
	req->kind = kind;
	return req->rc;
}

int
fuse_reply_err(fuse_req_t req, int err)
{
	req->err = err;
	return answered(req, K_ERR);
}

void
fuse_reply_none(fuse_req_t req)
{
	(void)answered(req, K_FORGET);
}

int
fuse_reply_entry(fuse_req_t req, const struct fuse_entry_param *e)
{
	req->e = *e;
	return answered(req, K_ENTRY);
}

int
fuse_reply_create(fuse_req_t req, const struct fuse_entry_param *e,
    const struct fuse_file_info *fi)
{
	req->e = *e;
	req->fi = *fi;
	return answered(req, K_CREATE);
}

int
fuse_reply_attr(fuse_req_t req, const struct stat *attr, double attr_timeout)
{
	req->st = *attr;
	req->timeout = attr_timeout;
	return answered(req, K_ATTR);
}

int
fuse_reply_readlink(fuse_req_t req, const char *link)
{
	req->buf = strdup(link);
	req->len = strlen(link);
	return answered(req, K_LINK);
}

int
fuse_reply_open(fuse_req_t req, const struct fuse_file_info *fi)
{
	req->fi = *fi;
	return answered(req, K_OPEN);
}

int
fuse_reply_write(fuse_req_t req, size_t count)
{
	req->len = count;
	return answered(req, K_WRITE);
}

int
fuse_reply_buf(fuse_req_t req, const char *buf, size_t size)
{
	req->buf = malloc(size > 0 ? size : 1);
	if (req->buf == NULL)
		abort();
	memcpy(req->buf, buf, size);
	req->len = size;
	return answered(req, K_BUF);
}

int
fuse_reply_statfs(fuse_req_t req, const struct statvfs *sv)
{
	req->sv = *sv;
	return answered(req, K_STATFS);
}

int
fuse_reply_lseek(fuse_req_t req, off_t off)
{
	req->off = off;
	return answered(req, K_LSEEK);
}

int
fuse_reply_ioctl(fuse_req_t req, int result, const void *buf, size_t size)
{
	(void)result;
	(void)buf;
	(void)size;
	return answered(req, K_NONE);
}

/*
 * Directory entries, as libfuse packs them: the size of an entry is known
 * with no buffer, and an entry that does not fit is not written. This
 * format is the test's own: ino, offset, name length, type, name, rounded
 * to 8 (and, for readdirplus, the entry parameters in front).
 */
struct dent {
	uint64_t	d_ino;
	uint64_t	d_off;
	uint32_t	d_namelen;
	uint32_t	d_type;
};

static size_t
dent_size(const char *name)
{
	return (sizeof(struct dent) + strlen(name) + 7) & ~(size_t)7;
}

size_t
fuse_add_direntry(fuse_req_t req, char *buf, size_t bufsize, const char *name,
    const struct stat *st, off_t off)
{
	struct dent d;
	size_t sz = dent_size(name);

	(void)req;
	if (buf == NULL || bufsize < sz)
		return sz;
	memset(buf, 0, sz);
	d.d_ino = st->st_ino;
	d.d_off = (uint64_t)off;
	d.d_namelen = (uint32_t)strlen(name);
	d.d_type = (st->st_mode & S_IFMT) >> 12;
	memcpy(buf, &d, sizeof(d));
	memcpy(buf + sizeof(d), name, strlen(name));
	return sz;
}

size_t
fuse_add_direntry_plus(fuse_req_t req, char *buf, size_t bufsize,
    const char *name, const struct fuse_entry_param *e, off_t off)
{
	size_t sz = sizeof(*e) + dent_size(name);

	if (buf == NULL || bufsize < sz)
		return sz;
	memcpy(buf, e, sizeof(*e));
	(void)fuse_add_direntry(req, buf + sizeof(*e), bufsize - sizeof(*e),
	    name, &e->attr, off);
	return sz;
}

/* A decoded directory buffer. */
#define MAXDENT		64
struct dirbuf {
	unsigned	n;
	char		name[MAXDENT][64];
	uint32_t	type[MAXDENT];
	uint64_t	off[MAXDENT];
	uint64_t	eino[MAXDENT];	/* readdirplus: the entry's node id */
};

static void
decode(struct dirbuf *db, const char *buf, size_t len, int plus)
{
	size_t p = 0, sz;
	struct dent d;
	struct fuse_entry_param e;

	memset(db, 0, sizeof(*db));
	while (p < len && db->n < MAXDENT) {
		if (plus) {
			memcpy(&e, buf + p, sizeof(e));
			db->eino[db->n] = e.ino;
			p += sizeof(e);
		}
		memcpy(&d, buf + p, sizeof(d));
		CHECK(d.d_namelen < 64);
		if (d.d_namelen >= 64)
			return;
		memcpy(db->name[db->n], buf + p + sizeof(d), d.d_namelen);
		db->type[db->n] = d.d_type;
		db->off[db->n] = d.d_off;
		sz = (sizeof(d) + d.d_namelen + 7) & ~(size_t)7;
		p += sz;
		db->n++;
	}
	CHECK(p == len);
}

static int
dir_find(const struct dirbuf *db, const char *name)
{
	unsigned i;

	for (i = 0; i < db->n; i++)
		if (strcmp(db->name[i], name) == 0)
			return (int)i;
	return -1;
}

/*
 * The requests.
 */

static void
rq(uid_t uid, gid_t gid)
{
	free(R.buf);
	memset(&R, 0, sizeof(R));
	R.ctx.uid = uid;
	R.ctx.gid = gid;
	R.ctx.pid = 1;
}

/* Every operation answers exactly once. */
static void
once(void)
{
	CHECK(R.nreplies == 1);
}

static void
ok_kind(int kind)
{
	once();
	CHECK(R.kind == kind);
	if (R.kind == K_ERR)
		fprintf(stderr, "  (answered with errno %d)\n", R.err);
}

static void
err_is(int e)
{
	once();
	CHECK(R.kind == K_ERR && R.err == e);
	if (R.kind != K_ERR)
		fprintf(stderr, "  (expected errno %d, got kind %d)\n", e,
		    R.kind);
	else if (R.err != e)
		fprintf(stderr, "  (expected errno %d, got %d)\n", e, R.err);
}

static void
start(const char *tag, uint64_t mib, int ro, int export_mode)
{
	struct vibefs_mount_args a;
	struct vibefs_vfs_args va;

	timg_make(&ti, tag, 1, mib * MIB, 0);
	vibefs_mount_defaults(&a);
	a.ma_writeback_ns = 3600000 * MS;
	a.ma_host_id = host;
	a.ma_host_name = "host-a";
	if (ro)
		a.ma_flags |= VIBEFS_MNT_RDONLY;
	memset(&va, 0, sizeof(va));
	if (vibefs_vfs_mount(ti.dev, (unsigned)ti.n, &a, &va, &V, msg,
	    sizeof(msg)) != 0) {
		fprintf(stderr, "mount: %s\n", msg);
		exit(1);
	}
	CHECK(vibefs_fuse_init(&VX, V, export_mode, ATTR_TO, ENTRY_TO) == 0);
	O = vibefs_fuse_ops();
	rq(0, 0);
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

	CHECK(vibefs_fuse_shutdown(&VX) == 0);
	/* A reference that an operation did not give back makes this EBUSY. */
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	probs = 0;
	CHECK(vibefs_fs_open(ti.dev, (unsigned)ti.n, &fs, msg, sizeof(msg)) == 0);
	CHECK(vibefs_check(fs, report, &probs, &np) == 0 && probs == 0);
	vibefs_fs_close(fs);
	timg_close(&ti);
	free(R.buf);
	memset(&R, 0, sizeof(R));
}

/* What the tests do again and again. */

static uint64_t
t_mkdir(uint64_t parent, const char *name, mode_t mode)
{
	rq(0, 0);
	O->mkdir(&R, parent, name, mode);
	ok_kind(K_ENTRY);
	CHECK(R.e.ino != 0 && S_ISDIR(R.e.attr.st_mode));
	return R.e.ino;
}

static void
t_release(uint64_t ino, uint64_t fh)
{
	struct fuse_file_info fi;

	memset(&fi, 0, sizeof(fi));
	fi.fh = fh;
	rq(0, 0);
	O->release(&R, ino, &fi);
	err_is(0);
}

static void
t_forget(uint64_t ino, uint64_t n)
{
	rq(0, 0);
	O->forget(&R, ino, n);
	ok_kind(K_FORGET);
}

static size_t
t_write(uint64_t fh, uint64_t ino, const void *data, size_t len, off_t off)
{
	struct fuse_file_info fi;

	memset(&fi, 0, sizeof(fi));
	fi.fh = fh;
	rq(0, 0);
	O->write(&R, ino, data, len, off, &fi);
	once();
	return R.kind == K_WRITE ? R.len : (size_t)-1;
}

/* The lookup count a node has in the table. */
static uint64_t
lookups(uint64_t id)
{
	return vibefs_ftab_lookups(VX.vx_ftab, id);
}

static int
exists_name(uint64_t parent_id, const char *name, struct vibefs_vattr *va)
{
	struct vibefs_ic *dir, *ic = NULL;
	static const struct vibefs_cred su = { 0, 0, NULL, 0, 1 };
	int e;

	CHECK(vibefs_ftab_get(VX.vx_ftab, parent_id, &dir) == 0);
	e = vibefs_vfs_lookup(V, &su, dir, name, strlen(name), &ic);
	CHECK(vibefs_vfs_put(V, dir) == 0);
	if (e == 0) {
		if (va != NULL)
			vibefs_vfs_getattr(V, ic, va);
		CHECK(vibefs_vfs_put(V, ic) == 0);
		return 1;
	}
	CHECK(e == ENOENT);
	return 0;
}

/* A file made by a user: the node id, and the handle if asked for. */
static uint64_t
mkfile_as(uid_t uid, gid_t gid, uint64_t parent, const char *name,
    mode_t mode, int flags, uint64_t *fhp)
{
	struct fuse_file_info fi;
	uint64_t ino;

	memset(&fi, 0, sizeof(fi));
	fi.flags = flags | O_CREAT;
	rq(uid, gid);
	O->create(&R, parent, name, mode, &fi);
	ok_kind(K_CREATE);
	CHECK(R.e.ino != 0 && R.fi.fh != 0);
	ino = R.e.ino;
	if (fhp != NULL)
		*fhp = R.fi.fh;
	else
		t_release(ino, R.fi.fh);
	return ino;
}

static uint64_t
mkfile(uint64_t parent, const char *name, mode_t mode)
{
	return mkfile_as(0, 0, parent, name, mode, O_RDWR | O_EXCL, NULL);
}

static void
t_getattr(uint64_t ino, struct stat *st)
{
	rq(0, 0);
	O->getattr(&R, ino, NULL);
	ok_kind(K_ATTR);
	*st = R.st;
}

static void
t_chown(uint64_t ino, uid_t uid, gid_t gid)
{
	struct stat st;

	memset(&st, 0, sizeof(st));
	st.st_uid = uid;
	st.st_gid = gid;
	rq(0, 0);
	O->setattr(&R, ino, &st, FUSE_SET_ATTR_UID | FUSE_SET_ATTR_GID, NULL);
	ok_kind(K_ATTR);
}

static int
t_access(uid_t uid, uint64_t ino, int mask)
{
	rq(uid, uid);
	O->access(&R, ino, mask);
	once();
	CHECK(R.kind == K_ERR);
	return R.err;
}

/* Nodes, attributes, times, device numbers, symbolic links. */
static void
test_nodes(void)
{
	struct stat st;
	struct vibefs_vattr va;
	uint64_t d, f, c, b, l, fifo, fh;
	struct fuse_file_info fi;

	start("fdrv-nodes", 300, 0, 0);
	/* The root, id 1, with the timeouts the driver was given. */
	memset(&st, 0, sizeof(st));
	st.st_mode = 0777;
	rq(0, 0);
	O->setattr(&R, ROOT_ID, &st, FUSE_SET_ATTR_MODE, NULL);
	ok_kind(K_ATTR);
	CHECK((R.st.st_mode & 07777) == 0777 && R.timeout == ATTR_TO);
	rq(0, 0);
	O->getattr(&R, ROOT_ID, NULL);
	ok_kind(K_ATTR);
	CHECK(S_ISDIR(R.st.st_mode) && R.timeout == ATTR_TO);
	rq(0, 0);
	O->getattr(&R, 12345, NULL);
	err_is(ESTALE);

	/* mkdir: an entry with one lookup, the attributes, the timeouts. */
	d = t_mkdir(ROOT_ID, "d", 0750);
	CHECK(d != ROOT_ID && lookups(d) == 1);
	CHECK((R.e.attr.st_mode & 07777) == 0750 && R.e.attr.st_nlink == 2);
	CHECK(R.e.attr_timeout == ATTR_TO && R.e.entry_timeout == ENTRY_TO);
	CHECK(exists_name(ROOT_ID, "d", &va) && R.e.generation == va.va_gen);
	CHECK(R.e.attr.st_ino == (ino_t)va.va_ino);
	/* lookup counts again; a miss is a negative entry, not an error. */
	rq(0, 0);
	O->lookup(&R, ROOT_ID, "d");
	ok_kind(K_ENTRY);
	CHECK(R.e.ino == d && lookups(d) == 2);
	rq(0, 0);
	O->lookup(&R, ROOT_ID, "missing");
	ok_kind(K_ENTRY);
	CHECK(R.e.ino == 0 && R.e.entry_timeout == ENTRY_TO);
	rq(0, 0);
	O->lookup(&R, 4242, "x");
	err_is(ESTALE);
	rq(0, 0);
	O->mkdir(&R, ROOT_ID, "d", 0755);
	err_is(EEXIST);

	/* Device numbers (major and minor are not the same number). */
	rq(0, 0);
	O->mknod(&R, ROOT_ID, "chr", S_IFCHR | 0600, makedev(4, 5));
	ok_kind(K_ENTRY);
	c = R.e.ino;
	CHECK(S_ISCHR(R.e.attr.st_mode) && R.e.attr.st_rdev == makedev(4, 5));
	CHECK(major(R.e.attr.st_rdev) == 4 && minor(R.e.attr.st_rdev) == 5);
	rq(0, 0);
	O->mknod(&R, ROOT_ID, "blk", S_IFBLK | 0640, makedev(259, 66000));
	ok_kind(K_ENTRY);
	b = R.e.ino;
	CHECK(S_ISBLK(R.e.attr.st_mode) &&
	    major(R.e.attr.st_rdev) == 259 && minor(R.e.attr.st_rdev) == 66000);
	t_getattr(c, &st);
	CHECK(st.st_rdev == makedev(4, 5) && (st.st_mode & 07777) == 0600);
	rq(0, 0);
	O->mknod(&R, ROOT_ID, "fifo", S_IFIFO | 0640, 0);
	ok_kind(K_ENTRY);
	fifo = R.e.ino;
	CHECK(S_ISFIFO(R.e.attr.st_mode) && R.e.attr.st_rdev == 0);
	/* Devices are for the superuser. */
	rq(1000, 1000);
	O->mknod(&R, ROOT_ID, "chr2", S_IFCHR | 0600, makedev(1, 3));
	err_is(EPERM);
	rq(1000, 1000);
	O->mknod(&R, ROOT_ID, "reg", S_IFREG | 0644, 0);
	ok_kind(K_ENTRY);
	CHECK(S_ISREG(R.e.attr.st_mode) && R.e.attr.st_uid == 1000 &&
	    R.e.attr.st_gid == 1000);

	/* Symbolic links. */
	rq(0, 0);
	O->symlink(&R, "target/x", ROOT_ID, "sl");
	ok_kind(K_ENTRY);
	l = R.e.ino;
	CHECK(S_ISLNK(R.e.attr.st_mode) && R.e.attr.st_size == 8);
	rq(0, 0);
	O->readlink(&R, l);
	ok_kind(K_LINK);
	CHECK(R.len == 8 && strcmp(R.buf, "target/x") == 0);
	rq(0, 0);
	O->readlink(&R, d);
	err_is(EINVAL);

	/* Owners, with a group that is not the owner's number. */
	t_chown(d, 1234, 777);
	t_getattr(d, &st);
	CHECK(st.st_uid == 1234 && st.st_gid == 777);
	memset(&st, 0, sizeof(st));
	st.st_gid = 4;
	st.st_uid = 99;
	rq(0, 0);
	O->setattr(&R, d, &st, FUSE_SET_ATTR_GID, NULL);
	ok_kind(K_ATTR);
	CHECK(R.st.st_uid == 1234 && R.st.st_gid == 4);
	st.st_uid = 5;
	st.st_gid = 99;
	rq(0, 0);
	O->setattr(&R, d, &st, FUSE_SET_ATTR_UID, NULL);
	ok_kind(K_ATTR);
	CHECK(R.st.st_uid == 5 && R.st.st_gid == 4);

	/* Size, and the times asked for. */
	f = mkfile(ROOT_ID, "f", 0644);
	memset(&st, 0, sizeof(st));
	st.st_size = 5000;
	rq(0, 0);
	O->setattr(&R, f, &st, FUSE_SET_ATTR_SIZE, NULL);
	ok_kind(K_ATTR);
	CHECK(R.st.st_size == 5000);
	st.st_size = -1;
	rq(0, 0);
	O->setattr(&R, f, &st, FUSE_SET_ATTR_SIZE, NULL);
	err_is(EINVAL);
	memset(&st, 0, sizeof(st));
	st.st_atim.tv_sec = 1000000;
	st.st_atim.tv_nsec = 111;
	st.st_mtim.tv_sec = 2000000;
	st.st_mtim.tv_nsec = 222;
	rq(0, 0);
	O->setattr(&R, f, &st, FUSE_SET_ATTR_ATIME | FUSE_SET_ATTR_MTIME, NULL);
	ok_kind(K_ATTR);
	CHECK(R.st.st_atim.tv_sec == 1000000 && R.st.st_atim.tv_nsec == 111);
	CHECK(R.st.st_mtim.tv_sec == 2000000 && R.st.st_mtim.tv_nsec == 222);
	CHECK(R.st.st_ctim.tv_sec > 2000000);
	st.st_mtim.tv_nsec = -1;
	rq(0, 0);
	O->setattr(&R, f, &st, FUSE_SET_ATTR_MTIME, NULL);
	err_is(EINVAL);
	st.st_atim.tv_nsec = -1;
	rq(0, 0);
	O->setattr(&R, f, &st, FUSE_SET_ATTR_ATIME, NULL);
	err_is(EINVAL);
	rq(0, 0);
	O->setattr(&R, f, &st, FUSE_SET_ATTR_MTIME_NOW | FUSE_SET_ATTR_ATIME_NOW,
	    NULL);
	ok_kind(K_ATTR);
	CHECK(R.st.st_mtim.tv_sec > 2000000 && R.st.st_atim.tv_sec > 1000000);
	/* By the handle of an open file: no permission is asked again. */
	f = mkfile_as(1000, 1000, ROOT_ID, "w200", 0200, O_WRONLY | O_EXCL, &fh);
	memset(&st, 0, sizeof(st));
	st.st_size = 100;
	memset(&fi, 0, sizeof(fi));
	fi.fh = fh;
	rq(1000, 1000);
	O->setattr(&R, f, &st, FUSE_SET_ATTR_SIZE, &fi);
	ok_kind(K_ATTR);
	CHECK(R.st.st_size == 100);
	t_release(f, fh);

	/* flush does nothing, lseek and fallocate. */
	f = mkfile_as(0, 0, ROOT_ID, "seek", 0644, O_RDWR | O_EXCL, &fh);
	memset(&fi, 0, sizeof(fi));
	fi.fh = fh;
	rq(0, 0);
	O->flush(&R, f, &fi);
	err_is(0);
	CHECK(t_write(fh, f, "0123456789", 10, 0) == 10);
	rq(0, 0);
	O->lseek(&R, f, 77, SEEK_SET, &fi);
	once();
	CHECK(R.kind == K_LSEEK && R.off == 77);
	rq(0, 0);
	O->lseek(&R, f, 0, SEEK_HOLE, &fi);
	once();
	CHECK(R.kind == K_LSEEK && R.off == 10);
	rq(0, 0);
	O->lseek(&R, f, 0, SEEK_DATA, &fi);
	once();
	CHECK(R.kind == K_LSEEK && R.off == 0);
	rq(0, 0);
	O->lseek(&R, f, 20, SEEK_DATA, &fi);
	err_is(ENXIO);
	rq(0, 0);
	O->lseek(&R, f, 0, 77, &fi);
	err_is(EINVAL);
	rq(0, 0);
	O->fallocate(&R, f, 0, 0, 8192, &fi);
	err_is(0);
	t_getattr(f, &st);
	CHECK(st.st_size == 8192);
	rq(0, 0);
	O->fallocate(&R, f, 1, 8192, 8192, &fi);
	err_is(0);
	t_getattr(f, &st);
	CHECK(st.st_size == 8192);
	/* Punching a hole (with KEEP_SIZE); no other mode. */
	rq(0, 0);
	O->fallocate(&R, f, 3, 0, 4096, &fi);
	err_is(0);
	t_getattr(f, &st);
	CHECK(st.st_size == 8192);
	rq(0, 0);
	O->fallocate(&R, f, 0x10, 0, 4096, &fi);
	err_is(EOPNOTSUPP);
	t_release(f, fh);
	(void)b;
	(void)fifo;
	finish();
}

/* create: an exclusive one, over a name that is there, with O_TRUNC. */
static void
test_create(void)
{
	struct fuse_file_info fi;
	struct stat st;
	uint64_t f, d, fh, ino2, before;
	char buf[16];

	start("fdrv-create", 300, 0, 0);
	rq(0, 0);
	{
		struct stat s;

		memset(&s, 0, sizeof(s));
		s.st_mode = 0777;
		O->setattr(&R, ROOT_ID, &s, FUSE_SET_ATTR_MODE, NULL);
		ok_kind(K_ATTR);
	}
	/* Open flags: the page cache is kept, unless O_DIRECT. */
	memset(&fi, 0, sizeof(fi));
	fi.flags = O_CREAT | O_EXCL | O_RDWR;
	rq(0, 0);
	O->create(&R, ROOT_ID, "f", 0644, &fi);
	ok_kind(K_CREATE);
	f = R.e.ino;
	fh = R.fi.fh;
	CHECK(R.fi.keep_cache == 1 && R.fi.direct_io == 0);
	CHECK(lookups(f) == 1 && S_ISREG(R.e.attr.st_mode));
	CHECK(R.e.attr_timeout == ATTR_TO && R.e.entry_timeout == ENTRY_TO);
	CHECK(VX.vx_nhandles == 1);
	CHECK(t_write(fh, f, "hello", 5, 0) == 5);
	t_release(f, fh);
	CHECK(VX.vx_nhandles == 0);
	memset(&fi, 0, sizeof(fi));
	fi.flags = O_CREAT | O_EXCL | O_RDWR | O_DIRECT;
	rq(0, 0);
	O->create(&R, ROOT_ID, "g", 0644, &fi);
	ok_kind(K_CREATE);
	CHECK(R.fi.direct_io == 1 && R.fi.keep_cache == 0);
	t_release(R.e.ino, R.fi.fh);

	/* O_EXCL over a name: EEXIST, and no handle is left. */
	fi.flags = O_CREAT | O_EXCL | O_RDWR;
	rq(0, 0);
	O->create(&R, ROOT_ID, "f", 0644, &fi);
	err_is(EEXIST);
	CHECK(VX.vx_nhandles == 0 && lookups(f) == 1);

	/* Without O_EXCL the name that is there is opened, and counted. */
	fi.flags = O_CREAT | O_RDWR;
	rq(0, 0);
	O->create(&R, ROOT_ID, "f", 0600, &fi);
	ok_kind(K_CREATE);
	CHECK(R.e.ino == f && lookups(f) == 2);
	CHECK((R.e.attr.st_mode & 07777) == 0644 && R.e.attr.st_size == 5);
	fh = R.fi.fh;
	memset(&fi, 0, sizeof(fi));
	fi.fh = fh;
	rq(0, 0);
	O->read(&R, f, 16, 0, &fi);
	ok_kind(K_BUF);
	CHECK(R.len == 5 && memcmp(R.buf, "hello", 5) == 0);
	t_release(f, fh);
	/* With O_TRUNC it is emptied, and the answer says so. */
	memset(&fi, 0, sizeof(fi));
	fi.flags = O_CREAT | O_RDWR | O_TRUNC;
	rq(0, 0);
	O->create(&R, ROOT_ID, "f", 0600, &fi);
	ok_kind(K_CREATE);
	CHECK(R.e.ino == f && lookups(f) == 3 && R.e.attr.st_size == 0);
	fh = R.fi.fh;
	t_getattr(f, &st);
	CHECK(st.st_size == 0);
	CHECK(t_write(fh, f, "abc", 3, 0) == 3);
	t_release(f, fh);
	/* A directory is EISDIR, a file this user cannot write is EACCES. */
	d = t_mkdir(ROOT_ID, "d", 0755);
	memset(&fi, 0, sizeof(fi));
	fi.flags = O_CREAT | O_RDWR;
	rq(0, 0);
	O->create(&R, ROOT_ID, "d", 0644, &fi);
	err_is(EISDIR);
	CHECK(VX.vx_nhandles == 0 && lookups(d) == 1);
	ino2 = mkfile_as(1000, 1000, ROOT_ID, "ro", 0400, O_RDONLY | O_EXCL, NULL);
	before = lookups(ino2);
	fi.flags = O_CREAT | O_WRONLY | O_TRUNC;
	rq(2000, 2000);
	O->create(&R, ROOT_ID, "ro", 0644, &fi);
	err_is(EACCES);
	CHECK(VX.vx_nhandles == 0 && lookups(ino2) == before);
	t_getattr(ino2, &st);
	CHECK(st.st_size == 0);
	/* And the data of the file that was truncated is what was written. */
	memset(&fi, 0, sizeof(fi));
	fi.flags = O_RDONLY;
	rq(0, 0);
	O->open(&R, f, &fi);
	ok_kind(K_OPEN);
	fh = R.fi.fh;
	memset(&fi, 0, sizeof(fi));
	fi.fh = fh;
	rq(0, 0);
	O->read(&R, f, 16, 0, &fi);
	ok_kind(K_BUF);
	memset(buf, 0, sizeof(buf));
	memcpy(buf, R.buf, R.len);
	CHECK(R.len == 3 && strcmp(buf, "abc") == 0);
	t_release(f, fh);
	finish();
}

/* open: the access modes reach the layer as they are. */
static void
test_open(void)
{
	struct fuse_file_info fi;
	struct stat st;
	uint64_t w, r, a, fh;

	start("fdrv-open", 300, 0, 0);
	rq(0, 0);
	memset(&st, 0, sizeof(st));
	st.st_mode = 0777;
	O->setattr(&R, ROOT_ID, &st, FUSE_SET_ATTR_MODE, NULL);
	ok_kind(K_ATTR);
	/* Write-only, a file that cannot be read by the one who owns it. */
	w = mkfile_as(1000, 1000, ROOT_ID, "w", 0200, O_WRONLY | O_EXCL, NULL);
	memset(&fi, 0, sizeof(fi));
	fi.flags = O_WRONLY;
	rq(1000, 1000);
	O->open(&R, w, &fi);
	ok_kind(K_OPEN);
	fh = R.fi.fh;
	CHECK(R.fi.keep_cache == 1 && R.fi.direct_io == 0);
	CHECK(t_write(fh, w, "data", 4, 0) == 4);
	memset(&fi, 0, sizeof(fi));
	fi.fh = fh;
	rq(1000, 1000);
	O->read(&R, w, 4, 0, &fi);
	CHECK(R.kind == K_ERR);
	t_release(w, fh);
	fi.flags = O_RDONLY;
	fi.fh = 0;
	rq(1000, 1000);
	O->open(&R, w, &fi);
	err_is(EACCES);
	fi.flags = O_RDWR;
	rq(1000, 1000);
	O->open(&R, w, &fi);
	err_is(EACCES);
	CHECK(VX.vx_nhandles == 0);
	/* Read-only, a file that its owner can write if she asks to. */
	r = mkfile_as(1000, 1000, ROOT_ID, "r", 0400, O_RDONLY | O_EXCL, NULL);
	t_chown(r, 1000, 1000);
	fi.flags = O_RDONLY;
	rq(1000, 1000);
	O->open(&R, r, &fi);
	ok_kind(K_OPEN);
	fh = R.fi.fh;
	CHECK(t_write(fh, r, "x", 1, 0) == (size_t)-1 && R.err == EBADF);
	t_release(r, fh);
	fi.flags = O_WRONLY;
	rq(1000, 1000);
	O->open(&R, r, &fi);
	err_is(EACCES);
	/* An open for read-write of a file only readable: EACCES. */
	fi.flags = O_RDWR;
	rq(1000, 1000);
	O->open(&R, r, &fi);
	err_is(EACCES);
	/* O_DIRECT: no page cache. */
	memset(&fi, 0, sizeof(fi));
	fi.flags = O_RDONLY | O_DIRECT;
	rq(1000, 1000);
	O->open(&R, r, &fi);
	ok_kind(K_OPEN);
	CHECK(R.fi.direct_io == 1 && R.fi.keep_cache == 0);
	t_release(r, R.fi.fh);
	/* O_APPEND writes at the end whatever the offset. */
	a = mkfile_as(0, 0, ROOT_ID, "a", 0644, O_RDWR | O_EXCL, NULL);
	memset(&fi, 0, sizeof(fi));
	fi.flags = O_WRONLY | O_APPEND;
	rq(0, 0);
	O->open(&R, a, &fi);
	ok_kind(K_OPEN);
	fh = R.fi.fh;
	CHECK(t_write(fh, a, "AAAA", 4, 0) == 4);
	CHECK(t_write(fh, a, "BBBB", 4, 0) == 4);
	t_release(a, fh);
	t_getattr(a, &st);
	CHECK(st.st_size == 8);
	/* O_TRUNC: the kernel leaves it to us. */
	memset(&fi, 0, sizeof(fi));
	fi.flags = O_WRONLY | O_TRUNC;
	rq(0, 0);
	O->open(&R, a, &fi);
	ok_kind(K_OPEN);
	t_release(a, R.fi.fh);
	t_getattr(a, &st);
	CHECK(st.st_size == 0);
	/* A truncate that is refused closes the handle. */
	memset(&fi, 0, sizeof(fi));
	fi.flags = O_WRONLY | O_TRUNC;
	rq(1000, 1000);
	O->open(&R, a, &fi);
	err_is(EACCES);
	CHECK(VX.vx_nhandles == 0);
	/* An open the reply does not reach is closed. */
	memset(&fi, 0, sizeof(fi));
	fi.flags = O_RDONLY;
	rq(0, 0);
	R.rc = -ENOENT;
	O->open(&R, a, &fi);
	once();
	CHECK(R.kind == K_OPEN && VX.vx_nhandles == 0);
	finish();
}

/* access(2): every bit of the mask is asked of the layer. */
static void
test_access(void)
{
	struct stat st;
	uint64_t f0, f444, f200, f755, d500, d700, none;

	start("fdrv-access", 300, 0, 0);
	rq(0, 0);
	memset(&st, 0, sizeof(st));
	st.st_mode = 0777;
	O->setattr(&R, ROOT_ID, &st, FUSE_SET_ATTR_MODE, NULL);
	ok_kind(K_ATTR);
	f0 = mkfile_as(1000, 1000, ROOT_ID, "f0", 0, O_RDONLY | O_EXCL, NULL);
	f444 = mkfile_as(1000, 1000, ROOT_ID, "f444", 0444, O_RDONLY | O_EXCL,
	    NULL);
	f200 = mkfile_as(1000, 1000, ROOT_ID, "f200", 0200, O_WRONLY | O_EXCL,
	    NULL);
	f755 = mkfile_as(1000, 1000, ROOT_ID, "f755", 0755, O_RDWR | O_EXCL,
	    NULL);
	rq(1000, 1000);
	O->mkdir(&R, ROOT_ID, "d500", 0500);
	ok_kind(K_ENTRY);
	d500 = R.e.ino;
	rq(1000, 1000);
	O->mkdir(&R, ROOT_ID, "d700", 0700);
	ok_kind(K_ENTRY);
	d700 = R.e.ino;
	CHECK(f0 != 0 && f444 != 0 && f200 != 0 && f755 != 0);

	CHECK(t_access(1000, f0, F_OK) == 0);
	CHECK(t_access(1000, f0, R_OK) == EACCES);
	CHECK(t_access(1000, f0, W_OK) == EACCES);
	CHECK(t_access(1000, f0, X_OK) == EACCES);
	CHECK(t_access(1000, f444, R_OK) == 0);
	CHECK(t_access(1000, f444, W_OK) == EACCES);
	CHECK(t_access(1000, f444, X_OK) == EACCES);
	CHECK(t_access(1000, f444, R_OK | W_OK) == EACCES);
	CHECK(t_access(1000, f200, W_OK) == 0);
	CHECK(t_access(1000, f200, R_OK) == EACCES);
	CHECK(t_access(1000, f200, X_OK) == EACCES);
	CHECK(t_access(1000, f755, R_OK | W_OK | X_OK) == 0);
	CHECK(t_access(2000, f755, R_OK | X_OK) == 0);
	CHECK(t_access(2000, f755, W_OK) == EACCES);
	CHECK(t_access(2000, f755, R_OK | W_OK) == EACCES);
	CHECK(t_access(1000, d500, R_OK | X_OK) == 0);
	CHECK(t_access(1000, d500, W_OK) == EACCES);
	CHECK(t_access(1000, d700, R_OK | W_OK | X_OK) == 0);
	CHECK(t_access(2000, d700, R_OK) == EACCES);
	CHECK(t_access(2000, d700, X_OK) == EACCES);
	/* The superuser reads and writes everything, and runs what has an x. */
	CHECK(t_access(0, f0, R_OK | W_OK) == 0);
	CHECK(t_access(0, f755, X_OK) == 0);
	CHECK(t_access(0, f444, X_OK) == EACCES);
	/* A node that is not there. */
	none = 987654;
	CHECK(t_access(1000, none, F_OK) == ESTALE);
	finish();
}

static void
test_statfs(void)
{
	struct vibefs_vstat vs;
	uint64_t f, fh;
	char *big;
	uint64_t before;

	start("fdrv-statfs", 300, 0, 0);
	vibefs_vfs_statvfs(V, &vs);
	rq(0, 0);
	O->statfs(&R, ROOT_ID);
	ok_kind(K_STATFS);
	CHECK(R.sv.f_bsize == vs.vs_bsize && R.sv.f_frsize == vs.vs_frsize);
	CHECK(R.sv.f_blocks == vs.vs_blocks && R.sv.f_bfree == vs.vs_bfree);
	CHECK(R.sv.f_bavail == vs.vs_bavail && R.sv.f_files == vs.vs_files);
	CHECK(R.sv.f_ffree == vs.vs_ffree && R.sv.f_favail == vs.vs_favail);
	CHECK(R.sv.f_fsid == vs.vs_fsid);
	CHECK(R.sv.f_namemax == 255 && vs.vs_namemax == 255);
	CHECK(R.sv.f_flag == 0);
	CHECK(R.sv.f_bsize > 0 && R.sv.f_frsize > 0);
	CHECK(R.sv.f_blocks > 0 && R.sv.f_bfree > 0 && R.sv.f_bavail > 0);
	CHECK(R.sv.f_bavail <= R.sv.f_bfree && R.sv.f_bfree <= R.sv.f_blocks);
	CHECK(R.sv.f_files > 0 && R.sv.f_ffree > 0 && R.sv.f_favail > 0);
	before = R.sv.f_bfree;
	/* A file takes blocks, and gives them back when it is gone. */
	big = malloc(2 * MIB);
	CHECK(big != NULL);
	if (big == NULL)
		exit(1);
	memset(big, 'x', 2 * MIB);
	f = mkfile_as(0, 0, ROOT_ID, "big", 0644, O_RDWR | O_EXCL, &fh);
	CHECK(t_write(fh, f, big, 2 * MIB, 0) == 2 * MIB);
	free(big);
	rq(0, 0);
	O->statfs(&R, ROOT_ID);
	ok_kind(K_STATFS);
	CHECK(R.sv.f_bfree + 400 < before && R.sv.f_bavail + 400 < before);
	t_release(f, fh);
	rq(0, 0);
	O->unlink(&R, ROOT_ID, "big");
	err_is(0);
	t_forget(f, 1);
	rq(0, 0);
	O->statfs(&R, ROOT_ID);
	ok_kind(K_STATFS);
	CHECK(R.sv.f_bfree + 64 >= before && R.sv.f_bfree <= before + 64);
	finish();

	/* A read-only mount says so. */
	start("fdrv-statfs-ro", 300, 1, 0);
	rq(0, 0);
	O->statfs(&R, ROOT_ID);
	ok_kind(K_STATFS);
	CHECK((R.sv.f_flag & ST_RDONLY) != 0);
	CHECK(R.sv.f_blocks > 0 && R.sv.f_bfree > 0);
	rq(0, 0);
	O->mkdir(&R, ROOT_ID, "x", 0755);
	err_is(EROFS);
	rq(0, 0);
	O->mknod(&R, ROOT_ID, "x", S_IFREG | 0644, 0);
	err_is(EROFS);
	rq(0, 0);
	O->symlink(&R, "t", ROOT_ID, "x");
	err_is(EROFS);
	finish();
}

static uint64_t
t_opendir(uint64_t ino)
{
	struct fuse_file_info fi;

	memset(&fi, 0, sizeof(fi));
	rq(0, 0);
	O->opendir(&R, ino, &fi);
	ok_kind(K_OPEN);
	CHECK(R.fi.fh != 0);
	return R.fi.fh;
}

static void
t_readdir(uint64_t ino, uint64_t fh, size_t size, off_t off, int plus,
    struct dirbuf *db)
{
	struct fuse_file_info fi;

	memset(&fi, 0, sizeof(fi));
	fi.fh = fh;
	rq(0, 0);
	if (plus)
		O->readdirplus(&R, ino, size, off, &fi);
	else
		O->readdir(&R, ino, size, off, &fi);
	once();
	memset(db, 0, sizeof(*db));
	if (R.kind == K_BUF)
		decode(db, R.buf, R.len, plus);
}

static void
t_closedir(uint64_t ino, uint64_t fh)
{
	struct fuse_file_info fi;

	memset(&fi, 0, sizeof(fi));
	fi.fh = fh;
	rq(0, 0);
	O->releasedir(&R, ino, &fi);
	err_is(0);
}

/* readdir and readdirplus: types, cookies, counts of lookups. */
static void
test_readdir(void)
{
	struct dirbuf db, all;
	uint64_t d, sub, reg, lnk, chr, fifo, fh;
	unsigned n;
	int i, pass;
	off_t off;
	static const struct { const char *name; uint32_t type; } want[] = {
		{ "reg", S_IFREG >> 12 }, { "sub", S_IFDIR >> 12 },
		{ "lnk", S_IFLNK >> 12 }, { "chr", S_IFCHR >> 12 },
		{ "fifo", S_IFIFO >> 12 }, { ".", S_IFDIR >> 12 },
		{ "..", S_IFDIR >> 12 },
	};

	start("fdrv-readdir", 300, 0, 0);
	d = t_mkdir(ROOT_ID, "dd", 0755);
	reg = mkfile(d, "reg", 0644);
	sub = t_mkdir(d, "sub", 0755);
	rq(0, 0);
	O->symlink(&R, "x", d, "lnk");
	ok_kind(K_ENTRY);
	lnk = R.e.ino;
	rq(0, 0);
	O->mknod(&R, d, "chr", S_IFCHR | 0600, makedev(1, 3));
	ok_kind(K_ENTRY);
	chr = R.e.ino;
	rq(0, 0);
	O->mknod(&R, d, "fifo", S_IFIFO | 0600, 0);
	ok_kind(K_ENTRY);
	fifo = R.e.ino;

	/* The types of the entries are right with no stat. */
	fh = t_opendir(d);
	t_readdir(d, fh, 4096, 0, 0, &db);
	CHECK(R.kind == K_BUF && db.n == 7);
	for (i = 0; i < 7; i++) {
		int k = dir_find(&db, want[i].name);

		CHECK(k >= 0 && db.type[k] == want[i].type);
	}
	/* From any cookie on, the rest follows (and the offsets grow). */
	for (i = 0; i + 1 < (int)db.n; i++) {
		struct dirbuf rest;

		CHECK(db.off[i] < db.off[i + 1]);
		t_readdir(d, fh, 4096, (off_t)db.off[i], 0, &rest);
		CHECK(rest.n == db.n - (unsigned)i - 1);
		if (rest.n > 0)
			CHECK(strcmp(rest.name[0], db.name[i + 1]) == 0);
	}
	t_readdir(d, fh, 4096, (off_t)db.off[db.n - 1], 0, &all);
	CHECK(R.kind == K_BUF && R.len == 0);
	/* A small buffer takes a few entries at a time. */
	memset(&all, 0, sizeof(all));
	off = 0;
	n = 0;
	for (pass = 0; pass < 20; pass++) {
		struct dirbuf part;

		t_readdir(d, fh, 64, off, 0, &part);
		CHECK(R.kind == K_BUF && part.n <= 2);
		if (part.n == 0)
			break;
		for (i = 0; i < (int)part.n; i++) {
			CHECK(dir_find(&all, part.name[i]) < 0);
			memcpy(all.name[all.n++], part.name[i], 64);
		}
		off = (off_t)part.off[part.n - 1];
		n++;
	}
	CHECK(all.n == 7 && n >= 4);
	/* An entry larger than the buffer: an error, not an endless loop. */
	t_readdir(d, fh, 16, 0, 0, &all);
	err_is(EINVAL);
	t_closedir(d, fh);

	/* readdirplus: every entry is a lookup, "." and ".." are not. */
	{
		uint64_t l_d = lookups(d), l_root = lookups(ROOT_ID);
		uint64_t l_reg = lookups(reg), l_sub = lookups(sub);

		fh = t_opendir(d);
		t_readdir(d, fh, 8192, 0, 1, &db);
		CHECK(R.kind == K_BUF && db.n == 7);
		CHECK(db.eino[dir_find(&db, "reg")] == reg);
		CHECK(db.eino[dir_find(&db, "sub")] == sub);
		CHECK(db.eino[dir_find(&db, "lnk")] == lnk);
		CHECK(db.eino[dir_find(&db, "chr")] == chr);
		CHECK(db.eino[dir_find(&db, "fifo")] == fifo);
		CHECK(db.eino[dir_find(&db, ".")] == 0);
		CHECK(db.eino[dir_find(&db, "..")] == 0);
		CHECK(lookups(reg) == l_reg + 1 && lookups(sub) == l_sub + 1);
		CHECK(lookups(d) == l_d && lookups(ROOT_ID) == l_root);
		/* The types are the same with the entries. */
		for (i = 0; i < 7; i++) {
			int k = dir_find(&db, want[i].name);

			CHECK(k >= 0 && db.type[k] == want[i].type);
		}
		/*
		 * Out of memory at each allocation of the listing (the list
		 * of ids it keeps, the entries): whatever entry went with a
		 * node is counted once, the others are not counted at all.
		 */
		l_reg = lookups(reg);
		l_sub = lookups(sub);
		for (i = 0; i < 40; i++) {
			struct fuse_file_info fi;
			int firedrd, k, nreg = 0, nsub = 0;

			memset(&fi, 0, sizeof(fi));
			fi.fh = fh;
			rq(0, 0);
			vibefs_user_alloc_fail_after = i;
			O->readdirplus(&R, d, 8192, 0, &fi);
			firedrd = vibefs_user_alloc_fail_after == -1;
			vibefs_user_alloc_fail_after = -1;
			once();
			if (R.kind == K_BUF) {
				decode(&db, R.buf, R.len, 1);
				for (k = 0; k < (int)db.n; k++) {
					nreg += db.eino[k] == reg;
					nsub += db.eino[k] == sub;
				}
			}
			CHECK(lookups(reg) == l_reg + (uint64_t)nreg);
			CHECK(lookups(sub) == l_sub + (uint64_t)nsub);
			/* Give back what the kernel was told about. */
			if (nreg > 0)
				t_forget(reg, (uint64_t)nreg);
			if (nsub > 0)
				t_forget(sub, (uint64_t)nsub);
			if (!firedrd)
				break;
		}
		/* The kernel does not get the answer: nothing stays counted. */
		l_reg = lookups(reg);
		l_sub = lookups(sub);
		rq(0, 0);
		{
			struct fuse_file_info fi;

			memset(&fi, 0, sizeof(fi));
			fi.fh = fh;
			R.rc = -EINTR;
			O->readdirplus(&R, d, 8192, 0, &fi);
		}
		once();
		CHECK(lookups(reg) == l_reg && lookups(sub) == l_sub);
		CHECK(lookups(d) == l_d && lookups(ROOT_ID) == l_root);
		t_closedir(d, fh);
	}
	/* A directory the user cannot search gives entries with no node. */
	t_chown(d, 1000, 1000);
	{
		struct stat st;
		struct fuse_file_info fi;

		memset(&st, 0, sizeof(st));
		st.st_mode = 0744;
		rq(0, 0);
		O->setattr(&R, d, &st, FUSE_SET_ATTR_MODE, NULL);
		ok_kind(K_ATTR);
		memset(&fi, 0, sizeof(fi));
		rq(2000, 2000);
		O->opendir(&R, d, &fi);
		ok_kind(K_OPEN);
		fh = R.fi.fh;
		memset(&fi, 0, sizeof(fi));
		fi.fh = fh;
		rq(2000, 2000);
		O->readdirplus(&R, d, 8192, 0, &fi);
		ok_kind(K_BUF);
		decode(&db, R.buf, R.len, 1);
		CHECK(db.n == 7);
		for (i = 0; i < (int)db.n; i++)
			CHECK(db.eino[i] == 0);
		t_closedir(d, fh);
	}
	finish();
}

/* Names: rename, link, unlink and rmdir, and what they must give back. */
static void
test_names(void)
{
	uint64_t a, d1, d2, f, h;
	struct vibefs_vattr va;
	struct stat st;
	uint64_t free0, free1;
	struct vibefs_alloc_stats as;
	struct fuse_forget_data fd[2];
	struct vibefs_ic *ic;
	uint64_t fh;
	char *big;

	start("fdrv-names", 300, 0, 0);
	rq(0, 0);
	memset(&st, 0, sizeof(st));
	st.st_mode = 0777;
	O->setattr(&R, ROOT_ID, &st, FUSE_SET_ATTR_MODE, NULL);
	ok_kind(K_ATTR);
	d1 = t_mkdir(ROOT_ID, "d1", 0755);
	d2 = t_mkdir(ROOT_ID, "d2", 0755);
	a = mkfile(d1, "a", 0644);
	(void)mkfile(d1, "b", 0644);

	/* rename in a directory, and over a name, and across directories. */
	rq(0, 0);
	O->rename(&R, d1, "a", d1, "a2", 0);
	err_is(0);
	CHECK(!exists_name(d1, "a", NULL) && exists_name(d1, "a2", NULL));
	rq(0, 0);
	O->rename(&R, d1, "a2", d1, "b", 0);
	err_is(0);
	CHECK(!exists_name(d1, "a2", NULL) && exists_name(d1, "b", &va));
	CHECK(va.va_ino == vibefs_ftab_nodeid(VX.vx_ftab, va.va_ino) &&
	    va.va_ino == a);
	rq(0, 0);
	O->rename(&R, d1, "b", d2, "moved", 0);
	err_is(0);
	CHECK(!exists_name(d1, "b", NULL) && exists_name(d2, "moved", NULL));
	rq(0, 0);
	O->rename(&R, d2, "moved", d1, "k", 1);
	err_is(0);
	f = mkfile(d2, "e", 0644);
	rq(0, 0);
	O->rename(&R, d2, "e", d1, "k", 1);
	err_is(EEXIST);
	rq(0, 0);
	O->rename(&R, d2, "e", d1, "k", 2);
	err_is(EINVAL);
	rq(0, 0);
	O->rename(&R, d2, "e", d1, "k", 4);
	err_is(EINVAL);
	rq(0, 0);
	O->rename(&R, d2, "nothing", d1, "k2", 0);
	err_is(ENOENT);
	rq(0, 0);
	O->rename(&R, d2, "e", 424242, "k2", 0);
	err_is(ESTALE);
	rq(0, 0);
	O->rename(&R, 424242, "e", d2, "k2", 0);
	err_is(ESTALE);
	/* A directory across directories (its ".." changes). */
	{
		uint64_t sd = t_mkdir(d1, "sd", 0755);

		rq(0, 0);
		O->rename(&R, d1, "sd", d2, "sd", 0);
		err_is(0);
		rq(0, 0);
		O->rename(&R, d2, "sd", d2, "sd/inside", 0);
		CHECK(R.kind == K_ERR && R.err != 0);
		t_forget(sd, 1);
	}

	/* link: the same node, one lookup more, one link more. */
	h = lookups(f);
	rq(0, 0);
	O->link(&R, f, d1, "hard");
	ok_kind(K_ENTRY);
	CHECK(R.e.ino == f && lookups(f) == h + 1 && R.e.attr.st_nlink == 2);
	rq(0, 0);
	O->link(&R, f, d1, "hard");
	err_is(EEXIST);
	CHECK(lookups(f) == h + 1);
	rq(0, 0);
	O->link(&R, d1, d2, "dirlink");
	err_is(EPERM);
	rq(0, 0);
	O->link(&R, f, 424242, "x");
	err_is(ESTALE);
	rq(0, 0);
	O->link(&R, 424242, d1, "x");
	err_is(ESTALE);
	t_getattr(f, &st);
	CHECK(st.st_nlink == 2);
	/* The kernel does not get the answer of a link: the count is given back. */
	rq(0, 0);
	R.rc = -EINTR;
	O->link(&R, f, d1, "hard2");
	once();
	CHECK(lookups(f) == h + 1 && exists_name(d1, "hard2", NULL));

	/* unlink and rmdir. */
	rq(0, 0);
	O->unlink(&R, d1, "hard");
	err_is(0);
	rq(0, 0);
	O->unlink(&R, d1, "hard");
	err_is(ENOENT);
	rq(0, 0);
	O->unlink(&R, d1, "d");
	err_is(ENOENT);
	rq(0, 0);
	O->rmdir(&R, ROOT_ID, "d1");
	err_is(ENOTEMPTY);
	rq(0, 0);
	O->rmdir(&R, d2, "e");
	err_is(ENOTDIR);
	rq(0, 0);
	O->unlink(&R, ROOT_ID, "d2");
	CHECK(R.kind == K_ERR && R.err != 0);
	rq(0, 0);
	O->unlink(&R, 424242, "x");
	err_is(ESTALE);

	/*
	 * A file that is unlinked lives until the kernel forgets it, and then
	 * its blocks are free again.
	 */
	big = malloc(3 * MIB);
	CHECK(big != NULL);
	if (big == NULL)
		exit(1);
	memset(big, 'q', 3 * MIB);
	f = mkfile_as(0, 0, d1, "victim", 0644, O_RDWR | O_EXCL, &fh);
	CHECK(t_write(fh, f, big, 3 * MIB, 0) == 3 * MIB);
	free(big);
	t_release(f, fh);
	CHECK(vibefs_vfs_sync(V) == 0);
	vibefs_alloc_get_stats(vibefs_vfs_mount_of(V)->mnt_alloc, &as);
	free0 = as.as_free_blocks;
	rq(0, 0);
	O->unlink(&R, d1, "victim");
	err_is(0);
	CHECK(vibefs_ftab_get(VX.vx_ftab, f, &ic) == 0);
	vibefs_vfs_getattr(V, ic, &va);
	CHECK(va.va_nlink == 0 && va.va_size == 3 * MIB);
	CHECK(vibefs_vfs_put(V, ic) == 0);
	CHECK(vibefs_vfs_vget(V, va.va_ino, &ic) == 0 &&
	    vibefs_vfs_put(V, ic) == 0);
	{
		unsigned nodes = vibefs_ftab_count(VX.vx_ftab);

		/* forget_multi gives back several at once. */
		fd[0].ino = f;
		fd[0].nlookup = lookups(f);
		fd[1].ino = d2;
		fd[1].nlookup = 1;
		rq(0, 0);
		O->forget_multi(&R, 2, fd);
		ok_kind(K_FORGET);
		CHECK(vibefs_ftab_count(VX.vx_ftab) == nodes - 2);
		CHECK(lookups(f) == 0);
		CHECK(lookups(d2) == 0);
	}
	CHECK(vibefs_vfs_vget(V, va.va_ino, &ic) == ENOENT);
	CHECK(vibefs_vfs_sync(V) == 0 && vibefs_vfs_sync(V) == 0);
	vibefs_alloc_get_stats(vibefs_vfs_mount_of(V)->mnt_alloc, &as);
	free1 = as.as_free_blocks;
	CHECK(free1 >= free0 + 700);
	finish();
}

/* Credentials: groups, the sticky bit, the superuser. */
static void
test_creds(void)
{
	struct stat st;
	uint64_t g, s, x, fh;
	gid_t gl[256];
	int i;

	start("fdrv-creds", 300, 0, 0);
	rq(0, 0);
	memset(&st, 0, sizeof(st));
	st.st_mode = 0777;
	O->setattr(&R, ROOT_ID, &st, FUSE_SET_ATTR_MODE, NULL);
	ok_kind(K_ATTR);
	/* A directory for group 777 only. */
	g = t_mkdir(ROOT_ID, "grp", 0770);
	t_chown(g, 0, 777);
	{
		struct fuse_file_info fi;

		memset(&fi, 0, sizeof(fi));
		fi.flags = O_CREAT | O_EXCL | O_RDWR;
		/* No group at all. */
		rq(4321, 4321);
		O->create(&R, g, "x0", 0644, &fi);
		err_is(EACCES);
		/* Group 777 in the list. */
		rq(4321, 4321);
		R.groups[0] = 5;
		R.groups[1] = 777;
		R.ngroups = 2;
		O->create(&R, g, "x1", 0644, &fi);
		ok_kind(K_CREATE);
		CHECK(R.e.attr.st_uid == 4321 && R.e.attr.st_gid == 4321);
		t_release(R.e.ino, R.fi.fh);
		/* The main group of the caller counts too. */
		rq(5000, 777);
		O->create(&R, g, "x2", 0644, &fi);
		ok_kind(K_CREATE);
		CHECK(R.e.attr.st_gid == 777);
		t_release(R.e.ino, R.fi.fh);
		/* Lists around the size of the buffer on the stack (64). */
		for (i = 0; i < 256; i++)
			gl[i] = (gid_t)(1000 + i);
		{
			static const int sizes[] = { 1, 63, 64, 65, 101, 256 };
			unsigned k;
			char name[16];

			for (k = 0; k < sizeof(sizes) / sizeof(sizes[0]); k++) {
				/* 777 is the last of the list. */
				rq(4321, 4321);
				memcpy(R.groups, gl, sizeof(gl));
				R.groups[sizes[k] - 1] = 777;
				R.ngroups = sizes[k];
				snprintf(name, sizeof(name), "y%d", sizes[k]);
				fi.flags = O_CREAT | O_EXCL | O_RDWR;
				O->create(&R, g, name, 0644, &fi);
				ok_kind(K_CREATE);
				if (R.kind == K_CREATE)
					t_release(R.e.ino, R.fi.fh);
				/* And the same list without 777: no. */
				rq(4321, 4321);
				memcpy(R.groups, gl, sizeof(gl));
				R.groups[sizes[k] - 1] = 778;
				R.ngroups = sizes[k];
				snprintf(name, sizeof(name), "z%d", sizes[k]);
				O->create(&R, g, name, 0644, &fi);
				err_is(EACCES);
			}
		}
		/* The list cannot be read: the request is not run on a guess. */
		rq(4321, 4321);
		R.ngroups = -EIO;
		O->lookup(&R, g, "x1");
		err_is(EIO);
		rq(4321, 4321);
		R.ngroups = -EIO;
		O->create(&R, g, "x9", 0644, &fi);
		err_is(EIO);
		CHECK(!exists_name(g, "x9", NULL) && VX.vx_nhandles == 0);
		/* The superuser needs no group, and does not read any. */
		rq(0, 0);
		R.ngroups = -EIO;
		O->create(&R, g, "x3", 0644, &fi);
		ok_kind(K_CREATE);
		t_release(R.e.ino, R.fi.fh);
		/* Writing does not read the groups at all. */
		{
			uint64_t wf, wfh;

			wf = mkfile_as(4321, 4321, ROOT_ID, "wf", 0644,
			    O_RDWR | O_EXCL, &wfh);
			memset(&fi, 0, sizeof(fi));
			fi.fh = wfh;
			rq(4321, 4321);
			R.ngroups = -EIO;
			O->write(&R, wf, "abc", 3, 0, &fi);
			once();
			CHECK(R.kind == K_WRITE && R.len == 3);
			t_release(wf, wfh);
		}
	}
	/* chgrp: to a group of the caller, not to another. */
	x = mkfile_as(1000, 1000, ROOT_ID, "mine", 0644, O_RDWR | O_EXCL, NULL);
	memset(&st, 0, sizeof(st));
	st.st_gid = 24;
	st.st_uid = 1000;
	rq(1000, 1000);
	R.groups[0] = 4;
	R.groups[1] = 24;
	R.ngroups = 2;
	O->setattr(&R, x, &st, FUSE_SET_ATTR_GID, NULL);
	ok_kind(K_ATTR);
	CHECK(R.st.st_gid == 24 && R.st.st_uid == 1000);
	st.st_gid = 25;
	rq(1000, 1000);
	R.groups[0] = 4;
	R.groups[1] = 24;
	R.ngroups = 2;
	O->setattr(&R, x, &st, FUSE_SET_ATTR_GID, NULL);
	err_is(EPERM);
	rq(1000, 1000);
	O->setattr(&R, x, &st, FUSE_SET_ATTR_UID, NULL);
	CHECK(R.kind == K_ATTR);	/* the same owner: nothing to refuse */
	st.st_uid = 1001;
	rq(1000, 1000);
	O->setattr(&R, x, &st, FUSE_SET_ATTR_UID, NULL);
	err_is(EPERM);
	/* The sticky bit: only the owner of the file or of the directory. */
	s = t_mkdir(ROOT_ID, "sticky", 01777);
	x = mkfile_as(1000, 1000, s, "f", 0644, O_RDWR | O_EXCL, NULL);
	rq(2000, 2000);
	O->unlink(&R, s, "f");
	err_is(EPERM);
	rq(1000, 1000);
	O->unlink(&R, s, "f");
	err_is(0);
	t_forget(x, 1);
	fh = 0;
	(void)fh;
	finish();
}

/*
 * Memory that runs out in the middle of an operation: the answer is an
 * error only if nothing was changed, and nothing is left behind. For every
 * point at which an allocation can fail (the n-th one of the operation),
 * the operation is made and the file system is looked at.
 */
enum { E_MKNOD, E_MKDIR, E_SYMLINK, E_LINK, E_CREATE, E_NOPS };
static const char *const op_name[E_NOPS] = { "mknod", "mkdir", "symlink",
    "link", "create" };

static void
run_op(int op, uint64_t parent, const char *name, uint64_t target)
{
	struct fuse_file_info fi;

	rq(0, 0);
	switch (op) {
	case E_MKNOD:
		O->mknod(&R, parent, name, S_IFCHR | 0600, makedev(4, 5));
		break;
	case E_MKDIR:
		O->mkdir(&R, parent, name, 0755);
		break;
	case E_SYMLINK:
		O->symlink(&R, "to", parent, name);
		break;
	case E_LINK:
		O->link(&R, target, parent, name);
		break;
	default:
		memset(&fi, 0, sizeof(fi));
		fi.flags = O_CREAT | O_EXCL | O_RDWR;
		O->create(&R, parent, name, 0644, &fi);
		break;
	}
}

static void
test_enomem(void)
{
	struct vibefs_vattr va;
	struct stat st;
	uint64_t d, target, ino;
	unsigned nodes, handles, hits;
	long i;
	int op, fired, nopens;

	start("fdrv-enomem", 300, 0, 0);
	/* The core says in the log what it did not do; here it is the point. */
	vibefs_user_log_level = VIBEFS_LOG_ERR;
	rq(0, 0);
	memset(&st, 0, sizeof(st));
	st.st_mode = 0777;
	O->setattr(&R, ROOT_ID, &st, FUSE_SET_ATTR_MODE, NULL);
	ok_kind(K_ATTR);
	d = t_mkdir(ROOT_ID, "d", 0755);
	target = mkfile(d, "target", 0644);
	for (op = 0; op < E_NOPS; op++) {
		hits = 0;
		for (i = 0; i < 300; i++) {
			nodes = vibefs_ftab_count(VX.vx_ftab);
			handles = VX.vx_nhandles;
			vibefs_user_alloc_fail_after = i;
			run_op(op, d, "new", target);
			fired = vibefs_user_alloc_fail_after == -1;
			vibefs_user_alloc_fail_after = -1;
			once();
			if (R.kind == K_ERR) {
				/* Not changed: nothing is there, nothing held. */
				hits++;
				CHECK(R.err == ENOMEM);
				CHECK(!exists_name(d, "new", NULL));
				CHECK(vibefs_ftab_count(VX.vx_ftab) == nodes);
				CHECK(VX.vx_nhandles == handles);
				CHECK(lookups(target) == 1);
				if (op == E_LINK) {
					CHECK(exists_name(d, "target", &va));
					CHECK(va.va_nlink == 1);
				}
				if (R.err != ENOMEM || exists_name(d, "new", NULL))
					fprintf(stderr, "  (%s, allocation %ld)\n",
					    op_name[op], i);
			} else {
				/* Done: it is there, and counted once. */
				CHECK(R.kind == (op == E_CREATE ? K_CREATE :
				    K_ENTRY));
				CHECK(exists_name(d, "new", NULL));
				ino = R.e.ino;
				nopens = R.kind == K_CREATE;
				CHECK(lookups(ino) == (op == E_LINK ? 2 : 1));
				if (nopens)
					t_release(ino, R.fi.fh);
				rq(0, 0);
				if (op == E_MKDIR)
					O->rmdir(&R, d, "new");
				else
					O->unlink(&R, d, "new");
				err_is(0);
				t_forget(ino, 1);
			}
			if (!fired)
				break;
		}
		/* The injection really hit this operation, and it finished. */
		CHECK(hits > 0 && i < 300);
		if (hits == 0 || i >= 300)
			fprintf(stderr, "  (%s: %u failures, %ld rounds)\n",
			    op_name[op], hits, i);
	}
	/* Reading a directory and a lookup run out of memory without harm. */
	for (i = 0; i < 100; i++) {
		struct dirbuf db;
		uint64_t fh = t_opendir(d);

		vibefs_user_alloc_fail_after = i;
		t_readdir(d, fh, 4096, 0, 1, &db);
		fired = vibefs_user_alloc_fail_after == -1;
		vibefs_user_alloc_fail_after = -1;
		t_closedir(d, fh);
		/* Whatever entries came with a node are counted, no more. */
		{
			unsigned k;

			for (k = 0; k < db.n; k++)
				if (db.eino[k] != 0)
					t_forget(db.eino[k], 1);
		}
		vibefs_user_alloc_fail_after = i;
		rq(0, 0);
		O->lookup(&R, d, "target");
		fired |= vibefs_user_alloc_fail_after == -1;
		vibefs_user_alloc_fail_after = -1;
		once();
		if (R.kind == K_ENTRY && R.e.ino != 0)
			t_forget(R.e.ino, 1);
		else
			CHECK(R.kind == K_ENTRY || R.err == ENOMEM);
		if (!fired)
			break;
	}
	vibefs_user_log_level = VIBEFS_LOG_INFO;
	CHECK(lookups(target) == 1 && lookups(d) == 1);
	finish();
}

/* An answer the kernel does not take (a request that was interrupted). */
static void
test_replyfail(void)
{
	struct fuse_file_info fi;
	struct stat st;
	uint64_t d, f;
	unsigned nodes;

	start("fdrv-replyfail", 300, 0, 0);
	rq(0, 0);
	memset(&st, 0, sizeof(st));
	st.st_mode = 0777;
	O->setattr(&R, ROOT_ID, &st, FUSE_SET_ATTR_MODE, NULL);
	ok_kind(K_ATTR);
	d = t_mkdir(ROOT_ID, "d", 0755);
	f = mkfile(d, "f", 0644);
	t_forget(f, 1);
	nodes = vibefs_ftab_count(VX.vx_ftab);
	CHECK(lookups(f) == 0);

	rq(0, 0);
	R.rc = -EINTR;
	O->lookup(&R, d, "f");
	once();
	CHECK(R.kind == K_ENTRY && lookups(f) == 0);
	CHECK(vibefs_ftab_count(VX.vx_ftab) == nodes);
	rq(0, 0);
	R.rc = -EINTR;
	O->mkdir(&R, d, "sub", 0755);
	once();
	CHECK(R.kind == K_ENTRY && lookups(R.e.ino) == 0);
	CHECK(exists_name(d, "sub", NULL));
	CHECK(vibefs_ftab_count(VX.vx_ftab) == nodes);
	rq(0, 0);
	R.rc = -EINTR;
	O->mknod(&R, d, "nod", S_IFIFO | 0600, 0);
	once();
	CHECK(lookups(R.e.ino) == 0 && vibefs_ftab_count(VX.vx_ftab) == nodes);
	rq(0, 0);
	R.rc = -EINTR;
	O->symlink(&R, "x", d, "sl");
	once();
	CHECK(lookups(R.e.ino) == 0 && vibefs_ftab_count(VX.vx_ftab) == nodes);
	memset(&fi, 0, sizeof(fi));
	fi.flags = O_CREAT | O_EXCL | O_RDWR;
	rq(0, 0);
	R.rc = -EINTR;
	O->create(&R, d, "cr", 0644, &fi);
	once();
	CHECK(R.kind == K_CREATE && lookups(R.e.ino) == 0);
	CHECK(VX.vx_nhandles == 0 && vibefs_ftab_count(VX.vx_ftab) == nodes);
	CHECK(exists_name(d, "cr", NULL));
	memset(&fi, 0, sizeof(fi));
	rq(0, 0);
	R.rc = -EINTR;
	O->opendir(&R, d, &fi);
	once();
	CHECK(VX.vx_nhandles == 0);
	finish();
}

/* A failed fsync and fsyncdir are told to the caller. */
static void
test_sync(void)
{
	struct fuse_file_info fi;
	struct stat st;
	uint64_t f, fh, d, dh;

	start("fdrv-sync", 300, 0, 0);
	rq(0, 0);
	memset(&st, 0, sizeof(st));
	st.st_mode = 0777;
	O->setattr(&R, ROOT_ID, &st, FUSE_SET_ATTR_MODE, NULL);
	ok_kind(K_ATTR);
	d = t_mkdir(ROOT_ID, "d", 0755);
	dh = t_opendir(d);
	f = mkfile_as(0, 0, d, "f", 0644, O_RDWR | O_EXCL, &fh);
	CHECK(t_write(fh, f, "dirty", 5, 0) == 5);
	memset(&fi, 0, sizeof(fi));
	fi.fh = fh;
	/* Healthy: both are fine, and the file system is written. */
	rq(0, 0);
	O->fsync(&R, f, 0, &fi);
	err_is(0);
	/* New changes, then the disk stops taking writes. */
	(void)t_mkdir(d, "more", 0755);
	wdev_set_fail(ti.w[0], 1);
	rq(0, 0);
	O->fsync(&R, f, 0, &fi);
	err_is(EIO);
	{
		struct fuse_file_info di;

		memset(&di, 0, sizeof(di));
		di.fh = dh;
		rq(0, 0);
		O->fsyncdir(&R, d, 0, &di);
		err_is(EIO);
		rq(0, 0);
		O->fsyncdir(&R, d, 1, &di);
		err_is(EIO);
	}
	rq(0, 0);
	O->fsync(&R, f, 1, &fi);
	err_is(EIO);
	/* The file system is read-only now (R30). */
	rq(0, 0);
	O->mkdir(&R, d, "after", 0755);
	err_is(EROFS);
	CHECK(t_write(fh, f, "x", 1, 0) == (size_t)-1 && R.err == EROFS);
	/* The disk is back: the next sync finishes the work. */
	wdev_set_fail(ti.w[0], 0);
	rq(0, 0);
	O->fsync(&R, f, 0, &fi);
	err_is(0);
	t_closedir(d, dh);
	t_release(f, fh);
	finish();
}

/* The pattern of a file, by position. */
#define PBASE	(1ull << 40)

static uint8_t
pat(uint64_t p)
{
	uint64_t x = p * 0x9e3779b97f4a7c15ull;

	x ^= x >> 29;
	x *= 0xbf58476d1ce4e5b9ull;
	return (uint8_t)(x >> 33);
}

static void
fill(uint8_t *buf, uint64_t off, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++)
		buf[i] = pat(off + i);
}

static int
same(const uint8_t *buf, uint64_t off, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++)
		if (buf[i] != pat(off + i))
			return 0;
	return 1;
}


/*
 * A full file system: a write that ends in ENOSPC says how far it got
 * (the short count), then the error, and what was accepted is there, to
 * the last byte.
 */
static void
test_nospace(void)
{
	enum { CH = 1 << 20 };
	struct fuse_file_info fi;
	struct vibefs_vstat vs;
	struct stat st;
	uint8_t *buf;
	uint64_t pad, f, fh, ph, total = 0, pos;
	size_t n, partial = 0;
	int i, enospc = 0;

	start("fdrv-nospc", 64, 0, 0);
	buf = malloc(CH);
	CHECK(buf != NULL);
	if (buf == NULL)
		exit(1);
	rq(0, 0);
	memset(&st, 0, sizeof(st));
	st.st_mode = 0777;
	O->setattr(&R, ROOT_ID, &st, FUSE_SET_ATTR_MODE, NULL);
	ok_kind(K_ATTR);
	/* A file of an odd size, so that the last MiB cannot be whole. */
	pad = mkfile_as(0, 0, ROOT_ID, "pad", 0644, O_RDWR | O_EXCL, &ph);
	fill(buf, 0, 300 * 1024);
	CHECK(t_write(ph, pad, buf, 300 * 1024, 0) == 300 * 1024);
	t_release(pad, ph);
	f = mkfile_as(0, 0, ROOT_ID, "fill", 0644, O_RDWR | O_EXCL, &fh);
	for (i = 0; i < 200; i++) {
		fill(buf, total, CH);
		n = t_write(fh, f, buf, CH, (off_t)total);
		if (n == (size_t)-1) {
			enospc = R.err == ENOSPC;
			break;
		}
		total += n;
		if (n < CH) {
			/* A short write: the one after it is the error. */
			partial = n;
			fill(buf, total, CH);
			n = t_write(fh, f, buf, CH, (off_t)total);
			enospc = n == (size_t)-1 && R.err == ENOSPC;
			break;
		}
	}
	CHECK(enospc && total > 10 * MIB && total < 64 * MIB);
	CHECK(partial > 0 && partial < CH);
	t_getattr(f, &st);
	CHECK((uint64_t)st.st_size == total);
	/* And again: still the error, and nothing is added. */
	fill(buf, total, CH);
	n = t_write(fh, f, buf, CH, (off_t)total);
	CHECK(n == (size_t)-1 && R.err == ENOSPC);
	t_getattr(f, &st);
	CHECK((uint64_t)st.st_size == total);
	vibefs_vfs_statvfs(V, &vs);
	CHECK((uint64_t)vs.vs_bavail * vs.vs_frsize < 2 * MIB);
	rq(0, 0);
	O->statfs(&R, ROOT_ID);
	ok_kind(K_STATFS);
	CHECK(R.sv.f_bavail == vs.vs_bavail);
	/* What was accepted is the data, to the last byte. */
	memset(&fi, 0, sizeof(fi));
	fi.fh = fh;
	for (pos = 0; pos < total; pos += CH) {
		size_t want = total - pos < CH ? (size_t)(total - pos) : CH;

		rq(0, 0);
		O->read(&R, f, CH, (off_t)pos, &fi);
		ok_kind(K_BUF);
		CHECK(R.len == want && same((uint8_t *)R.buf, pos, R.len));
	}
	t_release(f, fh);
	free(buf);
	finish();
}

/*
 * A read that fails half way gives what it has, then the error with the
 * next read. The file is made of three pieces on the disk (another file
 * is written in between), the second of which cannot be read.
 */
static void
test_shortread(void)
{
	enum { CH = 1 << 20, NP = 3 };
	struct fuse_file_info fi;
	struct stat st;
	uint8_t *buf, *img, *other;
	uint64_t f, g, fh, gh, base, got, at[NP] = { 0, 0, 0 };
	FILE *fp;
	int k, found = 0;

	start("fdrv-shortread", 64, 0, 0);
	buf = malloc(CH * NP);
	other = malloc(CH);
	img = malloc(CH);
	CHECK(buf != NULL && img != NULL && other != NULL);
	if (buf == NULL || img == NULL || other == NULL)
		exit(1);
	rq(0, 0);
	memset(&st, 0, sizeof(st));
	st.st_mode = 0777;
	O->setattr(&R, ROOT_ID, &st, FUSE_SET_ATTR_MODE, NULL);
	ok_kind(K_ATTR);
	f = mkfile_as(0, 0, ROOT_ID, "f", 0644, O_RDWR | O_EXCL, &fh);
	g = mkfile_as(0, 0, ROOT_ID, "g", 0644, O_RDWR | O_EXCL, &gh);
	fill(buf, PBASE, CH * NP);
	memset(other, 'g', CH);
	for (k = 0; k < NP; k++) {
		CHECK(t_write(fh, f, buf + (size_t)k * CH, CH,
		    (off_t)k * CH) == CH);
		CHECK(t_write(gh, g, other, CH, (off_t)k * CH) == CH);
	}
	CHECK(vibefs_vfs_sync(V) == 0);
	/* Where the pieces are on the disk: look for the start of each. */
	fp = fopen(ti.path[0], "rb");
	CHECK(fp != NULL);
	if (fp == NULL)
		exit(1);
	for (base = 0; found < NP && fread(img, 1, CH, fp) == CH; base += CH) {
		size_t o;

		for (o = 0; o + 4096 <= CH; o += 4096)
			for (k = 0; k < NP; k++)
				if (at[k] == 0 && memcmp(img + o,
				    buf + (size_t)k * CH, 4096) == 0) {
					at[k] = base + o;
					found++;
				}
	}
	fclose(fp);
	CHECK(found == NP);
	if (found == NP) {
		memset(&fi, 0, sizeof(fi));
		fi.fh = fh;
		/* Only the second piece fails. */
		wdev_set_read_fail(ti.w[0], 1, at[1], at[1] + CH);
		rq(0, 0);
		O->read(&R, f, CH * NP, 0, &fi);
		once();
		/*
		 * What was read before the error is the answer (the caller
		 * has it), and the error comes with the next read.
		 */
		CHECK(R.kind == K_BUF && R.len > 0 && R.len < CH * NP);
		if (R.kind == K_BUF) {
			got = R.len;
			CHECK(memcmp(R.buf, buf, R.len) == 0);
			rq(0, 0);
			O->read(&R, f, CH * NP, (off_t)got, &fi);
			err_is(EIO);
		}
		/* A read that fails at its first byte is the error. */
		rq(0, 0);
		O->read(&R, f, 4096, CH + 4096, &fi);
		err_is(EIO);
		/* The first and the third piece are fine. */
		rq(0, 0);
		O->read(&R, f, CH, 0, &fi);
		ok_kind(K_BUF);
		CHECK(R.len == CH && memcmp(R.buf, buf, CH) == 0);
		rq(0, 0);
		O->read(&R, f, CH, 2 * CH, &fi);
		ok_kind(K_BUF);
		CHECK(R.len == CH && memcmp(R.buf, buf + 2 * CH, CH) == 0);
		wdev_set_read_fail(ti.w[0], 0, 0, 0);
		rq(0, 0);
		O->read(&R, f, CH * NP, 0, &fi);
		ok_kind(K_BUF);
		CHECK(R.len == CH * NP && memcmp(R.buf, buf, CH * NP) == 0);
	}
	t_release(f, fh);
	t_release(g, gh);
	free(buf);
	free(other);
	free(img);
	finish();
}

int
main(void)
{
	test_nodes();
	test_create();
	test_open();
	test_access();
	test_statfs();
	test_readdir();
	test_names();
	test_creds();
	test_enomem();
	test_replyfail();
	test_sync();
	test_nospace();
	test_shortread();
	return TEST_DONE("test_fusedrv");
}
