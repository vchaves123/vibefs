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

#ifndef VIBEFS_IMAP_H_
#define VIBEFS_IMAP_H_

/*
 * The inode map: where each chunk of the inode file is, and
 * which of its inodes are free. Inode i is in chunk i / 64, block
 * (i % 64) / 8 of the chunk, slot i % 8: the number never says where the
 * inode is, so a chunk can move to another region.
 *
 * This module holds the map in memory and translates it from and to its
 * blocks. It does no I/O and takes no lock: that is for the caller.
 */

#include "vibefs_format.h"

#define VIBEFS_ICHUNK_INODES	VIBEFS_INODE_GROUP
#define VIBEFS_ICHUNK_BLOCKS	VIBEFS_INODE_GROUP_BLOCKS
#define VIBEFS_IMAP_INODES	(VIBEFS_IMAP_PER_BLOCK * VIBEFS_ICHUNK_INODES)

/* Inode 0 is "none" and 1 is kept for the root of FUSE: never free. */
#define VIBEFS_INO_RESERVED	2

/* Where the index entry of a map block is. */
struct vibefs_imap_path {
	uint32_t	root;		/* entry of the system file */
	unsigned	level;		/* index nodes below it */
	uint32_t	slot[VIBEFS_IMAP_LEVELS];	/* in each, top first */
};

/*
 * Tests only, not 0: entries of the system file that name map blocks, and
 * entries of a node. They change what is read from the disk, so they are
 * set before the file system is made.
 */
extern uint32_t vibefs_imap_test_direct, vibefs_imap_test_fan;

/* Map blocks that an index of nroot entries in its file can name. */
uint32_t vibefs_imap_capacity(uint32_t nroot);
/* The path to the entry of map block k, below the capacity. */
void	vibefs_imap_path(uint32_t nroot, uint32_t k,
	    struct vibefs_imap_path *p);

struct vibefs_ichunk {
	vibefs_baddr_t	ic_addr;	/* first block; 0 = no chunk */
	uint64_t	ic_free;	/* bit n: inode n of the chunk */
	uint32_t	ic_epoch;	/* raised when placed or moved */
	uint32_t	ic_flags;	/* none defined yet */
};

struct vibefs_imap {
	struct vibefs_ichunk **im_blk;	/* one array per map block */
	uint32_t	im_nblocks;
	uint32_t	im_room;	/* pointers in im_blk */
};

void	vibefs_imap_init(struct vibefs_imap *m);
void	vibefs_imap_destroy(struct vibefs_imap *m);
/* One more map block at the end, with no chunk. 0, ENOMEM or EFBIG. */
int	vibefs_imap_add_block(struct vibefs_imap *m);
/* Takes back the last map block, if it has no chunk. */
void	vibefs_imap_remove_block(struct vibefs_imap *m);
/* Chunks the map covers. */
uint64_t vibefs_imap_nchunks(const struct vibefs_imap *m);
/* Chunk c, or NULL past the end. */
struct vibefs_ichunk *vibefs_imap_chunk(const struct vibefs_imap *m,
	    uint64_t c);

/* The block that holds inode ino. ENOENT: no chunk there. */
int	vibefs_imap_lookup(const struct vibefs_imap *m, vibefs_ino_t ino,
	    vibefs_baddr_t *addr);
/* Is ino an inode in use? */
int	vibefs_imap_used(const struct vibefs_imap *m, vibefs_ino_t ino);

/*
 * A new chunk at addr in entry c, all its inodes free (but the reserved
 * ones). EEXIST if the entry has a chunk; EINVAL past the end.
 */
int	vibefs_imap_place(struct vibefs_imap *m, uint64_t c,
	    vibefs_baddr_t addr);
/* The chunk now at addr. ENOENT if entry c has none. */
int	vibefs_imap_move(struct vibefs_imap *m, uint64_t c,
	    vibefs_baddr_t addr);
/* Entry c gives up its chunk. EBUSY if an inode of it is in use. */
int	vibefs_imap_drop(struct vibefs_imap *m, uint64_t c);

/* Takes the lowest free inode of chunk c. ENOSPC if it has none. */
int	vibefs_imap_alloc(struct vibefs_imap *m, uint64_t c,
	    vibefs_ino_t *ino);
/*
 * Gives ino back. EINVAL if it is not in use. *empty: no inode of the
 * chunk is in use any more.
 */
int	vibefs_imap_free(struct vibefs_imap *m, vibefs_ino_t ino, int *empty);

/*
 * Map block k as the image of one of its two copies, at self, without
 * checksum (the writer seals it).
 */
void	vibefs_imap_encode(const struct vibefs_imap *m, uint32_t k,
	    struct vibefs_imap_block *b, vibefs_baddr_t self, uint64_t version,
	    const vibefs_uuid_t *meta_uuid);
/*
 * Checks a copy of map block k read at self: VIBEFS_CHK_OK or what is
 * wrong. Does not change the map.
 */
int	vibefs_imap_check(const struct vibefs_imap_block *b, uint32_t k,
	    vibefs_baddr_t self, uint32_t seed, const vibefs_uuid_t *meta_uuid);
/* Takes block k (below im_nblocks) from a copy that passed the check. */
void	vibefs_imap_decode(struct vibefs_imap *m, uint32_t k,
	    const struct vibefs_imap_block *b);
/*
 * Which of two copies to believe: the good one with the higher version,
 * 0 or 1; -1 if neither is good.
 */
int	vibefs_imap_pick(const struct vibefs_imap_block *a, int achk,
	    const struct vibefs_imap_block *b, int bchk);

#endif /* VIBEFS_IMAP_H_ */
