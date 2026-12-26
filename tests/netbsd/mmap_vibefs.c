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
 * Mappings, against the write-behind of the pages: stores into holes and
 * into data, the last page, truncation and hole punching while another
 * thread stores and syncs, and removing a file with dirty pages. A model
 * in memory says what each byte must be.
 *
 * usage: mmap_vibefs write DIR	(leaves DIR/mm.bin and DIR/mm.end)
 *	  mmap_vibefs check DIR	(the same data, after a remount)
 *	  mmap_vibefs full DIR	(a store into a hole with no room is a signal,
 *				not data lost; the file system goes on)
 */

#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SIZE	(6 * 1024 * 1024 + 1234)
#define PG	4096

static uint8_t model[SIZE];

static uint32_t seed = 12345;

static uint32_t
rnd(uint32_t n)
{
	seed = seed * 1103515245u + 12345u;
	return (seed >> 8) % n;
}

static const char *
path(const char *dir, const char *name)
{
	static char p[1024];

	snprintf(p, sizeof(p), "%s/%s", dir, name);
	return p;
}

static void
same(int fd, const uint8_t *want, size_t len, const char *what)
{
	static uint8_t got[SIZE + PG];
	struct stat st;
	size_t i;
	ssize_t r;

	if (fstat(fd, &st) != 0)
		err(1, "fstat");
	if ((size_t)st.st_size != len)
		errx(1, "%s: size %lld, not %zu", what, (long long)st.st_size,
		    len);
	r = pread(fd, got, len, 0);
	if (r != (ssize_t)len)
		err(1, "%s: read %zd", what, r);
	for (i = 0; i < len; i++)
		if (got[i] != want[i])
			errx(1, "%s: byte %zu is %u, not %u", what, i, got[i],
			    want[i]);
}

/* Runs of bytes stored through the mapping, in no order. */
static void
store(uint8_t *map, size_t len, unsigned times)
{
	unsigned t;

	for (t = 0; t < times; t++) {
		size_t off = rnd((uint32_t)len), n = 1 + rnd(3 * PG), i;
		uint8_t c = (uint8_t)(1 + rnd(255));

		if (n > len - off)
			n = len - off;
		for (i = 0; i < n; i++)
			map[off + i] = model[off + i] = c;
		if (t % 37 == 36 &&
		    msync(map, len, t % 2 ? MS_SYNC : MS_ASYNC) != 0)
			err(1, "msync");
		if (t % 101 == 100)
			sync();
	}
}

static uint8_t *
mapit(int fd, size_t len)
{
	uint8_t *m;

	m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED)
		err(1, "mmap");
	return m;
}

struct racer {
	uint8_t		*map;
	size_t		len;	/* only below this: it is never cut */
	volatile int	stop;
};

static void *
race(void *arg)
{
	struct racer *r = arg;
	unsigned i = 0;

	while (!r->stop) {
		size_t off = (size_t)(i * 7919u % (unsigned)(r->len / PG)) * PG;

		r->map[off] = model[off] = (uint8_t)(i | 1);
		if (++i % 64 == 0 && msync(r->map, r->len, MS_SYNC) != 0)
			err(1, "msync in the thread");
	}
	return NULL;
}

#define HOLE	(64 * 1024 * 1024)

static int
full(const char *dir)
{
	static char buf[1 << 20];
	uint8_t *map;
	pid_t pid;
	int fd, fill, status;
	ssize_t r;
	size_t i;

	fd = open(path(dir, "mm.hole"), O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || ftruncate(fd, HOLE) != 0)
		err(1, "mm.hole");
	fill = open(path(dir, "mm.fill"), O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fill < 0)
		err(1, "mm.fill");
	memset(buf, 'f', sizeof(buf));
	for (i = sizeof(buf); i >= PG; i /= 2)
		while ((r = write(fill, buf, i)) > 0)
			continue;
	if (errno != ENOSPC)
		err(1, "filling");
	close(fill);
	sync();
	pid = fork();
	if (pid < 0)
		err(1, "fork");
	if (pid == 0) {
		const struct rlimit no_core = { 0, 0 };

		/* The signal is what is wanted, not a core file. */
		(void)setrlimit(RLIMIT_CORE, &no_core);
		map = mapit(fd, HOLE);
		for (i = 0; i < HOLE; i += PG)
			map[i] = 1;
		_exit(0);
	}
	if (waitpid(pid, &status, 0) != pid)
		err(1, "waitpid");
	if (!WIFSIGNALED(status) || (WTERMSIG(status) != SIGSEGV &&
	    WTERMSIG(status) != SIGBUS))
		errx(1, "storing with no room: status %#x", status);
	/* Nothing was lost: the file system goes on. */
	if (fsync(fd) != 0)
		err(1, "fsync after the signal");
	if (unlink(path(dir, "mm.fill")) != 0)
		err(1, "unlink");
	sync();
	map = mapit(fd, HOLE);
	map[HOLE - PG] = 5;
	if (msync(map, HOLE, MS_SYNC) != 0 || fsync(fd) != 0)
		err(1, "sync with room again");
	if (pread(fd, buf, PG, HOLE - PG) != PG || buf[0] != 5)
		errx(1, "the store with room is not there");
	if (unlink(path(dir, "mm.hole")) != 0)
		err(1, "unlink");
	return 0;
}

int
main(int argc, char **argv)
{
	const char *dir;
	struct racer rc;
	pthread_t th;
	uint8_t *map, *buf;
	size_t end;
	int fd, i;

	if (argc != 3)
		errx(2, "usage: mmap_vibefs write|check dir");
	dir = argv[2];
	if (strcmp(argv[1], "full") == 0)
		return full(dir);
	if (strcmp(argv[1], "check") == 0) {
		fd = open(path(dir, "mm.end"), O_RDONLY);
		if (fd < 0 || read(fd, &end, sizeof(end)) != sizeof(end))
			err(1, "mm.end");
		close(fd);
		fd = open(path(dir, "mm.model"), O_RDONLY);
		if (fd < 0 || read(fd, model, end) != (ssize_t)end)
			err(1, "mm.model");
		close(fd);
		fd = open(path(dir, "mm.bin"), O_RDONLY);
		if (fd < 0)
			err(1, "mm.bin");
		same(fd, model, end, "after the remount");
		return 0;
	}

	/* Stores into a file that is all hole. */
	fd = open(path(dir, "mm.bin"), O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || ftruncate(fd, SIZE) != 0)
		err(1, "mm.bin");
	map = mapit(fd, SIZE);
	store(map, SIZE, 300);
	/* The last page: what is stored past the end is not the file's. */
	map[SIZE - 1] = model[SIZE - 1] = 9;
	map[SIZE] = 77;
	if (msync(map, SIZE, MS_SYNC) != 0 || fsync(fd) != 0)
		err(1, "sync");
	same(fd, model, SIZE, "stores into holes");
	/* Stores over data, and over data written by write(2). */
	buf = malloc(3 * PG + 5);
	memset(buf, 0x5a, 3 * PG + 5);
	if (pwrite(fd, buf, 3 * PG + 5, 100001) != 3 * PG + 5)
		err(1, "pwrite");
	memset(model + 100001, 0x5a, 3 * PG + 5);
	store(map, SIZE, 300);
	same(fd, model, SIZE, "stores over data");

	/* Cuts and holes while a thread stores below them and syncs. */
	rc.map = map;
	rc.len = 1024 * 1024;
	rc.stop = 0;
	if (pthread_create(&th, NULL, race, &rc) != 0)
		errx(1, "pthread_create");
	end = SIZE;
	for (i = 0; i < 40; i++) {
		size_t cut = 2 * 1024 * 1024 + rnd(SIZE - 2 * 1024 * 1024);
		off_t hp = 1024 * 1024 + rnd(900000), hl = 1 + rnd(100000);

		if (ftruncate(fd, (off_t)cut) != 0)
			err(1, "cut");
		if (cut < end)
			memset(model + cut, 0, end - cut);
		if (ftruncate(fd, SIZE) != 0)
			err(1, "grow");
		end = SIZE;
		map[cut] = model[cut] = 3;
		if (fdiscard(fd, hp, hl) != 0)
			err(1, "fdiscard");
		memset(model + hp, 0, (size_t)hl);
		map[hp + hl / 2] = model[hp + hl / 2] = 4;
		if (i % 5 == 0)
			sync();
	}
	rc.stop = 1;
	pthread_join(th, NULL);
	if (msync(map, SIZE, MS_SYNC) != 0)
		err(1, "msync");
	same(fd, model, SIZE, "cuts and holes");
	/* The end stays in the middle of a page, then grows again. */
	end = SIZE - 3 * PG - 100;
	if (ftruncate(fd, (off_t)end) != 0)
		err(1, "cut");
	memset(model + end, 0, SIZE - end);
	store(map, end, 100);
	if (munmap(map, SIZE) != 0 || fsync(fd) != 0)
		err(1, "unmap");
	same(fd, model, end, "at the end");
	close(fd);

	fd = open(path(dir, "mm.end"), O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || write(fd, &end, sizeof(end)) != sizeof(end))
		err(1, "mm.end");
	close(fd);
	fd = open(path(dir, "mm.model"), O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || write(fd, model, end) != (ssize_t)end)
		err(1, "mm.model");
	close(fd);

	/* Removed with pages dirty: nothing is left to write. */
	for (i = 0; i < 20; i++) {
		fd = open(path(dir, "mm.gone"), O_RDWR | O_CREAT | O_TRUNC,
		    0644);
		if (fd < 0 || ftruncate(fd, 1024 * 1024) != 0)
			err(1, "mm.gone");
		map = mapit(fd, 1024 * 1024);
		memset(map, i, 1024 * 1024);
		if (i % 2)
			(void)msync(map, 1024 * 1024, MS_ASYNC);
		if (unlink(path(dir, "mm.gone")) != 0)
			err(1, "unlink");
		if (munmap(map, 1024 * 1024) != 0)
			err(1, "munmap");
		close(fd);
	}
	sync();
	return 0;
}
