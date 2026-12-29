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
 * Mounting and unmounting: the labels say dirty while mounted and clean
 * after, in every disk and both copies; the heartbeat moves; a second
 * mount is refused while the first is alive and after a crash; read-only
 * mounts write nothing; feature bits, missing disks and write errors.
 *
 * Two machines are played by two host ids. Heartbeats run every 20 ms
 * for the mount that holds the file system and every 100 ms for the one
 * that tries to take it, so the first beats many times while the second
 * waits.
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vibefs_cache.h"
#include "vibefs_check.h"
#include "vibefs_fsread.h"
#include "vibefs_meta.h"
#include "vibefs_mount.h"

#include "vibefs_test.h"
#include "vibefs_testimg.h"

#define ROOT_INO	VIBEFS_SINO_ROOT
#define MS		1000000ull
#define HOLD_NS		(20 * MS)	/* heartbeat of the holder */
#define TAKE_NS		(100 * MS)	/* heartbeat of the one that tries */
#define NOWAIT_NS	(30000 * MS)	/* the same, where no wait is due */

static const uint8_t host_a[16] = { 0xa1, 0xa2, 0xa3, 0xa4, 5, 6, 7, 8,
    9, 10, 11, 12, 13, 14, 15, 16 };
static const uint8_t host_b[16] = { 0xb1, 0xb2, 0xb3, 0xb4, 5, 6, 7, 8,
    9, 10, 11, 12, 13, 14, 15, 16 };

static struct timg ti;
static char msg[256];

static int
mnt(struct vibefs_dev *const *devs, unsigned n, int flags, int b,
    uint64_t hb_ns, struct vibefs_mount **mp)
{
	struct vibefs_mount_args a;

	vibefs_mount_defaults(&a);
	a.ma_flags = flags;
	a.ma_heartbeat_ns = hb_ns;
	a.ma_host_id = b ? host_b : host_a;
	a.ma_host_name = b ? "host-b" : "host-a";
	return vibefs_mount(devs, n, &a, mp, msg, sizeof(msg));
}

static int
mnt_all(int flags, int b, uint64_t hb_ns, struct vibefs_mount **mp)
{
	return mnt(ti.dev, (unsigned)ti.n, flags, b, hb_ns, mp);
}

/* Both labels of every disk: valid, same generation and state. */
static int
labels_are(uint64_t gen, uint32_t state)
{
	struct vibefs_sb *sb = malloc(sizeof(*sb));
	struct vibefs_member *mem = malloc(VIBEFS_MEMBERS_MAX * sizeof(*mem));
	uint32_t nm;
	int i, l, ok = 1;

	for (i = 0; i < ti.n; i++)
		for (l = 0; l < 2; l++) {
			if (timg_label(ti.dev[i], l, sb, mem, &nm) !=
			    VIBEFS_CHK_OK ||
			    vibefs_le64_get(&sb->sb_hdr.h_version) != gen ||
			    vibefs_le32_get(&sb->sb_state) != state)
				ok = 0;
		}
	free(mem);
	free(sb);
	return ok;
}

/* The primary label of disk 0. */
static void
label0(struct vibefs_sb *sb)
{
	struct vibefs_member *mem = malloc(VIBEFS_MEMBERS_MAX * sizeof(*mem));
	uint32_t nm;

	CHECK(timg_label(ti.dev[0], 0, sb, mem, &nm) == VIBEFS_CHK_OK);
	free(mem);
}

static unsigned
writes_all(void)
{
	unsigned n = 0;
	int i;

	for (i = 0; i < ti.n; i++)
		n += wdev_writes(ti.w[i]);
	return n;
}

/* The heartbeat counter, read through a mount's file system. */
static uint64_t
hb_counter(struct vibefs_mount *m)
{
	struct vibefs_hb_slot hb;

	if (vibefs_fs_read(m->mnt_fs, m->mnt_hb_addr, &hb) != 0 ||
	    vibefs_hdr_check(&hb, m->mnt_fs->fs_seed, VIBEFS_MAGIC_HEARTBEAT,
	    m->mnt_hb_addr, &m->mnt_fs->fs_meta) != VIBEFS_CHK_OK)
		return 0;
	return vibefs_le64_get(&hb.hb_counter);
}

static void
report(void *arg, const char *problem)
{
	(void)arg;
	fprintf(stderr, "check: %s\n", problem);
}

/* vibefs_check finds nothing wrong. */
static int
fs_checks(void)
{
	struct vibefs_fs *fs;
	unsigned np = 1;

	if (vibefs_fs_open(ti.dev, (unsigned)ti.n, &fs, msg, sizeof(msg)) != 0)
		return 0;
	if (vibefs_check(fs, report, NULL, &np) != 0)
		np = 1;
	vibefs_fs_close(fs);
	return np == 0;
}

/* Root inode gid, read straight from the disk. */
static uint32_t
root_gid_on_disk(uint64_t *version)
{
	struct vibefs_fs *fs;
	struct vibefs_inode ino;
	uint32_t gid = 0xffffffffu;
	int chk;

	if (vibefs_fs_open(ti.dev, (unsigned)ti.n, &fs, msg, sizeof(msg)) != 0)
		return gid;
	if (vibefs_fs_read_inode(fs, ROOT_INO, &ino, &chk) == 0 &&
	    chk == VIBEFS_CHK_OK) {
		gid = vibefs_le32_get(&ino.i_gid);
		*version = vibefs_le64_get(&ino.i_version);
	}
	vibefs_fs_close(fs);
	return gid;
}

static int
set_root_gid(struct vibefs_mount *m, uint32_t gid)
{
	struct vibefs_inode ino;
	int error;

	error = vibefs_cache_read_inode(m->mnt_cache, ROOT_INO, &ino);
	if (error != 0)
		return error;
	vibefs_le32_set(&ino.i_gid, gid);
	return vibefs_cache_write_inode(m->mnt_cache, ROOT_INO, &ino);
}

static void
test_clean_cycle(void)
{
	struct vibefs_mount *m = NULL;
	struct vibefs_sb sb;
	uint64_t gen, c1, c2, v0 = 0, v1 = 0;
	uint32_t count;

	label0(&sb);
	gen = vibefs_le64_get(&sb.sb_hdr.h_version);
	count = vibefs_le32_get(&sb.sb_mount_count);
	CHECK(vibefs_le32_get(&sb.sb_state) == VIBEFS_SB_CLEAN);
	CHECK(vibefs_le64_get(&sb.sb_compat) & VIBEFS_COMPAT_MULTIHOST);
	CHECK(labels_are(gen, VIBEFS_SB_CLEAN));
	(void)root_gid_on_disk(&v0);

	/* Mounted: dirty everywhere, one generation more, this machine. */
	CHECK(mnt_all(0, 0, HOLD_NS, &m) == 0);
	if (m == NULL)
		return;
	CHECK(!m->mnt_rdonly && m->mnt_multihost && m->mnt_hb_running);
	CHECK(labels_are(gen + 1, VIBEFS_SB_DIRTY));
	label0(&sb);
	CHECK(vibefs_le32_get(&sb.sb_mount_count) == count + 1);
	CHECK(memcmp(sb.sb_last_host.b, host_a, 16) == 0);
	CHECK(strcmp((const char *)sb.sb_last_hostname, "host-a") == 0);

	/* The heartbeat moves. */
	c1 = hb_counter(m);
	ti_sleep_ms(200);
	c2 = hb_counter(m);
	CHECK(c1 >= 1 && c2 > c1);

	/* A change through the cache reaches the disk at unmount. */
	CHECK(set_root_gid(m, 4321) == 0);
	CHECK(root_gid_on_disk(&v1) != 4321);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(labels_are(gen + 2, VIBEFS_SB_CLEAN));
	label0(&sb);
	CHECK(vibefs_le32_get(&sb.sb_mount_count) == count + 1);
	CHECK(root_gid_on_disk(&v1) == 4321 && v1 == v0 + 1);
	CHECK(fs_checks());

	/* Clean again: mounts with no force, by the other machine too. */
	CHECK(mnt_all(0, 1, HOLD_NS, &m) == 0);
	if (m != NULL) {
		CHECK(labels_are(gen + 3, VIBEFS_SB_DIRTY));
		label0(&sb);
		CHECK(memcmp(sb.sb_last_host.b, host_b, 16) == 0);
		CHECK(vibefs_mount_sync(m) == 0);
		CHECK(vibefs_unmount(m) == 0);
	}
	CHECK(labels_are(gen + 4, VIBEFS_SB_CLEAN));
	CHECK(fs_checks());
}

static void
test_readonly(void)
{
	struct vibefs_mount *m = NULL;
	struct vibefs_inode ino;
	struct vibefs_sb sb;
	unsigned w0 = writes_all();
	uint64_t gen;

	label0(&sb);
	gen = vibefs_le64_get(&sb.sb_hdr.h_version);
	CHECK(mnt_all(VIBEFS_MNT_RDONLY, 0, HOLD_NS, &m) == 0);
	if (m == NULL)
		return;
	CHECK(m->mnt_rdonly && !m->mnt_hb_running);
	CHECK(vibefs_cache_read_inode(m->mnt_cache, ROOT_INO, &ino) == 0);
	CHECK(vibefs_cache_write_inode(m->mnt_cache, ROOT_INO, &ino) ==
	    EROFS);
	ti_sleep_ms(50);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(writes_all() == w0);
	CHECK(labels_are(gen, VIBEFS_SB_CLEAN));
}

/* cachemin, cachemax and cache: the bounds the mounted cache gets. */
static void
cache_case(struct vibefs_mount_args *a, int error, unsigned min, unsigned max)
{
	struct vibefs_dev *devs[TI_MAXDISKS];
	struct vibefs_mount *m = NULL;
	struct vibefs_cache_stats st;
	int i;

	for (i = 0; i < ti.n; i++)
		devs[i] = ti.dev[i];
	a->ma_flags = VIBEFS_MNT_RDONLY;
	a->ma_host_id = host_a;
	a->ma_host_name = "host-a";
	CHECK(vibefs_mount(devs, (unsigned)ti.n, a, &m, msg, sizeof(msg)) == error);
	if (m == NULL)
		return;
	vibefs_cache_get_stats(m->mnt_cache, &st);
	if (max != 0)
		CHECK(st.cs_min == min && st.cs_max == max);
	else
		CHECK(st.cs_min > 0 && st.cs_min <= st.cs_max);
	CHECK(vibefs_unmount(m) == 0);
}

static void
test_cache_bounds(void)
{
	const unsigned mib = (1u << 20) / VIBEFS_META_SIZE;
	struct vibefs_mount_args a;

	vibefs_mount_defaults(&a);
	cache_case(&a, 0, 0, 0);
	vibefs_mount_defaults(&a);
	a.ma_cache_bytes = 8ull << 20;
	cache_case(&a, 0, 8 * mib, 8 * mib);
	vibefs_mount_defaults(&a);
	a.ma_cache_min = 2ull << 20;
	a.ma_cache_max = 16ull << 20;
	cache_case(&a, 0, 2 * mib, 16 * mib);
	/* One bound alone: the other gives way. */
	vibefs_mount_defaults(&a);
	a.ma_cache_max = 4ull << 20;
	cache_case(&a, 0, 4 * mib, 4 * mib);
	vibefs_mount_defaults(&a);
	a.ma_cache_min = 4ull << 20;
	a.ma_cache_max = 2ull << 20;
	cache_case(&a, EINVAL, 0, 0);
	vibefs_mount_defaults(&a);
	a.ma_cache_max_pct = 101;
	cache_case(&a, EINVAL, 0, 0);
	vibefs_mount_defaults(&a);
	a.ma_cache_min_pct = 1;
	a.ma_cache_max_pct = 2;
	cache_case(&a, 0, 0, 0);
}

static void
test_double_mount(void)
{
	struct vibefs_mount *a = NULL, *b = NULL;
	struct vibefs_sb sb;
	uint64_t gen;

	CHECK(mnt_all(0, 0, HOLD_NS, &a) == 0);
	if (a == NULL)
		return;
	label0(&sb);
	gen = vibefs_le64_get(&sb.sb_hdr.h_version);

	/* The other machine sees the heartbeat move and keeps off. */
	CHECK(mnt_all(0, 1, TAKE_NS, &b) == EBUSY && b == NULL);
	CHECK(strstr(msg, "host-a") != NULL);
	/* So does the same machine. */
	CHECK(mnt_all(0, 0, TAKE_NS, &b) == EBUSY && b == NULL);
	CHECK(labels_are(gen, VIBEFS_SB_DIRTY));

	/* Read-only is always allowed. */
	CHECK(mnt_all(VIBEFS_MNT_RDONLY, 1, TAKE_NS, &b) == 0);
	if (b != NULL)
		CHECK(vibefs_unmount(b) == 0);

	CHECK(vibefs_unmount(a) == 0);
	CHECK(labels_are(gen + 1, VIBEFS_SB_CLEAN));
}

static void
test_crash(void)
{
	struct vibefs_mount *m = NULL;
	struct vibefs_sb sb;
	uint64_t gen, t0, v = 0;
	unsigned w0;

	CHECK(mnt_all(0, 0, HOLD_NS, &m) == 0);
	if (m == NULL)
		return;
	CHECK(set_root_gid(m, 777) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	vibefs_mount_drop(m);
	label0(&sb);
	gen = vibefs_le64_get(&sb.sb_hdr.h_version);
	CHECK(labels_are(gen, VIBEFS_SB_DIRTY));
	CHECK(root_gid_on_disk(&v) == 777);

	/*
	 * Heartbeat still: waits two intervals, then mounts, with no force:
	 * the journal is what mends a stop.
	 */
	t0 = vibefs_os_monotime_ns();
	m = NULL;
	CHECK(mnt_all(0, 1, TAKE_NS, &m) == 0);
	CHECK(vibefs_os_monotime_ns() - t0 >= 2 * TAKE_NS);
	CHECK(labels_are(gen + 1, VIBEFS_SB_DIRTY));
	if (m != NULL)
		vibefs_mount_drop(m);

	/* Read-only works, and writes nothing. */
	w0 = writes_all();
	m = NULL;
	CHECK(mnt_all(VIBEFS_MNT_RDONLY, 1, TAKE_NS, &m) == 0);
	if (m != NULL)
		CHECK(vibefs_unmount(m) == 0);
	CHECK(writes_all() == w0);

	/* Force: mounts at once, dirty, and is clean after. */
	m = NULL;
	t0 = vibefs_os_monotime_ns();
	CHECK(mnt_all(VIBEFS_MNT_FORCE, 0, NOWAIT_NS, &m) == 0);
	CHECK(vibefs_os_monotime_ns() - t0 < NOWAIT_NS);
	CHECK(labels_are(gen + 2, VIBEFS_SB_DIRTY));
	if (m != NULL)
		CHECK(vibefs_unmount(m) == 0);
	CHECK(labels_are(gen + 3, VIBEFS_SB_CLEAN));
	CHECK(fs_checks());
}

static void
set_incompat(struct vibefs_sb *sb)
{
	vibefs_le64_set(&sb->sb_incompat,
	    VIBEFS_INCOMPAT_LOG | VIBEFS_INCOMPAT_CLUSTER);
}

static void
set_ro_compat(struct vibefs_sb *sb)
{
	vibefs_le64_set(&sb->sb_ro_compat, VIBEFS_RO_COMPAT_XATTR);
}

static void
set_format(struct vibefs_sb *sb)
{
	vibefs_le32_set(&sb->sb_format, VIBEFS_FORMAT_VERSION + 1);
}

static void
reset_features(struct vibefs_sb *sb)
{
	vibefs_le64_set(&sb->sb_incompat, VIBEFS_INCOMPAT_LOG);
	vibefs_le64_set(&sb->sb_ro_compat, 0);
	vibefs_le32_set(&sb->sb_format, VIBEFS_FORMAT_VERSION);
}

static void
test_features(void)
{
	struct vibefs_mount *m = NULL;
	unsigned w0;

	timg_edit_labels(&ti, set_incompat);
	w0 = writes_all();
	CHECK(mnt_all(0, 0, HOLD_NS, &m) == ENOTSUP && m == NULL);
	CHECK(mnt_all(VIBEFS_MNT_RDONLY, 0, HOLD_NS, &m) == ENOTSUP);
	CHECK(mnt_all(VIBEFS_MNT_FORCE, 0, HOLD_NS, &m) == ENOTSUP);
	CHECK(writes_all() == w0);
	timg_edit_labels(&ti, reset_features);

	timg_edit_labels(&ti, set_ro_compat);
	w0 = writes_all();
	CHECK(mnt_all(0, 0, HOLD_NS, &m) == EROFS && m == NULL);
	CHECK(strstr(msg, "ro_compat") != NULL);
	CHECK(writes_all() == w0);
	CHECK(mnt_all(VIBEFS_MNT_RDONLY, 0, HOLD_NS, &m) == 0);
	if (m != NULL)
		CHECK(vibefs_unmount(m) == 0);
	timg_edit_labels(&ti, reset_features);

	timg_edit_labels(&ti, set_format);
	m = NULL;
	CHECK(mnt_all(VIBEFS_MNT_RDONLY, 0, HOLD_NS, &m) == EINVAL &&
	    m == NULL);
	timg_edit_labels(&ti, reset_features);

	CHECK(mnt_all(0, 0, HOLD_NS, &m) == 0);
	if (m != NULL)
		CHECK(vibefs_unmount(m) == 0);
}

static void
test_write_errors(void)
{
	struct vibefs_mount *m = NULL;
	struct vibefs_fs_disk *fd;
	struct vibefs_sb sb;
	uint64_t gen, v = 0, lo, hi;

	CHECK(mnt_all(0, 0, HOLD_NS, &m) == 0);
	if (m == NULL)
		return;
	label0(&sb);
	gen = vibefs_le64_get(&sb.sb_hdr.h_version);
	CHECK(set_root_gid(m, 999) == 0);
	wdev_set_fail(ti.w[0], 1);
	CHECK(vibefs_unmount(m) == EIO);
	wdev_set_fail(ti.w[0], 0);
	CHECK(labels_are(gen, VIBEFS_SB_DIRTY));
	CHECK(root_gid_on_disk(&v) != 999);

	/* Labels cannot be written: the mount fails, nothing changes. */
	wdev_set_fail(ti.w[0], 1);
	m = NULL;
	CHECK(mnt_all(VIBEFS_MNT_FORCE, 0, HOLD_NS, &m) == EIO && m == NULL);
	wdev_set_fail(ti.w[0], 0);
	CHECK(labels_are(gen, VIBEFS_SB_DIRTY));

	CHECK(mnt_all(VIBEFS_MNT_FORCE, 0, HOLD_NS, &m) == 0);
	if (m != NULL)
		CHECK(vibefs_unmount(m) == 0);
	CHECK(labels_are(gen + 2, VIBEFS_SB_CLEAN));
	CHECK(fs_checks());

	/* Only the metadata fails: the labels must still say dirty. */
	m = NULL;
	CHECK(mnt_all(0, 0, HOLD_NS, &m) == 0);
	if (m == NULL)
		return;
	fd = &m->mnt_fs->fs_disks[0];
	lo = fd->fd_part_off + (VIBEFS_LABEL_PRIMARY + VIBEFS_LABEL_BLOCKS) *
	    (uint64_t)VIBEFS_META_SIZE;
	hi = fd->fd_part_off + vibefs_label_backup_pos(fd->fd_part_blocks) *
	    (uint64_t)VIBEFS_META_SIZE;
	CHECK(set_root_gid(m, 998) == 0);
	wdev_set_fail_range(ti.w[0], 1, lo, hi);
	CHECK(vibefs_unmount(m) == EIO);
	wdev_set_fail(ti.w[0], 0);
	CHECK(labels_are(gen + 3, VIBEFS_SB_DIRTY));
	CHECK(root_gid_on_disk(&v) != 998);
	m = NULL;
	CHECK(mnt_all(VIBEFS_MNT_FORCE, 0, HOLD_NS, &m) == 0);
	if (m != NULL)
		CHECK(vibefs_unmount(m) == 0);
	CHECK(labels_are(gen + 5, VIBEFS_SB_CLEAN));
}

/* Without MULTIHOST: no heartbeat, and a dirty file system mounts
 * at once, its journal replayed. */
static void
test_no_multihost(void)
{
	struct vibefs_mount *m = NULL;
	struct vibefs_sb sb;
	uint64_t t0;

	timg_make(&ti, "test-mount-nomh", 1, 64 * TI_MIB, 0);
	label0(&sb);
	CHECK(!(vibefs_le64_get(&sb.sb_compat) & VIBEFS_COMPAT_MULTIHOST));
	CHECK(mnt_all(0, 0, TAKE_NS, &m) == 0);
	if (m != NULL) {
		CHECK(!m->mnt_multihost && !m->mnt_hb_running);
		vibefs_mount_drop(m);
	}
	m = NULL;
	t0 = vibefs_os_monotime_ns();
	CHECK(mnt_all(0, 1, NOWAIT_NS, &m) == 0);
	CHECK(vibefs_os_monotime_ns() - t0 < NOWAIT_NS);
	if (m != NULL)
		vibefs_mount_drop(m);
	m = NULL;
	CHECK(mnt_all(VIBEFS_MNT_FORCE, 1, TAKE_NS, &m) == 0);
	if (m != NULL)
		CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_checks());
	timg_close(&ti);
}

/* A region that lives on disk d. */
static int
region_on(struct vibefs_fs *fs, uint32_t d, uint32_t *rp)
{
	uint32_t r;

	for (r = 0; r < fs->fs_nregions; r++)
		if (vibefs_le32_get(&fs->fs_rmap[r].rm_dev) == d) {
			*rp = r;
			return 1;
		}
	return 0;
}

static void
test_disks(void)
{
	struct vibefs_mount *m = NULL;
	struct vibefs_dev *some[2];
	struct vibefs_sb sb;
	uint8_t blk[VIBEFS_META_SIZE];
	uint64_t gen;
	uint32_t r0, other, r = 0;
	int i, j;

	timg_make(&ti, "test-mount-3", 3, 64 * TI_MIB, 1);
	label0(&sb);
	gen = vibefs_le64_get(&sb.sb_hdr.h_version);
	CHECK(labels_are(gen, VIBEFS_SB_CLEAN));

	CHECK(mnt_all(0, 0, HOLD_NS, &m) == 0);
	if (m == NULL)
		return;
	r0 = m->mnt_fs->fs_r0_dev;
	CHECK(labels_are(gen + 1, VIBEFS_SB_DIRTY));
	/* A region of the disk that is left out below. */
	CHECK(region_on(m->mnt_fs, (r0 + 1) % 3, &r));
	CHECK(vibefs_unmount(m) == 0);
	CHECK(labels_are(gen + 2, VIBEFS_SB_CLEAN));
	CHECK(fs_checks());

	/* One disk missing: refused, unless degraded, which is read-only. */
	other = (r0 + 1) % 3;
	for (i = 0, j = 0; i < 3; i++)
		if ((uint32_t)i != other)
			some[j++] = ti.dev[i];
	m = NULL;
	CHECK(mnt(some, 2, 0, 0, HOLD_NS, &m) == ENXIO && m == NULL);
	CHECK(mnt(some, 2, VIBEFS_MNT_DEGRADED, 0, HOLD_NS, &m) == 0);
	if (m != NULL) {
		CHECK(m->mnt_rdonly && m->mnt_fs->fs_missing == 1);
		CHECK(vibefs_cache_read(m->mnt_cache, vibefs_baddr(r, 0),
		    VIBEFS_MAGIC_BTNODE, blk) == ENXIO);
		CHECK(vibefs_cache_read_inode(m->mnt_cache, ROOT_INO,
		    (struct vibefs_inode *)(void *)blk) == 0);
		CHECK(vibefs_unmount(m) == 0);
	}
	CHECK(labels_are(gen + 2, VIBEFS_SB_CLEAN));

	/*
	 * Without the disk of region 0 the file system is still described by
	 * the second copy of its critical metadata (R31): it mounts, read
	 * only, but what lives in region 0 is out of reach.
	 */
	for (i = 0, j = 0; i < 3; i++)
		if ((uint32_t)i != r0)
			some[j++] = ti.dev[i];
	m = NULL;
	CHECK(mnt(some, 2, 0, 0, HOLD_NS, &m) == ENXIO && m == NULL);
	CHECK(strstr(msg, "missing disk") != NULL);
	m = NULL;
	CHECK(mnt(some, 2, VIBEFS_MNT_DEGRADED, 0, HOLD_NS, &m) == 0);
	if (m != NULL) {
		CHECK(m->mnt_rdonly && m->mnt_fs->fs_missing == 1);
		CHECK(vibefs_unmount(m) == 0);
	}
	timg_close(&ti);
}

int
main(void)
{
	timg_make(&ti, "test-mount", 1, 64 * TI_MIB, 1);
	test_clean_cycle();
	test_readonly();
	test_cache_bounds();
	test_double_mount();
	test_crash();
	test_features();
	test_write_errors();
	timg_close(&ti);
	test_no_multihost();
	test_disks();
	return TEST_DONE("test_mount");
}
