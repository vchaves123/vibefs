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
 * The reads of a file through the page cache against what writes, mappings,
 * size changes and the clock do to it. usage: cache_helper DIR
 * Prints what failed and exits 1, or "cache_helper: ok" and exits 0.
 */
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>

#include <err.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int bad;

#define CHECK(c) do { if (!(c)) { printf("cache_helper: FAILED: %s (line %d)\n", #c, __LINE__); bad = 1; } } while (0)

static int
mkfile(const char *dir, const char *name, size_t len)
{
	char path[1024], *buf;
	int fd;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		err(2, "open %s", path);
	buf = malloc(len);
	memset(buf, 'a', len);
	if (write(fd, buf, len) != (ssize_t)len)
		err(2, "write");
	free(buf);
	return fd;
}

int
main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : ".";
	struct stat sb;
	struct timeval tv[2];
	char path[1024], c, big[100000];
	unsigned char *p;
	int fd, i;

	/* 1. a store through a mapping past the end, then the file grows */
	fd = mkfile(dir, "tail", 5000);
	p = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED)
		err(2, "mmap");
	p[6000] = 'x';
	CHECK(ftruncate(fd, 8192) == 0);
	CHECK(pread(fd, &c, 1, 6000) == 1 && c == 0);
	CHECK(pread(fd, &c, 1, 4999) == 1 && c == 'a');
	munmap(p, 8192);
	close(fd);

	/* ... and the file grows by a write far past the end */
	fd = mkfile(dir, "tail2", 5000);
	p = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED)
		err(2, "mmap");
	p[6001] = 'y';
	CHECK(pwrite(fd, "z", 1, 30000) == 1);
	CHECK(pread(fd, &c, 1, 6001) == 1 && c == 0);
	munmap(p, 8192);
	close(fd);

	/* 2. a read sees what was written, twice (the second from memory) */
	fd = mkfile(dir, "rw", 100000);
	CHECK(pread(fd, big, sizeof(big), 0) == (ssize_t)sizeof(big));
	CHECK(big[0] == 'a' && big[99999] == 'a');
	CHECK(pwrite(fd, "BBB", 3, 5000) == 3);
	CHECK(pread(fd, big, sizeof(big), 0) == (ssize_t)sizeof(big));
	CHECK(big[4999] == 'a' && big[5000] == 'B' && big[5002] == 'B' &&
	    big[5003] == 'a');
	CHECK(pread(fd, big, 10, 4998) == 10 && big[2] == 'B');
	/* a store through a mapping is seen by read(2) */
	p = mmap(NULL, 100000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED)
		err(2, "mmap");
	for (i = 0; i < 100000; i += 4096)
		p[i] = 'M';
	CHECK(pread(fd, big, sizeof(big), 0) == (ssize_t)sizeof(big));
	for (i = 0; i < 100000; i += 4096)
		CHECK(big[i] == 'M');
	munmap(p, 100000);
	/* a cut and growth give zeros, not the old bytes */
	CHECK(ftruncate(fd, 1000) == 0);
	CHECK(ftruncate(fd, 100000) == 0);
	CHECK(pread(fd, big, sizeof(big), 0) == (ssize_t)sizeof(big));
	CHECK(big[999] != 0 && big[1000] == 0 && big[50000] == 0 &&
	    big[99999] == 0);
	/* reads at and past the end */
	CHECK(pread(fd, big, 10, 100000) == 0);
	CHECK(pread(fd, big, 10, 99995) == 5);
	CHECK(pread(fd, big, 10, 1000000) == 0);
	close(fd);

	/* 3. a read at the end counts as an access */
	fd = mkfile(dir, "atime", 10);
	snprintf(path, sizeof(path), "%s/atime", dir);
	tv[0].tv_sec = 946684800;
	tv[0].tv_usec = 0;
	tv[1] = tv[0];
	CHECK(utimes(path, tv) == 0);
	CHECK(pread(fd, &c, 1, 10) == 0);
	CHECK(stat(path, &sb) == 0 && sb.st_atime > 1000000000);
	close(fd);

	if (!bad)
		printf("cache_helper: ok\n");
	return bad;
}
