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
 * The FUSE driver: see vibefs_fuse.h for what it does and for the rules.
 */

#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <sys/types.h>

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "vibefs_fuse.h"
#include "vibefs_ioc.h"

/* The kernel's file types are the ones of the format. */
_Static_assert(S_IFMT == VIBEFS_S_IFMT && S_IFREG == VIBEFS_S_IFREG &&
    S_IFDIR == VIBEFS_S_IFDIR && S_IFLNK == VIBEFS_S_IFLNK &&
    S_IFCHR == VIBEFS_S_IFCHR && S_IFBLK == VIBEFS_S_IFBLK &&
    S_IFIFO == VIBEFS_S_IFIFO && S_IFSOCK == VIBEFS_S_IFSOCK,
    "file types");
_Static_assert(sizeof(gid_t) == sizeof(uint32_t), "gid_t");

#define RQ_GROUPS	64		/* supplementary groups on the stack */
#define LINK_BUF	(VIBEFS_VFS_PATH_MAX + 1)

/* The flags of renameat2 and the values of lseek that glibc hides. */
#define FUSE_RENAME_NOREPLACE	1u
#ifndef SEEK_DATA
#define SEEK_DATA	3
#endif
#ifndef SEEK_HOLE
#define SEEK_HOLE	4
#endif

struct vibefs_fuse_handle {
	struct vibefs_fuse_handle *hd_prev, *hd_next;
	struct vibefs_vfile *hd_file;
	int		hd_cio;	/* aligned overwrites run side by side */
};

/*
 * What a request carries: the credentials of the caller.
 */
struct rq {
	struct vibefs_cred rq_cred;
	gid_t		rq_gbuf[RQ_GROUPS];
	gid_t		*rq_heap;
};

/*
 * The caller of a request. With groups, the supplementary groups are
 * read; without, only uid and gid are right, which is all the data
 * operations need (they only ask whether the caller is the superuser).
 */
static int
rq_init(fuse_req_t req, struct rq *q, int groups)
{
	const struct fuse_ctx *c = fuse_req_ctx(req);
	int n, m;

	q->rq_heap = NULL;
	q->rq_cred.vc_uid = c->uid;
	q->rq_cred.vc_gid = c->gid;
	q->rq_cred.vc_super = c->uid == 0;
	q->rq_cred.vc_groups = NULL;
	q->rq_cred.vc_ngroups = 0;
	if (!groups || c->uid == 0)
		return 0;
	n = fuse_req_getgroups(req, RQ_GROUPS, q->rq_gbuf);
	if (n < 0)
		return EIO;
	if (n <= RQ_GROUPS) {
		q->rq_cred.vc_groups = (const uint32_t *)q->rq_gbuf;
		q->rq_cred.vc_ngroups = (unsigned)n;
		return 0;
	}
	q->rq_heap = malloc((size_t)n * sizeof(gid_t));
	if (q->rq_heap == NULL)
		return ENOMEM;
	m = fuse_req_getgroups(req, n, q->rq_heap);
	if (m < 0 || m > n) {
		/* The list changed under us, or the caller is gone. */
		free(q->rq_heap);
		q->rq_heap = NULL;
		return EIO;
	}
	q->rq_cred.vc_groups = (const uint32_t *)q->rq_heap;
	q->rq_cred.vc_ngroups = (unsigned)m;
	return 0;
}

static void
rq_done(struct rq *q)
{
	free(q->rq_heap);
	q->rq_heap = NULL;
}

static struct vibefs_fuse *
vx_of(fuse_req_t req)
{
	return fuse_req_userdata(req);
}

/* A reference that the operation does not need any more. */
static void
unref(struct vibefs_fuse *vx, struct vibefs_ic *ic)
{
	int e;

	if (ic == NULL)
		return;
	e = vibefs_vfs_put(vx->vx_vfs, ic);
	if (e != 0)
		vibefs_os_log(VIBEFS_LOG_ERR, "fuse: dropping a reference "
		    "failed (errno %d)", e);
}

/*
 * Attributes and entries.
 */

static void
fill_stat(const struct vibefs_vattr *va, struct stat *st)
{
	memset(st, 0, sizeof(*st));
	st->st_ino = (ino_t)va->va_ino;
	st->st_mode = (mode_t)va->va_mode;
	st->st_nlink = (nlink_t)va->va_nlink;
	st->st_uid = (uid_t)va->va_uid;
	st->st_gid = (gid_t)va->va_gid;
	if ((va->va_mode & VIBEFS_S_IFMT) == VIBEFS_S_IFCHR ||
	    (va->va_mode & VIBEFS_S_IFMT) == VIBEFS_S_IFBLK)
		st->st_rdev = makedev(va->va_rdev_major, va->va_rdev_minor);
	st->st_size = va->va_size > (uint64_t)INT64_MAX ? INT64_MAX :
	    (off_t)va->va_size;
	st->st_blksize = (blksize_t)va->va_blksize;
	st->st_blocks = va->va_blocks > (uint64_t)INT64_MAX ? INT64_MAX :
	    (blkcnt_t)va->va_blocks;
	st->st_atim.tv_sec = (time_t)va->va_atime.ts_sec;
	st->st_atim.tv_nsec = (long)va->va_atime.ts_nsec;
	st->st_mtim.tv_sec = (time_t)va->va_mtime.ts_sec;
	st->st_mtim.tv_nsec = (long)va->va_mtime.ts_nsec;
	st->st_ctim.tv_sec = (time_t)va->va_ctime.ts_sec;
	st->st_ctim.tv_nsec = (long)va->va_ctime.ts_nsec;
}

static void
fill_entry(struct vibefs_fuse *vx, uint64_t id, const struct vibefs_vattr *va,
    struct fuse_entry_param *e)
{
	memset(e, 0, sizeof(*e));
	e->ino = id;
	e->generation = va->va_gen;
	e->attr_timeout = vx->vx_attr_timeout;
	e->entry_timeout = vx->vx_entry_timeout;
	fill_stat(va, &e->attr);
}

/*
 * Answers with a file: takes the reference in ic, which becomes a node
 * with one more lookup, given back if the answer cannot be sent. The
 * memory of the node is spare (see vibefs_fnode_reserve) for an operation
 * that has changed the file system, so that the answer cannot be an error
 * for a change that was made; NULL for a lookup.
 */
static void
reply_node(fuse_req_t req, struct vibefs_fuse *vx, struct vibefs_ic *ic,
    struct fnode *spare)
{
	struct fuse_entry_param e;
	struct vibefs_vattr va;
	uint64_t id;
	int error;

	vibefs_vfs_getattr(vx->vx_vfs, ic, &va);
	error = vibefs_ftab_adopt(vx->vx_ftab, ic, spare, &id);
	if (error != 0) {
		fuse_reply_err(req, error);
		return;
	}
	fill_entry(vx, id, &va, &e);
	if (fuse_reply_entry(req, &e) != 0)
		vibefs_ftab_forget(vx->vx_ftab, id, 1);
}

/* The parent of an operation by name; fails the request itself. */
static int
get_dir(fuse_req_t req, struct vibefs_fuse *vx, fuse_ino_t ino,
    struct vibefs_ic **icp)
{
	int error = vibefs_ftab_get(vx->vx_ftab, ino, icp);

	if (error != 0)
		fuse_reply_err(req, error);
	return error;
}

/*
 * Open files.
 */

static unsigned
open_flags(int fl)
{
	unsigned o = 0;

	switch (fl & O_ACCMODE) {
	case O_RDONLY:
		o = VIBEFS_OPEN_READ;
		break;
	case O_WRONLY:
		o = VIBEFS_OPEN_WRITE;
		break;
	default:
		o = VIBEFS_OPEN_READ | VIBEFS_OPEN_WRITE;
		break;
	}
	if ((o & VIBEFS_OPEN_WRITE) && (fl & O_APPEND))
		o |= VIBEFS_OPEN_APPEND;
	return o;
}

static struct vibefs_fuse_handle *
handle_of(const struct fuse_file_info *fi)
{
	return (struct vibefs_fuse_handle *)(uintptr_t)fi->fh;
}

/*
 * Opens ic into h, which was allocated by the caller (so that create can
 * have the memory before it makes the file) and is freed here if the open
 * fails; so is spare, the memory of the open file if the caller reserved
 * it (NULL: the layer allocates it).
 */
static int
handle_cio(struct vibefs_fuse *vx, struct vibefs_ic *ic)
{
	struct vibefs_vattr va;

	vibefs_vfs_getattr(vx->vx_vfs, ic, &va);
	return va.va_cio;
}

/*
 * What the kernel does with its cache for this open. We are the only writer
 * of the file system: the cache stays, but for O_DIRECT. A CIO file also
 * leaves the cache where that lets its writes run side by side (libfuse
 * 3.15 on); elsewhere the kernel writes one at a time either way, and a
 * file past the cache cannot be mapped shared.
 */
static void
open_cache(struct fuse_file_info *fi)
{
#if FUSE_VERSION >= FUSE_MAKE_VERSION(3, 15)
	if (handle_of(fi)->hd_cio) {
		fi->direct_io = 1;
		fi->parallel_direct_writes = 1;
		return;
	}
#endif
	if (fi->flags & O_DIRECT)
		fi->direct_io = 1;
	else
		fi->keep_cache = 1;
}

static int
handle_attach(struct vibefs_fuse *vx, const struct vibefs_cred *cr,
    struct vibefs_ic *ic, unsigned oflags, struct vibefs_fuse_handle *h,
    struct vibefs_vfile *spare, struct fuse_file_info *fi)
{
	int error;

	if (spare != NULL)
		error = vibefs_vfs_open_reserved(vx->vx_vfs, cr, ic, oflags,
		    spare, &h->hd_file);
	else
		error = vibefs_vfs_open(vx->vx_vfs, cr, ic, oflags,
		    &h->hd_file);
	if (error != 0) {
		vibefs_os_free(h, sizeof(*h));
		return error;
	}
	h->hd_cio = !(oflags & VIBEFS_OPEN_APPEND) && handle_cio(vx, ic);
	vibefs_mutex_lock(&vx->vx_hd_lock);
	h->hd_next = vx->vx_handles;
	if (h->hd_next != NULL)
		h->hd_next->hd_prev = h;
	vx->vx_handles = h;
	vx->vx_nhandles++;
	vibefs_mutex_unlock(&vx->vx_hd_lock);
	fi->fh = (uint64_t)(uintptr_t)h;
	return 0;
}

static int
handle_open(struct vibefs_fuse *vx, const struct vibefs_cred *cr,
    struct vibefs_ic *ic, unsigned oflags, struct fuse_file_info *fi)
{
	struct vibefs_fuse_handle *h;

	h = vibefs_os_alloc(sizeof(*h));
	if (h == NULL)
		return ENOMEM;
	return handle_attach(vx, cr, ic, oflags, h, NULL, fi);
}

static int
handle_close(struct vibefs_fuse *vx, struct vibefs_fuse_handle *h)
{
	int error;

	vibefs_mutex_lock(&vx->vx_hd_lock);
	if (h->hd_prev != NULL)
		h->hd_prev->hd_next = h->hd_next;
	else
		vx->vx_handles = h->hd_next;
	if (h->hd_next != NULL)
		h->hd_next->hd_prev = h->hd_prev;
	vx->vx_nhandles--;
	vibefs_mutex_unlock(&vx->vx_hd_lock);
	error = vibefs_vfs_close(vx->vx_vfs, h->hd_file);
	vibefs_os_free(h, sizeof(*h));
	return error;
}

int
vibefs_fuse_init(struct vibefs_fuse *vx, struct vibefs_vfs *v,
    int export_mode, double attr_timeout, double entry_timeout)
{
	int error;

	memset(vx, 0, sizeof(*vx));
	vx->vx_vfs = v;
	vx->vx_export = export_mode;
	vx->vx_attr_timeout = attr_timeout;
	vx->vx_entry_timeout = entry_timeout;
	vibefs_mutex_init(&vx->vx_hd_lock);
	error = vibefs_ftab_create(v, export_mode, &vx->vx_ftab);
	if (error != 0)
		vibefs_mutex_destroy(&vx->vx_hd_lock);
	return error;
}

int
vibefs_fuse_shutdown(struct vibefs_fuse *vx)
{
	int error = 0, e;

	while (vx->vx_handles != NULL) {
		e = handle_close(vx, vx->vx_handles);
		if (e != 0 && error == 0)
			error = e;
	}
	e = vibefs_ftab_destroy(vx->vx_ftab);
	if (e != 0 && error == 0)
		error = e;
	vx->vx_ftab = NULL;
	vibefs_mutex_destroy(&vx->vx_hd_lock);
	return error;
}

/*
 * The operations.
 */

static void
op_init(void *userdata, struct fuse_conn_info *conn)
{
	struct vibefs_fuse *vx = userdata;

	if (vx->vx_export && (conn->capable & FUSE_CAP_EXPORT_SUPPORT))
		conn->want |= FUSE_CAP_EXPORT_SUPPORT;
	if (conn->capable & FUSE_CAP_IOCTL_DIR)
		conn->want |= FUSE_CAP_IOCTL_DIR;
	/* The writer is the kernel only through the caller's write(2). */
	conn->want &= ~(unsigned)FUSE_CAP_WRITEBACK_CACHE;
	if (conn->max_write > (1u << 20) || conn->max_write == 0)
		conn->max_write = 1u << 20;
}

static void
op_lookup(fuse_req_t req, fuse_ino_t parent, const char *name)
{
	struct vibefs_fuse *vx = vx_of(req);
	struct vibefs_ic *dir, *ic = NULL;
	struct fuse_entry_param e;
	struct rq q;
	int error;

	if (get_dir(req, vx, parent, &dir) != 0)
		return;
	error = rq_init(req, &q, 1);
	if (error == 0) {
		error = vibefs_vfs_lookup(vx->vx_vfs, &q.rq_cred, dir, name,
		    strlen(name), &ic);
		rq_done(&q);
	}
	unref(vx, dir);
	if (error == 0)
		reply_node(req, vx, ic, NULL);
	else if (error == ENOENT) {
		/* A miss is an answer the kernel may keep for a while. */
		memset(&e, 0, sizeof(e));
		e.entry_timeout = vx->vx_entry_timeout;
		fuse_reply_entry(req, &e);
	} else
		fuse_reply_err(req, error);
}

static void
op_forget(fuse_req_t req, fuse_ino_t ino, uint64_t nlookup)
{
	struct vibefs_fuse *vx = vx_of(req);

	vibefs_ftab_forget(vx->vx_ftab, ino, nlookup);
	fuse_reply_none(req);
}

static void
op_forget_multi(fuse_req_t req, size_t count, struct fuse_forget_data *forgets)
{
	struct vibefs_fuse *vx = vx_of(req);
	size_t i;

	for (i = 0; i < count; i++)
		vibefs_ftab_forget(vx->vx_ftab, forgets[i].ino,
		    forgets[i].nlookup);
	fuse_reply_none(req);
}

static void
op_getattr(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
	struct vibefs_fuse *vx = vx_of(req);
	struct vibefs_ic *ic;
	struct vibefs_vattr va;
	struct stat st;
	int error;

	(void)fi;
	error = vibefs_ftab_get(vx->vx_ftab, ino, &ic);
	if (error != 0) {
		fuse_reply_err(req, error);
		return;
	}
	vibefs_vfs_getattr(vx->vx_vfs, ic, &va);
	unref(vx, ic);
	fill_stat(&va, &st);
	fuse_reply_attr(req, &st, vx->vx_attr_timeout);
}

static void
op_setattr(fuse_req_t req, fuse_ino_t ino, struct stat *attr, int to_set,
    struct fuse_file_info *fi)
{
	struct vibefs_fuse *vx = vx_of(req);
	struct vibefs_ic *ic;
	struct vibefs_vsetattr sa;
	struct vibefs_vattr va;
	struct stat st;
	struct rq q;
	int error;

	error = vibefs_ftab_get(vx->vx_ftab, ino, &ic);
	if (error != 0) {
		fuse_reply_err(req, error);
		return;
	}
	memset(&sa, 0, sizeof(sa));
	if (to_set & FUSE_SET_ATTR_MODE) {
		sa.sa_mask |= VIBEFS_VA_MODE;
		sa.sa_mode = (uint16_t)(attr->st_mode & 07777);
	}
	if (to_set & FUSE_SET_ATTR_UID) {
		sa.sa_mask |= VIBEFS_VA_UID;
		sa.sa_uid = (uint32_t)attr->st_uid;
	}
	if (to_set & FUSE_SET_ATTR_GID) {
		sa.sa_mask |= VIBEFS_VA_GID;
		sa.sa_gid = (uint32_t)attr->st_gid;
	}
	if (to_set & FUSE_SET_ATTR_SIZE) {
		if (attr->st_size < 0)
			error = EINVAL;
		sa.sa_mask |= VIBEFS_VA_SIZE;
		sa.sa_size = (uint64_t)attr->st_size;
	}
	if (to_set & FUSE_SET_ATTR_ATIME_NOW)
		sa.sa_mask |= VIBEFS_VA_ATIME_NOW;
	else if (to_set & FUSE_SET_ATTR_ATIME) {
		sa.sa_mask |= VIBEFS_VA_ATIME;
		sa.sa_atime.ts_sec = attr->st_atim.tv_sec;
		sa.sa_atime.ts_nsec = (uint32_t)attr->st_atim.tv_nsec;
		if (attr->st_atim.tv_nsec < 0)
			error = EINVAL;
	}
	if (to_set & FUSE_SET_ATTR_MTIME_NOW)
		sa.sa_mask |= VIBEFS_VA_MTIME_NOW;
	else if (to_set & FUSE_SET_ATTR_MTIME) {
		sa.sa_mask |= VIBEFS_VA_MTIME;
		sa.sa_mtime.ts_sec = attr->st_mtim.tv_sec;
		sa.sa_mtime.ts_nsec = (uint32_t)attr->st_mtim.tv_nsec;
		if (attr->st_mtim.tv_nsec < 0)
			error = EINVAL;
	}
	/* The change of the ctime asked for is not one the user can make. */
	if (error == 0)
		error = rq_init(req, &q, 1);
	if (error == 0) {
		if (fi != NULL && handle_of(fi) != NULL)
			error = vibefs_vfs_fsetattr(vx->vx_vfs, &q.rq_cred,
			    handle_of(fi)->hd_file, &sa);
		else
			error = vibefs_vfs_setattr(vx->vx_vfs, &q.rq_cred, ic,
			    &sa);
		rq_done(&q);
	}
	if (error != 0) {
		unref(vx, ic);
		fuse_reply_err(req, error);
		return;
	}
	vibefs_vfs_getattr(vx->vx_vfs, ic, &va);
	unref(vx, ic);
	fill_stat(&va, &st);
	fuse_reply_attr(req, &st, vx->vx_attr_timeout);
}

static void
op_readlink(fuse_req_t req, fuse_ino_t ino)
{
	struct vibefs_fuse *vx = vx_of(req);
	struct vibefs_ic *ic;
	char buf[LINK_BUF];
	size_t len = 0;
	int error;

	error = vibefs_ftab_get(vx->vx_ftab, ino, &ic);
	if (error != 0) {
		fuse_reply_err(req, error);
		return;
	}
	error = vibefs_vfs_readlink(vx->vx_vfs, ic, buf, VIBEFS_VFS_PATH_MAX,
	    &len);
	unref(vx, ic);
	if (error != 0) {
		fuse_reply_err(req, error);
		return;
	}
	buf[len] = '\0';
	fuse_reply_readlink(req, buf);
}

static void
op_mknod(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode,
    dev_t rdev)
{
	struct vibefs_fuse *vx = vx_of(req);
	struct vibefs_ic *dir, *ic = NULL;
	struct fnode *spare;
	struct rq q;
	int error;

	spare = vibefs_fnode_reserve();
	if (spare == NULL) {
		fuse_reply_err(req, ENOMEM);
		return;
	}
	if (get_dir(req, vx, parent, &dir) != 0) {
		vibefs_fnode_release(spare);
		return;
	}
	error = rq_init(req, &q, 1);
	if (error == 0) {
		error = vibefs_vfs_mknod(vx->vx_vfs, &q.rq_cred, dir, name,
		    strlen(name), (uint16_t)(mode & S_IFMT),
		    (uint16_t)(mode & 07777), major(rdev), minor(rdev), &ic);
		rq_done(&q);
	}
	unref(vx, dir);
	if (error != 0) {
		vibefs_fnode_release(spare);
		fuse_reply_err(req, error);
	} else
		reply_node(req, vx, ic, spare);
}

static void
op_mkdir(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode)
{
	struct vibefs_fuse *vx = vx_of(req);
	struct vibefs_ic *dir, *ic = NULL;
	struct fnode *spare;
	struct rq q;
	int error;

	spare = vibefs_fnode_reserve();
	if (spare == NULL) {
		fuse_reply_err(req, ENOMEM);
		return;
	}
	if (get_dir(req, vx, parent, &dir) != 0) {
		vibefs_fnode_release(spare);
		return;
	}
	error = rq_init(req, &q, 1);
	if (error == 0) {
		error = vibefs_vfs_mkdir(vx->vx_vfs, &q.rq_cred, dir, name,
		    strlen(name), (uint16_t)(mode & 07777), &ic);
		rq_done(&q);
	}
	unref(vx, dir);
	if (error != 0) {
		vibefs_fnode_release(spare);
		fuse_reply_err(req, error);
	} else
		reply_node(req, vx, ic, spare);
}

static void
op_unlink(fuse_req_t req, fuse_ino_t parent, const char *name)
{
	struct vibefs_fuse *vx = vx_of(req);
	struct vibefs_ic *dir;
	struct rq q;
	int error;

	if (get_dir(req, vx, parent, &dir) != 0)
		return;
	error = rq_init(req, &q, 1);
	if (error == 0) {
		error = vibefs_vfs_unlink(vx->vx_vfs, &q.rq_cred, dir, name,
		    strlen(name));
		rq_done(&q);
	}
	unref(vx, dir);
	fuse_reply_err(req, error);
}

static void
op_rmdir(fuse_req_t req, fuse_ino_t parent, const char *name)
{
	struct vibefs_fuse *vx = vx_of(req);
	struct vibefs_ic *dir;
	struct rq q;
	int error;

	if (get_dir(req, vx, parent, &dir) != 0)
		return;
	error = rq_init(req, &q, 1);
	if (error == 0) {
		error = vibefs_vfs_rmdir(vx->vx_vfs, &q.rq_cred, dir, name,
		    strlen(name));
		rq_done(&q);
	}
	unref(vx, dir);
	fuse_reply_err(req, error);
}

static void
op_symlink(fuse_req_t req, const char *link, fuse_ino_t parent,
    const char *name)
{
	struct vibefs_fuse *vx = vx_of(req);
	struct vibefs_ic *dir, *ic = NULL;
	struct fnode *spare;
	struct rq q;
	int error;

	spare = vibefs_fnode_reserve();
	if (spare == NULL) {
		fuse_reply_err(req, ENOMEM);
		return;
	}
	if (get_dir(req, vx, parent, &dir) != 0) {
		vibefs_fnode_release(spare);
		return;
	}
	error = rq_init(req, &q, 1);
	if (error == 0) {
		error = vibefs_vfs_symlink(vx->vx_vfs, &q.rq_cred, dir, name,
		    strlen(name), link, strlen(link), &ic);
		rq_done(&q);
	}
	unref(vx, dir);
	if (error != 0) {
		vibefs_fnode_release(spare);
		fuse_reply_err(req, error);
	} else
		reply_node(req, vx, ic, spare);
}

static void
op_rename(fuse_req_t req, fuse_ino_t parent, const char *name,
    fuse_ino_t newparent, const char *newname, unsigned int flags)
{
	struct vibefs_fuse *vx = vx_of(req);
	struct vibefs_ic *odir, *ndir = NULL;
	struct rq q;
	unsigned vf = 0;
	int error;

	/* NOREPLACE yes; EXCHANGE and the rest the layer cannot do. */
	if ((flags & ~FUSE_RENAME_NOREPLACE) != 0) {
		fuse_reply_err(req, EINVAL);
		return;
	}
	if (flags & FUSE_RENAME_NOREPLACE)
		vf |= VIBEFS_RENAME_NOREPLACE;
	if (get_dir(req, vx, parent, &odir) != 0)
		return;
	error = parent == newparent ? 0 :
	    vibefs_ftab_get(vx->vx_ftab, newparent, &ndir);
	if (error != 0) {
		unref(vx, odir);
		fuse_reply_err(req, error);
		return;
	}
	if (parent == newparent)
		ndir = odir;
	error = rq_init(req, &q, 1);
	if (error == 0) {
		error = vibefs_vfs_rename2(vx->vx_vfs, &q.rq_cred, odir, name,
		    strlen(name), ndir, newname, strlen(newname), vf);
		rq_done(&q);
	}
	if (ndir != odir)
		unref(vx, ndir);
	unref(vx, odir);
	fuse_reply_err(req, error);
}

static void
op_link(fuse_req_t req, fuse_ino_t ino, fuse_ino_t newparent,
    const char *newname)
{
	struct vibefs_fuse *vx = vx_of(req);
	struct vibefs_ic *target, *dir;
	struct fnode *spare;
	struct rq q;
	int error;

	spare = vibefs_fnode_reserve();
	if (spare == NULL) {
		fuse_reply_err(req, ENOMEM);
		return;
	}
	error = vibefs_ftab_get(vx->vx_ftab, ino, &target);
	if (error != 0) {
		vibefs_fnode_release(spare);
		fuse_reply_err(req, error);
		return;
	}
	if (get_dir(req, vx, newparent, &dir) != 0) {
		unref(vx, target);
		vibefs_fnode_release(spare);
		return;
	}
	error = rq_init(req, &q, 1);
	if (error == 0) {
		error = vibefs_vfs_link(vx->vx_vfs, &q.rq_cred, dir, newname,
		    strlen(newname), target);
		rq_done(&q);
	}
	unref(vx, dir);
	if (error != 0) {
		unref(vx, target);
		vibefs_fnode_release(spare);
		fuse_reply_err(req, error);
	} else
		reply_node(req, vx, target, spare);
}

static void
op_open(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
	struct vibefs_fuse *vx = vx_of(req);
	struct vibefs_ic *ic;
	struct rq q;
	int error;

	error = vibefs_ftab_get(vx->vx_ftab, ino, &ic);
	if (error != 0) {
		fuse_reply_err(req, error);
		return;
	}
	error = rq_init(req, &q, 1);
	if (error == 0) {
		error = handle_open(vx, &q.rq_cred, ic, open_flags(fi->flags),
		    fi);
		if (error == 0 && (fi->flags & O_TRUNC)) {
			struct vibefs_vsetattr sa;

			/*
			 * The kernel leaves O_TRUNC to us when the file system
			 * says it can (FUSE_CAP_ATOMIC_O_TRUNC, which libfuse
			 * asks for): truncate through the new handle, as the
			 * layer needs no write permission for it then.
			 */
			memset(&sa, 0, sizeof(sa));
			sa.sa_mask = VIBEFS_VA_SIZE;
			error = vibefs_vfs_fsetattr(vx->vx_vfs, &q.rq_cred,
			    handle_of(fi)->hd_file, &sa);
			if (error != 0)
				(void)handle_close(vx, handle_of(fi));
		}
		rq_done(&q);
	}
	unref(vx, ic);
	if (error != 0) {
		fuse_reply_err(req, error);
		return;
	}
	/* We are the only writer of the file system: the cache stays. */
	open_cache(fi);
	if (fuse_reply_open(req, fi) != 0)
		(void)handle_close(vx, handle_of(fi));
}

static void
op_create(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode,
    struct fuse_file_info *fi)
{
	struct vibefs_fuse *vx = vx_of(req);
	struct vibefs_ic *dir, *ic = NULL;
	struct vibefs_vattr va;
	struct fuse_entry_param e;
	struct fnode *spare;
	struct vibefs_fuse_handle *h;
	struct vibefs_vfile *vf;
	struct rq q;
	unsigned of = open_flags(fi->flags);
	uint64_t id;
	int error, existing = 0;

	/*
	 * The memory the answer needs comes first: once the file is made,
	 * running out of it would be an error for a file that exists.
	 */
	spare = vibefs_fnode_reserve();
	h = vibefs_os_alloc(sizeof(*h));
	vf = vibefs_vfs_vfile_reserve();
	if (spare == NULL || h == NULL || vf == NULL) {
		vibefs_fnode_release(spare);
		if (h != NULL)
			vibefs_os_free(h, sizeof(*h));
		vibefs_vfs_vfile_release(vf);
		fuse_reply_err(req, ENOMEM);
		return;
	}
	if (get_dir(req, vx, parent, &dir) != 0) {
		vibefs_fnode_release(spare);
		vibefs_os_free(h, sizeof(*h));
		vibefs_vfs_vfile_release(vf);
		return;
	}
	error = rq_init(req, &q, 1);
	if (error != 0) {
		unref(vx, dir);
		vibefs_fnode_release(spare);
		vibefs_os_free(h, sizeof(*h));
		vibefs_vfs_vfile_release(vf);
		fuse_reply_err(req, error);
		return;
	}
	error = vibefs_vfs_create(vx->vx_vfs, &q.rq_cred, dir, name,
	    strlen(name), (uint16_t)(mode & 07777), &ic);
	if (error == EEXIST && !(fi->flags & O_EXCL)) {
		/*
		 * Somebody made the name between the kernel's lookup and
		 * here: open(O_CREAT) opens what is there.
		 */
		error = vibefs_vfs_lookup(vx->vx_vfs, &q.rq_cred, dir, name,
		    strlen(name), &ic);
		existing = 1;
	}
	unref(vx, dir);
	if (error == 0) {
		vibefs_vfs_getattr(vx->vx_vfs, ic, &va);
		if (existing && (va.va_mode & VIBEFS_S_IFMT) ==
		    VIBEFS_S_IFDIR)
			error = EISDIR;
		else {
			error = handle_attach(vx, &q.rq_cred, ic,
			    existing ? of : of | VIBEFS_OPEN_CREATED, h, vf, fi);
			h = NULL;	/* taken over, freed on a failure */
			vf = NULL;
		}
	}
	if (h != NULL)
		vibefs_os_free(h, sizeof(*h));
	vibefs_vfs_vfile_release(vf);
	if (error == 0 && existing && (fi->flags & O_TRUNC)) {
		struct vibefs_vsetattr sa;

		memset(&sa, 0, sizeof(sa));
		sa.sa_mask = VIBEFS_VA_SIZE;
		error = vibefs_vfs_fsetattr(vx->vx_vfs, &q.rq_cred,
		    handle_of(fi)->hd_file, &sa);
		if (error != 0)
			(void)handle_close(vx, handle_of(fi));
		vibefs_vfs_getattr(vx->vx_vfs, ic, &va);
	}
	rq_done(&q);
	if (error != 0) {
		unref(vx, ic);
		vibefs_fnode_release(spare);
		fuse_reply_err(req, error);
		return;
	}
	error = vibefs_ftab_adopt(vx->vx_ftab, ic, spare, &id);
	if (error != 0) {
		(void)handle_close(vx, handle_of(fi));
		fuse_reply_err(req, error);
		return;
	}
	open_cache(fi);
	fill_entry(vx, id, &va, &e);
	if (fuse_reply_create(req, &e, fi) != 0) {
		(void)handle_close(vx, handle_of(fi));
		vibefs_ftab_forget(vx->vx_ftab, id, 1);
	}
}

static void
op_read(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
    struct fuse_file_info *fi)
{
	struct vibefs_fuse *vx = vx_of(req);
	void *buf;
	size_t got = 0;
	int error;

	(void)ino;
	if (off < 0) {
		fuse_reply_err(req, EINVAL);
		return;
	}
	buf = malloc(size > 0 ? size : 1);
	if (buf == NULL) {
		fuse_reply_err(req, ENOMEM);
		return;
	}
	error = vibefs_vfs_read(vx->vx_vfs, handle_of(fi)->hd_file, off, buf,
	    size, &got);
	/* A short read before an error is a read. */
	if (error != 0 && got == 0)
		fuse_reply_err(req, error);
	else
		fuse_reply_buf(req, buf, got);
	free(buf);
}

static void
op_write(fuse_req_t req, fuse_ino_t ino, const char *buf, size_t size,
    off_t off, struct fuse_file_info *fi)
{
	struct vibefs_fuse *vx = vx_of(req);
	struct rq q;
	size_t done = 0;
	int error;

	(void)ino;
	(void)rq_init(req, &q, 0);
	/* CIO: beside the other writes of the file, when it can. */
	if (handle_of(fi)->hd_cio && off >= 0) {
		error = vibefs_vfs_write_shared(vx->vx_vfs, &q.rq_cred,
		    vibefs_vfs_file_node(handle_of(fi)->hd_file),
		    (uint64_t)off, buf, size);
		if (error == 0) {
			fuse_reply_write(req, size);
			return;
		}
		if (error != EAGAIN) {
			fuse_reply_err(req, error);
			return;
		}
	}
	error = vibefs_vfs_write(vx->vx_vfs, &q.rq_cred,
	    handle_of(fi)->hd_file, off, buf, size, 0, &done);
	if (error != 0 && done == 0)
		fuse_reply_err(req, error);
	else
		fuse_reply_write(req, done);
}

static void
op_flush(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
	(void)ino;
	(void)fi;
	/* Closing a file writes nothing: fsync does (see the header). */
	fuse_reply_err(req, 0);
}

static void
op_release(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
	struct vibefs_fuse *vx = vx_of(req);
	int error;

	(void)ino;
	error = handle_close(vx, handle_of(fi));
	if (error != 0)
		vibefs_os_log(VIBEFS_LOG_ERR, "fuse: closing a file failed "
		    "(errno %d)", error);
	/* The caller has closed it: nothing to tell. */
	fuse_reply_err(req, 0);
}

static void
op_fsync(fuse_req_t req, fuse_ino_t ino, int datasync,
    struct fuse_file_info *fi)
{
	struct vibefs_fuse *vx = vx_of(req);

	(void)ino;
	(void)datasync;
	fuse_reply_err(req, vibefs_vfs_fsync(vx->vx_vfs,
	    handle_of(fi)->hd_file));
}

static void
op_opendir(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
	struct vibefs_fuse *vx = vx_of(req);
	struct vibefs_ic *ic;
	struct rq q;
	int error;

	error = vibefs_ftab_get(vx->vx_ftab, ino, &ic);
	if (error != 0) {
		fuse_reply_err(req, error);
		return;
	}
	error = rq_init(req, &q, 1);
	if (error == 0) {
		error = handle_open(vx, &q.rq_cred, ic, VIBEFS_OPEN_READ, fi);
		rq_done(&q);
	}
	unref(vx, ic);
	if (error != 0) {
		fuse_reply_err(req, error);
		return;
	}
	if (fuse_reply_open(req, fi) != 0)
		(void)handle_close(vx, handle_of(fi));
}

/*
 * readdir and readdirplus: the cookie of the layer is the offset (it is
 * below 2^63), so a directory is read from where the kernel left it, with
 * no state in the handle, and stays right when entries come and go.
 */
struct rd_ent {
	uint64_t	e_cookie;
	uint64_t	e_ino;
	unsigned	e_type;
	unsigned	e_namelen;
	char		e_name[VIBEFS_NAME_MAX + 1];
};

struct rd {
	struct vibefs_fuse *rd_vx;
	fuse_req_t	rd_req;
	const struct vibefs_cred *rd_cred;
	struct vibefs_ic *rd_dir;
	char		*rd_buf;
	size_t		rd_cap, rd_used;
	int		rd_plus;
	/* The lookups counted by the entries of readdirplus. */
	uint64_t	*rd_ids;
	size_t		rd_nids, rd_idcap;
	int		rd_error;
	/*
	 * readdirplus: the entries are only noted while the layer walks the
	 * directory (inside its gate), and looked up afterwards: a lookup
	 * inside the walk would enter the gate again, and wait for a commit
	 * of the journal that waits for the walk.
	 */
	struct rd_ent	*rd_ent;
	size_t		rd_nent, rd_entcap;
};

static int
rd_note(struct rd *r, uint64_t id)
{
	uint64_t *n;
	size_t cap;

	if (r->rd_nids == r->rd_idcap) {
		cap = r->rd_idcap == 0 ? 32 : r->rd_idcap * 2;
		n = realloc(r->rd_ids, cap * sizeof(*n));
		if (n == NULL)
			return ENOMEM;
		r->rd_ids = n;
		r->rd_idcap = cap;
	}
	r->rd_ids[r->rd_nids++] = id;
	return 0;
}


static int
rd_fn(void *arg, const struct vibefs_dirent_info *di)
{
	struct rd *r = arg;
	struct fuse_entry_param e;
	char name[VIBEFS_NAME_MAX + 1];
	struct stat st;
	size_t sz;

	memcpy(name, di->de_name, di->de_namelen);
	name[di->de_namelen] = '\0';
	memset(&st, 0, sizeof(st));
	st.st_ino = (ino_t)di->de_ino;
	/* d_type, in the bits of the file type. */
	st.st_mode = (mode_t)(di->de_type << 12);
	if (!r->rd_plus) {
		sz = fuse_add_direntry(r->rd_req, NULL, 0, name, &st,
		    (off_t)di->de_cookie);
		if (r->rd_used + sz > r->rd_cap)
			return 1;
		r->rd_used += fuse_add_direntry(r->rd_req,
		    r->rd_buf + r->rd_used, r->rd_cap - r->rd_used, name, &st,
		    (off_t)di->de_cookie);
		return 0;
	}
	memset(&e, 0, sizeof(e));
	e.attr = st;
	sz = fuse_add_direntry_plus(r->rd_req, NULL, 0, name, &e,
	    (off_t)di->de_cookie);
	if (r->rd_used + sz > r->rd_cap)
		return 1;
	r->rd_used += sz;
	{
		struct rd_ent *pe;

		if (r->rd_nent == r->rd_entcap) {
			size_t cap = r->rd_entcap == 0 ? 16 : r->rd_entcap * 2;

			pe = realloc(r->rd_ent, cap * sizeof(*pe));
			if (pe == NULL) {
				r->rd_error = ENOMEM;
				return 1;
			}
			r->rd_ent = pe;
			r->rd_entcap = cap;
		}
		pe = &r->rd_ent[r->rd_nent++];
		pe->e_cookie = di->de_cookie;
		pe->e_ino = di->de_ino;
		pe->e_type = di->de_type;
		pe->e_namelen = di->de_namelen;
		memcpy(pe->e_name, name, di->de_namelen + 1);
	}
	return 0;
}

/* The second half of an entry of readdirplus, outside the walk. */
static void
rd_plus_entry(struct rd *r, const struct rd_ent *pe)
{
	struct vibefs_fuse *vx = r->rd_vx;
	struct vibefs_ic *ic = NULL;
	struct vibefs_vattr va;
	struct fuse_entry_param e;
	const char *name = pe->e_name;
	struct stat st;
	uint64_t id;
	int special;

	memset(&st, 0, sizeof(st));
	st.st_ino = (ino_t)pe->e_ino;
	st.st_mode = (mode_t)(pe->e_type << 12);
	memset(&e, 0, sizeof(e));
	e.attr = st;
	/*
	 * Each entry that fits is looked up for the caller (search
	 * permission on the directory included) and counted; one that
	 * cannot be looked up goes with node 0, which the kernel takes as
	 * "no information" and asks about later. "." and ".." are no
	 * lookups.
	 */
	special = (pe->e_namelen == 1 && name[0] == '.') ||
	    (pe->e_namelen == 2 && name[0] == '.' && name[1] == '.');
	if (!special && vibefs_vfs_lookup(vx->vx_vfs, r->rd_cred, r->rd_dir,
	    name, pe->e_namelen, &ic) == 0) {
		vibefs_vfs_getattr(vx->vx_vfs, ic, &va);
		if (vibefs_ftab_adopt(vx->vx_ftab, ic, NULL, &id) == 0) {
			if (rd_note(r, id) != 0)
				vibefs_ftab_forget(vx->vx_ftab, id, 1);
			else
				fill_entry(vx, id, &va, &e);
		}
	}
	r->rd_used += fuse_add_direntry_plus(r->rd_req, r->rd_buf + r->rd_used,
	    r->rd_cap - r->rd_used, name, &e, (off_t)pe->e_cookie);
}

static void
do_readdir(fuse_req_t req, size_t size, off_t off, struct fuse_file_info *fi,
    int plus)
{
	struct vibefs_fuse *vx = vx_of(req);
	struct rd r;
	struct rq q;
	size_t i;
	int error, eof = 0;

	if (off < 0) {
		fuse_reply_err(req, EINVAL);
		return;
	}
	error = rq_init(req, &q, 1);
	if (error != 0) {
		fuse_reply_err(req, error);
		return;
	}
	memset(&r, 0, sizeof(r));
	r.rd_buf = malloc(size > 0 ? size : 1);
	if (r.rd_buf == NULL) {
		rq_done(&q);
		fuse_reply_err(req, ENOMEM);
		return;
	}
	r.rd_vx = vx;
	r.rd_req = req;
	r.rd_cred = &q.rq_cred;
	r.rd_dir = vibefs_vfs_file_node(handle_of(fi)->hd_file);
	r.rd_cap = size;
	r.rd_plus = plus;
	error = vibefs_vfs_readdir(vx->vx_vfs, &q.rq_cred, r.rd_dir,
	    (uint64_t)off, rd_fn, &r, &eof);
	if (plus) {
		r.rd_used = 0;
		for (i = 0; i < r.rd_nent; i++)
			rd_plus_entry(&r, &r.rd_ent[i]);
		if (error == 0 && r.rd_error != 0)
			error = r.rd_error;
	}
	rq_done(&q);
	/* The first entry did not fit: asking again would loop for ever. */
	if (r.rd_used == 0 && error == 0 && !eof)
		error = EINVAL;
	if (r.rd_used == 0 && error != 0)
		fuse_reply_err(req, error);
	else if (fuse_reply_buf(req, r.rd_buf, r.rd_used) != 0)
		for (i = 0; i < r.rd_nids; i++)
			vibefs_ftab_forget(vx->vx_ftab, r.rd_ids[i], 1);
	free(r.rd_ent);
	free(r.rd_ids);
	free(r.rd_buf);
}

static void
op_readdir(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
    struct fuse_file_info *fi)
{
	(void)ino;
	do_readdir(req, size, off, fi, 0);
}

static void
op_readdirplus(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
    struct fuse_file_info *fi)
{
	(void)ino;
	do_readdir(req, size, off, fi, 1);
}

static void
op_releasedir(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
	op_release(req, ino, fi);
}

static void
op_fsyncdir(fuse_req_t req, fuse_ino_t ino, int datasync,
    struct fuse_file_info *fi)
{
	op_fsync(req, ino, datasync, fi);
}

static void
op_statfs(fuse_req_t req, fuse_ino_t ino)
{
	struct vibefs_fuse *vx = vx_of(req);
	struct vibefs_vstat vs;
	struct statvfs sv;

	(void)ino;
	vibefs_vfs_statvfs(vx->vx_vfs, &vs);
	memset(&sv, 0, sizeof(sv));
	sv.f_bsize = vs.vs_bsize;
	sv.f_frsize = vs.vs_frsize;
	sv.f_blocks = vs.vs_blocks;
	sv.f_bfree = vs.vs_bfree;
	sv.f_bavail = vs.vs_bavail;
	sv.f_files = vs.vs_files;
	sv.f_ffree = vs.vs_ffree;
	sv.f_favail = vs.vs_favail;
	sv.f_fsid = vs.vs_fsid;
	sv.f_flag = (vs.vs_flag & VIBEFS_VS_RDONLY) ? ST_RDONLY : 0;
	sv.f_namemax = vs.vs_namemax;
	fuse_reply_statfs(req, &sv);
}

static void
op_access(fuse_req_t req, fuse_ino_t ino, int mask)
{
	struct vibefs_fuse *vx = vx_of(req);
	struct vibefs_ic *ic;
	struct rq q;
	int error;

	error = vibefs_ftab_get(vx->vx_ftab, ino, &ic);
	if (error != 0) {
		fuse_reply_err(req, error);
		return;
	}
	error = rq_init(req, &q, 1);
	if (error == 0) {
		/* R_OK, W_OK and X_OK are the bits of VIBEFS_ACC_*. */
		error = vibefs_vfs_access(vx->vx_vfs, &q.rq_cred, ic,
		    (unsigned)mask);
		rq_done(&q);
	}
	unref(vx, ic);
	fuse_reply_err(req, error);
}

static void
op_fallocate(fuse_req_t req, fuse_ino_t ino, int mode, off_t offset,
    off_t length, struct fuse_file_info *fi)
{
	struct vibefs_fuse *vx = vx_of(req);
	struct rq q;

	(void)ino;
	/*
	 * Mode 0, FALLOC_FL_KEEP_SIZE (1) and PUNCH_HOLE (2, which the
	 * kernel only sends with KEEP_SIZE); no zeroing or collapsing.
	 */
	if ((mode & ~3) != 0) {
		fuse_reply_err(req, EOPNOTSUPP);
		return;
	}
	(void)rq_init(req, &q, 0);
	fuse_reply_err(req, vibefs_vfs_fallocate(vx->vx_vfs, &q.rq_cred,
	    handle_of(fi)->hd_file, offset, length,
	    ((mode & 1) ? VIBEFS_FALLOC_KEEP_SIZE : 0) |
	    ((mode & 2) ? VIBEFS_FALLOC_PUNCH_HOLE : 0)));
}

static void
op_lseek(fuse_req_t req, fuse_ino_t ino, off_t off, int whence,
    struct fuse_file_info *fi)
{
	struct vibefs_fuse *vx = vx_of(req);
	int64_t res = 0;
	int error;

	(void)ino;
	if (whence == SEEK_SET && off >= 0) {
		fuse_reply_lseek(req, off);
		return;
	}
	if (whence != SEEK_DATA && whence != SEEK_HOLE) {
		fuse_reply_err(req, EINVAL);
		return;
	}
	error = vibefs_vfs_seek(vx->vx_vfs, handle_of(fi)->hd_file, off,
	    whence == SEEK_DATA ? VIBEFS_SEEK_DATA : VIBEFS_SEEK_HOLE, &res);
	if (error != 0)
		fuse_reply_err(req, error);
	else
		fuse_reply_lseek(req, (off_t)res);
}

/*
 * The CIO flag (vibefs_ioc.h), on a file or a directory: the inode is
 * what counts, so the handle is not used.
 */
static void
op_ioctl(fuse_req_t req, fuse_ino_t ino, unsigned int cmd, void *arg,
    struct fuse_file_info *fi, unsigned flags, const void *in_buf,
    size_t in_bufsz, size_t out_bufsz)
{
	struct vibefs_fuse *vx = vx_of(req);
	struct vibefs_vattr va;
	struct vibefs_ic *ic;
	struct rq q;
	int error, on = 0;

	(void)arg;
	(void)fi;
	(void)flags;
	if (!(cmd == VIBEFSIOC_GCIO && out_bufsz >= sizeof(on)) &&
	    !(cmd == (unsigned)VIBEFSIOC_SCIO && in_bufsz >= sizeof(on))) {
		fuse_reply_err(req, ENOTTY);
		return;
	}
	error = vibefs_ftab_get(vx->vx_ftab, ino, &ic);
	if (error != 0) {
		fuse_reply_err(req, error);
		return;
	}
	if (cmd == VIBEFSIOC_GCIO) {
		vibefs_vfs_getattr(vx->vx_vfs, ic, &va);
		on = va.va_cio;
	} else {
		memcpy(&on, in_buf, sizeof(on));
		error = rq_init(req, &q, 1);
		if (error == 0) {
			error = vibefs_vfs_set_cio(vx->vx_vfs, &q.rq_cred, ic,
			    on != 0);
			rq_done(&q);
		}
	}
	unref(vx, ic);
	if (error != 0)
		fuse_reply_err(req, error);
	else if (cmd == VIBEFSIOC_GCIO)
		fuse_reply_ioctl(req, 0, &on, sizeof(on));
	else
		fuse_reply_ioctl(req, 0, NULL, 0);
}

static const struct fuse_lowlevel_ops vibefs_ops = {
	.init		= op_init,
	.lookup		= op_lookup,
	.forget		= op_forget,
	.getattr	= op_getattr,
	.setattr	= op_setattr,
	.readlink	= op_readlink,
	.mknod		= op_mknod,
	.mkdir		= op_mkdir,
	.unlink		= op_unlink,
	.rmdir		= op_rmdir,
	.symlink	= op_symlink,
	.rename		= op_rename,
	.link		= op_link,
	.open		= op_open,
	.read		= op_read,
	.write		= op_write,
	.flush		= op_flush,
	.release	= op_release,
	.fsync		= op_fsync,
	.opendir	= op_opendir,
	.readdir	= op_readdir,
	.releasedir	= op_releasedir,
	.fsyncdir	= op_fsyncdir,
	.statfs		= op_statfs,
	.access		= op_access,
	.create		= op_create,
	.forget_multi	= op_forget_multi,
	.fallocate	= op_fallocate,
	.readdirplus	= op_readdirplus,
	.lseek		= op_lseek,
	.ioctl		= op_ioctl,
};

const struct fuse_lowlevel_ops *
vibefs_fuse_ops(void)
{
	return &vibefs_ops;
}
