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

#include "vibefs_alloc.h"
#include "vibefs_dmap.h"
#include "vibefs_imap.h"
#include "vibefs_btree.h"
#include "vibefs_meta.h"
#include "vibefs_os.h"

#define BITS		VIBEFS_BITMAP_BITS
#define GROUP		VIBEFS_INODE_GROUP_BLOCKS
#define NFRESH		64
#define NONE		UINT32_MAX
/* Free blocks a region needs for a new inode group and its tree. */
#define GROUP_NEED	GROUP

/*
 * Blocks freed, waiting for sync number p_tag + 1 or later. The bits are
 * cleared in the transaction of that sync (p_held, see prepare), and what
 * waits then is only the reuse of the blocks.
 */
struct pend {
	vibefs_baddr_t	p_addr;
	uint32_t	p_n;
	uint64_t	p_tag;
	uint8_t		p_held;		/* HELD_* */
};

#define HELD_NO		0	/* in use in the bitmap */
#define HELD_YES	1	/* free there, held in memory */
#define HELD_LOST	2	/* in a region that cannot be used: leaked */

/* Blocks allocated while nothing went to the disk. */
struct fresh {
	vibefs_baddr_t	f_addr;
	uint32_t	f_n;
};

/* A free summary entry about to be written. */
struct sument {
	uint32_t	free, ifree, largest;
	int		valid, dirty;
};

struct areg {
	vibefs_mutex_t	r_lock;
	uint32_t	r_size;		/* 4 KiB blocks */
	int		r_active;	/* exists and is active */
	int		r_draining;	/* takes nothing new, still frees */
	int		r_kept;		/* draining, but moves only whole */
	int		r_gone;		/* retired: its number may be reused */
	int		r_loaded;	/* bitmap checked against the header */
	int		r_bad;		/* cannot be used */
	int		r_valid;	/* the counters below are known */
	int		r_sumdirty;	/* summary entry to write */
	int		r_hdrdirty;	/* header still to write (it failed) */
	int		r_hdrlazy;	/* a better hint, for the next flush */
	int		r_extok;	/* region_load may finish an extension */
	int		r_extpend;	/* header smaller than the map says */
	/*
	 * The size that the map says, when r_size is still the smaller one of
	 * the header: vibefs_alloc_extend_finish makes them equal. Or 0.
	 */
	uint32_t	r_extto;
	uint32_t	r_free, r_ifree, r_largest;
	/*
	 * Blocks free in the bitmap that must not be allocated yet: the
	 * transaction that frees them is not on the disk. r_nheld of them
	 * are counted in r_free.
	 */
	uint64_t	*r_held;
	uint32_t	r_heldsz;	/* blocks that r_held covers */
	uint32_t	r_nheld;
	/*
	 * Bitmap blocks (bit 1 + index) and the header (bit 0) that the runs
	 * waiting in a_pend make dirty at the next commit; a_pend_lock.
	 */
	uint64_t	*r_owed;
	uint32_t	r_igcursor;	/* chunk with free inodes, + 1 */
	uint32_t	*r_bmfree;	/* free bits in each bitmap block */
	int64_t		r_bbidx;	/* bitmap block in r_bb, -1 none */
	uint8_t		*r_bb;		/* scratch: bitmap block, inodes */
	uint8_t		*r_hb;		/* scratch: header */
	struct vibefs_inode *r_ino;	/* scratch: one inode */
};

struct vibefs_alloc {
	struct vibefs_fs *a_fs;
	struct vibefs_cache *a_cache;
	/*
	 * The regions. The table and the count change only when a mounted
	 * file system grows (vibefs_alloc_grow); a_topo_lock, a leaf lock
	 * taken for the length of a read or an assignment and nothing else,
	 * guards them. Every region is allocated on its own and lives until
	 * vibefs_alloc_destroy, so a pointer from areg_at stays good while the
	 * region lock is held or the region is only looked up by number.
	 * A function that needs the count twice reads it once (areg_count).
	 * a_nreg may be read without the lock by whoever holds a_sum_lock,
	 * which the grow also holds when it changes it.
	 */
	vibefs_mutex_t	a_topo_lock;
	uint32_t	a_nreg;
	uint32_t	a_regcap;	/* entries of the table a_reg */
	struct areg	**a_reg;
	uint32_t	a_nbm, a_dpb;
	int		a_discard;	/* TRIM what is freed; a_pend_lock */

	vibefs_mutex_t	a_sum_lock;	/* taken before region locks */
	vibefs_ino_t	a_fsum_ino;
	uint32_t	a_nfsum;
	vibefs_baddr_t	*a_fsum;
	uint8_t		*a_sumbuf;
	struct sument	*a_sument;	/* VIBEFS_FSUM_PER_BLOCK entries */

	/*
	 * The inode map: a_imap_lock serializes its changes (and the scans
	 * of the allocator).  Taken after region locks, before the cache.
	 */
	vibefs_mutex_t	a_imap_lock;
	uint64_t	a_chunk_hint;	/* no free map entry below */
	vibefs_baddr_t	*a_imap_idx;	/* blocks of the map index */
	uint32_t	a_nidx;
	uint8_t		*a_mapbuf;	/* a_imap_lock */

	vibefs_mutex_t	a_gen_lock;
	uint64_t	a_gen_next, a_gen_limit;
	uint32_t	a_gen_batch;
	int		(*a_save_gen)(void *, uint64_t);
	void		*a_arg;

	vibefs_mutex_t	a_pend_lock;	/* taken after region locks */
	vibefs_cond_t	a_pend_cv;	/* a_inflight reached 0 */
	unsigned	a_inflight;	/* claimed runs being released */
	struct pend	*a_pend;
	size_t		a_npend, a_cappend;
	int		a_preparing;	/* prepare() walks a_pend: no claim */
	unsigned	a_owed;		/* bits set in the r_owed of all */
	unsigned	a_nextto;	/* regions with r_extto */
	uint64_t	a_pending;	/* blocks */
	uint64_t	a_released;	/* blocks freed by syncs, in all */
	uint64_t	a_lost;		/* blocks that cannot be freed */
	uint32_t	a_damaged;	/* regions made bad in this mount */
	uint64_t	a_done;		/* last sync that wrote everything */
	struct fresh	a_fresh[NFRESH];
	unsigned	a_nfresh, a_freshpos;
	uint64_t	a_fresh_epoch;
	/*
	 * Blocks that file data cannot take (0: none), so that removing a
	 * file, and a repair, can still write the new tree on a full disk.
	 * Set once at creation and again by a grow; read without a lock.
	 */
	int		a_reserve_on;
	uint64_t	a_reserve;
	uint64_t	a_resv;		/* promised to pending data; a_pend_lock */
	/* How full each disk was when last looked at; a_pend_lock. */
	uint32_t	*a_bal;		/* free permille, a_bal_nd of them */
	uint32_t	a_bal_nd, a_bal_left;
	uint64_t	a_bal_room;	/* blocks to take before a new look */
};

/* Region r, NULL if there is no such region. */
static struct areg *
areg_at(struct vibefs_alloc *a, uint32_t r)
{
	struct areg *g;

	vibefs_mutex_lock(&a->a_topo_lock);
	g = r < a->a_nreg ? a->a_reg[r] : NULL;
	vibefs_mutex_unlock(&a->a_topo_lock);
	return g;
}

static uint32_t
areg_count(struct vibefs_alloc *a)
{
	uint32_t n;

	vibefs_mutex_lock(&a->a_topo_lock);
	n = a->a_nreg;
	vibefs_mutex_unlock(&a->a_topo_lock);
	return n;
}

static unsigned
vibefs_popcount64(uint64_t x)
{
	unsigned n = 0;

	while (x != 0) {
		x &= x - 1;
		n++;
	}
	return n;
}

static int
bm_bit(const uint8_t *bits, uint32_t i)
{
	return (bits[i / 8] >> (i % 8)) & 1;
}

static uint8_t *
bm_bits(uint8_t *blk)
{
	return ((struct vibefs_bitmap_block *)(void *)blk)->bm_bits;
}

/*
 * Region state.
 */

/* Bitmap block idx into r_bb, for reading bits. */
static int
bm_load(struct vibefs_alloc *a, struct areg *g, uint32_t r, uint32_t idx)
{
	int error;

	if (g->r_bbidx == (int64_t)idx)
		return 0;
	g->r_bbidx = -1;
	error = vibefs_cache_read(a->a_cache, vibefs_baddr(r, 1 + idx),
	    VIBEFS_MAGIC_BITMAP, g->r_bb);
	if (error == 0)
		g->r_bbidx = idx;
	return error;
}

/* The held blocks of the 64 from pos (rounded down) on. */
static uint64_t
held_word(const struct areg *g, uint32_t pos)
{
	return g->r_nheld != 0 && pos < g->r_heldsz ? g->r_held[pos / 64] : 0;
}

/* Region lock held. */
static int
held_set(struct areg *g, uint32_t start, uint32_t n)
{
	uint64_t *h, m;
	uint32_t i, words, old;

	/* Past the end of a region that has less than the map says: damage. */
	if (start + n > g->r_size)
		return ENOSPC;
	if (start + n > g->r_heldsz) {
		words = (g->r_size + 63) / 64;
		old = g->r_heldsz / 64;
		h = vibefs_os_alloc(words * sizeof(*h));
		if (h == NULL)
			return ENOMEM;
		memset(h, 0, words * sizeof(*h));
		if (g->r_held != NULL) {
			memcpy(h, g->r_held, old * sizeof(*h));
			vibefs_os_free(g->r_held, old * sizeof(*h));
		}
		g->r_held = h;
		g->r_heldsz = words * 64;
	}
	for (i = start; i < start + n; i++) {
		m = (uint64_t)1 << (i % 64);
		if (!(g->r_held[i / 64] & m)) {
			g->r_held[i / 64] |= m;
			g->r_nheld++;
		}
	}
	return 0;
}

static void
held_clear(struct areg *g, uint32_t start, uint32_t n)
{
	uint64_t m;
	uint32_t i;

	for (i = start; i < start + n && i < g->r_heldsz; i++) {
		m = (uint64_t)1 << (i % 64);
		if (g->r_held[i / 64] & m) {
			g->r_held[i / 64] &= ~m;
			g->r_nheld--;
		}
	}
}

/* Free blocks that can be allocated now. */
static uint32_t
free_usable(const struct areg *g)
{
	return g->r_free > g->r_nheld ? g->r_free - g->r_nheld : 0;
}

/*
 * Writes the counters and the tree root into the region header. The
 * memory copy is what counts: if the cache cannot take the header now
 * (no memory, an I/O error making room), it is written again on the
 * next use of the region and at vibefs_alloc_flush. Returns that error.
 */
static int
hdr_write(struct vibefs_alloc *a, struct areg *g, uint32_t r)
{
	struct vibefs_region_hdr *rh = (struct vibefs_region_hdr *)(void *)
	    g->r_hb;
	int error;

	g->r_sumdirty = 1;
	error = vibefs_cache_read(a->a_cache, vibefs_baddr(r, 0),
	    VIBEFS_MAGIC_REGION, g->r_hb);
	if (error == 0) {
		vibefs_le32_set(&rh->rh_free_blocks, g->r_free);
		vibefs_le32_set(&rh->rh_free_inodes, g->r_ifree);
		vibefs_le32_set(&rh->rh_largest_free, g->r_largest);
		error = vibefs_cache_write(a->a_cache, vibefs_baddr(r, 0),
		    g->r_hb);
	}
	if (error != 0 && !g->r_hdrdirty)
		vibefs_os_log(VIBEFS_LOG_WARN, "region %u: header cannot be "
		    "written now (errno %d)", r, error);
	g->r_hdrdirty = error != 0;
	if (error == 0)
		g->r_hdrlazy = 0;
	return error;
}

/*
 * The header has a hint that is not the best one. It is written by the next
 * change of the region or vibefs_alloc_flush, not by the operation that saw
 * it: a search through many full regions would dirty the header of each.
 */
static void
hdr_later(struct areg *g)
{
	g->r_hdrlazy = 1;
	g->r_sumdirty = 1;
}

/*
 * Region lock held: the region was left inconsistent (a change that
 * failed half way) and is not used again in this mount.
 */
static void
region_bad(struct vibefs_alloc *a, struct areg *g, uint32_t r,
    const char *why, int error)
{
	vibefs_os_log(VIBEFS_LOG_ERR, "region %u: %s (errno %d); not used "
	    "again until remounted", r, why, error);
	if (!g->r_bad) {
		vibefs_mutex_lock(&a->a_pend_lock);
		a->a_damaged++;
		vibefs_mutex_unlock(&a->a_pend_lock);
	}
	g->r_bad = 1;
	g->r_valid = 0;
	g->r_sumdirty = 1;
}

static int
scratch(struct vibefs_alloc *a, struct areg *g)
{
	if (g->r_bmfree == NULL)
		g->r_bmfree = vibefs_os_alloc(a->a_nbm * sizeof(uint32_t));
	if (g->r_bb == NULL)
		g->r_bb = vibefs_os_alloc(VIBEFS_META_SIZE);
	if (g->r_hb == NULL)
		g->r_hb = vibefs_os_alloc(VIBEFS_META_SIZE);
	if (g->r_ino == NULL)
		g->r_ino = vibefs_os_alloc(sizeof(*g->r_ino));
	if (g->r_bmfree == NULL || g->r_bb == NULL || g->r_hb == NULL ||
	    g->r_ino == NULL)
		return ENOMEM;
	return 0;
}

static int	region_alloc(struct vibefs_alloc *, struct areg *, uint32_t,
		    uint32_t, uint32_t, uint32_t, int, uint32_t *, uint32_t *);
static void	free_locked(struct vibefs_alloc *, struct areg *, uint32_t,
		    uint32_t, uint32_t);
static int	bits_change(struct vibefs_alloc *, struct areg *, uint32_t, uint32_t,
		    uint32_t, int, uint32_t *);

static int	map_commit(struct vibefs_alloc *, uint64_t,
		    const struct vibefs_ichunk *);

/* Free inodes of the chunks that are in region r. */
static uint32_t
region_ifree(struct vibefs_alloc *a, uint32_t r)
{
	const struct vibefs_ichunk *ch;
	uint64_t c, n;
	uint32_t free = 0;

	vibefs_mutex_lock(&a->a_imap_lock);
	n = vibefs_imap_nchunks(&a->a_fs->fs_imap);
	for (c = 0; c < n; c++) {
		ch = vibefs_imap_chunk(&a->a_fs->fs_imap, c);
		if (ch->ic_addr != 0 && vibefs_baddr_region(ch->ic_addr) == r)
			free += vibefs_popcount64(ch->ic_free);
	}
	vibefs_mutex_unlock(&a->a_imap_lock);
	return free;
}

/*
 * A region whose entry in the region map is bigger than its header says
 * (a grow that stopped after writing the map, or an extension in progress):
 * the bits of the new tail go free and the header takes the size. Region
 * lock held, scratch made, g->r_size the new size, hsize the old one;
 * g->r_hb holds the new header afterwards. Starting again is safe.
 */
static int
region_extend_finish(struct vibefs_alloc *a, struct areg *g, uint32_t r,
    uint32_t hsize)
{
	struct vibefs_region_hdr *rh = (struct vibefs_region_hdr *)(void *)
	    g->r_hb;
	uint32_t changed, delta = g->r_size - hsize;
	int error;

	error = bits_change(a, g, r, hsize, delta, 0, &changed);
	if (error != 0)
		return error;
	error = vibefs_cache_read(a->a_cache, vibefs_baddr(r, 0),
	    VIBEFS_MAGIC_REGION, g->r_hb);
	if (error != 0)
		return error;
	vibefs_le32_set(&rh->rh_size, g->r_size);
	/* What the header counted of the tail as used, if anything, stays so. */
	vibefs_le32_set(&rh->rh_free_blocks,
	    vibefs_le32_get(&rh->rh_free_blocks) + changed);
	if (vibefs_le32_get(&rh->rh_largest_free) < changed)
		vibefs_le32_set(&rh->rh_largest_free, changed);
	return vibefs_cache_write(a->a_cache, vibefs_baddr(r, 0), g->r_hb);
}

/* Region lock held: an extension to to blocks waits (0: no longer). */
static void
ext_set(struct vibefs_alloc *a, struct areg *g, uint32_t to)
{
	vibefs_mutex_lock(&a->a_pend_lock);
	a->a_nextto += (to != 0) - (g->r_extto != 0);
	g->r_extto = to;
	vibefs_mutex_unlock(&a->a_pend_lock);
	/* The next mount looks at the header if the summary has no entry. */
	g->r_sumdirty = 1;
}

/*
 * First use of a region: the header against the bitmap and the inode
 * groups. What disagrees is corrected from the bitmap and the groups.
 */
static int
region_load(struct vibefs_alloc *a, struct areg *g, uint32_t r)
{
	const struct vibefs_region_hdr *rh;
	const struct vibefs_bitmap_block *bm;
	const struct vibefs_hdr_bitmap *hb;
	uint32_t idx, i, end, nfree = 0, run = 0, best = 0, ifree = 0, n;
	int error;

	/*
	 * A region that takes no new blocks (being emptied: removal of its
	 * disk) still takes the ones that come back, once it is loaded: the
	 * frees of the commit before, and of the operations that go on.
	 * Allocating in it is refused by the callers that allocate.
	 */
	if (g->r_bad || (!g->r_active && !g->r_loaded))
		return ENOSPC;
	if (g->r_loaded)
		return 0;
	error = scratch(a, g);
	if (error != 0)
		return error;
	g->r_bbidx = -1;
	rh = (const struct vibefs_region_hdr *)(const void *)g->r_hb;
	error = vibefs_cache_read(a->a_cache, vibefs_baddr(r, 0),
	    VIBEFS_MAGIC_REGION, g->r_hb);
	if (error == 0 && vibefs_le32_get(&rh->rh_size) < g->r_size &&
	    vibefs_le32_get(&rh->rh_size) >= 1 + a->a_nbm &&
	    vibefs_le32_get(&rh->rh_region) == r &&
	    vibefs_le32_get(&rh->rh_bitmap_blocks) == a->a_nbm &&
	    rh->rh_state == VIBEFS_REGION_ACTIVE) {
		/*
		 * The map says it is bigger: the extension is finished, by
		 * who counted on so many blocks (the whole bitmap, perhaps).
		 * For the others the region has the size of its header until
		 * vibefs_alloc_extend_finish.
		 */
		if (g->r_extok) {
			vibefs_os_log(VIBEFS_LOG_WARN, "region %u: finishing "
			    "its extension (header size %u, map size %u)", r,
			    vibefs_le32_get(&rh->rh_size), g->r_size);
			error = region_extend_finish(a, g, r,
			    vibefs_le32_get(&rh->rh_size));
		} else {
			ext_set(a, g, g->r_size);
			g->r_size = vibefs_le32_get(&rh->rh_size);
		}
	}
	if (error == 0 && (vibefs_le32_get(&rh->rh_region) != r ||
	    vibefs_le32_get(&rh->rh_size) != g->r_size ||
	    vibefs_le32_get(&rh->rh_bitmap_blocks) != a->a_nbm ||
	    rh->rh_state != VIBEFS_REGION_ACTIVE))
		error = EBADMSG;
	for (idx = 0; idx < a->a_nbm && error == 0; idx++) {
		error = bm_load(a, g, r, idx);
		if (error != 0)
			break;
		bm = (const struct vibefs_bitmap_block *)(const void *)g->r_bb;
		hb = (const struct vibefs_hdr_bitmap *)bm->bm_hdr.h_specific;
		if (vibefs_le64_get(&bm->bm_hdr.h_owner) != vibefs_baddr(r, 0) ||
		    vibefs_le32_get(&hb->hb_first) != idx * BITS) {
			error = EBADMSG;
			break;
		}
		end = g->r_size - idx * BITS < BITS ? g->r_size - idx * BITS :
		    BITS;
		if ((uint64_t)idx * BITS >= g->r_size)
			end = 0;
		n = 0;
		for (i = 0; i < end; i++) {
			if (bm_bit(bm->bm_bits, i)) {
				if (run > best)
					best = run;
				run = 0;
			} else {
				n++;
				run++;
			}
		}
		/* Free header and bitmaps would be given to files. */
		for (i = 0; idx == 0 && i <= a->a_nbm && error == 0; i++)
			if (!bm_bit(bm->bm_bits, i))
				error = EBADMSG;
		if (error != 0)
			break;
		g->r_bmfree[idx] = n;
		nfree += n;
	}
	if (run > best)
		best = run;
	if (error == 0)
		ifree = region_ifree(a, r);
	if (error != 0 && error != EBADMSG && error != EINVAL) {
		/* No memory, an I/O error: the next use tries again. */
		vibefs_os_log(VIBEFS_LOG_WARN, "region %u cannot be loaded now "
		    "(errno %d)", r, error);
		g->r_bbidx = -1;
		return error;
	}
	if (error != 0) {
		region_bad(a, g, r, "damaged, cannot be used for allocation",
		    error);
		return ENOSPC;
	}
	g->r_loaded = 1;
	g->r_valid = 1;
	if (vibefs_le32_get(&rh->rh_free_blocks) != nfree ||
	    vibefs_le32_get(&rh->rh_free_inodes) != ifree ||
	    vibefs_le32_get(&rh->rh_largest_free) > best) {
		vibefs_os_log(VIBEFS_LOG_WARN, "region %u: header corrected "
		    "from the bitmap (free blocks %u, not %u; free inodes "
		    "%u, not %u)", r, nfree, vibefs_le32_get(
		    &rh->rh_free_blocks), ifree, vibefs_le32_get(
		    &rh->rh_free_inodes));
		g->r_free = nfree;
		g->r_ifree = ifree;
		g->r_largest = best;
		hdr_later(g);
		return 0;
	}
	if (g->r_free != nfree || g->r_ifree != ifree ||
	    g->r_largest != vibefs_le32_get(&rh->rh_largest_free))
		g->r_sumdirty = 1;
	g->r_free = nfree;
	g->r_ifree = ifree;
	g->r_largest = vibefs_le32_get(&rh->rh_largest_free);
	return 0;
}

/* One try at bits_change; *upto: where the block that failed starts. */
static int
bits_apply(struct vibefs_alloc *a, struct areg *g, uint32_t r,
    uint32_t start, uint32_t n, int set, uint32_t *changed, uint32_t *upto)
{
	uint32_t pos = start, end = start + n, idx, i, stop, c;
	uint8_t *bits;
	int error;

	*changed = 0;
	while (pos < end) {
		*upto = pos;
		idx = pos / BITS;
		g->r_bbidx = -1;
		error = vibefs_cache_read(a->a_cache, vibefs_baddr(r, 1 + idx),
		    VIBEFS_MAGIC_BITMAP, g->r_bb);
		if (error != 0)
			return error;
		bits = bm_bits(g->r_bb);
		stop = (idx + 1) * BITS < end ? (idx + 1) * BITS : end;
		c = 0;
		for (; pos < stop; pos++) {
			i = pos % BITS;
			if (bm_bit(bits, i) == set)
				continue;
			bits[i / 8] ^= (uint8_t)(1u << (i % 8));
			c++;
		}
		error = vibefs_cache_write(a->a_cache, vibefs_baddr(r, 1 + idx),
		    g->r_bb);
		if (error != 0)
			return error;
		g->r_bbidx = idx;
		if (set)
			g->r_bmfree[idx] -= c;
		else
			g->r_bmfree[idx] += c;
		*changed += c;
	}
	*upto = end;
	return 0;
}

/*
 * Bits of a region: set (allocate) or clear (free) a run, a bitmap block
 * at a time. Returns how many changed; the others were already as asked.
 * If a bitmap block cannot be changed, those already changed are put
 * back; if even that fails, the region is not used again in this mount.
 */
static int
bits_change(struct vibefs_alloc *a, struct areg *g, uint32_t r,
    uint32_t start, uint32_t n, int set, uint32_t *changed)
{
	uint32_t upto = start, c2, u2;
	int error;

	error = bits_apply(a, g, r, start, n, set, changed, &upto);
	if (error == 0 || upto == start)
		return error;
	if (*changed == upto - start && bits_apply(a, g, r, start,
	    upto - start, !set, &c2, &u2) == 0 && c2 == upto - start) {
		*changed = 0;
		return error;
	}
	vibefs_os_log(VIBEFS_LOG_ERR, "region %u: bitmap left half changed "
	    "(blocks %u-%u)", r, start, upto - 1);
	region_bad(a, g, r, "bitmap change failed", error);
	*changed = 0;
	return error;
}

/* Is block pos of the region in use? */
static int
bit_used(struct vibefs_alloc *a, struct areg *g, uint32_t r, uint32_t pos,
    int *used)
{
	int error;

	if (pos >= g->r_size) {
		*used = 1;
		return 0;
	}
	error = bm_load(a, g, r, pos / BITS);
	if (error == 0)
		*used = bm_bit(bm_bits(g->r_bb), pos % BITS) ||
		    (held_word(g, pos) >> (pos % 64) & 1) != 0;
	return error;
}

/*
 * Searching a region.
 */

struct scan {
	uint32_t	s_want, s_min, s_align;
	uint32_t	s_dpb;		/* > 1: metadata keeps to used slots */
	int		s_data;
	int		s_found;
	uint32_t	s_start, s_len;
	uint32_t	s_fstart, s_flen;	/* fallback */
	uint32_t	s_largest;		/* longest run seen */
	/*
	 * Where the first pass starts, in the middle of a run perhaps;
	 * s_cutlo is where the run really starts, as far as data block
	 * packing needs to know.
	 */
	uint32_t	s_cut, s_cutlo;
};

/* Does [p, p + n) leave every data block it touches no worse? */
static int
slots_kept(uint32_t dpb, uint32_t p, uint32_t n, uint32_t rs, uint32_t re)
{
	uint32_t k, ends[2];
	uint64_t lo, hi;
	int i;

	ends[0] = p / dpb;
	ends[1] = (p + n - 1) / dpb;
	for (i = 0; i < 2; i++) {
		k = ends[i];
		lo = (uint64_t)k * dpb;
		hi = lo + dpb;
		/* Already partly used, or wholly taken by the run. */
		if (lo < rs || hi > re)
			continue;
		if (p <= lo && hi <= (uint64_t)p + n)
			continue;
		return 0;
	}
	return 1;
}

/* A free run [rs, re). Returns 1 when the search can stop. */
static int
consider(struct scan *s, uint32_t rs, uint32_t re)
{
	uint32_t p, len, lb = rs == s->s_cut ? s->s_cutlo : rs;

	if (re - rs > s->s_largest)
		s->s_largest = re - rs;
	if (s->s_data) {
		p = (rs + s->s_align - 1) / s->s_align * s->s_align;
		if (p >= re || p < rs)
			return 0;
		len = (re - p) / s->s_align * s->s_align;
	} else {
		p = rs;
		len = re - rs;
	}
	if (len >= s->s_want) {
		if (s->s_dpb > 1) {
			if (slots_kept(s->s_dpb, rs, s->s_want, lb, re)) {
				p = rs;
			} else if (slots_kept(s->s_dpb, re - s->s_want,
			    s->s_want, lb, re)) {
				p = re - s->s_want;
			} else {
				if (s->s_flen < s->s_want) {
					s->s_fstart = rs;
					s->s_flen = s->s_want;
				}
				return 0;
			}
		}
		s->s_found = 1;
		s->s_start = p;
		s->s_len = s->s_want;
		return 1;
	}
	if (len >= s->s_min && len > s->s_flen) {
		s->s_fstart = p;
		s->s_flen = len;
	}
	return 0;
}

_Static_assert(VIBEFS_BITMAP_BITS % 64 == 0, "bitmap in whole words");

/* Scans [lo, hi) of the region for free runs. */
static int
scan_range(struct vibefs_alloc *a, struct areg *g, uint32_t r,
    struct scan *s, uint32_t lo, uint32_t hi)
{
	uint32_t pos = lo, idx, i, bend, n, avail;
	int64_t run = -1;
	uint64_t w;
	uint8_t *bits;
	int error;

	while (pos < hi) {
		idx = pos / BITS;
		bend = (idx + 1) * BITS < hi ? (idx + 1) * BITS : hi;
		if (g->r_bmfree[idx] == 0) {
			if (run >= 0 && consider(s, (uint32_t)run, pos))
				return 0;
			run = -1;
			pos = bend;
			continue;
		}
		error = bm_load(a, g, r, idx);
		if (error != 0)
			return error;
		bits = bm_bits(g->r_bb);
		/* A word of 64 blocks at a time; a set bit is a used one. */
		while (pos < bend) {
			i = pos % BITS;
			w = (vibefs_le64_get((const vibefs_le64_t *)
			    (const void *)(bits + i / 64 * 8)) |
			    held_word(g, pos)) >> (i % 64);
			avail = 64 - i % 64;
			if (avail > bend - pos)
				avail = bend - pos;
			if (w & 1) {
				if (run >= 0 && consider(s, (uint32_t)run, pos))
					return 0;
				run = -1;
				n = ~w == 0 ? 64 : (uint32_t)__builtin_ctzll(~w);
			} else {
				if (run < 0)
					run = pos;
				n = w == 0 ? 64 : (uint32_t)__builtin_ctzll(w);
			}
			pos += n < avail ? n : avail;
		}
	}
	if (run >= 0)
		(void)consider(s, (uint32_t)run, hi);
	return 0;
}

/* Fresh blocks: allocated while no block went to the disk. */
static void
fresh_add(struct vibefs_alloc *a, uint32_t r, uint32_t start, uint32_t n)
{
	uint64_t e;

	vibefs_mutex_lock(&a->a_pend_lock);
	e = vibefs_cache_write_epoch(a->a_cache);
	if (e != a->a_fresh_epoch) {
		a->a_nfresh = 0;
		a->a_freshpos = 0;
		a->a_fresh_epoch = e;
	}
	a->a_fresh[a->a_freshpos].f_addr = vibefs_baddr(r, start);
	a->a_fresh[a->a_freshpos].f_n = n;
	a->a_freshpos = (a->a_freshpos + 1) % NFRESH;
	if (a->a_nfresh < NFRESH)
		a->a_nfresh++;
	vibefs_mutex_unlock(&a->a_pend_lock);
}

/*
 * Allocates in one region, its lock held: between min and want blocks,
 * from goal on. Data runs are aligned whole data blocks.
 */
static int
region_alloc(struct vibefs_alloc *a, struct areg *g, uint32_t r,
    uint32_t goal, uint32_t want, uint32_t min, int kind, uint32_t *startp,
    uint32_t *gotp)
{
	struct scan s;
	uint32_t start, n, changed, lo, b;
	int error, used;

	error = region_load(a, g, r);
	if (error != 0)
		return error;
	if (!g->r_active)
		return ENOSPC;
	if (g->r_free < min)
		return ENOSPC;
	memset(&s, 0, sizeof(s));
	s.s_want = want;
	s.s_min = min;
	s.s_data = kind == VIBEFS_ALLOC_DATA;
	s.s_align = s.s_data ? a->a_dpb : 1;
	s.s_dpb = !s.s_data && a->a_dpb > 1 && min == want ? a->a_dpb : 1;
	if (goal >= g->r_size)
		goal = 0;
	s.s_cut = s.s_cutlo = goal;
	if (goal > 0 && s.s_dpb > 1) {
		/* Free blocks before the goal in its data block: not used. */
		lo = goal / s.s_dpb * s.s_dpb;
		for (b = goal, used = 0; b > lo && !used; b--) {
			error = bit_used(a, g, r, b - 1, &used);
			if (error != 0)
				return error;
		}
		if (!used)
			s.s_cutlo = lo;
	}
	error = scan_range(a, g, r, &s, goal, g->r_size);
	if (error == 0 && !s.s_found && goal > 0) {
		/*
		 * Around to the start, now the whole region: a run across
		 * the goal is seen whole.
		 */
		s.s_cut = NONE;
		error = scan_range(a, g, r, &s, 0, g->r_size);
	}
	if (error != 0)
		return error;
	if (!s.s_found) {
		/* Every run was seen: the hint can be the longest. */
		if (g->r_largest != s.s_largest) {
			g->r_largest = s.s_largest;
			hdr_later(g);
		}
		if (s.s_flen < min || s.s_flen == 0)
			return ENOSPC;
		s.s_start = s.s_fstart;
		s.s_len = s.s_flen;
	}
	start = s.s_start;
	n = s.s_len;

	/*
	 * Longest-run hint, kept a lower bound: taking n blocks from the
	 * start of a run leaves its rest; from its middle, at least half.
	 */
	used = 1;
	if (start > 0) {
		error = bit_used(a, g, r, start - 1, &used);
		if (error != 0)
			return error;
	}
	error = bits_change(a, g, r, start, n, 1, &changed);
	if (error != 0)
		return error;
	if (changed != n)
		vibefs_os_log(VIBEFS_LOG_ERR, "region %u: blocks %u-%u were "
		    "not all free", r, start, start + n - 1);
	g->r_free -= changed;
	if (g->r_largest <= n)
		g->r_largest = 0;
	else if (used)
		g->r_largest -= n;
	else
		g->r_largest = (g->r_largest - n) / 2;
	(void)hdr_write(a, g, r);
	fresh_add(a, r, start, n);
	*startp = start;
	*gotp = n;
	return 0;
}

/* Frees a run now, region lock held. */
static int
release_locked(struct vibefs_alloc *a, struct areg *g, uint32_t r,
    uint32_t start, uint32_t n)
{
	uint32_t changed;
	int error;

	error = region_load(a, g, r);
	if (error != 0)
		return error;
	if (start + n > g->r_size)	/* as in held_set */
		return ENOSPC;
	error = bits_change(a, g, r, start, n, 0, &changed);
	if (error != 0)
		return error;
	if (changed != n)
		vibefs_os_log(VIBEFS_LOG_ERR, "region %u: blocks %u-%u were "
		    "not all in use when freed", r, start, start + n - 1);
	g->r_free += changed;
	if (g->r_largest < n)
		g->r_largest = n;
	(void)hdr_write(a, g, r);
	return 0;
}

/*
 * What the commit will dirty for the run [addr, addr + n), counted (on) or no
 * longer. a_pend_lock held.
 */
static void
owed_mark(struct vibefs_alloc *a, vibefs_baddr_t addr, uint32_t n, int on)
{
	struct areg *g = areg_at(a, vibefs_baddr_region(addr));
	uint32_t b = vibefs_baddr_block(addr), i = 0;
	uint32_t next = 1 + b / BITS, last = 1 + (b + n - 1) / BITS;
	uint64_t m;

	for (;;) {
		m = (uint64_t)1 << (i % 64);
		if (on && !(g->r_owed[i / 64] & m))
			a->a_owed++;
		else if (!on && (g->r_owed[i / 64] & m))
			a->a_owed--;
		if (on)
			g->r_owed[i / 64] |= m;
		else
			g->r_owed[i / 64] &= ~m;
		if (next > last)
			break;
		i = next++;
	}
}

unsigned
vibefs_alloc_owed(struct vibefs_alloc *a)
{
	unsigned n;

	vibefs_mutex_lock(&a->a_pend_lock);
	n = a->a_owed;
	vibefs_mutex_unlock(&a->a_pend_lock);
	return n;
}

static int
pend_add(struct vibefs_alloc *a, vibefs_baddr_t addr, uint32_t n,
    uint64_t tag)
{
	struct pend *np;
	size_t cap;

	if (a->a_npend == a->a_cappend) {
		cap = a->a_cappend == 0 ? 64 : a->a_cappend * 2;
		np = vibefs_os_alloc(cap * sizeof(*np));
		if (np == NULL)
			return ENOMEM;
		if (a->a_npend > 0)
			memcpy(np, a->a_pend, a->a_npend * sizeof(*np));
		if (a->a_pend != NULL)
			vibefs_os_free(a->a_pend, a->a_cappend * sizeof(*np));
		a->a_pend = np;
		a->a_cappend = cap;
	}
	a->a_pend[a->a_npend].p_addr = addr;
	a->a_pend[a->a_npend].p_n = n;
	a->a_pend[a->a_npend].p_tag = tag;
	a->a_pend[a->a_npend].p_held = HELD_NO;
	a->a_npend++;
	a->a_pending += n;
	owed_mark(a, addr, n, 1);
	return 0;
}

/*
 * Decides how a run is freed: at once if it is fresh, else after the
 * next sync. Returns 1 for at once.
 */
static int
free_when(struct vibefs_alloc *a, vibefs_baddr_t addr, uint32_t n)
{
	const struct fresh *f;
	unsigned i;
	int now = 0;

	vibefs_mutex_lock(&a->a_pend_lock);
	if (vibefs_cache_write_epoch(a->a_cache) == a->a_fresh_epoch) {
		for (i = 0; i < a->a_nfresh && !now; i++) {
			f = &a->a_fresh[i];
			if (f->f_addr <= addr && addr + n <= f->f_addr + f->f_n)
				now = 1;
		}
	} else {
		a->a_nfresh = 0;
		a->a_freshpos = 0;
	}
	if (!now && pend_add(a, addr, n,
	    vibefs_cache_sync_seq(a->a_cache)) != 0) {
		a->a_lost += n;
		vibefs_os_log(VIBEFS_LOG_ERR, "out of memory: blocks %#llx+%u "
		    "leaked", (unsigned long long)addr, n);
	}
	vibefs_mutex_unlock(&a->a_pend_lock);
	return now;
}

/*
 * A run whose release failed: pending again, for the next sync. In a
 * bad region (ENOSPC) or with no memory to keep it, it is lost.
 */
static void
release_failed(struct vibefs_alloc *a, uint32_t r, uint32_t start,
    uint32_t n, int error)
{
	int kept = 0;

	vibefs_mutex_lock(&a->a_pend_lock);
	if (error != ENOSPC)
		kept = pend_add(a, vibefs_baddr(r, start), n, 0) == 0;
	if (!kept)
		a->a_lost += n;
	vibefs_mutex_unlock(&a->a_pend_lock);
	vibefs_os_log(VIBEFS_LOG_ERR, "region %u: blocks %u+%u %s (errno %d)",
	    r, start, n, kept ? "stay pending" : "leaked", error);
}

static void
free_locked(struct vibefs_alloc *a, struct areg *g, uint32_t r,
    uint32_t start, uint32_t n)
{
	uint32_t i;
	int error;

	for (i = 0; i < n; i++)
		vibefs_cache_forget(a->a_cache, vibefs_baddr(r, start + i));
	if (free_when(a, vibefs_baddr(r, start), n)) {
		error = release_locked(a, g, r, start, n);
		if (error != 0)
			release_failed(a, r, start, n, error);
	}
}

/*
 * TRIM of blocks that nothing uses. It only advises the device: a failure
 * is told once and ends the discards of this mount, and never fails the
 * operation that freed the blocks.
 */
static int
alloc_discard(struct vibefs_alloc *a, vibefs_baddr_t addr, uint32_t n)
{
	uint32_t i;
	int error;

	error = vibefs_fs_discard(a->a_fs, addr, n);
	if (error == 0)
		return 0;
	/* A run that is not in one piece on one disk: block by block. */
	if (error == EAGAIN) {
		error = 0;
		for (i = 0; i < n && error == 0; i++)
			error = vibefs_fs_discard(a->a_fs, addr + i, 1);
	}
	return error;
}

void
vibefs_alloc_set_discard(struct vibefs_alloc *a, int on)
{
	vibefs_mutex_lock(&a->a_pend_lock);
	a->a_discard = on != 0;
	vibefs_mutex_unlock(&a->a_pend_lock);
}

/* The online discard of a run that is still pending, so not allocatable. */
static void
discard_freed(struct vibefs_alloc *a, vibefs_baddr_t addr, uint32_t n)
{
	int error, on;

	vibefs_mutex_lock(&a->a_pend_lock);
	on = a->a_discard;
	vibefs_mutex_unlock(&a->a_pend_lock);
	if (!on)
		return;
	error = alloc_discard(a, addr, n);
	if (error == 0)
		return;
	vibefs_mutex_lock(&a->a_pend_lock);
	on = a->a_discard;
	a->a_discard = 0;
	vibefs_mutex_unlock(&a->a_pend_lock);
	if (on)
		vibefs_os_log(VIBEFS_LOG_WARN, "discard failed (errno %d): "
		    "no more TRIM until the next mount", error);
}

/*
 * TRIM of free space, a piece at a time: the runs of free blocks of region
 * *regionp from block *blockp on, up to TRIM_STEP blocks, with the region
 * locked so that none is allocated meanwhile.  Blocks waiting for a sync
 * are still in use in the bitmap.  The position moves on; *donep is set
 * when there is nothing more, *blocksp grows by what was discarded.
 */
#define TRIM_STEP	32768		/* 128 MiB */

int
vibefs_alloc_trim(struct vibefs_alloc *a, uint32_t *regionp, uint32_t *blockp,
    uint64_t *blocksp, int *donep)
{
	uint32_t r = *regionp, i = *blockp, start = 0, end = 0, sent = 0;
	const uint8_t *bits;
	struct areg *g;
	int error = 0;

	*donep = r >= areg_count(a);
	if (*donep)
		return 0;
	g = areg_at(a, r);
	vibefs_mutex_lock(&g->r_lock);
	if (!g->r_active || g->r_bad || region_load(a, g, r) != 0)
		i = g->r_size;
	/* [start, end): free and not discarded yet. */
	for (; i <= g->r_size && error == 0 && sent < TRIM_STEP; i++) {
		bits = NULL;
		if (i < g->r_size) {
			error = bm_load(a, g, r, i / BITS);
			if (error != 0)
				break;
			bits = bm_bits(g->r_bb);
		}
		/* Held: the disk may still have something that uses it. */
		if (bits != NULL && !bm_bit(bits, i % BITS) &&
		    !(held_word(g, i) >> (i % 64) & 1)) {
			if (start == end)
				start = i;
			end = i + 1;
			if (end - start < TRIM_STEP)
				continue;
		}
		if (start == end)
			continue;
		error = alloc_discard(a, vibefs_baddr(r, start), end - start);
		if (error == 0)
			*blocksp += end - start;
		sent += end - start;
		start = end = 0;
	}
	/* A run still open when the step is full starts the next one. */
	if (start != end)
		i = start;
	if (i > g->r_size) {
		r++;
		i = 0;
	}
	vibefs_mutex_unlock(&g->r_lock);
	*regionp = r;
	*blockp = i;
	return error;
}

/*
 * The journal is about to take transaction seq, with the operations held:
 * the runs freed before have the change that dropped them in it, or in an
 * earlier one, so their bits can be cleared in it too, and a cut never
 * leaves blocks marked in use that nothing uses. The blocks stay held, not
 * to be allocated, until the transaction is in place (release_ready). What
 * this makes dirty was counted by the gate (vibefs_alloc_owed); a run that
 * all the same does not fit waits for the next one.
 */
static void
prepare(void *arg, uint64_t seq)
{
	struct vibefs_alloc *a = arg;
	struct pend p;
	struct areg *g;
	uint32_t r, b;
	size_t i;
	uint8_t held;
	int error;

	/*
	 * No release takes an entry out while this walks them: the one of
	 * the previous sync may be under way, or about to start.
	 */
	vibefs_mutex_lock(&a->a_pend_lock);
	a->a_preparing = 1;
	while (a->a_inflight != 0)
		vibefs_cond_wait(&a->a_pend_cv, &a->a_pend_lock);
	vibefs_mutex_unlock(&a->a_pend_lock);

	for (i = 0;; i++) {
		vibefs_mutex_lock(&a->a_pend_lock);
		if (i >= a->a_npend) {
			vibefs_mutex_unlock(&a->a_pend_lock);
			break;
		}
		p = a->a_pend[i];
		vibefs_mutex_unlock(&a->a_pend_lock);
		if (p.p_held != HELD_NO || p.p_tag >= seq)
			continue;
		r = vibefs_baddr_region(p.p_addr);
		b = vibefs_baddr_block(p.p_addr);
		/* Its bitmap blocks and the region header. */
		if (vibefs_cache_room(a->a_cache) <
		    (b + p.p_n - 1) / BITS - b / BITS + 2)
			continue;
		g = areg_at(a, r);
		vibefs_mutex_lock(&g->r_lock);
		held = HELD_NO;
		error = held_set(g, b, p.p_n);
		if (error == 0) {
			/*
			 * Bits that stay set already keep the blocks from
			 * being allocated: held too, they would be taken off
			 * the free count twice.
			 */
			error = release_locked(a, g, r, b, p.p_n);
			if (error != 0)
				held_clear(g, b, p.p_n);
			held = error == 0 ? HELD_YES :
			    error == ENOSPC ? HELD_LOST : HELD_NO;
		}
		vibefs_mutex_unlock(&g->r_lock);
		if (held == HELD_NO)
			vibefs_os_log(VIBEFS_LOG_ERR, "region %u: blocks %u+%u "
			    "stay pending (errno %d)", r, b, p.p_n, error);
		vibefs_mutex_lock(&a->a_pend_lock);
		a->a_pend[i].p_held = held;
		/* Free once this very transaction is on the disk. */
		if (held != HELD_NO)
			a->a_pend[i].p_tag = seq - 1;
		vibefs_mutex_unlock(&a->a_pend_lock);
	}
	vibefs_mutex_lock(&a->a_pend_lock);
	/* What is dirty now is counted as such; what is left is still owed. */
	for (i = 0; i < a->a_npend; i++)
		owed_mark(a, a->a_pend[i].p_addr, a->a_pend[i].p_n, 0);
	for (i = 0; i < a->a_npend; i++)
		if (a->a_pend[i].p_held == HELD_NO)
			owed_mark(a, a->a_pend[i].p_addr, a->a_pend[i].p_n, 1);
	a->a_preparing = 0;
	vibefs_cond_broadcast(&a->a_pend_cv);
	vibefs_mutex_unlock(&a->a_pend_lock);
}

/*
 * Frees the pending runs whose sync is done: their bits are clear on the
 * disk already, so no block is written here. A claimed run stays in
 * as_pending, and in a_inflight, until it can be allocated, so
 * that "nothing pending" means "everything is free" for whoever reads
 * the statistics, and so that synced() can wait for the runs another
 * thread is still releasing.
 */
static void
release_ready(struct vibefs_alloc *a)
{
	struct pend *ready = NULL, *p;
	struct areg *g;
	size_t n = 0, i, j;
	uint32_t r;
	int error;

	vibefs_mutex_lock(&a->a_pend_lock);
	while (a->a_preparing)
		vibefs_cond_wait(&a->a_pend_cv, &a->a_pend_lock);
	for (i = 0; i < a->a_npend; i++)
		if (a->a_pend[i].p_held != HELD_NO &&
		    a->a_pend[i].p_tag < a->a_done)
			n++;
	if (n > 0)
		ready = vibefs_os_alloc(n * sizeof(*ready));
	if (ready != NULL) {
		for (i = 0, j = 0, n = 0; i < a->a_npend; i++) {
			p = &a->a_pend[i];
			if (p->p_held != HELD_NO && p->p_tag < a->a_done)
				ready[n++] = *p;
			else
				a->a_pend[j++] = *p;
		}
		a->a_npend = j;
		a->a_inflight += (unsigned)n;
	}
	vibefs_mutex_unlock(&a->a_pend_lock);

	for (i = 0; i < n && ready != NULL; i++) {
		r = vibefs_baddr_region(ready[i].p_addr);
		g = areg_at(a, r);
		error = ready[i].p_held == HELD_LOST ? ENOSPC : 0;
		if (error == 0) {
			discard_freed(a, ready[i].p_addr, ready[i].p_n);
			vibefs_mutex_lock(&g->r_lock);
			held_clear(g, vibefs_baddr_block(ready[i].p_addr),
			    ready[i].p_n);
			vibefs_mutex_unlock(&g->r_lock);
		} else
			release_failed(a, r,
			    vibefs_baddr_block(ready[i].p_addr),
			    ready[i].p_n, error);
		vibefs_mutex_lock(&a->a_pend_lock);
		a->a_pending -= ready[i].p_n;
		if (error == 0)
			a->a_released += ready[i].p_n;
		if (--a->a_inflight == 0)
			vibefs_cond_broadcast(&a->a_pend_cv);
		vibefs_mutex_unlock(&a->a_pend_lock);
	}
	if (ready != NULL)
		vibefs_os_free(ready, n * sizeof(*ready));
}

/*
 * A sync is done. When this returns, every run pending before that
 * sync began can be allocated, including the ones that another
 * thread (the background writer) claimed and is still releasing.
 * Nothing here holds a lock that a release needs.
 */
static void
synced(void *arg, uint64_t seq)
{
	struct vibefs_alloc *a = arg;

	vibefs_mutex_lock(&a->a_pend_lock);
	if (seq > a->a_done)
		a->a_done = seq;
	vibefs_mutex_unlock(&a->a_pend_lock);
	release_ready(a);
	vibefs_mutex_lock(&a->a_pend_lock);
	while (a->a_inflight != 0)
		vibefs_cond_wait(&a->a_pend_cv, &a->a_pend_lock);
	vibefs_mutex_unlock(&a->a_pend_lock);
}

/*
 * Choosing a region.
 */

/*
 * Balance between disks, by the share of each that is free (not by bytes:
 * a small disk is not passed over for being small). A new directory goes
 * to the freest; the data of a new file stays with its directory until
 * that disk is BAL_GAP fuller than the freest.
 */
#define BAL_GAP		100	/* permille */
#define BAL_TTL		64	/* answers from one look at the disks */

struct dsum {
	uint64_t	free, size;
	int		ok;	/* has a region that serves the request */
};

/*
 * The sums of every disk, over the active regions whose counters are
 * known, for vibefs_os_free; NULL: one disk, or no memory. ok: some region
 * not in tried has min blocks free (or a free inode, with inodes).
 */
static struct dsum *
disk_sums(struct vibefs_alloc *a, uint32_t min, int inodes,
    const uint8_t *tried, uint32_t nreg, uint32_t *ndp)
{
	struct dsum *s;
	struct areg *g;
	uint32_t r, d, nd;

	(void)vibefs_fs_region_dev(a->a_fs, 0, &nd);
	if (nd < 2)
		return NULL;
	s = vibefs_os_alloc(nd * sizeof(*s));
	if (s == NULL)
		return NULL;
	memset(s, 0, nd * sizeof(*s));
	for (r = 0; r < nreg; r++) {
		d = vibefs_fs_region_dev(a->a_fs, r, NULL);
		if (d >= nd)
			continue;
		g = areg_at(a, r);
		vibefs_mutex_lock(&g->r_lock);
		if (g->r_active && !g->r_bad && g->r_valid) {
			s[d].free += g->r_free;
			s[d].size += g->r_size;
			if ((tried == NULL || !((tried[r / 8] >> (r % 8)) & 1)) &&
			    (g->r_free >= min || (inodes && g->r_ifree > 0)))
				s[d].ok = 1;
		}
		vibefs_mutex_unlock(&g->r_lock);
	}
	*ndp = nd;
	return s;
}

static uint32_t
free_share(const struct dsum *s)
{
	return s->size == 0 ? 0 : (uint32_t)(s->free * 1000 / s->size);
}

/*
 * The disk to allocate on; NONE: any. home (NONE: none) is kept while it
 * can serve and no disk that can is BAL_GAP emptier.
 */
static uint32_t
freest_disk(struct vibefs_alloc *a, uint32_t min, int inodes,
    const uint8_t *tried, uint32_t nreg, uint32_t home)
{
	uint32_t d, nd = 0, best = NONE;
	struct dsum *s;

	s = disk_sums(a, min, inodes, tried, nreg, &nd);
	if (s == NULL)
		return NONE;
	for (d = 0; d < nd; d++)
		if (s[d].ok && (best == NONE ||
		    free_share(&s[d]) > free_share(&s[best])))
			best = d;
	if (best != NONE && home < nd && s[home].ok &&
	    free_share(&s[best]) < free_share(&s[home]) + BAL_GAP)
		best = home;
	vibefs_os_free(s, nd * sizeof(*s));
	return best;
}

/* n blocks were taken, or the disks changed (n: UINT64_MAX). */
static void
bal_took(struct vibefs_alloc *a, uint64_t n)
{
	vibefs_mutex_lock(&a->a_pend_lock);
	if (n >= a->a_bal_room)
		a->a_bal_left = 0;
	else
		a->a_bal_room -= n;
	vibefs_mutex_unlock(&a->a_pend_lock);
}

int
vibefs_alloc_crowded(struct vibefs_alloc *a, uint32_t region)
{
	uint32_t d, i, nd, most = 0, mine, *share, *old;
	uint32_t oldnd;
	struct dsum *s;
	uint64_t room = UINT64_MAX;
	int crowded;

	d = vibefs_fs_region_dev(a->a_fs, region, &nd);
	if (nd < 2 || d >= nd)
		return 0;
	/* Looking at every region for every new file costs too much. */
	vibefs_mutex_lock(&a->a_pend_lock);
	if (a->a_bal_left > 0 && a->a_bal_nd == nd) {
		a->a_bal_left--;
		for (i = 0; i < nd; i++)
			if (a->a_bal[i] > most)
				most = a->a_bal[i];
		crowded = most - a->a_bal[d] >= BAL_GAP;
		vibefs_mutex_unlock(&a->a_pend_lock);
		return crowded;
	}
	vibefs_mutex_unlock(&a->a_pend_lock);
	s = disk_sums(a, 1, 0, NULL, areg_count(a), &nd);
	if (s == NULL)
		return 0;
	share = vibefs_os_alloc(nd * sizeof(*share));
	if (share == NULL || d >= nd) {
		vibefs_os_free(s, nd * sizeof(*s));
		if (share != NULL)
			vibefs_os_free(share, nd * sizeof(*share));
		return 0;
	}
	for (i = 0; i < nd; i++) {
		share[i] = free_share(&s[i]);
		/* 1% of the smallest disk. */
		if (s[i].size != 0 && s[i].size / 100 < room)
			room = s[i].size / 100;
		if (share[i] > most)
			most = share[i];
	}
	mine = share[d];
	vibefs_os_free(s, nd * sizeof(*s));
	vibefs_mutex_lock(&a->a_pend_lock);
	old = a->a_bal;
	oldnd = a->a_bal_nd;
	a->a_bal = share;
	a->a_bal_nd = nd;
	a->a_bal_left = BAL_TTL;
	a->a_bal_room = room;
	vibefs_mutex_unlock(&a->a_pend_lock);
	if (old != NULL)
		vibefs_os_free(old, oldnd * sizeof(*old));
	return most - mine >= BAL_GAP;
}

/*
 * The active region with the most free blocks, at least min, on the disk
 * freest_disk chooses (near: a region of the disk to keep to, NONE: none);
 * elsewhere if that disk has none any more. A region whose counters could
 * not be read yet is the last resort: using it reads them.
 */
static uint32_t
best_region(struct vibefs_alloc *a, uint32_t min, int inodes,
    const uint8_t *tried, uint32_t nreg, uint32_t near)
{
	struct areg *g;
	uint32_t r, best = NONE, most = 0, f, unknown = NONE, d;
	uint32_t any = NONE, anymost = 0;
	int ok;

	d = freest_disk(a, min, inodes, tried, nreg, near == NONE ? NONE :
	    vibefs_fs_region_dev(a->a_fs, near, NULL));
	for (r = 0; r < nreg; r++) {
		if (tried != NULL && (tried[r / 8] >> (r % 8)) & 1)
			continue;
		g = areg_at(a, r);
		vibefs_mutex_lock(&g->r_lock);
		f = g->r_free;
		ok = g->r_active && !g->r_bad && g->r_valid &&
		    (f >= min || (inodes && g->r_ifree > 0));
		if (g->r_active && !g->r_bad && !g->r_valid &&
		    unknown == NONE)
			unknown = r;
		vibefs_mutex_unlock(&g->r_lock);
		if (ok && d != NONE &&
		    vibefs_fs_region_dev(a->a_fs, r, NULL) != d) {
			if (any == NONE || f > anymost) {
				any = r;
				anymost = f;
			}
			ok = 0;
		}
		if (ok && (best == NONE || f > most)) {
			best = r;
			most = f;
		}
	}
	if (best == NONE)
		best = any;
	return best != NONE ? best : unknown;
}

static int
in_region(struct vibefs_alloc *a, uint32_t r)
{
	struct areg *g = areg_at(a, r);

	return g != NULL && g->r_active;
}

/*
 * May blocks and inodes of region r be given back? Also while a disk is
 * being removed: nothing new goes there, but files are still deleted.
 */
static int
may_free(struct vibefs_alloc *a, uint32_t r)
{
	struct areg *g = areg_at(a, r);

	return g != NULL && (g->r_active || g->r_draining);
}

/*
 * The size of the reserve: 1/256 of the active regions, between 1 MiB and
 * 1 GiB, and never more than 1/8 of them (a small disk keeps a small
 * reserve). Enough for the new tree of a removal or of a repair of the
 * file system, which are written before the old one is dropped.
 */
uint64_t
vibefs_alloc_reserve_for(uint64_t total_blocks)
{
	uint64_t r = total_blocks / 256;

	if (r < 256)
		r = 256;
	if (r > 262144)
		r = 262144;
	if (r > total_blocks / 8)
		r = total_blocks / 8;
	return r;
}

static void
reserve_set(struct vibefs_alloc *a)
{
	uint64_t total = 0;
	uint32_t r, n = areg_count(a);
	struct areg *g;

	for (r = 0; r < n; r++) {
		g = areg_at(a, r);
		if (g->r_active)
			total += g->r_size;
	}
	a->a_reserve = a->a_reserve_on != 0 ?
	    vibefs_alloc_reserve_for(total) : 0;
}

/*
 * The reserve: how many blocks file data may still take, at most need,
 * with the reserve kept. A region whose counters are not known yet is
 * counted as having room (the check fails open, never shut). Stops adding
 * as soon as the answer is clear, so the common case reads one region.
 */
static uint64_t
data_room(struct vibefs_alloc *a, uint64_t need)
{
	struct areg *g;
	uint64_t sum = 0, goal = a->a_reserve + need;
	uint32_t r, n = areg_count(a);

	for (r = 0; r < n && sum < goal; r++) {
		g = areg_at(a, r);
		vibefs_mutex_lock(&g->r_lock);
		if (g->r_active && !g->r_bad) {
			if (!g->r_valid)
				sum = goal;
			else
				sum += free_usable(g);
		}
		vibefs_mutex_unlock(&g->r_lock);
	}
	return sum > a->a_reserve ? sum - a->a_reserve : 0;
}

static uint64_t
resv_get(struct vibefs_alloc *a)
{
	uint64_t n;

	vibefs_mutex_lock(&a->a_pend_lock);
	n = a->a_resv;
	vibefs_mutex_unlock(&a->a_pend_lock);
	return n;
}

/*
 * Promises n more blocks to what will be allocated later: file data leaves
 * them alone. Metadata may still take them, out of the reserve's cushion.
 */
int
vibefs_alloc_resv_add(struct vibefs_alloc *a, uint64_t n)
{
	uint64_t need;

	/* Promised first, then looked: two cannot get the same blocks. */
	vibefs_mutex_lock(&a->a_pend_lock);
	a->a_resv += n;
	need = a->a_resv;
	vibefs_mutex_unlock(&a->a_pend_lock);
	if (data_room(a, need) >= need)
		return 0;
	vibefs_alloc_resv_sub(a, n);
	return ENOSPC;
}

uint64_t
vibefs_alloc_resv(struct vibefs_alloc *a)
{
	uint64_t n;

	vibefs_mutex_lock(&a->a_pend_lock);
	n = a->a_resv;
	vibefs_mutex_unlock(&a->a_pend_lock);
	return n;
}

void
vibefs_alloc_resv_sub(struct vibefs_alloc *a, uint64_t n)
{
	vibefs_mutex_lock(&a->a_pend_lock);
	a->a_resv -= n < a->a_resv ? n : a->a_resv;
	vibefs_mutex_unlock(&a->a_pend_lock);
}

int
vibefs_alloc_room(struct vibefs_alloc *a)
{
	uint64_t pending, resv = resv_get(a);

	if (a->a_reserve_on == 0 && resv == 0)
		return 1;
	if (data_room(a, resv + 1) > resv)
		return 1;
	/* Freed blocks waiting for a sync count: the next sync gives them. */
	vibefs_mutex_lock(&a->a_pend_lock);
	pending = a->a_pending;
	vibefs_mutex_unlock(&a->a_pend_lock);
	return pending > 0;
}

/*
 * An operation cannot sync (it would commit itself half
 * done), so blocks that wait for a commit are asked for before the next
 * operation starts: are some pending while little is left?
 */
int
vibefs_alloc_wants_commit(struct vibefs_alloc *a)
{
	uint64_t pending, resv = resv_get(a);

	if (a->a_reserve_on == 0 && resv == 0)
		return 0;
	if (data_room(a, resv + 256) >= resv + 256)
		return 0;
	vibefs_mutex_lock(&a->a_pend_lock);
	pending = a->a_pending;
	vibefs_mutex_unlock(&a->a_pend_lock);
	return pending > 0;
}

int
vibefs_alloc_blocks(struct vibefs_alloc *a, vibefs_baddr_t goal,
    uint32_t want, uint32_t min, int kind, vibefs_baddr_t *addr,
    uint32_t *got)
{
	struct areg *g;
	uint8_t *tried = NULL;
	uint32_t nreg = areg_count(a);
	size_t tsize = (nreg + 7) / 8;
	uint32_t r = NONE, start, n, w;
	int error = ENOSPC, hard = 0;
	uint64_t room, resv;

	if (min == 0 || min > want || want > a->a_fs->fs_full ||
	    (kind != VIBEFS_ALLOC_META && kind != VIBEFS_ALLOC_DATA) ||
	    (kind == VIBEFS_ALLOC_DATA && (want % a->a_dpb != 0 ||
	    min % a->a_dpb != 0)))
		return EINVAL;
	w = want;
	resv = kind == VIBEFS_ALLOC_DATA ? resv_get(a) : 0;
	if (kind == VIBEFS_ALLOC_DATA &&
	    (a->a_reserve_on != 0 || resv != 0)) {
		/* File data leaves the reserve and the promises alone. */
		room = data_room(a, resv + want);
		room = room > resv ? room - resv : 0;
		if (room < want)
			w = (uint32_t)(room / a->a_dpb * a->a_dpb);
		if (w < min)
			goto out;
	}
	r = goal != 0 && vibefs_baddr_region(goal) < nreg &&
	    in_region(a, vibefs_baddr_region(goal)) ?
	    vibefs_baddr_region(goal) : best_region(a, min, 0, NULL, nreg,
	    goal != 0 ? vibefs_baddr_region(goal) : NONE);
	while (r != NONE) {
		g = areg_at(a, r);
		vibefs_mutex_lock(&g->r_lock);
		error = region_alloc(a, g, r, vibefs_baddr_region(goal)
		    == r ? vibefs_baddr_block(goal) : 0, w, min, kind,
		    &start, &n);
		vibefs_mutex_unlock(&g->r_lock);
		if (error == 0)
			break;
		if (error != ENOSPC) {
			/* Unreadable, say: the next region. */
			if (hard == 0)
				hard = error;
			error = ENOSPC;
		}
		if (tried == NULL) {
			tried = vibefs_os_alloc(tsize);
			if (tried == NULL)
				return ENOMEM;
			memset(tried, 0, tsize);
		}
		tried[r / 8] |= (uint8_t)(1u << (r % 8));
		r = best_region(a, min, 0, tried, nreg,
		    goal != 0 ? vibefs_baddr_region(goal) : NONE);
	}
	if (r == NONE)
		error = ENOSPC;
out:
	if (tried != NULL)
		vibefs_os_free(tried, tsize);
	if (error == ENOSPC && hard != 0)
		error = hard;
	if (error == 0) {
		*addr = vibefs_baddr(r, start);
		*got = n;
		bal_took(a, n);
	}
	return error;
}

void
vibefs_alloc_free(struct vibefs_alloc *a, vibefs_baddr_t addr, uint32_t n,
    int kind)
{
	uint32_t r = vibefs_baddr_region(addr), b = vibefs_baddr_block(addr);
	uint32_t i;
	struct areg *g;
	int error;

	if (n == 0)
		return;
	if (!may_free(a, r) || b < 1 + a->a_nbm || b >= areg_at(a, r)->r_size ||
	    n > areg_at(a, r)->r_size - b || (kind != VIBEFS_ALLOC_META &&
	    kind != VIBEFS_ALLOC_DATA) || (kind == VIBEFS_ALLOC_DATA &&
	    (b % a->a_dpb != 0 || n % a->a_dpb != 0))) {
		vibefs_os_log(VIBEFS_LOG_ERR, "free of blocks %#llx+%u (kind %d) "
		    "refused: not blocks that can be allocated",
		    (unsigned long long)addr, n, kind);
		return;
	}
	if (kind == VIBEFS_ALLOC_META)
		for (i = 0; i < n; i++)
			vibefs_cache_forget(a->a_cache, addr + i);
	if (!free_when(a, addr, n))
		return;
	g = areg_at(a, r);
	vibefs_mutex_lock(&g->r_lock);
	error = release_locked(a, g, r, b, n);
	if (error != 0)
		release_failed(a, r, b, n, error);
	vibefs_mutex_unlock(&g->r_lock);
}

/* Free inodes of region r, after a chunk left it or came. */
static void
chunk_counted(struct vibefs_alloc *a, uint32_t r, uint64_t c, int came,
    uint32_t nfree)
{
	struct areg *g = areg_at(a, r);

	vibefs_mutex_lock(&g->r_lock);
	if (region_load(a, g, r) == 0) {
		if (came) {
			g->r_ifree += nfree;
			if (nfree > 0)
				g->r_igcursor = (uint32_t)c + 1;
		} else {
			g->r_ifree -= nfree < g->r_ifree ? nfree : g->r_ifree;
			if (g->r_igcursor == c + 1)
				g->r_igcursor = 0;
		}
		(void)hdr_write(a, g, r);
	}
	vibefs_mutex_unlock(&g->r_lock);
}

int
vibefs_alloc_chunk_move(struct vibefs_alloc *a, uint64_t c)
{
	struct vibefs_fs *fs = a->a_fs;
	struct vibefs_ichunk *ch, saved;
	struct vibefs_inode *in;
	vibefs_baddr_t old = 0, to;
	uint32_t got, b, s, nfree = 0;
	vibefs_ino_t ino;
	int error;

	vibefs_mutex_lock(&a->a_imap_lock);
	ch = c != 0 ? vibefs_imap_chunk(&fs->fs_imap, c) : NULL;
	if (ch != NULL && ch->ic_addr != 0) {
		old = ch->ic_addr;
		nfree = vibefs_popcount64(ch->ic_free);
	}
	vibefs_mutex_unlock(&a->a_imap_lock);
	if (old == 0 || !vibefs_alloc_draining(a, old))
		return ENOENT;
	in = vibefs_os_alloc(VIBEFS_META_SIZE);
	if (in == NULL)
		return ENOMEM;
	error = vibefs_alloc_blocks(a, 0, GROUP, GROUP, VIBEFS_ALLOC_META,
	    &to, &got);
	if (error != 0)
		goto out;
	/* The new blocks first; nothing points to them yet. */
	for (b = 0; b < GROUP && error == 0; b++) {
		ino = c * VIBEFS_ICHUNK_INODES + b * VIBEFS_INODES_PER_BLOCK;
		for (s = 0; s < VIBEFS_INODES_PER_BLOCK && error == 0; s++)
			error = vibefs_cache_read_inode(a->a_cache, ino + s,
			    &in[s]);
		if (error == 0)
			error = vibefs_cache_new_inodes(a->a_cache, to + b,
			    in);
	}
	if (error == 0) {
		vibefs_mutex_lock(&a->a_imap_lock);
		saved = *vibefs_imap_chunk(&fs->fs_imap, c);
		vibefs_rwlock_wrlock(&fs->fs_imap_lock);
		error = vibefs_imap_move(&fs->fs_imap, c, to);
		vibefs_rwlock_unlock(&fs->fs_imap_lock);
		if (error == 0)
			error = map_commit(a, c, &saved);
		vibefs_mutex_unlock(&a->a_imap_lock);
	}
	if (error != 0) {
		vibefs_alloc_free(a, to, GROUP, VIBEFS_ALLOC_META);
		goto out;
	}
	chunk_counted(a, vibefs_baddr_region(old), c, 0, nfree);
	chunk_counted(a, vibefs_baddr_region(to), c, 1, nfree);
	vibefs_alloc_free_now(a, old, GROUP, VIBEFS_ALLOC_META);
out:
	vibefs_os_free(in, VIBEFS_META_SIZE);
	return error;
}

int
vibefs_alloc_inode_next(struct vibefs_alloc *a, uint64_t *cursor,
    vibefs_ino_t *ino)
{
	struct vibefs_imap *m = &a->a_fs->fs_imap;
	const struct vibefs_ichunk *ch;
	uint64_t i = *cursor, c, n;
	int error = ENOENT;

	vibefs_mutex_lock(&a->a_imap_lock);
	n = vibefs_imap_nchunks(m) * VIBEFS_ICHUNK_INODES;
	for (; i < n && error == ENOENT; i++) {
		c = i / VIBEFS_ICHUNK_INODES;
		ch = vibefs_imap_chunk(m, c);
		if (ch->ic_addr == 0) {
			i = (c + 1) * VIBEFS_ICHUNK_INODES - 1;
			continue;
		}
		if (i <= VIBEFS_SINO_JOURNAL && i != VIBEFS_SINO_ROOT)
			continue;
		if (vibefs_imap_used(m, i)) {
			*ino = i;
			error = 0;
		}
	}
	vibefs_mutex_unlock(&a->a_imap_lock);
	*cursor = i;
	return error;
}

int
vibefs_alloc_region_used(struct vibefs_alloc *a, uint32_t r, uint32_t *used,
    uint32_t *nfree)
{
	struct areg *g = areg_at(a, r);
	int error;

	if (g == NULL)
		return EINVAL;
	vibefs_mutex_lock(&g->r_lock);
	error = region_load(a, g, r);
	if (error == 0) {
		*nfree = free_usable(g);
		*used = g->r_size - 1 - a->a_nbm - *nfree;
	}
	vibefs_mutex_unlock(&g->r_lock);
	return error;
}

uint64_t
vibefs_alloc_kept(struct vibefs_alloc *a)
{
	return a->a_reserve + resv_get(a);
}

uint32_t
vibefs_alloc_dpb(const struct vibefs_alloc *a)
{
	return a->a_dpb;
}

int
vibefs_alloc_draining(struct vibefs_alloc *a, vibefs_baddr_t addr)
{
	uint32_t r = vibefs_baddr_region(addr);

	return r < areg_count(a) && areg_at(a, r)->r_draining &&
	    !areg_at(a, r)->r_kept;
}

void
vibefs_alloc_free_now(struct vibefs_alloc *a, vibefs_baddr_t addr, uint32_t n,
    int kind)
{
	uint32_t r = vibefs_baddr_region(addr), b = vibefs_baddr_block(addr);
	uint32_t i;
	struct areg *g;
	int error;

	if (n == 0)
		return;
	if (!vibefs_alloc_draining(a, addr) || b < 1 + a->a_nbm ||
	    b >= areg_at(a, r)->r_size || n > areg_at(a, r)->r_size - b) {
		vibefs_alloc_free(a, addr, n, kind);
		return;
	}
	if (kind == VIBEFS_ALLOC_META)
		for (i = 0; i < n; i++)
			vibefs_cache_forget(a->a_cache, addr + i);
	g = areg_at(a, r);
	vibefs_mutex_lock(&g->r_lock);
	error = release_locked(a, g, r, b, n);
	if (error != 0)
		release_failed(a, r, b, n, error);
	vibefs_mutex_unlock(&g->r_lock);
}

int
vibefs_alloc_bt_alloc(void *arg, vibefs_baddr_t hint, vibefs_baddr_t *addr)
{
	uint32_t got;

	return vibefs_alloc_blocks(arg, hint, 1, 1, VIBEFS_ALLOC_META, addr,
	    &got);
}

void
vibefs_alloc_bt_free(void *arg, vibefs_baddr_t addr)
{
	vibefs_alloc_free(arg, addr, 1, VIBEFS_ALLOC_META);
}

/*
 * Inodes.
 */

static int
next_gen(struct vibefs_alloc *a, uint64_t *gen)
{
	uint64_t limit;
	int error = 0;

	vibefs_mutex_lock(&a->a_gen_lock);
	if (a->a_gen_next >= a->a_gen_limit) {
		limit = a->a_gen_next + a->a_gen_batch;
		if (a->a_save_gen != NULL)
			error = a->a_save_gen(a->a_arg, limit);
		if (error == 0)
			a->a_gen_limit = limit;
	}
	if (error == 0)
		*gen = a->a_gen_next++;
	vibefs_mutex_unlock(&a->a_gen_lock);
	return error;
}

/*
 * Writes both copies of map block k. a_imap_lock held. The two go into
 * the same transaction.
 */
static int
map_write(struct vibefs_alloc *a, uint32_t k)
{
	struct vibefs_fs *fs = a->a_fs;
	struct vibefs_imap_block *b = (struct vibefs_imap_block *)
	    (void *)a->a_mapbuf;
	struct vibefs_imap_loc *il = &fs->fs_imap_loc[k];
	vibefs_baddr_t at[2] = { il->il_a, il->il_b };
	int i, error = 0;

	il->il_version++;
	for (i = 0; i < 2 && error == 0; i++) {
		vibefs_imap_encode(&fs->fs_imap, k, b, at[i], il->il_version,
		    &fs->fs_meta);
		error = vibefs_cache_write(a->a_cache, at[i], b);
	}
	return error;
}

/*
 * Changes chunk c of the map and writes its block. If the block cannot
 * be written the entry is put back. a_imap_lock held; the caller made the
 * change in *saved -> the entry under fs_imap_lock.
 */
static int
map_commit(struct vibefs_alloc *a, uint64_t c,
    const struct vibefs_ichunk *saved)
{
	struct vibefs_fs *fs = a->a_fs;
	uint32_t k = (uint32_t)(c / VIBEFS_IMAP_PER_BLOCK);
	int error;

	error = map_write(a, k);
	if (error != 0) {
		vibefs_rwlock_wrlock(&fs->fs_imap_lock);
		*vibefs_imap_chunk(&fs->fs_imap, c) = *saved;
		vibefs_rwlock_unlock(&fs->fs_imap_lock);
		(void)map_write(a, k);
	}
	return error;
}

/* A map entry with no chunk, a_imap_lock held. 0 if the map is full. */
static uint64_t
map_entry_free(struct vibefs_alloc *a)
{
	struct vibefs_imap *m = &a->a_fs->fs_imap;
	uint64_t c, n = vibefs_imap_nchunks(m);

	for (c = a->a_chunk_hint; c < n; c++)
		if (vibefs_imap_chunk(m, c)->ic_addr == 0) {
			a->a_chunk_hint = c;
			return c;
		}
	a->a_chunk_hint = n;
	return 0;
}

/* Seals and writes the node or index block sf at addr. */
static int
index_block_write(struct vibefs_alloc *a, struct vibefs_sysfile_block *sf,
    vibefs_baddr_t addr)
{
	vibefs_le64_set(&sf->sf_hdr.h_self, addr);
	return vibefs_cache_write(a->a_cache, addr, sf);
}

/* The newer of the two copies of the node at pair, into sf. */
static int
node_get(struct vibefs_alloc *a, const vibefs_baddr_t pair[2], unsigned level,
    struct vibefs_sysfile_block *sf)
{
	struct vibefs_sysfile_block *other;
	int i, error, have = 0, first = EBADMSG;

	other = vibefs_os_alloc(sizeof(*other));
	if (other == NULL)
		return ENOMEM;
	for (i = 0; i < 2; i++) {
		error = vibefs_cache_read(a->a_cache, pair[i],
		    VIBEFS_MAGIC_SYSFILE, other);
		/* The checksum was verified when it was read in. */
		if (error == 0 && (vibefs_le16_get(&other->sf_hdr.h_type) !=
		    VIBEFS_T_IMAP_NODE ||
		    vibefs_le16_get(&other->sf_hdr.h_level) != level))
			error = EBADMSG;
		if (error != 0) {
			first = error;
			continue;
		}
		if (!have || vibefs_le64_get(&other->sf_hdr.h_version) >
		    vibefs_le64_get(&sf->sf_hdr.h_version))
			memcpy(sf, other, sizeof(*sf));
		have = 1;
	}
	vibefs_os_free(other, sizeof(*other));
	return have ? 0 : first;
}

/* A new node of the index with one entry. */
static int
node_new(struct vibefs_alloc *a, const vibefs_baddr_t pair[2], unsigned level,
    uint32_t slot, const vibefs_baddr_t child[2])
{
	struct vibefs_sysfile_block *sf = (struct vibefs_sysfile_block *)
	    (void *)a->a_mapbuf;
	struct vibefs_hdr_sysfile *hs;
	int i, error = 0;

	for (i = 0; i < 2 && error == 0; i++) {
		memset(sf, 0, sizeof(*sf));
		vibefs_le32_set(&sf->sf_hdr.h_magic, VIBEFS_MAGIC_SYSFILE);
		vibefs_le64_set(&sf->sf_hdr.h_version, 1);
		sf->sf_hdr.h_fs_id = a->a_fs->fs_meta;
		vibefs_le64_set(&sf->sf_hdr.h_owner, VIBEFS_SINO_IMAP);
		vibefs_le16_set(&sf->sf_hdr.h_type, VIBEFS_T_IMAP_NODE);
		vibefs_le16_set(&sf->sf_hdr.h_level, (uint16_t)level);
		hs = (struct vibefs_hdr_sysfile *)(void *)
		    sf->sf_hdr.h_specific;
		vibefs_le16_set(&hs->hs_entsize,
		    (uint16_t)sizeof(struct vibefs_imap_idx));
		vibefs_le16_set(&hs->hs_perblock, VIBEFS_IMAP_IDX_PER_BLOCK);
		vibefs_le64_set(&sf->sf_u.imap[slot].ix_a, child[0]);
		vibefs_le64_set(&sf->sf_u.imap[slot].ix_b, child[1]);
		error = index_block_write(a, sf, pair[i]);
	}
	return error;
}

/*
 * Sets the entry depth levels below the root on the path p to child: the
 * link that makes what hangs from it part of the index. a_imap_lock held.
 */
static int
index_put(struct vibefs_alloc *a, const struct vibefs_imap_path *p,
    unsigned depth, const vibefs_baddr_t child[2])
{
	struct vibefs_sysfile_block *sf = (struct vibefs_sysfile_block *)
	    (void *)a->a_mapbuf;
	vibefs_baddr_t at = a->a_imap_idx[p->root / VIBEFS_IMAP_IDX_PER_BLOCK];
	vibefs_baddr_t pair[2];
	struct vibefs_imap_idx *ix;
	unsigned d;
	int i, error;

	error = vibefs_cache_read(a->a_cache, at, VIBEFS_MAGIC_SYSFILE, sf);
	if (error != 0)
		return error;
	ix = &sf->sf_u.imap[p->root % VIBEFS_IMAP_IDX_PER_BLOCK];
	for (d = 0; d < depth; d++) {
		pair[0] = vibefs_le64_get(&ix->ix_a);
		pair[1] = vibefs_le64_get(&ix->ix_b);
		error = node_get(a, pair, p->level - d, sf);
		if (error != 0)
			return error;
		ix = &sf->sf_u.imap[p->slot[d]];
	}
	vibefs_le64_set(&ix->ix_a, child[0]);
	vibefs_le64_set(&ix->ix_b, child[1]);
	if (depth == 0)
		return index_block_write(a, sf, at);
	for (i = 0; i < 2 && error == 0; i++)
		error = index_block_write(a, sf, pair[i]);
	return error;
}

/* The entry depth levels below the root on the path p. a_imap_lock held. */
static int
index_get(struct vibefs_alloc *a, const struct vibefs_imap_path *p,
    unsigned depth, vibefs_baddr_t out[2])
{
	struct vibefs_sysfile_block *sf = (struct vibefs_sysfile_block *)
	    (void *)a->a_mapbuf;
	vibefs_baddr_t at = a->a_imap_idx[p->root / VIBEFS_IMAP_IDX_PER_BLOCK];
	const struct vibefs_imap_idx *ix;
	vibefs_baddr_t pair[2];
	unsigned d;
	int error;

	error = vibefs_cache_read(a->a_cache, at, VIBEFS_MAGIC_SYSFILE, sf);
	if (error != 0)
		return error;
	ix = &sf->sf_u.imap[p->root % VIBEFS_IMAP_IDX_PER_BLOCK];
	for (d = 0; d < depth; d++) {
		pair[0] = vibefs_le64_get(&ix->ix_a);
		pair[1] = vibefs_le64_get(&ix->ix_b);
		error = node_get(a, pair, p->level - d, sf);
		if (error != 0)
			return error;
		ix = &sf->sf_u.imap[p->slot[d]];
	}
	out[0] = vibefs_le64_get(&ix->ix_a);
	out[1] = vibefs_le64_get(&ix->ix_b);
	return 0;
}

/*
 * index_put, undone if it fails half way. *stuck: it could not be undone,
 * so what child names may be in the index and must not be freed.
 */
static int
index_set(struct vibefs_alloc *a, const struct vibefs_imap_path *p,
    unsigned depth, const vibefs_baddr_t child[2], int *stuck)
{
	vibefs_baddr_t old[2];
	int error;

	*stuck = 0;
	error = index_get(a, p, depth, old);
	if (error != 0)
		return error;
	error = index_put(a, p, depth, child);
	if (error != 0)
		*stuck = index_put(a, p, depth, old) != 0;
	return error;
}

/* Is the node at depth d on the path p first used by this map block? */
static int
index_first_use(const struct vibefs_imap_path *p, unsigned d)
{
	while (d < p->level && p->slot[d] == 0)
		d++;
	return d == p->level;
}

/*
 * The nodes that map block k needs and that are not there yet: the last
 * ones of its path, those below an entry that is the first of its node.
 */
static unsigned
index_new_nodes(const struct vibefs_imap_path *p)
{
	unsigned n = 0, d;

	for (d = p->level; d > 0 && p->slot[d - 1] == 0; d--)
		n++;
	return n;
}

/*
 * One block, on a region of another disk than the one of other when there
 * is one.
 */
static int
map_block_pair(struct vibefs_alloc *a, uint32_t near, vibefs_baddr_t pair[2])
{
	struct vibefs_fs *fs = a->a_fs;
	uint32_t got, r, nreg = areg_count(a);
	unsigned d;
	int error;

	error = vibefs_alloc_blocks(a, vibefs_baddr(near, 0), 1, 1,
	    VIBEFS_ALLOC_META, &pair[0], &got);
	if (error != 0)
		return error;
	d = vibefs_fs_region_dev(fs, vibefs_baddr_region(pair[0]), NULL);
	for (r = 0; r < nreg; r++)
		if (vibefs_fs_region_dev(fs, r, NULL) != d && in_region(a, r))
			break;
	error = vibefs_alloc_blocks(a, vibefs_baddr(r < nreg ? r :
	    vibefs_baddr_region(pair[0]), 0), 1, 1, VIBEFS_ALLOC_META,
	    &pair[1], &got);
	if (error != 0) {
		vibefs_alloc_free(a, pair[0], 1, VIBEFS_ALLOC_META);
		pair[0] = 0;
	}
	return error;
}

/*
 * One more block for a full map, its two copies on two disks when there
 * are two, and the index nodes it needs. Called with no lock held.
 */
static int
map_grow(struct vibefs_alloc *a, uint32_t near)
{
	struct vibefs_fs *fs = a->a_fs;
	vibefs_baddr_t pair[1 + VIBEFS_IMAP_LEVELS][2];
	struct vibefs_imap_path p;
	uint32_t k;
	unsigned i, n = 0, nnew, d;
	int error, stuck = 0;

	memset(pair, 0, sizeof(pair));
	vibefs_rwlock_rdlock(&fs->fs_imap_lock);
	k = fs->fs_imap.im_nblocks;
	vibefs_rwlock_unlock(&fs->fs_imap_lock);
	if (k >= fs->fs_imap_max)
		return ENOSPC;
	vibefs_imap_path(fs->fs_imap_nroot, k, &p);
	nnew = index_new_nodes(&p);
	/* pair[0] is the map block, the others the new nodes, top first. */
	for (n = 0; n <= nnew; n++) {
		error = map_block_pair(a, near, pair[n]);
		if (error != 0)
			goto undo;
	}

	vibefs_mutex_lock(&a->a_imap_lock);
	if (map_entry_free(a) != 0 || fs->fs_imap.im_nblocks != k) {
		/* Someone else grew it. */
		vibefs_mutex_unlock(&a->a_imap_lock);
		error = 0;
		goto undo;
	}
	vibefs_rwlock_wrlock(&fs->fs_imap_lock);
	error = vibefs_fs_imap_reserve(fs, k + 1);
	if (error == 0)
		error = vibefs_imap_add_block(&fs->fs_imap);
	if (error == 0) {
		fs->fs_imap_loc[k].il_a = pair[0][0];
		fs->fs_imap_loc[k].il_b = pair[0][1];
		fs->fs_imap_loc[k].il_version = 0;
	}
	vibefs_rwlock_unlock(&fs->fs_imap_lock);
	if (error == 0) {
		error = map_write(a, k);
		/* The new nodes from the bottom, then the link to them. */
		for (i = nnew; i > 0 && error == 0; i--) {
			d = p.level - nnew + i - 1;
			error = node_new(a, pair[i], p.level - d, p.slot[d],
			    i == nnew ? pair[0] : pair[i + 1]);
		}
		if (error == 0)
			error = index_set(a, &p, p.level - nnew,
			    nnew != 0 ? pair[1] : pair[0], &stuck);
		if (stuck)
			n = 0;		/* leaked rather than reused */
		if (error != 0) {
			vibefs_rwlock_wrlock(&fs->fs_imap_lock);
			vibefs_imap_remove_block(&fs->fs_imap);
			vibefs_rwlock_unlock(&fs->fs_imap_lock);
		}
	}
	vibefs_mutex_unlock(&a->a_imap_lock);
	if (error == 0)
		return 0;
undo:
	for (i = 0; i < n; i++) {
		vibefs_alloc_free(a, pair[i][0], 1, VIBEFS_ALLOC_META);
		vibefs_alloc_free(a, pair[i][1], 1, VIBEFS_ALLOC_META);
	}
	return error;
}

/*
 * Map block k and the path to its entry; its two copies into loc.
 * ENOENT: there is no map block k.
 */
static int
map_block_at(struct vibefs_alloc *a, uint32_t k, struct vibefs_imap_path *p,
    vibefs_baddr_t loc[2])
{
	struct vibefs_fs *fs = a->a_fs;
	int error = ENOENT;

	vibefs_rwlock_rdlock(&fs->fs_imap_lock);
	if (k < fs->fs_imap.im_nblocks) {
		loc[0] = fs->fs_imap_loc[k].il_a;
		loc[1] = fs->fs_imap_loc[k].il_b;
		vibefs_imap_path(fs->fs_imap_nroot, k, p);
		error = 0;
	}
	vibefs_rwlock_unlock(&fs->fs_imap_lock);
	return error;
}

uint32_t
vibefs_alloc_map_blocks(struct vibefs_alloc *a, uint32_t r)
{
	struct vibefs_imap_path p;
	vibefs_baddr_t loc[2], pair[2];
	uint32_t k, n = 0;
	unsigned d;
	int i;

	for (k = 0; map_block_at(a, k, &p, loc) == 0; k++) {
		for (i = 0; i < 2; i++)
			n += vibefs_baddr_region(loc[i]) == r;
		vibefs_mutex_lock(&a->a_imap_lock);
		for (d = 0; d < p.level; d++) {
			if (!index_first_use(&p, d) ||
			    index_get(a, &p, d, pair) != 0)
				continue;
			for (i = 0; i < 2; i++)
				n += vibefs_baddr_region(pair[i]) == r;
		}
		vibefs_mutex_unlock(&a->a_imap_lock);
	}
	return n;
}

/*
 * A block for something that leaves region from, not on a region of
 * avoid[]; on another disk than the one of other if it can, and in a
 * region already in use before an empty one, which a removal may want.
 */
static int
move_target(struct vibefs_alloc *a, uint32_t from, const uint8_t *avoid,
    vibefs_baddr_t other, vibefs_baddr_t *addr)
{
	struct vibefs_fs *fs = a->a_fs;
	uint32_t r, got, nreg = areg_count(a);
	unsigned d;
	int pass, error;

	d = vibefs_fs_region_dev(fs, vibefs_baddr_region(other), NULL);
	for (pass = 0; pass < 4; pass++) {
		for (r = 0; r < nreg; r++) {
			if (r == from || avoid[r] || !in_region(a, r) ||
			    (pass < 2 &&
			    vibefs_fs_region_dev(fs, r, NULL) == d) ||
			    (pass % 2 == 0 &&
			    vibefs_alloc_region_empty(a, r, 0)))
				continue;
			error = vibefs_alloc_blocks(a, vibefs_baddr(r, 0), 1,
			    1, VIBEFS_ALLOC_META, addr, &got);
			if (error != 0)
				continue;
			if (vibefs_baddr_region(*addr) == r)
				return 0;
			vibefs_alloc_free(a, *addr, 1, VIBEFS_ALLOC_META);
		}
	}
	return ENOSPC;
}

/* Copy i of map block k goes to addr, which is freed if it cannot. */
static int
map_copy_move(struct vibefs_alloc *a, uint32_t k,
    const struct vibefs_imap_path *p, int i, vibefs_baddr_t addr)
{
	struct vibefs_fs *fs = a->a_fs;
	vibefs_baddr_t pair[2], old;
	int error, stuck = 0;

	vibefs_mutex_lock(&a->a_imap_lock);
	vibefs_rwlock_wrlock(&fs->fs_imap_lock);
	old = i == 0 ? fs->fs_imap_loc[k].il_a : fs->fs_imap_loc[k].il_b;
	if (i == 0)
		fs->fs_imap_loc[k].il_a = addr;
	else
		fs->fs_imap_loc[k].il_b = addr;
	pair[0] = fs->fs_imap_loc[k].il_a;
	pair[1] = fs->fs_imap_loc[k].il_b;
	vibefs_rwlock_unlock(&fs->fs_imap_lock);
	error = map_write(a, k);
	if (error == 0)
		error = index_set(a, p, p->level, pair, &stuck);
	if (error != 0 && !stuck) {
		vibefs_rwlock_wrlock(&fs->fs_imap_lock);
		if (i == 0)
			fs->fs_imap_loc[k].il_a = old;
		else
			fs->fs_imap_loc[k].il_b = old;
		vibefs_rwlock_unlock(&fs->fs_imap_lock);
	}
	vibefs_mutex_unlock(&a->a_imap_lock);
	if (error == 0)
		vibefs_alloc_free(a, old, 1, VIBEFS_ALLOC_META);
	else if (!stuck)
		vibefs_alloc_free(a, addr, 1, VIBEFS_ALLOC_META);
	return error;
}

/* Copy i of the node at depth d on the path p goes to addr, or it is freed. */
static int
node_copy_move(struct vibefs_alloc *a, const struct vibefs_imap_path *p,
    unsigned d, int i, vibefs_baddr_t addr)
{
	struct vibefs_sysfile_block *sf = (struct vibefs_sysfile_block *)
	    (void *)a->a_mapbuf;
	vibefs_baddr_t pair[2], old = 0;
	int error, stuck = 0;

	vibefs_mutex_lock(&a->a_imap_lock);
	error = index_get(a, p, d, pair);
	if (error == 0)
		error = node_get(a, pair, p->level - d, sf);
	if (error == 0)
		error = index_block_write(a, sf, addr);
	if (error == 0) {
		old = pair[i];
		pair[i] = addr;
		error = index_set(a, p, d, pair, &stuck);
	}
	vibefs_mutex_unlock(&a->a_imap_lock);
	if (error == 0)
		vibefs_alloc_free(a, old, 1, VIBEFS_ALLOC_META);
	else if (!stuck)
		vibefs_alloc_free(a, addr, 1, VIBEFS_ALLOC_META);
	return error;
}

int
vibefs_alloc_map_move(struct vibefs_alloc *a, uint32_t r,
    const uint8_t *avoid, uint32_t *cursor)
{
	struct vibefs_imap_path p;
	vibefs_baddr_t loc[2], pair[2], addr;
	uint32_t k = *cursor;
	unsigned d;
	int i, error;

	error = map_block_at(a, k, &p, loc);
	if (error != 0)
		return error;
	/* The nodes first: the map block's entry is written in them. */
	for (d = 0; d < p.level; d++) {
		if (!index_first_use(&p, d))
			continue;
		for (i = 0; i < 2; i++) {
			vibefs_mutex_lock(&a->a_imap_lock);
			error = index_get(a, &p, d, pair);
			vibefs_mutex_unlock(&a->a_imap_lock);
			if (error != 0)
				return error;
			if (vibefs_baddr_region(pair[i]) != r)
				continue;
			error = move_target(a, r, avoid, pair[1 - i], &addr);
			if (error != 0)
				return error;
			error = node_copy_move(a, &p, d, i, addr);
			if (error != 0)
				return error;
		}
	}
	for (i = 0; i < 2; i++) {
		if (vibefs_baddr_region(loc[i]) != r)
			continue;
		error = move_target(a, r, avoid, loc[1 - i], &addr);
		if (error != 0)
			return error;
		error = map_copy_move(a, k, &p, i, addr);
		if (error != 0)
			return error;
		/* Where the other copy has to stay away from. */
		loc[i] = addr;
	}
	*cursor = k + 1;
	return 0;
}

/*
 * A new chunk of free inodes near goal; the region lock held. EAGAIN:
 * the map needs another block first (map_grow, without the lock).
 */
static int
chunk_new(struct vibefs_alloc *a, struct areg *g, uint32_t r, uint32_t goal)
{
	struct vibefs_fs *fs = a->a_fs;
	struct vibefs_inode *in;
	struct vibefs_ichunk saved;
	uint32_t start, got, b, s;
	uint64_t c;
	int error;

	if (g->r_free < GROUP_NEED)
		return ENOSPC;
	vibefs_mutex_lock(&a->a_imap_lock);
	c = map_entry_free(a);
	if (c == 0) {
		error = fs->fs_imap.im_nblocks < fs->fs_imap_max ? EAGAIN :
		    ENOSPC;
		goto out;
	}
	error = region_alloc(a, g, r, goal, GROUP, GROUP, VIBEFS_ALLOC_META,
	    &start, &got);
	if (error != 0)
		goto out;
	in = (struct vibefs_inode *)(void *)g->r_bb;
	for (b = 0; b < GROUP && error == 0; b++) {
		g->r_bbidx = -1;
		memset(in, 0, VIBEFS_META_SIZE);
		for (s = 0; s < VIBEFS_INODES_PER_BLOCK; s++) {
			vibefs_le32_set(&in[s].i_magic, VIBEFS_MAGIC_INODE);
			vibefs_le64_set(&in[s].i_ino, c *
			    VIBEFS_ICHUNK_INODES + b * VIBEFS_INODES_PER_BLOCK +
			    s);
		}
		error = vibefs_cache_new_inodes(a->a_cache,
		    vibefs_baddr(r, start + b), in);
	}
	g->r_bbidx = -1;
	if (error == 0) {
		saved = *vibefs_imap_chunk(&fs->fs_imap, c);
		vibefs_rwlock_wrlock(&fs->fs_imap_lock);
		error = vibefs_imap_place(&fs->fs_imap, c,
		    vibefs_baddr(r, start));
		vibefs_rwlock_unlock(&fs->fs_imap_lock);
		if (error == 0)
			error = map_commit(a, c, &saved);
	}
	if (error != 0) {
		free_locked(a, g, r, start, GROUP);
		goto out;
	}
	g->r_ifree += VIBEFS_INODE_GROUP;
	g->r_igcursor = (uint32_t)c + 1;
	(void)hdr_write(a, g, r);
out:
	vibefs_mutex_unlock(&a->a_imap_lock);
	return error;
}

/* Is c a chunk of region r with a free inode? a_imap_lock held. */
static int
chunk_usable(struct vibefs_alloc *a, uint32_t r, uint64_t c)
{
	const struct vibefs_ichunk *ch;

	ch = vibefs_imap_chunk(&a->a_fs->fs_imap, c);
	return ch != NULL && ch->ic_addr != 0 && ch->ic_free != 0 &&
	    vibefs_baddr_region(ch->ic_addr) == r;
}

/* An inode in region r, from chunk nc if it can be (0: anywhere). */
static int
inode_in(struct vibefs_alloc *a, uint32_t r, uint64_t nc, uint64_t gen,
    struct vibefs_inode *out)
{
	struct vibefs_fs *fs = a->a_fs;
	struct areg *g = areg_at(a, r);
	struct vibefs_ichunk saved;
	const struct vibefs_ichunk *ch;
	uint32_t goal = 0;
	uint64_t c, n;
	vibefs_ino_t ino;
	int error, ok = 0;

	vibefs_mutex_lock(&g->r_lock);
	error = region_load(a, g, r);
	if (error != 0)
		goto out;
	if (!g->r_active) {
		error = ENOSPC;
		goto out;
	}
	if (g->r_ifree == 0) {
		/* Near the chunk asked for, or the last one used here. */
		vibefs_mutex_lock(&a->a_imap_lock);
		c = nc != 0 ? nc : g->r_igcursor != 0 ? g->r_igcursor - 1 : 0;
		ch = vibefs_imap_chunk(&fs->fs_imap, c);
		if (c != 0 && ch != NULL && ch->ic_addr != 0 &&
		    vibefs_baddr_region(ch->ic_addr) == r)
			goal = vibefs_baddr_block(ch->ic_addr);
		vibefs_mutex_unlock(&a->a_imap_lock);
		error = chunk_new(a, g, r, goal);
		if (error != 0)
			goto out;
	}
	vibefs_mutex_lock(&a->a_imap_lock);
	c = nc;
	if (nc != 0 && chunk_usable(a, r, c))
		ok = 1;
	if (!ok && g->r_igcursor != 0) {
		c = g->r_igcursor - 1;
		ok = chunk_usable(a, r, c);
	}
	if (!ok) {
		n = vibefs_imap_nchunks(&fs->fs_imap);
		for (c = 0; c < n && !chunk_usable(a, r, c); c++)
			;
		ok = c < n;
	}
	if (!ok) {
		vibefs_mutex_unlock(&a->a_imap_lock);
		vibefs_os_log(VIBEFS_LOG_ERR, "region %u: header says %u free "
		    "inodes, the inode map has none", r, g->r_ifree);
		g->r_ifree = 0;
		(void)hdr_write(a, g, r);
		error = ENOSPC;
		goto out;
	}
	saved = *vibefs_imap_chunk(&fs->fs_imap, c);
	vibefs_rwlock_wrlock(&fs->fs_imap_lock);
	error = vibefs_imap_alloc(&fs->fs_imap, c, &ino);
	vibefs_rwlock_unlock(&fs->fs_imap_lock);
	if (error == 0)
		error = map_commit(a, c, &saved);
	if (error == 0)
		g->r_igcursor = vibefs_imap_chunk(&fs->fs_imap, c)->ic_free !=
		    0 ? (uint32_t)c + 1 : 0;
	vibefs_mutex_unlock(&a->a_imap_lock);
	if (error != 0)
		goto out;
	g->r_ifree--;
	memset(out, 0, sizeof(*out));
	if (vibefs_cache_read_inode(a->a_cache, ino, g->r_ino) == 0)
		out->i_version = g->r_ino->i_version;
	vibefs_le32_set(&out->i_magic, VIBEFS_MAGIC_INODE);
	vibefs_le64_set(&out->i_ino, ino);
	vibefs_le64_set(&out->i_gen, gen);
	(void)hdr_write(a, g, r);
out:
	vibefs_mutex_unlock(&g->r_lock);
	return error;
}

int
vibefs_alloc_inode(struct vibefs_alloc *a, vibefs_ino_t near,
    struct vibefs_inode *ino)
{
	uint8_t *tried = NULL;
	uint32_t nreg = areg_count(a);
	size_t tsize = (nreg + 7) / 8;
	uint32_t r, nr = NONE;
	vibefs_baddr_t na;
	int error = ENOSPC, hard = 0, grown;
	uint64_t gen;

	/*
	 * Before any region lock: reserving a batch writes the labels, and
	 * who holds their lock may be waiting for a region.
	 */
	error = next_gen(a, &gen);
	if (error != 0)
		return error;
	error = ENOSPC;

	if (near != 0 && vibefs_fs_ino_addr(a->a_fs, near, &na) == 0 &&
	    vibefs_baddr_region(na) < nreg)
		nr = vibefs_baddr_region(na);
	r = nr != NONE && in_region(a, nr) ? nr :
	    best_region(a, GROUP_NEED, 1, NULL, nreg, nr);
	while (r != NONE) {
		for (grown = 0;; grown++) {
			error = inode_in(a, r, r == nr ?
			    near / VIBEFS_ICHUNK_INODES : 0, gen, ino);
			if (error != EAGAIN || grown > 4)
				break;
			error = map_grow(a, r);
			if (error != 0)
				break;
		}
		if (error == 0)
			break;
		if (error != ENOSPC) {
			if (hard == 0)
				hard = error;
			error = ENOSPC;
		}
		if (tried == NULL) {
			tried = vibefs_os_alloc(tsize);
			if (tried == NULL)
				return ENOMEM;
			memset(tried, 0, tsize);
		}
		tried[r / 8] |= (uint8_t)(1u << (r % 8));
		r = best_region(a, GROUP_NEED, 1, tried, nreg, nr);
	}
	if (tried != NULL)
		vibefs_os_free(tried, tsize);
	if (r == NONE)
		error = ENOSPC;
	return error == ENOSPC && hard != 0 ? hard : error;
}

/* Writes inode ino as a free inode, keeping its version and generation. */
static int
inode_blank(struct vibefs_alloc *a, struct areg *g, vibefs_ino_t ino)
{
	uint64_t version = 0, gen = 0;

	if (vibefs_cache_read_inode(a->a_cache, ino, g->r_ino) == 0) {
		version = vibefs_le64_get(&g->r_ino->i_version);
		gen = vibefs_le64_get(&g->r_ino->i_gen);
	}
	memset(g->r_ino, 0, sizeof(*g->r_ino));
	vibefs_le32_set(&g->r_ino->i_magic, VIBEFS_MAGIC_INODE);
	vibefs_le64_set(&g->r_ino->i_ino, ino);
	vibefs_le64_set(&g->r_ino->i_version, version);
	vibefs_le64_set(&g->r_ino->i_gen, gen);
	return vibefs_cache_write_inode(a->a_cache, ino, g->r_ino);
}

/*
 * Gives back an inode. With written set the inode block is rewritten as a
 * free inode (keeping its version and generation); without it the block
 * is left alone, for an inode that was allocated but never written, so
 * that giving it back needs no I/O on the block.
 */
static int
inode_free(struct vibefs_alloc *a, vibefs_ino_t ino, int written)
{
	struct vibefs_fs *fs = a->a_fs;
	uint64_t c = ino / VIBEFS_ICHUNK_INODES;
	struct vibefs_ichunk saved, *ch;
	struct areg *g;
	vibefs_baddr_t addr;
	uint32_t r, start = 0;
	int error, empty = 0, whole = 0;

	error = vibefs_fs_ino_addr(fs, ino, &addr);
	if (error != 0)
		return error == ENOENT ? EINVAL : error;
	r = vibefs_baddr_region(addr);
	if (!may_free(a, r))
		return EINVAL;
	g = areg_at(a, r);
	vibefs_mutex_lock(&g->r_lock);
	error = region_load(a, g, r);
	if (error != 0)
		goto out;
	vibefs_mutex_lock(&a->a_imap_lock);
	ch = vibefs_imap_chunk(&fs->fs_imap, c);
	if (!vibefs_imap_used(&fs->fs_imap, ino) || ch == NULL ||
	    vibefs_baddr_region(ch->ic_addr) != r) {
		error = EINVAL;
		goto unlock;
	}
	saved = *ch;
	start = vibefs_baddr_block(ch->ic_addr);
	/* The last inode in use of its chunk: the chunk goes. */
	whole = c != 0 && vibefs_popcount64(ch->ic_free) ==
	    VIBEFS_ICHUNK_INODES - 1;
	vibefs_rwlock_wrlock(&fs->fs_imap_lock);
	error = vibefs_imap_free(&fs->fs_imap, ino, &empty);
	if (error == 0 && whole)
		error = vibefs_imap_drop(&fs->fs_imap, c);
	vibefs_rwlock_unlock(&fs->fs_imap_lock);
	if (error == 0)
		error = map_commit(a, c, &saved);
	if (error != 0)
		goto unlock;
	/*
	 * The inode after the map, both under a_imap_lock: if it cannot be
	 * written the map is put back, and the inode stays in use.
	 */
	if (!whole && written) {
		error = inode_blank(a, g, ino);
		if (error != 0) {
			vibefs_rwlock_wrlock(&fs->fs_imap_lock);
			*ch = saved;
			vibefs_rwlock_unlock(&fs->fs_imap_lock);
			(void)map_write(a,
			    (uint32_t)(c / VIBEFS_IMAP_PER_BLOCK));
			goto unlock;
		}
	}
	if (whole) {
		g->r_ifree -= VIBEFS_INODE_GROUP - 1;
		if (g->r_igcursor == c + 1)
			g->r_igcursor = 0;
		if (c < a->a_chunk_hint)
			a->a_chunk_hint = c;
	} else {
		g->r_ifree++;
		g->r_igcursor = (uint32_t)c + 1;
	}
unlock:
	vibefs_mutex_unlock(&a->a_imap_lock);
	if (error != 0)
		goto out;
	(void)hdr_write(a, g, r);
	/* The map no longer names the blocks: freed when that is on disk. */
	if (whole)
		free_locked(a, g, r, start, GROUP);
out:
	vibefs_mutex_unlock(&g->r_lock);
	return error;
}

int
vibefs_alloc_free_inode(struct vibefs_alloc *a, vibefs_ino_t ino)
{
	return inode_free(a, ino, 1);
}

int
vibefs_alloc_abandon_inode(struct vibefs_alloc *a, vibefs_ino_t ino)
{
	return inode_free(a, ino, 0);
}

/*
 * Free summary.
 */

/* Free summary block i, in a_sumbuf, is what the checker wants. */
/* Counters read from the disk say no more than the region can have. */
static void
counters_bound(struct areg *g)
{
	if (g->r_free > g->r_size)
		g->r_free = g->r_size;
	if (g->r_largest > g->r_free)
		g->r_largest = g->r_free;
	if (g->r_ifree / 8 > g->r_size)
		g->r_ifree = 0;
}

static int
sumblock_ok(const struct vibefs_alloc *a, uint32_t i)
{
	const struct vibefs_sysfile_block *sf =
	    (const struct vibefs_sysfile_block *)(const void *)a->a_sumbuf;
	const struct vibefs_hdr_sysfile *hs =
	    (const struct vibefs_hdr_sysfile *)sf->sf_hdr.h_specific;

	return vibefs_le64_get(&sf->sf_hdr.h_owner) == a->a_fsum_ino &&
	    vibefs_le16_get(&sf->sf_hdr.h_type) == VIBEFS_T_FREE_SUMMARY &&
	    vibefs_le16_get(&sf->sf_hdr.h_level) == 0 &&
	    vibefs_le32_get(&hs->hs_first) == i * VIBEFS_FSUM_PER_BLOCK &&
	    vibefs_le16_get(&hs->hs_entsize) ==
	    sizeof(struct vibefs_fsum_entry) &&
	    vibefs_le16_get(&hs->hs_perblock) == VIBEFS_FSUM_PER_BLOCK &&
	    vibefs_le32_get(&hs->hs_reserved) == 0;
}

static int	from_header(struct vibefs_alloc *, struct areg *, uint32_t);

/* Where vibefs_alloc_flush_step is: a region, or a summary block. */
#define FLUSH_SUM	((uint64_t)1 << 32)

int
vibefs_alloc_flush_step(struct vibefs_alloc *a, uint64_t *posp, int *morep)
{
	struct vibefs_sysfile_block *sf;
	struct vibefs_hdr_sysfile *hs;
	struct vibefs_fsum_entry *e;
	struct sument *v = a->a_sument;
	struct areg *g;
	uint32_t i, j, rr, n;
	int error, first = 0, any, wrote = 0;

	vibefs_mutex_lock(&a->a_sum_lock);
	/* Region headers the cache did not take before, or with a new hint. */
	for (; *posp < a->a_nreg && wrote < VIBEFS_ALLOC_FLUSH_MAX; ++*posp) {
		rr = (uint32_t)*posp;
		g = areg_at(a, rr);
		vibefs_mutex_lock(&g->r_lock);
		error = 0;
		if (g->r_hdrdirty || (g->r_hdrlazy && g->r_loaded &&
		    !g->r_bad)) {
			error = hdr_write(a, g, rr);
			wrote++;
		}
		/* Counters not read at mount: from the header now. */
		if (error == 0 && g->r_active && !g->r_bad && !g->r_valid)
			error = from_header(a, g, rr);
		vibefs_mutex_unlock(&g->r_lock);
		if (error != 0 && first == 0)
			first = error;
	}
	if (*posp < a->a_nreg) {
		*morep = 1;
		goto out;
	}
	if (*posp < FLUSH_SUM)
		*posp = FLUSH_SUM;
	sf = (struct vibefs_sysfile_block *)(void *)a->a_sumbuf;
	hs = (struct vibefs_hdr_sysfile *)sf->sf_hdr.h_specific;
	for (i = (uint32_t)(*posp - FLUSH_SUM); i < a->a_nfsum &&
	    wrote < VIBEFS_ALLOC_FLUSH_MAX; i++) {
		if (i * VIBEFS_FSUM_PER_BLOCK >= a->a_nreg)
			continue;
		n = a->a_nreg - i * VIBEFS_FSUM_PER_BLOCK;
		if (n > VIBEFS_FSUM_PER_BLOCK)
			n = VIBEFS_FSUM_PER_BLOCK;
		any = 0;
		for (j = 0; j < n; j++) {
			g = areg_at(a, i * VIBEFS_FSUM_PER_BLOCK + j);
			vibefs_mutex_lock(&g->r_lock);
			v[j].dirty = g->r_sumdirty;
			v[j].valid = g->r_valid && g->r_active &&
			    !g->r_bad && g->r_extto == 0;
			v[j].free = g->r_free;
			v[j].ifree = g->r_ifree;
			v[j].largest = g->r_largest;
			g->r_sumdirty = 0;
			vibefs_mutex_unlock(&g->r_lock);
			any |= v[j].dirty;
		}
		if (!any)
			continue;
		wrote++;
		error = vibefs_cache_read(a->a_cache, a->a_fsum[i],
		    VIBEFS_MAGIC_SYSFILE, a->a_sumbuf);
		if (error == EBADMSG || (error == 0 && !sumblock_ok(a, i))) {
			/* Damaged: made again, whole, from memory. */
			vibefs_os_log(VIBEFS_LOG_WARN, "free summary block %u "
			    "rewritten", i);
			memset(a->a_sumbuf, 0, VIBEFS_META_SIZE);
			vibefs_hdr_init(&sf->sf_hdr, VIBEFS_MAGIC_SYSFILE,
			    a->a_fsum[i], 1, &a->a_fs->fs_meta, a->a_fsum_ino,
			    VIBEFS_T_FREE_SUMMARY, 0);
			vibefs_le32_set(&hs->hs_first, i * VIBEFS_FSUM_PER_BLOCK);
			vibefs_le16_set(&hs->hs_entsize,
			    sizeof(struct vibefs_fsum_entry));
			vibefs_le16_set(&hs->hs_perblock, VIBEFS_FSUM_PER_BLOCK);
			for (j = 0; j < n; j++)
				v[j].dirty = 1;
			error = 0;
		}
		if (error == 0) {
			for (j = 0; j < n; j++) {
				if (!v[j].dirty)
					continue;
				e = &sf->sf_u.fsum[j];
				memset(e, 0, sizeof(*e));
				if (!v[j].valid)
					continue;
				vibefs_le32_set(&e->fs_free_blocks, v[j].free);
				vibefs_le32_set(&e->fs_free_inodes, v[j].ifree);
				vibefs_le32_set(&e->fs_largest_free,
				    v[j].largest);
				vibefs_le32_set(&e->fs_flags, VIBEFS_FSUM_VALID);
			}
			error = vibefs_cache_write(a->a_cache, a->a_fsum[i],
			    a->a_sumbuf);
		}
		if (error == 0)
			continue;
		if (first == 0)
			first = error;
		for (j = 0; j < n; j++) {
			if (!v[j].dirty)
				continue;
			rr = i * VIBEFS_FSUM_PER_BLOCK + j;
			g = areg_at(a, rr);
			vibefs_mutex_lock(&g->r_lock);
			g->r_sumdirty = 1;
			vibefs_mutex_unlock(&g->r_lock);
		}
	}
	*posp = FLUSH_SUM + i;
	*morep = i < a->a_nfsum;
out:
	vibefs_mutex_unlock(&a->a_sum_lock);
	return first;
}

int
vibefs_alloc_flush(struct vibefs_alloc *a)
{
	uint64_t pos = 0;
	int error = 0, e, more = 1;

	while (more) {
		e = vibefs_alloc_flush_step(a, &pos, &more);
		if (error == 0)
			error = e;
	}
	return error;
}

/*
 * Counters of a region from its header, in a_sumbuf. A damaged header
 * makes the region bad; another error (no memory, I/O) leaves it not
 * valid, to be read on its first use or at the next flush.
 */
static int
from_header(struct vibefs_alloc *a, struct areg *g, uint32_t r)
{
	const struct vibefs_region_hdr *rh;
	uint8_t *buf = a->a_sumbuf;
	int error;

	error = vibefs_cache_read(a->a_cache, vibefs_baddr(r, 0),
	    VIBEFS_MAGIC_REGION, buf);
	rh = (const struct vibefs_region_hdr *)(const void *)buf;
	if (error == 0 && vibefs_le32_get(&rh->rh_region) == r &&
	    vibefs_le32_get(&rh->rh_size) < g->r_size) {
		/* An extension to finish: at mount, or once it is loaded. */
		g->r_extpend = 1;
		g->r_valid = 0;
		g->r_sumdirty = 1;
		return 0;
	}
	if (error == 0 && (vibefs_le32_get(&rh->rh_region) != r ||
	    vibefs_le32_get(&rh->rh_size) != g->r_size))
		error = EBADMSG;
	if (error != 0) {
		if (error == EBADMSG || error == EINVAL)
			region_bad(a, g, r, "header cannot be read", error);
		else
			vibefs_os_log(VIBEFS_LOG_WARN, "region %u: header "
			    "cannot be read now (errno %d)", r, error);
		g->r_valid = 0;
	} else {
		g->r_free = vibefs_le32_get(&rh->rh_free_blocks);
		g->r_ifree = vibefs_le32_get(&rh->rh_free_inodes);
		g->r_largest = vibefs_le32_get(&rh->rh_largest_free);
		counters_bound(g);
		g->r_valid = 1;
	}
	g->r_sumdirty = 1;
	return g->r_bad ? 0 : error;
}

/* Summary entries from the disk; those not valid come from headers. */
static int
summary_load(struct vibefs_alloc *a, int recount)
{
	const struct vibefs_sysfile_block *sf;
	const struct vibefs_fsum_entry *e;
	struct vibefs_inode *ino;
	struct areg *g;
	uint32_t i, j, r, n;
	int error, chk, blockok;

	ino = vibefs_os_alloc(sizeof(*ino));
	if (ino == NULL)
		return ENOMEM;
	error = vibefs_fs_read_inode(a->a_fs, a->a_fsum_ino, ino, &chk);
	if (error == 0 && chk != VIBEFS_CHK_OK)
		error = EBADMSG;
	if (error == 0) {
		/*
		 * The summary does not grow with the file system: regions
		 * past it are read from their headers.
		 */
		uint64_t blocks = vibefs_le64_get(&ino->i_size) /
		    VIBEFS_META_SIZE;

		if (blocks == 0 || blocks > VIBEFS_NREGIONS_MAX /
		    VIBEFS_FSUM_PER_BLOCK + 32)
			error = EBADMSG;
		else {
			a->a_fsum = vibefs_os_alloc((size_t)blocks *
			    sizeof(*a->a_fsum));
			if (a->a_fsum == NULL)
				error = ENOMEM;
			else
				a->a_nfsum = (uint32_t)blocks;
		}
	}
	for (i = 0; i < a->a_nfsum && error == 0; i++)
		error = vibefs_fs_bmap(a->a_fs, ino, i, &a->a_fsum[i], NULL);
	vibefs_os_free(ino, sizeof(*ino));
	if (error != 0)
		return error == ENOENT ? EBADMSG : error;

	sf = (const struct vibefs_sysfile_block *)(const void *)a->a_sumbuf;
	for (i = 0; i < a->a_nfsum &&
	    i * VIBEFS_FSUM_PER_BLOCK < a->a_nreg; i++) {
		n = a->a_nreg - i * VIBEFS_FSUM_PER_BLOCK;
		if (n > VIBEFS_FSUM_PER_BLOCK)
			n = VIBEFS_FSUM_PER_BLOCK;
		blockok = !recount && vibefs_cache_read(a->a_cache,
		    a->a_fsum[i], VIBEFS_MAGIC_SYSFILE, a->a_sumbuf) == 0 &&
		    sumblock_ok(a, i);
		for (j = 0; j < n; j++) {
			r = i * VIBEFS_FSUM_PER_BLOCK + j;
			g = areg_at(a, r);
			if (!g->r_active)
				continue;
			e = &sf->sf_u.fsum[j];
			if (blockok && (vibefs_le32_get(&e->fs_flags) &
			    VIBEFS_FSUM_VALID)) {
				g->r_free = vibefs_le32_get(&e->fs_free_blocks);
				g->r_ifree = vibefs_le32_get(&e->fs_free_inodes);
				g->r_largest = vibefs_le32_get(
				    &e->fs_largest_free);
				g->r_valid = 1;
			}
		}
		/* Headers last: they reuse a_sumbuf. */
		for (j = 0; j < n; j++) {
			r = i * VIBEFS_FSUM_PER_BLOCK + j;
			g = areg_at(a, r);
			if (g->r_active && !g->r_valid)
				(void)from_header(a, g, r);
		}
	}
	for (r = a->a_nfsum * VIBEFS_FSUM_PER_BLOCK; r < a->a_nreg; r++) {
		g = areg_at(a, r);
		if (g->r_active && !g->r_valid)
			(void)from_header(a, g, r);
	}
	return 0;
}

/* Where the blocks of the index of the inode map are. */
static int
imap_index_load(struct vibefs_alloc *a)
{
	struct vibefs_inode *ino;
	uint32_t i;
	int error, chk;

	ino = vibefs_os_alloc(sizeof(*ino));
	if (ino == NULL)
		return ENOMEM;
	error = vibefs_fs_read_inode(a->a_fs, VIBEFS_SINO_IMAP, ino, &chk);
	if (error == 0 && chk != VIBEFS_CHK_OK)
		error = EBADMSG;
	for (i = 0; i < a->a_nidx && error == 0; i++)
		error = vibefs_fs_bmap(a->a_fs, ino, i, &a->a_imap_idx[i],
		    NULL);
	vibefs_os_free(ino, sizeof(*ino));
	return error == ENOENT ? EBADMSG : error;
}

/* A region that exists in the region map of the file system, not loaded yet. */

static void	areg_free(struct vibefs_alloc *, struct areg *);

#define OWED_WORDS(a)	((a)->a_nbm / 64 + 1)

static struct areg *
areg_new(struct vibefs_alloc *a, uint32_t r)
{
	struct areg *g;
	uint8_t state = 0;
	uint32_t size = 0;

	g = vibefs_os_alloc(sizeof(*g));
	if (g == NULL)
		return NULL;
	memset(g, 0, sizeof(*g));
	vibefs_mutex_init(&g->r_lock);
	(void)vibefs_fs_region_info(a->a_fs, r, &state, &size);
	g->r_size = size;
	g->r_active = size != 0 && state == VIBEFS_REGION_ACTIVE;
	g->r_gone = state == VIBEFS_REGION_RETIRED;
	g->r_bbidx = -1;
	g->r_owed = vibefs_os_alloc(OWED_WORDS(a) * sizeof(*g->r_owed));
	if (g->r_owed == NULL) {
		areg_free(a, g);
		return NULL;
	}
	memset(g->r_owed, 0, OWED_WORDS(a) * sizeof(*g->r_owed));
	return g;
}

static void
areg_free(struct vibefs_alloc *a, struct areg *g)
{
	if (g->r_bmfree != NULL)
		vibefs_os_free(g->r_bmfree, a->a_nbm * sizeof(uint32_t));
	if (g->r_bb != NULL)
		vibefs_os_free(g->r_bb, VIBEFS_META_SIZE);
	if (g->r_held != NULL)
		vibefs_os_free(g->r_held, g->r_heldsz / 64 * sizeof(uint64_t));
	if (g->r_owed != NULL)
		vibefs_os_free(g->r_owed, OWED_WORDS(a) * sizeof(*g->r_owed));
	if (g->r_hb != NULL)
		vibefs_os_free(g->r_hb, VIBEFS_META_SIZE);
	if (g->r_ino != NULL)
		vibefs_os_free(g->r_ino, sizeof(*g->r_ino));
	vibefs_mutex_destroy(&g->r_lock);
	vibefs_os_free(g, sizeof(*g));
}

int
vibefs_alloc_create(struct vibefs_fs *fs, struct vibefs_cache *c,
    const struct vibefs_alloc_params *p, struct vibefs_alloc **ap)
{
	struct vibefs_alloc *a;
	uint32_t r, n;
	int error;

	*ap = NULL;
	a = vibefs_os_alloc(sizeof(*a));
	if (a == NULL)
		return ENOMEM;
	memset(a, 0, sizeof(*a));
	a->a_fs = fs;
	a->a_cache = c;
	n = fs->fs_nregions;
	a->a_nbm = vibefs_bitmap_blocks(fs->fs_full);
	a->a_dpb = fs->fs_dpb;
	a->a_fsum_ino = vibefs_le64_get(&fs->fs_sb.sb_free_summary);
	a->a_gen_batch = p->ap_gen_batch != 0 ? p->ap_gen_batch :
	    VIBEFS_ALLOC_GEN_BATCH;
	a->a_gen_next = a->a_gen_limit =
	    vibefs_le64_get(&fs->fs_sb.sb_inode_gen);
	a->a_save_gen = p->ap_save_gen;
	a->a_arg = p->ap_arg;
	a->a_fresh_epoch = UINT64_MAX;
	a->a_reserve_on = p->ap_reserve;
	vibefs_mutex_init(&a->a_topo_lock);
	vibefs_mutex_init(&a->a_sum_lock);
	vibefs_mutex_init(&a->a_gen_lock);
	vibefs_mutex_init(&a->a_imap_lock);
	a->a_chunk_hint = 1;
	vibefs_mutex_init(&a->a_pend_lock);
	vibefs_cond_init(&a->a_pend_cv);
	a->a_regcap = n;
	a->a_reg = vibefs_os_alloc(n * sizeof(*a->a_reg));
	a->a_sumbuf = vibefs_os_alloc(VIBEFS_META_SIZE);
	a->a_nidx = fs->fs_imap_nroot / VIBEFS_IMAP_IDX_PER_BLOCK;
	a->a_imap_idx = vibefs_os_alloc(a->a_nidx *
	    sizeof(*a->a_imap_idx));
	a->a_mapbuf = vibefs_os_alloc(VIBEFS_META_SIZE);
	a->a_sument = vibefs_os_alloc(VIBEFS_FSUM_PER_BLOCK *
	    sizeof(*a->a_sument));
	if (a->a_imap_idx == NULL || a->a_mapbuf == NULL ||
	    a->a_reg == NULL || a->a_sumbuf == NULL ||
	    a->a_sument == NULL) {
		vibefs_alloc_destroy(a);
		return ENOMEM;
	}
	/* a_nreg counts the regions that exist, for destroy. */
	for (r = 0; r < n; r++) {
		a->a_reg[r] = areg_new(a, r);
		if (a->a_reg[r] == NULL) {
			vibefs_alloc_destroy(a);
			return ENOMEM;
		}
		a->a_nreg = r + 1;
	}
	error = imap_index_load(a);
	if (error == 0)
		error = summary_load(a, p->ap_recount);
	if (error != 0) {
		vibefs_alloc_destroy(a);
		return error;
	}
	/*
	 * An extension that a stop interrupted (the map says a region is
	 * bigger than its header; summary_load saw it): finished now, not at
	 * the first use of the region, each one a transaction (it may change
	 * the whole bitmap of the region).
	 */
	{
		uint32_t xr;

		for (xr = 0; xr < a->a_nreg; xr++) {
			struct areg *g = a->a_reg[xr];

			if (!g->r_extpend)
				continue;
			g->r_extpend = 0;
			vibefs_mutex_lock(&g->r_lock);
			g->r_extok = 1;
			(void)region_load(a, g, xr);
			g->r_extok = 0;
			vibefs_mutex_unlock(&g->r_lock);
			error = vibefs_cache_sync(c);
			if (error != 0) {
				vibefs_alloc_destroy(a);
				return error;
			}
		}
	}
	/* A removal stopped before the map left behind was freed. */
	{
		uint32_t xr;
		int dead = 0;

		for (xr = 0; xr < n; xr++) {
			uint64_t v = vibefs_le64_get(
			    &fs->fs_rmap[xr].rm_progress);

			if (fs->fs_rmap[xr].rm_state != VIBEFS_REGION_ACTIVE ||
			    !vibefs_is_dead_map(v))
				continue;
			error = vibefs_alloc_dead_free(a, xr, v);
			if (error == 0)
				error = vibefs_cache_sync(c);
			if (error != 0) {
				vibefs_os_log(VIBEFS_LOG_WARN, "region %u: the "
				    "blocks of a map that moved cannot be "
				    "freed (errno %d)", xr, error);
				continue;
			}
			vibefs_le64_set(&fs->fs_rmap[xr].rm_progress, 0);
			dead = 1;
		}
		if (dead) {
			error = vibefs_dmap_sync(fs, fs->fs_rmap, n);
			if (error != 0) {
				vibefs_alloc_destroy(a);
				return error;
			}
		}
	}
	reserve_set(a);
	vibefs_cache_set_synced(c, synced, a);
	vibefs_cache_set_prepare(c, prepare, a);
	*ap = a;
	return 0;
}

void
vibefs_alloc_destroy(struct vibefs_alloc *a)
{
	uint32_t r;

	vibefs_cache_set_synced(a->a_cache, NULL, NULL);
	vibefs_cache_set_prepare(a->a_cache, NULL, NULL);
	if (a->a_reg != NULL) {
		for (r = 0; r < a->a_nreg; r++)
			areg_free(a, a->a_reg[r]);
		vibefs_os_free(a->a_reg, a->a_regcap * sizeof(*a->a_reg));
	}
	if (a->a_fsum != NULL)
		vibefs_os_free(a->a_fsum, a->a_nfsum * sizeof(*a->a_fsum));
	if (a->a_imap_idx != NULL)
		vibefs_os_free(a->a_imap_idx, a->a_nidx *
		    sizeof(*a->a_imap_idx));
	if (a->a_mapbuf != NULL)
		vibefs_os_free(a->a_mapbuf, VIBEFS_META_SIZE);
	if (a->a_sumbuf != NULL)
		vibefs_os_free(a->a_sumbuf, VIBEFS_META_SIZE);
	if (a->a_sument != NULL)
		vibefs_os_free(a->a_sument, VIBEFS_FSUM_PER_BLOCK *
		    sizeof(*a->a_sument));
	if (a->a_pend != NULL)
		vibefs_os_free(a->a_pend, a->a_cappend * sizeof(*a->a_pend));
	vibefs_cond_destroy(&a->a_pend_cv);
	vibefs_mutex_destroy(&a->a_pend_lock);
	vibefs_mutex_destroy(&a->a_gen_lock);
	vibefs_mutex_destroy(&a->a_imap_lock);
	vibefs_mutex_destroy(&a->a_sum_lock);
	vibefs_mutex_destroy(&a->a_topo_lock);
	if (a->a_bal != NULL)
		vibefs_os_free(a->a_bal, a->a_bal_nd * sizeof(*a->a_bal));
	vibefs_os_free(a, sizeof(*a));
}

void
vibefs_alloc_region_free(struct vibefs_alloc *a, uint32_t nreg,
    uint64_t *freev)
{
	struct areg *g;
	struct pend *p;
	uint32_t r, n = areg_count(a);
	size_t i;

	for (r = 0; r < nreg; r++) {
		freev[r] = 0;
		if (r >= n)
			continue;
		g = areg_at(a, r);
		vibefs_mutex_lock(&g->r_lock);
		if (g->r_active && !g->r_bad && g->r_valid)
			freev[r] = free_usable(g);
		vibefs_mutex_unlock(&g->r_lock);
	}
	vibefs_mutex_lock(&a->a_pend_lock);
	for (i = 0; i < a->a_npend; i++) {
		p = &a->a_pend[i];
		r = vibefs_baddr_region(p->p_addr);
		if (r < nreg)
			freev[r] += p->p_n;
	}
	vibefs_mutex_unlock(&a->a_pend_lock);
}

void
vibefs_alloc_get_stats(struct vibefs_alloc *a, struct vibefs_alloc_stats *s)
{
	struct areg *g;
	uint32_t r, n = areg_count(a);

	memset(s, 0, sizeof(*s));
	for (r = 0; r < n; r++) {
		g = areg_at(a, r);
		vibefs_mutex_lock(&g->r_lock);
		if (g->r_active && !g->r_bad && g->r_valid) {
			s->as_free_blocks += free_usable(g);
			s->as_free_inodes += g->r_ifree;
		}
		vibefs_mutex_unlock(&g->r_lock);
	}
	vibefs_mutex_lock(&a->a_pend_lock);
	s->as_reserve = a->a_reserve + a->a_resv;
	s->as_resv = a->a_resv;
	s->as_pending = a->a_pending;
	s->as_released = a->a_released;
	s->as_lost = a->a_lost;
	s->as_damaged = a->a_damaged;
	vibefs_mutex_unlock(&a->a_pend_lock);
	vibefs_mutex_lock(&a->a_gen_lock);
	s->as_gen_next = a->a_gen_next;
	vibefs_mutex_unlock(&a->a_gen_lock);
}

/*
 * Growing a mounted file system.
 */

unsigned
vibefs_alloc_region_cost(const struct vibefs_alloc *a)
{
	return a->a_nbm + 1;
}

int
vibefs_alloc_grow(struct vibefs_alloc *a)
{
	struct areg **tab = NULL, *g, **otab;
	uint32_t n = vibefs_fs_nregions(a->a_fs), old, r, ocap;
	int error = 0;

	vibefs_mutex_lock(&a->a_sum_lock);
	old = a->a_nreg;
	if (n < old) {
		error = EINVAL;
		goto out;
	}
	if (n == old)
		goto out;
	tab = vibefs_os_alloc(n * sizeof(*tab));
	if (tab == NULL) {
		error = ENOMEM;
		goto out;
	}
	memcpy(tab, a->a_reg, old * sizeof(*tab));
	for (r = old; r < n; r++) {
		tab[r] = areg_new(a, r);
		if (tab[r] == NULL) {
			while (r > old)
				areg_free(a, tab[--r]);
			error = ENOMEM;
			goto out;
		}
	}
	vibefs_mutex_lock(&a->a_topo_lock);
	otab = a->a_reg;
	ocap = a->a_regcap;
	a->a_reg = tab;
	a->a_regcap = n;
	a->a_nreg = n;
	vibefs_mutex_unlock(&a->a_topo_lock);
	vibefs_os_free(otab, ocap * sizeof(*otab));
	tab = NULL;
	/* Counters of the new regions, from their headers. */
	for (r = old; r < n; r++) {
		g = areg_at(a, r);
		vibefs_mutex_lock(&g->r_lock);
		(void)from_header(a, g, r);
		vibefs_mutex_unlock(&g->r_lock);
	}
	reserve_set(a);
out:
	vibefs_mutex_unlock(&a->a_sum_lock);
	if (tab != NULL)
		vibefs_os_free(tab, n * sizeof(*tab));
	/* Numbers of regions that had gone and are in use again. */
	for (r = 0; r < old && error == 0; r++) {
		uint8_t state = 0;
		uint32_t size = 0;

		g = areg_at(a, r);
		if (!g->r_gone)
			continue;
		(void)vibefs_fs_region_info(a->a_fs, r, &state, &size);
		if (state == VIBEFS_REGION_ACTIVE)
			vibefs_alloc_region_renew(a, r, state);
	}
	bal_took(a, UINT64_MAX);
	return error;
}

/*
 * A region gets bigger (its disk grew): the map of regions of the file
 * system already says newsize. The tail bits go free, the header takes the
 * size and the counters grow. EINVAL if it is not growing; ENOSPC if the
 * region cannot be used. Part of a grow; the caller is in a transaction with
 * room for vibefs_alloc_region_cost blocks.
 */
int
vibefs_alloc_region_extend(struct vibefs_alloc *a, uint32_t r,
    uint32_t newsize)
{
	struct areg *g;
	uint32_t old, delta;
	int error;

	vibefs_mutex_lock(&a->a_sum_lock);
	g = areg_at(a, r);
	if (g == NULL) {
		error = EINVAL;
		goto out;
	}
	vibefs_mutex_lock(&g->r_lock);
	g->r_extok = 1;
	error = region_load(a, g, r);
	g->r_extok = 0;
	if (error != 0 || g->r_size >= newsize) {
		/* Loaded with the new size already: the finish did it. */
		if (error == 0 && g->r_size != newsize)
			error = EINVAL;
		else
			ext_set(a, g, error != 0 && !g->r_bad ? newsize : 0);
		vibefs_mutex_unlock(&g->r_lock);
		goto out;
	}
	old = g->r_size;
	delta = newsize - old;
	g->r_size = newsize;
	error = region_extend_finish(a, g, r, old);
	/* What failed is tried again by vibefs_alloc_extend_finish. */
	ext_set(a, g, error != 0 ? newsize : 0);
	if (error != 0)
		g->r_size = old;
	else {
		g->r_free += delta;
		if (g->r_largest < delta)
			g->r_largest = delta;
		g->r_sumdirty = 1;
	}
	vibefs_mutex_unlock(&g->r_lock);
	if (error == 0)
		reserve_set(a);
out:
	vibefs_mutex_unlock(&a->a_sum_lock);
	bal_took(a, UINT64_MAX);
	return error;
}

int
vibefs_alloc_extend_next(struct vibefs_alloc *a, uint32_t *rp)
{
	struct areg *g;
	uint32_t n;
	unsigned some;
	int found = 0;

	vibefs_mutex_lock(&a->a_pend_lock);
	some = a->a_nextto;
	vibefs_mutex_unlock(&a->a_pend_lock);
	if (some == 0)
		return 0;
	for (n = areg_count(a); *rp < n; ++*rp) {
		g = areg_at(a, *rp);
		vibefs_mutex_lock(&g->r_lock);
		found = g->r_extto != 0 && g->r_active && !g->r_bad;
		vibefs_mutex_unlock(&g->r_lock);
		if (found)
			break;
	}
	return found;
}

int
vibefs_alloc_extend_finish(struct vibefs_alloc *a, uint32_t r)
{
	struct areg *g = areg_at(a, r);
	uint32_t to, size;
	int error;

	vibefs_mutex_lock(&g->r_lock);
	to = g->r_active && !g->r_bad ? g->r_extto : 0;
	size = g->r_size;
	vibefs_mutex_unlock(&g->r_lock);
	if (to == 0)
		return 0;
	error = vibefs_alloc_region_extend(a, r, to);
	vibefs_os_log(VIBEFS_LOG_WARN, "region %u: extension from %u to %u "
	    "blocks %s (errno %d)", r, size, to, error == 0 ? "finished" :
	    "not finished yet", error);
	return error;
}

/*
 * Removing a disk (vibefs_ctl.h): a region that is being emptied of its
 * place takes no new blocks, one that is retired is gone for good.
 */
int
vibefs_alloc_region_state(struct vibefs_alloc *a, uint32_t r, int state)
{
	struct areg *g = areg_at(a, r);

	if (g == NULL)
		return ENOENT;
	vibefs_mutex_lock(&a->a_sum_lock);
	vibefs_mutex_lock(&g->r_lock);
	/* Loaded before it closes: the frees that come later need it. */
	if (state != VIBEFS_REGION_ACTIVE && state != VIBEFS_REGION_RETIRED &&
	    g->r_active && !g->r_loaded)
		(void)region_load(a, g, r);
	g->r_active = state == VIBEFS_REGION_ACTIVE && g->r_size != 0 &&
	    !g->r_bad;
	g->r_draining = state == VIBEFS_REGION_DRAINING && g->r_size != 0 &&
	    !g->r_bad;
	if (state == VIBEFS_REGION_RETIRED) {
		g->r_gone = 1;
		g->r_valid = 0;
		g->r_hdrdirty = 0;
		g->r_free = g->r_ifree = g->r_largest = 0;
	}
	g->r_kept = 0;
	g->r_sumdirty = 1;
	vibefs_mutex_unlock(&g->r_lock);
	reserve_set(a);
	vibefs_mutex_unlock(&a->a_sum_lock);
	bal_took(a, UINT64_MAX);
	return 0;
}

/*
 * Frees what of the blocks of a region map that moved away is still marked
 * used in region r (progress: vibefs_dead_map); the region takes nothing
 * new meanwhile. Again after a stop it does what is left.
 */
int
vibefs_alloc_dead_free(struct vibefs_alloc *a, uint32_t r, uint64_t progress)
{
	struct areg *g = areg_at(a, r);
	uint32_t n = vibefs_dead_map_blocks(progress), k, b, lo;
	int error;

	if (g == NULL)
		return EINVAL;
	vibefs_mutex_lock(&a->a_sum_lock);
	vibefs_mutex_lock(&g->r_lock);
	error = region_load(a, g, r);
	for (k = 0; k < 2 && error == 0; k++) {
		lo = k == 0 ? 1 + a->a_nbm : vibefs_dead_map_off(progress);
		if (lo < 1 + a->a_nbm || n > g->r_size ||
		    lo > g->r_size - n) {
			error = EBADMSG;
			break;
		}
		for (b = lo; b < lo + n && error == 0; b++) {
			error = bm_load(a, g, r, b / VIBEFS_BITMAP_BITS);
			if (error == 0 && bm_bit(bm_bits(g->r_bb),
			    b % VIBEFS_BITMAP_BITS))
				error = release_locked(a, g, r, b, 1);
		}
	}
	g->r_sumdirty = 1;
	vibefs_mutex_unlock(&g->r_lock);
	vibefs_mutex_unlock(&a->a_sum_lock);
	return error;
}

/*
 * The header and the bitmap of region r were written anew, empty, outside
 * the cache: what was kept of it is forgotten and read again.
 */
void
vibefs_alloc_region_renew(struct vibefs_alloc *a, uint32_t r, uint8_t state)
{
	struct areg *g = areg_at(a, r);
	uint8_t was = 0;
	uint32_t size = 0, i;

	if (g == NULL)
		return;
	vibefs_mutex_lock(&a->a_sum_lock);
	vibefs_mutex_lock(&g->r_lock);
	for (i = 0; i <= a->a_nbm; i++)
		vibefs_cache_forget(a->a_cache, vibefs_baddr(r, i));
	(void)vibefs_fs_region_info(a->a_fs, r, &was, &size);
	g->r_size = size;
	g->r_active = size != 0;
	if (g->r_gone) {
		/* Another region under the same number. */
		g->r_bad = 0;
		g->r_gone = state == VIBEFS_REGION_RETIRED;
	}
	g->r_draining = 0;
	g->r_loaded = 0;
	g->r_valid = 0;
	g->r_hdrdirty = 0;
	g->r_extpend = 0;
	ext_set(a, g, 0);
	g->r_igcursor = 0;
	g->r_bbidx = -1;
	if (size != 0)
		(void)region_load(a, g, r);
	/* Under the same lock: nothing is allocated here in between. */
	g->r_active = state == VIBEFS_REGION_ACTIVE && size != 0 && !g->r_bad;
	g->r_draining = state == VIBEFS_REGION_DRAINING && size != 0 &&
	    !g->r_bad;
	g->r_sumdirty = 1;
	vibefs_mutex_unlock(&g->r_lock);
	reserve_set(a);
	vibefs_mutex_unlock(&a->a_sum_lock);
	bal_took(a, UINT64_MAX);
}

void
vibefs_alloc_region_keep(struct vibefs_alloc *a, uint32_t r, int on)
{
	struct areg *g = areg_at(a, r);

	if (g != NULL)
		g->r_kept = on;
}

int
vibefs_alloc_region_empty(struct vibefs_alloc *a, uint32_t r, uint32_t extra)
{
	struct areg *g = areg_at(a, r);
	int empty;

	if (g == NULL)
		return 0;
	vibefs_mutex_lock(&a->a_sum_lock);
	vibefs_mutex_lock(&g->r_lock);
	if (!g->r_bad && !g->r_valid && g->r_size != 0)
		(void)from_header(a, g, r);
	/* Only the header and the bitmap are used: no inode group either. */
	empty = !g->r_bad && g->r_valid && g->r_size != 0 &&
	    g->r_nheld == 0 && g->r_free + extra == g->r_size - 1 - a->a_nbm;
	vibefs_mutex_unlock(&g->r_lock);
	vibefs_mutex_unlock(&a->a_sum_lock);
	return empty;
}
