/*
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
 * A PARTICULAR PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE COPYRIGHT
 * HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/*
 * Moving a stretch of a disk to another while it is read and written.
 *
 * Every transfer of a file system is counted, from before its address is
 * translated until it ends, in the epoch it began in; a drain starts a new
 * epoch and waits for the older one, while new transfers go on. While the
 * mirror is on, a write to the source also goes to the destination, and a
 * background copy takes the source to the destination chunk by chunk. A
 * write waits only for the chunk being copied, or for another write to the
 * same blocks, so that the two copies get them in the same order. Reads are
 * never held. The mirror is in memory only: until the caller makes the
 * disk say that the data is at the destination, the source is what counts.
 */
#ifndef VIBEFS_MIRROR_H
#define VIBEFS_MIRROR_H

#include "vibefs_os.h"

struct vibefs_mirror_range {
	uint64_t	lo, hi;		/* bytes from the start */
	struct vibefs_mirror_range *next;
};

struct vibefs_mirror {
	vibefs_mutex_t	mr_lock;	/* everything below; a leaf */
	vibefs_cond_t	mr_cv;
	unsigned	mr_epoch;
	uint64_t	mr_inflight[2];
	int		mr_on;
	int		mr_error;	/* a write or flush of either failed */
	/* Set by vibefs_mirror_commit: the destination is about to count. */
	int		mr_strict;
	int		mr_ordered;	/* destination, flush, then source */
	struct vibefs_dev *mr_sdev, *mr_ddev;
	uint64_t	mr_soff, mr_doff, mr_len;
	uint64_t	mr_clo, mr_chi;	/* being copied; empty: equal */
	struct vibefs_mirror_range *mr_writes;	/* in flight, on the stretch */
};

void	vibefs_mirror_init(struct vibefs_mirror *mr);
void	vibefs_mirror_destroy(struct vibefs_mirror *mr);

/* Around a transfer: the epoch to give back when it has ended. */
unsigned vibefs_mirror_enter(struct vibefs_mirror *mr);
void	vibefs_mirror_leave(struct vibefs_mirror *mr, unsigned epoch);
/* Waits for every transfer that began before. Not from inside one. */
void	vibefs_mirror_drain(struct vibefs_mirror *mr);

/* The transfers that the mirror changes; between enter and leave. */
int	vibefs_mirror_write(struct vibefs_mirror *mr, struct vibefs_dev *dev,
	    uint64_t off, const void *buf, size_t len);
/* Leaves the epoch itself, when both writes have ended. */
void	vibefs_mirror_write_async(struct vibefs_mirror *mr, unsigned epoch,
	    struct vibefs_dev *dev, uint64_t off, const void *buf, size_t len,
	    vibefs_io_done_t done, void *arg);
int	vibefs_mirror_discard(struct vibefs_mirror *mr, struct vibefs_dev *dev,
	    uint64_t off, uint64_t len);
/* Flushes dev, and the destination too if dev is the source. */
int	vibefs_mirror_flush(struct vibefs_mirror *mr, struct vibefs_dev *dev);

/*
 * Turns the mirror on: when it returns, every write to the source that is
 * in flight goes to both places. One mirror at a time.
 */
void	vibefs_mirror_start(struct vibefs_mirror *mr, struct vibefs_dev *sdev,
	    uint64_t soff, struct vibefs_dev *ddev, uint64_t doff,
	    uint64_t len);
/* Copies len bytes at off (from the start of the source). */
int	vibefs_mirror_copy(struct vibefs_mirror *mr, uint64_t off, void *buf,
	    size_t len);
int	vibefs_mirror_error(struct vibefs_mirror *mr);
/* A flush of dev failed: it counts if dev is the destination. */
void	vibefs_mirror_failed(struct vibefs_mirror *mr,
	    const struct vibefs_dev *dev, int error);
/*
 * Before the disk says that the data is at the destination: the error of
 * the copy so far, or 0, and then a later failure there is reported to
 * whoever wrote, no longer only to the move.
 */
int	vibefs_mirror_commit(struct vibefs_mirror *mr);
/*
 * While set, a synchronous write reaches the destination, on the disk,
 * before the source: for the block that says where the data is.
 */
void	vibefs_mirror_ordered(struct vibefs_mirror *mr, int on);
/* Off, and no write to the destination is left in flight. */
void	vibefs_mirror_stop(struct vibefs_mirror *mr);

#endif /* !VIBEFS_MIRROR_H */
