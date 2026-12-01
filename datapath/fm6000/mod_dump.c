/* SPDX-License-Identifier: Apache-2.0 */
/* Print the generated egress modify program as "address value" lines -- a
 * register image, for inspection and for comparing it with another program
 * in a simulator (the board's tools/l2ar/modsim.py). Takes the router MAC as
 * 12 hex digits. */
#include <stdio.h>
#include <stdlib.h>
#include "mod.h"
#include "pci.h"

static unsigned long n;
int fm_wr(struct fm6000 *d, uint32_t word, uint32_t val)
{
	(void)d;
	printf("%06x %08x\n", word, val);
	n++;
	return FM_OK;
}

int main(int argc, char **argv)
{
	static struct fm_mod m;
	uint8_t mac[6] = { 0x02, 0, 0, 0, 0, 1 };
	unsigned i, s;

	if (argc > 1)
		for (i = 0; i < 6; i++)
			sscanf(argv[1] + 2 * i, "%2hhx", &mac[i]);
	if (fm_mod_build(&m, mac) != 0) {
		fprintf(stderr, "mod: a slice ran out of entries\n");
		return 1;
	}
	fm_mod_load(NULL, &m, NULL);
	for (s = 0; s < FM_MOD_SLICES; s++)
		if (m.used[s])
			fprintf(stderr, "slice %2u: %2u entries\n", s, m.used[s]);
	return 0;
}
