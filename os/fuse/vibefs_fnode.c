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
 * The nodes the kernel knows (see vibefs_fnode.h).
 */

#include <stdint.h>

#include "vibefs_fnode.h"
#include "vibefs_os.h"

#define FT_BUCKETS	256		/* power of two */

struct fnode {
	struct fnode	*fn_next;
	uint64_t	fn_id;
	uint64_t	fn_nlookup;
	struct vibefs_ic *fn_ic;	/* one reference, the table's */
};

struct vibefs_ftab {
	struct vibefs_vfs *ft_vfs;
	vibefs_ino_t	ft_root_ino;
	int		ft_export;
	vibefs_ftab_vget_fn ft_vget;	/* vibefs_vfs_vget; tests change it */
	vibefs_mutex_t	ft_lock;	/* a leaf; protects what follows */
	struct fnode	*ft_tab[FT_BUCKETS];
	unsigned	ft_count;
};

static unsigned
bucket(uint64_t id)
{
	/* Inode numbers differ in the low bits and in the region. */
	return (unsigned)((id ^ (id >> 13) ^ (id >> 32)) & (FT_BUCKETS - 1));
}

/* With ft_lock held. */
static struct fnode *
find(struct vibefs_ftab *t, uint64_t id)
{
	struct fnode *n;

	for (n = t->ft_tab[bucket(id)]; n != NULL; n = n->fn_next)
		if (n->fn_id == id)
			return n;
	return NULL;
}

/* With ft_lock held. */
static void
insert(struct vibefs_ftab *t, struct fnode *n)
{
	unsigned b = bucket(n->fn_id);

	n->fn_next = t->ft_tab[b];
	t->ft_tab[b] = n;
	t->ft_count++;
}

/* With ft_lock held. */
static void
unlink_node(struct vibefs_ftab *t, struct fnode *n)
{
	struct fnode **pp;

	for (pp = &t->ft_tab[bucket(n->fn_id)]; *pp != NULL;
	    pp = &(*pp)->fn_next)
		if (*pp == n) {
			*pp = n->fn_next;
			t->ft_count--;
			return;
		}
}

uint64_t
vibefs_ftab_nodeid(const struct vibefs_ftab *t, vibefs_ino_t ino)
{
	return ino == t->ft_root_ino ? VIBEFS_FUSE_ROOT_ID : ino;
}

int
vibefs_ftab_create(struct vibefs_vfs *v, int export_mode,
    struct vibefs_ftab **tp)
{
	struct vibefs_ftab *t;
	struct fnode *n;
	struct vibefs_ic *root;
	int error;

	*tp = NULL;
	error = vibefs_vfs_root(v, &root);
	if (error != 0)
		return error;
	t = vibefs_os_alloc(sizeof(*t));
	n = vibefs_os_alloc(sizeof(*n));
	if (t == NULL || n == NULL) {
		if (t != NULL)
			vibefs_os_free(t, sizeof(*t));
		if (n != NULL)
			vibefs_os_free(n, sizeof(*n));
		(void)vibefs_vfs_put(v, root);
		return ENOMEM;
	}
	t->ft_vfs = v;
	t->ft_root_ino = vibefs_vfs_ino(root);
	t->ft_export = export_mode;
	t->ft_vget = vibefs_vfs_vget;
	vibefs_mutex_init(&t->ft_lock);
	n->fn_id = VIBEFS_FUSE_ROOT_ID;
	n->fn_nlookup = 1;
	n->fn_ic = root;
	insert(t, n);
	*tp = t;
	return 0;
}

int
vibefs_ftab_destroy(struct vibefs_ftab *t)
{
	struct fnode *n, *next;
	unsigned b;
	int error = 0, e;

	for (b = 0; b < FT_BUCKETS; b++) {
		for (n = t->ft_tab[b]; n != NULL; n = next) {
			next = n->fn_next;
			e = vibefs_vfs_put(t->ft_vfs, n->fn_ic);
			if (e != 0 && error == 0)
				error = e;
			vibefs_os_free(n, sizeof(*n));
		}
		t->ft_tab[b] = NULL;
	}
	t->ft_count = 0;
	vibefs_mutex_destroy(&t->ft_lock);
	vibefs_os_free(t, sizeof(*t));
	return error;
}

/* Puts a reference of a node that stays, which cannot fail. */
static void
put_extra(struct vibefs_ftab *t, struct vibefs_ic *ic)
{
	int e = vibefs_vfs_put(t->ft_vfs, ic);

	if (e != 0)
		vibefs_os_log(VIBEFS_LOG_ERR, "fuse: dropping a reference "
		    "failed (errno %d)", e);
}

struct fnode *
vibefs_fnode_reserve(void)
{
	return vibefs_os_alloc(sizeof(struct fnode));
}

void
vibefs_fnode_release(struct fnode *spare)
{
	if (spare != NULL)
		vibefs_os_free(spare, sizeof(*spare));
}

int
vibefs_ftab_adopt(struct vibefs_ftab *t, struct vibefs_ic *ic,
    struct fnode *spare, uint64_t *idp)
{
	struct fnode *n, *nn = spare;
	uint64_t id;
	int error = 0;

	id = vibefs_ftab_nodeid(t, vibefs_vfs_ino(ic));
	if (nn == NULL)
		nn = vibefs_os_alloc(sizeof(*nn));
	vibefs_mutex_lock(&t->ft_lock);
	n = find(t, id);
	if (n != NULL) {
		if (n->fn_nlookup == UINT64_MAX)
			error = EOVERFLOW;
		else
			n->fn_nlookup++;
		vibefs_mutex_unlock(&t->ft_lock);
		vibefs_fnode_release(nn);
		put_extra(t, ic);
		if (error == 0)
			*idp = id;
		return error;
	}
	if (nn == NULL) {
		vibefs_mutex_unlock(&t->ft_lock);
		put_extra(t, ic);
		return ENOMEM;
	}
	nn->fn_id = id;
	nn->fn_nlookup = 1;
	nn->fn_ic = ic;
	insert(t, nn);
	vibefs_mutex_unlock(&t->ft_lock);
	*idp = id;
	return 0;
}

int
vibefs_ftab_get(struct vibefs_ftab *t, uint64_t id, struct vibefs_ic **icp)
{
	struct fnode *n;
	struct vibefs_ic *ic;
	int error;

	*icp = NULL;
	vibefs_mutex_lock(&t->ft_lock);
	n = find(t, id);
	if (n != NULL) {
		vibefs_ic_ref(n->fn_ic);
		*icp = n->fn_ic;
		vibefs_mutex_unlock(&t->ft_lock);
		return 0;
	}
	vibefs_mutex_unlock(&t->ft_lock);
	if (!t->ft_export || id == 0 || id == VIBEFS_FUSE_ROOT_ID ||
	    id == t->ft_root_ino)
		return ESTALE;
	/*
	 * An inode from a file handle. It is not put in the table: the
	 * kernel sends no forget for a node it has not counted, so a node
	 * made here would stay until the unmount. The caller holds vget's
	 * reference for the request; the lookup of "." that follows (if the
	 * handle is good) adopts the inode and counts it.
	 */
	error = t->ft_vget(t->ft_vfs, id, &ic);
	if (error != 0)
		return error;
	if (vibefs_vfs_ino(ic) != id) {
		put_extra(t, ic);
		return ESTALE;
	}
	*icp = ic;
	return 0;
}

void
vibefs_ftab_forget(struct vibefs_ftab *t, uint64_t id, uint64_t count)
{
	struct fnode *n;
	struct vibefs_ic *ic = NULL;
	int e;

	if (id == VIBEFS_FUSE_ROOT_ID)
		return;
	vibefs_mutex_lock(&t->ft_lock);
	n = find(t, id);
	if (n == NULL) {
		vibefs_mutex_unlock(&t->ft_lock);
		vibefs_os_log(VIBEFS_LOG_WARN, "fuse: forget of node %llu "
		    "that is not there", (unsigned long long)id);
		return;
	}
	if (count > n->fn_nlookup) {
		vibefs_os_log(VIBEFS_LOG_WARN, "fuse: forget of %llu lookups "
		    "of node %llu, which has %llu", (unsigned long long)count,
		    (unsigned long long)id, (unsigned long long)n->fn_nlookup);
		count = n->fn_nlookup;
	}
	n->fn_nlookup -= count;
	if (n->fn_nlookup == 0) {
		unlink_node(t, n);
		ic = n->fn_ic;
	}
	vibefs_mutex_unlock(&t->ft_lock);
	if (ic != NULL) {
		vibefs_os_free(n, sizeof(*n));
		e = vibefs_vfs_put(t->ft_vfs, ic);
		if (e != 0)
			vibefs_os_log(VIBEFS_LOG_ERR, "fuse: deleting node "
			    "%llu failed (errno %d)", (unsigned long long)id, e);
	}
}

unsigned
vibefs_ftab_count(struct vibefs_ftab *t)
{
	unsigned c;

	vibefs_mutex_lock(&t->ft_lock);
	c = t->ft_count;
	vibefs_mutex_unlock(&t->ft_lock);
	return c;
}

uint64_t
vibefs_ftab_lookups(struct vibefs_ftab *t, uint64_t id)
{
	struct fnode *n;
	uint64_t c = 0;

	vibefs_mutex_lock(&t->ft_lock);
	n = find(t, id);
	if (n != NULL)
		c = n->fn_nlookup;
	vibefs_mutex_unlock(&t->ft_lock);
	return c;
}

void
vibefs_ftab_set_vget(struct vibefs_ftab *t, vibefs_ftab_vget_fn fn)
{
	t->ft_vget = fn;
}

void
vibefs_ftab_set_lookups(struct vibefs_ftab *t, uint64_t id, uint64_t count)
{
	struct fnode *n;

	vibefs_mutex_lock(&t->ft_lock);
	n = find(t, id);
	if (n != NULL)
		n->fn_nlookup = count;
	vibefs_mutex_unlock(&t->ft_lock);
}
