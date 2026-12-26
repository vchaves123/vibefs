#	mount_vibefs(8) for NetBSD, out of the source tree: see
#	os/netbsd/README.md. Links the core and the user-space layer
#	(device access, scan) into the program.

VIBEFS=		${.CURDIR}/../../..

.include "${.CURDIR}/../Makefile.nbsrcs"

PROG=		mount_vibefs
MAN=		mount_vibefs.8
BINDIR?=	/sbin

SRCS=		mount_vibefs.c vibefs_ctl.c vibefs_os_user.c \
		vibefs_user_dev.c vibefs_user_hold.c ${VIBEFS_CORE_SRCS}

.PATH:		${VIBEFS}/os/netbsd/mount_vibefs ${VIBEFS}/os/user ${VIBEFS}/core

# The user-space layer has its own vibefs_os_types.h; the one of the
# kernel layer is not on the path.
CPPFLAGS+=	-I${VIBEFS}/os/netbsd/mount_vibefs -I${VIBEFS}/os/netbsd/uapi \
		-I${VIBEFS}/os/user -I${VIBEFS}/core \
		-D_FILE_OFFSET_BITS=64
CPPFLAGS+=	-I${.CURDIR}
COPTS+=		-std=gnu11
LDADD+=		-lutil -lpthread
DPADD+=		${LIBUTIL} ${LIBPTHREAD}
WARNS?=		4

.include <bsd.prog.mk>
