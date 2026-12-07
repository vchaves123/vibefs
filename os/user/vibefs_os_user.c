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
 * OS interface for user space: memory, locks, threads, time, random
 * bytes and messages, on top of libc and POSIX threads. Block devices
 * are in vibefs_user_dev.c.
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "vibefs_os.h"
#include "vibefs_user.h"

int vibefs_user_log_level = VIBEFS_LOG_INFO;

/* A failing lock call is a bug in the caller: stop right there. */
static void
check(int error, const char *what)
{
	if (error != 0) {
		fprintf(stderr, "vibefs: %s: %s\n", what, strerror(error));
		abort();
	}
}

void *
vibefs_os_alloc(size_t size)
{
	return calloc(1, size);
}

void
vibefs_os_free(void *p, size_t size)
{
	(void)size;
	free(p);
}

void
vibefs_mutex_init(vibefs_mutex_t *m)
{
	check(pthread_mutex_init(&m->m, NULL), "pthread_mutex_init");
}

void
vibefs_mutex_destroy(vibefs_mutex_t *m)
{
	check(pthread_mutex_destroy(&m->m), "pthread_mutex_destroy");
}

void
vibefs_mutex_lock(vibefs_mutex_t *m)
{
	check(pthread_mutex_lock(&m->m), "pthread_mutex_lock");
}

void
vibefs_mutex_unlock(vibefs_mutex_t *m)
{
	check(pthread_mutex_unlock(&m->m), "pthread_mutex_unlock");
}

void
vibefs_rwlock_init(vibefs_rwlock_t *l)
{
	check(pthread_rwlock_init(&l->l, NULL), "pthread_rwlock_init");
}

void
vibefs_rwlock_destroy(vibefs_rwlock_t *l)
{
	check(pthread_rwlock_destroy(&l->l), "pthread_rwlock_destroy");
}

void
vibefs_rwlock_rdlock(vibefs_rwlock_t *l)
{
	check(pthread_rwlock_rdlock(&l->l), "pthread_rwlock_rdlock");
}

void
vibefs_rwlock_wrlock(vibefs_rwlock_t *l)
{
	check(pthread_rwlock_wrlock(&l->l), "pthread_rwlock_wrlock");
}

void
vibefs_rwlock_unlock(vibefs_rwlock_t *l)
{
	check(pthread_rwlock_unlock(&l->l), "pthread_rwlock_unlock");
}

void
vibefs_cond_init(vibefs_cond_t *c)
{
	check(pthread_cond_init(&c->c, NULL), "pthread_cond_init");
}

void
vibefs_cond_destroy(vibefs_cond_t *c)
{
	check(pthread_cond_destroy(&c->c), "pthread_cond_destroy");
}

void
vibefs_cond_wait(vibefs_cond_t *c, vibefs_mutex_t *m)
{
	check(pthread_cond_wait(&c->c, &m->m), "pthread_cond_wait");
}

void
vibefs_cond_signal(vibefs_cond_t *c)
{
	check(pthread_cond_signal(&c->c), "pthread_cond_signal");
}

void
vibefs_cond_broadcast(vibefs_cond_t *c)
{
	check(pthread_cond_broadcast(&c->c), "pthread_cond_broadcast");
}

static void *
thread_start(void *arg)
{
	vibefs_thread_t *t = arg;

	t->fn(t->arg);
	return NULL;
}

int
vibefs_thread_create(vibefs_thread_t *t, void (*fn)(void *), void *arg,
    const char *name)
{
	(void)name;	/* no portable way to name a pthread */
	t->fn = fn;
	t->arg = arg;
	return pthread_create(&t->t, NULL, thread_start, t);
}

void
vibefs_thread_join(vibefs_thread_t *t)
{
	check(pthread_join(t->t, NULL), "pthread_join");
}

void
vibefs_os_realtime(struct vibefs_timespec *ts)
{
	struct timespec now;

	check(clock_gettime(CLOCK_REALTIME, &now) == 0 ? 0 : errno,
	    "clock_gettime");
	ts->ts_sec = (int64_t)now.tv_sec;
	ts->ts_nsec = (uint32_t)now.tv_nsec;
}

uint64_t
vibefs_os_monotime_ns(void)
{
	struct timespec now;

	check(clock_gettime(CLOCK_MONOTONIC, &now) == 0 ? 0 : errno,
	    "clock_gettime");
	return (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;
}

void
vibefs_os_random(void *buf, size_t len)
{
	arc4random_buf(buf, len);
}

void
vibefs_os_log(int level, const char *fmt, ...)
{
	static const char *const names[] = { "error", "warning", "", "" };
	va_list ap;

	if (level > vibefs_user_log_level)
		return;
	fputs("vibefs: ", stderr);
	if (level >= 0 && level <= VIBEFS_LOG_WARN)
		fprintf(stderr, "%s: ", names[level]);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}
