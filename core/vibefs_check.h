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
 * Full read-only verification of a file system: GPT and labels of every
 * disk, superblock, regions and their bitmaps, inode groups, system
 * files, subvolume table, orphan list and directories; reserved fields
 * must be zero, and every block in use must be used by exactly one
 * structure. Repairs nothing.
 */

#ifndef VIBEFS_CHECK_H
#define VIBEFS_CHECK_H

#include "vibefs_fsread.h"

/* Problems reported one by one; after this many, only counted. */
#define VIBEFS_CHECK_REPORT_MAX	1000

typedef void (*vibefs_check_report_t)(void *arg, const char *problem);

/*
 * Checks the open file system. Each problem goes to report; the count
 * goes to *nproblems. Returns 0, or an errno if checking could not go
 * on (out of memory, I/O error).
 */
int	vibefs_check(struct vibefs_fs *fs, vibefs_check_report_t report,
	    void *arg, unsigned *nproblems);

/*
 * What fsck_vibefs can repair, found while checking: the namespace repairs
 * go to a callback (they need the file system mounted), the space repairs
 * (bitmaps and counters of the regions) are made by the check itself.
 */
#define VIBEFS_FIX_NLINK	1	/* file: nlink must be cf_value */
#define VIBEFS_FIX_DIRNLINK	2	/* directory: nlink must be cf_value */
#define VIBEFS_FIX_LOST		3	/* in use, named by nothing: reconnect */
#define VIBEFS_FIX_DIRPARENT	4	/* directory: parent must be cf_parent */

struct vibefs_check_fix {
	int		cf_kind;
	vibefs_ino_t	cf_ino;
	uint32_t	cf_value;
	uint16_t	cf_mode;
	uint32_t	cf_subvol;
	vibefs_ino_t	cf_parent;
};

struct vibefs_check_opts {
	/* In. */
	void	(*co_fix)(void *arg, const struct vibefs_check_fix *f);
	void	*co_arg;
	int	co_fixspace;	/* rewrite bitmaps and counters that are wrong */
	/* Out. */
	unsigned co_structural;	/* problems no repair here covers */
	unsigned co_regions_fixed;
};

int	vibefs_check_ex(struct vibefs_fs *fs, vibefs_check_report_t report,
	    void *arg, unsigned *nproblems, struct vibefs_check_opts *opts);

#endif /* !VIBEFS_CHECK_H */
