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
 * vibefs_ctl (scan, grow, recreate) on images:
 *
 *  - scan: one file system, a missing disk, a blank device, a dirty one,
 *    duplicates (storage copies) in any order; nothing is written;
 *  - grow with a new disk (1 and several disks, 4 and 64 KiB data
 *    blocks, with and without multi-host) while mounted: what changes
 *    (disks, regions, free space), a plan that writes nothing, the files
 *    that were there and the ones written after, vibefs_check, a mount
 *    afterwards; the second copy of the critical metadata moving when it
 *    must (R31) and staying when it need not;
 *  - a LUN that grew: the GPT at the new end, the backup label at the new
 *    end, the old ones gone; a growth smaller than a region; nothing to do;
 *  - refusals: a device that holds data (and forcing it), a device that is
 *    already a member, one too small, a read-only mount, a much larger disk and reused numbers
 *    (the grow is cut at what the tables can describe);
 *  - a grow while another thread creates files;
 *  - a stop at every write of a grow (new disk and LUN), then the grow
 *    again, offline, and the file system checked;
 *  - recreate: a copy of the disks gets another identity (on the same
 *    machine as the original), original and copy mounted together, the
 *    refusals, a stop at every write of it and the resume, the freeze mark.
 */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "vibefs_check.h"
#include "vibefs_ctl.h"
#include "vibefs_ctlsock.h"
#include "vibefs_dir.h"
#include "vibefs_fsck.h"
#include "vibefs_gpt.h"
#include "vibefs_inode.h"
#include "vibefs_journal.h"
#include "vibefs_meta.h"
#include "vibefs_mkfs.h"
#include "vibefs_mount.h"
#include "vibefs_user.h"
#include "vibefs_uuid.h"

#include "vibefs_test.h"
#include "vibefs_testimg.h"

#define MIB		(1ull << 20)
#define MS		1000000ull

static const uint8_t host[16] = { 0xc1, 0xc2, 0xc3, 0xc4, 5, 6, 7, 8,
    9, 10, 11, 12, 13, 14, 15, 16 };

static char msg[512];
static char probs[16384];

/* Extra images: new disks, and copies. */
struct disk {
	char		path[200];
	struct wdev	*w;
};

static void
disk_make(struct disk *d, const char *tag, int idx, uint64_t size)
{
	const char *dir = getenv("TMPDIR");

	if (dir == NULL || strlen(dir) > 100)
		dir = "/tmp";
	snprintf(d->path, sizeof(d->path), "%s/vibefs-%s-%ld-x%d", dir, tag,
	    (long)getpid(), idx);
	unlink(d->path);
	CHECK(vibefs_user_image_create(d->path, size) == 0);
	d->w = wdev_open(d->path, 512);
	CHECK(d->w != NULL);
	if (d->w == NULL)
		exit(1);
}

static void
disk_close(struct disk *d)
{
	if (d->w != NULL)
		vibefs_dev_close(&d->w->w_dev);
	d->w = NULL;
	unlink(d->path);
}

static struct vibefs_dev *
dv(struct disk *d)
{
	return &d->w->w_dev;
}

/* Copies an image, skipping the holes. */
static void
copy_image(const char *from, const char *to)
{
	static uint8_t buf[MIB];
	int in = open(from, O_RDONLY), out;
	off_t size, off;
	ssize_t n;
	size_t i;

	CHECK(in >= 0);
	unlink(to);
	out = open(to, O_RDWR | O_CREAT | O_TRUNC, 0600);
	CHECK(out >= 0);
	if (in < 0 || out < 0)
		exit(1);
	size = lseek(in, 0, SEEK_END);
	CHECK(ftruncate(out, size) == 0);
	for (off = 0; off < size; off += n) {
		n = pread(in, buf, sizeof(buf), off);
		CHECK(n > 0);
		if (n <= 0)
			break;
		for (i = 0; i < (size_t)n && buf[i] == 0; i++)
			;
		if (i < (size_t)n)
			CHECK(pwrite(out, buf, (size_t)n, off) == n);
	}
	close(in);
	close(out);
}

/* ------------------------------------------------------------------ */
/* helpers */

static void
report(void *arg, const char *problem)
{
	unsigned *n = arg;
	size_t l = strlen(probs), p = strlen(problem);

	if (l + p + 2 < sizeof(probs)) {
		memcpy(probs + l, problem, p);
		probs[l + p] = '\n';
		probs[l + p + 1] = '\0';
	}
	(*n)++;
}

/* How many of the problems in probs are blocks that nothing uses. */
static int
leaks(void)
{
	const char *p = probs;
	int n = 0;

	while ((p = strstr(p, "marked in use but used by nothing")) != NULL) {
		n++;
		p++;
	}
	return n;
}

/* Problems vibefs_check finds, in probs; -1 if the file system cannot be opened. */
static int
problems(struct vibefs_dev *const *devs, unsigned n)
{
	struct vibefs_fs *fs;
	unsigned cnt = 0, np;
	int error;

	probs[0] = '\0';
	if (vibefs_fs_open(devs, n, &fs, msg, sizeof(msg)) != 0)
		return -1;
	error = vibefs_check(fs, report, &cnt, &np);
	vibefs_fs_close(fs);
	return error != 0 ? -1 : (int)cnt;
}

static int
mount_flags(struct vibefs_dev *const *devs, unsigned n, int flags,
    struct vibefs_mount **mp)
{
	struct vibefs_mount_args a;

	vibefs_mount_defaults(&a);
	a.ma_flags = flags;
	a.ma_writeback_ns = 3600000 * MS;
	a.ma_host_id = host;
	a.ma_host_name = "host-c";
	*mp = NULL;
	return vibefs_mount(devs, n, &a, mp, msg, sizeof(msg));
}

static void
pat(uint8_t *b, size_t len, int tag, uint64_t off)
{
	size_t i;

	for (i = 0; i < len; i++)
		b[i] = (uint8_t)(tag * 31 + (off + i) * 7 + ((off + i) >> 8));
}

/* n files named <pfx>0.., of various sizes, with a pattern. */
static void
populate(struct vibefs_mount *m, const char *pfx, int n)
{
	struct vibefs_ic *root, *f;
	struct vibefs_icreate cr;
	static uint8_t buf[40000];
	char name[32];
	size_t len, done;
	int i;

	CHECK(vibefs_dir_root(m->mnt_ictx, 0, &root) == 0);
	memset(&cr, 0, sizeof(cr));
	cr.cr_mode = VIBEFS_S_IFREG | 0644;
	for (i = 0; i < n; i++) {
		snprintf(name, sizeof(name), "%s%d", pfx, i);
		len = 700 + (size_t)i * 1900 % 39000;
		pat(buf, len, i + 1, 0);
		CHECK(vibefs_dir_create(root, name, strlen(name), &cr, &f) ==
		    0);
		CHECK(vibefs_ic_write(f, 0, buf, len, &done) == 0 &&
		    done == len);
		CHECK(vibefs_ic_put(f) == 0);
	}
	CHECK(vibefs_ic_put(root) == 0);
}

/* How many of the files of populate are not what was written. */
static int
verify(struct vibefs_mount *m, const char *pfx, int n)
{
	struct vibefs_ic *root, *f;
	static uint8_t buf[40000], want[40000];
	char name[32];
	size_t len, done;
	int i, bad = 0;

	if (vibefs_dir_root(m->mnt_ictx, 0, &root) != 0)
		return n;
	for (i = 0; i < n; i++) {
		snprintf(name, sizeof(name), "%s%d", pfx, i);
		len = 700 + (size_t)i * 1900 % 39000;
		pat(want, len, i + 1, 0);
		if (vibefs_dir_lookup(root, name, strlen(name), &f) != 0) {
			bad++;
			continue;
		}
		done = 0;
		if (vibefs_ic_read(f, 0, buf, len, &done) != 0 || done != len ||
		    memcmp(buf, want, len) != 0)
			bad++;
		(void)vibefs_ic_put(f);
	}
	(void)vibefs_ic_put(root);
	return bad;
}

/* Mounts read-only, verifies, unmounts. */
static int
verify_ro(struct vibefs_dev *const *devs, unsigned n, const char *pfx, int cnt)
{
	struct vibefs_mount *m;
	int bad;

	if (mount_flags(devs, n, VIBEFS_MNT_RDONLY, &m) != 0)
		return -1;
	bad = verify(m, pfx, cnt);
	CHECK(vibefs_unmount(m) == 0);
	return bad;
}

static uint64_t
sum_writes(struct vibefs_dev *const *devs, unsigned n)
{
	uint64_t t = 0;
	unsigned i;

	for (i = 0; i < n; i++)
		t += wdev_writes((struct wdev *)devs[i]->dv_priv);
	return t;
}

static uint64_t
free_blocks(struct vibefs_mount *m)
{
	struct vibefs_alloc_stats st;

	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	vibefs_alloc_get_stats(m->mnt_alloc, &st);
	return st.as_free_blocks;
}

/* The labels of every disk: primary and backup valid and equal. */
static void
labels_ok(struct vibefs_dev *const *devs, unsigned n, uint32_t ndisks,
    uint32_t nregions)
{
	struct vibefs_sb a, b;
	struct vibefs_member ma[8], mb[8];
	uint32_t na, nb;
	unsigned i;

	for (i = 0; i < n; i++) {
		CHECK(timg_label(devs[i], 0, &a, ma, &na) == VIBEFS_CHK_OK);
		CHECK(timg_label(devs[i], 1, &b, mb, &nb) == VIBEFS_CHK_OK);
		CHECK(na == ndisks && nb == ndisks);
		CHECK(vibefs_le32_get(&a.sb_ndisks) == ndisks);
		CHECK(vibefs_le32_get(&a.sb_nregions) == nregions);
		CHECK(vibefs_le64_get(&a.sb_hdr.h_version) ==
		    vibefs_le64_get(&b.sb_hdr.h_version));
		CHECK(vibefs_le64_get(&a.sb_dev_size) ==
		    vibefs_le64_get(&b.sb_dev_size));
		CHECK(na == nb && memcmp(ma, mb, (size_t)na * sizeof(ma[0])) ==
		    0);
	}
}

/* ------------------------------------------------------------------ */
/* scan */

static const struct vibefs_scan_set *
set_of(const struct vibefs_scan *sc, const struct vibefs_dev *dev,
    struct vibefs_dev *const *devs, unsigned n)
{
	unsigned i;

	for (i = 0; i < n; i++)
		if (devs[i] == dev && sc->sc_disks[i].sd_set != UINT_MAX)
			return &sc->sc_sets[sc->sc_disks[i].sd_set];
	return NULL;
}

static void
t_scan(void)
{
	struct timg ti;
	struct disk blank, c0, c1;
	struct vibefs_dev *v[4];
	struct vibefs_scan sc;
	const struct vibefs_scan_set *s0, *s1;
	struct vibefs_mount *m;
	uint64_t w0;
	unsigned i;

	timg_make(&ti, "ctlscan", 2, 300 * MIB, 0);
	disk_make(&blank, "ctlscan", 0, 8 * MIB);

	/* One file system, everything present. */
	w0 = sum_writes(ti.dev, 2);
	CHECK(vibefs_scan(ti.dev, 2, &sc) == 0);
	CHECK(sc.sc_nsets == 1);
	CHECK(sc.sc_ndisks == 2);
	if (sc.sc_nsets == 1) {
		CHECK(sc.sc_sets[0].ss_flags == 0);
		CHECK(sc.sc_sets[0].ss_present == 2);
		CHECK(sc.sc_sets[0].ss_nmembers == 2);
		CHECK(strcmp(sc.sc_sets[0].ss_name, "test") == 0);
		CHECK(sc.sc_sets[0].ss_have[0] && sc.sc_sets[0].ss_have[1]);
		CHECK(sc.sc_disks[0].sd_index == 0 && sc.sc_disks[1].sd_index ==
		    1);
		CHECK(sc.sc_disks[0].sd_state == VIBEFS_SB_CLEAN);
	}
	vibefs_scan_free(&sc);
	CHECK(sum_writes(ti.dev, 2) == w0);	/* scan writes nothing */

	/* A missing disk, and a blank device that belongs to nothing. */
	v[0] = ti.dev[1];
	v[1] = dv(&blank);
	CHECK(vibefs_scan(v, 2, &sc) == 0);
	CHECK(sc.sc_nsets == 1);
	if (sc.sc_nsets == 1) {
		CHECK(sc.sc_sets[0].ss_flags == VIBEFS_SCAN_MISSING);
		CHECK(sc.sc_sets[0].ss_present == 1);
		CHECK(!sc.sc_sets[0].ss_have[0] && sc.sc_sets[0].ss_have[1]);
	}
	CHECK(sc.sc_disks[1].sd_err == ENOENT);
	CHECK(sc.sc_disks[1].sd_set == UINT_MAX);
	vibefs_scan_free(&sc);
	CHECK(vibefs_scan(v, 0, &sc) == 0 && sc.sc_nsets == 0);
	vibefs_scan_free(&sc);

	/* Not unmounted cleanly. */
	CHECK(mount_flags(ti.dev, 2, 0, &m) == 0);
	if (m != NULL)
		vibefs_mount_drop(m);
	CHECK(vibefs_scan(ti.dev, 2, &sc) == 0);
	CHECK(sc.sc_nsets == 1 && (sc.sc_sets[0].ss_flags &
	    VIBEFS_SCAN_DIRTY) != 0);
	vibefs_scan_free(&sc);
	CHECK(mount_flags(ti.dev, 2, VIBEFS_MNT_FORCE, &m) == 0);
	if (m != NULL)
		CHECK(vibefs_unmount(m) == 0);

	/* Storage copies: same labels, same UUIDs; in any order. */
	for (i = 0; i < 2; i++) {
		struct disk *cp = i == 0 ? &c0 : &c1;

		snprintf(cp->path, sizeof(cp->path), "%s-copy", ti.path[i]);
		copy_image(ti.path[i], cp->path);
		cp->w = wdev_open(cp->path, 512);
		CHECK(cp->w != NULL);
	}
	for (i = 0; i < 2; i++) {
		if (i == 0) {
			v[0] = ti.dev[0]; v[1] = ti.dev[1];
			v[2] = dv(&c0); v[3] = dv(&c1);
		} else {
			v[0] = ti.dev[0]; v[1] = dv(&c0);
			v[2] = ti.dev[1]; v[3] = dv(&c1);
		}
		CHECK(vibefs_scan(v, 4, &sc) == 0);
		CHECK(sc.sc_nsets == 2);
		if (sc.sc_nsets == 2) {
			CHECK((sc.sc_sets[0].ss_flags & VIBEFS_SCAN_DUPLICATE));
			CHECK((sc.sc_sets[1].ss_flags & VIBEFS_SCAN_DUPLICATE));
			CHECK(!(sc.sc_sets[0].ss_flags & VIBEFS_SCAN_MISSING));
			CHECK(!(sc.sc_sets[1].ss_flags & VIBEFS_SCAN_MISSING));
			CHECK(sc.sc_sets[0].ss_present == 2 &&
			    sc.sc_sets[1].ss_present == 2);
			s0 = set_of(&sc, ti.dev[0], v, 4);
			s1 = set_of(&sc, dv(&c1), v, 4);
			CHECK(s0 != NULL && s1 != NULL && s0 != s1);
		}
		vibefs_scan_free(&sc);
	}
	/* One disk of each: no duplicate, but the set is not whole. */
	v[0] = ti.dev[0];
	v[1] = dv(&c1);
	CHECK(vibefs_scan(v, 2, &sc) == 0);
	CHECK(sc.sc_nsets == 1);
	if (sc.sc_nsets == 1)
		CHECK(!(sc.sc_sets[0].ss_flags & VIBEFS_SCAN_DUPLICATE));
	vibefs_scan_free(&sc);

	disk_close(&c0);
	disk_close(&c1);
	disk_close(&blank);
	timg_close(&ti);
}

/* ------------------------------------------------------------------ */
/* scan: generations, member lists, labels that cannot be used */

#define GEN_BUMP	3

static void
bump_gen_of_1(struct vibefs_sb *sb)
{
	if (vibefs_le32_get(&sb->sb_dev_index) == 1)
		vibefs_le64_set(&sb->sb_hdr.h_version,
		    vibefs_le64_get(&sb->sb_hdr.h_version) + GEN_BUMP);
}

static void
flip_member_1(struct vibefs_member *mem, uint32_t n)
{
	if (n > 1)
		((uint8_t *)&mem[1].m_dev_uuid)[0] ^= 0xff;
}

/* A device of its own for timg_edit_labels_ex: just disk i of t. */
static void
timg_one(struct timg *one, const struct timg *t, int i)
{
	memset(one, 0, sizeof(*one));
	one->n = 1;
	one->dev[0] = t->dev[i];
}

/* The byte offsets of the two labels of a device. */
static void
label_offs(struct vibefs_dev *dev, uint64_t off[2])
{
	struct vibefs_fs_disk fd;
	uint32_t nm;

	CHECK(vibefs_fs_probe_dev(dev, &fd, NULL, &nm) == 0);
	off[0] = fd.fd_part_off + VIBEFS_LABEL_PRIMARY * VIBEFS_META_SIZE;
	off[1] = fd.fd_part_off + vibefs_label_backup_pos(fd.fd_part_blocks) *
	    VIBEFS_META_SIZE;
}

static void
t_scan_labels(void)
{
	struct timg ti, one;
	struct vibefs_dev *v[2];
	struct vibefs_scan sc;
	uint64_t off[2];
	uint8_t blk[VIBEFS_META_SIZE], orig[VIBEFS_META_SIZE];
	int order, l;

	timg_make(&ti, "ctlsl", 2, 300 * MIB, 0);

	/* Disks of other generations: the set says so. */
	timg_one(&one, &ti, 1);
	timg_edit_labels_ex(&one, bump_gen_of_1, NULL);
	for (order = 0; order < 2; order++) {
		v[0] = ti.dev[order];
		v[1] = ti.dev[1 - order];
		CHECK(vibefs_scan(v, 2, &sc) == 0);
		CHECK(sc.sc_nsets == 1);
		if (sc.sc_nsets == 1) {
			CHECK(sc.sc_sets[0].ss_flags == VIBEFS_SCAN_GENDIFF);
			CHECK(sc.sc_sets[0].ss_present == 2);
			/* sc_disks[newer] is disk 1 of the file system. */
			CHECK(sc.sc_disks[order == 0 ? 1 : 0].sd_gen ==
			    sc.sc_disks[order == 0 ? 0 : 1].sd_gen + GEN_BUMP);
			/* The set is as new as its newest disk. */
			CHECK(sc.sc_sets[0].ss_gen ==
			    sc.sc_disks[order == 0 ? 1 : 0].sd_gen);
		}
		vibefs_scan_free(&sc);
	}

	/*
	 * The member list of the newest label is the set's, whatever the
	 * order of the disks; equal generations: the first one seen.
	 */
	{
		struct timg fresh;
		vibefs_uuid_t orig1;

		timg_make(&fresh, "ctlsm", 2, 300 * MIB, 0);
		timg_one(&one, &fresh, 1);
		timg_edit_labels_ex(&one, NULL, flip_member_1);
		for (order = 0; order < 2; order++) {
			v[0] = fresh.dev[order];
			v[1] = fresh.dev[1 - order];
			CHECK(vibefs_scan(v, 2, &sc) == 0);
			CHECK(sc.sc_nsets == 1);
			if (sc.sc_nsets == 1) {
				CHECK(sc.sc_sets[0].ss_nmembers == 2);
				if (order == 0)
					orig1 = sc.sc_disks[1].sd_dev_uuid;
				/* the list of disk 0, or of disk 1 */
				CHECK(vibefs_uuid_equal(&sc.sc_sets[0].
				    ss_members[1].m_dev_uuid, &orig1) ==
				    (order == 0));
			}
			vibefs_scan_free(&sc);
		}
		/* Disk 1 newer: its list, in either order. */
		timg_edit_labels_ex(&one, bump_gen_of_1, NULL);
		for (order = 0; order < 2; order++) {
			v[0] = fresh.dev[order];
			v[1] = fresh.dev[1 - order];
			CHECK(vibefs_scan(v, 2, &sc) == 0);
			CHECK(sc.sc_nsets == 1);
			if (sc.sc_nsets == 1) {
				CHECK(!vibefs_uuid_equal(&sc.sc_sets[0].
				    ss_members[1].m_dev_uuid, &orig1));
				CHECK((sc.sc_sets[0].ss_flags &
				    VIBEFS_SCAN_MISSING) != 0);
				CHECK((sc.sc_sets[0].ss_flags &
				    VIBEFS_SCAN_GENDIFF) != 0);
				CHECK(sc.sc_sets[0].ss_gen ==
				    sc.sc_disks[order == 0 ? 1 : 0].sd_gen);
			}
			vibefs_scan_free(&sc);
		}
		timg_close(&fresh);
	}
	timg_close(&ti);

	/* A label that cannot be used (damaged, or unreadable): flagged. */
	timg_make(&ti, "ctlsl", 2, 300 * MIB, 0);
	v[0] = ti.dev[0];
	v[1] = ti.dev[1];
	label_offs(ti.dev[0], off);
	for (l = 0; l < 2; l++) {
		/* Damaged. */
		CHECK(vibefs_dev_read(ti.dev[0], off[l], orig, sizeof(orig)) ==
		    0);
		memcpy(blk, orig, sizeof(blk));
		blk[100] ^= 0x55;
		CHECK(vibefs_dev_write(ti.dev[0], off[l], blk, sizeof(blk)) ==
		    0);
		CHECK(vibefs_scan(v, 2, &sc) == 0);
		CHECK(sc.sc_nsets == 1);
		if (sc.sc_nsets == 1) {
			CHECK(sc.sc_sets[0].ss_flags == VIBEFS_SCAN_LABELBAD);
			CHECK(sc.sc_disks[0].sd_lchk[l] != VIBEFS_CHK_OK);
			CHECK(sc.sc_disks[0].sd_lchk[1 - l] == VIBEFS_CHK_OK);
		}
		vibefs_scan_free(&sc);
		CHECK(vibefs_dev_write(ti.dev[0], off[l], orig, sizeof(orig)) ==
		    0);
		/* Unreadable. */
		wdev_set_read_fail((struct wdev *)ti.dev[0]->dv_priv, 1, off[l],
		    off[l] + VIBEFS_META_SIZE);
		CHECK(vibefs_scan(v, 2, &sc) == 0);
		CHECK(sc.sc_nsets == 1);
		if (sc.sc_nsets == 1) {
			CHECK(sc.sc_sets[0].ss_flags == VIBEFS_SCAN_LABELBAD);
			CHECK(sc.sc_disks[0].sd_lerr[l] != 0);
			CHECK(sc.sc_disks[0].sd_lerr[1 - l] == 0);
		}
		vibefs_scan_free(&sc);
		wdev_set_read_fail((struct wdev *)ti.dev[0]->dv_priv, 0, 0, 0);
		/* Whole again. */
		CHECK(vibefs_scan(v, 2, &sc) == 0);
		CHECK(sc.sc_nsets == 1 && sc.sc_sets[0].ss_flags == 0);
		vibefs_scan_free(&sc);
	}
	timg_close(&ti);
}

/* ------------------------------------------------------------------ */
/* grow */

struct gcase {
	const char	*name;
	int		ndisks;
	uint64_t	size;
	unsigned	dshift;
	int		multihost;
	int		nnew;
	uint64_t	nsize[2];
	int		move;		/* the second copy must move */
};

static const struct gcase gcases[] = {
	{ "1 disk, 1 region, one new disk", 1, 200 * MIB, 12, 0, 1,
	    { 600 * MIB, 0 }, 1 },
	{ "same, 64 KiB data blocks", 1, 200 * MIB, 16, 0, 1,
	    { 600 * MIB, 0 }, 1 },
	{ "same, multi-host", 1, 200 * MIB, 12, 1, 1, { 300 * MIB, 0 }, 1 },
	{ "2 disks, one new disk", 2, 300 * MIB, 12, 0, 1, { 200 * MIB, 0 },
	    0 },
	{ "2 disks, two new disks, 64 KiB data blocks", 2, 300 * MIB, 16, 0,
	    2, { 300 * MIB, 600 * MIB }, 0 },
	{ "1 disk, 3 regions, two new disks", 1, 600 * MIB, 12, 0, 2,
	    { 200 * MIB, 300 * MIB }, 1 },
};
#define NGCASE	(sizeof(gcases) / sizeof(gcases[0]))

/* Regions mkfs would make on a disk of this size. */
static uint32_t
expect_regions(uint64_t bytes, unsigned dshift, uint64_t *blocks,
    uint64_t *mapblocks)
{
	struct vibefs_mkfs_params p;
	struct vibefs_mkfs_disk md;
	struct vibefs_dev d;
	char m[128];
	uint32_t full = 1u << (28 - 12);

	vibefs_mkfs_defaults(&p);
	p.mp_name = "test";
	p.mp_region_shift = 28;
	p.mp_data_shift = dshift;
	memset(&d, 0, sizeof(d));
	d.dv_size = bytes;
	d.dv_sector = 512;
	strcpy(d.dv_name, "x");
	if (vibefs_mkfs_layout(&p, &d, &md, m, sizeof(m)) != 0)
		return 0;
	*blocks += md.md_nfull * full + md.md_last_blocks;
	*mapblocks += 2 * md.md_map_blocks;
	return (uint32_t)md.md_nregions;
}

static void
t_grow_case(const struct gcase *c)
{
	struct timg ti;
	struct disk nd[2];
	struct vibefs_dev *nv[2], *all[8];
	struct vibefs_mount *m;
	struct vibefs_grow_args ga;
	struct vibefs_grow_result dry, res, none;
	uint64_t newblocks = 0, newmap = 0, w0, wnew, f0, f1;
	uint32_t exp_new = 0, nreg0, r, nbm;
	unsigned i, nall;
	int nprob;

	timg_make_ex(&ti, "ctlgrow", c->ndisks, c->size, c->multihost,
	    c->dshift);
	for (i = 0; i < (unsigned)c->nnew; i++) {
		disk_make(&nd[i], "ctlgrow", (int)i, c->nsize[i]);
		nv[i] = dv(&nd[i]);
		exp_new += expect_regions(c->nsize[i], c->dshift, &newblocks,
		    &newmap);
	}
	nall = 0;
	for (i = 0; i < (unsigned)c->ndisks; i++)
		all[nall++] = ti.dev[i];
	for (i = 0; i < (unsigned)c->nnew; i++)
		all[nall++] = nv[i];
	nbm = vibefs_bitmap_blocks(1u << 16);

	CHECK(mount_flags(ti.dev, (unsigned)c->ndisks, 0, &m) == 0);
	if (m == NULL)
		goto out;
	populate(m, "a", 12);
	nreg0 = vibefs_fs_nregions(m->mnt_fs);
	f0 = free_blocks(m);

	memset(&ga, 0, sizeof(ga));
	ga.ga_new = nv;
	ga.ga_nnew = (unsigned)c->nnew;

	/* A plan writes nothing. */
	w0 = sum_writes(ti.dev, (unsigned)c->ndisks);
	wnew = 0;
	for (i = 0; i < (unsigned)c->nnew; i++)
		wnew += wdev_writes(nd[i].w);
	ga.ga_flags = VIBEFS_GROW_DRYRUN;
	CHECK(vibefs_mount_grow(m, &ga, &dry, msg, sizeof(msg)) == 0);
	CHECK(sum_writes(ti.dev, (unsigned)c->ndisks) == w0);
	for (i = 0; i < (unsigned)c->nnew; i++)
		wnew -= wdev_writes(nd[i].w);
	CHECK(wnew == 0);
	CHECK(vibefs_fs_nregions(m->mnt_fs) == nreg0);
	CHECK(dry.gr_disks_added == (uint32_t)c->nnew);
	CHECK(dry.gr_regions_added == exp_new);
	CHECK(dry.gr_blocks_added == newblocks);
	CHECK(dry.gr_strip_moved == c->move);
	CHECK(!dry.gr_capped);

	/* The grow. */
	ga.ga_flags = 0;
	CHECK(vibefs_mount_grow(m, &ga, &res, msg, sizeof(msg)) == 0);
	CHECK(res.gr_disks_added == dry.gr_disks_added);
	CHECK(res.gr_regions_added == dry.gr_regions_added);
	CHECK(res.gr_blocks_added == dry.gr_blocks_added);
	CHECK(res.gr_strip_moved == dry.gr_strip_moved);
	CHECK(res.gr_nregions == nreg0 + exp_new);
	CHECK(res.gr_ndisks == (uint32_t)(c->ndisks + c->nnew));
	CHECK(vibefs_fs_nregions(m->mnt_fs) == nreg0 + exp_new);
	CHECK(m->mnt_fs->fs_ndisks == (uint32_t)(c->ndisks + c->nnew));

	/* The free space grew by what the new regions hold. */
	f1 = free_blocks(m);
	CHECK(f1 == f0 + newblocks - (uint64_t)exp_new * (1 + nbm) - newmap);
	if (f1 != f0 + newblocks - (uint64_t)exp_new * (1 + nbm))
		fprintf(stderr, "free %llu -> %llu, new blocks %llu, regions "
		    "%u\n", (unsigned long long)f0, (unsigned long long)f1,
		    (unsigned long long)newblocks, exp_new);

	/* The allocator gives out blocks of the new regions. */
	for (r = nreg0; r < nreg0 + exp_new; r++) {
		vibefs_baddr_t addr = 0;
		uint32_t got = 0;

		CHECK(vibefs_alloc_blocks(m->mnt_alloc, vibefs_baddr(r, 0), 1,
		    1, VIBEFS_ALLOC_META, &addr, &got) == 0);
		CHECK(vibefs_baddr_region(addr) == r && got == 1);
		vibefs_alloc_free(m->mnt_alloc, addr, 1, VIBEFS_ALLOC_META);
	}

	/* Another grow finds nothing to do, and writes nothing. */
	w0 = sum_writes(all, nall);
	CHECK(vibefs_mount_grow(m, &ga, &none, msg, sizeof(msg)) == 0);
	CHECK(none.gr_disks_added == 0 && none.gr_regions_added == 0);
	CHECK(sum_writes(all, nall) == w0);

	populate(m, "b", 12);
	CHECK(verify(m, "a", 12) == 0);
	CHECK(verify(m, "b", 12) == 0);
	CHECK(vibefs_unmount(m) == 0);

	nprob = problems(all, nall);
	if (nprob != 0)
		fprintf(stderr, "%s: check:\n%s", c->name, probs);
	CHECK(nprob == 0);
	labels_ok(all, nall, (uint32_t)(c->ndisks + c->nnew), nreg0 + exp_new);
	CHECK(verify_ro(all, nall, "a", 12) == 0);
	CHECK(verify_ro(all, nall, "b", 12) == 0);
	/* The new disks have a GPT of their own and a Vibe FS partition. */
	for (i = 0; i < (unsigned)c->nnew; i++) {
		struct vibefs_gpt_info gi;

		CHECK(vibefs_gpt_read(nv[i], 512, 0, &gi) == 0);
		CHECK(vibefs_gpt_read(nv[i], 512, 1, &gi) == 0);
		CHECK(strcmp(gi.gi_name, "vibefs:test") == 0);
	}
out:
	for (i = 0; i < (unsigned)c->nnew; i++)
		disk_close(&nd[i]);
	timg_close(&ti);
}

/* The second copy of the critical metadata: where it is, as the labels say. */
static void
strip_where(struct vibefs_dev *const *devs, unsigned n, uint32_t *dev)
{
	struct vibefs_fs *fs;

	*dev = UINT32_MAX;
	if (vibefs_fs_open(devs, n, &fs, msg, sizeof(msg)) != 0)
		return;
	*dev = fs->fs_crit.cr_dev;
	vibefs_fs_close(fs);
}

static void
t_grow_refusals(void)
{
	struct timg ti;
	struct disk d, small;
	struct vibefs_dev *nv[2], *all[3], *twice[2];
	struct vibefs_mount *m;
	struct vibefs_grow_args ga, ga2;
	struct vibefs_grow_result res;
	struct vibefs_gpt_layout gl;
	vibefs_uuid_t g1, g2;
	uint8_t junk[512];
	uint64_t w;
	int error;

	timg_make(&ti, "ctlref", 1, 200 * MIB, 0);
	disk_make(&d, "ctlref", 0, 300 * MIB);
	disk_make(&small, "ctlref", 1, 2 * MIB);
	memset(&ga, 0, sizeof(ga));
	nv[0] = dv(&d);
	ga.ga_new = nv;
	ga.ga_nnew = 1;
	all[0] = ti.dev[0];
	all[1] = nv[0];

	/* Read-only. */
	CHECK(mount_flags(ti.dev, 1, VIBEFS_MNT_RDONLY, &m) == 0);
	if (m != NULL) {
		CHECK(vibefs_mount_grow(m, &ga, &res, msg, sizeof(msg)) ==
		    EROFS);
		CHECK(vibefs_unmount(m) == 0);
	}
	CHECK(mount_flags(ti.dev, 1, 0, &m) == 0);
	if (m == NULL)
		goto out;

	/* The same device twice among the new ones: refused, nothing written. */
	twice[0] = twice[1] = nv[0];
	ga2 = ga;
	ga2.ga_new = twice;
	ga2.ga_nnew = 2;
	w = wdev_writes(d.w);
	CHECK(vibefs_mount_grow(m, &ga2, &res, msg, sizeof(msg)) == EEXIST);
	CHECK(strstr(msg, "twice") != NULL);
	CHECK(wdev_writes(d.w) == w);
	CHECK(m->mnt_fs->fs_ndisks == 1);

	/* Data on the new disk: refused, and nothing written to it. */
	memset(junk, 0xa5, sizeof(junk));
	CHECK(vibefs_dev_write(nv[0], 300 * 1024 + 512, junk, sizeof(junk)) == 0);
	w = wdev_writes(d.w);
	error = vibefs_mount_grow(m, &ga, &res, msg, sizeof(msg));
	CHECK(error == EEXIST);
	CHECK(wdev_writes(d.w) == w);
	CHECK(vibefs_fs_nregions(m->mnt_fs) == 1 && m->mnt_fs->fs_ndisks == 1);
	/* In the last MiB as well. */
	memset(junk, 0, sizeof(junk));
	CHECK(vibefs_dev_write(nv[0], 300 * 1024 + 512, junk, sizeof(junk)) == 0);
	CHECK(vibefs_dev_write(nv[0], 300 * MIB - 700, "x", 1) == 0);
	CHECK(vibefs_mount_grow(m, &ga, &res, msg, sizeof(msg)) == EEXIST);
	CHECK(vibefs_dev_write(nv[0], 300 * MIB - 700, "\0", 1) == 0);
	/* A partition table of someone else. */
	CHECK(vibefs_gpt_layout(300 * MIB, 512, &gl) == 0);
	vibefs_uuid_generate(&g1);
	vibefs_uuid_generate(&g2);
	CHECK(vibefs_gpt_write(nv[0], &gl, &g1, &g2, "other") == 0);
	CHECK(vibefs_mount_grow(m, &ga, &res, msg, sizeof(msg)) == EEXIST);
	/* Forced: it is taken. */
	ga.ga_flags = VIBEFS_GROW_FORCE;
	CHECK(vibefs_mount_grow(m, &ga, &res, msg, sizeof(msg)) == 0);
	CHECK(res.gr_disks_added == 1 && res.gr_regions_added == 2);
	ga.ga_flags = 0;
	/* Already a member: nothing to do. */
	CHECK(vibefs_mount_grow(m, &ga, &res, msg, sizeof(msg)) == 0);
	CHECK(res.gr_disks_added == 0);
	/* Too small for a region. */
	nv[1] = dv(&small);
	ga.ga_new = &nv[1];
	w = wdev_writes(small.w);
	error = vibefs_mount_grow(m, &ga, &res, msg, sizeof(msg));
	CHECK(error == ENOSPC);
	CHECK(wdev_writes(small.w) == w);
	CHECK(m->mnt_fs->fs_ndisks == 2);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(problems(all, 2) == 0);
	{
		uint32_t sd;

		strip_where(all, 2, &sd);
		CHECK(sd == 1);		/* the copy left disk 0, region 0 */
	}
out:
	disk_close(&small);
	disk_close(&d);
	timg_close(&ti);
}

/* The mount fails (a disk of it, at run time) in the middle of a grow. */
static void
fail_mount_cb(void *arg)
{
	vibefs_mount_set_failed(arg, ENXIO);
}

/*
 * A file system that failed at run time is read-only until it is mounted
 * again (vibefs_vfs_fail): a grow is refused before it writes anything, and
 * a failure that comes while the grow writes stops it before the topology
 * changes.
 */
static void
t_grow_failed(void)
{
	struct timg ti;
	struct disk d;
	struct vibefs_dev *nv[1], *all[2];
	struct vibefs_mount *m;
	struct vibefs_grow_args ga;
	struct vibefs_grow_result res;
	struct vibefs_ctl_info ci;
	uint64_t w;
	unsigned n;
	int error;

	memset(&ga, 0, sizeof(ga));
	ga.ga_new = nv;
	ga.ga_nnew = 1;

	/* Before the grow. */
	timg_make(&ti, "ctlfl", 1, 200 * MIB, 0);
	disk_make(&d, "ctlfl", 0, 300 * MIB);
	nv[0] = dv(&d);
	all[0] = ti.dev[0];
	all[1] = nv[0];
	CHECK(mount_flags(ti.dev, 1, 0, &m) == 0);
	if (m != NULL) {
		vibefs_mount_ctl_info(m, &ci);
		CHECK(!ci.ci_rdonly);
		vibefs_mount_set_failed(m, ENXIO);
		vibefs_mount_ctl_info(m, &ci);
		CHECK(ci.ci_rdonly);
		w = sum_writes(all, 2);
		error = vibefs_mount_grow(m, &ga, &res, msg, sizeof(msg));
		CHECK(error == EROFS);
		CHECK(strstr(msg, "failure") != NULL);
		CHECK(sum_writes(all, 2) == w);
		CHECK(m->mnt_fs->fs_ndisks == 1);
		/* A plan is a grow too. */
		ga.ga_flags = VIBEFS_GROW_DRYRUN;
		CHECK(vibefs_mount_grow(m, &ga, &res, msg, sizeof(msg)) ==
		    EROFS);
		vibefs_mount_drop(m);
	}
	disk_close(&d);
	timg_close(&ti);

	/* While it writes: before the topology, at any of the first writes. */
	for (n = 0; n < 3; n++) {
		ga.ga_flags = 0;
		timg_make(&ti, "ctlfl", 1, 200 * MIB, 0);
		disk_make(&d, "ctlfl", 0, 300 * MIB);
		nv[0] = dv(&d);
		CHECK(mount_flags(ti.dev, 1, 0, &m) == 0);
		if (m != NULL) {
			ti_after_fn = fail_mount_cb;
			ti_after_arg = m;
			ti_after = (long)n;
			error = vibefs_mount_grow(m, &ga, &res, msg,
			    sizeof(msg));
			ti_after = -1;
			ti_after_fn = NULL;
			CHECK(error == EROFS);
			CHECK(m->mnt_fs->fs_ndisks == 1 &&
			    m->mnt_fs->fs_nregions == 1);
			CHECK(vibefs_le32_get(&m->mnt_fs->fs_sb.sb_ndisks) == 1);
			vibefs_mount_drop(m);
		}
		disk_close(&d);
		timg_close(&ti);
	}
}

/* check and fsck: nothing to say. */
static void
clean(struct vibefs_dev *const *devs, unsigned n, const char *what)
{
	struct vibefs_fsck_args fa;
	struct vibefs_fsck_result fr;
	unsigned cnt = 0;
	int nprob;

	nprob = problems(devs, n);
	if (nprob != 0)
		fprintf(stderr, "%s: check:\n%s", what, probs);
	CHECK(nprob == 0);
	probs[0] = '\0';
	memset(&fa, 0, sizeof(fa));
	fa.fa_report = report;
	fa.fa_arg = &cnt;
	CHECK(vibefs_fsck(devs, n, &fa, &fr, msg, sizeof(msg)) == 0);
	if (fr.fr_problems != 0)
		fprintf(stderr, "%s: fsck:\n%s", what, probs);
	CHECK(fr.fr_problems == 0 && fr.fr_left == 0);
}

/* The regions of disk d that are not in use as data, by their number. */
static uint32_t
regions_on(struct vibefs_fs *fs, uint32_t d, uint8_t *set, uint32_t n)
{
	uint32_t r, count = 0;

	for (r = 0; r < fs->fs_nregions; r++) {
		if (fs->fs_rmap[r].rm_state == VIBEFS_REGION_RETIRED ||
		    vibefs_le32_get(&fs->fs_rmap[r].rm_dev) != d)
			continue;
		if (set != NULL && r < n)
			set[r] = 1;
		count++;
	}
	return count;
}

/*
 * A file system made on a small disk grows with a much larger one, and
 * again when the small one itself grows past what its map had room for;
 * a disk that goes leaves its numbers to the one that comes.
 */
static void
t_grow_past(void)
{
	static uint8_t was[2048], is[2048];
	struct timg ti;
	struct disk d, d2;
	struct vibefs_dev *nv[1], *all[2];
	struct vibefs_mount *m;
	struct vibefs_grow_args ga;
	struct vibefs_grow_result res;
	struct vibefs_remove_args ra;
	struct vibefs_remove_result rr;
	uint32_t big, total, r;

	timg_make(&ti, "ctlpast", 1, 300 * MIB, 0);
	disk_make(&d, "ctlpast", 0, 40ull * 1024 * MIB);
	disk_make(&d2, "ctlpast", 1, 40ull * 1024 * MIB);
	all[0] = ti.dev[0];
	all[1] = nv[0] = dv(&d);
	memset(&ga, 0, sizeof(ga));
	ga.ga_new = nv;
	ga.ga_nnew = 1;
	CHECK(mount_flags(ti.dev, 1, 0, &m) == 0);
	if (m == NULL)
		goto out;
	populate(m, "a", 8);
	CHECK(vibefs_fs_nregions(m->mnt_fs) == 2);
	CHECK(vibefs_mount_grow(m, &ga, &res, msg, sizeof(msg)) == 0);
	CHECK(res.gr_capped == 0);
	big = res.gr_regions_added;
	CHECK(big > 126);
	CHECK(res.gr_blocks_added * 4096 > 39ull * 1024 * MIB);
	CHECK(vibefs_unmount(m) == 0);
	clean(all, 2, "past: large disk");
	CHECK(verify_ro(all, 2, "a", 8) == 0);

	/* The small disk grows past its map: the map gets an extent. */
	CHECK(truncate(ti.path[0], (off_t)(270ull * 1024 * MIB)) == 0);
	CHECK(mount_flags(all, 2, 0, &m) == 0);
	if (m == NULL)
		goto out;
	CHECK(vibefs_le32_get(&m->mnt_fs->fs_disks[0].fd_sb.sb_map_next) ==
	    1);
	memset(&ga, 0, sizeof(ga));
	CHECK(vibefs_mount_grow(m, &ga, &res, msg, sizeof(msg)) == 0);
	CHECK(res.gr_capped == 0);
	CHECK(res.gr_disks_grown == 1);
	CHECK(vibefs_le32_get(&m->mnt_fs->fs_disks[0].fd_sb.sb_map_next) ==
	    2);
	total = vibefs_fs_nregions(m->mnt_fs);
	CHECK(total > 1008 && total <= sizeof(was));
	CHECK(regions_on(m->mnt_fs, 0, NULL, 0) + big == total);
	CHECK(vibefs_unmount(m) == 0);
	clean(all, 2, "past: grown disk");
	CHECK(verify_ro(all, 2, "a", 8) == 0);

	/* The large disk goes. */
	CHECK(mount_flags(all, 2, 0, &m) == 0);
	if (m == NULL)
		goto out;
	populate(m, "b", 8);
	memset(was, 0, sizeof(was));
	CHECK(regions_on(m->mnt_fs, 1, was, sizeof(was)) == big);
	memset(&ra, 0, sizeof(ra));
	ra.ra_disk = 1;
	CHECK(vibefs_mount_remove(m, &ra, &rr, msg, sizeof(msg)) == 0);
	CHECK(rr.rr_done);
	CHECK(regions_on(m->mnt_fs, 1, NULL, 0) == 0);
	CHECK(vibefs_unmount(m) == 0);
	clean(all, 1, "past: removed");
	CHECK(verify_ro(all, 1, "a", 8) == 0);
	CHECK(verify_ro(all, 1, "b", 8) == 0);

	/* Another one comes: the same member and the same numbers. */
	all[1] = nv[0] = dv(&d2);
	CHECK(mount_flags(all, 1, 0, &m) == 0);
	if (m == NULL)
		goto out;
	memset(&ga, 0, sizeof(ga));
	ga.ga_new = nv;
	ga.ga_nnew = 1;
	CHECK(vibefs_mount_grow(m, &ga, &res, msg, sizeof(msg)) == 0);
	CHECK(res.gr_regions_added == big);
	CHECK(vibefs_fs_nregions(m->mnt_fs) == total);
	CHECK(m->mnt_fs->fs_ndisks == 2);
	memset(is, 0, sizeof(is));
	CHECK(regions_on(m->mnt_fs, 1, is, sizeof(is)) == big);
	for (r = 0; r < sizeof(is); r++)
		if (is[r] != was[r])
			break;
	CHECK(r == sizeof(is));
	CHECK(vibefs_unmount(m) == 0);
	clean(all, 2, "past: added again");
	CHECK(verify_ro(all, 2, "a", 8) == 0);
	CHECK(verify_ro(all, 2, "b", 8) == 0);
out:
	disk_close(&d);
	disk_close(&d2);
	timg_close(&ti);
}

/* ------------------------------------------------------------------ */
/* LUN growth */

static void
t_lun(unsigned dshift, int ndisks, int which, uint64_t s0, uint64_t s1)
{
	struct timg ti;
	struct vibefs_mount *m;
	struct vibefs_grow_args ga;
	struct vibefs_grow_result res, dry, none;
	struct vibefs_gpt_info gi, gb;
	struct vibefs_sb sb;
	struct vibefs_member mem[4];
	struct vibefs_fs_disk fd;
	uint32_t nm, nreg0;
	uint8_t blk[512];
	uint64_t w0;
	int nprob, chk, i;

	timg_make_ex(&ti, "ctllun", ndisks, s0, 0, dshift);
	CHECK(mount_flags(ti.dev, (unsigned)ndisks, 0, &m) == 0);
	if (m == NULL)
		goto out;
	populate(m, "a", 10);
	nreg0 = vibefs_fs_nregions(m->mnt_fs);
	memset(&ga, 0, sizeof(ga));

	/* Nothing grew: nothing to do, nothing written. */
	w0 = sum_writes(ti.dev, (unsigned)ndisks);
	CHECK(vibefs_mount_grow(m, &ga, &none, msg, sizeof(msg)) == 0);
	CHECK(none.gr_disks_grown == 0 && none.gr_regions_added == 0);
	CHECK(sum_writes(ti.dev, (unsigned)ndisks) == w0);

	/* The storage enlarges the LUN. */
	CHECK(truncate(ti.path[which], (off_t)s1) == 0);
	ga.ga_flags = VIBEFS_GROW_DRYRUN;
	w0 = sum_writes(ti.dev, (unsigned)ndisks);
	CHECK(vibefs_mount_grow(m, &ga, &dry, msg, sizeof(msg)) == 0);
	CHECK(sum_writes(ti.dev, (unsigned)ndisks) == w0);
	CHECK(dry.gr_disks_grown == 1 && dry.gr_disks_added == 0);
	CHECK(dry.gr_blocks_added >= 1);
	ga.ga_flags = 0;
	CHECK(vibefs_mount_grow(m, &ga, &res, msg, sizeof(msg)) == 0);
	CHECK(res.gr_disks_grown == 1);
	CHECK(res.gr_regions_added == dry.gr_regions_added);
	CHECK(res.gr_blocks_added == dry.gr_blocks_added);
	CHECK(res.gr_strip_moved == dry.gr_strip_moved);
	CHECK(vibefs_fs_nregions(m->mnt_fs) == nreg0 + res.gr_regions_added);
	populate(m, "b", 10);
	CHECK(verify(m, "a", 10) == 0 && verify(m, "b", 10) == 0);
	CHECK(vibefs_unmount(m) == 0);

	nprob = problems(ti.dev, (unsigned)ndisks);
	if (nprob != 0)
		fprintf(stderr, "lun: check:\n%s", probs);
	CHECK(nprob == 0);
	labels_ok(ti.dev, (unsigned)ndisks, (uint32_t)ndisks,
	    nreg0 + res.gr_regions_added);
	CHECK(verify_ro(ti.dev, (unsigned)ndisks, "a", 10) == 0);
	CHECK(verify_ro(ti.dev, (unsigned)ndisks, "b", 10) == 0);

	/* GPT: both copies, the same partition, which reaches the new end. */
	CHECK(ti.dev[which]->dv_size == s1);
	CHECK(vibefs_gpt_read(ti.dev[which], 512, 0, &gi) == 0);
	CHECK(vibefs_gpt_read(ti.dev[which], 512, 1, &gb) == 0);
	CHECK(gi.gi_part_first == gb.gi_part_first &&
	    gi.gi_part_last == gb.gi_part_last);
	CHECK(gi.gi_part_last * 512 + 512 > s1 - 2 * MIB);
	CHECK(gi.gi_alt == s1 / 512 - 1 && gb.gi_self == s1 / 512 - 1);
	CHECK(gi.gi_others == 0);
	/* The labels: backup at the new end; none left where the old was. */
	CHECK(vibefs_fs_probe_dev(ti.dev[which], &fd, mem, &nm) == 0);
	CHECK(fd.fd_lchk[0] == VIBEFS_CHK_OK && fd.fd_lchk[1] ==
	    VIBEFS_CHK_OK);
	CHECK(fd.fd_part_blocks == (gi.gi_part_last - gi.gi_part_first + 1) *
	    512 / 4096);
	CHECK(vibefs_le64_get(&fd.fd_sb.sb_dev_size) == fd.fd_part_blocks);
	/* The old backup GPT header is gone. */
	CHECK(vibefs_dev_read(ti.dev[which], s0 - 512, blk, 512) == 0);
	for (i = 0; i < 512 && blk[i] == 0; i++)
		;
	CHECK(i == 512);
	/* No label of the old kind survives anywhere but the new end. */
	{
		struct vibefs_gpt_layout ol;
		uint64_t oldpart;

		CHECK(vibefs_gpt_layout(s0, 512, &ol) == 0);
		oldpart = vibefs_gpt_part_bytes(&ol) / 4096;
		CHECK(vibefs_label_read(ti.dev[which], fd.fd_part_off,
		    vibefs_label_backup_pos(oldpart), &sb, NULL, &nm, &chk) ==
		    0);
		CHECK(chk != VIBEFS_CHK_OK);
	}
out:
	timg_close(&ti);
}

/* ------------------------------------------------------------------ */
/* a grow while others write */

static volatile int wstop;
static unsigned wcount;
static struct vibefs_mount *wmount;

static void
writer(void *arg)
{
	struct vibefs_ic *root, *f;
	struct vibefs_icreate cr;
	char name[32];
	uint8_t buf[3000];
	size_t done;
	unsigned n = 0;

	(void)arg;
	if (vibefs_dir_root(wmount->mnt_ictx, 0, &root) != 0)
		return;
	memset(&cr, 0, sizeof(cr));
	cr.cr_mode = VIBEFS_S_IFREG | 0644;
	while (!__atomic_load_n(&wstop, __ATOMIC_SEQ_CST)) {
		snprintf(name, sizeof(name), "w%u", n);
		pat(buf, sizeof(buf), (int)n + 100, 0);
		if (vibefs_dir_create(root, name, strlen(name), &cr, &f) != 0)
			break;
		if (vibefs_ic_write(f, 0, buf, sizeof(buf), &done) != 0)
			break;
		(void)vibefs_ic_put(f);
		n++;
	}
	(void)vibefs_ic_put(root);
	wcount = n;
}

static void
t_grow_concurrent(void)
{
	struct timg ti;
	struct disk d;
	struct vibefs_dev *nv[1], *all[2];
	struct vibefs_mount *m;
	struct vibefs_grow_args ga;
	struct vibefs_grow_result res;
	vibefs_thread_t th;
	struct vibefs_ic *root, *f;
	uint8_t buf[3000], want[3000];
	char name[32];
	size_t done;
	unsigned i, bad = 0;
	int nprob;

	timg_make(&ti, "ctlcc", 1, 200 * MIB, 0);
	disk_make(&d, "ctlcc", 0, 700 * MIB);
	nv[0] = dv(&d);
	all[0] = ti.dev[0];
	all[1] = nv[0];
	memset(&ga, 0, sizeof(ga));
	ga.ga_new = nv;
	ga.ga_nnew = 1;
	CHECK(mount_flags(ti.dev, 1, 0, &m) == 0);
	if (m == NULL)
		goto out;
	populate(m, "a", 8);
	wmount = m;
	wstop = 0;
	wcount = 0;
	CHECK(vibefs_thread_create(&th, writer, NULL, "writer") == 0);
	ti_sleep_ms(30);
	CHECK(vibefs_mount_grow(m, &ga, &res, msg, sizeof(msg)) == 0);
	CHECK(res.gr_disks_added == 1);
	ti_sleep_ms(30);
	__atomic_store_n(&wstop, 1, __ATOMIC_SEQ_CST);
	vibefs_thread_join(&th);
	CHECK(wcount > 0);
	CHECK(verify(m, "a", 8) == 0);
	CHECK(vibefs_dir_root(m->mnt_ictx, 0, &root) == 0);
	for (i = 0; i < wcount; i++) {
		snprintf(name, sizeof(name), "w%u", i);
		pat(want, sizeof(want), (int)i + 100, 0);
		if (vibefs_dir_lookup(root, name, strlen(name), &f) != 0) {
			bad++;
			continue;
		}
		if (vibefs_ic_read(f, 0, buf, sizeof(buf), &done) != 0 ||
		    done != sizeof(buf) || memcmp(buf, want, sizeof(buf)) != 0)
			bad++;
		(void)vibefs_ic_put(f);
	}
	(void)vibefs_ic_put(root);
	CHECK(bad == 0);
	CHECK(vibefs_unmount(m) == 0);
	nprob = problems(all, 2);
	if (nprob != 0)
		fprintf(stderr, "concurrent: check:\n%s", probs);
	CHECK(nprob == 0);
out:
	disk_close(&d);
	timg_close(&ti);
}

/* ------------------------------------------------------------------ */
/* the control socket of a mounted file system */

static void
sa_path(struct sockaddr_un *sa, const char *path)
{
	size_t l = strlen(path);

	if (l >= sizeof(sa->sun_path))
		l = sizeof(sa->sun_path) - 1;
	memcpy(sa->sun_path, path, l);
	sa->sun_path[l] = 0;
}

/* A frame by hand: length, then the NUL-terminated fields. */
static int
raw_call(const char *sock, const uint8_t *payload, size_t len,
    char *reply, size_t cap)
{
	struct sockaddr_un sa;
	uint8_t hdr[4];
	ssize_t n;
	size_t got = 0;
	int fd;

	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	CHECK(fd >= 0);
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	sa_path(&sa, sock);
	CHECK(connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
	hdr[0] = (uint8_t)(len >> 24);
	hdr[1] = (uint8_t)(len >> 16);
	hdr[2] = (uint8_t)(len >> 8);
	hdr[3] = (uint8_t)len;
	CHECK(write(fd, hdr, 4) == 4);
	if (len != 0)
		CHECK(write(fd, payload, len) == (ssize_t)len);
	/* The reply: a frame; "" if the daemon closed without one. */
	reply[0] = '\0';
	if (read(fd, hdr, 4) == 4) {
		size_t want = ((size_t)hdr[2] << 8) | hdr[3];

		while (got < want && got + 1 < cap &&
		    (n = read(fd, reply + got, want - got)) > 0)
			got += (size_t)n;
		reply[got] = '\0';
	}
	close(fd);
	return (int)got;
}

static void
t_ctlsock(void)
{
	struct timg ti;
	struct disk d, d2, small;
	struct vibefs_mount *m;
	struct vibefs_ctlsrv *srv, *srv2;
	struct vibefs_ctl_info ci;
	struct vibefs_grow_result res;
	struct vibefs_dev *all[3];
	vibefs_thread_t th;
	struct sockaddr_un sa;
	char sock[PATH_MAX], sock2[PATH_MAX], rep[256], dir[200];
	const char *paths[3];
	const char *tmp = getenv("TMPDIR");
	char *real;
	struct stat st;
	int nprob, fd;

	if (tmp == NULL || strlen(tmp) > 100)
		tmp = "/tmp";
	dir[0] = '\0';
	timg_make(&ti, "ctlsk", 1, 200 * MIB, 0);
	disk_make(&d, "ctlsk", 0, 400 * MIB);
	disk_make(&d2, "ctlsk", 1, 300 * MIB);
	disk_make(&small, "ctlsk", 2, 2 * MIB);
	all[0] = ti.dev[0];
	all[1] = dv(&d);
	all[2] = dv(&d2);
	CHECK(mount_flags(ti.dev, 1, 0, &m) == 0);
	if (m == NULL)
		goto out;
	populate(m, "a", 8);

	/*
	 * The default place of the socket: one per mount point. The mount
	 * point is a directory of its own, so that two runs of this test (the
	 * same user, the same TMPDIR) do not meet on one socket.
	 */
	snprintf(dir, sizeof(dir), "%s/vibefs-ctlsk-XXXXXX", tmp);
	CHECK(mkdtemp(dir) != NULL);
	CHECK(vibefs_ctlsock_path(dir, 1, sock, sizeof(sock)) == 0);
	CHECK(vibefs_ctlsock_path("/", 1, sock2, sizeof(sock2)) == 0);
	CHECK(strcmp(sock, sock2) != 0);
	real = realpath(dir, NULL);
	CHECK(real != NULL);
	if (real != NULL) {
		CHECK(vibefs_ctlsock_path(real, 1, sock2, sizeof(sock2)) == 0);
		CHECK(strcmp(sock, sock2) == 0);	/* the real path counts */
		free(real);
	}
	CHECK(vibefs_ctlsock_path("/nonexistent-vibefs-dir", 1, sock2,
	    sizeof(sock2)) == ENOENT);

	CHECK(vibefs_ctlsrv_start(&srv, m, dir, NULL, 512, msg, sizeof(msg)) ==
	    0);
	if (srv == NULL)
		goto closem;
	CHECK(stat(sock, &st) == 0 && S_ISSOCK(st.st_mode));
	CHECK((st.st_mode & 077) == 0);		/* only its owner */
	/* Another daemon on the same socket: refused, the first goes on. */
	CHECK(vibefs_ctlsrv_start(&srv2, m, dir, NULL, 512, msg,
	    sizeof(msg)) == EADDRINUSE);
	CHECK(srv2 == NULL);

	CHECK(vibefs_ctlsock_info(sock, &ci, msg, sizeof(msg)) == 0);
	CHECK(strcmp(ci.ci_name, "test") == 0 && ci.ci_ndisks == 1 &&
	    ci.ci_nregions == 1 && !ci.ci_rdonly);

	/* The space of the disks, as the mount itself counts it. */
	{
		struct vibefs_vusage ua, ub;

		CHECK(vibefs_ctlsock_usage(sock, &ua, msg, sizeof(msg)) == 0);
		CHECK(vibefs_mount_usage(m, &ub) == 0);
		CHECK(ua.u_ndisks == 1 && ua.u_ndisks == ub.u_ndisks &&
		    ua.u_total == ub.u_total && ua.u_free == ub.u_free &&
		    ua.u_avail == ub.u_avail && ua.u_total > 0 &&
		    strcmp(ua.u_disk[0].ud_name, ub.u_disk[0].ud_name) == 0 &&
		    ua.u_disk[0].ud_regions == 1 &&
		    ua.u_disk[0].ud_total == ub.u_disk[0].ud_total &&
		    ua.u_disk[0].ud_free == ub.u_disk[0].ud_free &&
		    ua.u_disk[0].ud_avail == ub.u_disk[0].ud_avail);
	}
	CHECK(raw_call(sock, (const uint8_t *)"USAGE\0x\0", 8, rep,
	    sizeof(rep)) > 0 && strncmp(rep, "ERR", 3) == 0);

	/* Malformed requests are answered, not obeyed. */
	CHECK(raw_call(sock, (const uint8_t *)"BOGUS", 6, rep,
	    sizeof(rep)) > 0 && strncmp(rep, "ERR", 3) == 0);
	CHECK(raw_call(sock, (const uint8_t *)"INFO", 4, rep,
	    sizeof(rep)) > 0 && strncmp(rep, "ERR", 3) == 0);	/* no NUL */
	CHECK(raw_call(sock, (const uint8_t *)"", 0, rep, sizeof(rep)) > 0 &&
	    strncmp(rep, "ERR", 3) == 0);
	CHECK(raw_call(sock, (const uint8_t *)"GROW\0x\0", 7, rep,
	    sizeof(rep)) > 0 && strncmp(rep, "ERR", 3) == 0);	/* flags */
	CHECK(raw_call(sock, (const uint8_t *)"GROW\0" "99\0", 7, rep,
	    sizeof(rep)) > 0 && strncmp(rep, "ERR", 3) == 0);
	/* A length past the limit: dropped without an answer. */
	{
		uint8_t big[4] = { 0x7f, 0xff, 0xff, 0xff };

		fd = socket(AF_UNIX, SOCK_STREAM, 0);
		CHECK(fd >= 0);
		memset(&sa, 0, sizeof(sa));
		sa.sun_family = AF_UNIX;
		sa_path(&sa, sock);
		CHECK(connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
		CHECK(write(fd, big, 4) == 4);
		CHECK(read(fd, rep, sizeof(rep)) <= 0);
		close(fd);
	}
	CHECK(vibefs_ctlsock_info(sock, &ci, msg, sizeof(msg)) == 0);

	/* Refusals of the grow, one by one: nothing is written or kept. */
	paths[0] = "relative.img";
	CHECK(vibefs_ctlsock_grow(sock, paths, 1, 0, &res, msg,
	    sizeof(msg)) == EINVAL);
	paths[0] = "/nonexistent-vibefs-disk";
	CHECK(vibefs_ctlsock_grow(sock, paths, 1, 0, &res, msg,
	    sizeof(msg)) == ENOENT);
	paths[0] = d.path;
	paths[1] = d.path;
	CHECK(vibefs_ctlsock_grow(sock, paths, 2, 0, &res, msg,
	    sizeof(msg)) == EEXIST);
	CHECK(vibefs_ctlsock_grow(sock, paths, 1, 4, &res, msg,
	    sizeof(msg)) == EINVAL);
	paths[0] = small.path;
	CHECK(vibefs_ctlsock_grow(sock, paths, 1, 0, &res, msg,
	    sizeof(msg)) == ENOSPC);
	CHECK(vibefs_ctlsock_info(sock, &ci, msg, sizeof(msg)) == 0 &&
	    ci.ci_ndisks == 1);

	/* A plan changes nothing. */
	paths[0] = d.path;
	CHECK(vibefs_ctlsock_grow(sock, paths, 1, VIBEFS_GROW_DRYRUN, &res,
	    msg, sizeof(msg)) == 0);
	CHECK(res.gr_disks_added == 1 && res.gr_regions_added >= 1);
	CHECK(vibefs_ctlsock_info(sock, &ci, msg, sizeof(msg)) == 0 &&
	    ci.ci_ndisks == 1 && ci.ci_nregions == 1);

	/* The grow, with another thread creating files. */
	wmount = m;
	wstop = 0;
	wcount = 0;
	CHECK(vibefs_thread_create(&th, writer, NULL, "writer") == 0);
	ti_sleep_ms(30);
	paths[0] = d.path;
	paths[1] = d2.path;
	CHECK(vibefs_ctlsock_grow(sock, paths, 2, 0, &res, msg,
	    sizeof(msg)) == 0);
	CHECK(res.gr_disks_added == 2 && res.gr_ndisks == 3 &&
	    res.gr_nregions == 1 + res.gr_regions_added);
	ti_sleep_ms(30);
	__atomic_store_n(&wstop, 1, __ATOMIC_SEQ_CST);
	vibefs_thread_join(&th);
	CHECK(wcount > 0);
	CHECK(vibefs_ctlsock_info(sock, &ci, msg, sizeof(msg)) == 0 &&
	    ci.ci_ndisks == 3 && ci.ci_nregions == res.gr_nregions);
	/* The same disk again: it is a member now, and the daemon holds it. */
	paths[0] = d.path;
	CHECK(vibefs_ctlsock_grow(sock, paths, 1, 0, &res, msg,
	    sizeof(msg)) == EBUSY);
	/* Nothing named, nothing grew: nothing to do. */
	CHECK(vibefs_ctlsock_grow(sock, paths, 0, 0, &res, msg,
	    sizeof(msg)) == 0);
	CHECK(res.gr_disks_added == 0 && res.gr_regions_added == 0);
	populate(m, "b", 8);
	CHECK(verify(m, "a", 8) == 0 && verify(m, "b", 8) == 0);

	/* A socket left by a daemon that died is replaced by the next one. */
	vibefs_ctlsrv_stop(srv);
	CHECK(access(sock, F_OK) != 0);
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	CHECK(fd >= 0);
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	sa_path(&sa, sock);
	CHECK(bind(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
	close(fd);			/* the file stays, nobody answers */
	CHECK(vibefs_ctlsock_info(sock, &ci, msg, sizeof(msg)) != 0);
	CHECK(vibefs_ctlsrv_start(&srv2, m, dir, NULL, 512, msg,
	    sizeof(msg)) == 0);
	CHECK(vibefs_ctlsock_info(sock, &ci, msg, sizeof(msg)) == 0);
	vibefs_ctlsrv_stop(srv2);
	CHECK(vibefs_ctlsock_info(sock, &ci, msg, sizeof(msg)) != 0);

	/* The devices it opened close after the unmount. */
	CHECK(vibefs_unmount(m) == 0);
	m = NULL;
	vibefs_ctlsrv_destroy(srv2);
	vibefs_ctlsrv_destroy(srv);
	nprob = problems(all, 3);
	if (nprob != 0)
		fprintf(stderr, "ctlsock: check:\n%s", probs);
	CHECK(nprob == 0);
	CHECK(verify_ro(all, 3, "a", 8) == 0);
	CHECK(verify_ro(all, 3, "b", 8) == 0);
closem:
	if (m != NULL)
		CHECK(vibefs_unmount(m) == 0);
out:
	if (dir[0] != '\0')
		(void)rmdir(dir);
	disk_close(&small);
	disk_close(&d2);
	disk_close(&d);
	timg_close(&ti);
}

/* ------------------------------------------------------------------ */
/* the limits of the control socket */

/*
 * The test is built with VIBEFS_CTL_MAXDEVS = 4 (Makefile): the daemon takes
 * that many disks in all, whatever the requests; a disk that the file
 * system did not take does not count; the same disk by two names is one.
 */
static void
t_ctlsock_limits(void)
{
	struct timg ti;
	struct disk d[VIBEFS_CTL_MAXDEVS + 1], small;
	struct vibefs_mount *m;
	struct vibefs_ctlsrv *srv;
	struct vibefs_ctl_info ci;
	struct vibefs_grow_result res;
	struct vibefs_dev *all[VIBEFS_CTL_MAXDEVS + 1];
	const char *paths[VIBEFS_CTL_MAXDEVS + 1];
	char sock[PATH_MAX], dir[200], sym[260], hard[260], rep[256];
	uint8_t req[2048];
	const char *tmp = getenv("TMPDIR");
	size_t len;
	unsigned i;
	int nprob;

	if (tmp == NULL || strlen(tmp) > 100)
		tmp = "/tmp";
	dir[0] = '\0';
	sym[0] = hard[0] = '\0';
	timg_make(&ti, "ctlmx", 1, 200 * MIB, 0);
	for (i = 0; i < VIBEFS_CTL_MAXDEVS + 1; i++)
		disk_make(&d[i], "ctlmx", (int)i, 300 * MIB);
	disk_make(&small, "ctlmx", 9, 2 * MIB);
	all[0] = ti.dev[0];
	for (i = 0; i < VIBEFS_CTL_MAXDEVS; i++)
		all[1 + i] = dv(&d[i]);
	CHECK(mount_flags(ti.dev, 1, 0, &m) == 0);
	if (m == NULL)
		goto out;
	populate(m, "a", 5);
	snprintf(dir, sizeof(dir), "%s/vibefs-ctlmx-XXXXXX", tmp);
	CHECK(mkdtemp(dir) != NULL);
	CHECK(vibefs_ctlsock_path(dir, 1, sock, sizeof(sock)) == 0);
	CHECK(vibefs_ctlsrv_start(&srv, m, dir, NULL, 512, msg, sizeof(msg)) ==
	    0);
	if (srv == NULL)
		goto closem;

	/* A disk that the file system did not take is not counted. */
	paths[0] = small.path;
	for (i = 0; i < VIBEFS_CTL_MAXDEVS; i++)
		CHECK(vibefs_ctlsock_grow(sock, paths, 1, 0, &res, msg,
		    sizeof(msg)) == ENOSPC);

	/* More paths than the daemon takes: refused, by both sides. */
	for (i = 0; i < VIBEFS_CTL_MAXDEVS + 1; i++)
		paths[i] = d[i].path;
	CHECK(vibefs_ctlsock_grow(sock, paths, VIBEFS_CTL_MAXDEVS + 1, 0, &res,
	    msg, sizeof(msg)) == E2BIG);
	len = 0;
	memcpy(req + len, "GROW", 5);
	len += 5;
	memcpy(req + len, "0", 2);
	len += 2;
	for (i = 0; i < VIBEFS_CTL_MAXDEVS + 1; i++)
		len += (size_t)snprintf((char *)req + len, sizeof(req) - len,
		    "/nonexistent-%u", i) + 1;
	CHECK(raw_call(sock, req, len, rep, sizeof(rep)) > 0 &&
	    strncmp(rep, "ERR", 3) == 0);
	{
		char want[16];

		snprintf(want, sizeof(want), "%d", E2BIG);
		CHECK(strcmp(rep + 4, want) == 0);
	}

	/* The same disk by two names (a link, a hard link): one disk. */
	snprintf(sym, sizeof(sym), "%s.sym", d[0].path);
	snprintf(hard, sizeof(hard), "%s.hard", d[0].path);
	CHECK(symlink(d[0].path, sym) == 0);
	CHECK(link(d[0].path, hard) == 0);
	paths[0] = d[0].path;
	paths[1] = sym;
	CHECK(vibefs_ctlsock_grow(sock, paths, 2, 0, &res, msg,
	    sizeof(msg)) == EEXIST);
	paths[1] = hard;
	CHECK(vibefs_ctlsock_grow(sock, paths, 2, 0, &res, msg,
	    sizeof(msg)) == EEXIST);
	paths[0] = sym;
	paths[1] = hard;
	CHECK(vibefs_ctlsock_grow(sock, paths, 2, 0, &res, msg,
	    sizeof(msg)) == EEXIST);
	CHECK(vibefs_ctlsock_info(sock, &ci, msg, sizeof(msg)) == 0 &&
	    ci.ci_ndisks == 1);

	/* The daemon takes MAXDEVS disks in all, in as many requests. */
	paths[0] = d[0].path;
	paths[1] = d[1].path;
	CHECK(vibefs_ctlsock_grow(sock, paths, 2, 0, &res, msg,
	    sizeof(msg)) == 0);
	paths[0] = d[2].path;
	paths[1] = d[3].path;
	CHECK(vibefs_ctlsock_grow(sock, paths, 2, 0, &res, msg,
	    sizeof(msg)) == 0);
	CHECK(vibefs_ctlsock_info(sock, &ci, msg, sizeof(msg)) == 0 &&
	    ci.ci_ndisks == 5);
	paths[0] = d[4].path;
	CHECK(vibefs_ctlsock_grow(sock, paths, 1, 0, &res, msg,
	    sizeof(msg)) == E2BIG);
	CHECK(vibefs_ctlsock_info(sock, &ci, msg, sizeof(msg)) == 0 &&
	    ci.ci_ndisks == 5);
	/* Nothing named: nothing to open, whatever the count. */
	CHECK(vibefs_ctlsock_grow(sock, paths, 0, 0, &res, msg,
	    sizeof(msg)) == 0);

	vibefs_ctlsrv_stop(srv);
	CHECK(vibefs_unmount(m) == 0);
	m = NULL;
	vibefs_ctlsrv_destroy(srv);
	nprob = problems(all, VIBEFS_CTL_MAXDEVS + 1);
	if (nprob != 0 && nprob != -1)
		fprintf(stderr, "ctlsock limits: check:\n%s", probs);
	CHECK(nprob == 0);
closem:
	if (m != NULL)
		CHECK(vibefs_unmount(m) == 0);
out:
	if (sym[0] != '\0')
		(void)unlink(sym);
	if (hard[0] != '\0')
		(void)unlink(hard);
	if (dir[0] != '\0')
		(void)rmdir(dir);
	disk_close(&small);
	for (i = 0; i < VIBEFS_CTL_MAXDEVS + 1; i++)
		disk_close(&d[i]);
	timg_close(&ti);
}

/* ------------------------------------------------------------------ */
/* who may talk to the daemon: the directory of the socket, the peer */

/*
 * The cases of the directory of the socket, run by the user the daemon
 * would be: under rt (the XDG_RUNTIME_DIR) the directory "vibefs" must be
 * private (no access for group and others), a directory, and ours. foreign:
 * rt2 holds a directory of "vibefs" that belongs to someone else (a test
 * run by root has it).
 */
static void
ctldir_cases(const char *rt, const char *rt2, const char *mp)
{
	char sock[PATH_MAX], d[300];
	struct stat st;
	int fd;

	CHECK(setenv("XDG_RUNTIME_DIR", rt, 1) == 0);
	snprintf(d, sizeof(d), "%s/vibefs", rt);

	/* Not there: it is made when asked for, private. */
	CHECK(vibefs_ctlsock_path(mp, 0, sock, sizeof(sock)) == ENOENT);
	CHECK(vibefs_ctlsock_path(mp, 1, sock, sizeof(sock)) == 0);
	CHECK(strncmp(sock, d, strlen(d)) == 0);
	CHECK(stat(d, &st) == 0 && S_ISDIR(st.st_mode) &&
	    (st.st_mode & 077) == 0);
	CHECK(vibefs_ctlsock_path(mp, 0, sock, sizeof(sock)) == 0);

	/* Open to the group or to the others: refused, both ways. */
	CHECK(chmod(d, 0750) == 0);
	CHECK(vibefs_ctlsock_path(mp, 0, sock, sizeof(sock)) == EACCES);
	CHECK(vibefs_ctlsock_path(mp, 1, sock, sizeof(sock)) == EACCES);
	CHECK(chmod(d, 0705) == 0);
	CHECK(vibefs_ctlsock_path(mp, 1, sock, sizeof(sock)) == EACCES);
	CHECK(chmod(d, 0700) == 0);
	CHECK(vibefs_ctlsock_path(mp, 1, sock, sizeof(sock)) == 0);

	/* Not a directory (a private file of ours, a link): refused. */
	CHECK(rmdir(d) == 0);
	fd = open(d, O_CREAT | O_WRONLY | O_EXCL, 0600);
	CHECK(fd >= 0);
	if (fd >= 0)
		close(fd);
	CHECK(vibefs_ctlsock_path(mp, 1, sock, sizeof(sock)) == EACCES);
	CHECK(unlink(d) == 0);
	CHECK(symlink(rt, d) == 0);
	CHECK(vibefs_ctlsock_path(mp, 1, sock, sizeof(sock)) == EACCES);
	CHECK(unlink(d) == 0);

	/* Somebody else's, however private. */
	if (rt2 != NULL) {
		CHECK(setenv("XDG_RUNTIME_DIR", rt2, 1) == 0);
		CHECK(vibefs_ctlsock_path(mp, 1, sock, sizeof(sock)) ==
		    EACCES);
		CHECK(vibefs_ctlsock_path(mp, 0, sock, sizeof(sock)) ==
		    EACCES);
	}
}

static int
mk_dir(char *out, size_t cap, const char *tag)
{
	const char *tmp = getenv("TMPDIR");

	if (tmp == NULL || strlen(tmp) > 100)
		tmp = "/tmp";
	snprintf(out, cap, "%s/vibefs-%s-XXXXXX", tmp, tag);
	return mkdtemp(out) != NULL ? 0 : -1;
}

/* Runs fn in a child with the identity of nobody; returns its exit status. */
static void
as_nobody(void (*fn)(void *), void *arg)
{
	pid_t pid;
	int st = 0;

	fflush(NULL);
	pid = fork();
	CHECK(pid >= 0);
	if (pid < 0)
		return;
	if (pid == 0) {
		if (setgid(65534) != 0 || setuid(65534) != 0)
			_exit(2);
		fn(arg);
		_exit(vt_failures != 0 ? 1 : 0);
	}
	CHECK(waitpid(pid, &st, 0) == pid);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

struct ctldir_arg {
	char	rt[260], rt2[260], mp[260];
};

static void
ctldir_child(void *a)
{
	struct ctldir_arg *c = a;

	ctldir_cases(c->rt, c->rt2, c->mp);
}

struct peer_arg {
	char	sock[PATH_MAX];
};

static void
peer_child(void *a)
{
	struct peer_arg *p = a;
	struct sockaddr_un sa;
	uint8_t hdr[4];
	char rep[16];
	int fd;

	/*
	 * The daemon runs as root and this is not root: the answer is an
	 * error before any request (it is only read here, nothing is sent,
	 * so that the daemon closing the connection loses nothing).
	 */
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	CHECK(fd >= 0);
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	sa_path(&sa, p->sock);
	CHECK(connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
	memset(rep, 0, sizeof(rep));
	CHECK(read(fd, hdr, 4) == 4);
	CHECK(read(fd, rep, 3) == 3 && strcmp(rep, "ERR") == 0);
	close(fd);
}

static void
t_ctlsock_access(void)
{
	struct ctldir_arg ca;
	struct peer_arg pa;
	struct timg ti;
	struct vibefs_mount *m;
	struct vibefs_ctlsrv *srv;
	struct vibefs_ctl_info ci;
	char sockdir[260], *saved = NULL, *s;
	char r2sub[300];
	int root = geteuid() == 0;

	memset(&ca, 0, sizeof(ca));
	s = getenv("XDG_RUNTIME_DIR");
	if (s != NULL)
		saved = strdup(s);
	CHECK(mk_dir(ca.rt, sizeof(ca.rt), "ctldir") == 0);
	CHECK(mk_dir(ca.mp, sizeof(ca.mp), "ctlmp") == 0);
	if (root) {
		/* The daemon of root has /run/vibefs; the cases are for a user. */
		CHECK(mk_dir(ca.rt2, sizeof(ca.rt2), "ctlrt2") == 0);
		CHECK(chmod(ca.rt, 0777) == 0);
		CHECK(chmod(ca.rt2, 0755) == 0);
		CHECK(chmod(ca.mp, 0755) == 0);
		snprintf(r2sub, sizeof(r2sub), "%s/vibefs", ca.rt2);
		CHECK(mkdir(r2sub, 0700) == 0);	/* root's, private */
		as_nobody(ctldir_child, &ca);
		CHECK(rmdir(r2sub) == 0);
		(void)rmdir(ca.rt2);
	} else {
		ca.rt2[0] = '\0';
		ctldir_cases(ca.rt, NULL, ca.mp);
	}
	{
		char sub[300];

		snprintf(sub, sizeof(sub), "%s/vibefs", ca.rt);
		(void)rmdir(sub);
	}
	(void)rmdir(ca.rt);
	if (saved != NULL) {
		(void)setenv("XDG_RUNTIME_DIR", saved, 1);
		free(saved);
	} else
		(void)unsetenv("XDG_RUNTIME_DIR");

	/*
	 * The peer: another user is refused. Only root can be another user;
	 * the socket is opened for the test (a directory of its own).
	 */
	if (!root) {
		(void)rmdir(ca.mp);
		printf("  control socket access: peer of another user "
		    "skipped (not root)\n");
		return;
	}
	timg_make(&ti, "ctlpr", 1, 200 * MIB, 0);
	CHECK(mount_flags(ti.dev, 1, 0, &m) == 0);
	CHECK(mk_dir(sockdir, sizeof(sockdir), "ctlpeer") == 0);
	CHECK(chmod(sockdir, 0755) == 0);
	snprintf(pa.sock, sizeof(pa.sock), "%s/s.sock", sockdir);
	if (m != NULL) {
		CHECK(vibefs_ctlsrv_start(&srv, m, ca.mp, pa.sock, 512, msg,
		    sizeof(msg)) == 0);
		if (srv != NULL) {
			CHECK(chmod(pa.sock, 0666) == 0);
			/* root is the user of this daemon: answered. */
			CHECK(vibefs_ctlsock_info(pa.sock, &ci, msg,
			    sizeof(msg)) == 0);
			as_nobody(peer_child, &pa);
			CHECK(vibefs_ctlsock_info(pa.sock, &ci, msg,
			    sizeof(msg)) == 0);
			vibefs_ctlsrv_stop(srv);
		}
		CHECK(vibefs_unmount(m) == 0);
		vibefs_ctlsrv_destroy(srv);
	}
	(void)rmdir(sockdir);
	(void)rmdir(ca.mp);
	timg_close(&ti);
}

/* ------------------------------------------------------------------ */
/* a stop at every write of a grow */

/* Mounts after a stop: the disks the labels need, whatever they are. */
static int
mount_after_crash(struct vibefs_dev *const *old, unsigned nold,
    struct vibefs_dev *const *nw, unsigned nnew, struct vibefs_mount **mp)
{
	struct vibefs_dev *all[8];
	unsigned i;
	int error;

	error = mount_flags(old, nold, VIBEFS_MNT_FORCE, mp);
	if (error != ENXIO || nnew == 0)
		return error;
	for (i = 0; i < nold; i++)
		all[i] = old[i];
	for (i = 0; i < nnew; i++)
		all[nold + i] = nw[i];
	return mount_flags(all, nold + nnew, VIBEFS_MNT_FORCE, mp);
}

#define CRASH_MAX	700

/* kind 0: a new disk; 1: a LUN that grew. */
static void
t_grow_crash(int kind, unsigned dshift)
{
	struct timg ti;
	struct disk d;
	struct vibefs_dev *nv[1], *all[2];
	struct vibefs_mount *m;
	struct vibefs_grow_args ga;
	struct vibefs_grow_result res;
	unsigned long n;
	unsigned nall, nnew = kind == 0 ? 1 : 0, crashes = 0, done = 0;
	unsigned c0;
	int error, nprob, leak_ok;

	for (n = 0; n < CRASH_MAX && !done; n++) {
		c0 = crashes;
		ti_budget = -1;
		timg_make_ex(&ti, "ctlcr", 1, 200 * MIB, 0, dshift);
		memset(&d, 0, sizeof(d));
		all[0] = ti.dev[0];
		nall = 1;
		memset(&ga, 0, sizeof(ga));
		if (kind == 0) {
			disk_make(&d, "ctlcr", 0, 300 * MIB);
			nv[0] = dv(&d);
			all[1] = nv[0];
			nall = 2;
			ga.ga_new = nv;
			ga.ga_nnew = 1;
		} else
			CHECK(truncate(ti.path[0], (off_t)(600 * MIB)) == 0);

		/* The disk of a LUN is looked at again only when mounted. */
		CHECK(mount_flags(ti.dev, 1, 0, &m) == 0);
		if (m == NULL)
			goto next;
		populate(m, "a", 6);
		CHECK(vibefs_mount_sync(m) == 0);
		CHECK(vibefs_mount_sync(m) == 0);
		ti_budget = (long)n;
		error = vibefs_mount_grow(m, &ga, &res, msg, sizeof(msg));
		ti_budget = -1;
		if (error == 0) {
			done = 1;
			CHECK(vibefs_unmount(m) == 0);
		} else {
			crashes++;
			vibefs_mount_drop(m);
			if ((n & 1) == 0) {
				/* Straight to the grow again, offline. */
				ga.ga_flags = VIBEFS_GROW_UNCLEAN;
			} else {
				/* A mount first: it sees the files, then goes. */
				CHECK(mount_after_crash(ti.dev, 1, nv, nnew, &m) ==
				    0);
				if (m != NULL) {
					CHECK(verify(m, "a", 6) == 0);
					CHECK(vibefs_unmount(m) == 0);
				}
			}
			error = vibefs_grow_offline(ti.dev, 1, &ga, &res, msg,
			    sizeof(msg));
			if (error != 0)
				fprintf(stderr, "crash %lu: grow again: %s "
				    "(%d)\n", n, msg, error);
			CHECK(error == 0);
		}
		nprob = problems(all, nall);
		/*
		 * A stop after the labels leaks the blocks of the old second
		 * copy of the critical metadata (the free was not on the disk
		 * yet): vibefs_check names them and nothing else.
		 */
		leak_ok = crashes != c0 && nprob == leaks();
		if (nprob != 0 && !leak_ok)
			fprintf(stderr, "crash %lu (kind %d): check:\n%s", n,
			    kind, probs);
		CHECK(nprob == 0 || leak_ok);
		CHECK(verify_ro(all, nall, "a", 6) == 0);
next:
		if (kind == 0)
			disk_close(&d);
		timg_close(&ti);
	}
	CHECK(done);
	CHECK(crashes > 20);
	printf("  grow, stop at every write (%s): %u stops tried\n",
	    kind == 0 ? "new disk" : "LUN", crashes);
}

/* ------------------------------------------------------------------ */
/* a grow that fails with the process alive */

/*
 * The grow fails at the n-th write and the mount goes on (the daemon does):
 * the topology in memory must be what it was, the labels that the unmount
 * writes must describe the disks that are in the tables, and the same grow
 * given again must work. kind 0: a new disk; 1: a LUN that grew. once: one
 * write fails (a transient error: the disks are put back as they were, and
 * the check finds nothing at once) (a new disk; a LUN has its partition table grown
 * by then); else every write from the n-th on fails
 * until the grow returns (the disk is gone for a while: the memory is as it
 * was, and the grow given again repairs the disks).
 */
static void
t_grow_live_error(int kind, unsigned dshift, int once)
{
	struct timg ti;
	struct disk d;
	struct vibefs_dev *nv[1], *all[2];
	struct vibefs_mount *m;
	struct vibefs_grow_args ga;
	struct vibefs_grow_result res;
	unsigned long n;
	unsigned nall, failures = 0, done = 0, nd0, nr0;
	int error, nprob;

	for (n = 0; n < CRASH_MAX && !done; n++) {
		ti_budget = -1;
		timg_make_ex(&ti, "ctllv", 1, 200 * MIB, 0, dshift);
		memset(&d, 0, sizeof(d));
		all[0] = ti.dev[0];
		nall = 1;
		memset(&ga, 0, sizeof(ga));
		if (kind == 0) {
			disk_make(&d, "ctllv", 0, 300 * MIB);
			nv[0] = dv(&d);
			all[1] = nv[0];
			nall = 2;
			ga.ga_new = nv;
			ga.ga_nnew = 1;
		} else
			CHECK(truncate(ti.path[0], (off_t)(600 * MIB)) == 0);
		CHECK(mount_flags(ti.dev, 1, 0, &m) == 0);
		if (m == NULL)
			goto next;
		populate(m, "a", 6);
		CHECK(vibefs_mount_sync(m) == 0);
		CHECK(vibefs_mount_sync(m) == 0);
		nd0 = m->mnt_fs->fs_ndisks;
		nr0 = m->mnt_fs->fs_nregions;
		if (once)
			ti_once = (long)n;
		else
			ti_budget = (long)n;
		error = vibefs_mount_grow(m, &ga, &res, msg, sizeof(msg));
		ti_budget = -1;
		ti_once = -1;
		if (error == 0) {
			done = 1;
			CHECK(m->mnt_fs->fs_ndisks == nd0 + (kind == 0));
			CHECK(vibefs_unmount(m) == 0);
		} else {
			failures++;
			/* Nothing of the failed grow is left in memory. */
			CHECK(m->mnt_fs->fs_ndisks == nd0);
			CHECK(m->mnt_fs->fs_nregions == nr0);
			CHECK(vibefs_le32_get(&m->mnt_fs->fs_sb.sb_ndisks) == nd0);
			CHECK(vibefs_le32_get(&m->mnt_fs->fs_sb.sb_nregions) ==
			    nr0);
			/* The file system is in use as before. */
			CHECK(verify(m, "a", 6) == 0);
			populate(m, "b", 3);
			/* A clean unmount: the labels say what the tables say. */
			CHECK(vibefs_unmount(m) == 0);
			nprob = problems(ti.dev, 1);
			if (nprob != 0 && once && kind == 0)
				fprintf(stderr, "live error %lu (kind %d): "
				    "check:\n%s", n, kind, probs);
			CHECK(nprob == 0 || !once || kind != 0);
			CHECK(verify_ro(ti.dev, 1, "a", 6) == 0);
			CHECK(verify_ro(ti.dev, 1, "b", 3) == 0);
			/*
			 * A LUN: its partition table is the first thing the grow
			 * writes; with that on the disk, the label at the old end of
			 * the partition is what the grow given again replaces.
			 */
			if (kind == 0)
				labels_ok(ti.dev, 1, nd0, nr0);
			/* The same grow again, on a mount: it works. */
			CHECK(mount_flags(ti.dev, 1, 0, &m) == 0);
			if (m != NULL) {
				error = vibefs_mount_grow(m, &ga, &res, msg,
				    sizeof(msg));
				if (error != 0)
					fprintf(stderr, "live error %lu: grow "
					    "again: %s (%d)\n", n, msg, error);
				CHECK(error == 0);
				CHECK(m->mnt_fs->fs_ndisks == nd0 + (kind == 0));
				CHECK(vibefs_unmount(m) == 0);
			}
		}
		nprob = problems(all, nall);
		if (nprob != 0)
			fprintf(stderr, "live error %lu (kind %d): check:\n%s", n,
			    kind, probs);
		CHECK(nprob == 0);
		CHECK(verify_ro(all, nall, "a", 6) == 0);
next:
		if (kind == 0)
			disk_close(&d);
		timg_close(&ti);
	}
	CHECK(done);
	CHECK(failures > 20);
	printf("  grow, %s with the mount alive (%s): %u tried\n",
	    once ? "error at every write" : "disk gone from every write",
	    kind == 0 ? "new disk" : "LUN", failures);
}

/* ------------------------------------------------------------------ */
/* a grow that runs out of memory */

/*
 * One allocation fails, at every one of those of a grow in turn: the grow
 * is refused, or it is done and only the allocator did not take the new
 * regions; either way the file system goes on, the same command given
 * again finishes it, and vibefs_check finds nothing (the blocks of the old
 * second copy of the critical metadata, in particular, are free).
 */
static void
t_grow_nomem(void)
{
	struct timg ti;
	struct disk d;
	struct vibefs_dev *nv[1], *all[2];
	struct vibefs_mount *m;
	struct vibefs_grow_args ga;
	struct vibefs_grow_result res;
	unsigned long n;
	unsigned failures = 0, done = 0, taken_late = 0, leaked = 0;
	uint64_t free0, free1;
	uint32_t nd0, nr0;
	int error, nprob;

	for (n = 0; n < 64; n++) {
		timg_make(&ti, "ctlnm", 1, 200 * MIB, 0);
		disk_make(&d, "ctlnm", 0, 300 * MIB);
		nv[0] = dv(&d);
		all[0] = ti.dev[0];
		all[1] = nv[0];
		memset(&ga, 0, sizeof(ga));
		ga.ga_new = nv;
		ga.ga_nnew = 1;
		CHECK(mount_flags(ti.dev, 1, 0, &m) == 0);
		if (m == NULL) {
			disk_close(&d);
			timg_close(&ti);
			return;
		}
		populate(m, "a", 6);
		free0 = free_blocks(m);
		nd0 = m->mnt_fs->fs_ndisks;
		nr0 = m->mnt_fs->fs_nregions;
		vibefs_user_alloc_fail_after = (long)n;
		error = vibefs_mount_grow(m, &ga, &res, msg, sizeof(msg));
		vibefs_user_alloc_fail_after = -1;
		if (error == 0)
			done++;
		else {
			failures++;
			CHECK(error == ENOMEM);
			if (m->mnt_fs->fs_ndisks != nd0) {
				/* Everything is written: only the allocator. */
				taken_late++;
				CHECK(strstr(msg, "allocator") != NULL);
				CHECK(m->mnt_fs->fs_nregions > nr0);
			} else
				CHECK(m->mnt_fs->fs_nregions == nr0);
			CHECK(verify(m, "a", 6) == 0);
			/* The same command: done now. */
			error = vibefs_mount_grow(m, &ga, &res, msg,
			    sizeof(msg));
			if (error != 0)
				fprintf(stderr, "nomem %lu: again: %s (%d)\n",
				    n, msg, error);
			CHECK(error == 0);
		}
		CHECK(m->mnt_fs->fs_ndisks == nd0 + 1);
		free1 = free_blocks(m);
		CHECK(free1 > free0);	/* the new regions are in the allocator */
		populate(m, "b", 3);
		CHECK(verify(m, "a", 6) == 0 && verify(m, "b", 3) == 0);
		/*
		 * A free that finds no memory for its record leaks the blocks
		 * (the allocator says so, and the unmount leaves the file system
		 * dirty for the next check); that is not what is tested here.
		 */
		if (vibefs_unmount(m) != 0) {
			leaked++;
			disk_close(&d);
			timg_close(&ti);
			continue;
		}
		nprob = problems(all, 2);
		if (nprob != 0)
			fprintf(stderr, "nomem %lu: check:\n%s", n, probs);
		CHECK(nprob == 0);
		CHECK(verify_ro(all, 2, "a", 6) == 0);
		CHECK(verify_ro(all, 2, "b", 3) == 0);
		disk_close(&d);
		timg_close(&ti);
	}
	CHECK(done > 0);
	CHECK(failures >= 6);
	CHECK(leaked <= 2);
	printf("  grow, allocation failing at every allocation: %u tried, %u "
	    "of them with only the allocator out of memory\n", failures,
	    taken_late);
}

/* ------------------------------------------------------------------ */
/* recreate */

static void
t_recreate(void)
{
	struct timg ti;
	struct disk c[2], c2[2];
	struct vibefs_dev *cv[2], *ov[2], *both[4], *sub[1];
	struct vibefs_scan sc;
	struct vibefs_recreate_args ra;
	struct vibefs_recreate_result rr;
	struct vibefs_mount *mo, *mc;
	struct vibefs_fs_disk fd;
	struct vibefs_gpt_info gi;
	struct vibefs_sb sb;
	struct vibefs_member mem[4];
	vibefs_uuid_t old_uuid;
	uint64_t w;
	uint32_t nm;
	char p[200];
	int i, nprob, error;

	timg_make(&ti, "ctlrc", 2, 300 * MIB, 1);
	CHECK(mount_flags(ti.dev, 2, 0, &mo) == 0);
	if (mo == NULL)
		goto out;
	populate(mo, "o", 9);
	CHECK(vibefs_unmount(mo) == 0);
	ov[0] = ti.dev[0];
	ov[1] = ti.dev[1];
	for (i = 0; i < 2; i++) {
		snprintf(p, sizeof(p), "%s-rc", ti.path[i]);
		copy_image(ti.path[i], p);
		snprintf(c[i].path, sizeof(c[i].path), "%s", p);
		c[i].w = wdev_open(p, 512);
		CHECK(c[i].w != NULL);
		cv[i] = dv(&c[i]);
	}
	CHECK(vibefs_fs_probe_dev(ov[0], &fd, NULL, &nm) == 0);
	old_uuid = fd.fd_sb.sb_fs_uuid;

	/* Both are the same file system until the copy is recreated. */
	both[0] = ov[0]; both[1] = ov[1]; both[2] = cv[0]; both[3] = cv[1];
	CHECK(vibefs_scan(both, 4, &sc) == 0);
	CHECK(sc.sc_nsets == 2 && (sc.sc_sets[0].ss_flags &
	    VIBEFS_SCAN_DUPLICATE));
	vibefs_scan_free(&sc);

	/* The refusals, and a plan that writes nothing. */
	memset(&ra, 0, sizeof(ra));
	ra.ra_name = "copy";
	sub[0] = cv[0];
	CHECK(vibefs_recreate(sub, 1, &ra, &rr, msg, sizeof(msg)) == ENXIO);
	ra.ra_name = "bad name!";
	CHECK(vibefs_recreate(cv, 2, &ra, &rr, msg, sizeof(msg)) == EINVAL);
	ra.ra_name = "copy";
	ra.ra_flags = VIBEFS_RECREATE_DRYRUN;
	w = sum_writes(cv, 2);
	CHECK(vibefs_recreate(cv, 2, &ra, &rr, msg, sizeof(msg)) == 0);
	CHECK(sum_writes(cv, 2) == w);
	CHECK(!vibefs_uuid_equal(&rr.rr_fs_uuid, &old_uuid));
	CHECK(vibefs_uuid_equal(&rr.rr_old_uuid, &old_uuid));
	CHECK(rr.rr_resumed == 0 && rr.rr_ndisks == 2);

	/* The recreate. */
	ra.ra_flags = 0;
	CHECK(vibefs_recreate(cv, 2, &ra, &rr, msg, sizeof(msg)) == 0);
	CHECK(!vibefs_uuid_equal(&rr.rr_fs_uuid, &old_uuid));
	both[0] = ov[0]; both[1] = ov[1]; both[2] = cv[0]; both[3] = cv[1];
	CHECK(vibefs_scan(both, 4, &sc) == 0);
	CHECK(sc.sc_nsets == 2);
	if (sc.sc_nsets == 2) {
		const struct vibefs_scan_set *so = set_of(&sc, ov[0], both, 4);
		const struct vibefs_scan_set *scp = set_of(&sc, cv[0], both, 4);

		CHECK(so != NULL && scp != NULL && so != scp);
		if (so != NULL && scp != NULL) {
			CHECK(so->ss_flags == 0);
			CHECK(scp->ss_flags == VIBEFS_SCAN_COPY);
			CHECK(strcmp(so->ss_name, "test") == 0);
			CHECK(strcmp(scp->ss_name, "copy") == 0);
			CHECK(scp->ss_present == 2 && so->ss_present == 2);
			CHECK(vibefs_uuid_equal(&scp->ss_fs_uuid,
			    &rr.rr_fs_uuid));
		}
		CHECK(vibefs_uuid_equal(&sc.sc_disks[2].sd_origin, &old_uuid));
		CHECK(!vibefs_uuid_equal(&sc.sc_disks[2].sd_dev_uuid,
		    &sc.sc_disks[0].sd_dev_uuid));
		CHECK(!vibefs_uuid_equal(&sc.sc_disks[3].sd_dev_uuid,
		    &sc.sc_disks[1].sd_dev_uuid));
	}
	vibefs_scan_free(&sc);
	/* The GPT of the copy says so too. */
	for (i = 0; i < 2; i++) {
		CHECK(vibefs_fs_probe_dev(cv[i], &fd, mem, &nm) == 0);
		CHECK(vibefs_gpt_read(cv[i], 512, 0, &gi) == 0);
		CHECK(vibefs_uuid_equal(&gi.gi_part_guid, &fd.fd_sb.sb_dev_uuid));
		CHECK(strcmp(gi.gi_name, "vibefs:copy") == 0);
		CHECK(vibefs_gpt_read(cv[i], 512, 1, &gi) == 0);
		CHECK(vibefs_uuid_equal(&gi.gi_part_guid, &fd.fd_sb.sb_dev_uuid));
		CHECK(timg_label(cv[i], 1, &sb, mem, &nm) == VIBEFS_CHK_OK);
		CHECK(vibefs_uuid_equal(&mem[vibefs_le32_get(
		    &sb.sb_dev_index)].m_dev_uuid, &sb.sb_dev_uuid));
	}
	CHECK(problems(cv, 2) == 0);
	CHECK(problems(ov, 2) == 0);

	/* Original and copy mounted together, on this machine. */
	CHECK(mount_flags(ov, 2, 0, &mo) == 0);
	CHECK(mount_flags(cv, 2, 0, &mc) == 0);
	if (mo != NULL && mc != NULL) {
		populate(mo, "only-o", 4);
		populate(mc, "only-c", 6);
		CHECK(verify(mo, "o", 9) == 0 && verify(mc, "o", 9) == 0);
		CHECK(vibefs_unmount(mo) == 0);
		CHECK(vibefs_unmount(mc) == 0);
	}
	CHECK(problems(cv, 2) == 0 && problems(ov, 2) == 0);
	CHECK(verify_ro(ov, 2, "only-o", 4) == 0);
	CHECK(verify_ro(cv, 2, "only-c", 6) == 0);
	CHECK(verify_ro(cv, 2, "only-o", 4) == 4);	/* not in the copy */

	/* Dirty copy: refused, forced. */
	for (i = 0; i < 2; i++) {
		snprintf(p, sizeof(p), "%s-rc2", ti.path[i]);
		copy_image(ti.path[i], p);
		snprintf(c2[i].path, sizeof(c2[i].path), "%s", p);
		c2[i].w = wdev_open(p, 512);
		CHECK(c2[i].w != NULL);
		cv[i] = dv(&c2[i]);
	}
	CHECK(mount_flags(cv, 2, 0, &mc) == 0);
	if (mc != NULL)
		vibefs_mount_drop(mc);
	ra.ra_name = "dirty";
	CHECK(vibefs_recreate(cv, 2, &ra, &rr, msg, sizeof(msg)) == EBUSY);
	ra.ra_flags = VIBEFS_RECREATE_FORCE;
	CHECK(vibefs_recreate(cv, 2, &ra, &rr, msg, sizeof(msg)) == 0);
	CHECK(mount_flags(cv, 2, VIBEFS_MNT_FORCE, &mc) == 0);
	if (mc != NULL)
		CHECK(vibefs_unmount(mc) == 0);
	nprob = problems(cv, 2);
	CHECK(nprob == 0);
	error = verify_ro(cv, 2, "o", 9);
	CHECK(error == 0);
	disk_close(&c2[0]);
	disk_close(&c2[1]);
	disk_close(&c[0]);
	disk_close(&c[1]);
out:
	timg_close(&ti);
}

/*
 * A file system that is mounted and beating (as seen from another machine,
 * which no lock of this one keeps out): recreate, even with -f, and the
 * grow with -U are refused, frozen or not, and write no identity.
 */
static void
t_alive(void)
{
	struct timg ti;
	struct vibefs_mount *m = NULL;
	struct vibefs_recreate_args ra;
	struct vibefs_recreate_result rr;
	struct vibefs_grow_args ga;
	struct vibefs_grow_result gr;
	struct vibefs_fs_disk fd;
	vibefs_uuid_t before;
	uint32_t nm;
	int frozen;

	timg_make(&ti, "ctlal", 2, 300 * MIB, 1);
	CHECK(vibefs_fs_probe_dev(ti.dev[0], &fd, NULL, &nm) == 0);
	before = fd.fd_sb.sb_fs_uuid;
	CHECK(mount_flags(ti.dev, 2, 0, &m) == 0);
	if (m == NULL)
		goto out;
	memset(&ra, 0, sizeof(ra));
	ra.ra_flags = VIBEFS_RECREATE_FORCE;
	memset(&ga, 0, sizeof(ga));
	ga.ga_flags = VIBEFS_GROW_UNCLEAN;
	for (frozen = 0; frozen < 2; frozen++) {
		if (frozen)
			CHECK(vibefs_mount_ext_freeze(m, "alive", 120, msg,
			    sizeof(msg)) == 0);
		msg[0] = '\0';
		CHECK(vibefs_recreate(ti.dev, 2, &ra, &rr, msg,
		    sizeof(msg)) == EBUSY);
		CHECK(strstr(msg, "heartbeat") != NULL);
		msg[0] = '\0';
		/* Frozen, the mount refuses the freeze mark first. */
		CHECK(vibefs_grow_offline(ti.dev, 2, &ga, &gr, msg,
		    sizeof(msg)) == (frozen ? EROFS : EBUSY));
		CHECK(vibefs_fs_probe_dev(ti.dev[0], &fd, NULL, &nm) == 0);
		CHECK(vibefs_uuid_equal(&before, &fd.fd_sb.sb_fs_uuid));
	}
	CHECK(vibefs_mount_ext_thaw(m) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(problems(ti.dev, 2) == 0);
out:
	timg_close(&ti);
}

/* A snapshot copy carries a freeze mark: no read-write mount until recreate. */
static void
set_freeze(struct vibefs_sb *sb)
{
	vibefs_le64_set(&sb->sb_freeze_id, 77);
	memcpy(sb->sb_freeze_text, "nightly", 7);
}


static void
set_freeze_skew(struct vibefs_sb *sb)
{
	if (vibefs_le32_get(&sb->sb_dev_index) == 1)
		vibefs_le64_set(&sb->sb_freeze_id, 5);
}

static void
t_freeze(void)
{
	struct timg ti;
	struct vibefs_mount *m;
	struct vibefs_recreate_args ra;
	struct vibefs_recreate_result rr;
	struct vibefs_scan sc;
	int error;

	timg_make(&ti, "ctlfz", 2, 250 * MIB, 0);
	CHECK(mount_flags(ti.dev, 2, 0, &m) == 0);
	if (m == NULL)
		goto out;
	populate(m, "f", 5);
	CHECK(vibefs_unmount(m) == 0);
	timg_edit_labels(&ti, set_freeze);
	CHECK(vibefs_scan(ti.dev, 2, &sc) == 0);
	CHECK(sc.sc_nsets == 1 && (sc.sc_sets[0].ss_flags &
	    VIBEFS_SCAN_FREEZE) != 0);
	CHECK(sc.sc_sets[0].ss_freeze_id == 77);
	vibefs_scan_free(&sc);
	CHECK(mount_flags(ti.dev, 2, 0, &m) == EROFS);
	CHECK(mount_flags(ti.dev, 2, VIBEFS_MNT_RDONLY, &m) == 0);
	if (m != NULL) {
		CHECK(verify(m, "f", 5) == 0);
		CHECK(vibefs_unmount(m) == 0);
	}
	memset(&ra, 0, sizeof(ra));
	ra.ra_name = "snap";
	CHECK(vibefs_recreate(ti.dev, 2, &ra, &rr, msg, sizeof(msg)) == 0);
	CHECK(vibefs_scan(ti.dev, 2, &sc) == 0);
	CHECK(sc.sc_nsets == 1);
	if (sc.sc_nsets == 1) {
		CHECK(sc.sc_sets[0].ss_flags == VIBEFS_SCAN_COPY);
		CHECK(sc.sc_sets[0].ss_freeze_id == 0);
	}
	CHECK(sc.sc_disks[0].sd_origin_freeze_id == 77);
	vibefs_scan_free(&sc);
	error = mount_flags(ti.dev, 2, 0, &m);
	CHECK(error == 0);
	if (m != NULL) {
		CHECK(verify(m, "f", 5) == 0);
		CHECK(vibefs_unmount(m) == 0);
	}
	CHECK(problems(ti.dev, 2) == 0);

	/* Disks of different snapshots are not mounted together. */
	timg_edit_labels(&ti, set_freeze_skew);
	CHECK(mount_flags(ti.dev, 2, VIBEFS_MNT_RDONLY, &m) == EINVAL);
	CHECK(vibefs_scan(ti.dev, 2, &sc) == 0);
	CHECK(sc.sc_nsets == 1 && (sc.sc_sets[0].ss_flags &
	    VIBEFS_SCAN_MIXED) != 0);
	vibefs_scan_free(&sc);
out:
	timg_close(&ti);
}

/* ------------------------------------------------------------------ */
/* recreate: labels that do not make one recreate, and the resume */

/* What to change in a label (a field is changed if its flag is set). */
struct lset {
	int		f_fs, f_pend, f_pdev, f_dev, f_origin, f_idx, f_mem;
	vibefs_uuid_t	fs, pend, pdev, dev, origin;
	uint32_t	idx;
	const char	*name, *pname;
	uint64_t	vadd;
	vibefs_uuid_t	mem[4];
	unsigned	nmem;
};

static void
set_field_name(uint8_t *field, const char *s)
{
	memset(field, 0, VIBEFS_FS_NAME_FIELD);
	memcpy(field, s, strlen(s));
}

static int
field_is(const uint8_t *field, const char *s)
{
	return strncmp((const char *)field, s, VIBEFS_FS_NAME_FIELD) == 0;
}

static int
field_zero(const uint8_t *field)
{
	unsigned i;

	for (i = 0; i < VIBEFS_FS_NAME_FIELD; i++)
		if (field[i] != 0)
			return 0;
	return 1;
}

/* One copy (0 primary, 1 backup) of the label of a device, changed. */
static void
lab_edit(struct vibefs_dev *dev, int l, const struct lset *c)
{
	struct vibefs_fs_disk fd;
	struct vibefs_sb *sb = malloc(sizeof(*sb));
	struct vibefs_member *mem = malloc(VIBEFS_MEMBERS_MAX * sizeof(*mem));
	uint64_t pos;
	uint32_t n;
	unsigned i;
	int chk;

	CHECK(vibefs_fs_probe_dev(dev, &fd, NULL, &n) == 0);
	pos = l == 0 ? VIBEFS_LABEL_PRIMARY :
	    vibefs_label_backup_pos(fd.fd_part_blocks);
	CHECK(vibefs_label_read(dev, fd.fd_part_off, pos, sb, mem, &n,
	    &chk) == 0 && chk == VIBEFS_CHK_OK);
	if (c->f_fs)
		sb->sb_fs_uuid = c->fs;
	if (c->f_pend)
		sb->sb_pending_fs_uuid = c->pend;
	if (c->f_pdev)
		sb->sb_pending_dev_uuid = c->pdev;
	if (c->f_dev)
		sb->sb_dev_uuid = c->dev;
	if (c->f_origin)
		sb->sb_origin_fs_uuid = c->origin;
	if (c->f_idx)
		vibefs_le32_set(&sb->sb_dev_index, c->idx);
	if (c->name != NULL)
		set_field_name(sb->sb_name, c->name);
	if (c->pname != NULL)
		set_field_name(sb->sb_pending_name, c->pname);
	if (c->f_mem)
		for (i = 0; i < c->nmem && i < n; i++)
			mem[i].m_dev_uuid = c->mem[i];
	vibefs_le64_set(&sb->sb_hdr.h_version,
	    vibefs_le64_get(&sb->sb_hdr.h_version) + c->vadd);
	CHECK(vibefs_label_write(dev, fd.fd_part_off, pos, sb, mem, n) == 0);
	free(mem);
	free(sb);
}

static void
lab_edit_both(struct vibefs_dev *dev, const struct lset *c)
{
	lab_edit(dev, 0, c);
	lab_edit(dev, 1, c);
}

/* Copies of the images of t, opened (n of them). */
static void
copies_of(const struct timg *t, struct disk *c, struct vibefs_dev **cv,
    const char *tag)
{
	char p[200];
	int i;

	for (i = 0; i < t->n; i++) {
		snprintf(p, sizeof(p), "%s-%s", t->path[i], tag);
		copy_image(t->path[i], p);
		snprintf(c[i].path, sizeof(c[i].path), "%s", p);
		c[i].w = wdev_open(p, 512);
		CHECK(c[i].w != NULL);
		cv[i] = dv(&c[i]);
	}
}

static void
copies_close(struct disk *c, int n)
{
	int i;

	for (i = 0; i < n; i++)
		disk_close(&c[i]);
}

/* A recreate that is refused with msg containing what, and writes nothing. */
static void
recreate_refused(struct vibefs_dev *const *cv, unsigned n, int want,
    const char *what)
{
	struct vibefs_recreate_args ra;
	struct vibefs_recreate_result rr;
	uint64_t w = sum_writes(cv, n);
	int error;

	memset(&ra, 0, sizeof(ra));
	ra.ra_name = "copy";
	msg[0] = '\0';
	error = vibefs_recreate(cv, n, &ra, &rr, msg, sizeof(msg));
	if (error != want || strstr(msg, what) == NULL)
		fprintf(stderr, "recreate: wanted %d with \"%s\", got %d: "
		    "%s\n", want, what, error, msg);
	CHECK(error == want);
	CHECK(strstr(msg, what) != NULL);
	CHECK(sum_writes(cv, n) == w);
}

static void
drop_log_feature(struct vibefs_sb *sb)
{
	vibefs_le64_set(&sb->sb_incompat,
	    vibefs_le64_get(&sb->sb_incompat) & ~VIBEFS_INCOMPAT_LOG);
}

/*
 * With no journal, or a damaged one, nothing is written: no label is left
 * pending, not even by the plan.
 */
static void
t_recreate_nojournal(void)
{
	struct timg ti;
	struct vibefs_recreate_args ra;
	struct vibefs_recreate_result rr;
	struct vibefs_journal *j;
	struct vibefs_fs *fs;
	uint8_t blk[VIBEFS_META_SIZE];
	vibefs_baddr_t base;
	uint64_t w;
	int damaged, want;

	for (damaged = 0; damaged < 2; damaged++) {
		timg_make(&ti, "ctlrj", 2, 300 * MIB, 0);
		if (!damaged) {
			timg_edit_labels(&ti, drop_log_feature);
			want = ENOTSUP;
		} else {
			CHECK(vibefs_fs_open(ti.dev, 2, &fs, msg,
			    sizeof(msg)) == 0);
			CHECK(vibefs_journal_open(fs, &j) == 0);
			base = vibefs_journal_base(j);
			vibefs_journal_close(j);
			CHECK(vibefs_fs_read(fs, base, blk) == 0);
			blk[100] ^= 0x5a;
			CHECK(vibefs_fs_write(fs, base, blk) == 0);
			vibefs_fs_close(fs);
			want = EBADMSG;
		}
		recreate_refused(ti.dev, 2, want, "journal");
		memset(&ra, 0, sizeof(ra));
		ra.ra_flags = VIBEFS_RECREATE_DRYRUN;
		w = sum_writes(ti.dev, 2);
		CHECK(vibefs_recreate(ti.dev, 2, &ra, &rr, msg,
		    sizeof(msg)) == want);
		CHECK(sum_writes(ti.dev, 2) == w);
		timg_close(&ti);
	}
}

/*
 * Two disks have the result already, one still has the mark: the newest
 * label of the result gives the rest (its name, the identity it came from),
 * whatever the order in which the disks are given.
 */
static void
rc3_case(const struct timg *t3, int swap)
{
	struct disk c[3];
	struct vibefs_dev *cv[3], *dd[3], *tmp;
	struct vibefs_fs_disk fd;
	struct vibefs_recreate_args ra;
	struct vibefs_recreate_result rr;
	struct vibefs_sb sb;
	struct vibefs_member mem[4];
	struct lset s;
	vibefs_uuid_t a, t1, nd[3];
	uint32_t nm;
	unsigned i;

	CHECK(vibefs_fs_probe_dev(t3->dev[0], &fd, NULL, &nm) == 0);
	a = fd.fd_sb.sb_fs_uuid;
	vibefs_uuid_generate(&t1);
	for (i = 0; i < 3; i++)
		vibefs_uuid_generate(&nd[i]);
	copies_of(t3, c, cv, swap ? "r32" : "r31");
	for (i = 0; i < 3; i++)
		dd[i] = cv[i];
	memset(&s, 0, sizeof(s));
	s.f_fs = s.f_pend = s.f_pdev = s.f_dev = s.f_origin = 1;
	s.f_mem = 1;
	s.nmem = 3;
	memcpy(s.mem, nd, sizeof(nd));
	s.fs = t1;
	s.origin = a;
	s.dev = nd[0];
	s.name = "nameA";
	s.vadd = 5;
	lab_edit_both(dd[0], &s);
	s.dev = nd[1];
	s.name = "nameB";
	s.vadd = 9;
	lab_edit_both(dd[1], &s);
	memset(&s, 0, sizeof(s));
	s.f_pend = s.f_pdev = s.f_mem = 1;
	s.pend = t1;
	s.pdev = nd[2];
	s.pname = "nameB";
	s.nmem = 3;
	memcpy(s.mem, nd, sizeof(nd));
	s.vadd = 1;
	lab_edit_both(dd[2], &s);
	if (swap) {
		tmp = cv[0];
		cv[0] = cv[2];
		cv[2] = tmp;
	}
	memset(&ra, 0, sizeof(ra));
	ra.ra_name = "ignored";
	msg[0] = '\0';
	CHECK(vibefs_recreate(cv, 3, &ra, &rr, msg, sizeof(msg)) == 0);
	if (msg[0] != '\0')
		fprintf(stderr, "recreate (3 disks): %s\n", msg);
	CHECK(rr.rr_resumed == 1);
	CHECK(vibefs_uuid_equal(&rr.rr_fs_uuid, &t1));
	CHECK(vibefs_uuid_equal(&rr.rr_old_uuid, &a));
	for (i = 0; i < 3; i++) {
		int l;

		for (l = 0; l < 2; l++) {
			CHECK(timg_label(dd[i], l, &sb, mem, &nm) ==
			    VIBEFS_CHK_OK);
			CHECK(vibefs_uuid_equal(&sb.sb_fs_uuid, &t1));
			CHECK(vibefs_uuid_is_nil(&sb.sb_pending_fs_uuid));
			CHECK(vibefs_uuid_is_nil(&sb.sb_pending_dev_uuid));
			CHECK(field_zero(sb.sb_pending_name));
			CHECK(vibefs_uuid_equal(&sb.sb_dev_uuid, &nd[i]));
			CHECK(vibefs_uuid_equal(&sb.sb_origin_fs_uuid, &a));
			CHECK(field_is(sb.sb_name, i == 0 ? "nameA" :
			    "nameB"));
		}
	}
	copies_close(c, 3);
}

static void
t_recreate_labels(void)
{
	struct timg ti, t3;
	struct disk c[2];
	struct vibefs_dev *cv[2];
	struct vibefs_fs_disk fd;
	struct lset s;
	vibefs_uuid_t x, t1, t2;
	uint32_t nm;

	timg_make(&ti, "ctlrl", 2, 250 * MIB, 0);
	CHECK(vibefs_fs_probe_dev(ti.dev[0], &fd, NULL, &nm) == 0);
	vibefs_uuid_generate(&x);
	vibefs_uuid_generate(&t1);
	vibefs_uuid_generate(&t2);

	/* Three file systems in the labels of two disks. */
	copies_of(&ti, c, cv, "rl1");
	memset(&s, 0, sizeof(s));
	s.f_fs = 1;
	s.fs = x;
	lab_edit(cv[0], 1, &s);
	vibefs_uuid_generate(&s.fs);
	lab_edit(cv[1], 0, &s);
	recreate_refused(cv, 2, EINVAL, "not one file system");
	copies_close(c, 2);

	/* Two of them, and no recreate under way. */
	copies_of(&ti, c, cv, "rl2");
	lab_edit_both(cv[1], &s);
	recreate_refused(cv, 2, EINVAL, "not one file system");
	copies_close(c, 2);

	/* Two recreates under way, to different results. */
	copies_of(&ti, c, cv, "rl3");
	memset(&s, 0, sizeof(s));
	s.f_pend = 1;
	s.pend = t1;
	lab_edit_both(cv[0], &s);
	s.pend = t2;
	lab_edit_both(cv[1], &s);
	recreate_refused(cv, 2, EINVAL, "another recreate");
	copies_close(c, 2);

	/* One under way, and a disk of another file system. */
	copies_of(&ti, c, cv, "rl4");
	memset(&s, 0, sizeof(s));
	s.f_pend = 1;
	s.pend = t1;
	lab_edit_both(cv[0], &s);
	s.f_fs = 1;
	s.fs = x;
	lab_edit_both(cv[1], &s);
	recreate_refused(cv, 2, EINVAL, "do not make one recreate");
	copies_close(c, 2);

	/* A label with the result that still says "pending". */
	copies_of(&ti, c, cv, "rl5");
	memset(&s, 0, sizeof(s));
	s.f_pend = 1;
	s.pend = t1;
	s.f_fs = 1;
	s.fs = t1;
	lab_edit_both(cv[0], &s);
	s.f_fs = 0;
	lab_edit_both(cv[1], &s);
	recreate_refused(cv, 2, EINVAL, "do not make one recreate");
	copies_close(c, 2);

	/* The result on one disk, the old identity and no mark on the other. */
	copies_of(&ti, c, cv, "rl6");
	memset(&s, 0, sizeof(s));
	s.f_fs = 1;
	s.fs = t1;
	s.vadd = 5;
	lab_edit(cv[0], 0, &s);
	memset(&s, 0, sizeof(s));
	s.f_pend = 1;
	s.pend = t1;
	lab_edit(cv[0], 1, &s);
	recreate_refused(cv, 2, EINVAL, "do not make one recreate");
	copies_close(c, 2);

	/* The same disk twice. */
	copies_of(&ti, c, cv, "rl7");
	cv[1] = cv[0];
	recreate_refused(cv, 2, EINVAL, "same disk");
	copies_close(c, 2);

	/* Two disks that say they are the same disk of the file system. */
	copies_of(&ti, c, cv, "rl8");
	memset(&s, 0, sizeof(s));
	s.f_idx = 1;
	s.idx = 0;
	lab_edit_both(cv[1], &s);
	recreate_refused(cv, 2, EINVAL, "are both disk");
	copies_close(c, 2);
	timg_close(&ti);

	timg_make(&t3, "ctlr3", 3, 250 * MIB, 0);
	rc3_case(&t3, 0);
	rc3_case(&t3, 1);
	timg_close(&t3);
}

/*
 * What a resume of a recreate finds on the disks that a stop left: whether
 * a mark is on any copy of a label, whether a disk has the result already
 * (by its newest label), how many have the mark, the newest generation.
 */
struct ran {
	int		resumed;
	int		any_final;
	unsigned	npend;
	uint64_t	maxgen;
};

static void
rc_analyze(struct vibefs_dev *const *cv, unsigned n,
    const vibefs_uuid_t *old_uuid, struct ran *an)
{
	struct vibefs_fs_disk fd;
	struct vibefs_sb sb;
	uint32_t nm;
	unsigned i;
	int l;

	memset(an, 0, sizeof(*an));
	for (i = 0; i < n; i++) {
		CHECK(vibefs_fs_probe_dev(cv[i], &fd, NULL, &nm) == 0);
		if (!vibefs_uuid_equal(&fd.fd_sb.sb_fs_uuid, old_uuid))
			an->any_final = 1;
		else if (!vibefs_uuid_is_nil(&fd.fd_sb.sb_pending_fs_uuid))
			an->npend++;
		for (l = 0; l < 2; l++) {
			if (timg_label(cv[i], l, &sb, NULL, &nm) !=
			    VIBEFS_CHK_OK)
				continue;
			if (vibefs_le64_get(&sb.sb_hdr.h_version) > an->maxgen)
				an->maxgen = vibefs_le64_get(
				    &sb.sb_hdr.h_version);
			if (!vibefs_uuid_is_nil(&sb.sb_pending_fs_uuid))
				an->resumed = 1;
		}
	}
}

/* The second copy of the GPT of from, written over that of to. */
static void
gpt_backup_copy(struct vibefs_dev *to, struct vibefs_dev *from)
{
	struct vibefs_gpt_layout gl;
	uint8_t *buf = malloc(VIBEFS_GPT_ENTRIES_BYTES);
	uint64_t last, eoff, hoff;

	CHECK(vibefs_gpt_layout(from->dv_size, from->dv_sector, &gl) == 0);
	last = gl.gl_sectors - 1;
	eoff = (last - gl.gl_entry_sectors) * gl.gl_sector;
	hoff = last * gl.gl_sector;
	CHECK(vibefs_dev_read(from, eoff, buf, VIBEFS_GPT_ENTRIES_BYTES) == 0);
	CHECK(vibefs_dev_write(to, eoff, buf, VIBEFS_GPT_ENTRIES_BYTES) == 0);
	CHECK(vibefs_dev_read(from, hoff, buf, gl.gl_sector) == 0);
	CHECK(vibefs_dev_write(to, hoff, buf, gl.gl_sector) == 0);
	free(buf);
}

/*
 * The labels and the GPT of a disk that was recreated: the result on every
 * copy of the label, no mark left, the identity it came from, the name; the
 * partition GUID and the name in both copies of the GPT.
 */
static void
rc_final(struct vibefs_dev *const *cv, unsigned n,
    const vibefs_uuid_t *target, const vibefs_uuid_t *old_uuid,
    const char *name)
{
	struct vibefs_sb sb;
	struct vibefs_gpt_info gi;
	char full[64];
	uint32_t nm;
	unsigned i;
	int l;

	snprintf(full, sizeof(full), "vibefs:%s", name);
	for (i = 0; i < n; i++) {
		for (l = 0; l < 2; l++) {
			CHECK(timg_label(cv[i], l, &sb, NULL, &nm) ==
			    VIBEFS_CHK_OK);
			CHECK(vibefs_uuid_equal(&sb.sb_fs_uuid, target));
			CHECK(vibefs_uuid_is_nil(&sb.sb_pending_fs_uuid));
			CHECK(vibefs_uuid_is_nil(&sb.sb_pending_dev_uuid));
			CHECK(field_zero(sb.sb_pending_name));
			CHECK(vibefs_uuid_equal(&sb.sb_origin_fs_uuid,
			    old_uuid));
			CHECK(field_is(sb.sb_name, name));
		}
		CHECK(timg_label(cv[i], 0, &sb, NULL, &nm) == VIBEFS_CHK_OK);
		for (l = 0; l < 2; l++) {
			CHECK(vibefs_gpt_read(cv[i], 512, l, &gi) == 0);
			CHECK(vibefs_uuid_equal(&gi.gi_part_guid,
			    &sb.sb_dev_uuid));
			CHECK(strcmp(gi.gi_name, full) == 0);
		}
	}
}

/*
 * A stop at every write of a recreate, and the resume. Variants: 0 the same
 * command again; 1 another name the second time (the one of the first
 * stands once it is on the disks), and the backup of the GPT of a disk put
 * back as it was (the primary says the result, the backup the old identity);
 * 2 a copy that was not unmounted (forced the first time; the resume needs
 * no force, the marks are its own).
 */
static void
t_recreate_crash(int variant)
{
	struct timg ti;
	struct disk c[2];
	struct vibefs_dev *cv[2], *ov[2], *both[4];
	struct vibefs_mount *m;
	struct vibefs_recreate_args ra;
	struct vibefs_recreate_result rr;
	struct vibefs_scan sc;
	struct vibefs_fs_disk fd;
	struct vibefs_sb sb;
	struct vibefs_gpt_info gi;
	struct ran an;
	vibefs_uuid_t old_uuid;
	unsigned long n;
	unsigned crashes = 0, done = 0, refused = 0, resumed = 0, poisoned = 0;
	uint32_t nm;
	char p[200];
	const char *expect;
	int i, l, error, nprob, f0;

	for (n = 0; n < CRASH_MAX && !done; n++) {
		f0 = vt_failures;
		ti_budget = -1;
		timg_make(&ti, "ctlrk", 2, 250 * MIB, 0);
		CHECK(mount_flags(ti.dev, 2, 0, &m) == 0);
		if (m == NULL) {
			timg_close(&ti);
			return;
		}
		populate(m, "o", 7);
		CHECK(vibefs_unmount(m) == 0);
		for (i = 0; i < 2; i++) {
			snprintf(p, sizeof(p), "%s-rk", ti.path[i]);
			copy_image(ti.path[i], p);
			snprintf(c[i].path, sizeof(c[i].path), "%s", p);
			c[i].w = wdev_open(p, 512);
			CHECK(c[i].w != NULL);
			cv[i] = dv(&c[i]);
			ov[i] = ti.dev[i];
		}
		CHECK(vibefs_fs_probe_dev(ov[0], &fd, NULL, &nm) == 0);
		old_uuid = fd.fd_sb.sb_fs_uuid;
		if (variant == 2) {
			CHECK(mount_flags(cv, 2, 0, &m) == 0);
			if (m != NULL)
				vibefs_mount_drop(m);
		}
		memset(&ra, 0, sizeof(ra));
		ra.ra_name = "copy";
		ra.ra_flags = variant == 2 ? VIBEFS_RECREATE_FORCE : 0;
		ti_budget = (long)n;
		error = vibefs_recreate(cv, 2, &ra, &rr, msg, sizeof(msg));
		ti_budget = -1;
		expect = "copy";
		if (error == 0) {
			done = 1;
			CHECK(rr.rr_resumed == 0);
		} else {
			crashes++;
			/* What the labels say now: a mount of the half-done
			 * copy is refused when the identity is in two minds. */
			CHECK(vibefs_scan(cv, 2, &sc) == 0);
			if (sc.sc_nsets >= 1 && (sc.sc_sets[0].ss_flags &
			    VIBEFS_SCAN_PENDING)) {
				refused++;
				CHECK(mount_flags(cv, 2, 0, &m) == EBUSY);
				CHECK(mount_flags(cv, 2, VIBEFS_MNT_RDONLY,
				    &m) == EBUSY);
			}
			vibefs_scan_free(&sc);
			rc_analyze(cv, 2, &old_uuid, &an);
			if (an.any_final && !an.resumed) {
				/*
				 * Only the last flush failed: every label has the
				 * result and no mark, the same command again would
				 * be a recreate of the copy.
				 */
				CHECK(vibefs_fs_probe_dev(cv[0], &fd, NULL, &nm) ==
				    0);
				rr.rr_fs_uuid = fd.fd_sb.sb_fs_uuid;
				rr.rr_old_uuid = old_uuid;
				goto verify;
			}
			/* A GPT with the result in the primary only. */
			if (variant == 1 && (n & 1) && !an.any_final) {
				for (i = 0; i < 2; i++) {
					/* (a primary torn by the stop cannot be read) */
					if (vibefs_gpt_read(cv[i], 512, 0, &gi) == 0 &&
					    strcmp(gi.gi_name, "vibefs:copy") == 0) {
						gpt_backup_copy(cv[i], ov[i]);
						poisoned++;
					}
				}
			}
			ra.ra_name = variant == 1 ? "other" : "copy";
			ra.ra_flags = 0;
			error = vibefs_recreate(cv, 2, &ra, &rr, msg,
			    sizeof(msg));
			if (variant == 2 && !an.resumed) {
				/* Nothing of it on the disks: a new one. */
				CHECK(error == EBUSY);
				ra.ra_flags = VIBEFS_RECREATE_FORCE;
				error = vibefs_recreate(cv, 2, &ra, &rr, msg,
				    sizeof(msg));
			}
			if (error != 0)
				fprintf(stderr, "recreate crash %lu: again: %s "
				    "(%d)\n", n, msg, error);
			CHECK(error == 0);
			CHECK(rr.rr_resumed == (unsigned)an.resumed);
			if (an.resumed)
				resumed++;
			/* The name that is on the disks stands. */
			if (!an.any_final && an.npend == 0)
				expect = variant == 1 ? "other" : "copy";
			/* One more generation, not two, if all had the mark. */
			if (!an.any_final) {
				for (i = 0; i < 2; i++)
					for (l = 0; l < 2; l++) {
						CHECK(timg_label(cv[i], l, &sb,
						    NULL, &nm) ==
						    VIBEFS_CHK_OK);
						CHECK(vibefs_le64_get(&sb.sb_hdr.
						    h_version) == an.maxgen +
						    (an.npend == 2 ? 1 : 2));
					}
			}
		}
verify:
		CHECK(vibefs_uuid_equal(&rr.rr_old_uuid, &old_uuid));
		rc_final(cv, 2, &rr.rr_fs_uuid, &old_uuid, expect);
		if (variant == 2) {
			/* Still not unmounted cleanly, as it was. */
			CHECK(mount_flags(cv, 2, VIBEFS_MNT_FORCE, &m) == 0);
			if (m != NULL)
				CHECK(vibefs_unmount(m) == 0);
		}
		both[0] = ov[0]; both[1] = ov[1]; both[2] = cv[0];
		both[3] = cv[1];
		CHECK(vibefs_scan(both, 4, &sc) == 0);
		CHECK(sc.sc_nsets == 2);
		if (sc.sc_nsets == 2)
			CHECK(sc.sc_sets[0].ss_flags == 0 &&
			    sc.sc_sets[1].ss_flags == VIBEFS_SCAN_COPY &&
			    sc.sc_sets[0].ss_present == 2 &&
			    sc.sc_sets[1].ss_present == 2);
		vibefs_scan_free(&sc);
		nprob = problems(cv, 2);
		if (nprob != 0)
			fprintf(stderr, "recreate crash %lu: check:\n%s", n,
			    probs);
		CHECK(nprob == 0);
		CHECK(problems(ov, 2) == 0);
		CHECK(verify_ro(cv, 2, "o", 7) == 0);
		CHECK(verify_ro(ov, 2, "o", 7) == 0);
		if (vt_failures != f0)
			fprintf(stderr, "recreate crash variant %d, stop %lu "
			    "failed\n", variant, n);
		disk_close(&c[0]);
		disk_close(&c[1]);
		timg_close(&ti);
	}
	CHECK(done);
	CHECK(crashes > 10);
	CHECK(refused > 0);
	CHECK(resumed > 5);
	if (variant == 1)
		CHECK(poisoned > 0);
	printf("  recreate, stop at every write (variant %d): %u stops tried, "
	    "%u of them with the identity in two minds, %u resumed\n", variant,
	    crashes, refused, resumed);
}

/*
 * A copy whose disks have no partition table (the file system on the whole
 * device): there is nothing to change in a GPT, the rest is as always.
 */
static void
shift_image(const char *from, const char *to, uint64_t off, uint64_t len)
{
	static uint8_t buf[MIB];
	int in = open(from, O_RDONLY);
	int out = open(to, O_RDWR | O_CREAT | O_TRUNC, 0600);
	uint64_t done = 0, i;
	size_t n;
	int allzero;

	CHECK(in >= 0 && out >= 0);
	if (in < 0 || out < 0)
		return;
	CHECK(ftruncate(out, (off_t)len) == 0);
	while (done < len) {
		n = len - done < sizeof(buf) ? (size_t)(len - done) :
		    sizeof(buf);
		CHECK(pread(in, buf, n, (off_t)(off + done)) == (ssize_t)n);
		allzero = 1;
		for (i = 0; i < n && allzero; i++)
			allzero = buf[i] == 0;
		if (!allzero)
			CHECK(pwrite(out, buf, n, (off_t)done) == (ssize_t)n);
		done += n;
	}
	close(in);
	close(out);
}

static void
t_recreate_nogpt(void)
{
	struct timg ti;
	struct disk c[2];
	struct vibefs_dev *cv[2];
	struct vibefs_fs_disk fd;
	struct vibefs_recreate_args ra;
	struct vibefs_recreate_result rr;
	struct vibefs_gpt_info gi;
	struct vibefs_mount *m;
	vibefs_uuid_t old_uuid;
	uint32_t nm;
	char p[200];
	int i;

	memset(&old_uuid, 0, sizeof(old_uuid));
	timg_make(&ti, "ctlng", 2, 250 * MIB, 0);
	CHECK(mount_flags(ti.dev, 2, 0, &m) == 0);
	if (m == NULL)
		goto out;
	populate(m, "o", 5);
	CHECK(vibefs_unmount(m) == 0);
	for (i = 0; i < 2; i++) {
		CHECK(vibefs_fs_probe_dev(ti.dev[i], &fd, NULL, &nm) == 0);
		if (i == 0)
			old_uuid = fd.fd_sb.sb_fs_uuid;
		snprintf(p, sizeof(p), "%s-ng", ti.path[i]);
		shift_image(ti.path[i], p, fd.fd_part_off,
		    fd.fd_part_blocks * VIBEFS_META_SIZE);
		snprintf(c[i].path, sizeof(c[i].path), "%s", p);
		c[i].w = wdev_open(p, 512);
		CHECK(c[i].w != NULL);
		cv[i] = dv(&c[i]);
	}
	for (i = 0; i < 2; i++) {
		CHECK(vibefs_fs_probe_dev(cv[i], &fd, NULL, &nm) == 0);
		CHECK(!fd.fd_gpt);
	}
	memset(&ra, 0, sizeof(ra));
	ra.ra_name = "plain";
	CHECK(vibefs_recreate(cv, 2, &ra, &rr, msg, sizeof(msg)) == 0);
	CHECK(!vibefs_uuid_equal(&rr.rr_fs_uuid, &old_uuid));
	for (i = 0; i < 2; i++) {
		CHECK(vibefs_fs_probe_dev(cv[i], &fd, NULL, &nm) == 0);
		CHECK(!fd.fd_gpt);
		CHECK(vibefs_uuid_equal(&fd.fd_sb.sb_fs_uuid, &rr.rr_fs_uuid));
		CHECK(field_is(fd.fd_sb.sb_name, "plain"));
		CHECK(vibefs_gpt_read(cv[i], 512, 0, &gi) != 0);
	}
	copies_close(c, 2);
out:
	timg_close(&ti);
}

/* ------------------------------------------------------------------ */
/* the order of the flushes */

/* Is there a flush of the device between its events a and b? */
static int
flush_between(const struct wdev *w, unsigned a, unsigned b)
{
	unsigned k;

	for (k = a + 1; k < b; k++)
		if (w->w_ev[k].we_flush)
			return 1;
	return 0;
}

static int
in_range(uint64_t off, uint64_t lo, uint64_t len)
{
	return off >= lo && off < lo + len;
}

/*
 * What the specification says is done before what: a label's backup is
 * written after a flush that follows the primary (recreate), and the new
 * regions are on the new disk (flushed) before its label, which is what
 * lists the disk (grow). A stop model that keeps every write cannot tell:
 * the order of the writes and of the flushes is read from the trace.
 */
static void
t_flush_order(void)
{
	struct timg ti;
	struct disk c[1], d;
	struct vibefs_dev *cv[1], *nv[1];
	struct vibefs_recreate_args ra;
	struct vibefs_recreate_result rr;
	struct vibefs_grow_args ga;
	struct vibefs_grow_result res;
	struct vibefs_fs_disk fd;
	struct vibefs_mount *m;
	struct wdev *w;
	uint64_t off[2], pstart, plen;
	uint32_t nm;
	unsigned i, e, f, pairs = 0, last, first_label;
	int found;

	/* recreate */
	timg_make(&ti, "ctlfo", 1, 250 * MIB, 0);
	copies_of(&ti, c, cv, "fo");
	memset(&ra, 0, sizeof(ra));
	ra.ra_name = "copy";
	wdev_trace(c[0].w, 1);
	CHECK(vibefs_recreate(cv, 1, &ra, &rr, msg, sizeof(msg)) == 0);
	wdev_trace(c[0].w, 0);
	w = c[0].w;
	CHECK(w->w_nev < WDEV_EVENTS_MAX);
	label_offs(cv[0], off);
	for (e = 0; e < w->w_nev; e++) {
		if (w->w_ev[e].we_flush ||
		    !in_range(w->w_ev[e].we_off, off[0], VIBEFS_LABEL_SIZE))
			continue;
		for (f = e + 1; f < w->w_nev; f++)
			if (!w->w_ev[f].we_flush && in_range(w->w_ev[f].we_off,
			    off[1], VIBEFS_LABEL_SIZE))
				break;
		if (f == w->w_nev)
			continue;
		pairs++;
		CHECK(flush_between(w, e, f));
	}
	CHECK(pairs >= 2);	/* the mark, and the result */
	disk_close(&c[0]);
	timg_close(&ti);

	/* grow: the new regions, flushed, before the label of the new disk */
	timg_make(&ti, "ctlfo", 1, 200 * MIB, 0);
	disk_make(&d, "ctlfo", 0, 300 * MIB);
	nv[0] = dv(&d);
	memset(&ga, 0, sizeof(ga));
	ga.ga_new = nv;
	ga.ga_nnew = 1;
	CHECK(mount_flags(ti.dev, 1, 0, &m) == 0);
	if (m != NULL) {
		wdev_trace(d.w, 1);
		CHECK(vibefs_mount_grow(m, &ga, &res, msg, sizeof(msg)) == 0);
		wdev_trace(d.w, 0);
		CHECK(vibefs_unmount(m) == 0);
		w = d.w;
		CHECK(w->w_nev < WDEV_EVENTS_MAX);
		CHECK(vibefs_fs_probe_dev(nv[0], &fd, NULL, &nm) == 0);
		pstart = fd.fd_part_off;
		plen = fd.fd_part_blocks * VIBEFS_META_SIZE;
		label_offs(nv[0], off);
		/* the first write of the label, the last write before it */
		first_label = w->w_nev;
		last = w->w_nev;
		found = 0;
		for (i = 0; i < w->w_nev; i++) {
			if (w->w_ev[i].we_flush)
				continue;
			if (in_range(w->w_ev[i].we_off, off[0],
			    VIBEFS_LABEL_SIZE)) {
				first_label = i;
				break;
			}
			if (in_range(w->w_ev[i].we_off, pstart, plen)) {
				last = i;
				found = 1;
			}
		}
		CHECK(found && first_label < w->w_nev && last < first_label);
		if (found && first_label < w->w_nev)
			CHECK(flush_between(w, last, first_label));
	}
	disk_close(&d);
	timg_close(&ti);
}

/*
 * A partition or an LVM volume (dv_part): no GPT, the file system from the
 * first byte, and the labels say how far it goes.
 */
static void
volume_mkfs(struct disk *d, const char *tag, int idx, uint64_t size)
{
	struct vibefs_mkfs_params p;
	struct vibefs_mkfs_result res;
	struct vibefs_dev *dev;

	disk_make(d, tag, idx, size);
	dv(d)->dv_part = 1;
	dev = dv(d);
	vibefs_mkfs_defaults(&p);
	p.mp_name = "test";
	CHECK(vibefs_mkfs(&p, &dev, 1, &res, msg, sizeof(msg)) == 0);
}

static void
volume_is(struct vibefs_dev *dev, uint64_t bytes)
{
	struct vibefs_fs_disk *fd = malloc(sizeof(*fd));
	struct vibefs_gpt_info gi;
	uint32_t nm;

	CHECK(vibefs_gpt_read(dev, 512, 0, &gi) != 0);
	CHECK(vibefs_gpt_read(dev, 512, 1, &gi) != 0);
	CHECK(vibefs_fs_probe_dev(dev, fd, NULL, &nm) == 0);
	CHECK(!fd->fd_gpt && fd->fd_part_off == 0);
	CHECK(fd->fd_part_blocks == bytes / VIBEFS_META_SIZE);
	free(fd);
}

static void
t_volume(void)
{
	struct disk d, d2, other;
	struct vibefs_dev *devs[2], *nv[1];
	struct vibefs_mount *m;
	struct vibefs_grow_args ga;
	struct vibefs_grow_result res;
	uint64_t f0, f1;
	uint8_t sec[4096];
	int found;

	printf("  volume: no GPT, grown and joined by another\n");
	volume_mkfs(&d, "volume", 0, 250 * MIB);
	devs[0] = dv(&d);
	volume_is(devs[0], 250 * MIB);
	CHECK(problems(devs, 1) == 0);
	CHECK(vibefs_mkfs_probe(devs[0], &found) == 0 &&
	    found == VIBEFS_PROBE_LABEL);
	CHECK(mount_flags(devs, 1, 0, &m) == 0);
	if (m == NULL)
		return;
	populate(m, "a", 7);
	f0 = free_blocks(m);

	/* The volume is extended (lvextend) under the mounted file system. */
	CHECK(truncate(d.path, (off_t)(600 * MIB)) == 0);
	memset(&ga, 0, sizeof(ga));
	CHECK(vibefs_mount_grow(m, &ga, &res, msg, sizeof(msg)) == 0);
	f1 = free_blocks(m);
	CHECK(res.gr_blocks_added != 0 && f1 > f0 + 300 * MIB /
	    VIBEFS_META_SIZE);

	/* And a second volume joins. */
	disk_make(&d2, "volume", 1, 250 * MIB);
	dv(&d2)->dv_part = 1;
	nv[0] = dv(&d2);
	ga.ga_new = nv;
	ga.ga_nnew = 1;
	CHECK(vibefs_mount_grow(m, &ga, &res, msg, sizeof(msg)) == 0);
	CHECK(res.gr_disks_added == 1);
	populate(m, "b", 7);
	CHECK(vibefs_unmount(m) == 0);
	devs[1] = dv(&d2);
	volume_is(devs[0], 600 * MIB);
	volume_is(devs[1], 250 * MIB);
	CHECK(problems(devs, 2) == 0);
	CHECK(verify_ro(devs, 2, "a", 7) == 0);
	CHECK(verify_ro(devs, 2, "b", 7) == 0);

	/* A volume with another file system on it is not taken. */
	disk_make(&other, "volume", 2, 250 * MIB);
	dv(&other)->dv_part = 1;
	memset(sec, 0, sizeof(sec));
	sec[1080] = 0x53;
	sec[1081] = 0xef;
	CHECK(vibefs_dev_write(dv(&other), 0, sec, sizeof(sec)) == 0);
	CHECK(vibefs_mkfs_probe(dv(&other), &found) == 0 &&
	    found == VIBEFS_PROBE_OTHER);
	CHECK(mount_flags(devs, 2, 0, &m) == 0);
	if (m != NULL) {
		nv[0] = dv(&other);
		CHECK(vibefs_mount_grow(m, &ga, &res, msg, sizeof(msg)) ==
		    EEXIST);
		CHECK(vibefs_unmount(m) == 0);
	}
	disk_close(&other);
	disk_close(&d2);
	disk_close(&d);
}

/*
 * A stop at every write of the growing of a volume, alone or with another
 * one joining in the same grow: the file system mounts, whatever the order
 * of the disks, and the same command again ends the work.
 */
static void
t_volume_crash(int join)
{
	struct disk d, d2;
	struct vibefs_dev *devs[2], *rev[2], *nv[1];
	struct vibefs_mount *m;
	struct vibefs_grow_args ga;
	struct vibefs_grow_result res;
	uint64_t want = 0, got;
	unsigned long n;
	unsigned nd;
	int done = 0, f0, error;

	printf("  volume: a stop at every write of a grow%s\n",
	    join ? " with a new volume" : "");
	for (n = 0; n < CRASH_MAX && !done; n++) {
		f0 = vt_failures;
		ti_budget = -1;
		volume_mkfs(&d, "volcrash", 0, 250 * MIB);
		devs[0] = dv(&d);
		disk_make(&d2, "volcrash", 1, 250 * MIB);
		dv(&d2)->dv_part = 1;
		devs[1] = nv[0] = dv(&d2);
		CHECK(mount_flags(devs, 1, 0, &m) == 0);
		if (m == NULL)
			return;
		populate(m, "a", 3);
		CHECK(vibefs_mount_sync(m) == 0);
		CHECK(truncate(d.path, (off_t)(600 * MIB)) == 0);
		memset(&ga, 0, sizeof(ga));
		if (join) {
			ga.ga_new = nv;
			ga.ga_nnew = 1;
		}
		ti_budget = (long)n;
		if (vibefs_mount_grow(m, &ga, &res, msg, sizeof(msg)) == 0 &&
		    ti_budget != 0)
			done = 1;
		ti_budget = 0;
		vibefs_mount_drop(m);
		ti_budget = -1;

		/* The new disk is a member when the labels say so. */
		rev[0] = dv(&d2);
		rev[1] = dv(&d);
		nd = 1;
		error = mount_flags(devs, 1, VIBEFS_MNT_FORCE, &m);
		if (error != 0 && join) {
			nd = 2;
			error = mount_flags(devs, 2, VIBEFS_MNT_FORCE, &m);
			if (error == 0) {
				vibefs_mount_drop(m);
				error = mount_flags(rev, 2, VIBEFS_MNT_FORCE,
				    &m);
			}
		}
		CHECK(error == 0);
		if (error == 0) {
			CHECK(verify(m, "a", 3) == 0);
			if (nd == 2)
				ga.ga_nnew = 0;
			CHECK(vibefs_mount_grow(m, &ga, &res, msg,
			    sizeof(msg)) == 0);
			CHECK(verify(m, "a", 3) == 0);
			got = vibefs_fs_nregions(m->mnt_fs);
			/* The first stop lets nothing through: a clean grow. */
			if (want == 0)
				want = got;
			CHECK(got == want);
			if (got != want)
				fprintf(stderr, "stop %lu: %llu regions, %llu "
				    "expected\n", n, (unsigned long long)got,
				    (unsigned long long)want);
			CHECK(free_blocks(m) * VIBEFS_META_SIZE >
			    (join ? 800u : 560u) * MIB);
			CHECK(vibefs_unmount(m) == 0);
			volume_is(devs[0], 600 * MIB);
			CHECK(problems(devs, join ? 2 : 1) == leaks());
		} else
			fprintf(stderr, "stop %lu: %s\n", n, msg);
		disk_close(&d2);
		disk_close(&d);
		if (vt_failures != f0) {
			fprintf(stderr, "stop at write %lu, check:\n%s", n,
			    probs);
			return;
		}
	}
	CHECK(done);
}

/*
 * One write of the grow of a volume, with another joining, fails and the
 * grow is undone with the file system mounted: the device table says what
 * the member list says, and the same command again ends the work.
 */
static void
t_volume_error(void)
{
	struct disk d, d2;
	struct vibefs_dev *devs[2], *nv[1];
	struct vibefs_mount *m;
	struct vibefs_grow_args ga;
	struct vibefs_grow_result res;
	unsigned long n;
	int done = 0, f0;

	printf("  volume: an error at every write of a grow\n");
	for (n = 0; n < CRASH_MAX && !done; n++) {
		f0 = vt_failures;
		volume_mkfs(&d, "volerr", 0, 250 * MIB);
		devs[0] = dv(&d);
		disk_make(&d2, "volerr", 1, 250 * MIB);
		dv(&d2)->dv_part = 1;
		devs[1] = nv[0] = dv(&d2);
		CHECK(mount_flags(devs, 1, 0, &m) == 0);
		if (m == NULL)
			return;
		populate(m, "a", 3);
		CHECK(vibefs_mount_sync(m) == 0);
		CHECK(truncate(d.path, (off_t)(600 * MIB)) == 0);
		memset(&ga, 0, sizeof(ga));
		ga.ga_new = nv;
		ga.ga_nnew = 1;
		ti_once = (long)n;
		if (vibefs_mount_grow(m, &ga, &res, msg, sizeof(msg)) == 0) {
			done = ti_once >= 0;
		} else if (m->mnt_fs->fs_ndisks == 1) {
			ti_once = -1;
			CHECK(vibefs_unmount(m) == 0);
			(void)problems(devs, 1);
			CHECK(strstr(probs, "device table") == NULL);
			CHECK(mount_flags(devs, 1, 0, &m) == 0);
			if (m == NULL)
				return;
			CHECK(vibefs_mount_grow(m, &ga, &res, msg,
			    sizeof(msg)) == 0);
			CHECK(verify(m, "a", 3) == 0);
			CHECK(vibefs_unmount(m) == 0);
			CHECK(problems(devs, 2) == leaks());
			m = NULL;
		}
		ti_once = -1;
		if (m != NULL)
			vibefs_mount_drop(m);
		disk_close(&d2);
		disk_close(&d);
		if (vt_failures != f0) {
			fprintf(stderr, "error at write %lu: %s\n%s", n, msg,
			    probs);
			return;
		}
	}
	CHECK(done);
}

int
main(void)
{
	unsigned i;

	t_volume();
	t_volume_crash(0);
	t_volume_crash(1);
	t_volume_error();
	t_scan();
	t_scan_labels();
	for (i = 0; i < NGCASE; i++) {
		printf("  grow: %s\n", gcases[i].name);
		t_grow_case(&gcases[i]);
	}
	t_grow_refusals();
	t_grow_failed();
	t_grow_past();
	t_lun(12, 1, 0, 300 * MIB, 800 * MIB);
	t_lun(16, 1, 0, 200 * MIB, 700 * MIB);
	t_lun(12, 1, 0, 300 * MIB, 310 * MIB);
	t_lun(12, 2, 1, 300 * MIB, 700 * MIB);
	t_grow_concurrent();
	t_ctlsock();
	t_ctlsock_limits();
	t_ctlsock_access();
	t_flush_order();
	t_grow_crash(0, 12);
	t_grow_crash(1, 12);
	t_grow_crash(0, 16);
	t_grow_live_error(0, 12, 1);
	t_grow_live_error(0, 12, 0);
	t_grow_live_error(1, 12, 1);
	t_grow_live_error(1, 12, 0);
	t_grow_live_error(0, 16, 1);
	t_grow_live_error(0, 16, 0);
	t_grow_nomem();
	t_recreate();
	t_freeze();
	t_alive();
	t_recreate_crash(0);
	t_recreate_crash(1);
	t_recreate_crash(2);
	t_recreate_labels();
	t_recreate_nogpt();
	t_recreate_nojournal();
	return TEST_DONE("test_ctl");
}
