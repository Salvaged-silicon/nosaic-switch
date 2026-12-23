/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Port counters for the Prestera xCat: switchapi.Counters from each port
 * MAC's MIB block, and switchapi.CPUCounters from each port's tap.
 *
 * THE BLOCKS. Each port MAC has 32 counter words. Measured on the
 * EX2200-C-12T-2G, with traffic of known size and count:
 *
 *   ports 0-5     0x04010000 + p * 0x80
 *   ports 6-11    0x04810000 + (p - 6) * 0x80
 *   ports 24-27   0x09300000 + (p - 24) * 0x20000
 *
 * Ports 1, 2, 6, 26 and 27 were each counted. A second address for ports
 * 6-11, 0x04018000, stays at zero while port 6 carries frames.
 *
 * THE WORDS, by byte offset (the uplinks' blocks have the same layout):
 *
 *   0x00/0x04  good octets received, 64 bits    0x38/0x3c  good octets sent, 64 bits
 *   0x08       bad octets received              0x40       unicast frames sent
 *   0x0c       sent with a FIFO underrun or     0x44       excessive collisions
 *              a CRC error                      0x48       multicast frames sent
 *   0x10       unicast frames received          0x4c       broadcast frames sent
 *   0x18       broadcast frames received        0x5c       receive FIFO overruns
 *   0x1c       multicast frames received        0x60-0x70  undersize, fragments,
 *                                                          oversize, jabber, errored
 *
 * The frame counters at 0x10 and 0x40 are unicast only: 20 multicast frames
 * sent leave 0x40 at zero and count at 0x48. So a packet total is the sum of
 * the three.
 *
 * READING THEM. Every word clears when it is read. The 64-bit octet counters
 * are read low half first, and the high half must be the next read: read the
 * low half alone and the next read of any counter returns the high half,
 * leaving the counter addressed unread. So a block is always read whole, in
 * order, under one lock, and every word is added to a 64-bit total here.
 * Nothing else may read these words: a diagnostic read of one (xc-reg,
 * asic.reg) takes those counts away from the totals.
 *
 * A 32-bit frame counter at line rate (1.49 Mframes/s) wraps in 48 minutes;
 * the main loop reads every block once a second.
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "xcat.h"

#define MIB_WORDS 32
#define MAXPORT   64

/* Word indices (byte offset / 4). */
enum {
	RX_OCT_LO = 0x00 / 4, RX_OCT_HI = 0x04 / 4,
	RX_BAD_OCT = 0x08 / 4,
	TX_UNDERRUN_CRC = 0x0c / 4,
	RX_UC = 0x10 / 4, RX_BC = 0x18 / 4, RX_MC = 0x1c / 4,
	TX_OCT_LO = 0x38 / 4, TX_OCT_HI = 0x3c / 4,
	TX_UC = 0x40 / 4, TX_EXCESS_COL = 0x44 / 4,
	TX_MC = 0x48 / 4, TX_BC = 0x4c / 4,
	RX_FIFO_OVERRUN = 0x5c / 4,
	RX_UNDERSIZE = 0x60 / 4, RX_FRAGMENTS = 0x64 / 4, RX_OVERSIZE = 0x68 / 4,
	RX_JABBER = 0x6c / 4, RX_ERROR = 0x70 / 4,
};

static pthread_mutex_t mib_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t total[MAXPORT][MIB_WORDS];	/* by ASIC port */

/* The block's address, or 0 for a port without one here. Ports 26 and 27
 * were measured (see above); 24 and 25 share the same formula by extension,
 * not by measurement -- there is no tap wired to either today to check it
 * against. */
uint32_t xcat_mib_base(int asic)
{
	if (asic >= 0 && asic < 6)
		return 0x04010000u + (uint32_t)asic * 0x80u;
	if (asic >= 6 && asic < 12)
		return 0x04810000u + (uint32_t)(asic - 6) * 0x80u;
	if (asic >= 24 && asic < 28)
		return 0x09300000u + (uint32_t)(asic - 24) * 0x20000u;
	return 0;
}

/* Read one port's block into its totals. Called with mib_lock held. */
static void drain(int asic)
{
	uint32_t base = xcat_mib_base(asic), v, lo = 0;
	int w;

	if (base == 0)
		return;
	for (w = 0; w < MIB_WORDS; w++) {
		if (xcat_reg_read(base + (uint32_t)w * 4u, &v) != 0)
			break;	/* a failed read desyncs the LO/HI read-to-clear
				 * order for the rest of the block; folding in a
				 * guessed zero would corrupt a permanent total,
				 * so leave the rest for next second's drain() */
		if (w == RX_OCT_LO || w == TX_OCT_LO) {
			lo = v;		/* its high half is the next read */
			continue;
		}
		if (w == RX_OCT_HI || w == TX_OCT_HI)
			total[asic][w - 1] += (uint64_t)v << 32 | lo;
		else
			total[asic][w] += v;
	}
}

void xcat_counters_poll(void)
{
	int i;

	pthread_mutex_lock(&mib_lock);
	for (i = 0; i < xcat_nports(); i++) {
		int asic = xcat_port_asic(i);

		if (asic >= 0 && asic < MAXPORT)
			drain(asic);
	}
	pthread_mutex_unlock(&mib_lock);
}

int xcat_counters_supported(void)
{
	int i;

	for (i = 0; i < xcat_nports(); i++)
		if (xcat_mib_base(xcat_port_asic(i)) == 0)
			return 0;
	return xcat_nports() > 0;
}

/* One port's totals, read fresh: what the chip holds now plus all before. */
int xcat_port_counters(int i, struct xcat_counters *c)
{
	int asic = xcat_port_asic(i);
	const uint64_t *t;

	if (asic < 0 || asic >= MAXPORT || xcat_mib_base(asic) == 0)
		return -1;
	pthread_mutex_lock(&mib_lock);
	drain(asic);
	t = total[asic];
	memset(c, 0, sizeof(*c));
	c->rx_packets = t[RX_UC] + t[RX_MC] + t[RX_BC];
	c->tx_packets = t[TX_UC] + t[TX_MC] + t[TX_BC];
	c->rx_bytes = t[RX_OCT_LO];
	c->tx_bytes = t[TX_OCT_LO];
	c->rx_errors = t[RX_UNDERSIZE] + t[RX_FRAGMENTS] + t[RX_OVERSIZE] +
		       t[RX_JABBER] + t[RX_ERROR];
	c->tx_errors = t[TX_UNDERRUN_CRC] + t[TX_EXCESS_COL];
	c->rx_drops = t[RX_FIFO_OVERRUN];
	c->tx_drops = 0;	/* the MAC counts none; egress drops are the bridge's */
	pthread_mutex_unlock(&mib_lock);
	return 0;
}

/* A tap's own statistics, from sysfs: what this port punted to Linux, and
 * what Linux sent back out it. *ok starts true and a caller reading several
 * of these leaves it true only if every one is a real read, so a missing or
 * unreadable file is not mistaken for a legitimate zero. */
static unsigned long long tap_stat(const char *name, const char *stat, int *ok)
{
	char path[128];
	unsigned long long v = 0;
	FILE *f;

	snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/%s", name, stat);
	if ((f = fopen(path, "r")) == NULL) {
		*ok = 0;
		return 0;
	}
	if (fscanf(f, "%llu", &v) != 1) {
		*ok = 0;
		v = 0;
	}
	fclose(f);
	return v;
}

int xcat_port_cpu_counters(int i, FILE *out)
{
	const char *n = xcat_port_name(i);
	unsigned long long rp, rb, tp, tb, rd, te;
	int ok = 1;

	rp = tap_stat(n, "rx_packets", &ok);
	rb = tap_stat(n, "rx_bytes", &ok);
	tp = tap_stat(n, "tx_packets", &ok);
	tb = tap_stat(n, "tx_bytes", &ok);
	rd = tap_stat(n, "rx_dropped", &ok);
	te = tap_stat(n, "tx_errors", &ok);
	if (!ok)
		return -1;
	fprintf(out,
		"{\"ok\":true,\"result\":{"
		"\"ToCPUPackets\":%llu,\"ToCPUBytes\":%llu,"
		"\"FromCPUPackets\":%llu,\"FromCPUBytes\":%llu,"
		"\"ToCPUDrops\":%llu,\"FromCPUErrors\":%llu}}\n",
		rp, rb, tp, tb, rd, te);
	return 0;
}
