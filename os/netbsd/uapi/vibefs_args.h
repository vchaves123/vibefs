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
 * The argument of mount(2) for Vibe FS on NetBSD: what mount_vibefs(8),
 * rump_vibefs(8) and the tests pass to the kernel (or to the rump kernel).
 * source tree; for now it is used from this directory.
 *
 * The devices are given by path, one for each disk of the file system,
 * in any order. mount_vibefs(8) finds the disks (the scan of R25) and
 * lists all of them here, so the kernel never scans.
 *
 * The pointers are addresses of the calling process: the kernel copies
 * them in (copyin, copyinstr), as the ufs_args of the FFS does.
 */

#ifndef _FS_VIBEFS_VIBEFS_ARGS_H_
#define _FS_VIBEFS_VIBEFS_ARGS_H_

#include <sys/types.h>

/* The name that mount(2) knows the file system by. */
#ifndef MOUNT_VIBEFS
#define MOUNT_VIBEFS	"vibefs"
#endif

#define VIBEFS_ARGS_VERSION	3

/* Most disks in one mount (what the kernel takes in one call). */
#define VIBEFS_ARGS_MAXDEVS	64

/* va_flags */
#define VIBEFS_ARG_DEGRADED	0x01	/* some disks may be missing;
					   read-only */
#define VIBEFS_ARG_FORCE	0x02	/* mount although the file system
					   is dirty or looks in use */
#define VIBEFS_ARG_SYSVGROUPS	0x04	/* new files take the group of the
					   caller, not of the directory (the
					   NetBSD way) */
#define VIBEFS_ARG_CIO		0x08	/* concurrent I/O on every file */
#define VIBEFS_ARG_MASK		0x0f

/* In va_cache_min and va_cache_max: the value is a percentage. */
#define VIBEFS_ARG_PCT		0x80000000u

struct vibefs_args {
	const char *const *va_devs;	/* va_ndevs paths, block devices
					   or image files */
	uint32_t	va_version;	/* VIBEFS_ARGS_VERSION */
	uint32_t	va_flags;	/* VIBEFS_ARG_* */
	uint32_t	va_ndevs;	/* 1 to VIBEFS_ARGS_MAXDEVS */
	uint32_t	va_subvol;	/* subvolume to mount; 0: the first */
	uint32_t	va_cache_mib;	/* metadata cache of fixed size, MiB;
					   0: between the two below */
	uint32_t	va_cache_min;	/* MiB, or percent of the RAM with
					   VIBEFS_ARG_PCT; 0: default */
	uint32_t	va_cache_max;	/* the same */
	uint32_t	va_sector;	/* logical sector of image files; 0: 512
				   (disks say their own) */
	char		va_subvol_name[72];	/* the subvolume by name (up to 64
				   bytes); empty: va_subvol decides */
};

#endif /* !_FS_VIBEFS_VIBEFS_ARGS_H_ */
