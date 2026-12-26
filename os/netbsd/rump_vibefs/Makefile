#	rump_vibefs(8): Vibe FS in user space through rump and puffs, out of
#	the source tree (see os/netbsd/README.md). It needs librumpfs_vibefs
#	(../librumpfs_vibefs) installed or on the library path: LDADD has
#	-L${LIBVIBEFSDIR} for the one just built.

VIBEFS=		${.CURDIR}/../../..

PROG=		rump_vibefs
MAN=		rump_vibefs.8
BINDIR?=	/usr/sbin

NETBSDSRCDIR?=	/usr/src
SRCS=		mount_vibefs.c rump_vibefs.c vibefs_user_hold.c

.PATH:		${VIBEFS}/os/netbsd/mount_vibefs ${VIBEFS}/os/user

CPPFLAGS+=	-I${VIBEFS}/os/netbsd/mount_vibefs -I${VIBEFS}/os/netbsd/uapi \
		-I${VIBEFS}/os/user -I${VIBEFS}/core -DMOUNT_NOMAIN -D_KERNTYPES
.ifdef LIBVIBEFSDIR
LDADD+=		-L${LIBVIBEFSDIR}
.endif
LDADD+=		-lrumpfs_vibefs -lrumpdev_disk -lrumpdev
LDADD+=		-lp2k -lukfs -lrumpvfs -lrumpvfs_nofifofs -lrump -lrumpuser \
		-lpuffs -lutil -lpthread
WARNS?=		4

.include <bsd.prog.mk>
