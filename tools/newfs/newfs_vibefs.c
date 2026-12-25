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
 * newfs_vibefs: create a Vibe FS file system on one or more disks or image files.
 *
 * Each argument is a whole disk (a block or character device, or an image
 * file standing for one): it gets a GPT with a single Vibe FS partition.
 * A partition or an LVM volume is used as it is, without a GPT.
 * Partitions are not formatted on their own. A disk that is mounted, or
 * holds a partition table or a file system, is refused without -f.
 */

#include <sys/stat.h>
#ifdef __NetBSD__
#include <sys/statvfs.h>
#endif

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "vibefs_mkfs.h"
#include "vibefs_user.h"
#include "vibefs_uuid.h"

#define PROG	"newfs_vibefs"

static void
usage(void)
{
	fprintf(stderr,
	    "usage: " PROG " -n name [-b data_block] [-r region] [-S sector]\n"
	    "                    [-c size] [-j journal] [-u uid:gid] [-M] [-f]\n"
	    "                    image_or_disk ...\n"
	    "  -n name        file system name, 1 to %d characters from\n"
	    "                 A-Z a-z 0-9 . _ -\n"
	    "  -b data_block  data block size, 4k to 16m (default 4k)\n"
	    "  -r region      region size, 256m to 64g (default 1g)\n"
	    "  -S sector      logical sector of the images, 512 or 4096\n"
	    "                 (default 512; a disk gives its own)\n"
	    "  -c size        create the images with this size (images only)\n"
	    "  -j journal     size of the journal, 256k to 1g, or 0 for none\n"
	    "                 (default 0.1%% of the file system, 32m to 1g)\n"
	    "  -u uid:gid     owner of the root directory (default: caller)\n"
	    "  -M             no multihost protection (heartbeat)\n"
	    "  -f             overwrite disks and images that hold a partition\n"
	    "                 table or a file system\n"
	    "Sizes take the suffixes k, m, g and t (powers of 1024).\n",
	    VIBEFS_FS_NAME_MAX);
	exit(1);
}

/* Parses a size with an optional k/m/g/t suffix. */
static int
parse_size(const char *s, uint64_t *out)
{
	unsigned long long v;
	unsigned shift = 0;
	char *end;

	if (*s < '0' || *s > '9')
		return EINVAL;
	errno = 0;
	v = strtoull(s, &end, 10);
	if (errno != 0)
		return EINVAL;
	switch (*end) {
	case '\0':
		break;
	case 'k': case 'K':
		shift = 10;
		break;
	case 'm': case 'M':
		shift = 20;
		break;
	case 'g': case 'G':
		shift = 30;
		break;
	case 't': case 'T':
		shift = 40;
		break;
	default:
		return EINVAL;
	}
	if (*end != '\0' && end[1] != '\0')
		return EINVAL;
	if (v == 0 || v > (UINT64_MAX >> shift))
		return EINVAL;
	*out = (uint64_t)v << shift;
	return 0;
}

/* log2 of a size that must be a power of two. */
static int
parse_shift(const char *s, unsigned *shift)
{
	uint64_t v;
	unsigned n = 0;

	if (parse_size(s, &v) != 0 || (v & (v - 1)) != 0)
		return EINVAL;
	while (v > 1) {
		v >>= 1;
		n++;
	}
	*shift = n;
	return 0;
}

static int
parse_id(const char *s, char **end, uint32_t *out)
{
	unsigned long v;

	if (*s < '0' || *s > '9')
		return EINVAL;
	errno = 0;
	v = strtoul(s, end, 10);
	if (errno != 0 || v > UINT32_MAX)
		return EINVAL;
	*out = (uint32_t)v;
	return 0;
}

static void
size_text(uint64_t bytes, char *buf, size_t len)
{
	static const char units[] = "KMGTPE";
	unsigned i = 0;
	double v = (double)bytes / 1024;

	while (v >= 1024 && i < sizeof(units) - 2) {
		v /= 1024;
		i++;
	}
	snprintf(buf, len, "%.1f %ciB", v, units[i]);
}

/* NetBSD: /dev/ld2d and /dev/rld2d are the block and raw names of one disk. */
static int
same_disk_name(const char *a, const char *b)
{
#ifdef __NetBSD__
	const char *x = strrchr(a, '/'), *y = strrchr(b, '/');

	x = x != NULL ? x + 1 : a;
	y = y != NULL ? y + 1 : b;
	if (*x == 'r' && x[1] != '\0')
		x++;
	if (*y == 'r' && y[1] != '\0')
		y++;
	return strcmp(x, y) == 0;
#else
	(void)a;
	(void)b;
	return 0;
#endif
}

/*
 * True if the disk is mounted. Linux refuses it at open (O_EXCL); on
 * NetBSD look through the mount table for the block or raw name.
 */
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
		base++;		/* rld2d and ld2d are the same disk */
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

int
main(int argc, char **argv)
{
	struct vibefs_mkfs_params p;
	struct vibefs_mkfs_result res;
	struct vibefs_dev **devs;
	struct stat *st;
	uint64_t create = 0, jsize;
	uint32_t sector = 0;
	char msg[256], ubuf[VIBEFS_UUID_TEXT_LEN + 1], s1[32], s2[32], *end;
	unsigned shift;
	int ch, force = 0, found, error, i, j, n, created = 0;
	const char *what;

	vibefs_mkfs_defaults(&p);
	p.mp_uid = (uint32_t)getuid();
	p.mp_gid = (uint32_t)getgid();
	p.mp_journal_blocks = VIBEFS_MKFS_JOURNAL_DEFAULT;
	while ((ch = getopt(argc, argv, "b:c:fj:Mn:r:S:u:")) != -1) {
		switch (ch) {
		case 'b':
			if (parse_shift(optarg, &p.mp_data_shift) != 0) {
				fprintf(stderr, PROG ": -b: not a power of two: "
				    "%s\n", optarg);
				return 1;
			}
			break;
		case 'c':
			if (parse_size(optarg, &create) != 0) {
				fprintf(stderr, PROG ": -c: bad size: %s\n",
				    optarg);
				return 1;
			}
			break;
		case 'f':
			force = 1;
			break;
		case 'j':
			if (strcmp(optarg, "0") == 0) {
				p.mp_journal_blocks = 0;
			} else if (parse_size(optarg, &jsize) != 0 ||
			    jsize % VIBEFS_META_SIZE != 0) {
				fprintf(stderr, PROG ": -j: a size, or 0\n");
				return 1;
			} else
				p.mp_journal_blocks = jsize / VIBEFS_META_SIZE;
			break;
		case 'M':
			p.mp_multihost = 0;
			break;
		case 'n':
			p.mp_name = optarg;
			break;
		case 'r':
			if (parse_shift(optarg, &p.mp_region_shift) != 0) {
				fprintf(stderr, PROG ": -r: not a power of two: "
				    "%s\n", optarg);
				return 1;
			}
			break;
		case 'S':
			if (parse_shift(optarg, &shift) != 0 ||
			    (shift != 9 && shift != 12)) {
				fprintf(stderr, PROG ": -S: 512 or 4096\n");
				return 1;
			}
			sector = 1u << shift;
			break;
		case 'u':
			if (parse_id(optarg, &end, &p.mp_uid) != 0 ||
			    *end != ':' ||
			    parse_id(end + 1, &end, &p.mp_gid) != 0 ||
			    *end != '\0') {
				fprintf(stderr, PROG ": -u: expected uid:gid\n");
				return 1;
			}
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;
	if (argc < 1 || p.mp_name == NULL)
		usage();
	if (vibefs_mkfs_check_name(p.mp_name) != 0) {
		fprintf(stderr, PROG ": invalid name \"%s\": 1 to %d characters "
		    "from A-Z a-z 0-9 . _ -\n", p.mp_name, VIBEFS_FS_NAME_MAX);
		return 1;
	}

	devs = calloc((size_t)argc, sizeof(*devs));
	st = calloc((size_t)argc, sizeof(*st));
	if (devs == NULL || st == NULL) {
		fprintf(stderr, PROG ": out of memory\n");
		return 1;
	}
	error = 1;
	n = 0;

	/* Create the images if asked to; never overwrite a file with -c. */
	if (create != 0) {
		for (created = 0; created < argc; created++) {
			if (stat(argv[created], &st[0]) == 0 &&
			    !S_ISREG(st[0].st_mode)) {
				fprintf(stderr, PROG ": %s: -c is for image files, "
				    "not disks\n", argv[created]);
				error = 1;
				goto out;
			}
			error = vibefs_user_image_create(argv[created], create);
			if (error != 0) {
				fprintf(stderr, PROG ": %s: cannot create: %s\n",
				    argv[created], strerror(error));
				error = 1;
				goto out;
			}
		}
		error = 1;
	}

	for (i = 0; i < argc; i++) {
		if (stat(argv[i], &st[i]) != 0) {
			fprintf(stderr, PROG ": %s: %s\n", argv[i],
			    strerror(errno));
			goto out;
		}
		if (!S_ISREG(st[i].st_mode) && !S_ISBLK(st[i].st_mode) &&
		    !S_ISCHR(st[i].st_mode)) {
			fprintf(stderr, PROG ": %s: not an image file or a "
			    "disk\n", argv[i]);
			goto out;
		}
		if (!S_ISREG(st[i].st_mode) && disk_mounted(argv[i])) {
			fprintf(stderr, PROG ": %s: is mounted\n", argv[i]);
			goto out;
		}
		for (j = 0; j < i; j++) {
			if (S_ISREG(st[i].st_mode) ?
			    (S_ISREG(st[j].st_mode) &&
			    st[j].st_dev == st[i].st_dev &&
			    st[j].st_ino == st[i].st_ino) :
			    (!S_ISREG(st[j].st_mode) &&
			    (st[j].st_rdev == st[i].st_rdev ||
			    same_disk_name(argv[j], argv[i])))) {
				fprintf(stderr, PROG ": %s: given twice\n",
				    argv[i]);
				goto out;
			}
		}
		error = vibefs_user_dev_open(argv[i], 0, sector, &devs[i]);
		if (error != 0) {
			fprintf(stderr, PROG ": %s: %s\n", argv[i],
			    strerror(error));
			error = 1;
			goto out;
		}
		n++;
		error = 1;

		if (force)
			continue;
		if (vibefs_mkfs_probe(devs[i], &found) != 0) {
			fprintf(stderr, PROG ": %s: read error\n", argv[i]);
			goto out;
		}
		if (found != 0) {
			what = (found & VIBEFS_PROBE_LABEL) ?
			    "a Vibe FS file system" :
			    (found & VIBEFS_PROBE_GPT) ? "a GPT partition table" :
			    (found & VIBEFS_PROBE_OTHER) ?
			    "another file system, swap or LVM" :
			    "an MBR boot sector";
			fprintf(stderr, PROG ": %s: holds %s; use -f to "
			    "overwrite it\n", argv[i], what);
			goto out;
		}
	}

	if (vibefs_mkfs(&p, devs, (unsigned)n, &res, msg, sizeof(msg)) != 0) {
		fprintf(stderr, PROG ": %s\n", msg);
		goto out;
	}

	vibefs_uuid_format(&res.mr_fs_uuid, ubuf);
	size_text(1ull << p.mp_data_shift, s1, sizeof(s1));
	size_text(1ull << p.mp_region_shift, s2, sizeof(s2));
	printf("%s: file system \"%s\" created\n", PROG, p.mp_name);
	printf("  fs_uuid:     %s\n", ubuf);
	printf("  data block:  %s\n", s1);
	printf("  region:      %s, %u region(s) on %d disk(s)\n", s2,
	    res.mr_nregions, n);
	size_text(res.mr_total_blocks * VIBEFS_META_SIZE, s1, sizeof(s1));
	size_text(res.mr_free_blocks * VIBEFS_META_SIZE, s2, sizeof(s2));
	printf("  size:        %s, %s free\n", s1, s2);
	printf("  multihost:   %s\n", p.mp_multihost ? "on" : "off");
	if (res.mr_journal_blocks != 0) {
		size_text(res.mr_journal_blocks * VIBEFS_META_SIZE, s1, sizeof(s1));
		printf("  journal:     %s\n", s1);
	} else
		printf("  journal:     none\n");
	printf("  root owner:  %u:%u\n", (unsigned)p.mp_uid,
	    (unsigned)p.mp_gid);
	error = 0;
out:
	for (i = 0; i < n; i++)
		vibefs_dev_close(devs[i]);
	/* Images created here are removed if the file system was not. */
	if (error != 0)
		for (i = 0; i < created; i++)
			unlink(argv[i]);
	free(devs);
	free(st);
	return error;
}
