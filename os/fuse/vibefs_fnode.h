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
 * The nodes the kernel knows, for the FUSE driver (os/fuse). FUSE names
 * a file by a node id the daemon gives it in lookup, create, mkdir, link
 * and the readdirplus entries, and counts those answers; it gives up a
 * node with forget(id, n), after which the id is not used again. This
 * table keeps one inode in memory, with a reference (vibefs_ic), for
 * every node id that has a nonzero count, so that a file that was
 * unlinked while the kernel still has it keeps its data and its attributes
 * until the last forget, and the vibefs layers never see an inode go
 * away under a request.
 *
 * Node ids. The root of the mounted subvolume is FUSE_ROOT_ID (1). Any
 * other node id is the inode number, which is never 1: an inode number
 * is region << 32 | block << 3 | slot, and block 0 of a region is its
 * header. The same inode reached by two names (hard links) is one node,
 * with one count.
 *
 * What it does not do. It does not look at permissions or at names: it
 * only holds nodes. It is independent of libfuse and of the operating
 * system, so that it is tested with the other tests of the core.
 *
 * Locks. One mutex (ft_lock), a leaf: nothing of vibefs_vfs or of the
 * layers below is called with it held (putting a reference can delete a
 * file and do I/O, and is always done after it is released).
 *
 * Export mode (the hook for NFS). A kernel that exports the file system
 * may ask for a node id it has never been given, found in a file handle
 * (and then does a lookup of "." in it to get the count). In export mode
 * vibefs_ftab_get makes the inode from the inode number (vibefs_vfs_vget)
 * and gives it to the request, without putting it in the table: the
 * kernel sends no forget for a node it has not counted, so a node made
 * here would hold the inode (and the space of a file removed meanwhile)
 * until the unmount. The lookup of "." that follows, when the handle is
 * good, adopts the inode and counts it. Without export mode an unknown id
 * is ESTALE.
 *
 * Memory for a node. A request that changes the file system (mkdir,
 * create, link and the like) must not fail with ENOMEM after the change
 * is made: the caller would see an error for an operation that happened.
 * It reserves the memory of the node first (vibefs_fnode_reserve) and
 * hands it to vibefs_ftab_adopt, which can then only fail with EOVERFLOW,
 * which needs 2^64 lookups of one node.
 */

#ifndef VIBEFS_FNODE_H
#define VIBEFS_FNODE_H

#include <stdint.h>

#include "vibefs_vfs.h"

#define VIBEFS_FUSE_ROOT_ID	1

struct vibefs_ftab;
struct fnode;

/*
 * Makes the table of a mounted file system, with the root node (count
 * 1, as the kernel has it from the start). ENOMEM; or what
 * vibefs_vfs_root gives.
 */
int	vibefs_ftab_create(struct vibefs_vfs *v, int export_mode,
	    struct vibefs_ftab **tp);

/*
 * Frees the table, dropping the reference of every node still in it.
 * Nothing may be using it. Returns the first error of a put (a file that
 * was unlinked and could not be deleted); everything is dropped anyway.
 */
int	vibefs_ftab_destroy(struct vibefs_ftab *t);

/*
 * Memory for one node, taken before the operation that makes the file
 * (NULL if there is none). vibefs_fnode_release gives it back if the
 * operation failed and the node is not needed.
 */
struct fnode *vibefs_fnode_reserve(void);
void	vibefs_fnode_release(struct fnode *spare);

/*
 * The node id of a file the kernel is told about: counts one more lookup
 * of it. The reference in ic is taken over in every case: it becomes the
 * one of the table, or is put at once when the node is there already. The
 * memory of the node is spare, from vibefs_fnode_reserve, which is taken
 * over in every case too (used, or freed); with spare NULL the memory is
 * allocated here and the call can fail with ENOMEM (the reference is
 * put). With a spare the only error is EOVERFLOW (the count of a node
 * would pass 2^64 - 1; the reference is put).
 */
int	vibefs_ftab_adopt(struct vibefs_ftab *t, struct vibefs_ic *ic,
	    struct fnode *spare, uint64_t *nodeidp);

/*
 * The inode of a node id, with a reference that the caller gives back
 * with vibefs_vfs_put. ESTALE for an id that is not in the table (a
 * node the kernel forgot, or an invented one), or in export mode what
 * vibefs_vfs_vget says (ENOENT: no such inode), or ESTALE when it gives
 * another inode than the one asked for.
 */
int	vibefs_ftab_get(struct vibefs_ftab *t, uint64_t nodeid,
	    struct vibefs_ic **icp);

/*
 * The kernel gives up n lookups of a node. At zero the node goes and the
 * reference is put (which deletes a file with no links left). The root is
 * never removed; an id that is not there, or n above the count, is
 * logged and ignored (the count stops at zero).
 */
void	vibefs_ftab_forget(struct vibefs_ftab *t, uint64_t nodeid,
	    uint64_t n);

/* The node id an inode has, and the number of nodes and lookups held. */
uint64_t vibefs_ftab_nodeid(const struct vibefs_ftab *t, vibefs_ino_t ino);
unsigned vibefs_ftab_count(struct vibefs_ftab *t);
/* The count of a node, 0 if it is not there. */
uint64_t vibefs_ftab_lookups(struct vibefs_ftab *t, uint64_t nodeid);

/*
 * For the tests: sets the count of a node (to reach the overflow check),
 * and the function that gives the inode of a number in export mode.
 */
void	vibefs_ftab_set_lookups(struct vibefs_ftab *t, uint64_t nodeid,
	    uint64_t count);
typedef int (*vibefs_ftab_vget_fn)(struct vibefs_vfs *v, vibefs_ino_t ino,
	    struct vibefs_ic **np);
void	vibefs_ftab_set_vget(struct vibefs_ftab *t, vibefs_ftab_vget_fn fn);

#endif /* !VIBEFS_FNODE_H */
