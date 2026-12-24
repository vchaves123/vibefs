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
 * mount_vibefs for Linux: mounts a Vibe FS file system, from image files
 * or disks, with FUSE (os/fuse/vibefs_fuse.h). The process stays as the
 * daemon of the mount until it is unmounted.
 *
 *   mount_vibefs [-dfhr] [-o option[,option...]] device ... mountpoint
 *
 * It exits 0 once the file system is mounted (or, with -f, when it is
 * unmounted), so that a script can use the mount at once; if the mount
 * fails, the message is on the standard error of the command and the
 * status is 1. Unmounting: fusermount3 -u mountpoint, or SIGTERM,
 * SIGINT or SIGHUP to the daemon: either way the threads finish the
 * requests they are in, the nodes and open files are released, and the
 * file system is unmounted clean (labels marked clean). SIGUSR1 reports
 * a disk failure to the file system (vibefs_vfs_fail, R30): it becomes
 * read-only, as it does when a disk disappears; the signal is for tests
 * and for the scripts that watch the disks.
 *
 * Exit status: 0 success, 1 mount or unmount error, 2 usage.
 */

#include <sys/stat.h>
#include <sys/types.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include "vibefs_ctlsock.h"
#include "vibefs_fuse.h"
#include "vibefs_user.h"

#define PROG		"mount_vibefs"
#define MAX_DEVS	64
#define MAX_THREADS	64
#define DEF_TIMEOUT	1.0
#define MAX_TIMEOUT	(86400.0 * 365)

struct opts {
	int		o_mflags;	/* VIBEFS_MNT_* */
	int		o_vflags;	/* VIBEFS_VFS_* */
	uint64_t	o_cache;	/* bytes, 0: default */
	uint64_t	o_cmin, o_cmax;	/* bytes */
	uint8_t		o_cmin_pct, o_cmax_pct;
	uint32_t	o_subvol;
	char		*o_subvol_name;	/* subvol=NAME instead of a number */
	uint32_t	o_sector;
	unsigned	o_threads;
	double		o_attr_to, o_entry_to;
	int		o_export;
	int		o_foreground, o_debug;
	int		o_ro;
	int		o_discard;
	/* The control socket of vibefsctl (os/user/vibefs_ctlsock.h). */
	char		*o_ctl;		/* path given with ctl=, else derived */
	int		o_noctl;
	/* What goes to the kernel mount and to libfuse. */
	int		o_allow_other, o_allow_root;
	const char	*o_kopts[8];
	unsigned	o_nkopts;
};

/*
 * The state the threads share. s_vfs is written by the main thread before
 * the thread of signals exists and after it is gone, so that the signal
 * thread reads it without a lock; the log hook (vibefs_user_log_hook) is
 * set before the threads that call it are made, for the same reason.
 */
static struct {
	struct fuse_session *s_se;
	struct vibefs_vfs *s_vfs;
	int		s_wake[2];	/* readable once the loop must end */
	volatile sig_atomic_t s_exit;
} G = { NULL, NULL, { -1, -1 }, 0 };

static int status_fd = -1;

static void
usage(void)
{
	fprintf(stderr,
	    "usage: " PROG " [-dfhr] [-o option[,option...]] device ... "
	    "mountpoint\n"
	    "options:\n"
	    "  ro, rw              read-only or read-write (default)\n"
	    "  discard             TRIM the blocks that are freed\n"
	    "  degraded            mount with disks missing (read-only)\n"
	    "  force               mount although the labels are dirty\n"
	    "  noatime, relatime, strictatime   access time policy "
	    "(relatime)\n"
	    "  bsdgroups           new files take the group of the "
	    "directory\n"
	    "  allow_other         let other users use the mount\n"
	    "  allow_root          let root use the mount\n"
	    "  foreground, debug   as -f and -d\n"
	    "  cache=MiB           metadata cache of fixed size\n"
	    "  cachemin=N[%%]       its floor under memory pressure (64 MiB)\n"
	    "  cachemax=N[%%]       its ceiling (10%% of the RAM); N in MiB\n"
	    "  subvol=N|NAME       subvolume to mount (number or name)\n"
	    "  sector=N            logical sector of image files\n"
	    "  attr_timeout=S, entry_timeout=S   kernel cache of attributes\n"
	    "                      and names, in seconds (1)\n"
	    "  threads=N           request threads\n"
	    "  export              accept file handles of nodes the kernel\n"
	    "                      forgot (NFS export hook)\n"
	    "  ctl=PATH, noctl     socket of vibefsctl (grow while mounted); "
	    "default\n"
	    "                      derived from the mount point; noctl: none\n"
	    "  nosuid, nodev, noexec, suid, dev, exec  passed to the kernel\n"
	    "-d prints the requests and the debug messages (and stays in "
	    "the\nforeground); -f does not detach; -r is -o ro.\n");
	exit(2);
}

/* A write whose failure needs no handling (a closed pipe, a full one). */
static void
wr_ignore(int fd, const void *buf, size_t n)
{
	ssize_t r = write(fd, buf, n);

	(void)r;
}

/*
 * Reporting. Before the mount is complete the message goes to whoever
 * ran the command (through the pipe of the parent when detached).
 */
static void
report_status(int ok, const char *msg)
{
	char buf[600];
	int n;

	if (status_fd < 0)
		return;
	n = snprintf(buf, sizeof(buf), "%c%s", ok ? '0' : '1', msg);
	if (n > 0)
		wr_ignore(status_fd, buf, (size_t)n);
	(void)close(status_fd);
	status_fd = -1;
}

static void die(const char *fmt, ...) __attribute__((__noreturn__,
    __format__(__printf__, 1, 2)));

static void
die(const char *fmt, ...)
{
	char msg[512];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	if (status_fd >= 0)
		report_status(0, msg);
	else
		fprintf(stderr, PROG ": %s\n", msg);
	_exit(1);
}

/*
 * The failure of a step after the file system was mounted: the layers are
 * closed (the labels are marked clean, as nothing was written) before the
 * process ends, as in every other path of the start.
 */
static void die_mounted(struct vibefs_fuse *, const char *)
    __attribute__((__noreturn__));

static void
die_mounted(struct vibefs_fuse *vx, const char *msg)
{
	(void)vibefs_fuse_shutdown(vx);
	(void)vibefs_vfs_unmount(G.s_vfs, 1);
	die("%s", msg);
}

static void
syslog_hook(int level, const char *msg)
{
	static const int pri[] = { LOG_ERR, LOG_WARNING, LOG_INFO, LOG_DEBUG };

	syslog(pri[level < 0 || level > 3 ? 3 : level], "%s", msg);
}

/*
 * Options.
 */

static int
parse_u64(const char *s, uint64_t max, uint64_t *out)
{
	char *end;
	unsigned long long v;

	if (*s == '\0' || *s == '-' || *s == '+')
		return -1;
	errno = 0;
	v = strtoull(s, &end, 10);
	if (errno != 0 || *end != '\0' || v > max)
		return -1;
	*out = v;
	return 0;
}

static int
parse_secs(const char *s, double *out)
{
	char *end;
	double v;

	if (*s == '\0')
		return -1;
	errno = 0;
	v = strtod(s, &end);
	if (errno != 0 || *end != '\0' || !(v >= 0.0) || v > MAX_TIMEOUT)
		return -1;
	*out = v;
	return 0;
}

/* The options that only the kernel's mount knows. */
static const char *const kernel_opts[] = { "nosuid", "nodev", "noexec",
    "suid", "dev", "exec", NULL };

/* Remembers one of kernel_opts (a literal, which outlives the parse). */
static int
kopt(struct opts *o, const char *name)
{
	unsigned i, j;

	for (j = 0; kernel_opts[j] != NULL; j++) {
		if (strcmp(kernel_opts[j], name) != 0)
			continue;
		for (i = 0; i < o->o_nkopts; i++)
			if (o->o_kopts[i] == kernel_opts[j])
				return 1;
		if (o->o_nkopts == sizeof(o->o_kopts) / sizeof(o->o_kopts[0]))
			die("too many mount options");
		o->o_kopts[o->o_nkopts++] = kernel_opts[j];
		return 1;
	}
	return 0;
}

/* A cache bound: MiB (up to 1 TiB), or a percentage of the RAM. */
static void
cache_bound(const char *name, const char *val, uint64_t *bytes, uint8_t *pct)
{
	size_t len = strlen(val);
	char num[24];
	uint64_t v;

	*bytes = 0;
	*pct = 0;
	if (len > 1 && len <= sizeof(num) && val[len - 1] == '%') {
		memcpy(num, val, len - 1);
		num[len - 1] = '\0';
		if (parse_u64(num, 100, &v) != 0 || v == 0)
			die("bad value for %s: %s", name, val);
		*pct = (uint8_t)v;
		return;
	}
	if (parse_u64(val, 1ull << 20, &v) != 0 || v == 0)
		die("bad value for %s: %s", name, val);
	*bytes = v << 20;
}

static void
parse_option(struct opts *o, char *s)
{
	uint64_t v;
	char *eq = strchr(s, '=');
	const char *val = NULL;

	if (eq != NULL) {
		*eq = '\0';
		val = eq + 1;
	}
	if (val == NULL) {
		if (strcmp(s, "ro") == 0)
			o->o_ro = 1;
		else if (strcmp(s, "rw") == 0)
			o->o_ro = 0;
		else if (strcmp(s, "discard") == 0)
			o->o_discard = 1;
		else if (strcmp(s, "nodiscard") == 0)
			o->o_discard = 0;
		else if (strcmp(s, "degraded") == 0)
			o->o_mflags |= VIBEFS_MNT_DEGRADED;
		else if (strcmp(s, "force") == 0)
			o->o_mflags |= VIBEFS_MNT_FORCE;
		else if (strcmp(s, "noatime") == 0) {
			o->o_vflags &= ~VIBEFS_VFS_STRICTATIME;
			o->o_vflags |= VIBEFS_VFS_NOATIME;
		} else if (strcmp(s, "relatime") == 0)
			o->o_vflags &= ~(VIBEFS_VFS_NOATIME |
			    VIBEFS_VFS_STRICTATIME);
		else if (strcmp(s, "strictatime") == 0) {
			o->o_vflags &= ~VIBEFS_VFS_NOATIME;
			o->o_vflags |= VIBEFS_VFS_STRICTATIME;
		} else if (strcmp(s, "bsdgroups") == 0)
			o->o_vflags |= VIBEFS_VFS_BSDGROUPS;
		else if (strcmp(s, "allow_other") == 0)
			o->o_allow_other = 1;
		else if (strcmp(s, "allow_root") == 0)
			o->o_allow_root = 1;
		else if (strcmp(s, "foreground") == 0)
			o->o_foreground = 1;
		else if (strcmp(s, "debug") == 0)
			o->o_debug = o->o_foreground = 1;
		else if (strcmp(s, "export") == 0)
			o->o_export = 1;
		else if (strcmp(s, "noctl") == 0)
			o->o_noctl = 1;
		else if (kopt(o, s))
			;
		else if (strcmp(s, "defaults") == 0 || strcmp(s, "auto") == 0 ||
		    strcmp(s, "nofail") == 0 || strcmp(s, "user") == 0 ||
		    strcmp(s, "_netdev") == 0)
			;	/* what mount(8) and fstab add */
		else
			die("unknown option: %s", s);
		return;
	}
	if (strcmp(s, "ctl") == 0) {
		free(o->o_ctl);
		o->o_ctl = strdup(val);
		if (o->o_ctl == NULL || val[0] != '/')
			die("ctl= wants an absolute path");
	} else if (strcmp(s, "cache") == 0) {
		/* MiB; up to 1 TiB. */
		if (parse_u64(val, 1ull << 20, &v) != 0 || v == 0)
			die("bad value for cache: %s", val);
		o->o_cache = v << 20;
	} else if (strcmp(s, "cachemin") == 0) {
		cache_bound(s, val, &o->o_cmin, &o->o_cmin_pct);
	} else if (strcmp(s, "cachemax") == 0) {
		cache_bound(s, val, &o->o_cmax, &o->o_cmax_pct);
	} else if (strcmp(s, "subvol") == 0) {
		free(o->o_subvol_name);
		o->o_subvol_name = NULL;
		if (parse_u64(val, UINT32_MAX, &v) == 0)
			o->o_subvol = (uint32_t)v;
		else if (val[0] != '\0' && strlen(val) <= 64 &&
		    strspn(val, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
		    "0123456789._-") == strlen(val))
			o->o_subvol_name = strdup(val);
		else
			die("bad value for subvol: %s", val);
	} else if (strcmp(s, "sector") == 0) {
		if (parse_u64(val, 65536, &v) != 0 || v == 0)
			die("bad value for sector: %s", val);
		o->o_sector = (uint32_t)v;
	} else if (strcmp(s, "threads") == 0) {
		if (parse_u64(val, MAX_THREADS, &v) != 0 || v == 0)
			die("bad value for threads: %s", val);
		o->o_threads = (unsigned)v;
	} else if (strcmp(s, "attr_timeout") == 0) {
		if (parse_secs(val, &o->o_attr_to) != 0)
			die("bad value for attr_timeout: %s", val);
	} else if (strcmp(s, "entry_timeout") == 0) {
		if (parse_secs(val, &o->o_entry_to) != 0)
			die("bad value for entry_timeout: %s", val);
	} else
		die("unknown option: %s=%s", s, val);
}

static void
parse_options(struct opts *o, const char *list)
{
	char *copy, *tok, *save = NULL;

	copy = strdup(list);
	if (copy == NULL)
		die("out of memory");
	for (tok = strtok_r(copy, ",", &save); tok != NULL;
	    tok = strtok_r(NULL, ",", &save))
		parse_option(o, tok);
	free(copy);
}

/*
 * The process: detaching, signals, the threads.
 */

/* Detaches: the parent waits for the status the child reports. */
static void
detach(void)
{
	int p[2];
	pid_t pid;
	char buf[600];
	size_t n = 0;
	ssize_t r;

	if (pipe(p) != 0)
		die("pipe: %s", strerror(errno));
	pid = fork();
	if (pid < 0)
		die("fork: %s", strerror(errno));
	if (pid > 0) {
		(void)close(p[1]);
		while (n < sizeof(buf) - 1) {
			r = read(p[0], buf + n, sizeof(buf) - 1 - n);
			if (r < 0 && errno == EINTR)
				continue;
			if (r <= 0)
				break;
			n += (size_t)r;
		}
		if (n >= 1 && buf[0] == '0')
			_exit(0);
		buf[n] = '\0';
		if (n >= 1)
			fprintf(stderr, PROG ": %s\n", buf + 1);
		else
			fprintf(stderr, PROG ": the daemon died\n");
		_exit(1);
	}
	(void)close(p[0]);
	status_fd = p[1];
	if (setsid() < 0)
		die("setsid: %s", strerror(errno));
}

static void
request_exit(void)
{
	G.s_exit = 1;
	/* A worker waiting for a thaw would hold up the end. */
	if (G.s_vfs != NULL)
		vibefs_mount_end_freezes(vibefs_vfs_mount_of(G.s_vfs));
	if (G.s_wake[1] >= 0)
		wr_ignore(G.s_wake[1], "x", 1);
}

static sigset_t sigs;

static void *
signal_thread(void *arg)
{
	int sig;

	(void)arg;
	for (;;) {
		if (sigwait(&sigs, &sig) != 0)
			continue;
		if (sig == SIGUSR2)
			return NULL;
		if (sig == SIGUSR1) {
			if (G.s_vfs != NULL)
				vibefs_vfs_fail(G.s_vfs, EIO);
			continue;
		}
		request_exit();
	}
}

/*
 * One thread of requests: waits for the device or for the end, reads a
 * request, answers it. The device is not blocking, so that a thread that
 * lost the race for a request goes back to waiting and none is stuck
 * in a read when the end comes.
 */
/*
 * Workers that wait for a thaw are made up for, so that reading goes on
 * however much writing waits: one more thread for each that waits, and it
 * ends when no longer needed.
 */
#define MAX_EXTRA	256

static pthread_mutex_t extra_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t extra_cv = PTHREAD_COND_INITIALIZER;
static unsigned extra_blocked, extra_threads;

static void *worker(void *arg);

static void
wait_hook(void *arg, int delta)
{
	pthread_t t;

	(void)arg;
	pthread_mutex_lock(&extra_lock);
	extra_blocked += (unsigned)delta;
	if (delta > 0 && extra_threads < extra_blocked &&
	    extra_threads < MAX_EXTRA && !G.s_exit &&
	    pthread_create(&t, NULL, worker, &extra_threads) == 0) {
		(void)pthread_detach(t);
		extra_threads++;
	}
	pthread_mutex_unlock(&extra_lock);
}

/* An extra worker that is one too many counts itself out. */
static int
extra_done(void)
{
	int done;

	pthread_mutex_lock(&extra_lock);
	done = G.s_exit || extra_threads > extra_blocked;
	if (done) {
		extra_threads--;
		pthread_cond_broadcast(&extra_cv);
	}
	pthread_mutex_unlock(&extra_lock);
	return done;
}

static void *
worker(void *arg)
{
	struct fuse_buf fbuf;
	struct pollfd pfd[2];
	int r;

	memset(&fbuf, 0, sizeof(fbuf));
	pfd[0].fd = fuse_session_fd(G.s_se);
	pfd[0].events = POLLIN;
	pfd[1].fd = G.s_wake[0];
	pfd[1].events = POLLIN;
	while (!G.s_exit) {
		pfd[0].revents = pfd[1].revents = 0;
		if (poll(pfd, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			request_exit();
			break;
		}
		if (pfd[1].revents != 0)
			break;
		if (pfd[0].revents == 0)
			continue;
		r = fuse_session_receive_buf(G.s_se, &fbuf);
		if (r == -EINTR || r == -EAGAIN)
			continue;
		if (r <= 0) {
			/* ENODEV: the kernel unmounted us. */
			request_exit();
			break;
		}
		fuse_session_process_buf(G.s_se, &fbuf);
		if (fuse_session_exited(G.s_se)) {
			request_exit();
			break;
		}
		if (arg != NULL && extra_done()) {
			free(fbuf.mem);
			return NULL;
		}
	}
	if (arg != NULL) {
		pthread_mutex_lock(&extra_lock);
		extra_threads--;
		pthread_cond_broadcast(&extra_cv);
		pthread_mutex_unlock(&extra_lock);
	}
	free(fbuf.mem);
	return NULL;
}

int
main(int argc, char **argv)
{
	struct opts o;
	struct vibefs_dev *devs[MAX_DEVS];
	struct vibefs_mount_args ma;
	struct vibefs_vfs_args va;
	struct vibefs_fuse vx;
	struct vibefs_ctlsrv *ctl = NULL;
	struct fuse_args fargs = FUSE_ARGS_INIT(0, NULL);
	struct fuse_session *se;
	pthread_t workers[MAX_THREADS], sigt;
	char msg[256], fsname[PATH_MAX + 1], mntpath[4096 + 1];
	char *mopts = NULL;
	const char *mountpoint, *fail_msg = NULL;
	unsigned ndevs, i, nthreads, started = 0;
	int ch, error, rc = 0, dev_flags, nodots;
	long ncpu;

	memset(&o, 0, sizeof(o));
	o.o_attr_to = DEF_TIMEOUT;
	o.o_entry_to = DEF_TIMEOUT;
	while ((ch = getopt(argc, argv, "dfho:r")) != -1) {
		switch (ch) {
		case 'd':
			o.o_debug = o.o_foreground = 1;
			break;
		case 'f':
			o.o_foreground = 1;
			break;
		case 'o':
			parse_options(&o, optarg);
			break;
		case 'r':
			o.o_ro = 1;
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;
	if (argc < 2 || argc - 1 > MAX_DEVS)
		usage();
	ndevs = (unsigned)argc - 1;
	mountpoint = argv[ndevs];
	if (o.o_ro || (o.o_mflags & VIBEFS_MNT_DEGRADED)) {
		o.o_ro = 1;
		o.o_mflags |= VIBEFS_MNT_RDONLY;
	}
	if (o.o_debug)
		vibefs_user_log_level = VIBEFS_LOG_DEBUG;
	if (realpath(mountpoint, mntpath) == NULL)
		die("%s: %s", mountpoint, strerror(errno));
	ncpu = sysconf(_SC_NPROCESSORS_ONLN);
	nthreads = o.o_threads != 0 ? o.o_threads :
	    ncpu < 2 ? 2 : ncpu > 8 ? 8 : (unsigned)ncpu;

	/*
	 * Signals are blocked before any thread exists, so that every
	 * thread has them blocked and the signal thread alone takes them.
	 */
	sigemptyset(&sigs);
	sigaddset(&sigs, SIGINT);
	sigaddset(&sigs, SIGTERM);
	sigaddset(&sigs, SIGHUP);
	sigaddset(&sigs, SIGUSR1);
	sigaddset(&sigs, SIGUSR2);
	if (pthread_sigmask(SIG_BLOCK, &sigs, NULL) != 0)
		die("pthread_sigmask failed");
	(void)signal(SIGPIPE, SIG_IGN);
	/* A file size limit is an error of the write to the disk, not a kill. */
	(void)signal(SIGXFSZ, SIG_IGN);

	/* Devices first, so that a bad name is an error of the command. */
	dev_flags = o.o_ro ? VIBEFS_USER_RDONLY : 0;
	for (i = 0; i < ndevs; i++) {
		error = vibefs_user_dev_open(argv[i], dev_flags, o.o_sector,
		    &devs[i]);
		if (error != 0)
			die("%s: %s", argv[i], strerror(error));
	}
	if (!o.o_foreground)
		detach();
	if (pipe2(G.s_wake, O_CLOEXEC | O_NONBLOCK) != 0)
		die("pipe: %s", strerror(errno));

	vibefs_mount_defaults(&ma);
	ma.ma_flags = o.o_mflags;
	ma.ma_cache_bytes = o.o_cache;
	ma.ma_cache_min = o.o_cmin;
	ma.ma_cache_max = o.o_cmax;
	ma.ma_cache_min_pct = o.o_cmin_pct;
	ma.ma_cache_max_pct = o.o_cmax_pct;
	ma.ma_discard = o.o_discard;
	memset(&va, 0, sizeof(va));
	va.va_flags = o.o_vflags;
	va.va_subvol = o.o_subvol;
	va.va_subvol_name = o.o_subvol_name;
	error = vibefs_vfs_mount(devs, ndevs, &ma, &va, &G.s_vfs, msg,
	    sizeof(msg));
	if (error != 0)
		die("cannot mount: %s (errno %d)", msg, error);
	error = vibefs_fuse_init(&vx, G.s_vfs, o.o_export, o.o_attr_to,
	    o.o_entry_to);
	if (error != 0) {
		(void)vibefs_vfs_unmount(G.s_vfs, 1);
		die("cannot start the driver: %s", strerror(error));
	}

	/* The arguments of libfuse: the name and the kernel's options. */
	nodots = strchr(argv[0], ',') == NULL && strchr(argv[0], '\\') == NULL;
	snprintf(fsname, sizeof(fsname), "%s", nodots ? argv[0] : "vibefs");
	mopts = malloc(strlen(fsname) + 256);
	if (mopts == NULL)
		die_mounted(&vx, "out of memory");
	snprintf(mopts, strlen(fsname) + 256, "fsname=%s,subtype=vibefs%s%s%s",
	    fsname, o.o_ro ? ",ro" : "", o.o_allow_other ? ",allow_other" : "",
	    o.o_allow_root ? ",allow_root" : "");
	for (i = 0; i < o.o_nkopts; i++) {
		char *n = realloc(mopts, strlen(mopts) +
		    strlen(o.o_kopts[i]) + 2);

		if (n == NULL) {
			free(mopts);
			die_mounted(&vx, "out of memory");
		}
		mopts = n;
		strcat(mopts, ",");
		strcat(mopts, o.o_kopts[i]);
	}
	if (fuse_opt_add_arg(&fargs, PROG) != 0 ||
	    fuse_opt_add_arg(&fargs, "-o") != 0 ||
	    fuse_opt_add_arg(&fargs, mopts) != 0 ||
	    (o.o_debug && fuse_opt_add_arg(&fargs, "-d") != 0)) {
		fuse_opt_free_args(&fargs);
		free(mopts);
		die_mounted(&vx, "out of memory");
	}
	se = fuse_session_new(&fargs, vibefs_fuse_ops(),
	    sizeof(struct fuse_lowlevel_ops), &vx);
	fuse_opt_free_args(&fargs);
	free(mopts);
	if (se == NULL) {
		(void)vibefs_fuse_shutdown(&vx);
		(void)vibefs_vfs_unmount(G.s_vfs, 1);
		die("cannot make the FUSE session");
	}
	G.s_se = se;
	if (fuse_session_mount(se, mntpath) != 0) {
		fuse_session_destroy(se);
		(void)vibefs_fuse_shutdown(&vx);
		(void)vibefs_vfs_unmount(G.s_vfs, 1);
		die("cannot mount on %s (is /dev/fuse usable, and the mount "
		    "point yours?)", mntpath);
	}
	/*
	 * The log hook of a daemon is set, and the thread of signals made,
	 * before the workers: every thread that reads them is made after
	 * the writes (SIGUSR1 sent earlier waits, blocked, until then).
	 */
	if (!o.o_foreground) {
		openlog(PROG, LOG_PID, LOG_DAEMON);
		vibefs_user_log_hook = syslog_hook;
	}
	error = pthread_create(&sigt, NULL, signal_thread, NULL);
	if (error != 0) {
		fuse_session_unmount(se);
		fuse_session_destroy(se);
		die_mounted(&vx, "cannot start the thread of signals");
	}
	/*
	 * The control socket: a daemon that cannot make it still serves the
	 * mount, unless the socket was asked for by name.
	 */
	if (!o.o_noctl) {
		error = vibefs_ctlsrv_start(&ctl, vibefs_vfs_mount_of(G.s_vfs),
		    mntpath, o.o_ctl, o.o_sector, msg, sizeof(msg));
		if (error == 0)
			vibefs_ctlsrv_set_vfs(ctl, G.s_vfs);
		if (error != 0 && o.o_ctl != NULL) {
			(void)pthread_kill(sigt, SIGUSR2);
			(void)pthread_join(sigt, NULL);
			fuse_session_unmount(se);
			fuse_session_destroy(se);
			die_mounted(&vx, msg);
		}
		if (error != 0)
			vibefs_os_log(VIBEFS_LOG_WARN, "no control socket "
			    "(vibefsctl cannot grow this mount): %s", msg);
	}
	if (fcntl(fuse_session_fd(se), F_SETFL, O_NONBLOCK) != 0) {
		fail_msg = "cannot make the FUSE device non-blocking";
		nthreads = 0;
	}
	vibefs_mount_set_wait_hook(vibefs_vfs_mount_of(G.s_vfs), wait_hook,
	    NULL);
	for (i = 0; i < nthreads; i++) {
		if (pthread_create(&workers[i], NULL, worker, NULL) != 0)
			break;
		started++;
	}
	if (started == 0) {
		if (fail_msg == NULL)
			fail_msg = "cannot start the threads";
		request_exit();
		rc = 1;
	}

	/* Mounted. A daemon leaves the terminal and logs to syslog. */
	if (!o.o_foreground) {
		int nul = open("/dev/null", O_RDWR);

		report_status(started > 0, fail_msg != NULL ? fail_msg : "");
		if (nul >= 0) {
			(void)dup2(nul, 0);
			(void)dup2(nul, 1);
			(void)dup2(nul, 2);
			if (nul > 2)
				(void)close(nul);
		}
		if (chdir("/") != 0)
			vibefs_os_log(VIBEFS_LOG_WARN, "chdir /: %s",
			    strerror(errno));
	}
	if (fail_msg != NULL)
		vibefs_os_log(VIBEFS_LOG_ERR, "%s", fail_msg);
	else
		vibefs_os_log(VIBEFS_LOG_INFO, "mounted on %s with %u "
		    "threads", mntpath, started);

	for (i = 0; i < started; i++)
		(void)pthread_join(workers[i], NULL);
	pthread_mutex_lock(&extra_lock);
	while (extra_threads != 0)
		pthread_cond_wait(&extra_cv, &extra_lock);
	pthread_mutex_unlock(&extra_lock);
	/* The workers are done: stop the thread of signals. */
	(void)pthread_kill(sigt, SIGUSR2);
	(void)pthread_join(sigt, NULL);

	/* A grow in progress finishes; no new one starts. */
	vibefs_ctlsrv_stop(ctl);

	/* Out of the kernel first, then the file system is closed clean. */
	fuse_session_unmount(se);
	error = vibefs_fuse_shutdown(&vx);
	if (error != 0) {
		vibefs_os_log(VIBEFS_LOG_ERR, "closing the open files "
		    "failed (errno %d)", error);
		rc = 1;
	}
	error = vibefs_vfs_unmount(G.s_vfs, 0);
	if (error == EBUSY) {
		vibefs_os_log(VIBEFS_LOG_ERR, "unmounting: still in use, "
		    "forcing");
		error = vibefs_vfs_unmount(G.s_vfs, 1);
	}
	if (error != 0) {
		vibefs_os_log(VIBEFS_LOG_ERR, "unmounting failed (errno %d): "
		    "the labels stay dirty, run vibefsdebug check", error);
		rc = 1;
	}
	G.s_vfs = NULL;
	vibefs_ctlsrv_destroy(ctl);	/* closes the disks it added: after the unmount */
	fuse_session_destroy(se);
	for (i = 0; i < ndevs; i++)
		vibefs_dev_close(devs[i]);
	return rc;
}
