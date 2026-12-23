/* SPDX-License-Identifier: (GPL-2.0-only WITH Linux-syscall-note) OR Apache-2.0 */
/*
 * xcat_uapi.h -- the interface between xcat_kdrv.ko and nosd-xcat.
 *
 * ⚠ TWO COPIES: kmod/xcat/xcat_uapi.h and datapath/xcat/xcat_uapi.h. Each
 * package builds from its own source tree, so neither can include the other's.
 * They must stay byte-identical; XCAT_IOC_VERSION is how a mismatch shows up at
 * run time instead of as a misread structure.
 *
 * /dev/xcat. Any number of openers may use the register, SMI and FDB ioctls;
 * the CPU port belongs to the one that started it, and stops when that file
 * is closed.
 *
 *   ioctl   registers (paged access done in the kernel, under its lock),
 *           PHYs over the switch's SMI, the GPL init tables, the CPU port.
 *   read    one frame the chip sent the CPU: struct xcat_pkt, then the
 *           Ethernet frame with the DSA tag and the CRC removed. A frame
 *           that arrived 802.1Q-tagged gets its tag back.
 *   write   one frame to send: struct xcat_pkt naming the port, then the
 *           Ethernet frame. The kernel adds the FROM_CPU DSA tag.
 *
 * read and write need XCAT_IOC_CPU_START first, on the same file. read blocks
 * unless the file is non-blocking; poll reports POLLIN when a frame is waiting.
 */
#ifndef XCAT_UAPI_H
#define XCAT_UAPI_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define XCAT_ABI_VERSION 5

struct xcat_reg {
	__u32 addr;		/* chip address, e.g. 0x0a800010 */
	__u32 val;
};

struct xcat_smi {
	__u32 bus;		/* 0: SMI0 (copper PHYs), 1: SMI1 (uplink PHYs) */
	__u32 phy;
	__u32 reg;
	__u32 val;
};

/* What XCAT_IOC_INIT applies. */
#define XCAT_INIT_NETWORK 1	/* network ports: global config + QSGMII lanes */
#define XCAT_INIT_STACK   2	/* stacking ports 26/27 at 1.25G, their MACs */
#define XCAT_INIT_SDMA    3	/* CPU port DMA: decode windows, scheduler, byte order */

/* A static FDB entry sending frames for mac in VLAN vid to the CPU (port 63),
 * as the GPL HAL's setCPUAddressInMACTAble writes one. Without it a frame
 * addressed to an interface's own MAC is bridged as unknown unicast and never
 * reaches the CPU: ARP works, everything after it does not.
 *
 * XCAT_FDB_ROUTE makes it a router MAC: the DA-route bit set (the GPL HAL's
 * mvBrgTeachNewAddress, message word 2 bit 30), so the router engine looks
 * up IPv4 frames sent to it, and the DA command forward rather than trap,
 * since a trap takes the frame to the CPU ahead of the router. Frames the
 * router does not take still reach the CPU, by the entry's port.
 *
 * A multicast mac is taken without XCAT_FDB_ROUTE: its frames are trapped to
 * the CPU in vid (IS-IS's 09:00:2b:00:00:05, which nothing else traps). */
#define XCAT_FDB_ROUTE 1u

struct xcat_fdb {
	__u8  mac[6];
	__u16 vid;
	__u32 flags;		/* XCAT_FDB_* */
};

struct xcat_pkt {
	__u16 port;		/* ASIC port */
	__u16 len;		/* bytes of Ethernet frame after this header */
	__u16 vid;		/* read: the VLAN the chip classified it into;
				 * write: the VLAN the FROM_CPU tag carries (0 = 1).
				 * A port that is not a member of the tag's VLAN
				 * drops the frame at egress filtering. */
	__u16 flags;		/* XCAT_PKT_* */
};

/*
 * read: the frame arrived 802.1Q-tagged; its tag has been put back.
 * write: the port sends it tagged with vid (the FROM_CPU tag's TrgTagged).
 */
#define XCAT_PKT_TAGGED  0x0001

#define XCAT_IOC_VERSION   _IOR('X', 0, __u32)
#define XCAT_IOC_REG_READ  _IOWR('X', 1, struct xcat_reg)
#define XCAT_IOC_REG_WRITE _IOW('X', 2, struct xcat_reg)
#define XCAT_IOC_SMI_READ  _IOWR('X', 3, struct xcat_smi)
#define XCAT_IOC_SMI_WRITE _IOW('X', 4, struct xcat_smi)
#define XCAT_IOC_INIT      _IOW('X', 5, __u32)
/* Arg: the device number the chip was given (global control 0x58), which the
 * FROM_CPU tag must carry or the chip discards what the CPU sends. */
#define XCAT_IOC_CPU_START _IOW('X', 6, __u32)
#define XCAT_IOC_FDB_CPU   _IOW('X', 7, struct xcat_fdb)

#endif
