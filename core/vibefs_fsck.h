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
 * fsck_vibefs: verifies the file system and repairs what can be repaired
 * with the file system not mounted anywhere.
 *
 * In this order: the journal (a transaction committed and not in place is
 * applied; a journal that does not open or read is repaired: first the log
 * table, from the inode of the journal, then, if need be, an empty journal
 * in its place, which after an unclean stop takes fa_rebuild); the check,
 * which also rewrites the bitmaps and counters of the regions that are
 * wrong when nothing else is (blocks marked used for nothing are given
 * back, blocks used and marked free are marked); a
 * mount with force and an unmount (second copy of the critical metadata,
 * orphan list, free summary, labels clean) in which the namespace is
 * mended: link counts are made what the directories say, and what is in use
 * but named by nothing goes into /lost+found of its subvolume, named
 * "#inode". The check runs again at the end and what is left is said.
 *
 * With fa_nowrite nothing is written: it only checks and says what the
 * repair would do. A file system with a feature that this version cannot
 * write (vibefs_sb_writable) is only checked: the repair is refused.
 */

#ifndef VIBEFS_FSCK_H
#define VIBEFS_FSCK_H

#include "vibefs_check.h"

struct vibefs_dev;

struct vibefs_fsck_args {
	int		fa_nowrite;
	/* Rebuild a damaged journal although the labels say unclean. */
	int		fa_rebuild;
	vibefs_check_report_t fa_report;	/* problems, one by one */
	void		*fa_arg;
};

struct vibefs_fsck_result {
	unsigned	fr_problems;		/* before any repair */
	unsigned	fr_left;		/* after the repairs */
	int		fr_journal_pending;	/* a transaction was waiting */
	unsigned	fr_journal_blocks;	/* blocks it put in place */
	int		fr_journal_damaged;	/* it did not open or read */
	int		fr_logtab_fixed;	/* the log table rewritten */
	int		fr_journal_rebuilt;	/* an empty one in its place */
	unsigned	fr_regions_fixed;	/* bitmaps and counters rewritten */
	unsigned	fr_nlinks_fixed;
	unsigned	fr_lost_found;		/* inodes reconnected */
	int		fr_dirty_labels;	/* the labels said unclean */
	int		fr_mounted;		/* the mount cycle ran */
	unsigned	fr_structural;		/* problems no repair covers: the namespace
					   repairs were not applied (they count the
					   links by walking from the roots, and what
					   cannot be walked would be counted as gone) */
};

/*
 * 0 when the file system is, or was made, consistent (fr_left == 0);
 * otherwise the errno of what stopped it, or EBADMSG when problems are
 * left. msg says why when it fails.
 */
int	vibefs_fsck(struct vibefs_dev *const *devs, unsigned ndevs,
	    const struct vibefs_fsck_args *a, struct vibefs_fsck_result *res,
	    char *msg, size_t msglen);

#endif /* !VIBEFS_FSCK_H */
