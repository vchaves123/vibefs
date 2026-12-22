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
 * The vnode operations of Vibe FS on NetBSD, over core/vibefs_vfs.h. The
 * core does the permission checks, the names, the attributes and the data;
 * this file carries the VFS conventions (locking and references of vnodes,
 * the name cache, the page cache) in and out.
 *
 * Data. Writes (VOP_WRITE) are direct: they go through the core, in chunks,
 * and drop the pages of their range from the page cache (before and after,
 * see vibefs_pages_flush). Reads (VOP_READ) go through the page cache with
 * ubc_uiomove: the missing pages of a request are read from the core first,
 * a run at a time (vibefs_pages_ahead), so a file read twice comes from
 * memory the second time and the disk sees large requests. VOP_GETPAGES
 * reads through the core too (mmap, exec and the faults of ubc_uiomove);
 * VOP_PUTPAGES, through genfs, writes through vibefs_gop_write. A full UBC
 * write path (extent map, bmap, strategy) is not done.
 *
 * The core wants an open file for every read and write. A vnode makes one
 * for reading and one for writing when it first needs them, with the
 * privileges of the superuser: who may read and write was decided by
 * VOP_ACCESS, as for every other file system, and the core checks the flags
 * (immutable, append-only) and the read-only state on every write anyway.
 */

#include <sys/cdefs.h>

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/types.h>
#include <sys/buf.h>
#include <sys/dirent.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/kauth.h>
#include <sys/kmem.h>
#include <sys/lockf.h>
#include <sys/malloc.h>
#include <sys/mount.h>
#include <sys/namei.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/unistd.h>
#include <sys/vnode.h>
#include <sys/atomic.h>

#include <miscfs/fifofs/fifo.h>
#include <miscfs/genfs/genfs.h>
#include <miscfs/genfs/genfs_node.h>
#include <miscfs/specfs/specdev.h>

#include <uvm/uvm.h>
#include <uvm/uvm_extern.h>
#include <uvm/uvm_object.h>
#include <uvm/uvm_page.h>
#include <uvm/uvm_pager.h>

#include "vibefs_nb.h"

/* The most a read or a write moves through the core in one call. */
#define VIBEFS_NB_CHUNK		(1024 * 1024)

#define NMOUNT(vp)	VFSTOVIBEFS((vp)->v_mount)
#define NVFS(vp)	(NMOUNT(vp)->nm_vfs)

/*
 * Who is calling, for the core. The superuser is euid 0; the credentials of
 * the file system itself (NOCRED, FSCRED) are the superuser too.
 */
void
vibefs_nb_cred(kauth_cred_t cred, struct vibefs_nbcred *nc)
{
	struct vibefs_cred *c = &nc->nc_cred;
	unsigned i, n;

	memset(nc, 0, sizeof(*nc));
	c->vc_groups = nc->nc_groups;
	if (cred == NOCRED || cred == FSCRED) {
		c->vc_super = 1;
		return;
	}
	c->vc_uid = kauth_cred_geteuid(cred);
	c->vc_gid = kauth_cred_getegid(cred);
	c->vc_super = c->vc_uid == 0;
	n = kauth_cred_ngroups(cred);
	if (n > VIBEFS_NB_MAXGROUPS)
		n = VIBEFS_NB_MAXGROUPS;
	for (i = 0; i < n; i++)
		nc->nc_groups[i] = kauth_cred_group(cred, i);
	c->vc_ngroups = n;
}

static struct vibefs_cred *
super_cred(struct vibefs_nbcred *nc)
{
	vibefs_nb_cred(NOCRED, nc);
	return &nc->nc_cred;
}

/*
 * The lock of names of the mount (see vibefs_nb.h): shared for what makes,
 * removes or looks a name up, exclusive for a rename.
 */
static void
vibefs_names_enter(struct vnode *vp)
{
	rw_enter(&NMOUNT(vp)->nm_namelock, RW_READER);
}

/*
 * The lock of names for what changes one: a thaw is waited for without it,
 * so that looking names up goes on in a frozen file system.  A freeze takes
 * the lock exclusive to start, so none starts under a holder.
 */
static void
vibefs_names_change(struct vnode *vp, krw_t how)
{
	struct vibefs_nbmount *nm = NMOUNT(vp);
	struct vibefs_mount *m = vibefs_vfs_mount_of(nm->nm_vfs);

	for (;;) {
		rw_enter(&nm->nm_namelock, how);
		if (!vibefs_mount_frozen(m))
			return;
		rw_exit(&nm->nm_namelock);
		vibefs_mount_thaw_wait(m);
	}
}

static void
vibefs_names_exit(struct vnode *vp)
{
	rw_exit(&NMOUNT(vp)->nm_namelock);
}

/*
 * Open files of a vnode (see the top of the file). A file is closed only
 * at reclaim (one that a change of flags replaces is kept on vn_old until
 * then), so it is safe to use after the lock is dropped, also by the page
 * writer, which holds no lock of the vnode: the vnode is referenced by the
 * caller, and so cannot be reclaimed.
 */
static int
vibefs_nb_getfile(struct vnode *vp, int write, struct vibefs_vfile **fp)
{
	struct vibefs_node *vn = VTOVN(vp);
	struct vibefs_vfile **slot = write ? &vn->vn_wf : &vn->vn_rf;
	struct vibefs_nbcred nc;
	struct vibefs_vattr a;
	unsigned oflags;
	int error = 0;

	mutex_enter(&vn->vn_iolock);
	if (*slot == NULL) {
		if (write) {
			oflags = VIBEFS_OPEN_WRITE;
			vibefs_vfs_getattr(NVFS(vp), vn->vn_ic, &a);
			if (a.va_flags & (VIBEFS_UF_APPEND | VIBEFS_SF_APPEND))
				oflags |= VIBEFS_OPEN_APPEND;
		} else
			oflags = VIBEFS_OPEN_READ;
		error = vibefs_vfs_open(NVFS(vp), super_cred(&nc), vn->vn_ic,
		    oflags, slot);
	}
	*fp = *slot;
	mutex_exit(&vn->vn_iolock);
	return error;
}

/*
 * Forgets the file for writing (the flags of the file changed): the next
 * write opens another. The old one may be in use by the page writer, so it
 * is not closed here but at reclaim.
 */
static void
vibefs_nb_dropwf(struct vnode *vp)
{
	struct vibefs_node *vn = VTOVN(vp);
	struct vibefs_nbold *o;

	o = kmem_alloc(sizeof(*o), KM_SLEEP);
	mutex_enter(&vn->vn_iolock);
	if (vn->vn_wf == NULL) {
		mutex_exit(&vn->vn_iolock);
		kmem_free(o, sizeof(*o));
		return;
	}
	o->no_f = vn->vn_wf;
	o->no_next = vn->vn_old;
	vn->vn_old = o;
	vn->vn_wf = NULL;
	mutex_exit(&vn->vn_iolock);
}

/* The largest offset of a file: 2^63 - 1, as the core. */
#define VIBEFS_NB_OFFMAX	((off_t)INT64_MAX)

/*
 * The end of [lo, lo + len), rounded up to a page, as VOP_PUTPAGES wants
 * it; 0, which is "to the end of the file", if the sum or the rounding
 * would pass the largest offset (the arithmetic of offsets is signed).
 */
static off_t
vibefs_pages_end(off_t lo, off_t len)
{
	if (lo < 0 || len < 0 || lo > VIBEFS_NB_OFFMAX - len ||
	    lo + len > VIBEFS_NB_OFFMAX - (off_t)PAGE_SIZE)
		return 0;
	return round_page(lo + len);
}

/*
 * Writes back (and, with PGO_FREE, drops) the pages of a regular file in
 * [lo, lo + len); a len of 0 is the whole file. Waits for the I/O.
 * With VIBEFS_PGO_NOCLEAN the pages are dropped without being written;
 * otherwise they are written back first.
 */
#define VIBEFS_PGO_NOCLEAN	0x40000000

static int
vibefs_pages_flush(struct vnode *vp, off_t lo, off_t len, int flags)
{
	struct uvm_object *uobj = &vp->v_uobj;
	off_t hi;

	rw_enter(uobj->vmobjlock, RW_WRITER);
	if (uobj->uo_npages == 0) {
		rw_exit(uobj->vmobjlock);
		return 0;
	}
	if (flags & VIBEFS_PGO_NOCLEAN)
		flags &= ~VIBEFS_PGO_NOCLEAN;
	else
		flags |= PGO_CLEANIT | PGO_SYNCIO;
	if (len == 0) {
		hi = 0;
		if (lo == 0)
			flags |= PGO_ALLPAGES;
	} else
		hi = vibefs_pages_end(lo, len);
	/* VOP_PUTPAGES drops the lock. */
	return VOP_PUTPAGES(vp, trunc_page(lo), hi, flags);
}

/* Raw data transfers through the core, a chunk at a time. */
static int
vibefs_nb_corewrite(struct vnode *vp, struct vibefs_cred *cr, off_t off,
    const void *buf, size_t len, unsigned ioflags, size_t *donep)
{
	struct vibefs_vfile *f;
	const uint8_t *p = buf;
	size_t n, done;
	int error;

	*donep = 0;
	error = vibefs_nb_getfile(vp, 1, &f);
	if (error != 0)
		return error;
	while (len > 0) {
		n = len < VIBEFS_NB_CHUNK ? len : VIBEFS_NB_CHUNK;
		done = 0;
		error = vibefs_vfs_write(NVFS(vp), cr, f, (int64_t)off, p, n,
		    ioflags, &done);
		*donep += done;
		/*
		 * The core takes a short write for success when it moved some
		 * bytes (the error shows on the next call): ask again for the
		 * rest, which says why it stopped (ENOSPC on a full disk).
		 */
		if (error != 0 || done == 0)
			break;
		p += done;
		off += (off_t)done;
		len -= done;
	}
	return error;
}

static int
vibefs_nb_coreread(struct vnode *vp, off_t off, void *buf, size_t len,
    size_t *donep)
{
	struct vibefs_vfile *f;
	uint8_t *p = buf;
	size_t n, done;
	int error;

	*donep = 0;
	error = vibefs_nb_getfile(vp, 0, &f);
	if (error != 0)
		return error;
	while (len > 0) {
		n = len < VIBEFS_NB_CHUNK ? len : VIBEFS_NB_CHUNK;
		done = 0;
		error = vibefs_vfs_read(NVFS(vp), f, (int64_t)off, p, n,
		    &done);
		*donep += done;
		if (error != 0 || done < n)
			break;
		p += n;
		off += (off_t)n;
		len -= n;
	}
	return error;
}


/*
 * Page cache reads. The new (fake) pages of pgs[0..n) are filled from the
 * core, one contiguous run at a time (one core read per run, so the disk
 * gets large requests). NULL entries and pages that are already valid are
 * not read. The pages are busy; the object lock is NOT held. Zeros past
 * the end of the file.
 */
static int
vibefs_pages_fillruns(struct vnode *vp, struct vm_page **pgs, int n,
    off_t off0)
{
	int a = 0, b, error = 0;

#define VIBEFS_PG_NEW(p) ((p) != NULL && (p) != PGO_DONTCARE && \
	    ((p)->flags & PG_FAKE) != 0)
	while (a < n && error == 0) {
		vaddr_t kva;
		size_t len, done;

		if (!VIBEFS_PG_NEW(pgs[a])) {
			a++;
			continue;
		}
		for (b = a + 1; b < n && VIBEFS_PG_NEW(pgs[b]); b++)
			;
		len = (size_t)(b - a) << PAGE_SHIFT;
		kva = uvm_pagermapin(&pgs[a], b - a,
		    UVMPAGER_MAPIN_READ | UVMPAGER_MAPIN_WAITOK);
		done = 0;
		error = vibefs_nb_coreread(vp, off0 + ((off_t)a << PAGE_SHIFT),
		    (void *)kva, len, &done);
		if (error == 0 && done < len)
			memset((char *)kva + done, 0, len - done);
		uvm_pagermapout(kva, b - a);
		a = b;
	}
#undef VIBEFS_PG_NEW
	return error;
}

/*
 * What a read left in the pages: the new ones are valid and clean (a page
 * that a read brought in must not be written back: that would change the
 * file's times), or released on an error. The object lock is held. The
 * pages stay busy.
 */
static void
vibefs_pages_done(struct vm_page **pgs, int n, int error, bool memwrite)
{
	int i;

	for (i = 0; i < n; i++) {
		struct vm_page *pg = pgs[i];

		if (pg == NULL || pg == PGO_DONTCARE)
			continue;
		if (error != 0 && (pg->flags & PG_FAKE) != 0) {
			pg->flags |= PG_RELEASED;
			continue;
		}
		pg->flags &= ~PG_FAKE;
		/* Only a write fault starts to track dirtiness. */
		if (memwrite && uvm_pagegetdirty(pg) == UVM_PAGE_STATUS_CLEAN)
			uvm_pagemarkdirty(pg, UVM_PAGE_STATUS_UNKNOWN);
		uvm_pagelock(pg);
		uvm_pageactivate(pg);
		uvm_pageunlock(pg);
	}
}

/*
 * Brings the missing pages of [start, end) (page aligned, inside the file)
 * into the page cache, in one core read per run, before a read(2) copies
 * from them. Only a try: a page that cannot be had without waiting, or a
 * failed read, is left to the fault that the copy makes, which reads it
 * and reports the error.
 */
#define VIBEFS_NB_AHEADMAX	256	/* pages: 1 MiB */

static void
vibefs_pages_ahead(struct vnode *vp, off_t start, off_t end)
{
	struct uvm_object *uobj = &vp->v_uobj;
	struct vm_page **pgs;
	unsigned int n;
	size_t sz;
	int error;

	if (end <= start)
		return;
	if ((end - start) > ((off_t)VIBEFS_NB_AHEADMAX << PAGE_SHIFT))
		end = start + ((off_t)VIBEFS_NB_AHEADMAX << PAGE_SHIFT);
	n = (unsigned int)((end - start) >> PAGE_SHIFT);
	sz = n * sizeof(*pgs);
	pgs = kmem_zalloc(sz, KM_SLEEP);
	rw_enter(uobj->vmobjlock, RW_WRITER);
	if (uvn_findpages(uobj, start, &n, pgs, NULL,
	    UFP_NOWAIT | UFP_NOCACHE) == 0) {
		rw_exit(uobj->vmobjlock);
		kmem_free(pgs, sz);
		return;
	}
	rw_exit(uobj->vmobjlock);
	error = vibefs_pages_fillruns(vp, pgs, (int)n, start);
	rw_enter(uobj->vmobjlock, RW_WRITER);
	vibefs_pages_done(pgs, (int)n, error, false);
	uvm_page_unbusy(pgs, (int)n);
	rw_exit(uobj->vmobjlock);
	kmem_free(pgs, sz);
}

/*
 * The file is about to grow: the part of its last page past the end must
 * read as zeros afterwards, and a mapping may have stored something there
 * (no fault, it is inside the page). Only a page that is in memory matters.
 */
static void
vibefs_pages_zerotail(struct vnode *vp)
{
	struct uvm_object *uobj = &vp->v_uobj;
	off_t size = vp->v_size;
	bool there;

	if (size <= 0 || (size & PAGE_MASK) == 0)
		return;
	rw_enter(uobj->vmobjlock, RW_READER);
	there = uvm_pagelookup(uobj, trunc_page(size)) != NULL;
	rw_exit(uobj->vmobjlock);
	if (there)
		ubc_zerorange(uobj, size, round_page(size) - size,
		    UBC_VNODE_FLAGS(vp));
}
/*
 * Names. The name cache is used as every other file system does; the
 * inode of a name that the core found becomes a vnode through the vnode
 * cache.
 */
static int
vibefs_lookup(void *v)
{
	struct vop_lookup_v2_args /* {
		struct vnode *a_dvp;
		struct vnode **a_vpp;
		struct componentname *a_cnp;
	} */ *ap = v;
	struct vnode *dvp = ap->a_dvp, **vpp = ap->a_vpp;
	struct componentname *cnp = ap->a_cnp;
	const bool lastcn = (cnp->cn_flags & ISLASTCN) != 0;
	struct vibefs_nbcred nc;
	struct vibefs_ic *ic;
	int cachefound, iswhiteout, error;

	*vpp = NULL;
	if (dvp->v_type != VDIR)
		return ENOTDIR;

	error = VOP_ACCESS(dvp, VEXEC, cnp->cn_cred);
	if (error != 0)
		return error;
	if (lastcn && (dvp->v_mount->mnt_flag & MNT_RDONLY) != 0 &&
	    (cnp->cn_nameiop == DELETE || cnp->cn_nameiop == RENAME))
		return EROFS;

	cachefound = cache_lookup(dvp, cnp->cn_nameptr, cnp->cn_namelen,
	    cnp->cn_nameiop, cnp->cn_flags, &iswhiteout, vpp);
	if (cachefound && *vpp == NULLVP)
		return ENOENT;
	if (cachefound)
		return 0;

	if (cnp->cn_namelen == 1 && cnp->cn_nameptr[0] == '.') {
		if (lastcn && cnp->cn_nameiop == RENAME)
			return EISDIR;
		vref(dvp);
		*vpp = dvp;
		return 0;
	}
	if ((cnp->cn_flags & ISDOTDOT) && lastcn &&
	    cnp->cn_nameiop == RENAME)
		return EINVAL;

	vibefs_nb_cred(cnp->cn_cred, &nc);
	/*
	 * The name cache is entered under the lock of names: a rename that
	 * moves the name purges the cache under it, so what is entered here
	 * is never a name that has just been moved.
	 */
	vibefs_names_enter(dvp);
	error = vibefs_vfs_lookup(NVFS(dvp), &nc.nc_cred, VTOVN(dvp)->vn_ic,
	    cnp->cn_nameptr, cnp->cn_namelen, &ic);
	if (error == ENOENT) {
		/* A name that is not there is valid for what makes it. */
		if (lastcn && (cnp->cn_nameiop == CREATE ||
		    cnp->cn_nameiop == RENAME)) {
			vibefs_names_exit(dvp);
			error = VOP_ACCESS(dvp, VWRITE, cnp->cn_cred);
			if (error != 0)
				return error;
			return EJUSTRETURN;
		}
		cache_enter(dvp, NULL, cnp->cn_nameptr, cnp->cn_namelen,
		    cnp->cn_flags);
		vibefs_names_exit(dvp);
		return ENOENT;
	}
	if (error != 0) {
		vibefs_names_exit(dvp);
		return error;
	}
	error = vibefs_nb_fromic(dvp->v_mount, ic, vpp);
	if (error != 0) {
		vibefs_names_exit(dvp);
		return error;
	}
	if (cnp->cn_nameiop != CREATE &&
	    (lastcn || (*vpp)->v_type == VDIR || (*vpp)->v_type == VLNK))
		cache_enter(dvp, *vpp, cnp->cn_nameptr, cnp->cn_namelen,
		    cnp->cn_flags);
	vibefs_names_exit(dvp);
	if (!lastcn && (*vpp)->v_type != VDIR && (*vpp)->v_type != VLNK) {
		vrele(*vpp);
		*vpp = NULL;
		return ENOTDIR;
	}
	return 0;
}

/* The vnode of a file just made, in the name cache. */
static void
vibefs_made(struct vnode *dvp, struct vnode *vp, struct componentname *cnp)
{
	cache_enter(dvp, vp, cnp->cn_nameptr, cnp->cn_namelen, cnp->cn_flags);
}

/*
 * The name just made, taken out again: the core made it, but the vnode
 * could not be made (no memory, or the node is unreadable), and the
 * operation must not be left half done (the caller is told it failed, so
 * the name must not exist). It runs under the lock of names, with the
 * directory locked by the VFS, as the operation that made the name, and as
 * the superuser, as nothing but the owner of the new file is asked: the
 * name is the one just made and no other can be there. A failure here (an
 * append-only directory refuses removal) leaves the name; that is said.
 */
static void
vibefs_unmake(struct vnode *dvp, struct componentname *cnp, int isdir)
{
	struct vibefs_nbcred nc;
	int error;

	vibefs_nb_cred(NOCRED, &nc);
	if (isdir)
		error = vibefs_vfs_rmdir(NVFS(dvp), &nc.nc_cred,
		    VTOVN(dvp)->vn_ic, cnp->cn_nameptr, cnp->cn_namelen);
	else
		error = vibefs_vfs_unlink(NVFS(dvp), &nc.nc_cred,
		    VTOVN(dvp)->vn_ic, cnp->cn_nameptr, cnp->cn_namelen);
	if (error != 0)
		printf("vibefs: %s: could not take out the name made when its "
		    "vnode failed (error %d)\n", dvp->v_mount->mnt_stat.f_mntonname,
		    error);
}

static int
vibefs_create(void *v)
{
	struct vop_create_v3_args /* {
		struct vnode *a_dvp;
		struct vnode **a_vpp;
		struct componentname *a_cnp;
		struct vattr *a_vap;
	} */ *ap = v;
	struct vnode *dvp = ap->a_dvp;
	struct componentname *cnp = ap->a_cnp;
	struct vibefs_nbcred nc;
	struct vibefs_ic *ic;
	int error;

	vibefs_nb_cred(cnp->cn_cred, &nc);
	vibefs_names_change(dvp, RW_READER);
	/*
	 * bind(2) on a Unix domain socket makes its name with VOP_CREATE and
	 * a va_type of VSOCK: that name is a socket, not a regular file.
	 */
	if (ap->a_vap->va_type == VSOCK)
		error = vibefs_vfs_mknod(NVFS(dvp), &nc.nc_cred,
		    VTOVN(dvp)->vn_ic, cnp->cn_nameptr, cnp->cn_namelen,
		    VIBEFS_S_IFSOCK, ap->a_vap->va_mode & ALLPERMS, 0, 0, &ic);
	else
		error = vibefs_vfs_create(NVFS(dvp), &nc.nc_cred,
		    VTOVN(dvp)->vn_ic, cnp->cn_nameptr, cnp->cn_namelen,
		    ap->a_vap->va_mode & ALLPERMS, &ic);
	if (error != 0)
	{
		vibefs_names_exit(dvp);
		return error;
	}
	error = vibefs_nb_fromic(dvp->v_mount, ic, ap->a_vpp);
	if (error == 0)
		vibefs_made(dvp, *ap->a_vpp, cnp);
	else
		vibefs_unmake(dvp, cnp, 0);
	vibefs_names_exit(dvp);
	return error;
}

static int
vibefs_mkdir(void *v)
{
	struct vop_mkdir_v3_args /* {
		struct vnode *a_dvp;
		struct vnode **a_vpp;
		struct componentname *a_cnp;
		struct vattr *a_vap;
	} */ *ap = v;
	struct vnode *dvp = ap->a_dvp;
	struct componentname *cnp = ap->a_cnp;
	struct vibefs_nbcred nc;
	struct vibefs_ic *ic;
	int error;

	vibefs_nb_cred(cnp->cn_cred, &nc);
	vibefs_names_change(dvp, RW_READER);
	error = vibefs_vfs_mkdir(NVFS(dvp), &nc.nc_cred, VTOVN(dvp)->vn_ic,
	    cnp->cn_nameptr, cnp->cn_namelen, ap->a_vap->va_mode & ALLPERMS,
	    &ic);
	if (error != 0)
	{
		vibefs_names_exit(dvp);
		return error;
	}
	error = vibefs_nb_fromic(dvp->v_mount, ic, ap->a_vpp);
	if (error == 0)
		vibefs_made(dvp, *ap->a_vpp, cnp);
	else
		vibefs_unmake(dvp, cnp, 1);
	vibefs_names_exit(dvp);
	return error;
}

static int
vibefs_mknod(void *v)
{
	struct vop_mknod_v3_args /* {
		struct vnode *a_dvp;
		struct vnode **a_vpp;
		struct componentname *a_cnp;
		struct vattr *a_vap;
	} */ *ap = v;
	struct vnode *dvp = ap->a_dvp;
	struct componentname *cnp = ap->a_cnp;
	struct vattr *vap = ap->a_vap;
	struct vibefs_nbcred nc;
	struct vibefs_ic *ic;
	uint32_t rmaj = 0, rmin = 0;
	uint16_t type;
	int error;

	switch (vap->va_type) {
	case VREG:
		type = VIBEFS_S_IFREG;
		break;
	case VFIFO:
		type = VIBEFS_S_IFIFO;
		break;
	case VSOCK:
		type = VIBEFS_S_IFSOCK;
		break;
	case VCHR:
		type = VIBEFS_S_IFCHR;
		break;
	case VBLK:
		type = VIBEFS_S_IFBLK;
		break;
	default:
		return EINVAL;
	}
	if (vap->va_type == VCHR || vap->va_type == VBLK) {
		rmaj = major(vap->va_rdev);
		rmin = minor(vap->va_rdev);
	}
	vibefs_nb_cred(cnp->cn_cred, &nc);
	vibefs_names_change(dvp, RW_READER);
	error = vibefs_vfs_mknod(NVFS(dvp), &nc.nc_cred, VTOVN(dvp)->vn_ic,
	    cnp->cn_nameptr, cnp->cn_namelen, type, vap->va_mode & ALLPERMS,
	    rmaj, rmin, &ic);
	if (error != 0)
	{
		vibefs_names_exit(dvp);
		return error;
	}
	error = vibefs_nb_fromic(dvp->v_mount, ic, ap->a_vpp);
	if (error == 0)
		vibefs_made(dvp, *ap->a_vpp, cnp);
	else
		vibefs_unmake(dvp, cnp, 0);
	vibefs_names_exit(dvp);
	return error;
}

static int
vibefs_symlink(void *v)
{
	struct vop_symlink_v3_args /* {
		struct vnode *a_dvp;
		struct vnode **a_vpp;
		struct componentname *a_cnp;
		struct vattr *a_vap;
		char *a_target;
	} */ *ap = v;
	struct vnode *dvp = ap->a_dvp;
	struct componentname *cnp = ap->a_cnp;
	struct vibefs_nbcred nc;
	struct vibefs_ic *ic;
	int error;

	/* NetBSD answers a target of no bytes with ENAMETOOLONG (t_vnops). */
	if (ap->a_target[0] == '\0')
		return ENAMETOOLONG;
	vibefs_nb_cred(cnp->cn_cred, &nc);
	vibefs_names_change(dvp, RW_READER);
	error = vibefs_vfs_symlink_mode(NVFS(dvp), &nc.nc_cred,
	    VTOVN(dvp)->vn_ic, cnp->cn_nameptr, cnp->cn_namelen, ap->a_target,
	    strlen(ap->a_target), ap->a_vap->va_mode & ACCESSPERMS, &ic);
	if (error != 0)
	{
		vibefs_names_exit(dvp);
		return error;
	}
	error = vibefs_nb_fromic(dvp->v_mount, ic, ap->a_vpp);
	if (error == 0)
		vibefs_made(dvp, *ap->a_vpp, cnp);
	else
		vibefs_unmake(dvp, cnp, 0);
	vibefs_names_exit(dvp);
	return error;
}

static int
vibefs_link(void *v)
{
	struct vop_link_v2_args /* {
		struct vnode *a_dvp;
		struct vnode *a_vp;
		struct componentname *a_cnp;
	} */ *ap = v;
	struct vnode *dvp = ap->a_dvp, *vp = ap->a_vp;
	struct componentname *cnp = ap->a_cnp;
	struct vibefs_nbcred nc;
	int error;

	KASSERT(dvp != vp);
	KASSERT(vp->v_type != VDIR);
	KASSERT(dvp->v_mount == vp->v_mount);

	/* The linked file is locked by the callee (the VFS does not). */
	error = vn_lock(vp, LK_EXCLUSIVE);
	if (error != 0)
		return error;
	vibefs_nb_cred(cnp->cn_cred, &nc);
	error = kauth_authorize_vnode(cnp->cn_cred, KAUTH_VNODE_ADD_LINK, vp, dvp,
	    0);
	if (error != 0) {
		VOP_UNLOCK(vp);
		return error;
	}
	vibefs_names_change(dvp, RW_READER);
	error = vibefs_vfs_link(NVFS(dvp), &nc.nc_cred, VTOVN(dvp)->vn_ic,
	    cnp->cn_nameptr, cnp->cn_namelen, VTOVN(vp)->vn_ic);
	vibefs_names_exit(dvp);
	VOP_UNLOCK(vp);
	return error;
}

static int
vibefs_remove(void *v)
{
	struct vop_remove_v3_args /* {
		struct vnode *a_dvp;
		struct vnode *a_vp;
		struct componentname *a_cnp;
		nlink_t ctx_vp_new_nlink;
	} */ *ap = v;
	struct vnode *dvp = ap->a_dvp, *vp = ap->a_vp;
	struct componentname *cnp = ap->a_cnp;
	struct vibefs_nbcred nc;
	struct vibefs_vattr a;
	int error;

	if (vp->v_type == VDIR) {
		error = EPERM;
		goto out;
	}
	vibefs_nb_cred(cnp->cn_cred, &nc);
	vibefs_names_change(dvp, RW_READER);
	error = vibefs_vfs_unlink(NVFS(dvp), &nc.nc_cred, VTOVN(dvp)->vn_ic,
	    cnp->cn_nameptr, cnp->cn_namelen);
	if (error == 0) {
		vibefs_vfs_getattr(NVFS(vp), VTOVN(vp)->vn_ic, &a);
		ap->ctx_vp_new_nlink = a.va_nlink;
		cache_purge(vp);
	}
	vibefs_names_exit(dvp);
out:
	if (dvp == vp)
		vrele(vp);
	else
		vput(vp);
	return error;
}

static int
vibefs_rmdir(void *v)
{
	struct vop_rmdir_v2_args /* {
		struct vnode *a_dvp;
		struct vnode *a_vp;
		struct componentname *a_cnp;
	} */ *ap = v;
	struct vnode *dvp = ap->a_dvp, *vp = ap->a_vp;
	struct componentname *cnp = ap->a_cnp;
	struct vibefs_nbcred nc;
	int error;

	if (dvp == vp) {
		vrele(vp);
		return EINVAL;
	}
	if (vp->v_type != VDIR) {
		vput(vp);
		return ENOTDIR;
	}
	vibefs_nb_cred(cnp->cn_cred, &nc);
	vibefs_names_change(dvp, RW_READER);
	error = vibefs_vfs_rmdir(NVFS(dvp), &nc.nc_cred, VTOVN(dvp)->vn_ic,
	    cnp->cn_nameptr, cnp->cn_namelen);
	if (error == 0) {
		cache_purge(vp);
		cache_purge(dvp);
	}
	vibefs_names_exit(dvp);
	vput(vp);
	return error;
}

/*
 * By names: the VFS looks the target up again after it takes the locks,
 * and the source directory and the source vnode are not locked, so what
 * the core is asked is "this name to that name". The lock of names of the
 * mount is taken exclusive: no other name is made, removed or looked up
 * meanwhile, so the two names are looked up again here and what they
 * are (the same file, a directory) is what is acted upon. Every name that
 * might be cached for the two directories and the files is forgotten
 * before the lock is let go.
 */
static int
vibefs_rename(void *v)
{
	struct vop_rename_args /* {
		struct vnode *a_fdvp;
		struct vnode *a_fvp;
		struct componentname *a_fcnp;
		struct vnode *a_tdvp;
		struct vnode *a_tvp;
		struct componentname *a_tcnp;
	} */ *ap = v;
	struct vnode *fdvp = ap->a_fdvp, *fvp = ap->a_fvp;
	struct vnode *tdvp = ap->a_tdvp, *tvp = ap->a_tvp;
	struct componentname *fcnp = ap->a_fcnp, *tcnp = ap->a_tcnp;
	struct vibefs_nbcred nc;
	struct vibefs_vattr a;
	struct vibefs_ic *fic = NULL, *tic = NULL;
	bool samefile = false;
	int error;

	if (fdvp->v_mount != tdvp->v_mount) {
		error = EXDEV;
		goto out;
	}
	vibefs_nb_cred(tcnp->cn_cred, &nc);
	vibefs_names_change(fdvp, RW_WRITER);
	error = vibefs_vfs_lookup(NVFS(fdvp), &nc.nc_cred, VTOVN(fdvp)->vn_ic,
	    fcnp->cn_nameptr, fcnp->cn_namelen, &fic);
	if (error != 0)
		goto unlock;
	error = vibefs_vfs_lookup(NVFS(tdvp), &nc.nc_cred, VTOVN(tdvp)->vn_ic,
	    tcnp->cn_nameptr, tcnp->cn_namelen, &tic);
	if (error == ENOENT)
		error = 0;
	else if (error != 0)
		goto unlock;
	if (tic != NULL && vibefs_vfs_ino(fic) == vibefs_vfs_ino(tic)) {
		vibefs_vfs_getattr(NVFS(fdvp), fic, &a);
		samefile = (a.va_mode & VIBEFS_S_IFMT) != VIBEFS_S_IFDIR;
	}
	if (samefile) {
		/*
		 * Two names of one file: the BSD rule is that the old name
		 * goes (the core, as POSIX says, would do nothing). The
		 * same name is no change.
		 */
		if (fdvp == tdvp && fcnp->cn_namelen == tcnp->cn_namelen &&
		    memcmp(fcnp->cn_nameptr, tcnp->cn_nameptr,
		    fcnp->cn_namelen) == 0)
			error = 0;
		else
			error = vibefs_vfs_unlink(NVFS(fdvp), &nc.nc_cred,
			    VTOVN(fdvp)->vn_ic, fcnp->cn_nameptr,
			    fcnp->cn_namelen);
	} else
		error = vibefs_vfs_rename(NVFS(fdvp), &nc.nc_cred,
		    VTOVN(fdvp)->vn_ic, fcnp->cn_nameptr, fcnp->cn_namelen,
		    VTOVN(tdvp)->vn_ic, tcnp->cn_nameptr, tcnp->cn_namelen);
	if (error == 0) {
		cache_purge(fdvp);
		if (tdvp != fdvp)
			cache_purge(tdvp);
		cache_purge(fvp);
		if (tvp != NULL)
			cache_purge(tvp);
	}
unlock:
	rw_exit(&NMOUNT(fdvp)->nm_namelock);
	if (fic != NULL)
		(void)vibefs_vfs_put(NVFS(fdvp), fic);
	if (tic != NULL)
		(void)vibefs_vfs_put(NVFS(fdvp), tic);
out:
	if (tdvp == tvp)
		vrele(tdvp);
	else
		vput(tdvp);
	if (tvp != NULL)
		vput(tvp);
	vrele(fdvp);
	vrele(fvp);
	return error;
}

/*
 * Attributes and access.
 */
static int
vibefs_access(void *v)
{
	struct vop_access_args /* {
		struct vnode *a_vp;
		accmode_t a_accmode;
		kauth_cred_t a_cred;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	struct vibefs_nbcred nc;
	unsigned mode = 0;

	switch (vp->v_type) {
	case VDIR:
	case VLNK:
	case VREG:
	case VBLK:
	case VCHR:
	case VSOCK:
	case VFIFO:
		break;
	default:
		return EINVAL;
	}
	if (ap->a_accmode & VREAD)
		mode |= VIBEFS_ACC_R;
	if (ap->a_accmode & VWRITE)
		mode |= VIBEFS_ACC_W;
	if (ap->a_accmode & VEXEC)
		mode |= VIBEFS_ACC_X;
	vibefs_nb_cred(ap->a_cred, &nc);
	return vibefs_vfs_access(NVFS(vp), &nc.nc_cred, VTOVN(vp)->vn_ic,
	    mode);
}

static int
vibefs_getattr(void *v)
{
	struct vop_getattr_args /* {
		struct vnode *a_vp;
		struct vattr *a_vap;
		kauth_cred_t a_cred;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	struct vattr *vap = ap->a_vap;
	struct vibefs_vattr a;

	vibefs_vfs_getattr(NVFS(vp), VTOVN(vp)->vn_ic, &a);
	vattr_null(vap);
	vap->va_type = vp->v_type;
	vap->va_mode = a.va_mode & ALLPERMS;
	vap->va_nlink = a.va_nlink;
	vap->va_uid = a.va_uid;
	vap->va_gid = a.va_gid;
	vap->va_fsid = vp->v_mount->mnt_stat.f_fsidx.__fsid_val[0];
	vap->va_fileid = a.va_ino;
	vap->va_size = (u_quad_t)a.va_size;
	vap->va_blocksize = a.va_blksize;
	vap->va_gen = (u_long)a.va_gen;
	vap->va_flags = a.va_flags;
	if (vp->v_type == VBLK || vp->v_type == VCHR)
		vap->va_rdev = makedev(a.va_rdev_major, a.va_rdev_minor);
	vap->va_bytes = (u_quad_t)a.va_blocks * 512;
	vap->va_atime.tv_sec = (time_t)a.va_atime.ts_sec;
	vap->va_atime.tv_nsec = (long)a.va_atime.ts_nsec;
	vap->va_mtime.tv_sec = (time_t)a.va_mtime.ts_sec;
	vap->va_mtime.tv_nsec = (long)a.va_mtime.ts_nsec;
	vap->va_ctime.tv_sec = (time_t)a.va_ctime.ts_sec;
	vap->va_ctime.tv_nsec = (long)a.va_ctime.ts_nsec;
	vap->va_birthtime.tv_sec = (time_t)a.va_btime.ts_sec;
	vap->va_birthtime.tv_nsec = (long)a.va_btime.ts_nsec;
	vap->va_filerev = 0;
	vap->va_vaflags = 0;
	return 0;
}

static int
vibefs_setattr(void *v)
{
	struct vop_setattr_args /* {
		struct vnode *a_vp;
		struct vattr *a_vap;
		kauth_cred_t a_cred;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	struct vattr *vap = ap->a_vap;
	struct vibefs_nbcred nc;
	struct vibefs_vsetattr sa;
	struct vibefs_vfile *wf;
	struct vibefs_vattr cur;
	voff_t oldsize;
	bool shrink;
	int error;

	if ((vap->va_type != VNON) || (vap->va_nlink != (nlink_t)VNOVAL) ||
	    (vap->va_fsid != (dev_t)VNOVAL) ||
	    (vap->va_fileid != (ino_t)VNOVAL) ||
	    (vap->va_blocksize != (long)VNOVAL) ||
	    (vap->va_rdev != (dev_t)VNOVAL) ||
	    ((int)vap->va_bytes != VNOVAL) || (vap->va_gen != (u_long)VNOVAL))
		return EINVAL;

	memset(&sa, 0, sizeof(sa));
	if (vap->va_flags != (u_long)VNOVAL) {
		sa.sa_mask |= VIBEFS_VA_FLAGS;
		sa.sa_flags = (uint32_t)vap->va_flags;
	}
	if (vap->va_uid != (uid_t)VNOVAL) {
		sa.sa_mask |= VIBEFS_VA_UID;
		sa.sa_uid = vap->va_uid;
	}
	if (vap->va_gid != (gid_t)VNOVAL) {
		sa.sa_mask |= VIBEFS_VA_GID;
		sa.sa_gid = vap->va_gid;
	}
	if (vap->va_mode != (mode_t)VNOVAL) {
		sa.sa_mask |= VIBEFS_VA_MODE;
		sa.sa_mode = (uint16_t)(vap->va_mode & ALLPERMS);
	}
	if (vap->va_atime.tv_sec != VNOVAL || vap->va_mtime.tv_sec != VNOVAL) {
		if (vap->va_vaflags & VA_UTIMES_NULL) {
			if (vap->va_atime.tv_sec != VNOVAL)
				sa.sa_mask |= VIBEFS_VA_ATIME_NOW;
			if (vap->va_mtime.tv_sec != VNOVAL)
				sa.sa_mask |= VIBEFS_VA_MTIME_NOW;
		} else {
			if (vap->va_atime.tv_sec != VNOVAL) {
				sa.sa_mask |= VIBEFS_VA_ATIME;
				sa.sa_atime.ts_sec = (int64_t)
				    vap->va_atime.tv_sec;
				sa.sa_atime.ts_nsec = (uint32_t)
				    vap->va_atime.tv_nsec;
			}
			if (vap->va_mtime.tv_sec != VNOVAL) {
				sa.sa_mask |= VIBEFS_VA_MTIME;
				sa.sa_mtime.ts_sec = (int64_t)
				    vap->va_mtime.tv_sec;
				sa.sa_mtime.ts_nsec = (uint32_t)
				    vap->va_mtime.tv_nsec;
			}
		}
	}
	if (vap->va_size != VNOVAL) {
		switch (vp->v_type) {
		case VDIR:
			return EISDIR;
		case VBLK:
		case VCHR:
		case VFIFO:
		case VSOCK:
			/* The size of these is not changed (as the FFS). */
			break;
		default:
			if (vap->va_size > (u_quad_t)INT64_MAX)
				return EFBIG;
			sa.sa_mask |= VIBEFS_VA_SIZE;
			sa.sa_size = vap->va_size;
			break;
		}
	}
	if (sa.sa_mask == 0)
		return 0;

	vibefs_nb_cred(ap->a_cred, &nc);
	if (sa.sa_mask & VIBEFS_VA_SIZE) {
		/*
		 * The caller was checked for write access by the VFS
		 * (truncate) or by having the file open (ftruncate), so the
		 * size changes through the open file, which asks no more.
		 * The pages go first: dirty ones are written (they were
		 * written to the file before it was cut) and the ones past
		 * the new end are dropped after.
		 */
		/*
		 * A truncation to the size the file has still counts as a
		 * change of the data (O_TRUNC of a file that is empty): the
		 * times move, which the core only does when the size changes.
		 */
		vibefs_vfs_getattr(NVFS(vp), VTOVN(vp)->vn_ic, &cur);
		if (cur.va_size == sa.sa_size &&
		    !(sa.sa_mask & (VIBEFS_VA_MTIME | VIBEFS_VA_MTIME_NOW)))
			sa.sa_mask |= VIBEFS_VA_MTIME_NOW;
		error = vibefs_pages_flush(vp, 0, 0, 0);
		if (error != 0)
			return error;
		error = vibefs_nb_getfile(vp, 1, &wf);
		if (error != 0)
			return error;
		/*
		 * A cut shows in the size of the vnode before it is made in
		 * the core: the page writer never writes past v_size, so it
		 * cannot give back, by writing a page that a mapping dirtied
		 * meanwhile, what the cut removed. If the cut fails, the size
		 * is back.
		 */
		oldsize = vp->v_size;
		shrink = cur.va_size > sa.sa_size;
		if (cur.va_size < sa.sa_size)
			vibefs_pages_zerotail(vp);
		if (shrink)
			uvm_vnp_setsize(vp, (voff_t)sa.sa_size);
		error = vibefs_vfs_fsetattr(NVFS(vp), &nc.nc_cred, wf, &sa);
		if (error != 0 && shrink)
			uvm_vnp_setsize(vp, oldsize);
	} else
		error = vibefs_vfs_setattr(NVFS(vp), &nc.nc_cred,
		    VTOVN(vp)->vn_ic, &sa);
	if (error != 0)
		return error;

	if (sa.sa_mask & VIBEFS_VA_FLAGS)
		vibefs_nb_dropwf(vp);
	if (sa.sa_mask & VIBEFS_VA_SIZE) {
		uvm_vnp_setsize(vp, (voff_t)sa.sa_size);
		/*
		 * The pages from the one at the new end to the end of the file
		 * go, unwritten (the page at the new end may keep bytes past
		 * it). The end is "to the end of the file" (0): a sum with a
		 * size near the largest offset would pass it.
		 */
		rw_enter(vp->v_uobj.vmobjlock, RW_WRITER);
		error = VOP_PUTPAGES(vp, trunc_page((off_t)sa.sa_size), 0,
		    PGO_FREE);
		if (error != 0)
			return error;
	}
	return 0;
}

static int
vibefs_open(void *v)
{
	struct vop_open_args /* {
		struct vnode *a_vp;
		int a_mode;
		kauth_cred_t a_cred;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	struct vibefs_nbmount *nm = VFSTOVIBEFS(vp->v_mount);
	struct vibefs_node *vn = VTOVN(vp);
	struct vibefs_vattr a;
	int counted = 0, error = 0;

	/*
	 * A change to read-only has begun and is flushing what is open for
	 * writing: nothing new is opened for writing until it ends (the
	 * caller may try again, if the change failed). The open is counted
	 * before the flag is read, and the change reads the count after it
	 * sets the flag (full barriers on both sides), so an open that gets
	 * past the flag is seen in the count: the VFS raises v_writecount
	 * only after this returns, and vflush alone would not see it.
	 */
	if ((ap->a_mode & FWRITE) && vp->v_type == VREG) {
		atomic_inc_uint(&nm->nm_wopen);
		atomic_inc_uint(&vn->vn_wopen);
		counted = 1;
		membar_sync();
		if (atomic_load_acquire(&nm->nm_remounting) != 0)
			error = EBUSY;
	}
	/*
	 * Who may open was settled by VOP_ACCESS before (and a file just
	 * made is opened whatever its mode says); what is left is the rule
	 * of append-only files.
	 */
	if (error == 0 && vp->v_type == VREG) {
		vibefs_vfs_getattr(NVFS(vp), vn->vn_ic, &a);
		if ((a.va_flags & (VIBEFS_UF_APPEND | VIBEFS_SF_APPEND)) &&
		    (ap->a_mode & (FWRITE | O_APPEND)) == FWRITE)
			error = EPERM;
	}
	/* A failed open is not closed: it is not counted. */
	if (error != 0 && counted) {
		atomic_dec_uint(&vn->vn_wopen);
		atomic_dec_uint(&nm->nm_wopen);
	}
	return error;
}

static int
vibefs_close(void *v)
{
	struct vop_close_args /* {
		struct vnode *a_vp;
		int a_fflag;
		kauth_cred_t a_cred;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	struct vibefs_node *vn = VTOVN(vp);
	unsigned cur;

	/* The end of an open for writing (see vibefs_open). */
	if ((ap->a_fflag & FWRITE) && vp->v_type == VREG) {
		do {
			cur = atomic_load_relaxed(&vn->vn_wopen);
			if (cur == 0)
				return 0;
		} while (atomic_cas_uint(&vn->vn_wopen, cur, cur - 1) != cur);
		atomic_dec_uint(&VFSTOVIBEFS(vp->v_mount)->nm_wopen);
	}
	return 0;
}

/*
 * Data.
 */
static int
vibefs_read(void *v)
{
	struct vop_read_args /* {
		struct vnode *a_vp;
		struct uio *a_uio;
		int a_ioflag;
		kauth_cred_t a_cred;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	struct uio *uio = ap->a_uio;
	const int advice = IO_ADV_DECODE(ap->a_ioflag);
	const size_t want = uio->uio_resid;
	struct vibefs_vfile *f;
	int error = 0;

	if (vp->v_type == VDIR)
		return EISDIR;
	if (vp->v_type != VREG)
		return EINVAL;
	if (uio->uio_offset < 0)
		return EINVAL;
	if (uio->uio_resid == 0)
		return 0;

	/*
	 * Through the page cache: a page changed through a mapping is data of
	 * the file and is found there, and a page read once is not read from
	 * the disk again. A request is brought into the cache a chunk at a
	 * time, in as few core reads as there are runs of missing pages.
	 */
	while (uio->uio_resid > 0) {
		off_t off = uio->uio_offset, size = vp->v_size;
		size_t n;

		/* Nothing to read at or past the end, or the largest offset. */
		if (off >= size || off >= VIBEFS_NB_OFFMAX)
			break;
		n = uio->uio_resid < VIBEFS_NB_CHUNK ? uio->uio_resid :
		    VIBEFS_NB_CHUNK;
		if ((uint64_t)n > (uint64_t)(size - off))
			n = (size_t)(size - off);
		if ((uint64_t)n > (uint64_t)(VIBEFS_NB_OFFMAX - off))
			n = (size_t)(VIBEFS_NB_OFFMAX - off);
		if (advice != UVM_ADV_RANDOM)
			vibefs_pages_ahead(vp, trunc_page(off),
			    round_page(off + (off_t)n));
		error = ubc_uiomove(&vp->v_uobj, uio, n, advice,
		    UBC_READ | UBC_PARTIALOK | UBC_VNODE_FLAGS(vp));
		if (error != 0)
			break;
	}
	/* A read that moved bytes and then failed is short; the error shows next. */
	if (error != 0 && uio->uio_resid < want && error != EINTR &&
	    error != ERESTART)
		error = 0;
	/* Served from the cache or not, a read counts as an access (also at the end). */
	if (error == 0 && vibefs_nb_getfile(vp, 0, &f) == 0)
		(void)vibefs_vfs_read_touch(NVFS(vp), f);
	return error;
}

static int
vibefs_write(void *v)
{
	struct vop_write_args /* {
		struct vnode *a_vp;
		struct uio *a_uio;
		int a_ioflag;
		kauth_cred_t a_cred;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	struct uio *uio = ap->a_uio;
	const int ioflag = ap->a_ioflag;
	struct vibefs_nbcred nc;
	struct vibefs_vattr a;
	uint8_t *buf;
	size_t bufsize, done;
	size_t total = 0;
	unsigned ioflags = 0;
	int error = 0;

	if (vp->v_type == VDIR)
		return EISDIR;
	if (vp->v_type != VREG)
		return EIO;
	if (uio->uio_resid == 0)
		return 0;
	if (ioflag & IO_APPEND) {
		ioflags |= VIBEFS_IO_APPEND;
		vibefs_vfs_getattr(NVFS(vp), VTOVN(vp)->vn_ic, &a);
		uio->uio_offset = (off_t)a.va_size;
	}
	if (uio->uio_offset < 0)
		return EINVAL;

	vibefs_nb_cred(ap->a_cred, &nc);
	bufsize = uio->uio_resid < VIBEFS_NB_CHUNK ? uio->uio_resid :
	    VIBEFS_NB_CHUNK;
	buf = kmem_alloc(bufsize, KM_SLEEP);
	while (uio->uio_resid > 0) {
		size_t n = uio->uio_resid < bufsize ? uio->uio_resid : bufsize;
		off_t off = uio->uio_offset;

		/*
		 * The offsets are signed: a write is cut at the largest
		 * offset (the file cannot be larger), and one that starts
		 * there has no room at all.
		 */
		if (off >= VIBEFS_NB_OFFMAX) {
			error = EFBIG;
			break;
		}
		if (off > vp->v_size)
			vibefs_pages_zerotail(vp);
		if ((uint64_t)n > (uint64_t)(VIBEFS_NB_OFFMAX - off))
			n = (size_t)(VIBEFS_NB_OFFMAX - off);
		error = uiomove(buf, n, uio);
		if (error != 0)
			break;
		/* Pages of this range, mapped or not, would be stale. */
		error = vibefs_pages_flush(vp, off, (off_t)n, PGO_FREE);
		if (error == 0) {
			done = 0;
			error = vibefs_nb_corewrite(vp, &nc.nc_cred, off, buf,
			    n, ioflags, &done);
			/*
			 * A page that a fault read between the flush and the
			 * write holds the old data (and a mapping can have
			 * marked it as maybe dirty, to be written back over
			 * the new data): it goes, unwritten.
			 */
			(void)vibefs_pages_flush(vp, off, (off_t)n,
			    PGO_FREE | VIBEFS_PGO_NOCLEAN);
		} else
			done = 0;
		if (done < n) {
			/* Give back what was taken from the caller. */
			uio->uio_offset -= (off_t)(n - done);
			uio->uio_resid += (ssize_t)(n - done);
		}
		if (done > 0) {
			total += done;
			if ((uint64_t)off + done > (uint64_t)vp->v_size)
				uvm_vnp_setsize(vp, off + (off_t)done);
		}
		if (error != 0 || done < n)
			break;
	}
	kmem_free(buf, bufsize);
	/*
	 * Fewer bytes than asked are a short write; the error shows next. Not
	 * when the disk is full: there the error goes now, with the bytes that
	 * were moved kept, as FFS does, because the programs of this system
	 * (cp(1) among them) take a short write for an error and report an errno
	 * that is not the one of the write.
	 */
	if (total > 0 && error != ENOSPC)
		error = 0;
	if (error == 0 && total > 0 && (ioflag & (IO_SYNC | IO_DSYNC)))
		error = vibefs_vfs_fsync(NVFS(vp), NULL);
	return error;
}

/*
 * Pages. VOP_GETPAGES reads pages through the core, a run at a time (the zeros past the
 * end are made here); the pages are written back by genfs_putpages and
 * this layer's gop_write, which never writes past the end of the file.
 */
static int
vibefs_getpages(void *v)
{
	struct vop_getpages_args /* {
		struct vnode *a_vp;
		voff_t a_offset;
		struct vm_page **a_m;
		int *a_count;
		int a_centeridx;
		vm_prot_t a_access_type;
		int a_advice;
		int a_flags;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	struct uvm_object *uobj = &vp->v_uobj;
	struct vm_page *pg, **pgs = ap->a_m;
	off_t origoffset = ap->a_offset;
	int orignpages = *ap->a_count;
	const bool memwrite = (ap->a_access_type & VM_PROT_WRITE) != 0;
	int i, error = 0, npages;

	/*
	 * PGO_LOCKED (a fault looking at the neighbours of the page): whatever
	 * is in memory, with the object lock held, and the pages NOT busy
	 * (UFP_NOBUSY: the caller never unbusies these, and a page left busy
	 * would block every later user of it, the page writer included).
	 */
	if (ap->a_flags & PGO_LOCKED) {
		npages = *ap->a_count;
		if (uvn_findpages(uobj, origoffset, &npages, ap->a_m, NULL,
		    UFP_NOWAIT | UFP_NOALLOC | UFP_NOBUSY |
		    (memwrite ? UFP_NORDONLY : 0)) == 0)
			return EBUSY;
		if (ap->a_m[ap->a_centeridx] == NULL)
			return EBUSY;
		/* A write through a mapping starts to track dirty pages. */
		if (memwrite) {
			for (i = 0; i < npages; i++) {
				pg = ap->a_m[i];
				if (pg != NULL && pg != PGO_DONTCARE &&
				    uvm_pagegetdirty(pg) == UVM_PAGE_STATUS_CLEAN)
					uvm_pagemarkdirty(pg,
					    UVM_PAGE_STATUS_UNKNOWN);
			}
		}
		return 0;
	}
	if (origoffset + (ap->a_centeridx << PAGE_SHIFT) >= vp->v_size) {
		rw_exit(uobj->vmobjlock);
		return EINVAL;
	}
	if ((ap->a_flags & PGO_SYNCIO) == 0) {
		rw_exit(uobj->vmobjlock);
		return 0;
	}
	npages = orignpages;
	/*
	 * Never more pages than the file has (a window of the cache asks for a
	 * whole window), and one for a random access.
	 */
	if ((ap->a_flags & PGO_PASTEOF) == 0 && !memwrite) {
		int last = (int)((round_page(vp->v_size) - origoffset) >>
		    PAGE_SHIFT);

		if (last < npages)
			npages = last > 0 ? last : 1;
		if (ap->a_advice == UVM_ADV_RANDOM)
			npages = 1;
	}
	uvn_findpages(uobj, origoffset, &npages, pgs, NULL, UFP_ALL);
	*ap->a_count = npages;
	rw_exit(uobj->vmobjlock);
	error = vibefs_pages_fillruns(vp, pgs, npages, origoffset);
	rw_enter(uobj->vmobjlock, RW_WRITER);
	vibefs_pages_done(pgs, npages, error, memwrite);
	if (error != 0)
		uvm_page_unbusy(pgs, npages);
	rw_exit(uobj->vmobjlock);
	return error;
}

static int
vibefs_gop_write(struct vnode *vp, struct vm_page **pgs, int npages,
    int flags)
{
	struct vibefs_nbcred nc;
	struct vibefs_vattr a;
	struct buf *bp;
	off_t off = pgs[0]->offset, size = vp->v_size;
	size_t len = (size_t)npages << PAGE_SHIFT, n, done;
	vaddr_t kva;
	int error = 0;

	(void)flags;
	/*
	 * The page daemon may not wait for memory or for a lock that someone
	 * who waits for memory holds, and the write of the core does both. It
	 * does not write: ENOMEM says "try again later" (the pages stay dirty and
	 * are written by the syncer, fsync or the unmount; the page daemon goes
	 * on to pages that are clean).
	 */
#ifndef _RUMPKERNEL	/* a rump kernel has no page daemon of its own */
	if (curlwp == uvm.pagedaemon_lwp) {
		uvm_aio_aiodone_pages(pgs, npages, true, ENOMEM);
		return ENOMEM;
	}
#endif
	/*
	 * Never past the end of the file in the core either: a cut that is
	 * being made has set the size of the core before the one of the
	 * vnode is final, and a write there would make the file longer again.
	 */
	vibefs_vfs_getattr(NVFS(vp), VTOVN(vp)->vn_ic, &a);
	if ((uint64_t)size > a.va_size)
		size = (off_t)a.va_size;
	kva = uvm_pagermapin(pgs, npages,
	    UVMPAGER_MAPIN_WRITE | UVMPAGER_MAPIN_WAITOK);
	/* Never past the end of the file: the last page is partial. */
	if (off >= size)
		n = 0;
	else
		n = ((uint64_t)(size - off) < (uint64_t)len) ?
		    (size_t)(size - off) : len;
	if (n > 0)
		error = vibefs_nb_corewrite(vp, super_cred(&nc), off,
		    (const void *)kva, n, 0, &done);

	mutex_enter(vp->v_interlock);
	vp->v_numoutput++;
	mutex_exit(vp->v_interlock);

	bp = getiobuf(vp, true);
	bp->b_cflags |= BC_BUSY | BC_AGE;
	bp->b_lblkno = off >> vp->v_mount->mnt_fs_bshift;
	bp->b_data = (char *)kva;
	bp->b_bcount = len;
	bp->b_bufsize = len;
	bp->b_resid = 0;
	bp->b_error = error;
	uvm_aio_aiodone(bp);
	return error;
}

/*
 * posix_fallocate: the core makes the extents "unwritten" (no zeros are
 * written) and makes the file longer if the range passes its end.
 */
static int
vibefs_fallocate(void *v)
{
	struct vop_fallocate_args /* {
		struct vnode *a_vp;
		off_t a_pos;
		off_t a_len;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	struct vibefs_vfile *wf;
	struct vibefs_vattr a;
	struct vibefs_nbcred nc;
	int error;

	if (vp->v_type != VREG)
		return ENODEV;
	if (ap->a_pos < 0 || ap->a_len <= 0)
		return EINVAL;
	if (ap->a_pos > VIBEFS_NB_OFFMAX - ap->a_len)
		return EFBIG;
	error = vibefs_nb_getfile(vp, 1, &wf);
	if (error != 0)
		return error;
	if (ap->a_pos + ap->a_len > vp->v_size)
		vibefs_pages_zerotail(vp);
	vibefs_nb_cred(kauth_cred_get(), &nc);
	error = vibefs_vfs_fallocate(NVFS(vp), &nc.nc_cred, wf,
	    (int64_t)ap->a_pos, (int64_t)ap->a_len, 0);
	if (error != 0)
		return error;
	vibefs_vfs_getattr(NVFS(vp), VTOVN(vp)->vn_ic, &a);
	if (a.va_size > (uint64_t)vp->v_size)
		uvm_vnp_setsize(vp, (voff_t)a.va_size);
	return 0;
}

/*
 * The pages of a hole just punched: a fault since they were written back
 * may have read the old data.  The pages wholly in the hole are dropped
 * unwritten.  A page at an edge holds bytes outside the hole too, which a
 * mapping may have changed: only the bytes in the hole are zeroed in it.
 * Such a page is in a data block that the hole does not cover whole, so
 * writing it back allocates nothing.
 */
static void
vibefs_pages_punched(struct vnode *vp, off_t pos, off_t len)
{
	off_t end = pos + len, size = vp->v_size, a, b;

	if (pos >= size)
		return;
	if (end >= size)
		end = size;
	a = round_page(pos);
	b = end == size ? round_page(end) : trunc_page(end);
	if (a < b)
		(void)vibefs_pages_flush(vp, a, b - a,
		    PGO_FREE | VIBEFS_PGO_NOCLEAN);
	if (pos < a)
		ubc_zerorange(&vp->v_uobj, pos,
		    (size_t)((a < end ? a : end) - pos),
		    UBC_VNODE_FLAGS(vp));
	if (end < size && b >= a && end > b)
		ubc_zerorange(&vp->v_uobj, b, (size_t)(end - b),
		    UBC_VNODE_FLAGS(vp));
}

/*
 * Punching a hole. The pages of the range are written back and dropped
 * before the blocks leave the map.
 */
static int
vibefs_fdiscard(void *v)
{
	struct vop_fdiscard_args /* {
		struct vnode *a_vp;
		off_t a_pos;
		off_t a_len;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	struct vibefs_vfile *wf;
	struct vibefs_nbcred nc;
	off_t pos = ap->a_pos, len = ap->a_len;
	int error;

	if (vp->v_type != VREG)
		return ENODEV;
	if (pos < 0 || len < 0)
		return EINVAL;
	if (pos > VIBEFS_NB_OFFMAX - len)
		return EFBIG;
	if (len == 0)
		return 0;
	error = vibefs_nb_getfile(vp, 1, &wf);
	if (error != 0)
		return error;
	error = vibefs_pages_flush(vp, pos, len, PGO_FREE);
	if (error != 0)
		return error;
	vibefs_nb_cred(kauth_cred_get(), &nc);
	error = vibefs_vfs_fallocate(NVFS(vp), &nc.nc_cred, wf, (int64_t)pos,
	    (int64_t)len, VIBEFS_FALLOC_PUNCH_HOLE);
	vibefs_pages_punched(vp, pos, len);
	return error;
}

const struct genfs_ops vibefs_genfsops = {
	.gop_size = genfs_size,
	.gop_write = vibefs_gop_write,
	.gop_putrange = genfs_gop_putrange,
};

static int
vibefs_fsync(void *v)
{
	struct vop_fsync_args /* {
		struct vnode *a_vp;
		kauth_cred_t a_cred;
		int a_flags;
		off_t a_offlo;
		off_t a_offhi;
		struct lwp *a_l;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	struct uvm_object *uobj = &vp->v_uobj;
	const int flags = ap->a_flags;
	int error = 0, pflags;

	/*
	 * The syncer does not wait for a thaw: it serves every file system.
	 * What a mapping changed stays in its pages.
	 */
	if ((flags & FSYNC_LAZY) &&
	    vibefs_mount_frozen(vibefs_vfs_mount_of(NVFS(vp))))
		return 0;

	if (vp->v_type == VREG) {
		pflags = PGO_CLEANIT;
		if (flags & FSYNC_WAIT)
			pflags |= PGO_SYNCIO;
		if (ap->a_offhi == 0)
			pflags |= PGO_ALLPAGES;
		rw_enter(uobj->vmobjlock, RW_WRITER);
		error = VOP_PUTPAGES(vp, trunc_page(ap->a_offlo),
		    ap->a_offhi == 0 ? 0 : round_page(ap->a_offhi), pflags);
		if (error != 0)
			return error;
	}
	/*
	 * The core has no journal and no per-file sync: a sync of a file
	 * is a sync of the mount. A lazy request (the syncer, the
	 * reclaim) leaves that to the writer thread of the core.
	 */
	/*
	 * Also after a disk failure, when the file system is read-only: what
	 * is left in the cache is tried again, and fsync tells whether it got
	 * to the disk.  (A read-only mount has nothing: the sync returns 0.)
	 */
	if ((flags & (FSYNC_LAZY | FSYNC_RECLAIM)) == 0)
		error = vibefs_vfs_fsync(NVFS(vp), NULL);
	return error;
}

/*
 * Directories and links.
 */
/*
 * The entries are packed into a buffer of the kernel while the operation is
 * inside the gate of the core, and moved to the caller afterwards: uiomove()
 * can fault, and the fault can be on a mapping of a file of this very file
 * system, whose read enters the gate again while a remount waits for this
 * operation to leave it.
 */
#define VIBEFS_READDIR_BUF	32768

struct vibefs_readdir_ctx {
	char		*rc_buf;
	size_t		rc_size;	/* bytes of rc_buf */
	size_t		rc_len;		/* bytes used */
	off_t		rc_last;	/* cookie of the last entry packed */
	off_t		*rc_cookies;	/* NULL: not wanted */
	size_t		rc_maxcookies;
	size_t		rc_ncookies;
	size_t		rc_taken;
	int		rc_error;
};

static int
vibefs_readdir_fn(void *arg, const struct vibefs_dirent_info *di)
{
	struct vibefs_readdir_ctx *rc = arg;
	struct dirent *dp;
	size_t reclen;

	dp = kmem_zalloc(sizeof(*dp), KM_SLEEP);
	if (di->de_namelen >= sizeof(dp->d_name)) {
		/* Names are at most 255 bytes: this cannot happen. */
		kmem_free(dp, sizeof(*dp));
		rc->rc_error = EIO;
		return 1;
	}
	dp->d_fileno = di->de_ino;
	dp->d_type = (uint8_t)di->de_type;
	dp->d_namlen = (uint16_t)di->de_namelen;
	memcpy(dp->d_name, di->de_name, di->de_namelen);
	dp->d_name[di->de_namelen] = '\0';
	reclen = _DIRENT_SIZE(dp);
	dp->d_reclen = (uint16_t)reclen;
	if (reclen > rc->rc_size - rc->rc_len ||
	    (rc->rc_cookies != NULL && rc->rc_ncookies >= rc->rc_maxcookies)) {
		kmem_free(dp, sizeof(*dp));
		return 1;
	}
	memcpy(rc->rc_buf + rc->rc_len, dp, reclen);
	kmem_free(dp, sizeof(*dp));
	rc->rc_len += reclen;
	/* The offset of the caller is the cookie to resume after this one. */
	rc->rc_last = (off_t)di->de_cookie;
	if (rc->rc_cookies != NULL)
		rc->rc_cookies[rc->rc_ncookies++] = (off_t)di->de_cookie;
	rc->rc_taken++;
	return 0;
}

static int
vibefs_readdir(void *v)
{
	struct vop_readdir_args /* {
		struct vnode *a_vp;
		struct uio *a_uio;
		kauth_cred_t a_cred;
		int *a_eofflag;
		off_t **a_cookies;
		int *a_ncookies;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	struct uio *uio = ap->a_uio;
	struct vibefs_nbcred nc;
	struct vibefs_readdir_ctx rc;
	struct dirent dstd;
	off_t *cookies = NULL;
	size_t maxcookies = 0, bufsize;
	int eof = 0, error;

	if (vp->v_type != VDIR)
		return ENOTDIR;
	if (uio->uio_offset < 0)
		return EINVAL;

	memset(&rc, 0, sizeof(rc));
	bufsize = (size_t)uio->uio_resid;
	if (bufsize > VIBEFS_READDIR_BUF)
		bufsize = VIBEFS_READDIR_BUF;
	rc.rc_size = bufsize;
	rc.rc_buf = kmem_alloc(bufsize != 0 ? bufsize : 1, KM_SLEEP);
	if (ap->a_cookies != NULL && ap->a_ncookies != NULL) {
		maxcookies = bufsize /
		    _DIRENT_MINSIZE(&dstd) + 1;
		cookies = malloc(maxcookies * sizeof(off_t), M_TEMP, M_WAITOK);
		rc.rc_cookies = cookies;
		rc.rc_maxcookies = maxcookies;
	}
	vibefs_nb_cred(ap->a_cred, &nc);
	error = vibefs_vfs_readdir(NVFS(vp), &nc.nc_cred, VTOVN(vp)->vn_ic,
	    (uint64_t)uio->uio_offset, vibefs_readdir_fn, &rc, &eof);
	if (error == 0)
		error = rc.rc_error;
	if (error == 0 && rc.rc_len != 0) {
		/* Outside the gate: this can fault. */
		error = uiomove(rc.rc_buf, rc.rc_len, uio);
		if (error == 0)
			uio->uio_offset = rc.rc_last;
	}
	kmem_free(rc.rc_buf, bufsize != 0 ? bufsize : 1);
	/* Not even one entry fits in the buffer of the caller. */
	if (error == 0 && rc.rc_taken == 0 && !eof)
		error = EINVAL;
	if (ap->a_eofflag != NULL)
		*ap->a_eofflag = (error == 0 && eof);
	if (cookies != NULL) {
		if (error != 0) {
			free(cookies, M_TEMP);
		} else {
			*ap->a_cookies = cookies;
			*ap->a_ncookies = (int)rc.rc_ncookies;
		}
	}
	return error;
}

static int
vibefs_readlink(void *v)
{
	struct vop_readlink_args /* {
		struct vnode *a_vp;
		struct uio *a_uio;
		kauth_cred_t a_cred;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	struct uio *uio = ap->a_uio;
	char *buf;
	size_t bufsize, len = 0;
	int error;

	if (vp->v_type != VLNK)
		return EINVAL;
	bufsize = (size_t)uio->uio_resid;
	if (bufsize > VIBEFS_VFS_PATH_MAX)
		bufsize = VIBEFS_VFS_PATH_MAX;
	if (bufsize == 0)
		return 0;
	buf = kmem_alloc(bufsize, KM_SLEEP);
	error = vibefs_vfs_readlink(NVFS(vp), VTOVN(vp)->vn_ic, buf, bufsize,
	    &len);
	if (error == 0)
		error = uiomove(buf, len, uio);
	kmem_free(buf, bufsize);
	return error;
}

/*
 * Life of a vnode.
 */
static int
vibefs_inactive(void *v)
{
	struct vop_inactive_v2_args /* {
		struct vnode *a_vp;
		bool *a_recycle;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	struct vibefs_vattr a;

	vibefs_vfs_getattr(NVFS(vp), VTOVN(vp)->vn_ic, &a);
	if (a.va_nlink == 0) {
		/* Deleted: its pages are of no use, do not write them. */
		if (vp->v_type == VREG)
			uvm_vnp_setsize(vp, 0);
		*ap->a_recycle = true;
	} else
		*ap->a_recycle = false;
	return 0;
}

static int
vibefs_reclaim(void *v)
{
	struct vop_reclaim_v2_args /* {
		struct vnode *a_vp;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	struct vibefs_node *vn = VTOVN(vp);
	struct vibefs_vfs *vfs = NVFS(vp);
	struct vibefs_nbold *o;

	/* The lock is not needed any more: nobody else has the vnode. */
	VOP_UNLOCK(vp);
	while ((o = vn->vn_old) != NULL) {
		vn->vn_old = o->no_next;
		(void)vibefs_vfs_close(vfs, o->no_f);
		kmem_free(o, sizeof(*o));
	}
	if (vn->vn_rf != NULL)
		(void)vibefs_vfs_close(vfs, vn->vn_rf);
	if (vn->vn_wf != NULL)
		(void)vibefs_vfs_close(vfs, vn->vn_wf);
	genfs_node_destroy(vp);
	vp->v_data = NULL;
	/* Opens for writing that were never closed (a forced flush). */
	while (vn->vn_wopen != 0) {
		atomic_dec_uint(&vn->vn_wopen);
		atomic_dec_uint(&VFSTOVIBEFS(vp->v_mount)->nm_wopen);
	}
	/* The last reference of a deleted file deletes it. */
	(void)vibefs_vfs_put(vfs, vn->vn_ic);
	mutex_destroy(&vn->vn_iolock);
	kmem_free(vn, sizeof(*vn));
	atomic_dec_uint(&vibefs_nb_nnodes);
	return 0;
}

static int
vibefs_pathconf(void *v)
{
	struct vop_pathconf_args /* {
		struct vnode *a_vp;
		int a_name;
		register_t *a_retval;
	} */ *ap = v;
	register_t *retval = ap->a_retval;

	switch (ap->a_name) {
	case _PC_LINK_MAX:
		*retval = INT32_MAX;
		return 0;
	case _PC_NAME_MAX:
		*retval = VIBEFS_VFS_NAME_MAX;
		return 0;
	case _PC_PATH_MAX:
		*retval = PATH_MAX;
		return 0;
	case _PC_PIPE_BUF:
		*retval = PIPE_BUF;
		return 0;
	case _PC_CHOWN_RESTRICTED:
		*retval = 1;
		return 0;
	case _PC_NO_TRUNC:
		*retval = 1;
		return 0;
	case _PC_SYNC_IO:
		*retval = 1;
		return 0;
	case _PC_FILESIZEBITS:
		*retval = 64;
		return 0;
	default:
		return genfs_pathconf(ap);
	}
}

static int
vibefs_advlock(void *v)
{
	struct vop_advlock_args /* {
		struct vnode *a_vp;
		void *a_id;
		int a_op;
		struct flock *a_fl;
		int a_flags;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;

	return lf_advlock(ap, &VTOVN(vp)->vn_lockf, vp->v_size);
}

static int
vibefs_print(void *v)
{
	struct vop_print_args /* {
		struct vnode *a_vp;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	struct vibefs_node *vn = VTOVN(vp);

	printf("tag VT_NON, vibefs inode %ju", (uintmax_t)vn->vn_ino);
	if (vp->v_type == VFIFO)
		VOCALL(fifo_vnodeop_p, VOFFSET(vop_print), v);
	printf("\n");
	return 0;
}

/*
 * Devices and fifos: the I/O is the system's; the vnode operations of
 * the node are ours. (The times of a device node are not updated by the
 * I/O on it.)
 */
static int
vibefs_spec_close(void *v)
{
	return VOCALL(spec_vnodeop_p, VOFFSET(vop_close), v);
}

static int
vibefs_spec_read(void *v)
{
	return VOCALL(spec_vnodeop_p, VOFFSET(vop_read), v);
}

static int
vibefs_spec_write(void *v)
{
	return VOCALL(spec_vnodeop_p, VOFFSET(vop_write), v);
}

static int
vibefs_fifo_close(void *v)
{
	return VOCALL(fifo_vnodeop_p, VOFFSET(vop_close), v);
}

static int
vibefs_fifo_read(void *v)
{
	return VOCALL(fifo_vnodeop_p, VOFFSET(vop_read), v);
}

static int
vibefs_fifo_write(void *v)
{
	return VOCALL(fifo_vnodeop_p, VOFFSET(vop_write), v);
}

int (**vibefs_vnodeop_p)(void *);
int (**vibefs_specop_p)(void *);
int (**vibefs_fifoop_p)(void *);

static const struct vnodeopv_entry_desc vibefs_vnodeop_entries[] = {
	{ &vop_default_desc,		vn_default_error },
	{ &vop_parsepath_desc,		genfs_parsepath },
	{ &vop_lookup_desc,		vibefs_lookup },
	{ &vop_create_desc,		vibefs_create },
	{ &vop_mknod_desc,		vibefs_mknod },
	{ &vop_open_desc,		vibefs_open },
	{ &vop_close_desc,		vibefs_close },
	{ &vop_access_desc,		vibefs_access },
	{ &vop_accessx_desc,		genfs_accessx },
	{ &vop_getattr_desc,		vibefs_getattr },
	{ &vop_setattr_desc,		vibefs_setattr },
	{ &vop_read_desc,		vibefs_read },
	{ &vop_write_desc,		vibefs_write },
	{ &vop_fallocate_desc,		vibefs_fallocate },
	{ &vop_fdiscard_desc,		vibefs_fdiscard },
	{ &vop_ioctl_desc,		genfs_enoioctl },
	{ &vop_fcntl_desc,		genfs_fcntl },
	{ &vop_poll_desc,		genfs_poll },
	{ &vop_kqfilter_desc,		genfs_kqfilter },
	{ &vop_revoke_desc,		genfs_revoke },
	{ &vop_mmap_desc,		genfs_mmap },
	{ &vop_fsync_desc,		vibefs_fsync },
	{ &vop_seek_desc,		genfs_seek },
	{ &vop_remove_desc,		vibefs_remove },
	{ &vop_link_desc,		vibefs_link },
	{ &vop_rename_desc,		vibefs_rename },
	{ &vop_mkdir_desc,		vibefs_mkdir },
	{ &vop_rmdir_desc,		vibefs_rmdir },
	{ &vop_symlink_desc,		vibefs_symlink },
	{ &vop_readdir_desc,		vibefs_readdir },
	{ &vop_readlink_desc,		vibefs_readlink },
	{ &vop_abortop_desc,		genfs_abortop },
	{ &vop_inactive_desc,		vibefs_inactive },
	{ &vop_reclaim_desc,		vibefs_reclaim },
	{ &vop_lock_desc,		genfs_lock },
	{ &vop_unlock_desc,		genfs_unlock },
	{ &vop_bmap_desc,		genfs_eopnotsupp },
	{ &vop_strategy_desc,		genfs_eopnotsupp },
	{ &vop_print_desc,		vibefs_print },
	{ &vop_pathconf_desc,		vibefs_pathconf },
	{ &vop_islocked_desc,		genfs_islocked },
	{ &vop_advlock_desc,		vibefs_advlock },
	{ &vop_bwrite_desc,		genfs_nullop },
	{ &vop_getpages_desc,		vibefs_getpages },
	{ &vop_putpages_desc,		genfs_putpages },
	{ &vop_whiteout_desc,		genfs_eopnotsupp },
	{ NULL, NULL }
};

const struct vnodeopv_desc vibefs_vnodeop_opv_desc = {
	&vibefs_vnodeop_p, vibefs_vnodeop_entries
};

static const struct vnodeopv_entry_desc vibefs_specop_entries[] = {
	{ &vop_default_desc,		vn_default_error },
	GENFS_SPECOP_ENTRIES,
	{ &vop_close_desc,		vibefs_spec_close },
	{ &vop_access_desc,		vibefs_access },
	{ &vop_accessx_desc,		genfs_accessx },
	{ &vop_getattr_desc,		vibefs_getattr },
	{ &vop_setattr_desc,		vibefs_setattr },
	{ &vop_read_desc,		vibefs_spec_read },
	{ &vop_write_desc,		vibefs_spec_write },
	{ &vop_fcntl_desc,		genfs_fcntl },
	{ &vop_fsync_desc,		spec_fsync },
	{ &vop_inactive_desc,		vibefs_inactive },
	{ &vop_reclaim_desc,		vibefs_reclaim },
	{ &vop_lock_desc,		genfs_lock },
	{ &vop_unlock_desc,		genfs_unlock },
	{ &vop_print_desc,		vibefs_print },
	{ &vop_islocked_desc,		genfs_islocked },
	{ &vop_bwrite_desc,		vn_bwrite },
	{ NULL, NULL }
};

const struct vnodeopv_desc vibefs_specop_opv_desc = {
	&vibefs_specop_p, vibefs_specop_entries
};

static const struct vnodeopv_entry_desc vibefs_fifoop_entries[] = {
	{ &vop_default_desc,		vn_default_error },
	GENFS_FIFOOP_ENTRIES,
	{ &vop_close_desc,		vibefs_fifo_close },
	{ &vop_access_desc,		vibefs_access },
	{ &vop_accessx_desc,		genfs_accessx },
	{ &vop_getattr_desc,		vibefs_getattr },
	{ &vop_setattr_desc,		vibefs_setattr },
	{ &vop_read_desc,		vibefs_fifo_read },
	{ &vop_write_desc,		vibefs_fifo_write },
	{ &vop_fcntl_desc,		genfs_fcntl },
	{ &vop_fsync_desc,		vn_fifo_bypass },
	{ &vop_inactive_desc,		vibefs_inactive },
	{ &vop_reclaim_desc,		vibefs_reclaim },
	{ &vop_lock_desc,		genfs_lock },
	{ &vop_unlock_desc,		genfs_unlock },
	{ &vop_print_desc,		vibefs_print },
	{ &vop_islocked_desc,		genfs_islocked },
	{ &vop_bwrite_desc,		genfs_nullop },
	{ NULL, NULL }
};

const struct vnodeopv_desc vibefs_fifoop_opv_desc = {
	&vibefs_fifoop_p, vibefs_fifoop_entries
};
