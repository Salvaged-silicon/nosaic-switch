/* SPDX-License-Identifier: Apache-2.0 */
/*
 * ffu_own.c: which frames each FIB lookup's scenario CAM admits, and the
 * configuration words the admitted scenario selects.
 */
#include <stdio.h>
#include <stdint.h>

#include "ffu_own.h"
#include "pci.h"

int fm_wr(struct fm6000 *d, uint32_t a, uint32_t v) { (void)d; (void)a; (void)v; return FM_OK; }

static struct fm_ffu_image img;

static int get(uint32_t a, uint32_t *v)
{
	unsigned i;
	int found = 0;

	for (i = 0; i < img.n; i++)
		if (img.addr[i] == a) {
			*v = img.val[i];
			found = 1;	/* the last write wins */
		}
	return found;
}

static uint32_t at(uint32_t a)
{
	uint32_t v = 0xdeadbeef;

	(void)get(a, &v);
	return v;
}

/* the scenario key of a frame, Table 5-12: only SCENARIO_FLAGS matter here */
static uint32_t skey(int ip, int v6, int mc, int front, int rmac, int vlan)
{
	uint32_t f[64] = { 0 }, k = 0, w[4];
	unsigned i;

	f[8] = ip; f[9] = v6; f[13] = mc; f[40] = front; f[42] = rmac; f[43] = vlan;
	for (i = 0; i < 4; i++)
		w[i] = at(0x123e00u + i);
	for (i = 0; i < 16; i++)
		k |= f[(w[i / 4] >> (8 * (i % 4))) & 0x3f] << i;
	return k | 0xab0000u;		/* SRC_PORT_ID3 and the rest: must not matter */
}

/* the scenario a slice's CAM gives, highest index; -1 none */
static int scenario(uint32_t cam_base, uint32_t key)
{
	int sc, hit = -1;

	for (sc = 0; sc < 32; sc++) {
		uint32_t inv = at(cam_base + 2u * (uint32_t)sc), k = at(cam_base + 2u * (uint32_t)sc + 1);

		if ((key & ~k) == 0 && (~key & ~inv) == 0)
			hit = sc;
	}
	return hit;
}

#define V6_CAM(s)	(0x381800u + 0x4000u * (s))
#define BST_CAM(b)	(0x30c000u + 0x10000u * (b))

int main(void)
{
	static const struct {
		const char *name;
		int ip, v6, mc, front, rmac, vlan;
		int v6_lookup, v4_lookup;
	} c[] = {
		{ "IPv6 unicast to the router", 1, 1, 0, 1, 1, 1, 1, 0 },
		{ "IPv4 unicast to the router", 1, 0, 0, 1, 1, 1, 0, 1 },
		{ "IPv4 multicast", 1, 0, 1, 1, 1, 1, 0, 0 },
		{ "IPv6 multicast", 1, 1, 1, 1, 1, 1, 0, 0 },
		{ "IPv4 from the CPU", 1, 0, 0, 0, 1, 1, 0, 0 },
		{ "IPv6 not for the router MAC", 1, 1, 0, 1, 0, 1, 0, 0 },
		{ "IPv4 on an unconfigured VLAN", 1, 0, 0, 1, 1, 0, 0, 0 },
		{ "ARP", 0, 0, 0, 1, 1, 1, 0, 0 },
	};
	static const uint32_t v6cfg[4][2] = {
		{ 0x61000000u, 0x2cu }, { 0x00082082u, 0x2cu }, { 0x00820820u, 0x2cu }, { 0x008a28a2u, 0x2du },
	};
	unsigned i, s, bad = 0;

	if (fm_ffu_own_build(&img) != 0) {
		printf("ffu_own: image overflow (%u writes)\n", img.n);
		return 1;
	}
	for (i = 0; i < sizeof c / sizeof c[0]; i++) {
		uint32_t k = skey(c[i].ip, c[i].v6, c[i].mc, c[i].front, c[i].rmac, c[i].vlan);
		int v6 = 1, v4 = scenario(BST_CAM(3), k) == 0;

		for (s = 12; s <= 15; s++)
			v6 &= scenario(V6_CAM(s), k) == 0;	/* the chain needs every slice */
		for (s = 0; s < 3; s++)
			if (scenario(BST_CAM(s), k) >= 0)
				v4 = -1;
		if (v6 != c[i].v6_lookup || v4 != c[i].v4_lookup) {
			printf("FAIL %s: v6 lookup %d want %d, v4 lookup %d want %d\n",
			       c[i].name, v6, c[i].v6_lookup, v4, c[i].v4_lookup);
			bad++;
		}
	}
	/* the admitted scenario's configuration: the datasheet's field
	 * positions (Table of FFU_SLICE_SCENARIO_CFG / FFU_BST_SCENARIO_CFG*) */
	for (s = 12; s <= 15; s++) {
		uint32_t a = 0x381840u + 0x4000u * s;

		if (at(a) != v6cfg[s - 12][0] || at(a + 1) != v6cfg[s - 12][1]) {
			printf("FAIL slice %u cfg %08x %08x\n", s, at(a), at(a + 1));
			bad++;
		}
	}
	if (at(0x33c040u) != 0x17000000u || at(0x33c060u) != 0x15ff8000u) {
		printf("FAIL BST 3 cfg %08x %08x\n", at(0x33c040u), at(0x33c060u));
		bad++;
	}
	if (at(0x3b1880u) != 1 || at(0x3b5880u) != 1 || at(0x3b9880u) != 1 || at(0x3bd880u) != 3 ||
	    at(0x30c0a0u) != 0 || at(0x31c0a0u) != 0 || at(0x32c0a0u) != 0 || at(0x33c0a0u) != 1) {
		printf("FAIL slice enables\n");
		bad++;
	}
	if (at(0x33c09eu) != 0 || at(0x33c09fu) != 0xe1eu) {
		printf("FAIL BST 3 root key 15 %08x %08x\n", at(0x33c09eu), at(0x33c09fu));
		bad++;
	}
	if (img.addr[img.n - 2] != 0x3f0000u || img.val[img.n - 2] != 1 ||
	    img.addr[img.n - 1] != 0x3f0000u || img.val[img.n - 1] != 2) {
		printf("FAIL the last writes are not the CAM (1) and BST (2) apply strobes\n");
		bad++;
	}
	if (bad)
		return 1;
	printf("ffu_own: %u writes; IPv4/IPv6 unicast to the router looked up, multicast, CPU, foreign MAC, "
	       "unconfigured VLAN and ARP not -- ok\n", img.n);
	return 0;
}
