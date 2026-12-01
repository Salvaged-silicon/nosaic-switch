/* SPDX-License-Identifier: Apache-2.0 */
/* Print the generated L3AR program as "address value" lines, for the
 * board's tools/l2ar/l3arsim.py. */
#include <stdio.h>
#include "l3ar.h"
#include "pci.h"

int fm_wr(struct fm6000 *d, uint32_t word, uint32_t val)
{
	(void)d;
	printf("%06x %08x\n", word, val);
	return FM_OK;
}

int main(void)
{
	static struct fm_l3ar_image img;

	if (fm_l3ar_build(&img) != 0) {
		fprintf(stderr, "l3ar: image overflow (%u writes)\n", img.n);
		return 1;
	}
	fm_l3ar_load(NULL, &img, NULL);
	fprintf(stderr, "l3ar: %u writes\n", img.n);
	return 0;
}
