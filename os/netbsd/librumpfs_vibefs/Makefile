#	Vibe FS as a rump kernel component: librumpfs_vibefs.
#
#	Built with the rump Makefiles of the NetBSD source tree (see
#	os/netbsd/README.md): the same sources are the kernel module
#	in os/netbsd/vibefs_kmod. The core is the portable one in ../../../core;
#	vibefs_ctl.c (grow and remove) is here too: vfsops.c has the
#	channel vfs.vibefs.ctl. Scan and recreate are for user space (VIBEFS_KERNEL).

VIBEFS=		${.CURDIR}/../../..

.PATH:		${VIBEFS}/os/netbsd ${VIBEFS}/core

.include "${.CURDIR}/../Makefile.nbsrcs"

# Out of the NetBSD tree: where the sources of the system are.
NETBSDSRCDIR?=	/usr/src
RUMPTOP?=	${NETBSDSRCDIR}/sys/rump
.include "${RUMPTOP}/Makefile.rump"

LIB=		rumpfs_vibefs

SRCS=		vibefs_vfsops.c vibefs_vnops.c vibefs_os_nb.c vibefs_wb.c \
		${VIBEFS_CORE_SRCS} \
		vibefs_ctl.c

# The shims of <stdint.h>, <stddef.h> and <stdarg.h> come first: the core
# is written against the standard headers.
CPPFLAGS+=	-I${VIBEFS}/os/netbsd/include -I${VIBEFS}/os/netbsd -I${VIBEFS}/os/netbsd/uapi \
		-I${VIBEFS}/core
CPPFLAGS+=	-DVIBEFS_KERNEL
# Served to the host through p2k (vibefs_vnops.c); the rump Makefiles do
# not define _RUMPKERNEL on every architecture.
CPPFLAGS+=	-DVIBEFS_RUMP

# The core is C11 and has no trouble with these, but it is not written
# in the style of the kernel tree; what is turned off here is style, not
# safety.
CWARNFLAGS+=	-Wno-missing-prototypes -Wno-shadow -Wno-cast-qual \
		-Wno-unused-parameter

.include <bsd.lib.mk>
.include <bsd.klinks.mk>
