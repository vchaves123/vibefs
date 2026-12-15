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

#include "vibefs_crc.h"
#include "vibefs_gpt.h"
#include "vibefs_uuid.h"

#define GPT_SIG		"EFI PART"
#define GPT_HDR_SIZE	92
#define GPT_ENTRIES_MAX_BYTES	(1u << 20)	/* sanity bound when reading */

int
vibefs_gpt_layout(uint64_t disk_bytes, uint32_t sector,
    struct vibefs_gpt_layout *gl)
{
	uint64_t es, end;

	if (sector < 512 || sector > 4096 || (sector & (sector - 1)) != 0)
		return EINVAL;
	es = VIBEFS_GPT_ENTRIES_BYTES / sector;
	memset(gl, 0, sizeof(*gl));
	gl->gl_sector = sector;
	gl->gl_sectors = disk_bytes / sector;
	gl->gl_entry_sectors = es;
	if (gl->gl_sectors < 2 * (es + 1) + 1)
		return ENOSPC;
	gl->gl_first_usable = 2 + es;
	gl->gl_last_usable = gl->gl_sectors - 2 - es;
	gl->gl_part_first = VIBEFS_PART_START_BYTES / sector;

	/* Last 1 MiB boundary at or before the end of the usable area. */
	end = (gl->gl_last_usable + 1) * sector;
	end -= end % VIBEFS_PART_START_BYTES;
	if (end <= VIBEFS_PART_START_BYTES)
		return ENOSPC;
	gl->gl_part_last = end / sector - 1;
	return 0;
}

static void
gpt_type_guid(uint8_t out[16])
{
	vibefs_uuid_t t;
	int error;

	error = vibefs_uuid_parse(VIBEFS_GPT_TYPE_TEXT, &t);
	(void)error;	/* a constant: tests check that it parses */
	vibefs_uuid_to_gpt(&t, out);
}

static void
gpt_hdr_build(struct vibefs_gpt_hdr *h, const struct vibefs_gpt_layout *gl,
    uint64_t self, uint64_t alt, uint64_t entries_lba,
    const uint8_t disk_guid[16], uint32_t entries_crc)
{
	memset(h, 0, sizeof(*h));
	memcpy(h->gh_sig, GPT_SIG, sizeof(h->gh_sig));
	vibefs_le32_set(&h->gh_revision, VIBEFS_GPT_REVISION);
	vibefs_le32_set(&h->gh_size, GPT_HDR_SIZE);
	vibefs_le64_set(&h->gh_lba_self, self);
	vibefs_le64_set(&h->gh_lba_alt, alt);
	vibefs_le64_set(&h->gh_lba_first, gl->gl_first_usable);
	vibefs_le64_set(&h->gh_lba_last, gl->gl_last_usable);
	memcpy(h->gh_disk_guid, disk_guid, 16);
	vibefs_le64_set(&h->gh_lba_entries, entries_lba);
	vibefs_le32_set(&h->gh_nentries, VIBEFS_GPT_ENTRIES);
	vibefs_le32_set(&h->gh_entsize, VIBEFS_GPT_ENTRY_SIZE);
	vibefs_le32_set(&h->gh_entries_crc, entries_crc);
	vibefs_le32_set(&h->gh_crc, vibefs_crc32_ieee(h, GPT_HDR_SIZE));
}

/* The entry array: one partition of ours, the rest unused (zero). */
static void
gpt_entries_build(uint8_t *entries, const struct vibefs_gpt_layout *gl,
    const vibefs_uuid_t *part_guid, const char *name)
{
	const size_t plen = sizeof(VIBEFS_GPT_NAME_PREFIX) - 1;
	struct vibefs_gpt_entry *ent = (struct vibefs_gpt_entry *)entries;
	size_t nlen = strlen(name), i;

	memset(entries, 0, VIBEFS_GPT_ENTRIES_BYTES);
	gpt_type_guid(ent->ge_type);
	vibefs_uuid_to_gpt(part_guid, ent->ge_guid);
	vibefs_le64_set(&ent->ge_lba_first, gl->gl_part_first);
	vibefs_le64_set(&ent->ge_lba_last, gl->gl_part_last);
	vibefs_le64_set(&ent->ge_attrs, 0);
	for (i = 0; i < plen + nlen; i++)
		vibefs_le16_set(&ent->ge_name[i], (uint8_t)(i < plen ?
		    VIBEFS_GPT_NAME_PREFIX[i] : name[i - plen]));
}

int
vibefs_gpt_entries_match(const uint8_t *entries,
    const struct vibefs_gpt_layout *gl, const char *name)
{
	const struct vibefs_gpt_entry *ent = (const struct vibefs_gpt_entry *)
	    entries;
	vibefs_uuid_t guid;
	uint8_t *want;
	int same;

	if (sizeof(VIBEFS_GPT_NAME_PREFIX) - 1 + strlen(name) >
	    VIBEFS_GPT_NAME_CHARS)
		return 0;
	want = vibefs_os_alloc(VIBEFS_GPT_ENTRIES_BYTES);
	if (want == NULL)
		return 0;
	vibefs_uuid_from_gpt(ent->ge_guid, &guid);
	gpt_entries_build(want, gl, &guid, name);
	same = memcmp(want, entries, VIBEFS_GPT_ENTRIES_BYTES) == 0;
	vibefs_os_free(want, VIBEFS_GPT_ENTRIES_BYTES);
	return same;
}

int
vibefs_gpt_write(struct vibefs_dev *dev, const struct vibefs_gpt_layout *gl,
    const vibefs_uuid_t *disk_guid, const vibefs_uuid_t *part_guid,
    const char *name)
{
	const uint32_t sector = gl->gl_sector;
	const uint64_t last = gl->gl_sectors - 1;
	struct vibefs_mbr *mbr;
	uint8_t *entries, *sbuf, dguid[16];
	uint32_t entries_crc;
	uint64_t count;
	int error;

	if (sizeof(VIBEFS_GPT_NAME_PREFIX) - 1 + strlen(name) >
	    VIBEFS_GPT_NAME_CHARS)
		return EINVAL;
	entries = vibefs_os_alloc(VIBEFS_GPT_ENTRIES_BYTES);
	sbuf = vibefs_os_alloc(sector);
	if (entries == NULL || sbuf == NULL) {
		error = ENOMEM;
		goto out;
	}

	/* The entry array: one partition, the rest unused (zero). */
	gpt_entries_build(entries, gl, part_guid, name);
	entries_crc = vibefs_crc32_ieee(entries, VIBEFS_GPT_ENTRIES_BYTES);
	vibefs_uuid_to_gpt(disk_guid, dguid);

	/* Backup copy first, so that the primary is the last thing written. */
	error = vibefs_dev_write(dev, (last - gl->gl_entry_sectors) * sector,
	    entries, VIBEFS_GPT_ENTRIES_BYTES);
	if (error != 0)
		goto out;
	gpt_hdr_build((struct vibefs_gpt_hdr *)sbuf, gl, last, 1,
	    last - gl->gl_entry_sectors, dguid, entries_crc);
	error = vibefs_dev_write(dev, last * sector, sbuf, sector);
	if (error != 0)
		goto out;

	error = vibefs_dev_write(dev, 2ull * sector, entries,
	    VIBEFS_GPT_ENTRIES_BYTES);
	if (error != 0)
		goto out;
	memset(sbuf, 0, sector);
	gpt_hdr_build((struct vibefs_gpt_hdr *)sbuf, gl, 1, last, 2, dguid,
	    entries_crc);
	error = vibefs_dev_write(dev, sector, sbuf, sector);
	if (error != 0)
		goto out;

	/* Protective MBR: one partition of type 0xEE over the whole disk. */
	memset(sbuf, 0, sector);
	mbr = (struct vibefs_mbr *)sbuf;
	mbr->mbr_part[0].mp_chs_first[1] = 0x02;
	mbr->mbr_part[0].mp_type = VIBEFS_MBR_TYPE_GPT;
	memset(mbr->mbr_part[0].mp_chs_last, 0xff, 3);
	vibefs_le32_set(&mbr->mbr_part[0].mp_lba_first, 1);
	count = gl->gl_sectors - 1;
	vibefs_le32_set(&mbr->mbr_part[0].mp_lba_count,
	    count > 0xffffffffu ? 0xffffffffu : (uint32_t)count);
	mbr->mbr_sig[0] = 0x55;
	mbr->mbr_sig[1] = 0xaa;
	error = vibefs_dev_write(dev, 0, sbuf, sector);
out:
	if (sbuf != NULL)
		vibefs_os_free(sbuf, sector);
	if (entries != NULL)
		vibefs_os_free(entries, VIBEFS_GPT_ENTRIES_BYTES);
	return error;
}

int
vibefs_gpt_read(struct vibefs_dev *dev, uint32_t sector, int backup,
    struct vibefs_gpt_info *gi)
{
	struct vibefs_gpt_hdr h;
	const struct vibefs_gpt_entry *ent;
	uint8_t *sbuf, *entries = NULL, type[16];
	uint64_t sectors, lba;
	uint32_t hsize, n, entsize, crc;
	size_t ebytes = 0, i, j;
	int error;

	if (sector < 512 || sector > 4096 || (sector & (sector - 1)) != 0)
		return EINVAL;
	sectors = dev->dv_size / sector;
	if (sectors < 3)
		return ENOENT;
	lba = backup ? sectors - 1 : 1;
	sbuf = vibefs_os_alloc(sector);
	if (sbuf == NULL)
		return ENOMEM;
	error = vibefs_dev_read(dev, lba * sector, sbuf, sector);
	if (error != 0)
		goto out;
	if (memcmp(sbuf, GPT_SIG, 8) != 0) {
		error = ENOENT;
		goto out;
	}

	/* The header checksum covers gh_size bytes, with gh_crc zeroed. */
	memcpy(&h, sbuf, sizeof(h));
	hsize = vibefs_le32_get(&h.gh_size);
	if (hsize < GPT_HDR_SIZE || hsize > sector) {
		error = EBADMSG;
		goto out;
	}
	crc = vibefs_le32_get(&h.gh_crc);
	memset(sbuf + offsetof(struct vibefs_gpt_hdr, gh_crc), 0, 4);
	if (vibefs_crc32_ieee(sbuf, hsize) != crc ||
	    vibefs_le64_get(&h.gh_lba_self) != lba) {
		error = EBADMSG;
		goto out;
	}

	n = vibefs_le32_get(&h.gh_nentries);
	entsize = vibefs_le32_get(&h.gh_entsize);
	if (entsize < VIBEFS_GPT_ENTRY_SIZE || entsize % 8 != 0 || n == 0 ||
	    (uint64_t)n * entsize > GPT_ENTRIES_MAX_BYTES) {
		error = EBADMSG;
		goto out;
	}
	ebytes = ((size_t)n * entsize + sector - 1) / sector * sector;
	entries = vibefs_os_alloc(ebytes);
	if (entries == NULL) {
		error = ENOMEM;
		goto out;
	}
	error = vibefs_dev_read(dev, vibefs_le64_get(&h.gh_lba_entries) *
	    sector, entries, ebytes);
	if (error == EINVAL)
		error = EBADMSG;	/* entries beyond the end of the disk */
	if (error != 0)
		goto out;
	if (vibefs_crc32_ieee(entries, (size_t)n * entsize) !=
	    vibefs_le32_get(&h.gh_entries_crc)) {
		error = EBADMSG;
		goto out;
	}

	memset(gi, 0, sizeof(*gi));
	gi->gi_self = lba;
	gi->gi_alt = vibefs_le64_get(&h.gh_lba_alt);
	gi->gi_first_usable = vibefs_le64_get(&h.gh_lba_first);
	gi->gi_last_usable = vibefs_le64_get(&h.gh_lba_last);
	gi->gi_entries_lba = vibefs_le64_get(&h.gh_lba_entries);
	vibefs_uuid_from_gpt(h.gh_disk_guid, &gi->gi_disk_guid);

	gpt_type_guid(type);
	error = ENXIO;
	for (i = 0; i < n; i++) {
		ent = (const struct vibefs_gpt_entry *)(entries + i * entsize);
		if (memcmp(ent->ge_type, type, 16) != 0) {
			for (j = 0; j < 16; j++)
				if (ent->ge_type[j] != 0) {
					gi->gi_others++;
					break;
				}
			continue;
		}
		if (error == 0) {
			/* a second Vibe FS partition counts as foreign */
			gi->gi_others++;
			continue;
		}
		gi->gi_index = (unsigned)i;
		vibefs_uuid_from_gpt(ent->ge_guid, &gi->gi_part_guid);
		gi->gi_part_first = vibefs_le64_get(&ent->ge_lba_first);
		gi->gi_part_last = vibefs_le64_get(&ent->ge_lba_last);
		for (j = 0; j < VIBEFS_GPT_NAME_CHARS; j++) {
			uint16_t c = vibefs_le16_get(&ent->ge_name[j]);

			if (c == 0)
				break;
			gi->gi_name[j] = c < 0x80 ? (char)c : '?';
		}
		error = 0;
	}
out:
	if (entries != NULL)
		vibefs_os_free(entries, ebytes);
	vibefs_os_free(sbuf, sector);
	return error;
}
