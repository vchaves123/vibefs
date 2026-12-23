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
 * Second copy of the critical metadata of region 0 (R31).
 *
 * Critical blocks, all in region 0:
 *   - the block of inodes that holds the eight system inodes (slots 0 to
 *     7 of the first inode group);
 *   - every block of the region map;
 *   - every block of the device table.
 * Their second copy is an area of consecutive blocks, in another region
 * (on another disk if there is more than one), that the superblock
 * points to by disk and physical position. Block i of the area holds the
 * copy of critical block i, in this order: the system inodes, the blocks
 * of the region map in file order, the blocks of the device table in
 * file order. The copy is the very same bytes as the original, so each
 * block checks itself (magic, checksum, own address, fs id) wherever it
 * is, and the area needs no directory of its own: the system inodes,
 * which are its first block, say where the others came from.
 *
 * Writing a critical block: original, flush of its disk, copy, flush of
 * its disk. When the write returns, both copies are on stable storage;
 * at every instant before that, at most one of them is being changed and
 * the other holds a complete block, so a crash never leaves both
 * invalid.
 *
 * Reading: both copies are read; of those that pass their checks, the
 * one with the greater version wins (the original if equal). A block of
 * inodes is judged inode by inode, because each inode has its own
 * checksum and version. A copy that does not pass, or cannot be read, is
 * ignored as long as the other does.
 *
 * Repair (vibefs_crit_repair, called when mounting for writing and by
 * vibefsdebug critical -r) writes the winner over the copy that lost,
 * original first, so it never touches the only good copy.
 *
 * The description is read when the file system is opened. The system
 * files that matter (region map, device table) must be laid out as
 * consecutive extents inside their inodes, and the code that one day
 * grows them has to rebuild the area and the superblock fields.
 */

#ifndef VIBEFS_CRIT_H
#define VIBEFS_CRIT_H

#include <stddef.h>
#include <stdint.h>

#include "vibefs_format.h"
#include "vibefs_os.h"

struct vibefs_fs;

/* The extents of a system file: all of them live in its inode. */
#define VIBEFS_CRIT_EXT_MAX	VIBEFS_INO_EXTENTS_MAX

struct vibefs_crit_ext {
	uint64_t	ce_off;		/* first block of the file */
	vibefs_baddr_t	ce_addr;
	uint32_t	ce_len;
};

enum {
	VIBEFS_CRIT_RMAP,
	VIBEFS_CRIT_DEVS,
	VIBEFS_CRIT_IMAP,	/* the index of the inode map */
	VIBEFS_CRIT_NFILES
};

struct vibefs_crit_file {
	vibefs_ino_t	cf_ino;
	uint32_t	cf_nblocks;
	unsigned	cf_next;
	struct vibefs_crit_ext cf_ext[VIBEFS_CRIT_EXT_MAX];
};

/* Kinds of critical block. */
#define VIBEFS_CRIT_K_INODES	0
#define VIBEFS_CRIT_K_RMAP	1
#define VIBEFS_CRIT_K_DEVS	2
#define VIBEFS_CRIT_K_IMAP	3

/*
 * Where the copy is and what it covers; part of struct vibefs_fs.
 *
 * cr_lock guards the description (everything but the lock itself) against
 * the grow of a mounted file system, which replaces it (vibefs_crit_install).
 * vibefs_crit_read, vibefs_crit_write and vibefs_crit_look hold it shared
 * for the whole operation, I/O included, so a grow that takes it exclusive
 * waits for the writes in flight and every later one sees the new area. Order:
 * after the locks of the cache, before fs_topo (the I/O inside takes that).
 * The functions that walk the description for the tools (vibefs_crit_get,
 * vibefs_crit_count, vibefs_crit_repair) do not lock: they run with the file
 * system closed to writers (a tool, or the mount before the cache starts).
 */
struct vibefs_crit {
	vibefs_rwlock_t	cr_lock;
	int		cr_lock_on;	/* the lock exists */
	int		cr_on;		/* set once the description is valid */
	uint32_t	cr_dev;		/* disk of the area */
	uint64_t	cr_pos;		/* its first block on that disk */
	uint32_t	cr_blocks;	/* blocks of the area */
	/* The VIBEFS_SINO_BLOCKS blocks of the system inodes. */
	vibefs_baddr_t	cr_ino_addr;
	struct vibefs_crit_file cr_file[VIBEFS_CRIT_NFILES];
};

/* One critical block. */
struct vibefs_crit_blk {
	unsigned	cb_kind;	/* VIBEFS_CRIT_K_* */
	uint32_t	cb_index;	/* block of its file; 0 for the inodes */
	uint32_t	cb_mirror;	/* block of the area that holds the copy */
	vibefs_baddr_t	cb_addr;	/* the original */
};

/* Parts of a critical block judged one by one: 8 inodes, or the block. */
#define VIBEFS_CRIT_UNITS	VIBEFS_INODES_PER_BLOCK

/* State of a unit, or of a block (the worst of its units). */
#define VIBEFS_CRIT_OK		0	/* both valid and identical */
#define VIBEFS_CRIT_DIFF	1	/* both valid, not identical */
#define VIBEFS_CRIT_BAD0	2	/* original bad, copy good */
#define VIBEFS_CRIT_BAD1	3	/* copy bad, original good */
#define VIBEFS_CRIT_LOST	4	/* neither is good */
#define VIBEFS_CRIT_MIXED	5	/* a block: its units differ in state */

/*
 * Both copies of one critical block as they are on the disks. 12 KiB:
 * allocate it.
 */
struct vibefs_crit_look {
	uint8_t		cl_raw[2][VIBEFS_META_SIZE];
	/* What a reader gets: the winner of each unit. */
	uint8_t		cl_best[VIBEFS_META_SIZE];
	int		cl_err[2];		/* errno of reading copy c */
	int		cl_chk[2][VIBEFS_CRIT_UNITS];	/* VIBEFS_CHK_* */
	uint64_t	cl_ver[2][VIBEFS_CRIT_UNITS];	/* if valid */
	uint8_t		cl_win[VIBEFS_CRIT_UNITS];	/* winning copy */
	int		cl_state[VIBEFS_CRIT_UNITS];	/* VIBEFS_CRIT_* */
	unsigned	cl_nunits;
};

struct vibefs_crit_repair {
	uint32_t	rp_blocks;	/* critical blocks looked at */
	uint32_t	rp_fixed;	/* blocks in which a copy was rewritten */
	uint32_t	rp_lost;	/* blocks with a unit good in neither */
	uint32_t	rp_failed;	/* rewrites that failed */
	int		rp_error;	/* the first errno of those */
};

/*
 * Reads the description from the superblock of fs and the system inodes
 * (from the better copy). The file system is not fully open yet: only
 * the labels and the geometry are. 0, or EBADMSG with a message when
 * there is no valid description or the block of the system inodes is
 * damaged in both copies.
 */
int	vibefs_crit_init(struct vibefs_fs *fs, char *msg, size_t msglen);
/* Destroys the lock; the file system is going away. */
void	vibefs_crit_destroy(struct vibefs_fs *fs);
/*
 * Replaces the description (area and files) by *nc, as the grow of a
 * mounted file system does once the new area is written. The lock of nc is
 * ignored. A write of a critical block that began before it finishes with
 * the old area; the next one uses the new. If rp is not NULL, the copies are
 * made equal to the originals (as vibefs_crit_repair) before any writer
 * can come in, so a write that raced with the copying of the area is not
 * lost; the result is the one of vibefs_crit_repair.
 */
int	vibefs_crit_install(struct vibefs_fs *fs, const struct vibefs_crit *nc,
	    struct vibefs_crit_repair *rp);

/* Number of critical blocks (the area has as many), 0 if not described. */
uint32_t vibefs_crit_count(const struct vibefs_fs *fs);

/* The i-th critical block. EINVAL if i is out of range. */
int	vibefs_crit_get(const struct vibefs_fs *fs, uint32_t i,
	    struct vibefs_crit_blk *cb);

/* Reads both copies and judges them; never fails, errors go in *l. */
void	vibefs_crit_look(struct vibefs_fs *fs, const struct vibefs_crit_blk *cb,
	    struct vibefs_crit_look *l);

/* The worst state of the units of a look (VIBEFS_CRIT_*). */
int	vibefs_crit_state(const struct vibefs_crit_look *l);

/* Why copy c of unit u is not good, in a few words ("ok" if it is). */
void	vibefs_crit_why(const struct vibefs_crit_look *l, int c, unsigned u,
	    char *buf, size_t len);

const char *vibefs_crit_kind_str(unsigned kind);
const char *vibefs_crit_state_str(int state);

/*
 * Used by vibefs_fs_read and vibefs_fs_write for every block address: if
 * addr is a critical block, *handled is set and the block is read from
 * both copies (the winner is returned) or written to both; otherwise
 * *handled is 0 and nothing was done.
 */
int	vibefs_crit_read(struct vibefs_fs *fs, vibefs_baddr_t addr, void *buf,
	    int *handled);
/* Is any of the n blocks from addr a critical block? */
int	vibefs_crit_overlaps(struct vibefs_fs *fs, vibefs_baddr_t addr, uint32_t n);
int	vibefs_crit_write(struct vibefs_fs *fs, vibefs_baddr_t addr,
	    const void *buf, int *handled);

/*
 * Rewrites, in every critical block, the copy that lost. Needs a file
 * system open for writing. Returns 0, or ENOMEM; failures to write are
 * counted in *rp.
 */
int	vibefs_crit_repair(struct vibefs_fs *fs, struct vibefs_crit_repair *rp);

#endif /* !VIBEFS_CRIT_H */
