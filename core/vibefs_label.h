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
 * Labels (A.3): the superblock and the member list, 64 KiB, at physical
 * position 16 of the partition (primary) and in its last 64 KiB (backup).
 */

#ifndef VIBEFS_LABEL_H
#define VIBEFS_LABEL_H

#include <stdint.h>

#include "vibefs_format.h"
#include "vibefs_os.h"

/* Position of the backup label, in 4 KiB blocks from the partition. */
static inline uint64_t
vibefs_label_backup_pos(uint64_t part_blocks)
{
	return part_blocks - VIBEFS_LABEL_BLOCKS;
}

/*
 * Writes one label at physical position pos. The superblock comes ready
 * except for its own address and checksum: its header gives the
 * generation (h_version) and the meta_uuid (h_fs_id). part_off is the
 * byte offset of the partition on the device.
 */
int	vibefs_label_write(struct vibefs_dev *dev, uint64_t part_off,
	    uint64_t pos, const struct vibefs_sb *sb,
	    const struct vibefs_member *members, uint32_t nmembers);

/*
 * Reads and checks one label. Returns an errno for I/O and allocation
 * failures; otherwise 0, with *chk = VIBEFS_CHK_OK or the first problem
 * found. members may be NULL; if not, it has room for
 * VIBEFS_MEMBERS_MAX entries.
 */
int	vibefs_label_read(struct vibefs_dev *dev, uint64_t part_off,
	    uint64_t pos, struct vibefs_sb *sb, struct vibefs_member *members,
	    uint32_t *nmembers, int *chk);

#endif /* !VIBEFS_LABEL_H */
