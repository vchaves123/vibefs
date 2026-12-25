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
 * mount_vibefs(8) and the argument parsing of rump_vibefs(8) for NetBSD.
 *
 *   mount_vibefs [-o options] device [device ...] node
 *
 * With one device that is a disk or a partition, the other disks of the
 * file system are found by reading the labels of the disks of the machine
 * (the scan of the multi-disk file system, as vibefsctl scan does) and
 * passed to the kernel with it; -o noscan turns that off, and -o dev=PATH
 * (any number of times) names more disks by hand. The kernel never looks
 * for disks: it mounts exactly the list it is given.
 *
 * Compiled with MOUNT_NOMAIN, only the parsing is in the object (for
 * rump_vibefs, where the disks are image files, and given by hand).
 */

#include <sys/param.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysctl.h>

#include <err.h>
#include <errno.h>
#include <limits.h>
#include <mntopts.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <util.h>

#include "mount_vibefs.h"

#ifndef MOUNT_NOMAIN
#include "vibefs_ctl.h"
#include "vibefs_user.h"
#endif

#define SUBVOL_NAME_MAX	64	/* VIBEFS_SUBVOL_NAME_MAX of the core */
#define ALTF_DEGRADED	VIBEFS_ARG_DEGRADED
#define ALTF_FORCE	VIBEFS_ARG_FORCE
#define ALTF_SYSVGROUPS	VIBEFS_ARG_SYSVGROUPS
#define ALTF_CIO	VIBEFS_ARG_CIO
#define ALTF_NOSCAN	0x100

static const struct mntopt mopts[] = {
	MOPT_STDOPTS,
	MOPT_NOATIME,
	MOPT_ASYNC,
	MOPT_SYNC,
	MOPT_UPDATE,
	MOPT_GETARGS,
	MOPT_RELATIME,
	{ "discard", 0, MNT_DISCARD, 0 },
	{ "degraded", 0, ALTF_DEGRADED, 1 },
	{ "force", 0, ALTF_FORCE, 1 },
	{ "sysvgroups", 0, ALTF_SYSVGROUPS, 1 },
	{ "cio", 0, ALTF_CIO, 1 },
	{ "scan", 1, ALTF_NOSCAN, 1 },
	{ NULL, 0, 0, 0 }
};

static char *devstore[VIBEFS_ARGS_MAXDEVS];
static const char *devptrs[VIBEFS_ARGS_MAXDEVS];
static unsigned ndevs;
static int noscan;

static void __dead
usage(void)
{
	(void)fprintf(stderr, "usage: %s [-o options] device [device ...] "
	    "node\n", getprogname());
	(void)fprintf(stderr, "options: ro, noatime, relatime, degraded, "
	    "force, sysvgroups, cio, noscan,\n\tdev=PATH, cache=MiB, cachemin=, cachemax=, subvol=N|NAME, "
	    "sector=N, and those of mount(8)\n");
	exit(1);
}

static void
adddev(const char *path)
{
	char buf[MAXPATHLEN];
	unsigned i;

	if (realpath(path, buf) == NULL)
		err(1, "%s", path);
	for (i = 0; i < ndevs; i++)
		if (strcmp(devstore[i], buf) == 0)
			return;
	if (ndevs == VIBEFS_ARGS_MAXDEVS)
		errx(1, "more than %d devices", VIBEFS_ARGS_MAXDEVS);
	devstore[ndevs] = strdup(buf);
	if (devstore[ndevs] == NULL)
		err(1, "strdup");
	devptrs[ndevs] = devstore[ndevs];
	ndevs++;
}

static uint32_t
number(const char *name, const char *val, unsigned long max)
{
	char *end;
	unsigned long v;

	errno = 0;
	v = strtoul(val, &end, 10);
	if (*val == '\0' || *val == '-' || *end != '\0' || errno != 0 ||
	    v > max)
		errx(1, "bad value for %s: %s", name, val);
	return (uint32_t)v;
}

/* A cache bound: MiB, or a percentage of the RAM with a % at the end. */
static uint32_t
size(const char *name, char *val)
{
	size_t len = strlen(val);
	uint32_t v;

	if (len > 1 && val[len - 1] == '%') {
		val[len - 1] = '\0';
		v = number(name, val, 100);
		val[len - 1] = '%';
		if (v == 0)
			errx(1, "bad value for %s: %s", name, val);
		return v | VIBEFS_ARG_PCT;
	}
	v = number(name, val, 1ul << 20);
	if (v == 0)
		errx(1, "bad value for %s: %s", name, val);
	return v;
}

/*
 * The options with a value are taken out of the list here; the others go
 * to getmntopts(3).
 */
static void
parse_options(const char *list, struct vibefs_args *args, int *mntflags,
    int *altflags, char *rest, size_t restlen)
{
	char *copy, *tok, *save = NULL, *eq;

	copy = strdup(list);
	if (copy == NULL)
		err(1, "strdup");
	rest[0] = '\0';
	for (tok = strtok_r(copy, ",", &save); tok != NULL;
	    tok = strtok_r(NULL, ",", &save)) {
		eq = strchr(tok, '=');
		if (eq == NULL) {
			if (strlcat(rest, rest[0] ? "," : "", restlen) >=
			    restlen || strlcat(rest, tok, restlen) >= restlen)
				errx(1, "option list too long");
			continue;
		}
		*eq++ = '\0';
		if (strcmp(tok, "dev") == 0)
			adddev(eq);
		else if (strcmp(tok, "cache") == 0)
			args->va_cache_mib = number(tok, eq, 1ul << 20);
		else if (strcmp(tok, "cachemin") == 0)
			args->va_cache_min = size(tok, eq);
		else if (strcmp(tok, "cachemax") == 0)
			args->va_cache_max = size(tok, eq);
		else if (strcmp(tok, "subvol") == 0) {
			/* A number, or the name of the subvolume. */
			if (*eq >= '0' && *eq <= '9') {
				args->va_subvol = number(tok, eq, UINT32_MAX);
			} else if (strlen(eq) >= 1 &&
			    strlen(eq) <= SUBVOL_NAME_MAX) {
				strlcpy(args->va_subvol_name, eq,
				    sizeof(args->va_subvol_name));
			} else
				errx(1, "subvol: a number or a name of up to "
				    "%d bytes", SUBVOL_NAME_MAX);
		}
		else if (strcmp(tok, "sector") == 0)
			args->va_sector = number(tok, eq, 65536);
		else
			errx(1, "unknown option: %s=%s", tok, eq);
	}
	free(copy);
	(void)mntflags;
	(void)altflags;
}

void
mount_vibefs_parseargs(int argc, char **argv, struct vibefs_args *args,
    int *mntflags, char *canon_dev, char *canon_dir)
{
	char rest[1024];
	int ch, altflags = 0;
	char *list = NULL;
	int i;

	memset(args, 0, sizeof(*args));
	args->va_version = VIBEFS_ARGS_VERSION;
	*mntflags = 0;
	ndevs = 0;
	rest[0] = '\0';

	optind = optreset = 1;
	while ((ch = getopt(argc, argv, "o:")) != -1) {
		switch (ch) {
		case 'o': {
			/* Each -o is its own list; values are kept. */
			char one[1024];

			parse_options(optarg, args, mntflags, &altflags, one,
			    sizeof(one));
			if (one[0] != '\0') {
				if (list == NULL)
					list = strdup(one);
				else {
					char *n;

					if (asprintf(&n, "%s,%s", list, one) < 0)
						err(1, "asprintf");
					free(list);
					list = n;
				}
				if (list == NULL)
					err(1, "strdup");
			}
			break;
		}
		case '?':
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;
	if (argc < 2)
		usage();
	if (list != NULL) {
		getmntopts(list, mopts, mntflags, &altflags);
		free(list);
	}
	for (i = 0; i < argc - 1; i++)
		adddev(argv[i]);
	if (realpath(argv[argc - 1], canon_dir) == NULL)
		err(1, "realpath %s", argv[argc - 1]);

	args->va_flags = (uint32_t)(altflags & VIBEFS_ARG_MASK);
	noscan = (altflags & ALTF_NOSCAN) != 0;
	args->va_ndevs = ndevs;
	args->va_devs = devptrs;
	strlcpy(canon_dev, devstore[0], MAXPATHLEN);
	(void)rest;
}

#ifndef MOUNT_NOMAIN

/*
 * The scan. The candidates are the partitions and wedges of the disks
 * of the machine, by their raw names; the file system found with the
 * first device lists its members, which are given to the kernel by their
 * block device names.
 */
#define MAXCAND		512

static int
cooked(const char *raw, char *buf, size_t len)
{
	return getdiskcookedname(buf, len, raw) == NULL ? -1 : 0;
}

static void
add_candidates(char **cand, unsigned *ncand)
{
	char names[1024], path[MAXPATHLEN];
	size_t len = sizeof(names);
	char *p, *save = NULL, *name;
	int mib[2] = { CTL_HW, HW_DISKNAMES };
	int c;

	if (sysctl(mib, 2, names, &len, NULL, 0) != 0)
		return;
	names[sizeof(names) - 1] = '\0';
	for (name = strtok_r(names, " ", &save); name != NULL;
	    name = strtok_r(NULL, " ", &save)) {
		if (strncmp(name, "cd", 2) == 0 || strncmp(name, "fd", 2) == 0)
			continue;
		if (strncmp(name, "dk", 2) == 0) {
			(void)snprintf(path, sizeof(path), "/dev/r%s", name);
			if (*ncand < MAXCAND && (p = strdup(path)) != NULL)
				cand[(*ncand)++] = p;
			continue;
		}
		for (c = 'a'; c <= 'p'; c++) {
			(void)snprintf(path, sizeof(path), "/dev/r%s%c", name,
			    c);
			if (*ncand < MAXCAND && (p = strdup(path)) != NULL)
				cand[(*ncand)++] = p;
		}
	}
}

/*
 * Replaces the list of devices (one device, a disk) by the members of its
 * file system. A device that is not a disk (an image file) is left as it
 * is.
 */
static void
scan_expand(struct vibefs_args *args, const char *first)
{
	struct vibefs_dev *devs[MAXCAND + 1];
	char *cand[MAXCAND + 1], raw[MAXPATHLEN], blk[MAXPATHLEN];
	struct vibefs_scan sc;
	struct stat st;
	unsigned n = 0, ncand = 0, i, set, found = 0;
	int error;

	if (stat(first, &st) != 0 || !S_ISBLK(st.st_mode))
		return;
	if (getdiskrawname(raw, sizeof(raw), first) == NULL)
		return;
	cand[ncand++] = strdup(raw);
	if (cand[0] == NULL)
		err(1, "strdup");
	add_candidates(cand, &ncand);
	/*
	 * The disk asked for must open and must stay at index 0: the answers
	 * of the scan are read by that index. The others are optional.
	 */
	if (vibefs_user_dev_open(cand[0], VIBEFS_USER_RDONLY, 0, &devs[0]) != 0)
		errx(1, "%s: cannot read", first);
	n = 1;
	for (i = 1; i < ncand; i++) {
		if (strcmp(cand[i], cand[0]) == 0 ||
		    vibefs_user_dev_open(cand[i], VIBEFS_USER_RDONLY, 0,
		    &devs[n]) != 0) {
			free(cand[i]);
			cand[i] = NULL;
			continue;
		}
		/* Keep the name for the device at index n. */
		cand[n] = cand[i];
		if (n != i)
			cand[i] = NULL;
		n++;
	}
	if (n == 0)
		errx(1, "%s: cannot read", first);
	error = vibefs_scan(devs, n, &sc);
	if (error != 0)
		errx(1, "scan: %s", strerror(error));
	if (sc.sc_disks[0].sd_err != 0 ||
	    sc.sc_disks[0].sd_set == UINT_MAX) {
		errx(1, "%s: not a Vibe FS disk (%s)", first,
		    strerror(sc.sc_disks[0].sd_err != 0 ?
		    sc.sc_disks[0].sd_err : ENOENT));
	}
	set = sc.sc_disks[0].sd_set;
	for (i = 1; i < n; i++) {
		if (sc.sc_disks[i].sd_err != 0 ||
		    sc.sc_disks[i].sd_set != set ||
		    sc.sc_disks[i].sd_removed)
			continue;
		if (cooked(cand[i], blk, sizeof(blk)) != 0)
			continue;
		if (ndevs >= VIBEFS_ARGS_MAXDEVS)
			errx(1, "more than %d devices", VIBEFS_ARGS_MAXDEVS);
		devstore[ndevs] = strdup(blk);
		if (devstore[ndevs] == NULL)
			err(1, "strdup");
		devptrs[ndevs] = devstore[ndevs];
		ndevs++;
		found++;
	}
	if (sc.sc_sets[set].ss_present < sc.sc_sets[set].ss_nmembers &&
	    !(args->va_flags & VIBEFS_ARG_DEGRADED))
		warnx("%s: %u of %u disks found (use -o degraded to mount "
		    "without the others)", first,
		    (unsigned)sc.sc_sets[set].ss_present,
		    (unsigned)sc.sc_sets[set].ss_nmembers);
	vibefs_scan_free(&sc);
	for (i = 0; i < n; i++) {
		vibefs_dev_close(devs[i]);
		free(cand[i]);
	}
	args->va_ndevs = ndevs;
	(void)found;
}

int
main(int argc, char *argv[])
{
	struct vibefs_args args;
	char canon_dev[MAXPATHLEN], canon_dir[MAXPATHLEN];
	int mntflags;

	setprogname(argv[0]);
	mount_vibefs_parseargs(argc, argv, &args, &mntflags, canon_dev,
	    canon_dir);
	if (!noscan && !(mntflags & MNT_GETARGS) && ndevs == 1)
		scan_expand(&args, canon_dev);
	if (mount(MOUNT_VIBEFS, canon_dir, mntflags, &args, sizeof(args)) == -1)
		err(1, "%s on %s", canon_dev, canon_dir);
	if (mntflags & MNT_GETARGS)
		(void)printf("devices=%u\n", args.va_ndevs);
	return 0;
}

#endif /* !MOUNT_NOMAIN */
