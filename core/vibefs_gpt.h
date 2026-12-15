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
 * GPT of a whole disk used by Vibe FS (A.15): protective MBR, primary
 * and backup headers, 128 entries and a single partition that starts at
 * 1 MiB and ends at the last 1 MiB boundary before the backup GPT.
 */

#ifndef VIBEFS_GPT_H
#define VIBEFS_GPT_H

#include <stdint.h>

#include "vibefs_format.h"
#include "vibefs_os.h"

#define VIBEFS_GPT_ENTRIES_BYTES (VIBEFS_GPT_ENTRIES * VIBEFS_GPT_ENTRY_SIZE)

/* Where everything goes on a disk of a given size; all in sectors. */
struct vibefs_gpt_layout {
	uint32_t	gl_sector;		/* logical sector, bytes */
	uint64_t	gl_sectors;		/* disk size */
	uint64_t	gl_entry_sectors;	/* size of the entry array */
	uint64_t	gl_first_usable;
	uint64_t	gl_last_usable;
	uint64_t	gl_part_first;
	uint64_t	gl_part_last;		/* inclusive */
};

/*
 * Computes the layout. EINVAL if the sector size is not a power of two
 * from 512 to 4096, ENOSPC if the disk has no room for a partition.
 */
int	vibefs_gpt_layout(uint64_t disk_bytes, uint32_t sector,
	    struct vibefs_gpt_layout *gl);

static inline uint64_t
vibefs_gpt_part_offset(const struct vibefs_gpt_layout *gl)
{
	return gl->gl_part_first * gl->gl_sector;
}

static inline uint64_t
vibefs_gpt_part_bytes(const struct vibefs_gpt_layout *gl)
{
	return (gl->gl_part_last - gl->gl_part_first + 1) * gl->gl_sector;
}

/*
 * Writes the protective MBR and both GPT copies. The partition GUID is
 * the dev_uuid; name is the file system name, without "vibefs:".
 */
int	vibefs_gpt_write(struct vibefs_dev *dev,
	    const struct vibefs_gpt_layout *gl, const vibefs_uuid_t *disk_guid,
	    const vibefs_uuid_t *part_guid, const char *name);

/*
 * Is the entry array (VIBEFS_GPT_ENTRIES_BYTES bytes) exactly what
 * vibefs_gpt_write puts there for this layout and file system name, for any
 * partition GUID? Used to recognize what an interrupted write left behind.
 */
int	vibefs_gpt_entries_match(const uint8_t *entries,
	    const struct vibefs_gpt_layout *gl, const char *name);

/* What vibefs_gpt_read found. */
struct vibefs_gpt_info {
	uint64_t	gi_self;		/* LBA of the header read */
	uint64_t	gi_alt;
	uint64_t	gi_first_usable;
	uint64_t	gi_last_usable;
	uint64_t	gi_entries_lba;
	vibefs_uuid_t	gi_disk_guid;		/* text order */
	unsigned	gi_index;		/* entry of the partition */
	vibefs_uuid_t	gi_part_guid;		/* text order */
	uint64_t	gi_part_first;
	uint64_t	gi_part_last;		/* inclusive */
	char		gi_name[VIBEFS_GPT_NAME_CHARS + 1];	/* '?' if not ASCII */
	unsigned	gi_others;	/* other entries in use (any type) */
};

/*
 * Reads and checks the primary (backup = 0) or backup GPT, assuming the
 * given sector size, and finds the Vibe FS partition. Returns 0, an I/O
 * errno, ENOENT if there is no GPT signature, EBADMSG if a checksum or
 * field is wrong, or ENXIO if there is no Vibe FS partition.
 */
int	vibefs_gpt_read(struct vibefs_dev *dev, uint32_t sector, int backup,
	    struct vibefs_gpt_info *gi);

#endif /* !VIBEFS_GPT_H */
