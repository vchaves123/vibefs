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


#include "vibefs_mirror.h"

void
vibefs_mirror_init(struct vibefs_mirror *mr)
{
	memset(mr, 0, sizeof(*mr));
	vibefs_mutex_init(&mr->mr_lock);
	vibefs_cond_init(&mr->mr_cv);
}

void
vibefs_mirror_destroy(struct vibefs_mirror *mr)
{
	vibefs_cond_destroy(&mr->mr_cv);
	vibefs_mutex_destroy(&mr->mr_lock);
}

unsigned
vibefs_mirror_enter(struct vibefs_mirror *mr)
{
	unsigned e;

	vibefs_mutex_lock(&mr->mr_lock);
	e = mr->mr_epoch & 1;
	mr->mr_inflight[e]++;
	vibefs_mutex_unlock(&mr->mr_lock);
	return e;
}

void
vibefs_mirror_leave(struct vibefs_mirror *mr, unsigned epoch)
{
	vibefs_mutex_lock(&mr->mr_lock);
	if (--mr->mr_inflight[epoch] == 0)
		vibefs_cond_broadcast(&mr->mr_cv);
	vibefs_mutex_unlock(&mr->mr_lock);
}

/* Only one drain at a time: the older of the two epochs is empty. */
void
vibefs_mirror_drain(struct vibefs_mirror *mr)
{
	unsigned old;

	vibefs_mutex_lock(&mr->mr_lock);
	old = mr->mr_epoch++ & 1;
	while (mr->mr_inflight[old] != 0)
		vibefs_cond_wait(&mr->mr_cv, &mr->mr_lock);
	vibefs_mutex_unlock(&mr->mr_lock);
}

enum { HIT_NONE, HIT_SRC, HIT_DST };

/*
 * Where [off, off + len) of dev is, against the stretch; mr_lock held. A
 * run of blocks never leaves its region, so it is all in or all out.
 */
static int
classify(const struct vibefs_mirror *mr, const struct vibefs_dev *dev,
    uint64_t off, uint64_t *rel)
{
	if (!mr->mr_on)
		return HIT_NONE;
	if (dev == mr->mr_sdev && off >= mr->mr_soff &&
	    off - mr->mr_soff < mr->mr_len) {
		*rel = off - mr->mr_soff;
		return HIT_SRC;
	}
	if (dev == mr->mr_ddev && off >= mr->mr_doff &&
	    off - mr->mr_doff < mr->mr_len) {
		*rel = off - mr->mr_doff;
		return HIT_DST;
	}
	return HIT_NONE;
}

static int
writes_overlap(const struct vibefs_mirror *mr, uint64_t lo, uint64_t hi)
{
	const struct vibefs_mirror_range *r;

	for (r = mr->mr_writes; r != NULL; r = r->next)
		if (lo < r->hi && r->lo < hi)
			return 1;
	return 0;
}

/* Waits for the blocks and takes them; mr_lock held. */
static void
range_take(struct vibefs_mirror *mr, struct vibefs_mirror_range *r,
    uint64_t lo, uint64_t hi)
{
	while ((lo < mr->mr_chi && mr->mr_clo < hi) ||
	    writes_overlap(mr, lo, hi))
		vibefs_cond_wait(&mr->mr_cv, &mr->mr_lock);
	r->lo = lo;
	r->hi = hi;
	r->next = mr->mr_writes;
	mr->mr_writes = r;
}

/*
 * Both writes have ended. Returns what the writer hears of the destination:
 * its error once the destination counts, else nothing (the move has it).
 */
static int
range_drop(struct vibefs_mirror *mr, struct vibefs_mirror_range *r, int error,
    int second)
{
	struct vibefs_mirror_range **p;

	vibefs_mutex_lock(&mr->mr_lock);
	if (error != 0 && mr->mr_error == 0)
		mr->mr_error = error;
	for (p = &mr->mr_writes; *p != NULL; p = &(*p)->next)
		if (*p == r) {
			*p = r->next;
			break;
		}
	if (!mr->mr_strict)
		second = 0;
	vibefs_cond_broadcast(&mr->mr_cv);
	vibefs_mutex_unlock(&mr->mr_lock);
	return second;
}

int
vibefs_mirror_write(struct vibefs_mirror *mr, struct vibefs_dev *dev,
    uint64_t off, const void *buf, size_t len)
{
	struct vibefs_mirror_range r;
	struct vibefs_dev *ddev;
	uint64_t rel = 0, doff;
	int hit, error, second = 0, ordered;

	vibefs_mutex_lock(&mr->mr_lock);
	hit = classify(mr, dev, off, &rel);
	if (hit == HIT_NONE) {
		vibefs_mutex_unlock(&mr->mr_lock);
		return vibefs_dev_write(dev, off, buf, len);
	}
	range_take(mr, &r, rel, rel + len);
	ddev = mr->mr_ddev;
	doff = mr->mr_doff + rel;
	ordered = mr->mr_ordered;
	vibefs_mutex_unlock(&mr->mr_lock);

	if (hit == HIT_SRC && ordered) {
		second = vibefs_dev_write(ddev, doff, buf, len);
		if (second == 0)
			second = vibefs_dev_flush(ddev);
		/* The source does not move on without the destination. */
		error = second != 0 ? second :
		    vibefs_dev_write(dev, off, buf, len);
	} else {
		error = vibefs_dev_write(dev, off, buf, len);
		if (hit == HIT_SRC)
			second = vibefs_dev_write(ddev, doff, buf, len);
	}
	second = range_drop(mr, &r, error != 0 ? error : second, second);
	return error != 0 ? error : second;
}

/* A write that did not wait, and may be two. */
struct mwrite {
	struct vibefs_mirror *mr;
	struct vibefs_mirror_range range;
	vibefs_io_done_t done;
	void		*arg;
	unsigned	epoch;
	unsigned	left;		/* under mr_lock */
	int		tracked;
	int		error, second;
};

static void
mwrite_done(struct mwrite *w, int error, int second)
{
	struct vibefs_mirror *mr = w->mr;
	vibefs_io_done_t done;
	void *arg;
	unsigned left;

	vibefs_mutex_lock(&mr->mr_lock);
	if (error != 0)
		w->error = error;
	if (second != 0)
		w->second = second;
	left = --w->left;
	vibefs_mutex_unlock(&mr->mr_lock);
	if (left != 0)
		return;
	second = 0;
	if (w->tracked)
		second = range_drop(mr, &w->range,
		    w->error != 0 ? w->error : w->second, w->second);
	done = w->done;
	arg = w->arg;
	error = w->error != 0 ? w->error : second;
	vibefs_mirror_leave(mr, w->epoch);
	vibefs_os_iofree(w, sizeof(*w));
	done(arg, error);
}

static void
first_done(void *arg, int error)
{
	mwrite_done(arg, error, 0);
}

static void
second_done(void *arg, int error)
{
	mwrite_done(arg, 0, error);
}

void
vibefs_mirror_write_async(struct vibefs_mirror *mr, unsigned epoch,
    struct vibefs_dev *dev, uint64_t off, const void *buf, size_t len,
    vibefs_io_done_t done, void *arg)
{
	struct mwrite *w;
	struct vibefs_dev *ddev = NULL;
	uint64_t rel = 0, doff = 0;
	int hit, error;

	w = vibefs_os_ioalloc(sizeof(*w));
	if (w == NULL) {
		error = vibefs_mirror_write(mr, dev, off, buf, len);
		vibefs_mirror_leave(mr, epoch);
		done(arg, error);
		return;
	}
	w->mr = mr;
	w->done = done;
	w->arg = arg;
	w->epoch = epoch;
	w->left = 1;
	w->tracked = 0;
	w->error = w->second = 0;
	vibefs_mutex_lock(&mr->mr_lock);
	hit = classify(mr, dev, off, &rel);
	if (hit != HIT_NONE) {
		range_take(mr, &w->range, rel, rel + len);
		w->tracked = 1;
		if (hit == HIT_SRC) {
			w->left = 2;
			ddev = mr->mr_ddev;
			doff = mr->mr_doff + rel;
		}
	}
	vibefs_mutex_unlock(&mr->mr_lock);
	/* The second first: the last end frees w. */
	if (ddev != NULL)
		vibefs_dev_write_async(ddev, doff, buf, len, second_done, w);
	vibefs_dev_write_async(dev, off, buf, len, first_done, w);
}

int
vibefs_mirror_discard(struct vibefs_mirror *mr, struct vibefs_dev *dev,
    uint64_t off, uint64_t len)
{
	uint64_t rel = 0;
	int hit;

	/*
	 * TRIM is a hint: none on a stretch being moved, where it would have
	 * to be ordered with the copy too.
	 */
	vibefs_mutex_lock(&mr->mr_lock);
	hit = classify(mr, dev, off, &rel);
	vibefs_mutex_unlock(&mr->mr_lock);
	return hit != HIT_NONE ? 0 : vibefs_dev_discard(dev, off, len);
}

int
vibefs_mirror_flush(struct vibefs_mirror *mr, struct vibefs_dev *dev)
{
	struct vibefs_dev *ddev = NULL;
	int error, second = 0;

	vibefs_mutex_lock(&mr->mr_lock);
	if (mr->mr_on && dev == mr->mr_sdev && mr->mr_ddev != dev)
		ddev = mr->mr_ddev;
	vibefs_mutex_unlock(&mr->mr_lock);
	error = vibefs_dev_flush(dev);
	if (ddev != NULL)
		second = vibefs_dev_flush(ddev);
	if (error != 0)
		vibefs_mirror_failed(mr, dev, error);
	if (second != 0)
		vibefs_mirror_failed(mr, ddev, second);
	return error != 0 ? error : second;
}

void
vibefs_mirror_failed(struct vibefs_mirror *mr, const struct vibefs_dev *dev,
    int error)
{
	vibefs_mutex_lock(&mr->mr_lock);
	if (mr->mr_on && dev == mr->mr_ddev && mr->mr_error == 0)
		mr->mr_error = error;
	vibefs_mutex_unlock(&mr->mr_lock);
}

int
vibefs_mirror_commit(struct vibefs_mirror *mr)
{
	int error;

	vibefs_mutex_lock(&mr->mr_lock);
	error = mr->mr_error;
	if (error == 0)
		mr->mr_strict = 1;
	vibefs_mutex_unlock(&mr->mr_lock);
	return error;
}

void
vibefs_mirror_ordered(struct vibefs_mirror *mr, int on)
{
	vibefs_mutex_lock(&mr->mr_lock);
	mr->mr_ordered = on;
	vibefs_mutex_unlock(&mr->mr_lock);
}

void
vibefs_mirror_start(struct vibefs_mirror *mr, struct vibefs_dev *sdev,
    uint64_t soff, struct vibefs_dev *ddev, uint64_t doff, uint64_t len)
{
	vibefs_mutex_lock(&mr->mr_lock);
	mr->mr_sdev = sdev;
	mr->mr_ddev = ddev;
	mr->mr_soff = soff;
	mr->mr_doff = doff;
	mr->mr_len = len;
	mr->mr_clo = mr->mr_chi = 0;
	mr->mr_error = 0;
	mr->mr_strict = 0;
	mr->mr_ordered = 0;
	mr->mr_on = 1;
	vibefs_mutex_unlock(&mr->mr_lock);
	/* Those that began without it end before the copy starts. */
	vibefs_mirror_drain(mr);
}

int
vibefs_mirror_copy(struct vibefs_mirror *mr, uint64_t off, void *buf,
    size_t len)
{
	int error;

	vibefs_mutex_lock(&mr->mr_lock);
	/* Taken first, so that a stream of writes cannot keep it out. */
	mr->mr_clo = off;
	mr->mr_chi = off + len;
	while (writes_overlap(mr, off, off + len))
		vibefs_cond_wait(&mr->mr_cv, &mr->mr_lock);
	vibefs_mutex_unlock(&mr->mr_lock);

	error = vibefs_dev_read(mr->mr_sdev, mr->mr_soff + off, buf, len);
	if (error == 0)
		error = vibefs_dev_write(mr->mr_ddev, mr->mr_doff + off, buf,
		    len);

	vibefs_mutex_lock(&mr->mr_lock);
	mr->mr_clo = mr->mr_chi = 0;
	vibefs_cond_broadcast(&mr->mr_cv);
	vibefs_mutex_unlock(&mr->mr_lock);
	return error;
}

int
vibefs_mirror_error(struct vibefs_mirror *mr)
{
	int error;

	vibefs_mutex_lock(&mr->mr_lock);
	error = mr->mr_error;
	vibefs_mutex_unlock(&mr->mr_lock);
	return error;
}

void
vibefs_mirror_stop(struct vibefs_mirror *mr)
{
	vibefs_mutex_lock(&mr->mr_lock);
	mr->mr_on = 0;
	vibefs_mutex_unlock(&mr->mr_lock);
	vibefs_mirror_drain(mr);
}
