# Plan: mounting several subvolumes at the same time

This is only the plan. Nothing in the repository has been changed. Everything below comes from **reading code** (ours and NetBSD 11.1's, the latter in `sys/`). No failure scenario has been reproduced. The only thing already seen in practice is "Device busy".

## Terms

- **Subvolume**: a separate directory tree inside the file system. The root is subvolume 0.
- **Mount**: a directory showing a subvolume.
- **Instance** (a name used in this plan): what must exist only once per file system (open disks, journal, cache, allocator).
- **Journal**: a log of changes, used after a crash.

## How it works today

Only **one mount** per file system, and the root counts as one. The refusal comes from our code (`os/netbsd/vibefs_os_nb.c:779-781`, `:813-820`), and the specification records this as deferred (`docs/architecture.md:1348`). Each mount creates its own instance (`core/vibefs_vfs.c:384`), and two instances on the same disk would destroy the data.

## 1. What it would look like to users

```sh
mount_vibefs -o subvol=home /dev/ld1e /home
mount_vibefs -o subvol=logs /dev/ld1e /var/log/app
mount_vibefs /dev/ld1e /mnt/root      # if and when you want
umount /home                          # the others stay
```

- `df` shows the space of the **whole** system on each line. Adding them up counts it twice.
- `mv` between subvolumes becomes copy and delete (`rename` and hard link are already refused: `core/vibefs_dir.c:1197`, `:1432`).
- Unmount by directory, not by disk name.

## 2. Your two questions

**Does the root need to be mounted first?** No. It needs to be read from disk, not mounted. Today a subvolume can already be mounted on its own.

**Do the others need to sit under the root?** No, they do not.

| Option | Effect |
|---|---|
| A. No requirement (like Btrfs) | flexible, `/home` mounts directly, less code |
| B. Root first | mandatory order at boot, root leaves last, one more state to protect |
| C. Only under the root | everything in B, and it ties down the paths |

**I recommend A.** Requiring the root protects no data; what protects it is the single instance.

Mounting under the root is still allowed: subvolumes do not appear as directories (`docs/architecture.md:510`), so you create an ordinary directory and mount there. In that case, unmount the child before the parent.

## 3. The change on the inside

```
today:     mount = instance + subvolume

proposed:       INSTANCE
               /    |    \
           root   home   logs   (mounts)
```

The first mount creates the instance and recovers the journal. The following ones **join** it without reopening the disk (NetBSD allows only one open: `sys/miscfs/specfs/spec_vnops.c:803-808`). The last one to leave tears everything down.

**Goes to the instance**

- Core, disks, journal and the list of mounts.
- The **operation gate**: the control that waits for operations in progress before changing the mode (today per mount, `core/vibefs_vfs.c:174-212`).
- The **thaw** notification, the deferred file closes and the failure state.
- The **delayed write**. Today it points to the mount that created it (`os/netbsd/vibefs_wb.c:182`, `:280`, `:567`).
- The "disk busy" mark of all disks.

**Stays in each mount:** subvolume, `ro`, `noatime`/`relatime`, groups, open files, identifier.

**How to recognize the same system**

- Only a mount that names **the same device**, still valid, with a matching re-read label, joins. The identifier stored on disk (UUID) is not enough: a copy (`dd`, storage snapshot) has the same one.
- A copy on another device **never joins** (see decision 2).
- Image in a file: the criterion is the file itself.
- A failed instance accepts no new mounts ("unmount all of them"). Today, unmounting and mounting again recovers; this must remain true.

**Joining and leaving**

- States "mounting", "active" and "closing", under a lock that covers joining, leaving and changing the mode.
- Whoever is going to join reserves its place right at the start.
- "Closing" only ends after the disks are closed and the marks cleared.
- A wrong `subvol=` on the second mount must not tear down the instance (today the error tears down the core, `core/vibefs_vfs.c:398-406`).

## 4. Stages (NetBSD first)

1. **Separate instance and mount**, still allowing only one. This already includes the gate, thaw, deferred closes and delayed write. Test: the current suite passes.
2. **Several mounts in the core**: counters, list, leaving in any order, "in use" count per mount (today it is global, `core/vibefs_vfs.c:456`).
3. **Rules between mounts**: table of mounted subvolumes; delete and mount must not cross. Resume interrupted removals after "active", with the subvolume still refused.
4. **Sync and freeze all mounts**, with the lock order defined beforehand.
5. **Disk operations** (grow, remove, trim) on the instance.
6. **NetBSD kernel**: second mount and disk busy mark.
7. **Tools and documentation.**
8. **Crash, disk full and load tests** before using real data.

The user only gets access to several mounts at stage 6.

## 5. Implications and risks

### Risks, from the most serious to the least

1. **Data loss when removing or moving a disk.** Writes are stopped by a single "hook" (a function registered by the kernel, `core/vibefs_mount.c:797-803`). If it stops only one mount, the others write to blocks that are being moved.
2. **Hang at thaw.** There is only one notification and each mount overwrites it (`core/vibefs_vfs.c:413`; `core/vibefs_mount.c:962-967`). If the last one to register leaves, the thaw calls memory that has already been freed.
3. **Disk busy mark.** There is one per disk, pointing to **one** mount. A disk added by mount B is marked with B (`os/netbsd/vibefs_vfsops.c:973`). If the owner leaves, a dead pointer is left behind, consulted on writes (`spec_vnops.c:1521`). Changing the owner is not simple: the kernel requires clearing it first (`:579`), and some write may be reading the old value. Idea to validate: the instance holds the reference to the marked mount until the end.
4. **Incomplete snapshot.** The freeze flushes through that same hook, one mount only (`os/netbsd/vibefs_vfsops.c:392-417`).
5. **Mode change without waiting for the others.** A `mount -u ro` through A would change the core while B is still operating.
6. **Delete versus mount.** The current removal only checks the subvolume of its own mount (`core/vibefs_vfs.c:2281`). Checking "not mounted" and marking "deleting" must be a single step, also for a numeric `subvol=`.
7. **Deadlock.** Freeze, disk full and too much pending data would make one mount touch files of another, which may be leaving. Each mount must be held before walking it, the ones that are leaving must be skipped, and there must be no waiting for it with the instance lock held.

One point that is **not** a problem on NetBSD: unmounting one mount while a long command (delete, grow, remove) runs through it. The command keeps it busy and `umount` waits (`sys/kern/vfs_mount.c:347-364`, `:952-953`). Probable side effect: other `umount`s on the machine also wait. The core, tested without a kernel, needs its own counter.

### What each operation does

| Operation | Proposed behavior |
|---|---|
| `sync` | Single journal; a global `sync` flushes all of them |
| Freeze | Stops the **whole system**; requested and undone through any mount |
| Grow, remove disk, trim | Whole system, through any mount |
| `fsck` with repair | Only with all of them unmounted |
| Delete subvolume | "Busy" if mounted anywhere |
| Disk full | Shared space, no quotas. The retry flushes all of them (`vibefs_vnops.c:626-650`) |
| Much pending data | Global limit; all of them must be flushed (`vibefs_vnops.c:1755-1763`) |
| Snapshot through NetBSD's `fss` | Do not support with several mounts: it only sees the mount that owns the mark (`sys/dev/fss.c:771`). Use `vibefsctl freeze` |

### Mode and options

- First version: all mounts in the same mode (`ro` or `rw`). Changing it with more than one answers "busy".
- System-wide: disks, `degraded`, `force`, cache, sector, `discard`. A different request on the second mount is refused with a message, including through `mount -u`.

### Errors and unmounting

- A serious disk or journal failure leaves **all** subvolumes read-only. Subvolumes separate files, not failures.
- "I lost data" is reported on the affected mount and remembered by the instance.
- Forcing one mount out releases only that mount and **does not thaw** the system if there are others.
- With the system frozen, leaving a mount with pending data answers "busy", even when forced (otherwise it would sit waiting for the thaw).
- A freshly made mount, with no pending data, must **always** leave successfully: if the directory was already a mount point, NetBSD undoes it by force and panics if that fails (`sys/kern/vfs_mount.c:877-881`, `:920-922`).

### NFS, Linux and cluster

- **NFS**: the identifier of each mount depends on the mount order (`vibefs_vfsops.c:737`), and clients may receive "stale identifier" after a reboot. A fixed identifier helps, but if it collides an administrative command may act on the wrong system (`vibefs_vfsops.c:1219-1226`). Treat it as a separate item, with a collision check.
- **Linux (FUSE) and rump**: each mount is a separate program, so it remains a single subvolume. On Linux the refusal of the second one is only guaranteed for a disk (`os/user/vibefs_user_dev.c:336-338`), not for an image.
- **Cluster (phase 3)**: the instance becomes each machine's "participant". The table of mounted subvolumes will have to be shared.

### Failures that already seem to exist today

- **Copy and original mixed.** With several disks, the search may join disks from both (`core/vibefs_ctl.c:287-297`), and `mount_vibefs` does not look at the duplicate warning (`os/netbsd/mount_vibefs/mount_vibefs.c:385-402`). The specification says it would be refused (`docs/architecture.md:1172`).
- **`fsck` and `newfs`** recognize "mounted" only by the name of the first disk (`tools/fsck/fsck_vibefs.c:70-93`).
- **An image in a file** does not receive the busy mark (`vibefs_os_nb.c:777`, `:813`).

## 6. Does the on-disk format change?

**No.** The change is only in the code.

## 7. Tests

After each one: `fsck_vibefs` and a comparison of the contents.

- Two and three mounts writing together; unmount in every order.
- Freeze and thaw after each departure, with pending data and memory-mapped files; check the copy.
- `umount` during delete, grow and remove.
- Grow through one mount and then unmount the owner of the mark.
- Delete and mount the same subvolume in a loop; mount during the last unmount.
- `mount -u` together with a new mount; mount over a directory already mounted; mount with the system frozen.
- Disk failure with active mounts; disk full from one subvolume while another is writing.
- A copy of the disk next to the original.
- Power loss in the middle of everything, with and without the journal.

To test on rump, both mounts must be in the same process.

## Not yet verified

- Whether the kernel accepts keeping the mark on a mount that has already been unmounted (risk 3).
- Whether the deadlock of risk 7 actually happens.
- Whether the kernel already prevents `fsck` from writing to a second disk of a mounted system.
- Whether today it is really possible to mount a copy next to the original with the disk list.
- A disk that disappears and another that reappears with the same device number.
- What NetBSD does when forcing the parent with a mounted child.
- Mounting during a freeze: join already stopped, or refuse (I suggest refusing).

## 8. Your decisions

| # | Decision | My suggestion |
|---|---|---|
| 1 | Require the root mounted, or mounting under it? | No |
| 2 | Copy of the disk next to the original: refuse or mount separately? | Mount separately, never joining |
| 3 | Same subvolume in two places? | Refuse (`nullfs` repeats a mounted directory) |
| 4 | Mix `ro` and `rw` already in the first version? | No |
| 5 | Conflicting system option? | Refuse |
| 6 | Fixed NFS identifier? | Yes, as a separate item |
| 7 | Linux/FUSE with a single subvolume? | Yes, for now |
| 8 | Quotas per subvolume? | Another project |
| 9 | Fix the mixing of copy and original first? | Yes, confirming it with a test |

If you agree, the next step is to detail stage 1 only.
