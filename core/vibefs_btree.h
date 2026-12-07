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

#endif /* !VIBEFS_BTREE_H */
