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
 * The FUSE driver for Linux: the low-level operations of libfuse 3
 * (fuse_lowlevel_ops) on top of the operations layer (vibefs_vfs.h).
 * mount_vibefs (tools/mount) makes the session and runs the loop; this
 * file is what answers the requests.
 *
 * What it takes from the layers below, and what it adds.
 *   - Permissions are the core's: the mount is made without
 *     default_permissions and every request carries the credentials of
 *     the caller (uid, gid, and the supplementary groups that libfuse
 *     reads from /proc/PID/task/TID/status, with the identity of the
 *     thread that made the call). The superuser of the layer is uid 0.
 *     If the groups cannot be read (the caller is gone, or /proc is not
 *     there) the request fails with EIO rather than run with fewer
 *     groups than the caller has: a group can take permission away only
 *     where the "other" bits are wider than the group bits, but a
 *     decision made on a guess is not one to make. Writes and reads do
 *     not need the groups and do not read them.
 *   - Names are looked up one at a time by the kernel, which does the
 *     walk and the cache of names; the daemon answers each lookup with
 *     the file and its attributes, and a miss as a negative entry
 *     (entry_timeout). The umask is already applied to the modes the
 *     kernel sends.
 *   - Nodes are held in a table (vibefs_fnode.h): lookup, create, mkdir,
 *     mknod, symlink, link and the entries of readdirplus count a lookup,
 *     forget gives it back, and a file unlinked while the kernel knows it
 *     lives until the last forget.
 *   - An operation that changes the file system (mknod, mkdir, symlink,
 *     link, create) gets the memory of its answer first (the node, and for
 *     create the handle and the open file) and never answers ENOMEM for
 *     a change that was made.
 *   - Open files and directories are vibefs_vfile handles, kept in a list
 *     so that the shutdown can close what the kernel did not release (a
 *     lazy unmount does not wait for the files in use).
 *   - Data goes through the page cache of the kernel (the cache of data
 *     is the operating system's, as the architecture says). The kernel
 *     write-back cache (FUSE_CAP_WRITEBACK_CACHE) is not used: with it
 *     the kernel sends the writes later, as another process, with the
 *     credentials of nobody in particular, takes over the size and the
 *     times of the file, and turns an open for writing only into one for
 *     reading and writing, which would fail on a file that cannot be
 *     read. The writes go to the file system when the caller makes
 *     them, which is what the POSIX rules of the layer (setuid cleared
 *     by the writer, EROFS, EFBIG, ENOSPC at the write, not at the
 *     close) need. O_DIRECT on open gives direct_io (the page cache is
 *     not used); the data blocks of the core go straight to the devices
 *     in any case.
 *   - O_APPEND is VIBEFS_OPEN_APPEND: the layer appends at the end,
 *     whatever offset the kernel sent. O_TRUNC is done by the kernel with
 *     a setattr of the size (atomic_o_trunc is not asked for), by the
 *     file handle of the open when there is one.
 *   - flush (every close) does nothing; fsync and fsyncdir write what
 *     the mount has in memory (there is no per-file sync).
 *   - rename takes RENAME_NOREPLACE; RENAME_EXCHANGE and the other flags
 *     are EINVAL. fallocate takes mode 0 and FALLOC_FL_KEEP_SIZE, the
 *     rest is EOPNOTSUPP. lseek is the kernel's, except SEEK_DATA and
 *     SEEK_HOLE, which are vibefs_vfs_seek. copy_file_range, the
 *     extended attributes, ACLs, locks done by the daemon and ioctl are
 *     not implemented (the kernel answers ENOSYS or falls back).
 *   - R30: when the layer fails (a disk gone: vibefs_vfs_fail) every
 *     operation that changes anything is EROFS from then on, whatever
 *     the kernel mount says; the daemon does not try again or remount.
 *
 * Locks: the table of nodes has its own leaf lock, and so has the list
 * of handles (hd_lock, also a leaf); the daemon holds neither while it
 * calls the operations layer, whose lock order is in vibefs_inode.h and
 * vibefs_dir.h. Requests run in any number of threads.
 */

#ifndef VIBEFS_FUSE_H
#define VIBEFS_FUSE_H

#define FUSE_USE_VERSION 35
#include <fuse3/fuse_lowlevel.h>

#include "vibefs_fnode.h"
#include "vibefs_os.h"
#include "vibefs_vfs.h"

struct vibefs_fuse_handle;

struct vibefs_fuse {
	struct vibefs_vfs *vx_vfs;
	struct vibefs_ftab *vx_ftab;
	double		vx_attr_timeout;	/* seconds */
	double		vx_entry_timeout;
	int		vx_export;		/* hook for NFS: see fnode.h */
	vibefs_mutex_t	vx_hd_lock;		/* a leaf; the list below */
	struct vibefs_fuse_handle *vx_handles;
	unsigned	vx_nhandles;
};

/* The first error is returned; vx must stay where it is until shutdown. */
int	vibefs_fuse_init(struct vibefs_fuse *vx, struct vibefs_vfs *v,
	    int export_mode, double attr_timeout, double entry_timeout);

/* The operations, for fuse_session_new (userdata is the vibefs_fuse). */
const struct fuse_lowlevel_ops *vibefs_fuse_ops(void);

/*
 * After the last request: closes the files and directories still open,
 * and drops the nodes the kernel did not forget. Nothing may be running.
 * Returns the first error of a close or a put; everything is dropped.
 */
int	vibefs_fuse_shutdown(struct vibefs_fuse *vx);

#endif /* !VIBEFS_FUSE_H */
