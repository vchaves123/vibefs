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
 * On-disk format tests. Sizes and offsets are already checked at compile
 * time by vibefs_format.h; this program checks the run-time behavior: the
 * exact bytes the accessors produce, address packing, directory keys and
 * the numbers quoted in the specification.
 */

#include <stdint.h>
#include <string.h>

#include "vibefs_format.h"
#include "vibefs_test.h"

static void
test_le_bytes(void)
{
	uint8_t buf[1 + 8];
	vibefs_le16_t *p16 = (vibefs_le16_t *)(buf + 1);
	vibefs_le32_t *p32 = (vibefs_le32_t *)(buf + 1);
	vibefs_le64_t *p64 = (vibefs_le64_t *)(buf + 1);
	static const uint8_t e64[8] = {
	    0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01 };

	/* Odd address on purpose: the types have alignment 1. */
	vibefs_le16_set(p16, 0x0102);
	CHECK(buf[1] == 0x02 && buf[2] == 0x01);
	CHECK(vibefs_le16_get(p16) == 0x0102);

	vibefs_le32_set(p32, 0x01020304);
	CHECK(buf[1] == 0x04 && buf[2] == 0x03 &&
	    buf[3] == 0x02 && buf[4] == 0x01);
	CHECK(vibefs_le32_get(p32) == 0x01020304);

	vibefs_le64_set(p64, 0x0102030405060708ull);
	CHECK(memcmp(buf + 1, e64, 8) == 0);
	CHECK(vibefs_le64_get(p64) == 0x0102030405060708ull);

	vibefs_le64_set(p64, UINT64_MAX);
	CHECK(vibefs_le64_get(p64) == UINT64_MAX);
	vibefs_le32_set(p32, UINT32_MAX);
	CHECK(vibefs_le32_get(p32) == UINT32_MAX);
	vibefs_le16_set(p16, UINT16_MAX);
	CHECK(vibefs_le16_get(p16) == UINT16_MAX);
}

static void
test_le_signed(void)
{
	static const int64_t values[] = {
	    0, 1, -1, 1234567890123, -1234567890123,
	    INT64_MAX, INT64_MIN, INT64_MIN + 1 };
	vibefs_le64_t v;
	size_t i;

	for (i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
		vibefs_les64_set(&v, values[i]);
		CHECK(vibefs_les64_get(&v) == values[i]);
	}

	vibefs_les64_set(&v, -1);
	for (i = 0; i < 8; i++)
		CHECK(v.b[i] == 0xff);
	vibefs_les64_set(&v, INT64_MIN);
	CHECK(v.b[7] == 0x80 && v.b[0] == 0);
}

static void
check_magic(uint32_t magic, const char *text)
{
	vibefs_le32_t v;

	vibefs_le32_set(&v, magic);
	CHECK(memcmp(v.b, text, 4) == 0);
}

static void
test_magics(void)
{
	static const uint32_t all[] = {
	    VIBEFS_MAGIC_SB, VIBEFS_MAGIC_MEMBERS, VIBEFS_MAGIC_REGION,
	    VIBEFS_MAGIC_BITMAP, VIBEFS_MAGIC_BTNODE, VIBEFS_MAGIC_SYSFILE,
	    VIBEFS_MAGIC_INODE, VIBEFS_MAGIC_HEARTBEAT };
	size_t i, j, n = sizeof(all) / sizeof(all[0]);

	check_magic(VIBEFS_MAGIC_SB, "VIBE");
	check_magic(VIBEFS_MAGIC_MEMBERS, "VMEM");
	check_magic(VIBEFS_MAGIC_REGION, "VREG");
	check_magic(VIBEFS_MAGIC_BITMAP, "VBMP");
	check_magic(VIBEFS_MAGIC_BTNODE, "VBTN");
	check_magic(VIBEFS_MAGIC_SYSFILE, "VSYS");
	check_magic(VIBEFS_MAGIC_INODE, "VINO");
	check_magic(VIBEFS_MAGIC_HEARTBEAT, "VHBT");

	for (i = 0; i < n; i++)
		for (j = i + 1; j < n; j++)
			CHECK(all[i] != all[j]);
}

static void
test_addresses(void)
{
	vibefs_baddr_t a;
	vibefs_ino_t ino;

	a = vibefs_baddr(0x12345678, 0x9abcdef0);
	CHECK(a == 0x123456789abcdef0ull);
	CHECK(vibefs_baddr_region(a) == 0x12345678);
	CHECK(vibefs_baddr_block(a) == 0x9abcdef0);

	ino = vibefs_ino(UINT32_MAX, VIBEFS_INO_BLOCK_MAX, 7);
	CHECK(ino == UINT64_MAX);
	CHECK(vibefs_ino_region(ino) == UINT32_MAX);
	CHECK(vibefs_ino_block(ino) == VIBEFS_INO_BLOCK_MAX);
	CHECK(vibefs_ino_slot(ino) == 7);

	ino = vibefs_ino(3, 1000, 5);
	CHECK(vibefs_ino_region(ino) == 3);
	CHECK(vibefs_ino_block(ino) == 1000);
	CHECK(vibefs_ino_slot(ino) == 5);

	/* Zero is "none": it is the header of region 0, never pointed to. */
	CHECK(vibefs_baddr(0, 0) == 0);
	CHECK(vibefs_ino(0, 0, 0) == 0);

	/* The largest region (64 GiB) fits in the inode number. */
	CHECK((1ull << (VIBEFS_REGION_SHIFT_MAX - VIBEFS_META_SHIFT)) - 1 <=
	    VIBEFS_INO_BLOCK_MAX);
}

static void
test_dirkeys(void)
{
	uint64_t k;

	/* Hash 0 becomes 1: keys never fall below 65536. */
	CHECK(vibefs_dirkey(0, 0) == VIBEFS_DIRKEY_MIN);
	CHECK(vibefs_dirkey(0x1ffff, 0) == VIBEFS_DIRKEY_MIN);
	CHECK(vibefs_dirkey(0x20000, 0) == VIBEFS_DIRKEY_MIN);
	CHECK(vibefs_dirkey(0x40000, 0) == 2 * VIBEFS_DIRKEY_MIN);

	/* Bit 63 is always 0, so the key fits a positive off_t. */
	k = vibefs_dirkey(UINT64_MAX, UINT16_MAX);
	CHECK((k >> 63) == 0);
	CHECK((k & 0xffff) == UINT16_MAX);
	CHECK((k >> 16) == (UINT64_MAX >> 17));
}

static void
test_inode_layout(void)
{
	struct vibefs_inode ino;

	memset(&ino, 0, sizeof(ino));

	/* mtime starts at offset 84, which is not 8-aligned. */
	vibefs_les64_set(&ino.i_mtime.t_sec, -86400);
	vibefs_le32_set(&ino.i_mtime.t_nsec, 999999999);
	CHECK(vibefs_les64_get(&ino.i_mtime.t_sec) == -86400);
	CHECK(vibefs_le32_get(&ino.i_mtime.t_nsec) == 999999999);
	CHECK(((uint8_t *)&ino)[84] == 0x80);	/* -86400 = ...feae80 */

	/* The data area formats overlay the same 320 bytes. */
	vibefs_le16_set(&ino.i_u.ext.ie_count, 13);
	CHECK(ino.i_u.raw[0] == 13);
	CHECK((uint8_t *)&ino.i_u.ext.ie_ext[12] + sizeof(struct vibefs_extent)
	    == (uint8_t *)&ino + VIBEFS_INODE_SIZE);
}

static void
test_spec_numbers(void)
{
	/* Region of 1 GiB: bitmap in blocks 1 to 9. */
	CHECK(vibefs_bitmap_blocks(1u << (30 - VIBEFS_META_SHIFT)) == 9);
	/* Region of 64 GiB: 521 bitmap blocks. */
	CHECK(vibefs_bitmap_blocks(1u << (36 - VIBEFS_META_SHIFT)) == 521);
	/* Region of 256 MiB. */
	CHECK(vibefs_bitmap_blocks(1u << (28 - VIBEFS_META_SHIFT)) == 3);

	/* Inode group: 64 inodes in 8 blocks, 32 KiB. */
	CHECK(VIBEFS_INODES_PER_BLOCK == 8);
	CHECK(VIBEFS_INODE_GROUP_BLOCKS == 8);

	/* Inline directory: about 10 entries with short names. */
	CHECK(sizeof(((struct vibefs_ino_dir *)0)->id_data) /
	    (sizeof(struct vibefs_dirent_inline) + 12) == 10);

	/* Smallest region holds at least 64 of the largest data blocks. */
	CHECK(VIBEFS_REGION_SHIFT_MIN - VIBEFS_DATA_SHIFT_MIN >= 6);
	CHECK((1ull << VIBEFS_REGION_SHIFT_MAX) >> VIBEFS_DATA_SHIFT_MAX >=
	    VIBEFS_REGION_MIN_DATA_BLOCKS);

	/* GPT name: "vibefs:" plus the longest file system name. */
	CHECK(sizeof(VIBEFS_GPT_NAME_PREFIX) - 1 + VIBEFS_FS_NAME_MAX ==
	    VIBEFS_GPT_NAME_CHARS);
	CHECK(VIBEFS_FS_NAME_MAX < VIBEFS_FS_NAME_FIELD);
}

int
main(void)
{
	test_le_bytes();
	test_le_signed();
	test_magics();
	test_addresses();
	test_dirkeys();
	test_inode_layout();
	test_spec_numbers();
	return TEST_DONE("test_format");
}
