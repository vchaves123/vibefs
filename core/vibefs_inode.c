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
 * Inodes in memory: the table, references, attributes, creation,
 * deletion, and the orphan list. The data of files is in vibefs_file.c.
 * See vibefs_inode.h for the rules and the lock order.
 */

#include "vibefs_btree.h"
#include "vibefs_inode_priv.h"
#include "vibefs_meta.h"

#define UF_ALL	(VIBEFS_UF_NODUMP | VIBEFS_UF_IMMUTABLE | VIBEFS_UF_APPEND | \
		 VIBEFS_UF_OPAQUE | VIBEFS_SF_ARCHIVED | VIBEFS_SF_IMMUTABLE | \
		 VIBEFS_SF_APPEND)
#define NSEC_MAX	1000000000u

int
vibefs_ictx_create(struct vibefs_fs *fs, struct vibefs_cache *c,
    struct vibefs_alloc *a, struct vibefs_ictx **ixp)
{
	struct vibefs_ictx *ix;

	*ixp = NULL;
	ix = vibefs_os_alloc(sizeof(*ix));
	if (ix == NULL)
		return ENOMEM;
	ix->ix_fs = fs;
	ix->ix_cache = c;
	ix->ix_alloc = a;
	ix->ix_dpb = fs->fs_dpb;
	ix->ix_orphan_ino = vibefs_le64_get(&fs->fs_sb.sb_orphans);
	vibefs_mutex_init(&ix->ix_lock);
	vibefs_cond_init(&ix->ix_cv);
	vibefs_mutex_init(&ix->ix_orphan_lock);
	vibefs_mutex_init(&ix->ix_sv_lock);
	vibefs_rwlock_init(&ix->ix_nslock);
	*ixp = ix;
	return 0;
}

static struct vibefs_ic *
ic_new(struct vibefs_ictx *ix, vibefs_ino_t ino)
{
	struct vibefs_ic *ic;

	ic = vibefs_os_alloc(sizeof(*ic));
	if (ic == NULL)
		return NULL;
	ic->ic_ix = ix;
	ic->ic_num = ino;
	vibefs_mutex_init(&ic->ic_long);
	vibefs_rwlock_init(&ic->ic_io);
	vibefs_mutex_init(&ic->ic_lock);
	return ic;
}

static void
ic_free(struct vibefs_ic *ic)
{
	vibefs_mutex_destroy(&ic->ic_lock);
	vibefs_rwlock_destroy(&ic->ic_io);
	vibefs_mutex_destroy(&ic->ic_long);
	vibefs_prs_free(&ic->ic_pr);
	vibefs_os_free(ic, sizeof(*ic));
}

void
vibefs_ictx_destroy(struct vibefs_ictx *ix)
{
	struct vibefs_ic *ic, *next;
	unsigned i;

	for (i = 0; i < IC_BUCKETS; i++) {
		for (ic = ix->ix_tab[i]; ic != NULL; ic = next) {
			next = ic->ic_next;
			if (ic->ic_refs != 0 || ic->ic_dirty)
				vibefs_os_log(VIBEFS_LOG_WARN, "inode %#llx "
				    "dropped with %u references%s",
				    (unsigned long long)ic->ic_num,
				    ic->ic_refs, ic->ic_dirty ?
				    " and changes not written" : "");
			ic_free(ic);
		}
	}
	vibefs_rwlock_destroy(&ix->ix_nslock);
	vibefs_mutex_destroy(&ix->ix_orphan_lock);
	vibefs_mutex_destroy(&ix->ix_sv_lock);
	vibefs_cond_destroy(&ix->ix_cv);
	vibefs_mutex_destroy(&ix->ix_lock);
	vibefs_os_free(ix, sizeof(*ix));
}

uint32_t
vibefs_ictx_data_unit(const struct vibefs_ictx *ix)
{
	return ix->ix_dpb * VIBEFS_META_SIZE;
}

unsigned
vibefs_ictx_pending(struct vibefs_ictx *ix)
{
	unsigned n;

	vibefs_mutex_lock(&ix->ix_lock);
	n = ix->ix_npending;
	vibefs_mutex_unlock(&ix->ix_lock);
	return n;
}

unsigned
vibefs_ictx_count(struct vibefs_ictx *ix)
{
	unsigned n;

	vibefs_mutex_lock(&ix->ix_lock);
	n = ix->ix_count;
	vibefs_mutex_unlock(&ix->ix_lock);
	return n;
}

void
vibefs_ictx_set_alloc(struct vibefs_ictx *ix, struct vibefs_alloc *a)
{
	vibefs_mutex_lock(&ix->ix_lock);
	ix->ix_alloc = a;
	vibefs_mutex_unlock(&ix->ix_lock);
}

void
vibefs_ictx_set_gate(struct vibefs_ictx *ix,
    const struct vibefs_ictx_gate *gate, void *arg)
{
	ix->ix_gate = gate;
	ix->ix_gate_arg = arg;
}

void
vibefs_ic_long_enter(struct vibefs_ic *ic)
{
	vibefs_mutex_lock(&ic->ic_long);
}

void
vibefs_ic_long_leave(struct vibefs_ic *ic)
{
	vibefs_mutex_unlock(&ic->ic_long);
}

static unsigned
ic_hash(vibefs_ino_t ino)
{
	return (unsigned)((ino * 0x9e3779b97f4a7c15ull) >> 54);
}

/* ix_lock held. */
static void
ic_unlink_table(struct vibefs_ictx *ix, struct vibefs_ic *ic)
{
	struct vibefs_ic **pp;

	for (pp = &ix->ix_tab[ic_hash(ic->ic_num)]; *pp != NULL;
	    pp = &(*pp)->ic_next) {
		if (*pp == ic) {
			*pp = ic->ic_next;
			ix->ix_count--;
			if (ic->ic_dirty)
				ix->ix_ndirty--;
			return;
		}
	}
}

/*
 * Writes the copy in memory to the cache; ic_lock held. A failure
 * leaves it marked dirty, a success clears the mark.
 */
int
vibefs_ic_store(struct vibefs_ic *ic)
{
	struct vibefs_ictx *ix = ic->ic_ix;
	int error;

	error = vibefs_cache_write_inode(ix->ix_cache, ic->ic_num, &ic->ic_di);
	if (error != 0 && !ic->ic_dirty) {
		vibefs_mutex_lock(&ix->ix_lock);
		ic->ic_dirty = 1;
		ix->ix_ndirty++;
		vibefs_mutex_unlock(&ix->ix_lock);
	} else if (error == 0 && ic->ic_dirty) {
		vibefs_mutex_lock(&ix->ix_lock);
		ic->ic_dirty = 0;
		ix->ix_ndirty--;
		vibefs_mutex_unlock(&ix->ix_lock);
	}
	return error;
}

void
vibefs_ic_time_now(struct vibefs_time *t)
{
	struct vibefs_timespec ts;

	vibefs_os_realtime(&ts);
	if (ts.ts_nsec >= NSEC_MAX)
		ts.ts_nsec = NSEC_MAX - 1;
	vibefs_time_set(t, &ts);
}

/*
 * What a freshly read inode must look like to be used: a type with a
 * format that goes with it, and the counts of the data area within
 * range. Finer damage (an extent outside the regions) is found when the
 * data is used.
 */
static int
ic_validate(const struct vibefs_inode *di)
{
	uint16_t mode = vibefs_le16_get(&di->i_mode);
	uint32_t iflags = vibefs_le32_get(&di->i_iflags);
	uint64_t size = vibefs_le64_get(&di->i_size);
	const char *why;
	int fmt_ok;

	if (mode == 0)
		return ENOENT;
	if (iflags & VIBEFS_IF_SYSTEM)
		return EPERM;
	switch (mode & VIBEFS_S_IFMT) {
	case VIBEFS_S_IFREG:
	case VIBEFS_S_IFLNK:
		fmt_ok = di->i_format == VIBEFS_IFMT_INLINE ||
		    di->i_format == VIBEFS_IFMT_EXTENTS ||
		    di->i_format == VIBEFS_IFMT_EXTTREE;
		if (size > (uint64_t)INT64_MAX)
			return EBADMSG;
		break;
	case VIBEFS_S_IFDIR:
		fmt_ok = di->i_format == VIBEFS_IFMT_DIRINLINE ||
		    di->i_format == VIBEFS_IFMT_DIRTREE;
		break;
	case VIBEFS_S_IFCHR:
	case VIBEFS_S_IFBLK:
	case VIBEFS_S_IFIFO:
	case VIBEFS_S_IFSOCK:
		fmt_ok = di->i_format == VIBEFS_IFMT_NONE;
		break;
	default:
		return EBADMSG;
	}
	if (!fmt_ok)
		return EBADMSG;
	/* Sizes the system is told, and computes with. */
	if (vibefs_le64_get(&di->i_blocks) > VIBEFS_IBLOCKS_MAX ||
	    size > (uint64_t)INT64_MAX ||
	    ((mode & VIBEFS_S_IFMT) != VIBEFS_S_IFREG &&
	    (mode & VIBEFS_S_IFMT) != VIBEFS_S_IFDIR &&
	    (mode & VIBEFS_S_IFMT) != VIBEFS_S_IFLNK && size != 0))
		return EBADMSG;
	switch (di->i_format) {
	case VIBEFS_IFMT_INLINE:
		if (size > VIBEFS_INODE_DATA_SIZE)
			return EBADMSG;
		break;
	case VIBEFS_IFMT_EXTENTS:
		if (vibefs_le16_get(&di->i_u.ext.ie_count) >
		    VIBEFS_INO_EXTENTS_MAX)
			return EBADMSG;
		break;
	case VIBEFS_IFMT_EXTTREE:
	case VIBEFS_IFMT_DIRTREE:
		if (vibefs_bt_iroot_check(&di->i_u.root, &why) !=
		    VIBEFS_CHK_OK)
			return EBADMSG;
		break;
	case VIBEFS_IFMT_DIRINLINE:
		if (vibefs_le16_get(&di->i_u.dir.id_used) >
		    sizeof(di->i_u.dir.id_data))
			return EBADMSG;
		break;
	default:
		break;
	}
	return 0;
}

static int
ino_in_range(const struct vibefs_ictx *ix, vibefs_ino_t ino)
{
	vibefs_baddr_t addr;

	return vibefs_fs_ino_addr(ix->ix_fs, ino, &addr) == 0;
}

static int	orph_find(struct vibefs_ictx *ix, vibefs_ino_t ino,
		    uint32_t *op);

static int
ic_get_common(struct vibefs_ictx *ix, vibefs_ino_t ino, int check_gen,
    uint64_t gen, struct vibefs_ic **icp)
{
	struct vibefs_ic *ic, *nic = NULL;
	unsigned h = ic_hash(ino);
	int error, ask;
	uint32_t op;

	*icp = NULL;
	if (!ino_in_range(ix, ino))
		return EINVAL;
	/* By number: the flag that says so is on the disk. */
	if (ino >= VIBEFS_SINO_SPARE && ino <= VIBEFS_SINO_JOURNAL &&
	    ino != VIBEFS_SINO_ROOT)
		return EPERM;
	for (;;) {
		vibefs_mutex_lock(&ix->ix_lock);
		for (ic = ix->ix_tab[h]; ic != NULL; ic = ic->ic_next)
			if (ic->ic_num == ino)
				break;
		if (ic != NULL) {
			if (ic->ic_state != 0) {
				vibefs_cond_wait(&ix->ix_cv, &ix->ix_lock);
				vibefs_mutex_unlock(&ix->ix_lock);
				continue;
			}
			if (ic->ic_reclaim) {
				vibefs_mutex_unlock(&ix->ix_lock);
				if (nic != NULL)
					ic_free(nic);
				return ENOENT;
			}
			ic->ic_refs++;
			vibefs_mutex_unlock(&ix->ix_lock);
			if (nic != NULL)
				ic_free(nic);
			break;
		}
		if (nic == NULL) {
			vibefs_mutex_unlock(&ix->ix_lock);
			nic = ic_new(ix, ino);
			if (nic == NULL)
				return ENOMEM;
			continue;
		}
		ic = nic;
		nic = NULL;
		ic->ic_refs = 1;
		ic->ic_state = IC_LOADING;
		ic->ic_next = ix->ix_tab[h];
		ix->ix_tab[h] = ic;
		ix->ix_count++;
		ask = ix->ix_trec_left && ix->ix_alloc != NULL;
		vibefs_mutex_unlock(&ix->ix_lock);

		error = vibefs_cache_read_inode(ix->ix_cache, ino, &ic->ic_di);
		if (error == 0)
			error = ic_validate(&ic->ic_di);
		if (error == 0 && ask && (vibefs_le16_get(&ic->ic_di.i_mode) &
		    VIBEFS_S_IFMT) == VIBEFS_S_IFREG) {
			error = orph_find(ix, ino, &op);
			if (error == 0 && op == VIBEFS_ORPHAN_TRUNCATE)
				ic->ic_trec = 1;
			else if (error == ENOENT)
				error = 0;
		}
		vibefs_mutex_lock(&ix->ix_lock);
		if (error != 0)
			ic_unlink_table(ix, ic);
		else
			ic->ic_state = 0;
		vibefs_cond_broadcast(&ix->ix_cv);
		vibefs_mutex_unlock(&ix->ix_lock);
		if (error != 0) {
			ic_free(ic);
			return error;
		}
		break;
	}
	if (check_gen) {
		vibefs_mutex_lock(&ic->ic_lock);
		error = vibefs_le64_get(&ic->ic_di.i_gen) != gen ||
		    vibefs_le32_get(&ic->ic_di.i_nlink) == 0 ? ESTALE : 0;
		vibefs_mutex_unlock(&ic->ic_lock);
		if (error != 0) {
			(void)vibefs_ic_put(ic);
			return error;
		}
	}
	*icp = ic;
	return 0;
}

int
vibefs_ic_get(struct vibefs_ictx *ix, vibefs_ino_t ino, struct vibefs_ic **icp)
{
	return ic_get_common(ix, ino, 0, 0, icp);
}

int
vibefs_ic_get_gen(struct vibefs_ictx *ix, vibefs_ino_t ino, uint64_t gen,
    struct vibefs_ic **icp)
{
	return ic_get_common(ix, ino, 1, gen, icp);
}

void
vibefs_ic_ref(struct vibefs_ic *ic)
{
	struct vibefs_ictx *ix = ic->ic_ix;

	vibefs_mutex_lock(&ix->ix_lock);
	ic->ic_refs++;
	vibefs_mutex_unlock(&ix->ix_lock);
}

/*
 * Drops a reference that cannot be the last: the caller holds another. What
 * becomes of the inode is for its put to decide.
 */
void
vibefs_ic_unref(struct vibefs_ic *ic)
{
	struct vibefs_ictx *ix = ic->ic_ix;

	vibefs_mutex_lock(&ix->ix_lock);
	if (ic->ic_refs > 1)
		ic->ic_refs--;
	else
		vibefs_os_log(VIBEFS_LOG_ERR, "inode %#llx: more puts than "
		    "gets", (unsigned long long)ic->ic_num);
	vibefs_mutex_unlock(&ix->ix_lock);
}

vibefs_ino_t
vibefs_ic_ino(const struct vibefs_ic *ic)
{
	return ic->ic_num;
}

/*
 * What the last put may dirty for the blocks of the file: the rest of
 * VIBEFS_TXN_SMALL is for the inode, the orphan list, and the change of a
 * directory in the same transaction.
 */
#define PUT_BUDGET	40u

/*
 * Deletes a file with no references and no links: its data, then its
 * inode, then its orphan record. If something fails the file is put in
 * the orphan list (if it is not there) so that a later mount tries
 * again. *more: not all of the data went; the file is in the orphan list,
 * in the same transaction as what went.
 */
static int
ic_delete(struct vibefs_ic *ic, int *more)
{
	struct vibefs_ictx *ix = ic->ic_ix;
	int error, e;

	vibefs_mutex_lock(&ic->ic_lock);
	error = vibefs_file_free_step(ic, PUT_BUDGET, more);
	if (error == 0 && *more) {
		if (!ic->ic_orphan) {
			e = vibefs_orphan_set(ix, ic->ic_num,
			    VIBEFS_ORPHAN_DELETE, 0);
			if (e == 0)
				ic->ic_orphan = 1;
			else
				vibefs_os_log(VIBEFS_LOG_WARN, "inode %#llx: "
				    "not in the orphan list (errno %d): a "
				    "crash before it is freed leaks it",
				    (unsigned long long)ic->ic_num, e);
		}
		vibefs_mutex_unlock(&ic->ic_lock);
		return 0;
	}
	vibefs_mutex_unlock(&ic->ic_lock);
	if (error == 0)
		error = vibefs_alloc_free_inode(ix->ix_alloc, ic->ic_num);
	if (error != 0) {
		vibefs_os_log(VIBEFS_LOG_ERR, "inode %#llx: delete failed "
		    "(errno %d); left for the next mount",
		    (unsigned long long)ic->ic_num, error);
		if (!ic->ic_orphan)
			(void)vibefs_orphan_set(ix, ic->ic_num,
			    VIBEFS_ORPHAN_DELETE, 0);
		return error;
	}
	if (ic->ic_orphan || ic->ic_trec) {
		e = vibefs_orphan_del(ix, ic->ic_num);
		if (e != 0)
			vibefs_os_log(VIBEFS_LOG_WARN, "inode %#llx: orphan "
			    "record not removed (errno %d)",
			    (unsigned long long)ic->ic_num, e);
	}
	return 0;
}

/* ix_lock held. */
static void
reclaim_add(struct vibefs_ictx *ix, struct vibefs_ic *ic)
{
	struct vibefs_ic **pp;

	for (pp = &ix->ix_reclaim; *pp != NULL; pp = &(*pp)->ic_rnext)
		;
	*pp = ic;
	ic->ic_rnext = NULL;
	ic->ic_rseq = ++ix->ix_rseq;
	ic->ic_rowner = vibefs_thread_self();
}

/*
 * The first of the deleted files that upto asks for and nobody is working
 * on. *busy: there are others, being worked on. ix_lock held.
 */
static struct vibefs_ic *
reclaim_find(struct vibefs_ictx *ix, uint64_t upto, int *busy)
{
	uintptr_t self = vibefs_thread_self();
	struct vibefs_ic *ic;

	*busy = 0;
	for (ic = ix->ix_reclaim; ic != NULL; ic = ic->ic_rnext) {
		if (upto == VIBEFS_RECLAIM_MINE ? ic->ic_rowner != self :
		    ic->ic_rseq > upto)
			continue;
		if (!ic->ic_rbusy)
			return ic;
		*busy = 1;
	}
	return NULL;
}

int
vibefs_ic_put(struct vibefs_ic *ic)
{
	struct vibefs_ictx *ix = ic->ic_ix;
	int error = 0, del, tried = 0, listed = 0, more = 0;

	/*
	 * The last reference is kept while the inode is written, and
	 * dropped in the same ix_lock section that decides what becomes
	 * of the inode: another thread may get it (and put it) in
	 * between, so nothing is touched after the reference is gone,
	 * except when this thread has marked the inode as dying (then
	 * ic_get_common waits and nobody else can free it).
	 *
	 * A reference dropped while others remain, on a file with no
	 * links, puts the file in the orphan list first (once): whoever
	 * holds it now may be the one that deletes it, and a crash before
	 * that must not leak it. A read-only mount never changes a file,
	 * deleted or not: the last put just forgets it.
	 */
	for (;;) {
		vibefs_mutex_lock(&ix->ix_lock);
		if (ic->ic_refs == 0) {
			vibefs_mutex_unlock(&ix->ix_lock);
			vibefs_os_log(VIBEFS_LOG_ERR, "inode %#llx: more "
			    "puts than gets", (unsigned long long)ic->ic_num);
			return EINVAL;
		}
		if (ic->ic_refs > 1) {
			if (!listed && ix->ix_alloc != NULL) {
				vibefs_mutex_unlock(&ix->ix_lock);
				vibefs_mutex_lock(&ic->ic_lock);
				if (vibefs_le32_get(&ic->ic_di.i_nlink) == 0 &&
				    !ic->ic_orphan) {
					error = vibefs_orphan_set(ix, ic->ic_num,
					    VIBEFS_ORPHAN_DELETE, 0);
					if (error == 0)
						ic->ic_orphan = 1;
				}
				vibefs_mutex_unlock(&ic->ic_lock);
				listed = 1;
				continue;
			}
			ic->ic_refs--;
			vibefs_mutex_unlock(&ix->ix_lock);
			return error;
		}
		del = ix->ix_alloc != NULL &&
		    vibefs_le32_get(&ic->ic_di.i_nlink) == 0 &&
		    !ic->ic_nodel;
		if (!del && !tried && ic->ic_dirty) {
			vibefs_mutex_unlock(&ix->ix_lock);
			vibefs_mutex_lock(&ic->ic_lock);
			if (ic->ic_dirty)
				(void)vibefs_ic_store(ic);
			vibefs_mutex_unlock(&ic->ic_lock);
			tried = 1;	/* a failure stays dirty, for flush */
			continue;
		}
		break;
	}
	ic->ic_refs = 0;
	if (del) {
		ic->ic_state |= IC_DYING;
		vibefs_mutex_unlock(&ix->ix_lock);
		error = ic_delete(ic, &more);
		vibefs_mutex_lock(&ix->ix_lock);
		if (more) {
			ic->ic_state &= ~IC_DYING;
			ic->ic_refs = 1;
			ic->ic_reclaim = 1;
			reclaim_add(ix, ic);
			vibefs_cond_broadcast(&ix->ix_cv);
			vibefs_mutex_unlock(&ix->ix_lock);
			return 0;
		}
		ic_unlink_table(ix, ic);
		vibefs_cond_broadcast(&ix->ix_cv);
		vibefs_mutex_unlock(&ix->ix_lock);
		ic_free(ic);
		return error;
	}
	if (ic->ic_trec)
		ix->ix_trec_left = 1;
	if ((!ic->ic_dirty || ic->ic_nodel) && ic->ic_state == 0) {
		ic_unlink_table(ix, ic);
		vibefs_mutex_unlock(&ix->ix_lock);
		ic_free(ic);
		return 0;
	}
	vibefs_mutex_unlock(&ix->ix_lock);
	return 0;
}

uint64_t
vibefs_ictx_reclaim_last(struct vibefs_ictx *ix)
{
	const struct vibefs_ic *ic;
	uint64_t last = 0;

	vibefs_mutex_lock(&ix->ix_lock);
	for (ic = ix->ix_reclaim; ic != NULL; ic = ic->ic_rnext)
		last = ic->ic_rseq;
	vibefs_mutex_unlock(&ix->ix_lock);
	return last;
}

int
vibefs_ictx_reclaim_next(struct vibefs_ictx *ix, uint64_t upto)
{
	const struct vibefs_ic *ic;
	int busy;

	vibefs_mutex_lock(&ix->ix_lock);
	while ((ic = reclaim_find(ix, upto, &busy)) == NULL && busy)
		vibefs_cond_wait(&ix->ix_cv, &ix->ix_lock);
	vibefs_mutex_unlock(&ix->ix_lock);
	return ic != NULL;
}

int
vibefs_ictx_reclaim_step(struct vibefs_ictx *ix, uint64_t upto, int giveup)
{
	struct vibefs_ic *ic, **pp;
	int error = 0, more = 0, busy;

	vibefs_mutex_lock(&ix->ix_lock);
	ic = reclaim_find(ix, upto, &busy);
	if (ic != NULL)
		ic->ic_rbusy = 1;
	vibefs_mutex_unlock(&ix->ix_lock);
	if (ic == NULL)
		return 0;
	if (giveup || ix->ix_alloc == NULL)
		error = EROFS;
	else {
		vibefs_mutex_lock(&ic->ic_lock);
		error = vibefs_file_free_step(ic, 0, &more);
		vibefs_mutex_unlock(&ic->ic_lock);
	}
	vibefs_mutex_lock(&ix->ix_lock);
	ic->ic_rbusy = 0;
	vibefs_cond_broadcast(&ix->ix_cv);
	if (error == 0 && more) {
		vibefs_mutex_unlock(&ix->ix_lock);
		return 0;
	}
	for (pp = &ix->ix_reclaim; *pp != ic; pp = &(*pp)->ic_rnext)
		;
	*pp = ic->ic_rnext;
	/* Nobody can have got it: the put is the last, and finds no data. */
	ic->ic_reclaim = 0;
	ic->ic_nodel = error != 0;
	vibefs_mutex_unlock(&ix->ix_lock);
	if (error != 0)
		vibefs_os_log(VIBEFS_LOG_WARN, "inode %#llx: deleted, but its "
		    "blocks are left for the next mount (errno %d)",
		    (unsigned long long)ic->ic_num, error);
	more = vibefs_ic_put(ic);
	return error != 0 ? error : more;
}

int
vibefs_ictx_reclaim(struct vibefs_ictx *ix)
{
	int error, first = 0;

	while (vibefs_ictx_reclaim_next(ix, VIBEFS_RECLAIM_ALL)) {
		if (ix->ix_gate != NULL)
			ix->ix_gate->ig_enter_room(ix->ix_gate_arg);
		error = vibefs_ictx_reclaim_step(ix, VIBEFS_RECLAIM_ALL, 0);
		if (ix->ix_gate != NULL)
			ix->ix_gate->ig_leave(ix->ix_gate_arg);
		if (first == 0)
			first = error;
	}
	return first;
}

int
vibefs_ictx_flush(struct vibefs_ictx *ix)
{
	struct vibefs_ic **list;
	struct vibefs_ic *ic;
	unsigned n, cap, i, k;
	int error = 0, e;

	vibefs_mutex_lock(&ix->ix_lock);
	cap = ix->ix_ndirty;
	vibefs_mutex_unlock(&ix->ix_lock);
	if (cap == 0)
		return 0;
	cap += 16;
	list = vibefs_os_alloc(cap * sizeof(*list));
	if (list == NULL)
		return ENOMEM;
	n = 0;
	vibefs_mutex_lock(&ix->ix_lock);
	for (i = 0; i < IC_BUCKETS && n < cap; i++) {
		for (ic = ix->ix_tab[i]; ic != NULL && n < cap;
		    ic = ic->ic_next) {
			if (ic->ic_dirty && ic->ic_state == 0) {
				ic->ic_refs++;
				list[n++] = ic;
			}
		}
	}
	vibefs_mutex_unlock(&ix->ix_lock);
	for (k = 0; k < n; k++) {
		ic = list[k];
		/* The put may be the last one and delete the file. */
		if (ix->ix_gate != NULL)
			ix->ix_gate->ig_enter(ix->ix_gate_arg);
		vibefs_mutex_lock(&ic->ic_lock);
		e = ic->ic_dirty ? vibefs_ic_store(ic) : 0;
		vibefs_mutex_unlock(&ic->ic_lock);
		if (e != 0 && error == 0)
			error = e;
		e = vibefs_ic_put(ic);
		if (e != 0 && error == 0)
			error = e;
		if (ix->ix_gate != NULL)
			ix->ix_gate->ig_leave(ix->ix_gate_arg);
	}
	/* Those of them that are big: nobody else would free the rest. */
	while (vibefs_ictx_reclaim_next(ix, VIBEFS_RECLAIM_MINE)) {
		if (ix->ix_gate != NULL)
			ix->ix_gate->ig_enter(ix->ix_gate_arg);
		e = vibefs_ictx_reclaim_step(ix, VIBEFS_RECLAIM_MINE, 0);
		if (e != 0 && error == 0)
			error = e;
		if (ix->ix_gate != NULL)
			ix->ix_gate->ig_leave(ix->ix_gate_arg);
	}
	vibefs_os_free(list, cap * sizeof(*list));
	return error;
}

int
vibefs_ic_create(struct vibefs_ictx *ix, const struct vibefs_icreate *cr,
    struct vibefs_ic **icp)
{
	struct vibefs_inode di;
	struct vibefs_ic *ic, *o;
	vibefs_ino_t ino;
	uint16_t type = cr->cr_mode & VIBEFS_S_IFMT;
	unsigned h;
	int error;

	*icp = NULL;
	if (ix->ix_alloc == NULL)
		return EROFS;
	if ((cr->cr_flags & ~UF_ALL) != 0 || (cr->cr_iflags &
	    ~VIBEFS_IF_CIO) != 0)
		return EINVAL;
	if (type != VIBEFS_S_IFCHR && type != VIBEFS_S_IFBLK &&
	    (cr->cr_rdev_major != 0 || cr->cr_rdev_minor != 0))
		return EINVAL;
	switch (type) {
	case VIBEFS_S_IFREG:
	case VIBEFS_S_IFLNK:
	case VIBEFS_S_IFDIR:
	case VIBEFS_S_IFCHR:
	case VIBEFS_S_IFBLK:
	case VIBEFS_S_IFIFO:
	case VIBEFS_S_IFSOCK:
		break;
	default:
		return EINVAL;
	}
	ic = ic_new(ix, 0);
	if (ic == NULL)
		return ENOMEM;
	error = vibefs_alloc_inode(ix->ix_alloc, cr->cr_near, &di);
	if (error != 0) {
		ic_free(ic);
		return error;
	}
	ino = vibefs_le64_get(&di.i_ino);
	/*
	 * The entry goes into the table, still loading, before the inode
	 * is made visible in the cache: a thread that gets the number in
	 * the meantime (a stale handle) waits for this create instead of
	 * loading its own copy of the new inode, whose last put would
	 * delete it. The number may be in the table already: the file
	 * that had it is being deleted (its inode is free before its entry
	 * leaves). Wait for that to finish.
	 */
	ic->ic_num = ino;
	ic->ic_refs = 1;
	ic->ic_state = IC_LOADING;
	h = ic_hash(ino);
	for (;;) {
		vibefs_mutex_lock(&ix->ix_lock);
		for (o = ix->ix_tab[h]; o != NULL; o = o->ic_next)
			if (o->ic_num == ino)
				break;
		if (o == NULL) {
			ic->ic_next = ix->ix_tab[h];
			ix->ix_tab[h] = ic;
			ix->ix_count++;
			vibefs_mutex_unlock(&ix->ix_lock);
			break;
		}
		if (o->ic_state != 0) {
			vibefs_cond_wait(&ix->ix_cv, &ix->ix_lock);
			vibefs_mutex_unlock(&ix->ix_lock);
			continue;
		}
		vibefs_mutex_unlock(&ix->ix_lock);
		/* A free inode that is in memory: a bug somewhere. */
		vibefs_os_log(VIBEFS_LOG_ERR, "inode %#llx allocated while in "
		    "memory", (unsigned long long)ino);
		(void)vibefs_alloc_free_inode(ix->ix_alloc, ino);
		ic_free(ic);
		return EIO;
	}
	vibefs_le16_set(&di.i_mode, cr->cr_mode);
	di.i_format = type == VIBEFS_S_IFDIR ? VIBEFS_IFMT_DIRINLINE :
	    type == VIBEFS_S_IFREG || type == VIBEFS_S_IFLNK ?
	    VIBEFS_IFMT_INLINE : VIBEFS_IFMT_NONE;
	vibefs_le32_set(&di.i_flags, cr->cr_flags);
	vibefs_le32_set(&di.i_uid, cr->cr_uid);
	vibefs_le32_set(&di.i_gid, cr->cr_gid);
	vibefs_le32_set(&di.i_nlink, cr->cr_nlink);
	vibefs_le32_set(&di.i_iflags, cr->cr_iflags);
	vibefs_ic_time_now(&di.i_atime);
	di.i_mtime = di.i_ctime = di.i_btime = di.i_atime;
	vibefs_le32_set(&di.i_rdev_major, cr->cr_rdev_major);
	vibefs_le32_set(&di.i_rdev_minor, cr->cr_rdev_minor);
	vibefs_le64_set(&di.i_parent, cr->cr_parent);
	vibefs_le32_set(&di.i_subvol, cr->cr_subvol);
	error = vibefs_cache_write_inode(ix->ix_cache, ino, &di);
	if (error != 0) {
		/* Nothing was written: the inode can go back without I/O. */
		vibefs_mutex_lock(&ix->ix_lock);
		ic_unlink_table(ix, ic);
		vibefs_cond_broadcast(&ix->ix_cv);
		vibefs_mutex_unlock(&ix->ix_lock);
		(void)vibefs_alloc_abandon_inode(ix->ix_alloc, ino);
		ic_free(ic);
		return error;
	}
	ic->ic_di = di;
	vibefs_mutex_lock(&ix->ix_lock);
	ic->ic_state = 0;
	vibefs_cond_broadcast(&ix->ix_cv);
	vibefs_mutex_unlock(&ix->ix_lock);
	*icp = ic;
	return 0;
}

static void
time_get(const struct vibefs_time *t, struct vibefs_timespec *ts)
{
	ts->ts_sec = vibefs_les64_get(&t->t_sec);
	ts->ts_nsec = vibefs_le32_get(&t->t_nsec);
}

/* ic_lock held. */
void
vibefs_ic_getattr_locked(struct vibefs_ic *ic, struct vibefs_iattr *a)
{
	const struct vibefs_inode *di = &ic->ic_di;

	memset(a, 0, sizeof(*a));
	a->ia_ino = ic->ic_num;
	a->ia_gen = vibefs_le64_get(&di->i_gen);
	a->ia_version = vibefs_le64_get(&di->i_version);
	a->ia_mode = vibefs_le16_get(&di->i_mode);
	a->ia_format = di->i_format;
	a->ia_flags = vibefs_le32_get(&di->i_flags);
	a->ia_iflags = vibefs_le32_get(&di->i_iflags);
	a->ia_uid = vibefs_le32_get(&di->i_uid);
	a->ia_gid = vibefs_le32_get(&di->i_gid);
	a->ia_nlink = vibefs_le32_get(&di->i_nlink);
	a->ia_size = vibefs_ic_size(ic);
	a->ia_blocks = vibefs_le64_get(&di->i_blocks);
	time_get(&di->i_atime, &a->ia_atime);
	time_get(&di->i_mtime, &a->ia_mtime);
	time_get(&di->i_ctime, &a->ia_ctime);
	time_get(&di->i_btime, &a->ia_btime);
	a->ia_rdev_major = vibefs_le32_get(&di->i_rdev_major);
	a->ia_rdev_minor = vibefs_le32_get(&di->i_rdev_minor);
	a->ia_parent = vibefs_le64_get(&di->i_parent);
	a->ia_subvol = vibefs_le32_get(&di->i_subvol);
}

void
vibefs_ic_getperm(struct vibefs_ic *ic, struct vibefs_iattr *a)
{
	const struct vibefs_inode *di = &ic->ic_di;

	memset(a, 0, sizeof(*a));
	vibefs_mutex_lock(&ic->ic_lock);
	a->ia_mode = vibefs_le16_get(&di->i_mode);
	a->ia_flags = vibefs_le32_get(&di->i_flags);
	a->ia_uid = vibefs_le32_get(&di->i_uid);
	a->ia_gid = vibefs_le32_get(&di->i_gid);
	vibefs_mutex_unlock(&ic->ic_lock);
}

uint32_t
vibefs_ic_nlink(struct vibefs_ic *ic)
{
	uint32_t n;

	vibefs_mutex_lock(&ic->ic_lock);
	n = vibefs_le32_get(&ic->ic_di.i_nlink);
	vibefs_mutex_unlock(&ic->ic_lock);
	return n;
}

void
vibefs_ic_getattr(struct vibefs_ic *ic, struct vibefs_iattr *a)
{
	vibefs_mutex_lock(&ic->ic_lock);
	vibefs_ic_getattr_locked(ic, a);
	vibefs_mutex_unlock(&ic->ic_lock);
}

/* ic_lock held, mount writable. */
int
vibefs_ic_setattr_locked(struct vibefs_ic *ic, unsigned mask,
    const struct vibefs_iattr *a)
{
	struct vibefs_inode *di = &ic->ic_di;
	uint16_t type;
	uint32_t iflags;

	if ((mask & VIBEFS_IA_FLAGS) && (a->ia_flags & ~UF_ALL) != 0)
		return EINVAL;
	if ((mask & VIBEFS_IA_IFLAGS) && (a->ia_iflags & ~VIBEFS_IF_CIO) != 0)
		return EINVAL;
	if (((mask & VIBEFS_IA_ATIME) && a->ia_atime.ts_nsec >= NSEC_MAX) ||
	    ((mask & VIBEFS_IA_MTIME) && a->ia_mtime.ts_nsec >= NSEC_MAX) ||
	    ((mask & VIBEFS_IA_BTIME) && a->ia_btime.ts_nsec >= NSEC_MAX))
		return EINVAL;
	type = vibefs_le16_get(&di->i_mode) & VIBEFS_S_IFMT;
	if ((mask & VIBEFS_IA_RDEV) && type != VIBEFS_S_IFCHR &&
	    type != VIBEFS_S_IFBLK)
		return EINVAL;
	if (mask & VIBEFS_IA_MODE)
		vibefs_le16_set(&di->i_mode, (uint16_t)(type |
		    (a->ia_mode & VIBEFS_S_PERMS)));
	if (mask & VIBEFS_IA_UID)
		vibefs_le32_set(&di->i_uid, a->ia_uid);
	if (mask & VIBEFS_IA_GID)
		vibefs_le32_set(&di->i_gid, a->ia_gid);
	if (mask & VIBEFS_IA_FLAGS)
		vibefs_le32_set(&di->i_flags, a->ia_flags);
	if (mask & VIBEFS_IA_IFLAGS) {
		iflags = vibefs_le32_get(&di->i_iflags);
		vibefs_le32_set(&di->i_iflags, (iflags & ~VIBEFS_IF_CIO) |
		    (a->ia_iflags & VIBEFS_IF_CIO));
	}
	if (mask & VIBEFS_IA_NLINK)
		vibefs_le32_set(&di->i_nlink, a->ia_nlink);
	if (mask & VIBEFS_IA_ATIME)
		vibefs_time_set(&di->i_atime, &a->ia_atime);
	if (mask & VIBEFS_IA_MTIME)
		vibefs_time_set(&di->i_mtime, &a->ia_mtime);
	if (mask & VIBEFS_IA_BTIME)
		vibefs_time_set(&di->i_btime, &a->ia_btime);
	if (mask & VIBEFS_IA_PARENT)
		vibefs_le64_set(&di->i_parent, a->ia_parent);
	if (mask & VIBEFS_IA_SUBVOL)
		vibefs_le32_set(&di->i_subvol, a->ia_subvol);
	if (mask & VIBEFS_IA_RDEV) {
		vibefs_le32_set(&di->i_rdev_major, a->ia_rdev_major);
		vibefs_le32_set(&di->i_rdev_minor, a->ia_rdev_minor);
	}
	vibefs_ic_time_now(&di->i_ctime);
	return vibefs_ic_store(ic);
}

int
vibefs_ic_setattr(struct vibefs_ic *ic, unsigned mask,
    const struct vibefs_iattr *a)
{
	int error;

	if (ic->ic_ix->ix_alloc == NULL)
		return EROFS;
	vibefs_mutex_lock(&ic->ic_lock);
	error = vibefs_ic_setattr_locked(ic, mask, a);
	vibefs_mutex_unlock(&ic->ic_lock);
	return error;
}

int
vibefs_ic_modify(struct vibefs_ic *ic, vibefs_ic_modify_fn fn, void *arg)
{
	struct vibefs_iattr cur, next;
	unsigned mask = 0;
	int error;

	if (ic->ic_ix->ix_alloc == NULL)
		return EROFS;
	vibefs_mutex_lock(&ic->ic_lock);
	vibefs_ic_getattr_locked(ic, &cur);
	next = cur;
	error = fn(arg, &cur, &mask, &next);
	if (error == 0 && mask != 0)
		error = vibefs_ic_setattr_locked(ic, mask, &next);
	vibefs_mutex_unlock(&ic->ic_lock);
	return error;
}

int
vibefs_ic_touch(struct vibefs_ic *ic, unsigned which)
{
	struct vibefs_inode *di = &ic->ic_di;
	int error;

	if (ic->ic_ix->ix_alloc == NULL)
		return EROFS;
	vibefs_mutex_lock(&ic->ic_lock);
	if (which & VIBEFS_IC_ATIME)
		vibefs_ic_time_now(&di->i_atime);
	if (which & VIBEFS_IC_MTIME)
		vibefs_ic_time_now(&di->i_mtime);
	if (which & VIBEFS_IC_CTIME)
		vibefs_ic_time_now(&di->i_ctime);
	error = vibefs_ic_store(ic);
	vibefs_mutex_unlock(&ic->ic_lock);
	return error;
}

/*
 * The orphan list. Its inode is a system inode that is read and written
 * through the cache, not through vibefs_ic: nothing else uses it. The
 * tree frees its nodes into a hold that is released after the inode, with
 * the new root, is in the cache. The inode and the tree (ix_orphan_di
 * and ix_orphan_ot) belong to whoever holds ix_orphan_lock.
 */
static int
ot_alloc(void *arg, vibefs_baddr_t hint, vibefs_baddr_t *addr)
{
	struct vibefs_otree *o = arg;
	int error;

	error = vibefs_alloc_bt_alloc(o->ot_ix->ix_alloc, hint, addr);
	if (error == 0)
		o->ot_alloc++;
	return error;
}

static void
ot_free(void *arg, vibefs_baddr_t addr)
{
	struct vibefs_otree *o = arg;

	if (!o->ot_releasing)
		o->ot_freed++;
	vibefs_alloc_bt_free(o->ot_ix->ix_alloc, addr);
}

/* ix_orphan_lock held; reads the orphan inode and sets up the tree. */
static int
ot_open(struct vibefs_ictx *ix, struct vibefs_otree *o,
    struct vibefs_inode *oi)
{
	const char *why;
	int error;

	if (ix->ix_orphan_ino == 0)
		return EBADMSG;
	error = vibefs_cache_read_inode(ix->ix_cache, ix->ix_orphan_ino, oi);
	if (error != 0)
		return error;
	if (oi->i_format != VIBEFS_IFMT_SYSTREE ||
	    vibefs_bt_iroot_check(&oi->i_u.root, &why) != VIBEFS_CHK_OK)
		return EBADMSG;
	memset(o, 0, sizeof(*o));
	o->ot_ix = ix;
	vibefs_cache_store_init(&o->ot_st, ix->ix_cache, ot_alloc, ot_free, o);
	o->ot_st.cs_defer = 1;
	o->ot_t.bt_store = &o->ot_st.cs_store;
	o->ot_t.bt_meta = &ix->ix_fs->fs_meta;
	o->ot_t.bt_owner = ix->ix_orphan_ino;
	o->ot_t.bt_type = VIBEFS_T_ORPHANS;
	o->ot_t.bt_iroot = &oi->i_u.root;
	return 0;
}

#define OT_SET	0
#define OT_DEL	1

/* One change of the list. ENOENT: no such record (delete). */
static int
orph_change(struct vibefs_ictx *ix, int what, vibefs_ino_t ino, uint32_t op,
    uint64_t arg)
{
	struct vibefs_inode *oi = &ix->ix_orphan_di;
	struct vibefs_otree *o = &ix->ix_orphan_ot;
	struct vibefs_orphan_rec rec;
	uint64_t blocks, old, gone;
	int error, werr;

	if (ix->ix_alloc == NULL)
		return EROFS;
	vibefs_mutex_lock(&ix->ix_orphan_lock);
	error = ot_open(ix, o, oi);
	if (error != 0)
		goto out;
	if (what == OT_SET) {
		memset(&rec, 0, sizeof(rec));
		vibefs_le32_set(&rec.or_op, op);
		vibefs_le64_set(&rec.or_arg, arg);
		error = vibefs_bt_insert(&o->ot_t, ino, &rec, sizeof(rec));
		if (error == EEXIST)
			error = vibefs_bt_replace(&o->ot_t, ino, &rec,
			    sizeof(rec));
	} else
		error = vibefs_bt_delete(&o->ot_t, ino);

	/* The inode follows the tree whether or not the change finished. */
	old = vibefs_le64_get(&oi->i_blocks);
	gone = (uint64_t)o->ot_freed + o->ot_st.cs_nheld;
	blocks = old + o->ot_alloc;
	if (gone > blocks) {
		vibefs_os_log(VIBEFS_LOG_ERR, "orphan list frees more nodes "
		    "than it has");
		blocks = 0;
	} else
		blocks -= gone;
	if (o->ot_t.bt_dirty || blocks != old) {
		vibefs_le64_set(&oi->i_blocks, blocks);
		werr = vibefs_cache_write_inode(ix->ix_cache,
		    ix->ix_orphan_ino, oi);
		if (werr != 0) {
			/* Something may still point to the held nodes. */
			if (o->ot_st.cs_nheld > 0)
				vibefs_os_log(VIBEFS_LOG_ERR, "orphan list: %u "
				    "nodes leaked", o->ot_st.cs_nheld);
			o->ot_st.cs_nheld = 0;
			if (error == 0 || error == ENOENT)
				error = werr;
		}
	}
	o->ot_releasing = 1;
	vibefs_cache_store_release(&o->ot_st);
out:
	vibefs_mutex_unlock(&ix->ix_orphan_lock);
	return error;
}

int
vibefs_orphan_set(struct vibefs_ictx *ix, vibefs_ino_t ino, uint32_t op,
    uint64_t arg)
{
	return orph_change(ix, OT_SET, ino, op, arg);
}

int
vibefs_orphan_del(struct vibefs_ictx *ix, vibefs_ino_t ino)
{
	return orph_change(ix, OT_DEL, ino, 0, 0);
}

/* What the record of an inode says. ENOENT: none. */
static int
orph_find(struct vibefs_ictx *ix, vibefs_ino_t ino, uint32_t *op)
{
	struct vibefs_inode *oi = &ix->ix_orphan_di;
	struct vibefs_otree *o = &ix->ix_orphan_ot;
	struct vibefs_orphan_rec rec;
	uint64_t found;
	unsigned size;
	int error;

	memset(&rec, 0, sizeof(rec));
	vibefs_mutex_lock(&ix->ix_orphan_lock);
	error = ot_open(ix, o, oi);
	if (error == 0)
		error = vibefs_bt_find_cap(&o->ot_t, ino, VIBEFS_BT_EXACT,
		    &found, &rec, sizeof(rec), &size);
	vibefs_mutex_unlock(&ix->ix_orphan_lock);
	*op = vibefs_le32_get(&rec.or_op);
	return error;
}

int
vibefs_ic_orphan(struct vibefs_ic *ic)
{
	int error = 0;

	if (ic->ic_ix->ix_alloc == NULL)
		return EROFS;
	vibefs_mutex_lock(&ic->ic_lock);
	if (vibefs_le32_get(&ic->ic_di.i_nlink) != 0)
		error = EINVAL;
	else if (!ic->ic_orphan) {
		error = vibefs_orphan_set(ic->ic_ix, ic->ic_num,
		    VIBEFS_ORPHAN_DELETE, 0);
		if (error == 0)
			ic->ic_orphan = 1;
	}
	vibefs_mutex_unlock(&ic->ic_lock);
	return error;
}

/* The records of the list, copied. */
struct osnap {
	struct vibefs_orphan_info *os_a;
	size_t		os_n, os_cap;
	int		os_error;
};

static int
os_collect(void *arg, uint64_t key, const uint8_t *rec, unsigned size)
{
	struct osnap *s = arg;
	struct vibefs_orphan_rec r;
	struct vibefs_orphan_info *na;
	size_t ncap;

	if (size != sizeof(r)) {
		vibefs_os_log(VIBEFS_LOG_WARN, "orphan %#llx: record of %u "
		    "bytes ignored", (unsigned long long)key, size);
		return 0;
	}
	if (s->os_n == s->os_cap) {
		ncap = s->os_cap == 0 ? 16 : s->os_cap * 2;
		na = vibefs_os_alloc(ncap * sizeof(*na));
		if (na == NULL) {
			s->os_error = ENOMEM;
			return 1;
		}
		if (s->os_a != NULL) {
			memcpy(na, s->os_a, s->os_n * sizeof(*na));
			vibefs_os_free(s->os_a, s->os_cap * sizeof(*na));
		}
		s->os_a = na;
		s->os_cap = ncap;
	}
	memcpy(&r, rec, sizeof(r));
	s->os_a[s->os_n].oi_ino = key;
	s->os_a[s->os_n].oi_op = vibefs_le32_get(&r.or_op);
	s->os_a[s->os_n].oi_arg = vibefs_le64_get(&r.or_arg);
	s->os_n++;
	return 0;
}

static void
osnap_free(struct osnap *s)
{
	if (s->os_a != NULL)
		vibefs_os_free(s->os_a, s->os_cap * sizeof(*s->os_a));
	s->os_a = NULL;
	s->os_n = s->os_cap = 0;
}

static int
orph_snapshot(struct vibefs_ictx *ix, struct osnap *s)
{
	struct vibefs_inode *oi = &ix->ix_orphan_di;
	struct vibefs_otree *o = &ix->ix_orphan_ot;
	int error;

	memset(s, 0, sizeof(*s));
	vibefs_mutex_lock(&ix->ix_orphan_lock);
	error = ot_open(ix, o, oi);
	if (error == 0) {
		error = vibefs_bt_iterate(&o->ot_t, 0, os_collect, s);
		if (error != 0 && s->os_error != 0)
			error = s->os_error;
		else if (error == 1)
			error = 0;
	}
	vibefs_mutex_unlock(&ix->ix_orphan_lock);
	if (error != 0)
		osnap_free(s);
	return error;
}

int
vibefs_orphans_list(struct vibefs_ictx *ix,
    int (*fn)(void *arg, const struct vibefs_orphan_info *oi), void *arg)
{
	struct osnap s;
	size_t i;
	int error;

	error = orph_snapshot(ix, &s);
	if (error != 0)
		return error;
	for (i = 0; i < s.os_n && error == 0; i++)
		error = fn(arg, &s.os_a[i]);
	osnap_free(&s);
	return error;
}

/* Inside the gate, which it may leave and enter again. */
static int
reap_one(struct vibefs_ictx *ix, const struct vibefs_orphan_info *oi)
{
	struct vibefs_ic *ic;
	int error, e, more;
	uint32_t nlink;

	error = ic_get_common(ix, oi->oi_ino, 0, 0, &ic);
	if (error == ENOENT || error == EPERM || error == EINVAL) {
		/* Free already, or not an inode that can be deleted. */
		e = vibefs_orphan_del(ix, oi->oi_ino);
		return e == ENOENT ? 0 : e;
	}
	if (error != 0) {
		vibefs_os_log(VIBEFS_LOG_ERR, "orphan %#llx: inode cannot be "
		    "read (errno %d)", (unsigned long long)oi->oi_ino, error);
		return error;
	}
	vibefs_mutex_lock(&ic->ic_lock);
	nlink = vibefs_le32_get(&ic->ic_di.i_nlink);
	if (oi->oi_op == VIBEFS_ORPHAN_DELETE && nlink == 0)
		ic->ic_orphan = 1;
	vibefs_mutex_unlock(&ic->ic_lock);

	if (oi->oi_op == VIBEFS_ORPHAN_DELETE) {
		if (nlink != 0) {
			vibefs_os_log(VIBEFS_LOG_WARN, "orphan %#llx: to be "
			    "deleted but has %u links; record dropped",
			    (unsigned long long)oi->oi_ino, nlink);
			e = vibefs_orphan_del(ix, oi->oi_ino);
			error = e == ENOENT ? 0 : e;
			e = vibefs_ic_put(ic);
			return error != 0 ? error : e;
		}
		/* The last reference deletes it and drops the record. */
		return vibefs_ic_put(ic);
	}
	if (oi->oi_op == VIBEFS_ORPHAN_TRUNCATE) {
		/* A transaction for each step; the reference stays. */
		for (;;) {
			error = vibefs_file_resume_truncate(ic, oi->oi_arg,
			    &more);
			if (error != 0 || !more)
				break;
			if (ix->ix_gate != NULL) {
				ix->ix_gate->ig_leave(ix->ix_gate_arg);
				ix->ix_gate->ig_enter_room(ix->ix_gate_arg);
			}
		}
		if (error == 0 || error == EINVAL) {
			/* EINVAL: not a file with data; nothing to finish. */
			vibefs_mutex_lock(&ic->ic_lock);
			e = ic->ic_orphan ? 0 : vibefs_orphan_del(ix,
			    oi->oi_ino);
			vibefs_mutex_unlock(&ic->ic_lock);
			error = e == ENOENT ? 0 : e;
		}
		e = vibefs_ic_put(ic);
		return error != 0 ? error : e;
	}
	vibefs_os_log(VIBEFS_LOG_WARN, "orphan %#llx: operation %u unknown, "
	    "record dropped", (unsigned long long)oi->oi_ino, oi->oi_op);
	e = vibefs_orphan_del(ix, oi->oi_ino);
	error = e == ENOENT ? 0 : e;
	e = vibefs_ic_put(ic);
	return error != 0 ? error : e;
}

int
vibefs_orphans_reap(struct vibefs_ictx *ix, unsigned *nreaped)
{
	struct osnap s;
	size_t i;
	int error, first = 0;
	unsigned done = 0;

	*nreaped = 0;
	if (ix->ix_alloc == NULL)
		return EROFS;
	error = orph_snapshot(ix, &s);
	if (error != 0) {
		vibefs_mutex_lock(&ix->ix_lock);
		ix->ix_trec_left = 1;
		vibefs_mutex_unlock(&ix->ix_lock);
		return error;
	}
	for (i = 0; i < s.os_n; i++) {
		/* A delete and its record: one transaction. */
		if (ix->ix_gate != NULL)
			ix->ix_gate->ig_enter_room(ix->ix_gate_arg);
		error = reap_one(ix, &s.os_a[i]);
		if (ix->ix_gate != NULL)
			ix->ix_gate->ig_leave(ix->ix_gate_arg);
		/* A big file only began to go. */
		if (error == 0)
			error = vibefs_ictx_reclaim(ix);
		if (error == 0)
			done++;
		else if (first == 0)
			first = error;
	}
	osnap_free(&s);
	if (first != 0) {
		/* A truncation may be left: see ic_get_common. */
		vibefs_mutex_lock(&ix->ix_lock);
		ix->ix_trec_left = 1;
		vibefs_mutex_unlock(&ix->ix_lock);
	}
	*nreaped = done;
	return first;
}

static int
sys_alloc(void *arg, vibefs_baddr_t hint, vibefs_baddr_t *addr)
{
	return vibefs_alloc_bt_alloc(arg, hint, addr);
}

static void
sys_free(void *arg, vibefs_baddr_t addr)
{
	vibefs_alloc_bt_free(arg, addr);
}

static int
sys_picks(void *arg, vibefs_baddr_t addr)
{
	return vibefs_alloc_draining(arg, addr);
}

int
vibefs_sys_relocate(struct vibefs_ictx *ix, vibefs_ino_t sino, uint16_t type,
    struct vibefs_reloc *rl)
{
	struct vibefs_cache_store st;
	struct vibefs_bt_tree t;
	struct vibefs_inode *di;
	vibefs_baddr_t old[16];
	unsigned i, max, n = 0;
	vibefs_mutex_t *lk = type == VIBEFS_T_ORPHANS ? &ix->ix_orphan_lock :
	    &ix->ix_sv_lock;
	int error, werr;

	di = vibefs_os_alloc(sizeof(*di));
	if (di == NULL)
		return ENOMEM;
	vibefs_mutex_lock(lk);
	error = vibefs_cache_read_inode(ix->ix_cache, sino, di);
	if (error == 0 && di->i_format != VIBEFS_IFMT_SYSTREE)
		error = EBADMSG;
	if (error != 0)
		goto out;
	vibefs_cache_store_init(&st, ix->ix_cache, sys_alloc, sys_free,
	    ix->ix_alloc);
	memset(&t, 0, sizeof(t));
	t.bt_store = &st.cs_store;
	t.bt_meta = &ix->ix_fs->fs_meta;
	t.bt_owner = sino;
	t.bt_type = type;
	t.bt_iroot = &di->i_u.root;
	/* As many as the batch has left; EAGAIN: there are more. */
	max = sizeof(old) / sizeof(old[0]);
	if (max > rl->rl_items)
		max = rl->rl_items;
	error = vibefs_bt_relocate(&t, sys_picks, ix->ix_alloc, old, max, &n);
	if (n == 0 && !t.bt_dirty)
		goto out;
	/* The pointers first; then the old places go. */
	werr = vibefs_cache_write_inode(ix->ix_cache, sino, di);
	if (werr != 0) {
		error = werr;
		goto out;
	}
	for (i = 0; i < n; i++)
		vibefs_alloc_free_now(ix->ix_alloc, old[i], 1,
		    VIBEFS_ALLOC_META);
	rl->rl_moved += n;
	rl->rl_items -= n;
out:
	vibefs_mutex_unlock(lk);
	vibefs_os_free(di, sizeof(*di));
	return error;
}
