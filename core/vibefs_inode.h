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
 * Inodes in memory and the data of regular files and symbolic links,
 * on top of the metadata cache and the allocator. Independent of the
 * operating system: the VFS layers (the NetBSD vnode operations, the
 * FUSE daemon) and the directory operations use only this interface.
 *
 * One vibefs_ic exists per inode in use; vibefs_ic_get finds or loads
 * it and counts a reference. Changes are made on the copy in memory
 * and written to the cache at once (the cache raises the version and
 * seals the checksum on the way to the disk). A change that the cache
 * refuses (I/O error reading the inode block) leaves the inode marked
 * dirty; it is written again by the next change and by
 * vibefs_ictx_flush.
 *
 * File data. A regular file or link keeps its bytes in one of three
 * ways, chosen by size and by how scattered the data is:
 *   - inline, up to 320 bytes in the inode, no blocks;
 *   - extents in the inode, up to 13;
 *   - a B+ tree of extents (root in the inode, then blocks).
 * Growing past a limit converts the file to the next way, shrinking
 * converts it back. Extents are made of whole data blocks, aligned to
 * the data block (A.11). A range with no extent is a hole and reads as
 * zeros; so does an extent marked "unwritten" (fallocate). Data blocks
 * go straight to the devices, not through the cache; with data blocks
 * above 4 KiB the first write into a data block that is a hole or
 * unwritten also writes zeros over the rest of it, so that stale
 * contents of a reused block never show.
 *
 * Invariant: every byte past the end of the file, inside a written data
 * block, is zero. Truncation keeps it, so growing a file never shows
 * old data.
 *
 * Locks, from the outermost: ic_long (only the operations made in steps;
 * taken outside the gate of the transactions), ic_io (shared for reads,
 * exclusive for writes, truncation and fallocate), ic_lock (the inode and its
 * extent map), the orphan list lock, then the locks of the allocator (sum,
 * region, pend) and the cache. The table lock of the context is taken
 * after ic_lock and never held while another lock of this layer is
 * taken. Directory operations that take two inodes take the lower
 * inode number first.
 *
 * An I/O error in the middle of an operation that changes several blocks
 * of the extent tree may leave the tree inconsistent; running out of space
 * never does, because space is allocated before anything changes.
 */

#ifndef VIBEFS_INODE_H
#define VIBEFS_INODE_H

#include <stddef.h>
#include <stdint.h>

#include "vibefs_alloc.h"
#include "vibefs_cache.h"
#include "vibefs_format.h"
#include "vibefs_fsread.h"
#include "vibefs_os.h"

struct vibefs_ictx;
struct vibefs_ic;

/*
 * The inode layer of a mount. alloc is NULL on a read-only mount, where
 * every change fails with EROFS.
 */
int	vibefs_ictx_create(struct vibefs_fs *fs, struct vibefs_cache *c,
	    struct vibefs_alloc *a, struct vibefs_ictx **ixp);
/* Frees the inodes still in memory; their references are lost. */
void	vibefs_ictx_destroy(struct vibefs_ictx *ix);
/*
 * Writes to the cache the inodes whose last write failed. Returns the
 * first error.
 */
int	vibefs_ictx_flush(struct vibefs_ictx *ix);

/*
 * The gate of the transactions, for what this layer changes on its own
 * account: vibefs_ictx_flush and vibefs_orphans_reap put each item between
 * enter and leave, so that no commit takes half of it. Both entries may
 * commit what is pending before they enter, since many items in a row must
 * not pile up more than the journal holds: enter_room, for the orphan pass,
 * does a whole sync; enter, used inside a sync, commits the cache only. No
 * lock of this layer is held at either entry. Without a gate nothing is
 * done.
 */
struct vibefs_ictx_gate {
	void	(*ig_enter)(void *arg);
	void	(*ig_enter_room)(void *arg);
	void	(*ig_leave)(void *arg);
};
void	vibefs_ictx_set_gate(struct vibefs_ictx *ix,
    const struct vibefs_ictx_gate *gate, void *arg);
/* Inodes in memory. */
unsigned vibefs_ictx_count(struct vibefs_ictx *ix);
/*
 * Gives the layer the allocator of a mount that became read-write, or
 * NULL (read-only) for one that stops being it. Only for a remount
 * (vibefs_mount_remount): no operation of this layer may run meanwhile;
 * the nodes in memory stay, and behave as the new mode says from the
 * next operation on.
 */
void	vibefs_ictx_set_alloc(struct vibefs_ictx *ix, struct vibefs_alloc *a);

/*
 * An inode by number, with a reference. ENOENT: not in use (mode 0, or
 * not an inode); EBADMSG: damaged on the disk or with impossible fields;
 * EPERM: a system inode; EINVAL: no such region or block. A deleted file
 * whose blocks are still being freed is ENOENT too.
 * vibefs_ic_get_gen is for NFS file handles: ESTALE if the generation
 * differs or the file has no links left.
 */
int	vibefs_ic_get(struct vibefs_ictx *ix, vibefs_ino_t ino,
	    struct vibefs_ic **icp);
int	vibefs_ic_get_gen(struct vibefs_ictx *ix, vibefs_ino_t ino,
	    uint64_t gen, struct vibefs_ic **icp);
/* Another reference to an inode already held. */
void	vibefs_ic_ref(struct vibefs_ic *ic);
/*
 * Drops a reference. The last one, on a file with no links, deletes it:
 * its data blocks and its inode are freed and its orphan record, if any,
 * removed. Returns the error of that; the inode in memory is gone
 * either way, and an orphan record that could not be removed is
 * harmless (the next mount finds the inode free).
 *
 * A file with too much to free in what is left of the transaction goes to
 * a list instead, with its DELETE record, and vibefs_ictx_reclaim frees it.
 */
int	vibefs_ic_put(struct vibefs_ic *ic);

/*
 * The deleted files whose blocks are still to free, numbered as they come:
 * reclaim_last is the number of the last one there is (0: none). upto says
 * which ones a caller wants: up to that number, or the ones that this thread
 * deleted (MINE).
 *
 * reclaim_next, outside the gate, tells if there is one to work on; while
 * the only ones are in the hands of other threads it waits, so that with 0
 * all of them are done. reclaim_step does one transaction of the work,
 * inside the gate; giveup, or an error, leaves the file to the next mount
 * (the orphan list has it). reclaim does all of it, each step inside
 * ig_enter_room and ig_leave: not for a caller that is inside the gate. Both
 * return the first error.
 */
#define VIBEFS_RECLAIM_MINE	0
#define VIBEFS_RECLAIM_ALL	UINT64_MAX
uint64_t vibefs_ictx_reclaim_last(struct vibefs_ictx *ix);
int	vibefs_ictx_reclaim_next(struct vibefs_ictx *ix, uint64_t upto);
int	vibefs_ictx_reclaim_step(struct vibefs_ictx *ix, uint64_t upto,
	    int giveup);
int	vibefs_ictx_reclaim(struct vibefs_ictx *ix);

/*
 * Relocation of the blocks of a file out of the regions being emptied.
 * rl_items (extents and tree nodes) and rl_blocks (data copied, at least
 * a data block) are what one call may still do, and go down; rl_buf has
 * VIBEFS_RELOC_BUF blocks.
 */
#define VIBEFS_RELOC_BUF	256u
struct vibefs_reloc {
	unsigned	rl_items;
	uint64_t	rl_blocks;
	uint8_t		*rl_buf;
	uint64_t	rl_moved;	/* blocks moved, data and nodes */
};
/*
 * Call with no other operation on the file under way, inside one
 * transaction (see vibefs_alloc_free_now). 0: nothing of the file is left
 * there; EAGAIN: the budget ended, call again; else an errno. On any
 * return the file is whole and what moved is stored.
 */
int	vibefs_ic_relocate(struct vibefs_ic *ic, struct vibefs_reloc *rl);
/* The same for the tree of a system file (subvolumes, orphans). */
int	vibefs_sys_relocate(struct vibefs_ictx *ix, vibefs_ino_t sino,
	    uint16_t type, struct vibefs_reloc *rl);
/*
 * EBUSY if the system file sino has data where picks() says: it cannot
 * move, only its region as a whole.
 */
int	vibefs_sys_data_in(struct vibefs_ictx *ix, vibefs_ino_t sino,
	    int (*picks)(void *, vibefs_baddr_t), void *arg);

/* A new inode. */
struct vibefs_icreate {
	vibefs_ino_t	cr_near;	/* where to allocate; 0: new directory */
	uint16_t	cr_mode;	/* type and permissions */
	uint32_t	cr_uid, cr_gid;
	uint32_t	cr_nlink;
	uint32_t	cr_flags;	/* VIBEFS_UF_*, VIBEFS_SF_* */
	uint32_t	cr_iflags;	/* VIBEFS_IF_CIO only */
	vibefs_ino_t	cr_parent;
	uint32_t	cr_subvol;
	uint32_t	cr_rdev_major, cr_rdev_minor;	/* devices */
};

/*
 * Allocates an inode (new generation) and writes it, empty: inline for
 * files and links, an empty inline directory, no data for devices,
 * FIFOs and sockets. The four times are now. Returns it with a
 * reference. EINVAL for a mode with no known type or flags that are not
 * valid; EROFS; ENOSPC; or an I/O error, in which case the inode is
 * given back.
 */
int	vibefs_ic_create(struct vibefs_ictx *ix,
	    const struct vibefs_icreate *cr, struct vibefs_ic **icp);

/* Attributes. */
struct vibefs_iattr {
	vibefs_ino_t	ia_ino;
	uint64_t	ia_gen;
	uint64_t	ia_version;
	uint16_t	ia_mode;
	uint8_t		ia_format;	/* VIBEFS_IFMT_* */
	uint32_t	ia_flags, ia_iflags;
	uint32_t	ia_uid, ia_gid, ia_nlink;
	uint64_t	ia_size;
	uint64_t	ia_blocks;	/* 4 KiB, with the extent tree */
	struct vibefs_timespec ia_atime, ia_mtime, ia_ctime, ia_btime;
	uint32_t	ia_rdev_major, ia_rdev_minor;
	vibefs_ino_t	ia_parent;
	uint32_t	ia_subvol;
};

void	vibefs_ic_getattr(struct vibefs_ic *ic, struct vibefs_iattr *a);
/* Only ia_mode, ia_flags, ia_uid and ia_gid: what a permission check reads. */
void	vibefs_ic_getperm(struct vibefs_ic *ic, struct vibefs_iattr *a);
uint32_t vibefs_ic_nlink(struct vibefs_ic *ic);
vibefs_ino_t vibefs_ic_ino(const struct vibefs_ic *ic);

/* What vibefs_ic_setattr changes; the others fields of ia_* are ignored. */
#define VIBEFS_IA_MODE		0x0001	/* permission bits; the type stays */
#define VIBEFS_IA_UID		0x0002
#define VIBEFS_IA_GID		0x0004
#define VIBEFS_IA_FLAGS		0x0008
#define VIBEFS_IA_IFLAGS	0x0010	/* only VIBEFS_IF_CIO changes */
#define VIBEFS_IA_NLINK		0x0020
#define VIBEFS_IA_ATIME		0x0040
#define VIBEFS_IA_MTIME		0x0080
#define VIBEFS_IA_BTIME		0x0100
#define VIBEFS_IA_PARENT	0x0200
#define VIBEFS_IA_SUBVOL	0x0400
#define VIBEFS_IA_RDEV		0x0800	/* devices only */

/*
 * Changes the fields in mask and sets ctime to now. The size is changed
 * only by vibefs_ic_truncate and by writing. EINVAL: an unknown flag or
 * a time that is not valid; EPERM: a change to a system inode.
 */
int	vibefs_ic_setattr(struct vibefs_ic *ic, unsigned mask,
	    const struct vibefs_iattr *a);

/*
 * Reads the attributes, lets fn decide the change and applies it, all
 * under the lock of the inode, so that a decision that depends on what
 * the inode is now (a permission, clearing setuid when the owner
 * changes) cannot be overtaken by another change. fn gets the current
 * attributes, sets in *mask what to change (0: nothing, the inode is
 * left alone, ctime included) and the new values in *next, which starts
 * as a copy of *cur. A nonzero result of fn is returned and nothing
 * changes. fn runs with the lock of this inode held and must not call
 * anything that takes a lock of the layer. EROFS on a read-only mount;
 * otherwise as vibefs_ic_setattr.
 */
typedef int (*vibefs_ic_modify_fn)(void *arg, const struct vibefs_iattr *cur,
    unsigned *mask, struct vibefs_iattr *next);
int	vibefs_ic_modify(struct vibefs_ic *ic, vibefs_ic_modify_fn fn,
	    void *arg);

#define VIBEFS_IC_ATIME		0x1
#define VIBEFS_IC_MTIME		0x2
#define VIBEFS_IC_CTIME		0x4
/* Sets the times given to now. */
int	vibefs_ic_touch(struct vibefs_ic *ic, unsigned which);

/*
 * An operation whose size has no bound is a sequence of steps, each one
 * inside the gate by itself and whole: a crash between two of them leaves a
 * file that is consistent, with part of the work done (or, for what must
 * not stay half done, a record in the orphan list). The caller starts with
 * VIBEFS_STEP_INIT and calls again, out of the gate and in, while st_more.
 * The functions without _step do all the steps where they are: only for a
 * caller outside the gate, or for what is known to be small.
 *
 * long_enter keeps two operations in steps on one file apart (append,
 * truncate, write, fallocate), so that each looks like one to the other.
 * Taken before the gate.
 */
struct vibefs_step {
	int		st_more;
	int		st_started;	/* the first step did its part */
	uint64_t	st_pos;		/* how far it went */
	uint64_t	st_off;		/* where an append began */
};
#define VIBEFS_STEP_INIT	{ 0, 0, 0, 0 }

void	vibefs_ic_long_enter(struct vibefs_ic *ic);
void	vibefs_ic_long_leave(struct vibefs_ic *ic);
/* write (append: off is not used); *done counts from the first step. */
int	vibefs_ic_write_step(struct vibefs_ic *ic, uint64_t off, int append,
	    const void *buf, size_t len, size_t *done, uint64_t *offp,
	    struct vibefs_step *st);
/* truncate_modify; the attributes and the size go in the first step. */
int	vibefs_ic_truncate_modify_step(struct vibefs_ic *ic, uint64_t size,
	    int (*fn)(void *arg, const struct vibefs_iattr *cur,
	    unsigned *mask, struct vibefs_iattr *next), void *arg,
	    struct vibefs_step *st);
int	vibefs_ic_fallocate_step(struct vibefs_ic *ic, uint64_t off,
	    uint64_t len, int flags, struct vibefs_step *st);
/*
 * map (clamp 0) and remap (clamp 1): *mapped is what this step did, and the
 * next one is asked for the rest.
 */
int	vibefs_ic_map_step(struct vibefs_ic *ic, uint64_t off, size_t len,
	    int clamp, int stored, size_t *mapped, int *inlined,
	    struct vibefs_step *st);
/*
 * conclude. With st_started set at the end the steps took a reference to
 * the file, which the caller puts.
 */
int	vibefs_ic_conclude_step(struct vibefs_ic *ic, uint64_t off,
	    uint64_t len, int ioerror, struct vibefs_step *st);

/*
 * File data, regular files and links only (EISDIR for a directory,
 * EINVAL for other types). Reads and writes may be short: if some bytes
 * were done before an error, 0 is returned and *done says how many.
 * Reading past the end gives 0 bytes; a write that would pass the
 * largest size (2^63 - 1) fails with EFBIG. A write sets mtime and
 * ctime; reads leave atime to the caller (it depends on the mount
 * options).
 */
int	vibefs_ic_read(struct vibefs_ic *ic, uint64_t off, void *buf,
	    size_t len, size_t *done);
int	vibefs_ic_write(struct vibefs_ic *ic, uint64_t off, const void *buf,
	    size_t len, size_t *done);
/* The CIO flag of the inode. */
int	vibefs_ic_cio(struct vibefs_ic *ic);
/*
 * Concurrent overwrite: off and len multiple of 4096, over written blocks
 * inside the size on the disk. Runs beside other such writes and reads of
 * the same file; the order of two that overlap is not defined. EAGAIN: not
 * such a write, use vibefs_ic_write.
 */
int	vibefs_ic_write_shared(struct vibefs_ic *ic, uint64_t off,
	    const void *buf, size_t len);
/*
 * Writes at the end of the file, whatever the size is when the write
 * starts (O_APPEND): the size is read with the lock that keeps other
 * writes from changing it, so concurrent appends never overlap. *offp,
 * if not NULL, gets the offset written to (set when len > 0).
 */
int	vibefs_ic_append(struct vibefs_ic *ic, const void *buf, size_t len,
	    size_t *done, uint64_t *offp);
/*
 * SEEK_DATA and SEEK_HOLE: the start of the first range of data (whence
 * VIBEFS_SEEK_DATA) or of the first hole (VIBEFS_SEEK_HOLE) at or after
 * off. The end of the file counts as a hole, so a file without holes
 * answers its size. When there is no such place (off at or past the
 * size, or no data after off) it returns 0 with *resp set to
 * VIBEFS_SEEK_NONE; the callers say ENXIO. Extents that are allocated
 * but "unwritten" are data (they read as zeros, as a range written with
 * zeros does); an extent that starts past the end of the file (fallocate
 * with KEEP_SIZE) is not. Inline files are all data. EINVAL for another
 * whence; EISDIR and EINVAL for the types as in vibefs_ic_read.
 */
#define VIBEFS_SEEK_DATA	1
#define VIBEFS_SEEK_HOLE	2
#define VIBEFS_SEEK_NONE	UINT64_MAX
int	vibefs_ic_seek(struct vibefs_ic *ic, uint64_t off, int whence,
	    uint64_t *resp);
/*
 * Sets the size. Shrinking frees the blocks past it (after the next
 * sync, as everything the allocator frees); growing makes a hole.
 * A shrink of a file with much to free is recorded in the orphan list
 * until it is done, so that a crash does not leave it half way: the size is
 * set in the first transaction and the blocks go in that one and others.
 */
int	vibefs_ic_truncate(struct vibefs_ic *ic, uint64_t size);
/*
 * Truncation together with a change of attributes, decided and done
 * under the same locks (ic_io exclusive, then ic_lock), so that what
 * fn checked (flags, permissions) cannot change before the size does.
 * fn is as in vibefs_ic_modify and also runs first: if it fails, or
 * the inode is not a file the size can be set on, nothing changes. The
 * attributes in *mask are stored before the size, except atime and
 * mtime, which are stored after it, so that the times given win over
 * the mtime the truncation sets. A failure of the truncation leaves the
 * other attributes stored; a failure of the store of the times leaves
 * the size changed. EFBIG: size above 2^63 - 1.
 */
int	vibefs_ic_truncate_modify(struct vibefs_ic *ic, uint64_t size,
	    vibefs_ic_modify_fn fn, void *arg);
/*
 * Allocates blocks for the holes of [off, off + len), marked
 * "unwritten" (they read as zeros). The size grows to cover the range
 * unless KEEP_SIZE. ENOSPC part way keeps what was allocated.
 *
 * With PUNCH_HOLE the range is made a hole instead: it reads as zeros,
 * its whole data blocks are freed, and the size stays. ENOSPC is
 * possible when an extent has to be split.
 */
#define VIBEFS_FALLOC_KEEP_SIZE	0x1
#define VIBEFS_FALLOC_PUNCH_HOLE	0x2
/*
 * Writing through a cache (vibefs_file.c). map gets [off, off + len) ready
 * to be written: holes become unwritten blocks and the size in memory goes
 * to the end of it; *mapped may be short (no space). With *inlined set
 * nothing was done: the data goes by vibefs_ic_write, in the same call of
 * the caller. The caller then writes whole data blocks, zeros where it has
 * nothing, at the addresses bmap gives, and concludes them when they are on
 * the disk (ioerror: they are not). off is at a data block; the range ends
 * at one, or at or past the end of the file. Two writes of one unwritten
 * data block are serialised by the caller until its conclude. unmap gives
 * up what was mapped and will not be written: oldsize is the size the file
 * had before that map, which it goes back to if the range was its end. Truncate and punch drop what
 * they take: no I/O may be under way there, and a block they cut in part
 * must have been concluded (EBUSY).
 */
int	vibefs_ic_map(struct vibefs_ic *ic, uint64_t off, size_t len,
	    size_t *mapped, int *inlined);
int	vibefs_ic_bmap(struct vibefs_ic *ic, uint64_t fb, vibefs_baddr_t *addr,
	    uint32_t *n, uint32_t *flags);
int	vibefs_ic_conclude(struct vibefs_ic *ic, uint64_t off, uint64_t len,
	    int ioerror);
/*
 * vibefs_ic_remap maps again, for a page that is about to be written and
 * has no blocks: never past the size the file has (*mapped 0 past it). It
 * changes the times only if stored says the page may have been written
 * through a mapping.
 * vibefs_ic_forget drops what is pending, for a file whose pages are gone
 * (deleted, or its node reclaimed): the size goes back to the one on disk
 * and the blocks stay unwritten.
 */
uint32_t vibefs_ictx_data_unit(const struct vibefs_ictx *ix);	/* bytes */
int	vibefs_ic_remap(struct vibefs_ic *ic, uint64_t off, size_t len,
	    int stored, size_t *mapped, int *inlined);
void	vibefs_ic_forget(struct vibefs_ic *ic);
/* The mtime was set by hand: writing back keeps it. */
void	vibefs_ic_keep_mtime(struct vibefs_ic *ic);
/* Metadata blocks promised to pending data. */
uint64_t vibefs_ictx_reserved(struct vibefs_ictx *ix);
int	vibefs_ic_unmap(struct vibefs_ic *ic, uint64_t off, uint64_t len,
	    uint64_t oldsize);
unsigned vibefs_ictx_pending(struct vibefs_ictx *ix);

int	vibefs_ic_fallocate(struct vibefs_ic *ic, uint64_t off, uint64_t len,
	    int flags);

/*
 * Deleted files still in use: the orphan list (system file, B+ tree
 * keyed by inode number). A file whose last link goes away while
 * something still holds it is entered with vibefs_ic_orphan (nlink
 * must be 0); it leaves the list when the last reference is dropped
 * and the file is deleted. A mount finds what a crash left: files with
 * no links are deleted, truncations that did not finish are finished.
 */
int	vibefs_ic_orphan(struct vibefs_ic *ic);

struct vibefs_orphan_info {
	vibefs_ino_t	oi_ino;
	uint32_t	oi_op;		/* VIBEFS_ORPHAN_* */
	uint64_t	oi_arg;
};
/* Calls fn for each record, in inode order, with no lock held. */
int	vibefs_orphans_list(struct vibefs_ictx *ix,
	    int (*fn)(void *arg, const struct vibefs_orphan_info *oi),
	    void *arg);
/*
 * Deletes the files with no links and finishes the truncations of the
 * orphan list; records of inodes that are free, or that still have
 * links but were to be deleted, are dropped. *nreaped counts the
 * records done. Returns the first error; the records that failed stay
 * for the next mount.
 */
int	vibefs_orphans_reap(struct vibefs_ictx *ix, unsigned *nreaped);

#endif /* !VIBEFS_INODE_H */
