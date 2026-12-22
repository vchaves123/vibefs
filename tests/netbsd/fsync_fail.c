/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Vicente Melo
 * All rights reserved.
 *
 * fsync(2) after the disk is gone for good must fail, the first time and every time
 * after (the file system is read-only by then, which is not "nothing to
 * write").
 *
 * usage: fsync_fail DIR VND	(VND as vnconfig names it, e.g. vnd3)
 */

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int bad;

static void
must_fail(const char *what, int fd)
{
	if (fsync(fd) == 0) {
		printf("%s: fsync returned 0\n", what);
		bad = 1;
	} else
		printf("%s: %s\n", what, strerror(errno));
}

int
main(int argc, char **argv)
{
	char path[1024], cmd[128], buf[4096];
	int fd, dfd;

	if (argc != 3)
		errx(2, "usage: fsync_fail DIR VND");
	memset(buf, 'x', sizeof(buf));
	snprintf(path, sizeof(path), "%s/fsync_fail", argv[1]);
	if ((fd = open(path, O_CREAT | O_WRONLY, 0644)) == -1)
		err(2, "open");
	if ((dfd = open(argv[1], O_RDONLY)) == -1)
		err(2, "open dir");
	if (write(fd, buf, sizeof(buf)) != (ssize_t)sizeof(buf))
		err(2, "write");
	if (fsync(fd) != 0)
		err(2, "fsync with the disk there");
	/* A change that only the next commit puts on the disk. */
	if (write(fd, buf, sizeof(buf)) != (ssize_t)sizeof(buf))
		err(2, "second write");
	snprintf(cmd, sizeof(cmd), "/usr/sbin/vnconfig -u -F %s", argv[2]);
	if (system(cmd) != 0)
		errx(2, "cannot take the disk away");
	must_fail("first fsync", fd);
	must_fail("second fsync", fd);
	must_fail("fsync of the directory", dfd);
	return bad;
}
