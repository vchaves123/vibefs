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
 * fsx_vibefs: random file operations against a model in memory, in the
 * way of the fsx of the file system test suites (written here, not
 * copied). It opens one file (on the mounted file system) and runs
 * reads, writes, truncations, fallocate, reads and writes through mmap,
 * fsync and close/reopen, in random sizes and offsets that include the
 * ends of blocks and pages; after every read it compares the bytes with
 * the model, and now and then walks the file with SEEK_DATA and SEEK_HOLE
 * and checks that every hole reads as zeros in the model. The run is the
 * same for the same seed.
 *
 *   fsx_vibefs [-dq] [-N operations] [-S seed] [-l maxlen] file
 *
 * -d uses O_DIRECT (aligned reads and writes, no mmap). Exit status: 0
 * if all went well, 1 on a mismatch or an unexpected error (the last
 * operations are printed), 2 on bad usage.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PAGE		4096u
#define LOGN		32

static unsigned char *good;		/* the model of the file */
static unsigned char *temp;		/* the data of a write or a read */
static size_t maxlen = 256 * 1024;
static size_t fsize;			/* the size in the model */
static uint64_t rng;
static int fd = -1;
static int direct, quiet;
static const char *path;
static unsigned long opno;
static char logbuf[LOGN][160];

static uint64_t
rnd(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return rng;
}

static void
logop(const char *fmt, ...) __attribute__((__format__(__printf__, 1, 2)));

static void
logop(const char *fmt, ...)
{
	va_list ap;
	char *p = logbuf[opno % LOGN];
	int n;

	n = snprintf(p, 24, "%lu: ", opno);
	va_start(ap, fmt);
	vsnprintf(p + n, 160 - (size_t)n, fmt, ap);
	va_end(ap);
}

static void
die(const char *what)
{
	unsigned long i, first = opno >= LOGN ? opno - LOGN + 1 : 0;

	fprintf(stderr, "fsx_vibefs: %s (operation %lu, file %s)\n", what,
	    opno, path);
	for (i = first; i <= opno; i++)
		fprintf(stderr, "  %s\n", logbuf[i % LOGN]);
	exit(1);
}

static void
die_errno(const char *what)
{
	char m[160];

	snprintf(m, sizeof(m), "%s: %s", what, strerror(errno));
	die(m);
}

static void
compare(const unsigned char *got, size_t off, size_t len, const char *what)
{
	size_t i;
	char m[200];

	for (i = 0; i < len; i++)
		if (got[i] != good[off + i]) {
			snprintf(m, sizeof(m), "%s: byte at offset %zu is %#x, "
			    "should be %#x", what, off + i, got[i],
			    good[off + i]);
			die(m);
		}
}

static void
check_size(void)
{
	struct stat st;

	if (fstat(fd, &st) != 0)
		die_errno("fstat");
	if ((uint64_t)st.st_size != fsize) {
		char m[100];

		snprintf(m, sizeof(m), "size is %lld, should be %zu",
		    (long long)st.st_size, fsize);
		die(m);
	}
}

static void
fill(size_t off, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++)
		temp[i] = (unsigned char)(rnd() >> 24);
	/* Some runs of zeros and of ones: they merge and split extents. */
	if (len > 64 && (rnd() & 3) == 0)
		memset(temp + len / 4, 0, len / 2);
	(void)off;
}

/* An offset and a length, often on the edges of blocks. */
static void
pick(size_t limit, size_t maxop, size_t *offp, size_t *lenp)
{
	size_t off, len;

	off = limit == 0 ? 0 : (size_t)(rnd() % (limit + 1));
	switch (rnd() % 6) {
	case 0:
		off &= ~(size_t)(PAGE - 1);
		break;
	case 1:
		off = (off & ~(size_t)(PAGE - 1)) + PAGE - 1 - (rnd() % 3);
		break;
	default:
		break;
	}
	len = 1 + (size_t)(rnd() % maxop);
	switch (rnd() % 5) {
	case 0:
		len = PAGE;
		break;
	case 1:
		len = (len & ~(size_t)(PAGE - 1)) + (rnd() & 1 ? 0 : 1);
		if (len == 0)
			len = 1;
		break;
	default:
		break;
	}
	if (direct) {
		off &= ~(size_t)(PAGE - 1);
		len = (len + PAGE - 1) & ~(size_t)(PAGE - 1);
	}
	if (off > maxlen)
		off = maxlen;
	if (len > maxlen - off)
		len = maxlen - off;
	if (direct)
		len &= ~(size_t)(PAGE - 1);
	*offp = off;
	*lenp = len;
}

static void
do_read(void)
{
	size_t off, len;
	ssize_t n;

	if (fsize == 0)
		return;
	pick(fsize - 1, 65536, &off, &len);
	if (len == 0 || off >= fsize)
		return;
	logop("read %zu +%zu", off, len);
	n = pread(fd, temp, len, (off_t)off);
	if (n < 0)
		die_errno("read");
	if ((size_t)n != (off + len > fsize ? fsize - off : len)) {
		char m[100];

		snprintf(m, sizeof(m), "short read: %zd of %zu", n,
		    off + len > fsize ? fsize - off : len);
		die(m);
	}
	compare(temp, off, (size_t)n, "read");
}

static void
do_write(void)
{
	size_t off, len;
	ssize_t n;

	pick(maxlen - 1, 65536, &off, &len);
	if (len == 0)
		return;
	logop("write %zu +%zu", off, len);
	fill(off, len);
	n = pwrite(fd, temp, len, (off_t)off);
	if (n < 0)
		die_errno("write");
	if ((size_t)n != len)
		die("short write");
	if (off > fsize)
		memset(good + fsize, 0, off - fsize);
	memcpy(good + off, temp, len);
	if (off + len > fsize)
		fsize = off + len;
	check_size();
}

static void
do_truncate(void)
{
	size_t nsz = (size_t)(rnd() % (maxlen + 1));

	if (rnd() & 1)
		nsz &= ~(size_t)(PAGE - 1);
	logop("truncate %zu -> %zu", fsize, nsz);
	if (ftruncate(fd, (off_t)nsz) != 0)
		die_errno("ftruncate");
	if (nsz > fsize)
		memset(good + fsize, 0, nsz - fsize);
	fsize = nsz;
	check_size();
}

static void
do_falloc(void)
{
	size_t off, len;
	int keep = (int)(rnd() & 1);
	int r;

	pick(maxlen - 1, 100000, &off, &len);
	if (len == 0)
		return;
	logop("fallocate %zu +%zu%s", off, len, keep ? " keep" : "");
	r = fallocate(fd, keep ? FALLOC_FL_KEEP_SIZE : 0, (off_t)off,
	    (off_t)len);
	if (r != 0)
		die_errno("fallocate");
	if (!keep && off + len > fsize) {
		memset(good + fsize, 0, off + len - fsize);
		fsize = off + len;
	}
	check_size();
}

static void
do_mapread(void)
{
	size_t off, len, moff;
	unsigned char *p;

	if (fsize == 0 || direct)
		return;
	pick(fsize - 1, 65536, &off, &len);
	if (len == 0 || off >= fsize)
		return;
	if (off + len > fsize)
		len = fsize - off;
	moff = off & ~(size_t)(PAGE - 1);
	logop("mapread %zu +%zu", off, len);
	p = mmap(NULL, off + len - moff, PROT_READ, MAP_SHARED, fd,
	    (off_t)moff);
	if (p == MAP_FAILED)
		die_errno("mmap");
	compare(p + (off - moff), off, len, "mapped read");
	if (munmap(p, off + len - moff) != 0)
		die_errno("munmap");
}

static void
do_mapwrite(void)
{
	size_t off, len, moff;
	unsigned char *p;

	if (fsize == 0 || direct)
		return;
	pick(fsize - 1, 65536, &off, &len);
	if (len == 0 || off >= fsize)
		return;
	if (off + len > fsize)
		len = fsize - off;
	moff = off & ~(size_t)(PAGE - 1);
	logop("mapwrite %zu +%zu", off, len);
	fill(off, len);
	p = mmap(NULL, off + len - moff, PROT_READ | PROT_WRITE, MAP_SHARED,
	    fd, (off_t)moff);
	if (p == MAP_FAILED)
		die_errno("mmap");
	memcpy(p + (off - moff), temp, len);
	if (msync(p, off + len - moff, MS_SYNC) != 0)
		die_errno("msync");
	if (munmap(p, off + len - moff) != 0)
		die_errno("munmap");
	memcpy(good + off, temp, len);
}

static void
do_reopen(void)
{
	logop("close and open");
	if (close(fd) != 0)
		die_errno("close");
	fd = open(path, O_RDWR | (direct ? O_DIRECT : 0));
	if (fd < 0)
		die_errno("open");
	check_size();
}

/* The holes the file system reports must read as zeros in the model. */
static void
do_seekcheck(void)
{
	off_t pos = 0, d, h;
	size_t i;
	char m[100];

	logop("seek check");
	if (fsize == 0)
		return;
	for (;;) {
		d = lseek(fd, pos, SEEK_DATA);
		if (d < 0) {
			if (errno != ENXIO)
				die_errno("SEEK_DATA");
			d = (off_t)fsize;
		}
		if (d < pos || (size_t)d > fsize)
			die("SEEK_DATA went backwards or past the end");
		for (i = (size_t)pos; i < (size_t)d; i++)
			if (good[i] != 0) {
				snprintf(m, sizeof(m), "byte %zu is %#x in a "
				    "hole (%lld to %lld)", i, good[i],
				    (long long)pos, (long long)d);
				die(m);
			}
		if ((size_t)d >= fsize)
			break;
		h = lseek(fd, d, SEEK_HOLE);
		if (h < 0)
			die_errno("SEEK_HOLE");
		if (h <= d || (size_t)h > fsize)
			die("SEEK_HOLE did not move or passed the end");
		pos = h;
		if ((size_t)pos >= fsize)
			break;
	}
}

static void
usage(void)
{
	fprintf(stderr, "usage: fsx_vibefs [-dq] [-N operations] [-S seed] "
	    "[-l maxlen] file\n");
	exit(2);
}

int
main(int argc, char **argv)
{
	unsigned long nops = 10000, seed = 1, k;
	int ch;
	void *pbuf;

	while ((ch = getopt(argc, argv, "dqN:S:l:")) != -1) {
		switch (ch) {
		case 'd':
			direct = 1;
			break;
		case 'q':
			quiet = 1;
			break;
		case 'N':
			nops = strtoul(optarg, NULL, 10);
			break;
		case 'S':
			seed = strtoul(optarg, NULL, 10);
			break;
		case 'l':
			maxlen = (size_t)strtoul(optarg, NULL, 10);
			if (maxlen < PAGE || maxlen > (1u << 30))
				usage();
			break;
		default:
			usage();
		}
	}
	if (argc - optind != 1)
		usage();
	path = argv[optind];
	rng = 0x9e3779b97f4a7c15ull ^ (seed * 0xbf58476d1ce4e5b9ull);
	if (rng == 0)
		rng = 1;
	good = calloc(1, maxlen + PAGE);
	if (posix_memalign(&pbuf, PAGE, maxlen + PAGE) != 0 || good == NULL) {
		fprintf(stderr, "fsx_vibefs: out of memory\n");
		return 1;
	}
	temp = pbuf;
	fd = open(path, O_RDWR | O_CREAT | O_TRUNC | (direct ? O_DIRECT : 0),
	    0644);
	if (fd < 0) {
		fprintf(stderr, "fsx_vibefs: %s: %s\n", path, strerror(errno));
		return 1;
	}
	for (opno = 1; opno <= nops; opno++) {
		unsigned r = (unsigned)(rnd() % 100);

		if (r < 25)
			do_read();
		else if (r < 50)
			do_write();
		else if (r < 60)
			do_mapread();
		else if (r < 68)
			do_mapwrite();
		else if (r < 76)
			do_truncate();
		else if (r < 83)
			do_falloc();
		else if (r < 86) {
			logop("fsync");
			if (fsync(fd) != 0)
				die_errno("fsync");
		} else if (r < 91)
			do_reopen();
		else if (r < 95)
			do_seekcheck();
		else
			do_read();
	}
	/* The whole file, once more, from the start. */
	opno = nops;
	logop("final check");
	do_reopen();
	for (k = 0; k < fsize; k += maxlen > 65536 ? 65536 : maxlen) {
		size_t l = fsize - k > 65536 ? 65536 : fsize - k;
		ssize_t n = pread(fd, temp, l, (off_t)k);

		if (n < 0 || (size_t)n != l)
			die("final read");
		compare(temp, k, l, "final read");
	}
	do_seekcheck();
	if (close(fd) != 0)
		die_errno("close");
	if (!quiet)
		printf("fsx_vibefs: %lu operations ok, seed %lu, final size "
		    "%zu\n", nops, seed, fsize);
	return 0;
}
