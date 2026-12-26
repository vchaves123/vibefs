# Vibe FS Administrator's Manual

> **Warning: Vibe FS is experimental.** Do not use it for data that you do not
> also have somewhere else. Defects in the NetBSD kernel module can stop the
> whole machine. Keep backups, and try new procedures on image files first.

## Contents

1. [What Vibe FS is](#1-what-vibe-fs-is)
2. [Features and limitations](#2-features-and-limitations)
3. [Concepts](#3-concepts)
4. [Platforms and requirements](#4-platforms-and-requirements)
5. [Building and installing](#5-building-and-installing)
6. [Formatting](#6-formatting)
7. [Mounting and unmounting](#7-mounting-and-unmounting)
8. [Managing disks](#8-managing-disks)
9. [Watching usage](#9-watching-usage)
10. [Snapshots taken by the storage](#10-snapshots-taken-by-the-storage)
11. [vibefsctl reference](#11-vibefsctl-reference)
12. [TRIM](#12-trim)
13. [Checking and repairing](#13-checking-and-repairing)
14. [vibefsdebug](#14-vibefsdebug)
15. [Recovery](#15-recovery)
16. [Messages](#16-messages)
17. [Limits](#17-limits)

## 1. What Vibe FS is

Vibe FS is a POSIX file system, under a BSD license, for NetBSD (kernel module,
or a user-space server called rump) and Linux (through FUSE). One file system
can span several disks, can grow while mounted, and can have a disk removed
while mounted. A journal protects its structure against crashes and power
failures.

It is used by **one machine at a time**. It is not a cluster file system.

## 2. Features and limitations

### What it does

- Files, directories, hard links, symbolic links, device nodes, FIFOs and
  sockets, with POSIX permissions and atomic rename.
- 64-bit sizes and times with nanoseconds.
- Sparse files, preallocation and hole punching.
- Small files and directories stored inside the inode.
- Several disks, of different sizes, in one file system.
- Adding disks, using enlarged disks and removing disks, mounted or unmounted.
- Metadata journal. File data is written before the metadata that refers to it.
- Checksums on all metadata.
- Freeze and thaw for snapshots taken by the storage.
- TRIM.
- Concurrent I/O (CIO), per file, or for a whole mount with the NetBSD kernel
  module.

### What it does not do

- No snapshots of its own, subvolumes, clones, compression or encryption.
- No RAID, mirroring or striping. **Losing one disk loses the data on it.**
  Protect the disks with hardware RAID or protected storage. Only a small set
  of metadata that describes the file system is kept in two copies.
- No checksums on file data.
- No extended attributes, ACLs or quotas.
- No shared access from several machines.
- No shrinking of a single disk or partition. You can only remove a whole disk.
- No defragmentation.
- `RENAME_EXCHANGE` is not supported.
- A bad sector is not remapped or avoided by the file system.

### What has not been tested

- The third-party test suites `pjdfstest`, `xfstests` and `fsstress`.
- NFS export with a real NFS client.
- Big-endian machines.
- Directories with millions of entries.
- The automatic search for member disks on real (not virtual) disks.
- Mounting at boot.

## 3. Concepts

**Region.** Each disk is divided into regions of equal size (1 GiB by default;
the last region of a disk can be smaller). Space is allocated inside regions,
and a whole region can be moved from one disk to another.

**Journal.** Every file system has one. Changes to metadata are written to the
journal first, so that after a crash the next read-write mount brings the file
system back to a consistent state. A file system without a journal is not
mounted. The journal does not protect recently written file data: as with other
file systems, data that was not flushed with `fsync` or `sync` can be lost in a
crash. Changes are committed about every 5 seconds.

**Multiple disks.** Every disk carries a label that lists all the disks of its
file system. Disks are recognized by that label, not by device name, so they
can be renamed or moved to another machine. All disks are needed to mount
read-write.

**Critical copy.** The tables that describe the whole file system are kept
twice: on two different disks when there are two or more, and far apart on one
disk otherwise. A damaged copy is rewritten from the good one by the next
read-write mount. This is not mirroring of your files.

**Multihost protection.** While mounted read-write, the file system records a
heartbeat. If it was not unmounted cleanly (or is still mounted), a new
read-write mount waits about 10 seconds and refuses if the heartbeat is still
changing. `fsck_vibefs` when it repairs, the `vibefsctl` commands that write to
unmounted disks and `vibefsdebug critical -r` and `journal -r` make the same
check; `newfs_vibefs` does not. A file system formatted with `-M` has no such
protection. It is a safety net, not a lock: **never mount the same disks on two
machines.**

**Disks in use.** On one machine, every command that writes to unmounted disks
(`newfs_vibefs`, `fsck_vibefs`, `vibefsctl`, `vibefsdebug -r`) refuses, with
`-f` or without, a disk or image that is mounted or that another of these
commands is writing: `in use (mounted, or open by another program)`. This holds
for every disk of a mounted file system, not only the one `mount` shows, under
the kernel module, `rump_vibefs` and FUSE, and for read-only mounts. What it
rests on:

- **NetBSD disks:** the block device of a disk can be open only once, and a
  mount keeps it open. The commands claim it even when you name the raw device,
  and look at the partitions that overlap the one you name. A disk that another
  program holds (another file system, swap) is refused too. Claiming the
  block device takes read access to its node: a user who can write the raw
  device but not read the block device is refused with `Permission denied`,
  because the command cannot tell whether the disk is in use. Run it as root,
  or give the user read access to the block node too.
- **Linux disks:** the disks are opened exclusively (`O_EXCL`).
- **Image files:** an `flock(2)` lock, and a check of the `vnd` or loop devices
  on top of the file (which only root can do). The NetBSD module locks the
  file also when it is mounted through `vnd` (the bytes of the partition or
  wedge that is mounted), and refuses a read-write mount of the file itself
  while the block device of a `vnd` on it is open. So the file, a `vnd` on it
  and `rump_vibefs` exclude each other in either order, except as listed below.
- **One image on several `vnd` units (NetBSD):** a writer on a `vnd` disk,
  partition or wedge (a command, `rump_vibefs`, a read-write mount) is refused
  while another configured unit has the same image file, in use or not. The
  message names that unit; unconfigure it (`vnconfig -u vndN`). This is checked
  when the writer starts: do not attach the image again while it runs.

**Not covered:**

- A mount on **another machine** of a shared disk: only the heartbeat speaks for
  it, and `newfs_vibefs` does not look at it.
- Other programs (`dd`, partition tools, older builds of these commands).
- An image on a file system that does not support locks.
- On NetBSD, a user program that writes to a `vnd` device **after** the file
  under it was mounted directly: `rump_vibefs` given `/dev/vnd*`, or
  `newfs_vibefs`, `fsck_vibefs` and `vibefsctl` given the `vnd` device. The
  system does not say which file a mount holds, so **do not mount or repair a
  `vnd` device whose file is mounted.** (The module's own mount of the `vnd`
  device is refused.)
- On NetBSD, a read-only mount of the file itself while `rump_vibefs` writes
  through a `vnd` device: it is not refused and may read inconsistent data.
- On NetBSD, a module mount of a `cgd`, `ccd`, RAIDframe or LVM device built on
  a `vnd`: the file under the `vnd` is not locked.
- On Linux, writing to a loop device while the file under it is mounted
  directly by `mount_vibefs`.

**Reserve.** A small part of the space (1/256, between 1 MiB and 1 GiB, at most
1/8 of the file system) is kept back, so that you can still delete files when
the file system is full.

## 4. Platforms and requirements

| Platform | What runs | Requirements |
|---|---|---|
| NetBSD 11 (developed on 11.1, amd64) | Kernel module `vibefs.kmod` with `mount_vibefs`, or `rump_vibefs` in user space | System sources in `/usr/src` (including `sys` and the rump makefiles), the base compiler |
| Linux | `mount_vibefs`, a FUSE daemon | libfuse 3 with headers, `pkg-config`, `/dev/fuse`, `fusermount3` |

The tools need a C11 compiler (gcc or clang) and GNU make or BSD make.

The on-disk format is the same on all platforms.

## 5. Building and installing

### Tools (NetBSD and Linux)

In the top directory of the source:

```sh
make build/newfs_vibefs build/fsck_vibefs build/vibefsctl build/vibefsdebug
```

(A plain `make` also builds these, together with many test programs that you do
not need, and takes much longer.) There is no `make install` for these four;
copy them where you want them, for example:

```sh
mkdir -p /usr/local/sbin
cp build/newfs_vibefs build/fsck_vibefs build/vibefsctl build/vibefsdebug /usr/local/sbin/
```

### NetBSD: kernel module, mount program and rump server

As root:

```sh
cd os/netbsd
O=/var/obj/vibefs
mkdir -p $O/kmod $O/mount $O/lib $O/rump

# kernel module
(cd vibefs_kmod && MAKEOBJDIR=$O/kmod make USETOOLS=no MKMAN=no)

# mount_vibefs
(cd mount_vibefs && MAKEOBJDIR=$O/mount make USETOOLS=no MKMAN=no)
cp $O/mount/mount_vibefs /usr/local/sbin/

# optional: user-space server (rump)
(cd librumpfs_vibefs && MAKEOBJDIR=$O/lib make USETOOLS=no MKPROFILE=no MKDEBUGLIB=no)
(cd rump_vibefs && MAKEOBJDIR=$O/rump make USETOOLS=no MKMAN=no LIBVIBEFSDIR=$O/lib)
cp $O/rump/rump_vibefs /usr/local/sbin/
```

Set `NETBSDSRCDIR` if the system sources are not in `/usr/src`. Do not build in
a directory that other users can write to: root loads the module from it.

Load the module by its full path (as root):

```sh
modload /var/obj/vibefs/kmod/vibefs.kmod
modstat | grep vibefs
```

`rump_vibefs` needs the shared library:

```sh
export LD_LIBRARY_PATH=/var/obj/vibefs/lib
```

`make install` in each of these directories installs into the system
(`mount_vibefs` goes to `/sbin`, `rump_vibefs` to `/usr/sbin`). Installation
this way, and loading the module at boot, have not been tested.

The examples below assume that the programs are in your `PATH`.

### Linux: FUSE driver

```sh
make fuse
mkdir -p /usr/local/sbin
cp build/mount_vibefs /usr/local/sbin/
```

## 6. Formatting

> **`newfs_vibefs` destroys everything on every disk you name.** Check the
> device names twice.

```
newfs_vibefs -n name [-b data_block] [-r region] [-S sector] [-c size]
             [-j journal] [-u uid:gid] [-M] [-f] image_or_disk ...
```

| Option | Meaning |
|---|---|
| `-n name` | File system name (required): 1 to 29 characters from `A-Z a-z 0-9 . _ -` |
| `-b size` | Data block size, a power of two from 4k (default) to 16m |
| `-r size` | Region size, a power of two from 256m to 64g (default 1g) |
| `-S sector` | Sector size of image files, 512 (default) or 4096. A disk reports its own |
| `-c size` | Create new image files of this size. Not valid for disks. An existing file is never overwritten with `-c` |
| `-j size` | Journal size, 4m to 1g. Default: 0.1% of the file system, between 32m and 1g; an eighth of a small file system, at least 4m |
| `-u uid:gid` | Owner of the root directory (default: the user running the command) |
| `-M` | Turn off multihost protection: a later mount does not check whether another machine still has the file system mounted |
| `-f` | Overwrite disks and images that already hold a partition table or a file system |

Sizes accept `k`, `m`, `g` and `t` (powers of 1024).

For image files formatted with `-S 4096`, you must say so every time: `-S 4096`
for `fsck_vibefs`, `vibefsctl` and `vibefsdebug`, and `-o sector=4096` when
mounting. Without it they report that there is no file system.

Name several disks to create one file system across all of them.

**Choose the region size and block size now; they cannot be changed.** The
region size also limits how far the file system can grow (see
[Limits](#17-limits)). With a large data block, every file that does not fit in
its inode uses at least one whole block.

### What can hold a file system

| You give | What happens |
|---|---|
| A whole disk or LUN (on NetBSD amd64, for example `/dev/rld1d`; on Linux, `/dev/sdb`) | A GPT with one Vibe FS partition, named `vibefs:name`, is written |
| A partition, wedge or logical volume (`/dev/rdk3`, `/dev/sdb1`, `/dev/mapper/vg-lv`) | Used directly, without a partition table. Other tools may show it as empty |
| An image file | Treated as a whole disk |

Disks of one file system can be of different kinds.

A disk that holds a Vibe FS, a partition table or a recognized file system is
refused unless you give `-f`. An unrecognized format is not protected. A disk
in use is refused even with `-f` (see *Disks in use* in
[section 3](#3-concepts)).

> **`newfs_vibefs` does not look at the heartbeat.** It cannot tell that
> another machine has a shared disk mounted. Verify with `vibefsctl scan`.

### Examples

```sh
# NetBSD: whole disk
newfs_vibefs -n data /dev/rld1d

# NetBSD: a wedge
newfs_vibefs -n data /dev/rdk3

# Linux: two disks, one file system
newfs_vibefs -n data /dev/sdb /dev/sdc

# A logical volume
newfs_vibefs -n data /dev/mapper/vg0-data

# Two new 2 GiB image files with 256 MiB regions
newfs_vibefs -n test -r 256m -c 2g disk0.img disk1.img
```

The command prints a summary:

```
newfs_vibefs: file system "data" created
  fs_uuid:     e7b20d41-3952-4460-8435-4f55f6fff512
  data block:  4.0 KiB
  region:      1.0 GiB, 4 region(s) on 1 disk(s)
  size:        4.0 GiB, 4.0 GiB free
  multihost:   on
  journal:     32.0 MiB
  root owner:  0:0
```

On NetBSD, give the tools the raw device (`/dev/r...`) and give `mount_vibefs`
the block device.

## 7. Mounting and unmounting

### NetBSD, kernel module

```
mount_vibefs [-o options] device [device ...] mountpoint
```

```sh
modload /var/obj/vibefs/kmod/vibefs.kmod
mount_vibefs /dev/ld1d /data           # whole disk
mount_vibefs /dev/dk3 /data            # wedge
mount_vibefs /dev/ld1d /dev/ld2d /data # several disks
mount_vibefs /data/disk0.img /mnt      # image file
umount /data
```

When you give **one disk device**, `mount_vibefs` reads the disks of the machine
and adds the other members of the same file system by itself. With `-o noscan`,
or when you give image files or more than one device, only the devices you name
are used. When you mount a storage copy of a file system while the original is
visible, use `-o noscan` and name all the disks of the copy.

For a whole disk that Vibe FS partitioned, mount the **whole disk** (`ld1d`, or
`vnd0d` for an image on `vnd`), not the wedge that NetBSD shows for it. The
driver does not stop you from mounting both at once; doing so would damage the
file system.

| Option | Effect |
|---|---|
| `ro` | Read-only. Nothing is written to the disks |
| `degraded` | Mount although disks are missing. Always read-only |
| `force` | Mount although another machine seems to have the file system mounted, or although critical blocks are lost. With `ro`, also when the journal is damaged and the file system was not unmounted cleanly |
| `noscan` | Do not look for other member disks |
| `dev=PATH` | One more member disk (may be repeated) |
| `noatime`, `relatime` | Access time policy. The default updates it on every access |
| `discard` | TRIM blocks as they are freed |
| `sysvgroups` | New files take the group of the creating process instead of the directory's group |
| `cio` | Concurrent I/O for every file |
| `cache=MiB` | Metadata cache of fixed size |
| `cachemin=`, `cachemax=` | Floor and ceiling of the metadata cache, in MiB or as `N%` of RAM. Defaults: 64 MiB and 10% |
| `sector=N` | Sector size of image files (default 512) |

The other standard `mount(8)` options are accepted.

`mount_vibefs` reports only a system error (for example `Device busy`). **The
reason is in the kernel messages:** run `dmesg | grep vibefs`. Long reasons are
cut off after about 120 characters.

**Changing the mode of a mount:**

```sh
mount_vibefs -o update,ro /dev/ld1d /data
mount_vibefs -o update,rw /dev/ld1d /data
```

The change to read-only is refused with `Device busy` while a file is open for
writing, or a deleted file is still open. A degraded mount cannot become
read-write.

**Unmounting:** `umount /data`. If it says `Device busy`, close the files
first, or thaw a frozen file system. `umount -f` forces it (and ends a freeze),
and programs with open files get errors.

**State of the module:** `sysctl vfs.vibefs` shows mounts, vnodes and memory in
use. Unload with `modunload vibefs` after everything is unmounted.

**While a file system is mounted, do not run `dd` or other programs against its
devices.** The module does not go through the block device cache, so they can
see old data, and writing would damage the file system. The Vibe FS commands
refuse to write (see [section 3](#3-concepts)); `dd` is not stopped on the raw
device.

### NetBSD, rump (user space)

```sh
export LD_LIBRARY_PATH=/var/obj/vibefs/lib
rump_vibefs disk0.img disk1.img /mnt
umount /mnt
```

Name every disk on the command line.

**A rump mount cannot be administered while mounted.** `vibefsctl grow`,
`remove`, `usage`, `freeze`, `thaw`, `trim`, `cache` and `cio` do not work on
its mount point. Unmount and use the unmounted forms, or use the kernel module.

### Linux (FUSE)

```
mount_vibefs [-dfhr] [-o option[,option...]] device ... mountpoint
```

```sh
mount_vibefs /dev/sdb /dev/sdc /data
fusermount3 -u /data
```

Name every disk; there is no automatic search when mounting. The program
returns once the file system is mounted and stays running as a daemon that
logs to syslog. `SIGTERM`, `SIGINT` or `SIGHUP` to the daemon also unmounts
cleanly.

| Option | Effect |
|---|---|
| `ro`, `rw` (`-r` is `ro`) | Read-only or read-write (default) |
| `degraded`, `force`, `discard` | As on NetBSD |
| `noatime`, `relatime` (default), `strictatime` | Access time policy |
| `bsdgroups` | New files take the group of the directory |
| `allow_other`, `allow_root` | Let other users use the mount. `allow_other` needs `user_allow_other` in `/etc/fuse.conf` when you are not root |
| `cache=MiB`, `cachemin=`, `cachemax=`, `sector=N` | As on NetBSD |
| `attr_timeout=S`, `entry_timeout=S` | Kernel caching of attributes and names, in seconds (1) |
| `threads=N` | Number of request threads |
| `ctl=PATH`, `noctl` | Path of the control socket used by `vibefsctl`, or no socket |
| `export` | Accept file handles the kernel has forgotten (for NFS export) |
| `nosuid`, `nodev`, `noexec`, `suid`, `dev`, `exec` | Passed to the kernel |
| `-f`, `-d` | Stay in the foreground; `-d` also prints debug messages |

`vibefsctl` talks to a FUSE mount through a socket that only the user who
mounted (and root) can use. If another user mounted it, give the socket with
`-s`. With `noctl`, mounted administration is not possible.

`mount -o remount,ro` does **not** change the mode of a Vibe FS FUSE mount: the
kernel refuses writes, but the daemon stays read-write and the disks stay
marked as in use. Unmount and mount again instead.

### Mounting at boot

- **NetBSD:** the usual `fstab` form would be
  `/dev/ld1d /data vibefs rw 0 0`, with `mount_vibefs` installed in `/sbin` and
  the module loaded first. Keep the last field (fsck pass) at 0. This has not
  been tested.
- **Linux:** `fstab` mounting is not provided. Run `mount_vibefs` from a
  startup script or service.

### After a crash or power failure

Just mount read-write. If the file system was not unmounted cleanly, the mount
waits about 10 seconds (multihost protection), replays the journal and
continues. No `force` is needed. A read-only mount writes nothing, so it
refuses if a committed change is still only in the journal.

## 8. Managing disks

Run these commands as root. Use `-N` first: it shows the plan and changes
neither your data nor the layout of the file system. (In the unmounted forms,
`grow -N` and `remove -N` still write to the disk labels, so the file system
must not be mounted.)

### Adding a disk

```sh
vibefsctl grow -N -a /dev/ld2d /data     # plan
vibefsctl grow -a /dev/ld2d /data        # do it
```

```
grown: 1 disk added, 0 disks enlarged, 4 regions (1020.9 MiB) added; the file system has 8 regions on 2 disks
the second copy of the critical metadata moved to a new place (far from region 0)
```

The file system stays in use and the space is available at once. Existing data
is not moved to the new disk; new data favors the emptier disks.

The new disk must be blank. `-f` takes a disk that holds something else and
**destroys its contents**. A disk that is in use is refused even with `-f`.

Unmounted, name every disk of the file system, plus the new ones with `-a`:

```sh
vibefsctl grow -a /dev/rld2d /dev/rld1d
```

### Using a disk that became larger

After the storage enlarges a LUN, or you extend a logical volume or an image
file, and the operating system reports the new size:

```sh
vibefsctl grow /data
```

Without a larger disk or a new one, it prints `nothing to grow`. Whether a
running system notices the new size of a device without reconfiguring it
depends on the operating system and the device.

### If a grow is interrupted

Run the same command again. If the unmounted form then refuses because the file
system was not unmounted cleanly, you can add `-U`. It passes over the dirty
labels; disks in use on this machine and a heartbeat that moves are still
refused. With `-M` there is no heartbeat: use `-U` only when you are certain
that no other machine has the file system mounted, since growing a mounted file
system from outside destroys it.

If you see `warning: space was left out: the region map is full`, the file
system has reached its maximum size (see [Limits](#17-limits)).

### Removing a disk

> **The removed disk is erased** (its labels and partition table), after its
> data has been moved to the remaining disks. Make a backup first.

```sh
vibefsctl remove -N /data /dev/ld1d     # plan
vibefsctl remove /data /dev/ld1d        # do it
```

Unmounted, `-r` names the disk to remove, followed by all the disks, including
that one:

```sh
vibefsctl remove -r /dev/rld1d /dev/rld1d /dev/rld2d
```

The disk can also be given as `'#N'`, its number as shown by `vibefsctl usage`
or `scan` (quote it in the shell), in the mounted form.

```
removed: 1 region moved (1.0 GiB copied), 4 given up; the disk was erased
```

What happens meanwhile:

- Regions that hold data move to empty regions of the other disks. If there are
  not enough, the files are moved piece by piece.
- The file system stays mounted, but **operations pause repeatedly**, sometimes
  for several seconds, while data is moved. Plan for a quiet period.
- `umount`, a mode change or a freeze requested during the removal waits for it
  to end.
- There is no progress report.

Requirements and risks:

- The first region of the file system, and any other region that holds its own
  structures (such as the journal), can only move as a whole. To remove the
  disk that holds them (normally the first disk), another disk needs an empty
  region at least as large. For example, with two disks of one region each, the
  first disk cannot be removed.
- The other disks must have room for the data. The check made before starting
  is an estimate: on a nearly full or very fragmented file system the removal
  can stop part way with a "no room" error. The file system remains consistent;
  free some space and repeat the command.
- You cannot remove the only disk.
- If the removal is interrupted, mount the file system and repeat the command.
  It does not resume by itself.
- If the machine stopped after the disk left the file system but before it was
  erased, `vibefsctl scan` says so. Finish with the file system unmounted:
  `vibefsctl remove -r OLDDISK DISKS... OLDDISK`.

The removed disk keeps its number: `vibefsctl usage` lists it as `(missing)`
with 0 regions. This is normal.

The disk that left is free as soon as the command ends (it can be formatted or
detached), and the ones that stay remain protected, although `mount` may still
show the name of the removed disk.

## 9. Watching usage

`df` works as usual. For one line per disk:

```sh
vibefsctl usage /data
```

```
disk 0  /dev/vnd2d  4 regions  1020.9 MiB: 332.4 MiB used (33%), 685.2 MiB available
disk 1  /dev/vnd3d  4 regions  1020.9 MiB: 140.0 KiB used (1%), 1016.0 MiB available
total  1.9 GiB: 332.5 MiB used (17%), 1.6 GiB available
```

"Available" does not include the reserve, so a full file system shows 0
available. The used figure of an empty file system includes the journal.

Unmounted, name the disks. If you name one disk of several, the others are
searched for on the machine.

To list the file systems on some devices, with their state:

```sh
vibefsctl scan /dev/rld1d /dev/rld2d     # NetBSD: name the devices
vibefsctl scan                           # Linux: all disks
```

```
data  e7b20d41-3952-4460-8435-4f55f6fff512  1 of 1 disks present
    disk 0  549aa7ac-6877-4061-9565-fb36f08061ea  a.img  3.9 GiB  clean, generation 1
```

A mounted file system shows as `dirty` with `not unmounted cleanly (or mounted
now)`.

## 10. Snapshots taken by the storage

Vibe FS can hold writes still while your storage, LVM or similar takes a
snapshot.

```sh
vibefsctl freeze -l "nightly backup" -t 120 /data
# take the snapshot of ALL disks of the file system
vibefsctl thaw /data
```

- While frozen, reading works and anything that changes the file system waits.
  Lookups in a directory where a change is waiting can wait too.
- It thaws by itself after 60 seconds, or the `-t` value (600 at most). A
  snapshot taken after that is not marked as frozen, so **check that `thaw`
  succeeds**; `not frozen` means the time ran out.
- `grow`, `remove`, mode changes and `trim` are refused while frozen. A normal
  `umount` says busy.
- NetBSD's `fss` snapshots do not use this freeze.

### Using a snapshot copy

A frozen copy can be mounted read-only as it is. (If the snapshots of the disks
were not all taken during the same freeze, the set is refused, even read-only:
take them again.) To mount it read-write, or to use it beside the original,
give it its own identity. Name all disks of the copy and only those, unmounted:

```sh
vibefsctl recreate -n data_copy /dev/rsdx /dev/rsdy
```

> **Run `recreate` only on the copy**, never on the original. It changes the
> identity and name of the disks you name. Check them with `vibefsctl scan`.
> Disks in use on this machine are refused. When the labels are not clean, or
> carry a freeze mark, `recreate` also waits about 10 seconds and refuses if the
> heartbeat moves, `-f` or not. It cannot detect a mount on another machine of a
> file system formatted with `-M`.

A snapshot taken without freeze is like a disk after a power failure and has
the same identity as the original. Use `recreate -f` on it, and until then
mount it only by naming all its devices, with `-o noscan` on NetBSD.

If the original machine crashed while frozen, the original keeps the freeze
mark and refuses read-write mounts. With all its disks unmounted:

```sh
vibefsctl thaw --force /dev/rld1d
```

Never use `thaw --force` on a copy.

## 11. vibefsctl reference

```
vibefsctl command [options] ...
```

Exit status: 0 success; 1 the operation failed or was refused; 2 wrong usage.
`vibefsctl help` prints a summary. `-S sector` (512, 1024, 2048 or 4096) sets
the sector size of image files. `-p` gives tab-separated output for scripts.
`-s socket` names the control socket of a FUSE mount. The forms that take a
mount point work with the NetBSD kernel module and with FUSE, not with
`rump_vibefs`.

| Command | Purpose |
|---|---|
| `scan [-pv] [-S sector] [device ...]` | List file systems, present and missing disks, and problems. Writes nothing. `-v` also lists devices that are not Vibe FS. Devices are optional only on Linux |
| `usage [-p] [-S sector] [-s socket] mountpoint \| disk ...` | Space per disk and total. Writes nothing |
| `grow [-Nfp] [-s socket] [-a disk]... mountpoint` | Grow a mounted file system |
| `grow [-NUfp] [-S sector] [-a disk]... disk ...` | Grow an unmounted one. `-U` finishes an interrupted grow although the labels are not clean. Even with `-N`, the disk labels are written |
| `remove [-Np] [-s socket] mountpoint disk` | Remove a disk, mounted. **Erases that disk** |
| `remove [-Np] [-S sector] -r disk disk ...` | Remove a disk, unmounted. **Erases that disk**. Even with `-N`, the disk labels are written |
| `freeze [-l text] [-t seconds] [-s socket] mountpoint` | Hold changes for a snapshot |
| `thaw [-s socket] mountpoint` | End the freeze |
| `thaw --force [-S sector] disk ...` | Remove the freeze mark from unmounted disks |
| `recreate [-Nfp] [-n name] [-S sector] disk ...` | Give a copy a new identity. **Changes the identity of those disks.** `-f` accepts a copy that was not unmounted cleanly. Can be repeated if interrupted |
| `trim [-p] [-S sector] [-s socket] mountpoint \| disk ...` | TRIM all free space |
| `cache [-p] [-m MiB\|N%] [-s socket] mountpoint` | Show the metadata cache; `-m` changes its ceiling without remounting |
| `cio on\|off\|status path ...` | Show or set Concurrent I/O on files and directories of a mounted file system |

Without `-s`, a FUSE mount's socket is found from the mount point.

`scan` can report these conditions:

| Text (script word) | Meaning |
|---|---|
| `INCOMPLETE`, `MISSING` (`missing`) | Not all disks are present |
| another set of disks has this same fs_uuid (`duplicate`) | A storage copy is visible. Mount by device list and `recreate` one set |
| snapshot copy (`freeze-mark`) | A frozen copy, or an original that crashed while frozen |
| made by recreate from ... (`copy`) | Information only: this file system was made from a storage copy |
| different freeze marks (`mixed-freeze`) | Disks from different snapshots, or an incomplete copy |
| a recreate did not finish (`recreate-pending`) | Run `recreate` again |
| different generations (`generations-differ`) | A disk was out of the file system for a while |
| not unmounted cleanly (`dirty`) | Mounted now, or not unmounted |
| a label of a disk is damaged (`label-damaged`) | Run `fsck_vibefs -n` |

### Concurrent I/O

With CIO, aligned overwrites of one file by several writers run side by side
and bypass the cache. This helps databases. New files in a directory that has
the flag get it.

```sh
vibefsctl cio on /data/db
vibefsctl cio status /data/db /data/db/table
```

### Metadata cache

```sh
vibefsctl cache /data
vibefsctl cache -m 512 /data
```

It shows allocated, cached and dirty memory, floor, ceiling, hits, misses and
evictions. Each mount has its own cache; add up the ceilings when you mount
several.

## 12. TRIM

For SSDs and thin-provisioned LUNs:

- Mount with `-o discard` to TRIM as files are deleted, or
- run `vibefsctl trim /data` from time to time (unmounted: name all the disks).

The device must support it. If not, `trim` fails with `Operation not
supported`, and a `discard` mount logs `discard failed` and stops trying until
the next mount. On NetBSD, image files and `vnd` devices do not support it.

## 13. Checking and repairing

```
fsck_vibefs [-Jn] [-S sector] disk ...
```

The file system must be **unmounted**, and **all** its disks named. A repair
refuses disks in use on this machine and a heartbeat that moves (there is none
with `-M`). `-n` checks neither: on a mounted file system it may report problems
that are not there. `-S` is 512 (default) or 4096; give it for image files made
with 4096-byte sectors.

| Option | Effect |
|---|---|
| `-n` | Check only; change nothing |
| `-J` | Rebuild a damaged journal although the file system was not unmounted cleanly. **May lose the last changes** |

Always look first:

```sh
fsck_vibefs -n /dev/rld1d
fsck_vibefs /dev/rld1d
fsck_vibefs -n /dev/rld1d    # should print "clean"
```

| Exit status | Meaning |
|---|---|
| 0 | Nothing wrong |
| 1 | Problems remain (with `-n`: problems were found) |
| 2 | Wrong usage, or the file system could not be opened or written |
| 3 | Problems were found and repaired |

With `-n`, a file system that only needs its journal replayed also exits with
1, after printing `the file system was not unmounted cleanly`.

What it repairs: a pending journal transaction, a damaged journal, free-space
maps and counters, the second copy of the critical metadata, and link counts.
Files that are in use but have no name are moved to `/lost+found` as
`#number`.

What it reports but does not repair: damaged directory or extent tree blocks,
files that claim the same blocks, directory entries that point to nothing, and
directories that cannot be reached. If anything is left, mount read-only and
copy your data out.

`fsck_vibefs` is not needed after an ordinary crash: mounting replays the
journal.

## 14. vibefsdebug

A diagnostic tool that shows the structures on disk. Use it with the file
system unmounted.

```
vibefsdebug [-S sector] image ... [command [args]]
```

It only reads, except `critical -r` and `journal -r`, which **write**. They need
the file system unmounted: they refuse disks in use on this machine and a
heartbeat that moves, which covers no mount on another machine with `-M`.

| Command | Shows |
|---|---|
| `summary` (default) | Name, identifiers, state, disks, space |
| `check` | A full consistency check; changes nothing |
| `gpt` | Partition table of each disk |
| `label [-b]` | Label of each disk (`-b`: the backup label) |
| `regions`, `region N` | Region map; one region |
| `devices` | The disk table |
| `journal` | Journal size and whether a change is waiting to be applied |
| `journal -r` | Apply that change |
| `critical` | State of the two copies of the critical metadata |
| `critical -r` | Rewrite the bad copy from the good one |
| `heartbeat` | Which machine last recorded a heartbeat |
| `inode INO`, `dir INO`, `block ADDR [-x]`, `chunks N`, `subvols` | Low-level details |

`gpt` and `label` work on any single disk. The other commands need all disks, in
any order. Exit status: 0 success; 1 `check` found problems; 2 wrong usage, I/O
error or no readable label.

```sh
vibefsdebug /dev/rld1d /dev/rld2d check
```

## 15. Recovery

**First:** stop writing, and if the disks matter, copy them (storage snapshot or
`dd` of unmounted devices) before you try any repair.

### A disk fails while mounted

After a persistent I/O error, or when a disk disappears, the file system becomes
read-only and logs `a disk failed`. Writes return `Read-only file system`. Fix
the hardware, unmount, run `fsck_vibefs -n` with all disks, and mount again.

### A disk is missing

The normal mount fails (`Device not configured` on NetBSD; the message `missing
disk(s)` names the identifier). Find the disk with `vibefsctl scan`. To rescue
what you can without it:

```sh
mount_vibefs -o ro,degraded /dev/ld1d /mnt
```

Files or parts of files on the missing disk give I/O errors. If the missing disk
held the root directory's region, little or nothing may be reachable.

### Read-only rescue mount

Try these in order, and copy your data out:

```sh
mount_vibefs -o ro DISKS... /mnt
mount_vibefs -o ro,force DISKS... /mnt     # damaged journal, not cleanly unmounted
mount_vibefs -o ro,degraded DISKS... /mnt  # disks missing
```

A read-only mount writes nothing. With `ro,force` on a damaged journal, the
metadata may be half updated: verify what you copy.

If a read-only mount refuses because a committed change is not yet in place,
mount read-write once, or run `vibefsdebug DISKS... journal -r`.

### Damaged journal

Read-write mounting is refused. Copy the data with a read-only mount first if
you can, then run `fsck_vibefs`. If it asks for `-J`, understand that the last
changes may be lost.

### Damaged critical metadata

A single bad copy is repaired by the next read-write mount, or by `vibefsdebug
DISKS... critical -r`. If both copies of a block are bad, mount read-only and
copy the data.

## 16. Messages

On NetBSD, mount failures print a short system error; the explanation is in
`dmesg`, after `vibefs: mount:`.

| Message | What to do |
|---|---|
| `newfs_vibefs: X: holds ...; use -f to overwrite it` | Make sure it is the right disk; `-f` destroys it |
| `X: in use (mounted, or open by another program)` | Unmount the file system the disk belongs to (`vibefsctl scan` shows which), or wait for the other command |
| `newfs_vibefs: X: cannot create: File exists` | `-c` never overwrites. Delete the image, or drop `-c` and use `-f` |
| `no valid Vibe FS label` (mount shows `No such file or directory`) | Wrong device (for example the wrong partition), or damaged labels: `fsck_vibefs -n` |
| `missing disk(s): ...` / `missing disk N holds region 0` | Name or attach all disks; see [Recovery](#15-recovery) |
| `belongs to another file system than ...` | A disk of another file system is in the list |
| `Device busy` (mount) | Already mounted, or see the next line |
| `in use: the heartbeat of host "..."` | Another machine has it mounted. Unmount there. Use `force` only if you are certain it does not |
| `snapshot copy (frozen mark): mount read-only, or run vibefsctl recreate ...` | See [section 10](#10-snapshots-taken-by-the-storage) |
| `freeze mark differs from the other disks` | Disks of different snapshots; the mount is refused, even read-only. Check the set. On an original that crashed while frozen: `thaw --force` |
| `a recreate did not finish: run vibefsctl recreate again` | Do so |
| `the journal is damaged ... run fsck_vibefs` | See [Recovery](#15-recovery) |
| `the journal has a committed transaction ... not yet in place` | Mount read-write once, or `vibefsdebug ... journal -r` |
| `no journal: ...` | The file system has no journal; this version does not mount it |
| `ro_compat features ...` | This version cannot write to this file system; mount read-only |
| `N critical block(s) of region 0 are bad in both copies` | Mount read-only, copy the data |
| `... inode map cannot be used: mount read-only and run vibefsck` | Mount read-only, copy the data; `vibefsck` means `fsck_vibefs` |
| `cachemin is above cachemax, or a percentage is over 100` | Correct the mount options |
| `vibefsctl: it is the only disk of the file system` | It cannot be removed |
| `vibefsctl: not a disk of this file system` | Check the disk name or number with `usage` |
| `the other disks have no room for the data of disk N` | Free space or add a disk, then repeat |
| `N regions of disk D hold data and only M empty regions ... can take their place` | Add a disk with room for at least one whole region, then repeat (see [section 8](#8-managing-disks)) |
| `X is not blank (...): refusing to overwrite it` | Check the disk; `-f` destroys its contents |
| `the file system is mounted read-only` / `is frozen` | Change the mode, or thaw |
| `a removal stopped half way: mount the file system again` | Do so, then repeat the removal |
| `region N still holds data` | Unmount, run `fsck_vibefs`, repeat the removal |
| `frozen already` / `not frozen` / `at most 600 seconds` | State of the freeze; see [section 10](#10-snapshots-taken-by-the-storage) |
| `the file system was not unmounted cleanly (or is mounted): refusing` | For `recreate`: unmount, or use `-f` only on a snapshot copy |
| `N of M disks found; name the disks` | Name all disks |
| `name the devices to look at` | `scan` needs device names on NetBSD |
| `no control socket`, or `...vibefs/....sock: No such file or directory` | Not mounted, a `rump_vibefs` mount, mounted with `noctl`, or mounted by another user (use `-s`) |
| `... is not a Vibe FS mount` | Nothing is mounted there, or it is a `rump_vibefs` mount |
| `TRIM: Operation not supported` (mounted: `Operation not supported`) | The device has no TRIM |

Kernel or syslog messages while running:

| Message | Meaning |
|---|---|
| `mount: journal replayed: N blocks` | Normal after a crash |
| `a disk failed (errno N): the file system is read-only until it is mounted again` | Check the hardware |
| `frozen for too long: thawed now` | The freeze time ran out; redo the snapshot |
| `discard failed (errno N): no more TRIM until the next mount` | The device does not accept TRIM |
| `region N: ... not used again until remounted` | An error in that region. Unmount and run `fsck_vibefs` |
| `unmount failed ...; the file system stays dirty` | Check the hardware, then `fsck_vibefs -n` |

## 17. Limits

| Item | Limit |
|---|---|
| File size | Up to 8 EiB by design |
| File name | 255 bytes, any byte except `/` and NUL |
| File system name | 29 characters |
| Data block | 4 KiB to 16 MiB |
| Region size | 256 MiB to 64 GiB |
| Region minimum | 64 data blocks |
| Disks given to one mount on NetBSD, or to one FUSE command line | 64 |
| Disks added per mounted `grow` on NetBSD | 16 |
| Journal | 4 MiB to 1 GiB, set at format time only |
| Freeze | 600 seconds |

**Maximum size after growing.** Room for the region table is fixed when the file
system is created, in steps of 126 regions. A file system created with 126
regions or fewer can grow to 126 regions in total: with 1 GiB regions, about
126 GiB; with 64 GiB regions, about 8 TiB. One created with 400 regions can
grow to 504. Regions of removed disks still count. If you expect to grow, use a
larger `-r` when you create the file system.

**Other limits.**

- Block size, region size and journal size cannot be changed after formatting.
- On a full file system, creating files fails with `No space left on device`;
  deleting still works.
- The times of device and FIFO nodes do not change with use.
- On NetBSD, permissions are checked by the file system itself; security models
  that act on individual files (for example securelevel rules) are not applied.
