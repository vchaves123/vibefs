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
 * See vibefs_crit.h for the rules. No lock of its own: the description
 * is read-only after vibefs_crit_init, and the callers that write
 * (the cache's writer, which writes a block at a time, and the repair at
 * mount, which runs before the cache starts) never write the same
 * critical block at once. A read that meets a write in progress sees
 * either the old block, the new one, or a block that fails its checks on
 * one copy, and in every case the other copy is whole.
 */

#include "vibefs_crit.h"
#include "vibefs_fsread.h"
#include "vibefs_imap.h"
#include "vibefs_label.h"
#include "vibefs_meta.h"
#include "vibefs_os.h"

/* What a vector system file looks like, by VIBEFS_CRIT_RMAP and _DEVS. */
static const struct {
	const char	*name;
	uint16_t	type;
	uint16_t	entsize;
	uint16_t	perblock;
	unsigned	kind;
} files[VIBEFS_CRIT_NFILES] = {
	{ "region map", VIBEFS_T_REGION_MAP, sizeof(struct vibefs_rmap_entry),
	  VIBEFS_RMAP_PER_BLOCK, VIBEFS_CRIT_K_RMAP },
	{ "device table", VIBEFS_T_DEVICES, sizeof(struct vibefs_dev_entry),
	  VIBEFS_DEVS_PER_BLOCK, VIBEFS_CRIT_K_DEVS },
	{ "inode map index", VIBEFS_T_IMAP_INDEX,
	  sizeof(struct vibefs_imap_idx), VIBEFS_IMAP_IDX_PER_BLOCK,
	  VIBEFS_CRIT_K_IMAP },
};

const char *
vibefs_crit_kind_str(unsigned kind)
{
	switch (kind) {
	case VIBEFS_CRIT_K_INODES:
		return "system inodes";
	case VIBEFS_CRIT_K_RMAP:
		return "region map";
	case VIBEFS_CRIT_K_DEVS:
		return "device table";
	case VIBEFS_CRIT_K_IMAP:
		return "inode map index";
	default:
		return "unknown";
	}
}

const char *
vibefs_crit_state_str(int state)
{
	switch (state) {
	case VIBEFS_CRIT_OK:
		return "ok";
	case VIBEFS_CRIT_DIFF:
		return "differ";
	case VIBEFS_CRIT_BAD0:
		return "primary_bad";
	case VIBEFS_CRIT_BAD1:
		return "second_bad";
	case VIBEFS_CRIT_LOST:
		return "lost";
	case VIBEFS_CRIT_MIXED:
		return "mixed";
	default:
		return "unknown";
	}
}

uint32_t
vibefs_crit_count(const struct vibefs_fs *fs)
{
	return fs->fs_crit.cr_on ? fs->fs_crit.cr_blocks : 0;
}

/* The block of a system file at block fb of the file. */
static int
file_addr(const struct vibefs_crit_file *f, uint32_t fb, vibefs_baddr_t *addr)
{
	unsigned i;

	for (i = 0; i < f->cf_next; i++) {
		const struct vibefs_crit_ext *e = &f->cf_ext[i];

		if (fb >= e->ce_off && fb - e->ce_off < e->ce_len) {
			*addr = e->ce_addr + (fb - e->ce_off);
			return 0;
		}
	}
	return ENOENT;
}

int
vibefs_crit_get(const struct vibefs_fs *fs, uint32_t i,
    struct vibefs_crit_blk *cb)
{
	const struct vibefs_crit *c = &fs->fs_crit;
	unsigned k;

	if (!c->cr_on || i >= c->cr_blocks)
		return EINVAL;
	cb->cb_mirror = i;
	if (i < VIBEFS_SINO_BLOCKS) {
		cb->cb_kind = VIBEFS_CRIT_K_INODES;
		cb->cb_index = i;
		cb->cb_addr = c->cr_ino_addr + i;
		return 0;
	}
	i -= VIBEFS_SINO_BLOCKS;
	for (k = 0; k < VIBEFS_CRIT_NFILES; k++) {
		if (i < c->cr_file[k].cf_nblocks) {
			cb->cb_kind = files[k].kind;
			cb->cb_index = i;
			return file_addr(&c->cr_file[k], i, &cb->cb_addr) == 0 ?
			    0 : EINVAL;
		}
		i -= c->cr_file[k].cf_nblocks;
	}
	return EINVAL;
}

/* Is addr a critical block? Fills in *cb if so. */
static int
crit_find(const struct vibefs_crit *c, vibefs_baddr_t addr,
    struct vibefs_crit_blk *cb)
{
	uint32_t base = VIBEFS_SINO_BLOCKS;
	unsigned k, i;

	if (addr >= c->cr_ino_addr &&
	    addr - c->cr_ino_addr < VIBEFS_SINO_BLOCKS) {
		cb->cb_kind = VIBEFS_CRIT_K_INODES;
		cb->cb_index = (uint32_t)(addr - c->cr_ino_addr);
		cb->cb_mirror = cb->cb_index;
		cb->cb_addr = addr;
		return 1;
	}
	for (k = 0; k < VIBEFS_CRIT_NFILES; k++) {
		const struct vibefs_crit_file *f = &c->cr_file[k];

		for (i = 0; i < f->cf_next; i++) {
			const struct vibefs_crit_ext *e = &f->cf_ext[i];
			uint64_t fb;

			if (addr < e->ce_addr || addr - e->ce_addr >= e->ce_len)
				continue;
			fb = e->ce_off + (addr - e->ce_addr);
			cb->cb_kind = files[k].kind;
			cb->cb_index = (uint32_t)fb;
			cb->cb_mirror = base + (uint32_t)fb;
			cb->cb_addr = addr;
			return 1;
		}
		base += f->cf_nblocks;
	}
	return 0;
}

/*
 * Does unit u of a block read from a copy pass its checks? Gives the
 * version in *ver if it does. For header blocks the type, owner and
 * position in the file must be right too, not only the checksum.
 */
static int
unit_check(const struct vibefs_fs *fs, const struct vibefs_crit_blk *cb,
    const uint8_t *raw, unsigned u, uint64_t *ver)
{
	const struct vibefs_crit_file *f;
	const struct vibefs_sysfile_block *sf;
	const struct vibefs_hdr_sysfile *hs;
	unsigned k;
	int chk;

	if (cb->cb_kind == VIBEFS_CRIT_K_INODES) {
		const struct vibefs_inode *ino =
		    (const struct vibefs_inode *)(const void *)raw + u;

		chk = vibefs_inode_check(ino, fs->fs_seed,
		    (vibefs_ino_t)cb->cb_index * VIBEFS_INODES_PER_BLOCK + u);
		if (chk == VIBEFS_CHK_OK)
			*ver = vibefs_le64_get(&ino->i_version);
		return chk;
	}
	for (k = 0; k < VIBEFS_CRIT_NFILES - 1; k++)
		if (files[k].kind == cb->cb_kind)
			break;
	f = &fs->fs_crit.cr_file[k];
	sf = (const struct vibefs_sysfile_block *)(const void *)raw;
	chk = vibefs_hdr_check(raw, fs->fs_seed, VIBEFS_MAGIC_SYSFILE,
	    cb->cb_addr, &fs->fs_meta);
	if (chk != VIBEFS_CHK_OK)
		return chk;
	hs = (const struct vibefs_hdr_sysfile *)sf->sf_hdr.h_specific;
	if (vibefs_le64_get(&sf->sf_hdr.h_owner) != f->cf_ino ||
	    vibefs_le16_get(&sf->sf_hdr.h_type) != files[k].type ||
	    vibefs_le32_get(&hs->hs_first) != (uint64_t)cb->cb_index *
	    files[k].perblock ||
	    vibefs_le16_get(&hs->hs_entsize) != files[k].entsize ||
	    vibefs_le16_get(&hs->hs_perblock) != files[k].perblock)
		return VIBEFS_CHK_FIELD;
	*ver = vibefs_le64_get(&sf->sf_hdr.h_version);
	return VIBEFS_CHK_OK;
}

static size_t
unit_size(const struct vibefs_crit_look *l)
{
	return VIBEFS_META_SIZE / l->cl_nunits;
}

/* The lock held, or the file system closed to writers. */
static void
look_nl(struct vibefs_fs *fs, const struct vibefs_crit_blk *cb,
    struct vibefs_crit_look *l)
{
	const struct vibefs_crit *c = &fs->fs_crit;
	size_t us;
	unsigned u, k;
	int ok[2];

	memset(l, 0, sizeof(*l));
	l->cl_nunits = cb->cb_kind == VIBEFS_CRIT_K_INODES ? VIBEFS_CRIT_UNITS : 1;
	us = unit_size(l);
	l->cl_err[0] = vibefs_fs_read_plain(fs, cb->cb_addr, l->cl_raw[0]);
	l->cl_err[1] = vibefs_fs_disk_read(fs, c->cr_dev,
	    c->cr_pos + cb->cb_mirror, l->cl_raw[1]);
	for (u = 0; u < l->cl_nunits; u++) {
		for (k = 0; k < 2; k++) {
			if (l->cl_err[k] != 0) {
				l->cl_chk[k][u] = -1;
				ok[k] = 0;
				continue;
			}
			l->cl_chk[k][u] = unit_check(fs, cb, l->cl_raw[k], u,
			    &l->cl_ver[k][u]);
			ok[k] = l->cl_chk[k][u] == VIBEFS_CHK_OK;
		}
		if (ok[0] && ok[1]) {
			l->cl_win[u] = l->cl_ver[1][u] > l->cl_ver[0][u];
			l->cl_state[u] = memcmp(l->cl_raw[0] + u * us,
			    l->cl_raw[1] + u * us, us) == 0 ? VIBEFS_CRIT_OK :
			    VIBEFS_CRIT_DIFF;
		} else if (ok[0]) {
			l->cl_win[u] = 0;
			l->cl_state[u] = VIBEFS_CRIT_BAD1;
		} else if (ok[1]) {
			l->cl_win[u] = 1;
			l->cl_state[u] = VIBEFS_CRIT_BAD0;
		} else {
			/* Nothing good: hand out what could be read. */
			l->cl_win[u] = l->cl_err[0] == 0 ? 0 : 1;
			l->cl_state[u] = VIBEFS_CRIT_LOST;
		}
		if (l->cl_err[l->cl_win[u]] == 0)
			memcpy(l->cl_best + u * us,
			    l->cl_raw[l->cl_win[u]] + u * us, us);
	}
}

void
vibefs_crit_look(struct vibefs_fs *fs, const struct vibefs_crit_blk *cb,
    struct vibefs_crit_look *l)
{
	vibefs_rwlock_rdlock(&fs->fs_crit.cr_lock);
	look_nl(fs, cb, l);
	vibefs_rwlock_unlock(&fs->fs_crit.cr_lock);
}

int
vibefs_crit_state(const struct vibefs_crit_look *l)
{
	int state = VIBEFS_CRIT_OK;
	unsigned u;

	for (u = 0; u < l->cl_nunits; u++) {
		if (l->cl_state[u] == VIBEFS_CRIT_LOST)
			return VIBEFS_CRIT_LOST;
		if (l->cl_state[u] == VIBEFS_CRIT_OK || l->cl_state[u] == state)
			continue;
		state = state == VIBEFS_CRIT_OK ? l->cl_state[u] :
		    VIBEFS_CRIT_MIXED;
	}
	return state;
}

void
vibefs_crit_why(const struct vibefs_crit_look *l, int c, unsigned u, char *buf,
    size_t len)
{
	if (l->cl_err[c] != 0)
		snprintf(buf, len, "cannot be read (errno %d)", l->cl_err[c]);
	else
		snprintf(buf, len, "%s", vibefs_chk_str(l->cl_chk[c][u]));
}

int
vibefs_crit_read(struct vibefs_fs *fs, vibefs_baddr_t addr, void *buf,
    int *handled)
{
	struct vibefs_crit_blk cb;
	struct vibefs_crit_look *l;
	int error = 0;

	*handled = 0;
	vibefs_rwlock_rdlock(&fs->fs_crit.cr_lock);
	if (!fs->fs_crit.cr_on || !crit_find(&fs->fs_crit, addr, &cb)) {
		vibefs_rwlock_unlock(&fs->fs_crit.cr_lock);
		return 0;
	}
	*handled = 1;
	l = vibefs_os_alloc(sizeof(*l));
	if (l == NULL) {
		vibefs_rwlock_unlock(&fs->fs_crit.cr_lock);
		return ENOMEM;
	}
	look_nl(fs, &cb, l);
	vibefs_rwlock_unlock(&fs->fs_crit.cr_lock);
	if (l->cl_err[0] != 0 && l->cl_err[1] != 0)
		error = l->cl_err[0] != ENXIO ? l->cl_err[0] : l->cl_err[1];
	else
		memcpy(buf, l->cl_best, VIBEFS_META_SIZE);
	vibefs_os_free(l, sizeof(*l));
	return error;
}

int
vibefs_crit_write(struct vibefs_fs *fs, vibefs_baddr_t addr, const void *buf,
    int *handled)
{
	const struct vibefs_crit *c = &fs->fs_crit;
	struct vibefs_crit_blk cb;
	int error;

	*handled = 0;
	vibefs_rwlock_rdlock(&fs->fs_crit.cr_lock);
	if (!c->cr_on || !crit_find(c, addr, &cb)) {
		vibefs_rwlock_unlock(&fs->fs_crit.cr_lock);
		return 0;
	}
	*handled = 1;
	/*
	 * Primary, flush, second copy, flush. A copy that cannot be reached
	 * is an error: a block written once is not a critical block that
	 * survives.
	 */
	if (!vibefs_fs_disk_present(fs, c->cr_dev))
		error = ENXIO;
	else
		error = vibefs_fs_write_plain(fs, addr, buf);
	if (error == 0)
		error = vibefs_fs_flush_block(fs, addr);
	if (error == 0)
		error = vibefs_fs_disk_write(fs, c->cr_dev,
		    c->cr_pos + cb.cb_mirror, buf);
	if (error == 0)
		error = vibefs_fs_disk_flush(fs, c->cr_dev);
	vibefs_rwlock_unlock(&fs->fs_crit.cr_lock);
	return error;
}

static int
repair_nl(struct vibefs_fs *fs, struct vibefs_crit_repair *rp)
{
	const struct vibefs_crit *c = &fs->fs_crit;
	struct vibefs_crit_blk cb;
	struct vibefs_crit_look *l;
	uint8_t *want;
	uint32_t i, n = vibefs_crit_count(fs);
	size_t us;
	unsigned u, k, lost;
	int error, wrote;

	memset(rp, 0, sizeof(*rp));
	l = vibefs_os_alloc(sizeof(*l));
	want = vibefs_os_alloc(VIBEFS_META_SIZE);
	if (l == NULL || want == NULL) {
		if (l != NULL)
			vibefs_os_free(l, sizeof(*l));
		if (want != NULL)
			vibefs_os_free(want, VIBEFS_META_SIZE);
		return ENOMEM;
	}
	for (i = 0; i < n; i++) {
		if (vibefs_crit_get(fs, i, &cb) != 0)
			continue;
		look_nl(fs, &cb, l);
		rp->rp_blocks++;
		us = unit_size(l);
		lost = 0;
		for (u = 0; u < l->cl_nunits; u++)
			if (l->cl_state[u] == VIBEFS_CRIT_LOST)
				lost = 1;
		if (lost)
			rp->rp_lost++;
		wrote = 0;
		/*
		 * The original first: the copy that is being changed is never the
		 * only good one.
		 */
		for (k = 0; k < 2; k++) {
			/*
			 * What copy k should hold: the winner of every unit;
			 * where neither copy is good, what it holds now.
			 */
			memcpy(want, l->cl_best, VIBEFS_META_SIZE);
			if (l->cl_err[k] != 0 && lost)
				continue;
			for (u = 0; u < l->cl_nunits; u++)
				if (l->cl_state[u] == VIBEFS_CRIT_LOST)
					memcpy(want + u * us,
					    l->cl_raw[k] + u * us, us);
			if (l->cl_err[k] == 0 &&
			    memcmp(want, l->cl_raw[k], VIBEFS_META_SIZE) == 0)
				continue;
			if (l->cl_err[0] != 0 && l->cl_err[1] != 0)
				continue;
			error = k == 0 ? vibefs_fs_write_plain(fs, cb.cb_addr,
			    want) : vibefs_fs_disk_write(fs, c->cr_dev,
			    c->cr_pos + cb.cb_mirror, want);
			if (error == 0)
				error = k == 0 ?
				    vibefs_fs_flush_block(fs, cb.cb_addr) :
				    vibefs_fs_disk_flush(fs, c->cr_dev);
			if (error != 0) {
				rp->rp_failed++;
				if (rp->rp_error == 0)
					rp->rp_error = error;
				/*
				 * Never go on to the other copy after a failure on
				 * this one.
				 */
				break;
			}
			wrote = 1;
		}
		if (wrote)
			rp->rp_fixed++;
	}
	vibefs_os_free(want, VIBEFS_META_SIZE);
	vibefs_os_free(l, sizeof(*l));
	return 0;
}

/*
 * Description.
 */

/*
 * The extents of the system file with inode number f->cf_ino, from its
 * inode in best (the block of system inodes). The caller has checked that
 * the inode is in that block, and the block of inodes has passed
 * vibefs_inode_check for exactly this inode number, so the number inside
 * the inode is right.
 */
static int
decode_file(const struct vibefs_fs *fs, const uint8_t *best, unsigned k,
    struct vibefs_crit_file *f, char *msg, size_t msglen)
{
	const char *what = files[k].name;
	const struct vibefs_inode *ino;
	vibefs_ino_t num = f->cf_ino;
	uint64_t size, total = 0, len, off;
	vibefs_baddr_t addr;
	unsigned n, i;

	ino = (const struct vibefs_inode *)(const void *)best +
	    VIBEFS_INO_SLOT(num);
	n = vibefs_le16_get(&ino->i_u.ext.ie_count);
	size = vibefs_le64_get(&ino->i_size);
	if (ino->i_format != VIBEFS_IFMT_EXTENTS || n < 1 ||
	    n > VIBEFS_CRIT_EXT_MAX || size == 0 || size % VIBEFS_META_SIZE != 0 ||
	    size / VIBEFS_META_SIZE > UINT32_MAX) {
		snprintf(msg, msglen, "%s: inode is not a file with extents "
		    "inside it", what);
		return EBADMSG;
	}
	f->cf_nblocks = (uint32_t)(size / VIBEFS_META_SIZE);
	for (i = 0; i < n; i++) {
		const struct vibefs_extent *e = &ino->i_u.ext.ie_ext[i];

		off = vibefs_le64_get(&e->e_off);
		addr = vibefs_le64_get(&e->e_addr);
		len = vibefs_le32_get(&e->e_len);
		if (off != total || len == 0 || vibefs_le32_get(&e->e_flags) != 0 ||
		    vibefs_baddr_region(addr) != 0 ||
		    vibefs_baddr_block(addr) >= fs->fs_full ||
		    len > fs->fs_full - vibefs_baddr_block(addr) ||
		    len > f->cf_nblocks - total) {
			snprintf(msg, msglen, "%s: extent %u is not in region 0 "
			    "or does not follow the one before", what, i);
			return EBADMSG;
		}
		f->cf_ext[i].ce_off = off;
		f->cf_ext[i].ce_addr = addr;
		f->cf_ext[i].ce_len = (uint32_t)len;
		total += len;
	}
	if (total != f->cf_nblocks) {
		snprintf(msg, msglen, "%s: the extents do not cover the file",
		    what);
		return EBADMSG;
	}
	f->cf_next = n;
	return 0;
}

int
vibefs_crit_init(struct vibefs_fs *fs, char *msg, size_t msglen)
{
	const struct vibefs_sb *sb = &fs->fs_sb;
	struct vibefs_crit *c = &fs->fs_crit;
	struct vibefs_crit_look *l;
	struct vibefs_crit_blk cb;
	vibefs_ino_t ino[VIBEFS_CRIT_NFILES];
	uint32_t dev = vibefs_le32_get(&sb->sb_crit_dev);
	uint32_t blocks = vibefs_le32_get(&sb->sb_crit_blocks);
	uint64_t pos = vibefs_le64_get(&sb->sb_crit_pos), part, want;
	vibefs_baddr_t ino_addr;
	unsigned b, k;
	int error = 0;

	memset(c, 0, sizeof(*c));
	vibefs_rwlock_init(&c->cr_lock);
	c->cr_lock_on = 1;
	ino[VIBEFS_CRIT_RMAP] = vibefs_le64_get(&sb->sb_region_map);
	ino[VIBEFS_CRIT_DEVS] = vibefs_le64_get(&sb->sb_devices);
	ino[VIBEFS_CRIT_IMAP] = vibefs_le64_get(&sb->sb_imap);
	/* System inodes have fixed numbers, all in chunk 0 of region 0. */
	if (ino[VIBEFS_CRIT_RMAP] != VIBEFS_SINO_RMAP ||
	    ino[VIBEFS_CRIT_DEVS] != VIBEFS_SINO_DEVS ||
	    ino[VIBEFS_CRIT_IMAP] != VIBEFS_SINO_IMAP) {
		snprintf(msg, msglen, "superblock: bad system inode numbers");
		return EBADMSG;
	}
	ino_addr = vibefs_le64_get(&sb->sb_inode_chunk0);
	if (vibefs_baddr_region(ino_addr) != 0 ||
	    vibefs_baddr_block(ino_addr) == 0 ||
	    vibefs_baddr_block(ino_addr) > fs->fs_full - VIBEFS_ICHUNK_BLOCKS) {
		snprintf(msg, msglen, "superblock: inode chunk 0 outside "
		    "region 0");
		return EBADMSG;
	}
	if (blocks == 0) {
		snprintf(msg, msglen, "superblock: no second copy of the "
		    "critical metadata of region 0");
		return EBADMSG;
	}
	if (dev >= fs->fs_ndisks) {
		snprintf(msg, msglen, "superblock: the second copy of the "
		    "critical metadata is on disk %u, which does not exist", dev);
		return EBADMSG;
	}
	part = fs->fs_disks[dev].fd_dev != NULL ?
	    fs->fs_disks[dev].fd_part_blocks :
	    vibefs_le64_get(&fs->fs_members[dev].m_size);
	if (blocks < 3 || pos < VIBEFS_REGIONS_START || part < VIBEFS_LABEL_BLOCKS ||
	    pos > vibefs_label_backup_pos(part) ||
	    blocks > vibefs_label_backup_pos(part) - pos) {
		snprintf(msg, msglen, "superblock: the second copy of the "
		    "critical metadata does not fit in disk %u", dev);
		return EBADMSG;
	}
	c->cr_dev = dev;
	c->cr_pos = pos;
	c->cr_blocks = blocks;
	c->cr_ino_addr = ino_addr;

	l = vibefs_os_alloc(sizeof(*l));
	if (l == NULL) {
		snprintf(msg, msglen, "out of memory");
		return ENOMEM;
	}
	for (b = 0; b < VIBEFS_SINO_BLOCKS; b++) {
		cb.cb_kind = VIBEFS_CRIT_K_INODES;
		cb.cb_index = b;
		cb.cb_mirror = b;
		cb.cb_addr = c->cr_ino_addr + b;
		look_nl(fs, &cb, l);
		if (l->cl_err[0] != 0 && l->cl_err[1] != 0) {
			if (l->cl_err[0] == ENXIO && l->cl_err[1] == ENXIO) {
				error = ENXIO;
				snprintf(msg, msglen, "missing disk %u holds "
				    "region 0, and disk %u its second copy",
				    fs->fs_r0_dev, dev);
			} else {
				error = l->cl_err[0] != ENXIO ? l->cl_err[0] :
				    l->cl_err[1];
				snprintf(msg, msglen, "region map: read failed "
				    "(errno %d)", error);
			}
			goto out;
		}
		for (k = 0; k < VIBEFS_CRIT_NFILES; k++) {
			unsigned slot = VIBEFS_INO_SLOT(ino[k]);

			if (ino[k] / VIBEFS_INODES_PER_BLOCK != b)
				continue;
			c->cr_file[k].cf_ino = ino[k];
			if (l->cl_state[slot] == VIBEFS_CRIT_LOST) {
				error = EBADMSG;
				snprintf(msg, msglen, "%s inode: damaged in "
				    "both copies (%s)", files[k].name,
				    vibefs_chk_str(
				    l->cl_chk[l->cl_win[slot]][slot]));
				goto out;
			}
			error = decode_file(fs, l->cl_best, k, &c->cr_file[k],
			    msg, msglen);
			if (error != 0)
				goto out;
		}
	}
	want = VIBEFS_SINO_BLOCKS;
	for (k = 0; k < VIBEFS_CRIT_NFILES; k++)
		want += c->cr_file[k].cf_nblocks;
	if (want != blocks) {
		error = EBADMSG;
		snprintf(msg, msglen, "superblock: the second copy has %u "
		    "blocks, the critical metadata %llu", blocks,
		    (unsigned long long)want);
		goto out;
	}
	c->cr_on = 1;
out:
	vibefs_os_free(l, sizeof(*l));
	if (error != 0) {
		vibefs_crit_destroy(fs);
		memset(c, 0, sizeof(*c));
	}
	return error;
}

void
vibefs_crit_destroy(struct vibefs_fs *fs)
{
	struct vibefs_crit *c = &fs->fs_crit;

	if (c->cr_lock_on)
		vibefs_rwlock_destroy(&c->cr_lock);
	c->cr_lock_on = 0;
}

int
vibefs_crit_repair(struct vibefs_fs *fs, struct vibefs_crit_repair *rp)
{
	return repair_nl(fs, rp);
}

int
vibefs_crit_install(struct vibefs_fs *fs, const struct vibefs_crit *nc,
    struct vibefs_crit_repair *rp)
{
	struct vibefs_crit *c = &fs->fs_crit;
	int error = 0;

	vibefs_rwlock_wrlock(&c->cr_lock);
	c->cr_on = nc->cr_on;
	c->cr_dev = nc->cr_dev;
	c->cr_pos = nc->cr_pos;
	c->cr_blocks = nc->cr_blocks;
	c->cr_ino_addr = nc->cr_ino_addr;
	memcpy(c->cr_file, nc->cr_file, sizeof(c->cr_file));
	/* No writer is inside: the copies are made equal with none racing. */
	if (rp != NULL)
		error = repair_nl(fs, rp);
	vibefs_rwlock_unlock(&c->cr_lock);
	return error;
}

int
vibefs_crit_overlaps(struct vibefs_fs *fs, vibefs_baddr_t addr, uint32_t n)
{
	const struct vibefs_crit *c = &fs->fs_crit;
	unsigned k, i;
	int hit = 0;

	vibefs_rwlock_rdlock(&fs->fs_crit.cr_lock);
	if (c->cr_on) {
		if (addr < c->cr_ino_addr + VIBEFS_SINO_BLOCKS &&
		    c->cr_ino_addr < addr + n)
			hit = 1;
		for (k = 0; k < VIBEFS_CRIT_NFILES && !hit; k++) {
			const struct vibefs_crit_file *f = &c->cr_file[k];

			for (i = 0; i < f->cf_next; i++) {
				const struct vibefs_crit_ext *e = &f->cf_ext[i];

				/* [addr, addr + n) and [e_addr, e_addr + e_len) */
				if (addr < e->ce_addr + e->ce_len &&
				    e->ce_addr < addr + n) {
					hit = 1;
					break;
				}
			}
		}
	}
	vibefs_rwlock_unlock(&fs->fs_crit.cr_lock);
	return hit;
}
