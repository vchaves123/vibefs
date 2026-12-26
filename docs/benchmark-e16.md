# FFS and Vibe FS compared: building Enlightenment 16 through pkgsrc

Real workload test of phase 1: compile `wm/enlightenment16` and all of its
dependencies (129 packages, including `gcc14`, `python313`, `cmake`, `perl` and
`pulseaudio`) with pkgsrc 2026Q3, once on a disk with NetBSD's FFS and
once on a disk with Vibe FS (kernel module `vibefs.kmod`, native mount
on the disk).

## Environment

- NetBSD 11.1 amd64, VM with 4 CPUs and 32 GB of RAM; 100 GB virtio disks.
- FFS: `newfs -O 2` with the defaults, without journal (no WAPBL), on `ld1`.
- Vibe FS: `newfs_vibefs` with the defaults (4 KiB block, 1 GiB region),
  on `ld2`. The formatter only accepts an image; the image was written to the disk with
  `dd conv=sparse`.
- Both mounted on `/build` with `noatime`, one at a time.
- `MAKE_JOBS=8` (twice the number of CPUs), to keep the I/O queue full.
- Only the sources (`DISTDIR`, 131 files,
  419 MB, with checksum verified), the pkgsrc tarball and the produced
  packages stayed on the common disk (the boot disk). The test disk held the extracted pkgsrc tree, the
  bootstrap, the prefix, the package database, `WRKOBJDIR` and `TMPDIR`.
- The sources were read once before each run, so that the cache
  started out the same.

## Result

| Phase | FFS | Vibe FS | Vibe FS / FFS |
|---|---|---|---|
| Extract pkgsrc (tar.gz) | 547 s | 343 s | 0.63 |
| Bootstrap | 308 s | 350 s | 1.14 |
| e16 build (wall-clock time) | 21,279 s (5 h 55) | 26,263 s (7 h 18) | 1.23 |
| Build: `user` | 49,698 s | 50,963 s | 1.03 |
| Build: `sys` | 8,898 s | 14,960 s | 1.68 |
| `umount` at the end | 2.4 s | 10.2 s | |

Both finished without errors, with the same 129 packages and 327,989 and 327,995
files on the disk. `vibefs_check` (via `vibefsdebug check`) found no
problems on the Vibe FS disk after unmounting.

## The binaries

Of the 24,291 files in the packages, 4,738 differ between the two runs; 70 of the
129 packages are identical byte for byte. The differences are the usual ones of a
build without `PKGSRC_MKREPRO` (which broke the build here, with no message):

- 4,579 `.pyc` files: 3 bytes of the header, the date of the source;
- 76 `.a` libraries (date recorded by `ar`) and 62 manual pages;
- 13 executables and libraries: for example, `libjpeg` differs in 1 byte, the
  build date (`build 20261216` versus `20261217`).

Nothing indicates corrupted data.

## Microbenchmark

Measured afterwards, on the same disks, with the same file systems
formatted again (`dd` with 1 MiB blocks, cold cache after
unmounting and mounting).

| Test | FFS | Vibe FS | Vibe FS / FFS |
|---|---|---|---|
| Write 4 GiB and `sync` | 73.7 s | 191.4 s | 2.6 |
| Read 4 GiB, cold cache | 35.7 s | 454.1 s | 12.7 |
| Read 4 GiB, warm cache | 4.1 s | 5.2 s | 1.3 |
| `cp` of 4 GiB within the same file system and `sync` | 115.4 s | 1040.7 s | 9.0 |
| Create 20,000 files of 8 KiB | 99.8 s | 107.0 s | 1.07 |
| `find` and `ls -l` of the 20,000, cold | 1.0 s | 4.2 s | 4.2 |
| `rm -rf` of the 20,000 | 20.4 s | 23.9 s | 1.17 |
| `rm` of 8 GiB | 1.06 s | 0.24 s | 0.23 |

## Reading the numbers

- Creating and deleting many small files, and metadata in general, is at the
  same level as FFS (the pkgsrc extraction was even faster).
- The weak point is sequential I/O of large files: cold reads are
  12 times slower (9 MB/s) and writes 2.6 times. The specification sends
  data straight to disk in 4 KiB blocks, without read-ahead or
  request merging; a virtio disk pays for every request. This explains the higher
  `sys` of the build and the I/O wait while installing the large binaries of
  `gcc14` (several minutes of `biowait`).
- With a warm cache reading is almost equal, so the cost is not in the name
  layer or in the core, but in the path to the disk.

## Limits of the test

- One run of each, on different disks (`ld1` and `ld2`, of the same type).
  The effect of the disk was not separated from the effect of the file system.
- The 32 GB of RAM hold a lot of writes in cache; a smaller disk or memory
  would increase the weight of I/O.
- The build is largely CPU-bound (`user` almost equal in both).

## What the test found

- `bind(2)` of a Unix socket created a regular file instead of a socket:
  Python (`multiprocessing`) failed while packaging. Fixed in `aec3dce`,
  with a new test case (`sock`).
- The formatter only accepted an image; it now formats a real disk (a fraction of a second, instead of 6 to 7 minutes with the sparse image and `dd`).
- Sequential I/O of large files is the point to improve (read-ahead
  and larger requests).

## Large-file I/O optimization and read cache (NetBSD)

After the benchmark above, sequential I/O of large files was fixed in two steps (commit `acb0ab8` and the following one). Causes: the core issued one disk request per 4 KiB block, and `vn_rdwr` on the block device went through the buffer cache, which cuts at 2 KiB. Now consecutive blocks go in a single request, the module uses `MAXPHYS` buffers directly to disk, and `read(2)` goes through the page cache (`ubc_uiomove`), with the missing pages read in runs.

Microbenchmark, same disk (FFS / Vibe FS before / Vibe FS after):

| Test | FFS | Before | After |
|---|---|---|---|
| Write 4 GiB + sync | 74 s | 191 s | 78 s |
| Read 4 GiB cold | 36 s | 454 s | 39 s |
| Read 4 GiB warm | 4.1 s | 5.2 s | 4.2 s |
| `cp` 4 GiB + sync | 115 s | 1041 s | 107 s |

Build of `devel/cmake` (extract, bootstrap, compile; FFS / Vibe FS without read cache / with cache): 3079 s / 4252 s / 4036 s. The cache helped little in the build: the extra time is in `sys` (metadata, small files, `exec`), not in rereading data. Performance is left for after phase 2 (the journal may change these paths).

## Second run: both with journal (2026-12-18 and 2026-12-19)

Same machine, same disks, same pkgsrc and `MAKE_JOBS=8`. FFS with WAPBL
(`mount -o log,noatime`) on `ld1`; Vibe FS with journal (`newfs_vibefs -M`,
102.4 MiB) on `ld2`. The Vibe FS code is that of phase 2, so the difference
from the first run does not come only from the journal.

| Phase | FFS without journal | FFS with journal | Vibe FS without journal | Vibe FS with journal | Vibe / FFS (with journal) |
|---|---|---|---|---|---|
| Extract pkgsrc | 547 s | 190 s | 343 s | 360 s | 1.89 |
| Bootstrap | 308 s | 285 s | 350 s | 412 s | 1.44 |
| e16 build (wall-clock time) | 21,279 s (5 h 55) | 20,940 s (5 h 49) | 26,263 s (7 h 18) | 27,659 s (7 h 41) | **1.32** |
| Build: `user` | 49,698 s | 50,204 s | 50,963 s | 51,598 s | 1.03 |
| Build: `sys` | 8,898 s | 9,293 s | 14,960 s | 14,892 s | 1.60 |
| `umount` | 2.4 s | 2.7 s | 10.2 s | 10.4 s | |

The gap in the build went from 23% to 32%: FFS got 1.6% faster and
Vibe FS 5.3% slower. The `sys` of Vibe FS did not change, so the extra time is
waiting; where it waits was not measured.

### Integrity

Both builds finished without errors, with 129 packages. On the Vibe FS disk,
`vibefsdebug check` found 0 problems and `fsck_vibefs -n` answered `clean`.

The 24,291 files of the packages have the same paths in both. 72 packages are
identical and 5,257 files differ. Between two compilations on FFS itself,
5,266 differ.

- 4,579 `.pyc`: 4,577 only in the header (date of the source); 2 (`test_text`) change 15
  bytes in size, which also happens between the two FFS runs.
- 590 manual and `info` pages: dates.
- 76 `.a` libraries: 74 only in the `ar` header; 2 contain the build time.
- `cc1*`, `libperl.so` and `libpython3.13.so`: from 5 to 16 bytes, which differ at the
  same position and in the same quantity between two compilations on FFS.
- `libgdbm`, `config.h`, `Config_heavy.pl`, `perlbug` and `perlthanks`: build date.
- `libgettextlib-1.0.so`: see below.

Type, mode, owner, path and link target of the 26,798 entries of the packages are
equal, except for the mode of symbolic links.

### Behavior differences between the file systems

- **`utimes`.** The gettext `configure` answers `no` to "whether the utimes
  function works" on FFS and `yes` on Vibe FS, and for that reason `libgettextlib` uses
  different functions. The test program, run on both (with and without WAPBL,
  `noatime`): on a newly created file, FFS returns the current time in `atime`
  right after `utimes`; Vibe FS returns the stored value, as POSIX requires.
- **Symbolic link mode (fixed after this run).** FFS creates
  links with `rwxr-xr-x` (`0777` minus the `umask`) and Vibe FS created them with
  `rwxrwxrwx`, on the 1,445 links of the packages: the core stored a fixed `0777` and the
  NetBSD module ignored the mode it received. Now the module passes the mode
  (`vibefs_vfs_symlink_mode`); FUSE keeps `0777`, which is normal on Linux.

## Third run: Vibe FS only, with write-behind (2026-12-23)

Same disks, same pkgsrc and `MAKE_JOBS=8`, only Vibe FS with journal on
`ld2`; the FFS numbers are those of the second run. **The machine now had 16 GB of RAM**
(32 GB in the previous runs), so the comparison is not exact. The code
includes hole punching with TRIM, freeze, write-behind, CIO and
balancing between disks.

| Phase | FFS with journal | Vibe FS before | Vibe FS now | Now / FFS |
|---|---|---|---|---|
| Extract pkgsrc | 190 s | 360 s | 326 s | 1.72 |
| Bootstrap | 285 s | 412 s | 327 s | 1.15 |
| e16 build (wall-clock time) | 20,940 s (5 h 49) | 27,659 s (7 h 41) | 23,777 s (6 h 36) | **1.14** |
| Build: `user` | 50,204 s | 51,598 s | 51,199 s | 1.02 |
| Build: `sys` | 9,293 s | 14,892 s | 14,430 s | 1.55 |
| `umount` | 2.7 s | 10.4 s | 10.8 s | |

The `sys` hardly changed; the gain in the build comes from less waiting. The cause was not
isolated.

### Integrity

129 packages, `vibefsdebug check` with 0 problems, `fsck_vibefs -n` `clean`.
The `gcc14` installation did 3 compilations, which is normal. Type, mode, owner,
path and link target of the 25,763 entries of the packages are equal to those of
FFS, including the mode of symbolic links.

70 packages are identical to those of FFS and 5,289 files differ: the same kinds
as in the second run (`.pyc`, `.a`, manuals and `info`, binaries with the build
time) and also:

- `libjpeg-turbo`, `nasm` and `speex`: the binaries contain the compilation date
  (`20261223` versus `20261219`).
- The HTML documentation of `nasm` came out without the version number. It is a race in
  `nasm`'s own `Makefile` under parallel build: the `html` target calls another
  `make`, and both generate `version.src` at the same time. The log shows the double
  generation on FFS too; in this run the HTML was assembled while the file was being
  rewritten.

### What the runs found

The run before this one (not used in the table) found a defect: write-behind
changed `mtime` and `ctime` at the moment of writing, and `make` recompiled
545 files during the `gcc14` installation. Fixed before this run.
