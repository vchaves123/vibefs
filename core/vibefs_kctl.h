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

#ifndef VIBEFS_KCTL_H
#define VIBEFS_KCTL_H

/*
 * vfs.vibefs.ctl: the control channel of a file system mounted by the
 * NetBSD kernel (the counterpart of the control socket of the daemons of
 * the other systems). One sysctl(3) call, the request written and the
 * answer read in the same struct: vibefsctl grow, remove and subvol use
 * it when the mount point is a native Vibe FS mount that has no socket.
 *
 * The caller needs the privilege to update the mount (the superuser);
 * the list of subvolumes is open to anyone who can see the mount.
 */

#include "vibefs_ctl.h"
#include "vibefs_subvol.h"

#define VIBEFS_KCTL_GROW	1	/* kc_path[0..kc_npaths-1]: disks to add */
#define VIBEFS_KCTL_REMOVE	2	/* kc_path[0]: the disk, or "#N" */
#define VIBEFS_KCTL_SVCREATE	3	/* kc_name */
#define VIBEFS_KCTL_SVDELETE	4	/* kc_name */
#define VIBEFS_KCTL_SVLIST	5
#define VIBEFS_KCTL_TRIM	6
#define VIBEFS_KCTL_FREEZE	7	/* kc_path[0]: text; kc_flags: seconds */
#define VIBEFS_KCTL_THAW	8
#define VIBEFS_KCTL_CACHE	9	/* kc_name: "", N or N%; answer in kc_msg */

#define VIBEFS_KCTL_PATHS	16
#define VIBEFS_KCTL_PATHLEN	512
#define VIBEFS_KCTL_SVMAX	128
#define VIBEFS_KCTL_MSG		256

struct vibefs_kctl_sv {
	uint32_t	ks_id;
	int32_t		ks_state;	/* VIBEFS_SUBVOL_ACTIVE or _DELETING */
	char		ks_name[VIBEFS_SUBVOL_NAME_MAX + 1];
};

struct vibefs_kctl {
	/* In. */
	uint32_t	kc_fsid[2];	/* f_fsidx of statvfs(2) */
	uint32_t	kc_verb;
	uint32_t	kc_flags;	/* VIBEFS_GROW_* or VIBEFS_REMOVE_* */
	uint32_t	kc_npaths;
	char		kc_name[VIBEFS_SUBVOL_NAME_MAX + 1];
	char		kc_path[VIBEFS_KCTL_PATHS][VIBEFS_KCTL_PATHLEN];
	/* Out. */
	int32_t		kc_error;	/* an errno; the struct itself comes back */
	char		kc_msg[VIBEFS_KCTL_MSG];
	uint32_t	kc_id;		/* SVCREATE, SVDELETE */
	uint32_t	kc_nsv;		/* SVLIST: entries of kc_sv */
	uint32_t	kc_more;	/* SVLIST: there are more than fit */
	uint64_t	kc_bytes;	/* TRIM: discarded */
	struct vibefs_grow_result	kc_grow;
	struct vibefs_remove_result	kc_remove;
	struct vibefs_kctl_sv		kc_sv[VIBEFS_KCTL_SVMAX];
};

#endif /* VIBEFS_KCTL_H */
