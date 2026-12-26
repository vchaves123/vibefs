# core/

Portable core of Vibe FS in C11: on-disk format, B+ trees, allocator,
directories, inodes, metadata cache and journal. It does not call the operating
system directly; everything goes through the OS layer interface.

In-memory inodes, attributes, orphan list and file data (read,
write, truncate, `fallocate`): `vibefs_inode.h` (interface),
`vibefs_inode.c`, `vibefs_file.c` and `vibefs_inode_priv.h` (internal).

Directories (`lookup`, create file, directory, symbolic link and device,
`link`, `unlink`, `rmdir`, `rename`, `readdir` with stable cookies) on top of the
inodes: `vibefs_dir.h` and `vibefs_dir.c`. One name lock per mount
(`ix_nslock`) serializes changes.

Operations for the core's clients (NetBSD, `rump_vibefs`, FUSE), with
POSIX credentials and permissions, open files, NFS identifiers,
`statvfs` and the read-only state of a disk that is leaving (R30): `vibefs_vfs.h`
(interface and rules) and `vibefs_vfs.c`.

Second copy of the critical metadata of region 0 (R31: system inode
block, region map and device table): where it lives, how it is written
(original, flush, copy, flush), how it is read (the valid copy with the higher version,
inode by inode) and the repair: `vibefs_crit.h` (rules) and `vibefs_crit.c`.
`vibefs_fs_read` and `vibefs_fs_write` of a critical block go through it;
`newfs` writes the copy, the read-write mount repairs it and `vibefs_check` verifies it.

`vibefsctl` is in `vibefs_ctl.h` and `vibefs_ctl.c`: `vibefs_scan` (groups the disks by `fs_uuid`, without writing), `vibefs_mount_grow` and `vibefs_grow_offline` (new disk and disk that has grown, with the write order described in the header), and `vibefs_recreate` (new identity, resumable); the daemon's control channel is in `os/user/vibefs_ctlsock.[ch]`.
