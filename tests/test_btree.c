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
 * The B+ tree write side against a model in memory. Blocks live in a
 * store in memory that seals them and raises their version when it
 * "flushes", like the cache will. After many operations, the whole tree
 * is walked with the read side (checksums included) and compared with
 * the model; the blocks reached must be exactly the blocks allocated.
 * The random sequences use a fixed seed.
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vibefs_btree.h"
#include "vibefs_crc.h"
#include "vibefs_meta.h"

#include "vibefs_test.h"

#define BLK		VIBEFS_META_SIZE
#define REGION		1ull
#define RECMAX		VIBEFS_BT_RECORD_MAX

static uint64_t rng = 0x9e3779b97f4a7c15ull;

static uint64_t
rnd(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return rng;
}

static unsigned
rndn(unsigned n)
{
	return (unsigned)(rnd() % n);
}

/* Store in memory: block b of region 1, 1 <= b < nblk. */
struct store {
	unsigned	nblk;
	uint8_t		*blk;
	uint8_t		*used, *dirty;
	uint64_t	*version;
	unsigned	nused;
	unsigned	fail_pct;	/* allocations that fail, in percent */
	unsigned	bad;		/* writes or frees of free blocks */
	unsigned	badver;		/* versions not carried over */
	uint32_t	seed;
	vibefs_uuid_t	meta;
	unsigned	from;	/* no allocation below this block */
};

static int
blk_index(const struct store *s, vibefs_baddr_t a, unsigned *b)
{
	if ((a >> 32) != REGION)
		return 0;
	*b = (unsigned)a;
	return *b > 0 && *b < s->nblk;
}

static int
st_read(void *arg, vibefs_baddr_t a, void *buf)
{
	struct store *s = arg;
	unsigned b;

	if (!blk_index(s, a, &b) || !s->used[b])
		return EINVAL;
	memcpy(buf, s->blk + (size_t)b * BLK, BLK);
	return 0;
}

static int
st_write(void *arg, vibefs_baddr_t a, const void *buf)
{
	struct store *s = arg;
	unsigned b;

	if (!blk_index(s, a, &b) || !s->used[b]) {
		s->bad++;
		return EINVAL;
	}
	memcpy(s->blk + (size_t)b * BLK, buf, BLK);
	s->dirty[b] = 1;
	return 0;
}

static int
st_alloc(void *arg, vibefs_baddr_t hint, vibefs_baddr_t *a)
{
	struct store *s = arg;
	unsigned i, b, start;

	if (s->fail_pct != 0 && rndn(100) < s->fail_pct)
		return ENOSPC;
	if (!blk_index(s, hint, &start))
		start = 1;
	for (i = 0; i < s->nblk - 1; i++) {
		b = 1 + (start - 1 + i) % (s->nblk - 1);
		if (s->used[b] || b < s->from)
			continue;
		s->used[b] = 1;
		s->dirty[b] = 0;
		s->version[b] = 0;
		memset(s->blk + (size_t)b * BLK, 0, BLK);
		s->nused++;
		*a = REGION << 32 | b;
		return 0;
	}
	return ENOSPC;
}

static void
st_free(void *arg, vibefs_baddr_t a)
{
	struct store *s = arg;
	unsigned b;

	if (!blk_index(s, a, &b) || !s->used[b]) {
		s->bad++;
		return;
	}
	s->used[b] = 0;
	s->dirty[b] = 0;
	memset(s->blk + (size_t)b * BLK, 0xdb, BLK);
	s->nused--;
}

/* What the cache will do on the way to disk: new version, checksum. */
static void
st_flush(struct store *s)
{
	struct vibefs_hdr *h;
	unsigned b;

	for (b = 1; b < s->nblk; b++) {
		if (!s->used[b] || !s->dirty[b])
			continue;
		h = (struct vibefs_hdr *)(void *)(s->blk + (size_t)b * BLK);
		if (vibefs_le64_get(&h->h_version) != s->version[b])
			s->badver++;
		vibefs_le64_set(&h->h_version, ++s->version[b]);
		vibefs_hdr_seal(h, s->seed);
		s->dirty[b] = 0;
	}
}

/* Model: records sorted by key; the contents follow from key and gen. */
struct mrec {
	uint64_t	key;
	unsigned	size;
	unsigned	gen;
};

struct fx {
	const char	*name;
	struct store	st;
	struct vibefs_bt_store bs;
	struct vibefs_bt_tree t;
	struct vibefs_ino_btroot iroot;
	struct mrec	*m;
	unsigned	n, cap;
	int		allow_enospc;
	unsigned	enospc;
	unsigned	maxdepth;
};

static void
fill(uint8_t *buf, uint64_t key, unsigned gen, unsigned size)
{
	unsigned i;

	for (i = 0; i < size; i++)
		buf[i] = (uint8_t)(key * 131 + (key >> 29) + gen * 17 + i * 7);
}

static unsigned
m_lb(const struct fx *f, uint64_t key)
{
	unsigned lo = 0, hi = f->n, mid;

	while (lo < hi) {
		mid = lo + (hi - lo) / 2;
		if (f->m[mid].key < key)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

static int
m_has(const struct fx *f, uint64_t key, unsigned *pos)
{
	*pos = m_lb(f, key);
	return *pos < f->n && f->m[*pos].key == key;
}

static void
fx_init(struct fx *f, const char *name, unsigned nblk, int iroot,
    unsigned maxptrs, unsigned maxroot)
{
	unsigned i;

	memset(f, 0, sizeof(*f));
	f->name = name;
	f->st.nblk = nblk;
	f->st.blk = calloc(nblk, BLK);
	f->st.used = calloc(nblk, 1);
	f->st.dirty = calloc(nblk, 1);
	f->st.version = calloc(nblk, sizeof(uint64_t));
	for (i = 0; i < sizeof(f->st.meta.b); i++)
		f->st.meta.b[i] = (uint8_t)(0x51 + i * 3);
	f->st.seed = vibefs_meta_crc_seed(&f->st.meta);
	f->bs.bs_read = st_read;
	f->bs.bs_write = st_write;
	f->bs.bs_alloc = st_alloc;
	f->bs.bs_free = st_free;
	f->bs.bs_arg = &f->st;
	f->t.bt_store = &f->bs;
	f->t.bt_meta = &f->st.meta;
	f->t.bt_maxptrs = maxptrs;
	f->t.bt_maxroot = maxroot;
	if (iroot) {
		f->t.bt_owner = 0x100000123ull;		/* an inode */
		f->t.bt_type = VIBEFS_T_EXTENTS;
		f->t.bt_iroot = &f->iroot;
		vibefs_le16_set(&f->iroot.ir_level, 1);
	} else {
		f->t.bt_owner = 1;			/* a region */
		f->t.bt_type = VIBEFS_T_INODE_GROUPS;
	}
	f->cap = 70000;
	f->m = calloc(f->cap, sizeof(*f->m));
	if (f->st.blk == NULL || f->st.used == NULL || f->st.dirty == NULL ||
	    f->st.version == NULL || f->m == NULL) {
		fprintf(stderr, "out of memory\n");
		exit(1);
	}
}

static void
fx_free(struct fx *f)
{
	free(f->st.blk);
	free(f->st.used);
	free(f->st.dirty);
	free(f->st.version);
	free(f->m);
}

/* Validation. */

struct vstate {
	struct fx	*f;
	uint8_t		*reached;
	unsigned	nreached, dup, recs, badrec, badnode;
	uint8_t		buf[RECMAX];
};

static int
v_node(void *arg, vibefs_baddr_t a, int level)
{
	struct vstate *vs = arg;
	unsigned b;

	(void)level;
	if (!blk_index(&vs->f->st, a, &b))
		return 0;	/* reported by the walk */
	if (vs->reached[b])
		vs->dup++;
	else
		vs->nreached++;
	vs->reached[b] = 1;
	return 0;
}

static int
v_rec(void *arg, uint64_t key, const uint8_t *rec, unsigned size)
{
	struct vstate *vs = arg;
	const struct mrec *m;

	if (vs->recs >= vs->f->n) {
		vs->badrec++;
		return 0;
	}
	m = &vs->f->m[vs->recs++];
	fill(vs->buf, m->key, m->gen, m->size);
	if (key != m->key || size != m->size || memcmp(rec, vs->buf, size) != 0)
		vs->badrec++;
	return 0;
}

static int
v_bad(void *arg, vibefs_baddr_t a, int chk, const char *why)
{
	struct vstate *vs = arg;

	fprintf(stderr, "%s: node %#llx: %s (%s)\n", vs->f->name,
	    (unsigned long long)a, why, vibefs_chk_str(chk));
	vs->badnode++;
	return 0;
}

/*
 * Smallest key of a subtree; checks that every pointer key is the
 * smallest key below it, that no node is empty and that leaves are
 * packed. *depth: nodes from here down to the leaves.
 */
static uint64_t
sub_min(struct fx *f, vibefs_baddr_t a, unsigned *bad, unsigned *depth)
{
	struct vibefs_bt_node *n;
	const struct vibefs_hdr_btree *hn;
	unsigned i, cnt, off, d = 0;
	uint64_t key = 0;

	n = malloc(sizeof(*n));
	if (n == NULL || st_read(&f->st, a, n) != 0) {
		(*bad)++;
		free(n);
		return 0;
	}
	hn = (const struct vibefs_hdr_btree *)(const void *)n->bt_hdr.h_specific;
	cnt = vibefs_le16_get(&hn->hn_nitems);
	if (cnt == 0) {
		(*bad)++;
		free(n);
		return 0;
	}
	if (vibefs_le16_get(&n->bt_hdr.h_level) == 0) {
		off = BLK;
		for (i = 0; i < cnt; i++) {
			off -= vibefs_le16_get(&n->bt_u.items[i].it_size);
			if (vibefs_le16_get(&n->bt_u.items[i].it_off) != off)
				(*bad)++;
		}
		if (vibefs_le16_get(&hn->hn_data_start) != off)
			(*bad)++;
		key = vibefs_le64_get(&n->bt_u.items[0].it_key);
		*depth = 1;
		free(n);
		return key;
	}
	for (i = 0; i < cnt; i++) {
		if (sub_min(f, vibefs_le64_get(&n->bt_u.ptrs[i].p_child), bad,
		    &d) != vibefs_le64_get(&n->bt_u.ptrs[i].p_key))
			(*bad)++;
	}
	key = vibefs_le64_get(&n->bt_u.ptrs[0].p_key);
	*depth = d + 1;
	free(n);
	return key;
}

static unsigned
node_count(struct fx *f, vibefs_baddr_t a, unsigned *level)
{
	struct vibefs_bt_node n;

	if (st_read(&f->st, a, &n) != 0)
		return 0;
	*level = vibefs_le16_get(&n.bt_hdr.h_level);
	return vibefs_le16_get(&((const struct vibefs_hdr_btree *)(const void *)
	    n.bt_hdr.h_specific)->hn_nitems);
}

static void
validate(struct fx *f)
{
	struct vibefs_bt_ctx c;
	struct vibefs_bt_visit v;
	struct vstate vs;
	unsigned i, cnt, lvl, bad = 0, depth = 0, d;

	st_flush(&f->st);
	memset(&vs, 0, sizeof(vs));
	vs.f = f;
	vs.reached = calloc(f->st.nblk, 1);
	memset(&c, 0, sizeof(c));
	c.bc_read = st_read;
	c.bc_rctx = &f->st;
	c.bc_seed = f->st.seed;
	c.bc_meta = &f->st.meta;
	c.bc_owner = f->t.bt_owner;
	c.bc_type = f->t.bt_type;
	memset(&v, 0, sizeof(v));
	v.bv_node = v_node;
	v.bv_rec = v_rec;
	v.bv_bad = v_bad;
	v.bv_arg = &vs;
	if (f->t.bt_iroot != NULL)
		CHECK(vibefs_bt_walk_iroot(&c, f->t.bt_iroot, &v) == 0);
	else if (f->t.bt_root != 0)
		CHECK(vibefs_bt_walk_block(&c, f->t.bt_root, &v) == 0);
	CHECK(vs.badnode == 0);
	CHECK(vs.badrec == 0);
	CHECK(vs.recs == f->n);
	CHECK(vs.dup == 0);
	CHECK(vs.nreached == f->st.nused);	/* no leak */
	CHECK(f->st.bad == 0);
	CHECK(f->st.badver == 0);
	free(vs.reached);

	/* Exact smallest keys, packed leaves, root rules. */
	if (f->t.bt_iroot != NULL) {
		cnt = vibefs_le16_get(&f->iroot.ir_count);
		lvl = vibefs_le16_get(&f->iroot.ir_level);
		for (i = 0; i < cnt; i++) {
			if (sub_min(f, vibefs_le64_get(&f->iroot.ir_ptrs[i].p_child),
			    &bad, &d) != vibefs_le64_get(&f->iroot.ir_ptrs[i].p_key))
				bad++;
			if (d != lvl)
				bad++;
		}
		depth = cnt > 0 ? lvl : 0;
		if (cnt == 0)
			CHECK(lvl == 1);
		/* Back in the inode as soon as the single child fits. */
		if (lvl > 1 && cnt == 1) {
			unsigned cl;
			unsigned max = f->t.bt_maxroot ? f->t.bt_maxroot :
			    VIBEFS_INO_ROOT_PTRS;

			CHECK(node_count(f, vibefs_le64_get(
			    &f->iroot.ir_ptrs[0].p_child), &cl) > max);
		}
	} else if (f->t.bt_root != 0) {
		sub_min(f, f->t.bt_root, &bad, &depth);
		cnt = node_count(f, f->t.bt_root, &lvl);
		if (lvl > 0)
			CHECK(cnt >= 2);
	}
	CHECK(bad == 0);
	if (depth > f->maxdepth)
		f->maxdepth = depth;
}

/* Operations, each against the model. */

static int
root_changed(struct fx *f, const struct vibefs_ino_btroot *r0,
    vibefs_baddr_t root0)
{
	if (f->t.bt_iroot != NULL)
		return memcmp(r0, &f->iroot, sizeof(*r0)) != 0;
	return root0 != f->t.bt_root;
}

static void
do_insert(struct fx *f, uint64_t key, unsigned size)
{
	uint8_t buf[RECMAX];
	struct vibefs_ino_btroot r0 = f->iroot;
	vibefs_baddr_t root0 = f->t.bt_root;
	unsigned pos, gen = (unsigned)rnd();
	int error, has;

	fill(buf, key, gen, size);
	has = m_has(f, key, &pos);
	f->t.bt_dirty = 0;
	error = vibefs_bt_insert(&f->t, key, buf, size);
	CHECK(f->t.bt_dirty == root_changed(f, &r0, root0));
	if (has) {
		CHECK(error == EEXIST);
		return;
	}
	if (error == ENOSPC && f->allow_enospc) {
		f->enospc++;
		CHECK(!root_changed(f, &r0, root0));
		return;
	}
	CHECK(error == 0);
	if (error != 0 || f->n == f->cap)
		return;
	memmove(&f->m[pos + 1], &f->m[pos], (f->n - pos) * sizeof(*f->m));
	f->m[pos].key = key;
	f->m[pos].size = size;
	f->m[pos].gen = gen;
	f->n++;
}

static void
do_replace(struct fx *f, uint64_t key, unsigned size)
{
	uint8_t buf[RECMAX];
	struct vibefs_ino_btroot r0 = f->iroot;
	vibefs_baddr_t root0 = f->t.bt_root;
	unsigned pos, gen = (unsigned)rnd();
	int error, has;

	fill(buf, key, gen, size);
	has = m_has(f, key, &pos);
	f->t.bt_dirty = 0;
	error = vibefs_bt_replace(&f->t, key, buf, size);
	CHECK(f->t.bt_dirty == root_changed(f, &r0, root0));
	if (!has) {
		CHECK(error == ENOENT);
		return;
	}
	if (error == ENOSPC && f->allow_enospc) {
		f->enospc++;
		return;
	}
	CHECK(error == 0);
	if (error != 0)
		return;
	f->m[pos].size = size;
	f->m[pos].gen = gen;
}

static void
do_delete(struct fx *f, uint64_t key)
{
	struct vibefs_ino_btroot r0 = f->iroot;
	vibefs_baddr_t root0 = f->t.bt_root;
	unsigned pos;
	int error, has;

	has = m_has(f, key, &pos);
	f->t.bt_dirty = 0;
	error = vibefs_bt_delete(&f->t, key);
	CHECK(f->t.bt_dirty == root_changed(f, &r0, root0));
	if (!has) {
		CHECK(error == ENOENT);
		return;
	}
	CHECK(error == 0);
	if (error != 0)
		return;
	memmove(&f->m[pos], &f->m[pos + 1], (f->n - pos - 1) * sizeof(*f->m));
	f->n--;
}

static void
do_find(struct fx *f, uint64_t key)
{
	uint8_t buf[RECMAX], want[RECMAX];
	uint64_t found = 0;
	unsigned size = 0, pos;
	int error, has;

	has = m_has(f, key, &pos);
	error = vibefs_bt_find(&f->t, key, VIBEFS_BT_EXACT, &found, buf, &size);
	if (has) {
		fill(want, key, f->m[pos].gen, f->m[pos].size);
		CHECK(error == 0 && found == key && size == f->m[pos].size &&
		    memcmp(buf, want, size) == 0);
	} else
		CHECK(error == ENOENT);

	/* Floor: the record at pos if it has this key, else the one before. */
	if (!has) {
		if (pos == 0) {
			CHECK(vibefs_bt_find(&f->t, key, VIBEFS_BT_FLOOR, &found,
			    buf, &size) == ENOENT);
			return;
		}
		pos--;
	}
	error = vibefs_bt_find(&f->t, key, VIBEFS_BT_FLOOR, &found, buf, &size);
	fill(want, f->m[pos].key, f->m[pos].gen, f->m[pos].size);
	CHECK(error == 0 && found == f->m[pos].key &&
	    size == f->m[pos].size && memcmp(buf, want, size) == 0);
}

struct itst {
	struct fx	*f;
	unsigned	pos, left, bad;
	uint8_t		buf[RECMAX];
};

static int
it_fn(void *arg, uint64_t key, const uint8_t *rec, unsigned size)
{
	struct itst *is = arg;
	const struct mrec *m;

	if (is->pos >= is->f->n) {
		is->bad++;
		return 1;
	}
	m = &is->f->m[is->pos++];
	fill(is->buf, m->key, m->gen, m->size);
	if (key != m->key || size != m->size || memcmp(rec, is->buf, size) != 0)
		is->bad++;
	return --is->left == 0 ? 77 : 0;
}

static void
do_iterate(struct fx *f, uint64_t start, unsigned want)
{
	struct itst is;
	unsigned pos0;
	int error;

	memset(&is, 0, sizeof(is));
	is.f = f;
	is.pos = pos0 = m_lb(f, start);
	is.left = want;
	error = vibefs_bt_iterate(&f->t, start, it_fn, &is);
	CHECK(is.bad == 0);
	if (f->n - pos0 >= want)
		CHECK(error == 77 && is.pos == pos0 + want);
	else
		CHECK(error == 0 && is.pos == f->n);
}

/* Random tests. */

static unsigned
rnd_size(void)
{
	unsigned r = rndn(100);

	if (r < 3)
		return RECMAX;
	if (r < 70)
		return 1 + rndn(64);
	if (r < 90)
		return 65 + rndn(536);
	return 601 + rndn(RECMAX - 600);
}

static uint64_t
rnd_key(unsigned space)
{
	unsigned r = rndn(1000);

	if (r == 0)
		return 0;
	if (r == 1)
		return UINT64_MAX;
	if (r == 2)
		return rnd();
	return (uint64_t)rndn(space) * 1000;
}

static uint64_t
pick_key(struct fx *f, unsigned space)
{
	if (f->n > 0 && rndn(4) != 0)
		return f->m[rndn(f->n)].key;
	return rnd_key(space);
}

/*
 * ops random operations with the given chances of insert, replace and
 * delete in percent (the rest are finds and walks), checked every 37.
 */
static void
random_ops(struct fx *f, unsigned ops, unsigned pins, unsigned prep,
    unsigned pdel, unsigned space)
{
	unsigned i, r;

	for (i = 1; i <= ops; i++) {
		r = rndn(100);
		if (r < pins)
			do_insert(f, rnd_key(space), rnd_size());
		else if (r < pins + prep)
			do_replace(f, pick_key(f, space), rnd_size());
		else if (r < pins + prep + pdel)
			do_delete(f, pick_key(f, space));
		else if (r % 2 == 0)
			do_find(f, rnd_key(space) + rndn(3));
		else
			do_iterate(f, rnd_key(space) + rndn(3), 1 + rndn(40));
		if (i % 37 == 0)
			validate(f);
	}
	validate(f);
}

/* Deletes everything in random order; the tree ends empty. */
static void
drain(struct fx *f)
{
	unsigned i = 0;

	while (f->n > 0) {
		do_delete(f, f->m[rndn(f->n)].key);
		if (++i % 41 == 0)
			validate(f);
	}
	validate(f);
	CHECK(f->st.nused == 0);
	if (f->t.bt_iroot != NULL)
		CHECK(vibefs_le16_get(&f->iroot.ir_level) == 1 &&
		    vibefs_le16_get(&f->iroot.ir_count) == 0);
	else
		CHECK(f->t.bt_root == 0);
}

static void
test_random(const char *name, int iroot, unsigned maxptrs, unsigned maxroot,
    unsigned fail_pct, unsigned mindepth)
{
	struct fx f;

	fx_init(&f, name, 8192, iroot, maxptrs, maxroot);
	f.allow_enospc = fail_pct != 0;
	f.st.fail_pct = fail_pct;
	random_ops(&f, 6000, 70, 10, 10, 3000);		/* grow */
	random_ops(&f, 6000, 30, 25, 30, 3000);		/* churn */
	f.st.fail_pct = 0;
	drain(&f);
	if (f.maxdepth < mindepth)
		fprintf(stderr, "%s: depth %u, wanted %u\n", name, f.maxdepth,
		    mindepth);
	CHECK(f.maxdepth >= mindepth);
	if (fail_pct != 0)
		CHECK(f.enospc > 0);
	fx_free(&f);
}

/* Fixed cases. */

static void
test_basics(int iroot)
{
	struct fx f;
	uint8_t buf[RECMAX + 1];
	uint64_t found;
	unsigned size, lvl;

	fx_init(&f, "basics", 64, iroot, 0, 0);
	memset(buf, 0, sizeof(buf));
	CHECK(vibefs_bt_insert(&f.t, 1, buf, 0) == EINVAL);
	CHECK(vibefs_bt_insert(&f.t, 1, buf, RECMAX + 1) == EINVAL);
	CHECK(vibefs_bt_replace(&f.t, 1, buf, 0) == EINVAL);
	CHECK(vibefs_bt_find(&f.t, 1, 7, &found, buf, &size) == EINVAL);
	f.t.bt_maxptrs = 2;
	CHECK(vibefs_bt_insert(&f.t, 1, buf, 1) == EINVAL);
	if (iroot) {
		/* 19 in the inode must fit in one node when moved down. */
		f.t.bt_maxptrs = 19;
		CHECK(vibefs_bt_insert(&f.t, 1, buf, 1) == EINVAL);
	}
	f.t.bt_maxptrs = 0;
	CHECK(f.st.nused == 0 && f.t.bt_dirty == 0);

	/* Empty tree. */
	CHECK(vibefs_bt_find(&f.t, 1, VIBEFS_BT_FLOOR, &found, buf, &size) ==
	    ENOENT);
	do_delete(&f, 5);
	do_replace(&f, 5, 10);
	do_iterate(&f, 0, 3);

	/* One record, then the largest one in its place. */
	do_insert(&f, 5, 10);
	CHECK(f.t.bt_dirty == 1 && f.st.nused == 1);
	if (iroot)
		CHECK(vibefs_le16_get(&f.iroot.ir_level) == 1 &&
		    vibefs_le16_get(&f.iroot.ir_count) == 1);
	else
		CHECK(f.t.bt_root != 0);
	do_insert(&f, 5, 10);
	do_replace(&f, 5, RECMAX);
	do_find(&f, 5);
	do_find(&f, 4);
	do_find(&f, 6);
	do_insert(&f, 0, RECMAX);
	do_insert(&f, UINT64_MAX, 1);
	do_find(&f, UINT64_MAX - 1);
	do_iterate(&f, 0, 2);
	do_iterate(&f, 0, 10);
	do_iterate(&f, 6, 10);
	validate(&f);
	/* Two of 2000 bytes do not share a leaf with a third record. */
	CHECK(f.st.nused == (iroot ? 2u : 3u));
	if (!iroot)
		CHECK(node_count(&f, f.t.bt_root, &lvl) == 2 && lvl == 1);
	drain(&f);
	fx_free(&f);
}

/*
 * Records of 2000 bytes in ascending keys: two per leaf. The root in the
 * inode holds 19 leaves; the 20th moves it down into a block, and
 * deleting it brings it back.
 */
static void
test_iroot_19_20(void)
{
	struct fx f;
	unsigned i, lvl;

	fx_init(&f, "iroot 19/20", 256, 1, 0, 0);
	for (i = 0; i < 38; i++)
		do_insert(&f, 100 + i, RECMAX);
	validate(&f);
	CHECK(vibefs_le16_get(&f.iroot.ir_level) == 1);
	CHECK(vibefs_le16_get(&f.iroot.ir_count) == 19);
	CHECK(f.st.nused == 19);

	do_insert(&f, 138, RECMAX);
	validate(&f);
	CHECK(vibefs_le16_get(&f.iroot.ir_level) == 2);
	CHECK(vibefs_le16_get(&f.iroot.ir_count) == 1);
	CHECK(node_count(&f, vibefs_le64_get(&f.iroot.ir_ptrs[0].p_child),
	    &lvl) == 20 && lvl == 1);
	CHECK(f.st.nused == 21);

	do_delete(&f, 138);
	validate(&f);
	CHECK(vibefs_le16_get(&f.iroot.ir_level) == 1);
	CHECK(vibefs_le16_get(&f.iroot.ir_count) == 19);
	CHECK(f.st.nused == 19);

	/* Below the smallest key: every key on the way down changes. */
	do_insert(&f, 1, RECMAX);
	do_insert(&f, 2, 1);
	validate(&f);
	CHECK(vibefs_le16_get(&f.iroot.ir_level) == 2);
	drain(&f);
	fx_free(&f);
}

/*
 * The same with full nodes: 252 leaves under a root block, then the
 * 253rd splits the root, leaving 252 pointers on the left.
 */
static void
test_block_252_253(void)
{
	struct fx f;
	unsigned i, lvl, cnt;

	fx_init(&f, "block 252/253", 1024, 0, 0, 0);
	for (i = 0; i < 504; i++)
		do_insert(&f, 1000 + 10 * (uint64_t)i, RECMAX);
	validate(&f);
	cnt = node_count(&f, f.t.bt_root, &lvl);
	CHECK(cnt == 252 && lvl == 1);
	CHECK(f.st.nused == 253);

	do_insert(&f, 1000 + 10 * 504, RECMAX);
	validate(&f);
	cnt = node_count(&f, f.t.bt_root, &lvl);
	CHECK(cnt == 2 && lvl == 2);
	CHECK(f.st.nused == 256);
	/* Appending: the old node stays full, the new one gets one. */
	{
		struct vibefs_bt_node n;

		CHECK(st_read(&f.st, f.t.bt_root, &n) == 0);
		CHECK(node_count(&f, vibefs_le64_get(&n.bt_u.ptrs[0].p_child),
		    &lvl) == 252);
		CHECK(node_count(&f, vibefs_le64_get(&n.bt_u.ptrs[1].p_child),
		    &lvl) == 1);
	}

	/* Inserts in the middle of full leaves split them in halves. */
	for (i = 0; i < 100; i++)
		do_insert(&f, 1005 + 10 * (uint64_t)rndn(505), 1 + rndn(RECMAX));
	validate(&f);
	random_ops(&f, 1500, 20, 20, 50, 6000);
	drain(&f);
	fx_free(&f);
}

/*
 * Height limit: keys in descending order of 2000-byte records with 3
 * pointers per node grow the tree fast. The insert that would need a
 * ninth level fails with ENOSPC and changes nothing.
 */
static void
test_height(int iroot)
{
	struct fx f;
	unsigned i, lvl = 0;

	fx_init(&f, iroot ? "height (inode)" : "height (block)", 8192, iroot,
	    3, 2);
	f.allow_enospc = 1;
	for (i = 0; i < 20000 && f.enospc == 0; i++) {
		do_insert(&f, 1000000 - (uint64_t)i, RECMAX);
		if (i % 97 == 0)
			validate(&f);
	}
	validate(&f);
	CHECK(f.enospc == 1);
	if (iroot)
		lvl = vibefs_le16_get(&f.iroot.ir_level);
	else
		node_count(&f, f.t.bt_root, &lvl);
	CHECK(lvl == VIBEFS_BT_LEVEL_MAX);
	/* Deleting makes room again. */
	random_ops(&f, 400, 10, 10, 60, 1000000);
	drain(&f);
	fx_free(&f);
}

/* Counts the leaves of a subtree and those below a quarter full. */
static void
leaf_stats(struct fx *f, vibefs_baddr_t a, unsigned *leaves, unsigned *under)
{
	struct vibefs_bt_node *n;
	unsigned i, cnt, bytes = 0;

	n = malloc(sizeof(*n));
	if (n == NULL || st_read(&f->st, a, n) != 0) {
		free(n);
		return;
	}
	cnt = vibefs_le16_get(&((const struct vibefs_hdr_btree *)(const void *)
	    n->bt_hdr.h_specific)->hn_nitems);
	if (vibefs_le16_get(&n->bt_hdr.h_level) == 0) {
		for (i = 0; i < cnt; i++)
			bytes += (unsigned)sizeof(struct vibefs_bt_item) +
			    vibefs_le16_get(&n->bt_u.items[i].it_size);
		(*leaves)++;
		if (bytes < VIBEFS_PAYLOAD_SIZE / 4)
			(*under)++;
	} else {
		for (i = 0; i < cnt; i++)
			leaf_stats(f, vibefs_le64_get(&n->bt_u.ptrs[i].p_child),
			    leaves, under);
	}
	free(n);
}

/*
 * Deleting most records in random order: leaves below a quarter are
 * merged with or balanced against a neighbour, so at most two stay
 * that low (the last leaf, started by an append, and one merged with
 * it).
 */
static void
test_rebalance(int iroot)
{
	struct fx f;
	unsigned i, leaves = 0, under = 0, cnt;

	fx_init(&f, iroot ? "rebalance (inode)" : "rebalance (block)", 2048,
	    iroot, 0, 0);
	for (i = 0; i < 3000; i++)
		do_insert(&f, rnd(), 30 + rndn(61));
	validate(&f);
	while (f.n > 300)
		do_delete(&f, f.m[rndn(f.n)].key);
	validate(&f);
	if (iroot) {
		cnt = vibefs_le16_get(&f.iroot.ir_count);
		for (i = 0; i < cnt; i++)
			leaf_stats(&f, vibefs_le64_get(&f.iroot.ir_ptrs[i].p_child),
			    &leaves, &under);
	} else
		leaf_stats(&f, f.t.bt_root, &leaves, &under);
	CHECK(leaves > 1);
	CHECK(under <= 2);
	drain(&f);
	fx_free(&f);
}

static int
move_low(void *arg, vibefs_baddr_t a)
{
	return (unsigned)a < *(const unsigned *)arg;
}

/*
 * Nodes leave the low part of the store, a few at a time and with
 * allocations that fail: the tree is whole after every call.
 */
static void
test_relocate(int iroot, unsigned fail_pct)
{
	struct fx f;
	vibefs_baddr_t old[5];
	unsigned i, nold, limit = 1024, moved = 0, calls = 0;
	int error;

	fx_init(&f, iroot ? "relocate (inode)" : "relocate (block)", 4096,
	    iroot, 8, iroot ? 4 : 0);
	for (i = 0; i < 6000; i++)
		do_insert(&f, rnd(), 30 + rndn(61));
	validate(&f);
	f.st.from = limit;
	f.st.fail_pct = fail_pct;
	do {
		error = vibefs_bt_relocate(&f.t, move_low, &limit, old, 5,
		    &nold);
		CHECK(error == 0 || error == EAGAIN ||
		    (fail_pct != 0 && error == ENOSPC));
		for (i = 0; i < nold; i++)
			st_free(&f.st, old[i]);
		moved += nold;
		if (calls++ % 16 == 0)
			validate(&f);
	} while (error != 0 && calls < 100000);
	CHECK(moved > 15);
	for (i = 1; i < limit; i++)
		CHECK(!f.st.used[i]);
	CHECK(f.st.bad == 0);
	validate(&f);
	f.st.fail_pct = 0;
	drain(&f);
	fx_free(&f);
}

/* Running out of blocks in the middle of an insert changes nothing. */
static void
test_enospc_full(void)
{
	struct fx f;
	unsigned i;

	fx_init(&f, "full store", 40, 1, 8, 4);
	f.allow_enospc = 1;
	for (i = 0; i < 400; i++)
		do_insert(&f, rnd_key(100000), 500 + rndn(RECMAX - 499));
	validate(&f);
	CHECK(f.enospc > 0);
	CHECK(f.n > 0);
	drain(&f);
	fx_free(&f);
}

/*
 * The record buffer of the lookups that know the size of what they look
 * for (vibefs_bt_find_cap, vibefs_bt_lookup_iroot_cap): a record that fits
 * comes whole, one that is longer than the buffer is EBADMSG and nothing
 * is written (not even past the end of the buffer: the canary stays).
 */
static void
test_cap(int iroot)
{
	struct fx f;
	struct vibefs_bt_ctx c;
	uint8_t buf[RECMAX + 16], want[RECMAX];
	uint64_t found;
	unsigned size, sz, cap, k, kk;
	int error;

	fx_init(&f, iroot ? "cap (inode)" : "cap (block)", 512, iroot, 0, 0);
	for (k = 1; k <= 300; k++)
		do_insert(&f, k, (k % 2) != 0 ? 30 : 90);
	/* The largest record there is, last in the tree. */
	do_insert(&f, 1000, RECMAX);
	st_flush(&f.st);
	memset(&c, 0, sizeof(c));
	c.bc_read = st_read;
	c.bc_rctx = &f.st;
	c.bc_seed = f.st.seed;
	c.bc_meta = &f.st.meta;
	c.bc_owner = f.t.bt_owner;
	c.bc_type = f.t.bt_type;
	for (k = 1; k <= 300; k += 7) {
		sz = (k % 2) != 0 ? 30 : 90;
		/* Cap below, at, and above the size; and the loose maximum. */
		for (kk = 0; kk < 4; kk++) {
			cap = kk == 0 ? sz - 1 : kk == 1 ? sz : kk == 2 ?
			    sz + 1 : RECMAX;
			memset(buf, 0xA5, sizeof(buf));
			found = 0xdeadbeef;
			size = 0xdeadbeef;
			error = vibefs_bt_find_cap(&f.t, k, VIBEFS_BT_EXACT,
			    &found, buf, cap, &size);
			if (cap < sz) {
				CHECK(error == EBADMSG);
				/* Nothing touched, buffer or results. */
				CHECK(found == 0xdeadbeef &&
				    size == 0xdeadbeef);
			} else {
				fill(want, k, f.m[k - 1].gen, sz);
				CHECK(error == 0 && found == k && size == sz &&
				    memcmp(buf, want, sz) == 0);
			}
			/* The canary after the cap bytes is never written. */
			for (size = cap; size < sizeof(buf); size++)
				CHECK(buf[size] == 0xA5);
			if (!iroot)
				continue;
			memset(buf, 0xA5, sizeof(buf));
			found = 0xdeadbeef;
			size = 0xdeadbeef;
			error = vibefs_bt_lookup_iroot_cap(&c, f.t.bt_iroot, k,
			    &found, buf, cap, &size);
			if (cap < sz) {
				CHECK(error == EBADMSG);
				CHECK(found == 0xdeadbeef &&
				    size == 0xdeadbeef);
			} else {
				CHECK(error == 0 && found == k && size == sz &&
				    memcmp(buf, want, sz) == 0);
			}
			for (size = cap; size < sizeof(buf); size++)
				CHECK(buf[size] == 0xA5);
		}
	}
	/* The plain calls keep their meaning: the maximum record size. */
	memset(buf, 0, sizeof(buf));
	CHECK(vibefs_bt_find(&f.t, 2, VIBEFS_BT_EXACT, &found, buf, &size) ==
	    0 && size == 90);
	if (iroot)
		CHECK(vibefs_bt_lookup_iroot(&c, f.t.bt_iroot, 2, &found, buf,
		    &size) == 0 && size == 90);
	/* The plain calls take a record of the maximum size whole. */
	CHECK(f.n == 301 && f.m[300].key == 1000 && f.m[300].size == RECMAX);
	fill(want, 1000, f.m[300].gen, RECMAX);
	memset(buf, 0xA5, sizeof(buf));
	size = 0;
	CHECK(vibefs_bt_find(&f.t, 1000, VIBEFS_BT_EXACT, &found, buf,
	    &size) == 0 && found == 1000 && size == RECMAX &&
	    memcmp(buf, want, RECMAX) == 0);
	if (iroot) {
		memset(buf, 0xA5, sizeof(buf));
		size = 0;
		found = 0;
		CHECK(vibefs_bt_lookup_iroot(&c, f.t.bt_iroot, 1000, &found,
		    buf, &size) == 0 && found == 1000 && size == RECMAX &&
		    memcmp(buf, want, RECMAX) == 0);
	}
	drain(&f);
	fx_free(&f);
}

int
main(void)
{
	test_basics(1);
	test_basics(0);
	test_iroot_19_20();
	test_block_252_253();
	test_height(1);
	test_height(0);
	test_enospc_full();
	test_relocate(1, 0);
	test_relocate(0, 0);
	test_relocate(1, 10);
	test_cap(1);
	test_cap(0);
	test_rebalance(1);
	test_rebalance(0);
	test_random("random inode, 8 per node", 1, 8, 4, 0, 3);
	test_random("random block, 8 per node", 0, 8, 0, 0, 3);
	test_random("random block, 4 per node", 0, 4, 0, 0, 4);
	test_random("random inode, full nodes", 1, 0, 0, 0, 2);
	test_random("random inode, failing allocations", 1, 8, 4, 10, 3);
	return TEST_DONE("test_btree");
}
