/* SPDX-License-Identifier: Apache-2.0 */
/*
 * mtu.c: MTU classes -- reuse, reclaim after a pass, and the fallbacks when
 * more than four MTUs are in use: never a class whose MTU is above the
 * port's (a frame would leave longer than the port's MTU).
 */
#include <pthread.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "l3ar.h"
#include "mtu.h"
#include "pci.h"
#include "serdes.h"

pthread_mutex_t fm_cfg_lock = PTHREAD_MUTEX_INITIALIZER;
int fm_pipeline_nosaic = 1;

static uint32_t hw_y[FM_MTU_CLASSES][2];	/* the operand constants written */

int fm_wr(struct fm6000 *d, uint32_t a, uint32_t v)
{
	unsigned c, v6;

	(void)d;
	for (c = 0; c < FM_MTU_CLASSES; c++)
		for (v6 = 0; v6 < 2; v6++)
			if (a == 0x12000u + 4u * fm_l3ar_mtu_profile(c, v6) + 1u)
				hw_y[c][v6] = v >> 16;
	return FM_OK;
}
int fm_rd(struct fm6000 *d, uint32_t a, uint32_t *v) { (void)d; (void)a; *v = 0; return FM_OK; }
const struct fm_port *fm_port_lookup(int port) { (void)port; return NULL; }

/* l3ar.c's encoding, as far as this test needs it */
unsigned fm_l3ar_mtu_profile(unsigned cls, unsigned v6) { return 1u + 2u * cls + (v6 ? 1u : 0u); }
void fm_l3ar_mtu_words(unsigned cls, unsigned v6, unsigned mtu, uint32_t *addr, uint32_t w[4])
{
	*addr = 0x12000u + 4u * fm_l3ar_mtu_profile(cls, v6);
	memset(w, 0, 16);
	w[1] = (uint32_t)(v6 ? mtu - 40u : mtu) << 16;
}

static int fails;

/* one FIB pass asking for these MTUs; each must get a class whose MTU,
 * as the hardware holds it, is no more than its own */
static void pass(const char *what, const unsigned *mtu, unsigned n, unsigned *cls)
{
	unsigned i;

	fm_mtu_begin();
	for (i = 0; i < n; i++) {
		unsigned c = fm_mtu_class(NULL, mtu[i]);

		if (cls)
			cls[i] = c;
		if (c >= FM_MTU_CLASSES || hw_y[c][0] > mtu[i] || hw_y[c][1] + 40u > mtu[i]) {
			printf("FAIL %s: MTU %u got class %u (hardware %u)\n", what, mtu[i], c,
			       c < FM_MTU_CLASSES ? hw_y[c][0] : 0);
			fails++;
		}
	}
}

int main(void)
{
	unsigned a[] = { 1500, 9000 }, c[8], c2[8];
	unsigned five[] = { 1500, 9000, 1400, 1450, 1480 };
	unsigned small[] = { 1500, 9000, 1400, 1450, 1300 };
	unsigned k;

	pass("two", a, 2, c);
	pass("two again", a, 2, c2);
	if (c[0] != c2[0] || c[1] != c2[1] || c[0] == c[1]) {
		printf("FAIL: the same MTUs moved classes (%u %u -> %u %u)\n", c[0], c[1], c2[0], c2[1]);
		fails++;
	}
	/* one port's MTU changed five times: old classes come back */
	for (k = 0; k < 5; k++) {
		unsigned m[] = { 9000, 1400 + 10 * k };

		pass("changing", m, 2, c);
		pass("changing, settled", m, 2, c2);
		if (hw_y[c2[1]][0] != m[1]) {
			printf("FAIL: MTU %u not given its own class (class %u holds %u)\n", m[1], c2[1], hw_y[c2[1]][0]);
			fails++;
		}
	}
	/* five at once: 1480 shares 1450's; 1300 is below all and lowers one */
	pass("five", five, 5, c);
	if (c[4] != c[3]) {
		printf("FAIL: 1480 should share 1450's class (%u vs %u)\n", c[4], c[3]);
		fails++;
	}
	pass("five, settled", five, 5, NULL);
	pass("below all", small, 5, NULL);
	pass("below all, settled", small, 5, NULL);
	printf("mtu: %s\n", fails ? "FAILED" : "ok");
	return fails != 0;
}
