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
 * Remounting between read-write and read-only (vibefs_vfs_remount,
 * vibefs_mount_remount): the cycle with data before and after, what the
 * disks say at each step (labels clean while read-only, no write at all
 * while read-only, with the background writer and the heartbeat on), what
 * is refused (writes with EROFS; read-write for a mount that failed, is
 * degraded, is dirty, frozen, has an ro_compat feature or whose labels
 * changed), files that stay open across the switch (also deleted ones),
 * a machine that stops (writes failing) at every step of the switch in
 * both directions, an operation inside the gate when the switch asks, and
 * threads that write all the time while another one flips the mode.
 * Also: every operation of the layer waits for a switch in progress (and an
 * unmount or a second switch does not get through it), a transient write
 * error at every step of a switch leaves the mount as it was (labels,
 * allocator, cache), each field of the labels that changed under a
 * read-only mount refuses read-write, and a switch to read-write rebuilds
 * the free summary, takes the orphans and keeps the generation batch.
 * Every file system a test leaves is checked with vibefs_check.
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vibefs_alloc.h"
#include "vibefs_check.h"
#include "vibefs_dir.h"
#include "vibefs_fsread.h"
#include "vibefs_inode.h"
#include "vibefs_inode_priv.h"
#include "vibefs_meta.h"
#include "vibefs_mount.h"
#include "vibefs_vfs.h"

#include "vibefs_test.h"
#include "vibefs_testimg.h"

#define MS		1000000ull
#define MIB		(1ull << 20)
#define BS		4096u

static const uint8_t host[16] = { 0xb1, 0xb2, 0xb3, 0xb4, 5, 6, 7, 8,
    9, 10, 11, 12, 13, 14, 15, 16 };
static const struct vibefs_cred ROOT = { 0, 0, NULL, 0, 1 };

static struct timg ti;
static char msg[256];
static struct vibefs_vfs *V;
/* ma_gen_batch of the next mounts (0: the default). */
static uint32_t t_gen_batch;

static int
vmount_ex(int mflags, uint64_t wb_ns, uint64_t hb_ns)
{
	struct vibefs_mount_args a;
	struct vibefs_vfs_args va;
	int error;

	vibefs_mount_defaults(&a);
	a.ma_flags = mflags;
	a.ma_writeback_ns = wb_ns != 0 ? wb_ns : 3600000 * MS;
	a.ma_heartbeat_ns = hb_ns;
	a.ma_host_id = host;
	a.ma_host_name = "host-r";
	a.ma_gen_batch = t_gen_batch;
	memset(&va, 0, sizeof(va));
	va.va_flags = VIBEFS_VFS_STRICTATIME;
	V = NULL;
	error = vibefs_vfs_mount(ti.dev, (unsigned)ti.n, &a, &va, &V, msg,
	    sizeof(msg));
	if (error != 0 && !(mflags & VIBEFS_MNT_FORCE))
		fprintf(stderr, "mount (flags %#x): %s\n", mflags, msg);
	return error;
}

static int
vmount(int mflags)
{
	return vmount_ex(mflags, 0, 0);
}

static unsigned probs_n;

static void
report(void *arg, const char *problem)
{
	unsigned *n = arg;

	(*n)++;
	fprintf(stderr, "check: %s\n", problem);
}

/* Problems vibefs_check finds on the disks, now; -1 if it cannot check. */
static int
fs_problems(void)
{
	struct vibefs_fs *fs;
	unsigned n = 0, np;
	int error;

	if (vibefs_fs_open(ti.dev, (unsigned)ti.n, &fs, msg, sizeof(msg)) != 0) {
		fprintf(stderr, "open: %s\n", msg);
		return -1;
	}
	error = vibefs_check(fs, report, &n, &np);
	vibefs_fs_close(fs);
	probs_n = n;
	return error != 0 ? -1 : (int)n;
}

/*
 * The state the labels of every disk say, both copies (primary, backup);
 * VIBEFS_SB_CLEAN or VIBEFS_SB_DIRTY if they all agree, -1 if not or if a
 * label cannot be read. *newest gets the generation of the newest label.
 */
static int
labels_state(uint64_t *newest, uint32_t *mcount)
{
	struct vibefs_sb *sb = malloc(sizeof(*sb));
	int i, l, state = -2, s;
	uint64_t g, gmax = 0;

	for (i = 0; i < ti.n; i++) {
		for (l = 0; l < 2; l++) {
			if (timg_label(ti.dev[i], l, sb, NULL, &(uint32_t){0}) !=
			    VIBEFS_CHK_OK) {
				free(sb);
				return -1;
			}
			s = (int)vibefs_le32_get(&sb->sb_state);
			g = vibefs_le64_get(&sb->sb_hdr.h_version);
			if (g > gmax)
				gmax = g;
			if (mcount != NULL)
				*mcount = vibefs_le32_get(&sb->sb_mount_count);
			if (state == -2)
				state = s;
			else if (state != s)
				state = -1;
		}
	}
	free(sb);
	if (newest != NULL)
		*newest = gmax;
	return state;
}

/* The state of the newest label of disk 0 (the one a mount believes). */
static int
newest_state(void)
{
	struct vibefs_sb *a = malloc(sizeof(*a)), *b = malloc(sizeof(*b));
	int ca = timg_label(ti.dev[0], 0, a, NULL, &(uint32_t){0});
	int cb = timg_label(ti.dev[0], 1, b, NULL, &(uint32_t){0});
	int s = -1;

	if (ca == VIBEFS_CHK_OK && cb == VIBEFS_CHK_OK)
		s = (int)vibefs_le32_get(&(vibefs_le64_get(&a->sb_hdr.h_version) >=
		    vibefs_le64_get(&b->sb_hdr.h_version) ? a : b)->sb_state);
	else if (ca == VIBEFS_CHK_OK)
		s = (int)vibefs_le32_get(&a->sb_state);
	else if (cb == VIBEFS_CHK_OK)
		s = (int)vibefs_le32_get(&b->sb_state);
	free(a);
	free(b);
	return s;
}

static unsigned
all_writes(void)
{
	unsigned n = 0;
	int i;

	for (i = 0; i < ti.n; i++)
		n += wdev_writes(ti.w[i]);
	return n;
}

/*
 * Short names.
 */

static struct vibefs_ic *
root_node(void)
{
	struct vibefs_ic *r = NULL;

	CHECK(vibefs_vfs_root(V, &r) == 0 && r != NULL);
	return r;
}

static void
P(struct vibefs_ic *n)
{
	if (n != NULL)
		CHECK(vibefs_vfs_put(V, n) == 0);
}

static int
count_fn(void *arg, const struct vibefs_dirent_info *di)
{
	(*(unsigned *)arg)++;
	(void)di;
	return 0;
}

static void
fill(uint8_t *buf, size_t len, unsigned seed)
{
	size_t i;

	for (i = 0; i < len; i++)
		buf[i] = (uint8_t)(seed * 131u + (unsigned)(i * 7u) +
		    (unsigned)(i >> 8));
}

static int
put_data(struct vibefs_ic *n, int64_t off, const void *buf, size_t len)
{
	struct vibefs_vfile *f = NULL;
	size_t d = 0;
	int error;

	error = vibefs_vfs_open(V, &ROOT, n, VIBEFS_OPEN_WRITE, &f);
	if (error != 0)
		return error;
	error = vibefs_vfs_write(V, &ROOT, f, off, buf, len, 0, &d);
	if (error == 0 && d != len)
		error = EIO;
	CHECK(vibefs_vfs_close(V, f) == 0);
	return error;
}

/* Is the whole file the data fill(seed) of len bytes? */
static int
file_is(struct vibefs_ic *n, size_t len, unsigned seed)
{
	struct vibefs_vfile *f = NULL;
	uint8_t *want = malloc(len), *got = malloc(len);
	size_t d = 0;
	int ok = 0;

	if (want == NULL || got == NULL)
		exit(1);
	fill(want, len, seed);
	if (vibefs_vfs_open(V, &ROOT, n, VIBEFS_OPEN_READ, &f) == 0) {
		ok = vibefs_vfs_read(V, f, 0, got, len, &d) == 0 && d == len &&
		    memcmp(want, got, len) == 0;
		CHECK(vibefs_vfs_close(V, f) == 0);
	}
	free(want);
	free(got);
	return ok;
}

static struct vibefs_ic *
mkfile(struct vibefs_ic *dir, const char *name, size_t len, unsigned seed)
{
	struct vibefs_ic *n = NULL;
	uint8_t *buf;
	int e;

	e = vibefs_vfs_create(V, &ROOT, dir, name, strlen(name), 0644, &n);
	if (e != 0 || n == NULL) {
		fprintf(stderr, "create %s: errno %d\n", name, e);
		exit(1);
	}
	if (len != 0) {
		buf = malloc(len);
		if (buf == NULL)
			exit(1);
		fill(buf, len, seed);
		CHECK(put_data(n, 0, buf, len) == 0);
		free(buf);
	}
	return n;
}

static struct vibefs_ic *
look(struct vibefs_ic *dir, const char *name)
{
	struct vibefs_ic *n = NULL;

	CHECK(vibefs_vfs_lookup(V, &ROOT, dir, name, strlen(name), &n) == 0);
	return n;
}

static int
chmod_to(struct vibefs_ic *n, uint16_t mode)
{
	struct vibefs_vsetattr sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_mask = VIBEFS_VA_MODE;
	sa.sa_mode = mode;
	return vibefs_vfs_setattr(V, &ROOT, n, &sa);
}

static int
remount(int rdonly, int flags)
{
	int error = vibefs_vfs_remount(V, rdonly, flags, msg, sizeof(msg));

	return error;
}

static void
settle(void)
{
	CHECK(vibefs_vfs_sync(V) == 0);
	CHECK(vibefs_vfs_sync(V) == 0);
}

static void
new_image(const char *tag, int n, int multihost)
{
	timg_make(&ti, tag, n, 300 * MIB, multihost);
}

/* Unmounts and the disks are consistent and clean. */
static void
vunmount(void)
{
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(fs_problems() == 0);
	CHECK(labels_state(NULL, NULL) == VIBEFS_SB_CLEAN);
}

/* Every write is refused with EROFS, and nothing reaches the disks. */
static void
check_refused(struct vibefs_ic *root, struct vibefs_ic *f,
    struct vibefs_vfile *of)
{
	struct vibefs_vsetattr sa;
	struct vibefs_vfile *nf = NULL;
	struct vibefs_ic *n = NULL;
	unsigned w = all_writes();
	size_t d;

	CHECK(vibefs_vfs_create(V, &ROOT, root, "no", 2, 0644, &n) == EROFS &&
	    n == NULL);
	CHECK(vibefs_vfs_mkdir(V, &ROOT, root, "no", 2, 0755, NULL) == EROFS);
	CHECK(vibefs_vfs_symlink(V, &ROOT, root, "no", 2, "t", 1, NULL) ==
	    EROFS);
	CHECK(vibefs_vfs_mknod(V, &ROOT, root, "no", 2, VIBEFS_S_IFIFO, 0644, 0,
	    0, NULL) == EROFS);
	CHECK(vibefs_vfs_link(V, &ROOT, root, "no", 2, f) == EROFS);
	CHECK(vibefs_vfs_unlink(V, &ROOT, root, "f1", 2) == EROFS);
	CHECK(vibefs_vfs_rmdir(V, &ROOT, root, "d", 1) == EROFS);
	CHECK(vibefs_vfs_rename(V, &ROOT, root, "f1", 2, root, "no", 2) ==
	    EROFS);
	CHECK(chmod_to(f, 0600) == EROFS);
	memset(&sa, 0, sizeof(sa));
	sa.sa_mask = VIBEFS_VA_SIZE;
	sa.sa_size = 0;
	CHECK(vibefs_vfs_setattr(V, &ROOT, f, &sa) == EROFS);
	CHECK(vibefs_vfs_write(V, &ROOT, of, 0, "x", 1, 0, &d) == EROFS);
	CHECK(vibefs_vfs_write(V, &ROOT, of, 0, "x", 1, VIBEFS_IO_APPEND, &d) ==
	    EROFS);
	CHECK(vibefs_vfs_fallocate(V, &ROOT, of, 0, 10, 0) == EROFS);
	CHECK(vibefs_vfs_open(V, &ROOT, f, VIBEFS_OPEN_WRITE, &nf) == EROFS &&
	    nf == NULL);
	CHECK(vibefs_vfs_access(V, &ROOT, f, VIBEFS_ACC_W) == EROFS);
	CHECK(all_writes() == w);
}

static void
check_labels_clean(void)
{
	uint64_t gen;

	CHECK(labels_state(&gen, NULL) == VIBEFS_SB_CLEAN);
	CHECK(fs_problems() == 0);
}

/*
 * Tests.
 */

#define F1_LEN	(100 * 1024 + 17)
#define F2_LEN	300
#define F3_LEN	(3 * 1024 * 1024)

/*
 * The cycle: data, to read-only (clean labels on the disks with the file
 * system still mounted, nothing is written afterwards, writes refused, reads
 * go on), to read-write (labels dirty, writes work, what was there is
 * there), again to read-only and an unmount, and a new mount sees it all.
 */
static void
test_cycle(void)
{
	struct vibefs_ic *root, *d, *f1, *f2, *f3, *lnk, *g;
	struct vibefs_vfile *of;
	struct vibefs_vstat st;
	struct vibefs_mount *m;
	uint64_t gen0, gen1, gen2;
	uint32_t mc0, mc1, mc2;
	unsigned w;
	char lbuf[8];
	size_t n;

	new_image("rm-cycle", 1, 0);
	CHECK(vmount(0) == 0);
	if (V == NULL)
		exit(1);
	m = vibefs_vfs_mount_of(V);
	root = root_node();
	CHECK(vibefs_vfs_mkdir(V, &ROOT, root, "d", 1, 0755, &d) == 0);
	f1 = mkfile(root, "f1", F1_LEN, 1);
	f2 = mkfile(d, "f2", F2_LEN, 2);
	f3 = mkfile(d, "f3", F3_LEN, 3);
	CHECK(vibefs_vfs_symlink(V, &ROOT, root, "lnk", 3, "d/f2", 4, &lnk) ==
	    0);
	CHECK(vibefs_vfs_link(V, &ROOT, root, "f1h", 3, f1) == 0);
	CHECK(vibefs_vfs_open(V, &ROOT, f1, VIBEFS_OPEN_READ |
	    VIBEFS_OPEN_WRITE, &of) == 0);

	/* Mounted read-write: dirty labels, an allocator. */
	CHECK(labels_state(&gen0, &mc0) == VIBEFS_SB_DIRTY);
	CHECK(m->mnt_alloc != NULL && !vibefs_mount_rdonly(m));
	/* Nothing to do: the mode asked for is the one it has. */
	w = all_writes();
	CHECK(remount(0, 0) == 0);
	CHECK(all_writes() == w);

	/* To read-only. */
	CHECK(remount(1, 0) == 0);
	CHECK(vibefs_mount_rdonly(m) && m->mnt_alloc == NULL);
	CHECK(vibefs_vfs_rdonly(V) && vibefs_vfs_failed(V) == 0);
	vibefs_vfs_statvfs(V, &st);
	CHECK(st.vs_flag == VIBEFS_VS_RDONLY && st.vs_bfree > 0);
	CHECK(labels_state(&gen1, &mc1) == VIBEFS_SB_CLEAN);
	CHECK(gen1 > gen0 && mc1 == mc0);
	CHECK(fs_problems() == 0);
	/* It was already ro: a second request does nothing. */
	w = all_writes();
	CHECK(remount(1, 0) == 0);
	CHECK(all_writes() == w);
	check_refused(root, f1, of);
	/* Reads and lookups go on and write nothing (strict atime too). */
	w = all_writes();
	CHECK(file_is(f1, F1_LEN, 1));
	CHECK(file_is(f3, F3_LEN, 3));
	g = look(d, "f2");
	CHECK(file_is(g, F2_LEN, 2));
	P(g);
	CHECK(vibefs_vfs_readlink(V, lnk, lbuf, sizeof(lbuf), &n) == 0 &&
	    n == 4 && memcmp(lbuf, "d/f2", 4) == 0);
	{
		int eof;
		unsigned cnt = 0;

		CHECK(vibefs_vfs_readdir(V, &ROOT, root, 0, count_fn, &cnt,
		    &eof) == 0 && eof && cnt == 6);
	}
	CHECK(vibefs_vfs_sync(V) == 0);
	CHECK(all_writes() == w);
	/* The file open for writing before the switch still reads. */
	{
		uint8_t b[16];

		CHECK(vibefs_vfs_read(V, of, 0, b, sizeof(b), &n) == 0 &&
		    n == sizeof(b));
	}

	/* Back to read-write. */
	CHECK(remount(0, 0) == 0);
	CHECK(!vibefs_mount_rdonly(m) && m->mnt_alloc != NULL);
	CHECK(!vibefs_vfs_rdonly(V));
	CHECK(labels_state(&gen2, &mc2) == VIBEFS_SB_DIRTY);
	CHECK(gen2 > gen1 && mc2 == mc1 + 1);
	vibefs_vfs_statvfs(V, &st);
	CHECK(st.vs_flag == 0);
	CHECK(file_is(f1, F1_LEN, 1));
	CHECK(file_is(f3, F3_LEN, 3));
	/* Writes work: through the file opened before the switches too. */
	{
		uint8_t b[BS];

		fill(b, sizeof(b), 9);
		CHECK(vibefs_vfs_write(V, &ROOT, of, F1_LEN, b, 100, 0, &n) ==
		    0 && n == 100);
		CHECK(put_data(f2, 0, "new!", 4) == 0);
	}
	g = mkfile(root, "after", 5000, 4);
	CHECK(chmod_to(f1, 0600) == 0);
	CHECK(vibefs_vfs_unlink(V, &ROOT, root, "f1h", 3) == 0);
	CHECK(vibefs_vfs_mkdir(V, &ROOT, root, "d2", 2, 0755, NULL) == 0);
	CHECK(vibefs_vfs_rename(V, &ROOT, root, "after", 5, root, "after2", 6) ==
	    0);

	/* Once more, with the dirty blocks of those writes in the cache. */
	CHECK(remount(1, 0) == 0);
	check_labels_clean();
	check_refused(root, f1, of);
	CHECK(remount(0, 0) == 0);
	CHECK(remount(1, 0) == 0);
	check_labels_clean();
	P(g);
	P(lnk);
	P(f3);
	P(f2);
	P(f1);
	P(d);
	CHECK(vibefs_vfs_close(V, of) == 0);
	P(root);
	/* Unmounting read-only writes nothing and leaves it clean. */
	w = all_writes();
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(all_writes() == w);
	CHECK(fs_problems() == 0);
	CHECK(labels_state(NULL, NULL) == VIBEFS_SB_CLEAN);

	/* A new mount reads all of it. */
	CHECK(vmount(0) == 0);
	root = root_node();
	f1 = look(root, "f1");
	CHECK(f1 != NULL);
	{
		uint8_t *want = malloc(F1_LEN + 100), *got = malloc(F1_LEN + 100);
		struct vibefs_vfile *f = NULL;
		uint8_t b[BS];

		fill(want, F1_LEN, 1);
		fill(b, sizeof(b), 9);
		memcpy(want + F1_LEN, b, 100);
		CHECK(vibefs_vfs_open(V, &ROOT, f1, VIBEFS_OPEN_READ, &f) == 0);
		CHECK(vibefs_vfs_read(V, f, 0, got, F1_LEN + 100, &n) == 0 &&
		    n == F1_LEN + 100 && memcmp(want, got, n) == 0);
		CHECK(vibefs_vfs_close(V, f) == 0);
		free(want);
		free(got);
	}
	P(f1);
	g = look(root, "after2");
	CHECK(file_is(g, 5000, 4));
	P(g);
	CHECK(vibefs_vfs_lookup(V, &ROOT, root, "f1h", 3, &g) == ENOENT);
	g = look(root, "d2");
	P(g);
	d = look(root, "d");
	f2 = look(d, "f2");
	{
		uint8_t b[300];

		fill(b, sizeof(b), 2);
		memcpy(b, "new!", 4);
		CHECK(vibefs_vfs_open(V, &ROOT, f2, VIBEFS_OPEN_READ, &of) == 0);
		{
			uint8_t got[300];

			CHECK(vibefs_vfs_read(V, of, 0, got, 300, &n) == 0 &&
			    n == 300 && memcmp(got, b, 300) == 0);
		}
		CHECK(vibefs_vfs_close(V, of) == 0);
	}
	f3 = look(d, "f3");
	CHECK(file_is(f3, F3_LEN, 3));
	P(f3);
	P(f2);
	P(d);
	P(root);
	vunmount();
	timg_close(&ti);
}

/*
 * The background writer: after the switch to read-write it writes what is
 * dirty by itself (no sync); while read-only nothing is written even with
 * the writer's interval short; and a heartbeat (MULTIHOST) beats only while
 * read-write.
 */
static void
test_background(void)
{
	struct vibefs_ic *root, *f;
	unsigned w, i;

	new_image("rm-bg", 1, 1);
	CHECK(vmount_ex(0, 20 * MS, 20 * MS) == 0);
	if (V == NULL)
		exit(1);
	root = root_node();
	f = mkfile(root, "f", 20000, 1);
	/* The heartbeat and the writer are running: writes happen alone. */
	w = all_writes();
	ti_sleep_ms(300);
	CHECK(all_writes() > w);
	CHECK(remount(1, 0) == 0);
	check_labels_clean();
	/* Read-only: quiet, in spite of both timers. */
	w = all_writes();
	ti_sleep_ms(300);
	CHECK(all_writes() == w);
	/* Back: the heartbeat beats again, and the writer writes what changed. */
	CHECK(remount(0, 0) == 0);
	CHECK(labels_state(NULL, NULL) == VIBEFS_SB_DIRTY);
	w = all_writes();
	ti_sleep_ms(300);
	CHECK(all_writes() > w);
	/* New data reaches the disk without a sync. */
	w = all_writes();
	for (i = 0; i < 5; i++) {
		struct vibefs_ic *g;
		char name[16];

		snprintf(name, sizeof(name), "n%u", i);
		g = mkfile(root, name, 100, i);
		P(g);
	}
	ti_sleep_ms(300);
	CHECK(all_writes() > w);
	CHECK(remount(1, 0) == 0);
	check_labels_clean();
	P(f);
	P(root);
	vunmount();
	timg_close(&ti);
}

/* A file deleted while open lives through the switches and goes at the close. */
static void
test_deleted_open(void)
{
	struct vibefs_ic *root, *f, *keep;
	struct vibefs_vfile *of;
	struct vibefs_alloc_stats st0, st1;
	struct vibefs_mount *m;
	uint8_t *buf;
	size_t n;

	new_image("rm-delopen", 1, 0);
	CHECK(vmount(0) == 0);
	if (V == NULL)
		exit(1);
	m = vibefs_vfs_mount_of(V);
	root = root_node();
	keep = mkfile(root, "keep", 1000, 7);
	settle();
	vibefs_alloc_get_stats(m->mnt_alloc, &st0);
	f = mkfile(root, "gone", 2 * MIB, 5);
	CHECK(vibefs_vfs_open(V, &ROOT, f, VIBEFS_OPEN_READ, &of) == 0);
	CHECK(vibefs_vfs_unlink(V, &ROOT, root, "gone", 4) == 0);
	P(f);
	/* Held by the open file only, with no links. */
	CHECK(remount(1, 0) == 0);
	check_labels_clean();
	buf = malloc(2 * MIB);
	if (buf == NULL)
		exit(1);
	CHECK(vibefs_vfs_read(V, of, 0, buf, 2 * MIB, &n) == 0 &&
	    n == 2 * MIB);
	{
		uint8_t *want = malloc(2 * MIB);

		if (want == NULL)
			exit(1);
		fill(want, 2 * MIB, 5);
		CHECK(memcmp(want, buf, n) == 0);
		free(want);
	}
	free(buf);
	CHECK(remount(0, 0) == 0);
	/* Still readable; the close frees it, and the space is back. */
	{
		uint8_t b[64];

		CHECK(vibefs_vfs_read(V, of, 1000, b, sizeof(b), &n) == 0 &&
		    n == sizeof(b));
	}
	CHECK(vibefs_vfs_close(V, of) == 0);
	settle();
	vibefs_alloc_get_stats(m->mnt_alloc, &st1);
	CHECK(st1.as_free_blocks + 16 >= st0.as_free_blocks);
	CHECK(st1.as_free_blocks <= st0.as_free_blocks + 16);
	CHECK(st1.as_free_inodes == st0.as_free_inodes);
	CHECK(file_is(keep, 1000, 7));
	P(keep);
	P(root);
	vunmount();
	timg_close(&ti);

	/*
	 * The same with the file still open at the unmount: gone at the next
	 * mount (the record of the orphan list).
	 */
	new_image("rm-delopen2", 1, 0);
	CHECK(vmount(0) == 0);
	if (V == NULL)
		exit(1);
	m = vibefs_vfs_mount_of(V);
	root = root_node();
	f = mkfile(root, "gone", 1 * MIB, 6);
	CHECK(vibefs_vfs_open(V, &ROOT, f, VIBEFS_OPEN_READ, &of) == 0);
	CHECK(vibefs_vfs_unlink(V, &ROOT, root, "gone", 4) == 0);
	P(f);
	CHECK(remount(1, 0) == 0);
	CHECK(remount(0, 0) == 0);
	CHECK(remount(1, 0) == 0);
	CHECK(vibefs_vfs_close(V, of) == 0);
	P(root);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	/*
	 * The file was deleted by nobody (the close came in read-only): the
	 * disk has an orphan, which is not a problem for the check, and the
	 * next read-write mount takes it.
	 */
	CHECK(vmount(0) == 0);
	CHECK(vibefs_vfs_sync(V) == 0);
	vunmount();
	timg_close(&ti);
}

/* What a read-write remount refuses, and that nothing has changed then. */
static void
set_frozen(struct vibefs_sb *sb)
{
	vibefs_le64_set(&sb->sb_freeze_id, 77);
}

static void
set_rocompat(struct vibefs_sb *sb)
{
	vibefs_le64_set(&sb->sb_ro_compat, VIBEFS_RO_COMPAT_XATTR);
}

static void
bump_gen(struct vibefs_sb *sb)
{
	vibefs_le64_set(&sb->sb_hdr.h_version,
	    vibefs_le64_get(&sb->sb_hdr.h_version) + 5);
}

static void
test_refusals(void)
{
	struct vibefs_ic *root;
	unsigned w;
	int s;

	/* The labels changed under a read-only mount. */
	new_image("rm-ref1", 1, 0);
	CHECK(vmount(0) == 0);
	vunmount();
	CHECK(vmount(VIBEFS_MNT_RDONLY) == 0);
	timg_edit_labels(&ti, bump_gen);
	w = all_writes();
	CHECK(remount(0, 0) == EBUSY);
	CHECK(strstr(msg, "changed") != NULL || strstr(msg, "not what") != NULL);
	CHECK(vibefs_vfs_rdonly(V));
	CHECK(all_writes() == w);
	CHECK(labels_state(NULL, NULL) == VIBEFS_SB_CLEAN);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	timg_close(&ti);

	/* A snapshot copy (freeze mark). */
	new_image("rm-ref2", 1, 0);
	timg_edit_labels(&ti, set_frozen);
	CHECK(vmount(VIBEFS_MNT_RDONLY) == 0);
	w = all_writes();
	CHECK(remount(0, 0) == EROFS);
	CHECK(remount(0, VIBEFS_MNT_FORCE) == EROFS);
	CHECK(vibefs_vfs_rdonly(V) && all_writes() == w);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	timg_close(&ti);

	/* An ro_compat feature. */
	new_image("rm-ref3", 1, 0);
	timg_edit_labels(&ti, set_rocompat);
	CHECK(vmount(VIBEFS_MNT_RDONLY) == 0);
	w = all_writes();
	CHECK(remount(0, VIBEFS_MNT_FORCE) == EROFS);
	CHECK(vibefs_vfs_rdonly(V) && all_writes() == w);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	timg_close(&ti);

	/* Not unmounted cleanly: read-write replays the journal, no force. */
	new_image("rm-ref4", 1, 0);
	CHECK(vmount(0) == 0);
	root = root_node();
	{
		struct vibefs_ic *f = mkfile(root, "f", 5000, 3);

		P(f);
	}
	settle();
	P(root);
	vibefs_vfs_drop(V);
	V = NULL;
	CHECK(labels_state(NULL, NULL) == VIBEFS_SB_DIRTY);
	CHECK(vmount(VIBEFS_MNT_RDONLY) == 0);
	w = all_writes();
	CHECK(remount(0, 0) == 0);
	CHECK(!vibefs_vfs_rdonly(V));
	root = root_node();
	{
		struct vibefs_ic *f = look(root, "f");

		CHECK(file_is(f, 5000, 3));
		P(f);
		f = mkfile(root, "g", 100, 1);
		P(f);
	}
	P(root);
	vunmount();
	timg_close(&ti);

	/* Failed at run time: it goes to read-only, and never back. */
	new_image("rm-ref5", 1, 0);
	CHECK(vmount(0) == 0);
	root = root_node();
	vibefs_vfs_fail(V, EIO);
	CHECK(vibefs_vfs_failed(V) == EIO);
	CHECK(remount(1, 0) == 0);
	CHECK(labels_state(NULL, NULL) == VIBEFS_SB_CLEAN);
	w = all_writes();
	CHECK(remount(0, 0) == EROFS);
	CHECK(remount(0, VIBEFS_MNT_FORCE) == EROFS);
	CHECK(strstr(msg, "failed") != NULL);
	CHECK(vibefs_vfs_rdonly(V) && all_writes() == w);
	P(root);
	vunmount();
	timg_close(&ti);

	/* Degraded (a disk missing): read-only for good. */
	new_image("rm-ref6", 2, 0);
	CHECK(vmount(0) == 0);
	vunmount();
	{
		struct vibefs_dev *one[1];
		struct vibefs_mount_args a;
		struct vibefs_vfs_args va;

		vibefs_mount_defaults(&a);
		a.ma_flags = VIBEFS_MNT_DEGRADED;
		a.ma_host_id = host;
		a.ma_host_name = "host-r";
		memset(&va, 0, sizeof(va));
		one[0] = ti.dev[0];
		V = NULL;
		s = vibefs_vfs_mount(one, 1, &a, &va, &V, msg, sizeof(msg));
		CHECK(s == 0 && V != NULL);
		if (V != NULL) {
			w = all_writes();
			CHECK(remount(0, 0) == EROFS);
			CHECK(remount(0, VIBEFS_MNT_FORCE) == EROFS);
			CHECK(vibefs_vfs_rdonly(V) && all_writes() == w);
			CHECK(vibefs_vfs_unmount(V, 0) == 0);
			V = NULL;
		}
	}
	timg_close(&ti);
}

/*
 * A machine that stops at every write of the switch, to read-only: the data
 * was written before (so the disks are consistent whatever the labels say),
 * a few attribute changes are not (one block each). When the switch fails
 * the mount is as it was, or failed (and then read-only for every
 * operation); the labels are clean only if everything is on the disk; a
 * stop there and a new mount lose nothing; a new try with the disk working
 * ends the switch.
 */
#define MID_MAX		40
#define MID_FILES	4

static void
mid_populate(struct vibefs_ic *root, struct vibefs_ic **fs)
{
	char name[16];
	int i;

	for (i = 0; i < MID_FILES; i++) {
		snprintf(name, sizeof(name), "f%d", i);
		fs[i] = mkfile(root, name, 30000 + (size_t)i * 5000,
		    (unsigned)i + 1);
	}
	settle();
	for (i = 0; i < MID_FILES; i++)
		CHECK(chmod_to(fs[i], 0600) == 0);
}

static void
mid_verify(struct vibefs_ic *root)
{
	struct vibefs_ic *f;
	char name[16];
	int i;

	for (i = 0; i < MID_FILES; i++) {
		snprintf(name, sizeof(name), "f%d", i);
		f = look(root, name);
		if (f == NULL)
			continue;
		CHECK(file_is(f, 30000 + (size_t)i * 5000, (unsigned)i + 1));
		P(f);
	}
}

static void
test_stop_to_ro(void)
{
	struct vibefs_ic *root, *fs[MID_FILES];
	unsigned n, failures = 0, i;
	int e, done = 0, st, failed;

	for (n = 0; n < MID_MAX && !done; n++) {
		ti_budget = -1;
		new_image("rm-mid", 1, 0);
		CHECK(vmount(0) == 0);
		if (V == NULL)
			exit(1);
		root = root_node();
		mid_populate(root, fs);
		ti_budget = (long)n;
		e = remount(1, 0);
		ti_budget = -1;
		if (e == 0) {
			done = 1;
			CHECK(labels_state(NULL, NULL) == VIBEFS_SB_CLEAN);
			CHECK(fs_problems() == 0);
			CHECK(vibefs_vfs_rdonly(V));
			CHECK(vibefs_vfs_failed(V) == 0);
		} else {
			failures++;
			CHECK(e == EIO);
			failed = vibefs_vfs_failed(V) != 0;
			st = newest_state();
			if (!failed) {
				/* As it was: writing, with labels that say dirty. */
				CHECK(!vibefs_vfs_rdonly(V));
				CHECK(st == VIBEFS_SB_DIRTY);
				CHECK(chmod_to(fs[0], 0644) == 0);
			} else {
				/* Failed: no change is accepted any more. */
				CHECK(vibefs_vfs_rdonly(V));
				CHECK(chmod_to(fs[0], 0644) == EROFS);
			}
			/* The machine stops now: a new mount loses nothing. */
			for (i = 0; i < MID_FILES; i++)
				P(fs[i]);
			P(root);
			vibefs_vfs_drop(V);
			V = NULL;
			CHECK(vmount(st == VIBEFS_SB_CLEAN ? 0 :
			    VIBEFS_MNT_FORCE) == 0);
			if (V == NULL)
				exit(1);
			root = root_node();
			mid_verify(root);
			P(root);
			vunmount();
			timg_close(&ti);
			continue;
		}
		/* Switch done: the same checks that an unmount would face. */
		mid_verify(root);
		for (i = 0; i < MID_FILES; i++)
			P(fs[i]);
		P(root);
		vunmount();
		timg_close(&ti);
	}
	CHECK(done);
	/* The stop must have hit the switch itself, not only the writes before. */
	CHECK(failures >= 2);

	/* A failed switch, then the disk back: the mount tries again and works. */
	for (n = 0; n < 12; n++) {
		new_image("rm-mid2", 1, 0);
		CHECK(vmount(0) == 0);
		if (V == NULL)
			exit(1);
		root = root_node();
		mid_populate(root, fs);
		ti_budget = (long)n;
		e = remount(1, 0);
		ti_budget = -1;
		if (e != 0 && vibefs_vfs_failed(V) == 0) {
			/* Not failed: another try, now that the disk works. */
			CHECK(remount(1, 0) == 0);
			CHECK(labels_state(NULL, NULL) == VIBEFS_SB_CLEAN);
			CHECK(fs_problems() == 0);
			CHECK(remount(0, 0) == 0);
			CHECK(chmod_to(fs[1], 0640) == 0);
			CHECK(remount(1, 0) == 0);
			check_labels_clean();
		}
		mid_verify(root);
		for (i = 0; i < MID_FILES; i++)
			P(fs[i]);
		P(root);
		CHECK(vibefs_vfs_unmount(V, 0) == 0);
		V = NULL;
		CHECK(fs_problems() == 0);
		timg_close(&ti);
	}
}

/* The same, to read-write: the mount stays read-only, readable, retryable. */
static void
test_stop_to_rw(void)
{
	struct vibefs_ic *root, *f;
	unsigned n, failures = 0;
	int e, done = 0;

	for (n = 0; n < MID_MAX && !done; n++) {
		ti_budget = -1;
		new_image("rm-mid3", 1, 0);
		CHECK(vmount(0) == 0);
		root = root_node();
		f = mkfile(root, "f", 20000, 8);
		P(f);
		P(root);
		vunmount();
		CHECK(vmount(VIBEFS_MNT_RDONLY) == 0);
		if (V == NULL)
			exit(1);
		root = root_node();
		ti_budget = (long)n;
		e = remount(0, 0);
		ti_budget = -1;
		if (e == 0) {
			done = 1;
			CHECK(!vibefs_vfs_rdonly(V));
			CHECK(labels_state(NULL, NULL) == VIBEFS_SB_DIRTY);
		} else {
			failures++;
			CHECK(e == EIO);
			CHECK(vibefs_vfs_rdonly(V));
			CHECK(vibefs_mount_rdonly(vibefs_vfs_mount_of(V)));
			CHECK(vibefs_vfs_mount_of(V)->mnt_alloc == NULL);
			f = look(root, "f");
			CHECK(file_is(f, 20000, 8));
			P(f);
			if (vibefs_vfs_failed(V) != 0) {
				/* Labels lost: never read-write again; a new mount does. */
				CHECK(remount(0, 0) == EROFS);
				CHECK(remount(0, VIBEFS_MNT_FORCE) == EROFS);
				P(root);
				vibefs_vfs_drop(V);
				V = NULL;
				CHECK(vmount(VIBEFS_MNT_FORCE) == 0);
				if (V == NULL)
					exit(1);
				root = root_node();
				f = look(root, "f");
				CHECK(file_is(f, 20000, 8));
				P(f);
				P(root);
				vunmount();
				timg_close(&ti);
				continue;
			}
			/*
			 * The labels are clean (put back, or never changed) or
			 * dirty (the put back stopped too): a retry is refused
			 * in that case, and works with force.
			 */
			if (newest_state() == VIBEFS_SB_DIRTY) {
				CHECK(remount(0, 0) == EROFS);
				CHECK(remount(0, VIBEFS_MNT_FORCE) == 0);
			} else
				CHECK(remount(0, 0) == 0);
			CHECK(!vibefs_vfs_rdonly(V));
		}
		f = mkfile(root, "g", 3000, 2);
		P(f);
		f = look(root, "f");
		CHECK(file_is(f, 20000, 8));
		P(f);
		CHECK(remount(1, 0) == 0);
		check_labels_clean();
		P(root);
		vunmount();
		timg_close(&ti);
	}
	CHECK(done);
	CHECK(failures >= 2);
}

/*
 * An operation inside the gate when the switch asks: the switch waits for
 * it (and so the write it does lands before the labels say clean), and an
 * operation that arrives while the switch works waits and then gets EROFS.
 */
struct gate_arg {
	struct vibefs_ic *ga_f;
	volatile int	ga_started;
	int		ga_err;
	size_t		ga_done;
	uint8_t		*ga_buf;
	size_t		ga_len;
};

static void
gate_writer(void *arg)
{
	struct gate_arg *g = arg;
	struct vibefs_vfile *f = NULL;

	g->ga_err = vibefs_vfs_open(V, &ROOT, g->ga_f, VIBEFS_OPEN_WRITE, &f);
	if (g->ga_err != 0)
		return;
	ti_hold_id = 1;
	g->ga_err = vibefs_vfs_write(V, &ROOT, f, 0, g->ga_buf, g->ga_len, 0,
	    &g->ga_done);
	CHECK(vibefs_vfs_close(V, f) == 0);
}

static void
gate_late(void *arg)
{
	struct gate_arg *g = arg;
	size_t d = 0;
	struct vibefs_vfile *f = NULL;

	/* Opened before: the file is read-write, the mode is not. */
	g->ga_err = vibefs_vfs_open(V, &ROOT, g->ga_f, VIBEFS_OPEN_WRITE, &f);
	if (g->ga_err != 0)
		return;
	__atomic_store_n(&g->ga_started, 1, __ATOMIC_SEQ_CST);
	g->ga_err = vibefs_vfs_write(V, &ROOT, f, 0, g->ga_buf, g->ga_len, 0,
	    &d);
	g->ga_done = d;
	CHECK(vibefs_vfs_close(V, f) == 0);
}

/* A switch in a thread of its own, whose writes can be held (ra_hold). */
struct rm_arg {
	int		ra_rdonly;
	unsigned	ra_hold;
	int		ra_err;
	volatile int	ra_done;
};

static void
rm_main(void *arg)
{
	struct rm_arg *r = arg;
	char lmsg[256];

	ti_hold_id = r->ra_hold;
	r->ra_err = vibefs_vfs_remount(V, r->ra_rdonly, 0, lmsg, sizeof(lmsg));
	__atomic_store_n(&r->ra_done, 1, __ATOMIC_SEQ_CST);
}

static void
test_gate(void)
{
	struct vibefs_ic *root, *f;
	struct gate_arg g;
	struct rm_arg r;
	vibefs_thread_t th, tr;
	size_t len = 256 * 1024;
	uint8_t *buf = malloc(len);

	if (buf == NULL)
		exit(1);
	fill(buf, len, 11);
	new_image("rm-gate", 1, 0);
	CHECK(vmount(0) == 0);
	if (V == NULL)
		exit(1);
	root = root_node();
	f = mkfile(root, "f", 10, 1);
	settle();

	/* A slow write is inside when the switch asks. */
	memset(&g, 0, sizeof(g));
	g.ga_f = f;
	g.ga_buf = buf;
	g.ga_len = len;
	wdev_hold(ti.w[0], 1);
	CHECK(vibefs_thread_create(&th, gate_writer, &g, "gate") == 0);
	CHECK(wdev_wait_held(ti.w[0], 1));
	memset(&r, 0, sizeof(r));
	r.ra_rdonly = 1;
	CHECK(vibefs_thread_create(&tr, rm_main, &r, "switch") == 0);
	ti_sleep_ms(40);
	CHECK(!__atomic_load_n(&r.ra_done, __ATOMIC_SEQ_CST));
	wdev_hold(ti.w[0], 0);
	vibefs_thread_join(&th);
	vibefs_thread_join(&tr);
	CHECK(r.ra_err == 0);
	/* It finished in the mode it began in, and the switch carried it. */
	CHECK(g.ga_err == 0 && g.ga_done == len);
	check_labels_clean();
	CHECK(file_is(f, len, 11));

	/* One that begins while the switch is working waits and is refused. */
	CHECK(remount(0, 0) == 0);
	memset(&g, 0, sizeof(g));
	g.ga_f = f;
	g.ga_buf = buf;
	g.ga_len = 100;
	wdev_set_delay(ti.w[0], 100);
	/*
	 * The switch to read-only has writes to do (the label rounds), each
	 * of which waits; the writer thread starts meanwhile.
	 */
	CHECK(chmod_to(f, 0600) == 0);
	CHECK(vibefs_thread_create(&th, gate_late, &g, "gate") == 0);
	CHECK(remount(1, 0) == 0);
	wdev_set_delay(ti.w[0], 0);
	vibefs_thread_join(&th);
	/* Either it got in first (0) or it was refused: nothing in between. */
	CHECK((g.ga_err == 0 && g.ga_done == 100) || g.ga_err == EROFS);
	check_labels_clean();
	CHECK(file_is(f, 100, 11) || file_is(f, len, 11));
	P(f);
	P(root);
	vunmount();
	timg_close(&ti);
	free(buf);
}

/*
 * Threads that write without stopping while one flips the mode. Each
 * keeps its own file open for the whole test and writes block after block;
 * a write that works is remembered, one that does not must say EROFS. Each
 * time the main thread has made the file system read-only it checks that the
 * labels are clean, nothing reaches the disk and vibefs_check finds nothing
 * (the writers are refused meanwhile). In the end every block that was
 * confirmed is there.
 */
#define NWRITERS	4
#define NFLIPS		12
#define WBLOCKS		2000

struct writer {
	struct vibefs_ic *w_node;
	struct vibefs_vfile *w_file;
	vibefs_thread_t	w_th;
	unsigned	w_ok;		/* blocks confirmed (a prefix) */
	unsigned	w_erofs;
	int		w_bad;		/* an error that is not EROFS */
	unsigned	w_id;
};

static volatile int wr_stop;

static void
wr_fill(uint8_t *b, unsigned id, unsigned blk)
{
	fill(b, BS, id * 1000u + blk);
}

static void
writer_main(void *arg)
{
	struct writer *w = arg;
	uint8_t b[BS];
	size_t d;
	int e;

	while (!__atomic_load_n(&wr_stop, __ATOMIC_SEQ_CST) &&
	    w->w_ok < WBLOCKS) {
		wr_fill(b, w->w_id, w->w_ok);
		d = 0;
		e = vibefs_vfs_write(V, &ROOT, w->w_file,
		    (int64_t)w->w_ok * BS, b, BS, 0, &d);
		if (e == 0 && d == BS)
			w->w_ok++;
		else if (e == EROFS) {
			w->w_erofs++;
			ti_sleep_ms(2);
		} else
			w->w_bad = e != 0 ? e : -1;
	}
}

static void
test_threads(void)
{
	struct vibefs_ic *root;
	struct writer w[NWRITERS];
	unsigned i, flips, b, wr0;
	char name[16];

	new_image("rm-thr", 1, 0);
	CHECK(vmount_ex(0, 5 * MS, 0) == 0);
	if (V == NULL)
		exit(1);
	root = root_node();
	memset(w, 0, sizeof(w));
	for (i = 0; i < NWRITERS; i++) {
		snprintf(name, sizeof(name), "w%u", i);
		w[i].w_node = mkfile(root, name, 0, 0);
		w[i].w_id = i + 1;
		CHECK(vibefs_vfs_open(V, &ROOT, w[i].w_node,
		    VIBEFS_OPEN_READ | VIBEFS_OPEN_WRITE, &w[i].w_file) == 0);
	}
	wr_stop = 0;
	for (i = 0; i < NWRITERS; i++)
		CHECK(vibefs_thread_create(&w[i].w_th, writer_main, &w[i],
		    "writer") == 0);
	for (flips = 0; flips < NFLIPS; flips++) {
		ti_sleep_ms(15);
		CHECK(remount(1, 0) == 0);
		check_labels_clean();
		wr0 = all_writes();
		/* Writers hammer the closed door: nothing may get through. */
		ti_sleep_ms(30);
		CHECK(all_writes() == wr0);
		CHECK(labels_state(NULL, NULL) == VIBEFS_SB_CLEAN);
		CHECK(remount(0, 0) == 0);
	}
	/* Let them write on in read-write for a while, then stop them. */
	ti_sleep_ms(50);
	__atomic_store_n(&wr_stop, 1, __ATOMIC_SEQ_CST);
	for (i = 0; i < NWRITERS; i++)
		vibefs_thread_join(&w[i].w_th);
	for (i = 0; i < NWRITERS; i++) {
		CHECK(w[i].w_bad == 0);
		CHECK(w[i].w_ok > 0);
	}
	/* Some writer must have met the closed door at least once. */
	{
		unsigned er = 0;

		for (i = 0; i < NWRITERS; i++)
			er += w[i].w_erofs;
		CHECK(er > 0);
	}
	CHECK(remount(1, 0) == 0);
	check_labels_clean();
	/* Every confirmed block is there, read-only. */
	for (i = 0; i < NWRITERS; i++) {
		uint8_t want[BS], got[BS];
		size_t d;

		for (b = 0; b < w[i].w_ok; b++) {
			wr_fill(want, w[i].w_id, b);
			d = 0;
			if (vibefs_vfs_read(V, w[i].w_file, (int64_t)b * BS,
			    got, BS, &d) != 0 || d != BS ||
			    memcmp(want, got, BS) != 0) {
				CHECK(0 && "confirmed block lost");
				break;
			}
		}
		CHECK(vibefs_vfs_close(V, w[i].w_file) == 0);
		P(w[i].w_node);
	}
	P(root);
	vunmount();

	/* And after a new mount. */
	CHECK(vmount(0) == 0);
	if (V == NULL)
		exit(1);
	root = root_node();
	for (i = 0; i < NWRITERS; i++) {
		uint8_t want[BS], got[BS];
		struct vibefs_vfile *f = NULL;
		struct vibefs_ic *n;
		size_t d;

		snprintf(name, sizeof(name), "w%u", i);
		n = look(root, name);
		CHECK(vibefs_vfs_open(V, &ROOT, n, VIBEFS_OPEN_READ, &f) == 0);
		for (b = 0; b < w[i].w_ok; b++) {
			wr_fill(want, w[i].w_id, b);
			d = 0;
			if (vibefs_vfs_read(V, f, (int64_t)b * BS, got, BS,
			    &d) != 0 || d != BS || memcmp(want, got, BS) != 0) {
				CHECK(0 && "confirmed block lost after mount");
				break;
			}
		}
		CHECK(vibefs_vfs_close(V, f) == 0);
		P(n);
	}
	P(root);
	vunmount();
	timg_close(&ti);
}

/* Unmount with nodes held, in both modes; a mount made read-only goes to read-write. */
static void
test_misc(void)
{
	struct vibefs_ic *root;

	new_image("rm-misc", 1, 0);
	CHECK(vmount(0) == 0);
	if (V == NULL)
		exit(1);
	root = root_node();
	/* With a node held the unmount is EBUSY, in either mode. */
	CHECK(remount(1, 0) == 0);
	CHECK(vibefs_vfs_unmount(V, 0) == EBUSY);
	CHECK(remount(0, 0) == 0);
	CHECK(vibefs_vfs_unmount(V, 0) == EBUSY);
	P(root);
	/* A mount made read-only goes to read-write, and the mount time moves. */
	vunmount();
	CHECK(vmount(VIBEFS_MNT_RDONLY) == 0);
	CHECK(labels_state(NULL, NULL) == VIBEFS_SB_CLEAN);
	CHECK(remount(0, 0) == 0);
	CHECK(labels_state(NULL, NULL) == VIBEFS_SB_DIRTY);
	root = root_node();
	CHECK(vibefs_vfs_mkdir(V, &ROOT, root, "x", 1, 0755, NULL) == 0);
	CHECK(remount(1, 0) == 0);
	check_labels_clean();
	P(root);
	vunmount();
	timg_close(&ti);
}

/*
 * Every operation waits for a switch in progress. With a slow disk the
 * switch to read-only takes a while (the dirty block and the labels each wait
 * for the disk); an operation that starts when it is well on its way must
 * still be waiting then, and must end once the switch is done. Mutating
 * operations then find the mount read-only (EROFS), the others work. An
 * operation without the gate would end at once, whatever the mutation of the
 * code that took it out.
 */
enum {
	GO_READ, GO_WRITE, GO_FALLOC, GO_SYNC, GO_FSYNC, GO_READDIR, GO_OPEN,
	GO_LOOKUP, GO_CREATE, GO_MKDIR, GO_MKNOD, GO_SYMLINK, GO_LINK,
	GO_UNLINK, GO_RMDIR, GO_RENAME, GO_RENAME2, GO_SETATTR, GO_READLINK,
	GO_STATVFS, GO_ROOT, GO_VGET, GO_FHGET, GO_PUT, GO_CLOSE, GO_N
};

static const char *const go_name[GO_N] = {
	"read", "write", "fallocate", "sync", "fsync", "readdir", "open",
	"lookup", "create", "mkdir", "mknod", "symlink", "link", "unlink",
	"rmdir", "rename", "rename2", "setattr", "readlink", "statvfs", "root",
	"vget", "fh_get", "put", "close"
};

struct gop {
	int		go_op;
	struct vibefs_ic *go_root, *go_d, *go_f, *go_lnk, *go_x;
	struct vibefs_vfile *go_of, *go_cf;
	vibefs_ino_t	go_ino;
	uint8_t		go_fh[VIBEFS_FH_SIZE];
	int		go_err;
	volatile int	go_done;
	int		go_x_used, go_cf_used;
};

static void
gop_main(void *arg)
{
	struct gop *g = arg;
	struct vibefs_vsetattr sa;
	struct vibefs_vfile *nf = NULL;
	struct vibefs_ic *n = NULL;
	struct vibefs_vstat st;
	uint8_t b[16];
	char lb[16];
	size_t d = 0;
	int eof = 0;
	unsigned cnt = 0;

	switch (g->go_op) {
	case GO_READ:
		g->go_err = vibefs_vfs_read(V, g->go_of, 0, b, sizeof(b), &d);
		break;
	case GO_WRITE:
		g->go_err = vibefs_vfs_write(V, &ROOT, g->go_of, 0, "x", 1, 0,
		    &d);
		break;
	case GO_FALLOC:
		g->go_err = vibefs_vfs_fallocate(V, &ROOT, g->go_of, 0, 10, 0);
		break;
	case GO_SYNC:
		g->go_err = vibefs_vfs_sync(V);
		break;
	case GO_FSYNC:
		g->go_err = vibefs_vfs_fsync(V, g->go_of);
		break;
	case GO_READDIR:
		g->go_err = vibefs_vfs_readdir(V, &ROOT, g->go_root, 0,
		    count_fn, &cnt, &eof);
		break;
	case GO_OPEN:
		g->go_err = vibefs_vfs_open(V, &ROOT, g->go_f,
		    VIBEFS_OPEN_READ, &nf);
		break;
	case GO_LOOKUP:
		g->go_err = vibefs_vfs_lookup(V, &ROOT, g->go_root, "f", 1,
		    &n);
		break;
	case GO_CREATE:
		g->go_err = vibefs_vfs_create(V, &ROOT, g->go_root, "no", 2,
		    0644, &n);
		break;
	case GO_MKDIR:
		g->go_err = vibefs_vfs_mkdir(V, &ROOT, g->go_root, "no", 2,
		    0755, &n);
		break;
	case GO_MKNOD:
		g->go_err = vibefs_vfs_mknod(V, &ROOT, g->go_root, "no", 2,
		    VIBEFS_S_IFIFO, 0644, 0, 0, &n);
		break;
	case GO_SYMLINK:
		g->go_err = vibefs_vfs_symlink(V, &ROOT, g->go_root, "no", 2,
		    "t", 1, &n);
		break;
	case GO_LINK:
		g->go_err = vibefs_vfs_link(V, &ROOT, g->go_root, "no", 2,
		    g->go_f);
		break;
	case GO_UNLINK:
		g->go_err = vibefs_vfs_unlink(V, &ROOT, g->go_root, "f", 1);
		break;
	case GO_RMDIR:
		g->go_err = vibefs_vfs_rmdir(V, &ROOT, g->go_root, "d", 1);
		break;
	case GO_RENAME:
		g->go_err = vibefs_vfs_rename(V, &ROOT, g->go_root, "f", 1,
		    g->go_root, "no", 2);
		break;
	case GO_RENAME2:
		g->go_err = vibefs_vfs_rename2(V, &ROOT, g->go_root, "f", 1,
		    g->go_root, "no", 2, VIBEFS_RENAME_NOREPLACE);
		break;
	case GO_SETATTR:
		memset(&sa, 0, sizeof(sa));
		sa.sa_mask = VIBEFS_VA_MODE;
		sa.sa_mode = 0600;
		g->go_err = vibefs_vfs_setattr(V, &ROOT, g->go_f, &sa);
		break;
	case GO_READLINK:
		g->go_err = vibefs_vfs_readlink(V, g->go_lnk, lb, sizeof(lb),
		    &d);
		break;
	case GO_STATVFS:
		vibefs_vfs_statvfs(V, &st);
		g->go_err = 0;
		break;
	case GO_ROOT:
		g->go_err = vibefs_vfs_root(V, &n);
		break;
	case GO_VGET:
		g->go_err = vibefs_vfs_vget(V, g->go_ino, &n);
		break;
	case GO_FHGET:
		g->go_err = vibefs_vfs_fh_get(V, g->go_fh, sizeof(g->go_fh),
		    &n);
		break;
	case GO_PUT:
		g->go_x_used = 1;
		g->go_err = vibefs_vfs_put(V, g->go_x);
		break;
	case GO_CLOSE:
		g->go_cf_used = 1;
		g->go_err = vibefs_vfs_close(V, g->go_cf);
		break;
	}
	__atomic_store_n(&g->go_done, 1, __ATOMIC_SEQ_CST);
	if (nf != NULL)
		CHECK(vibefs_vfs_close(V, nf) == 0);
	if (n != NULL)
		CHECK(vibefs_vfs_put(V, n) == 0);
}

static void
test_gate_ops(void)
{
	struct vibefs_ic *root, *d, *f, *lnk;
	struct vibefs_vfile *of;
	struct gop g;
	struct rm_arg r;
	vibefs_thread_t tg, tr;
	int op, expect;

	new_image("rm-gops", 1, 0);
	CHECK(vmount(0) == 0);
	if (V == NULL)
		exit(1);
	root = root_node();
	CHECK(vibefs_vfs_mkdir(V, &ROOT, root, "d", 1, 0755, &d) == 0);
	f = mkfile(root, "f", 3000, 1);
	CHECK(vibefs_vfs_symlink(V, &ROOT, root, "lnk", 3, "f", 1, &lnk) == 0);
	CHECK(vibefs_vfs_open(V, &ROOT, f, VIBEFS_OPEN_READ | VIBEFS_OPEN_WRITE,
	    &of) == 0);
	settle();
	for (op = 0; op < GO_N; op++) {
		memset(&g, 0, sizeof(g));
		g.go_op = op;
		g.go_root = root;
		g.go_d = d;
		g.go_f = f;
		g.go_lnk = lnk;
		g.go_of = of;
		g.go_x = look(root, "f");
		CHECK(vibefs_vfs_open(V, &ROOT, f, VIBEFS_OPEN_READ,
		    &g.go_cf) == 0);
		g.go_ino = vibefs_vfs_ino(f);
		CHECK(vibefs_vfs_fh_make(f, g.go_fh) == 0);
		/* A dirty block, so that the switch has something to write. */
		CHECK(chmod_to(f, op & 1 ? 0644 : 0640) == 0);
		memset(&r, 0, sizeof(r));
		r.ra_rdonly = 1;
		r.ra_hold = 1;
		wdev_hold(ti.w[0], 1);
		CHECK(vibefs_thread_create(&tr, rm_main, &r, "switch") == 0);
		/* In the middle of the switch: the gate is shut. */
		CHECK(wdev_wait_held(ti.w[0], 1));
		CHECK(vibefs_thread_create(&tg, gop_main, &g, "op") == 0);
		ti_sleep_ms(25);
		if (__atomic_load_n(&g.go_done, __ATOMIC_SEQ_CST) ||
		    __atomic_load_n(&r.ra_done, __ATOMIC_SEQ_CST))
			fprintf(stderr, "operation %s did not wait for the "
			    "switch (done %d, switch done %d)\n", go_name[op],
			    g.go_done, r.ra_done);
		CHECK(!__atomic_load_n(&r.ra_done, __ATOMIC_SEQ_CST));
		CHECK(!__atomic_load_n(&g.go_done, __ATOMIC_SEQ_CST));
		wdev_hold(ti.w[0], 0);
		vibefs_thread_join(&tr);
		vibefs_thread_join(&tg);
		CHECK(r.ra_err == 0);
		/* After the switch: read-only, so the changes are refused. */
		expect = (op == GO_WRITE || op == GO_FALLOC || op == GO_CREATE ||
		    op == GO_MKDIR || op == GO_MKNOD || op == GO_SYMLINK ||
		    op == GO_LINK || op == GO_UNLINK || op == GO_RMDIR ||
		    op == GO_RENAME || op == GO_RENAME2 || op == GO_SETATTR) ?
		    EROFS : 0;
		if (g.go_err != expect)
			fprintf(stderr, "operation %s: errno %d, want %d\n",
			    go_name[op], g.go_err, expect);
		CHECK(g.go_err == expect);
		if (!g.go_cf_used)
			CHECK(vibefs_vfs_close(V, g.go_cf) == 0);
		if (!g.go_x_used)
			P(g.go_x);
		check_labels_clean();
		CHECK(remount(0, 0) == 0);
	}
	CHECK(vibefs_vfs_close(V, of) == 0);
	P(lnk);
	P(f);
	P(d);
	P(root);
	vunmount();
	timg_close(&ti);
}

/*
 * The unmount does not go through a switch in progress or an operation
 * inside the gate, even forced; and a second switch waits for the first
 * (when it begins the gate is not open for operations that should wait for
 * it).
 */
struct blk_arg {
	struct vibefs_ic *ba_root;
	volatile int	ba_inside, ba_release;
	int		ba_err;
};

static int
block_fn(void *arg, const struct vibefs_dirent_info *di)
{
	struct blk_arg *b = arg;

	(void)di;
	__atomic_store_n(&b->ba_inside, 1, __ATOMIC_SEQ_CST);
	while (!__atomic_load_n(&b->ba_release, __ATOMIC_SEQ_CST))
		ti_sleep_ms(1);
	return 1;
}

static void
blk_main(void *arg)
{
	struct blk_arg *b = arg;
	int eof;

	b->ba_err = vibefs_vfs_readdir(V, &ROOT, b->ba_root, 0, block_fn, b,
	    &eof);
}

static void
lookup_main(void *arg)
{
	struct gop *g = arg;
	struct vibefs_ic *n = NULL;

	g->go_err = vibefs_vfs_lookup(V, &ROOT, g->go_root, "f", 1, &n);
	__atomic_store_n(&g->go_done, 1, __ATOMIC_SEQ_CST);
	if (n != NULL)
		P(n);
}

static void
sync_main(void *arg)
{
	struct gop *g = arg;

	ti_hold_id = 1;
	g->go_err = vibefs_vfs_sync(V);
	__atomic_store_n(&g->go_done, 1, __ATOMIC_SEQ_CST);
}

static void
test_gate_busy(void)
{
	struct vibefs_ic *root, *f;
	struct blk_arg b;
	struct rm_arg ra, rb;
	struct gop g;
	vibefs_thread_t t1, t2, t3;

	new_image("rm-busy", 1, 0);
	CHECK(vmount(0) == 0);
	if (V == NULL)
		exit(1);
	root = root_node();
	f = mkfile(root, "f", 100, 1);

	/* An operation inside the gate: no unmount, forced or not. */
	memset(&b, 0, sizeof(b));
	b.ba_root = root;
	CHECK(vibefs_thread_create(&t1, blk_main, &b, "blk") == 0);
	while (!__atomic_load_n(&b.ba_inside, __ATOMIC_SEQ_CST))
		ti_sleep_ms(1);
	CHECK(vibefs_vfs_unmount(V, 1) == EBUSY);
	CHECK(vibefs_vfs_unmount(V, 0) == EBUSY);
	/* The switch waits for it, and it is not done while it is inside. */
	memset(&ra, 0, sizeof(ra));
	ra.ra_rdonly = 1;
	CHECK(vibefs_thread_create(&t2, rm_main, &ra, "switch") == 0);
	ti_sleep_ms(30);
	CHECK(!__atomic_load_n(&ra.ra_done, __ATOMIC_SEQ_CST));
	/* A switch waiting for the gate is a switch in progress: no unmount. */
	CHECK(vibefs_vfs_unmount(V, 1) == EBUSY);
	__atomic_store_n(&b.ba_release, 1, __ATOMIC_SEQ_CST);
	vibefs_thread_join(&t1);
	vibefs_thread_join(&t2);
	CHECK(b.ba_err == 0 && ra.ra_err == 0);
	CHECK(vibefs_vfs_rdonly(V));
	CHECK(remount(0, 0) == 0);

	/* A slow sync is an operation inside the gate too. */
	CHECK(chmod_to(f, 0640) == 0);
	memset(&g, 0, sizeof(g));
	wdev_hold(ti.w[0], 1);
	CHECK(vibefs_thread_create(&t1, sync_main, &g, "sync") == 0);
	CHECK(wdev_wait_held(ti.w[0], 1));
	CHECK(!__atomic_load_n(&g.go_done, __ATOMIC_SEQ_CST));
	CHECK(vibefs_vfs_unmount(V, 1) == EBUSY);
	wdev_hold(ti.w[0], 0);
	vibefs_thread_join(&t1);
	CHECK(g.go_err == 0);

	/* A slow switch in progress: no unmount, forced or not. */
	CHECK(chmod_to(f, 0600) == 0);
	memset(&ra, 0, sizeof(ra));
	ra.ra_rdonly = 1;
	ra.ra_hold = 1;
	wdev_hold(ti.w[0], 1);
	CHECK(vibefs_thread_create(&t2, rm_main, &ra, "switch") == 0);
	CHECK(wdev_wait_held(ti.w[0], 1));
	CHECK(!__atomic_load_n(&ra.ra_done, __ATOMIC_SEQ_CST));
	CHECK(vibefs_vfs_unmount(V, 1) == EBUSY);
	CHECK(vibefs_vfs_unmount(V, 0) == EBUSY);
	wdev_hold(ti.w[0], 0);
	vibefs_thread_join(&t2);
	CHECK(ra.ra_err == 0);
	CHECK(remount(0, 0) == 0);

	/*
	 * Two switches at once: the second waits for the first, and the gate
	 * stays shut until it is done too, so an operation that comes between
	 * them still waits.
	 */
	CHECK(chmod_to(f, 0644) == 0);
	memset(&ra, 0, sizeof(ra));
	memset(&rb, 0, sizeof(rb));
	ra.ra_rdonly = 1;
	rb.ra_rdonly = 0;
	ra.ra_hold = 1;
	rb.ra_hold = 2;
	wdev_hold(ti.w[0], 1 | 2);
	CHECK(vibefs_thread_create(&t1, rm_main, &ra, "switch") == 0);
	CHECK(wdev_wait_held(ti.w[0], 1));
	CHECK(vibefs_thread_create(&t2, rm_main, &rb, "switch") == 0);
	ti_sleep_ms(20);
	CHECK(!__atomic_load_n(&rb.ra_done, __ATOMIC_SEQ_CST));
	/* The first goes on to its end; the second takes over the gate. */
	wdev_hold(ti.w[0], 2);
	CHECK(wdev_wait_held(ti.w[0], 2));
	memset(&g, 0, sizeof(g));
	g.go_root = root;
	CHECK(vibefs_thread_create(&t3, lookup_main, &g, "op") == 0);
	ti_sleep_ms(15);
	CHECK(!__atomic_load_n(&rb.ra_done, __ATOMIC_SEQ_CST));
	CHECK(!__atomic_load_n(&g.go_done, __ATOMIC_SEQ_CST));
	wdev_hold(ti.w[0], 0);
	vibefs_thread_join(&t1);
	vibefs_thread_join(&t2);
	vibefs_thread_join(&t3);
	CHECK(ra.ra_err == 0 && rb.ra_err == 0 && g.go_err == 0);
	CHECK(!vibefs_vfs_rdonly(V));

	P(f);
	P(root);
	vunmount();
	timg_close(&ti);
}

/*
 * A transient write error (one write fails, the next ones work) at each
 * step of a switch. To read-only: the mount is as it was (writes work, the
 * labels say dirty) or, if it cannot be, failed; a new try works. To
 * read-write, from a clean and from a dirty (forced) mount: it stays
 * read-only with the labels as they were, no allocator anywhere, no dirty
 * block, and a new try works.
 */
static void
test_once_to_ro(void)
{
	struct vibefs_ic *root, *fs[MID_FILES];
	unsigned n, i, consumed_n = 0;
	int e, consumed, done = 0;

	for (n = 0; n < MID_MAX && !done; n++) {
		ti_budget = -1;
		new_image("rm-once", 1, 0);
		CHECK(vmount(0) == 0);
		if (V == NULL)
			exit(1);
		root = root_node();
		mid_populate(root, fs);
		__atomic_store_n(&ti_once, (long)n, __ATOMIC_SEQ_CST);
		e = remount(1, 0);
		consumed = __atomic_load_n(&ti_once, __ATOMIC_SEQ_CST) < 0;
		__atomic_store_n(&ti_once, -1, __ATOMIC_SEQ_CST);
		if (e == 0 && !consumed)
			done = 1;
		if (e != 0) {
			consumed_n++;
			CHECK(consumed);
			if (vibefs_vfs_failed(V) == 0) {
				/* As it was, and able to write again. */
				CHECK(!vibefs_vfs_rdonly(V));
				CHECK(chmod_to(fs[0], 0644) == 0);
				CHECK(newest_state() == VIBEFS_SB_DIRTY);
				CHECK(remount(1, 0) == 0);
				check_labels_clean();
			}
		} else {
			CHECK(labels_state(NULL, NULL) == VIBEFS_SB_CLEAN ||
			    consumed);
		}
		mid_verify(root);
		for (i = 0; i < MID_FILES; i++)
			P(fs[i]);
		P(root);
		vibefs_vfs_drop(V);
		V = NULL;
		timg_close(&ti);
	}
	CHECK(done);
	CHECK(consumed_n >= 2);
}

/* The state of a mount that was read-only after a refused read-write. */
static void
check_still_ro(int unclean_labels)
{
	struct vibefs_mount *m = vibefs_vfs_mount_of(V);
	struct vibefs_cache_stats cs;

	CHECK(vibefs_vfs_rdonly(V));
	CHECK(vibefs_mount_rdonly(m));
	CHECK(m->mnt_alloc == NULL && m->mnt_ictx->ix_alloc == NULL);
	vibefs_cache_get_stats(m->mnt_cache, &cs);
	CHECK(cs.cs_dirty == 0);
	CHECK(labels_state(NULL, NULL) == (unclean_labels ?
	    VIBEFS_SB_DIRTY : VIBEFS_SB_CLEAN));
}

static void
once_to_rw(int unclean)
{
	struct vibefs_ic *root, *f;
	unsigned n, refused = 0;
	int e, consumed, done = 0, flags = unclean ? VIBEFS_MNT_FORCE : 0;

	for (n = 0; n < MID_MAX && !done; n++) {
		new_image("rm-once2", 1, 0);
		CHECK(vmount(0) == 0);
		if (V == NULL)
			exit(1);
		root = root_node();
		f = mkfile(root, "f", 300000, 8);
		P(f);
		if (unclean) {
			/* A machine that stopped: dirty labels, stale summary. */
			settle();
			P(root);
			vibefs_vfs_drop(V);
			V = NULL;
			CHECK(vmount(VIBEFS_MNT_RDONLY) == 0);
		} else {
			P(root);
			vunmount();
			CHECK(vmount(VIBEFS_MNT_RDONLY) == 0);
		}
		if (V == NULL)
			exit(1);
		CHECK(labels_state(NULL, NULL) == (unclean ? VIBEFS_SB_DIRTY :
		    VIBEFS_SB_CLEAN));
		__atomic_store_n(&ti_once, (long)n, __ATOMIC_SEQ_CST);
		e = remount(0, flags);
		consumed = __atomic_load_n(&ti_once, __ATOMIC_SEQ_CST) < 0;
		__atomic_store_n(&ti_once, -1, __ATOMIC_SEQ_CST);
		if (e == 0 && !consumed)
			done = 1;
		if (e != 0) {
			refused++;
			CHECK(consumed);
			if (vibefs_vfs_failed(V) == 0) {
				check_still_ro(unclean);
				/* The disk works again: it goes through. */
				CHECK(remount(0, flags) == 0);
			}
		}
		if (!vibefs_vfs_rdonly(V)) {
			root = root_node();
			f = look(root, "f");
			CHECK(file_is(f, 300000, 8));
			P(f);
			f = mkfile(root, "g", 3000, 2);
			P(f);
			P(root);
			CHECK(remount(1, 0) == 0);
			check_labels_clean();
			vunmount();
		} else {
			vibefs_vfs_drop(V);
			V = NULL;
		}
		timg_close(&ti);
	}
	CHECK(done);
	CHECK(refused >= 2);
}

static void
test_once_to_rw(void)
{
	once_to_rw(0);
	once_to_rw(1);
}

/*
 * The writer thread of the cache cannot start when the allocator is
 * already made (the last step before it is on): everything is undone, with
 * the labels as they were, whichever they were.
 */
static void
test_thread_fail_to_rw(void)
{
	struct vibefs_ic *root, *f;
	int unclean, e;

	for (unclean = 0; unclean < 2; unclean++) {
		new_image("rm-thr2", 1, 0);
		CHECK(vmount(0) == 0);
		if (V == NULL)
			exit(1);
		root = root_node();
		f = mkfile(root, "f", 300000, 8);
		P(f);
		settle();
		P(root);
		if (unclean) {
			vibefs_vfs_drop(V);
			V = NULL;
		} else
			vunmount();
		CHECK(vmount(VIBEFS_MNT_RDONLY) == 0);
		if (V == NULL)
			exit(1);
		vibefs_user_thread_fail_after = 0;
		e = remount(0, unclean ? VIBEFS_MNT_FORCE : 0);
		CHECK(vibefs_user_thread_fail_after == -1);
		vibefs_user_thread_fail_after = -1;
		CHECK(e == EAGAIN);
		CHECK(vibefs_vfs_failed(V) == 0);
		check_still_ro(unclean);
		CHECK(remount(0, unclean ? VIBEFS_MNT_FORCE : 0) == 0);
		CHECK(!vibefs_vfs_rdonly(V));
		root = root_node();
		f = mkfile(root, "g", 100, 2);
		P(f);
		P(root);
		CHECK(remount(1, 0) == 0);
		check_labels_clean();
		vunmount();
		timg_close(&ti);
	}
}

/*
 * What changed under a read-only mount, field by field: every field the
 * mount compares must refuse read-write alone (the generation is in
 * test_refusals). The label is changed on disk 0 only, the one in use of
 * the mount (the primary, or the backup when the primary is bad).
 */
static void
edit_label(int l, void (*fn)(struct vibefs_sb *))
{
	struct vibefs_fs_disk fd;
	struct vibefs_sb *sb = malloc(sizeof(*sb));
	struct vibefs_member *mem = malloc(VIBEFS_MEMBERS_MAX * sizeof(*mem));
	uint32_t n;
	uint64_t pos;
	int chk;

	if (sb == NULL || mem == NULL)
		exit(1);
	CHECK(vibefs_fs_probe_dev(ti.dev[0], &fd, NULL, &n) == 0);
	pos = l == 0 ? VIBEFS_LABEL_PRIMARY :
	    vibefs_label_backup_pos(fd.fd_part_blocks);
	CHECK(vibefs_label_read(ti.dev[0], fd.fd_part_off, pos, sb, mem, &n,
	    &chk) == 0 && chk == VIBEFS_CHK_OK);
	fn(sb);
	CHECK(vibefs_label_write(ti.dev[0], fd.fd_part_off, pos, sb, mem, n) ==
	    0);
	free(mem);
	free(sb);
}

/* A byte of the label that no field looks at: the checksum no longer holds. */
static void
corrupt_label(int l)
{
	struct vibefs_fs_disk fd;
	uint8_t sec[512];
	uint32_t n;
	uint64_t pos, off;
	struct vibefs_sb sb;

	CHECK(vibefs_fs_probe_dev(ti.dev[0], &fd, NULL, &n) == 0);
	pos = l == 0 ? VIBEFS_LABEL_PRIMARY :
	    vibefs_label_backup_pos(fd.fd_part_blocks);
	off = fd.fd_part_off + pos * 4096 + 3584;
	CHECK(vibefs_dev_read(ti.dev[0], off, sec, sizeof(sec)) == 0);
	sec[300] ^= 0xff;
	CHECK(vibefs_dev_write(ti.dev[0], off, sec, sizeof(sec)) == 0);
	CHECK(timg_label(ti.dev[0], l, &sb, NULL, &n) != VIBEFS_CHK_OK);
}

static void
set_state_dirty(struct vibefs_sb *sb)
{
	vibefs_le32_set(&sb->sb_state, VIBEFS_SB_DIRTY);
}

static void
bump_mcount(struct vibefs_sb *sb)
{
	vibefs_le32_set(&sb->sb_mount_count,
	    vibefs_le32_get(&sb->sb_mount_count) + 1);
}

static void
set_freeze(struct vibefs_sb *sb)
{
	vibefs_le64_set(&sb->sb_freeze_id, 5);
}

static void
flip_uuid(struct vibefs_sb *sb)
{
	((uint8_t *)&sb->sb_fs_uuid)[0] ^= 1;
}

static void
labels_case(int bad_primary, int edit_l, void (*fn)(struct vibefs_sb *),
    int corrupt, int expect)
{
	unsigned w;
	int e;

	new_image("rm-lab", 1, 0);
	CHECK(vmount(0) == 0);
	vunmount();
	if (bad_primary)
		corrupt_label(0);
	CHECK(vmount(VIBEFS_MNT_RDONLY) == 0);
	if (V == NULL)
		exit(1);
	if (fn != NULL)
		edit_label(edit_l, fn);
	if (corrupt)
		corrupt_label(edit_l);
	w = all_writes();
	e = remount(0, 0);
	if (e != expect)
		fprintf(stderr, "labels case (bad primary %d, label %d, fn %p, "
		    "corrupt %d): errno %d, want %d\n", bad_primary, edit_l,
		    (void *)fn, corrupt, e, expect);
	CHECK(e == expect);
	if (expect != 0) {
		CHECK(vibefs_vfs_rdonly(V) && all_writes() == w);
		CHECK(vibefs_vfs_mount_of(V)->mnt_alloc == NULL);
		CHECK(vibefs_vfs_unmount(V, 0) == 0);
	} else {
		CHECK(!vibefs_vfs_rdonly(V));
		CHECK(remount(1, 0) == 0);
		CHECK(vibefs_vfs_unmount(V, 0) == 0);
	}
	V = NULL;
	timg_close(&ti);
}

static void
test_labels_changed(void)
{
	labels_case(0, 0, set_state_dirty, 0, EBUSY);
	labels_case(0, 0, bump_mcount, 0, EBUSY);
	labels_case(0, 0, set_freeze, 0, EBUSY);
	labels_case(0, 0, flip_uuid, 0, EBUSY);
	/* The label cannot be trusted any more (checksum). */
	labels_case(0, 0, NULL, 1, EBUSY);
	/* Nothing changed: it goes through. */
	labels_case(0, 0, NULL, 0, 0);
	/*
	 * Mounted with the backup (the primary is bad): the backup is the one
	 * that is compared, so nothing changed means it goes through, and a
	 * change of it, in any field, is seen.
	 */
	labels_case(1, 0, NULL, 0, 0);
	labels_case(1, 1, set_state_dirty, 0, EBUSY);
	labels_case(1, 1, bump_mcount, 0, EBUSY);
	labels_case(1, 1, flip_uuid, 0, EBUSY);
	labels_case(1, 1, NULL, 1, EBUSY);
}

/*
 * A forced read-write of a mount that was not unmounted cleanly counts the
 * free blocks and inodes again (the summary of the disk is what the writes
 * of a crashed mount left), the same numbers a forced mount finds; orphans
 * that were left to the next read-write mount are taken at the switch; and
 * the batch of inode generations of the mount is the one the allocator uses.
 */
static void
free_counts(struct vibefs_alloc_stats *st)
{
	struct vibefs_mount *m = vibefs_vfs_mount_of(V);

	CHECK(m->mnt_alloc != NULL);
	if (m->mnt_alloc != NULL)
		vibefs_alloc_get_stats(m->mnt_alloc, st);
}

static void
test_recount(void)
{
	struct vibefs_alloc_stats ref, got;
	struct vibefs_ic *root, *f;
	unsigned i;
	char name[16];

	new_image("rm-recount", 1, 0);
	CHECK(vmount(0) == 0);
	if (V == NULL)
		exit(1);
	root = root_node();
	for (i = 0; i < 20; i++) {
		snprintf(name, sizeof(name), "f%u", i);
		f = mkfile(root, name, 400000, i);
		P(f);
	}
	settle();
	for (i = 0; i < 20; i += 2) {
		snprintf(name, sizeof(name), "f%u", i);
		CHECK(vibefs_vfs_unlink(V, &ROOT, root, name, strlen(name)) ==
		    0);
	}
	settle();
	P(root);
	vibefs_vfs_drop(V);
	V = NULL;
	CHECK(labels_state(NULL, NULL) == VIBEFS_SB_DIRTY);

	/* What a forced mount finds. */
	CHECK(vmount(VIBEFS_MNT_FORCE) == 0);
	if (V == NULL)
		exit(1);
	free_counts(&ref);
	vibefs_vfs_drop(V);
	V = NULL;
	CHECK(labels_state(NULL, NULL) == VIBEFS_SB_DIRTY);

	CHECK(vmount(VIBEFS_MNT_RDONLY) == 0);
	if (V == NULL)
		exit(1);
	CHECK(remount(0, VIBEFS_MNT_FORCE) == 0);
	free_counts(&got);
	CHECK(got.as_free_blocks == ref.as_free_blocks);
	CHECK(got.as_free_inodes == ref.as_free_inodes);
	CHECK(remount(1, 0) == 0);
	check_labels_clean();
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	timg_close(&ti);
}

/* Deleted while open, closed while read-only, taken by the switch back. */
static void
test_orphans_at_switch(void)
{
	struct vibefs_alloc_stats st0, st1;
	struct vibefs_ic *root, *f, *keep;
	struct vibefs_vfile *of;

	new_image("rm-orphan", 1, 0);
	CHECK(vmount(0) == 0);
	if (V == NULL)
		exit(1);
	root = root_node();
	keep = mkfile(root, "keep", 1000, 7);
	settle();
	free_counts(&st0);
	f = mkfile(root, "gone", 1 * MIB, 6);
	CHECK(vibefs_vfs_open(V, &ROOT, f, VIBEFS_OPEN_READ, &of) == 0);
	CHECK(vibefs_vfs_unlink(V, &ROOT, root, "gone", 4) == 0);
	P(f);
	CHECK(remount(1, 0) == 0);
	/* The last use ends while read-only: the record stays on the disk. */
	CHECK(vibefs_vfs_close(V, of) == 0);
	CHECK(remount(0, 0) == 0);
	settle();
	free_counts(&st1);
	/* The blocks and the inode of the file are free again. */
	CHECK(st1.as_free_blocks + 16 >= st0.as_free_blocks);
	CHECK(st1.as_free_inodes == st0.as_free_inodes);
	CHECK(file_is(keep, 1000, 7));
	P(keep);
	P(root);
	CHECK(remount(1, 0) == 0);
	vunmount();
	timg_close(&ti);
}

/* The labels of the generation batch: ma_gen_batch is what the allocator keeps. */
static void
test_gen_batch(void)
{
	struct vibefs_ic *root, *f;
	struct vibefs_iattr a;
	struct vibefs_sb sb;
	uint64_t ceil = 0;
	uint32_t n;
	int l;

	t_gen_batch = 4;
	new_image("rm-genb", 1, 0);
	CHECK(vmount(0) == 0);
	vunmount();
	CHECK(vmount(VIBEFS_MNT_RDONLY) == 0);
	if (V == NULL)
		exit(1);
	CHECK(remount(0, 0) == 0);
	root = root_node();
	f = mkfile(root, "f", 10, 1);
	vibefs_ic_getattr(f, &a);
	settle();
	for (l = 0; l < 2; l++) {
		uint64_t c;

		CHECK(timg_label(ti.dev[0], l, &sb, NULL, &n) == VIBEFS_CHK_OK);
		c = vibefs_le64_get(&sb.sb_inode_gen);
		if (c > ceil)
			ceil = c;
	}
	/* The ceiling on the disk is a batch of 4 above the file, not 65536. */
	CHECK(ceil > a.ia_gen && ceil - a.ia_gen < 64);
	P(f);
	P(root);
	CHECK(remount(1, 0) == 0);
	vunmount();
	timg_close(&ti);
	t_gen_batch = 0;
}

/* A failure of a read-only mount is not recorded: it cannot happen there. */
static void
test_fail_in_ro(void)
{
	new_image("rm-failro", 1, 0);
	CHECK(vmount(VIBEFS_MNT_RDONLY) == 0);
	if (V == NULL)
		exit(1);
	vibefs_vfs_fail(V, EIO);
	CHECK(vibefs_vfs_failed(V) == 0);
	CHECK(vibefs_mount_failed(vibefs_vfs_mount_of(V)) == 0);
	CHECK(remount(0, 0) == 0);
	CHECK(!vibefs_vfs_rdonly(V));
	CHECK(remount(1, 0) == 0);
	vunmount();
	timg_close(&ti);
}

int
main(void)
{
	test_cycle();
	test_background();
	test_deleted_open();
	test_refusals();
	test_stop_to_ro();
	test_stop_to_rw();
	test_gate();
	test_threads();
	test_misc();
	test_gate_ops();
	test_gate_busy();
	test_once_to_ro();
	test_once_to_rw();
	test_thread_fail_to_rw();
	test_labels_changed();
	test_recount();
	test_orphans_at_switch();
	test_gen_batch();
	test_fail_in_ro();
	return TEST_DONE("test_remount");
}
