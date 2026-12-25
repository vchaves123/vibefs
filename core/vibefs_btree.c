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

#include "vibefs_btree.h"
#include "vibefs_meta.h"
#include "vibefs_os.h"

#define BT_ITEMS_MAX	(VIBEFS_PAYLOAD_SIZE / sizeof(struct vibefs_bt_item))

static int
zero(const uint8_t *p, size_t n)
{
	while (n-- > 0)
		if (*p++ != 0)
			return 0;
	return 1;
}

int
vibefs_bt_node_check(const struct vibefs_bt_node *n,
    const struct vibefs_bt_ctx *c, vibefs_baddr_t self, int level,
    const char **why)
{
	int chk;

	chk = vibefs_hdr_check(n, c->bc_seed, VIBEFS_MAGIC_BTNODE, self,
	    c->bc_meta);
	if (chk != VIBEFS_CHK_OK) {
		*why = vibefs_chk_str(chk);
		return chk;
	}
	return vibefs_bt_node_check_fields(n, c, level, why);
}

int
vibefs_bt_node_check_fields(const struct vibefs_bt_node *n,
    const struct vibefs_bt_ctx *c, int level, const char **why)
{
	const struct vibefs_hdr_btree *hn =
	    (const struct vibefs_hdr_btree *)n->bt_hdr.h_specific;
	unsigned i, nitems, lvl, off, size, start;
	uint64_t key, prev = 0;
	uint64_t used[VIBEFS_META_SIZE / 64], mask;
	unsigned span;

	*why = NULL;
	lvl = vibefs_le16_get(&n->bt_hdr.h_level);
	nitems = vibefs_le16_get(&hn->hn_nitems);
	if (vibefs_le64_get(&n->bt_hdr.h_owner) != c->bc_owner)
		*why = "wrong owner";
	else if (vibefs_le16_get(&n->bt_hdr.h_type) != c->bc_type)
		*why = "wrong tree type";
	else if (lvl > VIBEFS_BT_LEVEL_MAX || (level >= 0 &&
	    lvl != (unsigned)level))
		*why = "wrong level";
	else if (!zero(hn->hn_reserved, sizeof(hn->hn_reserved)))
		*why = "reserved bytes not zero";
	if (*why != NULL)
		return VIBEFS_CHK_FIELD;

	if (lvl > 0) {
		if (nitems == 0) {
			*why = "internal node without items";
			return VIBEFS_CHK_FIELD;
		}
		if (nitems > VIBEFS_BT_PTRS_PER_NODE) {
			*why = "too many items";
			return VIBEFS_CHK_FIELD;
		}
		for (i = 0; i < nitems; i++) {
			key = vibefs_le64_get(&n->bt_u.ptrs[i].p_key);
			if (i > 0 && key <= prev) {
				*why = "keys out of order";
				return VIBEFS_CHK_FIELD;
			}
			if (vibefs_le64_get(&n->bt_u.ptrs[i].p_child) == 0) {
				*why = "null child";
				return VIBEFS_CHK_FIELD;
			}
			prev = key;
		}
		return VIBEFS_CHK_OK;
	}

	/* Leaf: items after the header, records at the end of the block. */
	start = vibefs_le16_get(&hn->hn_data_start);
	if (nitems > BT_ITEMS_MAX || start > VIBEFS_META_SIZE ||
	    start < VIBEFS_HDR_SIZE + nitems * sizeof(struct vibefs_bt_item)) {
		*why = "item area overlaps the records";
		return VIBEFS_CHK_FIELD;
	}
	memset(used, 0, sizeof(used));
	for (i = 0; i < nitems; i++) {
		key = vibefs_le64_get(&n->bt_u.items[i].it_key);
		off = vibefs_le16_get(&n->bt_u.items[i].it_off);
		size = vibefs_le16_get(&n->bt_u.items[i].it_size);
		if (i > 0 && key <= prev) {
			*why = "keys out of order";
			return VIBEFS_CHK_FIELD;
		}
		prev = key;
		if (size == 0 || size > VIBEFS_BT_RECORD_MAX) {
			*why = "bad record size";
			return VIBEFS_CHK_FIELD;
		}
		if (off < start || off + size > VIBEFS_META_SIZE) {
			*why = "record outside the record area";
			return VIBEFS_CHK_FIELD;
		}
		for (; size > 0; off += span, size -= span) {
			span = 64 - off % 64;
			if (span > size)
				span = size;
			mask = (span == 64 ? ~0ULL : (1ULL << span) - 1) <<
			    (off % 64);
			if (used[off / 64] & mask) {
				*why = "records overlap";
				return VIBEFS_CHK_FIELD;
			}
			used[off / 64] |= mask;
		}
	}
	return VIBEFS_CHK_OK;
}

int
vibefs_bt_iroot_check(const struct vibefs_ino_btroot *r, const char **why)
{
	unsigned i, lvl = vibefs_le16_get(&r->ir_level);
	unsigned count = vibefs_le16_get(&r->ir_count);
	uint64_t key, prev = 0;

	*why = NULL;
	if (lvl < 1 || lvl > VIBEFS_BT_LEVEL_MAX)
		*why = "bad root level";
	else if (count > VIBEFS_INO_ROOT_PTRS)
		*why = "too many root pointers";
	else if (vibefs_le32_get(&r->ir_reserved0) != 0 ||
	    !zero(r->ir_reserved1, sizeof(r->ir_reserved1)) ||
	    !zero((const uint8_t *)&r->ir_ptrs[count],
	    (VIBEFS_INO_ROOT_PTRS - count) * sizeof(r->ir_ptrs[0])))
		*why = "root: reserved bytes not zero";
	if (*why != NULL)
		return VIBEFS_CHK_FIELD;
	for (i = 0; i < count; i++) {
		key = vibefs_le64_get(&r->ir_ptrs[i].p_key);
		if (i > 0 && key <= prev) {
			*why = "root keys out of order";
			return VIBEFS_CHK_FIELD;
		}
		if (vibefs_le64_get(&r->ir_ptrs[i].p_child) == 0) {
			*why = "root: null child";
			return VIBEFS_CHK_FIELD;
		}
		prev = key;
	}
	return VIBEFS_CHK_OK;
}

static int
bad(const struct vibefs_bt_visit *v, vibefs_baddr_t addr, int chk,
    const char *why)
{
	return v->bv_bad != NULL ? v->bv_bad(v->bv_arg, addr, chk, why) : 0;
}

/* Keys of a node lie in [lo, hi), or [lo, infinity) if !hi_set. */
static int
walk_node(const struct vibefs_bt_ctx *c, const struct vibefs_bt_visit *v,
    vibefs_baddr_t addr, int level, uint64_t lo, uint64_t hi, int hi_set)
{
	struct vibefs_bt_node *n;
	const char *why;
	unsigned i, nitems, lvl;
	uint64_t key, next;
	int error, chk;

	if (v->bv_node != NULL) {
		error = v->bv_node(v->bv_arg, addr, level);
		if (error != 0)
			return error;
	}
	n = vibefs_os_alloc(sizeof(*n));
	if (n == NULL)
		return ENOMEM;
	error = c->bc_read(c->bc_rctx, addr, n);
	if (error == EINVAL) {
		error = bad(v, addr, VIBEFS_CHK_FIELD, "address outside the "
		    "file system");
		goto out;
	}
	if (error != 0)
		goto out;
	chk = vibefs_bt_node_check(n, c, addr, level, &why);
	if (chk != VIBEFS_CHK_OK) {
		error = bad(v, addr, chk, why);
		goto out;
	}
	lvl = vibefs_le16_get(&n->bt_hdr.h_level);
	nitems = vibefs_le16_get(
	    &((const struct vibefs_hdr_btree *)n->bt_hdr.h_specific)->hn_nitems);
	for (i = 0; i < nitems; i++) {
		key = lvl > 0 ? vibefs_le64_get(&n->bt_u.ptrs[i].p_key) :
		    vibefs_le64_get(&n->bt_u.items[i].it_key);
		if (key < lo || (hi_set && key >= hi)) {
			error = bad(v, addr, VIBEFS_CHK_FIELD,
			    "key outside the range given by the parent");
			goto out;
		}
	}
	for (i = 0; i < nitems && error == 0; i++) {
		if (lvl == 0) {
			if (v->bv_rec != NULL)
				error = v->bv_rec(v->bv_arg,
				    vibefs_le64_get(&n->bt_u.items[i].it_key),
				    (const uint8_t *)n +
				    vibefs_le16_get(&n->bt_u.items[i].it_off),
				    vibefs_le16_get(&n->bt_u.items[i].it_size));
			continue;
		}
		key = vibefs_le64_get(&n->bt_u.ptrs[i].p_key);
		next = i + 1 < nitems ?
		    vibefs_le64_get(&n->bt_u.ptrs[i + 1].p_key) : hi;
		error = walk_node(c, v,
		    vibefs_le64_get(&n->bt_u.ptrs[i].p_child), (int)lvl - 1,
		    key, next, i + 1 < nitems || hi_set);
	}
out:
	vibefs_os_free(n, sizeof(*n));
	return error;
}

int
vibefs_bt_walk_iroot(const struct vibefs_bt_ctx *c,
    const struct vibefs_ino_btroot *r, const struct vibefs_bt_visit *v)
{
	const char *why;
	unsigned i, count, lvl;
	uint64_t next;
	int error = 0;

	if (vibefs_bt_iroot_check(r, &why) != VIBEFS_CHK_OK)
		return bad(v, 0, VIBEFS_CHK_FIELD, why);
	count = vibefs_le16_get(&r->ir_count);
	lvl = vibefs_le16_get(&r->ir_level);
	for (i = 0; i < count && error == 0; i++) {
		next = i + 1 < count ?
		    vibefs_le64_get(&r->ir_ptrs[i + 1].p_key) : 0;
		error = walk_node(c, v, vibefs_le64_get(&r->ir_ptrs[i].p_child),
		    (int)lvl - 1, vibefs_le64_get(&r->ir_ptrs[i].p_key), next,
		    i + 1 < count);
	}
	return error;
}

int
vibefs_bt_walk_block(const struct vibefs_bt_ctx *c, vibefs_baddr_t root,
    const struct vibefs_bt_visit *v)
{
	return walk_node(c, v, root, -1, 0, 0, 0);
}

int
vibefs_bt_lookup_iroot_cap(const struct vibefs_bt_ctx *c,
    const struct vibefs_ino_btroot *r, uint64_t key, uint64_t *found,
    void *rec, unsigned cap, unsigned *size)
{
	struct vibefs_bt_node *n;
	const char *why;
	vibefs_baddr_t addr = 0;
	unsigned i, count, lvl, sz;
	int error, pick = -1;

	if (vibefs_bt_iroot_check(r, &why) != VIBEFS_CHK_OK)
		return EBADMSG;
	count = vibefs_le16_get(&r->ir_count);
	lvl = vibefs_le16_get(&r->ir_level);
	for (i = 0; i < count; i++)
		if (vibefs_le64_get(&r->ir_ptrs[i].p_key) <= key)
			pick = (int)i;
	if (pick < 0)
		return ENOENT;
	addr = vibefs_le64_get(&r->ir_ptrs[pick].p_child);

	n = vibefs_os_alloc(sizeof(*n));
	if (n == NULL)
		return ENOMEM;
	for (;;) {
		lvl--;
		error = c->bc_read(c->bc_rctx, addr, n);
		if (error == EINVAL)
			error = EBADMSG;
		if (error != 0)
			break;
		if (vibefs_bt_node_check(n, c, addr, (int)lvl, &why) !=
		    VIBEFS_CHK_OK) {
			error = EBADMSG;
			break;
		}
		count = vibefs_le16_get(&((const struct vibefs_hdr_btree *)
		    n->bt_hdr.h_specific)->hn_nitems);
		pick = -1;
		for (i = 0; i < count; i++) {
			uint64_t k = lvl > 0 ?
			    vibefs_le64_get(&n->bt_u.ptrs[i].p_key) :
			    vibefs_le64_get(&n->bt_u.items[i].it_key);

			if (k <= key)
				pick = (int)i;
		}
		if (pick < 0) {
			error = ENOENT;
			break;
		}
		if (lvl > 0) {
			addr = vibefs_le64_get(&n->bt_u.ptrs[pick].p_child);
			continue;
		}
		sz = vibefs_le16_get(&n->bt_u.items[pick].it_size);
		if (sz > cap) {
			error = EBADMSG;
			break;
		}
		*found = vibefs_le64_get(&n->bt_u.items[pick].it_key);
		*size = sz;
		memcpy(rec, (const uint8_t *)n +
		    vibefs_le16_get(&n->bt_u.items[pick].it_off), sz);
		error = 0;
		break;
	}
	vibefs_os_free(n, sizeof(*n));
	return error;
}

int
vibefs_bt_lookup_iroot(const struct vibefs_bt_ctx *c,
    const struct vibefs_ino_btroot *r, uint64_t key, uint64_t *found,
    void *rec, unsigned *size)
{
	return vibefs_bt_lookup_iroot_cap(c, r, key, found, rec,
	    VIBEFS_BT_RECORD_MAX, size);
}
