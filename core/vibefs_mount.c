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

#include "vibefs_ctl.h"
#include "vibefs_label.h"
#include "vibefs_meta.h"
#include "vibefs_mount.h"
#include "vibefs_os.h"
#include "vibefs_uuid.h"

/* Where the part of a label that belongs to its disk starts. */
#define SB_DISK_PART		offsetof(struct vibefs_sb, sb_dev_uuid)

/*
 * Marks in the labels that keep a set from being mounted as it is: a
 * recreate that did not finish (the identity of the set is in two minds),
 * disks with different freeze marks (LUNs of different snapshots, or a
 * copy that is not whole), and, for writing, a freeze mark (a snapshot
 * copy: vibefsctl recreate makes it a file system of its own).
 */
static int
marks_check(const struct vibefs_fs *fs, int rdonly, int thaw, char *msg,
    size_t msglen)
{
	const struct vibefs_sb *first = NULL, *s;
	uint64_t id = 0, mine;
	uint32_t d;

	for (d = 0; d < fs->fs_ndisks; d++) {
		if (fs->fs_disks[d].fd_dev == NULL)
			continue;
		s = &fs->fs_disks[d].fd_sb;
		if (!vibefs_uuid_is_nil(&s->sb_pending_fs_uuid) ||
		    !vibefs_uuid_is_nil(&s->sb_pending_dev_uuid)) {
			snprintf(msg, msglen, "%s: a recreate did not finish: "
			    "run vibefsctl recreate again",
			    fs->fs_disks[d].fd_dev->dv_name);
			return EBUSY;
		}
		mine = vibefs_le64_get(&s->sb_freeze_id);
		/*
		 * thaw --force also takes a mark that a stop left on part
		 * of the disks: one mark, or none, on each.
		 */
		if (first == NULL) {
			first = s;
			id = mine;
		} else if (mine != id && thaw && (mine == 0 || id == 0)) {
			id |= mine;
		} else if (mine != id) {
			snprintf(msg, msglen, "%s: freeze mark differs from "
			    "the other disks: disks of different snapshots, a "
			    "copy that is not whole, or a freeze that a stop "
			    "cut short (vibefsctl thaw --force)",
			    fs->fs_disks[d].fd_dev->dv_name);
			return EINVAL;
		}
	}
	if (id != 0 && !rdonly && !thaw) {
		snprintf(msg, msglen, "snapshot copy (frozen mark): mount "
		    "read-only, or run vibefsctl recreate to make it a file "
		    "system of its own");
		return EROFS;
	}
	return 0;
}

void
vibefs_mount_defaults(struct vibefs_mount_args *a)
{
	memset(a, 0, sizeof(*a));
}

void
vibefs_mount_set_failed(struct vibefs_mount *m, int error)
{
	vibefs_mutex_lock(&m->mnt_fail_lock);
	if (m->mnt_failed == 0)
		m->mnt_failed = error != 0 ? error : EIO;
	vibefs_mutex_unlock(&m->mnt_fail_lock);
}

/* The cache stopped writing (vibefs_cache_params, cp_failed). */
static void
cache_failed(void *arg, int error)
{
	vibefs_mount_set_failed(arg, error);
}

int
vibefs_mount_failed(struct vibefs_mount *m)
{
	int e;

	vibefs_mutex_lock(&m->mnt_fail_lock);
	e = m->mnt_failed;
	vibefs_mutex_unlock(&m->mnt_fail_lock);
	return e;
}

int
vibefs_mount_rdonly(struct vibefs_mount *m)
{
	int ro;

	vibefs_mutex_lock(&m->mnt_fail_lock);
	ro = m->mnt_rdonly;
	vibefs_mutex_unlock(&m->mnt_fail_lock);
	return ro;
}

static void
mount_rdonly_set(struct vibefs_mount *m, int ro)
{
	vibefs_mutex_lock(&m->mnt_fail_lock);
	m->mnt_rdonly = ro;
	vibefs_mutex_unlock(&m->mnt_fail_lock);
}

static void
text_set(uint8_t *field, size_t size, const char *s)
{
	size_t i;

	memset(field, 0, size);
	for (i = 0; i < size && s[i] != '\0'; i++)
		field[i] = (uint8_t)s[i];
}

/*
 * Writes the labels of every disk: the newest superblock with state,
 * one more generation and the times, each disk keeping its own part
 * with this machine in it. One copy of each disk first, then the other,
 * emptying the disk caches after each round; which is first,
 * vibefs_fs_label_put says.
 */
static int
labels_write(struct vibefs_mount *m, uint32_t state, int mounting)
{
	struct vibefs_fs *fs = m->mnt_fs;
	struct vibefs_sb *sb = &fs->fs_sb, *s;
	struct vibefs_fs_disk *fd;
	struct vibefs_timespec now;
	uint32_t d;
	int round, error = 0, e;

	s = vibefs_os_alloc(sizeof(*s));
	if (s == NULL)
		return ENOMEM;
	vibefs_os_realtime(&now);
	vibefs_le64_set(&sb->sb_hdr.h_version,
	    vibefs_le64_get(&sb->sb_hdr.h_version) + 1);
	vibefs_le32_set(&sb->sb_state, state);
	vibefs_time16_set(&sb->sb_write_time, &now);
	if (mounting) {
		vibefs_time16_set(&sb->sb_mount_time, &now);
		vibefs_le32_set(&sb->sb_mount_count,
		    vibefs_le32_get(&sb->sb_mount_count) + 1);
	}
	/* mnt_labels_all: a disk that fails does not stop the others. */
	for (round = 0; round < 2 && (error == 0 || m->mnt_labels_all);
	    round++) {
		for (d = 0; d < fs->fs_ndisks &&
		    (error == 0 || m->mnt_labels_all); d++) {
			fd = &fs->fs_disks[d];
			if (fd->fd_dev == NULL)
				continue;
			memcpy(s, sb, SB_DISK_PART);
			memcpy((uint8_t *)s + SB_DISK_PART,
			    (const uint8_t *)&fd->fd_sb + SB_DISK_PART,
			    sizeof(*s) - SB_DISK_PART);
			s->sb_last_host = m->mnt_host;
			memcpy(s->sb_last_hostname, m->mnt_hostname,
			    sizeof(s->sb_last_hostname));
			e = vibefs_fs_label_put(fd, s, fs->fs_members,
			    fs->fs_ndisks);
			if (round == 1 && e == 0)
				fd->fd_sb = *s;
			if (error == 0)
				error = e;
		}
		if (error == 0 || m->mnt_labels_all) {
			e = vibefs_fs_flush(fs);
			for (d = 0; d < fs->fs_ndisks && e == 0; d++)
				vibefs_fs_label_flushed(&fs->fs_disks[d]);
			if (error == 0)
				error = e;
		}
	}
	vibefs_os_free(s, sizeof(*s));
	return error;
}

void
vibefs_mount_label_lock(struct vibefs_mount *m)
{
	vibefs_mutex_lock(&m->mnt_label_lock);
}

void
vibefs_mount_label_unlock(struct vibefs_mount *m)
{
	vibefs_mutex_unlock(&m->mnt_label_lock);
}

int
vibefs_mount_labels_write(struct vibefs_mount *m, uint32_t state)
{
	return labels_write(m, state, 0);
}

int
vibefs_mount_label_disk(struct vibefs_mount *m, uint32_t d)
{
	struct vibefs_fs *fs = m->mnt_fs;
	struct vibefs_fs_disk *fd;
	struct vibefs_sb *s;
	int round, error = 0;

	if (d >= fs->fs_ndisks || fs->fs_disks[d].fd_dev == NULL)
		return EINVAL;
	fd = &fs->fs_disks[d];
	s = vibefs_os_alloc(sizeof(*s));
	if (s == NULL)
		return ENOMEM;
	memcpy(s, &fs->fs_sb, SB_DISK_PART);
	memcpy((uint8_t *)s + SB_DISK_PART,
	    (const uint8_t *)&fd->fd_sb + SB_DISK_PART,
	    sizeof(*s) - SB_DISK_PART);
	/* The generation the next vibefs_mount_labels_write will use. */
	vibefs_le64_set(&s->sb_hdr.h_version,
	    vibefs_le64_get(&fs->fs_sb.sb_hdr.h_version) + 1);
	s->sb_last_host = m->mnt_host;
	memcpy(s->sb_last_hostname, m->mnt_hostname,
	    sizeof(s->sb_last_hostname));
	for (round = 0; round < 2 && error == 0; round++) {
		error = vibefs_fs_label_put(fd, s, fs->fs_members,
		    fs->fs_ndisks);
		if (error == 0)
			error = vibefs_dev_flush(fd->fd_dev);
		if (error == 0)
			vibefs_fs_label_flushed(fd);
	}
	vibefs_os_free(s, sizeof(*s));
	return error;
}

/*
 * A disk without a GPT grew: its labels are what says how big it is. The
 * backup at the new end goes first, so that a torn write of the primary
 * leaves a label.
 */
int
vibefs_mount_label_resize(struct vibefs_mount *m, uint32_t d, uint64_t blocks)
{
	struct vibefs_fs *fs = m->mnt_fs;
	struct vibefs_fs_disk *fd;
	struct vibefs_sb *s;
	int round, error = 0;

	if (d >= fs->fs_ndisks || fs->fs_disks[d].fd_dev == NULL)
		return EINVAL;
	fd = &fs->fs_disks[d];
	s = vibefs_os_alloc(sizeof(*s));
	if (s == NULL)
		return ENOMEM;
	vibefs_mount_label_lock(m);
	fd->fd_part_blocks = blocks;
	fd->fd_lgen[1] = 0;	/* none at the new end */
	vibefs_le64_set(&fd->fd_sb.sb_dev_size, blocks);
	/*
	 * The member list keeps the old size until the new regions are
	 * recorded: that is how a grow that stopped here is planned again.
	 * A generation of its own: labels with the new topology must be
	 * newer than this one.
	 */
	vibefs_le64_set(&fs->fs_sb.sb_hdr.h_version,
	    vibefs_le64_get(&fs->fs_sb.sb_hdr.h_version) + 1);
	memcpy(s, &fs->fs_sb, SB_DISK_PART);
	memcpy((uint8_t *)s + SB_DISK_PART,
	    (const uint8_t *)&fd->fd_sb + SB_DISK_PART,
	    sizeof(*s) - SB_DISK_PART);
	s->sb_last_host = m->mnt_host;
	memcpy(s->sb_last_hostname, m->mnt_hostname,
	    sizeof(s->sb_last_hostname));
	for (round = 0; round < 2 && error == 0; round++) {
		error = vibefs_fs_label_put(fd, s, fs->fs_members,
		    fs->fs_ndisks);
		if (error == 0)
			error = vibefs_dev_flush(fd->fd_dev);
		if (error == 0)
			vibefs_fs_label_flushed(fd);
	}
	vibefs_mount_label_unlock(m);
	vibefs_os_free(s, sizeof(*s));
	return error;
}

/* Heartbeat slot 0: the first block of the heartbeat area. */
static int
hb_locate(struct vibefs_mount *m)
{
	struct vibefs_fs *fs = m->mnt_fs;
	struct vibefs_inode *ino;
	int error, chk;

	ino = vibefs_os_alloc(sizeof(*ino));
	if (ino == NULL)
		return ENOMEM;
	m->mnt_hb_ino = vibefs_le64_get(&fs->fs_sb.sb_heartbeat);
	error = vibefs_fs_read_inode(fs, m->mnt_hb_ino, ino, &chk);
	if (error == 0 && chk != VIBEFS_CHK_OK)
		error = EBADMSG;
	if (error == 0)
		error = vibefs_fs_bmap(fs, ino, 0, &m->mnt_hb_addr, NULL);
	if (error == ENOENT || error == EINVAL)
		error = EBADMSG;
	vibefs_os_free(ino, sizeof(*ino));
	return error;
}

static int
hb_read(struct vibefs_mount *m, struct vibefs_hb_slot *hb)
{
	int error;

	error = vibefs_fs_read(m->mnt_fs, m->mnt_hb_addr, hb);
	if (error != 0)
		return error;
	if (vibefs_hdr_check(hb, m->mnt_fs->fs_seed, VIBEFS_MAGIC_HEARTBEAT,
	    m->mnt_hb_addr, &m->mnt_fs->fs_meta) != VIBEFS_CHK_OK)
		return EBADMSG;
	return 0;
}

/* One beat: counter and version up, time and machine, to the disk. */
static int
hb_beat(struct vibefs_mount *m)
{
	struct vibefs_hb_slot *hb;
	struct vibefs_timespec now;
	int error;

	hb = vibefs_os_alloc(sizeof(*hb));
	if (hb == NULL)
		return ENOMEM;
	error = hb_read(m, hb);
	if (error == 0) {
		vibefs_os_realtime(&now);
		vibefs_le64_set(&hb->hb_counter,
		    vibefs_le64_get(&hb->hb_counter) + 1);
		vibefs_le64_set(&hb->hb_hdr.h_version,
		    vibefs_le64_get(&hb->hb_hdr.h_version) + 1);
		vibefs_time16_set(&hb->hb_time, &now);
		hb->hb_node = m->mnt_host;
		memcpy(hb->hb_hostname, m->mnt_hostname,
		    sizeof(hb->hb_hostname));
		vibefs_hdr_seal(hb, m->mnt_fs->fs_seed);
		error = vibefs_fs_write(m->mnt_fs, m->mnt_hb_addr, hb);
	}
	if (error == 0)
		error = vibefs_fs_flush(m->mnt_fs);
	vibefs_os_free(hb, sizeof(*hb));
	return error;
}

static void
hb_thread(void *arg)
{
	struct vibefs_mount *m = arg;
	int stop, error;

	for (;;) {
		vibefs_mutex_lock(&m->mnt_hb_lock);
		if (!m->mnt_hb_stop)
			(void)vibefs_cond_timedwait(&m->mnt_hb_cv,
			    &m->mnt_hb_lock, m->mnt_hb_interval);
		stop = m->mnt_hb_stop;
		vibefs_mutex_unlock(&m->mnt_hb_lock);
		if (stop)
			return;
		error = hb_beat(m);
		if (error != 0)
			vibefs_os_log(VIBEFS_LOG_ERR, "heartbeat write failed "
			    "(errno %d)", error);
	}
}

static void
hb_stop(struct vibefs_mount *m)
{
	if (!m->mnt_hb_running)
		return;
	vibefs_mutex_lock(&m->mnt_hb_lock);
	m->mnt_hb_stop = 1;
	vibefs_cond_broadcast(&m->mnt_hb_cv);
	vibefs_mutex_unlock(&m->mnt_hb_lock);
	vibefs_thread_join(&m->mnt_hb_thread);
	m->mnt_hb_running = 0;
}

/* The first beat, then the thread; may be used again after a stop. */
static int
mount_hb_start(struct vibefs_mount *m)
{
	int error;

	error = hb_beat(m);
	if (error != 0)
		return error;
	m->mnt_hb_stop = 0;
	error = vibefs_thread_create(&m->mnt_hb_thread, hb_thread, m,
	    "vibefs heartbeat");
	if (error == 0)
		m->mnt_hb_running = 1;
	return error;
}

/*
 * Is another mount alive? Its counter moves at least once in two of
 * its intervals; the clocks of the two machines are never compared.
 */
static int
hb_alive(struct vibefs_mount *m, int *alive, char *msg, size_t msglen)
{
	struct vibefs_hb_slot *hb;
	uint64_t first, deadline, now;
	int error;

	*alive = 0;
	hb = vibefs_os_alloc(sizeof(*hb));
	if (hb == NULL)
		return ENOMEM;
	error = hb_read(m, hb);
	if (error != 0) {
		snprintf(msg, msglen, "heartbeat slot cannot be read");
		goto out;
	}
	first = vibefs_le64_get(&hb->hb_counter);
	deadline = vibefs_os_monotime_ns() + 2 * m->mnt_hb_interval;
	vibefs_mutex_lock(&m->mnt_hb_lock);
	while ((now = vibefs_os_monotime_ns()) < deadline)
		(void)vibefs_cond_timedwait(&m->mnt_hb_cv, &m->mnt_hb_lock,
		    deadline - now);
	vibefs_mutex_unlock(&m->mnt_hb_lock);
	error = hb_read(m, hb);
	if (error != 0) {
		snprintf(msg, msglen, "heartbeat slot cannot be read");
		goto out;
	}
	if (vibefs_le64_get(&hb->hb_counter) != first) {
		*alive = 1;
		snprintf(msg, msglen, "in use: the heartbeat of host \"%.*s\" "
		    "is moving", VIBEFS_HOSTNAME_FIELD,
		    (const char *)hb->hb_hostname);
	}
out:
	vibefs_os_free(hb, sizeof(*hb));
	return error;
}

/*
 * Is a mount of this file system alive somewhere (the heartbeat of a
 * multi-host one moves)? For the tools that write without mounting. A file
 * system without the heartbeat tells nothing: *busy stays 0.
 */
int
vibefs_fs_in_use(struct vibefs_fs *fs, int *busy, char *msg, size_t msglen)
{
	struct vibefs_mount *m;
	int error;

	*busy = 0;
	if ((vibefs_le64_get(&fs->fs_sb.sb_compat) & VIBEFS_COMPAT_MULTIHOST) == 0)
		return 0;
	m = vibefs_os_alloc(sizeof(*m));
	if (m == NULL)
		return ENOMEM;
	memset(m, 0, sizeof(*m));
	vibefs_mutex_init(&m->mnt_hb_lock);
	vibefs_cond_init(&m->mnt_hb_cv);
	m->mnt_fs = fs;
	m->mnt_hb_interval = VIBEFS_HB_INTERVAL_DEF;
	error = hb_locate(m);
	if (error != 0)
		snprintf(msg, msglen, "heartbeat area damaged");
	else
		error = hb_alive(m, busy, msg, msglen);
	vibefs_cond_destroy(&m->mnt_hb_cv);
	vibefs_mutex_destroy(&m->mnt_hb_lock);
	vibefs_os_free(m, sizeof(*m));
	return error;
}

static void
mount_free(struct vibefs_mount *m)
{
	if (m->mnt_ictx != NULL)
		vibefs_ictx_destroy(m->mnt_ictx);
	if (m->mnt_alloc != NULL)
		vibefs_alloc_destroy(m->mnt_alloc);
	if (m->mnt_cache != NULL)
		vibefs_cache_destroy(m->mnt_cache);
	if (m->mnt_journal != NULL)
		vibefs_journal_close(m->mnt_journal);
	if (m->mnt_fs != NULL)
		vibefs_fs_close(m->mnt_fs);
	vibefs_cond_destroy(&m->mnt_hb_cv);
	vibefs_mutex_destroy(&m->mnt_hb_lock);
	vibefs_mutex_destroy(&m->mnt_label_lock);
	vibefs_mutex_destroy(&m->mnt_grow_lock);
	vibefs_cond_destroy(&m->mnt_rm.rm_cv);
	vibefs_mutex_destroy(&m->mnt_rm.rm_lock);
	vibefs_mutex_destroy(&m->mnt_fail_lock);
	vibefs_cond_destroy(&m->mnt_txn_cv);
	vibefs_mutex_destroy(&m->mnt_txn_lock);
	vibefs_mutex_destroy(&m->mnt_trim_lock);
	vibefs_cond_destroy(&m->mnt_xf_cv);
	vibefs_mutex_destroy(&m->mnt_xf_lock);
	vibefs_os_free(m, sizeof(*m));
}

/*
 * The allocator reserves another batch of inode generations: the labels
 * get the new ceiling before any generation of the batch is used.
 */
static int
save_gen(void *arg, uint64_t counter)
{
	struct vibefs_mount *m = arg;
	int error;

	vibefs_mutex_lock(&m->mnt_label_lock);
	vibefs_le64_set(&m->mnt_fs->fs_sb.sb_inode_gen, counter);
	error = labels_write(m, VIBEFS_SB_DIRTY, 0);
	vibefs_mutex_unlock(&m->mnt_label_lock);
	return error;
}

/* One that waits at the door of the transactions (on its stack). */
struct vibefs_txn_wait {
	struct vibefs_txn_wait *w_next;
	vibefs_cond_t	w_cv;
	uint64_t	w_seq;
	int		w_frozen_ok;
};

/* The one whose turn it is, or NULL. mnt_txn_lock held. */
static struct vibefs_txn_wait *
txn_first(struct vibefs_mount *m)
{
	struct vibefs_txn_wait *w = m->mnt_txn_queue;

	while (w != NULL && m->mnt_frozen && !w->w_frozen_ok)
		w = w->w_next;
	return w;
}

/* Something it waits for changed. mnt_txn_lock held. */
static void
txn_wake(struct vibefs_mount *m)
{
	struct vibefs_txn_wait *w = txn_first(m);

	if (w != NULL)
		vibefs_cond_signal(&w->w_cv);
}

/*
 * The journal. The cache takes a transaction (its dirty blocks) only
 * when no operation that changes metadata is between enter and leave:
 * quiesce waits for them and holds new ones back, resume lets them go.
 */
static void
txn_quiesce(void *arg)
{
	struct vibefs_mount *m = arg;

	vibefs_mutex_lock(&m->mnt_txn_lock);
	while (m->mnt_txn_quiescing)
		vibefs_cond_wait(&m->mnt_txn_cv, &m->mnt_txn_lock);
	m->mnt_txn_quiescing = 1;
	while (m->mnt_txn_ops != 0)
		vibefs_cond_wait(&m->mnt_txn_cv, &m->mnt_txn_lock);
	vibefs_mutex_unlock(&m->mnt_txn_lock);
}

static void
txn_resume(void *arg)
{
	struct vibefs_mount *m = arg;

	vibefs_mutex_lock(&m->mnt_txn_lock);
	m->mnt_txn_quiescing = 0;
	vibefs_cond_broadcast(&m->mnt_txn_cv);
	txn_wake(m);
	vibefs_mutex_unlock(&m->mnt_txn_lock);
}

void
vibefs_mount_set_discard(struct vibefs_mount *m, int on)
{
	m->mnt_discard = on != 0;
	if (m->mnt_alloc != NULL)
		vibefs_alloc_set_discard(m->mnt_alloc, m->mnt_discard);
}

int
vibefs_mount_cache(struct vibefs_mount *m, const char *spec, char *out,
    size_t len)
{
	struct vibefs_cache_stats st;
	const char *p;
	uint64_t v = 0, bytes;
	int error;

	if (spec[0] != '\0') {
		for (p = spec; *p >= '0' && *p <= '9' && v <= (1u << 20); p++)
			v = v * 10 + (uint64_t)(*p - '0');
		if (p == spec || v == 0 || v > (1u << 20))
			return EINVAL;
		if (p[0] == '%' && p[1] == '\0' && v <= 100)
			bytes = vibefs_os_physmem() / 100 * v;
		else if (p[0] == '\0')
			bytes = v << 20;
		else
			return EINVAL;
		if (bytes == 0)
			return EINVAL;
		error = vibefs_cache_set_max(m->mnt_cache, bytes);
		if (error != 0)
			return error;
	}
	vibefs_cache_get_stats(m->mnt_cache, &st);
	snprintf(out, len, "%u %u %u %u %u %llu %llu %llu", st.cs_bufs,
	    st.cs_blocks, st.cs_dirty, st.cs_min, st.cs_max,
	    (unsigned long long)st.cs_hits, (unsigned long long)st.cs_misses,
	    (unsigned long long)st.cs_evictions);
	return 0;
}

int
vibefs_mount_trim(struct vibefs_mount *m, uint64_t *bytesp)
{
	uint64_t blocks = 0;
	uint32_t region = 0, block = 0;
	int error, done = 0;

	*bytesp = 0;
	/* What waits for a commit is free, and trimmed too, after it. */
	vibefs_mutex_lock(&m->mnt_trim_lock);
	if (vibefs_mount_rdonly(m) || vibefs_mount_failed(m) != 0 ||
	    m->mnt_alloc == NULL)
		error = EROFS;
	else if (vibefs_mount_frozen(m) || vibefs_mount_removing(m))
		error = EBUSY;
	else
		error = vibefs_mount_sync(m);
	vibefs_mutex_unlock(&m->mnt_trim_lock);
	if (error != 0)
		return error;
	/* A step at a time: a commit, and all that waits for one, goes on. */
	while (error == 0 && !done) {
		vibefs_mutex_lock(&m->mnt_trim_lock);
		if (vibefs_mount_rdonly(m) || m->mnt_alloc == NULL)
			error = EROFS;
		else if (vibefs_mount_removing(m))
			error = EBUSY;
		else {
			vibefs_mount_txn_enter(m);
			error = vibefs_mount_frozen(m) ? EBUSY :
			    vibefs_alloc_trim(m->mnt_alloc, &region, &block,
			    &blocks, &done);
			vibefs_mount_txn_leave(m);
		}
		vibefs_mutex_unlock(&m->mnt_trim_lock);
	}
	*bytesp = blocks * VIBEFS_META_SIZE;
	return error;
}

/*
 * Holds every operation of the file system (the ones that go through the
 * gate of the VFS layer): returns when none is running, and none starts
 * until vibefs_mount_thaw. A sync still works while frozen (it is not an
 * operation). One freezer at a time (the caller holds mnt_grow_lock).
 */
void
vibefs_mount_freeze(struct vibefs_mount *m)
{
	vibefs_mutex_lock(&m->mnt_txn_lock);
	m->mnt_frozen = 1;
	txn_wake(m);
	while (m->mnt_txn_ops != 0)
		vibefs_cond_wait(&m->mnt_txn_cv, &m->mnt_txn_lock);
	vibefs_mutex_unlock(&m->mnt_txn_lock);
}

void
vibefs_mount_thaw(struct vibefs_mount *m)
{
	vibefs_mutex_lock(&m->mnt_txn_lock);
	m->mnt_frozen = 0;
	txn_wake(m);
	vibefs_mutex_unlock(&m->mnt_txn_lock);
}

/*
 * Freeze for a snapshot of the storage (R28, R29).  The file system is
 * made consistent on the disks, the operations are held, and every label
 * gets a freeze mark, so that a copy of the disks taken now is known as
 * a copy.  A thread of its own takes the mark off and lets go, when asked
 * or when the time is up.
 */
static int
xf_labels(struct vibefs_mount *m, uint64_t id, const char *text)
{
	struct vibefs_sb *sb = &m->mnt_fs->fs_sb;
	struct vibefs_alloc_stats st;
	struct vibefs_timespec now;
	uint32_t state = VIBEFS_SB_DIRTY;
	int error;

	if (id != 0)
		vibefs_alloc_get_stats(m->mnt_alloc, &st);
	vibefs_mutex_lock(&m->mnt_label_lock);
	/*
	 * A frozen file system is as a clean unmount leaves it: so say the
	 * labels, and a copy of the disks needs no recovery and no force.
	 * The ceiling of inode generations goes back with the thaw.
	 */
	if (id != 0) {
		m->mnt_xf_gen = vibefs_le64_get(&sb->sb_inode_gen);
		vibefs_le64_set(&sb->sb_inode_gen, st.as_gen_next);
		state = VIBEFS_SB_CLEAN;
	} else
		vibefs_le64_set(&sb->sb_inode_gen, m->mnt_xf_gen);
	memset(&sb->sb_freeze_time, 0, sizeof(sb->sb_freeze_time));
	memset(&sb->sb_freeze_host, 0, sizeof(sb->sb_freeze_host));
	memset(sb->sb_freeze_text, 0, sizeof(sb->sb_freeze_text));
	vibefs_le64_set(&sb->sb_freeze_id, id);
	if (id != 0) {
		vibefs_os_realtime(&now);
		vibefs_time16_set(&sb->sb_freeze_time, &now);
		sb->sb_freeze_host = m->mnt_host;
		text_set(sb->sb_freeze_text, sizeof(sb->sb_freeze_text),
		    text != NULL ? text : "");
	}
	m->mnt_labels_all = id == 0;
	error = labels_write(m, state, 0);
	m->mnt_labels_all = 0;
	vibefs_mutex_unlock(&m->mnt_label_lock);
	return error;
}

static void
xf_thread(void *arg)
{
	struct vibefs_mount *m = arg;
	int error;

	vibefs_mutex_lock(&m->mnt_xf_lock);
	while (!m->mnt_xf_release) {
		if (vibefs_cond_timedwait(&m->mnt_xf_cv, &m->mnt_xf_lock,
		    m->mnt_xf_timeout) == ETIMEDOUT && !m->mnt_xf_release) {
			vibefs_os_log(VIBEFS_LOG_WARN, "frozen for too long: "
			    "thawed now; a snapshot taken from here on has no "
			    "freeze mark");
			break;
		}
	}
	vibefs_mutex_unlock(&m->mnt_xf_lock);
	error = xf_labels(m, 0, NULL);
	if (error != 0) {
		/*
		 * A label may still say clean and frozen: writing on would
		 * make that a lie.
		 */
		vibefs_os_log(VIBEFS_LOG_ERR, "thaw: the freeze mark could "
		    "not be removed (errno %d): the file system is "
		    "read-only now", error);
		vibefs_mount_set_failed(m, error);
	}
	/* Frozen ends here: what was waiting goes on. */
	vibefs_mutex_lock(&m->mnt_xf_lock);
	m->mnt_xf_error = error;
	m->mnt_xfrozen = 0;
	vibefs_cond_broadcast(&m->mnt_xf_cv);
	vibefs_mutex_unlock(&m->mnt_xf_lock);
	vibefs_mount_data_resume(m);
	if (m->mnt_thawed != NULL)
		m->mnt_thawed(m->mnt_thawed_arg);
	vibefs_mutex_lock(&m->mnt_xf_lock);
	m->mnt_xf_done = m->mnt_xf_seq;
	vibefs_cond_broadcast(&m->mnt_xf_cv);
	vibefs_mutex_unlock(&m->mnt_xf_lock);
}

void
vibefs_mount_thaw_wait(struct vibefs_mount *m)
{
	int waited = 0;

	vibefs_mutex_lock(&m->mnt_xf_lock);
	while (m->mnt_xfrozen) {
		if (!waited && m->mnt_wait_hook != NULL) {
			/* Without the lock: it may make a thread. */
			vibefs_mutex_unlock(&m->mnt_xf_lock);
			m->mnt_wait_hook(m->mnt_wait_arg, 1);
			waited = 1;
			vibefs_mutex_lock(&m->mnt_xf_lock);
			continue;
		}
		vibefs_cond_wait(&m->mnt_xf_cv, &m->mnt_xf_lock);
	}
	vibefs_mutex_unlock(&m->mnt_xf_lock);
	if (waited)
		m->mnt_wait_hook(m->mnt_wait_arg, -1);
}

void
vibefs_mount_set_data_hooks(struct vibefs_mount *m, int (*flush)(void *),
    void (*stop)(void *), void (*resume)(void *), void *arg)
{
	m->mnt_data_arg = arg;
	m->mnt_data_flush = flush;
	m->mnt_data_stop = stop;
	m->mnt_data_resume = resume;
}

void
vibefs_mount_data_stop(struct vibefs_mount *m)
{
	if (m->mnt_data_stop != NULL)
		m->mnt_data_stop(m->mnt_data_arg);
}

void
vibefs_mount_data_resume(struct vibefs_mount *m)
{
	if (m->mnt_data_resume != NULL)
		m->mnt_data_resume(m->mnt_data_arg);
}

void
vibefs_mount_set_wait_hook(struct vibefs_mount *m, void (*fn)(void *, int),
    void *arg)
{
	m->mnt_wait_arg = arg;
	m->mnt_wait_hook = fn;
}

int
vibefs_mount_frozen(struct vibefs_mount *m)
{
	int frozen;

	vibefs_mutex_lock(&m->mnt_xf_lock);
	frozen = m->mnt_xfrozen;
	vibefs_mutex_unlock(&m->mnt_xf_lock);
	return frozen;
}

/* The thread of the last freeze, which has finished. mnt_grow_lock held. */
static void
xf_reap(struct vibefs_mount *m)
{
	if (m->mnt_xf_joinable) {
		vibefs_thread_join(&m->mnt_xf_thread);
		m->mnt_xf_joinable = 0;
	}
}

int
vibefs_mount_ext_freeze(struct vibefs_mount *m, const char *text,
    unsigned seconds, char *msg, size_t msglen)
{
	uint64_t id = 0;
	int error, held = 0, stopped = 0, i;

	msg[0] = '\0';
	if (seconds == 0)
		seconds = VIBEFS_FREEZE_DEF;
	if (seconds > VIBEFS_FREEZE_MAX) {
		snprintf(msg, msglen, "at most %u seconds",
		    (unsigned)VIBEFS_FREEZE_MAX);
		return EINVAL;
	}
	vibefs_mutex_lock(&m->mnt_grow_lock);
	if (m->mnt_nofreeze) {
		snprintf(msg, msglen, "the mount is ending");
		error = EBUSY;
		goto out;
	}
	if (vibefs_mount_rdonly(m) || vibefs_mount_failed(m) != 0) {
		snprintf(msg, msglen, "the file system is read-only");
		error = EROFS;
		goto out;
	}
	if (vibefs_mount_removing(m)) {
		snprintf(msg, msglen, "a disk is being removed");
		error = EBUSY;
		goto out;
	}
	if (vibefs_mount_frozen(m)) {
		snprintf(msg, msglen, "frozen already");
		error = EBUSY;
		goto out;
	}
	xf_reap(m);
	/*
	 * Most of the writing is done with the operations going on. The data
	 * written so far goes first; then none is sent until the thaw.
	 */
	error = 0;
	if (m->mnt_data_flush != NULL)
		error = m->mnt_data_flush(m->mnt_data_arg);
	if (error == 0) {
		vibefs_mount_data_stop(m);
		stopped = 1;
		error = vibefs_mount_sync(m);
	}
	if (error == 0) {
		vibefs_mount_freeze(m);
		held = 1;
		/*
		 * What the first sync released dirties bitmaps, which the
		 * second writes.
		 */
		for (i = 0; error == 0 && i < 2; i++)
			error = vibefs_mount_sync(m);
	}
	if (error == 0) {
		while (id == 0)
			vibefs_os_random(&id, sizeof(id));
		error = xf_labels(m, id, text);
	}
	if (error == 0) {
		m->mnt_xf_timeout = (uint64_t)seconds * 1000000000ull;
		m->mnt_xf_release = 0;
		m->mnt_xf_error = 0;
		/* Set while all is held: no operation sees it change. */
		vibefs_mutex_lock(&m->mnt_xf_lock);
		m->mnt_xfrozen = 1;
		m->mnt_xf_seq++;
		vibefs_mutex_unlock(&m->mnt_xf_lock);
		error = vibefs_thread_create(&m->mnt_xf_thread, xf_thread, m,
		    "vibefs-freeze");
		if (error == 0)
			m->mnt_xf_joinable = 1;
		else {
			vibefs_mutex_lock(&m->mnt_xf_lock);
			m->mnt_xfrozen = 0;
			/* A thaw may be waiting for this one. */
			m->mnt_xf_done = m->mnt_xf_seq;
			vibefs_cond_broadcast(&m->mnt_xf_cv);
			vibefs_mutex_unlock(&m->mnt_xf_lock);
		}
	}
	if (error != 0) {
		if (id != 0) {
			int e = xf_labels(m, 0, NULL);

			if (e != 0)
				vibefs_mount_set_failed(m, e);
		}
		snprintf(msg, msglen, "freeze failed (errno %d)", error);
	}
	/* From here on only what changes something waits. */
	if (held)
		vibefs_mount_thaw(m);
	if (error != 0 && stopped)
		vibefs_mount_data_resume(m);
	if (error != 0 && m->mnt_thawed != NULL)
		m->mnt_thawed(m->mnt_thawed_arg);
out:
	vibefs_mutex_unlock(&m->mnt_grow_lock);
	return error;
}

void
vibefs_mount_end_freezes(struct vibefs_mount *m)
{
	/* A freeze under way finishes first, and is then thawed. */
	vibefs_mutex_lock(&m->mnt_grow_lock);
	m->mnt_nofreeze = 1;
	vibefs_mutex_unlock(&m->mnt_grow_lock);
	(void)vibefs_mount_ext_thaw(m);
}

void
vibefs_mount_set_thawed_hook(struct vibefs_mount *m, void (*fn)(void *),
    void *arg)
{
	m->mnt_thawed_arg = arg;
	m->mnt_thawed = fn;
}

int
vibefs_mount_ext_thaw(struct vibefs_mount *m)
{
	unsigned seq;
	int error;

	vibefs_mutex_lock(&m->mnt_xf_lock);
	if (!m->mnt_xfrozen) {
		vibefs_mutex_unlock(&m->mnt_xf_lock);
		return EINVAL;
	}
	seq = m->mnt_xf_seq;
	/* Until the thread of this freeze is through. */
	m->mnt_xf_release = 1;
	vibefs_cond_broadcast(&m->mnt_xf_cv);
	while (m->mnt_xf_done != seq && m->mnt_xf_seq == seq)
		vibefs_cond_wait(&m->mnt_xf_cv, &m->mnt_xf_lock);
	error = m->mnt_xf_error;
	vibefs_mutex_unlock(&m->mnt_xf_lock);
	return error;
}

/* Too much uncommitted, or freed blocks that are needed: commit. */
static void
txn_make_room(struct vibefs_mount *m)
{
	if (!vibefs_mount_rdonly(m) &&
	    (vibefs_cache_wants_commit(m->mnt_cache) ||
	    (m->mnt_alloc != NULL &&
	    vibefs_alloc_wants_commit(m->mnt_alloc))))
		(void)vibefs_mount_sync(m);
}

/*
 * Does an operation that dirties up to n blocks fit in the next transaction,
 * with what is dirty, what the commit itself will dirty, and all that the
 * operations inside may still dirty? alone: with none of them inside; owed:
 * what the commit will dirty counts. One that asks for more than a transaction
 * holds fits only when it is the whole of it. mnt_txn_lock held.
 */
static int
txn_fits(struct vibefs_mount *m, unsigned n, int alone, int owed)
{
	unsigned cap = vibefs_cache_capacity(m->mnt_cache);
	uint64_t need;

	if (cap == 0 || vibefs_mount_rdonly(m) ||
	    vibefs_mount_failed(m) != 0 || vibefs_cache_dead(m->mnt_cache))
		return 1;
	need = n < cap ? n : cap;
	if (!alone)
		need += m->mnt_txn_inside;
	if (owed && m->mnt_alloc != NULL)
		need += vibefs_alloc_owed(m->mnt_alloc);
	return need <= vibefs_cache_room(m->mnt_cache);
}

static void
pause_ns(uint64_t ns)
{
	vibefs_mutex_t lock;
	vibefs_cond_t cv;

	/* Nobody signals it. */
	vibefs_mutex_init(&lock);
	vibefs_cond_init(&cv);
	vibefs_mutex_lock(&lock);
	(void)vibefs_cond_timedwait(&cv, &lock, ns);
	vibefs_mutex_unlock(&lock);
	vibefs_cond_destroy(&cv);
	vibefs_mutex_destroy(&lock);
}

#define ROOM_TRIES	10
uint64_t vibefs_mount_room_pause = 100000000ull;	/* ns */

/* After so many commits that ended well, what is still owed stays owed. */
#define ROOM_EMPTY	3

/*
 * Makes room with a commit, for the first of those that wait. mnt_txn_lock
 * held, and let go meanwhile.
 */
static void
txn_commit(struct vibefs_mount *m, int *fails, int *empty)
{
	int error;

	vibefs_mutex_unlock(&m->mnt_txn_lock);
	error = vibefs_cache_sync(m->mnt_cache);
	if (error == 0)
		++*empty;
	else if (++*fails == ROOM_TRIES) {
		vibefs_os_log(VIBEFS_LOG_ERR, "the journal is full and cannot "
		    "be written (errno %d): the file system is failed", error);
		vibefs_mount_set_failed(m, error);
	} else
		pause_ns(vibefs_mount_room_pause);
	vibefs_mutex_lock(&m->mnt_txn_lock);
}

/*
 * The door of a transaction, for an operation that dirties up to n blocks.
 * A transaction is never split, so what does not fit waits: for the
 * operations inside to give back what they did not use, or for a commit,
 * which the first of those that wait makes. Nobody passes one that came
 * before, or small operations would keep a big one out for ever. If the
 * commits keep failing the file system fails (no operation changes anything
 * any more) rather than wait for ever. frozen_ok: does not wait for a thaw,
 * nor for those that do.
 */
static void
txn_enter(struct vibefs_mount *m, unsigned n, int frozen_ok)
{
	struct vibefs_txn_wait w, **pp;
	int fails = 0, empty = 0;

	vibefs_mutex_lock(&m->mnt_txn_lock);
	if (m->mnt_txn_quiescing || (m->mnt_frozen && !frozen_ok) ||
	    txn_first(m) != NULL || !txn_fits(m, n, 0, 1)) {
		vibefs_cond_init(&w.w_cv);
		w.w_next = NULL;
		w.w_seq = ++m->mnt_txn_seq;
		w.w_frozen_ok = frozen_ok;
		for (pp = &m->mnt_txn_queue; *pp != NULL; pp = &(*pp)->w_next)
			;
		*pp = &w;
		for (;;) {
			if (txn_first(m) != &w || m->mnt_txn_quiescing)
				vibefs_cond_wait(&w.w_cv, &m->mnt_txn_lock);
			else if (txn_fits(m, n, 0, 1))
				break;
			else if (txn_fits(m, n, 1, 1))
				/* Those inside leave. */
				vibefs_cond_wait(&w.w_cv, &m->mnt_txn_lock);
			else if (empty >= ROOM_EMPTY && m->mnt_txn_ops == 0 &&
			    txn_fits(m, n, 1, 0))
				/* What is owed cannot be freed now. */
				break;
			else
				txn_commit(m, &fails, &empty);
		}
		for (pp = &m->mnt_txn_queue; *pp != &w; pp = &(*pp)->w_next)
			;
		*pp = w.w_next;
		vibefs_cond_destroy(&w.w_cv);
		/* vibefs_mount_let_in. */
		vibefs_cond_broadcast(&m->mnt_txn_cv);
	}
	m->mnt_txn_ops++;
	m->mnt_txn_inside += n;
	/* There may be room for the next one too. */
	txn_wake(m);
	vibefs_mutex_unlock(&m->mnt_txn_lock);
}

void
vibefs_mount_txn_enter_n(struct vibefs_mount *m, unsigned n)
{
	txn_make_room(m);
	txn_enter(m, n, 0);
}

void
vibefs_mount_txn_leave_n(struct vibefs_mount *m, unsigned n)
{
	vibefs_mutex_lock(&m->mnt_txn_lock);
	m->mnt_txn_inside -= n;
	if (--m->mnt_txn_ops == 0)
		vibefs_cond_broadcast(&m->mnt_txn_cv);
	txn_wake(m);
	vibefs_mutex_unlock(&m->mnt_txn_lock);
}

void
vibefs_mount_txn_enter(struct vibefs_mount *m)
{
	vibefs_mount_txn_enter_n(m, VIBEFS_TXN_FULL);
}

void
vibefs_mount_txn_leave(struct vibefs_mount *m)
{
	vibefs_mount_txn_leave_n(m, VIBEFS_TXN_FULL);
}

void
vibefs_mount_let_in(struct vibefs_mount *m, uint64_t ns)
{
	uint64_t last;

	vibefs_mutex_lock(&m->mnt_txn_lock);
	last = m->mnt_txn_seq;
	while (m->mnt_txn_queue != NULL && m->mnt_txn_queue->w_seq <= last)
		vibefs_cond_wait(&m->mnt_txn_cv, &m->mnt_txn_lock);
	vibefs_mutex_unlock(&m->mnt_txn_lock);
	pause_ns(ns);
}

/* Left with vibefs_mount_txn_leave_n. */
void
vibefs_mount_frozen_txn_enter(struct vibefs_mount *m, unsigned n)
{
	txn_enter(m, n, 1);
}

/*
 * The gate as the inode layer uses it. It runs inside syncs made while the
 * operations are frozen, and as part of the unmount and the remount, so it
 * does not wait for a thaw.
 */
static void
ictx_gate_enter(void *arg)
{
	struct vibefs_mount *m = arg;

	/*
	 * This one is used inside a sync, so room is made by committing the
	 * cache alone: a whole sync would come back here.
	 */
	if (!vibefs_mount_rdonly(m) &&
	    vibefs_cache_wants_commit(m->mnt_cache))
		(void)vibefs_cache_sync(m->mnt_cache);
	vibefs_mount_frozen_txn_enter(m, VIBEFS_TXN_FULL);
}

static void
ictx_gate_enter_room(void *arg)
{
	txn_make_room(arg);
	vibefs_mount_frozen_txn_enter(arg, VIBEFS_TXN_FULL);
}

static void
ictx_gate_leave(void *arg)
{
	vibefs_mount_txn_leave(arg);
}

static const struct vibefs_ictx_gate ictx_gate = {
	ictx_gate_enter, ictx_gate_enter_room, ictx_gate_leave
};

/*
 * Opens the journal: a file system without one is not mounted.  A read-only
 * mount does not replay: with a transaction committed and not applied it
 * says so.
 *
 * With the journal damaged there is no mount that writes.  A read-only one
 * is let in, to rescue what is there, if the labels say clean, or with
 * force if they do not; it goes on with no journal (mnt_journal NULL), and
 * never becomes read-write.
 */
static int
mount_journal_open(struct vibefs_mount *m, int flags, char *msg,
    size_t msglen)
{
	uint64_t seq;
	uint32_t count;
	int error, pending = 0;

	error = vibefs_journal_open(m->mnt_fs, &m->mnt_journal);
	if (error == ENOENT) {
		snprintf(msg, msglen, "no journal: made by an older version; "
		    "this one does not mount it");
		return ENOTSUP;
	}
	if (error == ENOTSUP) {
		snprintf(msg, msglen, "journal version not supported");
		return error;
	}
	if (error == 0 && m->mnt_rdonly) {
		error = vibefs_journal_pending(m->mnt_journal, &pending, &seq,
		    &count);
		if (error != 0) {
			vibefs_journal_close(m->mnt_journal);
			m->mnt_journal = NULL;
		}
	}
	if (error == ENOMEM) {
		snprintf(msg, msglen, "out of memory");
		return error;
	}
	if (error != 0) {
		if (!m->mnt_rdonly) {
			snprintf(msg, msglen, "the journal is damaged (errno "
			    "%d): run fsck_vibefs", error);
			return error;
		}
		if (vibefs_le32_get(&m->mnt_fs->fs_sb.sb_state) !=
		    VIBEFS_SB_CLEAN && !(flags & VIBEFS_MNT_FORCE)) {
			snprintf(msg, msglen, "the journal is damaged (errno "
			    "%d) and the file system was not unmounted "
			    "cleanly: -o ro,force mounts it as it is", error);
			return error;
		}
		vibefs_os_log(VIBEFS_LOG_WARN, "mount: the journal is damaged "
		    "(errno %d): read-only, to copy the data out", error);
		return 0;
	}
	if (pending && (vibefs_le64_get(&m->mnt_fs->fs_sb.sb_ro_compat) &
	    ~VIBEFS_RO_COMPAT_SUPPORTED) != 0) {
		snprintf(msg, msglen, "the journal has a committed "
		    "transaction of %u blocks that is not yet in place, and "
		    "this version does not write to this file system: use "
		    "the version that wrote it", count);
		return EBUSY;
	}
	if (pending) {
		snprintf(msg, msglen, "the journal has a committed "
		    "transaction of %u blocks that is not yet in place: mount "
		    "read-write once, or run vibefsdebug journal -r", count);
		return EBUSY;
	}
	return 0;
}

/*
 * What a read-write mount does between the checks of the labels and the
 * cache: the checks of the state (not unmounted cleanly, another mount
 * alive), the labels marked dirty, the heartbeat, and the repair of the
 * critical metadata of region 0. *labeled says the labels may have been
 * written (the caller puts them back if it fails); *unclean, that the state
 * was not clean (the free summary is to be rebuilt). Used by the mount and
 * by the remount to read-write; on an error the heartbeat is stopped, the
 * labels are the caller's to restore.
 */
static int
mount_rw_enter(struct vibefs_mount *m, int flags, int *uncleanp, int *labeledp,
    char *msg, size_t msglen)
{
	struct vibefs_crit_repair rp;
	const struct vibefs_sb *sb = &m->mnt_fs->fs_sb;
	uint32_t replayed = 0;
	int error, alive;

	*uncleanp = *labeledp = 0;
	m->mnt_multihost = (vibefs_le64_get(&sb->sb_compat) &
	    VIBEFS_COMPAT_MULTIHOST) != 0;
	if (m->mnt_multihost) {
		error = hb_locate(m);
		if (error != 0) {
			snprintf(msg, msglen, "heartbeat area damaged");
			return error;
		}
	}
	/* A frozen file system says clean while it is mounted. */
	if (((vibefs_le32_get(&sb->sb_state) != VIBEFS_SB_CLEAN ||
	    (flags & VIBEFS_MNT_THAW)) && !(flags & VIBEFS_MNT_FORCE)) ||
	    (flags & VIBEFS_MNT_ALIVE)) {
		if (m->mnt_multihost) {
			error = hb_alive(m, &alive, msg, msglen);
			if (error == 0 && alive)
				error = EBUSY;
			if (error != 0)
				return error;
		}
		/* The replay below puts right what an unclean stop left. */
	}
	*uncleanp = vibefs_le32_get(&sb->sb_state) != VIBEFS_SB_CLEAN;
	/* A write that fails may have gone half way: counts as written. */
	*labeledp = 1;
	error = labels_write(m, VIBEFS_SB_DIRTY, 1);
	if (error != 0) {
		snprintf(msg, msglen, "labels cannot be written (errno %d)",
		    error);
		return error;
	}
	if (m->mnt_multihost) {
		error = mount_hb_start(m);
		if (error != 0) {
			snprintf(msg, msglen, "heartbeat cannot start (errno "
			    "%d)", error);
			return error;
		}
	}

	/*
	 * A copy of the critical metadata of region 0 that is bad or
	 * older (a stop between the two writes of a block, a bad
	 * sector) is rewritten from the good one before the cache
	 * can write those blocks.
	 */
	error = vibefs_crit_repair(m->mnt_fs, &rp);
	if (error != 0) {
		snprintf(msg, msglen, "critical metadata: out of memory");
		return error;
	}
	if (rp.rp_fixed != 0)
		vibefs_os_log(VIBEFS_LOG_WARN, "mount: %u critical "
		    "block(s) of region 0 had a bad or older copy, "
		    "rewritten", rp.rp_fixed);
	if (rp.rp_failed != 0)
		vibefs_os_log(VIBEFS_LOG_ERR, "mount: %u critical "
		    "block(s) of region 0 could not be rewritten "
		    "(errno %d)", rp.rp_failed, rp.rp_error);
	if (rp.rp_lost != 0 && !(flags & VIBEFS_MNT_FORCE)) {
		snprintf(msg, msglen, "%u critical block(s) of region "
		    "0 are bad in both copies: mount read-only and "
		    "run vibefsdebug critical, or force", rp.rp_lost);
		return EIO;
	}
	error = vibefs_journal_replay(m->mnt_journal, &replayed);
	if (error != 0) {
		snprintf(msg, msglen, "the journal cannot be replayed "
		    "(errno %d)", error);
		return error;
	}
	if (replayed != 0)
		vibefs_os_log(VIBEFS_LOG_WARN, "mount: journal "
		    "replayed: %u blocks", replayed);
	m->mnt_replayed = replayed;
	if (replayed != 0) {
		/* The replay may have put newer map blocks in place. */
		error = vibefs_fs_imap_load(m->mnt_fs, msg, msglen);
		if (error != 0)
			return error;
	}
	if (m->mnt_fs->fs_imap_lost != 0) {
		snprintf(msg, msglen, "%u block(s) of the inode map cannot be "
		    "used: mount read-only and run vibefsck",
		    m->mnt_fs->fs_imap_lost);
		return EIO;
	}
	return 0;
}

/*
 * The floor and the ceiling asked for, in bytes. A bound left out gives
 * way to the other; EINVAL if both were given and cross.
 */
static int
cache_bounds(const struct vibefs_mount_args *a, uint64_t *minp,
    uint64_t *maxp)
{
	uint64_t ram = vibefs_os_physmem(), min, max;
	int has_min = a->ma_cache_min != 0 || a->ma_cache_min_pct != 0;
	int has_max = a->ma_cache_max != 0 || a->ma_cache_max_pct != 0;

	if (a->ma_cache_bytes != 0) {
		*minp = *maxp = a->ma_cache_bytes;
		return 0;
	}
	if (a->ma_cache_min_pct > 100 || a->ma_cache_max_pct > 100)
		return EINVAL;
	max = a->ma_cache_max_pct != 0 ? ram / 100 * a->ma_cache_max_pct :
	    a->ma_cache_max;
	if (!has_max)
		max = ram != 0 ? ram / 100 * VIBEFS_CACHE_MAX_PCT :
		    VIBEFS_CACHE_MIN_DEF;
	min = a->ma_cache_min_pct != 0 ? ram / 100 * a->ma_cache_min_pct :
	    a->ma_cache_min;
	if (!has_min) {
		/* A small machine: not more than a twentieth of it. */
		min = VIBEFS_CACHE_MIN_DEF;
		if (ram != 0 && min > ram / 20)
			min = ram / 20;
	}
	if (min > max) {
		if (has_min && has_max)
			return EINVAL;
		if (has_min)
			max = min;
		else
			min = max;
	}
	/* 0 would mean the default to the cache. */
	*minp = min != 0 ? min : 1;
	*maxp = max != 0 ? max : 1;
	return 0;
}

int
vibefs_sb_writable(const struct vibefs_sb *sb, char *msg, size_t msglen)
{
	uint64_t bits;

	bits = vibefs_le64_get(&sb->sb_incompat) & ~VIBEFS_INCOMPAT_SUPPORTED;
	if (bits != 0) {
		snprintf(msg, msglen, "incompat features %#llx not supported",
		    (unsigned long long)bits);
		return ENOTSUP;
	}
	bits = vibefs_le64_get(&sb->sb_ro_compat) & ~VIBEFS_RO_COMPAT_SUPPORTED;
	if (bits != 0) {
		snprintf(msg, msglen, "ro_compat features %#llx: this version "
		    "does not write to this file system",
		    (unsigned long long)bits);
		return EROFS;
	}
	return 0;
}

int
vibefs_mount(struct vibefs_dev *const *devs, unsigned ndevs,
    const struct vibefs_mount_args *a, struct vibefs_mount **mp, char *msg,
    size_t msglen)
{
	struct vibefs_cache_params cp;
	struct vibefs_alloc_params ap;
	struct vibefs_mount *m;
	unsigned nreaped;
	const struct vibefs_sb *sb;
	char name[256];
	uint64_t bits;
	int flags = a->ma_flags, error, labeled = 0, unclean = 0;
	uint64_t cmin, cmax;

	*mp = NULL;
	msg[0] = '\0';
	if (cache_bounds(a, &cmin, &cmax) != 0) {
		snprintf(msg, msglen, "cachemin is above cachemax, or a "
		    "percentage is over 100");
		return EINVAL;
	}
	if (flags & VIBEFS_MNT_DEGRADED)
		flags |= VIBEFS_MNT_RDONLY;
	m = vibefs_os_alloc(sizeof(*m));
	if (m == NULL) {
		snprintf(msg, msglen, "out of memory");
		return ENOMEM;
	}
	vibefs_mutex_init(&m->mnt_hb_lock);
	vibefs_mutex_init(&m->mnt_label_lock);
	vibefs_mutex_init(&m->mnt_grow_lock);
	vibefs_mutex_init(&m->mnt_rm.rm_lock);
	vibefs_cond_init(&m->mnt_rm.rm_cv);
	vibefs_mutex_init(&m->mnt_fail_lock);
	vibefs_mutex_init(&m->mnt_txn_lock);
	vibefs_mutex_init(&m->mnt_trim_lock);
	vibefs_mutex_init(&m->mnt_xf_lock);
	vibefs_cond_init(&m->mnt_xf_cv);
	vibefs_cond_init(&m->mnt_txn_cv);
	vibefs_cond_init(&m->mnt_hb_cv);
	m->mnt_rdonly = (flags & VIBEFS_MNT_RDONLY) != 0;
	m->mnt_degraded = (flags & VIBEFS_MNT_DEGRADED) != 0;
	m->mnt_gen_batch = a->ma_gen_batch;
	m->mnt_no_reserve = a->ma_no_reserve;
	m->mnt_discard = a->ma_discard;
	m->mnt_hb_interval = a->ma_heartbeat_ns != 0 ? a->ma_heartbeat_ns :
	    VIBEFS_HB_INTERVAL_DEF;
	if (a->ma_host_id != NULL) {
		memcpy(m->mnt_host.b, a->ma_host_id, sizeof(m->mnt_host.b));
		snprintf(name, sizeof(name), "%s", a->ma_host_name != NULL ?
		    a->ma_host_name : "");
	} else
		vibefs_os_hostid(m->mnt_host.b, name, sizeof(name));
	text_set(m->mnt_hostname, sizeof(m->mnt_hostname), name);

	error = vibefs_fs_open_flags(devs, ndevs,
	    (flags & VIBEFS_MNT_DEGRADED) ? VIBEFS_FS_DEGRADED : 0,
	    &m->mnt_fs, msg, msglen);
	if (error != 0)
		goto fail;
	sb = &m->mnt_fs->fs_sb;
	if (vibefs_le32_get(&sb->sb_format) != VIBEFS_FORMAT_VERSION) {
		error = EINVAL;
		snprintf(msg, msglen, "format version %u not supported",
		    vibefs_le32_get(&sb->sb_format));
		goto fail;
	}
	bits = vibefs_le64_get(&sb->sb_incompat) & ~VIBEFS_INCOMPAT_SUPPORTED;
	if (bits != 0) {
		error = ENOTSUP;
		snprintf(msg, msglen, "incompat features %#llx not supported",
		    (unsigned long long)bits);
		goto fail;
	}
	bits = vibefs_le64_get(&sb->sb_ro_compat) & ~VIBEFS_RO_COMPAT_SUPPORTED;
	if (bits != 0 && !m->mnt_rdonly) {
		error = EROFS;
		snprintf(msg, msglen, "ro_compat features %#llx: read-only "
		    "mount only", (unsigned long long)bits);
		goto fail;
	}
	error = marks_check(m->mnt_fs, m->mnt_rdonly,
	    (flags & VIBEFS_MNT_THAW) != 0, msg, msglen);
	if (error != 0)
		goto fail;
	if ((flags & VIBEFS_MNT_THAW) != 0 && !m->mnt_rdonly) {
		struct vibefs_sb *s = &m->mnt_fs->fs_sb;

		vibefs_le64_set(&s->sb_freeze_id, 0);
		memset(&s->sb_freeze_time, 0, sizeof(s->sb_freeze_time));
		memset(&s->sb_freeze_host, 0, sizeof(s->sb_freeze_host));
		memset(s->sb_freeze_text, 0, sizeof(s->sb_freeze_text));
	}
	error = mount_journal_open(m, flags, msg, msglen);
	if (error != 0)
		goto fail;

	if (!m->mnt_rdonly) {
		error = mount_rw_enter(m, flags, &unclean, &labeled, msg, msglen);
		if (error != 0)
			goto fail;
	}

	memset(&cp, 0, sizeof(cp));
	cp.cp_min_bytes = cmin;
	cp.cp_bytes = cmax;
	cp.cp_interval_ns = a->ma_writeback_ns;
	cp.cp_rdonly = m->mnt_rdonly;
	cp.cp_journal = m->mnt_journal;
	cp.cp_quiesce = txn_quiesce;
	cp.cp_resume = txn_resume;
	cp.cp_failed = cache_failed;
	cp.cp_arg = m;
	error = vibefs_cache_create(m->mnt_fs, &cp, &m->mnt_cache);
	if (error != 0) {
		snprintf(msg, msglen, "cache cannot start (errno %d)", error);
		goto fail;
	}
	if (!m->mnt_rdonly) {
		vibefs_region_moves_finish(m->mnt_fs);
		/* After an unclean stop the free summary is rebuilt. */
		memset(&ap, 0, sizeof(ap));
		ap.ap_gen_batch = a->ma_gen_batch;
		ap.ap_recount = unclean || (a->ma_flags & VIBEFS_MNT_RECOUNT);
		ap.ap_reserve = !m->mnt_no_reserve;
		ap.ap_save_gen = save_gen;
		ap.ap_arg = m;
		error = vibefs_alloc_create(m->mnt_fs, m->mnt_cache, &ap,
		    &m->mnt_alloc);
		if (error != 0) {
			snprintf(msg, msglen, "allocator cannot start (errno "
			    "%d)", error);
			goto fail;
		}
		vibefs_alloc_set_discard(m->mnt_alloc, m->mnt_discard);
	}
	error = vibefs_ictx_create(m->mnt_fs, m->mnt_cache, m->mnt_alloc,
	    &m->mnt_ictx);
	if (error != 0) {
		snprintf(msg, msglen, "inode layer cannot start (errno %d)",
		    error);
		goto fail;
	}
	vibefs_ictx_set_gate(m->mnt_ictx, &ictx_gate, m);
	error = vibefs_cache_start(m->mnt_cache);
	if (error != 0) {
		snprintf(msg, msglen, "cache cannot start (errno %d)", error);
		goto fail;
	}
	if (!m->mnt_rdonly) {
		/*
		 * Files deleted while open, and truncations that did not
		 * finish, before the last stop. Failing is not fatal: the
		 * records stay for the next mount.
		 */
		error = vibefs_orphans_reap(m->mnt_ictx, &nreaped);
		if (error != 0)
			vibefs_os_log(VIBEFS_LOG_WARN, "mount: orphan list: "
			    "%u done, then errno %d", nreaped, error);
	}
	*mp = m;
	return 0;
fail:
	/*
	 * Nothing but the labels was written: they go back to what they
	 * said (dirty after an unclean stop, even when forced).
	 */
	if (labeled)
		(void)labels_write(m, unclean ? VIBEFS_SB_DIRTY :
		    VIBEFS_SB_CLEAN, 0);
	hb_stop(m);
	mount_free(m);
	return error;
}

int
vibefs_mount_sync(struct vibefs_mount *m)
{
	uint64_t pos = 0;
	uint32_t r;
	unsigned room;
	int error = 0, e, more = 1;

	/* Inodes the cache refused come first: the sync must carry them. */
	if (m->mnt_ictx != NULL)
		error = vibefs_ictx_flush(m->mnt_ictx);
	/* What cannot be extended now stays as it is, for the next sync. */
	for (r = 0; m->mnt_alloc != NULL && vibefs_mount_failed(m) == 0 &&
	    vibefs_alloc_extend_next(m->mnt_alloc, &r); r++) {
		room = vibefs_alloc_region_cost(m->mnt_alloc);
		vibefs_mount_frozen_txn_enter(m, room);
		(void)vibefs_alloc_extend_finish(m->mnt_alloc, r);
		vibefs_mount_txn_leave_n(m, room);
	}
	/* The summary is a hint: the blocks are written even if it fails. */
	while (more && m->mnt_alloc != NULL) {
		vibefs_mount_frozen_txn_enter(m, VIBEFS_TXN_SMALL);
		e = vibefs_alloc_flush_step(m->mnt_alloc, &pos, &more);
		vibefs_mount_txn_leave_n(m, VIBEFS_TXN_SMALL);
		if (error == 0)
			error = e;
	}
	e = vibefs_cache_sync(m->mnt_cache);
	return error != 0 ? error : e;
}

/*
 * Everything to the disks, for the unmount and for the remount to
 * read-only: the orphans (when no node is in memory, since a file
 * deleted while open waits for the next mount otherwise), then syncs
 * until a sync frees nothing more, then the checks that the disk is what
 * a clean file system must be. The background writer must be stopped.
 * On success *st is the state of the allocator, for the inode generation
 * the labels keep.
 */
static int
mount_flush_all(struct vibefs_mount *m, const char *what,
    struct vibefs_alloc_stats *st)
{
	uint64_t released;
	uint32_t r;
	unsigned nreaped;
	int error, tries;

	/* Big files already deleted, whose blocks are being freed. */
	error = vibefs_ictx_reclaim(m->mnt_ictx);
	if (error != 0)
		vibefs_os_log(VIBEFS_LOG_WARN, "%s: files being deleted wait "
		    "for the next mount (errno %d)", what, error);
	/*
	 * Nobody holds a file any more: what was deleted while open
	 * is deleted now. With inodes still in memory it waits for
	 * the next mount.
	 */
	if (vibefs_ictx_count(m->mnt_ictx) == 0) {
		error = vibefs_orphans_reap(m->mnt_ictx, &nreaped);
		if (error != 0)
			vibefs_os_log(VIBEFS_LOG_WARN, "%s: orphan list: %u "
			    "done, then errno %d", what, nreaped, error);
	}
	/*
	 * The first sync takes to the disk what freed blocks; once it
	 * is done they are free, and the next sync writes that. Again
	 * while a sync still frees something (a retried release), or a
	 * region is to be extended (vibefs_mount_sync does it).
	 */
	error = vibefs_mount_sync(m);
	for (tries = 0; error == 0 && tries < 4; tries++) {
		vibefs_alloc_get_stats(m->mnt_alloc, st);
		released = st->as_released;
		error = vibefs_mount_sync(m);
		vibefs_alloc_get_stats(m->mnt_alloc, st);
		r = 0;
		if (st->as_released == released &&
		    !vibefs_alloc_extend_next(m->mnt_alloc, &r))
			break;
	}
	if (error == 0 && tries == 4)
		error = EIO;	/* the last sync did not end it */
	if (error == 0) {
		/*
		 * Blocks the allocator could not free, or a region it
		 * left half changed: the disk is not what a clean file
		 * system must be, so the labels stay dirty.
		 */
		vibefs_alloc_get_stats(m->mnt_alloc, st);
		if (st->as_pending != 0 || st->as_lost != 0 ||
		    st->as_damaged != 0) {
			vibefs_os_log(VIBEFS_LOG_ERR, "%s: %llu freed blocks "
			    "not freed, %llu leaked, %u regions damaged",
			    what, (unsigned long long)st->as_pending,
			    (unsigned long long)st->as_lost, st->as_damaged);
			error = EIO;
		}
	}
	return error;
}

int
vibefs_unmount(struct vibefs_mount *m)
{
	struct vibefs_alloc_stats st;
	int error = 0;

	/* A removal is cancelled. */
	vibefs_mount_remove_stop(m);
	/* A grow in progress finishes first; a freeze ends. */
	(void)vibefs_mount_ext_thaw(m);
	vibefs_mutex_lock(&m->mnt_grow_lock);
	xf_reap(m);
	vibefs_mutex_unlock(&m->mnt_grow_lock);

	if (!m->mnt_rdonly) {
		/* The heartbeat goes on until the labels say clean. */
		vibefs_cache_stop(m->mnt_cache);
		error = mount_flush_all(m, "unmount", &st);
		if (error == 0) {
			vibefs_mutex_lock(&m->mnt_label_lock);
			vibefs_le64_set(&m->mnt_fs->fs_sb.sb_inode_gen,
			    st.as_gen_next);
			error = labels_write(m, VIBEFS_SB_CLEAN, 0);
			vibefs_mutex_unlock(&m->mnt_label_lock);
		}
		hb_stop(m);
		if (error != 0)
			vibefs_os_log(VIBEFS_LOG_ERR, "unmount failed (errno "
			    "%d); the file system stays dirty", error);
	}
	mount_free(m);
	return error;
}

/*
 * Remount.
 */

/*
 * Are the labels on the disks what this mount read (the one in use of each
 * disk: generation, state, mount count, freeze mark, file system)? A
 * read-only mount does not write, so a difference means someone else did.
 */
static int
mount_labels_unchanged(struct vibefs_mount *m, char *msg, size_t msglen)
{
	struct vibefs_fs *fs = m->mnt_fs;
	struct vibefs_fs_disk *fd;
	struct vibefs_sb *s;
	uint32_t d, n;
	int error = 0, chk;

	s = vibefs_os_alloc(sizeof(*s));
	if (s == NULL) {
		snprintf(msg, msglen, "out of memory");
		return ENOMEM;
	}
	for (d = 0; d < fs->fs_ndisks && error == 0; d++) {
		fd = &fs->fs_disks[d];
		if (fd->fd_dev == NULL)
			continue;
		error = vibefs_label_read(fd->fd_dev, fd->fd_part_off,
		    fd->fd_label == 0 ? VIBEFS_LABEL_PRIMARY :
		    vibefs_label_backup_pos(fd->fd_part_blocks), s, NULL, &n,
		    &chk);
		if (error != 0) {
			snprintf(msg, msglen, "%s: label cannot be read "
			    "(errno %d)", fd->fd_dev->dv_name, error);
			break;
		}
		if (chk != VIBEFS_CHK_OK ||
		    vibefs_le64_get(&s->sb_hdr.h_version) !=
		    vibefs_le64_get(&fd->fd_sb.sb_hdr.h_version) ||
		    vibefs_le32_get(&s->sb_state) !=
		    vibefs_le32_get(&fd->fd_sb.sb_state) ||
		    vibefs_le32_get(&s->sb_mount_count) !=
		    vibefs_le32_get(&fd->fd_sb.sb_mount_count) ||
		    vibefs_le64_get(&s->sb_freeze_id) !=
		    vibefs_le64_get(&fd->fd_sb.sb_freeze_id) ||
		    memcmp(&s->sb_fs_uuid, &fd->fd_sb.sb_fs_uuid,
		    sizeof(s->sb_fs_uuid)) != 0) {
			error = EBUSY;
			snprintf(msg, msglen, "%s: the label is not what the "
			    "mount read: the disk was changed under it; "
			    "unmount and mount again", fd->fd_dev->dv_name);
		}
	}
	vibefs_os_free(s, sizeof(*s));
	return error;
}

/*
 * To read-only. The writer stops, everything goes to the disks as in an
 * unmount, the cache refuses writes, the labels say clean (with the
 * generation the allocator will use next), and only then the heartbeat
 * stops and the allocator goes. If anything fails before the labels are
 * clean, the mount goes back to what it was: writes allowed, writer
 * running. If the labels cannot say clean, they are written dirty again
 * (they may be half clean), and the inode generation the superblock keeps
 * is the old ceiling, which the allocator still counts under.
 */
static int
mount_to_rdonly(struct vibefs_mount *m)
{
	struct vibefs_alloc_stats st;
	struct vibefs_alloc *a;
	uint64_t old_gen;
	int error, e;

	vibefs_cache_stop(m->mnt_cache);
	error = mount_flush_all(m, "remount", &st);
	old_gen = vibefs_le64_get(&m->mnt_fs->fs_sb.sb_inode_gen);
	if (error == 0)
		error = vibefs_cache_set_rdonly(m->mnt_cache, 1);
	if (error == 0) {
		vibefs_mutex_lock(&m->mnt_label_lock);
		vibefs_le64_set(&m->mnt_fs->fs_sb.sb_inode_gen, st.as_gen_next);
		error = labels_write(m, VIBEFS_SB_CLEAN, 0);
		if (error != 0) {
			vibefs_le64_set(&m->mnt_fs->fs_sb.sb_inode_gen,
			    old_gen);
			e = labels_write(m, VIBEFS_SB_DIRTY, 0);
			if (e != 0) {
				vibefs_os_log(VIBEFS_LOG_ERR, "remount: the "
				    "labels cannot be written dirty again "
				    "(errno %d): the file system is failed",
				    e);
				vibefs_mount_set_failed(m, e);
			}
		}
		vibefs_mutex_unlock(&m->mnt_label_lock);
		if (error != 0)
			(void)vibefs_cache_set_rdonly(m->mnt_cache, 0);
	}
	if (error != 0) {
		e = vibefs_cache_start(m->mnt_cache);
		if (e != 0) {
			vibefs_os_log(VIBEFS_LOG_ERR, "remount: the writer "
			    "cannot start again (errno %d): the file system "
			    "is failed", e);
			vibefs_mount_set_failed(m, e);
		}
		return error;
	}
	hb_stop(m);
	mount_rdonly_set(m, 1);
	vibefs_ictx_set_alloc(m->mnt_ictx, NULL);
	/* The gate looks at it. */
	vibefs_mutex_lock(&m->mnt_txn_lock);
	a = m->mnt_alloc;
	m->mnt_alloc = NULL;
	vibefs_mutex_unlock(&m->mnt_txn_lock);
	vibefs_alloc_destroy(a);
	return 0;
}

/*
 * To read-write: the checks and the steps of a read-write mount that
 * follow the opening of the file system. On an error the mount is read-only
 * as it was and the labels say what they said.
 */
static int
mount_to_rdwr(struct vibefs_mount *m, int flags, char *msg, size_t msglen)
{
	struct vibefs_alloc_params ap;
	struct vibefs_alloc *a;
	const struct vibefs_sb *sb = &m->mnt_fs->fs_sb;
	unsigned nreaped;
	uint64_t bits;
	int error, e, labeled, unclean = 0, ictx_set = 0;

	if (m->mnt_degraded || m->mnt_fs->fs_missing != 0) {
		snprintf(msg, msglen, "mounted with missing disks: unmount "
		    "and mount it again with all of them");
		return EROFS;
	}
	e = vibefs_mount_failed(m);
	if (e != 0) {
		snprintf(msg, msglen, "the file system failed (errno %d): "
		    "unmount, run vibefsdebug check and mount it again", e);
		return EROFS;
	}
	bits = vibefs_le64_get(&sb->sb_ro_compat) & ~VIBEFS_RO_COMPAT_SUPPORTED;
	if (bits != 0) {
		snprintf(msg, msglen, "ro_compat features %#llx: read-only "
		    "mount only", (unsigned long long)bits);
		return EROFS;
	}
	if (m->mnt_journal == NULL) {
		snprintf(msg, msglen, "the journal is damaged: unmount and "
		    "run fsck_vibefs");
		return EROFS;
	}
	error = marks_check(m->mnt_fs, 0, 0, msg, msglen);
	if (error != 0)
		return error;
	error = mount_labels_unchanged(m, msg, msglen);
	if (error != 0)
		return error;
	error = mount_rw_enter(m, flags, &unclean, &labeled, msg, msglen);
	if (error != 0)
		goto fail;
	(void)vibefs_cache_set_rdonly(m->mnt_cache, 0);
	vibefs_region_moves_finish(m->mnt_fs);
	memset(&ap, 0, sizeof(ap));
	ap.ap_gen_batch = m->mnt_gen_batch;
	ap.ap_recount = unclean || (flags & VIBEFS_MNT_RECOUNT);
	ap.ap_reserve = !m->mnt_no_reserve;
	ap.ap_save_gen = save_gen;
	ap.ap_arg = m;
	error = vibefs_alloc_create(m->mnt_fs, m->mnt_cache, &ap, &a);
	if (error != 0) {
		snprintf(msg, msglen, "allocator cannot start (errno %d)",
		    error);
		goto fail;
	}
	m->mnt_alloc = a;
	vibefs_alloc_set_discard(a, m->mnt_discard);
	vibefs_ictx_set_alloc(m->mnt_ictx, a);
	ictx_set = 1;
	error = vibefs_cache_start(m->mnt_cache);
	if (error != 0) {
		snprintf(msg, msglen, "cache cannot start (errno %d)", error);
		goto fail;
	}
	mount_rdonly_set(m, 0);
	/* As the mount does: not fatal, the records stay for the next. */
	error = vibefs_orphans_reap(m->mnt_ictx, &nreaped);
	if (error != 0)
		vibefs_os_log(VIBEFS_LOG_WARN, "remount: orphan list: %u "
		    "done, then errno %d", nreaped, error);
	return 0;
fail:
	if (ictx_set) {
		vibefs_ictx_set_alloc(m->mnt_ictx, NULL);
		vibefs_mutex_lock(&m->mnt_txn_lock);
		a = m->mnt_alloc;
		m->mnt_alloc = NULL;
		vibefs_mutex_unlock(&m->mnt_txn_lock);
		vibefs_alloc_destroy(a);
	}
	/*
	 * What the allocator made dirty is a hint (the labels are dirty or
	 * were not clean): written, then writes refused again; if that fails
	 * the cache stays open, which only matters to whoever writes, and
	 * nothing does while the mount is read-only.
	 */
	if (labeled) {
		(void)vibefs_cache_sync(m->mnt_cache);
		if (vibefs_cache_set_rdonly(m->mnt_cache, 1) != 0)
			vibefs_os_log(VIBEFS_LOG_WARN, "remount: blocks are "
			    "still dirty after a refused remount");
		vibefs_mutex_lock(&m->mnt_label_lock);
		e = labels_write(m, unclean ? VIBEFS_SB_DIRTY :
		    VIBEFS_SB_CLEAN, 0);
		vibefs_mutex_unlock(&m->mnt_label_lock);
		if (e != 0) {
			/* What the labels say is no longer known: mount again. */
			vibefs_os_log(VIBEFS_LOG_ERR, "remount: the labels "
			    "cannot be put back (errno %d): the file system "
			    "is failed", e);
			vibefs_mount_set_failed(m, e);
		}
	}
	hb_stop(m);
	return error;
}

int
vibefs_mount_remount(struct vibefs_mount *m, int rdonly, int flags, char *msg,
    size_t msglen)
{
	int error;

	msg[0] = '\0';
	vibefs_mutex_lock(&m->mnt_grow_lock);
	if ((rdonly != 0) == (vibefs_mount_rdonly(m) != 0))
		error = 0;
	else if (vibefs_mount_frozen(m))
		error = EBUSY;
	else if (vibefs_mount_removing(m)) {
		snprintf(msg, msglen, "a disk is being removed");
		error = EBUSY;
	} else if (rdonly) {
		/* It takes the allocator away: not from under a TRIM. */
		vibefs_mutex_lock(&m->mnt_trim_lock);
		error = mount_to_rdonly(m);
		vibefs_mutex_unlock(&m->mnt_trim_lock);
	} else
		error = mount_to_rdwr(m, flags, msg, msglen);
	vibefs_mutex_unlock(&m->mnt_grow_lock);
	if (error != 0 && msg[0] == '\0')
		snprintf(msg, msglen, "remount failed (errno %d)", error);
	return error;
}

void
vibefs_mount_drop(struct vibefs_mount *m)
{
	vibefs_mount_remove_stop(m);
	if (m->mnt_cache != NULL)
		vibefs_cache_stop(m->mnt_cache);
	hb_stop(m);
	mount_free(m);
}
