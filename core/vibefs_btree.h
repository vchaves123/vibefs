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
 * Generic B+ tree (A.12), read side: checking nodes, walking a whole
 * tree and looking up a key. Blocks are read through a callback, so the
 * same code serves the tools (straight from the device) and, later, the
 * driver (through its cache).
 */

#ifndef VIBEFS_BTREE_H
#define VIBEFS_BTREE_H

#include <stdint.h>

#include "vibefs_format.h"

/* Deepest tree accepted: leaves are level 0, the root at most this. */
#define VIBEFS_BT_LEVEL_MAX	8

/* Reads the 4 KiB block at addr. EINVAL: the address is not valid. */
typedef int (*vibefs_bt_read_t)(void *ctx, vibefs_baddr_t addr, void *buf);

/* One tree: how to read it and what its nodes must say. */
struct vibefs_bt_ctx {
	vibefs_bt_read_t bc_read;
	void		*bc_rctx;
	uint32_t	bc_seed;
	const vibefs_uuid_t *bc_meta;
	uint64_t	bc_owner;		/* h_owner of every node */
	uint16_t	bc_type;		/* h_type, VIBEFS_T_* */
};

/*
 * Checks one node: header, owner, type, level (-1 = any), item count,
 * key order, record placement. Returns VIBEFS_CHK_*; *why says what is
 * wrong.
 */
int	vibefs_bt_node_check(const struct vibefs_bt_node *n,
	    const struct vibefs_bt_ctx *c, vibefs_baddr_t self, int level,
	    const char **why);

/*
 * The same without the header (magic, checksum, fs_id, own address):
 * for nodes held in memory that are not sealed yet.
 */
int	vibefs_bt_node_check_fields(const struct vibefs_bt_node *n,
	    const struct vibefs_bt_ctx *c, int level, const char **why);

/*
 * Checks a root kept in an inode (formats 3, 5 and 6). Returns
 * VIBEFS_CHK_OK or VIBEFS_CHK_FIELD with *why.
 */
int	vibefs_bt_iroot_check(const struct vibefs_ino_btroot *r,
	    const char **why);

/* Callbacks of a walk; any of them may be NULL. Nonzero stops it. */
struct vibefs_bt_visit {
	/* Every node address reached, before it is read. */
	int	(*bv_node)(void *arg, vibefs_baddr_t addr, int level);
	/* Every leaf record, in key order. */
	int	(*bv_rec)(void *arg, uint64_t key, const uint8_t *rec,
		    unsigned size);
	/* A node (addr 0: the root in the inode) that fails its checks. */
	int	(*bv_bad)(void *arg, vibefs_baddr_t addr, int chk,
		    const char *why);
	void	*bv_arg;
};

/*
 * Walk a whole tree, checking every node and that every key lies in the
 * range its parent gives it. Bad nodes are reported and skipped. Returns
 * 0, an I/O errno, or what a callback returned.
 */
int	vibefs_bt_walk_iroot(const struct vibefs_bt_ctx *c,
	    const struct vibefs_ino_btroot *r, const struct vibefs_bt_visit *v);
int	vibefs_bt_walk_block(const struct vibefs_bt_ctx *c,
	    vibefs_baddr_t root, const struct vibefs_bt_visit *v);

/*
 * Finds the record with the greatest key <= key in a tree rooted in an
 * inode. Copies it to rec (VIBEFS_BT_RECORD_MAX bytes). Returns 0,
 * ENOENT if there is none, EBADMSG if a node on the way is bad, or an
 * I/O errno.
 */
int	vibefs_bt_lookup_iroot(const struct vibefs_bt_ctx *c,
	    const struct vibefs_ino_btroot *r, uint64_t key, uint64_t *found,
	    void *rec, unsigned *size);

/*
 * The same for a caller that knows how big the record is: rec has room for
 * cap bytes only, and a longer record is EBADMSG (the stack of the kernel
 * is small: a caller with a fixed-size record does not make a buffer of
 * VIBEFS_BT_RECORD_MAX bytes).
 */
int	vibefs_bt_lookup_iroot_cap(const struct vibefs_bt_ctx *c,
	    const struct vibefs_ino_btroot *r, uint64_t key, uint64_t *found,
	    void *rec, unsigned cap, unsigned *size);

/*
 * Write side (vibefs_btwrite.c).
 *
 * The tree does not know the cache or the allocator: it reads, writes,
 * allocates and frees 4 KiB blocks through a store. bs_write hands over
 * a whole node; the store keeps it as dirty and, when it goes to disk,
 * raises its version and seals it (checksum). Nodes the tree reads back
 * from the store may therefore be unsealed; the tree checks their
 * header fields and contents, not the checksum.
 *
 * The caller holds the lock of the owner (inode or region) for the
 * whole operation. Without a journal (phase 1), an I/O error in the
 * middle of an operation may leave the tree inconsistent; running out
 * of space does not, because blocks are allocated before any change.
 */
struct vibefs_bt_store {
	int	(*bs_read)(void *arg, vibefs_baddr_t addr, void *buf);
	int	(*bs_write)(void *arg, vibefs_baddr_t addr, const void *buf);
	/* A free block, near hint if possible. ENOSPC if there is none. */
	int	(*bs_alloc)(void *arg, vibefs_baddr_t hint, vibefs_baddr_t *addr);
	void	(*bs_free)(void *arg, vibefs_baddr_t addr);
	void	*bs_arg;
};

/*
 * One tree being changed. The root lives in an inode (bt_iroot, formats
 * 3, 5 and 6) or in a block whose address the caller keeps (bt_root, 0
 * for an empty tree; the inode group tree of a region). bt_dirty is set
 * whenever the root changes; the caller then saves the inode or the
 * address.
 */
struct vibefs_bt_tree {
	const struct vibefs_bt_store *bt_store;
	const vibefs_uuid_t *bt_meta;
	uint64_t	bt_owner;
	uint16_t	bt_type;
	struct vibefs_ino_btroot *bt_iroot;
	vibefs_baddr_t	bt_root;
	int		bt_dirty;
	/* Limits for tests; 0 = the format's (252 per node, 19 in the inode). */
	unsigned	bt_maxptrs;
	unsigned	bt_maxroot;
};

/* Record sizes are 1 to VIBEFS_BT_RECORD_MAX. */
int	vibefs_bt_insert(struct vibefs_bt_tree *t, uint64_t key,
	    const void *rec, unsigned size);		/* EEXIST */
int	vibefs_bt_replace(struct vibefs_bt_tree *t, uint64_t key,
	    const void *rec, unsigned size);		/* ENOENT */
int	vibefs_bt_delete(struct vibefs_bt_tree *t, uint64_t key); /* ENOENT */

/*
 * Finds the record with this key (VIBEFS_BT_EXACT) or with the greatest
 * key <= key (VIBEFS_BT_FLOOR). rec has room for VIBEFS_BT_RECORD_MAX
 * bytes. Returns 0 or ENOENT.
 */
#define VIBEFS_BT_EXACT	0
#define VIBEFS_BT_FLOOR	1
int	vibefs_bt_find(struct vibefs_bt_tree *t, uint64_t key, int how,
	    uint64_t *found, void *rec, unsigned *size);

/* As vibefs_bt_find, with room for cap bytes: a longer record is EBADMSG. */
int	vibefs_bt_find_cap(struct vibefs_bt_tree *t, uint64_t key, int how,
	    uint64_t *found, void *rec, unsigned cap, unsigned *size);

/*
 * Moves to other blocks the nodes whose address move() picks, at most max
 * of them: the copies come from bs_alloc, the pointers to them are written
 * (the root in the inode or bt_root changed, bt_dirty set), and the old
 * addresses come back in old[], *nold of them. Nothing is freed: the
 * caller frees them after saving the root. On any return the tree is
 * whole and *nold says what moved. EAGAIN: max moved and there is more;
 * call again.
 */
typedef int (*vibefs_bt_move_t)(void *arg, vibefs_baddr_t addr);
int	vibefs_bt_relocate(struct vibefs_bt_tree *t, vibefs_bt_move_t move,
	    void *arg, vibefs_baddr_t *old, unsigned max, unsigned *nold);

/*
 * Calls fn for every record with key >= start, in key order, until fn
 * returns nonzero; returns that value, or 0. The tree must not change
 * during the walk.
 */
typedef int (*vibefs_bt_iter_t)(void *arg, uint64_t key, const uint8_t *rec,
    unsigned size);
int	vibefs_bt_iterate(struct vibefs_bt_tree *t, uint64_t start,
	    vibefs_bt_iter_t fn, void *arg);

#endif /* !VIBEFS_BTREE_H */
