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

/* The inode map: translation, the free inodes and the two copies. */

#include <string.h>

#include "vibefs_imap.h"
#include "vibefs_meta.h"
#include "vibefs_test.h"

#define SEED	0x1234u

static vibefs_uuid_t uu = { { 1, 2, 3, 4, 5, 6, 7, 8, 9 } };

static void
test_translate(void)
{
	struct vibefs_imap m;
	vibefs_baddr_t a;

	vibefs_imap_init(&m);
	CHECK(vibefs_imap_nchunks(&m) == 0);
	CHECK(vibefs_imap_lookup(&m, 2, &a) == ENOENT);
	CHECK(vibefs_imap_add_block(&m) == 0);
	CHECK(vibefs_imap_nchunks(&m) == VIBEFS_IMAP_PER_BLOCK);
	CHECK(vibefs_imap_lookup(&m, 2, &a) == ENOENT);

	CHECK(vibefs_imap_place(&m, 0, 1000) == 0);
	CHECK(vibefs_imap_place(&m, 0, 2000) == EEXIST);
	CHECK(vibefs_imap_place(&m, VIBEFS_IMAP_PER_BLOCK, 2000) == EINVAL);
	CHECK(vibefs_imap_place(&m, 1, 0) == EINVAL);
	/* Inode 0x4b: chunk 1, block 1, slot 3. */
	CHECK(vibefs_imap_place(&m, 1, vibefs_baddr(7, 500)) == 0);
	CHECK(vibefs_imap_lookup(&m, 0x4b, &a) == 0 &&
	    a == vibefs_baddr(7, 501));
	CHECK(vibefs_imap_lookup(&m, 63, &a) == 0 && a == 1007);
	CHECK(vibefs_imap_lookup(&m, 128, &a) == ENOENT);
	CHECK(vibefs_imap_lookup(&m, ~(uint64_t)0, &a) == ENOENT);

	/* A move keeps the numbers and raises the epoch. */
	CHECK(vibefs_imap_chunk(&m, 1)->ic_epoch == 1);
	CHECK(vibefs_imap_move(&m, 1, vibefs_baddr(3, 80)) == 0);
	CHECK(vibefs_imap_move(&m, 2, 80) == ENOENT);
	CHECK(vibefs_imap_lookup(&m, 0x4b, &a) == 0 &&
	    a == vibefs_baddr(3, 81));
	CHECK(vibefs_imap_chunk(&m, 1)->ic_epoch == 2);
	vibefs_imap_destroy(&m);
}

static void
test_inodes(void)
{
	struct vibefs_imap m;
	vibefs_ino_t ino;
	unsigned i;
	int empty, bad = 0;

	vibefs_imap_init(&m);
	CHECK(vibefs_imap_add_block(&m) == 0);
	CHECK(vibefs_imap_alloc(&m, 0, &ino) == ENOSPC);	/* no chunk */
	CHECK(vibefs_imap_place(&m, 0, 100) == 0);
	/* 0 and 1 are never given out nor counted as used. */
	for (i = VIBEFS_INO_RESERVED; i < VIBEFS_ICHUNK_INODES; i++)
		bad += vibefs_imap_alloc(&m, 0, &ino) != 0 || ino != i;
	CHECK(bad == 0);
	CHECK(vibefs_imap_alloc(&m, 0, &ino) == ENOSPC);
	CHECK(!vibefs_imap_used(&m, 0) && !vibefs_imap_used(&m, 1));
	CHECK(vibefs_imap_free(&m, 0, &empty) == EINVAL);
	CHECK(vibefs_imap_used(&m, 9));
	CHECK(vibefs_imap_drop(&m, 0) == EBUSY);
	CHECK(vibefs_imap_free(&m, 9, &empty) == 0 && !empty);
	CHECK(vibefs_imap_free(&m, 9, &empty) == EINVAL);	/* twice */
	CHECK(vibefs_imap_alloc(&m, 0, &ino) == 0 && ino == 9);
	for (i = VIBEFS_INO_RESERVED; i < VIBEFS_ICHUNK_INODES; i++)
		bad += vibefs_imap_free(&m, i, &empty) != 0;
	CHECK(bad == 0 && empty);
	CHECK(vibefs_imap_drop(&m, 0) == 0);
	CHECK(vibefs_imap_drop(&m, 0) == ENOENT);
	/* The next chunk there is a new epoch. */
	CHECK(vibefs_imap_place(&m, 0, 200) == 0);
	CHECK(vibefs_imap_chunk(&m, 0)->ic_epoch == 2);
	vibefs_imap_destroy(&m);
}

/* Many map blocks: the array of pointers grows and nothing moves. */
static void
test_grow(void)
{
	struct vibefs_imap m;
	struct vibefs_ichunk *first;
	uint64_t c;
	vibefs_baddr_t a;
	unsigned k;

	vibefs_imap_init(&m);
	CHECK(vibefs_imap_add_block(&m) == 0);
	first = vibefs_imap_chunk(&m, 0);
	CHECK(vibefs_imap_place(&m, 0, 50) == 0);
	for (k = 1; k < 100; k++)
		CHECK(vibefs_imap_add_block(&m) == 0);
	CHECK(vibefs_imap_chunk(&m, 0) == first && first->ic_addr == 50);
	c = vibefs_imap_nchunks(&m) - 1;
	CHECK(c == 100 * VIBEFS_IMAP_PER_BLOCK - 1);
	CHECK(vibefs_imap_place(&m, c, 777) == 0);
	CHECK(vibefs_imap_lookup(&m, c * VIBEFS_ICHUNK_INODES + 63, &a) == 0 &&
	    a == 784);
	CHECK(vibefs_imap_chunk(&m, c + 1) == NULL);
	vibefs_imap_destroy(&m);
}

static void
test_blocks(void)
{
	static struct vibefs_imap_block a, b;
	struct vibefs_imap m, n;
	vibefs_baddr_t addr;
	vibefs_ino_t ino;
	int ca, cb;

	vibefs_imap_init(&m);
	vibefs_imap_init(&n);
	CHECK(vibefs_imap_add_block(&m) == 0);
	CHECK(vibefs_imap_add_block(&m) == 0);
	CHECK(vibefs_imap_place(&m, VIBEFS_IMAP_PER_BLOCK + 3,
	    vibefs_baddr(2, 64)) == 0);
	CHECK(vibefs_imap_alloc(&m, VIBEFS_IMAP_PER_BLOCK + 3, &ino) == 0);

	/* The two copies differ only in their own address. */
	vibefs_imap_encode(&m, 1, &a, 111, 5, &uu);
	vibefs_imap_encode(&m, 1, &b, 222, 5, &uu);
	vibefs_hdr_seal(&a, SEED);
	vibefs_hdr_seal(&b, SEED);
	CHECK(vibefs_imap_check(&a, 1, 111, SEED, &uu) == VIBEFS_CHK_OK);
	CHECK(vibefs_imap_check(&b, 1, 222, SEED, &uu) == VIBEFS_CHK_OK);
	CHECK(vibefs_imap_check(&a, 1, 222, SEED, &uu) == VIBEFS_CHK_SELF);
	CHECK(vibefs_imap_check(&a, 0, 111, SEED, &uu) == VIBEFS_CHK_FIELD);
	CHECK(vibefs_imap_check(&a, 1, 111, SEED + 1, &uu) == VIBEFS_CHK_CRC);

	CHECK(vibefs_imap_add_block(&n) == 0);
	CHECK(vibefs_imap_add_block(&n) == 0);
	vibefs_imap_decode(&n, 1, &a);
	CHECK(vibefs_imap_used(&n, ino));
	CHECK(vibefs_imap_lookup(&n, ino, &addr) == 0 &&
	    addr == vibefs_baddr(2, 64));

	/* The higher version wins; a bad copy never. */
	ca = cb = VIBEFS_CHK_OK;
	CHECK(vibefs_imap_pick(&a, ca, &b, cb) == 0);
	vibefs_imap_encode(&m, 1, &b, 222, 6, &uu);
	vibefs_hdr_seal(&b, SEED);
	CHECK(vibefs_imap_pick(&a, ca, &b, cb) == 1);
	CHECK(vibefs_imap_pick(&a, ca, &b, VIBEFS_CHK_CRC) == 0);
	CHECK(vibefs_imap_pick(&a, VIBEFS_CHK_CRC, &b, cb) == 1);
	CHECK(vibefs_imap_pick(&a, VIBEFS_CHK_CRC, &b, VIBEFS_CHK_MAGIC) == -1);

	/* Fields that cannot be: free inodes without a chunk, reserved. */
	vibefs_le64_set(&a.ib_ent[0].ie_free, 1);
	vibefs_hdr_seal(&a, SEED);
	CHECK(vibefs_imap_check(&a, 1, 111, SEED, &uu) == VIBEFS_CHK_FIELD);
	vibefs_imap_encode(&m, 0, &a, 111, 5, &uu);
	vibefs_le64_set(&a.ib_ent[0].ie_addr, 100);
	vibefs_le64_set(&a.ib_ent[0].ie_free, ~(uint64_t)0);
	vibefs_hdr_seal(&a, SEED);
	CHECK(vibefs_imap_check(&a, 0, 111, SEED, &uu) == VIBEFS_CHK_FIELD);
	vibefs_imap_destroy(&m);
	vibefs_imap_destroy(&n);
}

int
main(void)
{
	test_translate();
	test_inodes();
	test_grow();
	test_blocks();
	return TEST_DONE("test_imap");
}
