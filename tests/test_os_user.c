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
 * Tests of the user-space OS layer: image devices, a wrapped device,
 * memory, locks, threads, time and random bytes.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "vibefs_os.h"
#include "vibefs_user.h"
#include "vibefs_test.h"

#define IMG_SIZE	(8u << 20)

static char img_path[64];

static void
make_path(void)
{
	const char *dir = getenv("TMPDIR");
	int fd;

	snprintf(img_path, sizeof(img_path), "%s/vibefs-test-XXXXXX",
	    dir != NULL && strlen(dir) < 40 ? dir : "/tmp");
	fd = mkstemp(img_path);
	if (fd < 0) {
		perror("mkstemp");
		exit(1);
	}
	close(fd);
	unlink(img_path);	/* vibefs_user_image_create wants a new file */
}

static void
fill(uint8_t *p, size_t len, uint32_t seed)
{
	while (len-- > 0) {
		seed = seed * 1103515245u + 12345u;
		*p++ = (uint8_t)(seed >> 16);
	}
}

static void
test_image(void)
{
	struct vibefs_dev *dev;
	static uint8_t w[3 * 4096], r[3 * 4096], zero[4096];
	static const uint64_t offs[] = {
	    0, 4096, IMG_SIZE / 2 - 3, IMG_SIZE - sizeof(w) };
	size_t i;

	make_path();
	CHECK(vibefs_user_image_create(img_path, IMG_SIZE) == 0);
	CHECK(vibefs_user_image_create(img_path, IMG_SIZE) == EEXIST);

	CHECK(vibefs_user_dev_open(img_path, 0, 0, &dev) == 0);
	CHECK(dev->dv_size == IMG_SIZE);
	CHECK(dev->dv_sector == 512);

	/* Sparse image reads as zeros. */
	CHECK(vibefs_dev_read(dev, IMG_SIZE / 4, r, sizeof(zero)) == 0);
	CHECK(memcmp(r, zero, sizeof(zero)) == 0);

	/* Write and read back at aligned and unaligned positions. */
	for (i = 0; i < sizeof(offs) / sizeof(offs[0]); i++) {
		fill(w, sizeof(w), (uint32_t)i + 1);
		CHECK(vibefs_dev_write(dev, offs[i], w, sizeof(w)) == 0);
		memset(r, 0, sizeof(r));
		CHECK(vibefs_dev_read(dev, offs[i], r, sizeof(r)) == 0);
		CHECK(memcmp(w, r, sizeof(w)) == 0);
	}
	CHECK(vibefs_dev_flush(dev) == 0);

	/* Ranges outside the device are refused before any I/O. */
	CHECK(vibefs_dev_read(dev, IMG_SIZE - 1, r, 2) == EINVAL);
	CHECK(vibefs_dev_write(dev, IMG_SIZE, w, 1) == EINVAL);
	CHECK(vibefs_dev_read(dev, UINT64_MAX, r, 1) == EINVAL);
	CHECK(vibefs_dev_read(dev, 0, r, 0) == 0);
	CHECK(vibefs_dev_read(dev, IMG_SIZE, r, 0) == 0);
	vibefs_dev_close(dev);

	/* Data survives close and reopen; sector size of an image. */
	CHECK(vibefs_user_dev_open(img_path, VIBEFS_USER_RDONLY, 4096,
	    &dev) == 0);
	CHECK(dev->dv_sector == 4096);
	fill(w, sizeof(w), 4);
	CHECK(vibefs_dev_read(dev, offs[3], r, sizeof(r)) == 0);
	CHECK(memcmp(w, r, sizeof(w)) == 0);
	/* Read-only: writes fail with the system error. */
	CHECK(vibefs_dev_write(dev, 0, w, 512) == EBADF);
	vibefs_dev_close(dev);

	/* Bad arguments. */
	CHECK(vibefs_user_dev_open(img_path, 0, 1000, &dev) == EINVAL);
	CHECK(vibefs_user_dev_open(img_path, 0, 256, &dev) == EINVAL);
	CHECK(vibefs_user_dev_open("/nonexistent/vibefs", 0, 0, &dev) ==
	    ENOENT);
	CHECK(vibefs_user_dev_open("/tmp", 0, 0, &dev) == EINVAL);

	unlink(img_path);
}

/*
 * A writer holds an image alone; a read-only mount (VIBEFS_USER_HOLD)
 * shares it with others like it; plain reading is never in the way.
 */
static void
test_claims(void)
{
	struct vibefs_dev *a, *b, *c;
	uint8_t r[512];

	make_path();
	CHECK(vibefs_user_image_create(img_path, 1u << 20) == 0);
	CHECK(vibefs_user_dev_open(img_path, 0, 0, &a) == 0);
	CHECK(vibefs_user_dev_open(img_path, 0, 0, &b) == EBUSY);
	CHECK(vibefs_user_dev_open(img_path, VIBEFS_USER_RDONLY |
	    VIBEFS_USER_HOLD, 0, &b) == EBUSY);
	CHECK(vibefs_user_dev_open(img_path, VIBEFS_USER_RDONLY, 0, &b) == 0);
	vibefs_dev_close(b);
	/* Given up (a disk that left its file system): free, and dead. */
	vibefs_user_dev_release(a);
	CHECK(vibefs_dev_read(a, 0, r, sizeof(r)) == EBADF);
	CHECK(vibefs_user_dev_open(img_path, 0, 0, &b) == 0);
	vibefs_dev_close(b);
	vibefs_dev_close(a);

	CHECK(vibefs_user_dev_open(img_path, VIBEFS_USER_RDONLY |
	    VIBEFS_USER_HOLD, 0, &a) == 0);
	CHECK(vibefs_user_dev_open(img_path, VIBEFS_USER_RDONLY |
	    VIBEFS_USER_HOLD, 0, &b) == 0);
	CHECK(vibefs_user_dev_open(img_path, 0, 0, &c) == EBUSY);
	vibefs_dev_close(a);
	CHECK(vibefs_user_dev_open(img_path, 0, 0, &c) == EBUSY);
	vibefs_dev_close(b);
	CHECK(vibefs_user_dev_open(img_path, 0, 0, &c) == 0);
	vibefs_dev_close(c);
	unlink(img_path);
}

/*
 * A device that wraps another and counts writes and flushes, as the
 * crash simulator of phase 2 will do. The core sees no difference.
 */
struct counting_dev {
	struct vibefs_dev	cd_dev;
	struct vibefs_dev	*cd_inner;
	int			cd_writes;
	int			cd_flushes;
};

static int
cd_read(struct vibefs_dev *dev, uint64_t off, void *buf, size_t len)
{
	struct counting_dev *cd = dev->dv_priv;

	return vibefs_dev_read(cd->cd_inner, off, buf, len);
}

static int
cd_write(struct vibefs_dev *dev, uint64_t off, const void *buf, size_t len)
{
	struct counting_dev *cd = dev->dv_priv;

	cd->cd_writes++;
	return vibefs_dev_write(cd->cd_inner, off, buf, len);
}

static int
cd_flush(struct vibefs_dev *dev)
{
	struct counting_dev *cd = dev->dv_priv;

	cd->cd_flushes++;
	return vibefs_dev_flush(cd->cd_inner);
}

static void
cd_close(struct vibefs_dev *dev)
{
	struct counting_dev *cd = dev->dv_priv;

	vibefs_dev_close(cd->cd_inner);
}

static const struct vibefs_dev_ops counting_ops = {
	cd_read, cd_write, cd_flush, cd_close, NULL, NULL, NULL, NULL
};

static void
test_wrapped_device(void)
{
	struct counting_dev cd;
	struct vibefs_dev *inner;
	uint8_t b[512] = { 1, 2, 3 }, r[512];

	make_path();
	CHECK(vibefs_user_image_create(img_path, 1u << 20) == 0);
	CHECK(vibefs_user_dev_open(img_path, 0, 0, &inner) == 0);

	memset(&cd, 0, sizeof(cd));
	cd.cd_inner = inner;
	cd.cd_dev = *inner;
	cd.cd_dev.dv_ops = &counting_ops;
	cd.cd_dev.dv_priv = &cd;

	CHECK(vibefs_dev_write(&cd.cd_dev, 0, b, sizeof(b)) == 0);
	CHECK(vibefs_dev_write(&cd.cd_dev, 4096, b, sizeof(b)) == 0);
	CHECK(vibefs_dev_flush(&cd.cd_dev) == 0);
	CHECK(vibefs_dev_read(&cd.cd_dev, 4096, r, sizeof(r)) == 0);
	CHECK(memcmp(b, r, sizeof(b)) == 0);
	CHECK(cd.cd_writes == 2 && cd.cd_flushes == 1);
	/* The range check applies to the wrapper too. */
	CHECK(vibefs_dev_write(&cd.cd_dev, 1u << 20, b, 1) == EINVAL);
	CHECK(cd.cd_writes == 2);
	vibefs_dev_close(&cd.cd_dev);
	unlink(img_path);
}

static void
test_memory(void)
{
	uint8_t *p = vibefs_os_alloc(4096);
	size_t i;
	int zero = 1;

	CHECK(p != NULL);
	for (i = 0; i < 4096; i++)
		if (p[i] != 0)
			zero = 0;
	CHECK(zero);
	vibefs_os_free(p, 4096);
}

#define NTHREADS	4
#define NLOOPS		20000

struct shared {
	vibefs_mutex_t	lock;
	vibefs_rwlock_t	rw;
	vibefs_cond_t	cond;
	long		counter;
	int		go;
};

static void
worker(void *arg)
{
	struct shared *s = arg;
	int i;

	/* Wait for the start signal. */
	vibefs_mutex_lock(&s->lock);
	while (!s->go)
		vibefs_cond_wait(&s->cond, &s->lock);
	vibefs_mutex_unlock(&s->lock);

	for (i = 0; i < NLOOPS; i++) {
		vibefs_rwlock_wrlock(&s->rw);
		s->counter++;
		vibefs_rwlock_unlock(&s->rw);
	}
}

static void
test_threads(void)
{
	static struct shared s;
	vibefs_thread_t t[NTHREADS];
	long seen;
	int i;

	vibefs_mutex_init(&s.lock);
	vibefs_rwlock_init(&s.rw);
	vibefs_cond_init(&s.cond);

	for (i = 0; i < NTHREADS; i++)
		CHECK(vibefs_thread_create(&t[i], worker, &s, "worker") == 0);

	vibefs_mutex_lock(&s.lock);
	s.go = 1;
	vibefs_cond_broadcast(&s.cond);
	vibefs_mutex_unlock(&s.lock);

	for (i = 0; i < NTHREADS; i++)
		vibefs_thread_join(&t[i]);

	vibefs_rwlock_rdlock(&s.rw);
	seen = s.counter;
	vibefs_rwlock_unlock(&s.rw);
	CHECK(seen == (long)NTHREADS * NLOOPS);

	vibefs_cond_destroy(&s.cond);
	vibefs_rwlock_destroy(&s.rw);
	vibefs_mutex_destroy(&s.lock);
}

static void
test_time_random(void)
{
	struct vibefs_timespec ts;
	uint64_t m1, m2;
	uint8_t a[32], b[32], zero[32] = { 0 };

	vibefs_os_realtime(&ts);
	CHECK(ts.ts_sec > 1767225600);		/* after 2026-01-01 */
	CHECK(ts.ts_nsec < 1000000000u);

	m1 = vibefs_os_monotime_ns();
	m2 = vibefs_os_monotime_ns();
	CHECK(m2 >= m1);

	vibefs_os_random(a, sizeof(a));
	vibefs_os_random(b, sizeof(b));
	CHECK(memcmp(a, b, sizeof(a)) != 0);
	CHECK(memcmp(a, zero, sizeof(a)) != 0);

	/* Below the threshold: prints nothing. */
	vibefs_user_log_level = VIBEFS_LOG_ERR;
	vibefs_os_log(VIBEFS_LOG_DEBUG, "not printed %d", 1);
	vibefs_user_log_level = VIBEFS_LOG_INFO;
}

/* Timed waits: a timeout takes about its time; a signal ends it early. */
struct waker {
	vibefs_mutex_t	lock;
	vibefs_cond_t	cond;
	int		flag;
};

static void
waker_run(void *arg)
{
	struct waker *w = arg;

	vibefs_mutex_lock(&w->lock);
	w->flag = 1;
	vibefs_cond_signal(&w->cond);
	vibefs_mutex_unlock(&w->lock);
}

static void
test_timedwait_hostid(void)
{
	struct waker w;
	vibefs_thread_t t;
	uint64_t t0, dt;
	uint8_t id1[16], id2[16], zero[16] = { 0 };
	char name1[64], name2[4];
	int error = 0;

	memset(&w, 0, sizeof(w));
	vibefs_mutex_init(&w.lock);
	vibefs_cond_init(&w.cond);
	vibefs_mutex_lock(&w.lock);
	t0 = vibefs_os_monotime_ns();
	CHECK(vibefs_cond_timedwait(&w.cond, &w.lock, 50000000u) ==
	    ETIMEDOUT);
	dt = vibefs_os_monotime_ns() - t0;
	CHECK(dt >= 49000000u && dt < 5000000000u);

	CHECK(vibefs_thread_create(&t, waker_run, &w, "waker") == 0);
	t0 = vibefs_os_monotime_ns();
	while (!w.flag && error == 0)
		error = vibefs_cond_timedwait(&w.cond, &w.lock,
		    10ull * 1000000000u);
	CHECK(error == 0 && w.flag);
	CHECK(vibefs_os_monotime_ns() - t0 < 10ull * 1000000000u);
	vibefs_mutex_unlock(&w.lock);
	vibefs_thread_join(&t);
	vibefs_cond_destroy(&w.cond);
	vibefs_mutex_destroy(&w.lock);

	/* The same machine twice; the name cut to the room given. */
	vibefs_os_hostid(id1, name1, sizeof(name1));
	vibefs_os_hostid(id2, name2, sizeof(name2));
	CHECK(memcmp(id1, id2, sizeof(id1)) == 0);
	CHECK(memcmp(id1, zero, sizeof(id1)) != 0);
	CHECK(strlen(name2) <= 3 && strncmp(name1, name2, strlen(name2)) == 0);
}

int
main(void)
{
	test_image();
	test_claims();
	test_wrapped_device();
	test_memory();
	test_threads();
	test_time_random();
	test_timedwait_hostid();
	return TEST_DONE("test_os_user");
}
