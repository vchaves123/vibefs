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
 * fsck_vibefs [-n] [-S sector] disk ...
 *
 * Verifies a file system that is not mounted and repairs it (see
 * core/vibefs_fsck.h): the journal, the bitmaps and counters of the
 * regions, the second copy of the critical metadata, link counts and what
 * is named by nothing (it goes to /lost+found). -n only looks.
 *
 * Exit status: 0 nothing wrong; 3 something was wrong and was repaired;
 * 1 problems are left (or, with -n, were found); 2 usage error or the
 * file system could not be opened or written.
 */

#ifdef __NetBSD__
#include <sys/types.h>
#include <sys/statvfs.h>
#endif
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vibefs_fsck.h"
#include "vibefs_user.h"

#define PROG	"fsck_vibefs"

static void
usage(void)
{
	fprintf(stderr, "usage: " PROG " [-Jn] [-S sector] disk ...\n"
	    "  -J          rebuild a damaged journal although the file system\n"
	    "              was not unmounted cleanly: may lose a transaction\n"
	    "  -n          only check; change nothing\n"
	    "  -S sector   logical sector of the disks, 512 or 4096 "
	    "(default 512)\n"
	    "The file system must not be mounted. All the disks of it are "
	    "needed.\n");
	exit(2);
}

/* Is the device the source of a mount? (NetBSD; ld2d and rld2d are one.) */
static int
disk_mounted(const char *path)
{
#ifdef __NetBSD__
	struct statvfs *fs;
	const char *base, *from, *f;
	int i, n;

	base = strrchr(path, '/');
	base = base != NULL ? base + 1 : path;
	if (*base == 'r' && base[1] != '\0')
		base++;
	n = getmntinfo(&fs, MNT_NOWAIT);
	for (i = 0; i < n; i++) {
		from = fs[i].f_mntfromname;
		f = strrchr(from, '/');
		f = f != NULL ? f + 1 : from;
		if (strcmp(f, base) == 0)
			return 1;
	}
#else
	(void)path;
#endif
	return 0;
}

static void
report(void *arg, const char *problem)
{
	(void)arg;
	printf("problem: %s\n", problem);
}

int
main(int argc, char **argv)
{
	struct vibefs_dev **devs;
	struct vibefs_fsck_args fa;
	struct vibefs_fsck_result fr;
	uint32_t sector = 512;
	char msg[256];
	int i, n, error, nowrite = 0, rebuild = 0, rc;
	char *end;
	long v;

	for (i = 1; i < argc && argv[i][0] == '-'; i++) {
		if (strcmp(argv[i], "--") == 0) {
			i++;
			break;
		}
		if (strcmp(argv[i], "-J") == 0)
			rebuild = 1;
		else if (strcmp(argv[i], "-n") == 0)
			nowrite = 1;
		else if (strcmp(argv[i], "-S") == 0 && i + 1 < argc) {
			v = strtol(argv[++i], &end, 10);
			if (*end != '\0' || (v != 512 && v != 4096)) {
				fprintf(stderr, PROG ": -S: 512 or 4096\n");
				return 2;
			}
			sector = (uint32_t)v;
		} else
			usage();
	}
	n = argc - i;
	if (n < 1)
		usage();
	devs = calloc((size_t)n, sizeof(*devs));
	if (devs == NULL) {
		fprintf(stderr, PROG ": out of memory\n");
		return 2;
	}
	for (int d = 0; d < n; d++) {
		if (!nowrite && disk_mounted(argv[i + d])) {
			fprintf(stderr, PROG ": %s: is mounted\n", argv[i + d]);
			return 2;
		}
		error = vibefs_user_dev_open(argv[i + d], nowrite ?
		    VIBEFS_USER_RDONLY : 0, sector, &devs[d]);
		if (error != 0) {
			fprintf(stderr, PROG ": %s: %s\n", argv[i + d],
			    strerror(error));
			return 2;
		}
	}
	memset(&fa, 0, sizeof(fa));
	fa.fa_nowrite = nowrite;
	fa.fa_rebuild = rebuild;
	fa.fa_report = report;
	error = vibefs_fsck(devs, (unsigned)n, &fa, &fr, msg, sizeof(msg));
	if (fr.fr_dirty_labels)
		printf("the file system was not unmounted cleanly\n");
	if (fr.fr_logtab_fixed)
		printf("journal: log table rewritten\n");
	if (fr.fr_journal_rebuilt)
		printf("journal: damaged; an empty one was made in its place\n");
	if (fr.fr_journal_pending) {
		if (nowrite)
			printf("journal: a committed transaction is not in "
			    "place\n");
		else
			printf("journal: %u blocks put in place\n",
			    fr.fr_journal_blocks);
	}
	if (fr.fr_regions_fixed != 0)
		printf("regions: bitmap or counters rewritten in %u\n",
		    fr.fr_regions_fixed);
	if (fr.fr_structural != 0)
		printf("not repaired: %u problems that need a look first (the link\n"
		    "counts and lost+found wait for them)\n", fr.fr_structural);
	if (fr.fr_nlinks_fixed != 0)
		printf("link counts corrected: %u\n", fr.fr_nlinks_fixed);
	if (fr.fr_lost_found != 0)
		printf("moved to lost+found: %u\n", fr.fr_lost_found);
	if (error != 0 && error != EBADMSG) {
		fprintf(stderr, PROG ": %s%s%s\n", msg, msg[0] ? " " : "",
		    strerror(error));
		rc = 2;
	} else if (fr.fr_left != 0) {
		printf("problems left: %u\n", fr.fr_left);
		rc = 1;
	} else if (fr.fr_problems != 0 || fr.fr_journal_pending ||
	    fr.fr_journal_rebuilt || fr.fr_logtab_fixed ||
	    fr.fr_dirty_labels) {
		printf(nowrite ? "problems: %u\n" : "repaired: %u problems\n",
		    fr.fr_problems);
		rc = nowrite ? 1 : 3;
	} else {
		printf("clean\n");
		rc = 0;
	}
	for (int d = 0; d < n; d++)
		vibefs_dev_close(devs[d]);
	free(devs);
	return rc;
}
