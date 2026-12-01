/* SPDX-License-Identifier: Apache-2.0 */
/* fdb.c: MAC table entries, as the live table holds them, decoded for l2.fdb. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "fdb.h"
#include "pci.h"

int fm_rd(struct fm6000 *d, uint32_t a, uint32_t *v) { (void)d; (void)a; *v = 0; return FM_OK; }

/* the four words of an entry: MAC, FID1, FID2, Prec, GLORT, TAG */
static void entry(uint32_t w[4], uint64_t mac, unsigned fid, unsigned prec, unsigned glort, unsigned tag)
{
	w[0] = (uint32_t)mac;
	w[1] = (uint32_t)(mac >> 32 & 0xffff) | (fid & 0xfffu) << 16 | (fid & 0xfu) << 28;
	w[2] = (fid >> 4 & 0xffu) | (prec & 3u) << 8 | (glort & 0xffffu) << 16;
	w[3] = tag & 0xfffu;
}

int main(void)
{
	static const struct {
		const char *name;
		uint64_t mac;
		unsigned fid, prec, glort;
		int want;
		int is_static;
	} c[] = {
		{ "learned on et2", 0x02dddddd0014ull, 100, 2, 2, 1, 0 },
		{ "learned on et1", 0x02eeeeee0014ull, 100, 2, 1, 1, 0 },
		{ "installed (prec 3)", 0x02aa00000001ull, 200, 3, 3, 1, 1 },
		{ "an empty slot", 0x02dddddd0015ull, 100, 0, 2, 0, 0 },
		{ "a multicast group", 0x333300000005ull, 1006, 3, 0x3006, 0, 0 },
		{ "a GLORT that is no port", 0x02dddddd0016ull, 100, 2, 0xffff, 0, 0 },
		{ "GLORT 0", 0x02dddddd0017ull, 100, 2, 0, 0, 0 },
	};
	unsigned i, bad = 0;

	for (i = 0; i < sizeof c / sizeof c[0]; i++) {
		uint32_t w[4];
		struct fm_fdb_ent e;
		int got;

		entry(w, c[i].mac, c[i].fid, c[i].prec, c[i].glort, 1);
		memset(&e, 0, sizeof e);
		got = fm_fdb_decode(w, &e);
		if (got != c[i].want) {
			printf("FAIL %s: reported %d want %d\n", c[i].name, got, c[i].want);
			bad++;
			continue;
		}
		if (got) {
			uint64_t m = 0;
			unsigned k;

			for (k = 0; k < 6; k++)
				m = m << 8 | e.mac[k];
			if (m != c[i].mac || e.vlan != c[i].fid || e.glort != c[i].glort || e.is_static != c[i].is_static) {
				printf("FAIL %s: %012llx vlan %u glort %u static %d\n", c[i].name,
				       (unsigned long long)m, e.vlan, e.glort, e.is_static);
				bad++;
			}
		}
	}
	{
		/* the whole walk over an all-zero table: an empty, valid reply */
		char buf[64] = { 0 };
		FILE *f = fmemopen(buf, sizeof buf, "w");

		if (fm_fdb_write(NULL, f) != FM_OK) {
			printf("FAIL an empty table\n");
			bad++;
		}
		fclose(f);
		if (strcmp(buf, "{\"ok\":true,\"result\":[]}\n") != 0) {
			printf("FAIL an empty table: %s\n", buf);
			bad++;
		}
	}
	if (bad)
		return 1;
	printf("fdb: learned and installed unicast reported with VLAN and port, empty slots, groups and non-port GLORTs not -- ok\n");
	return 0;
}
