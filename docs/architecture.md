# Vibe FS — Architecture document

Dec 5, 2026 · @Vicente

## Summary

Vibe FS is a POSIX file system for NetBSD and Linux (through FUSE), under the BSD license. It was designed for one machine at a time: there is no shared-disk cluster, nor is one planned.

- 64-bit addresses; files of up to 8 EiB.
- Several disks in a single file system, which grows and shrinks while mounted.
- Physical metadata journal, with data in ordered mode.
- Subvolumes that can be mounted individually (implementation removed on 25/12/2026; see "Subvolumes").
- Self-contained: the disks are enough to import it on another machine, with no external configuration file.

This document consolidates the architecture decisions made so far. It is a non-critical project, built a little at a time; for that reason there are no effort estimates.

## Requirements

All have been confirmed, except R10, which was postponed. "Format since 1" means that the structures already exist on disk since phase 1, even if the function comes later.

| ID | Category | Requirement | Phase | Status |
| --- | --- | --- | --- | --- |
| R01 | Resizing | Grow and shrink the file system while mounted, including adding and removing disks | 1 (grow); 2 (shrink) | Confirmed |
| R02 | Integrity | Metadata journal: recovery in seconds after a crash | 2 | Confirmed |
| R03 | Parallelism | Several servers mounting the same disks at the same time | — | Abandoned (25/12/2026) |
| R04 | Capacity | 64-bit addresses; files up to the `off_t` limit (8 EiB) and exabyte volumes | 1 | Confirmed |
| R05 | Capacity | Number of files with no limit fixed at `newfs` (inodes allocated on demand) | 1 | Confirmed |
| R06 | Capacity | Directories with millions of entries, logarithmic lookup and `readdir` that stays stable during changes | 1 | Confirmed |
| R07 | Capacity | Several disks, of different sizes, in one file system | 1 | Confirmed |
| R08 | Integrity | CRC32C checksum on all metadata, detecting blocks that are corrupted, swapped or from another file system | 1 | Confirmed |
| R09 | Integrity | A crash never leaves a block used by two files, nor a file pointing to garbage | 2 (with the journal); deferred freeing of blocks already applies in 1 | Confirmed |
| R10 | Integrity | `fsck` that checks and repairs | 2 | Done (journal, bitmaps and counters, link counts, `lost+found`; see `fsck_vibefs`) |
| R11 | Semantics | Full POSIX: permissions, hard and symbolic links, devices, FIFOs, sockets, atomic `rename`, deleted file still open | 1 | Confirmed |
| R12 | Semantics | Sparse files and preallocation (`posix_fallocate`) without writing zeros | 1 | Confirmed |
| R13 | Semantics | POSIX names: up to 255 bytes, any byte except `/` and NUL, byte-by-byte comparison. Windows compatibility is left to Samba | 1 | Confirmed |
| R14 | Semantics | Timestamps with 64-bit seconds and nanoseconds | 1 | Confirmed |
| R15 | Semantics | Provision for extended attributes: `xattr_root` and the `XATTR` flag reserved. POSIX or NFSv4 ACLs, if they come, will be xattrs | Reserved since 1 | Confirmed |
| R16 | Semantics | Exportable over NFS, with stable file identifiers (inode + generation + subvolume) | 1 | Confirmed |
| R17 | Performance | Extents; small files, links and directories inside the inode | 1 | Confirmed |
| R18 | Performance | TRIM on SSDs, when deleting files and on demand | 2 | Confirmed |
| R19 | Portability | Fixed little-endian format, working on any architecture | 1 | Confirmed |
| R20 | Performance | Data block configurable at `newfs` (4 KiB to 16 MiB); 4 KiB metadata block | 1 | Confirmed |
| R21 | Portability | FUSE driver on Linux, kernel module and rump on NetBSD 11, and its own tools | 1 | Confirmed |
| R22 | Evolution | New features through `compat`, `ro_compat` and `incompat` flags; an old driver never corrupts a newer disk | 1 | Confirmed |
| R23 | License | BSD license, with no code copied from Linux | All | Confirmed |
| R24 | Organization | Subvolumes: independent trees, mountable individually, sharing the free space | Format since 1; function removed on 25/12/2026 | Format reserved |
| R25 | Portability | Self-contained: the disks are enough to find all members and mount on another machine; protection against double mounting (multihost) | 1 | Confirmed |
| R26 | Protection | A whole disk in use shows up as a GPT partition of the Vibe FS type, with the file system name, so that it never looks empty; a partition or LV is used directly, without GPT; LUN and LV growth with everything mounted | 1 | Confirmed |
| R27 | Performance | mmap, direct I/O (O\_DIRECT) and Concurrent I/O (CIO), enabled by a mount option or by an inode flag | 1 (mmap and DIO); 2 (CIO) | Confirmed |
| R28 | Snapshots | Freeze for storage, LVM and fss snapshots; native read-only snapshots by redirect-on-write, with space reserved in the format | 2 (freeze); format since 1; native later | Confirmed (native postponed) |
| R29 | Snapshots | Snapshot by storage: freeze with a maximum time limit and a mark in the labels; vibefsctl recreate to mount copies, including on the same machine as the original; detection of duplicates and of incomplete copies | 1 (recreate, detection, format); 2 (freeze) | Confirmed |
| R30 | Availability | Survive the disconnection of a disk: a persistent I/O error leaves the system read-only; with the disk back, even under another device name, the system remounts and is used again | 1 (read-only and remount with `vibefsdebug check`); 2 (journal replay) | Confirmed |
| R31 | Integrity | Critical metadata of region 0 in two copies: on a single disk, the second far from the first (in the middle or at the end of the disk); with two or more disks, on different disks. A bad sector in this metadata, or the loss of region 0's disk, does not bring the system down | 1 | Confirmed |
| R32 | Security | Resistant to malicious images: disks that are mounted, checked or examined may have been tampered with to exploit the code. Every field read from disk is validated before use; no disk content may corrupt memory, crash the system, hang it in a loop or exhaust resources | 1 and 2 | Confirmed (audit and fuzzing in progress) |

## Design principles

- **One format, several phases.** Everything the future phases need on disk exists since phase 1, reserved or enabled by a flag. Evolving never requires reformatting.
- **Logical addresses.** Extents and inode numbers point to logical regions; the region map translates them to disk and position. Moving a region to another disk changes nothing above it.
- **A single generic B+ tree** for extents, directories, inode groups and system tables.
- **Every metadata block identifies itself:** magic, checksum, its own address and version. Every 4 KiB metadata block begins with the same 64-byte common header, including those of the bitmap and those of the vector system files; the exception is inode blocks, in which each inode identifies itself.
- **Checksum tied to the file system:** the CRC32C of every structure uses a seed derived from `meta_uuid` and is computed with the checksum field itself zeroed. A block or inode from another file system fails the checksum even without an `fs_id` field.
- **Version per block, not per log.** Replay is idempotent and remains safe when there are several logs, one per server.
- **Portable core, operating system only at the edge.**
- **Protection against disk failure is outside the file system:** hardware RAID or protected external storage. The exception is the critical metadata of region 0, which has two copies (R31).
- **The disk is hostile data (R32).** CRC32C and SipHash detect accidents, not tampering: whoever builds the image recomputes them all. Security comes from validating every field (limits, counts, levels, addresses, cycles, overlap), on reading and on every re-read from disk, with no assertion that the content can trigger.
- **What R32 does not promise.** The integrity of the data of a tampered image: one of its files may point to metadata blocks, or the bitmap may give them as free, and a write alters them. Whoever made the image could already put that content in it; what has to hold is that **every re-read from disk is validated like the first one**. Discovering the cross-link is the job of `vibefsck`.
- **The disks are self-sufficient.** No information needed to mount lives outside them.

### Lessons reused

| Origin | What came from it |
| --- | --- |
| JFS | Extents, B+ tree in directories, metadata-only journal |
| GPFS | Allocation regions, per-node logs, tokens, metanode, quorum with a tiebreaker disk, SCSI-3 PR fencing, sub-blocks (future) |
| ext4 and XFS | Feature flags, metadata checksums, inode groups with a free mask |
| ZFS | Import without external configuration, multihost protection, per-subvolume properties |
| FFS and WAPBL (NetBSD) | Tool conventions and integration of the journal with the buffer cache (for study) |

## On-disk format

All integers are little-endian (R19). Operating system values never go to disk raw: inode flags, `rdev` and types have their own encoding, fixed here, and the OS layer translates.

### Magics

Each type of structure has a magic of 4 ASCII characters, written in that order and readable in a hexdump. The format version starts at 1.

| Structure | Magic |
| --- | --- |
| Superblock | `VIBE` |
| Member list block | `VMEM` |
| Region header | `VREG` |
| Bitmap block | `VBMP` |
| B+ tree node (the tree is given by the "type" field) | `VBTN` |
| Vector system file block (the file is given by the "type" field) | `VSYS` |
| Inode | `VINO` |
| Heartbeat slot | `VHBT` |

### Units

| Unit | Size | Note |
| --- | --- | --- |
| Metadata block | 4 KiB, fixed in phase 1 | Unit of addressing and of the bitmap. The superblock has a field for up to 64 KiB in the future |
| Data block | 4 KiB to 16 MiB, power of 2, chosen at `newfs`, default 4 KiB | It only requires that each data extent start aligned to it and have a size that is a multiple of it. System file extents and tree nodes are metadata: 4 KiB unit, without this alignment |
| Inode | 512 bytes | 8 per metadata block; size recorded in the superblock |
| Region | 256 MiB to 64 GiB, power of 2, default 1 GiB | Minimum of 64 data blocks per region; the last one of each disk may be smaller |

### Addresses

- **Block address (64 bits):** logical region number in the high 32 bits and the 4 KiB block within the region in the low 32 bits.
- **Inode number (64 bits):** logical region number in the high 32 bits, then the block within the region and the position of the inode in the block (3 bits).
- Since both are logical, moving an entire region to another disk changes no address or inode number.

### Layout of each disk

When it receives a whole disk, Vibe FS occupies it inside its own GPT partition, created by the tools; on a partition or an LV, it occupies the device from the first byte, without GPT (see "Partitions and LVs"). Vibe FS addresses count from the start of the partition or volume. The table below is that of the whole disk; without GPT, the first and last rows are absent.

| Position | Content |
| --- | --- |
| Disk, 0 to 1 MiB | Protective MBR, GPT header and entries |
| Partition, 0 to 64 KiB | Free, for boot |
| Partition, 64 KiB to 128 KiB | Primary label: superblock and member list |
| Partition, 128 KiB to 1 MiB | Reserved |
| Partition, from 1 MiB on | Regions of the disk, each one starting aligned to max(1 MiB, data block) |
| Partition, last 64 KiB | Backup label |
| Disk, end | Backup copy of the GPT |

### Protective GPT

As in GPFS, every disk used by Vibe FS appears to any tool as an occupied partition, never as an empty disk. This prevents someone from using the disk without knowing that it belongs to a file system.

- When `newfs_vibefs` or `vibefsctl` receive a whole disk, they themselves write a complete GPT, with the standard table of 128 entries and a single partition. It starts at 1 MiB and ends at the last 1 MiB boundary before the backup copy of the GPT.
- **Partition type:** `340CE0FB-831E-4607-98EB-45A4EB1CB6D5`, Vibe FS's own GUID.
- **Partition GUID:** the disk's `dev_uuid`, the same identity as in the Vibe FS label.
- **Disk GUID:** random, generated at `newfs` and again at `recreate`.
- **Partition name:** `vibefs:<file system name>`. `gpt show`, `lsblk`, `fdisk` and `parted` show whom the disk belongs to. GPT limits the name to 36 characters; therefore the file system name has at most 29 characters, from `[A-Za-z0-9._-]`.
- **Logical sector:** that of the disk, reported by the operating system; in image files, 512 bytes by default, or 4096 by option.
- `vibefsctl scan` filters candidate disks by GPT type before reading labels.
- Images in files are for testing and are treated as a whole disk.

### Partitions and LVs

Decision of 25/12/2026, which replaces that of 18/12 ("always the whole disk"): Vibe FS also works on a partition or a logical volume, and there a GPT makes no sense. The tools decide according to the device they were given:

- **Whole disk** (disk, LUN, multipath, MD, loop, image file): writes the GPT, as above.
- **Partition or volume** (on Linux, a kernel partition or a device mapper volume that is not multipath; on NetBSD, a wedge, a `dm` volume or a disklabel partition other than the whole-disk partition): uses the device directly, without GPT.

Without GPT:

- The primary label is 64 KiB from the start of the device and the backup one is in the last 64 KiB of the size that the **primary records** (`sb_dev_size`). This way a volume that has been enlarged, and not yet grown by `vibefsctl grow`, still opens. Limitation: if the volume has been enlarged and the primary is damaged, the backup is not looked for in the old place; and, if the volume once held a larger system and was later shrunk, formatted and enlarged again, the backup of the old system may be at the new end and be accepted when the primary of the new one fails.
- The member list keeps the old size of the volume until the new regions are recorded: that is how an interrupted grow is planned again.
- On opening, a valid label at 64 KiB of the device says that there is no GPT; a GPT that still appears is an old leftover and is ignored.
- **Grow** (`lvextend` and then `vibefsctl grow`, mounted or not): it first writes the backup at the new end, then the primary with the new size, and only then zeros the old backup. Only after that do the new regions come in, in the normal grow order.
- **Formatting** erases the start of the volume (up to the label), so that an old GPT, label or superblock is not valid afterwards. Without `-f`, the tool refuses a device with a Vibe FS label, a partition table or another recognized file system (ext2/3/4, XFS, btrfs, F2FS, NTFS, FFS, swap, LVM, LUKS, Linux RAID).
- Tools that do not know Vibe FS may show the volume as empty. That is the price of having no GPT; `vibefsctl scan` recognizes it.
- The disks of one file system may be mixed: whole disks, partitions and LVs.

### Layout of a region (example with 1 GiB)

| Block | Content |
| --- | --- |
| 0 | Region header |
| 1 to 9 | Space bitmap: 1 bit per 4 KiB |
| 10 onward | Anything: data, inode groups, B+ tree nodes |

Each bitmap block has the 64-byte common header and covers 4032 × 8 = 32,256 blocks. The number of bitmap blocks is what is needed to cover the whole region: 9 in a 1 GiB region, 521 in a 64 GiB one. The bits left over in the last bitmap block correspond to nothing and are marked as used.

The bitmap always occupies the space of a full region, even in the last region of a disk, which may be smaller. This way that region can be extended when the disk grows. The last region only exists if at least 64 data blocks fit in it before the backup label.

The alignment of data extents to the data block counts from the start of the region; since regions start aligned on the disk, this is equivalent to physical alignment.

The region header holds: magic, checksum, logical number, version, state, type (reserved), owner (reserved), free blocks, free inodes, hint of the largest free run and root of the inode group tree.

**Region 0** holds the system inodes: free space summary, device table, subvolume table, orphan list, log table, node table and heartbeat area.

## Superblock, label and flags

Every disk carries the complete superblock in the primary label and in the backup one. At mount, the one with the highest generation and a valid checksum prevails.

### Superblock (4 KiB, with checksum)

| Group | Fields |
| --- | --- |
| Identity | magic, format version, `fs_uuid`, name (up to 29 characters), creation date, meta\_uuid (fixed stamp recorded in the metadata) |
| Geometry | metadata block, data block, region size, inode size |
| Features | `compat`, `ro_compat` and `incompat`, 64 bits each |
| Roots | inodes of the free space summary, the device table, the subvolume table, the orphan list and the log table. Reserved: node table, heartbeat area, quotas |
| State | clean or dirty, superblock generation, global inode generation counter, directory hash seed (128 bits), current snapshot epoch (reserved), dates and mount count |
| Storage copies | Freeze mark (64-bit identifier, date, machine, text); origin of the copy (fs\_uuid of the original, freeze identifier, date) |

### Per-disk part of the label

- `dev_uuid`, index and size of the disk.
- Current physical position of region 0.
- The extents of the region map of this disk (up to 8).
- **Member list:** UUID, index and size of all the disks in the set, up to about 1,900 disks. Even if region 0's disk is missing, the scan says exactly which disks are missing.
- UUID of the machine that mounted last (multihost protection).

### Known feature flags

| Flag | Type | Meaning |
| --- | --- | --- |
| `LOG` | incompat | There is a journal; a driver without journal support does not mount. Every file system has a journal: without this bit (made by an earlier version) it is refused |
| `RECOVER` | incompat | The journal needs replay before mounting |
| `CLUSTER` | incompat | Reserved (it was the cluster mode, abandoned); the driver does not mount |
| `SUBVOL` | ro\_compat | The system has or had subvolumes; whoever does not implement them (including the current version) only mounts it read-only and does not write to the disks |
| `XATTR` | ro\_compat | Reserved for extended attributes |
| `MULTIHOST` | compat | Active heartbeat against double mounting; on by default at `newfs` |

## Regions and allocation

The region is the unit of allocation and the unit that moves when the file system is shrunk.

### Region map

In memory a vector indexed by the logical region number, with 32-byte entries, built at mount from the maps of the disks (below).

| Field | Content |
| --- | --- |
| Disk | Index in the device table |
| Physical position | Where the region starts on the disk |
| Size | In 4 KiB blocks |
| State | Active, draining or retired |
| Type | Reserved: mixed, metadata only or data only |

### Per-disk region maps

Decided on 29/12/2026, to remove the growth ceiling. It replaced a single region map vector sized by `newfs`, and nothing of the old layout is read (no compatibility).

**Region numbers.** One sequence for the whole file system, with no range per disk: a new region takes the lowest free number, so the numbers of retired regions are used again. A region moved to another disk (removal) keeps its number. Every map entry carries its number, and all maps are read at mount, so nothing has to be derived from the number. The numbers stay dense, and the tables in memory stay flat vectors.

**One map per disk, at a fixed place.** Each disk has its own region map, held in its first physical region (the one that starts at the first region position of the disk, whatever its number). One 32-byte entry per region that lives on the disk, carrying the region number. Room is reserved when the disk joins, with slack for the disk to grow (1 MiB describes about 32 000 regions). The per-disk part of the superblock records where the map is, so there is no central table; the first region is the one whose entry is at the first region position. If a disk grows past the slack, its map gets another extent (up to 8), also recorded in the per-disk part. Each map block has a second copy on the same disk, far from the first, with its place also in the per-disk part: a lost disk takes its regions with it, so its map needs no copy elsewhere. The first region of a disk does not move while the disk is a member.

**Moving a region (removal).** Each entry carries a sequence number. The switch is a single write, in the map of the destination disk, of an entry with the number of the moving region and a higher sequence; if two maps name the same number, the higher sequence wins and the other is stale.

**What stays in region 0**, with a copy on another disk: the system inodes and the device table.

**Mount.** Superblock of every disk, then each disk's map (disks can be read in parallel), then the number-to-place table in memory.

**Device table.** Made by `newfs` at its largest size, so that it never grows.

**Region size.** `newfs` uses 1 GiB up to 4 TiB per disk and above that doubles it until the disk has at most 4096 regions (the option that chooses the size still applies). The ceiling of about 4 million regions per file system stays.

**Map blocks and extents.** The label lists up to 8 extents, each with the physical positions of the two copies and the number of blocks of one copy. A map block is a system file block with 126 slots of 32 bytes: region number, size, position, state, type, target disk of a move, sequence, progress. Its header carries its index in the map and the disk; the two copies are the same bytes. The first extent has room for four times the regions of the disk (at least 8 blocks): copy A follows the header and bitmap of the first region, copy B is at the end of that region, and both are marked in use in its bitmap. A later extent, made when a grown disk needs more room, is outside of every region: copy A at the start of the new space, copy B at its end. It is formatted before any label lists it.

**Writing the maps.** A block is written to copy A, flushed, then to copy B, flushed; on read the valid copy with the higher version counts. A change of the map in memory goes to the disks in three passes: changed entries in place, then new entries (on every disk), then the removal of the slots that no longer count (on every disk). A read-write mount rewrites a bad or older copy and removes stale slots before anything else is written. A number that no map has is a region that is gone.

**Grow and its commit.** The labels are what commits a grow. The slots of the new regions are written before them, marked with the low byte of the grow count that those labels will carry (`sb_grow_seq`, in the type field of the slot, never zero). A slot with a mark that the superblock does not have yet counts for nothing, so a grow that stopped before the labels added no region; the next read-write mount removes such slots. The marks are cleared by the next write of the maps: the next read-write mount, or the next grow before its own labels.

**Removal and the first region.** A first region is never the empty slot that another region takes. When the first region of the leaving disk moves, its map stays behind: the blocks it took there are recorded in the progress field of the entry of the region that is left in that place, freed after the switch (or at the next mount) and only then is the region used again.

### Volume layer (decided on 29/12/2026, not implemented)

This section is the target design. The rest of this document describes what the code does today.

**Two layers.** A volume layer, like a volume manager underneath the file system, holds everything that controls regions: labels, member list and region maps. It lives outside every region and is read without reading any region. The file system layer lives inside regions: region headers and bitmaps, inodes, trees, data, journal and free space summary.

**Names (as in AIX).** A PP (physical partition) is the place of a region on a disk. An LP (logical partition) is the logical region number that addresses use.

**One map per disk.** Each disk has its own map, which describes only that disk and never uses space on another one. A single map spread over the disks was rejected: it could block the removal of a disk whose space holds part of another disk's map.

**Ranges, not one line per region.** A map record says "from this LP, this many, at this PP", with a sequence number. The size of a map follows fragmentation, not the size of the disk: a new disk is one record. A free PP is a gap between ranges.

**Layout of a disk.** The two copies of the map are far apart and outside every region:

```
[boot gap][label][map copy A] PP PP ... PP [map copy B][backup label]
```

Copy A uses the space between the label and the first PP (896 KiB today); a 512 KiB copy holds about 32 000 records of 16 bytes. In the worst case there is one record per PP, so a very fragmented disk above about 31 TiB, with 1 GiB PPs, needs a reorganization. A reorganization splits ranges before it merges them, so spare records are kept for it, and an operation that would overflow the map is refused.

**Reorganization of PPs.** Moves PPs so that ranges merge, with the file system in use. It is optional: the map works fully fragmented. Without a free PP, the least full region of the disk is first emptied by moving its files, and its PP is the working slot.

**LP numbers are contiguous,** from 0 to the end, as in a logical volume: shrinking removes the highest LPs. Removing a disk is:

1. shrink the file system, emptying the highest LPs by moving files;
2. move the LPs of the leaving disk, which keep their numbers, to the PPs just freed;
3. take the disk out.

This costs more than copying whole regions, so moving files has to become fast. Step 1 alone is the in-place shrink.

**Growing a disk** adds PPs at its end. Copy B moves to the new end: the new copy is written, then the labels, and only then is the old place used.

**Power loss.** The volume layer does not use the file system journal, so every change it makes has to be safe by itself.

**Open points.**

- A journal of its own for the volume layer, or not.
- Where the device table goes (today in region 0).
- Whether the last PP of a disk may be shorter. If it may, its LP stays short wherever it moves, and needs a list of exceptions.
- Where the state of moves under way is kept (state, target, progress), since a range record has no room for it.

### Free space summary

A system file of its own, separate from the region map: a vector indexed by the logical region number, with the free blocks, free inodes and largest free run of each one.

The summary is only a hint and does not go through the journal. The official counters are in the header of each region. If the system crashed dirty, the summary is recomputed at mount. This avoids every allocation writing to a contended block.

The summary file has the blocks `newfs` gave it (one for each 256 blocks of region 0, at most 32, and at least enough for the regions made); regions past them have no entry and their counters are read from their headers.

It is kept outside the region map because a block written in place, without the journal, cannot also contain data that goes through the journal: the write would take to disk changes not yet committed.

### Device table

For each disk: `dev_uuid`, index, size and state. The path (`/dev/wd1`) is not recorded; the disk is recognized only by the UUID.

### Double copy of the critical metadata of region 0 (R31)

Region 0 holds what describes everything else. Three of its structures are **critical**, because without them the remaining disks cannot even be described:

1. the **system inode block**: the block of the first inode group of region 0 that holds the eight system inodes (slots 0 to 7: the inode map, a spare, free space summary, device table, subvolume table, orphan list, log table, node table and heartbeat area). It carries the roots of the subvolume and orphan trees and the extents of the vector files;
2. all the blocks of the **device table**;
3. the index of the inode map.

The region maps are not in this copy: each has its two copies on its own disk.

The following are not critical, and therefore have no copy: the free space summary (it is only a hint, recomputed); the nodes of the subvolume, orphan and inode group trees and the inode groups themselves (the trees are copy-on-write and the nodes change place on every write, which would call for a second tree); the header and bitmap of region 0 and the heartbeat area. For this reason R31 guarantees that, **if region 0's disk or a sector of those structures is lost, the file system is still described** (the regions of the disks that are there, disks, where each system file is): it opens with `-o degraded`, read-only, and `vibefsdebug` shows and checks what is left. What physically lives in region 0 (the root directory, the subvolume table, its inode groups) is still on the disk that was lost and gives an I/O error; recovering that depends on `fsck_vibefs` and a journal, and is outside this stage.

**Where the second copy is.** In a range of consecutive blocks in the last blocks of the **last region of the last disk**. With two or more disks, that is a disk other than that of region 0, which is born on the first. With one disk and more than one region, it is a region other than 0, at the end of the disk. With a single region, it is the end of region 0, the end of the disk, far from its start, where the originals are. The superblock points to the range by **disk and physical position** (`crit_dev`, `crit_pos`, `crit_blocks`), and not by logical address, because resolving a logical address would require a region map, which may be on a disk that is not there; the label of any disk is enough to find it, as happens with region 0. The blocks of the range are marked as in use in the bitmap of the region they are in, and `vibefsdebug check` counts them as belonging to the copy. With a data block larger than 4 KiB, the range occupies the last 4 KiB blocks of the region and the rest of the last data block is left for metadata, as already happens at the start of region 0.

**What the range holds.** Block *i* of the range is the copy of critical block *i*, in this order: the system inode block, the blocks of the device table in file order and the blocks of the inode map index. The copy has **the same bytes** as the original, so each block checks itself wherever it is (magic, checksum, own address, `fs_id`, owner, type and position in the file) and the range needs no directory of its own: the system inodes, which are its first block, say where the others came from. That is why these files must have all their extents inside the inode (up to 14) and in region 0. The device table is made at its largest, so none of them ever grows.

**Write rule.** Writing a critical block is: original, flush of its disk, second copy, flush of that one's disk. The write only returns with both on stable storage. At every instant before that, at most one of the copies is being changed and the other holds a complete block, so a crash, or a write cut off in the middle of a block, never leaves both invalid. If either of the two writes fails, the error is returned and the cache keeps the block dirty to try again; if the disk of the copy is missing, the write is refused (`ENXIO`), because a critical block written only once would not survive. The other blocks pay nothing: one write, without flush.

**Read rule.** Both copies are read. The one that passes the checks prevails; if both pass, the one with the **higher version** (the version in the block header, or that of the inode), and on a tie the original. The inode block is judged **inode by inode**, because each inode has its own checksum and version: the result may combine inodes from one copy and from the other. A copy that does not pass, or that cannot be read, is ignored as long as the other passes. If neither passes, what could be read is returned (the caller refuses the block, like any damaged block) or the I/O error.

**Repair.** At a read-write mount, after the labels are made dirty and before the cache exists, and in `vibefsdebug critical -r`, the copy that lost (invalid, unreadable or with a lower version) is rewritten from the one that won, **original first**, each write with a flush, so that the copy that is changing is never the only good one; after a failure on one copy the other is not touched. Failure to rewrite does not prevent the mount (it goes to the log, and the system carries on with one good copy); a block that is bad in both copies refuses the read-write mount (`EIO`), which `-f` forces. A read-only mount writes nothing and does not repair. `vibefsdebug check` reports each bad copy, the divergence between valid copies, the block that is bad in both, the range outside any region or on top of another structure, and the range on region 0's disk when there is another disk.

**Locks.** No new lock: the description of the range is read at open and afterwards only consulted, and the only ones that write a critical block are the cache writer, which writes one block at a time, and the mount repair, which runs before the cache exists; the two never write the same block at the same time. A read that crosses a write in progress sees the old block, the new one or a copy that does not pass the checks, and in all cases the other copy is intact. The lock order (summary, region, pending, cache locks) does not change, and the critical code takes none of them. The allocator does not change: the range is marked in use in the bitmap and it never offers it.

### Free space

- Per-region bitmap, 1 bit per 4 KiB. Fixed size, easy to check and to match with the block journal.
- The hint of the largest free run in the header avoids scanning the bitmap for contiguous space.
- A freed block only becomes available again after the transaction that freed it has reached the disk (R09). The holding until the transaction is on disk is described in "Allocator".

### Inodes

- There is no fixed table (R05). Inodes are born in groups of 64, or 32 contiguous KiB, allocated like any other block.
- Each region has a tree of groups: the key is the start of the group and the value is a 64-bit mask of the free inodes.
- A completely free group returns the space to the region.
- Each allocated inode receives its generation from the global counter of the superblock. This way, a reused inode number never repeats an old generation, and an NFS client with a stale handle receives `ESTALE`.
- A freed inode stays on disk in the free form (mode 0), with the same generation.

### Allocator policy

- A new directory goes to the region with the most free space.
- Files and their inodes go in the parent directory's region, in the same inode groups, to keep everything close.
- **Reserve.** The allocator keeps a reserve that file data never uses: 1/256 of the active regions, between 1 MiB and 1 GiB and at most 1/8 of the total (computed at mount and again when the disk grows; it is not in the format). In a file system that writes the new tree before releasing the old one, deleting a file, truncating and the repair by `fsck_vibefs` (phase 2) need free blocks precisely when the disk is full. Metadata may use the reserve; creating a name or inode (`create`, `mkdir`, `mknod`, `symlink`, `link`) returns `ENOSPC` when only the reserve remains, so that a sequence of creations does not eat it up. `statvfs`: `bfree` is what is really free and `bavail` is `bfree` minus the reserve (zero on a full disk), like FFS's `minfree`. Tests that count every block mount with `ma_no_reserve`.

### Allocator

The allocator exists only in a read-write mount and works on top of the metadata cache.

- Space search: the first free run starting from a target, wrapping around the region. If there is a run of the requested size, it is used; otherwise, the largest run that is not below the requested minimum.
- Choice of region: first the target's region. If it does not have the space, the disk: the target's, unless another is 10 percentage points or more freer; without a target, the one with the highest free **percentage**. On it, the active region with the most free blocks; on a tie, the one with the lowest number.
- **Balance between disks.** What counts is the free percentage of each disk, not the bytes (a small disk is not passed over for being small). A new directory goes to the disk with the highest free percentage. A new file keeps its inode next to the parent directory, and the data too, unless that disk is 10 percentage points or more fuller than the emptiest one: then the data goes to the emptiest. Subsequent blocks of a file stay next to the previous ones. With a single disk, none of this applies. The measurement of the disks is redone every 64 files, after 1% of the smallest disk has been written, when the region map changes and at every mount; nothing changes in the format. Data already written is not moved.
- Data always occupies whole, aligned data blocks. With a data block larger than 4 KiB, a metadata block goes first to an already partly used data block, so as not to break up whole data blocks.
- For each bitmap block, the allocator keeps in memory how many free bits it has and skips the full ones without reading them.
- Deferred freeing: a freed block only becomes free after the next `sync` that wrote everything, which took to disk the change that stopped pointing to it. Exception: a block allocated and freed with no block having gone to disk in the meantime becomes free immediately, because nothing on disk can point to it.
- Out of space, but with pending blocks, the allocator does a `sync` and tries again.
- Accounting of pending blocks: a run of blocks taken from the pending list to be freed remains counted as pending (`a_pending`) and as "being freed" (`a_inflight`) until it is handed to the bitmap; if the handover fails, it goes back to the list. `sync` is a barrier: after handing over what it can, it waits until no thread has blocks being freed, so that, when it returns, everything that was pending before it is already free (or is still on the list, if it failed). Without this, one thread's `sync` could return while another still held blocks that it should have freed, and the count of pending and free blocks would be momentarily wrong.
- Returning an inode: `vibefs_alloc_free_inode` rewrites the inode's block as free and clears the group bit; `vibefs_alloc_abandon_inode` clears only the bit, with no I/O on the block, for an inode that has just been allocated and whose block could not be written.
- A crash loses the pending blocks: they remain marked in use with no owner. This is harmless, and `vibefsdebug check` reports it.
- Inode generation: every inode allocation takes the next value of the global counter. The superblock holds a ceiling, reserved in batches of 65536 (adjustable at mount) and written to the labels before any generation of the batch is handed out. On a clean unmount, the superblock holds the next value; after a crash, the counter resumes from the ceiling.
- Free space summary: kept in memory and written only at `sync` and at unmount. On a mount forced after a crash, it is rebuilt from the region headers.
- A region header that disagrees with its bitmap is corrected from the bitmap the first time the region is used.
- The blocks that the inode group tree stops using are only freed after the region header, which points to the new root, has gone to the cache. If the header could not be written, those blocks are lost, as in a crash.
- A damaged block of the free space summary is rebuilt in full, from memory, at the next `sync`.
- When a whole inode group is returned, its blocks are only freed after the region header has gone to the cache, like the tree nodes.
- Read or write error while working on a region: a transient error (no memory, I/O failure) does not mark the region as damaged, and the space search moves on to the next region; a region whose counters could not be read at mount is only used if no other has space, and using it reads the counters. The group tree is copy-on-write and only switches root when the whole change finishes, so a change that failed without switching the root does not leave the region damaged (already written node blocks may be left over, which a `vibefsdebug check` recovers). A change that has to be undone after it was made (the generation could not be given, the inode could not be written) is undone in the tree, and the region now points to the root the tree has now, with the header rewritten before the nodes of the two changes are freed. A node unreadable because it is damaged on disk, a root that changed in a change that failed, an undo that fails, or a bitmap that does not go back to what it was: the region is not used again until the next mount. A region found damaged when loaded counts the same way. The blocks that could not be freed are lost until a `vibefsdebug check`.
- Locks: one per region, covering header, bitmap and inode group tree; a global one for the summary and another for the generation counter. The allocator never holds two region locks at the same time.

## Inodes

Each inode is 512 bytes: 192 of header and 320 of data area.

### Header (192 bytes)

| Offset | Field | Bytes | Note |
| --- | --- | --- | --- |
| 0 | magic | 4 | Identifies the inode |
| 4 | CRC32C checksum | 4 | R08 |
| 8 | the inode's own number | 8 | Detects an inode written in the wrong place |
| 16 | version | 8 | Counter that goes up on every change; used in journal replay |
| 24 | generation | 8 | NFS identifier (R16); 64 bits, so that the global counter does not wrap around |
| 32 | mode (type + permissions) | 2 |  |
| 34 | data area format | 1 | See table below |
| 35 | reserved | 1 |  |
| 36 | flags | 4 | Own encoding of the user and system flags (immutable, append-only, nodump etc.), translated to NetBSD's `chflags` and Linux attributes |
| 40 | uid and gid | 4 + 4 | 32 bits each |
| 48 | nlink | 4 |  |
| 52 | internal flags | 4 | Vibe FS's own flags, such as `CIO` and `SYSTEM` |
| 56 | size in bytes | 8 | Up to 8 EiB (R04) |
| 64 | blocks used | 8 | In units of 4 KiB |
| 72 | atime, mtime, ctime, btime | 4 × 12 | Seconds (64 bits) + nanoseconds (32 bits) |
| 120 | rdev | 8 | Device files: major and minor, 32 bits each |
| 128 | parent inode | 8 | Exact for directories; a hint for files (first parent, if there are hard links) |
| 136 | `xattr_root` | 8 | Reserved (R15) |
| 144 | epoch of the last copy | 8 | Reserved for snapshots; zero = no snapshot |
| 152 | `subvol_id` | 4 | R24 |
| 156 | reserved | 36 | Slack for quotas and project |

### Data area formats (320 bytes)

| Format | Use |
| --- | --- |
| Inline | File, symbolic link or directory of up to 320 bytes stored in the inode itself |
| Extents in the inode | 8-byte header and up to 13 extents |
| Extent tree | Root of the generic B+ tree |
| Directory tree | Root of the name tree |

### Extent (24 bytes)

| Field | Bytes | Content |
| --- | --- | --- |
| Offset in the file | 8 | In units of 4 KiB |
| Address | 8 | Logical: region + block |
| Length | 4 | In units of 4 KiB, up to 16 TiB per extent |
| Flags | 4 | 8 bits of flags, including "unwritten" (preallocation of R12 and large data blocks partially written); 24 bits reserved for the birth epoch, used by snapshots |

- A stretch without an extent is a hole and reads as zeros (sparse file).
- With a large data block, writing 4 KiB in the middle of a new block does not require reading and rewriting anything: the whole block is allocated and the rest is marked as "unwritten".
- A file too small to be inline but smaller than the data block occupies a whole data block. Sub-blocks, as in GPFS, are left for a future flag.

### Deleted files still open

They go into the orphan list (system B+ tree). After a crash, the mount frees these files. So do deleted files whose blocks do not go in one transaction. Huge truncations that did not finish are also recorded there and resume on their own.

- **Record:** key = inode number; value = operation (1 = delete, 2 = truncate), 4 reserved bytes and one argument (for truncate, the final size). The list is the system tree of the `sb_orphans` root; the `i_blocks` of that root's inode counts the nodes.
- **Delete:** a file with no links (`nlink == 0`) that remains open gets the "delete" record (`vibefs_ic_orphan`). The last reference frees the data, then the inode and finally removes the record. The record is only written with `nlink == 0`. This also applies to a removed directory (`rmdir`) that remains open: it stays with `nlink == 0`, all name operations in it give `ENOENT`, and the last reference frees the tree nodes (if any) and the inode. If a reference is released while others remain and the file no longer has links, `vibefs_ic_put` writes the record at that moment (only once), because whoever is left with the last reference may be the one that deletes, and a crash before that must not leak the file. A read-only mount never deletes or writes: the last reference only forgets the inode (without leaving it in memory) and the record stays for the next read-write mount.
- **Truncate:** shrinking a file with much to free first writes the "truncate" record (if it cannot be written, the truncation fails with that error and changes nothing). The record is removed when the freeing ends. If the truncation fails before the size is set, the record goes too: what returned an error to the caller cannot be done later, because it would cut off data written since then. While the record is there the inode remembers it (`ic_trec`; one that left the memory in that state is looked up in the list when it is read again), and nothing makes the file bigger before the freeing ends and the record is gone. If the file becomes a delete orphan in the middle, the "delete" record replaces the truncate one.
- **Mount:** a read-write mount walks the list and completes each operation. A "delete" record whose inode still has links, a record of a free inode, of a system inode, of "truncate" on a directory or of an unknown operation is discarded with a warning, without touching the inode; a "delete" record of a directory without links deletes the directory like that of a file. Unmount repeats the pass if no inode remains in use in memory. A read-only mount does not touch the list.
- **Check:** a "delete" record whose inode has `nlink != 0`, or a "truncate" record on an inode that is not a file, is a problem. With a "truncate" record the file may have written extents beyond its end. A file or directory without links and with a record is not a problem.

### In-memory inode layer and file data

It is in `core/vibefs_inode.[ch]` and `core/vibefs_file.c`, without depending on the operating system; the VFS (and the directories) use only this interface.

**In-memory inode (`vibefs_ic`).** One table per mount (hash by inode number) holds one copy of the inode per number, with reference counting. `vibefs_ic_get` reads through the cache, checks the inode (checksum, number, mode, format, size, counts) and refuses: mode 0 (`ENOENT`, free inode), system inode (`EPERM`), number outside the region or the group (`EINVAL`) and damaged inode (`EBADMSG`). `vibefs_ic_get_gen` returns `ESTALE` if the generation differs or if the file no longer has links (stale NFS handle). Two threads asking for the same inode wait for the same read. The last `vibefs_ic_put` of an inode with `nlink == 0` deletes the file (data, inode, orphan record); in the other cases it writes the inode if it is dirty and releases the copy. The last reference is only released in the same section under `ix_lock` that decides the fate of the inode (delete, release or keep dirty), so that two threads taking and releasing the same inode never release the same copy twice. An inode that could not be written (I/O error) stays dirty in memory and the next `vibefs_mount_sync` (via `vibefs_ictx_flush`) tries again. A read-only mount refuses every change with `EROFS`. `vibefs_ic_create` puts the copy in the table, still "being read", before making the new inode visible in the cache (and waits for the exit of a copy being released of the same number, the file that had it); a thread that asks for the number in this interval (an old handle) waits for the creation to finish instead of reading its own copy of the new inode, whose last release would delete it (an inode created with `nlink` 0 that another thread has just taken and released). If writing the new inode fails, it goes back to the allocator through `vibefs_alloc_abandon_inode`, without touching the block (the unreadable block would not allow rewriting it and the group bit would be lost). A read-only mount that releases the last reference of an inode with `nlink == 0` neither deletes nor writes anything: the inode just leaves memory, and `vibefs_check` and the next read-write mount take care of it; a reference released when there are still others records the orphan a single time.

**Attributes.** `vibefs_ic_setattr` changes only what the mask asks for, validates everything first (mode and type, known flags, `SYSTEM` cannot be set, nanoseconds less than 10^9, `rdev` only on devices) and updates ctime. The version and the checksum belong to the cache at write time, and the version never decreases. Reading does not change atime; the caller uses `vibefs_ic_touch` according to the mount policy. Enforcement of permissions, of `immutable` and of `append-only` belongs to the VFS, not to this layer.

**Mapping.** The mapping unit is the data block (4 KiB × `dpb`). Every file extent is a multiple of it: offset, length and address, and none crosses the end of a region. The four formats:

| Format | When |
| --- | --- |
| Inline | Up to 320 bytes; i_blocks = 0 |
| Extents in the inode | Up to 13 extents |
| Extent tree | From the 14th extent on: the root is in the inode (up to 19 pointers) and the leaves are blocks |
| Hole | No extent: reads zeros; a file that is all hole uses the extents format with 0 extents |

- **Conversions.** Inline → extents when the file goes past 320 bytes (or grows by truncation, which creates a hole), and extents → inline when the file shrinks to 320 bytes or less (the bytes go back into the inode and the block is freed). Extents → tree when inserting the 14th. Tree → extents when at most 10 extents remain in a single leaf, or the tree becomes empty. The slack between 10 and 13 avoids going back and forth on every operation. A conversion to a tree that runs out of space is undone: the map stays as it was.
- **Invariant.** The bytes beyond the end of the file, within a written data block, are zero. For this reason the first write into a hole or into an "unwritten" extent fills the rest of the unit with zeros, and shrinking the file zeros the rest of the unit in which the new end falls. A written extent entirely beyond the end of the file is a problem for the check; an "unwritten" extent beyond the end is allowed (`FALLOC_KEEP_SIZE`).
- **Writing and reading by range.** Data goes directly to the devices, 4 KiB by 4 KiB (the data cache belongs to the OS). A read reads holes and "unwritten" as zeros and returns what it read up to the error. A write allocates first (whole aligned blocks, near the previous block of the file, merging with the neighbor when contiguous), writes the data, and only then writes the map and the inode; if space runs out or an error occurs before that, the map does not change (it inserts before replacing). A write that fails in the middle of a large request returns what has already been written (`done`) without an error; only the first failure returns an error. Size and offset above `INT64_MAX` give `EFBIG`, and the sum is checked against 64-bit overflow.
- **Truncate and `fallocate`.** Shrinking frees the blocks through the allocator with deferred freeing, after the inode has already been written with the new map; growing only creates a hole. `fallocate` allocates "unwritten" extents, increases the size (unless with `VIBEFS_FALLOC_KEEP_SIZE`) and does not rewrite what is already written.
- **Punching a hole** (`VIBEFS_FALLOC_PUNCH_HOLE`). The stretch now reads zeros and the size does not change. The whole data blocks leave the map (an extent that goes past the stretch is split; the new piece goes in before the old one changes, so that an `ENOSPC` does not spoil the map) and are freed as in truncate. The partial ends are zeroed in the block itself. In an inline file, only bytes are zeroed. If the stretch reaches the end of the file, the last data block leaves in full. Append-only and immutable refuse with `EPERM`; whoever is not superuser loses `setuid` and `setgid`. Zeroing and collapsing (`ZERO_RANGE`, `COLLAPSE_RANGE`) do not exist.
- **TRIM** (R18). With the `discard` mount option, the allocator notifies the disk of each freed stretch **after** the transaction that freed it is on disk and **before** it can be allocated again, so that data in use is never discarded. Blocks allocated and freed before any commit are not discarded. `vibefsctl trim` discards all the free space (mounted, through the daemon channel on Linux; unmounted, with all the disks, on both systems). A TRIM failure only turns off `discard` until the next mount, with a warning. On NetBSD the module uses `VOP_FDISCARD` on the disk; in user mode, `BLKDISCARD`, `fdiscard` or punching a hole in the image file. Mounted on NetBSD, the request goes through the module's channel; `vnd` does not implement discard and the command answers that it is not supported.
- **`i_blocks`.** Counts the 4 KiB blocks of the extents and of the extent tree nodes; it is checked by `vibefs_check`.

**Locks.** Total order: `ic_long` (keeps the operations in steps on one file apart; taken outside the gate of the transactions) → the gate → `ix_nslock` (name lock, used only by directories) → `ic_io` (read-write lock of the file: shared to read, exclusive to write, truncate and `fallocate`) → `ic_lock` (mutex of the inode fields, released during data I/O) → orphan list lock → allocator (summary → region → pending) → cache. The table lock (`ix_lock`) is taken after `ic_lock` and is never held together with another. Simultaneous writes to different files do not block each other; on the same file they are serialized (shared CIO writes are left for later).

**Freeing and on-disk order.** Removed data blocks and tree nodes only go back to the allocator after the inode (and the tree) that stopped pointing to them has been handed to the cache; if that write to the cache fails, the blocks are left without an owner until the next check (warning in the log) instead of being reused.

**Atomic change and append.** `vibefs_ic_modify` calls a function with the inode locked (`ic_lock`), which sees the current attributes and returns what to change (a mask, and mask 0 for nothing, not even ctime); this way the operations layer decides permissions and writes the result without another thread changing the inode in the middle. `vibefs_ic_append` writes at the end of the file: it reads the size under `ic_io` and `ic_lock`, so that concurrent appends never overlap, and gives `EFBIG` if it would go past 2^63-1. Both give `EROFS` on a read-only mount.

## Generic B+ tree

A single implementation serves all indexed structures.

| Use | Key | Value |
| --- | --- | --- |
| Extents of a file | Offset in the file | Extent |
| Directory entries | Name hash + sequence | Entry |
| Inode groups of a region | Start of the group | Free mask |
| Subvolume table | Subvolume ID | Subvolume description |
| Orphan list | Inode number | State of the pending operation |
| Extended attributes (future) | Name hash | Value |

### Common metadata header (64 bytes)

Every tree node begins with: magic, tree type, level, CRC32C checksum, `fs_id`, own address, owner (inode the tree belongs to) and version. With this, any block read is checked: whether it is corrupted, whether it was written in the wrong place, whether it is from another file system or whether it belongs to another tree.

The `fs_id` recorded in the blocks is the `meta_uuid` of the superblock, which never changes. This way, changing the identity of the file system with `vibefsctl recreate` does not require rewriting metadata, as in XFS.

### Rules

- 4 KiB nodes. Leaves with variable-size records; internal nodes with an 8-byte key and an 8-byte pointer, about 250 children per node.
- The root may live in the 320 bytes of the inode, with up to 19 pointers. When it would need a 20th, the pointers move down in full to a new block and the root in the inode is left with a single pointer, one level up. When that only child fits in the inode again, the pointers move up and the block is freed. The inode group tree has its root in a block, whose address is in the region header.
- Empty tree: root in the inode with level 1 and no pointers; root in a block with address 0. There are no empty nodes.
- Maximum height 8. An insertion that would require a ninth level fails with out of space.
- The key of each pointer is always the smallest key of the subtree. Leaves are written compact: items from offset 64 and records from the end of the block backwards, with no holes.
- Split: in half, by bytes in leaves and by pointers in internal nodes. The exception is insertion after the last key of the tree, which leaves the old node full and starts a new node, so that writes in increasing order fill the nodes.
- Removal: a node below 1/4 occupancy (bytes in leaves, pointers in internal nodes) merges with a neighbor if both fit in one node; otherwise, the two divide the content equally. The 1/4 limit is policy: the check does not enforce it.
- Tables that are simple vectors (devices, nodes, logs, heartbeat) do not use the tree: they are directly indexed system files.

### Writing

- **Blocks:** the tree knows neither the cache nor the allocator. It reads, writes, allocates (with a position suggestion) and frees 4 KiB blocks through an interface; the cache and the allocator implement it, and the tests use an in-memory implementation.
- **Header:** the tree fills in the header fields of each node (own address, owner, type, level) and keeps the version it read. Whoever writes to disk, the cache, increments the version and seals it with the checksum. For this reason the tree checks the nodes it re-reads without the checksum.
- **Space:** the blocks an operation needs are allocated before any change; running out of space does not leave the tree half done.
- **Operations:** insert (refuses a repeated key), replace a record (including with another of a different size), remove, look up the exact key or the largest record with a key less than or equal, and traverse.
- **Traversal:** there are no open cursors. The traversal starts at a key and calls a function for each record, in order, until it asks to stop; `readdir` resumes by the cookie, which is the key.
- **Locks:** the caller holds the lock of the tree's owner (inode or region) during the whole operation. Atomicity against a crash comes from the journal transaction, not from the tree; an I/O error in the middle of an operation can still leave the tree inconsistent.

## Directories

### Key of each entry (64 bits)

| Bits | Content |
| --- | --- |
| 63 | Always 0, so that it fits as positive in an `off_t` |
| 62 to 16 | Name hash (47 bits) |
| 15 to 0 | Collision sequence (16 bits) |

- Different names with the same hash receive sequences 0, 1, 2… The lookup computes the hash and compares the names byte by byte only within it (R13).
- The key is itself the cookie of `readdir`, `telldir` and NFS. It never changes, not even when the tree splits, which gives the stable `readdir` of R06.
- **Hash:** SipHash-2-4 with a random 128-bit seed generated at `newfs` and recorded in the superblock. It prevents someone from manufacturing names with the same hash to degrade a directory. Function and seed never change, because the cookies depend on them.

### Entry

| Field | Bytes |
| --- | --- |
| Key | 8 |
| Inode number | 8 |
| Type (`d_type`) | 1 |
| Name size | 1 |
| Name | up to 255 |

The type goes in the entry so that `ls` and `find` do not need to open each inode.

### Formats

- **Inline:** the entries (key, entry, name) occupy the 312 bytes of the inode's `id_data`: each one takes 18 bytes plus the name, so 12 entries with 8-byte names fit, or a single one of 255. The count (`id_count`) and the bytes used (`id_used`) come first; what goes past `id_used` is zero.
- **B+ tree:** 4 KiB leaves with 100 to 150 entries. One million entries give depth 3.
- **Conversions.** Inline → tree when the new entry does not fit: the directory becomes a leaf with everything it had plus the new entry, all or nothing (if space runs out or there is an I/O error, the inode goes back to what it was and the new block is returned). Tree → inline when, after a removal, a single leaf remains whose entries would occupy at most 160 bytes inline (7 entries with 8-byte names no longer go back, 6 do), or when the tree becomes empty; the slack between 160 and 312 avoids converting back and forth on every operation. Failing to go back to inline is not an error: the tree remains correct.
- **Size and blocks.** A directory's `i_size` is always 0 (the VFS synthesizes what `stat` shows); `i_blocks` counts the tree nodes (0 when inline). `vibefs_check` checks both.

### `.` and `..`

They are not written. `.` is implicit; `..` comes from the "parent inode" field, exact for directories. A `rename` of a directory to another parent updates the field (as the last step of the operation). The root directory is its own parent; a file's `i_parent` is the directory in which it was created and is not maintained (it is only valid for directories).

### Directory layer (`core/vibefs_dir.[ch]`)

Independent of the operating system, on top of the inode layer. The operations are `lookup`, `create` (file, directory, device, FIFO, socket), `symlink`, `link`, `unlink`, `rmdir`, `rename` and `readdir`, plus `vibefs_dir_root` (root of a subvolume, read from the subvolume table). The layer does not check permissions: that belongs to the VFS.

- **Names.** From 1 to 255 bytes, without `/` or NUL, with the size given (they are not NUL-terminated): empty or with `/` or NUL is `EINVAL`, over 255 is `ENAMETOOLONG`. `.` and `..` are never created or moved (`EEXIST` on creation, `EISDIR` in `unlink`, `EINVAL` in `rmdir .` and in `rename`, `ENOTEMPTY` in `rmdir ..`). The name bytes are opaque: there is no upper and lower case and no normalization.
- **Hash collision.** The key is `hash47 << 16 | sequence`. On creation, the layer scans the group of keys of the hash, sees whether the name already exists (`EEXIST`) and gives the lowest free sequence of the group, so that sequences of removed entries are reused. If the 65536 sequences of the group are in use, creation gives `ENOSPC` (and nothing changes). To test collisions the code accepts replacing the hash function and the sequence limit in a `struct vibefs_fs` (`fs_dirhash_test`, `fs_dirseq_max_test`); `vibefs_check` uses the same function.
- **Creation.** It creates the inode (file, link or directory; a directory goes to the region with the most free space, the rest near the parent), with `nlink` 1 (2 for a directory), the parent's `i_parent` and `subvol_id`; then the name; a new directory adds 1 to the parent's `nlink`. `EMLINK` if the parent of a new directory is already at the maximum `nlink`.
- **Symbolic link.** The target (1 to 4095 bytes: `EINVAL` if empty, `ENAMETOOLONG` above) is the content of the file: inline up to 320 bytes, extents above that; it is read with `vibefs_ic_read`. The limit of the VFS of both OSes applies (4096 with the NUL).
- **`link`.** `EPERM` on a directory, `ENOENT` if the file no longer has links (open and deleted), `EMLINK` at the maximum `nlink`, `EXDEV` between subvolumes. The counter goes up before the name goes in, so that a crash in the middle leaves the counter too high, not too low.
- **`unlink` and `rmdir`.** They take the name out first and then lower the counter (that of the directory goes to 0 and the parent loses 1). A file or directory with more references in memory is left as an orphan (above) and disappears at the last `vibefs_ic_put`. `unlink` of a directory is `EISDIR`; `rmdir` of a file is `ENOTDIR`, of a directory with entries `ENOTEMPTY`.
- **`rename`.** It follows POSIX: a directory only replaces an empty directory (`ENOTEMPTY`, `ENOTDIR`) and anything else only replaces a non-directory (`EISDIR`); two names of the same file, or the same name, do nothing (nor do they change times); moving a directory into itself or below itself is `EINVAL`, checked by walking up `i_parent` from the destination directory (which is never cyclic, because directory renames are serialized by the name lock). The new name goes in before the old one goes out, so a failure never loses the file; then `nlink` of both parents (for a directory that changes parent), `i_parent` and the times are adjusted. The replaced target loses a link (an empty directory goes to 0).
- **Times.** Creating, removing or renaming a name changes the `mtime` and `ctime` of the directory; the file changes `ctime` when its `nlink` changes (and on `rename`); a created one has all four times equal to the time of creation.
- **`readdir`.** `vibefs_dir_read(dir, cookie, fn, arg, &eof)` delivers the entries with a cookie greater than the one given, in cookie order, until `fn` returns non-zero (that entry is not consumed) or they run out (`eof`). `.` has cookie 1, `..` has 2 and the others, the key (from 65536 on); cookie 0 starts. Since the key never changes, a cookie remains good after insertions and removals: a new entry with a cookie below the one given does not appear and a removed one is not delivered. The read reads a batch of 32 entries with the name lock shared and calls `fn` with no lock at all, so `fn` can call other operations.
- **Root and subvolumes.** `vibefs_dir_root` returns the root of the subvolume; a created inode inherits the `subvol_id` of the directory, and `link`/`rename` between subvolumes give `EXDEV`. The current version does not create subvolumes other than 0 (see "Subvolumes").

**Order of the steps and atomicity.** Against a crash, the journal makes the operation atomic; and an operation that fails (out of space, I/O error) before changing anything leaves no trace, and one that fails in the middle undoes what it did, without losing an inode or a block and without leaving an entry for a file that does not exist. For this reason the steps are ordered so that the last one to be undone is the cheapest: first the file is created, then the name goes in, and only then do counters and times change; on removal, the name goes out before the counter goes down. The tree is changed in place, so undoing is the inverse operation (removes what went in, puts back what went out); the inline → tree conversion saves the inode and returns the new nodes if it fails. Nodes that a removal stops using are held until the directory's inode is written (as with files), and the count in `i_blocks` goes down before that write, so that the disk receives the new value. An inode that could not be written after the entry changed stays changed and dirty in memory and is written by the next synchronization; the error is returned all the same (only `create`, `symlink` and `link` take the name back out in this case). Undoing a step is also a change and can fail (a tree node that left the cache and cannot be read back, lack of memory): in that case the step stands, with the correct counts, and the error is recorded in the log and the operation returns the error that made it undo. A created file keeps the name that went in, a link stays made (the file's count has already gone up), and a `rename` that cannot take out the new name leaves both names, with the file having one link more and what the new name replaced having one less, so that nothing that has a name is freed; a directory moved this way is left with two names and `vibefsdebug check` reports it. For the tests, the inode context accepts faults injected per step (each change to a directory or to a file inode is a step): a failure before changing, or on writing the inode. An inode that the allocator handed out and whose write failed goes back through the allocator without touching the block (`vibefs_alloc_abandon_inode`).

**Locks.** One read-write lock per mount, `ix_nslock`, the outermost of the layer: `lookup` and `readdir` take it shared, every operation that changes a directory takes it exclusive and therefore never meets another. Total order: `ix_nslock` → `ic_io` → `ic_lock` → orphan list → allocator (summary → region → pending) → cache; `ix_lock` is taken after `ic_lock` and never with another. An operation takes the `ic_lock` of one inode at a time and never holds those of two. Data operations on files (read, write, truncate) do not take the name lock. A lock per directory is left for phase 3.

**Guards for removals and renaming.** `vibefs_dir_unlink_g`, `vibefs_dir_rmdir_g` and `vibefs_dir_rename_g` receive a guard function that runs under `ix_nslock`, after finding the name and checking the types (`EISDIR`, `ENOTDIR`) and before the empty-directory, cycle and type checks of `rename`. The operations layer uses the guard for the permissions, flags and sticky bit of the file that is actually removed or replaced; a guard that returns an error cancels the operation without changing anything. `vibefs_dir_unlink`, `vibefs_dir_rmdir` and `vibefs_dir_rename` are the same functions with a null guard.

### Trade-offs

- `readdir` returns the entries in hash order. In a huge directory, `ls -l` reads inodes in random order; the mitigation is to allocate a directory's inodes in the same groups.
- The hash spreads insertions evenly among the leaves. With one lock per leaf, servers creating files in the same directory almost never contend for the same block.

## Subvolumes

**The implementation was removed on 25/12/2026.** The last version with it is in git, under the tag `with-subvolumes`. The on-disk format remains **reserved**: nothing changed in what is written. The design below is the record for resuming it; what applies today is at the end of the section.

Without copy-on-write or snapshots, a subvolume is an independent directory tree within the same file system. It shares the free space with the others and can be mounted on its own, like a GPFS fileset.

- **Subvolume table:** B+ tree indexed by ID. Each entry holds the name, root inode, state (active or being deleted), counters of space and inodes used, and properties: suggested mount point and default mount options.
- **Subvolume 0** is the usual root. A file system with no subvolumes created is just subvolume 0.
- **Every inode carries `subvol_id`.** Hard link and `rename` between subvolumes are refused with `EXDEV`, as between two file systems. It is this rule that guarantees independence.
- **Inode numbers are unique in the whole file system;** NFS identifiers keep working.
- **Mounting:** `mount -t vibefs -o subvol=home /dev/wd1 /home`. Each mount has its own `st_dev`, so `find -xdev`, `du -x` and rsync treat each subvolume as a separate file system.
- **Removal** of a whole subvolume happens in the background, in small transactions, resumed after a crash.
- **`SUBVOL` flag** (ro\_compat): an old driver only mounts it read-only.
- One subvolume mounted per disk at a time on each machine; hanging subvolumes on directories of others (junctions) is left for later.

### What applies today

- **What stayed.** The on-disk fields (`sb_subvols`, `subvol_id` of each inode, table record); the table with only the root, created by `newfs`; the check by `vibefs_check`, and therefore by `fsck`, starting from **all** the roots of the table (the files of another subvolume are never treated as lost or as leftover blocks); the moving of the table on disk removal; `EXDEV` between different `subvol_id` values; `vibefsdebug subvols`.
- **What was removed.** `core/vibefs_subvol.[ch]`, `vibefsctl subvol`, the `SVCREATE`, `SVDELETE` and `SVLIST` requests (socket and `sysctl`; `sysctl` numbers 3 to 5 are not reused), the `subvol=` mount option (refused as unknown; `struct vibefs_args` moved to version 4) and the resumption of removal at mount.
- **A disk that once had a subvolume** (`SUBVOL` bit set, which is never cleared): it mounts only read-only and shows the first subvolume. Whatever writes refuses without writing anything: mount and `remount` for writing, `grow`, `remove`, `recreate`, the repair by `fsck_vibefs` (before applying the journal) and `vibefsdebug journal replay` and `critical -r`. `fsck_vibefs -n` checks normally. With a pending transaction in the journal, not even a read-only mount is accepted: only the version that wrote it (`with-subvolumes`) applies it.
- A `DELETING` record whose root is no longer in use (removal interrupted at the end) is not reported as a problem.
- **Test:** `test_subvol_ro`.

## Multiple disks, resizing and import

### Grow (mounted or not)

`vibefsctl grow` adds more space to the file system, in two ways that can be combined in the same command: a **new disk** (`-a DISK`) and a **disk that grew** (enlarged LUN, see below). The work is in the core (`core/vibefs_ctl.c`, portable), the same for both modes:

- **Mounted:** `vibefsctl grow /mnt [-a DISK]...`. The daemon that serves the mount does the work, through the control channel (below); the allocator and the region map in memory are updated without unmounting, and whoever is writing to the file system notices nothing but a short pause on the new regions.
- **Unmounted:** `vibefsctl grow DISK... [-a DISK]...`, with all the disks of the file system. The tool mounts the disks in user space with the same core, grows and unmounts. The mount rewrites the labels (dirty, then clean), so even a refusal after the mount, or `-N`, changes the label generation and nothing else. `-U` lets an interrupted grow whose state was left dirty be finished (a heartbeat that moves still refuses it).
- **`-N`** shows the plan (new disks, disks that grew, regions and bytes added) and does not write. **`-f`** allows taking a new disk that has something else written on it.
- **Write order** (the safety in phase 1 comes from it; in phase 2 the operation becomes a journal transaction). Each step ends with a flush before the next one, and up to step 5 the system that another mounter or a crash finds is the old one:
  1. GPT of the disks that grew (backup copy to the new end, larger entry; zeroes the old backup copy);
  2. GPT of the new disks;
  3. header and bitmap of each new region and the new range of the copy of the critical metadata (R31) if it moves; a grown disk whose map is full gets its new extent formatted;
  4. the in-memory topology (region map, disks), under the `fs_topo` rwlock, which is a leaf in the lock order;
  5. label of each new disk;
  6. entries in the region maps of the disks, and blocks of the device table in both copies;
  7. labels of all disks, one copy on all, flush, the other on all, flush (member list and new partition size);
  8. the allocator now sees the new regions and the old range is freed (without flush; a stop there leaves those blocks without an owner, and `vibefs_check` says which ones, with no other damage).

  A crash between two steps leaves a system that mounts, checks (`vibefs_check`) and accepts the command being repeated: the new disk left over from an attempt on the same file system (its label, GPT and regions) is recognized and redone without `-f`.
- **Error with the mount live** (step 5, 6 or 7): the command undoes what it put in memory and on disk, so that nothing the disk does not have shows up in the next label and so that repeating the command plans from the previous state: the in-memory topology goes back to what it was, the region maps and the device table are written back without the new entries (and with the old size of the disks that grew), and the second copy of the critical metadata is redone. If this undo also fails, the error is logged and the next grow overwrites what was left over. A LUN that grew and already had the backup copy of the GPT moved keeps the new GPT (it is valid for both sizes). Lack of memory in step 8 undoes nothing: the allocator is the only one that did not see the new regions, the old range has already been freed, the message says so and the same command, repeated, finishes the work. If freeing the old range finds no memory, `vibefs_alloc_free` records the blocks as leaked and the unmount leaves the system dirty for the next `vibefs_check`.
- **Lock order:** `mnt_grow_lock` (only one grow at a time, outermost), `mnt_label_lock`, `fs_topo`, `cr_lock` (critical metadata) and, inside the allocator, `a_topo_lock` inside `a_sum_lock`; the sum, region, pending and cache locks come after, as before.
- **Refusals** (nothing is written): disk without space for a region with 64 data blocks; sector different from the system's; new disk that is already a member or is given twice (by path and by file); new disk that is not blank (label of another Vibe FS file system, partition table or data), unless it is the leftover of an interrupted grow of this same system or `-f` is given, which overwrites it; system mounted read-only, or that failed while running (the VFS went read-only after a disk error: the mounted grow is refused, and the command is accepted again only after unmounting and mounting); more regions than the file system can number (about 4 million): the leftover space stays unused and the plan warns (`capped`). A new disk takes the member number of a removed one, if there is one, and new regions take the lowest free numbers.
- A member disk without GPT (partition, LV) that grew has no backup copy of the GPT to move: step 1 rewrites its labels with the new size (backup at the new end before the primary) and zeroes the old backup (see "Partitions and LVs"). A new disk that is a partition or LV joins without GPT, and step 2 only erases what a previous use left behind.

### FUSE daemon control channel

`vibefsctl` talks to the mount's daemon through **one Unix socket per mount**, a choice recorded here: the daemon is already a user process with the file system open, the socket depends on neither ioctl nor a module, and NetBSD will have the ioctl on the mount point (see "Operations layer"), with the same verb protocol.

- **Where:** `mount_vibefs` creates, after the mount is ready, the socket in `$XDG_RUNTIME_DIR/vibefs/` (or `/tmp/vibefs-UID/`), (for root, `/run/vibefs`), with a name derived from the real path of the mount point (a hash), with mode 0600, and a 0700 directory owned by the user (a directory with another owner or open permissions is refused). `-o ctl=PATH` chooses another absolute path (failing to create it is an error); `-o noctl` turns it off. Without the option, failing to create the socket is only a warning and the mount goes on.
- **Who may talk:** only the same user who mounted (`SO_PEERCRED`/`getpeereid`) and root. The socket directory must be a directory owned by the user, with no permission for group and others; a socket whose directory belongs to another owner, is not a directory or has an open mode is refused. The socket path of a mount point is found by `vibefsctl grow /mnt`; `-s SOCKET` names another one.
- **Protocol:** frames of size (4 bytes, big endian, at most 64 KiB) and NUL-terminated text fields; one request and one reply per connection. Verbs: `INFO` (name, `fs_uuid`, disks, regions, read-only), `USAGE` (the space of each disk, see "Space per disk") and `GROW` (flags, then the paths of the disks to add, absolute). The reply is `OK` with the result fields, or `ERR`, the `errno` and the message. A connection without a complete request within 10 s is dropped. A malformed request gets `ERR`; a size above the limit closes the connection.
- **The daemon opens the new disks** (with the same sector as the mount), refuses a relative path, a repeated path and the same file under two names, and calls `vibefs_mount_grow`. The daemon accepts up to `VIBEFS_CTL_MAXDEVS` (64) disks per command and the same number of disks that the mount has adopted, added up over the daemon's lifetime (only those that became members count; a refused command does not use up the quota); past that, `ERR`. The disks that became members stay open until after the unmount (`vibefs_ctlsrv_destroy`); those the operation did not adopt are closed right away.
- **Life cycle:** the socket is removed on unmount; a socket left over from a daemon that died is recognized (nobody answers) and replaced, and a second daemon over a live socket is refused (`EADDRINUSE`). On unmount, a grow in progress finishes first.

### Space per disk (`vibefsctl usage`)

`vibefsctl usage` shows, per disk and in total, the size, the used and the available space, and the total is the same number as `df`: **the kernel is asked**, not the disks. The region headers of a mounted system are being written and give torn reads (checksum failure), and they only reflect the last write; the in-memory allocator is the truth.

- **Mounted** (the mount point is given; the disks do not need to be named): through the daemon's socket (verb `USAGE`; `-s SOCKET` when the mount belongs to another user), and on NetBSD with the native module, through `sysctl vfs.vibefs.usage` (the caller writes the mount's `f_fsidx`, from `statvfs(2)`, and reads a `struct vibefs_vusage`; the module walks the mount list with the mount busy). Both call `vibefs_mount_usage`, which takes `mnt_grow_lock` (the same one that a remount and a grow hold while swapping allocator, mode and tables) and uses the same sources as `statvfs`.
- **What is shown.** `total` is the sum of the active regions; used is `total - free`, like `df`; **available** is the free space minus the reserve (see "Allocator policy"), 0 on a full disk. The reserve never shows as available. Per disk, the reserve is taken from each disk in proportion to the free space it has, so that the disks add up to the available space of the total. The percentage is that of `df` (used over used plus available, rounded up): 100% when full.
- **Unmounted** (the disks are given, or just one of them: the label of each disk lists the members, by identity and not by path, and the others are looked for among the machine's disks; if not all are found, the names are asked for): reads the region headers (exact, nobody is writing) and takes off the same reserve, computed from the size (`vibefs_alloc_reserve_for`). This is also what is done, with the caveat of the moment of the last `sync`, for a NetBSD mount via puffs, which has no channel.
- On NetBSD `df` subtracts `f_bresvd` from the free space: the module sets `f_bresvd = bfree - bavail`, otherwise `df` would not subtract the reserve.

### Growing a disk (enlarged LUN)

Typical external storage case: the LUN goes from 10 TB to 15 TB with the file system in use.

1. Enlarge the LUN on the storage, and have the operating system recognize the new size of the disk (rescan on Linux; on NetBSD 11, to be checked). A file image grows with `truncate`.
2. Run `vibefsctl grow /mnt` (or with the disks, unmounted), **without** `-a`: it rereads the size of each member disk (`d_refresh` of the device layer; the size never decreases) and, for those that grew:
   1. moves the backup copy of the GPT to the new end of the disk and enlarges the partition entry, and zeroes the old backup copy;
   2. extends the last region of the disk, if it was smaller than the others (phase 2): the map of the disk gets the new size and the allocator releases the bits of the new stretch and updates the header; a stop between the two things is finished at the next mount (`from_header` marks the region, `vibefs_alloc_create` loads it); what an error leaves (the map with the new size, the header with the old one) works with the old size, has no valid entry in the free summary, and is finished by the next `sync` in a transaction of its own (`vibefs_alloc_extend_finish`), at the latest by the unmount;
   3. creates the new regions, writing only the header and bitmap of each one (about 40 KiB per region; 5 TB with 1 GiB regions is some 200 MB of writing), without zeroing the data area;
   4. updates the region maps, device table and member list in the labels of all disks, in the order above;
   5. writes the backup label at the new end of the partition, so that a scan never finds an old label.
3. The space is available right away. Telling the kernel about the new partition size (`BLKPG`) is left to the system; `vibefsctl` only sees the size that the open descriptor shows.

Safety comes from the write order, in the section above. A crash in the middle leaves the system as it was, or already with the new space, and repeating the command is enough.

### What the phase 1 `vibefsctl` does not do

Left for later, recorded here so as not to be lost: removing or shrinking a disk (phase 2, the next section); subvolumes; `freeze` and `thaw` (phase 2); `--single-node` of `recreate` and telling the kernel about the new partition size (`BLKPG`); the NetBSD control channel (ioctl on the mount point); automatic disk `scan` outside Linux.

### Shrinking or removing a disk (mounted)

1. The regions of the disk that is leaving become "draining" and receive nothing else.
2. Data extents and B+ tree blocks are copied to other regions; only the pointers change.
3. A region that became empty is retired, and its logical number dies.
4. A region that still has inode groups is moved whole to a physical slot on another disk, and the map is updated. The logical number stays the same, so no inode number changes.
5. If there is no slot, a region without inodes on a disk that stays is drained first and gives up the slot.
. **The disk that left is wiped** (decision of 18/12/2026): after being removed from the member list in the labels of the disks that stay, the tool erases on it the labels (primary and backup) and the protective GPT, with flush, so that no tool or person thinks there is a partition or a file system there. The order matters: first the disks that stay stop listing it, only then is it erased; if it fails midway, the wipe is **never resumed on its own** (a backup copy of the disk made by the storage is identical to it): the administrator finishes it, by naming the disk, with `vibefsctl remove -r DISK DISKS...` with the system unmounted. This only erases what still belongs to the removed disk: it is refused if the label is from a frozen copy, from a `recreate` in progress or is not older than the system's, and if there is another file system on the partition or something written in place of the labels. The GPT table is only erased if it contains only the partition of the removed disk. A disk that was removed and not wiped can also come back with `grow -a`, under the same rules.

Each step is a sequence of small transactions, with the progress written in the region map; after a crash, the operation continues. Step 4 is the expensive one; the region type (metadata only or data only), when it exists, concentrates the inodes in a few regions and makes this step rare.

**How it is implemented (phase 2).** `vibefs_mount_remove` (`core/vibefs_ctl.c`), `vibefsctl remove [-Np] [-s socket] MOUNT disk` (mounted, through the daemon) and `vibefsctl remove -r disk DISK...` (unmounted). The disk is given by the path of one of the devices or by `#N`.

- A region that has a slot moves **whole** (step 4 above): the inode and the block store the region number, so the byte-for-byte copy changes no address. One that finds no slot is drained by content ("File relocation", below).
- Steps, all under `mnt_grow_lock`: (1) the regions of the disk become "draining" in the allocator (in memory) and a `sync`; (2) plan: every region of the leaving disk that has content (region 0 always; any one with a used block or inode chunk) looks for a **slot**, which is an empty region, of the same size or larger (the smallest that fits), on another disk, that is not the one of the second copy of the critical metadata; region 0 and those that hold system file data (journal, tables) choose first, because they can only move whole; the others without a slot will be drained file by file, if the journal has 256 blocks or more (smaller ones, from earlier versions, are not enough) and there is free space on the disks that stay; otherwise, `ENOSPC`, before writing anything; (3) the second copy of the critical metadata (R31), if it is on the leaving disk, goes to another region; (4) each region with content is copied **with the system in use**: the slot is marked `MOVING` in the map (reserved, reversible), the copy proceeds in 1 MiB pieces and every write to the source goes to both places; the switch is a single write, of an entry with a higher sequence in the map of the destination disk, which takes over the place **and the size** of the slot; then the slot is recreated empty in the place left behind, with its old size; (5) the regions without a slot are drained file by file; (6) with operations stopped, the second copy of the critical metadata leaves the disk if it is still on it, the device table and the labels move the disk to `REMOVED`, and **only then** its empty regions are retired in the map; (7) labels (primary and backup) and GPT of the disk that left are zeroed, with flush.
- **The disk number does not change**: the removed disk stays in the member list as `REMOVED` and `sb_ndisks` does not decrease; this way the indexes of the other disks, written in labels, region maps and superblock, stay as they are (a disk added later takes that number). `vibefs_fs_open` does not consider a `REMOVED` member absent, `vibefs_scan` does not list it, `vibefs_check` only checks that the device table says the same and that no active region lives on it. A `RETIRED` region has no blocks, and enters neither the sum nor the space check.
- **In the background.** A mounted removal runs in a thread of the mount (`vibefs_mount_remove_start`, `_status`, `_cancel`; `core/vibefs_rmjob.h`); `vibefs_mount_remove` is the same work in the calling thread, used by the plan (`-N`). One removal at a time per mount. The thread takes `mnt_grow_lock` only to set and clear the flag `rm_running` (order: `mnt_grow_lock`, `mnt_trim_lock`, `rm_lock`, a leaf), so whoever wants the lock does not wait for the removal: while it runs, `grow`, another removal and its plan, `trim`, `freeze`, the change to read-only and the placing of the critical copy answer `EBUSY`. An unmount is refused with `EBUSY` unless forced; a forced unmount, and the end of the process or of the machine's use of the mount, cancels and waits. The FUSE daemon learns of an unmount only after the kernel has done it, so there a plain `umount` cancels the removal too. Each transaction of the thread asks the gate for its credits as before and the thread never enters the gate twice.
- **Status.** State (none, running, done, cancelled, failed), phase (planning, files, regions, finishing), bytes to copy (an estimate made with the plan), bytes copied, time since the plan ended, error and message of the core, and the result. It stays until the next removal or the unmount and is not on disk. The speed is computed by `vibefsctl`.
- **Cancel.** Looked at between steps: after the plan, at each inode map move, at each batch of files, at each region and at each MiB of a region copy. The copy in progress is given up (the slot goes back to being an empty region), what has already moved stays where it is, and the disk is a member again; the inode map copies moved off it do not come back on their own. After the last check, before operations stop for the step that takes the disk out, a cancel is refused with `EBUSY`.
- **Resuming** a removal after a reboot is not implemented. Nothing on disk changed for this; running the command again finishes the work, as before.
- **Limits:** the first region of a disk (the one that holds its map) is never that empty region, so a disk with a single region cannot receive a whole one. - **Limits:** region 0 and those that store system file data only move whole, to an empty region; if there is none, the least used one of the other disks (without system data) is first drained file by file. With a journal of less than 256 blocks, every region with content needs an already empty slot. The space check before starting is an estimate: with the disk almost full or very fragmented the removal may stop midway with `ENOSPC`, leaving the file system consistent, with what has already been moved in its new place. `-N` shows the plan and, on refusal, writes nothing.
- **Capacity never decreases on a failure or crash.** The `MOVING` entry stores the number of the region that is arriving and its old place and size. When mounting for writing, after a failure in the removal, and before another removal, the slot goes back to being an empty region: in the other's old place, if the switch reached the disk; in its own place, if not. At the end of the removal, a disk that is still a member has all its regions; what the labels already took away and the map still lists is retired at mount time. A disk that was removed and not wiped and that comes back at mount time is ignored.
- Crashes: each write leaves a file system that mounts and checks. When region 0 changes place, the region maps are written before the labels; a crash between the two leaves labels pointing to the old place and a map pointing to the new one, and the mount follows the map (the new place was copied and flushed before). Repeating the command finishes what was missing.
- A removal in the background that is cut by a crash is the same as one in the calling thread: what is on disk is the same.
- Limits: if the slot to be recreated does not accept writes, the next removal and `grow` are refused until the mount manages it. At that point `vibefsck` may need to run twice. A crash between the device table and the labels leaves `vibefsck` reporting the table until the removal is repeated.
- Write failure: if a region map, the second copy of the critical metadata or the labels cannot be written, the disk may not say where things are. No write passes from then on (`vibefs_fs_fence`, I/O error), the mount goes read-only, and on mounting again what is on disk prevails.

#### File relocation

Drains, with the system mounted, the regions that have no slot.

- **What it moves.** Data extents, B+ tree nodes (of extents, directory, subvolumes and orphans) and inode chunks. The inode map blocks already left earlier. Chunk 0 stays in region 0.
- **Batches.** Each batch is a journal transaction, done with operations stopped (`vibefs_mount_data_stop` and `vibefs_mount_freeze`): it copies, writes the new pointer and frees the old one in the same transaction. The free is not deferred because the draining region hands out blocks to nobody. A batch moves up to 16 extents or nodes, 4 MiB of data and 8 chunks, and looks at up to 512 files.
- **With the file in use.** There is no per-file lock: during the batch nothing runs, reads included. Between batches, whoever was waiting gets in, and there are 20 ms before the next batch. Copying a whole region stops everything while it lasts, reads included, for a time that grows with what the region holds. Measured under load on `vnd` disks, with 256 MiB regions: longest wait of 5 s. Moving everything file by file was tried on 24/12/2026 and discarded: the removal took twice as long and the longest wait was 14 s.
- **NetBSD.** Requests to the module are a `sysctl`. The request that starts a removal returns once the plan was accepted; the removal runs in a kernel thread, and status and cancel are requests of their own. During a removal `umount` (without `-f`), `mount -u -o ro` and a freeze are refused with `EBUSY` instead of waiting.
- **Failure.** If the commit of a batch fails, the mount goes read-only: memory already considers the old place free.
- **After a crash**, what was moved stays moved; repeating the command finishes. There is no automatic resumption, and the "draining" mark is not written to disk. The second copy of the critical metadata changes place in two writes (labels, then the freeing of the old place); a crash between the two leaves those blocks marked without an owner, the removal refuses with "run vibefsck", and after `vibefsck` (unmounted) it finishes. No data is lost.
- **Who uses it.** Today only disk removal. Defragmenting is left for later.


### Inode file (being implemented)

Decided on 23/12/2026: the inode number is no longer an address. It becomes the **position in an inode file**, and the blocks of that file can change region without changing any number. This is the only format: the previous design, in which the number was the address, is neither kept nor read (experimental project, no users).

**Number and chunk.** Inode `i`: chunk `i/64`, block `(i%64)/8` within the chunk, slot `i%8`. A chunk is 64 inodes in 8 contiguous blocks (32 KiB), inside one region, in any region. Index 0 is "none" and 1 is reserved (root in FUSE).

**Map: flat, duplicated table, not a tree.** A lost tree node would hide thousands of inodes, and the copy-on-write tree has no copy.

- *Map block*: common header, number `k`, owner (reserved) and 126 entries of 32 bytes {chunk address (0 = none), free mask, epoch, flags}: 8 064 inodes per block. Each block exists **twice**, on different disks when there are two or more; on read the higher version wins, and the other is redone.
- *Map index*: system file with a pair of addresses per map block, in region 0, with the extents in the inode and in the critical set (R31). `newfs` preallocates blocks, and the index grows by the same path as `grow`.
- Each inode records the chunk's **epoch**, so that an old copy, with a valid number and CRC, is refused.

**Chunk 0** stays in region 0, with its address in the superblock, and holds the system inodes and the root. The critical set becomes the system inode blocks, the region map, the device table and the map index. The journal is found through the inode in chunk 0, without consulting the map.

**Translation.** At mount time, the map goes into memory (about 5 MB for 10 million inodes); translating a number does no I/O and does not fail. If both copies of a map block are bad, its inodes give EIO and mounting for writing is refused. The translation is in `core/vibefs_imap.[ch]`; nobody keeps an inode address outside it and the cache.

**Allocation.** The group tree, its root in the region header and the free inode counter go away (it becomes the sum of the masks). Locality is kept: a new file goes to the region of the parent's chunk. A chunk that is entirely free has its slots written as free and its blocks returned with a deferred free (R09).

**Checking.** `check` gets a step before the directories: index, both copies, chunks without overlap, number, epoch and mask of each slot. An unreadable map or inode block is a structural problem: no space is freed and no link count is redone. `fsck` copies the good copy over the bad one, redoes masks and, only with confirmation, rebuilds a map block by scanning the inode blocks (excluding the journal log, which holds old images).

**Relocation.** See "File relocation". There is no block-to-owner map: draining a region scans all the inodes (including open orphans) and the subvolume and orphan trees.

**Stages**, each with the tests passing:

1. Isolate the translation from number to address, without changing the format.
2. Map module (`vibefs_imap`), with its own tests, not yet used.
3. Format switch: `newfs`, mount, allocator, cache, R31, `check`, `fsck`, tools and tests.
4. Robustness: crash injected at every write, targeted corruption, rebuild in `fsck`.
5. Relocation of extents and tree nodes.
6. Relocation of chunks and map blocks; remove a disk with everything spread out.

### Self-sufficiency and import (R25)

- Each disk introduces itself on its own: `fs_uuid`, name, `dev_uuid`, index and the list of all members.
- Nothing depends on path or order: the disks may come back as `sd` instead of `wd`, on another controller, as iSCSI or as an image file.
- Journal, subvolumes and properties stay inside the file system.
- The second copy of the critical metadata of region 0 (R31) is found through the superblock of any disk, by disk and physical position, without depending on the region map or on paths.
- `vibefsctl scan [-pv] [-S sector] [disk...]` reads the disks and lists the file systems found, grouped by `fs_uuid`, without writing anything: the disks present (index, `dev_uuid`, path, size, state, generation) and the missing ones (index and `dev_uuid` taken from the member list of the labels). Without disks on the command line, on Linux it goes through `/proc/partitions`, reads only whole disks whose GPT is ours or that have no GPT, and partitions of disks without a GPT of ours; on other systems the disks are named. Besides present and missing, it flags: duplicates (another set with the same `fs_uuid`, the case of the storage copy), snapshot copy (freeze mark), different freeze marks between disks (incomplete copy), recreate that did not finish (pending identity), different generations, dirty and damaged label. `-p` gives one line per fact, fields separated by tab (`fs`, `disk`, `missing`, and `other` with `-v`), for scripts; `-v` also shows what is not Vibe FS. Exit code 0 if the scan ran, 1 on error.
- `mount -t vibefs NAME /mnt` works directly: `mount_vibefs` does the scan in user space and hands the list of disks to the kernel. It also accepts the explicit list, for example `-o dev=/dev/wd2,/dev/wd3`.

### Missing disk

- Without an option, the mount is refused.
- With `-o degraded`, it mounts read-only, for rescue; reads of absent regions return an I/O error.
- A disk that disappears with the system mounted (R30): the persistent error leaves the system read-only, without losing what is already on disk. The state, the trigger, the query and the return to normal are in "Operations layer". When the disk comes back, the system is remounted: with journal replay.
- The disk of region 0 is not indispensable for opening: its critical metadata (region map, device table and system inodes) has a copy on another disk (R31), and with `-o degraded` the file system opens and is described, read-only. What lives in region 0 itself (root directory, subvolume table) gives an I/O error while the disk is missing. If the disk of the copy is missing, that of region 0 is enough; if both are missing, there is no way to open.

### Multihost protection

While mounted, the label records the machine that mounted it and slot 0 of the heartbeat area receives a counter updated every few seconds. If the file system is dirty and the heartbeat moves, the mount is refused, on another machine or on the same one.

- Slot 0 is block 0 of the heartbeat area file. At each interval (5 s by default, adjustable), the counter and the block version go up, and the date, the UUID and the name of the machine are included. The write goes straight to disk, with flush, going through neither the cache nor the journal.
- The heartbeat only runs on a write mount with `MULTIHOST`. The first beat comes right after the dirty labels, and the last one, before the labels become clean at unmount.
- When mounting for writing a dirty system with `MULTIHOST`: it reads the counter, waits two intervals and rereads. If it changed, it refuses with `EBUSY`, saying the name of the machine that is beating. The dates of the two machines are never compared.
- With the counter stopped, the dirty system rule applies: read-only, or `-f` (see "Mounting and unmounting").
- `-f` mounts without waiting for or checking the heartbeat.
- Without `MULTIHOST`, there is no heartbeat, and a dirty system is refused right away.
- The UUID and the name of the machine come from the OS layer. In user space, the UUID comes from `/etc/machine-id` (or `/var/lib/dbus/machine-id`); without it, from a hash of the machine name. In the NetBSD kernel, the source is defined together with the module.
- The state field of the slot has no defined values yet and stays 0.
- Whoever writes without mounting (`fsck_vibefs`, `vibefsctl recreate` when the labels are dirty or frozen, `vibefsdebug critical -r` and `journal -r`) checks the heartbeat first (`vibefs_fs_in_use`); `vibefsctl grow -U` forces the mount over dirty labels but not over a heartbeat that moves (`VIBEFS_MNT_ALIVE`). `newfs_vibefs` does not look at it.

### Devices in use (same machine)

The names in the mount table are not evidence: it shows one device of a file system. What the system enforces is used instead (`os/user/vibefs_user_hold.c`, applied by `vibefs_user_dev_open` to every device opened for writing, and to the devices of a read-only mount with `VIBEFS_USER_HOLD`):

- **NetBSD disks.** specfs lets a block device be open once (`EBUSY`), and the module (`vibefs_nbdev_open`) and rump (through etfs) keep every member open. The tools find the block node of a disk with `devname(3)` and, for a node made after boot that its data base does not have (an LVM volume), by searching `/dev` for a block node with that device number. The tools read and write the raw device, which says nothing, so they also open the block device (read-only) and keep it: it fails on a mounted disk and keeps a mount out while the tool runs. For a writer, the partitions of the disklabel that overlap the one named are tried too; a whole disk with a wedge open fails by itself, because dk(4) holds the parent.
- **Linux disks.** `O_EXCL`.
- **Image files.** `flock(2)`, exclusive for a writer and shared for a read-only mount; a writer also looks for a `vnd(4)` (NetBSD, `VNDIOCGET`) or loop (Linux, sysfs) device on the file that is in use. `rump_vibefs` takes the lock itself before rump starts (on the first image of a read-write mount libukfs takes a record lock, which does the same job), and the module takes the same lock on a file mounted directly (`VOP_ADVLOCK`). For a mount of a `vnd(4)` disk, of a partition of one or of a wedge on one, the module locks the same bytes of the backing file (two partitions can each be mounted); it takes the vnode from the softc of the `vnd`, so this works on any file system with locks. A direct read-write mount of a file also asks whether a `vnd` on it has its block device open. A mount update to read-only, or one to read-write that fails, leaves the locks shared.
- **One image on several `vnd(4)` units.** A writer of a `vnd` disk, partition or wedge (the tools, `rump_vibefs`, the module) is refused while another configured unit has the same file, in use or not. It is one test of the configured units: no locks, and nothing about which partitions overlap.

A disk removed from a mounted file system is given up at once (the module closes it; the daemon calls `vibefs_user_dev_release`). Not covered: other machines (the heartbeat), programs that are not these tools, file systems without locks, a `vnd` or loop device written by a user program while the file under it is mounted directly, and layers on top of a `vnd` (`cgd`, `ccd`, RAIDframe, LVM).

## Journal

### Type

Physical redo journal: it writes the new image of each changed piece of metadata, and recovery copies these images to their places. Two record units:

- the whole metadata block (4 KiB), for tree nodes, bitmaps and region headers;
- only the inode (512 bytes), when the change is in an inode.

Logging only the changed bytes, like JFS, is a future optimization, as a new version of the log format.

### Version rule

Every metadata block and every inode has a version counter that goes up on each change. In recovery, a record is only applied if its version is greater than the one on disk. Replay becomes idempotent and safe.

### Where it lives

- System file with preallocated, contiguous extents, pointed to by the log table. It stays inside the file system (R25).
- The log table is born with one entry.
- Default size: 0.1% of the file system, between 32 MiB and 1 GiB, adjustable in `newfs`.
- A log on a separate disk (SSD), as a member with the "log" role, is left for later.

### Cycle of a transaction

1. **Reserves** the worst case of space in the log; if it is full, waits for the checkpoint.
2. **Changes** the blocks in the cache, which are pinned and cannot go to disk.
3. **Group commit:** several transactions in a single write. Each one has a descriptor (address, version and size of the images), the images and a commit record with CRC32C covering everything. The checksum detects a half-done commit.
4. **Checkpoint:** the blocks are written to their final place at leisure; when all those of a transaction are written, the start of the log advances. The log is circular.

Commit interval: 5 seconds by default, adjustable at mount time.

**The gate.** A commit takes the dirty blocks of the cache with the operations held, so whatever changes metadata is between `txn_enter` and `txn_leave`. That includes what is not a system call: each repair of names and link counts by `fsck_vibefs`, each record of the orphan list processed at mount, remount and unmount (which may commit between two records, so that a long list does not pile up more than the journal holds), each step of the freeing of a big deleted file, each piece of the free-space summary, and each inode that a synchronization had still to write (it may hold the last reference and delete the file; the cache may be committed between two inodes too).

**A transaction is never split.** What an operation does between entering and leaving is in one transaction, whole. For that:

- **Credits.** Who enters says the most blocks it may dirty (`vibefs_mount_txn_enter_n`: 8 for reading and times, 110 for a name made or removed, 240 for a rename or a step of a long operation). It enters only if that fits in the journal together with what is dirty, what the transaction being written would bring back if it failed, what the commit itself will dirty (the bitmap blocks and headers of the runs freed, counted by the allocator, `vibefs_alloc_owed`) and what those already inside asked for. If it does not fit, it waits for one of them to leave, or makes a commit. Who waits enters in order of arrival: a small operation does not pass a big one, which would never find room otherwise. If the commits keep failing (ten tries, a tenth of a second apart) the file system fails: there is nowhere to keep more changes.
- **Steps.** An operation without a bound is a sequence of transactions, and leaves the gate between them (`struct vibefs_step`; see "Long operations"). A step counts what it dirties by the worst case of the tree of the file and stops before 170 blocks (half of the capacity, in a small journal).
- **Fail stop.** If in spite of that more is dirty than the journal holds (a count that is wrong, or a journal of a few blocks from an earlier version, on which one operation may not fit), nothing of it is written, then or later: the file system fails, and the disks keep the last commit, which is consistent. The log says how many blocks there were.

What one transaction dirties was measured and bounded by the structures: at most 87 blocks for a rename with trees at the largest height of the format, 54 for removing a name of a file in use. The smallest journal of `newfs` (1024 blocks) holds 1019 images.

### Data: ordered mode only

The data of a file is written before the commit of the transaction that allocated its blocks, with a disk cache flush (`DIOCCACHESYNC` on NetBSD). If the device does not accept the ioctl (`ENOTTY`, `EOPNOTSUPP`, `ENODEV`), the module goes on and warns in the log, once per disk, at the first flush (that of the mount for writing). After a crash, garbage from another file never shows up inside a file. There is no writeback mode and no data journal; the inline data of the inode goes into the log naturally. Writing through the page cache, not yet implemented, is designed in "Cached write path".

### Long operations

Each is a sequence of transactions, and each transaction leaves the file system consistent:

- **Truncate.** The first one sets the size (and the attributes and times) and, if there is much to free, writes the "truncate" record in the orphan list; that one and the next ones free the blocks from the end back; the last one takes the record away. The next mount finishes one that a crash cut. Until it ends, the blocks past the size are in the map and nobody sees them: whatever would make the file grow over them (write, `map`, `fallocate`, a bigger size) finishes the truncation first.
- **Delete.** The name goes in one transaction, with the first blocks. If there are more, the same transaction has the "delete" record, and the inode goes to a list in memory (`vibefs_ictx_reclaim`), from which nobody can get it. Who deleted it frees the rest before returning, one transaction at a time, and no other operation pays for it; a sync frees what was deleted before it, an unmount, a remount and a thaw all there is, and the next mount what a crash left. A rename over a big file is the same. The free of an open file at its last close too; in a frozen file system it waits for the thaw.
- **Write, map and conclude.** Each transaction has the blocks and the size of the part done: a crash leaves a shorter write, as POSIX allows. The other writers and truncations of the file wait for the whole call (`vibefs_ic_long_enter`); a reader can see part of it.
- **`fallocate`** gives the blocks in several transactions and the size in the last one: a crash (or an `ENOSPC`) leaves some of the blocks allocated, not written, past the size or in what were holes. **Punching** makes the hole from the beginning to the end.
- **Draining a region**, growing and removing disks: each batch of files, each region extended and each region copied is a transaction, with the progress in the region map.
- **TRIM** changes no metadata, and gives way to the commits between two steps. A remount to read-only waits for the step under way, and the next one ends with `EROFS`.

Commits, other operations, a freeze or a remount can come between two steps. A remount to read-only finishes the deletes in the list; an operation cut by it returns what it did (a short write, a truncation that the orphan list finishes) or `EROFS`.

### Recovery at mount

1. With `RECOVER` set, reads the log from the last checkpoint up to the last valid commit.
2. Applies the records by the version rule.
3. Processes the orphan list.
4. Resumes interrupted long operations.

### How it is implemented (phase 2)

What the code does today, and where it departs from the design above (the general design still holds; what changes is that the first implementation is simpler and equally safe):

- **A transaction is a `sync`.** The `sync` (from the user, from the writer thread every 5 s, from `fsync`, from unmount) holds back the operations that change metadata, copies all the dirty metadata blocks (the *images*, already sealed), releases the operations, writes the images to the log, commits, writes the images to their places and tells the log. No metadata block goes to its final place except through a transaction; the cache grows instead of writing a dirty block to make room (up to 4 times the size; operations ask for a commit when the dirty amount passes half).
- **Atomic operation.** The VFS operations (`vibefs_vfs_*`) sit between `vibefs_mount_txn_enter` and `vibefs_mount_txn_leave` (at the gate of the operations layer). The commit waits for all of them to leave and holds back new ones only for the time it takes to copy the images. This way a transaction never has half of an operation (or of a step of a long one). The `sync` itself does not count as an operation (otherwise it would wait for itself).
- **Only one transaction in the log.** The next one only starts after the journal superblock says the previous one is in place. The log does not need circular start and end, the version rule is not necessary (the images are whole blocks and repeating a replay is harmless) and recovery reads at most one transaction. `RECOVER` is not used: a crash leaves the labels dirty, and a dirty system with `LOG` is mounted without `-f`, with replay.
- **Order.** Before writing the log, flush of the disks (the file data, written directly, is already on disk: ordered mode). Commit: descriptors, images and commit block, then flush. Checkpoint: images to their places (the critical blocks of region 0 follow the order of R31), flush, journal superblock, flush. Freed blocks only return to the allocator after that (R09). The blocks of the transaction stay pinned in the cache (they are not evicted) until the checkpoint finishes.
- **Lack of space.** An operation cannot issue `sync`. That is why the allocator, with the disk almost full and pending blocks, asks for a commit before the next operation starts (`vibefs_alloc_wants_commit`).
- **Log smaller than the dirty set.** It cannot be: the gate keeps what is dirty below what the log holds, and if it fails the file system stops with the last commit (see "Cycle of a transaction").
- **A read-only mount** does not replay (does not write): if there is a committed transaction that is not in place, it refuses with `EBUSY` and the message says to mount once for writing or to run `vibefsdebug journal -r`. `vibefsdebug check` reports the pending transaction.
- **Mandatory journal.** Every file system has a journal; there is no `newfs_vibefs -j 0` nor `vibefsctl journal add|remove`. A system without the `LOG` bit (made by an earlier version) is not mounted, not even read-only, and `fsck_vibefs` refuses it (`ENOTSUP`, "no journal"); `vibefsdebug check` reports it as a problem. There is no conversion: the data is copied with the version that wrote it. The bit and the format version did not change. An intact journal superblock of unknown version is refused in any mount and is not rebuilt.
- **Damaged journal** (unreadable log table or journal superblock): there is no mount for writing, nor `remount` for writing. The only exception is the rescue mount, read-only, to copy the data: accepted with clean labels, or with `-o ro,force` if dirty (the metadata may be half-done). It never writes.
- **Rebuild by `fsck_vibefs`.** The journal is found through inode 12 (one extent in region 0). First the log table, which has only one copy and can be deduced from the inode, is rewritten if it does not say what the inode says; with that the journal may be intact, and a pending transaction is applied normally. If the journal still does not open, an empty journal is made in the same place: blocks 1 onward zeroed, flush, superblock last, flush (if interrupted, just run it again). With dirty labels this can lose a committed transaction applied halfway, and for that reason it is only done with `fsck_vibefs -J`. With `-n` nothing is written. If inode 12 is lost in both copies, `fsck_vibefs` does not guess the place: it says to copy the data in a read-only mount.
- **`vibefsctl recreate`** applies the pending transaction before touching the device table and refuses a journal that does not open (first, `fsck_vibefs`).
- **`newfs_vibefs -j size`**: from 4 MiB (1024 blocks) to 1 GiB. The default is 0.1% of the system, from 32 MiB to 1 GiB, at most one eighth of the system (64 MiB give about 8 MiB) and half of region 0, and never less than 4 MiB; a size that does not fit in region 0 is refused. The log is a system inode (slot 9 of the first group of region 0) with a single extent in region 0, right after the heartbeat area; entry 0 of the log table points to it. The mount still accepts journals of 8 blocks or more, like those made by earlier versions.

## Integration with operating systems

### Code architecture

- **vibefs core** in portable C, BSD license: format, B+ trees, allocator, journal, metadata cache, directories and inodes.
- **Thin OS layer** below the core: block I/O, locks, memory, time and threads.
- **Clients of the core:**
  - NetBSD kernel module (`vibefs.kmod`);
  - `rump_vibefs`: the same module in user space via p2k/puffs, like `rump_ffs`;
  - FUSE driver on Linux (libfuse low-level);
  - user tools and tests.

Porting to another operating system means writing only the OS layer and the glue with its VFS.

### Code conventions

- C11, compiling without warnings with `-Wall -Wextra -Werror` on gcc and clang, and with the same Makefile on GNU make and BSD make.
- Everything in the repository is in English: identifiers, comments, documentation and commit messages.
- Every source file starts with the complete header of the 2-clause BSD license (SPDX line, copyright of Vicente Melo and the text of the two clauses), as in the NetBSD tree.
- Little-endian fields of the on-disk structures use byte types (`vibefs_le32_t` is a `struct` with `uint8_t b[4]`), read and written only by accessor functions. Using a field as an integer is a compile error, and the structures have no alignment or implicit padding. `_Static_assert` checks the size and offset of each field.

### Division of responsibilities

| Part | Who takes care of it |
| --- | --- |
| Metadata cache and journal | The core, with its own cache, the same on all systems |
| Data cache | The operating system: kernel page cache in FUSE; on NetBSD, `write` and `mmap` through UBC with write-behind (see "Cached write path") |
| Vnodes | NetBSD's `vcache`, with the inode number (64 bits) as key |
| Locks | Per inode, per region and for the journal, inside the core |

NetBSD's WAPBL (`vfs_wapbl.c`) serves as a study of integration with the buffer cache, but is not reused: it has neither the per-block version rule nor ordered data mode.

### Metadata cache

- Fixed size, 64 MiB by default, adjustable at mount time.
- Interface by copy only: read and write a whole block, read and write an inode. The caller never holds a reference to a cache buffer.
- The checksum is verified once, on the read from disk, and computed on the write. The block in memory is not verified again on each access: memory is assumed not to corrupt (decision for performance).
- On reading from disk, the cache verifies the checksum. A block with a damaged header is refused. In an inode block, each slot is verified on its own: only the damaged slot is refused, until it is rewritten whole.
- Writing only marks the block as dirty; in an inode block, it marks the slot. Version and checksum are computed on the way to disk: a block with a header is sealed whole, with the version increased; in an inode block, only the dirty slots get a new version and checksum, and the others stay as they are on disk.
- The version in the cache never goes back: whoever writes a copy read before another write does not lower the version the cache already has.
- 2Q replacement (Johnson and Shasha, VLDB 1994), so that a search or a backup that goes over everything once does not empty the cache. A new block enters a probation queue (first in, first out), with a quarter of the cache size. When it leaves it, only its address is remembered (the ghosts, half the number of cache blocks). Requested again while remembered, the block goes to the main queue, where the least recently used one leaves. Using a block on probation does not promote it: the 8 inodes of a block, read one after another, are worth one use.
- Eviction: the oldest clean block of the probation queue leaves, if it exceeded its share; otherwise, that of the main queue; if the chosen queue has no clean block, that of the other. If there are only dirty ones, the oldest is written and then leaves.
- A freed block is forgotten entirely, including its address: reused, it starts on probation.
- The ghosts are allocated at mount time, from 8 to 10 bytes per cache block (128 KiB at the default of 64 MiB).
- A thread writes the dirty blocks every 5 seconds (adjustable). `sync`, unmount and lack of space in the cache also write.
- Each batch goes in address order and ends with a flush of all disks.
- A write that fails leaves the block dirty, for a new attempt.
- The B+ tree uses the cache through the tree's block interface; when a block is freed, it leaves the cache before going back to the allocator.
- A crash leaves the label dirty; the next mount for writing applies the pending journal transaction, without `force`.

#### Dynamic cache size

The fixed 64 MiB are little for a system with millions of files in use (each inode takes 512 bytes on disk: 10 million inodes are 5 GiB). The size now follows use, between a floor and a ceiling.

- **Per mount.** Each mount point has its floor and its ceiling. There is no overall ceiling: the ceilings add up, and accounting for the memory of several mounts is up to the operator.
- **Grows with use.** The cache starts empty and grows as blocks are read, up to the ceiling. The size of the file system does not enter the calculation: files nobody uses take no memory.
- **Mount options.** `cachemin=` and `cachemax=`. A plain number is in MiB; with `%`, it is a percentage of total RAM, converted at mount time. Defaults: `cachemin=64` and `cachemax=10%` (starting points, to be confirmed by measuring). `cachemin` greater than `cachemax` refuses the mount with a message. Today's `cache=N` remains valid, as a fixed size (floor and ceiling equal to N).
- **Small machine.** The default floor also needs a limit proportional to RAM.
- **Shrinks under pressure.** When memory is short (NetBSD: free below `uvmexp.freetarg`; Linux, in FUSE: less than 5% available), the cache stops growing above the floor, and the writer thread releases on each round one eighth of what is above the floor, clean blocks only; the changed ones leave after being written. A read-only mount does not have this thread: in it the cache stops growing, but does not shrink while idle. The floor is not allocated at mount time: it only says how far pressure can make the cache go down. The metadata cache gives way after the data cache.
- **Excess with journal.** With everything changed, the cache goes past the ceiling until the transaction goes out: at most 3 times the ceiling extra, limited to 128 MiB.
- **Aging (optional, not implemented).** Release blocks unused for hours, without going below the floor, by the thread that already writes the dirty ones. It serves mainly FUSE and whoever wants low consumption after a peak.
- **View and change.** `vibefsctl cache mountpoint` shows, per mount, the usage, the floor, the ceiling, the hits and the evictions; `-m N` or `-m N%` changes the ceiling without unmounting.
- **Wired memory or not.** On NetBSD the cache is kernel memory and never goes to swap. In FUSE it is process memory and can go; locking it (`mlock`) is an open decision.
- **Replacement.** 2Q, described above. With a variable-size cache, the size of the two queues and of the ghosts follows the ceiling. SIEVE was studied and discarded: consecutive touches on the same block make it lose the hot set in a scan.
- **Related.** CRC32C is computed in software, byte by byte; the processor instruction (SSE4.2, ARMv8) reduces the cost of each metadata read and write without changing the format.

### Possible improvement: rethinking the locks

A performance note, with no commitment and outside the requirements. Today two single locks per mount cover whole operations: the names one (`ix_nslock`, exclusive for every directory change, in any directory) and the metadata cache one (`c_lock`). FFS locks per directory. In the Enlightenment build the `sys` of Vibe FS is about 1.55 times that of FFS; how much of this is lock contention was not known. Measured later with `lockstat` during the build: about 0.25 s of contention in 2 minutes, that is, the global locks are not the bottleneck (waits on condition variables were not included in the measurement). Decided on 25/12/2026 not to touch the locks for now.

Before changing, measure with `lockstat` during the build. Candidates: per-directory lock (with a defined order for `rename` between directories), cache lock split by address ranges, lockless reads on the lookup paths (RCU or `pserialize` on NetBSD, sequence counters) and per-CPU allocator ranges. The protection against directory cycles and the lock order must remain valid.

### Mounting and unmounting

At mount:

1. Reads the labels of all disks; the one with the highest generation wins. Missing disk: see "Missing disk".
2. Unknown format version: refuses. Unsupported `incompat` bit: refuses. Unsupported `ro_compat` bit: read-only.
3. A read-only mount writes nothing: neither labels, nor heartbeat, nor metadata.
4. Dirty system, write mount: with `MULTIHOST`, first the heartbeat check (see "Multihost protection"); then, it refuses with a message that suggests mounting read-only or running `vibefsdebug check`. `-f` forces.
5. Writes the labels as dirty, with generation +1, date and mount count and the machine that mounted. Only then do the heartbeat and the cache start. In the write mount, between the heartbeat and the cache, it rewrites the copy that lost of each critical piece of metadata of region 0 (R31, "Double copy of the critical metadata of region 0").
6. If something fails after step 5, the labels go back to the previous state, because no metadata was written: clean, or dirty if the mount was forced after a crash.

At unmount: stops the writer thread, writes the free space summary and all the dirty blocks (address order, flush), releases the allocator's pending blocks and writes again (repeating while some `sync` still releases blocks), writes the clean labels (generation +1, with the next value of the inode generation counter) and only then stops the heartbeat. If any write fails, or if the allocator lost blocks or left a region half-done during the mount, the labels stay dirty and the unmount returns the error.

Write order:

- Dirty labels, with flush, before any metadata.
- Dirty blocks in address order, with flush at the end of each batch. The critical blocks of region 0 (R31) have their own order, within the batch: original, flush, second copy, flush.
- Clean labels only after all the dirty blocks and the flush.
- Labels: one copy on all disks, flush, the other copy, flush. On each disk the first is the one that is damaged or older (the primary when both are the same): a write cut by a crash then never hits the last good copy, not even in the first write after another crash. Each disk keeps its own part of the label; the shared part is the same on all.

### Kernel or user space

**Phases 1 and 2 (single node)**

| Platform | Where it runs |
| --- | --- |
| NetBSD, kernel module | Everything in the kernel, with no permanent daemon |
| NetBSD, `rump_vibefs` | A process in user space; optional, for development or for those who do not want a module in the kernel |
| Linux, FUSE | The FUSE daemon itself, with the whole file system inside it |

- Background work runs in kernel threads: journal commit and checkpoint, orphans, region draining, multihost heartbeat.
- The user tools run only when called: `mount_vibefs` does the scan and hands the list of disks to the kernel; `vibefsctl` requests operations from the kernel by ioctl on the mount point, and the kernel executes them.

### mmap, DIO and CIO (R27)

**mmap**

- NetBSD: comes from UBC/genfs (`rump_vibefs`, through p2k, has no `mmap` of its own). In `MAP_SHARED` with write, the block is allocated on the page fault; holes and "unwritten" extents are already handled by the format.
- FUSE: through the Linux kernel page cache.

**DIO (`O_DIRECT`)**

- NetBSD: the module does not use `genfs_directio`, which depends on `VOP_BMAP` and `VOP_STRATEGY` (Vibe FS does I/O through the core's device layer). The request goes through a kernel buffer straight to the core, without staying in pages; there is one copy. Before writing, the cached pages of the stretch are written and discarded (in units of a whole data block), and no page fault creates another in the middle (`genfs_node_wrlock`); in concurrent write, which does not take this lock, each written piece has the pages read in the meantime discarded.
- Unaligned requests follow the same path; the core reads and rewrites the partial blocks. On read, a stretch that has pages in memory is read from them, without writing anything first: they have the newest data, and forcing the write would hold up the read during a freeze.
- New space: as in uncached write, the data goes to disk before the transaction that makes it visible (ordered mode).
- FUSE: libfuse's `direct_io` option per open with `O_DIRECT`; the daemon writes to disk before replying.

**CIO (Concurrent I/O)**

DIO without the exclusive lock: several threads write to different stretches of the same file at the same time, coordinated by the application (typically a database). The order of two overlapping writes is not defined.

- Each inode has two locks: the I/O one, which can be shared, and the one for the extent tree and the size.
- Concurrent write (`vibefs_ic_write_shared`) applies only to **4 KiB-aligned overwrite of already written blocks, within the on-disk size, with nothing pending**: it takes the shared I/O lock and the tree lock only in the short steps. It does not allocate, extend or convert extents; any other case goes back (`EAGAIN`) to the normal path, with the exclusive I/O lock. Append-only, immutable or setuid/setgid files also go through the normal path.
- With the file preallocated **and already filled** (databases do this), all writes are concurrent. A `posix_fallocate` alone is not enough: the first write of each block converts the extent and is serialized.
- NetBSD: `vn_write` calls `write` with the vnode lock held exclusively. For a CIO file, an aligned write inside the file releases this lock while the data goes to disk, protected by `fstrans` against forced unmount and `revoke`, and retakes it at the end. The lock also protects the descriptor offset, so it is only released on a **positional** write (`pwrite`/`pwritev`, which databases use): the module recognizes it because no write descriptor of the process for the file is at the offset of the request. A plain `write`, and a `pwrite` that coincides with that offset, keep the lock and are serialized. With `O_DIRECT` only, without CIO, the lock is kept: it is DIO, serialized as in FFS.
- Linux (FUSE): the daemon writes in parallel, but what allows parallel writes on the same file is the kernel, with `FOPEN_PARALLEL_DIRECT_WRITES` (libfuse 3.15 or newer). In earlier versions (the 3.10 of Oracle Linux 9, for example) the kernel still serializes per inode, and the flag does not take the file out of the cache: that would bring no gain and would prevent shared `mmap`. With libfuse 3.15 or newer, a CIO file is opened with `direct_io` and **does not accept `MAP_SHARED`** (except on kernels that allow `mmap` with `direct_io`).
- Activation: `-o cio` in NetBSD's `mount_vibefs` (the whole file system) or the `CIO` flag on the inode, with `vibefsctl cio on|off|status path...` on files or directories; new files inherit the directory's flag. Only the owner or the superuser changes the flag. The tool uses an `ioctl` (`vibefs_ioc.h`), the same in the module and in FUSE. In FUSE the flag takes effect from the next open, and there is no `-o cio`.
- Format: just one bit in the inode's internal flags.

### Cached write path

On NetBSD (module and rump) the data goes through the page cache and goes down later. Decision (22/12/2026): it is accepted that, in a crash, recent data without `fsync` is lost, as in FFS and ext4. In FUSE nothing changes: `writeback_cache` stays off and `vibefs_ic_write` stays as it is.

**What is still guaranteed**

- Data from another file never shows up inside a file.
- The file system remains consistent, with the same journal.
- What `fsync`, `O_SYNC` or `O_DSYNC` confirmed is on stable media.

**What no longer holds:** a file written recently and without `fsync` may come back from a crash shorter, with zeros in recent stretches, or, in an overwrite, with a mixture of old and new data. The window is the interval of NetBSD's `syncer` (tens of seconds), not the 5 s of the metadata writer.

**Three steps in the core**

1. **Map** (`write` and write page fault): under the inode locks, allocates the holes as "unwritten" extents, **reserves the worst-case metadata blocks** of the pending conversions (an extent split in three may require new nodes in the tree) and changes the size **in memory**. `ENOSPC` appears here, to the caller.
2. **Write** (later): consults the map and sends the requests to disk, asynchronous. Does not allocate blocks.
3. **Conclude** (after the disk replies): marks the stretch as "written", if it was not, advances the **on-disk** size and returns the reserve.

The inode now has two sizes: the in-memory one, which `stat` and `read` use, and the on-disk one, which goes into transactions. **All** data I/O that ends beyond the on-disk size goes through "conclude", even on an already written extent (an append in the last block, for example); only an overwrite entirely below it is exempt. The on-disk size is the larger of the one already in effect and the end of the concluded stretch, limited to the in-memory one. Operations with no pending data (truncate that grows, `fallocate`, inline file) change both sizes in their own transaction.

**The I/O only finishes when "conclude" finishes.** Until then the pages remain busy (their `biodone` is only delivered after the conversion) and cannot be freed or reread. Without this, a reread would find the extent "unwritten", would return zeros and a partial write could write them over the data. Every wait for I/O in this design includes "conclude".

**Ordering rules**

- **R1. Commit does not wait for data.** An extent only becomes "written" after the I/O has finished, and the flush of the disks before the log (already existing) takes this data to the media before the map is committed.
- **R2. Blocks are only freed with no I/O in flight.** Truncate, delete, punch hole and the undo of a "map" first discard the pages of the stretch and wait for the I/O already sent, with "conclude"; only then do they take the blocks out of the map. The free deferred until the commit is not enough: a late write could land on an already reused block, and a late "conclude" would mark a new extent as written.
- **R3. Region copy is a barrier for data.** Removing a disk, shrinking and freezing follow this order: (1) close the submission of data writes (the `syncer` skips the mount, the `pagedaemon` gets `ENOMEM` without waiting, the `write` that waits stays stopped); (2) wait for all the I/O and the "concludes"; (3) only then freeze the metadata operations (`vibefs_mount_freeze`) and sync; (4) copy and switch the map; (5) reopen. Pages still dirty are written later, already through the new map, because the address is looked up at submission. The core does not know the pages: the mount has three operating system hooks, "write what is dirty", "stop the data" and "resume". The freeze writes the dirty data before stopping.
- **R4. The unit of conversion is the data block.** With a data block larger than the page, the first write of an "unwritten" block writes the whole block (what is not in the cache goes as zeros). Two writes to the same unconverted block are serialized **until the conversion**, so that the zeros of one do not erase the data of the other.
- **R5. The zeros after the end of the file** are still maintained: the partial page is written filled out with zeros.

**Locks and waits** (so that there is no deadlock among I/O, commit and freeze)

- Nobody waits for I/O, "conclude" or the dirty ceiling **inside the transaction gate** or with the inode's I/O lock (`ic_io`). Truncate and `fsync` wait before entering; the `write` that hits the ceiling leaves the gate, waits and reenters.
- "Conclude" is an ordinary metadata operation, on its own thread: it takes only `ic_lock`, never `ic_io` or the vnode lock. Since whoever is in the gate does not wait for it, the commit can always close the gate and reopen it.
- During the freeze (R3) there is no pending "conclude", by the very order of the steps.

**`fsync` and `fdatasync`**

1. Writes the dirty pages of the file and waits for **all** its I/O, with "conclude", including what the `syncer` sent.
2. Checks the saved error (below).
3. Does the `sync` (commit, with the flushes).

In the first version the `sync` is that of the whole file system, as today. An `fsync` of just the file, which weighs on databases, is left for optimization. `mount -o sync`, `O_SYNC` and `O_DSYNC` follow the same path before `write` returns.

**Errors**

A data write that fails due to a disk error, or a "conclude" that fails for any reason that is not solved by repeating (`ENOMEM` is repeated), triggers the disk failure (R30) and the system goes read-only. The error is **saved in the mount**, marked before the pages are released, and does not depend on there still being pending pages: from then on `fsync`, `fdatasync`, `sync`, `O_SYNC`, `close` return `EIO`. The unmount works, because refusing it would not bring the data back. If the data is lost due to a full disk (only possible in edge cases, since "map" reserves beforehand), the saved error is `ENOSPC` and the system remains writable. The check comes before, and independently of, the "read-only" test (on NetBSD, a page whose write failed becomes clean, and the next `fsync` would find nothing to do). No background write error can turn into a successful `fsync`. This applies to **data**, which is lost. Metadata stays in the cache and is retried, as today: if the disk comes back, the next `sync` writes it. Today `fsync`, on NetBSD and in FUSE, returns the result of this attempt. The mount's `sync` on NetBSD still returns 0 after a failure, on purpose: an error there would make an ordinary `umount` fail.

**Memory**

- **The `pagedaemon` does not write.** Writing requires consulting the map, which takes core locks and may read metadata. The `gop_write` called by it returns `ENOMEM` and the pages stay dirty.
- **Dirty limit.** On crossing each 1 MiB boundary in a sequential write, the write of the previous stretch is started, as in FFS. The module counts the pages dirtied by `write` and by the `mmap` write fault; on passing 1/16 of memory (at most 256 MiB), whoever is dirtying writes everything of the mount before continuing. During a write of everything, the 1 MiB trigger is suspended, so that it comes to an end.

**Full disk and the reserve**

- The reserve is for the worst case and almost all of it comes back when the data goes down. Therefore, before returning `ENOSPC` (in `write`, `create`, `mkdir`, `mknod`, `symlink`, `link`, size change and `fallocate`), the module writes what is pending in all files and tries once more.
- Only what becomes pending is reserved: writing behind an already reserved block requires no new reserve.

**How the NetBSD module stands**

- `write`: "map" (size and blocks), copy through a kernel buffer to the pages (`ubc_uiomove`), trigger per MiB. `O_SYNC`, `O_DSYNC` and `-o sync` write the stretch and do the `sync`. What does not fit in "map" at the end of the disk goes through the old direct path.
- `gop_write`: consults the map and submits without waiting; a module thread does the "conclude" and releases the pages.
- `mmap`: a page read in enters read-only; the first store faults, does the "map" there and enables writing. Without space, the process receives a signal and nothing is lost.
- Truncate and punch hole write and discard the pages of the stretch before taking out the blocks.
- Freeze: the stop has two phases. First no more "modification section" starts (truncate, punch, write fault, write that waits) and lazy writing is refused; after the sections in progress end, nothing else is submitted and what is in flight is awaited.
- The times are those of the write: write-behind changes neither `mtime` nor `ctime`, otherwise a file written earlier could end up newer than one written later (`make` would recompile). The exception is the file mapped for writing (`VI_WRMAP`), as in FFS: a store to an already released page generates no fault, and only the write reveals it.
- The `mtime` set by hand after a `write` (`cp -p`, `tar`) is not undone by write-behind.
- rump: `write` and write-behind are the same; `mmap` does not go through p2k. Rump does not clear the "page being written" mark nor redirty the refused page, and the module does that.

**Known limitations**

- A synchronous `msync` started during a freeze keeps its pages busy until the thaw; reading those pages waits.
- Storing via `mmap` to a page already released for writing, after a `utimes`, does not update `mtime`.

**How the core stands**

- The operations are `vibefs_vfs_map`, `vibefs_ic_bmap`, `vibefs_vfs_conclude` and `vibefs_vfs_unmap` (`vibefs_inode.h`, `vibefs_vfs.h`).
- "Conclude" applies per I/O request, not per "map": each inode keeps the pending stretches, which are the blocks that are unwritten or that go past the on-disk size. Concluding a stretch that is not pending does nothing. When the set empties, the two sizes become one again.
- The metadata reserve is a counter of the mount, with slack over the worst case; `statfs` counts it as reserved space. It is promised before any change. Data does not take what is promised; metadata may, on top of the removal reserve.
- `unmap` undoes a "map" that will not be written, and receives the size the file had before.
- Truncate and punch hole discard the pending stretches they take away. A block cut in the middle must have been concluded before (`EBUSY`). The old `write` over a pending block also gives `EBUSY`.
- Without the operating system hooks, removing a disk and remounting read-only with pending data reply `EBUSY`; with them, the data is written and stopped first.

**Open points**

- After a crash, "unwritten" extents may remain beyond the on-disk size: they leak no data, but take up space until the file is truncated or deleted. Recording the inode in the orphan list as "truncate" would solve it.
- The cost of splitting and merging extents in "conclude" has not been measured.

### Operations layer (`core/vibefs_vfs.[ch]`)

It is the interface that the clients of the core (NetBSD module, `rump_vibefs`, FUSE driver) call; it does not depend on the operating system. Each VFS operation has a function here, with the errors POSIX mandates and in the order in which the checks are made. The layers below (`vibefs_dir`, `vibefs_inode`) know nothing about credentials.

**Division between the core and the OS layer.**

- The core does all the POSIX permission checks, so that NetBSD and FUSE behave the same. The OS layer only builds the caller's credential (`struct vibefs_cred`: uid, gid, supplementary groups and `vc_super`) and passes it on. Who decides `vc_super` is the OS (`root` on NetBSD, uid 0 in FUSE; without `allow_other` FUSE already limits who gets there).
- The OS "hooks" are in what the core does not know: walking the path one name at a time with `vibefs_vfs_lookup`, applying the `umask` to the mode before creating, the data and name caches, `O_TRUNC`/`O_CREAT`, and opening FIFO, socket and device (the layer refuses to open them with `ENXIO`).
- The superuser passes read, write and execute, and the owner test. On a file that is not a directory, execute still requires some `x` bit. It never passes the immutable and append-only flags, the read-only state or the limits of the format.
- The OS does not hold a call in progress when it unmounts: it waits for the operations to finish before calling `vibefs_vfs_unmount` (NetBSD does this with `vflush`; FUSE, on leaving the request loop). The layer only checks what it can check: open files and inode references (`EBUSY`, unless with `force`).

**Nodes and open files.** A node is a `vibefs_ic` with a reference (`vibefs_vfs_root`, `lookup`, `vget` and the create operations return one; `vibefs_vfs_put` releases it). An open file (`struct vibefs_vfile`) holds the node and the open flags (`VIBEFS_OPEN_READ`, `WRITE`, `APPEND`). A file deleted while the name is still open remains readable and writable; the inode goes away when the last reference is released (`vibefs_vfs_close` or `put`). `vibefs_vfs_open` refuses a directory for writing (`EISDIR`), a link (`ELOOP`) and the other types (`ENXIO`); an append-only file requires `VIBEFS_OPEN_APPEND`. `vibefs_vfs_unmount(v, 0)` returns `EBUSY` if there are open files or referenced inodes. The `put` or `close` that releases the last reference still uses the mount to record an I/O failure; a counter of releases in progress (under `vv_lock`) makes the unforced unmount return `EBUSY` until they finish.

**Order of the checks.** In name operations: mount read-only or with a failed disk (`EROFS`) → type of the directory (`ENOTDIR`) → write and search on the directory (`EACCES`) → flags of the directory and of the file (`EPERM`) → sticky bit (`EPERM`) → what the directory layer says (`EINVAL`, `ENAMETOOLONG`, `EEXIST`, `ENOENT`, `EISDIR`, `ENOTDIR`, `ENOTEMPTY`, `EMLINK`, `EXDEV`). So that the sticky and flags test applies to the file that is actually removed or replaced, `unlink`, `rmdir` and `rename` do it inside the directory layer, under `ix_nslock`, through a guard function (`vibefs_dir_unlink_g`, `vibefs_dir_rmdir_g`, `vibefs_dir_rename_g`): the guard runs after the name and the type are found and before the rest, and the versions without `_g` pass a null guard. Without this, another thread could swap the file between the test and the removal.

- `rename`: write and search on both directories; `EPERM` if the source directory, the moved file or the target is immutable or append-only, or if the target directory is immutable (append-only on the target accepts new names, but not replacement); sticky on the source and on the replaced target; a directory that changes parent needs write on itself (the `..` is rewritten). Then come `EINVAL` (into itself), `ENOTDIR`, `EISDIR` and `ENOTEMPTY`. Renaming to another name of the same file does nothing and succeeds (except with `NOREPLACE`, below).
- `link`: `EPERM` for a directory, an immutable or append-only file, and an immutable directory.
- Creation: the owner is the caller's; the group is the caller's, or that of the directory if it has setgid (or with the `VIBEFS_VFS_BSDGROUPS` option); a new directory in a setgid directory inherits setgid; setgid is removed from the mode if the creator is not superuser and is not in the file's group; the directory's `CIO` flag is inherited. Nothing is created in an immutable directory; in an append-only one, things are appended. `mknod` accepts a regular file, FIFO and socket; a device only for the superuser (`EPERM`); other types `EINVAL`.

**Attributes (`vibefs_vfs_setattr`).** `chmod`, `chown`, times, `truncate` and flags in a single call; everything is checked before anything changes, under the inode lock (`vibefs_ic_modify`, below), so the read of the owner and the write of the mode are never separated. With a size, the decision is taken under the file locks (`vibefs_ic_truncate_modify`: `ic_io` exclusive, then `ic_lock`), so that a concurrent `chflags` does not slip between the check and the cut; the other attributes are written before the data is cut (explicit times, after, so that they win over the mtime of the cut). An error before the cut leaves the size as it was; only the final write of the times can fail with the size already changed.

- `chmod`, `chown` and flags: owner or superuser (`EPERM`). Changing the uid: superuser only. Changing the gid: the owner, to a group they belong to. Whoever is not in the file's group loses setgid when doing `chmod`; `chown` and `truncate` by someone who is not superuser clear setuid and setgid (not on directories). If `chmod` and `truncate` come together, the requested mode prevails.
- Times: explicit ones by the owner only (`EPERM`); "now" also with write permission (`EACCES`).
- `truncate`: regular file (`EISDIR` for a directory, `EINVAL` for the others), write permission, size up to 2^63-1 (`EFBIG`).
- An immutable or append-only file (user or system flag) accepts nothing besides changing the flags. Only the superuser changes the `SF_*` flags, and with `SF_IMMUTABLE` or `SF_APPEND` set only the superuser changes any flag. An unknown bit is `EINVAL`. The sticky bit on a file that is not a directory stays as given.

**Data.** `vibefs_vfs_read` and `vibefs_vfs_write` accept short reads and writes (if some bytes were done before an error, it returns 0 and `*done` says how many). A negative offset is `EINVAL`; writing beyond 2^63-1, `EFBIG`; reading past the end, 0 bytes. A write clears setuid and setgid for whoever is not superuser (only if it wrote something). Append mode (`O_APPEND` on open, or `VIBEFS_IO_APPEND` on the call) ignores the offset and writes at the end; the size is read under `ic_io` and `ic_lock` by `vibefs_ic_append`, so concurrent appends never overlap. Writing with an offset to an append-only file is `EPERM`. There is no per-file `fsync` in phase 1 (without journal): `vibefs_vfs_fsync` does the same as `vibefs_vfs_sync`, which writes everything the mount has in memory.

**Access times.** By default `relatime`: a read (of data, directory and link) updates atime if it is less than or equal to mtime or ctime, or if it is 24 hours old or more. The `VIBEFS_VFS_NOATIME` (never) and `VIBEFS_VFS_STRICTATIME` (always) options change this. A mount that is read-only, or that became read-only, does not update. An error writing atime is not an error of the read.

**Limits.** Name from 1 to 255 bytes (`EINVAL` for empty, `ENAMETOOLONG` for longer), link path up to 4096 bytes, file size up to 2^63-1 (`EFBIG`), links per inode (`EMLINK`), `EXDEV` between subvolumes. The size of a directory that `stat` shows is 4096 per tree node, at least 4096; `va_blocks` is in units of 512 bytes.

**NFS identifier.** `vibefs_vfs_fh_make` produces 20 bytes, little-endian: inode (8), generation (8) and subvolume (4). `vibefs_vfs_fh_get` returns `ESTALE` for a wrong size, another subvolume, a different generation, a free inode or a file without links; a damaged inode gives `EIO`. `vibefs_vfs_vget` (by number, without generation) gives `ENOENT` for a free inode or one of another subvolume.

**Errors.** Everything that leaves the layer goes through `vibefs_vfs_errno`: `ENXIO` (disk that is not there), `ENODEV` and `EBADMSG` (damaged metadata) become `EIO`, so that the OS never sees an errno that the POSIX calls do not have; the others stay as they are (`ENOSPC`, `ESTALE` etc.).

**Space (`vibefs_vfs_statvfs`).** Unit of 4 KiB (`frsize`); `bsize` is the data block. `blocks` is the sum of the active regions; `bfree` is the allocator's free space plus the blocks waiting for the next `sync` (which the allocator gives back when it needs to), limited to `blocks`; `bavail` is `bfree` minus the allocator's reserve (see "Allocator policy"), or 0. There is no fixed number of inodes (they are born on demand, R05): `files`, `ffree` and `favail` are the free inodes of the existing groups plus what the free blocks could still hold, and nothing is counted as used. `fsid` is the first 8 bytes of the metadata UUID. A read-only mount reads the region headers through the cache. The read-only state shows up as `VIBEFS_VS_RDONLY`.

**Disk that goes away (R30).**

- State: a field of the mount keeps the errno of the first cause (`vibefs_vfs_failed`, 0 if all is well; `vibefs_vfs_rdonly` says whether the mount is read-only by option or by failure). After the failure, every operation that changes something returns `EROFS` before any I/O, even those that would change nothing (`chmod`, `truncate`, open for writing, `access` with write). Reads, lookups and listings go on, with what is on disk and in the cache.
- Trigger: the OS layer calls `vibefs_vfs_fail(v, errno)` when the device says it is gone (for example, `ENXIO` or `ENODEV` coming from the driver, or the disk removal event). The layer itself triggers when an operation that changes something, or `vibefs_vfs_sync`, fails with `EIO`, `ENXIO` or `ENODEV`, and when any operation, even a read, fails with `ENXIO` or `ENODEV`. `EIO` on a read does not trigger (it may be just a bad sector), nor does `EBADMSG` (damage of content, not of disk).
- What has already been committed is not lost: the failure does not freeze the cache. The writer thread, `sync` and unmount keep trying to write what is in it; what is not written stays dirty, as it already was (see "Metadata cache"). If the disk comes back, the next `sync` finishes the work.
- Return to normal: nothing is written to disk about the state, and the remount starts clean. If the unmount could not write (it returns the error, and the layer is released anyway), the labels stay dirty: the write mount requires `vibefsdebug check` and `-f` (see "Mounting and unmounting"), and the read-only one works. What a `sync` committed before the failure is on disk after the remount.
- The OS layer must, on receiving `EROFS` from an operation on a write mount, return the error to the caller without trying again, and not try to remount on its own.

**Additions made for the FUSE driver.**

- `vibefs_vfs_seek` (`SEEK_DATA` and `SEEK_HOLE`, on `vibefs_ic_seek` in `vibefs_file.c`): an unwritten extent counts as data (it was allocated), an extent beyond the end of the file is not data, an inline file is all data, and the end of the file is a hole. With no answer (offset at or beyond the end, or no more data), the layer returns `ENXIO` without treating it as a disk failure (the `ENXIO` of `done()` triggers R30; this is the POSIX `ENXIO` for `lseek`).
- `vibefs_vfs_rename2` with `VIBEFS_RENAME_NOREPLACE`: `EEXIST` if the target exists, even if it is the same file or the same name (like Linux). The flag is tested in the directory layer (`vibefs_dir_rename_gf`), after the target is found and before the "same file" shortcut and the guard; `vibefs_dir_rename_g` passes flags 0. `VIBEFS_RENAME_EXCHANGE` and any other flag give `EINVAL`, before any other check.
- `vibefs_vfs_fsetattr`: `setattr` through an open file, like `ftruncate`. A cut made through a file open for writing does not ask for write permission again (`open` already checked it); this is what allows `open(O_CREAT|O_TRUNC, 0444)` and `ftruncate` after a `chmod 0`.
- `vibefs_vfs_vfile_reserve`, `vibefs_vfs_vfile_release` and `vibefs_vfs_open_reserved`: the memory of the open file taken beforehand, so that the driver can open the file it has just created without being able to fail for lack of memory with the file already created (the normal `open` is `vibefs_vfs_open`, which allocates it itself).
- `VIBEFS_OPEN_CREATED`: when opening the file that has just been created by the same `open(2)`, the permission bits do not apply (mode 0444 opens for writing). The read-only mount test still applies, and the flag does not stay in the flags of the open file.

### Changing the mode of a mount (`vibefs_vfs_remount`)

`vibefs_vfs_remount(v, rdonly, flags, msg, msglen)` switches a mounted file system from read-write to read-only and back, without unmounting. Asking for the mode it is already in does nothing and writes nothing.

**Gate.** Every operation that reaches the allocator, the writer thread or the mode (reading and writing data, names, attributes, node `put`, `sync`, `statvfs`) enters through a gate in `vibefs_vfs`: under `vv_lock`, it counts itself in `vv_ops` and, if a switch is in progress (`vv_switching`), waits on the condition variable. The switch serializes with other switches, closes the gate, waits for `vv_ops` to reach zero and only then calls `vibefs_mount_remount`; at the end it reopens the gate. This way no operation sees the switch half-done, and one that arrives during it waits and then gets `EROFS` (from read-write to read-only) or passes (the other way). `getattr`, `access`, `fh_make`, `seek` and `ino` do not go through the gate; they read the mode by `vibefs_mount_rdonly`. `root`, `vget` and `fh_get` go through: the `put` of a node of another subvolume (or the `put` that erases an already removed inode) uses the allocator. The function that `readdir` calls (`fn`) runs inside the gate and cannot call any operation or do something that reaches one (on NetBSD, `uiomove` can page fault on a map of a file of the same file system): the NetBSD driver assembles the entries in a kernel buffer (up to 32 KiB) inside the operation and only after the gate does the `uiomove`. Operations that call others (`lookup` and `release`, `rename` and `rename2`, `fsync` and `sync`) enter only once and use the internal versions, because the gate is not reentrant. `vibefs_vfs_unmount` returns `EBUSY` while there is a switch.

**Lock order.** Gate (`vv_lock`, released before any other) → `mnt_grow_lock` (the switch and `vibefs_mount_grow` exclude each other) → name and inode locks → `mnt_label_lock` → allocator sum, region and pending → cache locks. `mnt_fail_lock` is a leaf. `mnt_rdonly` is only written under `mnt_fail_lock` and read by `vibefs_mount_rdonly`. No new lock besides the gate.

**Read-write to read-only.** (1) Stops the writer thread and syncs everything: releases the pending blocks, writes the free space summary and all the dirty blocks, repeating while `sync` still releases blocks, as at unmount; nodes without a link that were only open are reaped (`reap`) only if there is no node in memory. (2) The cache becomes read-only (`EBUSY` if there is still a dirty block). (3) Writes the clean labels, with generation +1, as at unmount. (4) Only if the labels were written: stops the heartbeat, marks the mode, releases the allocator and detaches it from the inode context. If writing the labels fails, it goes back to what it was: old generation, labels dirty again, cache writable, writer thread on; if not even the dirty labels can be written again, the state of the disks is unknown and the file system is marked failed (read-only until the next mount). The switch never leaves clean labels with an allocator that still writes. An I/O error at any step returns `EIO` and leaves the mount as it was, or failed as said.

**Read-only to read-write.** Refuses with `EROFS`: degraded mount or with a missing disk; runtime failure (R30); `ro_compat` bits that this version does not write (among them `SUBVOL`); freeze mark (`freeze`). Before writing, it rereads the label of each disk and compares version, state, mount count, `freeze_id` and UUID with what the mount read: if different, another machine touched it and it returns `EBUSY`. A state that is not clean without `force` returns `EROFS` (and `EBUSY` if another machine's heartbeat is alive, in `MULTIHOST`); with `force` it proceeds as in a forced mount. Then the same path as the write mount: dirty labels with generation +1, heartbeat, recovery of the dual copy of region 0, allocator (recounted if the state was not clean), inode context, writer thread and orphan reaping (a failure here is not fatal). If something fails, it undoes in reverse order and puts the labels back as they were (dirty if the mount was over a dirty state, clean otherwise); if it cannot put the labels back, the file system is marked failed.

**Open files.** The core does not know who opened for writing; the OS layer decides that (NetBSD: below). Nodes and open files survive the switches. A file deleted and still open remains readable in read-only; if the last `close` comes in read-only, its space stays as an orphan on disk and is reaped at the next write mount (or at the next switch to read-write).

**FUSE.** The Linux kernel treats `mount -o remount,ro` of a FUSE system only as syncing and marking the superblock (`fuse_reconfigure`); the daemon is not told. So the core's mode switch is not called: the kernel refuses writes, the daemon stays read-write and the labels stay dirty until unmount. `remount,rw` only undoes the kernel's mark. It is a FUSE limitation, recorded; passing the switch to the daemon would require a command on the control channel (`vibefsctl`), which is left for later.

### FUSE driver (`os/fuse/`, `tools/mount/`)

It uses the low-level libfuse 3 (`FUSE_USE_VERSION 35`), dynamically linked (the libfuse license is LGPL, and the Vibe FS code copies nothing from it or from Linux). The driver translates each kernel operation into a `vibefs_vfs` call; it decides nothing about POSIX on its own. `default_permissions` stays off: the one that checks permissions is the core. The files are `vibefs_fnode.[ch]` (node table), `vibefs_fuse.[ch]` (the operations) and `tools/mount/mount_vibefs.c` (the tool). The node table does not use libfuse and compiles and is tested on any system (`tests/test_fnode.c`, in `make test`); the rest only in `make fuse`.

**Nodes.** The root node is `FUSE_ROOT_ID` (1); the others use the inode number as id (never 1, because block 0 of a region is the header). A table holds one `vibefs_ic` reference per node with a `lookup` count greater than zero. `forget` decreases the count and, at zero, releases the reference (and a deleted file is freed). The root never leaves. The table lock is a leaf: it is never held across a call to `vibefs_vfs`; it is below all the others in the order (sum → region → pending → cache locks → table). Each `lookup`, `create`, `mkdir`, `symlink`, `mknod`, `link` and each `readdirplus` entry (except `.` and `..`) counts one; if the reply fails, the driver returns the count. `forget` of an unknown node or with a count larger than the existing one only logs a warning.

**Memory reserved before the change.** An operation that changes the file system (`mknod`, `mkdir`, `symlink`, `link`, `create`) never replies `ENOMEM` after the change is made: the caller would see an error for something that happened (a `mkdir` with an error that leaves the directory created, and an `EEXIST` on the next attempt; a `link` that raises the link count and replies with an error). The driver allocates first, still without having changed anything, the memory of the node (`vibefs_fnode_reserve`) and, in `create`, also that of the handle and of the open file (`vibefs_vfs_vfile_reserve` and `vibefs_vfs_open_reserved`); `vibefs_ftab_adopt` receives the node memory and can then only fail with `EOVERFLOW` (2^64 lookups of the same node). If the operation fails, the memory is returned. `lookup` and `readdirplus` change nothing and allocate on the spot; without memory, `lookup` replies `ENOMEM` and the `readdirplus` entry goes without a node (the kernel asks later).

**Export hook (NFS).** With the `export` option, an id the table does not know becomes an inode through `vibefs_vfs_vget`, with a reference that is valid only for the request; the inode does not enter the table. The kernel only sends `forget` for a node it counted (`lookup`, `create` etc.), so a node with count 0 in the table would never leave: a `getattr`, `read` or `write` by file handle, without a later `lookup` of `.`, would keep it until unmount, and with it the inode and, if the file were deleted, its blocks. The `lookup` of `.` that the kernel does next (when the handle is good) adopts the inode and counts. If `vibefs_vfs_vget` returns an inode other than the requested one, it is `ESTALE`. Without the option, the unknown id gives `ESTALE`. The root's inode number as an id also gives `ESTALE`. Checking the generation of the NFS identifier (`vibefs_vfs_fh_get`) belongs to the client of `export`, not to the driver.

**Credentials.** They come from `fuse_req_ctx` (uid, gid) and from the supplementary groups of `fuse_req_getgroups` (reads `/proc` of the calling process). If the groups cannot be read, the request gives `EIO`, instead of going on with fewer groups than the caller's. `read`, `write` and the other operations on an open file do not consult the groups (the permission was given at `open`). uid 0 is `vc_super`. The `umask` already comes applied by the kernel.

**Operations.** `init`, `lookup`, `forget`, `forget_multi`, `getattr`, `setattr`, `readlink`, `mknod`, `mkdir`, `unlink`, `rmdir`, `symlink`, `rename`, `link`, `open`, `create`, `read`, `write`, `flush`, `release`, `fsync`, `opendir`, `readdir`, `readdirplus`, `releasedir`, `fsyncdir`, `statfs`, `access`, `fallocate` and `lseek`.

- `open`/`create`: the access mode reaches the layer as it came (`O_RDONLY` only reads, `O_WRONLY` only writes, `O_RDWR` both), so that a 0200 file opens for writing and a 0400 one only for reading. `O_DIRECT` turns on `direct_io`; without it, `keep_cache` (the daemon is the only one that writes). `O_APPEND` becomes `VIBEFS_OPEN_APPEND`. `O_TRUNC` is done by `open` (libfuse asks for `FUSE_CAP_ATOMIC_O_TRUNC`) with `vibefs_vfs_fsetattr` and the just opened file; without this, the cut would be lost, because the kernel expects the daemon to do it. `create` over a name that someone created between the `lookup` and the `create` opens what exists, if there is no `O_EXCL`.
- `setattr` accepts mode, uid, gid, size, atime and mtime (with "now"); it uses the open file when the kernel passes `fh`.
- `rename`: `RENAME_NOREPLACE` passes; `RENAME_EXCHANGE` and other flags give `EINVAL`.
- `fallocate`: mode 0, `FALLOC_FL_KEEP_SIZE` and `FALLOC_FL_PUNCH_HOLE`; the others (zero, collapse) give `EOPNOTSUPP`.
- `lseek`: `SEEK_DATA` and `SEEK_HOLE` through `vibefs_vfs_seek`; the other `whence` values the kernel solves on its own.
- `readdir`: the offset of each entry is its cookie in the directory layer, which fits in a positive `off_t` (bit 63 always 0) and is stable when entries come and go; the kernel resumes from where it stopped, with no state in the handle (which is a `vibefs_vfile` open for reading).
- `flush` does nothing (the kernel calls it from another process and on each `close`); `fsync` and `fsyncdir` call `vibefs_vfs_fsync`, which writes everything (there is no per-file `fsync`). The error of `vibefs_vfs_fsync` reaches the caller (`EIO` if the disk refuses the write): an `fsync` that replies 0 with the write lost would make a database or an editor believe the data is on disk.
- `read` and `write` return the short count when some bytes were done before the error (the error comes on the next call), and the error only when no byte was done; this is what the caller's `write(2)` expects on a full disk (`ENOSPC` after a short write). By the rule of the layer below (returns 0 with a short `*done`), the case of an error with bytes done is a defense that the core does not produce today.
- `statfs` comes from `vibefs_vfs_statvfs`. Validity times of attributes and names: 1 second (`attr_timeout`, `entry_timeout`); a name that does not exist also goes into the kernel cache (entry with inode 0). `max_write` of 1 MiB.

**Kernel write cache turned off (`writeback_cache`).** With it, the kernel becomes the owner of size and times, writes later and from another process (`flush` would not have the credentials of whoever wrote), opens `O_WRONLY` as `O_RDWR` and delivers errors and offsets late. It was left off; `O_APPEND` and the errors reach the caller. The read page cache stays on.

**Disk failure (R30).** The layer triggers `vibefs_vfs_fail` on its own when an operation fails with `EIO`, `ENXIO` or `ENODEV` (rules above); after that every change gives `EROFS`, and the driver only passes the error on, without trying to remount. The `SIGUSR1` signal calls `vibefs_vfs_fail(EIO)`, so that tests can provoke the failure without a disk that really fails.

**Outside this version.** `copy_file_range` (the kernel falls back to read and write), extended attributes and ACLs (`ENOSYS`/`EOPNOTSUPP`), `ioctl` and `chattr` (`FS_IOC_*` flags), locks done by the daemon (`flock` and `fcntl` locks work, local to the kernel), `RENAME_EXCHANGE` and the kernel write cache.

**Signals and shared state of `mount_vibefs`.** The signal thread and the request threads are only created after the file system is mounted and the log hook is set (`vibefs_user_log_hook`); `SIGUSR1` and the other signals stay blocked, pending, until the signal thread exists. This way `s_vfs` and the hook are written before every thread that reads them, with no lock or atomic (thread creation orders the writes). Every failure after the core mount (memory, libfuse arguments, session, signal thread) closes the driver and unmounts the file system (clean labels, since nothing was written) before exiting. The daemon ignores `SIGXFSZ`: a file size limit reached by the write to disk is an I/O error (`EFBIG`) that the layer handles, not a reason for the process to die.

**`mount_vibefs`.** `mount_vibefs [-dfhr] [-o options] disk... mountpoint`: mounts images (one or several disks, in any order). Options: `ro`, `rw`, `degraded`, `force`, `noatime`, `relatime`, `strictatime`, `bsdgroups`, `allow_other`, `allow_root`, `foreground`, `debug`, `export`, `cache=MiB`, `sector=N`, `attr_timeout=S`, `entry_timeout=S` and `threads=N`; `nosuid`, `nodev`, `noexec`, `suid`, `dev` and `exec` go to the kernel, and `defaults`, `auto`, `nofail`, `user` and `_netdev` are accepted and ignored. `allow_other` requires `user_allow_other` in `/etc/fuse.conf` for those who are not root.

- By default, it becomes a daemon (`fork` before mounting the file system): the parent process waits, through a pipe, for a result byte followed by the error message, so the exit code is that of the mount (0 success, 1 mount error, 2 usage). The child redirects input and output to `/dev/null` and logs messages to syslog (`vibefs_user_log_hook` of the OS layer).
- Order: opens the disks, becomes a daemon, `vibefs_vfs_mount`, starts the driver, mounts in the kernel, brings up the threads. On exit, joins the threads, unmounts in the kernel, closes the open files and the node table and calls `vibefs_vfs_unmount` (on `EBUSY`, tries again with force).
- The signals are blocked before any thread is created, and a dedicated thread waits for them with `sigwait`: `SIGINT`, `SIGTERM` and `SIGHUP` terminate cleanly (unmount); `SIGUSR1` is the failure hook above. The request loop is its own (`poll` on the FUSE descriptor and on a wake-up pipe, then `fuse_session_receive_buf` and `fuse_session_process_buf`) and not `fuse_session_loop_mt`, which cancels threads. `fusermount3 -u` terminates the daemon in the same way.
- Several request threads; the locks are those of the core, and the driver keeps no state between requests besides the node table and the list of open handles (each with a leaf lock).

**Checked environment (WSL2).** `/dev/fuse` exists and is writable by everyone, `fusermount3` is setuid, libfuse 3.18.2 and its headers are installed (with `pkg-config` and gcc), and `fuse` appears in `/proc/filesystems`. Nothing was installed. `pjdfstest`, `fsx` and `fsstress` are missing (the repository ships its own `fsx` and stress program, below); `user_allow_other` is commented out in `/etc/fuse.conf`, so the tests do not use `allow_other`. Images and mount points stay in `/tmp` (WSL's native file system), not in `/mnt/c`. WSL's gcc sometimes gives an internal compiler error (`cc1`) on random files; repeating `make` solves it.

### NetBSD VFS points

- vfsops: `mount`, `unmount`, `statvfs`, `sync`, `vget`, and `fhtovp`/`vptofh` for NFS. The identifier has 20 bytes: inode (8), generation (8), subvolume (4); in the NetBSD driver it goes inside a 24-byte `struct fid` (see "NetBSD driver").
- vnodeops: complete POSIX set, `VOP_FALLOCATE`, `chflags`, locks via `lf_advlock`. `VOP_FDISCARD` punches a hole.
- Multiple disks: a file may have extents on different disks. Plan A: `VOP_BMAP` returns the vnode of the right disk for each stretch. Plan B: own strategy routine that splits and dispatches I/O per disk, like ccd and LVM. Needs to be checked in the genfs code.
- Target: NetBSD 11 (11.1 on the development VM), `netbsd-11` branch.

### NetBSD driver (`os/netbsd/`)

The NetBSD OS layer (`vibefs_os_nb.c`), the `vfsops` (`vibefs_vfsops.c`) and the `vnodeops` (`vibefs_vnops.c`) compile the same core as a rump module (`librumpfs_vibefs`) and as a kernel module (`vibefs.kmod`, `os/netbsd/vibefs_kmod/`): they are the same files, only the Makefile changes. Written against the NetBSD 11.1 APIs (sources in `/usr/src`), without code from another system. What holds:

- **Mount arguments.** `struct vibefs_args` (`os/netbsd/uapi/vibefs_args.h`, `MOUNT_VIBEFS`): version, flags (`degraded`, `force`, `sysvgroups`), vector of disk paths (`va_devs`, `va_ndevs`, up to 64), cache in MiB and sector size. The kernel copies the paths with `copyin` and opens each disk with `namei` and `VOP_OPEN` (block or regular file; refuses a disk with a file system mounted on it and checks `KAUTH_SYSTEM_MOUNT_DEVICE`). A device without `DIOCGSECTORSIZE` (`rumpblk`) uses `va_sector` or 512.
- **`mount_vibefs` (NetBSD).** Reads the options (`-o ro`, `noatime`, `relatime`, `degraded`, `force`, `sysvgroups`, `noscan`, `dev=`, `cache=`, `sector=` and those of `mount(8)`), does the R25 scan when it receives a single disk (candidates from `hw.disknames`, `vibefs_scan`; a file image is not expanded) and calls `mount(2)`. The option code is the same as that of `rump_vibefs`.
- **`rump_vibefs`.** Like `rump_ffs`: `rump_vibefs [-o options] disk... dir`, accepts a file image. `p2k_init` puts the process in the background and only then brings up rump (a rump does not survive `fork`), so the disks from index 1 onward are registered as `etfs` after it and before `p2k_setup_diskfs`; the first one registers its own `ukfs`. With the static library the module is not linked (the `MODULE()` constructor is discarded): the shared library is used (`LD_LIBRARY_PATH`).
- **Groups.** On NetBSD the BSD semantics (the group of the new file is that of the directory) applies by default; `-o sysvgroups` asks for that of System V.
- **Times.** Strict `atime` by default; `MNT_NOATIME` turns it off and `MNT_RELATIME` turns on the core's `relatime`.
- **Vnodes.** `vcache` with the inode number as key; `vfs_loadvnode` calls `vibefs_vfs_vget`. `v_tag` is `VT_NON`. Each vnode keeps (`struct vibefs_node`) the inode reference and two open files of the core, for reading and for writing, opened the first time with the superuser credential (the permission checks belong to the core, in `VOP_ACCESS` and in the name operations; `VOP_OPEN` only applies the append-only rule) and closed in `reclaim`: when a change of flags forces the write file to be opened again (append-only), the old one goes to a list of the node (`vn_old`) and is only closed in `reclaim`, because the page writer uses the file without the vnode lock. The `vn_iolock` lock, a per-node leaf, protects the two pointers and the list and is above the core locks in the order (VFS locks → `nm_namelock` → `vn_iolock` → sum → region → pending → cache); it is held during `vibefs_vfs_open`. The `nm_namelock` lock (read-write, one per mount) protects the names: `lookup`, `create`, `mkdir`, `mknod`, `symlink`, `link`, `remove` and `rmdir` hold it shared during the call to the core and the update of the name cache; `rename` holds it exclusive, looks at both names again (whether they are the same file, whether it is a directory) and only then decides and executes, and does `cache_purge` before releasing it, so that a concurrent `lookup` never puts in the cache a name that `rename` has just moved, and the BSD rule of two names of the same file acts on what the names really are. Nothing that waits for a vnode lock is called with it held. `kauth` is not used to authorize vnode operations, only for `MOUNT_DEVICE`: the permission result is that of the core, the same as in FUSE (exception: `link` asks `kauth` about the system's `fs.hardlink.otheruser`).
- **Data path.** `read`, `write` and `mmap` go through the UBC pages; its own `getpages` reads through the core, `putpages` is that of `genfs` and `gop_write` is its own and writes behind (see "Cached write path"). Offsets are signed: a stretch that would pass 2^63-1 is cut at the maximum (`EFBIG` if it starts there), and a range whose sum or rounding would overflow goes "to the end of the file" for `VOP_PUTPAGES`. A truncate to the size the file already has changes `mtime` and `ctime` (as `O_TRUNC` of an empty file requires). Handling of multiple disks in `genfs` stays out: submission is by `vibefs_dev`, not by `VOP_STRATEGY`.
- **Names and other NetBSD differences.** `rename` of two names of the same file removes the old name (BSD rule; the core, like POSIX, would do nothing); `symlink` with an empty target gives `ENAMETOOLONG`; the symbolic link is born with `0777` minus the `umask`, as in FFS (FUSE and the rest of the core use `0777`, as in Linux); `readdir` returns cookies; `RLIMIT_FSIZE` belongs to the generic VFS. A short write after writing some bytes returns success with what was written.
- **`posix_fallocate` and hole punching.** `VOP_FALLOCATE` calls `vibefs_vfs_fallocate` (unwritten extents, without writing zeros) and updates `v_size` if the file grew. `VOP_FDISCARD` (`fdiscard`) writes and discards the pages of the stretch, punches the hole in the core and discards the pages again, without writing them. `-o discard` turns on TRIM.
- **`sync`.** `vfs_sync` walks the vnodes writing the pages (`FSYNC_LAZY`) and calls `vibefs_vfs_sync`, except with `MNT_LAZY`; `VOP_FSYNC` does the same for one vnode, except `FSYNC_LAZY` and `FSYNC_RECLAIM`.
- **NFS identifier.** 24 bytes: size, reserved and the core's 20-byte handle; `fhtovp` checks the generation.
- **Mount update.** `MNT_UPDATE` changes the mode through `vibefs_vfs_remount` (see "Changing the mode of a mount"); the driver sets `IMNT_CAN_RWTORO`. To read-only: sets `nm_remounting`, which makes `vibefs_open` refuse with `EBUSY` any open for writing of a regular file during the switch; `vflush(WRITECLOSE)` (with `FORCECLOSE` if `MNT_FORCE`) writes each file and returns `EBUSY` if there is a file open for writing or deleted and open, like ffs; then the core switch. To read-write: `EROFS` if the mount is degraded, reopens each device for writing (`vibefs_nbdev_writable`, with `kauth`) and calls the switch. `vibefs` vnodes do not use `fstrans`, so the `vfs_suspend` of `mount_update` does not stop a write that has already passed `open`; it is stopped by the core gate, which waits for it and then refuses the following ones with `EROFS`. `v_writecount` only goes up after `VOP_OPEN` returns, so an `open` that passed the `nm_remounting` check before it was set does not show up in `vflush`: that is why `vibefs_open` counts the open for writing in `nm_wopen` (and in `vn_wopen`, per node) before reading `nm_remounting`, `vibefs_close` subtracts, `reclaim` subtracts what was left of a node killed by force, and the switch sets `nm_remounting`, issues a barrier, runs `vflush` and returns `EBUSY` if `nm_wopen` is not zero. With the barriers on both sides, the `open` that passes the flag is seen by the count. `GETARGS` works. The `vibefsctl` control channel on NetBSD (ioctl) does not exist yet.
- **Module control channel (`sysctl vfs.vibefs.ctl`).** What the socket does in the daemons, the module does through a `sysctl(3)` call that writes the request and reads the reply in the same `struct vibefs_kctl` (`core/vibefs_kctl.h`): `GROW` (up to 16 paths of new disks; with none, looks for a disk that grew), `REMOVE` (disk path or `#N`; starts the removal in the background), `REMSTAT` and `REMCANCEL` (its status and cancel; `REMCANCEL` needs the privilege) and others. The mount is found by `f_fsidx` and stays busy (it does not unmount) while the request runs; everything that changes the system requires the privilege to update a mount (`KAUTH_REQ_SYSTEM_MOUNT_UPDATE`). The module opens the new disks with `vibefs_nbdev_open` (the same "one system per disk" mark of the mount), calls the core's `vibefs_mount_grow` and `vibefs_mount_remove_start`; the core closes a removed disk through the `d_release` operation of the device (`nbdev_release`), before the status says the removal is done, and `nm_devs` keeps the closed entry until the unmount; `nm_ctllock` orders this with `MNT_UPDATE`. For this `vibefs_ctl.c` goes into the module (except `vibefs_scan` and `vibefs_recreate`, user space only, behind `VIBEFS_KERNEL`), and the large blocks of `vibefs_mount_grow` (label read, the two copies of the critical description) moved from the stack to the heap, because of the limit of 2048 bytes per function. `vibefsctl` uses the channel when the mount point has no socket and is a NetBSD `vibefs` mount; `test_kmod_vibefs.sh` covers grow, removal of the first disk and remount with only the second.
- **Kernel module (`vibefs.kmod`).** `MODULE(MODULE_CLASS_VFS, vibefs, NULL)`: `INIT` does `vfs_attach` and creates the `vfs.vibefs` tree; `FINI` does `vfs_detach` (refused with `EBUSY` if there is a mount), tears down the tree and, if any vnode or memory of the module was left over, warns with `printf`. Compiles against `/usr/src/sys` with `bsd.kmodule.mk`, out of tree (`MAKEOBJDIR`). The OS layer uses only `kmem`, `mutex`, `rwlock`, `cv`, `kthread`, `cprng` and `nanotime`, which are the same as in rump; there was nothing rump-only to replace. `sysctl vfs.vibefs.mounts`, `.vnodes` and `.kmem` (read-only) count mounts, vnodes and bytes allocated by the module; they are atomic counters, with no new lock (the lock order does not change), and serve to prove that unmount and `modunload` leave nothing behind. Native `mount_vibefs` mounts one disk, an image via `vnd(4)` or several disks (`mount(2)`, `-o ro`, `umount`). An image with GPT gets a `dk` wedge of the `vnd`: the whole disk is mounted (`vnd0d`); mounting the wedge at the same time as well is not prevented by the driver (recorded limit). `MNT_UPDATE` changes the mode in both directions, in the module as in rump.
- **One file system per disk, without a race.** The test "is this disk already mounted?" (`spec_node_getmountedfs`) and the mark that the disk was taken (`spec_node_setmountedfs`) are a single step, under a leaf mutex (`nbdev_lock`, created in the module's `INIT` and destroyed in `FINI`): `vibefs_nbdev_open` marks the disk with the `mount` in progress as soon as it passes the test, and `vibefs_nbdev_close` undoes the mark. Two simultaneous mounts of the same disk, or the same disk repeated in the list of one mount, only let one through (the other gets `EBUSY`); a mount that fails at any point releases the disks by the same path and the mark disappears. The mutex is a leaf: it is held only around these two calls and never waits for another lock, so it comes after all the others. The test that comes before (without the lock) only saves work.
- **Create operations without half-application.** `create`, `mkdir`, `mknod` and `symlink` create the name and the inode in the core and only then ask `vcache` for the vnode. If the vnode cannot be made (`ENOMEM`, or `EIO` from `loadvnode`), the operation returns the error and undoes the creation (`unlink` or `rmdir` of the just made name, as superuser, still under the name lock and with the directory locked by the VFS), so that the caller, who was told of the failure, does not find the name in the directory nor get `EEXIST` on a new attempt. If the undo also fails (append-only directory, I/O error), the name stays and the module prints a message.
- **Kernel stack.** The stack has 16 KiB on amd64 and belongs to everything above and below the file system. Rules: no function of the module goes past a 2048-byte frame (`-Wstack-usage=2048` with `-Werror` in the module Makefile) and the deepest static chain shown by gcc's call graph (`-fcallgraph-info=su`, `tests/netbsd/stackdepth.awk`, `tests/netbsd/check_kmod_stack.sh`, `make test-kmod`) does not exceed 4608 bytes (measured on NetBSD 11.1 amd64: 3472 bytes, in `rename`; it was 4504 before the state of one operation left the stack). Calls through pointers (disk I/O) do not appear in the graph; the margin for them and for the VFS is the rest of the 16 KiB, and was not measured at run time (`GENERIC` has no `KSTACK_CHECK`). To get there, the large buffers went to the heap (`vibefs_dir_root`, the read of the region header, `em_to_tree`) and so did the state of one operation on a file (`struct fop`): `fo_open` allocates it together with its block buffer, before the operation changes anything, and `fo_close` frees it. The work areas of the orphan list and of a change to a directory, which are needed where running out of memory could not be undone, are in the context of the mount instead (`ix_orphan_di`, `ix_orphan_ot`, `ix_dop`), each used only under the lock that serializes its users (`ix_orphan_lock`; `ix_nslock` held exclusive). The tree search gained variants with a maximum record size (`vibefs_bt_lookup_iroot_cap`, `vibefs_bt_find_cap`), which return `EBADMSG` if the record is larger, to read directly into an extent without a 2000-byte buffer. The limit is really tested (`test_long_record` in `tests/test_inode.c`): an extent tree with a record 40 bytes larger than an extent, behind good checksums, has to give `EBADMSG` in `vibefs_fs_bmap` and on reading the file (under ASan, copying the whole record overflows the stack and the test fails).
- **`getpages` and `gop_write` in the module.** The page fault with `PGO_LOCKED` uses `uvn_findpages` with `UFP_NOWAIT|UFP_NOALLOC|UFP_NOBUSY` and returns `EBUSY` if it did not find the center page: without `UFP_NOBUSY` the page stayed busy forever and `ioflush` held the `fstrans` of the mount point, hanging `umount` (bug found in the first run on the VM). Pages read in only become dirty on a write fault, and only `PG_FAKE` is cleared from the ones read: a read-only `mmap` neither rewrites nor changes `mtime`. The `gop_write` called by the `pagedaemon` does not write: it returns `ENOMEM` through `uvm_aio_aiodone_pages` and the pages stay dirty, for the `syncer`, `fsync` or unmount; the core allocates with waiting and does synchronous I/O, which the `pagedaemon` cannot.
- **What is left out.** The `vibefsctl` control channel (ioctl on the mount point) on NetBSD: it is not trivial, it requires the protocol over ioctl and a delivery loop; it stays via socket on Linux only. There is no kernel with `DIAGNOSTIC` or `LOCKDEBUG` on the development machine (`GENERIC` has them commented out), so the module tests run without those checks. The ATF battery `tests/fs/vfs` is rump's and does not run against the kernel; instead, `test_rump_vibefs.sh` with `VIBEFS_NATIVE=mount_vibefs` runs the same battery of operations over `vnd`. One open race: truncating at the same time as a `getpages` without a lock (the `genfs` node lock is not used; `gop_write` limits to the core's size). `VOP_FDISCARD`, when the core has `PUNCH_HOLE`; UBC with `VOP_BMAP`.

### Tools

| Tool | Function |
| --- | --- |
| `newfs_vibefs` | Create the file system |
| `mount_vibefs` | Mount, with the R25 scan (Linux: FUSE daemon, `make fuse`; NetBSD: `mount(2)` of the kernel module, in `os/netbsd/mount_vibefs/`; with the module loaded, `modload vibefs`) |
| `rump_vibefs` | NetBSD: the same core in user space via p2k/puffs, for file images or disks, with multiple disks (`os/netbsd/rump_vibefs/`) |
| `vibefsctl` | Phase 1 (`tools/ctl/`): `scan`, `grow` (new disk and disk that grew, mounted or not), `recreate`, `help`. Exit code 0 ok, 1 failed or refused, 2 usage; `-p` on all of them gives script output. Phase 2: `freeze`, `thaw` (and `thaw --force`), `trim`. Phase 2 and later: remove and shrink a disk, add a disk to a cluster, cluster and nodes, freeze and thaw in the cluster |
| `vibefsdebug` | Inspect the format and check the whole file system, without writing anything (only `critical -r` writes, and only the copies of the critical metadata) |
| `fsck_vibefs` | Phase 2 (`tools/fsck/`): `fsck_vibefs [-n] [-J] [-S sector] disk...`, with the system unmounted. Repairs the log table and the damaged journal (see "Journal": `-J` to rebuild it after a crash); applies the pending journal transaction; rewrites the bitmap and counters of a region when the rest reads without problems (blocks marked and without owner are returned; blocks in use and marked free are marked); mounts once with `FORCE` and `RECOUNT` (second copy of the critical metadata, orphan list, free summary, clean labels), and in that mount fixes the link count and puts what is in use and has no name in the subvolume's `/lost+found` (`#inode`). Checks again at the end. `-n` only checks. On a system with a feature that this version does not write (`ro_compat` bit such as `SUBVOL`, or unknown `incompat`), the repair is refused before any write (exit 2) and only `-n` is valid. Exit 0 nothing wrong, 3 repaired, 1 problems remain, 2 usage or I/O error. What it does not fix (tree node with bad checksum, crossing extents, directory entry to a free inode, directory without a path) is reported and stays |

`vibefsdebug` follows these rules:

- **One command per run**, with no interactive mode: `vibefsdebug [-S sector] image... [command [args]]`. Commands: `summary` (default), `gpt`, `label [-b]`, `regions`, `region N`, `inode INO`, `block ADDR [-x]`, `igroups N`, `subvols`, `devices`, `heartbeat`, `dir INO`, `check` and `critical [-r]` (the two copies of each critical piece of metadata of region 0 and the state of each one; with `-r`, rewrites the one that lost, with the file system unmounted).
- **Read-only**: opens the images without write permission, except in `critical -r`, the only command that writes, and only the copies of the critical metadata.
- **The logic stays in the core**: reading the mounted file system from the disks (`vibefs_fsread`), walking and checking B+ trees (`vibefs_btree`) and the full check (`vibefs_check`). The tool only formats the output. This way `fsck_vibefs` and the driver reuse the same code.
- **Disks in any order**, recognized by the `dev_uuid` of the label. `gpt` and `label` accept any disk on its own. The other commands require all the disks and, if any is missing, say the index and the UUID of each one that is missing.
- **Stable text output**, one `field: value` line per piece of information. Lists have one line per item, with `key=value` pairs. There is no JSON output for now.
- **Exit code**: 0 success; 1 `check` found problems, including when the region map or the geometry prevent opening the file system; 2 usage error, I/O error or no readable label.

`check` verifies, in this order:

1. Disks: the two GPTs, the two labels and the member list.
2. Regions: map, headers and bitmaps.
3. Inode groups: which inodes are in use.
4. System files and the subvolume and orphan trees.
5. Copy of the critical metadata of region 0: where it is, whether it fits in a region and does not step on another structure, the position rules of R31 and each critical block in both copies (bad copy, valid copies that diverge, block bad in both).
6. Directories, from the root of each subvolume: format of the inode and of the entries, keys in increasing order and within each node, names without `/` or NUL, the hash of each name against the key, two equal names in the same hash, type of the entry against the mode of the inode, `i_parent` and `nlink` of each directory (2 plus the number of subdirectories), subvolume of the inode equal to that of the directory, `i_size` 0 and `i_blocks` equal to the number of tree nodes.
7. Totals: link counts, inodes without a name and the bitmap of each region against the blocks that the structures use (the range of the copy counts as used).

Each problem comes out on a `problem:` line, with addresses in the `region:block` format and inodes in the `region:block.slot` format. Reserved fields are checked to be zero.

### Tests

- Unit tests of the core against image files, on any machine.
- Model tests of the operations layer (`tests/test_model.c`): an in-memory POSIX oracle (names, types, owners, modes, flags, link counts, data, files deleted and still open) receives the same random operations as the layer, with four credentials, and result and error have to be equal at every step; several seeds, with unmount and mount in the middle and `vibefs_check` after each mount and at the end; write failure injection (read-only state, `EROFS`, and what was committed is on disk after the remount), full disk (`ENOSPC` without damage, and the space comes back) and threads over names and data. The tests run with ASan and UBSan in the sanitizers target.
- FUSE node table (`tests/test_fnode.c`, in `make test`, without libfuse): ids and counts, links, adoption of the root's `..`, `forget`, deleted file that lives until the last `forget` (freed space checked), destroying with retained nodes (`EBUSY`), export hook and several threads over `adopt`, `get` and `forget`.
- `vibefsctl` core (`tests/test_ctl.c`, in `make test`): `scan` with duplicates, missing disk, snapshot copy and pending labels; `grow` with one and several disks, blocks of 4 and 64 KiB, with and without multihost, and the refusals; region map ceiling; enlarged LUN (four cases); a thread creating files during the grow, with `vibefs_check` afterward; stop at every write of a grow (new disk in 4k and 64k, LUN), with `vibefs_check`, mount and repetition of the command after each one (the only leftover accepted is the old range without an owner, which check names); `recreate` (each refusal of the label classification, resumption of an interrupted recreate with the same name and with another, with the GPT backup copy tampered with, with a dirty copy and `-f`, and a disk without GPT), and simultaneous mount of original and copy, frozen, and stop at every write of recreate; the order of the flushes of recreate and of step 3 of grow, read from the event trace of the image; grow with the mount live and a failure at each write (new disk and LUN, transient and permanent error), grow refused after a runtime failure, and a memory allocation failure at each allocation of grow; the control channel (socket) in process, with grow during writes, malformed requests, refusals and leftover socket, limits of disks per command and in total (compiled with `VIBEFS_CTL_MAXDEVS=4`), and access (mode, owner and type of the socket directory and the owner of the client; this part only runs as root and says `skipped` when it is not). The stop uses `ti_budget` (the test image fails with `EIO` after N writes, with no half-done write).
- The `vibefsctl` command line (`tests/test_vibefsctl.sh`, in `make test`): usage, `scan` (including `-p`, duplicate, missing disk, and each word and each warning of `scan` for copied label, frozen, mixed-mode frozen, different generations, pending recreate, damaged label and dirty disk, with an image daemon, `tests/ctl_helper`), `recreate` (including `-f` with dirty disks), mounted `grow` against that daemon (plan, refusals, `-U` and target with `-s`, read-only) and the limit of disks per command, unmounted `grow` and its refusals) (which write nothing to the images), non-blank disk with and without `-f`, disk that grew, and verification with `vibefsdebug check` after each operation that writes.
- FUSE driver operations called directly (`tests/test_fusedrv.c`, only in `make test-fuse`): the libfuse functions that read and reply to the request are replaced by others that record the reply, and the test covers what the real kernel does not do or does not do without being root. This includes the replies of each operation (types, modes, device numbers, owners, times, timeouts, open flags, `readdir` types, `statfs`, `access`), the `lookup` counts, any uid and group list (including more than 64), `create` over an existing name (with `O_TRUNC`, `EISDIR`), a reply the kernel does not accept, `ENOMEM` at each allocation point of each operation that changes something (error only if nothing changed, and nothing retained), `fsync` and `fsyncdir` errors, full disk (short write, then `ENOSPC`), a read that fails midway and returned references (the unmount refuses with `EBUSY` if one was left).
- FUSE integration, separate from `make test` (the NetBSD VM runs only `make test`): `make test-fuse` runs `tests/test_fuse.sh` in the normal and sanitizer builds; the part that only the superuser can do says `SKIPPED` and is counted in the final line when the script does not run as root. The script mounts real images, of one disk and of three, and uses `cp`, `ls`, `mkdir`, `rm`, `mv`, `ln`, `truncate`, `dd`, `find`, `stat`, `diff`/`cmp`, `fallocate` and `sha256sum`; sparse files with the `SEEK_DATA` and `SEEK_HOLE` map, batch renames, a 3000-level tree, a 2000-entry directory, `readdir` with removal midway, a large file with `fsync`, `O_APPEND` from four threads, `O_DIRECT`, a file used after `unlink`, FIFO, socket, devices and symbolic links of all sizes, times, `RENAME_NOREPLACE` and `EXCHANGE`, permissions as other users (when the script runs as root), `fsx_vibefs` (random against a model, with `mmap`, `fallocate`, `truncate` and `O_DIRECT`) and `stress_vibefs stress` (threads over names, data and directories, each with a model). Then it unmounts (`fusermount3 -u` and the signals `SIGTERM`, `SIGINT` and `SIGHUP`, including with the mount point busy), runs `vibefsdebug check` (no problems), remounts and checks that the data is still there. It also does `vibefsctl grow` with the system mounted and `stress_vibefs` writing at the same time (new disk, then a disk that grew by `truncate`, then another new one), checks data and space, unmounts, runs `vibefsdebug check`, remounts with the disks in another order and checks again; with `-o noctl` the mounted grow is refused. It also tests the options, the read-only mount, the degraded mount, the refusals and exit codes, and the disk failure (R30) with `SIGUSR1`: writes give `EROFS`, reads go on, and what was written before is intact. If `/dev/fuse` or `fusermount3` are not usable, the script says what is missing and exits without running.
- On NetBSD, `src/tests/fs/vfs/` runs via rump a battery of generic tests against all the registered file systems; vibefs enters through `tests/netbsd/fstest_vibefs.c`, and `tests/netbsd/build_atf_vfs.sh` assembles a copy of the battery in a working directory (without touching `/usr/src`) with vibefs in all the tests, and `run_atf_vfs.sh` runs only the `vibefs_*` cases, one at a time. On the development machine (NetBSD 11.1): the 74 cases pass, the 8 `t_rwtoro` included (the mode switch, see "Changing the mode of a mount"). The battery is rump's: the framework mounts by `rump_sys_mount` in a rump kernel, so there is no way to point it at the kernel module; in the kernel, `test_kmod_vibefs.sh` (which runs `test_rump_vibefs.sh` with `VIBEFS_NATIVE`, the mode switch by `mount_vibefs -o update,ro` and `-o update,rw` and the stress) and the core tests apply.
- `tests/netbsd/test_rump_vibefs.sh` (NetBSD, as root; `make test-rump`): mounts images with `rump_vibefs` and uses the system tools: names, links, attributes and flags, `dd` of several sizes compared by `cmp`, overwrite and append against a reference, truncation, a 1 GB sparse file, execution of a script from the file system, a fifo actually used and device nodes with `rdev` checked (different major and minor, block and character, also after remounting), a directory of 600 names with partial removal, `rename` (over an existing name, a directory between parents with `nlink` and `..`, into itself, over a non-empty directory, two names of the same file, `link` and `unlink` of a directory, names moved from one side to the other with lookups in between), times (`ctime` of `chmod`, truncate to the same size), flags (append-only with the write file open before and after, immutable), BSD and System V groups, strict `atime` and `noatime`, parallel processes over names and over regions of a file, `rump_helper.c` (a writable mapping and `write(2)` over the same pages, dirty data in the mapping written by the unmount, `O_APPEND`, sizes and offsets near 2^63, file handles with `ESTALE` after deletion, full disk), unmount, clean `vibefsdebug check`, a second read-write session over the used image (including after deleting and writing 12 MiB), read-only remount with a battery of operations that have to fail (and the data the same afterward), two images (mount, write, check, mount degraded with the same battery, refuse without the first disk and without the option, with the message), and mounts that have to fail (zeros, cut image, file that does not exist, absurd cache, disks of two file systems) in a loop, without leaving anything in the mount table. What the script does not reach because it is a puffs mount: puffs has its own page cache (so the driver's `getpages` and `gop_write` never run in rump, only in the kernel module, 4b, which needs its own test of `mmap` with write; for the same reason the case "a read-only mapping does not change the times" (`mapro`) runs only in the module: puffs keeps the node times and, on `fsync`, returns `mtime` to the file system with `setattr`, which changes `ctime`), it does not check per-user access (ATF's `t_unpriv` does that), does not pass on `statvfs` (`df` shows zeros on any file system mounted this way) or `posix_fallocate`, and delays writing (a full disk gives `EIO` instead of `ENOSPC`, and the exact count belongs to `t_full`). That is why `make test-rump` then runs the ATF `vibefs_*` cases of NetBSD's `tests/fs/vfs` battery (`build_atf_vfs.sh` and `run_atf_vfs.sh`, in `ATFDIR`, with `t_rwtoro` as an expected failure by design: `VFSTEST_XFAIL`). Where it cannot run (without root, outside NetBSD, without `/dev/puffs`) the script exits with 1 and says what is missing; `VIBEFS_RUMP_SKIP_OK=1` makes it exit with 0 (a gate that did not run is not approval). It is not in `make test` because it needs the `rump_vibefs` built by BSD make (`os/netbsd/README.md`). With `VIBEFS_NATIVE=<mount_vibefs>` the same script runs over the kernel module (each image on a `vnd`), and `tests/netbsd/test_kmod_vibefs.sh` (`make test-kmod`) does the `modload`/`modunload` cycle (four times, with the `sysctl` checked), refusal of `modunload` while mounted, two mounts of the same disk at the same time (only one wins, 8 times) and the same disk twice in one mount, read-only mount, 25 mounts and unmounts in a loop, `fsx_vibefs` in parallel and long (`mmap` with and without `msync`), `cp -R`, `diff -r`, `tar` and `mv`/`rm` in parallel, coherence between mapping and `write`, `vibefsdebug check`, remount with the same data and the check that the counters go back to zero. `check_kmod_stack.sh` checks the stack.

## Cluster (abandoned)

Decided on 25/12/2026: Vibe FS will not have phase 3 (several servers mounting the same disks). The metadata master, extent lending, quorum, fencing, the `vibefsd` daemon, symmetric mode and per-node journals are all dropped.

The format does not change: the `CLUSTER` flag, the "owner" field of the region header and of the bitmap block, the log table and the heartbeat area remain reserved. The heartbeat area still serves multihost protection, which only prevents two machines from mounting the same file system at the same time.

## Snapshots

### External snapshots (phase 2)

The file system knows how to freeze: it blocks whatever modifies (reading continues), empties the journal and writes everything to disk. With the disk consistent, the storage, LVM or NetBSD's `fss(4)` takes the snapshot, and the system is thawed. Commands `vibefsctl freeze` and `vibefsctl thaw`; `fss` uses the VFS suspension. Nothing changes in the format.

**Flow:** `vibefsctl freeze`, snapshot on the storage, `vibefsctl thaw`.

**Consistency group:** with a freeze, snapshots taken one disk at a time during the freeze are already coherent, but a consistency group is recommended (shorter freeze, all disks at the same instant). Without a freeze, a consistency group is mandatory: the copy is in a sudden-crash state, and the journal resolves it at mount.

**How it is done** (`vibefs_mount_ext_freeze` and `_thaw`): a `sync` with operations running; all operations are held; two more `sync`s (the second writes the bitmaps of what the first one freed); the mark goes to the labels; and only what modifies remains held (create, write, delete, rename, change attributes, last close of a deleted file). Reading, listing and `sync` continue, and the access time is not updated. `grow`, `remove`, `remount` and `trim` return `EBUSY`. A dedicated thread thaws on `thaw` or when the deadline expires (60 s; `-t` up to 600 s); unmounting a frozen system returns "busy" (`umount -f` thaws and unmounts). If the mark cannot be erased at thaw, the system becomes read-only. In the NetBSD module, `freeze` first does a `VFS_SYNC`, to take to disk what was changed through `mmap`; and `thaw` finds the mount through the mount table, without looking up the path, because a stalled create may be holding the directory lock. On NetBSD, a stalled operation holds the locks of the vnodes it works on: lookups in that directory (or reads of that file) wait for the `thaw`; the rest of the file system proceeds. Recycling a vnode with pages changed through `mmap` during the freeze also waits, until the `thaw` or the deadline. NetBSD's VFS suspension (used by `fss`) is not yet connected to the freeze.

**Freeze mark**

- At freeze time, after emptying the journal, the system writes to all labels of all disks a random 64-bit freeze identifier, date and time, the machine UUID and an optional text (`vibefsctl freeze -l "daily backup"`), flushes and only then answers "frozen". The thaw erases the mark. In the cluster, the coordinator writes the mark after all nodes have stopped.
- The set without a mark is the original; the set with a mark is a snapshot copy. `vibefsctl scan` shows, for example: "vendas: snapshot copy, frozen on 06/12/2026 14:03, 'daily backup'".
- All disks of a copy must have the same freeze identifier. A disk with another identifier or without a mark indicates LUNs from different snapshots or an incomplete copy, and the mount is refused.
- The mark guarantees an empty journal: the copy mounts without replay, and can be mounted read-only directly on a machine where the original is not visible.
- The freeze has a maximum duration (for example, 60 seconds), with automatic thaw.
- If the original goes down during the freeze, it comes back with the mark. Mounting a marked set is refused with a clear message: copy → `vibefsctl recreate`; original after a crash during the freeze → `vibefsctl thaw --force`, which erases the mark.
- A snapshot without a freeze has no mark: the copy is identical to the original. `scan` warns about the duplicate (same `fs_uuid` in two sets), mounting by name is refused and it only mounts with the explicit list of disks.

**`vibefsctl recreate`** (like AIX's `recreatevg`)

`vibefsctl recreate -n vendas_copia /dev/sdx /dev/sdy /dev/sdz`

1. Checks that the disks form a complete and coherent set. If the journal is not empty, replays it in user space with the core itself.
2. Generates a new `fs_uuid`, a new `dev_uuid` for each disk and the new name.
3. Rewrites the identity in the primary and backup labels (with the member list), in the device table and in the GPT (disk GUID, partition GUID, name `vibefs:vendas_copia`). The metadata is not touched, because it carries the `meta_uuid`, which does not change; the operation takes seconds.
4. Erases the freeze mark and the "mounted by", and records the origin of the copy in the superblock.
6. Can be repeated if it goes down midway: the first step writes the intended new identity to all labels.

**In phase 1** (`vibefs_recreate`, `core/vibefs_ctl.c`): `-n` gives the name (without it, the original's); `-N` only shows the plan; `-f` lets dirty labels through (the set is a crash-consistent copy, and the mount will do the recovery). The set must be complete, entirely unmounted, and nothing but it. Unmounted is checked by the devices in use (see "Devices in use") and, when the labels are dirty or carry a freeze mark, by the heartbeat, `-f` or not (the resume of a recreate with some labels already final cannot open the set and relies on the devices alone). Write order, each stage with a flush: (1) the intended identity (`sb_pending_fs_uuid`, `sb_pending_name`, `sb_pending_dev_uuid`) in all labels, one copy on all and then the other (which one goes first: see "Mounting and unmounting"); (2) both copies of the device table; (3) the GPT identities (disk GUID, partition GUID, name), backup copy before the primary; (4) the final labels, without the pending mark and with the origin of the copy. The labels alone say how far it got, so repeating the command finishes what was left (including with some disks already in the final state and others still in the pending one); the set, in an intermediate state, shows up in `scan` as a pending recreate and the mount is refused. Since the `meta_uuid` does not change, no metadata is rewritten, and the original and the copy mount together on the same machine. `--single-node` is left for phase 3, with the cluster.

The copy gets a different NFS file system identifier; file handles of the original never open files of the copy.

### Native snapshots (deferred, with reserved format)

Read-only, in a linear chain per subvolume. Method: redirect-on-write for data, copy of metadata and a dead list to free blocks without reference counts. It was chosen for being the simplest to implement: it reuses allocate-on-write and ordered mode, and leaves the hard part (removal) isolated in the background.

- **Taking a snapshot** only creates a new epoch; nothing is copied.
- **Write to a range born before the last snapshot:** allocates new blocks, writes there and points the live file's extent to them in a transaction. The old block stays with the snapshot. With a large data block, the whole data block is redirected.
- **Write to a range born after the last snapshot:** in place, as always.
- **Metadata:** before the first change to an inode or to an extent tree leaf after the snapshot, the old version is copied to the snapshot's area.
- **Reading the snapshot:** uses the saved inode and extent map; only the inode lookup walks the snapshot chain, once per file.
- **Dead list:** a replaced block goes into the list of the most recent snapshot, with its birth epoch. Each block has a single owner (live system or a snapshot's list), so the bitmap still works.
- **Deleting a snapshot**, at any position in the chain: walks its dead list; what was born after the previous snapshot is freed, the rest moves to the next snapshot's list. Metadata only, proportional to what changed, in the background and resumable after a crash. Grouping the list by birth epoch, as ZFS does, lets a whole group be passed on in one operation.
- **Trade-off:** live files become fragmented where they were rewritten after snapshots. Future mitigation: background defragmentation.

### Reserved in the format since phase 1

| Where | Reservation |
| --- | --- |
| Extent | 24 bits of birth epoch inside the flags field |
| Inode | 8 bytes of epoch of the last copy |
| Superblock | Current snapshot epoch |
| Subvolume table | Entry type "snapshot" and dead list root |

All zeros means "born before any snapshot": a file system created today can turn on snapshots in the future without conversion.

Writable clones are out of scope.

## Test plan

No project covers everything by itself; validation combines well-known suites with our own crash simulator.

### Correctness and POSIX

| Project | What it tests | Where it runs |
| --- | --- | --- |
| xfstests (fstests) | Thousands of tests; the `generic/` group applies to any file system: semantics, `fallocate`, mmap, DIO and edge cases | Linux, including FUSE |
| pjdfstest | About 8 thousand POSIX checks: permissions, `link`, `rename`, `open`, `chown` | NetBSD, Linux, FUSE |
| NetBSD's `tests/fs/vfs` | Generic tests via rump against all registered file systems | NetBSD |
| cthon04 (Connectathon) | Behavior exported over NFS (R16) | Any |

### Data integrity and parallelism

| Project | What it does |
| --- | --- |
| fsx | Random sequences of read, write, truncate, mmap, `fallocate` and DIO, checking every byte against an in-memory model |
| fsstress | Random metadata operations with many processes at once; finds races and deadlocks |
| stress-ng (`filesystem` class) | Dozens of concurrent stress patterns |
| LTP | System call and file system tests on Linux |

### Consistency after a crash

- **Our own crash simulator**, in the core's OS layer: records writes and flushes, generates all possible disk states in a crash (prefixes and the reorderings allowed between flushes) and verifies each one: mount, check checksums and compare the contents with what is expected. It works the same on Linux, NetBSD and rump, and directly tests R09 and the journal.
- **dm-log-writes** with xfstests, on Linux: records every disk write and flush and remounts the file system at each crash point.
- **CrashMonkey/ACE** as a source of workloads that tend to reveal consistency bugs.

**Out-of-order writes (done on 25/12/2026, `tests/test_reorder.c`).** It records every write and flush of a workload and builds images the way a disk with a volatile cache could leave them: what a flush covered is there, and of the rest any subset, sometimes with a half-done write. Each image must mount, pass the check and have exactly the contents of the last `sync` or of the next one. It runs with one disk, two disks and 16 KiB blocks, in `make test`. With the commit flush deliberately removed, the test fails. It does not cover a crash during recovery itself, in-place overwrite, holes, links, attributes or trees with many nodes. On NetBSD, with three seeds, all images mounted. The test found two defects:

- **Truncate before commit (fixed on 25/12/2026).** `truncate` zeroed the rest of the last block in place before the new size was in the journal, and a crash in between showed the old size with zeros after the cut point. Now the block is copied, with the zeros, to a new block, which enters the map in the same transaction as the size; the old one is freed afterwards. It still zeroes in place, with the same exposure, when there is no way to allocate the block (disk full).
- **Space stuck after a crash (fixed on 25/12/2026).** A freed block left the bitmap in a transaction later than the one that freed it, and a crash between the two left it marked as used and without an owner. Now the bit is cleared in the freeing transaction itself, and the block is held in memory until the transaction is on disk, so that it is not reused before. One case remains: if the range does not fit in the journal or memory runs out, the old path applies and the window exists for that range.

The test fails if a file shows undue zeros or if the check finds any problem, including a block marked as used and without an owner.

### Robustness against a corrupted disk (R08)

- **AFL++ or libFuzzer** feeding the mount and `vibefsdebug` with corrupted images. Rule: refuse or return an error, never hang or corrupt memory.
- **syzkaller**, which supports NetBSD and Linux, against the kernel module.

### Performance

- **fio:** sequential, random, DIO, CIO I/O and queue depth.
- **filebench and dbench:** file server workloads.
- **mdtest and IOR:** metadata and parallel I/O from several nodes, the same benchmarks used for GPFS and Lustre.

### Format tests in phase 1

`make test` runs everything, in the normal build and in the build with AddressSanitizer and UndefinedBehaviorSanitizer; `make test-all` repeats with gcc and clang, GNU make and BSD make:

- core unit tests against image files;
- `vibefsctl` (scan, grow, recreate) in the core, in process with the control channel, and through the command line; the mounted grow against a real FUSE daemon is in `make test-fuse`;
- `newfs_vibefs` and `vibefsdebug` through the command line, with all commands and exit codes;
- format matrix: data blocks of 4 KiB, 64 KiB, 1 MiB and 16 MiB against regions of 256 MiB, 1 GiB and 64 GiB, with one disk with sector size 512 and with three disks of different sizes and sector size 4096 (partial last region, disk with a single region, small disk). Each file system passes the `vibefsdebug` `check` with no problems, with the disks in any order, and the summary, the region map, the GPTs and the labels must agree with each other. Combinations with fewer than 64 data blocks per region must be refused;
- copy of the region 0 critical metadata (R31): on images with one region, with several regions on a single disk and with two and three disks, with data blocks of 4 and of 64 KiB, where `newfs` puts the copy; each critical block and each copy damaged (flipped byte, zeroed, unreadable), with read, `check`, read-only mount that does not write and read-write mount that repairs; both copies bad; the inode block judged inode by inode; higher version wins and the original on a tie; crash between the two writes, truncated write and torn copy at each point, with repair that does not touch the only good copy; the order of writes and flushes across disks; the copies equal after a real workload, with and without a crash; missing disk (the one with region 0, the one with the copy, both); superblock that points the copy to the wrong place;
- targeted damage, each with the expected problem, and random damage with a fixed seed: always found when the checksum becomes wrong and, with the checksum redone, never hangs.

Fuzzing with AFL++ or libFuzzer is left for later, outside `make test`, which needs to be deterministic and run on any compiler.

### Validation per phase

| Phase | Validation |
| --- | --- |
| 1 | pjdfstest, fsx, fsstress (our own `fsx_vibefs` and `stress_vibefs` already run in `make test-fuse`; pjdfstest and xfstests are not yet installed), xfstests `generic/` via FUSE, `tests/fs/vfs` via rump (74 of 74 on the development machine, see "Tests"; on the kernel module, `test_kmod_vibefs.sh`), format fuzzing |
| 2 | Everything from phase 1, plus our own crash simulator, dm-log-writes and fio with CIO |
| 3 | fsstress and fsx on several nodes at once, mdtest and IOR, crash of the master and of clients during the workload, fencing tests |

## Phases and next steps

| Phase | Deliverable | Criterion to move on |
| --- | --- | --- |
| 1 | Complete format; core; `newfs_vibefs` and `vibefsdebug` against images; FUSE driver on Linux; then NetBSD module, first as `rump_vibefs` and then in the kernel. Single node, no journal, grow while mounted, vibefsctl recreate, read-only on disk disconnection, double copy of the region 0 critical metadata | `tests/fs/vfs` battery passing via rump; images survive load tests with clean unmount |
| 2 | Journal; R09 guarantee after crashes; subvolumes (removed on 25/12/2026); shrink and remove disk; TRIM; freeze (freeze/thaw) for external snapshots | Simulated crash tests (killed process, truncated write) always recover a consistent file system |
| 2b | File relocation (see "File relocation") | Removing a disk with the data spread over all regions works under load, and a crash midway recovers |

In phase 1, a crash without a journal can leave the file system inconsistent and with no `fsck` to repair it. That is acceptable at this stage of development: the image is recreated. Since phase 2 the journal is mandatory (see "Journal").

### Status of phase 1

**Completed on 18/12/2026.** What was left unrun (`pjdfstest`, `xfstests`, `fsstress`, NFS with a real client, big-endian machine, directories with millions of entries) was deferred by decision of the project owner.

**Done.**

- Complete format and portable core: labels and superblock, regions and allocator, inodes (inline, extents in the inode, extent tree), directories, B+ tree, metadata cache and write thread, double copy of the region 0 critical metadata (R31), several disks and missing disk, `MULTIHOST` with heartbeat, grow while mounted, `vibefsctl` (`scan`, `grow`, `recreate`, `info`), read-only on disk failure at run time (R30) and changing the mode of a mount between read-write and read-only (see "Changing the mode of a mount").
- Tools: `newfs_vibefs`, `vibefsdebug` (with `check`) and `vibefsctl`.
- Drivers: FUSE on Linux (`make fuse`, `make test-fuse`); on NetBSD, `rump_vibefs` and the kernel module `vibefs.kmod` with `mount_vibefs`.
- Validation: `make test` (core, tools, POSIX model, simulated crash, sanitizers); our own `fsx_vibefs` and `stress_vibefs` on FUSE and on the kernel module; NetBSD's `tests/fs/vfs` battery via rump, 74 of 74; `test_kmod_vibefs.sh` in the kernel (`modload` cycles, multi-disk mount, mode change, stress, stack depth).
- Exit criterion of the phase table: "`tests/fs/vfs` battery passing via rump" (met, 74 of 74) and "images survive load tests with clean unmount" (met: `stress_vibefs`, `fsx_vibefs` and the module stress end with a clean unmount and `vibefs_check` with no problems).

**Outside phase 1 (recorded, not done).**

- Extended attributes and ACLs (R15), `RENAME_EXCHANGE`, own `copy_file_range`, `ioctl` and `chattr` (`FS_IOC_*` flags), locks handled by the daemon. Zero and collapse (`FALLOC_FL_ZERO_RANGE` and the like) do not exist; hole punching and TRIM are done (see "In-memory inode layer and file data").
- Journal and `fsck_vibefs` (R10): done in phase 2 (see "Status of phase 2"). The journal is mandatory; phase 1 systems, without a journal, are refused.
- `vibefsctl` control channel on NetBSD (ioctl on the mount point) and automatic scan outside Linux.
- NetBSD battery against the kernel module: the framework belongs to rump; in the kernel `test_kmod_vibefs.sh` applies.
- `pjdfstest`, `generic/` from `xfstests` and `fsstress` have not been run yet (they are not installed on the development machines).
- Page cache on NetBSD: `read`, `write` and `mmap` through UBC, with write-behind (phase 2; phase 1 wrote directly). The Enlightenment 16 benchmark (`docs/benchmark-e16.md`) was measured before write-behind.

**Known limits.**

- Mode change on FUSE: the Linux kernel does not notify the daemon (see "Changing the mode of a mount"); the labels stay dirty until unmount.
- Mode change on NetBSD without `fstrans` in the vnode operations: the exclusion of writers comes from `nm_remounting` in `open` and from `vflush`, and the core's gate stops the rest. Only a `write` already in progress when the change starts goes through the gate, which waits for it.
- A deleted and still open file whose last `close` comes with the mount read-only stays as an orphan on disk until the next mount (or change) to read-write.
- Mounting the whole image and a `dk` wedge of the same image at the same time is not prevented by the NetBSD driver.
- Device and fifo nodes do not have their time updated with use.
- On NetBSD the module reads and writes the disk with its own buffers, directly on the disk strategy, without going through the block device's buffer cache. Whoever opens the same block device with the system mounted (`dd`, `fsck`) may see stale copies in the buffer cache; it is not a supported use.

### Status of phase 2

In progress. The agreed order: journal, `fsck_vibefs`, shrink and remove a disk while mounted (with what is missing from growing), subvolumes (removed on 25/12/2026); then: TRIM and hole punching (done), freeze.

**Done.**

- Physical redo journal (R09, R30): see "How it is implemented (phase 2)" and A.17; `newfs_vibefs -j`, `vibefsdebug journal [-r]`. Tested with write cuts at each point of the commit, of the checkpoint and of the journal superblock, with a damaged log image; the whole suite runs on images with a journal. Mandatory journal: refusal of a system without a journal and of an unknown version, rescue mount, repair of the log table and reconstruction of the journal by `fsck_vibefs`, including cut at each write (`test_journal`).
- `fsck_vibefs` (R10), as described in the tools table; `test_fsck` covers link count, file without a name, bitmap with a leak and free block marked, pending transaction, `-n`.
- Removing a disk while mounted (part of R01): `vibefs_mount_remove`, `vibefsctl remove` (mounted, through the daemon's channel, and unmounted), freeze/thaw of the operations to copy a region. See "Shrinking or removing a disk". `test_shrink` covers removing disk 0 and disk 1, with large and small journal, 2 and 3 disks, one region per disk, refusal for lack of room (nothing changes), `-N` plan; the disk that leaves is left without a label and without GPT and the system stays mounted and afterwards remounts with only the ones that remain.
- Subvolumes (R24): done and removed on 25/12/2026 (tag `with-subvolumes`). See "Subvolumes".
- Fix in the FUSE driver: `readdirplus` no longer does lookups inside the directory traversal (it entered the gate again and deadlocked against the journal commit).

### Out of scope

- Copy-on-write of everything, in the style of btrfs or ZFS; writable clones; compression; encryption.
- Internal RAID and double copy of metadata, except the region 0 critical metadata (R31). Protection against disk failure is left to hardware RAID or external storage; a general double copy will only be considered if there are replicas one day.
- Compatibility with the JFS format.
- Name compatibility with Windows (left to Samba).

### Deferred, with space already provided

- Extended attributes and ACLs (R15).
- Sub-blocks for small files with a large data block.
- Region type (metadata only or data only), allowing metadata on SSD.
- Log on a separate disk; recording changed bytes in the journal.
- Metadata block larger than 4 KiB.
- Per-subvolume quotas.
- Several subvolumes mounted at the same time on the same machine; subvolume junctions.
- Native snapshots by redirect-on-write with a dead list (see "Snapshots").

### Quotas (to be specified, not implemented)

Recorded on 24/12/2026. There is still no quota specification, nor a defined phase. What already exists: the superblock reserves a quota inode, the inode has room for quotas and project, and "Per-subvolume quotas" is among the deferred items.

Points to decide before implementing:

- **Of whom.** User, group, project (directory tree), subvolume; which of them.
- **Of what.** Blocks, inodes or both.
- **Limits.** Hard only, or also soft with a grace period.
- **Accounting.** Updated in the same transaction that allocates and frees, and rebuilt by `fsck`.
- **Tools.** `vibefsctl` commands and the quota interfaces of Linux and NetBSD.

ACLs and extended attributes (R15) remain reserved in the format and deferred, also without a defined phase.

### Bad sectors: ghost file (recorded idea, not implemented)

Recorded on 24/12/2026. It does not have a defined phase yet.

**Today** there is no bad sector map, and no block or region is marked to be no longer used. A read error reaches whoever read and nothing is noted down. A write error leaves the mount read-only (see "Disk that goes away (R30)"). In disk removal, an unreadable sector makes the removal stop, even if it is in free space when the region is copied whole.

**Idea.** A system file, without a name, occupies the blocks identified as bad. To know where they are, it is enough to read its block map.

- It uses inode 1, today reserved and unused, and the ordinary block map (extents or tree): no new structure on disk.
- The blocks stay occupied in the bitmap, so the allocator does not use them. No change to the allocator.
- The contents are neither read nor written. The file does not appear in any directory; a `vibefsctl` command lists the blocks.
- An error reading or writing a file already says which file it is: the block leaves it and moves to the ghost, without needing a block-to-file map.

**Points to resolve before implementing:**

- The unit is the whole data block, not the sector.
- Structures at fixed positions (labels, region headers and bitmaps, journal) cannot be covered by the file.
- The block address is logical (region, block). When a region changes disk, the bad blocks of the old place must be freed. An empty region with a bad block cannot receive another region without handling that block, or the data would fall on top of the defect.
- What to do with the contents of the bad block: copy whatever is readable and report the damaged file.
- In disk removal, do not read the free blocks nor those of the ghost.
- `vibefsck` and `vibefsdebug check` must accept inode 1 in this role.

### `fsck`: lost directories and loose pieces (recorded ideas, not implemented)

Recorded on 24/12/2026. They do not have a defined phase yet.

**Today** `fsck_vibefs` moves to `/lost+found` (one per subvolume, created when needed) the file whose inode is in use and that no directory points to, with the name `#<inode number>`. A directory in use that cannot be reached is only reported, and blocks without an inode that describes them are not salvaged.

- **Reconnect lost directories.** Also move to `/lost+found` the top of each directory tree that cannot be reached, fixing the `..` entry and the link counts, without creating cycles.
- **Recover pieces.** Try to assemble files from what is left when the inode or the tree nodes were lost. Internal blocks carry the owner's number in the header (tree and directory nodes) and have a checksum; data blocks have no header, so a loose data block does not say whose it is. It needs to be defined how far this is worthwhile, and it cannot give one user the deleted contents of another, nor trust a forged block in a malicious image.

It also remains to check what `fsck` does today with an unreadable directory block.

### List of requested pending items (25/12/2026)

- **Test:** compare performance with 16 KiB blocks (`newfs_vibefs -b 16k`) against FFS with 16K/2K (without repeating the 4K test, which already exists), measuring time and occupied space (Vibe FS has no fragments). **Done on 25/12/2026** (`docs/benchmark-py16.md`).
- **Done:** disk removal in the background, with status, cancel and wait ("Shrinking or removing a disk"). Left for later: resumption after a reboot.
- **Idea: online defragmenter.** Use file relocation (the same as in disk removal) to join files into few extents and open contiguous free stretches, with the system mounted.
- **Idea: tail in 4 KiB steps with a large data block.** With a block of 16 KiB or more, the last piece of the file would occupy only the necessary 4 KiB blocks, consecutive and within the same data block (unless the disk is almost full); tails of different files may share a block, but each 4 KiB unit belongs to a single file. With 4 KiB blocks nothing changes.

### Risks and points to check

- **Several disks in genfs:** confirm in the NetBSD 11 code whether the per-range `VOP_BMAP` is enough (plan A) or whether it needs its own strategy (plan B).
- **`readdir` order by hash:** `ls -l` in huge directories reads inodes out of order.
- **Growing a partition in use on NetBSD 11:** check whether a GPT wedge can be resized with the system mounted; if it cannot, LUN growth on NetBSD requires a quick remount.
- **FUSE mount inside WSL2:** checked, it works (see "FUSE driver"). The integration test runs there, in `make test-fuse`; if `/dev/fuse` or `fusermount3` are missing, the script reports that it did not run and exits with 0.
- **State of `buildrump.sh`:** if we are going to run rump components on Linux, check whether the tool still builds with NetBSD 11 and with current compilers. The alternative is to run `rump_vibefs` and the `tests/fs/vfs` battery only on the NetBSD VM.

## Appendix A: detailed format

This appendix fixes every byte of format 1. `core/vibefs_format.h` implements it field by field; when the two diverge, this text prevails.

### A.1 Conventions

- **Integers:** little-endian. `u8`, `u16`, `u32`, `u64` unsigned; `i64` signed, in two's complement.
- **UUIDs:** 16 bytes in text order (RFC 4122). Only in the GPT are they written in UEFI's mixed order.
- **Dates:** `i64` seconds since 1970 + `u32` nanoseconds (12 bytes). Where the table says "date (16)", 4 reserved bytes follow.
- **Strings:** fixed-size fields, padded with NUL; a string that occupies the whole field has no final NUL.
- **Block address:** `region << 32 | block`, with the 4 KiB block within the region.
- **Inode number:** `region << 32 | block << 3 | slot`, with the inode's slot (0 to 7) within the block.
- **Zero means "none"** in addresses and inode numbers: block 0 of region 0 is always the region header, which is never pointed to.
- **Physical positions:** in 4 KiB blocks, counted from the start of the partition.
- **Reserved:** written as zero, checked as zero by `vibefsdebug` and ignored by the driver.
- **Checksum:** `CRC32C(meta_uuid ‖ structure with the checksum field zeroed)`, standard CRC32C (Castagnoli, initial value and final XOR `0xFFFFFFFF`). In practice, the CRC state after the 16 bytes of the `meta_uuid` is computed once at mount.

### A.2 Common header (64 bytes)

Starts every 4 KiB metadata block, except the inode blocks.

| Offset | Field | Type | Contents |
| --- | --- | --- | --- |
| 0 | magic | 4 bytes | See "Magics" |
| 4 | checksum | u32 | See A.1 |
| 8 | own address | u64 | Block address; in labels, the physical position |
| 16 | version | u64 | Goes up on each change; in labels, the superblock generation |
| 24 | `fs_id` | 16 bytes | The `meta_uuid` |
| 40 | owner | u64 | Inode that owns the tree or the system file; for bitmap and group tree, the address of the region header; 0 in labels |
| 48 | type | u16 | See table below; 0 where it does not apply |
| 50 | level | u16 | Level of the node in the tree, 0 in leaves; 0 in other blocks |
| 52 | specific | 12 bytes | Depends on the magic (see each structure) |

| Type | Use |
| --- | --- |
| 1 | Extent tree |
| 2 | Directory tree |
| 3 | Inode group tree |
| 4 | Subvolume table |
| 5 | Orphan list |
| 6 | Extended attributes (reserved) |
| 7 | Snapshot dead list (reserved) |
| 16 | Region map |
| 17 | Free space summary |
| 18 | Device table |
| 19 | Log table |
| 20 | Node table |

### A.3 Label (64 KiB)

| Label block | Contents |
| --- | --- |
| 0 | Superblock (A.4) |
| 1 to 15 | Member list (A.5) |

The primary label starts at physical position 16 (64 KiB); the backup one, in the last 64 KiB of the partition.

### A.4 Superblock (4096 bytes, magic `VIBE`)

| Offset | Field | Type |
| --- | --- | --- |
| 0 | Common header | 64 |
| 64 | format version (1) | u32 |
| 68 | reserved | u32 |
| 72 | `fs_uuid` | 16 |
| 88 | name | 32 |
| 120 | creation date | date (16) |
| 136 | log2 of the metadata block (12) | u8 |
| 137 | log2 of the data block (12 to 24) | u8 |
| 138 | log2 of the region (28 to 36) | u8 |
| 139 | log2 of the inode (9) | u8 |
| 140 | reserved | u32 |
| 144 | `compat` | u64 |
| 152 | `ro_compat` | u64 |
| 160 | `incompat` | u64 |
| 168 | region map inode | u64 |
| 176 | free space summary inode | u64 |
| 184 | device table inode | u64 |
| 192 | subvolume table inode | u64 |
| 200 | orphan list inode | u64 |
| 208 | log table inode | u64 |
| 216 | node table inode | u64 |
| 224 | heartbeat area inode | u64 |
| 232 | quota inode (reserved) | u64 |
| 240 | reserved | 16 |
| 256 | state: 0 clean, 1 dirty | u32 |
| 260 | number of disks | u32 |
| 264 | size of the region map (highest logical number + 1) | u32 |
| 268 | reserved | u32 |
| 272 | global inode generation counter | u64 |
| 280 | directory hash seed | 16 |
| 296 | current snapshot epoch (reserved) | u64 |
| 304 | last mount | date (16) |
| 320 | last write | date (16) |
| 336 | mount count | u32 |
| 340 | reserved | u32 |
| 344 | freeze: identifier (0 = no mark) | u64 |
| 352 | freeze: date | date (16) |
| 368 | freeze: machine UUID | 16 |
| 384 | freeze: text | 64 |
| 448 | copy origin: `fs_uuid` of the original | 16 |
| 464 | copy origin: freeze identifier | u64 |
| 472 | copy origin: date of the `recreate` | date (16) |
| 488 | `recreate` in progress: intended `fs_uuid` | 16 |
| 504 | `recreate` in progress: intended name | 32 |
| 536 | copy of the region 0 critical metadata (R31): disk | u32 |
| 540 | copy: number of 4 KiB blocks in the range | u32 |
| 544 | copy: physical position of the first block of the range on that disk | u64 |
| 552 | reserved | 472 |
| 1024 | **per-disk part:** `dev_uuid` | 16 |
| 1040 | disk index | u32 |
| 1044 | logical sector, in bytes | u32 |
| 1048 | partition size, in 4 KiB blocks | u64 |
| 1056 | disk of region 0 (index) | u32 |
| 1060 | reserved | u32 |
| 1064 | physical position of region 0 | u64 |
| 1072 | last machine that mounted: UUID | 16 |
| 1088 | last machine that mounted: name | 64 |
| 1152 | `recreate` in progress: intended `dev_uuid` | 16 |
| 1168 | reserved | 2928 |

**Feature flags**

| Flag | Field | Bit |
| --- | --- | --- |
| `LOG` | `incompat` | 0 |
| `RECOVER` | `incompat` | 1 |
| `CLUSTER` | `incompat` | 2 |
| `SUBVOL` | `ro_compat` | 0 |
| `XATTR` | `ro_compat` | 1 |
| `MULTIHOST` | `compat` | 0 |

A driver refuses to mount with an unknown bit in `incompat`, mounts read-only with an unknown bit in `ro_compat` and ignores unknown bits in `compat`.

### A.5 Member list (label blocks 1 to 15, magic `VMEM`)

Header-specific: index of the block's first entry (u32, offset 52) and number of entries in the block (u16, offset 56). Entries from offset 64, 126 per block, 1,890 in total.

| Offset | Field | Type |
| --- | --- | --- |
| 0 | `dev_uuid` | 16 |
| 16 | index | u32 |
| 20 | state: 1 active, 2 leaving | u32 |
| 24 | partition size, in 4 KiB blocks | u64 |

### A.6 Region header (block 0 of the region, magic `VREG`)

| Offset | Field | Type |
| --- | --- | --- |
| 0 | Common header (own address = `region << 32`) | 64 |
| 64 | logical number of the region | u32 |
| 68 | size, in 4 KiB blocks | u32 |
| 72 | state: 1 active, 2 draining, 3 retired | u8 |
| 73 | type (reserved): 0 mixed | u8 |
| 74 | owner: owner (reserved) | u16 |
| 76 | number of bitmap blocks | u32 |
| 80 | free blocks (official) | u32 |
| 84 | free inodes (official) | u32 |
| 88 | hint of the largest free stretch, in 4 KiB blocks | u32 |
| 92 | reserved | u32 |
| 96 | root of the inode group tree (address; 0 = empty) | u64 |
| 104 | reserved | 3992 |

### A.7 Bitmap block (magic `VBMP`)

Header-specific: number of the region block covered by the first bit (u32, offset 52). From offset 64, 4032 bytes of bits: bit `n` (from least significant to most significant) of byte `k` corresponds to block `first + 8k + n`. 1 = occupied. The region header and the blocks of the bitmap itself are marked as occupied.

### A.8 Vector system files (magic `VSYS`)

Region map, free space summary, device table, log table and node table are system inodes whose data blocks are vectors of fixed-size entries. Header-specific: index of the block's first entry (u32, offset 52), entry size (u16, offset 56) and entries per block (u16, offset 58). Entries from offset 64; an entry never crosses blocks.

The region map blocks, and the extent tree nodes of its inode, are always in region 0: this is what allows reading the map without already having the map. The region map and the device table have all their extents inside the inode itself (up to 14) and in region 0, which allows describing them from the system inode block and copying them (R31).

**Region map** (32 bytes, 126 per block)

| Offset | Field | Type |
| --- | --- | --- |
| 0 | disk (index) | u32 |
| 4 | size, in 4 KiB blocks | u32 |
| 8 | physical position | u64 |
| 16 | state: 0 number never used, 1 active, 2 draining, 3 retired | u8 |
| 17 | type (reserved): 0 mixed | u8 |
| 18 | reserved | 6 |
| 24 | draining progress | u64 |

**Free space summary** (16 bytes, 252 per block; does not go through the journal)

| Offset | Field | Type |
| --- | --- | --- |
| 0 | free blocks | u32 |
| 4 | free inodes | u32 |
| 8 | largest free stretch | u32 |
| 12 | flags: bit 0 = valid entry | u32 |

**Device table** (64 bytes, 63 per block)

| Offset | Field | Type |
| --- | --- | --- |
| 0 | `dev_uuid` | 16 |
| 16 | index | u32 |
| 20 | state: 1 active, 2 leaving, 3 removed | u8 |
| 21 | role (reserved): 0 data | u8 |
| 22 | reserved | u16 |
| 24 | partition size, in 4 KiB blocks | u64 |
| 32 | logical sector, in bytes | u32 |
| 36 | reserved | 28 |

**Log table** (64 bytes, 63 per block)

| Offset | Field | Type |
| --- | --- | --- |
| 0 | log inode (0 = no log yet) | u64 |
| 8 | size, in 4 KiB blocks | u64 |
| 16 | position of the last checkpoint | u64 |
| 24 | sequence of the last checkpoint | u64 |
| 32 | node slot | u16 |
| 34 | state | u16 |
| 36 | reserved | 28 |

**Node table** (128 bytes, 31 per block)

| Offset | Field | Type |
| --- | --- | --- |
| 0 | node UUID | 16 |
| 16 | slot | u16 |
| 18 | state | u16 |
| 20 | reserved | u32 |
| 24 | name | 64 |
| 88 | address 1 (IPv6, or IPv4 mapped into IPv6) | 16 |
| 104 | address 2 | 16 |
| 120 | port | u16 |
| 122 | reserved | 6 |

### A.9 Heartbeat slot (4096 bytes, magic `VHBT`)

Does not go through the journal; each node writes only its own slot.

| Offset | Field | Type |
| --- | --- | --- |
| 0 | Common header | 64 |
| 64 | counter | u64 |
| 72 | write date | date (16) |
| 88 | node UUID | 16 |
| 104 | slot | u16 |
| 106 | state | u16 |
| 108 | reserved | u32 |
| 112 | machine name | 64 |
| 176 | reserved | 3920 |

### A.10 Inode (512 bytes, magic `VINO`)

The header follows the table in "Inodes". Fixed values:

- **Mode:** traditional Unix values, the same on NetBSD and Linux: `0010000` FIFO, `0020000` character device, `0040000` directory, `0060000` block device, `0100000` file, `0120000` symbolic link, `0140000` socket, plus the permissions in `07777`. Mode 0 = free inode.
- **Flags (offset 36):** bit 0 nodump, 1 immutable, 2 append-only, 3 opaque (user); bit 16 archived, 17 immutable, 18 append-only (system). The values match those of NetBSD; on Linux, `FS_IMMUTABLE_FL`, `FS_APPEND_FL` and `FS_NODUMP_FL` correspond to bits 17, 18 and 0.
- **Internal flags (offset 52):** bit 0 `CIO`; bit 1 `SYSTEM`, present in every system inode. The rest reserved. The driver never opens a `SYSTEM` inode by NFS file handle nor by any user-visible path. System inodes have mode `S_IFREG` 0600, `nlink` 1 and subvolume 0.
- **`rdev` (offset 120):** major (u32) and minor (u32).
- **Data area format (offset 34):**

| Value | Format | Layout of the 320 bytes |
| --- | --- | --- |
| 0 | No data | Devices, FIFOs and sockets; area zeroed |
| 1 | Inline | The bytes of the file or of the link; the size comes from the "size" field. A new, empty file is born this way |
| 2 | Extents in the inode | u16 count, 6 reserved bytes, up to 13 extents (A.11) |
| 3 | Extent tree | Internal root: u16 level (1 or more), u16 count, u32 reserved, up to 19 pairs (u64 key, u64 address), 8 reserved bytes |
| 4 | Inline directory | u16 count, u16 bytes used, u32 reserved, entries (A.13) in key order, each with the key in front |
| 5 | Directory tree | Internal root, as in format 3 |
| 6 | System tree root | Internal root, as in format 3, for the subvolume table and the orphan list; the tree type comes from the node header. Empty tree: level 1, count 0 |

### A.11 Extent (24 bytes)

| Offset | Field | Type |
| --- | --- | --- |
| 0 | offset in the file, in 4 KiB blocks | u64 |
| 8 | address | u64 |
| 16 | length, in 4 KiB blocks | u32 |
| 20 | flags: bits 0 to 7 flags (bit 0 = unwritten); bits 8 to 31 birth epoch (reserved) | u32 |

An extent never crosses the end of a region, so the length is limited by the region size.

Data extents of regular files and symbolic links start aligned to the data block and have a size that is a multiple of it. Extents of system files are metadata: 4 KiB unit, without this alignment.

### A.12 B+ tree node (4096 bytes, magic `VBTN`)

Header-specific: number of items (u16, offset 52) and, in leaves, start of the record area (u16, offset 54).

- **Internal node (level 1 or more):** from offset 64, up to 252 pairs (u64 key, u64 child address), in key order. The key of each pair is the smallest key of the subtree.
- **Leaf (level 0):** from offset 64, a vector of 12-byte items (u64 key, u16 record position, u16 record size), in key order. The records are at the end of the block, growing backwards. A record is at most 2,000 bytes, so that at least two fit in every leaf (2 × (2,000 + 12) ≤ 4,032).

| Tree | Key | Record |
| --- | --- | --- |
| Extents | Offset in the file | Extent (24 bytes) |
| Directory | Directory key | Entry (A.13), without the key |
| Inode groups | Start block of the group in the region | u64 mask: bit `i` = 1 if inode `i` of the group is free |
| Subvolumes | Subvolume ID | Entry (A.14) |
| Orphans | Inode number | u32 operation (1 delete, 2 truncate), u32 reserved, u64 final size or progress |

### A.13 Directories

- **Key:** `hash47 << 16 | sequence`, with `hash47` = SipHash-2-4(seed, name) shifted 17 bits to the right. If `hash47` comes out 0, it is 1. That way no key is below 65,536, and cookies from 0 to 65,535 are left free for `readdir` to synthesize `.` and `..`.
- **Entry:** inode number (u64), type (u8), name length (u8), name (1 to 255 bytes). In the inline directory, the key (u64) comes first.
- **Type:** traditional `d_type` values: 1 FIFO, 2 character, 4 directory, 6 block, 8 file, 10 symbolic link, 12 socket.

### A.14 Subvolumes

Reserved format: the implementation was removed on 25/12/2026 (tag `with-subvolumes`); today only the record of subvolume 0 is created.

Variable-size entry: fixed part of 96 bytes, followed by the name, the mount point and the options, without NUL.

| Offset | Field | Type |
| --- | --- | --- |
| 0 | root inode | u64 |
| 8 | state: 1 active, 2 being deleted | u8 |
| 9 | type: 0 subvolume, 1 snapshot (reserved) | u8 |
| 10 | name length (1 to 64) | u8 |
| 11 | reserved | u8 |
| 12 | length of the suggested mount point (up to 1,023) | u16 |
| 14 | length of the default mount options (up to 255) | u16 |
| 16 | blocks used | u64 |
| 24 | inodes used | u64 |
| 32 | dead list root (reserved) | u64 |
| 40 | snapshot epoch (reserved) | u64 |
| 48 | creation date | date (16) |
| 64 | reserved | 32 |

The name of a subvolume uses `[A-Za-z0-9._-]`. Subvolume 0 is called `root`.

### A.15 GPT

Follows UEFI: protective MBR with a partition of type `0xEE`; primary header at LBA 1 and 128 entries of 128 bytes from LBA 2; backup entries and header at the end of the disk. In the Vibe FS entry: type `340CE0FB-831E-4607-98EB-45A4EB1CB6D5`, unique GUID equal to the `dev_uuid`, first LBA at 1 MiB, attributes zeroed and name `vibefs:<name>` in UTF-16LE.

### A.16 Region 0 after `newfs` (informative)

Block 0, header; blocks 1 onwards, bitmap; then, a group of 64 inodes with the system inodes and the root directory of subvolume 0; after that, the data of the system files. In the last blocks of the last region of the last disk, the second copy of the critical metadata (system inode block, region map, device table), marked in use in that region's bitmap. The positions are not fixed: everything is found through the superblock roots and the subvolume table.


### A.17 Journal

The log is the extent of the system inode that entry 0 of the log table points to (`l_ino`; `l_size` 4 KiB blocks). The entry's `l_ckpt_pos`, `l_ckpt_seq` and `l_slot` fields stay zero (the state lives in the journal superblock). Every log block starts with this 64-byte header and has its own checksum (CRC32C as in A.1, field `jh_crc` at offset 4, seeded with the `meta_uuid`):

| Offset | Field | Type |
| --- | --- | --- |
| 0 | magic | u32 |
| 4 | checksum | u32 |
| 8 | sequence (superblock: last applied transaction) | u64 |
| 16 | number of images | u32 |
| 20 | number of descriptor blocks | u32 |
| 24 | log size in blocks (superblock) | u64 |
| 32 | chain checksum (commit block) | u32 |
| 36 | version (superblock: 1) | u32 |
| 40 | `meta_uuid` | 16 |
| 56 | reserved | 8 |

Blocks: block 0 is the superblock (`VJSB`). The transaction with sequence `s = last + 1` occupies, starting at block 1: `nd` descriptor blocks (`VJTX`; from offset 64, up to 504 `u64` block addresses each; `nd = ceil(n / 504)`), the `n` images and the commit block (`VJCM`), whose `jh_chain` is the CRC32C (seeded with the `meta_uuid`, inverted at the end) of the descriptors and of the images. The transaction is only valid if the superblock is intact, the descriptors and the commit have the sequence `s`, `n` and `nd` consistent, and the chain matches. Replay: writes the images to the addresses, flushes and writes the sequence `s` to the superblock.

### Known limits (phase 2)

- **Small journal.** `newfs` makes at least 1024 blocks. Smaller journals, from earlier versions, are still accepted from 8 up, and the tests use them; the cache brings the commit forward when it passes a quarter of the capacity. On one of less than about 128 blocks the largest single operations (a rename or a create that splits several trees) may not fit: the file system then stops with nothing of the operation written, and has to be mounted again. The ordinary ones dirty 10 to 20 blocks.
- **Directory of any size.** Removing an empty directory frees all the nodes of its tree in one transaction. They leave the bitmap, not the journal, so it is a few blocks for each region they are in.
- **Disk removal.** A region that is being drained does not receive new blocks, but accepts the frees that arrive (the region only really closes when it is retired). The disks that left remain in the device table, without a device; `grow` skips those members.
- **fsck_vibefs.** With structural problems (a directory that cannot be read or cannot be reached) the link counts and `lost+found` are not redone: they come from a scan starting at the roots, and an incomplete scan would give counts lower than the truth. The tool warns and leaves the namespace as it is. It refuses a disk in use (see "Devices in use") and a system whose heartbeat is moving. A damaged label (the other one good) does not count as a structural problem: the mount cycle rewrites it.
