/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The segment scheduler's token ring at cold boot, in token-FIFO form.
 *
 * The schedule is ssched.c's ssched_ring[]: 64 tokens, ports interleaved
 * four apart so consecutive slots serve different EPLs, the four internal
 * ports (0-3) among them. Around it:
 *
 *  - the internal ports' tokens carry LOCKED (bit 9): they keep their slot
 *    when idle (ssched_locked());
 *  - NEXT_PORT is not a chain: every port's next is 0 but the internal
 *    ports' and the management port's (78), each of which is its own --
 *    the order lives in the token FIFO, not in NEXT_PORT;
 *  - SLOW_PORT marks the internal ports, which are not 10G MACs; every
 *    front port runs at full rate;
 *  - RX before TX for each register, the replace tokens cleared first and
 *    INIT_COMPLETE last, so neither engine starts on a half-written ring.
 *
 * The chain form (ssched.c NEXT_CHAIN) never circulated on a cold chip
 * ("ring stuck on cold boot"); this is the form the cold boot used to take
 * from a capture.
 */
#include <stdint.h>

#include "regs.h"
#include "ring_own.h"
#include "ssched.h"

#define RX_NEXT_PORT(i)		(0x008040u + (i))
#define TX_NEXT_PORT(i)		(0x008000u + (i))
#define RX_INIT_TOKEN		0x008060u
#define TX_INIT_TOKEN		0x008020u
#define RX_INIT_COMPLETE	0x008061u
#define TX_INIT_COMPLETE	0x008021u
#define RX_REPLACE_TOKEN	0x008062u
#define TX_REPLACE_TOKEN	0x008022u
#define RX_SLOW_PORT(i)		(0x008070u + (i))
#define NEXT_PORT_WORDS		20u	/* 80 ports, a byte each */
#define SLOW_PORT_WORDS		5u	/* 80 ports, 16 per word */
#define TOKEN_LOCKED		(1u << 9)
#define MGMT_PORT		78u

static unsigned add(struct fm_ring_image *r, uint32_t a, uint32_t v)
{
	if (r->n < FM_RING_MAX) {
		r->addr[r->n] = a;
		r->val[r->n] = v;
		r->n++;
	}
	return r->n;
}

static int self_next(unsigned port)
{
	return port <= 3u || port == MGMT_PORT;
}

void fm_ring_own_build(struct fm_ring_image *r)
{
	const unsigned char *ring;
	unsigned n, i, p;

	r->n = 0;
	ring = fm_ssched_ring(&n);
	add(r, RX_REPLACE_TOKEN, 0);
	add(r, TX_REPLACE_TOKEN, 0);
	for (i = 0; i < n; i++) {
		uint32_t t = ring[i] | (ring[i] <= 3u ? TOKEN_LOCKED : 0u);

		add(r, RX_INIT_TOKEN, t);
		add(r, TX_INIT_TOKEN, t);
	}
	for (i = 0; i < NEXT_PORT_WORDS; i++) {
		uint32_t w = 0;

		for (p = 0; p < 4u; p++)
			if (self_next(4u * i + p))
				w |= (uint32_t)(4u * i + p) << (8u * p);
		add(r, RX_NEXT_PORT(i), w);
		add(r, TX_NEXT_PORT(i), w);
	}
	for (i = 0; i < SLOW_PORT_WORDS; i++)
		add(r, RX_SLOW_PORT(i), i == 0 ? 0xfu : 0u);	/* ports 0-3 */
	add(r, RX_INIT_COMPLETE, 1);
	add(r, TX_INIT_COMPLETE, 1);
}
