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
 * A region's header and space bitmap held in memory (A.6, A.7), for
 * tools that build or read a whole region at once.
 */

#ifndef VIBEFS_REGION_H
#define VIBEFS_REGION_H

#include <stdint.h>

#include "vibefs_format.h"
#include "vibefs_os.h"

struct vibefs_region_img {
	uint32_t	ri_region;		/* logical number */
	uint32_t	ri_size;		/* 4 KiB blocks */
	uint32_t	ri_nbm;			/* bitmap blocks */
	struct vibefs_region_hdr *ri_hdr;
	struct vibefs_bitmap_block *ri_bm;	/* ri_nbm blocks */
};

/*
 * Sets up an empty region of size blocks whose bitmap covers full_size
 * blocks (a full region). The header, the bitmap blocks and every bit
 * past the end of the region are marked in use.
 */
int	vibefs_region_img_init(struct vibefs_region_img *ri, uint32_t region,
	    uint32_t size, uint32_t full_size);
void	vibefs_region_img_free(struct vibefs_region_img *ri);

/* First block after the header and the bitmap. */
static inline uint32_t
vibefs_region_img_first_free(const struct vibefs_region_img *ri)
{
	return 1 + ri->ri_nbm;
}

void	vibefs_region_img_mark(struct vibefs_region_img *ri, uint32_t first,
	    uint32_t count);

/* Free blocks and the longest free run, both in 4 KiB blocks. */
void	vibefs_region_img_count(const struct vibefs_region_img *ri,
	    uint32_t *free_blocks, uint32_t *largest);

/*
 * Fills in the header (free counters from the bitmap; free_inodes and
 * igroup_root from the caller) and the bitmap block headers, and seals
 * them all.
 */
void	vibefs_region_img_finish(struct vibefs_region_img *ri,
	    const vibefs_uuid_t *meta_uuid, uint32_t free_inodes,
	    vibefs_baddr_t igroup_root);

/* Writes header and bitmap at byte offset off of the device. */
int	vibefs_region_img_write(const struct vibefs_region_img *ri,
	    struct vibefs_dev *dev, uint64_t off);

/*
 * Reads header and bitmap from byte offset off and checks them. Returns
 * an errno for I/O and allocation failures; otherwise 0, with *chk set.
 * On success the caller frees ri with vibefs_region_img_free.
 */
int	vibefs_region_img_read(struct vibefs_region_img *ri,
	    struct vibefs_dev *dev, uint64_t off, uint32_t region,
	    uint32_t full_size, const vibefs_uuid_t *meta_uuid, int *chk);

#endif /* !VIBEFS_REGION_H */
