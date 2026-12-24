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

/* Subvolumes: the table, creation and removal. See vibefs_subvol.h. */

#include "vibefs_alloc.h"
#include "vibefs_btree.h"
#include "vibefs_cache.h"
#include "vibefs_dir.h"
#include "vibefs_endian.h"
#include "vibefs_inode.h"
#include "vibefs_inode_priv.h"
#include "vibefs_meta.h"
#include "vibefs_os.h"
#include "vibefs_subvol.h"

/* The table's tree, opened for one operation (as the orphan list is). */
struct svt {
	struct vibefs_cache_store st;
	struct vibefs_bt_tree t;
	struct vibefs_ictx *ix;
	struct vibefs_inode si;
	unsigned	alloc;		/* nodes taken */
	unsigned	freed;		/* nodes given back, not held */
	int		releasing;
};

static int
svt_alloc(void *arg, vibefs_baddr_t hint, vibefs_baddr_t *addr)
{
	struct svt *o = arg;
	int error;

	error = vibefs_alloc_bt_alloc(o->ix->ix_alloc, hint, addr);
	if (error == 0)
		o->alloc++;
	return error;
}

static void
svt_free(void *arg, vibefs_baddr_t addr)
{
	struct svt *o = arg;

	if (!o->releasing)
		o->freed++;
	vibefs_alloc_bt_free(o->ix->ix_alloc, addr);
}

/* ix_sv_lock held. */
static int
svt_open(struct vibefs_ictx *ix, struct svt *o)
{
	const char *why;
	int error;

	if (ix->ix_sv_ino == 0)
		return EBADMSG;
	memset(o, 0, sizeof(*o));
	error = vibefs_cache_read_inode(ix->ix_cache, ix->ix_sv_ino, &o->si);
	if (error != 0)
		return error;
	if (o->si.i_format != VIBEFS_IFMT_SYSTREE ||
	    vibefs_bt_iroot_check(&o->si.i_u.root, &why) != VIBEFS_CHK_OK)
		return EBADMSG;
	o->ix = ix;
	vibefs_cache_store_init(&o->st, ix->ix_cache, svt_alloc, svt_free, o);
	o->st.cs_defer = 1;
	o->t.bt_store = &o->st.cs_store;
	o->t.bt_meta = &ix->ix_fs->fs_meta;
	o->t.bt_owner = ix->ix_sv_ino;
	o->t.bt_type = VIBEFS_T_SUBVOLS;
	o->t.bt_iroot = &o->si.i_u.root;
	return 0;
}

/* Writes the inode of the table after a change, and lets go of the nodes. */
static int
svt_close(struct svt *o, int error)
{
	struct vibefs_ictx *ix = o->ix;
	uint64_t blocks, old, gone;
	int werr;

	old = vibefs_le64_get(&o->si.i_blocks);
	gone = (uint64_t)o->freed + o->st.cs_nheld;
	blocks = old + o->alloc;
	if (gone > blocks) {
		vibefs_os_log(VIBEFS_LOG_ERR, "subvolume table frees more "
		    "nodes than it has");
		blocks = 0;
	} else
		blocks -= gone;
	if (o->t.bt_dirty || blocks != old) {
		vibefs_le64_set(&o->si.i_blocks, blocks);
		werr = vibefs_cache_write_inode(ix->ix_cache, ix->ix_sv_ino,
		    &o->si);
		if (werr != 0) {
			if (o->st.cs_nheld > 0)
				vibefs_os_log(VIBEFS_LOG_ERR, "subvolume "
				    "table: %u nodes leaked", o->st.cs_nheld);
			o->st.cs_nheld = 0;
			if (error == 0)
				error = werr;
		}
	}
	o->releasing = 1;
	vibefs_cache_store_release(&o->st);
	return error;
}

static int
name_valid(const char *name, size_t *lenp)
{
	size_t i, n = strlen(name);

	if (n < 1 || n > VIBEFS_SUBVOL_NAME_MAX)
		return 0;
	for (i = 0; i < n; i++)
		if (!((name[i] >= 'A' && name[i] <= 'Z') ||
		    (name[i] >= 'a' && name[i] <= 'z') ||
		    (name[i] >= '0' && name[i] <= '9') ||
		    name[i] == '.' || name[i] == '_' || name[i] == '-'))
			return 0;
	*lenp = n;
	return 1;
}

/* The records, copied: a walk that changes the table cannot hold the tree. */
struct svsnap {
	struct vibefs_subvol_info *a;
	size_t		n, cap;
	int		error;
};

static int
sv_collect(void *arg, uint64_t key, const uint8_t *rec, unsigned size)
{
	struct svsnap *s = arg;
	struct vibefs_subvol_rec sv;
	struct vibefs_subvol_info *na, *si;
	size_t ncap;
	unsigned nl;

	if (size < sizeof(sv))
		return 0;
	memcpy(&sv, rec, sizeof(sv));
	nl = sv.sv_namelen;
	if (nl < 1 || nl > VIBEFS_SUBVOL_NAME_MAX ||
	    size < sizeof(sv) + nl || key > UINT32_MAX)
		return 0;
	if (s->n == s->cap) {
		ncap = s->cap == 0 ? 8 : s->cap * 2;
		na = vibefs_os_alloc(ncap * sizeof(*na));
		if (na == NULL) {
			s->error = ENOMEM;
			return 1;
		}
		if (s->a != NULL) {
			memcpy(na, s->a, s->n * sizeof(*na));
			vibefs_os_free(s->a, s->cap * sizeof(*na));
		}
		s->a = na;
		s->cap = ncap;
	}
	si = &s->a[s->n++];
	memset(si, 0, sizeof(*si));
	si->si_id = (uint32_t)key;
	memcpy(si->si_name, rec + sizeof(sv), nl);
	si->si_root = vibefs_le64_get(&sv.sv_root);
	si->si_state = sv.sv_state;
	return 0;
}

static void
svsnap_free(struct svsnap *s)
{
	if (s->a != NULL)
		vibefs_os_free(s->a, s->cap * sizeof(*s->a));
	memset(s, 0, sizeof(*s));
}

static int
snapshot(struct vibefs_ictx *ix, struct svsnap *s)
{
	struct svt *o;
	int error;

	memset(s, 0, sizeof(*s));
	o = vibefs_os_alloc(sizeof(*o));
	if (o == NULL)
		return ENOMEM;
	vibefs_mutex_lock(&ix->ix_sv_lock);
	error = svt_open(ix, o);
	if (error == 0) {
		error = vibefs_bt_iterate(&o->t, 0, sv_collect, s);
		if (error != 0 && s->error != 0)
			error = s->error;
		else if (error == 1)
			error = 0;
	}
	vibefs_mutex_unlock(&ix->ix_sv_lock);
	vibefs_os_free(o, sizeof(*o));
	if (error != 0)
		svsnap_free(s);
	return error;
}

int
vibefs_subvol_list(struct vibefs_ictx *ix,
    int (*fn)(void *arg, const struct vibefs_subvol_info *si), void *arg)
{
	struct svsnap s;
	size_t i;
	int error;

	error = snapshot(ix, &s);
	if (error != 0)
		return error;
	for (i = 0; i < s.n && error == 0; i++)
		error = fn(arg, &s.a[i]);
	svsnap_free(&s);
	return error;
}

int
vibefs_subvol_find(struct vibefs_ictx *ix, const char *name, uint32_t *idp)
{
	struct svsnap s;
	size_t i;
	int error;

	error = snapshot(ix, &s);
	if (error != 0)
		return error;
	error = ENOENT;
	for (i = 0; i < s.n; i++)
		if (s.a[i].si_state == VIBEFS_SUBVOL_ACTIVE &&
		    strcmp(s.a[i].si_name, name) == 0) {
			*idp = s.a[i].si_id;
			error = 0;
			break;
		}
	svsnap_free(&s);
	return error;
}

/* The record of a subvolume, with its name. */
struct svrec {
	struct vibefs_subvol_rec r;
	char name[VIBEFS_SUBVOL_NAME_MAX];
};

static size_t
svrec_make(struct svrec *sr, vibefs_ino_t root, int state, const char *name,
    size_t nl)
{
	struct vibefs_timespec now;

	memset(sr, 0, sizeof(*sr));
	vibefs_os_realtime(&now);
	vibefs_le64_set(&sr->r.sv_root, root);
	sr->r.sv_state = (uint8_t)state;
	sr->r.sv_kind = VIBEFS_SVKIND_SUBVOL;
	sr->r.sv_namelen = (uint8_t)nl;
	vibefs_le64_set(&sr->r.sv_used_inodes, 1);
	vibefs_time16_set(&sr->r.sv_ctime, &now);
	memcpy(sr->name, name, nl);
	return sizeof(sr->r) + nl;
}

int
vibefs_subvol_create(struct vibefs_ictx *ix, const char *name, uint32_t *idp)
{
	struct svsnap s;
	struct svt *o = NULL;
	struct svrec *sr = NULL;
	struct vibefs_icreate cr;
	struct vibefs_iattr ia;
	struct vibefs_ic *root = NULL;
	uint64_t id = 0;
	size_t i, nl, len;
	int error;

	if (ix->ix_alloc == NULL)
		return EROFS;
	if (!name_valid(name, &nl))
		return EINVAL;
	error = snapshot(ix, &s);
	if (error == 0) {
		for (i = 0; i < s.n; i++) {
			if (strcmp(s.a[i].si_name, name) == 0)
				error = EEXIST;
			if (s.a[i].si_id >= id)
				id = (uint64_t)s.a[i].si_id + 1;
		}
		svsnap_free(&s);
		if (error == 0 && id > UINT32_MAX)
			error = ENOSPC;
	}
	if (error != 0)
		return error;

	/* The root: a directory that is its own parent. */
	memset(&cr, 0, sizeof(cr));
	cr.cr_near = 0;
	cr.cr_mode = VIBEFS_S_IFDIR | 0755;
	cr.cr_nlink = 2;
	cr.cr_subvol = (uint32_t)id;
	error = vibefs_ic_create(ix, &cr, &root);
	if (error != 0)
		return error;
	memset(&ia, 0, sizeof(ia));
	ia.ia_parent = vibefs_ic_ino(root);
	error = vibefs_ic_setattr(root, VIBEFS_IA_PARENT, &ia);
	if (error != 0)
		goto undo;

	o = vibefs_os_alloc(sizeof(*o));
	sr = vibefs_os_alloc(sizeof(*sr));
	if (o == NULL || sr == NULL) {
		error = ENOMEM;
		goto undo;
	}
	len = svrec_make(sr, vibefs_ic_ino(root), VIBEFS_SUBVOL_ACTIVE, name,
	    nl);
	vibefs_mutex_lock(&ix->ix_sv_lock);
	error = svt_open(ix, o);
	if (error == 0) {
		error = vibefs_bt_insert(&o->t, id, sr, len);
		error = svt_close(o, error);
	}
	vibefs_mutex_unlock(&ix->ix_sv_lock);
	if (error != 0)
		goto undo;
	vibefs_os_free(o, sizeof(*o));
	vibefs_os_free(sr, sizeof(*sr));
	error = vibefs_ic_put(root);
	if (error == 0)
		*idp = (uint32_t)id;
	return error;
undo:
	/* Nothing names the root: it goes with its last reference. */
	memset(&ia, 0, sizeof(ia));
	(void)vibefs_ic_setattr(root, VIBEFS_IA_NLINK, &ia);
	(void)vibefs_ic_put(root);
	if (o != NULL)
		vibefs_os_free(o, sizeof(*o));
	if (sr != NULL)
		vibefs_os_free(sr, sizeof(*sr));
	return error;
}

/* The table record of a subvolume, replaced or deleted. */
static int
sv_record_change(struct vibefs_ictx *ix, uint32_t id, int state, int del)
{
	struct svt *o;
	uint8_t *rec;
	uint64_t found;
	unsigned size;
	int error;

	o = vibefs_os_alloc(sizeof(*o));
	rec = vibefs_os_alloc(VIBEFS_BT_RECORD_MAX);
	if (o == NULL || rec == NULL) {
		error = ENOMEM;
		goto out;
	}
	vibefs_mutex_lock(&ix->ix_sv_lock);
	error = svt_open(ix, o);
	if (error == 0) {
		if (del)
			error = vibefs_bt_delete(&o->t, id);
		else {
			error = vibefs_bt_find(&o->t, id, VIBEFS_BT_EXACT,
			    &found, rec, &size);
			if (error == 0 && size >= sizeof(struct vibefs_subvol_rec)) {
				((struct vibefs_subvol_rec *)(void *)rec)->sv_state =
				    (uint8_t)state;
				error = vibefs_bt_replace(&o->t, id, rec, size);
			} else if (error == 0)
				error = EBADMSG;
		}
		error = svt_close(o, error);
	}
	vibefs_mutex_unlock(&ix->ix_sv_lock);
out:
	if (o != NULL)
		vibefs_os_free(o, sizeof(*o));
	if (rec != NULL)
		vibefs_os_free(rec, VIBEFS_BT_RECORD_MAX);
	return error;
}

/* One entry of a directory: the first that is not "." or "..". */
struct firstent {
	int		found;
	vibefs_ino_t	ino;
	unsigned	type;
	unsigned	namelen;
	char		name[VIBEFS_NAME_MAX + 1];
};

static int
first_fn(void *arg, const struct vibefs_dirent_info *di)
{
	struct firstent *f = arg;

	if ((di->de_namelen == 1 && di->de_name[0] == '.') ||
	    (di->de_namelen == 2 && di->de_name[0] == '.' &&
	    di->de_name[1] == '.'))
		return 0;
	f->found = 1;
	f->ino = di->de_ino;
	f->type = di->de_type;
	f->namelen = di->de_namelen;
	memcpy(f->name, di->de_name, di->de_namelen);
	return 1;
}

/* The caller's way of holding a transaction open, when it has one. */
static void
hk_enter(const struct vibefs_subvol_hooks *h)
{
	if (h != NULL && h->sh_enter != NULL)
		h->sh_enter(h->sh_arg);
}

static void
hk_leave(const struct vibefs_subvol_hooks *h)
{
	if (h != NULL && h->sh_leave != NULL)
		h->sh_leave(h->sh_arg);
}

/*
 * One step of emptying the tree below root. The walk is at the directory
 * *curp: its first entry is a file, which goes; or a directory that is
 * empty, which goes; or a directory with something in it, where the walk
 * goes down. A directory with nothing left sends the walk up through the
 * parent number of its inode: there is no stack, so no limit to the depth.
 * *done is set when root has nothing left. root is held by the caller;
 * every other directory the walk is at is held by *curp.
 */
static int
empty_step(struct vibefs_ictx *ix, struct vibefs_ic *root,
    struct vibefs_ic **curp, struct firstent *fe, struct firstent *ce,
    int *done)
{
	struct vibefs_ic *cur = *curp, *child, *up;
	struct vibefs_iattr ia;
	int error, eof = 0;

	memset(fe, 0, sizeof(*fe));
	error = vibefs_dir_read(cur, 0, first_fn, fe, &eof);
	if (error != 0 && !(error == 1 && fe->found))
		return error;
	if (!fe->found) {
		if (cur == root) {
			*done = 1;
			return 0;
		}
		vibefs_ic_getattr(cur, &ia);
		if (ia.ia_parent == vibefs_ic_ino(cur))
			return EIO;
		error = vibefs_ic_get(ix, ia.ia_parent, &up);
		if (error != 0)
			return error;
		(void)vibefs_ic_put(cur);
		if (up == root) {
			(void)vibefs_ic_put(up);
			*curp = root;
		} else {
			*curp = up;
		}
		return 0;
	}
	if (fe->type != VIBEFS_DT_DIR)
		return vibefs_dir_unlink(cur, fe->name, fe->namelen);
	error = vibefs_dir_lookup(cur, fe->name, fe->namelen, &child);
	if (error != 0)
		return error;
	/*
	 * Down only into a directory that has this one as its parent: in a
	 * damaged tree an entry can lead back up, and this would not end.
	 */
	vibefs_ic_getattr(child, &ia);
	if (child == cur || child == root ||
	    ia.ia_parent != vibefs_ic_ino(cur)) {
		(void)vibefs_ic_put(child);
		return EBADMSG;
	}
	memset(ce, 0, sizeof(*ce));
	eof = 0;
	error = vibefs_dir_read(child, 0, first_fn, ce, &eof);
	if (error != 0 && !(error == 1 && ce->found)) {
		(void)vibefs_ic_put(child);
		return error;
	}
	if (!ce->found) {
		/* An empty directory: it goes. */
		(void)vibefs_ic_put(child);
		return vibefs_dir_rmdir(cur, fe->name, fe->namelen);
	}
	/* Down. */
	if (cur != root)
		(void)vibefs_ic_put(cur);
	*curp = child;
	return 0;
}

/* Takes everything out of the tree below root, but not root. */
static int
empty_tree(struct vibefs_ictx *ix, struct vibefs_ic *root,
    const struct vibefs_subvol_hooks *h)
{
	struct firstent *fe, *ce;
	struct vibefs_ic *cur = root;
	int error = 0, done = 0;

	fe = vibefs_os_alloc(sizeof(*fe));
	ce = vibefs_os_alloc(sizeof(*ce));
	if (fe == NULL || ce == NULL) {
		if (fe != NULL)
			vibefs_os_free(fe, sizeof(*fe));
		if (ce != NULL)
			vibefs_os_free(ce, sizeof(*ce));
		return ENOMEM;
	}
	/* One transaction for each step: the tree can be of any size. */
	while (!done && error == 0) {
		hk_enter(h);
		error = empty_step(ix, root, &cur, fe, ce, &done);
		hk_leave(h);
	}
	if (cur != root) {
		hk_enter(h);
		(void)vibefs_ic_put(cur);
		hk_leave(h);
	}
	vibefs_os_free(fe, sizeof(*fe));
	vibefs_os_free(ce, sizeof(*ce));
	return error;
}

/*
 * The inode that a record names as its root is the root of that subvolume:
 * a directory of it, whose parent is itself. Anything else (a record that a
 * flaw of the disk points at the wrong inode) is not emptied.
 */
static int
is_root_of(struct vibefs_ic *ic, const struct vibefs_subvol_info *si)
{
	struct vibefs_iattr ia;

	vibefs_ic_getattr(ic, &ia);
	return (ia.ia_mode & 0170000) == 0040000 && ia.ia_subvol == si->si_id &&
	    ia.ia_parent == si->si_root;
}

/* Everything of a subvolume that is "deleting": its tree, root and record. */
static int
purge_one(struct vibefs_ictx *ix, const struct vibefs_subvol_info *si,
    const struct vibefs_subvol_hooks *h)
{
	struct vibefs_ic *root;
	struct vibefs_iattr ia;
	int error, ok;

	hk_enter(h);
	error = vibefs_ic_get(ix, si->si_root, &root);
	ok = error == 0 && is_root_of(root, si);
	hk_leave(h);
	if (error == 0 && !ok) {
		(void)vibefs_ic_put(root);
		vibefs_os_log(VIBEFS_LOG_WARN, "subvolume %u: inode %llu is "
		    "not its root; the record goes, the inode stays",
		    (unsigned)si->si_id, (unsigned long long)si->si_root);
	} else if (error == 0) {
		error = empty_tree(ix, root, h);
		if (error == 0) {
			memset(&ia, 0, sizeof(ia));
			hk_enter(h);
			error = vibefs_ic_setattr(root, VIBEFS_IA_NLINK, &ia);
			hk_leave(h);
		}
		hk_enter(h);
		(void)vibefs_ic_put(root);
		hk_leave(h);
		if (error != 0)
			return error;
	} else if (error != ENOENT && error != EPERM && error != EINVAL) {
		return error;
	}
	/* A root that is gone already (a crash after it) is all right. */
	hk_enter(h);
	error = sv_record_change(ix, si->si_id, 0, 1);
	hk_leave(h);
	return error;
}

int
vibefs_subvol_purge_h(struct vibefs_ictx *ix,
    const struct vibefs_subvol_hooks *h)
{
	struct svsnap s;
	size_t i;
	int error = 0, e;

	if (ix->ix_alloc == NULL)
		return 0;
	hk_enter(h);
	e = snapshot(ix, &s);
	hk_leave(h);
	if (e != 0)
		return e;
	for (i = 0; i < s.n; i++)
		if (s.a[i].si_state == VIBEFS_SUBVOL_DELETING) {
			e = purge_one(ix, &s.a[i], h);
			if (e != 0 && error == 0)
				error = e;
		}
	svsnap_free(&s);
	return error;
}

int
vibefs_subvol_purge(struct vibefs_ictx *ix)
{
	return vibefs_subvol_purge_h(ix, NULL);
}

int
vibefs_subvol_delete_h(struct vibefs_ictx *ix, uint32_t id,
    const struct vibefs_subvol_hooks *h)
{
	struct svsnap s;
	size_t i;
	struct vibefs_subvol_info si;
	int error, found = 0;

	if (ix->ix_alloc == NULL)
		return EROFS;
	if (id == VIBEFS_SUBVOL_ROOT_ID)
		return EINVAL;
	hk_enter(h);
	error = snapshot(ix, &s);
	hk_leave(h);
	if (error != 0)
		return error;
	for (i = 0; i < s.n; i++)
		if (s.a[i].si_id == id) {
			si = s.a[i];
			found = 1;
		}
	svsnap_free(&s);
	if (!found)
		return ENOENT;
	if (si.si_state == VIBEFS_SUBVOL_ACTIVE) {
		hk_enter(h);
		error = sv_record_change(ix, id, VIBEFS_SUBVOL_DELETING, 0);
		hk_leave(h);
		if (error != 0)
			return error;
	}
	return purge_one(ix, &si, h);
}

int
vibefs_subvol_delete(struct vibefs_ictx *ix, uint32_t id)
{
	return vibefs_subvol_delete_h(ix, id, NULL);
}

int
vibefs_subvol_set_state(struct vibefs_ictx *ix, uint32_t id, int state)
{
	if (ix->ix_alloc == NULL)
		return EROFS;
	return sv_record_change(ix, id, state, 0);
}
