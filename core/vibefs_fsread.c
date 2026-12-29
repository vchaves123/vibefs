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
#include "vibefs_dmap.h"
#include "vibefs_fsread.h"
#include "vibefs_gpt.h"
#include "vibefs_label.h"
#include "vibefs_meta.h"
#include "vibefs_siphash.h"
#include "vibefs_uuid.h"

int
vibefs_fs_probe_dev(struct vibefs_dev *dev, struct vibefs_fs_disk *fd,
    struct vibefs_member *members, uint32_t *nmembers)
{
	uint64_t raw_blocks;
	struct vibefs_gpt_info gi;
	struct vibefs_sb *sb;
	uint64_t pos[2];
	uint32_t nm;
	int error, l, best = -1;

	memset(fd, 0, sizeof(*fd));
	*nmembers = 0;
	fd->fd_dev = dev;

	/*
	 * A label at 64 KiB of the device: a file system without a GPT (on a
	 * partition or a volume). It says how far it goes, since the device
	 * may have grown under it. Whatever GPT is found then is an old one.
	 */
	raw_blocks = 0;
	sb = vibefs_os_alloc(2 * sizeof(*sb));
	if (sb == NULL)
		return ENOMEM;
	if (dev->dv_size / VIBEFS_META_SIZE >=
	    VIBEFS_LABEL_PRIMARY + 2 * VIBEFS_LABEL_BLOCKS) {
		int chk;

		if (vibefs_label_read(dev, 0, VIBEFS_LABEL_PRIMARY, &sb[0],
		    NULL, &nm, &chk) == 0 && chk == VIBEFS_CHK_OK) {
			raw_blocks = vibefs_le64_get(&sb[0].sb_dev_size);
			if (raw_blocks > dev->dv_size / VIBEFS_META_SIZE ||
			    raw_blocks < VIBEFS_LABEL_PRIMARY +
			    2 * VIBEFS_LABEL_BLOCKS)
				raw_blocks = 0;
		}
	}

	/* The Vibe FS partition of a GPT, or else the whole device. */
	error = raw_blocks != 0 ? ENOENT :
	    vibefs_gpt_read(dev, dev->dv_sector, 0, &gi);
	if (raw_blocks == 0 &&
	    (error == ENOENT || error == EBADMSG || error == ENXIO))
		error = vibefs_gpt_read(dev, dev->dv_sector, 1, &gi);
	if (error == 0 && (dev->dv_sector == 0 ||
	    gi.gi_part_first > gi.gi_part_last ||
	    gi.gi_part_last >= dev->dv_size / dev->dv_sector)) {
		error = ENOENT;
		goto out;
	}
	if (error == 0) {
		fd->fd_gpt = 1;
		fd->fd_part_off = gi.gi_part_first * dev->dv_sector;
		fd->fd_part_blocks = (gi.gi_part_last - gi.gi_part_first + 1) *
		    dev->dv_sector / VIBEFS_META_SIZE;
	} else if (error == ENOENT || error == EBADMSG || error == ENXIO) {
		fd->fd_part_off = 0;
		fd->fd_part_blocks = raw_blocks != 0 ? raw_blocks :
		    dev->dv_size / VIBEFS_META_SIZE;
	} else
		goto out;
	if (fd->fd_part_off + fd->fd_part_blocks * VIBEFS_META_SIZE >
	    dev->dv_size ||
	    fd->fd_part_blocks < VIBEFS_LABEL_PRIMARY +
	    2 * VIBEFS_LABEL_BLOCKS) {
		error = ENOENT;
		goto out;
	}

	pos[0] = VIBEFS_LABEL_PRIMARY;
	pos[1] = fd->fd_part_blocks - VIBEFS_LABEL_BLOCKS;
	for (l = 0; l < 2; l++) {
		fd->fd_lerr[l] = vibefs_label_read(dev, fd->fd_part_off, pos[l],
		    &sb[l], NULL, &nm, &fd->fd_lchk[l]);
		if (fd->fd_lerr[l] != 0 || fd->fd_lchk[l] != VIBEFS_CHK_OK)
			continue;
		fd->fd_lgen[l] = vibefs_le64_get(&sb[l].sb_hdr.h_version);
		if (best < 0 || fd->fd_lgen[l] > fd->fd_lgen[best])
			best = l;
	}
	if (best < 0) {
		error = fd->fd_lerr[0] != 0 ? fd->fd_lerr[0] : ENOENT;
		goto out;
	}
	fd->fd_label = best;
	fd->fd_sb = sb[best];
	error = 0;
	if (members != NULL) {
		int chk;

		error = vibefs_label_read(dev, fd->fd_part_off, pos[best],
		    &sb[0], members, nmembers, &chk);
		if (error == 0 && chk != VIBEFS_CHK_OK)
			error = EIO;	/* changed under us */
	}
out:
	vibefs_os_free(sb, 2 * sizeof(*sb));
	return error;
}

int
vibefs_fs_label_put(struct vibefs_fs_disk *fd, const struct vibefs_sb *sb,
    const struct vibefs_member *members, uint32_t nmembers)
{
	int l = fd->fd_lgen[1] < fd->fd_lgen[0], error;

	fd->fd_lgen[l] = 0;
	error = vibefs_label_write(fd->fd_dev, fd->fd_part_off, l == 0 ?
	    VIBEFS_LABEL_PRIMARY : vibefs_label_backup_pos(fd->fd_part_blocks),
	    sb, members, nmembers);
	fd->fd_lput = error == 0 ? vibefs_le64_get(&sb->sb_hdr.h_version) : 0;
	return error;
}

void
vibefs_fs_label_flushed(struct vibefs_fs_disk *fd)
{
	if (fd->fd_lput != 0)
		fd->fd_lgen[fd->fd_lgen[1] < fd->fd_lgen[0]] = fd->fd_lput;
	fd->fd_lput = 0;
}

uint64_t
vibefs_fs_dirhash(const struct vibefs_fs *fs, const uint8_t *name, size_t len)
{
	if (fs->fs_dirhash_test != NULL)
		return fs->fs_dirhash_test(name, len);
	return vibefs_siphash24(fs->fs_sb.sb_hash_seed, name, len);
}

/* With fs_topo held (or while the file system is still being opened). */
static uint32_t
region_size_nl(const struct vibefs_fs *fs, uint32_t region)
{
	if (fs->fs_rmap == NULL || region >= fs->fs_nregions ||
	    fs->fs_rmap[region].rm_state == VIBEFS_REGION_RETIRED ||
	    fs->fs_rmap[region].rm_state == VIBEFS_REGION_MOVING ||
	    fs->fs_rmap[region].rm_state == VIBEFS_REGION_UNUSED)
		return 0;
	return vibefs_le32_get(&fs->fs_rmap[region].rm_size);
}

uint32_t
vibefs_fs_region_size(const struct vibefs_fs *fs, uint32_t region)
{
	struct vibefs_fs *w = (struct vibefs_fs *)(uintptr_t)fs;
	uint32_t size;

	vibefs_rwlock_rdlock(&w->fs_topo);
	size = region_size_nl(fs, region);
	vibefs_rwlock_unlock(&w->fs_topo);
	return size;
}

uint32_t
vibefs_fs_nregions(const struct vibefs_fs *fs)
{
	struct vibefs_fs *w = (struct vibefs_fs *)(uintptr_t)fs;
	uint32_t n;

	vibefs_rwlock_rdlock(&w->fs_topo);
	n = fs->fs_nregions;
	vibefs_rwlock_unlock(&w->fs_topo);
	return n;
}

int
vibefs_fs_region_info(const struct vibefs_fs *fs, uint32_t region,
    uint8_t *state, uint32_t *size)
{
	struct vibefs_fs *w = (struct vibefs_fs *)(uintptr_t)fs;
	int error = 0;

	vibefs_rwlock_rdlock(&w->fs_topo);
	if (fs->fs_rmap == NULL || region >= fs->fs_nregions)
		error = ENOENT;
	else {
		*state = fs->fs_rmap[region].rm_state;
		*size = vibefs_le32_get(&fs->fs_rmap[region].rm_size);
	}
	vibefs_rwlock_unlock(&w->fs_topo);
	return error;
}

uint32_t
vibefs_fs_region_dev(const struct vibefs_fs *fs, uint32_t region,
    uint32_t *ndisks)
{
	struct vibefs_fs *w = (struct vibefs_fs *)(uintptr_t)fs;
	uint32_t d = UINT32_MAX;

	vibefs_rwlock_rdlock(&w->fs_topo);
	if (fs->fs_rmap != NULL && region < fs->fs_nregions)
		d = vibefs_le32_get(&fs->fs_rmap[region].rm_dev);
	if (ndisks != NULL)
		*ndisks = fs->fs_ndisks;
	vibefs_rwlock_unlock(&w->fs_topo);
	return d;
}

int
vibefs_fs_disk_present(const struct vibefs_fs *fs, uint32_t d)
{
	struct vibefs_fs *w = (struct vibefs_fs *)(uintptr_t)fs;
	int present;

	vibefs_rwlock_rdlock(&w->fs_topo);
	present = d < fs->fs_ndisks && fs->fs_disks[d].fd_dev != NULL;
	vibefs_rwlock_unlock(&w->fs_topo);
	return present;
}

void
vibefs_fs_topo_install(struct vibefs_fs *fs, struct vibefs_fs_topo *t)
{
	struct vibefs_fs_disk *odisks;
	struct vibefs_member *omembers;
	struct vibefs_rmap_entry *ormap;
	uint32_t ondisks, onregions;

	vibefs_rwlock_wrlock(&fs->fs_topo);
	odisks = fs->fs_disks;
	omembers = fs->fs_members;
	ormap = fs->fs_rmap;
	ondisks = fs->fs_ndisks;
	onregions = fs->fs_nregions;
	fs->fs_disks = t->ft_disks;
	fs->fs_members = t->ft_members;
	fs->fs_ndisks = t->ft_ndisks;
	fs->fs_rmap = t->ft_rmap;
	fs->fs_nregions = t->ft_nregions;
	vibefs_rwlock_unlock(&fs->fs_topo);
	t->ft_disks = NULL;
	t->ft_members = NULL;
	t->ft_rmap = NULL;
	vibefs_os_free(odisks, ondisks * sizeof(*odisks));
	vibefs_os_free(omembers, ondisks * sizeof(*omembers));
	vibefs_os_free(ormap, onregions * sizeof(*ormap));
}

/* Disk and byte offset of a logical block; fs_topo held. */
static int
locate_nl(struct vibefs_fs *fs, vibefs_baddr_t addr, struct vibefs_dev **devp,
    uint64_t *offp)
{
	const struct vibefs_fs_disk *fd;
	uint32_t r = vibefs_baddr_region(addr), b = vibefs_baddr_block(addr);
	uint32_t dev;
	uint64_t pos;

	if (fs->fs_rmap == NULL) {
		/* Still opening: only region 0, found by the superblock. */
		if (r != 0 || b >= fs->fs_full)
			return EINVAL;
		dev = fs->fs_r0_dev;
		pos = fs->fs_r0_pos;
	} else {
		if (b >= region_size_nl(fs, r))
			/* A missing disk takes its region numbers with it. */
			return fs->fs_missing != 0 && b < fs->fs_full &&
			    (r >= fs->fs_nregions || fs->fs_rmap[r].rm_state ==
			    VIBEFS_REGION_RETIRED) ? ENXIO : EINVAL;
		dev = vibefs_le32_get(&fs->fs_rmap[r].rm_dev);
		pos = vibefs_le64_get(&fs->fs_rmap[r].rm_pos);
	}
	if (dev >= fs->fs_ndisks)
		return EINVAL;
	fd = &fs->fs_disks[dev];
	if (fd->fd_dev == NULL)
		return ENXIO;
	if (pos + b >= fd->fd_part_blocks)
		return EINVAL;
	*devp = fd->fd_dev;
	*offp = fd->fd_part_off + (pos + b) * VIBEFS_META_SIZE;
	return 0;
}

static int
locate(struct vibefs_fs *fs, vibefs_baddr_t addr, struct vibefs_dev **devp,
    uint64_t *offp)
{
	int error;

	vibefs_rwlock_rdlock(&fs->fs_topo);
	error = locate_nl(fs, addr, devp, offp);
	vibefs_rwlock_unlock(&fs->fs_topo);
	return error;
}

/*
 * Is there a block at addr? An address comes from the disk, and one that is
 * nowhere must not be left to be written later.
 */
int
vibefs_fs_addr_ok(struct vibefs_fs *fs, vibefs_baddr_t addr)
{
	struct vibefs_dev *dev;
	uint64_t off;
	int error = locate(fs, addr, &dev, &off);

	return error == 0 || error == ENXIO;
}

void
vibefs_fs_fence(struct vibefs_fs *fs)
{
	vibefs_rwlock_wrlock(&fs->fs_topo);
	fs->fs_fenced = 1;
	vibefs_rwlock_unlock(&fs->fs_topo);
}

static int
fenced(struct vibefs_fs *fs)
{
	int f;

	vibefs_rwlock_rdlock(&fs->fs_topo);
	f = fs->fs_fenced;
	vibefs_rwlock_unlock(&fs->fs_topo);
	return f;
}

int
vibefs_fs_read_plain(struct vibefs_fs *fs, vibefs_baddr_t addr, void *buf)
{
	unsigned e;
	struct vibefs_dev *dev;
	uint64_t off;
	int error;

	e = vibefs_mirror_enter(&fs->fs_mirror);
	error = locate(fs, addr, &dev, &off);
	if (error == 0)
		error = vibefs_dev_read(dev, off, buf, VIBEFS_META_SIZE);
	vibefs_mirror_leave(&fs->fs_mirror, e);
	return error;
}

int
vibefs_fs_write_plain(struct vibefs_fs *fs, vibefs_baddr_t addr,
    const void *buf)
{
	unsigned e;
	struct vibefs_dev *dev;
	uint64_t off;
	int error;

	if (fenced(fs))
		return EIO;
	e = vibefs_mirror_enter(&fs->fs_mirror);
	error = locate(fs, addr, &dev, &off);
	if (error == 0)
		error = vibefs_mirror_write(&fs->fs_mirror, dev, off, buf,
		    VIBEFS_META_SIZE);
	vibefs_mirror_leave(&fs->fs_mirror, e);
	return error;
}


/*
 * A run of n blocks from addr in one transfer. The blocks are contiguous
 * on the disk when they are in one region; a run that crosses a region, or
 * holds a critical block of region 0 (two copies), goes block by block.
 */
static int
run_one_request(struct vibefs_fs *fs, vibefs_baddr_t addr, uint32_t n,
    struct vibefs_dev **devp, uint64_t *offp)
{
	struct vibefs_dev *last;
	uint64_t lastoff;
	uint32_t r = vibefs_baddr_region(addr), b = vibefs_baddr_block(addr);
	int error;

	if (n == 0)
		return EAGAIN;
	/* Region 0 has the critical blocks, with two copies. */
	if (r == 0 && vibefs_crit_overlaps(fs, addr, n))
		return EAGAIN;
	vibefs_rwlock_rdlock(&fs->fs_topo);
	if ((uint64_t)b + n > region_size_nl(fs, r))
		error = EAGAIN;
	else {
		error = locate_nl(fs, addr, devp, offp);
		if (error == 0)
			error = locate_nl(fs, addr + (n - 1), &last, &lastoff);
	}
	vibefs_rwlock_unlock(&fs->fs_topo);
	return error;
}

int
vibefs_fs_read_run(struct vibefs_fs *fs, vibefs_baddr_t addr, uint32_t n,
    void *buf)
{
	unsigned e;
	struct vibefs_dev *dev;
	uint64_t off;
	uint8_t *p = buf;
	uint32_t i;
	int error;

	e = vibefs_mirror_enter(&fs->fs_mirror);
	error = run_one_request(fs, addr, n, &dev, &off);
	if (error == 0)
		error = vibefs_dev_read(dev, off, buf,
		    (size_t)n * VIBEFS_META_SIZE);
	else if (error == EAGAIN)
		error = -1;	/* block by block */
	vibefs_mirror_leave(&fs->fs_mirror, e);
	if (error != -1)
		return error;
	for (i = 0; i < n; i++) {
		error = vibefs_fs_read(fs, addr + i, p + (size_t)i * VIBEFS_META_SIZE);
		if (error != 0)
			return error;
	}
	return 0;
}

int
vibefs_fs_write_run(struct vibefs_fs *fs, vibefs_baddr_t addr, uint32_t n,
    const void *buf)
{
	unsigned e;
	struct vibefs_dev *dev;
	uint64_t off;
	const uint8_t *p = buf;
	uint32_t i;
	int error;

	if (fenced(fs))
		return EIO;
	e = vibefs_mirror_enter(&fs->fs_mirror);
	error = run_one_request(fs, addr, n, &dev, &off);
	if (error == 0)
		error = vibefs_mirror_write(&fs->fs_mirror, dev, off, buf,
		    (size_t)n * VIBEFS_META_SIZE);
	else if (error == EAGAIN)
		error = -1;	/* block by block */
	vibefs_mirror_leave(&fs->fs_mirror, e);
	if (error != -1)
		return error;
	for (i = 0; i < n; i++) {
		error = vibefs_fs_write(fs, addr + i,
		    p + (size_t)i * VIBEFS_META_SIZE);
		if (error != 0)
			return error;
	}
	return 0;
}

int
vibefs_fs_write_async(struct vibefs_fs *fs, vibefs_baddr_t addr, uint32_t n,
    const void *buf, vibefs_io_done_t done, void *arg)
{
	unsigned e;
	struct vibefs_dev *dev;
	uint64_t off;
	int error;

	if (fenced(fs))
		return EIO;
	e = vibefs_mirror_enter(&fs->fs_mirror);
	if (n == 1)
		error = locate(fs, addr, &dev, &off);
	else
		error = run_one_request(fs, addr, n, &dev, &off);
	if (error != 0) {
		vibefs_mirror_leave(&fs->fs_mirror, e);
		return error;
	}
	vibefs_mirror_write_async(&fs->fs_mirror, e, dev, off, buf,
	    (size_t)n * VIBEFS_META_SIZE,
	    done, arg);
	return 0;
}

int
vibefs_fs_read(struct vibefs_fs *fs, vibefs_baddr_t addr, void *buf)
{
	int error, handled;

	error = vibefs_crit_read(fs, addr, buf, &handled);
	if (handled)
		return error;
	return vibefs_fs_read_plain(fs, addr, buf);
}

int
vibefs_fs_write(struct vibefs_fs *fs, vibefs_baddr_t addr, const void *buf)
{
	int error, handled;

	error = vibefs_crit_write(fs, addr, buf, &handled);
	if (handled)
		return error;
	return vibefs_fs_write_plain(fs, addr, buf);
}

/*
 * TRIM of n blocks at addr. EAGAIN if they are not one piece of one disk
 * (the caller then asks block by block), EOPNOTSUPP with no TRIM.
 */
int
vibefs_fs_discard(struct vibefs_fs *fs, vibefs_baddr_t addr, uint32_t n)
{
	unsigned e;
	struct vibefs_dev *dev;
	uint64_t off;
	int error;

	if (fenced(fs))
		return EIO;
	e = vibefs_mirror_enter(&fs->fs_mirror);
	if (n == 1)
		error = locate(fs, addr, &dev, &off);
	else
		error = run_one_request(fs, addr, n, &dev, &off);
	if (error == 0)
		error = vibefs_mirror_discard(&fs->fs_mirror, dev, off,
		    (uint64_t)n * VIBEFS_META_SIZE);
	vibefs_mirror_leave(&fs->fs_mirror, e);
	return error;
}

/* The disk and byte offset of a physical block of disk d. */

static int
disk_locate(struct vibefs_fs *fs, uint32_t d, uint64_t pos,
    struct vibefs_dev **devp, uint64_t *offp)
{
	const struct vibefs_fs_disk *fd;
	int error = 0;

	vibefs_rwlock_rdlock(&fs->fs_topo);
	if (d >= fs->fs_ndisks)
		error = EINVAL;
	else {
		fd = &fs->fs_disks[d];
		if (fd->fd_dev == NULL)
			error = ENXIO;
		else if (pos >= fd->fd_part_blocks)
			error = EINVAL;
		else {
			*devp = fd->fd_dev;
			*offp = fd->fd_part_off + pos * VIBEFS_META_SIZE;
		}
	}
	vibefs_rwlock_unlock(&fs->fs_topo);
	return error;
}

int
vibefs_fs_disk_read(struct vibefs_fs *fs, uint32_t d, uint64_t pos, void *buf)
{
	unsigned e;
	struct vibefs_dev *dev;
	uint64_t off;
	int error;

	e = vibefs_mirror_enter(&fs->fs_mirror);
	error = disk_locate(fs, d, pos, &dev, &off);
	if (error == 0)
		error = vibefs_dev_read(dev, off, buf, VIBEFS_META_SIZE);
	vibefs_mirror_leave(&fs->fs_mirror, e);
	return error;
}

int
vibefs_fs_disk_write(struct vibefs_fs *fs, uint32_t d, uint64_t pos,
    const void *buf)
{
	unsigned e;
	struct vibefs_dev *dev;
	uint64_t off;
	int error;

	if (fenced(fs))
		return EIO;
	e = vibefs_mirror_enter(&fs->fs_mirror);
	error = disk_locate(fs, d, pos, &dev, &off);
	if (error == 0)
		error = vibefs_mirror_write(&fs->fs_mirror, dev, off, buf,
		    VIBEFS_META_SIZE);
	vibefs_mirror_leave(&fs->fs_mirror, e);
	return error;
}

int
vibefs_fs_disk_flush(struct vibefs_fs *fs, uint32_t d)
{
	struct vibefs_dev *dev = NULL;
	int error = 0;

	vibefs_rwlock_rdlock(&fs->fs_topo);
	if (d >= fs->fs_ndisks)
		error = EINVAL;
	else if (fs->fs_disks[d].fd_dev == NULL)
		error = ENXIO;
	else
		dev = fs->fs_disks[d].fd_dev;
	vibefs_rwlock_unlock(&fs->fs_topo);
	return error != 0 ? error : vibefs_mirror_flush(&fs->fs_mirror, dev);
}

int
vibefs_fs_flush_block(struct vibefs_fs *fs, vibefs_baddr_t addr)
{
	struct vibefs_dev *dev;
	uint64_t off;
	int error;

	error = locate(fs, addr, &dev, &off);
	if (error != 0)
		return error;
	return vibefs_mirror_flush(&fs->fs_mirror, dev);
}

int
vibefs_fs_flush(struct vibefs_fs *fs)
{
	uint32_t d, n;
	unsigned e;
	int error, first = 0;

	if (fenced(fs))
		return EIO;
	/*
	 * The topology is not held while a disk works: a change of it would
	 * wait, and every transfer behind it. The epoch keeps a disk that
	 * leaves open until this ends.
	 */
	e = vibefs_mirror_enter(&fs->fs_mirror);
	for (d = 0;; d++) {
		struct vibefs_dev *dev = NULL;

		vibefs_rwlock_rdlock(&fs->fs_topo);
		n = fs->fs_ndisks;
		if (d < n)
			dev = fs->fs_disks[d].fd_dev;
		vibefs_rwlock_unlock(&fs->fs_topo);
		if (d >= n)
			break;
		if (dev == NULL)
			continue;
		error = vibefs_dev_flush(dev);
		if (error != 0) {
			vibefs_mirror_failed(&fs->fs_mirror, dev, error);
			if (first == 0)
				first = error;
		}
	}
	vibefs_mirror_leave(&fs->fs_mirror, e);
	return first;

}

int
vibefs_fs_bt_read(void *fs, vibefs_baddr_t addr, void *buf)
{
	return vibefs_fs_read(fs, addr, buf);
}

void
vibefs_fs_bt_ctx(struct vibefs_fs *fs, struct vibefs_bt_ctx *c,
    uint64_t owner, uint16_t type)
{
	c->bc_read = vibefs_fs_bt_read;
	c->bc_rctx = fs;
	c->bc_seed = fs->fs_seed;
	c->bc_meta = &fs->fs_meta;
	c->bc_owner = owner;
	c->bc_type = type;
}

int
vibefs_fs_ino_addr(struct vibefs_fs *fs, vibefs_ino_t ino,
    vibefs_baddr_t *addr)
{
	uint64_t c = ino / VIBEFS_ICHUNK_INODES;
	int error;

	if (ino < VIBEFS_INO_RESERVED)
		return ENOENT;
	/* Chunk 0 never moves: the map is found through it. */
	if (c == 0) {
		*addr = vibefs_le64_get(&fs->fs_sb.sb_inode_chunk0) +
		    ino / VIBEFS_INODES_PER_BLOCK;
		return 0;
	}
	vibefs_rwlock_rdlock(&fs->fs_imap_lock);
	error = vibefs_imap_lookup(&fs->fs_imap, ino, addr);
	if (error == 0)
		goto out;
	if (c / VIBEFS_IMAP_PER_BLOCK >= fs->fs_imap.im_nblocks) {
		/* Past a bad node of the index nothing can be said. */
		if (fs->fs_imap_trunc)
			error = EIO;
		goto out;
	}
	if (fs->fs_imap_loc[c / VIBEFS_IMAP_PER_BLOCK].il_version == 0)
		error = EIO;
out:
	vibefs_rwlock_unlock(&fs->fs_imap_lock);
	return error;
}

static void
imap_drop_all(struct vibefs_fs *fs)
{
	vibefs_imap_destroy(&fs->fs_imap);
	if (fs->fs_imap_loc != NULL)
		vibefs_os_free(fs->fs_imap_loc,
		    fs->fs_imap_cap * sizeof(*fs->fs_imap_loc));
	fs->fs_imap_loc = NULL;
	fs->fs_imap_cap = 0;
	fs->fs_imap_max = 0;
	fs->fs_imap_nroot = 0;
	fs->fs_imap_lost = 0;
	fs->fs_imap_trunc = 0;
}

int
vibefs_fs_imap_reserve(struct vibefs_fs *fs, uint32_t n)
{
	struct vibefs_imap_loc *loc;
	uint32_t cap = fs->fs_imap_cap != 0 ? fs->fs_imap_cap : 64;

	if (n <= fs->fs_imap_cap)
		return 0;
	while (cap < n)
		cap = cap < UINT32_MAX / 2 ? cap * 2 : n;
	loc = vibefs_os_alloc((size_t)cap * sizeof(*loc));
	if (loc == NULL)
		return ENOMEM;
	if (fs->fs_imap_loc != NULL) {
		memcpy(loc, fs->fs_imap_loc,
		    (size_t)fs->fs_imap_cap * sizeof(*loc));
		vibefs_os_free(fs->fs_imap_loc,
		    (size_t)fs->fs_imap_cap * sizeof(*loc));
	}
	fs->fs_imap_loc = loc;
	fs->fs_imap_cap = cap;
	return 0;
}

int
vibefs_fs_imap_node_check(struct vibefs_fs *fs,
    const struct vibefs_sysfile_block *sf, vibefs_baddr_t self,
    unsigned level)
{
	int chk;

	chk = vibefs_hdr_check(sf, fs->fs_seed, VIBEFS_MAGIC_SYSFILE, self,
	    &fs->fs_meta);
	if (chk != VIBEFS_CHK_OK)
		return chk;
	if (vibefs_le64_get(&sf->sf_hdr.h_owner) != VIBEFS_SINO_IMAP ||
	    vibefs_le16_get(&sf->sf_hdr.h_type) != VIBEFS_T_IMAP_NODE ||
	    vibefs_le16_get(&sf->sf_hdr.h_level) != level)
		return VIBEFS_CHK_FIELD;
	return VIBEFS_CHK_OK;
}

int
vibefs_fs_imap_node(struct vibefs_fs *fs, const vibefs_baddr_t at[2],
    unsigned level, struct vibefs_sysfile_block *work,
    struct vibefs_sysfile_block **out)
{
	uint64_t v, best = 0;
	int i, error, first = EBADMSG;

	*out = NULL;
	for (i = 0; i < 2; i++) {
		error = vibefs_fs_read(fs, at[i], &work[i]);
		if (error != 0) {
			if (error != EINVAL)
				first = error;
			continue;
		}
		if (vibefs_fs_imap_node_check(fs, &work[i], at[i], level) !=
		    VIBEFS_CHK_OK)
			continue;
		v = vibefs_le64_get(&work[i].sf_hdr.h_version);
		if (*out == NULL || v > best) {
			*out = &work[i];
			best = v;
		}
	}
	return *out != NULL ? 0 : first;
}

/*
 * The entry of map block k in the index, into fs_imap_loc[k]. root is the
 * block of the index file that has the first entry of the path, work
 * three blocks. *end: there is no such map block.
 */
static int
imap_entry(struct vibefs_fs *fs, const struct vibefs_sysfile_block *root,
    const struct vibefs_imap_path *p, struct vibefs_sysfile_block *work,
    uint32_t k, int *end)
{
	const struct vibefs_imap_idx *ix;
	struct vibefs_sysfile_block *node;
	vibefs_baddr_t at[2];
	unsigned d;
	int error;

	ix = &root->sf_u.imap[p->root % VIBEFS_IMAP_IDX_PER_BLOCK];
	for (d = 0; ; d++) {
		at[0] = vibefs_le64_get(&ix->ix_a);
		at[1] = vibefs_le64_get(&ix->ix_b);
		if (at[0] == 0) {
			*end = 1;	/* map blocks have no gaps */
			return 0;
		}
		if (d == p->level)
			break;
		error = vibefs_fs_imap_node(fs, at, p->level - d, work, &node);
		if (error != 0)
			return error;
		/* The next read may use the other work block. */
		memcpy(&work[2], node, sizeof(work[2]));
		ix = &work[2].sf_u.imap[p->slot[d]];
	}
	error = vibefs_fs_imap_reserve(fs, k + 1);
	if (error != 0)
		return error;
	fs->fs_imap_loc[k].il_a = at[0];
	fs->fs_imap_loc[k].il_b = at[1];
	return 0;
}

/* Blocks of the map lost beyond which the rest is not read. */
#define IMAP_LOST_MAX		16

/* Block k of the map from its two copies; nothing but lost if both bad. */
static int
imap_load_block(struct vibefs_fs *fs, uint32_t k, struct vibefs_imap_block *b)
{
	struct vibefs_imap_loc *il = &fs->fs_imap_loc[k];
	vibefs_baddr_t at[2] = { il->il_a, il->il_b };
	int chk[2], i, pick, error;

	error = vibefs_imap_add_block(&fs->fs_imap);
	if (error != 0)
		return error;
	for (i = 0; i < 2; i++)
		chk[i] = vibefs_fs_read(fs, at[i], &b[i]) == 0 ?
		    vibefs_imap_check(&b[i], k, at[i], fs->fs_seed,
		    &fs->fs_meta) : -1;
	pick = vibefs_imap_pick(&b[0], chk[0], &b[1], chk[1]);
	if (pick < 0) {
		fs->fs_imap_lost++;
		return 0;
	}
	vibefs_imap_decode(&fs->fs_imap, k, &b[pick]);
	/*
	 * Both copies are written: with one that is nowhere the block cannot
	 * be changed, and counts as lost. So does a chunk that is not within
	 * a region.
	 */
	if (!vibefs_fs_addr_ok(fs, at[0]) || !vibefs_fs_addr_ok(fs, at[1])) {
		fs->fs_imap_lost++;
		il->il_version = vibefs_le64_get(&b[pick].ib_hdr.h_version);
		return 0;
	}
	for (i = 0; i < VIBEFS_IMAP_PER_BLOCK; i++) {
		vibefs_baddr_t a = vibefs_le64_get(&b[pick].ib_ent[i].ie_addr);
		uint32_t size, blk = vibefs_baddr_block(a);

		if (a == 0)
			continue;
		size = region_size_nl(fs, vibefs_baddr_region(a));
		if (blk < 1 + vibefs_bitmap_blocks(fs->fs_full) ||
		    size < VIBEFS_INODE_GROUP_BLOCKS ||
		    blk > size - VIBEFS_INODE_GROUP_BLOCKS) {
			fs->fs_imap_lost++;
			break;
		}
	}
	il->il_version = vibefs_le64_get(&b[pick].ib_hdr.h_version);
	return 0;
}

int
vibefs_fs_imap_load(struct vibefs_fs *fs, char *msg, size_t msglen)
{
	struct vibefs_inode ino;
	struct vibefs_sysfile_block *sf;
	struct vibefs_imap_block *b = NULL;
	vibefs_ino_t num = vibefs_le64_get(&fs->fs_sb.sb_imap);
	vibefs_baddr_t addr;
	struct vibefs_sysfile_block *work = NULL;
	struct vibefs_imap_path path;
	uint64_t nidx;
	uint32_t i, k, have = UINT32_MAX;
	int error, chk, end = 0;

	imap_drop_all(fs);
	if (num != VIBEFS_SINO_IMAP) {
		snprintf(msg, msglen, "inode map: superblock names inode %llu",
		    (unsigned long long)num);
		return EBADMSG;
	}
	error = vibefs_fs_read_inode(fs, num, &ino, &chk);
	if (error == 0 && chk != VIBEFS_CHK_OK)
		error = EBADMSG;
	if (error != 0) {
		snprintf(msg, msglen, "inode map: index inode: %s",
		    error == EBADMSG ? "damaged" : "read failed");
		return error == EINVAL ? EBADMSG : error;
	}
	nidx = vibefs_le64_get(&ino.i_size) / VIBEFS_META_SIZE;
	if (nidx == 0 || nidx > UINT16_MAX) {
		snprintf(msg, msglen, "inode map: bad size of the index");
		return EBADMSG;
	}
	fs->fs_imap_nroot = (uint32_t)nidx * VIBEFS_IMAP_IDX_PER_BLOCK;
	fs->fs_imap_max = vibefs_imap_capacity(fs->fs_imap_nroot);
	sf = vibefs_os_alloc(sizeof(*sf));
	work = vibefs_os_alloc(3 * sizeof(*work));
	b = vibefs_os_alloc(2 * sizeof(*b));
	if (sf == NULL || work == NULL || b == NULL) {
		error = ENOMEM;
		snprintf(msg, msglen, "out of memory");
		goto out;
	}
	for (k = 0; k < fs->fs_imap_max && !end; k++) {
		vibefs_imap_path(fs->fs_imap_nroot, k, &path);
		i = path.root / VIBEFS_IMAP_IDX_PER_BLOCK;
		if (i != have) {
			error = vibefs_fs_bmap(fs, &ino, i, &addr, NULL);
			if (error == 0)
				error = vibefs_fs_read(fs, addr, sf);
			if (error == EINVAL || error == ENOENT)
				error = EBADMSG;
			if (error == 0) {
				chk = vibefs_hdr_check(sf, fs->fs_seed,
				    VIBEFS_MAGIC_SYSFILE, addr, &fs->fs_meta);
				if (chk != VIBEFS_CHK_OK ||
				    vibefs_le64_get(&sf->sf_hdr.h_owner) !=
				    num ||
				    vibefs_le16_get(&sf->sf_hdr.h_type) !=
				    VIBEFS_T_IMAP_INDEX)
					error = EBADMSG;
			}
			if (error != 0) {
				snprintf(msg, msglen, "inode map: block %u of "
				    "the index cannot be read", i);
				goto out;
			}
			have = i;
		}
		error = imap_entry(fs, sf, &path, work, k, &end);
		/*
		 * A node torn by a stop may be whole in the journal, which
		 * is replayed later: the map ends here for now.
		 */
		if (error != 0 && error != ENOMEM) {
			fs->fs_imap_trunc = 1;
			fs->fs_imap_lost++;
			error = 0;
			break;
		}
		if (error == 0 && !end)
			error = imap_load_block(fs, k, b);
		/*
		 * Each good block of the map is a different block of the
		 * disk; a run of bad ones is an index that names one
		 * thing many times, and would take all the memory.
		 */
		if (error == 0 && fs->fs_imap_lost > IMAP_LOST_MAX) {
			fs->fs_imap_trunc = 1;
			break;
		}
		if (error != 0) {
			snprintf(msg, msglen, error == ENOMEM ?
			    "out of memory" :
			    "inode map: a node of the index cannot be read");
			goto out;
		}
	}
out:
	if (sf != NULL)
		vibefs_os_free(sf, sizeof(*sf));
	if (work != NULL)
		vibefs_os_free(work, 3 * sizeof(*work));
	if (b != NULL)
		vibefs_os_free(b, 2 * sizeof(*b));
	if (error != 0)
		imap_drop_all(fs);
	return error;
}

int
vibefs_fs_read_inode(struct vibefs_fs *fs,
 vibefs_ino_t ino,
    struct vibefs_inode *out, int *chk)
{
	vibefs_baddr_t addr;
	uint8_t *blk;
	int error;

	error = vibefs_fs_ino_addr(fs, ino, &addr);
	if (error != 0)
		return error == ENOENT ? EINVAL : error;
	blk = vibefs_os_alloc(VIBEFS_META_SIZE);
	if (blk == NULL)
		return ENOMEM;
	error = vibefs_fs_read(fs, addr, blk);
	if (error == 0) {
		memcpy(out, blk + VIBEFS_INO_SLOT(ino) * VIBEFS_INODE_SIZE,
		    sizeof(*out));
		*chk = vibefs_inode_check(out, fs->fs_seed, ino);
	}
	vibefs_os_free(blk, VIBEFS_META_SIZE);
	return error;
}

static int
ext_map(const struct vibefs_extent *e, uint64_t off, vibefs_baddr_t *addr,
    uint32_t *contig)
{
	uint64_t start = vibefs_le64_get(&e->e_off);
	uint64_t a = vibefs_le64_get(&e->e_addr);
	uint32_t len = vibefs_le32_get(&e->e_len), delta;

	if (off < start || off - start >= len)
		return ENOENT;
	delta = (uint32_t)(off - start);
	if ((uint64_t)vibefs_baddr_block(a) + delta > UINT32_MAX)
		return EBADMSG;
	*addr = a + delta;
	if (contig != NULL)
		*contig = len - delta;
	return 0;
}

int
vibefs_fs_bmap(struct vibefs_fs *fs, const struct vibefs_inode *ino,
    uint64_t off, vibefs_baddr_t *addr, uint32_t *contig)
{
	struct vibefs_bt_ctx c;
	struct vibefs_extent e;
	uint64_t key;
	unsigned i, n, size;
	int error;

	switch (ino->i_format) {
	case VIBEFS_IFMT_EXTENTS:
		n = vibefs_le16_get(&ino->i_u.ext.ie_count);
		if (n > VIBEFS_INO_EXTENTS_MAX)
			return EBADMSG;
		for (i = 0; i < n; i++) {
			error = ext_map(&ino->i_u.ext.ie_ext[i], off, addr,
			    contig);
			if (error != ENOENT)
				return error;
		}
		return ENOENT;
	case VIBEFS_IFMT_EXTTREE:
		vibefs_fs_bt_ctx(fs, &c, vibefs_le64_get(&ino->i_ino),
		    VIBEFS_T_EXTENTS);
		error = vibefs_bt_lookup_iroot_cap(&c, &ino->i_u.root, off,
		    &key, &e, sizeof(e), &size);
		if (error != 0)
			return error;
		if (size != sizeof(e))
			return EBADMSG;
		if (vibefs_le64_get(&e.e_off) != key)
			return EBADMSG;
		return ext_map(&e, off, addr, contig);
	default:
		return EINVAL;
	}
}

/* Does the region of entry a start before that of b on the disks? */
static int
region_before(const struct vibefs_rmap_entry *map, uint32_t a, uint32_t b)
{
	uint32_t da = vibefs_le32_get(&map[a].rm_dev);
	uint32_t db = vibefs_le32_get(&map[b].rm_dev);

	if (da != db)
		return da < db;
	return vibefs_le64_get(&map[a].rm_pos) <
	    vibefs_le64_get(&map[b].rm_pos);
}

static void
region_sift(const struct vibefs_rmap_entry *map, uint32_t *at, uint32_t i,
    uint32_t n)
{
	uint32_t c, t;

	while (i < n / 2) {
		c = 2 * i + 1;
		if (c + 1 < n && region_before(map, at[c], at[c + 1]))
			c++;
		if (!region_before(map, at[i], at[c]))
			break;
		t = at[i];
		at[i] = at[c];
		at[c] = t;
		i = c;
	}
}

/*
 * Everything that addresses a disk or sizes memory comes from the region
 * map, and the disk may have been made to attack: each entry has to be a
 * region that can exist, the regions may not share blocks, and region 0
 * has to be the one the superblock named.
 */
static int
check_places(struct vibefs_fs *fs, const struct vibefs_rmap_entry *map,
    uint32_t n, char *msg, size_t msglen)
{
	uint32_t least = 1 + vibefs_bitmap_blocks(fs->fs_full);
	uint32_t i, m = 0, dev, size, t, *at;
	uint64_t pos, end;
	int error = 0;

	at = vibefs_os_alloc((size_t)n * sizeof(*at));
	if (at == NULL) {
		snprintf(msg, msglen, "out of memory");
		return ENOMEM;
	}
	for (i = 0; i < n; i++) {
		size = vibefs_le32_get(&map[i].rm_size);
		if (map[i].rm_state > VIBEFS_REGION_MOVING ||
		    size > fs->fs_full)
			goto bad;
		if (map[i].rm_state == VIBEFS_REGION_UNUSED ||
		    map[i].rm_state == VIBEFS_REGION_RETIRED)
			continue;
		dev = vibefs_le32_get(&map[i].rm_dev);
		pos = vibefs_le64_get(&map[i].rm_pos);
		if (dev >= fs->fs_ndisks || size < least ||
		    pos < VIBEFS_REGIONS_START ||
		    vibefs_le32_get(&fs->fs_members[dev].m_state) ==
		    VIBEFS_DEV_REMOVED)
			goto bad;
		/* A missing disk has no size, only positions that exist. */
		end = fs->fs_disks[dev].fd_dev != NULL ?
		    fs->fs_disks[dev].fd_part_blocks :
		    UINT64_MAX / VIBEFS_META_SIZE;
		if (pos > end || size > end - pos)
			goto bad;
		at[m++] = i;
	}
	for (i = m / 2; i-- > 0;)
		region_sift(map, at, i, m);
	for (i = m; i > 1; i--) {
		t = at[0];
		at[0] = at[i - 1];
		at[i - 1] = t;
		region_sift(map, at, 0, i - 1);
	}
	for (i = 1; i < m; i++)
		if (vibefs_le32_get(&map[at[i - 1]].rm_dev) ==
		    vibefs_le32_get(&map[at[i]].rm_dev) &&
		    vibefs_le64_get(&map[at[i - 1]].rm_pos) +
		    vibefs_le32_get(&map[at[i - 1]].rm_size) >
		    vibefs_le64_get(&map[at[i]].rm_pos)) {
			i = at[i];
			goto bad;
		}
	i = 0;
	if ((map[0].rm_state != VIBEFS_REGION_ACTIVE &&
	    map[0].rm_state != VIBEFS_REGION_DRAINING) ||
	    vibefs_le32_get(&map[0].rm_dev) != fs->fs_r0_dev ||
	    vibefs_le64_get(&map[0].rm_pos) != fs->fs_r0_pos)
		goto bad;
	goto out;
bad:
	snprintf(msg, msglen, "region map: entry %u cannot be right", i);
	error = EBADMSG;
out:
	vibefs_os_free(at, (size_t)n * sizeof(*at));
	return error;
}

/* Where the maps say region 0 is; the labels may not say so yet. */
static void
region0_follow(struct vibefs_fs *fs, const struct vibefs_rmap_entry *e)
{
	uint32_t dev = vibefs_le32_get(&e->rm_dev), d;
	uint64_t pos = vibefs_le64_get(&e->rm_pos);

	if (dev >= fs->fs_ndisks ||
	    (dev == fs->fs_r0_dev && pos == fs->fs_r0_pos))
		return;
	fs->fs_r0_dev = dev;
	fs->fs_r0_pos = pos;
	vibefs_le32_set(&fs->fs_sb.sb_region0_dev, dev);
	vibefs_le64_set(&fs->fs_sb.sb_region0_pos, pos);
	for (d = 0; d < fs->fs_ndisks; d++) {
		vibefs_le32_set(&fs->fs_disks[d].fd_sb.sb_region0_dev, dev);
		vibefs_le64_set(&fs->fs_disks[d].fd_sb.sb_region0_pos, pos);
	}
}

/*
 * A region that another one is moving into (VIBEFS_REGION_MOVING) shares its
 * place with it once the move is written: then what counts for it is the
 * place the other one left.
 */
static int
check_rmap(struct vibefs_fs *fs, const struct vibefs_rmap_entry *map,
    uint32_t n, char *msg, size_t msglen)
{
	struct vibefs_rmap_entry *m;
	uint32_t i, src;
	int error;

	m = vibefs_os_alloc((size_t)n * sizeof(*m));
	if (m == NULL) {
		snprintf(msg, msglen, "out of memory");
		return ENOMEM;
	}
	memcpy(m, map, (size_t)n * sizeof(*m));
	for (i = 0; i < n; i++) {
		if (map[i].rm_state != VIBEFS_REGION_MOVING)
			continue;
		src = vibefs_moving_src(&map[i]);
		if (i == 0 || src >= n || src == i ||
		    (map[src].rm_state != VIBEFS_REGION_ACTIVE &&
		    map[src].rm_state != VIBEFS_REGION_DRAINING))
			goto bad;
		if (vibefs_moving_done(&map[i], &map[src])) {
			vibefs_le32_set(&m[i].rm_dev,
			    vibefs_moving_dev(&map[i]));
			vibefs_le64_set(&m[i].rm_pos,
			    vibefs_moving_pos(&map[i]));
			vibefs_le32_set(&m[i].rm_size,
			    vibefs_moving_size(&map[i]));
			if (vibefs_le32_get(&map[src].rm_size) !=
			    vibefs_le32_get(&map[i].rm_size))
				goto bad;
		} else if (vibefs_moving_size(&map[i]) !=
		    vibefs_le32_get(&map[src].rm_size) ||
		    vibefs_moving_size(&map[i]) >
		    vibefs_le32_get(&map[i].rm_size) ||
		    vibefs_moving_dev(&map[i]) !=
		    vibefs_le32_get(&map[src].rm_dev) ||
		    vibefs_moving_pos(&map[i]) !=
		    vibefs_le64_get(&map[src].rm_pos)) {
			goto bad;
		}
	}
	error = check_places(fs, m, n, msg, msglen);
	goto out;
bad:
	snprintf(msg, msglen, "region map: entry %u cannot be right", i);
	error = EBADMSG;
out:
	vibefs_os_free(m, (size_t)n * sizeof(*m));
	return error;
}

/* A walk over every slot of the maps of the disks that are there. */
typedef int (*slot_fn)(void *arg, uint32_t d,
    const struct vibefs_dmap_entry *e);

static int
maps_walk(struct vibefs_fs *fs, struct vibefs_dmap_look *l, slot_fn fn,
    void *arg, char *msg, size_t msglen)
{
	uint32_t d, b, i, nb;
	int error;

	for (d = 0; d < fs->fs_ndisks; d++) {
		const struct vibefs_fs_disk *fd = &fs->fs_disks[d];

		if (fd->fd_dev == NULL)
			continue;
		if (!vibefs_dmap_sb_ok(&fd->fd_sb, fd->fd_part_blocks)) {
			snprintf(msg, msglen, "disk %u: the label places its "
			    "region map outside of it", d);
			return EBADMSG;
		}
		nb = vibefs_dmap_nblocks(&fd->fd_sb);
		for (b = 0; b < nb; b++) {
			error = vibefs_dmap_look(fs, d, b, l);
			if (error != 0) {
				snprintf(msg, msglen, "region map of disk %u: "
				    "block %u cannot be read", d, b);
				return error;
			}
			for (i = 0; i < VIBEFS_RMAP_PER_BLOCK; i++) {
				const struct vibefs_dmap_entry *e =
				    &l->dl_sf[l->dl_win].sf_u.dmap[i];

				if (e->de_state == VIBEFS_REGION_UNUSED)
					continue;
				/* Of a grow that stopped before the labels. */
				if (vibefs_dmap_uncommitted(&fs->fs_sb, e))
					continue;
				if ((e->de_state != VIBEFS_REGION_ACTIVE &&
				    e->de_state != VIBEFS_REGION_DRAINING &&
				    e->de_state != VIBEFS_REGION_MOVING) ||
				    vibefs_le32_get(&e->de_region) >=
				    VIBEFS_NREGIONS_MAX ||
				    fn(arg, d, e) != 0) {
					snprintf(msg, msglen, "region map of "
					    "disk %u: entry %u cannot be right",
					    d, b * (uint32_t)
					    VIBEFS_RMAP_PER_BLOCK + i);
					return EBADMSG;
				}
			}
		}
	}
	return 0;
}

struct map_build {
	struct vibefs_fs *mb_fs;
	struct vibefs_rmap_entry *mb_map;	/* mb_n entries */
	uint32_t	*mb_seq;		/* mb_n */
	uint32_t	mb_n;
	uint32_t	mb_max;			/* highest number + 1 */
	uint32_t	mb_nmoving;
};

static int
map_count(void *arg, uint32_t d, const struct vibefs_dmap_entry *e)
{
	struct map_build *mb = arg;
	uint32_t q = vibefs_le32_get(&e->de_region);
	uint32_t seq = vibefs_le32_get(&e->de_seq);

	(void)d;
	if (q >= mb->mb_max)
		mb->mb_max = q + 1;
	if (seq > mb->mb_fs->fs_map_seq)
		mb->mb_fs->fs_map_seq = seq;
	return 0;
}

static int
map_fill(void *arg, uint32_t d, const struct vibefs_dmap_entry *e)
{
	struct map_build *mb = arg;
	uint32_t q = vibefs_le32_get(&e->de_region);
	uint32_t seq = vibefs_le32_get(&e->de_seq);
	struct vibefs_rmap_entry *m;

	if (q >= mb->mb_n)
		return EBADMSG;
	m = &mb->mb_map[q];
	if (m->rm_state != VIBEFS_REGION_UNUSED && seq <= mb->mb_seq[q])
		return 0;
	mb->mb_seq[q] = seq;
	memset(m, 0, sizeof(*m));
	vibefs_le32_set(&m->rm_dev, d);
	m->rm_size = e->de_size;
	m->rm_pos = e->de_pos;
	m->rm_state = e->de_state;
	m->rm_progress = e->de_progress;
	if (e->de_state == VIBEFS_REGION_MOVING) {
		uint16_t md = vibefs_le16_get(&e->de_moving_dev);

		m->rm_reserved[4] = (uint8_t)md;
		m->rm_reserved[5] = (uint8_t)(md >> 8);
	}
	return 0;
}

/*
 * The number of the region that is moving into t, which its slot does not
 * name: the one that is in the place of t if the move is written, else the
 * one at the place that the slot says. t itself if there is none.
 */
static uint32_t
moving_source(const struct vibefs_rmap_entry *map, uint32_t n, uint32_t t)
{
	const struct vibefs_rmap_entry *e = &map[t];
	uint32_t r, found = t;

	for (r = 0; r < n; r++) {
		if (r == t || (map[r].rm_state != VIBEFS_REGION_ACTIVE &&
		    map[r].rm_state != VIBEFS_REGION_DRAINING))
			continue;
		if (vibefs_le32_get(&map[r].rm_dev) ==
		    vibefs_le32_get(&e->rm_dev) &&
		    vibefs_le64_get(&map[r].rm_pos) ==
		    vibefs_le64_get(&e->rm_pos))
			return r;
		if (vibefs_le32_get(&map[r].rm_dev) == vibefs_moving_dev(e) &&
		    vibefs_le64_get(&map[r].rm_pos) == vibefs_moving_pos(e))
			found = r;
	}
	return found;
}

/*
 * Loads the region maps of the disks into one vector by region number;
 * EBADMSG with a message if they are damaged. A number that no map has is
 * a region that is gone.
 */
static int
load_rmap(struct vibefs_fs *fs, char *msg, size_t msglen)
{
	struct vibefs_dmap_look *l;
	struct map_build mb;
	uint32_t n = vibefs_le32_get(&fs->fs_sb.sb_nregions), r;
	int error;

	memset(&mb, 0, sizeof(mb));
	mb.mb_fs = fs;
	l = vibefs_os_alloc(sizeof(*l));
	if (l == NULL) {
		snprintf(msg, msglen, "out of memory");
		return ENOMEM;
	}
	error = maps_walk(fs, l, map_count, &mb, msg, msglen);
	if (error != 0)
		goto out;
	mb.mb_n = mb.mb_max > n ? mb.mb_max : n;
	mb.mb_map = vibefs_os_alloc((size_t)mb.mb_n * sizeof(*mb.mb_map));
	mb.mb_seq = vibefs_os_alloc((size_t)mb.mb_n * sizeof(*mb.mb_seq));
	if (mb.mb_map == NULL || mb.mb_seq == NULL) {
		error = ENOMEM;
		snprintf(msg, msglen, "out of memory");
		goto out;
	}
	error = maps_walk(fs, l, map_fill, &mb, msg, msglen);
	if (error != 0)
		goto out;
	/*
	 * Region 0 of a disk that is missing: the superblock says where it
	 * was, which is what the second copy of the critical metadata is for.
	 */
	if (mb.mb_map[0].rm_state == VIBEFS_REGION_UNUSED &&
	    fs->fs_disks[fs->fs_r0_dev].fd_dev == NULL) {
		mb.mb_map[0].rm_state = VIBEFS_REGION_ACTIVE;
		vibefs_le32_set(&mb.mb_map[0].rm_dev, fs->fs_r0_dev);
		vibefs_le64_set(&mb.mb_map[0].rm_pos, fs->fs_r0_pos);
		vibefs_le32_set(&mb.mb_map[0].rm_size, fs->fs_full);
	}
	for (r = 0; r < mb.mb_n; r++) {
		struct vibefs_rmap_entry *m = &mb.mb_map[r];

		if (m->rm_state == VIBEFS_REGION_UNUSED) {
			m->rm_state = VIBEFS_REGION_RETIRED;
			continue;
		}
		if (m->rm_state != VIBEFS_REGION_MOVING)
			continue;
		/* A removal moves one region at a time. */
		if (++mb.mb_nmoving > VIBEFS_MEMBERS_MAX) {
			error = EBADMSG;
			snprintf(msg, msglen, "region map: too many regions "
			    "are moving");
			goto out;
		}
		uint32_t src = moving_source(mb.mb_map, mb.mb_n, r);

		m->rm_reserved[0] = (uint8_t)src;
		m->rm_reserved[1] = (uint8_t)(src >> 8);
		m->rm_reserved[2] = (uint8_t)(src >> 16);
		m->rm_reserved[3] = (uint8_t)(src >> 24);
	}
	/*
	 * The map is followed where the labels disagree on region 0: a
	 * removal that moved it stopped before the labels.
	 */
	if (mb.mb_map[0].rm_state == VIBEFS_REGION_ACTIVE ||
	    mb.mb_map[0].rm_state == VIBEFS_REGION_DRAINING)
		region0_follow(fs, &mb.mb_map[0]);
	error = check_rmap(fs, mb.mb_map, mb.mb_n, msg, msglen);
	if (error != 0)
		goto out;
	fs->fs_rmap = mb.mb_map;
	fs->fs_nregions = mb.mb_n;
	mb.mb_map = NULL;
out:
	if (mb.mb_map != NULL)
		vibefs_os_free(mb.mb_map, (size_t)mb.mb_n * sizeof(*mb.mb_map));
	if (mb.mb_seq != NULL)
		vibefs_os_free(mb.mb_seq, (size_t)mb.mb_n * sizeof(*mb.mb_seq));
	vibefs_os_free(l, sizeof(*l));
	return error;
}

int
vibefs_fs_open(struct vibefs_dev *const *devs, unsigned ndevs,
    struct vibefs_fs **fsp, char *msg, size_t msglen)
{
	return vibefs_fs_open_flags(devs, ndevs, 0, fsp, msg, msglen);
}

int
vibefs_fs_open_flags(struct vibefs_dev *const *devs, unsigned ndevs,
    int flags, struct vibefs_fs **fsp, char *msg, size_t msglen)
{
	struct vibefs_fs_disk *fds = NULL;
	struct vibefs_member *members = NULL;
	struct vibefs_fs *fs = NULL;
	const struct vibefs_sb *sb;
	char ubuf[VIBEFS_UUID_TEXT_LEN + 1];
	uint32_t nm, idx, d;
	unsigned i, newest = 0, ds, rs;
	size_t len;
	int error;

	*fsp = NULL;
	msg[0] = '\0';
	if (ndevs == 0)
		return EINVAL;
	fds = vibefs_os_alloc(ndevs * sizeof(*fds));
	members = vibefs_os_alloc(VIBEFS_MEMBERS_MAX * sizeof(*members));
	fs = vibefs_os_alloc(sizeof(*fs));
	if (fs != NULL) {
		vibefs_rwlock_init(&fs->fs_topo);
		vibefs_rwlock_init(&fs->fs_imap_lock);
		vibefs_mirror_init(&fs->fs_mirror);
	}
	if (fds == NULL || members == NULL || fs == NULL) {
		error = ENOMEM;
		snprintf(msg, msglen, "out of memory");
		goto out;
	}

	/* Labels of every device; the newest generation wins. */
	for (i = 0; i < ndevs; i++) {
		error = vibefs_fs_probe_dev(devs[i], &fds[i], NULL, &nm);
		if (error == ENOENT) {
			snprintf(msg, msglen, "%s: no valid Vibe FS label",
			    devs[i]->dv_name);
			goto out;
		}
		if (error != 0) {
			snprintf(msg, msglen, "%s: read failed (errno %d)",
			    devs[i]->dv_name, error);
			goto out;
		}
		if (fds[i].fd_lgen[fds[i].fd_label] >
		    fds[newest].fd_lgen[fds[newest].fd_label])
			newest = i;
	}
	sb = &fds[newest].fd_sb;
	for (i = 0; i < ndevs; i++) {
		if (!vibefs_uuid_equal(&fds[i].fd_sb.sb_fs_uuid,
		    &sb->sb_fs_uuid) || !vibefs_uuid_equal(
		    &fds[i].fd_sb.sb_hdr.h_fs_id, &sb->sb_hdr.h_fs_id)) {
			error = EINVAL;
			snprintf(msg, msglen, "%s: belongs to another file "
			    "system than %s", devs[i]->dv_name,
			    devs[newest]->dv_name);
			goto out;
		}
	}
	error = vibefs_fs_probe_dev(devs[newest], &fds[newest], members, &nm);
	if (error != 0) {
		snprintf(msg, msglen, "%s: read failed (errno %d)",
		    devs[newest]->dv_name, error);
		goto out;
	}

	fs->fs_sb = *sb;
	fs->fs_meta = sb->sb_hdr.h_fs_id;
	fs->fs_seed = vibefs_meta_crc_seed(&fs->fs_meta);
	fs->fs_ndisks = vibefs_le32_get(&sb->sb_ndisks);
	if (fs->fs_ndisks == 0 || fs->fs_ndisks != nm) {
		error = EBADMSG;
		snprintf(msg, msglen, "superblock says %u disks, member list "
		    "%u", fs->fs_ndisks, nm);
		goto out;
	}
	fs->fs_disks = vibefs_os_alloc(fs->fs_ndisks * sizeof(*fs->fs_disks));
	fs->fs_members = vibefs_os_alloc(fs->fs_ndisks *
	    sizeof(*fs->fs_members));
	if (fs->fs_disks == NULL || fs->fs_members == NULL) {
		error = ENOMEM;
		snprintf(msg, msglen, "out of memory");
		goto out;
	}
	memcpy(fs->fs_members, members, fs->fs_ndisks * sizeof(*members));

	/* Each device goes to the index its label gives. */
	for (i = 0; i < ndevs; i++) {
		idx = vibefs_le32_get(&fds[i].fd_sb.sb_dev_index);
		if (idx >= fs->fs_ndisks || !vibefs_uuid_equal(
		    &members[idx].m_dev_uuid, &fds[i].fd_sb.sb_dev_uuid)) {
			error = EINVAL;
			snprintf(msg, msglen, "%s: not in the member list",
			    devs[i]->dv_name);
			goto out;
		}
		if (fs->fs_disks[idx].fd_dev != NULL) {
			error = EINVAL;
			snprintf(msg, msglen, "%s: same disk as %s",
			    devs[i]->dv_name, fs->fs_disks[idx].fd_dev->dv_name);
			goto out;
		}
		fs->fs_disks[idx] = fds[i];
	}
	for (d = 0; d < fs->fs_ndisks; d++) {
		if (vibefs_le32_get(&members[d].m_state) == VIBEFS_DEV_REMOVED) {
			/*
			 * A disk that left but was not erased, given again:
			 * nothing is read from it or written to it.
			 */
			if (fs->fs_disks[d].fd_dev != NULL)
				vibefs_os_log(VIBEFS_LOG_WARN, "%s was taken "
				    "out of this file system: ignored",
				    fs->fs_disks[d].fd_dev->dv_name);
			fs->fs_disks[d].fd_dev = NULL;
			continue;
		}
		if (fs->fs_disks[d].fd_dev != NULL)
			continue;
		if (error == 0) {
			error = ENXIO;
			snprintf(msg, msglen, "missing disk(s):");
		}
		vibefs_uuid_format(&members[d].m_dev_uuid, ubuf);
		len = strlen(msg);
		if (len < msglen)
			snprintf(msg + len, msglen - len, " %u (%s)", d, ubuf);
		fs->fs_missing++;
	}
	if (error == ENXIO && (flags & VIBEFS_FS_DEGRADED))
		error = 0;	/* msg still names them */
	if (error != 0)
		goto out;

	/* Geometry and region 0. */
	ds = sb->sb_data_shift;
	rs = sb->sb_region_shift;
	if (sb->sb_meta_shift != VIBEFS_META_SHIFT ||
	    sb->sb_inode_shift != VIBEFS_INODE_SHIFT ||
	    ds < VIBEFS_DATA_SHIFT_MIN || ds > VIBEFS_DATA_SHIFT_MAX ||
	    rs < VIBEFS_REGION_SHIFT_MIN || rs > VIBEFS_REGION_SHIFT_MAX ||
	    rs < ds + 6) {
		error = EBADMSG;
		snprintf(msg, msglen, "superblock: bad geometry");
		goto out;
	}
	fs->fs_full = 1u << (rs - VIBEFS_META_SHIFT);
	fs->fs_dpb = 1u << (ds - VIBEFS_META_SHIFT);
	fs->fs_r0_dev = vibefs_le32_get(&sb->sb_region0_dev);
	fs->fs_r0_pos = vibefs_le64_get(&sb->sb_region0_pos);
	if (fs->fs_r0_dev >= fs->fs_ndisks ||
	    vibefs_le32_get(&sb->sb_nregions) == 0 ||
	    vibefs_le32_get(&sb->sb_nregions) > VIBEFS_NREGIONS_MAX) {
		error = EBADMSG;
		snprintf(msg, msglen, "superblock: bad region 0 or region "
		    "count");
		goto out;
	}
	error = load_rmap(fs, msg, msglen);
	if (error != 0)
		goto out;
	/*
	 * The second copy of the critical metadata (R31) is what lets a
	 * degraded open do without the disk of region 0, as long as the
	 * disk that holds the copy is there.
	 */
	error = vibefs_crit_init(fs, msg, msglen);
	if (error != 0)
		goto out;
	if (fs->fs_disks[fs->fs_r0_dev].fd_dev == NULL &&
	    !((flags & VIBEFS_FS_DEGRADED) &&
	    fs->fs_disks[fs->fs_crit.cr_dev].fd_dev != NULL)) {
		error = ENXIO;
		snprintf(msg, msglen, "missing disk %u holds region 0",
		    fs->fs_r0_dev);
		goto out;
	}
	error = vibefs_fs_imap_load(fs, msg, msglen);
	if (error != 0)
		goto out;
	*fsp = fs;
	fs = NULL;
out:
	if (fs != NULL)
		vibefs_fs_close(fs);
	if (members != NULL)
		vibefs_os_free(members, VIBEFS_MEMBERS_MAX * sizeof(*members));
	if (fds != NULL)
		vibefs_os_free(fds, ndevs * sizeof(*fds));
	return error;
}

void
vibefs_fs_close(struct vibefs_fs *fs)
{
	if (fs->fs_rmap != NULL)
		vibefs_os_free(fs->fs_rmap,
		    fs->fs_nregions * sizeof(*fs->fs_rmap));
	if (fs->fs_members != NULL)
		vibefs_os_free(fs->fs_members,
		    fs->fs_ndisks * sizeof(*fs->fs_members));
	if (fs->fs_disks != NULL)
		vibefs_os_free(fs->fs_disks,
		    fs->fs_ndisks * sizeof(*fs->fs_disks));
	vibefs_crit_destroy(fs);
	imap_drop_all(fs);
	vibefs_rwlock_destroy(&fs->fs_imap_lock);
	vibefs_rwlock_destroy(&fs->fs_topo);
	vibefs_mirror_destroy(&fs->fs_mirror);
	vibefs_os_free(fs, sizeof(*fs));
}
