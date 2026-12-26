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
 * What tests/test_vibefsctl.sh needs besides the tools themselves, on
 * images:
 *
 *   ctl_helper serve [-r] -s SOCKET disk ...
 *       Mounts the disks (read-only with -r), serves the control socket
 *       there, prints "ready" and goes on until SIGTERM (a clean unmount)
 *       or SIGKILL (the labels stay dirty).
 *   ctl_helper label freeze|skew|pending|damage|nolog disk ...
 *       Changes the labels of the disks, to make the situations that the
 *       scan names: a snapshot copy, freeze marks that differ, a recreate
 *       under way, a label that is damaged; or, with nolog, a file system
 *       without a journal.
 */

#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "vibefs_ctl.h"
#include "vibefs_ctlsock.h"
#include "vibefs_fsread.h"
#include "vibefs_endian.h"
#include "vibefs_label.h"
#include "vibefs_meta.h"
#include "vibefs_mount.h"
#include "vibefs_user.h"
#include "vibefs_uuid.h"

#define MAXD	16

static const uint8_t host[16] = { 0xc1, 0xc2, 0xc3, 0xc4, 5, 6, 7, 8,
    9, 10, 11, 12, 13, 14, 15, 16 };

static int
cmd_serve(int argc, char **argv)
{
	struct vibefs_dev *devs[MAXD];
	struct vibefs_mount_args ma;
	struct vibefs_mount *m;
	struct vibefs_ctlsrv *srv;
	sigset_t set;
	char msg[512];
	const char *sock = NULL;
	int ch, error, sig, rdonly = 0;
	unsigned n, i;

	optind = 1;
	while ((ch = getopt(argc, argv, "rs:")) != -1) {
		switch (ch) {
		case 'r':
			rdonly = 1;
			break;
		case 's':
			sock = optarg;
			break;
		default:
			return 2;
		}
	}
	argc -= optind;
	argv += optind;
	if (sock == NULL || argc < 1 || argc > MAXD)
		return 2;
	n = (unsigned)argc;
	for (i = 0; i < n; i++) {
		error = vibefs_user_dev_open(argv[i], 0, 0, &devs[i]);
		if (error != 0) {
			fprintf(stderr, "%s: %s\n", argv[i], strerror(error));
			return 1;
		}
	}
	sigemptyset(&set);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGINT);
	(void)sigprocmask(SIG_BLOCK, &set, NULL);
	vibefs_mount_defaults(&ma);
	ma.ma_flags = rdonly ? VIBEFS_MNT_RDONLY : 0;
	ma.ma_host_id = host;
	ma.ma_host_name = "host-h";
	error = vibefs_mount(devs, n, &ma, &m, msg, sizeof(msg));
	if (error != 0) {
		fprintf(stderr, "mount: %s (%d)\n", msg, error);
		return 1;
	}
	error = vibefs_ctlsrv_start(&srv, m, ".", sock, 0, msg, sizeof(msg));
	if (error != 0) {
		fprintf(stderr, "control socket: %s (%d)\n", msg, error);
		(void)vibefs_unmount(m);
		return 1;
	}
	printf("ready\n");
	fflush(stdout);
	(void)sigwait(&set, &sig);
	vibefs_ctlsrv_stop(srv);
	error = vibefs_unmount(m);
	vibefs_ctlsrv_destroy(srv);
	for (i = 0; i < n; i++)
		vibefs_dev_close(devs[i]);
	return error != 0 ? 1 : 0;
}

static int
label_edit(const char *path, const char *what)
{
	struct vibefs_dev *dev;
	struct vibefs_fs_disk fd;
	struct vibefs_sb *sb = malloc(sizeof(*sb));
	struct vibefs_member *mem = malloc(VIBEFS_MEMBERS_MAX * sizeof(*mem));
	uint8_t blk[VIBEFS_META_SIZE];
	uint64_t pos;
	uint32_t nm;
	int l, chk, error;

	if (sb == NULL || mem == NULL)
		return 1;
	error = vibefs_user_dev_open(path, 0, 0, &dev);
	if (error != 0) {
		fprintf(stderr, "%s: %s\n", path, strerror(error));
		return 1;
	}
	error = vibefs_fs_probe_dev(dev, &fd, NULL, &nm);
	if (error != 0) {
		fprintf(stderr, "%s: no label (%d)\n", path, error);
		return 1;
	}
	for (l = 0; l < 2; l++) {
		pos = l == 0 ? VIBEFS_LABEL_PRIMARY :
		    vibefs_label_backup_pos(fd.fd_part_blocks);
		if (strcmp(what, "damage") == 0) {
			if (l != 0)
				continue;
			if (vibefs_dev_read(dev, fd.fd_part_off + pos *
			    VIBEFS_META_SIZE, blk, sizeof(blk)) != 0)
				return 1;
			blk[100] ^= 0x55;
			if (vibefs_dev_write(dev, fd.fd_part_off + pos *
			    VIBEFS_META_SIZE, blk, sizeof(blk)) != 0)
				return 1;
			continue;
		}
		if (vibefs_label_read(dev, fd.fd_part_off, pos, sb, mem, &nm,
		    &chk) != 0 || chk != VIBEFS_CHK_OK)
			return 1;
		if (strcmp(what, "freeze") == 0)
			vibefs_le64_set(&sb->sb_freeze_id, 77);
		else if (strcmp(what, "skew") == 0)
			vibefs_le64_set(&sb->sb_freeze_id,
			    vibefs_le32_get(&sb->sb_dev_index) == 1 ? 5 : 77);
		else if (strcmp(what, "pending") == 0)
			vibefs_uuid_generate(&sb->sb_pending_fs_uuid);
		else if (strcmp(what, "nolog") == 0)
			vibefs_le64_set(&sb->sb_incompat, vibefs_le64_get(
			    &sb->sb_incompat) & ~VIBEFS_INCOMPAT_LOG);
		else
			return 2;
		if (vibefs_label_write(dev, fd.fd_part_off, pos, sb, mem,
		    nm) != 0)
			return 1;
	}
	vibefs_dev_close(dev);
	free(mem);
	free(sb);
	return 0;
}

static int
cmd_label(int argc, char **argv)
{
	int i, r;

	if (argc < 3)
		return 2;
	for (i = 2; i < argc; i++) {
		r = label_edit(argv[i], argv[1]);
		if (r != 0)
			return r;
	}
	return 0;
}

int
main(int argc, char **argv)
{
	if (argc >= 2 && strcmp(argv[1], "serve") == 0)
		return cmd_serve(argc - 1, argv + 1);
	if (argc >= 2 && strcmp(argv[1], "label") == 0)
		return cmd_label(argc - 1, argv + 1);
	fprintf(stderr, "usage: ctl_helper serve [-r] -s socket disk ...\n"
	    "       ctl_helper label freeze|skew|pending|damage|nolog "
	    "disk ...\n");
	return 2;
}
