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

/* See vibefs_fsck.h. */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "vibefs_dir.h"
#include "vibefs_ctl.h"
#include "vibefs_fsck.h"
#include "vibefs_inode.h"
#include "vibefs_journal.h"
#include "vibefs_meta.h"
#include "vibefs_mkfs.h"
#include "vibefs_mount.h"

struct fixlist {
	struct vibefs_check_fix	*f;
	size_t			n, cap;
	int			nomem;
};

static void
collect(void *arg, const struct vibefs_check_fix *f)
{
	struct fixlist *l = arg;

	if (l->n == l->cap) {
		size_t ncap = l->cap == 0 ? 64 : l->cap * 2;
		struct vibefs_check_fix *nf = vibefs_os_alloc(ncap * sizeof(*nf));

		if (nf == NULL) {
			l->nomem = 1;
			return;
		}
		if (l->f != NULL) {
			memcpy(nf, l->f, l->n * sizeof(*nf));
			vibefs_os_free(l->f, l->cap * sizeof(*nf));
		}
		l->f = nf;
		l->cap = ncap;
	}
	l->f[l->n++] = *f;
}

static void
fixlist_free(struct fixlist *l)
{
	if (l->f != NULL)
		vibefs_os_free(l->f, l->cap * sizeof(*l->f));
	memset(l, 0, sizeof(*l));
}

struct setnlink {
	uint32_t	nlink;
};

static int
set_nlink(void *arg, const struct vibefs_iattr *cur, unsigned *mask,
    struct vibefs_iattr *next)
{
	const struct setnlink *s = arg;

	if (cur->ia_nlink == s->nlink)
		return 0;
	*mask = VIBEFS_IA_NLINK;
	next->ia_nlink = s->nlink;
	return 0;
}

/* lost+found of a subvolume, created when it is not there. */
static int
lost_found(struct vibefs_ictx *ix, uint32_t subvol, struct vibefs_ic **lfp)
{
	struct vibefs_ic *root;
	struct vibefs_icreate cr;
	int error;

	error = vibefs_dir_root(ix, subvol, &root);
	if (error != 0)
		return error;
	error = vibefs_dir_lookup(root, "lost+found", 10, lfp);
	if (error == ENOENT) {
		memset(&cr, 0, sizeof(cr));
		cr.cr_mode = (uint16_t)(VIBEFS_S_IFDIR | 0700);
		error = vibefs_dir_create(root, "lost+found", 10, &cr, lfp);
	}
	(void)vibefs_ic_put(root);
	return error;
}

/*
 * Applies the namespace repairs to the file system mounted for writing. Each
 * repair is an operation: it goes whole into one transaction, and a commit is
 * made between two of them when enough has piled up.
 */
static int
apply_fixes(struct vibefs_mount *m, const struct fixlist *l,
    int parents_only, struct vibefs_fsck_result *res, char *msg, size_t msglen)
{
	struct vibefs_ictx *ix = m->mnt_ictx;
	struct vibefs_ic *ic, *lf = NULL;
	struct setnlink s;
	uint32_t lf_subvol = 0;
	char name[32];
	size_t i;
	int error, rc = 0;

	for (i = 0; i < l->n; i++) {
		const struct vibefs_check_fix *f = &l->f[i];

		if (parents_only && f->cf_kind != VIBEFS_FIX_DIRPARENT)
			continue;
		vibefs_mount_txn_enter(m);
		error = vibefs_ic_get(ix, f->cf_ino, &ic);
		if (error != 0) {
			vibefs_mount_txn_leave(m);
			snprintf(msg, msglen, "inode %llu: errno %d",
			    (unsigned long long)f->cf_ino, error);
			rc = error;
			continue;
		}
		switch (f->cf_kind) {
		case VIBEFS_FIX_NLINK:
		case VIBEFS_FIX_DIRNLINK:
			s.nlink = f->cf_value;
			error = vibefs_ic_modify(ic, set_nlink, &s);
			if (error == 0)
				res->fr_nlinks_fixed++;
			break;
		case VIBEFS_FIX_DIRPARENT:
			error = vibefs_dir_set_parent(ic, f->cf_parent);
			break;
		case VIBEFS_FIX_LOST:
			if (lf != NULL && lf_subvol != f->cf_subvol) {
				(void)vibefs_ic_put(lf);
				lf = NULL;
			}
			if (lf == NULL) {
				error = lost_found(ix, f->cf_subvol, &lf);
				if (error != 0)
					break;
				lf_subvol = f->cf_subvol;
			}
			/* A file with no links cannot be linked: one first. */
			s.nlink = 1;
			error = vibefs_ic_modify(ic, set_nlink, &s);
			if (error != 0)
				break;
			snprintf(name, sizeof(name), "#%llu",
			    (unsigned long long)f->cf_ino);
			error = vibefs_dir_link(lf, name, strlen(name), ic);
			if (error == 0) {
				/* The link counted; the file has one name. */
				error = vibefs_ic_modify(ic, set_nlink, &s);
			}
			if (error == 0)
				res->fr_lost_found++;
			break;
		default:
			error = 0;
			break;
		}
		(void)vibefs_ic_put(ic);
		if (error != 0) {
			snprintf(msg, msglen, "inode %llu: repair failed "
			    "(errno %d)", (unsigned long long)f->cf_ino, error);
			rc = error;
		}
		vibefs_mount_txn_leave(m);
	}
	if (lf != NULL) {
		vibefs_mount_txn_enter(m);
		(void)vibefs_ic_put(lf);
		vibefs_mount_txn_leave(m);
	}
	return rc;
}

static void
discard(void *arg, const char *problem)
{
	(void)arg;
	(void)problem;
}

/* The journal of fs opened and, in *pending, what waits in it. */
static int
journal_look(struct vibefs_fs *fs, struct vibefs_journal **jp, int *pending)
{
	uint64_t seq;
	uint32_t count;
	int error;

	*pending = 0;
	error = vibefs_journal_open(fs, jp);
	if (error != 0)
		return error;
	error = vibefs_journal_pending(*jp, pending, &seq, &count);
	if (error != 0) {
		vibefs_journal_close(*jp);
		*jp = NULL;
	}
	return error;
}

/*
 * Where the journal is, from its inode: one extent of region 0.  The log
 * table is not asked: it is what may be damaged.  Nothing is guessed.
 */
static int
journal_extent(struct vibefs_fs *fs, vibefs_baddr_t *base, uint32_t *blocks)
{
	struct vibefs_inode *ino;
	uint32_t block, size;
	int error, chk;

	ino = vibefs_os_alloc(sizeof(*ino));
	if (ino == NULL)
		return ENOMEM;
	error = vibefs_fs_read_inode(fs, VIBEFS_SINO_JOURNAL, ino, &chk);
	if (error == 0 && (chk != VIBEFS_CHK_OK ||
	    !(vibefs_le32_get(&ino->i_iflags) & VIBEFS_IF_SYSTEM) ||
	    ino->i_format != VIBEFS_IFMT_EXTENTS ||
	    vibefs_le16_get(&ino->i_u.ext.ie_count) != 1))
		error = EBADMSG;
	if (error == 0) {
		*base = vibefs_le64_get(&ino->i_u.ext.ie_ext[0].e_addr);
		*blocks = vibefs_le32_get(&ino->i_u.ext.ie_ext[0].e_len);
		block = vibefs_baddr_block(*base);
		size = vibefs_fs_region_size(fs, 0);
		if (vibefs_baddr_region(*base) != 0 || block == 0 ||
		    *blocks < 8 ||
		    *blocks > VIBEFS_LOG_MAX / VIBEFS_META_SIZE ||
		    block >= size || *blocks > size - block)
			error = EBADMSG;
	}
	vibefs_os_free(ino, sizeof(*ino));
	return error;
}

/*
 * The log table has one copy and, with one node, says nothing the inode of
 * the journal does not: rewritten if it is not what that inode says.
 */
static int
log_table_repair(struct vibefs_fs *fs, uint32_t blocks, void *buf,
    struct vibefs_fsck_result *res)
{
	struct vibefs_sysfile_block *sf = buf;
	struct vibefs_inode *ino;
	vibefs_baddr_t addr = 0;
	uint64_t version = 1;
	int error, chk;

	ino = vibefs_os_alloc(sizeof(*ino));
	if (ino == NULL)
		return ENOMEM;
	error = vibefs_fs_read_inode(fs, vibefs_le64_get(&fs->fs_sb.sb_logs),
	    ino, &chk);
	if (error == 0 && chk != VIBEFS_CHK_OK)
		error = EBADMSG;
	if (error == 0)
		error = vibefs_fs_bmap(fs, ino, 0, &addr, NULL);
	vibefs_os_free(ino, sizeof(*ino));
	if (error != 0)
		return error;
	/* A block that cannot be read is written over all the same. */
	if (vibefs_fs_read(fs, addr, buf) == 0 &&
	    vibefs_hdr_check(buf, fs->fs_seed, VIBEFS_MAGIC_SYSFILE, addr,
	    &fs->fs_meta) == VIBEFS_CHK_OK) {
		if (vibefs_le16_get(&sf->sf_hdr.h_type) == VIBEFS_T_LOGS &&
		    vibefs_le64_get(&sf->sf_u.log[0].l_ino) ==
		    VIBEFS_SINO_JOURNAL &&
		    vibefs_le64_get(&sf->sf_u.log[0].l_size) == blocks)
			return 0;
		version = vibefs_le64_get(&sf->sf_hdr.h_version) + 1;
	}
	vibefs_mkfs_log_table(buf, addr, version, &fs->fs_meta, blocks);
	vibefs_hdr_seal(buf, fs->fs_seed);
	error = vibefs_fs_write(fs, addr, buf);
	if (error == 0)
		error = vibefs_fs_flush(fs);
	if (error == 0)
		res->fr_logtab_fixed = 1;
	return error;
}

/*
 * An empty journal in the place of the damaged one.  The rest is zeroed
 * first, so that nothing left there is ever replayed, and the superblock
 * written last: cut short, running it again finishes it.
 */
static int
journal_rebuild(struct vibefs_fs *fs, vibefs_baddr_t base, uint32_t blocks,
    void *buf)
{
	uint32_t i;
	int error = 0;

	memset(buf, 0, VIBEFS_META_SIZE);
	for (i = 1; i < blocks && error == 0; i++)
		error = vibefs_fs_write(fs, base + i, buf);
	if (error == 0)
		error = vibefs_fs_flush(fs);
	if (error == 0) {
		vibefs_journal_mkfs_sb(buf, blocks, &fs->fs_meta);
		error = vibefs_fs_write(fs, base, buf);
	}
	if (error == 0)
		error = vibefs_fs_flush(fs);
	return error;
}

/*
 * A journal that does not open or cannot be read: the log table first,
 * since with it the journal may be whole, with a transaction to replay;
 * then, if that is not it, a new journal in place.  After an unclean stop
 * that may lose a committed transaction, half in place: only when asked.
 */
static int
journal_repair(struct vibefs_fs *fs, const struct vibefs_fsck_args *a,
    struct vibefs_fsck_result *res, int dirty, char *msg, size_t msglen)
{
	struct vibefs_journal *j = NULL;
	vibefs_baddr_t base = 0;
	uint32_t blocks = 0;
	void *buf;
	int error, pending;

	error = journal_extent(fs, &base, &blocks);
	if (error == ENOMEM) {
		snprintf(msg, msglen, "out of memory");
		return error;
	}
	if (error != 0) {
		snprintf(msg, msglen, "the inode of the journal is lost (errno "
		    "%d): copy the data out from a read-only mount", error);
		return error;
	}
	buf = vibefs_os_alloc(VIBEFS_META_SIZE);
	if (buf == NULL) {
		snprintf(msg, msglen, "out of memory");
		return ENOMEM;
	}
	error = log_table_repair(fs, blocks, buf, res);
	if (error == ENOMEM) {
		snprintf(msg, msglen, "out of memory");
		goto out;
	}
	if (error != 0) {
		snprintf(msg, msglen, "the log table cannot be repaired (errno "
		    "%d): copy the data out from a read-only mount", error);
		goto out;
	}
	error = journal_look(fs, &j, &pending);
	if (error == 0) {
		vibefs_journal_close(j);
		goto out;
	}
	if (error == ENOMEM || error == ENOTSUP) {
		snprintf(msg, msglen, "the journal: errno %d", error);
		goto out;
	}
	if (dirty && !a->fa_rebuild) {
		snprintf(msg, msglen, "the journal is damaged and the file "
		    "system was not unmounted cleanly: rebuilding it may lose "
		    "a committed transaction. Copy the data out from a mount "
		    "with -o ro,force, then ask for the rebuild (-J)");
		error = EIO;
		goto out;
	}
	error = journal_rebuild(fs, base, blocks, buf);
	if (error != 0)
		snprintf(msg, msglen, "the journal cannot be rewritten (errno "
		    "%d): copy the data out from a read-only mount", error);
	else
		res->fr_journal_rebuilt = 1;
out:
	vibefs_os_free(buf, VIBEFS_META_SIZE);
	return error;
}

int
vibefs_fsck(struct vibefs_dev *const *devs, unsigned ndevs,
    const struct vibefs_fsck_args *a, struct vibefs_fsck_result *res,
    char *msg, size_t msglen)
{
	struct vibefs_fs *fs = NULL;
	struct vibefs_journal *j = NULL;
	struct vibefs_check_opts co;
	struct fixlist fl;
	struct vibefs_mount *m;
	struct vibefs_mount_args ma;
	vibefs_check_report_t report = a->fa_report != NULL ? a->fa_report :
	    discard;
	unsigned n;
	uint32_t count;
	int error, pending, dirty;

	memset(res, 0, sizeof(*res));
	memset(&fl, 0, sizeof(fl));
	msg[0] = '\0';

	/* 1. The journal. */
	error = vibefs_fs_open(devs, ndevs, &fs, msg, msglen);
	if (error != 0)
		return error;
	dirty = vibefs_le32_get(&fs->fs_sb.sb_state) != VIBEFS_SB_CLEAN;
	res->fr_dirty_labels = dirty;
	if (!a->fa_nowrite) {
		/*
		 * Before the journal or anything else is written: what is
		 * not known cannot be repaired.
		 */
		error = vibefs_sb_writable(&fs->fs_sb, msg, msglen);
		if (error != 0) {
			vibefs_fs_close(fs);
			return error;
		}
	}
	if (!a->fa_nowrite) {
		/* Writing under a mount that is alive would wreck it. */
		int busy;

		error = vibefs_fs_in_use(fs, &busy, msg, msglen);
		if (error == 0 && busy)
			error = EBUSY;
		if (error != 0) {
			vibefs_fs_close(fs);
			return error;
		}
	}
	if (!(vibefs_le64_get(&fs->fs_sb.sb_incompat) & VIBEFS_INCOMPAT_LOG)) {
		/* Checked with -n; nothing here makes a journal. */
		if (!a->fa_nowrite) {
			snprintf(msg, msglen, "no journal: made by an older "
			    "version; copy the data out with that one");
			error = ENOTSUP;
			goto out;
		}
	} else {
		error = journal_look(fs, &j, &pending);
		if (error != 0 && error != ENOMEM && error != ENOTSUP) {
			res->fr_journal_damaged = 1;
			/* With -n the check below says it. */
			if (!a->fa_nowrite) {
				error = journal_repair(fs, a, res, dirty, msg,
				    msglen);
				if (error != 0)
					goto out;
				error = journal_look(fs, &j, &pending);
			} else
				error = 0;
		}
		if (error == 0 && j != NULL && pending) {
			res->fr_journal_pending = 1;
			if (!a->fa_nowrite) {
				error = vibefs_journal_replay(j, &count);
				res->fr_journal_blocks = count;
			}
		}
		vibefs_journal_close(j);
		j = NULL;
		if (error != 0) {
			snprintf(msg, msglen, "the journal: errno %d", error);
			goto out;
		}
	}
	if (res->fr_journal_pending && !a->fa_nowrite) {
		/* What the file system says may have changed: start over. */
		vibefs_fs_close(fs);
		fs = NULL;
		error = vibefs_fs_open(devs, ndevs, &fs, msg, msglen);
		if (error != 0)
			return error;
	}

	/* 2. The check, with the repairs of the regions. */
	memset(&co, 0, sizeof(co));
	co.co_fix = collect;
	co.co_arg = &fl;
	co.co_fixspace = !a->fa_nowrite;
	error = vibefs_check_ex(fs, report, a->fa_arg, &n, &co);
	if (error != 0)
		goto out;
	if (fl.nomem) {
		error = ENOMEM;
		goto out;
	}
	res->fr_problems = n;
	res->fr_regions_fixed = co.co_regions_fixed;
	if (a->fa_nowrite) {
		res->fr_left = n;
		error = n == 0 ? 0 : EBADMSG;
		goto out;
	}

	/* 3. The mount cycle, with the namespace repairs in it. */
	if (dirty || fl.n != 0 || co.co_regions_fixed != 0 || n != 0) {
		vibefs_fs_close(fs);
		fs = NULL;
		vibefs_mount_defaults(&ma);
		ma.ma_flags = VIBEFS_MNT_FORCE | VIBEFS_MNT_RECOUNT;
		error = vibefs_mount(devs, ndevs, &ma, &m, msg, msglen);
		if (error != 0)
			goto out;
		res->fr_mounted = 1;
		/*
		 * The link counts come from a walk of the directories from the
		 * roots. With problems that no repair covers (a directory that
		 * cannot be read or reached) the walk misses names, and a count
		 * taken from it would be lower than the truth: the repairs
		 * wait until those are dealt with. The parent of a directory
		 * does not come from a count: without it the name is not
		 * followed.
		 */
		res->fr_structural = co.co_structural;
		error = apply_fixes(m, &fl, co.co_structural != 0, res, msg,
		    msglen);
		/* A removal of a disk that stopped may have moved it. */
		if (error == 0) {
			error = vibefs_mount_crit_place(m);
			/* No other region to hold it: the check says so. */
			if (error == ENOSPC)
				error = 0;
		}
		if (error == 0)
			error = vibefs_mount_sync(m);
		n = (unsigned)vibefs_unmount(m);
		if (error == 0 && n != 0) {
			error = (int)n;
			snprintf(msg, msglen, "unmount failed (errno %d)",
			    error);
		}
		if (error != 0)
			goto out;
	}

	/* 4. What is left. */
	if (fs == NULL) {
		error = vibefs_fs_open(devs, ndevs, &fs, msg, msglen);
		if (error != 0)
			return error;
	}
	{
		struct vibefs_check_opts co2;

		memset(&co2, 0, sizeof(co2));
		error = vibefs_check_ex(fs, report, a->fa_arg, &n, &co2);
	}
	if (error == 0) {
		res->fr_left = n;
		if (n != 0)
			error = EBADMSG;
	}
out:
	if (fs != NULL)
		vibefs_fs_close(fs);
	fixlist_free(&fl);
	return error;
}
