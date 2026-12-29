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
 * vibefsctl: administration of Vibe FS file systems on their disks.
 *
 *   vibefsctl scan [-pv] [-S sector] [device ...]
 *   vibefsctl grow [-NUfp] [-S sector] [-s socket] [-a disk]... target ...
 *   vibefsctl recreate [-Nfp] [-n name] [-S sector] disk ...
 *   vibefsctl help
 *
 * The work is in core/vibefs_ctl.c; this file opens the devices, talks to
 * the daemon of a mounted file system (os/user/vibefs_ctlsock.h) and
 * prints. Exit status: 0 success, 1 the operation failed or was refused,
 * 2 usage.
 */

#include <sys/stat.h>
#ifndef __linux__
#include <sys/sysctl.h>
#include <sys/statvfs.h>
#endif
#include <sys/ioctl.h>
#include <sys/types.h>

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "vibefs_alloc.h"
#include "vibefs_ctl.h"
#include "vibefs_ioc.h"
#include "vibefs_ctlsock.h"
#include "vibefs_fsread.h"
#include "vibefs_meta.h"
#include "vibefs_mount.h"
#include "vibefs_region.h"
#include "vibefs_gpt.h"
#include "vibefs_label.h"
#include "vibefs_mkfs.h"
#include "vibefs_user.h"
#include "vibefs_vfs.h"
#include "vibefs_uuid.h"
#ifdef __NetBSD__
#include "vibefs_kctl.h"
#endif

#define PROG		"vibefsctl"
#define MAX_DEVS	1024

static int script;	/* -p: tab separated, no prose */
static int verbose;

static void
usage(void)
{
	fprintf(stderr,
	    "usage: " PROG " scan [-pv] [-S sector] [device ...]\n"
	    "       " PROG " grow [-NUfp] [-S sector] [-s socket] [-a disk]... "
	    "target ...\n"
	    "       " PROG " remove [-Npw] [-S sector] [-s socket] [-r disk] target ...\n"
	    "       " PROG " remove -q|-c [-pw] [-s socket] mountpoint\n"
	    "       " PROG " recreate [-Nfp] [-n name] [-S sector] disk ...\n"
	    "       " PROG " usage [-p] [-S sector] [-s socket] mountpoint | disk ...\n"
	    "       " PROG " cio on|off|status path ...\n"
	    "       " PROG " freeze [-l text] [-t seconds] [-s socket] mountpoint\n"
	    "       " PROG " thaw [-s socket] mountpoint\n"
	    "       " PROG " thaw --force [-S sector] disk ...\n"
	    "       " PROG " trim [-p] [-S sector] [-s socket] mountpoint | disk ...\n"
	    "       " PROG " cache [-p] [-m MiB|N%%] [-s socket] mountpoint\n"
	    "       " PROG " help\n");
	exit(2);
}

static void
help(void)
{
	printf(
	    "usage: " PROG " command [options] ...\n\n"
	    "scan [-pv] [-S sector] [device ...]\n"
	    "    Lists the file systems the devices make up: the disks present\n"
	    "    and the ones missing, and what looks wrong (duplicates and\n"
	    "    storage copies, a snapshot copy, a recreate that did not\n"
	    "    finish, disks of different generations, a dirty file system).\n"
	    "    Writes nothing. Without devices, looks at every disk of the\n"
	    "    machine (Linux; elsewhere the devices are named). -p: one\n"
	    "    line of tab separated fields per fact, for scripts. -v: also\n"
	    "    the devices that are not Vibe FS.\n\n"
	    "grow [-NUfp] [-S sector] [-s socket] [-a disk]... target ...\n"
	    "    More space for a file system.\n"
	    "      mounted:  grow MOUNTPOINT [-a newdisk]...\n"
	    "                (or -s SOCKET, the control socket of the daemon,\n"
	    "                 when the mount was made by another user)\n"
	    "      unmounted: grow disk... [-a newdisk]...  (every disk of the\n"
	    "                 file system, open for writing)\n"
	    "    -a names a disk to add (blank, or -f to take over what it\n"
	    "    holds); disks of the file system that were enlarged by the\n"
	    "    storage (a LUN) are looked at again and their new space is\n"
	    "    used. -N shows the plan and writes nothing. -U (unmounted):\n"
	    "    go on although the labels say the file system was not\n"
	    "    unmounted cleanly, to finish a grow that was interrupted.\n\n"
	    "remove [-Npw] [-S sector] [-s socket] [-r disk] target ...\n"
	    "remove -q|-c [-pw] [-s socket] mountpoint\n"
	    "    Takes a disk out of the file system, its data staying and the\n"
	    "    file system in use.\n"
	    "      mounted:   remove MOUNTPOINT disk   (or -s SOCKET disk)\n"
	    "      unmounted: remove -r disk DISK...   (every disk of it)\n"
	    "    disk is a path of one of its devices, or #N for the disk of that\n"
	    "    number. The regions of the disk that hold data go whole to the\n"
	    "    place of empty regions of the other disks. When there are not\n"
	    "    enough empty ones, the files of the regions that are left are\n"
	    "    moved one by one into the free space of the disks that stay (a\n"
	    "    removal that does not fit is refused before writing). When the\n"
	    "    disk is out, its labels and GPT are erased. -N shows the plan\n"
	    "    only.\n"
	    "    Mounted, the removal runs in the background: the command returns\n"
	    "    once the plan is accepted, and -w waits for the end (a script\n"
	    "    that then takes the disk away needs -w; interrupting it leaves\n"
	    "    the removal running). -q shows the phase, the amount copied and\n"
	    "    left and the speed (-w: after the end). -c cancels: the disk\n"
	    "    stays a member, the regions already moved stay where they are\n"
	    "    (-w: wait until it has stopped). -c is refused once the removal\n"
	    "    is finishing. Unmounted, the command does the removal itself.\n\n"
	    "usage [-p] [-S sector] [-s socket] mountpoint | disk ...\n"
	    "    The space used and available on each disk of the file system.\n"
	    "    Mounted (give the mount point): asked of the kernel (or of the\n"
	    "    daemon of the mount; -s names its control socket), so the numbers\n"
	    "    are the ones of df: the total at the foot is what df shows, and a\n"
	    "    full disk is 0 available (the reserve that only a removal or a\n"
	    "    repair may use is not counted). Unmounted (name the disks, or just\n"
	    "    one of them: its label lists the others, which are looked for on the\n"
	    "    disks of the machine): read from the headers of the regions, with\n"
	    "    the same reserve taken off. Writes nothing. -p: tab separated (disk, index, name,\n"
	    "    regions, bytes total, used, available, regions left out; then\n"
	    "    total, used, available).\n\n"
	    "freeze [-l text] [-t seconds] [-s socket] mountpoint\n"
	    "thaw [-s socket] mountpoint\n"
	    "thaw --force [-S sector] disk ...\n"
	    "    freeze: everything to the disks and nothing changes until thaw\n"
	    "    (or -t seconds, 60 by default), for a snapshot taken by the\n"
	    "    storage; the copy carries a freeze mark with the text of -l.\n"
	    "    thaw --force removes the mark of an original that went down\n"
	    "    frozen; never use it on a copy (recreate does that).\n\n"
	    "cio on|off|status path ...\n"
	    "    The CIO flag of files and directories of a mounted file system:\n"
	    "    aligned overwrites of a file with it run side by side, past the\n"
	    "    cache. New files of a directory with the flag get it.\n\n"
	    "trim [-p] [-S sector] [-s socket] mountpoint | disk ...\n"
	    "    TRIM of all the free space, for SSDs and thin LUNs (the mount\n"
	    "    option discard does it as files are removed). Mounted: asked of\n"
	    "    the daemon of the mount; unmounted: every disk of the file\n"
	    "    system.\n\n"
	    "cache [-p] [-m MiB|N%%] [-s socket] mountpoint\n"
	    "    The metadata cache of a mounted file system: its size, floor\n"
	    "    and ceiling, and hits. -m changes the ceiling.\n\n"
	    "recreate [-Nfp] [-n name] [-S sector] disk ...\n"
	    "    Gives a copy of a file system made by the storage (same\n"
	    "    identity as the original) an identity of its own, so that\n"
	    "    both can be used on one machine. Every disk of the copy, and\n"
	    "    only those, unmounted. -n: the new name. -f: go on although\n"
	    "    the labels are dirty (the copy is a crash-consistent snapshot).\n"
	    "    May be repeated if it was interrupted.\n");
}

static void
fail(const char *fmt, ...) __attribute__((__noreturn__,
    __format__(__printf__, 1, 2)));

static void
fail(const char *fmt, ...)
{
	va_list ap;

	fprintf(stderr, PROG ": ");
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fprintf(stderr, "\n");
	exit(1);
}

static void
human(uint64_t bytes, char *out, size_t n)
{
	static const char *const unit[] = { "B", "KiB", "MiB", "GiB", "TiB",
	    "PiB" };
	unsigned u = 0;
	uint64_t whole = bytes, frac = 0;

	while (whole >= 1024 && u < 5) {
		frac = whole % 1024;
		whole /= 1024;
		u++;
	}
	if (u == 0)
		snprintf(out, n, "%llu B", (unsigned long long)bytes);
	else
		snprintf(out, n, "%llu.%llu %s", (unsigned long long)whole,
		    (unsigned long long)(frac * 10 / 1024), unit[u]);
}

static int
parse_sector(const char *s, uint32_t *out)
{
	char *end;
	unsigned long v;

	errno = 0;
	v = strtoul(s, &end, 10);
	if (errno != 0 || *s == '\0' || *end != '\0' || (v != 512 &&
	    v != 1024 && v != 2048 && v != 4096))
		return -1;
	*out = (uint32_t)v;
	return 0;
}

/* Opens the devices; stops at the first that cannot be. */
static void
open_all(char *const *paths, unsigned n, int flags, uint32_t sector,
    struct vibefs_dev **devs)
{
	struct stat a, b;
	unsigned i, j;
	int error;

	for (i = 0; i < n; i++) {
		/* The same disk named twice would be written twice. */
		for (j = 0; j < i; j++)
			if (stat(paths[i], &a) == 0 && stat(paths[j], &b) == 0 &&
			    ((S_ISREG(a.st_mode) && a.st_dev == b.st_dev &&
			    a.st_ino == b.st_ino) || (!S_ISREG(a.st_mode) &&
			    !S_ISREG(b.st_mode) && a.st_rdev == b.st_rdev)))
				fail("%s and %s are the same disk", paths[j],
				    paths[i]);
		error = vibefs_user_dev_open(paths[i], flags, sector, &devs[i]);
		if (error != 0)
			fail("%s: %s", paths[i],
			    vibefs_user_open_error(error));
	}
}

static void
close_all(struct vibefs_dev **devs, unsigned n)
{
	unsigned i;

	for (i = 0; i < n; i++)
		if (devs[i] != NULL)
			vibefs_dev_close(devs[i]);
}

static void
uuid_text(const vibefs_uuid_t *u, char out[VIBEFS_UUID_TEXT_LEN + 1])
{
	vibefs_uuid_format(u, out);
}

/*
 * Options may follow the targets, as glibc's getopt takes them: moves the
 * options of argv[1] on (with their arguments, as optstring says) before
 * the rest, keeping the order of each. Nothing moves past "--".
 */
static void
options_first(int argc, char **argv, const char *optstring)
{
	int i, j, k, n, next = 1;

	for (i = 1; i < argc; i += n) {
		const char *a = argv[i];
		const char *o;

		n = 1;
		if (strcmp(a, "--") == 0)
			return;
		if (a[0] != '-' || a[1] == '\0')
			continue;
		/* -xyz ARG: the first letter that takes one has the rest. */
		for (j = 1; a[j] != '\0'; j++) {
			o = strchr(optstring, a[j]);
			if (o != NULL && o[1] == ':') {
				if (a[j + 1] == '\0' && i + 1 < argc)
					n = 2;
				break;
			}
		}
		for (k = 0; k < n; k++, next++) {
			char *w = argv[i + k];

			for (j = i + k; j > next; j--)
				argv[j] = argv[j - 1];
			argv[next] = w;
		}
	}
}

/* ------------------------------------------------------------------ */
/* scan */

#ifdef __linux__
static int
is_partition(const char *name)
{
	char p[PATH_MAX];

	snprintf(p, sizeof(p), "/sys/class/block/%s/partition", name);
	return access(p, F_OK) == 0;
}

/* The disk a partition is on: the directory above it in sysfs. */
static int
parent_disk(const char *name, char *out, size_t n)
{
	char p[PATH_MAX], real[PATH_MAX], *slash, *base;

	snprintf(p, sizeof(p), "/sys/class/block/%s", name);
	if (realpath(p, real) == NULL)
		return -1;
	slash = strrchr(real, '/');
	if (slash == NULL || slash == real)
		return -1;
	*slash = '\0';
	base = strrchr(real, '/');
	if (base == NULL)
		return -1;
	snprintf(out, n, "%s", base + 1);
	return 0;
}

/*
 * Is this a disk the scan should read the labels of? Not one whose GPT
 * has no Vibe FS partition (the filter on the partition type): that
 * saves reading disks that belong to somebody else. A device with no
 * GPT at all can still carry a label in its first blocks, so it stays.
 */
static int
candidate(const char *path, int *has_gpt_vibefs)
{
	struct vibefs_dev *dev;
	struct vibefs_gpt_info gi;
	int error, r = 1;

	*has_gpt_vibefs = 0;
	error = vibefs_user_dev_open(path, VIBEFS_USER_RDONLY, 0, &dev);
	if (error != 0)
		return 0;
	/* A label at 64 KiB: no GPT, whatever an older use left of one. */
	{
		struct vibefs_sb *sb = malloc(sizeof(*sb));
		uint32_t nm;
		int chk, raw;

		if (sb == NULL)
			fail("out of memory");
		raw = dev->dv_size >= 2 * VIBEFS_LABEL_PRIMARY *
		    VIBEFS_META_SIZE && vibefs_label_read(dev, 0,
		    VIBEFS_LABEL_PRIMARY, sb, NULL, &nm, &chk) == 0 &&
		    chk == VIBEFS_CHK_OK;
		free(sb);
		if (raw) {
			vibefs_dev_close(dev);
			return 1;
		}
	}
	error = vibefs_gpt_read(dev, dev->dv_sector, 0, &gi);
	if (error == ENOENT || error == EBADMSG || error == ENXIO ||
	    error == EINVAL)
		error = vibefs_gpt_read(dev, dev->dv_sector, 1, &gi);
	if (error == 0)
		*has_gpt_vibefs = 1;
	else if (error == ENXIO)
		r = 0;		/* a GPT, and not one of ours */
	vibefs_dev_close(dev);
	return r;
}

/* Every block device of the machine that may hold a label. */
static void
enumerate(char ***listp, unsigned *np)
{
	FILE *f;
	char line[256], name[128], path[PATH_MAX], par[128];
	char **list;
	unsigned long long blocks;
	unsigned maj, min, n = 0, i;
	int gpt;

	list = calloc(MAX_DEVS, sizeof(*list));
	if (list == NULL)
		fail("out of memory");
	f = fopen("/proc/partitions", "r");
	if (f == NULL)
		fail("/proc/partitions: %s", strerror(errno));
	/* Whole disks first, then the partitions of disks without a GPT. */
	for (i = 0; i < 2; i++) {
		rewind(f);
		while (fgets(line, sizeof(line), f) != NULL && n < MAX_DEVS) {
			if (sscanf(line, "%u %u %llu %127s", &maj, &min, &blocks,
			    name) != 4 || blocks == 0)
				continue;
			if (is_partition(name) != (int)i)
				continue;
			if (strncmp(name, "ram", 3) == 0 ||
			    strncmp(name, "zram", 4) == 0)
				continue;
			if (i == 1) {
				if (parent_disk(name, par, sizeof(par)) != 0)
					continue;
				snprintf(path, sizeof(path), "/dev/%s", par);
				/* Its disk has a Vibe FS GPT: the disk is read. */
				if (candidate(path, &gpt) && gpt)
					continue;
			}
			snprintf(path, sizeof(path), "/dev/%s", name);
			if (!candidate(path, &gpt))
				continue;
			list[n] = strdup(path);
			if (list[n] == NULL)
				fail("out of memory");
			n++;
		}
	}
	fclose(f);
	*listp = list;
	*np = n;
}
#endif

static const char *
flag_words(unsigned flags, char *out, size_t n)
{
	static const struct {
		unsigned	bit;
		const char	*word;
	} w[] = {
		{ VIBEFS_SCAN_DUPLICATE, "duplicate" },
		{ VIBEFS_SCAN_COPY, "copy" },
		{ VIBEFS_SCAN_PENDING, "recreate-pending" },
		{ VIBEFS_SCAN_FREEZE, "freeze-mark" },
		{ VIBEFS_SCAN_MIXED, "mixed-freeze" },
		{ VIBEFS_SCAN_GENDIFF, "generations-differ" },
		{ VIBEFS_SCAN_DIRTY, "dirty" },
		{ VIBEFS_SCAN_MISSING, "missing" },
		{ VIBEFS_SCAN_LABELBAD, "label-damaged" },
	};
	size_t l = 0, i;

	out[0] = '\0';
	for (i = 0; i < sizeof(w) / sizeof(w[0]); i++)
		if ((flags & w[i].bit) != 0 && l + strlen(w[i].word) + 2 < n) {
			l += (size_t)snprintf(out + l, n - l, "%s%s",
			    l != 0 ? "," : "", w[i].word);
		}
	if (l == 0)
		snprintf(out, n, "-");
	return out;
}

static const char *
state_word(uint32_t st)
{
	return st == VIBEFS_SB_CLEAN ? "clean" : st == VIBEFS_SB_DIRTY ?
	    "dirty" : "unknown";
}

static void
scan_print_human(const struct vibefs_scan *sc, struct vibefs_dev *const *devs)
{
	char u[VIBEFS_UUID_TEXT_LEN + 1], u2[VIBEFS_UUID_TEXT_LEN + 1], sz[32];
	unsigned s, i;
	uint32_t m;

	if (sc->sc_nsets == 0)
		printf("no Vibe FS file system found\n");
	for (s = 0; s < sc->sc_nsets; s++) {
		const struct vibefs_scan_set *ss = &sc->sc_sets[s];

		uuid_text(&ss->ss_fs_uuid, u);
		printf("%s  %s  %u of %u disks present%s\n", ss->ss_name, u,
		    ss->ss_present, ss->ss_nmembers,
		    (ss->ss_flags & VIBEFS_SCAN_MISSING) ? "  (INCOMPLETE)" : "");
		for (i = 0; i < sc->sc_ndisks; i++) {
			const struct vibefs_scan_disk *sd = &sc->sc_disks[i];

			if (sd->sd_set != s)
				continue;
			uuid_text(&sd->sd_dev_uuid, u2);
			if (sd->sd_removed) {
				printf("    removed disk  %s  %s  still has "
				    "its labels: \"vibefsctl remove -r %s "
				    "DISKS... %s\" wipes it\n", u2,
				    devs[sd->sd_dev]->dv_name,
				    devs[sd->sd_dev]->dv_name,
				    devs[sd->sd_dev]->dv_name);
				continue;
			}
			human(sd->sd_part_blocks * VIBEFS_META_SIZE, sz,
			    sizeof(sz));
			printf("    disk %u  %s  %s  %s  %s, generation %llu%s\n",
			    sd->sd_index, u2, devs[sd->sd_dev]->dv_name, sz,
			    state_word(sd->sd_state),
			    (unsigned long long)sd->sd_gen,
			    sd->sd_gpt ? "" : "  (no GPT)");
		}
		for (m = 0; m < ss->ss_nmembers; m++)
			if (!ss->ss_have[m]) {
				uuid_text(&ss->ss_members[m].m_dev_uuid, u2);
				printf("    disk %u  %s  MISSING\n",
				    (unsigned)vibefs_le32_get(
				    &ss->ss_members[m].m_index), u2);
			}
		if (ss->ss_flags & VIBEFS_SCAN_DUPLICATE)
			printf("    warning: another set of disks has this "
			    "same fs_uuid (a copy made by the storage): mount "
			    "by device list only, and use recreate on one of "
			    "them\n");
		if (ss->ss_flags & VIBEFS_SCAN_FREEZE)
			printf("    snapshot copy: the disks carry the freeze "
			    "mark %llu; recreate it before mounting read-write\n",
			    (unsigned long long)ss->ss_freeze_id);
		if (ss->ss_flags & VIBEFS_SCAN_MIXED)
			printf("    warning: the disks carry different freeze "
			    "marks: an incomplete copy, or disks of different "
			    "snapshots\n");
		if (ss->ss_flags & VIBEFS_SCAN_PENDING)
			printf("    warning: a recreate did not finish: run "
			    "recreate again on these disks\n");
		if (ss->ss_flags & VIBEFS_SCAN_GENDIFF)
			printf("    warning: the labels are of different "
			    "generations (a disk was out of the file system)\n");
		if (ss->ss_flags & VIBEFS_SCAN_DIRTY)
			printf("    not unmounted cleanly (or mounted now)\n");
		if (ss->ss_flags & VIBEFS_SCAN_LABELBAD)
			printf("    warning: a label of a disk is damaged\n");
		for (i = 0; i < sc->sc_ndisks; i++) {
			const struct vibefs_scan_disk *sd = &sc->sc_disks[i];

			if (sd->sd_set == s &&
			    !vibefs_uuid_is_nil(&sd->sd_origin)) {
				uuid_text(&sd->sd_origin, u2);
				printf("    made by recreate from %s (freeze "
				    "mark %llu)\n", u2, (unsigned long long)
				    sd->sd_origin_freeze_id);
				break;
			}
		}
	}
	if (verbose)
		for (i = 0; i < sc->sc_ndisks; i++)
			if (sc->sc_disks[i].sd_set == UINT_MAX)
				printf("%s: not Vibe FS (%s)\n",
				    devs[i]->dv_name, strerror(
				    sc->sc_disks[i].sd_err));
}

static void
scan_print_script(const struct vibefs_scan *sc, struct vibefs_dev *const *devs)
{
	char u[VIBEFS_UUID_TEXT_LEN + 1], u2[VIBEFS_UUID_TEXT_LEN + 1], fl[160];
	unsigned s, i;
	uint32_t m;

	for (s = 0; s < sc->sc_nsets; s++) {
		const struct vibefs_scan_set *ss = &sc->sc_sets[s];

		uuid_text(&ss->ss_fs_uuid, u);
		printf("fs\t%u\t%s\t%s\t%u\t%u\t%s\t%llu\n", s, u, ss->ss_name,
		    ss->ss_present, ss->ss_nmembers, flag_words(ss->ss_flags,
		    fl, sizeof(fl)), (unsigned long long)ss->ss_gen);
		for (i = 0; i < sc->sc_ndisks; i++) {
			const struct vibefs_scan_disk *sd = &sc->sc_disks[i];

			if (sd->sd_set != s)
				continue;
			uuid_text(&sd->sd_dev_uuid, u2);
			if (sd->sd_removed) {
				printf("removed\t%u\t%s\t%s\n", s, u2,
				    devs[sd->sd_dev]->dv_name);
				continue;
			}
			printf("disk\t%u\t%s\t%u\t%s\t%s\t%llu\n", s, u2,
			    sd->sd_index, devs[sd->sd_dev]->dv_name,
			    state_word(sd->sd_state),
			    (unsigned long long)sd->sd_part_blocks);
		}
		for (m = 0; m < ss->ss_nmembers; m++)
			if (!ss->ss_have[m]) {
				uuid_text(&ss->ss_members[m].m_dev_uuid, u2);
				printf("missing\t%u\t%u\t%s\n", s,
				    (unsigned)vibefs_le32_get(
				    &ss->ss_members[m].m_index), u2);
			}
	}
	if (verbose)
		for (i = 0; i < sc->sc_ndisks; i++)
			if (sc->sc_disks[i].sd_set == UINT_MAX)
				printf("other\t%s\t%s\n", devs[i]->dv_name,
				    strerror(sc->sc_disks[i].sd_err));
}

static int
cmd_scan(int argc, char **argv)
{
	struct vibefs_dev **devs;
	struct vibefs_scan sc;
	char **paths = NULL;
	unsigned n, i, nopened = 0;
	uint32_t sector = 0;
	int ch, error, enumerated = 0;

	optind = 1;
	options_first(argc, argv, "pS:v");
	while ((ch = getopt(argc, argv, "pS:v")) != -1) {
		switch (ch) {
		case 'p':
			script = 1;
			break;
		case 'S':
			if (parse_sector(optarg, &sector) != 0)
				usage();
			break;
		case 'v':
			verbose = 1;
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;
	if (argc == 0) {
#ifdef __linux__
		enumerate(&paths, &n);
		enumerated = 1;
#else
		fail("name the devices to look at: this system cannot list "
		    "its disks");
#endif
	} else {
		paths = argv;
		n = (unsigned)argc;
	}
	if (n > MAX_DEVS)
		fail("too many devices");
	devs = calloc(n + 1, sizeof(*devs));
	if (devs == NULL)
		fail("out of memory");
	/* Devices that cannot be opened are told (named) or skipped (found). */
	for (i = 0; i < n; i++) {
		error = vibefs_user_dev_open(paths[i], VIBEFS_USER_RDONLY,
		    sector, &devs[nopened]);
		if (error != 0) {
			if (!enumerated)
				fail("%s: %s", paths[i], strerror(error));
			continue;
		}
		nopened++;
	}
	error = vibefs_scan(devs, nopened, &sc);
	if (error != 0)
		fail("scan: %s", strerror(error));
	if (script)
		scan_print_script(&sc, devs);
	else
		scan_print_human(&sc, devs);
	vibefs_scan_free(&sc);
	close_all(devs, nopened);
	free(devs);
	if (enumerated) {
		for (i = 0; i < n; i++)
			free(paths[i]);
		free(paths);
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* grow */

static void
grow_print(const struct vibefs_grow_result *r, int dry)
{
	char sz[32];

	if (script) {
		printf("%s\tdisks_added=%u\tdisks_grown=%u\tregions_added=%u\t"
		    "blocks_added=%llu\tcapped=%d\tstrip_moved=%d\t"
		    "nregions=%u\tndisks=%u\n", dry ? "plan" : "grown",
		    r->gr_disks_added, r->gr_disks_grown, r->gr_regions_added,
		    (unsigned long long)r->gr_blocks_added, r->gr_capped,
		    r->gr_strip_moved, r->gr_nregions, r->gr_ndisks);
		return;
	}
	if (r->gr_disks_added == 0 && r->gr_disks_grown == 0 &&
	    r->gr_regions_added == 0) {
		printf("nothing to grow: no new disk, and no disk got bigger\n");
		return;
	}
	human(r->gr_blocks_added * VIBEFS_META_SIZE, sz, sizeof(sz));
	printf("%s: %u disk%s added, %u disk%s enlarged, %u region%s (%s) %s; "
	    "the file system has %u regions on %u disks\n",
	    dry ? "plan (nothing written)" : "grown", r->gr_disks_added,
	    r->gr_disks_added == 1 ? "" : "s", r->gr_disks_grown,
	    r->gr_disks_grown == 1 ? "" : "s", r->gr_regions_added,
	    r->gr_regions_added == 1 ? "" : "s", sz,
	    dry ? "would be added" : "added", r->gr_nregions, r->gr_ndisks);
	if (r->gr_strip_moved)
		printf("the second copy of the critical metadata %s to a new "
		    "place (far from region 0)\n", dry ? "would move" : "moved");
	if (r->gr_capped)
		printf("warning: space was left out: no more regions or map "
		    "room\n");
}

static int
is_dir(const char *p)
{
	struct stat st;

	return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

/*
 * The channel to a file system that is mounted: the control socket of its
 * daemon, or, on NetBSD, for a native mount that has no socket, the
 * sysctl vfs.vibefs.ctl of the module. chan_kernel says it is the second.
 */
static int
chan_kernel(const char *dir, char *sock, size_t cap)
{
#ifdef __NetBSD__
	struct stat st;
	struct statvfs sv;

	if (vibefs_ctlsock_path(dir, 0, sock, cap) == 0 &&
	    stat(sock, &st) == 0)
		return 0;
	return statvfs(dir, &sv) == 0 &&
	    strcmp(sv.f_fstypename, "vibefs") == 0;
#else
	(void)dir;
	(void)sock;
	(void)cap;
	return 0;
#endif
}

#ifdef __NetBSD__
/* The entry of the mount table at dir: no lookup. */
static int
mount_sv(const char *dir, struct statvfs *sv)
{
	struct statvfs *mnt;
	int i, n = getmntinfo(&mnt, MNT_NOWAIT);

	for (i = 0; i < n; i++)
		if (strcmp(mnt[i].f_mntonname, dir) == 0) {
			*sv = mnt[i];
			return 1;
		}
	return 0;
}

/* One request to the module: 0, or the errno (msg has the reason). */
static int
kctl_call(const char *dir, struct vibefs_kctl *k, char *msg, size_t msglen)
{
	struct statvfs sv;
	struct vibefs_kctl *out;
	int mib[CTL_MAXNAME];
	size_t miblen = CTL_MAXNAME, len = sizeof(*k);
	int error;

	if (!mount_sv(dir, &sv) && statvfs(dir, &sv) != 0) {
		snprintf(msg, msglen, "%s: %s", dir, strerror(errno));
		return errno;
	}
	if (sysctlnametomib("vfs.vibefs.ctl", mib, &miblen) != 0) {
		snprintf(msg, msglen, "the module has no control channel "
		    "(vfs.vibefs.ctl): it is older than vibefsctl");
		return ENOTSUP;
	}
	out = malloc(sizeof(*out));
	if (out == NULL) {
		snprintf(msg, msglen, "out of memory");
		return ENOMEM;
	}
	k->kc_fsid[0] = (uint32_t)sv.f_fsidx.__fsid_val[0];
	k->kc_fsid[1] = (uint32_t)sv.f_fsidx.__fsid_val[1];
	if (sysctl(mib, (u_int)miblen, out, &len, k, sizeof(*k)) != 0) {
		error = errno;
		snprintf(msg, msglen, "vfs.vibefs.ctl: %s", strerror(error));
		free(out);
		return error;
	}
	if (len != sizeof(*out)) {
		snprintf(msg, msglen, "vfs.vibefs.ctl: the module and "
		    "vibefsctl do not match");
		free(out);
		return EPROTO;
	}
	*k = *out;
	free(out);
	error = k->kc_error;
	if (error != 0)
		snprintf(msg, msglen, "%s", k->kc_msg[0] != 0 ? k->kc_msg :
		    strerror(error));
	return error;
}

static int
grow_kernel(const char *dir, char **add, unsigned nadd, int flags, int dry)
{
	struct vibefs_kctl *k;
	char msg[512], real[PATH_MAX];
	unsigned i;
	int error;

	if (nadd > VIBEFS_KCTL_PATHS)
		fail("too many disks");
	k = calloc(1, sizeof(*k));
	if (k == NULL)
		fail("out of memory");
	for (i = 0; i < nadd; i++) {
		if (realpath(add[i], real) == NULL)
			fail("%s: %s", add[i], strerror(errno));
		if (strlen(real) >= VIBEFS_KCTL_PATHLEN)
			fail("%s: the path is too long", add[i]);
		strlcpy(k->kc_path[i], real, sizeof(k->kc_path[i]));
	}
	/*
	 * The module refuses a disk that is mounted; one that overlaps a
	 * mounted one, or is under it as the file of a vnd(4) disk, is seen
	 * from here.
	 */
	for (i = 0; i < nadd; i++) {
		struct vibefs_dev *probe = NULL;

		error = vibefs_user_dev_open(add[i], 0, 0, &probe);
		if (error == EBUSY)
			fail("%s: %s", add[i], vibefs_user_open_error(error));
		if (error == 0)
			vibefs_dev_close(probe);
	}
	if ((flags & VIBEFS_GROW_UNCLEAN) != 0)
		fail("-U is for an unmounted file system");
	k->kc_verb = VIBEFS_KCTL_GROW;
	k->kc_flags = (uint32_t)(flags & (VIBEFS_GROW_DRYRUN |
	    VIBEFS_GROW_FORCE));
	k->kc_npaths = nadd;
	error = kctl_call(dir, k, msg, sizeof(msg));
	if (error != 0)
		fail("%s (errno %d)", msg, error);
	grow_print(&k->kc_grow, dry);
	free(k);
	return 0;
}
#else
static int
grow_kernel(const char *dir, char **add, unsigned nadd, int flags, int dry)
{
	(void)dir; (void)add; (void)nadd; (void)flags; (void)dry;
	fail("no kernel channel on this system");
	return 1;
}
#endif

static int
cmd_grow(int argc, char **argv)
{
	struct vibefs_dev *devs[MAX_DEVS], *nd[MAX_DEVS];
	struct vibefs_grow_args ga;
	struct vibefs_grow_result res;
	char *add[MAX_DEVS];
	const char *addc[MAX_DEVS];
	char msg[512], sock[PATH_MAX], real[PATH_MAX];
	const char *sockpath = NULL;
	unsigned nadd = 0, i, ndevs = 0, nnew = 0;
	uint32_t sector = 0;
	int ch, error, flags = 0, dry = 0;

	optind = 1;
	options_first(argc, argv, "NUa:fpS:s:");
	while ((ch = getopt(argc, argv, "NUa:fpS:s:")) != -1) {
		switch (ch) {
		case 'N':
			dry = 1;
			flags |= VIBEFS_GROW_DRYRUN;
			break;
		case 'U':
			flags |= VIBEFS_GROW_UNCLEAN;
			break;
		case 'a':
			if (nadd == MAX_DEVS)
				fail("too many disks");
			add[nadd++] = optarg;
			break;
		case 'f':
			flags |= VIBEFS_GROW_FORCE;
			break;
		case 'p':
			script = 1;
			break;
		case 'S':
			if (parse_sector(optarg, &sector) != 0)
				usage();
			break;
		case 's':
			sockpath = optarg;
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;
	memset(devs, 0, sizeof(devs));
	memset(nd, 0, sizeof(nd));

	if (sockpath != NULL || (argc == 1 && is_dir(argv[0]))) {
		/* Mounted: the daemon grows it. */
		struct vibefs_ctl_info ci;
		char u[VIBEFS_UUID_TEXT_LEN + 1];

		if ((flags & VIBEFS_GROW_UNCLEAN) != 0)
			fail("-U is for an unmounted file system");
		if (sockpath != NULL && argc != 0)
			fail("with -s, no target is given");
		if (sockpath == NULL && chan_kernel(argv[0], sock, sizeof(sock)))
			return grow_kernel(argv[0], add, nadd, flags, dry);
		if (sockpath == NULL) {
			error = vibefs_ctlsock_path(argv[0], 0, sock,
			    sizeof(sock));
			if (error != 0)
				fail("%s: no control socket (%s); was it "
				    "mounted by this user with mount_vibefs? "
				    "else name it with -s", argv[0],
				    strerror(error));
			sockpath = sock;
		}
		for (i = 0; i < nadd; i++) {
			/* The daemon has another working directory. */
			if (realpath(add[i], real) == NULL)
				fail("%s: %s", add[i], strerror(errno));
			addc[i] = strdup(real);
			if (addc[i] == NULL)
				fail("out of memory");
		}
		(void)signal(SIGPIPE, SIG_IGN);
		error = vibefs_ctlsock_info(sockpath, &ci, msg, sizeof(msg));
		if (error != 0)
			fail("%s", msg);
		if (ci.ci_rdonly)
			fail("%s is mounted read-only", ci.ci_name);
		if (!script) {
			uuid_text(&ci.ci_fs_uuid, u);
			printf("%s  %s  mounted, %u regions on %u disks\n",
			    ci.ci_name, u, ci.ci_nregions, ci.ci_ndisks);
		}
		error = vibefs_ctlsock_grow(sockpath, addc, nadd, flags &
		    (VIBEFS_GROW_DRYRUN | VIBEFS_GROW_FORCE), &res, msg,
		    sizeof(msg));
		for (i = 0; i < nadd; i++)
			free((void *)addc[i]);
		if (error != 0)
			fail("%s (errno %d)", msg, error);
		grow_print(&res, dry);
		return 0;
	}

	/* Unmounted: the disks of the file system, and the ones to add. */
	if (argc == 0)
		usage();
	if ((unsigned)argc + nadd > MAX_DEVS)
		fail("too many disks");
	ndevs = (unsigned)argc;
	nnew = nadd;
	/* The same disk as a member and as a new one would be wiped. */
	for (i = 0; i < nnew; i++) {
		unsigned j;
		struct stat a, b;

		for (j = 0; j < ndevs; j++)
			if (stat(add[i], &a) == 0 && stat(argv[j], &b) == 0 &&
			    ((S_ISREG(a.st_mode) && a.st_dev == b.st_dev &&
			    a.st_ino == b.st_ino) || (!S_ISREG(a.st_mode) &&
			    !S_ISREG(b.st_mode) && a.st_rdev == b.st_rdev)))
				fail("%s is named as a disk of the file system "
				    "and as one to add", add[i]);
	}
	open_all(argv, ndevs, 0, sector, devs);
	open_all(add, nnew, 0, sector, nd);
	memset(&ga, 0, sizeof(ga));
	ga.ga_new = nd;
	ga.ga_nnew = nnew;
	ga.ga_flags = flags;
	error = vibefs_grow_offline(devs, ndevs, &ga, &res, msg, sizeof(msg));
	close_all(devs, ndevs);
	close_all(nd, nnew);
	if (error != 0)
		fail("%s (errno %d)", msg, error);
	grow_print(&res, dry);
	return 0;
}

/* ------------------------------------------------------------------ */
/* remove */

static void
remove_print(const struct vibefs_remove_result *r, int dry)
{
	char sz[32];

	if (script) {
		printf("%s\tregions_moved=%u\tregions_copied=%u\tregions_retired=%u\t"
		    "crit_moved=%u\tbytes=%llu\twiped=%d\n", dry ? "plan" : "removed",
		    r->rr_regions_moved, r->rr_regions_copied,
		    r->rr_regions_retired, r->rr_crit_moved,
		    (unsigned long long)r->rr_bytes, r->rr_wiped);
		return;
	}
	human(r->rr_bytes, sz, sizeof(sz));
	if (dry)
		printf("plan (nothing written): %u region%s with data would move "
		    "to the place of empty ones; %u would be given up\n",
		    r->rr_regions_moved, r->rr_regions_moved == 1 ? "" : "s",
		    r->rr_regions_retired);
	else
		printf("removed: %u region%s moved (%s copied), %u given up%s%s\n",
		    r->rr_regions_copied, r->rr_regions_copied == 1 ? "" : "s",
		    sz, r->rr_regions_retired, r->rr_crit_moved ?
		    "; the second copy of the critical metadata moved" : "",
		    r->rr_wiped ? "; the disk was erased" : "");
}

/* The channel to a mounted file system: the module, or a daemon. */
struct rmchan {
	const char	*rc_dir;	/* the mount point, for the module */
	const char	*rc_sock;	/* else the socket of the daemon */
};

#ifdef __NetBSD__
/* One removal request of the module; the answer is in *k. */
static int
rm_kctl(const struct rmchan *c, struct vibefs_kctl *k, uint32_t verb,
    char *msg, size_t msglen)
{
	k->kc_verb = verb;
	return kctl_call(c->rc_dir, k, msg, msglen);
}
#endif

/*
 * The plan (dry, in *res) or the start (its number in *idp) of the removal
 * of disk what.
 */
static int
rm_request(const struct rmchan *c, const char *what, int dry,
    struct vibefs_remove_result *res, uint32_t *idp, char *msg, size_t msglen)
{
#ifdef __NetBSD__
	if (c->rc_dir != NULL) {
		struct vibefs_kctl *k;
		int error;

		if (strlen(what) >= VIBEFS_KCTL_PATHLEN)
			fail("%s: the path is too long", what);
		k = calloc(1, sizeof(*k));
		if (k == NULL)
			fail("out of memory");
		strlcpy(k->kc_path[0], what, sizeof(k->kc_path[0]));
		k->kc_flags = dry ? VIBEFS_REMOVE_DRYRUN : 0;
		error = rm_kctl(c, k, VIBEFS_KCTL_REMOVE, msg, msglen);
		if (error == 0 && dry)
			*res = k->kc_remove;
		else if (error == 0)
			*idp = k->kc_rmstat.rs_id;
		free(k);
		return error;
	}
#endif
	if (dry)
		return vibefs_ctlsock_remove(c->rc_sock, what,
		    VIBEFS_REMOVE_DRYRUN, res, msg, msglen);
	return vibefs_ctlsock_remove_start(c->rc_sock, what, idp, msg, msglen);
}

static void
rm_status(const struct rmchan *c, struct vibefs_remove_status *rs)
{
	char msg[512];
	int error;

#ifdef __NetBSD__
	if (c->rc_dir != NULL) {
		struct vibefs_kctl *k = calloc(1, sizeof(*k));

		if (k == NULL)
			fail("out of memory");
		error = rm_kctl(c, k, VIBEFS_KCTL_REMSTAT, msg, sizeof(msg));
		if (error != 0)
			fail("%s (errno %d)", msg, error);
		*rs = k->kc_rmstat;
		rs->rs_name[sizeof(rs->rs_name) - 1] = '\0';
		rs->rs_msg[sizeof(rs->rs_msg) - 1] = '\0';
		free(k);
		return;
	}
#endif
	error = vibefs_ctlsock_remove_status(c->rc_sock, rs, msg, sizeof(msg));
	if (error != 0)
		fail("%s (errno %d)", msg, error);
}

static void
rm_cancel(const struct rmchan *c)
{
	char msg[512];
	int error;

#ifdef __NetBSD__
	if (c->rc_dir != NULL) {
		struct vibefs_kctl *k = calloc(1, sizeof(*k));

		if (k == NULL)
			fail("out of memory");
		error = rm_kctl(c, k, VIBEFS_KCTL_REMCANCEL, msg, sizeof(msg));
		if (error != 0)
			fail("%s (errno %d)", msg, error);
		free(k);
		return;
	}
#endif
	error = vibefs_ctlsock_remove_cancel(c->rc_sock, msg, sizeof(msg));
	if (error != 0)
		fail("%s (errno %d)", msg, error);
}

/* The status of a removal, on one line (script: tab separated fields). */
static void
status_print(const struct vibefs_remove_status *rs)
{
	static const char *const state[] = { "none", "running", "done",
	    "cancelled", "failed" };
	static const char *const phase[] = { "planning", "files", "regions",
	    "finishing" };
	static const char *const words[] = { "planning", "moving files",
	    "copying regions", "finishing" };
	uint64_t left = 0, speed = 0;
	uint32_t st = rs->rs_state <= VIBEFS_RM_FAILED ? rs->rs_state : 0;
	uint32_t ph = rs->rs_phase <= VIBEFS_RMP_FINISH ? rs->rs_phase : 0;
	char done[32], rest[32], rate[32];

	if (st == VIBEFS_RM_RUNNING && rs->rs_total > rs->rs_copied)
		left = rs->rs_total - rs->rs_copied;
	if (rs->rs_elapsed_ms != 0)
		speed = (uint64_t)((double)rs->rs_copied * 1000.0 /
		    (double)rs->rs_elapsed_ms);
	if (script) {
		printf("removal\tstate=%s\tphase=%s\tdisk=%u\tname=%s\t"
		    "copied=%llu\ttotal=%llu\tleft=%llu\tbytes_per_sec=%llu\t"
		    "error=%d\n",
		    st == VIBEFS_RM_RUNNING && rs->rs_cancelling ?
		    "cancelling" : state[st], phase[ph], rs->rs_disk,
		    rs->rs_name, (unsigned long long)rs->rs_copied,
		    (unsigned long long)rs->rs_total, (unsigned long long)left,
		    (unsigned long long)speed, (int)rs->rs_error);
		return;
	}
	switch (st) {
	case VIBEFS_RM_NONE:
		printf("no disk was removed since the file system was "
		    "mounted\n");
		break;
	case VIBEFS_RM_RUNNING:
		printf("removing disk %u (%s): ", rs->rs_disk, rs->rs_name);
		if (rs->rs_cancelling)
			printf("cancelling\n");
		else if (ph == VIBEFS_RMP_PLAN)
			printf("planning\n");
		else {
			human(rs->rs_copied, done, sizeof(done));
			human(left, rest, sizeof(rest));
			human(speed, rate, sizeof(rate));
			printf("%s; %s copied, about %s left, %s/s\n",
			    words[ph], done, rest, rate);
		}
		break;
	case VIBEFS_RM_DONE:
		remove_print(&rs->rs_res, 0);
		break;
	case VIBEFS_RM_CANCELLED:
		printf("the removal of disk %u (%s) was cancelled: the disk "
		    "is still in use by the file system\n", rs->rs_disk,
		    rs->rs_name);
		break;
	default:
		printf("the removal of disk %u (%s) failed: %s (errno %d)\n",
		    rs->rs_disk, rs->rs_name, rs->rs_msg, (int)rs->rs_error);
		break;
	}
}

/*
 * Polls until removal id is over, or, with plan_only, until its plan is
 * accepted. The kernel and the daemon never wait for a client: it asks.
 */
static void
rm_poll(const struct rmchan *c, uint32_t id, int plan_only,
    struct vibefs_remove_status *rs)
{
	unsigned ms = 10;
	struct timespec ts;

	for (;;) {
		rm_status(c, rs);
		if (rs->rs_id != id)
			fail("another removal was started meanwhile: see "
			    "\"" PROG " remove -q\"");
		if (rs->rs_state != VIBEFS_RM_RUNNING ||
		    (plan_only && rs->rs_phase != VIBEFS_RMP_PLAN))
			return;
		ts.tv_sec = ms / 1000;
		ts.tv_nsec = (long)(ms % 1000) * 1000000L;
		(void)nanosleep(&ts, NULL);
		ms = ms * 2 > 1000 ? 1000 : ms * 2;
	}
}

/* The end of a removal somebody waited for: 0 only if the disk is out. */
static int
rm_report(const struct vibefs_remove_status *rs)
{
	if (rs->rs_state == VIBEFS_RM_DONE) {
		remove_print(&rs->rs_res, 0);
		return 0;
	}
	if (rs->rs_state == VIBEFS_RM_FAILED)
		fail("%s (errno %d)", rs->rs_msg, (int)rs->rs_error);
	status_print(rs);
	return 1;
}

/* remove [-Npw] disk, -q (status) or -c (cancel), of a mounted one. */
static int
remove_mounted(const struct rmchan *c, const char *mnt, const char *what,
    int dry, int query, int cancel, int wait)
{
	struct vibefs_remove_status rs;
	struct vibefs_remove_result res;
	char msg[512], sz[32];
	uint32_t id = 0;
	int error;

	if (query) {
		rm_status(c, &rs);
		if (wait && rs.rs_state == VIBEFS_RM_RUNNING) {
			rm_poll(c, rs.rs_id, 0, &rs);
			return rm_report(&rs);
		}
		status_print(&rs);
		return wait && rs.rs_state != VIBEFS_RM_DONE;
	}
	if (cancel) {
		rm_status(c, &rs);
		id = rs.rs_id;
		rm_cancel(c);
		if (!wait) {
			if (!script)
				printf("cancelling the removal of disk %u "
				    "(%s)\n", rs.rs_disk, rs.rs_name);
			return 0;
		}
		rm_poll(c, id, 0, &rs);
		status_print(&rs);
		return rs.rs_state != VIBEFS_RM_CANCELLED;
	}
	error = rm_request(c, what, dry, &res, &id, msg, sizeof(msg));
	if (error != 0)
		fail("%s (errno %d)", msg, error);
	if (dry) {
		remove_print(&res, 1);
		return 0;
	}
	/* Without -w, long enough to tell a removal that is refused. */
	rm_poll(c, id, !wait, &rs);
	if (rs.rs_state != VIBEFS_RM_RUNNING)
		return rm_report(&rs);
	if (script) {
		status_print(&rs);
		return 0;
	}
	human(rs.rs_total, sz, sizeof(sz));
	printf("removal of disk %u (%s) started: about %s to move\n",
	    rs.rs_disk, rs.rs_name, sz);
	if (mnt != NULL)
		printf("see it with \"" PROG " remove -q %s\"; stop it with "
		    "\"" PROG " remove -c %s\"\n", mnt, mnt);
	else
		printf("see it with \"" PROG " remove -q -s %s\"; stop it "
		    "with \"" PROG " remove -c -s %s\"\n", c->rc_sock,
		    c->rc_sock);
	return 0;
}

static int
cmd_remove(int argc, char **argv)
{
	struct vibefs_dev *devs[MAX_DEVS];
	struct vibefs_remove_result res;
	struct rmchan chan;
	char msg[512], sock[PATH_MAX], real[PATH_MAX];
	const char *sockpath = NULL, *victim = NULL;
	unsigned i, ndevs;
	uint32_t sector = 0;
	int ch, error, dry = 0, query = 0, cancel = 0, wait = 0;

	optind = 1;
	options_first(argc, argv, "Ncpqr:S:s:w");
	while ((ch = getopt(argc, argv, "Ncpqr:S:s:w")) != -1) {
		switch (ch) {
		case 'N':
			dry = 1;
			break;
		case 'c':
			cancel = 1;
			break;
		case 'p':
			script = 1;
			break;
		case 'q':
			query = 1;
			break;
		case 'r':
			victim = optarg;
			break;
		case 'S':
			if (parse_sector(optarg, &sector) != 0)
				usage();
			break;
		case 's':
			sockpath = optarg;
			break;
		case 'w':
			wait = 1;
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;
	if (query + cancel + dry > 1 || ((query || cancel) && victim != NULL))
		usage();

	if (victim == NULL) {
		/* Mounted: [MOUNTPOINT] [disk]; the module or daemon does it. */
		const char *mnt = NULL, *what = NULL;
		int nargs = !(query || cancel) + (sockpath == NULL);

		if (argc != nargs)
			usage();
		memset(&chan, 0, sizeof(chan));
		if (sockpath == NULL)
			mnt = argv[0];
		if (!query && !cancel) {
			what = argv[argc - 1];
			if (what[0] != '#') {
				if (realpath(what, real) == NULL)
					fail("%s: %s", what, strerror(errno));
				what = real;
			}
		}
		if (sockpath == NULL && chan_kernel(mnt, sock, sizeof(sock)))
			chan.rc_dir = mnt;
		else if (sockpath == NULL) {
			error = vibefs_ctlsock_path(mnt, 0, sock, sizeof(sock));
			if (error != 0)
				fail("%s: no control socket (%s); was it mounted "
				    "by this user with mount_vibefs? else name it "
				    "with -s", mnt, strerror(error));
			chan.rc_sock = sock;
		} else
			chan.rc_sock = sockpath;
		(void)signal(SIGPIPE, SIG_IGN);
		return remove_mounted(&chan, mnt, what, dry, query, cancel,
		    wait);
	}

	/* Unmounted: every disk, and the one to take out among them. */
	if (argc == 0)
		usage();
	if ((unsigned)argc > MAX_DEVS)
		fail("too many disks");
	ndevs = (unsigned)argc;
	memset(devs, 0, sizeof(devs));
	open_all(argv, ndevs, 0, sector, devs);
	for (i = 0; i < ndevs; i++) {
		struct stat a, b;

		if (stat(victim, &a) == 0 && stat(argv[i], &b) == 0 &&
		    ((S_ISREG(a.st_mode) && a.st_dev == b.st_dev &&
		    a.st_ino == b.st_ino) || (!S_ISREG(a.st_mode) &&
		    !S_ISREG(b.st_mode) && a.st_rdev == b.st_rdev)))
			break;
	}
	if (i == ndevs)
		fail("%s is not among the disks given", victim);
	error = vibefs_remove_offline(devs, ndevs, devs[i], dry ?
	    VIBEFS_REMOVE_DRYRUN : 0, &res, msg, sizeof(msg));
	close_all(devs, ndevs);
	if (error != 0)
		fail("%s (errno %d)", msg, error);
	remove_print(&res, dry);
	return 0;
}

/* ------------------------------------------------------------------ */
/* recreate */

static int
cmd_recreate(int argc, char **argv)
{
	struct vibefs_dev *devs[MAX_DEVS];
	struct vibefs_recreate_args ra;
	struct vibefs_recreate_result rr;
	char msg[512], u1[VIBEFS_UUID_TEXT_LEN + 1], u2[VIBEFS_UUID_TEXT_LEN + 1];
	uint32_t sector = 0;
	int ch, error, flags = 0;
	const char *name = NULL;

	optind = 1;
	options_first(argc, argv, "Nfn:pS:");
	while ((ch = getopt(argc, argv, "Nfn:pS:")) != -1) {
		switch (ch) {
		case 'N':
			flags |= VIBEFS_RECREATE_DRYRUN;
			break;
		case 'f':
			flags |= VIBEFS_RECREATE_FORCE;
			break;
		case 'n':
			name = optarg;
			break;
		case 'p':
			script = 1;
			break;
		case 'S':
			if (parse_sector(optarg, &sector) != 0)
				usage();
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;
	if (argc == 0)
		usage();
	if (argc > MAX_DEVS)
		fail("too many disks");
	memset(devs, 0, sizeof(devs));
	open_all(argv, (unsigned)argc, (flags & VIBEFS_RECREATE_DRYRUN) ?
	    VIBEFS_USER_RDONLY : 0, sector, devs);
	memset(&ra, 0, sizeof(ra));
	ra.ra_name = name;
	ra.ra_flags = flags;
	error = vibefs_recreate(devs, (unsigned)argc, &ra, &rr, msg,
	    sizeof(msg));
	close_all(devs, (unsigned)argc);
	if (error != 0)
		fail("%s (errno %d)", msg[0] != '\0' ? msg : strerror(error),
		    error);
	uuid_text(&rr.rr_old_uuid, u1);
	uuid_text(&rr.rr_fs_uuid, u2);
	if (script)
		printf("%s\told_uuid=%s\tfs_uuid=%s\tresumed=%u\tdisks=%u\n",
		    (flags & VIBEFS_RECREATE_DRYRUN) ? "plan" : "recreated",
		    u1, u2, rr.rr_resumed, rr.rr_ndisks);
	else
		printf("%s: %u disks, %s -> %s%s\n",
		    (flags & VIBEFS_RECREATE_DRYRUN) ? "plan (nothing "
		    "written)" : "recreated", rr.rr_ndisks, u1, u2,
		    rr.rr_resumed ? " (an interrupted recreate, finished)" : "");
	return 0;
}

/* ------------------------------------------------------------------ */
/* usage */

/*
 * The device a mounted file system was mounted from, by its mount point:
 * the first disk, which names the others through its label. Returns 0 and
 * the raw (character) name where there is one, or -1 with msg.
 */
#ifdef __linux__
static int
mounted_from(const char *dir, char *out, size_t n, char *msg, size_t mlen)
{
	FILE *f;
	char line[8192], real[PATH_MAX], mp[PATH_MAX], src[PATH_MAX];
	char *dash;
	int found = 0;

	if (realpath(dir, real) == NULL) {
		snprintf(msg, mlen, "%s: %s", dir, strerror(errno));
		return -1;
	}
	f = fopen("/proc/self/mountinfo", "r");
	if (f == NULL) {
		snprintf(msg, mlen, "/proc/self/mountinfo: %s",
		    strerror(errno));
		return -1;
	}
	/* The last entry for a mount point is the one that shows. */
	while (fgets(line, sizeof(line), f) != NULL) {
		if (sscanf(line, "%*s %*s %*s %*s %4095s", mp) != 1 ||
		    strcmp(mp, real) != 0)
			continue;
		dash = strstr(line, " - ");
		if (dash == NULL || sscanf(dash + 3, "%*s %4095s", src) != 1)
			continue;
		snprintf(out, n, "%s", src);
		found = 1;
	}
	fclose(f);
	if (!found) {
		snprintf(msg, mlen, "%s is not a mount point", dir);
		return -1;
	}
	if (out[0] != '/') {
		snprintf(msg, mlen, "%.40s: mounted from \"%.80s\", which is not a device or an image: name the disks", dir, out);
		return -1;
	}
	return 0;
}
#else
static int
mounted_from(const char *dir, char *out, size_t n, char *msg, size_t mlen)
{
	struct statvfs sv;

	if (statvfs(dir, &sv) != 0) {
		snprintf(msg, mlen, "%s: %s", dir, strerror(errno));
		return -1;
	}
	if (strcmp(sv.f_fstypename, "vibefs") != 0) {
		snprintf(msg, mlen, "%s is not a Vibe FS mount (it is %s)", dir,
		    sv.f_fstypename);
		return -1;
	}
	/* /dev/ld1d -> /dev/rld1d */
	if (strncmp(sv.f_mntfromname, "/dev/", 5) == 0 &&
	    sv.f_mntfromname[5] != 'r')
		snprintf(out, n, "/dev/r%.*s", 1000, sv.f_mntfromname + 5);
	else
		snprintf(out, n, "%.*s", 1000, sv.f_mntfromname);
	return 0;
}

/* The disks of the machine, as /dev/rNAMEp for every partition letter. */
static void
enumerate_bsd(char ***listp, unsigned *np)
{
	char names[1024], path[PATH_MAX], **list;
	size_t len = sizeof(names);
	char *save = NULL, *name;
	int mib[2] = { CTL_HW, HW_DISKNAMES }, c;
	unsigned n = 0;

	list = calloc(MAX_DEVS, sizeof(*list));
	if (list == NULL)
		fail("out of memory");
	if (sysctl(mib, 2, names, &len, NULL, 0) == 0) {
		names[sizeof(names) - 1] = '\0';
		for (name = strtok_r(names, " ", &save); name != NULL;
		    name = strtok_r(NULL, " ", &save)) {
			if (strncmp(name, "cd", 2) == 0 ||
			    strncmp(name, "fd", 2) == 0)
				continue;
			if (strncmp(name, "dk", 2) == 0) {
				snprintf(path, sizeof(path), "/dev/r%s", name);
				if (n < MAX_DEVS - 1)
					list[n++] = strdup(path);
				continue;
			}
			for (c = 'a'; c <= 'p'; c++) {
				snprintf(path, sizeof(path), "/dev/r%s%c",
				    name, c);
				if (n < MAX_DEVS - 1)
					list[n++] = strdup(path);
			}
		}
	}
	*listp = list;
	*np = n;
}
#endif

/*
 * The disks of the file system mounted at dir: the device it was mounted
 * from, then the scan of every disk of the machine for the ones of the
 * same file system. Fills names (malloc'ed) and returns how many.
 */
/*
 * The disks of the file system that disk first belongs to: its label names
 * the members (by identity, not by path), so the other disks are found by
 * the scan of the machine. A file system whose label says it has one disk
 * (or whose members are all in first) needs no scan. what names the thing
 * the user gave, for the messages.
 */
static unsigned
disks_of_first(const char *first, const char *what, char ***namesp)
{
	struct vibefs_dev **devs;
	struct vibefs_scan sc;
	char **cand = NULL, **names;
	unsigned ncand = 0, n, i, set, nm = 0, nopened = 1;
	int error;

	{
		struct vibefs_dev *d0 = NULL;

		error = vibefs_user_dev_open(first, VIBEFS_USER_RDONLY, 0, &d0);
		if (error != 0)
			fail("%s: %s", first, strerror(error));
		error = vibefs_scan(&d0, 1, &sc);
		if (error != 0)
			fail("scan: %s", strerror(error));
		if (sc.sc_disks[0].sd_err != 0 || sc.sc_disks[0].sd_set == UINT_MAX)
			fail("%s: not a Vibe FS disk", first);
		set = sc.sc_disks[0].sd_set;
		if (sc.sc_sets[set].ss_present >= sc.sc_sets[set].ss_nmembers) {
			vibefs_scan_free(&sc);
			close_all(&d0, 1);
			names = calloc(2, sizeof(*names));
			if (names == NULL || (names[0] = strdup(first)) == NULL)
				fail("out of memory");
			*namesp = names;
			return 1;
		}
		vibefs_scan_free(&sc);
		close_all(&d0, 1);
	}
#ifdef __linux__
	enumerate(&cand, &ncand);
#else
	enumerate_bsd(&cand, &ncand);
#endif
	/* The device it was mounted from stays at index 0. */
	devs = calloc(ncand + 2, sizeof(*devs));
	names = calloc(ncand + 2, sizeof(*names));
	if (devs == NULL || names == NULL)
		fail("out of memory");
	error = vibefs_user_dev_open(first, VIBEFS_USER_RDONLY, 0, &devs[0]);
	if (error != 0)
		fail("%s: %s", first, strerror(error));
	names[0] = strdup(first);
	for (i = 0; i < ncand; i++) {
		if (cand[i] == NULL || strcmp(cand[i], first) == 0 ||
		    vibefs_user_dev_open(cand[i], VIBEFS_USER_RDONLY, 0,
		    &devs[nopened]) != 0)
			continue;
		names[nopened++] = cand[i];
	}
	n = nopened;
	error = vibefs_scan(devs, n, &sc);
	if (error != 0)
		fail("scan: %s", strerror(error));
	if (sc.sc_disks[0].sd_err != 0 || sc.sc_disks[0].sd_set == UINT_MAX)
		fail("%s: not a Vibe FS disk", first);
	set = sc.sc_disks[0].sd_set;
	for (i = 0; i < n; i++)
		if (sc.sc_disks[i].sd_err == 0 && sc.sc_disks[i].sd_set == set &&
		    !sc.sc_disks[i].sd_removed)
			names[nm++] = names[i];
	if (sc.sc_sets[set].ss_present < sc.sc_sets[set].ss_nmembers)
		fail("%s: %u of %u disks found; name the disks", what,
		    (unsigned)sc.sc_sets[set].ss_present,
		    (unsigned)sc.sc_sets[set].ss_nmembers);
	vibefs_scan_free(&sc);
	close_all(devs, n);
	free(devs);
	free(cand);
	*namesp = names;
	return nm;
}

/* The disks of the file system mounted at dir (the device it came from). */
static unsigned
disks_of_mount(const char *dir, char ***namesp)
{
	char first[PATH_MAX], msg[256];

	if (mounted_from(dir, first, sizeof(first), msg, sizeof(msg)) != 0)
		fail("%s", msg);
	return disks_of_first(first, dir, namesp);
}

/*
 * What the kernel (or the daemon of the mount) counts, the numbers df
 * shows: through the control socket of the daemon (every system with
 * mount_vibefs as a daemon), and through vfs.vibefs.usage of the module
 * (NetBSD native mount). Returns 0, ENOTSUP when this mount has no such
 * channel (the caller then reads the disks), or the error of the channel.
 */
static int
usage_kernel(const char *dir, const char *sockpath, struct vibefs_vusage *u,
    char *msg, size_t msglen)
{
	char sock[PATH_MAX];
	int error;

	(void)signal(SIGPIPE, SIG_IGN);
	if (sockpath == NULL) {
		error = vibefs_ctlsock_path(dir, 0, sock, sizeof(sock));
		if (error == 0) {
			struct stat st;

			if (stat(sock, &st) == 0)
				sockpath = sock;
		}
	}
	if (sockpath != NULL)
		return vibefs_ctlsock_usage(sockpath, u, msg, msglen);
#ifdef __NetBSD__
	{
		struct statvfs sv;
		int mib[CTL_MAXNAME];
		size_t miblen = CTL_MAXNAME, len = sizeof(*u);

		if (statvfs(dir, &sv) != 0 ||
		    strcmp(sv.f_fstypename, "vibefs") != 0 ||
		    sysctlnametomib("vfs.vibefs.usage", mib, &miblen) != 0)
			return ENOTSUP;
		if (sysctl(mib, (u_int)miblen, u, &len, &sv.f_fsidx,
		    sizeof(sv.f_fsidx)) != 0) {
			error = errno;
			snprintf(msg, msglen, "vfs.vibefs.usage: %s",
			    strerror(error));
			return error == ENOENT ? ENOTSUP : error;
		}
		if (len != sizeof(*u) || u->u_ndisks > VIBEFS_VUSAGE_DISKS) {
			snprintf(msg, msglen, "vfs.vibefs.usage: the module "
			    "and vibefsctl do not match");
			return EPROTO;
		}
		return 0;
	}
#else
	(void)msg;
	(void)msglen;
	return ENOTSUP;
#endif
}

/* The percentage df gives: used of what can be used, rounded up. */
static unsigned long long
pct(uint64_t used, uint64_t avail)
{
	uint64_t t = used + avail;

	return t == 0 ? 0ULL : (unsigned long long)((used * 100 + t - 1) / t);
}

static void
usage_print(const struct vibefs_vusage *u, const uint32_t *skipped)
{
	unsigned i;
	char t[32], us[32], f[32];
	uint64_t used;

	for (i = 0; i < u->u_ndisks; i++) {
		const struct vibefs_vusage_disk *d = &u->u_disk[i];
		uint32_t sk = skipped != NULL ? skipped[i] : 0;

		used = d->ud_total - d->ud_free;
		if (script) {
			printf("disk\t%u\t%s\t%u\t%llu\t%llu\t%llu\t%u\n", i,
			    d->ud_name, d->ud_regions,
			    (unsigned long long)d->ud_total * VIBEFS_META_SIZE,
			    (unsigned long long)used * VIBEFS_META_SIZE,
			    (unsigned long long)d->ud_avail * VIBEFS_META_SIZE,
			    sk);
			continue;
		}
		human(d->ud_total * VIBEFS_META_SIZE, t, sizeof(t));
		human(used * VIBEFS_META_SIZE, us, sizeof(us));
		human(d->ud_avail * VIBEFS_META_SIZE, f, sizeof(f));
		printf("disk %u  %s  %u regions  %s: %s used (%llu%%), %s "
		    "available\n", i, d->ud_name, d->ud_regions, t, us,
		    pct(used, d->ud_avail), f);
		if (sk != 0)
			printf("       %u region%s could not be read now (being written) and %s left out\n", sk, sk == 1 ? "" : "s", sk == 1 ? "is" : "are");
	}
	used = u->u_total - u->u_free;
	if (script)
		printf("total\t%llu\t%llu\t%llu\n",
		    (unsigned long long)u->u_total * VIBEFS_META_SIZE,
		    (unsigned long long)used * VIBEFS_META_SIZE,
		    (unsigned long long)u->u_avail * VIBEFS_META_SIZE);
	else {
		human(u->u_total * VIBEFS_META_SIZE, t, sizeof(t));
		human(used * VIBEFS_META_SIZE, us, sizeof(us));
		human(u->u_avail * VIBEFS_META_SIZE, f, sizeof(f));
		printf("total  %s: %s used (%llu%%), %s available\n", t, us,
		    pct(used, u->u_avail), f);
	}
}

/*
 * vibefsctl usage mountpoint | disk ...
 * A mounted file system is asked: the numbers are those of df. The disks
 * are read when the file system is not mounted (exact), or when a mount has
 * no channel (a puffs mount of NetBSD): then the numbers are those of the
 * headers of the last sync.
 */
static int
cmd_usage(int argc, char **argv)
{
	struct vibefs_dev *devs[MAX_DEVS];
	struct vibefs_fs *fs = NULL;
	struct vibefs_region_img ri;
	struct vibefs_vusage *u;
	uint32_t skipped[MAX_DEVS];
	const char *sockpath = NULL;
	uint32_t sector = 0;
	char msg[256];
	uint32_t r;
	char **owned = NULL;
	int c, error, chk, try;

	optind = 1;
	options_first(argc, argv, "ps:S:");
	while ((c = getopt(argc, argv, "ps:S:")) != -1) {
		switch (c) {
		case 'p':
			script = 1;
			break;
		case 's':
			sockpath = optarg;
			break;
		case 'S':
			if (parse_sector(optarg, &sector) != 0)
				usage();
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;
	u = calloc(1, sizeof(*u));
	if (u == NULL)
		fail("out of memory");
	memset(skipped, 0, sizeof(skipped));
	if (sockpath != NULL && argc > 1)
		usage();
	if (sockpath != NULL || (argc == 1 && is_dir(argv[0]))) {
		error = usage_kernel(argc == 1 ? argv[0] : ".", sockpath, u,
		    msg, sizeof(msg));
		if (error == 0) {
			usage_print(u, NULL);
			free(u);
			return 0;
		}
		if (error != ENOTSUP)
			fail("%s (errno %d)", msg, error);
	}
	if (argc == 0)
		usage();
	/* A mount point with no channel: its disks are found by the labels. */
	if (argc == 1 && is_dir(argv[0])) {
		char **names;

		argc = (int)disks_of_mount(argv[0], &names);
		argv = names;
		owned = names;
	}
	/* One disk of several: its label lists the members; the rest are found. */
	else if (argc == 1) {
		char **names;

		argc = (int)disks_of_first(argv[0], argv[0], &names);
		argv = names;
		owned = names;
	}
	if ((unsigned)argc > MAX_DEVS)
		fail("too many disks");
	memset(devs, 0, sizeof(devs));
	open_all(argv, (unsigned)argc, VIBEFS_USER_RDONLY, sector, devs);
	error = vibefs_fs_open(devs, (unsigned)argc, &fs, msg, sizeof(msg));
	if (error != 0)
		fail("%s", msg);
	if (fs->fs_ndisks > VIBEFS_VUSAGE_DISKS)
		fail("too many disks");
	u->u_ndisks = fs->fs_ndisks;
	for (c = 0; c < (int)fs->fs_ndisks; c++)
		snprintf(u->u_disk[c].ud_name, sizeof(u->u_disk[c].ud_name),
		    "%s", fs->fs_disks[c].fd_dev != NULL ?
		    fs->fs_disks[c].fd_dev->dv_name : "(missing)");
	for (r = 0; r < fs->fs_nregions; r++) {
		const struct vibefs_rmap_entry *e = &fs->fs_rmap[r];
		const struct vibefs_fs_disk *fd;
		uint32_t d = vibefs_le32_get(&e->rm_dev);

		if (e->rm_state != VIBEFS_REGION_ACTIVE)
			continue;
		if (d >= fs->fs_ndisks)
			fail("region %u is on a disk that is not there", r);
		fd = &fs->fs_disks[d];
		/*
		 * A mounted file system writes the headers while we read them:
		 * a torn one fails its checksum. Look again; if it stays
		 * unreadable the region is left out and said.
		 */
		for (try = 0; try < 20; try++) {
			error = vibefs_region_img_read(&ri, fd->fd_dev,
			    fd->fd_part_off + vibefs_le64_get(&e->rm_pos) *
			    VIBEFS_META_SIZE, r, fs->fs_full, &fs->fs_meta, &chk);
			if (error == 0 && chk == VIBEFS_CHK_OK)
				break;
			if (error == 0)
				vibefs_region_img_free(&ri);
			usleep(50000);
		}
		if (try == 20) {
			skipped[d]++;
			continue;
		}
		u->u_disk[d].ud_regions++;
		u->u_disk[d].ud_total += vibefs_le32_get(&e->rm_size);
		u->u_disk[d].ud_free += vibefs_le32_get(&ri.ri_hdr->rh_free_blocks);
		vibefs_region_img_free(&ri);
	}
	for (c = 0; c < (int)u->u_ndisks; c++) {
		u->u_total += u->u_disk[c].ud_total;
		u->u_free += u->u_disk[c].ud_free;
	}
	/* The same reserve a mount keeps: it is not available either. */
	vibefs_usage_split(u, vibefs_alloc_reserve_for(u->u_total));
	usage_print(u, skipped);
	free(u);
	vibefs_fs_close(fs);
	close_all(devs, (unsigned)argc);
	if (owned != NULL) {
		free(owned[0]);
		free(owned);
	}
	return 0;
}

#ifdef __NetBSD__
static int
freeze_kernel(const char *dir, int thaw, const char *text, unsigned seconds,
    char *msg, size_t msglen)
{
	struct vibefs_kctl *k;
	int error;

	k = calloc(1, sizeof(*k));
	if (k == NULL)
		fail("out of memory");
	k->kc_verb = thaw ? VIBEFS_KCTL_THAW : VIBEFS_KCTL_FREEZE;
	k->kc_flags = seconds;
	strlcpy(k->kc_path[0], text, sizeof(k->kc_path[0]));
	error = kctl_call(dir, k, msg, msglen);
	free(k);
	return error;
}

static int
cache_kernel(const char *dir, const char *spec, char *out, size_t outlen,
    char *msg, size_t msglen)
{
	struct vibefs_kctl *k;
	int error;

	k = calloc(1, sizeof(*k));
	if (k == NULL)
		fail("out of memory");
	k->kc_verb = VIBEFS_KCTL_CACHE;
	snprintf(k->kc_name, sizeof(k->kc_name), "%s", spec);
	error = kctl_call(dir, k, msg, msglen);
	if (error == 0)
		snprintf(out, outlen, "%.*s", (int)sizeof(k->kc_msg),
		    k->kc_msg);
	free(k);
	return error;
}

static int
trim_kernel(const char *dir, uint64_t *bytesp, char *msg, size_t msglen)
{
	struct vibefs_kctl *k;
	int error;

	k = calloc(1, sizeof(*k));
	if (k == NULL)
		fail("out of memory");
	k->kc_verb = VIBEFS_KCTL_TRIM;
	error = kctl_call(dir, k, msg, msglen);
	*bytesp = k->kc_bytes;
	free(k);
	return error;
}
#else
static int
freeze_kernel(const char *dir, int thaw, const char *text, unsigned seconds,
    char *msg, size_t msglen)
{
	(void)dir; (void)thaw; (void)text; (void)seconds;
	(void)msg; (void)msglen;
	return ENOTSUP;
}

static int
cache_kernel(const char *dir, const char *spec, char *out, size_t outlen,
    char *msg, size_t msglen)
{
	(void)dir; (void)spec; (void)out; (void)outlen;
	(void)msg; (void)msglen;
	return ENOTSUP;
}

static int
trim_kernel(const char *dir, uint64_t *bytesp, char *msg, size_t msglen)
{
	(void)dir; (void)bytesp; (void)msg; (void)msglen;
	return ENOTSUP;
}
#endif

/*
 * The absolute form of a path, from its text alone: the working directory
 * in front, "." and extra slashes taken out.
 */
static int
textual_path(const char *path, char *out, size_t cap)
{
	char all[2 * PATH_MAX], *p, *save = NULL;
	size_t len = 0, n;

	if (path[0] == '/')
		n = (size_t)snprintf(all, sizeof(all), "%s", path);
	else {
		if (getcwd(all, PATH_MAX) == NULL)
			return 0;
		n = strlen(all);
		n += (size_t)snprintf(all + n, sizeof(all) - n, "/%s", path);
	}
	if (n >= sizeof(all) || cap < 2)
		return 0;
	out[0] = '\0';
	for (p = strtok_r(all, "/", &save); p != NULL;
	    p = strtok_r(NULL, "/", &save)) {
		if (strcmp(p, ".") == 0)
			continue;
		/* After a link, ".." is not what the text says. */
		if (strcmp(p, "..") == 0)
			return 0;
		n = (size_t)snprintf(out + len, cap - len, "/%s", p);
		if (n >= cap - len)
			return 0;
		len += n;
	}
	if (len == 0)
		snprintf(out, cap, "/");
	return 1;
}

#ifndef __NetBSD__
/* /proc/self/mounts writes a space and such as \040. */
static void
unescape_octal(char *s)
{
	char *w = s;

	while (*s != '\0') {
		if (s[0] == '\\' && s[1] >= '0' && s[1] <= '3' &&
		    s[2] >= '0' && s[2] <= '7' && s[3] >= '0' && s[3] <= '7') {
			*w++ = (char)((s[1] - '0') * 64 + (s[2] - '0') * 8 +
			    (s[3] - '0'));
			s += 4;
		} else
			*w++ = *s++;
	}
	*w = '\0';
}
#endif

/*
 * The mount point as the system's table has it, without looking the path
 * up: a lookup in a frozen file system can wait for the thaw, and thaw
 * must not.
 */
static int
mount_listed(const char *dir, char *out, size_t cap)
{
	char want[PATH_MAX];
	int found = 0;

	if (!textual_path(dir, want, sizeof(want)))
		return 0;
#ifdef __NetBSD__
	{
		struct statvfs *mnt;
		int i, nmnt = getmntinfo(&mnt, MNT_NOWAIT);

		for (i = 0; i < nmnt && !found; i++)
			if (strcmp(mnt[i].f_mntonname, want) == 0)
				found = strcmp(mnt[i].f_fstypename,
				    "vibefs") == 0 ? 2 : 1;
	}
#else
	{
		FILE *f = fopen("/proc/self/mounts", "r");
		char line[2 * PATH_MAX], at[PATH_MAX];

		while (f != NULL && !found &&
		    fgets(line, sizeof(line), f) != NULL) {
			if (sscanf(line, "%*s %4095s", at) != 1)
				continue;
			unescape_octal(at);
			found = strcmp(at, want) == 0;
		}
		if (f != NULL)
			fclose(f);
	}
#endif
	if (found)
		snprintf(out, cap, "%s", want);
	return found;
}

/*
 * vibefsctl freeze [-l text] [-t seconds] mountpoint
 * vibefsctl thaw mountpoint
 * vibefsctl thaw --force disk ...
 */
static int
cmd_freeze(int argc, char **argv, int thaw)
{
	struct vibefs_dev *devs[MAX_DEVS];
	struct vibefs_mount_args ma;
	struct vibefs_vfs_args va;
	struct vibefs_vfs *v = NULL;
	char msg[512], sock[PATH_MAX], dir[PATH_MAX];
	const char *sockpath = NULL, *text = "";
	unsigned seconds = 0;
	uint32_t sector = 0;
	int ch, error, i, n, force = 0, kernel = 0, listed = 0;

	for (i = n = 1; i < argc; i++) {
		if (thaw && strcmp(argv[i], "--force") == 0)
			force = 1;
		else
			argv[n++] = argv[i];
	}
	argc = n;
	optind = 1;
	options_first(argc, argv, "l:s:S:t:");
	while ((ch = getopt(argc, argv, "l:s:S:t:")) != -1) {
		switch (ch) {
		case 'l':
			text = optarg;
			break;
		case 's':
			sockpath = optarg;
			break;
		case 'S':
			if (parse_sector(optarg, &sector) != 0)
				usage();
			break;
		case 't':
			seconds = (unsigned)strtoul(optarg, NULL, 10);
			if (seconds == 0)
				usage();
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;
	msg[0] = '\0';
	if (thaw && force) {
		if (argc == 0 || argc > MAX_DEVS)
			usage();
		memset(devs, 0, sizeof(devs));
		open_all(argv, (unsigned)argc, 0, sector, devs);
		vibefs_mount_defaults(&ma);
		ma.ma_flags = VIBEFS_MNT_THAW;
		memset(&va, 0, sizeof(va));
		error = vibefs_vfs_mount(devs, (unsigned)argc, &ma, &va, &v,
		    msg, sizeof(msg));
		if (error != 0)
			fail("%s (errno %d)", msg, error);
		error = vibefs_vfs_unmount(v, 0);
		if (error != 0)
			fail("unmount: %s (errno %d)", strerror(error), error);
		close_all(devs, (unsigned)argc);
		printf("freeze mark removed\n");
		return 0;
	}
	if (argc != 1 || strlen(text) >= VIBEFS_FREEZE_TEXT_MAX)
		usage();
	if (thaw)
		listed = mount_listed(argv[0], dir, sizeof(dir));
	if (!listed)
		snprintf(dir, sizeof(dir), "%s", argv[0]);
	if (sockpath == NULL) {
		/* A mount of the module: chan_kernel would look it up. */
		kernel = listed == 2 ||
		    chan_kernel(dir, sock, sizeof(sock));
		if (!kernel) {
			/* Not in the table as written: a link; look it up. */
			error = listed ? vibefs_ctlsock_path_of(dir, sock,
			    sizeof(sock)) : vibefs_ctlsock_path(dir, 0, sock,
			    sizeof(sock));
			if (error != 0)
				fail("%s: no control socket (%s)", dir,
				    strerror(error));
		}
		sockpath = sock;
	}
	(void)signal(SIGPIPE, SIG_IGN);
	if (kernel)
		error = freeze_kernel(dir, thaw, text, seconds, msg,
		    sizeof(msg));
	else
		error = vibefs_ctlsock_freeze(sockpath, thaw, text, seconds,
		    msg, sizeof(msg));
	if (error != 0)
		fail("%s (errno %d)", msg, error);
	printf(thaw ? "thawed\n" : "frozen: take the snapshot, then run "
	    "vibefsctl thaw\n");
	return 0;
}

/*
 * vibefsctl trim mountpoint | disk ...
 * A mounted file system is asked, through its control channel; disks that
 * are not mounted are mounted here for the time of the TRIM.
 */
/*
 * The CIO flag of files and directories of a mounted file system, by ioctl
 * (vibefs_ioc.h). New files of a directory with the flag get it.
 */
static int
cmd_cio(int argc, char **argv)
{
	int i, fd, on, status, failed = 0;

	if (argc < 3 || (strcmp(argv[1], "on") != 0 &&
	    strcmp(argv[1], "off") != 0 && strcmp(argv[1], "status") != 0))
		usage();
	status = strcmp(argv[1], "status") == 0;
	for (i = 2; i < argc; i++) {
		on = strcmp(argv[1], "on") == 0;
		fd = open(argv[i], O_RDONLY | O_NONBLOCK);
		if (fd < 0 || ioctl(fd, status ? VIBEFSIOC_GCIO :
		    VIBEFSIOC_SCIO, &on) != 0) {
			fprintf(stderr, PROG ": %s: %s\n", argv[i],
			    errno == ENOTTY ? "not on a Vibe FS mount" :
			    strerror(errno));
			failed = 1;
		} else if (status)
			printf("%s: cio %s\n", argv[i], on ? "on" : "off");
		if (fd >= 0)
			(void)close(fd);
	}
	return failed;
}

static int
cmd_trim(int argc, char **argv)
{
	struct vibefs_dev *devs[MAX_DEVS];
	struct vibefs_mount_args ma;
	struct vibefs_vfs_args va;
	struct vibefs_vfs *v = NULL;
	char msg[512], sock[PATH_MAX];
	const char *sockpath = NULL;
	uint64_t bytes = 0;
	uint32_t sector = 0;
	int ch, error, e;

	optind = 1;
	options_first(argc, argv, "ps:S:");
	while ((ch = getopt(argc, argv, "ps:S:")) != -1) {
		switch (ch) {
		case 'p':
			script = 1;
			break;
		case 's':
			sockpath = optarg;
			break;
		case 'S':
			if (parse_sector(optarg, &sector) != 0)
				usage();
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;
	msg[0] = '\0';
	if (sockpath != NULL ? argc > 1 : argc == 0)
		usage();
	if (sockpath != NULL || (argc == 1 && is_dir(argv[0]))) {
		if (sockpath == NULL && chan_kernel(argv[0], sock, sizeof(sock)))
			error = trim_kernel(argv[0], &bytes, msg, sizeof(msg));
		else {
			if (sockpath == NULL) {
				error = vibefs_ctlsock_path(argv[0], 0, sock,
				    sizeof(sock));
				if (error != 0)
					fail("%s: no control socket (%s)",
					    argv[0], strerror(error));
				sockpath = sock;
			}
			(void)signal(SIGPIPE, SIG_IGN);
			error = vibefs_ctlsock_trim(sockpath, &bytes, msg,
			    sizeof(msg));
		}
		if (error != 0)
			fail("%s (errno %d)", msg, error);
	} else {
		if (argc > MAX_DEVS)
			fail("too many disks");
		memset(devs, 0, sizeof(devs));
		open_all(argv, (unsigned)argc, 0, sector, devs);
		vibefs_mount_defaults(&ma);
		memset(&va, 0, sizeof(va));
		error = vibefs_vfs_mount(devs, (unsigned)argc, &ma, &va, &v,
		    msg, sizeof(msg));
		if (error != 0)
			fail("%s (errno %d)", msg, error);
		error = vibefs_vfs_trim(v, &bytes);
		e = vibefs_vfs_unmount(v, 0);
		if (error != 0)
			fail("TRIM: %s (errno %d)", strerror(error), error);
		if (e != 0)
			fail("unmount: %s (errno %d)", strerror(e), e);
		close_all(devs, (unsigned)argc);
	}
	if (script)
		printf("trimmed\t%llu\n", (unsigned long long)bytes);
	else {
		char h[32];

		human(bytes, h, sizeof(h));
		printf("trimmed %s of free space\n", h);
	}
	return 0;
}

/*
 * vibefsctl cache [-p] [-m MiB|N%] [-s socket] mountpoint: what the
 * metadata cache of a mounted file system holds; -m moves its ceiling.
 */
static int
cmd_cache(int argc, char **argv)
{
	static const char *const names[] = { "allocated", "cached", "dirty",
	    "floor", "ceiling", "hits", "misses", "evictions" };
	char msg[512], sock[PATH_MAX], out[256];
	const char *sockpath = NULL, *spec = "";
	unsigned long long v[8];
	int ch, error, i;

	optind = 1;
	options_first(argc, argv, "pm:s:");
	while ((ch = getopt(argc, argv, "pm:s:")) != -1) {
		switch (ch) {
		case 'p':
			script = 1;
			break;
		case 'm':
			spec = optarg;
			if (*spec == '\0' || strlen(spec) > 16)
				usage();
			break;
		case 's':
			sockpath = optarg;
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;
	msg[0] = '\0';
	if (sockpath != NULL ? argc > 1 : argc != 1)
		usage();
	if (sockpath == NULL && chan_kernel(argv[0], sock, sizeof(sock))) {
		error = cache_kernel(argv[0], spec, out, sizeof(out), msg,
		    sizeof(msg));
		if (error == EINVAL)
			snprintf(msg, sizeof(msg), "not a ceiling: MiB, or a "
			    "percentage");
	} else {
		if (sockpath == NULL) {
			error = vibefs_ctlsock_path(argv[0], 0, sock,
			    sizeof(sock));
			if (error != 0)
				fail("%s: no control socket (%s)", argv[0],
				    strerror(error));
			sockpath = sock;
		}
		(void)signal(SIGPIPE, SIG_IGN);
		error = vibefs_ctlsock_cache(sockpath, spec, out, sizeof(out),
		    msg, sizeof(msg));
	}
	if (error != 0)
		fail("%s (errno %d)", msg, error);
	if (sscanf(out, "%llu %llu %llu %llu %llu %llu %llu %llu", &v[0],
	    &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) != 8)
		fail("malformed answer");
	/* The first five are blocks of metadata: shown as bytes. */
	for (i = 0; i < 8; i++) {
		unsigned long long n = i < 5 ? v[i] * VIBEFS_META_SIZE : v[i];
		char h[32];

		if (script)
			printf("%s\t%llu\n", names[i], n);
		else if (i < 5) {
			human(n, h, sizeof(h));
			printf("%-10s %s\n", names[i], h);
		} else
			printf("%-10s %llu\n", names[i], n);
	}
	return 0;
}

int
main(int argc, char **argv)
{
	if (argc < 2)
		usage();
	if (strcmp(argv[1], "help") == 0 || strcmp(argv[1], "-h") == 0 ||
	    strcmp(argv[1], "--help") == 0) {
		help();
		return 0;
	}
	argc--;
	argv++;
	if (strcmp(argv[0], "scan") == 0)
		return cmd_scan(argc, argv);
	if (strcmp(argv[0], "grow") == 0)
		return cmd_grow(argc, argv);
	if (strcmp(argv[0], "remove") == 0)
		return cmd_remove(argc, argv);
	if (strcmp(argv[0], "freeze") == 0)
		return cmd_freeze(argc, argv, 0);
	if (strcmp(argv[0], "thaw") == 0)
		return cmd_freeze(argc, argv, 1);
	if (strcmp(argv[0], "cio") == 0)
		return cmd_cio(argc, argv);
	if (strcmp(argv[0], "trim") == 0)
		return cmd_trim(argc, argv);
	if (strcmp(argv[0], "cache") == 0)
		return cmd_cache(argc, argv);
	if (strcmp(argv[0], "usage") == 0)
		return cmd_usage(argc, argv);
	if (strcmp(argv[0], "recreate") == 0)
		return cmd_recreate(argc, argv);
	fprintf(stderr, PROG ": unknown command: %s\n", argv[0]);
	usage();
	return 2;
}
