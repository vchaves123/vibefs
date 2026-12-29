# Vibe FS Administrator's Manual

> **Warning: Vibe FS is experimental.** Do not use it for data that you do not
> also have somewhere else. Defects in the NetBSD kernel module can stop the
> whole machine. Keep backups, and try new procedures on image files first.

> **Warning: never make a disk, partition or logical volume smaller under a
> Vibe FS.** `lvreduce`, `gpt resize` to a smaller size, or a smaller LUN
> **destroy data**. In-place shrinking is on the roadmap for a future version. Today, to give space back, move the
> file system off the whole device:
> [How to make a file system smaller](#how-to-make-a-file-system-smaller).

This manual is a set of recipes for the system operator of a NetBSD machine,
followed by reference material. Run everything as root.

## Contents

Recipes

- [Before you start](#before-you-start)
- [How to build and install on NetBSD](#how-to-build-and-install-on-netbsd)
- [How to format a whole disk](#how-to-format-a-whole-disk)
- [How to format a GPT partition (wedge)](#how-to-format-a-gpt-partition-wedge)
- [How to format an LVM logical volume](#how-to-format-an-lvm-logical-volume)
- [How to mount and unmount](#how-to-mount-and-unmount)
- [How to mount at boot](#how-to-mount-at-boot)
- [How to use several disks in one file system](#how-to-use-several-disks-in-one-file-system)
- [How to check space](#how-to-check-space)
- [How to grow an LVM volume](#how-to-grow-an-lvm-volume)
- [How to grow a partition or a whole disk](#how-to-grow-a-partition-or-a-whole-disk)
- [How to add a disk](#how-to-add-a-disk)
- [How to remove a disk](#how-to-remove-a-disk)
- [How to make a file system smaller](#how-to-make-a-file-system-smaller)
- [How to check and repair](#how-to-check-and-repair)
- [How to recover](#how-to-recover)
- [How to take a snapshot](#how-to-take-a-snapshot)
- [How to use TRIM](#how-to-use-trim)
- [How to tune: Concurrent I/O and cache](#how-to-tune-concurrent-io-and-cache)
- [How to practice on image files](#how-to-practice-on-image-files)
- [Troubleshooting](#troubleshooting)

Reference

- [Linux (FUSE)](#linux-fuse)
- [Features and limitations](#features-and-limitations)
- [Concepts and protections](#concepts-and-protections)
- [Command options](#command-options)
- [vibefsdebug](#vibefsdebug)
- [Limits](#limits)

---

## Before you start

**What it is.** A POSIX file system, under a BSD license, for NetBSD (kernel
module, or a user-space server called rump) and Linux (FUSE). One file system
can span several disks, grow while mounted and have a whole disk removed while
mounted. A journal protects its structure against crashes. It is used by **one
machine at a time**; it is not a cluster file system.

**What was tried.** The NetBSD recipes were run on NetBSD 11.1 amd64 with the
kernel module, on `vnd(4)` disks backed by image files, including GPT wedges
and LVM volume groups built on them. **Not tried: real disks and LUNs, booting
(mounting at boot), and, for this manual, anything on Linux.**

**Names in the examples.** Replace them with yours.

| Name | Meaning |
|---|---|
| `ld1`, `ld2` | Disks. List yours with `sysctl hw.disknames` and check each with `dmesg`, `gpt show` or `dkctl ld1 listwedges` |
| `dk3` | A wedge (GPT partition). `dkN` numbers can change after a reboot |
| `vg0`, `data` | LVM volume group and logical volume |
| `/mnt/data` | Mount point (`mkdir -p /mnt/data`) |

**Raw and block devices.** Give `newfs_vibefs`, `fsck_vibefs` and `vibefsctl`
(unmounted) the raw device (`/dev/rld1d`, `/dev/rdk3`, `/dev/vg0/rdata`). Give
`mount_vibefs` and the mounted forms of `vibefsctl` the block device
(`/dev/ld1d`, `/dev/dk3`, `/dev/vg0/data`).

## How to build and install on NetBSD

You need the system sources in `/usr/src` (with `sys` and the rump makefiles)
and the base compiler. Do not build in a directory that other users can write
to: root loads the module from it.

In the top directory of the Vibe FS source:

```sh
# tools
make build/newfs_vibefs build/fsck_vibefs build/vibefsctl build/vibefsdebug
mkdir -p /usr/local/sbin
cp build/newfs_vibefs build/fsck_vibefs build/vibefsctl build/vibefsdebug /usr/local/sbin/

# kernel module and mount program
cd os/netbsd
O=/var/obj/vibefs
mkdir -p $O/kmod $O/mount $O/lib $O/rump
(cd vibefs_kmod && MAKEOBJDIR=$O/kmod make USETOOLS=no MKMAN=no)
(cd mount_vibefs && MAKEOBJDIR=$O/mount make USETOOLS=no MKMAN=no)
cp $O/mount/mount_vibefs /sbin/

# optional: the user-space server (rump)
(cd librumpfs_vibefs && MAKEOBJDIR=$O/lib make USETOOLS=no MKPROFILE=no MKDEBUGLIB=no)
(cd rump_vibefs && MAKEOBJDIR=$O/rump make USETOOLS=no MKMAN=no LIBVIBEFSDIR=$O/lib)
cp $O/rump/rump_vibefs /usr/local/sbin/
```

Put `mount_vibefs` in `/sbin`: `mount -t vibefs` and `fstab` do not find it in
`/usr/local/sbin`. Set `NETBSDSRCDIR` if the sources are not in `/usr/src`.
(A plain `make` also builds many test programs that you do not need.)

Load the module by its full path, and check:

```sh
modload /var/obj/vibefs/kmod/vibefs.kmod
modstat | grep vibefs
```

```
vibefs                     vfs      filesys  -        0  320519 -
```

**Undo:** unmount everything, `modunload vibefs`, and delete the files you
copied.

## How to format a whole disk

> **`newfs_vibefs` destroys everything on the disk.** Check the name twice.

```sh
newfs_vibefs -n data /dev/rld1d
```

```
newfs_vibefs: file system "data" created
  fs_uuid:     b18d2159-ded8-4bce-b121-4c3215b606fd
  data block:  4.0 KiB
  region:      1.0 GiB, 3 region(s) on 1 disk(s)
  size:        3.0 GiB, 3.0 GiB free
  multihost:   on
  journal:     32.0 MiB
  root owner:  0:0
```

While the disk is mounted, `newfs_vibefs` refuses it with
`in use (mounted, or open by another program)`.

`-n` is the file system name. Choose the block size (`-b`) and region size
(`-r`) now; they cannot be changed (see [Limits](#limits)).

Mount and check:

```sh
mkdir -p /mnt/data
mount_vibefs /dev/ld1d /mnt/data
mount | grep vibefs
df -h /mnt/data
```

```
/dev/ld1d on /mnt/data type vibefs (local)
```

Vibe FS writes a GPT with one partition named `vibefs:data`, and NetBSD can
show it as a wedge. **Mount the whole disk (`ld1d`), not that wedge, and never
both**: mounting both is not prevented and damages the file system.

A disk that already holds something is refused:

```
newfs_vibefs: /dev/rld1d: holds a Vibe FS file system; use -f to overwrite it
```

**Undo:** there is none. Formatting cannot be reversed.

## How to format a GPT partition (wedge)

Create the partition table (skip `gpt create` if the disk already has one:
check with `gpt show ld1`), then add a partition with the Vibe FS type. The disk
must have free space: a disk formatted whole, as in the previous recipe, has
none.

```sh
gpt create /dev/rld1d
gpt add -a 1m -s 1536m -t 340CE0FB-831E-4607-98EB-45A4EB1CB6D5 -l data /dev/rld1d
dkctl ld1 listwedges
```

```
/dev/rld1: 1 wedge:
dk3: data, 3145728 blocks at 2048, type: 
```

(`-s` is the size of the partition; leave it out to use all free space.
`gpt add` prints the partition number, used by `-i` in `gpt resize` and
`gpt remove`; the examples assume 1.) Format the wedge you just saw, then mount
it:

```sh
newfs_vibefs -n data /dev/rdk3
mount_vibefs /dev/dk3 /mnt/data
```

If `newfs_vibefs` says the new partition `holds a Vibe FS file system`, an
earlier one was at the same place. Add `-f` only if you are sure it can be lost.

Because `dk` numbers can change, you can mount by the partition label:

```sh
mount -t vibefs NAME=data /mnt/data
```

While the wedge is mounted, formatting the disk around it is refused
(`in use (mounted, or open by another program)`).

**Undo:** `umount /mnt/data`, then `gpt remove -i 1 /dev/rld1d` (the data is
lost).

## How to format an LVM logical volume

For LVM to work after a reboot, `/etc/rc.conf` needs `lvm=YES` (the default is
`NO`).

> **LVM commands know nothing about Vibe FS.** `lvm pvcreate` takes a disk that
> holds a Vibe FS file system without asking, and destroys it. Check the disk
> first with `vibefsctl scan /dev/rld1d` and `gpt show ld1`.

```sh
lvm pvcreate /dev/rld1d
lvm vgcreate vg0 /dev/rld1d
lvm lvcreate -L 2G -n data vg0
lvm lvs
```

```
  Logical volume "data" created
  LV    VG      Attr   LSize Origin Snap%  Move Log Copy%  Convert
  data  vg0     -wi-a- 2.00g
```

(On `vnd` test disks LVM also prints `Found duplicate PV` warnings.) The
devices are `/dev/vg0/data` (block) and `/dev/vg0/rdata` (raw):

```sh
newfs_vibefs -n data /dev/vg0/rdata
mount_vibefs /dev/vg0/data /mnt/data
df -h /mnt/data
```

```
Filesystem                 Size   Used  Avail %Cap Mounted on
/dev/mapper/vg0-data       2.0G    33M   2.0G   2% /mnt/data
```

`mount` shows the `/dev/mapper/...` name. A
logical volume gets no partition table, so other tools may show it as empty:
`vibefsctl scan /dev/vg0/rdata` tells you what is on it.

**Undo (destroys the data):** `umount /mnt/data`, `lvm lvremove vg0/data`
(answer `y` if it asks), `lvm vgremove vg0`, `lvm pvremove /dev/rld1d`.

## How to mount and unmount

```sh
mount_vibefs [-o options] device [device ...] mountpoint
```

These are alternatives, not a sequence:

```sh
mount_vibefs /dev/ld1d /mnt/data                  # whole disk
mount_vibefs /dev/dk3 /mnt/data                   # wedge
mount_vibefs /dev/vg0/data /mnt/data              # logical volume
mount -t vibefs /dev/vg0/data /mnt/data           # the same, through mount(8)
mount_vibefs -o ro /dev/vg0/data /mnt/data        # read-only
umount /mnt/data
```

`mount_vibefs` reports only a system error (for example `Device busy` or
`Bad or Corrupt message`). **The reason is in the kernel messages:**

```sh
dmesg | grep vibefs
```

**Change a mount between read-only and read-write:**

```sh
mount_vibefs -o update,ro /dev/ld1d /mnt/data
mount_vibefs -o update,rw /dev/ld1d /mnt/data
```

Going read-only is refused with `Device busy` while a file is open for writing,
or a deleted file is still open.

If `umount` says `Device busy`, close the files or thaw a frozen file system.
`umount -f` forces it, and programs with open files get errors. To unload the
module, unmount everything and run `modunload vibefs` (`Device busy` means
something is still mounted).

After a crash, just mount read-write. The mount waits about 10 seconds
(multihost protection), replays the journal and continues. No `force` is
needed.

**While a file system is mounted, do not run `dd` or other programs against its
devices.** The module does not go through the block device cache, so they can
see old data, and writing damages the file system.

**Without the module (rump).** It runs in user space, but **cannot be
administered while mounted** (no `vibefsctl grow`, `remove`, `usage`, `freeze`,
`trim` or `cio` on its mount point). Name every disk:

```sh
# the two images must already hold one file system (newfs_vibefs -c creates them)
export LD_LIBRARY_PATH=/var/obj/vibefs/lib
rump_vibefs /var/tmp/disk0.img /var/tmp/disk1.img /mnt/data
umount /mnt/data
```

## How to mount at boot

**Not tested** (the test machine was not rebooted). This is the usual NetBSD
setup:

1. `mount_vibefs` is in `/sbin`.
2. `/etc/modules.conf` loads the module (read at boot when `modules=YES`, the
   default; the module file must be on the root file system, because other file
   systems are not mounted yet):

   ```
   /var/obj/vibefs/kmod/vibefs.kmod
   ```

3. For LVM, `/etc/rc.conf` has `lvm=YES`.
4. `/etc/fstab` has one line. Keep the last field (fsck pass) at 0:

   ```
   /dev/vg0/data  /mnt/data  vibefs  rw  0 0
   ```

   For a wedge use `NAME=data`; for a whole disk, `/dev/ld1d`. For a file
   system on several LVM volumes, name the others with `dev=`:

   ```
   /dev/vg0/data  /mnt/data  vibefs  rw,dev=/dev/vg0/data2  0 0
   ```

Before you reboot, check that `mount -t vibefs -o rw,dev=... DEVICE /mnt/data`
works by hand, and keep console access: a failing `fstab` entry can stop the
boot. **Undo:** remove the lines.

## How to use several disks in one file system

Disks can have different sizes and be of different kinds. **There is no RAID:
losing one disk loses the data on it.** Use protected storage.

This recipe makes a **new** file system on two new logical volumes. (To add a
disk to a file system that already has data, see
[How to add a disk](#how-to-add-a-disk).) Check the free space of the volume
group in the `VFree` column of `lvm vgs`; if there is not enough, add a physical
volume (`lvm pvcreate /dev/rld2d`, `lvm vgextend vg0 /dev/rld2d`; this destroys
what is on `ld2`).

```sh
lvm lvcreate -L 1536m -n pool1 vg0
lvm lvcreate -L 1536m -n pool2 vg0
newfs_vibefs -n pool /dev/vg0/rpool1 /dev/vg0/rpool2
mkdir -p /mnt/pool
mount_vibefs /dev/vg0/pool1 /dev/vg0/pool2 /mnt/pool
vibefsctl usage /mnt/pool
```

```
disk 0  /dev/mapper/vg0-pool1  2 regions  1.4 GiB: 32.4 MiB used (3%), 1.4 GiB available
disk 1  /dev/mapper/vg0-pool2  2 regions  1.4 GiB: 160.0 KiB used (1%), 1.4 GiB available
total  2.9 GiB: 32.6 MiB used (2%), 2.9 GiB available
```

All disks are needed to mount read-write. What `mount_vibefs` can find by
itself when you name **one** device:

| Members are | Found automatically |
|---|---|
| Whole disks or wedges | Yes |
| **LVM volumes** | **No: name all of them** |
| **Image files** | **No: name all of them** |

Without them you get:

```
mount_vibefs: /dev/mapper/vg0-pool1: 1 of 2 disks found (use -o degraded to mount without the others)
mount_vibefs: /dev/mapper/vg0-pool1 on /mnt/pool: Device not configured
```

`-o noscan` turns the search off; `-o dev=PATH` names one more member:

```sh
umount /mnt/pool
mount -t vibefs -o rw,dev=/dev/vg0/pool2 /dev/vg0/pool1 /mnt/pool
```

With `dev=`, `mount` and `df` can show the name of the `dev=` disk
(`/dev/mapper/vg0-pool2`) as the mounted device. It is the same file system.

To see the disks of a file system (on NetBSD you must name the devices to look
at):

```sh
vibefsctl scan /dev/vg0/rpool1 /dev/vg0/rpool2
```

```
pool  dab5b318-c01a-461c-8afa-52e144d90ff6  2 of 2 disks present
    disk 0  2003f4d0-efb1-448f-9212-fdc90bf9933c  /dev/vg0/rpool1  1.5 GiB  dirty, generation 4  (no GPT)
    disk 1  de4b59a6-d958-4cc1-b116-51fc79d8d5bc  /dev/vg0/rpool2  1.5 GiB  dirty, generation 4  (no GPT)
    not unmounted cleanly (or mounted now)
```

A mounted file system shows as `dirty`, `not unmounted cleanly (or mounted
now)`.

**Undo (destroys the data):** `umount /mnt/pool`, then `lvm lvremove vg0/pool1`
and `lvm lvremove vg0/pool2`.

## How to check space

`df -h /mnt/data` works as usual. For one line per disk:

```sh
vibefsctl usage /mnt/data
```

```
disk 0  /dev/mapper/vg0-data  4 regions  3.2 GiB: 1.0 GiB used (31%), 2.2 GiB available
disk 1  /dev/mapper/vg0-data2  2 regions  1.9 GiB: 708.5 MiB used (35%), 1.2 GiB available
total  5.2 GiB: 1.6 GiB used (33%), 3.5 GiB available
```

Unmounted, name the disks: `vibefsctl usage /dev/rld1d /dev/rld2d`. `-p` gives
tab-separated output for scripts. "Available" leaves out a small reserve that
keeps deletion possible on a full file system. A disk shown as `(missing)` with
0 regions was removed earlier; this is normal. Such entries stay: after disks
were removed and added, the number of disks that `grow` reports counts them
too.

## How to grow an LVM volume

The file system stays mounted. **Order: first the volume, then the file
system.** First check that the volume group has the space (`lvm vgs`, column
`VFree`).

```sh
lvm lvextend -L +1G vg0/data
vibefsctl grow -N /mnt/data      # plan, changes nothing
vibefsctl grow /mnt/data         # do it
```

```
  Extending logical volume data to 3.00 GiB
  Logical volume data successfully resized
grown: 0 disks added, 1 disk enlarged, 1 region (1.0 GiB) added; the file system has 3 regions on 1 disks
```

Check with
`df -h /mnt/data` and `vibefsctl usage /mnt/data`. If the volume group has no
free space, first add a physical volume: `lvm pvcreate /dev/rld2d` (this
destroys what is on `ld2`) and `lvm vgextend vg0 /dev/rld2d`.

**Undo:** you cannot reduce the volume. **Do not run `lvreduce`.** See
[How to make a file system smaller](#how-to-make-a-file-system-smaller).

## How to grow a partition or a whole disk

**Wedge.** If there is free space right after the partition, enlarge it (this
worked with the file system mounted):

```sh
gpt resize -i 1 -s 2560m /dev/rld1d     # -s is the new, LARGER size
vibefsctl grow /mnt/data
df -h /mnt/data
```

```
/dev/rld1d: Partition 1 resized: 2048 5242880
grown: 0 disks added, 1 disk enlarged, 1 region (1.0 GiB) added; the file system has 3 regions on 1 disks
```

> **Never give `gpt resize` a smaller size.** The table changes, but the running
> system can keep the old wedge size, and the data beyond the new end is lost.

**Whole disk or LUN.** After the storage enlarges it and NetBSD reports the new
size, grow mounted (`vibefsctl grow /mnt/data`) or unmounted (name every disk):

```sh
vibefsctl grow /dev/rld1d
```

`nothing to grow: no new disk, and no disk got bigger` means the system does not
see a larger size yet. With `vnd` disks the unit had to be unconfigured and
configured again. Whether a real disk or LUN needs a reboot was not tested.

## How to add a disk

The file system stays mounted. The new disk can be a whole disk, a wedge or a
logical volume. **Its contents are destroyed.**

With LVM:

```sh
lvm lvcreate -L 2G -n data2 vg0
vibefsctl grow -N -a /dev/vg0/data2 /mnt/data     # plan
vibefsctl grow -a /dev/vg0/data2 /mnt/data        # do it
```

```
grown: 1 disk added, 0 disks enlarged, 2 regions (1.9 GiB) added; the file system has 5 regions on 2 disks
the second copy of the critical metadata moved to a new place (far from region 0)
```

With a disk or a wedge, use `-a /dev/ld2d` or `-a /dev/dk4`. The space is
available at once; existing data is not moved, and new data favors the emptier
disks.

**"is not blank".** A logical volume or disk that was used before can still hold
old bytes. (A disk taken out with `vibefsctl remove` was erased and is
accepted.)

```
vibefsctl: /dev/mapper/vg0-data2 is not blank (it holds data): refusing to overwrite it; use force if its contents are to be lost (errno 17)
```

Check that it really is the device you meant (`lvm lvs -o +devices`,
`vibefsctl scan /dev/vg0/rdata2`), then add `-f`:

```sh
vibefsctl grow -f -a /dev/vg0/data2 /mnt/data
```

Unmounted, name every disk of the file system and the new one with `-a`:

```sh
vibefsctl grow -a /dev/rld2d /dev/rld1d
```

If a grow is interrupted, run the same command again. If the unmounted form
then refuses because the file system was not unmounted cleanly, add `-U`, only
when no other machine can have it mounted.

After adding an LVM volume, update your mount command and `fstab` with the new
`dev=`.

**Undo:** [remove the disk](#how-to-remove-a-disk).

## How to remove a disk

The data of that disk is moved to the others, then **the disk is erased**
(labels and partition table). Make a backup first.

```sh
vibefsctl usage /mnt/data
vibefsctl remove -N /mnt/data /dev/vg0/data2     # plan
vibefsctl remove /mnt/data /dev/vg0/data2        # start it
```

```
plan (nothing written): 1 region with data would move to the place of empty ones; 1 would be given up
removal of disk 1 (/dev/vg0/data2) started: about 1.0 GiB to move
```

The removal runs in the background: the command returns once the plan was
accepted, and the file system stays in use. Follow it, wait for it or cancel it:

```sh
vibefsctl remove -q /mnt/data        # status: phase, copied, left, speed
vibefsctl remove -q -w /mnt/data     # wait for the end
vibefsctl remove -c /mnt/data        # cancel
vibefsctl remove -c -w /mnt/data     # cancel and wait
```

With `-w` on the removal itself (`vibefsctl remove -w MOUNT disk`) the command
only returns at the end, and its exit status says whether the disk left. **Use
`-w` in scripts.** At the end it prints:

```
removed: 1 region moved (1.0 GiB copied), 2 given up; the second copy of the critical metadata moved; the disk was erased
```

You can also name the disk by its number from `usage`: `'#1'` (quoted). Check:

```sh
vibefsctl usage /mnt/data        # the removed disk is listed as (missing), 0 regions
```

Then release the volume:

Do this only after `remove -w` or `remove -q` printed `removed: ...` and `usage`
shows the disk as `(missing)`:

```sh
lvm lvremove vg0/data2
lvm vgreduce vg0 /dev/rld2d      # only if the whole physical volume is to leave
lvm pvremove /dev/rld2d
```

Unmounted, `-r` names the disk to remove, followed by all the disks, that one
included:

```sh
vibefsctl remove -r /dev/rld2d /dev/rld1d /dev/rld2d
```

Things to know:

- The other disks must have room for the data. To remove the disk that holds
  the file system's own structures (normally the first one), another disk needs
  an **empty region at least as large** as the one to move (1 GiB by default).
  The first region of a disk, which holds its region map, never counts.
- The mount stays up, but **operations pause** at times. It can take many
  minutes. While it runs, `grow`, another `remove`, `trim`, `freeze`, `umount`
  and the change to read-only are refused (the disk is busy). `umount -f`
  cancels the removal and unmounts.
- The amount left is an estimate.
- A cancelled removal leaves the disk a full member; data already moved stays
  where it is. Near the end a cancel is refused: the removal finishes.
- The status is kept until the next removal or the unmount. A removal is not
  resumed after a reboot.
- You cannot remove the only disk.
- The size check is an estimate: on a very full file system the removal can
  stop with a "no room" error. The file system stays consistent; free space and
  repeat.
- If it is interrupted, mount and repeat. If the machine stopped after the disk
  left but before it was erased, `vibefsctl scan` says so; finish unmounted with
  `vibefsctl remove -r OLDDISK DISKS... OLDDISK`.
- `mount` and `df` can keep showing the name of a removed disk until you
  remount. Update `fstab`.

**Undo:** before `lvremove`, add the disk again with `vibefsctl grow -a`. It was
erased, so `-f` is normally not needed; the data is not moved back.

## How to make a file system smaller

**In-place shrinking is planned for a future version (roadmap).** Until then, reducing
a logical volume or a partition destroys data. **To shrink on LVM, never use
`lvreduce`.** If the file system already spans several volumes and can do without
one of them, just [remove that disk](#how-to-remove-a-disk).

The supported way is to **add a smaller volume and remove the large one**, all
while mounted. You need room in the volume group for both (`lvm vgs`, column
`VFree`). The data moves by whole regions (1 GiB by default), and the last region
of an LVM volume is usually a little short of a whole one. So make the new volume
at least 2 GiB, and at least 1 GiB larger than the used space rounded up to whole
GiB. `remove -N` tells you whether it fits.

```sh
vibefsctl usage /mnt/data                             # how much is used?
lvm lvcreate -L 2G -n data_small vg0
vibefsctl grow -a /dev/vg0/data_small /mnt/data       # "not blank": see "How to add a disk"
vibefsctl remove -N /mnt/data /dev/vg0/data           # plan
vibefsctl remove -w /mnt/data /dev/vg0/data           # move the data off the large one
vibefsctl usage /mnt/data
```

```
removed: 1 region moved (1.0 GiB copied), 3 given up; the disk was erased
disk 0  (missing)  0 regions  0 B: 0 B used (0%), 0 B available
disk 1  /dev/mapper/vg0-data_small  2 regions  1.9 GiB: 232.5 MiB used (12%), 1.7 GiB available
total  1.9 GiB: 232.5 MiB used (12%), 1.7 GiB available
```

Only now release the old volume, after `usage` shows it as `(missing)` and your
files read well. You may give the new one the old name, with the file system
unmounted (`lvremove` may ask for confirmation):

```sh
umount /mnt/data
lvm lvremove vg0/data
lvm lvrename vg0 data_small data
mount_vibefs /dev/vg0/data /mnt/data
df -h /mnt/data
```

If `remove` fails, do not run `lvremove`: the data is still on the old volume.
**Undo:** before `lvremove`, the reverse steps (add the old volume back, remove
the small one).

If you do not rename the volume, mount `/dev/vg0/data_small` from now on. In both
cases check `fstab`, including any `dev=`.

The same works with disks and wedges. If you have no spare space for both, make
a backup, format a new file system of the wanted size and restore.

## How to check and repair

The file system must be **unmounted** and **all** its disks named. You do not
need this after an ordinary crash: mounting replays the journal.

```sh
umount /mnt/data
fsck_vibefs -n /dev/vg0/rdata       # check only
fsck_vibefs /dev/vg0/rdata          # repair
fsck_vibefs -n /dev/vg0/rdata       # should print "clean"
```

For a file system on several disks, name them all in each command
(`fsck_vibefs -n /dev/vg0/rdata /dev/vg0/rdata2`). With one missing it prints
`missing disk(s)` and exits with status 2.

| Exit status | Meaning |
|---|---|
| 0 | Nothing wrong |
| 1 | Problems remain (with `-n`: problems were found) |
| 2 | Wrong usage, or the file system could not be opened or written |
| 3 | Problems were found and repaired |

With `-n`, a file system that only needs its journal replayed exits with 1 and
prints `the file system was not unmounted cleanly`. **`fsck_vibefs -n` can print
`clean` for a volume that was made smaller**, although it cannot be mounted: do
not rely on it for that.

It repairs a pending journal transaction, a damaged journal, free-space maps
and counters, the second copy of the critical metadata and link counts. Files
with no name go to `/lost+found`. It reports, but does not repair, damaged
directory or extent tree blocks, files that claim the same blocks, entries that
point to nothing and unreachable directories: if anything remains, mount
read-only and copy your data out.

## How to recover

**First:** stop writing, and if the data matters, copy the devices (storage
snapshot, or `dd` of **unmounted** devices) before any repair.

### After a crash or power failure

Mount read-write as usual. It waits about 10 seconds and replays the journal. A
read-only mount writes nothing, so it refuses if a committed change is still
only in the journal. Data not flushed with `fsync` or `sync` can be lost.

### Damaged journal

`mount_vibefs` fails with `Bad or Corrupt message`, and `dmesg` shows:

```
vibefs: mount: the journal is damaged (errno 88): run fsck_vibefs
```

**If it had been unmounted cleanly:**

```sh
fsck_vibefs /dev/rld1d          # journal: damaged; an empty one was made in its place
mount_vibefs /dev/ld1d /mnt/data
```

**If it had not** (crash), copy the data out first, then rebuild with `-J`:

```sh
mount_vibefs -o ro,force /dev/ld1d /mnt/data     # copy your files elsewhere
umount /mnt/data
fsck_vibefs -J /dev/rld1d                        # may lose the last changes
mount_vibefs /dev/ld1d /mnt/data
```

Without `-J`, `fsck_vibefs` refuses (exit status 2) and tells you why. With
`ro,force` the metadata may be half updated: verify what you copy.

### A disk is missing or gone

The read-write mount fails:

```
mount_vibefs: /dev/mapper/vg0-data: 1 of 2 disks found (use -o degraded to mount without the others)
mount_vibefs: /dev/mapper/vg0-data on /mnt/data: Device not configured
```

`dmesg` names the missing disk, and `vibefsctl scan` marks it `MISSING`. First
try to bring it back (cabling, the LUN, or for an inactive volume
`lvm lvchange -ay vg0/data2`), then mount naming all disks. If it cannot come
back, rescue what is on the other disks:

```sh
mount_vibefs -o ro,degraded /dev/vg0/data /mnt/data
```

Copy your files. What was on the missing disk gives I/O errors, and if it held
the root directory's region, little or nothing may be reachable. A degraded
mount cannot become read-write, and a missing disk cannot be removed from the
file system: make a new file system and restore.

### A disk fails while mounted

(Not tested.) After a persistent I/O error the file system becomes read-only
and logs `a disk failed`. Fix the hardware, unmount, run `fsck_vibefs -n` with
all disks and mount again.

### A logical volume was reduced by mistake

Mounting fails with `Bad or Corrupt message`, and `dmesg` or `vibefsctl grow`
say something like:

```
superblock: the second copy of the critical metadata does not fit in disk 0
```

(`vibefsctl` can also say `... is smaller than the file system uses: shrinking
is not supported`.)

**Do not create or extend any other volume, and do not repair.** Extend the
volume back to its previous size at once, then check:

```sh
lvm lvextend -L 2G vg0/data       # the size it had before
fsck_vibefs -n /dev/vg0/rdata
mount_vibefs /dev/vg0/data /mnt/data
```

This worked in a test where the volume was unmounted and nothing else had used
the freed space. It is not a guarantee: if the space was reused, or the volume
was reduced while mounted (not tested), restore from backup. Verify your files.

`lvextend` does not promise to give back the **same** physical space, above all
in a volume group with several physical volumes. LVM keeps the earlier layouts:
`lvm vgcfgrestore -l vg0` lists them, with the command each one was saved before.
Restoring the one saved before the `lvreduce`
(`lvm vgcfgrestore -f /etc/lvm/archive/FILE.vg vg0`, with the volumes of the
group unmounted) puts the exact layout back. It also undoes every later change to
the group. The listing was tried; the restore itself was not.

### Read-only rescue mount

Try in this order, and copy your data out:

```sh
mount_vibefs -o ro DISKS... /mnt/data
mount_vibefs -o ro,force DISKS... /mnt/data      # damaged journal, not cleanly unmounted
mount_vibefs -o ro,degraded DISKS... /mnt/data   # disks missing
```

### Damaged critical metadata

(Not tried.) A single bad copy is repaired by the next read-write mount, or by
`vibefsdebug DISKS... critical -r`. If both copies of a block are bad, mount
read-only and copy the data.

## How to take a snapshot

**NetBSD's LVM cannot take snapshots** (`lvm lvcreate -s` fails with
`Required device-mapper target(s) not detected in your kernel`), and `fss`
snapshots do not use this freeze. Use this with a snapshot taken by your
storage or hypervisor, or a copy of image files.

```sh
vibefsctl freeze -l "nightly backup" -t 600 /mnt/data
# take the snapshot of ALL disks of the file system now
vibefsctl thaw /mnt/data
```

```
frozen: take the snapshot, then run vibefsctl thaw
thawed
```

While frozen, reading works and changes wait. It thaws by itself after 60
seconds, or the `-t` value (600 at most). **Check that `thaw` succeeds**:
`not frozen` means the time ran out and the snapshot is not good; take it again.

**Use the copy.** Attach the copied disks. Read-only, it mounts as it is (name
all its disks and use `noscan`, because the original is visible too):

```sh
mount_vibefs -o ro,noscan /dev/ld5d /mnt/copy
umount /mnt/copy
```

To write to it, give it its own identity first. **Run `recreate` only on the
copy, never on the original**; check the names with `vibefsctl scan`:

```sh
vibefsctl recreate -n data_copy /dev/rld5d
mount_vibefs /dev/ld5d /mnt/copy
```

```
recreated: 1 disks, ce310957-4402-4513-9eca-d5e41e26c443 -> eb77f2e4-b9ed-4a5f-bcbe-d77e9419f3b8
```

Mounting a frozen copy read-write without `recreate` fails with `Read-only file
system`, and `dmesg` says `snapshot copy (frozen mark)`.

A snapshot taken without freeze is like a disk after a power failure and has
the identity of the original: use `recreate -f` on it, and until then mount it
only by naming all its devices with `-o noscan`.

If the original machine crashed while frozen, it refuses read-write mounts.
With all its disks unmounted, run `vibefsctl thaw --force /dev/rld1d` (it prints
`freeze mark removed`). Never use `thaw --force` on a copy.

## How to use TRIM

For SSDs and thin-provisioned LUNs, either mount with `-o discard`, or run from
time to time:

```sh
vibefsctl trim /mnt/data
```

The device must support it. `vnd` disks and LVM volumes built on them answer
`vibefsctl: Operation not supported (errno 45)` (unmounted:
`vibefsctl: TRIM: Operation not supported (errno 45)`). TRIM on real disks was not
tested.

## How to tune: Concurrent I/O and cache

Concurrent I/O lets several writers overwrite one file side by side, bypassing
the cache (useful for databases). New files in a directory with the flag get it.

```sh
mkdir /mnt/data/db
vibefsctl cio on /mnt/data/db
vibefsctl cio status /mnt/data/db
vibefsctl cio off /mnt/data/db       # undo
```

```
/mnt/data/db: cio on
```

Metadata cache of a mount (`-m` changes its ceiling, in MiB or as `N%` of RAM):

```sh
vibefsctl cache /mnt/data
vibefsctl cache -m 512 /mnt/data
```

It prints allocated, cached and dirty memory, floor, ceiling, hits, misses and
evictions. Each mount has its own cache. `sysctl vfs.vibefs` shows mounts,
vnodes and memory of the module.

## How to practice on image files

Try any procedure here first. No disk is touched.

```sh
newfs_vibefs -n test -c 2g /var/tmp/test.img      # -c creates the image
vnconfig vnd0 /var/tmp/test.img
mount_vibefs /dev/vnd0d /mnt/data
umount /mnt/data
vnconfig -u vnd0
rm /var/tmp/test.img
```

The module also mounts an image file directly
(`mount_vibefs /var/tmp/test.img /mnt/data`). `-c` never overwrites an existing
file. For several images, `newfs_vibefs -n test -r 256m -c 512m d0.img d1.img`
and name both when mounting. You can also build a practice volume group on
`vnd` disks.

## Troubleshooting

On NetBSD, mount failures print a short system error; the explanation is in
`dmesg`, after `vibefs: mount:`.

| Message | What to do |
|---|---|
| `exec mount_vibefs ...: No such file or directory` | Copy `mount_vibefs` to `/sbin` |
| `Device not configured` from a tool | The device does not exist (check `dkctl`, `vnconfig -l`, `lvm lvs`) |
| `newfs_vibefs: X: holds ...; use -f to overwrite it` | Make sure it is the right disk; `-f` destroys it |
| `X: in use (mounted, or open by another program)` | Unmount the file system the disk belongs to, or wait for the other command |
| `newfs_vibefs: X: cannot create: File exists` | `-c` never overwrites. Delete the image, or drop `-c` and use `-f` |
| `not a Vibe FS disk`, `no valid Vibe FS label` | Wrong device (wrong partition or volume), or damaged labels: `fsck_vibefs -n` |
| `1 of 2 disks found`, `missing disk(s)` | Name all disks; see [A disk is missing](#a-disk-is-missing-or-gone) |
| `belongs to another file system than ...` | A disk of another file system is in the list |
| `Device busy` (mount) | Already mounted, or see the next line |
| `in use: the heartbeat of host "..."` | Another machine has it mounted. Unmount there. Use `force` only if you are certain |
| `name the devices to look at` | `vibefsctl scan` needs device names on NetBSD |
| `X is not blank (...)` | Check the device; `-f` destroys its contents |
| `... is smaller than the file system uses`, `... does not fit in disk N` | The device was made smaller: [recovery](#a-logical-volume-was-reduced-by-mistake) |
| `... is not a Vibe FS mount` | Nothing is mounted there, or it is a `rump_vibefs` mount |
| `.../vibefs/....sock: No such file or directory`, `no control socket` | The mount point is not mounted |
| `nothing to grow` | No new disk, and the system sees no larger device |
| `it is the only disk of the file system` | It cannot be removed |
| `a disk is being removed` | Wait (`remove -q -w`) or cancel (`remove -c`) |
| `no disk is being removed` | There is nothing to cancel |
| `the removal is finishing` | Too late to cancel: wait |
| `not a disk of this file system` | Check the name or number with `vibefsctl usage` |
| `the other disks have no room for the data of disk N` | Free space or add a disk, then repeat |
| `N regions of disk D hold data and only M empty regions ...` | Add a disk with at least one whole empty region |
| `a removal stopped half way: mount the file system again` | Do so, then repeat the removal |
| `region N still holds data` | Unmount, run `fsck_vibefs`, repeat the removal |
| `frozen already`, `not frozen`, `at most 600 seconds` | State of the freeze |
| `the file system is mounted read-only`, `is frozen` | Change the mode, or thaw |
| `the file system was not unmounted cleanly (or is mounted): refusing` | For `recreate`: unmount; use `-f` only on a snapshot copy |
| `snapshot copy (frozen mark): mount read-only, or run vibefsctl recreate` | [How to take a snapshot](#how-to-take-a-snapshot) |
| `freeze mark differs from the other disks` | Disks of different snapshots. On an original that crashed while frozen: `thaw --force` |
| `a recreate did not finish` | Run `vibefsctl recreate` again |
| `the journal is damaged ...` | [Damaged journal](#damaged-journal) |
| `the journal has a committed transaction ... not yet in place` | Mount read-write once, or `vibefsdebug DISKS... journal -r` |
| `no journal: ...` | This version does not mount a file system without a journal |
| `ro_compat features ...` | Mount read-only |
| `critical block(s) of region 0 are bad in both copies`, `inode map cannot be used` | Mount read-only, copy the data |
| `Operation not supported` from `trim` | The device has no TRIM |

Kernel messages while running:

| Message | Meaning |
|---|---|
| `mount: journal replayed: N blocks` | Normal after a crash |
| `a disk failed (errno N): ... read-only until it is mounted again` | Check the hardware |
| `frozen for too long: thawed now` | Redo the snapshot |
| `discard failed (errno N): no more TRIM until the next mount` | The device does not accept TRIM |
| `region N: ... not used again until remounted` | Unmount and run `fsck_vibefs` |
| `unmount failed ...; the file system stays dirty` | Check the hardware, then `fsck_vibefs -n` |

---

# Reference

## Linux (FUSE)

*Not re-tested for this manual.* Requirements: libfuse 3 with headers,
`pkg-config`, `/dev/fuse`, `fusermount3`.

```sh
make build/newfs_vibefs build/fsck_vibefs build/vibefsctl build/vibefsdebug
make fuse
mkdir -p /usr/local/sbin
cp build/newfs_vibefs build/fsck_vibefs build/vibefsctl build/vibefsdebug build/mount_vibefs /usr/local/sbin/

newfs_vibefs -n data /dev/sdb /dev/sdc       # destroys both disks
mount_vibefs /dev/sdb /dev/sdc /mnt/data     # name every disk
fusermount3 -u /mnt/data
```

`mount_vibefs [-dfhr] [-o option[,option...]] device ... mountpoint` returns
once mounted and stays as a daemon that logs to syslog; `SIGTERM`, `SIGINT` or
`SIGHUP` unmount cleanly. There is no automatic search for disks and no `fstab`
support (use a startup script or service).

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
| `export` | Accept file handles the kernel has forgotten (NFS export) |
| `nosuid`, `nodev`, `noexec`, `suid`, `dev`, `exec` | Passed to the kernel |
| `-f`, `-d` | Stay in the foreground; `-d` also prints debug messages |

`vibefsctl` talks to a FUSE mount through a socket that only the user who
mounted (and root) can use; give it with `-s` if needed. `mount -o remount,ro`
does **not** change the mode of the daemon: unmount and mount again.

## Features and limitations

**It has:** files, directories, hard and symbolic links, device nodes, FIFOs and
sockets with POSIX permissions and atomic rename; 64-bit sizes and nanosecond
times; sparse files, preallocation and hole punching; small files and
directories stored in the inode; several disks in one file system; adding,
enlarging and removing disks; a metadata journal (file data is written before
the metadata that refers to it); checksums on all metadata; freeze and thaw;
TRIM; Concurrent I/O.

**It does not have:**

- Its own snapshots, subvolumes, clones, compression or encryption.
- RAID, mirroring or striping. **Losing one disk loses the data on it.**
- Checksums on file data.
- Extended attributes, ACLs or quotas.
- Shared access from several machines.
- In-place shrinking of a disk, partition or volume (planned: it is on the roadmap).
- Defragmentation, `RENAME_EXCHANGE`, or remapping of bad sectors.

**Not tested:** the `pjdfstest`, `xfstests` and `fsstress` suites; NFS export
with a real client; big-endian machines; directories with millions of entries;
real disks; mounting at boot.

## Concepts and protections

**Region.** Each disk is divided into regions of equal size (1 GiB by default;
the last one of a disk can be smaller). A whole region can be moved from one
disk to another.

**Journal.** Every file system has one. Changes to metadata are committed about
every 5 seconds. It does not protect file data that was not flushed.

**Multiple disks.** Every disk carries a label that lists all members. Disks are
recognized by that label, not by name, so they can be renamed or moved.

**Critical copy.** The tables that describe the whole file system are kept
twice. This is not mirroring of your files.

**Multihost protection.** While mounted read-write, the file system records a
heartbeat. If it was not unmounted cleanly, a new read-write mount waits about
10 seconds and refuses if the heartbeat still changes. Repairing commands do the
same check; `newfs_vibefs` does not. A file system made with `-M` has no such
protection. It is a safety net, not a lock: **never mount the same disks on two
machines.**

**Disks in use.** On one machine, every command that writes to unmounted disks
(`newfs_vibefs`, `fsck_vibefs`, `vibefsctl`, `vibefsdebug -r`) refuses, with
`-f` or without, a disk or image that is mounted or being written by another of
these commands. This holds for every disk of a mounted file system, under the
module, `rump_vibefs` and FUSE, and for read-only mounts. It rests on:

- **NetBSD disks:** the block device can be open only once, and a mount keeps it
  open. The commands claim it even when you name the raw device, and look at
  overlapping partitions. A disk held by another program is refused too. This
  needs read access to the block node, otherwise you get `Permission denied`.
- **Linux disks:** they are opened exclusively (`O_EXCL`).
- **Image files:** an `flock(2)` lock, and a check of the `vnd` or loop devices
  on top of the file (root only). The NetBSD module also locks the file when it
  is mounted through `vnd`.
- **One image on several `vnd` units (NetBSD):** a writer is refused while
  another configured unit has the same image; unconfigure it
  (`vnconfig -u vndN`). Do not attach the image again while the writer runs.

**Not covered:**

- A mount on **another machine** of a shared disk: only the heartbeat speaks for
  it, and `newfs_vibefs` does not look at it.
- Other programs (`dd`, partition tools, LVM commands, older builds).
- An image on a file system without locks.
- On NetBSD, a user program writing to a `vnd` device **after** the file under
  it was mounted directly (`rump_vibefs`, `newfs_vibefs`, `fsck_vibefs` or
  `vibefsctl` given `/dev/vnd*`): **do not mount or repair a `vnd` device whose
  file is mounted.**
- On NetBSD, a read-only mount of a file while `rump_vibefs` writes through a
  `vnd` device.
- On NetBSD, a module mount of a `cgd`, `ccd`, RAIDframe or LVM device built on
  a `vnd`: the file under the `vnd` is not locked.
- On Linux, writing to a loop device while the file under it is mounted
  directly.

## Command options

### newfs_vibefs

```
newfs_vibefs -n name [-b data_block] [-r region] [-S sector] [-c size]
             [-j journal] [-u uid:gid] [-M] [-f] image_or_disk ...
```

| Option | Meaning |
|---|---|
| `-n name` | Required: 1 to 29 characters from `A-Z a-z 0-9 . _ -` |
| `-b size` | Data block, a power of two from 4k (default) to 16m |
| `-r size` | Region, a power of two from 256m to 64g (default 1g; larger for disks over 4 TiB) |
| `-S sector` | Sector size of image files, 512 (default) or 4096 |
| `-c size` | Create new image files of this size |
| `-j size` | Journal, 4m to 1g. Default: 0.1% of the file system, between 32m and 1g; an eighth of a small one, at least 4m |
| `-u uid:gid` | Owner of the root directory |
| `-M` | Turn off multihost protection |
| `-f` | Overwrite disks and images that hold a partition table or a file system. An unrecognized format is not protected even without `-f` |

Sizes accept `k`, `m`, `g` and `t` (powers of 1024). For images made with
`-S 4096`, give `-S 4096` to `fsck_vibefs`, `vibefsctl` and `vibefsdebug`, and
`-o sector=4096` when mounting.

### mount_vibefs options (NetBSD)

| Option | Effect |
|---|---|
| `ro` | Read-only. Nothing is written |
| `degraded` | Mount although disks are missing. Always read-only |
| `force` | Mount although another machine seems to have it mounted, or critical blocks are lost. With `ro`, also with a damaged journal after a crash |
| `noscan` | Do not look for other member disks |
| `dev=PATH` | One more member disk (may be repeated) |
| `noatime`, `relatime` | Access time policy. The default updates on every access |
| `discard` | TRIM blocks as they are freed |
| `sysvgroups` | New files take the group of the creating process |
| `cio` | Concurrent I/O for every file |
| `cache=MiB` | Metadata cache of fixed size |
| `cachemin=`, `cachemax=` | Floor and ceiling of the cache, in MiB or `N%` of RAM. Defaults: 64 MiB and 10% |
| `sector=N` | Sector size of image files |

The standard `mount(8)` options are accepted too.

### vibefsctl

Exit status: 0 success; 1 failed or refused; 2 wrong usage. `vibefsctl help`
prints a summary. `-S sector` sets the sector size of image files, `-p` gives
tab-separated output, `-s socket` names the control socket of a FUSE mount.

| Command | Purpose |
|---|---|
| `scan [-pv] [-S sector] [device ...]` | List file systems, their disks and problems. Writes nothing. `-v` also lists other devices. Devices are optional only on Linux |
| `usage [-p] mountpoint \| disk ...` | Space per disk and total |
| `grow [-Nfp] [-a disk]... mountpoint` | Grow a mounted file system |
| `grow [-NUfp] [-a disk]... disk ...` | Grow an unmounted one. Even with `-N`, disk labels are written |
| `remove [-Npw] mountpoint disk` | Remove a disk, in the background (`-w`: wait). **Erases it** |
| `remove -q [-pw] mountpoint` | Status of the removal |
| `remove -c [-pw] mountpoint` | Cancel it |
| `remove [-Np] -r disk disk ...` | The same, unmounted. Even with `-N`, disk labels are written |
| `freeze [-l text] [-t seconds] mountpoint` | Hold changes for a snapshot |
| `thaw mountpoint` | End the freeze |
| `thaw --force disk ...` | Remove the freeze mark from unmounted disks |
| `recreate [-Nfp] [-n name] disk ...` | Give a copy a new identity |
| `trim [-p] mountpoint \| disk ...` | TRIM all free space |
| `cache [-p] [-m MiB\|N%] mountpoint` | Show or limit the metadata cache |
| `cio on\|off\|status path ...` | Show or set Concurrent I/O |

`scan` conditions (with the word used by `-p`): `INCOMPLETE`/`MISSING`
(`missing`); another set of disks has this same fs_uuid (`duplicate`); snapshot
copy (`freeze-mark`); made by recreate from another (`copy`); different freeze
marks (`mixed-freeze`); a recreate did not finish (`recreate-pending`);
different generations (`generations-differ`); not unmounted cleanly (`dirty`);
a damaged label (`label-damaged`).

## vibefsdebug

A diagnostic tool that shows the structures on disk. Use it with the file system
unmounted.

```
vibefsdebug [-S sector] image ... [command [args]]
```

It only reads, except `critical -r` and `journal -r`, which **write**.

| Command | Shows |
|---|---|
| `summary` (default) | Name, identifiers, state, disks, space |
| `check` | A full consistency check |
| `gpt`, `label [-b]` | Partition table; label (or backup label) of each disk |
| `regions`, `region N`, `devices` | Region map; one region; disk table |
| `journal`, `journal -r` | Journal state; apply a waiting change |
| `critical`, `critical -r` | The two copies of the critical metadata; rewrite the bad one |
| `heartbeat` | Which machine last recorded a heartbeat |
| `inode INO`, `dir INO`, `block ADDR [-x]`, `chunks N` | Low-level details |

`gpt` and `label` work on any single disk; the others need all disks.

```sh
vibefsdebug /dev/rld1d /dev/rld2d check
```

## Limits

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

**Maximum size after growing.** Each disk has its own region map, and region
numbers of removed disks are used again, so growing has no ceiling short of
about 4 million regions in the whole file system. A disk that grows past the
room in its map gets another piece of it (up to 7 times). Unless `-r` says
otherwise, regions are 1 GiB up to 4 TiB per disk, and larger beyond that. When
the limit is reached, `grow` warns `space was left out: no more regions or map
room`.

**Other limits.** Block, region and journal sizes cannot be changed. On a full
file system, creating files fails with `No space left on device`; deleting still
works. The times of device and FIFO nodes do not change with use. On NetBSD,
security models that act on individual files (for example securelevel rules) are
not applied.
