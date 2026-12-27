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
 * Metadata cache: 4 KiB blocks of a mounted file system, by logical
 * address. Data blocks of files are not here; the operating system
 * caches them.
 *
 * Everything is copied in and out: callers never hold a reference to a
 * cached block, so there is no lock order to keep and nothing to give
 * back. Two kinds of block:
 *   - blocks with the common header (tree nodes, bitmaps, region
 *     headers, system file blocks): read and written whole;
 *   - inode blocks: eight inodes, read and written one at a time.
 *
 * A block read from the disk is checked (checksum, magic, own address)
 * before it enters the cache. On the way to the disk the cache raises
 * the version and seals the checksum: the whole block for header
 * blocks, each changed inode for inode blocks. Callers fill in every
 * other field. A write never lowers the version the cached copy has:
 * a copy read before the writer raised it keeps the raised one.
 *
 * Dirty blocks go to the disk only through the journal (cp_journal), on
 * vibefs_cache_sync and from the background writer every interval: a sync
 * is one transaction, the images are logged and committed, then written in
 * place; a full cache of dirty blocks grows instead (see
 * docs/architecture.md, A.17).  A cache without a journal is read-only.
 */

#ifndef VIBEFS_CACHE_H
#define VIBEFS_CACHE_H

#include <stdint.h>

#include "vibefs_btree.h"
#include "vibefs_format.h"
#include "vibefs_fsread.h"

#define VIBEFS_CACHE_BYTES_DEF		(64ull << 20)
#define VIBEFS_CACHE_BLOCKS_MIN		16
#define VIBEFS_CACHE_INTERVAL_DEF	(5ull * 1000000000u)	/* ns */

struct vibefs_journal;
struct vibefs_cache;

struct vibefs_cache_params {
	uint64_t	cp_bytes;	/* room; 0 = VIBEFS_CACHE_BYTES_DEF */
	/*
	 * Memory pressure does not take the cache below this; 0, or above
	 * cp_bytes: cp_bytes, a cache of fixed size.
	 */
	uint64_t	cp_min_bytes;
	uint64_t	cp_interval_ns;	/* writer; 0 = VIBEFS_CACHE_INTERVAL_DEF */
	int		cp_rdonly;	/* writes fail with EROFS */
	/*
	 * The journal (NULL: a read-only cache). Metadata goes to the disk only
	 * through transactions; cp_quiesce stops the operations that change
	 * metadata and waits until none is half done, cp_resume lets them go
	 * (both may be NULL when nothing changes the cache concurrently).
	 */
	struct vibefs_journal *cp_journal;
	void		(*cp_quiesce)(void *arg);
	void		(*cp_resume)(void *arg);
	/*
	 * Told, with the operations still held, when the cache stops writing
	 * for good because more is dirty than a transaction holds. NULL: no.
	 */
	void		(*cp_failed)(void *arg, int error);
	void		*cp_arg;
};

struct vibefs_cache_stats {
	uint64_t	cs_hits;
	uint64_t	cs_misses;
	uint64_t	cs_reads;	/* blocks read from the disks */
	uint64_t	cs_writes;	/* blocks written to the disks */
	uint64_t	cs_evictions;
	unsigned	cs_blocks;	/* in the cache now */
	unsigned	cs_dirty;
	unsigned	cs_bufs;	/* buffers allocated */
	unsigned	cs_min, cs_max;	/* bounds, in blocks */
};

int	vibefs_cache_create(struct vibefs_fs *fs,
	    const struct vibefs_cache_params *p, struct vibefs_cache **cp);
/* Frees the cache. Dirty blocks are lost: sync first. */
void	vibefs_cache_destroy(struct vibefs_cache *c);

/*
 * Changes the ceiling of a mounted cache (the floor comes down with it if
 * needed). What is above it leaves as it becomes clean.
 */
int	vibefs_cache_set_max(struct vibefs_cache *c, uint64_t bytes);
/*
 * Gives memory back: down to the ceiling, and, while the system is short of
 * memory, part of what is above the floor. The writer does it each round.
 */
void	vibefs_cache_trim(struct vibefs_cache *c);

/* The background writer, every cp_interval_ns. */
int	vibefs_cache_start(struct vibefs_cache *c);
void	vibefs_cache_stop(struct vibefs_cache *c);
/*
 * Switches the cache between read-write and read-only (a remount). To
 * read-only (rdonly != 0) the writer must be stopped and no block dirty:
 * EBUSY otherwise. To read-write it only lifts the refusal; the writer
 * starts with vibefs_cache_start. The caller keeps every other user of
 * the cache away while it switches. EROFS: read-write without a journal.
 */
int	vibefs_cache_set_rdonly(struct vibefs_cache *c, int rdonly);

/*
 * A block with the common header and the given magic. EBADMSG: it does
 * not pass its checks; EINVAL: it is cached as an inode block.
 */
int	vibefs_cache_read(struct vibefs_cache *c, vibefs_baddr_t addr,
	    uint32_t magic, void *buf);
int	vibefs_cache_write(struct vibefs_cache *c, vibefs_baddr_t addr,
	    const void *buf);

/*
 * Has the cache so much dirty that a commit should come before another
 * operation starts? 0 for one without a journal.
 */
int	vibefs_cache_wants_commit(struct vibefs_cache *c);
/*
 * For changes that must reach the disks now or never (relocation, where
 * memory already counts the old places as free). Strict on: a commit that
 * fails before its record is written is not tried again, and nothing else
 * is written by this cache. vibefs_cache_abort does that at once.
 */
void	vibefs_cache_strict(struct vibefs_cache *c, int on);
void	vibefs_cache_abort(struct vibefs_cache *c);
/* Nothing more will be written by this cache. */
int	vibefs_cache_dead(struct vibefs_cache *c);

/* One inode. EBADMSG: it does not pass its checks on the disk. */
int	vibefs_cache_read_inode(struct vibefs_cache *c, vibefs_ino_t ino,
	    struct vibefs_inode *out);
/* EINVAL if in->i_ino is not ino. */
int	vibefs_cache_write_inode(struct vibefs_cache *c, vibefs_ino_t ino,
	    const struct vibefs_inode *in);

/*
 * A whole block of new inodes (8, in slot order, each with its i_ino),
 * written without reading the disk.
 */
int	vibefs_cache_new_inodes(struct vibefs_cache *c, vibefs_baddr_t addr,
	    const struct vibefs_inode *in);

/* A freed block: dropped, even if dirty. */
void	vibefs_cache_forget(struct vibefs_cache *c, vibefs_baddr_t addr);

/*
 * Writes every dirty block, in address order, then empties the write
 * caches of the disks. Returns the first error; blocks that failed stay
 * dirty.
 *
 * It is always one transaction. If more is dirty than the journal holds
 * nothing is written, now or later (EIO; see cp_failed): the callers keep
 * what they dirty between two syncs under vibefs_cache_room.
 *
 * Each sync has a number, one more than the last, taken when it gathers
 * the dirty blocks: it writes every change made before that. After a
 * sync that wrote everything, the function given to
 * vibefs_cache_set_synced is called with its number, with no lock held;
 * the function may use the cache but must not sync.
 */
int	vibefs_cache_sync(struct vibefs_cache *c);

/*
 * Keeps the writer, and every other sync, out: vibefs_cache_hold takes the
 * flush lock until vibefs_cache_release. The caller must have no dirty
 * block it needs on the disk (a sync before), must not sync while it
 * holds, and holds only briefly (a copy of a region, the switch of the
 * topology: what the writer would put in the old place meanwhile).
 */
void	vibefs_cache_hold(struct vibefs_cache *c);
void	vibefs_cache_release(struct vibefs_cache *c);
void	vibefs_cache_set_synced(struct vibefs_cache *c,
	    void (*fn)(void *arg, uint64_t seq), void *arg);
/*
 * With a journal, the function set here is called by every commit with the
 * operations held, before the transaction is taken: what it makes dirty
 * goes in it. seq is the number of the sync. It must not sync.
 */
void	vibefs_cache_set_prepare(struct vibefs_cache *c,
	    void (*fn)(void *arg, uint64_t seq), void *arg);
/*
 * How many blocks a transaction may have at most: what the journal holds,
 * or less if the cache cannot hold that many dirty. 0: no journal.
 */
unsigned vibefs_cache_capacity(struct vibefs_cache *c);
/*
 * How many more dirty blocks the next transaction takes, counting that the
 * one being written may fail and come back.
 */
unsigned vibefs_cache_room(struct vibefs_cache *c);
/* How many syncs have started. */
uint64_t vibefs_cache_sync_seq(struct vibefs_cache *c);
/*
 * How many blocks have been handed to the disks. While it does not
 * change, nothing written since reached the disk.
 */
uint64_t vibefs_cache_write_epoch(struct vibefs_cache *c);

void	vibefs_cache_get_stats(struct vibefs_cache *c,
	    struct vibefs_cache_stats *s);

/*
 * A B+ tree store on top of the cache: nodes are read and written
 * through it; blocks come from and go back to the given allocator (the
 * cache forgets a block before it is freed). Give &cs_store to the
 * tree.
 *
 * The tree frees a node before its parent, or the owner that keeps the
 * root, stops pointing to it. With cs_defer set, freed nodes are held
 * until vibefs_cache_store_release, which the caller calls once the
 * parent and the owner are written: an allocator that frees blocks
 * after the next sync must hear of the free only then.
 */
#define VIBEFS_CACHE_STORE_HELD	32

struct vibefs_cache_store {
	struct vibefs_bt_store cs_store;
	struct vibefs_cache *cs_cache;
	int	(*cs_alloc)(void *arg, vibefs_baddr_t hint,
		    vibefs_baddr_t *addr);
	void	(*cs_free)(void *arg, vibefs_baddr_t addr);
	void	*cs_arg;
	int	cs_defer;
	unsigned cs_nheld;
	vibefs_baddr_t cs_held[VIBEFS_CACHE_STORE_HELD];
};

void	vibefs_cache_store_init(struct vibefs_cache_store *s,
	    struct vibefs_cache *c,
	    int (*alloc)(void *, vibefs_baddr_t, vibefs_baddr_t *),
	    void (*free)(void *, vibefs_baddr_t), void *arg);
/* Frees the nodes held (cs_defer). */
void	vibefs_cache_store_release(struct vibefs_cache_store *s);

#endif /* !VIBEFS_CACHE_H */
