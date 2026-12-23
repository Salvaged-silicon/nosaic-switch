/* SPDX-License-Identifier: Apache-2.0 */
/*
 * VLANs, trunks and routed VLAN interfaces on the xCat, and the chip side of
 * the spanning tree: switchapi 1.2 and 1.4, with the same rules as the
 * Broadcom and FM6000 datapaths (docs/vlan.md, docs/stp.md).
 *
 * THE MODEL
 *
 * A port is routed -- alone in its service VLAN (tap_<name>=<port>:<vlan>),
 * its tap carrying its traffic -- until it joins a user VLAN. Then it is
 * switched: it leaves its service VLAN, its tap goes silent (carrier off), and
 * whatever it sends the CPU in a VLAN goes to that VLAN's SVI, vlan<VID>, or
 * nowhere. One untagged (native) VLAN per port; any number tagged.
 *
 * THE CHIP, ALL MEASURED ON THE SWITCH (findings/213)
 *
 *   VLAN entry      0x0a200000 + vid * 0x20, eight words written whole and in
 *                   order (main.c says why). Word 0 [0] valid, [2] the CPU a
 *                   member, [18] IPv4 control to the CPU; a port's member bit
 *                   then its tagged bit from bit 24 + 2 * port, port 27's at
 *                   119 and 120; word 2 [31:24] the spanning-tree group;
 *                   word 3 [7] IPv6 control to the CPU (VLAN_W3_CPU).
 *   STG entry       0x0a080000 + stg * 0x10, written whole: two bits a port,
 *                   0 disabled, 1 blocking, 2 learning, 3 forwarding. A
 *                   blocking port neither receives nor sends in the group's
 *                   VLANs. Group 0 is the service VLANs', all 0, as reset.
 *   Bridge port 0   0x02000000 + port * 0x1000, [21] ingress filtering: a
 *                   frame tagged for a VLAN the port is not in is dropped.
 *                   Off as reset, which bridges it; on for every port here.
 *   Bridge port 1   0x02000010 + port * 0x1000, [22:21] accepted frames: 0
 *                   all, 1 tagged only, 2 untagged only.
 *   BPDUs           trapped to the CPU by the reserved-multicast command for
 *                   01:80:c2:00:00:00 (main.c), and still trapped from a
 *                   blocking port.
 *
 * SENDING FROM AN SVI
 *
 * The CPU sends to one port at a time, tagged or not as the port's membership
 * says (XCAT_PKT_TAGGED). A unicast frame goes to the port its destination was
 * last heard from, if this side has heard it; anything else is copied to every
 * member that has link and is forwarding. Doing the flood here rather than in
 * the chip keeps a blocked port blocked for the CPU's frames too.
 *
 * LOCKING
 *
 * vlan_lock over the VLAN state; it is taken by the socket thread (the ops)
 * and the main thread (frames). The spanning tree is called with it held, so
 * the order is vlan -> rstp, and the callbacks the spanning tree makes into
 * here (rstp_host below) take only stg_lock or heard_lock, never vlan_lock.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <linux/if_tun.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

#include "rstp.h"
#include "tapbridge.h"
#include "xcat.h"
#include "xcat_uapi.h"

#define MAX_VID       4096
#define NPORT         28		/* ASIC ports 0-27 */
#define MAX_SVI       64
#define STG_USER      1

#define VLAN_ENTRY(v)     (0x0a200000u + (uint32_t)(v) * 0x20)
#define VLAN_WORDS        8
#define VLAN_W0_VALID     0x00000003u	/* [0] valid, [1] as reset VLAN 1 has it */
#define VLAN_W0_CPU       ((1u << 2) | (1u << 18))
#define VLAN_W3_CPU       (1u << 7)	/* IPv6 control to the CPU (main.c) */
#define VLAN_W3_RESET     0x000fff02u
#define STG_ENTRY(g)      (0x0a080000u + (uint32_t)(g) * 0x10)
#define BRG_PORT0(p)      (0x02000000u + (uint32_t)(p) * 0x1000)
#define BRG_INGRESS_FILT  (1u << 21)
#define BRG_PORT1(p)      (0x02000010u + (uint32_t)(p) * 0x1000)
#define BRG_ACCEPT_MASK   (3u << 21)
#define BRG_ACCEPT_TAGGED (1u << 21)

struct svi {
	int vid, fd, carrier;
	unsigned char mac[6];
	unsigned long rx, tx, drop;
};

static pthread_mutex_t vlan_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned char user_vid[MAX_VID];
static uint32_t members[MAX_VID], tagged[MAX_VID];	/* bit = ASIC port */
static int native_of[NPORT];				/* 0: none */
static volatile int nvlans_of[NPORT];			/* > 0: switched */
static struct svi svis[MAX_SVI];
static int svi_of[MAX_VID];				/* index + 1, 0 none */
static unsigned long st_nosvi, st_notmember;

static int bit(int port) { return port == 27 ? 119 : 24 + 2 * port; }

static void say(char *err, size_t n, const char *fmt, int a)
{
	if (err != NULL && n > 0)
		snprintf(err, n, fmt, a);
}

/* ----- the chip ----------------------------------------------------------- */

static void entry_write(int vid)
{
	uint32_t w[VLAN_WORDS] = { 0, 0, 0, VLAN_W3_RESET };
	int p, i;

	if (user_vid[vid]) {
		w[0] = VLAN_W0_VALID | (svi_of[vid] ? VLAN_W0_CPU : 0);
		if (svi_of[vid])
			w[3] |= VLAN_W3_CPU;
		w[2] = (uint32_t)STG_USER << 24;
		for (p = 0; p < NPORT; p++) {
			int b = bit(p);

			if (!(members[vid] & (1u << p)))
				continue;
			w[b / 32] |= 1u << (b % 32);
			if (tagged[vid] & (1u << p))
				w[(b + 1) / 32] |= 1u << ((b + 1) % 32);
		}
	}
	for (i = 0; i < VLAN_WORDS; i++)
		xcat_reg_write(VLAN_ENTRY(vid) + 4 * i, w[i]);
}

static void rmw(uint32_t addr, uint32_t mask, uint32_t val)
{
	uint32_t v = 0;

	if (xcat_reg_read(addr, &v) == 0)
		xcat_reg_write(addr, (v & ~mask) | (val & mask));
}

static pthread_mutex_t stg_lock = PTHREAD_MUTEX_INITIALIZER;
static int stg_state[NPORT];

static void stg_write(void)
{
	uint32_t w[4] = { 0, 0, 0, 0 };
	int p, i;

	for (p = 0; p < NPORT; p++)
		w[p / 16] |= (uint32_t)(stg_state[p] & 3) << (2 * (p % 16));
	for (i = 0; i < 4; i++)
		xcat_reg_write(STG_ENTRY(STG_USER) + 4 * i, w[i]);
}

static void stg_set(int port, int state)
{
	if (port < 0 || port >= NPORT)
		return;
	pthread_mutex_lock(&stg_lock);
	if (stg_state[port] != state) {
		stg_state[port] = state;
		stg_write();
	}
	pthread_mutex_unlock(&stg_lock);
}

/* A port's ingress as its memberships say, and in or out of its service
 * VLAN. xcat_vlan_start() applies it to every port first. */
static void port_apply(int port)
{
	int sw = nvlans_of[port] > 0;

	/*
	 * Ingress filtering always, routed too. A port without it bridges
	 * frames tagged for any VLAN that exists. A routed port taken out of a
	 * VLAN, still cabled to a trunk carrying that VLAN, then fed the VLAN
	 * from outside the spanning tree: the first loop test on the switch
	 * stormed through exactly that (findings/213).
	 */
	rmw(BRG_PORT0(port), BRG_INGRESS_FILT, BRG_INGRESS_FILT);
	rmw(BRG_PORT1(port), BRG_ACCEPT_MASK, sw && !native_of[port] ? BRG_ACCEPT_TAGGED : 0);
	if (sw && native_of[port])
		xcat_port_pvid(port, native_of[port]);
	xcat_port_routed(port, !sw);
}

/* ----- where a unicast destination was last heard ------------------------- */

#define NHEARD 1024
#define HEARD_AGE 300

struct heard { unsigned char mac[6]; uint16_t vid; int port; time_t when; };
static struct heard heard[NHEARD];
static pthread_mutex_t heard_lock = PTHREAD_MUTEX_INITIALIZER;

static unsigned heard_slot(const unsigned char *mac, int vid)
{
	return ((unsigned)mac[3] * 31u + (unsigned)mac[4] * 7u + mac[5] + (unsigned)vid * 13u) %
	       NHEARD;
}

static void heard_add(const unsigned char *mac, int vid, int port)
{
	struct heard *h = &heard[heard_slot(mac, vid)];

	if (mac[0] & 1)
		return;
	pthread_mutex_lock(&heard_lock);
	memcpy(h->mac, mac, 6);
	h->vid = (uint16_t)vid;
	h->port = port;
	h->when = time(NULL);
	pthread_mutex_unlock(&heard_lock);
}

static int heard_port(const unsigned char *mac, int vid)
{
	struct heard *h = &heard[heard_slot(mac, vid)];
	int port = -1;

	pthread_mutex_lock(&heard_lock);
	if (h->when != 0 && h->vid == vid && !memcmp(h->mac, mac, 6) &&
	    time(NULL) - h->when < HEARD_AGE)
		port = h->port;
	pthread_mutex_unlock(&heard_lock);
	return port;
}

static void heard_flush(int port)
{
	int i;

	pthread_mutex_lock(&heard_lock);
	for (i = 0; i < NHEARD; i++)
		if (heard[i].when != 0 && (port < 0 || heard[i].port == port))
			heard[i].when = 0;
	pthread_mutex_unlock(&heard_lock);
}

/* ----- the spanning tree's chip calls ------------------------------------- */

static int host_link(int port) { return xcat_asic_link(port); }
static int host_speed(int port) { return xcat_asic_speed(port); }
static void host_state(int port, int state) { stg_set(port, state); }

static void host_flush(int port)
{
	heard_flush(port);
	xcat_fdb_flush_port(port);
}

/* Every user VLAN entry already names STG_USER. */
static void host_vlan(int vid) { (void)vid; }

static const struct nosaic_rstp_host rstp_host = {
	host_link, host_speed, host_state, host_flush, host_vlan,
};

void xcat_vlan_start(void)
{
	int p;

	for (p = 0; p < NPORT; p++)
		stg_state[p] = NOSAIC_STP_FORWARD;
	pthread_mutex_lock(&stg_lock);
	stg_write();
	pthread_mutex_unlock(&stg_lock);
	nosaic_rstp_start_host(&rstp_host, STG_USER);
	for (p = 0; p < nosaic_tap_count(); p++) {
		int port = -1;

		if (nosaic_tap_info(p, NULL, &port, NULL, NULL, NULL) == 0 && port >= 0 &&
		    port < NPORT)
			rmw(BRG_PORT0(port), BRG_INGRESS_FILT, BRG_INGRESS_FILT);
	}
}

/* ----- the contract ------------------------------------------------------- */

static int tap_by_name(const char *name, int *port)
{
	int i;

	for (i = 0; i < nosaic_tap_count(); i++) {
		const char *n = NULL;

		if (nosaic_tap_info(i, &n, port, NULL, NULL, NULL) == 0 && n != NULL &&
		    strcmp(n, name) == 0)
			return *port >= 0 && *port < NPORT ? i : -1;
	}
	return -1;
}

static int tap_by_port(int port)
{
	int i, p;

	for (i = 0; i < nosaic_tap_count(); i++)
		if (nosaic_tap_info(i, NULL, &p, NULL, NULL, NULL) == 0 && p == port)
			return i;
	return -1;
}

static int reserved(int vid)
{
	int i, v;

	for (i = 0; i < nosaic_tap_count(); i++)
		if (nosaic_tap_info(i, NULL, NULL, &v, NULL, NULL) == 0 && v == vid)
			return 1;
	return 0;
}

int nosaic_vlan_add(int vid, char *err, size_t n)
{
	if (vid < 1 || vid > 4094) {
		say(err, n, "vlan %d out of range 1-4094", vid);
		return -1;
	}
	if (reserved(vid)) {
		say(err, n, "vlan %d is reserved: this datapath uses it for a routed port", vid);
		return -1;
	}
	pthread_mutex_lock(&vlan_lock);
	if (!user_vid[vid]) {
		user_vid[vid] = 1;
		members[vid] = tagged[vid] = 0;
		entry_write(vid);
		nosaic_rstp_vlan(vid);
		printf("vlan: %d created\n", vid);
		fflush(stdout);
	}
	pthread_mutex_unlock(&vlan_lock);
	return 0;
}

/* Out of one VLAN; routed again when it was the last. vlan_lock held. */
static void leave(int tap, int port, int vid)
{
	if (!(members[vid] & (1u << port)))
		return;
	members[vid] &= ~(1u << port);
	tagged[vid] &= ~(1u << port);
	if (native_of[port] == vid)
		native_of[port] = 0;
	entry_write(vid);
	if (--nvlans_of[port] == 0) {
		nosaic_rstp_iface(tap, 0);
		stg_set(port, NOSAIC_STP_FORWARD);
		host_flush(port);
	}
	port_apply(port);
}

int nosaic_vlan_port_set(const char *name, int vid, int is_tagged, char *err, size_t n)
{
	int port = -1, tap = tap_by_name(name, &port), was, old = 0;

	if (tap < 0) {
		if (err != NULL)
			snprintf(err, n, "no such port %s", name);
		return -1;
	}
	pthread_mutex_lock(&vlan_lock);
	if (vid < 1 || vid > 4094 || !user_vid[vid]) {
		pthread_mutex_unlock(&vlan_lock);
		say(err, n, "vlan %d does not exist", vid);
		return -1;
	}
	/* One native VLAN: an untagged membership replaces the last one, which
	 * it leaves after joining this one, so the port is never briefly routed. */
	if (!is_tagged && native_of[port] && native_of[port] != vid)
		old = native_of[port];
	was = !!(members[vid] & (1u << port));
	members[vid] |= 1u << port;
	if (is_tagged) {
		tagged[vid] |= 1u << port;
		if (native_of[port] == vid)
			native_of[port] = 0;
	} else {
		tagged[vid] &= ~(1u << port);
		native_of[port] = vid;
	}
	if (!was && nvlans_of[port]++ == 0) {
		/* Discarding first if the tree is on: not one frame into a loop. */
		nosaic_rstp_iface(tap, 1);
		stg_set(port, nosaic_rstp_port_state(port));
		host_flush(port);
	}
	port_apply(port);
	entry_write(vid);
	if (old)
		leave(tap, port, old);
	pthread_mutex_unlock(&vlan_lock);
	return 0;
}

int nosaic_vlan_port_del(const char *name, int vid, char *err, size_t n)
{
	int port = -1, tap = tap_by_name(name, &port);

	if (tap < 0) {
		if (err != NULL)
			snprintf(err, n, "no such port %s", name);
		return -1;
	}
	pthread_mutex_lock(&vlan_lock);
	if (vid >= 1 && vid <= 4094 && user_vid[vid])
		leave(tap, port, vid);
	pthread_mutex_unlock(&vlan_lock);
	return 0;
}

int nosaic_vlan_del(int vid, char *err, size_t n)
{
	int p;

	pthread_mutex_lock(&vlan_lock);
	if (vid < 1 || vid > 4094 || !user_vid[vid]) {
		pthread_mutex_unlock(&vlan_lock);
		return 0;
	}
	if (svi_of[vid]) {
		pthread_mutex_unlock(&vlan_lock);
		if (err != NULL)
			snprintf(err, n, "vlan %d has a routed interface; remove vlan%d first",
				 vid, vid);
		return -1;
	}
	for (p = 0; p < NPORT; p++)
		if (members[vid] & (1u << p))
			leave(tap_by_port(p), p, vid);
	user_vid[vid] = 0;
	entry_write(vid);
	pthread_mutex_unlock(&vlan_lock);
	printf("vlan: %d removed\n", vid);
	fflush(stdout);
	return 0;
}

int nosaic_svi_add(int vid, char *err, size_t n)
{
	char name[IFNAMSIZ];
	struct svi *s = NULL;
	int i;

	pthread_mutex_lock(&vlan_lock);
	if (vid < 1 || vid > 4094 || !user_vid[vid]) {
		pthread_mutex_unlock(&vlan_lock);
		say(err, n, "vlan %d does not exist", vid);
		return -1;
	}
	if (svi_of[vid]) {
		pthread_mutex_unlock(&vlan_lock);
		return 0;
	}
	for (i = 0; i < MAX_SVI; i++)
		if (svis[i].vid == 0) {
			s = &svis[i];
			break;
		}
	if (s == NULL) {
		pthread_mutex_unlock(&vlan_lock);
		say(err, n, "no room for another routed VLAN interface (%d)", MAX_SVI);
		return -1;
	}
	snprintf(name, sizeof(name), "vlan%d", vid);
	memset(s, 0, sizeof(*s));
	if (xcat_tap_create(name, i, &s->fd, s->mac) != 0) {
		pthread_mutex_unlock(&vlan_lock);
		if (err != NULL)
			snprintf(err, n, "%s: could not make its tap", name);
		return -1;
	}
	s->vid = vid;
	s->carrier = -1;
	svi_of[vid] = i + 1;
	/* Frames for its address to the CPU, and the CPU into the VLAN. */
	if (xcat_fdb_cpu(s->mac, vid) != 0)
		fprintf(stderr, "vlan: %s: no FDB entry for its address; it will hear "
			"broadcasts only\n", name);
	entry_write(vid);
	pthread_mutex_unlock(&vlan_lock);
	printf("vlan: %s on vlan %d, mac %02x:%02x:%02x:%02x:%02x:%02x\n", name, vid,
	       s->mac[0], s->mac[1], s->mac[2], s->mac[3], s->mac[4], s->mac[5]);
	fflush(stdout);
	return 0;
}

int nosaic_svi_del(int vid, char *err, size_t n)
{
	struct svi *s;

	(void)err;
	(void)n;
	pthread_mutex_lock(&vlan_lock);
	if (vid < 1 || vid > 4094 || !svi_of[vid]) {
		pthread_mutex_unlock(&vlan_lock);
		return 0;
	}
	s = &svis[svi_of[vid] - 1];
	svi_of[vid] = 0;
	entry_write(vid);
	close(s->fd);			/* not persistent: the interface goes with it */
	memset(s, 0, sizeof(*s));
	pthread_mutex_unlock(&vlan_lock);
	printf("vlan: vlan%d removed\n", vid);
	fflush(stdout);
	return 0;
}

void nosaic_vlan_query(FILE *out)
{
	int vid, first = 1, p;

	pthread_mutex_lock(&vlan_lock);
	fprintf(out, "{\"ok\":true,\"result\":[");
	for (vid = 1; vid <= 4094; vid++) {
		int firstm = 1;

		if (!user_vid[vid])
			continue;
		fprintf(out, "%s{\"VID\":%d,\"SVI\":%s,\"Members\":[", first ? "" : ",", vid,
			svi_of[vid] ? "true" : "false");
		first = 0;
		for (p = 0; p < NPORT; p++) {
			const char *name = NULL;
			int t;

			if (!(members[vid] & (1u << p)) || (t = tap_by_port(p)) < 0 ||
			    nosaic_tap_info(t, &name, NULL, NULL, NULL, NULL) != 0)
				continue;
			fprintf(out, "%s{\"Port\":\"%s\",\"Tagged\":%s,\"Tunnel\":false,"
				"\"SVID\":0,\"TPID\":33024}", firstm ? "" : ",", name,
				tagged[vid] & (1u << p) ? "true" : "false");
			firstm = 0;
		}
		fprintf(out, "]}");
	}
	fprintf(out, "]}\n");
	pthread_mutex_unlock(&vlan_lock);
}

/* ----- frames ------------------------------------------------------------- */

int xcat_vlan_switched(int port)
{
	return port >= 0 && port < NPORT && nvlans_of[port] > 0;
}

/* The VLAN to send the agents' untagged frames (LLDP, BPDUs) of a switched
 * port in: one it is a member of, or the egress filter drops them. */
int xcat_vlan_any(int port)
{
	int vid;

	if (!xcat_vlan_switched(port))
		return 0;
	if (native_of[port])
		return native_of[port];
	for (vid = 1; vid <= 4094; vid++)
		if (members[vid] & (1u << port))
			return vid;
	return 0;
}

int xcat_vlan_rx(int port, int vid, int flags, unsigned char *f, int len)
{
	struct svi *s;

	if (!xcat_vlan_switched(port))
		return 0;
	pthread_mutex_lock(&vlan_lock);
	if (vid < 1 || vid > 4094 || !(members[vid] & (1u << port))) {
		st_notmember++;
	} else if (!svi_of[vid]) {
		st_nosvi++;
	} else {
		s = &svis[svi_of[vid] - 1];
		if ((flags & XCAT_PKT_TAGGED) && len >= 18 && f[12] == 0x81 && f[13] == 0x00) {
			memmove(f + 12, f + 16, (size_t)len - 16);
			len -= 4;
		}
		heard_add(f + 6, vid, port);
		if (write(s->fd, f, (size_t)len) == len)
			s->rx++;
		else
			s->drop++;
	}
	pthread_mutex_unlock(&vlan_lock);
	return 1;
}

static void send_one(int port, int vid, const unsigned char *f, int len)
{
	xcat_xmit(port, vid, tagged[vid] & (1u << port) ? XCAT_PKT_TAGGED : 0, f, len);
}

static void svi_send(struct svi *s, const unsigned char *f, int len)
{
	int vid = s->vid, p = -1;

	if (!(f[0] & 1))
		p = heard_port(f, vid);
	if (p >= 0 && (members[vid] & (1u << p)) && xcat_asic_link(p) &&
	    nosaic_rstp_forwarding(p)) {
		send_one(p, vid, f, len);
	} else {
		for (p = 0; p < NPORT; p++)
			if ((members[vid] & (1u << p)) && xcat_asic_link(p) &&
			    nosaic_rstp_forwarding(p))
				send_one(p, vid, f, len);
	}
	s->tx++;
}

int xcat_vlan_pollfds(struct pollfd *pf, int max)
{
	int i, n = 0;

	pthread_mutex_lock(&vlan_lock);
	for (i = 0; i < MAX_SVI && n < max; i++)
		if (svis[i].vid) {
			pf[n].fd = svis[i].fd;
			pf[n].events = POLLIN;
			pf[n].revents = 0;
			n++;
		}
	pthread_mutex_unlock(&vlan_lock);
	return n;
}

void xcat_vlan_service(const struct pollfd *pf, int n)
{
	unsigned char f[2048];
	int i, j, k;

	pthread_mutex_lock(&vlan_lock);
	for (j = 0; j < n; j++) {
		if (!(pf[j].revents & POLLIN))
			continue;
		for (i = 0; i < MAX_SVI; i++)
			if (svis[i].vid && svis[i].fd == pf[j].fd)
				break;
		if (i == MAX_SVI)
			continue;		/* removed since the poll */
		for (k = 0; k < 16; k++) {
			ssize_t len = read(svis[i].fd, f, sizeof(f));

			if (len < 14)
				break;
			svi_send(&svis[i], f, (int)len);
		}
	}
	pthread_mutex_unlock(&vlan_lock);
}

/* Once a second: an SVI's carrier follows its members' links, and a changed
 * address gets its FDB entry. */
void xcat_vlan_poll(void)
{
	int i, p, s = socket(AF_INET, SOCK_DGRAM, 0);

	pthread_mutex_lock(&vlan_lock);
	for (i = 0; i < MAX_SVI; i++) {
		struct svi *v = &svis[i];
		struct ifreq ifr;
		int on = 0;

		if (!v->vid)
			continue;
		for (p = 0; p < NPORT && !on; p++)
			on = (members[v->vid] & (1u << p)) && xcat_asic_link(p);
		if (on != v->carrier && ioctl(v->fd, TUNSETCARRIER, &on) == 0)
			v->carrier = on;
		if (s < 0)
			continue;
		memset(&ifr, 0, sizeof(ifr));
		snprintf(ifr.ifr_name, IFNAMSIZ, "vlan%d", v->vid);
		if (ioctl(s, SIOCGIFHWADDR, &ifr) == 0 &&
		    memcmp(ifr.ifr_hwaddr.sa_data, v->mac, 6) != 0 &&
		    xcat_fdb_cpu((unsigned char *)ifr.ifr_hwaddr.sa_data, v->vid) == 0)
			memcpy(v->mac, ifr.ifr_hwaddr.sa_data, 6);
	}
	pthread_mutex_unlock(&vlan_lock);
	if (s >= 0)
		close(s);
}

void xcat_vlan_stats(void)
{
	int i;

	for (i = 0; i < MAX_SVI; i++)
		if (svis[i].vid)
			printf("vlan%-6d to-linux %lu  from-linux %lu  dropped %lu\n", svis[i].vid,
			       svis[i].rx, svis[i].tx, svis[i].drop);
	printf("switched frames: no svi %lu, not a member %lu\n", st_nosvi, st_notmember);
	fflush(stdout);
}
