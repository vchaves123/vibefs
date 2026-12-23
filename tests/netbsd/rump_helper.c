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
 * What a shell cannot do for tests/netbsd/test_rump_vibefs.sh, on a file
 * system mounted through rump and puffs: mappings that write, direct I/O
 * and mappings of the same file, the file handles of NFS, a file system that
 * fills up and the offsets near 2^63. Each command prints nothing and exits
 * 0 when all is as it should be, or says what is wrong on the standard error and exits 1.
 */

#include <sys/param.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void
die(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	(void)fprintf(stderr, "rump_helper: ");
	(void)vfprintf(stderr, fmt, ap);
	(void)fprintf(stderr, "\n");
	va_end(ap);
	exit(1);
}

static long
pagesz(void)
{
	return sysconf(_SC_PAGESIZE);
}

static void
wr(int fd, off_t off, const void *buf, size_t len)
{
	ssize_t r = pwrite(fd, buf, len, off);

	if (r < 0 || (size_t)r != len)
		die("pwrite %zu at %jd: %zd (%s)", len, (intmax_t)off, r,
		    strerror(errno));
}

static void
rd(int fd, off_t off, void *buf, size_t len)
{
	ssize_t r = pread(fd, buf, len, off);

	if (r < 0 || (size_t)r != len)
		die("pread %zu at %jd: %zd (%s)", len, (intmax_t)off, r,
		    strerror(errno));
}

/*
 * Direct I/O and a mapping of the file give the same answers, in every
 * order.
 */
static int
cmd_coherence(const char *path)
{
	const size_t ps = (size_t)pagesz();
	const size_t len = 3 * ps;
	unsigned char *map, *buf, c;
	size_t i;
	int fd;

	if ((buf = malloc(len)) == NULL)
		die("malloc");
	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		die("open %s: %s", path, strerror(errno));
	memset(buf, 'A', len);
	wr(fd, 0, buf, len);
	map = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED)
		die("mmap: %s", strerror(errno));
	for (i = 0; i < len; i++)
		if (map[i] != 'A')
			die("map[%zu] is %d after the first write", i, map[i]);

	/* write(2) over pages that are in the map: the map sees it. */
	memset(buf, 'B', 200);
	wr(fd, (off_t)ps - 100, buf, 200);
	for (i = 0; i < 200; i++)
		if (map[ps - 100 + i] != 'B')
			die("map did not see write(2) at byte %zu", i);
	if (map[ps - 101] != 'A' || map[ps + 100] != 'A')
		die("write(2) changed bytes it did not write");

	/* a store in the map: read(2) sees it without msync. */
	map[10] = 'C';
	map[2 * ps + 5] = 'D';
	rd(fd, 10, &c, 1);
	if (c != 'C')
		die("read(2) did not see a store in the map (%d)", c);
	rd(fd, (off_t)(2 * ps + 5), &c, 1);
	if (c != 'D')
		die("read(2) did not see a store in the last page (%d)", c);

	/* a store, then write(2) over it: the write wins, in the map too. */
	map[ps + 7] = 'E';
	c = 'F';
	wr(fd, (off_t)(ps + 7), &c, 1);
	if (map[ps + 7] != 'F')
		die("map has %d after write(2) over a store", map[ps + 7]);
	rd(fd, (off_t)(ps + 7), &c, 1);
	if (c != 'F')
		die("read(2) has %d after write(2) over a store", c);
	if (msync(map, len, MS_SYNC) != 0)
		die("msync: %s", strerror(errno));
	rd(fd, (off_t)(ps + 7), &c, 1);
	if (c != 'F')
		die("msync wrote an old page over the new data (%d)", c);

	/* a cut, then growth: what was cut is zeros, in the map too. */
	if (ftruncate(fd, (off_t)(ps + 10)) != 0)
		die("ftruncate down: %s", strerror(errno));
	if (ftruncate(fd, (off_t)len) != 0)
		die("ftruncate up: %s", strerror(errno));
	rd(fd, (off_t)(2 * ps + 5), &c, 1);
	if (c != 0)
		die("read(2) of a cut byte is %d", c);
	if (map[2 * ps + 5] != 0)
		die("map of a cut byte is %d", map[2 * ps + 5]);
	if (map[ps + 5] != 'B' || map[ps + 7] != 'F' || map[ps + 9] != 'B')
		die("a cut changed bytes before the new end");
	if (map[ps + 10] != 0)
		die("the byte at the new end is %d", map[ps + 10]);

	/* append through O_APPEND while the map is there. */
	(void)munmap(map, len);
	(void)close(fd);
	fd = open(path, O_WRONLY | O_APPEND);
	if (fd < 0)
		die("open O_APPEND: %s", strerror(errno));
	if (write(fd, "tail", 4) != 4 || write(fd, "tail", 4) != 4)
		die("append: %s", strerror(errno));
	(void)close(fd);
	{
		struct stat st;

		if (stat(path, &st) != 0 || st.st_size != (off_t)len + 8)
			die("size after O_APPEND is %jd", (intmax_t)st.st_size);
	}
	free(buf);
	return 0;
}

/* Dirties pages of a mapping and leaves: no msync, no munmap. */
static int
cmd_dirty(const char *path)
{
	const size_t ps = (size_t)pagesz();
	const size_t len = 25 * ps;
	unsigned char *map;
	size_t i;
	int fd;

	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		die("open %s: %s", path, strerror(errno));
	if (ftruncate(fd, (off_t)len) != 0)
		die("ftruncate: %s", strerror(errno));
	map = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED)
		die("mmap: %s", strerror(errno));
	for (i = 0; i < len; i++)
		map[i] = (unsigned char)((i * 31) >> 3);
	(void)close(fd);
	return 0;
}

static int
cmd_dirtycheck(const char *path)
{
	const size_t ps = (size_t)pagesz();
	const size_t len = 25 * ps;
	unsigned char *buf;
	struct stat st;
	size_t i;
	int fd;

	if ((buf = malloc(len)) == NULL)
		die("malloc");
	fd = open(path, O_RDONLY);
	if (fd < 0)
		die("open %s: %s", path, strerror(errno));
	if (fstat(fd, &st) != 0 || st.st_size != (off_t)len)
		die("size is %jd", (intmax_t)st.st_size);
	rd(fd, 0, buf, len);
	for (i = 0; i < len; i++)
		if (buf[i] != (unsigned char)((i * 31) >> 3))
			die("byte %zu is %d: the map was not written back", i,
			    buf[i]);
	free(buf);
	return 0;
}

/*
 * A file that is filled until the system says no. Through puffs the
 * answer is not exact: the pages of the file are cached by the kernel of
 * the caller and written to the file system later, so the write that fails
 * can say EIO for what the file system refused with ENOSPC, and the size
 * the caller sees can pass what was written. What must hold is that it
 * fails, that what was written long before the end is intact, and that
 * the file can go and give its space back (the script checks that). The
 * exact short-write and ENOSPC accounting of the driver is the ATF t_full.
 */
static unsigned char
pat(uint64_t off)
{
	return (unsigned char)((off * 7) ^ (off >> 9));
}

static int
cmd_fill(const char *path)
{
	static unsigned char buf[1 << 20];
	uint64_t total = 0, off;
	struct stat st;
	size_t i;
	ssize_t r;
	int fd, lasterr = 0;

	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		die("open %s: %s", path, strerror(errno));
	for (;;) {
		for (i = 0; i < sizeof(buf); i++)
			buf[i] = pat(total + i);
		r = write(fd, buf, sizeof(buf));
		if (r < 0) {
			lasterr = errno;
			break;
		}
		if (r == 0)
			die("a write of nothing");
		total += (uint64_t)r;
		if ((size_t)r < sizeof(buf)) {
			/* short: the next write must fail */
			continue;
		}
		if (total > ((uint64_t)1 << 40))
			die("wrote a terabyte on a small file system");
	}
	if (lasterr != ENOSPC && lasterr != EIO)
		die("the write that failed gave errno %d (%s)", lasterr,
		    strerror(lasterr));
	if (total < (uint64_t)8 << 20)
		die("only %ju bytes before ENOSPC", (uintmax_t)total);
	if (fstat(fd, &st) != 0)
		die("fstat: %s", strerror(errno));
	if ((uint64_t)st.st_size < total)
		die("the file has %jd bytes, the writes said %ju",
		    (intmax_t)st.st_size, (uintmax_t)total);
	/* the first 8 MiB, written when there was room */
	for (off = 0; off < ((uint64_t)8 << 20);) {
		size_t n = sizeof(buf);

		rd(fd, (off_t)off, buf, n);
		for (i = 0; i < n; i++)
			if (buf[i] != pat(off + i))
				die("byte %ju of a full file is wrong",
				    (uintmax_t)(off + i));
		off += n;
	}
	(void)close(fd);
	return 0;
}

/*
 * A file filled until the disk says no, on a native mount: a write that
 * cannot take all the bytes must fail with ENOSPC, not return a short count
 * (cp(1) and others read a short write as an error and print a stale errno).
 */
static int
cmd_fillstrict(const char *path)
{
	static unsigned char buf[1 << 20];
	uint64_t total = 0;
	ssize_t r;
	int fd;

	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		die("open %s: %s", path, strerror(errno));
	memset(buf, 'f', sizeof(buf));
	for (;;) {
		r = write(fd, buf, sizeof(buf));
		if (r < 0)
			break;
		if ((size_t)r != sizeof(buf))
			die("a write of %zu bytes returned %zd at the end of "
			    "the disk: it must fail with ENOSPC", sizeof(buf), r);
		total += (uint64_t)r;
		if (total > ((uint64_t)1 << 40))
			die("wrote a terabyte on a small file system");
	}
	if (errno != ENOSPC)
		die("the write that failed gave errno %d (%s)", errno,
		    strerror(errno));
	if (total < (uint64_t)8 << 20)
		die("only %ju bytes before ENOSPC", (uintmax_t)total);
	(void)close(fd);
	return 0;
}

/* Sizes and offsets near 2^63: nothing may overflow or hang. */
static int
cmd_bigoff(const char *path)
{
	const off_t max = INT64_MAX;
	const size_t ps = (size_t)pagesz();
	unsigned char *map, buf[8192];
	struct stat st;
	ssize_t r;
	int fd;

	/* a write past the limit of the process is EFBIG, after this signal */
	(void)signal(SIGXFSZ, SIG_IGN);
	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		die("open %s: %s", path, strerror(errno));
	memset(buf, 'x', sizeof(buf));
	wr(fd, 0, buf, ps);
	map = mmap(NULL, ps, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED)
		die("mmap: %s", strerror(errno));
	if (map[0] != 'x')
		die("map");
	map[1] = 'y';
	/* a size just under the largest: allowed, or EFBIG, never a crash */
	if (ftruncate(fd, max - 10) != 0 && errno != EFBIG)
		die("ftruncate near 2^63: %s", strerror(errno));
	if (fstat(fd, &st) != 0)
		die("fstat: %s", strerror(errno));
	if (st.st_size != max - 10 && st.st_size != (off_t)ps)
		die("size after the big ftruncate is %jd", (intmax_t)st.st_size);
	if (ftruncate(fd, (off_t)ps) != 0)
		die("ftruncate back: %s", strerror(errno));
	if (map[1] != 'y')
		die("a cut and a cut back lost a byte before the new end");
	/* a write that would pass the largest offset is cut or refused */
	errno = 0;
	r = pwrite(fd, buf, sizeof(buf), max - 10);
	if (r < 0 && errno != EFBIG && errno != ENOSPC)
		die("pwrite near 2^63: %s", strerror(errno));
	if (r > 10)
		die("pwrite near 2^63 wrote %zd bytes", r);
	errno = 0;
	r = pwrite(fd, buf, sizeof(buf), max);
	if (r >= 0 || (errno != EFBIG && errno != EINVAL))
		die("pwrite at 2^63-1: %zd (%s)", r, strerror(errno));
	errno = 0;
	r = pread(fd, buf, sizeof(buf), max - 4);
	if (r < 0 && errno != EFBIG && errno != EINVAL)
		die("pread near 2^63: %s", strerror(errno));
	(void)ftruncate(fd, 0);
	(void)munmap(map, ps);
	(void)close(fd);
	return 0;
}

/*
 * A mapping that only reads must not make the file dirty: the pages that
 * the read faults bring in are clean, so neither the sync of the mapping nor
 * the sync of the file writes them back, and the times of the file stay
 * what they were. (A page marked dirty by the read fault is written back
 * and the write changes the modification and change times.) The size is
 * not a whole number of pages: the end of the last page is zeroes.
 */
static int
cmd_mapro(const char *path)
{
	const size_t ps = (size_t)pagesz();
	const size_t len = 3 * ps + 100;
	unsigned char *map, *buf;
	struct stat a, b;
	size_t i;
	int fd, pass;

	if ((buf = malloc(len)) == NULL)
		die("malloc");
	for (i = 0; i < len; i++)
		buf[i] = (unsigned char)(i * 7 + 3);
	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		die("open %s: %s", path, strerror(errno));
	wr(fd, 0, buf, len);
	if (fsync(fd) != 0)
		die("fsync: %s", strerror(errno));
	if (fstat(fd, &a) != 0)
		die("fstat: %s", strerror(errno));
	/* Far enough that a change of the times shows in the clock. */
	(void)sleep(2);
	for (pass = 0; pass < 2; pass++) {
		map = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0);
		if (map == MAP_FAILED)
			die("mmap: %s", strerror(errno));
		for (i = 0; i < len; i++)
			if (map[i] != buf[i])
				die("byte %zu of a read mapping is wrong", i);
		if (msync(map, len, MS_SYNC) != 0)
			die("msync: %s", strerror(errno));
		if (munmap(map, len) != 0)
			die("munmap: %s", strerror(errno));
		if (fsync(fd) != 0)
			die("fsync: %s", strerror(errno));
		if (fstat(fd, &b) != 0)
			die("fstat: %s", strerror(errno));
		if (b.st_mtimespec.tv_sec != a.st_mtimespec.tv_sec ||
		    b.st_mtimespec.tv_nsec != a.st_mtimespec.tv_nsec)
			die("a read mapping changed the mtime (pass %d)",
			    pass);
		if (b.st_ctimespec.tv_sec != a.st_ctimespec.tv_sec ||
		    b.st_ctimespec.tv_nsec != a.st_ctimespec.tv_nsec)
			die("a read mapping changed the ctime (pass %d)",
			    pass);
		if (b.st_size != (off_t)len)
			die("a read mapping changed the size");
	}
	free(buf);
	(void)close(fd);
	(void)unlink(path);
	return 0;
}

/*
 * Stores through a mapping move the mtime: the first one by its fault, one
 * into a page already written back by the writing back (only the module:
 * see mapro).
 */
static int
cmd_mapw(const char *path)
{
	const size_t len = (size_t)pagesz();
	unsigned char *map;
	struct stat a, b;
	int fd, pass;

	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		die("open %s: %s", path, strerror(errno));
	if (ftruncate(fd, (off_t)len) != 0)
		die("ftruncate: %s", strerror(errno));
	map = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED)
		die("mmap: %s", strerror(errno));
	for (pass = 0; pass < 2; pass++) {
		if (fstat(fd, &a) != 0)
			die("fstat: %s", strerror(errno));
		(void)sleep(2);
		map[pass] = 'x';
		if (msync(map, len, MS_SYNC) != 0)
			die("msync: %s", strerror(errno));
		if (fsync(fd) != 0)
			die("fsync: %s", strerror(errno));
		if (fstat(fd, &b) != 0)
			die("fstat: %s", strerror(errno));
		if (b.st_mtimespec.tv_sec <= a.st_mtimespec.tv_sec)
			die("a store did not move the mtime (pass %d)", pass);
	}
	if (munmap(map, len) != 0)
		die("munmap: %s", strerror(errno));
	(void)close(fd);
	(void)unlink(path);
	return 0;
}

/*
 * A Unix domain socket bound to a name in the file system: bind(2) makes the
 * name with VOP_CREATE and a type of VSOCK, so the name must be a socket
 * (S_IFSOCK), and a connect(2) to it must reach the listening socket (a
 * regular file in its place answers ENOTSOCK).
 */
static int
cmd_sock(const char *path)
{
	struct sockaddr_un a;
	struct stat st;
	int s, c;

	(void)unlink(path);
	if ((s = socket(AF_UNIX, SOCK_STREAM, 0)) < 0)
		die("socket: %s", strerror(errno));
	memset(&a, 0, sizeof(a));
	a.sun_family = AF_UNIX;
	if (strlen(path) >= sizeof(a.sun_path))
		die("path too long for a socket name");
	(void)strlcpy(a.sun_path, path, sizeof(a.sun_path));
	if (bind(s, (struct sockaddr *)&a, sizeof(a)) != 0)
		die("bind %s: %s", path, strerror(errno));
	if (lstat(path, &st) != 0)
		die("lstat %s: %s", path, strerror(errno));
	if (!S_ISSOCK(st.st_mode))
		die("the name of a bound socket has mode %o, not a socket",
		    (unsigned)st.st_mode);
	if (listen(s, 1) != 0)
		die("listen: %s", strerror(errno));
	if ((c = socket(AF_UNIX, SOCK_STREAM, 0)) < 0)
		die("socket: %s", strerror(errno));
	if (connect(c, (struct sockaddr *)&a, sizeof(a)) != 0)
		die("connect %s: %s", path, strerror(errno));
	(void)close(c);
	(void)close(s);
	(void)unlink(path);
	return 0;
}

/* File handles: getfh, then the file goes and its inode comes back. */
static int
cmd_fh(const char *dir)
{
	char path[PATH_MAX], path2[PATH_MAX];
	struct stat st, st2;
	void *fh;
	size_t fhsize;
	int fd, i;

	(void)snprintf(path, sizeof(path), "%s/fh_a", dir);
	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || write(fd, "handle", 6) != 6)
		die("create %s: %s", path, strerror(errno));
	(void)close(fd);
	if (stat(path, &st) != 0)
		die("stat: %s", strerror(errno));
	fhsize = 0;
	if (getfh(path, NULL, &fhsize) != 0 && errno != E2BIG)
		die("getfh size: %s", strerror(errno));
	if (fhsize == 0)
		die("getfh gave no size");
	if ((fh = malloc(fhsize)) == NULL)
		die("malloc");
	if (getfh(path, fh, &fhsize) != 0)
		die("getfh: %s", strerror(errno));
	if (fhstat(fh, fhsize, &st2) != 0)
		die("fhstat of a live file: %s", strerror(errno));
	if (st2.st_ino != st.st_ino || st2.st_size != 6)
		die("fhstat answers for another file");
	if (unlink(path) != 0)
		die("unlink: %s", strerror(errno));
	/* The inode may be given again: many files, so that it is. */
	for (i = 0; i < 200; i++) {
		(void)snprintf(path2, sizeof(path2), "%s/fh_%d", dir, i);
		fd = open(path2, O_RDWR | O_CREAT | O_TRUNC, 0644);
		if (fd < 0)
			die("create %s: %s", path2, strerror(errno));
		(void)close(fd);
	}
	if (fhstat(fh, fhsize, &st2) == 0)
		die("fhstat of a deleted file answered (inode %ju)",
		    (uintmax_t)st2.st_ino);
	if (errno != ESTALE)
		die("fhstat of a deleted file: %s, not ESTALE",
		    strerror(errno));
	for (i = 0; i < 200; i++) {
		(void)snprintf(path2, sizeof(path2), "%s/fh_%d", dir, i);
		(void)unlink(path2);
	}
	free(fh);
	return 0;
}

/*
 * One system call of names, with the errno it must give: "failop OP ERRNAME
 * A [B]", OP one of rename, link, unlink, rmdir; "ren A B" is a rename that
 * must succeed.
 */
static int
cmd_failop(char **argv, int argc)
{
	static const struct {
		const char *name;
		int err;
	} errs[] = {
		{ "EINVAL", EINVAL }, { "ENOTEMPTY", ENOTEMPTY },
		{ "EPERM", EPERM }, { "EEXIST", EEXIST },
		{ "ENOTDIR", ENOTDIR }, { "EISDIR", EISDIR },
		{ "ENOENT", ENOENT }, { "EXDEV", EXDEV },
		{ "EBUSY", EBUSY }, { "EACCES", EACCES },
	};
	const char *op = argv[2], *a = argv[4], *b = argc > 5 ? argv[5] : NULL;
	size_t i;
	int want = -1, r;

	for (i = 0; i < sizeof(errs) / sizeof(errs[0]); i++)
		if (strcmp(argv[3], errs[i].name) == 0)
			want = errs[i].err;
	if (want < 0)
		die("unknown errno %s", argv[3]);
	errno = 0;
	if (strcmp(op, "rename") == 0 && b != NULL)
		r = rename(a, b);
	else if (strcmp(op, "link") == 0 && b != NULL)
		r = link(a, b);
	else if (strcmp(op, "unlink") == 0)
		r = unlink(a);
	else if (strcmp(op, "rmdir") == 0)
		r = rmdir(a);
	else
		die("bad failop");
	if (r == 0)
		die("%s %s succeeded, wanted %s", op, a, argv[3]);
	if (errno != want)
		die("%s %s: %s, wanted %s", op, a, strerror(errno), argv[3]);
	return 0;
}

int
main(int argc, char *argv[])
{
	struct {
		const char *name;
		int (*fn)(const char *);
	} cmds[] = {
		{ "coherence", cmd_coherence },
		{ "dirty", cmd_dirty },
		{ "dirtycheck", cmd_dirtycheck },
		{ "fill", cmd_fill },
		{ "fillstrict", cmd_fillstrict },
		{ "bigoff", cmd_bigoff },
		{ "fh", cmd_fh },
		{ "mapro", cmd_mapro },
		{ "mapw", cmd_mapw },
		{ "sock", cmd_sock },
	};
	size_t i;

	if (argc >= 5 && strcmp(argv[1], "failop") == 0)
		return cmd_failop(argv, argc);
	if (argc == 4 && strcmp(argv[1], "ren") == 0) {
		if (rename(argv[2], argv[3]) != 0)
			die("rename %s %s: %s", argv[2], argv[3],
			    strerror(errno));
		return 0;
	}
	if (argc != 3)
		die("usage: rump_helper command path");
	for (i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++)
		if (strcmp(argv[1], cmds[i].name) == 0)
			return cmds[i].fn(argv[2]);
	die("unknown command %s", argv[1]);
	return 1;
}
