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
 * Directories: entries inline in the inode or in a B+ tree, lookup,
 * creation, removal, rename and readdir. See vibefs_dir.h for the
 * rules, the lock (ix_nslock) and the order of the steps.
 *
 * Layout of the code: the entry store (inline area and tree, behind
 * d_scan, d_add, d_del and d_repl, which work on one directory inode
 * with ic_lock held), then dir_change, which makes one change to one
 * directory and stores its inode, then the operations, which combine
 * changes to directories with changes to the inodes of the files.
 */

#include "vibefs_btree.h"
#include "vibefs_dir.h"
#include "vibefs_inode_priv.h"
#include "vibefs_meta.h"

#define INL_CAP		sizeof(((struct vibefs_ino_dir *)0)->id_data)
#define INL_HDR		sizeof(struct vibefs_dirent_inline)
#define REC_HDR		sizeof(struct vibefs_dirent)
#define REC_MAX		(REC_HDR + VIBEFS_NAME_MAX)
#define SEQ_MAX		0xffffu
/* A tree with all its entries within this many inline bytes goes back. */
#define TREE_BACK_MAX	160
/* Tree nodes remembered to give back after a failed conversion. */
#define NEW_MAX		4
/* Entries read from a directory per lock round by vibefs_dir_read. */
#define RD_BATCH	32
#define COOKIE_DOT	1
#define COOKIE_DOTDOT	2
/* Longest chain of parents followed (a loop would be damage). */
#define PARENT_MAX	65536

/* An entry found. */
struct dent {
	uint64_t	key;
	vibefs_ino_t	ino;
	unsigned	type;
};

/* An inline entry, parsed; name points into the inode. */
struct ient {
	uint64_t	key;
	vibefs_ino_t	ino;
	unsigned	type;
	unsigned	namelen;
	const uint8_t	*name;
	unsigned	size;		/* bytes it takes in the inode */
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
		vibefs_os_log(VIBEFS_LOG_ERR, "directory %#llx: block count "
		    "%llu below %llu", (unsigned long long)ic->ic_num,
		    (unsigned long long)b, (unsigned long long)n);
		n = b;
	}
	vibefs_le64_set(&ic->ic_di.i_blocks, b - n);
}

/*
 * Inline entries.
 */

/* The inline entry at pos, which must be inside the used bytes. */
static int
inl_entry(const struct vibefs_ino_dir *id, unsigned pos, unsigned used,
    struct ient *e)
{
	struct vibefs_dirent_inline di;

	if (pos > used || used - pos < INL_HDR)
		return EBADMSG;
	memcpy(&di, id->id_data + pos, INL_HDR);
	e->namelen = di.di_ent.de_namelen;
	if (e->namelen == 0 || used - pos - INL_HDR < e->namelen)
		return EBADMSG;
	e->key = vibefs_le64_get(&di.di_key);
	e->ino = vibefs_le64_get(&di.di_ent.de_ino);
	e->type = di.di_ent.de_type;
	e->name = id->id_data + pos + INL_HDR;
	if (!vibefs_name_ok(e->name, e->namelen))
		return EBADMSG;
	e->size = (unsigned)INL_HDR + e->namelen;
	return 0;
}

typedef int (*ient_fn)(void *arg, const struct ient *e);

/*
 * Calls fn for each inline entry, in order, until it returns nonzero
 * (returned) or they end (0). EBADMSG if the area is damaged.
 */
static int
inl_each(const struct vibefs_inode *di, ient_fn fn, void *arg)
{
	const struct vibefs_ino_dir *id = &di->i_u.dir;
	struct ient e;
	unsigned count = vibefs_le16_get(&id->id_count);
	unsigned used = vibefs_le16_get(&id->id_used), pos = 0, i;
	uint64_t prev = 0;
	int error;

	if (used > INL_CAP)
		return EBADMSG;
	for (i = 0; i < count; i++) {
		error = inl_entry(id, pos, used, &e);
		if (error != 0)
			return error;
		/* A listing that resumes by key would go round. */
		if (e.key < VIBEFS_DIRKEY_MIN || e.key > (uint64_t)INT64_MAX ||
		    (i > 0 && e.key <= prev))
			return EBADMSG;
		prev = e.key;
		error = fn(arg, &e);
		if (error != 0)
			return error;
		pos += e.size;
	}
	return pos == used ? 0 : EBADMSG;
}

/*
 * Where the entry with this key is, or would go: *posp is its offset in
 * the area, *sizep its size, *exactp tells if it is there.
 */
static int
inl_locate(const struct vibefs_inode *di, uint64_t key, unsigned *posp,
    unsigned *sizep, int *exactp)
{
	const struct vibefs_ino_dir *id = &di->i_u.dir;
	struct ient e;
	unsigned count = vibefs_le16_get(&id->id_count);
	unsigned used = vibefs_le16_get(&id->id_used), pos = 0, i;
	int error;

	if (used > INL_CAP)
		return EBADMSG;
	for (i = 0; i < count; i++) {
		error = inl_entry(id, pos, used, &e);
		if (error != 0)
			return error;
		if (e.key >= key) {
			*posp = pos;
			*sizep = e.size;
			*exactp = e.key == key;
			return 0;
		}
		pos += e.size;
	}
	if (pos != used)
		return EBADMSG;
	*posp = pos;
	*sizep = 0;
	*exactp = 0;
	return 0;
}

/* A record (dirent and name) as an inline entry at pos. Room checked. */
static void
inl_put(struct vibefs_ic *ic, unsigned pos, uint64_t key, const uint8_t *rec,
    unsigned rsize)
{
	struct vibefs_ino_dir *id = &ic->ic_di.i_u.dir;
	unsigned used = vibefs_le16_get(&id->id_used);
	unsigned count = vibefs_le16_get(&id->id_count);
	vibefs_le64_t k;

	memmove(id->id_data + pos + 8 + rsize, id->id_data + pos, used - pos);
	vibefs_le64_set(&k, key);
	memcpy(id->id_data + pos, &k, sizeof(k));
	memcpy(id->id_data + pos + 8, rec, rsize);
	vibefs_le16_set(&id->id_count, (uint16_t)(count + 1));
	vibefs_le16_set(&id->id_used, (uint16_t)(used + 8 + rsize));
}

static void
inl_remove(struct vibefs_ic *ic, unsigned pos, unsigned size)
{
	struct vibefs_ino_dir *id = &ic->ic_di.i_u.dir;
	unsigned used = vibefs_le16_get(&id->id_used);
	unsigned count = vibefs_le16_get(&id->id_count);

	memmove(id->id_data + pos, id->id_data + pos + size,
	    used - pos - size);
	memset(id->id_data + used - size, 0, size);
	vibefs_le16_set(&id->id_count, (uint16_t)(count - 1));
	vibefs_le16_set(&id->id_used, (uint16_t)(used - size));
}

/*
 * One change to a directory inode, with ic_lock held: its tree is
 * changed through a store that holds the nodes it frees until the inode
 * is stored (d_end), as the file layer does.
 */
struct dop {
	struct vibefs_ic *d_ic;
	struct vibefs_ictx *d_ix;
	struct vibefs_cache_store d_st;
	struct vibefs_bt_tree d_t;
	int		d_releasing;
	vibefs_baddr_t	d_new[NEW_MAX];
	unsigned	d_nnew;
};

static int
d_alloc(void *arg, vibefs_baddr_t hint, vibefs_baddr_t *addr)
{
	struct dop *d = arg;
	int error;

	error = vibefs_alloc_bt_alloc(d->d_ix->ix_alloc, hint, addr);
	if (error == 0) {
		blocks_add(d->d_ic, 1);
		if (d->d_nnew < NEW_MAX)
			d->d_new[d->d_nnew++] = *addr;
	}
	return error;
}

static void
d_free(void *arg, vibefs_baddr_t addr)
{
	struct dop *d = arg;

	if (!d->d_releasing)
		blocks_sub(d->d_ic, 1);
	vibefs_alloc_bt_free(d->d_ix->ix_alloc, addr);
}

static void
d_open(struct dop *d, struct vibefs_ic *ic)
{
	struct vibefs_ictx *ix = ic->ic_ix;

	memset(d, 0, sizeof(*d));
	d->d_ic = ic;
	d->d_ix = ix;
	vibefs_cache_store_init(&d->d_st, ix->ix_cache, d_alloc, d_free, d);
	d->d_st.cs_defer = 1;
	d->d_t.bt_store = &d->d_st.cs_store;
	d->d_t.bt_meta = &ix->ix_fs->fs_meta;
	d->d_t.bt_owner = ic->ic_num;
	d->d_t.bt_type = VIBEFS_T_DIR;
	d->d_t.bt_iroot = &ic->ic_di.i_u.root;
}

/* Hands over the nodes the changes freed, counting them out of i_blocks. */
static void
d_release(struct dop *d)
{
	blocks_sub(d->d_ic, d->d_st.cs_nheld);
	d->d_releasing = 1;
	vibefs_cache_store_release(&d->d_st);
	d->d_releasing = 0;
	d->d_nnew = 0;
}

/*
 * Stores the inode, then frees the nodes the changes gave up. If the
 * inode cannot be stored they are leaked (a check finds them): the disk
 * may still point to them.
 */
static int
d_commit(struct dop *d)
{
	struct vibefs_ic *ic = d->d_ic;
	int error;

	/* Counted out before the store, so that the disk gets the new count. */
	blocks_sub(ic, d->d_st.cs_nheld);
	error = vibefs_ic_store(ic);
	if (error != 0) {
		if (d->d_st.cs_nheld > 0)
			vibefs_os_log(VIBEFS_LOG_ERR, "directory %#llx: not "
			    "stored (errno %d); %u tree nodes leaked",
			    (unsigned long long)ic->ic_num, error,
			    d->d_st.cs_nheld);
		d->d_st.cs_nheld = 0;
	} else {
		d->d_releasing = 1;
		vibefs_cache_store_release(&d->d_st);
		d->d_releasing = 0;
	}
	d->d_nnew = 0;
	return error;
}

/*
 * The end of a change that returned error. A change that failed without
 * moving the root changed nothing that is on the disk or in the inode:
 * the blocks it took and gave back are free again at once. Otherwise
 * the inode is stored as it is, so that disk and memory agree. Returns
 * the error of storing, which matters only when error is 0.
 */
static int
d_end(struct dop *d, int error)
{
	if (error != 0 && !d->d_t.bt_dirty) {
		d_release(d);
		return 0;
	}
	return d_commit(d);
}

/* The highest collision sequence an entry may have. */
static unsigned
seq_max(const struct vibefs_fs *fs)
{
	return fs->fs_dirseq_max_test != 0 ? fs->fs_dirseq_max_test : SEQ_MAX;
}

/*
 * Searching a name: every entry whose key is in the range of its hash
 * is looked at, in key order.
 */
struct dscan {
	const uint8_t	*name;
	unsigned	len;
	uint64_t	base;		/* key with sequence 0 */
	uint64_t	last;		/* key with the highest sequence */
	unsigned	cand;		/* smallest sequence not used */
	int		found;
	struct dent	ent;
	int		error;
};

static int
dscan_one(struct dscan *s, uint64_t key, vibefs_ino_t ino, unsigned type,
    const uint8_t *name, unsigned len)
{
	if (key > s->last)
		return 1;
	if (key < s->base)
		return 0;
	if (key - s->base == s->cand)
		s->cand++;
	if (len == s->len && memcmp(name, s->name, len) == 0) {
		s->found = 1;
		s->ent.key = key;
		s->ent.ino = ino;
		s->ent.type = type;
		return 1;
	}
	return 0;
}

static int
dscan_inl(void *arg, const struct ient *e)
{
	return dscan_one(arg, e->key, e->ino, e->type, e->name, e->namelen);
}

/* Parses a leaf record; 0 if it is whole. */
static int
rec_parse(const uint8_t *rec, unsigned size, struct vibefs_dirent *de)
{
	if (size < REC_HDR)
		return EBADMSG;
	memcpy(de, rec, REC_HDR);
	if (de->de_namelen == 0 || size != REC_HDR + de->de_namelen ||
	    !vibefs_name_ok(rec + REC_HDR, de->de_namelen))
		return EBADMSG;
	return 0;
}

static int
dscan_tree(void *arg, uint64_t key, const uint8_t *rec, unsigned size)
{
	struct dscan *s = arg;
	struct vibefs_dirent de;

	s->error = rec_parse(rec, size, &de);
	if (s->error == 0 && (key < VIBEFS_DIRKEY_MIN ||
	    key > (uint64_t)INT64_MAX))
		s->error = EBADMSG;
	if (s->error != 0)
		return 1;
	return dscan_one(s, key, vibefs_le64_get(&de.de_ino), de.de_type,
	    rec + REC_HDR, de.de_namelen);
}

/*
 * Looks for a name: s->found and s->ent say if it is there; s->cand is
 * the smallest sequence free for the name's hash if it is not.
 */
static int
d_scan(struct dop *d, const uint8_t *name, unsigned len, struct dscan *s)
{
	struct vibefs_ic *ic = d->d_ic;
	int error;

	memset(s, 0, sizeof(*s));
	s->name = name;
	s->len = len;
	s->base = vibefs_dirkey(vibefs_fs_dirhash(d->d_ix->ix_fs, name, len),
	    0);
	s->last = s->base + seq_max(d->d_ix->ix_fs);
	if (ic->ic_di.i_format == VIBEFS_IFMT_DIRINLINE) {
		error = inl_each(&ic->ic_di, dscan_inl, s);
		return error == 1 ? 0 : error;
	}
	if (ic->ic_di.i_format != VIBEFS_IFMT_DIRTREE)
		return EBADMSG;
	error = vibefs_bt_iterate(&d->d_t, s->base, dscan_tree, s);
	if (error == 1)
		error = 0;
	if (error == 0 && s->error != 0)
		error = s->error;
	return error;
}

static unsigned
rec_build(uint8_t *buf, vibefs_ino_t ino, unsigned type, const uint8_t *name,
    unsigned len)
{
	struct vibefs_dirent de;

	memset(&de, 0, sizeof(de));
	vibefs_le64_set(&de.de_ino, ino);
	de.de_type = (uint8_t)type;
	de.de_namelen = (uint8_t)len;
	memcpy(buf, &de, REC_HDR);
	memcpy(buf + REC_HDR, name, len);
	return (unsigned)REC_HDR + len;
}

struct toctx {
	struct dop	*t_d;
	int		t_error;
};

static int
to_tree_one(void *arg, const struct ient *e)
{
	struct toctx *c = arg;
	uint8_t rec[REC_MAX];
	unsigned rsize;

	rsize = rec_build(rec, e->ino, e->type, e->name, e->namelen);
	c->t_error = vibefs_bt_insert(&c->t_d->d_t, e->key, rec, rsize);
	return c->t_error != 0 ? 1 : 0;
}

/*
 * The inline entries and one more, which did not fit, become a B+ tree
 * with the root in the inode. Nothing changes if it fails.
 */
static int
d_to_tree(struct dop *d, uint64_t key, const uint8_t *rec, unsigned rsize)
{
	struct vibefs_ic *ic = d->d_ic;
	struct vibefs_inode saved;
	struct toctx c;
	unsigned i;
	int error;

	memcpy(&saved, &ic->ic_di, sizeof(saved));
	memset(&ic->ic_di.i_u, 0, sizeof(ic->ic_di.i_u));
	ic->ic_di.i_format = VIBEFS_IFMT_DIRTREE;
	vibefs_le16_set(&ic->ic_di.i_u.root.ir_level, 1);
	d->d_nnew = 0;
	c.t_d = d;
	c.t_error = 0;
	error = inl_each(&saved, to_tree_one, &c);
	if (error == 1)
		error = c.t_error;
	if (error == 0)
		error = vibefs_bt_insert(&d->d_t, key, rec, rsize);
	if (error != 0) {
		memcpy(&ic->ic_di, &saved, sizeof(saved));
		/* Everything the tree took here was ours; give it back. */
		d->d_st.cs_nheld = 0;
		for (i = 0; i < d->d_nnew; i++) {
			vibefs_cache_forget(d->d_ix->ix_cache, d->d_new[i]);
			vibefs_alloc_bt_free(d->d_ix->ix_alloc, d->d_new[i]);
		}
		d->d_nnew = 0;
		d->d_t.bt_dirty = 0;
	}
	return error;
}

/* The entries of a tree that is a single leaf, as inline entries. */
struct backctx {
	uint8_t		b_data[VIBEFS_INODE_DATA_SIZE];
	unsigned	b_used, b_count;
	int		b_stop;
};

static int
back_cb(void *arg, uint64_t key, const uint8_t *rec, unsigned size)
{
	struct backctx *b = arg;
	struct vibefs_dirent_inline di;
	struct vibefs_dirent de;

	if (rec_parse(rec, size, &de) != 0 ||
	    b->b_used + 8 + size > TREE_BACK_MAX) {
		b->b_stop = 1;
		return 1;
	}
	memset(&di, 0, sizeof(di));
	vibefs_le64_set(&di.di_key, key);
	di.di_ent = de;
	memcpy(b->b_data + b->b_used, &di, INL_HDR);
	memcpy(b->b_data + b->b_used + INL_HDR, rec + REC_HDR, de.de_namelen);
	b->b_used += (unsigned)INL_HDR + de.de_namelen;
	b->b_count++;
	return 0;
}

/*
 * After a delete: an empty tree, or one leaf with few entries, goes
 * back into the inode. Failing to is not an error: the tree is right.
 */
static void
d_try_inline(struct dop *d)
{
	struct vibefs_ic *ic = d->d_ic;
	struct vibefs_ino_btroot *r = &ic->ic_di.i_u.root;
	struct backctx b;
	vibefs_baddr_t leaf;

	if (ic->ic_di.i_format != VIBEFS_IFMT_DIRTREE)
		return;
	if (vibefs_le16_get(&r->ir_count) == 0) {
		memset(&ic->ic_di.i_u, 0, sizeof(ic->ic_di.i_u));
		ic->ic_di.i_format = VIBEFS_IFMT_DIRINLINE;
		return;
	}
	if (vibefs_le16_get(&r->ir_level) != 1 ||
	    vibefs_le16_get(&r->ir_count) != 1)
		return;
	leaf = vibefs_le64_get(&r->ir_ptrs[0].p_child);
	memset(&b, 0, sizeof(b));
	if (vibefs_bt_iterate(&d->d_t, 0, back_cb, &b) != 0 || b.b_stop ||
	    b.b_count == 0)
		return;
	memset(&ic->ic_di.i_u, 0, sizeof(ic->ic_di.i_u));
	ic->ic_di.i_format = VIBEFS_IFMT_DIRINLINE;
	memcpy(ic->ic_di.i_u.dir.id_data, b.b_data, b.b_used);
	vibefs_le16_set(&ic->ic_di.i_u.dir.id_count, (uint16_t)b.b_count);
	vibefs_le16_set(&ic->ic_di.i_u.dir.id_used, (uint16_t)b.b_used);
	/* Held until the inode is stored; counted out of i_blocks then. */
	d->d_st.cs_store.bs_free(d->d_st.cs_store.bs_arg, leaf);
}

/* Adds an entry (EEXIST if the name is there, ENOSPC if no sequence). */
static int
d_add(struct dop *d, const uint8_t *name, unsigned len, vibefs_ino_t ino,
    unsigned type)
{
	struct vibefs_ic *ic = d->d_ic;
	struct dscan s;
	uint8_t rec[REC_MAX];
	unsigned rsize, pos, esize;
	uint64_t key;
	int error, exact;

	error = d_scan(d, name, len, &s);
	if (error != 0)
		return error;
	if (s.found)
		return EEXIST;
	if (s.cand > seq_max(d->d_ix->ix_fs))
		return ENOSPC;
	key = s.base + s.cand;
	rsize = rec_build(rec, ino, type, name, len);
	if (ic->ic_di.i_format == VIBEFS_IFMT_DIRINLINE) {
		if (vibefs_le16_get(&ic->ic_di.i_u.dir.id_used) + 8u + rsize >
		    INL_CAP)
			return d_to_tree(d, key, rec, rsize);
		error = inl_locate(&ic->ic_di, key, &pos, &esize, &exact);
		if (error != 0)
			return error;
		if (exact)
			return EBADMSG;
		inl_put(ic, pos, key, rec, rsize);
		return 0;
	}
	error = vibefs_bt_insert(&d->d_t, key, rec, rsize);
	return error == EEXIST ? EBADMSG : error;
}

/* Removes an entry (ENOENT); *old says what it was. */
static int
d_del(struct dop *d, const uint8_t *name, unsigned len, struct dent *old)
{
	struct vibefs_ic *ic = d->d_ic;
	struct dscan s;
	unsigned pos, esize;
	int error, exact;

	error = d_scan(d, name, len, &s);
	if (error != 0)
		return error;
	if (!s.found)
		return ENOENT;
	if (ic->ic_di.i_format == VIBEFS_IFMT_DIRINLINE) {
		error = inl_locate(&ic->ic_di, s.ent.key, &pos, &esize,
		    &exact);
		if (error != 0)
			return error;
		if (!exact)
			return EBADMSG;
		inl_remove(ic, pos, esize);
	} else {
		error = vibefs_bt_delete(&d->d_t, s.ent.key);
		if (error == ENOENT)
			error = EBADMSG;
		if (error != 0)
			return error;
		d_try_inline(d);
	}
	*old = s.ent;
	return 0;
}

/* Makes an entry name another file; *old says what it named. */
static int
d_repl(struct dop *d, const uint8_t *name, unsigned len, vibefs_ino_t ino,
    unsigned type, struct dent *old)
{
	struct vibefs_ic *ic = d->d_ic;
	struct dscan s;
	uint8_t rec[REC_MAX];
	unsigned rsize, pos, esize;
	int error, exact;

	error = d_scan(d, name, len, &s);
	if (error != 0)
		return error;
	if (!s.found)
		return ENOENT;
	rsize = rec_build(rec, ino, type, name, len);
	if (ic->ic_di.i_format == VIBEFS_IFMT_DIRINLINE) {
		error = inl_locate(&ic->ic_di, s.ent.key, &pos, &esize,
		    &exact);
		if (error != 0)
			return error;
		if (!exact || esize != 8 + rsize)
			return EBADMSG;
		memcpy(ic->ic_di.i_u.dir.id_data + pos + 8, rec, rsize);
	} else {
		error = vibefs_bt_replace(&d->d_t, s.ent.key, rec, rsize);
		if (error == ENOENT)
			error = EBADMSG;
		if (error != 0)
			return error;
	}
	*old = s.ent;
	return 0;
}

/* The directory has no entries; ic_lock held. */
static int
d_empty(const struct vibefs_ic *ic)
{
	if (ic->ic_di.i_format == VIBEFS_IFMT_DIRINLINE)
		return vibefs_le16_get(&ic->ic_di.i_u.dir.id_count) == 0;
	return vibefs_le16_get(&ic->ic_di.i_u.root.ir_count) == 0;
}

/*
 * Names.
 */

#define DOT_NONE	0
#define DOT_SELF	1
#define DOT_PARENT	2

static int
name_dots(const char *name, size_t len)
{
	if (len == 1 && name[0] == '.')
		return DOT_SELF;
	if (len == 2 && name[0] == '.' && name[1] == '.')
		return DOT_PARENT;
	return DOT_NONE;
}

static int
name_check(const char *name, size_t len)
{
	size_t i;

	if (len == 0)
		return EINVAL;
	if (len > VIBEFS_NAME_MAX)
		return ENAMETOOLONG;
	for (i = 0; i < len; i++)
		if (name[i] == '/' || name[i] == '\0')
			return EINVAL;
	return 0;
}

/*
 * Directories and files as inodes.
 */

struct dinfo {
	uint32_t	nlink;
	uint32_t	subvol;
	vibefs_ino_t	parent;
};

/*
 * What a directory must be for an operation: a directory, still linked
 * (a removed one that something holds open takes no changes), and
 * writable if the operation changes it.
 */
static int
dir_ok(struct vibefs_ic *dir, int mutate, struct dinfo *info)
{
	int error = 0;

	if (mutate && dir->ic_ix->ix_alloc == NULL)
		return EROFS;
	vibefs_mutex_lock(&dir->ic_lock);
	if ((vibefs_le16_get(&dir->ic_di.i_mode) & VIBEFS_S_IFMT) !=
	    VIBEFS_S_IFDIR)
		error = ENOTDIR;
	else if (vibefs_le32_get(&dir->ic_di.i_nlink) == 0)
		error = ENOENT;
	else if (info != NULL) {
		info->nlink = vibefs_le32_get(&dir->ic_di.i_nlink);
		info->subvol = vibefs_le32_get(&dir->ic_di.i_subvol);
		info->parent = vibefs_le64_get(&dir->ic_di.i_parent);
	}
	vibefs_mutex_unlock(&dir->ic_lock);
	return error;
}

static int
dir_find(struct vibefs_ic *dir, const char *name, size_t len, struct dent *de)
{
	struct dop d;
	struct dscan s;
	int error;

	vibefs_mutex_lock(&dir->ic_lock);
	d_open(&d, dir);
	error = d_scan(&d, (const uint8_t *)name, (unsigned)len, &s);
	vibefs_mutex_unlock(&dir->ic_lock);
	if (error != 0)
		return error;
	if (!s.found)
		return ENOENT;
	*de = s.ent;
	return 0;
}

/*
 * The inode an entry names. An entry whose inode is free, a system
 * inode or of another type than the entry says is damage.
 */
static int	ic_isdir(struct vibefs_ic *);

static int
dir_two_names(const struct vibefs_ictx *ix, vibefs_ino_t ino)
{
	unsigned i;

	for (i = 0; i < ix->ix_ntwo; i++)
		if (ix->ix_two[i] == ino)
			return 1;
	return 0;
}

static int
dir_child(struct vibefs_ictx *ix, const struct vibefs_ic *dir,
    const struct dent *de, struct vibefs_ic **icp)
{
	struct vibefs_ic *ic;
	vibefs_ino_t parent;
	unsigned type;
	int error;

	*icp = NULL;
	error = vibefs_ic_get(ix, de->ino, &ic);
	if (error == ENOENT || error == EPERM || error == EINVAL)
		return EBADMSG;
	if (error != 0)
		return error;
	vibefs_mutex_lock(&ic->ic_lock);
	type = vibefs_le16_get(&ic->ic_di.i_mode) >> 12;
	parent = vibefs_le64_get(&ic->ic_di.i_parent);
	vibefs_mutex_unlock(&ic->ic_lock);
	/*
	 * Only edges a child confirms with its i_parent are followed: a
	 * cycle of them cannot be reached from a root, so the names make no
	 * cycle whatever the disk says.
	 */
	if (type != de->type || (type == VIBEFS_DT_DIR &&
	    (ic == dir || de->ino == VIBEFS_SINO_ROOT ||
	    (parent != dir->ic_num && !dir_two_names(ix, de->ino))))) {
		(void)vibefs_ic_put(ic);
		return EBADMSG;
	}
	*icp = ic;
	return 0;
}

static int
ic_isdir(struct vibefs_ic *ic)
{
	int r;

	vibefs_mutex_lock(&ic->ic_lock);
	r = (vibefs_le16_get(&ic->ic_di.i_mode) & VIBEFS_S_IFMT) ==
	    VIBEFS_S_IFDIR;
	vibefs_mutex_unlock(&ic->ic_lock);
	return r;
}

/* The next step number, and whether the mask has it (fault injection). */
static unsigned
step_next(struct vibefs_ictx *ix)
{
	return ix->ix_fail_step++;
}

static int
step_hit(unsigned mask, unsigned k)
{
	return k < 32 && (mask >> k & 1) != 0;
}

/* nlink += delta; ic_lock held. Never below 0 or above 2^32 - 1. */
static void
nlink_add(struct vibefs_ic *ic, int delta)
{
	uint32_t n = vibefs_le32_get(&ic->ic_di.i_nlink);

	if (delta < 0) {
		if (n == 0)
			vibefs_os_log(VIBEFS_LOG_ERR, "inode %#llx: link "
			    "count below 0", (unsigned long long)ic->ic_num);
		else
			n--;
	} else if (delta > 0) {
		if (n == UINT32_MAX)
			vibefs_os_log(VIBEFS_LOG_ERR, "inode %#llx: link "
			    "count above the largest", (unsigned long long)
			    ic->ic_num);
		else
			n++;
	}
	vibefs_le32_set(&ic->ic_di.i_nlink, n);
}

/*
 * A change to the inode of a file: link count by delta (or to zero),
 * a new parent, and ctime. Returns the error of storing it; the change
 * stays in memory either way.
 */
#define FU_ZERO		0x1
#define FU_PARENT	0x2

static int
file_update(struct vibefs_ic *ic, unsigned what, int delta,
    vibefs_ino_t parent)
{
	int error;
	unsigned k = step_next(ic->ic_ix);

	vibefs_mutex_lock(&ic->ic_lock);
	if (what & FU_ZERO)
		vibefs_le32_set(&ic->ic_di.i_nlink, 0);
	else
		nlink_add(ic, delta);
	if (what & FU_PARENT)
		vibefs_le64_set(&ic->ic_di.i_parent, parent);
	vibefs_ic_time_now(&ic->ic_di.i_ctime);
	error = vibefs_ic_store(ic);
	if (error == 0 && step_hit(ic->ic_ix->ix_fail_store, k))
		error = EIO;
	vibefs_mutex_unlock(&ic->ic_lock);
	return error;
}

#define DC_ADD		0
#define DC_DEL		1
#define DC_REPL		2

/*
 * One change to the entries of a directory, with its link count moved
 * by dnlink (+1 for a subdirectory that came, -1 for one that went),
 * its times set, and its inode stored. Returns the error of the change
 * (then nothing changed); *serr is the error of storing the inode, when
 * the change was made.
 */
static int
dir_change(struct vibefs_ic *dir, int what, const char *name, size_t len,
    vibefs_ino_t ino, unsigned type, int dnlink, struct dent *old, int *serr)
{
	struct dop d;
	struct dent o;
	unsigned k = step_next(dir->ic_ix);
	int error;

	*serr = 0;
	if (step_hit(dir->ic_ix->ix_fail_pre, k))
		return EIO;
	vibefs_mutex_lock(&dir->ic_lock);
	if (dnlink > 0 && vibefs_le32_get(&dir->ic_di.i_nlink) == UINT32_MAX) {
		vibefs_mutex_unlock(&dir->ic_lock);
		return EMLINK;
	}
	d_open(&d, dir);
	switch (what) {
	case DC_ADD:
		error = d_add(&d, (const uint8_t *)name, (unsigned)len, ino,
		    type);
		break;
	case DC_DEL:
		error = d_del(&d, (const uint8_t *)name, (unsigned)len, &o);
		break;
	default:
		error = d_repl(&d, (const uint8_t *)name, (unsigned)len, ino,
		    type, &o);
		break;
	}
	if (error == 0) {
		if (old != NULL && what != DC_ADD)
			*old = o;
		if (dnlink != 0)
			nlink_add(dir, dnlink);
		vibefs_ic_time_now(&dir->ic_di.i_mtime);
		dir->ic_di.i_ctime = dir->ic_di.i_mtime;
	}
	*serr = d_end(&d, error);
	if (error == 0 && *serr == 0 &&
	    step_hit(dir->ic_ix->ix_fail_store, k))
		*serr = EIO;
	vibefs_mutex_unlock(&dir->ic_lock);
	return error;
}

/* A file made and not named after all: no links, so the last put frees it. */
static void
file_discard(struct vibefs_ic *ic)
{
	int error;

	vibefs_mutex_lock(&ic->ic_lock);
	vibefs_le32_set(&ic->ic_di.i_nlink, 0);
	vibefs_mutex_unlock(&ic->ic_lock);
	error = vibefs_ic_put(ic);
	if (error != 0)
		vibefs_os_log(VIBEFS_LOG_ERR, "file made and not named could "
		    "not be freed (errno %d)", error);
}

static int
first_error(int a, int b)
{
	return a != 0 ? a : b;
}

/*
 * Lookup.
 */

int
vibefs_dir_lookup(struct vibefs_ic *dir, const char *name, size_t namelen,
    struct vibefs_ic **icp)
{
	struct vibefs_ictx *ix = dir->ic_ix;
	struct dinfo info;
	struct dent de;
	int error, dots;

	*icp = NULL;
	error = name_check(name, namelen);
	if (error != 0)
		return error;
	dots = name_dots(name, namelen);
	vibefs_rwlock_rdlock(&ix->ix_nslock);
	error = dir_ok(dir, 0, &info);
	if (error != 0)
		goto out;
	if (dots == DOT_SELF) {
		vibefs_ic_ref(dir);
		*icp = dir;
	} else if (dots == DOT_PARENT) {
		if (info.parent == dir->ic_num) {
			vibefs_ic_ref(dir);
			*icp = dir;
		} else {
			error = vibefs_ic_get(ix, info.parent, icp);
			if (error == ENOENT || error == EPERM ||
			    error == EINVAL)
				error = EBADMSG;
			if (error == 0 && !ic_isdir(*icp)) {
				(void)vibefs_ic_put(*icp);
				*icp = NULL;
				error = EBADMSG;
			}
		}
	} else {
		error = dir_find(dir, name, namelen, &de);
		if (error == 0)
			error = dir_child(ix, dir, &de, icp);
	}
out:
	vibefs_rwlock_unlock(&ix->ix_nslock);
	return error;
}

/*
 * Creation.
 */

static int
dir_make(struct vibefs_ic *dir, const char *name, size_t namelen,
    const struct vibefs_icreate *cr, const char *target, size_t targetlen,
    struct vibefs_ic **icp)
{
	struct vibefs_ictx *ix = dir->ic_ix;
	struct vibefs_icreate c;
	struct vibefs_ic *child = NULL;
	struct dinfo info;
	struct dent de;
	size_t done;
	unsigned type;
	int error, serr, uerr, undo_serr, isdir;

	*icp = NULL;
	error = name_check(name, namelen);
	if (error != 0)
		return error;
	if (name_dots(name, namelen) != DOT_NONE)
		return EEXIST;
	type = (cr->cr_mode & VIBEFS_S_IFMT) >> 12;
	isdir = (cr->cr_mode & VIBEFS_S_IFMT) == VIBEFS_S_IFDIR;
	if (target == NULL && (cr->cr_mode & VIBEFS_S_IFMT) == VIBEFS_S_IFLNK)
		return EINVAL;
	if (target != NULL) {
		if ((cr->cr_mode & VIBEFS_S_IFMT) != VIBEFS_S_IFLNK)
			return EINVAL;
		if (targetlen == 0)
			return EINVAL;
		if (targetlen > VIBEFS_SYMLINK_MAX)
			return ENAMETOOLONG;
	}
	if (ix->ix_alloc == NULL)
		return EROFS;
	vibefs_rwlock_wrlock(&ix->ix_nslock);
	error = dir_ok(dir, 1, &info);
	if (error != 0)
		goto out;
	error = dir_find(dir, name, namelen, &de);
	if (error == 0)
		error = EEXIST;
	if (error != ENOENT)
		goto out;
	if (isdir && info.nlink == UINT32_MAX) {
		error = EMLINK;
		goto out;
	}
	c = *cr;
	c.cr_nlink = isdir ? 2 : 1;
	c.cr_parent = dir->ic_num;
	c.cr_subvol = info.subvol;
	c.cr_near = isdir ? 0 : dir->ic_num;
	error = vibefs_ic_create(ix, &c, &child);
	if (error != 0)
		goto out;
	if (target != NULL) {
		error = vibefs_ic_write(child, 0, target, targetlen, &done);
		if (error == 0 && done != targetlen)
			error = EIO;
		if (error != 0) {
			file_discard(child);
			goto out;
		}
	}
	error = dir_change(dir, DC_ADD, name, namelen, child->ic_num, type,
	    isdir ? 1 : 0, NULL, &serr);
	if (error != 0) {
		file_discard(child);
		goto out;
	}
	if (serr != 0) {
		/*
		 * Not stored: take the name back. If that fails too, the
		 * name stays (in memory, dirty) with its file, which is
		 * consistent; the caller gets the error either way.
		 */
		uerr = dir_change(dir, DC_DEL, name, namelen, 0, 0,
		    isdir ? -1 : 0, NULL, &undo_serr);
		if (uerr == 0)
			file_discard(child);
		else {
			vibefs_os_log(VIBEFS_LOG_ERR, "directory %#llx: could "
			    "not take back a name (errno %d); it stays",
			    (unsigned long long)dir->ic_num, uerr);
			(void)vibefs_ic_put(child);
		}
		error = serr;
		goto out;
	}
	*icp = child;
out:
	vibefs_rwlock_unlock(&ix->ix_nslock);
	return error;
}

/* For the checker: the directory that names dir is its parent. */
int
vibefs_dir_set_parent(struct vibefs_ic *ic, vibefs_ino_t parent)
{
	struct vibefs_ictx *ix = ic->ic_ix;
	int error;

	if (ix->ix_alloc == NULL)
		return EROFS;
	vibefs_rwlock_wrlock(&ix->ix_nslock);
	error = file_update(ic, FU_PARENT, 0, parent);
	vibefs_rwlock_unlock(&ix->ix_nslock);
	return error;
}

int
vibefs_dir_create(struct vibefs_ic *dir, const char *name, size_t namelen,
    const struct vibefs_icreate *cr, struct vibefs_ic **icp)
{
	return dir_make(dir, name, namelen, cr, NULL, 0, icp);
}

int
vibefs_dir_symlink(struct vibefs_ic *dir, const char *name, size_t namelen,
    const char *target, size_t targetlen, const struct vibefs_icreate *cr,
    struct vibefs_ic **icp)
{
	return dir_make(dir, name, namelen, cr, target, targetlen, icp);
}

int
vibefs_dir_link(struct vibefs_ic *dir, const char *name, size_t namelen,
    struct vibefs_ic *target)
{
	struct vibefs_ictx *ix = dir->ic_ix;
	struct dinfo info;
	struct dent de;
	unsigned type;
	uint32_t nlink, subvol;
	int error, serr, uerr;

	error = name_check(name, namelen);
	if (error != 0)
		return error;
	if (name_dots(name, namelen) != DOT_NONE)
		return EEXIST;
	if (target->ic_ix != ix)
		return EXDEV;
	if (ix->ix_alloc == NULL)
		return EROFS;
	vibefs_rwlock_wrlock(&ix->ix_nslock);
	error = dir_ok(dir, 1, &info);
	if (error != 0)
		goto out;
	vibefs_mutex_lock(&target->ic_lock);
	type = vibefs_le16_get(&target->ic_di.i_mode) >> 12;
	nlink = vibefs_le32_get(&target->ic_di.i_nlink);
	subvol = vibefs_le32_get(&target->ic_di.i_subvol);
	vibefs_mutex_unlock(&target->ic_lock);
	if (type == VIBEFS_DT_DIR)
		error = EPERM;
	else if (nlink == 0)
		error = ENOENT;
	else if (nlink == UINT32_MAX)
		error = EMLINK;
	else if (subvol != info.subvol)
		error = EXDEV;
	if (error != 0)
		goto out;
	error = dir_find(dir, name, namelen, &de);
	if (error == 0)
		error = EEXIST;
	if (error != ENOENT)
		goto out;
	/* The count first: a crash in between leaves it too high, not low. */
	error = file_update(target, 0, 1, 0);
	if (error != 0) {
		(void)file_update(target, 0, -1, 0);
		goto out;
	}
	error = dir_change(dir, DC_ADD, name, namelen, target->ic_num, type, 0,
	    NULL, &serr);
	if (error != 0) {
		(void)file_update(target, 0, -1, 0);
		goto out;
	}
	if (serr != 0) {
		/* As in dir_make: if the name cannot go, the link stands. */
		error = dir_change(dir, DC_DEL, name, namelen, 0, 0, 0, NULL,
		    &uerr);
		if (error == 0)
			(void)file_update(target, 0, -1, 0);
		else
			vibefs_os_log(VIBEFS_LOG_ERR, "directory %#llx: could "
			    "not take back a name (errno %d); it stays",
			    (unsigned long long)dir->ic_num, error);
		error = serr;
	}
out:
	vibefs_rwlock_unlock(&ix->ix_nslock);
	return error;
}

int
vibefs_dir_unlink_g(struct vibefs_ic *dir, const char *name, size_t namelen,
    vibefs_dir_guard_fn guard, void *garg)
{
	struct vibefs_ictx *ix = dir->ic_ix;
	struct vibefs_ic *child = NULL;
	struct dent de, old;
	int error, serr = 0, cerr = 0, perr = 0;

	error = name_check(name, namelen);
	if (error != 0)
		return error;
	if (name_dots(name, namelen) != DOT_NONE)
		return EISDIR;
	if (ix->ix_alloc == NULL)
		return EROFS;
	vibefs_rwlock_wrlock(&ix->ix_nslock);
	error = dir_ok(dir, 1, NULL);
	if (error == 0)
		error = dir_find(dir, name, namelen, &de);
	if (error == 0)
		error = dir_child(ix, dir, &de, &child);
	if (error != 0)
		goto out;
	if (ic_isdir(child)) {
		error = EISDIR;
		goto put;
	}
	if (guard != NULL) {
		error = guard(garg, dir, child, NULL, NULL);
		if (error != 0)
			goto put;
	}
	/* The name first: a crash in between leaves the count too high. */
	error = dir_change(dir, DC_DEL, name, namelen, 0, 0, 0, &old, &serr);
	if (error != 0)
		goto put;
	cerr = file_update(child, 0, -1, 0);
put:
	perr = vibefs_ic_put(child);
	if (error == 0)
		error = first_error(serr, first_error(cerr, perr));
out:
	vibefs_rwlock_unlock(&ix->ix_nslock);
	return error;
}

int
vibefs_dir_unlink(struct vibefs_ic *dir, const char *name, size_t namelen)
{
	return vibefs_dir_unlink_g(dir, name, namelen, NULL, NULL);
}

int
vibefs_dir_rmdir_g(struct vibefs_ic *dir, const char *name, size_t namelen,
    vibefs_dir_guard_fn guard, void *garg)
{
	struct vibefs_ictx *ix = dir->ic_ix;
	struct vibefs_ic *child = NULL;
	struct dent de, old;
	int error, dots, empty, serr = 0, cerr = 0, perr = 0;

	error = name_check(name, namelen);
	if (error != 0)
		return error;
	dots = name_dots(name, namelen);
	if (dots == DOT_SELF)
		return EINVAL;
	if (dots == DOT_PARENT)
		return ENOTEMPTY;
	if (ix->ix_alloc == NULL)
		return EROFS;
	vibefs_rwlock_wrlock(&ix->ix_nslock);
	error = dir_ok(dir, 1, NULL);
	if (error == 0)
		error = dir_find(dir, name, namelen, &de);
	if (error == 0)
		error = dir_child(ix, dir, &de, &child);
	if (error != 0)
		goto out;
	if (!ic_isdir(child)) {
		error = ENOTDIR;
		goto put;
	}
	if (guard != NULL) {
		error = guard(garg, dir, child, NULL, NULL);
		if (error != 0)
			goto put;
	}
	vibefs_mutex_lock(&child->ic_lock);
	empty = d_empty(child);
	vibefs_mutex_unlock(&child->ic_lock);
	if (!empty) {
		error = ENOTEMPTY;
		goto put;
	}
	error = dir_change(dir, DC_DEL, name, namelen, 0, 0, -1, &old, &serr);
	if (error != 0)
		goto put;
	cerr = file_update(child, FU_ZERO, 0, 0);
put:
	perr = vibefs_ic_put(child);
	if (error == 0)
		error = first_error(serr, first_error(cerr, perr));
out:
	vibefs_rwlock_unlock(&ix->ix_nslock);
	return error;
}

int
vibefs_dir_rmdir(struct vibefs_ic *dir, const char *name, size_t namelen)
{
	return vibefs_dir_rmdir_g(dir, name, namelen, NULL, NULL);
}

/*
 * Is anc the directory start or one above it? Follows i_parent up to
 * the root, which is its own parent.
 */
static int
dir_is_above(struct vibefs_ictx *ix, vibefs_ino_t anc, struct vibefs_ic *start,
    int *above)
{
	struct vibefs_ic *x, *y;
	vibefs_ino_t parent;
	unsigned n;
	int error = 0;

	*above = 0;
	x = start;
	vibefs_ic_ref(x);
	for (n = 0; n < PARENT_MAX; n++) {
		if (x->ic_num == anc) {
			*above = 1;
			break;
		}
		vibefs_mutex_lock(&x->ic_lock);
		parent = vibefs_le64_get(&x->ic_di.i_parent);
		vibefs_mutex_unlock(&x->ic_lock);
		if (parent == x->ic_num)
			break;
		error = vibefs_ic_get(ix, parent, &y);
		if (error != 0) {
			if (error == ENOENT || error == EPERM ||
			    error == EINVAL)
				error = EBADMSG;
			break;
		}
		(void)vibefs_ic_put(x);
		x = y;
	}
	if (n == PARENT_MAX)
		error = EBADMSG;
	(void)vibefs_ic_put(x);
	return error;
}

int
vibefs_dir_rename_gf(struct vibefs_ic *odir, const char *oname,
    size_t onamelen, struct vibefs_ic *ndir, const char *nname,
    size_t nnamelen, unsigned flags, vibefs_dir_guard_fn guard, void *garg)
{
	struct vibefs_ictx *ix = odir->ic_ix;
	struct vibefs_ic *src = NULL, *tgt = NULL;
	struct dinfo oinfo, ninfo;
	struct dent sd, td, old;
	int error, same, srcdir = 0, tgtdir = 0, hastgt, above, odelta, ndelta;
	int s1 = 0, s2 = 0, c1 = 0, c2 = 0, p1 = 0, p2 = 0, uerr, uerr2, empty;
	int stuck = 0;

	error = name_check(oname, onamelen);
	if (error == 0)
		error = name_check(nname, nnamelen);
	if (error != 0)
		return error;
	if (name_dots(oname, onamelen) != DOT_NONE ||
	    name_dots(nname, nnamelen) != DOT_NONE)
		return EINVAL;
	if (ndir->ic_ix != ix)
		return EXDEV;
	if (ix->ix_alloc == NULL)
		return EROFS;
	vibefs_rwlock_wrlock(&ix->ix_nslock);
	same = odir->ic_num == ndir->ic_num;
	error = dir_ok(odir, 1, &oinfo);
	if (error == 0)
		error = same ? 0 : dir_ok(ndir, 1, &ninfo);
	if (error != 0)
		goto out;
	if (same)
		ninfo = oinfo;
	if (oinfo.subvol != ninfo.subvol) {
		error = EXDEV;
		goto out;
	}
	error = dir_find(odir, oname, onamelen, &sd);
	if (error != 0)
		goto out;
	error = dir_find(ndir, nname, nnamelen, &td);
	if (error != 0 && error != ENOENT)
		goto out;
	hastgt = error == 0;
	error = 0;
	/* NOREPLACE: any file there, even the same one, is in the way. */
	if (hastgt && (flags & VIBEFS_DIR_RENAME_NOREPLACE)) {
		error = EEXIST;
		goto out;
	}
	if (hastgt && td.ino == sd.ino)
		goto out;		/* the same file: nothing to do */
	error = dir_child(ix, odir, &sd, &src);
	if (error != 0)
		goto out;
	srcdir = ic_isdir(src);
	if (hastgt) {
		error = dir_child(ix, ndir, &td, &tgt);
		if (error != 0)
			goto out;
	}
	if (guard != NULL) {
		error = guard(garg, odir, src, ndir, tgt);
		if (error != 0)
			goto out;
	}
	if (srcdir) {
		/* Not into itself or below. */
		error = dir_is_above(ix, src->ic_num, ndir, &above);
		if (error == 0 && above)
			error = EINVAL;
		if (error != 0)
			goto out;
	}
	if (hastgt) {
		tgtdir = ic_isdir(tgt);
		if (srcdir && !tgtdir)
			error = ENOTDIR;
		else if (!srcdir && tgtdir)
			error = EISDIR;
		if (error != 0)
			goto out;
		if (tgtdir) {
			vibefs_mutex_lock(&tgt->ic_lock);
			empty = d_empty(tgt);
			vibefs_mutex_unlock(&tgt->ic_lock);
			if (!empty) {
				error = ENOTEMPTY;
				goto out;
			}
		}
	}
	ndelta = (srcdir && !same ? 1 : 0) - (tgtdir ? 1 : 0);
	odelta = srcdir && !same ? -1 : 0;

	/* The new name first, so that a failure never loses the file. */
	error = dir_change(ndir, hastgt ? DC_REPL : DC_ADD, nname, nnamelen,
	    sd.ino, sd.type, ndelta, &old, &s1);
	if (error != 0)
		goto out;
	error = dir_change(odir, DC_DEL, oname, onamelen, 0, 0, odelta, &old,
	    &s2);
	if (error != 0) {
		/* Put the target back as it was. */
		if (hastgt)
			uerr = dir_change(ndir, DC_REPL, nname, nnamelen,
			    td.ino, td.type, -ndelta, &old, &uerr2);
		else
			uerr = dir_change(ndir, DC_DEL, nname, nnamelen, 0, 0,
			    -ndelta, &old, &uerr2);
		if (uerr == 0)
			goto out;
		/*
		 * It cannot be put back: both names stay. The counts follow
		 * the names, so that nothing that is named is freed: a file
		 * has one link more, and what the new name replaced has lost
		 * the one it had. (A directory then has two names; that is
		 * left for the check to say.)
		 */
		vibefs_os_log(VIBEFS_LOG_ERR, "rename: could not take back the "
		    "new name (errno %d); both names stay", uerr);
		stuck = 1;
		if (srcdir && ix->ix_ntwo < 4)
			ix->ix_two[ix->ix_ntwo++] = src->ic_num;
	}
	/* Then the files. */
	if (stuck)
		c1 = srcdir ? 0 : file_update(src, 0, 1, 0);
	else
		c1 = file_update(src, srcdir && !same ? FU_PARENT : 0, 0,
		    ndir->ic_num);
	if (hastgt)
		c2 = tgtdir ? file_update(tgt, FU_ZERO, 0, 0) :
		    file_update(tgt, 0, -1, 0);
	if (!stuck)
		error = first_error(s1, first_error(s2, first_error(c1, c2)));
out:
	if (tgt != NULL)
		p2 = vibefs_ic_put(tgt);
	if (src != NULL)
		p1 = vibefs_ic_put(src);
	if (error == 0)
		error = first_error(p1, p2);
	vibefs_rwlock_unlock(&ix->ix_nslock);
	return error;
}

int
vibefs_dir_rename_g(struct vibefs_ic *odir, const char *oname, size_t onamelen,
    struct vibefs_ic *ndir, const char *nname, size_t nnamelen,
    vibefs_dir_guard_fn guard, void *garg)
{
	return vibefs_dir_rename_gf(odir, oname, onamelen, ndir, nname,
	    nnamelen, 0, guard, garg);
}

int
vibefs_dir_rename(struct vibefs_ic *odir, const char *oname, size_t onamelen,
    struct vibefs_ic *ndir, const char *nname, size_t nnamelen)
{
	return vibefs_dir_rename_g(odir, oname, onamelen, ndir, nname, nnamelen,
	    NULL, NULL);
}

/*
 * readdir.
 */

struct rdent {
	uint64_t	key;
	vibefs_ino_t	ino;
	unsigned	type;
	unsigned	namelen;
	uint8_t		name[VIBEFS_NAME_MAX];
};

struct rdbatch {
	uint64_t	start;		/* first key wanted */
	unsigned	n;
	int		more;		/* entries remain past the batch */
	int		error;
	struct rdent	e[RD_BATCH];
};

static int
rd_add(struct rdbatch *b, uint64_t key, vibefs_ino_t ino, unsigned type,
    const uint8_t *name, unsigned len)
{
	struct rdent *e;

	if (key < b->start)
		return 0;
	if (b->n == RD_BATCH) {
		b->more = 1;
		return 1;
	}
	e = &b->e[b->n++];
	e->key = key;
	e->ino = ino;
	e->type = type;
	e->namelen = len;
	memcpy(e->name, name, len);
	return 0;
}

static int
rd_inl(void *arg, const struct ient *e)
{
	return rd_add(arg, e->key, e->ino, e->type, e->name, e->namelen);
}

static int
rd_tree(void *arg, uint64_t key, const uint8_t *rec, unsigned size)
{
	struct rdbatch *b = arg;
	struct vibefs_dirent de;

	b->error = rec_parse(rec, size, &de);
	if (b->error != 0)
		return 1;
	return rd_add(b, key, vibefs_le64_get(&de.de_ino), de.de_type,
	    rec + REC_HDR, de.de_namelen);
}

/* Fills the batch with the stored entries from b->start; ic_lock held. */
static int
rd_fill(struct vibefs_ic *dir, struct rdbatch *b)
{
	struct dop d;
	int error;

	if (dir->ic_di.i_format == VIBEFS_IFMT_DIRINLINE) {
		error = inl_each(&dir->ic_di, rd_inl, b);
		return error == 1 ? 0 : error;
	}
	if (dir->ic_di.i_format != VIBEFS_IFMT_DIRTREE)
		return EBADMSG;
	d_open(&d, dir);
	error = vibefs_bt_iterate(&d.d_t, b->start, rd_tree, b);
	if (error == 1)
		error = 0;
	if (error == 0 && b->error != 0)
		error = b->error;
	return error;
}

int
vibefs_dir_read(struct vibefs_ic *dir, uint64_t cookie, vibefs_dir_fn fn,
    void *arg, int *eof)
{
	struct vibefs_ictx *ix = dir->ic_ix;
	struct rdbatch *b;
	struct rdent *e;
	struct vibefs_dirent_info di;
	struct dinfo info;
	unsigned i;
	int error = 0;

	*eof = 0;
	b = vibefs_os_alloc(sizeof(*b));
	if (b == NULL)
		return ENOMEM;
	for (;;) {
		if (cookie == UINT64_MAX) {
			*eof = 1;
			break;
		}
		b->n = 0;
		b->more = 0;
		b->error = 0;
		vibefs_rwlock_rdlock(&ix->ix_nslock);
		error = dir_ok(dir, 0, &info);
		if (error == 0 && cookie < COOKIE_DOT) {
			e = &b->e[b->n++];
			e->key = COOKIE_DOT;
			e->ino = dir->ic_num;
			e->type = VIBEFS_DT_DIR;
			e->namelen = 1;
			e->name[0] = '.';
		}
		if (error == 0 && cookie < COOKIE_DOTDOT) {
			e = &b->e[b->n++];
			e->key = COOKIE_DOTDOT;
			e->ino = info.parent;
			e->type = VIBEFS_DT_DIR;
			e->namelen = 2;
			e->name[0] = '.';
			e->name[1] = '.';
		}
		if (error == 0) {
			b->start = cookie + 1 > VIBEFS_DIRKEY_MIN ?
			    cookie + 1 : VIBEFS_DIRKEY_MIN;
			vibefs_mutex_lock(&dir->ic_lock);
			error = rd_fill(dir, b);
			vibefs_mutex_unlock(&dir->ic_lock);
		}
		vibefs_rwlock_unlock(&ix->ix_nslock);
		if (error != 0)
			break;
		for (i = 0; i < b->n; i++) {
			di.de_cookie = b->e[i].key;
			di.de_ino = b->e[i].ino;
			di.de_type = b->e[i].type;
			di.de_name = (const char *)b->e[i].name;
			di.de_namelen = b->e[i].namelen;
			if (fn(arg, &di) != 0)
				goto done;
			cookie = b->e[i].key;
		}
		if (!b->more) {
			*eof = 1;
			break;
		}
	}
done:
	vibefs_os_free(b, sizeof(*b));
	return error;
}

/*
 * The root of a subvolume, from the subvolume table.
 */

static int
sv_alloc(void *arg, vibefs_baddr_t hint, vibefs_baddr_t *addr)
{
	(void)arg;
	(void)hint;
	(void)addr;
	return EROFS;
}

static void
sv_free(void *arg, vibefs_baddr_t addr)
{
	(void)arg;
	(void)addr;
}

/*
 * The scratch of vibefs_dir_root: on the heap, the stack of the kernel is
 * small and the frame of this function was the largest of the core.
 */
struct dirroot {
	struct vibefs_inode si;
	struct vibefs_cache_store st;
	struct vibefs_bt_tree t;
	struct vibefs_subvol_rec sr;
	uint8_t rec[VIBEFS_BT_RECORD_MAX];
};

int
vibefs_dir_root(struct vibefs_ictx *ix, uint32_t subvol, struct vibefs_ic **icp)
{
	struct dirroot *d;
	struct vibefs_ic *ic;
	vibefs_ino_t sino = vibefs_le64_get(&ix->ix_fs->fs_sb.sb_subvols);
	vibefs_ino_t root;
	const char *why;
	uint64_t found;
	unsigned size;
	int error;

	*icp = NULL;
	d = vibefs_os_alloc(sizeof(*d));
	if (d == NULL)
		return ENOMEM;
	error = vibefs_cache_read_inode(ix->ix_cache, sino, &d->si);
	if (error != 0)
		goto out;
	if (d->si.i_format != VIBEFS_IFMT_SYSTREE ||
	    vibefs_bt_iroot_check(&d->si.i_u.root, &why) != VIBEFS_CHK_OK) {
		error = EBADMSG;
		goto out;
	}
	vibefs_cache_store_init(&d->st, ix->ix_cache, sv_alloc, sv_free, NULL);
	d->t.bt_store = &d->st.cs_store;
	d->t.bt_meta = &ix->ix_fs->fs_meta;
	d->t.bt_owner = sino;
	d->t.bt_type = VIBEFS_T_SUBVOLS;
	d->t.bt_iroot = &d->si.i_u.root;
	error = vibefs_bt_find(&d->t, subvol, VIBEFS_BT_EXACT, &found, d->rec,
	    &size);
	if (error != 0)
		goto out;
	if (size < sizeof(d->sr)) {
		error = EBADMSG;
		goto out;
	}
	memcpy(&d->sr, d->rec, sizeof(d->sr));
	if (d->sr.sv_state != VIBEFS_SUBVOL_ACTIVE) {
		error = ENOENT;
		goto out;
	}
	root = vibefs_le64_get(&d->sr.sv_root);
	/* The inode of the root is read after the scratch is gone. */
	vibefs_os_free(d, sizeof(*d));
	d = NULL;
	error = vibefs_ic_get(ix, root, &ic);
	if (error == ENOENT || error == EPERM || error == EINVAL)
		return EBADMSG;
	if (error != 0)
		return error;
	/* A root is its own parent: else its names could make a cycle. */
	vibefs_mutex_lock(&ic->ic_lock);
	found = vibefs_le64_get(&ic->ic_di.i_parent);
	vibefs_mutex_unlock(&ic->ic_lock);
	if (!ic_isdir(ic) || found != root) {
		(void)vibefs_ic_put(ic);
		return EBADMSG;
	}
	*icp = ic;
	return 0;
out:
	vibefs_os_free(d, sizeof(*d));
	return error;
}
