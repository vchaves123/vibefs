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
 * Data. Writes (VOP_WRITE) ask the core for the blocks (vibefs_vfs_map) and
 * copy into the pages, which are written behind (vibefs_wb.c); O_SYNC waits.
 * (A small file, in its inode, is written through the core at once.)
 * Reads (VOP_READ) go through the page cache with
 * ubc_uiomove: the missing pages of a request are read from the core first,
 * a run at a time (vibefs_pages_ahead), so a file read twice comes from
 * memory the second time and the disk sees large requests. VOP_GETPAGES
 * reads through the core too (mmap, exec and the faults of ubc_uiomove);
 * VOP_PUTPAGES, through genfs, writes behind through vibefs_wb.c.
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
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/fstrans.h>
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
#include "vibefs_ioc.h"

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
	int error;

	/*
	 * A synchronous VOP_PUTPAGES skips the pages that are busy, the ones
	 * being written among them: those are waited for first. One that
	 * drops pages must not be synchronous, so that it waits for each.
	 */
	vibefs_wb_wait(vp);
	rw_enter(uobj->vmobjlock, RW_WRITER);
	if (uobj->uo_npages == 0) {
		rw_exit(uobj->vmobjlock);
		return 0;
	}
	if (flags & VIBEFS_PGO_NOCLEAN)
		flags &= ~VIBEFS_PGO_NOCLEAN;
	else
		flags |= PGO_CLEANIT;
	if (!(flags & PGO_FREE))
		flags |= PGO_SYNCIO;
	if (len == 0) {
		hi = 0;
		if (lo == 0)
			flags |= PGO_ALLPAGES;
	} else
		hi = vibefs_pages_end(lo, len);
	/* VOP_PUTPAGES drops the lock. */
	error = VOP_PUTPAGES(vp, trunc_page(lo), hi, flags);
	vibefs_wb_wait(vp);
	return error;
}

/* Raw data transfers through the core, a chunk at a time. */
int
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
		/*
		 * A page that was only read may be over a hole: the first
		 * store through a mapping faults, and gets its blocks then.
		 */
		if ((pg->flags & PG_FAKE) != 0 && !memwrite)
			pg->flags |= PG_RDONLY;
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
	genfs_node_rdlock(vp);
	rw_enter(uobj->vmobjlock, RW_WRITER);
	if (uvn_findpages(uobj, start, &n, pgs, NULL,
	    UFP_NOWAIT | UFP_NOCACHE) == 0) {
		rw_exit(uobj->vmobjlock);
		genfs_node_unlock(vp);
		kmem_free(pgs, sz);
		return;
	}
	rw_exit(uobj->vmobjlock);
	error = vibefs_pages_fillruns(vp, pgs, (int)n, start);
	rw_enter(uobj->vmobjlock, RW_WRITER);
	vibefs_pages_done(pgs, (int)n, error, false);
	uvm_page_unbusy(pgs, (int)n);
	rw_exit(uobj->vmobjlock);
	genfs_node_unlock(vp);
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

/*
 * Writes every page of the mount, as a modify section: a freeze waits for
 * it, and it does not start during one. No page may be busy at the call.
 */
static void
vibefs_flush_section(struct vibefs_nbmount *nm)
{
	vibefs_wb_mod_enter(nm->nm_wb);
	(void)vibefs_nb_flush_all(nm);
	vibefs_wb_mod_exit(nm->nm_wb);
}

/*
 * ENOSPC may only mean that pending data holds room it does not need once
 * written: true if all of it was written and the operation is worth one
 * more try.
 */
static bool
vibefs_room(struct mount *mp, int error, int *tries)
{
	struct vibefs_nbmount *nm = VFSTOVIBEFS(mp);

	if (error != ENOSPC || (*tries)++ != 0 ||
	    vibefs_vfs_reserved(nm->nm_vfs) == 0)
		return false;
	vibefs_flush_section(nm);
	return true;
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
	int tries = 0;

	vibefs_nb_cred(cnp->cn_cred, &nc);
	vibefs_names_change(dvp, RW_READER);
	/*
	 * bind(2) on a Unix domain socket makes its name with VOP_CREATE and
	 * a va_type of VSOCK: that name is a socket, not a regular file.
	 */
	do {
		if (ap->a_vap->va_type == VSOCK)
			error = vibefs_vfs_mknod(NVFS(dvp), &nc.nc_cred,
			    VTOVN(dvp)->vn_ic, cnp->cn_nameptr,
			    cnp->cn_namelen, VIBEFS_S_IFSOCK,
			    ap->a_vap->va_mode & ALLPERMS, 0, 0, &ic);
		else
			error = vibefs_vfs_create(NVFS(dvp), &nc.nc_cred,
			    VTOVN(dvp)->vn_ic, cnp->cn_nameptr,
			    cnp->cn_namelen, ap->a_vap->va_mode & ALLPERMS,
			    &ic);
	} while (vibefs_room(dvp->v_mount, error, &tries));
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
	int tries = 0;

	vibefs_nb_cred(cnp->cn_cred, &nc);
	vibefs_names_change(dvp, RW_READER);
	do {
		error = vibefs_vfs_mkdir(NVFS(dvp), &nc.nc_cred,
		    VTOVN(dvp)->vn_ic, cnp->cn_nameptr, cnp->cn_namelen,
		    ap->a_vap->va_mode & ALLPERMS, &ic);
	} while (vibefs_room(dvp->v_mount, error, &tries));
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
	int tries = 0;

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
	do {
		error = vibefs_vfs_mknod(NVFS(dvp), &nc.nc_cred,
		    VTOVN(dvp)->vn_ic, cnp->cn_nameptr, cnp->cn_namelen,
		    type, vap->va_mode & ALLPERMS, rmaj, rmin, &ic);
	} while (vibefs_room(dvp->v_mount, error, &tries));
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
	int tries = 0;

	/* NetBSD answers a target of no bytes with ENAMETOOLONG (t_vnops). */
	if (ap->a_target[0] == '\0')
		return ENAMETOOLONG;
	vibefs_nb_cred(cnp->cn_cred, &nc);
	vibefs_names_change(dvp, RW_READER);
	do {
		error = vibefs_vfs_symlink_mode(NVFS(dvp), &nc.nc_cred,
		    VTOVN(dvp)->vn_ic, cnp->cn_nameptr, cnp->cn_namelen,
		    ap->a_target, strlen(ap->a_target),
		    ap->a_vap->va_mode & ACCESSPERMS, &ic);
	} while (vibefs_room(dvp->v_mount, error, &tries));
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
	int tries = 0;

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
	do {
		error = vibefs_vfs_link(NVFS(dvp), &nc.nc_cred,
		    VTOVN(dvp)->vn_ic, cnp->cn_nameptr, cnp->cn_namelen,
		    VTOVN(vp)->vn_ic);
	} while (vibefs_room(dvp->v_mount, error, &tries));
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
	int tries = 0;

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
		 *
		 * A truncation to the size the file has still counts as a
		 * change of the data (O_TRUNC of a file that is empty): the
		 * times move, which the core only does when the size changes.
		 */
		struct vibefs_wb *wb = VFSTOVIBEFS(vp->v_mount)->nm_wb;
		uint64_t unit = vibefs_vfs_data_unit(NVFS(vp));

		vibefs_vfs_getattr(NVFS(vp), VTOVN(vp)->vn_ic, &cur);
		if (cur.va_size == sa.sa_size &&
		    !(sa.sa_mask & (VIBEFS_VA_MTIME | VIBEFS_VA_MTIME_NOW)))
			sa.sa_mask |= VIBEFS_VA_MTIME_NOW;
		error = vibefs_nb_getfile(vp, 1, &wf);
		if (error != 0)
			return error;
		shrink = cur.va_size > sa.sa_size;
		if (cur.va_size < sa.sa_size)
			vibefs_pages_zerotail(vp);
		/*
		 * No page is made while the node is held exclusive: what is
		 * cut is written and dropped first, so no write is under way
		 * or comes later for blocks that the cut gives back.
		 */
again:
		vibefs_wb_mod_enter(wb);
		genfs_node_wrlock(vp);
		oldsize = vp->v_size;
		error = 0;
		if (shrink)
			error = vibefs_pages_flush(vp,
			    (off_t)(sa.sa_size - sa.sa_size % unit), 0,
			    PGO_FREE);
		if (error == 0) {
			if (shrink)
				uvm_vnp_setsize(vp, (voff_t)sa.sa_size);
			error = vibefs_vfs_fsetattr(NVFS(vp), &nc.nc_cred, wf,
			    &sa);
			if (error == 0)
				uvm_vnp_setsize(vp, (voff_t)sa.sa_size);
			else if (shrink)
				uvm_vnp_setsize(vp, oldsize);
		}
		genfs_node_unlock(vp);
		vibefs_wb_mod_exit(wb);
		if (vibefs_room(vp->v_mount, error, &tries))
			goto again;
	} else
		error = vibefs_vfs_setattr(NVFS(vp), &nc.nc_cred,
		    VTOVN(vp)->vn_ic, &sa);
	if (error != 0)
		return error;

	if (sa.sa_mask & VIBEFS_VA_FLAGS)
		vibefs_nb_dropwf(vp);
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
		return vibefs_vfs_data_error(NVFS(vp));
	}
	return 0;
}

/*
 * Data.
 */
/* Pages dirtied by write(2) since a writer flushed: all mounts. */
static volatile unsigned long vibefs_nb_dirtied;

/*
 * Does a read or write of the file bypass the page cache: asked for by
 * O_DIRECT, or concurrent I/O by the mount or by the flag of the file.
 */
static bool
vibefs_is_cio(struct vnode *vp)
{
	return VFSTOVIBEFS(vp->v_mount)->nm_cio ||
	    vibefs_ic_cio(VTOVN(vp)->vn_ic);
}

/* The CIO flag of a file or directory (vibefs_ioc.h). */
static int
vibefs_ioctl(void *v)
{
	struct vop_ioctl_args /* {
		struct vnode *a_vp;
		u_long a_command;
		void *a_data;
		int a_fflag;
		kauth_cred_t a_cred;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	struct vibefs_nbcred nc;
	struct vibefs_vattr a;
	int *on = ap->a_data;
	int error;

	if (ap->a_command != VIBEFSIOC_GCIO && ap->a_command != VIBEFSIOC_SCIO)
		return ENOTTY;
	/* Unlocked here: a revoke or a forced unmount must not pass. */
	error = vn_lock(vp, LK_SHARED);
	if (error != 0)
		return error;
	if (ap->a_command == VIBEFSIOC_GCIO) {
		vibefs_vfs_getattr(NVFS(vp), VTOVN(vp)->vn_ic, &a);
		*on = a.va_cio;
	} else {
		vibefs_nb_cred(ap->a_cred, &nc);
		error = vibefs_vfs_set_cio(NVFS(vp), &nc.nc_cred,
		    VTOVN(vp)->vn_ic, *on != 0);
	}
	VOP_UNLOCK(vp);
	return error;
}

/* Is any page of [off, off + n) of the file in memory? */
static bool
vibefs_has_pages(struct vnode *vp, off_t off, size_t n)
{
	struct uvm_object *uobj = &vp->v_uobj;
	const off_t end = round_page(off + (off_t)n);
	bool found = false;
	off_t o;

	rw_enter(uobj->vmobjlock, RW_WRITER);
	if (uobj->uo_npages != 0)
		for (o = trunc_page(off); o < end && !found; o += PAGE_SIZE)
			found = uvm_pagelookup(uobj, o) != NULL;
	rw_exit(uobj->vmobjlock);
	return found;
}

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
	uint8_t *dbuf = NULL;
	size_t dsize = 0;
	bool direct;
	int error = 0;

	if (vp->v_type == VDIR)
		return EISDIR;
	if (vp->v_type != VREG)
		return EINVAL;
	if (uio->uio_offset < 0)
		return EINVAL;
	if (uio->uio_resid == 0)
		return 0;

	direct = (ap->a_ioflag & IO_DIRECT) != 0 || vibefs_is_cio(vp);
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
		/*
		 * Past the cache, but for a piece with pages: they hold the
		 * newest data, and writing them first would wait out a
		 * freeze.
		 */
		if (direct && !vibefs_has_pages(vp, off, n)) {
			size_t got = 0;

			if (dbuf == NULL) {
				dsize = VIBEFS_NB_CHUNK;
				dbuf = kmem_alloc(dsize, KM_SLEEP);
			}
			/* A page already written may still be concluding. */
			vibefs_wb_wait(vp);
			error = vibefs_nb_coreread(vp, off, dbuf, n, &got);
			if (error == 0 && got < n)
				memset(dbuf + got, 0, n - got);
			if (error == 0)
				error = uiomove(dbuf, n, uio);
			if (error != 0)
				break;
			continue;
		}
		if (advice != UVM_ADV_RANDOM)
			vibefs_pages_ahead(vp, trunc_page(off),
			    round_page(off + (off_t)n));
		error = ubc_uiomove(&vp->v_uobj, uio, n, advice,
		    UBC_READ | UBC_PARTIALOK | UBC_VNODE_FLAGS(vp));
		if (error != 0)
			break;
	}
	if (dbuf != NULL)
		kmem_free(dbuf, dsize);
	/* A read that moved bytes and then failed is short; the error shows next. */
	if (error != 0 && uio->uio_resid < want && error != EINTR &&
	    error != ERESTART)
		error = 0;
	/* Served from the cache or not, a read counts as an access (also at the end). */
	if (error == 0 && vibefs_nb_getfile(vp, 0, &f) == 0)
		(void)vibefs_vfs_read_touch(NVFS(vp), f);
	return error;
}

/*
 * Data that goes into the inode itself (a small file): written through the
 * core at once, with no page of the range left in the cache.
 */
static int
vibefs_write_inline(struct vnode *vp, struct vibefs_cred *cr, off_t off,
    const void *buf, size_t n, unsigned ioflags, size_t *donep)
{
	const off_t unit = (off_t)vibefs_vfs_data_unit(NVFS(vp));
	const off_t lo = off - off % unit;
	const off_t hi = (off + (off_t)n + unit - 1) / unit * unit;
	struct vibefs_wb *wb = VFSTOVIBEFS(vp->v_mount)->nm_wb;
	int error;

	*donep = 0;
	/*
	 * Pages of this range, mapped or not, would be stale. No fault makes
	 * one, or takes blocks for one, until the data is written: a page
	 * read meanwhile would hold the old data, and a store would leave
	 * blocks pending under the write.
	 */
	vibefs_wb_mod_enter(wb);
	genfs_node_wrlock(vp);
	error = vibefs_pages_flush(vp, lo, hi - lo, PGO_FREE);
	if (error == 0)
		error = vibefs_nb_corewrite(vp, cr, off, buf, n, ioflags,
		    donep);
	genfs_node_unlock(vp);
	vibefs_wb_mod_exit(wb);
	return error;
}

/*
 * n bytes at off, already mapped by the core, into the pages of the file:
 * they are written behind (vibefs_wb.c). The source is kernel memory, so
 * whole pages need not be read first and the copy cannot stop in the
 * middle.
 */
static int
vibefs_write_pages(struct vnode *vp, off_t off, void *buf, size_t n)
{
	struct vibefs_vattr a;
	struct iovec iov;
	struct uio uio;
	off_t end = off + (off_t)n, size;
	int error, flags;

	iov.iov_base = buf;
	iov.iov_len = n;
	uio.uio_iov = &iov;
	uio.uio_iovcnt = 1;
	uio.uio_offset = off;
	uio.uio_resid = n;
	uio.uio_rw = UIO_WRITE;
	UIO_SETUP_SYSSPACE(&uio);
	size = vp->v_size > end ? vp->v_size : end;
	uvm_vnp_setwritesize(vp, size);
	flags = UBC_WRITE | UBC_VNODE_FLAGS(vp);
	if (((off | (off_t)n) & PAGE_MASK) == 0)
		flags |= UBC_FAULTBUSY;
	error = ubc_uiomove(&vp->v_uobj, &uio, n, UVM_ADV_NORMAL, flags);
	if (error != 0) {
		/* What the core took as mapped reads as zeros. */
		vibefs_vfs_getattr(NVFS(vp), VTOVN(vp)->vn_ic, &a);
		size = (off_t)a.va_size;
	}
	uvm_vnp_setsize(vp, size);
	return error;
}

/*
 * The pages did not take [off, off + len), already mapped: what is in them
 * is written, and the rest of the range leaves the pending state and, past
 * the old size, the file.
 */
static void
vibefs_write_undo(struct vnode *vp, off_t off, size_t len, off_t oldsize)
{
	off_t unit = (off_t)vibefs_vfs_data_unit(NVFS(vp));
	off_t lo = off - off % unit;
	off_t hi = (off + (off_t)len + unit - 1) / unit * unit;
	struct vibefs_vattr a;

	if (vibefs_pages_flush(vp, lo, hi - lo, 0) != 0)
		return;
	(void)vibefs_vfs_unmap(NVFS(vp), VTOVN(vp)->vn_ic, (uint64_t)lo,
	    (uint64_t)(hi - lo), (uint64_t)oldsize);
	vibefs_vfs_getattr(NVFS(vp), VTOVN(vp)->vn_ic, &a);
	uvm_vnp_setsize(vp, (voff_t)a.va_size);
}

/*
 * Concurrent I/O: aligned overwrites inside the file, with the vnode
 * unlocked while the data goes, so that other writers (and readers) of the
 * same file run beside them. A piece that turns out not to be an overwrite
 * of written blocks goes the usual way, under the lock. The order of two
 * writes that overlap is not defined, as for any concurrent I/O.
 */
/* The size, for an append: the attributes are large for this stack. */
static off_t __noinline
vibefs_end_of_file(struct vnode *vp)
{
	struct vibefs_vattr a;

	vibefs_vfs_getattr(NVFS(vp), VTOVN(vp)->vn_ic, &a);
	return (off_t)a.va_size;
}

/*
 * uiomove(9) from the caller; on a failure nothing counts as taken, or a
 * write of several buffers would report bytes that never reach the disk.
 */
static int
vibefs_copy_in(void *buf, size_t n, struct uio *uio)
{
	const size_t resid = uio->uio_resid;
	const off_t off = uio->uio_offset;
	int error;

	error = uiomove(buf, n, uio);
	if (error != 0) {
		uio->uio_offset = off;
		uio->uio_resid = resid;
	}
	return error;
}

/*
 * May the write at off give up the vnode lock? vn_write(9) keeps the offset
 * of a descriptor right only with that lock: a write(2), which starts at
 * that offset, has to keep it, or two of them on one descriptor would write
 * at the same place. A pwrite(2) has an offset of its own. The two look the
 * same here, so: yes only when the process has the file open for writing
 * and none of those descriptors stands at off. A write of the kernel itself
 * (no descriptor) keeps the lock too.
 */
static bool __noinline
vibefs_positional(struct vnode *vp, off_t off)
{
	filedesc_t *fdp = curlwp->l_fd;
	fdtab_t *dt;
	bool found = false;
	u_int i;

	mutex_enter(&fdp->fd_lock);
	dt = fdp->fd_dt;
	for (i = 0; i < dt->dt_nfiles; i++) {
		fdfile_t *ff = dt->dt_ff[i];
		file_t *fp = ff != NULL ? ff->ff_file : NULL;

		/*
		 * One being closed has no file here any more, but the call
		 * that uses it may be this one: keep the lock.
		 */
		if (ff != NULL && (ff->ff_refcnt & FR_CLOSING) != 0) {
			found = false;
			break;
		}
		if (fp == NULL || fp->f_type != DTYPE_VNODE ||
		    fp->f_vnode != vp || !(fp->f_flag & FWRITE))
			continue;
		found = fp->f_offset != off;
		if (!found)
			break;
	}
	mutex_exit(&fdp->fd_lock);
	return found;
}

/* Not inline: the frame of vibefs_write is on the deepest stack. */
static int __noinline
vibefs_write_concurrent(struct vnode *vp, struct uio *uio,
    struct vibefs_cred *cr, size_t *totalp)
{
	struct mount *mp = vp->v_mount;
	const off_t start = uio->uio_offset;
	const size_t all = uio->uio_resid;
	size_t bufsize = all < VIBEFS_NB_CHUNK ? all : VIBEFS_NB_CHUNK;
	uint8_t *buf;
	int error;

	error = vibefs_pages_flush(vp, start, (off_t)all, PGO_FREE);
	if (error != 0)
		return error;
	buf = kmem_alloc(bufsize, KM_SLEEP);
	/* Unmount and revoke wait for this, without the vnode lock. */
	fstrans_start(mp);
	VOP_UNLOCK(vp);
	while (error == 0 && uio->uio_resid > 0) {
		size_t n = uio->uio_resid < bufsize ? uio->uio_resid : bufsize;
		off_t off = uio->uio_offset;
		size_t done = 0;

		error = vibefs_copy_in(buf, n, uio);
		if (error != 0)
			break;
		error = vibefs_vfs_write_shared(NVFS(vp), cr, VTOVN(vp)->vn_ic,
		    (uint64_t)off, buf, n);
		if (error == 0) {
			done = n;
			/*
			 * A fault may have read the old data while it was
			 * being replaced: that page goes. Only what was
			 * written: elsewhere a page may hold a store.
			 */
			(void)vibefs_pages_flush(vp, off, (off_t)n,
			    PGO_FREE | VIBEFS_PGO_NOCLEAN);
		} else if (error == EAGAIN) {
			int tries = 0;

			(void)vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
			/* The file may have been cut meanwhile. */
			if (off > vp->v_size)
				vibefs_pages_zerotail(vp);
			do {
				error = vibefs_write_inline(vp, cr, off, buf,
				    n, 0, &done);
			} while (done == 0 &&
			    vibefs_room(mp, error, &tries));
			if (done > 0 &&
			    (uint64_t)off + done > (uint64_t)vp->v_size)
				uvm_vnp_setsize(vp, off + (off_t)done);
			VOP_UNLOCK(vp);
		}
		*totalp += done;
		if (done < n) {
			uio->uio_offset -= (off_t)(n - done);
			uio->uio_resid += (ssize_t)(n - done);
			break;
		}
	}
	(void)vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
	fstrans_done(mp);
	kmem_free(buf, bufsize);
	return error;
}

/*
 * A writer that left much dirty writes it itself: the page daemon cannot
 * (vibefs_wb_gop_write), so nothing else stops memory from filling up.
 */
static void
vibefs_write_throttle(struct vibefs_nbmount *nm, size_t n)
{
	unsigned long pages = atomic_add_long_nv(&vibefs_nb_dirtied,
	    (long)howmany(n, PAGE_SIZE));
	unsigned long limit = MIN((unsigned long)physmem / 16,
	    (256UL << 20) >> PAGE_SHIFT);

	if (pages < limit)
		return;
	if (atomic_swap_ulong(&vibefs_nb_dirtied, 0) >= limit)
		vibefs_flush_section(nm);
}

#ifdef VIBEFS_RUMP
/*
 * Under p2k the kernel of the host caches the pages and writes back whole
 * ones: an append to an append-only file arrives as a write from the start
 * of the page, with no IO_APPEND. The part the file already has is left out
 * if it is the same bytes, and refused if it is not.
 */
static int
vibefs_rump_skip_same(struct vnode *vp, struct uio *uio)
{
	struct vibefs_vattr a;
	uint8_t *buf, *old;
	size_t n, got;
	int error;

	vibefs_vfs_getattr(NVFS(vp), VTOVN(vp)->vn_ic, &a);
	if (!(a.va_flags & (VIBEFS_UF_APPEND | VIBEFS_SF_APPEND)) ||
	    (uint64_t)uio->uio_offset >= a.va_size)
		return 0;
	error = vibefs_pages_flush(vp, 0, 0, 0);
	buf = kmem_alloc(2 * PAGE_SIZE, KM_SLEEP);
	old = buf + PAGE_SIZE;
	while (error == 0 && uio->uio_resid > 0 &&
	    (uint64_t)uio->uio_offset < a.va_size) {
		off_t off = uio->uio_offset;

		n = MIN(MIN((uint64_t)PAGE_SIZE, a.va_size - (uint64_t)off),
		    uio->uio_resid);
		error = uiomove(buf, n, uio);
		if (error != 0)
			break;
		error = vibefs_nb_coreread(vp, off, old, n, &got);
		if (error == 0 && (got != n || memcmp(buf, old, n) != 0))
			error = EPERM;
	}
	kmem_free(buf, 2 * PAGE_SIZE);
	return error;
}
#endif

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
	int ioflag = ap->a_ioflag;
	struct vibefs_nbmount *nm = VFSTOVIBEFS(vp->v_mount);
	struct vibefs_nbcred nc;
	uint8_t *buf;
	size_t bufsize, done, mapped;
	size_t total = 0;
	off_t start;
	off_t oldsize;
	bool cio, direct;
	unsigned ioflags = 0;
	int error = 0, inlined;

	if (vp->v_type == VDIR)
		return EISDIR;
	if (vp->v_type != VREG)
		return EIO;
	if (uio->uio_resid == 0)
		return 0;
	if (vp->v_mount->mnt_flag & MNT_SYNCHRONOUS)
		ioflag |= IO_SYNC;
	if (ioflag & IO_APPEND) {
		ioflags |= VIBEFS_IO_APPEND;
		uio->uio_offset = vibefs_end_of_file(vp);
	}
	if (uio->uio_offset < 0)
		return EINVAL;
#ifdef VIBEFS_RUMP
	if (!(ioflag & IO_APPEND)) {
		error = vibefs_rump_skip_same(vp, uio);
		if (error != 0 || uio->uio_resid == 0)
			return error;
	}
#endif
	start = uio->uio_offset;

	vibefs_nb_cred(ap->a_cred, &nc);
	bufsize = uio->uio_resid < VIBEFS_NB_CHUNK ? uio->uio_resid :
	    VIBEFS_NB_CHUNK;
	cio = vibefs_is_cio(vp);
	direct = cio || (ioflag & IO_DIRECT) != 0;
	if (cio && !(ioflag & IO_APPEND) &&
	    ((uio->uio_offset | (off_t)uio->uio_resid) & PAGE_MASK) == 0 &&
	    uio->uio_offset <= vp->v_size &&
	    (uint64_t)uio->uio_resid <=
	    (uint64_t)(vp->v_size - uio->uio_offset) &&
	    vibefs_positional(vp, uio->uio_offset)) {
		error = vibefs_write_concurrent(vp, uio, &nc.nc_cred, &total);
		buf = NULL;
		goto written;
	}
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
		error = vibefs_copy_in(buf, n, uio);
		if (error != 0)
			break;
		done = 0;
		/*
		 * Direct: as an inline file, past the cache. Else blocks and
		 * size first: ENOSPC shows here.
		 */
		oldsize = vp->v_size;
		if (direct) {
			mapped = n;
			inlined = 1;
			error = 0;
		} else
			error = vibefs_vfs_map(NVFS(vp), &nc.nc_cred,
			    VTOVN(vp)->vn_ic, (uint64_t)off, n, &mapped,
			    &inlined);
		if (error == 0 && inlined) {
			int tries = 0;

			do {
				error = vibefs_write_inline(vp, &nc.nc_cred,
				    off, buf, n, ioflags, &done);
			} while (done == 0 &&
			    vibefs_room(vp->v_mount, error, &tries));
		} else if (!inlined) {
			if (mapped > 0) {
				int e = vibefs_write_pages(vp, off, buf,
				    mapped);

				if (e == 0)
					done = mapped;
				else
					vibefs_write_undo(vp, off, mapped,
					    oldsize);
				if (error == 0)
					error = e;
			}
			/*
			 * The end of the disk: a map reserves for the worst
			 * case what a write that waits does not need. What
			 * did not fit goes that way, once nothing of the
			 * file is pending, and it says why it stops.
			 */
			if ((error == 0 || error == ENOSPC) &&
			    done == mapped && done < n) {
				size_t rest = 0;

				if (done > 0 && (uint64_t)off + done >
				    (uint64_t)vp->v_size)
					uvm_vnp_setsize(vp, off + (off_t)done);
				/* What others have pending takes room. */
				if (vibefs_vfs_reserved(NVFS(vp)) != 0)
					vibefs_flush_section(nm);
				error = vibefs_pages_flush(vp, 0, 0, 0);
				if (error == 0)
					error = vibefs_write_inline(vp,
					    &nc.nc_cred, off + (off_t)done,
					    buf + done, n - done, ioflags,
					    &rest);
				done += rest;
			}
		}
		if (done < n) {
			/* Give back what was taken from the caller. */
			uio->uio_offset -= (off_t)(n - done);
			uio->uio_resid += (ssize_t)(n - done);
		}
		if (done > 0) {
			total += done;
			if ((uint64_t)off + done > (uint64_t)vp->v_size)
				uvm_vnp_setsize(vp, off + (off_t)done);
			/* A MiB finished: it goes to the disk now. */
			if (!direct &&
			    (off >> 20) != ((off + (off_t)done) >> 20) &&
			    !vibefs_wb_draining(nm->nm_wb)) {
				rw_enter(vp->v_uobj.vmobjlock, RW_WRITER);
				(void)VOP_PUTPAGES(vp,
				    trunc_page(off & ~(off_t)0xfffff),
				    (off + (off_t)done) & ~(off_t)0xfffff,
				    PGO_CLEANIT);
			}
			if (!direct)
				vibefs_write_throttle(nm, done);
		}
		if (error != 0 || done < n)
			break;
	}
written:
	if (buf != NULL)
		kmem_free(buf, bufsize);
	/*
	 * Fewer bytes than asked are a short write; the error shows next. Not
	 * when the disk is full: there the error goes now, with the bytes that
	 * were moved kept, as FFS does, because the programs of this system
	 * (cp(1) among them) take a short write for an error and report an
	 * errno that is not the one of the write.
	 */
	if (total > 0 && error != ENOSPC)
		error = 0;
	/* On stable storage before O_SYNC, O_DSYNC or -o sync return. */
	if (total > 0 && (ioflag & (IO_SYNC | IO_DSYNC))) {
		int e;

		vibefs_wb_mod_enter(nm->nm_wb);
		vibefs_wb_wait(vp);
		rw_enter(vp->v_uobj.vmobjlock, RW_WRITER);
		e = VOP_PUTPAGES(vp, trunc_page(start),
		    round_page(start + (off_t)total), PGO_CLEANIT | PGO_SYNCIO);
		vibefs_wb_wait(vp);
		vibefs_wb_mod_exit(nm->nm_wb);
		if (e == 0)
			e = vibefs_vfs_data_error(NVFS(vp));
		if (e == 0)
			e = vibefs_vfs_fsync(NVFS(vp), NULL);
		if (e != 0)
			error = e;
	}
	return error;
}

/*
 * Pages. VOP_GETPAGES reads pages through the core, a run at a time (the zeros past the
 * end are made here); the pages are written back by genfs_putpages and
 * this layer's gop_write, which never writes past the end of the file.
 */
#ifndef VIBEFS_RUMP
/*
 * The first store through a mapping into pages that may have no blocks: the
 * core gives them the blocks and reserves what recording the data takes,
 * here, so that a full disk is an error of the store (a signal) and not
 * data lost later. A modify section; the pages are read and busy before the
 * map, and become writable only if all of them were mapped.
 */
static int
vibefs_getpages_store(struct vnode *vp, struct vm_page **pgs, int *npagesp,
    off_t origoffset)
{
	struct vibefs_nbmount *nm = VFSTOVIBEFS(vp->v_mount);
	struct uvm_object *uobj = &vp->v_uobj;
	struct vibefs_nbcred nc;
	int i, error, npages, inlined, tries = 0;
	size_t len, done, mapped;

	vibefs_write_throttle(nm, (size_t)*npagesp << PAGE_SHIFT);
	vibefs_nb_cred(kauth_cred_get(), &nc);
again:
	vibefs_wb_mod_enter(nm->nm_wb);
	genfs_node_rdlock(vp);
	/* Under the node lock the file is not cut. */
	npages = *npagesp;
	if (origoffset >= (off_t)round_page(vp->v_size)) {
		genfs_node_unlock(vp);
		vibefs_wb_mod_exit(nm->nm_wb);
		return EINVAL;
	}
	if (npages > (int)((round_page(vp->v_size) - origoffset) >>
	    PAGE_SHIFT))
		npages = (int)((round_page(vp->v_size) - origoffset) >>
		    PAGE_SHIFT);
	rw_enter(uobj->vmobjlock, RW_WRITER);
	uvn_findpages(uobj, origoffset, &npages, pgs, NULL, UFP_ALL);
	rw_exit(uobj->vmobjlock);
	error = vibefs_pages_fillruns(vp, pgs, npages, origoffset);
	rw_enter(uobj->vmobjlock, RW_WRITER);
	vibefs_pages_done(pgs, npages, error, false);
	rw_exit(uobj->vmobjlock);
	len = (size_t)npages << PAGE_SHIFT;
	if ((off_t)len > vp->v_size - origoffset)
		len = (size_t)(vp->v_size - origoffset);
	for (done = 0; error == 0 && done < len; done += mapped) {
		error = vibefs_vfs_map(NVFS(vp), &nc.nc_cred, VTOVN(vp)->vn_ic,
		    (uint64_t)origoffset + done, len - done, &mapped,
		    &inlined);
		if (error == 0 && mapped == 0)
			error = EIO;
		if (error != 0 || inlined)
			break;
	}
	rw_enter(uobj->vmobjlock, RW_WRITER);
	if (error == 0) {
		for (i = 0; i < npages; i++) {
			pgs[i]->flags &= ~PG_RDONLY;
			uvm_pagemarkdirty(pgs[i], UVM_PAGE_STATUS_DIRTY);
		}
		*npagesp = npages;
	} else
		uvm_page_unbusy(pgs, npages);
	rw_exit(uobj->vmobjlock);
	genfs_node_unlock(vp);
	vibefs_wb_mod_exit(nm->nm_wb);
	/* Room that pending data holds: with no page busy. */
	if (vibefs_room(vp->v_mount, error, &tries))
		goto again;
	return error;
}
#endif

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
	const bool overwrite = (ap->a_flags & PGO_OVERWRITE) != 0;
	off_t limit;
	int i, error = 0, npages;

	/*
	 * PGO_LOCKED (a fault looking at the neighbours of the page): whatever
	 * is in memory, with the object lock held, and the pages NOT busy
	 * (UFP_NOBUSY: the caller never unbusies these, and a page left busy
	 * would block every later user of it, the page writer included).
	 */
	if (ap->a_flags & PGO_LOCKED) {
		npages = *ap->a_count;
		if (!genfs_node_rdtrylock(vp))
			return EBUSY;
		i = uvn_findpages(uobj, origoffset, &npages, ap->a_m, NULL,
		    UFP_NOWAIT | UFP_NOALLOC | UFP_NOBUSY |
		    (memwrite ? UFP_NORDONLY : 0));
		genfs_node_unlock(vp);
		if (i == 0)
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
	/* write(2) makes the file longer: the size it is going to have. */
	limit = (ap->a_flags & PGO_PASTEOF) != 0 &&
	    vp->v_writesize > vp->v_size ? vp->v_writesize : vp->v_size;
	if (origoffset + (ap->a_centeridx << PAGE_SHIFT) >=
	    round_page(limit)) {
		rw_exit(uobj->vmobjlock);
		return EINVAL;
	}
	if ((ap->a_flags & PGO_SYNCIO) == 0) {
		rw_exit(uobj->vmobjlock);
		return 0;
	}
#ifndef VIBEFS_RUMP	/* no mappings through p2k, and its ubc says less */
	if (memwrite && (ap->a_flags &
	    (PGO_NOBLOCKALLOC | PGO_PASTEOF | PGO_OVERWRITE)) == 0) {
		rw_exit(uobj->vmobjlock);
		error = vibefs_getpages_store(vp, pgs, ap->a_count,
		    origoffset);
		return error;
	}
#endif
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
	rw_exit(uobj->vmobjlock);
	genfs_node_rdlock(vp);
	rw_enter(uobj->vmobjlock, RW_WRITER);
	uvn_findpages(uobj, origoffset, &npages, pgs, NULL, UFP_ALL);
	*ap->a_count = npages;
	rw_exit(uobj->vmobjlock);
	/* Whole pages about to be written over are not read. */
	if (!overwrite)
		error = vibefs_pages_fillruns(vp, pgs, npages, origoffset);
	rw_enter(uobj->vmobjlock, RW_WRITER);
	vibefs_pages_done(pgs, npages, error, memwrite);
	if (memwrite && error == 0)
		for (i = 0; i < npages; i++)
			pgs[i]->flags &= ~PG_RDONLY;
	if (overwrite)
		for (i = 0; i < npages; i++)
			uvm_pagemarkdirty(pgs[i], UVM_PAGE_STATUS_DIRTY);
	if (error != 0)
		uvm_page_unbusy(pgs, npages);
	rw_exit(uobj->vmobjlock);
	genfs_node_unlock(vp);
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
	int tries = 0;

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
	do {
		error = vibefs_vfs_fallocate(NVFS(vp), &nc.nc_cred, wf,
		    (int64_t)ap->a_pos, (int64_t)ap->a_len, 0);
	} while (vibefs_room(vp->v_mount, error, &tries));
	if (error != 0)
		return error;
	vibefs_vfs_getattr(NVFS(vp), VTOVN(vp)->vn_ic, &a);
	if (a.va_size > (uint64_t)vp->v_size)
		uvm_vnp_setsize(vp, (voff_t)a.va_size);
	return 0;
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
	struct vibefs_wb *wb = VFSTOVIBEFS(vp->v_mount)->nm_wb;
	off_t pos = ap->a_pos, len = ap->a_len, unit, lo, hi;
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
	unit = (off_t)vibefs_vfs_data_unit(NVFS(vp));
	lo = pos - pos % unit;
	hi = pos + len;
	hi = hi > VIBEFS_NB_OFFMAX - unit ? 0 : ((hi + unit - 1) / unit) * unit;
	vibefs_nb_cred(kauth_cred_get(), &nc);
	/* As a cut: no page of the range is there while the blocks leave. */
	vibefs_wb_mod_enter(wb);
	genfs_node_wrlock(vp);
	error = vibefs_pages_flush(vp, lo, hi == 0 ? 0 : hi - lo, PGO_FREE);
	if (error == 0)
		error = vibefs_vfs_fallocate(NVFS(vp), &nc.nc_cred, wf,
		    (int64_t)pos, (int64_t)len, VIBEFS_FALLOC_PUNCH_HOLE);
	genfs_node_unlock(vp);
	vibefs_wb_mod_exit(wb);
	return error;
}

const struct genfs_ops vibefs_genfsops = {
	.gop_size = genfs_size,
	.gop_write = vibefs_wb_gop_write,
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
	struct vibefs_wb *wb;
	int error = 0, pflags;

	/*
	 * The syncer does not wait for a thaw: it serves every file system.
	 * What a mapping changed stays in its pages.
	 */
	wb = VFSTOVIBEFS(vp->v_mount)->nm_wb;
	if ((flags & FSYNC_LAZY) &&
	    (vibefs_mount_frozen(vibefs_vfs_mount_of(NVFS(vp))) ||
	    vibefs_wb_stopped(wb)))
		return 0;
	if (!(flags & FSYNC_LAZY))
		vibefs_wb_running_wait(wb);

	if (vp->v_type == VREG) {
		pflags = PGO_CLEANIT;
		if (flags & FSYNC_WAIT)
			pflags |= PGO_SYNCIO;
		if (ap->a_offhi == 0)
			pflags |= PGO_ALLPAGES;
		if (flags & FSYNC_WAIT) {
			vibefs_wb_mod_enter(wb);
			vibefs_wb_wait(vp);
		}
		rw_enter(uobj->vmobjlock, RW_WRITER);
		error = VOP_PUTPAGES(vp, trunc_page(ap->a_offlo),
		    ap->a_offhi == 0 ? 0 : round_page(ap->a_offhi), pflags);
		if (flags & FSYNC_WAIT) {
			vibefs_wb_wait(vp);
			vibefs_wb_mod_exit(wb);
		}
		if (error != 0)
			return error;
	}
	/* Data that was lost is told before anything else. */
	error = vibefs_vfs_data_error(NVFS(vp));
	if (error != 0)
		return error;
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
		if (vp->v_type == VREG) {
			/* A write under way ends before the blocks go. */
			(void)vibefs_pages_flush(vp, 0, 0,
			    PGO_FREE | VIBEFS_PGO_NOCLEAN);
			uvm_vnp_setsize(vp, 0);
			vibefs_vfs_forget(NVFS(vp), VTOVN(vp)->vn_ic);
		}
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
	if (vp->v_type == VREG) {
		/* Every write of it has ended; what never came is left. */
		vibefs_wb_wait(vp);
		vibefs_vfs_forget(vfs, vn->vn_ic);
	}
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
	{ &vop_ioctl_desc,		vibefs_ioctl },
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
