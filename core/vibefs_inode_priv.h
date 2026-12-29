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
 * Private to vibefs_inode.c (inodes in memory, orphan list) and
 * vibefs_file.c (data of files). Not for other users of the core.
 */

#ifndef VIBEFS_INODE_PRIV_H
#define VIBEFS_INODE_PRIV_H

#include "vibefs_inode.h"

#define IC_BUCKETS	1024		/* power of two */

/* ic_state */
#define IC_LOADING	0x1		/* being read from the cache */
#define IC_DYING	0x2		/* being deleted; no new references */

/* 4 KiB blocks of a file, [pr_start, pr_end). */
struct vibefs_prange {
	uint64_t pr_start, pr_end;
};

/* Ranges sorted, apart from each other. */
struct vibefs_prset {
	struct vibefs_prange *ps_v;
	unsigned	ps_n, ps_cap;
};

struct vibefs_ic {
	struct vibefs_ictx *ic_ix;
	vibefs_ino_t	ic_num;
	/* The table lock (ix_lock) protects these. */
	struct vibefs_ic *ic_next;
	unsigned	ic_refs;
	unsigned	ic_state;
	/*
	 * Deleted, and its blocks are being freed in steps: the only
	 * reference belongs to the list ix_reclaim, and nobody gets it.
	 */
	int		ic_reclaim;
	int		ic_rbusy;	/* a step of it is under way */
	uintptr_t	ic_rowner;	/* the thread that deleted it */
	uint64_t	ic_rseq;
	struct vibefs_ic *ic_rnext;
	/* ic_dirty is also changed only with ic_lock held. */
	int		ic_dirty;	/* cache copy is older */
	int		ic_nodel;	/* the next mount deletes it */
	vibefs_mutex_t	ic_long;	/* see vibefs_ic_long_enter */
	vibefs_rwlock_t	ic_io;
	vibefs_mutex_t	ic_lock;	/* ic_di and what follows */
	int		ic_orphan;	/* has a DELETE record */
	/*
	 * A truncation is not finished: blocks past the size are still in
	 * the map (or a TRUNCATE record is still in the orphan list).
	 */
	int		ic_trec;
	struct vibefs_inode ic_di;
	/* Data mapped and not concluded (vibefs_file.c); ic_lock. */
	struct vibefs_prset ic_pr;
	uint64_t	ic_msize;	/* 0, or a size ahead of i_size */
	uint64_t	ic_resv;	/* blocks reserved for the tree */
	int		ic_mtime_set;	/* mtime by hand since the last map */
};

/* One operation on the orphan list (vibefs_inode.c). */
struct vibefs_otree {
	struct vibefs_cache_store ot_st;
	struct vibefs_bt_tree ot_t;
	struct vibefs_ictx *ot_ix;
	unsigned	ot_alloc;	/* nodes taken */
	unsigned	ot_freed;	/* nodes given back, not held */
	int		ot_releasing;
};

/* Tree nodes remembered to give back after a failed conversion. */
#define VIBEFS_DOP_NEW	4

/*
 * One change to a directory inode (vibefs_dir.c), with ic_lock held: its
 * tree is changed through a store that holds the nodes it frees until the
 * inode is stored (d_end), as the file layer does.
 */
struct vibefs_dop {
	struct vibefs_ic *d_ic;
	struct vibefs_ictx *d_ix;
	struct vibefs_cache_store d_st;
	struct vibefs_bt_tree d_t;
	int		d_releasing;
	vibefs_baddr_t	d_new[VIBEFS_DOP_NEW];
	unsigned	d_nnew;
};

struct vibefs_ictx {
	struct vibefs_fs *ix_fs;
	struct vibefs_cache *ix_cache;
	struct vibefs_alloc *ix_alloc;		/* NULL: read-only */
	const struct vibefs_ictx_gate *ix_gate;	/* NULL: none */
	void		*ix_gate_arg;
	uint32_t	ix_dpb;			/* 4 KiB blocks per data block */
	vibefs_mutex_t	ix_lock;		/* table, refs, states */
	vibefs_cond_t	ix_cv;
	struct vibefs_ic *ix_tab[IC_BUCKETS];
	unsigned	ix_count;
	unsigned	ix_ndirty;
	unsigned	ix_npending;	/* inodes with data pending */
	struct vibefs_ic *ix_reclaim;	/* ic_rnext, oldest first */
	uint64_t	ix_rseq;	/* the last ic_rseq given */
	/*
	 * An inode with ic_trec may have left the memory: one that comes in
	 * asks the orphan list.
	 */
	int		ix_trec_left;
	vibefs_mutex_t	ix_orphan_lock;
	vibefs_ino_t	ix_orphan_ino;
	/*
	 * The work area of the operation on the orphan list that holds
	 * ix_orphan_lock, too big for a kernel stack: set up by ot_open, and
	 * not touched without the lock.
	 */
	struct vibefs_inode ix_orphan_di;
	struct vibefs_otree ix_orphan_ot;
	vibefs_mutex_t	ix_sv_lock;		/* the subvolume table, when relocated */
	/*
	 * Names: taken shared by lookup and readdir, exclusive by every
	 * operation that changes a directory (vibefs_dir.c). The outermost
	 * lock of the layer.
	 */
	vibefs_rwlock_t	ix_nslock;
	/*
	 * The work area of the change to a directory that is under way, too
	 * big for a kernel stack: only with ix_nslock held exclusive (a
	 * reader has its own, on the stack).
	 */
	struct vibefs_dop ix_dop;
	/*
	 * Directories left with two names by a rename that could not be
	 * taken back (ix_nslock); only these are reached by a name whose
	 * directory their i_parent does not say.
	 */
	vibefs_ino_t	ix_two[4];
	unsigned	ix_ntwo;
	/*
	 * Fault injection for the tests of vibefs_dir.c, under ix_nslock
	 * taken exclusive. Every change to a directory and every change
	 * to the inode of a file is a step, numbered from 0 as ix_fail_step
	 * counts them; bit k of ix_fail_pre makes step k (a directory
	 * change) fail with EIO before it changes anything, and bit k of
	 * ix_fail_store makes the store of the inode of step k report EIO.
	 */
	unsigned	ix_fail_step;
	unsigned	ix_fail_pre;
	unsigned	ix_fail_store;
};

/* The size as the system calls see it; ic_lock held. */
static inline uint64_t
vibefs_ic_size(const struct vibefs_ic *ic)
{
	uint64_t size = vibefs_le64_get(&ic->ic_di.i_size);

	return ic->ic_msize > size ? ic->ic_msize : size;
}

void	vibefs_prs_free(struct vibefs_prset *s);
void	vibefs_ic_unref(struct vibefs_ic *ic);

/* Writes ic_di to the cache; ic_lock held. */
int	vibefs_ic_store(struct vibefs_ic *ic);
/* The attributes and their change, with ic_lock held (see vibefs_ic_modify). */
void	vibefs_ic_getattr_locked(struct vibefs_ic *ic, struct vibefs_iattr *a);
int	vibefs_ic_setattr_locked(struct vibefs_ic *ic, unsigned mask,
	    const struct vibefs_iattr *a);
/* Sets a time of the inode to now; ic_lock held. */
void	vibefs_ic_time_now(struct vibefs_time *t);

/* The orphan list. ix_orphan_lock is taken inside. */
int	vibefs_orphan_set(struct vibefs_ictx *ix, vibefs_ino_t ino,
	    uint32_t op, uint64_t arg);		/* insert or replace */
int	vibefs_orphan_del(struct vibefs_ictx *ix, vibefs_ino_t ino);

/* vibefs_file.c */
/*
 * Frees the data of a file about to be deleted (extents and extent tree,
 * directory tree nodes), as much as budget blocks of metadata allow (0: a
 * whole step); *more: call again, in another transaction. ic_lock held, no
 * other user.
 */
int	vibefs_file_free_step(struct vibefs_ic *ic, unsigned budget, int *more);
/*
 * Finishes a truncation to size that a crash interrupted: size set, the
 * rest freed, the record taken away. *more: call again, in another
 * transaction. ic_io is taken inside.
 */
int	vibefs_file_resume_truncate(struct vibefs_ic *ic, uint64_t size,
	    int *more);

#endif /* !VIBEFS_INODE_PRIV_H */
