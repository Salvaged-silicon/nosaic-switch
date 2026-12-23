/*
 * TAP bridge: put hardware switch ports on the Linux network stack.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * This is what lets an ordinary routing daemon run over ports the SDK owns.
 * Two directions, both plain:
 *
 *   wire -> Linux   a bcm_rx callback writes each received frame to a tap
 *   Linux -> wire   a poll loop reads the taps and calls bcm_tx
 *
 * The design and every caveat below are EdgeNOS's, which ran this on this
 * board; the code is NOSaic's own.
 *
 * WHY MORE THAN ONE PORT MATTERS. With a single routed port the chip cannot be
 * shown to forward anything: the only test path is out the interface the
 * packet arrived on, and Trident2+ drops that by design. Two ports remove the
 * ambiguity -- in one, out the other, with the CPU counter flat.
 *
 * EACH PORT GETS ITS OWN MAC. One router MAC across all routed ports is what
 * the vendor OS does and the chip is happy with it, but it puts two Linux
 * interfaces with the same hardware address on different subnets, and then the
 * kernel's ARP behaviour depends on arp_ignore and arp_announce. Distinct MACs
 * cost one MY_STATION entry each and avoid the question entirely.
 *
 * RUNTS ARE PADDED. bcm_tx refuses frames shorter than 60 bytes -- a 46-byte
 * ARP is rejected as a "tagged runt packet without higig header" -- and the
 * Linux stack hands us short frames as a matter of course. They are zero-padded
 * rather than dropped, because a dropped ARP is a link that looks up and
 * resolves nothing.
 *
 * THE TRANSMIT BUFFER MUST COME FROM THE SDK. bcm_tx hands the address
 * straight to the DMA engine, which resolves it against the reserved pool the
 * kernel command line carves out -- an ordinary stack or malloc buffer has no
 * mapping there, so the engine reads whatever happens to sit at the physical
 * address it computes. The frame still goes out with our exact timing, which
 * is what makes this so hard to see: the neighbour counted six frames for six
 * pings and every one arrived as all-zero MACs and "802.3, length 0". Allocate
 * with bcm_pkt_alloc and copy into pkt_data[0].data.
 *
 * ALLOCATE THOSE BUFFERS ONCE. The BDE's salloc is a bump allocator with no
 * free, so bcm_pkt_free returns nothing to it. EdgeNOS allocated per frame and
 * after ~2400 transmits the 64 MB pool was exhausted, transmit stopped, and an
 * OSPF adjacency fell back to Init -- the far end stopped hearing our Hellos
 * while we still heard its. So the ring below is allocated at startup and
 * reused for ever; nothing here ever calls bcm_pkt_free.
 *
 * ⚠ TRANSMIT ASYNCHRONOUSLY, OR ONE LOST COMPLETION KILLS THE CONTROL PLANE.
 *
 * This used to hold a single packet and call bcm_tx with no callback, which is
 * safe only while every transmit completes. It is the pump thread -- the ONLY
 * thread that drains the taps -- that makes the call, so a transmit that never
 * finishes takes the whole Linux-to-wire direction with it, permanently.
 *
 * That is not hypothetical. The sibling 7050SX2 sat in exactly that state for
 * nearly two days: the pump parked in an untimed wait, tx_packets frozen on
 * every tap while tx_dropped climbed at the Hello rate, and all three OSPF
 * neighbours stuck in Init -- it heard everyone and nobody heard it.
 *
 * What makes it so hard to see is that NOTHING ELSE FAILS. Receive keeps
 * punting, the counters keep updating, the query socket keeps answering, the
 * DMA pool reads 12% used with zero failed allocations, and `show ports`
 * reports every port up at full speed. Every local health check passes while
 * the switch is mute. It presents as a receive fault at the FAR end, and that
 * is where the investigation goes.
 *
 * The SDK decides synchronous versus asynchronous from the packet itself --
 * `async = pkt->call_back != NULL` in src/bcm/common/tx.c:2680. With no
 * callback it takes the sync branch of _bcm_tx_chain_send and lands in
 * soc_dma_wait, which is soc_dma_wait_timeout(..., sal_sem_FOREVER) at
 * src/soc/common/dma.c:4048. There is no timeout and no way to pass one.
 * With a callback set it calls soc_dma_start instead and returns immediately.
 *
 * So every packet here carries a callback. The cost is that a packet belongs
 * to the DMA engine until that callback fires, so one buffer is no longer
 * enough -- hence a ring, and a frame dropped and counted when the ring is
 * empty. Dropping a Hello is recoverable; parking the pump is not.
 *
 * THE FRAME HANDED TO bcm_tx MUST CARRY A VLAN TAG. The transmit path assumes
 * a tag at offset 12, and because tx_upbmp marks the egress port untagged it
 * strips four bytes there on the way out. Give it the untagged frame Linux
 * produced and it deletes the ethertype and two payload bytes instead of a
 * tag: everything past the MAC header shifts left by four. So the tag goes on
 * here and the chip takes it back off, and the wire stays untagged. Frames
 * punted to us arrive tagged for the same reason and are stripped on receive.
 *
 * LINKSCAN MUST BE RUNNING. The transmit path ANDs its port bitmap with the
 * link bitmap that only linkscan maintains, and returns success having built
 * no descriptor when that is empty -- so every transmit silently vanishes.
 * nosaic_sdk_ports() starts it.
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/if_tun.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <sys/socket.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <sal/types.h>
#include <bcm/error.h>
#include <bcm/link.h>
#include <bcm/pkt.h>
#include <bcm/rx.h>
#include <bcm/tx.h>
#include <bcm/port.h>
#include <bcm/vlan.h>
#include <bcm/l2.h>
#include <bcm/stat.h>
#include <bcm/stg.h>

/* TUNSETCARRIER sets the TAP carrier independently of the fd. Added in Linux
 * 5.7; define it here for toolchains whose headers predate that. */
#ifndef TUNSETCARRIER
#define TUNSETCARRIER _IOW('T', 226, int)
#endif

#include "props.h"
#include "tapbridge.h"
#include "vlan.h"
#include "lag.h"
#include "rstp.h"
#include "gateway.h"

#define TAP_MTU        9216
/* Maximum IP MTU the tap bridge buffers can carry end-to-end: 14-byte Ethernet
 * header + 4-byte 802.1Q tag + 4-byte tap_send headroom must fit in TAP_MTU. */
#define TAP_MAX_IP_MTU (TAP_MTU - 14 - 4 - 4)
#define MIN_FRAME      60
/* Enough for every front-panel port on the largest board here, which is 52.
 * It was 8, sized for a two-port test on the 7050SX2, and a board asking for
 * ten got eight without being told -- see the refusal below. */
#define MAX_TAPS       NOSAIC_MAX_TAPS
#define RX_PRIORITY    100

struct tap {
	char          name[IFNAMSIZ];
	int           fd;
	bcm_port_t    port;
	int           vlan;
	int           mtu;
	unsigned char mac[6];
	unsigned long tx_ok;
	unsigned long tx_err;
	unsigned long tx_nobuf;   /* dropped: no free packet in the ring */
	/* Consecutive stats intervals with link and no traffic either way.
	 * Counted so a port that has just come up is not accused of being
	 * dead for the first moment it is legitimately quiet. */
	int silent;
	unsigned long tx_nolink;  /* dropped: the port has no link to send on */
	unsigned long tx_switched; /* dropped: the port is switched, not routed */
	int           lag;        /* a LAG's tap: its number; 0 for anything else */
};

static struct tap taps[MAX_TAPS];
static pthread_rwlock_t tap_lock = PTHREAD_RWLOCK_INITIALIZER;

/*
 * Routed VLAN interfaces: one tap per SVI, not tied to a port.
 *
 * Kept apart from taps[] on purpose. Everything that walks taps[] -- the
 * query server's port list, the ACL port names, the LEDs, the startup loop
 * that gives each port a router interface -- means front-panel ports, and an
 * SVI in that array would be a port with no port number in every one of them.
 *
 * Made and destroyed at runtime, from the query thread, while the receive
 * thread and the pump are using the table, hence the lock. A slot whose fd is
 * -1 is free.
 */
#define MAX_SVI 32
static struct tap svis[MAX_SVI];
static int nsvi;                  /* high-water mark of slots ever used */
static pthread_rwlock_t svi_lock = PTHREAD_RWLOCK_INITIALIZER;
static unsigned long rx_nosvi;    /* punted in a user VLAN that has no SVI */

/* The board's "really has link" test; see nosaic_tap_link_filter(). */
static int (*tap_link_real)(int port);

void nosaic_tap_link_filter(int (*fn)(int port))
{
	tap_link_real = fn;
}
static int ntaps;
static int tap_unit;

/*
 * The transmit ring. See the header comment for why this is not one buffer.
 *
 * Depth is for a control plane, not a data plane: nothing here forwards, it
 * carries Hellos, ARP, and the odd ping. Sixty-four in flight is far more than
 * FRR can produce between one DMA completion and the next, and it costs about
 * 590 KB of a 64 MB pool that otherwise runs at 12%.
 *
 * Free slots are a stack rather than a queue on purpose: reusing the most
 * recently completed packet keeps the working set small and, more usefully,
 * means a slot whose callback never fires simply sinks out of rotation instead
 * of being retried in order.
 */
/* How many stats intervals a port may have link and carry nothing before
 * it is worth saying so. The table is printed about once a minute, so
 * this is a few minutes of genuine silence rather than a port that has
 * just linked and not yet been spoken to. */
#define TAP_SILENT_INTERVALS 3

#define TX_RING 64

static bcm_pkt_t *tx_ring[TX_RING];
static int        tx_free[TX_RING];       /* stack of free slot indices */
static int        tx_nfree;
static char       tx_busy[TX_RING];       /* slot is with the DMA engine */
static pthread_mutex_t tx_lock = PTHREAD_MUTEX_INITIALIZER;

/* How many packets are with the DMA engine right now. Reported because a
 * count pinned at TX_RING is the signature this ring exists to survive:
 * completions have stopped arriving and transmit is being dropped rather
 * than blocking the pump. */
static int tap_tx_inflight(void)
{
	int n;

	pthread_mutex_lock(&tx_lock);
	n = TX_RING - tx_nfree;
	pthread_mutex_unlock(&tx_lock);
	return n;
}

/*
 * A transmit finished; give the slot back.
 *
 * Runs on the SDK's own completion thread, not the pump, which is why the
 * free stack is locked. Guarded against a double return: the dv_vcnt == 0
 * path in _bcm_tx invokes the callback inline and still reports success, so
 * this can run before bcm_tx has returned to the caller.
 */
static void tap_tx_done(int unit, bcm_pkt_t *pkt, void *cookie)
{
	int slot = (int)(intptr_t)cookie;

	(void)unit;
	(void)pkt;
	if (slot < 0 || slot >= TX_RING)
		return;
	pthread_mutex_lock(&tx_lock);
	if (tx_busy[slot]) {
		tx_busy[slot] = 0;
		tx_free[tx_nfree++] = slot;
	}
	pthread_mutex_unlock(&tx_lock);
}

/* Take a free slot, or -1 when every packet is still with the engine. */
static int tap_tx_slot(void)
{
	int slot = -1;

	pthread_mutex_lock(&tx_lock);
	if (tx_nfree > 0) {
		slot = tx_free[--tx_nfree];
		tx_busy[slot] = 1;
	}
	pthread_mutex_unlock(&tx_lock);
	return slot;
}

/* Hand a slot back that was never given to the engine. */
static void tap_tx_unslot(int slot)
{
	pthread_mutex_lock(&tx_lock);
	if (slot >= 0 && slot < TX_RING && tx_busy[slot]) {
		tx_busy[slot] = 0;
		tx_free[tx_nfree++] = slot;
	}
	pthread_mutex_unlock(&tx_lock);
}

/*
 * wire -> Linux.
 *
 * Called from the SDK's receive thread for every frame the chip punts to the
 * CPU. The source port decides which tap it belongs to; a frame from a port
 * with no tap is not ours and is left for whatever else may want it.
 */
/*
 * Receive path sizing. See the comment at bcm_rx_start for why these are
 * stated rather than left to the SDK's defaults of 1000 pps and 64 packets.
 */
#define RX_PKT_SIZE        (16 * 1024)  /* the SDK's own default; ample at 1600 MTU */
#define RX_PKTS_PER_CHAIN  64
#define RX_CHAINS          16
#define RX_GLOBAL_PPS      20000

/* Punted frames whose source port matches no tap. See tap_rx. */
static unsigned long rx_unmatched;
static int           rx_unmatched_logged;

/*
 * Punted frames nobody claimed, counted per source.
 *
 * A count rather than a first-sighting, because the useful question is which
 * source is busy: driving traffic into one port and seeing which counter moves
 * is what turns an unexplained port number into a mapping.
 */
static struct { bcm_port_t src; unsigned long n; } unclaimed[32];
static int nunclaimed;

/* Hand a punted frame to one tap, untagged as it was on the wire. */
static bcm_rx_t tap_deliver(struct tap *t, bcm_pkt_t *pkt)
{
	unsigned char  flat[TAP_MTU];
	unsigned char *d;
	int            len;

	len = pkt->tot_len ? (int)pkt->tot_len : (int)pkt->pkt_data[0].len;
	if (len > (int)pkt->pkt_data[0].len)
		len = (int)pkt->pkt_data[0].len;   /* never read past the block */
	if (len <= 0)
		return BCM_RX_NOT_HANDLED;

	/* Punted frames arrive tagged; Linux wants what was on the wire. */
	d = pkt->pkt_data[0].data;
	if (len > 16 && d[12] == 0x81 && d[13] == 0x00 &&
	    len - 4 <= (int)sizeof(flat)) {
		memcpy(flat, d, 12);
		memcpy(flat + 12, d + 16, (size_t)(len - 16));
		len -= 4;
		d = flat;
	}
	if (write(t->fd, d, (size_t)len) != len)
		return BCM_RX_NOT_HANDLED;
	return BCM_RX_HANDLED;
}

static int tap_tx_svi(struct tap *t, const unsigned char *buf, int len);

/*
 * A frame for a VLAN with a virtual gateway (gateway.c), before it goes to the
 * SVI's tap. An ARP request for a gateway address is answered here, with the
 * virtual MAC, and goes no further: the kernel would answer it with the SVI's
 * own MAC. A frame sent TO the virtual MAC has its destination rewritten to
 * the tap's, or the kernel drops it as someone else's. Returns 1 if the frame
 * was consumed. The frame arrives tagged: the ethertype is at 16.
 */
static int gateway_rx(struct tap *t, bcm_pkt_t *pkt)
{
	unsigned char *d = pkt->pkt_data[0].data, vmac[6], r[86];
	int len = (int)pkt->pkt_data[0].len;
	uint32_t tip;

	if (len < 18 || d[12] != 0x81 || d[13] != 0x00)
		return 0;
	nosaic_gw_mac(vmac);
	if (memcmp(d, vmac, 6) == 0)
		memcpy(d, t->mac, 6);

	/*
	 * IPv6: a neighbour solicitation for a gateway address, answered here
	 * with an advertisement from the virtual MAC, as ARP is below. The
	 * header is IPv6 at 18, ICMPv6 straight after it (no extension headers
	 * in ND), type 135, hop limit 255 as ND requires, the target at 8.
	 */
	if (d[16] == 0x86 && d[17] == 0xdd && len >= 18 + 40 + 24 &&
	    d[18 + 6] == 58 && d[18 + 7] == 255 && d[18 + 40] == 135) {
		static const unsigned char unspec[16];
		static const unsigned char all_nodes[16] = { 0xff, 0x02, [15] = 0x01 };
		static const unsigned char all_nodes_mac[6] = { 0x33, 0x33, 0, 0, 0, 0x01 };
		const unsigned char *src = d + 18 + 8, *target = d + 18 + 40 + 8;
		int dad = memcmp(src, unspec, 16) == 0;

		if (!nosaic_gw_is6(t->vlan, target))
			return 0;
		/* Duplicate address detection asks from ::, and is answered to
		 * all nodes, unsolicited; anything else, to the asker. */
		tap_tx_svi(t, r, nosaic_gw_na(r, target, dad ? all_nodes : src,
					      dad ? all_nodes_mac : d + 6, !dad));
		return 1;
	}

	if (len < 16 + 28 || d[16] != 0x08 || d[17] != 0x06 || d[24] != 0 || d[25] != 1)
		return 0;                               /* not an ARP request */
	memcpy(&tip, d + 16 + 26, 4);                   /* target protocol address */
	if (!nosaic_gw_is(t->vlan, tip))
		return 0;
	/* The reply: to the asker, from the virtual MAC. */
	memcpy(r, d + 16 + 10, 6);                      /* its sender hardware address */
	memcpy(r + 6, vmac, 6);
	r[12] = 0x08; r[13] = 0x06;
	r[14] = 0; r[15] = 1; r[16] = 0x08; r[17] = 0; r[18] = 6; r[19] = 4;
	r[20] = 0; r[21] = 2;                           /* reply */
	memcpy(r + 22, vmac, 6);
	memcpy(r + 28, &tip, 4);
	memcpy(r + 32, d + 16 + 10, 6);
	memcpy(r + 38, d + 16 + 16, 4);                 /* its sender protocol address */
	tap_tx_svi(t, r, sizeof(r));
	return 1;
}

static bcm_rx_t tap_rx(int unit, bcm_pkt_t *pkt, void *cookie)
{
	int i, vid;

	/*
	 * The VLAN the frame arrived in, from the frame itself.
	 *
	 * Every routed port sits alone in its own service VLAN, so the tag on
	 * a punted frame names the port it came from exactly, and it is data
	 * off the wire rather than a number the SDK derived. A frame in a user
	 * VLAN belongs to that VLAN's SVI, whichever member port it came in on.
	 */
	vid = 0;
	if (pkt->pkt_data[0].len > 16) {
		const unsigned char *p = pkt->pkt_data[0].data;

		if (p[12] == 0x81 && p[13] == 0x00)
			vid = ((p[14] << 8) | p[15]) & 0xfff;
	}

	/*
	 * By VLAN first. A routed port's service VLAN and a user VLAN's SVI
	 * are the two things a VID can name, and neither depends on src_port
	 * -- which is not trustworthy on the 40G ports, below.
	 */
	if (vid != 0) {
		pthread_rwlock_rdlock(&tap_lock);
		for (i = 0; i < ntaps; i++) {
			if (taps[i].fd >= 0 && taps[i].vlan == vid) {
				bcm_rx_t r = tap_deliver(&taps[i], pkt);
				pthread_rwlock_unlock(&tap_lock);
				return r;
			}
		}
		pthread_rwlock_unlock(&tap_lock);

		pthread_rwlock_rdlock(&svi_lock);
		for (i = 0; i < nsvi; i++) {
			if (svis[i].fd >= 0 && svis[i].vlan == vid) {
				bcm_rx_t r;

				if (nosaic_gw_on(vid) && gateway_rx(&svis[i], pkt)) {
					pthread_rwlock_unlock(&svi_lock);
					return BCM_RX_HANDLED;
				}
				r = tap_deliver(&svis[i], pkt);

				pthread_rwlock_unlock(&svi_lock);
				return r;
			}
		}
		pthread_rwlock_unlock(&svi_lock);

		/* A user VLAN nobody routes for. The CPU is not a member of
		 * one, so this is a stray -- and handing it to the member
		 * port's routed tap would put a switched frame on a routed
		 * interface. */
		if (nosaic_vlan_is_user(vid)) {
			rx_nosvi++;
			return BCM_RX_NOT_HANDLED;
		}
	}

	pthread_rwlock_rdlock(&tap_lock);
	for (i = 0; i < ntaps; i++) {
		/*
		 * By source port, for a frame whose VLAN named nothing.
		 *
		 * src_port is what the chip put in the punt header, and on this
		 * board's 40G ports it is neither the logical port nor anything
		 * the SDK's own maps translate to it: frames from logical 49, 51
		 * and 52 arrive as 17, 19 and 20, while port_p2l_mapping resolves
		 * those to 22, 24 and 23 -- three ports that are DOWN and cannot
		 * have sent anything. Proven by driving traffic into one port and
		 * watching which source went silent.
		 *
		 * Matching src_port alone therefore dropped every frame those
		 * ports received. The far end saw link, received our hellos and
		 * replied; nothing ever reached ospfd here, and no adjacency
		 * formed on a link whose counters showed clean traffic arriving.
		 * That is why the VLAN is tried first.
		 */
		if (taps[i].fd >= 0 && taps[i].port == pkt->src_port) {
			bcm_rx_t r = tap_deliver(&taps[i], pkt);
			pthread_rwlock_unlock(&tap_lock);
			return r;
		}
	}
	pthread_rwlock_unlock(&tap_lock);

	/*
	 * A frame the chip punted to us from a port we have no tap for.
	 *
	 * This used to return silently, which made the two failures below
	 * indistinguishable from outside:
	 *
	 *   the chip is not receiving        no frames arrive, nothing happens
	 *   the chip is receiving fine       frames arrive, are punted, and are
	 *                                    dropped here because src_port is
	 *                                    not the number we bound the tap to
	 *
	 * The second is entirely plausible on a 40G port, where the logical
	 * port, the physical port and the first lane of the macro are three
	 * different numbers. Counting it -- and saying which port it came from
	 * -- is the difference between a diagnosis and a guess.
	 */
	rx_unmatched++;

	/*
	 * One line per DISTINCT source port, not per frame.
	 *
	 * Logging the first N frames instead is what made this misleading: the
	 * first eight all came from one busy untapped port, the cap was reached,
	 * and every other source stayed invisible. What the question actually
	 * needs is the SET of ports punting frames nobody claims.
	 */
	{
		int j;

		for (j = 0; j < nunclaimed; j++)
			if (unclaimed[j].src == pkt->src_port) break;
		if (j == nunclaimed &&
		    nunclaimed < (int)(sizeof(unclaimed) / sizeof(unclaimed[0]))) {
			unclaimed[nunclaimed].src = pkt->src_port;
			unclaimed[nunclaimed].n = 0;
			nunclaimed++;
			printf("tap: punted frame from src_port %d vlan %d "
			       "matches no tap (taps are on ports",
			       pkt->src_port, vid);
			for (i = 0; i < ntaps; i++)
				printf(" %d", taps[i].port);
			printf(")\n");
			fflush(stdout);
		}
		if (j < nunclaimed)
			unclaimed[j].n++;
	}
	return BCM_RX_NOT_HANDLED;
}

/*
 * Linux -> wire: tag, pad and hand to the DMA engine, to the ports given.
 *
 * pbm is where the frame goes and upbm the subset that sends it untagged.
 * For a routed port both are the one port; for an SVI they are whatever the
 * VLAN's membership and the chip's L2 table say (tap_tx_svi).
 */
static int tap_send(struct tap *t, const unsigned char *buf, int len,
		    bcm_pbmp_t pbm, bcm_pbmp_t upbm)
{
	unsigned char *frame;
	bcm_pkt_t *tx_pkt;
	int slot, rv;

	if (tx_ring[0] == NULL || len < 12 || len + 4 > TAP_MTU)
		return -1;

	/*
	 * A full ring means every packet is still with the DMA engine. Drop
	 * this frame and say so: the alternative is to wait, and waiting here
	 * is the failure this whole arrangement exists to prevent.
	 */
	slot = tap_tx_slot();
	if (slot < 0) {
		t->tx_nobuf++;
		return -1;
	}
	tx_pkt = tx_ring[slot];

	frame = tx_pkt->pkt_data[0].data;
	memcpy(frame, buf, 12);                     /* destination + source MAC */
	if (buf[12] == 0x81 && buf[13] == 0x00) {
		memcpy(frame + 12, buf + 12, (size_t)(len - 12));
	} else {
		frame[12] = 0x81;                   /* TPID                     */
		frame[13] = 0x00;
		frame[14] = (unsigned char)((t->vlan >> 8) & 0x0f);
		frame[15] = (unsigned char)(t->vlan & 0xff);   /* prio 0, VID    */
		memcpy(frame + 16, buf + 12, (size_t)(len - 12));
		len += 4;
	}
	if (len < MIN_FRAME) {
		memset(frame + len, 0, (size_t)(MIN_FRAME - len));
		len = MIN_FRAME;
	}

	tx_pkt->pkt_data[0].len = (uint32)len;
	tx_pkt->pkt_len         = (uint32)len;
	tx_pkt->tot_len         = (uint32)len;
	tx_pkt->flags          |= BCM_TX_CRC_APPEND;
	BCM_PBMP_ASSIGN(tx_pkt->tx_pbmp, pbm);
	BCM_PBMP_ASSIGN(tx_pkt->tx_upbmp, upbm);   /* untagged where the VLAN is */

	/*
	 * The cookie is the slot, and pkt->call_back -- set once at allocation
	 * -- is what makes this asynchronous. On success the packet belongs to
	 * the engine until tap_tx_done runs; on failure the callback is never
	 * invoked, so the slot has to come back here.
	 */
	rv = bcm_tx(tap_unit, tx_pkt, (void *)(intptr_t)slot);
	if (rv != BCM_E_NONE) {
		tap_tx_unslot(slot);
		t->tx_err++;
		return -1;
	}
	t->tx_ok++;
	return 0;
}

/* Linux -> wire, from a routed port's tap. */
static int tap_tx(struct tap *t, const unsigned char *buf, int len)
{
	bcm_pbmp_t pbm;

	/*
	 * A switched port's routed tap stays quiet. Linux still sends router
	 * solicitations and MLD out of every interface it has, and from this
	 * tap they would go out of a port that now belongs to a VLAN -- onto
	 * a segment that has an SVI to speak for it.
	 */
	if (nosaic_vlan_port_switched(t->port) || nosaic_lag_port_claimed(t->port)) {
		t->tx_switched++;
		return -1;
	}

	/*
	 * Don't hand a frame to a port with no link.
	 *
	 * bcm_tx ANDs the packet's port bitmap with the bitmap linkscan
	 * maintains, so a dark port yields no descriptor. The SDK then prints
	 * "Could not send pkt with dv_vcnt = 0", invokes the completion
	 * callback inline, AND RETURNS SUCCESS -- so without this the frame is
	 * counted in tx_ok as though it went out, and the log fills up.
	 *
	 * This only became visible when this board declared a tap for all 54
	 * of its ports rather than only the cabled ones. Linux sends router
	 * solicitations and MLD out of every interface it has, so 52 dark
	 * ports produced a steady drip of failed transmits reported as
	 * successes. Declaring every port is right -- a cable plugged in later
	 * should just work -- so the transmit path has to tolerate dark ones.
	 *
	 * Checked per frame rather than cached: this is the CPU-originated
	 * slow path at a few frames a second, and a cached copy would need a
	 * linkscan handler to stay honest.
	 */
	{
		int link = 0;

		if (bcm_port_link_status_get(tap_unit, t->port, &link) ==
		    BCM_E_NONE && !link) {
			t->tx_nolink++;
			return -1;
		}
	}

	BCM_PBMP_CLEAR(pbm);
	BCM_PBMP_PORT_ADD(pbm, t->port);
	return tap_send(t, buf, len, pbm, pbm);  /* leave the wire untagged */
}

/*
 * Linux -> wire, from an SVI: into the VLAN.
 *
 * A known unicast destination goes to the one port the chip's L2 table has
 * it behind; anything else -- broadcast, multicast, a MAC the chip has not
 * learned -- floods to the VLAN's members, which is what the chip itself
 * would do with it. Transmit from the CPU names its ports explicitly, so
 * this is the lookup the pipeline would otherwise have done.
 */
/* A frame's destination and source MAC, folded: which LAG member it takes. */
static unsigned frame_hash(const unsigned char *buf)
{
	unsigned h = 0;
	int i;

	for (i = 0; i < 12; i++)
		h = h * 31 + buf[i];
	return h;
}

/*
 * ⚠ THE KERNEL SOLICITS FROM THE GATEWAY ADDRESS, AND THAT CANNOT BE TURNED OFF.
 *
 * Answering a ping to an IPv6 gateway address, the kernel replies from it,
 * and a neighbour solicitation it sends to find the host first takes that
 * source too: ndisc_solicit uses the triggering packet's source whenever it
 * is an address of the interface, deprecated or not. The solicitation
 * carries the SVI's own MAC, so the host learns "the gateway is at the SVI's
 * MAC" over the virtual one. A Nexus did. IPv4 has arp_announce for this;
 * IPv6 has no equivalent.
 *
 * So a solicitation or advertisement the kernel sends from a gateway address
 * leaves from the SVI's own link-local address instead, with its checksum
 * made good. The kernel still hears the answer: that is sent to the
 * link-local, at the SVI's MAC.
 */
static void nd_from_own(struct tap *t, unsigned char *buf, int len)
{
	unsigned char *ip = buf + 14, *icmp = buf + 54;
	int plen, i;
	uint32_t sum = 0;

	if (len < 14 + 40 + 24 || buf[12] != 0x86 || buf[13] != 0xdd || ip[6] != 58 ||
	    (icmp[0] != 135 && icmp[0] != 136) || !nosaic_gw_is6(t->vlan, ip + 8))
		return;
	plen = ip[4] << 8 | ip[5];
	if (plen < 24 || 14 + 40 + plen > len)
		return;
	/* fe80::/64 with the interface id the kernel derives from the MAC. */
	memset(ip + 8, 0, 16);
	ip[8] = 0xfe; ip[9] = 0x80;
	ip[16] = t->mac[0] ^ 0x02; ip[17] = t->mac[1]; ip[18] = t->mac[2];
	ip[19] = 0xff; ip[20] = 0xfe;
	ip[21] = t->mac[3]; ip[22] = t->mac[4]; ip[23] = t->mac[5];
	icmp[2] = icmp[3] = 0;
	for (i = 0; i < 32; i += 2)
		sum += (uint32_t)(ip[8 + i] << 8 | ip[8 + i + 1]);
	sum += (uint32_t)plen + 58;
	for (i = 0; i + 1 < plen; i += 2)
		sum += (uint32_t)(icmp[i] << 8 | icmp[i + 1]);
	if (plen & 1)
		sum += (uint32_t)(icmp[plen - 1] << 8);
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	sum = ~sum & 0xffff;
	icmp[2] = (unsigned char)(sum >> 8);
	icmp[3] = (unsigned char)sum;
}

static int tap_tx_svi(struct tap *t, const unsigned char *buf, int len)
{
	bcm_pbmp_t m, u, pbm, upbm;
	int p = -1;

	if (len < 12 || nosaic_vlan_members(t->vlan, &m, &u) != 0)
		return -1;
	BCM_PBMP_ASSIGN(pbm, m);
	if (!(buf[0] & 1)) {
		bcm_l2_addr_t l2;

		if (bcm_l2_addr_get(tap_unit, (uint8 *)buf, (bcm_vlan_t)t->vlan,
				    &l2) == BCM_E_NONE &&
		    (p = nosaic_l2_port(tap_unit, &l2)) >= 0) {
			/* Learned on a LAG: one of its distributing members. */
			if (BCM_GPORT_IS_TRUNK(p))
				p = nosaic_lag_pick(nosaic_lag_of_tid(BCM_GPORT_TRUNK_GET(p)),
						    frame_hash(buf));
		}
		if (p >= 0 && BCM_PBMP_MEMBER(m, p)) {
			BCM_PBMP_CLEAR(pbm);
			BCM_PBMP_PORT_ADD(pbm, p);
		}
	}
	/* A LAG in the VLAN gets one copy, not one per member: its partner
	 * would take every copy as a separate frame. */
	nosaic_lag_flood_mask(&pbm, frame_hash(buf));
	/* And not out of a port the spanning tree is blocking: the CPU's
	 * transmit names its ports and bypasses the chip's own state check. */
	{
		bcm_pbmp_t in;
		bcm_port_t q;

		BCM_PBMP_ASSIGN(in, pbm);
		BCM_PBMP_ITER(in, q)
			if (!nosaic_rstp_forwarding(q))
				BCM_PBMP_PORT_REMOVE(pbm, q);
	}
	if (BCM_PBMP_IS_NULL(pbm)) {
		t->tx_nolink++;                     /* a VLAN with no members */
		return -1;
	}
	BCM_PBMP_ASSIGN(upbm, pbm);
	BCM_PBMP_AND(upbm, u);
	return tap_send(t, buf, len, pbm, upbm);
}

/*
 * Linux -> wire, from a routed LAG's tap: to ONE distributing member.
 *
 * Sending to every member would hand the partner the same frame once per
 * link, which is exactly what a LAG exists to prevent. The member comes from a
 * hash of the addresses so a conversation stays on one link, the way the
 * chip's own trunk hash keeps it for forwarded traffic.
 */
static int tap_tx_lag(struct tap *t, const unsigned char *buf, int len)
{
	bcm_pbmp_t pbm;
	int p;

	if (len < 12)
		return -1;
	if (nosaic_vlan_lag_switched(t->lag)) {
		t->tx_switched++;               /* switched: an SVI speaks for it */
		return -1;
	}
	p = nosaic_lag_pick(t->lag, frame_hash(buf));
	if (p < 0) {
		t->tx_nolink++;                 /* no member is distributing */
		return -1;
	}
	BCM_PBMP_CLEAR(pbm);
	BCM_PBMP_PORT_ADD(pbm, p);
	return tap_send(t, buf, len, pbm, pbm);
}

/*
 * A frame the datapath itself originates, to one port: LACPDUs. Tagged with
 * vid for the transmit path's sake and sent untagged, like everything else.
 */
int nosaic_tap_xmit(int port, int vid, const unsigned char *frame, int len)
{
	static struct tap ctl;          /* counters only; one caller, the LAG thread */
	bcm_pbmp_t pbm;

	ctl.vlan = vid;
	BCM_PBMP_CLEAR(pbm);
	BCM_PBMP_PORT_ADD(pbm, port);
	return tap_send(&ctl, frame, len, pbm, pbm);
}

/* A frame the datapath originates into a VLAN, as its SVI would send it: a
 * virtual gateway's gratuitous ARP. */
int nosaic_tap_svi_xmit(int vid, const unsigned char *frame, int len)
{
	int i, rv = -1;

	pthread_rwlock_rdlock(&svi_lock);
	for (i = 0; i < nsvi; i++)
		if (svis[i].fd >= 0 && svis[i].vlan == vid && !svis[i].lag)
			rv = tap_tx_svi(&svis[i], frame, len);
	pthread_rwlock_unlock(&svi_lock);
	return rv;
}

/* Create one tap device, up, with its own MAC. */
static int tap_open(struct tap *t, const char *name, bcm_port_t port, int index,
		    int mtu)
{
	struct ifreq ifr;
	int fd, sock;

	fd = open("/dev/net/tun", O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "tap: /dev/net/tun: %s (is CONFIG_TUN enabled?)\n",
			strerror(errno));
		return -1;
	}
	memset(&ifr, 0, sizeof(ifr));
	ifr.ifr_flags = IFF_TAP | IFF_NO_PI;
	snprintf(ifr.ifr_name, IFNAMSIZ, "%s", name);
	if (ioctl(fd, TUNSETIFF, &ifr) < 0) {
		fprintf(stderr, "tap: TUNSETIFF %s: %s\n", name, strerror(errno));
		close(fd);
		return -1;
	}


	sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (sock >= 0) {
		/*
		 * A locally-administered MAC, distinct per port AND per switch.
		 *
		 * It used to be 02:00:00:00:00:<0x50+index>, with nothing in it
		 * derived from the board -- so every NOSaic switch handed out the
		 * same addresses in the same order. That is not theoretical: on
		 * this bench a 7050SX2's et1 and a 7050TX-64's et49 both held
		 * 02:00:00:00:00:50, and et2 and et50 both held ...:51.
		 *
		 * Nothing broke, because each tap sits in its own VLAN and the
		 * chip's L2 table is keyed on VLAN+MAC, so the duplicates never
		 * met. That is a thinner margin than it looks. Until very
		 * recently every port was also left in VLAN 1 -- one chip-wide
		 * flood domain -- where two ports carrying the same address WOULD
		 * have collided and the table would have flapped it between them.
		 * Anything that puts two ports in a shared VLAN brings it back,
		 * and two NOSaic switches on one segment collide outright with no
		 * VLAN to separate them.
		 *
		 * So the middle four bytes come from a base the board supplies,
		 * `tap_mac_base`, which is the switch's own address -- unique per
		 * machine and already known to it. The last byte stays the port
		 * index, which is what makes it distinct within the switch.
		 *
		 * Without the property the old constant is used, because a board
		 * that has not been told its own address still has to bring its
		 * ports up. It says so once: silently reverting to addresses
		 * shared with every other switch is the kind of default that is
		 * only discovered by two boxes fighting over an address.
		 */
		memset(&ifr, 0, sizeof(ifr));
		snprintf(ifr.ifr_name, IFNAMSIZ, "%s", name);
		ifr.ifr_hwaddr.sa_family = ARPHRD_ETHER;
		ifr.ifr_hwaddr.sa_data[0] = 0x02;
		{
			unsigned b[6];
			const char *base = nosaic_props_get("tap_mac_base");
			static char derived[32];
			static int warned;

			/*
			 * Unset, the switch's own address, worked out at boot by
			 * /etc/nosaic/switch-mac.sh from the board's identity, its
			 * network.conf or eth0 (internal/imgbuild/switchmac.go).
			 * The property still wins: it is an operator saying so.
			 */
			if (base == NULL) {
				FILE *f = fopen("/run/nosaic/base_mac", "r");

				if (f != NULL) {
					if (fgets(derived, sizeof(derived), f) != NULL)
						base = derived;
					fclose(f);
				}
			}

			if (base != NULL && sscanf(base, "%x:%x:%x:%x:%x:%x",
						   &b[0], &b[1], &b[2], &b[3],
						   &b[4], &b[5]) == 6) {
				/* The low four bytes of the board's address: the
				 * top two are a vendor OUI shared by every unit of
				 * the model, so they carry no per-switch
				 * information worth spending a byte on. */
				ifr.ifr_hwaddr.sa_data[1] = (char)(b[2] & 0xff);
				ifr.ifr_hwaddr.sa_data[2] = (char)(b[3] & 0xff);
				ifr.ifr_hwaddr.sa_data[3] = (char)(b[4] & 0xff);
				ifr.ifr_hwaddr.sa_data[4] = (char)(b[5] & 0xff);
			} else if (!warned) {
				warned = 1;
				fprintf(stderr,
					"tap: no tap_mac_base and nothing in "
					"/run/nosaic/base_mac, so tap addresses are "
					"02:00:00:00:00:xx -- the SAME on every NOSaic "
					"switch. Two of them on one segment, or two ports "
					"of either in one VLAN, will collide. Give eth0 "
					"its mac in network.conf, or set tap_mac_base.\n");
			}
		}
		ifr.ifr_hwaddr.sa_data[5] = (char)(0x50 + index);
		ioctl(sock, SIOCSIFHWADDR, &ifr);
		memcpy(t->mac, ifr.ifr_hwaddr.sa_data, 6);

		/* It has to match the neighbour. OSPF carries the MTU in its
		 * database description packets and refuses the adjacency when the
		 * two disagree -- it sits in ExStart, having already exchanged
		 * Hellos, and says nothing about why. A 1500 default against a
		 * neighbour at 1600 is exactly that. */
		memset(&ifr, 0, sizeof(ifr));
		snprintf(ifr.ifr_name, IFNAMSIZ, "%s", name);
		ifr.ifr_mtu = mtu > 0 ? mtu : 1500;
		ioctl(sock, SIOCSIFMTU, &ifr);
		t->mtu = ifr.ifr_mtu;

		memset(&ifr, 0, sizeof(ifr));
		snprintf(ifr.ifr_name, IFNAMSIZ, "%s", name);
		if (ioctl(sock, SIOCGIFFLAGS, &ifr) == 0) {
			ifr.ifr_flags |= IFF_UP | IFF_RUNNING;
			ioctl(sock, SIOCSIFFLAGS, &ifr);
		}
		close(sock);
	}

	snprintf(t->name, sizeof(t->name), "%s", name);
	t->fd = fd;
	t->port = port;
	return 0;
}

/*
 * Let the chip carry what the interface will send.
 *
 * The port's maximum frame is a separate setting from the interface MTU, and
 * the two failing to agree does not look like a size problem: small packets
 * pass, an adjacency forms, and then anything large disappears. Headroom is
 * the Ethernet header, the FCS, and the VLAN tag this bridge adds.
 */
static int tap_frame_max(int unit, bcm_port_t port, int mtu)
{
	int rv;

	if (mtu <= 0)
		return 0;

	rv = bcm_port_frame_max_set(unit, port, mtu + 14 + 4 + 4);
	if (rv != BCM_E_NONE && rv != BCM_E_UNAVAIL) {
		fprintf(stderr, "tap: bcm_port_frame_max_set %d: %d\n", mtu, rv);
		return -1;
	}
	return 0;
}

/*
 * Give a routed port its own VLAN, egressing untagged.
 *
 * Without this the chip tags what it sends and the neighbour drops it. The
 * failure is quiet and looks like nothing arriving at all: the frames reach
 * the far end and are counted there as received AND dropped, so a switch that
 * looks up on both sides moves nothing. That is exactly what happened -- six
 * pings out, six received by the neighbour, six dropped.
 *
 * A VLAN per port rather than one shared: these are routed interfaces, not
 * bridge members, and putting two of them in one broadcast domain would let
 * traffic between them bypass the routing this exists to make possible.
 */
static int tap_vlan_setup(int unit, struct tap *t, int vid)
{
	bcm_port_config_t cfg;
	bcm_pbmp_t pbm, upbm;
	int rv;

	if (vid <= 0)
		return 0;

	rv = bcm_port_config_get(unit, &cfg);
	if (rv != BCM_E_NONE) {
		fprintf(stderr, "tap: bcm_port_config_get: %d\n", rv);
		return -1;
	}

	rv = bcm_vlan_create(unit, (bcm_vlan_t)vid);
	if (rv != BCM_E_NONE && rv != BCM_E_EXISTS) {
		fprintf(stderr, "tap: bcm_vlan_create %d: %d\n", vid, rv);
		return -1;
	}

	/* The port and the CPU: the CPU has to be a member or frames punted to us
	 * and frames we inject both fall outside the VLAN. */
	BCM_PBMP_CLEAR(pbm);
	BCM_PBMP_CLEAR(upbm);
	BCM_PBMP_PORT_ADD(pbm, t->port);
	BCM_PBMP_OR(pbm, cfg.cpu);
	BCM_PBMP_PORT_ADD(upbm, t->port);
	rv = bcm_vlan_port_add(unit, (bcm_vlan_t)vid, pbm, upbm);
	if (rv != BCM_E_NONE) {
		fprintf(stderr, "tap: bcm_vlan_port_add %d: %d\n", vid, rv);
		return -1;
	}

	/*
	 * ⚠ AND OUT OF VLAN 1, WHICH IS A CHIP-WIDE BROADCAST DOMAIN.
	 *
	 * The chip puts every port in the default VLAN at init and adding one to
	 * a second VLAN does not take it out of the first. Leaving it there
	 * keeps every port of the switch in one flood domain, alongside the
	 * per-port VLANs built above -- so the isolation this function's header
	 * describes was never actually in place.
	 *
	 * It is invisible until two front-panel ports can reach each other. On
	 * this board two copper ports were patched together for a link test, and
	 * the first boot on which copper could transmit produced a broadcast
	 * storm in VLAN 1: 320 million frames each way across the patch in
	 * minutes, mirrored exactly between the two ports, and flooded out of
	 * every other member -- 1.2 billion frames at a 40G neighbour that had
	 * nothing to do with the test.
	 *
	 * The predecessor removes the port from VLAN 1 here and never saw this.
	 *
	 * Failure is reported and not fatal: a port that keeps its own VLAN still
	 * routes, and refusing to start over it would be worse than the flooding
	 * it risks. But it is said out loud, because the consequence is a storm.
	 */
	rv = bcm_vlan_port_remove(unit, 1, pbm);
	if (rv != BCM_E_NONE)
		fprintf(stderr, "tap: %s stays in VLAN 1 (bcm_vlan_port_remove: %d); "
			"it shares a broadcast domain with every other port, and two "
			"front-panel ports that can reach each other will storm\n",
			t->name, rv);

	/* What an untagged frame arriving on this port is taken to belong to. */
	rv = bcm_port_untagged_vlan_set(unit, t->port, (bcm_vlan_t)vid);
	if (rv != BCM_E_NONE) {
		fprintf(stderr, "tap: bcm_port_untagged_vlan_set %d: %d\n", vid, rv);
		return -1;
	}

	/*
	 * Spanning-tree state, and what it was before we set it.
	 *
	 * A port can be enabled, linked and a member of the right VLAN and still
	 * forward nothing, because the STP state for its group is BLOCK or
	 * DISABLE. None of the things anybody checks first -- link, speed,
	 * membership, the port map -- shows it, and the symptom is a port that
	 * is up by every measure and silent on the wire.
	 *
	 * NOSaic runs no spanning tree, so the only correct state for a routed
	 * port is FORWARD. Setting it unconditionally is right; printing what it
	 * was is what tells the next person whether this line was load-bearing.
	 */
	{
		int stp = -1, ena = -1;

		bcm_port_stp_get(unit, t->port, &stp);
		bcm_port_enable_get(unit, t->port, &ena);
		rv = bcm_port_stp_set(unit, t->port, BCM_PORT_STP_FORWARD);
		if (rv != BCM_E_NONE)
			fprintf(stderr, "tap: bcm_port_stp_set %s: %d (%s)\n",
				t->name, rv, bcm_errmsg(rv));
		/*
		 * And the state that actually decides whether this port
		 * forwards: the one in ITS VLAN's spanning-tree group.
		 *
		 * bcm_port_stp_set above writes the DEFAULT group. A per-port
		 * service VLAN is not in the default group, so a port can read
		 * FORWARD there and be BLOCKING where it counts. Trident+ fires
		 * no drop counter for that, and the frames are still counted by
		 * the MAC on the way in -- so the port shows traffic arriving,
		 * no discards, and punts nothing.
		 */
		{
			bcm_stg_t stg = -1;
			int vstp = -1;

			if (bcm_vlan_stg_get(unit, (bcm_vlan_t)vid, &stg) == BCM_E_NONE)
				bcm_stg_stp_get(unit, stg, t->port, &vstp);
			printf("tap: %s port %d in vlan %d, untagged "
			       "(was stp=%d enable=%d; vlan stg=%d stp=%d)\n",
			       t->name, t->port, vid, stp, ena, stg, vstp);
		}
	}
	return 0;
}

/*
 * ⚠ BEFORE THE PORTS ARE ENABLED, NOT PORT BY PORT AFTERWARDS.
 *
 * The chip starts with every port in VLAN 1. tap_vlan_setup takes each port
 * out as its tap is made -- but that is after nosaic_sdk_ports() has enabled
 * the ports and waited seconds for them to negotiate, and for all that time
 * the chip is one bridge across every port it has. A neighbour with two links
 * to this switch has its own broadcasts handed back to it on the other link,
 * and learns its own MAC on the wrong port.
 *
 * That happened: a 7050SX2 datapath restarted, and the 7050TX-64 on its two
 * 40G links took 384,000 of its own frames back, learned both its own MACs
 * on the links to the SX2, and dropped every frame addressed to it from then
 * on. OSPF there sat in ExStart, hellos crossing and nothing else.
 *
 * So every port leaves VLAN 1 here, at once, before one is enabled. What
 * arrives before a port has its own VLAN goes to the CPU, which has not
 * started listening, and nowhere else.
 *
 * ⚠ AND L2 AGING ON. The SDK leaves it off unless told -- Broadcom's own
 * shell turns it on from its startup script, which nothing here runs -- and
 * with it off every learned MAC is permanent. The frames above were long gone
 * 45 minutes later; the entries they left were not. 300 s is 802.1D's
 * default. Entries this datapath installs (MLAG's synced MACs) are static
 * and do not age.
 */
/* mac aging, in seconds; 0 is never. Set by nosaic_tap_aging_set, and put
 * into the chip by nosaic_tap_prepare at start. */
static int age_s = 300;

int nosaic_tap_aging_set(int unit, int seconds, char *err, size_t n)
{
	int rv;

	if (seconds != 0 && (seconds < 10 || seconds > 1000000)) {
		if (err != NULL)
			snprintf(err, n, "mac aging %d s: must be 10 to 1000000, or 0 for never", seconds);
		return -1;
	}
	/* 0 is the SDK's "aging off", which is what never means here. */
	rv = bcm_l2_age_timer_set(unit, seconds);
	if (rv != BCM_E_NONE) {
		if (err != NULL)
			snprintf(err, n, "mac aging %d s: the chip refused it (%d)", seconds, rv);
		return -1;
	}
	age_s = seconds;
	printf("tap: mac aging %d s\n", seconds);
	fflush(stdout);
	return 0;
}

int nosaic_tap_aging_get(void)
{
	return age_s;
}

/*
 * Propagate BCM SDK link state to the TAP carrier.
 *
 * A TAP interface is always LOWER_UP after its fd opens, because the kernel
 * has no hardware to query. TUNSETCARRIER decouples that: it lets userspace
 * report the physical carrier state, so FRR and the kernel route the same way
 * they would on a real NIC -- keeping routes and adjacencies off a port that
 * has lost signal.
 *
 * tap_set_carrier is called from two places: the linkscan callback (on every
 * link state change) and nosaic_tap_sync_carrier (once after linkscan
 * settles, to sync the initial state). Both run with ntaps stable and
 * taps[].fd written once at startup, so no lock is needed.
 */
static void tap_set_carrier(bcm_port_t port, int up)
{
	int i, val = up ? 1 : 0;

	for (i = 0; i < ntaps; i++) {
		if (taps[i].port == port) {
			if (ioctl(taps[i].fd, TUNSETCARRIER, &val) < 0)
				fprintf(stderr, "tap: TUNSETCARRIER(%s, %d): %s\n",
					taps[i].name, val, strerror(errno));
			return;
		}
	}
}

static void tap_linkscan_cb(int unit, bcm_port_t port, bcm_port_info_t *info)
{
	int status = 0;

	(void)info;
	if (bcm_port_link_status_get(unit, port, &status) == BCM_E_NONE)
		tap_set_carrier(port, status == BCM_PORT_LINK_STATUS_UP);
}

void nosaic_tap_sync_carrier(int unit)
{
	int i, status;

	for (i = 0; i < ntaps; i++) {
		if (bcm_port_link_status_get(unit, taps[i].port, &status) == BCM_E_NONE)
			tap_set_carrier(taps[i].port,
					status == BCM_PORT_LINK_STATUS_UP);
	}
	printf("tap: carrier synced for %d port(s)\n", ntaps);
	fflush(stdout);
}

void nosaic_tap_prepare(int unit)
{
	bcm_port_config_t cfg;
	int rv;

	if (bcm_port_config_get(unit, &cfg) == BCM_E_NONE) {
		rv = bcm_vlan_port_remove(unit, 1, cfg.port);
		if (rv != BCM_E_NONE)
			fprintf(stderr, "tap: the ports stay in VLAN 1 until their taps are made "
				"(bcm_vlan_port_remove: %d); two links to one neighbour will "
				"loop until then\n", rv);
	}
	rv = bcm_l2_age_timer_set(unit, age_s);
	if (rv != BCM_E_NONE)
		fprintf(stderr, "tap: bcm_l2_age_timer_set(%d): %d; learned MACs will "
			"never age\n", age_s, rv);
	else
		printf("tap: every port out of VLAN 1 before enabling; L2 aging %d s\n", age_s);
	fflush(stdout);
}

/* Natural order for port names: prefix ("et", "swp"), then numeric cage
 * index, then optional breakout subport ("s0".."s3"), so swp29s0..swp29s3
 * sit cleanly between swp28 and swp30 regardless of property-table swaps. */
static int tap_spec_cmp(const void *pa, const void *pb)
{
	const struct tap_spec *a = pa;
	const struct tap_spec *b = pb;
	const char *sa = a->name ? a->name : "";
	const char *sb = b->name ? b->name : "";

	while (*sa && *sb) {
		if (*sa >= '0' && *sa <= '9' && *sb >= '0' && *sb <= '9') {
			char *ea, *eb;
			unsigned long na = strtoul(sa, &ea, 10);
			unsigned long nb = strtoul(sb, &eb, 10);
			if (na != nb)
				return (na < nb) ? -1 : 1;
			sa = ea;
			sb = eb;
			continue;
		}
		if (*sa != *sb)
			return ((unsigned char)*sa < (unsigned char)*sb) ? -1 : 1;
		sa++;
		sb++;
	}
	if (*sa != *sb)
		return *sa ? 1 : -1;
	return 0;
}

int nosaic_tap_start(int unit, const struct tap_spec *specs, int n)
{
	struct tap_spec sorted[MAX_TAPS];
	int i, rv;

	/*
	 * Refuse rather than truncate.
	 *
	 * Quietly dropping the taps past the limit produces a switch that is
	 * short a few ports for no stated reason, and the failure surfaces
	 * somewhere else entirely: the network service waits forever for an
	 * interface that was silently never made, and takes the routing daemons
	 * down with it. Saying so here costs one line and points at the cause.
	 */
	if (n > MAX_TAPS) {
		fprintf(stderr, "tap: %d taps requested but at most %d are "
			"supported; refusing rather than silently making %d\n",
			n, MAX_TAPS, MAX_TAPS);
		return -1;
	}
	tap_unit = unit;

	/*
	 * The whole transmit ring, up front and never freed. The callback is
	 * set here rather than per frame because it is what selects the SDK's
	 * asynchronous path, and a packet that lost it would silently park the
	 * pump thread again.
	 */
	for (i = 0; i < TX_RING; i++) {
		rv = bcm_pkt_alloc(unit, TAP_MTU + 8, BCM_TX_CRC_APPEND,
				   &tx_ring[i]);
		if (rv != BCM_E_NONE || tx_ring[i] == NULL) {
			fprintf(stderr, "tap: bcm_pkt_alloc %d of %d: %d\n",
				i + 1, TX_RING, rv);
			return -1;
		}
		tx_ring[i]->call_back = tap_tx_done;
		tx_busy[i] = 0;
		tx_free[i] = i;
	}
	tx_nfree = TX_RING;

	memcpy(sorted, specs, (size_t)n * sizeof(sorted[0]));
	qsort(sorted, (size_t)n, sizeof(sorted[0]), tap_spec_cmp);

	for (i = 0; i < n; i++) {
		if (tap_open(&taps[ntaps], sorted[i].name, sorted[i].port, ntaps,
			     sorted[i].mtu) != 0)
			return -1;
		if (tap_frame_max(unit, sorted[i].port, sorted[i].mtu) != 0)
			return -1;
		taps[ntaps].vlan = sorted[i].vlan;
		if (sorted[i].mtu > 0)
			taps[ntaps].mtu = sorted[i].mtu;
		if (tap_vlan_setup(unit, &taps[ntaps], sorted[i].vlan) != 0)
			return -1;
		printf("tap: %s <-> port %d\n", taps[ntaps].name, taps[ntaps].port);
		ntaps++;
	}
	if (ntaps == 0)
		return 0;

	rv = bcm_rx_register(unit, "nosaic-tap", tap_rx, RX_PRIORITY, NULL,
			     BCM_RCO_F_ALL_COS);
	if (rv != BCM_E_NONE) {
		fprintf(stderr, "tap: bcm_rx_register: %d\n", rv);
		return -1;
	}

	/*
	 * Track physical link state on the TAP carrier.
	 *
	 * Without this every TAP is permanently LOWER_UP -- the kernel sees an
	 * open fd and assumes carrier. A port that has lost signal then keeps its
	 * routes and adjacencies, which is the opposite of what a correctly wired
	 * switch should do.
	 *
	 * nosaic_tap_sync_carrier() does the initial sync once linkscan has
	 * had time to settle; this callback handles every change after that.
	 *
	 * Non-fatal: the datapath still forwards if this fails, just with static
	 * carrier on every TAP.
	 */
	if (bcm_linkscan_register(unit, tap_linkscan_cb) != BCM_E_NONE)
		fprintf(stderr, "tap: bcm_linkscan_register: carrier will not "
			"track physical link state\n");
	else
		printf("tap: linkscan registered; Linux carrier tracks physical link\n");

	if (!bcm_rx_active(unit)) {
		bcm_rx_cfg_t cfg;

		/*
		 * The receive configuration, chosen rather than inherited.
		 *
		 * bcm_rx_start(unit, NULL) accepts the SDK's defaults, and two of
		 * them decide what this switch's control plane can carry:
		 *
		 *   global_pps      1000    a SOFTWARE rate limit, applied in the
		 *                           SDK's RX thread for this chip family
		 *                           (bcm_esw_rx_rate_set, esw/rx.c:5432)
		 *   8 chains x 8    64      every packet that may be in flight
		 *   packets                 between the chip and this process
		 *
		 * Sixty-four packets of buffering and a thousand a second is
		 * enough for ping, ARP and OSPF, and nothing else. It is not a
		 * rate anybody chose for this board -- it is what NULL means.
		 *
		 * These numbers are deliberately modest rather than maximal. The
		 * far end of this path is one process doing a write() per frame,
		 * so raising the limit raises what can be aimed at that process
		 * too: a punt path is also an attack surface, and "as high as it
		 * goes" would be trading one failure for a worse one.
		 */
		bcm_rx_cfg_t_init(&cfg);
		cfg.pkt_size       = RX_PKT_SIZE;
		cfg.pkts_per_chain = RX_PKTS_PER_CHAIN;
		cfg.global_pps     = RX_GLOBAL_PPS;
		cfg.max_burst      = RX_PKTS_PER_CHAIN;
		cfg.chan_cfg[1].chains = RX_CHAINS;
		cfg.chan_cfg[1].cos_bmp = 0xff;

		rv = bcm_rx_start(unit, &cfg);
		if (rv != BCM_E_NONE) {
			fprintf(stderr, "tap: bcm_rx_start: %d (%s)\n",
				rv, bcm_errmsg(rv));
			return -1;
		}
		printf("tap: rx %d pps, %d chains x %d packets\n",
		       RX_GLOBAL_PPS, RX_CHAINS, RX_PKTS_PER_CHAIN);
	}
	return ntaps;
}

/*
 * What the chip did with each bridged port.
 *
 * "We called bcm_tx and it returned success" is not the same claim as "the
 * chip put a frame on the wire", and this project has been caught by the
 * difference more than once -- a transmit bitmap ANDed to nothing returns
 * BCM_E_NONE having built no descriptor. The egress discard and error columns
 * are the ones worth watching: they separate "the chip never sent it" from
 * "the chip sent it and the far end did not like it", which look identical
 * from here otherwise.
 */
static int l2_dump_cb(int unit, bcm_l2_addr_t *info, void *user_data)
{
	int *n = user_data;

	if (*n < 24)
		printf("l2:   %02x:%02x:%02x:%02x:%02x:%02x vlan %d mod %d port %d "
		       "(local %d)%s\n",
		       info->mac[0], info->mac[1], info->mac[2],
		       info->mac[3], info->mac[4], info->mac[5],
		       info->vid, info->modid, info->port,
		       nosaic_l2_port(unit, info),
		       (info->flags & BCM_L2_STATIC) ? " static" : "");
	(*n)++;
	return BCM_E_NONE;
}

void nosaic_tap_stats(void)
{
	static const struct {
		const char    *name;
		bcm_stat_val_t val;
	} want[] = {
		{ "in-uc",    snmpIfInUcastPkts },
		{ "in-nuc",   snmpIfInNUcastPkts },
		{ "out-uc",   snmpIfOutUcastPkts },
		{ "out-nuc",  snmpIfOutNUcastPkts },
		{ "in-disc",  snmpIfInDiscards },
		{ "out-disc", snmpIfOutDiscards },
		{ "in-err",   snmpIfInErrors },
		{ "out-err",  snmpIfOutErrors },
	};
	int i, j, traffic;

	bcm_stat_sync(tap_unit);
	for (i = 0; i < ntaps; i++) {
		int link = -1;

		if (taps[i].fd < 0)
			continue;

		/* Link state as LINKSCAN sees it, which is the state that matters:
		 * the transmit path ANDs its port bitmap with linkscan's, and a port
		 * missing from that bitmap gets no descriptor built and no error
		 * returned. The far end can report the link up while this says
		 * otherwise, and then every frame vanishes silently. */
		bcm_port_link_status_get(tap_unit, taps[i].port, &link);

		/*
		 * Unicast counters alone cannot answer "is this port receiving".
		 * ARP is broadcast, so a port that never resolves a neighbour
		 * shows in-uc=0 whether frames are arriving or not -- the counter
		 * and the fault produce the same number. in-nuc is the one that
		 * distinguishes them.
		 *
		 * Loopback is here for the same reason: a port in MAC loopback
		 * reports link, because the PHY still sends idles and the far end
		 * still locks, and passes no traffic in either direction. Every
		 * status the SDK offers says that port is healthy.
		 */
		{
			int lb = -1, fmax = -1;
			bcm_port_if_t intf = 0;
			bcm_port_ability_t ab;
			uint32 fd = 0;

			bcm_port_loopback_get(tap_unit, taps[i].port, &lb);
			bcm_port_frame_max_get(tap_unit, taps[i].port, &fmax);

			/*
			 * What the PHY says it can do, and how the MAC is
			 * currently wired to it.
			 *
			 * ⚠ THIS IS THE ONLY THING HERE THAT PROVES A PHY IS
			 * ALIVE ON A PORT WITH NO CARRIER.
			 *
			 * Every other field on this line looks identical on a
			 * board whose external PHY is dead or was never bound:
			 * the VLAN is still built, the tap still exists, frames
			 * still leave the MAC, and the counters still read zero
			 * in. bcm_port_ability_local_get cannot be answered
			 * from the switch chip alone -- for a port behind an
			 * external PHY the SDK has to reach the part over MDIO
			 * -- so a copper ability mask on a dark port is
			 * evidence that the whole path to the PHY works and is
			 * merely waiting for a neighbour.
			 *
			 * A 10GBASE-T port reports the copper speeds it can
			 * negotiate. A bare SerDes port reports its one speed.
			 * The difference is the diagnosis.
			 */
			bcm_port_interface_get(tap_unit, taps[i].port, &intf);
			memset(&ab, 0, sizeof(ab));
			if (bcm_port_ability_local_get(tap_unit, taps[i].port, &ab) == BCM_E_NONE)
				fd = (uint32)ab.speed_full_duplex;

			printf("port: %s (port %d) link=%d lb=%d fmax=%d "
			       "intf=%d ability=%#x tx-ok=%lu tx-err=%lu "
			       "tx-nobuf=%lu tx-nolink=%lu tx-switched=%lu",
			       taps[i].name, taps[i].port, link, lb, fmax,
			       (int)intf, (unsigned)fd,
			       taps[i].tx_ok, taps[i].tx_err, taps[i].tx_nobuf, taps[i].tx_nolink,
			       taps[i].tx_switched);
		}
		traffic = 0;
		for (j = 0; j < (int)(sizeof(want) / sizeof(want[0])); j++) {
			uint64 v;
			unsigned long long n;
			int rv;

			/* A counter this chip does not keep is reported, not skipped.
			 * Silently dropping it leaves a diagnostic that looks like it
			 * ran and answered, which is worse than one that admits it
			 * could not. */
			rv = bcm_stat_get(tap_unit, taps[i].port, want[j].val, &v);
			if (rv != BCM_E_NONE) {
				printf("  %s=?(%d)", want[j].name, rv);
				/* Unreadable is not the same as zero. A port whose
				 * counters cannot be read must not be accused of
				 * carrying nothing. */
				traffic = -1;
				continue;
			}
			n = (unsigned long long)COMPILER_64_LO(v) |
			    ((unsigned long long)COMPILER_64_HI(v) << 32);
			printf("  %s=%llu", want[j].name, n);
			if (traffic >= 0 && n != 0 && want[j].val != snmpIfInDiscards &&
			    want[j].val != snmpIfOutDiscards &&
			    want[j].val != snmpIfInErrors &&
			    want[j].val != snmpIfOutErrors)
				traffic = 1;
		}
		printf("\n");

		/*
		 * A port with link and nothing on it, in either direction.
		 *
		 * This is a real state and it has cost two days on this fleet. The
		 * port reports link, the tap is bound, the VLAN and STP state are
		 * right, the per-port bring-up ran with the same values as a port
		 * that works, and not one frame moves either way -- with no errors
		 * and no discards, because nothing was ever attempted badly enough
		 * to count. Every diagnostic says the port is healthy.
		 *
		 * It is distinguishable from the ordinary cases, which is why it is
		 * worth saying:
		 *
		 *   link down            obvious, and reported by OPER already
		 *   far end dark         we still transmit, so out-nuc climbs
		 *   wrong polarity       frames arrive and fail to decode; errors
		 *   nothing to talk to   a routed port still sends its own hellos
		 *
		 * All of those move a counter. Only this one leaves every counter
		 * at zero while the link is up.
		 *
		 * Not fatal, and deliberately not acted on: the cause is not yet
		 * known -- reproducing it needs the far end to go away while this
		 * daemon restarts, which has not been reproducible on demand -- and
		 * a remedy for a fault nobody understands is how a switch acquires
		 * behaviour nobody can explain. This says what it sees and leaves
		 * the decision to a person.
		 *
		 * Counted rather than announced every interval: a port that has
		 * only just come up is legitimately silent for a moment, and a
		 * warning that fires on every fresh link is one nobody reads.
		 */
		/* ★ LINK AND A REAL SPEED, NOT LINK.
		 *
		 * Without this the detector is unusable on a board with external
		 * PHYs, where every unconnected copper port reports link. The
		 * board's filter is the only thing that can tell those apart. */
		if (link == 1 && tap_link_real != NULL && !tap_link_real(taps[i].port))
			link = 0;

		if (link == 1 && traffic == 0) {
			if (++taps[i].silent == TAP_SILENT_INTERVALS)
				printf("tap: %s (port %d) has link and has carried NOTHING "
				       "in either direction for %d intervals -- not a "
				       "counter that failed to read, and not a far end "
				       "that is merely quiet, because this port's own "
				       "transmits are not reaching the wire either. "
				       "Restarting the datapath has cleared this before; "
				       "the cause is not understood, so capture "
				       "`nosaic show ports` and this log before doing so.\n",
				       taps[i].name, taps[i].port, TAP_SILENT_INTERVALS);
		} else {
			taps[i].silent = 0;
		}
	}

	/*
	 * Say it out loud when the ring is exhausted.
	 *
	 * This is the one condition that used to be invisible: before the ring
	 * existed the pump simply stopped, every other diagnostic kept
	 * answering normally, and the switch looked healthy while it was mute.
	 * Now transmit degrades instead of stopping, which is only an
	 * improvement if somebody is told.
	 */
	{
		int inflight = tap_tx_inflight();

		if (inflight >= TX_RING)
			printf("tap: transmit ring full (%d/%d in flight) -- the "
			       "SDK has stopped completing transmits; frames are "
			       "being dropped rather than blocking the pump\n",
			       inflight, TX_RING);
	}

	printf("tap: %lu punted frame(s) matched no tap\n", rx_unmatched);
	if (rx_nosvi != 0)
		printf("tap: %lu punted frame(s) in a user vlan with no svi\n",
		       rx_nosvi);
	for (i = 0; i < nunclaimed; i++)
		printf("tap:   src_port %d: %lu frame(s)\n",
		       unclaimed[i].src, unclaimed[i].n);

	/*
	 * What the chip says the VLAN contains, rather than what we asked it to
	 * contain. bcm_vlan_port_add returning BCM_E_NONE says the call was
	 * accepted; it does not say the CPU ended up a member, and a VLAN
	 * without the CPU in it punts nothing -- frames arrive at the port,
	 * forward correctly, and never reach us. Reading it back is the only
	 * way to tell that apart from a port that is not receiving.
	 */
	{
		bcm_port_config_t cfg;
		int have_cfg = (bcm_port_config_get(tap_unit, &cfg) == BCM_E_NONE);

		for (i = 0; i < ntaps; i++) {
			bcm_pbmp_t pbm, upbm;
			bcm_port_t p;
			int cpu_in = -1;

			if (taps[i].vlan <= 0)
				continue;
			if (bcm_vlan_port_get(tap_unit, (bcm_vlan_t)taps[i].vlan,
					      &pbm, &upbm) != BCM_E_NONE) {
				printf("vlan: %s vid %d unreadable\n",
				       taps[i].name, taps[i].vlan);
				continue;
			}
			if (have_cfg) {
				cpu_in = 0;
				BCM_PBMP_ITER(cfg.cpu, p) {
					if (BCM_PBMP_MEMBER(pbm, p))
						cpu_in = 1;
				}
			}
			printf("vlan: %s vid %d members", taps[i].name, taps[i].vlan);
			BCM_PBMP_ITER(pbm, p)
				printf(" %d", p);
			printf(" untagged");
			BCM_PBMP_ITER(upbm, p)
				printf(" %d", p);
			printf("  cpu-member=%d\n", cpu_in);
		}
	}

	/*
	 * The L2 table: whether the chip has seen a frame on this port at all.
	 *
	 * This is the measurement that does not depend on the counter subsystem
	 * or on the punt path. A source MAC learned against a port is proof the
	 * ASIC received and accepted a frame there, whatever the MIB counters
	 * read and whether or not anything reached the CPU. An empty table for
	 * a port whose link is up says the frames are not arriving; an entry
	 * says they are, and the fault is above the MAC.
	 */
	{
		int n = 0;

		printf("l2: learned entries:\n");
		bcm_l2_traverse(tap_unit, l2_dump_cb, &n);
		if (n == 0)
			printf("l2:   (none)\n");
	}
	fflush(stdout);
}

int nosaic_tap_count(void)
{
	int n;

	pthread_rwlock_rdlock(&tap_lock);
	n = ntaps;
	pthread_rwlock_unlock(&tap_lock);
	return n;
}

int nosaic_tap_info(int i, const char **name, int *port, int *vlan, int *mtu,
		    unsigned char mac[6])
{
	pthread_rwlock_rdlock(&tap_lock);
	if (i < 0 || i >= ntaps || taps[i].fd < 0) {
		pthread_rwlock_unlock(&tap_lock);
		return -1;
	}
	if (name != NULL)
		*name = taps[i].name;
	if (port != NULL)
		*port = taps[i].port;
	if (vlan != NULL)
		*vlan = taps[i].vlan;
	if (mtu != NULL)
		*mtu = taps[i].mtu;
	if (mac != NULL)
		memcpy(mac, taps[i].mac, 6);
	pthread_rwlock_unlock(&tap_lock);
	return 0;
}

int nosaic_tap_port_add(int unit, const char *name, int port, int vlan, int mtu,
			unsigned char mac[6])
{
	int i, slot = -1;

	pthread_rwlock_wrlock(&tap_lock);
	for (i = 0; i < ntaps; i++) {
		if (taps[i].fd >= 0 && taps[i].port == port) {
			if (mac != NULL)
				memcpy(mac, taps[i].mac, 6);
			pthread_rwlock_unlock(&tap_lock);
			return 0;
		}
		if (taps[i].fd < 0 && slot < 0)
			slot = i;
	}
	if (slot < 0) {
		if (ntaps >= MAX_TAPS) {
			pthread_rwlock_unlock(&tap_lock);
			fprintf(stderr, "tap: %s: all %d port taps are in use\n",
				name, MAX_TAPS);
			return -1;
		}
		slot = ntaps;
	}
	memset(&taps[slot], 0, sizeof(taps[slot]));
	taps[slot].fd = -1;
	if (tap_open(&taps[slot], name, port, slot, mtu) != 0) {
		taps[slot].fd = -1;
		pthread_rwlock_unlock(&tap_lock);
		return -1;
	}
	if (tap_frame_max(unit, port, mtu) != 0) {
		close(taps[slot].fd);
		taps[slot].fd = -1;
		pthread_rwlock_unlock(&tap_lock);
		return -1;
	}
	taps[slot].vlan = vlan;
	if (mtu > 0)
		taps[slot].mtu = mtu;
	if (tap_vlan_setup(unit, &taps[slot], vlan) != 0) {
		close(taps[slot].fd);
		taps[slot].fd = -1;
		pthread_rwlock_unlock(&tap_lock);
		return -1;
	}
	if (mac != NULL)
		memcpy(mac, taps[slot].mac, 6);
	if (slot == ntaps)
		ntaps++;
	printf("tap: %s <-> port %d\n", taps[slot].name, taps[slot].port);
	fflush(stdout);
	pthread_rwlock_unlock(&tap_lock);
	return 0;
}

void nosaic_tap_port_del(int port, char *name_out, size_t name_len)
{
	int i;

	if (name_out != NULL && name_len > 0)
		name_out[0] = '\0';
	pthread_rwlock_wrlock(&tap_lock);
	for (i = 0; i < ntaps; i++) {
		if (taps[i].fd >= 0 && taps[i].port == port) {
			int vid = taps[i].vlan;

			if (name_out != NULL && name_len > 0)
				snprintf(name_out, name_len, "%s", taps[i].name);
			close(taps[i].fd);
			taps[i].fd = -1;
			taps[i].port = -1;
			taps[i].vlan = 0;
			if (vid > 1) {
				bcm_pbmp_t pbm;
				BCM_PBMP_CLEAR(pbm);
				BCM_PBMP_PORT_ADD(pbm, port);
				(void)bcm_vlan_port_remove(tap_unit, (bcm_vlan_t)vid, pbm);
				(void)bcm_vlan_destroy(tap_unit, (bcm_vlan_t)vid);
			}
		}
	}
	pthread_rwlock_unlock(&tap_lock);
}

static int set_if_mtu(const char *ifname, int mtu, char *err, size_t errlen)
{
	int sock;
	struct ifreq ifr;

	sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (sock < 0) {
		snprintf(err, errlen, "socket(%s): %s", ifname, strerror(errno));
		return -1;
	}
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, IFNAMSIZ, "%s", ifname);
	ifr.ifr_mtu = mtu;
	if (ioctl(sock, SIOCSIFMTU, &ifr) != 0) {
		int e = errno;
		close(sock);
		snprintf(err, errlen, "SIOCSIFMTU(%s, %d): %s", ifname, mtu, strerror(e));
		return -1;
	}
	close(sock);
	return 0;
}

/* Program frame_max on one hardware port. Accepts BCM_E_UNAVAIL like the boot
 * path (tap_frame_max). Records old_fmax and whether a write occurred so the
 * caller can roll back if the kernel ioctl fails. */
static int set_port_fmax(int port, const char *name, int mtu,
			 int *old_fmax, int *changed, char *err, size_t errlen)
{
	int cur = 0, rv;
	int want = mtu + 14 + 4 + 4;

	*old_fmax = 0;
	*changed = 0;
	if (bcm_port_frame_max_get(tap_unit, port, &cur) == BCM_E_NONE) {
		*old_fmax = cur;
		if (cur == want)
			return 0;
	}
	rv = bcm_port_frame_max_set(tap_unit, port, want);
	if (rv == BCM_E_UNAVAIL)
		return 0;
	if (rv != BCM_E_NONE) {
		snprintf(err, errlen, "bcm_port_frame_max_set(%s, %d): %s",
			 name, want, bcm_errmsg(rv));
		return -1;
	}
	*changed = 1;
	return 0;
}

int nosaic_tap_set_mtu(const char *name, int mtu, char *err, size_t errlen)
{
	int i, old_fmax = 0, changed = 0;
	int lag_key = 0, lag_svc = 0;
	bcm_pbmp_t lag_pbmp;

	if (name == NULL || name[0] == '\0') {
		snprintf(err, errlen, "port name is required");
		return -1;
	}
	if (mtu < 68 || mtu > TAP_MAX_IP_MTU) {
		snprintf(err, errlen, "MTU %d out of range (68..%d)", mtu, TAP_MAX_IP_MTU);
		return -1;
	}

	/* 1. Front-panel physical port. */
	pthread_rwlock_wrlock(&tap_lock);
	for (i = 0; i < ntaps; i++) {
		int cur_fmax = 0, grv;

		if (taps[i].fd < 0 || strcmp(taps[i].name, name) != 0)
			continue;
		grv = bcm_port_frame_max_get(tap_unit, taps[i].port, &cur_fmax);
		if (taps[i].mtu == mtu &&
		    (grv == BCM_E_UNAVAIL || (grv == BCM_E_NONE && cur_fmax == mtu + 22))) {
			pthread_rwlock_unlock(&tap_lock);
			return 0;
		}
		if (set_port_fmax(taps[i].port, name, mtu, &old_fmax, &changed,
				  err, errlen) != 0) {
			pthread_rwlock_unlock(&tap_lock);
			return -1;
		}
		if (set_if_mtu(name, mtu, err, errlen) != 0) {
			if (changed && old_fmax > 0)
				(void)bcm_port_frame_max_set(tap_unit, taps[i].port, old_fmax);
			pthread_rwlock_unlock(&tap_lock);
			return -1;
		}
		taps[i].mtu = mtu;
		pthread_rwlock_unlock(&tap_lock);
		printf("tap: %s mtu set to %d (fmax %d)\n", name, mtu, mtu + 22);
		fflush(stdout);
		return 0;
	}
	pthread_rwlock_unlock(&tap_lock);

	/* 2. LAG (apply to every member port + the LAG tap po<N>). */
	BCM_PBMP_CLEAR(lag_pbmp);
	if (nosaic_lag_iface(name, &lag_key, &lag_pbmp, &lag_svc) == 0) {
		bcm_port_t p;
		int any_changed = 0;

		pthread_rwlock_wrlock(&tap_lock);
		BCM_PBMP_ITER(lag_pbmp, p) {
			for (i = 0; i < ntaps; i++) {
				if (taps[i].fd < 0 || taps[i].port != p)
					continue;
				if (set_port_fmax(p, taps[i].name, mtu, &old_fmax, &changed,
						  err, errlen) != 0) {
					pthread_rwlock_unlock(&tap_lock);
					return -1;
				}
				if (taps[i].mtu != mtu) {
					if (set_if_mtu(taps[i].name, mtu, err, errlen) != 0) {
						if (changed && old_fmax > 0)
							(void)bcm_port_frame_max_set(tap_unit, p, old_fmax);
						pthread_rwlock_unlock(&tap_lock);
						return -1;
					}
					taps[i].mtu = mtu;
					any_changed = 1;
				}
				if (changed)
					any_changed = 1;
			}
		}
		pthread_rwlock_unlock(&tap_lock);

		pthread_rwlock_wrlock(&svi_lock);
		for (i = 0; i < nsvi; i++) {
			if (svis[i].fd >= 0 && strcmp(svis[i].name, name) == 0) {
				if (svis[i].mtu != mtu) {
					if (set_if_mtu(name, mtu, err, errlen) != 0) {
						pthread_rwlock_unlock(&svi_lock);
						return -1;
					}
					svis[i].mtu = mtu;
					any_changed = 1;
				}
				break;
			}
		}
		pthread_rwlock_unlock(&svi_lock);
		if (any_changed) {
			printf("tap: %s (LAG) mtu set to %d\n", name, mtu);
			fflush(stdout);
		}
		return 0;
	}

	/* 3. SVI tap (vlan<VID>). */
	pthread_rwlock_wrlock(&svi_lock);
	for (i = 0; i < nsvi; i++) {
		if (svis[i].fd < 0 || strcmp(svis[i].name, name) != 0)
			continue;
		if (svis[i].mtu == mtu) {
			pthread_rwlock_unlock(&svi_lock);
			return 0;
		}
		if (set_if_mtu(name, mtu, err, errlen) != 0) {
			pthread_rwlock_unlock(&svi_lock);
			return -1;
		}
		svis[i].mtu = mtu;
		pthread_rwlock_unlock(&svi_lock);
		printf("tap: %s mtu set to %d\n", name, mtu);
		fflush(stdout);
		return 0;
	}
	pthread_rwlock_unlock(&svi_lock);

	snprintf(err, errlen, "no such port \"%s\"", name);
	return -1;
}

int nosaic_tap_svi_add(int vid, const char *name, unsigned char mac[6])
{
	int i, slot = -1;

	pthread_rwlock_wrlock(&svi_lock);
	for (i = 0; i < nsvi; i++) {
		if (svis[i].fd >= 0 && svis[i].vlan == vid) {
			memcpy(mac, svis[i].mac, 6);        /* already there */
			pthread_rwlock_unlock(&svi_lock);
			return 0;
		}
		if (svis[i].fd < 0 && slot < 0)
			slot = i;
	}
	if (slot < 0) {
		if (nsvi >= MAX_SVI) {
			pthread_rwlock_unlock(&svi_lock);
			fprintf(stderr, "tap: %s: all %d SVI taps are in use\n",
				name, MAX_SVI);
			return -1;
		}
		slot = nsvi;
	}
	memset(&svis[slot], 0, sizeof(svis[slot]));
	svis[slot].fd = -1;
	/*
	 * The MAC's last byte continues past the ports' (0x50 + port index),
	 * so an SVI's address is distinct from every port's on this switch and,
	 * through tap_mac_base, from every other switch's.
	 */
	if (tap_open(&svis[slot], name, -1, MAX_TAPS + slot, 0) != 0) {
		svis[slot].fd = -1;
		pthread_rwlock_unlock(&svi_lock);
		return -1;
	}
	svis[slot].vlan = vid;
	svis[slot].port = -1;
	memcpy(mac, svis[slot].mac, 6);
	if (slot == nsvi)
		nsvi++;
	pthread_rwlock_unlock(&svi_lock);
	printf("tap: %s <-> vlan %d\n", name, vid);
	fflush(stdout);
	return 0;
}

/* A routed LAG's tap: an SVI-like tap on its service VLAN, marked so its
 * transmit goes to one member. */
int nosaic_tap_lag_add(int vid, const char *name, unsigned char mac[6], int lag)
{
	int i, rv = nosaic_tap_svi_add(vid, name, mac);

	if (rv != 0)
		return rv;
	pthread_rwlock_wrlock(&svi_lock);
	for (i = 0; i < nsvi; i++)
		if (svis[i].fd >= 0 && svis[i].vlan == vid)
			svis[i].lag = lag;
	pthread_rwlock_unlock(&svi_lock);
	return 0;
}

void nosaic_tap_svi_del(int vid)
{
	int i;

	pthread_rwlock_wrlock(&svi_lock);
	for (i = 0; i < nsvi; i++) {
		if (svis[i].fd >= 0 && svis[i].vlan == vid) {
			/* A tap made without IFF_TUN_PERSIST goes away with its
			 * fd, and the kernel takes its addresses and routes with
			 * it -- which is what DelSVI means. */
			close(svis[i].fd);
			svis[i].fd = -1;
			svis[i].vlan = 0;
			svis[i].lag = 0;
		}
	}
	pthread_rwlock_unlock(&svi_lock);
}

void nosaic_tap_pump(void (*tick)(void), int tick_ms)
{
	struct pollfd fds[MAX_TAPS + MAX_SVI];
	int           tapfd[MAX_TAPS];
	int           svifd[MAX_SVI];
	unsigned char buf[TAP_MTU];
	int i, n, ns;

	for (;;) {
		pthread_rwlock_rdlock(&tap_lock);
		n = ntaps;
		for (i = 0; i < n; i++) {
			tapfd[i] = taps[i].fd;
			fds[i].fd = taps[i].fd;
			fds[i].events = POLLIN;
			fds[i].revents = 0;
		}
		pthread_rwlock_unlock(&tap_lock);
		pthread_rwlock_rdlock(&svi_lock);
		ns = nsvi;
		for (i = 0; i < ns; i++) {
			svifd[i] = svis[i].fd;
			fds[n + i].fd = svis[i].fd;       /* -1 is ignored by poll */
			fds[n + i].events = POLLIN;
			fds[n + i].revents = 0;
		}
		pthread_rwlock_unlock(&svi_lock);

		/*
		 * Never wait for ever. An SVI made while the pump sleeps in
		 * poll() is not in this set, and would stay deaf -- sending
		 * nothing -- until some other tap happened to have a frame.
		 */
		if (poll(fds, (nfds_t)(n + ns), tick != NULL ? tick_ms : 1000) < 0) {
			if (errno == EINTR)
				continue;
			return;
		}
		if (tick != NULL)
			tick();
		pthread_rwlock_rdlock(&tap_lock);
		for (i = 0; i < n; i++) {
			ssize_t len;

			if (taps[i].fd < 0 || taps[i].fd != tapfd[i] ||
			    !(fds[i].revents & POLLIN))
				continue;
			len = read(taps[i].fd, buf, sizeof(buf));
			if (len > 0)
				tap_tx(&taps[i], buf, (int)len);
		}
		pthread_rwlock_unlock(&tap_lock);
		pthread_rwlock_rdlock(&svi_lock);
		for (i = 0; i < ns; i++) {
			ssize_t len;

			/* The slot may have been closed, or even reused, since
			 * the poll: only read an fd that is still this one. */
			if (!(fds[n + i].revents & POLLIN) || svifd[i] < 0 ||
			    svis[i].fd != svifd[i])
				continue;
			len = read(svis[i].fd, buf, sizeof(buf));
			if (len > 0 && svis[i].lag)
				tap_tx_lag(&svis[i], buf, (int)len);
			else if (len > 0) {
				if (nosaic_gw_on(svis[i].vlan))
					nd_from_own(&svis[i], buf, (int)len);
				tap_tx_svi(&svis[i], buf, (int)len);
			}
		}
		pthread_rwlock_unlock(&svi_lock);
	}
}
