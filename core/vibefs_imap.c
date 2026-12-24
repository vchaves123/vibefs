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

#include "vibefs_imap.h"
#include "vibefs_meta.h"
#include "vibefs_os.h"

#define BLKBYTES	(VIBEFS_IMAP_PER_BLOCK * sizeof(struct vibefs_ichunk))
/* Map blocks counted in 32 bits: some 3 * 10^13 inodes. */
#define NBLOCKS_MAX	(UINT32_MAX - 1)

uint32_t vibefs_imap_test_direct, vibefs_imap_test_fan;

static uint32_t
fan_out(void)
{
	return vibefs_imap_test_fan != 0 ? vibefs_imap_test_fan :
	    VIBEFS_IMAP_IDX_PER_BLOCK;
}

static uint32_t
direct_of(uint32_t nroot)
{
	return vibefs_imap_test_direct != 0 ? vibefs_imap_test_direct :
	    nroot - VIBEFS_IMAP_LEVELS;
}

uint32_t
vibefs_imap_capacity(uint32_t nroot)
{
	uint64_t n = direct_of(nroot), span = 1;
	unsigned l;

	for (l = 0; l < VIBEFS_IMAP_LEVELS && n < NBLOCKS_MAX; l++) {
		span *= fan_out();
		n += span;
	}
	return n < NBLOCKS_MAX ? (uint32_t)n : NBLOCKS_MAX;
}

void
vibefs_imap_path(uint32_t nroot, uint32_t k, struct vibefs_imap_path *p)
{
	uint32_t direct = direct_of(nroot), fan = fan_out();
	uint64_t rest, span = fan;
	unsigned l, d;

	memset(p, 0, sizeof(*p));
	if (k < direct) {
		p->root = k;
		return;
	}
	rest = k - direct;
	for (l = 1; l < VIBEFS_IMAP_LEVELS && rest >= span; l++) {
		rest -= span;
		span *= fan;
	}
	p->root = direct + l - 1;
	p->level = l;
	for (d = l; d-- > 0; rest /= fan)
		p->slot[d] = (uint32_t)(rest % fan);
}

void
vibefs_imap_init(struct vibefs_imap *m)
{
	memset(m, 0, sizeof(*m));
}

void
vibefs_imap_destroy(struct vibefs_imap *m)
{
	uint32_t k;

	for (k = 0; k < m->im_nblocks; k++)
		vibefs_os_free(m->im_blk[k], BLKBYTES);
	if (m->im_blk != NULL)
		vibefs_os_free(m->im_blk, m->im_room * sizeof(*m->im_blk));
	memset(m, 0, sizeof(*m));
}

int
vibefs_imap_add_block(struct vibefs_imap *m)
{
	struct vibefs_ichunk **n, *blk;
	uint32_t room;

	if (m->im_nblocks >= NBLOCKS_MAX)
		return EFBIG;
	if (m->im_nblocks == m->im_room) {
		room = m->im_room != 0 ? m->im_room * 2 : 16;
		n = vibefs_os_alloc(room * sizeof(*n));
		if (n == NULL)
			return ENOMEM;
		if (m->im_blk != NULL) {
			memcpy(n, m->im_blk, m->im_nblocks * sizeof(*n));
			vibefs_os_free(m->im_blk,
			    m->im_room * sizeof(*m->im_blk));
		}
		m->im_blk = n;
		m->im_room = room;
	}
	blk = vibefs_os_alloc(BLKBYTES);
	if (blk == NULL)
		return ENOMEM;
	m->im_blk[m->im_nblocks++] = blk;
	return 0;
}

void
vibefs_imap_remove_block(struct vibefs_imap *m)
{
	const struct vibefs_ichunk *blk;
	uint32_t i;

	if (m->im_nblocks == 0)
		return;
	blk = m->im_blk[m->im_nblocks - 1];
	for (i = 0; i < VIBEFS_IMAP_PER_BLOCK; i++)
		if (blk[i].ic_addr != 0)
			return;
	vibefs_os_free(m->im_blk[--m->im_nblocks], BLKBYTES);
}

uint64_t
vibefs_imap_nchunks(const struct vibefs_imap *m)
{
	return (uint64_t)m->im_nblocks * VIBEFS_IMAP_PER_BLOCK;
}

struct vibefs_ichunk *
vibefs_imap_chunk(const struct vibefs_imap *m, uint64_t c)
{
	if (c >= vibefs_imap_nchunks(m))
		return NULL;
	return &m->im_blk[c / VIBEFS_IMAP_PER_BLOCK]
	    [c % VIBEFS_IMAP_PER_BLOCK];
}

int
vibefs_imap_lookup(const struct vibefs_imap *m, vibefs_ino_t ino,
    vibefs_baddr_t *addr)
{
	const struct vibefs_ichunk *ch;

	ch = vibefs_imap_chunk(m, ino / VIBEFS_ICHUNK_INODES);
	if (ch == NULL || ch->ic_addr == 0)
		return ENOENT;
	*addr = ch->ic_addr +
	    ino % VIBEFS_ICHUNK_INODES / VIBEFS_INODES_PER_BLOCK;
	return 0;
}

static uint64_t
bit_of(vibefs_ino_t ino)
{
	return (uint64_t)1 << (ino % VIBEFS_ICHUNK_INODES);
}

/* The bits of chunk c that may be free. */
static uint64_t
all_free(uint64_t c)
{
	return c == 0 ? ~(((uint64_t)1 << VIBEFS_INO_RESERVED) - 1) :
	    ~(uint64_t)0;
}

int
vibefs_imap_used(const struct vibefs_imap *m, vibefs_ino_t ino)
{
	const struct vibefs_ichunk *ch;

	ch = vibefs_imap_chunk(m, ino / VIBEFS_ICHUNK_INODES);
	return ino >= VIBEFS_INO_RESERVED && ch != NULL && ch->ic_addr != 0 &&
	    !(ch->ic_free & bit_of(ino));
}

int
vibefs_imap_place(struct vibefs_imap *m, uint64_t c, vibefs_baddr_t addr)
{
	struct vibefs_ichunk *ch = vibefs_imap_chunk(m, c);

	if (ch == NULL || addr == 0)
		return EINVAL;
	if (ch->ic_addr != 0)
		return EEXIST;
	ch->ic_addr = addr;
	ch->ic_free = all_free(c);
	ch->ic_epoch++;
	return 0;
}

int
vibefs_imap_move(struct vibefs_imap *m, uint64_t c, vibefs_baddr_t addr)
{
	struct vibefs_ichunk *ch = vibefs_imap_chunk(m, c);

	if (ch == NULL || addr == 0)
		return EINVAL;
	if (ch->ic_addr == 0)
		return ENOENT;
	ch->ic_addr = addr;
	ch->ic_epoch++;
	return 0;
}

int
vibefs_imap_drop(struct vibefs_imap *m, uint64_t c)
{
	struct vibefs_ichunk *ch = vibefs_imap_chunk(m, c);

	if (ch == NULL)
		return EINVAL;
	if (ch->ic_addr == 0)
		return ENOENT;
	if (ch->ic_free != all_free(c))
		return EBUSY;
	ch->ic_addr = 0;
	ch->ic_free = 0;	/* the epoch stays, for the next one */
	return 0;
}

int
vibefs_imap_alloc(struct vibefs_imap *m, uint64_t c, vibefs_ino_t *ino)
{
	struct vibefs_ichunk *ch = vibefs_imap_chunk(m, c);
	unsigned n;

	if (ch == NULL || ch->ic_addr == 0 || ch->ic_free == 0)
		return ENOSPC;
	for (n = 0; !(ch->ic_free & ((uint64_t)1 << n)); n++)
		;
	ch->ic_free &= ~((uint64_t)1 << n);
	*ino = c * VIBEFS_ICHUNK_INODES + n;
	return 0;
}

int
vibefs_imap_free(struct vibefs_imap *m, vibefs_ino_t ino, int *empty)
{
	uint64_t c = ino / VIBEFS_ICHUNK_INODES;
	struct vibefs_ichunk *ch;

	if (!vibefs_imap_used(m, ino))
		return EINVAL;
	ch = vibefs_imap_chunk(m, c);
	ch->ic_free |= bit_of(ino);
	*empty = ch->ic_free == all_free(c);
	return 0;
}

void
vibefs_imap_encode(const struct vibefs_imap *m, uint32_t k,
    struct vibefs_imap_block *b, vibefs_baddr_t self, uint64_t version,
    const vibefs_uuid_t *meta_uuid)
{
	const struct vibefs_ichunk *ch;
	unsigned i;

	memset(b, 0, sizeof(*b));
	vibefs_hdr_init(&b->ib_hdr, VIBEFS_MAGIC_IMAP, self, version,
	    meta_uuid, k, VIBEFS_T_IMAP, 0);
	for (i = 0; i < VIBEFS_IMAP_PER_BLOCK; i++) {
		ch = &m->im_blk[k][i];
		vibefs_le64_set(&b->ib_ent[i].ie_addr, ch->ic_addr);
		vibefs_le64_set(&b->ib_ent[i].ie_free, ch->ic_free);
		vibefs_le32_set(&b->ib_ent[i].ie_epoch, ch->ic_epoch);
		vibefs_le32_set(&b->ib_ent[i].ie_flags, ch->ic_flags);
	}
}

int
vibefs_imap_check(const struct vibefs_imap_block *b, uint32_t k,
    vibefs_baddr_t self, uint32_t seed, const vibefs_uuid_t *meta_uuid)
{
	uint64_t addr, fr;
	unsigned i;
	int chk;

	chk = vibefs_hdr_check(b, seed, VIBEFS_MAGIC_IMAP, self, meta_uuid);
	if (chk != VIBEFS_CHK_OK)
		return chk;
	if (vibefs_le64_get(&b->ib_hdr.h_owner) != k ||
	    vibefs_le16_get(&b->ib_hdr.h_type) != VIBEFS_T_IMAP)
		return VIBEFS_CHK_FIELD;
	for (i = 0; i < VIBEFS_IMAP_PER_BLOCK; i++) {
		addr = vibefs_le64_get(&b->ib_ent[i].ie_addr);
		fr = vibefs_le64_get(&b->ib_ent[i].ie_free);
		if (addr == 0 ? fr != 0 :
		    (fr & ~all_free((uint64_t)k * VIBEFS_IMAP_PER_BLOCK + i)) !=
		    0)
			return VIBEFS_CHK_FIELD;
		if (vibefs_le32_get(&b->ib_ent[i].ie_flags) != 0)
			return VIBEFS_CHK_FIELD;
		/* The system inodes are never free. */
		if (k == 0 && i == 0 &&
		    (fr & ((2ull << VIBEFS_SINO_JOURNAL) - 1)) != 0)
			return VIBEFS_CHK_FIELD;
	}
	return VIBEFS_CHK_OK;
}

void
vibefs_imap_decode(struct vibefs_imap *m, uint32_t k,
    const struct vibefs_imap_block *b)
{
	struct vibefs_ichunk *ch;
	unsigned i;

	for (i = 0; i < VIBEFS_IMAP_PER_BLOCK; i++) {
		ch = &m->im_blk[k][i];
		ch->ic_addr = vibefs_le64_get(&b->ib_ent[i].ie_addr);
		ch->ic_free = vibefs_le64_get(&b->ib_ent[i].ie_free);
		ch->ic_epoch = vibefs_le32_get(&b->ib_ent[i].ie_epoch);
		ch->ic_flags = vibefs_le32_get(&b->ib_ent[i].ie_flags);
	}
}

int
vibefs_imap_pick(const struct vibefs_imap_block *a, int achk,
    const struct vibefs_imap_block *b, int bchk)
{
	if (achk != VIBEFS_CHK_OK)
		return bchk == VIBEFS_CHK_OK ? 1 : -1;
	if (bchk != VIBEFS_CHK_OK)
		return 0;
	return vibefs_le64_get(&b->ib_hdr.h_version) >
	    vibefs_le64_get(&a->ib_hdr.h_version) ? 1 : 0;
}
