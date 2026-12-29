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
 * Interface between the core and the operating system.
 *
 * The core calls only what is declared here. Each OS layer (os/user,
 * later os/netbsd) implements these functions and provides
 * vibefs_os_types.h, found through the include path, with the lock and
 * thread types and the errno names.
 *
 * Conventions:
 * - Functions that can fail return 0 or a positive errno value (EIO,
 *   ENOSPC, EINVAL...), as the NetBSD kernel does. The FUSE driver
 *   negates them for libfuse.
 * - All I/O is synchronous: a call returns when the operation is done.
 * - Locks and threads are plain functions resolved at link time. Block
 *   devices are objects with an operations table, so that a test or the
 *   crash simulator can wrap a device without touching the core.
 */

#ifndef VIBEFS_OS_H
#define VIBEFS_OS_H

#include <stddef.h>
#include <stdint.h>

#include "vibefs_os_types.h"

#if defined(__GNUC__) || defined(__clang__)
#define VIBEFS_PRINTFLIKE(f, a)	__attribute__((__format__(__printf__, f, a)))
/* Keeps the locals of a function out of the kernel stack of its caller. */
#define VIBEFS_NOINLINE		__attribute__((__noinline__))
#else
#define VIBEFS_PRINTFLIKE(f, a)
#define VIBEFS_NOINLINE
#endif

/*
 * Memory. vibefs_os_alloc returns zeroed memory, or NULL when there is
 * none; it may sleep. vibefs_os_free takes the size given to the
 * allocation, as NetBSD kmem_free(9) requires.
 */
void	*vibefs_os_alloc(size_t size);

/* Bytes of RAM of the machine; 0 if it cannot be known. */
uint64_t vibefs_os_physmem(void);
/* Is the system short of memory now? Cheap: asked on cache misses. */
int	vibefs_os_mem_short(void);
void	 vibefs_os_free(void *p, size_t size);
/*
 * Zeroed memory of an I/O request, which its end frees: the end may run in
 * a context that cannot call vibefs_os_free.
 */
void	*vibefs_os_ioalloc(size_t size);
void	 vibefs_os_iofree(void *p, size_t size);

/*
 * Locks. Misuse (unlocking a lock not held, destroying a held lock) is a
 * bug, not an error: implementations may panic.
 */
void	vibefs_mutex_init(vibefs_mutex_t *m);
void	vibefs_mutex_destroy(vibefs_mutex_t *m);
void	vibefs_mutex_lock(vibefs_mutex_t *m);
void	vibefs_mutex_unlock(vibefs_mutex_t *m);

void	vibefs_rwlock_init(vibefs_rwlock_t *l);
void	vibefs_rwlock_destroy(vibefs_rwlock_t *l);
void	vibefs_rwlock_rdlock(vibefs_rwlock_t *l);
void	vibefs_rwlock_wrlock(vibefs_rwlock_t *l);
void	vibefs_rwlock_unlock(vibefs_rwlock_t *l);

void	vibefs_cond_init(vibefs_cond_t *c);
void	vibefs_cond_destroy(vibefs_cond_t *c);
void	vibefs_cond_wait(vibefs_cond_t *c, vibefs_mutex_t *m);
/* Waits at most ns nanoseconds: 0 if woken, ETIMEDOUT if not. */
int	vibefs_cond_timedwait(vibefs_cond_t *c, vibefs_mutex_t *m,
	    uint64_t ns);
void	vibefs_cond_signal(vibefs_cond_t *c);
void	vibefs_cond_broadcast(vibefs_cond_t *c);

/*
 * Threads, for background work (journal commit and checkpoint, orphans,
 * region draining, heartbeat). The vibefs_thread_t must stay valid until
 * vibefs_thread_join returns.
 */
int	vibefs_thread_create(vibefs_thread_t *t, void (*fn)(void *),
	    void *arg, const char *name);
void	vibefs_thread_join(vibefs_thread_t *t);
/* Tells the calling thread from the others that exist now. */
uintptr_t vibefs_thread_self(void);

/*
 * Time.
 */
struct vibefs_timespec {
	int64_t		ts_sec;		/* since 1970-01-01 UTC */
	uint32_t	ts_nsec;
};

void		vibefs_os_realtime(struct vibefs_timespec *ts);
uint64_t	vibefs_os_monotime_ns(void);

/*
 * Random bytes, suitable for UUIDs and the directory hash seed.
 */
void	vibefs_os_random(void *buf, size_t len);

/*
 * This machine, for the multihost protection: a 128-bit identifier
 * that stays the same across boots, and the host name (NUL-terminated,
 * cut to len - 1 bytes).
 */
void	vibefs_os_hostid(uint8_t id[16], char *name, size_t len);

/*
 * Messages.
 */
#define VIBEFS_LOG_ERR		0
#define VIBEFS_LOG_WARN		1
#define VIBEFS_LOG_INFO		2
#define VIBEFS_LOG_DEBUG	3

void	vibefs_os_log(int level, const char *fmt, ...) VIBEFS_PRINTFLIKE(2, 3);

/*
 * Block devices: a disk, a partition or an image file. Opening one is
 * specific to each OS layer; the core only uses an open device.
 */
struct vibefs_dev;

/*
 * The end of a request that did not wait. It may run in a context that
 * cannot sleep: it only records and wakes.
 */
typedef void (*vibefs_io_done_t)(void *arg, int error);

struct vibefs_dev_ops {
	int	(*d_read)(struct vibefs_dev *dev, uint64_t off, void *buf,
		    size_t len);
	int	(*d_write)(struct vibefs_dev *dev, uint64_t off,
		    const void *buf, size_t len);
	int	(*d_flush)(struct vibefs_dev *dev);	/* disk cache too */
	void	(*d_close)(struct vibefs_dev *dev);	/* frees dev */
	/*
	 * Reads the size of the device again (a LUN that grew) into dv_size.
	 * Optional: NULL when the implementation cannot.
	 */
	int	(*d_refresh)(struct vibefs_dev *dev);
	/*
	 * TRIM: the range holds nothing any more. Optional: NULL, or
	 * EOPNOTSUPP, when the device cannot.
	 */
	int	(*d_discard)(struct vibefs_dev *dev, uint64_t off,
		    uint64_t len);
	/*
	 * A write that does not wait: done(arg, error) is called once, when
	 * it is over, maybe before this returns. buf stays until then. A
	 * flush covers what was done before it. Optional: NULL writes and
	 * waits.
	 */
	void	(*d_write_async)(struct vibefs_dev *dev, uint64_t off,
		    const void *buf, size_t len, vibefs_io_done_t done,
		    void *arg);
	/*
	 * Gives the device back (closed, free for others) while dev itself
	 * stays until d_close: for a disk that left a mounted file system.
	 * Optional.
	 */
	void	(*d_release)(struct vibefs_dev *dev);
};

struct vibefs_dev {
	const struct vibefs_dev_ops *dv_ops;
	uint64_t	dv_size;	/* bytes */
	uint32_t	dv_sector;	/* logical sector, bytes */
	/*
	 * A partition or a volume (LVM), not a whole disk: a file system
	 * made on it gets no GPT and starts at its first byte.
	 */
	int		dv_part;
	void		*dv_priv;	/* owned by the implementation */
	char		dv_name[64];	/* for messages */
};

/*
 * Wrappers used by the core. They reject any range outside the device,
 * so implementations only see valid requests.
 */
static inline int
vibefs_dev_range_ok(const struct vibefs_dev *dev, uint64_t off, size_t len)
{
	return (uint64_t)len <= dev->dv_size &&
	    off <= dev->dv_size - (uint64_t)len;
}

static inline int
vibefs_dev_read(struct vibefs_dev *dev, uint64_t off, void *buf, size_t len)
{
	if (!vibefs_dev_range_ok(dev, off, len))
		return EINVAL;
	return dev->dv_ops->d_read(dev, off, buf, len);
}

static inline int
vibefs_dev_write(struct vibefs_dev *dev, uint64_t off, const void *buf,
    size_t len)
{
	if (!vibefs_dev_range_ok(dev, off, len))
		return EINVAL;
	return dev->dv_ops->d_write(dev, off, buf, len);
}

static inline void
vibefs_dev_write_async(struct vibefs_dev *dev, uint64_t off, const void *buf,
    size_t len, vibefs_io_done_t done, void *arg)
{
	if (!vibefs_dev_range_ok(dev, off, len))
		done(arg, EINVAL);
	else if (dev->dv_ops->d_write_async == NULL)
		done(arg, dev->dv_ops->d_write(dev, off, buf, len));
	else
		dev->dv_ops->d_write_async(dev, off, buf, len, done, arg);
}

static inline int
vibefs_dev_flush(struct vibefs_dev *dev)
{
	return dev->dv_ops->d_flush(dev);
}

static inline void
vibefs_dev_close(struct vibefs_dev *dev)
{
	dev->dv_ops->d_close(dev);
}

static inline void
vibefs_dev_release(struct vibefs_dev *dev)
{
	if (dev->dv_ops->d_release != NULL)
		dev->dv_ops->d_release(dev);
}

static inline int
vibefs_dev_discard(struct vibefs_dev *dev, uint64_t off, uint64_t len)
{
	if (dev->dv_ops->d_discard == NULL)
		return EOPNOTSUPP;
	if (len > dev->dv_size || off > dev->dv_size - len)
		return EINVAL;
	return dev->dv_ops->d_discard(dev, off, len);
}

/* ENOTSUP if the device cannot say that its size changed. */
static inline int
vibefs_dev_refresh(struct vibefs_dev *dev)
{
	if (dev->dv_ops->d_refresh == NULL)
		return ENOTSUP;
	return dev->dv_ops->d_refresh(dev);
}

#endif /* !VIBEFS_OS_H */
