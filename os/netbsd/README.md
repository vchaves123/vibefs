# os/netbsd

Vibe FS on NetBSD: the core's OS layer for the kernel and rump, the VFS hooks
(vfsops and vnodeops), `mount_vibefs` and `rump_vibefs`. The same code
becomes a rump component (`librumpfs_vibefs`, stage 4a) and a kernel module
(`vibefs.kmod`, stage 4b, in `vibefs_kmod/`).

## Files

| File | What it is |
|---|---|
| `vibefs_os_nb.c` | `core/vibefs_os.h` in the kernel: memory (`kmem`), locks (`mutex`, `rwlock`, `condvar`), threads (`kthread`), time (`nanotime`), random (`cprng`), messages (`printf`) and disks (`MAXPHYS` buffers straight to the disk's strategy routine, up to 16 per request, without the device buffer cache; `vn_rdwr` for an image in a file) |
| `vibefs_os_types.h` | OS layer types (mutex, rwlock, cond, thread) for the kernel |
| `include/` | `stdint.h`, `stddef.h` and `stdarg.h` that forward to `<sys/...>`: the core is written against the standard headers and the kernel does not have them |
| `vibefs_nb.h` | structures for the mount and the vnode's node; lock order |
| `vibefs_kmod/` | Makefile (`bsd.kmodule.mk`) of the `vibefs.kmod` module, with the same sources |
| `vibefs_vfsops.c` | `mount`, `unmount`, `root`, `statvfs`, `sync`, `vget`, `loadvnode`, `fhtovp`, `vptofh`, module |
| `vibefs_vnops.c` | vnode operations and the tables (normal, device, fifo) |
| `uapi/vibefs_args.h` | the argument of `mount(2)` (`struct vibefs_args`) |
| `mount_vibefs/` | `mount_vibefs(8)` (with the R25 disk scan) and the argument parser that `rump_vibefs` shares |
| `rump_vibefs/` | `rump_vibefs(8)`, in the style of `rump_ffs` |
| `librumpfs_vibefs/` | Makefile of the rump component |
| `Makefile.nbsrcs` | list of the core sources used in the kernel and in rump (everything except `vibefs_ctl.c`) |

## Building (needs NetBSD 11's `/usr/src`, with `sys` and the rump Makefiles)

Outside the NetBSD tree, with `USETOOLS=no` and an object directory of its
own. The portable Makefile at the root is still the one for the rest of the
project (`make`, `make test`) and does not touch this tree.

```sh
cd os/netbsd
mkdir -p /tmp/o/lib /tmp/o/mount /tmp/o/rump

# the rump component: needs the shared library (the static one loses the
# module constructor at link time and the mount returns ENODEV)
(cd librumpfs_vibefs && MAKEOBJDIR=/tmp/o/lib make USETOOLS=no MKPROFILE=no MKDEBUGLIB=no)

# mount_vibefs(8)
(cd mount_vibefs && MAKEOBJDIR=/tmp/o/mount make USETOOLS=no MKMAN=no)

# rump_vibefs(8): LIBVIBEFSDIR says where the freshly built lib is
(cd rump_vibefs && MAKEOBJDIR=/tmp/o/rump make USETOOLS=no MKMAN=no \
    LIBVIBEFSDIR=/tmp/o/lib)

export LD_LIBRARY_PATH=/tmp/o/lib   # so that rump_vibefs finds the module
```

`NETBSDSRCDIR` (default `/usr/src`) says where the system sources are.
With `make install` in each directory (as root) the programs go to
`/sbin/mount_vibefs` and `/usr/sbin/rump_vibefs`.

## Using

```sh
newfs_vibefs -n data -c 1g /var/tmp/vibefs.img        # from the portable Makefile
rump_vibefs /var/tmp/vibefs.img /mnt                  # in user space
umount /mnt

modload /path/vibefs.kmod                           # the kernel module
mount_vibefs /dev/wd1a /mnt                           # in the kernel
vnconfig vnd0 /var/tmp/vibefs.img                     # image: through vnd(4)
mount_vibefs /dev/vnd0d /mnt                          # the whole disk, not the wedge
sysctl vfs.vibefs                                     # mounts, vnodes, kmem
umount /mnt && modunload vibefs
mount_vibefs -o ro,degraded /dev/wd1a /mnt            # with disks missing
```

Several disks: `rump_vibefs d1.img d2.img /mnt` (all of them on the command line);
`mount_vibefs /dev/wd1a /mnt` finds the other disks of the same file
system by itself (label scan, like `vibefsctl scan`); `-o noscan`
turns that off and `-o dev=/dev/wd2a` adds one by hand. The kernel never scans:
it mounts exactly the list it receives.

Options: `ro`, `degraded`, `force`, `sysvgroups` (a new file takes the group of
whoever creates it, not the directory's), `noscan`, `dev=`, `cache=MiB`, `cachemin=`, `cachemax=`,
`sector=N`, `cio` (every file with concurrent I/O; per file, use
`vibefsctl cio on`) and those of `mount(8)` (`noatime`, `relatime`...).

## Testing (as root, on NetBSD)

```sh
# do the portable build (make) first, to have newfs_vibefs and vibefsdebug
sh tests/netbsd/test_rump_vibefs.sh build /tmp/o/rump/rump_vibefs

# NetBSD's tests/fs/vfs suite with vibefs (copied from /usr/src/tests/fs)
sh tests/netbsd/build_atf_vfs.sh /tmp/vfstest /tmp/o/lib
VIBEFS_NEWFS=$PWD/build/newfs_vibefs sh tests/netbsd/run_atf_vfs.sh /tmp/vfstest
```

Result on the development machine (NetBSD 11.1, amd64): 516 checks
from the first; the 74 `vibefs_*` cases of the second, including the 8 `t_rwtoro` ones.
`make test-rump` runs both, in that order.

### Kernel module

```sh
# build (outside the tree; needs /usr/src)
(cd os/netbsd/vibefs_kmod && MAKEOBJDIR=/tmp/o/kmod make USETOOLS=no MKMAN=no)
(cd os/netbsd/mount_vibefs && MAKEOBJDIR=/tmp/o/mount make USETOOLS=no MKMAN=no)

# as root; a defect in the module can stop the machine (use a VM)
# (a fourth argument, the path of rump_vibefs, adds the checks against it)
sh tests/netbsd/test_kmod_vibefs.sh build /tmp/o/kmod/vibefs.kmod /tmp/o/mount/mount_vibefs
VIBEFS_NATIVE=/tmp/o/mount/mount_vibefs sh tests/netbsd/test_rump_vibefs.sh build -
sh tests/netbsd/check_kmod_stack.sh
```

`make test-kmod` runs the first and the last. The first does `modload` and
`modunload` four times, mounts images through `vnd`, stresses them (`fsx_vibefs`,
`cp -R`, `tar`, `mv`, `mmap`), unmounts, remounts, checks with
`vibefsdebug check` and requires `vfs.vibefs.mounts`, `vnodes` and `kmem` to return to
zero.

## Limits of this stage

- Stack: the frame of each function in the module is limited to 2048 bytes (the build
  refuses more) and the deepest static chain of the call graph to 4608
  (`check_kmod_stack.sh`). Calls through pointers (disk I/O) and runtime
  usage have not been measured: `GENERIC` has no `KSTACK_CHECK`, `DIAGNOSTIC`
  or `LOCKDEBUG`, and the module tests ran without them.
- The `vibefsctl` channel (ioctl) does not exist on NetBSD, only the Linux socket.
- An image with GPT gets a wedge on `vnd`; mounting the whole disk and the
  wedge at the same time is not prevented. Mount only `vnd0d`.
- The ATF suite `tests/fs/vfs` is for rump; in the kernel,
  `test_rump_vibefs.sh` with `VIBEFS_NATIVE` applies.
- Read, write and mmap go through the page cache, with write-behind:
  without fsync, recent data can be lost in a crash, as in FFS. See
  "Cached write path" in the specification.
- `mount -u` from read-write to read-only (and the reverse) works
  (`mount_vibefs -o update,ro`, `-o update,rw`; `IMNT_CAN_RWTORO`). To
  read-only, a file open for writing or deleted and open gives `EBUSY` (as in
  ffs); to read-write, a degraded mount gives
  `EROFS`. See "Changing the mode of a mount" in the specification.
- The scan of real disks by `mount_vibefs` (several disks) has only been
  exercised with images on `vnd`.
- The time of a device or fifo node does not change with use.
- Permissions come only from the core (`vibefs_vfs_*`), without going through vnode
  `kauth` (secmodel, securelevel).
