/* SPDX-License-Identifier: Apache-2.0 */
/* Print the generated L2AR program as "address value" lines, for the
 * board's tools/l2ar/l2arsim.py. Optional argument: the learning ports, as
 * three hex words. */
#include <stdio.h>
#include <stdlib.h>
#include "l2ar.h"
#include "pci.h"

int fm_wr(struct fm6000 *d, uint32_t word, uint32_t val)
{
	(void)d;
	printf("%06x %08x\n", word, val);
	return FM_OK;
}

int main(int argc, char **argv)
{
	static struct fm_l2ar_image img;
	uint32_t ports[3] = { 0, 0, 0 };
	int i;

	for (i = 0; i < 3 && i + 1 < argc; i++)
		ports[i] = (uint32_t)strtoul(argv[i + 1], NULL, 16);
	if (fm_l2ar_build(&img, ports) != 0) {
		fprintf(stderr, "l2ar: image overflow (%u writes)\n", img.n);
		return 1;
	}
	fm_l2ar_load(NULL, &img, NULL);
	fprintf(stderr, "l2ar: %u writes\n", img.n);
	return 0;
}
