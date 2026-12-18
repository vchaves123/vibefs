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
 * Model tests of the operations layer (vibefs_vfs.h).
 *
 * An oracle, a POSIX file system kept in memory (names, types, owners,
 * permission bits, flags, link counts, file data, open-but-deleted
 * files), takes the same random operations as the layer, with four
 * credentials (the superuser, an owner with supplementary groups, a
 * stranger, a member of a group). Every operation must give the result
 * and the error the oracle predicts, and the attributes, data and
 * directory listings must agree after it and in full passes. Runs
 * with several seeds unmount and mount in the middle, and vibefs_check
 * must find nothing after each remount and at the end.
 *
 * The other tests here:
 *   - a device that fails every write: the file system goes read-only,
 *     refuses every change with EROFS, still reads, and what had been
 *     confirmed by a sync is on the disk after it is mounted again;
 *   - a disk that fills up: ENOSPC and nothing broken, and the space
 *     comes back;
 *   - threads on names and data, and on appends to one file.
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
#define NOID		((uint32_t)-1)

static const uint8_t host[16] = { 0xa1, 0xa2, 0xa3, 0xa4, 5, 6, 7, 8,
    9, 10, 11, 12, 13, 14, 15, 16 };

static const uint32_t alice_groups[2] = { 2000, 2001 };
static const struct vibefs_cred ROOT = { 0, 0, NULL, 0, 1 };
static const struct vibefs_cred ALICE = { 1000, 1000, alice_groups, 2, 0 };
static const struct vibefs_cred BOB = { 1001, 1001, NULL, 0, 0 };
static const struct vibefs_cred CAROL = { 1002, 2000, NULL, 0, 0 };

static struct timg ti;
static char msg[256];
static struct vibefs_vfs *V;

/*
 * Mounting and checking.
 */

static int
vmount(int mflags)
{
	struct vibefs_mount_args a;
	struct vibefs_vfs_args va;
	int error;

	vibefs_mount_defaults(&a);
	a.ma_flags = mflags;
	a.ma_writeback_ns = 3600000 * MS;
	a.ma_host_id = host;
	a.ma_host_name = "host-a";
	memset(&va, 0, sizeof(va));
	V = NULL;
	error = vibefs_vfs_mount(ti.dev, (unsigned)ti.n, &a, &va, &V, msg,
	    sizeof(msg));
	if (error != 0 && error != EROFS)
		fprintf(stderr, "mount: %s\n", msg);
	return error;
}

static void
report(void *arg, const char *problem)
{
	unsigned *n = arg;

	(*n)++;
	fprintf(stderr, "check: %s\n", problem);
}

/* Problems vibefs_check finds on the disks; -1 if it cannot check. */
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
	return error != 0 ? -1 : (int)n;
}

static void
P(struct vibefs_ic *n)
{
	if (n != NULL)
		CHECK(vibefs_vfs_put(V, n) == 0);
}

/*
 * The oracle.
 */

#define NNODE		400
#define NNAMES		10
#define MAXDATA		32768u
#define OFFMAX		(MAXDATA - 1)

#define T_REG		VIBEFS_S_IFREG
#define T_DIR		VIBEFS_S_IFDIR
#define T_LNK		VIBEFS_S_IFLNK

#define IMMUTABLE	(VIBEFS_UF_IMMUTABLE | VIBEFS_SF_IMMUTABLE)
#define APPENDONLY	(VIBEFS_UF_APPEND | VIBEFS_SF_APPEND)
#define ALL_SF		(VIBEFS_SF_ARCHIVED | VIBEFS_SF_IMMUTABLE | \
			 VIBEFS_SF_APPEND)
#define SUGID		06000

enum {
	OP_CREATE, OP_MKDIR, OP_SYMLINK, OP_LINK, OP_UNLINK, OP_RMDIR,
	OP_RENAME, OP_CHMOD, OP_CHOWN, OP_FLAGS, OP_TRUNC, OP_WRITE,
	OP_READ, OP_LOOKUP, OP_READDIR, OP_ACCESS, OP_N
};
static const char *const opname[OP_N] = {
	"create", "mkdir", "symlink", "link", "unlink", "rmdir", "rename",
	"chmod", "chown", "flags", "truncate", "write", "read", "lookup",
	"readdir", "access"
};
/* Outcomes: 0 ok, then the errors that matter, then the rest. */
enum { RS_OK, RS_ACCES, RS_PERM, RS_EXIST, RS_NOENT, RS_NOTDIR, RS_ISDIR,
    RS_NOTEMPTY, RS_INVAL, RS_OTHER, RS_N };
static unsigned stats[OP_N][RS_N];

static int
bucket(int e)
{
	switch (e) {
	case 0: return RS_OK;
	case EACCES: return RS_ACCES;
	case EPERM: return RS_PERM;
	case EEXIST: return RS_EXIST;
	case ENOENT: return RS_NOENT;
	case ENOTDIR: return RS_NOTDIR;
	case EISDIR: return RS_ISDIR;
	case ENOTEMPTY: return RS_NOTEMPTY;
	case EINVAL: return RS_INVAL;
	default: return RS_OTHER;
	}
}

struct mnode {
	int		used;
	uint16_t	type, perms;
	uint32_t	uid, gid, flags, nlink;	/* nlink: names (files only) */
	uint8_t		*data;
	uint64_t	size;
	int		nch;
	struct { int id; int name; } ch[NNAMES];
	int		parent;
	char		target[16];
	unsigned	tlen;
	struct vibefs_ic *ic;
	vibefs_ino_t	ino;
};

struct model {
	struct mnode	n[NNODE];
	uint64_t	rng;
	uint64_t	seed;
	unsigned	opno;
	unsigned	cur;
	int		ro;		/* the file system is read-only */
	int		inj;		/* an EIO from a write is no mismatch */
	int		stop;		/* an EIO came: stop tracking */
	int		bad;		/* the first mismatch ends the run */
};

static const char *const names[NNAMES] = { "n0", "n1", "n2", "n3", "n4",
    "n5", "n6", "n7", "n8", "n9" };

static const uint16_t fmodes[] = { 0644, 0600, 0666, 0755, 0777, 0640,
    02755, 04755, 06755, 01777, 02000, 0, 0444, 0664 };
static const uint16_t dmodes[] = { 0755, 0700, 0777, 01777, 02775, 0750,
    0555, 0711, 0770, 0 };
static const uint32_t fflags[] = { 0, 0, 0, VIBEFS_UF_IMMUTABLE,
    VIBEFS_UF_APPEND, VIBEFS_UF_NODUMP, VIBEFS_UF_IMMUTABLE |
    VIBEFS_UF_APPEND, VIBEFS_SF_ARCHIVED, VIBEFS_SF_IMMUTABLE,
    VIBEFS_SF_APPEND };

#define NELEM(a)	(sizeof(a) / sizeof((a)[0]))

static unsigned
rnd(struct model *m, unsigned n)
{
	uint64_t x = m->rng;

	x ^= x >> 12;
	x ^= x << 25;
	x ^= x >> 27;
	m->rng = x;
	return (unsigned)(((x * 0x2545f4914f6cdd1dull) >> 33) % n);
}

static const struct vibefs_cred *
pick_cred(struct model *m)
{
	switch (rnd(m, 6)) {
	case 0: return &ROOT;
	case 1: case 5: return &ALICE;
	case 2: return &BOB;
	default: return &CAROL;
	}
}

static int
in_group(const struct vibefs_cred *c, uint32_t gid)
{
	unsigned i;

	if (c->vc_gid == gid)
		return 1;
	for (i = 0; i < c->vc_ngroups; i++)
		if (c->vc_groups[i] == gid)
			return 1;
	return 0;
}

/* The permission rule of the header, written again. */
static int
mperm(const struct vibefs_cred *c, const struct mnode *x, unsigned want)
{
	unsigned bits;

	if (c->vc_super) {
		if ((want & VIBEFS_ACC_X) && x->type != T_DIR &&
		    (x->perms & 0111) == 0)
			return EACCES;
		return 0;
	}
	if (c->vc_uid == x->uid)
		bits = (x->perms >> 6) & 7;
	else if (in_group(c, x->gid))
		bits = (x->perms >> 3) & 7;
	else
		bits = x->perms & 7;
	return (bits & want) == want ? 0 : EACCES;
}

static int
msticky(const struct vibefs_cred *c, const struct mnode *d,
    const struct mnode *f)
{
	if (!(d->perms & 01000) || c->vc_super)
		return 0;
	if (c->vc_uid == f->uid || c->vc_uid == d->uid)
		return 0;
	return EPERM;
}

static int
mchild(const struct model *m, int d, int name)
{
	int i;

	for (i = 0; i < m->n[d].nch; i++)
		if (m->n[d].ch[i].name == name)
			return m->n[d].ch[i].id;
	return -1;
}

static void
add_child(struct model *m, int d, int name, int id)
{
	struct mnode *x = &m->n[d];

	x->ch[x->nch].id = id;
	x->ch[x->nch].name = name;
	x->nch++;
}

static void
del_child(struct model *m, int d, int name)
{
	struct mnode *x = &m->n[d];
	int i;

	for (i = 0; i < x->nch; i++)
		if (x->ch[i].name == name) {
			x->ch[i] = x->ch[x->nch - 1];
			x->nch--;
			return;
		}
}

static unsigned
subdirs(const struct model *m, int d)
{
	unsigned n = 0;
	int i;

	for (i = 0; i < m->n[d].nch; i++)
		if (m->n[m->n[d].ch[i].id].type == T_DIR)
			n++;
	return n;
}

static int
free_slot(const struct model *m)
{
	int i;

	for (i = 0; i < NNODE; i++)
		if (!m->n[i].used)
			return i;
	return -1;
}

static void
drop_node(struct model *m, int id)
{
	struct mnode *x = &m->n[id];

	if (x->ic != NULL)
		P(x->ic);
	free(x->data);
	memset(x, 0, sizeof(*x));
}

/* Picks a node satisfying kind: 0 a directory (mostly), 1 any live node. */
static int
pick_node(struct model *m, int kind)
{
	int ids[NNODE], n = 0, i;

	for (i = 0; i < NNODE; i++) {
		const struct mnode *x = &m->n[i];

		if (!x->used)
			continue;
		if (kind == 0 && rnd(m, 20) != 0 && x->type != T_DIR)
			continue;
		if (kind == 1 && x->type != T_DIR && x->nlink == 0)
			continue;
		if (kind == 2 && (x->type == T_DIR || x->nlink != 0))
			continue;
		if (kind == 3 && x->type != T_REG)
			continue;
		ids[n++] = i;
	}
	if (n == 0)
		return -1;
	return ids[rnd(m, (unsigned)n)];
}

static int
expect(struct model *m, int got, int want)
{
	stats[m->cur][bucket(want)]++;
	if (got == want)
		return 1;
	if (m->inj && got == EIO) {
		m->stop = 1;
		return 0;
	}
	CHECK(got == want);
	fprintf(stderr, "seed %llu op %u (%s): got %d want %d\n",
	    (unsigned long long)m->seed, m->opno, opname[m->cur], got, want);
	m->bad = 1;
	return 0;
}

/* The attributes of the layer and of the oracle agree. */
static void
vnode(struct model *m, int id)
{
	const struct mnode *x = &m->n[id];
	struct vibefs_vattr a;

	if (!x->used || x->ic == NULL)
		return;
	vibefs_vfs_getattr(V, x->ic, &a);
	if (a.va_mode != (uint32_t)(x->type | x->perms) || a.va_uid != x->uid ||
	    a.va_gid != x->gid || a.va_flags != x->flags ||
	    a.va_nlink != (x->type == T_DIR ? 2 + subdirs(m, id) : x->nlink) ||
	    (x->type == T_REG && a.va_size != x->size) ||
	    (x->type == T_LNK && a.va_size != x->tlen)) {
		CHECK(0);
		fprintf(stderr, "seed %llu op %u (%s): node %d: mode %o/%o "
		    "uid %u/%u gid %u/%u flags %x/%x nlink %u/%u size "
		    "%llu/%llu\n", (unsigned long long)m->seed, m->opno,
		    opname[m->cur], id, (unsigned)a.va_mode,
		    (unsigned)(x->type | x->perms), (unsigned)a.va_uid, x->uid,
		    (unsigned)a.va_gid, x->gid, (unsigned)a.va_flags, x->flags,
		    (unsigned)a.va_nlink, x->type == T_DIR ?
		    2 + subdirs(m, id) : x->nlink, (unsigned long long)a.va_size,
		    (unsigned long long)x->size);
		m->bad = 1;
	}
}

static int
read_all(struct vibefs_ic *ic, uint8_t *buf, size_t max, size_t *got)
{
	struct vibefs_vfile *f = NULL;
	int error;

	*got = 0;
	error = vibefs_vfs_open(V, &ROOT, ic, VIBEFS_OPEN_READ, &f);
	if (error != 0)
		return error;
	error = vibefs_vfs_read(V, f, 0, buf, max, got);
	CHECK(vibefs_vfs_close(V, f) == 0);
	return error;
}

static uint8_t rbuf[MAXDATA + 64];

static void
vdata(struct model *m, int id)
{
	const struct mnode *x = &m->n[id];
	size_t got;

	if (x->type != T_REG || x->ic == NULL)
		return;
	if (read_all(x->ic, rbuf, sizeof(rbuf), &got) != 0 || got != x->size ||
	    memcmp(rbuf, x->data, got) != 0) {
		CHECK(0);
		fprintf(stderr, "seed %llu op %u (%s): data of node %d "
		    "differs (size %zu, want %llu)\n",
		    (unsigned long long)m->seed, m->opno, opname[m->cur], id,
		    got, (unsigned long long)x->size);
		m->bad = 1;
	}
}

struct lent {
	char		name[16];
	vibefs_ino_t	ino;
};

struct lst {
	struct lent	e[NNAMES + 2];
	unsigned	n, over;
};

static int
list_fn(void *arg, const struct vibefs_dirent_info *di)
{
	struct lst *l = arg;

	if (l->n >= NNAMES + 2 || di->de_namelen >= sizeof(l->e[0].name)) {
		l->over++;
		return 0;
	}
	memcpy(l->e[l->n].name, di->de_name, di->de_namelen);
	l->e[l->n].name[di->de_namelen] = '\0';
	l->e[l->n].ino = di->de_ino;
	l->n++;
	return 0;
}

/* Does the listing of the layer give what the oracle has in the directory? */
static int
lst_agrees(const struct model *m, int d, const struct lst *l)
{
	const struct mnode *x = &m->n[d];
	unsigned i, j, seen = 0;

	if (l->over != 0 || l->n != (unsigned)x->nch + 2)
		return 0;
	for (i = 0; i < l->n; i++) {
		if (strcmp(l->e[i].name, ".") == 0) {
			if (l->e[i].ino != x->ino)
				return 0;
			seen++;
			continue;
		}
		if (strcmp(l->e[i].name, "..") == 0) {
			if (l->e[i].ino != m->n[x->parent].ino)
				return 0;
			seen++;
			continue;
		}
		for (j = 0; j < (unsigned)x->nch; j++)
			if (strcmp(names[x->ch[j].name], l->e[i].name) == 0)
				break;
		if (j == (unsigned)x->nch ||
		    l->e[i].ino != m->n[x->ch[j].id].ino)
			return 0;
		seen++;
	}
	return seen == l->n;
}

static void
vdir(struct model *m, int d)
{
	struct lst l;
	int eof = 0;

	memset(&l, 0, sizeof(l));
	if (m->n[d].ic == NULL)
		return;
	if (vibefs_vfs_readdir(V, &ROOT, m->n[d].ic, 0, list_fn, &l,
	    &eof) != 0 || !eof || !lst_agrees(m, d, &l)) {
		CHECK(0);
		fprintf(stderr, "seed %llu op %u (%s): listing of node %d "
		    "differs (%u entries, want %d)\n",
		    (unsigned long long)m->seed, m->opno, opname[m->cur], d,
		    l.n, m->n[d].nch + 2);
		m->bad = 1;
	}
}

static void
vlink(struct model *m, int id)
{
	const struct mnode *x = &m->n[id];
	char buf[32];
	size_t len = 0;

	if (x->type != T_LNK || x->ic == NULL)
		return;
	if (vibefs_vfs_readlink(V, x->ic, buf, sizeof(buf), &len) != 0 ||
	    len != x->tlen || memcmp(buf, x->target, len) != 0) {
		CHECK(0);
		fprintf(stderr, "seed %llu: link %d differs\n",
		    (unsigned long long)m->seed, id);
		m->bad = 1;
	}
}

/* Everything the oracle has against everything the layer has. */
static void
vall(struct model *m)
{
	int i;

	for (i = 0; i < NNODE && !m->bad; i++) {
		if (!m->n[i].used)
			continue;
		vnode(m, i);
		vdata(m, i);
		vlink(m, i);
		if (m->n[i].type == T_DIR)
			vdir(m, i);
	}
}

/*
 * The operations.
 */

static void
op_make(struct model *m, int kind)
{
	const struct vibefs_cred *c = pick_cred(m);
	int d = pick_node(m, 0), ni = (int)rnd(m, NNAMES), id, want, got;
	uint16_t type = kind == 0 ? T_REG : kind == 1 ? T_DIR : T_LNK;
	uint16_t mode = kind == 1 ? dmodes[rnd(m, NELEM(dmodes))] :
	    fmodes[rnd(m, NELEM(fmodes))];
	struct vibefs_ic *np = NULL;
	struct mnode *x;
	char tg[16];
	unsigned tl = 1 + rnd(m, 9), i;

	m->cur = kind == 0 ? OP_CREATE : kind == 1 ? OP_MKDIR : OP_SYMLINK;
	id = free_slot(m);
	if (d < 0 || id < 0)
		return;
	for (i = 0; i < tl; i++)
		tg[i] = (char)('a' + (m->opno + i * 3) % 26);
	if (m->ro)
		want = EROFS;
	else if (m->n[d].type != T_DIR)
		want = ENOTDIR;
	else
		want = mperm(c, &m->n[d], VIBEFS_ACC_W | VIBEFS_ACC_X);
	if (want == 0 && (m->n[d].flags & IMMUTABLE))
		want = EPERM;
	if (want == 0 && mchild(m, d, ni) >= 0)
		want = EEXIST;
	if (kind == 0)
		got = vibefs_vfs_create(V, c, m->n[d].ic, names[ni], 2, mode,
		    &np);
	else if (kind == 1)
		got = vibefs_vfs_mkdir(V, c, m->n[d].ic, names[ni], 2, mode,
		    &np);
	else
		got = vibefs_vfs_symlink(V, c, m->n[d].ic, names[ni], 2, tg,
		    tl, &np);
	CHECK((got == 0) == (np != NULL));
	if (!expect(m, got, want) || want != 0) {
		P(np);
		return;
	}
	x = &m->n[id];
	memset(x, 0, sizeof(*x));
	x->used = 1;
	x->type = type;
	x->uid = c->vc_uid;
	x->gid = (m->n[d].perms & 02000) ? m->n[d].gid : c->vc_gid;
	x->perms = type == T_LNK ? 0777 : mode;
	if (type == T_DIR && (m->n[d].perms & 02000))
		x->perms |= 02000;
	else if (!c->vc_super && !in_group(c, x->gid))
		x->perms &= (uint16_t)~02000;
	x->nlink = 1;
	x->parent = d;
	x->ic = np;
	x->ino = vibefs_vfs_ino(np);
	if (type == T_REG) {
		x->data = calloc(1, MAXDATA);
		CHECK(x->data != NULL);
		if (x->data == NULL)
			exit(1);
	} else if (type == T_LNK) {
		memcpy(x->target, tg, tl);
		x->tlen = tl;
	}
	add_child(m, d, ni, id);
	vnode(m, id);
	vnode(m, d);
}

static void
op_link(struct model *m)
{
	const struct vibefs_cred *c = pick_cred(m);
	int d = pick_node(m, 0), t = pick_node(m, 1), ni = (int)rnd(m, NNAMES);
	int want, got;

	m->cur = OP_LINK;
	if (d < 0 || t < 0)
		return;
	if (m->ro)
		want = EROFS;
	else if (m->n[d].type != T_DIR)
		want = ENOTDIR;
	else
		want = mperm(c, &m->n[d], VIBEFS_ACC_W | VIBEFS_ACC_X);
	if (want == 0 && (m->n[d].flags & IMMUTABLE))
		want = EPERM;
	if (want == 0 && (m->n[t].type == T_DIR ||
	    (m->n[t].flags & (IMMUTABLE | APPENDONLY))))
		want = EPERM;
	if (want == 0 && mchild(m, d, ni) >= 0)
		want = EEXIST;
	got = vibefs_vfs_link(V, c, m->n[d].ic, names[ni], 2, m->n[t].ic);
	if (!expect(m, got, want) || want != 0)
		return;
	m->n[t].nlink++;
	add_child(m, d, ni, t);
	vnode(m, t);
	vnode(m, d);
}

/* A name was taken off a node: a file may be left with no names. */
static void
unnamed(struct model *m, int id)
{
	struct mnode *x = &m->n[id];

	if (x->type == T_DIR) {
		drop_node(m, id);
		return;
	}
	x->nlink--;
	vnode(m, id);
}

static void
op_remove(struct model *m, int dirs)
{
	const struct vibefs_cred *c = pick_cred(m);
	int d = pick_node(m, 0), ni = (int)rnd(m, NNAMES), want, got, f;

	m->cur = dirs ? OP_RMDIR : OP_UNLINK;
	if (d < 0)
		return;
	f = m->n[d].type == T_DIR ? mchild(m, d, ni) : -1;
	if (m->ro)
		want = EROFS;
	else if (m->n[d].type != T_DIR)
		want = ENOTDIR;
	else
		want = mperm(c, &m->n[d], VIBEFS_ACC_W | VIBEFS_ACC_X);
	if (want == 0 && f < 0)
		want = ENOENT;
	if (want == 0 && !dirs && m->n[f].type == T_DIR)
		want = EISDIR;
	if (want == 0 && dirs && m->n[f].type != T_DIR)
		want = ENOTDIR;
	if (want == 0 && ((m->n[d].flags | m->n[f].flags) &
	    (IMMUTABLE | APPENDONLY)))
		want = EPERM;
	if (want == 0)
		want = msticky(c, &m->n[d], &m->n[f]);
	if (want == 0 && dirs && m->n[f].nch != 0)
		want = ENOTEMPTY;
	if (dirs)
		got = vibefs_vfs_rmdir(V, c, m->n[d].ic, names[ni], 2);
	else
		got = vibefs_vfs_unlink(V, c, m->n[d].ic, names[ni], 2);
	if (!expect(m, got, want) || want != 0)
		return;
	del_child(m, d, ni);
	unnamed(m, f);
	vnode(m, d);
}

static int
above(const struct model *m, int s, int x)
{
	for (;;) {
		if (x == s)
			return 1;
		if (x == 0)
			return 0;
		x = m->n[x].parent;
	}
}

static void
op_rename(struct model *m)
{
	const struct vibefs_cred *c = pick_cred(m);
	int od = pick_node(m, 0), nd = rnd(m, 3) == 0 ? od : pick_node(m, 0);
	int on = (int)rnd(m, NNAMES), nn = (int)rnd(m, NNAMES);
	int s = -1, t = -1, want = 0, got;
	const struct mnode *O, *N;

	m->cur = OP_RENAME;
	if (od < 0 || nd < 0)
		return;
	O = &m->n[od];
	N = &m->n[nd];
	if (m->ro)
		want = EROFS;
	else if (O->type != T_DIR)
		want = ENOTDIR;
	else
		want = mperm(c, O, VIBEFS_ACC_W | VIBEFS_ACC_X);
	if (want == 0 && nd != od) {
		if (N->type != T_DIR)
			want = ENOTDIR;
		else
			want = mperm(c, N, VIBEFS_ACC_W | VIBEFS_ACC_X);
	}
	if (want == 0) {
		s = mchild(m, od, on);
		t = mchild(m, nd, nn);
		if (s < 0)
			want = ENOENT;
		else if (t == s)
			want = 0;	/* the same file: nothing to do */
		else {
			const struct mnode *S = &m->n[s];

			if ((O->flags & (IMMUTABLE | APPENDONLY)) ||
			    (N->flags & IMMUTABLE) ||
			    (S->flags & (IMMUTABLE | APPENDONLY)))
				want = EPERM;
			if (want == 0 && t >= 0 && ((N->flags & APPENDONLY) ||
			    (m->n[t].flags & (IMMUTABLE | APPENDONLY))))
				want = EPERM;
			if (want == 0)
				want = msticky(c, O, S);
			if (want == 0 && t >= 0)
				want = msticky(c, N, &m->n[t]);
			if (want == 0 && S->type == T_DIR && nd != od)
				want = mperm(c, S, VIBEFS_ACC_W);
			if (want == 0 && S->type == T_DIR && above(m, s, nd))
				want = EINVAL;
			if (want == 0 && t >= 0) {
				if (S->type == T_DIR && m->n[t].type != T_DIR)
					want = ENOTDIR;
				else if (S->type != T_DIR &&
				    m->n[t].type == T_DIR)
					want = EISDIR;
				else if (m->n[t].type == T_DIR &&
				    m->n[t].nch != 0)
					want = ENOTEMPTY;
			}
		}
	}
	got = vibefs_vfs_rename(V, c, O->ic, names[on], 2, N->ic, names[nn],
	    2);
	if (!expect(m, got, want) || want != 0)
		return;
	if (s < 0 || t == s)
		return;
	del_child(m, od, on);
	if (t >= 0) {
		del_child(m, nd, nn);
		unnamed(m, t);
	}
	add_child(m, nd, nn, s);
	if (m->n[s].type == T_DIR)
		m->n[s].parent = nd;
	vnode(m, od);
	vnode(m, nd);
	vnode(m, s);
}

static void
killpriv(const struct vibefs_cred *c, struct mnode *x)
{
	if (!c->vc_super && x->type != T_DIR)
		x->perms &= (uint16_t)~SUGID;
}

static void
op_chmod(struct model *m)
{
	const struct vibefs_cred *c = pick_cred(m);
	int id = pick_node(m, 1);
	uint16_t mode = rnd(m, 2) ? dmodes[rnd(m, NELEM(dmodes))] :
	    fmodes[rnd(m, NELEM(fmodes))];
	struct vibefs_vsetattr sa;
	struct mnode *x;
	int want = 0, got;

	m->cur = OP_CHMOD;
	if (id < 0)
		return;
	x = &m->n[id];
	if (m->ro)
		want = EROFS;
	else if (x->flags & (IMMUTABLE | APPENDONLY))
		want = EPERM;
	else if (!c->vc_super && c->vc_uid != x->uid)
		want = EPERM;
	memset(&sa, 0, sizeof(sa));
	sa.sa_mask = VIBEFS_VA_MODE;
	sa.sa_mode = mode;
	got = vibefs_vfs_setattr(V, c, x->ic, &sa);
	if (!expect(m, got, want) || want != 0)
		return;
	x->perms = mode;
	if (!c->vc_super && !in_group(c, x->gid))
		x->perms &= (uint16_t)~02000;
	vnode(m, id);
}

static void
op_chown(struct model *m)
{
	static const uint32_t uids[] = { NOID, NOID, 0, 1000, 1001, 1002 };
	static const uint32_t gids[] = { NOID, NOID, 0, 1000, 1001, 2000,
	    2001, 3000 };
	const struct vibefs_cred *c = pick_cred(m);
	int id = pick_node(m, 1);
	struct vibefs_vsetattr sa;
	struct mnode *x;
	uint32_t u = uids[rnd(m, NELEM(uids))], g = gids[rnd(m, NELEM(gids))];
	int want = 0, got;

	m->cur = OP_CHOWN;
	if (id < 0)
		return;
	if (u == NOID && g == NOID)
		u = c->vc_uid;
	if (rnd(m, 3) == 0 && !c->vc_super)
		u = NOID;
	if (u == NOID && g == NOID)
		g = c->vc_gid;
	x = &m->n[id];
	memset(&sa, 0, sizeof(sa));
	if (u != NOID)
		sa.sa_mask |= VIBEFS_VA_UID;
	if (g != NOID)
		sa.sa_mask |= VIBEFS_VA_GID;
	sa.sa_uid = u;
	sa.sa_gid = g;
	if (m->ro)
		want = EROFS;
	else if (x->flags & (IMMUTABLE | APPENDONLY))
		want = EPERM;
	else if (!c->vc_super) {
		if (c->vc_uid != x->uid)
			want = EPERM;
		else if (u != NOID && u != x->uid)
			want = EPERM;
		else if (g != NOID && g != x->gid && !in_group(c, g))
			want = EPERM;
	}
	got = vibefs_vfs_setattr(V, c, x->ic, &sa);
	if (!expect(m, got, want) || want != 0)
		return;
	if (u != NOID)
		x->uid = u;
	if (g != NOID)
		x->gid = g;
	killpriv(c, x);
	vnode(m, id);
}

static void
op_flags(struct model *m)
{
	const struct vibefs_cred *c = pick_cred(m);
	int id = pick_node(m, 1);
	uint32_t f = fflags[rnd(m, NELEM(fflags))];
	struct vibefs_vsetattr sa;
	struct mnode *x;
	int want = 0, got;

	m->cur = OP_FLAGS;
	if (id < 0)
		return;
	x = &m->n[id];
	if (m->ro)
		want = EROFS;
	else if (!c->vc_super && c->vc_uid != x->uid)
		want = EPERM;
	else if (!c->vc_super && (((x->flags ^ f) & ALL_SF) != 0 ||
	    (x->flags & (VIBEFS_SF_IMMUTABLE | VIBEFS_SF_APPEND))))
		want = EPERM;
	memset(&sa, 0, sizeof(sa));
	sa.sa_mask = VIBEFS_VA_FLAGS;
	sa.sa_flags = f;
	got = vibefs_vfs_setattr(V, c, x->ic, &sa);
	if (!expect(m, got, want) || want != 0)
		return;
	x->flags = f;
	vnode(m, id);
}

static void
op_trunc(struct model *m)
{
	static const uint64_t sizes[] = { 0, 1, 100, 4095, 4096, 4097, 9000,
	    20000, MAXDATA };
	const struct vibefs_cred *c = pick_cred(m);
	int id = pick_node(m, 1);
	uint64_t size = sizes[rnd(m, NELEM(sizes))];
	struct vibefs_vsetattr sa;
	struct mnode *x;
	int want = 0, got;

	m->cur = OP_TRUNC;
	if (id < 0)
		return;
	x = &m->n[id];
	if (rnd(m, 4) == 0 && x->type == T_REG)
		size = rnd(m, MAXDATA + 1);
	if (m->ro)
		want = EROFS;
	else if (x->flags & (IMMUTABLE | APPENDONLY))
		want = EPERM;
	else if (x->type == T_DIR)
		want = EISDIR;
	else if (x->type != T_REG)
		want = EINVAL;
	else
		want = mperm(c, x, VIBEFS_ACC_W);
	memset(&sa, 0, sizeof(sa));
	sa.sa_mask = VIBEFS_VA_SIZE;
	sa.sa_size = size;
	got = vibefs_vfs_setattr(V, c, x->ic, &sa);
	if (!expect(m, got, want) || want != 0)
		return;
	if (size < x->size)
		memset(x->data + size, 0, (size_t)(x->size - size));
	x->size = size;
	killpriv(c, x);
	vnode(m, id);
	vdata(m, id);
}

static void
op_write(struct model *m)
{
	const struct vibefs_cred *c = pick_cred(m);
	int id = pick_node(m, rnd(m, 5) == 0 ? 2 : 1);
	unsigned oflags = VIBEFS_OPEN_WRITE, ioflags = 0, len, i;
	uint64_t off;
	struct vibefs_vfile *f = NULL;
	struct mnode *x;
	uint8_t buf[6000];
	size_t done = 0;
	int want = 0, got, append;

	m->cur = OP_WRITE;
	if (id < 0)
		return;
	x = &m->n[id];
	if (rnd(m, 3) == 0)
		oflags |= VIBEFS_OPEN_APPEND;
	else if (rnd(m, 4) == 0)
		oflags |= VIBEFS_OPEN_READ;
	else if (rnd(m, 6) == 0)
		ioflags = VIBEFS_IO_APPEND;
	append = (oflags & VIBEFS_OPEN_APPEND) || ioflags != 0;
	off = rnd(m, OFFMAX);
	len = 1 + rnd(m, 5999);
	if (rnd(m, 8) == 0)
		len = 0;
	if (append)
		off = x->size;
	if (off + len > MAXDATA)
		len = off >= MAXDATA ? 0 : (unsigned)(MAXDATA - off);
	for (i = 0; i < len; i++)
		buf[i] = (uint8_t)((m->opno + i * 7) % 251 + 1);
	if (x->type == T_LNK)
		want = ELOOP;
	else if (x->type == T_DIR)
		want = EISDIR;
	else if (m->ro)
		want = EROFS;
	else if (x->flags & IMMUTABLE)
		want = EPERM;
	if (want == 0)
		want = mperm(c, x, VIBEFS_ACC_W |
		    ((oflags & VIBEFS_OPEN_READ) ? VIBEFS_ACC_R : 0));
	if (want == 0 && (x->flags & APPENDONLY) &&
	    !(oflags & VIBEFS_OPEN_APPEND))
		want = EPERM;
	got = vibefs_vfs_open(V, c, x->ic, oflags, &f);
	CHECK((got == 0) == (f != NULL));
	if (!expect(m, got, want) || want != 0) {
		if (f != NULL)
			CHECK(vibefs_vfs_close(V, f) == 0);
		return;
	}
	got = vibefs_vfs_write(V, c, f, (int64_t)off, buf, len, ioflags,
	    &done);
	CHECK(vibefs_vfs_close(V, f) == 0);
	if (!expect(m, got, 0))
		return;
	CHECK(done == len);
	if (len > 0) {
		memcpy(x->data + off, buf, len);
		if (off + len > x->size)
			x->size = off + len;
		killpriv(c, x);
	}
	vnode(m, id);
	vdata(m, id);
}

static void
op_read(struct model *m)
{
	const struct vibefs_cred *c = pick_cred(m);
	int id = pick_node(m, rnd(m, 5) == 0 ? 2 : 1);
	struct vibefs_vfile *f = NULL;
	struct mnode *x;
	size_t got = 0, want_n;
	uint64_t off;
	int want = 0, e;

	m->cur = OP_READ;
	if (id < 0)
		return;
	x = &m->n[id];
	if (x->type == T_LNK)
		want = ELOOP;
	else
		want = mperm(c, x, VIBEFS_ACC_R);
	e = vibefs_vfs_open(V, c, x->ic, VIBEFS_OPEN_READ, &f);
	CHECK((e == 0) == (f != NULL));
	if (!expect(m, e, want) || want != 0) {
		if (f != NULL)
			CHECK(vibefs_vfs_close(V, f) == 0);
		return;
	}
	if (x->type == T_REG) {
		off = rnd(m, (unsigned)x->size + 100);
		e = vibefs_vfs_read(V, f, (int64_t)off, rbuf, 5000, &got);
		want_n = off >= x->size ? 0 : (size_t)(x->size - off);
		if (want_n > 5000)
			want_n = 5000;
		if (expect(m, e, 0)) {
			CHECK(got == want_n);
			CHECK(memcmp(rbuf, x->data + off, got) == 0);
		}
	}
	CHECK(vibefs_vfs_close(V, f) == 0);
}

static void
op_lookup(struct model *m)
{
	const struct vibefs_cred *c = pick_cred(m);
	int d = pick_node(m, 0), ni = (int)rnd(m, NNAMES), want, got, f = -1;
	struct vibefs_ic *np = NULL;

	m->cur = OP_LOOKUP;
	if (d < 0)
		return;
	if (m->n[d].type != T_DIR)
		want = ENOTDIR;
	else {
		want = mperm(c, &m->n[d], VIBEFS_ACC_X);
		f = mchild(m, d, ni);
		if (want == 0 && f < 0)
			want = ENOENT;
	}
	got = vibefs_vfs_lookup(V, c, m->n[d].ic, names[ni], 2, &np);
	CHECK((got == 0) == (np != NULL));
	if (expect(m, got, want) && want == 0)
		CHECK(vibefs_vfs_ino(np) == m->n[f].ino);
	P(np);
}

static void
op_readdir(struct model *m)
{
	const struct vibefs_cred *c = pick_cred(m);
	int d = pick_node(m, 0), want, got, eof = 0;
	struct lst l;

	m->cur = OP_READDIR;
	if (d < 0)
		return;
	if (m->n[d].type != T_DIR)
		want = ENOTDIR;
	else
		want = mperm(c, &m->n[d], VIBEFS_ACC_R);
	memset(&l, 0, sizeof(l));
	got = vibefs_vfs_readdir(V, c, m->n[d].ic, 0, list_fn, &l, &eof);
	if (expect(m, got, want) && want == 0)
		CHECK(eof && lst_agrees(m, d, &l));
}

static void
op_access(struct model *m)
{
	const struct vibefs_cred *c = pick_cred(m);
	int id = pick_node(m, 1);
	unsigned mode = rnd(m, 9);
	const struct mnode *x;
	int want = 0, got;

	m->cur = OP_ACCESS;
	if (id < 0)
		return;
	x = &m->n[id];
	if (mode & ~7u)
		want = EINVAL;
	else {
		if ((mode & VIBEFS_ACC_W) && m->ro)
			want = EROFS;
		else if ((mode & VIBEFS_ACC_W) && (x->flags & IMMUTABLE))
			want = EPERM;
		else if (mode != 0)
			want = mperm(c, x, mode);
	}
	got = vibefs_vfs_access(V, c, x->ic, mode);
	(void)expect(m, got, want);
}

/* Lets go of a file nobody names any more (it was open until now). */
static void
op_release(struct model *m)
{
	int id = pick_node(m, 2);

	if (id >= 0 && rnd(m, 3) == 0)
		drop_node(m, id);
}

static void
step(struct model *m)
{
	unsigned r = rnd(m, 100);

	m->opno++;
	if (r < 12)
		op_make(m, 0);
	else if (r < 19)
		op_make(m, 1);
	else if (r < 22)
		op_make(m, 2);
	else if (r < 28)
		op_link(m);
	else if (r < 37)
		op_remove(m, 0);
	else if (r < 41)
		op_remove(m, 1);
	else if (r < 53)
		op_rename(m);
	else if (r < 58)
		op_chmod(m);
	else if (r < 63)
		op_chown(m);
	else if (r < 66)
		op_flags(m);
	else if (r < 70)
		op_trunc(m);
	else if (r < 82)
		op_write(m);
	else if (r < 88)
		op_read(m);
	else if (r < 92)
		op_lookup(m);
	else if (r < 95)
		op_readdir(m);
	else if (r < 98)
		op_remove(m, 1);
	else
		op_access(m);
	op_release(m);
}

/*
 * Mount handling of the oracle.
 */

/* Takes the references the oracle holds, so the file system can unmount. */
static void
release_all(struct model *m)
{
	int i;

	for (i = 0; i < NNODE; i++) {
		struct mnode *x = &m->n[i];

		if (x->used && x->type != T_DIR && x->nlink == 0) {
			drop_node(m, i);
			continue;
		}
		if (x->ic != NULL) {
			P(x->ic);
			x->ic = NULL;
		}
	}
}

/* Looks every node up again from the root. */
static void
resolve(struct model *m, int d)
{
	int i;

	for (i = 0; i < m->n[d].nch && !m->bad; i++) {
		int id = m->n[d].ch[i].id;
		struct vibefs_ic *ic = NULL;
		struct mnode *x = &m->n[id];

		if (vibefs_vfs_lookup(V, &ROOT, m->n[d].ic,
		    names[m->n[d].ch[i].name], 2, &ic) != 0 || ic == NULL) {
			CHECK(0);
			fprintf(stderr, "seed %llu: node %d is gone\n",
			    (unsigned long long)m->seed, id);
			m->bad = 1;
			return;
		}
		CHECK(vibefs_vfs_ino(ic) == x->ino);
		if (x->ic != NULL) {
			P(ic);
			continue;
		}
		x->ic = ic;
		if (x->type == T_DIR)
			resolve(m, id);
	}
}

static void
remount(struct model *m)
{
	int e;

	release_all(m);
	e = vibefs_vfs_unmount(V, 0);
	CHECK(e == 0);
	V = NULL;
	if (e != 0) {
		m->bad = 1;
		return;
	}
	CHECK(fs_problems() == 0);
	CHECK(vmount(0) == 0);
	if (V == NULL) {
		m->bad = 1;
		return;
	}
	CHECK(vibefs_vfs_root(V, &m->n[0].ic) == 0);
	resolve(m, 0);
}

static void
model_start(struct model *m, uint64_t seed, const char *tag)
{
	struct vibefs_vsetattr sa;

	memset(m, 0, sizeof(*m));
	m->seed = seed;
	m->rng = seed * 0x9e3779b97f4a7c15ull + 1;
	timg_make(&ti, tag, 1, 300 * MIB, 0);
	CHECK(vmount(0) == 0);
	if (V == NULL)
		exit(1);
	CHECK(vibefs_vfs_root(V, &m->n[0].ic) == 0);
	memset(&sa, 0, sizeof(sa));
	sa.sa_mask = VIBEFS_VA_MODE;
	sa.sa_mode = 0777;
	CHECK(vibefs_vfs_setattr(V, &ROOT, m->n[0].ic, &sa) == 0);
	m->n[0].used = 1;
	m->n[0].type = T_DIR;
	m->n[0].perms = 0777;
	m->n[0].ino = vibefs_vfs_ino(m->n[0].ic);
	m->n[0].parent = 0;
}

static void
model_end(struct model *m)
{
	int i;

	if (m->bad) {
		/* The state is not known: let go of everything and stop. */
		for (i = 0; i < NNODE; i++)
			if (m->n[i].used)
				drop_node(m, i);
		(void)vibefs_vfs_unmount(V, 1);
		V = NULL;
		timg_close(&ti);
		return;
	}
	vall(m);
	release_all(m);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(fs_problems() == 0);
	for (i = 0; i < NNODE; i++)
		free(m->n[i].data);
	timg_close(&ti);
}

static void
model_run(uint64_t seed, unsigned nops)
{
	struct model *m = calloc(1, sizeof(*m));
	unsigned i;

	CHECK(m != NULL);
	if (m == NULL)
		return;
	model_start(m, seed, "model");
	for (i = 0; i < nops && !m->bad; i++) {
		step(m);
		if (i % 200 == 199)
			vall(m);
		if (i % 1000 == 999)
			remount(m);
	}
	model_end(m);
	free(m);
}

static void
test_model(void)
{
	unsigned a, b;

	model_run(1, 5000);
	model_run(2, 5000);
	model_run(3, 5000);
	model_run(4, 5000);
	model_run(5, 5000);
	/* Every kind of operation did, and failed in the ways it can. */
	CHECK(stats[OP_CREATE][RS_OK] > 100 && stats[OP_CREATE][RS_EXIST] > 20 &&
	    stats[OP_CREATE][RS_ACCES] > 5 && stats[OP_CREATE][RS_PERM] > 0 &&
	    stats[OP_CREATE][RS_NOTDIR] > 0);
	CHECK(stats[OP_MKDIR][RS_OK] > 50 && stats[OP_MKDIR][RS_ACCES] > 5);
	CHECK(stats[OP_SYMLINK][RS_OK] > 20);
	CHECK(stats[OP_LINK][RS_OK] > 20 && stats[OP_LINK][RS_PERM] > 5 &&
	    stats[OP_LINK][RS_EXIST] > 5);
	CHECK(stats[OP_UNLINK][RS_OK] > 50 && stats[OP_UNLINK][RS_PERM] > 5 &&
	    stats[OP_UNLINK][RS_NOENT] > 20 && stats[OP_UNLINK][RS_ISDIR] > 3 &&
	    stats[OP_UNLINK][RS_ACCES] > 5);
	CHECK(stats[OP_RMDIR][RS_OK] > 6 && stats[OP_RMDIR][RS_NOTEMPTY] > 3 &&
	    stats[OP_RMDIR][RS_NOTDIR] > 3);
	CHECK(stats[OP_RENAME][RS_OK] > 100 && stats[OP_RENAME][RS_NOENT] > 20 &&
	    stats[OP_RENAME][RS_PERM] > 5 && stats[OP_RENAME][RS_ACCES] > 5);
	CHECK(stats[OP_CHMOD][RS_OK] > 50 && stats[OP_CHMOD][RS_PERM] > 10);
	CHECK(stats[OP_CHOWN][RS_OK] > 30 && stats[OP_CHOWN][RS_PERM] > 20);
	CHECK(stats[OP_FLAGS][RS_OK] > 30 && stats[OP_FLAGS][RS_PERM] > 10);
	CHECK(stats[OP_TRUNC][RS_OK] > 30 && stats[OP_TRUNC][RS_ACCES] > 5 &&
	    stats[OP_TRUNC][RS_ISDIR] > 0);
	CHECK(stats[OP_WRITE][RS_OK] > 150 && stats[OP_WRITE][RS_ACCES] > 20 &&
	    stats[OP_WRITE][RS_PERM] > 3);
	CHECK(stats[OP_READ][RS_OK] > 50 && stats[OP_READ][RS_ACCES] > 10);
	CHECK(stats[OP_LOOKUP][RS_OK] > 50 && stats[OP_LOOKUP][RS_NOENT] > 20);
	CHECK(stats[OP_READDIR][RS_OK] > 30);
	CHECK(stats[OP_ACCESS][RS_OK] > 20 && stats[OP_ACCESS][RS_ACCES] > 20);
	if (getenv("VIBEFS_TEST_VERBOSE") != NULL) {
		for (a = 0; a < OP_N; a++) {
			printf("%-9s", opname[a]);
			for (b = 0; b < RS_N; b++)
				printf(" %6u", stats[a][b]);
			printf("\n");
		}
	}
}

/*
 * A device that fails every write. What was confirmed by a sync is on
 * the disk, whatever happened after it; the file system turns read-only
 * on the first failed write, refuses every change with EROFS, and keeps
 * reading; unmounting it says it could not write; a new mount starts
 * over from the confirmed state.
 */

static void
clone_model(struct model *dst, const struct model *src)
{
	int i;

	memcpy(dst, src, sizeof(*dst));
	for (i = 0; i < NNODE; i++) {
		dst->n[i].ic = NULL;
		dst->n[i].data = NULL;
		if (src->n[i].data != NULL) {
			dst->n[i].data = malloc(MAXDATA);
			CHECK(dst->n[i].data != NULL);
			if (dst->n[i].data == NULL)
				exit(1);
			memcpy(dst->n[i].data, src->n[i].data, MAXDATA);
		}
	}
}

static void
test_inject(uint64_t seed)
{
	struct model *m = calloc(1, sizeof(*m)), *snap = calloc(1, sizeof(*snap));
	unsigned i;
	int e;

	CHECK(m != NULL && snap != NULL);
	if (m == NULL || snap == NULL)
		exit(1);
	model_start(m, seed, "inject");
	for (i = 0; i < 600 && !m->bad; i++)
		step(m);
	vall(m);
	/* Nothing is left open: files with no names go. */
	for (i = 0; i < NNODE; i++)
		if (m->n[i].used && m->n[i].type != T_DIR && m->n[i].nlink == 0)
			drop_node(m, (int)i);
	CHECK(vibefs_vfs_sync(V) == 0);
	CHECK(vibefs_vfs_sync(V) == 0);
	CHECK(vibefs_vfs_failed(V) == 0);
	clone_model(snap, m);
	if (m->bad) {
		model_end(m);
		for (i = 0; i < NNODE; i++)
			free(snap->n[i].data);
		free(m);
		free(snap);
		return;
	}
	/* The device fails. The changes go on in the cache until a write is needed. */
	wdev_set_fail(ti.w[0], 1);
	m->inj = 1;
	for (i = 0; i < 300 && !m->stop && !m->bad; i++)
		step(m);
	if (!m->stop) {
		e = vibefs_vfs_sync(V);
		CHECK(e == EIO);
	}
	CHECK(vibefs_vfs_failed(V) == EIO);
	CHECK(vibefs_vfs_rdonly(V));
	/* Read-only now: changes give EROFS; reads work if the oracle knows the state. */
	m->inj = 0;
	m->ro = 1;
	m->bad = 0;
	for (i = 0; i < 400 && !m->bad; i++) {
		if (m->stop) {
			unsigned k = rnd(m, 12);

			m->opno++;
			if (k < 3)
				op_make(m, (int)k);
			else if (k == 3)
				op_link(m);
			else if (k == 4)
				op_remove(m, 0);
			else if (k == 5)
				op_remove(m, 1);
			else if (k == 6)
				op_rename(m);
			else if (k == 7)
				op_chmod(m);
			else if (k == 8)
				op_chown(m);
			else if (k == 9)
				op_flags(m);
			else if (k == 10)
				op_trunc(m);
			else
				op_write(m);
		} else
			step(m);
	}
	if (!m->stop)
		vall(m);
	CHECK(m->bad == 0);
	CHECK(vibefs_vfs_failed(V) == EIO);
	release_all(m);
	for (i = 0; i < NNODE; i++)
		free(m->n[i].data);
	free(m);
	/* The disk stays bad: the unmount cannot write, and says so. */
	CHECK(vibefs_vfs_unmount(V, 0) == EIO);
	V = NULL;
	wdev_set_fail(ti.w[0], 0);
	/* The labels are dirty: a read-write mount needs -f, a read-only one works. */
	{
		int e = vmount(0);

		/* With a journal the dirty labels are mended by replay. */
		if (e == 0) {
			CHECK(vibefs_vfs_unmount(V, 0) == 0);
			V = NULL;
		} else
			CHECK(e == EROFS);
	}
	CHECK(vmount(VIBEFS_MNT_RDONLY) == 0);
	if (V == NULL)
		exit(1);
	CHECK(vibefs_vfs_root(V, &snap->n[0].ic) == 0);
	resolve(snap, 0);
	vall(snap);		/* exactly what was confirmed */
	CHECK(snap->bad == 0);
	release_all(snap);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(fs_problems() == 0);
	/* Forced, read-write: the confirmed state, and the work goes on. */
	CHECK(vmount(VIBEFS_MNT_FORCE) == 0);
	if (V == NULL)
		exit(1);
	CHECK(vibefs_vfs_failed(V) == 0);
	CHECK(vibefs_vfs_root(V, &snap->n[0].ic) == 0);
	resolve(snap, 0);
	vall(snap);
	snap->ro = 0;
	snap->inj = 0;
	snap->stop = 0;
	for (i = 0; i < 600 && !snap->bad; i++)
		step(snap);
	model_end(snap);
	free(snap);
}

/*
 * A disk that fills up: ENOSPC from whatever needs a block, nothing
 * broken, what was written is intact, and removing files gives the
 * space back.
 */

static uint8_t
pat(unsigned id, uint64_t off)
{
	return (uint8_t)((id * 13 + (off >> 7)) % 251 + 1);
}

static int
verify_file(struct vibefs_ic *ic, unsigned id, uint64_t *sizep)
{
	struct vibefs_vattr a;
	static uint8_t buf[1 << 16];
	uint64_t off;
	size_t got, k;

	vibefs_vfs_getattr(V, ic, &a);
	*sizep = a.va_size;
	for (off = 0; off < a.va_size; off += got) {
		struct vibefs_vfile *f = NULL;
		int e = vibefs_vfs_open(V, &ROOT, ic, VIBEFS_OPEN_READ, &f);

		if (e != 0)
			return 0;
		e = vibefs_vfs_read(V, f, (int64_t)off, buf, sizeof(buf), &got);
		CHECK(vibefs_vfs_close(V, f) == 0);
		if (e != 0 || got == 0)
			return 0;
		for (k = 0; k < got; k++)
			if (buf[k] != pat(id, off + k))
				return 0;
	}
	return 1;
}

#define SP_MAXF		400

static void
test_space(void)
{
	static uint8_t buf[1 << 20];
	struct vibefs_ic *root, *f;
	struct vibefs_vstat s0, s1, s2;
	struct vibefs_vsetattr sa;
	unsigned nf = 0, i, nmade = 0, ndirs = 0, chunk;
	uint64_t size;
	int e = 0;
	size_t done;

	timg_make(&ti, "space", 1, 300 * MIB, 0);
	CHECK(vmount(0) == 0);
	if (V == NULL)
		exit(1);
	CHECK(vibefs_vfs_root(V, &root) == 0);
	memset(&sa, 0, sizeof(sa));
	sa.sa_mask = VIBEFS_VA_MODE;
	sa.sa_mode = 0777;
	CHECK(vibefs_vfs_setattr(V, &ROOT, root, &sa) == 0);
	vibefs_vfs_statvfs(V, &s0);
	/* Fill it with files of 4 MiB. */
	while (nf < SP_MAXF && e == 0) {
		char name[16];
		struct vibefs_vfile *of;

		snprintf(name, sizeof(name), "f%u", nf);
		f = NULL;
		e = vibefs_vfs_create(V, &ALICE, root, name, strlen(name),
		    0644, &f);
		if (e != 0)
			break;
		CHECK(vibefs_vfs_open(V, &ALICE, f, VIBEFS_OPEN_WRITE, &of) == 0);
		for (chunk = 0; chunk < 4 && e == 0; chunk++) {
			size_t k;

			for (k = 0; k < sizeof(buf); k++)
				buf[k] = pat(nf, (uint64_t)chunk * sizeof(buf) + k);
			done = 0;
			e = vibefs_vfs_write(V, &ALICE, of,
			    (int64_t)(chunk * sizeof(buf)), buf, sizeof(buf), 0,
			    &done);
			if (e == 0 && done < sizeof(buf)) {
				/* Short: the next one says why. */
				e = vibefs_vfs_write(V, &ALICE, of,
				    (int64_t)(chunk * sizeof(buf) + done),
				    buf + done, sizeof(buf) - done, 0, &done);
				CHECK(e == ENOSPC);
			}
		}
		CHECK(vibefs_vfs_close(V, of) == 0);
		P(f);
		nf++;
	}
	CHECK(e == ENOSPC);
	CHECK(nf > 10 && nf < SP_MAXF);
	vibefs_vfs_statvfs(V, &s1);
	CHECK(s1.vs_bfree < s0.vs_bfree / 10);
	/* The reserve is left: free to the file system, not available to data. */
	CHECK(s1.vs_bavail == 0 && s1.vs_bfree > 0);
	{
		struct vibefs_vusage us;
		unsigned k;

		/* Usage says the same as df: nothing available, on every disk. */
		CHECK(vibefs_mount_usage(vibefs_vfs_mount_of(V), &us) == 0);
		CHECK(us.u_avail == 0 && us.u_free == s1.vs_bfree &&
		    us.u_total == s1.vs_blocks);
		for (k = 0; k < us.u_ndisks; k++)
			CHECK(us.u_disk[k].ud_avail == 0);
	}
	/* Everything that needs a block says ENOSPC; nothing else. */
	for (i = 0; i < 3000; i++) {
		char name[16];

		snprintf(name, sizeof(name), "s%u", i);
		f = NULL;
		e = vibefs_vfs_create(V, &ALICE, root, name, strlen(name), 0644, &f);
		if (e == 0) {
			nmade++;
			P(f);
			continue;
		}
		CHECK(e == ENOSPC && f == NULL);
		break;
	}
	for (i = 0; i < 3000; i++) {
		char name[16];

		snprintf(name, sizeof(name), "d%u", i);
		f = NULL;
		e = vibefs_vfs_mkdir(V, &ALICE, root, name, strlen(name), 0755, &f);
		if (e == 0) {
			ndirs++;
			P(f);
			continue;
		}
		CHECK(e == ENOSPC && f == NULL);
		break;
	}
	/* Names and inodes did not eat the reserve: a removal can still run. */
	vibefs_vfs_statvfs(V, &s2);
	CHECK(s2.vs_bfree + 64 >= vibefs_alloc_reserve_for(s0.vs_blocks));
	/* The files already there are whole. */
	for (i = 0; i < nf; i++) {
		char name[16];

		snprintf(name, sizeof(name), "f%u", i);
		f = NULL;
		CHECK(vibefs_vfs_lookup(V, &ALICE, root, name, strlen(name),
		    &f) == 0);
		if (f == NULL)
			continue;
		CHECK(verify_file(f, i, &size));
		P(f);
	}
	/* Removing gives the space back, with the disk full. */
	for (i = 0; i < nf; i += 2) {
		char name[16];

		snprintf(name, sizeof(name), "f%u", i);
		CHECK(vibefs_vfs_unlink(V, &ALICE, root, name, strlen(name)) == 0);
	}
	CHECK(vibefs_vfs_sync(V) == 0);
	CHECK(vibefs_vfs_sync(V) == 0);
	vibefs_vfs_statvfs(V, &s2);
	CHECK(s2.vs_bfree > s1.vs_bfree + (uint64_t)(nf / 2 - 1) * 1024);
	/* And it can be written again. */
	f = NULL;
	CHECK(vibefs_vfs_create(V, &ALICE, root, "again", 5, 0644, &f) == 0);
	if (f != NULL) {
		struct vibefs_vfile *of = NULL;

		CHECK(vibefs_vfs_open(V, &ALICE, f, VIBEFS_OPEN_WRITE, &of) == 0);
		memset(buf, pat(999, 0), sizeof(buf));
		CHECK(vibefs_vfs_write(V, &ALICE, of, 0, buf, sizeof(buf), 0,
		    &done) == 0 && done == sizeof(buf));
		CHECK(vibefs_vfs_close(V, of) == 0);
		P(f);
	}
	(void)nmade;
	(void)ndirs;
	P(root);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(fs_problems() == 0);
	/* After a mount, the odd-numbered files are still whole. */
	CHECK(vmount(0) == 0);
	if (V == NULL)
		exit(1);
	CHECK(vibefs_vfs_root(V, &root) == 0);
	for (i = 1; i < nf; i += 2) {
		char name[16];

		snprintf(name, sizeof(name), "f%u", i);
		f = NULL;
		CHECK(vibefs_vfs_lookup(V, &ALICE, root, name, strlen(name),
		    &f) == 0);
		if (f == NULL)
			continue;
		CHECK(verify_file(f, i, &size));
		P(f);
	}
	P(root);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

/*
 * Threads.
 */

#define TH_N		4
#define TH_FILES	120
#define TH_APPENDS	300
#define TH_RECLEN	16

struct tw {
	vibefs_thread_t	t;
	struct vibefs_ic *dir, *dir2;
	unsigned	id;
	unsigned	errors;
	uint64_t	rng;
};

static void
fillpat(uint8_t *b, size_t n, unsigned id, unsigned i, size_t base)
{
	size_t k;

	for (k = 0; k < n; k++)
		b[k] = (uint8_t)((id * 31 + i * 7 + base + k) % 251 + 1);
}

static void
tname(char *buf, size_t n, unsigned id, unsigned i, int moved)
{
	snprintf(buf, n, "%c%u_%05u", moved ? 'm' : 't', id, i);
}

static int
th_write(struct vibefs_ic *n, int64_t off, const void *b, size_t len,
    unsigned oflags)
{
	struct vibefs_vfile *f = NULL;
	size_t d = 0;
	int e;

	e = vibefs_vfs_open(V, &ROOT, n, oflags, &f);
	if (e != 0)
		return e;
	e = vibefs_vfs_write(V, &ROOT, f, off, b, len, 0, &d);
	if (e == 0 && d != len)
		e = EIO;
	(void)vibefs_vfs_close(V, f);
	return e;
}

/* Each thread works on names of its own: the end state is known. */
static void
own_worker(void *arg)
{
	struct tw *w = arg;
	char name[32], name2[32];
	uint8_t buf[8192];
	unsigned i;

	for (i = 0; i < TH_FILES; i++) {
		struct vibefs_ic *n = NULL;
		size_t len = 100 + (size_t)i * 37;

		tname(name, sizeof(name), w->id, i, 0);
		tname(name2, sizeof(name2), w->id, i, 1);
		if (vibefs_vfs_create(V, &ROOT, w->dir, name, strlen(name),
		    0644, &n) != 0 || n == NULL) {
			w->errors++;
			continue;
		}
		fillpat(buf, len, w->id, i, 0);
		if (th_write(n, 0, buf, len, VIBEFS_OPEN_WRITE) != 0)
			w->errors++;
		switch (i % 4) {
		case 0:
			fillpat(buf, 50, w->id, i, len);
			if (th_write(n, 0, buf, 50, VIBEFS_OPEN_WRITE |
			    VIBEFS_OPEN_APPEND) != 0)
				w->errors++;
			break;
		case 1:
			if (vibefs_vfs_rename(V, &ROOT, w->dir, name,
			    strlen(name), w->dir, name2, strlen(name2)) != 0)
				w->errors++;
			break;
		case 2:
			if (vibefs_vfs_unlink(V, &ROOT, w->dir, name,
			    strlen(name)) != 0)
				w->errors++;
			break;
		default: {
			struct vibefs_vsetattr sa;

			memset(&sa, 0, sizeof(sa));
			sa.sa_mask = VIBEFS_VA_SIZE;
			sa.sa_size = len / 2;
			if (vibefs_vfs_setattr(V, &ROOT, n, &sa) != 0)
				w->errors++;
			break;
		}
		}
		if (vibefs_vfs_put(V, n) != 0)
			w->errors++;
	}
}

/* Appends of fixed records to one file: they never overlap. */
static void
app_worker(void *arg)
{
	struct tw *w = arg;
	struct vibefs_vfile *f = NULL;
	char rec[TH_RECLEN + 1];
	unsigned i;

	if (vibefs_vfs_open(V, &ALICE, w->dir, VIBEFS_OPEN_WRITE |
	    VIBEFS_OPEN_APPEND, &f) != 0) {
		w->errors++;
		return;
	}
	for (i = 0; i < TH_APPENDS; i++) {
		size_t d = 0;

		snprintf(rec, sizeof(rec), "%02u:%06u.......", w->id, i);
		if (vibefs_vfs_write(V, &ALICE, f, 0, rec, TH_RECLEN, 0,
		    &d) != 0 || d != TH_RECLEN)
			w->errors++;
	}
	(void)vibefs_vfs_close(V, f);
}

static unsigned
trnd(struct tw *w, unsigned n)
{
	uint64_t x = w->rng;

	x ^= x >> 12;
	x ^= x << 25;
	x ^= x >> 27;
	w->rng = x;
	return (unsigned)(((x * 0x2545f4914f6cdd1dull) >> 33) % n);
}

static int
count_fn(void *arg, const struct vibefs_dirent_info *di)
{
	(*(unsigned *)arg)++;
	(void)di;
	return 0;
}

static int
allowed(int e)
{
	return e == 0 || e == EEXIST || e == ENOENT || e == ENOTDIR ||
	    e == EISDIR || e == ENOTEMPTY || e == EINVAL || e == EPERM;
}

/* All the threads on the same names, in two directories, moving directories too. */
static void
fight_worker(void *arg)
{
	struct tw *w = arg;
	unsigned i;

	for (i = 0; i < 1500; i++) {
		struct vibefs_ic *da = trnd(w, 2) ? w->dir : w->dir2;
		struct vibefs_ic *db = trnd(w, 2) ? w->dir : w->dir2;
		char a[8], b[8];
		struct vibefs_ic *n = NULL;
		int e = 0;

		snprintf(a, sizeof(a), "x%u", trnd(w, 6));
		snprintf(b, sizeof(b), "x%u", trnd(w, 6));
		switch (trnd(w, 10)) {
		case 0:
		case 1:
			e = vibefs_vfs_create(V, &ROOT, da, a, strlen(a), 0644, &n);
			break;
		case 2:
			e = vibefs_vfs_mkdir(V, &ROOT, da, a, strlen(a), 0755, &n);
			break;
		case 3:
			e = vibefs_vfs_unlink(V, &ROOT, da, a, strlen(a));
			break;
		case 4:
			e = vibefs_vfs_rmdir(V, &ROOT, da, a, strlen(a));
			break;
		case 5:
		case 6:
			e = vibefs_vfs_rename(V, &ROOT, da, a, strlen(a), db, b,
			    strlen(b));
			break;
		case 7:
			e = vibefs_vfs_lookup(V, &ROOT, da, a, strlen(a), &n);
			if (e == 0) {
				e = vibefs_vfs_link(V, &ROOT, db, b, strlen(b), n);
			}
			break;
		case 8:
			e = vibefs_vfs_lookup(V, &ROOT, da, a, strlen(a), &n);
			if (e == 0) {
				uint8_t buf[2000];

				memset(buf, 'q', sizeof(buf));
				e = th_write(n, (int64_t)trnd(w, 3000), buf,
				    sizeof(buf), VIBEFS_OPEN_WRITE);
				if (e == EISDIR)
					e = 0;
				if (e == 0 && trnd(w, 3) == 0) {
					struct vibefs_vsetattr sa;

					memset(&sa, 0, sizeof(sa));
					sa.sa_mask = VIBEFS_VA_SIZE;
					sa.sa_size = trnd(w, 4000);
					e = vibefs_vfs_setattr(V, &ROOT, n, &sa);
				}
			}
			break;
		default: {
			unsigned cnt = 0;
			int eof;

			e = vibefs_vfs_readdir(V, &ROOT, da, 0, count_fn, &cnt,
			    &eof);
			break;
		}
		}
		if (n != NULL && vibefs_vfs_put(V, n) != 0)
			w->errors++;
		if (!allowed(e)) {
			fprintf(stderr, "fight: unexpected errno %d\n", e);
			w->errors++;
		}
	}
}

static void
run_threads(struct tw *ws, void (*fn)(void *))
{
	unsigned i;

	for (i = 0; i < TH_N; i++)
		CHECK(vibefs_thread_create(&ws[i].t, fn, &ws[i], "model") == 0);
	for (i = 0; i < TH_N; i++)
		vibefs_thread_join(&ws[i].t);
	for (i = 0; i < TH_N; i++)
		CHECK(ws[i].errors == 0);
}

static void
test_threads(void)
{
	struct tw ws[TH_N];
	struct vibefs_ic *root, *d, *d2, *log, *n = NULL;
	struct vibefs_vsetattr sa;
	static uint8_t buf[TH_N * TH_APPENDS * TH_RECLEN + 64], exp[8192];
	unsigned i, k, seq[TH_N];
	size_t got;

	timg_make(&ti, "threads", 1, 300 * MIB, 0);
	CHECK(vmount(0) == 0);
	if (V == NULL)
		exit(1);
	CHECK(vibefs_vfs_root(V, &root) == 0);
	memset(&sa, 0, sizeof(sa));
	sa.sa_mask = VIBEFS_VA_MODE;
	sa.sa_mode = 0777;
	CHECK(vibefs_vfs_setattr(V, &ROOT, root, &sa) == 0);
	CHECK(vibefs_vfs_mkdir(V, &ROOT, root, "own", 3, 0755, &d) == 0);
	CHECK(vibefs_vfs_mkdir(V, &ROOT, root, "fight", 5, 0755, &d2) == 0);
	CHECK(vibefs_vfs_create(V, &ROOT, root, "log", 3, 0666, &log) == 0);
	if (d == NULL || d2 == NULL || log == NULL)
		exit(1);
	memset(ws, 0, sizeof(ws));
	/* Names of their own. */
	for (i = 0; i < TH_N; i++) {
		ws[i].id = i;
		ws[i].dir = d;
		ws[i].dir2 = d2;
		ws[i].rng = 0x9e3779b97f4a7c15ull * (i + 1);
	}
	run_threads(ws, own_worker);
	for (i = 0; i < TH_N; i++) {
		for (k = 0; k < TH_FILES; k++) {
			char name[32], name2[32];
			size_t len = 100 + (size_t)k * 37, want;
			int e1, e2;

			tname(name, sizeof(name), i, k, 0);
			tname(name2, sizeof(name2), i, k, 1);
			e1 = vibefs_vfs_lookup(V, &ROOT, d, name, strlen(name),
			    &n);
			if (n != NULL) {
				P(n);
				n = NULL;
			}
			e2 = vibefs_vfs_lookup(V, &ROOT, d, name2,
			    strlen(name2), &n);
			if (e2 != 0 || k % 4 != 1) {
				P(n);
				n = NULL;
			}
			switch (k % 4) {
			case 0:
				want = len + 50;
				break;
			case 1:
				want = len;
				break;
			case 3:
				want = len / 2;
				break;
			default:
				want = 0;
				break;
			}
			if (k % 4 == 2) {
				CHECK(e1 == ENOENT && e2 == ENOENT);
				continue;
			}
			if (k % 4 == 1) {
				CHECK(e1 == ENOENT && e2 == 0);
			} else {
				CHECK(e1 == 0 && e2 == ENOENT);
				e1 = vibefs_vfs_lookup(V, &ROOT, d, name,
				    strlen(name), &n);
			}
			if (n == NULL)
				continue;
			CHECK(read_all(n, rbuf, sizeof(rbuf), &got) == 0 &&
			    got == want);
			fillpat(exp, len < 8192 ? len : 8192, i, k, 0);
			if (k % 4 == 0)
				fillpat(exp + len, 50, i, k, len);
			CHECK(got <= sizeof(exp) && memcmp(rbuf, exp, got) == 0);
			P(n);
			n = NULL;
		}
	}
	/* Appends. */
	for (i = 0; i < TH_N; i++) {
		ws[i].dir = log;
		ws[i].errors = 0;
	}
	run_threads(ws, app_worker);
	memset(seq, 0, sizeof(seq));
	CHECK(read_all(log, buf, sizeof(buf), &got) == 0);
	CHECK(got == (size_t)TH_N * TH_APPENDS * TH_RECLEN);
	for (k = 0; k + TH_RECLEN <= got; k += TH_RECLEN) {
		char rec[TH_RECLEN + 1];
		unsigned id, sq;

		memcpy(rec, buf + k, TH_RECLEN);
		rec[TH_RECLEN] = '\0';
		if (sscanf(rec, "%2u:%6u", &id, &sq) != 2 || id >= TH_N ||
		    strcmp(rec + 9, ".......") != 0) {
			CHECK(0);
			break;
		}
		CHECK(sq == seq[id]);
		seq[id]++;
	}
	for (i = 0; i < TH_N; i++)
		CHECK(seq[i] == TH_APPENDS);
	/* Everyone on the same names. */
	for (i = 0; i < TH_N; i++) {
		ws[i].dir = d2;
		ws[i].dir2 = d;
		ws[i].errors = 0;
	}
	run_threads(ws, fight_worker);
	P(log);
	P(d2);
	P(d);
	P(root);
	CHECK(vibefs_vfs_unmount(V, 0) == 0);
	V = NULL;
	CHECK(fs_problems() == 0);
	timg_close(&ti);
}

int
main(void)
{
	test_model();
	test_inject(11);
	test_inject(12);
	test_inject(13);
	test_space();
	test_threads();
	return TEST_DONE("test_model");
}
