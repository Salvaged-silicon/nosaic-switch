/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The owned-range table: sorted, disjoint, non-empty -- fm_replay_owned's
 * early-out relies on the order -- and the lookup agrees with a linear scan.
 */
#include <stdio.h>
#include <stdint.h>

#include "pci.h"
#include "replay.h"

/* The generators are not under test here; only the table is. */
int fm_saf_init(struct fm6000 *d, unsigned *w) { (void)d; *w = 0; return FM_OK; }
int fm_lbs_init(struct fm6000 *d, unsigned *w) { (void)d; *w = 0; return FM_OK; }
int fm_cmrest_init(struct fm6000 *d, unsigned *w) { (void)d; *w = 0; return FM_OK; }
struct fm_cmwm_report;
int fm_cmwm_init(struct fm6000 *d, struct fm_cmwm_report *r) { (void)d; (void)r; return FM_OK; }
int fm_parser_fields_init(struct fm6000 *d, unsigned *w) { (void)d; *w = 0; return FM_OK; }
int fm_vidtab_init(struct fm6000 *d, unsigned *w) { (void)d; *w = 0; return FM_OK; }
int fm_tables_init(struct fm6000 *d, unsigned *w) { (void)d; *w = 0; return FM_OK; }
int fm_fib_init(struct fm6000 *d, unsigned *w) { (void)d; *w = 0; return FM_OK; }
int fm_porttab_init(struct fm6000 *d, unsigned *w) { (void)d; *w = 0; return FM_OK; }
int fm_board_router_mac(const char *p, uint8_t m[6]) { (void)p; (void)m; return 0; }
int fm_mapper_init(struct fm6000 *d, const uint8_t m[6], unsigned *w) { (void)d; (void)m; *w = 0; return FM_OK; }
int fm_dmask_init(struct fm6000 *d, unsigned *w) { (void)d; *w = 0; return FM_OK; }
int fm_inert_init(struct fm6000 *d, unsigned *w) { (void)d; *w = 0; return FM_OK; }
struct fm_mod;
int fm_router_mac(struct fm6000 *d, uint8_t mac[6]) { (void)d; (void)mac; return FM_OK; }
int fm_mod_build(struct fm_mod *m, const uint8_t mac[6]) { (void)m; (void)mac; return 0; }
int fm_mod_load(struct fm6000 *d, const struct fm_mod *m, unsigned *w) { (void)d; (void)m; *w = 0; return FM_OK; }
struct fm_ucode;
int fm_ucode_build(struct fm_ucode *u) { (void)u; return 0; }
int fm_ucode_load(struct fm6000 *d, const struct fm_ucode *u, unsigned *w) { (void)d; (void)u; *w = 0; return FM_OK; }

#include "replay.c"

int main(void)
{
	unsigned i, n = fm_replay_nowned(), bad = 0;
	uint32_t lo, hi, plo = 0, phi = 0, w;
	const char *by;

	for (i = 0; i < n; i++) {
		fm_replay_range(i, &lo, &hi, &by);
		if (hi <= lo || (i > 0 && lo < phi)) {
			printf("FAIL: range %u [%06x,%06x) by %s is empty or out of order\n", i, lo, hi, by);
			bad++;
		}
		plo = lo;
		phi = hi;
	}
	(void)plo;
	for (w = 0; w < 0x400000u; w++) {
		int lin = 0;

		for (i = 0; i < n; i++) {
			fm_replay_range(i, &lo, &hi, &by);
			if (w >= lo && w < hi)
				lin = 1;
		}
		if (lin != fm_replay_owned(w)) {
			printf("FAIL: %06x owned=%d, linear scan says %d\n", w, fm_replay_owned(w), lin);
			if (++bad > 5)
				break;
		}
	}
	if (bad) {
		printf("replay: %u checks failed\n", bad);
		return 1;
	}
	printf("replay: %u owned ranges, sorted and disjoint -- ok\n", n);
	return 0;
}
