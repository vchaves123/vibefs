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
 * The control channel of a mounted file system run by a user-space daemon
 * (mount_vibefs): a Unix domain socket per mount, through which vibefsctl
 * asks the daemon to grow the file system without unmounting it.
 *
 * Where the socket is. One directory per user, made private (mode 0700,
 * owned by the user, checked every time): /run/vibefs for the superuser
 * (/var/run/vibefs without /run), $XDG_RUNTIME_DIR/vibefs, else
 * /tmp/vibefs-UID. The file is the FNV-1a hash of the real path of the
 * mount point, in hex, plus ".sock". Whoever runs vibefsctl for a mount
 * made by another user names the socket (mount_vibefs -o ctl=PATH, and
 * vibefsctl -s PATH). The socket is mode 0600 and the daemon refuses a
 * peer that is neither its own user nor the superuser (SO_PEERCRED or
 * getpeereid), so the directory and the file are two locks on one door.
 *
 * The protocol. A connection carries one request and one reply, each a
 * frame: a 32-bit length (big endian, at most 64 KiB) and that many bytes,
 * which are NUL-terminated fields.
 *   request:  "INFO"
 *             "USAGE"                the space of each disk, as the
 *                                    kernel counts it for df
 *             "SVCREATE" name        make a subvolume (reply: OK id)
 *             "SVDELETE" name        remove it, all of it (reply: OK id)
 *             "SVLIST"               reply: OK n, then for each id name root
 *                                    state (1 active, 2 deleting)
 *             "FREEZE" seconds text, "THAW"
 *             "TRIM"                        TRIM of the free space (reply:
 *                                    OK bytes)
 *             "REMOVE" flags disk    flags is VIBEFS_REMOVE_DRYRUN or 0; disk is
 *                                    a path of a device of the file system, or
 *                                    #N for the disk of that number; the reply
 *                                    is regions_moved regions_copied
 *                                    regions_retired crit_moved bytes done
 *                                    wiped (vibefs_remove_result)
 *             "GROW" flags path...   flags is a decimal VIBEFS_GROW_DRYRUN
 *                                    and VIBEFS_GROW_FORCE mask (the other
 *                                    bits are refused); the paths are of
 *                                    new disks, absolute, and no path asks
 *                                    to look again at the disks that are
 *                                    already members (a LUN that grew)
 *   reply:    "OK" fields...         INFO: fs_uuid name ndisks nregions
 *                                    USAGE: total free avail ndisks, then
 *                                    per disk name regions total free avail
 *                                    (blocks of 4 KiB);
 *                                    rdonly; GROW: disks_added disks_grown
 *                                    regions_added blocks_added capped
 *                                    strip_moved nregions ndisks
 *             "ERR" errno message
 * A request that does not arrive whole in 10 seconds is dropped. Requests
 * are served one at a time, and the grow is one at a time anyway
 * (mnt_grow_lock).
 *
 * The devices the daemon opens for the new disks stay open until
 * vibefs_ctlsrv_destroy, which comes after the unmount: the file system
 * uses them until then. A device that the grow did not take is closed at
 * once, and so is every device of a plan that only looks.
 *
 * Locks: none of its own. The server thread calls vibefs_mount_grow, which
 * takes mnt_grow_lock first (vibefs_ctl.h); the list of the devices it
 * opened is only touched by that thread, and by vibefs_ctlsrv_destroy after
 * the thread is joined.
 */

#ifndef VIBEFS_CTLSOCK_H
#define VIBEFS_CTLSOCK_H

#include <stddef.h>
#include <stdint.h>

#include "vibefs_ctl.h"
#include "vibefs_mount.h"
#include "vibefs_subvol.h"
#include "vibefs_vfs.h"

/* Disks one daemon takes in all (a test builds with a smaller number). */
#ifndef VIBEFS_CTL_MAXDEVS
#define VIBEFS_CTL_MAXDEVS	64
#endif

/*
 * The socket of the mount at mountpoint (resolved with realpath). With
 * create, the directory is made if it is not there; either way it must be
 * private and ours. Returns 0, or an errno (ENAMETOOLONG, EACCES: the
 * directory is not private).
 */
int	vibefs_ctlsock_path(const char *mountpoint, int create, char *out,
	    size_t outlen);

/* ---- the daemon side ---- */

struct vibefs_ctlsrv;

/*
 * Starts serving mount m on sockpath, or on the path vibefs_ctlsock_path
 * gives for mountpoint when sockpath is NULL. sector is the logical sector
 * of the image files it opens. A socket left by a daemon that is gone is
 * replaced; one that answers is EADDRINUSE.
 */
int	vibefs_ctlsrv_start(struct vibefs_ctlsrv **sp, struct vibefs_mount *m,
	    const char *mountpoint, const char *sockpath, uint32_t sector,
	    char *msg, size_t msglen);

/* Stops serving (a request in progress finishes) and removes the socket. */
void	vibefs_ctlsrv_stop(struct vibefs_ctlsrv *s);

/*
 * Lets the daemon answer SVCREATE, SVDELETE and SVLIST on this mount (the
 * vfs of it). Without it those verbs give ENOTSUP.
 */
void	vibefs_ctlsrv_set_vfs(struct vibefs_ctlsrv *s, struct vibefs_vfs *v);

/* After the file system was unmounted: closes the devices it opened. */
void	vibefs_ctlsrv_destroy(struct vibefs_ctlsrv *s);

/* ---- the client side ---- */

/*
 * Each returns 0, or an errno: the one the daemon reported, or the local
 * one (ENOENT, ECONNREFUSED: nobody serves that socket; ETIMEDOUT;
 * EPROTO: an answer that makes no sense). msg says why.
 */
int	vibefs_ctlsock_info(const char *sockpath, struct vibefs_ctl_info *ci,
	    char *msg, size_t msglen);
int	vibefs_ctlsock_usage(const char *sockpath, struct vibefs_vusage *u,
	    char *msg, size_t msglen);
int	vibefs_ctlsock_grow(const char *sockpath, const char *const *paths,
	    unsigned npaths, int flags, struct vibefs_grow_result *res,
	    char *msg, size_t msglen);
/* verb is "SVCREATE" or "SVDELETE"; *idp is the number of the subvolume */
struct vibefs_subvol_info;
int	vibefs_ctlsock_subvol(const char *sockpath, const char *verb,
	    const char *name, uint32_t *idp, char *msg, size_t msglen);
int	vibefs_ctlsock_subvol_list(const char *sockpath,
	    struct vibefs_subvol_info *out, unsigned cap, unsigned *np, char *msg,
	    size_t msglen);
/* disk: a path of one of its devices, or #N for the disk of that number */
/* Freeze for a snapshot (thaw: 0), or thaw; seconds 0: the default. */
int	vibefs_ctlsock_freeze(const char *sockpath, int thaw, const char *text,
	    unsigned seconds, char *msg, size_t msglen);
/* vibefs_ctlsock_path of a canonical mount point, without looking it up. */
int	vibefs_ctlsock_path_of(const char *mountpoint, char *out, size_t outlen);
int	vibefs_ctlsock_trim(const char *sockpath, uint64_t *bytesp, char *msg,
	    size_t msglen);
/* out: the answer of vibefs_mount_cache. */
int	vibefs_ctlsock_cache(const char *sockpath, const char *spec, char *out,
	    size_t outlen, char *msg, size_t msglen);
int	vibefs_ctlsock_remove(const char *sockpath, const char *disk, int flags,
	    struct vibefs_remove_result *res, char *msg, size_t msglen);

#endif /* !VIBEFS_CTLSOCK_H */
