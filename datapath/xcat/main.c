/* SPDX-License-Identifier: Apache-2.0 */
/*
 * nosd-xcat -- the datapath daemon for Prestera xCat boards (the Juniper
 * EX2200-C-12T-2G).
 *
 * The chip work that comes from GPL sources -- register access, the PHY
 * management bus, Marvell's chip bring-up tables and the CPU port's DMA --
 * is in the kernel module xcat_kdrv, behind /dev/xcat. This daemon is the
 * policy above it: what each port's PHY and MAC are set to, which ports are
 * bridged, which frames reach the CPU, and one Linux interface per
 * front-panel port. Every setting below was measured on the hardware, from a
 * cold chip; the comments say what each one does and what happens without it.
 *
 * Each front-panel port is a routed port: it has a VLAN of its own
 * (tap_<name>=<asic port>:<vid> in config/ports.conf, 1001 upwards), so the
 * chip switches nothing between ports, and a tap, so Linux sees what the
 * chip sends the CPU (ARP and neighbour discovery, LLDP, frames for the
 * CPU's own addresses, packets the chip cannot route) and can send out of
 * any one port. route.c mirrors the kernel's IPv4 and IPv6 routes into the
 * chip's router. A port listed without a VLAN is bridged in VLAN 1, which
 * is how the board first came up.
 *
 *   nosd-xcat --probe   is the module there, and is the chip what it should be
 *   nosd-xcat --ports   bring the chip and ports up, report link, exit
 *   nosd-xcat           bring up and serve
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <linux/if_tun.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#include "props.h"
#include "xcat.h"
#include "lldp.h"
#include "rstp.h"
#include "tapbridge.h"
#include "xcat_uapi.h"

#define TAG "nosd-xcat"

static const char *const datapath_conf[] = {
	"/etc/nosaic",
	NOSAIC_CONFIG_DIR,
};

static int xfd = -1;

/* ----- chip access through /dev/xcat ------------------------------------- */

static uint32_t rd(uint32_t addr)
{
	struct xcat_reg r = { .addr = addr };

	if (ioctl(xfd, XCAT_IOC_REG_READ, &r) < 0) {
		fprintf(stderr, TAG ": read %#010x: %s\n", addr, strerror(errno));
		return 0;
	}
	return r.val;
}

static void wr(uint32_t addr, uint32_t val)
{
	struct xcat_reg r = { .addr = addr, .val = val };

	if (ioctl(xfd, XCAT_IOC_REG_WRITE, &r) < 0)
		fprintf(stderr, TAG ": write %#010x: %s\n", addr, strerror(errno));
}

static void rmw(uint32_t addr, uint32_t clear, uint32_t set)
{
	wr(addr, (rd(addr) & ~clear) | set);
}

static int smi_rd(int bus, int phy, int reg, uint16_t *val)
{
	struct xcat_smi s = { .bus = bus, .phy = phy, .reg = reg };

	if (ioctl(xfd, XCAT_IOC_SMI_READ, &s) < 0)
		return -1;
	*val = s.val;
	return 0;
}

static void smi_wr(int bus, int phy, int reg, uint16_t val)
{
	struct xcat_smi s = { .bus = bus, .phy = phy, .reg = reg, .val = val };

	if (ioctl(xfd, XCAT_IOC_SMI_WRITE, &s) < 0)
		fprintf(stderr, TAG ": smi%d phy %d reg %d: %s\n", bus, phy, reg,
			strerror(errno));
}

/* Marvell PHYs keep most registers on pages, selected by register 22. Every
 * helper here leaves page 0 selected, which is what a reader assumes. */
#define PHY_PAGE 22

static void phy_wr(int bus, int phy, int page, int reg, uint16_t val)
{
	smi_wr(bus, phy, PHY_PAGE, page);
	smi_wr(bus, phy, reg, val);
	smi_wr(bus, phy, PHY_PAGE, 0);
}

/* Set the field [bit+len-1:bit] of a paged register. */
static void phy_field(int bus, int phy, int page, int reg, int bit, int len,
		      uint16_t val)
{
	uint16_t v = 0, m = ((1u << len) - 1) << bit;

	smi_wr(bus, phy, PHY_PAGE, page);
	if (smi_rd(bus, phy, reg, &v) == 0)
		smi_wr(bus, phy, reg, (v & ~m) | ((val << bit) & m));
	smi_wr(bus, phy, PHY_PAGE, 0);
}

static int init(unsigned what)
{
	if (ioctl(xfd, XCAT_IOC_INIT, what) < 0) {
		fprintf(stderr, TAG ": init %u: %s\n", what, strerror(errno));
		return -1;
	}
	return 0;
}

/* ----- the board ------------------------------------------------------------ */

/*
 * ASIC ports. The twelve copper ports are 0-11, each behind one port of
 * three quad 88E1540-class PHYs on SMI0, PHY address = port + 4. The two
 * uplinks are stacking ports 26 and 27, each behind a combo PHY on SMI1:
 * the external (front-panel) halves at addresses 5 and 7, with 4 and 6 their
 * internal partners. Front-panel names are in the properties (tap_*).
 */
#define NCOPPER       12
#define UPLINK0       26
#define UPLINK1       27
#define COPPER_PHY(p) ((p) + 4)

#define MAC_REG(p, off)   (0x0a800000u + (uint32_t)(p) * 0x400 + (off))
#define MAC_CTRL2         0x08
#define MAC_AN_CFG        0x0c
#define MAC_STATUS        0x10
#define MAC_STATUS_LINK   (1u << 0)

#define GLOBAL_CTRL       0x58		/* device number in [8:4] */
#define DEVNUM            0
#define BRIDGE_GLOBAL0    0x02040000	/* [7] ARP broadcast: mirror to CPU;
					 * [5] IEEE reserved multicast commands on;
					 * [11] IPv6, [23] IPv4 link-local
					 * multicast to the CPU (LLMC_V6_ON,
					 * LLMC_V4_ON, below) */
/*
 * IEEE reserved multicast (01:80:c2:00:00:pp, pp < 0x10), one 2-bit command
 * per pp, pp = 0 in bits 1:0: 0 forward, 2 trap to the CPU. Measured from a
 * cold chip: LACP (pp 0x02) and LLDP (pp 0x0e) reach the CPU 5 of 5 with
 * both this and BRIDGE_GLOBAL0 bit 5 set, and 0 of 5 with either alone.
 */
#define RSVD_MC_CMD       0x02000800
#define RSVD_MC_TRAP(pp)  (2u << (2 * (pp)))
/*
 * The same table goes on: pp 0x10-0x1f in the next word, 0x1000 on, with the
 * same encoding plus 1, mirror to the CPU. Measured: IS-IS's 01:80:c2:00:00:14
 * and :15 (all level 1 and all level 2 ISs) reach the CPU 10 of 10 with mirror
 * set and 0 of 10 without. Mirrored, so a bridged VLAN still floods them.
 */
#define RSVD_MC_CMD_HI    0x02001800
#define RSVD_MC_MIRROR(pp) (1u << (2 * ((pp) & 15)))
/*
 * Link-local multicast to the CPU: 224.0.0.x and ff02::x, one enable bit per
 * x (x = 0 is bit 0 of the first word; 32 per word, words 0x1000 apart), and
 * one global bit per family in BRIDGE_GLOBAL0. Measured with OSPF hellos
 * (224.0.0.5, ff02::5) on ge-0/0/0: none of them reach the CPU in 30 s with
 * the global bit and not the address, or the address and not the global bit;
 * with both, every one does. IPv6 needs a third: the VLAN's IPv6 control to
 * the CPU (word 3 bit 7), as IPv4 needs word 0 bit 18. The frames are
 * mirrored, so a bridged VLAN's other members still get them.
 *
 * On: OSPF (5, 6), RIP and RIPng (9), PIM (13) and VRRP (18), in both
 * families. Measured with OSPF; the others are the same table, one bit each.
 */
#define LLMC_V4_ON        (1u << 23)	/* in BRIDGE_GLOBAL0 */
#define LLMC_V6_ON        (1u << 11)	/* in BRIDGE_GLOBAL0 */
#define LLMC_V4(x)        (0x02020800u + ((uint32_t)(x) >> 5) * 0x1000)
#define LLMC_V6(x)        (0x02028800u + ((uint32_t)(x) >> 5) * 0x1000)
#define LLMC_BIT(x)       (1u << ((x) & 31))
#define LLMC_GROUPS       (LLMC_BIT(5) | LLMC_BIT(6) | LLMC_BIT(9) | LLMC_BIT(13) | LLMC_BIT(18))
#define CASCADE_CFG       0x0f000004	/* bit P: stacking port P (24-27) is a cascade port */
/*
 * VLAN entries: 0x0a200000 + 0x20 per VID.
 *
 * WRITTEN WHOLE, WORDS IN ORDER. A word written on its own commits the entry
 * with whatever the table's write buffer last held: writing word 3 of VLAN 1
 * alone, after another VLAN's entry had been written, zeroed VLAN 1's words
 * 0-2 and with them every member and the valid bit.
 *
 * A port's pair is member then tagged: ports 0-26 from bit 24, two each;
 * port 27 at bit 119 (word 3 bit 23) on this revision of the chip -- measured,
 * flooding reaches port 27 with that bit and not without it. The GPL HAL's
 * 104 is the bottom of the flood VIDX field (word 3 bits 19:8, 0xfff = flood
 * to the VLAN's members), and 24 + 2*27 = 78 is the IPv4 unicast route
 * enable (word 2 bit 14).
 *
 * Word 0 for a VLAN of ours: valid (0), bit 1 as reset VLAN 1 has it, the CPU
 * a member (2) so it can send into the VLAN and hear what is flooded, and IPv4
 * control to the CPU (18), without which ARP never leaves the VLAN for the CPU.
 * Word 3 bit 7 is the IPv6 one, without which ff02::5 never does (above).
 */
#define VLAN_ENTRY(v)     (0x0a200000u + (uint32_t)(v) * 0x20)
#define VLAN_WORDS        8
#define VLAN_W0_OURS      0x00040007u
#define VLAN_W2_IPV4UC    (1u << 14)
#define VLAN_W2_IPV6UC    (1u << 16)	/* measured, findings/210 */
#define VLAN_W3_IPV6CTRL  (1u << 7)
#define VLAN_W3_OURS      (0x000fff02u | VLAN_W3_IPV6CTRL)	/* flood VIDX 0xfff, as reset */

/* The port VLAN table: 4 words per port, PVID in word 0 bits 26:15. It too
 * commits on its last word, so it is written whole. */
#define PORT_VLAN(p)      (0x0c001000u + (uint32_t)(p) * 0x10)
#define PVID_MASK         0x07ff8000u

static void vlan_read(int vid, uint32_t w[VLAN_WORDS])
{
	int i;

	for (i = 0; i < VLAN_WORDS; i++)
		w[i] = rd(VLAN_ENTRY(vid) + 4 * i);
}

static void vlan_write(int vid, const uint32_t w[VLAN_WORDS])
{
	int i;

	for (i = 0; i < VLAN_WORDS; i++)
		wr(VLAN_ENTRY(vid) + 4 * i, w[i]);
}

static int vlan_port_bit(int port)
{
	return port == 27 ? 119 : 24 + 2 * port;
}

static void vlan_member(uint32_t w[VLAN_WORDS], int port, int on)
{
	int b = vlan_port_bit(port);

	w[b / 32] &= ~(3u << (b % 32));		/* member and tagged */
	if (on)
		w[b / 32] |= 1u << (b % 32);	/* member, untagged */
}

static void vlan1_add_untagged(int port)
{
	uint32_t w[VLAN_WORDS];

	vlan_read(1, w);
	vlan_member(w, port, 1);
	vlan_write(1, w);
}

void xcat_port_pvid(int port, int vid)
{
	uint32_t w[4];
	int i;

	for (i = 0; i < 4; i++)
		w[i] = rd(PORT_VLAN(port) + 4 * i);
	w[0] = (w[0] & ~PVID_MASK) | (uint32_t)vid << 15;
	for (i = 0; i < 4; i++)
		wr(PORT_VLAN(port) + 4 * i, w[i]);
}

/*
 * Network ports, after the module's GPL bring-up of the chip and its lanes.
 */
static void copper_up(void)
{
	int p;

	/*
	 * The device number, which every FROM_CPU tag must match or the chip
	 * drops what the CPU sends. It resets to 1; any number works as long
	 * as the tag agrees. The module is told at CPU-port start.
	 */
	rmw(GLOBAL_CTRL, 0x1f << 4, DEVNUM << 4);

	/*
	 * ARP to the CPU. Without these, Linux never hears an ARP request, so
	 * it never answers one, and every port looks dead from outside:
	 * bridge global config bit 7 mirrors ARP broadcasts to the CPU, and VLAN
	 * 1's IPv4-control-to-CPU bit (word 0 bit 18) lets them out of the VLAN.
	 */
	rmw(BRIDGE_GLOBAL0, 0, 1u << 7);

	/* LACP and LLDP to the CPU, for the host's own daemons, and BPDUs for
	 * the spanning tree (vlan.c): measured, a BPDU reaches the CPU 5 of 5
	 * with this and is otherwise dropped, also from a port that is blocking
	 * (findings/213). */
	wr(RSVD_MC_CMD, RSVD_MC_TRAP(0x00) | RSVD_MC_TRAP(0x02) | RSVD_MC_TRAP(0x0e));
	rmw(BRIDGE_GLOBAL0, 0, 1u << 5);
	{
		uint32_t w[VLAN_WORDS];

		vlan_read(1, w);
		w[0] |= 1u << 18;
		w[3] |= VLAN_W3_IPV6CTRL;
		vlan_write(1, w);
	}

	/* IS-IS's L1 and L2 PDUs, and the routing protocols' link-local groups
	 * (RSVD_MC_CMD_HI, LLMC_ above). */
	wr(RSVD_MC_CMD_HI, RSVD_MC_MIRROR(0x14) | RSVD_MC_MIRROR(0x15));
	wr(LLMC_V4(0), LLMC_GROUPS);
	wr(LLMC_V6(0), LLMC_GROUPS);
	rmw(BRIDGE_GLOBAL0, 0, LLMC_V4_ON | LLMC_V6_ON);

	/*
	 * Each copper PHY: power up and restart auto-negotiation on the copper
	 * side (page 0), then turn on in-band auto-negotiation on its QSGMII side
	 * (page 4), which resets off. Without the second the PHY links on the
	 * wire and the MAC never hears about it.
	 */
	for (p = 0; p < NCOPPER; p++) {
		phy_wr(0, COPPER_PHY(p), 0, 0, 0x1340);
		phy_wr(0, COPPER_PHY(p), 4, 0, 0x1340);
	}

	/*
	 * MAC auto-negotiation config: in-band auto-negotiation on (bit 2) and
	 * its bypass off (bit 3). At reset (0xb0e8) a port takes link from a
	 * PHY with a far end, but never from one in loopback or one whose far
	 * end came up later.
	 */
	for (p = 0; p < NCOPPER; p++)
		wr(MAC_REG(p, MAC_AN_CFG), 0xb0e4);
}

/*
 * The uplinks, after the module's GPL bring-up of their lanes.
 */
static void uplinks_up(void)
{
	static const int up[] = { UPLINK0, UPLINK1 };
	int i, a;

	/* Stacking ports come up as cascade ports, which expect a DSA tag on
	 * every frame and put one on everything they send: the far end sees
	 * garbage. Front-panel ports are not cascade ports. */
	rmw(CASCADE_CFG, (1u << up[0]) | (1u << up[1]), 0);

	/* VLAN 1 at reset has 26 but not 27. Both, untagged. */
	for (i = 0; i < 2; i++)
		vlan1_add_untagged(up[i]);

	for (i = 0; i < 2; i++)
		wr(MAC_REG(up[i], MAC_AN_CFG), 0xb0e4);

	/*
	 * The combo PHYs on SMI1. Measured one setting at a time from a cold
	 * chip, through the PHY's own copper loopback: each of the four
	 * vendor-specific settings below is needed, in this order, and the
	 * PHY passes nothing without any one of them.
	 *
	 *  1. Power up and restart auto-negotiation, pages 0 and 4 (all four).
	 *  2. Mode (page 18 register 20) 0, with its reset bit, on the
	 *     external halves. They reset to mode 5.
	 *  3. Page 4 register 0: reset, auto-negotiation on, power-down off
	 *     (they reset powered down, 0x1940). This applies 2.
	 *  4. Page 4 register 27, bit 14 and bits 1:0 = 3, external halves:
	 *     with these the MAC gets link.
	 *  5. Page 18 register 27 bit 13 = 0 (all four): with it, frames.
	 */
	for (a = 4; a <= 7; a++) {
		phy_wr(1, a, 0, 0, 0x1340);
		phy_wr(1, a, 4, 0, 0x1340);
	}
	for (a = 5; a <= 7; a += 2)
		phy_wr(1, a, 18, 20, 0x8000);
	for (a = 4; a <= 7; a++) {
		uint16_t v = 0;

		smi_wr(1, a, PHY_PAGE, 4);
		if (smi_rd(1, a, 0, &v) == 0)
			smi_wr(1, a, 0, (v | 0x9000) & ~0x0800);
		smi_wr(1, a, PHY_PAGE, 0);
	}
	for (a = 5; a <= 7; a += 2) {
		phy_field(1, a, 4, 27, 14, 1, 1);
		phy_field(1, a, 4, 27, 0, 2, 3);
	}
	for (a = 4; a <= 7; a++)
		phy_field(1, a, 18, 27, 13, 1, 0);
}

static int bring_up(void)
{
	if (init(XCAT_INIT_NETWORK) || init(XCAT_INIT_SDMA))
		return -1;
	copper_up();
	if (init(XCAT_INIT_STACK))
		return -1;
	uplinks_up();
	return 0;
}

static void report_ports(void)
{
	int p;

	printf("ports       ");
	for (p = 0; p < NCOPPER; p++)
		printf(" %d=%s", p, rd(MAC_REG(p, MAC_STATUS)) & MAC_STATUS_LINK ? "up" : "-");
	printf(" %d=%s %d=%s\n",
	       UPLINK0, rd(MAC_REG(UPLINK0, MAC_STATUS)) & MAC_STATUS_LINK ? "up" : "-",
	       UPLINK1, rd(MAC_REG(UPLINK1, MAC_STATUS)) & MAC_STATUS_LINK ? "up" : "-");
}

/* ----- the module ------------------------------------------------------------ */

static int open_chip(void)
{
	uint32_t ver = 0;
	struct stat st;

	if (stat("/dev/xcat", &st) != 0) {
		/* Loaded on demand. A failure here is reported by the open. */
		if (system("modprobe xcat_kdrv 2>/dev/null") != 0)
			fprintf(stderr, TAG ": modprobe xcat_kdrv failed\n");
	}
	xfd = open("/dev/xcat", O_RDWR | O_NONBLOCK);
	if (xfd < 0) {
		fprintf(stderr, TAG ": /dev/xcat: %s (is xcat_kdrv loaded?)\n",
			strerror(errno));
		return -1;
	}
	if (ioctl(xfd, XCAT_IOC_VERSION, &ver) < 0 || ver != XCAT_ABI_VERSION) {
		fprintf(stderr, TAG ": xcat_kdrv speaks ABI %u, this is %u: rebuild "
			"the two together\n", ver, XCAT_ABI_VERSION);
		return -1;
	}
	return 0;
}

static int probe(void)
{
	/* Device id register: [19:4] device, [3:0] revision. The family is
	 * the device's [15:10]: 0x37 is xCat (mvPrestera.h). */
	uint32_t id = rd(0x4c), vendor = rd(0x50);
	unsigned dev = (id >> 4) & 0xffff, family = dev >> 10;

	printf("module       xcat_kdrv, ABI %u\n", XCAT_ABI_VERSION);
	printf("chip         device %#06x rev %u, family %#x, vendor %#x%s\n", dev,
	       id & 0xf, family, vendor & 0xffff,
	       family == 0x37 ? " (xCat)" : "  ** not xCat **");
	report_ports();
	return family == 0x37 ? 0 : 1;
}

/* ----- taps ---------------------------------------------------------------- */

#define MAXTAP 32

struct tap {
	char name[IFNAMSIZ];
	int port, fd;
	int vid;			/* its VLAN: its own, or 1 */
	int carrier;
	volatile int admin;		/* set by the socket thread */
	unsigned char mac[6];		/* the one the chip sends to the CPU */
	unsigned long rx, tx, txdrop;
};

static struct tap taps[MAXTAP];
static int ntap, tap_of_port[64];
static unsigned long st_unmapped;

/*
 * A stable address and the interface up, as tapbridge.c does for the
 * Broadcom boards: 02, the low four bytes of the switch's own address
 * (tap_mac_base, else /run/nosaic/base_mac), then 0x50 + the tap's index.
 * Left to the tun driver the address is random each boot, which would move
 * the router's MAC under its neighbours; and a tap left down drops every frame
 * written to it, which looks exactly like a dead datapath.
 */
static void tap_address(struct tap *t, int index)
{
	const char *base = nosaic_props_get("tap_mac_base");
	static char derived[32];
	static int warned;
	unsigned b[6];
	struct ifreq ifr;
	int s = socket(AF_INET, SOCK_DGRAM, 0);

	if (s < 0)
		return;
	if (base == NULL) {
		FILE *f = fopen("/run/nosaic/base_mac", "r");

		if (f != NULL) {
			if (fgets(derived, sizeof(derived), f) != NULL)
				base = derived;
			fclose(f);
		}
	}
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, IFNAMSIZ, "%s", t->name);
	ifr.ifr_hwaddr.sa_family = ARPHRD_ETHER;
	ifr.ifr_hwaddr.sa_data[0] = 0x02;
	if (base != NULL && sscanf(base, "%x:%x:%x:%x:%x:%x",
				   &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) == 6) {
		ifr.ifr_hwaddr.sa_data[1] = (char)b[2];
		ifr.ifr_hwaddr.sa_data[2] = (char)b[3];
		ifr.ifr_hwaddr.sa_data[3] = (char)b[4];
		ifr.ifr_hwaddr.sa_data[4] = (char)b[5];
	} else if (!warned) {
		warned = 1;
		fprintf(stderr, TAG ": no tap_mac_base and nothing in /run/nosaic/base_mac, "
			"so tap addresses are 02:00:00:00:00:xx, the same on every NOSaic "
			"switch\n");
	}
	ifr.ifr_hwaddr.sa_data[5] = (char)(0x50 + index);
	if (ioctl(s, SIOCSIFHWADDR, &ifr) < 0)
		fprintf(stderr, TAG ": %s: address: %s\n", t->name, strerror(errno));

	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, IFNAMSIZ, "%s", t->name);
	if (ioctl(s, SIOCGIFFLAGS, &ifr) == 0) {
		ifr.ifr_flags |= IFF_UP;
		if (ioctl(s, SIOCSIFFLAGS, &ifr) < 0)
			fprintf(stderr, TAG ": %s: up: %s\n", t->name, strerror(errno));
	}
	close(s);
}

static int tun_open(const char *name)
{
	struct ifreq ifr;
	int fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK);

	if (fd < 0 && errno == ENOENT) {
		mkdir("/dev/net", 0755);
		mknod("/dev/net/tun", S_IFCHR | 0666, makedev(10, 200));
		fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK);
	}
	if (fd < 0) {
		fprintf(stderr, TAG ": /dev/net/tun: %s\n", strerror(errno));
		return -1;
	}
	memset(&ifr, 0, sizeof(ifr));
	ifr.ifr_flags = IFF_TAP | IFF_NO_PI;
	snprintf(ifr.ifr_name, IFNAMSIZ, "%s", name);
	if (ioctl(fd, TUNSETIFF, &ifr) < 0) {
		fprintf(stderr, TAG ": tap %s: %s\n", name, strerror(errno));
		close(fd);
		return -1;
	}
	return fd;
}

static int tap_open(struct tap *t)
{
	int fd = tun_open(t->name);

	if (fd < 0)
		return -1;
	t->fd = fd;
	t->carrier = -1;
	t->admin = 1;			/* bring_up() left every port up */
	tap_address(t, ntap);
	return 0;
}

/*
 * An SVI's tap (vlan.c): the same address scheme, numbered after the ports'
 * (0x50 + MAXTAP + index), up and with no carrier until a member has link.
 */
int xcat_tap_create(const char *name, int index, int *fd, unsigned char mac[6])
{
	struct tap t;
	struct ifreq ifr;
	int s, off = 0;

	memset(&t, 0, sizeof(t));
	snprintf(t.name, sizeof(t.name), "%s", name);
	if ((t.fd = tun_open(name)) < 0)
		return -1;
	ioctl(t.fd, TUNSETCARRIER, &off);
	tap_address(&t, MAXTAP + index);
	memset(mac, 0, 6);
	if ((s = socket(AF_INET, SOCK_DGRAM, 0)) >= 0) {
		memset(&ifr, 0, sizeof(ifr));
		snprintf(ifr.ifr_name, IFNAMSIZ, "%s", name);
		if (ioctl(s, SIOCGIFHWADDR, &ifr) == 0)
			memcpy(mac, ifr.ifr_hwaddr.sa_data, 6);
		close(s);
	}
	*fd = t.fd;
	return 0;
}

/* tap_<name>=<asic port>[:<vlan>], as the other datapaths declare theirs. */
static int taps_from_props(void)
{
	int i;

	for (i = 0; i < 64; i++)
		tap_of_port[i] = -1;
	for (i = 0; i < nosaic_props_count() && ntap < MAXTAP; i++) {
		const char *name = nosaic_props_name(i), *val = nosaic_props_value(i);
		struct tap *t = &taps[ntap];

		if (!name || strncmp(name, "tap_", 4) != 0 || !val)
			continue;
		if (strlen(name + 4) >= sizeof(t->name)) {
			fprintf(stderr, TAG ": %s: longer than an interface name can be\n", name);
			continue;
		}
		memcpy(t->name, name + 4, strlen(name + 4) + 1);
		t->port = atoi(val);
		t->vid = strchr(val, ':') ? atoi(strchr(val, ':') + 1) : 1;
		if (t->vid < 1 || t->vid > 4094) {
			fprintf(stderr, TAG ": %s: VLAN %s is not usable\n", name, val);
			continue;
		}
		if (t->port < 0 || t->port > 63 || tap_of_port[t->port] >= 0) {
			fprintf(stderr, TAG ": %s: port %s is not usable\n", name, val);
			continue;
		}
		if (tap_open(t) != 0)
			return -1;
		tap_of_port[t->port] = ntap++;
	}
	return ntap;
}

/*
 * A routed port alone in its own VLAN, as on every NOSaic board: the port,
 * untagged, and the CPU, with that VLAN as the port's PVID. Without it the
 * chip bridges every front-panel port in VLAN 1, so routed interfaces share
 * one broadcast domain and a single loop anywhere floods them all. Ports
 * declared without a VLAN stay in VLAN 1, bridged as before.
 */
static void vlans_build(void)
{
	uint32_t w[VLAN_WORDS];
	int i, j;

	vlan_read(1, w);
	for (i = 0; i < ntap; i++)
		vlan_member(w, taps[i].port, taps[i].vid == 1);
	w[2] |= VLAN_W2_IPV4UC | VLAN_W2_IPV6UC;
	vlan_write(1, w);

	for (i = 0; i < ntap; i++) {
		uint32_t e[VLAN_WORDS] = { VLAN_W0_OURS, 0, VLAN_W2_IPV4UC | VLAN_W2_IPV6UC, VLAN_W3_OURS };

		if (taps[i].vid == 1)
			continue;
		for (j = 0; j < i; j++)
			if (taps[j].vid == taps[i].vid)
				break;
		if (j < i)
			continue;		/* written with the first of its ports */
		for (j = i; j < ntap; j++)
			if (taps[j].vid == taps[i].vid)
				vlan_member(e, taps[j].port, 1);
		vlan_write(taps[i].vid, e);
	}
	for (i = 0; i < ntap; i++)
		if (taps[i].vid != 1)
			xcat_port_pvid(taps[i].port, taps[i].vid);
}

int xcat_port_vid(int asic)
{
	return asic >= 0 && asic < 64 && tap_of_port[asic] >= 0 ? taps[tap_of_port[asic]].vid : 1;
}

/* For vlan.c: an SVI's address to the CPU in its VLAN, bridged there (no
 * route flag: the CPU routes for an SVI). */
int xcat_fdb_cpu(const unsigned char mac[6], int vid)
{
	struct xcat_fdb e = { .vid = (uint16_t)vid };

	memcpy(e.mac, mac, 6);
	return ioctl(xfd, XCAT_IOC_FDB_CPU, &e) == 0 ? 0 : -1;
}

/*
 * FDB actions, measured (findings/213). 0x06000004: [0] actions on, [1]
 * trigger (the chip clears it when done), [2] triggered rather than automatic,
 * [4:3] 0 age and remove, 2 delete; [10:5] the aging time in 10 s units (30
 * as reset: 300 s). 0x06000008: VLAN [19:8] and its mask [31:20]. 0x06000020:
 * port/trunk [6:0] and mask [13:7], is-trunk [14] and mask [15], device
 * [22:18] and mask [27:23]. Deleting port 27's entries this way leaves port
 * 5's alone and the reverse; field 1 ages an idle entry out within 40 s,
 * field 30 does not.
 *
 * The automatic aging runs with the same filter registers, so a flush puts
 * them back as it found them.
 */
#define FDB_ACTION0       0x06000004
#define FDB_ACTION1       0x06000008
#define FDB_ACTION2       0x06000020
#define FDB_ACT_ON        (1u << 0)
#define FDB_ACT_TRIGGER   (1u << 1)
#define FDB_ACT_TRIGGERED (1u << 2)
#define FDB_ACT_MODE      (3u << 3)
#define FDB_ACT_DELETE    (2u << 3)
#define FDB_AGE_SHIFT     5
#define FDB_AGE_MASK      (0x3fu << FDB_AGE_SHIFT)

static pthread_mutex_t fdb_lock = PTHREAD_MUTEX_INITIALIZER;

void xcat_fdb_flush_port(int asic)
{
	uint32_t a0, a1, a2, v;
	int i;

	if (asic < 0 || asic > 63)
		return;
	pthread_mutex_lock(&fdb_lock);
	a0 = rd(FDB_ACTION0);
	a1 = rd(FDB_ACTION1);
	a2 = rd(FDB_ACTION2);
	wr(FDB_ACTION1, 0);				/* every VLAN */
	wr(FDB_ACTION2, (uint32_t)(asic & 0x7f) | 0x7fu << 7 | 1u << 15 | 0x1fu << 23);
	v = (a0 & ~(FDB_ACT_MODE | FDB_ACT_TRIGGER)) | FDB_ACT_ON | FDB_ACT_TRIGGERED |
	    FDB_ACT_DELETE;
	wr(FDB_ACTION0, v);
	wr(FDB_ACTION0, v | FDB_ACT_TRIGGER);
	for (i = 0; i < 100 && (rd(FDB_ACTION0) & FDB_ACT_TRIGGER); i++)
		usleep(1000);
	if (i == 100)
		fprintf(stderr, TAG ": FDB flush of port %d did not finish\n", asic);
	wr(FDB_ACTION0, a0 & ~FDB_ACT_TRIGGER);
	wr(FDB_ACTION1, a1);
	wr(FDB_ACTION2, a2);
	pthread_mutex_unlock(&fdb_lock);
}

/*
 * The MAC table, read entry by entry (findings/216). 16384 entries of four
 * words, through an indirect window: write 0x06000064 = index << 2 | 1, wait
 * for bit 0 to clear, then read 0x06000054..0x06000060. Measured on the
 * switch against addresses it had learned and the taps' own entries:
 *
 *   w0  [0] valid  [1] skip  [2] age  [4:3] type (0 = MAC)  [16:5] VID
 *       [31:17] MAC bits 14:0
 *   w1  [31:0] MAC bits 46:15
 *   w2  [0] MAC bit 47  [13] trunk  [20:14] port  [25] static  [26] multiple
 *
 * A tap's own entry is static, to port 63 (the CPU): that is not an address
 * learned on a port, and is left out, as on the Broadcom boards. So are
 * multicast and VIDX entries. Nothing else uses these five registers; the
 * walk holds fdb_lock so it doesn't overlap a flush.
 */
#define FDB_TBL_DATA    0x06000054
#define FDB_TBL_CTRL    0x06000064
#define FDB_TBL_ENTRIES 16384

static int fdb_entry_read(int idx, uint32_t w[4])
{
	struct xcat_reg r = { .addr = FDB_TBL_CTRL, .val = (uint32_t)idx << 2 | 1u };
	int k;

	if (ioctl(xfd, XCAT_IOC_REG_WRITE, &r) < 0)
		return -1;
	for (k = 0; k < 100; k++) {
		r.addr = FDB_TBL_CTRL;
		if (ioctl(xfd, XCAT_IOC_REG_READ, &r) < 0)
			return -1;
		if (!(r.val & 1))
			break;
		usleep(1000);	/* as xcat_fdb_flush_port's wait, above */
	}
	if (k == 100)
		return -1;
	for (k = 0; k < 4; k++) {
		r.addr = FDB_TBL_DATA + (uint32_t)k * 4;
		if (ioctl(xfd, XCAT_IOC_REG_READ, &r) < 0)
			return -1;
		w[k] = r.val;		/* w[3]: unused, undocumented on this chip */
	}
	return 0;
}

int xcat_fdb_dump(FILE *out)
{
	char *buf = NULL;
	size_t len = 0;
	FILE *m = open_memstream(&buf, &len);
	int i, n = 0, rv = 0;

	if (m == NULL)
		return -1;
	pthread_mutex_lock(&fdb_lock);
	for (i = 0; i < FDB_TBL_ENTRIES; i++) {
		uint32_t w[4];
		int port, t;

		if (fdb_entry_read(i, w) != 0) {
			rv = -1;
			break;
		}
		if ((w[0] & 3u) != 1u || ((w[0] >> 3) & 3u) != 0 ||	/* valid, not skipped, a MAC */
		    (w[2] >> 26 & 1u) || (w[2] >> 13 & 1u))		/* not multiple, no trunks here */
			continue;
		port = (int)(w[2] >> 14 & 0x7fu);
		t = port < 64 ? tap_of_port[port] : -1;
		if (t < 0)
			continue;					/* the CPU's own */
		fprintf(m, "%s{\"MAC\":\"%02x:%02x:%02x:%02x:%02x:%02x\",\"VLAN\":%u,"
			"\"Port\":\"%s\",\"Static\":%s}", n++ ? "," : "",
			(w[2] & 1u) << 7 | w[1] >> 25,		/* bits 47:40 */
			w[1] >> 17 & 0xffu, w[1] >> 9 & 0xffu, w[1] >> 1 & 0xffu,
			(w[1] & 1u) << 7 | w[0] >> 25,		/* bits 15:8 */
			w[0] >> 17 & 0xffu,
			w[0] >> 5 & 0xfffu, taps[t].name, (w[2] >> 25 & 1u) ? "true" : "false");
	}
	pthread_mutex_unlock(&fdb_lock);
	fclose(m);
	if (rv == 0)
		fprintf(out, "{\"ok\":true,\"result\":[%s]}\n", buf ? buf : "");
	free(buf);
	return rv;
}

/* MAC aging, 10 to 630 s in 10 s steps. */
int xcat_fdb_aging_set(int seconds)
{
	uint32_t a0;

	if (seconds < 10 || seconds > 630 || seconds % 10 != 0)
		return -1;
	pthread_mutex_lock(&fdb_lock);
	a0 = rd(FDB_ACTION0);
	wr(FDB_ACTION0, (a0 & ~(FDB_AGE_MASK | FDB_ACT_TRIGGER)) |
	   (uint32_t)(seconds / 10) << FDB_AGE_SHIFT);
	pthread_mutex_unlock(&fdb_lock);
	return 0;
}

int xcat_fdb_aging_get(void)
{
	return (int)((rd(FDB_ACTION0) & FDB_AGE_MASK) >> FDB_AGE_SHIFT) * 10;
}

/* A switched port leaves its service VLAN (0) or rejoins it (1), with its
 * PVID back. */
void xcat_port_routed(int asic, int on)
{
	uint32_t w[VLAN_WORDS];
	int t = asic >= 0 && asic < 64 ? tap_of_port[asic] : -1;

	if (t < 0)
		return;
	vlan_read(taps[t].vid, w);
	vlan_member(w, asic, on);
	vlan_write(taps[t].vid, w);
	if (on)
		xcat_port_pvid(asic, taps[t].vid);
}

/*
 * Each tap's MAC gets a static FDB entry to the CPU. Without one, a frame for
 * the interface's own address is bridged as unknown unicast and never reaches
 * Linux: ARP resolves, and nothing after it is answered. Re-checked every
 * second, so `ip link set ... address` takes effect.
 */
static void sync_fdb(void)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0), i;

	if (s < 0)
		return;
	for (i = 0; i < ntap; i++) {
		struct ifreq ifr;
		struct xcat_fdb e = { .vid = (uint16_t)taps[i].vid };

		if (xcat_route_enabled())
			e.flags = XCAT_FDB_ROUTE;

		memset(&ifr, 0, sizeof(ifr));
		memcpy(ifr.ifr_name, taps[i].name, IFNAMSIZ);	/* both IFNAMSIZ, NUL-ended */
		if (ioctl(s, SIOCGIFHWADDR, &ifr) < 0 ||
		    !memcmp(ifr.ifr_hwaddr.sa_data, taps[i].mac, 6))
			continue;
		memcpy(e.mac, ifr.ifr_hwaddr.sa_data, 6);
		if (ioctl(xfd, XCAT_IOC_FDB_CPU, &e) == 0)
			memcpy(taps[i].mac, e.mac, 6);
		else
			fprintf(stderr, TAG ": %s: FDB entry: %s\n", taps[i].name,
				strerror(errno));
	}
	close(s);
}

/*
 * IS-IS on a point-to-point circuit sends its hellos to AllISs,
 * 09:00:2b:00:00:05, outside the reserved-multicast table: measured, they
 * reach the CPU 0 of 10 without this static entry and form an adjacency with
 * it. Written in each routed port's own VLAN, where the CPU is the only other
 * member; a user VLAN is left to flood them.
 */
static void fdb_allis(void)
{
	static const unsigned char allis[6] = { 0x09, 0x00, 0x2b, 0x00, 0x00, 0x05 };
	int i, j;

	for (i = 0; i < ntap; i++) {
		struct xcat_fdb e = { .vid = (uint16_t)taps[i].vid };

		for (j = 0; j < i; j++)
			if (taps[j].vid == taps[i].vid)
				break;
		if (taps[i].vid == 1 || j < i)
			continue;
		memcpy(e.mac, allis, 6);
		if (ioctl(xfd, XCAT_IOC_FDB_CPU, &e) != 0) {
			fprintf(stderr, TAG ": vid %d: AllISs FDB entry: %s%s\n",
				taps[i].vid, strerror(errno),
				errno == ENOTTY ? " (xcat_kdrv too old?)" : "");
			continue;
		}
	}
}

/* Linux's carrier follows the port's MAC link, so an unplugged port reads
 * NO-CARRIER rather than up and silent. */
static void sync_carrier(void)
{
	int i;

	for (i = 0; i < ntap; i++) {
		int on = taps[i].admin && !xcat_vlan_switched(taps[i].port) &&
			 !!(rd(MAC_REG(taps[i].port, MAC_STATUS)) & MAC_STATUS_LINK);

		if (on == taps[i].carrier)
			continue;
		if (ioctl(taps[i].fd, TUNSETCARRIER, &on) == 0)
			taps[i].carrier = on;
	}
}

static volatile sig_atomic_t stop, dump;

static void on_sig(int s)
{
	if (s == SIGUSR1)
		dump = 1;
	else
		stop = 1;
}

static void tap_stats(void)
{
	int i;

	for (i = 0; i < ntap; i++)
		printf("%-10s asic %2d  carrier %s  to-linux %lu  from-linux %lu  dropped %lu\n",
		       taps[i].name, taps[i].port, taps[i].carrier > 0 ? "on " : "off",
		       taps[i].rx, taps[i].tx, taps[i].txdrop);
	printf("frames from ports with no tap: %lu\n", st_unmapped);
	fflush(stdout);
}

/*
 * For the common LLDP agent (lldp.c, built without the Broadcom SDK): the
 * taps, a send through the CPU port, and link. It runs in its own thread;
 * the module serialises writes and register access.
 */
int nosaic_tap_count(void) { return ntap; }

int nosaic_tap_info(int i, const char **name, int *port, int *vlan, int *mtu,
		    unsigned char mac[6])
{
	if (i < 0 || i >= ntap)
		return -1;
	if (name)
		*name = taps[i].name;
	if (port)
		*port = taps[i].port;
	if (vlan)
		*vlan = taps[i].vid;
	if (mtu)
		*mtu = 0;
	if (mac)
		memcpy(mac, taps[i].mac, 6);
	return 0;
}

int xcat_xmit(int port, int vid, unsigned flags, const unsigned char *frame, int len)
{
	uint8_t buf[sizeof(struct xcat_pkt) + 2048];
	struct xcat_pkt *h = (struct xcat_pkt *)buf;

	if (len <= 0 || len > 2048)
		return -1;
	h->port = port;
	h->len = len;
	h->vid = vid;
	h->flags = (uint16_t)flags;
	memcpy(buf + sizeof(*h), frame, len);
	return write(xfd, buf, sizeof(*h) + len) == (ssize_t)(sizeof(*h) + len) ? 0 : -1;
}

/* LLDP and BPDUs, untagged. A switched port is no longer in the VLAN the
 * agents name (its service VLAN), so they go in one it is in. */
int nosaic_tap_xmit(int port, int vid, const unsigned char *frame, int len)
{
	if (xcat_vlan_switched(port))
		vid = xcat_vlan_any(port);
	return xcat_xmit(port, vid, 0, frame, len);
}

/* Link as the port has it: its MAC's, while it is administratively up. A
 * switched port's tap has no carrier, so that cannot be the test. */
int xcat_asic_link(int port)
{
	int t = port >= 0 && port < 64 ? tap_of_port[port] : -1;

	return t >= 0 && taps[t].admin && (rd(MAC_REG(port, MAC_STATUS)) & MAC_STATUS_LINK);
}

/* Bits 1-2 of MAC_STATUS as 1000/100/10 Mb/s. Unlike bit 0 (link, findings/176),
 * this mapping is not independently confirmed on the hardware -- it is
 * Marvell's own convention for this status register, carried over, not
 * measured against a known link partner speed on this board. */
int xcat_asic_speed(int port)
{
	uint32_t st;

	if (!xcat_asic_link(port))
		return 0;
	st = rd(MAC_REG(port, MAC_STATUS));
	return (st & 2) ? 1000 : (st & 4) ? 100 : 10;
}

static int lldp_link(int port)
{
	return xcat_asic_link(port);
}

static int serve(void)
{
	struct pollfd pf[MAXTAP + 1 + 64];
	uint8_t buf[sizeof(struct xcat_pkt) + 2048 + 64];
	struct xcat_pkt *h = (struct xcat_pkt *)buf;
	time_t last = 0;
	int i;

	if (ioctl(xfd, XCAT_IOC_CPU_START, DEVNUM) < 0) {
		fprintf(stderr, TAG ": CPU port: %s\n", strerror(errno));
		return -1;
	}
	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGUSR1, on_sig);
	signal(SIGPIPE, SIG_IGN);	/* a CLI that hangs up mid-answer */
	xcat_sock_start("/run/nosd.sock");
	nosaic_lldp_start_host(lldp_link);
	xcat_vlan_start();
	printf("serving      %d tap%s\n", ntap, ntap == 1 ? "" : "s");
	fflush(stdout);

	pf[0].fd = xfd;
	pf[0].events = POLLIN;
	for (i = 0; i < ntap; i++) {
		pf[i + 1].fd = taps[i].fd;
		pf[i + 1].events = POLLIN;
	}
	while (!stop) {
		time_t now = time(NULL);
		int nsvi;

		if (now != last) {
			sync_fdb();
			sync_carrier();
			xcat_vlan_poll();
			xcat_route_poll();
			/* Up to MIB_WORDS ioctls per port, once a second, same as
			 * the syncs above: a bump in forwarding latency once a
			 * second, not a stall, following the same pattern. */
			xcat_counters_poll();
			last = now;
		}
		if (dump) {
			dump = 0;
			tap_stats();
			xcat_vlan_stats();
		}
		nsvi = xcat_vlan_pollfds(pf + ntap + 1, 64);
		if (poll(pf, ntap + 1 + nsvi, 1000) <= 0)
			continue;
		xcat_vlan_service(pf + ntap + 1, nsvi);

		/* chip -> Linux */
		if (pf[0].revents & POLLIN) {
			for (i = 0; i < 64; i++) {
				ssize_t n = read(xfd, buf, sizeof(buf));
				int t;

				if (n <= (ssize_t)sizeof(*h))
					break;
				t = h->port < 64 ? tap_of_port[h->port] : -1;
				if (t < 0) {
					st_unmapped++;
					continue;
				}
				/* LLDP and BPDUs are the agents', as on the Broadcom
				 * boards; a switched port's frames are its VLANs'. */
				if (nosaic_lldp_input(h->port, buf + sizeof(*h), h->len) ||
				    nosaic_rstp_input(h->port, buf + sizeof(*h), h->len) ||
				    xcat_vlan_rx(h->port, h->vid, h->flags, buf + sizeof(*h), h->len))
					continue;
				if (write(taps[t].fd, buf + sizeof(*h), h->len) == h->len)
					taps[t].rx++;
			}
		}

		/* Linux -> chip */
		for (i = 0; i < ntap; i++) {
			int k;

			if (!(pf[i + 1].revents & POLLIN))
				continue;
			for (k = 0; k < 16; k++) {
				ssize_t n = read(taps[i].fd, buf + sizeof(*h), 2048);

				if (n <= 0)
					break;
				if (xcat_vlan_switched(taps[i].port)) {
					taps[i].txdrop++;	/* silent: its SVI speaks */
					continue;
				}
				h->port = taps[i].port;
				h->len = n;
				h->vid = (uint16_t)taps[i].vid;
				h->flags = 0;
				if (write(xfd, buf, sizeof(*h) + n) == (ssize_t)(sizeof(*h) + n))
					taps[i].tx++;
				else
					taps[i].txdrop++;
			}
		}
	}
	tap_stats();
	return 0;
}

/* ----- for the socket (xcat.h) ---------------------------------------------- */

int xcat_nports(void) { return ntap; }
const char *xcat_port_name(int i) { return taps[i].name; }
int xcat_port_asic(int i) { return taps[i].port; }

int xcat_port_find(const char *name)
{
	int i;

	for (i = 0; i < ntap; i++)
		if (!strcmp(taps[i].name, name))
			return i;
	return -1;
}

uint32_t xcat_port_mac_status(int i)
{
	return rd(MAC_REG(taps[i].port, MAC_STATUS));
}

/* MAC control 0 [14:2]: the largest frame accepted, in units of two bytes --
 * the Marvell gigabit MAC's layout (mvneta.c's MAX_RX_SIZE). */
int xcat_port_max_frame(int i)
{
	return (int)((rd(MAC_REG(taps[i].port, 0x00)) >> 2) & 0x1fff) * 2;
}

int xcat_port_admin(int i) { return taps[i].admin; }

/* The PHY that carries the port's line side: SMI address and bus. */
static int port_phy(int port, int *bus)
{
	*bus = port < NCOPPER ? 0 : 1;
	if (port < NCOPPER)
		return COPPER_PHY(port);
	return port == UPLINK0 ? 5 : port == UPLINK1 ? 7 : -1;
}

/*
 * Admin down powers the line side of the port's PHY down (register 0 bit 11),
 * so the far end sees the link go, as it would on any switch; admin up powers
 * it up and restarts auto-negotiation. The carrier follows at the next second.
 */
int xcat_port_set_admin(int i, int up)
{
	int bus, phy = port_phy(taps[i].port, &bus);

	if (phy < 0)
		return -1;
	phy_wr(bus, phy, 0, 0, up ? 0x1340 : 0x1940);
	taps[i].admin = up;
	return 0;
}

int xcat_reg_write(uint32_t addr, uint32_t val)
{
	struct xcat_reg r = { .addr = addr, .val = val };

	return ioctl(xfd, XCAT_IOC_REG_WRITE, &r) < 0 ? -errno : 0;
}

uint32_t xcat_port_route_mask(void)
{
	uint32_t m = 0;
	int i;

	for (i = 0; i < ntap; i++)
		if (taps[i].port < 32)
			m |= 1u << taps[i].port;
	return m;
}

int xcat_reg_read(uint32_t addr, uint32_t *val)
{
	struct xcat_reg r = { .addr = addr };

	if (ioctl(xfd, XCAT_IOC_REG_READ, &r) < 0)
		return -errno;
	*val = r.val;
	return 0;
}

/* ----- main ------------------------------------------------------------------- */

static void usage(void)
{
	fprintf(stderr,
"usage: nosd-xcat [--probe | --ports]\n"
"\n"
"With no argument it brings the chip and its ports up and serves the datapath.\n"
"\n"
"  --probe   check the module and identify the chip. Reads only: safe on a\n"
"            switch that is running.\n"
"  --ports   bring the chip and ports up, report link, and exit\n");
}

int main(int argc, char **argv)
{
	int do_probe = 0, do_ports = 0, i, n, rc;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--probe"))
			do_probe = 1;
		else if (!strcmp(argv[i], "--ports"))
			do_ports = 1;
		else {
			usage();
			return 2;
		}
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (open_chip() != 0)
		return 1;
	if (do_probe)
		return probe();

	for (i = 0, n = 0; i < (int)(sizeof(datapath_conf) / sizeof(*datapath_conf)); i++) {
		int got = nosaic_props_load_dir(datapath_conf[i]);

		if (got > 0) {
			printf("config       %d propert%s from %s\n", got,
			       got == 1 ? "y" : "ies", datapath_conf[i]);
			n += got;
		}
	}

	if (bring_up() != 0)
		return 1;
	/* The PHYs take a few seconds to negotiate; report what they reached. */
	sleep(5);
	report_ports();
	if (do_ports)
		return 0;

	if (taps_from_props() < 0)
		return 1;
	if (ntap == 0)
		printf("taps         none declared; no port is on the Linux stack\n"
		       "             (add tap_<name>=<asic port> to have one)\n");
	else {
		vlans_build();
		/* The router first: the FDB entries for the taps' MACs are
		 * written as router MACs once it is on. */
		xcat_route_init();
		sync_fdb();
		fdb_allis();
	}
	rc = serve() == 0 ? 0 : 1;
	/*
	 * _exit, not return: exit() flushes every stdio stream under its lock,
	 * and a socket thread blocked in fgets() on its connection holds that
	 * stream's lock for as long as the client stays connected -- the
	 * controller always is. Returning hung nosd in exit() after SIGTERM,
	 * with the service manager waiting on it forever.
	 */
	fflush(stdout);
	fflush(stderr);
	_exit(rc);
}
