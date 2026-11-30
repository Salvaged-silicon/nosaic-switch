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
int fm_glob_own_init(struct fm6000 *d, unsigned *w) { (void)d; *w = 0; return FM_OK; }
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
int fm_wr(struct fm6000 *d, uint32_t a, uint32_t v) { (void)d; (void)a; (void)v; return FM_OK; }
struct fm_mod;
int fm_pipeline_nosaic;
struct fm_l3ar_image;
struct fm_l2ar_image;
int fm_l3ar_build(struct fm_l3ar_image *i) { (void)i; return 0; }
int fm_l3ar_load(struct fm6000 *d, const struct fm_l3ar_image *i, unsigned *w) { (void)d; (void)i; *w = 0; return FM_OK; }
int fm_l2ar_build(struct fm_l2ar_image *i, const uint32_t p[3]) { (void)i; (void)p; return 0; }
int fm_l2ar_load(struct fm6000 *d, const struct fm_l2ar_image *i, unsigned *w) { (void)d; (void)i; *w = 0; return FM_OK; }
int fm_router_mac(struct fm6000 *d, uint8_t mac[6]) { (void)d; (void)mac; return FM_OK; }
int fm_mod_build(struct fm_mod *m, const uint8_t mac[6]) { (void)m; (void)mac; return 0; }
int fm_mod_load(struct fm6000 *d, const struct fm_mod *m, unsigned *w) { (void)d; (void)m; *w = 0; return FM_OK; }
struct fm_ucode;
int fm_ucode_build(struct fm_ucode *u) { (void)u; return 0; }
int fm_ucode_load(struct fm6000 *d, const struct fm_ucode *u, unsigned *w) { (void)d; (void)u; *w = 0; return FM_OK; }

struct fm_ffu_image;
int fm_ffu_own_build(struct fm_ffu_image *i) { (void)i; return 0; }
int fm_ffu_own_load(struct fm6000 *d, const struct fm_ffu_image *i, unsigned *w) { (void)d; (void)i; *w = 0; return FM_OK; }

int fm_aging_set(struct fm6000 *d, int s, unsigned *w) { (void)d; (void)s; *w = 0; return FM_OK; }
int fm_aging_get(void) { return 300; }

struct fm_esched_image;
int fm_esched_own_build(struct fm_esched_image *i) { (void)i; return 0; }
int fm_esched_own_load(struct fm6000 *d, const struct fm_esched_image *i, unsigned *w) { (void)d; (void)i; *w = 0; return FM_OK; }

int fm_qos_own_init(struct fm6000 *d, unsigned *w) { (void)d; *w = 0; return FM_OK; }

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
	/* Our own pipeline's ranges: sorted, disjoint, clear of the ranges
	 * always owned (inert.c's L2AR set 7 among them), and owned exactly
	 * when the mode is on. */
	{
		unsigned np = fm_replay_npipeline(), j;
		uint32_t a, b, pb = 0;

		for (i = 0; i < np; i++) {
			fm_replay_pipeline_range(i, &a, &b);
			if (b <= a || (i > 0 && a < pb)) {
				printf("FAIL: pipeline range %u [%06x,%06x) empty or out of order\n", i, a, b);
				bad++;
			}
			pb = b;
			for (j = 0; j < n; j++) {
				fm_replay_range(j, &lo, &hi, &by);
				if (a < hi && lo < b) {
					printf("FAIL: pipeline range [%06x,%06x) overlaps %s's [%06x,%06x)\n",
					       a, b, by, lo, hi);
					bad++;
				}
			}
			fm_pipeline_nosaic = 0;
			if (fm_replay_owned(a)) {
				printf("FAIL: %06x owned with the mode off\n", a);
				bad++;
			}
			fm_pipeline_nosaic = 1;
			if (!fm_replay_owned(a) || !fm_replay_owned(b - 1)) {
				printf("FAIL: [%06x,%06x) not owned with the mode on\n", a, b);
				bad++;
			}
			fm_pipeline_nosaic = 0;
		}
	}
	if (bad) {
		printf("replay: %u checks failed\n", bad);
		return 1;
	}
	printf("replay: %u owned ranges, sorted and disjoint; %u more with our own pipeline -- ok\n",
	       n, fm_replay_npipeline());
	return 0;
}
