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
 * The VFS operations of Vibe FS on NetBSD (mount, unmount, root, statvfs,
 * sync, vget, loadvnode, file handles), over core/vibefs_vfs.h. The vnode
 * operations are in vibefs_vnops.c; the devices are in vibefs_os_nb.c.
 *
 * A mount is made from the list of disks of the file system in struct
 * vibefs_args; the kernel does not look for disks (mount_vibefs(8) did).
 */

#include <sys/cdefs.h>

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/types.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/kmem.h>
#include <sys/module.h>
#include <sys/mount.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/fcntl.h>
#include <sys/conf.h>
#include <sys/statvfs.h>
#include <sys/sysctl.h>
#include <sys/atomic.h>

#include <miscfs/genfs/genfs.h>
#include <miscfs/genfs/genfs_node.h>
#include <miscfs/specfs/specdev.h>

#include "vibefs_nb.h"
#include "vibefs_kctl.h"

MODULE(MODULE_CLASS_VFS, vibefs, NULL);

/*
 * What the module counts, for vfs.vibefs (read-only): the mounts, the
 * vnodes alive, and the bytes the core holds from vibefs_os_alloc (which is
 * all the core allocates). All three are zero when no file system is
 * mounted; the module says so at unload if the last one is not.
 */
static volatile unsigned vibefs_nb_nmounts;

/*
 * Thaw must find its mount while the VFS is suspending it (umount, mount
 * -u) and waits for operations that wait for the thaw: the list of mounts
 * of the VFS does not give it then, this one does.
 */
static kmutex_t vibefs_reg_lock;
static kcondvar_t vibefs_reg_cv;
static struct vibefs_nbmount *vibefs_reg;

static void
vibefs_reg_add(struct vibefs_nbmount *nm, struct mount *mp)
{
	nm->nm_mp = mp;
	nm->nm_fsid[0] = (uint32_t)mp->mnt_stat.f_fsidx.__fsid_val[0];
	nm->nm_fsid[1] = (uint32_t)mp->mnt_stat.f_fsidx.__fsid_val[1];
	mutex_enter(&vibefs_reg_lock);
	nm->nm_next = vibefs_reg;
	vibefs_reg = nm;
	mutex_exit(&vibefs_reg_lock);
}

static void
vibefs_reg_remove(struct vibefs_nbmount *nm)
{
	struct vibefs_nbmount **p;

	mutex_enter(&vibefs_reg_lock);
	for (p = &vibefs_reg; *p != NULL; p = &(*p)->nm_next)
		if (*p == nm) {
			*p = nm->nm_next;
			break;
		}
	while (nm->nm_refs != 0)
		cv_wait(&vibefs_reg_cv, &vibefs_reg_lock);
	mutex_exit(&vibefs_reg_lock);
}

static int
vibefs_kctl_thaw(struct vibefs_kctl *k, struct lwp *l)
{
	struct vibefs_nbmount *nm;
	int error;

	mutex_enter(&vibefs_reg_lock);
	for (nm = vibefs_reg; nm != NULL; nm = nm->nm_next)
		if (nm->nm_fsid[0] == k->kc_fsid[0] &&
		    nm->nm_fsid[1] == k->kc_fsid[1])
			break;
	if (nm != NULL)
		nm->nm_refs++;
	mutex_exit(&vibefs_reg_lock);
	if (nm == NULL)
		return ENOENT;
	error = kauth_authorize_system(l->l_cred, KAUTH_SYSTEM_MOUNT,
	    KAUTH_REQ_SYSTEM_MOUNT_UPDATE, nm->nm_mp, NULL, NULL);
	if (error == 0) {
		k->kc_msg[0] = '\0';
		k->kc_error = vibefs_mount_ext_thaw(
		    vibefs_vfs_mount_of(nm->nm_vfs));
		if (k->kc_error == EINVAL)
			snprintf(k->kc_msg, sizeof(k->kc_msg), "not frozen");
	}
	mutex_enter(&vibefs_reg_lock);
	nm->nm_refs--;
	cv_broadcast(&vibefs_reg_cv);
	mutex_exit(&vibefs_reg_lock);
	return error;
}
volatile unsigned vibefs_nb_nnodes;
volatile uint64_t vibefs_nb_kmem;

static struct sysctllog *vibefs_sysctllog;

/* The key of a vnode in the cache is its inode number. */

int
vibefs_nb_getvnode(struct mount *mp, vibefs_ino_t ino, int lktype,
    struct vnode **vpp)
{
	int error;

	error = vcache_get(mp, &ino, sizeof(ino), vpp);
	if (error != 0)
		return error;
	if (lktype != 0) {
		error = vn_lock(*vpp, lktype);
		if (error != 0) {
			vrele(*vpp);
			*vpp = NULL;
		}
	}
	return error;
}

/*
 * The vnode of a node that the core gave us (a new file): takes it
 * from the cache (loadvnode takes a reference of its own) and gives the
 * reference of the caller back, whatever happens. The vnode comes back
 * referenced and not locked.
 */
int
vibefs_nb_fromic(struct mount *mp, struct vibefs_ic *ic, struct vnode **vpp)
{
	struct vibefs_nbmount *nm = VFSTOVIBEFS(mp);
	int error;

	error = vibefs_nb_getvnode(mp, vibefs_vfs_ino(ic), 0, vpp);
	(void)vibefs_vfs_put(nm->nm_vfs, ic);
	return error;
}

/*
 * Makes the vnode of the inode named by key (vcache_get). The node keeps
 * a reference of the inode until it is reclaimed.
 */
static int
vibefs_loadvnode(struct mount *mp, struct vnode *vp, const void *key,
    size_t key_len, const void **new_key)
{
	struct vibefs_nbmount *nm = VFSTOVIBEFS(mp);
	struct vibefs_node *vn;
	struct vibefs_vattr a;
	struct vibefs_ic *ic;
	vibefs_ino_t ino;
	int error;

	if (key_len != sizeof(ino))
		return EINVAL;
	memcpy(&ino, key, sizeof(ino));
	error = vibefs_vfs_vget(nm->nm_vfs, ino, &ic);
	if (error != 0)
		return error == ENOENT ? ENOENT : error;
	vibefs_vfs_getattr(nm->nm_vfs, ic, &a);

	switch (a.va_mode & VIBEFS_S_IFMT) {
	case VIBEFS_S_IFREG:
		vp->v_type = VREG;
		break;
	case VIBEFS_S_IFDIR:
		vp->v_type = VDIR;
		break;
	case VIBEFS_S_IFLNK:
		vp->v_type = VLNK;
		break;
	case VIBEFS_S_IFBLK:
		vp->v_type = VBLK;
		break;
	case VIBEFS_S_IFCHR:
		vp->v_type = VCHR;
		break;
	case VIBEFS_S_IFIFO:
		vp->v_type = VFIFO;
		break;
	case VIBEFS_S_IFSOCK:
		vp->v_type = VSOCK;
		break;
	default:
		(void)vibefs_vfs_put(nm->nm_vfs, ic);
		return EIO;
	}

	vn = kmem_zalloc(sizeof(*vn), KM_SLEEP);
	mutex_init(&vn->vn_iolock, MUTEX_DEFAULT, IPL_NONE);
	vn->vn_vnode = vp;
	vn->vn_ic = ic;
	vn->vn_ino = ino;

	vp->v_tag = VT_NON;
	vp->v_data = vn;
	atomic_inc_uint(&vibefs_nb_nnodes);
	genfs_node_init(vp, &vibefs_genfsops);
	switch (vp->v_type) {
	case VBLK:
	case VCHR:
		vp->v_op = vibefs_specop_p;
		spec_node_init(vp, makedev(a.va_rdev_major, a.va_rdev_minor));
		break;
	case VFIFO:
		vp->v_op = vibefs_fifoop_p;
		break;
	default:
		vp->v_op = vibefs_vnodeop_p;
		break;
	}
	if (ino == nm->nm_rootino)
		vp->v_vflag |= VV_ROOT;
	/* Every type has a size for the VFS (the checks of the VOP wrappers). */
	uvm_vnp_setsize(vp, (voff_t)a.va_size);
	*new_key = &vn->vn_ino;
	return 0;
}

static int
vibefs_root(struct mount *mp, int lktype, struct vnode **vpp)
{
	return vibefs_nb_getvnode(mp, VFSTOVIBEFS(mp)->nm_rootino, lktype,
	    vpp);
}

static int
vibefs_vget(struct mount *mp, ino_t ino, int lktype, struct vnode **vpp)
{
	int error;

	error = vibefs_nb_getvnode(mp, (vibefs_ino_t)ino, lktype, vpp);
	return error;
}

/*
 * NFS file handles: the 20 bytes of the core (inode, generation,
 * subvolume) after the header of struct fid.
 */
struct vibefs_fid {
	u_short	vf_len;
	u_short	vf_reserved;
	uint8_t	vf_fh[VIBEFS_FH_SIZE];
};

static int
vibefs_fhtovp(struct mount *mp, struct fid *fhp, int lktype,
    struct vnode **vpp)
{
	struct vibefs_nbmount *nm = VFSTOVIBEFS(mp);
	struct vibefs_fid vf;
	struct vibefs_vattr a;
	struct vibefs_ic *ic;
	struct vibefs_node *vn;
	uint64_t gen;
	int error, i;

	if (fhp->fid_len != sizeof(vf))
		return EINVAL;
	memcpy(&vf, fhp, sizeof(vf));
	error = vibefs_vfs_fh_get(nm->nm_vfs, vf.vf_fh, sizeof(vf.vf_fh), &ic);
	if (error != 0)
		return error == ENOENT ? ESTALE : error;
	error = vibefs_nb_fromic(mp, ic, vpp);
	if (error != 0)
		return error == ENOENT ? ESTALE : error;
	/* The vnode may be one of an older file with this number. */
	gen = 0;
	for (i = 7; i >= 0; i--)
		gen = gen << 8 | vf.vf_fh[8 + i];
	vn = VTOVN(*vpp);
	vibefs_vfs_getattr(nm->nm_vfs, vn->vn_ic, &a);
	if (a.va_gen != gen) {
		vrele(*vpp);
		*vpp = NULL;
		return ESTALE;
	}
	error = vn_lock(*vpp, lktype);
	if (error != 0) {
		vrele(*vpp);
		*vpp = NULL;
	}
	return error;
}

static int
vibefs_vptofh(struct vnode *vp, struct fid *fhp, size_t *fh_size)
{
	struct vibefs_fid vf;
	int error;

	if (*fh_size < sizeof(vf)) {
		*fh_size = sizeof(vf);
		return E2BIG;
	}
	*fh_size = sizeof(vf);
	memset(&vf, 0, sizeof(vf));
	vf.vf_len = sizeof(vf);
	error = vibefs_vfs_fh_make(VTOVN(vp)->vn_ic, vf.vf_fh);
	if (error != 0)
		return error;
	memcpy(fhp, &vf, sizeof(vf));
	return 0;
}

static int
vibefs_statvfs(struct mount *mp, struct statvfs *sbp)
{
	struct vibefs_nbmount *nm = VFSTOVIBEFS(mp);
	struct vibefs_vstat s;

	vibefs_vfs_statvfs(nm->nm_vfs, &s);
	sbp->f_bsize = s.vs_bsize;
	sbp->f_frsize = s.vs_frsize;
	sbp->f_iosize = s.vs_bsize;
	sbp->f_blocks = s.vs_blocks;
	sbp->f_bfree = s.vs_bfree;
	sbp->f_bavail = s.vs_bavail;
	/*
	 * The reserve for removals and repairs: df(1) takes it off the free
	 * blocks (bfree - bresvd), so a full disk shows 0 available.
	 */
	sbp->f_bresvd = s.vs_bfree - s.vs_bavail;
	sbp->f_files = s.vs_files;
	sbp->f_ffree = s.vs_ffree;
	sbp->f_favail = s.vs_favail;
	sbp->f_fresvd = 0;
	sbp->f_namemax = s.vs_namemax;
	copy_statvfs_info(sbp, mp);
	return 0;
}

/*
 * What the sync looks at: regular files with pages in memory (mapped
 * writes), which only this layer knows about; the rest of the state is
 * in the core.
 */
static bool
vibefs_sync_selector(void *cl, struct vnode *vp)
{
	(void)cl;
	KASSERT(mutex_owned(vp->v_interlock));
	return vp->v_type == VREG && vp->v_uobj.uo_npages != 0;
}

int
vibefs_nb_flush_all(struct vibefs_nbmount *nm)
{
	struct vnode_iterator *marker;
	struct vnode *vp;
	int error, allerror = 0;

	/* No vnode lock: who holds one may be waiting for this. */
	/* Writers hold back their write-behind, so that this ends. */
	vibefs_wb_drain(nm->nm_wb, 1);
	vfs_vnode_iterator_init(nm->nm_mp, &marker);
	while ((vp = vfs_vnode_iterator_next(marker, vibefs_sync_selector,
	    NULL)) != NULL) {
		vibefs_wb_wait(vp);
		rw_enter(vp->v_uobj.vmobjlock, RW_WRITER);
		error = VOP_PUTPAGES(vp, 0, 0,
		    PGO_ALLPAGES | PGO_CLEANIT | PGO_SYNCIO);
		vibefs_wb_wait(vp);
		if (error != 0)
			allerror = error;
		/* The caller may hold the lock of another vnode. */
		vrele_async(vp);
	}
	vfs_vnode_iterator_destroy(marker);
	vibefs_wb_drain(nm->nm_wb, -1);
	error = vibefs_vfs_data_error(nm->nm_vfs);
	return error != 0 ? error : allerror;
}

static int
vibefs_sync(struct mount *mp, int waitfor, kauth_cred_t cred)
{
	struct vibefs_nbmount *nm = VFSTOVIBEFS(mp);
	struct vnode_iterator *marker;
	struct vnode *vp;
	int error, allerror = 0;

	/*
	 * Frozen: the disks have all there was, and a vnode may be locked by
	 * one who waits for the thaw.
	 */
	if (vibefs_mount_frozen(vibefs_vfs_mount_of(nm->nm_vfs)) ||
	    vibefs_wb_stopped(nm->nm_wb))
		return 0;
	vfs_vnode_iterator_init(mp, &marker);
	while ((vp = vfs_vnode_iterator_next(marker, vibefs_sync_selector,
	    NULL)) != NULL) {
		error = vn_lock(vp, LK_EXCLUSIVE |
		    (waitfor == MNT_LAZY ? LK_NOWAIT : 0));
		if (error != 0) {
			vrele(vp);
			continue;
		}
		error = VOP_FSYNC(vp, cred, FSYNC_LAZY |
		    (waitfor == MNT_WAIT ? FSYNC_WAIT : 0), 0, 0);
		if (error != 0)
			allerror = error;
		vput(vp);
	}
	vfs_vnode_iterator_destroy(marker);
	/* The core has a writer thread of its own for the lazy case. */
	if (waitfor != MNT_LAZY && !vibefs_vfs_rdonly(nm->nm_vfs)) {
		error = vibefs_vfs_sync(nm->nm_vfs);
		if (error != 0)
			allerror = error;
	}
	/*
	 * Data that was lost is told by fsync and close. Here it would make
	 * every unmount fail, and the pages of it are gone for good.
	 */
	if (vibefs_vfs_data_error(nm->nm_vfs) != 0)
		return 0;
	return allerror;
}

/* Frees what vibefs_mount made, from the devices to the mount. */
static void
vibefs_nbmount_free(struct vibefs_nbmount *nm)
{
	unsigned i;

	for (i = 0; i < nm->nm_ndevs; i++) {
		if (nm->nm_devs[i] != NULL)
			vibefs_dev_close(nm->nm_devs[i]);
	}
	kmem_free(nm->nm_devs, nm->nm_ndevs * sizeof(*nm->nm_devs));
	mutex_destroy(&nm->nm_ctllock);
	rw_destroy(&nm->nm_namelock);
	kmem_free(nm, sizeof(*nm));
}

/*
 * Copies the list of disks of the arguments in: the paths, as strings of
 * the kernel. On success *pathsp has ndevs strings of MAXPATHLEN bytes.
 */
/* A bound of the cache: up to 1 TiB, or up to 100 percent. */
static int
vibefs_cache_arg_ok(uint32_t v)
{
	if (v & VIBEFS_ARG_PCT)
		return (v & ~VIBEFS_ARG_PCT) <= 100;
	return v <= (1u << 20);
}

static int
vibefs_copyin_paths(const struct vibefs_args *args, char **pathsp)
{
	const char *const *uptrs;
	const char **ptrs;
	char *paths;
	unsigned i, n = args->va_ndevs;
	int error;

	uptrs = args->va_devs;
	ptrs = kmem_alloc(n * sizeof(*ptrs), KM_SLEEP);
	error = copyin(uptrs, ptrs, n * sizeof(*ptrs));
	if (error != 0) {
		kmem_free(ptrs, n * sizeof(*ptrs));
		return error;
	}
	paths = kmem_zalloc((size_t)n * MAXPATHLEN, KM_SLEEP);
	for (i = 0; i < n && error == 0; i++)
		error = copyinstr(ptrs[i], paths + (size_t)i * MAXPATHLEN,
		    MAXPATHLEN, NULL);
	kmem_free(ptrs, n * sizeof(*ptrs));
	if (error != 0) {
		kmem_free(paths, (size_t)n * MAXPATHLEN);
		return error;
	}
	*pathsp = paths;
	return 0;
}

/*
 * mount -u: from read-write to read-only (IMNT_WANTRDONLY) and back
 * (IMNT_WANTRDWR); anything else in an update changes nothing here. The
 * VFS has the file system suspended (vfs_suspend) while this runs, but the
 * vnode operations do not use the transaction lock, so the exclusion of
 * writers is done here:
 *   - to read-only: nm_remounting keeps new write opens out (vibefs_open),
 *     vflush(WRITECLOSE) writes the pages of every regular file and gives
 *     EBUSY if one is open for writing or was deleted while open, unless
 *     the update is forced (FORCECLOSE: they are killed, after their pages
 *     are written); an open still in flight (past the flag, before the VFS
 *     raises v_writecount) is seen in nm_wopen, which gives EBUSY. The
 *     core then writes everything, says clean and
 *     lets go of the allocator (vibefs_vfs_remount). The VFS sets
 *     MNT_RDONLY when this returns 0;
 *   - to read-write: the devices are opened for writing and the core does
 *     the checks and steps of a read-write mount (not clean: EROFS unless
 *     forced; a file system that failed or was mounted degraded: EROFS).
 * The vnodes stay, and so do the files the core holds for them.
 */
static int
vibefs_nb_update(struct mount *mp)
{
	struct vibefs_nbmount *nm = VFSTOVIBEFS(mp);
	char msg[128];
	unsigned i;
	int error = 0, flags;

	if (nm == NULL)
		return EIO;
	/* Before vflush, which would revoke open files and then fail. */
	if (vibefs_mount_frozen(vibefs_vfs_mount_of(nm->nm_vfs)))
		return EBUSY;
	msg[0] = '\0';
	vibefs_mount_set_discard(vibefs_vfs_mount_of(nm->nm_vfs),
	    (mp->mnt_flag & MNT_DISCARD) != 0);
	if (mp->mnt_iflag & IMNT_WANTRDONLY) {
		flags = WRITECLOSE;
		if (mp->mnt_flag & MNT_FORCE)
			flags |= FORCECLOSE;
		atomic_store_release(&nm->nm_remounting, 1);
		membar_sync();
		error = vflush(mp, NULL, flags);
		/*
		 * An open for writing that began before the flag and has
		 * not yet raised v_writecount is not seen by vflush: the
		 * count of vibefs_open is.
		 */
		if (error == 0 && atomic_load_acquire(&nm->nm_wopen) != 0)
			error = EBUSY;
		if (error == 0)
			error = vibefs_nb_flush_all(nm);
		if (error == 0) {
			struct vibefs_mount *m =
			    vibefs_vfs_mount_of(nm->nm_vfs);

			vibefs_mount_data_stop(m);
			error = vibefs_vfs_remount(nm->nm_vfs, 1, 0, msg,
			    sizeof(msg));
			vibefs_mount_data_resume(m);
		}
		atomic_store_release(&nm->nm_remounting, 0);
	} else if (mp->mnt_iflag & IMNT_WANTRDWR) {
		if (nm->nm_degraded)
			error = EROFS;
		mutex_enter(&nm->nm_ctllock);
		for (i = 0; error == 0 && i < nm->nm_ndevs; i++)
			error = vibefs_nbdev_writable(mp, nm->nm_devs[i]);
		mutex_exit(&nm->nm_ctllock);
		if (error == 0)
			error = vibefs_vfs_remount(nm->nm_vfs, 0,
			    (mp->mnt_flag & MNT_FORCE) ? VIBEFS_MNT_FORCE : 0,
			    msg, sizeof(msg));
	}
	if (error != 0 && msg[0] != '\0')
		printf("vibefs: %s: remount: %s\n", mp->mnt_stat.f_mntonname,
		    msg);
	return error;
}

static int
vibefs_nb_mount(struct mount *mp, const char *path, void *data, size_t *data_len)
{
	struct vibefs_args *args = data;
	struct vibefs_nbmount *nm;
	struct vibefs_mount_args ma;
	struct vibefs_vfs_args va;
	struct vibefs_ic *root;
	char *paths = NULL;
	char msg[128];
	unsigned i;
	int error, rdonly;

	if (args == NULL || *data_len < sizeof(*args))
		return EINVAL;

	/* The buffer of MNT_GETARGS is only room for the answer: no version. */
	if (mp->mnt_flag & MNT_GETARGS) {
		if (mp->mnt_data == NULL)
			return EIO;
		nm = VFSTOVIBEFS(mp);
		memset(args, 0, sizeof(*args));
		args->va_version = VIBEFS_ARGS_VERSION;
		args->va_ndevs = nm->nm_ndevs;
		*data_len = sizeof(*args);
		return 0;
	}

	if (args->va_version != VIBEFS_ARGS_VERSION)
		return EINVAL;

	if (mp->mnt_flag & MNT_UPDATE)
		return vibefs_nb_update(mp);

	if (args->va_ndevs == 0 || args->va_ndevs > VIBEFS_ARGS_MAXDEVS ||
	    (args->va_flags & ~(unsigned)VIBEFS_ARG_MASK) != 0 ||
	    args->va_devs == NULL)
		return EINVAL;
	/* 1 TiB, or 100%: more is surely a mistake. */
	if (args->va_cache_mib > (1u << 20) ||
	    !vibefs_cache_arg_ok(args->va_cache_min) ||
	    !vibefs_cache_arg_ok(args->va_cache_max))
		return EINVAL;

	/* Degraded mounts never write. */
	if (args->va_flags & VIBEFS_ARG_DEGRADED)
		mp->mnt_flag |= MNT_RDONLY;
	rdonly = (mp->mnt_flag & MNT_RDONLY) != 0;

	error = vibefs_copyin_paths(args, &paths);
	if (error != 0)
		return error;

	nm = kmem_zalloc(sizeof(*nm), KM_SLEEP);
	rw_init(&nm->nm_namelock);
	mutex_init(&nm->nm_ctllock, MUTEX_DEFAULT, IPL_NONE);
	nm->nm_sector = args->va_sector;
	nm->nm_mp = mp;
	nm->nm_degraded = (args->va_flags & VIBEFS_ARG_DEGRADED) != 0;
	nm->nm_cio = (args->va_flags & VIBEFS_ARG_CIO) != 0;
	nm->nm_ndevs = args->va_ndevs;
	nm->nm_devs = kmem_zalloc(nm->nm_ndevs * sizeof(*nm->nm_devs),
	    KM_SLEEP);
	for (i = 0; i < nm->nm_ndevs; i++) {
		error = vibefs_nbdev_open(mp, paths + (size_t)i * MAXPATHLEN,
		    rdonly, args->va_sector, &nm->nm_devs[i]);
		if (error != 0)
			goto fail;
	}

	vibefs_mount_defaults(&ma);
	ma.ma_flags = 0;
	if (rdonly)
		ma.ma_flags |= VIBEFS_MNT_RDONLY;
	if (args->va_flags & VIBEFS_ARG_FORCE)
		ma.ma_flags |= VIBEFS_MNT_FORCE;
	if (args->va_flags & VIBEFS_ARG_DEGRADED)
		ma.ma_flags |= VIBEFS_MNT_DEGRADED;
	if (args->va_cache_mib != 0)
		ma.ma_cache_bytes = (uint64_t)args->va_cache_mib << 20;
	if (args->va_cache_min & VIBEFS_ARG_PCT)
		ma.ma_cache_min_pct =
		    (uint8_t)(args->va_cache_min & ~VIBEFS_ARG_PCT);
	else
		ma.ma_cache_min = (uint64_t)args->va_cache_min << 20;
	if (args->va_cache_max & VIBEFS_ARG_PCT)
		ma.ma_cache_max_pct =
		    (uint8_t)(args->va_cache_max & ~VIBEFS_ARG_PCT);
	else
		ma.ma_cache_max = (uint64_t)args->va_cache_max << 20;
	ma.ma_discard = (mp->mnt_flag & MNT_DISCARD) != 0;

	/*
	 * NetBSD gives a new file the group of its directory; the access
	 * time follows the mount flags (strict unless relatime).
	 */
	va.va_flags = 0;
	if (!(args->va_flags & VIBEFS_ARG_SYSVGROUPS))
		va.va_flags |= VIBEFS_VFS_BSDGROUPS;
	if (mp->mnt_flag & MNT_NOATIME)
		va.va_flags |= VIBEFS_VFS_NOATIME;
	else if (!(mp->mnt_flag & MNT_RELATIME))
		va.va_flags |= VIBEFS_VFS_STRICTATIME;
	va.va_subvol = args->va_subvol;
	args->va_subvol_name[sizeof(args->va_subvol_name) - 1] = '\0';
	va.va_subvol_name = args->va_subvol_name[0] != '\0' ?
	    args->va_subvol_name : NULL;

	msg[0] = '\0';
	error = vibefs_vfs_mount(nm->nm_devs, nm->nm_ndevs, &ma, &va,
	    &nm->nm_vfs, msg, sizeof(msg));
	if (error != 0) {
		if (msg[0] != '\0')
			printf("vibefs: mount: %s\n", msg);
		goto fail;
	}
	error = vibefs_vfs_root(nm->nm_vfs, &root);
	if (error != 0)
		goto failcore;
	nm->nm_rootino = vibefs_vfs_ino(root);
	(void)vibefs_vfs_put(nm->nm_vfs, root);
	nm->nm_mp = mp;
	error = vibefs_wb_create(nm);
	if (error != 0)
		goto failcore;

	mp->mnt_data = nm;
	mp->mnt_flag |= MNT_LOCAL;
	mp->mnt_stat.f_namemax = VIBEFS_VFS_NAME_MAX;
	mp->mnt_fs_bshift = 12;
	mp->mnt_dev_bshift = DEV_BSHIFT;
	mp->mnt_iflag |= IMNT_MPSAFE | IMNT_CAN_RWTORO;
	vfs_getnewfsid(mp);
	error = set_statvfs_info(path, UIO_USERSPACE, paths, UIO_SYSSPACE,
	    mp->mnt_op->vfs_name, mp, curlwp);
	if (error != 0) {
		mp->mnt_data = NULL;
		goto failcore;
	}
	kmem_free(paths, (size_t)args->va_ndevs * MAXPATHLEN);
	vibefs_reg_add(nm, mp);
	atomic_inc_uint(&vibefs_nb_nmounts);
	return 0;

failcore:
	(void)vibefs_vfs_unmount(nm->nm_vfs, 1);
	vibefs_wb_destroy(nm);
fail:
	vibefs_nbmount_free(nm);
	kmem_free(paths, (size_t)args->va_ndevs * MAXPATHLEN);
	return error;
}

static int
vibefs_start(struct mount *mp, int flags)
{
	(void)mp;
	(void)flags;
	return 0;
}

static int
vibefs_nb_unmount(struct mount *mp, int mntflags)
{
	struct vibefs_nbmount *nm = VFSTOVIBEFS(mp);
	int error, flags = 0;

	if (mntflags & MNT_FORCE)
		flags |= FORCECLOSE;
	/* A snapshot may be under way: only a forced unmount ends it. */
	if (vibefs_mount_frozen(vibefs_vfs_mount_of(nm->nm_vfs))) {
		if (!(mntflags & MNT_FORCE))
			return EBUSY;
		(void)vibefs_mount_ext_thaw(vibefs_vfs_mount_of(nm->nm_vfs));
	}
	/* Every vnode goes: reclaim gives the nodes back to the core. */
	error = vflush(mp, NULL, flags);
	if (error != 0)
		return error;
	/* Before the core goes: a thaw that found it finishes first. */
	vibefs_reg_remove(nm);
	error = vibefs_vfs_unmount(nm->nm_vfs, (mntflags & MNT_FORCE) != 0);
	if (error == EBUSY) {
		vibefs_reg_add(nm, mp);
		return EBUSY;
	}
	/*
	 * Any other error (the labels could not be left clean) frees the
	 * mount all the same: the file system needs a check at the next
	 * mount, and the VFS must not keep a mount that is gone.
	 */
	if (error != 0)
		printf("vibefs: unmount: %s: the file system was not left "
		    "clean (error %d)\n", mp->mnt_stat.f_mntonname, error);
	vibefs_wb_destroy(nm);
	vibefs_nbmount_free(nm);
	mp->mnt_data = NULL;
	atomic_dec_uint(&vibefs_nb_nmounts);
	return 0;
}

static void
vibefs_init(void)
{
	mutex_init(&vibefs_reg_lock, MUTEX_DEFAULT, IPL_NONE);
	cv_init(&vibefs_reg_cv, "vibefsth");
}

static void
vibefs_done(void)
{
	cv_destroy(&vibefs_reg_cv);
	mutex_destroy(&vibefs_reg_lock);
}

const struct vnodeopv_desc * const vibefs_vnodeopv_descs[] = {
	&vibefs_fifoop_opv_desc,
	&vibefs_specop_opv_desc,
	&vibefs_vnodeop_opv_desc,
	NULL,
};

struct vfsops vibefs_vfsops = {
	.vfs_name = MOUNT_VIBEFS,
	.vfs_min_mount_data = sizeof(struct vibefs_args),
	.vfs_mount = vibefs_nb_mount,
	.vfs_start = vibefs_start,
	.vfs_unmount = vibefs_nb_unmount,
	.vfs_root = vibefs_root,
	.vfs_quotactl = (void *)eopnotsupp,
	.vfs_statvfs = vibefs_statvfs,
	.vfs_sync = vibefs_sync,
	.vfs_vget = vibefs_vget,
	.vfs_loadvnode = vibefs_loadvnode,
	.vfs_newvnode = (void *)eopnotsupp,
	.vfs_fhtovp = vibefs_fhtovp,
	.vfs_vptofh = vibefs_vptofh,
	.vfs_init = vibefs_init,
	.vfs_done = vibefs_done,
	.vfs_snapshot = (void *)eopnotsupp,
	.vfs_extattrctl = vfs_stdextattrctl,
	.vfs_suspendctl = genfs_suspendctl,
	.vfs_renamelock_enter = genfs_renamelock_enter,
	.vfs_renamelock_exit = genfs_renamelock_exit,
	.vfs_fsync = (void *)eopnotsupp,
	.vfs_opv_descs = vibefs_vnodeopv_descs,
};

/*
 * vfs.vibefs.usage: the space of each disk of a mounted file system, for
 * vibefsctl usage. The caller writes the fsid of the mount (the f_fsidx
 * of statvfs(2)) and reads a struct vibefs_vusage, which is what df says
 * (the reserve is not counted as available), so that usage and df agree
 * and the numbers come from the allocator, not from the disks. No secret
 * in it: df shows the same totals.
 */
static int
vibefs_sysctl_usage(SYSCTLFN_ARGS)
{
	mount_iterator_t *iter;
	struct mount *mp;
	struct vibefs_vusage *u;
	fsid_t fsid;
	size_t len;
	int error;

	if (newp == NULL || newlen != sizeof(fsid))
		return EINVAL;
	error = sysctl_copyin(l, newp, &fsid, sizeof(fsid));
	if (error != 0)
		return error;
	u = kmem_zalloc(sizeof(*u), KM_SLEEP);
	error = ENOENT;
	mountlist_iterator_init(&iter);
	while ((mp = mountlist_iterator_next(iter)) != NULL) {
		if (mp->mnt_stat.f_fsidx.__fsid_val[0] != fsid.__fsid_val[0] ||
		    mp->mnt_stat.f_fsidx.__fsid_val[1] != fsid.__fsid_val[1])
			continue;
		/* The mount is busy until the next one is asked for. */
		if (mp->mnt_op != &vibefs_vfsops || VFSTOVIBEFS(mp) == NULL)
			error = EINVAL;
		else {
			/*
			 * It waits for a grow or removal under way, which
			 * takes long: not with the sysctls held.
			 */
			sysctl_unlock();
			error = vibefs_mount_usage(vibefs_vfs_mount_of(
			    VFSTOVIBEFS(mp)->nm_vfs), u);
			sysctl_relock();
		}
		break;
	}
	mountlist_iterator_destroy(iter);
	if (error == 0) {
		len = sizeof(*u);
		if (oldp != NULL) {
			if (*oldlenp < len)
				len = *oldlenp;
			error = sysctl_copyout(l, u, oldp, len);
		}
		*oldlenp = len;
	}
	kmem_free(u, sizeof(*u));
	return error;
}

/*
 * vfs.vibefs.ctl: the control channel of a native mount (vibefs_kctl.h):
 * grow, remove a disk, subvolumes. The mount is found by its fsid, as in
 * vfs.vibefs.usage, and is busy (cannot be unmounted) while this runs.
 * Everything that changes the file system wants the privilege to update
 * the mount; the list of subvolumes does not.
 */

/* Are the two paths the same device (or the same file)? */
static int
vibefs_kctl_same(const char *a, const char *b)
{
	struct vnode *va, *vb;
	int same = 0;

	if (strcmp(a, b) == 0)
		return 1;
	if (namei_simple_kernel(a, NSM_FOLLOW_NOEMULROOT, &va) != 0)
		return 0;
	if (namei_simple_kernel(b, NSM_FOLLOW_NOEMULROOT, &vb) == 0) {
		if (va == vb)
			same = 1;
		else if ((va->v_type == VBLK || va->v_type == VCHR) &&
		    va->v_type == vb->v_type && va->v_rdev == vb->v_rdev)
			same = 1;
		vrele(vb);
	}
	vrele(va);
	return same;
}

static int
vibefs_kctl_grow(struct vibefs_nbmount *nm, struct vibefs_kctl *k)
{
	struct vibefs_mount *m = vibefs_vfs_mount_of(nm->nm_vfs);
	struct vibefs_grow_args ga;
	struct vibefs_dev **nd, **devs;
	unsigned n = k->kc_npaths, i, j, nopen = 0, keep = 0;
	int error = 0;

	if (n > VIBEFS_KCTL_PATHS ||
	    (k->kc_flags & ~(unsigned)(VIBEFS_GROW_DRYRUN |
	    VIBEFS_GROW_FORCE)) != 0)
		return EINVAL;
	for (i = 0; i < n; i++) {
		k->kc_path[i][VIBEFS_KCTL_PATHLEN - 1] = '\0';
		if (k->kc_path[i][0] != '/') {
			snprintf(k->kc_msg, sizeof(k->kc_msg), "the path of a "
			    "disk must be absolute");
			return EINVAL;
		}
		for (j = 0; j < i; j++)
			if (vibefs_kctl_same(k->kc_path[i], k->kc_path[j])) {
				snprintf(k->kc_msg, sizeof(k->kc_msg), "a disk "
				    "is given twice");
				return EEXIST;
			}
	}
	/* No new disk is fine: a disk that got bigger is looked for. */
	nd = n != 0 ? kmem_zalloc(n * sizeof(*nd), KM_SLEEP) : NULL;
	for (i = 0; i < n && error == 0; i++) {
		error = vibefs_nbdev_open(nm->nm_mp, k->kc_path[i], 0,
		    nm->nm_sector, &nd[nopen]);
		if (error != 0)
			snprintf(k->kc_msg, sizeof(k->kc_msg), "%s: error %d",
			    k->kc_path[i], error);
		else
			nopen++;
	}
	if (error == 0) {
		memset(&ga, 0, sizeof(ga));
		ga.ga_new = nd;
		ga.ga_nnew = n;
		ga.ga_flags = (int)k->kc_flags;
		error = vibefs_mount_grow(m, &ga, &k->kc_grow, k->kc_msg,
		    sizeof(k->kc_msg));
	}
	/* The file system keeps the devices it took, and only those. */
	for (i = 0; i < nopen; i++)
		if (vibefs_mount_has_dev(m, nd[i]))
			keep++;
	if (keep != 0) {
		devs = kmem_zalloc((nm->nm_ndevs + keep) * sizeof(*devs),
		    KM_SLEEP);
		memcpy(devs, nm->nm_devs, nm->nm_ndevs * sizeof(*devs));
		j = nm->nm_ndevs;
	} else {
		devs = NULL;
		j = 0;
	}
	for (i = 0; i < nopen; i++) {
		if (devs != NULL && vibefs_mount_has_dev(m, nd[i]))
			devs[j++] = nd[i];
		else
			vibefs_dev_close(nd[i]);
	}
	if (devs != NULL) {
		kmem_free(nm->nm_devs, nm->nm_ndevs * sizeof(*nm->nm_devs));
		nm->nm_devs = devs;
		nm->nm_ndevs = j;
	}
	if (nd != NULL)
		kmem_free(nd, n * sizeof(*nd));
	return error;
}

static int
vibefs_kctl_remove(struct vibefs_nbmount *nm, struct vibefs_kctl *k)
{
	struct vibefs_mount *m = vibefs_vfs_mount_of(nm->nm_vfs);
	struct vibefs_remove_args ra;
	struct vibefs_ctl_info ci;
	const char *name;
	uint32_t d;
	int found = 0, error;

	if ((k->kc_flags & ~(unsigned)VIBEFS_REMOVE_DRYRUN) != 0)
		return EINVAL;
	k->kc_path[0][VIBEFS_KCTL_PATHLEN - 1] = '\0';
	memset(&ra, 0, sizeof(ra));
	ra.ra_flags = (int)k->kc_flags;
	vibefs_mount_ctl_info(m, &ci);
	if (k->kc_path[0][0] == '#') {
		const char *p = k->kc_path[0] + 1;
		uint64_t v = 0;

		if (*p == '\0')
			return EINVAL;
		for (; *p >= '0' && *p <= '9'; p++) {
			v = v * 10 + (uint64_t)(*p - '0');
			if (v > UINT32_MAX)
				return EINVAL;
		}
		if (*p != '\0')
			return EINVAL;
		if (vibefs_mount_disk_name(m, (uint32_t)v) != NULL) {
			ra.ra_disk = (uint32_t)v;
			found = 1;
		}
	} else {
		for (d = 0; d < ci.ci_ndisks && !found; d++) {
			name = vibefs_mount_disk_name(m, d);
			if (name != NULL &&
			    vibefs_kctl_same(name, k->kc_path[0])) {
				ra.ra_disk = d;
				found = 1;
			}
		}
	}
	if (!found) {
		snprintf(k->kc_msg, sizeof(k->kc_msg), "not a disk of this "
		    "file system");
		return ENOENT;
	}
	error = vibefs_mount_remove(m, &ra, &k->kc_remove, k->kc_msg,
	    sizeof(k->kc_msg));
	/*
	 * A disk that left the file system is not held open any longer (it
	 * can be taken away, and a new disk can use its name).
	 */
	if (error == 0 && k->kc_remove.rr_done) {
		struct vibefs_dev **nd2;
		unsigned j = 0, i2;

		nd2 = kmem_zalloc(nm->nm_ndevs * sizeof(*nd2), KM_SLEEP);
		for (i2 = 0; i2 < nm->nm_ndevs; i2++) {
			if (nm->nm_devs[i2] != NULL &&
			    !vibefs_mount_has_dev(m, nm->nm_devs[i2]))
				vibefs_dev_close(nm->nm_devs[i2]);
			else
				nd2[j++] = nm->nm_devs[i2];
		}
		if (j == nm->nm_ndevs) {
			kmem_free(nd2, nm->nm_ndevs * sizeof(*nd2));
		} else {
			struct vibefs_dev **nd3 = kmem_zalloc(j * sizeof(*nd3),
			    KM_SLEEP);

			memcpy(nd3, nd2, j * sizeof(*nd3));
			kmem_free(nd2, nm->nm_ndevs * sizeof(*nd2));
			kmem_free(nm->nm_devs, nm->nm_ndevs *
			    sizeof(*nm->nm_devs));
			nm->nm_devs = nd3;
			nm->nm_ndevs = j;
		}
	}
	return error;
}

/* TRIM and freeze. */
static int
vibefs_kctl_quiet(struct mount *mp, struct vibefs_nbmount *nm,
    struct vibefs_kctl *k, struct lwp *l)
{
	struct vibefs_mount *m = vibefs_vfs_mount_of(nm->nm_vfs);
	int error;

	if (k->kc_verb == VIBEFS_KCTL_TRIM)
		return vibefs_vfs_errno(vibefs_vfs_trim(nm->nm_vfs,
		    &k->kc_bytes));
	k->kc_path[0][VIBEFS_KCTL_PATHLEN - 1] = '\0';
	if (vibefs_mount_frozen(m)) {
		snprintf(k->kc_msg, sizeof(k->kc_msg), "frozen already");
		return EBUSY;
	}
	/* What mappings changed goes to the disks first. */
	error = VFS_SYNC(mp, MNT_WAIT, l->l_cred);
	if (error != 0)
		return error;
	/* No operation on names is under way while it starts. */
	rw_enter(&nm->nm_namelock, RW_WRITER);
	error = vibefs_mount_ext_freeze(m, k->kc_path[0], k->kc_flags,
	    k->kc_msg, sizeof(k->kc_msg));
	rw_exit(&nm->nm_namelock);
	return error;
}

struct vibefs_kctl_svarg {
	struct vibefs_kctl *sa_k;
	int sa_full;
};

static int
vibefs_kctl_svfn(void *arg, const struct vibefs_subvol_info *si)
{
	struct vibefs_kctl_svarg *sa = arg;
	struct vibefs_kctl *k = sa->sa_k;

	if (k->kc_nsv >= VIBEFS_KCTL_SVMAX) {
		sa->sa_full = 1;
		return 1;
	}
	k->kc_sv[k->kc_nsv].ks_id = si->si_id;
	k->kc_sv[k->kc_nsv].ks_state = si->si_state;
	strlcpy(k->kc_sv[k->kc_nsv].ks_name, si->si_name,
	    sizeof(k->kc_sv[k->kc_nsv].ks_name));
	k->kc_nsv++;
	return 0;
}

static int
vibefs_kctl_subvol(struct vibefs_nbmount *nm, struct vibefs_kctl *k)
{
	struct vibefs_kctl_svarg sa;
	uint32_t id = 0;
	int error;

	k->kc_name[sizeof(k->kc_name) - 1] = '\0';
	switch (k->kc_verb) {
	case VIBEFS_KCTL_SVCREATE:
		error = vibefs_vfs_subvol_create(nm->nm_vfs, k->kc_name, &id);
		if (error == 0)
			k->kc_id = id;
		else
			snprintf(k->kc_msg, sizeof(k->kc_msg), "the subvolume "
			    "was not made");
		return error;
	case VIBEFS_KCTL_SVDELETE:
		error = vibefs_vfs_subvol_find(nm->nm_vfs, k->kc_name, &id);
		if (error == 0)
			error = vibefs_vfs_subvol_delete(nm->nm_vfs, id);
		if (error == 0)
			k->kc_id = id;
		else
			snprintf(k->kc_msg, sizeof(k->kc_msg), "the subvolume "
			    "was not removed");
		return error;
	default:
		sa.sa_k = k;
		sa.sa_full = 0;
		k->kc_nsv = 0;
		error = vibefs_vfs_subvol_list(nm->nm_vfs, vibefs_kctl_svfn,
		    &sa);
		/* More than fit: the first ones are given, and it is said. */
		if (sa.sa_full) {
			k->kc_more = 1;
			return 0;
		}
		return error;
	}
}

static int
vibefs_sysctl_ctl(SYSCTLFN_ARGS)
{
	mount_iterator_t *iter;
	struct mount *mp;
	struct vibefs_kctl *k;
	struct vibefs_nbmount *nm;
	int error;

	if (newp == NULL || newlen != sizeof(*k) || oldp == NULL ||
	    *oldlenp != sizeof(*k))
		return EINVAL;
	k = kmem_zalloc(sizeof(*k), KM_SLEEP);
	error = sysctl_copyin(l, newp, k, sizeof(*k));
	if (error != 0)
		goto out;
	if (k->kc_verb == VIBEFS_KCTL_THAW) {
		error = vibefs_kctl_thaw(k, l);
		if (error == 0) {
			error = sysctl_copyout(l, k, oldp, sizeof(*k));
			*oldlenp = sizeof(*k);
		}
		goto out;
	}
	error = ENOENT;
	mountlist_iterator_init(&iter);
	while ((mp = mountlist_iterator_next(iter)) != NULL) {
		if (mp->mnt_stat.f_fsidx.__fsid_val[0] != k->kc_fsid[0] ||
		    mp->mnt_stat.f_fsidx.__fsid_val[1] != k->kc_fsid[1])
			continue;
		if (mp->mnt_op != &vibefs_vfsops || VFSTOVIBEFS(mp) == NULL) {
			error = EINVAL;
			break;
		}
		nm = VFSTOVIBEFS(mp);
		error = 0;
		if (k->kc_verb != VIBEFS_KCTL_SVLIST)
			error = kauth_authorize_system(l->l_cred,
			    KAUTH_SYSTEM_MOUNT, KAUTH_REQ_SYSTEM_MOUNT_UPDATE,
			    mp, NULL, NULL);
		if (error != 0)
			break;
		k->kc_msg[0] = '\0';
		if (k->kc_verb == VIBEFS_KCTL_CACHE) {
			k->kc_name[sizeof(k->kc_name) - 1] = '\0';
			k->kc_error = vibefs_mount_cache(
			    vibefs_vfs_mount_of(nm->nm_vfs), k->kc_name,
			    k->kc_msg, sizeof(k->kc_msg));
			break;
		}
		/*
		 * What follows may take minutes. A sysctl that writes holds
		 * the tree of all of them, for the whole system, so it is
		 * let go: nm_ctllock keeps these one at a time. It is taken
		 * back while the mount is still held by the iterator.
		 */
		sysctl_unlock();
		mutex_enter(&nm->nm_ctllock);
		switch (k->kc_verb) {
		case VIBEFS_KCTL_TRIM:
		case VIBEFS_KCTL_FREEZE:
			k->kc_error = vibefs_kctl_quiet(mp, nm, k, l);
			break;
		case VIBEFS_KCTL_GROW:
			k->kc_error = vibefs_kctl_grow(nm, k);
			break;
		case VIBEFS_KCTL_REMOVE:
			k->kc_error = vibefs_kctl_remove(nm, k);
			break;
		case VIBEFS_KCTL_SVCREATE:
		case VIBEFS_KCTL_SVDELETE:
		case VIBEFS_KCTL_SVLIST:
			/*
			 * Every freeze takes nm_ctllock: the answer holds
			 * until this is done.
			 */
			if (k->kc_verb != VIBEFS_KCTL_SVLIST &&
			    vibefs_mount_frozen(
			    vibefs_vfs_mount_of(nm->nm_vfs))) {
				snprintf(k->kc_msg, sizeof(k->kc_msg),
				    "the file system is frozen");
				k->kc_error = EBUSY;
				break;
			}
			k->kc_error = vibefs_kctl_subvol(nm, k);
			break;
		default:
			error = EINVAL;
			break;
		}
		mutex_exit(&nm->nm_ctllock);
		sysctl_relock();
		break;
	}
	mountlist_iterator_destroy(iter);
	if (error == 0) {
			error = sysctl_copyout(l, k, oldp, sizeof(*k));
		*oldlenp = sizeof(*k);
	}
out:
	kmem_free(k, sizeof(*k));
	return error;
}

/* vfs.vibefs: read-only counters, for the tests and for whoever debugs. */
static void
vibefs_sysctl_setup(void)
{
	const struct sysctlnode *node = NULL;

	if (sysctl_createv(&vibefs_sysctllog, 0, NULL, &node,
	    CTLFLAG_PERMANENT, CTLTYPE_NODE, "vibefs",
	    SYSCTL_DESCR("Vibe FS"), NULL, 0, NULL, 0,
	    CTL_VFS, CTL_CREATE, CTL_EOL) != 0)
		return;
	(void)sysctl_createv(&vibefs_sysctllog, 0, &node, NULL,
	    CTLFLAG_PERMANENT | CTLFLAG_READONLY, CTLTYPE_INT, "mounts",
	    SYSCTL_DESCR("Vibe FS file systems mounted"), NULL, 0,
	    __UNVOLATILE(&vibefs_nb_nmounts), 0, CTL_CREATE, CTL_EOL);
	(void)sysctl_createv(&vibefs_sysctllog, 0, &node, NULL,
	    CTLFLAG_PERMANENT | CTLFLAG_READONLY, CTLTYPE_INT, "vnodes",
	    SYSCTL_DESCR("Vibe FS vnodes in use"), NULL, 0,
	    __UNVOLATILE(&vibefs_nb_nnodes), 0, CTL_CREATE, CTL_EOL);
	(void)sysctl_createv(&vibefs_sysctllog, 0, &node, NULL,
	    CTLFLAG_PERMANENT | CTLFLAG_READONLY, CTLTYPE_QUAD, "kmem",
	    SYSCTL_DESCR("Bytes of kernel memory held by the core"), NULL, 0,
	    __UNVOLATILE(&vibefs_nb_kmem), 0, CTL_CREATE, CTL_EOL);
	(void)sysctl_createv(&vibefs_sysctllog, 0, &node, NULL,
	    CTLFLAG_PERMANENT | CTLFLAG_READWRITE | CTLFLAG_ANYWRITE,
	    CTLTYPE_STRUCT, "usage",
	    SYSCTL_DESCR("Space by disk of a file system (write its fsid)"),
	    vibefs_sysctl_usage, 0, NULL, sizeof(struct vibefs_vusage),
	    CTL_CREATE, CTL_EOL);
	(void)sysctl_createv(&vibefs_sysctllog, 0, &node, NULL,
	    CTLFLAG_PERMANENT | CTLFLAG_READWRITE | CTLFLAG_ANYWRITE,
	    CTLTYPE_STRUCT, "ctl",
	    SYSCTL_DESCR("Grow, remove a disk, subvolumes of a file system"),
	    vibefs_sysctl_ctl, 0, NULL, sizeof(struct vibefs_kctl),
	    CTL_CREATE, CTL_EOL);
}

static int
vibefs_modcmd(modcmd_t cmd, void *arg)
{
	int error;

	(void)arg;
	switch (cmd) {
	case MODULE_CMD_INIT:
		vibefs_nbdev_init();
		error = vfs_attach(&vibefs_vfsops);
		if (error == 0)
			vibefs_sysctl_setup();
		else
			vibefs_nbdev_fini();
		return error;
	case MODULE_CMD_FINI:
		error = vfs_detach(&vibefs_vfsops);
		if (error != 0)
			return error;
		sysctl_teardown(&vibefs_sysctllog);
		vibefs_nbdev_fini();
		if (vibefs_nb_nnodes != 0 || vibefs_nb_kmem != 0)
			printf("vibefs: unloaded with %u vnodes and %llu bytes "
			    "of memory not given back\n", vibefs_nb_nnodes,
			    (unsigned long long)vibefs_nb_kmem);
		return 0;
	default:
		return ENOTTY;
	}
}
