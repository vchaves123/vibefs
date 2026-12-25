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
 * The operations of a mounted file system, VFS style: what the FUSE
 * daemon (Linux) and the NetBSD vnode layer (kernel and rump) call. It
 * is independent of the operating system and sits on top of the inode
 * and directory layers (vibefs_inode.h, vibefs_dir.h), adding what
 * those leave to "the VFS": credentials and the POSIX permission rules,
 * the flags immutable and append-only, the sticky bit, setuid and setgid
 * handling, the access time policy, open files, file handles for NFS,
 * statvfs, and the read-only state a failed disk leaves the file system
 * in.
 *
 * Division of work with the operating system layer.
 *   - The OS layer walks paths, one name at a time with vibefs_vfs_lookup
 *     (so search permission is checked at each directory), follows
 *     symbolic links (ELOOP, the length of the whole path, VIBEFS_PATH_MAX),
 *     applies the umask to the modes it passes, keeps the cache of file
 *     data (page cache, UBC), turns the open flags of its system into
 *     VIBEFS_OPEN_*, and decides who is the superuser (vc_super).
 *   - This layer checks permissions, always, with the credentials it is
 *     given, whether the call comes from a kernel or from a daemon. A
 *     credential with vc_super set bypasses the checks of read, write
 *     and search permission and of ownership; it never bypasses the
 *     immutable flag, the read-only state or the limits of the format.
 *   - Everything is POSIX errno: ENXIO, ENODEV and EBADMSG from the layers
 *     below reach the caller as EIO. The OS layer negates them for libfuse.
 *
 * Nodes. A node is a vibefs_ic: an inode in memory with a reference. The
 * functions that find or make a file return a node with a reference, that
 * the caller gives back with vibefs_vfs_put. A deleted file that a node
 * (or an open file) still holds lives on until the last reference goes.
 *
 * Open files (struct vibefs_vfile) are optional for kernels, which keep
 * their own state per vnode: read, write, fsync and fallocate take one for
 * the open mode, and a kernel keeps one per vnode (opened by VOP_OPEN,
 * closed by VOP_CLOSE) and gives the I/O flags with each call. The open
 * count of the mount is the number of open files not yet closed.
 *
 * Permission checks that decide about a name (unlink, rmdir, rename) run
 * under the lock of names with the files found (vibefs_dir_*_g), so they
 * are about the files the operation really changes. The ones that only
 * look at one directory (create, mkdir, mknod, symlink, link, lookup,
 * readdir) look at it before calling the directory layer; a chmod that
 * races with them may be seen or not, as in any POSIX system. Changes of
 * attributes decide under the lock of the inode (vibefs_ic_modify), so
 * clearing setuid or checking ownership cannot be overtaken by another
 * change.
 *
 * Order of the checks of an operation, which the tests pin down:
 *   1. read-only (EROFS) for operations that change something;
 *   2. the type of the directory or file (ENOTDIR, EISDIR...);
 *   3. permission on the directory (EACCES), then the flags immutable
 *      and append-only (EPERM), then the sticky bit (EPERM);
 *   4. the name rules and the state of the directory (the layer below:
 *      EINVAL, ENAMETOOLONG, EEXIST, ENOENT, ENOTEMPTY, EMLINK...).
 *
 * The read-only state (R30). A mount made read-only is read-only. A
 * read-write mount becomes read-only, for good (until it is unmounted
 * and mounted again), the first time
 *   - the OS layer calls vibefs_vfs_fail (a disk was removed, its driver
 *     reported a permanent error), or
 *   - an operation that changes the file system (or vibefs_vfs_sync)
 *     gets EIO, ENXIO or ENODEV from the layers below, or any operation
 *     gets ENXIO or ENODEV (a disk that is not there).
 * From then on every operation that would change the file system fails
 * with EROFS before it starts; reads, lookups and readdir keep working
 * on what is in memory and on the disks that remain. The state is
 * queried with vibefs_vfs_failed (the errno that caused it, 0 if none)
 * and shows as VIBEFS_VS_RDONLY in vibefs_vfs_statvfs. It is not written
 * to the disk: the labels are dirty, as for any read-write mount, so the
 * next mount needs the check the spec asks for (vibefsdebug check) and
 * -f. What was confirmed (written by a sync that succeeded) is not
 * touched: nothing new is accepted, and what is still dirty in the cache
 * is a state the file system was in, so the writer thread and the
 * unmount go on trying to write it and, if they cannot, leave the labels
 * dirty.
 *
 * Locks. This layer has one lock of its own, vv_lock, that protects the
 * state, the open count, the count of puts in progress (the one that
 * drops the last reference still uses the mount after it; the unmount
 * waits for it with EBUSY) and the gate of the remount (below); it is a
 * leaf: nothing is called with it held, except that a switch or an
 * operation waits on the gate with it (the wait gives it up). Every other lock is taken by the layers below, in the order of
 * vibefs_inode.h and vibefs_dir.h. The guards run under the lock of names
 * and take the lock of one inode at a time, for a moment, to read it.
 * The remount (vibefs_vfs_remount) is serialized with the operations by a
 * gate: every operation that can touch the allocator, the writers or the
 * mode of the mount enters it for its duration (all of them but the ones
 * that only read the attributes of a node or its file handle), and the
 * switch waits for the operations inside to leave and holds new ones out.
 * The order of the locks, from the outermost, is then: the gate (vv_lock,
 * released before anything else is taken), mnt_grow_lock, the locks of
 * names and inodes in vibefs_dir.h and vibefs_inode.h, mnt_label_lock, the
 * sum, region, pend and cache locks of the allocator and the cache;
 * mnt_fail_lock, a leaf, is taken for a moment from anywhere. An operation
 * never calls another that enters the gate, and a function it calls back
 * (the one of vibefs_vfs_readdir) must not call one.
 * Operations may run in any number of threads;
 unmounting needs no
 * operation in flight and no node or open file left (EBADF/EBUSY are
 * returned for what can be seen; the OS layer drains the rest).
 */

#ifndef VIBEFS_VFS_H
#define VIBEFS_VFS_H

#include <stddef.h>
#include <stdint.h>

#include "vibefs_dir.h"
#include "vibefs_inode.h"
#include "vibefs_mount.h"

/* Limits the OS layer needs (pathconf, statvfs). */
#define VIBEFS_VFS_NAME_MAX	VIBEFS_NAME_MAX		/* 255 bytes */
#define VIBEFS_VFS_PATH_MAX	4096			/* with the NUL */
#define VIBEFS_VFS_LINK_MAX	UINT32_MAX
#define VIBEFS_VFS_FILE_MAX	VIBEFS_FILE_SIZE_MAX	/* 2^63 - 1 bytes */

/*
 * Who is calling. The groups are the supplementary ones; vc_gid is
 * always a member. vc_super: the OS layer says this caller is privileged
 * (uid 0 for FUSE, the kauth decision in the NetBSD kernel).
 */
struct vibefs_cred {
	uint32_t	vc_uid;
	uint32_t	vc_gid;
	const uint32_t	*vc_groups;
	unsigned	vc_ngroups;
	int		vc_super;
};

/* Permission bits for vibefs_vfs_access: as R_OK, W_OK, X_OK (0: exists). */
#define VIBEFS_ACC_X		1
#define VIBEFS_ACC_W		2
#define VIBEFS_ACC_R		4

/* Mount options of this layer. */
#define VIBEFS_VFS_NOATIME	0x1	/* never update the access time */
#define VIBEFS_VFS_STRICTATIME	0x2	/* update it on every read */
#define VIBEFS_VFS_BSDGROUPS	0x4	/* new files take the group of the
					   directory, not of the caller */

struct vibefs_vfs_args {
	int		va_flags;
	uint32_t	va_subvol;	/* mounted subvolume (0: the root one) */
	const char	*va_subvol_name;	/* if not NULL, the subvolume with this
					   name instead of va_subvol */
};

struct vibefs_vfs;
struct vibefs_vfile;

/*
 * Mounts the file system (vibefs_mount, same arguments and errors) and
 * makes the VFS layer of it. ENOENT if the subvolume does not exist.
 */
int	vibefs_vfs_mount(struct vibefs_dev *const *devs, unsigned ndevs,
	    const struct vibefs_mount_args *ma,
	    const struct vibefs_vfs_args *va, struct vibefs_vfs **vp,
	    char *msg, size_t msglen);

/*
 * Unmounts and frees. EBUSY if files are open or nodes are in memory,
 * unless force (the references are then lost). Otherwise as
 * vibefs_unmount: EIO if the labels could not be left clean. The mount
 * is freed in every case but EBUSY.
 */
int	vibefs_vfs_unmount(struct vibefs_vfs *v, int force);
/*
 * Changes the mode of the mounted file system (vibefs_mount_remount, same
 * arguments and errors; rdonly != 0: to read-only). Waits for the
 * operations in progress, keeps new ones waiting while it works (they run
 * afterwards, in the new mode: the ones that change something get EROFS
 * after a switch to read-only), and leaves nodes and open files alone.
 * Files open for writing stay open and fail with EROFS on write: refusing
 * the switch while there are any is for the OS layer, which knows what is
 * open and holds data of its own (page cache) to write first. An
 * unmount asked meanwhile gets EBUSY. A switch that cannot finish leaves
 * the file system as it was, with the errno; when it cannot even put the
 * labels back, the file system is failed (vibefs_vfs_failed).
 */
int	vibefs_vfs_remount(struct vibefs_vfs *v, int rdonly, int flags,
	    char *msg, size_t msglen);
/* Frees everything without writing, as if the machine stopped (tests). */
void	vibefs_vfs_drop(struct vibefs_vfs *v);
/* The mount underneath, for tools and tests. */
struct vibefs_mount *vibefs_vfs_mount_of(struct vibefs_vfs *v);

/*
 * The read-only state. vibefs_vfs_fail is for the OS layer: a disk went
 * away or reported a permanent error (error: the errno, EIO if 0). The
 * first cause is kept. vibefs_vfs_failed returns it, or 0.
 * vibefs_vfs_rdonly is true for a mount made read-only too.
 */
void	vibefs_vfs_fail(struct vibefs_vfs *v, int error);
int	vibefs_vfs_failed(struct vibefs_vfs *v);
int	vibefs_vfs_rdonly(struct vibefs_vfs *v);

/*
 * Maps the errno of the layers below to the one the OS sees: ENXIO,
 * ENODEV and EBADMSG are EIO. Every function here does it.
 */
int	vibefs_vfs_errno(int error);

/* Nodes. */
int	vibefs_vfs_root(struct vibefs_vfs *v, struct vibefs_ic **np);
/* Gives a reference back; the last one on a deleted file deletes it. */
int	vibefs_vfs_put(struct vibefs_vfs *v, struct vibefs_ic *node);
vibefs_ino_t vibefs_vfs_ino(const struct vibefs_ic *node);
/*
 * A node by inode number (VFS_VGET, FUSE nodeid): ENOENT if the inode
 * is not in use or not in the mounted subvolume.
 */
int	vibefs_vfs_vget(struct vibefs_vfs *v, vibefs_ino_t ino,
	    struct vibefs_ic **np);

/*
 * File handles for NFS: 20 bytes, little endian: inode (8), generation
 * (8), subvolume (4). A handle whose file is gone, was deleted and its
 * number reused, or is not in this subvolume, or is not 20 bytes, gives
 * ESTALE. No permission is checked: the NFS server decides who may use
 * a handle, and later operations check the caller as always.
 */
#define VIBEFS_FH_SIZE	20
int	vibefs_vfs_fh_make(struct vibefs_ic *node,
	    uint8_t fh[VIBEFS_FH_SIZE]);
int	vibefs_vfs_fh_get(struct vibefs_vfs *v, const uint8_t *fh, size_t len,
	    struct vibefs_ic **np);

/* Attributes, as stat gives them. */
struct vibefs_vattr {
	vibefs_ino_t	va_ino;
	uint64_t	va_gen;
	uint32_t	va_subvol;
	uint32_t	va_mode;	/* type and permissions (st_mode) */
	uint32_t	va_type;	/* VIBEFS_DT_* */
	uint32_t	va_nlink;
	uint32_t	va_uid, va_gid;
	uint32_t	va_rdev_major, va_rdev_minor;
	uint64_t	va_size;	/* a directory: 4096 per node of the tree,
					   at least 4096 */
	uint64_t	va_blocks;	/* 512-byte units */
	uint32_t	va_blksize;	/* preferred I/O: the data block */
	uint32_t	va_flags;	/* VIBEFS_UF_*, VIBEFS_SF_* */
	int		va_cio;		/* the CIO flag of the inode */
	struct vibefs_timespec va_atime, va_mtime, va_ctime, va_btime;
};

/* The link count alone: 0 once the last name is gone. */
uint32_t vibefs_vfs_nlink(struct vibefs_ic *node);
void	vibefs_vfs_getattr(struct vibefs_vfs *v, struct vibefs_ic *node,
	    struct vibefs_vattr *a);

/* What vibefs_vfs_setattr changes. */
#define VIBEFS_VA_MODE		0x01	/* permission bits */
#define VIBEFS_VA_UID		0x02
#define VIBEFS_VA_GID		0x04
#define VIBEFS_VA_SIZE		0x08	/* truncate */
#define VIBEFS_VA_ATIME		0x10	/* to sa_atime */
#define VIBEFS_VA_MTIME		0x20	/* to sa_mtime */
#define VIBEFS_VA_ATIME_NOW	0x40	/* to now (needs write permission) */
#define VIBEFS_VA_MTIME_NOW	0x80
#define VIBEFS_VA_FLAGS		0x100

struct vibefs_vsetattr {
	unsigned	sa_mask;
	uint16_t	sa_mode;
	uint32_t	sa_uid, sa_gid;
	uint64_t	sa_size;
	struct vibefs_timespec sa_atime, sa_mtime;
	uint32_t	sa_flags;
};

/*
 * chmod, chown, truncate, utimes and chflags in one call; all the checks
 * come before any change. Rules:
 *   - chmod, chown, flags: the owner or the superuser, else EPERM. chown
 *     of the uid and giving the file to a group the caller is not in:
 *     superuser only. A non-owner cannot even chown to the same ids.
 *   - chmod by a caller that is not in the group of the file clears
 *     setgid; chown and truncate by a caller that is not the superuser
 *     clear setuid and setgid (not on directories).
 *   - times: explicit ones need the owner; "now" ones also accept write
 *     permission (EACCES otherwise).
 *   - truncate: a regular file (EISDIR for a directory, EINVAL for other
 *     types), write permission (EACCES), size at most 2^63 - 1 (EFBIG).
 *   - a file that is immutable or append-only (user or system flag)
 *     takes none of these (EPERM) except a change of flags; the flags of
 *     the system (SF_*) are changed by the superuser only, and if one of
 *     the system flags immutable or append is on, by the superuser only
 *     at all; unknown bits are EINVAL.
 *   - the sticky bit on a file that is not a directory is kept as given.
 * The ctime goes to now whenever something changes.
 * With a size, the checks are made under the locks of the file, so that
 * a concurrent chflags cannot come between them and the truncation, and
 * the other attributes are stored before the data is cut (times, last):
 * an error before the cut leaves the file as it was, except for what
 * was stored already (clearing setuid and setgid is the safe side).
 */
int	vibefs_vfs_setattr(struct vibefs_vfs *v, const struct vibefs_cred *cr,
	    struct vibefs_ic *node, const struct vibefs_vsetattr *sa);

/*
 * setattr through an open file (ftruncate, fchmod, futimens): the same
 * rules, except that a size change through a file opened for writing
 * needs no write permission on the file now (the permission was checked
 * when it was opened, and POSIX lets ftruncate work after a chmod 0).
 * Everything else, the flags and the read-only state included, as for
 * vibefs_vfs_setattr. Declared after the types of open files below.
 */
struct vibefs_vfile;
int	vibefs_vfs_fsetattr(struct vibefs_vfs *v, const struct vibefs_cred *cr,
	    struct vibefs_vfile *f, const struct vibefs_vsetattr *sa);

/*
 * Whether the caller may do mode (VIBEFS_ACC_*, or 0 for existence):
 * EACCES; EROFS asking to write a file, directory or link on a read-only
 * mount; EPERM asking to write an immutable file.
 */
int	vibefs_vfs_access(struct vibefs_vfs *v, const struct vibefs_cred *cr,
	    struct vibefs_ic *node, unsigned mode);

/*
 * Names. Creation and removal need the directory writable and searchable,
 * as POSIX; lookup needs it searchable (np may be NULL to only test).
 */
int	vibefs_vfs_lookup(struct vibefs_vfs *v, const struct vibefs_cred *cr,
	    struct vibefs_ic *dir, const char *name, size_t namelen,
	    struct vibefs_ic **np);
/*
 * New files: the owner is the caller; the group is the caller's, or the
 * directory's if it has setgid (or with VIBEFS_VFS_BSDGROUPS); a new
 * directory in a setgid directory is setgid; the CIO flag of the
 * directory is inherited. mode is the permission bits (07777) after the
 * umask. Nothing can be made in an immutable directory (EPERM); in an
 * append-only one things can be added.
 */
int	vibefs_vfs_create(struct vibefs_vfs *v, const struct vibefs_cred *cr,
	    struct vibefs_ic *dir, const char *name, size_t namelen,
	    uint16_t mode, struct vibefs_ic **np);
int	vibefs_vfs_mkdir(struct vibefs_vfs *v, const struct vibefs_cred *cr,
	    struct vibefs_ic *dir, const char *name, size_t namelen,
	    uint16_t mode, struct vibefs_ic **np);
/*
 * type is VIBEFS_S_IFREG, _IFIFO, _IFSOCK, _IFCHR or _IFBLK (the two
 * devices only for the superuser, EPERM; any other type EINVAL).
 */
int	vibefs_vfs_mknod(struct vibefs_vfs *v, const struct vibefs_cred *cr,
	    struct vibefs_ic *dir, const char *name, size_t namelen,
	    uint16_t type, uint16_t mode, uint32_t rdev_major,
	    uint32_t rdev_minor, struct vibefs_ic **np);
int	vibefs_vfs_symlink(struct vibefs_vfs *v, const struct vibefs_cred *cr,
	    struct vibefs_ic *dir, const char *name, size_t namelen,
	    const char *target, size_t targetlen, struct vibefs_ic **np);
/*
 * The same with the permission bits of the link (only 0777 is kept). The BSDs
 * make a link with 0777 less the umask; Linux always with 0777.
 */
int	vibefs_vfs_symlink_mode(struct vibefs_vfs *v, const struct vibefs_cred *cr,
	    struct vibefs_ic *dir, const char *name, size_t namelen,
	    const char *target, size_t targetlen, uint16_t mode,
	    struct vibefs_ic **np);
/*
 * Reads the target of a link, up to bufsize bytes, no NUL; *lenp is how
 * many were copied. EINVAL if the node is not a link.
 */
int	vibefs_vfs_readlink(struct vibefs_vfs *v, struct vibefs_ic *node,
	    void *buf, size_t bufsize, size_t *lenp);
/*
 * Another name for target (EPERM for a directory and for a file that is
 * immutable or append-only).
 */
int	vibefs_vfs_link(struct vibefs_vfs *v, const struct vibefs_cred *cr,
	    struct vibefs_ic *dir, const char *name, size_t namelen,
	    struct vibefs_ic *target);
/*
 * Removing needs write and search on the directory; EPERM if the
 * directory or the file is immutable or append-only, or if the directory
 * is sticky and the caller owns neither the directory nor the file.
 */
int	vibefs_vfs_unlink(struct vibefs_vfs *v, const struct vibefs_cred *cr,
	    struct vibefs_ic *dir, const char *name, size_t namelen);
int	vibefs_vfs_rmdir(struct vibefs_vfs *v, const struct vibefs_cred *cr,
	    struct vibefs_ic *dir, const char *name, size_t namelen);
/*
 * Write and search on both directories, the sticky rule on both (for
 * the file moved and for the one replaced), EPERM for an immutable or
 * append-only file or directory, and, for a directory moved to another
 * parent, write permission on the directory itself (its ".." changes).
 */
int	vibefs_vfs_rename(struct vibefs_vfs *v, const struct vibefs_cred *cr,
	    struct vibefs_ic *odir, const char *oname, size_t onamelen,
	    struct vibefs_ic *ndir, const char *nname, size_t nnamelen);
/*
 * rename with flags (renameat2). VIBEFS_RENAME_NOREPLACE: EEXIST if the
 * new name is there (vibefs_dir_rename_gf: decided under the lock of names, so it cannot
 * be overtaken; the same file under both names is EEXIST too, as in
 * Linux), before the permission checks on the files.
 * Any other bit, VIBEFS_RENAME_EXCHANGE included, is EINVAL: the
 * directory layer cannot swap two names in one step. Flags 0 is
 * vibefs_vfs_rename.
 */
#define VIBEFS_RENAME_NOREPLACE	0x1
#define VIBEFS_RENAME_EXCHANGE	0x2	/* not supported */
int	vibefs_vfs_rename2(struct vibefs_vfs *v, const struct vibefs_cred *cr,
	    struct vibefs_ic *odir, const char *oname, size_t onamelen,
	    struct vibefs_ic *ndir, const char *nname, size_t nnamelen,
	    unsigned flags);
/* Needs read permission on the directory. */
int	vibefs_vfs_readdir(struct vibefs_vfs *v, const struct vibefs_cred *cr,
	    struct vibefs_ic *dir, uint64_t cookie, vibefs_dir_fn fn,
	    void *arg, int *eof);

/* Open files. */
#define VIBEFS_OPEN_READ	0x1
#define VIBEFS_OPEN_WRITE	0x2
#define VIBEFS_OPEN_APPEND	0x4	/* needs WRITE */
/*
 * The OS layer has just created this file and opens it for the caller
 * that created it (open(O_CREAT) of a file with mode 0444 must give a
 * writable descriptor): the permission bits are not checked. The
 * read-only state still is. Never to be set for a file that was found.
 */
#define VIBEFS_OPEN_CREATED	0x8
/* The I/O flag of a write that is an append whatever the open said. */
#define VIBEFS_IO_APPEND	0x1

/*
 * Opens a regular file or a directory (EISDIR for writing a directory;
 * ELOOP for a link, ENXIO for the other types, which the OS layer opens
 * itself). Needs read and/or write permission; for write also a
 * writable mount (EROFS), a file that is not immutable (EPERM), and
 * VIBEFS_OPEN_APPEND if the file is append-only (EPERM).
 */
int	vibefs_vfs_open(struct vibefs_vfs *v, const struct vibefs_cred *cr,
	    struct vibefs_ic *node, unsigned oflags, struct vibefs_vfile **fp);
/*
 * Memory for an open file taken ahead, so that opening the file that was
 * just made cannot fail for lack of memory once the file exists. Reserve
 * gives NULL when there is none; vibefs_vfs_open_reserved is
 * vibefs_vfs_open with that memory, which it takes over in every case
 * (used, or freed when the open fails); release gives it back unused.
 */
struct vibefs_vfile *vibefs_vfs_vfile_reserve(void);
void	vibefs_vfs_vfile_release(struct vibefs_vfile *spare);
int	vibefs_vfs_open_reserved(struct vibefs_vfs *v,
	    const struct vibefs_cred *cr, struct vibefs_ic *node,
	    unsigned oflags, struct vibefs_vfile *spare,
	    struct vibefs_vfile **fp);
/* Closes; the file is deleted now if it was deleted and this was the last use. */
int	vibefs_vfs_close(struct vibefs_vfs *v, struct vibefs_vfile *f);
struct vibefs_ic *vibefs_vfs_file_node(struct vibefs_vfile *f);

/*
 * Reads and writes may be short: if some bytes were done before an
 * error, 0 is returned and *done tells. A negative offset is EINVAL;
 * writing past 2^63 - 1 is EFBIG; reading past the end gives 0 bytes.
 * EBADF if the file was not opened for it. A read updates the access
 * time as the mount says (relatime unless an option changes it). A write
 * sets mtime and ctime, and clears setuid and setgid unless the caller
 * is the superuser. An append (VIBEFS_OPEN_APPEND or VIBEFS_IO_APPEND)
 * ignores the offset and writes at the end of the file; appends never
 * overlap. A write at an offset to an append-only file is EPERM.
 */
int	vibefs_vfs_read(struct vibefs_vfs *v, struct vibefs_vfile *f,
	    int64_t off, void *buf, size_t len, size_t *done);
/*
 * The access time of a read that the caller served from a cache and did
 * not pass to vibefs_vfs_read: updated as that read would have done.
 */
int	vibefs_vfs_read_touch(struct vibefs_vfs *v, struct vibefs_vfile *f);
/* Writing through a cache: see vibefs_ic_map in vibefs_inode.h. */
int	vibefs_vfs_map(struct vibefs_vfs *v, const struct vibefs_cred *cr,
	    struct vibefs_ic *ic, uint64_t off, size_t len, size_t *mapped,
	    int *inlined);
int	vibefs_vfs_conclude(struct vibefs_vfs *v, struct vibefs_ic *ic,
	    uint64_t off, uint64_t len, int ioerror);
int	vibefs_vfs_unmap(struct vibefs_vfs *v, struct vibefs_ic *ic,
	    uint64_t off, uint64_t len, uint64_t oldsize);
/* Bytes of a data block, the unit of allocation and conversion. */
uint32_t vibefs_vfs_data_unit(struct vibefs_vfs *v);
/* vibefs_ic_remap and vibefs_ic_forget (vibefs_inode.h). */
int	vibefs_vfs_remap(struct vibefs_vfs *v, struct vibefs_ic *ic,
	    uint64_t off, size_t len, int stored, size_t *mapped,
	    int *inlined);
void	vibefs_vfs_forget(struct vibefs_vfs *v, struct vibefs_ic *ic);
/*
 * Data of [off, off + len), aligned to the data block, will never be on the
 * disk, because of why: what is pending is dropped and the loss remembered.
 * Any reason but a full disk fails the file system.
 */
int	vibefs_vfs_lose(struct vibefs_vfs *v, struct vibefs_ic *ic,
	    uint64_t off, uint64_t len, int why);
/* Blocks promised to pending data: writing it gives most of them back. */
uint64_t vibefs_vfs_reserved(struct vibefs_vfs *v);
/* Nonzero once data was lost: fsync, sync and close say so too. */
int	vibefs_vfs_data_error(struct vibefs_vfs *v);
/*
 * Concurrent I/O (R27): vibefs_ic_write_shared, with the checks of a write
 * (EAGAIN: write it with vibefs_vfs_write), and the flag of a file or
 * directory, which new files of a directory inherit.
 */
int	vibefs_vfs_write_shared(struct vibefs_vfs *v,
	    const struct vibefs_cred *cr, struct vibefs_ic *ic, uint64_t off,
	    const void *buf, size_t len);
int	vibefs_vfs_set_cio(struct vibefs_vfs *v,
	    const struct vibefs_cred *cr, struct vibefs_ic *ic, int on);
int	vibefs_vfs_write(struct vibefs_vfs *v, const struct vibefs_cred *cr,
	    struct vibefs_vfile *f, int64_t off, const void *buf, size_t len,
	    unsigned ioflags, size_t *done);
/*
 * As the core: VIBEFS_FALLOC_KEEP_SIZE and _PUNCH_HOLE; the file must be
 * open for write. A punch by other than the superuser drops setuid and
 * setgid, as a write does.
 */
int	vibefs_vfs_fallocate(struct vibefs_vfs *v,
	    const struct vibefs_cred *cr, struct vibefs_vfile *f,
	    int64_t off, int64_t len, int flags);
/*
 * SEEK_DATA and SEEK_HOLE (lseek): vibefs_ic_seek, with off >= 0 and
 * the file as the open file has it. *resp is the offset found. ENXIO if
 * there is none (off at or past the end of the file, or no data after
 * off), which says nothing about the disks and never makes the file
 * system read-only. EINVAL for a negative offset or another whence.
 */
int	vibefs_vfs_seek(struct vibefs_vfs *v, struct vibefs_vfile *f,
	    int64_t off, int whence, int64_t *resp);
/*
 * Everything the mount has in memory goes to the disks (phase 1 has no
 * journal and no per-file sync): the same as vibefs_vfs_sync.
 */
int	vibefs_vfs_fsync(struct vibefs_vfs *v, struct vibefs_vfile *f);
int	vibefs_vfs_sync(struct vibefs_vfs *v);
/*
 * TRIM of all the free space; *bytesp is how much. EOPNOTSUPP when a disk
 * has no TRIM, EROFS on a read-only mount.
 */
int	vibefs_vfs_trim(struct vibefs_vfs *v, uint64_t *bytesp);

/*
 * Space, as statvfs. Counts are in units of vs_frsize (4 KiB). The free
 * blocks include the ones freed and waiting for a sync, which the
 * allocator gives out again (with a sync of its own) when it needs them.
 * There is no fixed number of inodes (they are made on demand): vs_ffree
 * is the free inodes of the groups that exist plus the groups that the
 * free blocks could still hold, and vs_files is the same (nothing is
 * counted as used).
 */
#define VIBEFS_VS_RDONLY	0x1

struct vibefs_vstat {
	uint32_t	vs_bsize;
	uint32_t	vs_frsize;
	uint64_t	vs_blocks, vs_bfree, vs_bavail;
	uint64_t	vs_files, vs_ffree, vs_favail;
	uint32_t	vs_namemax;
	uint32_t	vs_flag;
	uint64_t	vs_fsid;
};

void	vibefs_vfs_statvfs(struct vibefs_vfs *v, struct vibefs_vstat *s);

/*
 * Space by disk, for vibefsctl usage, in blocks of 4 KiB. The totals are
 * what statvfs says: u_total is vs_blocks, u_free is vs_bfree and u_avail
 * is vs_bavail, so a full disk shows 0 available, and the reserve that
 * only a removal or a repair may use is never counted as available. Each
 * disk has its regions that are in use, their size, the free blocks (as
 * statvfs counts them) and the available ones: the reserve is taken from
 * the disks in proportion to what each has free, so that the disks add up
 * to u_avail. Used is total less free (what df calls used).
 */
#define VIBEFS_VUSAGE_DISKS	64

struct vibefs_vusage_disk {
	char		ud_name[64];	/* as the disk was opened */
	uint32_t	ud_regions;
	uint64_t	ud_total, ud_free, ud_avail;
};

struct vibefs_vusage {
	uint32_t	u_ndisks;	/* entries of u_disk in use */
	uint64_t	u_total, u_free, u_avail;
	struct vibefs_vusage_disk u_disk[VIBEFS_VUSAGE_DISKS];
};

/* Fills u_avail and ud_avail (see above) from the rest, and the reserve. */
void	vibefs_usage_split(struct vibefs_vusage *u, uint64_t reserve);

struct vibefs_mount;
/* 0, EFBIG (more disks than VIBEFS_VUSAGE_DISKS), or ENOMEM. */
int	vibefs_mount_usage(struct vibefs_mount *m, struct vibefs_vusage *u);

/*
 * Subvolumes, made and removed through any mount of the file system
 * (vibefs_subvol.h): the first one turns on the SUBVOL feature in the
 * labels. delete: EBUSY for the subvolume that this mount shows; it
 * returns when the removal is complete. find is by name; list gives every
 * subvolume (struct vibefs_subvol_info).
 */
struct vibefs_subvol_info;
int	vibefs_vfs_subvol_create(struct vibefs_vfs *v, const char *name,
	    uint32_t *idp);
int	vibefs_vfs_subvol_delete(struct vibefs_vfs *v, uint32_t id);
int	vibefs_vfs_subvol_find(struct vibefs_vfs *v, const char *name,
	    uint32_t *idp);
int	vibefs_vfs_subvol_list(struct vibefs_vfs *v,
	    int (*fn)(void *arg, const struct vibefs_subvol_info *si), void *arg);

#endif /* !VIBEFS_VFS_H */
