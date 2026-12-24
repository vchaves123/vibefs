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

/* struct ucred (SO_PEERCRED) is declared by glibc only with this. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "vibefs_ctlsock.h"
#include "vibefs_os.h"
#include "vibefs_uuid.h"
#include "vibefs_user.h"
#include "vibefs_vfs.h"
#include "vibefs_subvol.h"

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL	0
#endif

#define FRAME_MAX	65536
#define MAX_FIELDS	(VIBEFS_CTL_MAXDEVS + 4)
#define REQ_TIMEOUT_MS	10000

static void
setmsg(char *msg, size_t msglen, const char *fmt, ...)
{
	va_list ap;

	if (msg == NULL || msglen == 0)
		return;
	va_start(ap, fmt);
	vsnprintf(msg, msglen, fmt, ap);
	va_end(ap);
}

/* ------------------------------------------------------------------ */
/* Where the socket is */

static int
ctl_dir(int create, char *out, size_t outlen)
{
	struct stat st;
	const char *x;
	uid_t u = geteuid();
	int n;

	if (u == 0)
		n = snprintf(out, outlen, "%s", access("/run", W_OK) == 0 ?
		    "/run/vibefs" : "/var/run/vibefs");
	else if ((x = getenv("XDG_RUNTIME_DIR")) != NULL && x[0] == '/')
		n = snprintf(out, outlen, "%s/vibefs", x);
	else
		n = snprintf(out, outlen, "/tmp/vibefs-%lu", (unsigned long)u);
	if (n < 0 || (size_t)n >= outlen)
		return ENAMETOOLONG;
	if (create && mkdir(out, 0700) != 0 && errno != EEXIST)
		return errno;
	if (lstat(out, &st) != 0)
		return errno;
	/* Private and ours, or somebody else could have made it for us. */
	if (!S_ISDIR(st.st_mode) || st.st_uid != u || (st.st_mode & 077) != 0)
		return EACCES;
	return 0;
}

static uint64_t
fnv1a(const char *s)
{
	uint64_t h = 14695981039346656037ull;

	for (; *s != '\0'; s++) {
		h ^= (unsigned char)*s;
		h *= 1099511628211ull;
	}
	return h;
}

static int
sock_of(const char *real, int create, char *out, size_t outlen)
{
	char dir[PATH_MAX];
	int error, n;

	error = ctl_dir(create, dir, sizeof(dir));
	if (error != 0)
		return error;
	n = snprintf(out, outlen, "%s/%016llx.sock", dir,
	    (unsigned long long)fnv1a(real));
	if (n < 0 || (size_t)n >= outlen ||
	    (size_t)n >= sizeof(((struct sockaddr_un *)0)->sun_path))
		return ENAMETOOLONG;
	return 0;
}

int
vibefs_ctlsock_path(const char *mountpoint, int create, char *out,
    size_t outlen)
{
	char real[PATH_MAX];

	if (realpath(mountpoint, real) == NULL)
		return errno;
	return sock_of(real, create, out, outlen);
}

/* The same for a mount point as the mount table has it: no lookup. */
int
vibefs_ctlsock_path_of(const char *mountpoint, char *out, size_t outlen)
{
	return sock_of(mountpoint, 0, out, outlen);
}

/* ------------------------------------------------------------------ */
/* Frames */

static int
fd_wait(int fd, short ev, int timeout_ms)
{
	struct pollfd p;
	int r;

	p.fd = fd;
	p.events = ev;
	for (;;) {
		p.revents = 0;
		r = poll(&p, 1, timeout_ms);
		if (r > 0)
			return 0;
		if (r == 0)
			return ETIMEDOUT;
		if (errno != EINTR)
			return errno;
	}
}

static uint64_t
now_ms(void)
{
	struct timespec ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* Reads len bytes; the whole read, not each piece, ends at deadline (ms). */
static int
read_full(int fd, uint8_t *buf, size_t len, uint64_t deadline)
{
	ssize_t n;
	uint64_t now;
	int error;

	while (len > 0) {
		now = now_ms();
		if (deadline == UINT64_MAX) {
			error = fd_wait(fd, POLLIN, -1);
		} else {
			if (now >= deadline)
				return ETIMEDOUT;
			error = fd_wait(fd, POLLIN, (int)(deadline - now));
		}
		if (error != 0)
			return error;
		n = recv(fd, buf, len, 0);
		if (n < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			return errno;
		}
		if (n == 0)
			return ECONNRESET;
		buf += n;
		len -= (size_t)n;
	}
	return 0;
}

static int
write_full(int fd, const uint8_t *buf, size_t len)
{
	ssize_t n;

	while (len > 0) {
		n = send(fd, buf, len, MSG_NOSIGNAL);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN) {
				if (fd_wait(fd, POLLOUT, REQ_TIMEOUT_MS) != 0)
					return ETIMEDOUT;
				continue;
			}
			return errno;
		}
		buf += n;
		len -= (size_t)n;
	}
	return 0;
}

static int
frame_write(int fd, const uint8_t *payload, size_t len)
{
	uint8_t hdr[4];
	int error;

	if (len > FRAME_MAX)
		return EMSGSIZE;
	hdr[0] = (uint8_t)(len >> 24);
	hdr[1] = (uint8_t)(len >> 16);
	hdr[2] = (uint8_t)(len >> 8);
	hdr[3] = (uint8_t)len;
	error = write_full(fd, hdr, sizeof(hdr));
	if (error == 0 && len > 0)
		error = write_full(fd, payload, len);
	return error;
}

/* Reads a frame into buf (cap bytes); the payload gets a NUL after it. */
static int
frame_read(int fd, uint8_t *buf, size_t cap, size_t *lenp, int timeout_ms)
{
	uint8_t hdr[4];
	size_t len;
	int error;

	uint64_t deadline = timeout_ms < 0 ? UINT64_MAX :
	    now_ms() + (uint64_t)timeout_ms;

	/* One limit for the whole frame: a slow sender cannot hold the server. */
	error = read_full(fd, hdr, sizeof(hdr), deadline);
	if (error != 0)
		return error;
	len = ((size_t)hdr[0] << 24) | ((size_t)hdr[1] << 16) |
	    ((size_t)hdr[2] << 8) | hdr[3];
	if (len > FRAME_MAX || len + 1 > cap)
		return EMSGSIZE;
	error = read_full(fd, buf, len, deadline);
	if (error != 0)
		return error;
	buf[len] = '\0';
	*lenp = len;
	return 0;
}

/*
 * The fields of a payload: NUL-terminated strings, which must fill it
 * exactly. Returns their number, or -1.
 */
static int
frame_fields(uint8_t *buf, size_t len, char **f, unsigned maxf)
{
	size_t i = 0;
	unsigned n = 0;

	if (len == 0 || buf[len - 1] != '\0')
		return -1;
	while (i < len) {
		if (n == maxf)
			return -1;
		f[n++] = (char *)buf + i;
		i += strlen((char *)buf + i) + 1;
	}
	return (int)n;
}

/* Appends a string and its NUL to a payload. */
static int
app(uint8_t *buf, size_t cap, size_t *len, const char *s)
{
	size_t n = strlen(s) + 1;

	if (*len + n > cap)
		return EMSGSIZE;
	memcpy(buf + *len, s, n);
	*len += n;
	return 0;
}

static int
appf(uint8_t *buf, size_t cap, size_t *len, const char *fmt, ...)
{
	char tmp[256];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(tmp, sizeof(tmp), fmt, ap);
	va_end(ap);
	return app(buf, cap, len, tmp);
}

/* ------------------------------------------------------------------ */
/* The daemon side */

struct vibefs_ctlsrv {
	struct vibefs_mount *cs_mount;
	struct vibefs_vfs *cs_vfs;		/* NULL: no subvolume verbs */
	char		cs_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
	int		cs_lfd;
	int		cs_wake[2];
	int		cs_running;
	uint32_t	cs_sector;
	vibefs_thread_t	cs_thread;
	struct vibefs_dev *cs_devs[VIBEFS_CTL_MAXDEVS];
	unsigned	cs_ndevs;
};

/* Is the peer the user of this daemon, or the superuser? */
static int
peer_ok(int fd)
{
	uid_t uid;

#if defined(SO_PEERCRED)
	struct ucred uc;
	socklen_t l = sizeof(uc);

	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &uc, &l) != 0)
		return 0;
	uid = uc.uid;
#else
	gid_t gid;

	if (getpeereid(fd, &uid, &gid) != 0)
		return 0;
#endif
	return uid == geteuid() || uid == 0;
}

static int
send_err(int fd, int error, const char *msg)
{
	uint8_t buf[1024];
	size_t len = 0;

	if (app(buf, sizeof(buf), &len, "ERR") != 0 ||
	    appf(buf, sizeof(buf), &len, "%d", error) != 0 ||
	    app(buf, sizeof(buf), &len, msg) != 0) {
		len = 0;
		(void)app(buf, sizeof(buf), &len, "ERR");
		(void)appf(buf, sizeof(buf), &len, "%d", error);
		(void)app(buf, sizeof(buf), &len, "");
	}
	return frame_write(fd, buf, len);
}

static int
parse_u(const char *s, unsigned long long max, unsigned long long *out)
{
	char *end;
	unsigned long long v;

	if (*s == '\0' || *s < '0' || *s > '9')
		return -1;
	errno = 0;
	v = strtoull(s, &end, 10);
	if (errno != 0 || *end != '\0' || v > max)
		return -1;
	*out = v;
	return 0;
}

static int
same_file(const char *a, const char *b)
{
	struct stat sa, sb;

	if (stat(a, &sa) != 0 || stat(b, &sb) != 0)
		return 0;
	if (S_ISBLK(sa.st_mode) || S_ISCHR(sa.st_mode))
		return (S_ISBLK(sb.st_mode) || S_ISCHR(sb.st_mode)) &&
		    sa.st_rdev == sb.st_rdev;
	return sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
}

static void
srv_grow(struct vibefs_ctlsrv *s, int fd, char **f, int nf)
{
	struct vibefs_grow_args ga;
	struct vibefs_grow_result res;
	struct vibefs_dev *nd[VIBEFS_CTL_MAXDEVS];
	uint8_t buf[512];
	char msg[512];
	unsigned long long flags;
	unsigned n = (unsigned)nf - 2, i, j, nopen = 0;
	size_t len = 0;
	int error = 0;

	msg[0] = '\0';
	if (nf < 2 || parse_u(f[1], VIBEFS_GROW_DRYRUN | VIBEFS_GROW_FORCE,
	    &flags) != 0) {
		(void)send_err(fd, EINVAL, "bad flags");
		return;
	}
	if (n > VIBEFS_CTL_MAXDEVS || s->cs_ndevs + n > VIBEFS_CTL_MAXDEVS) {
		(void)send_err(fd, E2BIG, "too many disks");
		return;
	}
	for (i = 0; i < n; i++) {
		if (f[2 + i][0] != '/') {
			(void)send_err(fd, EINVAL, "the path of a disk must "
			    "be absolute");
			return;
		}
		for (j = 0; j < i; j++)
			if (strcmp(f[2 + i], f[2 + j]) == 0 ||
			    same_file(f[2 + i], f[2 + j])) {
				(void)send_err(fd, EEXIST, "a disk is given "
				    "twice");
				return;
			}
	}
	for (i = 0; i < n && error == 0; i++) {
		error = vibefs_user_dev_open(f[2 + i], 0, s->cs_sector,
		    &nd[nopen]);
		if (error != 0)
			setmsg(msg, sizeof(msg), "%s: %s", f[2 + i],
			    strerror(error));
		else
			nopen++;
	}
	if (error == 0) {
		memset(&ga, 0, sizeof(ga));
		ga.ga_new = nd;
		ga.ga_nnew = n;
		ga.ga_flags = (int)flags;
		memset(&res, 0, sizeof(res));
		error = vibefs_mount_grow(s->cs_mount, &ga, &res, msg,
		    sizeof(msg));
	}
	/* The file system keeps the devices it took, and only those. */
	for (i = 0; i < nopen; i++) {
		if (vibefs_mount_has_dev(s->cs_mount, nd[i]))
			s->cs_devs[s->cs_ndevs++] = nd[i];
		else
			vibefs_dev_close(nd[i]);
	}
	if (error != 0) {
		(void)send_err(fd, error, msg);
		return;
	}
	if (app(buf, sizeof(buf), &len, "OK") != 0 ||
	    appf(buf, sizeof(buf), &len, "%u", res.gr_disks_added) != 0 ||
	    appf(buf, sizeof(buf), &len, "%u", res.gr_disks_grown) != 0 ||
	    appf(buf, sizeof(buf), &len, "%u", res.gr_regions_added) != 0 ||
	    appf(buf, sizeof(buf), &len, "%llu",
	    (unsigned long long)res.gr_blocks_added) != 0 ||
	    appf(buf, sizeof(buf), &len, "%d", res.gr_capped) != 0 ||
	    appf(buf, sizeof(buf), &len, "%d", res.gr_strip_moved) != 0 ||
	    appf(buf, sizeof(buf), &len, "%u", res.gr_nregions) != 0 ||
	    appf(buf, sizeof(buf), &len, "%u", res.gr_ndisks) != 0) {
		(void)send_err(fd, EMSGSIZE, "reply too long");
		return;
	}
	(void)frame_write(fd, buf, len);
}

/* The disk the request names: a path of a device that is a member, or #N. */
static int
find_disk(struct vibefs_ctlsrv *s, const char *what, uint32_t *idx)
{
	struct vibefs_ctl_info ci;
	unsigned long long v;
	uint32_t d;
	const char *nm;

	vibefs_mount_ctl_info(s->cs_mount, &ci);
	if (what[0] == '#') {
		if (parse_u(what + 1, UINT32_MAX, &v) != 0)
			return EINVAL;
		if (vibefs_mount_disk_name(s->cs_mount, (uint32_t)v) == NULL)
			return ENOENT;
		*idx = (uint32_t)v;
		return 0;
	}
	for (d = 0; d < ci.ci_ndisks; d++) {
		nm = vibefs_mount_disk_name(s->cs_mount, d);
		if (nm != NULL && (strcmp(nm, what) == 0 || same_file(nm, what))) {
			*idx = d;
			return 0;
		}
	}
	return ENOENT;
}

static void
srv_trim(struct vibefs_ctlsrv *s, int fd, int nf)
{
	uint8_t buf[64];
	uint64_t bytes = 0;
	size_t len = 0;
	int error;

	if (nf != 1) {
		(void)send_err(fd, EINVAL, "bad request");
		return;
	}
	error = vibefs_mount_trim(s->cs_mount, &bytes);
	if (error != 0) {
		(void)send_err(fd, error, error == EOPNOTSUPP ?
		    "a disk has no TRIM" : "TRIM failed");
		return;
	}
	if (app(buf, sizeof(buf), &len, "OK") != 0 ||
	    appf(buf, sizeof(buf), &len, "%llu",
	    (unsigned long long)bytes) != 0) {
		(void)send_err(fd, EMSGSIZE, "reply too long");
		return;
	}
	(void)frame_write(fd, buf, len);
}

/* "CACHE" and, to change the ceiling, the new one. */
static void
srv_cache(struct vibefs_ctlsrv *s, int fd, char **f, int nf)
{
	uint8_t buf[256];
	char out[128];
	size_t len = 0;
	int error;

	if (nf != 1 && nf != 2) {
		(void)send_err(fd, EINVAL, "bad request");
		return;
	}
	error = vibefs_mount_cache(s->cs_mount, nf == 2 ? f[1] : "", out,
	    sizeof(out));
	if (error != 0) {
		(void)send_err(fd, error, error == EINVAL ?
		    "not a ceiling: MiB, or a percentage" : "cache not changed");
		return;
	}
	if (app(buf, sizeof(buf), &len, "OK") != 0 ||
	    app(buf, sizeof(buf), &len, out) != 0) {
		(void)send_err(fd, EMSGSIZE, "reply too long");
		return;
	}
	(void)frame_write(fd, buf, len);
}

/* "FREEZE" seconds text, and "THAW". */
static void
srv_freeze(struct vibefs_ctlsrv *s, int fd, char **f, int nf)
{
	uint8_t buf[16];
	char msg[256];
	unsigned long long seconds = 0;
	size_t len = 0;
	int error;

	msg[0] = '\0';
	if (strcmp(f[0], "THAW") == 0 && nf == 1) {
		error = vibefs_mount_ext_thaw(s->cs_mount);
		if (error == EINVAL)
			snprintf(msg, sizeof(msg), "not frozen");
		else if (error != 0)
			snprintf(msg, sizeof(msg), "thawed, but the freeze "
			    "mark stayed on a disk");
	} else if (strcmp(f[0], "FREEZE") == 0 && nf == 3 &&
	    parse_u(f[1], UINT32_MAX, &seconds) == 0) {
		error = vibefs_mount_ext_freeze(s->cs_mount, f[2],
		    (unsigned)seconds, msg, sizeof(msg));
	} else {
		(void)send_err(fd, EINVAL, "bad request");
		return;
	}
	if (error != 0) {
		(void)send_err(fd, error, msg);
		return;
	}
	if (app(buf, sizeof(buf), &len, "OK") == 0)
		(void)frame_write(fd, buf, len);
}

static void
srv_remove(struct vibefs_ctlsrv *s, int fd, char **f, int nf)
{
	struct vibefs_remove_args ra;
	struct vibefs_remove_result rr;
	uint8_t buf[512];
	char msg[512];
	unsigned long long flags;
	size_t len = 0;
	int error;

	msg[0] = '\0';
	if (nf != 3 || parse_u(f[1], VIBEFS_REMOVE_DRYRUN, &flags) != 0) {
		(void)send_err(fd, EINVAL, "bad request");
		return;
	}
	memset(&ra, 0, sizeof(ra));
	ra.ra_flags = (int)flags;
	error = find_disk(s, f[2], &ra.ra_disk);
	if (error != 0) {
		(void)send_err(fd, error, "not a disk of this file system");
		return;
	}
	memset(&rr, 0, sizeof(rr));
	error = vibefs_mount_remove(s->cs_mount, &ra, &rr, msg, sizeof(msg));
	if (error != 0) {
		(void)send_err(fd, error, msg);
		return;
	}
	if (app(buf, sizeof(buf), &len, "OK") != 0 ||
	    appf(buf, sizeof(buf), &len, "%u", rr.rr_regions_moved) != 0 ||
	    appf(buf, sizeof(buf), &len, "%u", rr.rr_regions_copied) != 0 ||
	    appf(buf, sizeof(buf), &len, "%u", rr.rr_regions_retired) != 0 ||
	    appf(buf, sizeof(buf), &len, "%u", rr.rr_crit_moved) != 0 ||
	    appf(buf, sizeof(buf), &len, "%llu", (unsigned long long)rr.rr_bytes) != 0 ||
	    appf(buf, sizeof(buf), &len, "%d", rr.rr_done) != 0 ||
	    appf(buf, sizeof(buf), &len, "%d", rr.rr_wiped) != 0) {
		(void)send_err(fd, EMSGSIZE, "reply too long");
		return;
	}
	(void)frame_write(fd, buf, len);
}

struct svlist_arg {
	uint8_t		*buf;
	size_t		cap, len;
	unsigned	n;
	int		full;
};

static int
svlist_fn(void *arg, const struct vibefs_subvol_info *si)
{
	struct svlist_arg *a = arg;

	if (appf(a->buf, a->cap, &a->len, "%u", si->si_id) != 0 ||
	    app(a->buf, a->cap, &a->len, si->si_name) != 0 ||
	    appf(a->buf, a->cap, &a->len, "%llu", (unsigned long long)si->si_root) != 0 ||
	    appf(a->buf, a->cap, &a->len, "%d", si->si_state) != 0) {
		a->full = 1;
		return 1;
	}
	a->n++;
	return 0;
}

/*
 * The subvolume operations, through the vfs when the daemon gave it (the
 * gate of a remount, and the subvolume that is mounted cannot go), else
 * straight on the mount.
 */
static int
sv_create(struct vibefs_ctlsrv *s, const char *name, uint32_t *idp)
{
	int error;

	if (s->cs_vfs != NULL)
		return vibefs_vfs_subvol_create(s->cs_vfs, name, idp);
	/* The bit first, as in vibefs_vfs_subvol_create. */
	error = vibefs_mount_need_ro_compat(s->cs_mount, VIBEFS_RO_COMPAT_SUBVOL);
	if (error == 0)
		error = vibefs_subvol_create(s->cs_mount->mnt_ictx, name, idp);
	return error;
}

static int
sv_list(struct vibefs_ctlsrv *s,
    int (*fn)(void *, const struct vibefs_subvol_info *), void *arg)
{
	if (s->cs_vfs != NULL)
		return vibefs_vfs_subvol_list(s->cs_vfs, fn, arg);
	return vibefs_subvol_list(s->cs_mount->mnt_ictx, fn, arg);
}

static int
sv_delete(struct vibefs_ctlsrv *s, const char *name, uint32_t *idp)
{
	uint32_t id = 0;
	int error;

	if (s->cs_vfs != NULL) {
		error = vibefs_vfs_subvol_find(s->cs_vfs, name, &id);
		*idp = id;
		if (error == 0)
			error = vibefs_vfs_subvol_delete(s->cs_vfs, id);
		return error;
	}
	error = vibefs_subvol_find(s->cs_mount->mnt_ictx, name, &id);
	*idp = id;
	if (error == 0)
		error = vibefs_subvol_delete(s->cs_mount->mnt_ictx, id);
	return error;
}

/* SVCREATE name, SVDELETE name, SVLIST. */
static void
srv_subvol(struct vibefs_ctlsrv *s, int fd, char **f, int nf)
{
	uint8_t buf[FRAME_MAX];
	struct svlist_arg sa;
	size_t len = 0, cnt_at;
	uint32_t id = 0;
	int error = 0;

	if (strcmp(f[0], "SVLIST") == 0) {
		if (nf != 1) {
			(void)send_err(fd, EINVAL, "bad request");
			return;
		}
		/* "OK", the count (patched below), then four fields each. */
		if (app(buf, sizeof(buf), &len, "OK") != 0 ||
		    app(buf, sizeof(buf), &len, "00000000") != 0) {
			(void)send_err(fd, EMSGSIZE, "reply too long");
			return;
		}
		cnt_at = len - 9;
		sa.buf = buf;
		sa.cap = sizeof(buf);
		sa.len = len;
		sa.n = 0;
		sa.full = 0;
		error = sv_list(s, svlist_fn, &sa);
		if (sa.full) {
			(void)send_err(fd, EMSGSIZE, "too many subvolumes");
			return;
		}
		if (error != 0) {
			(void)send_err(fd, error, "the subvolume table cannot be read");
			return;
		}
		snprintf((char *)buf + cnt_at, 9, "%08u", sa.n);
		(void)frame_write(fd, buf, sa.len);
		return;
	}
	if (nf != 2) {
		(void)send_err(fd, EINVAL, "bad request");
		return;
	}
	if (strcmp(f[0], "SVCREATE") == 0) {
		error = sv_create(s, f[1], &id);
	} else {
		error = sv_delete(s, f[1], &id);
	}
	if (error != 0) {
		(void)send_err(fd, error, strcmp(f[0], "SVCREATE") == 0 ?
		    "the subvolume was not made" : "the subvolume was not removed");
		return;
	}
	if (app(buf, sizeof(buf), &len, "OK") != 0 ||
	    appf(buf, sizeof(buf), &len, "%u", id) != 0) {
		(void)send_err(fd, EMSGSIZE, "reply too long");
		return;
	}
	(void)frame_write(fd, buf, len);
}

static void
srv_info(struct vibefs_ctlsrv *s, int fd)
{
	struct vibefs_ctl_info ci;
	char uu[VIBEFS_UUID_TEXT_LEN + 1];
	uint8_t buf[512];
	size_t len = 0;

	vibefs_mount_ctl_info(s->cs_mount, &ci);
	vibefs_uuid_format(&ci.ci_fs_uuid, uu);
	if (app(buf, sizeof(buf), &len, "OK") != 0 ||
	    app(buf, sizeof(buf), &len, uu) != 0 ||
	    app(buf, sizeof(buf), &len, ci.ci_name) != 0 ||
	    appf(buf, sizeof(buf), &len, "%u", ci.ci_ndisks) != 0 ||
	    appf(buf, sizeof(buf), &len, "%u", ci.ci_nregions) != 0 ||
	    appf(buf, sizeof(buf), &len, "%d", ci.ci_rdonly) != 0) {
		(void)send_err(fd, EMSGSIZE, "reply too long");
		return;
	}
	(void)frame_write(fd, buf, len);
}

static void
srv_usage(struct vibefs_ctlsrv *s, int fd)
{
	uint8_t buf[16384];
	struct vibefs_vusage *u;
	size_t len = 0;
	unsigned d;
	int error;

	u = malloc(sizeof(*u));
	if (u == NULL) {
		(void)send_err(fd, ENOMEM, "out of memory");
		return;
	}
	error = vibefs_mount_usage(s->cs_mount, u);
	if (error != 0) {
		(void)send_err(fd, error, "the space cannot be counted");
		free(u);
		return;
	}
	/* Names never hold a NUL or a newline of their own: fields are NUL-ended. */
	if (app(buf, sizeof(buf), &len, "OK") != 0 ||
	    appf(buf, sizeof(buf), &len, "%llu", (unsigned long long)u->u_total) != 0 ||
	    appf(buf, sizeof(buf), &len, "%llu", (unsigned long long)u->u_free) != 0 ||
	    appf(buf, sizeof(buf), &len, "%llu", (unsigned long long)u->u_avail) != 0 ||
	    appf(buf, sizeof(buf), &len, "%u", u->u_ndisks) != 0)
		goto big;
	for (d = 0; d < u->u_ndisks; d++)
		if (app(buf, sizeof(buf), &len, u->u_disk[d].ud_name) != 0 ||
		    appf(buf, sizeof(buf), &len, "%u", u->u_disk[d].ud_regions) != 0 ||
		    appf(buf, sizeof(buf), &len, "%llu", (unsigned long long)u->u_disk[d].ud_total) != 0 ||
		    appf(buf, sizeof(buf), &len, "%llu", (unsigned long long)u->u_disk[d].ud_free) != 0 ||
		    appf(buf, sizeof(buf), &len, "%llu", (unsigned long long)u->u_disk[d].ud_avail) != 0)
			goto big;
	free(u);
	(void)frame_write(fd, buf, len);
	return;
big:
	free(u);
	(void)send_err(fd, EMSGSIZE, "reply too long");
}

static void
srv_conn(struct vibefs_ctlsrv *s, int fd)
{
	static const char eproto[] = "malformed request";
	uint8_t buf[FRAME_MAX + 1];
	char *f[MAX_FIELDS];
	size_t len;
	int nf;

	if (!peer_ok(fd)) {
		(void)send_err(fd, EPERM, "not the user of this mount");
		return;
	}
	if (frame_read(fd, buf, sizeof(buf), &len, REQ_TIMEOUT_MS) != 0)
		return;
	nf = frame_fields(buf, len, f, MAX_FIELDS);
	if (nf < 1) {
		(void)send_err(fd, EPROTO, eproto);
		return;
	}
	if (strcmp(f[0], "INFO") == 0 && nf == 1)
		srv_info(s, fd);
	else if (strcmp(f[0], "USAGE") == 0 && nf == 1)
		srv_usage(s, fd);
	else if (strcmp(f[0], "GROW") == 0)
		srv_grow(s, fd, f, nf);
	else if (strcmp(f[0], "FREEZE") == 0 || strcmp(f[0], "THAW") == 0)
		srv_freeze(s, fd, f, nf);
	else if (strcmp(f[0], "CACHE") == 0)
		srv_cache(s, fd, f, nf);
	else if (strcmp(f[0], "TRIM") == 0)
		srv_trim(s, fd, nf);
	else if (strcmp(f[0], "REMOVE") == 0)
		srv_remove(s, fd, f, nf);
	else if ((strcmp(f[0], "SVCREATE") == 0 ||
	    strcmp(f[0], "SVDELETE") == 0) &&
	    vibefs_mount_frozen(s->cs_mount))
		(void)send_err(fd, EBUSY, "the file system is frozen");
	else if (strcmp(f[0], "SVCREATE") == 0 || strcmp(f[0], "SVDELETE") == 0 ||
	    strcmp(f[0], "SVLIST") == 0)
		srv_subvol(s, fd, f, nf);
	else
		(void)send_err(fd, EPROTO, "unknown request");
}

static void
srv_main(void *arg)
{
	struct vibefs_ctlsrv *s = arg;
	struct pollfd p[2];
	int fd;

	for (;;) {
		p[0].fd = s->cs_lfd;
		p[0].events = POLLIN;
		p[1].fd = s->cs_wake[0];
		p[1].events = POLLIN;
		p[0].revents = p[1].revents = 0;
		if (poll(p, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			vibefs_os_log(VIBEFS_LOG_ERR, "control socket: poll: "
			    "%s", strerror(errno));
			return;
		}
		if (p[1].revents != 0)
			return;
		if (p[0].revents == 0)
			continue;
		fd = accept(s->cs_lfd, NULL, NULL);
		if (fd < 0) {
			/* A peer that left before we looked is no news. */
			continue;
		}
		srv_conn(s, fd);
		(void)close(fd);
	}
}

/* Is anybody answering at path? */
static int
sock_alive(const char *path)
{
	struct sockaddr_un sa;
	int fd, r;

	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return 0;
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
	r = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
	(void)close(fd);
	return r == 0;
}

void
vibefs_ctlsrv_set_vfs(struct vibefs_ctlsrv *s, struct vibefs_vfs *v)
{
	s->cs_vfs = v;
}

int
vibefs_ctlsrv_start(struct vibefs_ctlsrv **sp, struct vibefs_mount *m,
    const char *mountpoint, const char *sockpath, uint32_t sector, char *msg,
    size_t msglen)
{
	struct vibefs_ctlsrv *s;
	struct sockaddr_un sa;
	char path[PATH_MAX];
	mode_t old;
	int error;

	*sp = NULL;
	if (sockpath == NULL) {
		error = vibefs_ctlsock_path(mountpoint, 1, path, sizeof(path));
		if (error != 0) {
			setmsg(msg, msglen, "control socket path: %s",
			    strerror(error));
			return error;
		}
		sockpath = path;
	}
	if (strlen(sockpath) >= sizeof(sa.sun_path)) {
		setmsg(msg, msglen, "control socket path too long");
		return ENAMETOOLONG;
	}
	s = vibefs_os_alloc(sizeof(*s));
	if (s == NULL) {
		setmsg(msg, msglen, "out of memory");
		return ENOMEM;
	}
	memset(s, 0, sizeof(*s));
	s->cs_mount = m;
	s->cs_sector = sector;
	s->cs_lfd = -1;
	s->cs_wake[0] = s->cs_wake[1] = -1;
	snprintf(s->cs_path, sizeof(s->cs_path), "%s", sockpath);

	if (sock_alive(sockpath)) {
		setmsg(msg, msglen, "%s: another daemon answers there",
		    sockpath);
		error = EADDRINUSE;
		goto fail;
	}
	if (unlink(sockpath) != 0 && errno != ENOENT) {
		setmsg(msg, msglen, "%s: %s", sockpath, strerror(errno));
		error = errno;
		goto fail;
	}
	s->cs_lfd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (s->cs_lfd < 0) {
		error = errno;
		setmsg(msg, msglen, "socket: %s", strerror(error));
		goto fail;
	}
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", sockpath);
	old = umask(0177);
	error = bind(s->cs_lfd, (struct sockaddr *)&sa, sizeof(sa)) != 0 ?
	    errno : 0;
	(void)umask(old);
	if (error != 0) {
		setmsg(msg, msglen, "%s: %s", sockpath, strerror(error));
		goto fail;
	}
	if (chmod(sockpath, 0600) != 0 || listen(s->cs_lfd, 4) != 0) {
		error = errno;
		setmsg(msg, msglen, "%s: %s", sockpath, strerror(error));
		(void)unlink(sockpath);
		goto fail;
	}
	if (pipe(s->cs_wake) != 0) {
		error = errno;
		setmsg(msg, msglen, "pipe: %s", strerror(error));
		(void)unlink(sockpath);
		goto fail;
	}
	error = vibefs_thread_create(&s->cs_thread, srv_main, s, "vibefs-ctl");
	if (error != 0) {
		setmsg(msg, msglen, "cannot start the thread (errno %d)",
		    error);
		(void)unlink(sockpath);
		goto fail;
	}
	s->cs_running = 1;
	*sp = s;
	return 0;
fail:
	if (s->cs_lfd >= 0)
		(void)close(s->cs_lfd);
	if (s->cs_wake[0] >= 0)
		(void)close(s->cs_wake[0]);
	if (s->cs_wake[1] >= 0)
		(void)close(s->cs_wake[1]);
	vibefs_os_free(s, sizeof(*s));
	return error;
}

void
vibefs_ctlsrv_stop(struct vibefs_ctlsrv *s)
{
	ssize_t r;

	if (s == NULL || !s->cs_running)
		return;
	r = write(s->cs_wake[1], "x", 1);
	(void)r;
	vibefs_thread_join(&s->cs_thread);
	s->cs_running = 0;
	(void)unlink(s->cs_path);
	(void)close(s->cs_lfd);
	(void)close(s->cs_wake[0]);
	(void)close(s->cs_wake[1]);
	s->cs_lfd = s->cs_wake[0] = s->cs_wake[1] = -1;
}

void
vibefs_ctlsrv_destroy(struct vibefs_ctlsrv *s)
{
	unsigned i;

	if (s == NULL)
		return;
	vibefs_ctlsrv_stop(s);
	for (i = 0; i < s->cs_ndevs; i++)
		vibefs_dev_close(s->cs_devs[i]);
	vibefs_os_free(s, sizeof(*s));
}

/* ------------------------------------------------------------------ */
/* The client side */

/* One request, one reply; *f are the fields of the reply, in buf. */
static int
client_call(const char *sockpath, const uint8_t *req, size_t reqlen,
    uint8_t *buf, size_t cap, char **f, unsigned maxf, int *nf, char *msg,
    size_t msglen)
{
	struct sockaddr_un sa;
	size_t len;
	int fd, error, e;

	if (strlen(sockpath) >= sizeof(sa.sun_path)) {
		setmsg(msg, msglen, "socket path too long");
		return ENAMETOOLONG;
	}
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) {
		error = errno;
		setmsg(msg, msglen, "socket: %s", strerror(error));
		return error;
	}
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", sockpath);
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		error = errno;
		setmsg(msg, msglen, "%s: %s", sockpath, strerror(error));
		(void)close(fd);
		return error;
	}
	error = frame_write(fd, req, reqlen);
	if (error == 0)
		/* A grow may take long: no limit on the wait for the answer. */
		error = frame_read(fd, buf, cap, &len, -1);
	(void)close(fd);
	if (error != 0) {
		setmsg(msg, msglen, "%s: %s", sockpath, strerror(error));
		return error;
	}
	*nf = frame_fields(buf, len, f, maxf);
	if (*nf < 1) {
		setmsg(msg, msglen, "%s: malformed answer", sockpath);
		return EPROTO;
	}
	if (strcmp(f[0], "ERR") == 0) {
		unsigned long long v;

		if (*nf != 3 || parse_u(f[1], INT_MAX, &v) != 0) {
			setmsg(msg, msglen, "%s: malformed answer", sockpath);
			return EPROTO;
		}
		e = (int)v;
		setmsg(msg, msglen, "%s", f[2]);
		return e != 0 ? e : EIO;
	}
	if (strcmp(f[0], "OK") != 0) {
		setmsg(msg, msglen, "%s: malformed answer", sockpath);
		return EPROTO;
	}
	return 0;
}

int
vibefs_ctlsock_info(const char *sockpath, struct vibefs_ctl_info *ci,
    char *msg, size_t msglen)
{
	uint8_t req[16], buf[1024];
	char *f[16];
	unsigned long long nd, nr, ro;
	size_t len = 0;
	int nf, error;

	if (app(req, sizeof(req), &len, "INFO") != 0)
		return EMSGSIZE;
	error = client_call(sockpath, req, len, buf, sizeof(buf), f, 16, &nf, msg,
	    msglen);
	if (error != 0)
		return error;
	if (nf != 6 || vibefs_uuid_parse(f[1], &ci->ci_fs_uuid) != 0 ||
	    strlen(f[2]) > VIBEFS_FS_NAME_FIELD ||
	    parse_u(f[3], UINT32_MAX, &nd) != 0 ||
	    parse_u(f[4], UINT32_MAX, &nr) != 0 ||
	    parse_u(f[5], 1, &ro) != 0) {
		setmsg(msg, msglen, "%s: malformed answer", sockpath);
		return EPROTO;
	}
	memset(ci->ci_name, 0, sizeof(ci->ci_name));
	memcpy(ci->ci_name, f[2], strlen(f[2]));
	ci->ci_ndisks = (uint32_t)nd;
	ci->ci_nregions = (uint32_t)nr;
	ci->ci_rdonly = (int)ro;
	return 0;
}

int
vibefs_ctlsock_grow(const char *sockpath, const char *const *paths,
    unsigned npaths, int flags, struct vibefs_grow_result *res, char *msg,
    size_t msglen)
{
	uint8_t req[FRAME_MAX], buf[1024];
	char *f[16];
	unsigned long long v[8];
	size_t len = 0;
	unsigned i;
	int nf, error;

	if (npaths > VIBEFS_CTL_MAXDEVS)
		return E2BIG;
	if (app(req, sizeof(req), &len, "GROW") != 0 ||
	    appf(req, sizeof(req), &len, "%d", flags) != 0)
		return EMSGSIZE;
	for (i = 0; i < npaths; i++)
		if (app(req, sizeof(req), &len, paths[i]) != 0) {
			setmsg(msg, msglen, "path too long");
			return ENAMETOOLONG;
		}
	error = client_call(sockpath, req, len, buf, sizeof(buf), f, 16, &nf, msg,
	    msglen);
	if (error != 0)
		return error;
	if (nf != 9)
		goto bad;
	for (i = 0; i < 8; i++)
		if (parse_u(f[1 + i], UINT64_MAX, &v[i]) != 0)
			goto bad;
	if (v[0] > UINT32_MAX || v[1] > UINT32_MAX || v[2] > UINT32_MAX ||
	    v[4] > 1 || v[5] > 1 || v[6] > UINT32_MAX || v[7] > UINT32_MAX)
		goto bad;
	memset(res, 0, sizeof(*res));
	res->gr_disks_added = (uint32_t)v[0];
	res->gr_disks_grown = (uint32_t)v[1];
	res->gr_regions_added = (uint32_t)v[2];
	res->gr_blocks_added = v[3];
	res->gr_capped = (int)v[4];
	res->gr_strip_moved = (int)v[5];
	res->gr_nregions = (uint32_t)v[6];
	res->gr_ndisks = (uint32_t)v[7];
	return 0;
bad:
	setmsg(msg, msglen, "%s: malformed answer", sockpath);
	return EPROTO;
}

int
vibefs_ctlsock_trim(const char *sockpath, uint64_t *bytesp, char *msg,
    size_t msglen)
{
	uint8_t req[16], buf[256];
	char *f[4];
	unsigned long long v;
	size_t len = 0;
	int nf, error;

	if (app(req, sizeof(req), &len, "TRIM") != 0)
		return EMSGSIZE;
	error = client_call(sockpath, req, len, buf, sizeof(buf), f, 4, &nf,
	    msg, msglen);
	if (error != 0)
		return error;
	if (nf != 2 || parse_u(f[1], UINT64_MAX, &v) != 0) {
		setmsg(msg, msglen, "%s: malformed answer", sockpath);
		return EPROTO;
	}
	*bytesp = v;
	return 0;
}

int
vibefs_ctlsock_cache(const char *sockpath, const char *spec, char *out,
    size_t outlen, char *msg, size_t msglen)
{
	uint8_t req[64], buf[256];
	char *f[4];
	size_t len = 0;
	int nf, error;

	if (app(req, sizeof(req), &len, "CACHE") != 0 ||
	    (spec[0] != '\0' && app(req, sizeof(req), &len, spec) != 0))
		return EMSGSIZE;
	error = client_call(sockpath, req, len, buf, sizeof(buf), f, 4, &nf,
	    msg, msglen);
	if (error != 0)
		return error;
	if (nf != 2) {
		setmsg(msg, msglen, "%s: malformed answer", sockpath);
		return EPROTO;
	}
	snprintf(out, outlen, "%s", f[1]);
	return 0;
}

int
vibefs_ctlsock_freeze(const char *sockpath, int thaw, const char *text,
    unsigned seconds, char *msg, size_t msglen)
{
	uint8_t req[512], buf[256];
	char *f[4], num[16];
	size_t len = 0;
	int nf;

	snprintf(num, sizeof(num), "%u", seconds);
	if (thaw ? app(req, sizeof(req), &len, "THAW") != 0 :
	    app(req, sizeof(req), &len, "FREEZE") != 0 ||
	    app(req, sizeof(req), &len, num) != 0 ||
	    app(req, sizeof(req), &len, text) != 0)
		return EMSGSIZE;
	return client_call(sockpath, req, len, buf, sizeof(buf), f, 4, &nf,
	    msg, msglen);
}

int
vibefs_ctlsock_remove(const char *sockpath, const char *disk, int flags,
    struct vibefs_remove_result *res, char *msg, size_t msglen)
{
	uint8_t req[FRAME_MAX], buf[1024];
	char *f[16];
	unsigned long long v[7];
	size_t len = 0;
	unsigned i;
	int nf, error;

	if (app(req, sizeof(req), &len, "REMOVE") != 0 ||
	    appf(req, sizeof(req), &len, "%d", flags) != 0 ||
	    app(req, sizeof(req), &len, disk) != 0) {
		setmsg(msg, msglen, "name too long");
		return EMSGSIZE;
	}
	error = client_call(sockpath, req, len, buf, sizeof(buf), f, 16, &nf, msg,
	    msglen);
	if (error != 0)
		return error;
	if (nf != 8)
		goto bad;
	for (i = 0; i < 7; i++)
		if (parse_u(f[1 + i], UINT64_MAX, &v[i]) != 0)
			goto bad;
	memset(res, 0, sizeof(*res));
	res->rr_regions_moved = (uint32_t)v[0];
	res->rr_regions_copied = (uint32_t)v[1];
	res->rr_regions_retired = (uint32_t)v[2];
	res->rr_crit_moved = (uint32_t)v[3];
	res->rr_bytes = v[4];
	res->rr_done = (int)v[5];
	res->rr_wiped = (int)v[6];
	return 0;
bad:
	setmsg(msg, msglen, "%s: malformed answer", sockpath);
	return EPROTO;
}

int
vibefs_ctlsock_subvol(const char *sockpath, const char *verb, const char *name,
    uint32_t *idp, char *msg, size_t msglen)
{
	uint8_t req[FRAME_MAX], buf[256];
	char *f[4];
	unsigned long long v;
	size_t len = 0;
	int nf, error;

	if (app(req, sizeof(req), &len, verb) != 0 ||
	    app(req, sizeof(req), &len, name) != 0) {
		setmsg(msg, msglen, "name too long");
		return EMSGSIZE;
	}
	error = client_call(sockpath, req, len, buf, sizeof(buf), f, 4, &nf, msg,
	    msglen);
	if (error != 0)
		return error;
	if (nf != 2 || parse_u(f[1], UINT32_MAX, &v) != 0) {
		setmsg(msg, msglen, "%s: malformed answer", sockpath);
		return EPROTO;
	}
	if (idp != NULL)
		*idp = (uint32_t)v;
	return 0;
}

int
vibefs_ctlsock_subvol_list(const char *sockpath, struct vibefs_subvol_info *out,
    unsigned cap, unsigned *np, char *msg, size_t msglen)
{
	uint8_t req[16], *buf;
	char **f;
	unsigned long long v[3];
	unsigned i, n;
	size_t len = 0;
	int nf, error;

	if (app(req, sizeof(req), &len, "SVLIST") != 0)
		return EMSGSIZE;
	buf = malloc(FRAME_MAX + 1);
	f = malloc((2 + 4 * (size_t)cap) * sizeof(*f));
	if (buf == NULL || f == NULL) {
		free(buf);
		free(f);
		return ENOMEM;
	}
	error = client_call(sockpath, req, len, buf, FRAME_MAX + 1, f,
	    (int)(2 + 4 * cap), &nf, msg, msglen);
	if (error != 0)
		goto out;
	if (nf < 2 || parse_u(f[1], UINT32_MAX, &v[0]) != 0 ||
	    nf != 2 + 4 * (int)v[0] || v[0] > cap)
		goto bad;
	n = (unsigned)v[0];
	for (i = 0; i < n; i++) {
		char **g = f + 2 + 4 * i;

		if (parse_u(g[0], UINT32_MAX, &v[0]) != 0 ||
		    parse_u(g[2], UINT64_MAX, &v[1]) != 0 ||
		    parse_u(g[3], 255, &v[2]) != 0 ||
		    strlen(g[1]) > VIBEFS_SUBVOL_NAME_MAX)
			goto bad;
		memset(&out[i], 0, sizeof(out[i]));
		out[i].si_id = (uint32_t)v[0];
		snprintf(out[i].si_name, sizeof(out[i].si_name), "%s", g[1]);
		out[i].si_root = v[1];
		out[i].si_state = (int)v[2];
	}
	*np = n;
	goto out;
bad:
	setmsg(msg, msglen, "%s: malformed answer", sockpath);
	error = EPROTO;
out:
	free(buf);
	free(f);
	return error;
}

int
vibefs_ctlsock_usage(const char *sockpath, struct vibefs_vusage *u, char *msg,
    size_t msglen)
{
	uint8_t buf[16384];
	char *f[5 + 5 * VIBEFS_VUSAGE_DISKS];
	uint8_t req[16];
	unsigned long long v[4];
	size_t len = 0;
	unsigned d, i;
	int nf, error;

	if (app(req, sizeof(req), &len, "USAGE") != 0)
		return EMSGSIZE;
	error = client_call(sockpath, req, len, buf, sizeof(buf), f,
	    sizeof(f) / sizeof(f[0]), &nf, msg, msglen);
	if (error != 0)
		return error;
	if (nf < 5 || parse_u(f[1], UINT64_MAX, &v[0]) != 0 ||
	    parse_u(f[2], UINT64_MAX, &v[1]) != 0 ||
	    parse_u(f[3], UINT64_MAX, &v[2]) != 0 ||
	    parse_u(f[4], VIBEFS_VUSAGE_DISKS, &v[3]) != 0 ||
	    nf != 5 + 5 * (int)v[3])
		goto bad;
	memset(u, 0, sizeof(*u));
	u->u_total = v[0];
	u->u_free = v[1];
	u->u_avail = v[2];
	u->u_ndisks = (uint32_t)v[3];
	for (d = 0; d < u->u_ndisks; d++) {
		char **g = f + 5 + 5 * d;
		unsigned long long r;

		if (strlen(g[0]) >= sizeof(u->u_disk[d].ud_name) ||
		    parse_u(g[1], UINT32_MAX, &r) != 0)
			goto bad;
		for (i = 0; i < 3; i++)
			if (parse_u(g[2 + i], UINT64_MAX, &v[i]) != 0)
				goto bad;
		strcpy(u->u_disk[d].ud_name, g[0]);
		u->u_disk[d].ud_regions = (uint32_t)r;
		u->u_disk[d].ud_total = v[0];
		u->u_disk[d].ud_free = v[1];
		u->u_disk[d].ud_avail = v[2];
	}
	return 0;
bad:
	setmsg(msg, msglen, "%s: malformed answer", sockpath);
	return EPROTO;
}
