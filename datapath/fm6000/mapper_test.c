/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The mapper's classification, run: the tables mapper.c writes, looked up
 * as the datasheet's TCAMs do (highest matching entry, no match ID 0), on
 * addresses whose class the protocol fixes -- and the router MAC, derived
 * from the board's base MAC. IPv4 addresses are presented v4-mapped
 * (::ffff:a.b.c.d): the classes' IPv4 entries only constrain the low 32
 * bits, and ::/96 would otherwise take every IPv4 source.
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "mapper.h"
#include "pci.h"

#define BASE 0x120000u
static uint32_t img[0x10000];
static int failures;

int fm_wr(struct fm6000 *d, uint32_t w, uint32_t v)
{
	(void)d;
	if (w < BASE || w >= BASE + 0x10000u)
		return FM_ERR;
	img[w - BASE] = v;
	return FM_OK;
}

/* A w-bit TCAM entry: KeyInvert [w-1:0], Key [2w-1:w]. */
static int hit(uint32_t a, unsigned w, uint64_t key)
{
	uint64_t k = 0, inv = 0, all = w == 64 ? ~0ull : (1ull << w) - 1;
	unsigned b;

	for (b = 0; b < 2 * w; b++) {
		unsigned v = img[a - BASE + b / 32] >> (b % 32) & 1;

		if (b < w)
			inv |= (uint64_t)v << b;
		else
			k |= (uint64_t)v << (b - w);
	}
	if (((k | inv) & all) != all)
		return 0;
	return (key & ~k & all) == 0 && (~key & ~inv & all) == 0;
}

static unsigned lookup(uint32_t cam, unsigned stride, uint32_t ram, unsigned n, unsigned w, uint64_t key)
{
	int e;

	for (e = (int)n - 1; e >= 0; e--)
		if (hit(cam + stride * (unsigned)e, w, key))
			return img[ram - BASE + (unsigned)e];
	return 0;
}

static unsigned addr(uint32_t cam, uint32_t ram, unsigned n, uint64_t hi, uint64_t lo)
{
	int e;

	for (e = (int)n - 1; e >= 0; e--)
		if (hit(cam + 8u * (unsigned)e, 64, lo) && hit(cam + 8u * (unsigned)e + 4u, 64, hi))
			return img[ram - BASE + (unsigned)e];
	return 0;
}

static void expect(const char *what, unsigned got, unsigned want)
{
	if (got != want) {
		failures++;
		printf("FAIL %s: %#x, want %#x\n", what, got, want);
	}
}

static int mac_from(const char *text, uint8_t m[6])
{
	char path[] = "/tmp/mapper_test_macXXXXXX";
	int fd = mkstemp(path), rv;
	FILE *f = fdopen(fd, "w");

	fputs(text, f);
	fclose(f);
	rv = fm_board_router_mac(path, m);
	remove(path);
	return rv;
}

#define V4M(x) (0xffff00000000ull | (x))
#define M(a, b, c, d, e, f) ((uint64_t)(a) << 40 | (uint64_t)(b) << 32 | (uint64_t)(c) << 24 | \
			     (uint64_t)(d) << 16 | (uint64_t)(e) << 8 | (uint64_t)(f))

int main(void)
{
	uint8_t m[6];
	unsigned n;

	/* the router MAC is the base plus one, inside the OUI */
	expect("base mac read", (unsigned)mac_from("44:4c:a8:31:5d:aa\n", m), 0);
	expect("router mac", m[5], 0xab);
	mac_from("44:4c:a8:ff:ff:ff\n", m);
	expect("carry stays in the OUI", (unsigned)(m[3] << 16 | m[4] << 8 | m[5]), 0x000000);
	expect("OUI kept", (unsigned)(m[0] << 16 | m[1] << 8 | m[2]), 0x444ca8);
	expect("locally administered refused", (unsigned)mac_from("02:11:22:33:44:55\n", m), (unsigned)-1);
	expect("no file", (unsigned)fm_board_router_mac("/nonexistent/base_mac", m), (unsigned)-1);
	expect("stand-in", m[0] << 8 | m[5], 0x0251);

	mac_from("44:4c:a8:31:5d:aa\n", m);
	if (fm_mapper_init(NULL, m, &n) != FM_OK) {
		printf("FAIL init\n");
		return 1;
	}
#define DMAC1(x) lookup(0x123100u, 4, 0x123200u, 16, 48, x)
#define DMAC3(x) lookup(0x123180u, 4, 0x123220u, 32, 48, x)
#define SMAC3(x) lookup(0x123380u, 4, 0x123420u, 32, 48, x)
	expect("DMAC1 router (ID 1 + L2_DMAC_Flag)", DMAC1(M(0x44, 0x4c, 0xa8, 0x31, 0x5d, 0xab)), 0x11);
	expect("DMAC1 VRRPv4", DMAC1(M(0, 0, 0x5e, 0, 1, 7)), 0x1a);
	expect("DMAC1 VRRPv6", DMAC1(M(0, 0, 0x5e, 0, 2, 7)), 0x1b);
	expect("DMAC1 IPv6 multicast", DMAC1(M(0x33, 0x33, 0xff, 1, 2, 3)), 0x0c);
	expect("DMAC1 other", DMAC1(M(0x02, 0x35, 0x81, 0xca, 0xae, 0x55)), 0);
	expect("DMAC3 router", DMAC3(M(0x44, 0x4c, 0xa8, 0x31, 0x5d, 0xab)), 15);
	expect("DMAC3 STP", DMAC3(M(1, 0x80, 0xc2, 0, 0, 0)), 2);
	expect("DMAC3 PAUSE", DMAC3(M(1, 0x80, 0xc2, 0, 0, 1)), 8);
	expect("DMAC3 LACP", DMAC3(M(1, 0x80, 0xc2, 0, 0, 2)), 3);
	expect("DMAC3 LLDP", DMAC3(M(1, 0x80, 0xc2, 0, 0, 0x0e)), 4);
	expect("DMAC3 IS-IS L2", DMAC3(M(1, 0x80, 0xc2, 0, 0, 0x15)), 11);
	expect("DMAC3 GVRP", DMAC3(M(1, 0x80, 0xc2, 0, 0, 0x21)), 10);
	expect("DMAC3 reserved", DMAC3(M(1, 0x80, 0xc2, 0, 0, 0x08)), 5);
	expect("DMAC3 IPv4 multicast", DMAC3(M(1, 0, 0x5e, 0, 0, 5)), 13);
	expect("DMAC3 PVST+", DMAC3(M(1, 0, 0x0c, 0xcc, 0xcc, 0xcd)), 14);
	expect("SMAC3 router", SMAC3(M(0x44, 0x4c, 0xa8, 0x31, 0x5d, 0xab)), 11);
	expect("SMAC3 group", SMAC3(M(1, 2, 3, 4, 5, 6)), 5);
	expect("SMAC3 broadcast", SMAC3(0xffffffffffffull), 6);
	expect("TYPE1 IPv6", lookup(0x123440u, 1, 0x123460u, 16, 16, 0x86dd), 3);
	expect("TYPE2 ARP", lookup(0x123450u, 1, 0x123470u, 16, 16, 0x0806), 2);
	expect("PROT2 ICMPv6", lookup(0x123c90u, 1, 0x123cb0u, 16, 8, 58), 3);
	expect("DIP 224.0.0.5", addr(0x123800u, 0x123c00u, 16, 0, V4M(0xe0000005u)), 3);
	expect("DIP 239.1.1.1", addr(0x123800u, 0x123c00u, 16, 0, V4M(0xef010101u)), 2);
	expect("DIP fe80::1", addr(0x123800u, 0x123c00u, 16, 0xfe80000000000000ull, 1), 5);
	expect("SIP 127.0.0.1", addr(0x123a00u, 0x123c40u, 16, 0, V4M(0x7f000001u)), 1);
	expect("SIP 10.1.1.1", addr(0x123a00u, 0x123c40u, 16, 0, V4M(0x0a010101u)), 0);
	expect("SIP ::", addr(0x123a00u, 0x123c40u, 16, 0, 0), 2);
	expect("PCP 0 above PCP 1", img[0x124200u - BASE + 0] > img[0x124200u - BASE + 2], 1);
	expect("CS1 below CS0", img[0x124230u - BASE + 2] & 0xf, 0);

	if (failures) {
		printf("mapper: %d failures\n", failures);
		return 1;
	}
	printf("mapper: router MAC from the board; MAC, EtherType, protocol, address and QoS classes as specified -- ok\n");
	return 0;
}
