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

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/random.h>
#endif

#include "vibefs_os.h"
#include "vibefs_user.h"

int vibefs_user_log_level = VIBEFS_LOG_INFO;
void (*vibefs_user_log_hook)(int level, const char *msg);
long vibefs_user_alloc_fail_after = -1;
int (*vibefs_user_mem_short_hook)(void);
long vibefs_user_thread_fail_after = -1;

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
	if (vibefs_user_alloc_fail_after >= 0 &&
	    vibefs_user_alloc_fail_after-- == 0)
		return NULL;
	return calloc(1, size);
}

void
vibefs_os_free(void *p, size_t size)
{
	(void)size;
	free(p);
}

void *
vibefs_os_ioalloc(size_t size)
{
	return vibefs_os_alloc(size);
}

void
vibefs_os_iofree(void *p, size_t size)
{
	vibefs_os_free(p, size);
}

uint64_t
vibefs_os_physmem(void)
{
	long pages = sysconf(_SC_PHYS_PAGES), size = sysconf(_SC_PAGESIZE);

	return pages > 0 && size > 0 ? (uint64_t)pages * (uint64_t)size : 0;
}

/*
 * Linux: less than a twentieth of the RAM available, looked at once a
 * second. Where there is no /proc/meminfo there is no pressure.
 */
int
vibefs_os_mem_short(void)
{
	static _Atomic long when;
	static _Atomic int last;
	unsigned long long total = 0, avail = 0;
	struct timespec ts;
	char line[128];
	FILE *f;

	if (vibefs_user_mem_short_hook != NULL)
		return vibefs_user_mem_short_hook();
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0 || ts.tv_sec == when)
		return last;
	when = ts.tv_sec;
	f = fopen("/proc/meminfo", "r");
	if (f == NULL)
		return 0;
	while (fgets(line, sizeof(line), f) != NULL) {
		(void)sscanf(line, "MemTotal: %llu", &total);
		(void)sscanf(line, "MemAvailable: %llu", &avail);
	}
	fclose(f);
	last = total != 0 && avail != 0 && avail < total / 20;
	return last;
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

/* Condition variables time out on the monotonic clock. */
void
vibefs_cond_init(vibefs_cond_t *c)
{
	pthread_condattr_t a;

	check(pthread_condattr_init(&a), "pthread_condattr_init");
	check(pthread_condattr_setclock(&a, CLOCK_MONOTONIC),
	    "pthread_condattr_setclock");
	check(pthread_cond_init(&c->c, &a), "pthread_cond_init");
	check(pthread_condattr_destroy(&a), "pthread_condattr_destroy");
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

int
vibefs_cond_timedwait(vibefs_cond_t *c, vibefs_mutex_t *m, uint64_t ns)
{
	struct timespec t;
	int error;

	check(clock_gettime(CLOCK_MONOTONIC, &t) == 0 ? 0 : errno,
	    "clock_gettime");
	ns += (uint64_t)t.tv_nsec;
	t.tv_sec += (time_t)(ns / 1000000000u);
	t.tv_nsec = (long)(ns % 1000000000u);
	error = pthread_cond_timedwait(&c->c, &m->m, &t);
	if (error == ETIMEDOUT)
		return ETIMEDOUT;
	check(error, "pthread_cond_timedwait");
	return 0;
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
	if (vibefs_user_thread_fail_after >= 0 &&
	    vibefs_user_thread_fail_after-- == 0)
		return EAGAIN;
	t->fn = fn;
	t->arg = arg;
	return pthread_create(&t->t, NULL, thread_start, t);
}

void
vibefs_thread_join(vibefs_thread_t *t)
{
	check(pthread_join(t->t, NULL), "pthread_join");
}

uintptr_t
vibefs_thread_self(void)
{
	return (uintptr_t)pthread_self();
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
#ifdef __linux__
	/* arc4random_buf needs glibc 2.36; getrandom needs 2.25. */
	uint8_t *p = buf;
	ssize_t n;

	while (len > 0) {
		n = getrandom(p, len, 0);
		if (n < 0 && errno == EINTR)
			continue;
		check(n > 0 ? 0 : (errno != 0 ? errno : EIO), "getrandom");
		p += n;
		len -= (size_t)n;
	}
#else
	arc4random_buf(buf, len);
#endif
}

static int
hexval(int ch)
{
	if (ch >= '0' && ch <= '9')
		return ch - '0';
	if (ch >= 'a' && ch <= 'f')
		return ch - 'a' + 10;
	if (ch >= 'A' && ch <= 'F')
		return ch - 'A' + 10;
	return -1;
}

/* The 32 hex digits of a machine-id file, if it has them. */
static int
machine_id(const char *path, uint8_t id[16])
{
	char line[64];
	FILE *f;
	int i, hi, lo, ok = 0;

	f = fopen(path, "r");
	if (f == NULL)
		return 0;
	if (fgets(line, sizeof(line), f) != NULL && strlen(line) >= 32) {
		ok = 1;
		for (i = 0; i < 16 && ok; i++) {
			hi = hexval((unsigned char)line[2 * i]);
			lo = hexval((unsigned char)line[2 * i + 1]);
			if (hi < 0 || lo < 0)
				ok = 0;
			else
				id[i] = (uint8_t)(hi << 4 | lo);
		}
	}
	fclose(f);
	return ok;
}

/*
 * The machine-id of systemd or D-Bus when there is one (Linux);
 * otherwise a hash of the host name (FNV-1a, two seeds), which two
 * machines with the same name share.
 */
void
vibefs_os_hostid(uint8_t id[16], char *name, size_t len)
{
	char host[256];
	uint64_t h[2] = { 0xcbf29ce484222325ull, 0x84222325cbf29ce4ull };
	size_t i;
	int k;

	if (gethostname(host, sizeof(host)) != 0)
		host[0] = '\0';
	host[sizeof(host) - 1] = '\0';
	if (len > 0)
		snprintf(name, len, "%s", host);
	if (machine_id("/etc/machine-id", id) ||
	    machine_id("/var/lib/dbus/machine-id", id))
		return;
	for (k = 0; k < 2; k++)
		for (i = 0; host[i] != '\0'; i++) {
			h[k] ^= (unsigned char)host[i];
			h[k] *= 0x100000001b3ull;
		}
	for (i = 0; i < 16; i++)
		id[i] = (uint8_t)(h[i / 8] >> (8 * (i % 8)));
}

void
vibefs_os_log(int level, const char *fmt, ...)
{
	static const char *const names[] = { "error", "warning", "", "" };
	va_list ap;
	char line[512];
	void (*hook)(int, const char *);

	if (level > vibefs_user_log_level)
		return;
	hook = vibefs_user_log_hook;
	if (hook != NULL) {
		va_start(ap, fmt);
		vsnprintf(line, sizeof(line), fmt, ap);
		va_end(ap);
		hook(level, line);
		return;
	}
	fputs("vibefs: ", stderr);
	if (level >= 0 && level <= VIBEFS_LOG_WARN)
		fprintf(stderr, "%s: ", names[level]);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}
