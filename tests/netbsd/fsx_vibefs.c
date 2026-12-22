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
 * A random test of the data path of a file system, in the way of the old
 * "file system exerciser" tools (written from scratch for this project): one
 * file, a model of it in memory, and random reads, writes, cuts, mapped
 * reads and writes and fsync, each checked against the model. It tells the
 * seed and the operation that failed.
 *
 *   fsx_vibefs [-l maxlen] [-n ops] [-s seed] [-m] file
 *
 * -l  the file never grows beyond this many bytes (default 262144)
 * -n  how many operations (default 5000)
 * -s  the seed (default 1)
 * -m  no mapped operations (for a file system that cannot map)
 */

#ifdef __linux__
#define _GNU_SOURCE	/* fallocate */
#include <linux/falloc.h>
#endif

#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static uint8_t *good;		/* what the file must hold */
static uint8_t *tmp;		/* what was read */
static size_t gsize;		/* the size the file must have */
static size_t maxlen = 262144;
static unsigned long nops = 5000;
static unsigned long seed = 1;
static int nomap;
static int fd = -1;
static const char *path;
static unsigned long opno;
static const char *opname = "start";
static unsigned long oparg1, oparg2;

static uint64_t rs;

static uint64_t
rnd(void)
{
	/* xorshift64*: nothing here needs more. */
	rs ^= rs >> 12;
	rs ^= rs << 25;
	rs ^= rs >> 27;
	return rs * 0x2545F4914F6CDD1DULL;
}

static unsigned long
rndn(unsigned long n)
{
	return (unsigned long)(rnd() % n);
}

static void
fail(const char *what)
{
	fprintf(stderr, "fsx_vibefs: seed %lu, operation %lu (%s %lu %lu) "
	    "of %s: %s\n", seed, opno, opname, oparg1, oparg2, path, what);
	exit(1);
}

static void
failerr(const char *what)
{
	char buf[128];

	snprintf(buf, sizeof(buf), "%s: %s", what, strerror(errno));
	fail(buf);
}

static void
check_size(void)
{
	struct stat st;

	if (fstat(fd, &st) == -1)
		failerr("fstat");
	if ((uint64_t)st.st_size != gsize) {
		char buf[96];

		snprintf(buf, sizeof(buf), "size is %llu, must be %zu",
		    (unsigned long long)st.st_size, gsize);
		fail(buf);
	}
}

static void
compare(const uint8_t *got, size_t off, size_t len, const char *what)
{
	size_t i;

	for (i = 0; i < len; i++)
		if (got[i] != good[off + i]) {
			char buf[128];

			snprintf(buf, sizeof(buf), "%s: byte %zu is %02x, "
			    "must be %02x", what, off + i, got[i],
			    good[off + i]);
			fail(buf);
		}
}

static void
op_read(void)
{
	size_t off, len;
	ssize_t n;

	if (gsize == 0)
		return;
	off = rndn(gsize);
	len = 1 + rndn(gsize - off < 65536 ? gsize - off : 65536);
	opname = "read";
	oparg1 = off;
	oparg2 = len;
	n = pread(fd, tmp, len, (off_t)off);
	if (n == -1)
		failerr("pread");
	if ((size_t)n != len)
		fail("short read");
	compare(tmp, off, len, "read");
}

static void
op_write(void)
{
	size_t off, len, i;
	ssize_t n;

	off = rndn(maxlen);
	len = 1 + rndn(maxlen - off < 40000 ? maxlen - off : 40000);
	if (off + len > maxlen)
		len = maxlen - off;
	opname = "write";
	oparg1 = off;
	oparg2 = len;
	for (i = 0; i < len; i++)
		tmp[i] = (uint8_t)rnd();
	n = pwrite(fd, tmp, len, (off_t)off);
	if (n == -1)
		failerr("pwrite");
	if ((size_t)n != len)
		fail("short write");
	if (off > gsize)
		memset(good + gsize, 0, off - gsize);
	memcpy(good + off, tmp, len);
	if (off + len > gsize)
		gsize = off + len;
}

static void
op_truncate(void)
{
	size_t size = rndn(maxlen + 1);

	opname = "truncate";
	oparg1 = size;
	oparg2 = 0;
	if (ftruncate(fd, (off_t)size) == -1)
		failerr("ftruncate");
	if (size > gsize)
		memset(good + gsize, 0, size - gsize);
	gsize = size;
}

static void
op_mapread(void)
{
	size_t off, len;
	uint8_t *p;
	long pg = sysconf(_SC_PAGESIZE);
	size_t mo, ml;

	if (nomap || gsize == 0)
		return;
	off = rndn(gsize);
	len = 1 + rndn(gsize - off);
	opname = "mapread";
	oparg1 = off;
	oparg2 = len;
	mo = off - off % (size_t)pg;
	ml = off + len - mo;
	p = mmap(NULL, ml, PROT_READ, MAP_SHARED, fd, (off_t)mo);
	if (p == MAP_FAILED)
		failerr("mmap");
	compare(p + (off - mo), off, len, "mapread");
	if (munmap(p, ml) == -1)
		failerr("munmap");
}

static void
op_mapwrite(void)
{
	size_t off, len, i;
	uint8_t *p;
	long pg = sysconf(_SC_PAGESIZE);
	size_t mo, ml;
	int sync = rndn(2);

	if (nomap || gsize == 0)
		return;
	off = rndn(gsize);
	len = 1 + rndn(gsize - off);
	if (len > 30000)
		len = 30000;
	opname = sync ? "mapwrite+msync" : "mapwrite";
	oparg1 = off;
	oparg2 = len;
	mo = off - off % (size_t)pg;
	ml = off + len - mo;
	p = mmap(NULL, ml, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
	    (off_t)mo);
	if (p == MAP_FAILED)
		failerr("mmap");
	for (i = 0; i < len; i++) {
		uint8_t b = (uint8_t)rnd();

		p[off - mo + i] = b;
		good[off + i] = b;
	}
	/*
	 * With or without msync, the next read() must see it (the file system
	 * keeps the pages and the file coherent), and so must the unmap.
	 */
	if (sync && msync(p, ml, MS_SYNC) == -1)
		failerr("msync");
	if (munmap(p, ml) == -1)
		failerr("munmap");
}

static void
op_fsync(void)
{
	opname = "fsync";
	oparg1 = oparg2 = 0;
	if (fsync(fd) == -1)
		failerr("fsync");
}

static void
op_reopen(void)
{
	opname = "reopen";
	oparg1 = oparg2 = 0;
	if (close(fd) == -1)
		failerr("close");
	fd = open(path, O_RDWR);
	if (fd == -1)
		failerr("open");
}

static void
op_fallocate(void)
{
	size_t off, len;

	off = rndn(maxlen);
	len = 1 + rndn(maxlen - off);
	opname = "fallocate";
	oparg1 = off;
	oparg2 = len;
	errno = posix_fallocate(fd, (off_t)off, (off_t)len);
	if (errno == EOPNOTSUPP || errno == ENOSYS || errno == EINVAL)
		return;	/* a file system may not have it */
	if (errno != 0)
		failerr("posix_fallocate");
	/* The file may be longer; what is new reads as zeros. */
	if (off + len > gsize) {
		memset(good + gsize, 0, off + len - gsize);
		gsize = off + len;
	}
}

/* A hole in the file: zeros there, the same size. */
static void
op_punch(void)
{
	size_t off, len;

	if (gsize == 0)
		return;
	off = rndn(gsize);
	len = 1 + rndn(gsize - off);
	opname = "punch";
	oparg1 = off;
	oparg2 = len;
#ifdef __linux__
	if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
	    (off_t)off, (off_t)len) != 0) {
#else
	if (fdiscard(fd, (off_t)off, (off_t)len) != 0) {
#endif
		/* A file system may not have it. */
		if (errno == EOPNOTSUPP || errno == ENOSYS || errno == ENODEV)
			return;
		failerr("punch");
	}
	memset(good + off, 0, len);
}

static void
usage(void)
{
	fprintf(stderr, "usage: fsx_vibefs [-l maxlen] [-n ops] [-s seed] "
	    "[-m] file\n");
	exit(2);
}

int
main(int argc, char **argv)
{
	int ch;
	unsigned long k;

	while ((ch = getopt(argc, argv, "l:n:s:m")) != -1) {
		switch (ch) {
		case 'l':
			maxlen = (size_t)strtoul(optarg, NULL, 10);
			break;
		case 'n':
			nops = strtoul(optarg, NULL, 10);
			break;
		case 's':
			seed = strtoul(optarg, NULL, 10);
			break;
		case 'm':
			nomap = 1;
			break;
		default:
			usage();
		}
	}
	if (argc - optind != 1 || maxlen < 2 || maxlen > (size_t)1 << 30)
		usage();
	path = argv[optind];
	rs = seed * 0x9E3779B97F4A7C15ULL + 1;
	good = calloc(1, maxlen);
	tmp = calloc(1, maxlen);
	if (good == NULL || tmp == NULL)
		err(1, "calloc");
	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd == -1)
		err(1, "open %s", path);

	for (opno = 1; opno <= nops; opno++) {
		switch (rndn(20)) {
		case 0: case 1: case 2: case 3: case 4:
			op_write();
			break;
		case 5: case 6: case 7: case 8:
			op_read();
			break;
		case 9: case 10:
			op_truncate();
			break;
		case 11: case 12: case 13:
			op_mapread();
			break;
		case 14: case 15:
			op_mapwrite();
			break;
		case 16:
			op_fsync();
			break;
		case 17:
			op_reopen();
			break;
		case 18:
			op_fallocate();
			break;
		case 19:
			op_punch();
			break;
		default:
			op_read();
			break;
		}
		check_size();
	}
	/* The whole file, once more. */
	opname = "final";
	oparg1 = oparg2 = 0;
	for (k = 0; k < gsize; k += maxlen) {
		size_t len = gsize - k < maxlen ? gsize - k : maxlen;
		ssize_t n = pread(fd, tmp, len, (off_t)k);

		if (n == -1)
			failerr("pread");
		if ((size_t)n != len)
			fail("short read");
		compare(tmp, k, len, "final");
	}
	if (close(fd) == -1)
		err(1, "close");
	printf("fsx_vibefs: %lu operations, seed %lu: ok\n", nops, seed);
	return 0;
}
