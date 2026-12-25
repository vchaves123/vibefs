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
 * Administration of file systems on their disks (vibefsctl): finding them,
 * growing them and giving a copy a new identity.
 *
 * scan: reads the labels of the devices it is given and says which file
 * systems they make up, which disks of each are present and which are
 * missing, and what looks wrong (duplicates, storage copies, a recreate
 * that did not finish). It writes nothing.
 *
 * grow: more space for a file system. A mounted file system grows through
 * vibefs_mount_grow, with allocator and region map updated in memory while
 * other threads read and write; the offline form mounts, grows and
 * unmounts, so that it has the protection of a mount (multi-host heartbeat,
 * dirty labels) and shares the code. Two things can grow:
 *   - a disk that is new (device given): it gets a GPT, its regions and a
 *     label, and becomes the next disk of the file system;
 *   - a disk that grew (a LUN that the storage enlarged): the GPT is moved
 *     to the new end, the partition extended, the backup label rewritten at
 *     the new end, and the new space becomes regions.
 * The regions that exist never change: the new ones are appended to the
 * region map (an old last region that is smaller than the others stays so).
 * The tables of region 0 have the blocks mkfs gave them: a grow that would
 * need more is limited to the room they have (vibefs_grow_result.gr_capped).
 * The second copy of the critical metadata moves to a new region when the
 * new shape of the file system needs it far from region 0 (R31).
 *
 * Order of writing, which makes every crash point safe (everything a crash
 * leaves behind is invisible until the labels are written, or a few leaked
 * blocks that vibefs_check names):
 *   1. GPT of the grown disks (backup copy first, primary last); the
 *      stale old backup label and old backup GPT are zeroed;
 *   2. GPT of the new disks;
 *   3. header and bitmap of every new region, and the new second copy of
 *      the critical metadata if it moves; all flushed;
 *   4. the topology of the file system in memory (region map, disks);
 *   5. label of each new disk (so no disk that others list lacks one);
 *   6. the region map and device table blocks (both copies, in order);
 *   7. labels of all disks (primary on all, then backup on all);
 *   8. the allocator takes the new regions; the old second copy is freed.
 * Nothing is written to a device that is not blank, or does not carry the
 * labels of this very file system, unless forced.
 *
 * recreate: a file system copied by the storage (same labels, same UUIDs)
 * becomes a file system of its own: new fs_uuid, new disk UUIDs, new name,
 * GPT identities changed, freeze mark cleared and the origin recorded. It
 * works on the disks of the copy only and may be repeated after any
 * interruption: the new identity is first written as "pending" in every
 * label, then the device table and the GPTs, then the final labels, and
 * the labels alone say how far it got.
 *
 * Out of scope (the specification names them): taking a disk out, shrinking,
 * subvolumes, freezing, clusters.
 */

#ifndef VIBEFS_CTL_H
#define VIBEFS_CTL_H

#include <stddef.h>
#include <stdint.h>

#include "vibefs_format.h"
#include "vibefs_mount.h"
#include "vibefs_os.h"

/* ------------------------------------------------------------------ */
/* scan */

/* A disk the scan looked at. */
struct vibefs_scan_disk {
	unsigned	sd_dev;		/* index in the array given */
	int		sd_err;		/* 0; ENOENT: no label; or an errno */
	int		sd_gpt;		/* the partition came from a GPT */
	int		sd_lchk[2];	/* VIBEFS_CHK_* of primary, backup */
	int		sd_lerr[2];
	vibefs_uuid_t	sd_fs_uuid;
	vibefs_uuid_t	sd_dev_uuid;
	char		sd_name[VIBEFS_FS_NAME_FIELD + 1];
	uint32_t	sd_index;	/* disk number in the file system */
	uint32_t	sd_state;	/* VIBEFS_SB_* */
	uint32_t	sd_ndisks;	/* disks, as this label counts them */
	uint64_t	sd_gen;		/* generation of the label in use */
	uint64_t	sd_part_blocks;
	uint64_t	sd_freeze_id;
	uint64_t	sd_origin_freeze_id;
	vibefs_uuid_t	sd_origin;	/* nil: not a copy made by recreate */
	vibefs_uuid_t	sd_pending;	/* nil: no recreate under way */
	unsigned	sd_set;		/* index in sc_sets, UINT_MAX: none */
	int		sd_removed;		/* removed, still with labels */
};

#define VIBEFS_SCAN_DUPLICATE	0x001	/* another set has this fs_uuid */
#define VIBEFS_SCAN_FREEZE	0x002	/* disks carry a freeze mark */
#define VIBEFS_SCAN_COPY	0x004	/* made by recreate from another */
#define VIBEFS_SCAN_PENDING	0x008	/* a recreate did not finish */
#define VIBEFS_SCAN_GENDIFF	0x010	/* disks of different generations */
#define VIBEFS_SCAN_MIXED	0x020	/* freeze marks differ: incomplete copy */
#define VIBEFS_SCAN_DIRTY	0x040	/* not unmounted cleanly */
#define VIBEFS_SCAN_MISSING	0x080	/* a member has no device here */
#define VIBEFS_SCAN_LABELBAD	0x100	/* a label of a disk is unusable */

/*
 * The disks that make up one file system as the scan found them. When the
 * same disk (dev_uuid) appears twice, or disks carry different freeze
 * marks, the file system's disks are split into several sets, told apart
 * by VIBEFS_SCAN_DUPLICATE: the original and its storage copies.
 */
struct vibefs_scan_set {
	vibefs_uuid_t	ss_fs_uuid;
	char		ss_name[VIBEFS_FS_NAME_FIELD + 1];
	unsigned	ss_flags;
	uint64_t	ss_gen;			/* of the newest label */
	uint64_t	ss_freeze_id;
	unsigned	ss_present;		/* disks found */
	uint32_t	ss_nmembers;		/* disks the newest label lists */
	struct vibefs_member *ss_members;	/* ss_nmembers, newest label */
	uint8_t		*ss_have;		/* ss_nmembers: found here? */
	vibefs_uuid_t	*ss_gone;		/* dev_uuids that were removed */
	uint32_t	ss_ngone;
};

struct vibefs_scan {
	struct vibefs_scan_disk *sc_disks;
	unsigned	sc_ndisks;
	struct vibefs_scan_set *sc_sets;
	unsigned	sc_nsets;
};

/*
 * Looks at the devices (opened for reading is enough). Devices without a
 * label are listed with sd_err = ENOENT and belong to no set. Returns 0,
 * ENOMEM, or an I/O errno that stops the scan; a device that cannot be read
 * does not (its sd_err says why).
 */
int	vibefs_scan(struct vibefs_dev *const *devs, unsigned ndevs,
	    struct vibefs_scan *sc);
void	vibefs_scan_free(struct vibefs_scan *sc);

/* ------------------------------------------------------------------ */
/* grow */

#define VIBEFS_GROW_DRYRUN	0x1	/* plan only: write nothing */
#define VIBEFS_GROW_FORCE	0x2	/* new disks may hold other data */
#define VIBEFS_GROW_UNCLEAN	0x4	/* offline: mount although it is dirty */

struct vibefs_grow_args {
	struct vibefs_dev *const *ga_new;	/* new disks, open read-write */
	unsigned	ga_nnew;
	int		ga_flags;
};

struct vibefs_grow_result {
	uint32_t	gr_disks_added;
	uint32_t	gr_disks_grown;
	uint32_t	gr_regions_added;
	uint64_t	gr_blocks_added;	/* 4 KiB blocks in those regions */
	int		gr_capped;		/* space left out: map is full */
	int		gr_strip_moved;		/* second copy of crit. metadata */
	uint32_t	gr_nregions;		/* regions the file system has now */
	uint32_t	gr_ndisks;
};

/*
 * Grows a file system mounted read-write: the devices of the new disks
 * must stay open until it is unmounted; disks that may have grown are
 * looked at again (vibefs_dev_refresh). Returns 0, with *res telling what
 * was done (all zero: nothing to grow); EROFS, EEXIST (a new disk holds
 * data), EINVAL, ENOSPC (nothing fits), EFBIG (the tables are full),
 * ENOTSUP, EIO or another I/O errno, with msg saying why. Serialized per
 * mount by mnt_grow_lock. With VIBEFS_GROW_DRYRUN nothing is written.
 *
 * If an error comes after the topology was installed, the grow is
 * considered made in memory; the labels are written again by the next
 * label write (unmount) and calling this again repeats what is missing.
 */
int	vibefs_mount_grow(struct vibefs_mount *m,
	    const struct vibefs_grow_args *a, struct vibefs_grow_result *res,
	    char *msg, size_t msglen);

/*
 * The offline form: mounts the file system on devs (all its disks, open
 * read-write), grows it and unmounts. A file system that was not
 * unmounted cleanly is refused (EROFS), as is one that looks in use (EBUSY),
 * unless VIBEFS_GROW_UNCLEAN: the way to finish a grow that was interrupted.
 * If the labels already list a new disk (the interruption came late), the
 * file system is mounted with the new disks as well, and a new disk that is
 * already a member is left alone.
 */
int	vibefs_grow_offline(struct vibefs_dev *const *devs, unsigned ndevs,
	    const struct vibefs_grow_args *a, struct vibefs_grow_result *res,
	    char *msg, size_t msglen);

/*
 * Is dev one of the disks of the mounted file system? After a grow that
 * failed the new devices may or may not have been taken: whoever opened
 * them closes those that are not (and only those, and only after the
 * unmount for the others).
 */
int	vibefs_mount_has_dev(struct vibefs_mount *m, const struct vibefs_dev *dev);

/*
 * For the tests: called while a removal holds the writer out (a region is
 * about to be copied). NULL otherwise.
 */
extern void (*vibefs_ctl_copy_hook)(struct vibefs_mount *m);
/*
 * For the tests: called in each batch of a relocation; an errno it returns
 * is the batch's.
 */
extern int (*vibefs_ctl_reloc_hook)(struct vibefs_mount *m);

/* The name of the device of disk d, NULL if d is not a disk that is there. */
const char *vibefs_mount_disk_name(struct vibefs_mount *m, uint32_t d);

/* What a mounted file system looks like to vibefsctl. */
struct vibefs_ctl_info {
	vibefs_uuid_t	ci_fs_uuid;
	char		ci_name[VIBEFS_FS_NAME_FIELD + 1];
	uint32_t	ci_ndisks;
	uint32_t	ci_nregions;
	int		ci_rdonly;
};
void	vibefs_mount_ctl_info(struct vibefs_mount *m,
	    struct vibefs_ctl_info *ci);

/* ------------------------------------------------------------------ */
/* remove a disk */

#define VIBEFS_REMOVE_DRYRUN	0x1	/* plan only: write nothing */

struct vibefs_remove_args {
	uint32_t	ra_disk;	/* index of the disk, as the member list has it */
	int		ra_flags;
};

struct vibefs_remove_result {
	uint32_t	rr_regions_moved;	/* regions with data, that change place */
	uint32_t	rr_regions_copied;	/* of those, done */
	uint32_t	rr_regions_retired;	/* regions that ceased to exist */
	uint32_t	rr_crit_moved;		/* second copy of the critical metadata */
	uint64_t	rr_bytes;		/* copied */
	int		rr_done;		/* the disk is out of the file system */
	int		rr_wiped;		/* and its labels and GPT are gone */
};

/*
 * Takes a disk out of a file system mounted read-write, with the data of
 * it staying: the disk keeps its member number (the labels list it as
 * removed), its regions cease to exist, and a region that holds data
 * takes the place of an empty region of another disk, so that the numbers
 * of its blocks and of its inodes do not change (the specification's
 * "diminuir ou remover um disco"). The operations of the file system are
 * held, one region at a time, for as long as that region takes to copy:
 * only the blocks in use are copied.
 *
 * ENOSPC: the data is spread over more regions than the other disks have
 * empty ones; nothing is changed. EINVAL: not a member, or the only disk.
 * Every step leaves a file system that mounts and checks; after an
 * interruption the same command finishes the work. The disk is wiped (both
 * labels and both GPTs) when it is out; the device stays open until the
 * unmount, owned by whoever gave it.
 */
/*
 * Puts the second copy of the critical metadata where it belongs (R31), if
 * a removal of a disk that stopped left it elsewhere.
 */
int	vibefs_mount_crit_place(struct vibefs_mount *m);

/*
 * Finishes the moves a removal left open: every region that was receiving
 * another is an empty region again. Only while nothing else uses fs.
 */
void	vibefs_region_moves_finish(struct vibefs_fs *fs);

int	vibefs_mount_remove(struct vibefs_mount *m,
	    const struct vibefs_remove_args *a, struct vibefs_remove_result *res,
	    char *msg, size_t msglen);

/*
 * The offline form: mounts the file system on devs (all its disks, open
 * read-write), takes victim (one of them) out and unmounts. The device
 * stays open, and is wiped.
 */
int	vibefs_remove_offline(struct vibefs_dev *const *devs, unsigned ndevs,
	    const struct vibefs_dev *victim, int flags,
	    struct vibefs_remove_result *res, char *msg, size_t msglen);

/* ------------------------------------------------------------------ */
/* recreate */

#define VIBEFS_RECREATE_DRYRUN	0x1
#define VIBEFS_RECREATE_FORCE	0x2	/* labels say dirty: go on anyway */

struct vibefs_recreate_args {
	const char	*ra_name;	/* new file system name; NULL: the old */
	int		ra_flags;
};

struct vibefs_recreate_result {
	vibefs_uuid_t	rr_fs_uuid;	/* the new identity */
	vibefs_uuid_t	rr_old_uuid;
	unsigned	rr_resumed;	/* it had been started before */
	unsigned	rr_ndisks;
};

/*
 * Gives the file system formed by devs (every disk of it, open
 * read-write, nothing mounted) a new identity. EBUSY: the labels say
 * dirty (unless forced); ENXIO: a member is missing; EINVAL: the devices
 * are not one file system, or the name is invalid; ENOTSUP: a disk is not
 * laid out as vibefs lays it out. Idempotent after an interruption.
 */
int	vibefs_recreate(struct vibefs_dev *const *devs, unsigned ndevs,
	    const struct vibefs_recreate_args *a,
	    struct vibefs_recreate_result *res, char *msg, size_t msglen);

/* ------------------------------------------------------------------ */
/* journal */

/*
 * Gives a file system made without a journal one, or takes it away. devs:
 * every disk of it, open read-write, nothing mounted. blocks: 4 KiB blocks
 * of the journal, 0 for what newfs would use (less if region 0 has no room
 * for it); *sizep receives what it got. It is one extent of region 0.
 * EEXIST: there is one already; ENOENT: there is none; EBUSY: not
 * unmounted cleanly; ENOSPC: no free stretch of region 0 is that large.
 * Cut short, the file system is left without a journal, maybe not clean:
 * run vibefsck, then the same command again.
 */
int	vibefs_journal_add(struct vibefs_dev *const *devs, unsigned ndevs,
	    uint64_t blocks, uint64_t *sizep, char *msg, size_t msglen);
int	vibefs_journal_remove(struct vibefs_dev *const *devs, unsigned ndevs,
	    char *msg, size_t msglen);

#endif /* !VIBEFS_CTL_H */
