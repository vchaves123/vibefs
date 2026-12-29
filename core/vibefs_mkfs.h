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
 * Creating a file system: what newfs_vibefs does, as a library so that
 * tests and other tools can use it.
 *
 * Each device is treated as a whole disk: it gets a GPT with a single
 * Vibe FS partition, labels and regions. Regions are numbered in order
 * across the devices; region 0 is the first region of the first device
 * and holds the system inodes and the root directory (A.16). The second
 * copy of its critical metadata (vibefs_crit.h, R31) is written at the
 * end of the last region of the last device. Each device has its own
 * region map (vibefs_dmap.h) in its first region.
 */

#ifndef VIBEFS_MKFS_H
#define VIBEFS_MKFS_H

#include <stddef.h>
#include <stdint.h>

#include "vibefs_format.h"
#include "vibefs_gpt.h"
#include "vibefs_os.h"

struct vibefs_mkfs_params {
	const char	*mp_name;		/* file system name */
	unsigned	mp_data_shift;		/* log2 of the data block */
	/* log2 of the region; VIBEFS_MKFS_REGION_AUTO: by the disk size. */
	unsigned	mp_region_shift;
	uint32_t	mp_uid;			/* owner of the root directory */
	uint32_t	mp_gid;
	int		mp_multihost;		/* COMPAT_MULTIHOST */
	uint32_t	mp_hb_slots;		/* heartbeat slots */
	uint64_t	mp_journal_blocks;	/* 4 KiB blocks of the journal */
	/*
	 * For the tests: take a journal under VIBEFS_MKFS_JOURNAL_MIN, as
	 * older file systems have, so that it fills soon.
	 */
	int		mp_journal_small;
};

/*
 * The automatic region size is 1 GiB, doubled while a disk would have
 * more regions than this.
 */
#define VIBEFS_MKFS_REGION_AUTO		0
#define VIBEFS_MKFS_REGIONS_PER_DISK	4096

/* The region size for a disk of this many bytes, as its log2. */
unsigned vibefs_mkfs_region_shift(uint64_t bytes);

/*
 * Every file system has a journal.  mp_journal_blocks: this value (what
 * vibefs_mkfs_defaults gives) for the size vibefs_mkfs_journal_default
 * gives, else from VIBEFS_MKFS_JOURNAL_MIN blocks to 1 GiB.
 */
#define VIBEFS_MKFS_JOURNAL_DEFAULT	UINT64_MAX

/* The smallest journal newfs makes: 4 MiB. */
#define VIBEFS_MKFS_JOURNAL_MIN		1024u

/* Up to this many heartbeat slots at newfs. */
#define VIBEFS_MKFS_HB_SLOTS_MAX	4096

/* Where everything goes on one device. Positions in 4 KiB blocks. */
struct vibefs_mkfs_disk {
	struct vibefs_gpt_layout md_gpt;
	uint64_t	md_part_off;		/* bytes from the device start */
	uint64_t	md_part_blocks;		/* partition size */
	uint64_t	md_first_pos;		/* first region, physical */
	uint64_t	md_nfull;		/* full regions */
	uint32_t	md_last_blocks;		/* smaller last region; 0 = none */
	uint64_t	md_nregions;
	uint32_t	md_first_region;	/* logical number of the first */
	uint32_t	md_map_blocks;		/* of each copy of its map */
};

struct vibefs_mkfs_result {
	vibefs_uuid_t	mr_fs_uuid;
	vibefs_uuid_t	mr_meta_uuid;
	uint32_t	mr_nregions;
	uint64_t	mr_total_blocks;	/* 4 KiB blocks in all regions */
	uint64_t	mr_free_blocks;
	vibefs_ino_t	mr_root;		/* root of subvolume 0 */
	uint64_t	mr_journal_blocks;
	unsigned	mr_region_shift;
};

/*
 * The default journal for a file system of total_blocks (4 KiB blocks):
 * 0.1%, from 32 MiB to 1 GiB, but not over an eighth of the file system,
 * and never under VIBEFS_MKFS_JOURNAL_MIN. vibefs_mkfs also keeps it
 * within half of region 0, where the journal lives.
 */
uint64_t vibefs_mkfs_journal_default(uint64_t total_blocks);

/*
 * Makes the block at addr of the log table of a file system with one node:
 * entry 0 says the journal is blocks long.  For newfs and fsck.
 */
void	vibefs_mkfs_log_table(void *buf, vibefs_baddr_t addr, uint64_t version,
	    const vibefs_uuid_t *meta_uuid, uint64_t blocks);

void	vibefs_mkfs_defaults(struct vibefs_mkfs_params *p);

/* 0 if name is a valid file system name, else EINVAL. */
int	vibefs_mkfs_check_name(const char *name);

/*
 * Checks the parameters and computes the layout of one device. Returns
 * 0, EINVAL or ENOSPC, with a message in msg.
 */
int	vibefs_mkfs_layout(const struct vibefs_mkfs_params *p,
	    const struct vibefs_dev *dev, struct vibefs_mkfs_disk *md,
	    char *msg, size_t msglen);

/*
 * Creates the file system on ndevs devices. Returns 0 or an errno, with
 * a message in msg. res may be NULL.
 */
int	vibefs_mkfs(const struct vibefs_mkfs_params *p,
	    struct vibefs_dev *const *devs, unsigned ndevs,
	    struct vibefs_mkfs_result *res, char *msg, size_t msglen);

/* What vibefs_mkfs_probe can find on a device. */
#define VIBEFS_PROBE_MBR	0x1	/* boot signature 55 AA */
#define VIBEFS_PROBE_GPT	0x2	/* "EFI PART" at 512 or 4096 */
#define VIBEFS_PROBE_LABEL	0x4	/* Vibe FS superblock, with or without GPT */
#define VIBEFS_PROBE_OTHER	0x8	/* another file system, swap or LVM */

int	vibefs_mkfs_clear(struct vibefs_dev *dev, const void *zero);
int	vibefs_mkfs_probe_part(struct vibefs_dev *dev, uint64_t base,
	    uint64_t size, int *found);
int	vibefs_mkfs_probe(struct vibefs_dev *dev, int *found);

#endif /* !VIBEFS_MKFS_H */
