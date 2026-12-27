# tests/

Tests of the core and of the tools, against image files. All of them run with
`make test`, on the normal build and on the build with AddressSanitizer and
UndefinedBehaviorSanitizer.

`make -j4 check` and `make -j4 test` run the tests in parallel, with BSD make
or GNU make. The output of each test is then kept in `BUILD/NAME.log` and
printed in one piece when the test ends; a failure prints `FAIL: name` and
makes `make` fail. Tests already running finish, no new ones start (`-k` runs
them all). Without `-j` they run one at a time, output as it comes, stopping
at the first failure.

The order is that of `CHECKS` in the `Makefile`, longest first; add a new test
there (and, for a program, to `TEST_PROGS`). Tests run side by side, so each
one must name its files and sockets with its process id or `mkdtemp`, under
`$TMPDIR`.

The machine is loaded then: a test must not suppose that a thread got somewhere
after some milliseconds. `wdev_hold` and `wdev_wait_held` (`vibefs_testimg.h`)
stop a thread in a write and tell when it is there.

`test_shrink` (removing a disk) and `test_atomic` are the programs split: each
scenario is an entry `test_shrink-NAME` of `CHECKS` and runs as
`test_shrink NAME`; without an argument the program runs them all. A new
scenario goes in `main()` and in `CHECKS`, or `make` does not run it.

| Test | What it checks |
| --- | --- |
| `test_atomic` | Atomicity on small journals, the power cut at a commit: a commit attempted in the middle of the orphan pass or of a delete made by a sync, and the repairs of `fsck`, a long orphan list or the deletes of one sync adding up to more than the journal holds. One operation bigger than the journal (`split`, with the smallest journal of `newfs` and a 100 GiB `fallocate`; `fallocate`, `truncate`, `delete`, `rename` over a big file and `write` on smaller ones) and several that only together are bigger (`sum`), the power cut at the flushes: the next mount leaves a file system that checks and files with the right size, data and blocks. What is dirtied outside the gate and does not fit stops the file system with nothing written (`overflow`). The long operations with freezes, remounts and syncs in between (`mix`). A truncation frees every block on journals of a few blocks (`tail`). The gate of the transactions: order of arrival, who lets the operations in for a moment returns, entry only with room, and a big deleted file freed by who deleted it before it returns (`gate`). TRIM against a remount to read-only (`trim`). Two cuts in a row, each in the middle of a label write, of a mount or of a `recreate`, leave a label (`labels`) |
| `test_platform`, `test_format` | Platform and layout of each on-disk structure |
| `test_crc`, `test_siphash`, `test_uuid` | Base functions against known vectors |
| `test_os_user` | User space OS layer |
| `test_mkfs` | File system creation: layouts, refusals and damage |
| `test_check` | Full check: no problems on intact file systems, the right problem for each damage, random damage with a fixed seed |
| `test_btree` | Writing to the B+ tree against an in-memory model, with a fixed seed: edge cases, root in the inode and in a block, maximum height, out of space, rebalancing; each state checked by a full traversal, with no leaked blocks |
| `test_cache` | Metadata cache: versions and checksums on the way to disk, isolated inode slots, damaged blocks refused, eviction, write errors, writer thread, B+ tree over the cache, several threads |
| `test_mount` | Mount and unmount: dirty and clean labels on all disks and in both copies, heartbeat, double mount, crash, `-f`, read-only without any write, feature bits, missing disks, write failures |
| `test_inode` | In-memory inodes and file data: attributes and errors of `get`, inline (320/321 bytes) and back, extents in the inode, tree (14th extent, internal level, back with up to 10), extent merging, holes, `fallocate` and unwritten extents with a data block of 4 and of 64 KiB, rest of the block zeroed on shrinking and growing, deleting with the last reference, orphan list (crash and new mount, interrupted truncation, wrong records discarded, hundreds of records), out of space (including the conversion to a tree undone), I/O errors (write, read, inode that does not write and `flush` afterwards), damage that `vibefs_check` must find (and what it must not report), random model with a file in memory checked on disk, several threads, the file lock (truncate and `fallocate` wait for a read in progress, with disk reads and writes delayed on purpose), creating and deleting the same inode against threads that request it (including with the generation), exact limits of what `ic_validate` accepts, rest of the 64 KiB block zeroed, partial read followed by an error, creation with each disk read and write failing, read-only mount that neither deletes nor writes an inode without links, and the exact message of each damage of `vibefs_check` |
| `test_dir` | Directories: root from `mkfs`, names (1 to 255 bytes, refusals), all types, inline and tree with conversion both ways, hash collisions (hash replaced by a test function, full sequence), `readdir` with stable cookies and resumption, `rename` (same directory, between directories, with replacement, cycles, POSIX rules, formats and collisions), `unlink`/`rmdir` with an open file, crash and orphan recovery, read-only, `EMLINK`, out of space and I/O errors (each read and write of the operation failing once, everything undone and checked by `vibefs_check`), damage that `vibefs_check` must find, random model against an oracle with five seeds and four hash functions, and several threads. `VIBEFS_TEST_VERBOSE=1` shows the model's coverage |
| `test_alloc` | Allocator: freeing deferred until `sync` (and immediate for a newly allocated block), data alignment and filling of data blocks already in use, region switch, out of space, inode groups created and returned, generations in batches, after a crash and above 32 bits, summary rebuilt after a crash, header corrected from the bitmap, damaged summary block rebuilt, forced mount that fails leaving the labels dirty, version that does not go back with an old copy, search that wraps around without splitting a run, inode tree group and leaf that are lost when the header cannot be written (and dirty labels at unmount), region with a damaged group tree set aside (at mount and in use), tree unreadable only for now that does not take the region out of use, undo of a tree change that follows the new root, short run in the target's region, region without counters read in use, region header corrected on forced mount, read error in one region that moves on to the next, header unreadable after a crash read at `sync`, summary block with a wrong field rebuilt, tie between regions, limit of free blocks to create a group, random model checked on disk and with `vibefs_check`, several threads |
| `test_vfs` | Operations layer: each operation with its errors and the order of the checks, permissions (owner, group, supplementary groups, superuser), sticky, immutable and append-only flags, setuid and setgid, `setattr` rules, open files and files deleted while open, appends, limits, NFS handles, `statvfs`, `relatime`, read-only state of a disk that goes away (R30) and `ENXIO`/`ENODEV` turned into `EIO`; `vibefs_check` on every remaining image |
| `test_model` | Model of the operations layer: in-memory POSIX oracle compared operation by operation (results and errors) with random sequences from several seeds, unmount and mount in the middle with `vibefs_check`; device write failure (read-only, `EROFS`, committed state intact), full disk (`ENOSPC`) and threads over names, data and appends |
| `test_crit` | Double copy of the critical metadata of region 0 (R31), on images with one region, with several regions on one disk and with two and three disks, with data blocks of 4 and 64 KiB: where `newfs` puts the copy, each critical block and each copy damaged (byte changed, zeroed, unreadable) with reading, `vibefs_check`, read-only mount without writing and read-write mount that repairs, both copies bad, inode block judged inode by inode, higher version wins and the original on a tie, crash between the two writes and torn copy at each point, repair that does not touch the only good copy, order of writes and flushes across disks, copies equal after a real workload and after a crash, missing disk (the one with region 0, the one with the copy, both), superblock that points the copy to a wrong place |
| `test_remount` | Changing the mode (`vibefs_vfs_remount`): cycle read-write, read-only, read-write with data before and after and checking by `vibefs_check` at each step; clean labels and no disk write in read-only (with the writer thread and the heartbeat on); `EROFS` on every operation that changes something; refusals (execution failure, degraded, dirty, frozen, `ro_compat`, changed labels); open and deleted-while-open files going through the switches; disk that stops at each write of the switch, in both directions (no loss and no clean label with the allocator on); operation inside the gate when the switch asks; every operation of the layer waiting for the switch (one by one, with a slow disk), forced unmount and a second switch that do not pass the gate; transient write error and thread creation failure at each step of the switch (labels, allocator, cache as they were); each field of the labels changed under the read-only mount (including through the backup label); recount of free space, orphan collection and generation batch on the switch to read-write; several threads writing while another toggles the mode |
| `test_subvol_ro` | File system that had subvolumes (`SUBVOL` bit, second subvolume populated, built by hand with the lower layers): mounts only as read-only, `fsck`, `grow`, `remove` and `recreate` refuse without writing anything (also with a transaction pending in the journal), `vibefs_check` reports nothing |
| `test_fnode` | Node table of the FUSE driver (without libfuse): ids and `lookup` counts, links, `forget`, deleted file that lives until the last `forget`, destroy with nodes held, export hook (the inode requested by handle does not stay in the table, `vget` that returns another inode, file deleted after the handle is released), count overflow, memory reserved in advance (`ENOMEM` by allocation fault injection) and several threads |
| `test_ctl` | `vibefsctl` in the core: `scan` (duplicates, missing disk, snapshot, pending), `grow` with one and several disks, 4 and 64 KiB blocks, refusals, map ceiling, enlarged LUN, grow with a thread writing, stop at every write (`vibefs_check`, mount and repetition after each one), `recreate` (including original and copy mounted together, and stop at every write) and the control channel over a socket in process |
| `test_newfs.sh` | `newfs_vibefs` from the command line and the GPT as seen by `sfdisk` |
| `test_vibefsdebug.sh` | All `vibefsdebug` commands and their exit codes, including `critical` and `critical -r` |
| `test_vibefsctl.sh` | `vibefsctl` from the command line: usage, `scan`, `recreate`, unmounted `grow`, removal in the background (start, `-q`, `-c`, `-w`, an unmount meanwhile), refusals, non-blank disk, disk that grew; `vibefsdebug check` after each write |
| `test_matrix.sh` | Matrix of data block × region, with one and with three disks, validated by `vibefsdebug` |

## FUSE integration (Linux, outside `make test`)

`make test-fuse` (requires libfuse 3, `pkg-config`, `/dev/fuse` and `fusermount3`; without them the script says it did not run and exits with 0) runs, on the normal and sanitizer builds, first `test_fusedrv` and then `tests/test_fuse.sh`.

`tests/test_fusedrv.c` calls the driver operations directly, with requests made in the test: the libfuse functions that read and reply to a request are replaced by others that record the reply (only the libfuse headers, without kernel or `/dev/fuse`). This makes it possible to do what the kernel would not do, even without being root: any uid and group list (including more than 64), creating over a name that exists, a reply the kernel does not accept, out of memory in the middle of an operation (the injection of `vibefs_user_alloc_fail_after`: the reply is an error only if nothing changed), a disk that refuses writes (`fsync` and `fsyncdir` return the error), full disk (short write, then `ENOSPC`, and the accepted data match), a read that fails midway, device numbers, `readdir` entry types, `lookup` counts (including `.` and `..` from `readdirplus`), `statfs`, `access`, open modes and `O_DIRECT`. Each test ends by unmounting: a reference that an operation did not give back yields `EBUSY` there.

`tests/test_fuse.sh` also runs, as superuser, what depends on being root (devices, owners, sticky, groups of other users, more than 64 groups); as an ordinary user it says `SKIPPED` and counts it in the final line (`N checks, F failed, S skipped`). To run that part: `wsl -u root` on WSL, or `sudo`. The script mounts real images (one and three disks) and uses `cp`, `ls`, `mv`, `ln`, `truncate`, `dd`, `find`, `stat`, `cmp`, `fallocate`; sparse files with `SEEK_HOLE`/`SEEK_DATA`, batch renaming, deep trees, large files with `fsync`, `O_APPEND`, `O_DIRECT`, options, read-only, degraded, unmount by `fusermount3 -u` and by signal, disk failure (R30, `SIGUSR1`), `vibefsctl grow` with the file system mounted and `stress_vibefs` writing (new disk, disk that grew and another new one; `-o noctl` refuses) and `vibefsdebug check` afterwards. `tests/fuse/fsx.c` (`fsx_vibefs`, random against a model, with `mmap`) and `tests/fuse/stress.c` (`stress_vibefs`, threads over names, data and directories) are the project's own, because `pjdfstest`, `fsx` and `fsstress` do not exist on WSL. The NetBSD VM runs only `make test`.

The scripts take the build directory as an argument and use `$TMPDIR`
(default `/tmp`) for the images, which are sparse files.

## NetBSD (outside `make test`)

These run only on NetBSD, as superuser, and need the rump built by BSD make
(`os/netbsd/README.md`); where they cannot run, the rump script says what is
missing and exits with 1 (with `VIBEFS_RUMP_SKIP_OK=1` it exits with 0,
skipped). `make test-rump` runs the script and then the ATF suite.

- `tests/netbsd/test_rump_vibefs.sh BUILD RUMP_VIBEFS` (or `make test-rump`):
  mounts images with `rump_vibefs` and checks the operations with the system
  tools and `rump_helper.c` (516 checks): names, links, `rename` in all cases,
  attributes, times, flags, `dd` and `cmp` of various sizes, truncation,
  sparse, `mmap` with writing, `O_APPEND`, fifo in use, devices with `rdev`,
  offsets close to 2^63, file handles, concurrency, full disk, large
  directory, mounts that must fail, unmount, `vibefsdebug check`, new
  read-write session, read-only and degraded with a battery of operations that
  must fail, and two images. The limits of puffs (its own page cache, no
  per-user access check, no `statvfs` or `fallocate`) are in
  `docs/architecture.md`; what puffs hides is left to the ATF cases below and
  to the kernel module.
- `tests/netbsd/fstest_vibefs.c`, `build_atf_vfs.sh` and `run_atf_vfs.sh`:
  vibefs in NetBSD's `tests/fs/vfs` suite (ATF). The first is the framework
  hook (`newfs_vibefs` and mounting through `rump_sys_mount`); the second
  copies the suite from `/usr/src/tests/fs` to a working directory, adds vibefs
  to all the tests and compiles; the third runs only the `vibefs_*` cases, one
  at a time, and counts. All 74 cases pass, `t_rwtoro` included (changing the
  mode, see "Changing the mode of a mount" in the specification);
  `VFSTEST_XFAIL` (empty by default) lists expected failure patterns; any
  other failure gives status 1.
- `tests/netbsd/test_kmod_vibefs.sh BUILD KMOD MOUNT_VIBEFS [RUMP_VIBEFS]` (or `make
  test-kmod`): the real kernel module, as root; a defect in the module can
  crash the machine. Four cycles of `modload` and `modunload` with the
  `sysctl vfs.vibefs` checked, `modunload` refused while mounted, image through
  `vnd`, read-only, 25 mounts in a loop, the `test_rump_vibefs.sh` battery in
  native mode (`VIBEFS_NATIVE=mount_vibefs`, each image on a `vnd`),
  `fsx_vibefs.c` (random against a model: `read`, `write`, `truncate`, `mmap`
  with and without `msync`, `fsync`, reopen, `fallocate`) in parallel and for
  a long run, `cp -R`, `diff -r`, `tar`, `mv` and `rm` in parallel,
  `vibefsdebug check`, remount with the same `md5`, and the counters at zero
  after unmounting and before `modunload` (leaks).
- `tests/netbsd/check_kmod_stack.sh [CHAIN [FRAME]]` and `stackdepth.awk`:
  compiles the module with `-fcallgraph-info=su` and fails if a frame exceeds
  2048 bytes or the deepest static chain exceeds 4608.
