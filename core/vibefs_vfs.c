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
 * The operations of a mounted file system for the OS layers: see
 * vibefs_vfs.h for the rules, the order of the checks, the read-only
 * state of a failed disk and the locks.
 */

#include "vibefs_alloc.h"
#include "vibefs_cache.h"
#include "vibefs_meta.h"
#include "vibefs_vfs.h"

#define ALL_SF		(VIBEFS_SF_ARCHIVED | VIBEFS_SF_IMMUTABLE | \
			 VIBEFS_SF_APPEND)
#define ALL_FLAGS	(VIBEFS_UF_NODUMP | VIBEFS_UF_IMMUTABLE | \
			 VIBEFS_UF_APPEND | VIBEFS_UF_OPAQUE | ALL_SF)
#define IMMUTABLE	(VIBEFS_UF_IMMUTABLE | VIBEFS_SF_IMMUTABLE)
#define APPENDONLY	(VIBEFS_UF_APPEND | VIBEFS_SF_APPEND)
#define S_ISUID_BIT	04000
#define S_ISGID_BIT	02000
#define S_ISVTX_BIT	01000
#define NSEC_PER_SEC	1000000000u
#define DAY_SEC		86400
#define BLK		4096u

/* A reference that frees a file, held back while frozen. */
struct deferred {
	struct vibefs_ic *ic;
	struct deferred *next;
};

static int drain_one(struct vibefs_vfs *v);
static void reclaim(struct vibefs_vfs *v, uint64_t upto);
static int has_deferred(struct vibefs_vfs *v);

struct vibefs_vfs {
	struct vibefs_mount *vv_mnt;
	struct vibefs_ictx *vv_ix;
	int		vv_flags;
	/* vv_lock: a leaf; protects what follows. */
	vibefs_mutex_t	vv_lock;
	int		vv_failed;	/* errno that made it read-only */
	int		vv_dataerr;	/* EIO once data was lost */
	unsigned	vv_nopen;
	unsigned	vv_busy;	/* puts in progress; see release() */
	/* The gate of a remount (see gate_enter): operations inside, switch. */
	vibefs_cond_t	vv_gate_cv;
	unsigned	vv_ops;
	int		vv_switching;
	struct deferred	*vv_deferred;	/* vv_lock */
};

struct vibefs_vfile {
	struct vibefs_vfs *vf_vfs;
	struct vibefs_ic *vf_ic;
	unsigned	vf_flags;	/* VIBEFS_OPEN_* */
};

/*
 * State and errors.
 */

int
vibefs_vfs_errno(int error)
{
	if (error == ENXIO || error == ENODEV || error == EBADMSG)
		return EIO;
	return error;
}

void
vibefs_vfs_fail(struct vibefs_vfs *v, int error)
{
	int first = 0;

	if (error == 0)
		error = EIO;
	if (vibefs_mount_rdonly(v->vv_mnt))
		return;
	vibefs_mutex_lock(&v->vv_lock);
	if (v->vv_failed == 0) {
		v->vv_failed = error;
		first = 1;
	}
	vibefs_mutex_unlock(&v->vv_lock);
	vibefs_mount_set_failed(v->vv_mnt, error);
	if (first)
		vibefs_os_log(VIBEFS_LOG_ERR, "a disk failed (errno %d): the "
		    "file system is read-only until it is mounted again",
		    error);
}

int
vibefs_vfs_failed(struct vibefs_vfs *v)
{
	int e;

	vibefs_mutex_lock(&v->vv_lock);
	e = v->vv_failed;
	vibefs_mutex_unlock(&v->vv_lock);
	return e;
}

int
vibefs_vfs_rdonly(struct vibefs_vfs *v)
{
	return vibefs_mount_rdonly(v->vv_mnt) || vibefs_vfs_failed(v) != 0 ||
	    vibefs_mount_failed(v->vv_mnt) != 0;
}

/* EROFS for an operation that changes the file system. */
static int
check_writable(struct vibefs_vfs *v)
{
	return vibefs_vfs_rdonly(v) ? EROFS : 0;
}

/*
 * ENOSPC for an operation that adds a name or an inode when only the
 * reserve is left (see vibefs_alloc_room): what removes things must still
 * be able to run, and it needs the reserve for its new tree.
 */
static int
room_check(struct vibefs_vfs *v)
{
	struct vibefs_alloc *a = v->vv_mnt->mnt_alloc;

	return a != NULL && !vibefs_alloc_room(a) ? ENOSPC : 0;
}

/*
 * The gate of a remount. Every operation that can reach the allocator,
 * the writer or the mode of the mount (everything that reads or writes
 * file data, names or attributes, puts a node, syncs or asks for space)
 * enters it for its whole duration, and the switch of vibefs_vfs_remount
 * waits until none is inside and keeps new ones out until it is done, so
 * that the allocator, the mode and the inode layer change with nothing
 * running on them. An operation must not call another one that enters
 * (the inner one would wait for a switch that waits for the outer one):
 * the ones here call the forms without the gate; and a function an
 * operation calls back (the one readdir gives entries to) must not call an
 * operation either. vv_lock is the only lock of the gate and is a leaf.
 *
 * n (VIBEFS_TXN_*) is how many blocks of metadata the operation may make
 * dirty: it waits for a commit if the transaction has no room for them. An
 * operation without a bound enters and leaves many times (struct
 * vibefs_step). Leaving takes the same n.
 */
static void
gate_enter(struct vibefs_vfs *v, unsigned n)
{
	vibefs_mutex_lock(&v->vv_lock);
	while (v->vv_switching)
		vibefs_cond_wait(&v->vv_gate_cv, &v->vv_lock);
	v->vv_ops++;
	vibefs_mutex_unlock(&v->vv_lock);
	/* Held still while the journal takes a transaction. */
	vibefs_mount_txn_enter_n(v->vv_mnt, n);
}

static void
gate_leave(struct vibefs_vfs *v, unsigned n)
{
	vibefs_mount_txn_leave_n(v->vv_mnt, n);
	vibefs_mutex_lock(&v->vv_lock);
	if (--v->vv_ops == 0 && v->vv_switching)
		vibefs_cond_broadcast(&v->vv_gate_cv);
	vibefs_mutex_unlock(&v->vv_lock);
}

/*
 * The gate of an operation that changes the file system: it also waits
 * while the file system is frozen for a snapshot.  Reading goes on. What
 * a freeze held back goes first, each file in a transaction of its own.
 */
static void
gate_enter_w(struct vibefs_vfs *v, unsigned n)
{
	int frozen;

	for (;;) {
		gate_enter(v, n);
		/* Set only while no operation runs: stable inside one. */
		frozen = vibefs_mount_frozen(v->vv_mnt);
		if (!frozen && !drain_one(v))
			return;
		gate_leave(v, n);
		if (frozen)
			vibefs_mount_thaw_wait(v->vv_mnt);
	}
}

/* The end of an operation that may have deleted a file. */
static void
gate_leave_w(struct vibefs_vfs *v, unsigned n)
{
	gate_leave(v, n);
	reclaim(v, VIBEFS_RECLAIM_MINE);
}

static void
thawed(void *arg)
{
	struct vibefs_vfs *v = arg;
	int error = vibefs_mount_failed(v->vv_mnt), more;

	/* The labels could not be written: read-only here too. */
	if (error != 0)
		vibefs_vfs_fail(v, error);
	do {
		gate_enter(v, VIBEFS_TXN_SMALL);
		more = !vibefs_mount_frozen(v->vv_mnt) && drain_one(v);
		gate_leave_w(v, VIBEFS_TXN_SMALL);
	} while (more);
	/* Those that the freeze cut half way. */
	reclaim(v, VIBEFS_RECLAIM_ALL);
}

/*
 * The gate of a sync: it commits the journal, which waits for the operations
 * between enter and leave of the transaction gate, so it must not be one.
 */
static void
gate_enter_sync(struct vibefs_vfs *v)
{
	vibefs_mutex_lock(&v->vv_lock);
	while (v->vv_switching)
		vibefs_cond_wait(&v->vv_gate_cv, &v->vv_lock);
	v->vv_ops++;
	vibefs_mutex_unlock(&v->vv_lock);
}

static void
gate_leave_sync(struct vibefs_vfs *v)
{
	vibefs_mutex_lock(&v->vv_lock);
	if (--v->vv_ops == 0 && v->vv_switching)
		vibefs_cond_broadcast(&v->vv_gate_cv);
	vibefs_mutex_unlock(&v->vv_lock);
}

/*
 * The result of an operation: what the layers below said, as the OS
 * wants it. A disk that is not there, or a write that failed for good,
 * makes the file system read-only.
 */
static int
done(struct vibefs_vfs *v, int error, int mutating)
{
	if (error == ENXIO || error == ENODEV || (mutating && error == EIO))
		vibefs_vfs_fail(v, error);
	return vibefs_vfs_errno(error);
}

/*
 * Permissions.
 */

static int
in_group(const struct vibefs_cred *cr, uint32_t gid)
{
	unsigned i;

	if (cr->vc_gid == gid)
		return 1;
	if (cr->vc_groups == NULL)
		return 0;
	for (i = 0; i < cr->vc_ngroups; i++)
		if (cr->vc_groups[i] == gid)
			return 1;
	return 0;
}

static unsigned
type_of(const struct vibefs_iattr *a)
{
	return a->ia_mode & VIBEFS_S_IFMT;
}

/* Are all the permissions in want (VIBEFS_ACC_*) given to the caller? */
static int
perm_ok(const struct vibefs_cred *cr, const struct vibefs_iattr *a,
    unsigned want)
{
	unsigned bits;

	if (cr->vc_super) {
		/* Execute needs an x bit, except on directories. */
		if ((want & VIBEFS_ACC_X) && type_of(a) != VIBEFS_S_IFDIR &&
		    (a->ia_mode & 0111) == 0)
			return EACCES;
		return 0;
	}
	if (cr->vc_uid == a->ia_uid)
		bits = (a->ia_mode >> 6) & 7;
	else if (in_group(cr, a->ia_gid))
		bits = (a->ia_mode >> 3) & 7;
	else
		bits = a->ia_mode & 7;
	return (bits & want) == want ? 0 : EACCES;
}

/* The checks of access(2) and of opening: read-only, immutable, bits. */
static int
access_check(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    const struct vibefs_iattr *a, unsigned mode)
{
	unsigned t = type_of(a);

	if (mode & ~7u)
		return EINVAL;
	if (mode & VIBEFS_ACC_W) {
		if ((t == VIBEFS_S_IFREG || t == VIBEFS_S_IFDIR ||
		    t == VIBEFS_S_IFLNK) && vibefs_vfs_rdonly(v))
			return EROFS;
		if (a->ia_flags & IMMUTABLE)
			return EPERM;
	}
	if (mode != 0)
		return perm_ok(cr, a, mode);
	return 0;
}

/* The directory a name operation works in: a directory, writable and searchable. */
static int
dir_check(const struct vibefs_cred *cr, struct vibefs_ic *dir,
    struct vibefs_iattr *da, unsigned want)
{
	vibefs_ic_getattr(dir, da);
	if (type_of(da) != VIBEFS_S_IFDIR)
		return ENOTDIR;
	return perm_ok(cr, da, want);
}

/* The sticky bit: removing from such a directory needs to own it or the file. */
static int
sticky_check(const struct vibefs_cred *cr, const struct vibefs_iattr *da,
    const struct vibefs_iattr *fa)
{
	if (!(da->ia_mode & S_ISVTX_BIT) || cr->vc_super)
		return 0;
	if (cr->vc_uid == fa->ia_uid || cr->vc_uid == da->ia_uid)
		return 0;
	return EPERM;
}

/*
 * Mount and unmount.
 */

int
vibefs_vfs_mount(struct vibefs_dev *const *devs, unsigned ndevs,
    const struct vibefs_mount_args *ma, const struct vibefs_vfs_args *va,
    struct vibefs_vfs **vp, char *msg, size_t msglen)
{
	struct vibefs_vfs *v;
	struct vibefs_mount *m;
	struct vibefs_ic *root;
	int error;

	*vp = NULL;
	error = vibefs_mount(devs, ndevs, ma, &m, msg, msglen);
	if (error != 0)
		return error;
	v = vibefs_os_alloc(sizeof(*v));
	if (v == NULL) {
		snprintf(msg, msglen, "out of memory");
		(void)vibefs_unmount(m);
		return ENOMEM;
	}
	v->vv_mnt = m;
	v->vv_ix = m->mnt_ictx;
	v->vv_flags = va->va_flags;
	vibefs_mutex_init(&v->vv_lock);
	vibefs_cond_init(&v->vv_gate_cv);
	vibefs_mount_set_thawed_hook(v->vv_mnt, thawed, v);
	error = vibefs_dir_root(v->vv_ix, VIBEFS_SUBVOL_ROOT_ID, &root);
	if (error != 0) {
		snprintf(msg, msglen, "the root directory cannot be opened "
		    "(errno %d)", error);
		vibefs_cond_destroy(&v->vv_gate_cv);
		vibefs_mutex_destroy(&v->vv_lock);
		vibefs_os_free(v, sizeof(*v));
		(void)vibefs_unmount(m);
		return vibefs_vfs_errno(error);
	}
	(void)vibefs_ic_put(root);
	*vp = v;
	return 0;
}

int
vibefs_vfs_unmount(struct vibefs_vfs *v, int force)
{
	unsigned nopen, busy, nodes;
	int error, switching, dataerr;

	/*
	 * The nodes are counted first: a put that left none has raised
	 * vv_busy before, so the count of busy below sees it.
	 */
	/* A snapshot may be under way: only a forced unmount ends it. */
	if (vibefs_mount_removing(v->vv_mnt)) {
		if (!force)
			return EBUSY;
		vibefs_mount_remove_stop(v->vv_mnt);
	}
	if (vibefs_mount_frozen(v->vv_mnt)) {
		if (!force)
			return EBUSY;
		(void)vibefs_mount_ext_thaw(v->vv_mnt);
	}
	if (has_deferred(v)) {
		gate_enter_w(v, VIBEFS_TXN_SMALL);
		gate_leave_w(v, VIBEFS_TXN_SMALL);
	}
	reclaim(v, VIBEFS_RECLAIM_ALL);
	nodes = vibefs_ictx_count(v->vv_ix);
	vibefs_mutex_lock(&v->vv_lock);
	nopen = v->vv_nopen;
	busy = v->vv_busy;
	switching = v->vv_switching || v->vv_ops != 0;
	vibefs_mutex_unlock(&v->vv_lock);
	/* A remount in progress, or an operation inside the gate, is use. */
	if (switching || (!force && (nopen != 0 || busy != 0 || nodes != 0)))
		return EBUSY;
	dataerr = v->vv_dataerr;
	error = vibefs_unmount(v->vv_mnt);
	if (error == 0)
		error = dataerr;
	vibefs_cond_destroy(&v->vv_gate_cv);
	vibefs_mutex_destroy(&v->vv_lock);
	vibefs_os_free(v, sizeof(*v));
	return vibefs_vfs_errno(error);
}

int
vibefs_vfs_remount(struct vibefs_vfs *v, int rdonly, int flags, char *msg,
    size_t msglen)
{
	int error, e;

	msg[0] = '\0';
	vibefs_mutex_lock(&v->vv_lock);
	/* One switch at a time, then the operations inside finish. */
	while (v->vv_switching)
		vibefs_cond_wait(&v->vv_gate_cv, &v->vv_lock);
	v->vv_switching = 1;
	while (v->vv_ops != 0)
		vibefs_cond_wait(&v->vv_gate_cv, &v->vv_lock);
	vibefs_mutex_unlock(&v->vv_lock);

	/* The operations are out: none can start a map now. */
	if (rdonly && vibefs_ictx_pending(v->vv_ix) != 0) {
		snprintf(msg, msglen, "data is still being written");
		error = EBUSY;
	} else
		error = vibefs_mount_remount(v->vv_mnt, rdonly, flags, msg,
		    msglen);
	/* A switch that left the mount failed (labels lost): say so here too. */
	e = vibefs_mount_failed(v->vv_mnt);
	vibefs_mutex_lock(&v->vv_lock);
	if (error != 0 && e != 0 && v->vv_failed == 0)
		v->vv_failed = e;
	v->vv_switching = 0;
	vibefs_cond_broadcast(&v->vv_gate_cv);
	vibefs_mutex_unlock(&v->vv_lock);
	return vibefs_vfs_errno(error);
}

void
vibefs_vfs_drop(struct vibefs_vfs *v)
{
	vibefs_mount_drop(v->vv_mnt);
	vibefs_cond_destroy(&v->vv_gate_cv);
	vibefs_mutex_destroy(&v->vv_lock);
	vibefs_os_free(v, sizeof(*v));
}

uint32_t
vibefs_vfs_data_unit(struct vibefs_vfs *v)
{
	return vibefs_ictx_data_unit(v->vv_ix);
}

struct vibefs_mount *
vibefs_vfs_mount_of(struct vibefs_vfs *v)
{
	return v->vv_mnt;
}

/*
 * Nodes and file handles.
 */

int
vibefs_vfs_root(struct vibefs_vfs *v, struct vibefs_ic **np)
{
	int error;

	*np = NULL;
	gate_enter(v, VIBEFS_TXN_READ);
	error = done(v, vibefs_dir_root(v->vv_ix, VIBEFS_SUBVOL_ROOT_ID, np),
	    0);
	gate_leave(v, VIBEFS_TXN_READ);
	return error;
}

/*
 * Drops a reference, for put and for close (dec: it also ends an open
 * file). The unmount without force goes ahead when no node is held, and
 * the put that drops the last reference still has to tell the state of
 * the file system about a failure, which needs v: vv_busy, raised before
 * the reference goes and lowered after v was last used, keeps the
 * unmount away until then.
 */
static int
release_ng(struct vibefs_vfs *v, struct vibefs_ic *ic, int dec)
{
	int error;

	vibefs_mutex_lock(&v->vv_lock);
	v->vv_busy++;
	if (dec)
		v->vv_nopen--;
	vibefs_mutex_unlock(&v->vv_lock);
	error = done(v, vibefs_ic_put(ic), 1);
	vibefs_mutex_lock(&v->vv_lock);
	v->vv_busy--;
	vibefs_mutex_unlock(&v->vv_lock);
	return error;
}

/*
 * Inside the gate, not frozen: one of the files that were held back goes
 * now. 0: there was none.
 */
static int
drain_one(struct vibefs_vfs *v)
{
	struct deferred *d;

	vibefs_mutex_lock(&v->vv_lock);
	d = v->vv_deferred;
	if (d != NULL)
		v->vv_deferred = d->next;
	vibefs_mutex_unlock(&v->vv_lock);
	if (d == NULL)
		return 0;
	(void)release_ng(v, d->ic, 0);
	vibefs_os_free(d, sizeof(*d));
	return 1;
}

/*
 * Outside the gate: frees the blocks of the big files that were deleted,
 * one transaction at a time. Whoever deletes does it, so that the space is
 * free (after a sync) when the call returns, and nobody else pays for it;
 * upto: vibefs_ictx_reclaim_next. Frozen: the thaw comes here. A file system
 * that failed leaves them to the next mount.
 */
static void
reclaim(struct vibefs_vfs *v, uint64_t upto)
{
	while (!vibefs_mount_frozen(v->vv_mnt) &&
	    vibefs_ictx_reclaim_next(v->vv_ix, upto)) {
		gate_enter(v, VIBEFS_TXN_FULL);
		if (!vibefs_mount_frozen(v->vv_mnt))
			(void)done(v, vibefs_ictx_reclaim_step(v->vv_ix, upto,
			    vibefs_vfs_rdonly(v)), 1);
		gate_leave(v, VIBEFS_TXN_FULL);
	}
}

/*
 * The same, as an operation of its own: inside the gate.  The reference
 * that would free a file in a frozen file system is kept for later, so
 * that nobody waits in a close; without memory for that, it waits.
 */
static int
release(struct vibefs_vfs *v, struct vibefs_ic *ic, int dec)
{
	struct vibefs_iattr a;
	struct deferred *d;
	int error;

	gate_enter(v, VIBEFS_TXN_SMALL);
	vibefs_ic_getattr(ic, &a);
	if (a.ia_nlink == 0 && vibefs_mount_frozen(v->vv_mnt)) {
		d = vibefs_os_alloc(sizeof(*d));
		if (d != NULL) {
			d->ic = ic;
			vibefs_mutex_lock(&v->vv_lock);
			if (dec)
				v->vv_nopen--;
			d->next = v->vv_deferred;
			v->vv_deferred = d;
			vibefs_mutex_unlock(&v->vv_lock);
			gate_leave(v, VIBEFS_TXN_SMALL);
			return 0;
		}
		gate_leave(v, VIBEFS_TXN_SMALL);
		gate_enter_w(v, VIBEFS_TXN_SMALL);
	}
	error = release_ng(v, ic, dec);
	gate_leave_w(v, VIBEFS_TXN_SMALL);
	return error;
}

/* Is something held back? */
static int
has_deferred(struct vibefs_vfs *v)
{
	int has;

	vibefs_mutex_lock(&v->vv_lock);
	has = v->vv_deferred != NULL;
	vibefs_mutex_unlock(&v->vv_lock);
	return has;
}

int
vibefs_vfs_put(struct vibefs_vfs *v, struct vibefs_ic *node)
{
	return release(v, node, 0);
}

vibefs_ino_t
vibefs_vfs_ino(const struct vibefs_ic *node)
{
	return vibefs_ic_ino(node);
}

/*
 * A node found by number must be in the tree that is mounted: a disk can
 * hold other subvolumes (format), which this version does not show.
 */
static int
in_subvol(struct vibefs_ic *ic)
{
	struct vibefs_iattr a;

	vibefs_ic_getattr(ic, &a);
	return a.ia_subvol == VIBEFS_SUBVOL_ROOT_ID;
}

static int
vget_ng(struct vibefs_vfs *v, vibefs_ino_t ino, struct vibefs_ic **np)
{
	int error;

	*np = NULL;
	error = vibefs_ic_get(v->vv_ix, ino, np);
	if (error == EINVAL || error == EPERM)
		return ENOENT;
	if (error != 0)
		return done(v, error, 0);
	if (!in_subvol(*np)) {
		(void)release_ng(v, *np, 0);
		*np = NULL;
		return ENOENT;
	}
	return 0;
}

/* Inside the gate: the put of a node that is refused can delete it. */
int
vibefs_vfs_vget(struct vibefs_vfs *v, vibefs_ino_t ino, struct vibefs_ic **np)
{
	int error;

	gate_enter(v, VIBEFS_TXN_SMALL);
	error = vget_ng(v, ino, np);
	gate_leave_w(v, VIBEFS_TXN_SMALL);
	return error;
}

int
vibefs_vfs_fh_make(struct vibefs_ic *node, uint8_t fh[VIBEFS_FH_SIZE])
{
	struct vibefs_iattr a;
	unsigned i;

	vibefs_ic_getattr(node, &a);
	for (i = 0; i < 8; i++) {
		fh[i] = (uint8_t)(a.ia_ino >> (8 * i));
		fh[8 + i] = (uint8_t)(a.ia_gen >> (8 * i));
	}
	for (i = 0; i < 4; i++)
		fh[16 + i] = (uint8_t)(a.ia_subvol >> (8 * i));
	return 0;
}

static int
fh_get_ng(struct vibefs_vfs *v, const uint8_t *fh, size_t len,
    struct vibefs_ic **np)
{
	uint64_t ino = 0, gen = 0;
	uint32_t subvol = 0;
	unsigned i;
	int error;

	*np = NULL;
	if (len != VIBEFS_FH_SIZE)
		return ESTALE;
	for (i = 0; i < 8; i++) {
		ino |= (uint64_t)fh[i] << (8 * i);
		gen |= (uint64_t)fh[8 + i] << (8 * i);
	}
	for (i = 0; i < 4; i++)
		subvol |= (uint32_t)fh[16 + i] << (8 * i);
	if (subvol != VIBEFS_SUBVOL_ROOT_ID)
		return ESTALE;
	error = vibefs_ic_get_gen(v->vv_ix, ino, gen, np);
	if (error == ENOENT || error == EINVAL || error == EPERM)
		return ESTALE;
	if (error != 0)
		return done(v, error, 0);
	if (!in_subvol(*np)) {
		(void)release_ng(v, *np, 0);
		*np = NULL;
		return ESTALE;
	}
	return 0;
}

int
vibefs_vfs_fh_get(struct vibefs_vfs *v, const uint8_t *fh, size_t len,
    struct vibefs_ic **np)
{
	int error;

	gate_enter(v, VIBEFS_TXN_SMALL);
	error = fh_get_ng(v, fh, len, np);
	gate_leave_w(v, VIBEFS_TXN_SMALL);
	return error;
}

/*
 * Attributes.
 */

uint32_t
vibefs_vfs_nlink(struct vibefs_ic *node)
{
	return vibefs_ic_nlink(node);
}

void
vibefs_vfs_getattr(struct vibefs_vfs *v, struct vibefs_ic *node,
    struct vibefs_vattr *va)
{
	struct vibefs_iattr a;
	uint64_t blocks;

	vibefs_ic_getattr(node, &a);
	memset(va, 0, sizeof(*va));
	va->va_ino = a.ia_ino;
	va->va_gen = a.ia_gen;
	va->va_subvol = a.ia_subvol;
	va->va_mode = a.ia_mode;
	va->va_type = (a.ia_mode & VIBEFS_S_IFMT) >> 12;
	va->va_nlink = a.ia_nlink;
	va->va_uid = a.ia_uid;
	va->va_gid = a.ia_gid;
	va->va_rdev_major = a.ia_rdev_major;
	va->va_rdev_minor = a.ia_rdev_minor;
	if (type_of(&a) == VIBEFS_S_IFDIR) {
		/* The inode keeps 0; stat shows a size that grows with it. */
		blocks = a.ia_blocks == 0 ? 1 : a.ia_blocks;
		va->va_size = blocks > UINT64_MAX / BLK ? UINT64_MAX :
		    blocks * BLK;
	} else
		va->va_size = a.ia_size;
	va->va_blocks = a.ia_blocks > UINT64_MAX / (BLK / 512) ? UINT64_MAX :
	    a.ia_blocks * (BLK / 512);
	va->va_blksize = v->vv_mnt->mnt_fs->fs_dpb * BLK;
	va->va_flags = a.ia_flags;
	va->va_cio = (a.ia_iflags & VIBEFS_IF_CIO) != 0;
	va->va_atime = a.ia_atime;
	va->va_mtime = a.ia_mtime;
	va->va_ctime = a.ia_ctime;
	va->va_btime = a.ia_btime;
}

struct sa_arg {
	const struct vibefs_cred *cr;
	const struct vibefs_vsetattr *sa;
	unsigned	mask;		/* what the caller asks for */
	int		killpriv;	/* the size changed: clear setuid/setgid */
	int		fwrite;		/* the file is open for writing */
	struct vibefs_timespec now;
};

/*
 * The decision of vibefs_vfs_setattr, under the lock of the inode: see
 * the header for the rules.
 */
static int
sa_decide(void *arg, const struct vibefs_iattr *cur, unsigned *mask,
    struct vibefs_iattr *next)
{
	struct sa_arg *x = arg;
	const struct vibefs_cred *cr = x->cr;
	const struct vibefs_vsetattr *sa = x->sa;
	const unsigned m = x->mask;
	const int super = cr->vc_super;
	const int owner = cr->vc_uid == cur->ia_uid;
	const unsigned type = type_of(cur);
	const unsigned others = m & (VIBEFS_VA_MODE | VIBEFS_VA_UID |
	    VIBEFS_VA_GID | VIBEFS_VA_SIZE | VIBEFS_VA_ATIME |
	    VIBEFS_VA_MTIME | VIBEFS_VA_ATIME_NOW | VIBEFS_VA_MTIME_NOW);
	unsigned out = 0, perms;
	uint32_t ngid = cur->ia_gid;
	int error, changed = 0;

	*mask = 0;
	if (m & VIBEFS_VA_FLAGS) {
		if ((sa->sa_flags & ~(uint32_t)ALL_FLAGS) != 0)
			return EINVAL;
		if (!owner && !super)
			return EPERM;
		if (!super && (((cur->ia_flags ^ sa->sa_flags) & ALL_SF) != 0 ||
		    (cur->ia_flags & (VIBEFS_SF_IMMUTABLE | VIBEFS_SF_APPEND))))
			return EPERM;
		out |= VIBEFS_IA_FLAGS;
		next->ia_flags = sa->sa_flags;
	}
	if (others != 0 && (cur->ia_flags & (IMMUTABLE | APPENDONLY)))
		return EPERM;
	if (m & VIBEFS_VA_SIZE) {
		if (type == VIBEFS_S_IFDIR)
			return EISDIR;
		if (type != VIBEFS_S_IFREG)
			return EINVAL;
		/* An open file that was opened for writing is the permission. */
		error = x->fwrite ? 0 : perm_ok(cr, cur, VIBEFS_ACC_W);
		if (error != 0)
			return error;
		if (sa->sa_size > (uint64_t)INT64_MAX)
			return EFBIG;
	}
	if ((m & (VIBEFS_VA_ATIME | VIBEFS_VA_MTIME)) && !owner && !super)
		return EPERM;
	if ((m & (VIBEFS_VA_ATIME_NOW | VIBEFS_VA_MTIME_NOW)) && !owner &&
	    !super) {
		error = perm_ok(cr, cur, VIBEFS_ACC_W);
		if (error != 0)
			return error;
	}
	if (m & (VIBEFS_VA_UID | VIBEFS_VA_GID)) {
		if (!super) {
			if (!owner)
				return EPERM;
			if ((m & VIBEFS_VA_UID) && sa->sa_uid != cur->ia_uid)
				return EPERM;
			if ((m & VIBEFS_VA_GID) && sa->sa_gid != cur->ia_gid &&
			    !in_group(cr, sa->sa_gid))
				return EPERM;
		}
		if (m & VIBEFS_VA_UID) {
			out |= VIBEFS_IA_UID;
			next->ia_uid = sa->sa_uid;
		}
		if (m & VIBEFS_VA_GID) {
			out |= VIBEFS_IA_GID;
			next->ia_gid = ngid = sa->sa_gid;
		}
	}
	if ((m & VIBEFS_VA_MODE) && !owner && !super)
		return EPERM;
	/* Changing the owner or the size takes setuid and setgid away. */
	perms = cur->ia_mode & VIBEFS_S_PERMS;
	if ((x->killpriv || (m & (VIBEFS_VA_UID | VIBEFS_VA_GID))) && !super &&
	    type != VIBEFS_S_IFDIR && (perms & (S_ISUID_BIT | S_ISGID_BIT))) {
		perms &= ~(unsigned)(S_ISUID_BIT | S_ISGID_BIT);
		changed = 1;
	}
	if (m & VIBEFS_VA_MODE) {
		perms = sa->sa_mode & VIBEFS_S_PERMS;
		if (!super && !in_group(cr, ngid))
			perms &= ~(unsigned)S_ISGID_BIT;
		changed = 1;
	}
	if (changed) {
		out |= VIBEFS_IA_MODE;
		next->ia_mode = (uint16_t)(type | perms);
	}
	if (m & VIBEFS_VA_ATIME) {
		out |= VIBEFS_IA_ATIME;
		next->ia_atime = sa->sa_atime;
	} else if (m & VIBEFS_VA_ATIME_NOW) {
		out |= VIBEFS_IA_ATIME;
		next->ia_atime = x->now;
	}
	if (m & VIBEFS_VA_MTIME) {
		out |= VIBEFS_IA_MTIME;
		next->ia_mtime = sa->sa_mtime;
	} else if (m & VIBEFS_VA_MTIME_NOW) {
		out |= VIBEFS_IA_MTIME;
		next->ia_mtime = x->now;
	}
	*mask = out;
	return 0;
}

static int
setattr_common_ng(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *node, const struct vibefs_vsetattr *sa, int fwrite,
    struct vibefs_step *st)
{
	struct sa_arg x;
	int error, later;

	st->st_more = 0;
	if (sa->sa_mask == 0)
		return 0;
	if ((sa->sa_mask & ~0x1ffu) != 0)
		return EINVAL;
	error = check_writable(v);
	if (error != 0)
		/* The size is set: the next mount ends the rest. */
		return st->st_started ? 0 : error;
	if (((sa->sa_mask & VIBEFS_VA_ATIME) &&
	    sa->sa_atime.ts_nsec >= NSEC_PER_SEC) ||
	    ((sa->sa_mask & VIBEFS_VA_MTIME) &&
	    sa->sa_mtime.ts_nsec >= NSEC_PER_SEC))
		return EINVAL;
	memset(&x, 0, sizeof(x));
	x.cr = cr;
	x.sa = sa;
	x.mask = sa->sa_mask;
	x.fwrite = fwrite;
	vibefs_os_realtime(&x.now);
	if (x.now.ts_nsec >= NSEC_PER_SEC)
		x.now.ts_nsec = NSEC_PER_SEC - 1;
	if (sa->sa_mask & VIBEFS_VA_SIZE) {
		/*
		 * The size is set with the locks of the file, and the
		 * decision is made under them: a change of flags cannot
		 * come between the check and the truncation, and the
		 * attributes are stored before the data goes (see
		 * vibefs_ic_truncate_modify).
		 */
		x.killpriv = 1;
		later = st->st_started;
		error = done(v, vibefs_ic_truncate_modify_step(node,
		    sa->sa_size, sa_decide, &x, st), 1);
		return later ? 0 : error;
	}
	return done(v, vibefs_ic_modify(node, sa_decide, &x), 1);
}

static int
setattr_common(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *node, const struct vibefs_vsetattr *sa, int fwrite)
{
	struct vibefs_step st = VIBEFS_STEP_INIT;
	int error = 0, e, size = (sa->sa_mask & VIBEFS_VA_SIZE) != 0;
	unsigned n = size ? VIBEFS_TXN_FULL : VIBEFS_TXN_SMALL;

	if (size)
		vibefs_ic_long_enter(node);
	do {
		gate_enter_w(v, n);
		e = setattr_common_ng(v, cr, node, sa, fwrite, &st);
		if (error == 0)
			error = e;
		if (error == 0 && !st.st_more &&
		    (sa->sa_mask & (VIBEFS_VA_MTIME | VIBEFS_VA_MTIME_NOW)))
			vibefs_ic_keep_mtime(node);
		gate_leave_w(v, n);
	} while (st.st_more);
	if (size)
		vibefs_ic_long_leave(node);
	return error;
}

int
vibefs_vfs_setattr(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *node, const struct vibefs_vsetattr *sa)
{
	return setattr_common(v, cr, node, sa, 0);
}

int
vibefs_vfs_fsetattr(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_vfile *f, const struct vibefs_vsetattr *sa)
{
	return setattr_common(v, cr, f->vf_ic, sa,
	    (f->vf_flags & VIBEFS_OPEN_WRITE) != 0);
}

int
vibefs_vfs_access(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *node, unsigned mode)
{
	struct vibefs_iattr a;

	vibefs_ic_getperm(node, &a);
	return access_check(v, cr, &a, mode);
}

/*
 * Access times: relatime unless the mount says otherwise. A failure
 * to write the time is not an error of the read that caused it.
 */
static int
ts_le(const struct vibefs_timespec *a, const struct vibefs_timespec *b)
{
	return a->ts_sec < b->ts_sec ||
	    (a->ts_sec == b->ts_sec && a->ts_nsec <= b->ts_nsec);
}

static void
atime_update(struct vibefs_vfs *v, struct vibefs_ic *node)
{
	struct vibefs_iattr a;
	struct vibefs_timespec now;
	int due;

	if ((v->vv_flags & VIBEFS_VFS_NOATIME) || vibefs_vfs_rdonly(v) ||
	    vibefs_mount_frozen(v->vv_mnt))
		return;
	vibefs_ic_getattr(node, &a);
	if (v->vv_flags & VIBEFS_VFS_STRICTATIME)
		due = 1;
	else {
		vibefs_os_realtime(&now);
		due = ts_le(&a.ia_atime, &a.ia_mtime) ||
		    ts_le(&a.ia_atime, &a.ia_ctime) ||
		    (now.ts_sec > a.ia_atime.ts_sec &&
		    now.ts_sec - a.ia_atime.ts_sec >= DAY_SEC);
	}
	if (due)
		(void)vibefs_ic_touch(node, VIBEFS_IC_ATIME);
}

/*
 * Names.
 */

static int
op_lookup(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *dir, const char *name, size_t namelen,
    struct vibefs_ic **np)
{
	struct vibefs_iattr da;
	struct vibefs_ic *n = NULL;
	int error;

	error = dir_check(cr, dir, &da, VIBEFS_ACC_X);
	if (error == 0)
		error = vibefs_dir_lookup(dir, name, namelen, &n);
	if (np != NULL)
		*np = n;
	else if (n != NULL)
		(void)release_ng(v, n, 0);
	return done(v, error, 0);
}

int
vibefs_vfs_lookup(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *dir, const char *name, size_t namelen,
    struct vibefs_ic **np)
{
	int error;

	gate_enter(v, VIBEFS_TXN_SMALL);
	error = op_lookup(v, cr, dir, name, namelen, np);
	gate_leave_w(v, VIBEFS_TXN_SMALL);
	return error;
}

/*
 * Makes a file of any kind; target is for links.
 */
static int
make_ng(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *dir, const char *name, size_t namelen, uint16_t type, uint16_t mode,
    uint32_t rmaj, uint32_t rmin, const char *target, size_t targetlen,
    struct vibefs_ic **np)
{
	struct vibefs_icreate c;
	struct vibefs_iattr da;
	struct vibefs_ic *n = NULL;
	unsigned perms;
	int error;

	if (np != NULL)
		*np = NULL;
	error = check_writable(v);
	if (error != 0)
		return error;
	error = dir_check(cr, dir, &da, VIBEFS_ACC_W | VIBEFS_ACC_X);
	if (error != 0)
		return error;
	if (da.ia_flags & IMMUTABLE)
		return EPERM;
	error = room_check(v);
	if (error != 0)
		return error;
	if ((type == VIBEFS_S_IFCHR || type == VIBEFS_S_IFBLK) &&
	    !cr->vc_super)
		return EPERM;
	memset(&c, 0, sizeof(c));
	c.cr_uid = cr->vc_uid;
	c.cr_gid = ((v->vv_flags & VIBEFS_VFS_BSDGROUPS) ||
	    (da.ia_mode & S_ISGID_BIT)) ? da.ia_gid : cr->vc_gid;
	perms = mode & (type == VIBEFS_S_IFLNK ? 0777 : VIBEFS_S_PERMS);
	if (type == VIBEFS_S_IFDIR && (da.ia_mode & S_ISGID_BIT))
		perms |= S_ISGID_BIT;
	else if (!cr->vc_super && !in_group(cr, c.cr_gid))
		perms &= ~(unsigned)S_ISGID_BIT;
	c.cr_mode = (uint16_t)(type | perms);
	c.cr_iflags = da.ia_iflags & VIBEFS_IF_CIO;
	c.cr_rdev_major = rmaj;
	c.cr_rdev_minor = rmin;
	if (target != NULL)
		error = vibefs_dir_symlink(dir, name, namelen, target,
		    targetlen, &c, &n);
	else
		error = vibefs_dir_create(dir, name, namelen, &c, &n);
	if (np != NULL)
		*np = n;
	else if (n != NULL)
		(void)vibefs_ic_put(n);
	return done(v, error, 1);
}

static int
make(struct vibefs_vfs *v, const struct vibefs_cred *cr, struct vibefs_ic *dir,
    const char *name, size_t namelen, uint16_t type, uint16_t mode,
    uint32_t rmaj, uint32_t rmin, const char *target, size_t targetlen,
    struct vibefs_ic **np)
{
	int error;

	gate_enter_w(v, VIBEFS_TXN_SMALL);
	error = make_ng(v, cr, dir, name, namelen, type, mode, rmaj, rmin,
	    target, targetlen, np);
	gate_leave_w(v, VIBEFS_TXN_SMALL);
	return error;
}

int
vibefs_vfs_create(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *dir, const char *name, size_t namelen, uint16_t mode,
    struct vibefs_ic **np)
{
	return make(v, cr, dir, name, namelen, VIBEFS_S_IFREG, mode, 0, 0, NULL,
	    0, np);
}

int
vibefs_vfs_mkdir(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *dir, const char *name, size_t namelen, uint16_t mode,
    struct vibefs_ic **np)
{
	return make(v, cr, dir, name, namelen, VIBEFS_S_IFDIR, mode, 0, 0, NULL,
	    0, np);
}

int
vibefs_vfs_mknod(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *dir, const char *name, size_t namelen, uint16_t type,
    uint16_t mode, uint32_t rmaj, uint32_t rmin, struct vibefs_ic **np)
{
	if (np != NULL)
		*np = NULL;
	switch (type) {
	case VIBEFS_S_IFREG:
	case VIBEFS_S_IFIFO:
	case VIBEFS_S_IFSOCK:
		if (rmaj != 0 || rmin != 0)
			return EINVAL;
		break;
	case VIBEFS_S_IFCHR:
	case VIBEFS_S_IFBLK:
		break;
	default:
		return EINVAL;
	}
	return make(v, cr, dir, name, namelen, type, mode, rmaj, rmin, NULL, 0,
	    np);
}

int
vibefs_vfs_symlink_mode(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *dir, const char *name, size_t namelen,
    const char *target, size_t targetlen, uint16_t mode,
    struct vibefs_ic **np)
{
	return make(v, cr, dir, name, namelen, VIBEFS_S_IFLNK, mode, 0, 0,
	    target, targetlen, np);
}

int
vibefs_vfs_symlink(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *dir, const char *name, size_t namelen,
    const char *target, size_t targetlen, struct vibefs_ic **np)
{
	return vibefs_vfs_symlink_mode(v, cr, dir, name, namelen, target,
	    targetlen, 0777, np);
}

static int
op_readlink(struct vibefs_vfs *v, struct vibefs_ic *node, void *buf,
    size_t bufsize, size_t *lenp)
{
	struct vibefs_iattr a;
	int error;

	*lenp = 0;
	vibefs_ic_getattr(node, &a);
	if (type_of(&a) != VIBEFS_S_IFLNK)
		return EINVAL;
	error = vibefs_ic_read(node, 0, buf, bufsize, lenp);
	if (error == 0)
		atime_update(v, node);
	return done(v, error, 0);
}

int
vibefs_vfs_readlink(struct vibefs_vfs *v, struct vibefs_ic *node, void *buf,
    size_t bufsize, size_t *lenp)
{
	int error;

	gate_enter(v, VIBEFS_TXN_READ);
	error = op_readlink(v, node, buf, bufsize, lenp);
	gate_leave(v, VIBEFS_TXN_READ);
	return error;
}

static int
op_link(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *dir, const char *name, size_t namelen,
    struct vibefs_ic *target)
{
	struct vibefs_iattr da, ta;
	int error;

	error = check_writable(v);
	if (error != 0)
		return error;
	error = dir_check(cr, dir, &da, VIBEFS_ACC_W | VIBEFS_ACC_X);
	if (error != 0)
		return error;
	if (da.ia_flags & IMMUTABLE)
		return EPERM;
	error = room_check(v);
	if (error != 0)
		return error;
	vibefs_ic_getattr(target, &ta);
	if (type_of(&ta) == VIBEFS_S_IFDIR ||
	    (ta.ia_flags & (IMMUTABLE | APPENDONLY)))
		return EPERM;
	return done(v, vibefs_dir_link(dir, name, namelen, target), 1);
}

int
vibefs_vfs_link(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *dir, const char *name, size_t namelen,
    struct vibefs_ic *target)
{
	int error;

	gate_enter_w(v, VIBEFS_TXN_SMALL);
	error = op_link(v, cr, dir, name, namelen, target);
	gate_leave_w(v, VIBEFS_TXN_SMALL);
	return error;
}

/* The checks of unlink and rmdir, under the lock of names. */
struct rm_arg {
	const struct vibefs_cred *cr;
};

static int
rm_guard(void *arg, struct vibefs_ic *dir, struct vibefs_ic *file,
    struct vibefs_ic *ndir, struct vibefs_ic *tgt)
{
	const struct rm_arg *x = arg;
	struct vibefs_iattr da, fa;
	int error;

	(void)ndir;
	(void)tgt;
	vibefs_ic_getattr(dir, &da);
	vibefs_ic_getattr(file, &fa);
	error = perm_ok(x->cr, &da, VIBEFS_ACC_W | VIBEFS_ACC_X);
	if (error != 0)
		return error;
	if ((da.ia_flags & (IMMUTABLE | APPENDONLY)) ||
	    (fa.ia_flags & (IMMUTABLE | APPENDONLY)))
		return EPERM;
	return sticky_check(x->cr, &da, &fa);
}

static int
op_unlink(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *dir, const char *name, size_t namelen)
{
	struct rm_arg x;
	struct vibefs_iattr da;
	int error;

	error = check_writable(v);
	if (error != 0)
		return error;
	error = dir_check(cr, dir, &da, VIBEFS_ACC_W | VIBEFS_ACC_X);
	if (error != 0)
		return error;
	x.cr = cr;
	return done(v, vibefs_dir_unlink_g(dir, name, namelen, rm_guard, &x),
	    1);
}

int
vibefs_vfs_unlink(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *dir, const char *name, size_t namelen)
{
	int error;

	gate_enter_w(v, VIBEFS_TXN_SMALL);
	error = op_unlink(v, cr, dir, name, namelen);
	gate_leave_w(v, VIBEFS_TXN_SMALL);
	return error;
}

static int
op_rmdir(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *dir, const char *name, size_t namelen)
{
	struct rm_arg x;
	struct vibefs_iattr da;
	int error;

	error = check_writable(v);
	if (error != 0)
		return error;
	error = dir_check(cr, dir, &da, VIBEFS_ACC_W | VIBEFS_ACC_X);
	if (error != 0)
		return error;
	x.cr = cr;
	return done(v, vibefs_dir_rmdir_g(dir, name, namelen, rm_guard, &x),
	    1);
}

int
vibefs_vfs_rmdir(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *dir, const char *name, size_t namelen)
{
	int error;

	gate_enter_w(v, VIBEFS_TXN_SMALL);
	error = op_rmdir(v, cr, dir, name, namelen);
	gate_leave_w(v, VIBEFS_TXN_SMALL);
	return error;
}

/* The checks of rename, under the lock of names. */
static int
mv_guard(void *arg, struct vibefs_ic *odir, struct vibefs_ic *src,
    struct vibefs_ic *ndir, struct vibefs_ic *tgt)
{
	const struct rm_arg *x = arg;
	const struct vibefs_cred *cr = x->cr;
	struct vibefs_iattr oa, na, sa, ta;
	int error;

	vibefs_ic_getattr(odir, &oa);
	if (ndir == odir)
		na = oa;
	else
		vibefs_ic_getattr(ndir, &na);
	vibefs_ic_getattr(src, &sa);
	error = perm_ok(cr, &oa, VIBEFS_ACC_W | VIBEFS_ACC_X);
	if (error == 0 && ndir != odir)
		error = perm_ok(cr, &na, VIBEFS_ACC_W | VIBEFS_ACC_X);
	if (error != 0)
		return error;
	/* Taking a name out of an append-only directory is removing it. */
	if ((oa.ia_flags & (IMMUTABLE | APPENDONLY)) ||
	    (na.ia_flags & IMMUTABLE) ||
	    (sa.ia_flags & (IMMUTABLE | APPENDONLY)))
		return EPERM;
	if (tgt != NULL) {
		vibefs_ic_getattr(tgt, &ta);
		if ((na.ia_flags & APPENDONLY) ||
		    (ta.ia_flags & (IMMUTABLE | APPENDONLY)))
			return EPERM;
	}
	error = sticky_check(cr, &oa, &sa);
	if (error == 0 && tgt != NULL)
		error = sticky_check(cr, &na, &ta);
	if (error != 0)
		return error;
	/* A directory that changes parent has its ".." rewritten. */
	if (type_of(&sa) == VIBEFS_S_IFDIR && ndir != odir)
		return perm_ok(cr, &sa, VIBEFS_ACC_W);
	return 0;
}

static int
op_rename2(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *odir, const char *oname, size_t onamelen,
    struct vibefs_ic *ndir, const char *nname, size_t nnamelen,
    unsigned flags)
{
	struct rm_arg x;
	struct vibefs_iattr da;
	int error;

	if ((flags & ~(unsigned)VIBEFS_RENAME_NOREPLACE) != 0)
		return EINVAL;
	error = check_writable(v);
	if (error != 0)
		return error;
	error = dir_check(cr, odir, &da, VIBEFS_ACC_W | VIBEFS_ACC_X);
	if (error == 0 && ndir != odir)
		error = dir_check(cr, ndir, &da, VIBEFS_ACC_W | VIBEFS_ACC_X);
	if (error != 0)
		return error;
	x.cr = cr;
	return done(v, vibefs_dir_rename_gf(odir, oname, onamelen, ndir, nname,
	    nnamelen, (flags & VIBEFS_RENAME_NOREPLACE) ?
	    VIBEFS_DIR_RENAME_NOREPLACE : 0, mv_guard, &x), 1);
}

int
vibefs_vfs_rename2(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *odir, const char *oname, size_t onamelen,
    struct vibefs_ic *ndir, const char *nname, size_t nnamelen,
    unsigned flags)
{
	int error;

	gate_enter_w(v, VIBEFS_TXN_FULL);
	error = op_rename2(v, cr, odir, oname, onamelen, ndir, nname,
	    nnamelen, flags);
	gate_leave_w(v, VIBEFS_TXN_FULL);
	return error;
}

int
vibefs_vfs_rename(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *odir, const char *oname, size_t onamelen,
    struct vibefs_ic *ndir, const char *nname, size_t nnamelen)
{
	return vibefs_vfs_rename2(v, cr, odir, oname, onamelen, ndir, nname,
	    nnamelen, 0);
}

static int
op_readdir(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *dir, uint64_t cookie, vibefs_dir_fn fn, void *arg,
    int *eof)
{
	struct vibefs_iattr da;
	int error;

	*eof = 0;
	error = dir_check(cr, dir, &da, VIBEFS_ACC_R);
	if (error == 0)
		error = vibefs_dir_read(dir, cookie, fn, arg, eof);
	if (error == 0)
		atime_update(v, dir);
	return done(v, error, 0);
}

int
vibefs_vfs_readdir(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *dir, uint64_t cookie, vibefs_dir_fn fn, void *arg,
    int *eof)
{
	int error;

	gate_enter(v, VIBEFS_TXN_READ);
	error = op_readdir(v, cr, dir, cookie, fn, arg, eof);
	gate_leave(v, VIBEFS_TXN_READ);
	return error;
}

/*
 * Open files and data.
 */

/*
 * The open file is the one in *sparep if there is one (taken: *sparep
 * becomes NULL), else it is allocated.
 */
static int
open_with_ng(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *node, unsigned oflags, struct vibefs_vfile **sparep,
    struct vibefs_vfile **fp)
{
	struct vibefs_vfile *f;
	struct vibefs_iattr a;
	unsigned want = 0, t;
	int error;

	*fp = NULL;
	if ((oflags & ~(unsigned)(VIBEFS_OPEN_READ | VIBEFS_OPEN_WRITE |
	    VIBEFS_OPEN_APPEND | VIBEFS_OPEN_CREATED)) != 0 ||
	    !(oflags & (VIBEFS_OPEN_READ | VIBEFS_OPEN_WRITE)) ||
	    ((oflags & VIBEFS_OPEN_APPEND) && !(oflags & VIBEFS_OPEN_WRITE)))
		return EINVAL;
	vibefs_ic_getattr(node, &a);
	t = type_of(&a);
	if (t == VIBEFS_S_IFLNK)
		return ELOOP;
	if (t != VIBEFS_S_IFREG && t != VIBEFS_S_IFDIR)
		return ENXIO;
	if (t == VIBEFS_S_IFDIR && (oflags & VIBEFS_OPEN_WRITE))
		return EISDIR;
	if (oflags & VIBEFS_OPEN_READ)
		want |= VIBEFS_ACC_R;
	if (oflags & VIBEFS_OPEN_WRITE)
		want |= VIBEFS_ACC_W;
	if (oflags & VIBEFS_OPEN_CREATED)
		error = ((want & VIBEFS_ACC_W) && vibefs_vfs_rdonly(v)) ?
		    EROFS : 0;
	else
		error = access_check(v, cr, &a, want);
	if (error != 0)
		return error;
	if ((oflags & VIBEFS_OPEN_WRITE) && (a.ia_flags & APPENDONLY) &&
	    !(oflags & VIBEFS_OPEN_APPEND))
		return EPERM;
	f = *sparep;
	*sparep = NULL;
	if (f == NULL)
		f = vibefs_os_alloc(sizeof(*f));
	if (f == NULL)
		return ENOMEM;
	f->vf_vfs = v;
	f->vf_ic = node;
	f->vf_flags = oflags & ~(unsigned)VIBEFS_OPEN_CREATED;
	vibefs_ic_ref(node);
	vibefs_mutex_lock(&v->vv_lock);
	v->vv_nopen++;
	vibefs_mutex_unlock(&v->vv_lock);
	*fp = f;
	return 0;
}

static int
open_with(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *node, unsigned oflags, struct vibefs_vfile **sparep,
    struct vibefs_vfile **fp)
{
	int error;

	gate_enter(v, VIBEFS_TXN_READ);
	error = open_with_ng(v, cr, node, oflags, sparep, fp);
	gate_leave(v, VIBEFS_TXN_READ);
	return error;
}

int
vibefs_vfs_open(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *node, unsigned oflags, struct vibefs_vfile **fp)
{
	struct vibefs_vfile *none = NULL;

	return open_with(v, cr, node, oflags, &none, fp);
}

struct vibefs_vfile *
vibefs_vfs_vfile_reserve(void)
{
	return vibefs_os_alloc(sizeof(struct vibefs_vfile));
}

void
vibefs_vfs_vfile_release(struct vibefs_vfile *spare)
{
	if (spare != NULL)
		vibefs_os_free(spare, sizeof(*spare));
}

int
vibefs_vfs_open_reserved(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *node, unsigned oflags, struct vibefs_vfile *spare,
    struct vibefs_vfile **fp)
{
	int error = open_with(v, cr, node, oflags, &spare, fp);

	vibefs_vfs_vfile_release(spare);	/* not used on a failure */
	return error;
}

int
vibefs_vfs_close(struct vibefs_vfs *v, struct vibefs_vfile *f)
{
	struct vibefs_ic *ic = f->vf_ic;

	int error;

	vibefs_os_free(f, sizeof(*f));
	error = release(v, ic, 1);
	return error != 0 ? error : vibefs_vfs_data_error(v);
}

struct vibefs_ic *
vibefs_vfs_file_node(struct vibefs_vfile *f)
{
	return f->vf_ic;
}

static int
op_read(struct vibefs_vfs *v, struct vibefs_vfile *f, int64_t off,
    void *buf, size_t len, size_t *donep)
{
	int error;

	*donep = 0;
	if (!(f->vf_flags & VIBEFS_OPEN_READ))
		return EBADF;
	if (off < 0)
		return EINVAL;
	error = vibefs_ic_read(f->vf_ic, (uint64_t)off, buf, len, donep);
	if (error == 0)
		atime_update(v, f->vf_ic);
	return done(v, error, 0);
}

int
vibefs_vfs_read(struct vibefs_vfs *v, struct vibefs_vfile *f, int64_t off,
    void *buf, size_t len, size_t *donep)
{
	int error;

	gate_enter(v, VIBEFS_TXN_READ);
	error = op_read(v, f, off, buf, len, donep);
	gate_leave(v, VIBEFS_TXN_READ);
	return error;
}

int
vibefs_vfs_read_touch(struct vibefs_vfs *v, struct vibefs_vfile *f)
{
	if (!(f->vf_flags & VIBEFS_OPEN_READ))
		return EBADF;
	gate_enter(v, VIBEFS_TXN_READ);
	atime_update(v, f->vf_ic);
	gate_leave(v, VIBEFS_TXN_READ);
	return 0;
}

/* After a write: setuid and setgid go, unless the writer is the superuser. */
static int
kill_priv_decide(void *arg, const struct vibefs_iattr *cur, unsigned *mask,
    struct vibefs_iattr *next)
{
	(void)arg;
	if (type_of(cur) == VIBEFS_S_IFDIR ||
	    !(cur->ia_mode & (S_ISUID_BIT | S_ISGID_BIT)))
		return 0;
	next->ia_mode = (uint16_t)(cur->ia_mode &
	    ~(unsigned)(S_ISUID_BIT | S_ISGID_BIT));
	*mask = VIBEFS_IA_MODE;
	return 0;
}

static int
op_write(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_vfile *f, int64_t off, const void *buf, size_t len,
    unsigned ioflags, size_t *donep, struct vibefs_step *st)
{
	struct vibefs_iattr a;
	int error, append;

	st->st_more = 0;
	error = check_writable(v);
	if (error != 0)
		return *donep != 0 ? 0 : error;	/* a short write */
	if (!(f->vf_flags & VIBEFS_OPEN_WRITE))
		return EBADF;
	append = (f->vf_flags & VIBEFS_OPEN_APPEND) ||
	    (ioflags & VIBEFS_IO_APPEND);
	if (!append && off < 0)
		return EINVAL;
	vibefs_ic_getattr(f->vf_ic, &a);
	if (!st->st_started && ((a.ia_flags & IMMUTABLE) ||
	    ((a.ia_flags & APPENDONLY) && !append)))
		return EPERM;
	error = vibefs_ic_write_step(f->vf_ic, append ? 0 : (uint64_t)off,
	    append, buf, len, donep, NULL, st);
	if (*donep > 0 && !cr->vc_super &&
	    (a.ia_mode & (S_ISUID_BIT | S_ISGID_BIT)) &&
	    type_of(&a) != VIBEFS_S_IFDIR) {
		int e = vibefs_ic_modify(f->vf_ic, kill_priv_decide, NULL);

		if (error == 0)
			error = e;
	}
	if (error != 0)
		st->st_more = 0;
	return done(v, error, 1);
}

/*
 * Writing through a cache: see vibefs_inode.h.
 */
static int
op_map(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *ic, uint64_t off, size_t len, int first,
    size_t *mapped, int *inlined, struct vibefs_step *st)
{
	struct vibefs_iattr a;
	int error;

	*mapped = 0;
	*inlined = 0;
	st->st_more = 0;
	error = check_writable(v);
	if (error != 0)
		return error;
	vibefs_ic_getattr(ic, &a);
	if (first && ((a.ia_flags & IMMUTABLE) ||
	    ((a.ia_flags & APPENDONLY) && off < a.ia_size)))
		return EPERM;
	error = vibefs_ic_map_step(ic, off, len, 0, 0, mapped, inlined, st);
	if (*mapped > 0 && !*inlined && !cr->vc_super &&
	    (a.ia_mode & (S_ISUID_BIT | S_ISGID_BIT)) &&
	    type_of(&a) != VIBEFS_S_IFDIR) {
		int e = vibefs_ic_modify(ic, kill_priv_decide, NULL);

		if (error == 0)
			error = e;
	}
	return done(v, error, 1);
}

int
vibefs_vfs_map(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *ic, uint64_t off, size_t len, size_t *mapped,
    int *inlined)
{
	struct vibefs_step st = VIBEFS_STEP_INIT;
	size_t n;
	int error, tries;

	for (tries = 0; ; tries++) {
		*mapped = 0;
		do {
			gate_enter_w(v, VIBEFS_TXN_FULL);
			error = op_map(v, cr, ic, off + *mapped,
			    len - *mapped, *mapped == 0, &n, inlined, &st);
			gate_leave(v, VIBEFS_TXN_FULL);
			*mapped += n;
		} while (error == 0 && st.st_more);
		/* What was mapped is told, and not why there is no more. */
		if (*mapped != 0)
			return 0;
		/* Freed blocks may only wait for a sync: once. */
		if (error != ENOSPC || tries != 0 || vibefs_vfs_sync(v) != 0)
			return error;
	}
}

int
vibefs_vfs_remap(struct vibefs_vfs *v, struct vibefs_ic *ic, uint64_t off,
    size_t len, int stored, size_t *mapped, int *inlined)
{
	struct vibefs_step st = VIBEFS_STEP_INIT;
	size_t n;
	int error, tries;

	for (tries = 0; ; tries++) {
		*mapped = 0;
		do {
			n = 0;
			*inlined = 0;
			st.st_more = 0;
			gate_enter_w(v, VIBEFS_TXN_FULL);
			error = check_writable(v);
			if (error == 0)
				error = vibefs_ic_map_step(ic, off + *mapped,
				    len - *mapped, 1, stored, &n, inlined,
				    &st);
			error = done(v, error, 1);
			gate_leave(v, VIBEFS_TXN_FULL);
			*mapped += n;
		} while (error == 0 && st.st_more);
		if (*mapped != 0)
			return 0;
		if (error != ENOSPC || tries != 0 || vibefs_vfs_sync(v) != 0)
			return error;
	}
}

void
vibefs_vfs_forget(struct vibefs_vfs *v, struct vibefs_ic *ic)
{
	/* Memory only: also on a failed or frozen file system. */
	gate_enter(v, VIBEFS_TXN_READ);
	vibefs_ic_forget(ic);
	gate_leave(v, VIBEFS_TXN_READ);
}

static void
data_failed(struct vibefs_vfs *v)
{
	vibefs_mutex_lock(&v->vv_lock);
	v->vv_dataerr = EIO;
	vibefs_mutex_unlock(&v->vv_lock);
	vibefs_vfs_fail(v, EIO);
}

int
vibefs_vfs_lose(struct vibefs_vfs *v, struct vibefs_ic *ic, uint64_t off,
    uint64_t len, int why)
{
	int error;

	/* A full disk loses the data but does not fail the file system. */
	if (why == ENOSPC) {
		vibefs_mutex_lock(&v->vv_lock);
		if (v->vv_dataerr == 0)
			v->vv_dataerr = ENOSPC;
		vibefs_mutex_unlock(&v->vv_lock);
	} else
		data_failed(v);
	gate_enter_w(v, VIBEFS_TXN_FULL);
	error = vibefs_ic_unmap(ic, off, len, UINT64_MAX);
	gate_leave(v, VIBEFS_TXN_FULL);
	return vibefs_vfs_errno(error);
}

uint64_t
vibefs_vfs_reserved(struct vibefs_vfs *v)
{
	return vibefs_ictx_reserved(v->vv_ix);
}

int
vibefs_vfs_data_error(struct vibefs_vfs *v)
{
	int error;

	vibefs_mutex_lock(&v->vv_lock);
	error = v->vv_dataerr;
	vibefs_mutex_unlock(&v->vv_lock);
	return error;
}

int
vibefs_vfs_conclude(struct vibefs_vfs *v, struct vibefs_ic *ic, uint64_t off,
    uint64_t len, int ioerror)
{
	struct vibefs_step st = VIBEFS_STEP_INIT;
	int error;

	/*
	 * The data is lost: that is remembered before anything can wait. A
	 * failed mount still settles what it has pending.
	 */
	if (ioerror != 0)
		data_failed(v);
	do {
		gate_enter_w(v, VIBEFS_TXN_FULL);
		error = vibefs_ic_conclude_step(ic, off, len, ioerror, &st);
		gate_leave(v, VIBEFS_TXN_FULL);
	} while (st.st_more);
	if (st.st_started)
		(void)release(v, ic, 0);
	if (error != 0 && error != ENOMEM && error != EINVAL)
		data_failed(v);
	return vibefs_vfs_errno(error);
}

int
vibefs_vfs_unmap(struct vibefs_vfs *v, struct vibefs_ic *ic, uint64_t off,
    uint64_t len, uint64_t oldsize)
{
	int error;

	gate_enter_w(v, VIBEFS_TXN_FULL);
	error = vibefs_ic_unmap(ic, off, len, oldsize);
	gate_leave(v, VIBEFS_TXN_FULL);
	return vibefs_vfs_errno(error);
}

int
vibefs_vfs_write(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_vfile *f, int64_t off, const void *buf, size_t len,
    unsigned ioflags, size_t *donep)
{
	struct vibefs_step st = VIBEFS_STEP_INIT;
	int error;

	*donep = 0;
	vibefs_ic_long_enter(f->vf_ic);
	do {
		gate_enter_w(v, VIBEFS_TXN_FULL);
		error = op_write(v, cr, f, off, buf, len, ioflags, donep, &st);
		gate_leave(v, VIBEFS_TXN_FULL);
	} while (st.st_more);
	vibefs_ic_long_leave(f->vf_ic);
	return error;
}

int
vibefs_vfs_write_shared(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *ic, uint64_t off, const void *buf, size_t len)
{
	struct vibefs_iattr a;
	int error;

	gate_enter_w(v, VIBEFS_TXN_SMALL);
	error = check_writable(v);
	if (error == 0) {
		vibefs_ic_getattr(ic, &a);
		if (a.ia_flags & IMMUTABLE)
			error = EPERM;
		else if ((a.ia_flags & APPENDONLY) || (!cr->vc_super &&
		    (a.ia_mode & (S_ISUID_BIT | S_ISGID_BIT))))
			error = EAGAIN;	/* vibefs_vfs_write sees to it */
		else
			error = vibefs_ic_write_shared(ic, off, buf, len);
		if (error != EAGAIN)
			error = done(v, error, 1);
	}
	gate_leave(v, VIBEFS_TXN_SMALL);
	return error;
}

int
vibefs_vfs_set_cio(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_ic *ic, int on)
{
	struct vibefs_iattr a, cur;
	int error;

	memset(&a, 0, sizeof(a));
	a.ia_iflags = on ? VIBEFS_IF_CIO : 0;
	gate_enter_w(v, VIBEFS_TXN_SMALL);
	error = check_writable(v);
	if (error == 0) {
		vibefs_ic_getattr(ic, &cur);
		if ((!cr->vc_super && cr->vc_uid != cur.ia_uid) ||
		    (cur.ia_flags & IMMUTABLE))
			error = EPERM;
		else
			error = done(v, vibefs_ic_setattr(ic,
			    VIBEFS_IA_IFLAGS, &a), 1);
	}
	gate_leave(v, VIBEFS_TXN_SMALL);
	return error;
}

static int
op_fallocate(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_vfile *f, int64_t off, int64_t len, int flags,
    struct vibefs_step *st)
{
	struct vibefs_iattr a;
	int error, first = !st->st_started && st->st_pos == 0;

	st->st_more = 0;
	error = check_writable(v);
	if (error != 0)
		return error;
	if (!(f->vf_flags & VIBEFS_OPEN_WRITE))
		return EBADF;
	if (off < 0 || len <= 0)
		return EINVAL;
	vibefs_ic_getattr(f->vf_ic, &a);
	if (first && (a.ia_flags & IMMUTABLE))
		return EPERM;
	/*
	 * An append-only file may only grow past its end, and loses no
	 * data.
	 */
	if (first && (a.ia_flags & APPENDONLY) &&
	    ((uint64_t)off < a.ia_size ||
	    (flags & VIBEFS_FALLOC_PUNCH_HOLE)))
		return EPERM;
	/*
	 * Punching changes the data, as a write does.  setuid and setgid go
	 * first: a punch that fails may have changed part of it.
	 */
	if ((flags & VIBEFS_FALLOC_PUNCH_HOLE) && !cr->vc_super &&
	    (a.ia_mode & (S_ISUID_BIT | S_ISGID_BIT)) &&
	    type_of(&a) != VIBEFS_S_IFDIR) {
		error = vibefs_ic_modify(f->vf_ic, kill_priv_decide, NULL);
		if (error != 0)
			return done(v, error, 1);
	}
	error = vibefs_ic_fallocate_step(f->vf_ic, (uint64_t)off,
	    (uint64_t)len, flags, st);
	return done(v, error, 1);
}

int
vibefs_vfs_fallocate(struct vibefs_vfs *v, const struct vibefs_cred *cr,
    struct vibefs_vfile *f, int64_t off, int64_t len, int flags)
{
	struct vibefs_step st = VIBEFS_STEP_INIT;
	int error;

	vibefs_ic_long_enter(f->vf_ic);
	do {
		gate_enter_w(v, VIBEFS_TXN_FULL);
		error = op_fallocate(v, cr, f, off, len, flags, &st);
		gate_leave(v, VIBEFS_TXN_FULL);
	} while (st.st_more);
	vibefs_ic_long_leave(f->vf_ic);
	return error;
}

int
vibefs_vfs_seek(struct vibefs_vfs *v, struct vibefs_vfile *f, int64_t off,
    int whence, int64_t *resp)
{
	uint64_t r;
	int error;

	*resp = 0;
	if (off < 0)
		return EINVAL;
	error = vibefs_ic_seek(f->vf_ic, (uint64_t)off, whence, &r);
	if (error != 0)
		return done(v, error, 0);
	/* No data or no hole there is an answer, not a failed disk. */
	if (r == VIBEFS_SEEK_NONE || r > (uint64_t)INT64_MAX)
		return ENXIO;
	*resp = (int64_t)r;
	return 0;
}

static int
op_sync(struct vibefs_vfs *v)
{
	int error;

	error = 0;
	if (!vibefs_mount_rdonly(v->vv_mnt))
		error = done(v, vibefs_mount_sync(v->vv_mnt), 1);
	/* Data that was lost is told, read-only or not. */
	return error != 0 ? error : vibefs_vfs_data_error(v);
}

int
vibefs_vfs_sync(struct vibefs_vfs *v)
{
	uint64_t last;
	int error;

	if (has_deferred(v) && !vibefs_mount_frozen(v->vv_mnt)) {
		gate_enter_w(v, VIBEFS_TXN_SMALL);
		gate_leave_w(v, VIBEFS_TXN_SMALL);
	}
	/* What was deleted before this, by anyone; not what comes after. */
	last = vibefs_ictx_reclaim_last(v->vv_ix);
	if (last != 0)
		reclaim(v, last);
	gate_enter_sync(v);
	error = op_sync(v);
	gate_leave_sync(v);
	return error;
}

int
vibefs_vfs_fsync(struct vibefs_vfs *v, struct vibefs_vfile *f)
{
	(void)f;
	return vibefs_vfs_sync(v);
}

/*
 * Space.
 */

/* Free blocks and inodes of a mount without allocator: the region headers. */
static void
stat_from_headers(struct vibefs_vfs *v, uint64_t *fb, uint64_t *fi)
{
	struct vibefs_fs *fs = v->vv_mnt->mnt_fs;
	struct vibefs_region_hdr *rh;
	uint32_t r, size;
	uint8_t state;

	rh = vibefs_os_alloc(sizeof(*rh));
	if (rh == NULL)
		return;
	for (r = 0; vibefs_fs_region_info(fs, r, &state, &size) == 0; r++) {
		if (state != VIBEFS_REGION_ACTIVE)
			continue;
		if (vibefs_cache_read(v->vv_mnt->mnt_cache, vibefs_baddr(r, 0),
		    VIBEFS_MAGIC_REGION, rh) != 0)
			continue;
		*fb += vibefs_le32_get(&rh->rh_free_blocks);
		*fi += vibefs_le32_get(&rh->rh_free_inodes);
	}
	vibefs_os_free(rh, sizeof(*rh));
}

static void
op_statvfs(struct vibefs_vfs *v, struct vibefs_vstat *s)
{
	struct vibefs_fs *fs = v->vv_mnt->mnt_fs;
	struct vibefs_alloc_stats st;
	uint64_t total = 0, fb = 0, fi = 0, room, reserve = 0;
	uint32_t r, size;
	uint8_t state;

	memset(s, 0, sizeof(*s));
	for (r = 0; vibefs_fs_region_info(fs, r, &state, &size) == 0; r++)
		if (state == VIBEFS_REGION_ACTIVE)
			total += size;
	if (v->vv_mnt->mnt_alloc != NULL) {
		vibefs_alloc_get_stats(v->vv_mnt->mnt_alloc, &st);
		fb = st.as_free_blocks;
		/* Freed blocks waiting for a sync are given out again. */
		fb = st.as_pending > UINT64_MAX - fb ? UINT64_MAX :
		    fb + st.as_pending;
		fi = st.as_free_inodes;
		reserve = st.as_reserve;
	} else
		stat_from_headers(v, &fb, &fi);
	if (fb > total)
		fb = total;
	/* Inodes that new groups could still hold: 64 per 8 blocks. */
	room = fb / VIBEFS_INODE_GROUP_BLOCKS;
	room = room > UINT64_MAX / VIBEFS_INODE_GROUP ? UINT64_MAX :
	    room * VIBEFS_INODE_GROUP;
	fi = room > UINT64_MAX - fi ? UINT64_MAX : fi + room;
	s->vs_bsize = fs->fs_dpb * BLK;
	s->vs_frsize = BLK;
	s->vs_blocks = total;
	s->vs_bfree = fb;
	s->vs_bavail = fb > reserve ? fb - reserve : 0;
	s->vs_files = fi;
	s->vs_ffree = fi;
	s->vs_favail = fi;
	s->vs_namemax = VIBEFS_VFS_NAME_MAX;
	s->vs_flag = vibefs_vfs_rdonly(v) ? VIBEFS_VS_RDONLY : 0;
	for (r = 0; r < 8; r++)
		s->vs_fsid |= (uint64_t)fs->fs_meta.b[r] << (8 * r);
}

int
vibefs_vfs_trim(struct vibefs_vfs *v, uint64_t *bytesp)
{
	int error;

	*bytesp = 0;
	if (vibefs_vfs_rdonly(v))
		return EROFS;
	error = vibefs_mount_trim(vibefs_vfs_mount_of(v), bytesp);
	/* No TRIM on the disk is an answer, not a failure of it. */
	return error == EOPNOTSUPP || error == EROFS ? error :
	    done(v, error, 0);
}

void
vibefs_vfs_statvfs(struct vibefs_vfs *v, struct vibefs_vstat *s)
{
	gate_enter(v, VIBEFS_TXN_READ);
	op_statvfs(v, s);
	gate_leave(v, VIBEFS_TXN_READ);
}

/*
 * From u_total, u_free and the total and free of each disk (ud_total,
 * ud_free), and the reserve: u_avail, and the available blocks of each
 * disk, with the reserve taken in proportion to what each has free, so
 * that the disks add up to u_avail.
 */
void
vibefs_usage_split(struct vibefs_vusage *u, uint64_t reserve)
{
	uint64_t sumfree = 0, rem, left, take;
	uint32_t d;

	if (u->u_free > u->u_total)
		u->u_free = u->u_total;
	u->u_avail = u->u_free > reserve ? u->u_free - reserve : 0;
	for (d = 0; d < u->u_ndisks; d++) {
		if (u->u_disk[d].ud_free > u->u_disk[d].ud_total)
			u->u_disk[d].ud_free = u->u_disk[d].ud_total;
		sumfree += u->u_disk[d].ud_free;
	}
	rem = sumfree > u->u_avail ? sumfree - u->u_avail : 0;
	left = rem;
	for (d = 0; d < u->u_ndisks && sumfree > 0; d++) {
		/* rem is the reserve, 2^18 blocks at most, unless all goes. */
		take = rem >= sumfree ? u->u_disk[d].ud_free :
		    rem * u->u_disk[d].ud_free / sumfree;
		u->u_disk[d].ud_avail = u->u_disk[d].ud_free - take;
		left -= take > left ? left : take;
	}
	for (d = 0; d < u->u_ndisks && left > 0; d++) {
		take = u->u_disk[d].ud_avail < left ? u->u_disk[d].ud_avail :
		    left;
		u->u_disk[d].ud_avail -= take;
		left -= take;
	}
}

/*
 * Space by disk (vibefsctl usage). Runs with the grow lock, which a
 * remount and a grow also hold while they change the allocator, the
 * mode and the tables of disks and regions, so all of those are steady
 * here. The totals are those of op_statvfs, computed the same way, so
 * that usage and df agree; the lines of the disks come from the regions.
 */
int
vibefs_mount_usage(struct vibefs_mount *m, struct vibefs_vusage *u)
{
	struct vibefs_fs *fs = m->mnt_fs;
	struct vibefs_alloc_stats st;
	struct vibefs_region_hdr *rh = NULL;
	uint64_t *freev;
	uint32_t *rdev, *rsize;
	uint8_t *rstate;
	uint64_t total = 0, fb = 0, reserve = 0;
	uint32_t nreg, nd, r, d;
	int error = 0;

	memset(u, 0, sizeof(*u));
	vibefs_mutex_lock(&m->mnt_grow_lock);
	nreg = fs->fs_nregions;
	nd = fs->fs_ndisks;
	if (nd > VIBEFS_VUSAGE_DISKS) {
		error = EFBIG;
		goto out;
	}
	freev = vibefs_os_alloc((size_t)(nreg + 1) * (sizeof(*freev) +
	    2 * sizeof(*rdev) + 1));
	if (freev == NULL) {
		error = ENOMEM;
		goto out;
	}
	rdev = (uint32_t *)(void *)(freev + nreg + 1);
	rsize = rdev + nreg + 1;
	rstate = (uint8_t *)(rsize + nreg + 1);
	vibefs_rwlock_rdlock(&fs->fs_topo);
	for (d = 0; d < nd; d++) {
		const struct vibefs_dev *dev = fs->fs_disks[d].fd_dev;

		snprintf(u->u_disk[d].ud_name, sizeof(u->u_disk[d].ud_name),
		    "%s", dev != NULL ? dev->dv_name : "(missing)");
	}
	for (r = 0; r < nreg; r++) {
		rdev[r] = vibefs_le32_get(&fs->fs_rmap[r].rm_dev);
		rsize[r] = vibefs_le32_get(&fs->fs_rmap[r].rm_size);
		rstate[r] = fs->fs_rmap[r].rm_state;
	}
	vibefs_rwlock_unlock(&fs->fs_topo);
	u->u_ndisks = nd;
	for (r = 0; r < nreg; r++) {
		if (rstate[r] != VIBEFS_REGION_ACTIVE || rdev[r] >= nd)
			continue;
		u->u_disk[rdev[r]].ud_regions++;
		u->u_disk[rdev[r]].ud_total += rsize[r];
		total += rsize[r];
	}
	if (m->mnt_alloc != NULL) {
		vibefs_alloc_region_free(m->mnt_alloc, nreg, freev);
		vibefs_alloc_get_stats(m->mnt_alloc, &st);
		fb = st.as_free_blocks;
		fb = st.as_pending > UINT64_MAX - fb ? UINT64_MAX :
		    fb + st.as_pending;
		reserve = st.as_reserve;
	} else {
		memset(freev, 0, (size_t)nreg * sizeof(*freev));
		rh = vibefs_os_alloc(sizeof(*rh));
		for (r = 0; rh != NULL && r < nreg; r++) {
			if (rstate[r] != VIBEFS_REGION_ACTIVE ||
			    vibefs_cache_read(m->mnt_cache, vibefs_baddr(r, 0),
			    VIBEFS_MAGIC_REGION, rh) != 0)
				continue;
			freev[r] = vibefs_le32_get(&rh->rh_free_blocks);
			fb += freev[r];
		}
		if (rh != NULL)
			vibefs_os_free(rh, sizeof(*rh));
	}
	if (fb > total)
		fb = total;
	u->u_total = total;
	u->u_free = fb;
	for (r = 0; r < nreg; r++)
		if (rstate[r] == VIBEFS_REGION_ACTIVE && rdev[r] < nd)
			u->u_disk[rdev[r]].ud_free += freev[r];
	vibefs_usage_split(u, reserve);
	vibefs_os_free(freev, (size_t)(nreg + 1) * (sizeof(*freev) +
	    2 * sizeof(*rdev) + 1));
out:
	vibefs_mutex_unlock(&m->mnt_grow_lock);
	return error;
}
