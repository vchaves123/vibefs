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
 * Metadata cache. One mutex (c_lock) guards every list and buffer
 * header; reads and writes of the disks happen with it released, the
 * buffer marked as loading or writing. A second mutex (c_flush), always
 * taken before c_lock, lets one writer at a time use the staging block.
 *
 * Replacement is 2Q (Johnson and Shasha, VLDB 1994), so that a search or
 * a backup that goes through everything once does not empty the cache. A
 * new block enters a probation queue, first in, first out, a quarter of
 * the room. When it leaves, only its address is remembered (the ghosts,
 * half as many as the blocks of room). A block asked for again while
 * remembered goes to the main queue, least recently used out first.
 * Using a block while on probation does not promote it: the 8 inodes of
 * a block, read one after the other, are one use.
 */

#include "vibefs_cache.h"
#include "vibefs_journal.h"
#include "vibefs_meta.h"
#include "vibefs_os.h"

#define KIND_HDR	1
#define KIND_INODES	2

#define B_LOADING	0x1
#define B_WRITING	0x2

#define NSLOTS		VIBEFS_INODES_PER_BLOCK

#define Q_IN		0	/* probation, first in first out */
#define Q_MAIN		1	/* used again, least recently used out */

#define GNIL		UINT32_MAX
#define GFREE		UINT64_MAX	/* a ghost slot with no address */
#define GHOSTS_MAX	(1u << 22)

/* With a journal: blocks the cache may take above its ceiling (128 MiB). */
#define OVER_MAX	32768u
/* Buffers a round of trimming gives back, at least. */
#define TRIM_MIN	64u

union cblock {
	uint8_t			raw[VIBEFS_META_SIZE];
	struct vibefs_inode	ino[NSLOTS];
	uint64_t		align;
};

struct cbuf {
	struct cbuf	*b_hnext;		/* hash chain; free list */
	struct cbuf	*b_lprev, *b_lnext;	/* its queue, newest first */
	struct cbuf	*b_dprev, *b_dnext;	/* dirty, oldest first */
	vibefs_baddr_t	b_addr;
	vibefs_ino_t	b_first;	/* inode blocks: number of slot 0 */
	uint8_t		b_kind;
	uint8_t		b_dirty;	/* header blocks: 1; inodes: slots */
	uint8_t		b_bad;		/* inode slots that failed checks */
	uint8_t		b_flags;
	uint8_t		b_q;		/* Q_IN or Q_MAIN */
	/*
	 * The block itself, allocated apart: with the header beside it the
	 * kernel would give each buffer twice the memory.
	 */
	union cblock	*b_u;
};

struct vibefs_cache {
	struct vibefs_fs *c_fs;
	vibefs_mutex_t	c_lock;
	vibefs_mutex_t	c_flush;
	vibefs_cond_t	c_cv;		/* a buffer finished its I/O */
	vibefs_cond_t	c_wcv;		/* the writer must stop */
	struct cbuf	**c_hash;
	unsigned	c_hsize;
	struct cbuf	*c_qhead[2], *c_qtail[2];
	unsigned	c_qn[2];
	unsigned	c_kin;		/* probation blocks before they go */
	/* The ghosts: a ring of addresses, hashed. */
	uint64_t	*c_gaddr;
	uint32_t	*c_gnext, *c_ghash;
	uint32_t	c_gsize, c_ghsize, c_gpos;
	struct cbuf	*c_dhead, *c_dtail;
	struct cbuf	*c_free;
	unsigned	c_nbufs, c_maxbufs, c_used, c_ndirty;
	unsigned	c_minbufs;	/* pressure stops here */
	unsigned	c_askmin;	/* the floor asked for */
	unsigned	c_held;		/* buffers held when the ceiling fell */
	int		c_rdonly;
	uint64_t	c_interval;
	vibefs_thread_t	c_thread;
	int		c_running, c_stop;
	uint8_t		*c_stage;
	struct vibefs_cache_stats c_st;
	uint64_t	c_sync_seq;	/* syncs started */
	uint64_t	c_wepoch;	/* blocks handed to the disk */
	void		(*c_synced)(void *, uint64_t);
	void		*c_synced_arg;
	int		(*c_prepare)(void *, uint64_t);
	/* Bits cleared by c_prepare that no commit has taken yet. */
	int		c_cleared;	/* c_flush */
	void		*c_prepare_arg;

	/* The journal. */
	struct vibefs_journal *c_journal;
	void		(*c_quiesce)(void *);
	void		(*c_resume)(void *);
	void		*c_qarg;
	uint32_t	c_cap;		/* images a transaction holds */
	int		c_warned;	/* a split transaction was said */
	int		c_stuck;	/* the places of one failed (c_lock) */
	int		c_strict, c_dead;	/* vibefs_cache_strict (c_lock) */
	/* The transaction being written; kept if its places failed. */
	uint32_t	c_tn;		/* images held; also the size of the arrays */
	uint32_t	c_tcount;	/* images gathered */
	vibefs_baddr_t	*c_taddr;
	uint8_t		*c_tmask;
	uint8_t		**c_timg;
};

static void txn_free(struct vibefs_cache *c);

static struct cbuf *
buf_new(void)
{
	struct cbuf *b = vibefs_os_alloc(sizeof(*b));

	if (b == NULL)
		return NULL;
	b->b_u = vibefs_os_alloc(sizeof(*b->b_u));
	if (b->b_u == NULL) {
		vibefs_os_free(b, sizeof(*b));
		return NULL;
	}
	return b;
}

static void
buf_free(struct cbuf *b)
{
	vibefs_os_free(b->b_u, sizeof(*b->b_u));
	vibefs_os_free(b, sizeof(*b));
}

static unsigned
hslot(const struct vibefs_cache *c, vibefs_baddr_t addr)
{
	return (unsigned)((addr * 0x9e3779b97f4a7c15ull) >> 32) &
	    (c->c_hsize - 1);
}

static struct cbuf *
find(struct vibefs_cache *c, vibefs_baddr_t addr)
{
	struct cbuf *b;

	for (b = c->c_hash[hslot(c, addr)]; b != NULL; b = b->b_hnext)
		if (b->b_addr == addr)
			return b;
	return NULL;
}

static void
hash_remove(struct vibefs_cache *c, struct cbuf *b)
{
	struct cbuf **pp = &c->c_hash[hslot(c, b->b_addr)];

	while (*pp != b)
		pp = &(*pp)->b_hnext;
	*pp = b->b_hnext;
	b->b_hnext = NULL;
}

static void
q_remove(struct vibefs_cache *c, struct cbuf *b)
{
	if (b->b_lprev != NULL)
		b->b_lprev->b_lnext = b->b_lnext;
	else
		c->c_qhead[b->b_q] = b->b_lnext;
	if (b->b_lnext != NULL)
		b->b_lnext->b_lprev = b->b_lprev;
	else
		c->c_qtail[b->b_q] = b->b_lprev;
	b->b_lprev = b->b_lnext = NULL;
	c->c_qn[b->b_q]--;
}

static void
q_push(struct vibefs_cache *c, struct cbuf *b, int q)
{
	b->b_q = (uint8_t)q;
	b->b_lprev = NULL;
	b->b_lnext = c->c_qhead[q];
	if (c->c_qhead[q] != NULL)
		c->c_qhead[q]->b_lprev = b;
	else
		c->c_qtail[q] = b;
	c->c_qhead[q] = b;
	c->c_qn[q]++;
}

static unsigned
gslot(const struct vibefs_cache *c, vibefs_baddr_t addr)
{
	return (unsigned)((addr * 0x9e3779b97f4a7c15ull) >> 32) &
	    (c->c_ghsize - 1);
}

/* Takes the ghost in slot i out of its hash chain. */
static void
ghost_unlink(struct vibefs_cache *c, uint32_t i)
{
	uint32_t *pp = &c->c_ghash[gslot(c, c->c_gaddr[i])];

	while (*pp != i)
		pp = &c->c_gnext[*pp];
	*pp = c->c_gnext[i];
	c->c_gaddr[i] = GFREE;
}

/* Forgets the ghost of addr; 1 if there was one. */
static int
ghost_take(struct vibefs_cache *c, vibefs_baddr_t addr)
{
	uint32_t i;

	for (i = c->c_ghash[gslot(c, addr)]; i != GNIL; i = c->c_gnext[i])
		if (c->c_gaddr[i] == addr) {
			ghost_unlink(c, i);
			return 1;
		}
	return 0;
}

/* Remembers addr, over the oldest ghost. */
static void
ghost_add(struct vibefs_cache *c, vibefs_baddr_t addr)
{
	uint32_t i = c->c_gpos, *head = &c->c_ghash[gslot(c, addr)];

	if (c->c_gaddr[i] != GFREE)
		ghost_unlink(c, i);
	c->c_gaddr[i] = addr;
	c->c_gnext[i] = *head;
	*head = i;
	c->c_gpos = i + 1 == c->c_gsize ? 0 : i + 1;
}

/* The oldest block of the queue that can leave now, or NULL. */
static struct cbuf *
oldest_clean(struct vibefs_cache *c, int q)
{
	struct cbuf *b;

	for (b = c->c_qtail[q]; b != NULL; b = b->b_lprev)
		if (b->b_dirty == 0 && b->b_flags == 0)
			return b;
	return NULL;
}

/*
 * The block to evict: from probation while it is over its share, from the
 * main queue otherwise; from the other one if that one has no clean block.
 */
static struct cbuf *
victim(struct vibefs_cache *c)
{
	/* A cache held below its ceiling keeps the same shares. */
	unsigned kin = c->c_nbufs < c->c_maxbufs ? c->c_nbufs / 4 : c->c_kin;
	int q = c->c_qn[Q_IN] > kin ? Q_IN : Q_MAIN;
	struct cbuf *b = oldest_clean(c, q);

	return b != NULL ? b : oldest_clean(c, q == Q_IN ? Q_MAIN : Q_IN);
}

static void
dirty_remove(struct vibefs_cache *c, struct cbuf *b)
{
	if (b->b_dirty == 0)
		return;
	if (b->b_dprev != NULL)
		b->b_dprev->b_dnext = b->b_dnext;
	else
		c->c_dhead = b->b_dnext;
	if (b->b_dnext != NULL)
		b->b_dnext->b_dprev = b->b_dprev;
	else
		c->c_dtail = b->b_dprev;
	b->b_dprev = b->b_dnext = NULL;
	b->b_dirty = 0;
	c->c_ndirty--;
}

/* Marks dirty (mask: inode slots, or 1); a newly dirty block goes last. */
static void
dirty_add(struct vibefs_cache *c, struct cbuf *b, uint8_t mask)
{
	if (b->b_dirty == 0) {
		b->b_dnext = NULL;
		b->b_dprev = c->c_dtail;
		if (c->c_dtail != NULL)
			c->c_dtail->b_dnext = b;
		else
			c->c_dhead = b;
		c->c_dtail = b;
		c->c_ndirty++;
	}
	b->b_dirty |= mask;
}

/* Takes a buffer out of the cache, onto the free list. */
static void
drop(struct vibefs_cache *c, struct cbuf *b)
{
	dirty_remove(c, b);
	hash_remove(c, b);
	q_remove(c, b);
	b->b_flags = 0;
	b->b_hnext = c->c_free;
	c->c_free = b;
	c->c_used--;
}

/*
 * Raises the versions, seals and writes one dirty buffer. Called with
 * c_flush and c_lock held; drops c_lock during the write.
 */
static int
write_one(struct vibefs_cache *c, struct cbuf *b)
{
	struct vibefs_inode *ino;
	vibefs_baddr_t addr = b->b_addr;
	uint8_t mask = b->b_dirty;
	unsigned s;
	int error;

	if (b->b_kind == KIND_HDR) {
		struct vibefs_hdr *h = (struct vibefs_hdr *)(void *)b->b_u->raw;

		vibefs_le64_set(&h->h_version,
		    vibefs_le64_get(&h->h_version) + 1);
		vibefs_hdr_seal(b->b_u->raw, c->c_fs->fs_seed);
	} else {
		for (s = 0; s < NSLOTS; s++) {
			if (!(mask & (1u << s)))
				continue;
			ino = &b->b_u->ino[s];
			vibefs_le64_set(&ino->i_version,
			    vibefs_le64_get(&ino->i_version) + 1);
			vibefs_inode_seal(ino, c->c_fs->fs_seed);
		}
	}
	memcpy(c->c_stage, b->b_u->raw, VIBEFS_META_SIZE);
	dirty_remove(c, b);
	b->b_flags |= B_WRITING;
	c->c_wepoch++;
	vibefs_mutex_unlock(&c->c_lock);

	error = vibefs_fs_write(c->c_fs, addr, c->c_stage);

	vibefs_mutex_lock(&c->c_lock);
	b->b_flags &= (uint8_t)~B_WRITING;
	if (error != 0)
		dirty_add(c, b, mask);
	else
		c->c_st.cs_writes++;
	vibefs_cond_broadcast(&c->c_cv);
	return error;
}

/* Checks a block just read from the disk; sets b_bad for inode slots. */
static int
verify(struct vibefs_cache *c, struct cbuf *b, uint32_t magic)
{
	struct vibefs_fs *fs = c->c_fs;
	unsigned s;

	if (b->b_kind == KIND_HDR)
		return vibefs_hdr_check(b->b_u->raw, fs->fs_seed, magic,
		    b->b_addr, &fs->fs_meta) == VIBEFS_CHK_OK ? 0 : EBADMSG;
	b->b_bad = 0;
	for (s = 0; s < NSLOTS; s++)
		if (vibefs_inode_check(&b->b_u->ino[s], fs->fs_seed,
		    b->b_first + s) != VIBEFS_CHK_OK)
			b->b_bad |= (uint8_t)(1u << s);
	return 0;
}

/*
 * Finds or makes the buffer of addr, with c_lock held (dropped while
 * waiting or reading). load: read it from the disk if it is not cached;
 * otherwise a new buffer starts zeroed. On success the buffer is valid.
 */
static int
get(struct vibefs_cache *c, vibefs_baddr_t addr, int kind, uint32_t magic,
    vibefs_ino_t first, int load, struct cbuf **bp)
{
	struct cbuf *b, *nb;
	int error;

	/* A block to be written: it has to be somewhere. */
	if (!load && !vibefs_fs_addr_ok(c->c_fs, addr))
		return EBADMSG;
	for (;;) {
		b = find(c, addr);
		if (b != NULL) {
			if (b->b_flags & B_LOADING) {
				vibefs_cond_wait(&c->c_cv, &c->c_lock);
				continue;
			}
			if (b->b_kind != kind)
				return EINVAL;
			if (b->b_q == Q_MAIN) {
				q_remove(c, b);
				q_push(c, b, Q_MAIN);
			}
			c->c_st.cs_hits++;
			*bp = b;
			return 0;
		}

		/* A buffer: free list, new, or a clean one evicted. */
		b = c->c_free;
		if (b != NULL) {
			c->c_free = b->b_hnext;
			break;
		}
		if (c->c_nbufs < c->c_minbufs ||
		    (c->c_nbufs < c->c_maxbufs && !vibefs_os_mem_short())) {
			vibefs_mutex_unlock(&c->c_lock);
			nb = buf_new();
			vibefs_mutex_lock(&c->c_lock);
			if (nb == NULL)
				return ENOMEM;
			c->c_nbufs++;
			nb->b_hnext = c->c_free;
			c->c_free = nb;
			continue;	/* someone may have cached addr */
		}
		b = victim(c);
		if (b != NULL) {
			if (b->b_q == Q_IN)
				ghost_add(c, b->b_addr);
			drop(c, b);
			c->c_st.cs_evictions++;
			continue;
		}
		if (c->c_journal != NULL && (c->c_nbufs < c->c_held ||
		    c->c_nbufs < c->c_maxbufs +
		    (c->c_maxbufs < OVER_MAX / 3 ? 3 * c->c_maxbufs :
		    OVER_MAX))) {
			/*
			 * Dirty blocks leave only through a transaction, which
			 * waits for the operations (this one may be one): the
			 * cache grows, and the operations ask for a commit when
			 * they start (vibefs_cache_wants_commit).
			 */
			vibefs_mutex_unlock(&c->c_lock);
			nb = buf_new();
			vibefs_mutex_lock(&c->c_lock);
			if (nb == NULL)
				return ENOMEM;
			c->c_nbufs++;
			nb->b_hnext = c->c_free;
			c->c_free = nb;
			continue;
		}
		if (c->c_journal != NULL && c->c_dhead != NULL) {
			vibefs_mutex_unlock(&c->c_lock);
			vibefs_os_log(VIBEFS_LOG_ERR, "metadata cache full of "
			    "uncommitted blocks");
			vibefs_mutex_lock(&c->c_lock);
			return ENOMEM;
		}
		if (c->c_dhead != NULL) {
			/* Full of dirty blocks: write the oldest. */
			vibefs_mutex_unlock(&c->c_lock);
			vibefs_mutex_lock(&c->c_flush);
			vibefs_mutex_lock(&c->c_lock);
			b = c->c_dhead;
			error = 0;
			if (b != NULL && !(b->b_flags & B_WRITING))
				error = write_one(c, b);
			vibefs_mutex_unlock(&c->c_flush);
			if (error != 0)
				return error;
			continue;
		}
		/*
		 * All pinned by a transaction that cannot be put in place:
		 * the operation fails, rather than wait for the writer.
		 */
		if (c->c_stuck)
			return EIO;
		/* Everything is in I/O. */
		vibefs_cond_wait(&c->c_cv, &c->c_lock);
	}

	{
		union cblock *u = b->b_u;

		memset(b, 0, sizeof(*b));
		memset(u, 0, sizeof(*u));
		b->b_u = u;
	}
	b->b_addr = addr;
	b->b_kind = (uint8_t)kind;
	b->b_first = first;
	b->b_hnext = c->c_hash[hslot(c, addr)];
	c->c_hash[hslot(c, addr)] = b;
	q_push(c, b, ghost_take(c, addr) ? Q_MAIN : Q_IN);
	c->c_used++;
	c->c_st.cs_misses++;
	if (!load) {
		*bp = b;
		return 0;
	}

	b->b_flags = B_LOADING;
	vibefs_mutex_unlock(&c->c_lock);
	error = vibefs_fs_read(c->c_fs, addr, b->b_u->raw);
	vibefs_mutex_lock(&c->c_lock);
	b->b_flags = 0;
	if (error == 0) {
		c->c_st.cs_reads++;
		error = verify(c, b, magic);
	}
	vibefs_cond_broadcast(&c->c_cv);
	if (error != 0) {
		drop(c, b);
		return error;
	}
	*bp = b;
	return 0;
}

/* The arrays the cache is made with; some may be missing. */
static void
free_tables(struct vibefs_cache *c)
{
	if (c->c_hash != NULL)
		vibefs_os_free(c->c_hash, c->c_hsize * sizeof(*c->c_hash));
	if (c->c_stage != NULL)
		vibefs_os_free(c->c_stage, VIBEFS_META_SIZE);
	if (c->c_gaddr != NULL)
		vibefs_os_free(c->c_gaddr, c->c_gsize * sizeof(*c->c_gaddr));
	if (c->c_gnext != NULL)
		vibefs_os_free(c->c_gnext, c->c_gsize * sizeof(*c->c_gnext));
	if (c->c_ghash != NULL)
		vibefs_os_free(c->c_ghash, c->c_ghsize * sizeof(*c->c_ghash));
}

/* Blocks that fit in bytes, within what a cache can be. */
static unsigned
blocks_of(const struct vibefs_cache *c, uint64_t bytes)
{
	unsigned n = bytes / VIBEFS_META_SIZE > UINT32_MAX / 2 ?
	    UINT32_MAX / 2 : (unsigned)(bytes / VIBEFS_META_SIZE);

	if (n < VIBEFS_CACHE_BLOCKS_MIN)
		n = VIBEFS_CACHE_BLOCKS_MIN;
	if (c->c_journal != NULL && n < 512)
		n = 512;
	return n;
}

/* Buckets for a ceiling of max blocks. */
static unsigned
hsize_of(unsigned max)
{
	unsigned n;

	for (n = 64; n < max / 2 && n < (1u << 24);)
		n *= 2;
	return n;
}

/* Empty ghost arrays for a ceiling of max blocks. */
static int
ghosts_new(unsigned max, uint64_t **ap, uint32_t **np, uint32_t **hp,
    uint32_t *sizep, uint32_t *hsizep)
{
	uint32_t size = max / 2 < GHOSTS_MAX ? max / 2 : GHOSTS_MAX, hsize;
	uint64_t *a;
	uint32_t *n, *h;

	for (hsize = 64; hsize < size;)
		hsize *= 2;
	a = vibefs_os_alloc(size * sizeof(*a));
	n = vibefs_os_alloc(size * sizeof(*n));
	h = vibefs_os_alloc(hsize * sizeof(*h));
	if (a == NULL || n == NULL || h == NULL) {
		if (a != NULL)
			vibefs_os_free(a, size * sizeof(*a));
		if (n != NULL)
			vibefs_os_free(n, size * sizeof(*n));
		if (h != NULL)
			vibefs_os_free(h, hsize * sizeof(*h));
		return ENOMEM;
	}
	/* All bits set: no address, and no next slot. */
	memset(a, 0xff, size * sizeof(*a));
	memset(h, 0xff, hsize * sizeof(*h));
	*ap = a;
	*np = n;
	*hp = h;
	*sizep = size;
	*hsizep = hsize;
	return 0;
}

/* Evicts, oldest first, clean blocks of queue q while it has over keep. */
static void
trim_queue(struct vibefs_cache *c, int q, unsigned keep, unsigned target,
    struct cbuf **out)
{
	struct cbuf *b, *prev;

	for (b = c->c_qtail[q]; b != NULL && c->c_nbufs > target &&
	    c->c_qn[q] > keep; b = prev) {
		prev = b->b_lprev;
		if (b->b_dirty != 0 || b->b_flags != 0)
			continue;
		if (q == Q_IN)
			ghost_add(c, b->b_addr);
		drop(c, b);
		c->c_st.cs_evictions++;
		c->c_free = b->b_hnext;
		c->c_nbufs--;
		b->b_hnext = *out;
		*out = b;
	}
}

int
vibefs_cache_set_max(struct vibefs_cache *c, uint64_t bytes)
{
	struct cbuf **nh, **oh, *b, *next;
	uint64_t *ga, *oga;
	uint32_t *gn, *gh, *ogn, *ogh;
	uint32_t gsize, ghsize, ogsize, oghsize;
	unsigned max, hsize, osize, i;

	if (bytes == 0)
		return EINVAL;
	max = blocks_of(c, bytes);
	hsize = hsize_of(max);
	nh = vibefs_os_alloc(hsize * sizeof(*nh));
	if (nh == NULL)
		return ENOMEM;
	if (ghosts_new(max, &ga, &gn, &gh, &gsize, &ghsize) != 0) {
		vibefs_os_free(nh, hsize * sizeof(*nh));
		return ENOMEM;
	}
	vibefs_mutex_lock(&c->c_lock);
	oh = c->c_hash;
	osize = c->c_hsize;
	c->c_hash = nh;
	c->c_hsize = hsize;
	for (i = 0; i < osize; i++)
		for (b = oh[i]; b != NULL; b = next) {
			next = b->b_hnext;
			b->b_hnext = nh[hslot(c, b->b_addr)];
			nh[hslot(c, b->b_addr)] = b;
		}
	if (max < c->c_maxbufs && c->c_nbufs > c->c_held)
		c->c_held = c->c_nbufs;
	c->c_maxbufs = max;
	c->c_kin = max / 4;
	c->c_minbufs = c->c_askmin < max ? c->c_askmin : max;
	/* What was remembered is forgotten: it is only a hint. */
	oga = c->c_gaddr;
	ogn = c->c_gnext;
	ogh = c->c_ghash;
	ogsize = c->c_gsize;
	oghsize = c->c_ghsize;
	c->c_gaddr = ga;
	c->c_gnext = gn;
	c->c_ghash = gh;
	c->c_gsize = gsize;
	c->c_ghsize = ghsize;
	c->c_gpos = 0;
	vibefs_cond_broadcast(&c->c_wcv);
	vibefs_mutex_unlock(&c->c_lock);
	vibefs_os_free(oh, osize * sizeof(*oh));
	vibefs_os_free(oga, ogsize * sizeof(*oga));
	vibefs_os_free(ogn, ogsize * sizeof(*ogn));
	vibefs_os_free(ogh, oghsize * sizeof(*ogh));
	vibefs_cache_trim(c);
	return 0;
}

void
vibefs_cache_trim(struct vibefs_cache *c)
{
	struct cbuf *b, *out = NULL;
	unsigned target, step;

	vibefs_mutex_lock(&c->c_lock);
	target = c->c_nbufs < c->c_maxbufs ? c->c_nbufs : c->c_maxbufs;
	if (target > c->c_minbufs && vibefs_os_mem_short()) {
		step = (target - c->c_minbufs) / 8;
		if (step < TRIM_MIN)
			step = TRIM_MIN;
		target = target - c->c_minbufs > step ? target - step :
		    c->c_minbufs;
	}
	while (c->c_nbufs > target && (b = c->c_free) != NULL) {
		c->c_free = b->b_hnext;
		c->c_nbufs--;
		b->b_hnext = out;
		out = b;
	}
	/* Probation down to its share, then the rest, then whatever. */
	trim_queue(c, Q_IN, target / 4, target, &out);
	trim_queue(c, Q_MAIN, 0, target, &out);
	trim_queue(c, Q_IN, 0, target, &out);
	if (c->c_nbufs <= c->c_maxbufs)
		c->c_held = 0;
	vibefs_mutex_unlock(&c->c_lock);
	while ((b = out) != NULL) {
		out = b->b_hnext;
		buf_free(b);
	}
}

int
vibefs_cache_create(struct vibefs_fs *fs, const struct vibefs_cache_params *p,
    struct vibefs_cache **cp)
{
	struct vibefs_cache *c;
	uint64_t bytes = p->cp_bytes != 0 ? p->cp_bytes :
	    VIBEFS_CACHE_BYTES_DEF;
	unsigned max;

	c = vibefs_os_alloc(sizeof(*c));
	if (c == NULL)
		return ENOMEM;
	c->c_fs = fs;
	c->c_rdonly = p->cp_rdonly;
	if (p->cp_journal != NULL) {
		c->c_journal = p->cp_journal;
		c->c_quiesce = p->cp_quiesce;
		c->c_resume = p->cp_resume;
		c->c_qarg = p->cp_arg;
		c->c_cap = vibefs_journal_capacity(p->cp_journal);
	}
	max = blocks_of(c, bytes);
	c->c_maxbufs = max;
	c->c_minbufs = p->cp_min_bytes != 0 && p->cp_min_bytes < bytes ?
	    blocks_of(c, p->cp_min_bytes) : max;
	c->c_askmin = c->c_minbufs;
	c->c_interval = p->cp_interval_ns != 0 ? p->cp_interval_ns :
	    VIBEFS_CACHE_INTERVAL_DEF;
	c->c_hsize = hsize_of(max);
	c->c_kin = max / 4;
	c->c_gsize = max / 2 < GHOSTS_MAX ? max / 2 : GHOSTS_MAX;
	for (c->c_ghsize = 64; c->c_ghsize < c->c_gsize;)
		c->c_ghsize *= 2;
	c->c_hash = vibefs_os_alloc(c->c_hsize * sizeof(*c->c_hash));
	c->c_stage = vibefs_os_alloc(VIBEFS_META_SIZE);
	c->c_gaddr = vibefs_os_alloc(c->c_gsize * sizeof(*c->c_gaddr));
	c->c_gnext = vibefs_os_alloc(c->c_gsize * sizeof(*c->c_gnext));
	c->c_ghash = vibefs_os_alloc(c->c_ghsize * sizeof(*c->c_ghash));
	if (c->c_hash == NULL || c->c_stage == NULL || c->c_gaddr == NULL ||
	    c->c_gnext == NULL || c->c_ghash == NULL) {
		free_tables(c);
		vibefs_os_free(c, sizeof(*c));
		return ENOMEM;
	}
	/* All bits set: no address, and no next slot. */
	memset(c->c_gaddr, 0xff, c->c_gsize * sizeof(*c->c_gaddr));
	memset(c->c_ghash, 0xff, c->c_ghsize * sizeof(*c->c_ghash));
	vibefs_mutex_init(&c->c_lock);
	vibefs_mutex_init(&c->c_flush);
	vibefs_cond_init(&c->c_cv);
	vibefs_cond_init(&c->c_wcv);
	*cp = c;
	return 0;
}

void
vibefs_cache_destroy(struct vibefs_cache *c)
{
	struct cbuf *b;

	vibefs_cache_stop(c);
	txn_free(c);
	while (c->c_qhead[Q_IN] != NULL)
		drop(c, c->c_qhead[Q_IN]);
	while (c->c_qhead[Q_MAIN] != NULL)
		drop(c, c->c_qhead[Q_MAIN]);
	while ((b = c->c_free) != NULL) {
		c->c_free = b->b_hnext;
		buf_free(b);
	}
	vibefs_cond_destroy(&c->c_wcv);
	vibefs_cond_destroy(&c->c_cv);
	vibefs_mutex_destroy(&c->c_flush);
	vibefs_mutex_destroy(&c->c_lock);
	free_tables(c);
	vibefs_os_free(c, sizeof(*c));
}

int
vibefs_cache_read(struct vibefs_cache *c, vibefs_baddr_t addr,
    uint32_t magic, void *buf)
{
	struct cbuf *b;
	int error;

	vibefs_mutex_lock(&c->c_lock);
	error = get(c, addr, KIND_HDR, magic, 0, 1, &b);
	if (error == 0) {
		if (vibefs_le32_get(&((const struct vibefs_hdr *)(const void *)
		    b->b_u->raw)->h_magic) != magic)
			error = EBADMSG;
		else
			memcpy(buf, b->b_u->raw, VIBEFS_META_SIZE);
	}
	vibefs_mutex_unlock(&c->c_lock);
	return error;
}

int
vibefs_cache_write(struct vibefs_cache *c, vibefs_baddr_t addr,
    const void *buf)
{
	struct cbuf *b;
	struct vibefs_hdr *h;
	uint64_t v;
	int error;

	if (c->c_rdonly)
		return EROFS;
	vibefs_mutex_lock(&c->c_lock);
	error = get(c, addr, KIND_HDR, 0, 0, 0, &b);
	if (error == 0) {
		/*
		 * The version never goes back: the copy may have been read
		 * before the writer raised it.
		 */
		v = vibefs_le64_get(&((const struct vibefs_hdr *)(const void *)
		    b->b_u->raw)->h_version);
		memcpy(b->b_u->raw, buf, VIBEFS_META_SIZE);
		h = (struct vibefs_hdr *)(void *)b->b_u->raw;
		if (vibefs_le64_get(&h->h_version) < v)
			vibefs_le64_set(&h->h_version, v);
		dirty_add(c, b, 1);
	}
	vibefs_mutex_unlock(&c->c_lock);
	return error;
}

/* The block of inode ino, from the inode map. EINVAL: no such inode. */
static int
ino_block(struct vibefs_cache *c, vibefs_ino_t ino, vibefs_baddr_t *addr)
{
	int error = vibefs_fs_ino_addr(c->c_fs, ino, addr);

	return error == ENOENT ? EINVAL : error;
}

/* The buffer of the block of ino, loaded. */
static int
get_inode(struct vibefs_cache *c, vibefs_ino_t ino, vibefs_baddr_t addr,
    struct cbuf **bp)
{
	int error;

	error = get(c, addr, KIND_INODES, 0, VIBEFS_INO_FIRST(ino), 1, bp);
	if (error == 0 && (*bp)->b_first != VIBEFS_INO_FIRST(ino))
		error = EINVAL;
	return error;
}

int
vibefs_cache_read_inode(struct vibefs_cache *c, vibefs_ino_t ino,
    struct vibefs_inode *out)
{
	struct cbuf *b;
	vibefs_baddr_t addr;
	unsigned s = VIBEFS_INO_SLOT(ino);
	int error;

	error = ino_block(c, ino, &addr);
	if (error != 0)
		return error;
	vibefs_mutex_lock(&c->c_lock);
	error = get_inode(c, ino, addr, &b);
	if (error == 0) {
		if (b->b_bad & (1u << s))
			error = EBADMSG;
		else
			memcpy(out, &b->b_u->ino[s], sizeof(*out));
	}
	vibefs_mutex_unlock(&c->c_lock);
	return error;
}

int
vibefs_cache_write_inode(struct vibefs_cache *c, vibefs_ino_t ino,
    const struct vibefs_inode *in)
{
	struct cbuf *b;
	unsigned s = VIBEFS_INO_SLOT(ino);
	vibefs_baddr_t addr;
	uint64_t v;
	int error;

	if (c->c_rdonly)
		return EROFS;
	if (vibefs_le64_get(&in->i_ino) != ino)
		return EINVAL;
	error = ino_block(c, ino, &addr);
	if (error != 0)
		return error;
	vibefs_mutex_lock(&c->c_lock);
	error = get_inode(c, ino, addr, &b);
	if (error == 0) {
		/* As for blocks: the version never goes back. */
		v = (b->b_bad & (1u << s)) ? 0 :
		    vibefs_le64_get(&b->b_u->ino[s].i_version);
		memcpy(&b->b_u->ino[s], in, sizeof(*in));
		if (vibefs_le64_get(&b->b_u->ino[s].i_version) < v)
			vibefs_le64_set(&b->b_u->ino[s].i_version, v);
		b->b_bad &= (uint8_t)~(1u << s);
		dirty_add(c, b, (uint8_t)(1u << s));
	}
	vibefs_mutex_unlock(&c->c_lock);
	return error;
}

int
vibefs_cache_new_inodes(struct vibefs_cache *c, vibefs_baddr_t addr,
    const struct vibefs_inode *in)
{
	struct cbuf *b;
	vibefs_ino_t first = vibefs_le64_get(&in[0].i_ino);
	unsigned s;
	int error;

	if (c->c_rdonly)
		return EROFS;
	for (s = 0; s < NSLOTS; s++)
		if (VIBEFS_INO_SLOT(first) != 0 ||
		    vibefs_le64_get(&in[s].i_ino) != first + s)
			return EINVAL;
	vibefs_mutex_lock(&c->c_lock);
	error = get(c, addr, KIND_INODES, 0, first, 0, &b);
	if (error == 0) {
		/* The block may have held another chunk before. */
		b->b_first = first;
		memcpy(b->b_u->ino, in, sizeof(b->b_u->ino));
		b->b_bad = 0;
		dirty_add(c, b, (uint8_t)((1u << NSLOTS) - 1));
	}
	vibefs_mutex_unlock(&c->c_lock);
	return error;
}

void
vibefs_cache_forget(struct vibefs_cache *c, vibefs_baddr_t addr)
{
	struct cbuf *b;

	vibefs_mutex_lock(&c->c_lock);
	while ((b = find(c, addr)) != NULL &&
	    (b->b_flags & (B_LOADING | B_WRITING))) {
		/*
		 * Pinned by a transaction that could not be put in place:
		 * nobody will let go of it here. Only the buffer goes: the
		 * image is still written by the next try, and the block is
		 * not used again before that (it stays pending until a sync
		 * that began after this free has ended).
		 */
		if (c->c_stuck && !(b->b_flags & B_LOADING))
			break;
		vibefs_cond_wait(&c->c_cv, &c->c_lock);
	}
	if (b != NULL)
		drop(c, b);
	(void)ghost_take(c, addr);
	vibefs_mutex_unlock(&c->c_lock);
}

/* Heap sort of block addresses: no libc in the kernel. */
static void
sift(vibefs_baddr_t *a, size_t i, size_t n)
{
	size_t j;
	vibefs_baddr_t t;

	while ((j = 2 * i + 1) < n) {
		if (j + 1 < n && a[j + 1] > a[j])
			j++;
		if (a[i] >= a[j])
			return;
		t = a[i];
		a[i] = a[j];
		a[j] = t;
		i = j;
	}
}

static void
sort_addrs(vibefs_baddr_t *a, size_t n)
{
	size_t i;
	vibefs_baddr_t t;

	for (i = n / 2; i-- > 0;)
		sift(a, i, n);
	for (i = n; i-- > 1;) {
		t = a[0];
		a[0] = a[i];
		a[i] = t;
		sift(a, 0, i);
	}
}

static int sync_journal(struct vibefs_cache *c);

int
vibefs_cache_sync(struct vibefs_cache *c)
{
	vibefs_baddr_t *addrs = NULL;
	struct cbuf *b;
	size_t n, i, room = 0;
	uint64_t seq;
	int error, first = 0;

	if (c->c_journal != NULL)
		return sync_journal(c);
	vibefs_mutex_lock(&c->c_flush);
	vibefs_mutex_lock(&c->c_lock);
	/*
	 * Addresses, not pointers: a buffer may be dropped and reused while
	 * c_lock is released for a write.
	 */
	while (c->c_ndirty > room) {
		n = c->c_ndirty;
		vibefs_mutex_unlock(&c->c_lock);
		if (addrs != NULL)
			vibefs_os_free(addrs, room * sizeof(*addrs));
		addrs = vibefs_os_alloc(n * sizeof(*addrs));
		vibefs_mutex_lock(&c->c_lock);
		if (addrs == NULL) {
			vibefs_mutex_unlock(&c->c_lock);
			vibefs_mutex_unlock(&c->c_flush);
			return ENOMEM;
		}
		room = n;
	}
	/* This sync writes everything made dirty before this point. */
	seq = ++c->c_sync_seq;
	n = 0;
	for (b = c->c_dhead; b != NULL; b = b->b_dnext)
		addrs[n++] = b->b_addr;
	sort_addrs(addrs, n);
	for (i = 0; i < n; i++) {
		b = find(c, addrs[i]);
		if (b == NULL || b->b_dirty == 0 || (b->b_flags & B_WRITING))
			continue;
		error = write_one(c, b);
		if (error != 0 && first == 0)
			first = error;
	}
	vibefs_mutex_unlock(&c->c_lock);
	error = vibefs_fs_flush(c->c_fs);
	if (error != 0 && first == 0)
		first = error;
	vibefs_mutex_unlock(&c->c_flush);
	if (addrs != NULL)
		vibefs_os_free(addrs, room * sizeof(*addrs));
	/* Told with no lock held: the listener may use the cache. */
	if (first == 0 && c->c_synced != NULL)
		c->c_synced(c->c_synced_arg, seq);
	return first;
}

int
vibefs_cache_barrier(struct vibefs_cache *c, const vibefs_baddr_t *addrs,
    unsigned n)
{
	struct cbuf *b;
	unsigned i;
	int error = 0;

	if (c->c_journal != NULL)
		return 0;
	vibefs_mutex_lock(&c->c_flush);
	vibefs_mutex_lock(&c->c_lock);
	for (i = 0; i < n && error == 0; i++) {
		while ((b = find(c, addrs[i])) != NULL &&
		    (b->b_flags & B_WRITING))
			vibefs_cond_wait(&c->c_cv, &c->c_lock);
		if (b != NULL && b->b_dirty != 0)
			error = write_one(c, b);
	}
	vibefs_mutex_unlock(&c->c_lock);
	if (error == 0)
		error = vibefs_fs_flush(c->c_fs);
	vibefs_mutex_unlock(&c->c_flush);
	return error;
}

void
vibefs_cache_set_synced(struct vibefs_cache *c,
    void (*fn)(void *arg, uint64_t seq), void *arg)
{
	vibefs_mutex_lock(&c->c_lock);
	c->c_synced = fn;
	c->c_synced_arg = arg;
	vibefs_mutex_unlock(&c->c_lock);
}

void
vibefs_cache_set_prepare(struct vibefs_cache *c,
    int (*fn)(void *arg, uint64_t seq), void *arg)
{
	vibefs_mutex_lock(&c->c_lock);
	c->c_prepare = fn;
	c->c_prepare_arg = arg;
	vibefs_mutex_unlock(&c->c_lock);
}

unsigned
vibefs_cache_room(struct vibefs_cache *c)
{
	unsigned n;

	vibefs_mutex_lock(&c->c_lock);
	n = c->c_cap > c->c_ndirty ? (unsigned)(c->c_cap - c->c_ndirty) : 0;
	vibefs_mutex_unlock(&c->c_lock);
	return n;
}

uint64_t
vibefs_cache_sync_seq(struct vibefs_cache *c)
{
	uint64_t s;

	vibefs_mutex_lock(&c->c_lock);
	s = c->c_sync_seq;
	vibefs_mutex_unlock(&c->c_lock);
	return s;
}

uint64_t
vibefs_cache_write_epoch(struct vibefs_cache *c)
{
	uint64_t e;

	vibefs_mutex_lock(&c->c_lock);
	e = c->c_wepoch;
	vibefs_mutex_unlock(&c->c_lock);
	return e;
}

void
vibefs_cache_hold(struct vibefs_cache *c)
{
	vibefs_mutex_lock(&c->c_flush);
}

void
vibefs_cache_release(struct vibefs_cache *c)
{
	vibefs_mutex_unlock(&c->c_flush);
}

static void
writer(void *arg)
{
	struct vibefs_cache *c = arg;
	int stop, error;
	unsigned dirty;

	for (;;) {
		vibefs_mutex_lock(&c->c_lock);
		if (!c->c_stop)
			(void)vibefs_cond_timedwait(&c->c_wcv, &c->c_lock,
			    c->c_interval);
		stop = c->c_stop;
		dirty = c->c_dead ? 0 : c->c_ndirty + (c->c_stuck != 0);
		vibefs_mutex_unlock(&c->c_lock);
		if (stop)
			return;
		if (dirty != 0) {
			error = vibefs_cache_sync(c);
			if (error != 0)
				vibefs_os_log(VIBEFS_LOG_ERR, "metadata write "
				    "failed (errno %d); will retry", error);
		}
		vibefs_cache_trim(c);
	}
}

int
vibefs_cache_start(struct vibefs_cache *c)
{
	int error;

	if (c->c_running || c->c_rdonly)
		return 0;
	c->c_stop = 0;
	error = vibefs_thread_create(&c->c_thread, writer, c,
	    "vibefs writer");
	if (error == 0)
		c->c_running = 1;
	return error;
}

void
vibefs_cache_stop(struct vibefs_cache *c)
{
	if (!c->c_running)
		return;
	vibefs_mutex_lock(&c->c_lock);
	c->c_stop = 1;
	vibefs_cond_broadcast(&c->c_wcv);
	vibefs_mutex_unlock(&c->c_lock);
	vibefs_thread_join(&c->c_thread);
	c->c_running = 0;
}

int
vibefs_cache_set_rdonly(struct vibefs_cache *c, int rdonly)
{
	int error = 0;

	vibefs_mutex_lock(&c->c_lock);
	if (rdonly && (c->c_running || c->c_ndirty != 0))
		error = EBUSY;
	else
		c->c_rdonly = rdonly != 0;
	vibefs_mutex_unlock(&c->c_lock);
	return error;
}

void
vibefs_cache_get_stats(struct vibefs_cache *c, struct vibefs_cache_stats *s)
{
	vibefs_mutex_lock(&c->c_lock);
	*s = c->c_st;
	s->cs_blocks = c->c_used;
	s->cs_dirty = c->c_ndirty;
	s->cs_bufs = c->c_nbufs;
	s->cs_min = c->c_minbufs;
	s->cs_max = c->c_maxbufs;
	vibefs_mutex_unlock(&c->c_lock);
}

/* The B+ tree store. */

static int
st_read(void *arg, vibefs_baddr_t addr, void *buf)
{
	struct vibefs_cache_store *s = arg;

	return vibefs_cache_read(s->cs_cache, addr, VIBEFS_MAGIC_BTNODE, buf);
}

static int
st_write(void *arg, vibefs_baddr_t addr, const void *buf)
{
	struct vibefs_cache_store *s = arg;

	return vibefs_cache_write(s->cs_cache, addr, buf);
}

static int
st_alloc(void *arg, vibefs_baddr_t hint, vibefs_baddr_t *addr)
{
	struct vibefs_cache_store *s = arg;

	return s->cs_alloc(s->cs_arg, hint, addr);
}

static void
st_free(void *arg, vibefs_baddr_t addr)
{
	struct vibefs_cache_store *s = arg;

	vibefs_cache_forget(s->cs_cache, addr);
	if (s->cs_defer && s->cs_nheld < VIBEFS_CACHE_STORE_HELD) {
		s->cs_held[s->cs_nheld++] = addr;
		return;
	}
	if (s->cs_defer)
		vibefs_os_log(VIBEFS_LOG_ERR, "B+ tree store: more than %u "
		    "blocks freed in one change", VIBEFS_CACHE_STORE_HELD);
	s->cs_free(s->cs_arg, addr);
}

void
vibefs_cache_store_release(struct vibefs_cache_store *s)
{
	while (s->cs_nheld > 0)
		s->cs_free(s->cs_arg, s->cs_held[--s->cs_nheld]);
}

void
vibefs_cache_store_init(struct vibefs_cache_store *s, struct vibefs_cache *c,
    int (*alloc)(void *, vibefs_baddr_t, vibefs_baddr_t *),
    void (*free)(void *, vibefs_baddr_t), void *arg)
{
	memset(s, 0, sizeof(*s));
	s->cs_store.bs_read = st_read;
	s->cs_store.bs_write = st_write;
	s->cs_store.bs_alloc = st_alloc;
	s->cs_store.bs_free = st_free;
	s->cs_store.bs_arg = s;
	s->cs_cache = c;
	s->cs_alloc = alloc;
	s->cs_free = free;
	s->cs_arg = arg;
}

/*
 * The journal.
 *
 * A sync with a journal is one transaction: with the operations held
 * still, every dirty block is sealed and copied (the "images"), the
 * operations go on, the images are written to the journal and committed,
 * then written to their places, then the journal is told they are there.
 * The buffers stay pinned (B_WRITING) from the copy to the end, so that a
 * block that is committed but not yet in its place is never evicted and
 * read back old.
 */

/* Frees the transaction kept in the cache. */
static void
txn_free(struct vibefs_cache *c)
{
	uint32_t i;

	if (c->c_timg != NULL) {
		for (i = 0; i < c->c_tn; i++)
			if (c->c_timg[i] != NULL)
				vibefs_os_free(c->c_timg[i], VIBEFS_META_SIZE);
		vibefs_os_free(c->c_timg, c->c_tn * sizeof(*c->c_timg));
	}
	if (c->c_tmask != NULL)
		vibefs_os_free(c->c_tmask, c->c_tn);
	if (c->c_taddr != NULL)
		vibefs_os_free(c->c_taddr, c->c_tn * sizeof(*c->c_taddr));
	c->c_timg = NULL;
	c->c_tmask = NULL;
	c->c_taddr = NULL;
	c->c_tn = 0;
	c->c_tcount = 0;
}

/*
 * The buffers of the transaction let go of: dirty again if redirty (the
 * commit failed, nothing of it is certain), clean otherwise.
 */
static void
txn_unpin(struct vibefs_cache *c, int redirty)
{
	struct cbuf *b;
	uint32_t i;

	vibefs_mutex_lock(&c->c_lock);
	for (i = 0; i < c->c_tcount; i++) {
		b = find(c, c->c_taddr[i]);
		if (b == NULL)
			continue;
		b->b_flags &= (uint8_t)~B_WRITING;
		if (redirty)
			dirty_add(c, b, c->c_tmask[i]);
	}
	vibefs_cond_broadcast(&c->c_cv);
	vibefs_mutex_unlock(&c->c_lock);
}

/* The images to their places, then the journal is told. */
static int
txn_checkpoint(struct vibefs_cache *c)
{
	uint32_t i;
	int error = 0;

	/* At work on it again: who frees waits for the end. */
	vibefs_mutex_lock(&c->c_lock);
	c->c_stuck = 0;
	vibefs_mutex_unlock(&c->c_lock);
	for (i = 0; i < c->c_tcount && error == 0; i++)
		error = vibefs_fs_write(c->c_fs, c->c_taddr[i], c->c_timg[i]);
	if (error == 0)
		error = vibefs_fs_flush(c->c_fs);
	if (error == 0)
		error = vibefs_journal_applied(c->c_journal);
	if (error != 0) {
		vibefs_mutex_lock(&c->c_lock);
		c->c_stuck = 1;
		vibefs_cond_broadcast(&c->c_cv);
		vibefs_mutex_unlock(&c->c_lock);
		return error;
	}
	vibefs_mutex_lock(&c->c_lock);
	c->c_wepoch += c->c_tcount;
	c->c_st.cs_writes += c->c_tcount;
	vibefs_mutex_unlock(&c->c_lock);
	txn_unpin(c, 0);
	txn_free(c);
	return 0;
}

int
vibefs_cache_has_journal(const struct vibefs_cache *c)
{
	return c->c_journal != NULL;
}

int
vibefs_cache_wants_commit(struct vibefs_cache *c)
{
	unsigned lim;
	int r;

	if (c->c_journal == NULL)
		return 0;
	lim = c->c_maxbufs / 2;
	if (lim > c->c_cap / 4)
		lim = c->c_cap / 4;
	/* The floor must not be above what a quarter of the journal holds. */
	if (lim < 16 && c->c_cap / 4 >= 16)
		lim = 16;
	if (lim == 0)
		lim = 1;
	vibefs_mutex_lock(&c->c_lock);
	r = c->c_ndirty >= lim;
	vibefs_mutex_unlock(&c->c_lock);
	return r;
}

/*
 * Takes the dirty blocks, with the operations held still, as the images
 * of the next transaction (the oldest ones if there are more than the
 * journal holds). Returns 0 with c_tn the number taken (0: nothing was
 * dirty). *more: some are left.
 */
static int
txn_gather(struct vibefs_cache *c, int *more)
{
	struct cbuf *b;
	size_t n, i;
	unsigned s;
	int error = 0;

	*more = 0;
	vibefs_mutex_lock(&c->c_lock);
	n = c->c_ndirty;
	if (n > c->c_cap) {
		n = c->c_cap;
		*more = 1;
	}
	vibefs_mutex_unlock(&c->c_lock);
	if (n == 0)
		return 0;
	/* The operations are held: the dirty blocks do not grow. */
	c->c_taddr = vibefs_os_alloc(n * sizeof(*c->c_taddr));
	c->c_tmask = vibefs_os_alloc(n);
	c->c_timg = vibefs_os_alloc(n * sizeof(*c->c_timg));
	if (c->c_taddr == NULL || c->c_tmask == NULL || c->c_timg == NULL) {
		c->c_tn = (uint32_t)n;
		goto nomem;
	}
	memset(c->c_timg, 0, n * sizeof(*c->c_timg));
	c->c_tn = (uint32_t)n;
	for (i = 0; i < n; i++) {
		c->c_timg[i] = vibefs_os_alloc(VIBEFS_META_SIZE);
		if (c->c_timg[i] == NULL)
			goto nomem;
	}
	vibefs_mutex_lock(&c->c_lock);
	i = 0;
	for (b = c->c_dhead; b != NULL && i < n; b = b->b_dnext)
		c->c_taddr[i++] = b->b_addr;
	n = i;
	sort_addrs(c->c_taddr, n);
	for (i = 0; i < n; i++) {
		b = find(c, c->c_taddr[i]);
		c->c_tmask[i] = b->b_dirty;
		if (b->b_kind == KIND_HDR) {
			struct vibefs_hdr *h = (struct vibefs_hdr *)
			    (void *)b->b_u->raw;

			vibefs_le64_set(&h->h_version,
			    vibefs_le64_get(&h->h_version) + 1);
			vibefs_hdr_seal(b->b_u->raw, c->c_fs->fs_seed);
		} else {
			for (s = 0; s < NSLOTS; s++) {
				if (!(c->c_tmask[i] & (1u << s)))
					continue;
				vibefs_le64_set(&b->b_u->ino[s].i_version,
				    vibefs_le64_get(
				    &b->b_u->ino[s].i_version) + 1);
				vibefs_inode_seal(&b->b_u->ino[s],
				    c->c_fs->fs_seed);
			}
		}
		memcpy(c->c_timg[i], b->b_u->raw, VIBEFS_META_SIZE);
		dirty_remove(c, b);
		b->b_flags |= B_WRITING;
	}
	/*
	 * From here the blocks of the transaction are on their way to the
	 * disks: a run allocated before this point is no longer "fresh"
	 * (nothing written since it was allocated), and the allocator must
	 * not give it back at once, with the old owner still in the images
	 * (R09). The operations are held still, so this is exact.
	 */
	c->c_wepoch += n;
	vibefs_mutex_unlock(&c->c_lock);
	c->c_tcount = (uint32_t)n;
	return error;
nomem:
	/* Nothing was pinned yet: only the memory goes back. */
	txn_free(c);
	return ENOMEM;
}

/* A commit did not get to its record. */
static void
commit_lost(struct vibefs_cache *c)
{
	vibefs_mutex_lock(&c->c_lock);
	if (c->c_strict)
		c->c_dead = 1;
	vibefs_mutex_unlock(&c->c_lock);
}

static int
cache_dead(struct vibefs_cache *c)
{
	int dead;

	vibefs_mutex_lock(&c->c_lock);
	dead = c->c_dead;
	vibefs_mutex_unlock(&c->c_lock);
	return dead;
}

void
vibefs_cache_strict(struct vibefs_cache *c, int on)
{
	vibefs_mutex_lock(&c->c_lock);
	c->c_strict = on;
	vibefs_mutex_unlock(&c->c_lock);
}

void
vibefs_cache_abort(struct vibefs_cache *c)
{
	vibefs_mutex_lock(&c->c_lock);
	c->c_dead = 1;
	vibefs_mutex_unlock(&c->c_lock);
}

static int
sync_journal(struct vibefs_cache *c)
{
	uint64_t seq = 0;
	int error, first = 0, more;

	vibefs_mutex_lock(&c->c_flush);
	do {
		if (cache_dead(c)) {
			first = EIO;
			break;
		}
		/* A transaction whose places failed is finished first. */
		if (c->c_tcount != 0) {
			first = txn_checkpoint(c);
			if (first != 0)
				break;
		}
		if (c->c_quiesce != NULL)
			c->c_quiesce(c->c_qarg);
		vibefs_mutex_lock(&c->c_lock);
		seq = ++c->c_sync_seq;
		vibefs_mutex_unlock(&c->c_lock);
		/* What can join this transaction, while all is still. */
		if (c->c_prepare != NULL &&
		    c->c_prepare(c->c_prepare_arg, seq) != 0)
			c->c_cleared = 1;
		error = txn_gather(c, &more);
		/*
		 * Bits of a commit that failed are still to be written, and
		 * a split now could put them on the disk ahead of the change
		 * that dropped the blocks: no more is written.
		 */
		if (error == 0 && more && c->c_cleared) {
			vibefs_os_log(VIBEFS_LOG_ERR, "freed blocks of a "
			    "failed commit do not fit in one transaction: "
			    "nothing more is written");
			vibefs_mutex_lock(&c->c_lock);
			c->c_dead = 1;
			vibefs_mutex_unlock(&c->c_lock);
		}
		if (c->c_resume != NULL)
			c->c_resume(c->c_qarg);
		if (error != 0) {
			commit_lost(c);
			first = error;
			break;
		}
		if (more && !c->c_warned) {
			c->c_warned = 1;
			vibefs_os_log(VIBEFS_LOG_WARN, "more blocks dirty than "
			    "the journal holds (%u): the commits are split",
			    c->c_cap);
		}
		if (c->c_tcount == 0) {
			/* Nothing to commit: the data still goes to disk. */
			first = vibefs_fs_flush(c->c_fs);
			if (first != 0)
				commit_lost(c);
			break;
		}
		/* Aborted while this one was gathered. */
		if (cache_dead(c)) {
			txn_unpin(c, 1);
			txn_free(c);
			first = EIO;
			break;
		}
		/* Ordered: what the blocks point to is on the disks first. */
		error = vibefs_fs_flush(c->c_fs);
		if (error == 0)
			error = vibefs_journal_commit(c->c_journal, c->c_tcount,
			    c->c_taddr, (const uint8_t *const *)c->c_timg);
		if (error != 0) {
			commit_lost(c);
			txn_unpin(c, 1);
			txn_free(c);
			first = error;
			break;
		}
		vibefs_mutex_lock(&c->c_lock);
		c->c_wepoch += c->c_tcount;
		vibefs_mutex_unlock(&c->c_lock);
		/* The bits are in the journal: replay takes them there. */
		c->c_cleared = 0;
		first = txn_checkpoint(c);
	} while (first == 0 && more);
	vibefs_mutex_unlock(&c->c_flush);
	/* Told with no lock held: the listener may use the cache. */
	if (first == 0 && c->c_synced != NULL)
		c->c_synced(c->c_synced_arg, seq);
	return first;
}
