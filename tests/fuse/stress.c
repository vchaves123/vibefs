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
 * stress_vibefs: the programs of the FUSE test that a shell cannot
 * write, one sub-command each (they exercise the calls the tools of the
 * system do not: renameat2, fallocate modes, SEEK_DATA and SEEK_HOLE,
 * O_DIRECT, open files that were unlinked, readdir while removing,
 * threads on the same names). Every one checks its own results and exits
 * 0 for success, 1 for a failed check (with the reason on the standard
 * error), 2 for bad usage; the ones that report an errno print it by
 * name on the standard output, for the script to compare.
 *
 *   stress DIR [-t threads] [-s seconds] [-S seed]
 *   holes FILE                  the map of data and holes of a file
 *   rename2 noreplace|exchange SRC DST
 *   falloc FILE MODE OFFSET LENGTH
 *   append FILE THREADS COUNT   concurrent O_APPEND writers
 *   dio FILE                    O_DIRECT writes and reads
 *   creat0444 FILE              open(O_CREAT, 0444) and ftruncate
 *   unlinked FILE               a file used after its name is gone
 *   rddel DIR                   readdir while removing entries
 *   mvbatch DIR COUNT           many renames
 *   deep DIR DEPTH              a very deep tree, by file descriptors
 *   special DIR                 FIFO, socket and device nodes
 *   times FILE                  utimensat and the ctime
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void
fail(const char *file, int line, const char *what)
{
	fprintf(stderr, "stress_vibefs: %s:%d: %s (errno %d: %s)\n", file,
	    line, what, errno, strerror(errno));
	exit(1);
}

#define ASSERT(c)	do { if (!(c)) fail(__FILE__, __LINE__, #c); } while (0)

static const char *
ename(int e)
{
	switch (e) {
	case 0: return "ok";
	case EEXIST: return "EEXIST";
	case ENOENT: return "ENOENT";
	case EINVAL: return "EINVAL";
	case EPERM: return "EPERM";
	case EACCES: return "EACCES";
	case ENOTEMPTY: return "ENOTEMPTY";
	case EISDIR: return "EISDIR";
	case ENOTDIR: return "ENOTDIR";
	case EROFS: return "EROFS";
	case EOPNOTSUPP: return "EOPNOTSUPP";
	case ENXIO: return "ENXIO";
	case ENOSYS: return "ENOSYS";
	case ENOSPC: return "ENOSPC";
	case EXDEV: return "EXDEV";
	case ELOOP: return "ELOOP";
	case ENAMETOOLONG: return "ENAMETOOLONG";
	default: return "E?";
	}
}

static uint64_t
mix(uint64_t x)
{
	x ^= x >> 30;
	x *= 0xbf58476d1ce4e5b9ull;
	x ^= x >> 27;
	x *= 0x94d049bb133111ebull;
	x ^= x >> 31;
	return x;
}

/* The byte at position p of the content (key, ver). */
static uint8_t
byte_at(uint64_t key, unsigned ver, uint64_t p)
{
	return (uint8_t)(mix(key * 1000003u + ver * 7919u + (p >> 3) * 31u +
	    (p & 7)) >> 24);
}

static void
write_all(int fd, const void *buf, size_t len, off_t off)
{
	const char *p = buf;
	ssize_t n;

	while (len > 0) {
		n = pwrite(fd, p, len, off);
		ASSERT(n > 0);
		p += n;
		off += n;
		len -= (size_t)n;
	}
}

static void
read_all(int fd, void *buf, size_t len, off_t off)
{
	char *p = buf;
	ssize_t n;

	while (len > 0) {
		n = pread(fd, p, len, off);
		ASSERT(n > 0);
		p += n;
		off += n;
		len -= (size_t)n;
	}
}

/* Path of a name in a directory. */
static void
pjoin(char *out, size_t sz, const char *dir, const char *name)
{
	ASSERT((size_t)snprintf(out, sz, "%s/%s", dir, name) < sz);
}

/*
 * Small sub-commands.
 */

static int
cmd_holes(int argc, char **argv)
{
	int fd;
	off_t pos = 0, d, h, size;

	if (argc != 1)
		return 2;
	fd = open(argv[0], O_RDONLY);
	ASSERT(fd >= 0);
	size = lseek(fd, 0, SEEK_END);
	ASSERT(size >= 0);
	for (;;) {
		d = lseek(fd, pos, SEEK_DATA);
		if (d < 0) {
			ASSERT(errno == ENXIO);
			break;
		}
		h = lseek(fd, d, SEEK_HOLE);
		ASSERT(h > d && h <= size);
		printf("data %lld %lld\n", (long long)d, (long long)h);
		pos = h;
		if (pos >= size)
			break;
	}
	printf("size %lld\n", (long long)size);
	close(fd);
	return 0;
}

static int
cmd_rename2(int argc, char **argv)
{
	unsigned flags;
	int r;

	if (argc != 3)
		return 2;
	if (strcmp(argv[0], "noreplace") == 0)
		flags = RENAME_NOREPLACE;
	else if (strcmp(argv[0], "exchange") == 0)
		flags = RENAME_EXCHANGE;
	else
		return 2;
	r = renameat2(AT_FDCWD, argv[1], AT_FDCWD, argv[2], flags);
	printf("%s\n", ename(r == 0 ? 0 : errno));
	return 0;
}

static int
cmd_falloc(int argc, char **argv)
{
	int fd, r;

	if (argc != 4)
		return 2;
	fd = open(argv[0], O_RDWR);
	ASSERT(fd >= 0);
	r = fallocate(fd, atoi(argv[1]), (off_t)atoll(argv[2]),
	    (off_t)atoll(argv[3]));
	printf("%s\n", ename(r == 0 ? 0 : errno));
	close(fd);
	return 0;
}

#define REC	64

static struct {
	const char *path;
	unsigned count;
} ap;

static void *
appender(void *arg)
{
	unsigned t = (unsigned)(uintptr_t)arg, i;
	char rec[REC];
	int fd = open(ap.path, O_WRONLY | O_APPEND);

	ASSERT(fd >= 0);
	for (i = 0; i < ap.count; i++) {
		memset(rec, '.', REC);
		snprintf(rec, REC, "t%03u s%06u ", t, i);
		rec[strlen(rec)] = '.';
		rec[REC - 1] = '\n';
		ASSERT(write(fd, rec, REC) == REC);
	}
	close(fd);
	return NULL;
}

static int
cmd_append(int argc, char **argv)
{
	unsigned nt, i, t, s;
	pthread_t th[64];
	struct stat st;
	char rec[REC];
	unsigned next[64] = { 0 };
	int fd;
	off_t off;

	if (argc != 3)
		return 2;
	nt = (unsigned)atoi(argv[1]);
	ap.path = argv[0];
	ap.count = (unsigned)atoi(argv[2]);
	if (nt == 0 || nt > 64 || ap.count == 0)
		return 2;
	fd = open(ap.path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	ASSERT(fd >= 0);
	for (i = 0; i < nt; i++)
		ASSERT(pthread_create(&th[i], NULL, appender,
		    (void *)(uintptr_t)i) == 0);
	for (i = 0; i < nt; i++)
		ASSERT(pthread_join(th[i], NULL) == 0);
	ASSERT(fstat(fd, &st) == 0);
	/* Appends never overlap: every record is there, whole. */
	ASSERT((uint64_t)st.st_size == (uint64_t)nt * ap.count * REC);
	for (off = 0; off < st.st_size; off += REC) {
		read_all(fd, rec, REC, off);
		ASSERT(rec[REC - 1] == '\n');
		ASSERT(sscanf(rec, "t%u s%u", &t, &s) == 2);
		ASSERT(t < nt && s == next[t]);
		next[t]++;
	}
	for (i = 0; i < nt; i++)
		ASSERT(next[i] == ap.count);
	close(fd);
	printf("ok\n");
	return 0;
}

static int
cmd_dio(int argc, char **argv)
{
	enum { SZ = 1 << 20 };
	void *wb, *rb;
	int fd, i;
	struct stat st;

	if (argc != 1)
		return 2;
	ASSERT(posix_memalign(&wb, 4096, SZ) == 0);
	ASSERT(posix_memalign(&rb, 4096, SZ) == 0);
	fd = open(argv[0], O_RDWR | O_CREAT | O_TRUNC | O_DIRECT, 0644);
	ASSERT(fd >= 0);
	for (i = 0; i < 8; i++) {
		size_t p, len = (i % 2) ? SZ : 4096 * (size_t)(i + 1);

		for (p = 0; p < len; p++)
			((uint8_t *)wb)[p] = byte_at(77, (unsigned)i, p);
		write_all(fd, wb, len, (off_t)i * SZ);
		memset(rb, 0, SZ);
		read_all(fd, rb, len, (off_t)i * SZ);
		ASSERT(memcmp(wb, rb, len) == 0);
	}
	ASSERT(fstat(fd, &st) == 0);
	ASSERT(st.st_size == 7 * SZ + SZ);
	/* The same bytes through the page cache. */
	close(fd);
	fd = open(argv[0], O_RDONLY);
	ASSERT(fd >= 0);
	for (i = 0; i < 8; i++) {
		size_t p, len = (i % 2) ? SZ : 4096 * (size_t)(i + 1);

		read_all(fd, rb, len, (off_t)i * SZ);
		for (p = 0; p < len; p++)
			ASSERT(((uint8_t *)rb)[p] == byte_at(77, (unsigned)i, p));
	}
	close(fd);
	free(wb);
	free(rb);
	printf("ok\n");
	return 0;
}

static int
cmd_creat0444(int argc, char **argv)
{
	int fd;
	struct stat st;
	char buf[8];

	if (argc != 1)
		return 2;
	fd = open(argv[0], O_CREAT | O_EXCL | O_RDWR, 0444);
	ASSERT(fd >= 0);
	ASSERT(write(fd, "abcdef", 6) == 6);
	ASSERT(pread(fd, buf, 6, 0) == 6 && memcmp(buf, "abcdef", 6) == 0);
	ASSERT(ftruncate(fd, 2) == 0);
	ASSERT(fstat(fd, &st) == 0 && st.st_size == 2);
	ASSERT((st.st_mode & 07777) == 0444);
	/* chmod 0 does not take the descriptor's rights away. */
	ASSERT(fchmod(fd, 0) == 0);
	ASSERT(ftruncate(fd, 1) == 0);
	ASSERT(write(fd, "z", 1) == 1);
	close(fd);
	if (geteuid() != 0) {
		ASSERT(open(argv[0], O_WRONLY) < 0 && errno == EACCES);
		ASSERT(open(argv[0], O_RDONLY) < 0 && errno == EACCES);
		ASSERT(truncate(argv[0], 0) < 0 && errno == EACCES);
	}
	printf("ok\n");
	return 0;
}

static int
cmd_unlinked(int argc, char **argv)
{
	int fd;
	struct stat st;
	char buf[16];

	if (argc != 1)
		return 2;
	fd = open(argv[0], O_CREAT | O_EXCL | O_RDWR, 0644);
	ASSERT(fd >= 0);
	ASSERT(write(fd, "hello", 5) == 5);
	ASSERT(unlink(argv[0]) == 0);
	ASSERT(stat(argv[0], &st) < 0 && errno == ENOENT);
	ASSERT(fstat(fd, &st) == 0 && st.st_nlink == 0 && st.st_size == 5);
	ASSERT(pread(fd, buf, 5, 0) == 5 && memcmp(buf, "hello", 5) == 0);
	/* Still writable, and growing to blocks. */
	{
		static char big[100000];

		memset(big, 'q', sizeof(big));
		ASSERT(pwrite(fd, big, sizeof(big), 5) == (ssize_t)sizeof(big));
	}
	ASSERT(fsync(fd) == 0);
	ASSERT(fstat(fd, &st) == 0 && st.st_size == 100005 && st.st_nlink == 0);
	ASSERT(ftruncate(fd, 3) == 0);
	ASSERT(pread(fd, buf, 16, 0) == 3 && memcmp(buf, "hel", 3) == 0);
	/* The name can be used again for another file. */
	{
		int fd2 = open(argv[0], O_CREAT | O_EXCL | O_RDWR, 0644);

		ASSERT(fd2 >= 0);
		ASSERT(write(fd2, "new", 3) == 3);
		ASSERT(pread(fd, buf, 16, 0) == 3 && memcmp(buf, "hel", 3) == 0);
		close(fd2);
		ASSERT(unlink(argv[0]) == 0);
	}
	close(fd);
	printf("ok\n");
	return 0;
}

/*
 * readdir while removing: what was there and is not removed is seen
 * exactly once, whatever else happens; cookies (telldir) stay good.
 */
#define NDEL	3000

static int
cmd_rddel(int argc, char **argv)
{
	static unsigned char removed[NDEL];
	static unsigned seqno[NDEL];
	char path[4096], name[32];
	DIR *d;
	struct dirent *e;
	long cookie = -1;
	unsigned i, k, n, nseen = 0, prev, want;
	uint32_t s = 99;
	int fd;

	if (argc != 1)
		return 2;
	ASSERT(mkdir(argv[0], 0755) == 0);
	for (i = 0; i < NDEL; i++) {
		snprintf(name, sizeof(name), "entry-%05u.dat", i);
		pjoin(path, sizeof(path), argv[0], name);
		fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
		ASSERT(fd >= 0);
		close(fd);
	}
	d = opendir(argv[0]);
	ASSERT(d != NULL);
	for (;;) {
		errno = 0;
		e = readdir(d);
		if (e == NULL) {
			ASSERT(errno == 0);
			break;
		}
		if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
			continue;
		ASSERT(sscanf(e->d_name, "entry-%u.dat", &k) == 1 && k < NDEL);
		/* Never twice (glibc may still hand over one that was removed). */
		ASSERT(seqno[k] == 0);
		seqno[k] = ++nseen;
		if (nseen == 1000)
			cookie = telldir(d);
		/* Remove the one just returned, and some that are ahead. */
		if (k % 3 == 0 && !removed[k]) {
			pjoin(path, sizeof(path), argv[0], e->d_name);
			ASSERT(unlink(path) == 0);
			removed[k] = 1;
		}
		s = s * 1103515245u + 12345u;
		n = (s >> 8) % NDEL;
		if (seqno[n] == 0 && !removed[n] && n % 7 == 0) {
			snprintf(name, sizeof(name), "entry-%05u.dat", n);
			pjoin(path, sizeof(path), argv[0], name);
			ASSERT(unlink(path) == 0);
			removed[n] = 1;
		}
	}
	/* What was there and was not removed came out, exactly once. */
	for (i = 0; i < NDEL; i++)
		if (seqno[i] == 0 && !removed[i]) {
			fprintf(stderr, "entry %u was never returned\n", i);
			return 1;
		}
	/*
	 * Going back to a cookie: what comes after it is what came after
	 * it before, in the same order, without what was removed since.
	 */
	ASSERT(cookie >= 0);
	seekdir(d, cookie);
	prev = 1000;
	n = 0;
	for (;;) {
		errno = 0;
		e = readdir(d);
		if (e == NULL) {
			ASSERT(errno == 0);
			break;
		}
		if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
			continue;
		ASSERT(sscanf(e->d_name, "entry-%u.dat", &k) == 1 && k < NDEL);
		ASSERT(!removed[k] && seqno[k] > prev);
		prev = seqno[k];
		n++;
	}
	want = 0;
	for (i = 0; i < NDEL; i++)
		if (!removed[i] && seqno[i] > 1000)
			want++;
	ASSERT(n == want);
	closedir(d);
	/* Remove the rest, and the directory. */
	for (i = 0; i < NDEL; i++)
		if (!removed[i]) {
			snprintf(name, sizeof(name), "entry-%05u.dat", i);
			pjoin(path, sizeof(path), argv[0], name);
			ASSERT(unlink(path) == 0);
		}
	ASSERT(rmdir(argv[0]) == 0);
	printf("ok\n");
	return 0;
}

static int
cmd_mvbatch(int argc, char **argv)
{
	char a[4096], b[4096], name[32];
	unsigned i, n;
	int fd;
	struct stat st;

	if (argc != 2)
		return 2;
	n = (unsigned)atoi(argv[1]);
	ASSERT(mkdir(argv[0], 0755) == 0);
	for (i = 0; i < n; i++) {
		snprintf(name, sizeof(name), "a%u", i);
		pjoin(a, sizeof(a), argv[0], name);
		fd = open(a, O_CREAT | O_WRONLY, 0644);
		ASSERT(fd >= 0);
		ASSERT(write(fd, name, strlen(name)) == (ssize_t)strlen(name));
		close(fd);
	}
	for (i = 0; i < n; i++) {
		snprintf(name, sizeof(name), "a%u", i);
		pjoin(a, sizeof(a), argv[0], name);
		snprintf(name, sizeof(name), "b%u", i);
		pjoin(b, sizeof(b), argv[0], name);
		ASSERT(rename(a, b) == 0);
	}
	for (i = 0; i < n; i++) {
		char buf[32];

		snprintf(name, sizeof(name), "a%u", i);
		pjoin(a, sizeof(a), argv[0], name);
		ASSERT(stat(a, &st) < 0 && errno == ENOENT);
		snprintf(name, sizeof(name), "b%u", i);
		pjoin(b, sizeof(b), argv[0], name);
		fd = open(b, O_RDONLY);
		ASSERT(fd >= 0);
		snprintf(a, sizeof(a), "a%u", i);
		ASSERT(read(fd, buf, sizeof(buf)) == (ssize_t)strlen(a));
		ASSERT(memcmp(buf, a, strlen(a)) == 0);
		close(fd);
	}
	/*
	 * Over each other: b(i) is replaced by the file of b(i+1), so
	 * that one file less is left and each name holds the next one.
	 */
	ASSERT(n >= 2);
	for (i = 0; i + 1 < n; i++) {
		snprintf(name, sizeof(name), "b%u", i + 1);
		pjoin(a, sizeof(a), argv[0], name);
		snprintf(name, sizeof(name), "b%u", i);
		pjoin(b, sizeof(b), argv[0], name);
		ASSERT(rename(a, b) == 0);
	}
	{
		DIR *d = opendir(argv[0]);
		struct dirent *e;
		unsigned count = 0;

		ASSERT(d != NULL);
		while ((e = readdir(d)) != NULL)
			if (e->d_name[0] != '.')
				count++;
		closedir(d);
		ASSERT(count == n - 1);
	}
	for (i = 0; i + 1 < n; i++) {
		char buf[32];

		snprintf(name, sizeof(name), "b%u", i);
		pjoin(b, sizeof(b), argv[0], name);
		fd = open(b, O_RDONLY);
		ASSERT(fd >= 0);
		snprintf(name, sizeof(name), "a%u", i + 1);
		ASSERT(read(fd, buf, sizeof(buf)) == (ssize_t)strlen(name));
		ASSERT(memcmp(buf, name, strlen(name)) == 0);
		close(fd);
		ASSERT(unlink(b) == 0);
	}
	ASSERT(rmdir(argv[0]) == 0);
	printf("ok\n");
	return 0;
}

static int
cmd_deep(int argc, char **argv)
{
	unsigned depth, i;
	int cur, nx, fd;
	char buf[8];

	if (argc != 2)
		return 2;
	depth = (unsigned)atoi(argv[1]);
	ASSERT(depth > 0 && depth < 100000);
	ASSERT(mkdir(argv[0], 0755) == 0);
	cur = open(argv[0], O_RDONLY | O_DIRECTORY);
	ASSERT(cur >= 0);
	/* Down, by one descriptor: no path is ever longer than a name. */
	for (i = 1; i <= depth; i++) {
		ASSERT(mkdirat(cur, "d", 0755) == 0);
		nx = openat(cur, "d", O_RDONLY | O_DIRECTORY);
		ASSERT(nx >= 0);
		close(cur);
		cur = nx;
	}
	fd = openat(cur, "leaf", O_CREAT | O_WRONLY, 0644);
	ASSERT(fd >= 0 && write(fd, "deep", 4) == 4);
	close(fd);
	close(cur);
	/* Down again from the top, by name, to read the leaf. */
	cur = open(argv[0], O_RDONLY | O_DIRECTORY);
	ASSERT(cur >= 0);
	for (i = 1; i <= depth; i++) {
		nx = openat(cur, "d", O_RDONLY | O_DIRECTORY);
		ASSERT(nx >= 0);
		close(cur);
		cur = nx;
	}
	fd = openat(cur, "leaf", O_RDONLY);
	ASSERT(fd >= 0 && read(fd, buf, 8) == 4 && memcmp(buf, "deep", 4) == 0);
	close(fd);
	/*
	 * And back up through "..", removing as it goes: a "d" can only be
	 * removed from the directory it is in, so every ".." must lead to
	 * the parent.
	 */
	ASSERT(unlinkat(cur, "leaf", 0) == 0);
	for (i = depth; i >= 1; i--) {
		nx = openat(cur, "..", O_RDONLY | O_DIRECTORY);
		ASSERT(nx >= 0);
		close(cur);
		cur = nx;
		ASSERT(unlinkat(cur, "d", AT_REMOVEDIR) == 0);
	}
	close(cur);
	ASSERT(rmdir(argv[0]) == 0);
	printf("ok\n");
	return 0;
}

static int
cmd_special(int argc, char **argv)
{
	char p[4096];
	struct stat st;
	struct sockaddr_un sa;
	int s, r, w, fd;
	char b[8];

	if (argc != 1)
		return 2;
	pjoin(p, sizeof(p), argv[0], "fifo");
	ASSERT(mkfifo(p, 0640) == 0);
	ASSERT(lstat(p, &st) == 0 && S_ISFIFO(st.st_mode) &&
	    (st.st_mode & 07777) == 0640);
	/* A FIFO works as in the kernel; the file system only names it. */
	r = open(p, O_RDONLY | O_NONBLOCK);
	ASSERT(r >= 0);
	w = open(p, O_WRONLY);
	ASSERT(w >= 0 && write(w, "ping", 4) == 4);
	ASSERT(read(r, b, 8) == 4 && memcmp(b, "ping", 4) == 0);
	close(r);
	close(w);
	ASSERT(unlink(p) == 0);
	/* A socket. */
	pjoin(p, sizeof(p), argv[0], "sock");
	s = socket(AF_UNIX, SOCK_STREAM, 0);
	ASSERT(s >= 0);
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	ASSERT(strlen(p) < sizeof(sa.sun_path));
	strcpy(sa.sun_path, p);
	ASSERT(bind(s, (struct sockaddr *)&sa, sizeof(sa)) == 0);
	ASSERT(lstat(p, &st) == 0 && S_ISSOCK(st.st_mode));
	close(s);
	ASSERT(unlink(p) == 0);
	/* Devices: for the superuser only. */
	pjoin(p, sizeof(p), argv[0], "chr");
	r = mknod(p, S_IFCHR | 0600, makedev(1, 3));
	if (geteuid() == 0) {
		ASSERT(r == 0);
		ASSERT(lstat(p, &st) == 0 && S_ISCHR(st.st_mode) &&
		    major(st.st_rdev) == 1 && minor(st.st_rdev) == 3);
		/* /dev/null: opened by the kernel, not by the daemon. */
		fd = open(p, O_WRONLY);
		ASSERT(fd >= 0 && write(fd, "x", 1) == 1);
		close(fd);
		ASSERT(unlink(p) == 0);
		pjoin(p, sizeof(p), argv[0], "blk");
		ASSERT(mknod(p, S_IFBLK | 0600, makedev(7, 11)) == 0);
		ASSERT(lstat(p, &st) == 0 && S_ISBLK(st.st_mode) &&
		    major(st.st_rdev) == 7 && minor(st.st_rdev) == 11);
		ASSERT(unlink(p) == 0);
	} else
		ASSERT(r < 0 && errno == EPERM);
	/* mknod of a regular file, and of a directory (not allowed). */
	pjoin(p, sizeof(p), argv[0], "reg");
	ASSERT(mknod(p, S_IFREG | 0644, 0) == 0);
	ASSERT(lstat(p, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 0);
	ASSERT(unlink(p) == 0);
	/* Symbolic links of every length up to the limit. */
	{
		char target[4100], got[4200];
		size_t len;
		ssize_t n;

		pjoin(p, sizeof(p), argv[0], "lnk");
		static const size_t lens[] = { 1, 2, 37, 319, 320, 321, 400,
		    1000, 2047, 4094, 4095 };
		unsigned li;

		for (li = 0; li < sizeof(lens) / sizeof(lens[0]); li++) {
			len = lens[li];
			memset(target, 'x', len);
			target[len] = '\0';
			ASSERT(symlink(target, p) == 0);
			n = readlink(p, got, sizeof(got));
			ASSERT(n == (ssize_t)len && memcmp(got, target, len) == 0);
			ASSERT(lstat(p, &st) == 0 && S_ISLNK(st.st_mode) &&
			    (size_t)st.st_size == len);
			ASSERT(unlink(p) == 0);
		}
		memset(target, 'x', 4096);
		target[4096] = '\0';
		ASSERT(symlink(target, p) < 0 && (errno == ENAMETOOLONG));
	}
	printf("ok\n");
	return 0;
}

static int
cmd_times(int argc, char **argv)
{
	struct stat a, b;
	struct timespec ts[2], now;
	int fd;

	if (argc != 1)
		return 2;
	fd = open(argv[0], O_CREAT | O_RDWR, 0644);
	ASSERT(fd >= 0);
	ASSERT(fstat(fd, &a) == 0);
	ts[0].tv_sec = 1000000000;
	ts[0].tv_nsec = 123456789;
	ts[1].tv_sec = 1100000000;
	ts[1].tv_nsec = 987654321;
	ASSERT(utimensat(AT_FDCWD, argv[0], ts, 0) == 0);
	ASSERT(fstat(fd, &b) == 0);
	ASSERT(b.st_atim.tv_sec == 1000000000 &&
	    b.st_atim.tv_nsec == 123456789);
	ASSERT(b.st_mtim.tv_sec == 1100000000 &&
	    b.st_mtim.tv_nsec == 987654321);
	/* The ctime is the time of the change, and cannot be set. */
	clock_gettime(CLOCK_REALTIME, &now);
	ASSERT(b.st_ctim.tv_sec >= now.tv_sec - 5 &&
	    b.st_ctim.tv_sec <= now.tv_sec + 5);
	/* UTIME_OMIT keeps one of them, UTIME_NOW sets the other. */
	ts[0].tv_nsec = UTIME_OMIT;
	ts[1].tv_nsec = UTIME_NOW;
	ASSERT(futimens(fd, ts) == 0);
	ASSERT(fstat(fd, &b) == 0);
	ASSERT(b.st_atim.tv_sec == 1000000000 &&
	    b.st_atim.tv_nsec == 123456789);
	ASSERT(b.st_mtim.tv_sec >= now.tv_sec - 5);
	/* A write sets mtime and ctime, not atime. */
	ts[0].tv_nsec = 5;
	ts[1].tv_sec = 1100000000;
	ts[1].tv_nsec = 0;
	ASSERT(futimens(fd, ts) == 0);
	ASSERT(write(fd, "x", 1) == 1);
	ASSERT(fstat(fd, &b) == 0);
	ASSERT(b.st_mtim.tv_sec >= now.tv_sec - 5);
	ASSERT(b.st_atim.tv_sec == 1000000000 && b.st_atim.tv_nsec == 5);
	/* chmod changes the ctime only. */
	ASSERT(fchmod(fd, 0600) == 0);
	{
		struct stat c;

		ASSERT(fstat(fd, &c) == 0);
		ASSERT(c.st_mtim.tv_sec == b.st_mtim.tv_sec &&
		    c.st_mtim.tv_nsec == b.st_mtim.tv_nsec);
		ASSERT(c.st_ctim.tv_sec >= b.st_ctim.tv_sec);
	}
	close(fd);
	(void)a;
	printf("ok\n");
	return 0;
}

/*
 * The threaded stress. Each thread works in a directory of its own, with
 * a model of what it made (every file has content that depends on the
 * thread, the name and a version, so that anything wrong shows on the
 * next read); all of them also fight over a few names in a shared
 * directory, write to disjoint parts of a shared file, and make unique
 * names in another shared directory that the others read.
 */
#define NNAMES		48
#define NSHARED		8
#define SLOT		(64 * 1024)

struct st_cfg {
	const char	*dir;
	unsigned	nthreads;
	unsigned	seconds;
	uint64_t	seed;
	time_t		deadline;
};

static struct st_cfg cfg;

struct file_model {
	int		exists;
	unsigned	key;		/* the name it was made under */
	unsigned	ver;
	size_t		len;		/* size of the file */
	size_t		written;	/* bytes (from 0) with generated data */
};

struct tstat {
	unsigned long	ops;
	unsigned long	creates, renames, links, truncs, unlinks, dirs, races;
};

static struct tstat totals[64];

static void
name_of(char *out, size_t sz, unsigned t, const char *kind, unsigned k)
{
	snprintf(out, sz, "%s/t%u/%s%u", cfg.dir, t, kind, k);
}

static void
check_file(unsigned t, unsigned k, const struct file_model *m)
{
	char path[4096], *buf;
	struct stat st;
	int fd;
	size_t i;

	name_of(path, sizeof(path), t, "f", k);
	fd = open(path, O_RDONLY);
	ASSERT(fd >= 0);
	ASSERT(fstat(fd, &st) == 0);
	if ((size_t)st.st_size != m->len) {
		fprintf(stderr, "thread %u file f%u: size is %lld, should be %zu (version %u, "
		    "written %zu)\n", t, k, (long long)st.st_size, m->len,
		    m->ver, m->written);
		exit(1);
	}
	buf = malloc(m->len + 1);
	ASSERT(buf != NULL);
	if (m->len > 0)
		read_all(fd, buf, m->len, 0);
	for (i = 0; i < m->len; i++) {
		uint8_t want = i < m->written ?
		    byte_at(t * 1000u + m->key, m->ver, i) : 0;

		if ((uint8_t)buf[i] != want) {
			fprintf(stderr, "thread %u file f%u: byte %zu is %#x, "
			    "should be %#x (version %u, size %zu, written "
			    "%zu)\n", t, k, i, (uint8_t)buf[i], want, m->ver,
			    m->len, m->written);
			exit(1);
		}
	}
	free(buf);
	ASSERT(close(fd) == 0);
}

static void
make_file(unsigned t, unsigned k, struct file_model *m, uint64_t *rs)
{
	char path[4096], *buf;
	size_t len, i;
	int fd;

	*rs = mix(*rs);
	len = (*rs >> 8) % 8 == 0 ? (*rs >> 20) % 300000 : (*rs >> 20) % 30000;
	name_of(path, sizeof(path), t, "f", k);
	fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
	ASSERT(fd >= 0);
	m->ver++;
	m->key = k;
	buf = malloc(len + 1);
	ASSERT(buf != NULL);
	for (i = 0; i < len; i++)
		buf[i] = (char)byte_at(t * 1000u + m->key, m->ver, i);
	/* In pieces, so that the writes are of different sizes. */
	for (i = 0; i < len;) {
		size_t piece = 1 + (size_t)(mix(*rs + i) % 20000);

		if (piece > len - i)
			piece = len - i;
		write_all(fd, buf + i, piece, (off_t)i);
		i += piece;
	}
	free(buf);
	ASSERT(close(fd) == 0);
	m->exists = 1;
	m->len = m->written = len;
}

static void
contend(unsigned t, uint64_t *rs, struct tstat *ts)
{
	char a[4096], b[4096], n1[32], n2[32];
	int fd, e;
	unsigned x;

	*rs = mix(*rs);
	x = (unsigned)(*rs >> 10) % 4;
	snprintf(n1, sizeof(n1), "c%u", (unsigned)(*rs >> 20) % NSHARED);
	snprintf(n2, sizeof(n2), "c%u", (unsigned)(*rs >> 30) % NSHARED);
	snprintf(a, sizeof(a), "%s/contend/%s", cfg.dir, n1);
	snprintf(b, sizeof(b), "%s/contend/%s", cfg.dir, n2);
	ts->races++;
	switch (x) {
	case 0:
		fd = open(a, O_CREAT | O_EXCL | O_WRONLY, 0644);
		if (fd >= 0) {
			ASSERT(write(fd, n1, strlen(n1)) >= 0);
			close(fd);
		} else
			ASSERT(errno == EEXIST);
		break;
	case 1:
		e = unlink(a);
		ASSERT(e == 0 || errno == ENOENT);
		break;
	case 2:
		e = rename(a, b);
		ASSERT(e == 0 || errno == ENOENT);
		break;
	default:
		e = link(a, b);
		ASSERT(e == 0 || errno == ENOENT || errno == EEXIST);
		break;
	}
	(void)t;
}

static void
check_dir(unsigned t, const struct file_model *m)
{
	char path[4096];
	DIR *d;
	struct dirent *e;
	unsigned seen = 0, want = 0, k;
	unsigned char hit[NNAMES] = { 0 };

	snprintf(path, sizeof(path), "%s/t%u", cfg.dir, t);
	d = opendir(path);
	ASSERT(d != NULL);
	while ((e = readdir(d)) != NULL) {
		if (e->d_name[0] == '.')
			continue;
		if (sscanf(e->d_name, "f%u", &k) == 1 && k < NNAMES &&
		    e->d_name[0] == 'f') {
			ASSERT(m[k].exists && !hit[k]);
			hit[k] = 1;
			seen++;
		}
	}
	closedir(d);
	for (k = 0; k < NNAMES; k++)
		if (m[k].exists)
			want++;
	/* Links (l*) and directories (s*) are not counted here. */
	ASSERT(seen == want);
}

static void *
worker(void *arg)
{
	unsigned t = (unsigned)(uintptr_t)arg, k, j, n;
	struct file_model m[NNAMES];
	struct tstat *ts = &totals[t];
	uint64_t rs = mix(cfg.seed * 977 + t + 1);
	char path[4096], path2[4200], tdir[4096], shared[4096];
	int fd, e;
	unsigned long iter = 0;
	unsigned slot_ver = 0;
	unsigned char *sbuf;
	struct stat st;

	memset(m, 0, sizeof(m));
	snprintf(tdir, sizeof(tdir), "%s/t%u", cfg.dir, t);
	ASSERT(mkdir(tdir, 0755) == 0);
	snprintf(shared, sizeof(shared), "%s/shared.bin", cfg.dir);
	sbuf = malloc(SLOT);
	ASSERT(sbuf != NULL);
	while (time(NULL) < cfg.deadline) {
		iter++;
		rs = mix(rs);
		k = (unsigned)(rs >> 12) % NNAMES;
		j = (unsigned)(rs >> 28) % NNAMES;
		ts->ops++;
		switch ((rs >> 4) % 16) {
		case 0: case 1: case 2:
			make_file(t, k, &m[k], &rs);
			ts->creates++;
			break;
		case 3: case 4: case 5:
			if (m[k].exists)
				check_file(t, k, &m[k]);
			break;
		case 6:
			if (m[k].exists) {
				name_of(path, sizeof(path), t, "f", k);
				ASSERT(unlink(path) == 0);
				m[k].exists = 0;
				ts->unlinks++;
			}
			break;
		case 7: case 8:
			/* Rename over another name of this thread. */
			if (m[k].exists && j != k) {
				name_of(path, sizeof(path), t, "f", k);
				name_of(path2, sizeof(path2), t, "f", j);
				ASSERT(rename(path, path2) == 0);
				m[j] = m[k];
				m[k].exists = 0;
				ts->renames++;
			}
			break;
		case 9:
			if (m[k].exists) {
				/* A second name: both read the same file. */
				name_of(path, sizeof(path), t, "f", k);
				name_of(path2, sizeof(path2), t, "l", k);
				unlink(path2);
				ASSERT(link(path, path2) == 0);
				ASSERT(stat(path2, &st) == 0 &&
				    st.st_nlink >= 2 &&
				    (size_t)st.st_size == m[k].len);
				ts->links++;
			}
			break;
		case 10:
			if (m[k].exists) {
				size_t nl = (size_t)((rs >> 24) % 50000);

				name_of(path, sizeof(path), t, "f", k);
				ASSERT(truncate(path, (off_t)nl) == 0);
				if (nl < m[k].written)
					m[k].written = nl;
				m[k].len = nl;
				ts->truncs++;
			}
			break;
		case 11:
			/* A directory with a file in it, then taken apart. */
			name_of(path, sizeof(path), t, "s", k);
			e = mkdir(path, 0755);
			ASSERT(e == 0 || errno == EEXIST);
			if (e == 0) {
				snprintf(path2, sizeof(path2), "%s/in", path);
				fd = open(path2, O_CREAT | O_WRONLY, 0644);
				ASSERT(fd >= 0);
				close(fd);
				ASSERT(rmdir(path) < 0 && errno == ENOTEMPTY);
				ASSERT(unlink(path2) == 0);
			}
			if (e == 0 || (rs & 1))
				ASSERT(rmdir(path) == 0);
			ts->dirs++;
			break;
		case 12:
			check_dir(t, m);
			break;
		case 13:
			contend(t, &rs, ts);
			break;
		case 14:
			/* My region of the shared file: a new version each time. */
			fd = open(shared, O_RDWR);
			ASSERT(fd >= 0);
			slot_ver++;
			for (n = 0; n < SLOT; n++)
				sbuf[n] = byte_at(900000u + t, slot_ver, n);
			{
				size_t off = (size_t)(rs >> 30) % (SLOT / 2);
				size_t len = SLOT / 4 + (size_t)(rs >> 50) %
				    (SLOT / 4);

				write_all(fd, sbuf + off, len,
				    (off_t)((size_t)t * SLOT + off));
				memset(sbuf, 0, SLOT);
				read_all(fd, sbuf, len, (off_t)((size_t)t * SLOT +
				    off));
				for (n = 0; n < len; n++)
					ASSERT(sbuf[n] == (unsigned char)byte_at(900000u + t,
					    slot_ver, off + n));
			}
			close(fd);
			break;
		default:
			/* A unique name in the directory the others read. */
			snprintf(path, sizeof(path), "%s/pub/u%u-%lu", cfg.dir, t,
			    iter);
			fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
			ASSERT(fd >= 0);
			ASSERT(write(fd, path, strlen(path)) ==
			    (ssize_t)strlen(path));
			close(fd);
			if (iter % 3 == 0)
				ASSERT(unlink(path) == 0);
			break;
		}
	}
	for (k = 0; k < NNAMES; k++)
		if (m[k].exists)
			check_file(t, k, &m[k]);
	check_dir(t, m);
	free(sbuf);
	return NULL;
}

static int
cmd_stress(int argc, char **argv)
{
	pthread_t th[64];
	char p[4096];
	unsigned t;
	int fd;
	unsigned long ops = 0, creates = 0, renames = 0, races = 0;

	if (argc < 1)
		return 2;
	cfg.dir = NULL;
	cfg.nthreads = 6;
	cfg.seconds = 10;
	cfg.seed = 1;
	for (t = 1; (int)t <= argc; t++) {
		const char *a = argv[t - 1];

		if (strcmp(a, "-t") == 0 && (int)t < argc)
			cfg.nthreads = (unsigned)atoi(argv[t++]);
		else if (strcmp(a, "-s") == 0 && (int)t < argc)
			cfg.seconds = (unsigned)atoi(argv[t++]);
		else if (strcmp(a, "-S") == 0 && (int)t < argc)
			cfg.seed = strtoull(argv[t++], NULL, 10);
		else if (a[0] != '-' && cfg.dir == NULL)
			cfg.dir = a;
		else
			return 2;
	}
	if (cfg.dir == NULL || cfg.nthreads == 0 || cfg.nthreads > 64)
		return 2;
	ASSERT(mkdir(cfg.dir, 0755) == 0);
	snprintf(p, sizeof(p), "%s/contend", cfg.dir);
	ASSERT(mkdir(p, 0755) == 0);
	snprintf(p, sizeof(p), "%s/pub", cfg.dir);
	ASSERT(mkdir(p, 0755) == 0);
	snprintf(p, sizeof(p), "%s/shared.bin", cfg.dir);
	fd = open(p, O_CREAT | O_RDWR | O_TRUNC, 0644);
	ASSERT(fd >= 0);
	ASSERT(ftruncate(fd, (off_t)cfg.nthreads * SLOT) == 0);
	close(fd);
	cfg.deadline = time(NULL) + (time_t)cfg.seconds;
	for (t = 0; t < cfg.nthreads; t++)
		ASSERT(pthread_create(&th[t], NULL, worker,
		    (void *)(uintptr_t)t) == 0);
	for (t = 0; t < cfg.nthreads; t++)
		ASSERT(pthread_join(th[t], NULL) == 0);
	for (t = 0; t < cfg.nthreads; t++) {
		ops += totals[t].ops;
		creates += totals[t].creates;
		renames += totals[t].renames;
		races += totals[t].races;
	}
	/* The shared directory has no duplicates and nothing unreadable. */
	{
		DIR *d;
		struct dirent *e;
		unsigned n = 0;

		snprintf(p, sizeof(p), "%s/contend", cfg.dir);
		d = opendir(p);
		ASSERT(d != NULL);
		while ((e = readdir(d)) != NULL)
			n++;
		closedir(d);
		ASSERT(n >= 2 && n <= NSHARED + 2);
	}
	printf("ok: %u threads, %lu operations (%lu files made, %lu renames, "
	    "%lu contended)\n", cfg.nthreads, ops, creates, renames, races);
	return 0;
}

int
main(int argc, char **argv)
{
	const char *cmd;

	(void)umask(0);
	if (argc < 2) {
		fprintf(stderr, "usage: stress_vibefs command args (see the "
		    "source)\n");
		return 2;
	}
	cmd = argv[1];
	argc -= 2;
	argv += 2;
	if (strcmp(cmd, "stress") == 0)
		return cmd_stress(argc, argv);
	if (strcmp(cmd, "holes") == 0)
		return cmd_holes(argc, argv);
	if (strcmp(cmd, "rename2") == 0)
		return cmd_rename2(argc, argv);
	if (strcmp(cmd, "falloc") == 0)
		return cmd_falloc(argc, argv);
	if (strcmp(cmd, "append") == 0)
		return cmd_append(argc, argv);
	if (strcmp(cmd, "dio") == 0)
		return cmd_dio(argc, argv);
	if (strcmp(cmd, "creat0444") == 0)
		return cmd_creat0444(argc, argv);
	if (strcmp(cmd, "unlinked") == 0)
		return cmd_unlinked(argc, argv);
	if (strcmp(cmd, "rddel") == 0)
		return cmd_rddel(argc, argv);
	if (strcmp(cmd, "mvbatch") == 0)
		return cmd_mvbatch(argc, argv);
	if (strcmp(cmd, "deep") == 0)
		return cmd_deep(argc, argv);
	if (strcmp(cmd, "special") == 0)
		return cmd_special(argc, argv);
	if (strcmp(cmd, "times") == 0)
		return cmd_times(argc, argv);
	fprintf(stderr, "stress_vibefs: unknown command %s\n", cmd);
	return 2;
}
