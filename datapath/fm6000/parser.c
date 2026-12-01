/* SPDX-License-Identifier: Apache-2.0 */
/*
 * PARSER_INIT_FIELDS -- the parser's per-port seed.
 *
 * One register at 0x108200, shaped [2 entries] x [76 ports], two words per
 * entry, so a word is at
 *
 *     0x108200 + port * 4 + entry * 2 + word
 *
 * Entry 0 is the live one. Its 64 bits are the port's source GLORT in
 * [63:48], configured flags in [47:16], and 0x100 | GLORT in [15:0]. Entry 1
 * is unused and is zero on every port.
 *
 * Entry 0 carries the port's GLORT -- its logical port number, which is its
 * panel number for a front-panel port and 53 or 54 for the two internal
 * ones. See portmap.h for why that assignment is ours rather than borrowed.
 * The layout is
 *
 *     word 0   flags << 16 | 0x100 | glort     (0x100|glort is zero on an
 *                                               internal port)
 *     word 1   glort << 16 | 1
 *
 * with flags 0x0001 on a port that has not come up. A chip that is
 * forwarding carries something else there on a port whose link is up, which
 * is link state rather than seed, so it is not written here.
 *
 * A port that carries no traffic is given zero, and so is the unused second
 * entry of every port. That is not tidiness: it guarantees no port which is
 * not forwarding, and no second entry anywhere, holds a stale seed the
 * parser would act on.
 *
 * PROVENANCE. Ported from EdgeNOS's fm6000_parserfields.c -- our own prior
 * work on this chassis -- and relicensed. The address set is regenerated from
 * the geometry above and this board's port map.
 */
#include <stdio.h>

#include "parser.h"
#include "pci.h"
#include "portmap.h"
#include "regs.h"

#define PARSER_INIT_FIELDS	0x108200u
#define PARSER_PORT_STRIDE	4u
#define PARSER_ENTRY_STRIDE	2u
#define PARSER_PORTS		76u

static int parser_carries_traffic(unsigned port)
{
	unsigned i;

	if (port == FM6000_ALTA_HOST || port == FM6000_ALTA_CPU ||
	    port == FM6000_ALTA_INTERNAL)
		return 1;
	for (i = 1; i <= FM6000_FRONT_PORTS; i++)
		if (fm6000_alta_of[i] == port)
			return 1;
	return 0;
}

/*
 * The port's default VLAN, in [31:16] of word 0. This was read as a
 * "link down" flag for a long time and cleared on link-up -- which set the
 * port's default VLAN to 0, an empty VLAN. A forwarding chip holds 1 here on
 * every port that is not routed, internal ports included (0x00010000 on
 * ports 1 and 3); a routed port holds its own VLAN, which fm_routed_port()
 * writes. [hardware read-back, 2026-11-29]
 */
#define PARSER_DEFAULT_VLAN	0x0001u

static int write_entry(struct fm6000 *d, unsigned port, unsigned entry,
		       uint32_t w0, uint32_t w1, unsigned *n)
{
	uint32_t base = PARSER_INIT_FIELDS + port * PARSER_PORT_STRIDE +
			entry * PARSER_ENTRY_STRIDE;
	int rv;

	if ((rv = fm_wr(d, base, w0)) != FM_OK) {
		fprintf(stderr, "parser: port %u entry %u wr w0 addr 0x%06x failed (%d) alive=%d\n",
			port, entry, base, rv, fm_alive(d));
		return rv;
	}
	if ((rv = fm_wr(d, base + 1, w1)) != FM_OK) {
		fprintf(stderr, "parser: port %u entry %u wr w1 addr 0x%06x failed (%d) alive=%d\n",
			port, entry, base + 1, rv, fm_alive(d));
		return rv;
	}
	(*n) += 2;
	return FM_OK;
}

int fm_parser_fields_init(struct fm6000 *d, unsigned *written)
{
	unsigned port, n = 0;
	int rv;

	if (written != NULL)
		*written = 0;

	/*
	 * Write both entries for each port together so that the four addresses
	 * of each port's ECC cluster (port*4 + 0..3) are written in a single
	 * sequential burst. Writing entry 0 for all ports then entry 1 for all
	 * ports interleaves addresses across clusters, which forces the hardware
	 * to flush incomplete clusters with an ECC read-modify-write. Parser
	 * SRAM ECC is not initialised by BIST, so that RMW read hits invalid
	 * ECC and causes a hard chip fault. The sequential per-port order
	 * matches the step-10 fill and avoids any mid-cluster RMW read.
	 */
	for (port = 0; port < PARSER_PORTS; port++) {
		uint32_t w0 = 0, w1 = 0;

		if (parser_carries_traffic(port)) {
			unsigned glort = fm6000_glort_of(port);
			unsigned front = port != FM6000_ALTA_HOST &&
					 port != FM6000_ALTA_CPU &&
					 port != FM6000_ALTA_INTERNAL;

			/* Every port in VLAN 1; only front-panel ports carry
			 * 0x100 | GLORT in the low half. */
			w0 = PARSER_DEFAULT_VLAN << 16;
			if (front)
				w0 |= 0x100u | glort;
			w1 = ((uint32_t)glort << 16) | 1u;
		}
		if ((rv = write_entry(d, port, 0, w0, w1, &n)) != FM_OK)
			return rv;
		/* Entry 1 is unused on every port. Write it immediately after
		 * entry 0 to complete the port's 4-word ECC cluster. */
		if ((rv = write_entry(d, port, 1, 0, 0, &n)) != FM_OK)
			return rv;
	}

	/*
	 * Flush the LBUS posted-write queue and confirm the chip is alive.
	 * Read from PIN_STRAP (not parser SRAM, which like SAF may be
	 * write-only from the management path, or may stall on reads before
	 * the chip has finished processing ECC for the writes above).
	 */
	{
		uint32_t flush = 0;

		if ((rv = fm_rd(d, 0x000000u, &flush)) != FM_OK)
			return rv;
	}

	if (written != NULL)
		*written = n;
	return fm_alive(d) ? FM_OK : FM_EOFFBUS;
}

/*
 * Update the parser seed after a front-panel port's SerDes comes up.
 *
 * Rewrites word 0 with the default VLAN kept (see PARSER_DEFAULT_VLAN: this
 * used to clear it, believing it a link-down flag) and the port's GLORT.
 *
 * Only entry 0 (the live seed) is updated; entry 1 stays zero.
 * ECC is valid from the full init, so a single-entry update is safe.
 */
int fm_parser_port_link_up(struct fm6000 *d, unsigned fp_port)
{
	unsigned alta, glort;
	unsigned n = 0;

	if (fp_port < 1 || fp_port > FM6000_FRONT_PORTS)
		return FM_ERR;

	alta  = fm6000_alta_of[fp_port];
	glort = fm6000_glort_of(alta);

	return write_entry(d, alta, 0,
			   (PARSER_DEFAULT_VLAN << 16) | 0x100u | glort,
			   ((uint32_t)glort << 16) | 1u,
			   &n);
}
