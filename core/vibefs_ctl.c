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

#include <stdarg.h>

#include "vibefs_os.h"
#include "vibefs_crit.h"
#include "vibefs_ctl.h"
#include "vibefs_dmap.h"
#include "vibefs_fsread.h"
#include "vibefs_gpt.h"
#include "vibefs_inode_priv.h"
#include "vibefs_journal.h"
#include "vibefs_label.h"
#include "vibefs_meta.h"
#include "vibefs_mkfs.h"
#include "vibefs_mount.h"
#include "vibefs_region.h"
#include "vibefs_uuid.h"

#define DIV_UP(a, b)	(((a) + (b) - 1) / (b))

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

static void
name_copy(char *out, const uint8_t *field)
{
	memcpy(out, field, VIBEFS_FS_NAME_FIELD);
	out[VIBEFS_FS_NAME_FIELD] = '\0';
}

/* The fields of a superblock that are per disk start here (vibefs_mount.c). */
#define SB_DISK_PART	offsetof(struct vibefs_sb, sb_dev_uuid)

#ifndef VIBEFS_KERNEL		/* scan and recreate are for user space */
/* ------------------------------------------------------------------ */
/* scan */

void
vibefs_scan_free(struct vibefs_scan *sc)
{
	unsigned i;

	if (sc->sc_disks != NULL)
		vibefs_os_free(sc->sc_disks,
		    sc->sc_ndisks * sizeof(*sc->sc_disks));
	if (sc->sc_sets != NULL) {
		for (i = 0; i < sc->sc_nsets; i++) {
			struct vibefs_scan_set *s = &sc->sc_sets[i];

			if (s->ss_members != NULL)
				vibefs_os_free(s->ss_members,
				    s->ss_nmembers * sizeof(*s->ss_members));
			if (s->ss_have != NULL)
				vibefs_os_free(s->ss_have, s->ss_nmembers);
			if (s->ss_gone != NULL)
				vibefs_os_free(s->ss_gone, (size_t)s->ss_ngone *
				    sizeof(*s->ss_gone));
		}
		vibefs_os_free(sc->sc_sets,
		    sc->sc_ndisks * sizeof(*sc->sc_sets));
	}
	memset(sc, 0, sizeof(*sc));
}

static void
scan_fill(struct vibefs_scan_disk *sd, const struct vibefs_fs_disk *fd)
{
	const struct vibefs_sb *sb = &fd->fd_sb;
	int l;

	sd->sd_gpt = fd->fd_gpt;
	for (l = 0; l < 2; l++) {
		sd->sd_lchk[l] = fd->fd_lchk[l];
		sd->sd_lerr[l] = fd->fd_lerr[l];
	}
	sd->sd_fs_uuid = sb->sb_fs_uuid;
	sd->sd_dev_uuid = sb->sb_dev_uuid;
	name_copy(sd->sd_name, sb->sb_name);
	sd->sd_index = vibefs_le32_get(&sb->sb_dev_index);
	sd->sd_state = vibefs_le32_get(&sb->sb_state);
	sd->sd_ndisks = vibefs_le32_get(&sb->sb_ndisks);
	sd->sd_gen = vibefs_le64_get(&sb->sb_hdr.h_version);
	sd->sd_part_blocks = fd->fd_part_blocks;
	sd->sd_freeze_id = vibefs_le64_get(&sb->sb_freeze_id);
	sd->sd_origin_freeze_id = vibefs_le64_get(&sb->sb_origin_freeze_id);
	sd->sd_origin = sb->sb_origin_fs_uuid;
	sd->sd_pending = sb->sb_pending_fs_uuid;
}

/* Does set s (disks of sc) already hold a disk with this dev_uuid? */
static int
set_has_dev(const struct vibefs_scan *sc, unsigned s,
    const vibefs_uuid_t *dev_uuid)
{
	unsigned i;

	for (i = 0; i < sc->sc_ndisks; i++)
		if (sc->sc_disks[i].sd_set == s && vibefs_uuid_equal(
		    &sc->sc_disks[i].sd_dev_uuid, dev_uuid))
			return 1;
	return 0;
}

/* Keeps the member list of the newest label seen for the set. */
static int
scan_set_members(struct vibefs_scan_set *ss, uint64_t gen,
    const struct vibefs_member *mem, uint32_t nm)
{
	struct vibefs_member *nmem;
	uint8_t *have;
	uint32_t i, k = 0;

	if (ss->ss_members != NULL && gen <= ss->ss_gen)
		return 0;
	/* A disk that was taken out is no longer a member that can be missing. */
	for (i = 0; i < nm; i++)
		k += vibefs_le32_get(&mem[i].m_state) != VIBEFS_DEV_REMOVED;
	if (ss->ss_gone != NULL)
		vibefs_os_free(ss->ss_gone, (size_t)ss->ss_ngone *
		    sizeof(*ss->ss_gone));
	ss->ss_gone = NULL;
	ss->ss_ngone = 0;
	if (nm > k) {
		ss->ss_gone = vibefs_os_alloc((size_t)(nm - k) *
		    sizeof(*ss->ss_gone));
		if (ss->ss_gone == NULL)
			return ENOMEM;
		for (i = 0; i < nm; i++)
			if (vibefs_le32_get(&mem[i].m_state) ==
			    VIBEFS_DEV_REMOVED)
				ss->ss_gone[ss->ss_ngone++] =
				    mem[i].m_dev_uuid;
	}
	nm = k;
	nmem = vibefs_os_alloc((size_t)(nm != 0 ? nm : 1) * sizeof(*nmem));
	have = vibefs_os_alloc(nm != 0 ? nm : 1);
	if (nmem == NULL || have == NULL) {
		if (nmem != NULL)
			vibefs_os_free(nmem, (size_t)(nm != 0 ? nm : 1) *
			    sizeof(*nmem));
		if (have != NULL)
			vibefs_os_free(have, nm != 0 ? nm : 1);
		return ENOMEM;
	}
	for (i = 0, k = 0; k < nm; i++)
		if (vibefs_le32_get(&mem[i].m_state) != VIBEFS_DEV_REMOVED)
			nmem[k++] = mem[i];
	memset(have, 0, nm != 0 ? nm : 1);
	if (ss->ss_members != NULL)
		vibefs_os_free(ss->ss_members, (ss->ss_nmembers != 0 ?
		    ss->ss_nmembers : 1) * sizeof(*ss->ss_members));
	if (ss->ss_have != NULL)
		vibefs_os_free(ss->ss_have, ss->ss_nmembers != 0 ?
		    ss->ss_nmembers : 1);
	ss->ss_members = nmem;
	ss->ss_have = have;
	ss->ss_nmembers = nm;
	ss->ss_gen = gen;
	return 0;
}

/* Which member is each present disk, what is wrong with the set. */
static void
scan_set_finish(struct vibefs_scan *sc, unsigned s)
{
	struct vibefs_scan_set *ss = &sc->sc_sets[s];
	struct vibefs_scan_disk *sd;
	unsigned k, first = 1;
	uint32_t i;

	for (k = 0; k < sc->sc_ndisks; k++) {
		sd = &sc->sc_disks[k];
		if (sd->sd_set != s)
			continue;
		/* Removed and not wiped: told apart, and counts for nothing. */
		for (i = 0; i < ss->ss_ngone; i++)
			if (vibefs_uuid_equal(&ss->ss_gone[i],
			    &sd->sd_dev_uuid))
				sd->sd_removed = 1;
		if (sd->sd_removed)
			continue;
		ss->ss_present++;
		if (first) {
			ss->ss_freeze_id = sd->sd_freeze_id;
			name_copy(ss->ss_name, (const uint8_t *)sd->sd_name);
			first = 0;
		} else if (sd->sd_freeze_id != ss->ss_freeze_id)
			ss->ss_flags |= VIBEFS_SCAN_MIXED;
		if (sd->sd_gen != ss->ss_gen)
			ss->ss_flags |= VIBEFS_SCAN_GENDIFF;
		if (sd->sd_freeze_id != 0)
			ss->ss_flags |= VIBEFS_SCAN_FREEZE;
		if (!vibefs_uuid_is_nil(&sd->sd_origin))
			ss->ss_flags |= VIBEFS_SCAN_COPY;
		if (!vibefs_uuid_is_nil(&sd->sd_pending))
			ss->ss_flags |= VIBEFS_SCAN_PENDING;
		if (sd->sd_state != VIBEFS_SB_CLEAN)
			ss->ss_flags |= VIBEFS_SCAN_DIRTY;
		if (sd->sd_lchk[0] != VIBEFS_CHK_OK ||
		    sd->sd_lchk[1] != VIBEFS_CHK_OK ||
		    sd->sd_lerr[0] != 0 || sd->sd_lerr[1] != 0)
			ss->ss_flags |= VIBEFS_SCAN_LABELBAD;
		for (i = 0; i < ss->ss_nmembers; i++)
			if (vibefs_uuid_equal(&ss->ss_members[i].m_dev_uuid,
			    &sd->sd_dev_uuid))
				ss->ss_have[i] = 1;
	}
	for (i = 0; i < ss->ss_nmembers; i++)
		if (!ss->ss_have[i])
			ss->ss_flags |= VIBEFS_SCAN_MISSING;
}

int
vibefs_scan(struct vibefs_dev *const *devs, unsigned ndevs,
    struct vibefs_scan *sc)
{
	struct vibefs_member *mem;
	struct vibefs_fs_disk fd;
	struct vibefs_scan_disk *sd;
	struct vibefs_scan_set *ss;
	uint32_t nm;
	unsigned i, j, k, nd = 0;
	int error = 0;

	memset(sc, 0, sizeof(*sc));
	if (ndevs == 0)
		return 0;
	mem = vibefs_os_alloc(VIBEFS_MEMBERS_MAX * sizeof(*mem));
	sc->sc_disks = vibefs_os_alloc(ndevs * sizeof(*sc->sc_disks));
	sc->sc_sets = vibefs_os_alloc(ndevs * sizeof(*sc->sc_sets));
	if (mem == NULL || sc->sc_disks == NULL || sc->sc_sets == NULL) {
		error = ENOMEM;
		goto fail;
	}
	memset(sc->sc_disks, 0, ndevs * sizeof(*sc->sc_disks));
	memset(sc->sc_sets, 0, ndevs * sizeof(*sc->sc_sets));
	sc->sc_ndisks = ndevs;	/* for vibefs_scan_free from here on */

	for (i = 0; i < ndevs; i++) {
		sd = &sc->sc_disks[i];
		sd->sd_dev = i;
		sd->sd_set = (unsigned)-1;
		error = vibefs_fs_probe_dev(devs[i], &fd, mem, &nm);
		if (error == ENOMEM)
			goto fail;
		if (error != 0) {
			sd->sd_err = error;
			error = 0;
			continue;
		}
		scan_fill(sd, &fd);

		/* The first set of this file system without this disk. */
		for (j = 0; j < sc->sc_nsets; j++)
			if (vibefs_uuid_equal(&sc->sc_sets[j].ss_fs_uuid,
			    &sd->sd_fs_uuid) &&
			    !set_has_dev(sc, j, &sd->sd_dev_uuid))
				break;
		if (j == sc->sc_nsets) {
			sc->sc_sets[j].ss_fs_uuid = sd->sd_fs_uuid;
			sc->sc_nsets++;
		}
		sd->sd_set = j;
		error = scan_set_members(&sc->sc_sets[j], sd->sd_gen, mem, nm);
		if (error != 0)
			goto fail;
		ss = &sc->sc_sets[j];
		ss->ss_gen = sd->sd_gen > ss->ss_gen ? sd->sd_gen : ss->ss_gen;
	}
	for (j = 0; j < sc->sc_nsets; j++) {
		/* ss_gen is the newest; disks of other generations differ. */
		scan_set_finish(sc, j);
		for (k = 0; k < sc->sc_nsets; k++)
			if (k != j && vibefs_uuid_equal(
			    &sc->sc_sets[j].ss_fs_uuid,
			    &sc->sc_sets[k].ss_fs_uuid))
				sc->sc_sets[j].ss_flags |=
				    VIBEFS_SCAN_DUPLICATE;
	}
	vibefs_os_free(mem, VIBEFS_MEMBERS_MAX * sizeof(*mem));
	return 0;
fail:
	if (mem != NULL)
		vibefs_os_free(mem, VIBEFS_MEMBERS_MAX * sizeof(*mem));
	if (sc->sc_disks != NULL && sc->sc_sets != NULL)
		vibefs_scan_free(sc);
	else {
		if (sc->sc_disks != NULL)
			vibefs_os_free(sc->sc_disks,
			    ndevs * sizeof(*sc->sc_disks));
		if (sc->sc_sets != NULL)
			vibefs_os_free(sc->sc_sets,
			    ndevs * sizeof(*sc->sc_sets));
		memset(sc, 0, sizeof(*sc));
	}
	(void)nd;
	return error;
}

/* ------------------------------------------------------------------ */
/* recreate */

struct rdisk {
	struct vibefs_dev *rd_dev;
	struct vibefs_fs_disk rd_fd;
	vibefs_uuid_t	rd_new;		/* its new dev_uuid */
	int		rd_final;	/* its newest label carries the result */
	int		rd_pending;	/* its newest label says "pending" */
	struct vibefs_sb rd_cp[2];	/* each copy of the label, if valid */
	int		rd_ok[2];
};

/*
 * Writes the labels sbs[i] of the selected disks: one copy on all, flush,
 * the other on all, flush, so that one of the two is always whole.
 */
static int
labels_put(struct rdisk *rd, unsigned n, const struct vibefs_sb *sbs,
    const uint8_t *sel, const struct vibefs_member *members, uint32_t nm,
    char *msg, size_t msglen)
{
	unsigned i;
	int round, error;

	for (round = 0; round < 2; round++) {
		for (i = 0; i < n; i++) {
			if (!sel[i])
				continue;
			error = vibefs_fs_label_put(&rd[i].rd_fd, &sbs[i],
			    members, nm);
			if (error != 0) {
				setmsg(msg, msglen, "%s: writing the label "
				    "failed (errno %d)", rd[i].rd_dev->dv_name,
				    error);
				return error;
			}
		}
		for (i = 0; i < n; i++) {
			if (!sel[i])
				continue;
			error = vibefs_dev_flush(rd[i].rd_dev);
			if (error != 0) {
				setmsg(msg, msglen, "%s: flush failed (errno "
				    "%d)", rd[i].rd_dev->dv_name, error);
				return error;
			}
			vibefs_fs_label_flushed(&rd[i].rd_fd);
		}
	}
	return 0;
}

/* The disk of the file system with this index among those given. */
static const struct rdisk *
rd_by_index(const struct rdisk *rd, unsigned n, uint32_t idx)
{
	unsigned k;

	for (k = 0; k < n; k++)
		if (vibefs_le32_get(&rd[k].rd_fd.fd_sb.sb_dev_index) == idx)
			return &rd[k];
	return NULL;
}

static int
recreate_journal(struct vibefs_fs *fs, struct vibefs_journal **jp, char *msg,
    size_t msglen)
{
	int error;

	error = vibefs_journal_open(fs, jp);
	if (error != 0)
		setmsg(msg, msglen, "the journal cannot be opened (errno %d): "
		    "run fsck_vibefs", error);
	return error;
}

/*
 * Before the first write: a journal that step 2 could not replay would
 * leave every label pending, and nothing would mount the disks. Nothing is
 * written here.
 */
static int
recreate_check(struct vibefs_dev *const *devs, unsigned ndevs, int alive,
    char *msg, size_t msglen)
{
	struct vibefs_journal *j;
	struct vibefs_fs *fs;
	int error, pending, busy = 0;

	error = vibefs_fs_open(devs, ndevs, &fs, msg, msglen);
	if (error != 0)
		return error;
	/* A mount that is alive (of another machine: this one claims). */
	if (alive) {
		error = vibefs_fs_in_use(fs, &busy, msg, msglen);
		if (error == 0 && busy)
			error = EBUSY;
		if (error != 0) {
			vibefs_fs_close(fs);
			return error;
		}
	}
	error = recreate_journal(fs, &j, msg, msglen);
	if (error == 0) {
		error = vibefs_journal_pending(j, &pending, NULL, NULL);
		if (error != 0)
			setmsg(msg, msglen, "the journal cannot be read (errno "
			    "%d): run fsck_vibefs", error);
		vibefs_journal_close(j);
	}
	vibefs_fs_close(fs);
	return error;
}

static int
recreate_replay(struct vibefs_fs *fs, char *msg, size_t msglen)
{
	struct vibefs_journal *j;
	uint32_t count;
	int error;

	error = recreate_journal(fs, &j, msg, msglen);
	if (error != 0)
		return error;
	error = vibefs_journal_replay(j, &count);
	vibefs_journal_close(j);
	if (error != 0)
		setmsg(msg, msglen, "the journal cannot be replayed (errno %d)",
		    error);
	return error;
}

/* The device table gets the new dev_uuids, both copies, in order. */
static int
recreate_devs(struct vibefs_dev *const *devs, unsigned ndevs,
    const struct rdisk *rd, uint32_t nm, char *msg, size_t msglen)
{
	struct vibefs_fs *fs;
	struct vibefs_crit_blk cb;
	struct vibefs_sysfile_block *sf;
	const struct rdisk *r;
	uint8_t *buf;
	uint32_t j, e, idx, n;
	int error, changed;

	error = vibefs_fs_open(devs, ndevs, &fs, msg, msglen);
	if (error != 0)
		return error;
	buf = vibefs_os_alloc(VIBEFS_META_SIZE);
	if (buf == NULL) {
		vibefs_fs_close(fs);
		return ENOMEM;
	}
	sf = (struct vibefs_sysfile_block *)(void *)buf;
	/*
	 * A transaction waiting in the journal goes in place first: replayed
	 * later, it could put back an older copy of the table.
	 */
	error = recreate_replay(fs, msg, msglen);
	if (error != 0) {
		vibefs_os_free(buf, VIBEFS_META_SIZE);
		vibefs_fs_close(fs);
		return error;
	}
	n = vibefs_crit_count(fs);
	for (j = 0; j < n && error == 0; j++) {
		if (vibefs_crit_get(fs, j, &cb) != 0 ||
		    cb.cb_kind != VIBEFS_CRIT_K_DEVS)
			continue;
		error = vibefs_fs_read(fs, cb.cb_addr, buf);
		if (error != 0)
			break;
		changed = 0;
		for (e = 0; e < VIBEFS_DEVS_PER_BLOCK; e++) {
			idx = cb.cb_index * VIBEFS_DEVS_PER_BLOCK + e;
			if (idx >= nm)
				break;
			r = rd_by_index(rd, ndevs, idx);
			if (r == NULL || vibefs_uuid_equal(
			    &sf->sf_u.dev[e].d_dev_uuid, &r->rd_new))
				continue;
			sf->sf_u.dev[e].d_dev_uuid = r->rd_new;
			changed = 1;
		}
		/*
		 * Written even when nothing changes: a stop between the two
		 * copies of the block leaves them different, and writing
		 * the original over both mends that.
		 */
		if (changed) {
			vibefs_le64_set(&sf->sf_hdr.h_version,
			    vibefs_le64_get(&sf->sf_hdr.h_version) + 1);
			vibefs_hdr_seal(buf, fs->fs_seed);
		}
		error = vibefs_fs_write(fs, cb.cb_addr, buf);
	}
	if (error != 0)
		setmsg(msg, msglen, "device table: errno %d", error);
	vibefs_os_free(buf, VIBEFS_META_SIZE);
	vibefs_fs_close(fs);
	return error;
}

/* GPT identity: new disk GUID, partition GUID = the new dev_uuid, name. */
static int
recreate_gpt(struct rdisk *r, const char *name, char *msg, size_t msglen)
{
	struct vibefs_dev *dev = r->rd_dev;
	struct vibefs_gpt_info gi, gb;
	struct vibefs_gpt_layout gl;
	vibefs_uuid_t dguid;
	char full[VIBEFS_GPT_NAME_CHARS + 1];
	int error, berr;

	if (!r->rd_fd.fd_gpt)
		return 0;
	error = vibefs_gpt_read(dev, dev->dv_sector, 0, &gi);
	berr = vibefs_gpt_read(dev, dev->dv_sector, 1, &gb);
	if (error == ENOENT || error == EBADMSG || error == ENXIO) {
		/* The primary is damaged (a stop while it was written). */
		gi = gb;
		if (berr == 0)
			error = 0;
		else
			error = berr;
		berr = ENOENT;
	} else if (error == 0 && (berr == ENOENT || berr == EBADMSG ||
	    berr == ENXIO))
		berr = ENOENT;
	if (error != 0 || (berr != 0 && berr != ENOENT)) {
		setmsg(msg, msglen, "%s: GPT cannot be read (errno %d)",
		    dev->dv_name, error != 0 ? error : berr);
		return error != 0 ? error : berr;
	}
	snprintf(full, sizeof(full), "%s%s", VIBEFS_GPT_NAME_PREFIX, name);
	/* Done only when both copies are whole and say the new identity. */
	if (berr == 0 && vibefs_uuid_equal(&gi.gi_part_guid, &r->rd_new) &&
	    strcmp(gi.gi_name, full) == 0 &&
	    vibefs_uuid_equal(&gb.gi_part_guid, &r->rd_new) &&
	    strcmp(gb.gi_name, full) == 0)
		return 0;
	error = vibefs_gpt_layout(dev->dv_size, dev->dv_sector, &gl);
	if (error == 0 && (gl.gl_part_first != gi.gi_part_first ||
	    gl.gl_part_last != gi.gi_part_last || gi.gi_others != 0))
		error = ENOTSUP;
	if (error != 0) {
		setmsg(msg, msglen, "%s: the partition table is not what "
		    "vibefs writes (other partitions, or a layout of its own): "
		    "the GPT identity cannot be changed", dev->dv_name);
		return error;
	}
	vibefs_uuid_generate(&dguid);
	error = vibefs_gpt_write(dev, &gl, &dguid, &r->rd_new, name);
	if (error == 0)
		error = vibefs_dev_flush(dev);
	if (error != 0)
		setmsg(msg, msglen, "%s: writing the GPT failed (errno %d)",
		    dev->dv_name, error);
	return error;
}

/* The state of the labels of the devices given. */
struct rstate {
	vibefs_uuid_t	target;		/* the new fs_uuid */
	int		mixed;		/* some label already has the new identity */
	unsigned	npend;		/* disks whose newest label says pending */
	unsigned	nfinal;		/* disks whose newest label is the result */
	unsigned	best;		/* disk whose label has the member list */
	uint64_t	maxgen;
	int		dirty;
	int		resumed;	/* a recreate was under way */
};

/* Both copies of the label of a disk. */
static int
rd_read_copies(struct rdisk *r, char *msg, size_t msglen)
{
	uint32_t nm;
	uint64_t pos[2];
	int l, error, chk;

	pos[0] = VIBEFS_LABEL_PRIMARY;
	pos[1] = vibefs_label_backup_pos(r->rd_fd.fd_part_blocks);
	for (l = 0; l < 2; l++) {
		error = vibefs_label_read(r->rd_dev, r->rd_fd.fd_part_off,
		    pos[l], &r->rd_cp[l], NULL, &nm, &chk);
		if (error != 0) {
			setmsg(msg, msglen, "%s: reading the label failed "
			    "(errno %d)", r->rd_dev->dv_name, error);
			return error;
		}
		r->rd_ok[l] = chk == VIBEFS_CHK_OK;
	}
	return 0;
}

/*
 * Classifies the labels, every copy of every disk: a fresh recreate, or
 * one to go on with. The identities that may be present are the old one
 * and the new one (the target); the target is told by the pending marks.
 * A disk is final when its newest label has the target, pending when it
 * has the mark; the older copy of a disk may be of a step behind.
 */
static int
recreate_classify(struct rdisk *rd, unsigned ndevs, struct rstate *st,
    char *msg, size_t msglen)
{
	vibefs_uuid_t fsu[2];
	unsigned i, j, nfs = 0;
	int l, have = 0;
	uint64_t g;

	memset(st, 0, sizeof(*st));
	for (i = 0; i < ndevs; i++) {
		const struct vibefs_sb *nb = &rd[i].rd_fd.fd_sb;

		for (j = 0; j < i; j++)
			if (vibefs_uuid_equal(&rd[j].rd_fd.fd_sb.sb_dev_uuid,
			    &nb->sb_dev_uuid)) {
				setmsg(msg, msglen, "%s and %s are the same "
				    "disk (same UUID)", rd[j].rd_dev->dv_name,
				    rd[i].rd_dev->dv_name);
				return EINVAL;
			}
		if (vibefs_le32_get(&nb->sb_state) != VIBEFS_SB_CLEAN)
			st->dirty = 1;
		for (l = 0; l < 2; l++) {
			const struct vibefs_sb *sb = &rd[i].rd_cp[l];

			if (!rd[i].rd_ok[l])
				continue;
			g = vibefs_le64_get(&sb->sb_hdr.h_version);
			if (g > st->maxgen)
				st->maxgen = g;
			for (j = 0; j < nfs; j++)
				if (vibefs_uuid_equal(&fsu[j], &sb->sb_fs_uuid))
					break;
			if (j == nfs) {
				if (nfs == 2) {
					setmsg(msg, msglen, "the devices are not "
					    "one file system");
					return EINVAL;
				}
				fsu[nfs++] = sb->sb_fs_uuid;
			}
			if (vibefs_uuid_is_nil(&sb->sb_pending_fs_uuid))
				continue;
			if (have && !vibefs_uuid_equal(&st->target,
			    &sb->sb_pending_fs_uuid)) {
				setmsg(msg, msglen, "%s: another recreate was "
				    "under way on it", rd[i].rd_dev->dv_name);
				return EINVAL;
			}
			st->target = sb->sb_pending_fs_uuid;
			have = 1;
		}
	}
	st->resumed = have;
	if (!have) {
		if (nfs != 1) {
			setmsg(msg, msglen, "the devices are not one file "
			    "system");
			return EINVAL;
		}
		vibefs_uuid_generate(&st->target);
		return 0;
	}
	/* Under way: the labels are the old identity or the target. */
	for (i = 0; i < nfs; i++)
		if (vibefs_uuid_equal(&fsu[i], &st->target))
			st->mixed = 1;
	if (nfs == 2 && !st->mixed) {
		setmsg(msg, msglen, "the labels do not make one recreate");
		return EINVAL;
	}
	for (i = 0; i < ndevs; i++) {
		const struct vibefs_sb *sb = &rd[i].rd_fd.fd_sb;

		if (vibefs_uuid_equal(&sb->sb_fs_uuid, &st->target)) {
			rd[i].rd_final = 1;
			if (!vibefs_uuid_is_nil(&sb->sb_pending_fs_uuid)) {
				setmsg(msg, msglen, "the labels do not make "
				    "one recreate");
				return EINVAL;
			}
			if (st->nfinal == 0 || vibefs_le64_get(
			    &sb->sb_hdr.h_version) > vibefs_le64_get(
			    &rd[st->best].rd_fd.fd_sb.sb_hdr.h_version))
				st->best = i;
			st->nfinal++;
		} else if (vibefs_uuid_equal(&sb->sb_pending_fs_uuid,
		    &st->target)) {
			rd[i].rd_pending = 1;
			st->npend++;
		} else if (st->mixed) {
			setmsg(msg, msglen, "the labels do not make one "
			    "recreate");
			return EINVAL;
		}
	}
	if (st->nfinal == 0) {
		/* Not mixed in the newest labels: the member list is any. */
		for (i = 0; i < ndevs; i++)
			if (vibefs_le64_get(&rd[i].rd_fd.fd_sb.sb_hdr.
			    h_version) > vibefs_le64_get(&rd[st->best].rd_fd.
			    fd_sb.sb_hdr.h_version))
				st->best = i;
	}
	return 0;
}

int
vibefs_recreate(struct vibefs_dev *const *devs, unsigned ndevs,
    const struct vibefs_recreate_args *a, struct vibefs_recreate_result *res,
    char *msg, size_t msglen)
{
	struct rdisk *rd = NULL;
	struct vibefs_sb *sbs = NULL, ref;
	struct vibefs_member *mem = NULL, *newm = NULL;
	uint8_t *sel = NULL;
	struct rstate st;
	struct vibefs_timespec now;
	vibefs_uuid_t old_fs;
	char name[VIBEFS_FS_NAME_FIELD + 1];
	uint64_t gen, old_freeze;
	uint32_t nm = 0, idx, nact;
	unsigned i, j;
	int error, resumed;
	int dry = a != NULL && (a->ra_flags & VIBEFS_RECREATE_DRYRUN) != 0;
	int force = a != NULL && (a->ra_flags & VIBEFS_RECREATE_FORCE) != 0;

	if (ndevs == 0) {
		setmsg(msg, msglen, "no devices");
		return EINVAL;
	}
	rd = vibefs_os_alloc(ndevs * sizeof(*rd));
	sbs = vibefs_os_alloc(ndevs * sizeof(*sbs));
	sel = vibefs_os_alloc(ndevs);
	mem = vibefs_os_alloc(VIBEFS_MEMBERS_MAX * sizeof(*mem));
	newm = vibefs_os_alloc(VIBEFS_MEMBERS_MAX * sizeof(*newm));
	if (rd == NULL || sbs == NULL || sel == NULL || mem == NULL ||
	    newm == NULL) {
		error = ENOMEM;
		setmsg(msg, msglen, "out of memory");
		goto out;
	}
	memset(rd, 0, ndevs * sizeof(*rd));
	if (res != NULL)
		memset(res, 0, sizeof(*res));

	for (i = 0; i < ndevs; i++) {
		rd[i].rd_dev = devs[i];
		error = vibefs_fs_probe_dev(devs[i], &rd[i].rd_fd, NULL, &nm);
		if (error != 0) {
			setmsg(msg, msglen, "%s: no usable label (errno %d)",
			    devs[i]->dv_name, error);
			goto out;
		}
		error = rd_read_copies(&rd[i], msg, msglen);
		if (error != 0)
			goto out;
	}
	error = recreate_classify(rd, ndevs, &st, msg, msglen);
	if (error != 0)
		goto out;
	resumed = st.resumed;

	/* The member list of the best label, the old identity, the name. */
	error = vibefs_fs_probe_dev(devs[st.best], &rd[st.best].rd_fd, mem,
	    &nm);
	if (error != 0) {
		setmsg(msg, msglen, "%s: cannot read the label (errno %d)",
		    devs[st.best]->dv_name, error);
		goto out;
	}
	ref = rd[st.best].rd_fd.fd_sb;
	error = vibefs_sb_writable(&ref, msg, msglen);
	if (error != 0)
		goto out;
	if (!(vibefs_le64_get(&ref.sb_incompat) & VIBEFS_INCOMPAT_LOG)) {
		setmsg(msg, msglen, "no journal: made by an older version");
		error = ENOTSUP;
		goto out;
	}
	if (st.mixed) {
		name_copy(name, ref.sb_name);
		old_fs = ref.sb_origin_fs_uuid;
		old_freeze = vibefs_le64_get(&ref.sb_origin_freeze_id);
	} else {
		old_fs = ref.sb_fs_uuid;
		old_freeze = vibefs_le64_get(&ref.sb_freeze_id);
		if (st.npend != 0)
			name_copy(name, ref.sb_pending_name);
		else if (a != NULL && a->ra_name != NULL)
			snprintf(name, sizeof(name), "%s", a->ra_name);
		else
			name_copy(name, ref.sb_name);
	}
	if (vibefs_mkfs_check_name(name) != 0) {
		setmsg(msg, msglen, "invalid name: 1 to %d characters from "
		    "A-Z a-z 0-9 . _ -", VIBEFS_FS_NAME_MAX);
		error = EINVAL;
		goto out;
	}
	nact = 0;
	for (i = 0; i < nm; i++)
		nact += vibefs_le32_get(&mem[i].m_state) != VIBEFS_DEV_REMOVED;
	for (i = 0; i < ndevs; i++) {
		idx = vibefs_le32_get(&rd[i].rd_fd.fd_sb.sb_dev_index);
		if (idx < nm && vibefs_le32_get(&mem[idx].m_state) ==
		    VIBEFS_DEV_REMOVED) {
			setmsg(msg, msglen, "%s was removed from the file "
			    "system: leave it out", devs[i]->dv_name);
			error = EINVAL;
			goto out;
		}
	}
	if (ndevs != nact) {
		setmsg(msg, msglen, ndevs < nact ? "%u disks given, the file "
		    "system has %u: every disk of the copy is needed" :
		    "%u disks given, the file system has only %u", ndevs,
		    nact);
		error = ndevs < nact ? ENXIO : EINVAL;
		goto out;
	}
	if (st.dirty && !force && !resumed) {
		setmsg(msg, msglen, "the file system was not unmounted "
		    "cleanly (or is mounted): refusing; force it only if the "
		    "copy is a crash-consistent snapshot");
		error = EBUSY;
		goto out;
	}

	/* New dev_uuids: the pending ones, or fresh; every disk checked. */
	for (i = 0; i < ndevs; i++) {
		const struct vibefs_sb *sb = &rd[i].rd_fd.fd_sb;

		idx = vibefs_le32_get(&sb->sb_dev_index);
		for (j = 0; j < i; j++)
			if (vibefs_le32_get(&rd[j].rd_fd.fd_sb.sb_dev_index) ==
			    idx) {
				setmsg(msg, msglen, "%s and %s are both disk "
				    "%u", devs[j]->dv_name, devs[i]->dv_name,
				    idx);
				error = EINVAL;
				goto out;
			}
		if (rd[i].rd_final)
			rd[i].rd_new = sb->sb_dev_uuid;
		else if (rd[i].rd_pending)
			rd[i].rd_new = sb->sb_pending_dev_uuid;
		else
			vibefs_uuid_generate(&rd[i].rd_new);
		/*
		 * The disk must be the member idx of the list: its own UUID
		 * in the list before the change, the new one after it.
		 */
		if (idx >= nm || !vibefs_uuid_equal(&mem[idx].m_dev_uuid,
		    st.mixed ? &rd[i].rd_new : &sb->sb_dev_uuid)) {
			setmsg(msg, msglen, "%s: not the disk %u of the file "
			    "system", devs[i]->dv_name, idx);
			error = EINVAL;
			goto out;
		}
	}
	/*
	 * Mixed: the journal was replayed before the first final label, and
	 * the disks do not open as one file system until the last one.
	 */
	if (!st.mixed) {
		/*
		 * A read-write mount leaves the labels dirty, or, frozen,
		 * with a freeze mark: only then is the heartbeat looked at.
		 */
		int alive = st.dirty;

		for (i = 0; i < ndevs; i++)
			alive |= vibefs_le64_get(&rd[i].rd_fd.fd_sb.
			    sb_freeze_id) != 0;
		error = recreate_check(devs, ndevs, alive, msg, msglen);
		if (error != 0)
			goto out;
	}
	if (res != NULL) {
		res->rr_fs_uuid = st.target;
		res->rr_old_uuid = old_fs;
		res->rr_resumed = resumed;
		res->rr_ndisks = ndevs;
	}
	if (dry) {
		error = 0;
		goto out;
	}
	vibefs_os_realtime(&now);

	/* Step 1: the pending identity in the label of every disk. */
	if (!st.mixed && st.npend != ndevs) {
		gen = st.maxgen + 1;
		memset(sel, 0, ndevs);
		for (i = 0; i < ndevs; i++) {
			if (rd[i].rd_pending)
				continue;
			sbs[i] = rd[i].rd_fd.fd_sb;
			vibefs_le64_set(&sbs[i].sb_hdr.h_version, gen);
			sbs[i].sb_pending_fs_uuid = st.target;
			memset(sbs[i].sb_pending_name, 0,
			    sizeof(sbs[i].sb_pending_name));
			memcpy(sbs[i].sb_pending_name, name, strlen(name));
			sbs[i].sb_pending_dev_uuid = rd[i].rd_new;
			sel[i] = 1;
		}
		error = labels_put(rd, ndevs, sbs, sel, mem, nm, msg, msglen);
		if (error != 0)
			goto out;
		for (i = 0; i < ndevs; i++)
			if (sel[i]) {
				rd[i].rd_fd.fd_sb = sbs[i];
				rd[i].rd_pending = 1;
			}
		st.maxgen = gen;
	}

	/* Steps 2 and 3: device table, GPT identities. */
	if (!st.mixed) {
		error = recreate_devs(devs, ndevs, rd, nm, msg, msglen);
		if (error != 0)
			goto out;
		for (i = 0; i < ndevs; i++) {
			error = recreate_gpt(&rd[i], name, msg, msglen);
			if (error != 0)
				goto out;
		}
	}

	/* Step 4: the final labels. */
	for (i = 0; i < nm; i++) {
		newm[i] = mem[i];
		if (!st.mixed && rd_by_index(rd, ndevs, i) != NULL)
			newm[i].m_dev_uuid = rd_by_index(rd, ndevs, i)->rd_new;
	}
	gen = st.mixed ? vibefs_le64_get(&ref.sb_hdr.h_version) :
	    st.maxgen + 1;
	memset(sel, 0, ndevs);
	for (i = 0; i < ndevs; i++) {
		struct vibefs_sb *s = &sbs[i];

		*s = rd[i].rd_fd.fd_sb;
		sel[i] = 1;
		if (rd[i].rd_final)
			continue;	/* written again, to mend the other copy */
		if (st.mixed) {
			/*
			 * The others are final already: this one gets what is
			 * the same on every disk from them, to the byte (the
			 * check compares it), and its own part from its label.
			 */
			memcpy(s, &ref, SB_DISK_PART);
			memcpy((uint8_t *)s + SB_DISK_PART,
			    (const uint8_t *)&rd[i].rd_fd.fd_sb + SB_DISK_PART,
			    sizeof(*s) - SB_DISK_PART);
			s->sb_dev_uuid = rd[i].rd_new;
			memset(&s->sb_pending_dev_uuid, 0,
			    sizeof(s->sb_pending_dev_uuid));
			memset(&s->sb_last_host, 0, sizeof(s->sb_last_host));
			memset(s->sb_last_hostname, 0, sizeof(s->sb_last_hostname));
			continue;
		}
		vibefs_le64_set(&s->sb_hdr.h_version, gen);
		s->sb_fs_uuid = st.target;
		memset(s->sb_name, 0, sizeof(s->sb_name));
		memcpy(s->sb_name, name, strlen(name));
		memset(&s->sb_pending_fs_uuid, 0,
		    sizeof(s->sb_pending_fs_uuid));
		memset(s->sb_pending_name, 0, sizeof(s->sb_pending_name));
		memset(&s->sb_pending_dev_uuid, 0,
		    sizeof(s->sb_pending_dev_uuid));
		vibefs_le64_set(&s->sb_freeze_id, 0);
		memset(&s->sb_freeze_time, 0, sizeof(s->sb_freeze_time));
		memset(&s->sb_freeze_host, 0, sizeof(s->sb_freeze_host));
		memset(s->sb_freeze_text, 0, sizeof(s->sb_freeze_text));
		s->sb_origin_fs_uuid = old_fs;
		vibefs_le64_set(&s->sb_origin_freeze_id, old_freeze);
		vibefs_time16_set(&s->sb_origin_time, &now);
		s->sb_dev_uuid = rd[i].rd_new;
		memset(&s->sb_last_host, 0, sizeof(s->sb_last_host));
		memset(s->sb_last_hostname, 0, sizeof(s->sb_last_hostname));
		vibefs_time16_set(&s->sb_write_time, &now);
	}
	error = labels_put(rd, ndevs, sbs, sel, newm, nm, msg, msglen);
out:
	if (rd != NULL)
		vibefs_os_free(rd, ndevs * sizeof(*rd));
	if (sbs != NULL)
		vibefs_os_free(sbs, ndevs * sizeof(*sbs));
	if (sel != NULL)
		vibefs_os_free(sel, ndevs);
	if (mem != NULL)
		vibefs_os_free(mem, VIBEFS_MEMBERS_MAX * sizeof(*mem));
	if (newm != NULL)
		vibefs_os_free(newm, VIBEFS_MEMBERS_MAX * sizeof(*newm));
	return error;
}

#endif /* !VIBEFS_KERNEL */

/* ------------------------------------------------------------------ */
/* grow */

/* A region to create. */
struct gnew {
	uint32_t	gn_dev;
	uint64_t	gn_pos;		/* physical, 4 KiB blocks */
	uint32_t	gn_size;
	uint32_t	gn_number;	/* the lowest that is free */
};

struct gdisk {
	struct vibefs_dev *gd_dev;
	int		gd_new;		/* the file system does not have it yet */
	int		gd_grown;	/* the partition gets bigger */
	int		gd_gpt;		/* the GPT must be written */
	int		gd_ext;		/* its last region gets bigger */
	uint32_t	gd_ext_reg;
	uint32_t	gd_ext_size;	/* new size, 4 KiB blocks */
	/*
	 * The extent that the region map of the disk gets: all of it for a
	 * new disk, more for a disk that grew past what its map holds.
	 */
	uint32_t	gd_nmap;	/* blocks of each copy; 0: none */
	uint64_t	gd_map_a, gd_map_b;
	uint32_t	gd_first;	/* new disks: index in p_reg */
	struct vibefs_gpt_layout gd_gl;
	uint64_t	gd_part_off;	/* bytes; new */
	uint64_t	gd_part_blocks;	/* new */
	uint64_t	gd_old_blocks;	/* what the labels say */
	uint64_t	gd_zoff[2];	/* stale bytes to zero: device offsets */
	uint64_t	gd_zlen[2];
	vibefs_uuid_t	gd_dev_uuid;	/* new disks */
	vibefs_uuid_t	gd_disk_guid;	/* GPT, kept for grown disks */
	vibefs_uuid_t	gd_part_guid;
};

struct gplan {
	struct vibefs_dev **p_new;	/* the devices that are new */
	unsigned	p_nnew;
	struct gdisk	*p_disk;	/* nd_new entries, by disk index */
	uint32_t	*p_idx;		/* disk index of p_new[k] */
	struct gnew	*p_reg;		/* regions to add */
	uint32_t	p_reg_alloc;	/* entries of p_reg */
	uint32_t	p_nd_old, p_nd_new;
	uint32_t	p_nr_old, p_nr_new;	/* regions added: p_nr_new */
	uint32_t	p_nr;		/* entries of the map after */
	uint32_t	p_cap;		/* numbers that are free */
	int		p_capped;
	int		p_move;		/* the second copy moves */
	uint32_t	p_strip_reg;	/* index in p_reg of its new home */
	uint64_t	p_strip_pos;	/* physical, on that region's disk */
	uint64_t	p_blocks_added;
};

static int
zero_range(struct vibefs_dev *dev, uint64_t off, uint64_t len)
{
	static const uint8_t zero[VIBEFS_META_SIZE];
	uint64_t n;
	int error = 0;

	while (len > 0 && error == 0) {
		n = len < sizeof(zero) ? len : sizeof(zero);
		error = vibefs_dev_write(dev, off, zero, (size_t)n);
		off += n;
		len -= n;
	}
	return error;
}

/* All zero in the first and last MiB (or the whole device if smaller)? */
static int
dev_blank(struct vibefs_dev *dev, int *blank)
{
	uint8_t *buf;
	uint64_t off, end, n;
	uint64_t span = VIBEFS_PART_START_BYTES;
	unsigned pass;
	size_t i;
	int error = 0;

	*blank = 1;
	buf = vibefs_os_alloc(VIBEFS_META_SIZE);
	if (buf == NULL)
		return ENOMEM;
	for (pass = 0; pass < 2 && error == 0 && *blank; pass++) {
		if (dev->dv_size <= 2 * span && pass == 1)
			break;
		off = pass == 0 ? 0 : dev->dv_size - span;
		end = pass == 0 ? (span < dev->dv_size ? span : dev->dv_size) :
		    dev->dv_size;
		for (; off < end && error == 0 && *blank; off += n) {
			n = end - off < VIBEFS_META_SIZE ? end - off :
			    VIBEFS_META_SIZE;
			error = vibefs_dev_read(dev, off, buf, (size_t)n);
			for (i = 0; error == 0 && i < n; i++)
				if (buf[i] != 0) {
					*blank = 0;
					break;
				}
		}
	}
	vibefs_os_free(buf, VIBEFS_META_SIZE);
	return error;
}

/* Is the block one of a region map of the file system with this stamp? */
static int
map_block_of(const uint8_t *b, const vibefs_uuid_t *meta)
{
	const struct vibefs_hdr *h = (const struct vibefs_hdr *)(const void *)b;

	return vibefs_le32_get(&h->h_magic) == VIBEFS_MAGIC_SYSFILE &&
	    vibefs_le16_get(&h->h_type) == VIBEFS_T_REGION_MAP &&
	    vibefs_uuid_equal(&h->h_fs_id, meta);
}

/* Is [off, off + len) of the device all zero, or nothing of anyone else? */
static int
range_zero(struct vibefs_dev *dev, uint8_t *buf, uint64_t off, uint64_t len,
    const vibefs_uuid_t *meta, int *zero)
{
	uint64_t n, at;
	size_t i;
	int error;

	for (; len > 0; off += n, len -= n) {
		n = len < VIBEFS_META_SIZE ? len : VIBEFS_META_SIZE;
		error = vibefs_dev_read(dev, off, buf, (size_t)n);
		if (error != 0)
			return error;
		for (i = 0; i < n && buf[i] == 0; i++)
			;
		if (i == n)
			continue;
		/*
		 * The second copy of a region map that an interrupted grow of
		 * ours made: near the end of a disk of one region.
		 */
		at = (off + i) / VIBEFS_META_SIZE * VIBEFS_META_SIZE;
		error = vibefs_dev_read(dev, at, buf, VIBEFS_META_SIZE);
		if (error != 0)
			return error;
		if (!map_block_of(buf, meta)) {
			*zero = 0;
			return 0;
		}
		/* On from the block after it. */
		n = at + VIBEFS_META_SIZE - off;
		if (n > len)
			n = len;
	}
	return 0;
}

/* Is the sector the protective MBR vibefs_gpt_write makes (or zero)? */
static int
mbr_ours(const uint8_t *s, uint32_t sector)
{
	const struct vibefs_mbr *mbr = (const struct vibefs_mbr *)(const void *)s;
	uint32_t i;

	for (i = 0; i < sector; i++)
		if (s[i] != 0)
			break;
	if (i == sector)
		return 1;
	if (mbr->mbr_sig[0] != 0x55 || mbr->mbr_sig[1] != 0xaa ||
	    mbr->mbr_part[0].mp_type != VIBEFS_MBR_TYPE_GPT)
		return 0;
	for (i = 0; i < sizeof(mbr->mbr_boot); i++)
		if (mbr->mbr_boot[i] != 0)
			return 0;
	for (i = 1; i < 4; i++) {
		const uint8_t *p = (const uint8_t *)&mbr->mbr_part[i];
		size_t j;

		for (j = 0; j < sizeof(mbr->mbr_part[i]); j++)
			if (p[j] != 0)
				return 0;
	}
	return vibefs_le32_get(&mbr->mbr_disk_sig) == 0 &&
	    vibefs_le16_get(&mbr->mbr_reserved) == 0;
}

/*
 * Does the device hold nothing but what an interrupted grow of the file
 * system called name leaves on a new disk? The first and last MiB are zero
 * except for the places of the protective MBR and of the two GPTs; those
 * hold zeros, or the pieces vibefs_gpt_write makes for this file system (it
 * writes backup entries, backup header, primary entries, primary header and
 * the MBR, so a stop leaves any prefix of that). Anything else, a partition
 * table of someone else in particular, makes the answer no.
 */
static int
dev_leftover(struct vibefs_dev *dev, const char *name,
    const vibefs_uuid_t *meta, int *ours)
{
	struct vibefs_gpt_layout gl;
	struct vibefs_gpt_info gi;
	char full[VIBEFS_FS_NAME_FIELD + sizeof(VIBEFS_GPT_NAME_PREFIX) + 1];
	uint8_t *buf = NULL, *ent = NULL;
	uint64_t es, last, span = VIBEFS_PART_START_BYTES, lo, bstart, pend;
	uint32_t sector = dev->dv_sector;
	unsigned c;
	size_t k;
	int error = 0, zero = 1;

	*ours = 0;
	if (vibefs_gpt_layout(dev->dv_size, sector, &gl) != 0)
		return 0;
	es = gl.gl_entry_sectors;
	last = gl.gl_sectors - 1;
	pend = (2 + es) * sector;
	bstart = (last - es) * sector;
	snprintf(full, sizeof(full), "%s%s", VIBEFS_GPT_NAME_PREFIX, name);
	buf = vibefs_os_alloc(VIBEFS_META_SIZE);
	ent = vibefs_os_alloc(VIBEFS_GPT_ENTRIES_BYTES);
	if (buf == NULL || ent == NULL) {
		error = ENOMEM;
		goto out;
	}
	/* Zeros everywhere else in the first and last MiB. */
	lo = dev->dv_size > span ? dev->dv_size - span : 0;
	if (lo < pend)
		lo = pend;
	if (span > pend)
		error = range_zero(dev, buf, pend, span - pend, meta, &zero);
	if (error == 0 && zero && bstart > lo)
		error = range_zero(dev, buf, lo, bstart - lo, meta, &zero);
	if (error == 0 && zero && dev->dv_size > (last + 1) * sector)
		error = range_zero(dev, buf, (last + 1) * sector,
		    dev->dv_size - (last + 1) * sector, meta, &zero);
	if (error != 0 || !zero)
		goto out;
	/* The protective MBR. */
	error = vibefs_dev_read(dev, 0, buf, sector);
	if (error != 0 || !mbr_ours(buf, sector))
		goto out;
	for (c = 0; c < 2; c++) {
		/* Entries, then the header, of the primary and the backup. */
		error = vibefs_dev_read(dev, c == 0 ? 2ull * sector : bstart,
		    ent, VIBEFS_GPT_ENTRIES_BYTES);
		if (error != 0)
			goto out;
		for (k = 0; k < VIBEFS_GPT_ENTRIES_BYTES && ent[k] == 0; k++)
			;
		if (k != VIBEFS_GPT_ENTRIES_BYTES &&
		    !vibefs_gpt_entries_match(ent, &gl, name))
			goto out;
		error = vibefs_dev_read(dev, c == 0 ? sector : last * sector,
		    buf, sector);
		if (error != 0)
			goto out;
		for (k = 0; k < sector && buf[k] == 0; k++)
			;
		if (k == sector)
			continue;
		error = vibefs_gpt_read(dev, sector, c, &gi);
		if (error != 0) {
			error = error == ENOENT || error == EBADMSG ||
			    error == ENXIO ? 0 : error;
			goto out;
		}
		if (gi.gi_others != 0 || strcmp(gi.gi_name, full) != 0 ||
		    gi.gi_part_first != gl.gl_part_first ||
		    gi.gi_part_last != gl.gl_part_last)
			goto out;
	}
	*ours = 1;
out:
	if (buf != NULL)
		vibefs_os_free(buf, VIBEFS_META_SIZE);
	if (ent != NULL)
		vibefs_os_free(ent, VIBEFS_GPT_ENTRIES_BYTES);
	return error;
}

static int
clear_new(struct vibefs_dev *dev)
{
	uint8_t *z = vibefs_os_alloc(VIBEFS_LABEL_SIZE);
	int error;

	if (z == NULL)
		return ENOMEM;
	memset(z, 0, VIBEFS_LABEL_SIZE);
	error = vibefs_mkfs_clear(dev, z);
	vibefs_os_free(z, VIBEFS_LABEL_SIZE);
	return error;
}

static int	gpt_only_ours(struct vibefs_dev *, const vibefs_uuid_t *);
static int	labels_ours(struct vibefs_dev *, uint64_t, uint64_t,
		    const vibefs_uuid_t *, int *);

/*
 * Is this label what a removal left behind? Not a frozen copy, nor one of
 * a recreate under way, nor as new as the file system itself: any of those
 * may still be wanted.
 */
static int
stale_label(const struct vibefs_fs *fs, const struct vibefs_fs_disk *fd)
{
	return vibefs_le64_get(&fd->fd_sb.sb_freeze_id) == 0 &&
	    vibefs_uuid_is_nil(&fd->fd_sb.sb_pending_dev_uuid) &&
	    vibefs_le64_get(&fd->fd_sb.sb_hdr.h_version) <
	    vibefs_le64_get(&fs->fs_sb.sb_hdr.h_version);
}

/* May this device become a new disk of fs? */
static int
new_disk_check_1(struct vibefs_fs *fs, struct vibefs_dev *dev, int force,
    struct vibefs_fs_disk *fd, char *msg, size_t msglen)
{
	uint32_t nm, i;
	char name[VIBEFS_FS_NAME_FIELD + 1];
	int error, found = 0, blank = 1, ours = 0, left = 0, perr;

	error = vibefs_mkfs_probe(dev, &found);
	if (error != 0) {
		setmsg(msg, msglen, "%s: cannot be read (errno %d)",
		    dev->dv_name, error);
		return error;
	}
	perr = vibefs_fs_probe_dev(dev, fd, NULL, &nm);
	if (perr == 0 && vibefs_uuid_equal(&fd->fd_sb.sb_fs_uuid,
	    &fs->fs_sb.sb_fs_uuid)) {
		/* A grow that stopped halfway: the disk is ours, go on. */
		ours = 1;
		for (i = 0; i < fs->fs_ndisks; i++) {
			if (!vibefs_uuid_equal(&fs->fs_members[i].m_dev_uuid,
			    &fd->fd_sb.sb_dev_uuid))
				continue;
			if (vibefs_le32_get(&fs->fs_members[i].m_state) !=
			    VIBEFS_DEV_REMOVED) {
				setmsg(msg, msglen, "%s is already disk %u of "
				    "this file system", dev->dv_name, i);
				return EEXIST;
			}
			/*
			 * Removed and not wiped, perhaps with only one of its
			 * labels left: ours to take again, unless something
			 * else was put on it since.
			 */
			int inside = 0;

			error = vibefs_mkfs_probe_part(dev, fd->fd_part_off,
			    fd->fd_part_blocks * VIBEFS_META_SIZE, &inside);
			if (error == 0)
				error = labels_ours(dev, fd->fd_part_off,
				    fd->fd_part_blocks, &fd->fd_sb.sb_dev_uuid,
				    &inside);
			if (error != 0) {
				setmsg(msg, msglen, "%s: cannot be read "
				    "(errno %d)", dev->dv_name, error);
				return error;
			}
			ours = stale_label(fs, fd) &&
			    ((found | inside) & VIBEFS_PROBE_OTHER) == 0 &&
			    ((found & VIBEFS_PROBE_GPT) == 0 ||
			    gpt_only_ours(dev, &fd->fd_sb.sb_dev_uuid));
		}
	} else if (perr == ENOMEM)
		return ENOMEM;
	if (!ours) {
		error = dev_blank(dev, &blank);
		if (error != 0) {
			setmsg(msg, msglen, "%s: cannot be read (errno %d)",
			    dev->dv_name, error);
			return error;
		}
		if (!blank && perr != 0 && (found & VIBEFS_PROBE_LABEL) == 0) {
			/* Maybe what an interrupted grow of ours left. */
			name_copy(name, fs->fs_sb.sb_name);
			error = dev_leftover(dev, name,
			    &fs->fs_sb.sb_hdr.h_fs_id, &left);
			if (error != 0) {
				setmsg(msg, msglen, "%s: cannot be read (errno "
				    "%d)", dev->dv_name, error);
				return error;
			}
		}
		if (!force && !left && (found != 0 || perr == 0 || !blank)) {
			setmsg(msg, msglen, "%s is not blank (%s): refusing "
			    "to overwrite it; use force if its contents are "
			    "to be lost", dev->dv_name, perr == 0 ?
			    "it holds a Vibe FS label of another file system" :
			    (found & (VIBEFS_PROBE_GPT | VIBEFS_PROBE_MBR)) ?
			    "it has a partition table" :
			    (found & VIBEFS_PROBE_OTHER) ?
			    "it holds another file system" : (found != 0) ?
			    "it has a Vibe FS label" : "it holds data");
			return EEXIST;
		}
	}
	return 0;
}

static int
new_disk_check(struct vibefs_fs *fs, struct vibefs_dev *dev, int force,
    char *msg, size_t msglen)
{
	/* The label is a block: not on the stack of the kernel. */
	struct vibefs_fs_disk *fd = vibefs_os_alloc(sizeof(*fd));
	int error;

	if (fd == NULL)
		return ENOMEM;
	error = new_disk_check_1(fs, dev, force, fd, msg, msglen);
	vibefs_os_free(fd, sizeof(*fd));
	return error;
}

/* Appends one region to the plan. */
static int
plan_add(struct gplan *p, uint32_t d, uint64_t pos, uint32_t size)
{
	if (p->p_nr_new == p->p_reg_alloc) {
		uint32_t n = p->p_reg_alloc != 0 ? 2 * p->p_reg_alloc : 64;
		struct gnew *t = vibefs_os_alloc((size_t)n * sizeof(*t));

		if (t == NULL)
			return ENOMEM;
		if (p->p_reg != NULL) {
			memcpy(t, p->p_reg, (size_t)p->p_nr_new * sizeof(*t));
			vibefs_os_free(p->p_reg, (size_t)p->p_reg_alloc *
			    sizeof(*p->p_reg));
		}
		p->p_reg = t;
		p->p_reg_alloc = n;
	}
	p->p_reg[p->p_nr_new].gn_dev = d;
	p->p_reg[p->p_nr_new].gn_pos = pos;
	p->p_reg[p->p_nr_new].gn_size = size;
	p->p_reg[p->p_nr_new].gn_number = 0;
	p->p_nr_new++;
	p->p_blocks_added += size;
	return 0;
}

/*
 * Appends the regions that fit between start and end on disk d, at most max
 * of them.
 */
static int
carve(struct gplan *p, const struct vibefs_fs *fs, uint32_t d, uint64_t start,
    uint64_t end, uint32_t max)
{
	uint32_t full = fs->fs_full, dpb = fs->fs_dpb;
	uint32_t align = dpb > 256 ? dpb : 256;
	uint32_t nbm = vibefs_bitmap_blocks(full), size;
	uint64_t need = (uint64_t)DIV_UP(1 + nbm, dpb) * dpb +
	    (uint64_t)VIBEFS_REGION_MIN_DATA_BLOCKS * dpb, avail;
	int error;

	start = DIV_UP(start, align) * align;
	while (start < end) {
		avail = end - start;
		size = avail >= full ? full : (uint32_t)(avail / dpb * dpb);
		if (size < need)
			break;
		if (p->p_nr_new >= p->p_cap || max == 0) {
			p->p_capped = 1;
			break;
		}
		error = plan_add(p, d, start, size);
		if (error != 0)
			return error;
		max--;
		start += size;
	}
	return 0;
}

/* The label part of a disk with the extent that the plan adds to its map. */
static int
plan_map_label(struct vibefs_sb *sb, const struct gdisk *g)
{
	if (g->gd_new) {
		vibefs_le32_set(&sb->sb_map_next, 0);
		memset(sb->sb_map_ext, 0, sizeof(sb->sb_map_ext));
	}
	return vibefs_dmap_add_extent(sb, g->gd_map_a, g->gd_map_b,
	    g->gd_nmap);
}

/* The region (and its start on the disk) that holds block pos of disk dev. */
static int
region_of(const struct vibefs_fs *fs, uint32_t dev, uint64_t pos,
    uint32_t *region, uint32_t *block)
{
	uint32_t r;

	for (r = 0; r < fs->fs_nregions; r++) {
		const struct vibefs_rmap_entry *e = &fs->fs_rmap[r];
		uint64_t rpos = vibefs_le64_get(&e->rm_pos);

		if ((e->rm_state != VIBEFS_REGION_ACTIVE &&
		    e->rm_state != VIBEFS_REGION_DRAINING) ||
		    vibefs_le32_get(&e->rm_dev) != dev || pos < rpos ||
		    pos - rpos >= vibefs_le32_get(&e->rm_size))
			continue;
		*region = r;
		*block = (uint32_t)(pos - rpos);
		return 0;
	}
	return ENOENT;
}

/* Plans a disk that exists: did its device grow? */
static int
plan_existing(struct gplan *p, struct vibefs_fs *fs, uint32_t d, char *msg,
    size_t msglen)
{
	struct gdisk *g = &p->p_disk[d];
	const struct vibefs_fs_disk *fd = &fs->fs_disks[d];
	struct vibefs_dev *dev = fd->fd_dev;
	struct vibefs_gpt_info gi, gb;
	struct vibefs_gpt_layout gl, ogl;
	uint64_t target, e_old = 0, e, old_last, newtail, oldtail, oldend;
	uint64_t lim, more, end;
	uint32_t r, i, k, live = 0, room, cap, nb;
	int error, already, berr;

	g->gd_dev = dev;
	g->gd_part_off = fd->fd_part_off;
	g->gd_part_blocks = fd->fd_part_blocks;
	g->gd_old_blocks = vibefs_le64_get(&fs->fs_members[d].m_size);
	/* The label says where the disk ended: it is wiped and placed by. */
	if (g->gd_old_blocks < 2 * VIBEFS_LABEL_BLOCKS ||
	    (fs->fs_disks[d].fd_dev != NULL &&
	    g->gd_old_blocks > fs->fs_disks[d].fd_part_blocks))
		return EBADMSG;
	error = vibefs_dev_refresh(dev);
	if (error != 0 && error != ENOTSUP) {
		setmsg(msg, msglen, "%s: size cannot be read again (errno %d)",
		    dev->dv_name, error);
		return error;
	}
	if (dev->dv_sector != vibefs_le32_get(&fd->fd_sb.sb_dev_sector)) {
		setmsg(msg, msglen, "%s: sector size changed", dev->dv_name);
		return EINVAL;
	}
	if (!fd->fd_gpt) {
		/* No partition table: the device itself is what grew. */
		target = dev->dv_size / VIBEFS_META_SIZE;
		if (target < g->gd_old_blocks) {
			setmsg(msg, msglen, "%s is smaller than the file "
			    "system uses: shrinking is not supported",
			    dev->dv_name);
			return EINVAL;
		}
		if (target == g->gd_old_blocks)
			return 0;
		goto grown;
	}
	error = vibefs_gpt_layout(dev->dv_size, dev->dv_sector, &gl);
	if (error != 0) {
		setmsg(msg, msglen, "%s: no room for a partition (errno %d)",
		    dev->dv_name, error);
		return error;
	}
	target = vibefs_gpt_part_bytes(&gl) / VIBEFS_META_SIZE;
	if (target < g->gd_old_blocks) {
		setmsg(msg, msglen, "%s is smaller than the file system "
		    "uses: shrinking is not supported", dev->dv_name);
		return EINVAL;
	}
	if (target == g->gd_old_blocks)
		return 0;

	/* The disk grew. Is the GPT what vibefs wrote? */
	error = vibefs_gpt_read(dev, dev->dv_sector, 0, &gi);
	berr = error;	/* the primary is the one to trust; else the backup */
	if (error == ENOENT || error == EBADMSG || error == ENXIO)
		error = vibefs_gpt_read(dev, dev->dv_sector, 1, &gi);
	if (error != 0) {
		setmsg(msg, msglen, "%s: GPT cannot be read (errno %d)",
		    dev->dv_name, error);
		return error;
	}
	/*
	 * Done already only if both copies are whole and the new ones: a
	 * stop in the middle of the write leaves one of them damaged or old.
	 */
	already = gi.gi_part_first == gl.gl_part_first &&
	    gi.gi_part_last == gl.gl_part_last && gi.gi_others == 0;
	if (already) {
		berr = berr == 0 ? vibefs_gpt_read(dev, dev->dv_sector, 1, &gb)
		    : ENOENT;
		if (berr == ENOENT || berr == EBADMSG || berr == ENXIO)
			already = 0;
		else if (berr != 0) {
			setmsg(msg, msglen, "%s: GPT cannot be read (errno "
			    "%d)", dev->dv_name, berr);
			return berr;
		} else
			already = gb.gi_part_first == gl.gl_part_first &&
			    gb.gi_part_last == gl.gl_part_last &&
			    gb.gi_others == 0 && vibefs_uuid_equal(
			    &gb.gi_part_guid, &gi.gi_part_guid) &&
			    gb.gi_self == gl.gl_sectors - 1;
	}
	if (!already) {
		old_last = gi.gi_self == 1 ? gi.gi_alt : gi.gi_self;
		error = vibefs_gpt_layout((old_last + 1) * dev->dv_sector,
		    dev->dv_sector, &ogl);
		if (error != 0 || ogl.gl_part_first != gi.gi_part_first ||
		    ogl.gl_part_last != gi.gi_part_last ||
		    gi.gi_others != 0 || gl.gl_part_first != gi.gi_part_first) {
			setmsg(msg, msglen, "%s: the partition table is not "
			    "what vibefs writes (other partitions or a layout "
			    "of its own): grow the partition by hand",
			    dev->dv_name);
			return ENOTSUP;
		}
		g->gd_gpt = 1;
		/* The old backup GPT, unless the new one covers it. */
		oldtail = (old_last - ogl.gl_entry_sectors) * dev->dv_sector;
		oldend = (old_last + 1) * dev->dv_sector;
		newtail = (gl.gl_sectors - 1 - gl.gl_entry_sectors) *
		    dev->dv_sector;
		if (newtail < oldend)
			oldend = newtail > oldtail ? newtail : oldtail;
		if (oldend > oldtail) {
			g->gd_zoff[1] = oldtail;
			g->gd_zlen[1] = oldend - oldtail;
		}
	}
	g->gd_gl = gl;
	g->gd_part_off = vibefs_gpt_part_offset(&gl);
	g->gd_disk_guid = gi.gi_disk_guid;
	g->gd_part_guid = gi.gi_part_guid;
grown:
	g->gd_grown = 1;
	g->gd_part_blocks = target;
	/* The old backup label sits where space is going to be. */
	g->gd_zoff[0] = fd->fd_part_off + (g->gd_old_blocks -
	    VIBEFS_LABEL_BLOCKS) * VIBEFS_META_SIZE;
	g->gd_zlen[0] = (uint64_t)VIBEFS_LABEL_BLOCKS * VIBEFS_META_SIZE;
	/*
	 * A grow that stopped after recording its regions left the old size
	 * in the member list: the old tail is theirs now, not to be zeroed.
	 */
	for (r = 0; r < fs->fs_nregions; r++) {
		const struct vibefs_rmap_entry *re = &fs->fs_rmap[r];

		if (re->rm_state == VIBEFS_REGION_RETIRED ||
		    vibefs_le32_get(&re->rm_dev) != d ||
		    vibefs_le32_get(&re->rm_size) == 0)
			continue;
		live++;
		e = vibefs_le64_get(&re->rm_pos) +
		    vibefs_le32_get(&re->rm_size);
		if (e > e_old)
			e_old = e;
	}
	/* What the region map takes outside of the regions is in use too. */
	for (i = 0; i < vibefs_le32_get(&fd->fd_sb.sb_map_next); i++) {
		const struct vibefs_map_ext *x = &fd->fd_sb.sb_map_ext[i];

		for (k = 0; k < 2; k++) {
			e = vibefs_le64_get(k == 0 ? &x->mx_pos :
			    &x->mx_copy) + vibefs_le32_get(&x->mx_blocks);
			if (e > e_old)
				e_old = e;
		}
	}
	for (i = 0; i < 2; i++)
		if (g->gd_zlen[i] != 0 && fd->fd_part_off + e_old *
		    VIBEFS_META_SIZE > g->gd_zoff[i])
			g->gd_zlen[i] = 0;
	/*
	 * The last region of the disk, if it is short, takes the new space
	 * before any new region does (its bitmap always has room for a full
	 * region).
	 */
	for (r = 0; r < fs->fs_nregions; r++) {
		const struct vibefs_rmap_entry *re = &fs->fs_rmap[r];
		uint64_t rpos = vibefs_le64_get(&re->rm_pos);
		uint32_t rsize = vibefs_le32_get(&re->rm_size);
		uint64_t ns;

		if (vibefs_le32_get(&re->rm_dev) != d || rpos + rsize != e_old ||
		    re->rm_state != VIBEFS_REGION_ACTIVE ||
		    rsize >= fs->fs_full)
			continue;
		lim = vibefs_label_backup_pos(target);
		if (lim <= rpos)
			continue;
		ns = lim - rpos >= fs->fs_full ? fs->fs_full :
		    (lim - rpos) / fs->fs_dpb * fs->fs_dpb;
		if (ns <= rsize)
			continue;
		g->gd_ext = 1;
		g->gd_ext_reg = r;
		g->gd_ext_size = (uint32_t)ns;
		p->p_blocks_added += ns - rsize;
		e_old = rpos + ns;
		break;
	}
	if (e_old == 0)
		e_old = vibefs_dmap_first_pos(fs->fs_dpb);
	/*
	 * Past what the map of the disk holds, it gets one more extent in
	 * the new space: one copy before the new regions, one at the end.
	 */
	cap = vibefs_dmap_nblocks(&fd->fd_sb) * VIBEFS_RMAP_PER_BLOCK;
	room = cap > live ? cap - live : 0;
	end = vibefs_label_backup_pos(target);
	lim = end;
	more = lim > e_old ? (lim - e_old) / fs->fs_full + 1 : 0;
	if (more > room && vibefs_le32_get(&fd->fd_sb.sb_map_next) <
	    VIBEFS_MAP_EXT_MAX) {
		nb = vibefs_dmap_initial(live + more);
		if (lim - e_old >= 2 * (uint64_t)nb +
		    (uint64_t)VIBEFS_REGION_MIN_DATA_BLOCKS * fs->fs_dpb &&
		    vibefs_dmap_nblocks(&fd->fd_sb) + (uint64_t)nb <=
		    VIBEFS_MAP_BLOCKS_MAX) {
			g->gd_nmap = nb;
			g->gd_map_a = e_old;
			g->gd_map_b = end = lim - nb;
			e_old += nb;
			room += nb * VIBEFS_RMAP_PER_BLOCK;
		}
	}
	k = p->p_nr_new;
	error = carve(p, fs, d, e_old, end, room);
	if (error == 0 && g->gd_nmap != 0 && p->p_nr_new == k)
		g->gd_nmap = 0;		/* no region after all */
	return error;
}

/* Plans a new disk. */
static int
plan_new(struct gplan *p, struct vibefs_fs *fs, uint32_t d,
    struct vibefs_dev *dev, int force, char *msg, size_t msglen)
{
	struct gdisk *g = &p->p_disk[d];
	struct vibefs_mkfs_params mp;
	struct vibefs_mkfs_disk md;
	char name[VIBEFS_FS_NAME_FIELD + 1];
	uint32_t before = p->p_nr_new, nbm;
	int error;

	error = new_disk_check(fs, dev, force, msg, msglen);
	if (error != 0)
		return error;
	name_copy(name, fs->fs_sb.sb_name);
	vibefs_mkfs_defaults(&mp);
	mp.mp_name = name;
	mp.mp_data_shift = fs->fs_sb.sb_data_shift;
	mp.mp_region_shift = fs->fs_sb.sb_region_shift;
	error = vibefs_mkfs_layout(&mp, dev, &md, msg, msglen);
	if (error != 0)
		return error;
	g->gd_dev = dev;
	g->gd_new = 1;
	g->gd_gpt = !dev->dv_part;
	g->gd_gl = md.md_gpt;
	g->gd_part_off = md.md_part_off;
	g->gd_part_blocks = md.md_part_blocks;
	g->gd_old_blocks = 0;
	vibefs_uuid_generate(&g->gd_dev_uuid);
	vibefs_uuid_generate(&g->gd_disk_guid);
	error = carve(p, fs, d, md.md_first_pos,
	    vibefs_label_backup_pos(md.md_part_blocks),
	    md.md_map_blocks * VIBEFS_RMAP_PER_BLOCK);
	if (error != 0)
		return error;
	if (p->p_nr_new == before) {
		setmsg(msg, msglen, "%s: no region fits%s", dev->dv_name,
		    p->p_capped ? " (no region number is free)" : "");
		return p->p_capped ? EFBIG : ENOSPC;
	}
	/* As newfs places the map: both ends of the first region. */
	nbm = vibefs_bitmap_blocks(fs->fs_full);
	g->gd_first = before;
	g->gd_nmap = md.md_map_blocks;
	g->gd_map_a = p->p_reg[before].gn_pos + 1 + nbm;
	g->gd_map_b = p->p_reg[before].gn_pos + p->p_reg[before].gn_size -
	    md.md_map_blocks;
	return 0;
}

/* Where the second copy of the critical metadata must be after the grow. */
static int
plan_strip(struct gplan *p, struct vibefs_fs *fs, char *msg, size_t msglen)
{
	const struct vibefs_crit *c = &fs->fs_crit;
	uint32_t n = vibefs_crit_count(fs), home = UINT32_MAX, blk, i;
	uint32_t nbm = vibefs_bitmap_blocks(fs->fs_full), nact, nareg;
	uint32_t tail;

	if (n == 0 || !c->cr_on)
		return 0;
	if (region_of(fs, c->cr_dev, c->cr_pos, &home, &blk) != 0)
		home = UINT32_MAX;
	/*
	 * The rules of vibefs_check (R31) for the new shape: disks and
	 * regions that were removed do not count.
	 */
	nact = p->p_nnew;
	for (i = 0; i < p->p_nd_old; i++)
		nact += vibefs_le32_get(&fs->fs_members[i].m_state) !=
		    VIBEFS_DEV_REMOVED;
	nareg = p->p_nr_new;
	for (i = 0; i < p->p_nr_old; i++)
		nareg += fs->fs_rmap[i].rm_state == VIBEFS_REGION_ACTIVE ||
		    fs->fs_rmap[i].rm_state == VIBEFS_REGION_DRAINING;
	p->p_move = (nact > 1 && c->cr_dev == fs->fs_r0_dev) ||
	    (nact == 1 && nareg > 1 && home == 0);
	if (!p->p_move)
		return 0;
	for (i = p->p_nr_new; i-- > 0; ) {
		const struct gnew *g = &p->p_reg[i];

		if (nact > 1 && g->gn_dev == fs->fs_r0_dev)
			continue;
		/* The first region of a new disk ends with its map. */
		tail = p->p_disk[g->gn_dev].gd_new &&
		    p->p_disk[g->gn_dev].gd_first == i ?
		    p->p_disk[g->gn_dev].gd_nmap : 0;
		if (g->gn_size < 1 + nbm + n + 2 * tail)
			continue;
		p->p_strip_reg = i;
		p->p_strip_pos = g->gn_pos + g->gn_size - tail - n;
		return 0;
	}
	setmsg(msg, msglen, "no place for the second copy of the critical "
	    "metadata far from region 0 in the space that is being added");
	return ENOSPC;
}

static int
grow_plan(struct vibefs_mount *m, const struct vibefs_grow_args *a,
    struct gplan *p, char *msg, size_t msglen)
{
	struct vibefs_fs *fs = m->mnt_fs;
	uint32_t ndevblk = fs->fs_crit.cr_file[VIBEFS_CRIT_DEVS].cf_nblocks;
	unsigned k, j;
	uint32_t d, i, r, live = 0, next = 0, more = 0;
	int error;

	memset(p, 0, sizeof(*p));
	p->p_nd_old = fs->fs_ndisks;
	p->p_nr_old = fs->fs_nregions;
	/* A device that is already a disk of the file system is no news. */
	p->p_new = vibefs_os_alloc((a->ga_nnew + 1) * sizeof(*p->p_new));
	if (p->p_new == NULL) {
		setmsg(msg, msglen, "out of memory");
		return ENOMEM;
	}
	for (k = 0; k < a->ga_nnew; k++) {
		for (d = 0; d < p->p_nd_old; d++)
			if (fs->fs_disks[d].fd_dev == a->ga_new[k])
				break;
		if (d == p->p_nd_old)
			p->p_new[p->p_nnew++] = a->ga_new[k];
	}
	/* A new disk takes the number of one that was removed, if any. */
	p->p_idx = vibefs_os_alloc((a->ga_nnew + 1) * sizeof(*p->p_idx));
	if (p->p_idx == NULL) {
		setmsg(msg, msglen, "out of memory");
		return ENOMEM;
	}
	for (k = 0; k < p->p_nnew; k++) {
		while (next < p->p_nd_old && (fs->fs_disks[next].fd_dev !=
		    NULL || vibefs_le32_get(&fs->fs_members[next].m_state) !=
		    VIBEFS_DEV_REMOVED))
			next++;
		p->p_idx[k] = next < p->p_nd_old ? next++ :
		    p->p_nd_old + more++;
	}
	p->p_nd_new = p->p_nd_old + more;
	if ((uint64_t)p->p_nd_new > (uint64_t)ndevblk * VIBEFS_DEVS_PER_BLOCK ||
	    p->p_nd_new > VIBEFS_MEMBERS_MAX) {
		setmsg(msg, msglen, "the device table has room for %llu disks, "
		    "not %u", (unsigned long long)ndevblk *
		    VIBEFS_DEVS_PER_BLOCK, p->p_nd_new);
		return EFBIG;
	}
	for (r = 0; r < p->p_nr_old; r++)
		live += fs->fs_rmap[r].rm_state != VIBEFS_REGION_RETIRED;
	p->p_cap = VIBEFS_NREGIONS_MAX - live;
	p->p_disk = vibefs_os_alloc(p->p_nd_new * sizeof(*p->p_disk));
	if (p->p_disk == NULL) {
		setmsg(msg, msglen, "out of memory");
		return ENOMEM;
	}
	memset(p->p_disk, 0, p->p_nd_new * sizeof(*p->p_disk));
	for (d = 0; d < p->p_nd_old; d++) {
		/*
		 * A disk that was taken out (vibefsctl remove) keeps its place
		 * in the table, with no device: nothing to do for it, and the
		 * file system can grow all the same.
		 */
		if (fs->fs_disks[d].fd_dev == NULL &&
		    vibefs_le32_get(&fs->fs_members[d].m_state) ==
		    VIBEFS_DEV_REMOVED)
			continue;
		if (fs->fs_disks[d].fd_dev == NULL) {
			setmsg(msg, msglen, "disk %u is missing", d);
			return ENXIO;
		}
		error = plan_existing(p, fs, d, msg, msglen);
		if (error != 0)
			return error;
	}
	for (k = 0; k < p->p_nnew; k++) {
		for (j = 0; j < k; j++)
			if (p->p_new[j] == p->p_new[k]) {
				setmsg(msg, msglen, "%s is given twice",
				    p->p_new[k]->dv_name);
				return EEXIST;
			}
		error = plan_new(p, fs, p->p_idx[k], p->p_new[k],
		    (a->ga_flags & VIBEFS_GROW_FORCE) != 0, msg, msglen);
		if (error != 0)
			return error;
	}
	/* The new regions take the free numbers, lowest first. */
	r = 0;
	p->p_nr = p->p_nr_old;
	for (i = 0; i < p->p_nr_new; i++) {
		while (r < p->p_nr_old &&
		    fs->fs_rmap[r].rm_state != VIBEFS_REGION_RETIRED)
			r++;
		p->p_reg[i].gn_number = r < p->p_nr_old ? r++ : p->p_nr++;
	}
	return plan_strip(p, fs, msg, msglen);
}

static void
grow_plan_free(struct gplan *p, unsigned nnew_given)
{
	if (p->p_new != NULL)
		vibefs_os_free(p->p_new, (nnew_given + 1) * sizeof(*p->p_new));
	if (p->p_idx != NULL)
		vibefs_os_free(p->p_idx, (nnew_given + 1) * sizeof(*p->p_idx));
	if (p->p_disk != NULL)
		vibefs_os_free(p->p_disk, p->p_nd_new * sizeof(*p->p_disk));
	if (p->p_reg != NULL)
		vibefs_os_free(p->p_reg, (size_t)p->p_reg_alloc *
		    sizeof(*p->p_reg));
	memset(p, 0, sizeof(*p));
}

/* Address of block index of the critical file of the given kind. */
static int
crit_block_addr(const struct vibefs_fs *fs, unsigned kind, uint32_t index,
    vibefs_baddr_t *addr)
{
	struct vibefs_crit_blk cb;
	uint32_t j, n = vibefs_crit_count(fs);

	for (j = 0; j < n; j++)
		if (vibefs_crit_get(fs, j, &cb) == 0 && cb.cb_kind == kind &&
		    cb.cb_index == index) {
			*addr = cb.cb_addr;
			return 0;
		}
	return ENOENT;
}

/* Reads a system file block, lets fn change it, writes it if it did. */
typedef int (*sysblk_fn)(void *arg, uint32_t blk, struct vibefs_sysfile_block *sf);

static int
sysfile_edit(struct vibefs_fs *fs, unsigned kind, uint32_t nblocks,
    sysblk_fn fn, void *arg, uint8_t *buf)
{
	struct vibefs_sysfile_block *sf = (struct vibefs_sysfile_block *)
	    (void *)buf;
	vibefs_baddr_t addr;
	uint32_t j;
	int error, changed;

	for (j = 0; j < nblocks; j++) {
		error = crit_block_addr(fs, kind, j, &addr);
		if (error == 0)
			error = vibefs_fs_read(fs, addr, buf);
		if (error != 0)
			return error;
		changed = fn(arg, j, sf);
		if (!changed)
			continue;
		vibefs_le64_set(&sf->sf_hdr.h_version,
		    vibefs_le64_get(&sf->sf_hdr.h_version) + 1);
		vibefs_hdr_seal(buf, fs->fs_seed);
		error = vibefs_fs_write(fs, addr, buf);
		if (error != 0)
			return error;
	}
	return 0;
}

struct devs_arg {
	const struct gplan *da_plan;
};

static int
devs_fn(void *arg, uint32_t blk, struct vibefs_sysfile_block *sf)
{
	const struct gplan *p = ((const struct devs_arg *)arg)->da_plan;
	uint32_t e, d;
	int changed = 0;

	for (e = 0; e < VIBEFS_DEVS_PER_BLOCK; e++) {
		struct vibefs_dev_entry *de = &sf->sf_u.dev[e];
		const struct gdisk *g;

		d = blk * VIBEFS_DEVS_PER_BLOCK + e;
		if (d >= p->p_nd_new)
			break;
		g = &p->p_disk[d];
		if (!g->gd_new && !g->gd_grown)
			continue;
		if (g->gd_new) {
			memset(de, 0, sizeof(*de));
			de->d_dev_uuid = g->gd_dev_uuid;
			vibefs_le32_set(&de->d_index, d);
			de->d_state = VIBEFS_DEV_ACTIVE;
			de->d_role = VIBEFS_ROLE_DATA;
			vibefs_le32_set(&de->d_sector, g->gd_dev->dv_sector);
		}
		vibefs_le64_set(&de->d_size, g->gd_part_blocks);
		changed = 1;
	}
	return changed;
}

/* Writes header and bitmap of a region that is to exist (and its strip). */
static int
write_new_region(struct vibefs_fs *fs, const struct gplan *p, uint32_t i,
    uint32_t ncrit)
{
	const struct gnew *g = &p->p_reg[i];
	const struct gdisk *gd = &p->p_disk[g->gn_dev];
	uint32_t tail = gd->gd_new && gd->gd_first == i ? gd->gd_nmap : 0;
	struct vibefs_region_img ri;
	int error;

	error = vibefs_region_img_init(&ri, g->gn_number, g->gn_size,
	    fs->fs_full);
	if (error != 0)
		return error;
	/* The first region of a new disk holds its map. */
	if (tail != 0) {
		vibefs_region_img_mark(&ri,
		    1 + vibefs_bitmap_blocks(fs->fs_full), tail);
		vibefs_region_img_mark(&ri, g->gn_size - tail, tail);
	}
	if (p->p_move && p->p_strip_reg == i)
		vibefs_region_img_mark(&ri, g->gn_size - tail - ncrit, ncrit);
	vibefs_region_img_finish(&ri, &fs->fs_meta, 0, 0);
	error = vibefs_region_img_write(&ri, gd->gd_dev, gd->gd_part_off +
	    g->gn_pos * VIBEFS_META_SIZE);
	vibefs_region_img_free(&ri);
	return error;
}

/*
 * What vibefs_mount_grow keeps to undo step 4 (the topology in memory) when
 * a later step fails: the topology and the second-copy description as they
 * were, and the numbers of the superblock that the grow changes. The arrays
 * are made before anything is changed, so the undo cannot fail for lack of
 * memory.
 */
struct gsave {
	struct vibefs_fs_disk *gs_disks;	/* gs_nd entries */
	struct vibefs_member *gs_members;	/* gs_nd entries */
	struct vibefs_rmap_entry *gs_rmap;	/* gs_nr entries (at least 1) */
	uint32_t	gs_nd, gs_nr;
	struct vibefs_crit *gs_crit;		/* lock unused; kept off the stack */
	uint32_t	gs_sb_ndisks, gs_sb_nregions, gs_sb_crit_dev;
	uint64_t	gs_sb_crit_pos;
	uint64_t	gs_sb_grow_seq;
};

struct uned_arg {
	const struct gsave *ua_gs;
	const struct vibefs_fs *ua_fs;	/* the topology put back */
	const struct gplan *ua_plan;
};

/*
 * The device table as it was: entries of the new disks zero, the size of a
 * grown disk what it was.
 */
static int
undevs_fn(void *arg, uint32_t blk, struct vibefs_sysfile_block *sf)
{
	const struct uned_arg *ua = arg;
	static const struct vibefs_dev_entry zero;
	uint32_t e, d;
	int changed = 0;

	for (e = 0; e < VIBEFS_DEVS_PER_BLOCK; e++) {
		struct vibefs_dev_entry *de = &sf->sf_u.dev[e];

		d = blk * VIBEFS_DEVS_PER_BLOCK + e;
		if (d >= ua->ua_gs->gs_nd) {
			if (memcmp(de, &zero, sizeof(zero)) != 0) {
				memset(de, 0, sizeof(*de));
				changed = 1;
			}
		} else if (ua->ua_plan->p_disk[d].gd_new) {
			/* The entry of the removed disk whose number it took. */
			if (de->d_state != VIBEFS_DEV_REMOVED) {
				memset(de, 0, sizeof(*de));
				de->d_dev_uuid =
				    ua->ua_fs->fs_members[d].m_dev_uuid;
				vibefs_le32_set(&de->d_index, d);
				de->d_state = VIBEFS_DEV_REMOVED;
				de->d_role = VIBEFS_ROLE_DATA;
				changed = 1;
			}
		} else if (ua->ua_plan->p_disk[d].gd_grown &&
		    vibefs_le64_get(&de->d_size) !=
		    vibefs_le64_get(&ua->ua_fs->fs_members[d].m_size)) {
			/*
			 * The member list, put back before this: a disk
			 * without a GPT already says its new size elsewhere.
			 */
			vibefs_le64_set(&de->d_size, vibefs_le64_get(
			    &ua->ua_fs->fs_members[d].m_size));
			changed = 1;
		}
	}
	return changed;
}

/*
 * What is known of the labels on the disks, from the topology in use to the
 * one that takes its place. A backup is not known if its place is another.
 */
static void
labels_known(struct vibefs_fs_disk *to, const struct vibefs_fs_disk *from,
    uint32_t nd)
{
	uint32_t d;

	for (d = 0; d < nd; d++) {
		to[d].fd_lgen[0] = from[d].fd_lgen[0];
		to[d].fd_lgen[1] = to[d].fd_part_blocks ==
		    from[d].fd_part_blocks ? from[d].fd_lgen[1] : 0;
	}
}

/*
 * Puts the topology and the superblock numbers back as gs says, with the
 * label lock held. What the steps before the failure wrote to the disks is
 * what a stop at that point would have left (a region map or a device
 * table with entries past the counts of the labels, a second copy at the
 * new place); the region map and the device table are put back as they
 * were at the end of this function, so the file system goes on as it was
 * and the same command can be given again.
 * The old second copy is made equal to the originals again, as far as the
 * disks allow (a failure there is what the next mount repairs).
 */
static void
grow_undo(struct vibefs_fs *fs, struct gsave *gs, const struct gplan *p,
    int crit_moved, uint8_t *buf)
{
	struct vibefs_fs_topo topo;
	struct vibefs_crit_repair rp;
	struct uned_arg ua;
	int error;

	if (crit_moved)
		(void)vibefs_crit_install(fs, gs->gs_crit, NULL);
	labels_known(gs->gs_disks, fs->fs_disks, gs->gs_nd);
	topo.ft_ndisks = gs->gs_nd;
	topo.ft_disks = gs->gs_disks;
	topo.ft_members = gs->gs_members;
	topo.ft_nregions = gs->gs_nr;
	topo.ft_rmap = gs->gs_rmap;
	vibefs_fs_topo_install(fs, &topo);
	gs->gs_disks = NULL;
	gs->gs_members = NULL;
	gs->gs_rmap = NULL;
	vibefs_le32_set(&fs->fs_sb.sb_ndisks, gs->gs_sb_ndisks);
	vibefs_le32_set(&fs->fs_sb.sb_nregions, gs->gs_sb_nregions);
	vibefs_le32_set(&fs->fs_sb.sb_crit_dev, gs->gs_sb_crit_dev);
	vibefs_le64_set(&fs->fs_sb.sb_crit_pos, gs->gs_sb_crit_pos);
	vibefs_le64_set(&fs->fs_sb.sb_grow_seq, gs->gs_sb_grow_seq);
	if (crit_moved) {
		memset(&rp, 0, sizeof(rp));
		if (vibefs_crit_install(fs, gs->gs_crit, &rp) != 0 ||
		    rp.rp_failed != 0)
			vibefs_os_log(VIBEFS_LOG_ERR, "grow: the second copy "
			    "of the critical metadata could not be made equal "
			    "again; the next mount repairs it");
	}
	/*
	 * The region map and the device table as they were on the disks, so
	 * that the file system is as the check expects it with no new grow
	 * needed: entries past the old counts zero, the sizes of the grown
	 * disks as they were. A failure here leaves what a stop would have.
	 */
	ua.ua_gs = gs;
	ua.ua_fs = fs;
	ua.ua_plan = p;
	error = vibefs_dmap_sync(fs, fs->fs_rmap, fs->fs_nregions);
	if (error == 0)
		error = sysfile_edit(fs, VIBEFS_CRIT_K_DEVS,
		    fs->fs_crit.cr_file[VIBEFS_CRIT_DEVS].cf_nblocks, undevs_fn,
		    &ua, buf);
	if (error != 0)
		vibefs_os_log(VIBEFS_LOG_ERR, "grow: the region map or the "
		    "device table could not be put back (errno %d); the next "
		    "grow command overwrites them", error);
}

int
vibefs_mount_grow(struct vibefs_mount *m, const struct vibefs_grow_args *a,
    struct vibefs_grow_result *res, char *msg, size_t msglen)
{
	struct vibefs_fs *fs = m->mnt_fs;
	struct gplan p;
	struct vibefs_fs_topo topo;
	struct vibefs_crit *nc = NULL;
	struct vibefs_fs_disk *nd = NULL;
	struct vibefs_member *nmem = NULL;
	struct vibefs_rmap_entry *nmap = NULL;
	struct vibefs_crit_repair rp;
	struct vibefs_alloc *alloc;
	struct vibefs_sb *sbx = NULL;
	struct gsave gs;
	uint8_t *buf = NULL;
	unsigned room;
	char name[VIBEFS_FS_NAME_FIELD + 1];
	struct devs_arg da;
	uint32_t d, i, ncrit, old_home = UINT32_MAX, old_blk = 0, nr = 0;
	uint32_t old_dev = 0;
	uint64_t old_pos = 0;
	uint64_t seq;
	int error, ealloc, locked = 0, undo = 0, crit_moved = 0;

	memset(&gs, 0, sizeof(gs));
	/* The early exits below reach grow_plan_free() before the plan. */
	memset(&p, 0, sizeof(p));
	if (res != NULL)
		memset(res, 0, sizeof(*res));
	/*
	 * The mode and the allocator change only in a remount, which holds
	 * this lock: they are read after taking it.
	 */
	vibefs_mutex_lock(&m->mnt_grow_lock);
	alloc = m->mnt_alloc;
	if (vibefs_mount_removing(m)) {
		setmsg(msg, msglen, "a disk is being removed");
		error = EBUSY;
		goto out;
	}
	if (vibefs_mount_rdonly(m) || alloc == NULL) {
		setmsg(msg, msglen, "the file system is mounted read-only");
		error = EROFS;
		goto out;
	}
	if (vibefs_mount_frozen(m)) {
		setmsg(msg, msglen, "the file system is frozen");
		error = EBUSY;
		goto out;
	}
	{
		uint8_t state;
		uint32_t r, size;

		/* Its place would be taken for free space. */
		for (r = 0; vibefs_fs_region_info(m->mnt_fs, r, &state,
		    &size) == 0; r++)
			if (state == VIBEFS_REGION_MOVING) {
				setmsg(msg, msglen, "a removal stopped half "
				    "way: mount the file system again");
				error = EBUSY;
				goto out;
			}
	}
	/*
	 * A disk that failed at run time leaves the file system read-only
	 * (vibefs_vfs_fail): nothing is written to it, and the critical
	 * metadata may be degraded. Asked again before the topology changes.
	 */
	if (vibefs_mount_failed(m) != 0) {
		error = EROFS;
		setmsg(msg, msglen, "the file system is read-only after a "
		    "failure (errno %d); mount it again", vibefs_mount_failed(m));
		goto out;
	}
	error = grow_plan(m, a, &p, msg, msglen);
	if (error != 0)
		goto out;
	nr = p.p_nr;
	if (res != NULL) {
		for (d = 0; d < p.p_nd_new; d++) {
			res->gr_disks_added += p.p_disk[d].gd_new;
			res->gr_disks_grown += p.p_disk[d].gd_grown;
		}
		res->gr_regions_added = p.p_nr_new;
		res->gr_blocks_added = p.p_blocks_added;
		res->gr_capped = p.p_capped;
		res->gr_strip_moved = p.p_move;
		res->gr_nregions = nr;
		res->gr_ndisks = p.p_nd_new;
	}
	/* Disks that need only their partition table or labels count too. */
	if (p.p_nnew == 0) {
		for (d = 0; d < p.p_nd_old && !p.p_disk[d].gd_grown; d++)
			;
		if (d == p.p_nd_old) {
			/*
			 * Nothing to grow; but regions that an earlier grow wrote
			 * and the allocator could not take (out of memory) are
			 * taken now: the same command is how it is retried.
			 */
			if ((a->ga_flags & VIBEFS_GROW_DRYRUN) == 0) {
				vibefs_mount_txn_enter(m);
				error = vibefs_alloc_grow(alloc);
				vibefs_mount_txn_leave(m);
				if (error != 0)
					setmsg(msg, msglen, "the allocator "
					    "could not take the new regions "
					    "(errno %d)", error);
			}
			goto out;
		}
	}
	if ((a->ga_flags & VIBEFS_GROW_DRYRUN) != 0)
		goto out;

	name_copy(name, fs->fs_sb.sb_name);
	ncrit = vibefs_crit_count(fs);
	buf = vibefs_os_alloc(VIBEFS_META_SIZE);
	nd = vibefs_os_alloc(p.p_nd_new * sizeof(*nd));
	nmem = vibefs_os_alloc(p.p_nd_new * sizeof(*nmem));
	nmap = vibefs_os_alloc((nr != 0 ? nr : 1) * sizeof(*nmap));
	gs.gs_nd = p.p_nd_old;
	gs.gs_nr = p.p_nr_old;
	gs.gs_disks = vibefs_os_alloc(gs.gs_nd * sizeof(*gs.gs_disks));
	gs.gs_members = vibefs_os_alloc(gs.gs_nd * sizeof(*gs.gs_members));
	gs.gs_rmap = vibefs_os_alloc((gs.gs_nr != 0 ? gs.gs_nr : 1) *
	    sizeof(*gs.gs_rmap));
	/* The two copies of the description are too big for a kernel stack. */
	gs.gs_crit = vibefs_os_alloc(sizeof(*gs.gs_crit));
	nc = vibefs_os_alloc(sizeof(*nc));
	sbx = vibefs_os_alloc(sizeof(*sbx));
	if (sbx == NULL || buf == NULL || nd == NULL || nmem == NULL ||
	    nmap == NULL ||
	    gs.gs_disks == NULL || gs.gs_members == NULL ||
	    gs.gs_rmap == NULL || gs.gs_crit == NULL || nc == NULL) {
		error = ENOMEM;
		setmsg(msg, msglen, "out of memory");
		goto out;
	}

	/* 1. GPT of the grown disks; what the move leaves behind is zeroed. */
	for (d = 0; d < p.p_nd_old; d++) {
		struct gdisk *g = &p.p_disk[d];

		if (!g->gd_grown)
			continue;
		if (g->gd_gpt)
			error = vibefs_gpt_write(g->gd_dev, &g->gd_gl,
			    &g->gd_disk_guid, &g->gd_part_guid, name);
		else if (!fs->fs_disks[d].fd_gpt) {
			uint64_t at;

			error = vibefs_mount_label_resize(m, d,
			    g->gd_part_blocks);
			/* Of the old backup, what the new one left. */
			at = vibefs_label_backup_pos(g->gd_part_blocks) *
			    VIBEFS_META_SIZE;
			if (g->gd_zoff[0] + g->gd_zlen[0] > at)
				g->gd_zlen[0] = at > g->gd_zoff[0] ?
				    at - g->gd_zoff[0] : 0;
		}
		for (i = 0; i < 2 && error == 0; i++)
			if (g->gd_zlen[i] != 0)
				error = zero_range(g->gd_dev, g->gd_zoff[i],
				    g->gd_zlen[i]);
		if (error == 0)
			error = vibefs_dev_flush(g->gd_dev);
		if (error != 0) {
			setmsg(msg, msglen, "%s: writing the partition table "
			    "failed (errno %d)", g->gd_dev->dv_name, error);
			goto out;
		}
	}
	/* 2. GPT of the new disks. */
	for (d = 0; d < p.p_nd_new; d++) {
		struct gdisk *g = &p.p_disk[d];

		if (!g->gd_new)
			continue;
		/* Nothing of an earlier use may pass for this disk. */
		memset(buf, 0, VIBEFS_META_SIZE);
		error = clear_new(g->gd_dev);
		if (error == 0 && g->gd_gpt)
			error = vibefs_gpt_write(g->gd_dev, &g->gd_gl,
			    &g->gd_disk_guid, &g->gd_dev_uuid, name);
		if (error == 0)
			error = vibefs_dev_flush(g->gd_dev);
		if (error != 0) {
			setmsg(msg, msglen, "%s: writing the partition table "
			    "failed (errno %d)", g->gd_dev->dv_name, error);
			goto out;
		}
	}
	/* 3. Header and bitmap of every new region. */
	for (i = 0; i < p.p_nr_new; i++) {
		error = write_new_region(fs, &p, i, ncrit);
		if (error != 0) {
			setmsg(msg, msglen, "%s: writing region %u failed "
			    "(errno %d)",
			    p.p_disk[p.p_reg[i].gn_dev].gd_dev->dv_name,
			    p.p_reg[i].gn_number, error);
			goto out;
		}
	}
	/* The new blocks of the region maps, empty: the labels come later. */
	for (d = 0; d < p.p_nd_new; d++) {
		struct gdisk *g = &p.p_disk[d];
		unsigned first = 0;

		if (g->gd_nmap == 0)
			continue;
		memset(sbx, 0, sizeof(*sbx));
		if (!g->gd_new) {
			*sbx = fs->fs_disks[d].fd_sb;
			first = vibefs_le32_get(&sbx->sb_map_next);
		}
		error = plan_map_label(sbx, g);
		if (error == 0)
			error = vibefs_dmap_format(g->gd_dev, g->gd_part_off,
			    sbx, &fs->fs_meta, d, first);
		if (error != 0) {
			setmsg(msg, msglen, "%s: writing the region map "
			    "failed (errno %d)", g->gd_dev->dv_name, error);
			goto out;
		}
	}
	for (d = 0; d < p.p_nd_new; d++) {
		if (p.p_disk[d].gd_dev == NULL)	/* a disk that was taken out */
			continue;
		error = vibefs_dev_flush(p.p_disk[d].gd_dev);
		if (error != 0) {
			setmsg(msg, msglen, "%s: flush failed (errno %d)",
			    p.p_disk[d].gd_dev->dv_name, error);
			goto out;
		}
	}

	/* A failure may have come while the disks were being written. */
	if (vibefs_mount_failed(m) != 0) {
		error = EROFS;
		setmsg(msg, msglen, "the file system became read-only after a "
		    "failure (errno %d)", vibefs_mount_failed(m));
		goto out;
	}

	/* 4. The topology in memory. */
	memcpy(nd, fs->fs_disks, p.p_nd_old * sizeof(*nd));
	memcpy(nmem, fs->fs_members, p.p_nd_old * sizeof(*nmem));
	memcpy(nmap, fs->fs_rmap, p.p_nr_old * sizeof(*nmap));
	memset(nmap + p.p_nr_old, 0, (nr - p.p_nr_old) * sizeof(*nmap));
	for (d = 0; d < p.p_nd_new; d++) {
		struct gdisk *g = &p.p_disk[d];

		if (g->gd_new) {
			memset(&nd[d], 0, sizeof(nd[d]));
			nd[d].fd_dev = g->gd_dev;
			nd[d].fd_gpt = !g->gd_dev->dv_part;
			nd[d].fd_lchk[0] = nd[d].fd_lchk[1] = VIBEFS_CHK_OK;
			/*
			 * Not from another disk: disk 0 may have been
			 * removed, and its slot says nothing.
			 */
			nd[d].fd_sb = fs->fs_sb;
			nd[d].fd_sb.sb_dev_uuid = g->gd_dev_uuid;
			vibefs_le32_set(&nd[d].fd_sb.sb_region0_dev,
			    fs->fs_r0_dev);
			vibefs_le64_set(&nd[d].fd_sb.sb_region0_pos,
			    fs->fs_r0_pos);
			memset(&nd[d].fd_sb.sb_pending_dev_uuid, 0,
			    sizeof(nd[d].fd_sb.sb_pending_dev_uuid));
			vibefs_le32_set(&nd[d].fd_sb.sb_dev_index, d);
			vibefs_le32_set(&nd[d].fd_sb.sb_dev_sector,
			    g->gd_dev->dv_sector);
			memset(&nmem[d], 0, sizeof(nmem[d]));
			nmem[d].m_dev_uuid = g->gd_dev_uuid;
			vibefs_le32_set(&nmem[d].m_index, d);
			vibefs_le32_set(&nmem[d].m_state, VIBEFS_DEV_ACTIVE);
		}
		if (g->gd_nmap != 0 &&
		    plan_map_label(&nd[d].fd_sb, g) != 0) {
			error = EFBIG;
			setmsg(msg, msglen, "disk %u: the region map cannot "
			    "take more", d);
			goto out;
		}
		if (g->gd_new || g->gd_grown) {
			nd[d].fd_part_off = g->gd_part_off;
			nd[d].fd_part_blocks = g->gd_part_blocks;
			vibefs_le64_set(&nd[d].fd_sb.sb_dev_size,
			    g->gd_part_blocks);
			vibefs_le64_set(&nmem[d].m_size, g->gd_part_blocks);
		}
	}
	/* The new slots count only with the labels of this grow. */
	seq = vibefs_le64_get(&fs->fs_sb.sb_grow_seq) + 1;
	if ((uint8_t)seq == 0)
		seq++;
	for (i = 0; i < p.p_nr_new; i++) {
		struct vibefs_rmap_entry *e = &nmap[p.p_reg[i].gn_number];

		memset(e, 0, sizeof(*e));
		vibefs_le32_set(&e->rm_dev, p.p_reg[i].gn_dev);
		vibefs_le32_set(&e->rm_size, p.p_reg[i].gn_size);
		vibefs_le64_set(&e->rm_pos, p.p_reg[i].gn_pos);
		e->rm_state = VIBEFS_REGION_ACTIVE;
		e->rm_type = (uint8_t)seq;
	}
	for (d = 0; d < p.p_nd_old; d++)
		if (p.p_disk[d].gd_ext)
			vibefs_le32_set(&nmap[p.p_disk[d].gd_ext_reg].rm_size,
			    p.p_disk[d].gd_ext_size);
	if (p.p_move) {
		old_dev = fs->fs_crit.cr_dev;
		old_pos = fs->fs_crit.cr_pos;
		if (region_of(fs, old_dev, old_pos, &old_home, &old_blk) != 0)
			old_home = UINT32_MAX;
	}

	vibefs_mount_label_lock(m);
	locked = 1;
	labels_known(nd, fs->fs_disks, p.p_nd_old);
	for (d = 0; d < p.p_nd_old; d++)
		if (p.p_disk[d].gd_new)
			nd[d].fd_lgen[0] = nd[d].fd_lgen[1] = 0;
	/* What step 4 changes, to put back if a step after it fails. */
	memcpy(gs.gs_disks, fs->fs_disks, gs.gs_nd * sizeof(*gs.gs_disks));
	memcpy(gs.gs_members, fs->fs_members,
	    gs.gs_nd * sizeof(*gs.gs_members));
	memcpy(gs.gs_rmap, fs->fs_rmap, gs.gs_nr * sizeof(*gs.gs_rmap));
	gs.gs_sb_ndisks = vibefs_le32_get(&fs->fs_sb.sb_ndisks);
	gs.gs_sb_nregions = vibefs_le32_get(&fs->fs_sb.sb_nregions);
	gs.gs_sb_crit_dev = vibefs_le32_get(&fs->fs_sb.sb_crit_dev);
	gs.gs_sb_crit_pos = vibefs_le64_get(&fs->fs_sb.sb_crit_pos);
	gs.gs_sb_grow_seq = vibefs_le64_get(&fs->fs_sb.sb_grow_seq);
	memset(gs.gs_crit, 0, sizeof(*gs.gs_crit));
	gs.gs_crit->cr_on = fs->fs_crit.cr_on;
	gs.gs_crit->cr_dev = fs->fs_crit.cr_dev;
	gs.gs_crit->cr_pos = fs->fs_crit.cr_pos;
	gs.gs_crit->cr_blocks = fs->fs_crit.cr_blocks;
	gs.gs_crit->cr_ino_addr = fs->fs_crit.cr_ino_addr;
	memcpy(gs.gs_crit->cr_file, fs->fs_crit.cr_file,
	    sizeof(gs.gs_crit->cr_file));
	undo = 1;
	topo.ft_ndisks = p.p_nd_new;
	topo.ft_disks = nd;
	topo.ft_members = nmem;
	topo.ft_nregions = nr;
	topo.ft_rmap = nmap;
	vibefs_fs_topo_install(fs, &topo);
	nd = NULL;
	nmem = NULL;
	nmap = NULL;
	vibefs_le32_set(&fs->fs_sb.sb_ndisks, p.p_nd_new);
	vibefs_le64_set(&fs->fs_sb.sb_grow_seq, seq);
	vibefs_le32_set(&fs->fs_sb.sb_nregions, nr);
	if (p.p_move) {
		const struct gnew *g = &p.p_reg[p.p_strip_reg];

		vibefs_le32_set(&fs->fs_sb.sb_crit_dev, g->gn_dev);
		vibefs_le64_set(&fs->fs_sb.sb_crit_pos, p.p_strip_pos);
	}

	/* 5. The label of each new disk, before anyone lists it. */
	for (d = 0; d < p.p_nd_new && error == 0; d++) {
		if (!p.p_disk[d].gd_new)
			continue;
		error = vibefs_mount_label_disk(m, d);
		if (error != 0)
			setmsg(msg, msglen, "%s: writing the label failed "
			    "(errno %d)", p.p_disk[d].gd_dev->dv_name, error);
	}
	if (error != 0)
		goto out;

	/* 6. Region map and device table, both copies; the new second copy. */
	if (p.p_move) {
		memset(nc, 0, sizeof(*nc));
		nc->cr_on = 1;
		nc->cr_dev = p.p_reg[p.p_strip_reg].gn_dev;
		nc->cr_pos = p.p_strip_pos;
		nc->cr_blocks = fs->fs_crit.cr_blocks;
		nc->cr_ino_addr = fs->fs_crit.cr_ino_addr;
		memcpy(nc->cr_file, fs->fs_crit.cr_file, sizeof(nc->cr_file));
		/* Copies made equal to the originals with no writer inside. */
		crit_moved = 1;
		error = vibefs_crit_install(fs, nc, &rp);
		if (error == 0 && rp.rp_failed != 0)
			error = rp.rp_error != 0 ? rp.rp_error : EIO;
		if (error != 0) {
			setmsg(msg, msglen, "second copy of the critical "
			    "metadata: errno %d", error);
			goto out;
		}
	}
	error = vibefs_dmap_sync(fs, fs->fs_rmap, fs->fs_nregions);
	if (error == 0) {
		da.da_plan = &p;
		error = sysfile_edit(fs, VIBEFS_CRIT_K_DEVS,
		    fs->fs_crit.cr_file[VIBEFS_CRIT_DEVS].cf_nblocks, devs_fn,
		    &da, buf);
	}
	if (error != 0) {
		setmsg(msg, msglen, "region map or device table: errno %d",
		    error);
		goto out;
	}

	/* 7. The labels of all disks. */
	error = vibefs_mount_labels_write(m, VIBEFS_SB_DIRTY);
	if (error != 0) {
		setmsg(msg, msglen, "writing the labels failed (errno %d)",
		    error);
		goto out;
	}
	/* Done: the topology stays, whatever comes next. */
	undo = 0;
	/*
	 * Committed: the new slots lose their mark with the next write of
	 * the maps. Nothing is written for that alone.
	 */
	for (i = 0; i < p.p_nr_new; i++)
		fs->fs_rmap[p.p_reg[i].gn_number].rm_type = VIBEFS_RTYPE_MIXED;
	vibefs_mount_label_unlock(m);
	locked = 0;

	/*
	 * A region that got bigger: its new size must be on the disk (in the
	 * map) before its header says it.
	 */
	for (d = 0; d < p.p_nd_old; d++)
		if (p.p_disk[d].gd_ext)
			break;
	if (d < p.p_nd_old) {
		int e7 = vibefs_mount_sync(m);

		if (e7 != 0)
			setmsg(msg, msglen, "the region map could not be "
			    "written now (errno %d)", e7);
	}
	/*
	 * 8a. The regions that got bigger, a transaction for each: the map
	 * says so already; what a stop or an error leaves is finished by the
	 * next mount or a later sync.
	 */
	room = vibefs_alloc_region_cost(alloc) + VIBEFS_TXN_FULL;
	for (d = 0; d < p.p_nd_old; d++) {
		int e8;

		if (!p.p_disk[d].gd_ext)
			continue;
		vibefs_mount_txn_enter_n(m, room);
		e8 = vibefs_alloc_region_extend(alloc, p.p_disk[d].gd_ext_reg,
		    p.p_disk[d].gd_ext_size);
		vibefs_mount_txn_leave_n(m, room);
		if (e8 != 0) {
			setmsg(msg, msglen, "region %u could not take its new "
			    "space now (errno %d): one of the next syncs or "
			    "the next mount does", p.p_disk[d].gd_ext_reg, e8);
			if (error == 0)
				error = e8;
		}
	}
	/*
	 * 8. The old copy is freed, and the allocator takes the new regions.
	 * The free comes first so that it is not lost if the allocator runs
	 * out of memory; then the same command, given again, takes the
	 * regions (it has nothing else to do, see above).
	 */
	vibefs_mount_txn_enter(m);
	if (p.p_move && old_home != UINT32_MAX) {
		vibefs_alloc_free(alloc, vibefs_baddr(old_home, old_blk),
		    ncrit, VIBEFS_ALLOC_META);
		/*
		 * Until the allocator writes it (the next write-back) a stop
		 * leaks the old blocks: vibefs_check names them.
		 */
	}
	ealloc = vibefs_alloc_grow(alloc);
	vibefs_mount_txn_leave(m);
	if (ealloc != 0) {
		setmsg(msg, msglen, "the allocator could not take the new "
		    "regions (errno %d): give the grow command again with no new disks, or they are "
		    "used after the next mount", ealloc);
		error = ealloc;
	}
out:
	if (undo) {
		/* A step after the topology failed: the file system as it was. */
		grow_undo(fs, &gs, &p, crit_moved, buf);
		/*
		 * A label that was written may list new blocks of a map,
		 * which nothing keeps up to date from now on.
		 */
		for (d = 0; d < p.p_nd_old; d++)
			if (!p.p_disk[d].gd_new && p.p_disk[d].gd_nmap != 0) {
				(void)vibefs_mount_labels_write(m,
				    VIBEFS_SB_DIRTY);
				break;
			}
	}
	if (locked)
		vibefs_mount_label_unlock(m);
	vibefs_mutex_unlock(&m->mnt_grow_lock);
	if (buf != NULL)
		vibefs_os_free(buf, VIBEFS_META_SIZE);
	if (nd != NULL)
		vibefs_os_free(nd, p.p_nd_new * sizeof(*nd));
	if (nmem != NULL)
		vibefs_os_free(nmem, p.p_nd_new * sizeof(*nmem));
	if (nmap != NULL)
		vibefs_os_free(nmap, (nr != 0 ? nr : 1) * sizeof(*nmap));
	if (gs.gs_disks != NULL)
		vibefs_os_free(gs.gs_disks, gs.gs_nd * sizeof(*gs.gs_disks));
	if (gs.gs_members != NULL)
		vibefs_os_free(gs.gs_members,
		    gs.gs_nd * sizeof(*gs.gs_members));
	if (gs.gs_rmap != NULL)
		vibefs_os_free(gs.gs_rmap, (gs.gs_nr != 0 ? gs.gs_nr : 1) *
		    sizeof(*gs.gs_rmap));
	if (gs.gs_crit != NULL)
		vibefs_os_free(gs.gs_crit, sizeof(*gs.gs_crit));
	if (nc != NULL)
		vibefs_os_free(nc, sizeof(*nc));
	if (sbx != NULL)
		vibefs_os_free(sbx, sizeof(*sbx));
	grow_plan_free(&p, a->ga_nnew);
	return error;
}

int
vibefs_mount_has_dev(struct vibefs_mount *m, const struct vibefs_dev *dev)
{
	struct vibefs_fs *fs = m->mnt_fs;
	uint32_t d;
	int found = 0;

	vibefs_rwlock_rdlock(&fs->fs_topo);
	for (d = 0; d < fs->fs_ndisks; d++)
		if (fs->fs_disks[d].fd_dev == dev)
			found = 1;
	vibefs_rwlock_unlock(&fs->fs_topo);
	return found;
}

void
vibefs_mount_ctl_info(struct vibefs_mount *m, struct vibefs_ctl_info *ci)
{
	struct vibefs_fs *fs = m->mnt_fs;

	memset(ci, 0, sizeof(*ci));
	vibefs_rwlock_rdlock(&fs->fs_topo);
	ci->ci_ndisks = fs->fs_ndisks;
	ci->ci_nregions = fs->fs_nregions;
	vibefs_rwlock_unlock(&fs->fs_topo);
	/* Neither of these changes while the file system is mounted. */
	ci->ci_fs_uuid = fs->fs_sb.sb_fs_uuid;
	name_copy(ci->ci_name, fs->fs_sb.sb_name);
	ci->ci_rdonly = vibefs_mount_rdonly(m) || vibefs_mount_failed(m) != 0;
}

int
vibefs_grow_offline(struct vibefs_dev *const *devs, unsigned ndevs,
    const struct vibefs_grow_args *a, struct vibefs_grow_result *res,
    char *msg, size_t msglen)
{
	struct vibefs_mount_args ma;
	struct vibefs_mount *m;
	struct vibefs_dev **all;
	int error, uerror;

	vibefs_mount_defaults(&ma);
	/* -U passes over dirty labels, not over a mount that is alive. */
	if ((a->ga_flags & VIBEFS_GROW_UNCLEAN) != 0)
		ma.ma_flags |= VIBEFS_MNT_FORCE | VIBEFS_MNT_ALIVE;
	error = vibefs_mount(devs, ndevs, &ma, &m, msg, msglen);
	if (error == ENXIO && a->ga_nnew != 0) {
		/* The labels already list the new disks: they are needed. */
		all = vibefs_os_alloc((ndevs + a->ga_nnew) * sizeof(*all));
		if (all == NULL)
			return ENOMEM;
		memcpy(all, devs, ndevs * sizeof(*all));
		memcpy(all + ndevs, a->ga_new, a->ga_nnew * sizeof(*all));
		error = vibefs_mount(all, ndevs + a->ga_nnew, &ma, &m, msg,
		    msglen);
		vibefs_os_free(all, (ndevs + a->ga_nnew) * sizeof(*all));
	}
	if (error != 0)
		return error;
	error = vibefs_mount_grow(m, a, res, msg, msglen);
	uerror = vibefs_unmount(m);
	if (error == 0 && uerror != 0) {
		setmsg(msg, msglen, "unmounting failed (errno %d)", uerror);
		error = uerror;
	}
	return error;
}

/* ------------------------------------------------------------------ */
/* remove a disk */

/* Working state of one removal. */
/*
 * What moving the second copy of the critical metadata needs: allocated
 * with the rest, so that nothing fails for memory midway and the kernel
 * stack stays small.
 */
struct rmv_critbuf {
	struct vibefs_crit nc;
	struct vibefs_crit_repair rp;
};

struct rmv {
	struct vibefs_mount	*m;
	struct vibefs_fs	*fs;
	struct vibefs_alloc	*alloc;
	uint32_t		disk;
	uint32_t		nr;		/* entries of the region map */
	struct vibefs_rmap_entry *map;		/* the map as it should be */
	uint8_t			*buf;		/* 4 KiB */
	uint8_t			*avoid;		/* nr: regions that are to take a region */
	uint8_t			*xfer;		/* RMV_XFER bytes */
	/*
	 * The memory of the next topology, taken before the map is written
	 * to the disk: once it is there, the install in memory cannot fail
	 * (a map on the disk that the memory does not follow would hand out
	 * blocks of a region the next mount sees as given up).
	 */
	struct vibefs_fs_disk	*pnd;
	struct vibefs_member	*pnm;
	struct vibefs_rmap_entry *pnmap;
	struct vibefs_remove_result *res;
	char			*msg;
	size_t			msglen;
	struct rmv_critbuf *cb;
	int			frozen;		/* by this removal */
	/* Where progress and a cancel go; NULL: a plan, or no removal. */
	struct vibefs_rmjob	*job;
};

/* One donor/source pair of the plan. */
struct rmv_pair {
	uint32_t	src;	/* region to move, on the disk that goes */
	uint32_t	dst;	/* empty region on another disk whose place it takes */
};

#define RMV_XFER	(1u << 20)
#define RMV_FLUSH	16	/* transfers between two flushes */

/* Is the region of entry e the one at the first region position? */
static int
rmv_is_first(const struct vibefs_fs *fs, const struct vibefs_rmap_entry *e)
{
	return vibefs_le64_get(&e->rm_pos) ==
	    vibefs_dmap_first_pos(fs->fs_dpb);
}

/*
 * The blocks that the map of its disk takes in the region of entry e. Only
 * the first extent is ever inside a region; off and n, if asked for, get
 * the offset of its second copy and its length.
 */
static uint32_t
dmap_within(const struct vibefs_fs *fs, const struct vibefs_rmap_entry *e,
    uint32_t *off, uint32_t *n)
{
	uint32_t d = vibefs_le32_get(&e->rm_dev), i, k, blocks, sum = 0;
	uint64_t pos = vibefs_le64_get(&e->rm_pos), at;
	uint64_t end = pos + vibefs_le32_get(&e->rm_size);
	const struct vibefs_sb *sb;

	if (d >= fs->fs_ndisks || fs->fs_disks[d].fd_dev == NULL)
		return 0;
	sb = &fs->fs_disks[d].fd_sb;
	for (i = 0; i < vibefs_le32_get(&sb->sb_map_next); i++) {
		blocks = vibefs_le32_get(&sb->sb_map_ext[i].mx_blocks);
		for (k = 0; k < 2; k++) {
			at = vibefs_le64_get(k == 0 ?
			    &sb->sb_map_ext[i].mx_pos :
			    &sb->sb_map_ext[i].mx_copy);
			if (at < pos || at >= end || blocks > end - at)
				continue;
			sum += blocks;
			if (k == 1 && off != NULL) {
				*off = (uint32_t)(at - pos);
				*n = blocks;
			}
		}
	}
	return sum;
}

/*
 * A sync in the middle of a removal, which holds the lock of the labels:
 * let go of it meanwhile. The commit waits for the operations to leave
 * their transactions, and one of them may be waiting for that lock.
 */
static int
rmv_sync(struct vibefs_mount *m)
{
	int error;

	vibefs_mount_label_unlock(m);
	error = vibefs_mount_sync(m);
	vibefs_mount_label_lock(m);
	return error;
}

/*
 * A small change of the allocator in a transaction of its own. The lock of
 * the labels goes while it waits for its turn, for the same reason.
 */
static void
rmv_txn_enter(struct rmv *v)
{
	vibefs_mount_label_unlock(v->m);
	if (v->frozen)
		vibefs_mount_frozen_txn_enter(v->m, VIBEFS_TXN_SMALL);
	else
		vibefs_mount_txn_enter_n(v->m, VIBEFS_TXN_SMALL);
}

static void
rmv_txn_leave(struct rmv *v)
{
	vibefs_mount_txn_leave_n(v->m, VIBEFS_TXN_SMALL);
	vibefs_mount_label_lock(v->m);
}

/* Takes the memory that the next rmv_install needs; 0 or ENOMEM. */
static int
rmv_reserve(struct rmv *v)
{
	uint32_t nd_n = v->fs->fs_ndisks;

	if (v->pnd != NULL)
		return 0;
	v->pnd = vibefs_os_alloc(nd_n * sizeof(*v->pnd));
	v->pnm = vibefs_os_alloc(nd_n * sizeof(*v->pnm));
	v->pnmap = vibefs_os_alloc(v->nr * sizeof(*v->pnmap));
	if (v->pnd == NULL || v->pnm == NULL || v->pnmap == NULL) {
		if (v->pnd != NULL)
			vibefs_os_free(v->pnd, nd_n * sizeof(*v->pnd));
		if (v->pnm != NULL)
			vibefs_os_free(v->pnm, nd_n * sizeof(*v->pnm));
		if (v->pnmap != NULL)
			vibefs_os_free(v->pnmap, v->nr * sizeof(*v->pnmap));
		v->pnd = NULL;
		v->pnm = NULL;
		v->pnmap = NULL;
		return ENOMEM;
	}
	return 0;
}

static void
rmv_unreserve(struct rmv *v)
{
	uint32_t nd_n = v->fs->fs_ndisks;

	if (v->pnd != NULL) {
		vibefs_os_free(v->pnd, nd_n * sizeof(*v->pnd));
		vibefs_os_free(v->pnm, nd_n * sizeof(*v->pnm));
		vibefs_os_free(v->pnmap, v->nr * sizeof(*v->pnmap));
		v->pnd = NULL;
		v->pnm = NULL;
		v->pnmap = NULL;
	}
}

/* A part of a removal that made others wait long, for the log. */
static void
hold_log(const char *what, uint64_t from, uint64_t to)
{
	if (to - from >= 500000000ull)
		vibefs_os_log(VIBEFS_LOG_INFO, "removal: %s took %llu ms",
		    what, (unsigned long long)((to - from) / 1000000));
}

/*
 * Holds the operations still. The lock of the labels is let go while the
 * operations drain: one of them (a new inode generation, the first
 * subvolume) may be waiting for it, inside its transaction, and the freeze
 * waits for it to leave. It is taken again before anything is written.
 */
static void
rmv_freeze(struct vibefs_mount *m)
{
	vibefs_mount_label_unlock(m);
	/* The data first: its conclude is an operation. */
	{
		uint64_t t0 = vibefs_os_monotime_ns(), t1;

		vibefs_mount_data_stop(m);
		t1 = vibefs_os_monotime_ns();
		vibefs_mount_freeze(m);
		hold_log("final: data", t0, t1);
		hold_log("final: operations", t1, vibefs_os_monotime_ns());
	}
	vibefs_mount_label_lock(m);
}

static void
rmv_thaw(struct vibefs_mount *m)
{
	vibefs_mount_thaw(m);
	vibefs_mount_data_resume(m);
}

/*
 * The disk may not say what the memory says about where things are: nothing
 * else may be written, or it could be lost at the next mount.
 */
static void
rmv_fail(struct vibefs_mount *m, int error)
{
	vibefs_fs_fence(m->mnt_fs);
	vibefs_cache_abort(m->mnt_cache);
	vibefs_mount_set_failed(m, error);
}

/* The region maps of the disks say what v->map says. */
static int
rmv_persist_map(struct rmv *v)
{
	int error;

	error = vibefs_dmap_sync(v->fs, v->map, v->nr);
	if (error == 0)
		error = vibefs_fs_flush(v->fs);
	if (error != 0)
		rmv_fail(v->m, error);
	return error;
}

/*
 * The topology in memory: the region map v->map and, when dev_gone is
 * given, the disk of that index without a device (its member state is
 * what the caller put in nmem_state, if not 0).
 */
static int
rmv_install(struct rmv *v, int drop_disk, uint32_t member_state)
{
	struct vibefs_fs *fs = v->fs;
	struct vibefs_fs_topo topo;
	struct vibefs_fs_disk *nd;
	struct vibefs_member *nmem;
	struct vibefs_rmap_entry *nmap;
	uint32_t nd_n = fs->fs_ndisks;
	int error;

	/* Normally reserved before the map went to the disk (rmv_reserve). */
	error = rmv_reserve(v);
	if (error != 0)
		return error;
	nd = v->pnd;
	nmem = v->pnm;
	nmap = v->pnmap;
	v->pnd = NULL;
	v->pnm = NULL;
	v->pnmap = NULL;
	memcpy(nd, fs->fs_disks, nd_n * sizeof(*nd));
	memcpy(nmem, fs->fs_members, nd_n * sizeof(*nmem));
	memcpy(nmap, v->map, v->nr * sizeof(*nmap));
	if (drop_disk) {
		nd[v->disk].fd_dev = NULL;
		vibefs_le32_set(&nmem[v->disk].m_state, member_state);
	}
	topo.ft_ndisks = nd_n;
	topo.ft_disks = nd;
	topo.ft_members = nmem;
	topo.ft_nregions = v->nr;
	topo.ft_rmap = nmap;
	vibefs_fs_topo_install(fs, &topo);
	return 0;
}

/*
 * Region t was receiving another one (VIBEFS_REGION_MOVING). It becomes an
 * empty region again: where the other one was, if that one moved; where it
 * is itself, if not. Header and bitmap first, then the entry of the map, so
 * that a stop in between only repeats this. *ne is the new entry. A place
 * at the first region position of a disk keeps the blocks of its map.
 */
static int
move_close(struct vibefs_fs *fs, uint32_t t, struct vibefs_rmap_entry *ne)
{
	const struct vibefs_rmap_entry *e = &fs->fs_rmap[t];
	const struct vibefs_rmap_entry *src =
	    &fs->fs_rmap[vibefs_moving_src(e)];
	struct vibefs_region_img ri;
	struct vibefs_fs_disk *fd;
	struct vibefs_rmap_entry *map;
	uint32_t dev, off = 0, n = 0, nr = fs->fs_nregions;
	int error;

	*ne = *e;
	ne->rm_state = VIBEFS_REGION_ACTIVE;
	memset(ne->rm_reserved, 0, sizeof(ne->rm_reserved));
	vibefs_le64_set(&ne->rm_progress, 0);
	if (vibefs_moving_done(e, src)) {
		vibefs_le32_set(&ne->rm_dev, vibefs_moving_dev(e));
		vibefs_le64_set(&ne->rm_pos, vibefs_moving_pos(e));
		vibefs_le32_set(&ne->rm_size, vibefs_moving_size(e));
	}
	dev = vibefs_le32_get(&ne->rm_dev);
	fd = &fs->fs_disks[dev];
	if (fd->fd_dev == NULL)
		return ENXIO;
	error = vibefs_region_img_init(&ri, t, vibefs_le32_get(&ne->rm_size),
	    fs->fs_full);
	if (error != 0)
		return error;
	if (dmap_within(fs, ne, &off, &n) != 0 && n != 0) {
		vibefs_region_img_mark(&ri,
		    1 + vibefs_bitmap_blocks(fs->fs_full), n);
		vibefs_region_img_mark(&ri, off, n);
	}
	vibefs_region_img_finish(&ri, &fs->fs_meta, 0, 0);
	error = vibefs_region_img_write(&ri, fd->fd_dev, fd->fd_part_off +
	    vibefs_le64_get(&ne->rm_pos) * VIBEFS_META_SIZE);
	vibefs_region_img_free(&ri);
	if (error == 0)
		error = vibefs_fs_flush(fs);
	if (error != 0)
		return error;
	map = vibefs_os_alloc((size_t)nr * sizeof(*map));
	if (map == NULL)
		return ENOMEM;
	memcpy(map, fs->fs_rmap, (size_t)nr * sizeof(*map));
	map[t] = *ne;
	error = vibefs_dmap_sync(fs, map, nr);
	vibefs_os_free(map, (size_t)nr * sizeof(*map));
	if (error == 0)
		error = vibefs_fs_flush(fs);
	return error;
}

void
vibefs_region_moves_finish(struct vibefs_fs *fs)
{
	struct vibefs_rmap_entry ne;
	uint32_t t, fixed = 0;
	int error;

	/*
	 * The maps first: bad copies are rewritten, and slots that a stop
	 * left behind go before anything changes around them.
	 */
	error = vibefs_dmap_repair(fs, &fixed);
	if (error == 0)
		error = vibefs_dmap_sync(fs, fs->fs_rmap, fs->fs_nregions);
	if (error != 0)
		vibefs_os_log(VIBEFS_LOG_WARN, "region maps cannot be "
		    "repaired (errno %d)", error);
	if (fixed != 0)
		vibefs_os_log(VIBEFS_LOG_WARN, "mount: %u block(s) of the "
		    "region maps had a bad or older copy, rewritten", fixed);

	for (t = 1; t < fs->fs_nregions; t++) {
		if (fs->fs_rmap[t].rm_state != VIBEFS_REGION_MOVING)
			continue;
		error = move_close(fs, t, &ne);
		if (error == 0) {
			fs->fs_rmap[t] = ne;
			vibefs_os_log(VIBEFS_LOG_INFO, "region %u: an empty "
			    "region again after a removal that stopped", t);
		} else {
			vibefs_os_log(VIBEFS_LOG_WARN, "region %u cannot be "
			    "made empty again (errno %d)", t, error);
		}
	}
}

/* The same while mounted, the labels held: map and allocator follow. */
static int
rmv_close_move(struct rmv *v, uint32_t t, uint32_t leaving)
{
	struct vibefs_rmap_entry ne;
	int error;

	error = rmv_reserve(v);
	if (error == 0)
		error = move_close(v->fs, t, &ne);
	if (error != 0)
		return error;
	memcpy(v->map, v->fs->fs_rmap, v->nr * sizeof(*v->map));
	v->map[t] = ne;
	error = rmv_install(v, 0, 0);
	if (error != 0)
		return error;
	/* One on the disk that leaves takes nothing new. */
	vibefs_alloc_region_renew(v->alloc, t,
	    vibefs_le32_get(&ne.rm_dev) == leaving ?
	    VIBEFS_REGION_DRAINING : VIBEFS_REGION_ACTIVE);
	return 0;
}

void (*vibefs_ctl_copy_hook)(struct vibefs_mount *m);
int (*vibefs_ctl_reloc_hook)(struct vibefs_mount *m);
void (*vibefs_ctl_phase_hook)(struct vibefs_mount *m, int phase);

static void
rmv_phase(struct rmv *v, uint32_t phase)
{
	struct vibefs_rmjob *j = v->job;

	if (j == NULL)
		return;
	vibefs_mutex_lock(&j->rm_lock);
	j->rm_st.rs_phase = phase;
	if (phase != VIBEFS_RMP_PLAN && j->rm_t0 == 0)
		j->rm_t0 = vibefs_os_monotime_ns();
	vibefs_mutex_unlock(&j->rm_lock);
	if (vibefs_ctl_phase_hook != NULL)
		vibefs_ctl_phase_hook(v->m, (int)phase);
}

/* ECANCELED if a cancel was asked for. */
static int
rmv_cancelled(struct rmv *v)
{
	struct vibefs_rmjob *j = v->job;
	int cancel;

	if (j == NULL)
		return 0;
	vibefs_mutex_lock(&j->rm_lock);
	cancel = j->rm_cancel;
	vibefs_mutex_unlock(&j->rm_lock);
	return cancel ? ECANCELED : 0;
}

/*
 * The point of no return: either the cancel is seen here, or from now on it
 * is refused. One lock decides, so no cancel is accepted and then ignored.
 */
static int
rmv_last_cancel(struct rmv *v)
{
	struct vibefs_rmjob *j = v->job;
	int cancel;

	if (j == NULL)
		return 0;
	vibefs_mutex_lock(&j->rm_lock);
	cancel = j->rm_cancel;
	if (!cancel)
		j->rm_st.rs_phase = VIBEFS_RMP_FINISH;
	vibefs_mutex_unlock(&j->rm_lock);
	if (cancel)
		return ECANCELED;
	if (vibefs_ctl_phase_hook != NULL)
		vibefs_ctl_phase_hook(v->m, VIBEFS_RMP_FINISH);
	return 0;
}

/* What was copied so far, for the status. */
static void
rmv_progress(struct rmv *v)
{
	struct vibefs_rmjob *j = v->job;

	if (j == NULL)
		return;
	vibefs_mutex_lock(&j->rm_lock);
	j->rm_st.rs_copied = v->res->rr_bytes;
	vibefs_mutex_unlock(&j->rm_lock);
}

/*
 * What there is to copy: the regions that move whole, and the blocks in use
 * of those emptied file by file.
 */
static void
rmv_total(struct rmv *v, const uint8_t *from, const struct rmv_pair *pairs,
    uint32_t npairs)
{
	struct vibefs_rmjob *j = v->job;
	uint64_t blocks = 0;
	uint32_t r, i, used, nfree;

	if (j == NULL)
		return;
	for (i = 0; i < npairs; i++)
		blocks += vibefs_le32_get(&v->map[pairs[i].src].rm_size);
	for (r = 0; r < v->nr; r++)
		if (from[r] && vibefs_alloc_region_used(v->alloc, r, &used,
		    &nfree) == 0)
			blocks += used;
	vibefs_mutex_lock(&j->rm_lock);
	j->rm_st.rs_total = blocks * VIBEFS_META_SIZE;
	vibefs_mutex_unlock(&j->rm_lock);
}

/*
 * Takes a region to another place while it is read and written: the mirror
 * sends each write to both, and the whole region is copied behind it (the
 * bitmap on the disk would lag what is being written). Returns with the
 * mirror on and the destination flushed; the caller turns it off when the
 * disk says where the region is now, or on an error. The label lock is not
 * held: an operation may need it.
 */
static int
rmv_mirror(struct rmv *v, const struct vibefs_rmap_entry *from,
    uint32_t to_dev, uint64_t to_pos)
{
	struct vibefs_fs *fs = v->fs;
	const struct vibefs_fs_disk *sd = &fs->fs_disks[vibefs_le32_get(
	    &from->rm_dev)];
	const struct vibefs_fs_disk *dd = &fs->fs_disks[to_dev];
	uint64_t len = (uint64_t)vibefs_le32_get(&from->rm_size) *
	    VIBEFS_META_SIZE, off;
	size_t n;
	int error = 0, told = 0;

	vibefs_mirror_start(&fs->fs_mirror, sd->fd_dev, sd->fd_part_off +
	    vibefs_le64_get(&from->rm_pos) * VIBEFS_META_SIZE, dd->fd_dev,
	    dd->fd_part_off + to_pos * VIBEFS_META_SIZE, len);
	for (off = 0; off < len && error == 0; off += n) {
		n = len - off < RMV_XFER ? (size_t)(len - off) : RMV_XFER;
		/* Half way: some of it copied, some of it not. */
		if (!told && off >= len / 2 && vibefs_ctl_copy_hook != NULL) {
			vibefs_ctl_copy_hook(v->m);
			told = 1;
		}
		error = rmv_cancelled(v);
		if (error != 0)
			break;
		error = vibefs_mirror_copy(&fs->fs_mirror, off, v->xfer, n);
		if (error == 0)
			error = vibefs_mirror_error(&fs->fs_mirror);
		if (error == 0 && vibefs_mount_failed(v->m) != 0)
			error = EROFS;
		if (error == 0) {
			v->res->rr_bytes += n;
			rmv_progress(v);
		}
		/*
		 * Not to leave a flush of anyone else with all of the region
		 * to write out.
		 */
		if (error == 0 && (off / RMV_XFER) % RMV_FLUSH == RMV_FLUSH - 1)
			error = vibefs_mirror_flush(&fs->fs_mirror, dd->fd_dev);
	}
	if (error == 0)
		error = vibefs_fs_flush(fs);
	return error;
}

/* Disk and block of the second copy of the critical metadata. */
static int
rmv_crit_home(struct rmv *v, uint32_t *region)
{
	uint32_t blk;

	return region_of(v->fs, v->fs->fs_crit.cr_dev, v->fs->fs_crit.cr_pos,
	    region, &blk);
}

/*
 * The second copy of the critical metadata goes to a place that is not
 * where region 0 is (R31) and is not a region that has been given up:
 * a run of blocks in another region, taken from the allocator and made
 * durable before the labels point to it.
 */
static int
rmv_crit_place(struct rmv *v)
{
	struct vibefs_fs *fs = v->fs;
	struct vibefs_crit *nc = &v->cb->nc;
	struct vibefs_crit_repair *rp = &v->cb->rp;
	vibefs_baddr_t addr, old_addr = 0;
	uint32_t home, r, got, n = fs->fs_crit.cr_blocks, nact = 0, i;
	int need = 0, have_home, error, old_alive = 0;
	uint32_t r0dev = fs->fs_r0_dev;
	uint32_t pass, nareg = 0;

	/* As the file system will be: without the disk that leaves. */
	for (i = 0; i < fs->fs_ndisks; i++)
		nact += i != v->disk && vibefs_le32_get(&fs->fs_members[i].m_state) !=
		    VIBEFS_DEV_REMOVED;
	have_home = rmv_crit_home(v, &home) == 0;
	if (!have_home || v->map[home].rm_state != VIBEFS_REGION_ACTIVE ||
	    vibefs_le32_get(&v->map[home].rm_dev) == v->disk) {
		need = 1;
		old_alive = have_home && v->map[home].rm_state ==
		    VIBEFS_REGION_ACTIVE;
		if (old_alive)
			old_addr = vibefs_baddr(home, (uint32_t)(
			    fs->fs_crit.cr_pos - vibefs_le64_get(
			    &v->map[home].rm_pos)));
	}
	else {
		old_alive = 1;
		old_addr = vibefs_baddr(home, (uint32_t)(fs->fs_crit.cr_pos -
		    vibefs_le64_get(&v->map[home].rm_pos)));
		for (i = 0; i < v->nr; i++)
			nareg += v->map[i].rm_state == VIBEFS_REGION_ACTIVE &&
			    vibefs_le32_get(&v->map[i].rm_dev) != v->disk;
		if ((nact > 1 && fs->fs_crit.cr_dev == r0dev) ||
		    (nact == 1 && nareg > 1 && home == 0))
			need = 1;
	}
	if (!need)
		return 0;

	/* Another disk than region 0's if there is one, else another region. */
	for (pass = 0; pass < 3; pass++) {
		for (r = pass == 2 ? 0 : 1; r < v->nr; r++) {
			const struct vibefs_rmap_entry *e = &v->map[r];

			if (e->rm_state != VIBEFS_REGION_ACTIVE ||
			    vibefs_le32_get(&e->rm_dev) == v->disk ||
			    (have_home && r == home) ||
			    (v->avoid != NULL && v->avoid[r]) ||
			    vibefs_le32_get(&e->rm_size) < 1 + n + 64)
				continue;
			if (pass == 0 && nact > 1 &&
			    vibefs_le32_get(&e->rm_dev) == r0dev)
				continue;
			rmv_txn_enter(v);
			error = vibefs_alloc_blocks(v->alloc,
			    vibefs_baddr(r, vibefs_le32_get(&e->rm_size) -
			    n - 1), n, n, VIBEFS_ALLOC_META, &addr, &got);
			if (error == 0 && (got != n ||
			    vibefs_baddr_region(addr) != r)) {
				vibefs_alloc_free(v->alloc, addr, got,
				    VIBEFS_ALLOC_META);
				error = ENOSPC;
			}
			rmv_txn_leave(v);
			if (error == 0)
				goto found;
		}
	}
	setmsg(v->msg, v->msglen, "no place for the second copy of the "
	    "critical metadata");
	return ENOSPC;

found:
	/* The blocks are taken in the commit before anything points to them. */
	error = rmv_sync(v->m);
	if (error != 0)
		return error;
	memset(nc, 0, sizeof(*nc));
	nc->cr_on = 1;
	nc->cr_dev = vibefs_le32_get(&v->map[vibefs_baddr_region(addr)].rm_dev);
	nc->cr_pos = vibefs_le64_get(&v->map[vibefs_baddr_region(addr)].rm_pos) +
	    vibefs_baddr_block(addr);
	nc->cr_blocks = n;
	nc->cr_ino_addr = fs->fs_crit.cr_ino_addr;
	memcpy(nc->cr_file, fs->fs_crit.cr_file, sizeof(nc->cr_file));
	memset(rp, 0, sizeof(*rp));
	error = vibefs_crit_install(fs, nc, rp);
	if (error == 0 && rp->rp_failed != 0)
		error = rp->rp_error != 0 ? rp->rp_error : EIO;
	if (error != 0) {
		setmsg(v->msg, v->msglen, "second copy of the critical "
		    "metadata: errno %d", error);
		return error;
	}
	vibefs_le32_set(&fs->fs_sb.sb_crit_dev, nc->cr_dev);
	vibefs_le64_set(&fs->fs_sb.sb_crit_pos, nc->cr_pos);
	error = vibefs_mount_labels_write(v->m, VIBEFS_SB_DIRTY);
	if (error != 0) {
		setmsg(v->msg, v->msglen, "writing the labels failed (errno "
		    "%d)", error);
		return error;
	}
	if (old_alive) {
		int on_victim = vibefs_le32_get(&v->map[home].rm_dev) == v->disk;

		/*
		 * A region of the disk that leaves is opened for this free only;
		 * the whole removal runs frozen (no operation allocates in it
		 * meanwhile), and it is closed again right after the sync.
		 */
		if (on_victim)
			(void)vibefs_alloc_region_state(v->alloc, home,
			    VIBEFS_REGION_ACTIVE);
		rmv_txn_enter(v);
		vibefs_alloc_free(v->alloc, old_addr, n, VIBEFS_ALLOC_META);
		rmv_txn_leave(v);
		/* The free takes effect at the sync; only then the region closes. */
		if (on_victim)
			(void)rmv_sync(v->m);
		if (on_victim)
			(void)vibefs_alloc_region_state(v->alloc, home,
			    VIBEFS_REGION_DRAINING);
	}
	v->res->rr_crit_moved++;
	return 0;
}

/* Zeroes the labels and the GPT of a disk that left. */
/*
 * Is there a GPT, and does it hold only the partition of disk dev_uuid?
 * A table with anything else is somebody's: it is left alone.
 */
static int
gpt_only_ours(struct vibefs_dev *dev, const vibefs_uuid_t *dev_uuid)
{
	struct vibefs_gpt_info *gi = vibefs_os_alloc(sizeof(*gi));
	int b, error, ours = 0, other = 0;

	if (gi == NULL)
		return 0;
	for (b = 0; b < 2; b++) {
		error = vibefs_gpt_read(dev, dev->dv_sector, b, gi);
		if (error == 0 && gi->gi_others == 0 &&
		    vibefs_uuid_equal(&gi->gi_part_guid, dev_uuid))
			ours = 1;
		else if (error == 0 || error == ENXIO)
			other = 1;
	}
	vibefs_os_free(gi, sizeof(*gi));
	if (other)
		vibefs_os_log(VIBEFS_LOG_WARN, "%s: the partition table holds "
		    "more than the removed disk: left as it is", dev->dv_name);
	return ours && !other;
}

static int
rmv_wipe(struct vibefs_dev *dev, uint64_t part_off, uint64_t part_blocks,
    const vibefs_uuid_t *dev_uuid)
{
	struct vibefs_gpt_layout gl;
	uint8_t *z;
	uint64_t len, off;
	int error;

	z = vibefs_os_alloc(VIBEFS_LABEL_SIZE);
	if (z == NULL)
		return ENOMEM;
	memset(z, 0, VIBEFS_LABEL_SIZE);
	error = vibefs_dev_write(dev, part_off + (uint64_t)
	    VIBEFS_LABEL_PRIMARY * VIBEFS_META_SIZE, z, VIBEFS_LABEL_SIZE);
	if (error == 0)
		error = vibefs_dev_write(dev, part_off +
		    vibefs_label_backup_pos(part_blocks) * VIBEFS_META_SIZE, z,
		    VIBEFS_LABEL_SIZE);
	if (error == 0)
		error = vibefs_dev_flush(dev);
	/* The GPT: the protective MBR, the header and the entries, twice. */
	if (error == 0 && gpt_only_ours(dev, dev_uuid) &&
	    vibefs_gpt_layout(dev->dv_size, dev->dv_sector, &gl) == 0) {
		uint64_t first = (2 + gl.gl_entry_sectors) * gl.gl_sector;
		uint64_t last = (1 + gl.gl_entry_sectors) * gl.gl_sector;

		for (off = 0; off < first && error == 0; off += len) {
			len = first - off > VIBEFS_LABEL_SIZE ?
			    VIBEFS_LABEL_SIZE : first - off;
			error = vibefs_dev_write(dev, off, z, (size_t)len);
		}
		for (off = dev->dv_size - last; off < dev->dv_size &&
		    error == 0; off += len) {
			len = dev->dv_size - off > VIBEFS_LABEL_SIZE ?
			    VIBEFS_LABEL_SIZE : dev->dv_size - off;
			error = vibefs_dev_write(dev, off, z, (size_t)len);
		}
		if (error == 0)
			error = vibefs_dev_flush(dev);
	}
	vibefs_os_free(z, VIBEFS_LABEL_SIZE);
	return error;
}

struct rmv_devarg {
	uint32_t	disk;
};

static int
rmv_devfn(void *arg, uint32_t blk, struct vibefs_sysfile_block *sf)
{
	uint32_t d = ((const struct rmv_devarg *)arg)->disk;

	if (d / VIBEFS_DEVS_PER_BLOCK != blk)
		return 0;
	sf->sf_u.dev[d % VIBEFS_DEVS_PER_BLOCK].d_state = VIBEFS_DEV_REMOVED;
	return 1;
}

/*
 * A region with data and no empty region to take its place is emptied by
 * content: files, inode chunks and trees move out of it, a batch at a
 * time. Each batch is one transaction, made with the operations held, so
 * the pointer and the old place change together.
 */
#define RELOC_ITEMS	16	/* extents and tree nodes in a batch */
#define RELOC_BLOCKS	1024	/* blocks of data copied in a batch */
#define RELOC_VISITS	512	/* files looked at in a batch */
#define RELOC_CHUNKS	8	/* inode chunks moved in a batch */
#define RELOC_HELD	16
/* What the operations get between two times they are held. */
#define RELOC_PAUSE_NS	(20 * 1000 * 1000ull)
/* A batch must fit a transaction with room to spare. */
#define RELOC_JOURNAL_MIN	256
/* Blocks that an item, with its inode, makes dirty (both places and trees). */
#define RELOC_COST	24

struct rmv_reloc {
	uint64_t	cursor;		/* of the inodes */
	uint64_t	chunk;
	vibefs_ino_t	ino;		/* the one being moved, or 0 */
	/* Deleted files, to put down once the operations run again. */
	struct vibefs_ic *held[RELOC_HELD];
	unsigned	nheld;
	struct vibefs_reloc rl;
	int		files_done, done;
};

static int
rmv_reloc_batch(struct rmv *v, struct rmv_reloc *x)
{
	struct vibefs_mount *m = v->m;
	struct vibefs_fs *fs = v->fs;
	struct vibefs_ic *ic;
	unsigned visits = RELOC_VISITS, n = 0, nlink, room;
	int error;

	x->rl.rl_items = RELOC_ITEMS;
	x->rl.rl_blocks = RELOC_BLOCKS;
	/* At least one data block, whatever its size. */
	if (x->rl.rl_blocks < vibefs_alloc_dpb(v->alloc))
		x->rl.rl_blocks = vibefs_alloc_dpb(v->alloc);
	while (!x->files_done) {
		/* The batch is one transaction: it must fit the journal. */
		room = vibefs_cache_room(m->mnt_cache) / RELOC_COST;
		if (visits != RELOC_VISITS && (room == 0 ||
		    vibefs_cache_wants_commit(m->mnt_cache)))
			return 0;
		if (x->rl.rl_items > room && room != 0)
			x->rl.rl_items = room;
		if (visits == 0 || x->nheld == RELOC_HELD ||
		    x->rl.rl_items == 0 || x->rl.rl_blocks == 0)
			return 0;
		visits--;
		if (x->ino == 0) {
			error = vibefs_alloc_inode_next(v->alloc, &x->cursor,
			    &x->ino);
			if (error == ENOENT) {
				x->files_done = 1;
				break;
			}
			if (error != 0)
				return error;
		}
		error = vibefs_ic_get(m->mnt_ictx, x->ino, &ic);
		if (error != 0) {
			/* A deleted file that went away between batches. */
			if (vibefs_imap_used(&fs->fs_imap, x->ino))
				return error;
			x->ino = 0;
			continue;
		}
		error = vibefs_ic_relocate(ic, &x->rl);
		vibefs_mutex_lock(&ic->ic_lock);
		nlink = vibefs_le32_get(&ic->ic_di.i_nlink);
		vibefs_mutex_unlock(&ic->ic_lock);
		if (nlink == 0)
			x->held[x->nheld++] = ic;
		else
			(void)vibefs_ic_put(ic);
		if (error == EAGAIN)
			return 0;
		if (error != 0)
			return error;
		x->ino = 0;
	}
	for (; x->chunk < vibefs_imap_nchunks(&fs->fs_imap); x->chunk++) {
		if (n == RELOC_CHUNKS || (n != 0 &&
		    (vibefs_cache_wants_commit(m->mnt_cache) ||
		    vibefs_cache_room(m->mnt_cache) < RELOC_COST)))
			return 0;
		error = vibefs_alloc_chunk_move(v->alloc, x->chunk);
		if (error == 0)
			n++;
		else if (error != ENOENT)
			return error;
	}
	if (n != 0)
		return 0;
	/* With what the files of this batch left, or in the next one. */
	room = vibefs_cache_room(m->mnt_cache) / RELOC_COST;
	if (room == 0)
		return 0;
	x->rl.rl_items = room < RELOC_ITEMS ? room : RELOC_ITEMS;
	error = vibefs_sys_relocate(m->mnt_ictx, m->mnt_ictx->ix_orphan_ino,
	    VIBEFS_T_ORPHANS, &x->rl);
	if (error == 0)
		error = vibefs_sys_relocate(m->mnt_ictx,
		    vibefs_le64_get(&fs->fs_sb.sb_subvols), VIBEFS_T_SUBVOLS,
		    &x->rl);
	if (error == 0)
		x->done = 1;
	return error == EAGAIN ? 0 : error;
}

/*
 * The region of a disk that stays, of at least size blocks, that is the
 * cheapest to empty; 0 for none. Not one with system data, nor the one of
 * the second copy of the critical metadata.
 */
static uint32_t
rmv_victim(struct rmv *v, const uint8_t *pin, uint32_t size)
{
	uint32_t r, best = 0, used, nfree, least = UINT32_MAX, home = 0;
	int have = rmv_crit_home(v, &home) == 0;

	for (r = 1; r < v->nr; r++) {
		if (v->map[r].rm_state != VIBEFS_REGION_ACTIVE ||
		    vibefs_le32_get(&v->map[r].rm_dev) == v->disk ||
		    rmv_is_first(v->fs, &v->map[r]) ||
		    vibefs_dmap_room(v->fs, v->map, v->nr,
		    vibefs_le32_get(&v->map[r].rm_dev)) == 0 ||
		    vibefs_le32_get(&v->map[r].rm_size) < size ||
		    pin[r] || v->avoid[r] || (have && r == home) ||
		    vibefs_alloc_region_used(v->alloc, r, &used, &nfree) != 0)
			continue;
		if (used < least) {
			least = used;
			best = r;
		}
	}
	return best;
}

/* Called and left with the lock of the labels held. */
static int
rmv_relocate(struct rmv *v)
{
	uint64_t t0, t1, t2;
	struct vibefs_mount *m = v->m;
	struct rmv_reloc *x;
	int error = 0, e;

	x = vibefs_os_alloc(sizeof(*x));
	if (x == NULL)
		return ENOMEM;
	memset(x, 0, sizeof(*x));
	x->rl.rl_buf = vibefs_os_alloc(VIBEFS_RELOC_BUF * VIBEFS_META_SIZE);
	if (x->rl.rl_buf == NULL) {
		vibefs_os_free(x, sizeof(*x));
		return ENOMEM;
	}
	vibefs_mount_label_unlock(m);
	while (!x->done && error == 0) {
		/* Between two batches: nothing is held. */
		error = rmv_cancelled(v);
		if (error != 0)
			break;
		/* Most of what is dirty goes before the operations stop. */
		error = vibefs_mount_sync(m);
		if (error != 0)
			break;
		t0 = vibefs_os_monotime_ns();
		vibefs_mount_data_stop(m);
		t1 = vibefs_os_monotime_ns();
		vibefs_mount_freeze(m);
		t2 = vibefs_os_monotime_ns();
		if (m->mnt_data_stop == NULL &&
		    vibefs_ictx_pending(m->mnt_ictx) != 0) {
			setmsg(v->msg, v->msglen, "data is still being "
			    "written");
			error = EBUSY;
		}
		/*
		 * The files being deleted in steps cannot be moved: they go
		 * now. One that cannot is left to be moved, as it is.
		 */
		if (error == 0)
			(void)vibefs_ictx_reclaim(m->mnt_ictx);
		/* The first frees what is pending, the second writes that. */
		if (error == 0)
			error = vibefs_mount_sync(m);
		if (error == 0)
			error = vibefs_mount_sync(m);
		if (error == 0) {
			uint64_t cursor = x->cursor, chunk = x->chunk;
			uint64_t moved = x->rl.rl_moved;
			vibefs_ino_t ino = x->ino;
			int files_done = x->files_done;

			vibefs_mount_frozen_txn_enter(m, VIBEFS_TXN_ALL);
			vibefs_cache_strict(m->mnt_cache, 1);
			error = rmv_reloc_batch(v, x);
			/* A batch that did nothing would be the next one. */
			if (error == 0 && !x->done && cursor == x->cursor &&
			    chunk == x->chunk && ino == x->ino &&
			    moved == x->rl.rl_moved &&
			    files_done == x->files_done) {
				setmsg(v->msg, v->msglen, "inode %#llx cannot "
				    "be moved", (unsigned long long)x->ino);
				error = EIO;
			}
			if (vibefs_ctl_reloc_hook != NULL) {
				e = vibefs_ctl_reloc_hook(m);
				if (error == 0)
					error = e;
			}
			/* The copies are on the disks before the pointers. */
			e = vibefs_fs_flush(v->fs);
			if (e != 0)
				vibefs_cache_abort(m->mnt_cache);
			vibefs_mount_txn_leave_n(m, VIBEFS_TXN_ALL);
			if (e == 0)
				e = vibefs_mount_sync(m);
			if (e != 0) {
				/*
				 * Memory says the old places are free and the
				 * disk may not: nothing else may be written.
				 */
				vibefs_mount_set_failed(m, e);
				error = e;
			} else {
				vibefs_cache_strict(m->mnt_cache, 0);
				v->res->rr_bytes += (x->rl.rl_moved - moved) *
				    VIBEFS_META_SIZE;
				rmv_progress(v);
			}
		}
		hold_log("batch: data", t0, t1);
		hold_log("batch: operations", t1, t2);
		hold_log("batch: held", t2, vibefs_os_monotime_ns());
		vibefs_mount_thaw(m);
		vibefs_mount_data_resume(m);
		while (x->nheld > 0) {
			vibefs_mount_txn_enter(m);
			(void)vibefs_ic_put(x->held[--x->nheld]);
			vibefs_mount_txn_leave(m);
		}
		while (vibefs_ictx_reclaim_next(m->mnt_ictx,
		    VIBEFS_RECLAIM_MINE)) {
			vibefs_mount_txn_enter(m);
			(void)vibefs_ictx_reclaim_step(m->mnt_ictx,
			    VIBEFS_RECLAIM_MINE, vibefs_mount_failed(m) != 0);
			vibefs_mount_txn_leave(m);
		}
		if (!x->done && error == 0)
			vibefs_mount_let_in(m, RELOC_PAUSE_NS);
	}
	vibefs_mount_label_lock(m);
	vibefs_os_free(x->rl.rl_buf, VIBEFS_RELOC_BUF * VIBEFS_META_SIZE);
	vibefs_os_free(x, sizeof(*x));
	return error;
}

/* Marks the regions where a system file has data. */
struct rmv_pins {
	uint8_t		*pin;
	uint32_t	nr;
};

static int
rmv_pin(void *arg, vibefs_baddr_t addr)
{
	struct rmv_pins *p = arg;

	if (vibefs_baddr_region(addr) < p->nr)
		p->pin[vibefs_baddr_region(addr)] = 1;
	return 0;
}

static int
rmv_find_pins(struct rmv *v, uint8_t *pin)
{
	static const vibefs_ino_t sys[] = {
	    VIBEFS_SINO_DEVS, VIBEFS_SINO_FSUM, VIBEFS_SINO_LOGS,
	    VIBEFS_SINO_NODES, VIBEFS_SINO_HB, VIBEFS_SINO_JOURNAL };
	struct rmv_pins p;
	unsigned i;
	int error = 0;

	p.pin = pin;
	p.nr = v->nr;
	for (i = 0; i < sizeof(sys) / sizeof(sys[0]) && error == 0; i++) {
		error = vibefs_sys_data_in(v->m->mnt_ictx, sys[i], rmv_pin,
		    &p);
	}
	return error;
}

static int
rmv_cmp_size_desc(const struct vibefs_rmap_entry *map, uint32_t a, uint32_t b)
{
	uint32_t sa = vibefs_le32_get(&map[a].rm_size);
	uint32_t sb = vibefs_le32_get(&map[b].rm_size);

	return sa > sb ? -1 : sa < sb ? 1 : 0;
}

/* mnt_grow_lock and the lock of the labels held; no disk leaves. */
static int
crit_rehome(struct vibefs_mount *m, struct rmv_critbuf *cb)
{
	struct vibefs_remove_result res;
	struct rmv v;
	int error;

	memset(&v, 0, sizeof(v));
	memset(&res, 0, sizeof(res));
	v.m = m;
	v.fs = m->mnt_fs;
	v.alloc = m->mnt_alloc;
	v.disk = UINT32_MAX;
	v.res = &res;
	v.cb = cb;
	v.nr = v.fs->fs_nregions;
	v.map = vibefs_os_alloc(v.nr * sizeof(*v.map));
	if (v.map == NULL)
		return ENOMEM;
	memcpy(v.map, v.fs->fs_rmap, v.nr * sizeof(*v.map));
	error = rmv_crit_place(&v);
	if (error == 0 && res.rr_crit_moved != 0)
		error = rmv_sync(m);
	vibefs_os_free(v.map, v.nr * sizeof(*v.map));
	return error;
}

int
vibefs_mount_crit_place(struct vibefs_mount *m)
{
	struct rmv_critbuf *cb;
	int error;

	cb = vibefs_os_alloc(sizeof(*cb));
	if (cb == NULL)
		return ENOMEM;
	vibefs_mutex_lock(&m->mnt_grow_lock);
	if (vibefs_mount_removing(m))
		error = EBUSY;
	else if (vibefs_mount_rdonly(m) || m->mnt_alloc == NULL ||
	    vibefs_mount_failed(m) != 0)
		error = EROFS;
	else {
		vibefs_mount_label_lock(m);
		error = crit_rehome(m, cb);
		vibefs_mount_label_unlock(m);
	}
	vibefs_mutex_unlock(&m->mnt_grow_lock);
	vibefs_os_free(cb, sizeof(*cb));
	return error;
}

/* Will what has to move file by file fit in what stays? */
static int
rmv_room(struct rmv *v, const uint8_t *from, const struct rmv_pair *pairs,
    uint32_t npairs, int evacuate)
{
	uint64_t take = 0, room = 0, kept;
	uint32_t r, i, used, nfree;

	for (r = 0; r < v->nr; r++) {
		if (v->map[r].rm_state != VIBEFS_REGION_ACTIVE ||
		    vibefs_alloc_region_used(v->alloc, r, &used, &nfree) != 0)
			continue;
		if (from[r])
			take += used;
		else if (v->avoid[r])
			continue;
		else if (vibefs_le32_get(&v->map[r].rm_dev) != v->disk)
			room += nfree;
		else if (!evacuate)
			/* Free again once it is copied. */
			for (i = 0; i < npairs; i++)
				if (pairs[i].src == r)
					room += nfree;
	}
	kept = vibefs_alloc_kept(v->alloc);
	room = room > kept ? room - kept : 0;
	if (room >= take + take / 64 + 256)
		return 0;
	setmsg(v->msg, v->msglen, "the other disks have no room for the data "
	    "of disk %u: %llu blocks to move, %llu free", v->disk,
	    (unsigned long long)take, (unsigned long long)room);
	return ENOSPC;
}

/* Moves out, file by file, what the regions of from[] hold. */
static int
rmv_empty(struct rmv *v, const uint8_t *from)
{
	uint32_t r;
	int error;

	error = rmv_relocate(v);
	if (error == 0)
		error = rmv_sync(v->m);
	if (error == 0)
		error = rmv_sync(v->m);
	if (error != 0) {
		if (v->msg[0] == '\0')
			setmsg(v->msg, v->msglen, "moving the data: errno %d",
			    error);
		return error;
	}
	for (r = 0; r < v->nr; r++)
		if (from[r] && !vibefs_alloc_region_empty(v->alloc, r,
		    dmap_within(v->fs, &v->map[r], NULL, NULL))) {
			setmsg(v->msg, v->msglen, "region %u still holds "
			    "data; run vibefsck", r);
			return EBUSY;
		}
	return 0;
}

/*
 * The blocks that the map of the disk that region s left took in it are
 * freed; then the map stops saying that they are dead. s takes nothing new
 * until then.
 */
static int
rmv_dead_free(struct rmv *v, uint32_t s)
{
	int error;

	if (!vibefs_is_dead_map(vibefs_le64_get(&v->map[s].rm_progress)))
		return 0;
	rmv_txn_enter(v);
	error = vibefs_alloc_dead_free(v->alloc, s,
	    vibefs_le64_get(&v->map[s].rm_progress));
	rmv_txn_leave(v);
	if (error == 0)
		error = rmv_sync(v->m);
	if (error == 0)
		error = rmv_reserve(v);
	if (error != 0)
		return error;
	vibefs_le64_set(&v->map[s].rm_progress, 0);
	error = rmv_persist_map(v);
	if (error == 0)
		error = rmv_install(v, 0, 0);
	return error;
}

/*
 * The removal itself. remove_begin has set rm_running, which keeps grow,
 * freeze, remount, TRIM and another removal out until remove_end.
 */
static int
remove_run(struct vibefs_mount *m, const struct vibefs_remove_args *a,
    struct vibefs_remove_result *res, char *msg, size_t msglen)
{
	struct vibefs_fs *fs = m->mnt_fs;
	struct vibefs_alloc *alloc;
	struct rmv v;
	struct rmv_pair *pairs = NULL;
	struct rmv_devarg da;
	uint32_t *need = NULL, *donors = NULL;
	struct vibefs_dev *gone = NULL;
	uint64_t gone_off = 0, gone_blocks = 0;
	vibefs_uuid_t gone_uuid;
	uint32_t r, i, j, nneed = 0, ndon = 0, d = a->ra_disk, nact = 0;
	uint32_t npairs = 0, nreloc = 0;
	uint8_t *from = NULL, *pin = NULL;
	unsigned room;
	int pending = 0;	/* regions given up in memory only */
	int can_reloc = 0, evacuate = 0;
	int error = 0, locked = 0, frozen = 0, drained = 0;
	int crit_on_victim = 0;
	uint32_t crit_region = 0;

	memset(&v, 0, sizeof(v));
	memset(res, 0, sizeof(*res));
	v.m = m;
	v.fs = fs;
	v.disk = d;
	v.res = res;
	v.msg = msg;
	v.msglen = msglen;
	v.job = (a->ra_flags & VIBEFS_REMOVE_DRYRUN) != 0 ? NULL : &m->mnt_rm;
	rmv_phase(&v, VIBEFS_RMP_PLAN);
	alloc = m->mnt_alloc;
	v.alloc = alloc;
	if (vibefs_mount_rdonly(m) || alloc == NULL) {
		setmsg(msg, msglen, "the file system is mounted read-only");
		error = EROFS;
		goto out;
	}
	if (vibefs_mount_frozen(m)) {
		setmsg(msg, msglen, "the file system is frozen");
		error = EBUSY;
		goto out;
	}
	/* With data hooks the writes are stopped instead: rmv_freeze. */
	if (m->mnt_data_stop == NULL &&
	    vibefs_ictx_pending(m->mnt_ictx) != 0) {
		setmsg(msg, msglen, "data is still being written");
		error = EBUSY;
		goto out;
	}
	if (vibefs_mount_failed(m) != 0) {
		error = EROFS;
		setmsg(msg, msglen, "the file system is read-only after a "
		    "failure (errno %d); mount it again", vibefs_mount_failed(m));
		goto out;
	}
	if (d >= fs->fs_ndisks || vibefs_le32_get(&fs->fs_members[d].m_state) ==
	    VIBEFS_DEV_REMOVED) {
		setmsg(msg, msglen, "disk %u is not a member", d);
		error = EINVAL;
		goto out;
	}
	for (i = 0; i < fs->fs_ndisks; i++)
		nact += vibefs_le32_get(&fs->fs_members[i].m_state) !=
		    VIBEFS_DEV_REMOVED;
	if (nact < 2) {
		setmsg(msg, msglen, "it is the only disk of the file system");
		error = EINVAL;
		goto out;
	}
	if (fs->fs_disks[d].fd_dev == NULL) {
		setmsg(msg, msglen, "disk %u is not present", d);
		error = ENXIO;
		goto out;
	}
	v.nr = fs->fs_nregions;
	v.map = vibefs_os_alloc(v.nr * sizeof(*v.map));
	v.buf = vibefs_os_alloc(VIBEFS_META_SIZE);
	v.avoid = vibefs_os_alloc(v.nr);
	v.xfer = vibefs_os_alloc(RMV_XFER);
	v.cb = vibefs_os_alloc(sizeof(*v.cb));
	pairs = vibefs_os_alloc((v.nr + 1) * sizeof(*pairs));
	need = vibefs_os_alloc((v.nr + 1) * sizeof(*need));
	donors = vibefs_os_alloc((v.nr + 1) * sizeof(*donors));
	from = vibefs_os_alloc(v.nr);
	pin = vibefs_os_alloc(v.nr);
	if (from != NULL)
		memset(from, 0, v.nr);
	if (pin != NULL)
		memset(pin, 0, v.nr);
	if (v.avoid != NULL)
		memset(v.avoid, 0, v.nr);
	if (v.avoid == NULL || v.map == NULL || v.buf == NULL || v.xfer == NULL ||
	    v.cb == NULL || pairs == NULL ||
	    need == NULL || donors == NULL || from == NULL || pin == NULL) {
		setmsg(msg, msglen, "out of memory");
		error = ENOMEM;
		goto out;
	}
	vibefs_mount_label_lock(m);
	locked = 1;
	memcpy(v.map, fs->fs_rmap, v.nr * sizeof(*v.map));

	/*
	 * A region still waiting from a removal that stopped is made empty
	 * first: the map may not change around it.
	 */
	for (r = 1; r < v.nr; r++) {
		if (fs->fs_rmap[r].rm_state != VIBEFS_REGION_MOVING)
			continue;
		error = rmv_close_move(&v, r, UINT32_MAX);
		if (error != 0) {
			setmsg(msg, msglen, "region %u could not be made "
			    "empty again (errno %d)", r, error);
			goto out;
		}
	}

	/* 1. Nothing new goes to the regions of the disk. */
	for (r = 0; r < v.nr; r++)
		if (v.map[r].rm_state == VIBEFS_REGION_ACTIVE &&
		    vibefs_le32_get(&v.map[r].rm_dev) == d)
			(void)vibefs_alloc_region_state(alloc, r,
			    VIBEFS_REGION_DRAINING);
	drained = 1;
	error = rmv_sync(m);
	if (error != 0) {
		setmsg(msg, msglen, "sync failed (errno %d)", error);
		goto out;
	}
	/* The second copy of the critical metadata does not stay on that disk. */
	{
		uint32_t home = 0;

		crit_on_victim = rmv_crit_home(&v, &home) == 0 &&
		    vibefs_le32_get(&v.map[home].rm_dev) == d;
		crit_region = home;
	}

	/* 2. The plan: the regions that hold data need an empty place. */
	for (r = 0; r < v.nr; r++) {
		if (v.map[r].rm_state != VIBEFS_REGION_ACTIVE ||
		    vibefs_le32_get(&v.map[r].rm_dev) != d)
			continue;
		/* The second copy of the critical metadata goes elsewhere first. */
		/* So do the blocks of the inode map and of its index. */
		if (r == 0 || !vibefs_alloc_region_empty(alloc, r,
		    vibefs_alloc_map_blocks(alloc, r) +
		    dmap_within(fs, &v.map[r], NULL, NULL) +
		    (crit_on_victim && r == crit_region ?
		    fs->fs_crit.cr_blocks : 0)))
			need[nneed++] = r;
	}
	if (nneed != 0) {
		uint32_t crit_home;
		int have = rmv_crit_home(&v, &crit_home) == 0;

		for (r = 1; r < v.nr; r++) {
			if (v.map[r].rm_state != VIBEFS_REGION_ACTIVE ||
			    vibefs_le32_get(&v.map[r].rm_dev) == d ||
			    (have && r == crit_home) ||
			    /* The map of its disk stays where it is. */
			    rmv_is_first(fs, &v.map[r]) ||
			    vibefs_dmap_room(fs, v.map, v.nr,
			    vibefs_le32_get(&v.map[r].rm_dev)) == 0 ||
			    !vibefs_alloc_region_empty(alloc, r, 0))
				continue;
			donors[ndon++] = r;
		}
		/* Largest first; each takes the smallest place that fits. */
		for (i = 1; i < nneed; i++) {
			uint32_t t = need[i];

			for (j = i; j > 0 &&
			    rmv_cmp_size_desc(v.map, need[j - 1], t) > 0; j--)
				need[j] = need[j - 1];
			need[j] = t;
		}
		for (i = 1; i < ndon; i++) {
			uint32_t t = donors[i];

			for (j = i; j > 0 && vibefs_le32_get(
			    &v.map[donors[j - 1]].rm_size) >
			    vibefs_le32_get(&v.map[t].rm_size); j--)
				donors[j] = donors[j - 1];
			donors[j] = t;
		}
		/* What can only move as a whole gets its place first. */
		error = rmv_find_pins(&v, pin);
		if (error != 0) {
			setmsg(msg, msglen, "reading the system files: errno "
			    "%d", error);
			goto out;
		}
		pin[0] = 1;
		for (i = 0, j = 0; i < nneed; i++)
			if (pin[need[i]]) {
				uint32_t t = need[i], k;

				for (k = i; k > j; k--)
					need[k] = need[k - 1];
				need[j++] = t;
			}
		can_reloc =
		    vibefs_journal_size(m->mnt_journal) >= RELOC_JOURNAL_MIN;
		for (i = 0; i < nneed; i++) {
			uint32_t size = vibefs_le32_get(
			    &v.map[need[i]].rm_size);

			/* The smallest place that fits: what is left over of a
			 * bigger one is lost until the end of the removal. */
			{
				uint32_t best = ndon, bs = UINT32_MAX;

				for (j = 0; j < ndon; j++) {
					uint32_t ds;

					if (donors[j] == UINT32_MAX)
						continue;
					ds = vibefs_le32_get(
					    &v.map[donors[j]].rm_size);
					if (ds >= size && ds < bs) {
						best = j;
						bs = ds;
					}
				}
				j = best;
			}
			if (j < ndon) {
				pairs[npairs].src = need[i];
				pairs[npairs++].dst = donors[j];
				v.avoid[donors[j]] = 1;
				donors[j] = UINT32_MAX;
			} else if (can_reloc && !pin[need[i]]) {
				from[need[i]] = 1;
				nreloc++;
			} else if (can_reloc && (r = rmv_victim(&v, pin, size))
			    != 0) {
				/*
				 * No empty region, which this one needs: the
				 * least used of another disk is emptied for it.
				 */
				pairs[npairs].src = need[i];
				pairs[npairs++].dst = r;
				v.avoid[r] = 1;
				from[r] = 1;
				nreloc++;
				evacuate = 1;
			} else {
				setmsg(msg, msglen, "%u regions of disk %u "
				    "hold data and only %u empty regions of the "
				    "other disks can take their place%s", nneed,
				    d, ndon, can_reloc ? ", and none of the "
				    "others can be emptied" : "; the "
				    "journal is too small to move the data "
				    "file by file");
				error = ENOSPC;
				goto out;
			}
		}
	}
	if (nreloc != 0) {
		error = rmv_room(&v, from, pairs, npairs, evacuate);
		if (error != 0)
			goto out;
	}
	res->rr_regions_moved = npairs;
	if (a->ra_flags & VIBEFS_REMOVE_DRYRUN) {
		for (r = 0; r < v.nr; r++)
			if (v.map[r].rm_state == VIBEFS_REGION_ACTIVE &&
			    vibefs_le32_get(&v.map[r].rm_dev) == d)
				res->rr_regions_retired++;
		res->rr_regions_retired -= npairs;
		goto out;
	}
	error = rmv_cancelled(&v);
	if (error != 0)
		goto out;
	if (crit_on_victim) {
		error = rmv_crit_place(&v);
		if (error == 0)
			error = rmv_sync(m);
		if (error != 0)
			goto out;
	}
	j = nreloc;
	for (i = 0; i < npairs; i++) {
		r = pairs[i].dst;
		(void)vibefs_alloc_region_state(alloc, r,
		    VIBEFS_REGION_DRAINING);
		/* Written to since the plan, the operations running. */
		if (!from[r] && can_reloc && !pin[r] &&
		    !vibefs_alloc_region_empty(alloc, r,
		    vibefs_alloc_map_blocks(alloc, r))) {
			from[r] = 1;
			nreloc++;
			evacuate = 1;
		}
	}
	if (nreloc != j) {
		error = rmv_room(&v, from, pairs, npairs, evacuate);
		if (error != 0)
			goto out;
	}
	rmv_total(&v, from, pairs, npairs);
	/*
	 * The inode map leaves the regions that are not copied whole, one
	 * map block in each transaction.
	 */
	vibefs_mount_label_unlock(m);
	rmv_phase(&v, VIBEFS_RMP_FILES);
	for (r = 1; r < v.nr && error == 0; r++) {
		uint32_t cursor = 0;

		for (i = 0; i < npairs && pairs[i].dst != r; i++)
			;
		if (v.map[r].rm_state != VIBEFS_REGION_ACTIVE ||
		    (vibefs_le32_get(&v.map[r].rm_dev) != d && !from[r] &&
		    i == npairs))
			continue;
		for (i = 0; i < npairs && pairs[i].src != r; i++)
			;
		if (i < npairs || vibefs_alloc_map_blocks(alloc, r) == 0)
			continue;
		while (error == 0) {
			error = rmv_cancelled(&v);
			if (error != 0)
				break;
			vibefs_mount_txn_enter(m);
			error = vibefs_alloc_map_move(alloc, r, v.avoid,
			    &cursor);
			vibefs_mount_txn_leave(m);
		}
		if (error == ENOENT)
			error = 0;
	}
	vibefs_mount_label_lock(m);
	if (error == 0)
		error = rmv_sync(m);
	if (error != 0) {
		setmsg(msg, msglen, "moving the inode map: errno %d", error);
		goto out;
	}

	/* A place that has to be emptied is, before anything is copied. */
	if (evacuate) {
		for (i = 0; i < npairs; i++)
			vibefs_alloc_region_keep(alloc, pairs[i].src, 1);
		error = rmv_empty(&v, from);
		for (i = 0; i < npairs; i++)
			vibefs_alloc_region_keep(alloc, pairs[i].src, 0);
		if (error != 0)
			goto out;
	}

	/*
	 * 3. Each region with data takes the place of an empty one, while the
	 * operations run.
	 */
	room = vibefs_alloc_region_cost(alloc) + VIBEFS_TXN_FULL;
	for (i = 0; i < npairs; i++) {
		uint32_t s = pairs[i].src, t = pairs[i].dst, home;
		struct vibefs_rmap_entry old_s = v.map[s], old_t = v.map[t];
		uint64_t cpos = fs->fs_crit.cr_pos;
		int crit_in = rmv_crit_home(&v, &home) == 0 && home == s;

		error = rmv_cancelled(&v);
		if (error != 0)
			goto out;
		rmv_phase(&v, VIBEFS_RMP_REGIONS);
		error = rmv_sync(m);
		/* What an operation freed there waits for a second one. */
		if (error == 0 && !vibefs_alloc_region_empty(alloc, t, 0))
			error = rmv_sync(m);
		if (error != 0)
			goto out;
		if (!vibefs_alloc_region_empty(alloc, t, 0)) {
			setmsg(msg, msglen, "region %u was not empty", t);
			error = EBUSY;
			goto out;
		}
		/* The place is given up before anything is written there. */
		error = rmv_reserve(&v);
		if (error != 0) {
			setmsg(msg, msglen, "out of memory");
			goto out;
		}
		/* Reversible: nothing is lost if this stops half way. */
		vibefs_moving_set(&v.map[t], s, &old_s);
		error = rmv_persist_map(&v);
		if (error == 0)
			error = rmv_install(&v, 0, 0);
		if (error != 0) {
			v.map[t] = old_t;
			goto out;
		}
		/* Closed to the allocator while it is being written over. */
		(void)vibefs_alloc_region_state(alloc, t, VIBEFS_REGION_RETIRED);

		vibefs_mount_label_unlock(m);
		error = rmv_mirror(&v, &old_s, vibefs_le32_get(&old_t.rm_dev),
		    vibefs_le64_get(&old_t.rm_pos));
		if (error != 0) {
			vibefs_mirror_stop(&fs->fs_mirror);
			vibefs_mount_label_lock(m);
			setmsg(msg, msglen, "copying region %u: errno %d", s,
			    error);
			goto out;
		}
		/*
		 * The switch, as an operation, which a freeze of the file
		 * system waits for and holds back.
		 */
		vibefs_mount_txn_enter_n(m, room);
		vibefs_mount_label_lock(m);
		/* The region is where the copy is. */
		v.map[s].rm_dev = old_t.rm_dev;
		v.map[s].rm_pos = old_t.rm_pos;
		/* All of it: no block is left over. */
		v.map[s].rm_size = old_t.rm_size;
		/* The map of the disk stays behind: here it is dead. */
		{
			uint32_t off = 0, n = 0;

			if (dmap_within(fs, &old_s, &off, &n) != 0 && n != 0)
				vibefs_le64_set(&v.map[s].rm_progress,
				    vibefs_dead_map(off, n));
		}
		error = rmv_reserve(&v);
		if (error != 0) {
			v.map[s] = old_s;
			setmsg(msg, msglen, "out of memory");
			goto done;
		}
		/*
		 * The disk says so first, with the writes going to both, and
		 * only then the memory. From here the destination counts: an
		 * error of it ends the move now, or reaches who wrote. The
		 * map of region 0 is in region 0: the new place says it
		 * before the old one does, for a stop in between.
		 */
		error = vibefs_mirror_commit(&fs->fs_mirror);
		if (error != 0) {
			v.map[s] = old_s;
			setmsg(msg, msglen, "writing region %u: errno %d", s,
			    error);
			goto done;
		}
		vibefs_mirror_ordered(&fs->fs_mirror, 1);
		error = rmv_persist_map(&v);
		vibefs_mirror_ordered(&fs->fs_mirror, 0);
		if (error == 0)
			error = rmv_install(&v, 0, 0);
		if (error != 0) {
			setmsg(msg, msglen, "region map: errno %d", error);
			goto done;
		}
		/* If it cannot now, one of the next syncs does. */
		if (vibefs_le32_get(&old_t.rm_size) !=
		    vibefs_le32_get(&old_s.rm_size) &&
		    vibefs_alloc_region_extend(alloc, s,
		    vibefs_le32_get(&old_t.rm_size)) != 0)
			vibefs_os_log(VIBEFS_LOG_WARN, "region %u: the rest of "
			    "its new place is taken later", s);
		if (s == 0) {
			vibefs_le32_set(&fs->fs_sb.sb_region0_dev,
			    vibefs_le32_get(&old_t.rm_dev));
			vibefs_le64_set(&fs->fs_sb.sb_region0_pos,
			    vibefs_le64_get(&old_t.rm_pos));
			fs->fs_r0_dev = vibefs_le32_get(&old_t.rm_dev);
			fs->fs_r0_pos = vibefs_le64_get(&old_t.rm_pos);
			/* These two are part of what each disk keeps of its own. */
			for (j = 0; j < fs->fs_ndisks; j++) {
				struct vibefs_sb *ds = &fs->fs_disks[j].fd_sb;

				vibefs_le32_set(&ds->sb_region0_dev,
				    fs->fs_r0_dev);
				vibefs_le64_set(&ds->sb_region0_pos,
				    fs->fs_r0_pos);
			}
		}
		if (crit_in) {
			struct vibefs_crit *nc = &v.cb->nc;
			struct vibefs_crit_repair *rp = &v.cb->rp;

			memset(nc, 0, sizeof(*nc));
			nc->cr_on = 1;
			nc->cr_dev = vibefs_le32_get(&old_t.rm_dev);
			nc->cr_pos = vibefs_le64_get(&old_t.rm_pos) + (cpos -
			    vibefs_le64_get(&old_s.rm_pos));
			nc->cr_blocks = fs->fs_crit.cr_blocks;
			nc->cr_ino_addr = fs->fs_crit.cr_ino_addr;
			memcpy(nc->cr_file, fs->fs_crit.cr_file,
			    sizeof(nc->cr_file));
			memset(rp, 0, sizeof(*rp));
			error = vibefs_crit_install(fs, nc, rp);
			if (error == 0 && rp->rp_failed != 0)
				error = rp->rp_error != 0 ? rp->rp_error : EIO;
			if (error != 0) {
				setmsg(msg, msglen, "second copy of the "
				    "critical metadata: errno %d", error);
				rmv_fail(m, error);
				goto done;
			}
			vibefs_le32_set(&fs->fs_sb.sb_crit_dev, nc->cr_dev);
			vibefs_le64_set(&fs->fs_sb.sb_crit_pos, nc->cr_pos);
		}
		/* The labels say where region 0 and the second copy are. */
		if (s == 0 || crit_in) {
			error = vibefs_mount_labels_write(m, VIBEFS_SB_DIRTY);
			if (error != 0) {
				setmsg(msg, msglen, "writing the labels failed "
				    "(errno %d)", error);
				rmv_fail(m, error);
				goto done;
			}
		}
		res->rr_regions_copied++;
done:
		/*
		 * The transfers that may use the old place end before the
		 * writes stop going there and before it is anyone's again.
		 */
		vibefs_mirror_drain(&fs->fs_mirror);
		/* The disk says the new place: a write lost there counts. */
		if (error == 0 && vibefs_mirror_error(&fs->fs_mirror) != 0) {
			error = vibefs_mirror_error(&fs->fs_mirror);
			setmsg(msg, msglen, "writing region %u: errno %d", s,
			    error);
			rmv_fail(m, error);
		}
		vibefs_mirror_stop(&fs->fs_mirror);
		vibefs_mount_label_unlock(m);
		vibefs_mount_txn_leave_n(m, room);
		vibefs_mount_label_lock(m);
		if (error != 0)
			goto out;
		error = rmv_dead_free(&v, s);
		if (error != 0) {
			setmsg(msg, msglen, "region %u: errno %d", s, error);
			goto out;
		}
		/* It is on a disk that stays: the allocator may use it again. */
		(void)vibefs_alloc_region_state(alloc, s, VIBEFS_REGION_ACTIVE);
		/* The place it left is the empty region now. */
		error = rmv_close_move(&v, t, d);
		if (error != 0) {
			setmsg(msg, msglen, "region %u could not be made empty "
			    "again (errno %d)", t, error);
			goto out;
		}
		v.avoid[t] = 1;
	}

	/* The regions that nothing could take the place of. */
	if (nreloc != 0 && !evacuate) {
		rmv_phase(&v, VIBEFS_RMP_FILES);
		error = rmv_empty(&v, from);
		if (error != 0)
			goto out;
	}

	/* 4. What is left of the disk holds nothing. */
	error = rmv_last_cancel(&v);
	if (error != 0)
		goto out;
	rmv_freeze(m);
	frozen = v.frozen = 1;
	error = rmv_sync(m);
	if (error != 0)
		goto out;
	error = rmv_reserve(&v);
	if (error != 0) {
		setmsg(msg, msglen, "out of memory");
		goto out;
	}
	/*
	 * The second copy of the critical metadata: not on a place that goes.
	 * Before anything is given up, so that a failure here costs nothing.
	 */
	error = rmv_crit_place(&v);
	if (error != 0)
		goto out;
	error = rmv_sync(m);
	if (error != 0)
		goto out;
	for (r = 0; r < v.nr; r++) {
		if (v.map[r].rm_state != VIBEFS_REGION_ACTIVE ||
		    vibefs_le32_get(&v.map[r].rm_dev) != d)
			continue;
		if (!vibefs_alloc_region_empty(alloc, r,
		    dmap_within(fs, &v.map[r], NULL, NULL))) {
			setmsg(msg, msglen, "region %u still holds data", r);
			error = EBUSY;
			goto out;
		}
		v.map[r].rm_state = VIBEFS_REGION_RETIRED;
		res->rr_regions_retired++;
	}
	/*
	 * In memory only. On the disks they go after the disk has left: a
	 * stop before that must find a member with all its regions.
	 */
	pending = 1;
	error = rmv_install(&v, 0, 0);
	if (error != 0) {
		setmsg(msg, msglen, "region map: errno %d", error);
		goto out;
	}
	for (r = 0; r < v.nr; r++)
		if (v.map[r].rm_state == VIBEFS_REGION_RETIRED)
			(void)vibefs_alloc_region_state(alloc, r,
			    VIBEFS_REGION_RETIRED);
	error = rmv_sync(m);
	if (error != 0)
		goto out;

	/* 5. The disk leaves: device table, member list, labels. */
	error = rmv_reserve(&v);
	if (error != 0) {
		setmsg(msg, msglen, "out of memory");
		goto out;
	}
	da.disk = d;
	error = sysfile_edit(fs, VIBEFS_CRIT_K_DEVS,
	    fs->fs_crit.cr_file[VIBEFS_CRIT_DEVS].cf_nblocks, rmv_devfn, &da,
	    v.buf);
	/* On the disk before the labels say the same. */
	if (error == 0)
		error = vibefs_fs_flush(fs);
	if (error != 0) {
		setmsg(msg, msglen, "device table: errno %d", error);
		goto out;
	}
	gone = fs->fs_disks[d].fd_dev;
	gone_uuid = fs->fs_members[d].m_dev_uuid;
	gone_off = fs->fs_disks[d].fd_part_off;
	gone_blocks = fs->fs_disks[d].fd_part_blocks;
	error = rmv_install(&v, 1, VIBEFS_DEV_REMOVED);
	if (error != 0) {
		gone = NULL;
		goto out;
	}
	/* A flush that began before still has the disk. */
	vibefs_mirror_drain(&fs->fs_mirror);
	error = vibefs_mount_labels_write(m, VIBEFS_SB_DIRTY);
	if (error != 0) {
		setmsg(msg, msglen, "writing the labels failed (errno %d)",
		    error);
		goto out;
	}
	/*
	 * The device table goes to disk before the disk is erased: a stop
	 * after the erase must not meet a table that still lists the disk.
	 */
	error = rmv_sync(m);
	/* The labels no longer list it: now its regions go. */
	if (error == 0)
		error = rmv_persist_map(&v);
	if (error == 0)
		pending = 0;
	if (error != 0) {
		setmsg(msg, msglen, "the device table could not be written "
		    "(errno %d): the disk was not erased", error);
		goto out;
	}
	rmv_thaw(m);
	frozen = 0;

	/* 6. Nothing there says that a file system lived on it. */
	error = rmv_wipe(gone, gone_off, gone_blocks, &gone_uuid);
	if (error != 0)
		setmsg(msg, msglen, "the disk left the file system but could "
		    "not be wiped (errno %d): unmount and run \"vibefsctl "
		    "remove -r\" for it again", error);
	else
		res->rr_wiped = 1;
	res->rr_done = 1;
	drained = 0;

out:
	/*
	 * Memory gave up regions that the disks still have: nothing more is
	 * written from it. The next mount reads what is true.
	 */
	if (pending)
		rmv_fail(m, error != 0 ? error : EIO);
	if (frozen)
		rmv_thaw(m);
	if (drained && !res->rr_done && vibefs_mount_failed(m) == 0) {
		/* A region that was receiving another one is a region again. */
		for (r = 1; locked && r < v.nr; r++)
			if (fs->fs_rmap[r].rm_state == VIBEFS_REGION_MOVING &&
			    rmv_close_move(&v, r, UINT32_MAX) != 0)
				vibefs_os_log(VIBEFS_LOG_WARN, "region %u: the next "
				    "mount makes it empty again", r);
		/* What was not given up is the allocator's again. */
		for (r = 0; r < v.nr; r++)
			if (fs->fs_rmap[r].rm_state == VIBEFS_REGION_ACTIVE)
				(void)vibefs_alloc_region_state(alloc, r,
				    VIBEFS_REGION_ACTIVE);
		/*
		 * The second copy of the critical metadata may have been
		 * brought to the disk of region 0: with the disk staying, it
		 * goes to another again. So it does if a region that moved took
		 * region 0 to the disk that holds it.
		 */
		if ((res->rr_crit_moved != 0 || res->rr_regions_copied != 0) &&
		    locked)
			(void)crit_rehome(m, v.cb);
	}
	rmv_unreserve(&v);
	if (locked)
		vibefs_mount_label_unlock(m);
	if (v.cb != NULL)
		vibefs_os_free(v.cb, sizeof(*v.cb));
	if (v.map != NULL)
		vibefs_os_free(v.map, v.nr * sizeof(*v.map));
	if (v.buf != NULL)
		vibefs_os_free(v.buf, VIBEFS_META_SIZE);
	if (v.avoid != NULL)
		vibefs_os_free(v.avoid, v.nr);
	if (v.xfer != NULL)
		vibefs_os_free(v.xfer, RMV_XFER);
	if (pairs != NULL)
		vibefs_os_free(pairs, (v.nr + 1) * sizeof(*pairs));
	if (need != NULL)
		vibefs_os_free(need, (v.nr + 1) * sizeof(*need));
	if (donors != NULL)
		vibefs_os_free(donors, (v.nr + 1) * sizeof(*donors));
	if (from != NULL)
		vibefs_os_free(from, v.nr);
	if (pin != NULL)
		vibefs_os_free(pin, v.nr);
	return error;
}

/* The device of disk d, or NULL. It stays valid until the unmount. */
static struct vibefs_dev *
disk_dev(struct vibefs_mount *m, uint32_t d)
{
	struct vibefs_fs *fs = m->mnt_fs;
	struct vibefs_dev *dev = NULL;

	vibefs_rwlock_rdlock(&fs->fs_topo);
	if (d < fs->fs_ndisks)
		dev = fs->fs_disks[d].fd_dev;
	vibefs_rwlock_unlock(&fs->fs_topo);
	return dev;
}

const char *
vibefs_mount_disk_name(struct vibefs_mount *m, uint32_t d)
{
	struct vibefs_dev *dev = disk_dev(m, d);

	return dev != NULL ? dev->dv_name : NULL;
}

/*
 * The removal as a job of the mount (vibefs_rmjob.h).
 */

/*
 * Claims the mount for a removal. The lock of TRIM is taken too, so that a
 * step under way ends first; it sees the flag at its next one.
 */
static int
remove_begin(struct vibefs_mount *m, const struct vibefs_remove_args *a,
    char *msg, size_t msglen)
{
	struct vibefs_rmjob *j = &m->mnt_rm;
	const char *name;
	uint32_t id;
	int error = 0;

	vibefs_mutex_lock(&m->mnt_grow_lock);
	vibefs_mutex_lock(&m->mnt_trim_lock);
	name = vibefs_mount_disk_name(m, a->ra_disk);
	vibefs_mutex_lock(&j->rm_lock);
	if (j->rm_running) {
		setmsg(msg, msglen, "a disk is being removed already");
		error = EBUSY;
	} else {
		j->rm_running = 1;
		j->rm_cancel = 0;
		/* A plan is no removal: the status keeps the last one. */
		if ((a->ra_flags & VIBEFS_REMOVE_DRYRUN) == 0) {
			id = j->rm_st.rs_id + 1;
			memset(&j->rm_st, 0, sizeof(j->rm_st));
			j->rm_st.rs_id = id;
			j->rm_st.rs_state = VIBEFS_RM_RUNNING;
			j->rm_st.rs_disk = a->ra_disk;
			if (name != NULL)
				snprintf(j->rm_st.rs_name,
				    sizeof(j->rm_st.rs_name), "%s", name);
			j->rm_t0 = 0;
		}
	}
	vibefs_mutex_unlock(&j->rm_lock);
	vibefs_mutex_unlock(&m->mnt_trim_lock);
	vibefs_mutex_unlock(&m->mnt_grow_lock);
	return error;
}

/* Publishes how it ended and gives the mount back. */
static void
remove_end(struct vibefs_mount *m, int flags, int error,
    const struct vibefs_remove_result *res, char *msg, size_t msglen)
{
	struct vibefs_rmjob *j = &m->mnt_rm;
	uint32_t state = VIBEFS_RM_DONE;

	if (error == ECANCELED && vibefs_mount_failed(m) == 0) {
		state = VIBEFS_RM_CANCELLED;
		setmsg(msg, msglen, "cancelled: the disk is still in use by "
		    "the file system");
	} else if (error != 0) {
		state = VIBEFS_RM_FAILED;
		if (msg != NULL && msglen != 0 && msg[0] == '\0')
			setmsg(msg, msglen, "errno %d", error);
	}
	vibefs_mutex_lock(&j->rm_lock);
	if ((flags & VIBEFS_REMOVE_DRYRUN) == 0) {
		j->rm_st.rs_state = state;
		j->rm_st.rs_error = error;
		j->rm_st.rs_cancelling = 0;
		j->rm_st.rs_res = *res;
		j->rm_st.rs_copied = res->rr_bytes;
		if (j->rm_t0 != 0)
			j->rm_st.rs_elapsed_ms =
			    (vibefs_os_monotime_ns() - j->rm_t0) / 1000000;
		if (error != 0 && msg != NULL)
			snprintf(j->rm_st.rs_msg, sizeof(j->rm_st.rs_msg),
			    "%s", msg);
	}
	j->rm_running = 0;
	vibefs_cond_broadcast(&j->rm_cv);
	vibefs_mutex_unlock(&j->rm_lock);
}

int
vibefs_mount_remove(struct vibefs_mount *m, const struct vibefs_remove_args *a,
    struct vibefs_remove_result *res, char *msg, size_t msglen)
{
	int error;

	memset(res, 0, sizeof(*res));
	error = remove_begin(m, a, msg, msglen);
	if (error != 0)
		return error;
	if (msg != NULL && msglen != 0)
		msg[0] = '\0';
	error = remove_run(m, a, res, msg, msglen);
	remove_end(m, a->ra_flags, error, res, msg, msglen);
	return error;
}

static void
remove_thread(void *arg)
{
	struct vibefs_mount *m = arg;
	struct vibefs_rmjob *j = &m->mnt_rm;
	uint32_t disk = j->rm_args.ra_disk;
	struct vibefs_dev *victim = disk_dev(m, disk);
	int error;

	j->rm_msg[0] = '\0';
	error = remove_run(m, &j->rm_args, &j->rm_res, j->rm_msg,
	    sizeof(j->rm_msg));
	/*
	 * A disk that left the file system is not held any longer (it can be
	 * formatted or taken away): before the status says it is over.
	 */
	if (j->rm_res.rr_done && victim != NULL &&
	    !vibefs_mount_has_dev(m, victim))
		vibefs_dev_release(victim);
	/* In the background nobody may be looking. */
	if (error == 0)
		vibefs_os_log(VIBEFS_LOG_INFO, "removal of disk %u: done",
		    disk);
	else if (error == ECANCELED)
		vibefs_os_log(VIBEFS_LOG_INFO, "removal of disk %u: cancelled",
		    disk);
	else
		vibefs_os_log(VIBEFS_LOG_ERR, "removal of disk %u failed "
		    "(errno %d): %s", disk, error, j->rm_msg);
	remove_end(m, 0, error, &j->rm_res, j->rm_msg, sizeof(j->rm_msg));
}

int
vibefs_mount_remove_start(struct vibefs_mount *m,
    const struct vibefs_remove_args *a, uint32_t *idp, char *msg,
    size_t msglen)
{
	struct vibefs_rmjob *j = &m->mnt_rm;
	int error;

	if ((a->ra_flags & VIBEFS_REMOVE_DRYRUN) != 0) {
		setmsg(msg, msglen, "a plan is not started in the background");
		return EINVAL;
	}
	error = remove_begin(m, a, msg, msglen);
	if (error != 0)
		return error;
	vibefs_mutex_lock(&j->rm_lock);
	/* The one before has ended and takes this lock no more. */
	if (j->rm_joinable) {
		vibefs_thread_join(&j->rm_thread);
		j->rm_joinable = 0;
	}
	j->rm_args = *a;
	memset(&j->rm_res, 0, sizeof(j->rm_res));
	*idp = j->rm_st.rs_id;
	error = vibefs_thread_create(&j->rm_thread, remove_thread, m,
	    "vibefs-remove");
	if (error == 0)
		j->rm_joinable = 1;
	vibefs_mutex_unlock(&j->rm_lock);
	if (error != 0) {
		setmsg(msg, msglen, "cannot start the thread (errno %d)",
		    error);
		remove_end(m, 0, error, &j->rm_res, msg, msglen);
	}
	return error;
}

void
vibefs_mount_remove_status(struct vibefs_mount *m,
    struct vibefs_remove_status *rs)
{
	struct vibefs_rmjob *j = &m->mnt_rm;

	vibefs_mutex_lock(&j->rm_lock);
	*rs = j->rm_st;
	if (rs->rs_state == VIBEFS_RM_RUNNING && j->rm_t0 != 0)
		rs->rs_elapsed_ms = (vibefs_os_monotime_ns() - j->rm_t0) /
		    1000000;
	vibefs_mutex_unlock(&j->rm_lock);
}

int
vibefs_mount_remove_cancel(struct vibefs_mount *m, char *msg, size_t msglen)
{
	struct vibefs_rmjob *j = &m->mnt_rm;
	int error = 0;

	vibefs_mutex_lock(&j->rm_lock);
	if (!j->rm_running || j->rm_st.rs_state != VIBEFS_RM_RUNNING) {
		setmsg(msg, msglen, "no disk is being removed");
		error = ESRCH;
	} else if (j->rm_st.rs_phase == VIBEFS_RMP_FINISH) {
		setmsg(msg, msglen, "the removal is finishing: too late to "
		    "cancel");
		error = EBUSY;
	} else {
		j->rm_cancel = 1;
		j->rm_st.rs_cancelling = 1;
	}
	vibefs_mutex_unlock(&j->rm_lock);
	return error;
}

int
vibefs_mount_removing(struct vibefs_mount *m)
{
	struct vibefs_rmjob *j = &m->mnt_rm;
	int running;

	vibefs_mutex_lock(&j->rm_lock);
	running = j->rm_running;
	vibefs_mutex_unlock(&j->rm_lock);
	return running;
}

void
vibefs_mount_remove_stop(struct vibefs_mount *m)
{
	struct vibefs_rmjob *j = &m->mnt_rm;

	vibefs_mutex_lock(&j->rm_lock);
	if (j->rm_running) {
		j->rm_cancel = 1;
		if (j->rm_st.rs_state == VIBEFS_RM_RUNNING &&
		    j->rm_st.rs_phase != VIBEFS_RMP_FINISH)
			j->rm_st.rs_cancelling = 1;
	}
	while (j->rm_running)
		vibefs_cond_wait(&j->rm_cv, &j->rm_lock);
	if (j->rm_joinable) {
		vibefs_thread_join(&j->rm_thread);
		j->rm_joinable = 0;
	}
	vibefs_mutex_unlock(&j->rm_lock);
}

/*
 * Are the places of the two labels still this disk's: zero, or a label with
 * its dev_uuid? Anything else was written since: marks VIBEFS_PROBE_OTHER.
 */
static int
labels_ours(struct vibefs_dev *dev, uint64_t off, uint64_t blocks,
    const vibefs_uuid_t *dev_uuid, int *found)
{
	struct vibefs_sb *sb;
	const uint8_t *p;
	uint64_t pos;
	size_t k;
	int l, error = 0;

	if (blocks < 2 * VIBEFS_LABEL_BLOCKS + VIBEFS_LABEL_PRIMARY)
		return 0;
	sb = vibefs_os_alloc(sizeof(*sb));
	if (sb == NULL)
		return ENOMEM;
	p = (const uint8_t *)sb;
	for (l = 0; l < 2 && error == 0; l++) {
		pos = l == 0 ? VIBEFS_LABEL_PRIMARY :
		    vibefs_label_backup_pos(blocks);
		error = vibefs_dev_read(dev, off + pos * VIBEFS_META_SIZE,
		    sb, sizeof(*sb));
		if (error != 0 || (vibefs_le32_get(&sb->sb_hdr.h_magic) ==
		    VIBEFS_MAGIC_SB &&
		    vibefs_uuid_equal(&sb->sb_dev_uuid, dev_uuid)))
			continue;
		for (k = 0; k < sizeof(*sb); k++)
			if (p[k] != 0) {
				*found |= VIBEFS_PROBE_OTHER;
				break;
			}
	}
	vibefs_os_free(sb, sizeof(*sb));
	return error;
}

/*
 * A removal that stopped before the disk was wiped is ended by naming the
 * disk again, never by itself: a storage copy of the disk taken before the
 * removal looks just like it. *done: the victim was such a disk, and the
 * returned value is the outcome. Nothing is written to the disks that stay.
 */
static int
remove_finish(struct vibefs_dev *const *devs, unsigned ndevs,
    struct vibefs_dev *victim, int flags, struct vibefs_remove_result *res,
    int *done, char *msg, size_t msglen)
{
	struct vibefs_fs_disk *fd = NULL;
	struct vibefs_gpt_info *gi = NULL;
	struct vibefs_dev **left = NULL;
	struct vibefs_fs *fs = NULL;
	const vibefs_uuid_t *uuid;
	uint64_t off = 0, blocks = 0;
	uint32_t i, nm;
	unsigned k, n = 0;
	int error = 0, found = 0, inside = 0, labelled, perr;

	*done = 0;
	fd = vibefs_os_alloc(sizeof(*fd));
	gi = vibefs_os_alloc(sizeof(*gi));
	left = vibefs_os_alloc(ndevs * sizeof(*left));
	if (fd == NULL || gi == NULL || left == NULL) {
		error = ENOMEM;
		*done = 1;
		setmsg(msg, msglen, "out of memory");
		goto out;
	}
	for (k = 0; k < ndevs; k++)
		if (devs[k] != victim)
			left[n++] = devs[k];
	if (n == 0 || vibefs_fs_open(left, n, &fs, msg, msglen) != 0)
		goto out;	/* the usual path says what is wrong */
	error = vibefs_sb_writable(&fs->fs_sb, msg, msglen);
	if (error != 0) {
		*done = 1;
		goto out;
	}
	perr = vibefs_fs_probe_dev(victim, fd, NULL, &nm);
	labelled = perr == 0;
	if (perr != 0 && perr != ENOENT) {
		*done = 1;
		error = perr;
		setmsg(msg, msglen, "%s: cannot be read (errno %d)",
		    victim->dv_name, error);
		goto out;
	}
	if (labelled) {
		if (!vibefs_uuid_equal(&fd->fd_sb.sb_fs_uuid,
		    &fs->fs_sb.sb_fs_uuid))
			goto out;
		uuid = &fd->fd_sb.sb_dev_uuid;
		off = fd->fd_part_off;
		blocks = fd->fd_part_blocks;
	} else {
		/* The labels went, the GPT stayed. */
		if (vibefs_gpt_read(victim, victim->dv_sector, 0, gi) != 0 &&
		    vibefs_gpt_read(victim, victim->dv_sector, 1, gi) != 0)
			goto out;
		uuid = &gi->gi_part_guid;
		off = gi->gi_part_first * victim->dv_sector;
		blocks = (gi->gi_part_last - gi->gi_part_first + 1) *
		    victim->dv_sector / VIBEFS_META_SIZE;
	}
	for (i = 0; i < fs->fs_ndisks; i++)
		if (vibefs_le32_get(&fs->fs_members[i].m_state) ==
		    VIBEFS_DEV_REMOVED &&
		    vibefs_uuid_equal(&fs->fs_members[i].m_dev_uuid, uuid))
			break;
	if (i == fs->fs_ndisks)
		goto out;
	*done = 1;
	error = vibefs_mkfs_probe(victim, &found);
	if (error == 0)
		error = vibefs_mkfs_probe_part(victim, off,
		    blocks * VIBEFS_META_SIZE, &inside);
	if (error == 0)
		error = labels_ours(victim, off, blocks, uuid, &inside);
	if (error != 0) {
		setmsg(msg, msglen, "%s: cannot be read (errno %d)",
		    victim->dv_name, error);
	} else if (((found | inside) & VIBEFS_PROBE_OTHER) != 0 ||
	    (labelled && !stale_label(fs, fd))) {
		setmsg(msg, msglen, "%s was removed, but holds something that "
		    "may still be wanted: not wiped", victim->dv_name);
		error = EBUSY;
	} else if ((flags & VIBEFS_REMOVE_DRYRUN) == 0) {
		error = rmv_wipe(victim, off, blocks, uuid);
		if (error != 0)
			setmsg(msg, msglen, "%s: could not be wiped (errno %d)",
			    victim->dv_name, error);
		else {
			res->rr_done = 1;
			res->rr_wiped = 1;
		}
	}
out:
	if (fs != NULL)
		vibefs_fs_close(fs);
	if (fd != NULL)
		vibefs_os_free(fd, sizeof(*fd));
	if (gi != NULL)
		vibefs_os_free(gi, sizeof(*gi));
	if (left != NULL)
		vibefs_os_free(left, ndevs * sizeof(*left));
	return error;
}

int
vibefs_remove_offline(struct vibefs_dev *const *devs, unsigned ndevs,
    const struct vibefs_dev *victim, int flags,
    struct vibefs_remove_result *res, char *msg, size_t msglen)
{
	struct vibefs_mount_args ma;
	int done;
	struct vibefs_remove_args ra;
	struct vibefs_mount *m;
	uint32_t d;
	int error, uerror;

	memset(res, 0, sizeof(*res));
	for (d = 0; d < ndevs; d++)
		if (devs[d] == victim) {
			error = remove_finish(devs, ndevs, devs[d], flags, res,
			    &done, msg, msglen);
			if (done)
				return error;
			break;
		}
	vibefs_mount_defaults(&ma);
	error = vibefs_mount(devs, ndevs, &ma, &m, msg, msglen);
	if (error != 0)
		return error;
	memset(&ra, 0, sizeof(ra));
	ra.ra_flags = flags;
	error = ENOENT;
	for (d = 0; d < m->mnt_fs->fs_ndisks; d++)
		if (m->mnt_fs->fs_disks[d].fd_dev == victim) {
			ra.ra_disk = d;
			error = 0;
		}
	if (error != 0)
		setmsg(msg, msglen, "the disk is not one of the file system");
	else
		error = vibefs_mount_remove(m, &ra, res, msg, msglen);
	uerror = vibefs_unmount(m);
	if (error == 0 && uerror != 0) {
		setmsg(msg, msglen, "unmounting failed (errno %d)", uerror);
		error = uerror;
	}
	return error;
}
