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
 * Data of regular files and links: the extent map (extents in the
 * inode, or a B+ tree of them), reading, writing, truncation and
 * fallocate. See vibefs_inode.h for the rules.
 *
 * Everything here runs with the I/O lock of the inode (shared to read,
 * exclusive to change) and takes ic_lock around the inode and the
 * extent map; data blocks are read and written with ic_lock released
 * when only the I/O lock is needed to keep the map still.
 *
 * Order of events in a change: data blocks first, then the extent map
 * and the size in the inode in memory, then the inode is stored in the
 * cache (fo_commit), and only then are blocks the change gave up handed
 * to the allocator: nothing on the disk may point to a block when it can
 * be reused. B+ tree nodes freed by a change are held by the store of
 * the tree until the same moment.
 *
 * A change whose size has no bound is made in steps, each one a
 * transaction of its own that leaves the file whole: a step counts what it
 * may dirty (fo_take) and stops before its budget ends, with fo_more set.
 * The caller leaves the gate, enters it again and asks for the next one
 * (struct vibefs_step).
 */

#include "vibefs_btree.h"
#include "vibefs_inode_priv.h"
#include "vibefs_meta.h"

#define BSHIFT		VIBEFS_META_SHIFT
#define BSIZE		VIBEFS_META_SIZE
#define INLINE_MAX	VIBEFS_INODE_DATA_SIZE
/* 2^63 bytes, in blocks: the offset of an extent stays below it. */
#define EXT_BLOCKS_MAX	VIBEFS_EXT_OFF_MAX
/* Longest extent made by merging; a multiple of any data block. */
#define EXT_LEN_MAX	(1ull << 31)
/* An extent tree goes back into the inode when it has this few. */
#define ARR_BACK_MAX	10
/* Data runs waiting to be freed after a commit. */
#define FL_MAX		24
/* Nodes remembered, to give back after a failed conversion. */
#define NEW_MAX		4
/*
 * What a step may dirty, by the counts below. The rest of VIBEFS_TXN_FULL is
 * for what every step may do besides: the inode, the orphan record, the
 * block cut by a truncation, the inode freed at the end.
 */
#define STEP_BUDGET	170u
/* Data blocks taken or given back at once: 8 bitmap blocks. */
#define RUN_MAX		(8u * VIBEFS_BITMAP_BITS)
/* The region header and the bitmap blocks of a run of n data blocks. */
#define COST_RUN(n)	((unsigned)((n) / VIBEFS_BITMAP_BITS) + 3)
/*
 * A tree of level l: an extent marked written, or put in with its merges,
 * and an extent taken out. Every node that changes, and two blocks of the
 * allocator for each one taken or given back.
 */
#define COST_PUT(l)	(12 * (l) + 9)
#define COST_DEL(l)	(4 * (l) + 4)

/* An extent in host order. */
struct ext {
	uint64_t	off;		/* 4 KiB blocks */
	vibefs_baddr_t	addr;
	uint32_t	len;		/* 4 KiB blocks */
	uint32_t	flags;		/* VIBEFS_EXT_UNWRITTEN or 0 */
};

/* One operation on one file, with ic_lock held. */
struct fop {
	struct vibefs_ic *fo_ic;
	struct vibefs_ictx *fo_ix;
	struct vibefs_cache_store fo_st;
	struct vibefs_bt_tree fo_t;
	int		fo_releasing;
	vibefs_baddr_t	fo_new[NEW_MAX];
	unsigned	fo_nnew;
	struct {
		vibefs_baddr_t addr;
		uint32_t n;
	} fo_fl[FL_MAX];
	unsigned	fo_nfl;
	unsigned	fo_budget;	/* 0: not known yet */
	unsigned	fo_used;
	int		fo_more;	/* the budget ended before the work */
	int		fo_put;		/* put the inode once unlocked */
	uint8_t		*fo_buf;	/* one block */
};

static void
blocks_add(struct vibefs_ic *ic, uint64_t n)
{
	vibefs_le64_set(&ic->ic_di.i_blocks,
	    vibefs_le64_get(&ic->ic_di.i_blocks) + n);
}

static void
blocks_sub(struct vibefs_ic *ic, uint64_t n)
{
	uint64_t b = vibefs_le64_get(&ic->ic_di.i_blocks);

	if (n > b) {
		vibefs_os_log(VIBEFS_LOG_ERR, "inode %#llx: block count %llu "
		    "below %llu", (unsigned long long)ic->ic_num,
		    (unsigned long long)b, (unsigned long long)n);
		n = b;
	}
	vibefs_le64_set(&ic->ic_di.i_blocks, b - n);
}

static uint64_t
isize(const struct vibefs_ic *ic)
{
	return vibefs_ic_size(ic);
}

static void
set_isize(struct vibefs_ic *ic, uint64_t size)
{
	vibefs_le64_set(&ic->ic_di.i_size, size);
	ic->ic_msize = 0;
}

/* Data was stored up to pos: the size on the disk follows. */
static void
grow_isize(struct vibefs_ic *ic, uint64_t pos)
{
	if (pos <= vibefs_le64_get(&ic->ic_di.i_size))
		return;
	vibefs_le64_set(&ic->ic_di.i_size, pos);
	if (ic->ic_msize <= pos)
		ic->ic_msize = 0;
}

static uint64_t
roundup_u(uint64_t v, uint32_t unit)
{
	return (v + unit - 1) / unit * unit;
}

/*
 * Tree store callbacks: node blocks count in i_blocks, and the last few
 * taken are remembered.
 */
static int
fo_alloc(void *arg, vibefs_baddr_t hint, vibefs_baddr_t *addr)
{
	struct fop *fo = arg;
	int error;

	error = vibefs_alloc_bt_alloc(fo->fo_ix->ix_alloc, hint, addr);
	if (error == 0) {
		blocks_add(fo->fo_ic, 1);
		if (fo->fo_nnew < NEW_MAX)
			fo->fo_new[fo->fo_nnew++] = *addr;
	}
	return error;
}

/* Only reached when a node is freed outright: held nodes come here later. */
static void
fo_free(void *arg, vibefs_baddr_t addr)
{
	struct fop *fo = arg;

	if (!fo->fo_releasing)
		blocks_sub(fo->fo_ic, 1);
	vibefs_alloc_bt_free(fo->fo_ix->ix_alloc, addr);
}

/*
 * Starts an operation. It lives on the heap (about 900 bytes: too much for
 * a kernel stack) until fo_close, which frees it: nothing of it is read
 * after that. ENOMEM: nothing was changed, and *fop is NULL.
 */
static int
fo_open(struct fop **fop, struct vibefs_ic *ic)
{
	struct vibefs_ictx *ix = ic->ic_ix;
	struct fop *fo;

	*fop = NULL;
	fo = vibefs_os_alloc(sizeof(*fo));
	if (fo == NULL)
		return ENOMEM;
	fo->fo_buf = vibefs_os_alloc(BSIZE);
	if (fo->fo_buf == NULL) {
		vibefs_os_free(fo, sizeof(*fo));
		return ENOMEM;
	}
	fo->fo_ic = ic;
	fo->fo_ix = ix;
	vibefs_cache_store_init(&fo->fo_st, ix->ix_cache, fo_alloc, fo_free, fo);
	fo->fo_st.cs_defer = 1;
	fo->fo_t.bt_store = &fo->fo_st.cs_store;
	fo->fo_t.bt_meta = &ix->ix_fs->fs_meta;
	fo->fo_t.bt_owner = ic->ic_num;
	fo->fo_t.bt_type = VIBEFS_T_EXTENTS;
	fo->fo_t.bt_iroot = &ic->ic_di.i_u.root;
	*fop = fo;
	return 0;
}

static void
fo_close(struct fop *fo)
{
	vibefs_os_free(fo->fo_buf, BSIZE);
	vibefs_os_free(fo, sizeof(*fo));
}

/*
 * Stores the inode, then hands over what the changes since the last
 * commit freed. If the inode cannot be stored the nodes and runs are
 * leaked (a check finds them): something on the disk may still point
 * to them.
 */
static int
fo_commit(struct fop *fo)
{
	struct vibefs_ic *ic = fo->fo_ic;
	unsigned i;
	int error;

	blocks_sub(ic, fo->fo_st.cs_nheld);
	error = vibefs_ic_store(ic);
	if (error != 0) {
		if (fo->fo_st.cs_nheld > 0 || fo->fo_nfl > 0)
			vibefs_os_log(VIBEFS_LOG_ERR, "inode %#llx: not "
			    "stored (errno %d); %u tree nodes and %u data "
			    "runs leaked", (unsigned long long)ic->ic_num,
			    error, fo->fo_st.cs_nheld, fo->fo_nfl);
		fo->fo_st.cs_nheld = 0;
	} else {
		fo->fo_releasing = 1;
		vibefs_cache_store_release(&fo->fo_st);
		fo->fo_releasing = 0;
		for (i = 0; i < fo->fo_nfl; i++)
			vibefs_alloc_free(fo->fo_ix->ix_alloc,
			    fo->fo_fl[i].addr, fo->fo_fl[i].n,
			    VIBEFS_ALLOC_DATA);
	}
	fo->fo_nfl = 0;
	fo->fo_nnew = 0;
	return error;
}

/* Before a run leaves the map: a place in the queue below. */
static int
fo_queue_room(struct fop *fo)
{
	return fo->fo_nfl == FL_MAX ? fo_commit(fo) : 0;
}

/* Queues a run of data blocks to free after the next commit. */
static void
fo_queue_free(struct fop *fo, vibefs_baddr_t addr, uint32_t n)
{
	fo->fo_fl[fo->fo_nfl].addr = addr;
	fo->fo_fl[fo->fo_nfl].n = n;
	fo->fo_nfl++;
	blocks_sub(fo->fo_ic, n);
}

static unsigned
fo_budget(struct fop *fo)
{
	unsigned cap;

	if (fo->fo_budget == 0) {
		cap = vibefs_cache_capacity(fo->fo_ix->ix_cache);
		fo->fo_budget = cap / 2 < STEP_BUDGET ? cap / 2 : STEP_BUDGET;
		if (fo->fo_budget == 0)
			fo->fo_budget = 1;
	}
	return fo->fo_budget;
}

/*
 * May this step dirty n blocks more? The first piece always goes, or a step
 * could do nothing.
 */
static int
fo_take(struct fop *fo, unsigned n)
{
	if (fo->fo_more)
		return 0;
	if (fo->fo_used != 0 && fo->fo_used + n > fo_budget(fo)) {
		fo->fo_more = 1;
		return 0;
	}
	fo->fo_used += n;
	return 1;
}

/*
 * Extents.
 */

static void
ext_get(const struct vibefs_extent *d, struct ext *e)
{
	e->off = vibefs_le64_get(&d->e_off);
	e->addr = vibefs_le64_get(&d->e_addr);
	e->len = vibefs_le32_get(&d->e_len);
	e->flags = vibefs_le32_get(&d->e_flags);
}

static void
ext_put(struct vibefs_extent *d, const struct ext *e)
{
	vibefs_le64_set(&d->e_off, e->off);
	vibefs_le64_set(&d->e_addr, e->addr);
	vibefs_le32_set(&d->e_len, e->len);
	vibefs_le32_set(&d->e_flags, e->flags);
}

/* An extent a file may have: whole data blocks, aligned, in a region. */
static int
ext_sane(const struct vibefs_ictx *ix, const struct ext *e)
{
	uint32_t rsize = vibefs_fs_region_size(ix->ix_fs,
	    vibefs_baddr_region(e->addr));
	uint32_t blk = vibefs_baddr_block(e->addr), dpb = ix->ix_dpb;

	if (e->len == 0 || e->off >= EXT_BLOCKS_MAX ||
	    e->len > EXT_BLOCKS_MAX - e->off)
		return EBADMSG;
	if (e->off % dpb != 0 || e->len % dpb != 0 || blk % dpb != 0)
		return EBADMSG;
	if (rsize == 0 || blk >= rsize || e->len > rsize - blk)
		return EBADMSG;
	if ((e->flags & ~VIBEFS_EXT_UNWRITTEN) != 0)
		return EBADMSG;
	return 0;
}

static int
ext_can_merge(const struct ext *a, const struct ext *b)
{
	return a->flags == b->flags && a->off + a->len == b->off &&
	    a->addr + a->len == b->addr &&
	    (uint64_t)a->len + b->len <= EXT_LEN_MAX;
}

static unsigned
arr_count(const struct vibefs_ic *ic)
{
	return vibefs_le16_get(&ic->ic_di.i_u.ext.ie_count);
}

/* The map is an array in the inode. */
static int
is_arr(const struct vibefs_ic *ic)
{
	return ic->ic_di.i_format == VIBEFS_IFMT_EXTENTS;
}

/* Level of the map for the counts; 1 for an array about to be a tree. */
static unsigned
fo_level(const struct fop *fo)
{
	const struct vibefs_ic *ic = fo->fo_ic;

	if (ic->ic_di.i_format == VIBEFS_IFMT_EXTTREE)
		return vibefs_le16_get(&ic->ic_di.i_u.root.ir_level);
	return is_arr(ic) && arr_count(ic) + 2 > VIBEFS_INO_EXTENTS_MAX;
}

/* The extent of the tree with the greatest offset <= fb. 0 or ENOENT. */
static int
tree_floor(struct fop *fo, uint64_t fb, struct ext *e)
{
	struct vibefs_extent d;
	uint64_t key;
	unsigned size;
	int error;

	/* A record of another size is a damaged tree (the cap says too long). */
	error = vibefs_bt_find_cap(&fo->fo_t, fb, VIBEFS_BT_FLOOR, &key, &d,
	    sizeof(d), &size);
	if (error != 0)
		return error;
	if (size != sizeof(d))
		return EBADMSG;
	ext_get(&d, e);
	if (e->off != key)
		return EBADMSG;
	return ext_sane(fo->fo_ix, e);
}

/* The extent that covers block fb. 0, ENOENT (a hole) or an error. */
static int
em_find(struct fop *fo, uint64_t fb, struct ext *e)
{
	struct vibefs_ic *ic = fo->fo_ic;
	unsigned i, n;
	int error;

	if (is_arr(ic)) {
		n = arr_count(ic);
		if (n > VIBEFS_INO_EXTENTS_MAX)
			return EBADMSG;
		for (i = 0; i < n; i++) {
			ext_get(&ic->ic_di.i_u.ext.ie_ext[i], e);
			error = ext_sane(fo->fo_ix, e);
			if (error != 0)
				return error;
			if (fb >= e->off && fb - e->off < e->len)
				return 0;
		}
		return ENOENT;
	}
	if (ic->ic_di.i_format != VIBEFS_IFMT_EXTTREE)
		return EINVAL;
	error = tree_floor(fo, fb, e);
	if (error != 0)
		return error;
	return fb - e->off < e->len ? 0 : ENOENT;
}

struct nextctx {
	struct fop	*nc_fo;
	struct ext	nc_e;
	int		nc_error;
};

static int
em_next_cb(void *arg, uint64_t key, const uint8_t *rec, unsigned size)
{
	struct nextctx *c = arg;
	struct vibefs_extent d;

	if (size != sizeof(d)) {
		c->nc_error = EBADMSG;
		return 1;
	}
	memcpy(&d, rec, sizeof(d));
	ext_get(&d, &c->nc_e);
	if (c->nc_e.off != key)
		c->nc_error = EBADMSG;
	else
		c->nc_error = ext_sane(c->nc_fo->fo_ix, &c->nc_e);
	return 1;
}

/* The first extent that starts after block fb. 0 or ENOENT or an error. */
static int
em_next(struct fop *fo, uint64_t fb, struct ext *e)
{
	struct vibefs_ic *ic = fo->fo_ic;
	struct nextctx c;
	struct ext t;
	unsigned i, n;
	int error, found = 0;

	if (is_arr(ic)) {
		n = arr_count(ic);
		if (n > VIBEFS_INO_EXTENTS_MAX)
			return EBADMSG;
		for (i = 0; i < n; i++) {
			ext_get(&ic->ic_di.i_u.ext.ie_ext[i], &t);
			error = ext_sane(fo->fo_ix, &t);
			if (error != 0)
				return error;
			if (t.off > fb && (!found || t.off < e->off)) {
				*e = t;
				found = 1;
			}
		}
		return found ? 0 : ENOENT;
	}
	if (ic->ic_di.i_format != VIBEFS_IFMT_EXTTREE)
		return EINVAL;
	c.nc_fo = fo;
	c.nc_error = 0;
	error = vibefs_bt_iterate(&fo->fo_t, fb + 1, em_next_cb, &c);
	if (error == 0)
		return ENOENT;
	if (error != 1)
		return error;
	if (c.nc_error != 0)
		return c.nc_error;
	*e = c.nc_e;
	return 0;
}

/* The extent with the greatest offset. */
static int
em_last(struct fop *fo, struct ext *e)
{
	struct vibefs_ic *ic = fo->fo_ic;
	unsigned n;

	if (is_arr(ic)) {
		n = arr_count(ic);
		if (n > VIBEFS_INO_EXTENTS_MAX)
			return EBADMSG;
		if (n == 0)
			return ENOENT;
		ext_get(&ic->ic_di.i_u.ext.ie_ext[n - 1], e);
		return ext_sane(fo->fo_ix, e);
	}
	if (ic->ic_di.i_format != VIBEFS_IFMT_EXTTREE)
		return EINVAL;
	/* Offsets are below 2^51: a key above them finds the last. */
	return tree_floor(fo, EXT_BLOCKS_MAX, e);
}

static void
arr_put(struct vibefs_ic *ic, const struct ext *e)
{
	struct vibefs_ino_extents *x = &ic->ic_di.i_u.ext;
	struct ext t;
	unsigned n = arr_count(ic), i;

	for (i = 0; i < n; i++) {
		ext_get(&x->ie_ext[i], &t);
		if (t.off > e->off)
			break;
	}
	memmove(&x->ie_ext[i + 1], &x->ie_ext[i],
	    (n - i) * sizeof(x->ie_ext[0]));
	ext_put(&x->ie_ext[i], e);
	vibefs_le16_set(&x->ie_count, (uint16_t)(n + 1));
}

static int
arr_idx(const struct vibefs_ic *ic, uint64_t off)
{
	const struct vibefs_ino_extents *x = &ic->ic_di.i_u.ext;
	unsigned n = arr_count(ic), i;

	for (i = 0; i < n; i++)
		if (vibefs_le64_get(&x->ie_ext[i].e_off) == off)
			return (int)i;
	return -1;
}

static int
arr_set(struct vibefs_ic *ic, const struct ext *e)
{
	int i = arr_idx(ic, e->off);

	if (i < 0)
		return EBADMSG;
	ext_put(&ic->ic_di.i_u.ext.ie_ext[i], e);
	return 0;
}

static int
arr_del(struct vibefs_ic *ic, uint64_t off)
{
	struct vibefs_ino_extents *x = &ic->ic_di.i_u.ext;
	unsigned n = arr_count(ic);
	int i = arr_idx(ic, off);

	if (i < 0)
		return EBADMSG;
	memmove(&x->ie_ext[i], &x->ie_ext[i + 1],
	    (n - (unsigned)i - 1) * sizeof(x->ie_ext[0]));
	memset(&x->ie_ext[n - 1], 0, sizeof(x->ie_ext[0]));
	vibefs_le16_set(&x->ie_count, (uint16_t)(n - 1));
	return 0;
}

/*
 * The 13 extents of the inode become a B+ tree with the root in the
 * inode. Nothing changes if it fails.
 */
static int
em_to_tree(struct fop *fo)
{
	struct vibefs_ic *ic = fo->fo_ic;
	/* The copies are on the heap: the stack of the kernel is small. */
	struct save {
		struct vibefs_inode saved;
		struct vibefs_extent d[VIBEFS_INO_EXTENTS_MAX];
	} *sv;
	unsigned n = arr_count(ic), i;
	uint64_t off;
	int error = 0;

	sv = vibefs_os_alloc(sizeof(*sv));
	if (sv == NULL)
		return ENOMEM;
	memcpy(&sv->saved, &ic->ic_di, sizeof(sv->saved));
	memcpy(sv->d, ic->ic_di.i_u.ext.ie_ext, sizeof(sv->d));
	memset(&ic->ic_di.i_u, 0, sizeof(ic->ic_di.i_u));
	ic->ic_di.i_format = VIBEFS_IFMT_EXTTREE;
	vibefs_le16_set(&ic->ic_di.i_u.root.ir_level, 1);
	fo->fo_nnew = 0;
	for (i = 0; i < n && error == 0; i++) {
		off = vibefs_le64_get(&sv->d[i].e_off);
		error = vibefs_bt_insert(&fo->fo_t, off, &sv->d[i],
		    sizeof(sv->d[i]));
	}
	if (error != 0) {
		memcpy(&ic->ic_di, &sv->saved, sizeof(sv->saved));
		/* Everything the tree took here was ours; give it back. */
		fo->fo_st.cs_nheld = 0;
		for (i = 0; i < fo->fo_nnew; i++) {
			vibefs_cache_forget(fo->fo_ix->ix_cache, fo->fo_new[i]);
			vibefs_alloc_bt_free(fo->fo_ix->ix_alloc,
			    fo->fo_new[i]);
		}
		fo->fo_nnew = 0;
	}
	vibefs_os_free(sv, sizeof(*sv));
	return error;
}

static int
em_put(struct fop *fo, const struct ext *e)
{
	struct vibefs_ic *ic = fo->fo_ic;
	struct vibefs_extent d;
	int error;

	if (is_arr(ic)) {
		if (arr_count(ic) < VIBEFS_INO_EXTENTS_MAX) {
			arr_put(ic, e);
			return 0;
		}
		error = em_to_tree(fo);
		if (error != 0)
			return error;
	}
	ext_put(&d, e);
	error = vibefs_bt_insert(&fo->fo_t, e->off, &d, sizeof(d));
	return error == EEXIST ? EBADMSG : error;
}

/* Replaces the extent that has the same offset. */
static int
em_upd(struct fop *fo, const struct ext *e)
{
	struct vibefs_ic *ic = fo->fo_ic;
	struct vibefs_extent d;
	int error;

	if (is_arr(ic))
		return arr_set(ic, e);
	ext_put(&d, e);
	error = vibefs_bt_replace(&fo->fo_t, e->off, &d, sizeof(d));
	return error == ENOENT ? EBADMSG : error;
}

struct backctx {
	struct vibefs_extent b_d[ARR_BACK_MAX];
	unsigned	b_n;
	int		b_stop;
};

static int
back_cb(void *arg, uint64_t key, const uint8_t *rec, unsigned size)
{
	struct backctx *b = arg;

	(void)key;
	if (b->b_n == ARR_BACK_MAX || size != sizeof(b->b_d[0])) {
		b->b_stop = 1;
		return 1;
	}
	memcpy(&b->b_d[b->b_n++], rec, size);
	return 0;
}

/*
 * After a delete: an empty tree, or one leaf with few extents, goes
 * back into the inode. Failing to do it is not an error: the tree is
 * still right.
 */
static void
em_tree_to_arr(struct fop *fo)
{
	struct vibefs_ic *ic = fo->fo_ic;
	struct vibefs_ino_btroot *r = &ic->ic_di.i_u.root;
	struct backctx b;
	vibefs_baddr_t leaf;

	if (ic->ic_di.i_format != VIBEFS_IFMT_EXTTREE)
		return;
	if (vibefs_le16_get(&r->ir_count) == 0) {
		memset(&ic->ic_di.i_u, 0, sizeof(ic->ic_di.i_u));
		ic->ic_di.i_format = VIBEFS_IFMT_EXTENTS;
		return;
	}
	if (vibefs_le16_get(&r->ir_level) != 1 ||
	    vibefs_le16_get(&r->ir_count) != 1)
		return;
	leaf = vibefs_le64_get(&r->ir_ptrs[0].p_child);
	memset(&b, 0, sizeof(b));
	if (vibefs_bt_iterate(&fo->fo_t, 0, back_cb, &b) != 0 || b.b_stop ||
	    b.b_n == 0)
		return;
	memset(&ic->ic_di.i_u, 0, sizeof(ic->ic_di.i_u));
	ic->ic_di.i_format = VIBEFS_IFMT_EXTENTS;
	memcpy(ic->ic_di.i_u.ext.ie_ext, b.b_d, b.b_n * sizeof(b.b_d[0]));
	vibefs_le16_set(&ic->ic_di.i_u.ext.ie_count, (uint16_t)b.b_n);
	/* Held until the inode is stored; counted out of i_blocks then. */
	fo->fo_st.cs_store.bs_free(fo->fo_st.cs_store.bs_arg, leaf);
}

static int
em_del(struct fop *fo, uint64_t off)
{
	struct vibefs_ic *ic = fo->fo_ic;
	int error;

	if (is_arr(ic))
		return arr_del(ic, off);
	error = vibefs_bt_delete(&fo->fo_t, off);
	if (error == ENOENT)
		return EBADMSG;
	if (error == 0)
		em_tree_to_arr(fo);
	return error;
}

/*
 * A merge extended *e by len blocks but could not remove the
 * neighbour: shrinks it back so that no two extents cover the same
 * blocks. If that fails too the map is left overlapping; this is
 * logged and vibefs_check reports it.
 */
static void
em_undo_merge(struct fop *fo, struct ext *e, uint32_t len)
{
	int error;

	e->len -= len;
	error = em_upd(fo, e);
	if (error != 0)
		vibefs_os_log(VIBEFS_LOG_ERR, "inode %#llx: extents "
		    "overlap after a failed merge (errno %d)",
		    (unsigned long long)fo->fo_ic->ic_num, error);
}

/*
 * Merges the extent at off with the ones before and after it when they
 * continue it on disk, with the same flags.
 */
static int
em_coalesce(struct fop *fo, uint64_t off)
{
	struct ext cur, p, n;
	int error;

	error = em_find(fo, off, &cur);
	if (error != 0)
		return error == ENOENT ? EBADMSG : error;
	if (cur.off > 0) {
		error = em_find(fo, cur.off - 1, &p);
		if (error != 0 && error != ENOENT)
			return error;
		if (error == 0 && ext_can_merge(&p, &cur)) {
			p.len += cur.len;
			error = em_upd(fo, &p);
			if (error != 0)
				return error;
			error = em_del(fo, cur.off);
			if (error != 0) {
				em_undo_merge(fo, &p, cur.len);
				return error;
			}
			cur = p;
		}
	}
	error = em_find(fo, cur.off + cur.len, &n);
	if (error == ENOENT)
		return 0;
	if (error != 0)
		return error;
	if (n.off == cur.off + cur.len && ext_can_merge(&cur, &n)) {
		cur.len += n.len;
		error = em_upd(fo, &cur);
		if (error != 0)
			return error;
		error = em_del(fo, n.off);
		if (error != 0)
			em_undo_merge(fo, &cur, n.len);
	}
	return error;
}

/* Adds an extent whose blocks the file did not have. */
static int
em_add_new(struct fop *fo, const struct ext *e)
{
	int error;

	error = em_put(fo, e);
	if (error != 0)
		return error;
	blocks_add(fo->fo_ic, e->len);
	error = em_coalesce(fo, e->off);
	if (error != 0)
		vibefs_os_log(VIBEFS_LOG_WARN, "inode %#llx: extents not "
		    "merged (errno %d)", (unsigned long long)fo->fo_ic->ic_num,
		    error);
	return 0;
}

/*
 * The unwritten extent u has blocks a to a + n written now (whole data
 * blocks): it is cut in up to three. New pieces are inserted before the
 * old extent is changed, so that running out of space leaves it as it
 * was.
 */
static int
em_mark_written(struct fop *fo, const struct ext *u, uint64_t a, uint32_t n)
{
	struct ext mid, post, pre;
	uint32_t pre_len = (uint32_t)(a - u->off);
	uint64_t post_off = a + n;
	uint32_t post_len = (uint32_t)(u->off + u->len - post_off);
	int error, have_post = 0;

	mid.off = a;
	mid.addr = u->addr + pre_len;
	mid.len = n;
	mid.flags = 0;
	post.off = post_off;
	post.addr = u->addr + pre_len + n;
	post.len = post_len;
	post.flags = u->flags;
	pre = *u;
	pre.len = pre_len;

	if (post_len > 0) {
		error = em_put(fo, &post);
		if (error != 0)
			return error;
		have_post = 1;
	}
	if (pre_len > 0) {
		error = em_put(fo, &mid);
		if (error != 0) {
			if (have_post)
				(void)em_del(fo, post.off);
			return error;
		}
		error = em_upd(fo, &pre);
		if (error != 0) {
			(void)em_del(fo, mid.off);
			if (have_post)
				(void)em_del(fo, post.off);
			return error;
		}
	} else {
		error = em_upd(fo, &mid);	/* same key as u */
		if (error != 0) {
			if (have_post)
				(void)em_del(fo, post.off);
			return error;
		}
	}
	error = em_coalesce(fo, mid.off);
	if (error != 0)
		vibefs_os_log(VIBEFS_LOG_WARN, "inode %#llx: extents not "
		    "merged (errno %d)", (unsigned long long)fo->fo_ic->ic_num,
		    error);
	return 0;
}

/*
 * Data blocks.
 */

/*
 * Writes blocks fb to fb + n of a run at addr with the bytes of
 * [wstart, wend), which src holds (src is the byte wstart). A block the
 * range covers entirely goes straight out; one it covers in part is
 * read first (a written block) or completed with zeros (fresh: new,
 * or unwritten, so with nothing on the disk worth keeping); a block it
 * does not touch is written with zeros if fresh, else left alone.
 */
static int
fo_wblocks(struct fop *fo, int fresh, vibefs_baddr_t addr, uint64_t fb,
    uint32_t n, uint64_t wstart, uint64_t wend, const uint8_t *src)
{
	struct vibefs_fs *fs = fo->fo_ix->ix_fs;
	uint64_t bs, be, cs, ce;
	uint32_t i, j;
	int error;

	for (i = 0; i < n; i++) {
		bs = (fb + i) << BSHIFT;
		be = bs + BSIZE;
		cs = bs > wstart ? bs : wstart;
		ce = be < wend ? be : wend;
		if (cs >= ce) {
			if (!fresh)
				continue;
			memset(fo->fo_buf, 0, BSIZE);
			error = vibefs_fs_write(fs, addr + i, fo->fo_buf);
		} else if (cs == bs && ce == be) {
			/* Whole blocks that follow go out in the same request. */
			for (j = i + 1; j < n &&
			    ((fb + j + 1) << BSHIFT) <= wend; j++)
				;
			error = vibefs_fs_write_run(fs, addr + i, j - i,
			    src + (bs - wstart));
			if (error == 0)
				i = j - 1;
		} else {
			if (fresh)
				memset(fo->fo_buf, 0, BSIZE);
			else {
				error = vibefs_fs_read(fs, addr + i,
				    fo->fo_buf);
				if (error != 0)
					return error;
			}
			memcpy(fo->fo_buf + (cs - bs), src + (cs - wstart),
			    ce - cs);
			error = vibefs_fs_write(fs, addr + i, fo->fo_buf);
		}
		if (error != 0)
			return error;
	}
	return 0;
}

/*
 * The bytes of [rstart, rend) from blocks fb to fb + n of a run. The blocks
 * that the range covers entirely, one after the other, are read in one
 * request each; the one or two at the ends that it covers in part go
 * through a bounce buffer.
 */
static int
fo_rblocks(struct fop *fo, vibefs_baddr_t addr, uint64_t fb, uint32_t n,
    uint64_t rstart, uint64_t rend, uint8_t *dst)
{
	struct vibefs_fs *fs = fo->fo_ix->ix_fs;
	uint64_t bs, be, cs, ce;
	uint32_t i, j;
	int error;

	for (i = 0; i < n; i++) {
		bs = (fb + i) << BSHIFT;
		be = bs + BSIZE;
		cs = bs > rstart ? bs : rstart;
		ce = be < rend ? be : rend;
		if (cs >= ce)
			continue;
		if (cs == bs && ce == be) {
			/* How many whole blocks follow, this one included. */
			for (j = i + 1; j < n &&
			    ((fb + j + 1) << BSHIFT) <= rend; j++)
				;
			error = vibefs_fs_read_run(fs, addr + i, j - i,
			    dst + (bs - rstart));
			if (error != 0)
				return error;
			i = j - 1;
		} else {
			error = vibefs_fs_read(fs, addr + i, fo->fo_buf);
			if (error != 0)
				return error;
			memcpy(dst + (cs - rstart), fo->fo_buf + (cs - bs),
			    ce - cs);
		}
	}
	return 0;
}

/*
 * Allocation.
 */

/*
 * Near the end of the block before ufb, else near what the file has. A
 * file with no block yet: near the inode, unless its disk is much fuller
 * than another (0: the allocator picks).
 */
static vibefs_baddr_t
fo_goal(struct fop *fo, uint64_t ufb)
{
	vibefs_baddr_t ia;
	struct ext p;

	if (ufb > 0 && em_find(fo, ufb - 1, &p) == 0)
		return p.addr + p.len;
	if (fo->fo_ic->ic_di.i_format != VIBEFS_IFMT_INLINE &&
	    (em_find(fo, 0, &p) == 0 || em_next(fo, 0, &p) == 0))
		return p.addr + p.len;
	/* Next to the inode. */
	if (vibefs_fs_ino_addr(fo->fo_ix->ix_fs, fo->fo_ic->ic_num,
	    &ia) != 0 || vibefs_alloc_crowded(fo->fo_ix->ix_alloc,
	    vibefs_baddr_region(ia)))
		return 0;
	return ia;
}

/* A run of whole data blocks, as many as can be had up to want and RUN_MAX. */
static int
fo_alloc_run(struct fop *fo, uint64_t ufb, uint64_t want,
    vibefs_baddr_t *addr, uint32_t *got)
{
	struct vibefs_ictx *ix = fo->fo_ix;
	uint32_t dpb = ix->ix_dpb;
	uint32_t cap = ix->ix_fs->fs_full / dpb * dpb;
	uint32_t w;
	int error;

	if (cap > RUN_MAX && RUN_MAX >= dpb)
		cap = RUN_MAX / dpb * dpb;
	w = want > cap ? cap : (uint32_t)want;
	error = vibefs_alloc_blocks(ix->ix_alloc, fo_goal(fo, ufb), w, dpb,
	    VIBEFS_ALLOC_DATA, addr, got);
	if (error != 0)
		return error;
	if (*got == 0 || *got > w || *got % dpb != 0 ||
	    vibefs_baddr_block(*addr) % dpb != 0) {
		vibefs_os_log(VIBEFS_LOG_ERR, "allocator gave %u blocks at "
		    "%#llx for %u", *got, (unsigned long long)*addr, w);
		if (*got != 0 && *got <= w)
			vibefs_alloc_free(ix->ix_alloc, *addr, *got,
			    VIBEFS_ALLOC_DATA);
		return EIO;
	}
	return 0;
}

/*
 * An inline file becomes one with extents. Whatever bytes it has go to
 * a data block, written before the inode changes.
 */
static int
fo_inline_to_extents(struct fop *fo)
{
	struct vibefs_ic *ic = fo->fo_ic;
	struct vibefs_ictx *ix = fo->fo_ix;
	uint8_t data[INLINE_MAX];
	uint64_t size = isize(ic);
	vibefs_baddr_t addr = 0;
	uint32_t got = 0, i;
	int error;

	if (size > INLINE_MAX)
		return EBADMSG;
	if (size > 0) {
		memcpy(data, ic->ic_di.i_u.raw, size);
		error = vibefs_alloc_blocks(ix->ix_alloc, fo_goal(fo, 0),
		    ix->ix_dpb, ix->ix_dpb, VIBEFS_ALLOC_DATA, &addr, &got);
		if (error != 0)
			return error;
		if (got != ix->ix_dpb) {
			vibefs_alloc_free(ix->ix_alloc, addr, got,
			    VIBEFS_ALLOC_DATA);
			return EIO;
		}
		memset(fo->fo_buf, 0, BSIZE);
		memcpy(fo->fo_buf, data, size);
		error = vibefs_fs_write(ix->ix_fs, addr, fo->fo_buf);
		memset(fo->fo_buf, 0, BSIZE);
		for (i = 1; error == 0 && i < got; i++)
			error = vibefs_fs_write(ix->ix_fs, addr + i,
			    fo->fo_buf);
		if (error != 0) {
			vibefs_alloc_free(ix->ix_alloc, addr, got,
			    VIBEFS_ALLOC_DATA);
			return error;
		}
	}
	memset(&ic->ic_di.i_u, 0, sizeof(ic->ic_di.i_u));
	ic->ic_di.i_format = VIBEFS_IFMT_EXTENTS;
	if (size > 0) {
		struct ext e;

		e.off = 0;
		e.addr = addr;
		e.len = got;
		e.flags = 0;
		arr_put(ic, &e);
		blocks_add(ic, got);
	}
	return 0;
}

/*
 * Writing through a cache: map, write, conclude (docs/architecture.md,
 * "Cached write path").
 *
 * A data block is pending from the map that covers it until its conclude
 * (or unmap), if concluding changes something: the block is unwritten, or
 * it ends past the size on the disk. While a file has pending blocks it
 * keeps one reference of its own, has blocks reserved for the tree nodes
 * the conversions may need, and may have a size in memory (ic_msize)
 * ahead of the one on the disk. When the last pending block goes, the two
 * sizes are one again.
 */

/* Room for more ranges, so that the changes after it cannot fail. */
static int
prs_grow(struct vibefs_prset *s, unsigned more)
{
	struct vibefs_prange *v;
	unsigned cap;

	if (s->ps_n + more <= s->ps_cap)
		return 0;
	cap = s->ps_cap * 2 > s->ps_n + more ? s->ps_cap * 2 :
	    s->ps_n + more + 4;
	v = vibefs_os_alloc(cap * sizeof(*v));
	if (v == NULL)
		return ENOMEM;
	if (s->ps_n != 0)
		memcpy(v, s->ps_v, s->ps_n * sizeof(*v));
	if (s->ps_v != NULL)
		vibefs_os_free(s->ps_v, s->ps_cap * sizeof(*v));
	s->ps_v = v;
	s->ps_cap = cap;
	return 0;
}

void
vibefs_prs_free(struct vibefs_prset *s)
{
	if (s->ps_v != NULL)
		vibefs_os_free(s->ps_v, s->ps_cap * sizeof(*s->ps_v));
	memset(s, 0, sizeof(*s));
}

/* Adds [a, b), joining what it touches. Room for one range must exist. */
static void
prs_add(struct vibefs_prset *s, uint64_t a, uint64_t b)
{
	struct vibefs_prange *v = s->ps_v;
	unsigned i, j;

	for (i = 0; i < s->ps_n && v[i].pr_end < a; i++)
		;
	for (j = i; j < s->ps_n && v[j].pr_start <= b; j++) {
		if (v[j].pr_start < a)
			a = v[j].pr_start;
		if (v[j].pr_end > b)
			b = v[j].pr_end;
	}
	if (j != i + 1)
		memmove(v + i + 1, v + j, (s->ps_n - j) * sizeof(*v));
	s->ps_n = s->ps_n - (j - i) + 1;
	v[i].pr_start = a;
	v[i].pr_end = b;
}

/* Takes [a, b) out. Room for one range must exist if b is not the end. */
static void
prs_del(struct vibefs_prset *s, uint64_t a, uint64_t b)
{
	struct vibefs_prange *v = s->ps_v;
	unsigned i = 0;

	while (i < s->ps_n) {
		if (v[i].pr_end <= a || v[i].pr_start >= b) {
			i++;
		} else if (v[i].pr_start < a && v[i].pr_end > b) {
			memmove(v + i + 2, v + i + 1,
			    (s->ps_n - i - 1) * sizeof(*v));
			v[i + 1].pr_start = b;
			v[i + 1].pr_end = v[i].pr_end;
			v[i].pr_end = a;
			s->ps_n++;
			return;
		} else if (v[i].pr_start < a) {
			v[i++].pr_end = a;
		} else if (v[i].pr_end > b) {
			v[i++].pr_start = b;
		} else {
			memmove(v + i, v + i + 1,
			    (s->ps_n - i - 1) * sizeof(*v));
			s->ps_n--;
		}
	}
}

/* The first range with something of [a, b), or NULL. */
static const struct vibefs_prange *
prs_find(const struct vibefs_prset *s, uint64_t a, uint64_t b)
{
	unsigned i;

	for (i = 0; i < s->ps_n; i++)
		if (s->ps_v[i].pr_end > a && s->ps_v[i].pr_start < b)
			return &s->ps_v[i];
	return NULL;
}

/* The bytes of a data block. */
static uint64_t
ic_unit(const struct vibefs_ic *ic)
{
	return (uint64_t)ic->ic_ix->ix_dpb << BSHIFT;
}

/*
 * Blocks for the tree nodes that concluding nd data blocks, pending in
 * ranges runs, may need, with room to spare: each data block adds two
 * extents at most, each range may split two leaves that were full, and a
 * split can go up to the root.
 */
static uint64_t
resv_for(const struct vibefs_ic *ic, uint64_t nd, uint64_t ranges)
{
	uint64_t leaves, level;

	if (nd == 0)
		return 0;
	leaves = 2 * ranges + (2 * nd + 55) / 56;
	if (leaves > 2 * nd)
		leaves = 2 * nd;
	level = is_arr(ic) ? 1 :
	    (uint64_t)vibefs_le16_get(&ic->ic_di.i_u.root.ir_level) + 1;
	return leaves * (level + 1) + 3;
}

static uint64_t
pend_blocks(const struct vibefs_ic *ic)
{
	uint64_t nd = 0;
	unsigned i;

	for (i = 0; i < ic->ic_pr.ps_n; i++)
		nd += (ic->ic_pr.ps_v[i].pr_end - ic->ic_pr.ps_v[i].pr_start) /
		    ic->ic_ix->ix_dpb;
	return nd;
}

/* The reservation only goes down where nothing may fail. ic_lock held. */
static void
resv_lower(struct vibefs_ic *ic)
{
	uint64_t need = resv_for(ic, pend_blocks(ic), ic->ic_pr.ps_n);

	if (need < ic->ic_resv) {
		vibefs_alloc_resv_sub(ic->ic_ix->ix_alloc, ic->ic_resv - need);
		ic->ic_resv = need;
	}
}

/*
 * After the pending set changed, was saying whether it had something
 * before; ic_lock held. Returns 1 if the reference of the pending state
 * is to be put once the lock is gone.
 */
static int
pend_update(struct vibefs_ic *ic, int was)
{
	struct vibefs_ictx *ix = ic->ic_ix;
	int is = ic->ic_pr.ps_n != 0;

	if (!is)
		ic->ic_msize = 0;
	resv_lower(ic);
	if (was == is)
		return 0;
	if (is)
		vibefs_ic_ref(ic);
	vibefs_mutex_lock(&ix->ix_lock);
	if (is)
		ix->ix_npending++;
	else
		ix->ix_npending--;
	vibefs_mutex_unlock(&ix->ix_lock);
	if (!is)
		vibefs_prs_free(&ic->ic_pr);
	return !is;
}

/* Is the data block that holds byte off pending? */
static int
pend_block(const struct vibefs_ic *ic, uint64_t off)
{
	uint64_t fb = off / ic_unit(ic) * ic->ic_ix->ix_dpb;

	return prs_find(&ic->ic_pr, fb, fb + ic->ic_ix->ix_dpb) != NULL;
}

static void
touch_mc(struct vibefs_ic *ic)
{
	vibefs_ic_time_now(&ic->ic_di.i_mtime);
	ic->ic_di.i_ctime = ic->ic_di.i_mtime;
}

/* What data operations accept. */
static int
file_check(const struct vibefs_ic *ic, int mutating)
{
	uint16_t type = vibefs_le16_get(&ic->ic_di.i_mode) & VIBEFS_S_IFMT;

	if (type == VIBEFS_S_IFDIR)
		return EISDIR;
	if (type != VIBEFS_S_IFREG && type != VIBEFS_S_IFLNK)
		return EINVAL;
	if (mutating && ic->ic_ix->ix_alloc == NULL)
		return EROFS;
	return 0;
}

/*
 * Reading.
 */

int
vibefs_ic_read(struct vibefs_ic *ic, uint64_t off, void *buf, size_t len,
    size_t *done)
{
	struct fop *fo;
	struct ext e, nx;
	uint8_t *dst = buf;
	uint64_t pos, end, size, fb, seg_end, nb, hole_end;
	int error, rc, rc2;

	*done = 0;
	error = file_check(ic, 0);
	if (error != 0 || len == 0)
		return error;
	vibefs_rwlock_rdlock(&ic->ic_io);
	error = fo_open(&fo, ic);
	if (error != 0) {
		vibefs_rwlock_unlock(&ic->ic_io);
		return error;
	}
	vibefs_mutex_lock(&ic->ic_lock);
	size = isize(ic);
	if (off >= size) {
		vibefs_mutex_unlock(&ic->ic_lock);
		goto out;
	}
	if (len > size - off)
		len = (size_t)(size - off);
	if (ic->ic_di.i_format == VIBEFS_IFMT_INLINE) {
		memcpy(dst, ic->ic_di.i_u.raw + off, len);
		vibefs_mutex_unlock(&ic->ic_lock);
		*done = len;
		goto out;
	}
	vibefs_mutex_unlock(&ic->ic_lock);

	pos = off;
	end = off + len;
	while (pos < end) {
		fb = pos >> BSHIFT;
		vibefs_mutex_lock(&ic->ic_lock);
		rc = em_find(fo, fb, &e);
		rc2 = 0;
		if (rc == ENOENT)
			rc2 = em_next(fo, fb, &nx);
		vibefs_mutex_unlock(&ic->ic_lock);
		if (rc != 0 && rc != ENOENT) {
			error = rc;
			break;
		}
		if (rc2 != 0 && rc2 != ENOENT) {
			error = rc2;
			break;
		}
		if (rc == 0) {
			seg_end = e.off + e.len;
			if (seg_end > ((end + BSIZE - 1) >> BSHIFT))
				seg_end = (end + BSIZE - 1) >> BSHIFT;
			nb = (seg_end << BSHIFT) < end ? (seg_end << BSHIFT) -
			    pos : end - pos;
			if (e.flags & VIBEFS_EXT_UNWRITTEN)
				memset(dst + (pos - off), 0, (size_t)nb);
			else
				error = fo_rblocks(fo, e.addr + (fb - e.off),
				    fb, (uint32_t)(seg_end - fb), pos, pos + nb,
				    dst + (pos - off));
		} else {
			hole_end = rc2 == 0 ? nx.off << BSHIFT : end;
			if (hole_end > end)
				hole_end = end;
			nb = hole_end - pos;
			memset(dst + (pos - off), 0, (size_t)nb);
		}
		if (error != 0)
			break;
		pos += nb;
	}
	*done = (size_t)(pos - off);
	if (*done > 0)
		error = 0;
out:
	fo_close(fo);
	vibefs_rwlock_unlock(&ic->ic_io);
	return error;
}

/*
 * SEEK_DATA and SEEK_HOLE.
 */

int
vibefs_ic_seek(struct vibefs_ic *ic, uint64_t off, int whence,
    uint64_t *resp)
{
	struct fop *fo;
	struct ext e, nx;
	uint64_t size, fb;
	int error, rc;

	*resp = VIBEFS_SEEK_NONE;
	if (whence != VIBEFS_SEEK_DATA && whence != VIBEFS_SEEK_HOLE)
		return EINVAL;
	error = file_check(ic, 0);
	if (error != 0)
		return error;
	vibefs_rwlock_rdlock(&ic->ic_io);
	error = fo_open(&fo, ic);
	if (error != 0) {
		vibefs_rwlock_unlock(&ic->ic_io);
		return error;
	}
	vibefs_mutex_lock(&ic->ic_lock);
	size = isize(ic);
	if (off >= size)
		goto out;
	if (ic->ic_di.i_format == VIBEFS_IFMT_INLINE) {
		*resp = whence == VIBEFS_SEEK_DATA ? off : size;
		goto out;
	}
	fb = off >> BSHIFT;
	rc = em_find(fo, fb, &e);
	if (rc != 0 && rc != ENOENT) {
		error = rc;
		goto out;
	}
	if (whence == VIBEFS_SEEK_DATA) {
		if (rc == 0) {
			*resp = off;
			goto out;
		}
		rc = em_next(fo, fb, &nx);
		if (rc == 0) {
			/* An extent that starts past the end is not data. */
			if (nx.off < (size + BSIZE - 1) >> BSHIFT)
				*resp = nx.off << BSHIFT;
		} else if (rc != ENOENT)
			error = rc;
		goto out;
	}
	if (rc == ENOENT) {
		*resp = off;
		goto out;
	}
	/*
	 * e covers fb: follow the extents that touch each other. Every
	 * step moves forward, and the end of the file is a hole.
	 */
	for (;;) {
		fb = e.off + e.len;
		if ((fb << BSHIFT) >= size) {
			*resp = size;
			break;
		}
		rc = em_find(fo, fb, &e);
		if (rc == ENOENT) {
			*resp = fb << BSHIFT;
			break;
		}
		if (rc != 0) {
			error = rc;
			break;
		}
	}
out:
	vibefs_mutex_unlock(&ic->ic_lock);
	fo_close(fo);
	vibefs_rwlock_unlock(&ic->ic_io);
	return error;
}

/*
 * Writing.
 */

/*
 * Writes the part of [pos, end) that lies in one extent or one hole,
 * and puts the map right. src is the byte pos. *nbytes: how many.
 */
static int
fo_write_chunk(struct fop *fo, uint64_t pos, uint64_t end, const uint8_t *src,
    uint64_t *nbytes)
{
	struct vibefs_ic *ic = fo->fo_ic;
	struct vibefs_ictx *ix = fo->fo_ix;
	uint32_t dpb = ix->ix_dpb, got;
	uint64_t fb = pos >> BSHIFT, last_fb = (end + BSIZE - 1) >> BSHIFT;
	uint64_t seg_end, ustart, uend, hole_end, nb;
	struct ext e, nx, ne;
	vibefs_baddr_t addr;
	unsigned pieces = 0;
	int error, rc;

	rc = em_find(fo, fb, &e);
	if (rc != 0 && rc != ENOENT)
		return rc;
	if (rc == 0) {
		seg_end = e.off + e.len;
		if (seg_end > last_fb)
			seg_end = last_fb;
		if (!(e.flags & VIBEFS_EXT_UNWRITTEN)) {
			nb = (seg_end << BSHIFT) < end ?
			    (seg_end << BSHIFT) - pos : end - pos;
			vibefs_mutex_unlock(&ic->ic_lock);
			error = fo_wblocks(fo, 0, e.addr + (fb - e.off), fb,
			    (uint32_t)(seg_end - fb), pos, pos + nb, src);
			vibefs_mutex_lock(&ic->ic_lock);
			if (error == 0)
				*nbytes = nb;
			return error;
		}
		/* Unwritten: the data blocks it touches are all written. */
		ustart = fb - fb % dpb;
		uend = roundup_u(seg_end, dpb);
		nb = (uend << BSHIFT) < end ? (uend << BSHIFT) - pos :
		    end - pos;
		vibefs_mutex_unlock(&ic->ic_lock);
		error = fo_wblocks(fo, 1, e.addr + (ustart - e.off), ustart,
		    (uint32_t)(uend - ustart), pos, pos + nb, src);
		vibefs_mutex_lock(&ic->ic_lock);
		/*
		 * A conclude may have split the extent meanwhile (it takes
		 * ic_lock only): look again, and mark what is still unwritten.
		 */
		while (error == 0 && ustart < uend) {
			error = em_find(fo, ustart, &e);
			if (error != 0)
				break;
			seg_end = e.off + e.len < uend ? e.off + e.len : uend;
			if (e.flags & VIBEFS_EXT_UNWRITTEN) {
				/* The caller counted the first piece. */
				if (pieces++ != 0 &&
				    !fo_take(fo, COST_PUT(fo_level(fo))))
					break;
				error = em_mark_written(fo, &e, ustart,
				    (uint32_t)(seg_end - ustart));
			}
			if (error == 0)
				ustart = seg_end;
		}
		/* What is not marked is written again by the next step. */
		if (ustart < uend && (ustart << BSHIFT) < pos + nb)
			nb = (ustart << BSHIFT) - pos;
		if (error == 0)
			*nbytes = nb;
		return error;
	}

	/* A hole: take blocks for as much of it as the write needs. */
	rc = em_next(fo, fb, &nx);
	if (rc != 0 && rc != ENOENT)
		return rc;
	hole_end = rc == 0 ? nx.off : EXT_BLOCKS_MAX;
	ustart = fb - fb % dpb;
	uend = roundup_u(last_fb, dpb);
	if (uend > hole_end)
		uend = hole_end;
	error = fo_alloc_run(fo, ustart, uend - ustart, &addr, &got);
	if (error != 0)
		return error;
	nb = ((ustart + got) << BSHIFT) < end ?
	    ((ustart + got) << BSHIFT) - pos : end - pos;
	vibefs_mutex_unlock(&ic->ic_lock);
	error = fo_wblocks(fo, 1, addr, ustart, got, pos, pos + nb, src);
	vibefs_mutex_lock(&ic->ic_lock);
	if (error == 0) {
		ne.off = ustart;
		ne.addr = addr;
		ne.len = got;
		ne.flags = 0;
		error = em_add_new(fo, &ne);
	}
	if (error != 0) {
		vibefs_alloc_free(ix->ix_alloc, addr, got, VIBEFS_ALLOC_DATA);
		return error;
	}
	*nbytes = nb;
	return 0;
}

static int	fo_settle(struct fop *fo);

int
vibefs_ic_write_step(struct vibefs_ic *ic, uint64_t off, int append,
    const void *buf, size_t len, size_t *done, uint64_t *offp,
    struct vibefs_step *st)
{
	struct fop *fo;
	const uint8_t *src = buf;
	uint64_t pos, end, nb;
	int error, e, more;

	st->st_more = 0;
	*done = (size_t)st->st_pos;
	error = file_check(ic, 1);
	if (error != 0 || len == 0)
		return st->st_pos != 0 ? 0 : error;
	if (append && st->st_started) {
		append = 0;
		off = st->st_off;
	}
	if (!append && (off > (uint64_t)INT64_MAX ||
	    len > (uint64_t)INT64_MAX - off))
		return EFBIG;
	vibefs_rwlock_wrlock(&ic->ic_io);
	error = fo_open(&fo, ic);
	if (error != 0) {
		vibefs_rwlock_unlock(&ic->ic_io);
		return st->st_pos != 0 ? 0 : error;
	}
	vibefs_mutex_lock(&ic->ic_lock);
	pos = off + st->st_pos;
	error = fo_settle(fo);
	if (error != 0 || fo->fo_more)
		goto done;
	if (append) {
		/* The end of the file, with the lock that keeps it still. */
		off = isize(ic);
		if (offp != NULL)
			*offp = off;
		if (len > (uint64_t)INT64_MAX - off) {
			pos = off;
			error = EFBIG;
			goto done;
		}
	}
	st->st_started = 1;
	st->st_off = off;
	end = off + len;
	pos = off + st->st_pos;
	/* Data on its way to the disk is not written over from here. */
	if (prs_find(&ic->ic_pr, pos / ic_unit(ic) * ic->ic_ix->ix_dpb,
	    roundup_u((end + BSIZE - 1) >> BSHIFT, ic->ic_ix->ix_dpb)) != NULL) {
		error = EBUSY;
		goto done;
	}
	if (ic->ic_di.i_format == VIBEFS_IFMT_INLINE) {
		if (end <= INLINE_MAX) {
			memcpy(ic->ic_di.i_u.raw + off, src, len);
			grow_isize(ic, end);
			touch_mc(ic);
			pos = end;
			error = vibefs_ic_store(ic);
			goto done;
		}
		error = fo_inline_to_extents(fo);
	}
	while (error == 0 && pos < end && fo_take(fo,
	    COST_PUT(fo_level(fo)) + COST_RUN(0))) {
		error = fo_write_chunk(fo, pos, end, src + (pos - off), &nb);
		if (error != 0)
			break;
		pos += nb;
		grow_isize(ic, pos);
		touch_mc(ic);
		error = fo_commit(fo);
	}
	/* A conversion or a failed chunk may have left changes to store. */
	if (pos > off)
		touch_mc(ic);
	e = fo_commit(fo);
	if (error == 0)
		error = e;
done:
	vibefs_mutex_unlock(&ic->ic_lock);
	more = fo->fo_more;
	fo_close(fo);
	vibefs_rwlock_unlock(&ic->ic_io);
	*done = (size_t)(pos - off);
	st->st_pos = pos - off;
	st->st_more = error == 0 && more && *done < len;
	return *done > 0 ? 0 : error;
}

static int
ic_write(struct vibefs_ic *ic, uint64_t off, int append, const void *buf,
    size_t len, size_t *done, uint64_t *offp)
{
	struct vibefs_step st = VIBEFS_STEP_INIT;
	int error;

	vibefs_ic_long_enter(ic);
	do
		error = vibefs_ic_write_step(ic, off, append, buf, len, done,
		    offp, &st);
	while (st.st_more);
	vibefs_ic_long_leave(ic);
	return error;
}

int
vibefs_ic_cio(struct vibefs_ic *ic)
{
	int on;

	vibefs_mutex_lock(&ic->ic_lock);
	on = (vibefs_le32_get(&ic->ic_di.i_iflags) & VIBEFS_IF_CIO) != 0;
	vibefs_mutex_unlock(&ic->ic_lock);
	return on;
}

/*
 * Are all the blocks of [fb, efb) mapped and written? ic_lock held.
 */
static int
all_written(struct fop *fo, uint64_t fb, uint64_t efb)
{
	struct ext e;
	int error;

	while (fb < efb) {
		error = em_find(fo, fb, &e);
		if (error == ENOENT || (error == 0 &&
		    (e.flags & VIBEFS_EXT_UNWRITTEN)))
			return EAGAIN;
		if (error != 0)
			return error;
		fb = e.off + e.len;
	}
	return 0;
}

int
vibefs_ic_write_shared(struct vibefs_ic *ic, uint64_t off, const void *buf,
    size_t len)
{
	const uint8_t *src = buf;
	uint64_t fb, efb, stop;
	struct fop *fo;
	struct ext e;
	int error;

	error = file_check(ic, 1);
	if (error != 0 || len == 0)
		return error;
	if (off % BSIZE != 0 || len % BSIZE != 0 ||
	    off > (uint64_t)INT64_MAX || len > (uint64_t)INT64_MAX - off)
		return EAGAIN;
	/* Shared: with readers and with the other writers of this kind. */
	vibefs_rwlock_rdlock(&ic->ic_io);
	error = fo_open(&fo, ic);
	if (error != 0) {
		vibefs_rwlock_unlock(&ic->ic_io);
		return error;
	}
	fb = off >> BSHIFT;
	efb = (off + len) >> BSHIFT;
	vibefs_mutex_lock(&ic->ic_lock);
	/*
	 * Only an overwrite of written blocks inside the size on the disk,
	 * with nothing of them pending: it changes neither the map nor the
	 * size, and nothing that does can run (ic_io is not exclusive).
	 */
	if (ic->ic_di.i_format == VIBEFS_IFMT_INLINE ||
	    off + len > vibefs_le64_get(&ic->ic_di.i_size) ||
	    prs_find(&ic->ic_pr, fb, efb) != NULL)
		error = EAGAIN;
	else
		error = all_written(fo, fb, efb);
	while (error == 0 && fb < efb) {
		error = em_find(fo, fb, &e);
		if (error != 0)
			break;
		stop = e.off + e.len < efb ? e.off + e.len : efb;
		vibefs_mutex_unlock(&ic->ic_lock);
		error = fo_wblocks(fo, 0, e.addr + (fb - e.off), fb,
		    (uint32_t)(stop - fb), fb << BSHIFT, stop << BSHIFT,
		    src + ((fb << BSHIFT) - off));
		vibefs_mutex_lock(&ic->ic_lock);
		fb = stop;
	}
	if (error == 0) {
		touch_mc(ic);
		ic->ic_mtime_set = 0;
		error = fo_commit(fo);
	}
	vibefs_mutex_unlock(&ic->ic_lock);
	fo_close(fo);
	vibefs_rwlock_unlock(&ic->ic_io);
	return error;
}

int
vibefs_ic_write(struct vibefs_ic *ic, uint64_t off, const void *buf,
    size_t len, size_t *done)
{
	return ic_write(ic, off, 0, buf, len, done, NULL);
}

int
vibefs_ic_append(struct vibefs_ic *ic, const void *buf, size_t len,
    size_t *done, uint64_t *offp)
{
	return ic_write(ic, 0, 1, buf, len, done, offp);
}

/*
 * Truncation.
 */

/*
 * Frees everything from block ufb (a multiple of the data block) on, from
 * the end back: whole extents, and the end of one that straddles it, or of
 * one longer than RUN_MAX. The inode is stored before the blocks go to the
 * allocator. fo_more: some is left for the next step.
 */
static int
fo_trim(struct fop *fo, uint64_t ufb)
{
	struct ext e;
	uint64_t from;
	uint32_t tail;
	int error, ce;

	for (;;) {
		error = em_last(fo, &e);
		if (error == ENOENT) {
			error = 0;
			break;
		}
		if (error != 0)
			break;
		if (e.off + e.len <= ufb)
			break;
		from = e.off > ufb ? e.off : ufb;
		if (e.off + e.len - from > RUN_MAX)
			from = roundup_u(e.off + e.len - RUN_MAX,
			    fo->fo_ix->ix_dpb);
		tail = (uint32_t)(e.off + e.len - from);
		if (!fo_take(fo, COST_DEL(fo_level(fo)) + COST_RUN(tail)))
			break;
		error = fo_queue_room(fo);
		if (error != 0)
			break;
		if (from == e.off)
			error = em_del(fo, e.off);
		else {
			e.len -= tail;
			error = em_upd(fo, &e);
		}
		if (error != 0)
			break;
		fo_queue_free(fo, e.addr + (from - e.off), tail);
	}
	ce = fo_commit(fo);
	return error != 0 ? error : ce;
}

/*
 * Zeros from the new end of the file to the end of its data block, if
 * the block is written: what is past the end of a file is always zero.
 */
static int
fo_zero_tail(struct fop *fo, uint64_t newsize)
{
	struct vibefs_fs *fs = fo->fo_ix->ix_fs;
	uint32_t dpb = fo->fo_ix->ix_dpb, off_in;
	uint64_t fb = newsize >> BSHIFT, end_fb, b;
	struct ext e;
	vibefs_baddr_t a;
	int error;

	if (newsize % ((uint64_t)dpb << BSHIFT) == 0)
		return 0;
	error = em_find(fo, fb, &e);
	if (error == ENOENT)
		return 0;
	if (error != 0)
		return error;
	if (e.flags & VIBEFS_EXT_UNWRITTEN)
		return 0;
	end_fb = fb - fb % dpb + dpb;
	a = e.addr + (fb - e.off);
	off_in = (uint32_t)(newsize & (BSIZE - 1));
	b = fb;
	if (off_in != 0) {
		error = vibefs_fs_read(fs, a, fo->fo_buf);
		if (error != 0)
			return error;
		memset(fo->fo_buf + off_in, 0, BSIZE - off_in);
		error = vibefs_fs_write(fs, a, fo->fo_buf);
		if (error != 0)
			return error;
		b++;
		a++;
	}
	memset(fo->fo_buf, 0, BSIZE);
	for (; b < end_fb; b++, a++) {
		error = vibefs_fs_write(fs, a, fo->fo_buf);
		if (error != 0)
			return error;
	}
	return 0;
}

/*
 * The same for a file being cut, whose old size is still what the disk
 * says: the zeros must not be seen before the new size is.  The data block
 * the new end is in is copied, with the zeros, to a new one, which takes its
 * place in the map in the same commit as the size; the old block is freed
 * after that.  With no room for the copy the block is zeroed where it is,
 * as fo_zero_tail: a truncate must work on a full disk.
 */
static int
fo_cut_tail(struct fop *fo, uint64_t newsize)
{
	struct vibefs_ictx *ix = fo->fo_ix;
	struct vibefs_fs *fs = ix->ix_fs;
	uint32_t dpb = ix->ix_dpb, got = 0, i, off, len;
	uint64_t fb = newsize >> BSHIFT, ufb;
	vibefs_baddr_t addr = 0, old;
	struct ext e, ne, pre;
	int error;

	if (newsize % ((uint64_t)dpb << BSHIFT) == 0)
		return 0;
	ufb = fb - fb % dpb;
	error = em_find(fo, fb, &e);
	if (error == ENOENT)
		return 0;
	if (error != 0)
		return error;
	if (e.flags & VIBEFS_EXT_UNWRITTEN)
		return 0;
	/* An extent is made of whole data blocks. */
	if (e.off > ufb || e.off + e.len < ufb + dpb)
		return fo_zero_tail(fo, newsize);
	error = vibefs_alloc_blocks(ix->ix_alloc, fo_goal(fo, ufb), dpb, dpb,
	    VIBEFS_ALLOC_DATA, &addr, &got);
	/* No block for any reason: truncate needed none before. */
	if (error != 0)
		return fo_zero_tail(fo, newsize);
	if (got != dpb) {
		vibefs_alloc_free(ix->ix_alloc, addr, got, VIBEFS_ALLOC_DATA);
		return EIO;
	}
	old = e.addr + (ufb - e.off);
	off = (uint32_t)(newsize - (ufb << BSHIFT));
	for (i = 0; i < dpb; i++) {
		len = off > i * BSIZE ? off - i * BSIZE : 0;
		if (len != 0) {
			error = vibefs_fs_read(fs, old + i, fo->fo_buf);
			if (error != 0)
				goto undo;
		}
		if (len < BSIZE)
			memset(fo->fo_buf + len, 0, BSIZE - len);
		error = vibefs_fs_write(fs, addr + i, fo->fo_buf);
		if (error != 0)
			goto undo;
	}
	/*
	 * The blocks of the extent from this one on leave the map: they are
	 * the block copied and others past the new end.
	 */
	ne.off = ufb;
	ne.addr = addr;
	ne.len = dpb;
	ne.flags = 0;
	len = (uint32_t)(e.off + e.len - ufb);
	if (e.off == ufb) {
		error = em_upd(fo, &ne);
	} else {
		error = em_put(fo, &ne);
		if (error == 0) {
			pre = e;
			pre.len = (uint32_t)(ufb - e.off);
			error = em_upd(fo, &pre);
			if (error != 0)
				(void)em_del(fo, ne.off);
		}
	}
	if (error != 0)
		goto undo;
	blocks_add(fo->fo_ic, dpb);
	/* Of a long extent the rest goes back to the map: trimmed in steps. */
	if (len > RUN_MAX) {
		pre.off = ufb + dpb;
		pre.addr = old + dpb;
		pre.len = len - dpb;
		pre.flags = 0;
		if (em_put(fo, &pre) == 0)
			len = dpb;
		else
			vibefs_os_log(VIBEFS_LOG_WARN, "inode %#llx: %u blocks "
			    "cut at once", (unsigned long long)
			    fo->fo_ic->ic_num, len);
	}
	fo_queue_free(fo, old, len);
	return 0;
undo:
	vibefs_alloc_free(ix->ix_alloc, addr, got, VIBEFS_ALLOC_DATA);
	/* No room for a node of the map: the block stays where it is. */
	return error == ENOSPC ? fo_zero_tail(fo, newsize) : error;
}

/*
 * A file with extents and at most INLINE_MAX bytes, whose blocks past the
 * first data block are gone: the bytes go into the inode, which then has no
 * blocks.
 */
static int
fo_to_inline(struct fop *fo, uint64_t newsize)
{
	struct vibefs_ic *ic = fo->fo_ic;
	uint8_t data[INLINE_MAX];
	struct ext e;
	int error, rc;

	memset(data, 0, sizeof(data));
	rc = em_find(fo, 0, &e);
	if (rc != 0 && rc != ENOENT)
		return rc;
	if (newsize > 0 && rc == 0 && !(e.flags & VIBEFS_EXT_UNWRITTEN)) {
		error = vibefs_fs_read(fo->fo_ix->ix_fs, e.addr, fo->fo_buf);
		if (error != 0)
			return error;
		memcpy(data, fo->fo_buf, newsize);
	}
	if (rc == 0) {
		error = fo_queue_room(fo);
		if (error == 0)
			error = em_del(fo, e.off);
		if (error != 0)
			return error;
		fo_queue_free(fo, e.addr, e.len);
	}
	if (!is_arr(ic) || arr_count(ic) != 0) {
		vibefs_os_log(VIBEFS_LOG_ERR, "inode %#llx: extents left "
		    "when shrinking to inline", (unsigned long long)ic->ic_num);
		return EBADMSG;
	}
	memset(&ic->ic_di.i_u, 0, sizeof(ic->ic_di.i_u));
	ic->ic_di.i_format = VIBEFS_IFMT_INLINE;
	memcpy(ic->ic_di.i_u.raw, data, newsize);
	set_isize(ic, newsize);
	return fo_commit(fo);
}

/*
 * A truncation that did not end in its first step (ic_trec): the size is
 * set, and blocks past it are still in the map. They go here, and then the
 * record of the orphan list. Whatever makes the file bigger, or gives it
 * blocks past the end, comes here first, and goes on only if this returns 0
 * with fo_more clear: the old blocks must not be seen again. ic_io held
 * exclusively, ic_lock held.
 */
static int
fo_settle(struct fop *fo)
{
	struct vibefs_ic *ic = fo->fo_ic;
	uint64_t size = vibefs_le64_get(&ic->ic_di.i_size);
	int error;

	if (!ic->ic_trec)
		return 0;
	if (ic->ic_di.i_format != VIBEFS_IFMT_INLINE) {
		error = fo_trim(fo, roundup_u((size + BSIZE - 1) >> BSHIFT,
		    fo->fo_ix->ix_dpb));
		if (error != 0 || fo->fo_more)
			return error;
		if (size <= INLINE_MAX && ic->ic_pr.ps_n == 0) {
			error = fo_to_inline(fo, size);
			if (error != 0)
				return error;
		}
	}
	/* With a DELETE record in its place there is none to take away. */
	if (!ic->ic_orphan) {
		error = vibefs_orphan_del(fo->fo_ix, ic->ic_num);
		if (error != 0 && error != ENOENT)
			return error;
	}
	ic->ic_trec = 0;
	return 0;
}

/* What fo_cut_tail may dirty. */
#define COST_CUT(l)	(COST_PUT(l) + 3)

/*
 * Is the whole map freed in this step for sure? By the worst case of what
 * fo_shrink does: the cut block (which can leave one extent more, and make
 * the array a tree), and every extent in pieces of RUN_MAX, rounded.
 */
static int
fo_small(struct fop *fo)
{
	struct vibefs_ic *ic = fo->fo_ic;
	uint32_t len, piece = RUN_MAX - fo->fo_ix->ix_dpb;
	unsigned i;
	uint64_t n = fo->fo_used + COST_CUT(1) + COST_DEL(1) + COST_RUN(0);

	if (!is_arr(ic))
		return 0;
	for (i = 0; i < arr_count(ic); i++) {
		len = vibefs_le32_get(&ic->ic_di.i_u.ext.ie_ext[i].e_len);
		n += len / VIBEFS_BITMAP_BITS + (uint64_t)(len / piece + 1) *
		    (COST_DEL(1) + COST_RUN(0));
	}
	return n <= fo_budget(fo);
}

/* ic_lock held, newsize below the size. */
static int
fo_shrink(struct fop *fo, uint64_t newsize)
{
	struct vibefs_ic *ic = fo->fo_ic;
	struct vibefs_ictx *ix = fo->fo_ix;
	int error, e, listed = 0;

	if (ic->ic_di.i_format == VIBEFS_IFMT_INLINE) {
		memset(ic->ic_di.i_u.raw + newsize, 0, INLINE_MAX - newsize);
		set_isize(ic, newsize);
		touch_mc(ic);
		return fo_commit(fo);
	}
	/*
	 * A big map takes many steps to free: the orphan list remembers the
	 * truncation, so that a crash does not leave it half way. A file
	 * with no links has its own record there, and goes whole.
	 */
	if (!fo_small(fo) || ic->ic_trec) {
		if (!ic->ic_orphan) {
			error = vibefs_orphan_set(ix, ic->ic_num,
			    VIBEFS_ORPHAN_TRUNCATE, newsize);
			if (error != 0)
				return error;
		}
		listed = 1;
	} else
		/* It was counted, and nothing would come for the rest. */
		fo->fo_budget = UINT32_MAX;
	error = 0;
	if (newsize <= INLINE_MAX) {
		error = fo_trim(fo, ix->ix_dpb);
		if (error == 0 && !fo->fo_more) {
			touch_mc(ic);
			error = fo_to_inline(fo, newsize);
		}
	}
	if (error == 0 && ic->ic_di.i_format != VIBEFS_IFMT_INLINE) {
		fo->fo_used += COST_CUT(fo_level(fo));
		error = fo_cut_tail(fo, newsize);
	}
	if (error != 0) {
		/*
		 * The size is what it was: a record left behind would be
		 * applied at the next mount, after the caller was told that
		 * the truncation did not happen.
		 */
		if (listed && !ic->ic_orphan) {
			e = vibefs_orphan_del(ix, ic->ic_num);
			if (e != 0 && e != ENOENT) {
				ic->ic_trec = 1;
				vibefs_os_log(VIBEFS_LOG_WARN, "inode %#llx: "
				    "orphan record not removed (errno %d)",
				    (unsigned long long)ic->ic_num, e);
			} else
				ic->ic_trec = 0;
		}
		(void)fo_commit(fo);
		return error;
	}
	if (ic->ic_di.i_format != VIBEFS_IFMT_INLINE) {
		set_isize(ic, newsize);
		touch_mc(ic);
	}
	/* From here on the truncation is a fact, and the rest its freeing. */
	ic->ic_trec = listed;
	if (listed)
		return fo_settle(fo);
	return ic->ic_di.i_format == VIBEFS_IFMT_INLINE ? 0 :
	    fo_trim(fo, roundup_u((newsize + BSIZE - 1) >> BSHIFT,
	    ix->ix_dpb));
}

/* ic_io held exclusively, ic_lock held. */
static int
ic_resize(struct fop *fo, uint64_t size)
{
	struct vibefs_ic *ic = fo->fo_ic;
	uint64_t cur;
	int error = 0;

	cur = isize(ic);
	if (size == cur)
		return 0;
	if (size < cur)
		return fo_shrink(fo, size);
	error = fo_settle(fo);
	if (error != 0 || fo->fo_more)
		return error;
	if (ic->ic_di.i_format == VIBEFS_IFMT_INLINE && size > INLINE_MAX)
		error = fo_inline_to_extents(fo);
	if (error == 0) {
		set_isize(ic, size);
		touch_mc(ic);
		error = fo_commit(fo);
	}
	return error;
}

/*
 * Pending blocks past the new size go: the caller has no I/O under way
 * for them and drops their pages. The block the new size cuts must have
 * been concluded, as its tail is zeroed on the disk.
 */
static int
ic_truncate_locked(struct fop *fo, uint64_t size)
{
	struct vibefs_ic *ic = fo->fo_ic;
	uint64_t unit = ic_unit(ic), cur = isize(ic);
	int error, was = ic->ic_pr.ps_n != 0;

	if (!was || size == cur)
		return ic_resize(fo, size);
	if (size < cur && size % unit != 0 && pend_block(ic, size))
		return EBUSY;
	error = ic_resize(fo, size);
	if (size > cur && fo->fo_more)
		return error;
	if (error != 0 && vibefs_le64_get(&ic->ic_di.i_size) != size)
		;
	else if (ic->ic_di.i_format == VIBEFS_IFMT_INLINE)
		prs_del(&ic->ic_pr, 0, UINT64_MAX);
	else if (size < cur)
		prs_del(&ic->ic_pr, roundup_u(size, (uint32_t)unit) >> BSHIFT,
		    UINT64_MAX);
	fo->fo_put |= pend_update(ic, was);
	return error;
}

/*
 * One step more of a truncation that has set the size (st_started), or the
 * whole of it as far as the budget goes; ic_io and ic_lock held.
 */
static int
trunc_step(struct fop *fo, uint64_t size, struct vibefs_step *st)
{
	struct vibefs_ic *ic = fo->fo_ic;
	int error;

	if (st->st_started)
		error = fo_settle(fo);
	else {
		error = ic_truncate_locked(fo, size);
		if (error == 0 && fo->fo_more && isize(ic) != size) {
			/* Not begun: an older one had to end first. */
			st->st_more = 1;
			return 0;
		}
		st->st_started = error == 0;
	}
	st->st_more = error == 0 && ic->ic_trec;
	return error;
}

static int
ic_truncate_step(struct vibefs_ic *ic, uint64_t size, struct vibefs_step *st)
{
	struct fop *fo;
	int error, put;

	st->st_more = 0;
	error = file_check(ic, 1);
	if (error != 0)
		return error;
	if (size > (uint64_t)INT64_MAX)
		return EFBIG;
	vibefs_rwlock_wrlock(&ic->ic_io);
	error = fo_open(&fo, ic);
	if (error != 0) {
		vibefs_rwlock_unlock(&ic->ic_io);
		return error;
	}
	vibefs_mutex_lock(&ic->ic_lock);
	error = trunc_step(fo, size, st);
	vibefs_mutex_unlock(&ic->ic_lock);
	put = fo->fo_put;
	fo_close(fo);
	vibefs_rwlock_unlock(&ic->ic_io);
	if (put)
		vibefs_ic_unref(ic);
	return error;
}

int
vibefs_ic_truncate(struct vibefs_ic *ic, uint64_t size)
{
	struct vibefs_step st = VIBEFS_STEP_INIT;
	int error;

	vibefs_ic_long_enter(ic);
	do
		error = ic_truncate_step(ic, size, &st);
	while (st.st_more);
	vibefs_ic_long_leave(ic);
	return error;
}

int
vibefs_ic_truncate_modify(struct vibefs_ic *ic, uint64_t size,
    vibefs_ic_modify_fn fn, void *arg)
{
	struct vibefs_step st = VIBEFS_STEP_INIT;
	int error = 0, e;

	vibefs_ic_long_enter(ic);
	do {
		e = vibefs_ic_truncate_modify_step(ic, size, fn, arg, &st);
		if (error == 0)
			error = e;
	} while (st.st_more);
	vibefs_ic_long_leave(ic);
	return error;
}

int
vibefs_ic_truncate_modify_step(struct vibefs_ic *ic, uint64_t size,
    vibefs_ic_modify_fn fn, void *arg, struct vibefs_step *st)
{
	struct fop *fo;
	struct vibefs_iattr cur, next;
	unsigned mask = 0, first, times = 0;
	int error, put;

	st->st_more = 0;
	if (ic->ic_ix->ix_alloc == NULL)
		return EROFS;
	vibefs_rwlock_wrlock(&ic->ic_io);
	error = fo_open(&fo, ic);
	if (error != 0) {
		vibefs_rwlock_unlock(&ic->ic_io);
		return error;
	}
	vibefs_mutex_lock(&ic->ic_lock);
	if (st->st_started) {
		/* The size and the attributes are set: the freeing is left. */
		error = trunc_step(fo, size, st);
		goto out;
	}
	/* An older truncation ends first, so that fn decides only once. */
	if (file_check(ic, 1) == 0)
		error = fo_settle(fo);
	if (error != 0 || fo->fo_more) {
		st->st_more = error == 0;
		goto out;
	}
	vibefs_ic_getattr_locked(ic, &cur);
	next = cur;
	error = fn(arg, &cur, &mask, &next);
	if (error == 0)
		error = file_check(ic, 1);
	if (error == 0 && size > (uint64_t)INT64_MAX)
		error = EFBIG;
	times = mask & (VIBEFS_IA_ATIME | VIBEFS_IA_MTIME);
	first = mask & ~times;
	/*
	 * What the decision allows goes in before the size, so that the
	 * state that made it (flags, owner, setuid) is the one the size is
	 * changed under, and an error storing it leaves the data alone.
	 * Times given by the caller go in last: the truncation sets
	 * mtime itself, and what the caller asked for must win.
	 */
	if (error == 0 && first != 0)
		error = vibefs_ic_setattr_locked(ic, first, &next);
	if (error == 0)
		error = trunc_step(fo, size, st);
	if (error == 0 && times != 0 && st->st_started)
		error = vibefs_ic_setattr_locked(ic, times, &next);
out:
	vibefs_mutex_unlock(&ic->ic_lock);
	put = fo->fo_put;
	fo_close(fo);
	vibefs_rwlock_unlock(&ic->ic_io);
	if (put)
		vibefs_ic_unref(ic);
	return error;
}

int
vibefs_file_resume_truncate(struct vibefs_ic *ic, uint64_t size, int *more)
{
	struct fop *fo;
	int error;

	*more = 0;
	error = file_check(ic, 1);
	if (error == EISDIR)
		error = EINVAL;
	if (error != 0)
		return error;
	if (size > (uint64_t)INT64_MAX)
		return EINVAL;
	vibefs_rwlock_wrlock(&ic->ic_io);
	error = fo_open(&fo, ic);
	if (error != 0) {
		vibefs_rwlock_unlock(&ic->ic_io);
		return error;
	}
	vibefs_mutex_lock(&ic->ic_lock);
	/* The record is there: what follows takes it away when it ends. */
	ic->ic_trec = 1;
	if (isize(ic) > size)
		error = fo_shrink(fo, size);
	else {
		if (ic->ic_di.i_format != VIBEFS_IFMT_INLINE)
			error = fo_zero_tail(fo, isize(ic));
		if (error == 0)
			error = fo_settle(fo);
	}
	*more = error == 0 && ic->ic_trec;
	vibefs_mutex_unlock(&ic->ic_lock);
	fo_close(fo);
	vibefs_rwlock_unlock(&ic->ic_io);
	return error;
}

/*
 * Punching a hole.
 */

/*
 * Zeros the bytes [a, b) that written blocks hold. Holes and unwritten
 * extents read as zeros already.
 */
static int
fo_zero_range(struct fop *fo, uint64_t a, uint64_t b)
{
	struct vibefs_fs *fs = fo->fo_ix->ix_fs;
	uint64_t fb, bs, cs, ce;
	vibefs_baddr_t addr;
	struct ext e;
	int error;

	for (fb = a >> BSHIFT; (fb << BSHIFT) < b; fb++) {
		error = em_find(fo, fb, &e);
		if (error == ENOENT)
			continue;
		if (error != 0)
			return error;
		if (e.flags & VIBEFS_EXT_UNWRITTEN)
			continue;
		bs = fb << BSHIFT;
		cs = a > bs ? a : bs;
		ce = b < bs + BSIZE ? b : bs + BSIZE;
		addr = e.addr + (fb - e.off);
		if (cs != bs || ce != bs + BSIZE) {
			error = vibefs_fs_read(fs, addr, fo->fo_buf);
			if (error != 0)
				return error;
		}
		memset(fo->fo_buf + (cs - bs), 0, ce - cs);
		error = vibefs_fs_write(fs, addr, fo->fo_buf);
		if (error != 0)
			return error;
	}
	return 0;
}

/*
 * Takes the blocks [sfb, efb) (multiples of the data block) out of the
 * map. An extent that goes past the range keeps the rest; its new piece
 * is inserted before the old one is changed, so that running out of
 * space leaves the map as it was.
 */
static int
fo_punch_blocks(struct fop *fo, uint64_t sfb, uint64_t efb)
{
	struct ext e, pre, post;
	uint64_t fb, end, cut;
	int error;

	for (fb = sfb; fb < efb; fb = cut) {
		error = em_find(fo, fb, &e);
		if (error == ENOENT) {
			error = em_next(fo, fb, &e);
			if (error == ENOENT || (error == 0 && e.off >= efb))
				return 0;
			if (error != 0)
				return error;
			cut = e.off;
			continue;
		}
		if (error != 0)
			return error;
		end = e.off + e.len;
		cut = end < efb ? end : efb;
		if (cut - fb > RUN_MAX)
			cut = fb + RUN_MAX / fo->fo_ix->ix_dpb *
			    fo->fo_ix->ix_dpb;
		if (!fo_take(fo, COST_PUT(fo_level(fo)) +
		    COST_RUN(cut - fb)))
			return 0;
		error = fo_queue_room(fo);
		if (error != 0)
			return error;
		pre = e;
		pre.len = (uint32_t)(fb - e.off);
		post.off = cut;
		post.addr = e.addr + (cut - e.off);
		post.len = (uint32_t)(end - cut);
		post.flags = e.flags;
		if (post.len > 0) {
			error = em_put(fo, &post);
			if (error != 0)
				return error;
		}
		error = pre.len > 0 ? em_upd(fo, &pre) : em_del(fo, e.off);
		if (error != 0) {
			if (post.len > 0)
				(void)em_del(fo, post.off);
			return error;
		}
		fo_queue_free(fo, e.addr + (fb - e.off),
		    (uint32_t)(cut - fb));
	}
	return 0;
}

/* ic_io held exclusively, ic_lock held. The size does not change. */
static int
ic_punch_blocks_locked(struct fop *fo, uint64_t off, uint64_t end, int again)
{
	struct vibefs_ic *ic = fo->fo_ic;
	uint64_t unit = (uint64_t)fo->fo_ix->ix_dpb << BSHIFT;
	uint64_t size = isize(ic), sb, eb, z;
	int error = 0, ce;

	if (ic->ic_di.i_format == VIBEFS_IFMT_INLINE) {
		if (off < INLINE_MAX)
			memset(ic->ic_di.i_u.raw + off, 0,
			    (end < INLINE_MAX ? end : INLINE_MAX) - off);
		touch_mc(ic);
		return fo_commit(fo);
	}
	/* Past the end of the file is zero: the last unit goes whole. */
	if (end >= size)
		end = roundup_u(end, unit);
	sb = roundup_u(off, unit);
	eb = end - end % unit;
	if (sb >= eb) {
		z = end < size ? end : size;
		if (off < z)
			error = fo_zero_range(fo, off, z);
	} else {
		/* The ends in the first step only. */
		z = sb < size ? sb : size;
		if (!again && off < z)
			error = fo_zero_range(fo, off, z);
		z = end < size ? end : size;
		if (error == 0 && !again && eb < z)
			error = fo_zero_range(fo, eb, z);
		if (error == 0)
			error = fo_punch_blocks(fo, sb >> BSHIFT,
			    eb >> BSHIFT);
	}
	touch_mc(ic);
	ce = fo_commit(fo);
	return error != 0 ? error : ce;
}

/*
 * Gives blocks, as unwritten extents, to the holes of [fb, end_fb), and
 * commits each. *reached is how far all of it is mapped; not to the end
 * with 0 returned: fo_more.
 */
static int
fo_fill_holes(struct fop *fo, uint64_t fb, uint64_t end_fb, uint64_t *reached)
{
	struct ext e, nx, ne;
	uint32_t got;
	uint64_t hole_end, uend;
	vibefs_baddr_t addr;
	int error = 0, rc;

	while (error == 0 && fb < end_fb) {
		rc = em_find(fo, fb, &e);
		if (rc == 0) {
			fb = e.off + e.len;
			continue;
		}
		if (rc != ENOENT) {
			error = rc;
			break;
		}
		rc = em_next(fo, fb, &nx);
		if (rc != 0 && rc != ENOENT) {
			error = rc;
			break;
		}
		hole_end = rc == 0 ? nx.off : EXT_BLOCKS_MAX;
		uend = end_fb < hole_end ? end_fb : hole_end;
		if (!fo_take(fo, COST_PUT(fo_level(fo)) +
		    COST_RUN(uend - fb < RUN_MAX ? uend - fb : RUN_MAX)))
			break;
		error = fo_alloc_run(fo, fb, uend - fb, &addr, &got);
		if (error != 0)
			break;
		ne.off = fb;
		ne.addr = addr;
		ne.len = got;
		ne.flags = VIBEFS_EXT_UNWRITTEN;
		error = em_add_new(fo, &ne);
		if (error != 0) {
			vibefs_alloc_free(fo->fo_ix->ix_alloc, addr, got,
			    VIBEFS_ALLOC_DATA);
			break;
		}
		touch_mc(fo->fo_ic);
		error = fo_commit(fo);
		if (error == 0)
			fb += got;
	}
	*reached = fb;
	return error;
}

/*
 * A punch with data pending: the blocks it cuts must have been concluded,
 * the whole ones it takes are no longer pending, and the size in memory is
 * stored, as what would have brought the one on the disk up may be gone.
 */
static int
ic_punch_locked(struct fop *fo, uint64_t off, uint64_t end, int again)
{
	struct vibefs_ic *ic = fo->fo_ic;
	uint64_t unit = ic_unit(ic), size = isize(ic), stop, sb, eb;
	int error, was = ic->ic_pr.ps_n != 0;

	if (!was)
		return ic_punch_blocks_locked(fo, off, end, again);
	stop = end < size ? end : size;
	if (!again && off < stop && ((off % unit != 0 && pend_block(ic, off)) ||
	    (end < size && end % unit != 0 && pend_block(ic, end))))
		return EBUSY;
	error = prs_grow(&ic->ic_pr, 1);
	if (error != 0)
		return error;
	set_isize(ic, size);
	error = ic_punch_blocks_locked(fo, off, end, again);
	sb = roundup_u(off, (uint32_t)unit);
	eb = end >= size ? roundup_u(end, (uint32_t)unit) : end - end % unit;
	if (error == 0 && sb < eb)
		prs_del(&ic->ic_pr, sb >> BSHIFT, eb >> BSHIFT);
	fo->fo_put |= pend_update(ic, was);
	return error;
}

/*
 * fallocate.
 */

int
vibefs_ic_fallocate(struct vibefs_ic *ic, uint64_t off, uint64_t len,
    int flags)
{
	struct vibefs_step st = VIBEFS_STEP_INIT;
	int error;

	vibefs_ic_long_enter(ic);
	do
		error = vibefs_ic_fallocate_step(ic, off, len, flags, &st);
	while (st.st_more);
	vibefs_ic_long_leave(ic);
	return error;
}

int
vibefs_ic_fallocate_step(struct vibefs_ic *ic, uint64_t off, uint64_t len,
    int flags, struct vibefs_step *st)
{
	struct fop *fo;
	uint32_t dpb;
	uint64_t end, fb, from, end_fb;
	int error, ce, put;

	st->st_more = 0;
	error = file_check(ic, 1);
	if (error != 0)
		return error;
	if ((flags & ~(VIBEFS_FALLOC_KEEP_SIZE | VIBEFS_FALLOC_PUNCH_HOLE)) != 0 ||
	    len == 0)
		return EINVAL;
	if (off > (uint64_t)INT64_MAX || len > (uint64_t)INT64_MAX - off)
		return EFBIG;
	end = off + len;
	vibefs_rwlock_wrlock(&ic->ic_io);
	error = fo_open(&fo, ic);
	if (error != 0) {
		vibefs_rwlock_unlock(&ic->ic_io);
		return error;
	}
	dpb = fo->fo_ix->ix_dpb;
	vibefs_mutex_lock(&ic->ic_lock);
	error = fo_settle(fo);
	if (error != 0 || fo->fo_more)
		goto out;
	if (flags & VIBEFS_FALLOC_PUNCH_HOLE) {
		error = ic_punch_locked(fo, off, end, st->st_started);
		st->st_started = 1;
		goto out;
	}
	if (ic->ic_di.i_format == VIBEFS_IFMT_INLINE) {
		if (end > INLINE_MAX)
			error = fo_inline_to_extents(fo);
		else {
			if (!(flags & VIBEFS_FALLOC_KEEP_SIZE) &&
			    end > isize(ic))
				set_isize(ic, end);
			touch_mc(ic);
			error = fo_commit(fo);
			goto out;
		}
	}
	fb = (off >> BSHIFT) / dpb * dpb;
	end_fb = roundup_u((end + BSIZE - 1) >> BSHIFT, dpb);
	/* From where the last step stopped. */
	from = st->st_pos > fb ? st->st_pos : fb;
	if (error == 0)
		error = fo_fill_holes(fo, from, end_fb, &from);
	/*
	 * All of it is allocated only if nobody made a hole in what the
	 * steps before did: looked at again, with the file held.
	 */
	if (error == 0 && !fo->fo_more && st->st_pos > fb)
		error = fo_fill_holes(fo, fb, end_fb, &from);
	st->st_pos = from;
	if (error == 0 && !fo->fo_more && !(flags & VIBEFS_FALLOC_KEEP_SIZE) &&
	    end > isize(ic))
		set_isize(ic, end);
	touch_mc(ic);
	ce = fo_commit(fo);
	if (error == 0)
		error = ce;
out:
	st->st_more = error == 0 && fo->fo_more;
	vibefs_mutex_unlock(&ic->ic_lock);
	put = fo->fo_put;
	fo_close(fo);
	vibefs_rwlock_unlock(&ic->ic_io);
	if (put)
		vibefs_ic_unref(ic);
	return error;
}

/*
 * Map, bmap, conclude and unmap.
 */

/*
 * What a write to the blocks [sfb, efb) adds to what is pending: the data
 * blocks, and the ranges at most, of holes, unwritten blocks and blocks past
 * the size on the disk that are not pending yet. A block that is written and
 * inside that size is an overwrite and leaves nothing to conclude.
 */
static int
map_new(struct fop *fo, uint64_t sfb, uint64_t efb, uint64_t *nd,
    uint64_t *runs)
{
	struct vibefs_ic *ic = fo->fo_ic;
	/* A block from this one on ends past the size on the disk. */
	uint64_t dfb = vibefs_le64_get(&ic->ic_di.i_size) / ic_unit(ic) *
	    fo->fo_ix->ix_dpb;
	uint64_t fb = sfb, a, b, next, stop, n = 0;
	const struct vibefs_prange *r;
	struct ext e, nx;
	int error;

	*runs = 0;
	while (fb < efb) {
		a = fb;
		error = em_find(fo, fb, &e);
		if (error == 0) {
			next = e.off + e.len;
			b = next < efb ? next : efb;
			if (!(e.flags & VIBEFS_EXT_UNWRITTEN) && a < dfb)
				a = dfb;
		} else if (error == ENOENT) {
			error = em_next(fo, fb, &nx);
			if (error != 0 && error != ENOENT)
				return error;
			next = error == 0 && nx.off < efb ? nx.off : efb;
			b = next;
		} else
			return error;
		while (a < b) {
			r = prs_find(&ic->ic_pr, a, b);
			stop = r == NULL ? b : r->pr_start > a ?
			    r->pr_start : a;
			if (stop > a) {
				n += stop - a;
				(*runs)++;
			}
			if (r == NULL)
				break;
			a = r->pr_end;
		}
		fb = next;
	}
	*nd = n / fo->fo_ix->ix_dpb;
	return 0;
}

/* The blocks of [sfb, efb), all mapped, that are to be concluded. */
static int
map_collect(struct fop *fo, uint64_t sfb, uint64_t efb, struct vibefs_prset *s)
{
	/* A block from this one on ends past the size on the disk. */
	uint64_t dfb = vibefs_le64_get(&fo->fo_ic->ic_di.i_size) /
	    ic_unit(fo->fo_ic) * fo->fo_ix->ix_dpb;
	uint64_t fb = sfb, a, b;
	struct ext e;
	int error;

	while (fb < efb) {
		error = em_find(fo, fb, &e);
		if (error != 0)
			return error;
		a = fb;
		b = e.off + e.len < efb ? e.off + e.len : efb;
		if (!(e.flags & VIBEFS_EXT_UNWRITTEN) && a < dfb)
			a = dfb;
		if (a < b) {
			error = prs_grow(s, 1);
			if (error != 0)
				return error;
			prs_add(s, a, b);
		}
		fb = e.off + e.len;
	}
	return 0;
}

/* The map of a file that is not inline any more; ic_io and ic_lock held. */
static int
ic_map_locked(struct fop *fo, uint64_t off, uint64_t end, int remap,
    int stored, size_t *mapped)
{
	struct vibefs_ic *ic = fo->fo_ic;
	struct vibefs_prset add = { NULL, 0, 0 };
	uint32_t dpb = fo->fo_ix->ix_dpb;
	uint64_t unit = ic_unit(ic), sfb, efb, reached, stop, resv, nd, runs;
	unsigned i;
	int error, fill, pends, was = ic->ic_pr.ps_n != 0;

	sfb = off / unit * dpb;
	efb = roundup_u((end + BSIZE - 1) >> BSHIFT, dpb);
	error = map_new(fo, sfb, efb, &nd, &runs);
	if (error != 0)
		return error;
	pends = nd != 0;
	if (pends) {
		/* Reserved before anything changes. */
		error = prs_grow(&ic->ic_pr, 1);
		if (error != 0)
			return error;
		resv = resv_for(ic, pend_blocks(ic) + nd,
		    (uint64_t)ic->ic_pr.ps_n + runs);
		if (resv > ic->ic_resv) {
			error = vibefs_alloc_resv_add(fo->fo_ix->ix_alloc,
			    resv - ic->ic_resv);
			if (error != 0)
				return error;
			ic->ic_resv = resv;
		}
	}
	fill = fo_fill_holes(fo, sfb, efb, &reached);
	stop = reached << BSHIFT;
	if (stop > end)
		stop = end;
	if (stop <= off) {
		error = fill != 0 ? fill : EIO;
		goto out;
	}
	if (pends) {
		error = map_collect(fo, sfb, reached < efb ? reached : efb,
		    &add);
		if (error == 0)
			error = prs_grow(&ic->ic_pr, add.ps_n);
		if (error != 0)
			goto out;
	}
	/*
	 * The times are those of the write, set when it mapped: writing back
	 * does not change them, or a file written first could end up newer
	 * than one written after it. Only pages stored into through a mapping
	 * may not have been seen yet; and even then a modification time that
	 * was set after the write stays (cp -p, tar).
	 */
	if (!remap)
		ic->ic_mtime_set = 0;
	if (!remap || (stored && !ic->ic_mtime_set))
		touch_mc(ic);
	error = fo_commit(fo);
	if (error != 0)
		goto out;
	/* Nothing from here on fails: the caller is told of all of it. */
	for (i = 0; i < add.ps_n; i++)
		prs_add(&ic->ic_pr, add.ps_v[i].pr_start, add.ps_v[i].pr_end);
	if (stop > vibefs_ic_size(ic))
		ic->ic_msize = stop;
	*mapped = (size_t)(stop - off);
out:
	vibefs_prs_free(&add);
	fo->fo_put |= pend_update(ic, was);
	return error;
}

int
vibefs_ic_map_step(struct vibefs_ic *ic, uint64_t off, size_t len, int clamp,
    int stored, size_t *mapped, int *inlined, struct vibefs_step *st)
{
	struct fop *fo;
	uint64_t size;
	int error, put;

	st->st_more = 0;
	*mapped = 0;
	*inlined = 0;
	error = file_check(ic, 1);
	if (error != 0 || len == 0)
		return error;
	if (off > (uint64_t)INT64_MAX || len > (uint64_t)INT64_MAX - off)
		return EFBIG;
	vibefs_rwlock_wrlock(&ic->ic_io);
	error = fo_open(&fo, ic);
	if (error != 0) {
		vibefs_rwlock_unlock(&ic->ic_io);
		return error;
	}
	vibefs_mutex_lock(&ic->ic_lock);
	if (clamp) {
		size = vibefs_ic_size(ic);
		if (off >= size)
			goto out;
		if (len > size - off)
			len = (size_t)(size - off);
	}
	error = fo_settle(fo);
	if (error != 0 || fo->fo_more)
		goto out;
	if (ic->ic_di.i_format == VIBEFS_IFMT_INLINE) {
		if (off + len <= INLINE_MAX) {
			/* The data is in the inode: it goes by vibefs_ic_write. */
			*inlined = 1;
			*mapped = len;
			goto out;
		}
		error = fo_inline_to_extents(fo);
		if (error == 0)
			error = fo_commit(fo);
		if (error != 0)
			goto out;
	}
	error = ic_map_locked(fo, off, off + len, clamp, stored, mapped);
out:
	st->st_more = error == 0 && fo->fo_more && *mapped < len;
	vibefs_mutex_unlock(&ic->ic_lock);
	put = fo->fo_put;
	fo_close(fo);
	vibefs_rwlock_unlock(&ic->ic_io);
	if (put)
		vibefs_ic_unref(ic);
	return error;
}

/* All the steps; what was mapped before an error is told, not the error. */
static int
ic_map_common(struct vibefs_ic *ic, uint64_t off, size_t len, int clamp,
    int stored, size_t *mapped, int *inlined)
{
	struct vibefs_step st = VIBEFS_STEP_INIT;
	size_t n;
	int error;

	*mapped = 0;
	do {
		error = vibefs_ic_map_step(ic, off + *mapped, len - *mapped,
		    clamp, stored, &n, inlined, &st);
		*mapped += n;
	} while (st.st_more);
	return *mapped != 0 ? 0 : error;
}

int
vibefs_ic_map(struct vibefs_ic *ic, uint64_t off, size_t len, size_t *mapped,
    int *inlined)
{
	return ic_map_common(ic, off, len, 0, 0, mapped, inlined);
}

int
vibefs_ic_remap(struct vibefs_ic *ic, uint64_t off, size_t len, int stored,
    size_t *mapped, int *inlined)
{
	return ic_map_common(ic, off, len, 1, stored, mapped, inlined);
}

void
vibefs_ic_keep_mtime(struct vibefs_ic *ic)
{
	vibefs_mutex_lock(&ic->ic_lock);
	ic->ic_mtime_set = 1;
	vibefs_mutex_unlock(&ic->ic_lock);
}

uint64_t
vibefs_ictx_reserved(struct vibefs_ictx *ix)
{
	return vibefs_alloc_resv(ix->ix_alloc);
}

void
vibefs_ic_forget(struct vibefs_ic *ic)
{
	int was, put;

	vibefs_mutex_lock(&ic->ic_lock);
	was = ic->ic_pr.ps_n != 0;
	prs_del(&ic->ic_pr, 0, UINT64_MAX);
	put = pend_update(ic, was);
	vibefs_mutex_unlock(&ic->ic_lock);
	if (put)
		vibefs_ic_unref(ic);
}

int
vibefs_ic_bmap(struct vibefs_ic *ic, uint64_t fb, vibefs_baddr_t *addr,
    uint32_t *n, uint32_t *flags)
{
	struct fop *fo;
	struct ext e, nx;
	int error, rc;

	error = fo_open(&fo, ic);
	if (error != 0)
		return error;
	vibefs_mutex_lock(&ic->ic_lock);
	if (ic->ic_di.i_format == VIBEFS_IFMT_INLINE) {
		error = EINVAL;
		goto out;
	}
	error = em_find(fo, fb, &e);
	if (error == 0) {
		*addr = e.addr + (fb - e.off);
		*n = (uint32_t)(e.off + e.len - fb);
		*flags = e.flags;
	} else if (error == ENOENT) {
		rc = em_next(fo, fb, &nx);
		if (rc != 0 && rc != ENOENT) {
			error = rc;
			goto out;
		}
		*addr = 0;
		*n = rc == 0 && nx.off - fb < UINT32_MAX ?
		    (uint32_t)(nx.off - fb) : UINT32_MAX;
		*flags = 0;
	}
out:
	vibefs_mutex_unlock(&ic->ic_lock);
	fo_close(fo);
	return error;
}

/*
 * The pending blocks of [sfb, efb) have their data on the disk: the
 * unwritten ones become written, and the size on the disk goes up to
 * target. *reached: up to where, if the step ended before (fo_more).
 * ic_lock held.
 */
static int
ic_convert(struct fop *fo, uint64_t sfb, uint64_t efb, uint64_t target,
    uint64_t *reached)
{
	struct vibefs_ic *ic = fo->fo_ic;
	const struct vibefs_prange *r;
	uint64_t fb = sfb, stop, size;
	struct ext e;
	uint32_t n;
	int error;

	while (fb < efb && (r = prs_find(&ic->ic_pr, fb, efb)) != NULL) {
		if (fb < r->pr_start)
			fb = r->pr_start;
		error = em_find(fo, fb, &e);
		if (error == ENOENT) {
			/* A hole that a failed punch left: nothing to do. */
			fb++;
			continue;
		}
		if (error != 0)
			return error;
		stop = e.off + e.len;
		if (stop > r->pr_end)
			stop = r->pr_end;
		if (stop > efb)
			stop = efb;
		n = (uint32_t)(stop - fb);
		if (e.flags & VIBEFS_EXT_UNWRITTEN) {
			if (!fo_take(fo, COST_PUT(fo_level(fo)))) {
				*reached = fb;
				return 0;
			}
			error = em_mark_written(fo, &e, fb, n);
			if (error != 0)
				return error;
		}
		/* A written extent is never past the size that is stored. */
		size = stop << BSHIFT < target ? stop << BSHIFT : target;
		if (size > vibefs_le64_get(&ic->ic_di.i_size))
			vibefs_le64_set(&ic->ic_di.i_size, size);
		error = fo_commit(fo);
		if (error != 0)
			return error;
		fb = stop;
	}
	if (target > vibefs_le64_get(&ic->ic_di.i_size))
		vibefs_le64_set(&ic->ic_di.i_size, target);
	return fo_commit(fo);
}

/* Takes [off, off + len) out of the pending state: concluded or given up. */
static int
ic_settle(struct vibefs_ic *ic, uint64_t off, uint64_t len, int written,
    uint64_t oldsize, struct vibefs_step *st)
{
	struct fop *fo;
	uint64_t unit, end, sfb, efb, size, dsize, reached;
	int error, was, put;

	st->st_more = 0;
	error = file_check(ic, 1);
	if (error != 0)
		return error;
	unit = ic_unit(ic);
	if (len == 0 || off % unit != 0 || off > (uint64_t)INT64_MAX ||
	    len > (uint64_t)INT64_MAX - off)
		return EINVAL;
	end = off + len;
	error = fo_open(&fo, ic);
	if (error != 0)
		return error;
	vibefs_mutex_lock(&ic->ic_lock);
	size = vibefs_ic_size(ic);
	/* A block in part is data that was not written: up to the end only. */
	if (written && end % unit != 0 && end < size) {
		error = EINVAL;
		goto out;
	}
	was = ic->ic_pr.ps_n != 0;
	if (!was)
		goto out;
	error = prs_grow(&ic->ic_pr, 1);
	if (error != 0)
		goto out;	/* nothing changed: the caller tries again */
	sfb = (off >> BSHIFT) + st->st_pos;
	efb = roundup_u(end, (uint32_t)unit) >> BSHIFT;
	if (written && prs_find(&ic->ic_pr, sfb, efb) != NULL) {
		reached = efb;
		error = ic_convert(fo, sfb, efb, end < size ? end : size,
		    &reached);
		/* A change half made is not to be tried again. */
		if (error != 0)
			error = EIO;
		else if (fo->fo_more) {
			/*
			 * The rest is still pending; the caller has a
			 * reference to come back with.
			 */
			prs_del(&ic->ic_pr, sfb, reached);
			(void)pend_update(ic, was);
			st->st_pos = reached - (off >> BSHIFT);
			st->st_more = 1;
			if (!st->st_started)
				vibefs_ic_ref(ic);
			st->st_started = 1;
			goto out;
		}
	}
	dsize = vibefs_le64_get(&ic->ic_di.i_size);
	if (oldsize < ic->ic_msize && end >= ic->ic_msize)
		ic->ic_msize = oldsize > dsize ? oldsize : dsize;
	prs_del(&ic->ic_pr, sfb, efb);
	fo->fo_put |= pend_update(ic, was);
out:
	vibefs_mutex_unlock(&ic->ic_lock);
	put = fo->fo_put;
	fo_close(fo);
	if (put)
		(void)vibefs_ic_put(ic);
	return error;
}

int
vibefs_ic_conclude_step(struct vibefs_ic *ic, uint64_t off, uint64_t len,
    int ioerror, struct vibefs_step *st)
{
	return ic_settle(ic, off, len, ioerror == 0, UINT64_MAX, st);
}

int
vibefs_ic_conclude(struct vibefs_ic *ic, uint64_t off, uint64_t len,
    int ioerror)
{
	struct vibefs_step st = VIBEFS_STEP_INIT;
	int error;

	do
		error = vibefs_ic_conclude_step(ic, off, len, ioerror, &st);
	while (st.st_more);
	if (st.st_started)
		(void)vibefs_ic_put(ic);
	return error;
}

int
vibefs_ic_unmap(struct vibefs_ic *ic, uint64_t off, uint64_t len,
    uint64_t oldsize)
{
	struct vibefs_step st = VIBEFS_STEP_INIT;

	/* Nothing is converted: one step. */
	return ic_settle(ic, off, len, 0, oldsize, &st);
}

/*
 * Deletion.
 */

struct nlist {
	struct vibefs_ictx *nl_ix;
	struct vibefs_bt_ctx nl_c;
	vibefs_baddr_t	*nl_a;
	size_t		nl_n, nl_cap;
};

static int
nl_add(struct nlist *l, vibefs_baddr_t addr)
{
	vibefs_baddr_t *na;
	size_t ncap;

	if (l->nl_n == l->nl_cap) {
		ncap = l->nl_cap == 0 ? 16 : l->nl_cap * 2;
		na = vibefs_os_alloc(ncap * sizeof(*na));
		if (na == NULL)
			return ENOMEM;
		if (l->nl_a != NULL) {
			memcpy(na, l->nl_a, l->nl_n * sizeof(*na));
			vibefs_os_free(l->nl_a, l->nl_cap * sizeof(*na));
		}
		l->nl_a = na;
		l->nl_cap = ncap;
	}
	l->nl_a[l->nl_n++] = addr;
	return 0;
}

/* Every node below addr, read through the cache. */
/*
 * The keys under addr are within [lo, hi): a node named twice by a damaged
 * tree fails one of the two ranges, so the list is no longer than the tree.
 */
static int
nl_collect(struct nlist *l, vibefs_baddr_t addr, int level, unsigned depth,
    uint64_t lo, uint64_t hi)
{
	struct vibefs_bt_node *n;
	const char *why;
	unsigned i, count;
	int error;

	if (depth > VIBEFS_BT_LEVEL_MAX)
		return EBADMSG;
	error = nl_add(l, addr);
	if (error != 0)
		return error;
	n = vibefs_os_alloc(sizeof(*n));
	if (n == NULL)
		return ENOMEM;
	error = vibefs_cache_read(l->nl_ix->ix_cache, addr,
	    VIBEFS_MAGIC_BTNODE, n);
	if (error == 0 && vibefs_bt_node_check_fields(n, &l->nl_c, level,
	    &why) != VIBEFS_CHK_OK)
		error = EBADMSG;
	count = 0;
	if (error == 0)
		count = vibefs_le16_get(&((const struct vibefs_hdr_btree *)
		    n->bt_hdr.h_specific)->hn_nitems);
	/* An empty leaf only as the whole tree. */
	if (error == 0 && level == 0 && count == 0 && depth != 0)
		error = EBADMSG;
	if (error == 0 && level == 0)
		for (i = 0; i < count && error == 0; i++) {
			uint64_t key = vibefs_le64_get(
			    &n->bt_u.items[i].it_key);

			if (key < lo || (key >= hi && hi != UINT64_MAX))
				error = EBADMSG;
		}
	if (error == 0 && level > 0)
		for (i = 0; i < count && error == 0; i++) {
			uint64_t key = vibefs_le64_get(&n->bt_u.ptrs[i].p_key);
			uint64_t next = i + 1 < count ? vibefs_le64_get(
			    &n->bt_u.ptrs[i + 1].p_key) : hi;

			if (i > 0 && (key < lo || (key >= hi && hi != UINT64_MAX)))
				error = EBADMSG;
			else
				error = nl_collect(l, vibefs_le64_get(
				    &n->bt_u.ptrs[i].p_child), level - 1,
				    depth + 1, i > 0 ? key : lo,
				    next < hi ? next : hi);
		}
	vibefs_os_free(n, sizeof(*n));
	return error;
}

/*
 * The nodes of a directory tree of a directory being deleted: the root
 * goes back to empty, the inode is stored, and then the nodes are freed.
 */
static int
free_dirtree(struct vibefs_ic *ic)
{
	struct vibefs_ictx *ix = ic->ic_ix;
	struct vibefs_ino_btroot *r = &ic->ic_di.i_u.root;
	struct nlist l;
	unsigned i, count, lvl;
	size_t k;
	int error = 0;

	memset(&l, 0, sizeof(l));
	l.nl_ix = ix;
	l.nl_c.bc_meta = &ix->ix_fs->fs_meta;
	l.nl_c.bc_seed = ix->ix_fs->fs_seed;
	l.nl_c.bc_owner = ic->ic_num;
	l.nl_c.bc_type = VIBEFS_T_DIR;
	count = vibefs_le16_get(&r->ir_count);
	lvl = vibefs_le16_get(&r->ir_level);
	for (i = 0; i < count && error == 0; i++)
		error = nl_collect(&l, vibefs_le64_get(&r->ir_ptrs[i].p_child),
		    (int)lvl - 1, 0,
		    i > 0 ? vibefs_le64_get(&r->ir_ptrs[i].p_key) : 0,
		    i + 1 < count ? vibefs_le64_get(&r->ir_ptrs[i + 1].p_key) :
		    UINT64_MAX);
	if (error == 0) {
		memset(&ic->ic_di.i_u, 0, sizeof(ic->ic_di.i_u));
		vibefs_le16_set(&r->ir_level, 1);
		blocks_sub(ic, l.nl_n);
		error = vibefs_ic_store(ic);
		if (error == 0) {
			for (k = 0; k < l.nl_n; k++) {
				vibefs_cache_forget(ix->ix_cache, l.nl_a[k]);
				vibefs_alloc_bt_free(ix->ix_alloc, l.nl_a[k]);
			}
		} else
			vibefs_os_log(VIBEFS_LOG_ERR, "directory %#llx: %zu "
			    "nodes leaked", (unsigned long long)ic->ic_num,
			    l.nl_n);
	}
	if (l.nl_a != NULL)
		vibefs_os_free(l.nl_a, l.nl_cap * sizeof(*l.nl_a));
	return error;
}

int
vibefs_file_free_step(struct vibefs_ic *ic, unsigned budget, int *more)
{
	struct fop *fo;
	uint16_t type = vibefs_le16_get(&ic->ic_di.i_mode) & VIBEFS_S_IFMT;
	int error;

	*more = 0;
	if (type == VIBEFS_S_IFDIR) {
		if (ic->ic_di.i_format == VIBEFS_IFMT_DIRTREE &&
		    vibefs_le16_get(&ic->ic_di.i_u.root.ir_count) != 0)
			return free_dirtree(ic);
		return 0;
	}
	if (type != VIBEFS_S_IFREG && type != VIBEFS_S_IFLNK)
		return 0;
	if (ic->ic_di.i_format != VIBEFS_IFMT_EXTENTS &&
	    ic->ic_di.i_format != VIBEFS_IFMT_EXTTREE)
		return 0;
	error = fo_open(&fo, ic);
	if (error != 0)
		return error;
	if (budget != 0 && budget < fo_budget(fo))
		fo->fo_budget = budget;
	error = fo_trim(fo, 0);
	*more = error == 0 && fo->fo_more;
	fo_close(fo);
	return error;
}

/*
 * Relocation.
 */

/* Old places, freed once the inode says the new ones. */
#define MOVED_MAX	64

struct moved {
	struct {
		vibefs_baddr_t addr;
		uint32_t n;
	} run[MOVED_MAX];
	unsigned	nrun, nnode;
	vibefs_baddr_t	node[MOVED_MAX];
};

/* Copies n blocks through the buffer. */
static int
reloc_copy(struct fop *fo, struct vibefs_reloc *rl, vibefs_baddr_t from,
    vibefs_baddr_t to, uint32_t n)
{
	struct vibefs_fs *fs = fo->fo_ix->ix_fs;
	uint32_t k;
	int error = 0;

	for (; n > 0 && error == 0; n -= k, from += k, to += k) {
		k = n > VIBEFS_RELOC_BUF ? VIBEFS_RELOC_BUF : n;
		error = vibefs_fs_read_run(fs, from, k, rl->rl_buf);
		if (error == 0)
			error = vibefs_fs_write_run(fs, to, k, rl->rl_buf);
	}
	return error;
}

/*
 * Moves the start of extent e, or all of it. A part that stays for the
 * next call becomes an extent of its own first.
 */
static int
reloc_extent(struct fop *fo, struct vibefs_reloc *rl, struct ext *e,
    struct moved *m, vibefs_baddr_t *goal)
{
	struct vibefs_alloc *a = fo->fo_ix->ix_alloc;
	uint32_t dpb = vibefs_alloc_dpb(a), cap, got;
	struct ext head, tail;
	vibefs_baddr_t to;
	int error;

	cap = dpb > 4 * VIBEFS_RELOC_BUF ? dpb : 4 * VIBEFS_RELOC_BUF;
	if (cap > rl->rl_blocks)
		cap = (uint32_t)rl->rl_blocks;
	cap -= cap % dpb;
	if (cap == 0)
		return EAGAIN;
	if (cap > e->len)
		cap = e->len;
	error = vibefs_alloc_blocks(a, *goal, cap, dpb, VIBEFS_ALLOC_DATA, &to,
	    &got);
	if (error != 0)
		return error;
	head = *e;
	if (got < e->len) {
		tail = *e;
		tail.off += got;
		tail.addr += got;
		tail.len -= got;
		head.len = got;
		error = em_upd(fo, &head);
		if (error == 0) {
			error = em_put(fo, &tail);
			if (error != 0)
				(void)em_upd(fo, e);
		}
		if (error != 0)
			goto give_back;
	}
	error = reloc_copy(fo, rl, head.addr, to, got);
	if (error != 0)
		goto give_back;
	head.addr = to;
	error = em_upd(fo, &head);
	if (error != 0)
		goto give_back;
	m->run[m->nrun].addr = e->addr;
	m->run[m->nrun++].n = got;
	rl->rl_blocks -= got;
	rl->rl_moved += got;
	*goal = to + got;
	return 0;
give_back:
	vibefs_alloc_free(a, to, got, VIBEFS_ALLOC_DATA);
	return error;
}

static int
reloc_picks(void *arg, vibefs_baddr_t addr)
{
	return vibefs_alloc_draining(arg, addr);
}

int
vibefs_ic_relocate(struct vibefs_ic *ic, struct vibefs_reloc *rl)
{
	struct vibefs_alloc *a = ic->ic_ix->ix_alloc;
	struct vibefs_inode *was;
	struct moved *m;
	struct fop *fo;
	struct ext e;
	vibefs_baddr_t goal = 0;
	unsigned i, max, nnode = 0, fmt;
	int error, e2, first = 1;

	m = vibefs_os_alloc(sizeof(*m));
	was = vibefs_os_alloc(sizeof(*was));
	if (m == NULL || was == NULL) {
		if (m != NULL)
			vibefs_os_free(m, sizeof(*m));
		if (was != NULL)
			vibefs_os_free(was, sizeof(*was));
		return ENOMEM;
	}
	memset(m, 0, sizeof(*m));
	vibefs_rwlock_wrlock(&ic->ic_io);
	vibefs_mutex_lock(&ic->ic_lock);
	error = fo_open(&fo, ic);
	if (error != 0)
		goto unlock;
	*was = ic->ic_di;
	fmt = ic->ic_di.i_format;
	if (fmt == VIBEFS_IFMT_DIRTREE)
		fo->fo_t.bt_type = VIBEFS_T_DIR;

	/* The data: extents in the inode or in the extent tree. */
	while (error == 0 && (fmt == VIBEFS_IFMT_EXTENTS ||
	    fmt == VIBEFS_IFMT_EXTTREE)) {
		/*
		 * The extent at block 0, then each one past the last: the
		 * rest of one that was cut starts past it too.
		 */
		if (first)
			error = em_find(fo, 0, &e);
		if (!first || error == ENOENT)
			error = em_next(fo, first ? 0 : e.off, &e);
		first = 0;
		if (error != 0) {
			if (error == ENOENT)
				error = 0;
			break;
		}
		if (vibefs_alloc_draining(a, e.addr)) {
			if (rl->rl_items == 0 || m->nrun == MOVED_MAX) {
				error = EAGAIN;
				break;
			}
			error = reloc_extent(fo, rl, &e, m, &goal);
			if (error != 0)
				break;
			rl->rl_items--;
		}
	}

	/* The nodes of the tree, if the inode has one now. */
	fmt = ic->ic_di.i_format;
	if (error == 0 && (fmt == VIBEFS_IFMT_EXTTREE ||
	    fmt == VIBEFS_IFMT_DIRTREE)) {
		max = rl->rl_items < MOVED_MAX ? rl->rl_items : MOVED_MAX;
		error = vibefs_bt_relocate(&fo->fo_t, reloc_picks, a, m->node,
		    max, &nnode);
		rl->rl_items -= nnode;
		rl->rl_moved += nnode;
		/* fo_alloc counted the copies; the old ones go. */
		blocks_sub(ic, nnode);
	}

	/* A file with nothing there is not written: it would fill the
	 * transaction with inode blocks that did not change. */
	e2 = m->nrun != 0 || nnode != 0 ||
	    memcmp(was, &ic->ic_di, sizeof(*was)) != 0 ? fo_commit(fo) : 0;
	if (e2 != 0)
		error = e2;	/* the old places are leaked, not freed */
	else {
		for (i = 0; i < m->nrun; i++)
			vibefs_alloc_free_now(a, m->run[i].addr, m->run[i].n,
			    VIBEFS_ALLOC_DATA);
		for (i = 0; i < nnode; i++)
			vibefs_alloc_free_now(a, m->node[i], 1,
			    VIBEFS_ALLOC_META);
	}
	fo_close(fo);
unlock:
	vibefs_mutex_unlock(&ic->ic_lock);
	vibefs_rwlock_unlock(&ic->ic_io);
	vibefs_os_free(was, sizeof(*was));
	vibefs_os_free(m, sizeof(*m));
	return error;
}

/*
 * The extents of a system file are metadata runs of any length and place:
 * what ext_sane asks of file data does not hold for them.
 */
struct sysin {
	int		(*picks)(void *, vibefs_baddr_t);
	void		*arg;
};

static int
sys_in_cb(void *arg, uint64_t key, const uint8_t *rec, unsigned size)
{
	const struct sysin *s = arg;
	struct vibefs_extent d;
	struct ext e;

	(void)key;
	if (size < sizeof(d))
		return EBADMSG;
	memcpy(&d, rec, sizeof(d));
	ext_get(&d, &e);
	(void)s->picks(s->arg, e.addr);
	return 0;
}

int
vibefs_sys_data_in(struct vibefs_ictx *ix, vibefs_ino_t sino,
    int (*picks)(void *, vibefs_baddr_t), void *arg)
{
	struct vibefs_ic *ic;
	struct sysin s;
	struct fop *fo;
	struct ext e;
	unsigned i, n;
	int error;

	/* Not one of the table: nobody else ever holds a system inode. */
	ic = vibefs_os_alloc(sizeof(*ic));
	if (ic == NULL)
		return ENOMEM;
	memset(ic, 0, sizeof(*ic));
	ic->ic_ix = ix;
	ic->ic_num = sino;
	error = vibefs_cache_read_inode(ix->ix_cache, sino, &ic->ic_di);
	if (error == 0 && ic->ic_di.i_format == VIBEFS_IFMT_EXTENTS) {
		n = arr_count(ic);
		if (n > VIBEFS_INO_EXTENTS_MAX)
			error = EBADMSG;
		for (i = 0; error == 0 && i < n; i++) {
			ext_get(&ic->ic_di.i_u.ext.ie_ext[i], &e);
			(void)picks(arg, e.addr);
		}
	} else if (error == 0 && ic->ic_di.i_format == VIBEFS_IFMT_EXTTREE) {
		error = fo_open(&fo, ic);
		if (error == 0) {
			s.picks = picks;
			s.arg = arg;
			error = vibefs_bt_iterate(&fo->fo_t, 0, sys_in_cb, &s);
			fo_close(fo);
		}
	}
	vibefs_os_free(ic, sizeof(*ic));
	return error;
}
