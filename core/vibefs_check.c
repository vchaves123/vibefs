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
 * The check runs in passes:
 *
 *  1. disks: GPT, both labels, superblock, member list;
 *  2. regions: region map entries, headers and bitmaps;
 *  3. inode groups of every region: which inodes are in use;
 *  4. system files from the superblock roots;
 *  5. subvolume table and orphan list;
 *  6. the second copy of the critical metadata of region 0 (R31): where
 *     it is, and each critical block in both copies;
 *  7. directories, from the root of each subvolume, and the files in
 *     them;
 *  8. totals: link counts, unreferenced inodes, and the bitmap of every
 *     region against the blocks the structures above use.
 *
 * Addresses in messages are region:block; inode numbers are
 * region:block.slot.
 */

#include <stdarg.h>

#include "vibefs_btree.h"
#include "vibefs_check.h"
#include "vibefs_imap.h"
#include "vibefs_crc.h"
#include "vibefs_crit.h"
#include "vibefs_dmap.h"
#include "vibefs_gpt.h"
#include "vibefs_journal.h"
#include "vibefs_label.h"
#include "vibefs_meta.h"
#include "vibefs_region.h"
#include "vibefs_siphash.h"
#include "vibefs_uuid.h"

#define BA_FMT		"%u:%u"
#define BA(a)		vibefs_baddr_region(a), vibefs_baddr_block(a)
#define INO_FMT		"%llu"
#define INO(i)		((unsigned long long)(i))

/* An inode found in use in an inode group. */
struct used {
	vibefs_ino_t	u_ino;
	uint16_t	u_mode;
	uint32_t	u_nlink;
	uint32_t	u_subvol;
	uint32_t	u_refs;		/* directory entries naming it */
	uint32_t	u_orphan_op;	/* operation of its orphan record */
	unsigned	u_flags;
};

#define U_SYSTEM	0x1	/* a superblock root */
#define U_SVROOT	0x2	/* root directory of a subvolume */
#define U_ORPHAN	0x4	/* in the orphan list */
#define U_VISITED	0x8	/* directory already walked */

/* A directory waiting to be walked. */
struct dirwork {
	vibefs_ino_t	w_ino;
	vibefs_ino_t	w_parent;
	uint32_t	w_subvol;
};

struct ck {
	struct vibefs_fs *fs;
	vibefs_check_report_t report;
	void		*arg;
	unsigned	n;			/* problems */
	int		error;			/* fatal: ENOMEM */
	uint32_t	nreg;
	uint8_t		**claimed;		/* per region, 1 bit per block */
	uint8_t		*rok;			/* region header and bitmap ok */
	uint32_t	*hfree, *hinodes, *hlargest;
	uint32_t	*rinodes;		/* free inodes the groups have */
	struct vibefs_check_opts *opts;
	unsigned	nfixable;		/* problems a repair covers */
	struct used	*used;
	size_t		nused, capused;
	struct dirwork	*work;
	size_t		nwork, capwork;
	uint8_t		*blk;			/* 4 KiB scratch */
};

static void
problem(struct ck *k, const char *fmt, ...)
{
	char buf[256];
	va_list ap;

	k->n++;
	if (k->n > VIBEFS_CHECK_REPORT_MAX)
		return;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	/* Names of the disk go to a terminal: no control characters. */
	for (char *p = buf; *p != '\0'; p++)
		if ((unsigned char)*p < 0x20 || *p == 0x7f)
			*p = '?';
	k->report(k->arg, buf);
	if (k->n == VIBEFS_CHECK_REPORT_MAX)
		k->report(k->arg, "too many problems; the rest are only "
		    "counted");
}

/* A problem that a repair covers (see vibefs_check_opts). */
static void
emit_fix(struct ck *k, int kind, vibefs_ino_t ino, uint32_t value,
    uint16_t mode, uint32_t subvol)
{
	struct vibefs_check_fix f;

	k->nfixable++;
	if (k->opts == NULL || k->opts->co_fix == NULL)
		return;
	f.cf_kind = kind;
	f.cf_ino = ino;
	f.cf_value = value;
	f.cf_mode = mode;
	f.cf_subvol = subvol;
	f.cf_parent = 0;
	k->opts->co_fix(k->opts->co_arg, &f);
}

static int
zero(const void *p, size_t n)
{
	const uint8_t *b = p;

	while (n-- > 0)
		if (*b++ != 0)
			return 0;
	return 1;
}

static int
grow(struct ck *k, void **arr, size_t *cap, size_t n, size_t elem)
{
	void *p;
	size_t ncap;

	if (n < *cap)
		return 1;
	ncap = *cap == 0 ? 64 : *cap * 2;
	p = vibefs_os_alloc(ncap * elem);
	if (p == NULL) {
		k->error = ENOMEM;
		return 0;
	}
	if (*arr != NULL) {
		memcpy(p, *arr, *cap * elem);
		vibefs_os_free(*arr, *cap * elem);
	}
	*arr = p;
	*cap = ncap;
	return 1;
}

/*
 * Blocks used by a structure. A block used twice is reported; blocks
 * outside every region too.
 */
static void
claim(struct ck *k, vibefs_baddr_t addr, uint32_t count, const char *what,
    vibefs_ino_t owner)
{
	uint32_t r = vibefs_baddr_region(addr), b = vibefs_baddr_block(addr);
	uint32_t size = vibefs_fs_region_size(k->fs, r), i, dup = 0;
	uint8_t *map;

	if (count == 0)
		return;
	if (size == 0 || b >= size || count > size - b) {
		problem(k, "%s of " INO_FMT ": %u block(s) at " BA_FMT
		    " outside the regions", what, INO(owner), count, BA(addr));
		return;
	}
	if (k->claimed[r] == NULL) {
		k->claimed[r] = vibefs_os_alloc((size + 7) / 8);
		if (k->claimed[r] == NULL) {
			k->error = ENOMEM;
			return;
		}
	}
	map = k->claimed[r];
	for (i = b; i < b + count; i++) {
		if (map[i / 8] & (1u << (i % 8)))
			dup++;
		map[i / 8] |= (uint8_t)(1u << (i % 8));
	}
	if (dup > 0)
		problem(k, "%s of " INO_FMT ": %u block(s) at " BA_FMT
		    " also used by another structure", what, INO(owner), dup,
		    BA(addr));
}

static int
used_cmp(const struct used *a, vibefs_ino_t ino)
{
	return a->u_ino < ino ? -1 : a->u_ino > ino;
}

/* After pass 3 the table is sorted. */
static struct used *
used_find(struct ck *k, vibefs_ino_t ino)
{
	size_t lo = 0, hi = k->nused, mid;
	int c;

	while (lo < hi) {
		mid = lo + (hi - lo) / 2;
		c = used_cmp(&k->used[mid], ino);
		if (c == 0)
			return &k->used[mid];
		if (c < 0)
			lo = mid + 1;
		else
			hi = mid;
	}
	return NULL;
}

static void
used_sort(struct ck *k)
{
	struct used t;
	size_t i, j;

	/* Insertion sort: groups are walked in order, so nearly sorted. */
	for (i = 1; i < k->nused; i++) {
		t = k->used[i];
		for (j = i; j > 0 && k->used[j - 1].u_ino > t.u_ino; j--)
			k->used[j] = k->used[j - 1];
		k->used[j] = t;
	}
}

static void
time_check(struct ck *k, const struct vibefs_time *t, const char *what,
    vibefs_ino_t ino)
{
	if (vibefs_le32_get(&t->t_nsec) >= 1000000000u)
		problem(k, "%s of " INO_FMT ": nanoseconds out of range", what,
		    INO(ino));
}

static int
name_ok(const uint8_t *name, size_t field)
{
	size_t i, n = 0;

	while (n < field && name[n] != 0)
		n++;
	if (n == 0 || n > VIBEFS_FS_NAME_MAX || !zero(name + n, field - n))
		return 0;
	for (i = 0; i < n; i++)
		if (!((name[i] >= 'A' && name[i] <= 'Z') ||
		    (name[i] >= 'a' && name[i] <= 'z') ||
		    (name[i] >= '0' && name[i] <= '9') ||
		    name[i] == '.' || name[i] == '_' || name[i] == '-'))
			return 0;
	return 1;
}

/*
 * Pass 1: disks.
 */

static const char *
gpt_err(int error)
{
	switch (error) {
	case ENOENT:
		return "missing";
	case EBADMSG:
		return "damaged";
	case ENXIO:
		return "has no Vibe FS partition";
	default:
		return "cannot be read";
	}
}

static void
check_gpt(struct ck *k, uint32_t d)
{
	const struct vibefs_fs_disk *fd = &k->fs->fs_disks[d];
	struct vibefs_gpt_info g[2];
	char want[sizeof(VIBEFS_GPT_NAME_PREFIX) + VIBEFS_FS_NAME_FIELD];
	int e[2], l;

	for (l = 0; l < 2; l++) {
		e[l] = vibefs_gpt_read(fd->fd_dev, fd->fd_dev->dv_sector, l,
		    &g[l]);
		if (e[l] != 0)
			problem(k, "disk %u: %s GPT %s", d,
			    l ? "backup" : "primary", gpt_err(e[l]));
	}
	snprintf(want, sizeof(want), "%s%.*s", VIBEFS_GPT_NAME_PREFIX,
	    VIBEFS_FS_NAME_MAX, (const char *)k->fs->fs_sb.sb_name);
	for (l = 0; l < 2; l++) {
		if (e[l] != 0)
			continue;
		if (!vibefs_uuid_equal(&g[l].gi_part_guid, &fd->fd_sb.sb_dev_uuid))
			problem(k, "disk %u: %s GPT: partition GUID is not the "
			    "dev_uuid", d, l ? "backup" : "primary");
		if (strcmp(g[l].gi_name, want) != 0)
			problem(k, "disk %u: %s GPT: partition name \"%s\", "
			    "expected \"%s\"", d, l ? "backup" : "primary",
			    g[l].gi_name, want);
	}
	if (e[0] == 0 && e[1] == 0 &&
	    (g[0].gi_part_first != g[1].gi_part_first ||
	    g[0].gi_part_last != g[1].gi_part_last ||
	    !vibefs_uuid_equal(&g[0].gi_disk_guid, &g[1].gi_disk_guid) ||
	    g[0].gi_alt != g[1].gi_self || g[1].gi_alt != g[0].gi_self))
		problem(k, "disk %u: primary and backup GPT differ", d);
}

static void	check_map_label(struct ck *, uint32_t,
		    const struct vibefs_sb *);

static void
check_labels(struct ck *k, uint32_t d, struct vibefs_sb *sb,
    struct vibefs_member *mem)
{
	struct vibefs_fs *fs = k->fs;
	const struct vibefs_fs_disk *fd = &fs->fs_disks[d];
	struct vibefs_sb *s = &sb[0];
	uint64_t pos[2];
	uint32_t nm[2];
	unsigned n0 = k->n;
	int l, chk, ok[2];

	pos[0] = VIBEFS_LABEL_PRIMARY;
	pos[1] = vibefs_label_backup_pos(fd->fd_part_blocks);
	for (l = 0; l < 2; l++) {
		ok[l] = 0;
		if (vibefs_label_read(fd->fd_dev, fd->fd_part_off, pos[l],
		    &sb[l], mem + l * VIBEFS_MEMBERS_MAX, &nm[l], &chk) != 0)
			problem(k, "disk %u: %s label cannot be read", d,
			    l ? "backup" : "primary");
		else if (chk != VIBEFS_CHK_OK)
			problem(k, "disk %u: %s label: %s", d,
			    l ? "backup" : "primary", vibefs_chk_str(chk));
		else
			ok[l] = 1;
	}
	if (ok[0] && ok[1] &&
	    (memcmp((uint8_t *)&sb[0] + 16, (uint8_t *)&sb[1] + 16,
	    sizeof(sb[0]) - 16) != 0 || nm[0] != nm[1] ||
	    memcmp(mem, mem + VIBEFS_MEMBERS_MAX,
	    nm[0] * sizeof(*mem)) != 0))
		problem(k, "disk %u: primary and backup labels differ", d);
	/* With one good label, the mount cycle of a repair rewrites both. */
	if (ok[0] || ok[1])
		k->nfixable += k->n - n0;
	if (!ok[0]) {
		if (!ok[1])
			return;
		s = &sb[1];
		mem += VIBEFS_MEMBERS_MAX;
		nm[0] = nm[1];
	}

	/* The shared part is the same on every disk. */
	if (memcmp((uint8_t *)s + 16, (uint8_t *)&fs->fs_sb + 16, 1024 - 16)
	    != 0)
		problem(k, "disk %u: superblock differs from the newest one",
		    d);
	if (nm[0] != fs->fs_ndisks ||
	    memcmp(mem, fs->fs_members, nm[0] * sizeof(*mem)) != 0)
		problem(k, "disk %u: member list differs from the newest one",
		    d);

	/* The part of this disk. */
	if (vibefs_le32_get(&s->sb_dev_sector) != fd->fd_dev->dv_sector)
		problem(k, "disk %u: label says sector %u, device has %u", d,
		    vibefs_le32_get(&s->sb_dev_sector), fd->fd_dev->dv_sector);
	if (vibefs_le64_get(&s->sb_dev_size) != fd->fd_part_blocks)
		problem(k, "disk %u: label says %llu blocks, partition has "
		    "%llu", d, (unsigned long long)vibefs_le64_get(
		    &s->sb_dev_size), (unsigned long long)fd->fd_part_blocks);
	if (vibefs_le32_get(&s->sb_region0_dev) != fs->fs_r0_dev ||
	    vibefs_le64_get(&s->sb_region0_pos) != fs->fs_r0_pos) {
		/*
		 * A removal that stopped between the region map and the
		 * labels: the open followed the map, and writing the labels
		 * repairs it.
		 */
		if (fs->fs_rmap != NULL &&
		    vibefs_le32_get(&fs->fs_rmap[0].rm_dev) == fs->fs_r0_dev &&
		    vibefs_le64_get(&fs->fs_rmap[0].rm_pos) == fs->fs_r0_pos)
			k->nfixable++;
		problem(k, "disk %u: label points to another region 0", d);
	}
	if (vibefs_le32_get(&s->sb_reserved6) != 0 ||
	    !zero(s->sb_reserved7, sizeof(s->sb_reserved7)))
		problem(k, "disk %u: superblock: reserved bytes not zero", d);
	check_map_label(k, d, s);
}

/* The part of a label that places the region map of its disk. */
static void
check_map_label(struct ck *k, uint32_t d, const struct vibefs_sb *s)
{
	struct vibefs_fs *fs = k->fs;
	uint32_t i, r, next = vibefs_le32_get(&s->sb_map_next);

	if (!vibefs_dmap_sb_ok(s, fs->fs_disks[d].fd_part_blocks)) {
		problem(k, "disk %u: the label places its region map outside "
		    "of it", d);
		return;
	}
	for (i = 0; i < VIBEFS_MAP_EXT_MAX; i++)
		if (vibefs_le32_get(&s->sb_map_ext[i].mx_reserved) != 0 ||
		    (i >= next && !zero(&s->sb_map_ext[i],
		    sizeof(s->sb_map_ext[i]))))
			problem(k, "disk %u: superblock: reserved bytes not "
			    "zero", d);
	if (vibefs_le32_get(&s->sb_reserved_map) != 0)
		problem(k, "disk %u: superblock: reserved bytes not zero", d);
	if (vibefs_le32_get(&fs->fs_members[d].m_state) != VIBEFS_DEV_ACTIVE ||
	    fs->fs_rmap == NULL)
		return;
	/* The first extent is in a region at the first region position. */
	for (r = 0; r < fs->fs_nregions; r++)
		if (fs->fs_rmap[r].rm_state != VIBEFS_REGION_RETIRED &&
		    vibefs_le32_get(&fs->fs_rmap[r].rm_dev) == d &&
		    vibefs_le64_get(&fs->fs_rmap[r].rm_pos) ==
		    vibefs_dmap_first_pos(fs->fs_dpb))
			return;
	problem(k, "disk %u: no region at the first region position", d);
}

/* Both copies of every block of the region maps. */
static void
check_maps(struct ck *k)
{
	struct vibefs_fs *fs = k->fs;
	struct vibefs_dmap_look *l;
	uint32_t d, b, nb;
	int c;

	l = vibefs_os_alloc(sizeof(*l));
	if (l == NULL) {
		k->error = ENOMEM;
		return;
	}
	for (d = 0; d < fs->fs_ndisks; d++) {
		const struct vibefs_fs_disk *fd = &fs->fs_disks[d];

		if (fd->fd_dev == NULL ||
		    !vibefs_dmap_sb_ok(&fd->fd_sb, fd->fd_part_blocks))
			continue;
		nb = vibefs_dmap_nblocks(&fd->fd_sb);
		for (b = 0; b < nb; b++) {
			if (vibefs_dmap_look(fs, d, b, l) != 0) {
				problem(k, "region map of disk %u: block %u "
				    "cannot be read", d, b);
				continue;
			}
			c = !l->dl_win;
			if (l->dl_chk[c] == VIBEFS_CHK_OK && memcmp(
			    &l->dl_sf[0], &l->dl_sf[1], VIBEFS_META_SIZE) == 0)
				continue;
			/* The mount of a repair writes the good copy back. */
			k->nfixable++;
			problem(k, "region map of disk %u: block %u: the "
			    "copies differ", d, b);
		}
	}
	vibefs_os_free(l, sizeof(*l));
}

static void
check_sb(struct ck *k)
{
	const struct vibefs_sb *sb = &k->fs->fs_sb;
	const struct vibefs_member *m = k->fs->fs_members;
	uint64_t ro = vibefs_le64_get(&sb->sb_ro_compat);
	uint64_t in = vibefs_le64_get(&sb->sb_incompat);
	uint32_t i, j, state = vibefs_le32_get(&sb->sb_state);

	if (vibefs_le32_get(&sb->sb_format) != VIBEFS_FORMAT_VERSION)
		problem(k, "superblock: format version %u",
		    vibefs_le32_get(&sb->sb_format));
	if (ro & ~VIBEFS_RO_COMPAT_KNOWN)
		problem(k, "superblock: unknown ro_compat features %#llx",
		    (unsigned long long)(ro & ~VIBEFS_RO_COMPAT_KNOWN));
	if (in & ~VIBEFS_INCOMPAT_KNOWN)
		problem(k, "superblock: unknown incompat features %#llx",
		    (unsigned long long)(in & ~VIBEFS_INCOMPAT_KNOWN));
	if ((in & VIBEFS_INCOMPAT_RECOVER) && !(in & VIBEFS_INCOMPAT_LOG))
		problem(k, "superblock: RECOVER without LOG");
	if (!(in & VIBEFS_INCOMPAT_LOG))
		problem(k, "superblock: no journal (made by an older version)");
	if (state != VIBEFS_SB_CLEAN && state != VIBEFS_SB_DIRTY)
		problem(k, "superblock: state %u", state);
	if (!name_ok(sb->sb_name, sizeof(sb->sb_name)))
		problem(k, "superblock: invalid name");
	if (vibefs_le64_get(&sb->sb_inode_gen) == 0)
		problem(k, "superblock: inode generation counter is 0");
	if (vibefs_le64_get(&sb->sb_quotas) != 0)
		problem(k, "superblock: quota root is reserved");
	if (vibefs_le32_get(&sb->sb_ctime.t_time.t_nsec) >= 1000000000u ||
	    vibefs_le32_get(&sb->sb_write_time.t_time.t_nsec) >= 1000000000u ||
	    vibefs_le32_get(&sb->sb_mount_time.t_time.t_nsec) >= 1000000000u)
		problem(k, "superblock: nanoseconds out of range");
	if (vibefs_le64_get(&sb->sb_hdr.h_owner) != 0 ||
	    vibefs_le16_get(&sb->sb_hdr.h_type) != 0 ||
	    vibefs_le16_get(&sb->sb_hdr.h_level) != 0 ||
	    !zero(sb->sb_hdr.h_specific, sizeof(sb->sb_hdr.h_specific)) ||
	    vibefs_le32_get(&sb->sb_reserved0) != 0 ||
	    vibefs_le32_get(&sb->sb_reserved1) != 0 ||
	    vibefs_le32_get(&sb->sb_reserved3) != 0 ||
	    vibefs_le32_get(&sb->sb_reserved4) != 0 ||
	    !zero(sb->sb_reserved5, sizeof(sb->sb_reserved5)) ||
	    vibefs_le32_get(&sb->sb_ctime.t_reserved) != 0 ||
	    vibefs_le32_get(&sb->sb_mount_time.t_reserved) != 0 ||
	    vibefs_le32_get(&sb->sb_write_time.t_reserved) != 0 ||
	    vibefs_le32_get(&sb->sb_freeze_time.t_reserved) != 0 ||
	    vibefs_le32_get(&sb->sb_origin_time.t_reserved) != 0)
		problem(k, "superblock: reserved bytes not zero");

	for (i = 0; i < k->fs->fs_ndisks; i++) {
		uint32_t st = vibefs_le32_get(&m[i].m_state);

		if (vibefs_le32_get(&m[i].m_index) != i)
			problem(k, "member %u: index %u", i,
			    vibefs_le32_get(&m[i].m_index));
		if (st == VIBEFS_DEV_REMOVED)
			continue;
		if (st != VIBEFS_DEV_ACTIVE && st != VIBEFS_DEV_LEAVING)
			problem(k, "member %u: state %u", i, st);
		if (vibefs_le64_get(&m[i].m_size) !=
		    k->fs->fs_disks[i].fd_part_blocks)
			problem(k, "member %u: size differs from the partition",
			    i);
		for (j = 0; j < i; j++)
			if (vibefs_uuid_equal(&m[i].m_dev_uuid,
			    &m[j].m_dev_uuid))
				problem(k, "members %u and %u: same dev_uuid",
				    j, i);
	}
}

static void
pass_disks(struct ck *k)
{
	struct vibefs_sb *sb;
	struct vibefs_member *mem;
	uint32_t d;

	sb = vibefs_os_alloc(2 * sizeof(*sb));
	mem = vibefs_os_alloc(2 * VIBEFS_MEMBERS_MAX * sizeof(*mem));
	if (sb == NULL || mem == NULL) {
		k->error = ENOMEM;
		goto out;
	}
	check_sb(k);
	for (d = 0; d < k->fs->fs_ndisks; d++) {
		if (k->fs->fs_disks[d].fd_dev == NULL)
			continue;
		if (k->fs->fs_disks[d].fd_gpt)
			check_gpt(k, d);
		check_labels(k, d, sb, mem);
	}
out:
	if (mem != NULL)
		vibefs_os_free(mem, 2 * VIBEFS_MEMBERS_MAX * sizeof(*mem));
	if (sb != NULL)
		vibefs_os_free(sb, 2 * sizeof(*sb));
}

/*
 * Pass 2: regions.
 */

struct span {
	uint32_t	s_dev;
	uint32_t	s_region;
	uint64_t	s_pos;
	uint64_t	s_end;
};

static void
check_region(struct ck *k, uint32_t r, struct span *sp, size_t *nsp)
{
	struct vibefs_fs *fs = k->fs;
	const struct vibefs_rmap_entry *e = &fs->fs_rmap[r];
	const struct vibefs_fs_disk *fd;
	const struct vibefs_region_hdr *rh;
	struct vibefs_region_img ri;
	uint32_t dev = vibefs_le32_get(&e->rm_dev);
	uint32_t size = vibefs_le32_get(&e->rm_size), i;
	uint64_t pos = vibefs_le64_get(&e->rm_pos);
	uint32_t align = fs->fs_dpb > 256 ? fs->fs_dpb : 256;
	uint32_t nbm = vibefs_bitmap_blocks(fs->fs_full);
	int error, chk;

	if (e->rm_state == VIBEFS_REGION_UNUSED) {
		if (!zero(e, sizeof(*e)))
			problem(k, "region %u: unused, but its entry is not "
			    "zero", r);
		return;
	}
	if (e->rm_state > VIBEFS_REGION_MOVING) {
		problem(k, "region %u: state %u", r, e->rm_state);
		return;
	}
	/* A number that is gone: no map has it. */
	if (e->rm_state == VIBEFS_REGION_RETIRED)
		return;
	if (e->rm_type != VIBEFS_RTYPE_MIXED ||
	    (e->rm_state != VIBEFS_REGION_MOVING &&
	    (!zero(e->rm_reserved, sizeof(e->rm_reserved)) ||
	    (e->rm_state != VIBEFS_REGION_DRAINING &&
	    !(e->rm_state == VIBEFS_REGION_ACTIVE &&
	    vibefs_is_dead_map(vibefs_le64_get(&e->rm_progress))) &&
	    vibefs_le64_get(&e->rm_progress) != 0))))
		problem(k, "region %u: reserved fields of the region map "
		    "entry not zero", r);
	if (dev >= fs->fs_ndisks) {
		problem(k, "region %u: disk %u does not exist", r, dev);
		return;
	}
	/*
	 * A region that another is moving into holds nothing; the next
	 * mount makes it an empty region again.
	 */
	if (e->rm_state == VIBEFS_REGION_MOVING)
		return;
	fd = &fs->fs_disks[dev];
	if (fd->fd_dev == NULL) {
		problem(k, "region %u: disk %u is not there", r, dev);
		return;
	}
	if (pos % align != 0 || pos < VIBEFS_REGIONS_START)
		problem(k, "region %u: position %llu not aligned to %u "
		    "blocks", r, (unsigned long long)pos, align);
	if (size == 0 || size > fs->fs_full || size % fs->fs_dpb != 0 ||
	    size < 1 + nbm) {
		problem(k, "region %u: bad size %u", r, size);
		return;
	}
	if (pos + size > vibefs_label_backup_pos(fd->fd_part_blocks)) {
		problem(k, "region %u: runs into the backup label of disk %u",
		    r, dev);
		return;
	}
	sp[*nsp].s_dev = dev;
	sp[*nsp].s_region = r;
	sp[*nsp].s_pos = pos;
	sp[*nsp].s_end = pos + size;
	(*nsp)++;

	error = vibefs_region_img_read(&ri, fd->fd_dev, fd->fd_part_off +
	    pos * VIBEFS_META_SIZE, r, fs->fs_full, &fs->fs_meta, &chk);
	if (error == ENOMEM) {
		k->error = error;
		return;
	}
	if (error != 0) {
		problem(k, "region %u: header cannot be read", r);
		return;
	}
	if (chk != VIBEFS_CHK_OK) {
		problem(k, "region %u: header or bitmap: %s", r,
		    vibefs_chk_str(chk));
		return;
	}
	rh = ri.ri_hdr;
	if (ri.ri_size != size)
		problem(k, "region %u: header says %u blocks, region map %u",
		    r, ri.ri_size, size);
	if (rh->rh_state != e->rm_state)
		problem(k, "region %u: state differs from the region map", r);
	if (rh->rh_type != 0 || vibefs_le16_get(&rh->rh_owner) != 0 ||
	    vibefs_le32_get(&rh->rh_reserved0) != 0 ||
	    !zero(rh->rh_reserved1, sizeof(rh->rh_reserved1)) ||
	    vibefs_le64_get(&rh->rh_hdr.h_owner) != 0 ||
	    vibefs_le16_get(&rh->rh_hdr.h_type) != 0 ||
	    vibefs_le16_get(&rh->rh_hdr.h_level) != 0 ||
	    !zero(rh->rh_hdr.h_specific, sizeof(rh->rh_hdr.h_specific)))
		problem(k, "region %u: header: reserved fields not zero", r);
	for (i = 0; i < ri.ri_nbm; i++) {
		const struct vibefs_hdr *h = &ri.ri_bm[i].bm_hdr;

		if (vibefs_le16_get(&h->h_type) != 0 ||
		    vibefs_le16_get(&h->h_level) != 0 ||
		    !zero(((const struct vibefs_hdr_bitmap *)h->h_specific)->
		    hb_reserved, 8))
			problem(k, "region %u: bitmap block %u: reserved "
			    "fields not zero", r, i);
	}
	/*
	 * The bitmap is walked as far as the header says; what the blocks
	 * in use were counted in only goes as far as the region.
	 */
	if (ri.ri_size > vibefs_fs_region_size(fs, r))
		problem(k, "region %u: header says %u blocks, the region has "
		    "%u", r, ri.ri_size, vibefs_fs_region_size(fs, r));
	else
		k->rok[r] = 1;
	k->hfree[r] = vibefs_le32_get(&rh->rh_free_blocks);
	k->hinodes[r] = vibefs_le32_get(&rh->rh_free_inodes);
	k->hlargest[r] = vibefs_le32_get(&rh->rh_largest_free);
	if (vibefs_le64_get(&rh->rh_igroup_root) != 0)
		problem(k, "region %u: header: reserved fields not zero", r);
	vibefs_region_img_free(&ri);
	claim(k, vibefs_baddr(r, 0), 1 + nbm, "region header and bitmap", 0);
}

static void	claim_maps(struct ck *, const struct span *, size_t);

static void
pass_regions(struct ck *k)
{
	struct vibefs_fs *fs = k->fs;
	struct span *sp, t;
	size_t nsp = 0, i, j;
	uint32_t r;

	sp = vibefs_os_alloc(k->nreg * sizeof(*sp));
	if (sp == NULL) {
		k->error = ENOMEM;
		return;
	}
	for (r = 0; r < k->nreg && k->error == 0; r++)
		check_region(k, r, sp, &nsp);
	if (vibefs_le32_get(&fs->fs_rmap[0].rm_dev) != fs->fs_r0_dev ||
	    vibefs_le64_get(&fs->fs_rmap[0].rm_pos) != fs->fs_r0_pos)
		problem(k, "region 0: region map and superblock disagree on "
		    "where it is");

	/* Regions of a disk must not overlap: sort by disk and position. */
	for (i = 1; i < nsp; i++) {
		t = sp[i];
		for (j = i; j > 0 && (sp[j - 1].s_dev > t.s_dev ||
		    (sp[j - 1].s_dev == t.s_dev && sp[j - 1].s_pos > t.s_pos));
		    j--)
			sp[j] = sp[j - 1];
		sp[j] = t;
	}
	for (i = 1; i < nsp; i++)
		if (sp[i].s_dev == sp[i - 1].s_dev &&
		    sp[i].s_pos < sp[i - 1].s_end)
			problem(k, "regions %u and %u overlap on disk %u",
			    sp[i - 1].s_region, sp[i].s_region, sp[i].s_dev);
	claim_maps(k, sp, nsp);
	vibefs_os_free(sp, k->nreg * sizeof(*sp));
}

/*
 * The blocks of the region maps: inside a region they are blocks that the
 * region has in use, outside of all of them they touch none.
 */
static void
claim_maps(struct ck *k, const struct span *sp, size_t nsp)
{
	struct vibefs_fs *fs = k->fs;
	uint32_t d, i, c, n;
	uint64_t pos;
	size_t j;

	for (d = 0; d < fs->fs_ndisks; d++) {
		const struct vibefs_fs_disk *fd = &fs->fs_disks[d];
		const struct vibefs_sb *s = &fd->fd_sb;

		if (fd->fd_dev == NULL ||
		    !vibefs_dmap_sb_ok(s, fd->fd_part_blocks))
			continue;
		for (i = 0; i < vibefs_le32_get(&s->sb_map_next); i++) {
			n = vibefs_le32_get(&s->sb_map_ext[i].mx_blocks);
			for (c = 0; c < 2; c++) {
				pos = vibefs_le64_get(c == 0 ?
				    &s->sb_map_ext[i].mx_pos :
				    &s->sb_map_ext[i].mx_copy);
				for (j = 0; j < nsp; j++)
					if (sp[j].s_dev == d &&
					    pos < sp[j].s_end &&
					    pos + n > sp[j].s_pos)
						break;
				if (j == nsp)
					continue;
				if (pos < sp[j].s_pos || pos + n > sp[j].s_end)
					problem(k, "region map of disk %u: "
					    "blocks across the edge of region "
					    "%u", d, sp[j].s_region);
				else
					claim(k, vibefs_baddr(sp[j].s_region,
					    (uint32_t)(pos - sp[j].s_pos)), n,
					    "region map", 0);
			}
		}
	}
}

/*
 * Pass 3: the inode map and the inodes of its chunks.
 */

/*
 * A repair writes the good copy of a map block or index node over the
 * other one, at its address.
 */
static void
copy_fix(struct ck *k, const void *good, vibefs_baddr_t to)
{
	uint8_t *blk;

	if (k->opts == NULL || !k->opts->co_fixspace)
		return;
	blk = vibefs_os_alloc(VIBEFS_META_SIZE);
	if (blk == NULL) {
		k->error = ENOMEM;
		return;
	}
	memcpy(blk, good, VIBEFS_META_SIZE);
	vibefs_le64_set(&((struct vibefs_hdr *)(void *)blk)->h_self, to);
	vibefs_hdr_seal(blk, k->fs->fs_seed);
	if (vibefs_fs_write(k->fs, to, blk) != 0 ||
	    vibefs_fs_flush(k->fs) != 0)
		k->error = EIO;
	vibefs_os_free(blk, VIBEFS_META_SIZE);
}

/*
 * The nodes of the index that map block m is the first to use: both
 * copies of each.
 */
static void
check_index_nodes(struct ck *k, uint32_t m, struct vibefs_sysfile_block *sf)
{
	struct vibefs_fs *fs = k->fs;
	struct vibefs_imap_path p;
	struct vibefs_inode ino;
	struct vibefs_sysfile_block *node;
	const struct vibefs_imap_idx *ix;
	vibefs_baddr_t at[2], addr;
	unsigned d, c;
	int chk;

	vibefs_imap_path(fs->fs_imap_nroot, m, &p);
	if (p.level == 0)
		return;
	if (vibefs_fs_read_inode(fs, VIBEFS_SINO_IMAP, &ino, &chk) != 0 ||
	    chk != VIBEFS_CHK_OK ||
	    vibefs_fs_bmap(fs, &ino, p.root / VIBEFS_IMAP_IDX_PER_BLOCK,
	    &addr, NULL) != 0 || vibefs_fs_read(fs, addr, &sf[0]) != 0)
		return;		/* said when the index file was checked */
	ix = &sf[0].sf_u.imap[p.root % VIBEFS_IMAP_IDX_PER_BLOCK];
	for (d = 0; d < p.level; d++) {
		int good[2] = { 0, 0 };

		at[0] = vibefs_le64_get(&ix->ix_a);
		at[1] = vibefs_le64_get(&ix->ix_b);
		/* First use: all the slots from here down are 0. */
		for (c = d; c < p.level && p.slot[c] == 0; c++)
			;
		for (chk = 0; c == p.level && chk < 2; chk++) {
			int r;

			claim(k, at[chk], 1, "inode map index node", 0);
			r = vibefs_fs_read(fs, at[chk], &sf[0]) == 0 ?
			    vibefs_fs_imap_node_check(fs, &sf[0], at[chk],
			    p.level - d) : -1;
			good[chk] = r == VIBEFS_CHK_OK;
			if (good[chk])
				memcpy(&sf[1 + chk], &sf[0], sizeof(sf[0]));
			if (r != VIBEFS_CHK_OK)
				problem(k, "inode map index node, copy %d at "
				    BA_FMT ": %s", chk, BA(at[chk]), r < 0 ?
				    "cannot be read" : vibefs_chk_str(r));
		}
		if (good[0] && good[1] && memcmp(sf[1].sf_u.imap,
		    sf[2].sf_u.imap, sizeof(sf[1].sf_u.imap)) != 0)
			problem(k, "inode map index node at " BA_FMT ": the "
			    "two copies differ", BA(at[0]));
		else if (good[0] == good[1])
			good[0] = good[1] = 0;	/* nothing to rewrite */
		if (vibefs_fs_imap_node(fs, at, p.level - d, &sf[0],
		    &node) != 0)
			return;
		if (good[0] || good[1]) {
			k->nfixable++;
			copy_fix(k, node, at[node == &sf[0] ? 1 : 0]);
		}
		memcpy(&sf[2], node, sizeof(sf[2]));
		ix = &sf[2].sf_u.imap[p.slot[d]];
	}
}

/* The two copies of every block of the map, and their blocks. */
static void
check_map_blocks(struct ck *k)
{
	struct vibefs_fs *fs = k->fs;
	struct vibefs_imap_block *b;
	struct vibefs_sysfile_block *sf;
	const struct vibefs_imap_loc *il;
	vibefs_baddr_t at[2];
	uint32_t i;
	int c, chk[2];

	b = vibefs_os_alloc(2 * sizeof(*b));
	sf = vibefs_os_alloc(3 * sizeof(*sf));
	if (b == NULL || sf == NULL) {
		k->error = ENOMEM;
		goto out;
	}
	for (i = 0; i < fs->fs_imap.im_nblocks && k->error == 0; i++) {
		check_index_nodes(k, i, sf);
		il = &fs->fs_imap_loc[i];
		at[0] = il->il_a;
		at[1] = il->il_b;
		for (c = 0; c < 2; c++) {
			claim(k, at[c], 1, "inode map", 0);
			chk[c] = vibefs_fs_read(fs, at[c], &b[c]) == 0 ?
			    vibefs_imap_check(&b[c], i, at[c], fs->fs_seed,
			    &fs->fs_meta) : -1;
			if (chk[c] != VIBEFS_CHK_OK)
				problem(k, "inode map block %u, copy %u at "
				    BA_FMT ": %s", i, c, BA(at[c]),
				    chk[c] < 0 ? "cannot be read" :
				    vibefs_chk_str(chk[c]));
		}
		if (chk[0] == VIBEFS_CHK_OK && chk[1] == VIBEFS_CHK_OK &&
		    memcmp(b[0].ib_ent, b[1].ib_ent, sizeof(b[0].ib_ent)) != 0)
			problem(k, "inode map block %u: the two copies differ",
			    i);
		else if (chk[0] == VIBEFS_CHK_OK && chk[1] == VIBEFS_CHK_OK)
			continue;
		c = vibefs_imap_pick(&b[0], chk[0], &b[1], chk[1]);
		if (c < 0)
			continue;
		k->nfixable++;
		copy_fix(k, &b[c], at[1 - c]);
	}
out:
	if (b != NULL)
		vibefs_os_free(b, 2 * sizeof(*b));
	if (sf != NULL)
		vibefs_os_free(sf, 3 * sizeof(*sf));
}

/* The 64 inodes of chunk c, at addr, with the free mask of the map. */
static void
check_chunk(struct ck *k, uint64_t c, const struct vibefs_ichunk *ch)
{
	const struct vibefs_inode *ino;
	uint32_t r = vibefs_baddr_region(ch->ic_addr);
	uint32_t first = vibefs_baddr_block(ch->ic_addr), b, s;
	uint32_t rsize = vibefs_fs_region_size(k->fs, r);
	uint32_t nbm = vibefs_bitmap_blocks(k->fs->fs_full);
	vibefs_ino_t num;
	unsigned slot;
	int chk, isfree, reserved;

	if (first < 1 + nbm || rsize < VIBEFS_INODE_GROUP_BLOCKS ||
	    first > rsize - VIBEFS_INODE_GROUP_BLOCKS) {
		problem(k, "inode chunk %llu at " BA_FMT " is outside the "
		    "region", (unsigned long long)c, BA(ch->ic_addr));
		return;
	}
	claim(k, ch->ic_addr, VIBEFS_INODE_GROUP_BLOCKS, "inode chunk", 0);
	for (b = 0; b < VIBEFS_INODE_GROUP_BLOCKS; b++) {
		if (vibefs_fs_read(k->fs, ch->ic_addr + b, k->blk) != 0) {
			problem(k, "inode block " BA_FMT " cannot be read",
			    BA(ch->ic_addr + b));
			continue;
		}
		for (slot = 0; slot < VIBEFS_INODES_PER_BLOCK; slot++) {
			s = b * VIBEFS_INODES_PER_BLOCK + slot;
			num = c * VIBEFS_ICHUNK_INODES + s;
			ino = (const struct vibefs_inode *)(k->blk +
			    slot * VIBEFS_INODE_SIZE);
			reserved = num < VIBEFS_INO_RESERVED;
			isfree = (int)((ch->ic_free >> s) & 1);
			if (isfree && !reserved && r < k->nreg)
				k->rinodes[r]++;
			chk = vibefs_inode_check(ino, k->fs->fs_seed, num);
			if (chk != VIBEFS_CHK_OK) {
				problem(k, "inode " INO_FMT ": %s", INO(num),
				    vibefs_chk_str(chk));
				continue;
			}
			if (vibefs_le64_get(&ino->i_gen) >=
			    vibefs_le64_get(&k->fs->fs_sb.sb_inode_gen))
				problem(k, "inode " INO_FMT ": generation not "
				    "below the superblock counter", INO(num));
			if (reserved) {
				if (isfree ||
				    vibefs_le16_get(&ino->i_mode) != 0)
					problem(k, "inode " INO_FMT ": "
					    "reserved number in use or marked "
					    "free", INO(num));
				continue;
			}
			if (isfree != (vibefs_le16_get(&ino->i_mode) == 0))
				problem(k, "inode " INO_FMT ": %s, but the "
				    "inode map says %s", INO(num), isfree ?
				    "in use" : "free", isfree ? "free" :
				    "in use");
			if (vibefs_le16_get(&ino->i_mode) == 0)
				continue;
			if (!grow(k, (void **)&k->used, &k->capused, k->nused,
			    sizeof(*k->used)))
				return;
			memset(&k->used[k->nused], 0, sizeof(*k->used));
			k->used[k->nused].u_ino = num;
			k->used[k->nused].u_mode = vibefs_le16_get(&ino->i_mode);
			k->used[k->nused].u_nlink = vibefs_le32_get(&ino->i_nlink);
			k->used[k->nused].u_subvol =
			    vibefs_le32_get(&ino->i_subvol);
			k->nused++;
		}
	}
}

static void
pass_inodes(struct ck *k)
{
	struct vibefs_fs *fs = k->fs;
	const struct vibefs_ichunk *ch;
	uint64_t c, n = vibefs_imap_nchunks(&fs->fs_imap);
	uint32_t r;

	if (fs->fs_imap_trunc)
		problem(k, "inode map index: cannot be read past map block "
		    "%u", fs->fs_imap.im_nblocks);
	check_map_blocks(k);
	ch = vibefs_imap_chunk(&fs->fs_imap, 0);
	if (ch == NULL || ch->ic_addr !=
	    vibefs_le64_get(&fs->fs_sb.sb_inode_chunk0))
		problem(k, "inode map: chunk 0 is not where the superblock "
		    "says");
	for (c = 0; c < n && k->error == 0; c++) {
		ch = vibefs_imap_chunk(&fs->fs_imap, c);
		if (ch->ic_addr != 0)
			check_chunk(k, c, ch);
	}
	for (r = 0; r < k->nreg; r++) {
		if (!k->rok[r] || k->rinodes[r] == k->hinodes[r])
			continue;
		problem(k, "region %u: header says %u free inodes, the inode "
		    "map has %u", r, k->hinodes[r], k->rinodes[r]);
		k->nfixable++;
	}
	/* The chunks were read in the order of their numbers. */
	used_sort(k);
}

/*
 * Inodes: fields every inode must have right, and its data.
 */

static void
inode_common(struct ck *k, const struct vibefs_inode *ino, vibefs_ino_t num)
{
	uint16_t type = vibefs_le16_get(&ino->i_mode) & VIBEFS_S_IFMT;
	uint32_t flags = vibefs_le32_get(&ino->i_flags);
	uint32_t iflags = vibefs_le32_get(&ino->i_iflags);
	unsigned fmt = ino->i_format, n;
	int fmt_ok;

	if (ino->i_reserved0 != 0 || !zero(ino->i_reserved1,
	    sizeof(ino->i_reserved1)) || vibefs_le64_get(&ino->i_xattr_root) ||
	    vibefs_le64_get(&ino->i_snap_epoch))
		problem(k, "inode " INO_FMT ": reserved fields not zero",
		    INO(num));
	if (flags & ~(VIBEFS_UF_NODUMP | VIBEFS_UF_IMMUTABLE |
	    VIBEFS_UF_APPEND | VIBEFS_UF_OPAQUE | VIBEFS_SF_ARCHIVED |
	    VIBEFS_SF_IMMUTABLE | VIBEFS_SF_APPEND))
		problem(k, "inode " INO_FMT ": unknown flags %#x", INO(num),
		    flags);
	if (iflags & ~(VIBEFS_IF_CIO | VIBEFS_IF_SYSTEM))
		problem(k, "inode " INO_FMT ": unknown internal flags %#x",
		    INO(num), iflags);
	time_check(k, &ino->i_atime, "atime", num);
	time_check(k, &ino->i_mtime, "mtime", num);
	time_check(k, &ino->i_ctime, "ctime", num);
	time_check(k, &ino->i_btime, "btime", num);
	if (type != VIBEFS_S_IFCHR && type != VIBEFS_S_IFBLK &&
	    (vibefs_le32_get(&ino->i_rdev_major) != 0 ||
	    vibefs_le32_get(&ino->i_rdev_minor) != 0))
		problem(k, "inode " INO_FMT ": rdev set on a %s", INO(num),
		    type == VIBEFS_S_IFDIR ? "directory" : "non-device");

	/* Formats each type may use. */
	switch (type) {
	case VIBEFS_S_IFREG:
		fmt_ok = (iflags & VIBEFS_IF_SYSTEM) ?
		    (fmt == VIBEFS_IFMT_EXTENTS || fmt == VIBEFS_IFMT_EXTTREE ||
		    fmt == VIBEFS_IFMT_SYSTREE) :
		    (fmt == VIBEFS_IFMT_INLINE || fmt == VIBEFS_IFMT_EXTENTS ||
		    fmt == VIBEFS_IFMT_EXTTREE);
		break;
	case VIBEFS_S_IFLNK:
		fmt_ok = fmt == VIBEFS_IFMT_INLINE ||
		    fmt == VIBEFS_IFMT_EXTENTS || fmt == VIBEFS_IFMT_EXTTREE;
		break;
	case VIBEFS_S_IFDIR:
		fmt_ok = fmt == VIBEFS_IFMT_DIRINLINE ||
		    fmt == VIBEFS_IFMT_DIRTREE;
		break;
	case VIBEFS_S_IFCHR:
	case VIBEFS_S_IFBLK:
	case VIBEFS_S_IFIFO:
	case VIBEFS_S_IFSOCK:
		fmt_ok = fmt == VIBEFS_IFMT_NONE;
		break;
	default:
		problem(k, "inode " INO_FMT ": bad file type %#o", INO(num),
		    type);
		return;
	}
	if (!fmt_ok) {
		problem(k, "inode " INO_FMT ": data format %u not allowed for "
		    "its type", INO(num), fmt);
		return;
	}

	/* Unused bytes of the data area. */
	switch (fmt) {
	case VIBEFS_IFMT_NONE:
		if (!zero(ino->i_u.raw, sizeof(ino->i_u.raw)) ||
		    vibefs_le64_get(&ino->i_size) != 0)
			problem(k, "inode " INO_FMT ": has data but no data "
			    "format", INO(num));
		break;
	case VIBEFS_IFMT_INLINE:
		if (vibefs_le64_get(&ino->i_size) > VIBEFS_INODE_DATA_SIZE)
			problem(k, "inode " INO_FMT ": inline data larger "
			    "than the inode", INO(num));
		else if (!zero(ino->i_u.raw + vibefs_le64_get(&ino->i_size),
		    VIBEFS_INODE_DATA_SIZE - vibefs_le64_get(&ino->i_size)))
			problem(k, "inode " INO_FMT ": bytes after the inline "
			    "data not zero", INO(num));
		break;
	case VIBEFS_IFMT_EXTENTS:
		n = vibefs_le16_get(&ino->i_u.ext.ie_count);
		if (n > VIBEFS_INO_EXTENTS_MAX)
			problem(k, "inode " INO_FMT ": %u extents", INO(num),
			    n);
		else if (!zero(ino->i_u.ext.ie_reserved,
		    sizeof(ino->i_u.ext.ie_reserved)) ||
		    !zero(&ino->i_u.ext.ie_ext[n], (VIBEFS_INO_EXTENTS_MAX - n) *
		    sizeof(struct vibefs_extent)))
			problem(k, "inode " INO_FMT ": unused extent area not "
			    "zero", INO(num));
		break;
	case VIBEFS_IFMT_DIRINLINE:
		if (vibefs_le32_get(&ino->i_u.dir.id_reserved) != 0)
			problem(k, "inode " INO_FMT ": reserved fields not "
			    "zero", INO(num));
		break;
	default:
		break;	/* tree roots: checked by the walk */
	}
}

/* Extents of an inode: checked, claimed and counted. */
struct extw {
	struct ck	*k;
	vibefs_ino_t	ino;
	int		meta;		/* system file: no data alignment */
	const char	*what;
	uint64_t	next;		/* first offset after the last extent */
	uint64_t	blocks;
	uint64_t	data_end;	/* file size rounded up to a data block, in blocks */
};

static void
ext_one(struct extw *w, const struct vibefs_extent *e)
{
	struct ck *k = w->k;
	uint64_t off = vibefs_le64_get(&e->e_off);
	vibefs_baddr_t addr = vibefs_le64_get(&e->e_addr);
	uint32_t len = vibefs_le32_get(&e->e_len);
	uint32_t flags = vibefs_le32_get(&e->e_flags);
	uint32_t dpb = k->fs->fs_dpb;

	if (len == 0) {
		problem(k, "%s " INO_FMT ": extent of length 0", w->what,
		    INO(w->ino));
		return;
	}
	if (off < w->next)
		problem(k, "%s " INO_FMT ": extents overlap or out of order",
		    w->what, INO(w->ino));
	if ((flags & VIBEFS_EXT_FLAGS_MASK & ~VIBEFS_EXT_UNWRITTEN) != 0 ||
	    (flags >> VIBEFS_EXT_EPOCH_SHIFT) != 0 ||
	    (w->meta && (flags & VIBEFS_EXT_UNWRITTEN)))
		problem(k, "%s " INO_FMT ": extent flags %#x", w->what,
		    INO(w->ino), flags);
	if (!w->meta && (vibefs_baddr_block(addr) % dpb != 0 ||
	    len % dpb != 0 || off % dpb != 0))
		problem(k, "%s " INO_FMT ": data extent not aligned to the "
		    "data block", w->what, INO(w->ino));
	if (off >= VIBEFS_EXT_OFF_MAX || len > VIBEFS_EXT_OFF_MAX - off)
		problem(k, "%s " INO_FMT ": extent beyond the largest file",
		    w->what, INO(w->ino));
	if (!w->meta && !(flags & VIBEFS_EXT_UNWRITTEN) && off >= w->data_end)
		problem(k, "%s " INO_FMT ": written extent beyond the end "
		    "of the file", w->what, INO(w->ino));
	claim(k, addr, len, w->what, w->ino);
	w->next = off + len;
	w->blocks += len;
}

static int
ext_node(void *arg, vibefs_baddr_t addr, int level)
{
	struct extw *w = arg;

	(void)level;
	claim(w->k, addr, 1, "extent tree", w->ino);
	w->blocks++;
	return w->k->error;
}

static int
ext_rec(void *arg, uint64_t key, const uint8_t *rec, unsigned size)
{
	struct extw *w = arg;
	struct vibefs_extent e;

	if (size != sizeof(e)) {
		problem(w->k, "%s " INO_FMT ": extent record of %u bytes",
		    w->what, INO(w->ino), size);
		return 0;
	}
	memcpy(&e, rec, sizeof(e));
	if (vibefs_le64_get(&e.e_off) != key)
		problem(w->k, "%s " INO_FMT ": extent key is not its offset",
		    w->what, INO(w->ino));
	ext_one(w, &e);
	return 0;
}

static int
ext_bad(void *arg, vibefs_baddr_t addr, int chk, const char *why)
{
	struct extw *w = arg;

	(void)chk;
	if (addr == 0)
		problem(w->k, "%s " INO_FMT ": %s", w->what, INO(w->ino), why);
	else
		problem(w->k, "%s " INO_FMT ": node " BA_FMT ": %s", w->what,
		    INO(w->ino), BA(addr), why);
	return 0;
}

/*
 * Extents of a file with formats 2 or 3; returns blocks used. trunc: a
 * truncation is recorded in the orphan list, and what is past the end is
 * still to be freed.
 */
static uint64_t
extents(struct ck *k, const struct vibefs_inode *ino, vibefs_ino_t num,
    int meta, int trunc, const char *what)
{
	struct extw w;
	struct vibefs_bt_ctx c;
	struct vibefs_bt_visit v;
	const char *why;
	unsigned i, n;

	memset(&w, 0, sizeof(w));
	w.k = k;
	w.ino = num;
	w.meta = meta;
	w.what = what;
	{
		uint64_t size = vibefs_le64_get(&ino->i_size);
		uint64_t unit = k->fs->fs_dpb;

		w.data_end = trunc ? UINT64_MAX :
		    size > VIBEFS_FILE_SIZE_MAX ? 0 :
		    (size + unit * 4096 - 1) / 4096 / unit * unit;
	}
	if (ino->i_format == VIBEFS_IFMT_EXTENTS) {
		n = vibefs_le16_get(&ino->i_u.ext.ie_count);
		for (i = 0; i < n && i < VIBEFS_INO_EXTENTS_MAX; i++)
			ext_one(&w, &ino->i_u.ext.ie_ext[i]);
	} else if (ino->i_format == VIBEFS_IFMT_EXTTREE) {
		vibefs_fs_bt_ctx(k->fs, &c, num, VIBEFS_T_EXTENTS);
		v.bv_node = ext_node;
		v.bv_rec = ext_rec;
		v.bv_bad = ext_bad;
		v.bv_arg = &w;
		if (vibefs_bt_iroot_check(&ino->i_u.root, &why) !=
		    VIBEFS_CHK_OK)
			problem(k, "%s " INO_FMT ": %s", what, INO(num), why);
		else if (vibefs_bt_walk_iroot(&c, &ino->i_u.root, &v) ==
		    ENOMEM)
			k->error = ENOMEM;
	}
	return w.blocks;
}

/*
 * Pass 4: system files.
 */

enum { SYS_VECTOR, SYS_TREE, SYS_HEARTBEAT, SYS_JOURNAL };

static const struct sysfile {
	const char	*name;
	size_t		off;		/* root field in the superblock */
	int		kind;
	uint16_t	type;
	uint16_t	entsize;
	uint16_t	perblock;
} sysfiles[] = {
	{ "free summary", offsetof(struct vibefs_sb, sb_free_summary),
	  SYS_VECTOR, VIBEFS_T_FREE_SUMMARY, sizeof(struct vibefs_fsum_entry),
	  VIBEFS_FSUM_PER_BLOCK },
	{ "device table", offsetof(struct vibefs_sb, sb_devices), SYS_VECTOR,
	  VIBEFS_T_DEVICES, sizeof(struct vibefs_dev_entry),
	  VIBEFS_DEVS_PER_BLOCK },
	{ "subvolume table", offsetof(struct vibefs_sb, sb_subvols), SYS_TREE,
	  VIBEFS_T_SUBVOLS, 0, 0 },
	{ "orphan list", offsetof(struct vibefs_sb, sb_orphans), SYS_TREE,
	  VIBEFS_T_ORPHANS, 0, 0 },
	{ "log table", offsetof(struct vibefs_sb, sb_logs), SYS_VECTOR,
	  VIBEFS_T_LOGS, sizeof(struct vibefs_log_entry),
	  VIBEFS_LOGS_PER_BLOCK },
	{ "node table", offsetof(struct vibefs_sb, sb_nodes), SYS_VECTOR,
	  VIBEFS_T_NODES, sizeof(struct vibefs_node_entry),
	  VIBEFS_NODES_PER_BLOCK },
	{ "inode map index", offsetof(struct vibefs_sb, sb_imap), SYS_VECTOR,
	  VIBEFS_T_IMAP_INDEX, sizeof(struct vibefs_imap_idx),
	  VIBEFS_IMAP_IDX_PER_BLOCK },
	{ "heartbeat area", offsetof(struct vibefs_sb, sb_heartbeat),
	  SYS_HEARTBEAT, VIBEFS_T_NONE, 0, 0 },
	/* Its inode is the one entry 0 of the log table names, not a field. */
	{ "journal", 0, SYS_JOURNAL, VIBEFS_T_NONE, 0, 0 },
};

#define NSYSFILES	(sizeof(sysfiles) / sizeof(sysfiles[0]))

/* Entries of block i of a vector system file. */
static void
vector_entries(struct ck *k, const struct sysfile *sf, vibefs_ino_t num,
    const struct vibefs_sysfile_block *b, uint32_t i)
{
	struct vibefs_fs *fs = k->fs;
	uint32_t j, g;
	int clean = vibefs_le32_get(&fs->fs_sb.sb_state) == VIBEFS_SB_CLEAN;

	for (j = 0; j < sf->perblock; j++) {
		g = i * sf->perblock + j;
		switch (sf->type) {
		case VIBEFS_T_FREE_SUMMARY: {
			const struct vibefs_fsum_entry *e = &b->sf_u.fsum[j];

			if (g >= k->nreg) {
				if (!zero(e, sizeof(*e)))
					problem(k, "free summary: entry %u "
					    "past the end not zero", g);
				break;
			}
			if (vibefs_le32_get(&e->fs_flags) & ~VIBEFS_FSUM_VALID)
				problem(k, "free summary: entry %u: unknown "
				    "flags", g);
			if (!clean || !k->rok[g])
				break;
			if (!(vibefs_le32_get(&e->fs_flags) & VIBEFS_FSUM_VALID)
			    || vibefs_le32_get(&e->fs_free_blocks) !=
			    k->hfree[g] || vibefs_le32_get(&e->fs_free_inodes)
			    != k->hinodes[g] || vibefs_le32_get(
			    &e->fs_largest_free) != k->hlargest[g])
				problem(k, "free summary: entry %u differs "
				    "from the region header", g);
			break;
		}
		case VIBEFS_T_DEVICES: {
			const struct vibefs_dev_entry *e = &b->sf_u.dev[j];
			const struct vibefs_member *m;

			if (g >= fs->fs_ndisks) {
				if (!zero(e, sizeof(*e)))
					problem(k, "device table: entry %u "
					    "past the end not zero", g);
				break;
			}
			m = &fs->fs_members[g];
			if (vibefs_le32_get(&m->m_state) == VIBEFS_DEV_REMOVED) {
				/* Gone: the disk is not read, only its number is kept. */
				if (!vibefs_uuid_equal(&e->d_dev_uuid,
				    &m->m_dev_uuid) ||
				    vibefs_le32_get(&e->d_index) != g ||
				    e->d_state != VIBEFS_DEV_REMOVED)
					problem(k, "device table: entry %u differs "
					    "from the label", g);
			} else if (e->d_state == VIBEFS_DEV_REMOVED) {
				problem(k, "device table: entry %u removed, the "
				    "label says it is a member", g);
			} else
			if (!vibefs_uuid_equal(&e->d_dev_uuid, &m->m_dev_uuid) ||
			    vibefs_le32_get(&e->d_index) != g ||
			    vibefs_le64_get(&e->d_size) !=
			    vibefs_le64_get(&m->m_size) ||
			    vibefs_le32_get(&e->d_sector) !=
			    vibefs_le32_get(&fs->fs_disks[g].fd_sb.sb_dev_sector))
				problem(k, "device table: entry %u differs "
				    "from the label", g);
			if (e->d_state < VIBEFS_DEV_ACTIVE ||
			    e->d_state > VIBEFS_DEV_REMOVED)
				problem(k, "device table: entry %u: state %u",
				    g, e->d_state);
			if (e->d_role != 0 || vibefs_le16_get(&e->d_reserved0) ||
			    !zero(e->d_reserved1, sizeof(e->d_reserved1)))
				problem(k, "device table: entry %u: reserved "
				    "fields not zero", g);
			break;
		}
		case VIBEFS_T_LOGS: {
			const struct vibefs_log_entry *e = &b->sf_u.log[j];

			if (!zero(e->l_reserved, sizeof(e->l_reserved)))
				problem(k, "log table: entry %u: reserved "
				    "fields not zero", g);
			if (vibefs_le64_get(&e->l_ino) == 0 &&
			    (vibefs_le64_get(&e->l_size) != 0 ||
			    vibefs_le64_get(&e->l_ckpt_pos) != 0 ||
			    vibefs_le64_get(&e->l_ckpt_seq) != 0))
				problem(k, "log table: entry %u: no log, but "
				    "size or checkpoint set", g);
			if (vibefs_le64_get(&e->l_ino) != 0 &&
			    vibefs_le64_get(&e->l_ino) != VIBEFS_SINO_JOURNAL)
				problem(k, "log table: entry %u: not the "
				    "journal", g);
			break;
		}
		case VIBEFS_T_NODES: {
			const struct vibefs_node_entry *e = &b->sf_u.node[j];

			if (vibefs_le32_get(&e->n_reserved0) != 0 ||
			    !zero(e->n_reserved1, sizeof(e->n_reserved1)))
				problem(k, "node table: entry %u: reserved "
				    "fields not zero", g);
			break;
		}
		}
	}
	(void)num;
}

static void
vector_blocks(struct ck *k, const struct sysfile *sf, vibefs_ino_t num,
    const struct vibefs_inode *ino, uint64_t nblocks)
{
	const struct vibefs_sysfile_block *b =
	    (const struct vibefs_sysfile_block *)k->blk;
	const struct vibefs_hb_slot *hb = (const struct vibefs_hb_slot *)k->blk;
	const struct vibefs_hdr_sysfile *hs;
	vibefs_baddr_t addr;
	uint64_t i;
	int error, chk;

	for (i = 0; i < nblocks; i++) {
		error = vibefs_fs_bmap(k->fs, ino, i, &addr, NULL);
		if (error == 0)
			error = vibefs_fs_read(k->fs, addr, k->blk);
		if (error != 0) {
			problem(k, "%s: block %llu %s", sf->name,
			    (unsigned long long)i, error == ENOENT ?
			    "is a hole" : "cannot be read");
			continue;
		}
		if (sf->kind == SYS_HEARTBEAT) {
			chk = vibefs_hdr_check(hb, k->fs->fs_seed,
			    VIBEFS_MAGIC_HEARTBEAT, addr, &k->fs->fs_meta);
			if (chk == VIBEFS_CHK_OK &&
			    (vibefs_le64_get(&hb->hb_hdr.h_owner) != num ||
			    vibefs_le16_get(&hb->hb_hdr.h_type) != 0 ||
			    vibefs_le16_get(&hb->hb_hdr.h_level) != 0 ||
			    vibefs_le16_get(&hb->hb_slot) != i ||
			    !zero(hb->hb_hdr.h_specific, 12) ||
			    vibefs_le32_get(&hb->hb_reserved0) != 0 ||
			    vibefs_le32_get(&hb->hb_time.t_reserved) != 0 ||
			    vibefs_le32_get(&hb->hb_time.t_time.t_nsec) >=
			    1000000000u ||
			    !zero(hb->hb_reserved1, sizeof(hb->hb_reserved1))))
				chk = VIBEFS_CHK_FIELD;
			if (chk != VIBEFS_CHK_OK)
				problem(k, "heartbeat slot %llu (" BA_FMT
				    "): %s", (unsigned long long)i, BA(addr),
				    vibefs_chk_str(chk));
			continue;
		}
		hs = (const struct vibefs_hdr_sysfile *)b->sf_hdr.h_specific;
		chk = vibefs_hdr_check(b, k->fs->fs_seed, VIBEFS_MAGIC_SYSFILE,
		    addr, &k->fs->fs_meta);
		if (chk == VIBEFS_CHK_OK &&
		    (vibefs_le64_get(&b->sf_hdr.h_owner) != num ||
		    vibefs_le16_get(&b->sf_hdr.h_type) != sf->type ||
		    vibefs_le16_get(&b->sf_hdr.h_level) != 0 ||
		    vibefs_le32_get(&hs->hs_first) != i * sf->perblock ||
		    vibefs_le16_get(&hs->hs_entsize) != sf->entsize ||
		    vibefs_le16_get(&hs->hs_perblock) != sf->perblock ||
		    vibefs_le32_get(&hs->hs_reserved) != 0))
			chk = VIBEFS_CHK_FIELD;
		if (chk != VIBEFS_CHK_OK) {
			problem(k, "%s: block %llu (" BA_FMT "): %s", sf->name,
			    (unsigned long long)i, BA(addr),
			    vibefs_chk_str(chk));
			continue;
		}
		vector_entries(k, sf, num, b, (uint32_t)i);
	}
}

/* Subvolume roots found in the subvolume table. */
struct svw {
	struct ck	*k;
	vibefs_ino_t	owner;
	unsigned	count;
	int		root_ok;
};

static int
sv_rec(void *arg, uint64_t key, const uint8_t *rec, unsigned size)
{
	struct svw *w = arg;
	struct ck *k = w->k;
	struct vibefs_subvol_rec sv;
	struct used *u;
	vibefs_ino_t root;
	unsigned nl, ml, ol, i;
	const uint8_t *name = rec + sizeof(sv);

	w->count++;
	if (size < sizeof(sv)) {
		problem(k, "subvolume %llu: record of %u bytes",
		    (unsigned long long)key, size);
		return 0;
	}
	memcpy(&sv, rec, sizeof(sv));
	nl = sv.sv_namelen;
	ml = vibefs_le16_get(&sv.sv_mntlen);
	ol = vibefs_le16_get(&sv.sv_optslen);
	if (nl < 1 || nl > VIBEFS_SUBVOL_NAME_MAX ||
	    ml > VIBEFS_SUBVOL_MNT_MAX || ol > VIBEFS_SUBVOL_OPTS_MAX ||
	    size != sizeof(sv) + nl + ml + ol) {
		problem(k, "subvolume %llu: bad record lengths",
		    (unsigned long long)key);
		return 0;
	}
	for (i = 0; i < nl; i++)
		if (!((name[i] >= 'A' && name[i] <= 'Z') ||
		    (name[i] >= 'a' && name[i] <= 'z') ||
		    (name[i] >= '0' && name[i] <= '9') ||
		    name[i] == '.' || name[i] == '_' || name[i] == '-'))
			break;
	if (i < nl)
		problem(k, "subvolume %llu: invalid name",
		    (unsigned long long)key);
	if (key == VIBEFS_SUBVOL_ROOT_ID) {
		if (nl == sizeof(VIBEFS_SUBVOL_ROOT_NAME) - 1 &&
		    memcmp(name, VIBEFS_SUBVOL_ROOT_NAME, nl) == 0)
			w->root_ok = 1;
		else
			problem(k, "subvolume 0 is not named \"%s\"",
			    VIBEFS_SUBVOL_ROOT_NAME);
	}
	if (key > UINT32_MAX)
		problem(k, "subvolume %llu: id does not fit an inode",
		    (unsigned long long)key);
	if (sv.sv_state != VIBEFS_SUBVOL_ACTIVE &&
	    sv.sv_state != VIBEFS_SUBVOL_DELETING)
		problem(k, "subvolume %llu: state %u", (unsigned long long)key,
		    sv.sv_state);
	if (sv.sv_kind != VIBEFS_SVKIND_SUBVOL || sv.sv_reserved0 != 0 ||
	    vibefs_le64_get(&sv.sv_deadlist) != 0 ||
	    vibefs_le64_get(&sv.sv_snap_epoch) != 0 ||
	    vibefs_le32_get(&sv.sv_ctime.t_reserved) != 0 ||
	    vibefs_le32_get(&sv.sv_ctime.t_time.t_nsec) >= 1000000000u ||
	    !zero(sv.sv_reserved1, sizeof(sv.sv_reserved1)))
		problem(k, "subvolume %llu: reserved fields not zero",
		    (unsigned long long)key);

	root = vibefs_le64_get(&sv.sv_root);
	u = used_find(k, root);
	/*
	 * A removal that a stop left half done: the root is gone, the record
	 * not yet. Nothing here finishes it, and nothing is lost by it.
	 */
	if (u == NULL && sv.sv_state == VIBEFS_SUBVOL_DELETING &&
	    key != VIBEFS_SUBVOL_ROOT_ID)
		return 0;
	if (u == NULL) {
		problem(k, "subvolume %llu: root " INO_FMT " is not in use",
		    (unsigned long long)key, INO(root));
		return 0;
	}
	if (u->u_flags & U_SVROOT) {
		problem(k, "subvolume %llu: root " INO_FMT " is the root of "
		    "another subvolume too", (unsigned long long)key,
		    INO(root));
		return 0;
	}
	u->u_flags |= U_SVROOT;
	if (!grow(k, (void **)&k->work, &k->capwork, k->nwork,
	    sizeof(*k->work)))
		return k->error;
	k->work[k->nwork].w_ino = root;
	k->work[k->nwork].w_parent = root;
	k->work[k->nwork].w_subvol = (uint32_t)key;
	k->nwork++;
	return 0;
}

static int
or_rec(void *arg, uint64_t key, const uint8_t *rec, unsigned size)
{
	struct svw *w = arg;
	struct ck *k = w->k;
	struct vibefs_orphan_rec o;
	struct used *u;
	uint32_t op;

	if (size != sizeof(o)) {
		problem(k, "orphan " INO_FMT ": record of %u bytes", INO(key),
		    size);
		return 0;
	}
	memcpy(&o, rec, sizeof(o));
	op = vibefs_le32_get(&o.or_op);
	if (op != VIBEFS_ORPHAN_DELETE && op != VIBEFS_ORPHAN_TRUNCATE)
		problem(k, "orphan " INO_FMT ": operation %u", INO(key), op);
	if (vibefs_le32_get(&o.or_reserved) != 0)
		problem(k, "orphan " INO_FMT ": reserved fields not zero",
		    INO(key));
	u = used_find(k, key);
	if (u == NULL)
		problem(k, "orphan " INO_FMT ": inode not in use", INO(key));
	else {
		u->u_flags |= U_ORPHAN;
		u->u_orphan_op = op;
	}
	return 0;
}

static int
tree_node_claim(void *arg, vibefs_baddr_t addr, int level)
{
	struct svw *w = arg;

	(void)level;
	claim(w->k, addr, 1, "system tree", w->owner);
	return w->k->error;
}

static int
sys_bad(void *arg, vibefs_baddr_t addr, int chk, const char *why)
{
	struct svw *w = arg;

	(void)chk;
	if (addr == 0)
		problem(w->k, "system tree " INO_FMT ": %s",
		    INO(w->owner), why);
	else
		problem(w->k, "system tree " INO_FMT ": node " BA_FMT ": %s",
		    INO(w->owner), BA(addr), why);
	return 0;
}

/*
 * With no journal that opens, the blocks of its inode are still in use:
 * reported or repaired as leaked, a rebuild would find them given away.
 */
static void
journal_blocks(struct ck *k, const struct sysfile *sf)
{
	struct vibefs_inode ino;
	struct used *u;
	int chk;

	u = used_find(k, VIBEFS_SINO_JOURNAL);
	if (u == NULL || (u->u_flags & U_SYSTEM) != 0 ||
	    vibefs_fs_read_inode(k->fs, VIBEFS_SINO_JOURNAL, &ino, &chk) != 0 ||
	    chk != VIBEFS_CHK_OK ||
	    !(vibefs_le32_get(&ino.i_iflags) & VIBEFS_IF_SYSTEM))
		return;
	u->u_flags |= U_SYSTEM;
	inode_common(k, &ino, VIBEFS_SINO_JOURNAL);
	if (ino.i_format == VIBEFS_IFMT_EXTENTS)
		(void)extents(k, &ino, VIBEFS_SINO_JOURNAL, 1, 0, sf->name);
}

/*
 * The journal: entry 0 of the log table names a system inode that is one
 * extent in region 0, as long as the table says, with a valid journal
 * superblock; no transaction waits to be applied.
 */
static void
check_journal(struct ck *k, const struct sysfile *sf)
{
	struct vibefs_journal *j;
	struct vibefs_sysfile_block *tab;
	struct vibefs_inode ino;
	struct used *u;
	vibefs_baddr_t addr;
	vibefs_ino_t num;
	uint64_t size, blocks;
	uint32_t count;
	uint64_t seq;
	int error, chk, pending;

	error = vibefs_journal_open(k->fs, &j);
	if (error != 0) {
		problem(k, "%s: cannot be opened (errno %d)", sf->name, error);
		journal_blocks(k, sf);
		return;
	}
	/* The inode, from entry 0 of the log table. */
	tab = (struct vibefs_sysfile_block *)k->blk;
	error = vibefs_fs_read_inode(k->fs, vibefs_le64_get(
	    &k->fs->fs_sb.sb_logs), &ino, &chk);
	if (error == 0 && chk == VIBEFS_CHK_OK)
		error = vibefs_fs_bmap(k->fs, &ino, 0, &addr, NULL);
	if (error == 0)
		error = vibefs_fs_read(k->fs, addr, tab);
	if (error != 0 || chk != VIBEFS_CHK_OK) {
		vibefs_journal_close(j);
		return;		/* the log table reports itself */
	}
	num = vibefs_le64_get(&tab->sf_u.log[0].l_ino);
	size = vibefs_le64_get(&tab->sf_u.log[0].l_size);
	if (vibefs_journal_size(j) != size)
		problem(k, "%s: superblock and table disagree on the size",
		    sf->name);
	u = used_find(k, num);
	if (u == NULL) {
		problem(k, "%s: inode " INO_FMT " is not in use",
		    sf->name, INO(num));
		vibefs_journal_close(j);
		return;
	}
	if (u->u_flags & U_SYSTEM)
		problem(k, "%s: inode " INO_FMT " is also another system "
		    "file", sf->name, INO(num));
	u->u_flags |= U_SYSTEM;
	error = vibefs_fs_read_inode(k->fs, num, &ino, &chk);
	if (error == 0 && chk == VIBEFS_CHK_OK) {
		inode_common(k, &ino, num);
		if (vibefs_le16_get(&ino.i_mode) != (VIBEFS_S_IFREG | 0600) ||
		    vibefs_le32_get(&ino.i_nlink) != 1 ||
		    vibefs_le32_get(&ino.i_subvol) != 0 ||
		    vibefs_le32_get(&ino.i_iflags) != VIBEFS_IF_SYSTEM ||
		    vibefs_le32_get(&ino.i_flags) != 0)
			problem(k, "%s: inode " INO_FMT ": not a proper system "
			    "inode", sf->name, INO(num));
		if (ino.i_format != VIBEFS_IFMT_EXTENTS)
			problem(k, "%s: data format %u, expected extents",
			    sf->name, ino.i_format);
		else {
			blocks = extents(k, &ino, num, 1, 0, sf->name);
			if (blocks != vibefs_le64_get(&ino.i_blocks) ||
			    blocks != size ||
			    vibefs_le64_get(&ino.i_size) != size *
			    VIBEFS_META_SIZE)
				problem(k, "%s: the inode does not hold "
				    "exactly %llu blocks", sf->name,
				    (unsigned long long)size);
		}
	}
	error = vibefs_journal_pending(j, &pending, &seq, &count);
	if (error != 0)
		problem(k, "%s: cannot be read (errno %d)", sf->name, error);
	else if (pending)
		problem(k, "%s: transaction %llu (%u blocks) is committed but "
		    "not in place: mount read-write to replay it", sf->name,
		    (unsigned long long)seq, count);
	vibefs_journal_close(j);
}

static void
check_sysfile(struct ck *k, const struct sysfile *sf)
{
	struct vibefs_inode ino;
	struct vibefs_bt_ctx c;
	struct vibefs_bt_visit v;
	struct svw w;
	struct used *u;
	vibefs_ino_t num;
	uint64_t size, blocks, need = 1;
	int error, chk;

	if (sf->kind == SYS_JOURNAL) {
		check_journal(k, sf);
		return;
	}
	num = vibefs_le64_get((const vibefs_le64_t *)((const uint8_t *)
	    &k->fs->fs_sb + sf->off));
	if (num == 0) {
		problem(k, "%s: no inode", sf->name);
		return;
	}
	u = used_find(k, num);
	if (u == NULL) {
		problem(k, "%s: inode " INO_FMT " is not in use",
		    sf->name, INO(num));
		return;
	}
	if (u->u_flags & U_SYSTEM) {
		problem(k, "%s: inode " INO_FMT " is also another system file",
		    sf->name, INO(num));
		return;
	}
	u->u_flags |= U_SYSTEM;
	error = vibefs_fs_read_inode(k->fs, num, &ino, &chk);
	if (error != 0 || chk != VIBEFS_CHK_OK)
		return;		/* reported by pass 3 */
	inode_common(k, &ino, num);
	if (vibefs_le16_get(&ino.i_mode) != (VIBEFS_S_IFREG | 0600) ||
	    vibefs_le32_get(&ino.i_nlink) != 1 ||
	    vibefs_le32_get(&ino.i_subvol) != 0 ||
	    vibefs_le32_get(&ino.i_iflags) != VIBEFS_IF_SYSTEM ||
	    vibefs_le32_get(&ino.i_flags) != 0)
		problem(k, "%s: inode " INO_FMT ": not a proper system inode "
		    "(mode 0600 file, nlink 1, subvolume 0, flag SYSTEM)",
		    sf->name, INO(num));
	if (num >= VIBEFS_ICHUNK_INODES)
		problem(k, "%s: inode not in chunk 0", sf->name);

	if (sf->kind == SYS_TREE) {
		if (ino.i_format != VIBEFS_IFMT_SYSTREE) {
			problem(k, "%s: data format %u, expected %u", sf->name,
			    ino.i_format, VIBEFS_IFMT_SYSTREE);
			return;
		}
		memset(&w, 0, sizeof(w));
		w.k = k;
		w.owner = num;
		vibefs_fs_bt_ctx(k->fs, &c, num, sf->type);
		v.bv_node = tree_node_claim;
		v.bv_rec = sf->type == VIBEFS_T_SUBVOLS ? sv_rec : or_rec;
		v.bv_bad = sys_bad;
		v.bv_arg = &w;
		if (vibefs_bt_walk_iroot(&c, &ino.i_u.root, &v) == ENOMEM)
			k->error = ENOMEM;
		if (sf->type == VIBEFS_T_SUBVOLS) {
			if (!w.root_ok)
				problem(k, "subvolume table: no subvolume 0");
			if (w.count > 1 && !(vibefs_le64_get(
			    &k->fs->fs_sb.sb_ro_compat) &
			    VIBEFS_RO_COMPAT_SUBVOL))
				problem(k, "subvolume table: %u subvolumes "
				    "without the SUBVOL feature", w.count);
		}
		return;
	}

	if (ino.i_format != VIBEFS_IFMT_EXTENTS &&
	    ino.i_format != VIBEFS_IFMT_EXTTREE) {
		problem(k, "%s: data format %u, expected extents", sf->name,
		    ino.i_format);
		return;
	}
	blocks = extents(k, &ino, num, 1, 0, sf->name);
	if (blocks != vibefs_le64_get(&ino.i_blocks))
		problem(k, "%s: inode says %llu blocks, extents have %llu",
		    sf->name,
		    (unsigned long long)vibefs_le64_get(&ino.i_blocks),
		    (unsigned long long)blocks);
	size = vibefs_le64_get(&ino.i_size);
	if (size % VIBEFS_META_SIZE != 0) {
		problem(k, "%s: size not a multiple of 4 KiB", sf->name);
		return;
	}
	/* The free summary may cover fewer regions than there are. */
	if (sf->type == VIBEFS_T_IMAP_INDEX)
		need = k->fs->fs_imap_nroot / sf->perblock;
	else if (sf->type == VIBEFS_T_DEVICES)
		need = (k->fs->fs_ndisks + sf->perblock - 1) / sf->perblock;
	if (size / VIBEFS_META_SIZE < need)
		problem(k, "%s: %llu blocks, needs %llu", sf->name,
		    (unsigned long long)(size / VIBEFS_META_SIZE),
		    (unsigned long long)need);
	/* Every block is visited: a made up size would never end. */
	if (size / VIBEFS_META_SIZE > need + 65536) {
		problem(k, "%s: %llu blocks is absurd", sf->name,
		    (unsigned long long)(size / VIBEFS_META_SIZE));
		return;
	}
	vector_blocks(k, sf, num, &ino, size / VIBEFS_META_SIZE);
}

static void	check_spare(struct ck *);

static void
pass_sysfiles(struct ck *k)
{
	size_t i;

	for (i = 0; i < NSYSFILES && k->error == 0; i++)
		check_sysfile(k, &sysfiles[i]);
	if (k->error == 0)
		check_spare(k);
}

/* The system inode that has no file: in use, and empty. */
static void
check_spare(struct ck *k)
{
	struct vibefs_inode ino;
	struct used *u = used_find(k, VIBEFS_SINO_SPARE);
	int chk;

	if (u == NULL) {
		problem(k, "spare system inode is not in use");
		return;
	}
	u->u_flags |= U_SYSTEM;
	if (vibefs_fs_read_inode(k->fs, VIBEFS_SINO_SPARE, &ino, &chk) != 0 ||
	    chk != VIBEFS_CHK_OK)
		return;		/* reported by pass 3 */
	if (vibefs_le64_get(&ino.i_blocks) != 0 ||
	    vibefs_le64_get(&ino.i_size) != 0)
		problem(k, "spare system inode is not empty");
}

/*
 * Pass 6: the second copy of the critical metadata of region 0 (R31).
 */

/* The units of a block that differ, or whose copies are bad, one line each. */
static void
crit_block(struct ck *k, const struct vibefs_crit_blk *cb,
    struct vibefs_crit_look *l)
{
	char why0[96], why1[96];
	unsigned u;
	int state;

	vibefs_crit_look(k->fs, cb, l);
	state = vibefs_crit_state(l);
	if (state == VIBEFS_CRIT_OK)
		return;
	for (u = 0; u < l->cl_nunits; u++) {
		char what[48];

		if (l->cl_state[u] == VIBEFS_CRIT_OK)
			continue;
		if (cb->cb_kind == VIBEFS_CRIT_K_INODES)
			snprintf(what, sizeof(what), "inode slot %u", u);
		else
			snprintf(what, sizeof(what), "block");
		vibefs_crit_why(l, 0, u, why0, sizeof(why0));
		vibefs_crit_why(l, 1, u, why1, sizeof(why1));
		switch (l->cl_state[u]) {
		case VIBEFS_CRIT_DIFF:
			problem(k, "critical %s " BA_FMT " (%s): the two "
			    "copies are both valid but differ (version %llu "
			    "in the original, %llu in the second copy)",
			    vibefs_crit_kind_str(cb->cb_kind), BA(cb->cb_addr),
			    what, (unsigned long long)l->cl_ver[0][u],
			    (unsigned long long)l->cl_ver[1][u]);
			break;
		case VIBEFS_CRIT_BAD0:
			problem(k, "critical %s " BA_FMT " (%s): the original "
			    "is bad (%s); the second copy is good",
			    vibefs_crit_kind_str(cb->cb_kind), BA(cb->cb_addr),
			    what, why0);
			break;
		case VIBEFS_CRIT_BAD1:
			problem(k, "critical %s " BA_FMT " (%s): the second "
			    "copy is bad (%s); the original is good",
			    vibefs_crit_kind_str(cb->cb_kind), BA(cb->cb_addr),
			    what, why1);
			break;
		default:
			problem(k, "critical %s " BA_FMT " (%s): bad in both "
			    "copies (original: %s; second copy: %s)",
			    vibefs_crit_kind_str(cb->cb_kind), BA(cb->cb_addr),
			    what, why0, why1);
			break;
		}
	}
}

static void
pass_crit(struct ck *k)
{
	struct vibefs_fs *fs = k->fs;
	const struct vibefs_crit *c = &fs->fs_crit;
	struct vibefs_crit_look *l;
	struct vibefs_crit_blk cb;
	uint32_t r, i, n = vibefs_crit_count(fs), home = UINT32_MAX;
	unsigned nact, nareg;

	if (n == 0)
		return;
	/* The region whose blocks the area takes. */
	for (r = 0; r < k->nreg; r++) {
		const struct vibefs_rmap_entry *e = &fs->fs_rmap[r];
		uint64_t pos = vibefs_le64_get(&e->rm_pos);

		if ((e->rm_state != VIBEFS_REGION_ACTIVE &&
		    e->rm_state != VIBEFS_REGION_DRAINING) ||
		    vibefs_le32_get(&e->rm_dev) != c->cr_dev ||
		    c->cr_pos < pos ||
		    c->cr_pos - pos >= vibefs_le32_get(&e->rm_size))
			continue;
		home = r;
		break;
	}
	if (home == UINT32_MAX) {
		problem(k, "critical metadata: the second copy (disk %u, "
		    "block %llu, %u blocks) is not in any region", c->cr_dev,
		    (unsigned long long)c->cr_pos, n);
	} else {
		uint64_t pos = vibefs_le64_get(&fs->fs_rmap[home].rm_pos);

		claim(k, vibefs_baddr(home, (uint32_t)(c->cr_pos - pos)), n,
		    "second copy of the critical metadata", 0);
		/* R31: far from the original. */
		nact = 0;
		nareg = 0;
		for (i = 0; i < k->nreg; i++)
			nareg += fs->fs_rmap[i].rm_state == VIBEFS_REGION_ACTIVE;
		for (i = 0; i < fs->fs_ndisks; i++)
			nact += vibefs_le32_get(&fs->fs_members[i].m_state) !=
			    VIBEFS_DEV_REMOVED;
		/*
		 * Where a removal of a disk that stopped may leave it: the
		 * copy is good, the repair moves it (and the space repairs
		 * do not wait for that).
		 */
		if (nact > 1 && c->cr_dev == fs->fs_r0_dev) {
			k->nfixable++;
			problem(k, "critical metadata: the second copy is on "
			    "disk %u, the disk of region 0", c->cr_dev);
		} else if (nact == 1 && nareg > 1 &&
		    home == 0) {
			k->nfixable++;
			problem(k, "critical metadata: the second copy is in "
			    "region 0 although the disk has other regions");
		}
	}

	l = vibefs_os_alloc(sizeof(*l));
	if (l == NULL) {
		k->error = ENOMEM;
		return;
	}
	for (i = 0; i < n; i++) {
		if (vibefs_crit_get(fs, i, &cb) != 0) {
			problem(k, "critical metadata: block %u of the second "
			    "copy has no original", i);
			continue;
		}
		crit_block(k, &cb, l);
	}
	vibefs_os_free(l, sizeof(*l));
}

/*
 * Pass 7: directories.
 */

#define GROUP_BUF	4096

struct dirw {
	struct ck	*k;
	vibefs_ino_t	dir;
	uint32_t	subvol;
	uint32_t	nsub;		/* subdirectories */
	uint32_t	count;
	uint64_t	prev;
	int		first;
	uint32_t	nodes;		/* tree nodes */
	/*
	 * The names of the entries of one hash (they follow each other),
	 * each with its length in front, to find a name twice. A group
	 * that does not fit is not compared past what fits.
	 */
	uint8_t		*gbuf;
	uint64_t	gkey;
	size_t		gused;
};

/* Notes a name and reports it if the same hash already has it. */
static void
group_name(struct dirw *w, uint64_t key, const uint8_t *name, unsigned len)
{
	uint64_t g = key >> VIBEFS_DIRKEY_SEQ_BITS;
	size_t p;

	if (w->gused == 0 || g != w->gkey) {
		w->gkey = g;
		w->gused = 0;
	}
	for (p = 0; p < w->gused; p += 1u + w->gbuf[p])
		if (w->gbuf[p] == len &&
		    memcmp(w->gbuf + p + 1, name, len) == 0) {
			problem(w->k, "directory " INO_FMT ": two entries "
			    "named \"%.*s\"", INO(w->dir), (int)len,
			    (const char *)name);
			return;
		}
	if (w->gused + 1u + len <= GROUP_BUF) {
		w->gbuf[w->gused] = (uint8_t)len;
		memcpy(w->gbuf + w->gused + 1, name, len);
		w->gused += 1u + len;
	}
}

static void
dir_entry(struct dirw *w, uint64_t key, vibefs_ino_t ino, unsigned type,
    const uint8_t *name, unsigned len)
{
	struct ck *k = w->k;
	struct used *u;
	uint64_t h;
	unsigned i;

	w->count++;
	if (!w->first && key <= w->prev)
		problem(k, "directory " INO_FMT ": keys out of order",
		    INO(w->dir));
	w->first = 0;
	w->prev = key;
	if (len == 0 || (len == 1 && name[0] == '.') ||
	    (len == 2 && name[0] == '.' && name[1] == '.')) {
		problem(k, "directory " INO_FMT ": entry with name \"%.*s\"",
		    INO(w->dir), (int)len, (const char *)name);
		return;
	}
	for (i = 0; i < len; i++)
		if (name[i] == '/' || name[i] == '\0')
			break;
	if (i < len) {
		problem(k, "directory " INO_FMT ": entry with '/' or NUL in "
		    "its name", INO(w->dir));
		return;
	}
	h = vibefs_fs_dirhash(k->fs, name, len);
	if (key >> VIBEFS_DIRKEY_SEQ_BITS !=
	    vibefs_dirkey(h, 0) >> VIBEFS_DIRKEY_SEQ_BITS)
		problem(k, "directory " INO_FMT ": key of \"%.*s\" is not its "
		    "hash", INO(w->dir), (int)len, (const char *)name);
	group_name(w, key, name, len);
	u = used_find(k, ino);
	if (u == NULL) {
		problem(k, "directory " INO_FMT ": \"%.*s\" names inode "
		    INO_FMT ", which is not in use", INO(w->dir), (int)len,
		    (const char *)name, INO(ino));
		return;
	}
	u->u_refs++;
	if (u->u_flags & (U_SYSTEM | U_SVROOT)) {
		problem(k, "directory " INO_FMT ": \"%.*s\" names a %s",
		    INO(w->dir), (int)len, (const char *)name,
		    (u->u_flags & U_SYSTEM) ? "system inode" :
		    "subvolume root");
		return;
	}
	if (type != (unsigned)(u->u_mode >> 12))
		problem(k, "directory " INO_FMT ": \"%.*s\": type %u, inode "
		    "has %u", INO(w->dir), (int)len, (const char *)name, type,
		    u->u_mode >> 12);
	if (u->u_subvol != w->subvol)
		problem(k, "directory " INO_FMT ": \"%.*s\" is in subvolume "
		    "%u", INO(w->dir), (int)len, (const char *)name,
		    u->u_subvol);
	if ((u->u_mode & VIBEFS_S_IFMT) == VIBEFS_S_IFDIR) {
		w->nsub++;
		if (!grow(k, (void **)&k->work, &k->capwork, k->nwork,
		    sizeof(*k->work)))
			return;
		k->work[k->nwork].w_ino = ino;
		k->work[k->nwork].w_parent = w->dir;
		k->work[k->nwork].w_subvol = w->subvol;
		k->nwork++;
	}
}

static int
dir_rec(void *arg, uint64_t key, const uint8_t *rec, unsigned size)
{
	struct dirw *w = arg;
	struct vibefs_dirent de;

	memcpy(&de, rec, size < sizeof(de) ? size : sizeof(de));
	if (size < sizeof(de) || size != sizeof(de) + de.de_namelen) {
		problem(w->k, "directory " INO_FMT ": bad entry size",
		    INO(w->dir));
		return 0;
	}
	if (key < VIBEFS_DIRKEY_MIN)
		problem(w->k, "directory " INO_FMT ": key below %llu",
		    INO(w->dir), (unsigned long long)VIBEFS_DIRKEY_MIN);
	dir_entry(w, key, vibefs_le64_get(&de.de_ino), de.de_type,
	    rec + sizeof(de), de.de_namelen);
	return 0;
}

static int
dir_node(void *arg, vibefs_baddr_t addr, int level)
{
	struct dirw *w = arg;

	(void)level;
	w->nodes++;
	claim(w->k, addr, 1, "directory tree", w->dir);
	return w->k->error;
}

static int
dir_bad(void *arg, vibefs_baddr_t addr, int chk, const char *why)
{
	struct dirw *w = arg;

	(void)chk;
	problem(w->k, "directory " INO_FMT ": node " BA_FMT ": %s",
	    INO(w->dir), BA(addr), why);
	return 0;
}

static void
check_dir(struct ck *k, const struct dirwork *dw)
{
	struct vibefs_inode ino;
	struct vibefs_bt_ctx c;
	struct vibefs_bt_visit v;
	struct vibefs_dirent_inline di;
	struct dirw w;
	struct used *u;
	const uint8_t *p;
	unsigned used, pos, count, i;
	int chk;

	u = used_find(k, dw->w_ino);
	if (u == NULL || (u->u_flags & U_VISITED))
		return;		/* reported where it was named */
	u->u_flags |= U_VISITED;
	if (vibefs_fs_read_inode(k->fs, dw->w_ino, &ino, &chk) != 0 ||
	    chk != VIBEFS_CHK_OK)
		return;		/* reported by pass 3 */
	inode_common(k, &ino, dw->w_ino);
	if ((vibefs_le16_get(&ino.i_mode) & VIBEFS_S_IFMT) != VIBEFS_S_IFDIR) {
		problem(k, "subvolume %u: root " INO_FMT " is not a directory",
		    dw->w_subvol, INO(dw->w_ino));
		return;
	}
	if (vibefs_le32_get(&ino.i_iflags) & VIBEFS_IF_SYSTEM)
		problem(k, "directory " INO_FMT ": has the SYSTEM flag",
		    INO(dw->w_ino));
	if (vibefs_le32_get(&ino.i_subvol) != dw->w_subvol)
		problem(k, "directory " INO_FMT ": in subvolume %u, "
		    "expected %u",
		    INO(dw->w_ino), vibefs_le32_get(&ino.i_subvol),
		    dw->w_subvol);
	if (vibefs_le64_get(&ino.i_parent) != dw->w_parent) {
		struct vibefs_check_fix f;

		problem(k, "directory " INO_FMT ": parent " INO_FMT
		    ", expected " INO_FMT, INO(dw->w_ino),
		    INO(vibefs_le64_get(&ino.i_parent)), INO(dw->w_parent));
		k->nfixable++;
		if (k->opts != NULL && k->opts->co_fix != NULL) {
			memset(&f, 0, sizeof(f));
			f.cf_kind = VIBEFS_FIX_DIRPARENT;
			f.cf_ino = dw->w_ino;
			f.cf_parent = dw->w_parent;
			k->opts->co_fix(k->opts->co_arg, &f);
		}
	}

	if (vibefs_le64_get(&ino.i_size) != 0)
		problem(k, "directory " INO_FMT ": size %llu, expected 0",
		    INO(dw->w_ino),
		    (unsigned long long)vibefs_le64_get(&ino.i_size));
	memset(&w, 0, sizeof(w));
	w.k = k;
	w.dir = dw->w_ino;
	w.subvol = dw->w_subvol;
	w.first = 1;
	w.gbuf = vibefs_os_alloc(GROUP_BUF);
	if (w.gbuf == NULL) {
		k->error = ENOMEM;
		return;
	}
	if (ino.i_format == VIBEFS_IFMT_DIRINLINE) {
		count = vibefs_le16_get(&ino.i_u.dir.id_count);
		used = vibefs_le16_get(&ino.i_u.dir.id_used);
		p = ino.i_u.dir.id_data;
		if (used > sizeof(ino.i_u.dir.id_data)) {
			problem(k, "directory " INO_FMT ": inline area of %u "
			    "bytes", INO(dw->w_ino), used);
			vibefs_os_free(w.gbuf, GROUP_BUF);
			return;
		}
		if (!zero(p + used, sizeof(ino.i_u.dir.id_data) - used))
			problem(k, "directory " INO_FMT ": bytes after the "
			    "inline entries not zero", INO(dw->w_ino));
		for (i = 0, pos = 0; i < count; i++) {
			if (pos + sizeof(di) > used)
				break;
			memcpy(&di, p + pos, sizeof(di));
			if (pos + sizeof(di) + di.di_ent.de_namelen > used)
				break;
			if (vibefs_le64_get(&di.di_key) < VIBEFS_DIRKEY_MIN)
				problem(k, "directory " INO_FMT ": key below "
				    "%llu", INO(dw->w_ino),
				    (unsigned long long)VIBEFS_DIRKEY_MIN);
			dir_entry(&w, vibefs_le64_get(&di.di_key),
			    vibefs_le64_get(&di.di_ent.de_ino),
			    di.di_ent.de_type, p + pos + sizeof(di),
			    di.di_ent.de_namelen);
			pos += sizeof(di) + di.di_ent.de_namelen;
		}
		if (i != count || pos != used)
			problem(k, "directory " INO_FMT ": inline entries do "
			    "not match count %u and size %u", INO(dw->w_ino),
			    count, used);
	} else {
		vibefs_fs_bt_ctx(k->fs, &c, dw->w_ino, VIBEFS_T_DIR);
		v.bv_node = dir_node;
		v.bv_rec = dir_rec;
		v.bv_bad = dir_bad;
		v.bv_arg = &w;
		if (vibefs_bt_walk_iroot(&c, &ino.i_u.root, &v) == ENOMEM)
			k->error = ENOMEM;
	}
	vibefs_os_free(w.gbuf, GROUP_BUF);
	if (vibefs_le32_get(&ino.i_nlink) != 2 + w.nsub) {
		problem(k, "directory " INO_FMT ": nlink %u, expected %u",
		    INO(dw->w_ino), vibefs_le32_get(&ino.i_nlink), 2 + w.nsub);
		emit_fix(k, VIBEFS_FIX_DIRNLINK, dw->w_ino, 2 + w.nsub,
		    vibefs_le16_get(&ino.i_mode), vibefs_le32_get(&ino.i_subvol));
	}
	if (vibefs_le64_get(&ino.i_blocks) != w.nodes)
		problem(k, "directory " INO_FMT ": inode says %llu blocks, "
		    "the tree has %u", INO(dw->w_ino),
		    (unsigned long long)vibefs_le64_get(&ino.i_blocks),
		    w.nodes);
}

/* Files named by directories: their own fields and their data. */
static void
check_file(struct ck *k, const struct used *u)
{
	struct vibefs_inode ino;
	uint16_t type = u->u_mode & VIBEFS_S_IFMT;
	uint64_t blocks = 0;
	int chk;

	if (vibefs_fs_read_inode(k->fs, u->u_ino, &ino, &chk) != 0 ||
	    chk != VIBEFS_CHK_OK)
		return;
	if (vibefs_le64_get(&ino.i_size) > VIBEFS_FILE_SIZE_MAX)
		problem(k, "inode " INO_FMT ": size above the largest file",
		    INO(u->u_ino));
	inode_common(k, &ino, u->u_ino);
	if (vibefs_le32_get(&ino.i_iflags) & VIBEFS_IF_SYSTEM)
		problem(k, "inode " INO_FMT ": has the SYSTEM flag",
		    INO(u->u_ino));
	if ((type == VIBEFS_S_IFREG || type == VIBEFS_S_IFLNK) &&
	    (ino.i_format == VIBEFS_IFMT_EXTENTS ||
	    ino.i_format == VIBEFS_IFMT_EXTTREE))
		blocks = extents(k, &ino, u->u_ino, 0,
		    (u->u_flags & U_ORPHAN) &&
		    u->u_orphan_op == VIBEFS_ORPHAN_TRUNCATE, "file");
	if (blocks != vibefs_le64_get(&ino.i_blocks))
		problem(k, "inode " INO_FMT ": says %llu blocks, uses %llu",
		    INO(u->u_ino), (unsigned long long)vibefs_le64_get(
		    &ino.i_blocks), (unsigned long long)blocks);
}

static void
pass_dirs(struct ck *k)
{
	struct dirwork dw;

	while (k->nwork > 0 && k->error == 0) {
		dw = k->work[--k->nwork];
		check_dir(k, &dw);
	}
}

/*
 * Pass 8: totals.
 */

static void
space_report(struct ck *k, uint32_t r, uint32_t first, uint32_t n,
    int inuse, unsigned *shown)
{
	if (++*shown > 10)
		return;
	/* Only what problem() counts is counted as fixable. */
	k->nfixable++;
	problem(k, "region %u: blocks %u-%u %s", r, first, first + n - 1,
	    inuse ? "marked in use but used by nothing" :
	    "used but marked free");
}

static int
dead_map_block(const struct ck *k, uint32_t r, uint32_t b)
{
	const struct vibefs_rmap_entry *e = &k->fs->fs_rmap[r];
	uint64_t v = vibefs_le64_get(&e->rm_progress);
	uint32_t first = 1 + vibefs_bitmap_blocks(k->fs->fs_full), n, off;

	if (e->rm_state != VIBEFS_REGION_ACTIVE || !vibefs_is_dead_map(v))
		return 0;
	n = vibefs_dead_map_blocks(v);
	off = vibefs_dead_map_off(v);
	return (b >= first && b - first < n) || (b >= off && b - off < n);
}

static void
pass_totals(struct ck *k)
{
	struct vibefs_fs *fs = k->fs;
	struct vibefs_region_img ri;
	const struct vibefs_fs_disk *fd;
	const struct used *u;
	uint32_t r, b, start = 0, size;
	unsigned shown, diff;
	int error, chk, state, cur, run, structural;
	size_t i;
	uint32_t nfree, largest;

	for (i = 0; i < k->nused && k->error == 0; i++) {
		u = &k->used[i];
		if (u->u_flags & U_SYSTEM) {
			if (u->u_refs > 0)
				problem(k, "inode " INO_FMT ": system inode "
				    "named by a directory", INO(u->u_ino));
			continue;
		}
		if ((u->u_flags & U_ORPHAN) && u->u_orphan_op ==
		    VIBEFS_ORPHAN_TRUNCATE && (u->u_mode & VIBEFS_S_IFMT) !=
		    VIBEFS_S_IFREG)
			problem(k, "orphan " INO_FMT ": truncation of a "
			    "file that is not regular", INO(u->u_ino));
		if ((u->u_mode & VIBEFS_S_IFMT) == VIBEFS_S_IFDIR) {
			if (!(u->u_flags & U_VISITED) &&
			    !(u->u_flags & U_ORPHAN))
				problem(k, "directory " INO_FMT ": in use but "
				    "not reachable", INO(u->u_ino));
			else if (u->u_refs != ((u->u_flags & U_SVROOT) ? 0 : 1)
			    && !(u->u_flags & U_ORPHAN))
				problem(k, "directory " INO_FMT ": named by %u "
				    "entries", INO(u->u_ino), u->u_refs);
			continue;
		}
		if (u->u_refs == 0 && !(u->u_flags & U_ORPHAN)) {
			problem(k, "inode " INO_FMT ": in use but not named by "
			    "any directory", INO(u->u_ino));
			emit_fix(k, VIBEFS_FIX_LOST, u->u_ino, 0, u->u_mode,
			    u->u_subvol);
			/* Its blocks are used all the same (the repair keeps them). */
			if (k->opts != NULL && k->opts->co_fix != NULL)
				check_file(k, u);
			continue;
		}
		if ((u->u_flags & U_ORPHAN) && u->u_orphan_op ==
		    VIBEFS_ORPHAN_DELETE && (u->u_nlink != 0 || u->u_refs != 0))
			problem(k, "orphan " INO_FMT ": to be deleted but has "
			    "%u links", INO(u->u_ino), u->u_nlink);
		if (u->u_nlink != u->u_refs) {
			problem(k, "inode " INO_FMT ": nlink %u, named by %u "
			    "entries", INO(u->u_ino), u->u_nlink, u->u_refs);
			emit_fix(k, VIBEFS_FIX_NLINK, u->u_ino, u->u_refs,
			    u->u_mode, u->u_subvol);
		}
		check_file(k, u);
	}

	structural = k->n == k->nfixable;
	/* Bitmap of each region against the blocks the structures use. */
	for (r = 0; r < k->nreg && k->error == 0; r++) {
		if (!k->rok[r])
			continue;
		fd = &fs->fs_disks[vibefs_le32_get(&fs->fs_rmap[r].rm_dev)];
		error = vibefs_region_img_read(&ri, fd->fd_dev, fd->fd_part_off +
		    vibefs_le64_get(&fs->fs_rmap[r].rm_pos) * VIBEFS_META_SIZE,
		    r, fs->fs_full, &fs->fs_meta, &chk);
		/* An allocation that fails is not a region that is clean. */
		if (error == ENOMEM) {
			k->error = error;
			break;
		}
		if (error != 0 || chk != VIBEFS_CHK_OK ||
		    ri.ri_size > vibefs_fs_region_size(fs, r)) {
			if (error == 0)
				vibefs_region_img_free(&ri);
			continue;
		}
		size = ri.ri_size;
		shown = 0;
		run = -1;
		diff = 0;
		for (b = 0; b <= size; b++) {
			if (b < size) {
				state = vibefs_bitmap_test(ri.ri_bm, b);
				cur = k->claimed[r] != NULL &&
				    (k->claimed[r][b / 8] >> (b % 8)) & 1;
				cur = state == cur ? -1 : state;
				/* A map that moved away, not freed yet. */
				if (cur == 1 && dead_map_block(k, r, b))
					cur = -1;
				diff += cur != -1;
			} else
				cur = -1;
			if (cur != run) {
				if (run >= 0)
					space_report(k, r, start, b - start, run,
					    &shown);
				run = cur;
				start = b;
			}
		}
		if (shown > 10)
		{
			k->nfixable++;
			problem(k, "region %u: %u more block ranges wrong", r,
			    shown - 10);
		}
		/*
		 * The bitmap becomes what the structures use, and the counters
		 * of the header what the bitmap and the inode map say; only
		 * when everything else was read without a problem, or what is
		 * marked used for nothing might be used by what was not read.
		 */
		vibefs_region_img_count(&ri, &nfree, &largest);
		if (k->opts != NULL && k->opts->co_fixspace && structural &&
		    (diff != 0 || nfree != k->hfree[r] || largest != k->hlargest[r] ||
		    k->rinodes[r] != k->hinodes[r])) {
			struct vibefs_region_img ni;

			error = vibefs_region_img_init(&ni, r, size, fs->fs_full);
			if (error != 0) {
				k->error = error;
				vibefs_region_img_free(&ri);
				break;
			}
			for (b = 0; b < size; b++)
				if (k->claimed[r] != NULL &&
				    (k->claimed[r][b / 8] >> (b % 8)) & 1)
					vibefs_region_img_mark(&ni, b, 1);
			vibefs_region_img_finish(&ni, &fs->fs_meta,
			    k->rinodes[r], 0);
			/* What the header says besides the counters is kept. */
			ni.ri_hdr->rh_state = ri.ri_hdr->rh_state;
			ni.ri_hdr->rh_type = ri.ri_hdr->rh_type;
			ni.ri_hdr->rh_owner = ri.ri_hdr->rh_owner;
			vibefs_le64_set(&ni.ri_hdr->rh_hdr.h_version,
			    vibefs_le64_get(&ri.ri_hdr->rh_hdr.h_version) + 1);
			vibefs_hdr_seal(ni.ri_hdr, vibefs_meta_crc_seed(&fs->fs_meta));
			error = vibefs_region_img_write(&ni, fd->fd_dev,
			    fd->fd_part_off + vibefs_le64_get(
			    &fs->fs_rmap[r].rm_pos) * VIBEFS_META_SIZE);
			vibefs_region_img_free(&ni);
			if (error != 0) {
				k->error = error;
				vibefs_region_img_free(&ri);
				break;
			}
			k->opts->co_regions_fixed++;
		}
		vibefs_region_img_free(&ri);
	}
}

int
vibefs_check(struct vibefs_fs *fs, vibefs_check_report_t report, void *arg,
    unsigned *nproblems)
{
	return vibefs_check_ex(fs, report, arg, nproblems, NULL);
}

int
vibefs_check_ex(struct vibefs_fs *fs, vibefs_check_report_t report, void *arg,
    unsigned *nproblems, struct vibefs_check_opts *opts)
{
	struct ck k;
	uint32_t r, n = fs->fs_nregions;

	memset(&k, 0, sizeof(k));
	k.fs = fs;
	k.report = report;
	k.arg = arg;
	k.nreg = n;
	k.opts = opts;
	k.rinodes = vibefs_os_alloc(n * sizeof(uint32_t));
	if (k.rinodes != NULL)
		memset(k.rinodes, 0, n * sizeof(uint32_t));
	k.claimed = vibefs_os_alloc(n * sizeof(*k.claimed));
	k.rok = vibefs_os_alloc(n);
	k.hfree = vibefs_os_alloc(n * sizeof(uint32_t));
	k.hinodes = vibefs_os_alloc(n * sizeof(uint32_t));
	k.hlargest = vibefs_os_alloc(n * sizeof(uint32_t));
	k.blk = vibefs_os_alloc(VIBEFS_META_SIZE);
	if (k.claimed == NULL || k.rok == NULL || k.hfree == NULL ||
	    k.hinodes == NULL || k.hlargest == NULL ||
	    k.rinodes == NULL || k.blk == NULL)
		k.error = ENOMEM;

	if (k.error == 0)
		pass_disks(&k);
	if (k.error == 0)
		check_maps(&k);
	if (k.error == 0)
		pass_regions(&k);
	if (k.error == 0)
		pass_inodes(&k);
	if (k.error == 0)
		pass_sysfiles(&k);
	if (k.error == 0)
		pass_crit(&k);
	if (k.error == 0)
		pass_dirs(&k);
	if (k.error == 0)
		pass_totals(&k);

	if (k.claimed != NULL) {
		for (r = 0; r < n; r++)
			if (k.claimed[r] != NULL)
				vibefs_os_free(k.claimed[r],
				    (vibefs_fs_region_size(fs, r) + 7) / 8);
		vibefs_os_free(k.claimed, n * sizeof(*k.claimed));
	}
	if (k.rok != NULL)
		vibefs_os_free(k.rok, n);
	if (k.hfree != NULL)
		vibefs_os_free(k.hfree, n * sizeof(uint32_t));
	if (k.hinodes != NULL)
		vibefs_os_free(k.hinodes, n * sizeof(uint32_t));
	if (k.hlargest != NULL)
		vibefs_os_free(k.hlargest, n * sizeof(uint32_t));
	if (k.rinodes != NULL)
		vibefs_os_free(k.rinodes, n * sizeof(uint32_t));
	if (k.blk != NULL)
		vibefs_os_free(k.blk, VIBEFS_META_SIZE);
	if (k.used != NULL)
		vibefs_os_free(k.used, k.capused * sizeof(*k.used));
	if (k.work != NULL)
		vibefs_os_free(k.work, k.capwork * sizeof(*k.work));
	if (opts != NULL)
		opts->co_structural = k.n - k.nfixable;
	*nproblems = k.n;
	return k.error;
}
