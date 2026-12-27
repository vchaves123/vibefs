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
 * Directories and names, on top of the inode layer (vibefs_inode.h).
 * Independent of the operating system: the VFS layers translate their
 * calls to these, after doing the permission checks (which are theirs).
 *
 * A directory keeps its entries inline in the inode (up to 312 bytes)
 * or in a B+ tree keyed by hash (A.13). "." and ".." are not stored:
 * "." is the directory and ".." its i_parent. Names are 1 to 255 bytes
 * (ENAMETOOLONG above), without '/' and NUL (EINVAL); names are given
 * with their length, not NUL-terminated.
 *
 * Every function takes the directory (or directories) as inodes with a
 * reference held by the caller, and returns the files it finds or
 * makes with a reference that the caller drops with vibefs_ic_put.
 * Common errors: ENOTDIR (not a directory), ENOENT (no such name, or the
 * directory itself was removed), EROFS, EXDEV (two subvolumes), EIO and
 * EBADMSG (damaged directory).
 *
 * Atomicity. The journal makes an operation atomic against a crash (the
 * blocks of a big file that it deletes are freed after it, see
 * vibefs_ic_put). Besides, an operation that fails because it
 * ran out of space or because of an I/O error before it changed anything
 * leaves no trace, and one that fails half way undoes the steps already
 * done, so that no inode or block is lost and no entry names a file that
 * is not there. The steps
 * are ordered so that the last one to be undone is the cheapest: the
 * file is made first, then named, and only then are counts and times
 * changed. An inode that cannot be given to the cache after the entry
 * was changed (an I/O error reading its block) stays changed in memory
 * and dirty, and is written again by the next sync; the error is
 * returned all the same (except by create, symlink and link, which take
 * the name back). Taking a step back is a change too, and may fail: then
 * the step stands, with its counts right (a created file stays named, a
 * link stays made, a rename that could not take its new name back leaves
 * both names, the file with one link more and what the new name replaced
 * with one less), the error is logged, and the operation returns the
 * error that made it undo. Nothing named is ever freed; a directory with
 * two names after such a double failure is for vibefs_check to report.
 *
 * Locks. One lock of names per mount (the outermost lock of the layer):
 * lookup and readdir take it shared, every operation that changes a
 * directory takes it exclusive and so never meets another; a change
 * then takes the lock of one inode at a time (ic_lock, as the rest of
 * the layer) and never holds the locks of two inodes. Data operations
 * on files (read, write, truncate) do not take it. A finer lock, per
 * directory, is left for phase 3.
 *
 * readdir. The cookie of an entry is its key (A.13); "." has cookie 1
 * and ".." cookie 2, and 0 starts the directory. vibefs_dir_read gives
 * the entries whose cookie is above the one given, in cookie order, so
 * a cookie stays good when entries are added or removed (an entry
 * added below it is not seen, one removed is not given).
 */

#ifndef VIBEFS_DIR_H
#define VIBEFS_DIR_H

#include <stddef.h>
#include <stdint.h>

#include "vibefs_inode.h"

/* Longest target of a symbolic link, in bytes. */
#define VIBEFS_SYMLINK_MAX	4095

/* One entry given to the vibefs_dir_read callback. */
struct vibefs_dirent_info {
	uint64_t	de_cookie;
	vibefs_ino_t	de_ino;
	unsigned	de_type;	/* VIBEFS_DT_* */
	const char	*de_name;	/* not NUL-terminated */
	unsigned	de_namelen;
};

/*
 * The root directory of a subvolume (0 is the first), with a reference.
 * ENOENT: no such subvolume.
 */
int	vibefs_dir_root(struct vibefs_ictx *ix, uint32_t subvol,
	    struct vibefs_ic **icp);

/*
 * The file called name in dir, with a reference. "." is dir and ".." its
 * parent (the root is its own parent).
 */
int	vibefs_dir_lookup(struct vibefs_ic *dir, const char *name,
	    size_t namelen, struct vibefs_ic **icp);

/*
 * Makes a file, directory, device, FIFO or socket (the type is in
 * cr->cr_mode; the link count, parent and subvolume of cr are set here;
 * a directory goes to the region with most space, the rest near dir)
 * and names it. EEXIST if the name is there (also "." and ".."); EMLINK
 * if dir cannot have another subdirectory.
 */
int	vibefs_dir_set_parent(struct vibefs_ic *ic, vibefs_ino_t parent);
int	vibefs_dir_create(struct vibefs_ic *dir, const char *name,
	    size_t namelen, const struct vibefs_icreate *cr,
	    struct vibefs_ic **icp);

/*
 * A symbolic link to target (1 to VIBEFS_SYMLINK_MAX bytes: ENAMETOOLONG
 * above, EINVAL for none); cr->cr_mode must be a link. Read it with
 * vibefs_ic_read.
 */
int	vibefs_dir_symlink(struct vibefs_ic *dir, const char *name,
	    size_t namelen, const char *target, size_t targetlen,
	    const struct vibefs_icreate *cr, struct vibefs_ic **icp);

/*
 * Another name for a file. EPERM for a directory; ENOENT if the file
 * has no links left; EMLINK if it cannot have another.
 */
int	vibefs_dir_link(struct vibefs_ic *dir, const char *name,
	    size_t namelen, struct vibefs_ic *target);

/*
 * Removes a name that is not a directory (EISDIR for a directory). The
 * file goes when its last link and its last reference are gone: if
 * something still holds it, it is put in the orphan list. "." and ".."
 * are EISDIR.
 */
int	vibefs_dir_unlink(struct vibefs_ic *dir, const char *name,
	    size_t namelen);

/*
 * Removes an empty directory (ENOTEMPTY; ENOTDIR for a name that is not
 * one; EINVAL for "."; ENOTEMPTY for "..").
 */
int	vibefs_dir_rmdir(struct vibefs_ic *dir, const char *name,
	    size_t namelen);

/*
 * Moves a name, within a directory or to another, replacing the target
 * if there is one (POSIX rules): a directory replaces only an empty
 * directory (ENOTEMPTY, ENOTDIR), anything else only a non-directory
 * (EISDIR); a directory cannot move into itself or below itself
 * (EINVAL); two names of one file, or the same name, do nothing; "."
 * and ".." are EINVAL. The new name is made before the old one goes, so
 * a failure never loses the file.
 */
int	vibefs_dir_rename(struct vibefs_ic *odir, const char *oname,
	    size_t onamelen, struct vibefs_ic *ndir, const char *nname,
	    size_t nnamelen);

/*
 * The same three operations with a guard: a check made under the lock
 * of names, once the files are found and before anything changes, so
 * that what it decides (permissions, the sticky bit) is about the files
 * the operation really changes and not about names that were swapped
 * meanwhile. It gets the directory, the file named (a directory for
 * rmdir) and, for rename, the new directory and the file the new name
 * replaces (NULL if none); ndir and tgt are NULL for unlink and rmdir.
 * A nonzero result stops the operation and is returned. unlink and
 * rmdir call it after the type of the file is known (EISDIR, ENOTDIR
 * come first) and before the directory is looked at for emptiness;
 * rename calls it before the rules on types and on moving a directory
 * into itself. The guard runs with no inode lock held; it may read
 * attributes (vibefs_ic_getattr) but must not change the file system.
 */
typedef int (*vibefs_dir_guard_fn)(void *arg, struct vibefs_ic *dir,
    struct vibefs_ic *file, struct vibefs_ic *ndir, struct vibefs_ic *tgt);
int	vibefs_dir_unlink_g(struct vibefs_ic *dir, const char *name,
	    size_t namelen, vibefs_dir_guard_fn guard, void *garg);
int	vibefs_dir_rmdir_g(struct vibefs_ic *dir, const char *name,
	    size_t namelen, vibefs_dir_guard_fn guard, void *garg);
int	vibefs_dir_rename_g(struct vibefs_ic *odir, const char *oname,
	    size_t onamelen, struct vibefs_ic *ndir, const char *nname,
	    size_t nnamelen, vibefs_dir_guard_fn guard, void *garg);
/*
 * rename with flags (renameat2). VIBEFS_DIR_RENAME_NOREPLACE: EEXIST if
 * the new name is there, whatever it names (the same file as the old
 * name too, which a plain rename leaves alone), decided under the lock
 * of names once the old name is found (ENOENT first) and before the guard
 * and the rules on types. Other bits are the caller's mistake (the layer
 * above checks them).
 */
#define VIBEFS_DIR_RENAME_NOREPLACE	0x1
int	vibefs_dir_rename_gf(struct vibefs_ic *odir, const char *oname,
	    size_t onamelen, struct vibefs_ic *ndir, const char *nname,
	    size_t nnamelen, unsigned flags, vibefs_dir_guard_fn guard,
	    void *garg);

/*
 * Calls fn for each entry with a cookie above the one given, "." and
 * ".." first, until it returns nonzero (that entry is not taken: resume
 * with the cookie of the last one that was) or the entries end, when
 * *eof is set. fn runs with no lock held, so it may call other
 * operations on the file system; the walk may or may not see the
 * changes they make. ENOENT for a directory that was removed.
 */
typedef int (*vibefs_dir_fn)(void *arg, const struct vibefs_dirent_info *di);
int	vibefs_dir_read(struct vibefs_ic *dir, uint64_t cookie,
	    vibefs_dir_fn fn, void *arg, int *eof);

#endif /* !VIBEFS_DIR_H */
