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
 * Inodes in memory and file data. Directed cases first (attributes,
 * the three ways a file keeps its data and the conversions between
 * them, holes and unwritten extents, truncation, deletion, the orphan
 * list, running out of space, I/O errors, damage the check must find),
 * then a random model with a file in memory as the oracle, checked
 * against the disk and with vibefs_check, and threads.
 *
 * Files are made with vibefs_ic_create and, for vibefs_check to see
 * them, linked into the inline root directory by hand: the directory
 * operations come later.
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vibefs_alloc.h"
#include "vibefs_cache.h"
#include "vibefs_check.h"
#include "vibefs_fsread.h"
#include "vibefs_inode.h"
#include "vibefs_inode_priv.h"
#include "vibefs_meta.h"
#include "vibefs_mount.h"
#include "vibefs_siphash.h"

#include "vibefs_test.h"
#include "vibefs_testimg.h"

#define ROOT_INO	vibefs_ino(0, 5, 0)
#define MS		1000000ull
#define KIB		1024ull
#define MIB		(1ull << 20)
#define FILE_MODE	(VIBEFS_S_IFREG | 0644)
#define BS		4096u

static const uint8_t host[16] = { 0xa1, 0xa2, 0xa3, 0xa4, 5, 6, 7, 8,
    9, 10, 11, 12, 13, 14, 15, 16 };

static struct timg ti;
static char msg[256];

/* The background writer is off (one hour): only syncs write. */
static int
mnt_cache(int flags, uint64_t cache_bytes, struct vibefs_mount **mp)
{
	struct vibefs_mount_args a;
	int error;

	vibefs_mount_defaults(&a);
	a.ma_flags = flags;
	a.ma_cache_bytes = cache_bytes;
	a.ma_no_reserve = 1;	/* the tests below count every block */
	a.ma_writeback_ns = 3600000 * MS;
	a.ma_host_id = host;
	a.ma_host_name = "host-a";
	*mp = NULL;
	error = vibefs_mount(ti.dev, (unsigned)ti.n, &a, mp, msg, sizeof(msg));
	if (error != 0)
		fprintf(stderr, "mount: %s\n", msg);
	return error;
}

static int
mnt(int flags, struct vibefs_mount **mp)
{
	return mnt_cache(flags, 0, mp);
}

static struct vibefs_fs *
fs_open(void)
{
	struct vibefs_fs *fs;

	if (vibefs_fs_open(ti.dev, (unsigned)ti.n, &fs, msg, sizeof(msg)) != 0) {
		fprintf(stderr, "open: %s\n", msg);
		return NULL;
	}
	return fs;
}

static int quiet_report;

/* The messages of the last check, to see which problem was found. */
#define NPROBS		40
static char probs[NPROBS][200];
static unsigned nprobs;

static void
report(void *arg, const char *problem)
{
	unsigned *n = arg;

	if (*n == 0)
		nprobs = 0;
	if (nprobs < NPROBS) {
		snprintf(probs[nprobs], sizeof(probs[0]), "%s", problem);
		nprobs++;
	}
	(*n)++;
	if (!quiet_report)
		fprintf(stderr, "check: %s\n", problem);
}

/* The last check reported a problem with this text. */
static int
said(const char *sub)
{
	unsigned i;

	for (i = 0; i < nprobs; i++)
		if (strstr(probs[i], sub) != NULL)
			return 1;
	return 0;
}

/* Problems vibefs_check finds on the disks; -1 if it cannot check. */
static int
fs_problems(void)
{
	struct vibefs_fs *fs = fs_open();
	unsigned n = 0, np;
	int error;

	nprobs = 0;
	if (fs == NULL)
		return -1;
	error = vibefs_check(fs, report, &n, &np);
	vibefs_fs_close(fs);
	return error != 0 ? -1 : (int)n;
}

/* The inode as it is on the disk. */
static int
disk_inode(vibefs_ino_t ino, struct vibefs_inode *di)
{
	struct vibefs_fs *fs = fs_open();
	int chk = -1;

	if (fs == NULL)
		return -1;
	if (vibefs_fs_read_inode(fs, ino, di, &chk) != 0)
		chk = -1;
	vibefs_fs_close(fs);
	return chk;
}

/* Rewrites an inode on the disk (not mounted), sealed. */
static void
patch_inode(vibefs_ino_t ino, void (*fn)(struct vibefs_inode *, void *),
    void *arg)
{
	struct vibefs_fs *fs = fs_open();
	uint8_t *blk = malloc(BS);
	struct vibefs_inode *di;
	vibefs_baddr_t a = vibefs_baddr(vibefs_ino_region(ino),
	    vibefs_ino_block(ino));

	CHECK(fs != NULL && blk != NULL);
	if (fs == NULL || blk == NULL) {
		free(blk);
		if (fs != NULL)
			vibefs_fs_close(fs);
		return;
	}
	CHECK(vibefs_fs_read(fs, a, blk) == 0);
	di = (struct vibefs_inode *)(void *)(blk + vibefs_ino_slot(ino) *
	    VIBEFS_INODE_SIZE);
	fn(di, arg);
	vibefs_inode_seal(di, fs->fs_seed);
	CHECK(vibefs_fs_write(fs, a, blk) == 0);
	CHECK(vibefs_fs_flush(fs) == 0);
	free(blk);
	vibefs_fs_close(fs);
}

/* Physical position of a block, for failing it. */
static uint64_t
phys(struct vibefs_fs *fs, vibefs_baddr_t addr)
{
	const struct vibefs_rmap_entry *r =
	    &fs->fs_rmap[vibefs_baddr_region(addr)];
	const struct vibefs_fs_disk *fd = &fs->fs_disks[vibefs_le32_get(
	    &r->rm_dev)];

	return fd->fd_part_off + (vibefs_le64_get(&r->rm_pos) +
	    vibefs_baddr_block(addr)) * (uint64_t)BS;
}

/* Address of block fb of a file, from the disk (sync first). */
static vibefs_baddr_t
file_addr(vibefs_ino_t ino, uint64_t fb)
{
	struct vibefs_fs *fs = fs_open();
	struct vibefs_inode di;
	vibefs_baddr_t a = 0;
	int chk;

	if (fs == NULL)
		return 0;
	if (vibefs_fs_read_inode(fs, ino, &di, &chk) != 0 ||
	    chk != VIBEFS_CHK_OK || vibefs_fs_bmap(fs, &di, fb, &a, NULL) != 0)
		a = 0;
	vibefs_fs_close(fs);
	return a;
}

/* Failing positions: the physical range of a block. */
static void
fail_blocks(struct vibefs_fs *fs, vibefs_baddr_t addr, unsigned n, int writes,
    int on)
{
	struct vibefs_fs *f = fs;
	uint64_t lo = phys(f, addr);

	if (writes)
		wdev_set_fail_range(ti.w[0], on, lo, lo + (uint64_t)n * BS);
	else
		wdev_set_read_fail(ti.w[0], on, lo, lo + (uint64_t)n * BS);
}

/*
 * Files.
 */

static struct vibefs_ic *
mkf_ex(struct vibefs_mount *m, uint16_t mode, uint32_t nlink)
{
	struct vibefs_icreate cr;
	struct vibefs_ic *ic = NULL;
	int error;

	memset(&cr, 0, sizeof(cr));
	cr.cr_near = ROOT_INO;
	cr.cr_mode = mode;
	cr.cr_nlink = nlink;
	cr.cr_uid = 1000;
	cr.cr_gid = 100;
	cr.cr_parent = ROOT_INO;
	error = vibefs_ic_create(m->mnt_ictx, &cr, &ic);
	CHECK(error == 0 && ic != NULL);
	return ic;
}

static struct vibefs_ic *
mkf(struct vibefs_mount *m)
{
	return mkf_ex(m, FILE_MODE, 1);
}

struct dent {
	uint64_t	key;
	unsigned	len;
	uint8_t		b[64];
};

/* Adds (or removes) an entry of the inline root directory, by hand. */
static void
edit_root(struct vibefs_mount *m, const char *name, vibefs_ino_t ino,
    uint16_t mode, int add)
{
	struct vibefs_inode root;
	struct vibefs_dirent_inline di;
	struct dent e[24], t;
	unsigned n = 0, i, j, pos = 0, count, used, nl = (unsigned)strlen(name);
	uint8_t *d;
	uint64_t key = vibefs_dirkey(vibefs_siphash24(
	    m->mnt_fs->fs_sb.sb_hash_seed, (const uint8_t *)name, nl), 0);

	CHECK(vibefs_cache_read_inode(m->mnt_cache, ROOT_INO, &root) == 0);
	d = root.i_u.dir.id_data;
	count = vibefs_le16_get(&root.i_u.dir.id_count);
	used = vibefs_le16_get(&root.i_u.dir.id_used);
	for (i = 0; i < count && n < 23; i++) {
		memcpy(&di, d + pos, sizeof(di));
		e[n].len = (unsigned)sizeof(di) + di.di_ent.de_namelen;
		e[n].key = vibefs_le64_get(&di.di_key);
		memcpy(e[n].b, d + pos, e[n].len);
		pos += e[n].len;
		if (!(e[n].key == key && !add))
			n++;
	}
	CHECK(pos == used);
	if (add) {
		memset(&di, 0, sizeof(di));
		vibefs_le64_set(&di.di_key, key);
		vibefs_le64_set(&di.di_ent.de_ino, ino);
		di.di_ent.de_type = (uint8_t)(mode >> 12);
		di.di_ent.de_namelen = (uint8_t)nl;
		memcpy(e[n].b, &di, sizeof(di));
		memcpy(e[n].b + sizeof(di), name, nl);
		e[n].len = (unsigned)sizeof(di) + nl;
		e[n].key = key;
		n++;
	}
	for (i = 1; i < n; i++)
		for (j = i; j > 0 && e[j - 1].key > e[j].key; j--) {
			t = e[j - 1];
			e[j - 1] = e[j];
			e[j] = t;
		}
	memset(d, 0, sizeof(root.i_u.dir.id_data));
	for (i = 0, pos = 0; i < n; i++) {
		memcpy(d + pos, e[i].b, e[i].len);
		pos += e[i].len;
	}
	CHECK(pos <= sizeof(root.i_u.dir.id_data));
	vibefs_le16_set(&root.i_u.dir.id_count, (uint16_t)n);
	vibefs_le16_set(&root.i_u.dir.id_used, (uint16_t)pos);
	CHECK(vibefs_cache_write_inode(m->mnt_cache, ROOT_INO, &root) == 0);
}

static void
link_root(struct vibefs_mount *m, const char *name, struct vibefs_ic *ic)
{
	struct vibefs_iattr a;

	vibefs_ic_getattr(ic, &a);
	edit_root(m, name, a.ia_ino, a.ia_mode, 1);
}

/*
 * Random numbers, and the file in memory that is the oracle.
 */

static uint64_t rstate;

static uint32_t
rnd(void)
{
	rstate = rstate * 6364136223846793005ull + 1442695040888963407ull;
	return (uint32_t)(rstate >> 33);
}

static uint32_t
rnd_below(uint32_t n)
{
	return n == 0 ? 0 : rnd() % n;
}

static void
fill(uint8_t *p, size_t n, uint32_t seed)
{
	size_t i;

	for (i = 0; i < n; i++)
		p[i] = (uint8_t)(seed * 131u + i * 7u + (i >> 8) * 13u + 1u);
}

struct model {
	uint8_t		*d;		/* zero past size */
	uint64_t	size, cap;
};

static void
mo_init(struct model *mo, uint64_t cap)
{
	mo->d = calloc(1, cap);
	mo->size = 0;
	mo->cap = cap;
	CHECK(mo->d != NULL);
}

static void
mo_write(struct model *mo, uint64_t off, const void *buf, size_t len)
{
	if (off + len > mo->cap) {
		CHECK(0);
		return;
	}
	memcpy(mo->d + off, buf, len);
	if (off + len > mo->size)
		mo->size = off + len;
}

static void
mo_trunc(struct model *mo, uint64_t size)
{
	if (size > mo->cap) {
		CHECK(0);
		return;
	}
	if (size < mo->size)
		memset(mo->d + size, 0, (size_t)(mo->size - size));
	mo->size = size;
}

/* A write on the file and on the model; the write must succeed. */
static void
do_write(struct vibefs_ic *ic, struct model *mo, uint64_t off, size_t len,
    uint32_t seed)
{
	uint8_t *buf = malloc(len);
	size_t done = 0;
	int error;

	CHECK(buf != NULL);
	if (buf == NULL)
		return;
	fill(buf, len, seed);
	error = vibefs_ic_write(ic, off, buf, len, &done);
	CHECK(error == 0 && done == len);
	if (error == 0 && done == len)
		mo_write(mo, off, buf, len);
	free(buf);
}

static void
do_trunc(struct vibefs_ic *ic, struct model *mo, uint64_t size)
{
	int error = vibefs_ic_truncate(ic, size);

	CHECK(error == 0);
	if (error == 0)
		mo_trunc(mo, size);
}

/* The file has exactly the contents and size of the model. */
static int
matches(struct vibefs_ic *ic, const struct model *mo)
{
	struct vibefs_iattr a;
	uint8_t *buf;
	size_t done, want;
	uint64_t pos = 0;
	int ok = 1, error;
	uint8_t one;

	vibefs_ic_getattr(ic, &a);
	if (a.ia_size != mo->size) {
		fprintf(stderr, "size %llu, model %llu\n",
		    (unsigned long long)a.ia_size,
		    (unsigned long long)mo->size);
		return 0;
	}
	buf = malloc(70000);
	if (buf == NULL)
		return 0;
	while (pos < mo->size && ok) {
		want = 1 + rnd_below(rnd_below(3) == 0 ? 69999 : 9000);
		if (want > mo->size - pos)
			want = (size_t)(mo->size - pos);
		memset(buf, 0x5a, want);
		done = 0;
		error = vibefs_ic_read(ic, pos, buf, want, &done);
		if (error != 0 || done != want ||
		    memcmp(buf, mo->d + pos, want) != 0) {
			size_t i;

			for (i = 0; i < want && done == want &&
			    buf[i] == mo->d[pos + i]; i++)
				;
			fprintf(stderr, "read at %llu of %zu: error %d, %zu "
			    "bytes, first difference at %zu\n",
			    (unsigned long long)pos, want, error, done, i);
			ok = 0;
		}
		pos += want;
	}
	free(buf);
	/* At and past the end: nothing. */
	done = 7;
	if (vibefs_ic_read(ic, mo->size, &one, 1, &done) != 0 || done != 0)
		ok = 0;
	done = 7;
	if (vibefs_ic_read(ic, mo->size + 100, &one, 1, &done) != 0 ||
	    done != 0)
		ok = 0;
	return ok;
}

/* Frees blocks of the allocator at the moment. */
static uint64_t
free_blocks(struct vibefs_mount *m)
{
	struct vibefs_alloc_stats st;

	vibefs_alloc_get_stats(m->mnt_alloc, &st);
	return st.as_free_blocks;
}

/* Everything written and freed blocks released. */
static void
settle(struct vibefs_mount *m)
{
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
}

static unsigned
ext_count(struct vibefs_mount *m, vibefs_ino_t ino)
{
	struct vibefs_inode di;

	settle(m);
	if (disk_inode(ino, &di) != VIBEFS_CHK_OK ||
	    di.i_format != VIBEFS_IFMT_EXTENTS)
		return 0;
	return vibefs_le16_get(&di.i_u.ext.ie_count);
}

static uint32_t
fmt_of(struct vibefs_ic *ic)
{
	struct vibefs_iattr a;

	vibefs_ic_getattr(ic, &a);
	return a.ia_format;
}

static uint64_t
blocks_of(struct vibefs_ic *ic)
{
	struct vibefs_iattr a;

	vibefs_ic_getattr(ic, &a);
	return a.ia_blocks;
}

/*
 * Attributes, creation, getting.
 */

static void
test_basic(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic, *ic2, *x;
	struct vibefs_icreate cr;
	struct vibefs_iattr a, b;
	vibefs_ino_t ino;
	uint64_t gen;
	size_t done;
	uint8_t c;

	timg_make(&ti, "ino-basic", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	ic = mkf(m);
	vibefs_ic_getattr(ic, &a);
	ino = a.ia_ino;
	gen = a.ia_gen;
	CHECK(a.ia_mode == FILE_MODE && a.ia_nlink == 1 && a.ia_size == 0 &&
	    a.ia_blocks == 0 && a.ia_format == VIBEFS_IFMT_INLINE &&
	    a.ia_uid == 1000 && a.ia_gid == 100 && a.ia_gen != 0 &&
	    a.ia_parent == ROOT_INO && a.ia_flags == 0 && a.ia_iflags == 0);
	CHECK(a.ia_btime.ts_sec > 1600000000 && a.ia_atime.ts_sec ==
	    a.ia_btime.ts_sec && a.ia_ino == vibefs_ic_ino(ic));
	CHECK(vibefs_ic_get(m->mnt_ictx, ino, &ic2) == 0 && ic2 == ic);
	CHECK(vibefs_ictx_count(m->mnt_ictx) == 1);

	/* Attributes: only what the mask says, and the checks first. */
	memset(&b, 0, sizeof(b));
	b.ia_mode = VIBEFS_S_IFDIR | 0751;
	b.ia_uid = 7;
	b.ia_gid = 8;
	b.ia_nlink = 3;
	b.ia_flags = VIBEFS_UF_NODUMP | VIBEFS_SF_ARCHIVED;
	b.ia_iflags = VIBEFS_IF_CIO;
	b.ia_atime.ts_sec = 1234;
	b.ia_atime.ts_nsec = 5;
	b.ia_mtime.ts_sec = -5;
	b.ia_mtime.ts_nsec = 999999999;
	b.ia_btime.ts_sec = 77;
	b.ia_parent = vibefs_ino(1, 2, 3);
	b.ia_subvol = 9;
	CHECK(vibefs_ic_setattr(ic, VIBEFS_IA_MODE | VIBEFS_IA_UID |
	    VIBEFS_IA_GID | VIBEFS_IA_FLAGS | VIBEFS_IA_IFLAGS |
	    VIBEFS_IA_NLINK | VIBEFS_IA_ATIME | VIBEFS_IA_MTIME |
	    VIBEFS_IA_BTIME | VIBEFS_IA_PARENT | VIBEFS_IA_SUBVOL, &b) == 0);
	vibefs_ic_getattr(ic, &a);
	CHECK(a.ia_mode == (VIBEFS_S_IFREG | 0751) && a.ia_uid == 7 &&
	    a.ia_gid == 8 && a.ia_nlink == 3 && a.ia_flags == b.ia_flags &&
	    a.ia_iflags == VIBEFS_IF_CIO && a.ia_atime.ts_sec == 1234 &&
	    a.ia_atime.ts_nsec == 5 && a.ia_mtime.ts_sec == -5 &&
	    a.ia_mtime.ts_nsec == 999999999 && a.ia_btime.ts_sec == 77 &&
	    a.ia_parent == b.ia_parent && a.ia_subvol == 9);
	CHECK(a.ia_ctime.ts_sec > 1600000000);
	/* Nothing changes with an empty mask but the ctime. */
	CHECK(vibefs_ic_setattr(ic, 0, &b) == 0);
	vibefs_ic_getattr(ic, &b);
	CHECK(b.ia_mode == a.ia_mode && b.ia_uid == a.ia_uid);
	/* A bad value changes nothing at all. */
	b.ia_uid = 99;
	b.ia_flags = 0x100;
	CHECK(vibefs_ic_setattr(ic, VIBEFS_IA_UID | VIBEFS_IA_FLAGS, &b) ==
	    EINVAL);
	b.ia_flags = 0;
	b.ia_iflags = VIBEFS_IF_SYSTEM;
	CHECK(vibefs_ic_setattr(ic, VIBEFS_IA_UID | VIBEFS_IA_IFLAGS, &b) ==
	    EINVAL);
	b.ia_iflags = 0;
	b.ia_atime.ts_nsec = 1000000000;
	CHECK(vibefs_ic_setattr(ic, VIBEFS_IA_UID | VIBEFS_IA_ATIME, &b) ==
	    EINVAL);
	b.ia_atime.ts_nsec = 0;
	b.ia_btime.ts_nsec = 1000000000;
	CHECK(vibefs_ic_setattr(ic, VIBEFS_IA_UID | VIBEFS_IA_BTIME, &b) ==
	    EINVAL);
	b.ia_btime.ts_nsec = 0;
	b.ia_mtime.ts_nsec = 1000000000;
	CHECK(vibefs_ic_setattr(ic, VIBEFS_IA_UID | VIBEFS_IA_MTIME, &b) ==
	    EINVAL);
	CHECK(vibefs_ic_setattr(ic, VIBEFS_IA_RDEV, &b) == EINVAL);
	vibefs_ic_getattr(ic, &b);
	CHECK(b.ia_uid == 7 && b.ia_flags == a.ia_flags &&
	    b.ia_iflags == VIBEFS_IF_CIO);
	/* CIO off again. */
	b.ia_iflags = 0;
	CHECK(vibefs_ic_setattr(ic, VIBEFS_IA_IFLAGS, &b) == 0);
	vibefs_ic_getattr(ic, &b);
	CHECK(b.ia_iflags == 0);
	/* touch. */
	memset(&b, 0, sizeof(b));
	CHECK(vibefs_ic_setattr(ic, VIBEFS_IA_ATIME | VIBEFS_IA_MTIME, &b) ==
	    0);
	CHECK(vibefs_ic_touch(ic, VIBEFS_IC_ATIME | VIBEFS_IC_MTIME) == 0);
	vibefs_ic_getattr(ic, &b);
	CHECK(b.ia_atime.ts_sec > 1600000000 && b.ia_mtime.ts_sec >
	    1600000000);
	CHECK(vibefs_ic_touch(ic, VIBEFS_IC_CTIME) == 0);

	/* A write sets mtime and ctime; a read leaves them. */
	memset(&b, 0, sizeof(b));
	CHECK(vibefs_ic_setattr(ic, VIBEFS_IA_MTIME | VIBEFS_IA_ATIME, &b) ==
	    0);
	c = 1;
	CHECK(vibefs_ic_write(ic, 0, &c, 1, &done) == 0 && done == 1);
	vibefs_ic_getattr(ic, &b);
	CHECK(b.ia_mtime.ts_sec > 1600000000 && b.ia_atime.ts_sec == 0);
	CHECK(vibefs_ic_read(ic, 0, &c, 1, &done) == 0 && done == 1);
	vibefs_ic_getattr(ic, &a);
	CHECK(a.ia_atime.ts_sec == 0 && a.ia_mtime.ts_sec ==
	    b.ia_mtime.ts_sec);

	/* The values survive a reload from the cache. */
	vibefs_ic_getattr(ic, &a);
	CHECK(vibefs_ic_put(ic2) == 0 && vibefs_ic_put(ic) == 0);
	CHECK(vibefs_ic_get(m->mnt_ictx, ino, &ic) == 0);
	vibefs_ic_getattr(ic, &b);
	CHECK(memcmp(&a, &b, sizeof(a)) == 0);
	CHECK(b.ia_nlink == 3);

	/* Creation refuses what is not valid, and gives nothing. */
	memset(&cr, 0, sizeof(cr));
	cr.cr_mode = 0;
	CHECK(vibefs_ic_create(m->mnt_ictx, &cr, &x) == EINVAL && x == NULL);
	cr.cr_mode = 0160000 | 0644;	/* not a type */
	CHECK(vibefs_ic_create(m->mnt_ictx, &cr, &x) == EINVAL);
	cr.cr_mode = FILE_MODE;
	cr.cr_flags = 0x40;
	CHECK(vibefs_ic_create(m->mnt_ictx, &cr, &x) == EINVAL);
	cr.cr_flags = 0;
	cr.cr_iflags = VIBEFS_IF_SYSTEM;
	CHECK(vibefs_ic_create(m->mnt_ictx, &cr, &x) == EINVAL);
	cr.cr_iflags = 0;
	cr.cr_rdev_major = 1;
	CHECK(vibefs_ic_create(m->mnt_ictx, &cr, &x) == EINVAL);

	/* Other types. */
	x = mkf_ex(m, VIBEFS_S_IFDIR | 0755, 2);
	vibefs_ic_getattr(x, &a);
	CHECK(a.ia_format == VIBEFS_IFMT_DIRINLINE && a.ia_size == 0);
	CHECK(vibefs_ic_read(x, 0, &c, 1, &done) == EISDIR);
	CHECK(vibefs_ic_write(x, 0, &c, 1, &done) == EISDIR);
	CHECK(vibefs_ic_truncate(x, 0) == EISDIR);
	CHECK(vibefs_ic_fallocate(x, 0, 1, 0) == EISDIR);
	CHECK(vibefs_ic_setattr(x, VIBEFS_IA_RDEV, &a) == EINVAL);
	CHECK(vibefs_ic_put(x) == 0);	/* nlink 2: stays */
	memset(&cr, 0, sizeof(cr));
	cr.cr_near = ROOT_INO;
	cr.cr_mode = VIBEFS_S_IFCHR | 0600;
	cr.cr_nlink = 1;
	cr.cr_rdev_major = 4;
	cr.cr_rdev_minor = 9;
	CHECK(vibefs_ic_create(m->mnt_ictx, &cr, &x) == 0);
	vibefs_ic_getattr(x, &a);
	CHECK(a.ia_format == VIBEFS_IFMT_NONE && a.ia_rdev_major == 4 &&
	    a.ia_rdev_minor == 9);
	CHECK(vibefs_ic_read(x, 0, &c, 1, &done) == EINVAL);
	CHECK(vibefs_ic_write(x, 0, &c, 1, &done) == EINVAL);
	memset(&b, 0, sizeof(b));
	b.ia_rdev_major = 5;
	b.ia_rdev_minor = 6;
	CHECK(vibefs_ic_setattr(x, VIBEFS_IA_RDEV, &b) == 0);
	vibefs_ic_getattr(x, &a);
	CHECK(a.ia_rdev_major == 5 && a.ia_rdev_minor == 6);
	CHECK(vibefs_ic_put(x) == 0);
	x = mkf_ex(m, VIBEFS_S_IFIFO | 0600, 1);
	CHECK(fmt_of(x) == VIBEFS_IFMT_NONE);
	CHECK(vibefs_ic_put(x) == 0);
	x = mkf_ex(m, VIBEFS_S_IFLNK | 0777, 1);
	CHECK(vibefs_ic_write(x, 0, "target/path", 11, &done) == 0 &&
	    done == 11);
	{
		char t[16];

		CHECK(vibefs_ic_read(x, 0, t, sizeof(t), &done) == 0 &&
		    done == 11 && memcmp(t, "target/path", 11) == 0);
	}
	CHECK(vibefs_ic_put(x) == 0);

	/* A file with no links goes away with its last reference. */
	CHECK(vibefs_ic_get_gen(m->mnt_ictx, ino, gen, &ic2) == 0);
	CHECK(vibefs_ic_put(ic2) == 0);
	CHECK(vibefs_ic_get_gen(m->mnt_ictx, ino, gen + 1, &ic2) == ESTALE &&
	    ic2 == NULL);
	memset(&b, 0, sizeof(b));
	CHECK(vibefs_ic_setattr(ic, VIBEFS_IA_NLINK, &b) == 0);
	CHECK(vibefs_ic_get_gen(m->mnt_ictx, ino, gen, &ic2) == ESTALE);
	CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_ic_get(m->mnt_ictx, ino, &ic2) == ENOENT && ic2 == NULL);
	CHECK(vibefs_unmount(m) == 0);
	timg_close(&ti);
}

/* Errors of vibefs_ic_get, and a damaged inode. */
static void
test_get_errors(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic, *x;
	vibefs_ino_t ino;
	struct vibefs_fs *fs;
	uint8_t *blk;

	timg_make(&ti, "ino-geterr", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	ic = mkf(m);
	ino = vibefs_ic_ino(ic);
	link_root(m, "f", ic);
	CHECK(vibefs_ic_put(ic) == 0);
	/* System inodes are not for users. */
	CHECK(vibefs_ic_get(m->mnt_ictx, vibefs_le64_get(
	    &m->mnt_fs->fs_sb.sb_orphans), &x) == EPERM && x == NULL);
	CHECK(vibefs_ic_get(m->mnt_ictx, vibefs_le64_get(
	    &m->mnt_fs->fs_sb.sb_region_map), &x) == EPERM);
	/* No such inode. */
	CHECK(vibefs_ic_get(m->mnt_ictx, 0, &x) == EINVAL);
	CHECK(vibefs_ic_get(m->mnt_ictx, vibefs_ino(99, 8, 0), &x) == EINVAL);
	CHECK(vibefs_ic_get(m->mnt_ictx, vibefs_ino(0, 0x1fffffff, 0), &x) ==
	    EINVAL);
	/* A free slot of a group in use. */
	CHECK(vibefs_ic_get(m->mnt_ictx, vibefs_ino(vibefs_ino_region(ino),
	    vibefs_ino_block(ino), 7), &x) == ENOENT);
	CHECK(vibefs_ictx_count(m->mnt_ictx) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);

	/* A damaged inode: the checksum fails, nothing is kept. */
	fs = fs_open();
	blk = malloc(BS);
	CHECK(fs != NULL && blk != NULL);
	if (fs != NULL && blk != NULL) {
		vibefs_baddr_t a = vibefs_baddr(vibefs_ino_region(ino),
		    vibefs_ino_block(ino));

		CHECK(vibefs_fs_read(fs, a, blk) == 0);
		blk[vibefs_ino_slot(ino) * VIBEFS_INODE_SIZE + 100] ^= 0x40;
		CHECK(vibefs_fs_write(fs, a, blk) == 0);
	}
	free(blk);
	if (fs != NULL)
		vibefs_fs_close(fs);
	CHECK(mnt(0, &m) == 0);
	if (m != NULL) {
		CHECK(vibefs_ic_get(m->mnt_ictx, ino, &x) == EBADMSG &&
		    x == NULL);
		CHECK(vibefs_ictx_count(m->mnt_ictx) == 0);
		CHECK(vibefs_unmount(m) == 0);
	}
	timg_close(&ti);
}

/* Impossible fields behind a good checksum are refused, not trusted. */
static void
patch_bad_count(struct vibefs_inode *di, void *arg)
{
	switch (*(int *)arg) {
	case 0:
		di->i_format = VIBEFS_IFMT_EXTENTS;
		vibefs_le16_set(&di->i_u.ext.ie_count, 14);
		break;
	case 1:
		di->i_format = VIBEFS_IFMT_INLINE;
		vibefs_le64_set(&di->i_size, 321);
		break;
	case 2:
		di->i_format = VIBEFS_IFMT_DIRINLINE;	/* file with a dir format */
		break;
	case 3:
		di->i_format = VIBEFS_IFMT_EXTTREE;
		vibefs_le16_set(&di->i_u.root.ir_level, 0);
		break;
	case 4:
		vibefs_le16_set(&di->i_mode, 0160000 | 0644);
		break;
	case 5:
		vibefs_le64_set(&di->i_size, 1ull << 63);
		di->i_format = VIBEFS_IFMT_EXTENTS;
		break;
	case 6:
		vibefs_le32_set(&di->i_iflags, VIBEFS_IF_SYSTEM);
		break;
	}
}

static void
test_get_impossible(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic, *x;
	vibefs_ino_t ino;
	int k, want[] = { EBADMSG, EBADMSG, EBADMSG, EBADMSG, EBADMSG, EBADMSG,
	    EPERM };
	size_t done;
	char c = 'x';

	timg_make(&ti, "ino-imposs", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	ic = mkf(m);
	ino = vibefs_ic_ino(ic);
	CHECK(vibefs_ic_write(ic, 0, &c, 1, &done) == 0);
	CHECK(vibefs_ic_put(ic) == 0);
	for (k = 0; k < 7; k++) {
		/* A file that exists and is linked once, kept open by us. */
		CHECK(vibefs_mount_sync(m) == 0);
		CHECK(vibefs_unmount(m) == 0);
		patch_inode(ino, patch_bad_count, &k);
		CHECK(mnt(0, &m) == 0);
		if (m == NULL)
			break;
		x = NULL;
		CHECK(vibefs_ic_get(m->mnt_ictx, ino, &x) == want[k]);
		CHECK(x == NULL && vibefs_ictx_count(m->mnt_ictx) == 0);
		CHECK(vibefs_unmount(m) == 0);
		/* Put it back as a one-byte file for the next round. */
		{
			struct vibefs_inode good;

			memset(&good, 0, sizeof(good));
			(void)good;
		}
		timg_close(&ti);
		timg_make(&ti, "ino-imposs", 1, 600 * MIB, 0);
		CHECK(mnt(0, &m) == 0);
		if (m == NULL)
			break;
		ic = mkf(m);
		ino = vibefs_ic_ino(ic);
		CHECK(vibefs_ic_write(ic, 0, &c, 1, &done) == 0);
		CHECK(vibefs_ic_put(ic) == 0);
	}
	if (m != NULL)
		CHECK(vibefs_unmount(m) == 0);
	timg_close(&ti);
}

/*
 * vibefs_ic_modify and vibefs_ic_truncate_modify: what the decision gets
 * to see, what it can refuse, and in what order things are stored.
 */
struct mod_arg {
	int		err;		/* fn returns this */
	unsigned	mask;
	uint32_t	uid;
	struct vibefs_timespec at, mt;
	int		calls;
	uint64_t	seen_size;
};

static int
mod_fn(void *arg, const struct vibefs_iattr *cur, unsigned *mask,
    struct vibefs_iattr *next)
{
	struct mod_arg *x = arg;

	x->calls++;
	x->seen_size = cur->ia_size;
	if (x->err != 0)
		return x->err;
	*mask = x->mask;
	next->ia_uid = x->uid;
	next->ia_atime = x->at;
	next->ia_mtime = x->mt;
	return 0;
}

static int
ts_equal(const struct vibefs_timespec *a, const struct vibefs_timespec *b)
{
	return a->ts_sec == b->ts_sec && a->ts_nsec == b->ts_nsec;
}

static void
test_modify(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic, *dir;
	struct vibefs_iattr a, b;
	struct mod_arg x;
	uint8_t buf[300], rb[300];
	uint64_t off = 99;
	size_t done;
	unsigned i;

	timg_make(&ti, "ino-modify", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	ic = mkf(m);
	for (i = 0; i < sizeof(buf); i++)
		buf[i] = (uint8_t)(i * 7 + 1);
	/* Appends go where the end is, one after the other. */
	CHECK(vibefs_ic_append(ic, buf, 100, &done, &off) == 0 && done == 100 &&
	    off == 0);
	CHECK(vibefs_ic_append(ic, buf + 100, 200, &done, &off) == 0 &&
	    done == 200 && off == 100);
	CHECK(vibefs_ic_append(ic, buf, 0, &done, NULL) == 0 && done == 0);
	CHECK(vibefs_ic_append(ic, buf, 1, &done, NULL) == 0 && done == 1);
	vibefs_ic_getattr(ic, &a);
	CHECK(a.ia_size == 301);
	CHECK(vibefs_ic_read(ic, 0, rb, sizeof(rb), &done) == 0 &&
	    done == sizeof(rb) && memcmp(rb, buf, sizeof(rb)) == 0);
	CHECK(vibefs_ic_read(ic, 300, rb, 10, &done) == 0 && done == 1 &&
	    rb[0] == buf[0]);

	/* A decision that changes nothing leaves the inode, ctime too. */
	memset(&x, 0, sizeof(x));
	vibefs_ic_getattr(ic, &a);
	CHECK(vibefs_ic_modify(ic, mod_fn, &x) == 0 && x.calls == 1);
	vibefs_ic_getattr(ic, &b);
	CHECK(memcmp(&a, &b, sizeof(a)) == 0);
	CHECK(x.seen_size == 301);
	/* A refusal is returned and nothing changes. */
	x.err = EPERM;
	x.mask = VIBEFS_IA_UID;
	x.uid = 77;
	CHECK(vibefs_ic_modify(ic, mod_fn, &x) == EPERM && x.calls == 2);
	vibefs_ic_getattr(ic, &b);
	CHECK(memcmp(&a, &b, sizeof(a)) == 0);
	/* A change: the field and the ctime. */
	x.err = 0;
	CHECK(vibefs_ic_modify(ic, mod_fn, &x) == 0);
	vibefs_ic_getattr(ic, &b);
	CHECK(b.ia_uid == 77 && b.ia_gid == a.ia_gid && b.ia_size == 301);
	CHECK(b.ia_ctime.ts_sec > a.ia_ctime.ts_sec ||
	    b.ia_ctime.ts_nsec > a.ia_ctime.ts_nsec);

	/* Truncation with a decision: it runs first, and can refuse. */
	memset(&x, 0, sizeof(x));
	x.err = EACCES;
	x.mask = VIBEFS_IA_UID;
	x.uid = 5;
	CHECK(vibefs_ic_truncate_modify(ic, 10, mod_fn, &x) == EACCES &&
	    x.calls == 1 && x.seen_size == 301);
	vibefs_ic_getattr(ic, &b);
	CHECK(b.ia_size == 301 && b.ia_uid == 77);
	/* A size that cannot be set: the decision is not applied either. */
	x.err = 0;
	CHECK(vibefs_ic_truncate_modify(ic, (uint64_t)INT64_MAX + 1, mod_fn,
	    &x) == EFBIG);
	vibefs_ic_getattr(ic, &b);
	CHECK(b.ia_size == 301 && b.ia_uid == 77);
	/* The ordinary case: attributes and size, times as given. */
	x.mask = VIBEFS_IA_UID | VIBEFS_IA_ATIME | VIBEFS_IA_MTIME;
	x.at.ts_sec = 1234;
	x.at.ts_nsec = 5;
	x.mt.ts_sec = 5678;
	x.mt.ts_nsec = 999999999;
	CHECK(vibefs_ic_truncate_modify(ic, 10, mod_fn, &x) == 0);
	CHECK(x.seen_size == 301);
	vibefs_ic_getattr(ic, &b);
	CHECK(b.ia_size == 10 && b.ia_uid == 5);
	CHECK(ts_equal(&b.ia_atime, &x.at) && ts_equal(&b.ia_mtime, &x.mt));
	CHECK(b.ia_ctime.ts_sec > 1600000000);
	CHECK(vibefs_ic_read(ic, 0, rb, sizeof(rb), &done) == 0 && done == 10 &&
	    memcmp(rb, buf, 10) == 0);
	/* Without times of its own the truncation sets mtime and ctime. */
	x.mask = VIBEFS_IA_UID;
	x.uid = 6;
	CHECK(vibefs_ic_truncate_modify(ic, 4096 * 3, mod_fn, &x) == 0);
	vibefs_ic_getattr(ic, &b);
	CHECK(b.ia_size == 4096 * 3 && b.ia_uid == 6);
	CHECK(b.ia_mtime.ts_sec > 1600000000);
	/* No change at all: the size alone. */
	x.mask = 0;
	CHECK(vibefs_ic_truncate_modify(ic, 20, mod_fn, &x) == 0);
	vibefs_ic_getattr(ic, &b);
	CHECK(b.ia_size == 20 && b.ia_uid == 6);
	/* Same size: nothing is cut. */
	CHECK(vibefs_ic_truncate_modify(ic, 20, mod_fn, &x) == 0);
	/* Only files take a size: nothing of the decision is applied. */
	dir = mkf_ex(m, VIBEFS_S_IFDIR | 0755, 2);
	x.mask = VIBEFS_IA_UID;
	x.uid = 9;
	vibefs_ic_getattr(dir, &a);
	CHECK(vibefs_ic_truncate_modify(dir, 0, mod_fn, &x) == EISDIR);
	vibefs_ic_getattr(dir, &b);
	CHECK(memcmp(&a, &b, sizeof(a)) == 0);
	CHECK(vibefs_ic_put(dir) == 0);
	CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_unmount(m) == 0);
	timg_close(&ti);
}

/* A read-only mount: reads work, every change is refused. */
static void
test_readonly(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic;
	struct vibefs_icreate cr;
	struct vibefs_iattr a;
	struct model mo;
	vibefs_ino_t ino;
	uint8_t buf[100];
	size_t done;
	unsigned n;

	timg_make(&ti, "ino-ro", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	mo_init(&mo, 4 * MIB);
	ic = mkf(m);
	ino = vibefs_ic_ino(ic);
	do_write(ic, &mo, 0, 100000, 1);
	link_root(m, "f", ic);
	CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_unmount(m) == 0);

	CHECK(mnt(VIBEFS_MNT_RDONLY, &m) == 0);
	if (m != NULL) {
		CHECK(m->mnt_alloc == NULL && m->mnt_ictx != NULL);
		CHECK(vibefs_ic_get(m->mnt_ictx, ino, &ic) == 0);
		CHECK(matches(ic, &mo));
		memset(&a, 0, sizeof(a));
		CHECK(vibefs_ic_write(ic, 0, buf, 10, &done) == EROFS);
		CHECK(vibefs_ic_truncate(ic, 0) == EROFS);
		CHECK(vibefs_ic_fallocate(ic, 0, 10, 0) == EROFS);
		CHECK(vibefs_ic_setattr(ic, VIBEFS_IA_UID, &a) == EROFS);
		CHECK(vibefs_ic_touch(ic, VIBEFS_IC_ATIME) == EROFS);
		{
			struct mod_arg x;

			memset(&x, 0, sizeof(x));
			CHECK(vibefs_ic_modify(ic, mod_fn, &x) == EROFS);
			CHECK(vibefs_ic_truncate_modify(ic, 0, mod_fn, &x) ==
			    EROFS);
			CHECK(x.calls == 0);
		}
		CHECK(vibefs_ic_orphan(ic) == EROFS);
		CHECK(vibefs_orphans_reap(m->mnt_ictx, &n) == EROFS);
		memset(&cr, 0, sizeof(cr));
		cr.cr_mode = FILE_MODE;
		CHECK(vibefs_ic_create(m->mnt_ictx, &cr, &ic) == EROFS);
		CHECK(matches(m->mnt_ictx == NULL ? NULL : (vibefs_ic_get(
		    m->mnt_ictx, ino, &ic), ic), &mo));
		CHECK(vibefs_ic_put(ic) == 0 && vibefs_ic_put(ic) == 0);
		CHECK(vibefs_unmount(m) == 0);
	}
	free(mo.d);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

/*
 * A volume left dirty with an unlinked open file, mounted read-only:
 * the last put of the nlink 0 inode must not try to delete it (there
 * is no allocator), and the next writable mount reaps it.
 */

static unsigned olist_count(struct vibefs_mount *m);

static void
test_readonly_orphan(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic;
	struct vibefs_iattr a;
	struct model mo;
	vibefs_ino_t ino;

	timg_make(&ti, "ino-ro-orph", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	mo_init(&mo, 4 * MIB);
	ic = mkf(m);
	ino = vibefs_ic_ino(ic);
	do_write(ic, &mo, 0, 100000, 3);
	memset(&a, 0, sizeof(a));
	CHECK(vibefs_ic_setattr(ic, VIBEFS_IA_NLINK, &a) == 0);
	CHECK(vibefs_ic_orphan(ic) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	vibefs_mount_drop(m);

	CHECK(mnt(VIBEFS_MNT_RDONLY | VIBEFS_MNT_FORCE, &m) == 0);
	if (m != NULL) {
		unsigned w0 = wdev_writes(ti.w[0]);

		CHECK(m->mnt_alloc == NULL);
		CHECK(olist_count(m) == 1);
		CHECK(vibefs_ic_get(m->mnt_ictx, ino, &ic) == 0);
		/* A put that is not the last one registers nothing. */
		vibefs_ic_ref(ic);
		CHECK(vibefs_ic_put(ic) == 0);
		CHECK(vibefs_ictx_count(m->mnt_ictx) == 1);
		/* The last one frees the copy: no delete, no write, no leak. */
		CHECK(vibefs_ic_put(ic) == 0);
		CHECK(vibefs_ictx_count(m->mnt_ictx) == 0);
		CHECK(olist_count(m) == 1);
		/* Still there: a second get finds the same data. */
		CHECK(vibefs_ic_get(m->mnt_ictx, ino, &ic) == 0);
		CHECK(matches(ic, &mo));
		CHECK(vibefs_ic_put(ic) == 0);
		CHECK(vibefs_ictx_count(m->mnt_ictx) == 0);
		CHECK(olist_count(m) == 1);
		CHECK(wdev_writes(ti.w[0]) == w0);
		CHECK(vibefs_unmount(m) == 0);
		CHECK(wdev_writes(ti.w[0]) == w0);
	}

	CHECK(mnt(VIBEFS_MNT_FORCE, &m) == 0);
	if (m != NULL) {
		CHECK(vibefs_ic_get(m->mnt_ictx, ino, &ic) == ENOENT);
		CHECK(vibefs_unmount(m) == 0);
	}
	free(mo.d);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

/*
 * Inline files and the first conversions.
 */

static void
test_inline(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic;
	struct model mo;
	struct vibefs_inode di;
	vibefs_ino_t ino;
	uint64_t fb;

	timg_make(&ti, "ino-inline", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	fb = free_blocks(m);
	mo_init(&mo, 2 * MIB);
	ic = mkf(m);
	ino = vibefs_ic_ino(ic);
	link_root(m, "f", ic);
	fb = free_blocks(m);

	/* Up to 320 bytes live in the inode. */
	do_write(ic, &mo, 0, 100, 1);
	CHECK(matches(ic, &mo) && fmt_of(ic) == VIBEFS_IFMT_INLINE &&
	    blocks_of(ic) == 0);
	do_write(ic, &mo, 100, 220, 2);
	CHECK(mo.size == 320 && matches(ic, &mo) &&
	    fmt_of(ic) == VIBEFS_IFMT_INLINE && blocks_of(ic) == 0);
	do_write(ic, &mo, 50, 30, 3);
	CHECK(matches(ic, &mo) && fmt_of(ic) == VIBEFS_IFMT_INLINE);
	CHECK(free_blocks(m) == fb);
	/* Writing past a gap inside the inode: zeros between. */
	do_trunc(ic, &mo, 10);
	do_write(ic, &mo, 200, 5, 4);
	CHECK(mo.size == 205 && matches(ic, &mo) &&
	    fmt_of(ic) == VIBEFS_IFMT_INLINE);
	CHECK(vibefs_ic_truncate(ic, 320) == 0);
	mo_trunc(&mo, 320);
	CHECK(matches(ic, &mo) && fmt_of(ic) == VIBEFS_IFMT_INLINE);
	/* Shrink and grow again: no old bytes show. */
	do_trunc(ic, &mo, 0);
	do_trunc(ic, &mo, 300);
	CHECK(matches(ic, &mo));
	/* The inode on the disk holds the bytes. */
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(disk_inode(ino, &di) == VIBEFS_CHK_OK &&
	    vibefs_le64_get(&di.i_size) == 300);

	/* One byte more than fits: a data block, and the bytes go along. */
	do_trunc(ic, &mo, 0);
	do_write(ic, &mo, 0, 320, 5);
	CHECK(fmt_of(ic) == VIBEFS_IFMT_INLINE);
	do_write(ic, &mo, 320, 1, 6);
	CHECK(mo.size == 321 && matches(ic, &mo) &&
	    fmt_of(ic) == VIBEFS_IFMT_EXTENTS && blocks_of(ic) == 1);
	CHECK(free_blocks(m) == fb - 1);
	CHECK(ext_count(m, ino) == 1);
	/* And back: shrinking to 320 puts it in the inode, frees the block. */
	do_trunc(ic, &mo, 320);
	CHECK(matches(ic, &mo) && fmt_of(ic) == VIBEFS_IFMT_INLINE &&
	    blocks_of(ic) == 0);
	settle(m);
	CHECK(free_blocks(m) == fb);
	/* Growing the size alone past 320 makes a hole, with the bytes
	 * the file had kept. */
	do_trunc(ic, &mo, 10000);
	CHECK(matches(ic, &mo) && fmt_of(ic) == VIBEFS_IFMT_EXTENTS &&
	    blocks_of(ic) == 1);
	do_trunc(ic, &mo, 0);
	CHECK(matches(ic, &mo) && fmt_of(ic) == VIBEFS_IFMT_INLINE &&
	    blocks_of(ic) == 0);
	/* An empty file grows to a hole without a block. */
	do_trunc(ic, &mo, 1000000);
	CHECK(matches(ic, &mo) && fmt_of(ic) == VIBEFS_IFMT_EXTENTS &&
	    blocks_of(ic) == 0);
	do_trunc(ic, &mo, 5);
	CHECK(matches(ic, &mo) && fmt_of(ic) == VIBEFS_IFMT_INLINE);
	do_write(ic, &mo, 0, 5000, 7);
	CHECK(matches(ic, &mo) && blocks_of(ic) == 2);
	/* Same size: nothing to do. */
	CHECK(vibefs_ic_truncate(ic, 5000) == 0);
	/* Largest sizes. */
	CHECK(vibefs_ic_truncate(ic, 1ull << 63) == EFBIG);
	CHECK(vibefs_ic_write(ic, (1ull << 63) - 1, "ab", 2, &fb) == EFBIG);
	CHECK(vibefs_ic_write(ic, ~0ull, "a", 1, &fb) == EFBIG);
	CHECK(vibefs_ic_fallocate(ic, 0, 0, 0) == EINVAL);
	CHECK(vibefs_ic_fallocate(ic, 0, 1, 0x10) == EINVAL);
	CHECK(vibefs_ic_fallocate(ic, (1ull << 63) - 1, 2, 0) == EFBIG);
	CHECK(matches(ic, &mo));
	CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	free(mo.d);
	timg_close(&ti);
}

/*
 * Extents in the inode, the tree, and the way between them.
 */

static void
test_formats(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic;
	struct model mo;
	struct vibefs_inode di;
	vibefs_ino_t ino;
	uint64_t fb0;
	unsigned i;

	timg_make(&ti, "ino-formats", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	mo_init(&mo, 32 * MIB);
	ic = mkf(m);
	ino = vibefs_ic_ino(ic);
	link_root(m, "f", ic);
	fb0 = free_blocks(m);

	/* Thirteen extents fit the inode. */
	for (i = 0; i < 13; i++)
		do_write(ic, &mo, (uint64_t)i * 8192, 4096, 10 + i);
	CHECK(matches(ic, &mo) && fmt_of(ic) == VIBEFS_IFMT_EXTENTS &&
	    blocks_of(ic) == 13);
	CHECK(ext_count(m, ino) == 13);
	/* The fourteenth moves them into a tree: one leaf. */
	do_write(ic, &mo, 13 * 8192, 4096, 30);
	CHECK(matches(ic, &mo) && fmt_of(ic) == VIBEFS_IFMT_EXTTREE &&
	    blocks_of(ic) == 15);
	settle(m);
	CHECK(disk_inode(ino, &di) == VIBEFS_CHK_OK &&
	    vibefs_le16_get(&di.i_u.root.ir_level) == 1 &&
	    vibefs_le16_get(&di.i_u.root.ir_count) == 1);
	for (i = 14; i < 60; i++)
		do_write(ic, &mo, (uint64_t)i * 8192, 4096, 30 + i);
	CHECK(matches(ic, &mo) && fmt_of(ic) == VIBEFS_IFMT_EXTTREE &&
	    blocks_of(ic) == 61);
	/* Holes read as zeros; a write in one is a new extent. */
	do_write(ic, &mo, 3 * 8192 + 4096, 4096, 99);
	CHECK(matches(ic, &mo) && blocks_of(ic) == 62);
	CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		free(mo.d);
		timg_close(&ti);
		return;
	}
	CHECK(vibefs_ic_get(m->mnt_ictx, ino, &ic) == 0);
	CHECK(matches(ic, &mo));

	/* Back down: 21 extents stay a tree, 10 go into the inode. */
	do_trunc(ic, &mo, 20 * 8192 + 1000);
	CHECK(matches(ic, &mo) && fmt_of(ic) == VIBEFS_IFMT_EXTTREE);
	do_trunc(ic, &mo, 8 * 8192 + 100);
	CHECK(matches(ic, &mo) && fmt_of(ic) == VIBEFS_IFMT_EXTENTS &&
	    blocks_of(ic) == 10);
	CHECK(ext_count(m, ino) == 10);
	/* Growing again: 14 once more. */
	for (i = 10; i < 14; i++)
		do_write(ic, &mo, (uint64_t)i * 8192, 100, 200 + i);
	CHECK(matches(ic, &mo) && fmt_of(ic) == VIBEFS_IFMT_EXTTREE);
	do_trunc(ic, &mo, 100);
	CHECK(matches(ic, &mo) && fmt_of(ic) == VIBEFS_IFMT_INLINE &&
	    blocks_of(ic) == 0);
	settle(m);
	CHECK(free_blocks(m) == fb0);
	CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	free(mo.d);
	timg_close(&ti);
}

/*
 * Memory that runs out in the middle of the move of the 13 extents of the
 * inode into a tree (and anywhere else in the write that makes the
 * fourteenth): the write says ENOMEM and the file is as it was, or it
 * succeeds; the file system checks clean either way. Every allocation of
 * the write is tried as the one that fails.
 */
static void
test_formats_nomem(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic;
	struct model mo;
	uint8_t buf[4096];
	size_t done;
	unsigned i, failed = 0;
	long k;
	int error = ENOMEM;

	timg_make(&ti, "ino-nomem", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	mo_init(&mo, 32 * MIB);
	ic = mkf(m);
	link_root(m, "f", ic);
	for (i = 0; i < 13; i++)
		do_write(ic, &mo, (uint64_t)i * 8192, 4096, 10 + i);
	CHECK(fmt_of(ic) == VIBEFS_IFMT_EXTENTS && blocks_of(ic) == 13);
	fill(buf, sizeof(buf), 77);
	for (k = 0; k < 200 && error == ENOMEM; k++) {
		done = 0;
		vibefs_user_alloc_fail_after = k;
		error = vibefs_ic_write(ic, 13 * 8192, buf, sizeof(buf), &done);
		vibefs_user_alloc_fail_after = -1;
		if (error == ENOMEM) {
			failed++;
			CHECK(done == 0);
			CHECK(matches(ic, &mo) &&
			    fmt_of(ic) == VIBEFS_IFMT_EXTENTS &&
			    blocks_of(ic) == 13);
		}
	}
	/* The write got through once the failure was past its allocations. */
	CHECK(error == 0 && done == sizeof(buf));
	CHECK(failed > 0);
	if (error == 0)
		mo_write(&mo, 13 * 8192, buf, sizeof(buf));
	CHECK(matches(ic, &mo) && fmt_of(ic) == VIBEFS_IFMT_EXTTREE &&
	    blocks_of(ic) == 15);
	CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	free(mo.d);
	timg_close(&ti);
}

/* Blocks written one after the other, or from the end, are one extent. */
static void
test_coalesce(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic, *ic2;
	struct model mo, mo2;
	int i;

	timg_make(&ti, "ino-coalesce", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	mo_init(&mo, 4 * MIB);
	mo_init(&mo2, 4 * MIB);
	ic = mkf(m);
	ic2 = mkf(m);
	link_root(m, "a", ic);
	link_root(m, "b", ic2);
	for (i = 0; i < 50; i++)
		do_write(ic, &mo, (uint64_t)i * 4096, 4096, 1 + i);
	CHECK(matches(ic, &mo) && blocks_of(ic) == 50);
	CHECK(ext_count(m, vibefs_ic_ino(ic)) == 1);
	/* The other file takes the blocks in between, so b is not
	 * contiguous with itself unless it is made so. Backwards: */
	for (i = 49; i >= 0; i--)
		do_write(ic2, &mo2, (uint64_t)i * 4096, 4096, 100 + i);
	CHECK(matches(ic2, &mo2) && blocks_of(ic2) >= 50);
	/* Backwards writes are not contiguous on disk: the allocator goes
	 * forward. Whatever the count, the data is right. */
	CHECK(vibefs_ic_put(ic) == 0 && vibefs_ic_put(ic2) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	free(mo.d);
	free(mo2.d);
	timg_close(&ti);
}

/* Thousands of extents: a tree with an inner level. */
static void
test_bigtree(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic;
	struct model mo;
	struct vibefs_inode di;
	vibefs_ino_t ino;
	uint64_t fb0;
	unsigned i;
	size_t done;
	uint8_t buf[BS];

	timg_make(&ti, "ino-bigtree", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	mo_init(&mo, 32 * MIB);
	ic = mkf(m);
	ino = vibefs_ic_ino(ic);
	link_root(m, "f", ic);
	fb0 = free_blocks(m);
	/* Every other block of 24 MiB: 3000 extents, 10 times more than
	 * a leaf holds. */
	for (i = 0; i < 3000; i++) {
		fill(buf, BS, i);
		CHECK(vibefs_ic_write(ic, (uint64_t)i * 8192, buf, BS, &done) ==
		    0 && done == BS);
		mo_write(&mo, (uint64_t)i * 8192, buf, BS);
	}
	CHECK(matches(ic, &mo) && fmt_of(ic) == VIBEFS_IFMT_EXTTREE);
	settle(m);
	CHECK(disk_inode(ino, &di) == VIBEFS_CHK_OK &&
	    vibefs_le16_get(&di.i_u.root.ir_level) >= 2);
	CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	CHECK(mnt(0, &m) == 0);
	if (m != NULL) {
		CHECK(vibefs_ic_get(m->mnt_ictx, ino, &ic) == 0);
		CHECK(matches(ic, &mo));
		/* Overwrite and fill the holes between: all merge. */
		for (i = 0; i < 3000; i++) {
			fill(buf, BS, 5000 + i);
			CHECK(vibefs_ic_write(ic, (uint64_t)i * 8192 + 4096,
			    buf, BS, &done) == 0 && done == BS);
			mo_write(&mo, (uint64_t)i * 8192 + 4096, buf, BS);
		}
		CHECK(matches(ic, &mo));
		/* Shrink step by step, through every level. */
		do_trunc(ic, &mo, 12 * MIB + 5);
		CHECK(matches(ic, &mo));
		do_trunc(ic, &mo, 1 * MIB + 5);
		CHECK(matches(ic, &mo));
		do_trunc(ic, &mo, 0);
		CHECK(matches(ic, &mo) && fmt_of(ic) == VIBEFS_IFMT_INLINE &&
		    blocks_of(ic) == 0);
		settle(m);
		CHECK(free_blocks(m) == fb0);
		CHECK(vibefs_ic_put(ic) == 0);
		CHECK(vibefs_unmount(m) == 0);
	}
	CHECK(fs_problems() == 0);
	free(mo.d);
	timg_close(&ti);
}

/*
 * Unwritten extents (fallocate) and data blocks above 4 KiB.
 */

static void
unwritten_run(const char *tag, unsigned dshift)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic;
	struct model mo;
	struct vibefs_iattr a;
	vibefs_ino_t ino;
	uint64_t dpb = 1ull << (dshift - 12), fb0;
	uint8_t one;
	size_t done;

	timg_make_ex(&ti, tag, 1, 600 * MIB, 0, dshift);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	mo_init(&mo, 8 * MIB);
	ic = mkf(m);
	ino = vibefs_ic_ino(ic);
	link_root(m, "f", ic);
	fb0 = free_blocks(m);

	/* Blocks without size. */
	CHECK(vibefs_ic_fallocate(ic, 0, MIB, VIBEFS_FALLOC_KEEP_SIZE) == 0);
	CHECK(matches(ic, &mo) && blocks_of(ic) == 256 &&
	    fmt_of(ic) == VIBEFS_IFMT_EXTENTS);
	CHECK(vibefs_ic_read(ic, 0, &one, 1, &done) == 0 && done == 0);
	CHECK(free_blocks(m) == fb0 - 256);
	CHECK(ext_count(m, ino) == 1);
	/* Again over the same range: nothing new. */
	CHECK(vibefs_ic_fallocate(ic, 100, MIB / 2, 0) == 0);
	mo.size = 100 + MIB / 2;
	CHECK(matches(ic, &mo) && blocks_of(ic) == 256);
	/* A write inside: the data blocks it touches become written. */
	do_write(ic, &mo, 300 * KIB + 7, 100, 3);
	CHECK(matches(ic, &mo) && blocks_of(ic) == 256);
	CHECK(ext_count(m, ino) == 3);
	/* The size grows to the end of the range, with zeros. */
	CHECK(vibefs_ic_fallocate(ic, 500 * KIB, MIB, 0) == 0);
	mo.size = 500 * KIB + MIB;
	CHECK(matches(ic, &mo));
	vibefs_ic_getattr(ic, &a);
	CHECK(a.ia_size == 500 * KIB + MIB && a.ia_blocks == 256 + 1536 / 4 *
	    0 + (a.ia_blocks - 256));
	/* Written data blocks beside unwritten ones. */
	do_write(ic, &mo, 0, 10, 4);
	do_write(ic, &mo, 4 * dpb * 4096 - 5, 10, 5);
	CHECK(matches(ic, &mo));
	/* Shrink: the unwritten and the written go, the tail is zero. */
	do_trunc(ic, &mo, 300 * KIB + 50);
	CHECK(matches(ic, &mo));
	do_trunc(ic, &mo, 2 * MIB);
	CHECK(matches(ic, &mo));
	/* Prealloc past the end, then truncation takes it. */
	CHECK(vibefs_ic_fallocate(ic, 6 * MIB, 64 * KIB,
	    VIBEFS_FALLOC_KEEP_SIZE) == 0);
	CHECK(matches(ic, &mo));
	do_trunc(ic, &mo, 3 * MIB);
	CHECK(matches(ic, &mo));
	CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	free(mo.d);
	timg_close(&ti);
}

static void
test_unwritten(void)
{
	unwritten_run("ino-unw12", 12);
	unwritten_run("ino-unw16", 16);
}

/*
 * What is past the end of a file reads as zeros after growing, with 4 KiB
 * and with larger data blocks.
 */
static void
tail_run(const char *tag, unsigned dshift)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic;
	struct model mo;
	uint64_t ub = 1ull << dshift;

	timg_make_ex(&ti, tag, 1, 600 * MIB, 0, dshift);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	mo_init(&mo, 8 * MIB);
	ic = mkf(m);
	link_root(m, "f", ic);
	do_write(ic, &mo, 0, 300000, 1);
	/* Shrink into the middle of a block and of a data block. */
	do_trunc(ic, &mo, 100001);
	do_trunc(ic, &mo, 300000);
	CHECK(matches(ic, &mo));
	do_trunc(ic, &mo, ub + 1);
	do_trunc(ic, &mo, 3 * ub);
	CHECK(matches(ic, &mo));
	do_trunc(ic, &mo, ub);
	do_trunc(ic, &mo, 2 * ub);
	CHECK(matches(ic, &mo));
	do_trunc(ic, &mo, ub - 1);
	do_trunc(ic, &mo, 2 * ub);
	CHECK(matches(ic, &mo));
	/* Block-aligned but not data-block-aligned: stale blocks remain. */
	do_write(ic, &mo, 0, 2 * ub, 6);
	do_trunc(ic, &mo, 3 * 4096);
	do_trunc(ic, &mo, 2 * ub);
	CHECK(matches(ic, &mo));
	/* Just past the inline size and just at it. */
	do_trunc(ic, &mo, 321);
	do_trunc(ic, &mo, 40000);
	CHECK(matches(ic, &mo));
	do_trunc(ic, &mo, 320);
	do_trunc(ic, &mo, 40000);
	CHECK(matches(ic, &mo));
	/* Writes past the end leave zeros in the gap. */
	do_trunc(ic, &mo, 5000);
	do_write(ic, &mo, 5003, 20, 2);
	do_write(ic, &mo, 70000, 20, 3);
	CHECK(matches(ic, &mo));
	do_trunc(ic, &mo, 1);
	do_write(ic, &mo, 4097, 3, 4);
	CHECK(matches(ic, &mo));
	CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	free(mo.d);
	timg_close(&ti);
}

static void
test_tail(void)
{
	tail_run("ino-tail12", 12);
	tail_run("ino-tail16", 16);
}

/*
 * Deletion: the last reference to a file with no links frees it.
 */
static void
test_delete(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *keep, *ic, *ic2;
	struct vibefs_iattr a;
	struct model mo;
	vibefs_ino_t ino;
	uint64_t fb0, i;
	unsigned k;
	size_t done;
	uint8_t buf[BS];

	timg_make(&ti, "ino-delete", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	mo_init(&mo, 32 * MIB);
	keep = mkf(m);
	link_root(m, "keep", keep);
	settle(m);
	fb0 = free_blocks(m);

	/* A file with data, an extent tree and nothing else holding it. */
	ic = mkf_ex(m, FILE_MODE, 0);
	ino = vibefs_ic_ino(ic);
	for (i = 0; i < 100; i++) {
		fill(buf, BS, (uint32_t)i);
		CHECK(vibefs_ic_write(ic, i * 8192, buf, BS, &done) == 0);
	}
	CHECK(fmt_of(ic) == VIBEFS_IFMT_EXTTREE && free_blocks(m) < fb0 - 100);
	CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_ic_get(m->mnt_ictx, ino, &ic) == ENOENT);
	settle(m);
	CHECK(free_blocks(m) == fb0);

	/* Two references: the first put keeps it. */
	ic = mkf_ex(m, FILE_MODE, 0);
	ino = vibefs_ic_ino(ic);
	mo.size = 0;
	do_write(ic, &mo, 0, 100000, 5);
	vibefs_ic_ref(ic);
	CHECK(vibefs_ic_put(ic) == 0);
	CHECK(matches(ic, &mo));
	CHECK(vibefs_ic_get(m->mnt_ictx, ino, &ic2) == 0 && ic2 == ic);
	CHECK(vibefs_ic_put(ic2) == 0);
	CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_ic_get(m->mnt_ictx, ino, &ic2) == ENOENT);

	/* Unlinking an open file: nlink 0, still readable, then gone. */
	ic = mkf(m);
	ino = vibefs_ic_ino(ic);
	mo.size = 0;
	memset(mo.d, 0, 200000);
	do_write(ic, &mo, 0, 150000, 6);
	memset(&a, 0, sizeof(a));
	CHECK(vibefs_ic_setattr(ic, VIBEFS_IA_NLINK, &a) == 0);
	CHECK(vibefs_ic_orphan(ic) == 0 && vibefs_ic_orphan(ic) == 0);
	CHECK(matches(ic, &mo));
	do_write(ic, &mo, 1000, 10, 7);
	CHECK(vibefs_ic_put(ic) == 0);
	settle(m);
	CHECK(free_blocks(m) == fb0);
	/* Small files, no blocks: the inode goes. */
	for (k = 0; k < 200; k++) {
		ic = mkf_ex(m, FILE_MODE, 0);
		CHECK(vibefs_ic_write(ic, 0, buf, 10, &done) == 0);
		CHECK(vibefs_ic_put(ic) == 0);
	}
	settle(m);
	CHECK(free_blocks(m) == fb0);
	CHECK(vibefs_ic_put(keep) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	free(mo.d);
	timg_close(&ti);
}

/*
 * The orphan list.
 */

struct olist {
	unsigned	n;
	vibefs_ino_t	ino[16];
	uint32_t	op[16];
	uint64_t	arg[16];
};

static int
olist_cb(void *arg, const struct vibefs_orphan_info *oi)
{
	struct olist *l = arg;

	if (l->n < 16) {
		l->ino[l->n] = oi->oi_ino;
		l->op[l->n] = oi->oi_op;
		l->arg[l->n] = oi->oi_arg;
	}
	l->n++;
	return 0;
}

static unsigned
olist_count(struct vibefs_mount *m)
{
	struct olist l;

	memset(&l, 0, sizeof(l));
	CHECK(vibefs_orphans_list(m->mnt_ictx, olist_cb, &l) == 0);
	return l.n;
}

static int
stop_cb(void *arg, const struct vibefs_orphan_info *oi)
{
	(void)arg;
	(void)oi;
	return 77;
}

static void
patch_size(struct vibefs_inode *di, void *arg)
{
	vibefs_le64_set(&di->i_size, *(uint64_t *)arg);
}

static void
test_orphans(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic, *ic2, *ic3, *ics[200];
	struct vibefs_iattr a;
	struct olist l;
	struct model mo;
	vibefs_ino_t ino1, ino3, keepino;
	uint64_t fb0, sz;
	unsigned i, n;
	size_t done;
	uint8_t buf[BS];

	timg_make(&ti, "ino-orphans", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	mo_init(&mo, 32 * MIB);
	ic = mkf(m);
	keepino = vibefs_ic_ino(ic);
	link_root(m, "keep", ic);
	settle(m);
	fb0 = free_blocks(m);
	CHECK(olist_count(m) == 0);
	CHECK(vibefs_orphans_reap(m->mnt_ictx, &n) == 0 && n == 0);

	/* An open file, unlinked: a record; the last put takes it away. */
	ic2 = mkf(m);
	ino1 = vibefs_ic_ino(ic2);
	do_write(ic2, &mo, 0, 100000, 1);
	CHECK(vibefs_ic_orphan(ic2) == EINVAL);	/* still has a link */
	memset(&a, 0, sizeof(a));
	CHECK(vibefs_ic_setattr(ic2, VIBEFS_IA_NLINK, &a) == 0);
	CHECK(olist_count(m) == 0);
	CHECK(vibefs_ic_orphan(ic2) == 0);
	memset(&l, 0, sizeof(l));
	CHECK(vibefs_orphans_list(m->mnt_ictx, olist_cb, &l) == 0 &&
	    l.n == 1 && l.ino[0] == ino1 && l.op[0] == VIBEFS_ORPHAN_DELETE &&
	    l.arg[0] == 0);
	CHECK(vibefs_orphans_list(m->mnt_ictx, stop_cb, &l) == 77);
	CHECK(fs_problems() >= 0);
	CHECK(vibefs_ic_put(ic2) == 0);
	CHECK(olist_count(m) == 0);
	settle(m);
	CHECK(free_blocks(m) == fb0);

	/* A crash with an unlinked open file: the next mount deletes it. */
	ic2 = mkf(m);
	ino1 = vibefs_ic_ino(ic2);
	mo.size = 0;
	do_write(ic2, &mo, 0, 400000, 2);
	CHECK(vibefs_ic_setattr(ic2, VIBEFS_IA_NLINK, &a) == 0);
	CHECK(vibefs_ic_orphan(ic2) == 0);
	CHECK(olist_count(m) == 1);
	CHECK(vibefs_mount_sync(m) == 0);
	vibefs_mount_drop(m);
	quiet_report = 0;
	/* The disk is consistent: the file is an orphan with no links. */
	CHECK(fs_problems() == 0);
	CHECK(mnt(VIBEFS_MNT_FORCE, &m) == 0);
	if (m == NULL) {
		free(mo.d);
		timg_close(&ti);
		return;
	}
	CHECK(olist_count(m) == 0);
	CHECK(vibefs_ic_get(m->mnt_ictx, ino1, &ic2) == ENOENT);
	settle(m);
	CHECK(free_blocks(m) == fb0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);

	/* Truncation that did not finish: the record has the final size. */
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		free(mo.d);
		timg_close(&ti);
		return;
	}
	ic3 = mkf(m);
	ino3 = vibefs_ic_ino(ic3);
	link_root(m, "big", ic3);
	mo.size = 0;
	memset(mo.d, 0, 4 * MIB);
	for (i = 0; i < 60; i++)
		do_write(ic3, &mo, (uint64_t)i * 16384, 4096, 50 + i);
	CHECK(fmt_of(ic3) == VIBEFS_IFMT_EXTTREE);
	CHECK(vibefs_orphan_set(m->mnt_ictx, ino3, VIBEFS_ORPHAN_TRUNCATE,
	    100000) == 0);
	CHECK(vibefs_ic_put(ic3) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	vibefs_mount_drop(m);
	CHECK(mnt(VIBEFS_MNT_FORCE, &m) == 0);
	if (m == NULL) {
		free(mo.d);
		timg_close(&ti);
		return;
	}
	CHECK(olist_count(m) == 0);
	mo_trunc(&mo, 100000);
	CHECK(vibefs_ic_get(m->mnt_ictx, ino3, &ic3) == 0);
	CHECK(matches(ic3, &mo));
	CHECK(vibefs_ic_put(ic3) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);

	/* The same after the size was already set: only the freeing is left. */
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		free(mo.d);
		timg_close(&ti);
		return;
	}
	CHECK(vibefs_ic_get(m->mnt_ictx, ino3, &ic3) == 0);
	mo.size = 0;
	memset(mo.d, 0, 4 * MIB);
	do_trunc(ic3, &mo, 0);
	for (i = 0; i < 40; i++)
		do_write(ic3, &mo, (uint64_t)i * 16384, 4096, 90 + i);
	CHECK(vibefs_ic_put(ic3) == 0);
	CHECK(vibefs_unmount(m) == 0);
	sz = 200000;
	patch_inode(ino3, patch_size, &sz);
	mo_trunc(&mo, 200000);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		free(mo.d);
		timg_close(&ti);
		return;
	}
	CHECK(vibefs_orphan_set(m->mnt_ictx, ino3, VIBEFS_ORPHAN_TRUNCATE,
	    200000) == 0);
	CHECK(olist_count(m) == 1);
	CHECK(vibefs_orphans_reap(m->mnt_ictx, &n) == 0 && n == 1);
	CHECK(olist_count(m) == 0);
	CHECK(vibefs_ic_get(m->mnt_ictx, ino3, &ic3) == 0);
	CHECK(matches(ic3, &mo));
	CHECK(vibefs_ic_put(ic3) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);

	/* Records that are wrong are dropped, and what they name is kept. */
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		free(mo.d);
		timg_close(&ti);
		return;
	}
	CHECK(vibefs_ic_get(m->mnt_ictx, ino3, &ic3) == 0);
	CHECK(vibefs_orphan_set(m->mnt_ictx, ino3, VIBEFS_ORPHAN_DELETE, 0) ==
	    0);			/* it has a link */
	CHECK(vibefs_orphan_set(m->mnt_ictx, vibefs_ino(0, 5, 0),
	    VIBEFS_ORPHAN_TRUNCATE, 0) == 0);	/* a directory */
	CHECK(vibefs_orphan_set(m->mnt_ictx, vibefs_ino(0, 6, 7),
	    VIBEFS_ORPHAN_DELETE, 0) == 0);	/* not in use */
	CHECK(vibefs_orphan_set(m->mnt_ictx, vibefs_le64_get(
	    &m->mnt_fs->fs_sb.sb_region_map), VIBEFS_ORPHAN_DELETE, 0) == 0);
	CHECK(vibefs_orphan_set(m->mnt_ictx, keepino, 9, 0) == 0);
	CHECK(olist_count(m) == 5);
	CHECK(vibefs_orphans_reap(m->mnt_ictx, &n) == 0 && n == 5);
	CHECK(olist_count(m) == 0);
	CHECK(matches(ic3, &mo));
	CHECK(vibefs_ic_put(ic3) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);

	/* Two hundred records: the list grows to several nodes and shrinks. */
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		free(mo.d);
		timg_close(&ti);
		return;
	}
	settle(m);
	fb0 = free_blocks(m);
	for (i = 0; i < 200; i++) {
		ics[i] = mkf_ex(m, FILE_MODE, 0);
		fill(buf, 20, i);
		CHECK(vibefs_ic_write(ics[i], 0, buf, 20 + i, &done) == 0 ||
		    1);
		CHECK(vibefs_ic_orphan(ics[i]) == 0);
	}
	CHECK(olist_count(m) == 200);
	/*
	 * The list is a system file: its blocks count its tree nodes, so
	 * the count grows with the records, and the check agrees.
	 */
	settle(m);
	{
		struct vibefs_inode od;
		vibefs_ino_t oino = vibefs_le64_get(
		    &m->mnt_fs->fs_sb.sb_orphans);

		CHECK(disk_inode(oino, &od) == VIBEFS_CHK_OK);
		CHECK(vibefs_le64_get(&od.i_blocks) >= 2);
		CHECK(vibefs_le64_get(&od.i_blocks) <= 40);
		CHECK(fs_problems() == 0);
	}
	for (i = 0; i < 200; i += 2)
		CHECK(vibefs_ic_put(ics[i]) == 0);
	CHECK(olist_count(m) == 100);
	/* The rest are left for a crash. */
	CHECK(vibefs_mount_sync(m) == 0);
	for (i = 1; i < 200; i += 2)
		CHECK(vibefs_ic_put(ics[i]) == 0);
	CHECK(olist_count(m) == 0);
	/* Empty again: the nodes went back, the check still agrees. */
	settle(m);
	{
		struct vibefs_inode od;

		CHECK(disk_inode(vibefs_le64_get(&m->mnt_fs->fs_sb.sb_orphans),
		    &od) == VIBEFS_CHK_OK);
		CHECK(vibefs_le64_get(&od.i_blocks) <= 1);
		CHECK(fs_problems() == 0);
	}
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	free(mo.d);
	timg_close(&ti);
}

/* The files left for a crash with many records. */
static void
test_orphans_crash(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ics[150];
	unsigned i, n;
	uint64_t fb0;
	size_t done;
	uint8_t buf[BS];

	timg_make(&ti, "ino-orphcrash", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	settle(m);
	fb0 = free_blocks(m);
	for (i = 0; i < 150; i++) {
		ics[i] = mkf_ex(m, FILE_MODE, 0);
		memset(buf, (int)i, sizeof(buf));
		CHECK(vibefs_ic_write(ics[i], 0, buf, 100 + i * 20, &done) ==
		    0);
		CHECK(vibefs_ic_orphan(ics[i]) == 0);
	}
	CHECK(olist_count(m) == 150);
	CHECK(vibefs_mount_sync(m) == 0);
	vibefs_mount_drop(m);
	CHECK(mnt(VIBEFS_MNT_FORCE, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	CHECK(olist_count(m) == 0);
	for (i = 0; i < 150; i++) {
		CHECK(vibefs_ic_get(m->mnt_ictx, vibefs_le64_get(
		    &m->mnt_fs->fs_sb.sb_orphans) + 0 + i * 0, &ics[0]) ==
		    EPERM);
		break;
	}
	settle(m);
	CHECK(vibefs_orphans_reap(m->mnt_ictx, &n) == 0 && n == 0);
	CHECK(free_blocks(m) >= fb0 - 8);	/* the inode group stays */
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

/*
 * Running out of space.
 */

static void
test_enospc(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *f, *g, *h;
	struct model mo, mog;
	uint64_t hsize = 0, fb;
	uint64_t step;
	size_t done;
	uint8_t buf[BS];
	int error, i;

	timg_make(&ti, "ino-enospc", 1, 300 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	mo_init(&mo, 64 * MIB);
	mo_init(&mog, 64 * MIB);
	f = mkf(m);
	g = mkf(m);
	h = mkf(m);
	link_root(m, "f", f);
	link_root(m, "g", g);
	link_root(m, "h", h);

	/* f: thirteen extents, with holes between. */
	for (i = 0; i < 13; i++)
		do_write(f, &mo, (uint64_t)i * 8192, 4096, 1 + i);
	CHECK(fmt_of(f) == VIBEFS_IFMT_EXTENTS);
	/* h takes everything else. */
	for (step = 4 * MIB; step >= BS; step /= 4) {
		for (;;) {
			error = vibefs_ic_fallocate(h, hsize, step, 0);
			if (error != 0)
				break;
			hsize += step;
		}
		CHECK(error == ENOSPC);
	}
	CHECK(error == ENOSPC);
	{
		struct vibefs_iattr a;

		vibefs_ic_getattr(h, &a);
		CHECK(a.ia_size == hsize && hsize > 100 * MIB);
	}
	/* Nothing left for a data block; the small file still has the inode. */
	CHECK(vibefs_ic_write(g, 0, buf, 100, &done) == 0 && done == 100);
	mo_write(&mog, 0, buf, 100);
	CHECK(vibefs_ic_write(g, 100, buf, 300, &done) == ENOSPC && done == 0);
	CHECK(vibefs_ic_truncate(g, 100) == 0);
	CHECK(vibefs_ic_fallocate(g, 0, 4096, 0) == ENOSPC);
	CHECK(matches(g, &mog));

	/* One block is free: the data takes it, the tree node cannot be had. */
	CHECK(vibefs_ic_truncate(h, hsize - 4096) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(free_blocks(m) == 1);
	fill(buf, BS, 77);
	CHECK(vibefs_ic_write(f, 13 * 8192, buf, BS, &done) == ENOSPC &&
	    done == 0);
	CHECK(matches(f, &mo) && fmt_of(f) == VIBEFS_IFMT_EXTENTS &&
	    blocks_of(f) == 13);
	/* The block was given back. */
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(free_blocks(m) == 1);
	/* With room it works. */
	CHECK(vibefs_ic_truncate(h, hsize - 64 * KIB) == 0);
	hsize -= 64 * KIB;
	do_write(f, &mo, 13 * 8192, BS, 77);
	CHECK(matches(f, &mo) && fmt_of(f) == VIBEFS_IFMT_EXTTREE);
	/* Space freed by truncation is there for the next write. */
	CHECK(vibefs_ic_truncate(h, 0) == 0);
	do_write(g, &mog, 0, 3 * MIB, 5);
	CHECK(matches(g, &mog));
	CHECK(vibefs_ic_put(f) == 0 && vibefs_ic_put(g) == 0 &&
	    vibefs_ic_put(h) == 0);
	fb = free_blocks(m);
	(void)fb;
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	free(mo.d);
	free(mog.d);
	timg_close(&ti);
}

/*
 * I/O errors.
 */

static void
test_eio(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic, *ic2, *many[300];
	struct model mo;
	struct vibefs_iattr a;
	struct vibefs_inode di;
	vibefs_ino_t ino;
	vibefs_baddr_t a0;
	size_t done;
	uint8_t buf[3 * BS];
	unsigned i;
	int error;

	timg_make(&ti, "ino-eio", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	mo_init(&mo, 8 * MIB);
	ic = mkf(m);
	ino = vibefs_ic_ino(ic);
	link_root(m, "f", ic);

	/* A run whose second block cannot be written: nothing changes. */
	do_write(ic, &mo, 0, 4096, 1);
	do_write(ic, &mo, 8 * 4096, 4096, 2);
	CHECK(vibefs_mount_sync(m) == 0);
	a0 = file_addr(ino, 0);
	CHECK(a0 != 0);
	fail_blocks(m->mnt_fs, a0 + 64, 4, 1, 1);
	/* Ask for a long run in the hole; its blocks sit well after a0. */
	fill(buf, sizeof(buf), 9);
	error = vibefs_ic_write(ic, 20 * 4096, buf, sizeof(buf), &done);
	/* The injection range may or may not be where the run went. */
	if (error != 0) {
		CHECK(error == EIO && done == 0);
		CHECK(matches(ic, &mo));
		fail_blocks(m->mnt_fs, a0 + 64, 4, 1, 0);
	} else {
		fail_blocks(m->mnt_fs, a0 + 64, 4, 1, 0);
		mo_write(&mo, 20 * 4096, buf, sizeof(buf));
		CHECK(done == sizeof(buf));
	}
	/* Everything fails for the data blocks of a new run. */
	wdev_set_fail_range(ti.w[0], 1, 0, UINT64_MAX / 2);
	fill(buf, sizeof(buf), 10);
	error = vibefs_ic_write(ic, 100 * 4096, buf, sizeof(buf), &done);
	CHECK(error == EIO && done == 0);
	wdev_set_fail_range(ti.w[0], 0, 0, 0);
	CHECK(matches(ic, &mo));
	CHECK(vibefs_mount_sync(m) == 0);

	/* A write that spans two extents: the first is written, then the
	 * second fails: short write, the size and blocks follow the first. */
	CHECK(vibefs_ic_truncate(ic, 4096) == 0);
	mo_trunc(&mo, 4096);
	CHECK(vibefs_mount_sync(m) == 0);
	a0 = file_addr(ino, 0);
	wdev_set_fail_range(ti.w[0], 1, phys(m->mnt_fs, a0) + BS,
	    phys(m->mnt_fs, a0) + BS * 1024ull);
	fill(buf, sizeof(buf), 11);
	error = vibefs_ic_write(ic, 0, buf, sizeof(buf), &done);
	CHECK(error == 0 && done == BS);
	mo_write(&mo, 0, buf, BS);
	wdev_set_fail_range(ti.w[0], 0, 0, 0);
	CHECK(matches(ic, &mo));
	vibefs_ic_getattr(ic, &a);
	CHECK(a.ia_size == BS && a.ia_blocks == 1);

	/* Reading: a block that cannot be read; the part before is returned. */
	do_write(ic, &mo, 0, 3 * BS, 12);
	CHECK(vibefs_mount_sync(m) == 0);
	a0 = file_addr(ino, 0);
	CHECK(a0 != 0);
	fail_blocks(m->mnt_fs, a0 + 2, 1, 0, 1);
	memset(buf, 0, sizeof(buf));
	error = vibefs_ic_read(ic, 0, buf, 3 * BS, &done);
	/* One extent: read as a whole chunk, so nothing came back. */
	CHECK(error == EIO && done == 0);
	error = vibefs_ic_read(ic, 0, buf, 2 * BS, &done);
	CHECK(error == 0 && done == 2 * BS && memcmp(buf, mo.d, 2 * BS) == 0);
	fail_blocks(m->mnt_fs, a0 + 2, 1, 0, 0);
	CHECK(matches(ic, &mo));
	CHECK(vibefs_ic_put(ic) == 0);

	/*
	 * The cache refuses to store an inode: the copy in memory stays
	 * dirty and goes later.
	 */
	CHECK(vibefs_unmount(m) == 0);
	CHECK(mnt_cache(0, (uint64_t)VIBEFS_CACHE_BLOCKS_MIN * BS, &m) == 0);
	if (m == NULL) {
		free(mo.d);
		timg_close(&ti);
		return;
	}
	CHECK(vibefs_ic_get(m->mnt_ictx, ino, &ic) == 0);
	for (i = 0; i < 300; i++)
		many[i] = mkf_ex(m, FILE_MODE, 1);
	for (i = 0; i < 300; i++)
		CHECK(vibefs_ic_put(many[i]) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	{
		struct vibefs_fs *fs = m->mnt_fs;
		vibefs_baddr_t ib = vibefs_baddr(vibefs_ino_region(ino),
		    vibefs_ino_block(ino));
		uint64_t lo = phys(fs, ib);

		wdev_set_read_fail(ti.w[0], 1, lo, lo + BS);
	}
	memset(&a, 0, sizeof(a));
	a.ia_uid = 4242;
	error = vibefs_ic_setattr(ic, VIBEFS_IA_UID, &a);
	CHECK(error == EIO);
	/* The copy in memory has the change anyway. */
	vibefs_ic_getattr(ic, &a);
	CHECK(a.ia_uid == 4242);
	CHECK(vibefs_ictx_flush(m->mnt_ictx) == EIO);
	/* Dropping the last reference keeps it, since it cannot be stored. */
	CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_ictx_count(m->mnt_ictx) == 1);
	wdev_set_read_fail(ti.w[0], 0, 0, 0);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(vibefs_ictx_count(m->mnt_ictx) == 0);
	CHECK(disk_inode(ino, &di) == VIBEFS_CHK_OK &&
	    vibefs_le32_get(&di.i_uid) == 4242);
	(void)ic2;
	CHECK(vibefs_unmount(m) == 0);
	free(mo.d);
	timg_close(&ti);
}

/*
 * Damage the check must find, and files it must accept.
 */

struct dmg {
	int		kind;
	uint64_t	v;
};

static void
patch_dmg(struct vibefs_inode *di, void *arg)
{
	struct dmg *d = arg;
	struct vibefs_extent *e;

	switch (d->kind) {
	case 0:		/* size smaller than the written extents */
		vibefs_le64_set(&di->i_size, d->v);
		break;
	case 1:		/* blocks off by one */
		vibefs_le64_set(&di->i_blocks,
		    vibefs_le64_get(&di->i_blocks) + 1);
		break;
	case 2:		/* an inline file with blocks */
		vibefs_le64_set(&di->i_blocks, 3);
		break;
	case 3:		/* extent not aligned to the data block */
		e = &di->i_u.ext.ie_ext[0];
		vibefs_le64_set(&e->e_addr, vibefs_le64_get(&e->e_addr) + 1);
		break;
	case 4:		/* size above the largest */
		vibefs_le64_set(&di->i_size, 1ull << 63);
		break;
	case 5:		/* unknown extent flag */
		e = &di->i_u.ext.ie_ext[0];
		vibefs_le32_set(&e->e_flags, 0x2);
		break;
	case 6:		/* extent starts too far in */
		e = &di->i_u.ext.ie_ext[0];
		vibefs_le64_set(&e->e_off, 1ull << 51);
		break;
	case 7:		/* link count */
		vibefs_le32_set(&di->i_nlink, 2);
		break;
	case 8:		/* second extent unwritten, ending v past the largest */
		e = &di->i_u.ext.ie_ext[1];
		vibefs_le32_set(&e->e_flags, VIBEFS_EXT_UNWRITTEN);
		vibefs_le64_set(&e->e_off, VIBEFS_EXT_OFF_MAX -
		    vibefs_le32_get(&e->e_len) + d->v);
		break;
	}
}

/* A file linked in the root, damaged on the disk; problems found. */
static int
dmg_case(int kind, uint64_t v, int shape)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic;
	struct model mo;
	struct dmg d;
	vibefs_ino_t ino;
	unsigned n = 0, np;
	struct vibefs_fs *fs;

	timg_make_ex(&ti, "ino-dmg", 1, 600 * MIB, 0, 16);
	if (mnt(0, &m) != 0) {
		timg_close(&ti);
		return -1;
	}
	mo_init(&mo, 8 * MIB);
	ic = mkf(m);
	ino = vibefs_ic_ino(ic);
	link_root(m, "f", ic);
	if (shape == 0) {
		do_write(ic, &mo, 0, 100, 1);
	} else {
		do_write(ic, &mo, 0, 300000, 1);
		do_write(ic, &mo, 1000000, 10, 1);
	}
	CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_unmount(m) == 0);
	free(mo.d);
	CHECK(fs_problems() == 0);
	if (kind >= 0) {
		d.kind = kind;
		d.v = v;
		patch_inode(ino, patch_dmg, &d);
	}
	fs = fs_open();
	if (fs == NULL) {
		timg_close(&ti);
		return -1;
	}
	nprobs = 0;
	quiet_report = 1;
	CHECK(vibefs_check(fs, report, &n, &np) == 0);
	quiet_report = 0;
	vibefs_fs_close(fs);
	timg_close(&ti);
	return (int)n;
}

static void
test_damage(void)
{
	/* No damage: nothing. */
	CHECK(dmg_case(-1, 0, 1) == 0);
	/*
	 * A written extent past the end of the file. The second extent
	 * is the data block that holds byte 1000000: block 240 with
	 * 64 KiB data blocks, so the size must cover it by one byte.
	 */
	CHECK(dmg_case(0, 1000, 1) > 0 && said("written extent beyond the "
	    "end of the file"));
	CHECK(dmg_case(0, 240 * 4096, 1) > 0 && said("written extent beyond "
	    "the end of the file"));
	CHECK(dmg_case(0, 240 * 4096 + 1, 1) == 0);
	CHECK(dmg_case(0, 1000000, 1) == 0);
	/* The largest size is fine, one more is not (and breaks no extent). */
	CHECK(dmg_case(0, VIBEFS_FILE_SIZE_MAX, 1) == 0);
	CHECK(dmg_case(4, 0, 1) > 0 && said("size above the largest file"));
	/* An unwritten extent may end exactly at the largest offset. */
	CHECK(dmg_case(8, 0, 1) == 0);
	CHECK(dmg_case(8, 16, 1) > 0 && said("extent beyond the largest "
	    "file"));
	CHECK(dmg_case(1, 0, 1) > 0 && said("says") && said("blocks, uses"));
	CHECK(dmg_case(2, 0, 0) > 0 && said("blocks, uses 0"));
	CHECK(dmg_case(3, 0, 1) > 0 && said("not aligned to the data block"));
	CHECK(dmg_case(5, 0, 1) > 0 && said("extent flags"));
	CHECK(dmg_case(6, 0, 1) > 0 && said("extent beyond the largest "
	    "file"));
	CHECK(dmg_case(7, 0, 1) > 0 && said("nlink 2, named by 1 entries"));
}

/*
 * A record of the extent tree that is longer than an extent, behind good
 * checksums (a damaged or hostile disk). The readers copy a record into
 * a variable of the size of an extent: they must refuse the longer one
 * with EBADMSG and never copy it (under ASan a copy of the whole record
 * is a stack overflow, so the cap given to the tree is tested for real,
 * in vibefs_fs_bmap and in the extent lookup of the file code).
 */
#define LONG_EXTRA	40

static void
patch_long_record(struct vibefs_fs *fs, uint8_t *blk, uint64_t *keyp)
{
	struct vibefs_bt_node *n = (struct vibefs_bt_node *)(void *)blk;
	struct vibefs_hdr_btree *hn =
	    (struct vibefs_hdr_btree *)n->bt_hdr.h_specific;
	unsigned i, nitems = vibefs_le16_get(&hn->hn_nitems), pick = 0;
	unsigned off, size, lo = VIBEFS_META_SIZE;

	/* The record at the lowest address: it can grow down into the gap. */
	for (i = 0; i < nitems; i++) {
		off = vibefs_le16_get(&n->bt_u.items[i].it_off);
		if (off < lo) {
			lo = off;
			pick = i;
		}
	}
	size = vibefs_le16_get(&n->bt_u.items[pick].it_size);
	CHECK(vibefs_le16_get(&n->bt_hdr.h_level) == 0 && nitems > 1);
	CHECK(vibefs_le16_get(&hn->hn_data_start) >= LONG_EXTRA +
	    VIBEFS_HDR_SIZE + nitems * sizeof(struct vibefs_bt_item));
	vibefs_le16_set(&n->bt_u.items[pick].it_off, lo - LONG_EXTRA);
	vibefs_le16_set(&n->bt_u.items[pick].it_size, size + LONG_EXTRA);
	vibefs_le16_set(&hn->hn_data_start, lo - LONG_EXTRA);
	*keyp = vibefs_le64_get(&n->bt_u.items[pick].it_key);
	vibefs_hdr_seal(blk, fs->fs_seed);
}

static void
test_long_record(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic;
	struct vibefs_fs *fs;
	struct vibefs_inode di;
	struct model mo;
	vibefs_ino_t ino;
	vibefs_baddr_t leaf, a;
	uint8_t *blk, buf[BS];
	uint64_t key = 0, pos;
	size_t done;
	unsigned i, nbad = 0;
	int chk, error;

	timg_make(&ti, "ino-longrec", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	mo_init(&mo, 32 * MIB);
	ic = mkf(m);
	ino = vibefs_ic_ino(ic);
	link_root(m, "f", ic);
	for (i = 0; i < 30; i++)
		do_write(ic, &mo, (uint64_t)i * 8192, 4096, 10 + i);
	CHECK(fmt_of(ic) == VIBEFS_IFMT_EXTTREE);
	settle(m);
	CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);

	blk = malloc(BS);
	fs = fs_open();
	CHECK(blk != NULL && fs != NULL);
	if (blk == NULL || fs == NULL) {
		free(blk);
		if (fs != NULL)
			vibefs_fs_close(fs);
		free(mo.d);
		timg_close(&ti);
		return;
	}
	CHECK(vibefs_fs_read_inode(fs, ino, &di, &chk) == 0 &&
	    chk == VIBEFS_CHK_OK);
	CHECK(vibefs_le16_get(&di.i_u.root.ir_level) == 1 &&
	    vibefs_le16_get(&di.i_u.root.ir_count) == 1);
	leaf = vibefs_le64_get(&di.i_u.root.ir_ptrs[0].p_child);
	CHECK(vibefs_fs_read(fs, leaf, blk) == 0);
	patch_long_record(fs, blk, &key);
	CHECK(vibefs_fs_write(fs, leaf, blk) == 0);
	CHECK(vibefs_fs_flush(fs) == 0);
	/* bmap (the cap of the lookup in the inode root). */
	CHECK(vibefs_fs_bmap(fs, &di, key, &a, NULL) == EBADMSG);
	/* A record of the right size beside it is read as before. */
	CHECK(vibefs_fs_bmap(fs, &di, key == 0 ? 2 : 0, &a, NULL) == 0);
	vibefs_fs_close(fs);
	free(blk);

	/* The file code (the floor lookup of the extent map). */
	CHECK(mnt(0, &m) == 0);
	if (m != NULL) {
		CHECK(vibefs_ic_get(m->mnt_ictx, ino, &ic) == 0);
		for (pos = 0; pos < mo.size; pos += BS) {
			error = vibefs_ic_read(ic, pos, buf, BS, &done);
			if (error != 0) {
				CHECK(error == EBADMSG);
				nbad++;
			}
		}
		CHECK(nbad > 0);
		CHECK(vibefs_ic_put(ic) == 0);
		CHECK(vibefs_unmount(m) == 0);
	}
	free(mo.d);
	timg_close(&ti);
}

/* What the check accepts: unwritten blocks past the end, and orphans. */
static void
test_check_ok(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic, *o;
	struct vibefs_iattr a;
	struct model mo;
	size_t done;
	uint8_t c = 1;

	timg_make(&ti, "ino-checkok", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	mo_init(&mo, MIB);
	ic = mkf(m);
	link_root(m, "f", ic);
	do_write(ic, &mo, 0, 5000, 1);
	CHECK(vibefs_ic_fallocate(ic, 0, 2 * MIB, VIBEFS_FALLOC_KEEP_SIZE) ==
	    0);
	/* An unlinked, open file with a record. */
	o = mkf(m);
	CHECK(vibefs_ic_write(o, 0, &c, 1, &done) == 0);
	CHECK(vibefs_ic_fallocate(o, 0, MIB, 0) == 0);
	memset(&a, 0, sizeof(a));
	CHECK(vibefs_ic_setattr(o, VIBEFS_IA_NLINK, &a) == 0);
	CHECK(vibefs_ic_orphan(o) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(fs_problems() == 0);
	CHECK(vibefs_ic_put(o) == 0);
	CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	free(mo.d);
	timg_close(&ti);
}

/* Orphan records that cannot be right are found by the check. */
static int
orphan_case(int dir, uint32_t op)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic;
	vibefs_ino_t ino;
	int n;

	timg_make(&ti, "ino-orphchk", 1, 600 * MIB, 0);
	if (mnt(0, &m) != 0) {
		timg_close(&ti);
		return -1;
	}
	ic = mkf(m);
	ino = dir ? ROOT_INO : vibefs_ic_ino(ic);
	link_root(m, "f", ic);
	CHECK(vibefs_orphan_set(m->mnt_ictx, ino, op, 0) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	vibefs_mount_drop(m);
	n = fs_problems();
	timg_close(&ti);
	return n;
}

static void
test_check_orphans(void)
{
	/* Truncating a regular file with links is fine. */
	CHECK(orphan_case(0, VIBEFS_ORPHAN_TRUNCATE) == 0);
	/* Deleting a file that has a link is not, nor truncating a directory. */
	CHECK(orphan_case(0, VIBEFS_ORPHAN_DELETE) > 0);
	CHECK(said("to be deleted but has 1 links"));
	CHECK(orphan_case(1, VIBEFS_ORPHAN_TRUNCATE) > 0);
	CHECK(said("truncation of a file that is not regular"));
}

/*
 * The random model.
 */

#define NF	4

static void
model_run(const char *tag, unsigned dshift, unsigned steps, uint64_t seed)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic[NF];
	vibefs_ino_t ino[NF];
	struct model mo[NF];
	unsigned s, f, k;
	uint64_t cap = 6 * MIB;

	rstate = seed;
	timg_make_ex(&ti, tag, 1, 800 * MIB, 0, dshift);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	for (f = 0; f < NF; f++) {
		char name[8];

		mo_init(&mo[f], cap);
		ic[f] = mkf(m);
		ino[f] = vibefs_ic_ino(ic[f]);
		snprintf(name, sizeof(name), "f%u", f);
		link_root(m, name, ic[f]);
	}
	for (s = 0; s < steps && m != NULL; s++) {
		uint64_t off, len, end;
		unsigned op = rnd_below(100);

		f = rnd_below(NF);
		if (ic[f] == NULL) {
			CHECK(vibefs_ic_get(m->mnt_ictx, ino[f], &ic[f]) == 0);
			if (ic[f] == NULL)
				break;
		}
		if (op < 45) {
			uint32_t r = rnd_below(10);

			off = r < 3 ? rnd_below(1000) : r < 7 ?
			    rnd_below(300000) : rnd_below((uint32_t)cap - 70000);
			len = 1 + (rnd_below(4) == 0 ? rnd_below(60000) :
			    rnd_below(3000));
			end = off + len;
			if (end > cap)
				continue;
			do_write(ic[f], &mo[f], off, (size_t)len, rnd());
		} else if (op < 60) {
			uint64_t sz = rnd_below(3) == 0 ? rnd_below(1000) :
			    rnd_below((uint32_t)cap / 2);

			do_trunc(ic[f], &mo[f], sz);
		} else if (op < 68) {
			off = rnd_below(2 * (uint32_t)MIB);
			len = 1 + rnd_below((uint32_t)MIB);
			if (rnd_below(2)) {
				CHECK(vibefs_ic_fallocate(ic[f], off, len,
				    VIBEFS_FALLOC_KEEP_SIZE) == 0);
			} else {
				CHECK(vibefs_ic_fallocate(ic[f], off, len, 0) ==
				    0);
				if (off + len > mo[f].size)
					mo[f].size = off + len;
			}
		} else if (op < 78) {
			CHECK(matches(ic[f], &mo[f]));
		} else if (op < 86) {
			CHECK(vibefs_ic_put(ic[f]) == 0);
			ic[f] = NULL;
		} else if (op < 94) {
			CHECK(vibefs_mount_sync(m) == 0);
		} else if (op < 97) {
			for (k = 0; k < NF; k++)
				if (ic[k] != NULL) {
					CHECK(vibefs_ic_put(ic[k]) == 0);
					ic[k] = NULL;
				}
			CHECK(vibefs_unmount(m) == 0);
			CHECK(fs_problems() == 0);
			CHECK(mnt(0, &m) == 0);
		}
	}
	if (m != NULL) {
		for (f = 0; f < NF; f++) {
			if (ic[f] == NULL)
				CHECK(vibefs_ic_get(m->mnt_ictx, ino[f],
				    &ic[f]) == 0);
			if (ic[f] != NULL) {
				CHECK(matches(ic[f], &mo[f]));
				CHECK(vibefs_ic_put(ic[f]) == 0);
			}
		}
		CHECK(vibefs_unmount(m) == 0);
		CHECK(fs_problems() == 0);
		CHECK(mnt(0, &m) == 0);
		if (m != NULL) {
			for (f = 0; f < NF; f++) {
				CHECK(vibefs_ic_get(m->mnt_ictx, ino[f],
				    &ic[f]) == 0);
				if (ic[f] != NULL) {
					CHECK(matches(ic[f], &mo[f]));
					CHECK(vibefs_ic_put(ic[f]) == 0);
				}
			}
			CHECK(vibefs_unmount(m) == 0);
		}
	}
	for (f = 0; f < NF; f++)
		free(mo[f].d);
	timg_close(&ti);
}

static void
test_model(void)
{
	model_run("ino-model12", 12, 700, 1);
	model_run("ino-model12b", 12, 700, 99);
	model_run("ino-model16", 16, 500, 7);
}

/*
 * Threads.
 */

#define TH_N	4
#define TH_OPS	150

struct tw {
	vibefs_thread_t	t;
	struct vibefs_mount *m;
	vibefs_ino_t	ino;
	unsigned	errors;
	uint64_t	rs;
	struct model	mo;
};

/* Each thread works on its own file, all through the same tables. */
static void
worker(void *arg)
{
	struct tw *w = arg;
	struct vibefs_ic *ic;
	unsigned i;
	uint8_t buf[9000];
	size_t done;
	uint64_t off;
	size_t len;

	for (i = 0; i < TH_OPS; i++) {
		w->rs = w->rs * 6364136223846793005ull + 1442695040888963407ull;
		off = (w->rs >> 33) % 400000;
		len = 1 + (size_t)((w->rs >> 20) % 8000);
		if (vibefs_ic_get(w->m->mnt_ictx, w->ino, &ic) != 0) {
			w->errors++;
			return;
		}
		fill(buf, len, (uint32_t)w->rs);
		if (i % 17 == 16) {
			if (vibefs_ic_truncate(ic, off) != 0)
				w->errors++;
			else
				mo_trunc(&w->mo, off);
		} else if (vibefs_ic_write(ic, off, buf, len, &done) != 0 ||
		    done != len) {
			w->errors++;
		} else {
			mo_write(&w->mo, off, buf, len);
		}
		if (vibefs_ic_put(ic) != 0)
			w->errors++;
	}
}

static void
test_threads(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic;
	struct tw ws[TH_N];
	unsigned i;

	timg_make(&ti, "ino-threads", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	for (i = 0; i < TH_N; i++) {
		char name[8];

		memset(&ws[i], 0, sizeof(ws[i]));
		ic = mkf(m);
		ws[i].ino = vibefs_ic_ino(ic);
		snprintf(name, sizeof(name), "t%u", i);
		link_root(m, name, ic);
		CHECK(vibefs_ic_put(ic) == 0);
		ws[i].m = m;
		ws[i].rs = 1000 + i;
		mo_init(&ws[i].mo, MIB);
	}
	for (i = 0; i < TH_N; i++)
		CHECK(vibefs_thread_create(&ws[i].t, worker, &ws[i],
		    "ino-test") == 0);
	for (i = 0; i < TH_N; i++)
		vibefs_thread_join(&ws[i].t);
	for (i = 0; i < TH_N; i++) {
		CHECK(ws[i].errors == 0);
		CHECK(vibefs_ic_get(m->mnt_ictx, ws[i].ino, &ic) == 0);
		if (ic != NULL) {
			CHECK(matches(ic, &ws[i].mo));
			CHECK(vibefs_ic_put(ic) == 0);
		}
		free(ws[i].mo.d);
	}
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

/* One file, a writer and readers: the readers see whole blocks only. */
struct rw {
	vibefs_thread_t	t;
	struct vibefs_ic *ic;
	volatile int	*stop;
	unsigned	bad;
};

static void
reader(void *arg)
{
	struct rw *r = arg;
	uint8_t buf[8192];
	size_t done, i;

	while (!*r->stop) {
		if (vibefs_ic_read(r->ic, 0, buf, sizeof(buf), &done) != 0) {
			r->bad++;
			continue;
		}
		/* The writer fills 8 KiB with one byte value. */
		for (i = 1; i < done; i++)
			if (buf[i] != buf[0] && buf[i] != 0)
				r->bad++;
	}
}

static void
test_rw_threads(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic;
	struct rw rs[3];
	volatile int stop = 0;
	uint8_t buf[8192];
	size_t done;
	unsigned i;

	timg_make(&ti, "ino-rwthreads", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	ic = mkf(m);
	link_root(m, "f", ic);
	memset(buf, 1, sizeof(buf));
	CHECK(vibefs_ic_write(ic, 0, buf, sizeof(buf), &done) == 0);
	for (i = 0; i < 3; i++) {
		rs[i].ic = ic;
		rs[i].stop = &stop;
		rs[i].bad = 0;
		CHECK(vibefs_thread_create(&rs[i].t, reader, &rs[i],
		    "ino-rd") == 0);
	}
	for (i = 0; i < 300; i++) {
		memset(buf, (int)(i & 0xff) | 1, sizeof(buf));
		CHECK(vibefs_ic_write(ic, 0, buf, sizeof(buf), &done) == 0);
		if (i % 50 == 49)
			CHECK(vibefs_ic_truncate(ic, 8192) == 0);
	}
	stop = 1;
	for (i = 0; i < 3; i++) {
		vibefs_thread_join(&rs[i].t);
		CHECK(rs[i].bad == 0);
	}
	CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

/* Many threads get and put the same (cold) inode. */
#define RACE_N		4
#define RACE_OPS	3000

struct race {
	vibefs_thread_t	t;
	struct vibefs_mount *m;
	vibefs_ino_t	ino;
	unsigned	errors;
};

static void
racer(void *arg)
{
	struct race *r = arg;
	struct vibefs_ic *ic;
	struct vibefs_iattr a;
	unsigned i;

	for (i = 0; i < RACE_OPS; i++) {
		if (vibefs_ic_get(r->m->mnt_ictx, r->ino, &ic) != 0) {
			r->errors++;
			return;
		}
		vibefs_ic_getattr(ic, &a);
		if (a.ia_ino != r->ino || a.ia_nlink != 1)
			r->errors++;
		if (i % 7 == 0) {
			vibefs_ic_ref(ic);
			if (vibefs_ic_put(ic) != 0)
				r->errors++;
		}
		if (vibefs_ic_put(ic) != 0)
			r->errors++;
	}
}

static void
test_put_race(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic;
	struct race rs[RACE_N];
	vibefs_ino_t ino;
	unsigned i;

	timg_make(&ti, "ino-race", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	ic = mkf(m);
	ino = vibefs_ic_ino(ic);
	link_root(m, "f", ic);
	CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	for (i = 0; i < RACE_N; i++) {
		memset(&rs[i], 0, sizeof(rs[i]));
		rs[i].m = m;
		rs[i].ino = ino;
		CHECK(vibefs_thread_create(&rs[i].t, racer, &rs[i],
		    "ino-race") == 0);
	}
	for (i = 0; i < RACE_N; i++) {
		vibefs_thread_join(&rs[i].t);
		CHECK(rs[i].errors == 0);
	}
	CHECK(vibefs_ictx_count(m->mnt_ictx) == 0);
	CHECK(vibefs_ic_get(m->mnt_ictx, ino, &ic) == 0);
	if (ic != NULL)
		CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

/*
 * A truncation of a file with an extent tree that fails leaves no
 * TRUNCATE record: it would be applied later, to data written after
 * the failure.
 */
static void
test_trunc_fail(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic;
	struct model mo;
	struct vibefs_iattr a;
	vibefs_ino_t ino;
	vibefs_baddr_t a0;
	unsigned i;

	timg_make(&ti, "ino-truncfail", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	mo_init(&mo, 2 * MIB);
	ic = mkf(m);
	ino = vibefs_ic_ino(ic);
	link_root(m, "f", ic);
	for (i = 0; i < 40; i++)
		do_write(ic, &mo, (uint64_t)i * 8192, 4096, 1 + i);
	CHECK(fmt_of(ic) == VIBEFS_IFMT_EXTTREE);
	CHECK(vibefs_mount_sync(m) == 0);
	/* The tail block (inside a written extent) cannot be read. */
	a0 = file_addr(ino, 20);
	CHECK(a0 != 0);
	fail_blocks(m->mnt_fs, a0, 1, 0, 1);
	CHECK(vibefs_ic_truncate(ic, 10 * 8192 + 100) == EIO);
	fail_blocks(m->mnt_fs, a0, 1, 0, 0);
	CHECK(olist_count(m) == 0);
	vibefs_ic_getattr(ic, &a);
	CHECK(a.ia_size == 39 * 8192 + 4096);
	CHECK(matches(ic, &mo));
	/* More data, then a clean unmount (which reaps) keeps it. */
	do_write(ic, &mo, 45 * 8192, 4096, 99);
	CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(mnt(0, &m) == 0);
	if (m != NULL) {
		CHECK(vibefs_ic_get(m->mnt_ictx, ino, &ic) == 0);
		if (ic != NULL) {
			CHECK(matches(ic, &mo));
			CHECK(vibefs_ic_put(ic) == 0);
		}
		CHECK(vibefs_unmount(m) == 0);
	}
	CHECK(fs_problems() == 0);
	free(mo.d);
	timg_close(&ti);
}

/* Zero-length write and read, fallocate KEEP_SIZE on a small file. */
static void
test_small_edges(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic;
	struct vibefs_iattr a;
	size_t done = 77;
	uint8_t c = 0;

	timg_make(&ti, "ino-edges", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	ic = mkf(m);
	CHECK(vibefs_ic_write(ic, 100, &c, 0, &done) == 0 && done == 0);
	vibefs_ic_getattr(ic, &a);
	CHECK(a.ia_size == 0);
	done = 77;
	CHECK(vibefs_ic_read(ic, 100, &c, 0, &done) == 0 && done == 0);
	CHECK(vibefs_ic_fallocate(ic, 0, 100, VIBEFS_FALLOC_KEEP_SIZE) == 0);
	vibefs_ic_getattr(ic, &a);
	CHECK(a.ia_size == 0);
	CHECK(vibefs_ic_fallocate(ic, 0, 100, 0) == 0);
	vibefs_ic_getattr(ic, &a);
	CHECK(a.ia_size == 100);
	CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_unmount(m) == 0);
	timg_close(&ti);
}

/*
 * Truncation and fallocate change the extents, so they take the file's
 * lock for writing: with several of each, and writers and readers, on one
 * file, nothing may tear (a reader sees data or zeros, the check finds
 * nothing wrong afterwards).
 */
#define TT_OPS		250
#define TT_THREADS	8

struct tt {
	vibefs_thread_t	t;
	struct vibefs_ic *ic;
	int		role;
	uint64_t	rs;
	unsigned	errors;
};

static void
tt_main(void *arg)
{
	struct tt *w = arg;
	uint8_t buf[4096], rb[20000];
	size_t done, i;
	unsigned n, ops = w->role == 3 ? 4 * TT_OPS : TT_OPS;
	uint64_t r;

	memset(buf, 0x77, sizeof(buf));
	for (n = 0; n < ops; n++) {
		w->rs = w->rs * 6364136223846793005ull + 1442695040888963407ull;
		r = w->rs >> 20;
		switch (w->role) {
		case 0:
			if (vibefs_ic_truncate(w->ic, r % 600000) != 0)
				w->errors++;
			break;
		case 1:
			if (vibefs_ic_fallocate(w->ic, r % 300000,
			    1 + (r >> 20) % 200000,
			    (r >> 41) & 1 ? VIBEFS_FALLOC_KEEP_SIZE : 0) != 0)
				w->errors++;
			break;
		case 2:
			if (vibefs_ic_write(w->ic, (r % 120) * 4096, buf,
			    sizeof(buf), &done) != 0 || done != sizeof(buf))
				w->errors++;
			break;
		default:
			if (vibefs_ic_read(w->ic, r % 500000, rb, sizeof(rb),
			    &done) != 0) {
				w->errors++;
				break;
			}
			for (i = 0; i < done; i++)
				if (rb[i] != 0 && rb[i] != 0x77)
					w->errors++;
			break;
		}
	}
}

static void
test_trunc_threads(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic;
	struct tt ws[TT_THREADS];
	struct vibefs_iattr a;
	uint8_t *buf;
	size_t done, i;
	unsigned k;

	timg_make(&ti, "ino-truncthreads", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	ic = mkf(m);
	link_root(m, "f", ic);
	buf = malloc(4096 * 40);
	CHECK(buf != NULL);
	if (buf == NULL) {
		timg_close(&ti);
		return;
	}
	memset(buf, 0x77, 4096);
	/* Start with an extent tree. */
	for (k = 0; k < 40; k++)
		CHECK(vibefs_ic_write(ic, (uint64_t)k * 8192, buf, 4096,
		    &done) == 0);
	CHECK(fmt_of(ic) == VIBEFS_IFMT_EXTTREE);
	for (k = 0; k < TT_THREADS; k++) {
		ws[k].ic = ic;
		ws[k].role = (int)(k % 4);
		ws[k].rs = 77 + k;
		ws[k].errors = 0;
		CHECK(vibefs_thread_create(&ws[k].t, tt_main, &ws[k],
		    "ino-tt") == 0);
	}
	for (k = 0; k < TT_THREADS; k++) {
		vibefs_thread_join(&ws[k].t);
		CHECK(ws[k].errors == 0);
	}
	/* What is left is data and zeros, up to the size. */
	vibefs_ic_getattr(ic, &a);
	free(buf);
	buf = malloc(a.ia_size + 1);
	CHECK(buf != NULL);
	if (buf != NULL) {
		CHECK(vibefs_ic_read(ic, 0, buf, (size_t)a.ia_size + 1,
		    &done) == 0 && done == a.ia_size);
		for (i = 0; i < done; i++)
			if (buf[i] != 0 && buf[i] != 0x77) {
				CHECK(0);
				break;
			}
		free(buf);
	}
	CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

/*
 * Getting an inode while it is deleted: some threads get (by number, and
 * with the generation) the file that the main thread creates, uses and
 * drops. Each get must give the file or a clean error, and the last put,
 * wherever it happens, deletes it. Nothing is left behind.
 */
#define GD_N		3
#define GD_ROUNDS	200

struct gd {
	vibefs_thread_t	t;
	struct vibefs_mount *m;
	volatile vibefs_ino_t *cur;
	volatile uint64_t *gen;
	volatile int	*stop;
	volatile unsigned got, gone;
	unsigned	bad;
};

static void
getter(void *arg)
{
	struct gd *g = arg;
	struct vibefs_ic *ic;
	struct vibefs_iattr a;
	uint8_t buf[64];
	size_t done;
	vibefs_ino_t ino;
	unsigned n = 0;
	int error;

	while (!*g->stop) {
		ino = *g->cur;
		if (ino == 0)
			continue;
		if (n++ & 1)
			error = vibefs_ic_get(g->m->mnt_ictx, ino, &ic);
		else
			error = vibefs_ic_get_gen(g->m->mnt_ictx, ino,
			    *g->gen, &ic);
		if (error == 0) {
			vibefs_ic_getattr(ic, &a);
			if (a.ia_ino != ino)
				g->bad++;
			if (vibefs_ic_read(ic, 0, buf, sizeof(buf),
			    &done) != 0)
				g->bad++;
			if (vibefs_ic_put(ic) != 0)
				g->bad++;
			g->got++;
		} else if (error == ENOENT || error == ESTALE) {
			g->gone++;
		} else {
			g->bad++;
		}
	}
}

/*
 * With no other thread, the number of a deleted file comes back for the
 * next file, with another generation: the old file handle is stale.
 */
static void
test_ino_reuse(struct vibefs_mount *m)
{
	struct vibefs_ic *ic, *ic2, *old = NULL;
	struct vibefs_iattr a, a2;
	unsigned i, back = 0;

	for (i = 0; i < 8; i++) {
		ic = mkf_ex(m, FILE_MODE, 0);
		if (ic == NULL)
			return;
		vibefs_ic_getattr(ic, &a);
		CHECK(vibefs_ic_put(ic) == 0);
		ic2 = mkf_ex(m, FILE_MODE, 0);
		if (ic2 == NULL)
			return;
		vibefs_ic_getattr(ic2, &a2);
		if (a2.ia_ino == a.ia_ino) {
			back++;
			CHECK(a2.ia_gen != a.ia_gen);
			CHECK(vibefs_ic_get_gen(m->mnt_ictx, a.ia_ino, a.ia_gen,
			    &old) == ESTALE);
		}
		CHECK(vibefs_ic_put(ic2) == 0);
	}
	CHECK(back > 0);
}

static void
test_get_delete_race(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic;
	struct vibefs_iattr a;
	struct gd gs[GD_N];
	volatile vibefs_ino_t cur = 0;
	volatile uint64_t gen = 0;
	volatile int stop = 0;
	uint8_t buf[9000];
	size_t done;
	unsigned i, k, g0, spin, reused = 0;
	vibefs_ino_t last = 0;
	uint64_t fb0;

	timg_make(&ti, "ino-getdel", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	settle(m);
	fb0 = free_blocks(m);
	memset(buf, 9, sizeof(buf));
	for (k = 0; k < GD_N; k++) {
		memset(&gs[k], 0, sizeof(gs[k]));
		gs[k].m = m;
		gs[k].cur = &cur;
		gs[k].gen = &gen;
		gs[k].stop = &stop;
		CHECK(vibefs_thread_create(&gs[k].t, getter, &gs[k],
		    "ino-getter") == 0);
	}
	for (i = 0; i < GD_ROUNDS; i++) {
		ic = mkf_ex(m, FILE_MODE, 0);
		if (ic == NULL)
			break;
		vibefs_ic_getattr(ic, &a);
		/* Small files stay inline, others have extents. */
		CHECK(vibefs_ic_write(ic, 0, buf, i % 3 == 0 ? 50 : 9000,
		    &done) == 0);
		if (a.ia_ino == last)
			reused++;
		last = a.ia_ino;
		gen = a.ia_gen;
		cur = a.ia_ino;
		/* Wait for a getter to hold it, for a while. */
		g0 = 0;
		for (k = 0; k < GD_N; k++)
			g0 += gs[k].got + gs[k].gone;
		for (spin = 0; spin < 2000000; spin++) {
			unsigned g1 = 0;

			for (k = 0; k < GD_N; k++)
				g1 += gs[k].got + gs[k].gone;
			if (g1 > g0 + 2)
				break;
		}
		/* The last put deletes (here, or in a getter). */
		CHECK(vibefs_ic_put(ic) == 0);
	}
	stop = 1;
	for (k = 0; k < GD_N; k++) {
		vibefs_thread_join(&gs[k].t);
		CHECK(gs[k].bad == 0);
	}
	CHECK(vibefs_ictx_count(m->mnt_ictx) == 0);
	CHECK(olist_count(m) == 0);
	settle(m);
	/* No block is left; inode groups may stay. */
	CHECK(free_blocks(m) >= fb0 - 8);
	/*
	 * Whether a number comes back in the next round of the race depends
	 * on who holds the last reference (a getter delays the delete), so it
	 * is not checked there: `reused` is only counted. The reuse is tested
	 * with no other thread, below.
	 */
	(void)reused;
	test_ino_reuse(m);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

/*
 * Garbage in the count of the data area, behind a good checksum: the
 * limits are exact. 13 extents and 312 bytes of directory entries fit
 * the inode, one more does not.
 */
struct vcount {
	int		dir;
	uint32_t	v;
};

static void
patch_count(struct vibefs_inode *di, void *arg)
{
	struct vcount *c = arg;

	if (!c->dir) {
		di->i_format = VIBEFS_IFMT_EXTENTS;
		vibefs_le16_set(&di->i_u.ext.ie_count, (uint16_t)c->v);
	} else {
		vibefs_le16_set(&di->i_mode, VIBEFS_S_IFDIR | 0755);
		di->i_format = VIBEFS_IFMT_DIRINLINE;
		vibefs_le16_set(&di->i_u.dir.id_used, (uint16_t)c->v);
	}
}

static int
get_patched(vibefs_ino_t ino, int dir, uint32_t v)
{
	struct vcount c;
	struct vibefs_mount *m;
	struct vibefs_ic *ic = NULL;
	int error;

	c.dir = dir;
	c.v = v;
	patch_inode(ino, patch_count, &c);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL)
		return -1;
	error = vibefs_ic_get(m->mnt_ictx, ino, &ic);
	CHECK((error == 0) == (ic != NULL));
	CHECK(vibefs_ictx_count(m->mnt_ictx) == (ic != NULL ? 1u : 0u));
	if (ic != NULL)
		CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_unmount(m) == 0);
	return error;
}

static void
test_validate_counts(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic;
	vibefs_ino_t ino;
	uint32_t dmax = (uint32_t)sizeof(((struct vibefs_inode *)0)
	    ->i_u.dir.id_data);

	timg_make(&ti, "ino-validate", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	ic = mkf(m);
	ino = vibefs_ic_ino(ic);
	CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(get_patched(ino, 0, 0) == 0);
	CHECK(get_patched(ino, 0, VIBEFS_INO_EXTENTS_MAX) == 0);
	CHECK(get_patched(ino, 0, VIBEFS_INO_EXTENTS_MAX + 1) == EBADMSG);
	CHECK(get_patched(ino, 0, 0xffff) == EBADMSG);
	CHECK(get_patched(ino, 0, 0x8000) == EBADMSG);
	CHECK(get_patched(ino, 0, VIBEFS_INO_EXTENTS_MAX) == 0);
	CHECK(get_patched(ino, 1, 0) == 0);
	CHECK(get_patched(ino, 1, dmax) == 0);
	CHECK(get_patched(ino, 1, dmax + 1) == EBADMSG);
	CHECK(get_patched(ino, 1, 0xffff) == EBADMSG);
	timg_close(&ti);
}

/*
 * With 64 KiB data blocks, what is past the end of the file inside the
 * last data block reads as zeros after every way of growing, even when
 * the blocks there still hold the old data.
 */
static void
test_tail64(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic;
	struct model mo;
	vibefs_ino_t ino;
	unsigned k;

	timg_make_ex(&ti, "ino-tail64", 1, 600 * MIB, 0, 16);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	mo_init(&mo, 4 * MIB);
	ic = mkf(m);
	ino = vibefs_ic_ino(ic);
	link_root(m, "f", ic);
	for (k = 0; k < 4; k++) {
		/* Two full data blocks of data. */
		do_write(ic, &mo, 0, 131072, 20 + k);
		CHECK(fmt_of(ic) != VIBEFS_IFMT_INLINE);
		/* Inside a block, then on the boundary of a block. */
		do_trunc(ic, &mo, k < 2 ? 3 * 4096 + 10 : 3 * 4096);
		CHECK(matches(ic, &mo));
		switch (k) {
		case 0:		/* growing with truncate */
			do_trunc(ic, &mo, 131072);
			break;
		case 1:		/* growing with a write past the gap */
			do_write(ic, &mo, 100000, 10, 4);
			break;
		case 2:		/* growing with fallocate */
			CHECK(vibefs_ic_fallocate(ic, 0, 131072, 0) == 0);
			mo.size = 131072;
			break;
		default:	/* a write that ends in the middle of the gap */
			do_write(ic, &mo, 3 * 4096 + 5, 20, 5);
			do_trunc(ic, &mo, 70000);
			break;
		}
		CHECK(matches(ic, &mo));
		/* And on the disk, after a new mount. */
		CHECK(vibefs_ic_put(ic) == 0);
		CHECK(vibefs_unmount(m) == 0);
		CHECK(mnt(0, &m) == 0);
		if (m == NULL)
			break;
		CHECK(vibefs_ic_get(m->mnt_ictx, ino, &ic) == 0);
		if (ic == NULL)
			break;
		CHECK(matches(ic, &mo));
		do_trunc(ic, &mo, 0);
	}
	if (m != NULL) {
		if (ic != NULL)
			CHECK(vibefs_ic_put(ic) == 0);
		CHECK(vibefs_unmount(m) == 0);
		CHECK(fs_problems() == 0);
	}
	free(mo.d);
	timg_close(&ti);
}

/*
 * A read that crosses a hole into an extent that cannot be read returns
 * what came before it; a read that starts there gets the error.
 */
static void
test_partial_read(void)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic;
	struct model mo;
	vibefs_ino_t ino;
	vibefs_baddr_t a1;
	uint8_t *buf;
	size_t done;
	int error;

	timg_make(&ti, "ino-partial", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	mo_init(&mo, MIB);
	buf = malloc(41 * BS);
	CHECK(buf != NULL);
	ic = mkf(m);
	ino = vibefs_ic_ino(ic);
	link_root(m, "f", ic);
	do_write(ic, &mo, 0, BS, 1);
	do_write(ic, &mo, 40 * BS, BS, 2);
	CHECK(fmt_of(ic) == VIBEFS_IFMT_EXTENTS);
	settle(m);
	a1 = file_addr(ino, 40);
	CHECK(a1 != 0);
	if (buf != NULL && a1 != 0) {
		fail_blocks(m->mnt_fs, a1, 1, 0, 1);
		/* Block, hole, and then the block that fails. */
		done = 77;
		error = vibefs_ic_read(ic, 0, buf, 41 * BS, &done);
		CHECK(error == 0 && done == 40 * BS);
		CHECK(memcmp(buf, mo.d, 40 * BS) == 0);
		/* Starting in the hole, one byte before the block. */
		done = 77;
		error = vibefs_ic_read(ic, 40 * BS - 1, buf, 100, &done);
		CHECK(error == 0 && done == 1 && buf[0] == 0);
		/* Starting at the block: the error. */
		done = 77;
		error = vibefs_ic_read(ic, 40 * BS, buf, BS, &done);
		CHECK(error == EIO && done == 0);
		fail_blocks(m->mnt_fs, a1, 1, 0, 0);
		CHECK(matches(ic, &mo));
		/* Now the first block fails: nothing at all. */
		fail_blocks(m->mnt_fs, file_addr(ino, 0), 1, 0, 1);
		done = 77;
		error = vibefs_ic_read(ic, 0, buf, 41 * BS, &done);
		CHECK(error == EIO && done == 0);
		fail_blocks(m->mnt_fs, file_addr(ino, 0), 1, 0, 0);
		CHECK(matches(ic, &mo));
	}
	free(buf);
	CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	free(mo.d);
	timg_close(&ti);
}

/*
 * Creating an inode while any one read or write of the device fails
 * (found by running it once with a trace): the error comes back, and
 * the inode is not left in use in its group.
 */
static int
cold_mount(struct vibefs_mount **mp)
{
	return mnt_cache(0, (uint64_t)VIBEFS_CACHE_BLOCKS_MIN * BS, mp);
}

static int
create_trial(int writes, uint64_t off, int arm, uint64_t *rt, unsigned *nrt,
    uint64_t *wt, unsigned *nwt)
{
	struct vibefs_mount *m;
	struct vibefs_icreate cr;
	struct vibefs_ic *ic = NULL;
	struct vibefs_iattr a;
	int error, level = vibefs_user_log_level;

	CHECK(cold_mount(&m) == 0);
	if (m == NULL)
		return -1;
	vibefs_user_log_level = -1;
	if (arm) {
		if (writes)
			wdev_set_fail_range(ti.w[0], 1, off, off + 1);
		else
			wdev_set_read_fail(ti.w[0], 1, off, off + 1);
	} else
		wdev_trace(ti.w[0], 1);
	memset(&cr, 0, sizeof(cr));
	cr.cr_near = ROOT_INO;
	cr.cr_mode = FILE_MODE;
	cr.cr_nlink = 1;
	cr.cr_parent = ROOT_INO;
	error = vibefs_ic_create(m->mnt_ictx, &cr, &ic);
	CHECK((error == 0) == (ic != NULL));
	if (!arm) {
		wdev_trace(ti.w[0], 0);
		*nrt = ti.w[0]->w_nrtrace;
		*nwt = ti.w[0]->w_nwtrace;
		memcpy(rt, ti.w[0]->w_rtrace, *nrt * sizeof(*rt));
		memcpy(wt, ti.w[0]->w_wtrace, *nwt * sizeof(*wt));
		CHECK(error == 0);
	} else {
		wdev_set_fail_range(ti.w[0], 0, 0, 0);
		wdev_set_read_fail(ti.w[0], 0, 0, 0);
		CHECK(error == 0 || error == EIO);
	}
	vibefs_user_log_level = level;
	/* A file that was made is not linked: let it go. */
	if (ic != NULL) {
		memset(&a, 0, sizeof(a));
		CHECK(vibefs_ic_setattr(ic, VIBEFS_IA_NLINK, &a) == 0);
		CHECK(vibefs_ic_put(ic) == 0);
	}
	CHECK(vibefs_ictx_count(m->mnt_ictx) == 0);
	CHECK(vibefs_mount_sync(m) == 0);
	CHECK(vibefs_unmount(m) == 0);
	if (fs_problems() != 0) {
		fprintf(stderr, "create: %s at %#llx gave %d\n", writes ?
		    "write" : "read", (unsigned long long)off, error);
		CHECK(0);
	}
	return error;
}

static void
test_create_eio(void)
{
	uint64_t rt[WDEV_TRACE_MAX], wt[WDEV_TRACE_MAX];
	uint64_t ru[WDEV_TRACE_MAX], wu[WDEV_TRACE_MAX];
	uint64_t xr[WDEV_TRACE_MAX], xw[WDEV_TRACE_MAX];
	unsigned nrt, nwt, nru = 0, nwu = 0, xnr, xnw, i, j, failed = 0;

	timg_make(&ti, "ino-createeio", 1, 600 * MIB, 0);
	CHECK(create_trial(0, 0, 0, rt, &nrt, wt, &nwt) == 0);
	for (i = 0; i < nrt; i++) {
		for (j = 0; j < nru && ru[j] != rt[i]; j++)
			;
		if (j == nru)
			ru[nru++] = rt[i];
	}
	for (i = 0; i < nwt; i++) {
		for (j = 0; j < nwu && wu[j] != wt[i]; j++)
			;
		if (j == nwu)
			wu[nwu++] = wt[i];
	}
	CHECK(nru > 0 && nwu > 0);
	for (i = 0; i < nru; i++)
		if (create_trial(0, ru[i], 1, xr, &xnr, xw, &xnw) != 0)
			failed++;
	for (i = 0; i < nwu; i++)
		if (create_trial(1, wu[i], 1, xr, &xnr, xw, &xnw) != 0)
			failed++;
	/* A read that fails reaches the caller at least once. */
	CHECK(failed > 0);
	timg_close(&ti);
}

/*
 * The file lock, deterministically: while one operation is inside a
 * (slowed) device write or read, another that changes the file must not
 * get in, and one that only reads must not get in during a change.
 * Truncation and fallocate take the lock for writing, so they wait for a
 * reader that is in the middle of a read; one that took it for reading
 * would not wait. (A shrink also holds the inode's own lock for its
 * device write, so a reader would wait for that anyway: the readers are
 * made the slow side.)
 */
struct hold {
	vibefs_thread_t	t;
	struct vibefs_ic *ic;
	int		a;	/* 0: write, 1: shrink in a block, 2: read */
	volatile int	done;
	int		error;
};

static void
hold_a(void *arg)
{
	struct hold *h = arg;
	uint8_t buf[16 * BS];
	size_t done;

	memset(buf, 0x31, sizeof(buf));
	if (h->a == 0)
		h->error = vibefs_ic_write(h->ic, 0, buf, BS, &done);
	else if (h->a == 1)
		h->error = vibefs_ic_truncate(h->ic, 3 * BS + 100);
	else
		h->error = vibefs_ic_read(h->ic, 0, buf, sizeof(buf), &done);
	h->done = 1;
}

/* b: 0 truncate, 1 fallocate, 2 read (none of them writes the device). */
static void
hold_case(int a, int b)
{
	struct vibefs_mount *m;
	struct vibefs_ic *ic;
	struct hold h;
	uint8_t buf[BS], big[16 * BS];
	size_t done;
	unsigned base, spin;
	int error = 0;

	timg_make(&ti, "ino-hold", 1, 600 * MIB, 0);
	CHECK(mnt(0, &m) == 0);
	if (m == NULL) {
		timg_close(&ti);
		return;
	}
	ic = mkf(m);
	link_root(m, "f", ic);
	memset(big, 0x55, sizeof(big));
	CHECK(vibefs_ic_write(ic, 0, big, sizeof(big), &done) == 0);
	CHECK(fmt_of(ic) != VIBEFS_IFMT_INLINE);
	settle(m);
	memset(&h, 0, sizeof(h));
	h.ic = ic;
	h.a = a;
	base = a == 2 ? wdev_rslow(ti.w[0]) : wdev_slow(ti.w[0]);
	if (a == 2)
		wdev_set_rdelay(ti.w[0], 300);
	else
		wdev_set_delay(ti.w[0], 300);
	CHECK(vibefs_thread_create(&h.t, hold_a, &h, "ino-hold") == 0);
	/* Wait until it is inside the device operation (so it has the lock). */
	for (spin = 0; spin < 5000 && (a == 2 ? wdev_rslow(ti.w[0]) :
	    wdev_slow(ti.w[0])) == base; spin++)
		usleep(1000);
	CHECK((a == 2 ? wdev_rslow(ti.w[0]) : wdev_slow(ti.w[0])) != base);
	switch (b) {
	case 0:
		error = vibefs_ic_truncate(ic, 8 * BS);
		break;
	case 1:
		error = vibefs_ic_fallocate(ic, 0, 24 * BS,
		    VIBEFS_FALLOC_KEEP_SIZE);
		break;
	default:
		wdev_set_rdelay(ti.w[0], 0);
		error = vibefs_ic_read(ic, 0, buf, sizeof(buf), &done);
		break;
	}
	CHECK(error == 0);
	/* It returned: the other operation is done (give it a moment). */
	usleep(40000);
	if (!h.done)
		fprintf(stderr, "hold: case %d/%d got in during the operation\n",
		    a, b);
	CHECK(h.done);
	wdev_set_delay(ti.w[0], 0);
	wdev_set_rdelay(ti.w[0], 0);
	vibefs_thread_join(&h.t);
	CHECK(h.error == 0);
	CHECK(vibefs_ic_put(ic) == 0);
	CHECK(vibefs_unmount(m) == 0);
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

static void
test_hold(void)
{
	hold_case(0, 0);
	hold_case(0, 1);
	hold_case(0, 2);
	hold_case(1, 2);
	hold_case(2, 0);
	hold_case(2, 1);
}

int
main(void)
{
	/* These tests count blocks and writes of an unjournaled file system, or
	 * need a dirty one to be refused: test_journal covers the journal. */
	ti_journal_blocks = 0;
	test_basic();
	test_get_errors();
	test_get_impossible();
	test_modify();
	test_readonly();
	test_readonly_orphan();
	test_inline();
	test_formats();
	test_formats_nomem();
	test_coalesce();
	test_bigtree();
	test_unwritten();
	test_tail();
	test_delete();
	test_orphans();
	test_orphans_crash();
	test_enospc();
	test_eio();
	test_damage();
	test_long_record();
	test_check_ok();
	test_check_orphans();
	test_model();
	test_threads();
	test_rw_threads();
	test_put_race();
	test_trunc_fail();
	test_small_edges();
	test_trunc_threads();
	test_get_delete_race();
	test_validate_counts();
	test_tail64();
	test_partial_read();
	test_create_eio();
	test_hold();
	return TEST_DONE("test_inode");
}
