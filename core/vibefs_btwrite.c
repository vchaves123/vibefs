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
 * Generic B+ tree (A.12), write side: insert, replace, delete, find and
 * iterate. See vibefs_btree.h for the store and the locking rules.
 *
 * Invariants kept here, on top of what vibefs_bt_node_check checks:
 *   - the key of every pointer is the smallest key of its subtree;
 *   - leaves are packed: items from offset 64, records from the end of
 *     the block backwards, no holes;
 *   - no node is empty; an empty tree has no node at all (root in the
 *     inode: level 1, count 0; root in a block: address 0).
 *
 * Splits cut a node in two halves by bytes (leaves) or by pointers
 * (internal nodes), except an insertion past the last key of the tree,
 * which leaves the old node full and starts a new one. After a delete,
 * a node below a quarter of its room is merged with a neighbour if both
 * fit in one node, or else the two share their contents evenly. The
 * root in an inode moves down into a block when it would hold more
 * pointers than fit there, and back up when its single child fits.
 */

#include "vibefs_btree.h"
#include "vibefs_meta.h"
#include "vibefs_os.h"

#define LEAF_SPACE	VIBEFS_PAYLOAD_SIZE		/* 4032 */
#define LEAF_MIN	(LEAF_SPACE / 4)
#define ITEM_SIZE	((unsigned)sizeof(struct vibefs_bt_item))
#define PTR_SIZE	sizeof(struct vibefs_bt_ptr)
#define PATH_LEN	(VIBEFS_BT_LEVEL_MAX + 1)
/* Two leaves full of 1-byte records, and one more. */
#define ENTS_MAX	(2 * (LEAF_SPACE / (ITEM_SIZE + 1)) + 2)
#define PTRS_MAX	(2 * VIBEFS_BT_PTRS_PER_NODE + 1)

#define HN(n)	((struct vibefs_hdr_btree *)(void *)(n)->bt_hdr.h_specific)

/* A leaf record while a leaf is rebuilt. */
struct ent {
	uint64_t	key;
	const uint8_t	*rec;
	unsigned	size;
};

/* The pointers of an internal node or of the root in an inode. */
struct pview {
	struct vibefs_bt_ptr *p;
	vibefs_le16_t	*cnt;
};

/* One insert, replace or delete. */
struct op {
	struct vibefs_bt_tree *t;
	struct vibefs_bt_ctx c;
	unsigned	maxptrs, maxroot, minptrs;
	/* Path from the top node (nb[0]) down to a leaf. */
	unsigned	depth;
	unsigned	ridx;			/* index in the root in the inode */
	struct vibefs_bt_node nb[PATH_LEN];
	vibefs_baddr_t	addr[PATH_LEN];
	unsigned	idx[PATH_LEN];
	int		rightmost[PATH_LEN];
	/* Scratch. */
	struct vibefs_bt_node tmp, tmp2, sib;
	struct ent	ents[ENTS_MAX];
	struct vibefs_bt_ptr pp[PTRS_MAX];
	unsigned	npp;
	/* Blocks taken before the first change. */
	vibefs_baddr_t	pool[PATH_LEN + 1];
	unsigned	npool;
	/* The root as it was, to set bt_dirty. */
	struct vibefs_ino_btroot iroot0;
	vibefs_baddr_t	root0;
};

static unsigned
nitems(struct vibefs_bt_node *n)
{
	return vibefs_le16_get(&HN(n)->hn_nitems);
}

static unsigned
nlevel(const struct vibefs_bt_node *n)
{
	return vibefs_le16_get(&n->bt_hdr.h_level);
}

static vibefs_baddr_t
nself(const struct vibefs_bt_node *n)
{
	return vibefs_le64_get(&n->bt_hdr.h_self);
}

static uint64_t
item_key(const struct vibefs_bt_node *n, unsigned i)
{
	return vibefs_le64_get(&n->bt_u.items[i].it_key);
}

static uint64_t
ptr_key(const struct vibefs_bt_ptr *p)
{
	return vibefs_le64_get(&p->p_key);
}

static vibefs_baddr_t
ptr_child(const struct vibefs_bt_ptr *p)
{
	return vibefs_le64_get(&p->p_child);
}

static void
ptr_set(struct vibefs_bt_ptr *p, uint64_t key, vibefs_baddr_t child)
{
	vibefs_le64_set(&p->p_key, key);
	vibefs_le64_set(&p->p_child, child);
}

/* Smallest key of a node that is not empty. */
static uint64_t
nmin(const struct vibefs_bt_node *n)
{
	return nlevel(n) > 0 ? ptr_key(&n->bt_u.ptrs[0]) : item_key(n, 0);
}

/* Index of the last pointer with key <= key, or 0 if there is none. */
static unsigned
ptr_floor(const struct vibefs_bt_ptr *p, unsigned n, uint64_t key)
{
	unsigned lo = 0, hi = n, mid;

	while (lo < hi) {
		mid = lo + (hi - lo) / 2;
		if (ptr_key(&p[mid]) <= key)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo > 0 ? lo - 1 : 0;
}

/* Index of the first item with key >= key (cnt if there is none). */
static unsigned
item_lb(const struct vibefs_bt_node *n, unsigned cnt, uint64_t key)
{
	unsigned lo = 0, hi = cnt, mid;

	while (lo < hi) {
		mid = lo + (hi - lo) / 2;
		if (item_key(n, mid) < key)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

static struct pview
node_view(struct vibefs_bt_node *n)
{
	struct pview v = { n->bt_u.ptrs, &HN(n)->hn_nitems };

	return v;
}

static struct pview
iroot_view(struct vibefs_ino_btroot *r)
{
	struct pview v = { r->ir_ptrs, &r->ir_count };

	return v;
}

static unsigned
pv_count(const struct pview *v)
{
	return vibefs_le16_get(v->cnt);
}

static void
pv_setkey(struct pview *v, unsigned i, uint64_t key)
{
	vibefs_le64_set(&v->p[i].p_key, key);
}

static void
pv_remove(struct pview *v, unsigned i)
{
	unsigned n = pv_count(v);

	memmove(&v->p[i], &v->p[i + 1], (n - i - 1) * PTR_SIZE);
	memset(&v->p[n - 1], 0, PTR_SIZE);
	vibefs_le16_set(v->cnt, (uint16_t)(n - 1));
}

/*
 * Inserts a pointer at pos if the view has room for it within max.
 * Otherwise leaves the view alone, puts all the pointers in op->pp and
 * returns 1.
 */
static int
pv_insert(struct op *op, struct pview *v, unsigned pos, uint64_t key,
    vibefs_baddr_t child, unsigned max)
{
	unsigned n = pv_count(v);

	if (n + 1 <= max) {
		memmove(&v->p[pos + 1], &v->p[pos], (n - pos) * PTR_SIZE);
		ptr_set(&v->p[pos], key, child);
		vibefs_le16_set(v->cnt, (uint16_t)(n + 1));
		return 0;
	}
	memcpy(op->pp, v->p, pos * PTR_SIZE);
	ptr_set(&op->pp[pos], key, child);
	memcpy(&op->pp[pos + 1], &v->p[pos], (n - pos) * PTR_SIZE);
	op->npp = n + 1;
	return 1;
}

static void
ctx_init(const struct vibefs_bt_tree *t, struct vibefs_bt_ctx *c)
{
	memset(c, 0, sizeof(*c));
	c->bc_meta = t->bt_meta;
	c->bc_owner = t->bt_owner;
	c->bc_type = t->bt_type;
}

/*
 * Reads a node and checks it, except for the checksum: the store may
 * hand back a node written but not sealed yet.
 */
static int
node_read(const struct vibefs_bt_tree *t, const struct vibefs_bt_ctx *c,
    vibefs_baddr_t addr, struct vibefs_bt_node *n, int level)
{
	const char *why;
	int error;

	error = t->bt_store->bs_read(t->bt_store->bs_arg, addr, n);
	if (error == EINVAL)
		return EBADMSG;
	if (error != 0)
		return error;
	if (vibefs_le32_get(&n->bt_hdr.h_magic) != VIBEFS_MAGIC_BTNODE ||
	    nself(n) != addr ||
	    memcmp(&n->bt_hdr.h_fs_id, t->bt_meta, sizeof(vibefs_uuid_t)) != 0)
		return EBADMSG;
	if (vibefs_bt_node_check_fields(n, c, level, &why) != VIBEFS_CHK_OK)
		return EBADMSG;
	return 0;
}

static int
node_write(struct op *op, const struct vibefs_bt_node *n)
{
	const struct vibefs_bt_store *s = op->t->bt_store;

	return s->bs_write(s->bs_arg, nself(n), n);
}

static void
node_init(struct op *op, struct vibefs_bt_node *n, vibefs_baddr_t self,
    uint64_t version, unsigned level)
{
	memset(n, 0, sizeof(*n));
	vibefs_hdr_init(&n->bt_hdr, VIBEFS_MAGIC_BTNODE, self, version,
	    op->t->bt_meta, op->t->bt_owner, op->t->bt_type, (uint16_t)level);
}

/* Sets the pointers of an internal node. */
static void
ptrs_fill(struct vibefs_bt_node *n, const struct vibefs_bt_ptr *p,
    unsigned cnt)
{
	memset(n->bt_u.raw, 0, sizeof(n->bt_u.raw));
	memcpy(n->bt_u.ptrs, p, cnt * PTR_SIZE);
	vibefs_le16_set(&HN(n)->hn_nitems, (uint16_t)cnt);
}

/* Appends the records of a leaf to e[at...]; returns the new count. */
static unsigned
leaf_load(struct vibefs_bt_node *n, struct ent *e, unsigned at)
{
	unsigned i, cnt = nitems(n);

	for (i = 0; i < cnt; i++, at++) {
		e[at].key = item_key(n, i);
		e[at].rec = (const uint8_t *)n +
		    vibefs_le16_get(&n->bt_u.items[i].it_off);
		e[at].size = vibefs_le16_get(&n->bt_u.items[i].it_size);
	}
	return at;
}

static unsigned
ents_bytes(const struct ent *e, unsigned n)
{
	unsigned i, sum = 0;

	for (i = 0; i < n; i++)
		sum += ITEM_SIZE + e[i].size;
	return sum;
}

static unsigned
leaf_bytes(struct vibefs_bt_node *n)
{
	unsigned i, cnt = nitems(n), sum = 0;

	for (i = 0; i < cnt; i++)
		sum += ITEM_SIZE + vibefs_le16_get(&n->bt_u.items[i].it_size);
	return sum;
}

/* Builds a packed leaf; the records must not lie in dst. */
static void
leaf_build(struct op *op, struct vibefs_bt_node *dst, vibefs_baddr_t self,
    uint64_t version, const struct ent *e, unsigned n)
{
	unsigned i, off = VIBEFS_META_SIZE;

	node_init(op, dst, self, version, 0);
	for (i = 0; i < n; i++) {
		off -= e[i].size;
		memcpy((uint8_t *)dst + off, e[i].rec, e[i].size);
		vibefs_le64_set(&dst->bt_u.items[i].it_key, e[i].key);
		vibefs_le16_set(&dst->bt_u.items[i].it_off, (uint16_t)off);
		vibefs_le16_set(&dst->bt_u.items[i].it_size, (uint16_t)e[i].size);
	}
	vibefs_le16_set(&HN(dst)->hn_nitems, (uint16_t)n);
	vibefs_le16_set(&HN(dst)->hn_data_start, (uint16_t)off);
}

/*
 * Where to cut records that do not fit in one leaf: how many go to the
 * left leaf. Both halves fit and are as close in bytes as possible or,
 * when appending, the old records all stay on the left. 0 if there is
 * no such cut, which cannot happen with records of at most
 * VIBEFS_BT_RECORD_MAX bytes and at most two leaves of them.
 */
static unsigned
split_point(const struct ent *e, unsigned n, int append)
{
	unsigned k, left = 0, total, best = 0, d, bestd = ~0u;

	if (append)
		return n - 1;
	total = ents_bytes(e, n);
	for (k = 1; k < n; k++) {
		left += ITEM_SIZE + e[k - 1].size;
		if (left > LEAF_SPACE)
			break;
		if (total - left > LEAF_SPACE)
			continue;
		d = 2 * left > total ? 2 * left - total : total - 2 * left;
		if (d < bestd) {
			best = k;
			bestd = d;
		}
	}
	return best;
}

static int
limits(const struct vibefs_bt_tree *t, unsigned *maxptrs, unsigned *maxroot)
{
	*maxptrs = t->bt_maxptrs != 0 ? t->bt_maxptrs : VIBEFS_BT_PTRS_PER_NODE;
	*maxroot = t->bt_maxroot != 0 ? t->bt_maxroot : VIBEFS_INO_ROOT_PTRS;
	if (*maxptrs < 3 || *maxptrs > VIBEFS_BT_PTRS_PER_NODE)
		return EINVAL;
	/* The root in the inode moves down whole into one node. */
	if (t->bt_iroot != NULL && (*maxroot < 2 ||
	    *maxroot > VIBEFS_INO_ROOT_PTRS || *maxroot >= *maxptrs))
		return EINVAL;
	return 0;
}

static int
op_new(struct vibefs_bt_tree *t, struct op **opp)
{
	struct op *op;
	unsigned maxptrs, maxroot;
	int error;

	error = limits(t, &maxptrs, &maxroot);
	if (error != 0)
		return error;
	op = vibefs_os_alloc(sizeof(*op));
	if (op == NULL)
		return ENOMEM;
	op->t = t;
	ctx_init(t, &op->c);
	op->maxptrs = maxptrs;
	op->maxroot = maxroot;
	op->minptrs = maxptrs / 4 > 2 ? maxptrs / 4 : 2;
	if (t->bt_iroot != NULL)
		op->iroot0 = *t->bt_iroot;
	else
		op->root0 = t->bt_root;
	*opp = op;
	return 0;
}

static int
op_done(struct op *op, int error)
{
	struct vibefs_bt_tree *t = op->t;

	while (op->npool > 0)
		t->bt_store->bs_free(t->bt_store->bs_arg, op->pool[--op->npool]);
	if (t->bt_iroot != NULL) {
		if (memcmp(t->bt_iroot, &op->iroot0, sizeof(op->iroot0)) != 0)
			t->bt_dirty = 1;
	} else if (t->bt_root != op->root0)
		t->bt_dirty = 1;
	vibefs_os_free(op, sizeof(*op));
	return error;
}

static int
pool_take(struct op *op, vibefs_baddr_t *addr)
{
	if (op->npool == 0)
		return EIO;	/* miscounted: a bug */
	*addr = op->pool[--op->npool];
	return 0;
}

/*
 * Reads the path to key: pointers by floor, then in the leaf the first
 * item with key >= key. depth 0: the tree is empty.
 */
static int
descend(struct op *op, uint64_t key)
{
	struct vibefs_bt_tree *t = op->t;
	struct vibefs_ino_btroot *r = t->bt_iroot;
	struct vibefs_bt_node *n;
	const char *why;
	unsigned d, cnt, i, lvl;
	int error, level;

	op->depth = 0;
	if (r != NULL) {
		if (vibefs_bt_iroot_check(r, &why) != VIBEFS_CHK_OK)
			return EBADMSG;
		cnt = vibefs_le16_get(&r->ir_count);
		if (cnt == 0)
			return 0;
		op->ridx = ptr_floor(r->ir_ptrs, cnt, key);
		op->addr[0] = ptr_child(&r->ir_ptrs[op->ridx]);
		op->rightmost[0] = op->ridx == cnt - 1;
		level = vibefs_le16_get(&r->ir_level) - 1;
	} else {
		if (t->bt_root == 0)
			return 0;
		op->addr[0] = t->bt_root;
		op->rightmost[0] = 1;
		level = -1;
	}
	for (d = 0;; d++) {
		n = &op->nb[d];
		error = node_read(t, &op->c, op->addr[d], n, level);
		if (error != 0)
			return error;
		lvl = nlevel(n);
		if (d == 0)
			op->depth = lvl + 1;
		cnt = nitems(n);
		if (lvl == 0) {
			op->idx[d] = item_lb(n, cnt, key);
			return 0;
		}
		i = ptr_floor(n->bt_u.ptrs, cnt, key);
		op->idx[d] = i;
		op->addr[d + 1] = ptr_child(&n->bt_u.ptrs[i]);
		op->rightmost[d + 1] = op->rightmost[d] && i == cnt - 1;
		level = (int)lvl - 1;
	}
}

/* First record of an empty tree. */
static int
put_empty(struct op *op, uint64_t key, const void *rec, unsigned size)
{
	const struct vibefs_bt_store *s = op->t->bt_store;
	struct vibefs_ino_btroot *r = op->t->bt_iroot;
	struct ent e = { key, rec, size };
	vibefs_baddr_t addr;
	int error;

	error = s->bs_alloc(s->bs_arg, 0, &addr);
	if (error != 0)
		return error;
	leaf_build(op, &op->tmp, addr, 0, &e, 1);
	error = node_write(op, &op->tmp);
	if (error != 0) {
		s->bs_free(s->bs_arg, addr);
		return error;
	}
	if (r != NULL) {
		memset(r, 0, sizeof(*r));
		vibefs_le16_set(&r->ir_level, 1);
		vibefs_le16_set(&r->ir_count, 1);
		ptr_set(&r->ir_ptrs[0], key, addr);
	} else
		op->t->bt_root = addr;
	return 0;
}

/*
 * Splits an internal node whose pointers, one too many, are in op->pp:
 * the first cut stay, the rest go to a new node.
 */
static int
int_split(struct op *op, struct vibefs_bt_node *n, unsigned cut,
    uint64_t *skey, vibefs_baddr_t *saddr)
{
	int error;

	error = pool_take(op, saddr);
	if (error != 0)
		return error;
	node_init(op, &op->tmp, *saddr, 0, nlevel(n));
	ptrs_fill(&op->tmp, &op->pp[cut], op->npp - cut);
	ptrs_fill(n, op->pp, cut);
	*skey = ptr_key(&op->pp[cut]);
	return node_write(op, &op->tmp);
}

static int
put(struct vibefs_bt_tree *t, uint64_t key, const void *rec, unsigned size,
    int replace)
{
	const struct vibefs_bt_store *s = t->bt_store;
	struct vibefs_ino_btroot *r = t->bt_iroot;
	struct vibefs_bt_node *leaf, *p;
	struct op *op;
	struct pview v;
	struct ent *e;
	vibefs_baddr_t saddr = 0, old;
	uint64_t cmin, skey = 0;
	unsigned L, n, ne, pos, need, d, i, k, newlevel, cut;
	int error, exists, split, append;

	if (size == 0 || size > VIBEFS_BT_RECORD_MAX)
		return EINVAL;
	error = op_new(t, &op);
	if (error != 0)
		return error;
	e = op->ents;
	error = descend(op, key);
	if (error != 0)
		goto out;
	if (op->depth == 0) {
		error = replace ? ENOENT : put_empty(op, key, rec, size);
		goto out;
	}

	L = op->depth - 1;
	leaf = &op->nb[L];
	n = nitems(leaf);
	pos = op->idx[L];
	exists = pos < n && item_key(leaf, pos) == key;
	if (exists != replace) {
		error = replace ? ENOENT : EEXIST;
		goto out;
	}
	ne = leaf_load(leaf, e, 0);
	if (!replace) {
		memmove(&e[pos + 1], &e[pos], (ne - pos) * sizeof(*e));
		ne++;
	}
	e[pos].key = key;
	e[pos].rec = rec;
	e[pos].size = size;
	split = ents_bytes(e, ne) > LEAF_SPACE;

	/* The blocks this needs, all taken before anything changes. */
	need = 0;
	if (split) {
		need = 1;
		for (d = L; d > 0 && nitems(&op->nb[d - 1]) >= op->maxptrs; d--)
			need++;
		if (d == 0) {
			/* The top node splits too. */
			newlevel = 0;
			if (r == NULL)
				newlevel = op->depth;
			else if (vibefs_le16_get(&r->ir_count) >= op->maxroot)
				newlevel = vibefs_le16_get(&r->ir_level) + 1u;
			if (newlevel > VIBEFS_BT_LEVEL_MAX) {
				error = ENOSPC;
				goto out;
			}
			if (newlevel > 0)
				need++;
		}
	}
	for (op->npool = 0; op->npool < need; op->npool++) {
		error = s->bs_alloc(s->bs_arg, op->addr[L],
		    &op->pool[op->npool]);
		if (error != 0)
			goto out;
	}

	/* The leaf. */
	if (!split) {
		leaf_build(op, &op->tmp, op->addr[L],
		    vibefs_le64_get(&leaf->bt_hdr.h_version), e, ne);
		error = node_write(op, &op->tmp);
	} else {
		append = !replace && pos == n && op->rightmost[L];
		k = split_point(e, ne, append);
		if (k == 0) {
			error = EIO;
			goto out;
		}
		error = pool_take(op, &saddr);
		if (error != 0)
			goto out;
		leaf_build(op, &op->tmp, op->addr[L],
		    vibefs_le64_get(&leaf->bt_hdr.h_version), e, k);
		leaf_build(op, &op->tmp2, saddr, 0, e + k, ne - k);
		skey = e[k].key;
		error = node_write(op, &op->tmp);
		if (error == 0)
			error = node_write(op, &op->tmp2);
	}
	if (error != 0)
		goto out;
	cmin = e[0].key;

	/* Up through the internal nodes: new smallest key, new pointer. */
	for (d = L; d-- > 0;) {
		p = &op->nb[d];
		v = node_view(p);
		i = op->idx[d];
		if (!split && ptr_key(&v.p[i]) == cmin)
			goto out;
		pv_setkey(&v, i, cmin);
		if (split) {
			split = pv_insert(op, &v, i + 1, skey, saddr,
			    op->maxptrs);
			if (split) {
				cut = i + 2 == op->npp && op->rightmost[d] ?
				    op->npp - 1 : op->npp / 2;
				error = int_split(op, p, cut, &skey, &saddr);
				if (error != 0)
					goto out;
			}
		}
		error = node_write(op, p);
		if (error != 0)
			goto out;
		cmin = nmin(p);
	}

	/* The root. */
	if (r != NULL) {
		v = iroot_view(r);
		i = op->ridx;
		pv_setkey(&v, i, cmin);
		if (split && pv_insert(op, &v, i + 1, skey, saddr, op->maxroot)) {
			/* Move the pointers down into a block. */
			error = pool_take(op, &saddr);
			if (error != 0)
				goto out;
			node_init(op, &op->tmp, saddr, 0,
			    vibefs_le16_get(&r->ir_level));
			ptrs_fill(&op->tmp, op->pp, op->npp);
			error = node_write(op, &op->tmp);
			if (error != 0)
				goto out;
			memset(r->ir_ptrs, 0, sizeof(r->ir_ptrs));
			ptr_set(&r->ir_ptrs[0], ptr_key(&op->pp[0]), saddr);
			vibefs_le16_set(&r->ir_count, 1);
			vibefs_le16_set(&r->ir_level,
			    (uint16_t)(vibefs_le16_get(&r->ir_level) + 1));
		}
	} else if (split) {
		/* A new root above the old one. */
		old = op->addr[0];
		error = pool_take(op, &op->addr[0]);
		if (error != 0)
			goto out;
		node_init(op, &op->tmp, op->addr[0], 0, op->depth);
		ptr_set(&op->tmp.bt_u.ptrs[0], cmin, old);
		ptr_set(&op->tmp.bt_u.ptrs[1], skey, saddr);
		vibefs_le16_set(&HN(&op->tmp)->hn_nitems, 2);
		error = node_write(op, &op->tmp);
		if (error != 0)
			goto out;
		t->bt_root = op->addr[0];
	}
out:
	return op_done(op, error);
}

int
vibefs_bt_insert(struct vibefs_bt_tree *t, uint64_t key, const void *rec,
    unsigned size)
{
	return put(t, key, rec, size, 0);
}

int
vibefs_bt_replace(struct vibefs_bt_tree *t, uint64_t key, const void *rec,
    unsigned size)
{
	return put(t, key, rec, size, 1);
}

/*
 * After a change to the child nb[c], pointer i of v: drops it if it is
 * empty, merges it with or balances it against a neighbour if it is
 * below a quarter, writes what changed and fixes the keys in v. *changed
 * says whether v changed.
 */
static int
fix_child(struct op *op, struct pview *v, unsigned i, unsigned c,
    int *changed)
{
	const struct vibefs_bt_store *s = op->t->bt_store;
	struct vibefs_bt_node *ch = &op->nb[c], *left, *right;
	struct ent *e = op->ents;
	unsigned cnt = nitems(ch), level = nlevel(ch), j, li, ne, nl, nr, k;
	int error, under;

	*changed = 1;
	if (cnt == 0) {
		s->bs_free(s->bs_arg, op->addr[c]);
		pv_remove(v, i);
		return 0;
	}
	under = level == 0 ? leaf_bytes(ch) < LEAF_MIN : cnt < op->minptrs;
	if (!under || pv_count(v) < 2) {
		error = node_write(op, ch);
		if (error != 0)
			return error;
		if (ptr_key(&v->p[i]) == nmin(ch))
			*changed = 0;
		pv_setkey(v, i, nmin(ch));
		return 0;
	}

	j = i > 0 ? i - 1 : i + 1;
	error = node_read(op->t, &op->c, ptr_child(&v->p[j]), &op->sib,
	    (int)level);
	if (error != 0)
		return error;
	left = j < i ? &op->sib : ch;
	right = j < i ? ch : &op->sib;
	li = j < i ? j : i;

	if (level == 0) {
		ne = leaf_load(left, e, 0);
		ne = leaf_load(right, e, ne);
		if (ents_bytes(e, ne) <= LEAF_SPACE) {
			leaf_build(op, &op->tmp, nself(left),
			    vibefs_le64_get(&left->bt_hdr.h_version), e, ne);
			error = node_write(op, &op->tmp);
			if (error != 0)
				return error;
			s->bs_free(s->bs_arg, nself(right));
			pv_remove(v, li + 1);
			pv_setkey(v, li, e[0].key);
			return 0;
		}
		k = split_point(e, ne, 0);
		if (k == 0)
			return EIO;
		leaf_build(op, &op->tmp, nself(left),
		    vibefs_le64_get(&left->bt_hdr.h_version), e, k);
		leaf_build(op, &op->tmp2, nself(right),
		    vibefs_le64_get(&right->bt_hdr.h_version), e + k, ne - k);
		error = node_write(op, &op->tmp);
		if (error == 0)
			error = node_write(op, &op->tmp2);
		pv_setkey(v, li, e[0].key);
		pv_setkey(v, li + 1, e[k].key);
		return error;
	}

	nl = nitems(left);
	nr = nitems(right);
	memcpy(op->pp, left->bt_u.ptrs, nl * PTR_SIZE);
	memcpy(&op->pp[nl], right->bt_u.ptrs, nr * PTR_SIZE);
	if (nl + nr <= op->maxptrs) {
		ptrs_fill(left, op->pp, nl + nr);
		error = node_write(op, left);
		if (error != 0)
			return error;
		s->bs_free(s->bs_arg, nself(right));
		pv_remove(v, li + 1);
		pv_setkey(v, li, nmin(left));
		return 0;
	}
	k = (nl + nr) / 2;
	ptrs_fill(left, op->pp, k);
	ptrs_fill(right, &op->pp[k], nl + nr - k);
	error = node_write(op, left);
	if (error == 0)
		error = node_write(op, right);
	pv_setkey(v, li, nmin(left));
	pv_setkey(v, li + 1, nmin(right));
	return error;
}

/* Root in a block, nb[0], changed by a delete and not written yet. */
static int
root_fix(struct op *op)
{
	const struct vibefs_bt_store *s = op->t->bt_store;
	struct vibefs_bt_node *n = &op->nb[0];
	vibefs_baddr_t addr;
	unsigned lvl;
	int error;

	if (nitems(n) == 0) {
		s->bs_free(s->bs_arg, op->addr[0]);
		op->t->bt_root = 0;
		return 0;
	}
	if (nlevel(n) == 0 || nitems(n) > 1)
		return node_write(op, n);
	/* A single child, already written, becomes the root. */
	do {
		lvl = nlevel(n);
		addr = ptr_child(&n->bt_u.ptrs[0]);
		s->bs_free(s->bs_arg, nself(n));
		op->t->bt_root = addr;
		error = node_read(op->t, &op->c, addr, n, (int)lvl - 1);
		if (error != 0)
			return error;
	} while (nlevel(n) > 0 && nitems(n) == 1);
	return 0;
}

/* Root in the inode: back up from its single child when that fits. */
static int
iroot_fix(struct op *op)
{
	const struct vibefs_bt_store *s = op->t->bt_store;
	struct vibefs_ino_btroot *r = op->t->bt_iroot;
	struct vibefs_bt_node *n = &op->tmp;
	vibefs_baddr_t addr;
	unsigned lvl, cnt;
	int error;

	if (vibefs_le16_get(&r->ir_count) == 0) {
		vibefs_le16_set(&r->ir_level, 1);
		return 0;
	}
	while ((lvl = vibefs_le16_get(&r->ir_level)) > 1 &&
	    vibefs_le16_get(&r->ir_count) == 1) {
		addr = ptr_child(&r->ir_ptrs[0]);
		error = node_read(op->t, &op->c, addr, n, (int)lvl - 1);
		if (error != 0)
			return error;
		cnt = nitems(n);
		if (cnt > op->maxroot)
			break;
		memset(r->ir_ptrs, 0, sizeof(r->ir_ptrs));
		memcpy(r->ir_ptrs, n->bt_u.ptrs, cnt * PTR_SIZE);
		vibefs_le16_set(&r->ir_count, (uint16_t)cnt);
		vibefs_le16_set(&r->ir_level, (uint16_t)(lvl - 1));
		s->bs_free(s->bs_arg, addr);
	}
	return 0;
}

int
vibefs_bt_delete(struct vibefs_bt_tree *t, uint64_t key)
{
	struct vibefs_bt_node *leaf;
	struct op *op;
	struct pview v;
	unsigned L, ne, pos, d;
	int error, changed;

	error = op_new(t, &op);
	if (error != 0)
		return error;
	error = descend(op, key);
	if (error != 0)
		goto out;
	if (op->depth == 0) {
		error = ENOENT;
		goto out;
	}
	L = op->depth - 1;
	leaf = &op->nb[L];
	pos = op->idx[L];
	if (pos >= nitems(leaf) || item_key(leaf, pos) != key) {
		error = ENOENT;
		goto out;
	}
	ne = leaf_load(leaf, op->ents, 0);
	memmove(&op->ents[pos], &op->ents[pos + 1],
	    (ne - pos - 1) * sizeof(op->ents[0]));
	leaf_build(op, &op->tmp, op->addr[L],
	    vibefs_le64_get(&leaf->bt_hdr.h_version), op->ents, ne - 1);
	memcpy(leaf, &op->tmp, sizeof(*leaf));

	/* Up through the internal nodes while something changes. */
	changed = 1;
	for (d = L; changed && d-- > 0;) {
		v = node_view(&op->nb[d]);
		error = fix_child(op, &v, op->idx[d], d + 1, &changed);
		if (error != 0)
			goto out;
	}
	if (!changed)
		goto out;
	if (t->bt_iroot != NULL) {
		v = iroot_view(t->bt_iroot);
		error = fix_child(op, &v, op->ridx, 0, &changed);
		if (error == 0)
			error = iroot_fix(op);
	} else
		error = root_fix(op);
out:
	return op_done(op, error);
}

int
vibefs_bt_find_cap(struct vibefs_bt_tree *t, uint64_t key, int how,
    uint64_t *found, void *rec, unsigned cap, unsigned *size)
{
	struct vibefs_ino_btroot *r = t->bt_iroot;
	struct vibefs_bt_ctx c;
	struct vibefs_bt_node *n;
	const char *why;
	vibefs_baddr_t addr;
	unsigned cnt, lvl, pos, sz;
	int error, level;

	if (how != VIBEFS_BT_EXACT && how != VIBEFS_BT_FLOOR)
		return EINVAL;
	ctx_init(t, &c);
	if (r != NULL) {
		if (vibefs_bt_iroot_check(r, &why) != VIBEFS_CHK_OK)
			return EBADMSG;
		cnt = vibefs_le16_get(&r->ir_count);
		if (cnt == 0 || key < ptr_key(&r->ir_ptrs[0]))
			return ENOENT;
		addr = ptr_child(&r->ir_ptrs[ptr_floor(r->ir_ptrs, cnt, key)]);
		level = vibefs_le16_get(&r->ir_level) - 1;
	} else {
		if (t->bt_root == 0)
			return ENOENT;
		addr = t->bt_root;
		level = -1;
	}
	n = vibefs_os_alloc(sizeof(*n));
	if (n == NULL)
		return ENOMEM;
	for (;;) {
		error = node_read(t, &c, addr, n, level);
		if (error != 0)
			break;
		lvl = nlevel(n);
		cnt = nitems(n);
		if (lvl > 0) {
			if (key < ptr_key(&n->bt_u.ptrs[0])) {
				error = ENOENT;
				break;
			}
			addr = ptr_child(&n->bt_u.ptrs[ptr_floor(n->bt_u.ptrs,
			    cnt, key)]);
			level = (int)lvl - 1;
			continue;
		}
		pos = item_lb(n, cnt, key);
		if (pos == cnt || item_key(n, pos) != key) {
			if (how == VIBEFS_BT_EXACT || pos == 0) {
				error = ENOENT;
				break;
			}
			pos--;
		}
		sz = vibefs_le16_get(&n->bt_u.items[pos].it_size);
		if (sz > cap) {
			error = EBADMSG;
			break;
		}
		*found = item_key(n, pos);
		*size = sz;
		memcpy(rec, (const uint8_t *)n +
		    vibefs_le16_get(&n->bt_u.items[pos].it_off), sz);
		break;
	}
	vibefs_os_free(n, sizeof(*n));
	return error;
}

int
vibefs_bt_find(struct vibefs_bt_tree *t, uint64_t key, int how,
    uint64_t *found, void *rec, unsigned *size)
{
	return vibefs_bt_find_cap(t, key, how, found, rec,
	    VIBEFS_BT_RECORD_MAX, size);
}

struct iter {
	struct vibefs_bt_tree *t;
	struct vibefs_bt_ctx c;
	uint64_t	start;
	uint64_t	last;		/* key given last to fn */
	int		given;
	vibefs_bt_iter_t fn;
	void		*arg;
	struct vibefs_bt_node nb[PATH_LEN];
};

static int
iter_node(struct iter *it, vibefs_baddr_t addr, int level, unsigned d)
{
	struct vibefs_bt_node *n = &it->nb[d];
	unsigned i, cnt, lvl;
	int error;

	error = node_read(it->t, &it->c, addr, n, level);
	if (error != 0)
		return error;
	lvl = nlevel(n);
	cnt = nitems(n);
	if (lvl == 0) {
		/*
		 * A damaged tree can name a node many times: only the root
		 * may be an empty leaf, and keys only go up, so the walk is
		 * no longer than the tree.
		 */
		if (cnt == 0 && (d != 0 || level >= 0))
			return EBADMSG;
		for (i = item_lb(n, cnt, it->start); i < cnt; i++) {
			if (it->given && item_key(n, i) <= it->last)
				return EBADMSG;
			it->given = 1;
			it->last = item_key(n, i);
			error = it->fn(it->arg, item_key(n, i),
			    (const uint8_t *)n +
			    vibefs_le16_get(&n->bt_u.items[i].it_off),
			    vibefs_le16_get(&n->bt_u.items[i].it_size));
			if (error != 0)
				return error;
		}
		return 0;
	}
	for (i = ptr_floor(n->bt_u.ptrs, cnt, it->start); i < cnt; i++) {
		error = iter_node(it, ptr_child(&n->bt_u.ptrs[i]), (int)lvl - 1,
		    d + 1);
		if (error != 0)
			return error;
	}
	return 0;
}

int
vibefs_bt_iterate(struct vibefs_bt_tree *t, uint64_t start,
    vibefs_bt_iter_t fn, void *arg)
{
	struct vibefs_ino_btroot *r = t->bt_iroot;
	struct iter *it;
	const char *why;
	unsigned i, cnt, lvl;
	int error = 0;

	if (r != NULL && vibefs_bt_iroot_check(r, &why) != VIBEFS_CHK_OK)
		return EBADMSG;
	it = vibefs_os_alloc(sizeof(*it));
	if (it == NULL)
		return ENOMEM;
	it->t = t;
	ctx_init(t, &it->c);
	it->start = start;
	it->given = 0;
	it->fn = fn;
	it->arg = arg;
	if (r != NULL) {
		cnt = vibefs_le16_get(&r->ir_count);
		lvl = vibefs_le16_get(&r->ir_level);
		for (i = cnt > 0 ? ptr_floor(r->ir_ptrs, cnt, start) : 0;
		    i < cnt && error == 0; i++)
			error = iter_node(it, ptr_child(&r->ir_ptrs[i]),
			    (int)lvl - 1, 0);
	} else if (t->bt_root != 0)
		error = iter_node(it, t->bt_root, -1, 0);
	vibefs_os_free(it, sizeof(*it));
	return error;
}

/* One relocation: a node buffer for each level. */
struct reloc {
	struct vibefs_bt_tree *t;
	struct vibefs_bt_ctx c;
	vibefs_bt_move_t move;
	void		*arg;
	vibefs_baddr_t	*old, hint;
	unsigned	max, nold;
	int		lost;	/* a parent could not be rewritten */
	struct vibefs_bt_node nb[PATH_LEN];
};

/*
 * The subtree at *addr, whose root is at level (-1: any). Children first:
 * a node is written once, with the new addresses of its children, where
 * it ends up. *addr gets that place, also when an error is returned.
 */
static int
reloc_node(struct reloc *r, vibefs_baddr_t *addr, int level, unsigned d)
{
	const struct vibefs_bt_store *s = r->t->bt_store;
	struct vibefs_bt_node *n = &r->nb[d];
	vibefs_baddr_t child, was, to;
	unsigned i, cnt, lvl;
	int error = 0, changed = 0, mine = r->move(r->arg, *addr);

	/* A leaf that stays is not even read. */
	if (level == 0 && !mine)
		return 0;
	error = node_read(r->t, &r->c, *addr, n, level);
	if (error != 0)
		return error;
	lvl = nlevel(n);
	cnt = lvl > 0 ? nitems(n) : 0;
	for (i = 0; i < cnt && error == 0; i++) {
		child = was = ptr_child(&n->bt_u.ptrs[i]);
		error = reloc_node(r, &child, (int)lvl - 1, d + 1);
		if (child != was) {
			vibefs_le64_set(&n->bt_u.ptrs[i].p_child, child);
			changed = 1;
		}
	}
	if (error == 0 && mine) {
		/* A damaged tree may name one node twice. */
		for (i = 0; i < r->nold; i++)
			if (r->old[i] == *addr)
				error = EBADMSG;
		if (error == 0 && r->nold == r->max)
			error = EAGAIN;
		if (error == 0)
			error = s->bs_alloc(s->bs_arg,
			    r->hint != 0 ? r->hint : *addr, &to);
		if (error == 0) {
			vibefs_le64_set(&n->bt_hdr.h_self, to);
			vibefs_le64_set(&n->bt_hdr.h_version, 0);
			error = s->bs_write(s->bs_arg, to, n);
			if (error == 0) {
				r->old[r->nold++] = *addr;
				r->hint = *addr = to;
				return 0;
			}
			s->bs_free(s->bs_arg, to);
			vibefs_le64_set(&n->bt_hdr.h_self, *addr);
		}
	}
	if (changed) {
		int e = s->bs_write(s->bs_arg, *addr, n);

		/* It may still name what was moved: free nothing. */
		if (e != 0)
			r->lost = 1;
		if (error == 0 || error == EAGAIN)
			error = e != 0 ? e : error;
	}
	return error;
}

int
vibefs_bt_relocate(struct vibefs_bt_tree *t, vibefs_bt_move_t move, void *arg,
    vibefs_baddr_t *old, unsigned max, unsigned *nold)
{
	struct vibefs_ino_btroot *ir = t->bt_iroot;
	vibefs_baddr_t child, was;
	struct reloc *r;
	const char *why;
	unsigned i, cnt, lvl;
	int error = 0;

	*nold = 0;
	if (ir != NULL && vibefs_bt_iroot_check(ir, &why) != VIBEFS_CHK_OK)
		return EBADMSG;
	r = vibefs_os_alloc(sizeof(*r));
	if (r == NULL)
		return ENOMEM;
	r->t = t;
	ctx_init(t, &r->c);
	r->move = move;
	r->arg = arg;
	r->old = old;
	r->max = max;
	if (ir != NULL) {
		cnt = vibefs_le16_get(&ir->ir_count);
		lvl = vibefs_le16_get(&ir->ir_level);
		for (i = 0; i < cnt && error == 0; i++) {
			child = was = ptr_child(&ir->ir_ptrs[i]);
			error = reloc_node(r, &child, (int)lvl - 1, 0);
			if (child != was) {
				vibefs_le64_set(&ir->ir_ptrs[i].p_child, child);
				t->bt_dirty = 1;
			}
		}
	} else if (t->bt_root != 0) {
		child = t->bt_root;
		error = reloc_node(r, &child, -1, 0);
		if (child != t->bt_root) {
			t->bt_root = child;
			t->bt_dirty = 1;
		}
	}
	*nold = r->lost ? 0 : r->nold;
	vibefs_os_free(r, sizeof(*r));
	return error;
}
