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
 * Block and inode allocator of a read-write mount, on top of the
 * metadata cache.
 *
 * Each region has a lock that covers its header, its bitmap and its
 * inode group tree; the allocator never holds two of them. The header
 * is kept in step with the bitmap and the inode groups on every change.
 *
 * Space search: first fit from a goal, wrapping around the region; a
 * run as long as asked if there is one, else the longest one not below
 * the minimum. When the goal region cannot give it, the active region
 * with the most free blocks. File data takes whole data blocks, aligned;
 * with data blocks above 4 KiB, metadata first fills data blocks that
 * are already partly used.
 *
 * Freed blocks are not free at once: they become free after the next
 * cache sync that wrote everything, the one that took the pointers to
 * them to the disk. A block allocated and freed before any block went
 * to the disk is free at once (nothing on the disk can point to it).
 * Freeing a block means the structures that pointed to it were already
 * changed in the cache. B+ trees free nodes before that: their stores
 * hold the nodes (cs_defer) until the owner is written.
 *
 * Inode generations come from the global counter; the superblock keeps
 * a ceiling reserved in batches, written with the labels before any
 * generation of the batch is handed out.
 *
 * The free summary is kept in memory and written at vibefs_alloc_flush
 * (sync and unmount); after an unclean shutdown it is rebuilt from the
 * region headers. A region header that disagrees with its bitmap is
 * corrected from the bitmap the first time the region is used.
 */

#ifndef VIBEFS_ALLOC_H
#define VIBEFS_ALLOC_H

#include <stdint.h>

#include "vibefs_cache.h"
#include "vibefs_format.h"
#include "vibefs_fsread.h"

#define VIBEFS_ALLOC_GEN_BATCH	65536u

/* What blocks are for. */
#define VIBEFS_ALLOC_META	0	/* metadata: any 4 KiB blocks */
#define VIBEFS_ALLOC_DATA	1	/* file data: whole data blocks */

struct vibefs_alloc;

struct vibefs_alloc_params {
	uint32_t	ap_gen_batch;	/* 0: VIBEFS_ALLOC_GEN_BATCH */
	int		ap_recount;	/* unclean: rebuild the free summary */
	int		ap_reserve;	/* keep a reserve that file data cannot take */
	/* Writes the labels with this inode generation counter. */
	int		(*ap_save_gen)(void *arg, uint64_t counter);
	void		*ap_arg;
};

struct vibefs_alloc_stats {
	uint64_t	as_free_blocks;	/* in active regions */
	uint64_t	as_free_inodes;	/* in existing inode groups */
	uint64_t	as_reserve;	/* blocks that file data cannot take */
	uint64_t	as_resv;	/* of them, promised to pending data */
	uint64_t	as_pending;	/* freed blocks waiting for a sync */
	uint64_t	as_released;	/* blocks freed by syncs, in all */
	uint64_t	as_lost;	/* blocks that could not be freed (leaked) */
	uint32_t	as_damaged;	/* regions left inconsistent in this mount */
	uint64_t	as_gen_next;	/* next inode generation */
};

/* Registers itself with the cache to hear of syncs. */
int	vibefs_alloc_create(struct vibefs_fs *fs, struct vibefs_cache *c,
	    const struct vibefs_alloc_params *p, struct vibefs_alloc **ap);
/* Freed blocks still pending are lost (leaked): sync and flush first. */
void	vibefs_alloc_destroy(struct vibefs_alloc *a);

/*
 * A run of blocks in one region, near goal (an address; 0: anywhere),
 * between min and want blocks long. Data runs are whole data blocks:
 * want and min must be multiples of the data block, the run starts
 * aligned to it. Returns 0, ENOSPC, EINVAL or an I/O errno.
 */
int	vibefs_alloc_blocks(struct vibefs_alloc *a, vibefs_baddr_t goal,
	    uint32_t want, uint32_t min, int kind, vibefs_baddr_t *addr,
	    uint32_t *got);
/*
 * The reserve (ap_reserve): file data never takes the last blocks, so
 * that what frees space (a removal) or repairs the file system can still
 * write its new tree on a full disk. Metadata may use it. For operations
 * that add names or inodes: false when only the reserve is left.
 */
int	vibefs_alloc_room(struct vibefs_alloc *a);
int	vibefs_alloc_resv_add(struct vibefs_alloc *a, uint64_t n);
void	vibefs_alloc_resv_sub(struct vibefs_alloc *a, uint64_t n);
uint64_t vibefs_alloc_resv(struct vibefs_alloc *a);
int	vibefs_alloc_wants_commit(struct vibefs_alloc *a);
/*
 * The free blocks of each region 0..nreg-1, counting what waits for the
 * next sync (what statvfs counts, region by region). A region that is not
 * in use, or is damaged, or whose counters are not known has 0.
 */
void	vibefs_alloc_region_free(struct vibefs_alloc *a, uint32_t nreg,
	    uint64_t *freev);
/* The reserve of a file system with that many 4 KiB blocks in regions. */
uint64_t vibefs_alloc_reserve_for(uint64_t total_blocks);

/*
 * Metadata blocks are dropped from the cache. A run that cannot have
 * been allocated (header or bitmap blocks, past the region, data not in
 * whole data blocks) is refused and logged.
 */
void	vibefs_alloc_free(struct vibefs_alloc *a, vibefs_baddr_t addr,
	    uint32_t n, int kind);

/*
 * A free inode, near another one (its group, else its region; 0: the
 * region with the most free blocks, as for a new directory). *ino gets a
 * cleared inode with its number, version and new generation; the slot
 * is in use from now on, and the caller fills and writes the inode.
 */
/*
 * Relocation: frees at once, in the transaction that stops pointing to the
 * run, not after a sync. Safe only because a region being emptied gives
 * nothing out; a run of any other region is freed the usual way.
 */
void	vibefs_alloc_free_now(struct vibefs_alloc *a, vibefs_baddr_t addr,
	    uint32_t n, int kind);
/* Is addr in a region being emptied? */
int	vibefs_alloc_draining(struct vibefs_alloc *a, vibefs_baddr_t addr);
/*
 * Moves chunk c of the inode file out of a region being emptied, in one
 * transaction and with no operation under way. 0: moved; ENOENT: it is
 * not in such a region, or it is chunk 0, which stays in region 0; else
 * an errno and the chunk where it was.
 */
int	vibefs_alloc_chunk_move(struct vibefs_alloc *a, uint64_t c);
/*
 * The next inode in use at or after *cursor, system inodes left out (the
 * root of subvolume 0 is one of the others); ENOENT at the end.
 */
int	vibefs_alloc_inode_next(struct vibefs_alloc *a, uint64_t *cursor,
	    vibefs_ino_t *ino);
/* Blocks of region r taken by data and metadata, and blocks free. */
int	vibefs_alloc_region_used(struct vibefs_alloc *a, uint32_t r,
	    uint32_t *used, uint32_t *nfree);
/* Blocks file data may not take: the reserve and what is promised. */
uint64_t vibefs_alloc_kept(struct vibefs_alloc *a);
/* Blocks of 4 KiB in a data block. */
uint32_t vibefs_alloc_dpb(const struct vibefs_alloc *a);
int	vibefs_alloc_inode(struct vibefs_alloc *a, vibefs_ino_t near,
	    struct vibefs_inode *ino);
/*
 * Is the disk of the region 10 points fuller (by share) than the freest
 * one? Then a new file there takes its data elsewhere. Never with one disk.
 */
int	vibefs_alloc_crowded(struct vibefs_alloc *a, uint32_t region);
/* Writes the free form of the inode; an empty group returns its space. */
int	vibefs_alloc_free_inode(struct vibefs_alloc *a, vibefs_ino_t ino);
/*
 * Gives back an inode that vibefs_alloc_inode handed out and the caller
 * never wrote (its block still has the free inode): no I/O on the block,
 * so it works when the block cannot be read.
 */
int	vibefs_alloc_abandon_inode(struct vibefs_alloc *a, vibefs_ino_t ino);

/*
 * Writes into the cache the free summary entries that changed (a
 * damaged summary block is made again whole) and the region headers the
 * cache could not take before.
 */
int	vibefs_alloc_flush(struct vibefs_alloc *a);
/*
 * A piece of it, that makes at most VIBEFS_ALLOC_FLUSH_MAX blocks dirty, so
 * that a big file system does it in several transactions (each is consistent:
 * these are hints). *posp starts at 0; again while *morep.
 */
#define VIBEFS_ALLOC_FLUSH_MAX	32
int	vibefs_alloc_flush_step(struct vibefs_alloc *a, uint64_t *posp,
	    int *morep);

/*
 * How many blocks that are not dirty yet the next commit will dirty for the
 * runs freed since the last one: the bits are cleared in it.
 */
unsigned vibefs_alloc_owed(struct vibefs_alloc *a);
/* The most blocks vibefs_alloc_region_extend makes dirty. */
unsigned vibefs_alloc_region_cost(const struct vibefs_alloc *a);
/*
 * Regions that the region map says are bigger than their header does (an
 * extension that failed or was stopped): they are used with the size of the
 * header until this. next: the first one from *rp on, 0 if none; finish:
 * extends it, in a transaction with room for vibefs_alloc_region_cost.
 */
int	vibefs_alloc_extend_next(struct vibefs_alloc *a, uint32_t *rp);
int	vibefs_alloc_extend_finish(struct vibefs_alloc *a, uint32_t r);

/* TRIM of the blocks freed from now on (mount option discard). */
void	vibefs_alloc_set_discard(struct vibefs_alloc *a, int on);
/*
 * TRIM of the free space, a piece from (*regionp, *blockp), which start at
 * 0, until *donep. *blocksp counts what was discarded. EOPNOTSUPP with no
 * TRIM.
 */
int	vibefs_alloc_trim(struct vibefs_alloc *a, uint32_t *regionp,
	    uint32_t *blockp, uint64_t *blocksp, int *donep);

void	vibefs_alloc_get_stats(struct vibefs_alloc *a,
	    struct vibefs_alloc_stats *s);

/*
 * Growing a mounted file system (vibefs_ctl.h): the region map of the file
 * system has already got the new regions (appended; the old ones do not
 * change). The allocator takes them: their counters come from their
 * headers and they are active from then on. EINVAL if the free summary
 * would need more blocks than it has (the caller checks the room before).
 * ENOMEM leaves everything as it was.
 *
 * Locks: a_topo_lock (a leaf, for the table of regions), taken inside
 * a_sum_lock by the grow; nothing else is new. The order sum, region,
 * pending, cache locks stands.
 */
int	vibefs_alloc_grow(struct vibefs_alloc *a);

/*
 * Removing a disk: VIBEFS_REGION_ACTIVE gives the region back to the
 * allocator, VIBEFS_REGION_DRAINING stops it from taking new blocks
 * there (in memory only), VIBEFS_REGION_RETIRED ends it. The free summary
 * entry is written at the next flush. ENOENT for a region that is not
 * there.
 */
int	vibefs_alloc_region_state(struct vibefs_alloc *a, uint32_t r, int state);
/*
 * A draining region that is copied whole later: nothing is relocated out
 * of it (vibefs_alloc_draining says no). Changing its state ends this.
 */
/* The blocks of a region map left behind in region r (vibefs_dead_map). */
int	vibefs_alloc_dead_free(struct vibefs_alloc *a, uint32_t r,
	    uint64_t progress);

void	vibefs_alloc_region_renew(struct vibefs_alloc *a, uint32_t r,
	    uint8_t state);
void	vibefs_alloc_region_keep(struct vibefs_alloc *a, uint32_t r, int on);
/* A region got bigger (the map already says newsize): see vibefs_alloc.c. */
int	vibefs_alloc_region_extend(struct vibefs_alloc *a, uint32_t r,
	    uint32_t newsize);
/* Nothing but the header, the bitmap and extra blocks is in use (after a sync). */
int	vibefs_alloc_region_empty(struct vibefs_alloc *a, uint32_t r, uint32_t extra);

/*
 * Removing a disk: the blocks of the inode map and of its index that are
 * in region r. The index node or map block copies of one map block at a
 * time: *cursor starts at 0; ENOENT once past the last map block. They go
 * to regions for which avoid[] is 0. The caller holds a transaction
 * around each call and lets no other removal or grow run.
 */
uint32_t vibefs_alloc_map_blocks(struct vibefs_alloc *a, uint32_t r);
int	vibefs_alloc_map_move(struct vibefs_alloc *a, uint32_t r,
	    const uint8_t *avoid, uint32_t *cursor);

/* For a B+ tree store (vibefs_cache_store_init): one metadata block. */
int	vibefs_alloc_bt_alloc(void *a, vibefs_baddr_t hint,
	    vibefs_baddr_t *addr);
void	vibefs_alloc_bt_free(void *a, vibefs_baddr_t addr);

#endif /* !VIBEFS_ALLOC_H */
