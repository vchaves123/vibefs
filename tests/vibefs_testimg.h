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
 * Test images: fresh file systems on sparse image files, each disk
 * behind a wrapper that counts reads, writes and flushes and can make
 * writes, or reads, fail. Include after vibefs_test.h.
 */

#ifndef VIBEFS_TESTIMG_H
#define VIBEFS_TESTIMG_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "vibefs_crc.h"
#include "vibefs_fsread.h"
#include "vibefs_label.h"
#include "vibefs_mkfs.h"
#include "vibefs_os.h"
#include "vibefs_user.h"

/*
 * The journal of the next images, in 4 KiB blocks: -1 (the default), 2048.
 * Under VIBEFS_MKFS_JOURNAL_MIN is taken, as older file systems have, so
 * that it fills soon.
 */
static long ti_journal_blocks = -1;

#define TI_MAXDISKS	3
#define TI_MIB		(1ull << 20)

#define WDEV_TRACE_MAX	512
#define WDEV_EVENTS_MAX	256

/*
 * Writes and flushes of all the disks in the order they happened, while
 * tracing (see wdev_events): the sequence number is shared by every disk.
 */
static unsigned long ti_seq;

/*
 * Crash injection: while ti_budget is not negative, it counts the writes (of
 * all the disks) that may still happen; when it reaches 0 every write and
 * every flush fails with EIO, as if the machine had stopped. -1: off.
 */
static long ti_budget = -1;

/*
 * One failing write: while ti_once is not negative, it counts the writes that
 * go through; the next one fails with EIO (once) and the counter is off again,
 * as a transient error of the disk. -1: off.
 */
static long ti_once = -1;

/*
 * A call in the middle of an operation: while ti_after is not negative, it
 * counts the writes that go through; at the next one ti_after_fn(ti_after_arg)
 * is called (once, before the write) and the counter is off again. -1: off.
 */
static long ti_after = -1;
static void (*ti_after_fn)(void *);
static void *ti_after_arg;

/* Does this write have to fail? Uses up one unit of the budget if not. */
static inline int
ti_crash_write(void)
{
	long b, o = __atomic_load_n(&ti_once, __ATOMIC_SEQ_CST);
	long a = __atomic_load_n(&ti_after, __ATOMIC_SEQ_CST);

	while (a >= 0) {
		if (__atomic_compare_exchange_n(&ti_after, &a, a == 0 ? -1 : a - 1,
		    0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
			if (a == 0 && ti_after_fn != NULL)
				ti_after_fn(ti_after_arg);
			break;
		}
	}

	while (o >= 0) {
		if (__atomic_compare_exchange_n(&ti_once, &o, o == 0 ? -1 : o - 1,
		    0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
			return o == 0;
	}
	b = __atomic_load_n(&ti_budget, __ATOMIC_SEQ_CST);
	for (;;) {
		if (b < 0)
			return 0;
		if (b == 0)
			return 1;
		if (__atomic_compare_exchange_n(&ti_budget, &b, b - 1, 0,
		    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
			return 0;
	}
}

static inline int
ti_crash_flush(void)
{
	return __atomic_load_n(&ti_budget, __ATOMIC_SEQ_CST) == 0;
}

struct wdev_event {
	unsigned long	we_seq;
	int		we_flush;	/* a flush, else a write */
	uint64_t	we_off;		/* the write */
};

/*
 * The hold id of this thread (a bit, 0: none). Its writes to a device wait
 * while the device holds that id (wdev_hold).
 */
static _Thread_local unsigned ti_hold_id;

struct wdev {
	struct vibefs_dev w_dev;
	struct vibefs_dev *w_inner;
	vibefs_mutex_t	w_lock;
	unsigned	w_reads, w_writes, w_flushes;
	/*
	 * Writes that start in [w_flo, w_fhi) fail with EIO; with the
	 * whole device in the range, flushes fail too.
	 */
	int		w_fail;
	/* The errno of failed reads and writes (0: EIO). */
	int		w_errno;
	uint64_t	w_flo, w_fhi;
	/* Reads that touch [w_rlo, w_rhi) fail with EIO. */
	int		w_rfail;
	uint64_t	w_rlo, w_rhi;
	/* More ranges of failing reads (wdev_add_read_fail). */
	unsigned	w_nrx;
	uint64_t	w_rxlo[4], w_rxhi[4];
	/* Offsets of the reads and writes that were tried, while tracing. */
	int		w_tracing;
	unsigned	w_nrtrace, w_nwtrace;
	/* Writes wait this long (ms) before they go on; w_slow counts them. */
	unsigned	w_delay_ms, w_slow;
	/* The same for reads. */
	unsigned	w_rdelay_ms, w_rslow;
	/* The ids whose writes are held, and those with one waiting. */
	unsigned	w_hold, w_held;
	uint64_t	w_rtrace[WDEV_TRACE_MAX], w_wtrace[WDEV_TRACE_MAX];
	struct wdev_event w_ev[WDEV_EVENTS_MAX];
	unsigned	w_nev;
};

static inline int
w_read(struct vibefs_dev *dev, uint64_t off, void *buf, size_t len)
{
	struct wdev *w = dev->dv_priv;

	int fail;
	unsigned delay;

	vibefs_mutex_lock(&w->w_lock);
	delay = w->w_rdelay_ms;
	if (delay != 0)
		w->w_rslow++;
	vibefs_mutex_unlock(&w->w_lock);
	if (delay != 0)
		usleep(delay * 1000u);
	vibefs_mutex_lock(&w->w_lock);
	fail = w->w_rfail && off < w->w_rhi && off + len > w->w_rlo;
	for (unsigned x = 0; x < w->w_nrx; x++)
		if (off < w->w_rxhi[x] && off + len > w->w_rxlo[x])
			fail = 1;
	if (w->w_tracing && w->w_nrtrace < WDEV_TRACE_MAX)
		w->w_rtrace[w->w_nrtrace++] = off;
	if (!fail)
		w->w_reads++;
	vibefs_mutex_unlock(&w->w_lock);
	return fail ? (w->w_errno != 0 ? w->w_errno : EIO) :
	    vibefs_dev_read(w->w_inner, off, buf, len);
}

static inline int
w_write(struct vibefs_dev *dev, uint64_t off, const void *buf, size_t len)
{
	struct wdev *w = dev->dv_priv;
	int fail;
	unsigned delay;

	if (ti_crash_write())
		return EIO;
	vibefs_mutex_lock(&w->w_lock);
	delay = w->w_delay_ms;
	if (delay != 0)
		w->w_slow++;
	while ((w->w_hold & ti_hold_id) != 0) {
		w->w_held |= ti_hold_id;
		vibefs_mutex_unlock(&w->w_lock);
		usleep(1000);
		vibefs_mutex_lock(&w->w_lock);
	}
	w->w_held &= ~ti_hold_id;
	vibefs_mutex_unlock(&w->w_lock);
	if (delay != 0)
		usleep(delay * 1000u);
	vibefs_mutex_lock(&w->w_lock);
	fail = w->w_fail && off >= w->w_flo && off < w->w_fhi;
	if (w->w_tracing && w->w_nwtrace < WDEV_TRACE_MAX)
		w->w_wtrace[w->w_nwtrace++] = off;
	if (w->w_tracing && w->w_nev < WDEV_EVENTS_MAX) {
		w->w_ev[w->w_nev].we_seq = __atomic_add_fetch(&ti_seq, 1,
		    __ATOMIC_SEQ_CST);
		w->w_ev[w->w_nev].we_flush = 0;
		w->w_ev[w->w_nev++].we_off = off;
	}
	if (!fail)
		w->w_writes++;
	vibefs_mutex_unlock(&w->w_lock);
	return fail ? (w->w_errno != 0 ? w->w_errno : EIO) :
	    vibefs_dev_write(w->w_inner, off, buf, len);
}

static inline int
w_flush(struct vibefs_dev *dev)
{
	struct wdev *w = dev->dv_priv;
	int fail;

	if (ti_crash_flush())
		return EIO;
	vibefs_mutex_lock(&w->w_lock);
	fail = w->w_fail && w->w_flo == 0 && w->w_fhi == UINT64_MAX;
	if (w->w_tracing && w->w_nev < WDEV_EVENTS_MAX) {
		w->w_ev[w->w_nev].we_seq = __atomic_add_fetch(&ti_seq, 1,
		    __ATOMIC_SEQ_CST);
		w->w_ev[w->w_nev].we_flush = 1;
		w->w_ev[w->w_nev++].we_off = 0;
	}
	if (!fail)
		w->w_flushes++;
	vibefs_mutex_unlock(&w->w_lock);
	return fail ? EIO : vibefs_dev_flush(w->w_inner);
}

static inline void
w_close(struct vibefs_dev *dev)
{
	struct wdev *w = dev->dv_priv;

	vibefs_dev_close(w->w_inner);
	vibefs_mutex_destroy(&w->w_lock);
	free(w);
}

/* The size of the file behind the device again (a LUN that grew). */
static inline int
w_refresh(struct vibefs_dev *dev)
{
	struct wdev *w = dev->dv_priv;
	int error;

	error = vibefs_dev_refresh(w->w_inner);
	if (error == 0)
		dev->dv_size = w->w_inner->dv_size;
	return error;
}

static inline int
w_discard(struct vibefs_dev *dev, uint64_t off, uint64_t len)
{
	struct wdev *w = dev->dv_priv;

	return vibefs_dev_discard(w->w_inner, off, len);
}

/*
 * Writes that do not wait: while ti_hold is set they are queued, and
 * ti_complete() does them, the last one first, as a disk may.
 */
#define TI_HELD_MAX	64

struct ti_held {
	struct vibefs_dev *h_dev;
	uint64_t	h_off;
	const void	*h_buf;
	size_t		h_len;
	vibefs_io_done_t h_done;
	void		*h_arg;
};

static int ti_hold;
static unsigned ti_nheld;
static struct ti_held ti_held[TI_HELD_MAX];

static inline void
w_write_async(struct vibefs_dev *dev, uint64_t off, const void *buf,
    size_t len, vibefs_io_done_t done, void *arg)
{
	if (ti_hold && ti_nheld < TI_HELD_MAX) {
		struct ti_held h = { dev, off, buf, len, done, arg };

		ti_held[ti_nheld++] = h;
	} else
		done(arg, w_write(dev, off, buf, len));
}

static inline void
ti_complete(void)
{
	while (ti_nheld > 0) {
		struct ti_held *h = &ti_held[--ti_nheld];

		h->h_done(h->h_arg,
		    w_write(h->h_dev, h->h_off, h->h_buf, h->h_len));
	}
}

/* A disk that left the file system: counted, the file stays open. */
static unsigned ti_released;

static inline void
w_release(struct vibefs_dev *dev)
{
	(void)dev;
	ti_released++;
}

static const struct vibefs_dev_ops w_ops = { w_read, w_write, w_flush,
    w_close, w_refresh, w_discard, w_write_async, w_release };

/* Opens path behind a wrapper; NULL if it cannot. */
static inline struct wdev *
wdev_open(const char *path, uint32_t sector)
{
	struct vibefs_dev *inner;
	struct wdev *w;

	if (vibefs_user_dev_open(path, VIBEFS_USER_NOCLAIM, sector, &inner) != 0)
		return NULL;
	w = calloc(1, sizeof(*w));
	if (w == NULL) {
		vibefs_dev_close(inner);
		return NULL;
	}
	w->w_inner = inner;
	w->w_dev = *inner;
	w->w_dev.dv_ops = &w_ops;
	w->w_dev.dv_priv = w;
	vibefs_mutex_init(&w->w_lock);
	return w;
}

/* Failed reads and writes give this errno (0: EIO). */
static inline void
wdev_set_errno(struct wdev *w, int e)
{
	vibefs_mutex_lock(&w->w_lock);
	w->w_errno = e;
	vibefs_mutex_unlock(&w->w_lock);
}

/* Writes starting in [lo, hi) fail while fail is set. */
static inline void
wdev_set_fail_range(struct wdev *w, int fail, uint64_t lo, uint64_t hi)
{
	vibefs_mutex_lock(&w->w_lock);
	w->w_fail = fail;
	w->w_flo = lo;
	w->w_fhi = hi;
	vibefs_mutex_unlock(&w->w_lock);
}

/* Reads that touch [lo, hi) fail while fail is set. */
static inline void
wdev_set_read_fail(struct wdev *w, int fail, uint64_t lo, uint64_t hi)
{
	vibefs_mutex_lock(&w->w_lock);
	w->w_rfail = fail;
	w->w_rlo = lo;
	w->w_rhi = hi;
	if (!fail)
		w->w_nrx = 0;
	vibefs_mutex_unlock(&w->w_lock);
}

/* One more range of failing reads, up to four; cleared with the first. */
static inline void
wdev_add_read_fail(struct wdev *w, uint64_t lo, uint64_t hi)
{
	vibefs_mutex_lock(&w->w_lock);
	if (w->w_nrx < 4) {
		w->w_rxlo[w->w_nrx] = lo;
		w->w_rxhi[w->w_nrx++] = hi;
	}
	vibefs_mutex_unlock(&w->w_lock);
}

/* Starts (or stops) recording the offsets of reads and writes; starting clears the record. */
static inline void
wdev_trace(struct wdev *w, int on)
{
	vibefs_mutex_lock(&w->w_lock);
	w->w_tracing = on;
	if (on)
		w->w_nrtrace = w->w_nwtrace = w->w_nev = 0;
	vibefs_mutex_unlock(&w->w_lock);
}

/* Every write waits ms before it is done (0: no wait). */
static inline void
wdev_set_delay(struct wdev *w, unsigned ms)
{
	vibefs_mutex_lock(&w->w_lock);
	w->w_delay_ms = ms;
	vibefs_mutex_unlock(&w->w_lock);
}

/*
 * Holds the writes of the threads with these ids (see ti_hold_id) until
 * another call lets them go. Unlike a delay, it does not depend on how fast
 * the machine is.
 */
static inline void
wdev_hold(struct wdev *w, unsigned ids)
{
	vibefs_mutex_lock(&w->w_lock);
	w->w_hold = ids;
	vibefs_mutex_unlock(&w->w_lock);
}

/* Waits for a thread of this id to be held in a write (0: a minute passed). */
static inline int
wdev_wait_held(struct wdev *w, unsigned id)
{
	unsigned held = 0, i;

	for (i = 0; i < 60000 && !held; i++) {
		if (i > 0)
			usleep(1000);
		vibefs_mutex_lock(&w->w_lock);
		held = w->w_held & id;
		vibefs_mutex_unlock(&w->w_lock);
	}
	return held != 0;
}

/* Every read waits ms before it is done (0: no wait). */
static inline void
wdev_set_rdelay(struct wdev *w, unsigned ms)
{
	vibefs_mutex_lock(&w->w_lock);
	w->w_rdelay_ms = ms;
	vibefs_mutex_unlock(&w->w_lock);
}

/* Reads that started waiting, since the device was made. */
static inline unsigned
wdev_rslow(struct wdev *w)
{
	unsigned n;

	vibefs_mutex_lock(&w->w_lock);
	n = w->w_rslow;
	vibefs_mutex_unlock(&w->w_lock);
	return n;
}

/* Writes that started waiting, since the device was made. */
static inline unsigned
wdev_slow(struct wdev *w)
{
	unsigned n;

	vibefs_mutex_lock(&w->w_lock);
	n = w->w_slow;
	vibefs_mutex_unlock(&w->w_lock);
	return n;
}

/* Every write and flush fails while fail is set. */
static inline void
wdev_set_fail(struct wdev *w, int fail)
{
	wdev_set_fail_range(w, fail, 0, UINT64_MAX);
}

static inline unsigned
wdev_writes(struct wdev *w)
{
	unsigned n;

	vibefs_mutex_lock(&w->w_lock);
	n = w->w_writes;
	vibefs_mutex_unlock(&w->w_lock);
	return n;
}

static inline unsigned
wdev_flushes(struct wdev *w)
{
	unsigned n;

	vibefs_mutex_lock(&w->w_lock);
	n = w->w_flushes;
	vibefs_mutex_unlock(&w->w_lock);
	return n;
}

struct timg {
	int		n;
	char		path[TI_MAXDISKS][160];
	struct wdev	*w[TI_MAXDISKS];
	struct vibefs_dev *dev[TI_MAXDISKS];
	vibefs_uuid_t	meta;
	uint32_t	seed;
};

/* n disks of size bytes each; regions of 256 MiB, data blocks of 2^dshift. */
static inline void
timg_make_ex(struct timg *t, const char *tag, int n, uint64_t size,
    int multihost, unsigned dshift)
{
	struct vibefs_mkfs_params p;
	struct vibefs_mkfs_result res;
	const char *dir = getenv("TMPDIR");
	char msg[256];
	int i, error;

	if (dir == NULL || strlen(dir) > 100)
		dir = "/tmp";
	memset(t, 0, sizeof(*t));
	t->n = n;
	for (i = 0; i < n; i++) {
		snprintf(t->path[i], sizeof(t->path[i]), "%s/vibefs-%s-%ld-%d",
		    dir, tag, (long)getpid(), i);
		unlink(t->path[i]);
		CHECK(vibefs_user_image_create(t->path[i], size) == 0);
		t->w[i] = wdev_open(t->path[i], 512);
		CHECK(t->w[i] != NULL);
		if (t->w[i] == NULL)
			exit(1);
		t->dev[i] = &t->w[i]->w_dev;
	}
	vibefs_mkfs_defaults(&p);
	p.mp_name = "test";
	p.mp_region_shift = 28;
	p.mp_data_shift = dshift;
	p.mp_multihost = multihost;
	p.mp_journal_blocks = ti_journal_blocks >= 0 ?
	    (uint64_t)ti_journal_blocks : 2048;
	p.mp_journal_small = 1;
	error = vibefs_mkfs(&p, t->dev, (unsigned)n, &res, msg, sizeof(msg));
	CHECK(error == 0);
	if (error != 0) {
		fprintf(stderr, "mkfs: %s\n", msg);
		exit(1);
	}
	t->meta = res.mr_meta_uuid;
	t->seed = vibefs_meta_crc_seed(&t->meta);
}

/* Data blocks of 4 KiB. */
static inline void
timg_make(struct timg *t, const char *tag, int n, uint64_t size,
    int multihost)
{
	timg_make_ex(t, tag, n, size, multihost, 12);
}

static inline void
timg_close(struct timg *t)
{
	int i;

	for (i = 0; i < t->n; i++) {
		if (t->dev[i] != NULL)
			vibefs_dev_close(t->dev[i]);
		t->dev[i] = NULL;
		unlink(t->path[i]);
	}
}

/*
 * Reads label l (0 primary, 1 backup) of a device straight from it.
 * Returns the VIBEFS_CHK_* result, or -1 if it cannot be read.
 */
static inline int
timg_label(struct vibefs_dev *dev, int l, struct vibefs_sb *sb,
    struct vibefs_member *mem, uint32_t *nm)
{
	struct vibefs_fs_disk fd;
	uint32_t n;
	int chk;

	if (vibefs_fs_probe_dev(dev, &fd, NULL, &n) != 0)
		return -1;
	if (vibefs_label_read(dev, fd.fd_part_off, l == 0 ?
	    VIBEFS_LABEL_PRIMARY : vibefs_label_backup_pos(fd.fd_part_blocks),
	    sb, mem, nm, &chk) != 0)
		return -1;
	return chk;
}

/*
 * Rewrites both labels of every disk through functions: fn changes the
 * superblock, mfn the member table (either may be NULL).
 */
static inline void
timg_edit_labels_ex(struct timg *t, void (*fn)(struct vibefs_sb *),
    void (*mfn)(struct vibefs_member *, uint32_t))
{
	struct vibefs_fs_disk fd;
	struct vibefs_sb *sb = malloc(sizeof(*sb));
	struct vibefs_member *mem = malloc(VIBEFS_MEMBERS_MAX * sizeof(*mem));
	uint32_t n;
	int i, l, chk;

	for (i = 0; i < t->n; i++) {
		CHECK(vibefs_fs_probe_dev(t->dev[i], &fd, NULL, &n) == 0);
		for (l = 0; l < 2; l++) {
			uint64_t pos = l == 0 ? VIBEFS_LABEL_PRIMARY :
			    vibefs_label_backup_pos(fd.fd_part_blocks);

			CHECK(vibefs_label_read(t->dev[i], fd.fd_part_off, pos,
			    sb, mem, &n, &chk) == 0 && chk == VIBEFS_CHK_OK);
			if (fn != NULL)
				fn(sb);
			if (mfn != NULL)
				mfn(mem, n);
			CHECK(vibefs_label_write(t->dev[i], fd.fd_part_off, pos,
			    sb, mem, n) == 0);
		}
	}
	free(mem);
	free(sb);
}

/* Rewrites both labels of every disk through a function. */
static inline void
timg_edit_labels(struct timg *t, void (*fn)(struct vibefs_sb *))
{
	timg_edit_labels_ex(t, fn, NULL);
}

static inline void
ti_sleep_ms(unsigned ms)
{
	struct timespec ts;

	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (long)(ms % 1000) * 1000000L;
	while (nanosleep(&ts, &ts) != 0)
		;
}

#endif /* !VIBEFS_TESTIMG_H */
