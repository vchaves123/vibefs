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
 * Write-behind of file data on NetBSD (docs/arquitetura.md, "Caminho de
 * escrita com cache"): the pages of a file go to the disk through
 * vibefs_wb_gop_write without waiting, and a thread concludes each request
 * in the core before its pages are released, so a page whose writeback is
 * over is on the disk and in the map.
 *
 * Stopping (a freeze, a region copy) has two phases: first no new "modify
 * section" begins and the lazy writes are refused, and the sections under
 * way are waited for; then no write is sent at all, and the ones in flight
 * are waited for. A modify section wraps what changes blocks of a file from
 * the VFS side (truncate, punch): entered with no page and no lock of the
 * core, so nothing inside it can meet a frozen file system.
 *
 * wb_lock is a leaf: nothing else is taken under it. A request is waited for
 * with no busy page of the caller and outside the gate of the core.
 */

#include <sys/cdefs.h>

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/types.h>
#include <sys/atomic.h>
#include <sys/buf.h>
#include <sys/condvar.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/queue.h>
#include <sys/workqueue.h>

#include <miscfs/genfs/genfs.h>

#include <uvm/uvm.h>
#include <uvm/uvm_page.h>
#include <uvm/uvm_pager.h>

#include "vibefs_nb.h"
#include "vibefs_fsread.h"
#include "vibefs_mount.h"

struct vibefs_wb {
	struct vibefs_nbmount *wb_nm;
	kmutex_t	wb_lock;
	kcondvar_t	wb_cv;
	unsigned	wb_stop;	/* stops under way: phase A on */
	unsigned	wb_closed;	/* stops in phase B */
	unsigned	wb_mod;		/* modify sections */
	LIST_HEAD(, wb_req) wb_reqs;	/* in flight */
	struct workqueue *wb_done;
	unsigned	wb_drain;	/* flushes of the whole mount under way */
	uint32_t	wb_unit;	/* bytes of a data block */
	uint8_t		*wb_zero;	/* one data block of zeros */
};

/* One GOP_WRITE. */
struct wb_req {
	struct work	r_work;		/* first */
	LIST_ENTRY(wb_req) r_link;
	struct vibefs_wb *r_wb;
	struct vnode	*r_vp;
	struct buf	*r_bp;		/* of the pages */
	uint64_t	r_ustart, r_uend;	/* data blocks held */
	uint64_t	r_cend;		/* what to conclude ends here */
	int		r_wanted;	/* there is data to write */
	uint8_t		*r_bounce;	/* the page at the end of the file */
	unsigned	r_refs;		/* pieces in flight, and the sender */
	unsigned	r_error;	/* of the writes: the first one */
	int		r_sent;
};

/*
 * A write of pieces ended. May run in a soft interrupt: it records and, the
 * last one, hands the request to the thread.
 */
static void
wb_piece_done(void *arg, int error)
{
	struct wb_req *r = arg;

	if (error != 0)
		(void)atomic_cas_uint(&r->r_error, 0, (unsigned)error);
	membar_release();
	if (atomic_dec_uint_nv(&r->r_refs) == 0) {
		membar_acquire();
		workqueue_enqueue(r->r_wb->wb_done, &r->r_work, NULL);
	}
}

/*
 * The pages of a write are given back with its result. The kernel takes
 * their writeback mark off and, for ENOMEM, makes them dirty again; the
 * version of a rump kernel does neither.
 */
static void
wb_pages_result(struct vm_page **pgs, int npages, int error)
{
#ifdef VIBEFS_RUMP
	struct uvm_object *uobj = pgs[0]->uobject;
	int i;

	rw_enter(uobj->vmobjlock, RW_WRITER);
	for (i = 0; i < npages; i++) {
		uvm_obj_page_clear_writeback(pgs[i]);
		if (error == ENOMEM)
			uvm_pagemarkdirty(pgs[i], UVM_PAGE_STATUS_DIRTY);
	}
	rw_exit(uobj->vmobjlock);
#else
	(void)pgs;
	(void)npages;
	(void)error;
#endif
}

/*
 * Waits for the data blocks of the request to be free, and takes them. A
 * lazy write does not wait for a thaw: false, and nothing is taken.
 */
static bool
wb_data_enter(struct vibefs_wb *wb, struct wb_req *r, bool lazy)
{
	struct wb_req *o;

	mutex_enter(&wb->wb_lock);
again:
	if (lazy && wb->wb_stop != 0) {
		mutex_exit(&wb->wb_lock);
		return false;
	}
	if (wb->wb_closed != 0) {
		cv_wait(&wb->wb_cv, &wb->wb_lock);
		goto again;
	}
	LIST_FOREACH(o, &wb->wb_reqs, r_link) {
		if (o->r_vp == r->r_vp && o->r_ustart < r->r_uend &&
		    r->r_ustart < o->r_uend) {
			cv_wait(&wb->wb_cv, &wb->wb_lock);
			goto again;
		}
	}
	LIST_INSERT_HEAD(&wb->wb_reqs, r, r_link);
	mutex_exit(&wb->wb_lock);
	return true;
}

/* Ends a request: conclude, then the pages. */
static void
wb_finish(struct wb_req *r)
{
	struct vibefs_wb *wb = r->r_wb;
	struct vibefs_vfs *vfs = wb->wb_nm->nm_vfs;
	struct vnode *vp = r->r_vp;
	int error = (int)r->r_error, e;

	if (r->r_sent) {
		for (;;) {
			e = vibefs_vfs_conclude(vfs, VTOVN(vp)->vn_ic,
			    r->r_ustart, r->r_cend - r->r_ustart, error);
			if (e != ENOMEM)
				break;
			kpause("vibefsmem", false, 1, NULL);
		}
		if (error == 0)
			error = e;
	} else if (r->r_wanted && error != 0 && error != ENOMEM) {
		/*
		 * Nothing whole was sent, and these pages will not come
		 * again: the loss is remembered for fsync and close.
		 */
		while (vibefs_vfs_lose(vfs, VTOVN(vp)->vn_ic, r->r_ustart,
		    r->r_uend - r->r_ustart, error) == ENOMEM)
			kpause("vibefsmem", false, 1, NULL);
	}
	if (r->r_bounce != NULL)
		kmem_free(r->r_bounce, PAGE_SIZE);
	r->r_bp->b_error = error;
#ifdef VIBEFS_RUMP
	for (e = 0; e < r->r_bp->b_bufsize >> PAGE_SHIFT; e++) {
		struct vm_page *pg = uvm_pageratop(
		    (vaddr_t)r->r_bp->b_data + ((vaddr_t)e << PAGE_SHIFT));

		wb_pages_result(&pg, 1, error);
	}
#endif
	uvm_aio_aiodone(r->r_bp);

	mutex_enter(&wb->wb_lock);
	LIST_REMOVE(r, r_link);
	cv_broadcast(&wb->wb_cv);
	mutex_exit(&wb->wb_lock);
	kmem_free(r, sizeof(*r));
}

static void
wb_worker(struct work *wk, void *arg)
{
	(void)arg;
	wb_finish((struct wb_req *)wk);
}

/* n blocks at addr from buf, one request if they are one piece. */
static int
wb_send(struct wb_req *r, struct vibefs_fs *fs, vibefs_baddr_t addr,
    uint32_t n, const uint8_t *buf)
{
	uint32_t i;
	int error;

	atomic_inc_uint(&r->r_refs);
	error = vibefs_fs_write_async(fs, addr, n, buf, wb_piece_done, r);
	if (error == 0)
		return 0;
	atomic_dec_uint(&r->r_refs);
	if (error != EAGAIN)
		return error;
	for (i = 0; i < n; i++) {
		atomic_inc_uint(&r->r_refs);
		error = vibefs_fs_write_async(fs, addr + i, 1,
		    buf + (size_t)i * VIBEFS_META_SIZE, wb_piece_done, r);
		if (error != 0) {
			atomic_dec_uint(&r->r_refs);
			return error;
		}
	}
	return 0;
}

/* Zeros for [from, to) of one data block, at block address addr. */
static int
wb_send_zeros(struct wb_req *r, struct vibefs_fs *fs, vibefs_baddr_t addr,
    uint64_t from, uint64_t to)
{
	if (from >= to)
		return 0;
	return wb_send(r, fs, addr, (uint32_t)((to - from) / VIBEFS_META_SIZE),
	    r->r_wb->wb_zero);
}

/*
 * Sends [off, off + len) of the file: the first whole bytes are at p, the
 * rest (the end of the file) at tail. Blocks that are unwritten are written
 * whole, in this one request, with zeros around what there is.
 */
static int
wb_send_range(struct wb_req *r, uint64_t off, const uint8_t *p, size_t whole,
    const uint8_t *tail, size_t len)
{
	struct vibefs_wb *wb = r->r_wb;
	struct vibefs_fs *fs = vibefs_vfs_mount_of(wb->wb_nm->nm_vfs)->mnt_fs;
	struct vibefs_ic *ic = VTOVN(r->r_vp)->vn_ic;
	uint64_t pos = off, end = off + len, stop, ustart;
	const uint8_t *src;
	vibefs_baddr_t addr;
	uint32_t n, flags;
	int error;

	while (pos < end) {
		error = vibefs_ic_bmap(ic, pos / VIBEFS_META_SIZE, &addr, &n,
		    &flags);
		if (error != 0)
			return error;
		stop = pos + (uint64_t)n * VIBEFS_META_SIZE;
		if (stop > end)
			stop = end;
		if (pos < off + whole) {
			if (stop > off + whole)
				stop = off + whole;
			src = p + (pos - off);
		} else
			src = tail + (pos - off - whole);
		/* An extent begins at a data block: this is the start only. */
		if ((flags & VIBEFS_EXT_UNWRITTEN) && pos == off) {
			ustart = rounddown2(pos, (uint64_t)wb->wb_unit);
			error = wb_send_zeros(r, fs,
			    addr - (pos - ustart) / VIBEFS_META_SIZE, ustart,
			    pos);
			if (error != 0)
				return error;
		}
		error = wb_send(r, fs, addr,
		    (uint32_t)((stop - pos) / VIBEFS_META_SIZE), src);
		if (error != 0)
			return error;
		/* And ends at one: only the end of the range is inside. */
		if ((flags & VIBEFS_EXT_UNWRITTEN) && stop == end) {
			error = wb_send_zeros(r, fs,
			    addr + (stop - pos) / VIBEFS_META_SIZE, stop,
			    roundup2(stop, (uint64_t)wb->wb_unit));
			if (error != 0)
				return error;
		}
		r->r_sent = 1;
		pos = stop;
	}
	return 0;
}

int
vibefs_wb_gop_write(struct vnode *vp, struct vm_page **pgs, int npages,
    int flags)
{
	struct vibefs_nbmount *nm = VFSTOVIBEFS(vp->v_mount);
	struct vibefs_wb *wb = nm->nm_wb;
	struct vibefs_ic *ic = VTOVN(vp)->vn_ic;
	const off_t off = pgs[0]->offset;
	const size_t len = (size_t)npages << PAGE_SHIFT;
	const bool lazy = (flags & (PGO_SYNCIO | PGO_FREE | PGO_RECLAIM)) == 0;
	struct vibefs_vattr a;
	struct wb_req *r;
	struct buf *bp;
	uint64_t size, send, whole, mapend;
	size_t n, mapped;
	const uint8_t *p;
	vaddr_t kva;
	bool stopping, stored;
	int error = 0, inlined = 0;

	mutex_enter(&wb->wb_lock);
	stopping = wb->wb_stop != 0;
	mutex_exit(&wb->wb_lock);
	/*
	 * The page daemon may not wait for memory or for a lock that someone
	 * who waits for memory holds, and a write does both; and nobody who
	 * only tidies up waits for a thaw. ENOMEM says "try again later":
	 * the pages stay dirty.
	 */
	if ((lazy && stopping)
#ifndef _RUMPKERNEL	/* a rump kernel has no page daemon of its own */
	    || curlwp == uvm.pagedaemon_lwp
#endif
	    ) {
		wb_pages_result(pgs, npages, ENOMEM);
		uvm_aio_aiodone_pages(pgs, npages, true, ENOMEM);
		return ENOMEM;
	}

	/* Counted before anything sleeps: PGO_SYNCIO waits for this. */
	mutex_enter(vp->v_interlock);
	vp->v_numoutput++;
	mutex_exit(vp->v_interlock);

	r = kmem_zalloc(sizeof(*r), KM_SLEEP);
	r->r_wb = wb;
	r->r_vp = vp;
	r->r_refs = 1;
	r->r_ustart = rounddown2((uint64_t)off, (uint64_t)wb->wb_unit);
	r->r_uend = roundup2((uint64_t)off + len, (uint64_t)wb->wb_unit);
	if (!wb_data_enter(wb, r, lazy)) {
		/* A stop began since the check above. */
		kmem_free(r, sizeof(*r));
		mutex_enter(vp->v_interlock);
		if (--vp->v_numoutput == 0)
			cv_broadcast(&vp->v_cv);
		mutex_exit(vp->v_interlock);
		wb_pages_result(pgs, npages, ENOMEM);
		uvm_aio_aiodone_pages(pgs, npages, true, ENOMEM);
		return ENOMEM;
	}

	kva = uvm_pagermapin(pgs, npages,
	    UVMPAGER_MAPIN_WRITE | UVMPAGER_MAPIN_WAITOK);
	bp = getiobuf(vp, true);
	bp->b_cflags |= BC_BUSY | BC_AGE;
	bp->b_lblkno = off >> vp->v_mount->mnt_fs_bshift;
	bp->b_data = (void *)kva;
	bp->b_bcount = bp->b_bufsize = (int)len;
	bp->b_resid = 0;
	r->r_bp = bp;

	/*
	 * Never past the end of the file: a cut may be under way, and the
	 * last page is partial (the page itself is not touched: a mapping
	 * may be storing into it; its end goes to the disk as zeros).
	 */
	vibefs_vfs_getattr(nm->nm_vfs, ic, &a);
	size = MIN((uint64_t)vp->v_writesize, a.va_size);
	n = (uint64_t)off >= size ? 0 : (size_t)MIN(size - off, (uint64_t)len);
	if (n == 0)
		goto out;
	mapend = (uint64_t)off + n;
	r->r_wanted = 1;
	/* As genfs does: a file mapped for writing may have been stored into. */
	mutex_enter(vp->v_interlock);
	stored = (vp->v_iflag & VI_WRMAP) != 0;
	mutex_exit(vp->v_interlock);
	error = vibefs_vfs_remap(nm->nm_vfs, ic, (uint64_t)off, n, stored,
	    &mapped, &inlined);
	if (error == 0 && mapped < n)
		error = ENOSPC;
	if (error != 0)
		goto out;
	if (inlined) {
		/* The data is in the inode: through the journal. */
		size_t done = 0;
		struct vibefs_nbcred nc;

		vibefs_nb_cred(kauth_cred_get(), &nc);
		nc.nc_cred.vc_super = 1;
		error = vibefs_nb_corewrite(vp, &nc.nc_cred, off,
		    (const void *)kva, n, 0, &done);
		goto out;
	}
	/* The data blocks are concluded whole. */
	r->r_cend = roundup2(mapend, (uint64_t)wb->wb_unit);
	send = roundup2((uint64_t)n, (uint64_t)VIBEFS_META_SIZE);
	whole = rounddown2((uint64_t)n, (uint64_t)PAGE_SIZE);
	p = (const uint8_t *)kva;
	if (n != whole) {
		r->r_bounce = kmem_zalloc(PAGE_SIZE, KM_SLEEP);
		memcpy(r->r_bounce, p + whole, n - whole);
	}
	error = wb_send_range(r, (uint64_t)off, p, (size_t)whole, r->r_bounce,
	    (size_t)send);
out:
	if (error != 0)
		(void)atomic_cas_uint(&r->r_error, 0, (unsigned)error);
	wb_piece_done(r, 0);
	return error;
}

void
vibefs_wb_wait(struct vnode *vp)
{
	struct uvm_object *uobj = &vp->v_uobj;
	bool clean;

	for (;;) {
		rw_enter(uobj->vmobjlock, RW_READER);
		clean = uvm_obj_nowriteback_p(uobj);
		rw_exit(uobj->vmobjlock);
		if (clean)
			return;
		kpause("vibefswb", false, 1, NULL);
	}
}

void
vibefs_wb_drain(struct vibefs_wb *wb, int delta)
{
	atomic_add_int(&wb->wb_drain, delta);
}

bool
vibefs_wb_draining(struct vibefs_wb *wb)
{
	return atomic_load_relaxed(&wb->wb_drain) != 0;
}

void
vibefs_wb_running_wait(struct vibefs_wb *wb)
{
	mutex_enter(&wb->wb_lock);
	while (wb->wb_stop != 0)
		cv_wait(&wb->wb_cv, &wb->wb_lock);
	mutex_exit(&wb->wb_lock);
}

bool
vibefs_wb_stopped(struct vibefs_wb *wb)
{
	bool stopped;

	mutex_enter(&wb->wb_lock);
	stopped = wb->wb_stop != 0;
	mutex_exit(&wb->wb_lock);
	return stopped;
}

void
vibefs_wb_mod_enter(struct vibefs_wb *wb)
{
	mutex_enter(&wb->wb_lock);
	while (wb->wb_stop != 0)
		cv_wait(&wb->wb_cv, &wb->wb_lock);
	wb->wb_mod++;
	mutex_exit(&wb->wb_lock);
}

void
vibefs_wb_mod_exit(struct vibefs_wb *wb)
{
	mutex_enter(&wb->wb_lock);
	KASSERT(wb->wb_mod > 0);
	wb->wb_mod--;
	cv_broadcast(&wb->wb_cv);
	mutex_exit(&wb->wb_lock);
}

/* The hooks of the core (vibefs_mount_set_data_hooks). */
static void
wb_stop(void *arg)
{
	struct vibefs_wb *wb = arg;

	mutex_enter(&wb->wb_lock);
	wb->wb_stop++;
	while (wb->wb_mod != 0)
		cv_wait(&wb->wb_cv, &wb->wb_lock);
	wb->wb_closed++;
	while (!LIST_EMPTY(&wb->wb_reqs))
		cv_wait(&wb->wb_cv, &wb->wb_lock);
	mutex_exit(&wb->wb_lock);
}

static void
wb_resume(void *arg)
{
	struct vibefs_wb *wb = arg;

	mutex_enter(&wb->wb_lock);
	KASSERT(wb->wb_stop > 0 && wb->wb_closed > 0);
	wb->wb_stop--;
	wb->wb_closed--;
	cv_broadcast(&wb->wb_cv);
	mutex_exit(&wb->wb_lock);
}

static int
wb_flush(void *arg)
{
	struct vibefs_wb *wb = arg;

	int error = vibefs_nb_flush_all(wb->wb_nm);

	/* Data already lost to a full disk does not stop a freeze. */
	return error == ENOSPC ? 0 : error;
}

int
vibefs_wb_create(struct vibefs_nbmount *nm)
{
	struct vibefs_wb *wb;
	int error;

	wb = kmem_zalloc(sizeof(*wb), KM_SLEEP);
	wb->wb_nm = nm;
	wb->wb_unit = vibefs_vfs_data_unit(nm->nm_vfs);
	mutex_init(&wb->wb_lock, MUTEX_DEFAULT, IPL_NONE);
	cv_init(&wb->wb_cv, "vibefswb");
	LIST_INIT(&wb->wb_reqs);
	error = workqueue_create(&wb->wb_done, "vibefsdone", wb_worker, NULL,
	    PRI_BIO, IPL_BIO, WQ_MPSAFE);
	if (error != 0) {
		cv_destroy(&wb->wb_cv);
		mutex_destroy(&wb->wb_lock);
		kmem_free(wb, sizeof(*wb));
		return error;
	}
	wb->wb_zero = kmem_zalloc(wb->wb_unit, KM_SLEEP);
	nm->nm_wb = wb;
	vibefs_mount_set_data_hooks(vibefs_vfs_mount_of(nm->nm_vfs), wb_flush,
	    wb_stop, wb_resume, wb);
	return 0;
}

/* After the core is unmounted: nothing is in flight and no hook is called. */
void
vibefs_wb_destroy(struct vibefs_nbmount *nm)
{
	struct vibefs_wb *wb = nm->nm_wb;

	if (wb == NULL)
		return;
	nm->nm_wb = NULL;
	KASSERT(LIST_EMPTY(&wb->wb_reqs));
	workqueue_destroy(wb->wb_done);
	kmem_free(wb->wb_zero, wb->wb_unit);
	cv_destroy(&wb->wb_cv);
	mutex_destroy(&wb->wb_lock);
	kmem_free(wb, sizeof(*wb));
}
