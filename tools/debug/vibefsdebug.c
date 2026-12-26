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
 * vibefsdebug: shows the structures of a Vibe FS file system, read
 * only except for "critical -r", which repairs the copies of the critical
 * metadata of region 0 and must not run on a mounted file system. One
 * command per run; the output is "field: value" lines, and
 * lists have one line per entry with key=value pairs.
 *
 * Exit status: 0 success, 1 check found problems, 2 usage error, I/O
 * error or no readable label.
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vibefs_btree.h"
#include "vibefs_check.h"
#include "vibefs_fsread.h"
#include "vibefs_gpt.h"
#include "vibefs_journal.h"
#include "vibefs_label.h"
#include "vibefs_meta.h"
#include "vibefs_mount.h"
#include "vibefs_region.h"
#include "vibefs_user.h"
#include "vibefs_uuid.h"
#include "vibefs_imap.h"

#define PROG	"vibefsdebug"

#define EX_OK		0
#define EX_PROBLEMS	1
#define EX_FAIL		2

#define BA_FMT		"%u:%u"
#define BA(a)		vibefs_baddr_region(a), vibefs_baddr_block(a)
#define INO_FMT		"%llu"
#define INO(i)		((unsigned long long)(i))

static const char *const commands[] = {
	"summary", "gpt", "label", "regions", "region", "inode", "block",
	"chunks", "subvols", "devices", "heartbeat", "dir", "check", "critical", "journal", NULL
};

static void
usage(void)
{
	fprintf(stderr,
	    "usage: " PROG " [-S sector] image ... [command [args]]\n"
	    "commands:\n"
	    "  summary          file system summary (default)\n"
	    "  gpt              partition tables of each image\n"
	    "  label [-b]       label of each image (-b: the backup)\n"
	    "  regions          region map\n"
	    "  region N         header and bitmap of region N\n"
	    "  inode INO        an inode (INO: region:block.slot or number)\n"
	    "  block ADDR [-x]  a metadata block (ADDR: region:block or\n"
	    "                   number; -x: hex dump)\n"
	    "  chunks N         chunks of the inode file in region N\n"
	    "  subvols          subvolume table\n"
	    "  devices          device table\n"
	    "  heartbeat        heartbeat slots\n"
	    "  dir INO          entries of a directory\n"
	    "  check            check the whole file system\n"
	    "  critical [-r]    the two copies of the critical metadata of\n"
	    "                   region 0 (-r: rewrite the one that lost from\n"
	    "                   the good one; the file system must not be\n"
	    "                   mounted)\n"
	    "  journal [-r]     the journal: size, last transaction, and whether\n"
	    "                   one is committed but not in place (-r: apply\n"
	    "                   it; the file system must not be mounted)\n"
	    "  -S sector        logical sector of the images, 512 or 4096\n"
	    "                   (default 512)\n"
	    "gpt and label take any of the images; the other commands need\n"
	    "all the disks of the file system, in any order.\n");
	exit(EX_FAIL);
}

static void
uuid_text(const vibefs_uuid_t *u, char buf[VIBEFS_UUID_TEXT_LEN + 1])
{
	vibefs_uuid_format(u, buf);
}

static void
pr_uuid(const char *field, const vibefs_uuid_t *u)
{
	char buf[VIBEFS_UUID_TEXT_LEN + 1];

	uuid_text(u, buf);
	printf("%s: %s\n", field, buf);
}

/* A fixed-size text field, up to its first NUL, non-printables as '?'. */
static void
pr_text(const char *field, const uint8_t *s, size_t n)
{
	size_t i;

	printf("%s: \"", field);
	for (i = 0; i < n && s[i] != 0; i++)
		putchar(s[i] >= 0x20 && s[i] < 0x7f && s[i] != '"' ? s[i] :
		    '?');
	printf("\"\n");
}

static void
pr_time(const char *field, const struct vibefs_time *t)
{
	printf("%s: %lld.%09u\n", field, (long long)vibefs_le64_get(&t->t_sec),
	    vibefs_le32_get(&t->t_nsec));
}

static const char *
region_state(unsigned s)
{
	static const char *const names[] = {
		"unused", "active", "draining", "retired"
	};

	return s < 4 ? names[s] : "invalid";
}

static const char *
dev_state(unsigned s)
{
	switch (s) {
	case VIBEFS_DEV_ACTIVE:
		return "active";
	case VIBEFS_DEV_LEAVING:
		return "leaving";
	case VIBEFS_DEV_REMOVED:
		return "removed";
	default:
		return "invalid";
	}
}

static const char *
file_type(unsigned mode)
{
	switch (mode & VIBEFS_S_IFMT) {
	case VIBEFS_S_IFREG:
		return "file";
	case VIBEFS_S_IFDIR:
		return "directory";
	case VIBEFS_S_IFLNK:
		return "symlink";
	case VIBEFS_S_IFCHR:
		return "char device";
	case VIBEFS_S_IFBLK:
		return "block device";
	case VIBEFS_S_IFIFO:
		return "fifo";
	case VIBEFS_S_IFSOCK:
		return "socket";
	case 0:
		return "free";
	default:
		return "invalid";
	}
}

static const char *
data_format(unsigned f)
{
	static const char *const names[] = {
		"none", "inline", "extents", "extent tree", "inline directory",
		"directory tree", "system tree"
	};

	return f < 7 ? names[f] : "invalid";
}

static const char *
magic_name(uint32_t m)
{
	switch (m) {
	case VIBEFS_MAGIC_SB:
		return "superblock";
	case VIBEFS_MAGIC_MEMBERS:
		return "member list";
	case VIBEFS_MAGIC_REGION:
		return "region header";
	case VIBEFS_MAGIC_BITMAP:
		return "bitmap";
	case VIBEFS_MAGIC_BTNODE:
		return "tree node";
	case VIBEFS_MAGIC_SYSFILE:
		return "system file";
	case VIBEFS_MAGIC_INODE:
		return "inode";
	case VIBEFS_MAGIC_HEARTBEAT:
		return "heartbeat";
	case VIBEFS_MAGIC_IMAP:
		return "inode map";
	default:
		return "unknown";
	}
}

/* Parses a number, decimal or 0x hex. */
static int
parse_num(const char *s, uint64_t max, uint64_t *out)
{
	unsigned long long v;
	char *end;

	if (*s == '\0' || *s == '-')
		return EINVAL;
	errno = 0;
	v = strtoull(s, &end, 0);
	if (errno != 0 || *end != '\0' || v > max)
		return EINVAL;
	*out = v;
	return 0;
}

/* region:block, or a raw 64-bit address. */
static int
parse_baddr(const char *s, vibefs_baddr_t *out)
{
	char buf[64], *colon;
	uint64_t r, b;

	if (strlen(s) >= sizeof(buf))
		return EINVAL;
	strcpy(buf, s);
	colon = strchr(buf, ':');
	if (colon == NULL)
		return parse_num(buf, UINT64_MAX, out);
	*colon = '\0';
	if (parse_num(buf, UINT32_MAX, &r) != 0 ||
	    parse_num(colon + 1, UINT32_MAX, &b) != 0)
		return EINVAL;
	*out = vibefs_baddr((uint32_t)r, (uint32_t)b);
	return 0;
}

/* region:block.slot, or a raw 64-bit inode number. */
static int
parse_ino(const char *s, vibefs_ino_t *out)
{
	return parse_num(s, UINT64_MAX, out);
}

static void
hexdump(const void *buf, size_t n)
{
	const uint8_t *p = buf;
	size_t i, j;

	for (i = 0; i < n; i += 16) {
		printf("%04zx:", i);
		for (j = i; j < i + 16; j++)
			printf(" %02x", p[j]);
		printf("  ");
		for (j = i; j < i + 16; j++)
			putchar(p[j] >= 0x20 && p[j] < 0x7f ? p[j] : '.');
		putchar('\n');
	}
}

/*
 * Commands that read one image at a time.
 */

static const char *
gpt_status(int error)
{
	switch (error) {
	case 0:
		return "ok";
	case ENOENT:
		return "missing";
	case EBADMSG:
		return "damaged";
	case ENXIO:
		return "no Vibe FS partition";
	default:
		return "read error";
	}
}

static int
cmd_gpt(struct vibefs_dev *dev)
{
	struct vibefs_gpt_info gi;
	char buf[VIBEFS_UUID_TEXT_LEN + 1];
	int l, error, rc = EX_OK;

	printf("image: %s\n", dev->dv_name);
	printf("sector: %u\n", dev->dv_sector);
	for (l = 0; l < 2; l++) {
		const char *w = l ? "backup" : "primary";

		error = vibefs_gpt_read(dev, dev->dv_sector, l, &gi);
		printf("%s: %s\n", w, gpt_status(error));
		if (error != 0 && error != ENOENT && error != EBADMSG &&
		    error != ENXIO)
			rc = EX_FAIL;
		if (error != 0)
			continue;
		printf("%s.lba_self: %llu\n", w, (unsigned long long)gi.gi_self);
		printf("%s.lba_alt: %llu\n", w, (unsigned long long)gi.gi_alt);
		printf("%s.first_usable: %llu\n", w,
		    (unsigned long long)gi.gi_first_usable);
		printf("%s.last_usable: %llu\n", w,
		    (unsigned long long)gi.gi_last_usable);
		printf("%s.entries_lba: %llu\n", w,
		    (unsigned long long)gi.gi_entries_lba);
		uuid_text(&gi.gi_disk_guid, buf);
		printf("%s.disk_guid: %s\n", w, buf);
		printf("%s.partition: %u\n", w, gi.gi_index + 1);
		uuid_text(&gi.gi_part_guid, buf);
		printf("%s.partition_guid: %s\n", w, buf);
		printf("%s.first_lba: %llu\n", w,
		    (unsigned long long)gi.gi_part_first);
		printf("%s.last_lba: %llu\n", w,
		    (unsigned long long)gi.gi_part_last);
		printf("%s.name: \"%s\"\n", w, gi.gi_name);
	}
	return rc;
}

static void
pr_features(const struct vibefs_sb *sb)
{
	uint64_t c = vibefs_le64_get(&sb->sb_compat);
	uint64_t ro = vibefs_le64_get(&sb->sb_ro_compat);
	uint64_t in = vibefs_le64_get(&sb->sb_incompat);

	printf("compat: %#llx%s\n", (unsigned long long)c,
	    (c & VIBEFS_COMPAT_MULTIHOST) ? " (multihost)" : "");
	printf("ro_compat: %#llx%s%s\n", (unsigned long long)ro,
	    (ro & VIBEFS_RO_COMPAT_SUBVOL) ? " (subvol)" : "",
	    (ro & VIBEFS_RO_COMPAT_XATTR) ? " (xattr)" : "");
	printf("incompat: %#llx%s%s%s\n", (unsigned long long)in,
	    (in & VIBEFS_INCOMPAT_LOG) ? " (log)" : "",
	    (in & VIBEFS_INCOMPAT_RECOVER) ? " (recover)" : "",
	    (in & VIBEFS_INCOMPAT_CLUSTER) ? " (cluster)" : "");
}

static void
pr_sb(const struct vibefs_sb *sb)
{
	uint32_t st = vibefs_le32_get(&sb->sb_state);

	printf("generation: %llu\n",
	    (unsigned long long)vibefs_le64_get(&sb->sb_hdr.h_version));
	printf("format: %u\n", vibefs_le32_get(&sb->sb_format));
	pr_text("name", sb->sb_name, sizeof(sb->sb_name));
	pr_uuid("fs_uuid", &sb->sb_fs_uuid);
	pr_uuid("meta_uuid", &sb->sb_hdr.h_fs_id);
	pr_time("ctime", &sb->sb_ctime.t_time);
	printf("meta_shift: %u\n", sb->sb_meta_shift);
	printf("data_shift: %u\n", sb->sb_data_shift);
	printf("region_shift: %u\n", sb->sb_region_shift);
	printf("inode_shift: %u\n", sb->sb_inode_shift);
	pr_features(sb);
	printf("state: %s\n", st == VIBEFS_SB_CLEAN ? "clean" :
	    st == VIBEFS_SB_DIRTY ? "dirty" : "invalid");
	printf("ndisks: %u\n", vibefs_le32_get(&sb->sb_ndisks));
	printf("nregions: %u\n", vibefs_le32_get(&sb->sb_nregions));
	printf("inode_gen: %llu\n",
	    (unsigned long long)vibefs_le64_get(&sb->sb_inode_gen));
	printf("mount_count: %u\n", vibefs_le32_get(&sb->sb_mount_count));
	pr_time("mount_time", &sb->sb_mount_time.t_time);
	pr_time("write_time", &sb->sb_write_time.t_time);
#define ROOT(f, n) printf(n ": " INO_FMT "\n", INO(vibefs_le64_get(&sb->f)))
	ROOT(sb_region_map, "root.region_map");
	ROOT(sb_free_summary, "root.free_summary");
	ROOT(sb_devices, "root.devices");
	ROOT(sb_subvols, "root.subvols");
	ROOT(sb_orphans, "root.orphans");
	ROOT(sb_logs, "root.logs");
	ROOT(sb_nodes, "root.nodes");
	ROOT(sb_heartbeat, "root.heartbeat");
#undef ROOT
	printf("freeze_id: %llu\n",
	    (unsigned long long)vibefs_le64_get(&sb->sb_freeze_id));
	pr_uuid("dev_uuid", &sb->sb_dev_uuid);
	printf("dev_index: %u\n", vibefs_le32_get(&sb->sb_dev_index));
	printf("dev_sector: %u\n", vibefs_le32_get(&sb->sb_dev_sector));
	printf("dev_size: %llu\n",
	    (unsigned long long)vibefs_le64_get(&sb->sb_dev_size));
	printf("region0_dev: %u\n", vibefs_le32_get(&sb->sb_region0_dev));
	printf("region0_pos: %llu\n",
	    (unsigned long long)vibefs_le64_get(&sb->sb_region0_pos));
	printf("crit_dev: %u\n", vibefs_le32_get(&sb->sb_crit_dev));
	printf("crit_pos: %llu\n",
	    (unsigned long long)vibefs_le64_get(&sb->sb_crit_pos));
	printf("crit_blocks: %u\n", vibefs_le32_get(&sb->sb_crit_blocks));
	pr_uuid("last_host", &sb->sb_last_host);
	pr_text("last_hostname", sb->sb_last_hostname,
	    sizeof(sb->sb_last_hostname));
}

static int
cmd_label(struct vibefs_dev *dev, int backup)
{
	struct vibefs_fs_disk fd;
	struct vibefs_sb *sb;
	struct vibefs_member *mem;
	uint64_t pos;
	uint32_t nm, nm2, i;
	int error, chk, rc = EX_FAIL;
	char buf[VIBEFS_UUID_TEXT_LEN + 1];

	sb = malloc(sizeof(*sb));
	mem = malloc(VIBEFS_MEMBERS_MAX * sizeof(*mem));
	if (sb == NULL || mem == NULL) {
		fprintf(stderr, PROG ": out of memory\n");
		goto out;
	}
	error = vibefs_fs_probe_dev(dev, &fd, NULL, &nm);
	if (error != 0 && error != ENOENT) {
		fprintf(stderr, PROG ": %s: %s\n", dev->dv_name,
		    strerror(error));
		goto out;
	}
	pos = backup ? vibefs_label_backup_pos(fd.fd_part_blocks) :
	    VIBEFS_LABEL_PRIMARY;
	printf("image: %s\n", dev->dv_name);
	printf("partition: %s\n", fd.fd_gpt ? "gpt" : "none (no GPT)");
	printf("partition_offset: %llu\n", (unsigned long long)fd.fd_part_off);
	printf("partition_blocks: %llu\n",
	    (unsigned long long)fd.fd_part_blocks);
	printf("label: %s\n", backup ? "backup" : "primary");
	printf("position: %llu\n", (unsigned long long)pos);
	error = vibefs_label_read(dev, fd.fd_part_off, pos, sb, mem, &nm,
	    &chk);
	if (error != 0) {
		fprintf(stderr, PROG ": %s: label: %s\n", dev->dv_name,
		    strerror(error));
		goto out;
	}
	printf("check: %s\n", vibefs_chk_str(chk));
	if (chk == VIBEFS_CHK_MAGIC)
		goto out;
	pr_sb(sb);
	nm2 = nm < VIBEFS_MEMBERS_MAX ? nm : VIBEFS_MEMBERS_MAX;
	printf("members: %u\n", nm);
	for (i = 0; i < nm2 && chk == VIBEFS_CHK_OK; i++) {
		uuid_text(&mem[i].m_dev_uuid, buf);
		printf("member: index=%u uuid=%s state=%s size=%llu\n",
		    vibefs_le32_get(&mem[i].m_index), buf,
		    dev_state(vibefs_le32_get(&mem[i].m_state)),
		    (unsigned long long)vibefs_le64_get(&mem[i].m_size));
	}
	rc = chk == VIBEFS_CHK_OK ? EX_OK : EX_FAIL;
out:
	free(mem);
	free(sb);
	return rc;
}

/*
 * Commands that need the whole file system.
 */

static int
cmd_summary(struct vibefs_fs *fs)
{
	const struct vibefs_sb *sb = &fs->fs_sb;
	struct vibefs_region_img ri;
	const struct vibefs_fs_disk *fd;
	uint64_t total = 0, freeb = 0;
	uint32_t r, i, nact = 0;
	int error, chk, bad = 0;
	char buf[VIBEFS_UUID_TEXT_LEN + 1];

	pr_text("name", sb->sb_name, sizeof(sb->sb_name));
	pr_uuid("fs_uuid", &sb->sb_fs_uuid);
	pr_uuid("meta_uuid", &fs->fs_meta);
	printf("format: %u\n", vibefs_le32_get(&sb->sb_format));
	printf("generation: %llu\n",
	    (unsigned long long)vibefs_le64_get(&sb->sb_hdr.h_version));
	printf("state: %s\n", vibefs_le32_get(&sb->sb_state) ==
	    VIBEFS_SB_CLEAN ? "clean" : "dirty");
	printf("data_block: %u\n", fs->fs_dpb * VIBEFS_META_SIZE);
	printf("region_blocks: %u\n", fs->fs_full);
	pr_features(sb);
	printf("disks: %u\n", fs->fs_ndisks);
	for (i = 0; i < fs->fs_ndisks; i++) {
		uuid_text(&fs->fs_members[i].m_dev_uuid, buf);
		printf("disk: index=%u uuid=%s image=%s size=%llu\n", i, buf,
		    fs->fs_disks[i].fd_dev != NULL ?
		    fs->fs_disks[i].fd_dev->dv_name :
		    vibefs_le32_get(&fs->fs_members[i].m_state) ==
		    VIBEFS_DEV_REMOVED ? "(removed)" : "(missing)",
		    (unsigned long long)
		    vibefs_le64_get(&fs->fs_members[i].m_size));
	}
	for (r = 0; r < fs->fs_nregions; r++) {
		const struct vibefs_rmap_entry *e = &fs->fs_rmap[r];

		if (e->rm_state != VIBEFS_REGION_ACTIVE &&
		    e->rm_state != VIBEFS_REGION_DRAINING)
			continue;
		if (vibefs_le32_get(&e->rm_dev) >= fs->fs_ndisks) {
			bad++;
			continue;
		}
		nact++;
		total += vibefs_le32_get(&e->rm_size);
		fd = &fs->fs_disks[vibefs_le32_get(&e->rm_dev)];
		error = vibefs_region_img_read(&ri, fd->fd_dev, fd->fd_part_off +
		    vibefs_le64_get(&e->rm_pos) * VIBEFS_META_SIZE, r,
		    fs->fs_full, &fs->fs_meta, &chk);
		if (error == ENOMEM) {
			fprintf(stderr, PROG ": out of memory\n");
			return EX_FAIL;
		}
		if (error != 0) {
			bad++;
			continue;
		}
		if (chk == VIBEFS_CHK_OK)
			freeb += vibefs_le32_get(&ri.ri_hdr->rh_free_blocks);
		else
			bad++;
		vibefs_region_img_free(&ri);
	}
	printf("regions: %u\n", fs->fs_nregions);
	printf("regions_in_use: %u\n", nact);
	printf("total_blocks: %llu\n", (unsigned long long)total);
	printf("free_blocks: %llu\n", (unsigned long long)freeb);
	printf("unreadable_regions: %u\n", bad);
	printf("root.subvols: " INO_FMT "\n",
	    INO(vibefs_le64_get(&sb->sb_subvols)));
	return EX_OK;
}

static int
cmd_regions(struct vibefs_fs *fs)
{
	struct vibefs_region_img ri;
	const struct vibefs_fs_disk *fd;
	uint32_t r, dev;
	int error, chk;

	printf("regions: %u\n", fs->fs_nregions);
	for (r = 0; r < fs->fs_nregions; r++) {
		const struct vibefs_rmap_entry *e = &fs->fs_rmap[r];

		dev = vibefs_le32_get(&e->rm_dev);
		printf("region: n=%u state=%s disk=%u pos=%llu size=%u", r,
		    region_state(e->rm_state), dev,
		    (unsigned long long)vibefs_le64_get(&e->rm_pos),
		    vibefs_le32_get(&e->rm_size));
		if (e->rm_state == VIBEFS_REGION_UNUSED ||
		    e->rm_state == VIBEFS_REGION_RETIRED ||
		    e->rm_state > VIBEFS_REGION_RETIRED ||
		    dev >= fs->fs_ndisks) {
			putchar('\n');
			continue;
		}
		fd = &fs->fs_disks[dev];
		error = vibefs_region_img_read(&ri, fd->fd_dev, fd->fd_part_off +
		    vibefs_le64_get(&e->rm_pos) * VIBEFS_META_SIZE, r,
		    fs->fs_full, &fs->fs_meta, &chk);
		if (error == ENOMEM) {
			fprintf(stderr, PROG ": out of memory\n");
			return EX_FAIL;
		}
		if (error != 0) {
			printf(" header=unreadable\n");
			continue;
		}
		if (chk != VIBEFS_CHK_OK)
			printf(" header=%s\n", vibefs_chk_str(chk));
		else
			printf(" free=%u free_inodes=%u largest=%u\n",
			    vibefs_le32_get(&ri.ri_hdr->rh_free_blocks),
			    vibefs_le32_get(&ri.ri_hdr->rh_free_inodes),
			    vibefs_le32_get(&ri.ri_hdr->rh_largest_free));
		vibefs_region_img_free(&ri);
	}
	return EX_OK;
}

static int
cmd_region(struct vibefs_fs *fs, uint32_t r)
{
	struct vibefs_region_img ri;
	const struct vibefs_rmap_entry *e;
	const struct vibefs_region_hdr *rh;
	const struct vibefs_fs_disk *fd;
	uint32_t b, start = 0, dev;
	int chk, used, run = -1;

	if (r >= fs->fs_nregions) {
		fprintf(stderr, PROG ": region %u: the file system has %u\n",
		    r, fs->fs_nregions);
		return EX_FAIL;
	}
	e = &fs->fs_rmap[r];
	dev = vibefs_le32_get(&e->rm_dev);
	printf("region: %u\n", r);
	printf("map.state: %s\n", region_state(e->rm_state));
	printf("map.disk: %u\n", dev);
	printf("map.pos: %llu\n", (unsigned long long)vibefs_le64_get(
	    &e->rm_pos));
	printf("map.size: %u\n", vibefs_le32_get(&e->rm_size));
	printf("map.progress: %llu\n",
	    (unsigned long long)vibefs_le64_get(&e->rm_progress));
	if (e->rm_state == VIBEFS_REGION_UNUSED ||
	    e->rm_state == VIBEFS_REGION_RETIRED || dev >= fs->fs_ndisks ||
	    fs->fs_disks[dev].fd_dev == NULL)
		return EX_OK;
	fd = &fs->fs_disks[dev];
	if (vibefs_region_img_read(&ri, fd->fd_dev, fd->fd_part_off +
	    vibefs_le64_get(&e->rm_pos) * VIBEFS_META_SIZE, r, fs->fs_full,
	    &fs->fs_meta, &chk) != 0) {
		fprintf(stderr, PROG ": region %u: read error\n", r);
		return EX_FAIL;
	}
	printf("check: %s\n", vibefs_chk_str(chk));
	if (chk != VIBEFS_CHK_OK)
		return EX_FAIL;		/* ri was freed */
	rh = ri.ri_hdr;
	printf("header.size: %u\n", vibefs_le32_get(&rh->rh_size));
	printf("header.state: %s\n", region_state(rh->rh_state));
	printf("header.bitmap_blocks: %u\n",
	    vibefs_le32_get(&rh->rh_bitmap_blocks));
	printf("header.free_blocks: %u\n",
	    vibefs_le32_get(&rh->rh_free_blocks));
	printf("header.free_inodes: %u\n",
	    vibefs_le32_get(&rh->rh_free_inodes));
	printf("header.largest_free: %u\n",
	    vibefs_le32_get(&rh->rh_largest_free));
	/* Used blocks as ranges. */
	for (b = 0; b <= ri.ri_size; b++) {
		used = b < ri.ri_size ? vibefs_bitmap_test(ri.ri_bm, b) : -1;
		if (used == run)
			continue;
		if (run == 1)
			printf("used: first=%u count=%u\n", start, b - start);
		run = used;
		start = b;
	}
	vibefs_region_img_free(&ri);
	return EX_OK;
}

static void
pr_extent(const char *field, const struct vibefs_extent *e)
{
	vibefs_baddr_t a = vibefs_le64_get(&e->e_addr);

	printf("%s: off=%llu addr=" BA_FMT " len=%u flags=%#x\n", field,
	    (unsigned long long)vibefs_le64_get(&e->e_off), BA(a),
	    vibefs_le32_get(&e->e_len), vibefs_le32_get(&e->e_flags));
}

static void
pr_dirent(uint64_t key, vibefs_ino_t ino, unsigned type,
    const uint8_t *name, unsigned len)
{
	unsigned i;

	printf("entry: key=%#llx ino=" INO_FMT " type=%u name=\"",
	    (unsigned long long)key, INO(ino), type);
	for (i = 0; i < len; i++)
		if (name[i] >= 0x20 && name[i] < 0x7f && name[i] != '"' &&
		    name[i] != '\\')
			putchar(name[i]);
		else
			printf("\\x%02x", name[i]);
	printf("\"\n");
}

static int
cmd_inode(struct vibefs_fs *fs, vibefs_ino_t num)
{
	struct vibefs_inode ino;
	unsigned i, n, mode;
	int error, chk;

	error = vibefs_fs_read_inode(fs, num, &ino, &chk);
	if (error != 0) {
		fprintf(stderr, PROG ": inode " INO_FMT ": %s\n", INO(num),
		    error == EINVAL ? "outside the file system" :
		    strerror(error));
		return EX_FAIL;
	}
	mode = vibefs_le16_get(&ino.i_mode);
	printf("inode: " INO_FMT "\n", INO(num));
	printf("number: %llu\n", (unsigned long long)num);
	printf("check: %s\n", vibefs_chk_str(chk));
	printf("version: %llu\n",
	    (unsigned long long)vibefs_le64_get(&ino.i_version));
	printf("gen: %llu\n", (unsigned long long)vibefs_le64_get(&ino.i_gen));
	printf("subvol: %u\n", vibefs_le32_get(&ino.i_subvol));
	printf("mode: %06o\n", mode);
	printf("type: %s\n", file_type(mode));
	printf("format: %u (%s)\n", ino.i_format, data_format(ino.i_format));
	printf("flags: %#x\n", vibefs_le32_get(&ino.i_flags));
	printf("iflags: %#x\n", vibefs_le32_get(&ino.i_iflags));
	printf("uid: %u\n", vibefs_le32_get(&ino.i_uid));
	printf("gid: %u\n", vibefs_le32_get(&ino.i_gid));
	printf("nlink: %u\n", vibefs_le32_get(&ino.i_nlink));
	printf("size: %llu\n", (unsigned long long)vibefs_le64_get(
	    &ino.i_size));
	printf("blocks: %llu\n", (unsigned long long)vibefs_le64_get(
	    &ino.i_blocks));
	pr_time("atime", &ino.i_atime);
	pr_time("mtime", &ino.i_mtime);
	pr_time("ctime", &ino.i_ctime);
	pr_time("btime", &ino.i_btime);
	printf("rdev: %u,%u\n", vibefs_le32_get(&ino.i_rdev_major),
	    vibefs_le32_get(&ino.i_rdev_minor));
	printf("parent: " INO_FMT "\n", INO(vibefs_le64_get(&ino.i_parent)));
	if (chk != VIBEFS_CHK_OK)
		return EX_FAIL;

	switch (ino.i_format) {
	case VIBEFS_IFMT_EXTENTS:
		n = vibefs_le16_get(&ino.i_u.ext.ie_count);
		printf("extents: %u\n", n);
		for (i = 0; i < n && i < VIBEFS_INO_EXTENTS_MAX; i++)
			pr_extent("extent", &ino.i_u.ext.ie_ext[i]);
		break;
	case VIBEFS_IFMT_EXTTREE:
	case VIBEFS_IFMT_DIRTREE:
	case VIBEFS_IFMT_SYSTREE:
		n = vibefs_le16_get(&ino.i_u.root.ir_count);
		printf("tree.level: %u\n", vibefs_le16_get(
		    &ino.i_u.root.ir_level));
		printf("tree.count: %u\n", n);
		for (i = 0; i < n && i < VIBEFS_INO_ROOT_PTRS; i++)
			printf("pointer: key=%#llx child=" BA_FMT "\n",
			    (unsigned long long)vibefs_le64_get(
			    &ino.i_u.root.ir_ptrs[i].p_key),
			    BA(vibefs_le64_get(
			    &ino.i_u.root.ir_ptrs[i].p_child)));
		break;
	case VIBEFS_IFMT_DIRINLINE:
		printf("dir.count: %u\n", vibefs_le16_get(&ino.i_u.dir.id_count));
		printf("dir.used: %u\n", vibefs_le16_get(&ino.i_u.dir.id_used));
		break;
	case VIBEFS_IFMT_INLINE:
		n = (unsigned)vibefs_le64_get(&ino.i_size);
		if (n > VIBEFS_INODE_DATA_SIZE)
			n = VIBEFS_INODE_DATA_SIZE;
		printf("inline: %u bytes\n", n);
		hexdump(ino.i_u.raw, (n + 15) & ~15u);
		break;
	default:
		break;
	}
	return EX_OK;
}

static vibefs_ino_t
block_first_ino(const struct vibefs_fs *fs, vibefs_baddr_t addr)
{
	const struct vibefs_ichunk *ch;
	uint64_t c, n = vibefs_imap_nchunks(&fs->fs_imap);

	for (c = 0; c < n; c++) {
		ch = vibefs_imap_chunk(&fs->fs_imap, c);
		if (ch->ic_addr != 0 && addr >= ch->ic_addr &&
		    addr - ch->ic_addr < VIBEFS_ICHUNK_BLOCKS)
			return c * VIBEFS_ICHUNK_INODES + (addr -
			    ch->ic_addr) * VIBEFS_INODES_PER_BLOCK;
	}
	return 0;
}

static int
cmd_block(struct vibefs_fs *fs, vibefs_baddr_t addr, int hex)
{
	uint8_t *buf;
	const struct vibefs_hdr *h;
	struct vibefs_bt_ctx c;
	uint32_t magic;
	unsigned i, n;
	int error, chk, rc = EX_OK;

	buf = malloc(VIBEFS_META_SIZE);
	if (buf == NULL) {
		fprintf(stderr, PROG ": out of memory\n");
		return EX_FAIL;
	}
	error = vibefs_fs_read(fs, addr, buf);
	if (error != 0) {
		fprintf(stderr, PROG ": block " BA_FMT ": %s\n", BA(addr),
		    error == EINVAL ? "outside the file system" :
		    error == ENXIO ? "on a missing disk" : strerror(error));
		free(buf);
		return EX_FAIL;
	}
	h = (const struct vibefs_hdr *)buf;
	magic = vibefs_le32_get(&h->h_magic);
	printf("block: " BA_FMT "\n", BA(addr));
	printf("kind: %s\n", magic_name(magic));
	if (magic == VIBEFS_MAGIC_INODE) {
		/* The inode file says which numbers this block holds. */
		vibefs_ino_t first = block_first_ino(fs, addr);

		for (i = 0; i < VIBEFS_INODES_PER_BLOCK; i++) {
			const struct vibefs_inode *ino = (const void *)(buf +
			    i * VIBEFS_INODE_SIZE);
			vibefs_ino_t num = first + i;

			chk = vibefs_inode_check(ino, fs->fs_seed, num);
			printf("inode: slot=%u check=%s mode=%06o\n", i,
			    vibefs_chk_str(chk), vibefs_le16_get(&ino->i_mode));
			if (chk != VIBEFS_CHK_OK)
				rc = EX_FAIL;
		}
	} else if (magic != VIBEFS_MAGIC_SB && magic != VIBEFS_MAGIC_MEMBERS &&
	    strcmp(magic_name(magic), "unknown") != 0) {
		chk = vibefs_hdr_check(buf, fs->fs_seed, magic, addr,
		    &fs->fs_meta);
		printf("check: %s\n", vibefs_chk_str(chk));
		if (chk != VIBEFS_CHK_OK)
			rc = EX_FAIL;
		printf("self: " BA_FMT "\n", BA(vibefs_le64_get(&h->h_self)));
		printf("version: %llu\n",
		    (unsigned long long)vibefs_le64_get(&h->h_version));
		printf("owner: %#llx\n",
		    (unsigned long long)vibefs_le64_get(&h->h_owner));
		printf("type: %u\n", vibefs_le16_get(&h->h_type));
		printf("level: %u\n", vibefs_le16_get(&h->h_level));
		if (magic == VIBEFS_MAGIC_BTNODE) {
			const struct vibefs_bt_node *bn = (const void *)buf;
			const char *why = "";
			int level = vibefs_le16_get(&h->h_level);

			memset(&c, 0, sizeof(c));
			vibefs_fs_bt_ctx(fs, &c, vibefs_le64_get(&h->h_owner),
			    vibefs_le16_get(&h->h_type));
			chk = vibefs_bt_node_check(bn, &c, addr, -1, &why);
			printf("node_check: %s%s%s\n", vibefs_chk_str(chk),
			    chk != VIBEFS_CHK_OK ? ": " : "",
			    chk != VIBEFS_CHK_OK ? why : "");
			if (chk != VIBEFS_CHK_OK)
				rc = EX_FAIL;
			n = vibefs_le16_get(&((const struct vibefs_hdr_btree *)
			    h->h_specific)->hn_nitems);
			printf("items: %u\n", n);
			for (i = 0; chk == VIBEFS_CHK_OK && i < n; i++) {
				if (level > 0)
					printf("pointer: key=%#llx child="
					    BA_FMT "\n", (unsigned long long)
					    vibefs_le64_get(&bn->bt_u.ptrs[i].
					    p_key), BA(vibefs_le64_get(
					    &bn->bt_u.ptrs[i].p_child)));
				else
					printf("item: key=%#llx off=%u "
					    "size=%u\n", (unsigned long long)
					    vibefs_le64_get(&bn->bt_u.items[i].
					    it_key), vibefs_le16_get(
					    &bn->bt_u.items[i].it_off),
					    vibefs_le16_get(&bn->bt_u.items[i].
					    it_size));
			}
		} else if (magic == VIBEFS_MAGIC_SYSFILE) {
			const struct vibefs_hdr_sysfile *hs =
			    (const void *)h->h_specific;

			printf("first: %u\n", vibefs_le32_get(&hs->hs_first));
			printf("entsize: %u\n", vibefs_le16_get(&hs->hs_entsize));
			printf("perblock: %u\n",
			    vibefs_le16_get(&hs->hs_perblock));
		} else if (magic == VIBEFS_MAGIC_BITMAP) {
			const struct vibefs_hdr_bitmap *hb =
			    (const void *)h->h_specific;

			printf("first: %u\n", vibefs_le32_get(&hb->hb_first));
		} else if (magic == VIBEFS_MAGIC_IMAP) {
			const struct vibefs_imap_block *ib = (const void *)buf;

			for (i = 0; i < VIBEFS_IMAP_PER_BLOCK; i++) {
				const struct vibefs_imap_ent *e = &ib->ib_ent[i];

				if (vibefs_le64_get(&e->ie_addr) == 0)
					continue;
				printf("entry: n=%u addr=" BA_FMT
				    " free_mask=%#018llx epoch=%u\n", i,
				    BA(vibefs_le64_get(&e->ie_addr)),
				    (unsigned long long)vibefs_le64_get(
				    &e->ie_free), vibefs_le32_get(&e->ie_epoch));
			}
		}
	}
	if (hex)
		hexdump(buf, VIBEFS_META_SIZE);
	free(buf);
	return rc;
}

/* Tree walks that print. */
struct prw {
	struct vibefs_fs *fs;
	int		bad;
	unsigned	count;
	uint32_t	region;
};

static int
pr_bad(void *arg, vibefs_baddr_t addr, int chk, const char *why)
{
	struct prw *w = arg;

	(void)chk;
	w->bad++;
	printf("bad_node: addr=" BA_FMT " why=\"%s\"\n", BA(addr), why);
	return 0;
}

static int
cmd_chunks(struct vibefs_fs *fs, uint32_t r)
{
	const struct vibefs_ichunk *ch;
	uint64_t c, n = vibefs_imap_nchunks(&fs->fs_imap), m;
	unsigned count = 0, nfree;

	if (r >= fs->fs_nregions) {
		fprintf(stderr, PROG ": region %u: the file system has %u\n",
		    r, fs->fs_nregions);
		return EX_FAIL;
	}
	printf("region: %u\n", r);
	for (c = 0; c < n; c++) {
		ch = vibefs_imap_chunk(&fs->fs_imap, c);
		if (ch->ic_addr == 0 || vibefs_baddr_region(ch->ic_addr) != r)
			continue;
		nfree = 0;
		for (m = ch->ic_free; m != 0; m &= m - 1)
			nfree++;
		printf("chunk: number=%llu block=%u first=%llu free=%u "
		    "free_mask=%#018llx epoch=%u\n", (unsigned long long)c,
		    vibefs_baddr_block(ch->ic_addr),
		    (unsigned long long)(c * VIBEFS_ICHUNK_INODES), nfree,
		    (unsigned long long)ch->ic_free, ch->ic_epoch);
		count++;
	}
	printf("chunks: %u\n", count);
	if (fs->fs_imap_lost != 0)
		printf("map_blocks_lost: %u\n", fs->fs_imap_lost);
	return fs->fs_imap_lost != 0 ? EX_FAIL : EX_OK;
}

/* Reads a system file inode from a superblock root. */
static int
sys_inode(struct vibefs_fs *fs, const vibefs_le64_t *root, const char *what,
    struct vibefs_inode *ino, vibefs_ino_t *num)
{
	int error, chk;

	*num = vibefs_le64_get(root);
	error = vibefs_fs_read_inode(fs, *num, ino, &chk);
	if (error != 0 || chk != VIBEFS_CHK_OK) {
		fprintf(stderr, PROG ": %s: inode " INO_FMT ": %s\n", what,
		    INO(*num), error != 0 ? strerror(error) :
		    vibefs_chk_str(chk));
		return EX_FAIL;
	}
	return EX_OK;
}

static int
sv_rec(void *arg, uint64_t key, const uint8_t *rec, unsigned size)
{
	struct prw *w = arg;
	struct vibefs_subvol_rec sv;
	unsigned i, nl;

	if (size < sizeof(sv)) {
		printf("bad_record: key=%llu size=%u\n",
		    (unsigned long long)key, size);
		w->bad++;
		return 0;
	}
	memcpy(&sv, rec, sizeof(sv));
	nl = sv.sv_namelen;
	if (sizeof(sv) + nl > size)
		nl = size - (unsigned)sizeof(sv);
	printf("subvol: id=%llu root=" INO_FMT " state=%u kind=%u "
	    "used_blocks=%llu used_inodes=%llu name=\"",
	    (unsigned long long)key, INO(vibefs_le64_get(&sv.sv_root)),
	    sv.sv_state, sv.sv_kind,
	    (unsigned long long)vibefs_le64_get(&sv.sv_used_blocks),
	    (unsigned long long)vibefs_le64_get(&sv.sv_used_inodes));
	for (i = 0; i < nl; i++) {
		uint8_t ch = rec[sizeof(sv) + i];

		putchar(ch >= 0x20 && ch < 0x7f && ch != '"' ? ch : '?');
	}
	printf("\"\n");
	w->count++;
	return 0;
}

static int
cmd_subvols(struct vibefs_fs *fs)
{
	struct vibefs_inode ino;
	struct vibefs_bt_ctx c;
	struct vibefs_bt_visit v;
	struct prw w;
	vibefs_ino_t num;
	int error;

	if (sys_inode(fs, &fs->fs_sb.sb_subvols, "subvolume table", &ino,
	    &num) != EX_OK)
		return EX_FAIL;
	if (ino.i_format != VIBEFS_IFMT_SYSTREE) {
		fprintf(stderr, PROG ": subvolume table: format %u\n",
		    ino.i_format);
		return EX_FAIL;
	}
	memset(&w, 0, sizeof(w));
	w.fs = fs;
	vibefs_fs_bt_ctx(fs, &c, num, VIBEFS_T_SUBVOLS);
	memset(&v, 0, sizeof(v));
	v.bv_rec = sv_rec;
	v.bv_bad = pr_bad;
	v.bv_arg = &w;
	printf("inode: " INO_FMT "\n", INO(num));
	error = vibefs_bt_walk_iroot(&c, &ino.i_u.root, &v);
	if (error != 0) {
		fprintf(stderr, PROG ": %s\n", strerror(error));
		return EX_FAIL;
	}
	printf("subvols: %u\n", w.count);
	return w.bad ? EX_FAIL : EX_OK;
}

/* Calls fn for every block of a vector system file. */
static int
sys_blocks(struct vibefs_fs *fs, const vibefs_le64_t *root, const char *what,
    uint32_t magic, int (*fn)(struct vibefs_fs *, const uint8_t *, uint64_t,
    void *), void *arg)
{
	struct vibefs_inode ino;
	vibefs_ino_t num;
	vibefs_baddr_t addr;
	uint64_t i, n;
	uint8_t *buf;
	int error, chk, rc = EX_OK;

	if (sys_inode(fs, root, what, &ino, &num) != EX_OK)
		return EX_FAIL;
	buf = malloc(VIBEFS_META_SIZE);
	if (buf == NULL) {
		fprintf(stderr, PROG ": out of memory\n");
		return EX_FAIL;
	}
	n = vibefs_le64_get(&ino.i_size) / VIBEFS_META_SIZE;
	printf("inode: " INO_FMT "\n", INO(num));
	printf("blocks: %llu\n", (unsigned long long)n);
	for (i = 0; i < n; i++) {
		error = vibefs_fs_bmap(fs, &ino, i, &addr, NULL);
		if (error == 0)
			error = vibefs_fs_read(fs, addr, buf);
		if (error != 0) {
			printf("bad_block: n=%llu error=\"%s\"\n",
			    (unsigned long long)i, strerror(error));
			rc = EX_FAIL;
			continue;
		}
		chk = vibefs_hdr_check(buf, fs->fs_seed, magic, addr,
		    &fs->fs_meta);
		if (chk != VIBEFS_CHK_OK) {
			printf("bad_block: n=%llu addr=" BA_FMT " check=%s\n",
			    (unsigned long long)i, BA(addr),
			    vibefs_chk_str(chk));
			rc = EX_FAIL;
			continue;
		}
		if (fn(fs, buf, i, arg) != 0)
			rc = EX_FAIL;
	}
	free(buf);
	return rc;
}

static int
dev_block(struct vibefs_fs *fs, const uint8_t *buf, uint64_t bn, void *arg)
{
	const struct vibefs_sysfile_block *b = (const void *)buf;
	const struct vibefs_hdr_sysfile *hs = (const void *)
	    b->sf_hdr.h_specific;
	uint32_t i, n, first = vibefs_le32_get(&hs->hs_first);
	char ubuf[VIBEFS_UUID_TEXT_LEN + 1];

	(void)arg;
	(void)bn;
	n = VIBEFS_DEVS_PER_BLOCK;
	for (i = 0; i < n && first + i < fs->fs_ndisks; i++) {
		const struct vibefs_dev_entry *e = &b->sf_u.dev[i];

		uuid_text(&e->d_dev_uuid, ubuf);
		printf("device: index=%u uuid=%s state=%s size=%llu "
		    "sector=%u\n", vibefs_le32_get(&e->d_index), ubuf,
		    dev_state(e->d_state),
		    (unsigned long long)vibefs_le64_get(&e->d_size),
		    vibefs_le32_get(&e->d_sector));
	}
	return 0;
}

static int
cmd_devices(struct vibefs_fs *fs)
{
	return sys_blocks(fs, &fs->fs_sb.sb_devices, "device table",
	    VIBEFS_MAGIC_SYSFILE, dev_block, NULL);
}

static int
hb_block(struct vibefs_fs *fs, const uint8_t *buf, uint64_t bn, void *arg)
{
	const struct vibefs_hb_slot *hb = (const void *)buf;
	char ubuf[VIBEFS_UUID_TEXT_LEN + 1];
	size_t i;

	(void)fs;
	(void)arg;
	uuid_text(&hb->hb_node, ubuf);
	printf("slot: n=%llu counter=%llu time=%lld.%09u node=%s state=%u "
	    "hostname=\"", (unsigned long long)bn,
	    (unsigned long long)vibefs_le64_get(&hb->hb_counter),
	    (long long)vibefs_le64_get(&hb->hb_time.t_time.t_sec),
	    vibefs_le32_get(&hb->hb_time.t_time.t_nsec), ubuf,
	    vibefs_le16_get(&hb->hb_state));
	for (i = 0; i < sizeof(hb->hb_hostname) && hb->hb_hostname[i]; i++)
		putchar(hb->hb_hostname[i] >= 0x20 && hb->hb_hostname[i] < 0x7f
		    && hb->hb_hostname[i] != '"' ? hb->hb_hostname[i] : '?');
	printf("\"\n");
	return vibefs_le16_get(&hb->hb_slot) != bn;
}

static int
cmd_heartbeat(struct vibefs_fs *fs)
{
	return sys_blocks(fs, &fs->fs_sb.sb_heartbeat, "heartbeat area",
	    VIBEFS_MAGIC_HEARTBEAT, hb_block, NULL);
}

static int
dir_rec(void *arg, uint64_t key, const uint8_t *rec, unsigned size)
{
	struct prw *w = arg;
	struct vibefs_dirent de;

	if (size < sizeof(de)) {
		printf("bad_record: key=%#llx size=%u\n",
		    (unsigned long long)key, size);
		w->bad++;
		return 0;
	}
	memcpy(&de, rec, sizeof(de));
	pr_dirent(key, vibefs_le64_get(&de.de_ino), de.de_type,
	    rec + sizeof(de), size - (unsigned)sizeof(de));
	w->count++;
	return 0;
}

static int
cmd_dir(struct vibefs_fs *fs, vibefs_ino_t num)
{
	struct vibefs_inode ino;
	struct vibefs_dirent_inline di;
	struct vibefs_bt_ctx c;
	struct vibefs_bt_visit v;
	struct prw w;
	unsigned count, used, pos, i;
	int error, chk;

	error = vibefs_fs_read_inode(fs, num, &ino, &chk);
	if (error != 0 || chk != VIBEFS_CHK_OK) {
		fprintf(stderr, PROG ": inode " INO_FMT ": %s\n", INO(num),
		    error == EINVAL ? "outside the file system" : error != 0 ?
		    strerror(error) : vibefs_chk_str(chk));
		return EX_FAIL;
	}
	if ((vibefs_le16_get(&ino.i_mode) & VIBEFS_S_IFMT) != VIBEFS_S_IFDIR) {
		fprintf(stderr, PROG ": inode " INO_FMT ": not a directory\n",
		    INO(num));
		return EX_FAIL;
	}
	memset(&w, 0, sizeof(w));
	w.fs = fs;
	printf("directory: " INO_FMT "\n", INO(num));
	printf("parent: " INO_FMT "\n", INO(vibefs_le64_get(&ino.i_parent)));
	if (ino.i_format == VIBEFS_IFMT_DIRINLINE) {
		count = vibefs_le16_get(&ino.i_u.dir.id_count);
		used = vibefs_le16_get(&ino.i_u.dir.id_used);
		if (used > sizeof(ino.i_u.dir.id_data))
			used = sizeof(ino.i_u.dir.id_data);
		for (i = 0, pos = 0; i < count; i++) {
			if (pos + sizeof(di) > used)
				break;
			memcpy(&di, ino.i_u.dir.id_data + pos, sizeof(di));
			if (pos + sizeof(di) + di.di_ent.de_namelen > used)
				break;
			pr_dirent(vibefs_le64_get(&di.di_key),
			    vibefs_le64_get(&di.di_ent.de_ino),
			    di.di_ent.de_type,
			    ino.i_u.dir.id_data + pos + sizeof(di),
			    di.di_ent.de_namelen);
			pos += sizeof(di) + di.di_ent.de_namelen;
			w.count++;
		}
		if (i != count)
			w.bad++;
	} else if (ino.i_format == VIBEFS_IFMT_DIRTREE) {
		vibefs_fs_bt_ctx(fs, &c, num, VIBEFS_T_DIR);
		memset(&v, 0, sizeof(v));
		v.bv_rec = dir_rec;
		v.bv_bad = pr_bad;
		v.bv_arg = &w;
		error = vibefs_bt_walk_iroot(&c, &ino.i_u.root, &v);
		if (error != 0) {
			fprintf(stderr, PROG ": %s\n", strerror(error));
			return EX_FAIL;
		}
	} else {
		fprintf(stderr, PROG ": inode " INO_FMT ": directory format "
		    "%u\n", INO(num), ino.i_format);
		return EX_FAIL;
	}
	printf("entries: %u\n", w.count);
	return w.bad ? EX_FAIL : EX_OK;
}

static void
check_report(void *arg, const char *problem)
{
	(void)arg;
	printf("problem: %s\n", problem);
}

static int
cmd_check(struct vibefs_fs *fs)
{
	unsigned n;
	int error;

	error = vibefs_check(fs, check_report, NULL, &n);
	if (error != 0) {
		fprintf(stderr, PROG ": check: %s\n", strerror(error));
		return EX_FAIL;
	}
	printf("problems: %u\n", n);
	return n == 0 ? EX_OK : EX_PROBLEMS;
}

/*
 * The critical blocks of region 0 and the state of their two copies.
 */
static int
crit_list(struct vibefs_fs *fs, unsigned *nbad, unsigned *nlost)
{
	struct vibefs_crit_look *l;
	struct vibefs_crit_blk cb;
	uint32_t i, n = vibefs_crit_count(fs);
	char why[2][96];
	unsigned u;
	int state;

	*nbad = *nlost = 0;
	l = malloc(sizeof(*l));
	if (l == NULL) {
		fprintf(stderr, PROG ": out of memory\n");
		return EX_FAIL;
	}
	for (i = 0; i < n; i++) {
		if (vibefs_crit_get(fs, i, &cb) != 0)
			continue;
		vibefs_crit_look(fs, &cb, l);
		state = vibefs_crit_state(l);
		printf("block=%u kind=\"%s\" addr=" BA_FMT " state=%s\n", i,
		    vibefs_crit_kind_str(cb.cb_kind), BA(cb.cb_addr),
		    vibefs_crit_state_str(state));
		if (state != VIBEFS_CRIT_OK)
			(*nbad)++;
		if (state == VIBEFS_CRIT_LOST)
			(*nlost)++;
		for (u = 0; state != VIBEFS_CRIT_OK && u < l->cl_nunits; u++) {
			if (l->cl_state[u] == VIBEFS_CRIT_OK)
				continue;
			vibefs_crit_why(l, 0, u, why[0], sizeof(why[0]));
			vibefs_crit_why(l, 1, u, why[1], sizeof(why[1]));
			printf("  unit=%u state=%s original=\"%s\" "
			    "second=\"%s\"\n", u,
			    vibefs_crit_state_str(l->cl_state[u]), why[0],
			    why[1]);
		}
	}
	free(l);
	return EX_OK;
}

/*
 * Before a write: the devices are claimed already (mounts of this machine),
 * the heartbeat says whether another one has the file system.
 */
static int
busy_elsewhere(struct vibefs_fs *fs, const char *what)
{
	char msg[256];
	int busy, error;

	msg[0] = '\0';
	error = vibefs_fs_in_use(fs, &busy, msg, sizeof(msg));
	if (error == 0 && !busy)
		return 0;
	fprintf(stderr, PROG ": %s: %s\n", what,
	    msg[0] != '\0' ? msg : strerror(error));
	return 1;
}

/*
 * With repair, the copy that lost is rewritten first, and the list is
 * shown again. Exit status: EX_PROBLEMS if a block is still not ok.
 */
static int
cmd_journal(struct vibefs_fs *fs, int replay)
{
	struct vibefs_journal *j;
	uint64_t seq;
	uint32_t count;
	char msg[256];
	int error, pending;

	error = vibefs_journal_open(fs, &j);
	if (error == ENOENT) {
		printf("problem: no journal: made by an older version\n");
		return EX_PROBLEMS;
	}
	if (error != 0) {
		printf("problem: the journal cannot be opened: %s\n",
		    strerror(error));
		return EX_PROBLEMS;
	}
	printf("journal: %llu blocks (%u images a transaction), last "
	    "transaction applied %llu\n", (unsigned long long)
	    vibefs_journal_size(j), vibefs_journal_capacity(j),
	    (unsigned long long)vibefs_journal_last(j));
	error = vibefs_journal_pending(j, &pending, &seq, &count);
	if (error != 0) {
		printf("problem: the log cannot be read: %s\n", strerror(error));
		vibefs_journal_close(j);
		return EX_PROBLEMS;
	}
	if (!pending) {
		printf("pending: none\n");
		vibefs_journal_close(j);
		return EX_OK;
	}
	printf("pending: transaction %llu, %u blocks, committed and not in "
	    "place\n", (unsigned long long)seq, count);
	if (!replay) {
		vibefs_journal_close(j);
		return EX_PROBLEMS;
	}
	if (vibefs_sb_writable(&fs->fs_sb, msg, sizeof(msg)) != 0) {
		fprintf(stderr, PROG ": replay: %s\n", msg);
		vibefs_journal_close(j);
		return EX_FAIL;
	}
	if (busy_elsewhere(fs, "replay")) {
		vibefs_journal_close(j);
		return EX_FAIL;
	}
	error = vibefs_journal_replay(j, &count);
	vibefs_journal_close(j);
	if (error != 0) {
		fprintf(stderr, PROG ": replay: %s\n", strerror(error));
		return EX_FAIL;
	}
	printf("replayed: %u blocks\n", count);
	return EX_OK;
}

static int
cmd_critical(struct vibefs_fs *fs, int repair)
{
	struct vibefs_crit_repair rp;
	unsigned nbad, nlost;
	char msg[256];
	int rc, error;

	printf("second_copy: disk=%u block=%llu blocks=%u\n",
	    fs->fs_crit.cr_dev, (unsigned long long)fs->fs_crit.cr_pos,
	    fs->fs_crit.cr_blocks);
	rc = crit_list(fs, &nbad, &nlost);
	if (rc != EX_OK)
		return rc;
	if (repair && !(vibefs_le64_get(&fs->fs_sb.sb_incompat) &
	    VIBEFS_INCOMPAT_LOG)) {
		fprintf(stderr, PROG ": repair: no journal: made by an older "
		    "version\n");
		return EX_FAIL;
	}
	if (repair && nbad != 0 &&
	    vibefs_sb_writable(&fs->fs_sb, msg, sizeof(msg)) != 0) {
		fprintf(stderr, PROG ": repair: %s\n", msg);
		return EX_FAIL;
	}
	if (repair && nbad != 0) {
		if (busy_elsewhere(fs, "repair"))
			return EX_FAIL;
		error = vibefs_crit_repair(fs, &rp);
		if (error != 0) {
			fprintf(stderr, PROG ": repair: %s\n", strerror(error));
			return EX_FAIL;
		}
		printf("repaired: %u of %u blocks\n", rp.rp_fixed,
		    rp.rp_blocks);
		if (rp.rp_failed != 0) {
			printf("failed: %u (errno %d)\n", rp.rp_failed,
			    rp.rp_error);
			return EX_FAIL;
		}
		printf("after:\n");
		rc = crit_list(fs, &nbad, &nlost);
		if (rc != EX_OK)
			return rc;
	}
	printf("problems: %u\n", nbad);
	return nbad == 0 ? EX_OK : EX_PROBLEMS;
}

static int
is_command(const char *s)
{
	int i;

	for (i = 0; commands[i] != NULL; i++)
		if (strcmp(s, commands[i]) == 0)
			return 1;
	return 0;
}

int
main(int argc, char **argv)
{
	struct vibefs_dev **devs = NULL;
	struct vibefs_fs *fs = NULL;
	const char *cmd = "summary";
	char **args = NULL;
	char msg[256];
	uint64_t v;
	vibefs_baddr_t addr;
	uint32_t sector = 512;
	int i, nimg, nargs = 0, nopen = 0, error, rc = EX_FAIL, flag = 0;

	/* Options before the images; only -S. */
	for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1] != '\0'; i++) {
		if (strcmp(argv[i], "--") == 0) {
			i++;
			break;
		}
		if (strcmp(argv[i], "-S") == 0 && i + 1 < argc) {
			if (parse_num(argv[++i], 4096, &v) != 0 ||
			    (v != 512 && v != 4096)) {
				fprintf(stderr, PROG ": -S: 512 or 4096\n");
				return EX_FAIL;
			}
			sector = (uint32_t)v;
		} else
			usage();
	}

	/* Images up to the first command name. */
	for (nimg = 0; i + nimg < argc && !is_command(argv[i + nimg]); nimg++)
		;
	if (nimg == 0)
		usage();
	if (i + nimg < argc) {
		cmd = argv[i + nimg];
		args = argv + i + nimg + 1;
		nargs = argc - (i + nimg + 1);
	}

	/* Command arguments. */
	if (strcmp(cmd, "label") == 0) {
		if (nargs > 1 || (nargs == 1 && strcmp(args[0], "-b") != 0))
			usage();
		flag = nargs == 1;
	} else if (strcmp(cmd, "critical") == 0 || strcmp(cmd, "journal") == 0) {
		if (nargs > 1 || (nargs == 1 && strcmp(args[0], "-r") != 0))
			usage();
		flag = nargs == 1;
	} else if (strcmp(cmd, "block") == 0) {
		if (nargs < 1 || nargs > 2 || (nargs == 2 &&
		    strcmp(args[1], "-x") != 0))
			usage();
		flag = nargs == 2;
		if (parse_baddr(args[0], &addr) != 0) {
			fprintf(stderr, PROG ": %s: not a block address\n",
			    args[0]);
			return EX_FAIL;
		}
	} else if (strcmp(cmd, "inode") == 0 || strcmp(cmd, "dir") == 0) {
		if (nargs != 1)
			usage();
		if (parse_ino(args[0], &addr) != 0) {
			fprintf(stderr, PROG ": %s: not an inode number\n",
			    args[0]);
			return EX_FAIL;
		}
	} else if (strcmp(cmd, "region") == 0 || strcmp(cmd, "chunks") == 0) {
		if (nargs != 1)
			usage();
		if (parse_num(args[0], UINT32_MAX, &v) != 0) {
			fprintf(stderr, PROG ": %s: not a region number\n",
			    args[0]);
			return EX_FAIL;
		}
		addr = v;
	} else if (nargs != 0)
		usage();

	devs = calloc((size_t)nimg, sizeof(*devs));
	if (devs == NULL) {
		fprintf(stderr, PROG ": out of memory\n");
		return EX_FAIL;
	}
	for (nopen = 0; nopen < nimg; nopen++) {
		error = vibefs_user_dev_open(argv[i + nopen],
		    (strcmp(cmd, "critical") == 0 || strcmp(cmd, "journal") == 0) &&
		    flag ? 0 :
		    VIBEFS_USER_RDONLY, sector, &devs[nopen]);
		if (error != 0) {
			fprintf(stderr, PROG ": %s: %s\n", argv[i + nopen],
			    vibefs_user_open_error(error));
			goto out;
		}
	}

	if (strcmp(cmd, "gpt") == 0 || strcmp(cmd, "label") == 0) {
		rc = EX_OK;
		for (i = 0; i < nimg; i++) {
			if (i > 0)
				putchar('\n');
			error = strcmp(cmd, "gpt") == 0 ? cmd_gpt(devs[i]) :
			    cmd_label(devs[i], flag);
			if (error != EX_OK)
				rc = error;
		}
		goto out;
	}

	error = vibefs_fs_open(devs, (unsigned)nimg, &fs, msg, sizeof(msg));
	if (error != 0) {
		/*
		 * For check, a file system that opens but whose geometry or
		 * region map is damaged is a problem found, not a failure.
		 */
		if (strcmp(cmd, "check") == 0 && error == EBADMSG) {
			printf("problem: %s\n", msg);
			printf("problems: 1\n");
			rc = EX_PROBLEMS;
		} else
			fprintf(stderr, PROG ": %s\n", msg);
		goto out;
	}

	if (strcmp(cmd, "summary") == 0)
		rc = cmd_summary(fs);
	else if (strcmp(cmd, "regions") == 0)
		rc = cmd_regions(fs);
	else if (strcmp(cmd, "region") == 0)
		rc = cmd_region(fs, (uint32_t)addr);
	else if (strcmp(cmd, "inode") == 0)
		rc = cmd_inode(fs, addr);
	else if (strcmp(cmd, "block") == 0)
		rc = cmd_block(fs, addr, flag);
	else if (strcmp(cmd, "chunks") == 0)
		rc = cmd_chunks(fs, (uint32_t)addr);
	else if (strcmp(cmd, "subvols") == 0)
		rc = cmd_subvols(fs);
	else if (strcmp(cmd, "devices") == 0)
		rc = cmd_devices(fs);
	else if (strcmp(cmd, "heartbeat") == 0)
		rc = cmd_heartbeat(fs);
	else if (strcmp(cmd, "dir") == 0)
		rc = cmd_dir(fs, addr);
	else if (strcmp(cmd, "critical") == 0)
		rc = cmd_critical(fs, flag);
	else if (strcmp(cmd, "journal") == 0)
		rc = cmd_journal(fs, flag);
	else
		rc = cmd_check(fs);
out:
	if (fs != NULL)
		vibefs_fs_close(fs);
	for (i = 0; i < nopen; i++)
		vibefs_dev_close(devs[i]);
	free(devs);
	if (fflush(stdout) != 0 && rc == EX_OK)
		rc = EX_FAIL;
	return rc;
}
