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
 * Subvolumes (R24): independent trees of directories in one file system.
 * The subvolume table (A.14) holds, for each, the name, the root
 * directory and a state; a subvolume is made by making its root and
 * adding its record, and removed by marking the record "deleting" and
 * then taking everything out of it, an entry at a time, with the
 * ordinary operations of the layer (so every step is a small transaction
 * and a crash leaves a tree that is only smaller). Which subvolume a
 * mount shows is the business of vibefs_dir_root.
 *
 * Every inode of a subvolume carries its number (i_subvol), and link and
 * rename between subvolumes give EXDEV (vibefs_dir.c), which is what
 * keeps them apart.
 *
 * Locks: ix_sv_lock, inside the lock of the cache and outside nothing
 * of the layer except the names lock, which the removal takes through
 * the directory operations without ix_sv_lock held.
 */

#ifndef VIBEFS_SUBVOL_H
#define VIBEFS_SUBVOL_H

#include <stdint.h>

#include "vibefs_format.h"
#include "vibefs_inode.h"

/* What vibefs_subvol_list gives for each subvolume. */
struct vibefs_subvol_info {
	uint32_t	si_id;
	char		si_name[VIBEFS_SUBVOL_NAME_MAX + 1];
	vibefs_ino_t	si_root;
	int		si_state;	/* VIBEFS_SUBVOL_ACTIVE or _DELETING */
};

/*
 * A new, empty subvolume called name ([A-Za-z0-9._-], 1 to 64 bytes;
 * EINVAL otherwise); EEXIST if the name is taken, EROFS on a read-only
 * mount, ENOSPC, or an I/O error. Its number is returned in *idp: the
 * next one above the highest in the table.
 */
int	vibefs_subvol_create(struct vibefs_ictx *ix, const char *name,
	    uint32_t *idp);

/* The number of the active subvolume with that name. ENOENT: none. */
int	vibefs_subvol_find(struct vibefs_ictx *ix, const char *name,
	    uint32_t *idp);

/* Calls fn for every subvolume, in order of number; nonzero stops. */
int	vibefs_subvol_list(struct vibefs_ictx *ix,
	    int (*fn)(void *arg, const struct vibefs_subvol_info *si),
	    void *arg);

/*
 * Removes a subvolume: the record goes to "deleting" (the subvolume
 * cannot be mounted from then on), everything in it is removed, then
 * its root and its record. EINVAL for the subvolume 0; ENOENT if there
 * is none; EBUSY if root is mounted by someone (the caller's rule; this
 * function does not know). Returns when it is all gone; an error leaves
 * the subvolume "deleting", and vibefs_subvol_purge (or the same call
 * again) goes on.
 */
int	vibefs_subvol_delete(struct vibefs_ictx *ix, uint32_t id);

/*
 * The same, for a caller that holds a transaction open around each
 * operation (the journal: one that is too long does not fit it). Each step
 * of the work (one entry of a tree) runs between sh_enter and sh_leave;
 * the tree can be of any size.
 */
struct vibefs_subvol_hooks {
	void	(*sh_enter)(void *arg);
	void	(*sh_leave)(void *arg);
	void	*sh_arg;
};
int	vibefs_subvol_delete_h(struct vibefs_ictx *ix, uint32_t id,
	    const struct vibefs_subvol_hooks *h);
int	vibefs_subvol_purge_h(struct vibefs_ictx *ix,
	    const struct vibefs_subvol_hooks *h);

/*
 * Sets the state of a subvolume record (VIBEFS_SUBVOL_ACTIVE or _DELETING).
 * Used by vibefs_subvol_delete, and by the tests to stage a removal that a
 * stop interrupted. ENOENT if there is no such subvolume.
 */
int	vibefs_subvol_set_state(struct vibefs_ictx *ix, uint32_t id, int state);

/* Finishes the removal of every subvolume that is "deleting". */
int	vibefs_subvol_purge(struct vibefs_ictx *ix);

#endif /* !VIBEFS_SUBVOL_H */
