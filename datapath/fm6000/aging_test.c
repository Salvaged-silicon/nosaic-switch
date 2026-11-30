/* SPDX-License-Identifier: Apache-2.0 */
/*
 * aging.c: one sweep over sample MAC entries, applying the image's rules the
 * way the datasheet (5.11.9) says the sweeper does -- every rule matched
 * against the entry as read, applied in order -- and the sweep periods.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "aging.h"
#include "pci.h"

int fm_wr(struct fm6000 *d, uint32_t a, uint32_t v) { (void)d; (void)a; (void)v; return FM_OK; }

static struct fm_aging_image img;

static uint32_t at(uint32_t a)
{
	uint32_t v = 0;
	unsigned i;

	for (i = 0; i < img.n; i++)
		if (img.addr[i] == a)
			v = img.val[i];
	return v;
}

/* a MAC entry: the fields the sweeper reads and writes */
struct ent {
	uint64_t mac;
	unsigned prec, tag, data, glort;
};

static void key_of(const struct ent *e, uint64_t k[2])
{
	k[0] = e->mac & 0xffffffffffffull;		/* FIDs 0 here */
	/* the sweeper key's Prec bits are swapped (aging.c, measured) */
	k[1] = (uint64_t)((e->prec >> 1 & 1) | (e->prec & 1) << 1) << (72 - 64) | (uint64_t)e->tag << (96 - 64) |
	       (uint64_t)e->data << (108 - 64);
}

static int matches(unsigned r, const uint64_t k[2])
{
	unsigned h;

	for (h = 0; h < 2; h++) {
		uint32_t b = 0x00d080u + 8u * r + 4u * h;
		uint64_t inv = at(b) | (uint64_t)at(b + 1) << 32, key = at(b + 2) | (uint64_t)at(b + 3) << 32;

		if ((k[h] & ~key) != 0 || (~k[h] & ~inv) != 0)
			return 0;
	}
	return 1;
}

static void transform(unsigned r, struct ent *e)
{
	uint32_t b = 0x00d100u + 4u * r;
	uint64_t lo = at(b) | (uint64_t)at(b + 1) << 32;
	uint32_t hi = at(b + 2);
	unsigned vg = lo & 0xffff, vd = lo >> 16 & 0xff, vt = lo >> 24 & 0xfff, vp = lo >> 36 & 3;
	unsigned mg = lo >> 38 & 0xffff, md = lo >> 54 & 0xff;
	unsigned mt = (unsigned)(lo >> 62 & 3) | (hi & 0x3ff) << 2, mp = hi >> 10 & 3;

	e->glort = (e->glort & mg) | vg;
	e->data = (e->data & md) | vd;
	e->tag = (e->tag & mt) | vt;
	e->prec = (e->prec & mp) | vp;
}

static struct ent sweep(struct ent e)
{
	uint64_t k[2];
	struct ent x = e;
	unsigned r;

	key_of(&e, k);
	for (r = 0; r < 16; r++)
		if (matches(r, k))
			transform(r, &x);
	return x;
}

int main(void)
{
	static const struct {
		const char *name;
		struct ent in, want;
	} c[] = {
		{ "learned, unseen: forgotten", { 0x02aa00000001ull, 2, 0x000, 0, 0x0001 }, { 0x02aa00000001ull, 0, 0x000, 0, 0x0001 } },
		{ "learned, seen: marked unseen", { 0x02aa00000002ull, 2, 0x001, 0, 0x0002 }, { 0x02aa00000002ull, 2, 0x000, 0, 0x0002 } },
		{ "learned, seen, other tag bits kept", { 0x02aa00000003ull, 2, 0xa51, 7, 0x0003 }, { 0x02aa00000003ull, 2, 0xa50, 7, 0x0003 } },
		{ "static (prec 3): never ages", { 0x333300000005ull, 3, 0x001, 0, 0x3006 }, { 0x333300000005ull, 3, 0x001, 0, 0x3006 } },
		{ "static, unseen: never ages", { 0x333300000006ull, 3, 0x000, 0, 0x3006 }, { 0x333300000006ull, 3, 0x000, 0, 0x3006 } },
		{ "an empty slot stays empty", { 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0 } },
	};
	unsigned i, bad = 0;

	if (fm_aging_build(&img, 300) != 0) {
		printf("aging: image overflow\n");
		return 1;
	}
	for (i = 0; i < sizeof c / sizeof c[0]; i++) {
		struct ent g = sweep(c[i].in);

		if (memcmp(&g, &c[i].want, sizeof g) != 0) {
			printf("FAIL %s: prec %u tag %#x data %u glort %#x\n", c[i].name, g.prec, g.tag, g.data, g.glort);
			bad++;
		}
	}
	/* two sweeps without a frame forget a seen entry */
	{
		struct ent e = { 0x02aa00000009ull, 2, 0x001, 0, 9 };

		e = sweep(sweep(e));
		if (e.prec != 0) {
			printf("FAIL a seen entry survives two sweeps\n");
			bad++;
		}
	}
	if (at(0x01c048u) != fm_aging_period(300) || at(0x00d001u) != 1 || at(0x00d003u) != 0) {
		printf("FAIL timer 0 enabled at the 300 s period, timer 1 off\n");
		bad++;
	}
	if (img.addr[0] != 0x01c048u || img.val[0] != 0) {
		printf("FAIL the timer is not stopped before its rules change\n");
		bad++;
	}
	if (fm_aging_period(300) != 215148u || fm_aging_period(0) != 0 || fm_aging_period(1000000) != 717163085u) {
		printf("FAIL periods %u %u %u\n", fm_aging_period(300), fm_aging_period(0), fm_aging_period(1000000));
		bad++;
	}
	if (fm_aging_build(&img, 0) != 0 || at(0x00d001u) != 0 || at(0x01c048u) != 0) {
		printf("FAIL 0 (never) does not stop the sweeper\n");
		bad++;
	}
	if (bad)
		return 1;
	printf("aging: one pass every aging/2 (300 s: period %u); unseen learned entries forgotten, "
	       "seen ones marked unseen, static ones never -- ok\n", fm_aging_period(300));
	return 0;
}
