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

/* Applies the namespace repairs to the file system mounted for writing. */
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
		error = vibefs_ic_get(ix, f->cf_ino, &ic);
		if (error != 0) {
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
	}
	if (lf != NULL)
		(void)vibefs_ic_put(lf);
	return rc;
}

static void
discard(void *arg, const char *problem)
{
	(void)arg;
	(void)problem;
}

int
vibefs_fsck(struct vibefs_dev *const *devs, unsigned ndevs,
    const struct vibefs_fsck_args *a, struct vibefs_fsck_result *res,
    char *msg, size_t msglen)
{
	struct vibefs_fs *fs = NULL;
	struct vibefs_journal *j;
	struct vibefs_check_opts co;
	struct fixlist fl;
	struct vibefs_mount *m;
	struct vibefs_mount_args ma;
	vibefs_check_report_t report = a->fa_report != NULL ? a->fa_report :
	    discard;
	unsigned n;
	uint64_t seq;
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
	error = vibefs_journal_open(fs, &j);
	if (error == 0) {
		error = vibefs_journal_pending(j, &pending, &seq, &count);
		if (error == 0 && pending) {
			res->fr_journal_pending = 1;
			if (!a->fa_nowrite) {
				error = vibefs_journal_replay(j, &count);
				res->fr_journal_blocks = count;
			}
		}
		vibefs_journal_close(j);
		if (error != 0) {
			snprintf(msg, msglen, "the journal: errno %d", error);
			goto out;
		}
	} else if (error != ENOENT) {
		snprintf(msg, msglen, "the journal cannot be opened (errno "
		    "%d)", error);
		goto out;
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
