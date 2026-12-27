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
 * The NetBSD side of Vibe FS (kernel and rump): the structures that tie
 * the VFS (mounts, vnodes) to the portable core, through core/vibefs_vfs.h.
 *
 * Locking. The core has its own locks (see the headers of the core) and
 * is safe to call from any number of threads, so the vnode locks of the
 * VFS only keep the VFS itself consistent; they are never held while
 * waiting for anything of the core's but its own calls. This layer adds
 * these locks, all leaves that nothing else is called under:
 *   - nm_namelock, of one mount: the names. Every operation that makes,
 *     removes or looks a name up holds it shared for the core call and
 *     the name cache update that follows; a rename holds it exclusive, so
 *     that the decision it takes on the two names and the change are one
 *     step, and no lookup can enter in the name cache a name that the
 *     rename has just moved. Nothing that waits for a vnode lock is called
 *     under it;
 *   - vn_iolock, of one node: protects vn_rf and vn_wf (the open files
 *     that the node reads and writes through);
 *   - the lock of the mount list of devices needs none: it is written
 *     at mount and unmount only;
 *   - nothing else.
 * The order of everything, from the outermost: VFS locks (rename lock,
 * vnode locks, as the VFS orders them), nm_namelock, vn_iolock, then the
 * locks of the core (sum, region, pend, the locks of the cache). vn_iolock
 * is held across
 * vibefs_vfs_open (which reads the inode, so it can wait for a disk);
 * the opened files are used after it is dropped.
 */

#ifndef VIBEFS_NB_H
#define VIBEFS_NB_H

#include <sys/param.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/kauth.h>
#include <sys/mutex.h>
#include <sys/rwlock.h>

#include <miscfs/genfs/genfs_node.h>

#include "vibefs_args.h"
#include "vibefs_vfs.h"

/* The mount. */
struct vibefs_nbmount {
	struct mount	*nm_mp;
	struct vibefs_vfs *nm_vfs;
	struct vibefs_dev **nm_devs;	/* nm_ndevs open devices */
	unsigned	nm_ndevs;
	unsigned	nm_sector;	/* sector size asked at the mount, 0: ask the disk */
	kmutex_t	nm_ctllock;	/* nm_devs and nm_ndevs, vfs.vibefs.ctl */
	vibefs_ino_t	nm_rootino;
	int		nm_degraded;	/* mounted with disks missing: read-only */
	int		nm_cio;		/* -o cio: as if every file had the flag */
	/*
	 * A change to read-only is in progress (set and read with atomic
	 * operations, no lock): files are not opened for writing meanwhile.
	 */
	volatile unsigned nm_remounting;
	/*
	 * Files open for writing, counted from vibefs_open to vibefs_close
	 * (atomic operations): v_writecount of the VFS is raised only after
	 * VOP_OPEN returns, so an open that is in flight does not show in
	 * vflush(WRITECLOSE); this does. The count of a vnode that goes
	 * without its closes (forced) is taken off at reclaim.
	 */
	volatile unsigned nm_wopen;
	krwlock_t	nm_namelock;	/* names: see the top of this file */
	/* The mounts that thaw finds (vibefs_reg_lock). */
	struct vibefs_nbmount *nm_next;
	uint32_t	nm_fsid[2];
	unsigned	nm_refs;
	struct vibefs_wb *nm_wb;	/* write-behind: vibefs_wb.c */
};

#define VFSTOVIBEFS(mp)	((struct vibefs_nbmount *)(mp)->mnt_data)

/*
 * A write file that was replaced while it could still be in use (the page
 * writer uses the file without the lock of the vnode): kept, and closed
 * at reclaim, when nobody can have it.
 */
struct vibefs_nbold {
	struct vibefs_nbold *no_next;
	struct vibefs_vfile *no_f;
};

/*
 * The node of a vnode. The genfs node must be first: the VFS finds it
 * through v_data (VTOG).
 *
 * vn_ic is the inode, with the reference that the vnode holds from
 * vfs_loadvnode until vop_reclaim. vn_ino is the key of the vnode cache.
 * vn_rf and vn_wf are open files of the core, made when the node is first
 * read or written: the vnode layer checked who may read and write at
 * VOP_OPEN, and the core wants an open file for each read and write
 * (vibefs_vfs.h), so the node keeps one of each for all its callers.
 */
struct vibefs_node {
	struct genfs_node vn_genfs;	/* first */
	struct vnode	*vn_vnode;
	struct vibefs_ic *vn_ic;
	vibefs_ino_t	vn_ino;
	kmutex_t	vn_iolock;	/* protects vn_rf, vn_wf, vn_old */
	struct vibefs_vfile *vn_rf;
	struct vibefs_vfile *vn_wf;
	struct vibefs_nbold *vn_old;	/* files closed at reclaim */
	struct lockf	*vn_lockf;
	volatile unsigned vn_wopen;	/* opens for writing, see nm_wopen */
};

#define VTOVN(vp)	((struct vibefs_node *)(vp)->v_data)

/* The caller of a vnode operation, as the core wants it. */
#define VIBEFS_NB_MAXGROUPS	(NGROUPS_MAX + 1)
struct vibefs_nbcred {
	struct vibefs_cred nc_cred;
	uint32_t	nc_groups[VIBEFS_NB_MAXGROUPS];
};

void	vibefs_nb_cred(kauth_cred_t cred, struct vibefs_nbcred *nc);

/* vibefs_vfsops.c */
extern const struct vnodeopv_desc vibefs_vnodeop_opv_desc;
extern const struct vnodeopv_desc vibefs_specop_opv_desc;
extern const struct vnodeopv_desc vibefs_fifoop_opv_desc;
extern int (**vibefs_vnodeop_p)(void *);
extern int (**vibefs_specop_p)(void *);
extern int (**vibefs_fifoop_p)(void *);
extern const struct genfs_ops vibefs_genfsops;
extern volatile unsigned vibefs_nb_nnodes;

/* vibefs_vnops.c */
int	vibefs_nb_getvnode(struct mount *, vibefs_ino_t, int, struct vnode **);
int	vibefs_nb_fromic(struct mount *, struct vibefs_ic *, struct vnode **);

int	vibefs_nb_corewrite(struct vnode *, struct vibefs_cred *, off_t,
	    const void *, size_t, unsigned, size_t *);
/* Writes every dirty page of the mount and waits; 0 or the data error. */
int	vibefs_nb_flush_all(struct vibefs_nbmount *);

/* vibefs_wb.c: see there. */
int	vibefs_wb_create(struct vibefs_nbmount *);
void	vibefs_wb_destroy(struct vibefs_nbmount *);
int	vibefs_wb_gop_write(struct vnode *, struct vm_page **, int, int);
void	vibefs_wb_wait(struct vnode *);	/* no page under writeback */
void	vibefs_wb_running_wait(struct vibefs_wb *);
bool	vibefs_wb_stopped(struct vibefs_wb *);
void	vibefs_wb_drain(struct vibefs_wb *, int);
bool	vibefs_wb_draining(struct vibefs_wb *);
void	vibefs_wb_mod_enter(struct vibefs_wb *);
void	vibefs_wb_mod_exit(struct vibefs_wb *);

/*
 * vibefs_os_nb.c: the devices. vibefs_nbdev_open makes a device of the
 * core from a block device or an image file given by a path in kernel
 * memory, opened as the VFS opens a disk for a mount (checks the right to
 * mount it, refuses one that is mounted or in use). vibefs_nbdev_close
 * closes it and gives the vnode back.
 */
int	vibefs_nbdev_open(struct mount *, const char *path, int rdonly,
	    uint32_t sector_hint, struct vibefs_dev **devp);
void	vibefs_nbdev_close(struct vibefs_dev *dev);
/* Was it given back (d_release) because its disk left the file system? */
int	vibefs_nbdev_released(const struct vibefs_dev *dev);
/*
 * Opens the device for writing too, if it was opened only for reading (a
 * mount that becomes read-write); checks the right to do it as the mount
 * does. The mode stays as it was on an error.
 */
int	vibefs_nbdev_writable(struct mount *, struct vibefs_dev *dev);
/*
 * For a mount that becomes, or stays, read-only: the lock on an image file
 * becomes shared, so that other read-only mounts can have it too.
 */
void	vibefs_nbdev_readonly(struct vibefs_dev *dev);
/*
 * vibefs_nbdev_open marks a block device as taken by mp, atomically with
 * the test that it is free; vibefs_nbdev_close clears the mark. init and
 * fini make and destroy the lock of that pair (module load and unload).
 */
void	vibefs_nbdev_init(void);
void	vibefs_nbdev_fini(void);

#endif /* !VIBEFS_NB_H */
