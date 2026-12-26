# Plan: keep only the root (remove subvolumes)

Plan only, made on 2026-12-25 by reading the code. Nothing was compiled or changed.

## Is it complicated?

**Not very.** Most of the subvolume code is in isolated blocks, and the on-disk format does not change.

| What | Lines, approximately |
|---|---|
| Subvolume-only code, which goes | 1,400 (out of about 38 thousand in the core) |
| Tests that go | 420 |
| New tests to write | 100 to 150 |
| Code mixed with the root, which stays | 350 to 450 |

The care is in one point: the root itself is "subvolume 0" of a table. If the table continues to exist, with only the root in it, the work is almost entirely deleting. Ripping out the table as well is not worth it.

## Three options

| Option | What it does | Assessment |
|---|---|---|
| A. Just close the doors | Refuses to create and mount subvolumes; the code stays | Quick and safe, but leaves about 900 lines unused and untested in the kernel |
| **B. Delete the code, keep the format** | The code goes; the disk stays the same | **Recommended** |
| C. Remove it from the format too | Changes what is written to disk | Not recommended: a lot of work and prevents resuming without reformatting |

## What goes in option B

- `core/vibefs_subvol.c` and `.h`.
- The `vibefsctl subvol` command and the corresponding requests to the kernel and to the FUSE program.
- The `subvol=` mount option, which is now refused.
- The resumption of "delete subvolume" at mount.
- `tests/test_subvol.c` and the subvolume parts of the scripts.

## What stays

- The on-disk fields (subvolume table, subvolume number in each inode), so it can be resumed in the future.
- The creation of the table with only the root, in `newfs`.
- The `fsck` check of all the roots in the table. If it looked only at the root, it would move the files of the others to `lost+found`.
- The moving of the table when a disk is removed.

## Disks that have already had a subvolume

They have a recorded flag that is **never cleared**. There are two policies:

| Policy | Effect |
|---|---|
| **Read-only (recommended)** | No risk of damaging what is in the other subvolumes. That disk can no longer be checked with repair, grown, or have a disk removed |
| Keep it writable, showing only the root | No restrictions, but writes to a disk with structures that are no longer tested, and the space of the other subvolumes stays trapped |

Since there are only test disks, reformatting them solves it.

## A defect that already exists today

`fsck_vibefs` **does not check this flag**: it may apply the journal and repair maps on a disk with a feature it does not know. This should be fixed first, with or without the removal.

## Steps

0. Tag in git the version with subvolumes (to resume later).
1. Fix `fsck` and the pending journal message.
2. Write the test: a disk with a second, populated subvolume must have nothing moved or deleted.
3. Close the doors (mount, commands).
4. Delete the core code and run all the tests.
5. Validate on NetBSD, paying attention to disk removal.
6. Update the specification and mark the multiple mounts plan as postponed.

## Cautions

- The FUSE part can only be tested on Linux, and the tests today are only on NetBSD.
- Deleted code ages: when it is resumed, it will need adjustments. Keeping the design in the specification helps.

## Your decisions

1. Option A or B?
2. Old disk: read-only or keep it writable?
