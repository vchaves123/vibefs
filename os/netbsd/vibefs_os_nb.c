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
 * The OS interface of the core (core/vibefs_os.h) for the NetBSD kernel
 * and for rump: memory, locks, threads, time, random bytes, messages and
 * block devices, with the APIs of NetBSD 11 (kmem(9), mutex(9), rwlock(9),
 * condvar(9), kthread(9), cprng(9) and the vnode interface).
 *
 * Block devices. A disk is a vnode, the block device (VBLK) of a disk, a
 * partition or a wedge, or a regular file (an image). All I/O goes through
 * vn_rdwr on that vnode, so a block device is read and written through the
 * buffer cache, as the FFS does. A write is synchronous (IO_SYNC), so its
 * error, and a failure of the medium, come back to the core at once; the
 * flush then asks the disk to empty its own cache (DIOCCACHESYNC).
 */

#include <sys/cdefs.h>

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/types.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/cprng.h>
#include <sys/device.h>
#include <sys/disk.h>
#include <sys/disklabel.h>
#include <sys/dkio.h>
#include <sys/kernel.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/stdarg.h>
#include <sys/time.h>
#include <sys/vnode.h>
#include <sys/atomic.h>

#include <miscfs/specfs/specdev.h>
#ifndef VIBEFS_RUMP
#include <net/zlib.h>		/* the softc of vnd(4) has a z_stream */
#include <dev/vndvar.h>
#endif
#include <sys/cpu.h>
#include <uvm/uvm_extern.h>

#include "vibefs_os.h"
#include "vibefs_nb.h"

/*
 * Memory. A request of this size or more is not allowed to sleep for
 * ever (the cache of metadata is one: a mount that asks for more than
 * the machine has must fail, not hang).
 */
#define VIBEFS_NB_BIGALLOC	(256 * 1024)

/* What the core holds, for vfs.vibefs.kmem (vibefs_vfsops.c). */
extern volatile uint64_t vibefs_nb_kmem;

void *
vibefs_os_alloc(size_t size)
{
	void *p;

	/* kmem_zalloc(0) is a bug; the core never asks, and gets 1 byte. */
	if (size == 0)
		size = 1;
	p = kmem_zalloc(size, size >= VIBEFS_NB_BIGALLOC ?
	    KM_NOSLEEP : KM_SLEEP);
	if (p != NULL)
		atomic_add_64(&vibefs_nb_kmem, (int64_t)size);
	return p;
}

uint64_t
vibefs_os_physmem(void)
{
	return (uint64_t)ctob((uint64_t)physmem);
}

/*
 * Free memory under the target is normal with a full page cache: short is
 * when, besides that, what the cache of files could give back and what is
 * free are together less than a twentieth of the RAM.
 */
int
vibefs_os_mem_short(void)
{
	int64_t avail = uvm_availmem(false);

	if (avail >= uvmexp.freetarg)
		return 0;
	avail += cpu_count_get(CPU_COUNT_FILECLEAN) +
	    cpu_count_get(CPU_COUNT_FILEUNKNOWN);
	return avail < (int64_t)(physmem / 20);
}

/* Freed in the soft interrupt that ends a write: kmem_intr(9). */
void *
vibefs_os_ioalloc(size_t size)
{
	void *p = kmem_intr_zalloc(size, KM_SLEEP);

	atomic_add_64(&vibefs_nb_kmem, (int64_t)size);
	return p;
}

void
vibefs_os_iofree(void *p, size_t size)
{
	atomic_add_64(&vibefs_nb_kmem, -(int64_t)size);
	kmem_intr_free(p, size);
}

void
vibefs_os_free(void *p, size_t size)
{
	if (p == NULL)
		return;
	if (size == 0)
		size = 1;
	atomic_add_64(&vibefs_nb_kmem, -(int64_t)size);
	kmem_free(p, size);
}

/*
 * Locks. The kernel panics on misuse (a lock released by a thread that
 * does not hold it, destroying a held lock) with LOCKDEBUG, as the
 * interface allows.
 */
void
vibefs_mutex_init(vibefs_mutex_t *m)
{
	mutex_init(&m->m, MUTEX_DEFAULT, IPL_NONE);
}

void
vibefs_mutex_destroy(vibefs_mutex_t *m)
{
	mutex_destroy(&m->m);
}

void
vibefs_mutex_lock(vibefs_mutex_t *m)
{
	mutex_enter(&m->m);
}

void
vibefs_mutex_unlock(vibefs_mutex_t *m)
{
	mutex_exit(&m->m);
}

void
vibefs_rwlock_init(vibefs_rwlock_t *l)
{
	rw_init(&l->l);
}

void
vibefs_rwlock_destroy(vibefs_rwlock_t *l)
{
	rw_destroy(&l->l);
}

void
vibefs_rwlock_rdlock(vibefs_rwlock_t *l)
{
	rw_enter(&l->l, RW_READER);
}

void
vibefs_rwlock_wrlock(vibefs_rwlock_t *l)
{
	rw_enter(&l->l, RW_WRITER);
}

void
vibefs_rwlock_unlock(vibefs_rwlock_t *l)
{
	rw_exit(&l->l);
}

void
vibefs_cond_init(vibefs_cond_t *c)
{
	cv_init(&c->c, "vibefs");
}

void
vibefs_cond_destroy(vibefs_cond_t *c)
{
	cv_destroy(&c->c);
}

void
vibefs_cond_wait(vibefs_cond_t *c, vibefs_mutex_t *m)
{
	cv_wait(&c->c, &m->m);
}

/*
 * Waits at most ns nanoseconds, in whole ticks, rounded up (a wait is
 * never shorter than asked, and never zero: zero ticks means for ever to
 * cv_timedwait).
 */
int
vibefs_cond_timedwait(vibefs_cond_t *c, vibefs_mutex_t *m, uint64_t ns)
{
	uint64_t tick_ns, ticks;
	int error;

	tick_ns = 1000000000ull / (uint64_t)hz;
	if (tick_ns == 0)
		tick_ns = 1;
	ticks = ns / tick_ns + (ns % tick_ns != 0);
	if (ticks == 0)
		ticks = 1;
	if (ticks > (uint64_t)INT_MAX)
		ticks = INT_MAX;
	error = cv_timedwait(&c->c, &m->m, (int)ticks);
	return error == EWOULDBLOCK ? ETIMEDOUT : 0;
}

void
vibefs_cond_signal(vibefs_cond_t *c)
{
	cv_signal(&c->c);
}

void
vibefs_cond_broadcast(vibefs_cond_t *c)
{
	cv_broadcast(&c->c);
}

/*
 * Threads: kernel threads that someone must join, with no big kernel
 * lock.
 */
static void
vibefs_thread_main(void *arg)
{
	vibefs_thread_t *t = arg;

	t->fn(t->arg);
	kthread_exit(0);
}

int
vibefs_thread_create(vibefs_thread_t *t, void (*fn)(void *), void *arg,
    const char *name)
{
	t->fn = fn;
	t->arg = arg;
	t->l = NULL;
	return kthread_create(PRI_NONE, KTHREAD_MPSAFE | KTHREAD_MUSTJOIN,
	    NULL, vibefs_thread_main, t, &t->l, "%s", name);
}

void
vibefs_thread_join(vibefs_thread_t *t)
{
	(void)kthread_join(t->l);
	t->l = NULL;
}

uintptr_t
vibefs_thread_self(void)
{
	return (uintptr_t)curlwp;
}

/*
 * Time. nanotime and nanouptime read the clock itself, not the value of
 * the last tick, so that two changes of a file a few microseconds apart
 * get different times.
 */
void
vibefs_os_realtime(struct vibefs_timespec *ts)
{
	struct timespec now;

	nanotime(&now);
	ts->ts_sec = (int64_t)now.tv_sec;
	ts->ts_nsec = (uint32_t)now.tv_nsec;
}

uint64_t
vibefs_os_monotime_ns(void)
{
	struct timespec now;

	nanouptime(&now);
	return (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;
}

/*
 * Random bytes: the strong generator of the kernel without blocking, and
 * the fast one for whatever it could not give (it is seeded from the strong
 * one).
 */
void
vibefs_os_random(void *buf, size_t len)
{
	uint8_t *p = buf;
	size_t n;

	n = cprng_strong(kern_cprng, p, len, FNONBLOCK);
	if (n < len)
		cprng_fast(p + n, len - n);
}

/*
 * This machine: a hash of the host name (FNV-1a with two seeds), as the
 * user-space layer does when there is no machine-id. The kernel has no
 * identifier that survives a change of the name; MULTIHOST (phase 3)
 * will want a better one.
 */
void
vibefs_os_hostid(uint8_t id[16], char *name, size_t len)
{
	uint64_t h[2] = { 0xcbf29ce484222325ull, 0x84222325cbf29ce4ull };
	size_t i;
	int k;

	if (len > 0) {
		strlcpy(name, hostname, len);
	}
	for (k = 0; k < 2; k++)
		for (i = 0; i < hostnamelen && hostname[i] != '\0'; i++) {
			h[k] ^= (unsigned char)hostname[i];
			h[k] *= 0x100000001b3ull;
		}
	for (i = 0; i < 16; i++)
		id[i] = (uint8_t)(h[i / 8] >> (8 * (i % 8)));
}

void
vibefs_os_log(int level, const char *fmt, ...)
{
	static const char *const names[] = { "error", "warning", "", "" };
	va_list ap;
	char line[256];

	if (level > VIBEFS_LOG_INFO)
		return;
	if (level < 0 || level > VIBEFS_LOG_DEBUG)
		level = VIBEFS_LOG_ERR;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (names[level][0] != '\0')
		printf("vibefs: %s: %s\n", names[level], line);
	else
		printf("vibefs: %s\n", line);
}

/*
 * Block devices.
 */

/* One request to vn_rdwr moves at most this many bytes (its length is int). */
#define NBDEV_CHUNK	(1024 * 1024)

struct nb_dev {
	struct vibefs_dev nd_dev;	/* first: the core sees this */
	struct vnode	*nd_vp;		/* open, referenced, not locked */
	int		nd_mode;	/* FREAD, FREAD | FWRITE */
	int		nd_marked;	/* spec_node_setmountedfs was done */
	unsigned	nd_nosync;	/* the missing cache flush was logged */
	unsigned	nd_buffered;	/* written by vn_rdwr since a flush */
	/*
	 * The image file that is locked, and the bytes of it (0, 0 is all of
	 * it): nd_vp, or the file under a vnd(4) disk (referenced); NULL for
	 * another disk.
	 */
	struct vnode	*nd_lkvp;
	off_t		nd_lkoff;
	off_t		nd_lklen;
	int		nd_vndunit;	/* that vnd(4) unit, or -1 */
};

#define NBDEV(d)	((struct nb_dev *)(d))

/*
 * Serializes the test of "one file system per disk" with the mark that
 * says the disk is taken (spec_node_getmountedfs / setmountedfs), so two
 * mounts of one disk cannot both pass the test. It is a leaf lock: it is
 * held only around those calls and never while waiting for anything else,
 * so it goes after every other lock of the file system.
 */
static kmutex_t nbdev_lock;

void
vibefs_nbdev_init(void)
{
	mutex_init(&nbdev_lock, MUTEX_DEFAULT, IPL_NONE);
}

void
vibefs_nbdev_fini(void)
{
	mutex_destroy(&nbdev_lock);
}

/*
 * A disk is read and written with buffers of its own, MAXPHYS bytes at a
 * time and several at once, which go to the strategy routine of
 * the disk through its vnode (as dkwedge_read does, so that a disk that goes
 * away is waited for and refused, not used): the buffer cache of the block device
 * cuts every transfer into pieces of the block size of the partition (2 KiB
 * for a whole disk), one request each, and a disk that serves a few
 * thousand requests per second then gives only a few MB/s. The cache of the
 * device is not used at all, so it never holds a stale copy; the core
 * caches what it reads often (the metadata), and the pages of a file are
 * the business of the page cache. A request is done when every buffer is,
 * and the first error is the error of the request.
 */
#define NBDEV_BIO_MAX	16	/* buffers in flight for one request */

static int
nbdev_bio(struct nb_dev *nd, int isread, uint64_t off, void *buf, size_t len)
{
	struct buf *bps[NBDEV_BIO_MAX], *bp;
	int bns[NBDEV_BIO_MAX];
	uint8_t *p = buf;
	size_t n;
	int i, nb, e, error = 0;

	while (len > 0 && error == 0) {
		nb = 0;
		while (len > 0 && nb < NBDEV_BIO_MAX) {
			n = len < MAXPHYS ? len : MAXPHYS;
			bp = getiobuf(nd->nd_vp, true);
			bp->b_flags = isread ? B_READ : B_WRITE;
			bp->b_cflags |= BC_BUSY;
			bp->b_bcount = bp->b_bufsize = (int)n;
			bp->b_error = 0;
			bp->b_resid = 0;
			bp->b_data = p;
			bp->b_blkno = bp->b_rawblkno = (daddr_t)(off >> DEV_BSHIFT);
			bp->b_proc = NULL;
			bp->b_dev = nd->nd_vp->v_rdev;
			if (!isread) {
				mutex_enter(nd->nd_vp->v_interlock);
				nd->nd_vp->v_numoutput++;
				mutex_exit(nd->nd_vp->v_interlock);
			}
			VOP_STRATEGY(nd->nd_vp, bp);
			bns[nb] = (int)n;
			bps[nb++] = bp;
			p += n;
			off += n;
			len -= n;
		}
		for (i = 0; i < nb; i++) {
			e = biowait(bps[i]);
			/* A short transfer without an error: the device ends early. */
			if (e == 0 && (bps[i]->b_resid != 0 || bps[i]->b_bcount != bns[i]))
				e = EIO;
			if (error == 0)
				error = e;
			putiobuf(bps[i]);
		}
	}
	return error;
}

static int
nbdev_rw(struct nb_dev *nd, enum uio_rw rw, uint64_t off, void *buf,
    size_t len)
{
	uint8_t *p = buf;
	size_t n, resid;
	int error;

#ifndef VIBEFS_NB_NOBIO
	/* A disk, in whole sectors of the unit of the buffers. */
	if (nd->nd_vp->v_type == VBLK && ((off | len) & (DEV_BSIZE - 1)) == 0)
		return nbdev_bio(nd, rw == UIO_READ, off, buf, len);
#endif
	if (rw == UIO_WRITE)
		atomic_swap_uint(&nd->nd_buffered, 1);
	while (len > 0) {
		n = len < NBDEV_CHUNK ? len : NBDEV_CHUNK;
		resid = 0;
		error = vn_rdwr(rw, nd->nd_vp, p, (int)n, (off_t)off,
		    UIO_SYSSPACE, rw == UIO_WRITE ? IO_SYNC : 0, FSCRED,
		    &resid, curlwp);
		if (error != 0)
			return error;
		/* A short transfer without an error: the device ends early. */
		if (resid != 0)
			return EIO;
		p += n;
		off += n;
		len -= n;
	}
	return 0;
}

static int
nbdev_read(struct vibefs_dev *dev, uint64_t off, void *buf, size_t len)
{
	return nbdev_rw(NBDEV(dev), UIO_READ, off, buf, len);
}

static int
nbdev_write(struct vibefs_dev *dev, uint64_t off, const void *buf,
    size_t len)
{
	/* vn_rdwr takes a non-const buffer for both directions. */
	return nbdev_rw(NBDEV(dev), UIO_WRITE, off, __UNCONST(buf), len);
}

/*
 * A write that does not wait: buffers of MAXPHYS to the strategy routine of
 * the disk, and done() from the last one to end, which runs in a soft
 * interrupt.
 */
struct nbdev_wreq {
	vibefs_io_done_t wr_done;
	void		*wr_arg;
	unsigned	wr_refs;	/* pieces in flight, and the sender */
	unsigned	wr_error;	/* the first one */
};

static void
nbdev_wput(struct nbdev_wreq *wr)
{
	if (atomic_dec_uint_nv(&wr->wr_refs) != 0)
		return;
	wr->wr_done(wr->wr_arg, (int)wr->wr_error);
	kmem_intr_free(wr, sizeof(*wr));
}

static void
nbdev_wdone(struct buf *bp)
{
	struct nbdev_wreq *wr = bp->b_private;
	int error = bp->b_error;

	if (error == 0 && bp->b_resid != 0)
		error = EIO;
	if (error != 0)
		(void)atomic_cas_uint(&wr->wr_error, 0, (unsigned)error);
	putiobuf(bp);
	nbdev_wput(wr);
}

static void
nbdev_write_async(struct vibefs_dev *dev, uint64_t off, const void *buf,
    size_t len, vibefs_io_done_t done, void *arg)
{
	struct nb_dev *nd = NBDEV(dev);
	struct nbdev_wreq *wr;
	uint8_t *p = __UNCONST(buf);
	struct buf *bp;
	size_t n;

#ifndef VIBEFS_NB_NOBIO
	if (nd->nd_vp->v_type != VBLK || ((off | len) & (DEV_BSIZE - 1)) != 0)
#endif
	{
		done(arg, nbdev_write(dev, off, buf, len));
		return;
	}
	wr = kmem_intr_alloc(sizeof(*wr), KM_SLEEP);
	wr->wr_done = done;
	wr->wr_arg = arg;
	wr->wr_refs = 1;
	wr->wr_error = 0;
	while (len > 0) {
		n = len < MAXPHYS ? len : MAXPHYS;
		bp = getiobuf(nd->nd_vp, true);
		bp->b_flags = B_WRITE;
		bp->b_cflags |= BC_BUSY;
		bp->b_bcount = bp->b_bufsize = (int)n;
		bp->b_error = 0;
		bp->b_resid = 0;
		bp->b_data = p;
		bp->b_blkno = bp->b_rawblkno = (daddr_t)(off >> DEV_BSHIFT);
		bp->b_proc = NULL;
		bp->b_dev = nd->nd_vp->v_rdev;
		bp->b_iodone = nbdev_wdone;
		bp->b_private = wr;
		mutex_enter(nd->nd_vp->v_interlock);
		nd->nd_vp->v_numoutput++;
		mutex_exit(nd->nd_vp->v_interlock);
		atomic_inc_uint(&wr->wr_refs);
		VOP_STRATEGY(nd->nd_vp, bp);
		p += n;
		off += n;
		len -= n;
	}
	nbdev_wput(wr);
}

static int
nbdev_flush(struct vibefs_dev *dev)
{
	struct nb_dev *nd = NBDEV(dev);
	int error, force = 1;

	if (!(nd->nd_mode & FWRITE))
		return 0;
	/*
	 * Only what went by vn_rdwr may be in a cache here. The fsync also
	 * waits for every write of the disk, which a stream of them would
	 * make wait for ever: the flush covers what has ended.
	 */
	error = 0;
	if (nd->nd_vp->v_type != VBLK ||
	    atomic_swap_uint(&nd->nd_buffered, 0) != 0) {
		vn_lock(nd->nd_vp, LK_EXCLUSIVE | LK_RETRY);
		error = VOP_FSYNC(nd->nd_vp, FSCRED, FSYNC_WAIT, 0, 0);
		VOP_UNLOCK(nd->nd_vp);
	}
	if (error != 0) {
		atomic_swap_uint(&nd->nd_buffered, 1);
		return error;
	}
	if (nd->nd_vp->v_type == VBLK) {
		error = VOP_IOCTL(nd->nd_vp, DIOCCACHESYNC, &force, FWRITE,
		    curlwp->l_cred);
		/* A device with no cache to flush, or no ioctl for it. */
		if (error == ENOTTY || error == EOPNOTSUPP || error == ENODEV) {
			/*
			 * Right for a disk with no write cache; a driver that
			 * has one and lacks the ioctl loses the protection,
			 * so say it, once. The first flush of a disk is the
			 * one of the mount that writes it.
			 */
			if (atomic_swap_uint(&nd->nd_nosync, 1) == 0)
				vibefs_os_log(VIBEFS_LOG_WARN, "disk %u,%u: "
				    "no cache flush (error %d): if it has a "
				    "write cache, a power loss can damage the "
				    "file system",
				    (unsigned)major(nd->nd_vp->v_rdev),
				    (unsigned)minor(nd->nd_vp->v_rdev), error);
			error = 0;
		}
	}
	return error;
}

/* Size and logical sector of the vnode. */
static int
nbdev_geometry(struct vnode *vp, uint32_t sector_hint, uint64_t *sizep,
    uint32_t *sectorp)
{
	kauth_cred_t cred = curlwp->l_cred;
	struct vattr va;
	struct partinfo pi;
	off_t bytes = 0;
	u_int ssz = 0;
	int error;

	if (vp->v_type == VBLK) {
		/*
		 * The size of the partition: the media size is the one of
		 * the whole disk. A wedge and an LVM volume have no
		 * partition to tell of, and their media size is their own.
		 */
		error = VOP_IOCTL(vp, DIOCGPARTINFO, &pi, FREAD, cred);
		if (error == 0 && pi.pi_size != 0)
			bytes = (off_t)(pi.pi_size * pi.pi_secsize);
		else {
			error = VOP_IOCTL(vp, DIOCGMEDIASIZE, &bytes, FREAD,
			    cred);
			if (error != 0)
				return error;
		}
		/* A device that does not say (rumpblk) has the sector of the hint. */
		if (VOP_IOCTL(vp, DIOCGSECTORSIZE, &ssz, FREAD, cred) != 0 ||
		    ssz == 0)
			ssz = sector_hint != 0 ? sector_hint : 512;
		*sizep = (uint64_t)bytes;
		*sectorp = ssz;
		return 0;
	}
	vn_lock(vp, LK_SHARED | LK_RETRY);
	error = VOP_GETATTR(vp, &va, cred);
	VOP_UNLOCK(vp);
	if (error != 0)
		return error;
	*sizep = (uint64_t)va.va_size;
	*sectorp = sector_hint != 0 ? sector_hint : 512;
	return 0;
}

/* Reads the size again; a device never shrinks under the file system. */
static int
nbdev_refresh(struct vibefs_dev *dev)
{
	struct nb_dev *nd = NBDEV(dev);
	uint64_t size;
	uint32_t sector;
	int error;

	error = nbdev_geometry(nd->nd_vp, dev->dv_sector, &size, &sector);
	if (error != 0)
		return error;
	if (size > dev->dv_size)
		dev->dv_size = size;
	return 0;
}

static void
nbdev_close_ops(struct vibefs_dev *dev)
{
	vibefs_nbdev_close(dev);
}

static void nbdev_unclaim(struct nb_dev *);

/* Closes and frees the vnode; dev stays, with no device behind it. */
static void
nbdev_release(struct vibefs_dev *dev)
{
	struct nb_dev *nd = NBDEV(dev);
	struct vnode *vp = nd->nd_vp;

	if (vp == NULL)
		return;
	if (nd->nd_marked) {
		mutex_enter(&nbdev_lock);
		spec_node_setmountedfs(vp, NULL);
		mutex_exit(&nbdev_lock);
		nd->nd_marked = 0;
	}
	nbdev_unclaim(nd);
	vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
	/* Nothing is dirty (writes are synchronous); this drops the cache. */
	(void)vinvalbuf(vp, V_SAVE, NOCRED, curlwp, 0, 0);
	(void)VOP_CLOSE(vp, nd->nd_mode, NOCRED);
	VOP_UNLOCK(vp);
	vrele(vp);
	nd->nd_vp = NULL;
}

int
vibefs_nbdev_released(const struct vibefs_dev *dev)
{
	return NBDEV(dev)->nd_vp == NULL;
}

static int
nbdev_discard(struct vibefs_dev *dev, uint64_t off, uint64_t len)
{
	struct nb_dev *nd = NBDEV(dev);
	int error;

	if (!(nd->nd_mode & FWRITE))
		return EROFS;
	vn_lock(nd->nd_vp, LK_EXCLUSIVE | LK_RETRY);
	error = VOP_FDISCARD(nd->nd_vp, (off_t)off, (off_t)len);
	VOP_UNLOCK(nd->nd_vp);
	return error == ENOTTY || error == ENODEV || error == ENOSYS ?
	    EOPNOTSUPP : error;
}

static const struct vibefs_dev_ops nbdev_ops = {

	.d_read = nbdev_read,
	.d_write = nbdev_write,
	.d_flush = nbdev_flush,
	.d_discard = nbdev_discard,
	.d_write_async = nbdev_write_async,
	.d_close = nbdev_close_ops,
	.d_refresh = nbdev_refresh,
	.d_release = nbdev_release,
};

/* A wedge, an LVM volume or a partition of a disklabel: not a whole disk. */
static int
is_volume(dev_t dev)
{
	const char *name = devsw_blk2name(major(dev));
	const struct bdevsw *bd = bdevsw_lookup(dev);

	if (name != NULL && (strcmp(name, "dk") == 0 ||
	    strcmp(name, "dm") == 0))
		return 1;
	/* Any disk with a disklabel: its partitions but the whole-disk one. */
	return bd != NULL && (bd->d_flag & D_TYPEMASK) == D_DISK && DISKPART(dev) != RAW_PART;
}

/*
 * An image file that is mounted takes an flock(2) lock, the one the tools
 * of user space take (vibefs_user_hold): exclusive to write, shared to
 * read. So does the file under a vnd(4) disk that is mounted, on the bytes
 * of the partition or wedge (two of them can each have a file system). A
 * direct mount of the file, rump_vibefs and a mount through another vnd
 * then exclude each other. EBUSY if somebody else has it.
 */
static int
nbdev_flock(struct nb_dev *nd, short type)
{
	struct flock fl;
	int error;

	if (nd->nd_lkvp == NULL)
		return 0;
	memset(&fl, 0, sizeof(fl));
	fl.l_whence = SEEK_SET;
	fl.l_type = type;
	fl.l_start = nd->nd_lkoff;
	fl.l_len = nd->nd_lklen;
	error = VOP_ADVLOCK(nd->nd_lkvp, nd,
	    type == F_UNLCK ? F_UNLCK : F_SETLK, &fl, F_FLOCK);
	/* A file system without locks: nothing to ask. */
	if (error == EOPNOTSUPP)
		return 0;
	return error == EAGAIN ? EBUSY : error;
}

#ifndef VIBEFS_RUMP		/* a rump kernel has no vnd(4) */
/*
 * The vnd(4) unit that has the file and keeps a writer out, or -1. For a
 * writer of the file itself (skip -1), a unit whose block device is open: a
 * mount, a wedge in use or a program such as rump_vibefs holds it, and not
 * all of those lock the file. For a writer of the unit skip, any other one.
 */
static int
nbdev_vnd_holds(struct vnode *vp, int skip)
{
	cfdriver_t cd = config_cfdriver_lookup("vnd");
	struct vnd_softc *sc;
	device_t dv;
	int u, held = 0;

	if (cd == NULL)
		return -1;
	for (u = 0; u < cd->cd_ndevs && !held; u++) {
		if (u == skip)
			continue;
		dv = device_lookup_acquire(cd, u);
		if (dv == NULL)
			continue;
		sc = device_private(dv);
		held = (sc->sc_flags & VNF_INITED) != 0 && sc->sc_vp == vp &&
		    (skip >= 0 || sc->sc_dkdev.dk_bopenmask != 0);
		device_release(dv);
	}
	return held ? u - 1 : -1;
}

/*
 * If the disk is a vnd(4) disk, a partition of one or a wedge on one, the
 * file under it and the bytes of it that the disk is go to nd_lk*, and the
 * unit to nd_vndunit.
 */
static void
nbdev_vnd_backing(struct nb_dev *nd)
{
	dev_t dev = nd->nd_vp->v_rdev;
	const char *name = devsw_blk2name(major(dev));
	struct dkwedge_info dkw;
	struct partinfo pi;
	struct vnd_softc *sc;
	cfdriver_t cd;
	device_t dv;
	const char *p;
	off_t off = 0, len = 0;
	int unit = 0;

	if (name != NULL && strcmp(name, "dk") == 0) {
		if (VOP_IOCTL(nd->nd_vp, DIOCGWEDGEINFO, &dkw, FREAD,
		    curlwp->l_cred) != 0 ||
		    strncmp(dkw.dkw_parent, "vnd", 3) != 0)
			return;
		for (p = dkw.dkw_parent + 3; *p >= '0' && *p <= '9' &&
		    unit < 65536; p++)
			unit = unit * 10 + (*p - '0');
		off = (off_t)dkw.dkw_offset * nd->nd_dev.dv_sector;
		len = (off_t)(dkw.dkw_size * nd->nd_dev.dv_sector);
	} else if (name != NULL && strcmp(name, "vnd") == 0) {
		unit = DISKUNIT(dev);
		if (VOP_IOCTL(nd->nd_vp, DIOCGPARTINFO, &pi, FREAD,
		    curlwp->l_cred) == 0) {
			off = (off_t)(pi.pi_offset * pi.pi_secsize);
			len = (off_t)(pi.pi_size * pi.pi_secsize);
		}
	} else
		return;

	cd = config_cfdriver_lookup("vnd");
	if (cd == NULL)
		return;
	dv = device_lookup_acquire(cd, unit);
	if (dv == NULL)
		return;
	sc = device_private(dv);
	if ((sc->sc_flags & VNF_INITED) != 0 && sc->sc_vp != NULL) {
		vref(sc->sc_vp);
		nd->nd_lkvp = sc->sc_vp;
		nd->nd_lkoff = off;
		nd->nd_lklen = len;
		nd->nd_vndunit = unit;
	}
	device_release(dv);
}
#endif

/* Takes the lock of a mount, or of one that becomes read-write. */
static int
nbdev_claim(struct nb_dev *nd, int rdonly)
{
#ifndef VIBEFS_RUMP
	int u;

	if (!rdonly && nd->nd_lkvp != NULL &&
	    (u = nbdev_vnd_holds(nd->nd_lkvp, nd->nd_vndunit)) >= 0) {
		if (nd->nd_vndunit >= 0)
			printf("vibefs: vnd%d: the same image is also "
			    "attached as vnd%d; unconfigure it (vnconfig -u "
			    "vnd%d)\n", nd->nd_vndunit, u, u);
		return EBUSY;
	}
#endif
	return nbdev_flock(nd, rdonly ? F_RDLCK : F_WRLCK);
}

/* Unlocks, and gives back the file under a vnd(4) disk. */
static void
nbdev_unclaim(struct nb_dev *nd)
{
	(void)nbdev_flock(nd, F_UNLCK);
	if (nd->nd_lkvp != NULL && nd->nd_lkvp != nd->nd_vp)
		vrele(nd->nd_lkvp);
	nd->nd_lkvp = NULL;
}

/*
 * EROFS if the device cannot be written. Asked before anything is, of every
 * device of a file system: one that refuses the labels after another took
 * them leaves the disks different and the mount failed.
 *
 * A driver says it at the open (a read-only Xen disk, a wedge on one). The
 * block device can be open once only, and the mount holds that open, so the
 * character device is opened and closed again instead. vnd(4) takes the
 * open of a read-only unit and only fails the writes: its flag is read. A
 * driver that does neither is not noticed before the first write, as in ffs.
 */
static int
nbdev_can_write(struct nb_dev *nd)
{
	struct vnode *vp = nd->nd_vp, *cvp;
	dev_t cdev;
	int error;

	if (vp->v_type != VBLK)
		return (vp->v_mount->mnt_flag & MNT_RDONLY) != 0 ? EROFS : 0;
#ifndef VIBEFS_RUMP
	if (nd->nd_vndunit >= 0) {
		cfdriver_t cd = config_cfdriver_lookup("vnd");
		device_t dv = cd == NULL ? NULL :
		    device_lookup_acquire(cd, nd->nd_vndunit);
		int ro = 0;

		if (dv != NULL) {
			struct vnd_softc *sc = device_private(dv);

			ro = (sc->sc_flags & VNF_READONLY) != 0;
			device_release(dv);
		}
		if (ro)
			return EROFS;
	}
#endif
	cdev = devsw_blk2chr(vp->v_rdev);
	if (cdev == NODEV || cdevvp(cdev, &cvp) != 0)
		return 0;
	vn_lock(cvp, LK_EXCLUSIVE | LK_RETRY);
	error = VOP_OPEN(cvp, FREAD | FWRITE, FSCRED);
	if (error == 0)
		(void)VOP_CLOSE(cvp, FREAD | FWRITE, NOCRED);
	vput(cvp);
	/* Anything else is about the character device, not about writing. */
	return error == EROFS || error == EACCES ? EROFS : 0;
}

int
vibefs_nbdev_open(struct mount *mp, const char *path, int rdonly,
    uint32_t sector_hint, struct vibefs_dev **devp)
{
	struct lwp *l = curlwp;
	struct nb_dev *nd;
	struct vnode *vp;
	uint64_t size;
	uint32_t sector;
	int error, mode, opened = 0;

	*devp = NULL;
	error = namei_simple_kernel(path, NSM_FOLLOW_NOEMULROOT, &vp);
	if (error != 0)
		return error;
	if (vp->v_type != VBLK && vp->v_type != VREG) {
		error = ENOTBLK;
		goto fail;
	}
	if (vp->v_type == VBLK) {
		/* One file system per disk. */
		if (spec_node_getmountedfs(vp) != NULL) {
			error = EBUSY;
			goto fail;
		}
	}
	mode = rdonly ? FREAD : (FREAD | FWRITE);
	vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
	error = kauth_authorize_system(l->l_cred, KAUTH_SYSTEM_MOUNT,
	    KAUTH_REQ_SYSTEM_MOUNT_DEVICE, mp, vp,
	    KAUTH_ARG(rdonly ? VREAD : (VREAD | VWRITE)));
	if (error == 0) {
		error = VOP_OPEN(vp, mode, FSCRED);
		opened = (error == 0);
	}
	if (error == 0) {
		/* Whatever an older use of the device left in the cache. */
		error = vinvalbuf(vp, V_SAVE, l->l_cred, l, 0, 0);
	}
	VOP_UNLOCK(vp);
	if (error != 0)
		goto fail;
	error = nbdev_geometry(vp, sector_hint, &size, &sector);
	if (error != 0)
		goto fail;
	nd = kmem_zalloc(sizeof(*nd), KM_SLEEP);
	nd->nd_vp = vp;
	nd->nd_mode = mode;
	nd->nd_vndunit = -1;
	/*
	 * The test above only spares work; this one, with the mark, is the
	 * one that counts. The disk is taken from here until
	 * vibefs_nbdev_close, for this mount: the same disk twice in one
	 * mount, or in two mounts at once, finds the mark of the first.
	 */
	if (vp->v_type == VBLK) {
		mutex_enter(&nbdev_lock);
		if (spec_node_getmountedfs(vp) != NULL) {
			mutex_exit(&nbdev_lock);
			kmem_free(nd, sizeof(*nd));
			error = EBUSY;
			goto fail;
		}
		spec_node_setmountedfs(vp, mp);
		nd->nd_marked = 1;
		mutex_exit(&nbdev_lock);
	}
	nd->nd_dev.dv_ops = &nbdev_ops;
	nd->nd_dev.dv_size = size;
	nd->nd_dev.dv_sector = sector;
	if (vp->v_type == VREG)
		nd->nd_lkvp = vp;
#ifndef VIBEFS_RUMP
	else
		nbdev_vnd_backing(nd);
#endif
	error = nbdev_claim(nd, rdonly);
	if (error == 0 && !rdonly && (error = nbdev_can_write(nd)) != 0)
		printf("vibefs: %s: the device is read-only\n", path);
	if (error != 0) {
		/* Also right when the lock was not taken. */
		nbdev_unclaim(nd);
		if (nd->nd_marked) {
			mutex_enter(&nbdev_lock);
			spec_node_setmountedfs(vp, NULL);
			mutex_exit(&nbdev_lock);
		}
		kmem_free(nd, sizeof(*nd));
		goto fail;
	}
	nd->nd_dev.dv_part = vp->v_type == VBLK && is_volume(vp->v_rdev);
	nd->nd_dev.dv_priv = nd;
	strlcpy(nd->nd_dev.dv_name, path, sizeof(nd->nd_dev.dv_name));
	*devp = &nd->nd_dev;
	return 0;

fail:
	if (opened) {
		vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
		(void)VOP_CLOSE(vp, mode, NOCRED);
		VOP_UNLOCK(vp);
	}
	vrele(vp);
	return error;
}

int
vibefs_nbdev_writable(struct mount *mp, struct vibefs_dev *dev)
{
	struct nb_dev *nd = NBDEV(dev);
	struct vnode *vp = nd->nd_vp;
	int error;

	if (vp == NULL)		/* it left the file system */
		return 0;
	/* The shared lock becomes exclusive. */
	error = nbdev_claim(nd, 0);
	if (error != 0)
		return error;
	/* Every time: an update that failed may have left nd_mode upgraded. */
	error = nbdev_can_write(nd);
	if (error != 0) {
		printf("vibefs: %s: the device is read-only\n", dev->dv_name);
		vibefs_nbdev_readonly(dev);
		return error;
	}
	if ((nd->nd_mode & FWRITE) != 0)
		return 0;
	vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
	error = kauth_authorize_system(curlwp->l_cred, KAUTH_SYSTEM_MOUNT,
	    KAUTH_REQ_SYSTEM_MOUNT_DEVICE, mp, vp,
	    KAUTH_ARG(VREAD | VWRITE));
	/*
	 * specfs lets a block device be open once only, so the open of the
	 * mount stays, as in ffs: writes go by the strategy routine, which
	 * does not ask how it was opened.
	 */
	if (error == 0 && vp->v_type != VBLK) {
		error = VOP_OPEN(vp, FREAD | FWRITE, FSCRED);
		/* The second open holds the file; the first is given back. */
		if (error == 0)
			(void)VOP_CLOSE(vp, nd->nd_mode, NOCRED);
	}
	if (error == 0)
		nd->nd_mode = FREAD | FWRITE;
	VOP_UNLOCK(vp);
	if (error != 0)
		vibefs_nbdev_readonly(dev);
	return error;
}

/* The lock becomes shared again: a mount that is, or stays, read-only. */
void
vibefs_nbdev_readonly(struct vibefs_dev *dev)
{
	if (NBDEV(dev)->nd_vp != NULL)
		(void)nbdev_flock(NBDEV(dev), F_RDLCK);
}

/* Frees dev; it was made by vibefs_nbdev_open. */
void
vibefs_nbdev_close(struct vibefs_dev *dev)
{
	nbdev_release(dev);
	kmem_free(NBDEV(dev), sizeof(struct nb_dev));
}
