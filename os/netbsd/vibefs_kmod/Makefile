#	Vibe FS as a loadable kernel module (vibefs.kmod), class VFS.
#
#	Built with bsd.kmodule.mk against the kernel sources of NetBSD 11
#	(NETBSDSRCDIR, /usr/src by default), out of the source tree: see
#	os/netbsd/README.md. The sources are the same as the rump
#	component's (librumpfs_vibefs); vibefs_ctl.c (grow and remove) is
#	also here, for vfs.vibefs.ctl.

VIBEFS=		${.CURDIR}/../../..

# S (the kernel source directory) is set by the Makefile.inc of the
# modules of the system; it is used here by hand so that this directory
# can live outside the NetBSD tree.
NETBSDSRCDIR?=	/usr/src
S=		${NETBSDSRCDIR}/sys
CPPFLAGS+=	-I${NETBSDSRCDIR}/common/include
USE_FORT=	no
WARNS?=		3

.include <bsd.own.mk>
.include "${.CURDIR}/../Makefile.nbsrcs"

.PATH:		${VIBEFS}/os/netbsd ${VIBEFS}/core

KMOD=		vibefs
SRCS=		vibefs_vfsops.c vibefs_vnops.c vibefs_os_nb.c vibefs_wb.c \
		${VIBEFS_CORE_SRCS} \
		vibefs_ctl.c

# The shims of <stdint.h>, <stddef.h> and <stdarg.h> come first: the core
# is written against the standard headers.
CPPFLAGS+=	-I${VIBEFS}/os/netbsd/include -I${VIBEFS}/os/netbsd \
		-I${VIBEFS}/os/netbsd/uapi -I${VIBEFS}/core
CPPFLAGS+=	-DVIBEFS_KERNEL

# The kernel stack is small (16 KiB on amd64, shared with the whole call
# chain): the frame of each function is limited (the kernel build allows 3584) and
# the sizes are left in the .su files for the check of tests/netbsd.
CFLAGS+=	-fstack-usage -Wstack-usage=${VIBEFS_STACKMAX}
VIBEFS_STACKMAX?=	2048

# The core is C11 and has no trouble with these, but it is not written in
# the style of the kernel tree; what is turned off here is style, not
# safety. The stack limit of the kernel build (3584 bytes a function) is
# kept: bsd.kmodule.mk sets it.
CWARNFLAGS+=	-Wno-missing-prototypes -Wno-shadow -Wno-cast-qual \
		-Wno-unused-parameter

.include <bsd.kmodule.mk>
