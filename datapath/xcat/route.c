/* SPDX-License-Identifier: Apache-2.0 */
/*
 * IPv4 routing in the xCat: the kernel's main routing table, mirrored into
 * the chip's router once a second.
 *
 * As on the Broadcom boards (common/l3sync.c), nothing here decides a route:
 * zebra and the kernel own the FIB, and this copies it. A packet the chip
 * cannot route itself goes to the CPU, where the kernel routes it, so a route
 * missing from the chip is slower and never wrong. That is the rule every
 * choice below keeps: when in doubt, trap.
 *
 * Every layout here was measured on the switch, by programming it and
 * watching a packet routed, then taking each write away to show it was
 * needed.
 *
 * THE ROUTED SOURCE MAC IS 36 BITS OF BASE AND 12 OF SOMETHING ELSE. Captured
 * at the far end: bits 47:12 come from the base registers (changing the low
 * byte's bottom nibble there changes nothing), and bits 11:0 read 0x001 out
 * of two different ports in VLAN 1, which fits the egress VLAN id. With a
 * service VLAN per port that makes it distinct per port, though still not
 * the tap's own MAC; unique per switch up to the lost nibble.
 *
 * What the chip needs, and where it is:
 *
 *   next hop i     0x02b00000 + 16i. Word 0: [31:20] egress VLAN (the port's), [2:0] command
 *                  (0 route, 2 trap to the CPU). Word 1: [31:19] ARP entry,
 *                  [18] decrement TTL, [12:8] device, [7:2] port, [0] VIDX.
 *                  A VIDX next hop (what the vendor OS writes, 0xfff) floods
 *                  the egress VLAN, so the port is always named here.
 *   ARP entry i    the next hop's destination MAC: four 48-bit MACs per
 *                  32-byte line at 0x0f040000, packed from bit 0. A line
 *                  commits when its last word is written, so it is always
 *                  written whole.
 *   TCAM           0x0e840000 + (row*4 + col)*16: X0 X1 Y0 Y1, X = key & mask
 *                  and Y = ~key & mask, word 0 the address. Key bits 51:48
 *                  (word 1 [19:16]) are 1 for a valid IPv4 unicast entry and
 *                  [11:0] the virtual router (0). A lower row is matched
 *                  first. At reset the entries read X = Y = 0, matching
 *                  everything, so all are invalidated before anything else.
 *   LTT            0x0e8c0000 + row*0x20 + col*4, bits 21:8 the next hop and
 *                  bits 3:1 the number of paths less one: a route with n
 *                  paths uses next hops base..base+n-1, one per flow (2, 3
 *                  and 4 paths measured, spreading 8/8, 6/5/5 and 4/4/4/4).
 *                  Five words a row, which commits when its last word is
 *                  written.
 *   0x02800108     bit N: IPv4 unicast routing on ingress port N.
 *   VLAN word 2    bit 14: IPv4 unicast routing in the VLAN (main.c sets it
 *                  on every VLAN it builds).
 *   FDB            each router MAC with the DA-route bit (xcat_kdrv,
 *                  XCAT_FDB_ROUTE).
 *
 * A DEFAULT ENTRY IS REQUIRED. Without a catch-all, a routed packet whose
 * lookup misses is dropped before the egress queues instead of reaching the
 * CPU. The last TCAM row always holds 0.0.0.0/0 to the trap next hop, below
 * any default route the kernel has.
 *
 * IPv4 placement is by prefix length: rows (32 - len) * BAND onwards, column 0,
 * which puts longer prefixes on lower rows. Two prefixes of one length cannot
 * both match one address, so their order within a band does not matter.
 *
 * A BAND THAT FILLS TURNS THE ROUTER OFF. A route that cannot be installed
 * would leave its packets to a shorter prefix, routed somewhere else, so
 * when one does not fit every port stops routing in the chip and the kernel
 * takes everything until it fits again.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <linux/neighbour.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>

#include "xcat.h"

#define TAG "nosd-xcat"

#define NH_BASE     0x02b00000u
#define ARP_BASE    0x0f040000u
#define TCAM_BASE   0x0e840000u
#define LTT_BASE    0x0e8c0000u
#define TCAM_ROWS   3328
#define TCAM_COLS   4
#define ROUTE_PORTS 0x02800108u
#define RMAC_LO     0x0f000108u	/* router MAC base: bytes 1-4 (4's low nibble unused) */
#define RMAC_HI     0x0f00010cu	/* byte 0 */
/*
 * The packet hash that picks a route's path (and, the same hash, a trunk
 * member). At reset it reads 0x000fff00 and covers the MAC addresses only,
 * which behind a router are the same in every packet, so every flow from
 * one neighbour takes one path. Measured over 4 paths: 0x000fff35 spreads
 * 16 destinations 4/4/4/4, 64 pings from 8 sources to 8 destinations
 * 16/16/16/16, and 16 UDP source ports between one address pair 4/4/4/4;
 * bit 5 alone (0x000fff20) spreads the addresses but not the ports.
 */
/*
 * Router exception commands, 3 bits each: 2 traps to the CPU, 3 (the reset
 * value of TTL and hop limit exceeded) drops. Measured: at reset a routed
 * IPv4 packet arriving with TTL 1, or IPv6 with hop limit 1, is dropped
 * without a trace, so the kernel never sends time exceeded and traceroute
 * through the switch goes dark; with [23:21] = 2 the kernel gets all 8 of 8
 * and answers.
 */
#define EXC_V4       0x02800100u
#define EXC_V6       0x02800200u
#define EXC_TTL      (7u << 21)
#define EXC_TTL_TRAP (2u << 21)
#define PKT_HASH     0x0c000070u
#define PKT_HASH_IP_L4 0x000fff35u

#define TCAM_X1_V4   0x00010000u	/* valid IPv4 unicast, VR 0 */
#define TCAM_Y1_V4   0x000e8fffu
#define TCAM_Y1_NONE 0x000f8fffu	/* with X1 = 0: matches no packet */

#define BAND        80		/* rows per IPv4 prefix length: 33 * 80 = 2640 */
#define DEFAULT_ROW (TCAM_ROWS - 1)

#define NH_TRAP     1		/* next hop 0 is left alone */
#define NNH         512
#define MAXPATH     8		/* LTT bits 3:1 */
#define NENT        (33 * BAND)

#define NH_W1_TTL   (1u << 18)
#define NH_W2_ROUTE 0x00000090u	/* as measured: MTU profile and count set */
#define NH_W2_TRAP  0x00000038u
#define NH_CMD_TRAP 2u

struct path {
	int port;		/* ASIC port */
	unsigned char mac[6];
};

/*
 * Next hops are allocated in groups: n consecutive entries, one per path,
 * shared by every route with the same paths in the same order and counted at
 * the group's first entry. A route with one path is a group of one.
 */
struct nh {
	int port;		/* ASIC port; -1 for a free slot */
	unsigned char mac[6];
	int n, refs;		/* at a group's first entry */
};

struct ent {
	uint32_t pfx;		/* host order */
	int len;
	int nh, n;		/* NH_TRAP, or a group: its first entry and size */
	int used, seen;
};

/* A route as the kernel wants it, before it is in the chip. */
struct want {
	uint32_t pfx;
	int len;
	int n;			/* paths; 0: trap */
	struct path p[MAXPATH];
};

static struct nh nhs[NNH];
static struct ent ents[NENT];	/* index = TCAM row */
static int enabled, overflow, nent;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t rd(uint32_t a)
{
	uint32_t v = 0;

	xcat_reg_read(a, &v);
	return v;
}

static void wr(uint32_t a, uint32_t v)
{
	if (xcat_reg_write(a, v) != 0)
		fprintf(stderr, TAG ": route: write %#010x failed\n", a);
}

/* ----- the chip's tables --------------------------------------------------- */

static void tcam_invalidate(int row, int col)
{
	uint32_t a = TCAM_BASE + (uint32_t)(row * TCAM_COLS + col) * 16;

	wr(a + 4, 0);			/* X1 first: the entry stops matching */
	wr(a + 12, TCAM_Y1_NONE);
}

static void tcam_set(int row, uint32_t pfx, int len)
{
	uint32_t a = TCAM_BASE + (uint32_t)(row * TCAM_COLS) * 16;
	uint32_t mask = len ? ~0u << (32 - len) : 0;

	/* Y then X: the entry matches nothing until X1 makes it IPv4. */
	wr(a + 8, ~pfx & mask);
	wr(a + 12, TCAM_Y1_V4);
	wr(a, pfx & mask);
	wr(a + 4, TCAM_X1_V4);
}

static void ltt_set(int row, int nh, int n)
{
	uint32_t a = LTT_BASE + (uint32_t)row * 0x20, w[5];
	int i;

	for (i = 0; i < 5; i++)
		w[i] = rd(a + 4 * i);
	w[0] = (w[0] & ~0x003fffffu) | (uint32_t)nh << 8 |	/* column 0 */
	       (uint32_t)(n > 1 ? n - 1 : 0) << 1;
	for (i = 0; i < 5; i++)
		wr(a + 4 * i, w[i]);
}

static void arp_set(int idx, const unsigned char *mac)
{
	uint32_t a = ARP_BASE + (uint32_t)(idx >> 2) * 0x20, w[6];
	uint64_t v = 0;
	int i, off = 48 * (idx & 3);

	for (i = 0; i < 6; i++)
		v = v << 8 | mac[i];
	for (i = 0; i < 6; i++)
		w[i] = rd(a + 4 * i);
	for (i = 0; i < 48; i++) {
		int b = off + i;
		uint32_t bit = 1u << (b % 32);

		if (v >> i & 1)
			w[b / 32] |= bit;
		else
			w[b / 32] &= ~bit;
	}
	for (i = 0; i < 6; i++)
		wr(a + 4 * i, w[i]);
}

static void nh_write(int idx)
{
	uint32_t a = NH_BASE + (uint32_t)idx * 16;

	if (idx == NH_TRAP) {
		wr(a + 4, 0);
		wr(a + 8, NH_W2_TRAP);
		wr(a + 12, 0);
		wr(a, NH_CMD_TRAP);
		return;
	}
	arp_set(idx, nhs[idx].mac);
	wr(a + 4, (uint32_t)idx << 19 | NH_W1_TTL | (uint32_t)(nhs[idx].port & 0x3f) << 2);
	wr(a + 8, NH_W2_ROUTE);
	wr(a + 12, 0);
	wr(a, (uint32_t)xcat_port_vid(nhs[idx].port) << 20);
}

/* ----- next hops, shared and counted --------------------------------------- */

/* The group of n paths, found or made; its first entry, or -1 if no run of n
 * free entries is left. */
static int nh_get(const struct path *p, int n)
{
	int i, k, run = 0;

	for (i = NH_TRAP + 1; i + n <= NNH; i++) {
		if (nhs[i].port < 0 || nhs[i].n != n)
			continue;
		for (k = 0; k < n; k++)
			if (nhs[i + k].port != p[k].port || memcmp(nhs[i + k].mac, p[k].mac, 6))
				break;
		if (k == n) {
			nhs[i].refs++;
			return i;
		}
	}
	for (i = NH_TRAP + 1; i < NNH; i++) {
		run = nhs[i].port < 0 ? run + 1 : 0;
		if (run == n)
			break;
	}
	if (run < n)
		return -1;
	i -= n - 1;
	for (k = 0; k < n; k++) {
		nhs[i + k].port = p[k].port;
		memcpy(nhs[i + k].mac, p[k].mac, 6);
		nhs[i + k].n = 0;
		nh_write(i + k);
	}
	nhs[i].n = n;
	nhs[i].refs = 1;
	return i;
}

static void nh_put(int i)
{
	int k;

	if (i <= NH_TRAP || --nhs[i].refs > 0)
		return;
	for (k = nhs[i].n - 1; k >= 0; k--)	/* nothing points at it any more */
		nhs[i + k].port = -1;
}

/* ----- the kernel's view --------------------------------------------------- */

#define MAXWANT 4096
static struct want want[MAXWANT];
static int nwant;

struct neigh { uint32_t ip; int ifindex; unsigned char mac[6]; };
#define MAXNEIGH 1024
static struct neigh neighs[MAXNEIGH];
static int nneigh;

static int port_of_ifindex(int ifindex)
{
	char name[IF_NAMESIZE];
	int i;

	if (if_indextoname((unsigned)ifindex, name) == NULL)
		return -1;
	if ((i = xcat_port_find(name)) < 0)
		return -1;
	/* A switched port's tap routes nothing: its VLANs' SVIs do, through
	 * the CPU. */
	if (xcat_vlan_switched(xcat_port_asic(i)))
		return -1;
	return xcat_port_asic(i);
}

static struct want *want_find(uint32_t pfx, int len)
{
	int i;

	for (i = 0; i < nwant; i++)
		if (want[i].pfx == pfx && want[i].len == len)
			return &want[i];
	return NULL;
}

/* n = 0: to the CPU. */
static void want_add(uint32_t pfx, int len, const struct path *p, int n)
{
	struct want *w;

	if (want_find(pfx, len) != NULL || nwant == MAXWANT)
		return;		/* the first one said wins; see poll's order */
	w = &want[nwant++];
	w->pfx = pfx;
	w->len = len;
	w->n = n;
	if (n)
		memcpy(w->p, p, sizeof(*p) * (size_t)n);
}

static void want_one(uint32_t pfx, int len, int port, const unsigned char *mac)
{
	struct path p = { .port = port };

	memcpy(p.mac, mac, 6);
	want_add(pfx, len, &p, 1);
}

static const struct neigh *neigh_find(uint32_t ip, int ifindex)
{
	int i;

	for (i = 0; i < nneigh; i++)
		if (neighs[i].ip == ip && neighs[i].ifindex == ifindex)
			return &neighs[i];
	return NULL;
}

/* One netlink dump; cb sees each message of type want_type. */
static int dump(int family, int type, int want_type, void (*cb)(struct nlmsghdr *))
{
	struct {
		struct nlmsghdr n;
		struct rtgenmsg g;
	} req;
	static char buf[32768];
	int s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE), done = 0;

	if (s < 0)
		return -1;
	memset(&req, 0, sizeof(req));
	req.n.nlmsg_len = sizeof(req);
	req.n.nlmsg_type = (unsigned short)type;
	req.n.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	req.g.rtgen_family = (unsigned char)family;
	if (send(s, &req, sizeof(req), 0) < 0) {
		close(s);
		return -1;
	}
	while (!done) {
		ssize_t n = recv(s, buf, sizeof(buf), 0);
		struct nlmsghdr *h;

		if (n <= 0)
			break;
		for (h = (struct nlmsghdr *)buf; NLMSG_OK(h, (size_t)n); h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_type == NLMSG_DONE || h->nlmsg_type == NLMSG_ERROR) {
				done = 1;
				break;
			}
			if (h->nlmsg_type == want_type)
				cb(h);
		}
	}
	close(s);
	return done ? 0 : -1;
}

static void on_addr(struct nlmsghdr *h)
{
	struct ifaddrmsg *m = NLMSG_DATA(h);
	struct rtattr *a = IFA_RTA(m);
	int len = (int)IFA_PAYLOAD(h);

	for (; RTA_OK(a, len); a = RTA_NEXT(a, len))
		if (a->rta_type == IFA_LOCAL && RTA_PAYLOAD(a) == 4) {
			uint32_t ip;

			memcpy(&ip, RTA_DATA(a), 4);
			want_add(ntohl(ip), 32, NULL, 0);	/* our own: the CPU's */
		}
}

static void on_neigh(struct nlmsghdr *h)
{
	struct ndmsg *m = NLMSG_DATA(h);
	struct rtattr *a = (struct rtattr *)((char *)m + NLMSG_ALIGN(sizeof(*m)));
	int len = (int)(h->nlmsg_len - NLMSG_LENGTH(sizeof(*m)));
	struct neigh n = { .ifindex = m->ndm_ifindex };
	int have_ip = 0, have_mac = 0;

	if (m->ndm_family != AF_INET ||
	    !(m->ndm_state & (NUD_REACHABLE | NUD_STALE | NUD_DELAY | NUD_PROBE | NUD_PERMANENT)))
		return;
	for (; RTA_OK(a, len); a = RTA_NEXT(a, len)) {
		if (a->rta_type == NDA_DST && RTA_PAYLOAD(a) == 4) {
			memcpy(&n.ip, RTA_DATA(a), 4);
			n.ip = ntohl(n.ip);
			have_ip = 1;
		} else if (a->rta_type == NDA_LLADDR && RTA_PAYLOAD(a) == 6) {
			memcpy(n.mac, RTA_DATA(a), 6);
			have_mac = 1;
		}
	}
	if (have_ip && have_mac && !(n.mac[0] & 1) && nneigh < MAXNEIGH)
		neighs[nneigh++] = n;
}

/*
 * The paths of one gateway on one interface, or 0 if the chip can't take it:
 * not a front-panel port, or the gateway not resolved yet. weight copies
 * (rtnh_hops + 1) are added, so an uneven split stays uneven.
 */
static int path_add(struct path *p, int n, uint32_t gw, int oif, int weight)
{
	const struct neigh *nb;
	int port, k;

	if ((port = port_of_ifindex(oif)) < 0 || (nb = neigh_find(gw, oif)) == NULL)
		return 0;
	for (k = 0; k < weight; k++) {
		if (n + k >= MAXPATH)
			return 0;
		p[n + k].port = port;
		memcpy(p[n + k].mac, nb->mac, 6);
	}
	return weight;
}

/* Paths sorted, so the kernel's order never makes two groups of one set. */
static int path_cmp(const void *a, const void *b)
{
	const struct path *x = a, *y = b;

	if (x->port != y->port)
		return x->port - y->port;
	return memcmp(x->mac, y->mac, 6);
}

static void on_route(struct nlmsghdr *h)
{
	struct rtmsg *m = NLMSG_DATA(h);
	struct rtattr *a = RTM_RTA(m), *mp = NULL;
	int len = (int)RTM_PAYLOAD(h), oif = 0, have_gw = 0, n = 0, bad = 0;
	uint32_t dst = 0, gw = 0;
	struct path p[MAXPATH];

	if (m->rtm_family != AF_INET || m->rtm_table != RT_TABLE_MAIN)
		return;
	for (; RTA_OK(a, len); a = RTA_NEXT(a, len)) {
		if (a->rta_type == RTA_DST && RTA_PAYLOAD(a) == 4)
			memcpy(&dst, RTA_DATA(a), 4);
		else if (a->rta_type == RTA_GATEWAY && RTA_PAYLOAD(a) == 4) {
			memcpy(&gw, RTA_DATA(a), 4);
			have_gw = 1;
		} else if (a->rta_type == RTA_OIF && RTA_PAYLOAD(a) == 4)
			memcpy(&oif, RTA_DATA(a), 4);
		else if (a->rta_type == RTA_MULTIPATH)
			mp = a;
	}
	dst = ntohl(dst);

	/*
	 * Trapped: a route that is not unicast, is connected (its hosts come
	 * from the neighbours), or has a path the chip can't take -- one that
	 * leaves by an interface that is not a front-panel port, a gateway not
	 * resolved yet, more than MAXPATH paths counting weights. Every path or
	 * none: a route given part of its paths would quietly send their share
	 * elsewhere.
	 */
	if (m->rtm_type == RTN_UNICAST && mp != NULL) {
		struct rtnexthop *nh = RTA_DATA(mp);
		int left = (int)RTA_PAYLOAD(mp);

		while (!bad && RTNH_OK(nh, left)) {
			struct rtattr *na = RTNH_DATA(nh);
			int nlen = nh->rtnh_len - (int)sizeof(*nh), got_gw = 0, k = 0;
			uint32_t g = 0;

			for (; RTA_OK(na, nlen); na = RTA_NEXT(na, nlen))
				if (na->rta_type == RTA_GATEWAY && RTA_PAYLOAD(na) == 4) {
					memcpy(&g, RTA_DATA(na), 4);
					got_gw = 1;
				}
			if (!got_gw || !(k = path_add(p, n, ntohl(g), nh->rtnh_ifindex,
						       nh->rtnh_hops + 1)))
				bad = 1;
			n += k;
			left -= NLMSG_ALIGN(nh->rtnh_len);
			nh = RTNH_NEXT(nh);
		}
	} else if (m->rtm_type == RTN_UNICAST && have_gw)
		bad = !(n = path_add(p, 0, ntohl(gw), oif, 1));
	else
		bad = 1;
	if (bad || n == 0) {
		want_add(dst, m->rtm_dst_len, NULL, 0);
		return;
	}
	qsort(p, (size_t)n, sizeof(*p), path_cmp);
	want_add(dst, m->rtm_dst_len, p, n);
}

/* ----- reconcile ----------------------------------------------------------- */

static int ent_find(uint32_t pfx, int len)
{
	int r;

	for (r = (32 - len) * BAND; r < (33 - len) * BAND; r++)
		if (ents[r].used && ents[r].pfx == pfx && ents[r].len == len)
			return r;
	return -1;
}

static int ent_alloc(int len)
{
	int r;

	for (r = (32 - len) * BAND; r < (33 - len) * BAND; r++)
		if (!ents[r].used)
			return r;
	return -1;
}

/* ----- IPv6 ------------------------------------------------------------------
 *
 * Measured by hand on this chip (findings/210), with the layout read from CPSS
 * as the reference (device/dynamic/210-ipv6):
 *
 *   An IPv6 entry is a whole TCAM row. Column c holds address bits
 *   48c+47..48c (column 2 bits 127..96 and, in its high word, the virtual
 *   router [11:0] and a multicast-source flag [15], both matched as 0;
 *   column 3 no address, matched as 0). Every column's key type, word 1
 *   [19:16], is 5. X and Y as for IPv4. Columns are written 3, 2, 1, 0.
 *   The LTT row and next hops are IPv4's, unchanged.
 *   0x02800208 bit N: IPv6 unicast routing on ingress port N. VLAN word 2
 *   bit 16: IPv6 unicast routing in the VLAN (main.c). Both are needed:
 *   with either alone, a routed packet goes to the CPU.
 *   A MISS WITH NO ::/0 IS DROPPED, as for IPv4, so ::/0 to the CPU sits
 *   below every IPv6 entry.
 *
 * PLACEMENT. IPv6 has 129 prefix lengths, too many for a band each. Entries
 * stay in rows sorted by length, longest first, with gaps; a length can go
 * anywhere between the last longer entry and the first shorter one. With no
 * gap there, one block of entries moves a row towards the nearest gap. A move
 * writes the entry's new row before its old one is reused, so a lookup never
 * falls through to a shorter prefix.
 *
 * LINK-LOCAL. fe80::/10 always goes to the CPU, link-local neighbours are not
 * installed as hosts, and a link-local gateway is resolved on its own
 * interface: an fe80 address is only unique per link.
 */
#define V6_LO        (33 * BAND)		/* the rows after IPv4's bands */
#define V6_DEFAULT   (TCAM_ROWS - 2)		/* ::/0 to the CPU */
#define NENT6        (V6_DEFAULT - V6_LO)
#define ROUTE6_PORTS 0x02800208u
#define TCAM_X1_V6   0x00050000u
#define TCAM_Y1_V6   0x000a0000u		/* ~5 in [19:16] */
#define MAXWANT6     1024
#define MAXNEIGH6    1024

struct ent6 {
	uint8_t pfx[16];
	int len, nh, n, used, seen;
};

struct want6 {
	uint8_t pfx[16];
	int len, n;
	struct path p[MAXPATH];
};

struct neigh6 { uint8_t ip[16]; int ifindex; unsigned char mac[6]; };

static struct ent6 ents6[NENT6];	/* index = row - V6_LO */
static struct want6 want6[MAXWANT6];
static struct neigh6 neighs6[MAXNEIGH6];
static int nwant6, nneigh6, nent6, overflow6;

static int bit6(const uint8_t *a, int k)	/* k = 0: the last bit */
{
	return a[15 - k / 8] >> (k % 8) & 1;
}

static void pfx6_mask(uint8_t *a, int len)
{
	int k;

	for (k = 0; k < 128 - len; k++)
		a[15 - k / 8] &= (uint8_t)~(1u << (k % 8));
}

static int is_ll6(const uint8_t *a)
{
	return a[0] == 0xfe && (a[1] & 0xc0) == 0x80;
}

static void set_ports6(int on)
{
	wr(ROUTE6_PORTS, on ? xcat_port_route_mask() : 0);
}

static void tcam6_invalidate(int row)
{
	int c;

	for (c = 0; c < TCAM_COLS; c++)
		tcam_invalidate(row, c);
}

static void tcam6_set(int row, const uint8_t *pfx, int len)
{
	int c;

	for (c = TCAM_COLS - 1; c >= 0; c--) {
		uint32_t a = TCAM_BASE + (uint32_t)(row * TCAM_COLS + c) * 16;
		uint64_t key = 0, mask = 0;
		uint32_t m1;
		int i, w = c < 2 ? 48 : c == 2 ? 32 : 0;

		for (i = 0; i < w; i++) {
			int k = 48 * c + i;

			key |= (uint64_t)bit6(pfx, k) << i;
			mask |= (uint64_t)(k >= 128 - len) << i;
		}
		if (c == 3)
			mask = 0xffffffffffffull;	/* no address: all 0 */
		m1 = (uint32_t)(mask >> 32) & 0xffff;
		if (c == 2)
			m1 = 0x8fff;			/* VR and MC flag: 0 */
		wr(a + 8, (uint32_t)~key & (uint32_t)mask);
		wr(a + 12, ((uint32_t)~(key >> 32) & m1) | TCAM_Y1_V6);
		wr(a, (uint32_t)key & (uint32_t)mask);
		wr(a + 4, ((uint32_t)(key >> 32) & m1) | TCAM_X1_V6);
	}
}

/* Slot i into its row: the row stops matching, then LTT, then the key. */
static void ent6_write(int i)
{
	int row = V6_LO + i;

	tcam6_invalidate(row);
	ltt_set(row, ents6[i].nh, ents6[i].n);
	tcam6_set(row, ents6[i].pfx, ents6[i].len);
}

static int ent6_find(const uint8_t *pfx, int len)
{
	int i;

	for (i = 0; i < NENT6; i++)
		if (ents6[i].used && ents6[i].len == len && !memcmp(ents6[i].pfx, pfx, 16))
			return i;
	return -1;
}

/* A slot for a prefix of length len, made if need be (see PLACEMENT); -1 if
 * the region is full. The slot may still hold a copy of a moved entry: the
 * caller overwrites it. */
static int ent6_place(int len)
{
	int lo = 0, hi = NENT6, i, h;

	for (i = 0; i < NENT6; i++)
		if (ents6[i].used && ents6[i].len > len)
			lo = i + 1;
	for (i = NENT6 - 1; i >= 0; i--)
		if (ents6[i].used && ents6[i].len < len)
			hi = i;
	for (i = lo; i < hi; i++)
		if (!ents6[i].used)
			return i;
	for (h = hi; h < NENT6 && ents6[h].used; h++)
		;
	if (h < NENT6) {		/* move [hi, h) down a row, last first */
		for (i = h; i > hi; i--) {
			ents6[i] = ents6[i - 1];
			ent6_write(i);
		}
		return hi;
	}
	for (h = lo - 1; h >= 0 && ents6[h].used; h--)
		;
	if (h >= 0) {			/* move (h, lo) up a row, first first */
		for (i = h; i < lo - 1; i++) {
			ents6[i] = ents6[i + 1];
			ent6_write(i);
		}
		return lo - 1;
	}
	return -1;
}

static struct want6 *want6_find(const uint8_t *pfx, int len)
{
	int i;

	for (i = 0; i < nwant6; i++)
		if (want6[i].len == len && !memcmp(want6[i].pfx, pfx, 16))
			return &want6[i];
	return NULL;
}

static void want6_add(const uint8_t *pfx, int len, const struct path *p, int n)
{
	struct want6 *w;
	uint8_t a[16];

	memcpy(a, pfx, 16);
	pfx6_mask(a, len);
	if (want6_find(a, len) != NULL || nwant6 == MAXWANT6)
		return;		/* the first one said wins */
	w = &want6[nwant6++];
	memcpy(w->pfx, a, 16);
	w->len = len;
	w->n = n;
	if (n)
		memcpy(w->p, p, sizeof(*p) * (size_t)n);
}

static const struct neigh6 *neigh6_find(const uint8_t *ip, int ifindex)
{
	int i;

	for (i = 0; i < nneigh6; i++)
		if (neighs6[i].ifindex == ifindex && !memcmp(neighs6[i].ip, ip, 16))
			return &neighs6[i];
	return NULL;
}

static void on_neigh6(struct nlmsghdr *h)
{
	struct ndmsg *m = NLMSG_DATA(h);
	struct rtattr *a = (struct rtattr *)((char *)m + NLMSG_ALIGN(sizeof(*m)));
	int len = (int)(h->nlmsg_len - NLMSG_LENGTH(sizeof(*m)));
	struct neigh6 n = { .ifindex = m->ndm_ifindex };
	int have_ip = 0, have_mac = 0;

	if (m->ndm_family != AF_INET6 ||
	    !(m->ndm_state & (NUD_REACHABLE | NUD_STALE | NUD_DELAY | NUD_PROBE | NUD_PERMANENT)))
		return;
	for (; RTA_OK(a, len); a = RTA_NEXT(a, len)) {
		if (a->rta_type == NDA_DST && RTA_PAYLOAD(a) == 16) {
			memcpy(n.ip, RTA_DATA(a), 16);
			have_ip = 1;
		} else if (a->rta_type == NDA_LLADDR && RTA_PAYLOAD(a) == 6) {
			memcpy(n.mac, RTA_DATA(a), 6);
			have_mac = 1;
		}
	}
	if (have_ip && have_mac && !(n.mac[0] & 1) && n.ip[0] != 0xff && nneigh6 < MAXNEIGH6)
		neighs6[nneigh6++] = n;
}

static void on_addr6(struct nlmsghdr *h)
{
	struct ifaddrmsg *m = NLMSG_DATA(h);
	struct rtattr *a = IFA_RTA(m);
	int len = (int)IFA_PAYLOAD(h);

	if (m->ifa_family != AF_INET6)
		return;
	for (; RTA_OK(a, len); a = RTA_NEXT(a, len))
		if (a->rta_type == IFA_ADDRESS && RTA_PAYLOAD(a) == 16 &&
		    !is_ll6(RTA_DATA(a)))
			want6_add(RTA_DATA(a), 128, NULL, 0);	/* our own: the CPU's */
}

static int path6_add(struct path *p, int n, const uint8_t *gw, int oif, int weight)
{
	const struct neigh6 *nb;
	int port, k;

	if ((port = port_of_ifindex(oif)) < 0 || (nb = neigh6_find(gw, oif)) == NULL)
		return 0;
	for (k = 0; k < weight; k++) {
		if (n + k >= MAXPATH)
			return 0;
		p[n + k].port = port;
		memcpy(p[n + k].mac, nb->mac, 6);
	}
	return weight;
}

/* As on_route: every path or the CPU. */
static void on_route6(struct nlmsghdr *h)
{
	struct rtmsg *m = NLMSG_DATA(h);
	struct rtattr *a = RTM_RTA(m), *mp = NULL;
	int len = (int)RTM_PAYLOAD(h), oif = 0, have_gw = 0, n = 0, bad = 0;
	uint8_t dst[16] = { 0 }, gw[16];
	struct path p[MAXPATH];

	if (m->rtm_family != AF_INET6 || m->rtm_table != RT_TABLE_MAIN)
		return;
	for (; RTA_OK(a, len); a = RTA_NEXT(a, len)) {
		if (a->rta_type == RTA_DST && RTA_PAYLOAD(a) == 16)
			memcpy(dst, RTA_DATA(a), 16);
		else if (a->rta_type == RTA_GATEWAY && RTA_PAYLOAD(a) == 16) {
			memcpy(gw, RTA_DATA(a), 16);
			have_gw = 1;
		} else if (a->rta_type == RTA_OIF && RTA_PAYLOAD(a) == 4)
			memcpy(&oif, RTA_DATA(a), 4);
		else if (a->rta_type == RTA_MULTIPATH)
			mp = a;
	}
	if (m->rtm_type == RTN_UNICAST && mp != NULL) {
		struct rtnexthop *nh = RTA_DATA(mp);
		int left = (int)RTA_PAYLOAD(mp);

		while (!bad && RTNH_OK(nh, left)) {
			struct rtattr *na = RTNH_DATA(nh);
			int nlen = nh->rtnh_len - (int)sizeof(*nh), got_gw = 0, k = 0;
			uint8_t g[16];

			for (; RTA_OK(na, nlen); na = RTA_NEXT(na, nlen))
				if (na->rta_type == RTA_GATEWAY && RTA_PAYLOAD(na) == 16) {
					memcpy(g, RTA_DATA(na), 16);
					got_gw = 1;
				}
			if (!got_gw || !(k = path6_add(p, n, g, nh->rtnh_ifindex,
							nh->rtnh_hops + 1)))
				bad = 1;
			n += k;
			left -= NLMSG_ALIGN(nh->rtnh_len);
			nh = RTNH_NEXT(nh);
		}
	} else if (m->rtm_type == RTN_UNICAST && have_gw)
		bad = !(n = path6_add(p, 0, gw, oif, 1));
	else
		bad = 1;
	if (bad || n == 0) {
		want6_add(dst, m->rtm_dst_len, NULL, 0);
		return;
	}
	qsort(p, (size_t)n, sizeof(*p), path_cmp);
	want6_add(dst, m->rtm_dst_len, p, n);
}

static void route6_poll(void)
{
	static const uint8_t ll[16] = { 0xfe, 0x80 };
	int i, r, short_ = 0;

	nwant6 = 0;
	nneigh6 = 0;
	if (dump(AF_INET6, RTM_GETNEIGH, RTM_NEWNEIGH, on_neigh6) != 0)
		return;
	/* Precedence: our own, link-local, routes, then hosts. */
	if (dump(AF_INET6, RTM_GETADDR, RTM_NEWADDR, on_addr6) != 0)
		return;
	want6_add(ll, 10, NULL, 0);
	if (dump(AF_INET6, RTM_GETROUTE, RTM_NEWROUTE, on_route6) != 0)
		return;
	for (i = 0; i < nneigh6; i++) {
		int port = port_of_ifindex(neighs6[i].ifindex);
		struct path p = { .port = port };

		if (port < 0 || is_ll6(neighs6[i].ip))
			continue;
		memcpy(p.mac, neighs6[i].mac, 6);
		want6_add(neighs6[i].ip, 128, &p, 1);
	}

	pthread_mutex_lock(&lock);
	/* Changed and gone first, so the room they leave is there for new. */
	for (r = 0; r < NENT6; r++)
		ents6[r].seen = 0;
	for (i = 0; i < nwant6; i++) {
		struct want6 *w = &want6[i];
		int nh = NH_TRAP, n = w->n;

		if ((r = ent6_find(w->pfx, w->len)) < 0)
			continue;
		if (n && (nh = nh_get(w->p, n)) < 0)
			nh = NH_TRAP;
		if (nh == NH_TRAP)
			n = 1;
		if (ents6[r].nh != nh) {
			ltt_set(V6_LO + r, nh, n);
			nh_put(ents6[r].nh);
			ents6[r].nh = nh;
			ents6[r].n = n;
		} else
			nh_put(nh);
		ents6[r].seen = 1;
		w->n = -1;			/* done */
	}
	for (r = 0; r < NENT6; r++) {
		if (!ents6[r].used || ents6[r].seen)
			continue;
		tcam6_invalidate(V6_LO + r);
		nh_put(ents6[r].nh);
		ents6[r].used = 0;
		nent6--;
	}
	for (i = 0; i < nwant6; i++) {
		struct want6 *w = &want6[i];
		int nh = NH_TRAP, n = w->n;

		if (n < 0)
			continue;
		if (n && (nh = nh_get(w->p, n)) < 0)
			nh = NH_TRAP;
		if (nh == NH_TRAP)
			n = 1;
		if ((r = ent6_place(w->len)) < 0) {
			nh_put(nh);
			short_++;
			continue;
		}
		memcpy(ents6[r].pfx, w->pfx, 16);
		ents6[r].len = w->len;
		ents6[r].nh = nh;
		ents6[r].n = n;
		ents6[r].used = 1;
		ents6[r].seen = 1;
		ent6_write(r);
		nent6++;
	}
	if (!!short_ != overflow6) {
		overflow6 = !!short_;
		set_ports6(!overflow6);
		fprintf(stderr, TAG ": route: %s\n", overflow6
			? "an IPv6 route does not fit: IPv6 routing in the chip is off, the kernel routes it all"
			: "every IPv6 route fits again: IPv6 routing in the chip is back on");
	}
	pthread_mutex_unlock(&lock);
}

static void route6_init(void)
{
	static const uint8_t any[16];

	ltt_set(V6_DEFAULT, NH_TRAP, 1);
	tcam6_set(V6_DEFAULT, any, 0);
}

int xcat_route6_capacity(void) { return enabled ? NENT6 : 0; }

void xcat_route6_dump(FILE *out)
{
	int r, k, n = 0;
	char buf[INET6_ADDRSTRLEN];

	pthread_mutex_lock(&lock);
	fprintf(out, "{\"ok\":true,\"result\":[");
	for (r = 0; r < NENT6; r++) {
		const struct ent6 *e = &ents6[r];

		if (!e->used)
			continue;
		inet_ntop(AF_INET6, e->pfx, buf, sizeof(buf));
		fprintf(out, "%s{\"prefix\":\"%s/%d\",\"ecmp\":%d,\"row\":%d", n++ ? "," : "",
			buf, e->len, e->n > 1, V6_LO + r);
		if (e->nh == NH_TRAP) {
			fprintf(out, ",\"to\":\"cpu\"}");
			continue;
		}
		fprintf(out, ",\"paths\":[");
		for (k = 0; k < e->n; k++)
			fprintf(out, "%s%d", k ? "," : "", nhs[e->nh + k].port);
		fprintf(out, "]}");
	}
	fprintf(out, "]%s}\n", overflow6 ? ",\"partial\":true" : "");
	pthread_mutex_unlock(&lock);
}


static void set_ports(int on)
{
	wr(ROUTE_PORTS, on ? xcat_port_route_mask() : 0);
}

void xcat_route_poll(void)
{
	int i, r, short_ = 0;

	if (!enabled)
		return;
	nwant = 0;
	nneigh = 0;
	/* Order is precedence: our own addresses, then routes, then hosts. */
	if (dump(AF_INET, RTM_GETNEIGH, RTM_NEWNEIGH, on_neigh) != 0 ||
	    dump(AF_INET, RTM_GETADDR, RTM_NEWADDR, on_addr) != 0 ||
	    dump(AF_INET, RTM_GETROUTE, RTM_NEWROUTE, on_route) != 0)
		return;		/* a partial view would delete what it missed */
	for (i = 0; i < nneigh; i++) {
		int port = port_of_ifindex(neighs[i].ifindex);

		if (port >= 0)
			want_one(neighs[i].ip, 32, port, neighs[i].mac);
	}

	pthread_mutex_lock(&lock);
	for (r = 0; r < NENT; r++)
		ents[r].seen = 0;
	for (i = 0; i < nwant; i++) {
		struct want *w = &want[i];
		uint32_t mask = w->len ? ~0u << (32 - w->len) : 0;
		int nh = NH_TRAP, n = w->n;

		w->pfx &= mask;
		if (n && (nh = nh_get(w->p, n)) < 0)
			nh = NH_TRAP;		/* out of next hops: the kernel's */
		if (nh == NH_TRAP)
			n = 1;
		if ((r = ent_find(w->pfx, w->len)) >= 0) {
			if (ents[r].nh != nh) {
				ltt_set(r, nh, n);
				nh_put(ents[r].nh);
				ents[r].nh = nh;
				ents[r].n = n;
			} else
				nh_put(nh);	/* the entry already holds one */
			ents[r].seen = 1;
			continue;
		}
		if ((r = ent_alloc(w->len)) < 0) {
			nh_put(nh);
			short_++;
			continue;
		}
		ltt_set(r, nh, n);
		tcam_set(r, w->pfx, w->len);
		ents[r] = (struct ent){ w->pfx, w->len, nh, n, 1, 1 };
		nent++;
	}
	for (r = 0; r < NENT; r++) {
		if (!ents[r].used || ents[r].seen)
			continue;
		tcam_invalidate(r, 0);
		nh_put(ents[r].nh);
		ents[r].used = 0;
		nent--;
	}
	if (!!short_ != overflow) {
		overflow = !!short_;
		set_ports(!overflow);
		fprintf(stderr, TAG ": route: %s\n", overflow
			? "a route does not fit: routing in the chip is off, the kernel routes everything"
			: "every route fits again: routing in the chip is back on");
	}
	pthread_mutex_unlock(&lock);
	route6_poll();
}

void xcat_route_init(void)
{
	unsigned char mac[6];
	struct ifreq ifr;
	int s, r, c;

	for (r = 0; r < NNH; r++)
		nhs[r].port = -1;
	if (xcat_nports() == 0)
		return;

	/* Nothing may match before the table is ours. */
	for (r = 0; r < TCAM_ROWS; r++)
		for (c = 0; c < TCAM_COLS; c++)
			tcam_invalidate(r, c);
	nh_write(NH_TRAP);
	ltt_set(DEFAULT_ROW, NH_TRAP, 1);
	tcam_set(DEFAULT_ROW, 0, 0);
	route6_init();

	/* The router MAC base, from the first port's address: the taps share
	 * their first five bytes. */
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, IFNAMSIZ, "%s", xcat_port_name(0));
	s = socket(AF_INET, SOCK_DGRAM, 0);
	if (s >= 0 && ioctl(s, SIOCGIFHWADDR, &ifr) == 0) {
		memcpy(mac, ifr.ifr_hwaddr.sa_data, 6);
		wr(RMAC_HI, mac[0]);
		wr(RMAC_LO, (uint32_t)mac[1] << 24 | mac[2] << 16 | mac[3] << 8 | mac[4]);
	}
	if (s >= 0)
		close(s);

	wr(PKT_HASH, PKT_HASH_IP_L4);
	wr(EXC_V4, (rd(EXC_V4) & ~EXC_TTL) | EXC_TTL_TRAP);
	wr(EXC_V6, (rd(EXC_V6) & ~EXC_TTL) | EXC_TTL_TRAP);
	set_ports(1);
	set_ports6(1);
	enabled = 1;
	printf("router       IPv4 and IPv6 in the chip: %d + %d rows, ports %#010x\n",
	       NENT, NENT6, xcat_port_route_mask());
}

int xcat_route_enabled(void) { return enabled; }
int xcat_route_capacity(void) { return enabled ? NENT : 0; }
int xcat_route_max_paths(void) { return enabled ? MAXPATH : 0; }

void xcat_route_dump(FILE *out)
{
	int r, n = 0;

	pthread_mutex_lock(&lock);
	fprintf(out, "{\"ok\":true,\"result\":[");
	for (r = 0; r < NENT; r++) {
		const struct ent *e = &ents[r];
		int i, k;

		if (!e->used)
			continue;
		fprintf(out, "%s{\"prefix\":\"%u.%u.%u.%u/%d\",\"intf\":%d,\"ecmp\":%d,\"row\":%d",
			n++ ? "," : "", e->pfx >> 24, (e->pfx >> 16) & 0xff,
			(e->pfx >> 8) & 0xff, e->pfx & 0xff, e->len, e->nh,
			e->n > 1, r);
		if (e->nh == NH_TRAP) {
			fprintf(out, ",\"to\":\"cpu\"}");
			continue;
		}
		fprintf(out, ",\"paths\":[");
		for (k = 0; k < e->n; k++) {
			const struct nh *h = &nhs[e->nh + k];

			fprintf(out, "%s{\"port\":%d,\"mac\":\"", k ? "," : "", h->port);
			for (i = 0; i < 6; i++)
				fprintf(out, "%02x%s", h->mac[i], i < 5 ? ":" : "\"}");
		}
		fprintf(out, "]}");
	}
	fprintf(out, "]%s}\n", overflow ? ",\"partial\":true" : "");
	pthread_mutex_unlock(&lock);
}
