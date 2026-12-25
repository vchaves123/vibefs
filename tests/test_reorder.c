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
 * Power cuts with the writes out of order.  test_journal cuts the writes
 * in the order they were made; a disk with a volatile cache may keep any
 * of the writes made since its last flush and lose the others, or keep a
 * write of many sectors only in part.  Here every write and flush of a
 * workload is recorded, and then images are built as such a disk could be
 * left: what a flush of its disk covered is there, and of the rest any
 * subset, maybe torn at sector boundaries.  Each image must mount (the
 * journal replayed), pass the check, and hold exactly what the file system
 * held after the last sync that had returned, or after the next one.
 *
 * Two things known to differ are counted and reported, not failed: blocks
 * freed just before the cut stay marked in use until fsck, and a file
 * truncated after the last sync may show its old size with zeros up to the
 * end of the block of the new one.
 *
 * Not covered: a cut during the recovery itself, and in the workload no
 * overwrite in place, holes, links, attributes or trees of many nodes.
 *
 * VIBEFS_REORDER_TRIALS: random images per scenario (default 100).
 * VIBEFS_REORDER_SEED: seed of the workload and of the choices.
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vibefs_check.h"
#include "vibefs_ctl.h"
#include "vibefs_journal.h"
#include "vibefs_meta.h"
#include "vibefs_region.h"
#include "vibefs_dir.h"
#include "vibefs_fsread.h"
#include "vibefs_inode.h"
#include "vibefs_mount.h"
#include "vibefs_vfs.h"

#include "vibefs_test.h"
#include "vibefs_testimg.h"

#define MS		1000000ull
#define MIB		(1ull << 20)
#define SECTOR		512u

static const uint8_t host[16] = { 0xd1, 0xd2, 0xd3, 0xd4, 5, 6, 7, 8,
    9, 10, 11, 12, 13, 14, 15, 16 };
static const struct vibefs_cred ROOT = { 0, 0, NULL, 0, 1 };

static struct timg ti;
static char msg[256];
static struct vibefs_vfs *V;

static uint64_t rng;

static unsigned
rnd(unsigned n)
{
	rng = rng * 6364136223846793005ull + 1442695040888963407ull;
	return (unsigned)((rng >> 33) % n);
}

static void *
xalloc(size_t n)
{
	void *p = malloc(n);

	if (p == NULL) {
		fprintf(stderr, "test_reorder: out of memory\n");
		exit(1);
	}
	return p;
}

/* ---- The recording disk ---------------------------------------------- */

/* One write or flush of the workload, or one write to take back. */
struct ev {
	int		disk;
	int		flush;
	uint64_t	off;
	size_t		len;
	uint8_t		*data, *old;
};

struct evlog {
	struct ev	*e;
	size_t		n, cap;
};

static struct evlog work;	/* the workload */
static struct evlog undo;	/* what one trial wrote */
static enum { REC_OFF, REC_WORK, REC_UNDO } rec;
static vibefs_mutex_t rec_lock;

static struct ev *
ev_add(struct evlog *l)
{
	if (l->n == l->cap) {
		l->cap = l->cap != 0 ? l->cap * 2 : 256;
		l->e = realloc(l->e, l->cap * sizeof(*l->e));
		if (l->e == NULL) {
			fprintf(stderr, "test_reorder: out of memory\n");
			exit(1);
		}
	}
	memset(&l->e[l->n], 0, sizeof(l->e[0]));
	return &l->e[l->n++];
}

struct rdev {
	struct vibefs_dev r_dev;
	struct vibefs_dev *r_inner;
	int		r_disk;
};

static int
r_read(struct vibefs_dev *dev, uint64_t off, void *buf, size_t len)
{
	struct rdev *r = dev->dv_priv;

	return vibefs_dev_read(r->r_inner, off, buf, len);
}

static int
r_write(struct vibefs_dev *dev, uint64_t off, const void *buf, size_t len)
{
	struct rdev *r = dev->dv_priv;
	int error = 0;

	vibefs_mutex_lock(&rec_lock);
	if (rec != REC_OFF) {
		struct ev *e = ev_add(rec == REC_WORK ? &work : &undo);

		e->disk = r->r_disk;
		e->off = off;
		e->len = len;
		e->old = xalloc(len);
		error = vibefs_dev_read(r->r_inner, off, e->old, len);
		if (rec == REC_WORK) {
			e->data = xalloc(len);
			memcpy(e->data, buf, len);
		}
	}
	if (error == 0)
		error = vibefs_dev_write(r->r_inner, off, buf, len);
	vibefs_mutex_unlock(&rec_lock);
	return error;
}

static int
r_flush(struct vibefs_dev *dev)
{
	struct rdev *r = dev->dv_priv;

	vibefs_mutex_lock(&rec_lock);
	if (rec == REC_WORK) {
		struct ev *e = ev_add(&work);

		e->disk = r->r_disk;
		e->flush = 1;
	}
	vibefs_mutex_unlock(&rec_lock);
	/* The images are files of this test: nothing to make durable. */
	return 0;
}

static void
r_close(struct vibefs_dev *dev)
{
	struct rdev *r = dev->dv_priv;

	vibefs_dev_close(r->r_inner);
	free(r);
}

static const struct vibefs_dev_ops r_ops = { r_read, r_write, r_flush,
    r_close, NULL, NULL, NULL };

static void
wrap_disks(void)
{
	int i;

	for (i = 0; i < ti.n; i++) {
		struct rdev *r = xalloc(sizeof(*r));

		r->r_inner = ti.dev[i];
		r->r_disk = i;
		r->r_dev = *ti.dev[i];
		r->r_dev.dv_ops = &r_ops;
		r->r_dev.dv_priv = r;
		ti.dev[i] = &r->r_dev;
	}
}

static struct vibefs_dev *
inner(int disk)
{
	return ((struct rdev *)ti.dev[disk]->dv_priv)->r_inner;
}

/* Takes back every write of a log, the last one first. */
static void
rewind_log(struct evlog *l)
{
	size_t i;

	for (i = l->n; i-- > 0; )
		if (!l->e[i].flush)
			CHECK(vibefs_dev_write(inner(l->e[i].disk), l->e[i].off,
			    l->e[i].old, l->e[i].len) == 0);
}

static void
free_log(struct evlog *l)
{
	size_t i;

	for (i = 0; i < l->n; i++) {
		free(l->e[i].data);
		free(l->e[i].old);
	}
	l->n = 0;
}

/* ---- The model of the name space ------------------------------------- */

#define NNAMES		12
#define NSLOT		(2 * NNAMES)	/* in the root, then in "d" */
#define NSYNC		7

struct mfile {
	uint32_t	len;
	unsigned	seed;		/* 0: no such name */
};

struct model {
	int		has_d;
	struct mfile	f[NSLOT];
};

static struct model snap[NSYNC + 1];

/*
 * The lengths the file of a seed was truncated to in a round.  The end of the
 * block of each is zeroed in place before the new size is committed, so a cut
 * in between shows the old size with zeros there.  Counted apart: it is what
 * this test found.
 */
#define NSEED		512
#define NCUT		8
static uint32_t cuts[NSYNC + 1][NSEED][NCUT];
static unsigned ncuts[NSYNC + 1][NSEED];
static int zeroed_tail;		/* differs() found only that */
static uint32_t dblock;		/* data block of the scenario */
static unsigned long ntail;
static size_t sync_end[NSYNC + 1];
static unsigned nsync;

static void
fill(uint8_t *buf, size_t len, unsigned seed)
{
	size_t i;

	for (i = 0; i < len; i++)
		buf[i] = (uint8_t)(seed * 131u + (unsigned)(i * 7u) +
		    (unsigned)(i >> 8) + (unsigned)(i >> 16) * 13u);
}

static int
vmount(void)
{
	struct vibefs_mount_args a;
	struct vibefs_vfs_args va;

	vibefs_mount_defaults(&a);
	a.ma_writeback_ns = 3600000 * MS;	/* only the syncs of the test */
	a.ma_host_id = host;
	a.ma_host_name = "host-r";
	memset(&va, 0, sizeof(va));
	va.va_flags = VIBEFS_VFS_STRICTATIME;
	V = NULL;
	msg[0] = '\0';
	return vibefs_vfs_mount(ti.dev, (unsigned)ti.n, &a, &va, &V, msg,
	    sizeof(msg));
}

static unsigned lookup_errors;

static struct vibefs_ic *
look(struct vibefs_ic *dir, const char *name)
{
	struct vibefs_ic *n = NULL;
	int error;

	error = vibefs_vfs_lookup(V, &ROOT, dir, name, strlen(name), &n);
	if (error != 0 && error != ENOENT) {
		lookup_errors++;
		fprintf(stderr, "lookup %s: errno %d\n", name, error);
	}
	return error != 0 ? NULL : n;
}

static void
put(struct vibefs_ic *n)
{
	if (n != NULL)
		CHECK(vibefs_vfs_put(V, n) == 0);
}

static void
slot_name(int s, char *name, size_t len)
{
	snprintf(name, len, "n%d", s % NNAMES);
}

/* Writes [from, to) of the contents of seed to a file. */
static void
write_range(struct vibefs_ic *n, unsigned seed, size_t from, size_t to)
{
	struct vibefs_vfile *f = NULL;
	uint8_t *buf = xalloc(to);
	size_t d = 0;

	fill(buf, to, seed);
	CHECK(vibefs_vfs_open(V, &ROOT, n, VIBEFS_OPEN_WRITE, &f) == 0);
	CHECK(vibefs_vfs_write(V, &ROOT, f, (int64_t)from, buf + from,
	    to - from, 0, &d) == 0 && d == to - from);
	CHECK(vibefs_vfs_close(V, f) == 0);
	free(buf);
}

static uint32_t
rnd_len(void)
{
	return rnd(8) == 0 ? 100000 + rnd(900000) : 1 + rnd(30000);
}

/* One random change, made in the file system and in the model. */
static void
change(struct model *m, struct vibefs_ic *root, struct vibefs_ic *d,
    unsigned *next_seed)
{
	struct vibefs_ic *dir, *ndir, *n = NULL;
	char name[16], nname[16];
	int s = (int)rnd(NSLOT), t, op;
	struct mfile *f = &m->f[s];

	dir = s < NNAMES ? root : d;
	slot_name(s, name, sizeof(name));
	if (f->seed == 0) {
		uint32_t len = rnd_len();

		CHECK(vibefs_vfs_create(V, &ROOT, dir, name, strlen(name),
		    0644, &n) == 0 && n != NULL);
		if (n == NULL)
			return;
		f->seed = ++*next_seed;
		f->len = len;
		write_range(n, f->seed, 0, len);
		put(n);
		return;
	}
	op = (int)rnd(4);
	if (op == 0) {
		CHECK(vibefs_vfs_unlink(V, &ROOT, dir, name,
		    strlen(name)) == 0);
		f->seed = 0;
	} else if (op == 1) {
		t = (int)rnd(NSLOT);
		if (t == s)
			return;
		ndir = t < NNAMES ? root : d;
		slot_name(t, nname, sizeof(nname));
		CHECK(vibefs_vfs_rename(V, &ROOT, dir, name, strlen(name), ndir,
		    nname, strlen(nname)) == 0);
		m->f[t] = *f;
		f->seed = 0;
	} else {
		n = look(dir, name);
		CHECK(n != NULL);
		if (n == NULL)
			return;
		if (op == 2) {
			uint32_t len = f->len + 1 + rnd(20000);

			write_range(n, f->seed, f->len, len);
			f->len = len;
		} else {
			struct vibefs_vsetattr sa;

			memset(&sa, 0, sizeof(sa));
			sa.sa_mask = VIBEFS_VA_SIZE;
			sa.sa_size = rnd(f->len + 1);
			CHECK(vibefs_vfs_setattr(V, &ROOT, n, &sa) == 0);
			f->len = (uint32_t)sa.sa_size;
			if (f->seed < NSEED && ncuts[nsync][f->seed] < NCUT)
				cuts[nsync][f->seed]
				    [ncuts[nsync][f->seed]++] = f->len;
		}
		put(n);
	}
}

/* Ends a sync: the state of the model is what must survive from now on. */
static void
do_sync(const struct model *m)
{
	CHECK(vibefs_vfs_sync(V) == 0);
	nsync++;
	snap[nsync] = *m;
	sync_end[nsync] = work.n;
}

static void
run_workload(void)
{
	struct vibefs_ic *root = NULL, *d = NULL;
	struct model m;
	unsigned next_seed = 0, r, i, ops;

	memset(&m, 0, sizeof(m));
	memset(snap, 0, sizeof(snap));
	memset(sync_end, 0, sizeof(sync_end));
	memset(ncuts, 0, sizeof(ncuts));
	nsync = 0;
	CHECK(vmount() == 0);
	if (V == NULL) {
		fprintf(stderr, "mount: %s\n", msg);
		exit(1);
	}
	CHECK(vibefs_vfs_sync(V) == 0);
	rec = REC_WORK;
	CHECK(vibefs_vfs_root(V, &root) == 0);
	CHECK(vibefs_vfs_mkdir(V, &ROOT, root, "d", 1, 0755, &d) == 0);
	m.has_d = 1;
	for (r = 0; r < NSYNC; r++) {
		/* The first rounds mostly create, the others reuse the space. */
		ops = 4 + rnd(12);
		for (i = 0; i < ops; i++)
			change(&m, root, d, &next_seed);
		do_sync(&m);
	}
	rec = REC_OFF;
	put(d);
	put(root);
	/* The machine stops here: nothing more is written. */
	vibefs_vfs_drop(V);
	V = NULL;
}

/* ---- Verification ---------------------------------------------------- */

/*
 * Is byte i in the part of a block that a truncation of the round zeroes in
 * place?  Not when the new length is kept in the inode, or ends a block.
 */
static int
in_zeroed(unsigned round, unsigned seed, size_t i)
{
	unsigned k;

	for (k = 0; k < ncuts[round][seed]; k++) {
		size_t c = cuts[round][seed][k];

		if (c > VIBEFS_INODE_DATA_SIZE && c % dblock != 0 && i >= c &&
		    i < (c / dblock + 1) * dblock)
			return 1;
	}
	return 0;
}

/* NULL if the mounted file system holds exactly m, else what differs. */
static const char *
differs(const struct model *m, unsigned round)
{
	static char why[128];
	struct vibefs_ic *root = NULL, *d = NULL, *n;
	int s;

	why[0] = '\0';
	lookup_errors = 0;
	if (vibefs_vfs_root(V, &root) != 0)
		return "no root";
	d = look(root, "d");
	if ((d != NULL) != m->has_d)
		snprintf(why, sizeof(why), "directory d %s",
		    d != NULL ? "should not be there" : "is missing");
	for (s = 0; why[0] == '\0' && s < NSLOT; s++) {
		const struct mfile *f = &m->f[s];
		struct vibefs_ic *dir = s < NNAMES ? root : d;
		struct vibefs_vattr va;
		struct vibefs_vfile *vf = NULL;
		uint8_t *want, *got;
		char name[16];
		size_t got_len = 0;

		if (dir == NULL)
			continue;
		slot_name(s, name, sizeof(name));
		n = look(dir, name);
		if ((n != NULL) != (f->seed != 0)) {
			snprintf(why, sizeof(why), "%s%s %s",
			    s < NNAMES ? "" : "d/", name,
			    n != NULL ? "should not be there" : "is missing");
			put(n);
			break;
		}
		if (n == NULL)
			continue;
		vibefs_vfs_getattr(V, n, &va);
		if (va.va_size != f->len) {
			snprintf(why, sizeof(why), "%s%s has %llu bytes, not %u",
			    s < NNAMES ? "" : "d/", name,
			    (unsigned long long)va.va_size, f->len);
		} else if (f->len != 0) {
			want = xalloc(f->len);
			got = xalloc(f->len);
			fill(want, f->len, f->seed);
			if (vibefs_vfs_open(V, &ROOT, n, VIBEFS_OPEN_READ,
			    &vf) != 0)
				snprintf(why, sizeof(why), "%s does not open",
				    name);
			else {
				if (vibefs_vfs_read(V, vf, 0, got, f->len,
				    &got_len) != 0 || got_len != f->len)
					snprintf(why, sizeof(why),
					    "%s does not read", name);
				else if (memcmp(want, got, f->len) != 0) {
					size_t b = 0;

					size_t i;
					int cut;

					while (want[b] == got[b])
						b++;
					cut = round < nsync && f->seed < NSEED;
					for (i = b; cut && i < f->len; i++)
						if (want[i] != got[i])
							cut = got[i] == 0 &&
							    in_zeroed(round,
							    f->seed, i);
					if (cut) {
						zeroed_tail = 1;
						CHECK(vibefs_vfs_close(V,
						    vf) == 0);
						free(want);
						free(got);
						put(n);
						continue;
					}
					snprintf(why, sizeof(why),
					    "%s%s: wrong data at byte %zu of %u",
					    s < NNAMES ? "" : "d/", name, b,
					    f->len);
				}
				CHECK(vibefs_vfs_close(V, vf) == 0);
			}
			free(want);
			free(got);
		}
		put(n);
	}
	put(d);
	put(root);
	if (why[0] == '\0' && lookup_errors != 0)
		snprintf(why, sizeof(why), "a lookup fails");
	return why[0] != '\0' ? why : NULL;
}

/*
 * Space marked in use that nothing uses is counted apart: blocks freed by a
 * transaction go back to the bitmap only in a later one, so a cut between
 * the two leaves them for fsck to give back.  Nothing is lost or shared.
 */
static unsigned nleaks, nother;
static unsigned long nleaky;

static void
report(void *arg, const char *problem)
{
	static unsigned said;

	(void)arg;
	if (strstr(problem, "marked in use but used by nothing") != NULL) {
		nleaks++;
		return;
	}
	nother++;
	if (said++ < 20)
		fprintf(stderr, "check: %s\n", problem);
}

static unsigned
fs_problems(void)
{
	struct vibefs_fs *fs;
	unsigned n = 0, np;

	if (vibefs_fs_open(ti.dev, (unsigned)ti.n, &fs, msg, sizeof(msg)) != 0) {
		fprintf(stderr, "open: %s\n", msg);
		return 1;
	}
	nleaks = nother = 0;
	if (vibefs_check(fs, report, &n, &np) != 0)
		nother++;
	vibefs_fs_close(fs);
	return nother;
}

/* ---- The crash images ------------------------------------------------ */

enum pick { PICK_NONE, PICK_ALL, PICK_DROP_ONE, PICK_ONLY_ONE, PICK_RANDOM };

static unsigned long ntrials, nfailed, npending_max;

/*
 * The power is cut after the first c events of the workload.  durable[i]
 * says a flush of its disk, before the cut, covered write i.
 */
static void
trial(size_t c, enum pick pick, size_t which)
{
	static uint8_t *durable;
	static size_t durable_cap;
	int flushed[TI_MAXDISKS] = { 0 };
	size_t i, k, np = 0, dropped = 0, torn = 0;
	const char *why = NULL;
	unsigned done = 0, problems;
	int error;

	if (c > durable_cap) {
		durable_cap = c + 1024;
		durable = realloc(durable, durable_cap);
		if (durable == NULL)
			exit(1);
	}
	for (i = c; i-- > 0; ) {
		if (work.e[i].flush)
			flushed[work.e[i].disk] = 1;
		else
			durable[i] = (uint8_t)flushed[work.e[i].disk];
	}
	for (i = 0; i < c; i++) {
		struct ev *e = &work.e[i];
		int keep = 1, part = 0;

		if (e->flush)
			continue;
		if (!durable[i]) {
			switch (pick) {
			case PICK_NONE:
				keep = 0;
				break;
			case PICK_ALL:
				break;
			case PICK_DROP_ONE:
				keep = np != which;
				break;
			case PICK_ONLY_ONE:
				keep = np == which;
				break;
			case PICK_RANDOM:
				keep = rnd(2);
				if (keep && e->len > SECTOR && rnd(8) == 0)
					part = 1;
				break;
			}
			np++;
		}
		if (!keep) {
			dropped++;
			continue;
		}
		if (part) {
			torn++;
			for (k = 0; k < e->len; k += SECTOR)
				if (rnd(2))
					CHECK(vibefs_dev_write(inner(e->disk),
					    e->off + k, e->data + k,
					    SECTOR) == 0);
		} else
			CHECK(vibefs_dev_write(inner(e->disk), e->off, e->data,
			    e->len) == 0);
	}
	if (np > npending_max)
		npending_max = np;
	while (done < nsync && sync_end[done + 1] <= c)
		done++;

	/* The writes of the recovery are taken back too: the log of undo. */
	rec = REC_UNDO;
	error = vmount();
	if (error != 0) {
		static char m[320];

		snprintf(m, sizeof(m), "does not mount: errno %d %s", error,
		    msg);
		why = m;
	} else {
		zeroed_tail = 0;
		why = differs(&snap[done], done);
		if (why != NULL && done < nsync) {
			static char first[128];

			snprintf(first, sizeof(first), "%s", why);
			if (differs(&snap[done + 1], nsync) == NULL) {
				why = NULL;
				zeroed_tail = 0;
			} else
				why = first;
		}
		if (zeroed_tail)
			ntail++;
		CHECK(vibefs_vfs_unmount(V, 0) == 0);
		V = NULL;
		problems = fs_problems();
		if (nleaks != 0)
			nleaky++;
		if (why == NULL && problems != 0)
			why = "the check finds problems";
	}
	rec = REC_OFF;

	/* Back to the image before the workload. */
	rewind_log(&undo);
	free_log(&undo);
	for (i = c; i-- > 0; )
		if (!work.e[i].flush)
			CHECK(vibefs_dev_write(inner(work.e[i].disk),
			    work.e[i].off, work.e[i].old,
			    work.e[i].len) == 0);

	ntrials++;
	if (why != NULL && nfailed++ < 15)
		fprintf(stderr, "  FAIL cut at event %zu of %zu (pick %d, "
		    "%zu): %zu pending, %zu lost, %zu torn, %u syncs done: "
		    "%s\n", c, work.n, (int)pick, which, np, dropped, torn,
		    done, why);
}

static size_t
pending_at(size_t c)
{
	int flushed[TI_MAXDISKS] = { 0 };
	size_t i, np = 0;

	for (i = c; i-- > 0; ) {
		if (work.e[i].flush)
			flushed[work.e[i].disk] = 1;
		else if (!flushed[work.e[i].disk])
			np++;
	}
	return np;
}

static void
scenario(const char *tag, int ndisks, unsigned dshift, unsigned long random,
    uint64_t seed)
{
	size_t c, np, w, nflush = 0, nwrite = 0;
	unsigned long r;

	rng = seed;
	dblock = 1u << dshift;
	ntrials = nfailed = npending_max = nleaky = ntail = 0;
	ti_journal_blocks = 2048;
	timg_make_ex(&ti, tag, ndisks, 300 * MIB, 0, dshift);
	wrap_disks();
	run_workload();
	for (c = 0; c < work.n; c++)
		if (work.e[c].flush)
			nflush++;
		else
			nwrite++;
	rewind_log(&work);

	/* Just before each flush: the most that can be out of order. */
	for (c = 0; c <= work.n; c++) {
		if (c < work.n && !work.e[c].flush)
			continue;
		np = pending_at(c);
		trial(c, PICK_NONE, 0);
		trial(c, PICK_ALL, 0);
		/* Every write alone missing, and alone present. */
		for (w = 0; w < np; w += np > 64 ? np / 64 : 1) {
			trial(c, PICK_DROP_ONE, w);
			trial(c, PICK_ONLY_ONE, w);
		}
		/* The last one, the commit block as a rule, is never skipped. */
		if (np > 64) {
			trial(c, PICK_DROP_ONE, np - 1);
			trial(c, PICK_ONLY_ONE, np - 1);
		}
	}
	for (r = 0; r < random; r++)
		trial(rnd((unsigned)work.n + 1), PICK_RANDOM, 0);

	fprintf(stderr, "reorder %s: %zu writes, %zu flushes, up to %lu "
	    "pending, %lu images, %lu bad, %lu with space leaked, "
	    "%lu with a zeroed tail\n", tag, nwrite, nflush, npending_max,
	    ntrials, nfailed, nleaky, ntail);
	CHECK(nfailed == 0);
	free_log(&work);
	timg_close(&ti);
}

int
main(void)
{
	const char *s = getenv("VIBEFS_REORDER_TRIALS");
	unsigned long random = s != NULL ? strtoul(s, NULL, 10) : 100;
	const char *ss = getenv("VIBEFS_REORDER_SEED");
	uint64_t seed = ss != NULL ? strtoull(ss, NULL, 10) : 1;

	vibefs_mutex_init(&rec_lock);
	fprintf(stderr, "reorder: seed %llu\n", (unsigned long long)seed);
	scenario("ro1", 1, 12, random, seed);
	scenario("ro2", 2, 12, random, seed + 1000);
	scenario("ro16", 1, 14, random, seed + 2000);
	return TEST_DONE("test_reorder");
}
