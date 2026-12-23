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
 * Direct and concurrent I/O: threads writing their own parts of one file
 * with O_DIRECT, while others read it through the cache and past it, then
 * the cases that are not an aligned overwrite, against a model in memory.
 *
 * usage: cio_vibefs write FILE	(leaves FILE and FILE.model)
 *	  cio_vibefs check FILE	(the same data, after a remount)
 */

#include <sys/mman.h>
#include <sys/stat.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define BLK	8192
#define THREADS	6
#define BLOCKS	128		/* of each thread */
#define AREA	((size_t)BLOCKS * BLK)
#define SIZE	(THREADS * AREA)
#define MORE	(3 * BLK + 100)	/* written past the end */

static uint8_t model[SIZE + MORE];
static const char *file;

static void *
writer(void *arg)
{
	unsigned t = (unsigned)(uintptr_t)arg, r, i;
	uint8_t *buf, *got;
	int fd;

	fd = open(file, O_RDWR | O_DIRECT);
	if (fd < 0)
		err(1, "open %s", file);
	if (posix_memalign((void **)&buf, 4096, BLK) != 0 ||
	    posix_memalign((void **)&got, 4096, BLK) != 0)
		errx(1, "memory");
	for (r = 0; r < 4; r++)
		for (i = 0; i < BLOCKS; i++) {
			size_t off = t * AREA +
			    (size_t)((i * 37 + r) % BLOCKS) * BLK;

			memset(buf, (int)(t * 40 + r * 5 + i % 31 + 1), BLK);
			if (pwrite(fd, buf, BLK, (off_t)off) != BLK)
				err(1, "pwrite at %zu", off);
			memcpy(model + off, buf, BLK);
			/* Its own part reads back, through the cache or not. */
			if (i % 16 == 0) {
				if (pread(fd, got, BLK, (off_t)off) != BLK)
					err(1, "pread at %zu", off);
				if (memcmp(got, buf, BLK) != 0)
					errx(1, "thread %u: read at %zu", t,
					    off);
			}
		}
	close(fd);
	free(buf);
	free(got);
	return NULL;
}

/* Readers through the cache, beside the direct writers: no error. */
static void *
reader(void *arg)
{
	uint8_t buf[3 * 4096];
	unsigned i;
	int fd;

	(void)arg;
	fd = open(file, O_RDONLY);
	if (fd < 0)
		err(1, "open %s", file);
	for (i = 0; i < 600; i++)
		if (pread(fd, buf, sizeof(buf),
		    (off_t)((i * 7919u % (SIZE / 4096 - 3)) * 4096u)) !=
		    (ssize_t)sizeof(buf))
			err(1, "pread");
	close(fd);
	return NULL;
}

#define SHARED	64	/* records of each thread on one descriptor */

/* write(2) on a descriptor that the threads share: no record is lost. */
static void *
appender(void *arg)
{
	int fd = ((int *)arg)[0], t = ((int *)arg)[1], i;
	uint8_t *buf;

	if (posix_memalign((void **)&buf, 4096, BLK) != 0)
		errx(1, "memory");
	for (i = 0; i < SHARED; i++) {
		memset(buf, 0, BLK);
		buf[0] = (uint8_t)(t + 1);
		buf[1] = (uint8_t)i;
		if (write(fd, buf, BLK) != BLK)
			err(1, "write on a shared descriptor");
	}
	free(buf);
	return NULL;
}

static void
shared_offset(void)
{
	static uint8_t seen[THREADS][SHARED];
	int arg[THREADS][2], fd, i, t;
	pthread_t th[THREADS];
	uint8_t rec[2];

	fd = open(file, O_RDWR);
	if (fd < 0)
		err(1, "%s", file);
	for (t = 0; t < THREADS; t++) {
		arg[t][0] = fd;
		arg[t][1] = t;
		if (pthread_create(&th[t], NULL, appender, arg[t]) != 0)
			errx(1, "thread");
	}
	for (t = 0; t < THREADS; t++)
		pthread_join(th[t], NULL);
	for (i = 0; i < THREADS * SHARED; i++) {
		if (pread(fd, rec, 2, (off_t)i * BLK) != 2)
			err(1, "read back");
		if (rec[0] < 1 || rec[0] > THREADS || rec[1] >= SHARED ||
		    seen[rec[0] - 1][rec[1]]++)
			errx(1, "shared descriptor: record %d is %u/%u", i,
			    rec[0], rec[1]);
	}
	close(fd);
}

static void
same(int flags, size_t len, const char *what)
{
	uint8_t *got;
	struct stat st;
	size_t i, done;
	int fd;

	got = malloc(len);
	fd = open(file, O_RDONLY | flags);
	if (got == NULL || fd < 0 || fstat(fd, &st) != 0)
		err(1, "%s", what);
	if ((size_t)st.st_size != len)
		errx(1, "%s: size %lld, not %zu", what, (long long)st.st_size,
		    len);
	for (done = 0; done < len; done += i) {
		ssize_t r = read(fd, got + done, len - done);

		if (r <= 0)
			err(1, "%s: read %zd", what, r);
		i = (size_t)r;
	}
	for (i = 0; i < len; i++)
		if (got[i] != model[i])
			errx(1, "%s: byte %zu is %u, not %u", what, i, got[i],
			    model[i]);
	close(fd);
	free(got);
}

int
main(int argc, char **argv)
{
	pthread_t th[THREADS], rd;
	char name[1024];
	uint8_t *map;
	size_t len = SIZE + MORE;
	unsigned t;
	int fd, mfd;

	if (argc != 3)
		errx(2, "usage: cio_vibefs write|check file");
	file = argv[2];
	snprintf(name, sizeof(name), "%s.model", file);
	if (strcmp(argv[1], "check") == 0) {
		mfd = open(name, O_RDONLY);
		if (mfd < 0 || read(mfd, model, len) != (ssize_t)len)
			err(1, "%s", name);
		same(0, len, "after the remount");
		same(O_DIRECT, len, "after the remount, direct");
		return 0;
	}

	/* A file with all its blocks written, then the threads. */
	fd = open(file, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		err(1, "%s", file);
	memset(model, 'a', SIZE);
	if (pwrite(fd, model, SIZE, 0) != (ssize_t)SIZE)
		err(1, "the first write");
	if (pthread_create(&rd, NULL, reader, NULL) != 0)
		errx(1, "thread");
	for (t = 0; t < THREADS; t++)
		if (pthread_create(&th[t], NULL, writer,
		    (void *)(uintptr_t)t) != 0)
			errx(1, "thread");
	for (t = 0; t < THREADS; t++)
		pthread_join(th[t], NULL);
	pthread_join(rd, NULL);
	same(0, SIZE, "after the threads");
	same(O_DIRECT, SIZE, "after the threads, direct");
	/* Then the data is put back, for the checks that follow. */
	shared_offset();
	fd = open(file, O_RDWR);
	if (fd < 0 || pwrite(fd, model, SIZE, 0) != (ssize_t)SIZE)
		err(1, "restore");

	/* A dirty page of write(2) and of a mapping, read past the cache. */
	memset(model + 4096 * 3 + 7, 'w', 5000);
	if (pwrite(fd, model + 4096 * 3 + 7, 5000, 4096 * 3 + 7) != 5000)
		err(1, "buffered write");
	map = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	model[100000] = 'm';
	if (map != MAP_FAILED)
		map[100000] = 'm';
	/* Linux refuses to map a FUSE file that is past the cache. */
	else if (errno != ENODEV || pwrite(fd, "m", 1, 100000) != 1)
		err(1, "mmap");
	close(fd);
	same(O_DIRECT, SIZE, "cached data, read direct");
	fd = open(file, O_RDWR | O_DIRECT);
	if (fd < 0)
		err(1, "%s", file);
	/* Unaligned, over data in the cache and in the mapping. */
	memset(model + 99999, 'u', 3000);
	if (pwrite(fd, model + 99999, 3000, 99999) != 3000)
		err(1, "unaligned direct write");
	if (map != MAP_FAILED) {
		if (map[99999] != 'u' || map[100000] != 'u')
			errx(1, "the mapping does not see the direct write");
		munmap(map, SIZE);
	}
	/* Past the end: not an overwrite. */
	memset(model + SIZE, 'e', MORE);
	if (pwrite(fd, model + SIZE, MORE, SIZE) != MORE)
		err(1, "direct write past the end");
	if (fsync(fd) != 0)
		err(1, "fsync");
	close(fd);
	same(0, len, "after all");
	mfd = open(name, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (mfd < 0 || write(mfd, model, len) != (ssize_t)len ||
	    fsync(mfd) != 0)
		err(1, "%s", name);
	close(mfd);
	return 0;
}
