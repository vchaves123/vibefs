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
#include "vibefs_journal.h"
#include "vibefs_meta.h"
#include "vibefs_uuid.h"
#include "vibefs_os.h"

/* Blocks moved to or from the log in one request. */
#define STAGE_BLOCKS	64

struct vibefs_journal {
	struct vibefs_fs *j_fs;
	vibefs_baddr_t	j_base;		/* block 0 of the log */
	uint64_t	j_size;		/* blocks, the superblock included */
	uint64_t	j_last;		/* last transaction applied */
	int		j_open_txn;	/* committed, not yet applied */
	uint64_t	j_txn_seq;
	uint8_t		*j_stage;	/* STAGE_BLOCKS blocks */
};

/* A block of the log with its own checksum. */
static void
jseal(struct vibefs_fs *fs, void *blk)
{
	struct vibefs_jhdr *h = blk;

	vibefs_le32_set(&h->jh_crc, vibefs_meta_crc(fs->fs_seed, blk,
	    VIBEFS_META_SIZE, VIBEFS_CRC_OFF));
}

static int
jcheck(const struct vibefs_fs *fs, const void *blk, uint32_t magic)
{
	const struct vibefs_jhdr *h = blk;

	if (vibefs_le32_get(&h->jh_magic) != magic)
		return 0;
	if (vibefs_le32_get(&h->jh_crc) != vibefs_meta_crc(fs->fs_seed, blk,
	    VIBEFS_META_SIZE, VIBEFS_CRC_OFF))
		return 0;
	return vibefs_uuid_equal(&h->jh_meta, &fs->fs_meta);
}

void
vibefs_journal_mkfs_sb(void *buf, uint64_t blocks, const vibefs_uuid_t *meta)
{
	struct vibefs_jhdr *h = buf;

	memset(buf, 0, VIBEFS_META_SIZE);
	vibefs_le32_set(&h->jh_magic, VIBEFS_MAGIC_JSB);
	vibefs_le64_set(&h->jh_seq, 0);
	vibefs_le64_set(&h->jh_size, blocks);
	vibefs_le32_set(&h->jh_version, VIBEFS_JVERSION);
	h->jh_meta = *meta;
	vibefs_le32_set(&h->jh_crc, vibefs_meta_crc(
	    vibefs_meta_crc_seed(meta), buf, VIBEFS_META_SIZE, VIBEFS_CRC_OFF));
}

int
vibefs_journal_open(struct vibefs_fs *fs, struct vibefs_journal **jp)
{
	struct vibefs_journal *j;
	struct vibefs_inode *ino;
	struct vibefs_sysfile_block *tab;
	struct vibefs_jhdr *h;
	vibefs_baddr_t addr, base;
	uint32_t contig;
	vibefs_ino_t lino;
	uint64_t size;
	void *blk;
	int error, chk;

	*jp = NULL;
	if (!(vibefs_le64_get(&fs->fs_sb.sb_incompat) & VIBEFS_INCOMPAT_LOG))
		return ENOENT;
	blk = vibefs_os_alloc(VIBEFS_META_SIZE);
	ino = vibefs_os_alloc(sizeof(*ino));
	if (blk == NULL || ino == NULL) {
		error = ENOMEM;
		goto out;
	}
	/* The log table: entry 0. */
	error = vibefs_fs_read_inode(fs, vibefs_le64_get(&fs->fs_sb.sb_logs),
	    ino, &chk);
	if (error == 0 && chk != VIBEFS_CHK_OK)
		error = EBADMSG;
	if (error == 0)
		error = vibefs_fs_bmap(fs, ino, 0, &addr, NULL);
	if (error == 0)
		error = vibefs_fs_read(fs, addr, blk);
	if (error != 0)
		goto out;
	tab = blk;
	if (vibefs_hdr_check(tab, fs->fs_seed, VIBEFS_MAGIC_SYSFILE, addr,
	    &fs->fs_meta) != VIBEFS_CHK_OK ||
	    vibefs_le16_get(&tab->sf_hdr.h_type) != VIBEFS_T_LOGS) {
		error = EBADMSG;
		goto out;
	}
	lino = vibefs_le64_get(&tab->sf_u.log[0].l_ino);
	size = vibefs_le64_get(&tab->sf_u.log[0].l_size);
	/* The log sizes what is allocated to replay it. */
	if (lino != VIBEFS_SINO_JOURNAL || size < 8 ||
	    size > VIBEFS_LOG_MAX / VIBEFS_META_SIZE) {
		error = EBADMSG;
		goto out;
	}
	error = vibefs_fs_read_inode(fs, lino, ino, &chk);
	if (error == 0 && chk != VIBEFS_CHK_OK)
		error = EBADMSG;
	if (error == 0)
		error = vibefs_fs_bmap(fs, ino, 0, &base, &contig);
	if (error != 0)
		goto out;
	if (contig < size || vibefs_baddr_region(base) != 0 ||
	    vibefs_baddr_block(base) > vibefs_fs_region_size(fs, 0) ||
	    size > vibefs_fs_region_size(fs, 0) - vibefs_baddr_block(base)) {
		error = EBADMSG;
		goto out;
	}
	error = vibefs_fs_read(fs, base, blk);
	if (error != 0)
		goto out;
	h = blk;
	if (!jcheck(fs, blk, VIBEFS_MAGIC_JSB)) {
		error = EBADMSG;
		goto out;
	}
	/* A whole superblock of another version: not damage. */
	if (vibefs_le32_get(&h->jh_version) != VIBEFS_JVERSION) {
		error = ENOTSUP;
		goto out;
	}
	if (vibefs_le64_get(&h->jh_size) != size) {
		error = EBADMSG;
		goto out;
	}
	j = vibefs_os_alloc(sizeof(*j));
	if (j == NULL) {
		error = ENOMEM;
		goto out;
	}
	j->j_stage = vibefs_os_alloc((size_t)STAGE_BLOCKS * VIBEFS_META_SIZE);
	if (j->j_stage == NULL) {
		vibefs_os_free(j, sizeof(*j));
		error = ENOMEM;
		goto out;
	}
	j->j_fs = fs;
	j->j_base = base;
	j->j_size = size;
	j->j_last = vibefs_le64_get(&h->jh_seq);
	*jp = j;
	error = 0;
out:
	/* ENOENT means only "no LOG feature", which was ruled out above. */
	if (error == ENOENT)
		error = EBADMSG;
	if (blk != NULL)
		vibefs_os_free(blk, VIBEFS_META_SIZE);
	if (ino != NULL)
		vibefs_os_free(ino, sizeof(*ino));
	return error;
}

void
vibefs_journal_close(struct vibefs_journal *j)
{
	if (j == NULL)
		return;
	vibefs_os_free(j->j_stage, (size_t)STAGE_BLOCKS * VIBEFS_META_SIZE);
	vibefs_os_free(j, sizeof(*j));
}

/* Blocks a transaction of n images takes after the superblock. */
static uint64_t
txn_blocks(uint32_t n)
{
	return (uint64_t)(n + VIBEFS_JADDRS_PER_BLOCK - 1) /
	    VIBEFS_JADDRS_PER_BLOCK + n + 1;
}

uint32_t
vibefs_journal_capacity(const struct vibefs_journal *j)
{
	uint64_t room = j->j_size - 1;	/* after the superblock */
	uint64_t n;

	/* n + ceil(n / per) + 1 <= room */
	n = (room - 1) * VIBEFS_JADDRS_PER_BLOCK /
	    (VIBEFS_JADDRS_PER_BLOCK + 1);
	while (n > 0 && txn_blocks((uint32_t)n) > room)
		n--;
	return n > UINT32_MAX / 2 ? UINT32_MAX / 2 : (uint32_t)n;
}

uint64_t
vibefs_journal_size(const struct vibefs_journal *j)
{
	return j->j_size;
}

uint64_t
vibefs_journal_last(const struct vibefs_journal *j)
{
	return j->j_last;
}

vibefs_baddr_t
vibefs_journal_base(const struct vibefs_journal *j)
{
	return j->j_base;
}

/* A writer that streams blocks to the log in requests of STAGE_BLOCKS. */
struct jw {
	struct vibefs_journal *w_j;
	uint64_t	w_pos;		/* next block, after the superblock */
	unsigned	w_fill;
	uint32_t	w_crc;		/* chain, raw register */
};

static int
jw_flush(struct jw *w)
{
	int error = 0;

	if (w->w_fill == 0)
		return 0;
	error = vibefs_fs_write_run(w->w_j->j_fs, w->w_j->j_base + 1 +
	    (w->w_pos - w->w_fill), w->w_fill, w->w_j->j_stage);
	w->w_fill = 0;
	return error;
}

/* Appends one block; with chain, it enters the checksum of the chain. */
static int
jw_put(struct jw *w, const void *blk, int chain)
{
	if (chain)
		w->w_crc = vibefs_crc32c_update(w->w_crc, blk, VIBEFS_META_SIZE);
	memcpy(w->w_j->j_stage + (size_t)w->w_fill * VIBEFS_META_SIZE, blk,
	    VIBEFS_META_SIZE);
	w->w_fill++;
	w->w_pos++;
	return w->w_fill == STAGE_BLOCKS ? jw_flush(w) : 0;
}

int
vibefs_journal_commit(struct vibefs_journal *j, uint32_t n,
    const vibefs_baddr_t *addrs, const uint8_t *const *images)
{
	struct vibefs_fs *fs = j->j_fs;
	struct jw w;
	struct vibefs_jhdr *h;
	uint8_t *blk;
	uint64_t seq = j->j_last + 1;
	uint32_t nd, i, k, m;
	int error;

	if (n == 0)
		return EINVAL;
	if (n > vibefs_journal_capacity(j))
		return E2BIG;
	if (j->j_open_txn)
		return EBUSY;
	nd = (n + VIBEFS_JADDRS_PER_BLOCK - 1) / VIBEFS_JADDRS_PER_BLOCK;
	blk = vibefs_os_alloc(VIBEFS_META_SIZE);
	if (blk == NULL)
		return ENOMEM;
	w.w_j = j;
	w.w_pos = 0;
	w.w_fill = 0;
	w.w_crc = vibefs_meta_crc_seed(&fs->fs_meta);

	/* Descriptors, then images, then the commit block. */
	for (k = 0; k < nd; k++) {
		memset(blk, 0, VIBEFS_META_SIZE);
		h = (struct vibefs_jhdr *)(void *)blk;
		vibefs_le32_set(&h->jh_magic, VIBEFS_MAGIC_JTX);
		vibefs_le64_set(&h->jh_seq, seq);
		vibefs_le32_set(&h->jh_count, n);
		vibefs_le32_set(&h->jh_ndesc, nd);
		h->jh_meta = fs->fs_meta;
		m = n - k * (uint32_t)VIBEFS_JADDRS_PER_BLOCK;
		if (m > VIBEFS_JADDRS_PER_BLOCK)
			m = VIBEFS_JADDRS_PER_BLOCK;
		for (i = 0; i < m; i++)
			vibefs_le64_set((vibefs_le64_t *)(void *)(blk +
			    VIBEFS_JHDR_SIZE + (size_t)i * 8),
			    addrs[k * VIBEFS_JADDRS_PER_BLOCK + i]);
		jseal(fs, blk);
		error = jw_put(&w, blk, 1);
		if (error != 0)
			goto out;
	}
	for (i = 0; i < n; i++) {
		error = jw_put(&w, images[i], 1);
		if (error != 0)
			goto out;
	}
	memset(blk, 0, VIBEFS_META_SIZE);
	h = (struct vibefs_jhdr *)(void *)blk;
	vibefs_le32_set(&h->jh_magic, VIBEFS_MAGIC_JCM);
	vibefs_le64_set(&h->jh_seq, seq);
	vibefs_le32_set(&h->jh_count, n);
	vibefs_le32_set(&h->jh_ndesc, nd);
	vibefs_le32_set(&h->jh_chain, ~w.w_crc);
	h->jh_meta = fs->fs_meta;
	jseal(fs, blk);
	error = jw_put(&w, blk, 0);
	if (error == 0)
		error = jw_flush(&w);
	if (error == 0)
		error = vibefs_fs_flush(fs);
	if (error == 0) {
		j->j_open_txn = 1;
		j->j_txn_seq = seq;
	}
out:
	vibefs_os_free(blk, VIBEFS_META_SIZE);
	return error;
}

static int
sb_write(struct vibefs_journal *j, uint64_t seq)
{
	struct vibefs_fs *fs = j->j_fs;
	void *blk;
	struct vibefs_jhdr *h;
	int error;

	blk = vibefs_os_alloc(VIBEFS_META_SIZE);
	if (blk == NULL)
		return ENOMEM;
	vibefs_journal_mkfs_sb(blk, j->j_size, &fs->fs_meta);
	h = blk;
	vibefs_le64_set(&h->jh_seq, seq);
	jseal(fs, blk);
	error = vibefs_fs_write_plain(fs, j->j_base, blk);
	if (error == 0)
		error = vibefs_fs_flush(fs);
	vibefs_os_free(blk, VIBEFS_META_SIZE);
	return error;
}

int
vibefs_journal_applied(struct vibefs_journal *j)
{
	int error;

	if (!j->j_open_txn)
		return EINVAL;
	error = sb_write(j, j->j_txn_seq);
	if (error == 0) {
		j->j_last = j->j_txn_seq;
		j->j_open_txn = 0;
	}
	return error;
}

/*
 * Reads and checks the transaction after the last applied one. On 1
 * with apply == NULL it only says it is whole; otherwise each image is
 * handed to apply(arg, addr, image), in order.
 */
static int
txn_read(struct vibefs_journal *j, int *whole, uint64_t *seqp, uint32_t *countp,
    int (*apply)(void *, vibefs_baddr_t, const void *), void *arg)
{
	struct vibefs_fs *fs = j->j_fs;
	struct vibefs_jhdr *h;
	vibefs_baddr_t *addrs = NULL;
	uint8_t *blk, *cm;
	uint64_t seq = j->j_last + 1, total;
	uint32_t n, nd, k, i, m, crc, done;
	int error = 0, pass;

	*whole = 0;
	blk = vibefs_os_alloc(2 * (size_t)VIBEFS_META_SIZE);
	if (blk == NULL)
		return ENOMEM;
	cm = blk + VIBEFS_META_SIZE;
	h = (struct vibefs_jhdr *)(void *)blk;

	error = vibefs_fs_read(fs, j->j_base + 1, blk);
	if (error != 0 || !jcheck(fs, blk, VIBEFS_MAGIC_JTX) ||
	    vibefs_le64_get(&h->jh_seq) != seq)
		goto out;
	n = vibefs_le32_get(&h->jh_count);
	nd = vibefs_le32_get(&h->jh_ndesc);
	if (n == 0 || n > vibefs_journal_capacity(j) ||
	    nd != (n + VIBEFS_JADDRS_PER_BLOCK - 1) / VIBEFS_JADDRS_PER_BLOCK)
		goto out;
	total = txn_blocks(n);
	addrs = vibefs_os_alloc((size_t)n * sizeof(*addrs));
	if (addrs == NULL) {
		error = ENOMEM;
		goto out;
	}

	/* Pass 0: descriptors, chain checksum, commit. Pass 1: apply. */
	for (pass = 0; pass < (apply != NULL ? 2 : 1); pass++) {
		crc = vibefs_meta_crc_seed(&fs->fs_meta);
		for (k = 0; k < nd; k++) {
			error = vibefs_fs_read(fs, j->j_base + 1 + k, blk);
			if (error != 0)
				goto out;
			if (!jcheck(fs, blk, VIBEFS_MAGIC_JTX) ||
			    vibefs_le64_get(&h->jh_seq) != seq ||
			    vibefs_le32_get(&h->jh_count) != n ||
			    vibefs_le32_get(&h->jh_ndesc) != nd) {
				error = 0;
				goto out;
			}
			crc = vibefs_crc32c_update(crc, blk, VIBEFS_META_SIZE);
			m = n - k * (uint32_t)VIBEFS_JADDRS_PER_BLOCK;
			if (m > VIBEFS_JADDRS_PER_BLOCK)
				m = VIBEFS_JADDRS_PER_BLOCK;
			for (i = 0; i < m; i++)
				addrs[k * VIBEFS_JADDRS_PER_BLOCK + i] =
				    vibefs_le64_get((const vibefs_le64_t *)
				    (const void *)(blk + VIBEFS_JHDR_SIZE +
				    (size_t)i * 8));
		}
		for (done = 0; done < n;) {
			m = n - done > STAGE_BLOCKS ? STAGE_BLOCKS : n - done;
			error = vibefs_fs_read_run(fs, j->j_base + 1 + nd +
			    done, m, j->j_stage);
			if (error != 0)
				goto out;
			if (pass == 0)
				crc = vibefs_crc32c_update(crc, j->j_stage,
				    (size_t)m * VIBEFS_META_SIZE);
			else
				for (i = 0; i < m && error == 0; i++)
					error = apply(arg, addrs[done + i],
					    j->j_stage +
					    (size_t)i * VIBEFS_META_SIZE);
			if (error != 0)
				goto out;
			done += m;
		}
		if (pass == 0) {
			error = vibefs_fs_read(fs, j->j_base + total, cm);
			if (error != 0)
				goto out;
			h = (struct vibefs_jhdr *)(void *)cm;
			if (!jcheck(fs, cm, VIBEFS_MAGIC_JCM) ||
			    vibefs_le64_get(&h->jh_seq) != seq ||
			    vibefs_le32_get(&h->jh_count) != n ||
			    vibefs_le32_get(&h->jh_chain) != ~crc) {
				error = 0;
				goto out;
			}
			h = (struct vibefs_jhdr *)(void *)blk;
			*whole = 1;
		}
	}
	*seqp = seq;
	*countp = n;
out:
	if (addrs != NULL)
		vibefs_os_free(addrs, (size_t)n * sizeof(*addrs));
	vibefs_os_free(blk, 2 * (size_t)VIBEFS_META_SIZE);
	return error;
}

int
vibefs_journal_pending(struct vibefs_journal *j, int *pending, uint64_t *seq,
    uint32_t *count)
{
	uint64_t s = 0;
	uint32_t c = 0;
	int error, whole;

	error = txn_read(j, &whole, &s, &c, NULL, NULL);
	*pending = error == 0 && whole;
	if (seq != NULL)
		*seq = s;
	if (count != NULL)
		*count = c;
	return error;
}

static int
apply_image(void *arg, vibefs_baddr_t addr, const void *img)
{
	return vibefs_fs_write(arg, addr, img);
}

int
vibefs_journal_replay(struct vibefs_journal *j, uint32_t *count)
{
	uint64_t seq = 0;
	uint32_t n = 0;
	int error, whole;

	if (count != NULL)
		*count = 0;
	error = txn_read(j, &whole, &seq, &n, apply_image, j->j_fs);
	if (error != 0 || !whole)
		return error;
	error = vibefs_fs_flush(j->j_fs);
	if (error == 0)
		error = sb_write(j, seq);
	if (error == 0) {
		j->j_last = seq;
		j->j_open_txn = 0;
		if (count != NULL)
			*count = n;
	}
	return error;
}
