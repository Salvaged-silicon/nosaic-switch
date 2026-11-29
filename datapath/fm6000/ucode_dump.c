/* SPDX-License-Identifier: Apache-2.0 */
/* Print the generated parser program, one entry per line, for inspection and
 * for comparing it with another program in a simulator:
 *   slice entry cam0 cam1 cam2 cam3 ram0 ram1 ram2 ram3
 * followed by "init <kind> <state>" lines. */
#include <stdio.h>
#include "pci.h"
#include "ucode.h"

/* This tool only builds and prints; nothing here touches a chip. */
int fm_wr(struct fm6000 *d, uint32_t word, uint32_t val)
{
	(void)d; (void)word; (void)val;
	return FM_ERR;
}

int main(void)
{
	static struct fm_ucode u;
	unsigned s, e, k;

	if (fm_ucode_build(&u) != 0) {
		fprintf(stderr, "ucode: a slice ran out of entries\n");
		return 1;
	}
	for (s = 0; s < FM_UCODE_SLICES; s++)
		for (e = 0; e < u.used[s]; e++) {
			printf("%u %u", s, e);
			for (k = 0; k < 4; k++)
				printf(" %08x", u.cam[s][e][k]);
			for (k = 0; k < 4; k++)
				printf(" %08x", u.ram[s][e][k]);
			printf("\n");
		}
	for (k = 0; k <= FM_UCODE_PORT_UNUSED; k++)
		printf("init %u %08x\n", k, fm_ucode_init_state((enum fm_ucode_port)k));
	for (s = 0; s < FM_UCODE_SLICES; s++)
		fprintf(stderr, "slice %2u: %3u entries\n", s, u.used[s]);
	return 0;
}
