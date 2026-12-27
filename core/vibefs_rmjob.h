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
#ifndef VIBEFS_RMJOB_H
#define VIBEFS_RMJOB_H

/*
 * The removal of a disk, as struct vibefs_mount keeps it: what was asked
 * for, how far it is, and the thread that does it in the background. The
 * functions are in vibefs_ctl.c (vibefs_ctl.h).
 */

#include <stddef.h>
#include <stdint.h>

#include "vibefs_os.h"

struct vibefs_mount;

#define VIBEFS_REMOVE_DRYRUN	0x1	/* plan only: write nothing */

struct vibefs_remove_args {
	uint32_t	ra_disk;	/* index of the disk, as the member list has it */
	int		ra_flags;
};

struct vibefs_remove_result {
	uint32_t	rr_regions_moved;	/* regions with data, that change place */
	uint32_t	rr_regions_copied;	/* of those, done */
	uint32_t	rr_regions_retired;	/* regions that ceased to exist */
	uint32_t	rr_crit_moved;		/* second copy of the critical metadata */
	uint64_t	rr_bytes;		/* copied */
	int		rr_done;		/* the disk is out of the file system */
	int		rr_wiped;		/* and its labels and GPT are gone */
};

/* rs_state */
#define VIBEFS_RM_NONE		0	/* none since the mount */
#define VIBEFS_RM_RUNNING	1
#define VIBEFS_RM_DONE		2
#define VIBEFS_RM_CANCELLED	3	/* the disk is still a member */
#define VIBEFS_RM_FAILED	4
/* rs_phase */
#define VIBEFS_RMP_PLAN		0	/* nothing moved yet */
#define VIBEFS_RMP_FILES	1	/* what moves file by file */
#define VIBEFS_RMP_REGIONS	2	/* whole regions */
#define VIBEFS_RMP_FINISH	3	/* the disk leaves: no cancel any more */

#define VIBEFS_RM_NAMELEN	64
#define VIBEFS_RM_MSG		256

/* What the status of a removal says; the last one stays until the unmount. */
struct vibefs_remove_status {
	uint32_t	rs_id;		/* one more at each start */
	uint32_t	rs_state, rs_phase, rs_disk;
	uint32_t	rs_cancelling;
	int32_t		rs_error;
	uint64_t	rs_total;	/* bytes to copy, an estimate */
	uint64_t	rs_copied;	/* bytes */
	uint64_t	rs_elapsed_ms;	/* since data began to move */
	char		rs_name[VIBEFS_RM_NAMELEN];	/* of the device */
	char		rs_msg[VIBEFS_RM_MSG];
	struct vibefs_remove_result rs_res;	/* when it is over */
};

struct vibefs_rmjob {
	vibefs_mutex_t	rm_lock;	/* a leaf */
	vibefs_cond_t	rm_cv;		/* rm_running went to 0 */
	vibefs_thread_t	rm_thread;
	/*
	 * A removal (or its plan) is under way: set under mnt_grow_lock and
	 * rm_lock, cleared under rm_lock. While it is set, grow, freeze,
	 * remount, TRIM and another removal answer EBUSY.
	 */
	int		rm_running;
	int		rm_joinable;	/* rm_thread is to be joined */
	int		rm_cancel;
	uint64_t	rm_t0;		/* when data began to move; 0: not yet */
	struct vibefs_remove_args rm_args;	/* of the thread */
	struct vibefs_remove_result rm_res;	/* the thread's own */
	char		rm_msg[VIBEFS_RM_MSG];	/* the thread's own */
	struct vibefs_remove_status rm_st;	/* what status copies */
};

/* Is a removal under way? */
int	vibefs_mount_removing(struct vibefs_mount *m);
/*
 * Cancels the removal under way, waits for it to end and joins its thread:
 * for whoever is about to end the mount. One that is finishing completes.
 */
void	vibefs_mount_remove_stop(struct vibefs_mount *m);

#endif /* !VIBEFS_RMJOB_H */
