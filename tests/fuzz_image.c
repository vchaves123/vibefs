/*
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Vicente Melo
 *
 * Fuzzer of disk images (R32): changes metadata of a good file system,
 * makes the checksums good again, as who makes a hostile image would, and
 * runs the checker, the mounts, ordinary use and vibefsck on it. Each
 * image runs in its own process; a crash, a sanitizer report, a leak or a
 * hang is a failure. Not part of "make test": build with make build/fuzz_image
 * (or build-san/) and run
 *
 *	fuzz_image [first [count]]
 *
 * FUZZ_KEEP keeps the logs of the good runs too ("REACH" lines say how
 * far each one got). An image is fully defined by its number, so a failure runs again with
 * "fuzz_image number 1". TMPDIR should be in memory.
 */

#include <sys/types.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "vibefs_check.h"
#include "vibefs_ctl.h"
#include "vibefs_dir.h"
#include "vibefs_fsck.h"
#include "vibefs_fsread.h"
#include "vibefs_label.h"
#include "vibefs_meta.h"
#include "vibefs_mount.h"
#include "vibefs_vfs.h"
#include "vibefs_test.h"
#include "vibefs_testimg.h"

#define MIB		(1ull << 20)
#define IMG_SIZE	(64 * MIB)
#define NBLK		(IMG_SIZE / VIBEFS_META_SIZE)
#define NBASE		3	/* journal; none; stopped with a pending log */
#define HANG_SECONDS	60

static const struct vibefs_cred ROOT = { 0, 0, NULL, 0, 1 };
static char msg[512];

/* A base image: the blocks that are not zero. */
struct base {
	uint32_t	nblk;
	uint32_t	*at;
	uint8_t		*data;	/* nblk blocks */
	uint8_t		*kind;	/* 1: sealed header block, 2: inodes, 0 */
	uint32_t	seed;
};

static struct base bases[NBASE];
static uint64_t rng;

static uint32_t
rnd(uint32_t n)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return (uint32_t)((rng >> 11) % n);
}

static struct vibefs_dev *
dev_open(const char *path)
{
	struct vibefs_dev *d = NULL;

	if (vibefs_user_dev_open(path, 0, 512, &d) != 0) {
		fprintf(stderr, "cannot open %s\n", path);
		exit(2);
	}
	return d;
}

static struct vibefs_vfs *
vmount(struct vibefs_dev *d, int rdonly)
{
	static const uint8_t host[16] = { 9, 8, 7, 6 };
	struct vibefs_mount_args a;
	struct vibefs_vfs_args va;
	struct vibefs_vfs *v = NULL;

	vibefs_mount_defaults(&a);
	a.ma_flags = rdonly ? VIBEFS_MNT_RDONLY : VIBEFS_MNT_FORCE;
	a.ma_writeback_ns = 3600000ull * 1000000ull;
	a.ma_host_id = host;
	a.ma_host_name = "fuzz";
	memset(&va, 0, sizeof(va));
	if (vibefs_vfs_mount(&d, 1, &a, &va, &v, msg, sizeof(msg)) != 0)
		return NULL;
	return v;
}

static void
put(struct vibefs_vfs *v, struct vibefs_ic *n)
{
	if (n != NULL)
		(void)vibefs_vfs_put(v, n);
}

/* --- ordinary use ----------------------------------------------------- */

struct names {
	unsigned	n;
	struct {
		char		name[VIBEFS_NAME_MAX + 1];
		unsigned	len;
	} e[200];
};

static int
collect(void *arg, const struct vibefs_dirent_info *di)
{
	struct names *ns = arg;

	if (ns->n == 200)
		return 1;
	if (di->de_namelen > VIBEFS_NAME_MAX)
		abort();	/* a name longer than a name can be */
	if ((di->de_namelen == 1 && di->de_name[0] == '.') ||
	    (di->de_namelen == 2 && di->de_name[0] == '.' &&
	    di->de_name[1] == '.'))
		return 0;
	memcpy(ns->e[ns->n].name, di->de_name, di->de_namelen);
	ns->e[ns->n].len = di->de_namelen;
	ns->n++;
	return 0;
}

static void
read_file(struct vibefs_vfs *v, struct vibefs_ic *n, uint64_t size)
{
	static uint8_t buf[65536];
	struct vibefs_vfile *f = NULL;
	size_t done;
	int i;

	if (vibefs_vfs_open(v, &ROOT, n, VIBEFS_OPEN_READ, &f) != 0)
		return;
	for (i = 0; i < 4; i++)
		(void)vibefs_vfs_read(v, f, (int64_t)(i * sizeof(buf)), buf,
		    sizeof(buf), &done);
	if (size > sizeof(buf))
		(void)vibefs_vfs_read(v, f, (int64_t)(size - 100), buf, 200,
		    &done);
	(void)vibefs_vfs_close(v, f);
}

static unsigned visited;

static void
walk(struct vibefs_vfs *v, struct vibefs_ic *dir, unsigned depth, int change)
{
	struct names *ns;
	struct vibefs_vattr a;
	struct vibefs_ic *n;
	char link[4200];
	size_t len;
	unsigned i;
	int eof = 0;

	if (depth > 20 || visited > 600)
		return;
	ns = malloc(sizeof(*ns));
	if (ns == NULL)
		return;
	ns->n = 0;
	(void)vibefs_vfs_readdir(v, &ROOT, dir, 0, collect, ns, &eof);
	for (i = 0; i < ns->n; i++) {
		n = NULL;
		if (vibefs_vfs_lookup(v, &ROOT, dir, ns->e[i].name,
		    ns->e[i].len, &n) != 0 || n == NULL)
			continue;
		visited++;
		vibefs_vfs_getattr(v, n, &a);
		if (a.va_type == VIBEFS_DT_DIR) {
			walk(v, n, depth + 1, change);
			if (change && rnd(4) == 0)
				(void)vibefs_vfs_rmdir(v, &ROOT, dir,
				    ns->e[i].name, ns->e[i].len);
		} else if (a.va_type == VIBEFS_DT_LNK) {
			(void)vibefs_vfs_readlink(v, n, link, sizeof(link),
			    &len);
		} else if (a.va_type == VIBEFS_DT_REG) {
			read_file(v, n, a.va_size);
		}
		if (change && a.va_type != VIBEFS_DT_DIR) {
			switch (rnd(4)) {
			case 0:
				(void)vibefs_vfs_unlink(v, &ROOT, dir,
				    ns->e[i].name, ns->e[i].len);
				break;
			case 1:
				(void)vibefs_vfs_rename(v, &ROOT, dir,
				    ns->e[i].name, ns->e[i].len, dir,
				    "moved", 5);
				break;
			case 2: {
				struct vibefs_vsetattr sa;

				memset(&sa, 0, sizeof(sa));
				sa.sa_mask = VIBEFS_VA_SIZE;
				sa.sa_size = rnd(3) == 0 ? 0 : rnd(1u << 20);
				(void)vibefs_vfs_setattr(v, &ROOT, n, &sa);
				break;
			}
			default:
				break;
			}
		}
		put(v, n);
	}
	free(ns);
}

static void
make_things(struct vibefs_vfs *v, struct vibefs_ic *dir)
{
	static uint8_t buf[200000];
	struct vibefs_ic *n = NULL, *s = NULL;
	struct vibefs_vfile *f = NULL;
	char name[32];
	size_t done;
	unsigned i;

	memset(buf, 0x5a, sizeof(buf));
	for (i = 0; i < 12; i++) {
		snprintf(name, sizeof(name), "new%u", i);
		n = NULL;
		if (vibefs_vfs_create(v, &ROOT, dir, name, strlen(name), 0644,
		    &n) != 0)
			continue;
		if (vibefs_vfs_open(v, &ROOT, n, VIBEFS_OPEN_WRITE, &f) == 0) {
			(void)vibefs_vfs_write(v, &ROOT, f, 0, buf,
			    i % 3 == 0 ? sizeof(buf) : 100, 0, &done);
			(void)vibefs_vfs_close(v, f);
		}
		put(v, n);
	}
	if (vibefs_vfs_mkdir(v, &ROOT, dir, "newdir", 6, 0755, &s) == 0) {
		(void)vibefs_vfs_rename(v, &ROOT, dir, "new1", 4, s, "n1", 2);
		(void)vibefs_vfs_rename(v, &ROOT, dir, "newdir", 6, dir,
		    "newdir2", 7);
		put(v, s);
	}
}

static void
quiet(void *arg, const char *problem)
{
	(void)arg;
	(void)problem;
}

static void
use(const char *path)
{
	struct vibefs_dev *d = dev_open(path);
	struct vibefs_vfs *v;
	struct vibefs_ic *root;
	struct vibefs_fs *fs = NULL;
	struct vibefs_fsck_result res;
	struct vibefs_fsck_args fa;
	int pass, opened = 0;

	if (vibefs_fs_open(&d, 1, &fs, msg, sizeof(msg)) == 0) {
		unsigned np;

		(void)vibefs_check(fs, quiet, NULL, &np);
		opened = 1;
		vibefs_fs_close(fs);
	}
	for (pass = 0; pass < 2; pass++) {
		v = vmount(d, pass == 0);
		if (v == NULL)
			continue;
		root = NULL;
		if (vibefs_vfs_root(v, &root) == 0 && root != NULL) {
			visited = 0;
			walk(v, root, 0, pass);
			fprintf(stderr, "REACH %s open=%d names=%u\n",
			    pass == 0 ? "ro" : "rw", opened, visited);
			if (pass == 1) {
				make_things(v, root);
				(void)vibefs_vfs_sync(v);
				visited = 0;
				walk(v, root, 0, 1);
			}
			put(v, root);
		}
		(void)vibefs_vfs_unmount(v, 1);	/* frees it */
	}
	memset(&fa, 0, sizeof(fa));
	if (vibefs_fsck(&d, 1, &fa, &res, msg, sizeof(msg)) == 0)
		fprintf(stderr, "REACH fsck mounted=%d left=%u\n",
		    res.fr_mounted, res.fr_left);
	v = vmount(d, 0);
	if (v != NULL) {
		root = NULL;
		if (vibefs_vfs_root(v, &root) == 0 && root != NULL) {
			visited = 0;
			walk(v, root, 0, 1);
			make_things(v, root);
			put(v, root);
		}
		(void)vibefs_vfs_unmount(v, 1);	/* frees it */
	}
	vibefs_dev_close(d);
}

/* --- the base images -------------------------------------------------- */

static void
populate(struct vibefs_dev *d, int stop)
{
	static uint8_t buf[9000];
	struct vibefs_vfs *v = vmount(d, 0);
	struct vibefs_ic *root = NULL, *a = NULL, *b = NULL, *n = NULL;
	struct vibefs_ic *m = NULL;
	struct vibefs_vfile *f = NULL, *g = NULL;
	char name[64], target[300];
	size_t done;
	unsigned i;

	if (v == NULL || vibefs_vfs_root(v, &root) != 0) {
		fprintf(stderr, "base: %s\n", msg);
		exit(2);
	}
	memset(buf, 0xa5, sizeof(buf));
	(void)vibefs_vfs_mkdir(v, &ROOT, root, "a", 1, 0755, &a);
	(void)vibefs_vfs_mkdir(v, &ROOT, a, "b", 1, 0755, &b);
	for (i = 0; i < 150; i++) {
		snprintf(name, sizeof(name), "a-rather-long-name-%03u", i);
		n = NULL;
		if (vibefs_vfs_create(v, &ROOT, b, name, strlen(name), 0644,
		    &n) != 0)
			continue;
		if (i % 7 == 0 &&
		    vibefs_vfs_open(v, &ROOT, n, VIBEFS_OPEN_WRITE, &f) == 0) {
			(void)vibefs_vfs_write(v, &ROOT, f, 0, buf,
			    i % 14 == 0 ? sizeof(buf) : 50, 0, &done);
			(void)vibefs_vfs_close(v, f);
		}
		put(v, n);
	}
	/* Two files written in turns: many extents, so extent trees. */
	n = NULL;
	m = NULL;
	if (vibefs_vfs_create(v, &ROOT, a, "frag1", 5, 0644, &n) == 0 &&
	    vibefs_vfs_create(v, &ROOT, a, "frag2", 5, 0644, &m) == 0 &&
	    vibefs_vfs_open(v, &ROOT, n, VIBEFS_OPEN_WRITE, &f) == 0 &&
	    vibefs_vfs_open(v, &ROOT, m, VIBEFS_OPEN_WRITE, &g) == 0) {
		for (i = 0; i < 40; i++) {
			(void)vibefs_vfs_write(v, &ROOT, f,
			    (int64_t)i * 8192, buf, 4096, 0, &done);
			(void)vibefs_vfs_write(v, &ROOT, g,
			    (int64_t)i * 8192, buf, 4096, 0, &done);
			(void)vibefs_vfs_sync(v);
		}
		(void)vibefs_vfs_close(v, f);
		(void)vibefs_vfs_close(v, g);
	}
	put(v, n);
	memset(target, 't', sizeof(target));
	target[sizeof(target) - 1] = '\0';
	n = NULL;
	if (vibefs_vfs_symlink(v, &ROOT, a, "long", 4, target, 299, &n) == 0)
		put(v, n);
	n = NULL;
	if (vibefs_vfs_symlink(v, &ROOT, a, "short", 5, "b", 1, &n) == 0)
		put(v, n);
	if (m != NULL) {
		(void)vibefs_vfs_link(v, &ROOT, root, "hard", 4, m);
		put(v, m);
	}
	(void)vibefs_vfs_sync(v);
	if (stop) {
		/* An open file without a name, and work only in the log. */
		n = NULL;
		if (vibefs_vfs_create(v, &ROOT, root, "gone", 4, 0644,
		    &n) == 0 && vibefs_vfs_open(v, &ROOT, n,
		    VIBEFS_OPEN_WRITE, &f) == 0) {
			(void)vibefs_vfs_write(v, &ROOT, f, 0, buf,
			    sizeof(buf), 0, &done);
			(void)vibefs_vfs_unlink(v, &ROOT, root, "gone", 4);
		}
		(void)vibefs_vfs_sync(v);
		/* The process ends here: what a power cut leaves. */
		_exit(0);
	}
	put(v, b);
	put(v, a);
	put(v, root);
	if (vibefs_vfs_unmount(v, 0) != 0)
		exit(2);
}

static void
make_base(int which, const char *path)
{
	static uint8_t blk[VIBEFS_META_SIZE], tmp[VIBEFS_META_SIZE];
	struct base *bs = &bases[which];
	struct vibefs_dev *d;
	struct timg ti;
	uint32_t b;
	unsigned s;
	pid_t pid;
	int fd, st;

	ti_journal_blocks = which == 1 ? 0 : 512;
	timg_make(&ti, "fz", 1, IMG_SIZE, 0);
	bs->seed = ti.seed;
	pid = fork();
	if (pid == 0) {
		d = dev_open(ti.path[0]);
		populate(d, which == 2);
		vibefs_dev_close(d);
		_exit(0);
	}
	if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st) ||
	    WEXITSTATUS(st) != 0) {
		fprintf(stderr, "base %d failed\n", which);
		exit(2);
	}
	fd = open(ti.path[0], O_RDONLY);
	bs->at = malloc(NBLK * sizeof(*bs->at));
	bs->kind = malloc(NBLK);
	bs->data = malloc(IMG_SIZE);
	if (fd < 0 || bs->at == NULL || bs->kind == NULL || bs->data == NULL)
		exit(2);
	for (b = 0; b < NBLK; b++) {
		if (pread(fd, blk, sizeof(blk), (off_t)b * VIBEFS_META_SIZE) !=
		    (ssize_t)sizeof(blk))
			break;
		for (s = 0; s < sizeof(blk) && blk[s] == 0; s++)
			;
		if (s == sizeof(blk))
			continue;
		bs->at[bs->nblk] = b;
		memcpy(bs->data + (size_t)bs->nblk * VIBEFS_META_SIZE, blk,
		    sizeof(blk));
		/* What kind: the seal it already has says it. */
		memcpy(tmp, blk, sizeof(blk));
		vibefs_hdr_seal(tmp, bs->seed);
		bs->kind[bs->nblk] = memcmp(tmp, blk, sizeof(blk)) == 0;
		if (bs->kind[bs->nblk] == 0) {
			struct vibefs_inode ino;

			memcpy(&ino, blk, sizeof(ino));
			vibefs_inode_seal(&ino, bs->seed);
			if (memcmp(&ino, blk, sizeof(ino)) == 0)
				bs->kind[bs->nblk] = 2;
		}
		bs->nblk++;
	}
	close(fd);
	timg_close(&ti);
	(void)path;
}

static void
write_image(const struct base *bs, const char *path)
{
	uint32_t i;
	int fd;

	unlink(path);
	fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
	if (fd < 0 || ftruncate(fd, IMG_SIZE) != 0)
		exit(2);
	for (i = 0; i < bs->nblk; i++)
		if (pwrite(fd, bs->data + (size_t)i * VIBEFS_META_SIZE,
		    VIBEFS_META_SIZE, (off_t)bs->at[i] * VIBEFS_META_SIZE) !=
		    VIBEFS_META_SIZE)
			exit(2);
	close(fd);
}

/* --- the changes ------------------------------------------------------ */

/* One change of the bytes from lo to n of p. */
static void
scramble(const struct base *bs, uint8_t *p, unsigned lo, unsigned n)
{
	static const uint64_t interesting[] = { 0, 1, 2, 7, 11, 12, 13, 63,
	    64, 255, 4095, 4096, 65535, 65536, 0x7fffffffu, 0x80000000u,
	    0xfffffffeu, 0xffffffffu, 1ull << 32, 1ull << 48,
	    0x7fffffffffffffffull, ~0ull - 1, ~0ull };
	unsigned width = 1u << rnd(4);
	unsigned at = lo + rnd(n - lo - width);
	uint64_t v = 0;
	unsigned i;

	at &= ~(width - 1);
	if (at < lo)
		at += width;
	for (i = 0; i < width; i++)
		v |= (uint64_t)p[at + i] << (8 * i);
	switch (rnd(8)) {
	case 0:
		v = interesting[rnd(sizeof(interesting) /
		    sizeof(interesting[0]))];
		break;
	case 1:
		v += 1 + rnd(3);
		break;
	case 2:
		v -= 1 + rnd(3);
		break;
	case 3:
		v ^= 1ull << rnd(width * 8);
		break;
	case 4:
		v = rnd(NBLK);
		break;
	case 5: {
		/* A stretch of another metadata block. */
		unsigned len = 8 + rnd(120);
		const uint8_t *src = bs->data +
		    (size_t)rnd(bs->nblk) * VIBEFS_META_SIZE;

		if (at + len > n)
			len = n - at;
		memcpy(p + at, src + rnd(VIBEFS_META_SIZE - len), len);
		return;
	}
	case 6:
		/* A stretch of this block moved within it. */
		memmove(p + at, p + lo + rnd(n - lo - 16), 16 < n - at ?
		    16 : n - at);
		return;
	default:
		v = ((uint64_t)rnd(0x10000000) << 36) ^ rnd(0x10000000);
		break;
	}
	for (i = 0; i < width; i++)
		p[at + i] = (uint8_t)(v >> (8 * i));
}

/* A change to the superblock, written back as a good label. */
static void
change_label(const struct base *bs, const char *path)
{
	static struct vibefs_member mem[VIBEFS_MEMBERS_MAX];
	struct vibefs_dev *d = dev_open(path);
	struct vibefs_sb sb;
	uint32_t nm = 0, i;
	int chk;

	if (vibefs_label_read(d, MIB, VIBEFS_LABEL_PRIMARY, &sb, mem, &nm,
	    &chk) == 0 && chk == VIBEFS_CHK_OK) {
		unsigned k, count = 1 + rnd(3);

		for (k = 0; k < count; k++) {
			if (nm > 0 && rnd(5) == 0)
				scramble(bs, (uint8_t *)&mem[rnd(nm)], 0,
				    sizeof(mem[0]));
			else
				scramble(bs, (uint8_t *)&sb, 8, sizeof(sb));
		}
		(void)vibefs_label_write(d, MIB, VIBEFS_LABEL_PRIMARY, &sb,
		    mem, nm);
		/* The backup too, or the good one would be used. */
		for (i = 1; i < bs->nblk; i++) {
			const uint8_t *p = bs->data +
			    (size_t)i * VIBEFS_META_SIZE;

			if (bs->at[i] > (MIB / VIBEFS_META_SIZE) +
			    VIBEFS_LABEL_PRIMARY && p[0] == 'V' &&
			    p[1] == 'I' && p[2] == 'B' && p[3] == 'E')
				(void)vibefs_label_write(d, MIB, bs->at[i] -
				    MIB / VIBEFS_META_SIZE, &sb, mem, nm);
		}
	}
	vibefs_dev_close(d);
}

static void
change(const struct base *bs, const char *path)
{
	static uint8_t blk[VIBEFS_META_SIZE];
	unsigned count = 1 + rnd(rnd(4) == 0 ? 12 : 3), k;
	int fd;

	if (rnd(12) == 0) {
		change_label(bs, path);
		if (rnd(2) == 0)
			return;
	}
	fd = open(path, O_RDWR);
	if (fd < 0)
		exit(2);
	for (k = 0; k < count; k++) {
		uint32_t i;
		off_t off;
		int tries = 0;

		/* Sealed metadata, mostly; anything that is not zero too. */
		do {
			i = rnd(bs->nblk);
		} while (bs->kind[i] == 0 && rnd(8) != 0 && ++tries < 100);
		off = (off_t)bs->at[i] * VIBEFS_META_SIZE;
		if (pread(fd, blk, sizeof(blk), off) != (ssize_t)sizeof(blk))
			continue;
		if (bs->kind[i] == 2) {
			struct vibefs_inode *ino = (void *)blk;
			unsigned s = rnd(VIBEFS_META_SIZE / VIBEFS_INODE_SIZE);

			/* Slots in use first. */
			for (tries = 0; tries < 16 && ino[s].i_mode.b[0] == 0 &&
			    ino[s].i_mode.b[1] == 0; tries++)
				s = rnd(VIBEFS_META_SIZE / VIBEFS_INODE_SIZE);
			scramble(bs, (uint8_t *)&ino[s], 16, VIBEFS_INODE_SIZE);
			vibefs_inode_seal(&ino[s], bs->seed);
		} else {
			/* The header rarely: most changes there just fail. */
			scramble(bs, blk, rnd(16) == 0 ? 0 : 64,
			    rnd(2) == 0 ? 512 : VIBEFS_META_SIZE);
			if (bs->kind[i] == 1 || rnd(4) == 0)
				vibefs_hdr_seal(blk, bs->seed);
		}
		if (pwrite(fd, blk, sizeof(blk), off) != (ssize_t)sizeof(blk))
			exit(2);
	}
	close(fd);
}

/* With ASAN_OPTIONS=handle_abort=1 this says where it hangs. */
static void
hung(int sig)
{
	(void)sig;
	abort();
}

int
main(int argc, char **argv)
{
	unsigned long first = argc > 1 ? strtoul(argv[1], NULL, 0) : 1;
	unsigned long count = argc > 2 ? strtoul(argv[2], NULL, 0) : 1000;
	const char *dir = getenv("TMPDIR");
	char path[200], log[220];
	unsigned long i;
	unsigned failed = 0;
	int b, st;
	pid_t pid;

	if (dir == NULL || strlen(dir) > 100)
		dir = "/tmp";
	snprintf(path, sizeof(path), "%s/vibefs-fuzz-%ld.img", dir,
	    (long)getpid());
	for (b = 0; b < NBASE; b++)
		make_base(b, path);
	for (i = first; i < first + count && failed < 20; i++) {
		rng = 0x9e3779b97f4a7c15ull * (i + 1);
		(void)rnd(2);
		b = (int)(i % NBASE);
		write_image(&bases[b], path);
		snprintf(log, sizeof(log), "%s/fuzz-%lu.log", dir, i);
		fflush(NULL);
		pid = fork();
		if (pid == 0) {
			int fd = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0600);

			if (fd >= 0) {
				dup2(fd, 1);
				dup2(fd, 2);
				close(fd);
			}
			signal(SIGALRM, hung);
			alarm(HANG_SECONDS);
			change(&bases[b], path);
			use(path);
			exit(0);	/* the leak check runs here */
		}
		if (pid < 0 || waitpid(pid, &st, 0) != pid)
			exit(2);
		if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
			if (getenv("FUZZ_KEEP") == NULL)
				unlink(log);
		} else {
			failed++;
			printf("image %lu (base %d): %s %d, see %s\n", i, b,
			    WIFSIGNALED(st) ? "signal" : "exit",
			    WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st),
			    log);
		}
		if (i % 500 == 0)
			fflush(stdout);
	}
	unlink(path);
	printf("fuzz_image: %lu images from %lu, %u failed\n", i - first,
	    first, failed);
	return failed != 0;
}
