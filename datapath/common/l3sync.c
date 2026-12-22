/*
 * Hardware L3: mirror the Linux routing table into the chip.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Without this the tap bridge already routes -- every forwarded packet goes up
 * to the CPU, through the kernel, and back down. It works, and it is about
 * three orders of magnitude slower than the silicon it is running on. This is
 * what makes the chip do it.
 *
 * The routing table stays the kernel's. Nothing here decides anything: zebra
 * owns the FIB and this copies what is already there, which is what keeps one
 * routing daemon working the same way on every board.
 *
 * What the chip needs:
 *
 *   bcm_l3_intf_create    a router interface holding our MAC for the VLAN --
 *                         the source MAC the chip puts on routed frames.
 *   bcm_l2_station_add    MY_STATION. Without it a frame sent to our MAC is
 *                         treated as an L2 frame to be switched, and routing
 *                         is never considered.
 *   bcm_l3_egress_create  a next hop: destination MAC, port and VLAN.
 *   bcm_l3_route_add      the LPM entry in DEFIP, pointing at that next hop.
 *   bcm_l3_host_add       directly attached neighbours, which have no gateway
 *                         and so never appear as a route.
 *   bcm_field_*           the punt rules that keep the control plane alive
 *                         once MY_STATION exists.
 *
 * The design and every caveat here are EdgeNOS's, proven on this board; the
 * code is NOSaic's own.
 *
 * MY_STATION BREAKS THE CONTROL PLANE UNLESS YOU PUT IT BACK. This is the part
 * that is not obvious and cost EdgeNOS a week. Telling the chip to route
 * frames addressed to our MAC also hands it packets aimed AT US, which the
 * routing engine has no business terminating -- so it drops them. The symptom
 * is an OSPF adjacency that reaches ExStart and stops, because the unicast
 * Database Description packets are being routed instead of delivered. Three
 * things put it back, and all three are needed:
 *
 *   - a field-processor rule on IP protocol 89, copying all OSPF to the CPU;
 *   - a rule per interface matching our own address;
 *   - a host entry for our own address with BCM_L3_L2TOCPU, meaning "deliver
 *     to the CPU, unrouted".
 *
 * MULTICAST NEEDS ITS OWN STATION ENTRY. MY_STATION also stops the bridge's
 * path for multicast, so hellos to 224.0.0.5 stop arriving and the adjacency
 * stalls in the same place for a different reason. A second station entry on
 * 01:00:5e:00:00:00/24 restores it -- the vendor OS carries exactly this pair.
 *
 * A ROUTE THAT MOVES MUST BE REPLACED, NOT RE-ADDED. Keying the cache on
 * (prefix, mask, next hop) makes a prefix that changed next hop look new; the
 * add then collides with the existing DEFIP entry, fails, and the chip goes on
 * forwarding to the old next hop. A hardware table that lags the routing table
 * is worse than none at all: traffic is blackholed while everything reports
 * healthy. So the lookup is on (prefix, mask) alone and a changed next hop is
 * a BCM_L3_REPLACE.
 *
 * COUNTERS ARE OFF BY DEFAULT AND THAT IS DELIBERATE. Attaching a statistic to
 * a field-processor rule starts the SDK collecting it, and each collection
 * takes a DMA buffer from a pool that is a bump allocator with no free. It
 * looks healthy for hours and then the pool is gone -- after which the bridge
 * cannot get a buffer to transmit with, and the adjacencies die while every
 * process stays up. The rules punt without the counters. l3_fp_stats=1 turns
 * them on for as long as you are watching.
 *
 * v6 NEEDS ITS OWN FIELD-PROCESSOR GROUP. bcmFieldQualifyIp6NextHeader has the
 * same enum value as bcmFieldQualifyIpProtocol, but the destination qualifier
 * does not -- DstIp is 32 bits and DstIp6 is 128 -- so one group cannot carry
 * both keys.
 *
 * AND ITS OWN SELF-PUNT, WHICH IS EASY TO MISS. Adding BCM_L2_STATION_IPV6 to
 * MY_STATION starts the chip routing v6 frames sent to our MAC without turning
 * on the matching punt, and the thing that normally exposes that keeps working:
 * OSPFv3 is IP protocol 89, so the v6 protocol rule punts it and the adjacency
 * goes Full. What does not work is neighbour discovery -- a Neighbour
 * Advertisement for our own address is ICMPv6, not 89, so it is routed and
 * dropped, and the peer's global address sits at FAILED for ever while its
 * link-local resolves fine. A control plane that comes up while the data plane
 * cannot resolve its own neighbours is the worst kind of half-working, so every
 * address the interface owns is punted, link-local included.
 *
 * MULTICAST IS NOT A NEXT HOP. The kernel's NDP cache holds solicited-node and
 * all-nodes entries beside real neighbours; mirroring those builds egress
 * objects pointing at 33:33 multicast MACs, which nothing can be forwarded to.
 * They are skipped at every entry point rather than only where they were first
 * noticed.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <net/if.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>

#include <sal/types.h>
#include <bcm/types.h>
#include <bcm/error.h>
#include <bcm/l2.h>
#include <bcm/l3.h>
#include <bcm/field.h>
#include <bcm/switch.h>
#include <bcm/port.h>

#include "l3sync.h"
#include "props.h"
#include "tapbridge.h"
#include "vlan.h"
#include "vxlan.h"

/* One router interface per tap, so this tracks the bridge's own limit.
 *
 * ⚠ THIS WAS 8, AND IT SILENTLY DECIDED WHICH PORTS COULD ROUTE.
 *
 * nosaic_l3_add_intf() returns -1 past the limit and its caller ignored the
 * result, so on a board declaring 54 taps the first 8 got a router interface
 * and the other 46 got nothing. Every route the kernel learned via one of
 * them was then skipped as "not a router interface" -- counted, but with the
 * explanatory printf rate-limited to four lines that were all spent on eth0,
 * which legitimately has none. The visible symptom was a switch with full
 * OSPF adjacencies, a correct RIB, and CHIP route 0/15360.
 */
#define MAX_IF   (NOSAIC_MAX_TAPS + 32)   /* ports, and SVIs */
#define MAX_NH   64
#define MAX_RT   1024
#define MAX_HOST 256

struct l3if {
	char       ifname[IFNAMSIZ];
	int        port;
	bcm_vlan_t vlan;
	bcm_mac_t  mac;
	bcm_if_t   intf;
	int        station;
	bcm_if_t   cpu_eg;      /* egress object aimed at the CPU port */
	/* Every IPv4 address of this interface that has a to-CPU host entry.
	 * A list rather than a flag: a flag set once meant an address added
	 * later -- a secondary, a changed primary, or an SVI given back to a
	 * VLAN with new addresses -- never reached the CPU at all. */
#define MAX_SELF 8
	uint32_t   self_ip[MAX_SELF];
	int        nself;
	bcm_field_entry_t fp_self;
	int        fp_stat_self;
	/* An SVI's interface is deleted at runtime but its slot is kept: egress
	 * objects still name its router interface, so the chip will not let it
	 * go, and a VLAN given its SVI back reuses it. */
	int        dead;
	/* A routed LAG's interface: its trunk id + 1, 0 for anything else. Next
	 * hops leave by the trunk and the chip hashes across its members. */
	int        trunk;
};

static struct l3if ifs[MAX_IF];
static int nif;
static int l3_unit;
static int l3_on;
static int fp_stats;        /* see the note above: off unless asked for */

/*
 * Next hops remember the port they were built for, because on an SVI that is
 * not fixed: it is wherever the chip's L2 table has the neighbour's MAC, and
 * poll_svi_moves() rewrites the egress object when that changes.
 */
static struct { int ifx; uint32_t gw; bcm_if_t eg; int port; uint8_t mac[6]; } nh[MAX_NH];
static int nnh;
static struct { bcm_vrf_t vrf; uint32_t dst, mask; bcm_if_t eg; int seen; } rt[MAX_RT];
static int nrt;
static struct { int ifx; uint32_t ip; } hs[MAX_HOST];
static int nhs;

static struct { int ifx; uint8_t gw[16]; bcm_if_t eg; int port; uint8_t mac[6]; } nh6[MAX_NH];
static int nnh6;
static struct { uint8_t dst[16]; int plen; bcm_if_t eg; int seen; } rt6[MAX_RT];
static int nrt6;
static struct { int ifx; uint8_t ip[16]; } hs6[MAX_HOST];
static int nhs6;
static struct { int ifx; uint8_t ip[16]; } self6[MAX_HOST];
static int nself6;

static unsigned long st_added, st_moved, st_gone, st_failed, st_unresolved, st_host;

/*
 * Why a route did not reach the chip, counted per reason.
 *
 * "unresolved" on its own says a route was skipped and not which of four
 * different things went wrong -- no gateway, an interface the kernel would not
 * name, an interface with no router interface of ours, or a next hop that would
 * not resolve. Those need four different fixes, and the counter that lumped
 * them together is why the answer was not obvious from the log.
 */
static unsigned long why_nogw, why_noifname, why_notours, why_nonh;
static int why_notours_said, why_nonh_said, eg_gport_said;
static unsigned long st6_added, st6_moved, st6_gone, st6_failed, st6_unresolved, st6_host;

static bcm_field_group_t fp_grp = -1;
static bcm_field_entry_t fp_ospf = -1;
static int fp_stat_ospf = -1;
static bcm_field_group_t fp_grp6 = -1;
static bcm_field_entry_t fp_ospf6 = -1;
static int fp_stat_ospf6 = -1;

/*
 * One lock for the whole table. nosaic_l3_poll() walks it on the periodic
 * thread; an SVI adds or removes an interface from the query thread.
 */
static pthread_mutex_t l3_lock = PTHREAD_MUTEX_INITIALIZER;

static struct l3if *if_by_name(const char *n)
{
	int i;

	for (i = 0; i < nif; i++) {
		if (!ifs[i].dead && strcmp(ifs[i].ifname, n) == 0)
			return &ifs[i];
	}
	return NULL;
}

/*
 * An egress object's port: a port, or a routed LAG's trunk. The trunk goes in
 * as BCM_L3_TGID and a trunk id rather than as a trunk gport in the port
 * field, which is the form every generation of the SDK takes.
 */
static void egr_port(bcm_l3_egress_t *egr, int port)
{
	if (BCM_GPORT_IS_TRUNK(port)) {
		egr->flags |= BCM_L3_TGID;
		egr->trunk = BCM_GPORT_TRUNK_GET(port);
		egr->port = 0;
	} else {
		egr->port = port;
	}
	egr->module = 0;
}

/*
 * The port a next hop leaves by.
 *
 * A routed port's is its own. An SVI's is wherever the chip has learned the
 * neighbour's MAC in the VLAN, and -1 until it has: the next hop is then left
 * unresolved and tried again on the next poll, which is what an unresolved
 * ARP entry already gets.
 */
static int nh_port(const struct l3if *ifp, const uint8_t mac[6])
{
	bcm_l2_addr_t l2;
	bcm_gport_t gp;

	if (ifp->port >= 0)
		return ifp->port;
	if (ifp->trunk) {
		BCM_GPORT_TRUNK_SET(gp, ifp->trunk - 1);
		return gp;
	}
	if (bcm_l2_addr_get(l3_unit, (uint8 *)mac, ifp->vlan, &l2) != BCM_E_NONE)
		return -1;
	return nosaic_l2_port(l3_unit, &l2);
}

/*
 * /proc/net/route prints an in-kernel __be32 with %08X, which formats the
 * value, not the bytes -- so what it prints depends on the host's byte order.
 *
 * On a little-endian box the big-endian bytes read back as a reversed u32:
 * 10.101.101.0 appears as 0065650A, and it has to be swapped. On a big-endian
 * box those same bytes already are the host-order value, printed as 0A656500,
 * and swapping corrupts it.
 *
 * Swapping unconditionally is therefore right on x86 and wrong on PowerPC, and
 * it was written on x86. On the AS5610 every route was fed to the resolver with
 * its gateway reversed -- 10.101.101.26 arriving as 26.101.101.10 -- so no
 * cached next hop matched and no ARP entry was found:
 *
 *   l3: 1.255.101.10/ffffffff via 26.101.101.10 dev swp6 unresolved: -7
 *
 * The next hops and host entries were correct throughout, because those come
 * from /proc/net/arp, which prints dotted quads and needs no conversion. So the
 * chip had interfaces, next hops and hosts and not one route, and the failure
 * looked like a routing problem rather than four bytes in the wrong order.
 */
static uint32_t be_hex_to_host(const char *h)
{
	uint32_t v = (uint32_t)strtoul(h, NULL, 16);

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
	return v;
#else
	return ((v & 0xff) << 24) | ((v & 0xff00) << 8) |
	       ((v >> 8) & 0xff00) | ((v >> 24) & 0xff);
#endif
}

/* Our own address on an interface, for the "this is me" entries. */
static int iface_ipv4(const char *ifname, uint32_t *ip)
{
	struct ifreq ifr;
	int fd = socket(AF_INET, SOCK_DGRAM, 0), rv;

	if (fd < 0)
		return -1;
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, IFNAMSIZ, "%s", ifname);
	ifr.ifr_addr.sa_family = AF_INET;
	rv = ioctl(fd, SIOCGIFADDR, &ifr);
	if (rv == 0) {
		struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;

		*ip = ntohl(sin->sin_addr.s_addr);
	}
	close(fd);
	return rv;
}

/* The kernel exports the ARP cache as text; resolution is its job, not ours. */
static int arp_lookup(const char *dev, uint32_t gw, uint8_t *mac)
{
	char line[256], ip[64], hw[64], d[64];
	unsigned int m[6];
	FILE *f = fopen("/proc/net/arp", "r");
	int found = 0;

	if (f == NULL)
		return 0;
	if (fgets(line, sizeof(line), f) == NULL) {   /* header */
		fclose(f);
		return 0;
	}
	while (fgets(line, sizeof(line), f) != NULL) {
		unsigned a, b, c, e;
		int i;

		if (sscanf(line, "%63s %*s %*s %63s %*s %63s", ip, hw, d) != 3)
			continue;
		if (strcmp(d, dev) != 0)
			continue;
		if (sscanf(ip, "%u.%u.%u.%u", &a, &b, &c, &e) != 4)
			continue;
		if (((a << 24) | (b << 16) | (c << 8) | e) != gw)
			continue;
		if (sscanf(hw, "%x:%x:%x:%x:%x:%x",
			   &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 6)
			continue;
		for (i = 0; i < 6; i++)
			mac[i] = (uint8_t)m[i];
		found = 1;
		break;
	}
	fclose(f);
	return found;
}

/* One egress object per (interface, gateway), created the first time it is
 * wanted and kept, because creating a second for the same next hop would spend
 * a table entry to say the same thing. */
static int nexthop(struct l3if *ifp, int ifx, uint32_t gw, bcm_if_t *eg)
{
	bcm_l3_egress_t egr;
	uint8_t mac[6];
	int rv, i, port;

	for (i = 0; i < nnh; i++) {
		if (nh[i].ifx == ifx && nh[i].gw == gw) {
			*eg = nh[i].eg;
			return BCM_E_NONE;
		}
	}
	if (nnh >= MAX_NH)
		return BCM_E_RESOURCE;
	if (!arp_lookup(ifp->ifname, gw, mac))
		return BCM_E_NOT_FOUND;
	if ((port = nh_port(ifp, mac)) < 0)
		return BCM_E_NOT_FOUND;         /* an SVI neighbour not learned yet */

	bcm_l3_egress_t_init(&egr);
	memcpy(egr.mac_addr, mac, 6);
	egr.intf = ifp->intf;
	egr.vlan = ifp->vlan;
	egr_port(&egr, port);

	rv = bcm_l3_egress_create(l3_unit, 0, &egr, eg);
	if (rv == BCM_E_PORT) {
		/*
		 * Retry with the port encoded as a gport.
		 *
		 * A plain logical port number is accepted here for the 10G ports
		 * on this board and refused for the 40G ones -- the same port
		 * number that bcm_port_link_status_get, bcm_vlan_port_add and
		 * bcm_port_stp_set all take without complaint. So the egress path
		 * resolves a port differently from the port API, and the answer is
		 * to say explicitly which port this is rather than to let it be
		 * inferred.
		 *
		 * Tried second rather than first because the plain form is what
		 * works today for most of the panel, and a change that fixes three
		 * ports by altering the other forty-nine is not a fix.
		 */
		bcm_gport_t gp;

		if (BCM_E_NONE == bcm_port_gport_get(l3_unit, port, &gp)) {
			egr.port = gp;
			rv = bcm_l3_egress_create(l3_unit, 0, &egr, eg);
			if (rv == BCM_E_NONE && eg_gport_said < 4) {
				eg_gport_said++;
				printf("l3: %s needed a gport for its next hop "
				       "(port %d -> gport %#x)\n",
				       ifp->ifname, port, (unsigned)gp);
				fflush(stdout);
			}
		}
	}
	if (rv != BCM_E_NONE)
		return rv;

	nh[nnh].ifx = ifx;
	nh[nnh].gw = gw;
	nh[nnh].eg = *eg;
	nh[nnh].port = port;
	memcpy(nh[nnh].mac, mac, 6);
	nnh++;
	printf("l3: next hop %u.%u.%u.%u dev %s via "
	       "%02x:%02x:%02x:%02x:%02x:%02x port %d -> egress %d\n",
	       gw >> 24, (gw >> 16) & 0xff, (gw >> 8) & 0xff, gw & 0xff,
	       ifp->ifname, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
	       port, *eg);
	fflush(stdout);
	return BCM_E_NONE;
}


/* IPv6 multicast is never a next hop: see the note at the top. */
static int is_mcast6(const uint8_t *a)
{
	return a[0] == 0xff;
}

static void hex2bin(const char *h, uint8_t *out, int n)
{
	int i;

	for (i = 0; i < n; i++) {
		char b[3] = { h[i * 2], h[i * 2 + 1], 0 };

		out[i] = (uint8_t)strtoul(b, NULL, 16);
	}
}

static void mask6(int plen, uint8_t *out)
{
	int i;

	for (i = 0; i < 16; i++) {
		int bits = plen - i * 8;

		out[i] = bits >= 8 ? 0xff :
			 bits <= 0 ? 0x00 : (uint8_t)(0xff << (8 - bits));
	}
}

/*
 * Dump the kernel's NDP cache.
 *
 * There is no /proc file for it -- /proc/net/arp is v4 only and has no v6
 * counterpart -- so it comes over netlink. Each resolved neighbour is handed
 * to the callback. Reachability state is deliberately not filtered on: a STALE
 * entry still holds the right MAC, and refusing it would leave a route
 * unprogrammed for no benefit.
 */
static void nd_walk(void (*fn)(int ifindex, const uint8_t *ip, const uint8_t *mac,
			       void *arg), void *arg)
{
	struct {
		struct nlmsghdr n;
		struct ndmsg    r;
	} req;
	uint8_t buf[16384];
	int s, len;

	s = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (s < 0)
		return;

	memset(&req, 0, sizeof(req));
	req.n.nlmsg_len = NLMSG_LENGTH(sizeof(struct ndmsg));
	req.n.nlmsg_type = RTM_GETNEIGH;
	req.n.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	req.n.nlmsg_seq = 1;
	req.r.ndm_family = AF_INET6;

	if (send(s, &req, req.n.nlmsg_len, 0) < 0) {
		close(s);
		return;
	}

	while ((len = recv(s, buf, sizeof(buf), 0)) > 0) {
		struct nlmsghdr *n = (struct nlmsghdr *)buf;
		int done = 0;

		for (; NLMSG_OK(n, (unsigned)len); n = NLMSG_NEXT(n, len)) {
			struct ndmsg *nd;
			struct rtattr *rta;
			const uint8_t *dst = NULL, *ll = NULL;
			int rlen;

			if (n->nlmsg_type == NLMSG_DONE) {
				done = 1;
				break;
			}
			if (n->nlmsg_type != RTM_NEWNEIGH)
				continue;
			nd = (struct ndmsg *)NLMSG_DATA(n);
			if (nd->ndm_family != AF_INET6)
				continue;

			rta = (struct rtattr *)((char *)nd + NLMSG_ALIGN(sizeof(*nd)));
			rlen = (int)n->nlmsg_len - (int)NLMSG_LENGTH(sizeof(*nd));
			for (; RTA_OK(rta, rlen); rta = RTA_NEXT(rta, rlen)) {
				if (rta->rta_type == NDA_DST && RTA_PAYLOAD(rta) == 16)
					dst = RTA_DATA(rta);
				if (rta->rta_type == NDA_LLADDR && RTA_PAYLOAD(rta) == 6)
					ll = RTA_DATA(rta);
			}
			if (dst != NULL && ll != NULL && !is_mcast6(dst))
				fn(nd->ndm_ifindex, dst, ll, arg);
		}
		if (done)
			break;
	}
	close(s);
}

struct nd_find {
	const uint8_t *want;
	uint8_t       *mac;
	int            found;
};

static void nd_match(int ifindex, const uint8_t *ip, const uint8_t *mac, void *arg)
{
	struct nd_find *f = arg;

	(void)ifindex;
	if (!f->found && memcmp(ip, f->want, 16) == 0) {
		memcpy(f->mac, mac, 6);
		f->found = 1;
	}
}

static int nd_lookup(const uint8_t *ip6, uint8_t *mac)
{
	struct nd_find f = { ip6, mac, 0 };

	nd_walk(nd_match, &f);
	return f.found;
}

/* One egress object per (interface, gateway), as for v4. */
static int nexthop6(struct l3if *ifp, int ifx, const uint8_t *gw, bcm_if_t *eg)
{
	bcm_l3_egress_t egr;
	uint8_t mac[6];
	int rv, i, port;

	for (i = 0; i < nnh6; i++) {
		if (nh6[i].ifx == ifx && memcmp(nh6[i].gw, gw, 16) == 0) {
			*eg = nh6[i].eg;
			return BCM_E_NONE;
		}
	}
	if (is_mcast6(gw))
		return BCM_E_PARAM;
	if (nnh6 >= MAX_NH)
		return BCM_E_RESOURCE;
	if (!nd_lookup(gw, mac))
		return BCM_E_NOT_FOUND;
	if ((port = nh_port(ifp, mac)) < 0)
		return BCM_E_NOT_FOUND;

	bcm_l3_egress_t_init(&egr);
	memcpy(egr.mac_addr, mac, 6);
	egr.intf = ifp->intf;
	egr.vlan = ifp->vlan;
	egr_port(&egr, port);

	rv = bcm_l3_egress_create(l3_unit, 0, &egr, eg);
	if (rv != BCM_E_NONE)
		return rv;

	nh6[nnh6].ifx = ifx;
	memcpy(nh6[nnh6].gw, gw, 16);
	nh6[nnh6].eg = *eg;
	nh6[nnh6].port = port;
	memcpy(nh6[nnh6].mac, mac, 6);
	nnh6++;
	printf("l3: v6 next hop dev %s via %02x:%02x:%02x:%02x:%02x:%02x -> egress %d\n",
	       ifp->ifname, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], *eg);
	fflush(stdout);
	return BCM_E_NONE;
}

static uint32_t q_self_ip;

static int q_ospf(bcm_field_entry_t e)
{
	return bcm_field_qualify_IpProtocol(l3_unit, e, 89, 0xff);
}

static int q_self(bcm_field_entry_t e)
{
	return bcm_field_qualify_DstIp(l3_unit, e, (bcm_ip_t)q_self_ip, 0xffffffff);
}

static int q_ospf6(bcm_field_entry_t e)
{
	return bcm_field_qualify_Ip6NextHeader(l3_unit, e, 89, 0xff);
}

static uint8_t q_self6_ip[16];

static int q_self6(bcm_field_entry_t e)
{
	bcm_ip6_t data, mask;

	memcpy(data, q_self6_ip, 16);
	memset(mask, 0xff, 16);
	return bcm_field_qualify_DstIp6(l3_unit, e, data, mask);
}

static int fp_add(bcm_field_group_t grp, const char *what,
		  bcm_field_entry_t *ent, int *stat_id,
		  int (*qual)(bcm_field_entry_t))
{
	int rv;

	if (grp < 0)
		return -1;
	rv = bcm_field_entry_create(l3_unit, grp, ent);
	if (rv != BCM_E_NONE) {
		fprintf(stderr, "fp: %s entry_create: %d\n", what, rv);
		return -1;
	}
	rv = qual(*ent);
	if (rv != BCM_E_NONE) {
		fprintf(stderr, "fp: %s qualify: %d\n", what, rv);
		return -1;
	}
	rv = bcm_field_action_add(l3_unit, *ent, bcmFieldActionCopyToCpu, 0, 0);
	if (rv != BCM_E_NONE) {
		fprintf(stderr, "fp: %s action_add: %d\n", what, rv);
		return -1;
	}
	if (fp_stats && stat_id != NULL) {
		bcm_field_stat_t s[1] = { bcmFieldStatPackets };

		if (bcm_field_stat_create(l3_unit, grp, 1, s, stat_id) == BCM_E_NONE)
			bcm_field_entry_stat_attach(l3_unit, *ent, *stat_id);
	}
	rv = bcm_field_entry_install(l3_unit, *ent);
	if (rv != BCM_E_NONE) {
		fprintf(stderr, "fp: %s install: %d\n", what, rv);
		return -1;
	}
	printf("fp: %s installed\n", what);
	fflush(stdout);
	return 0;
}

static void fp_setup(void)
{
	bcm_field_qset_t q;
	int rv;

	BCM_FIELD_QSET_INIT(q);
	BCM_FIELD_QSET_ADD(q, bcmFieldQualifyStageIngress);
	BCM_FIELD_QSET_ADD(q, bcmFieldQualifyIpProtocol);
	BCM_FIELD_QSET_ADD(q, bcmFieldQualifyDstIp);
	rv = bcm_field_group_create(l3_unit, q, BCM_FIELD_GROUP_PRIO_ANY, &fp_grp);
	if (rv != BCM_E_NONE) {
		fprintf(stderr, "fp: group_create: %d -- the control plane will not "
			"survive MY_STATION\n", rv);
		fp_grp = -1;
		return;
	}
	fp_add(fp_grp, "ospf (ip proto 89)", &fp_ospf, &fp_stat_ospf, q_ospf);

	/* A separate group, because one cannot carry both keys: DstIp is 32 bits
	 * and DstIp6 is 128. */
	BCM_FIELD_QSET_INIT(q);
	BCM_FIELD_QSET_ADD(q, bcmFieldQualifyStageIngress);
	BCM_FIELD_QSET_ADD(q, bcmFieldQualifyIp6NextHeader);
	BCM_FIELD_QSET_ADD(q, bcmFieldQualifyDstIp6);
	rv = bcm_field_group_create(l3_unit, q, BCM_FIELD_GROUP_PRIO_ANY, &fp_grp6);
	if (rv != BCM_E_NONE) {
		fprintf(stderr, "fp: v6 group_create: %d -- v6 control plane will not "
			"survive MY_STATION\n", rv);
		fp_grp6 = -1;
		return;
	}
	fp_add(fp_grp6, "ospfv3 (next header 89)", &fp_ospf6, &fp_stat_ospf6, q_ospf6);
}

static void fp_show(const char *tag, int stat_id)
{
	uint64 v;

	if (stat_id < 0)
		return;
	if (bcm_field_stat_get(l3_unit, stat_id, bcmFieldStatPackets, &v) != BCM_E_NONE)
		return;
	printf("fp: %-28s punted %llu packets\n", tag,
	       (unsigned long long)COMPILER_64_LO(v) |
	       ((unsigned long long)COMPILER_64_HI(v) << 32));
}

/*
 * Our own address has to punt.
 *
 * Done from the poll loop rather than at start-up, because the tap exists
 * before anything has given it an address: at start-up there is nothing to
 * read.
 *
 * The host entry's l3a_intf is an EGRESS OBJECT id, not an L3 interface id.
 * Passing the interface id is accepted and installs an entry that points
 * nowhere useful, which is the worst of both -- it reports success.
 */
static void self_punt(struct l3if *ifp, struct ifaddrs *head)
{
	bcm_l3_host_t h;
	bcm_l3_egress_t egr;
	bcm_port_config_t cfg;
	struct ifaddrs *a;
	uint32_t want[MAX_SELF];
	int nwant = 0, i, j, rv;

	/*
	 * Every IPv4 address on the interface, not only the first. The chip
	 * routes a packet for an address with no host entry like any other
	 * destination, and there is no route back to ourselves, so it was
	 * dropped: on both a 7050TX-64 and an AS5610, a secondary address
	 * answered ARP -- ARP goes to the CPU by its own path -- and then
	 * nothing sent to it arrived.
	 */
	for (a = head; a != NULL && nwant < MAX_SELF; a = a->ifa_next) {
		if (a->ifa_addr == NULL || a->ifa_addr->sa_family != AF_INET ||
		    strcmp(a->ifa_name, ifp->ifname) != 0)
			continue;
		want[nwant++] = ntohl(((struct sockaddr_in *)a->ifa_addr)->sin_addr.s_addr);
	}

	if (nwant > 0 && ifp->fp_self < 0 && fp_grp >= 0) {
		char b[80];
		uint32_t ip = want[0];

		snprintf(b, sizeof(b), "self %s (%u.%u.%u.%u)", ifp->ifname,
			 ip >> 24, (ip >> 16) & 0xff, (ip >> 8) & 0xff, ip & 0xff);
		q_self_ip = ip;
		fp_add(fp_grp, b, &ifp->fp_self, &ifp->fp_stat_self, q_self);
	}

	/* Addresses that have gone: their entries would send traffic for an
	 * address this switch no longer has to its CPU. */
	for (i = 0; i < ifp->nself; ) {
		for (j = 0; j < nwant && want[j] != ifp->self_ip[i]; j++)
			;
		if (j < nwant) {
			i++;
			continue;
		}
		bcm_l3_host_t_init(&h);
		h.l3a_ip_addr = ifp->self_ip[i];
		rv = bcm_l3_host_delete(l3_unit, &h);
		printf("l3: %s self %u.%u.%u.%u gone: %d\n", ifp->ifname,
		       ifp->self_ip[i] >> 24, (ifp->self_ip[i] >> 16) & 0xff,
		       (ifp->self_ip[i] >> 8) & 0xff, ifp->self_ip[i] & 0xff, rv);
		ifp->self_ip[i] = ifp->self_ip[--ifp->nself];
	}

	for (j = 0; j < nwant; j++) {
		uint32_t ip = want[j];

		for (i = 0; i < ifp->nself && ifp->self_ip[i] != ip; i++)
			;
		if (i < ifp->nself || ifp->nself >= MAX_SELF)
			continue;

		if (ifp->cpu_eg < 0) {
			if (bcm_port_config_get(l3_unit, &cfg) != BCM_E_NONE)
				return;
			bcm_l3_egress_t_init(&egr);
			egr.intf = ifp->intf;
			egr.vlan = ifp->vlan;
			BCM_PBMP_ITER(cfg.cpu, egr.port) {
				break;
			}
			egr.flags = BCM_L3_L2TOCPU;
			memset(egr.mac_addr, 0, 6);
			rv = bcm_l3_egress_create(l3_unit, 0, &egr, &ifp->cpu_eg);
			if (rv != BCM_E_NONE) {
				fprintf(stderr, "l3: %s cpu egress: %d\n", ifp->ifname, rv);
				ifp->cpu_eg = -1;
				return;
			}
		}

		bcm_l3_host_t_init(&h);
		h.l3a_ip_addr = ip;
		h.l3a_flags = BCM_L3_L2TOCPU;
		h.l3a_intf = ifp->cpu_eg;
		rv = bcm_l3_host_add(l3_unit, &h);
		if (rv == BCM_E_EXISTS) {
			h.l3a_flags |= BCM_L3_REPLACE;
			rv = bcm_l3_host_add(l3_unit, &h);
		}
		printf("l3: %s self %u.%u.%u.%u -> CPU: %d\n", ifp->ifname,
		       ip >> 24, (ip >> 16) & 0xff, (ip >> 8) & 0xff, ip & 0xff, rv);
		if (rv == BCM_E_NONE)
			ifp->self_ip[ifp->nself++] = ip;
	}
	fflush(stdout);
}

static int rt_find(bcm_vrf_t vrf, uint32_t dst, uint32_t mask)
{
	int i;

	for (i = 0; i < nrt; i++) {
		if (rt[i].vrf == vrf && rt[i].dst == dst && rt[i].mask == mask)
			return i;
	}
	return -1;
}

/* Withdraw what the kernel no longer has. Without this the chip keeps
 * forwarding to a next hop the routing protocol has already given up on. */
static void rt_sweep(void)
{
	int i, gone = 0;

	for (i = 0; i < nrt; ) {
		bcm_l3_route_t r;

		if (rt[i].seen) {
			rt[i].seen = 0;
			i++;
			continue;
		}
		bcm_l3_route_t_init(&r);
		r.l3a_vrf = rt[i].vrf;
		r.l3a_subnet = rt[i].dst;
		r.l3a_ip_mask = rt[i].mask;
		r.l3a_intf = rt[i].eg;
		bcm_l3_route_delete(l3_unit, &r);
		st_gone++;
		gone++;

		rt[i] = rt[nrt - 1];
		nrt--;
	}
	if (gone) {
		printf("l3: -%d routes withdrawn from DEFIP\n", gone);
		fflush(stdout);
	}
}

/*
 * The kernel's IPv4 routes, over netlink, because /proc/net/route cannot
 * express a multipath one.
 *
 * /proc lists a single gateway per prefix. A route with two equal-cost next
 * hops appears there as a route with one, so reading it programs half of an
 * ECMP route into the chip and reports success -- the traffic still flows, down
 * one link, and nothing says the other is unused. That is why this is netlink:
 * RTA_MULTIPATH is the only place the second next hop exists.
 *
 * Each route is handed to the callback with its gateways in an array. A route
 * with one gateway is the ordinary case and arrives with n == 1, so there is
 * one path through this rather than a special case for ECMP.
 */
#define MAX_PATHS 8

struct rt_paths {
	uint32_t gw[MAX_PATHS];
	int      ifindex[MAX_PATHS];
	int      n;
};

static void rt_walk(void (*fn)(bcm_vrf_t vrf, uint32_t dst, int plen,
			       const struct rt_paths *p, void *arg), void *arg)
{
	struct {
		struct nlmsghdr n;
		struct rtmsg    r;
	} req;
	uint8_t buf[32768];
	int s, len;

	s = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (s < 0)
		return;

	memset(&req, 0, sizeof(req));
	req.n.nlmsg_len = NLMSG_LENGTH(sizeof(struct rtmsg));
	req.n.nlmsg_type = RTM_GETROUTE;
	req.n.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	req.n.nlmsg_seq = 1;
	req.r.rtm_family = AF_INET;

	if (send(s, &req, req.n.nlmsg_len, 0) < 0) {
		close(s);
		return;
	}

	while ((len = recv(s, buf, sizeof(buf), 0)) > 0) {
		struct nlmsghdr *n = (struct nlmsghdr *)buf;
		int done = 0;

		for (; NLMSG_OK(n, (unsigned)len); n = NLMSG_NEXT(n, len)) {
			struct rtmsg *rm;
			struct rtattr *rta;
			struct rt_paths paths;
			uint32_t dst = 0, table = 0;
			bcm_vrf_t vrf = BCM_L3_VRF_DEFAULT;
			int rlen, oif = 0;

			if (n->nlmsg_type == NLMSG_DONE) {
				done = 1;
				break;
			}
			if (n->nlmsg_type != RTM_NEWROUTE)
				continue;
			rm = (struct rtmsg *)NLMSG_DATA(n);
			if (rm->rtm_family != AF_INET || rm->rtm_type != RTN_UNICAST)
				continue;

			table = rm->rtm_table;
			memset(&paths, 0, sizeof(paths));
			rta = (struct rtattr *)((char *)rm + NLMSG_ALIGN(sizeof(*rm)));
			rlen = (int)n->nlmsg_len - (int)NLMSG_LENGTH(sizeof(*rm));
			for (; RTA_OK(rta, rlen); rta = RTA_NEXT(rta, rlen)) {
				if (rta->rta_type == RTA_TABLE &&
				    RTA_PAYLOAD(rta) == 4)
					memcpy(&table, RTA_DATA(rta), 4);
				else if (rta->rta_type == RTA_DST &&
				    RTA_PAYLOAD(rta) == 4)
					memcpy(&dst, RTA_DATA(rta), 4);
				else if (rta->rta_type == RTA_OIF &&
					 RTA_PAYLOAD(rta) == 4)
					memcpy(&oif, RTA_DATA(rta), 4);
				else if (rta->rta_type == RTA_GATEWAY &&
					 RTA_PAYLOAD(rta) == 4 &&
					 paths.n < MAX_PATHS)
					memcpy(&paths.gw[paths.n++], RTA_DATA(rta), 4);
				else if (rta->rta_type == RTA_MULTIPATH) {
					/* A packed list of rtnexthop, each with
					 * its own attributes. This is the whole
					 * reason for reading routes this way. */
					struct rtnexthop *rtnh = RTA_DATA(rta);
					int nlen = (int)RTA_PAYLOAD(rta);

					paths.n = 0;
					while (nlen >= (int)sizeof(*rtnh) &&
					       rtnh->rtnh_len <= nlen &&
					       paths.n < MAX_PATHS) {
						struct rtattr *nra =
							(struct rtattr *)((char *)rtnh +
							sizeof(*rtnh));
						int nrl = rtnh->rtnh_len -
							  (int)sizeof(*rtnh);

						paths.ifindex[paths.n] = rtnh->rtnh_ifindex;
						for (; RTA_OK(nra, nrl);
						     nra = RTA_NEXT(nra, nrl)) {
							if (nra->rta_type == RTA_GATEWAY &&
							    RTA_PAYLOAD(nra) == 4)
								memcpy(&paths.gw[paths.n],
								       RTA_DATA(nra), 4);
						}
						paths.n++;
						nlen -= NLMSG_ALIGN(rtnh->rtnh_len);
						rtnh = (struct rtnexthop *)((char *)rtnh +
							NLMSG_ALIGN(rtnh->rtnh_len));
					}
				}
			}

			if (table == RT_TABLE_MAIN) {
				vrf = BCM_L3_VRF_DEFAULT;
			} else if (nosaic_vxlan_vrf_for_table(table, &vrf) != 0) {
				continue;
			}

			/* A single-gateway route carries its interface in
			 * RTA_OIF rather than per-hop. */
			if (paths.n == 1 && paths.ifindex[0] == 0)
				paths.ifindex[0] = oif;

			if (paths.n > 0 && dst != 0)
				fn(vrf, ntohl(dst), rm->rtm_dst_len, &paths, arg);
		}
		if (done)
			break;
	}
	close(s);
}

/*
 * ECMP groups, one per distinct set of next hops.
 *
 * The chip does not take a list of next hops on a route; it takes one egress
 * object, and for multipath that object is a group built from the members. The
 * groups are cached because two routes learned over the same pair of uplinks
 * share one, and because creating a group per route would exhaust the table on
 * a box with a few hundred routes and two paths each.
 */
#define MAX_ECMP 64

static struct {
	bcm_if_t member[MAX_PATHS];
	int      n;
	bcm_if_t group;
	int      used;
} ecmp[MAX_ECMP];
static int necmp;

static int ecmp_find(const bcm_if_t *member, int n, bcm_if_t *out)
{
	bcm_l3_egress_ecmp_t g;
	bcm_if_t members[MAX_PATHS];
	int i, j, rv;

	for (i = 0; i < necmp; i++) {
		if (ecmp[i].n != n)
			continue;
		for (j = 0; j < n && ecmp[i].member[j] == member[j]; j++)
			;
		if (j == n) {
			ecmp[i].used = 1;
			*out = ecmp[i].group;
			return BCM_E_NONE;
		}
	}
	if (necmp >= MAX_ECMP)
		return BCM_E_RESOURCE;

	for (i = 0; i < n; i++)
		members[i] = member[i];

	bcm_l3_egress_ecmp_t_init(&g);
	g.max_paths = n;
	rv = bcm_l3_egress_ecmp_create(l3_unit, &g, n, members);
	if (rv != BCM_E_NONE)
		return rv;

	for (i = 0; i < n; i++)
		ecmp[necmp].member[i] = member[i];
	ecmp[necmp].n = n;
	ecmp[necmp].group = g.ecmp_intf;
	ecmp[necmp].used = 1;
	necmp++;

	printf("l3: ecmp group of %d -> egress %d\n", n, g.ecmp_intf);
	fflush(stdout);
	*out = g.ecmp_intf;
	return BCM_E_NONE;
}

struct route_ctx {
	int added;
};

/*
 * One route from the kernel, with however many next hops it has.
 *
 * A single-path route resolves to one egress object and is programmed with it.
 * A multipath route resolves each hop, then programs the group. Both go through
 * the same path so ECMP is not a separate mechanism that can rot while the
 * ordinary case keeps working.
 */
static void route_one(bcm_vrf_t vrf, uint32_t dst, int plen,
		      const struct rt_paths *p, void *arg)
{
	struct route_ctx *ctx = arg;
	bcm_if_t member[MAX_PATHS], eg;
	bcm_l3_route_t r;
	struct l3if *ifp;
	uint32_t mask;
	int i, n = 0, rv, idx, moved = 0;

	mask = plen == 0 ? 0 : (uint32_t)(0xffffffffu << (32 - plen));

	for (i = 0; i < p->n; i++) {
		char name[IF_NAMESIZE];

		if (p->gw[i] == 0) {
			why_nogw++;
			continue;
		}
		if (if_indextoname((unsigned)p->ifindex[i], name) == NULL) {
			why_noifname++;
			continue;
		}
		ifp = if_by_name(name);
		if (ifp == NULL) {
			if (vrf != BCM_L3_VRF_DEFAULT &&
			    nosaic_vxlan_l3_egress(vrf, name, ntohl(p->gw[i]), &eg) == 0) {
				member[n++] = eg;
				continue;
			}
			why_notours++;
			if (why_notours_said < 4) {
				why_notours_said++;
				printf("l3: route via %s has no router interface here\n", name);
			}
			continue;
		}
		if ((rv = nexthop(ifp, (int)(ifp - ifs), ntohl(p->gw[i]), &eg)) != BCM_E_NONE) {
			why_nonh++;
			if (why_nonh_said < 4) {
				uint32_t g = ntohl(p->gw[i]);

				why_nonh_said++;
				printf("l3: no next hop for %u.%u.%u.%u dev %s: %s "
				       "(port %d, intf %d, vlan %d)\n",
				       (g >> 24) & 0xff, (g >> 16) & 0xff,
				       (g >> 8) & 0xff, g & 0xff, name, bcm_errmsg(rv),
				       ifp->port, (int)ifp->intf, (int)ifp->vlan);
			}
			continue;
		}
		member[n++] = eg;
	}
	if (n == 0) {
		st_unresolved++;
		return;
	}

	if (n == 1) {
		eg = member[0];
	} else if (ecmp_find(member, n, &eg) != BCM_E_NONE) {
		st_failed++;
		return;
	}

	idx = rt_find(vrf, dst, mask);
	if (idx >= 0) {
		rt[idx].seen = 1;
		if (rt[idx].eg == eg)
			return;             /* unchanged */
		moved = 1;
	}

	bcm_l3_route_t_init(&r);
	r.l3a_vrf = vrf;
	r.l3a_subnet = dst;
	r.l3a_ip_mask = mask;
	r.l3a_intf = eg;
	if (n > 1)
		r.l3a_flags |= BCM_L3_MULTIPATH;
	if (moved)
		r.l3a_flags |= BCM_L3_REPLACE;

	rv = bcm_l3_route_add(l3_unit, &r);
	if (rv != BCM_E_NONE) {
		st_failed++;
		return;
	}
	if (moved) {
		rt[idx].eg = eg;
		st_moved++;
	} else if (nrt < MAX_RT) {
		rt[nrt].vrf = vrf;
		rt[nrt].dst = dst;
		rt[nrt].mask = mask;
		rt[nrt].eg = eg;
		rt[nrt].seen = 1;
		nrt++;
		st_added++;
		ctx->added++;
	}
}

static void poll_routes(void)
{
	struct route_ctx ctx = { 0 };
	int i;

	for (i = 0; i < necmp; i++)
		ecmp[i].used = 0;

	for (i = 0; i < nif; i++) {
		if (!ifs[i].dead && ifs[i].vlan > 0)
			nosaic_vxlan_bind_svi_vrf(ifs[i].ifname, ifs[i].vlan);
	}

	rt_walk(route_one, &ctx);
	rt_sweep();

	if (ctx.added) {
		printf("l3: +%d routes into DEFIP (total %lu, moved %lu, failed %lu, "
		       "unresolved %lu)\n",
		       ctx.added, st_added, st_moved, st_failed, st_unresolved);
		fflush(stdout);
	}
}

/*
 * ⚠ A NEIGHBOUR'S ADDRESS CAN MOVE TO ANOTHER OF OUR INTERFACES.
 *
 * A host entry is keyed by the IP alone, so when the address that was behind
 * swp1 turns up behind po5 -- the link folded into a LAG, or re-addressed --
 * adding it again fails with EXISTS, and the chip goes on sending that
 * neighbour's traffic out of the old port. That is what happened on an
 * AS5610 when swp1 and swp2 became po5: pings from the switch itself worked,
 * and every routed packet for the far end died. The entry is replaced in
 * place instead, and the record of where it used to be is dropped, so that
 * moving it back is not mistaken for "already done".
 */
static void host_forget(uint32_t ip)
{
	int i;

	for (i = 0; i < nhs; ) {
		if (hs[i].ip == ip)
			hs[i] = hs[--nhs];
		else
			i++;
	}
}

static int host_seen(int ifx, uint32_t ip)
{
	int i;

	for (i = 0; i < nhs; i++) {
		if (hs[i].ifx == ifx && hs[i].ip == ip)
			return 1;
	}
	return 0;
}

/*
 * Directly attached hosts need host entries.
 *
 * Only routes with a gateway go into DEFIP above, which leaves a hole a router
 * cannot have: a destination on one of our own subnets has no gateway, so
 * nothing is programmed and the chip cannot reach it. That is not an edge case
 * -- the peer at the far end of each link is exactly this, and it is the first
 * thing anyone pings.
 *
 * Our own address is skipped: it already has an L2TOCPU entry, and replacing
 * that with a forwarding entry would send packets meant for us back out of the
 * port they arrived on.
 */
static void poll_hosts(void)
{
	char line[256], ip[64], hw[64], dev[64];
	FILE *f = fopen("/proc/net/arp", "r");
	int added = 0;

	if (f == NULL)
		return;
	if (fgets(line, sizeof(line), f) == NULL) {
		fclose(f);
		return;
	}
	while (fgets(line, sizeof(line), f) != NULL) {
		bcm_l3_host_t h;
		struct l3if *ifp;
		bcm_if_t eg;
		unsigned a, b, c, d;
		uint32_t v, self = 0;
		int ifx, rv;

		if (sscanf(line, "%63s %*s %*s %63s %*s %63s", ip, hw, dev) != 3)
			continue;
		if (strcmp(hw, "00:00:00:00:00:00") == 0)
			continue;                       /* not resolved yet */
		ifp = if_by_name(dev);
		if (ifp == NULL)
			continue;
		if (sscanf(ip, "%u.%u.%u.%u", &a, &b, &c, &d) != 4)
			continue;
		v = (a << 24) | (b << 16) | (c << 8) | d;
		ifx = (int)(ifp - ifs);

		if (iface_ipv4(ifp->ifname, &self) == 0 && v == self)
			continue;
		if (host_seen(ifx, v))
			continue;
		if (nhs >= MAX_HOST)
			break;
		if (nexthop(ifp, ifx, v, &eg) != BCM_E_NONE)
			continue;

		bcm_l3_host_t_init(&h);
		h.l3a_ip_addr = v;
		h.l3a_intf = eg;
		rv = bcm_l3_host_add(l3_unit, &h);
		if (rv == BCM_E_EXISTS) {               /* moved: see host_forget */
			h.l3a_flags |= BCM_L3_REPLACE;
			rv = bcm_l3_host_add(l3_unit, &h);
		}
		if (rv != BCM_E_NONE)
			continue;

		host_forget(v);
		hs[nhs].ifx = ifx;
		hs[nhs].ip = v;
		nhs++;
		st_host++;
		added++;
		printf("l3: host %u.%u.%u.%u dev %s -> egress %d\n",
		       a, b, c, d, ifp->ifname, eg);
	}
	fclose(f);
	if (added)
		fflush(stdout);
}


static int self6_seen(int ifx, const uint8_t *ip)
{
	int i;

	for (i = 0; i < nself6; i++) {
		if (self6[i].ifx == ifx && memcmp(self6[i].ip, ip, 16) == 0)
			return 1;
	}
	return 0;
}

/*
 * Every v6 address the interface owns has to punt -- see the note at the top.
 * Link-local included: OSPFv3 and neighbour discovery both use it.
 *
 * /proc/net/if_inet6 columns: address(32 hex) ifindex plen scope flags ifname
 */
static void self_punt6(struct l3if *ifp)
{
	char line[256], addr[64], name[64];
	unsigned ifidx, plen, scope, flags;
	FILE *f;
	int ifx = (int)(ifp - ifs);

	if (ifp->cpu_eg < 0)
		return;                 /* the v4 path builds it first */
	f = fopen("/proc/net/if_inet6", "r");
	if (f == NULL)
		return;

	while (fgets(line, sizeof(line), f) != NULL) {
		bcm_l3_host_t h;
		bcm_field_entry_t ent = -1;
		uint8_t ip[16];
		char b[80];
		int stat = -1, rv;

		if (sscanf(line, "%63s %x %x %x %x %63s",
			   addr, &ifidx, &plen, &scope, &flags, name) != 6)
			continue;
		if (strcmp(name, ifp->ifname) != 0)
			continue;
		hex2bin(addr, ip, 16);
		if (is_mcast6(ip) || self6_seen(ifx, ip))
			continue;
		if (nself6 >= MAX_HOST)
			break;

		bcm_l3_host_t_init(&h);
		h.l3a_flags = BCM_L3_IP6 | BCM_L3_L2TOCPU;
		memcpy(h.l3a_ip6_addr, ip, 16);
		h.l3a_intf = ifp->cpu_eg;
		rv = bcm_l3_host_add(l3_unit, &h);

		snprintf(b, sizeof(b), "v6 self %s (%02x%02x:..:%02x%02x)",
			 ifp->ifname, ip[0], ip[1], ip[14], ip[15]);
		if (fp_grp6 >= 0) {
			memcpy(q_self6_ip, ip, 16);
			fp_add(fp_grp6, b, &ent, &stat, q_self6);
		}

		memcpy(self6[nself6].ip, ip, 16);
		self6[nself6].ifx = ifx;
		nself6++;
		printf("l3: %s self v6 %02x%02x:..:%02x%02x -> CPU: %d\n", ifp->ifname,
		       ip[0], ip[1], ip[14], ip[15], rv);
		fflush(stdout);
	}
	fclose(f);
}

static int rt6_find(const uint8_t *dst, int plen)
{
	int i;

	for (i = 0; i < nrt6; i++) {
		if (rt6[i].plen == plen && memcmp(rt6[i].dst, dst, 16) == 0)
			return i;
	}
	return -1;
}

static void rt6_sweep(void)
{
	int i, gone = 0;

	for (i = 0; i < nrt6; ) {
		bcm_l3_route_t r;

		if (rt6[i].seen) {
			rt6[i].seen = 0;
			i++;
			continue;
		}
		bcm_l3_route_t_init(&r);
		r.l3a_flags = BCM_L3_IP6;
		memcpy(r.l3a_ip6_net, rt6[i].dst, 16);
		mask6(rt6[i].plen, r.l3a_ip6_mask);
		r.l3a_intf = rt6[i].eg;
		bcm_l3_route_delete(l3_unit, &r);
		st6_gone++;
		gone++;

		rt6[i] = rt6[nrt6 - 1];
		nrt6--;
	}
	if (gone) {
		printf("l3: -%d v6 routes withdrawn from DEFIP\n", gone);
		fflush(stdout);
	}
}

/*
 * /proc/net/ipv6_route columns:
 *   dst(32 hex) dstplen(hex) src(32 hex) srcplen nexthop(32 hex)
 *   metric refcnt use flags ifname
 *
 * Every table, not just main: with CONFIG_IPV6_MULTIPLE_TABLES this file walks
 * them all and has no table column. It is the interface test below that keeps
 * the management VRF out of the chip -- its routes are via eth0, which is not a
 * tap. That holds while only the management port is in a VRF; a front-panel
 * VRF would need this read from netlink with rtm_table, as rt_walk() does.
 */
static void poll_routes6(void)
{
	char line[512], dst[64], gw[64], iface[64];
	unsigned plen, flags;
	FILE *f = fopen("/proc/net/ipv6_route", "r");
	int added = 0;

	if (f == NULL)
		return;
	while (fgets(line, sizeof(line), f) != NULL) {
		bcm_l3_route_t r;
		struct l3if *ifp;
		bcm_if_t eg;
		uint8_t d[16], g[16];
		int rv, idx, moved = 0;

		if (sscanf(line, "%63s %x %*s %*x %63s %*x %*x %*x %x %63s",
			   dst, &plen, gw, &flags, iface) != 5)
			continue;
		ifp = if_by_name(iface);
		if (ifp == NULL)
			continue;
		if (!(flags & 0x1))     /* RTF_UP */
			continue;
		if (!(flags & 0x2))     /* RTF_GATEWAY */
			continue;
		if (plen == 0 || plen > 128)
			continue;

		hex2bin(dst, d, 16);
		hex2bin(gw, g, 16);
		if (is_mcast6(d) || is_mcast6(g))
			continue;

		if (nexthop6(ifp, (int)(ifp - ifs), g, &eg) != BCM_E_NONE) {
			st6_unresolved++;
			continue;
		}

		idx = rt6_find(d, (int)plen);
		if (idx >= 0) {
			rt6[idx].seen = 1;
			if (rt6[idx].eg == eg)
				continue;
			moved = 1;
		}

		bcm_l3_route_t_init(&r);
		r.l3a_flags = BCM_L3_IP6;
		memcpy(r.l3a_ip6_net, d, 16);
		mask6((int)plen, r.l3a_ip6_mask);
		r.l3a_intf = eg;
		if (moved)
			r.l3a_flags |= BCM_L3_REPLACE;

		rv = bcm_l3_route_add(l3_unit, &r);
		if (rv != BCM_E_NONE) {
			st6_failed++;
			continue;
		}
		if (moved) {
			rt6[idx].eg = eg;
			st6_moved++;
		} else if (nrt6 < MAX_RT) {
			memcpy(rt6[nrt6].dst, d, 16);
			rt6[nrt6].plen = (int)plen;
			rt6[nrt6].eg = eg;
			rt6[nrt6].seen = 1;
			nrt6++;
			st6_added++;
			added++;
		}
	}
	fclose(f);
	rt6_sweep();
	if (added) {
		printf("l3: +%d v6 routes into DEFIP (total %lu, moved %lu, failed %lu, "
		       "unresolved %lu)\n",
		       added, st6_added, st6_moved, st6_failed, st6_unresolved);
		fflush(stdout);
	}
}

/* host_forget, for v6. */
static void host6_forget(const uint8_t *ip)
{
	int i;

	for (i = 0; i < nhs6; ) {
		if (memcmp(hs6[i].ip, ip, 16) == 0)
			hs6[i] = hs6[--nhs6];
		else
			i++;
	}
}

static int host6_seen(int ifx, const uint8_t *ip)
{
	int i;

	for (i = 0; i < nhs6; i++) {
		if (hs6[i].ifx == ifx && memcmp(hs6[i].ip, ip, 16) == 0)
			return 1;
	}
	return 0;
}

static void host6_add(int ifindex, const uint8_t *ip, const uint8_t *mac, void *arg)
{
	bcm_l3_host_t h;
	struct l3if *ifp;
	bcm_if_t eg;
	char name[IFNAMSIZ];
	int *added = arg;
	int ifx, i, rv;

	(void)mac;
	/*
	 * Not a link-local neighbour. fe80::/10 is unique only per interface,
	 * and a host entry is keyed on the address alone, so one link-local
	 * seen on two ports (two routed ports in one broadcast domain) moved
	 * between them on every poll, rewriting the entry each time. Nothing is
	 * routed to a link-local destination, and a route through a link-local
	 * gateway gets its egress from nexthop6(), not from this table, so the
	 * kernel keeps these: it scopes them by interface.
	 */
	if (ip[0] == 0xfe && (ip[1] & 0xc0) == 0x80)
		return;
	if (if_indextoname((unsigned)ifindex, name) == NULL)
		return;
	ifp = if_by_name(name);
	if (ifp == NULL)
		return;
	ifx = (int)(ifp - ifs);
	if (host6_seen(ifx, ip) || self6_seen(ifx, ip))
		return;
	if (nhs6 >= MAX_HOST)
		return;
	if (nexthop6(ifp, ifx, ip, &eg) != BCM_E_NONE)
		return;

	bcm_l3_host_t_init(&h);
	h.l3a_flags = BCM_L3_IP6;
	memcpy(h.l3a_ip6_addr, ip, 16);
	h.l3a_intf = eg;
	rv = bcm_l3_host_add(l3_unit, &h);
	if (rv == BCM_E_EXISTS) {                       /* moved: see host_forget */
		h.l3a_flags |= BCM_L3_REPLACE;
		rv = bcm_l3_host_add(l3_unit, &h);
	}
	if (rv != BCM_E_NONE)
		return;

	host6_forget(ip);
	memcpy(hs6[nhs6].ip, ip, 16);
	hs6[nhs6].ifx = ifx;
	nhs6++;
	st6_host++;
	(*added)++;
	printf("l3: v6 host dev %s -> egress %d (", ifp->ifname, eg);
	for (i = 0; i < 16; i += 2)
		printf("%02x%02x%s", ip[i], ip[i + 1], i < 14 ? ":" : ")\n");
}

static void poll_hosts6(void)
{
	int added = 0;

	nd_walk(host6_add, &added);
	if (added)
		fflush(stdout);
}

/*
 * Addresses that belong to the switch but to no front-panel port.
 *
 * A loopback is the natural in-band management address: it is up as long as the
 * box is, it does not move when a port goes down, and it is what a router-id
 * should be. OSPF advertises it and every router in the area installs a route
 * to it -- and the switch itself will not answer on it, because nothing tells
 * the chip that address is local.
 *
 * The interfaces registered by nosaic_l3_add_intf each get a self host entry.
 * A loopback has no port and no VLAN, so it is registered by nobody and gets
 * nothing. The packet arrives, is routed rather than punted, matches no route,
 * and is dropped -- an address the whole network believes in and the switch
 * silently discards. That is worse than an address that does not exist.
 *
 * The entry itself is ingress-port independent, so any interface's CPU egress
 * object serves. SIOCGIFADDR cannot be used here: it returns an interface's
 * FIRST address, which on lo is 127.0.0.1 and never the one that matters.
 */
#define MAX_LOOPBACK 8
static uint32_t lo_done[MAX_LOOPBACK];
static int      nlo_done;
/*
 * ⚠ AND IPV6 TOO. This was IPv4 only, and an IPv6 loopback was exactly the
 * address this comment describes: the AS5610's 2001:470:882d:1111::241,
 * advertised by OSPFv3 and routed to by every router in the lab, dropped by
 * the AS5610's own chip. Found testing the IPv6 virtual gateway.
 */
static uint8_t  lo6_done[MAX_LOOPBACK][16];
static int      nlo6_done;

static void loopback_punt(void)
{
	struct ifaddrs *head = NULL, *a;
	int cpu_eg = -1, i;

	/* Any interface's CPU egress will do; if none exists yet, next poll. */
	for (i = 0; i < nif; i++) {
		if (ifs[i].cpu_eg >= 0) {
			cpu_eg = ifs[i].cpu_eg;
			break;
		}
	}
	if (cpu_eg < 0 || getifaddrs(&head) != 0)
		return;

	for (a = head; a != NULL; a = a->ifa_next) {
		struct sockaddr_in *sin;
		bcm_l3_host_t h;
		uint32_t ip;
		int seen = 0, rv;

		if (a->ifa_addr == NULL || a->ifa_addr->sa_family != AF_INET)
			continue;
		if ((a->ifa_flags & IFF_LOOPBACK) == 0)
			continue;
		sin = (struct sockaddr_in *)a->ifa_addr;
		ip = ntohl(sin->sin_addr.s_addr);
		if ((ip >> 24) == 127)            /* 127/8 is not routed anywhere */
			continue;
		for (i = 0; i < nlo_done; i++)
			if (lo_done[i] == ip)
				seen = 1;
		if (seen || nlo_done >= MAX_LOOPBACK)
			continue;

		bcm_l3_host_t_init(&h);
		h.l3a_ip_addr = ip;
		h.l3a_flags = BCM_L3_L2TOCPU;
		h.l3a_intf = cpu_eg;
		rv = bcm_l3_host_add(l3_unit, &h);
		printf("l3: %s self %u.%u.%u.%u -> CPU: %d\n", a->ifa_name,
		       ip >> 24, (ip >> 16) & 0xff, (ip >> 8) & 0xff, ip & 0xff, rv);
		fflush(stdout);
		if (rv == BCM_E_NONE)
			lo_done[nlo_done++] = ip;
	}

	for (a = head; a != NULL; a = a->ifa_next) {
		struct sockaddr_in6 *s6;
		bcm_l3_host_t h;
		bcm_field_entry_t ent = -1;
		const uint8_t *ip;
		int seen = 0, stat = -1, rv;

		if (a->ifa_addr == NULL || a->ifa_addr->sa_family != AF_INET6)
			continue;
		if ((a->ifa_flags & IFF_LOOPBACK) == 0)
			continue;
		s6 = (struct sockaddr_in6 *)a->ifa_addr;
		ip = s6->sin6_addr.s6_addr;
		if (IN6_IS_ADDR_LOOPBACK(&s6->sin6_addr) || IN6_IS_ADDR_LINKLOCAL(&s6->sin6_addr) ||
		    is_mcast6(ip))
			continue;
		for (i = 0; i < nlo6_done; i++)
			if (memcmp(lo6_done[i], ip, 16) == 0)
				seen = 1;
		if (seen || nlo6_done >= MAX_LOOPBACK)
			continue;

		bcm_l3_host_t_init(&h);
		h.l3a_flags = BCM_L3_IP6 | BCM_L3_L2TOCPU;
		memcpy(h.l3a_ip6_addr, ip, 16);
		h.l3a_intf = cpu_eg;
		rv = bcm_l3_host_add(l3_unit, &h);
		if (fp_grp6 >= 0) {
			memcpy(q_self6_ip, ip, 16);
			fp_add(fp_grp6, "v6 self lo", &ent, &stat, q_self6);
		}
		printf("l3: %s self v6 %02x%02x:%02x%02x:..:%02x%02x -> CPU: %d\n", a->ifa_name,
		       ip[0], ip[1], ip[2], ip[3], ip[14], ip[15], rv);
		fflush(stdout);
		if (rv == BCM_E_NONE)
			memcpy(lo6_done[nlo6_done++], ip, 16);
	}
	freeifaddrs(head);
}

/*
 * Follow a neighbour that moved to another port of its VLAN.
 *
 * A routed port's next hop cannot move; an SVI's can, whenever a host is
 * recabled or a MAC is learned somewhere else. The egress object is rewritten
 * in place, with its id kept, so every route and host entry that points at it
 * follows without being touched. A MAC that has aged out of the L2 table
 * leaves the object as it was: the last known port is a better guess than
 * none, and the chip relearns on the next frame from the host.
 */
static void poll_svi_moves(void)
{
	int i;

	for (i = 0; i < nnh + nnh6; i++) {
		int v6 = i >= nnh, k = v6 ? i - nnh : i;
		int ifx = v6 ? nh6[k].ifx : nh[k].ifx;
		int *cached = v6 ? &nh6[k].port : &nh[k].port;
		uint8_t *mac = v6 ? nh6[k].mac : nh[k].mac;
		bcm_if_t eg = v6 ? nh6[k].eg : nh[k].eg;
		struct l3if *ifp = &ifs[ifx];
		bcm_l3_egress_t egr;
		int port, rv;

		if (ifp->port >= 0 || ifp->trunk || ifp->dead)
			continue;
		port = nh_port(ifp, mac);
		if (port < 0 || port == *cached)
			continue;
		bcm_l3_egress_t_init(&egr);
		memcpy(egr.mac_addr, mac, 6);
		egr.intf = ifp->intf;
		egr.vlan = ifp->vlan;
		egr_port(&egr, port);
		rv = bcm_l3_egress_create(l3_unit, BCM_L3_REPLACE | BCM_L3_WITH_ID,
					  &egr, &eg);
		if (rv == BCM_E_PORT) {
			/* The same 40G ports nexthop() retries as a gport. */
			bcm_gport_t gp;

			if (bcm_port_gport_get(l3_unit, port, &gp) == BCM_E_NONE) {
				egr.port = gp;
				rv = bcm_l3_egress_create(l3_unit,
							  BCM_L3_REPLACE | BCM_L3_WITH_ID,
							  &egr, &eg);
			}
		}
		printf("l3: %s neighbour %02x:%02x:%02x:%02x:%02x:%02x moved "
		       "port %d -> %d (egress %d): %d\n", ifp->ifname,
		       mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
		       *cached, port, eg, rv);
		fflush(stdout);
		if (rv == BCM_E_NONE)
			*cached = port;
	}
}

void nosaic_l3_poll(void)
{
	static unsigned long ticks;
	static unsigned long last;
	unsigned long now;
	int i;

	if (!l3_on)
		return;
	pthread_mutex_lock(&l3_lock);
	poll_svi_moves();
	{
		struct ifaddrs *head = NULL;

		/* Once per poll, shared: every interface's addresses in one
		 * netlink dump rather than one dump per interface. */
		if (getifaddrs(&head) != 0)
			head = NULL;
		for (i = 0; i < nif; i++) {
			if (ifs[i].dead)
				continue;
			self_punt(&ifs[i], head);
			self_punt6(&ifs[i]);
		}
		if (head != NULL)
			freeifaddrs(head);
	}
	loopback_punt();
	poll_routes();
	poll_hosts();
	poll_routes6();
	poll_hosts6();

	/* Report periodically, and only when something has changed.
	 *
	 * What is reported is the chip's own accounting, not ours. Our counters
	 * say what we asked for; only the chip says what it has. This project has
	 * already closed one lead on the strength of a return code that meant
	 * nothing, and "the route was accepted" and "the route is in the ASIC"
	 * are different claims. */
	/* st_unresolved belongs in this sum. Leaving it out meant a run where
	 * every route failed to resolve reported nothing new after the first
	 * time, so a stale line kept saying "unresolved 174" while the real
	 * count climbed into the thousands -- and the absence of fresh output
	 * read as "nothing is happening" rather than "everything is failing". */
	now = st_added + st_moved + st_gone + st_failed + st_host + st_unresolved +
	      st6_added + st6_moved + st6_gone + st6_failed + st6_host + st6_unresolved;
	if (++ticks % 60 == 0 && now != last) {
		last = now;
		nosaic_l3_stats();
	}
	pthread_mutex_unlock(&l3_lock);
}

static int l3_add_intf(int unit, const char *ifname, int port, int vlan,
		       const bcm_mac_t mac, int mtu);

int nosaic_l3_add_intf(int unit, const char *ifname, int port, int vlan,
		       const bcm_mac_t mac, int mtu)
{
	int rv;

	pthread_mutex_lock(&l3_lock);
	rv = l3_add_intf(unit, ifname, port, vlan, mac, mtu);
	pthread_mutex_unlock(&l3_lock);
	return rv;
}

int nosaic_l3_add_lag_intf(int unit, const char *ifname, int tid, int vlan,
			   const bcm_mac_t mac, int mtu)
{
	struct l3if *ifp;
	int rv;

	pthread_mutex_lock(&l3_lock);
	rv = l3_add_intf(unit, ifname, -1, vlan, mac, mtu);
	if (rv == 0 && (ifp = if_by_name(ifname)) != NULL)
		ifp->trunk = tid + 1;
	pthread_mutex_unlock(&l3_lock);
	return rv;
}

/*
 * An SVI's interface coming back. Its slot, router interface and next hops
 * are kept from before, and only the MAC may differ -- the tap it belongs to
 * is new -- so the router interface and its MY_STATION entry are rewritten to
 * the new one. A router interface whose MAC is not its tap's answers ARP and
 * then drops everything sent to the address it answered with.
 */
/*
 * The interface's own MAC, pinned in its VLAN as a static entry to the CPU.
 *
 * MY_STATION routes what is sent to our MAC, but a frame that isn't routed --
 * an ARP reply, above all -- is bridged, by the L2 table. Left to learning, a
 * frame of ours coming back in (a loop, a reflection, a neighbour's bridge)
 * teaches the chip that our MAC lives on the port it came in on, and from then
 * on everything sent to us on that port is dropped as a same-port bounce.
 * Measured on a 7050TX-64: one broadcast carrying et44's MAC, bridged back
 * into et44 by the switch beyond it, made et44 deaf -- ARP 0 of 3, TCP refused
 * -- with `show mac` listing our MAC as learned on et44, until a restart.
 * Replies to us keep hitting the entry, so it never ages out either.
 * A static entry isn't moved by learning.
 */
static void own_mac_pin(int unit, const bcm_mac_t mac, bcm_vlan_t vlan, int on,
			const char *ifname)
{
	bcm_l2_addr_t a;
	int rv;

	if (!on) {
		bcm_l2_addr_delete(unit, (uint8 *)mac, vlan);
		return;
	}
	bcm_l2_addr_t_init(&a, (uint8 *)mac, vlan);
	a.flags = BCM_L2_STATIC;
	a.port = BCM_GPORT_LOCAL_CPU;
	rv = bcm_l2_addr_add(unit, &a);
	if (rv != BCM_E_NONE)
		fprintf(stderr, "l3: %s own MAC not pinned to the CPU: %d; a frame "
			"of ours coming back in can make the port deaf\n", ifname, rv);
}

static int l3_revive(struct l3if *ifp, const bcm_mac_t mac, int mtu)
{
	bcm_l3_intf_t intf;
	bcm_l2_station_t st;
	int rv;

	ifp->dead = 0;
	/* Its MY_STATION entry went with it (nosaic_l3_del_intf), so it comes
	 * back whatever the MAC is. */
	bcm_l2_station_t_init(&st);
	memcpy(st.dst_mac, mac, 6);
	memset(st.dst_mac_mask, 0xff, 6);
	st.flags = BCM_L2_STATION_IPV4 | BCM_L2_STATION_IPV6 |
		   BCM_L2_STATION_ARP_RARP;
	rv = bcm_l2_station_add(l3_unit, &ifp->station, &st);
	if (rv != BCM_E_NONE)
		fprintf(stderr, "l3: %s MY_STATION back: %d\n", ifp->ifname, rv);
	if (memcmp(ifp->mac, mac, 6) == 0) {
		own_mac_pin(l3_unit, ifp->mac, ifp->vlan, 1, ifp->ifname);
		return 0;
	}
	own_mac_pin(l3_unit, mac, ifp->vlan, 1, ifp->ifname);
	bcm_l3_intf_t_init(&intf);
	intf.l3a_flags = BCM_L3_REPLACE | BCM_L3_WITH_ID;
	intf.l3a_intf_id = ifp->intf;
	memcpy(intf.l3a_mac_addr, mac, 6);
	intf.l3a_vid = ifp->vlan;
	intf.l3a_mtu = mtu > 0 ? mtu : 1500;
	rv = bcm_l3_intf_create(l3_unit, &intf);
	if (rv != BCM_E_NONE)
		fprintf(stderr, "l3: %s new mac on its router interface: %d\n",
			ifp->ifname, rv);
	memcpy(ifp->mac, mac, 6);
	return rv == BCM_E_NONE ? 0 : -1;
}

/*
 * Take an SVI's interface out of use. Its neighbours' host entries are
 * removed from the chip -- they would keep routing to a VLAN nobody answers
 * for -- and its routes go the ordinary way, when the kernel drops them with
 * the interface and the next poll sweeps them.
 */
void nosaic_l3_del_intf(const char *ifname)
{
	struct l3if *ifp;
	int ifx, i, j;

	pthread_mutex_lock(&l3_lock);
	ifp = if_by_name(ifname);
	if (ifp == NULL) {
		pthread_mutex_unlock(&l3_lock);
		return;
	}
	ifx = (int)(ifp - ifs);
	for (i = j = 0; i < nhs; i++) {
		if (hs[i].ifx == ifx) {
			bcm_l3_host_t h;

			bcm_l3_host_t_init(&h);
			h.l3a_ip_addr = hs[i].ip;
			bcm_l3_host_delete(l3_unit, &h);
			continue;
		}
		hs[j++] = hs[i];
	}
	nhs = j;
	for (i = j = 0; i < nhs6; i++) {
		if (hs6[i].ifx == ifx) {
			bcm_l3_host_t h;

			bcm_l3_host_t_init(&h);
			h.l3a_flags = BCM_L3_IP6;
			memcpy(h.l3a_ip6_addr, hs6[i].ip, 16);
			bcm_l3_host_delete(l3_unit, &h);
			continue;
		}
		hs6[j++] = hs6[i];
	}
	nhs6 = j;
	/* Its own addresses' to-CPU entries go too: the addresses left with the
	 * interface, and a revived SVI programs whatever it has then. */
	for (i = 0; i < ifp->nself; i++) {
		bcm_l3_host_t h;

		bcm_l3_host_t_init(&h);
		h.l3a_ip_addr = ifp->self_ip[i];
		bcm_l3_host_delete(l3_unit, &h);
	}
	ifp->nself = 0;
	for (i = j = 0; i < nself6; i++) {
		if (self6[i].ifx == ifx) {
			bcm_l3_host_t h;

			bcm_l3_host_t_init(&h);
			h.l3a_flags = BCM_L3_IP6;
			memcpy(h.l3a_ip6_addr, self6[i].ip, 16);
			bcm_l3_host_delete(l3_unit, &h);
			continue;
		}
		self6[j++] = self6[i];
	}
	nself6 = j;
	/*
	 * And its MY_STATION entry. SVI taps reuse slots, so the next SVI can
	 * have this one's MAC: the station entry left behind made its
	 * bcm_l2_station_add fail with EXISTS, and the new SVI answered ARP and
	 * OSPF with no router interface in the chip -- found on a 7050SX2 right
	 * after `verify contract` had made and removed a vlan200.
	 */
	if (ifp->station >= 0) {
		bcm_l2_station_delete(l3_unit, ifp->station);
		ifp->station = -1;
	}
	own_mac_pin(l3_unit, ifp->mac, ifp->vlan, 0, ifp->ifname);
	ifp->dead = 1;
	pthread_mutex_unlock(&l3_lock);
	printf("l3: %s router interface out of use\n", ifname);
	fflush(stdout);
}

static int l3_add_intf(int unit, const char *ifname, int port, int vlan,
		       const bcm_mac_t mac, int mtu)
{
	bcm_l3_intf_t intf;
	bcm_l2_station_t st;
	struct l3if *ifp;
	int rv, i;

	for (i = 0; i < nif; i++)
		if (ifs[i].dead && strcmp(ifs[i].ifname, ifname) == 0)
			return l3_revive(&ifs[i], mac, mtu);

	if (nif >= MAX_IF) {
		/* Loud, because the consequence is a port that links, addresses
		 * and peers normally and then routes nothing. */
		printf("l3: %s gets NO ROUTER INTERFACE: %d is all this datapath "
		       "supports, and routes via it will be skipped\n",
		       ifname, MAX_IF);
		return -1;
	}
	l3_unit = unit;

	if (nif == 0) {
		const char *v = nosaic_props_get("l3_fp_stats");

		fp_stats = v != NULL && atoi(v) != 0;

		/* Egress objects need advanced egress management turned on first.
		 * Without it bcm_l3_egress_create returns BCM_E_DISABLED, and the
		 * failure surfaces much later as unicast to our own address being
		 * dropped -- the CPU egress object it needed was never built. */
		rv = bcm_switch_control_set(unit, bcmSwitchL3EgressMode, 1);
		if (rv != BCM_E_NONE) {
			fprintf(stderr, "l3: L3EgressMode: %d\n", rv);
			return -1;
		}

		/*
		 * Tell the multipath hash what to look at.
		 *
		 * An ECMP group with no hash inputs selects the same member for
		 * every packet, so the group exists, the route points at it, and
		 * one link carries everything. Measured on this board before this
		 * call: 100 transit packets across 20 destination addresses, 100
		 * of them out swp1 and none out swp2.
		 *
		 * Destination IP and L4 ports, which is enough to spread flows
		 * that differ in either. Source IP is deliberately not included
		 * here: it is already part of the chip's default field set on
		 * this family, and adding it to this control is not what the
		 * missing input was.
		 */
		rv = bcm_switch_control_set(unit, bcmSwitchHashControl,
					    BCM_HASH_CONTROL_MULTIPATH_DIP |
					    BCM_HASH_CONTROL_MULTIPATH_L4PORTS);
		if (rv != BCM_E_NONE)
			fprintf(stderr, "l3: multipath hash not set (%d); ECMP "
				"groups will send everything down one member\n", rv);
	}

	ifp = &ifs[nif];
	memset(ifp, 0, sizeof(*ifp));
	snprintf(ifp->ifname, IFNAMSIZ, "%s", ifname);
	ifp->port = port;
	ifp->vlan = (bcm_vlan_t)vlan;
	ifp->intf = -1;
	ifp->cpu_eg = -1;
	ifp->fp_self = -1;
	ifp->fp_stat_self = -1;
	memcpy(ifp->mac, mac, 6);

	bcm_l3_intf_t_init(&intf);
	memcpy(intf.l3a_mac_addr, mac, 6);
	intf.l3a_vid = ifp->vlan;
	intf.l3a_mtu = mtu > 0 ? mtu : 1500;
	rv = bcm_l3_intf_create(unit, &intf);
	if (rv != BCM_E_NONE) {
		fprintf(stderr, "l3: %s bcm_l3_intf_create: %d\n", ifname, rv);
		return -1;
	}
	ifp->intf = intf.l3a_intf_id;

	/* MY_STATION: without this the chip never routes frames sent to our MAC. */
	bcm_l2_station_t_init(&st);
	memcpy(st.dst_mac, mac, 6);
	memset(st.dst_mac_mask, 0xff, 6);
	st.flags = BCM_L2_STATION_IPV4 | BCM_L2_STATION_IPV6 |
		   BCM_L2_STATION_ARP_RARP;
	rv = bcm_l2_station_add(unit, &ifp->station, &st);
	if (rv == BCM_E_EXISTS) {
		/* The same MAC already terminates L3 -- station entries are not
		 * per interface -- so what this entry would do is done. */
		fprintf(stderr, "l3: %s MY_STATION already present for its MAC\n",
			ifname);
		ifp->station = -1;
	} else if (rv != BCM_E_NONE) {
		fprintf(stderr, "l3: %s bcm_l2_station_add: %d\n", ifname, rv);
		return -1;
	}
	own_mac_pin(unit, mac, ifp->vlan, 1, ifname);

	if (nif == 0) {
		/* Multicast must still terminate. MY_STATION diverts frames for our
		 * MAC into the routing engine, and the bridge's path for multicast
		 * no longer gets a look in -- so OSPF hellos to 224.0.0.5 stop
		 * arriving and the adjacency stalls. The vendor OS carries this same
		 * pair of station entries beside the router MAC. */
		static const bcm_mac_t mc4 = { 0x01, 0x00, 0x5e, 0x00, 0x00, 0x00 };
		static const bcm_mac_t mc4m = { 0xff, 0xff, 0xff, 0x00, 0x00, 0x00 };
		static const bcm_mac_t mc6 = { 0x33, 0x33, 0x00, 0x00, 0x00, 0x00 };
		static const bcm_mac_t mc6m = { 0xff, 0xff, 0x00, 0x00, 0x00, 0x00 };
		bcm_l2_station_t mc;
		int id;

		bcm_l2_station_t_init(&mc);
		memcpy(mc.dst_mac, mc4, 6);
		memcpy(mc.dst_mac_mask, mc4m, 6);
		mc.flags = BCM_L2_STATION_IPV4 | BCM_L2_STATION_ARP_RARP;
		rv = bcm_l2_station_add(unit, &id, &mc);
		printf("l3: station 01:00:5e:00:00:00/24 (v4 multicast): %d\n", rv);

		bcm_l2_station_t_init(&mc);
		memcpy(mc.dst_mac, mc6, 6);
		memcpy(mc.dst_mac_mask, mc6m, 6);
		mc.flags = BCM_L2_STATION_IPV6;
		rv = bcm_l2_station_add(unit, &id, &mc);
		printf("l3: station 33:33:00:00:00:00/16 (v6 multicast): %d\n", rv);

		fp_setup();
	}

	nif++;
	l3_on = 1;
	printf("l3: %s interface %d (port %d, vlan %d, mtu %d), my_station %d\n",
	       ifname, ifp->intf, port, ifp->vlan, intf.l3a_mtu, ifp->station);
	fflush(stdout);
	return 0;
}

void nosaic_l3_stats(void)
{
	bcm_l3_info_t info;
	int i;

	if (!l3_on)
		return;
	printf("l3: v4 %lu routes / %d next hops (moved %lu, gone %lu, failed %lu, "
	       "unresolved %lu), %lu hosts\n",
	       st_added, nnh, st_moved, st_gone, st_failed, st_unresolved, st_host);
	if (why_nogw || why_noifname || why_notours || why_nonh)
		printf("l3: skipped: %lu no gateway, %lu unnamed interface, "
		       "%lu not a router interface, %lu next hop unresolved\n",
		       why_nogw, why_noifname, why_notours, why_nonh);
	printf("l3: v6 %lu routes / %d next hops (moved %lu, gone %lu, failed %lu, "
	       "unresolved %lu), %lu hosts\n",
	       st6_added, nnh6, st6_moved, st6_gone, st6_failed, st6_unresolved,
	       st6_host);

	fp_show("ospf (ip proto 89)", fp_stat_ospf);
	fp_show("ospfv3 (next header 89)", fp_stat_ospf6);
	for (i = 0; i < nif; i++) {
		char b[64];

		snprintf(b, sizeof(b), "self %s", ifs[i].ifname);
		fp_show(b, ifs[i].fp_stat_self);
	}

	/* The chip's own accounting, not ours. This is what answers "are the
	 * routes actually in the ASIC" -- our counters only say what we asked
	 * for, and this project has already closed one lead on the strength of a
	 * return code that meant nothing. */
	if (bcm_l3_info(l3_unit, &info) == BCM_E_NONE) {
		printf("l3: CHIP route %d/%d  intf %d/%d  host %d/%d\n",
		       info.l3info_used_route, info.l3info_max_route,
		       info.l3info_used_intf, info.l3info_max_intf,
		       info.l3info_used_host, info.l3info_max_host);
	}
	fflush(stdout);
}
