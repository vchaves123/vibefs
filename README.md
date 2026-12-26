# Vibe FS

A POSIX file system for NetBSD (kernel module and rump) and Linux (FUSE),
under a BSD license. It runs on a single machine; a file system can span
several disks.

The official specification is in [docs/architecture.md](docs/architecture.md).
For administration tasks, see the
[administrator's manual](docs/manual.md).

## Layout

| Directory | Contents |
| --- | --- |
| `core/` | Portable core in C: format, B+ trees, allocator, journal |
| `os/` | Operating system layers; `os/user/` for user space |
| `tools/` | `newfs_vibefs`, `vibefsdebug` and other tools |
| `tests/` | Tests of the core and of the tools |
| `docs/` | Specification and documentation |

## Build and test

Requires a C11 compiler (gcc or clang) and GNU make or BSD make.

    make                # builds into build/
    make test           # tests on the normal build and with ASan and UBSan
    make test-all       # repeats with gcc and clang, GNU make and bmake
    make CC=clang test  # chooses the compiler
    make clean

On NetBSD, with only the base system (gcc and BSD make), use `make test`.
`test-all` needs clang and gmake from pkgsrc: `make test-all
MAKES="make gmake"`. NetBSD's AddressSanitizer does not run with ASLR; the
test build marks its own programs with `paxctl +a`, without changing the
system configuration. The tests create large sparse images in `$TMPDIR`
(default `/tmp`); NetBSD's tmpfs refuses files larger than itself, so point
`TMPDIR` to a disk-backed file system, for example
`TMPDIR=$HOME/tmp make test`.

### Linux (FUSE)

Requires libfuse 3 and `pkg-config`:

    make fuse           # builds mount_vibefs into build/
    make test-fuse      # really mounts, runs its own fsx and stress

### NetBSD (rump and kernel module)

Requires `/usr/src` with `sys`. The steps (rump, `mount_vibefs`,
`vibefs.kmod`) and the tests run as root are in
[os/netbsd/README.md](os/netbsd/README.md); in short, `make test-rump` runs
NetBSD's `tests/fs/vfs` suite and `make test-kmod` loads the module.
Warning: the module runs in the kernel; a defect in it can crash the machine.

## Status

Phase 1 (single node): done. Format, core, `newfs_vibefs`, `vibefsdebug`,
`vibefsctl`, FUSE driver and NetBSD driver (rump and kernel), including
switching a mount between read-write and read-only. The journal of phase 2
is mandatory: `newfs_vibefs` always creates it, a file system without a
journal is not mounted, and `fsck_vibefs` repairs a damaged journal.
Extended attributes, ACLs and `RENAME_EXCHANGE` are left for later; a
cluster of several machines was abandoned. What is done and the limits are in
"Status of phase 1" in the [specification](docs/architecture.md).

## License

2-clause BSD; see [LICENSE](LICENSE).
