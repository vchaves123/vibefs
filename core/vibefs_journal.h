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
 * The journal: a physical redo log of whole metadata blocks (A.17).
 *
 * The log is a run of consecutive blocks of region 0 that the log table
 * points to (entry 0, by inode). Block 0 of the run is the journal
 * superblock, which says which transaction was the last one applied to
 * its place. A transaction is one group of blocks written after it, from
 * block 1:
 *
 *	descriptor blocks (the addresses of the images)
 *	the images, 4 KiB each
 *	the commit block (the checksum of everything before it)
 *
 * The cache writes a transaction when it syncs, with every metadata block
 * that is dirty at a moment when no operation is half done; once the commit
 * block is on stable storage the transaction is certain, and the blocks
 * are then written to their places and the superblock is told. There is
 * never more than one transaction in the log: the next one starts only
 * after the superblock says the last one is applied, so the log needs no
 * circular bookkeeping, and the replay of a transaction that was applied
 * is harmless (the images are whole blocks).
 *
 * A transaction counts only if its blocks carry the sequence number that
 * follows the superblock's and the checksum in the commit block matches
 * what was read: a write that stopped half way never does.
 */

#ifndef VIBEFS_JOURNAL_H
#define VIBEFS_JOURNAL_H

#include <stdint.h>

#include "vibefs_format.h"
#include "vibefs_fsread.h"

#define VIBEFS_MAGIC_JSB	0x42534a56u	/* "VJSB" */
#define VIBEFS_MAGIC_JTX	0x58544a56u	/* "VJTX" */
#define VIBEFS_MAGIC_JCM	0x4d434a56u	/* "VJCM" */
#define VIBEFS_JVERSION		1

/* The first 64 bytes of every block of the journal. */
struct vibefs_jhdr {
	vibefs_le32_t	jh_magic;
	vibefs_le32_t	jh_crc;		/* of the block, this field as zero */
	vibefs_le64_t	jh_seq;		/* superblock: last applied */
	vibefs_le32_t	jh_count;	/* images of the transaction */
	vibefs_le32_t	jh_ndesc;	/* descriptor blocks */
	vibefs_le64_t	jh_size;	/* superblock: blocks of the log */
	vibefs_le32_t	jh_chain;	/* commit: checksum of the rest */
	vibefs_le32_t	jh_version;	/* superblock */
	vibefs_uuid_t	jh_meta;	/* meta_uuid of the file system */
	uint8_t		jh_reserved[8];
};

#define VIBEFS_JHDR_SIZE	64
#define VIBEFS_JADDRS_PER_BLOCK	((VIBEFS_META_SIZE - VIBEFS_JHDR_SIZE) / 8)

_Static_assert(sizeof(struct vibefs_jhdr) == VIBEFS_JHDR_SIZE,
    "journal header size");

/* The log of a file system, in memory. */
struct vibefs_journal;

/*
 * Finds the journal of fs (the log table, entry 0) and reads its
 * superblock. ENOENT: the LOG feature is not set (made by an older version,
 * without a journal); ENOTSUP: the superblock is whole and of an unknown
 * version; EBADMSG: the table
 * or the superblock is damaged.
 */
int	vibefs_journal_open(struct vibefs_fs *fs, struct vibefs_journal **jp);
void	vibefs_journal_close(struct vibefs_journal *j);

/* The most images one transaction can hold. */
uint32_t vibefs_journal_capacity(const struct vibefs_journal *j);
/* Blocks of the whole log, the superblock included. */
uint64_t vibefs_journal_size(const struct vibefs_journal *j);
/* Sequence number of the last transaction applied. */
uint64_t vibefs_journal_last(const struct vibefs_journal *j);
/* Address of block 0 of the log (the superblock). */
vibefs_baddr_t vibefs_journal_base(const struct vibefs_journal *j);

/*
 * Is there a committed transaction that was not applied? *seq is its
 * sequence number, *count its images.
 */
int	vibefs_journal_pending(struct vibefs_journal *j, int *pending,
	    uint64_t *seq, uint32_t *count);

/*
 * Applies the committed transaction, if there is one, and marks it
 * applied. *count: the images written (0 if none).
 */
int	vibefs_journal_replay(struct vibefs_journal *j, uint32_t *count);

/*
 * Writes a transaction of n images (addrs[i] has images[i], 4 KiB each)
 * and empties the write caches of the disks, so that it is certain when
 * this returns 0. E2BIG: more than vibefs_journal_capacity images; the
 * caller splits. The previous transaction must have been marked applied.
 */
int	vibefs_journal_commit(struct vibefs_journal *j, uint32_t n,
	    const vibefs_baddr_t *addrs, const uint8_t *const *images);

/*
 * The transaction just committed is in its places (the caller wrote the
 * images and emptied the caches): records it in the superblock.
 */
int	vibefs_journal_applied(struct vibefs_journal *j);

/*
 * Makes the journal superblock of a log at block 0 of the run that
 * starts at block (blocks long), for newfs; meta is the meta_uuid. buf
 * is a 4 KiB block that receives it.
 */
void	vibefs_journal_mkfs_sb(void *buf, uint64_t blocks,
	    const vibefs_uuid_t *meta);

#endif /* !VIBEFS_JOURNAL_H */
