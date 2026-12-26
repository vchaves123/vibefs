# Research: removing a disk or shrinking while the file system is in use

Done on 2026-12-24. The links were opened by research agents and a second agent checked the
main claims. Nothing was executed: this is reading of code and documentation.

## The three families of solution

| Family | How it works | Who uses it |
|---|---|---|
| Rewrite the pointers | Each block changes address and everything that pointed to it is fixed | btrfs (classic), bcachefs, HAMMER1, NetBSD LFS, F2FS, resize_ffs (unmounted only) |
| Forwarding table | The old address remains valid; a table says where the data is now | OpenZFS (disk removal), btrfs "remap tree" (experimental), NILFS2 (native), WAFL (defragmentation) |
| Mirror underneath | The block is copied with writes going to both places; the file system does not even notice | LVM pvmove, btrfs device replace, Aqueduct |

Vibe FS today uses the third when there is an empty region, and the first when there is not.

## Open source systems

| System | What it does, with the file system in use | License | Code |
|---|---|---|---|
| OpenZFS | Removes a whole disk (does not shrink a disk) | CDDL-1.0 | [vdev_removal.c](https://raw.githubusercontent.com/openzfs/zfs/master/module/zfs/vdev_removal.c), [vdev_indirect.c](https://raw.githubusercontent.com/openzfs/zfs/master/module/zfs/vdev_indirect.c), [vdev_indirect_mapping.c](https://raw.githubusercontent.com/openzfs/zfs/master/module/zfs/vdev_indirect_mapping.c) |
| btrfs | Removes a disk and shrinks | GPL-2.0 | [relocation.c](https://raw.githubusercontent.com/torvalds/linux/master/fs/btrfs/relocation.c), [volumes.c](https://raw.githubusercontent.com/torvalds/linux/master/fs/btrfs/volumes.c) |
| btrfs remap tree | The same, with a table; experimental, from Linux 7.0 on | GPL-2.0 | the same files ([article on the proposal](https://lwn.net/Articles/1021452/)) |
| bcachefs | Empties and removes a disk; does not shrink a disk | GPL-2.0 | [fs/data](https://raw.githubusercontent.com/koverstreet/bcachefs-tools/master/fs/data/migrate.rs) |
| HAMMER1 (DragonFly) | Removes a volume | BSD 3-clause | [hammer_volume.c](https://raw.githubusercontent.com/DragonFlyBSD/DragonFlyBSD/master/sys/vfs/hammer/hammer_volume.c), [hammer_reblock.c](https://raw.githubusercontent.com/DragonFlyBSD/DragonFlyBSD/master/sys/vfs/hammer/hammer_reblock.c) |
| NetBSD LFS | Shrinks while mounted | BSD | [lfs_vfsops.c](https://raw.githubusercontent.com/NetBSD/src/trunk/sys/ufs/lfs/lfs_vfsops.c), [lfs_kclean.c](https://raw.githubusercontent.com/NetBSD/src/trunk/sys/ufs/lfs/lfs_kclean.c), [man](https://man.netbsd.org/resize_lfs.8) |
| F2FS | Shrinks from the end; freezes in the final phase | GPL-2.0 | [gc.c](https://raw.githubusercontent.com/torvalds/linux/master/fs/f2fs/gc.c) |
| NILFS2 | Shrinks from the end | GPL | [nilfs-resize.c](https://raw.githubusercontent.com/nilfs-dev/nilfs-utils/master/sbin/nilfs-resize.c) |

These do not shrink while in use: ext4, XFS (only space already free at the end, experimental), Linux JFS, GFS2, OCFS2,
ReiserFS, HAMMER2, UFS.

For a BSD project: GPL and CDDL code serves only as a reference for ideas; nothing may be copied.

## The two most interesting designs

### OpenZFS: forwarding table

1. Stops allocating on the disk that is leaving.
2. A thread copies the occupied extents, in order of position, without looking at files.
3. It records an "old position → new place" table. No pointer is rewritten.
4. Frees that arrive during the copy have three cases: already copied, being copied, not yet copied.
5. After a crash, it resumes from where it stopped.

Costs: the table stays in memory forever; there is a routine that trims it when the data is deleted.
It does not work if there is raidz.

### btrfs: pointer rewriting, and the change to a table

The classic approach marks the source area as read-only, copies, and fixes each pointer using
"back references" (from each block to whoever uses it). It is slow and there are old reports of endless loops.
The "remap tree" proposal replaces this with a table. The proposal estimated up to 30 s, in the worst case, to
prepare a 1 GiB group.

## Articles and documents

- Macko, Seltzer, Smith, [Tracking Back References in a Write-Anywhere File System](https://static.usenix.org/events/fast10/tech/full_papers/macko.pdf), FAST 2010.
- Kesavan et al., [Storage Gardening](https://www.usenix.org/system/files/fast19-kesavan.pdf), FAST 2019: relocation through indirection in WAFL.
- Lu, Alvarez, Wilkes, [Aqueduct: online data migration with performance guarantees](https://static.usenix.org/events/fast02/full_papers/lu/lu.pdf), FAST 2002: how to limit the copy speed.
- Jiao et al., [The Design and Implementation of a Capacity-Variant Storage System](https://www.usenix.org/system/files/fast24-jiao.pdf), FAST 2024: compares three ways of shrinking, on SSD.
- Dilger, [Online ext2 and ext3 Filesystem Resizing](https://kernel.org/doc/ols/2002/ols2002-pages-117-129.pdf), OLS 2002: why not shrink.
- [XFS online fsck design](https://docs.kernel.org/filesystems/xfs/xfs-online-fsck-design.html): covers what is missing for XFS to shrink.
- [zpool-remove(8)](https://openzfs.github.io/openzfs-docs/man/master/8/zpool-remove.8.html) and the [original pull request for removal in ZFS](https://github.com/openzfs/openzfs/pull/251).

## What was not found

- Maximum pause time, measured or guaranteed, in any of them.
- A peer-reviewed article specifically about shrinking an ordinary on-disk file system.
- OpenZFS talks about disk removal: located, but not read.
