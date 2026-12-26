# Compiling Python: FFS and Vibe FS with 16 KiB blocks

Measured on 2026-12-25 on NetBSD 11.1 amd64 (virtual machine, 100 GB virtio disks).

## How it was measured

- Workload: unpack pkgsrc, run the bootstrap and compile `lang/python313` with its dependencies (12 packages), `MAKE_JOBS=8`.
- FFS: FFSv2, 16 KiB blocks with 2 KiB fragments, `-o log,noatime` (WAPBL journal).
- Vibe FS: 16 KiB data blocks, journal, `noatime`.
- Two runs of each: a **clean** one (used for the times) and one **with DTrace** (used to explain). In the DTrace run no record was lost.

Limits:

- It is **one run of each**. Small differences may be noise.
- FFS ran on one virtual disk (`ld1`) and Vibe FS on another (`ld2`). The run with the disks swapped was not done.
- The processor samples come from the DTrace run, which is slower than the clean one. The seconds per function are approximate.

## Result

| Step | FFS | Vibe FS | Vibe / FFS |
|---|---|---|---|
| Unpack pkgsrc | 182.6 s | 227.5 s | 1.25 |
| Bootstrap | 289.2 s | 309.8 s | 1.07 |
| Compile Python | 795.0 s | 868.6 s | 1.09 |
| `sync` | 1.5 s | 0.4 s | - |
| Unmount | 2.5 s | 9.6 s | 3.8 |
| Space used (`df`) | 1,317,546 KiB | 2,595,616 KiB | 1.97 |

The integrity check is in the next section.

## Integrity

Checked afterwards, on the disks left by the last run (the DTrace one), with the file system mounted again, read-only.

| Check | FFS | Vibe FS |
|---|---|---|
| Structure (`fsck_ffs -fn`, `fsck_vibefs -n`) | no errors | no errors |
| Files of the installed packages (`pkg_admin check`, 6,596 files of 18 packages) | no errors | no errors |
| pkgsrc tree (234,925 files, SHA-256) | equal to that of Vibe FS | equal to that of FFS |

- The pkgsrc tree of the two is equal byte for byte, and has the same names as the original package. Only 5 files of the `distfiles` directory are missing, which the script replaces with a link. The content was not compared directly with the package.
- At the end of the runs, the script called `fsck_ffs -n`, which on FFS with journal only answers that the file system is clean and checks nothing. For that reason the FFS check was redone with `-f`.
- Vibe FS has checksums on metadata, **not on file contents**: data altered by the disk would not be noticed by it or by `fsck`.
- This does not test power failure or a defective disk.

## Where the time goes

### Unpacking (+45 s): it is processor, not disk

`tar` is a single process, so this is the cleanest comparison. Vibe FS spends **67 s more of processor time inside the kernel** and spends **22 s less waiting**. The disk is not what delays it.

| Where the extra processor time goes | About | Where in the code |
|---|---|---|
| Searching for free blocks in the bitmap, during `write` | 36 s | `scan_range`, `core/vibefs_alloc.c` |
| Creating the inode: re-encoding the inode map block (two copies) | 9 s | `vibefs_imap_encode`, `map_write` |
| Creating the inode: walking the in-memory inode table | 8 s | `vibefs_ic_create`, `core/vibefs_inode.c` |
| Allocating and freeing large temporary areas in the B-trees | 4 s or more | `core/vibefs_btwrite.c` |

- **Free space search.** More than half of the `scan_range` time is in `vibefs_le64_get` (`core/vibefs_endian.h`), which assembles a 64-bit number byte by byte instead of reading it at once. There is also an unmeasured suspicion: the search for an extent of the requested size may scan the whole region twice.
- **Inode table.** It has 1024 fixed slots (`IC_BUCKETS`). With about 300 thousand files, each slot becomes a long chain. The length of the chains was not measured.
- Vibe FS also reads the clock twice when changing attributes, and FFS once. Over the whole step the clock difference is about 4 s.

### Bootstrap (+21 s) and compilation (+74 s)

In the compilation Vibe FS uses 72 s more of processor time (62 s in the kernel). With 8 processes in parallel, the wall-clock time cannot be split between processor and waiting: the waits overlap.

- **Processor:** the same free space search (about 18 s), the inode map and the inode table (about 7 s), temporary areas (about 4 s). `unlink` costs 17 s more, and most of that **was not explained** by these data.
- **Small file that grows.** Files of up to 320 bytes are stored inside the inode. When one of them grows, Vibe FS writes the new block immediately, in four 4 KiB writes, waiting for each one. FFS does not have this step. Adding up all processes: 9.4 s of waiting.
- **Read back.** Vibe FS does 3,078 disk reads in the compilation and FFS 38. The likely explanation is that the block written in the step above is read back right afterwards. Adding up the processes: 11 s. The cause was not proven.

### Unmounting (+7 s)

Almost all of it (about 6 s) is walking the same long chain of the in-memory inode table, when removing each inode from it.

## Disk

| Clean run, whole execution | FFS | Vibe FS |
|---|---|---|
| Disk operations | 458 thousand | 447 thousand |
| Data transferred | 2.5 GiB | 4.1 GiB |
| Time with the disk busy | 123 s | 107 s |

- Vibe FS writes **1.6 times** more data, with the same number of operations, and still takes less disk time in total (in the compilation it takes more: 36 s versus 23 s).
- **Size of the writes when unpacking:** on FFS most are 2 KiB (335 thousand of 379 thousand). Vibe FS writes larger blocks and more sequentially (87% versus 73%).
- **Zeros.** A small file takes up a whole 16 KiB block, and the rest is written with zeros. Estimate: 1.15 GiB of zeros when unpacking.
- **Metadata twice.** Vibe FS writes the metadata to the journal and then in place, the latter one 4 KiB block at a time, waiting for each one.
- **Disk cache flushes:** 5 to 7 times more on Vibe FS (1,224 versus 184 in the compilation). They add up to 2.5 s in that step.

## Space: the doubling comes from the 16 KiB block

| Component | FFS | Vibe FS | Difference |
|---|---|---|---|
| File data | 1,138,506 KiB | 2,322,116 KiB | +1,183,610 |
| Inodes counted in `df` | 0 | 156,864 KiB | +156,864 |
| Journal | 65,584 KiB | 104,852 KiB | +39,268 |
| Other metadata | 0 | 4,756 KiB | +4,756 |
| Directories | 113,504 KiB | 7,188 KiB | -106,316 |

- **93% of the difference** is in the data: FFS stores the end of a file in 2 KiB pieces; Vibe FS uses the whole 16 KiB block. The 90 thousand files between 321 and 2,048 bytes alone take up 1.4 GiB on Vibe FS and 176 MiB on FFS.
- The files stored inside the inode (136 thousand) save 264 MiB compared with FFS.
- The inode line is partly accounting: FFS reserves the inodes outside the `df` total.
- **Estimate, not measured:** with 4 KiB blocks Vibe FS would take up almost the same as this FFS.

## Candidates for improvement (none done)

In order of expected gain:

1. Free space search: read 64 bits at once and do not scan the region twice.
2. In-memory inode table sized in proportion to the machine.
3. Do not re-encode the whole inode map block for every inode.
4. Reuse the temporary areas of the B-trees.
5. Do not write immediately, nor read back, the file that moves out of the inode.
6. Fragments or shared file tail, for space. Changes the format.

To investigate: the cost of `unlink` in the compilation.
