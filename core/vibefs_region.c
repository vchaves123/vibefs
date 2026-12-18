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

#include "vibefs_crc.h"
#include "vibefs_meta.h"
#include "vibefs_region.h"

static int
region_img_alloc(struct vibefs_region_img *ri, uint32_t region,
    uint32_t size, uint32_t full_size)
{
	memset(ri, 0, sizeof(*ri));
	ri->ri_region = region;
	ri->ri_size = size;
	ri->ri_nbm = vibefs_bitmap_blocks(full_size);
	if (size > full_size || size < 1 + ri->ri_nbm)
		return EINVAL;
	ri->ri_hdr = vibefs_os_alloc(sizeof(*ri->ri_hdr));
	ri->ri_bm = vibefs_os_alloc((size_t)ri->ri_nbm * sizeof(*ri->ri_bm));
	if (ri->ri_hdr == NULL || ri->ri_bm == NULL) {
		vibefs_region_img_free(ri);
		return ENOMEM;
	}
	return 0;
}

int
vibefs_region_img_init(struct vibefs_region_img *ri, uint32_t region,
    uint32_t size, uint32_t full_size)
{
	uint64_t bits;
	int error;

	error = region_img_alloc(ri, region, size, full_size);
	if (error != 0)
		return error;
	vibefs_region_img_mark(ri, 0, 1 + ri->ri_nbm);
	bits = (uint64_t)ri->ri_nbm * VIBEFS_BITMAP_BITS;
	vibefs_bitmap_set(ri->ri_bm, size, (uint32_t)(bits - size));
	return 0;
}

void
vibefs_region_img_free(struct vibefs_region_img *ri)
{
	if (ri->ri_bm != NULL)
		vibefs_os_free(ri->ri_bm, (size_t)ri->ri_nbm *
		    sizeof(*ri->ri_bm));
	if (ri->ri_hdr != NULL)
		vibefs_os_free(ri->ri_hdr, sizeof(*ri->ri_hdr));
	ri->ri_bm = NULL;
	ri->ri_hdr = NULL;
}

void
vibefs_region_img_mark(struct vibefs_region_img *ri, uint32_t first,
    uint32_t count)
{
	vibefs_bitmap_set(ri->ri_bm, first, count);
}

void
vibefs_region_img_count(const struct vibefs_region_img *ri,
    uint32_t *free_blocks, uint32_t *largest)
{
	uint32_t n = 0, bit, run = 0, best = 0, nfree = 0;
	uint8_t byte;

	while (n < ri->ri_size) {
		bit = n % VIBEFS_BITMAP_BITS;
		byte = ri->ri_bm[n / VIBEFS_BITMAP_BITS].bm_bits[bit / 8];
		/* Whole bytes at a time when they are all free or all used. */
		if (bit % 8 == 0 && ri->ri_size - n >= 8 &&
		    (byte == 0 || byte == 0xff)) {
			if (byte == 0) {
				run += 8;
				nfree += 8;
			} else {
				if (run > best)
					best = run;
				run = 0;
			}
			n += 8;
			continue;
		}
		if ((byte >> (bit % 8)) & 1) {
			if (run > best)
				best = run;
			run = 0;
		} else {
			run++;
			nfree++;
		}
		n++;
	}
	if (run > best)
		best = run;
	*free_blocks = nfree;
	*largest = best;
}

void
vibefs_region_img_finish(struct vibefs_region_img *ri,
    const vibefs_uuid_t *meta_uuid, uint32_t free_inodes,
    vibefs_baddr_t igroup_root)
{
	struct vibefs_region_hdr *rh = ri->ri_hdr;
	struct vibefs_hdr_bitmap *hb;
	uint32_t seed, nfree, largest, i;

	seed = vibefs_meta_crc_seed(meta_uuid);
	for (i = 0; i < ri->ri_nbm; i++) {
		vibefs_hdr_init(&ri->ri_bm[i].bm_hdr, VIBEFS_MAGIC_BITMAP,
		    vibefs_baddr(ri->ri_region, 1 + i), 1, meta_uuid,
		    vibefs_baddr(ri->ri_region, 0), VIBEFS_T_NONE, 0);
		hb = (struct vibefs_hdr_bitmap *)ri->ri_bm[i].bm_hdr.h_specific;
		vibefs_le32_set(&hb->hb_first, i * VIBEFS_BITMAP_BITS);
		vibefs_hdr_seal(&ri->ri_bm[i], seed);
	}

	vibefs_region_img_count(ri, &nfree, &largest);
	memset(rh, 0, sizeof(*rh));
	vibefs_hdr_init(&rh->rh_hdr, VIBEFS_MAGIC_REGION,
	    vibefs_baddr(ri->ri_region, 0), 1, meta_uuid, 0, VIBEFS_T_NONE, 0);
	vibefs_le32_set(&rh->rh_region, ri->ri_region);
	vibefs_le32_set(&rh->rh_size, ri->ri_size);
	rh->rh_state = VIBEFS_REGION_ACTIVE;
	rh->rh_type = VIBEFS_RTYPE_MIXED;
	vibefs_le16_set(&rh->rh_owner, 0);
	vibefs_le32_set(&rh->rh_bitmap_blocks, ri->ri_nbm);
	vibefs_le32_set(&rh->rh_free_blocks, nfree);
	vibefs_le32_set(&rh->rh_free_inodes, free_inodes);
	vibefs_le32_set(&rh->rh_largest_free, largest);
	vibefs_le64_set(&rh->rh_igroup_root, igroup_root);
	vibefs_hdr_seal(rh, seed);
}

int
vibefs_region_img_write(const struct vibefs_region_img *ri,
    struct vibefs_dev *dev, uint64_t off)
{
	int error;

	/*
	 * The bitmap first, the header (which says what the bitmap holds)
	 * after it, with the first on the disk before: a stop in between
	 * leaves a header that is older than the bitmap, which the next mount
	 * corrects from the bitmap, and not the other way round.
	 */
	error = vibefs_dev_write(dev, off + VIBEFS_META_SIZE, ri->ri_bm,
	    (size_t)ri->ri_nbm * sizeof(*ri->ri_bm));
	if (error == 0)
		error = vibefs_dev_flush(dev);
	if (error != 0)
		return error;
	return vibefs_dev_write(dev, off, ri->ri_hdr, sizeof(*ri->ri_hdr));
}

/* Checks a region read from disk; VIBEFS_CHK_* */
static int
region_img_check(const struct vibefs_region_img *ri, uint32_t seed,
    const vibefs_uuid_t *meta_uuid)
{
	const struct vibefs_region_hdr *rh = ri->ri_hdr;
	const struct vibefs_hdr_bitmap *hb;
	uint64_t n, bits;
	uint32_t i, nfree, largest;
	int c;

	for (i = 0; i < ri->ri_nbm; i++) {
		c = vibefs_hdr_check(&ri->ri_bm[i], seed, VIBEFS_MAGIC_BITMAP,
		    vibefs_baddr(ri->ri_region, 1 + i), meta_uuid);
		if (c != VIBEFS_CHK_OK)
			return c;
		hb = (const struct vibefs_hdr_bitmap *)
		    ri->ri_bm[i].bm_hdr.h_specific;
		if (vibefs_le64_get(&ri->ri_bm[i].bm_hdr.h_owner) !=
		    vibefs_baddr(ri->ri_region, 0) ||
		    vibefs_le32_get(&hb->hb_first) != i * VIBEFS_BITMAP_BITS)
			return VIBEFS_CHK_FIELD;
	}

	/* Header, bitmap and everything past the end are in use. */
	bits = (uint64_t)ri->ri_nbm * VIBEFS_BITMAP_BITS;
	for (n = 0; n < bits; n++) {
		if (n == 1 + ri->ri_nbm)
			n = ri->ri_size;
		if (n < bits && !vibefs_bitmap_test(ri->ri_bm, (uint32_t)n))
			return VIBEFS_CHK_FIELD;
	}

	vibefs_region_img_count(ri, &nfree, &largest);
	if (rh->rh_state != VIBEFS_REGION_ACTIVE ||
	    vibefs_le32_get(&rh->rh_free_blocks) != nfree ||
	    vibefs_le32_get(&rh->rh_largest_free) > largest)
		return VIBEFS_CHK_FIELD;
	return VIBEFS_CHK_OK;
}

int
vibefs_region_img_read(struct vibefs_region_img *ri, struct vibefs_dev *dev,
    uint64_t off, uint32_t region, uint32_t full_size,
    const vibefs_uuid_t *meta_uuid, int *chk)
{
	struct vibefs_region_hdr *rh;
	uint32_t seed, size;
	int error, c;

	*chk = VIBEFS_CHK_OK;
	memset(ri, 0, sizeof(*ri));
	seed = vibefs_meta_crc_seed(meta_uuid);
	/* A whole block: on the heap, the stack of the kernel is small. */
	rh = vibefs_os_alloc(sizeof(*rh));
	if (rh == NULL)
		return ENOMEM;
	error = vibefs_dev_read(dev, off, rh, sizeof(*rh));
	if (error != 0)
		goto out;
	c = vibefs_hdr_check(rh, seed, VIBEFS_MAGIC_REGION,
	    vibefs_baddr(region, 0), meta_uuid);
	if (c != VIBEFS_CHK_OK) {
		*chk = c;
		goto out;
	}
	size = vibefs_le32_get(&rh->rh_size);
	if (vibefs_le32_get(&rh->rh_region) != region ||
	    vibefs_le32_get(&rh->rh_bitmap_blocks) !=
	    vibefs_bitmap_blocks(full_size)) {
		*chk = VIBEFS_CHK_FIELD;
		goto out;
	}
	error = region_img_alloc(ri, region, size, full_size);
	if (error == EINVAL) {
		*chk = VIBEFS_CHK_FIELD;
		error = 0;
		goto out;
	}
	if (error != 0)
		goto out;
	memcpy(ri->ri_hdr, rh, sizeof(*rh));
	error = vibefs_dev_read(dev, off + VIBEFS_META_SIZE, ri->ri_bm,
	    (size_t)ri->ri_nbm * sizeof(*ri->ri_bm));
	if (error == 0)
		*chk = region_img_check(ri, seed, meta_uuid);
	if (error != 0 || *chk != VIBEFS_CHK_OK)
		vibefs_region_img_free(ri);
out:
	vibefs_os_free(rh, sizeof(*rh));
	return error;
}
