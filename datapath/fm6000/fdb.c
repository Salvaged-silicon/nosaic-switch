/* SPDX-License-Identifier: Apache-2.0 */
/*
 * l2.fdb on the FM6000: the MAC table, read whole and reported in the
 * contract's terms (switchapi.FDBEntry: MAC, VLAN, Port, Static).
 *
 * An entry (L2L_MAC_TABLE, 4 words): MAC [47:0], FID1 [59:48], FID2
 * [71:60], Prec [73:72], GLORT [95:80], TAG [107:96], DATA [115:108].
 * Precedence 0 is an empty slot, 2 an address L2AR learned (l2ar.c), 3
 * one NOSaic installed (multicast groups, MLAG's synced MACs), which never
 * ages. A port's GLORT is its front-panel number (porttab.c: et<n> has
 * GLORT n), so the port is et<GLORT>; entries whose GLORT is not a port --
 * the multicast groups' flood GLORTs -- and group MACs are not FDB entries
 * and are left out, as the virtual board's bridge leaves them out.
 *
 * Reading the table is safe at any time (it is memfilled at boot, and the
 * pipeline's own writes do not conflict with reads); 262,144 words over the
 * local bus take about a second.
 */
#include <stdlib.h>
#include <string.h>

#include "fdb.h"
#include "pci.h"
#include "portmap.h"

#define MAC_TABLE	0x280000u

int fm_fdb_decode(const uint32_t w[4], struct fm_fdb_ent *e)
{
	uint64_t mac = (uint64_t)w[0] | (uint64_t)(w[1] & 0xffffu) << 32;
	unsigned prec = w[2] >> 8 & 3u, glort = w[2] >> 16 & 0xffffu, i;

	if (prec == 0)
		return 0;
	if (mac >> 40 & 1)			/* a group address */
		return 0;
	if (glort < 1 || glort > FM6000_FRONT_PORTS)
		return 0;
	for (i = 0; i < 6; i++)
		e->mac[i] = (uint8_t)(mac >> (8 * (5 - i)));
	e->vlan = w[1] >> 16 & 0xfffu;
	e->glort = glort;
	e->is_static = prec == 3;
	return 1;
}

int fm_fdb_write(struct fm6000 *d, FILE *out)
{
	char *buf = NULL;
	size_t len = 0;
	FILE *m = open_memstream(&buf, &len);
	uint32_t w[4];
	unsigned i, k, n = 0;
	int rv = FM_OK;

	if (m == NULL)
		return FM_ERR;
	/* built whole first: a read that fails part-way must not leave a
	 * half-written reply on the socket */
	fputs("{\"ok\":true,\"result\":[", m);
	for (i = 0; i < FM_FDB_ENTRIES && rv == FM_OK; i++) {
		struct fm_fdb_ent e;

		for (k = 0; k < 4 && rv == FM_OK; k++)
			rv = fm_rd(d, MAC_TABLE + 4u * i + k, &w[k]);
		if (rv != FM_OK || !fm_fdb_decode(w, &e))
			continue;
		fprintf(m, "%s{\"MAC\":\"%02x:%02x:%02x:%02x:%02x:%02x\",\"VLAN\":%u,\"Port\":\"et%u\",\"Static\":%s}",
			n++ ? "," : "", e.mac[0], e.mac[1], e.mac[2], e.mac[3], e.mac[4], e.mac[5],
			e.vlan, e.glort, e.is_static ? "true" : "false");
	}
	fputs("]}\n", m);
	fclose(m);
	if (rv == FM_OK)
		fwrite(buf, 1, len, out);
	free(buf);
	return rv;
}
