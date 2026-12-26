# os/

Thin operating system layers below the core: block I/O,
locks, memory, time, threads and random numbers.

- `user/`: user space (POSIX), on an image file or disk.
  Used by the tools, the tests and the FUSE driver.
- `fuse/`: Linux FUSE driver.
- `netbsd/`: OS layer, `vfsops` and `vnodeops` for NetBSD (kernel and rump),
  `mount_vibefs`, `rump_vibefs` and the build instructions against `/usr/src`
  (`os/netbsd/README.md`). It has its own BSD Makefiles: the root Makefile
  does not use them.
