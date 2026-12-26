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
 * User-space only additions to the OS interface: opening devices and
 * image files, used by the tools, the tests and the FUSE driver.
 */

#ifndef VIBEFS_USER_H
#define VIBEFS_USER_H

#include <stdint.h>

#include "vibefs_os.h"

/* Messages above this level are not printed. Default: VIBEFS_LOG_INFO. */
extern int vibefs_user_log_level;
/*
 * If set, messages (those the level lets through) go to this function,
 * one formatted line without the newline, instead of stderr: a daemon
 * that has no terminal sends them to syslog. It may be called from any
 * thread.
 */
extern void (*vibefs_user_log_hook)(int level, const char *msg);
/*
 * For the tests of out-of-memory paths: when >= 0, the call of
 * vibefs_os_alloc after that many successful ones returns NULL once, and
 * the counter goes back to -1. Set it only while one thread is running;
 * with -1 (the default) vibefs_os_alloc only reads it.
 */
extern long vibefs_user_alloc_fail_after;
/*
 * For the tests of the cache: if set, vibefs_os_mem_short answers this
 * instead of looking at the machine.
 */
extern int (*vibefs_user_mem_short_hook)(void);
/*
 * The same for vibefs_thread_create: after that many successful calls one
 * returns EAGAIN, and the counter goes back to -1.
 */
extern long vibefs_user_thread_fail_after;

/* vibefs_user_dev_open flags */
#define VIBEFS_USER_RDONLY	0x1
/* With VIBEFS_USER_RDONLY: the device of a read-only mount, held. */
#define VIBEFS_USER_HOLD	0x2
/* Claim nothing: for test harnesses that share an image with what they test. */
#define VIBEFS_USER_NOCLAIM	0x4

/*
 * Open a disk, a partition or an image file.
 *
 * For a disk, size and logical sector come from the system (Linux:
 * BLKGETSIZE64 and BLKSSZGET; NetBSD: the disklabel for a partition
 * other than the raw one, else DIOCGMEDIASIZE, and DIOCGSECTORSIZE). For an image file the size is the file size, and the
 * sector is `sector`, or 512 if 0.
 *
 * A device opened for writing, or with VIBEFS_USER_HOLD, is claimed
 * (vibefs_user_hold): EBUSY if it is mounted or another program holds it.
 * Read-only opens without it claim nothing (but on NetBSD the block device
 * of a disk can be open once only).
 *
 * Returns 0 and the device in *devp, or an errno value.
 */
int	vibefs_user_dev_open(const char *path, int flags, uint32_t sector,
	    struct vibefs_dev **devp);

/*
 * Claims the disk or image open on fd (vibefs_user_hold.c), for writing
 * or, with rdonly, for a read-only mount. Returns 0, EBUSY if it is in
 * use, or another errno value. The claim lasts while fd stays open and,
 * if *guardp is not -1, while that descriptor does.
 */
int	vibefs_user_hold(int fd, int rdonly, int *guardp);

/*
 * NetBSD, for a block device that somebody else opens for writing (rump,
 * the kernel): EBUSY if it is a vnd(4) disk, or on one, and another unit has
 * the same image. vibefs_user_hold checks this by itself.
 */
int	vibefs_user_vnd_check(const char *path);

/* strerror, with a word that says more for EBUSY. */
const char *vibefs_user_open_error(int error);

/*
 * Gives up a device that left its file system: nothing is read or written
 * any more and the claim on it ends; vibefs_dev_close still frees it. A
 * device that is not from vibefs_user_dev_open is left alone.
 */
void	vibefs_user_dev_release(struct vibefs_dev *dev);

/*
 * Create a new sparse image file of the given size. Fails with EEXIST if
 * the file already exists: an image is never overwritten by accident.
 */
int	vibefs_user_image_create(const char *path, uint64_t size);

#endif /* !VIBEFS_USER_H */
