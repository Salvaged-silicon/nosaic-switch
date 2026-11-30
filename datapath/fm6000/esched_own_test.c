/* SPDX-License-Identifier: Apache-2.0 */
/* esched_own.c: which ports, what values, and the order the ring needs. */
#include <stdio.h>
#include <stdint.h>

#include "esched_own.h"
#include "pci.h"

int fm_wr(struct fm6000 *d, uint32_t a, uint32_t v) { (void)d; (void)a; (void)v; return FM_OK; }

int main(void)
{
	static struct fm_esched_image img;
	unsigned i, bad = 0, first_cfg = 0, last_q = 0, cfg2 = 0, q = 0;

	if (fm_esched_own_build(&img) != 0) {
		printf("esched_own: image overflow\n");
		return 1;
	}
	for (i = 0; i < img.n; i++) {
		uint32_t a = img.addr[i], v = img.val[i];

		if (a < 0x002000u || a >= 0x004000u) {
			printf("FAIL %06x is outside the scheduler\n", a);
			bad++;
		}
		if (a >= 0x003000u && a < 0x003800u) {
			q++;
			last_q = i;
			if (v != 0) {
				printf("FAIL DRR_Q %06x = %u: no DRR anywhere\n", a, v);
				bad++;
			}
		} else if (first_cfg == 0 && a < 0x003000u) {
			first_cfg = i;
		}
		if (a >= 0x002080u && a < 0x0020ccu) {
			cfg2++;
			if (v != 0x00ffffffu) {
				printf("FAIL CFG_2 %06x = %08x: every class strict and enabled\n", a, v);
				bad++;
			}
		}
		if (a == 0x003801u || a == 0x003803u) {
			if (v >> 24 != 20) {
				printf("FAIL internal port %u lost its IFG penalty\n", a - 0x003800u);
				bad++;
			}
		}
	}
	if (last_q > first_cfg) {
		printf("FAIL a CFG register before the last DRR quantum\n");
		bad++;
	}
	/* the CPU and 52 front ports */
	if (cfg2 != 53 || q != 53 * 12) {
		printf("FAIL %u CFG_2 and %u quanta, want 53 and %u\n", cfg2, q, 53 * 12);
		bad++;
	}
	if (bad)
		return 1;
	printf("esched_own: %u writes; 53 ports strict priority on all 12 classes, no DRR, quanta first -- ok\n", img.n);
	return 0;
}
