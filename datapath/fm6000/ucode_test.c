/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The parser microcode, run.
 *
 * The program ucode.c builds is loaded through fm_ucode_load() into a
 * register image, and frames are run through it by a simulator of the
 * parser as the datasheet describes it (331496-002 section 5.5): 28 slices,
 * each a TCAM over {state, 4-byte window} whose highest matching entry picks
 * the action; the action's state ops, flags, field writes (rotated, byte-
 * enabled), checksum adds and window shift; LegalPadding and
 * TerminateAllowed deciding when a short frame is an incomplete header; and
 * the ChecksumError flag cleared on a ones-complement sum of 0xFFFF.
 *
 * Each case states, from the protocol, what the parser must say about one
 * frame: the flags it raises and the header fields it extracts. These are
 * the conventions downstream configuration keys on (ucode.c lists them), so
 * a change that breaks one of them fails here.
 *
 * The program was also checked frame by frame against another parser
 * program for the same pipeline, over a hand-built corpus and a few hundred
 * thousand generated frames; that program is not in this repository, nor is
 * anything taken from it. See the board's hardware.md.
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "pci.h"
#include "ucode.h"

#define IMAGE_WORDS 0x110000u
static uint32_t *image;
static int failures;

int fm_wr(struct fm6000 *d, uint32_t word, uint32_t val)
{
	(void)d;
	if (word >= IMAGE_WORDS)
		return FM_ERR;
	image[word] = val;
	return FM_OK;
}

/* ---- the simulator, over the loaded image ---- */

#define CAM(s, e)	(0x100000u + 0x400u * (s) + 4u * (e))
#define RAM(s, e)	(0x100200u + 0x400u * (s) + 4u * (e))
#define INIT(p)		(0x108000u + 2u * (p))

static unsigned bits(const uint32_t a[4], unsigned lo, unsigned width)
{
	unsigned i, v = 0;

	for (i = 0; i < width; i++)
		v |= ((a[(lo + i) / 32] >> ((lo + i) % 32)) & 1u) << i;
	return v;
}

static uint64_t bits64(const uint32_t a[4], unsigned lo, unsigned width)
{
	return (uint64_t)bits(a, lo, 32) | ((uint64_t)bits(a, lo + 32, width - 32) << 32);
}

struct result {
	uint64_t flags;
	uint16_t fields[44];
};

static uint16_t rotl16(uint16_t x, unsigned nibbles)
{
	nibbles &= 3;
	return nibbles ? (uint16_t)((x << (4 * nibbles)) | (x >> (16 - 4 * nibbles))) : x;
}

static void parse(unsigned port, const uint8_t *f, unsigned n, const uint16_t init[8],
		  struct result *r)
{
	uint32_t state = image[INIT(port)], csum = 0;
	unsigned s, i, shift = 0, prev_tallow = 0;

	memset(r, 0, sizeof *r);
	for (i = 0; i < 8; i++)
		r->fields[i < 4 ? i : i + 4] = init[i];
	for (s = 0; s < FM_UCODE_SLICES; s++) {
		int off = 4 * (int)s - (int)shift;
		unsigned valid = off >= (int)n ? 0 : (n - (unsigned)off > 4 ? 4 : n - (unsigned)off);
		uint8_t b[4];
		uint32_t fd, a[4];
		uint64_t key, inv, word;
		unsigned e, hit = 0, k;
		uint16_t d0, d1;

		for (k = 0; k < 4; k++)
			b[k] = (unsigned)off + k < n ? f[off + k] : 0;
		fd = (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
		word = (uint64_t)state << 32 | fd;
		for (e = FM_UCODE_ENTRIES - 1; e > 0; e--) {
			inv = image[CAM(s, e)] | (uint64_t)image[CAM(s, e) + 1] << 32;
			key = image[CAM(s, e) + 2] | (uint64_t)image[CAM(s, e) + 3] << 32;
			/* a bit matches 1 if Key is set, 0 if KeyInvert is */
			if ((word & ~key) == 0 && (~word & ~inv) == 0) {
				hit = e;
				break;
			}
		}
		for (k = 0; k < 4; k++)
			a[k] = image[RAM(s, hit) + k];

		/* The frame ended before this window: legal only if the last rule
		 * allowed it. Ends inside it: only if this rule allows it, with
		 * the bytes LegalPadding requires. */
		if (valid == 0) {
			if (!prev_tallow)
				r->flags |= 1ull << 38;
			break;
		}
		if (valid < 4 && (!bits(a, 104, 1) || 4 - bits(a, 102, 2) > valid)) {
			r->flags |= 1ull << 38;
			break;
		}
		r->flags |= bits64(a, 0, 38);
		d0 = rotl16((uint16_t)(b[0] << 8 | b[1]), bits(a, 50, 2));
		d1 = rotl16((uint16_t)(b[2] << 8 | b[3]), bits(a, 52, 2));
		if (bits(a, 56, 1))
			r->fields[bits(a, 44, 6)] = (uint16_t)((r->fields[bits(a, 44, 6)] & 0x00ff) | (d1 & 0xff00));
		if (bits(a, 57, 1))
			r->fields[bits(a, 44, 6)] = (uint16_t)((r->fields[bits(a, 44, 6)] & 0xff00) | (d1 & 0x00ff));
		if (bits(a, 54, 1))
			r->fields[bits(a, 38, 6)] = (uint16_t)((r->fields[bits(a, 38, 6)] & 0x00ff) | (d0 & 0xff00));
		if (bits(a, 55, 1))
			r->fields[bits(a, 38, 6)] = (uint16_t)((r->fields[bits(a, 38, 6)] & 0xff00) | (d0 & 0x00ff));
		if (bits(a, 58, 1))
			csum += (uint32_t)b[0] << 8 | b[1];
		if (bits(a, 59, 1))
			csum += (uint32_t)b[2] << 8 | b[3];
		{
			uint32_t ns = 0;
			unsigned frot = bits(a, 100, 2);

			for (k = 0; k < 4; k++) {
				unsigned op = bits(a, 60 + 10 * k, 2), val = bits(a, 62 + 10 * k, 8);
				unsigned cur = (state >> (8 * k)) & 0xff, fb = b[(k + frot) % 4], v;

				v = op == 0 ? cur + val : op == 1 ? val : op == 2 ? fb + val : fb * 2 + val;
				ns |= (v & 0xffu) << (8 * k);
			}
			state = ns;
		}
		shift += bits(a, 106, 3);
		prev_tallow = bits(a, 104, 1);
		if (bits(a, 105, 1) || valid < 4)
			break;
	}
	while (csum >> 16)
		csum = (csum & 0xffff) + (csum >> 16);
	if ((r->flags >> 37 & 1) && csum == 0xffff)
		r->flags &= ~(1ull << 37);
}

/* ---- frames ---- */

struct frame {
	uint8_t b[256];
	unsigned n;
};

static void put(struct frame *f, const void *p, unsigned len)
{
	memcpy(f->b + f->n, p, len);
	f->n += len;
}

static void put16(struct frame *f, unsigned v)
{
	uint8_t x[2] = { (uint8_t)(v >> 8), (uint8_t)v };

	put(f, x, 2);
}

static void put32(struct frame *f, uint32_t v)
{
	put16(f, v >> 16);
	put16(f, v & 0xffff);
}

static const uint8_t MAC_US[6] = { 0x02, 0x35, 0x81, 0xca, 0xae, 0x54 };
static const uint8_t MAC_PEER[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };

static void eth(struct frame *f, const uint8_t *da)
{
	f->n = 0;
	put(f, da, 6);
	put(f, MAC_PEER, 6);
}

/* An IPv4 header; checksum valid unless bad. */
static void ipv4(struct frame *f, unsigned ihl, unsigned tos, unsigned len, unsigned frag,
		 unsigned ttl, unsigned proto, uint32_t sip, uint32_t dip, int bad)
{
	unsigned start = f->n, i;
	uint32_t sum = 0;

	put16(f, 0x4000 | ihl << 8 | tos);
	put16(f, len);
	put16(f, 0x1234);
	put16(f, frag);
	put16(f, ttl << 8 | proto);
	put16(f, 0);
	put32(f, sip);
	put32(f, dip);
	for (i = 5; i < ihl; i++)
		put32(f, 0x01010101);	/* NOP options */
	for (i = start; i < f->n; i += 2)
		sum += (uint32_t)f->b[i] << 8 | f->b[i + 1];
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	sum = ~sum & 0xffff;
	if (bad)
		sum ^= 0x0100;
	f->b[start + 10] = (uint8_t)(sum >> 8);
	f->b[start + 11] = (uint8_t)sum;
}

static const uint8_t SIP6[16] = { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 1, 0, 2, 0, 3, 0, 4, 0, 5 };
static const uint8_t DIP6[16] = { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0x0a, 0, 0x0b, 0, 0x0c, 0, 0x0d, 0, 0x0e };
static const uint8_t MC6[16] = { 0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };

static void ipv6(struct frame *f, unsigned tc, unsigned plen, unsigned nh, unsigned hops,
		 const uint8_t *dip)
{
	put32(f, 0x60000000u | tc << 20 | 0x12345);
	put16(f, plen);
	put16(f, nh << 8 | hops);
	put(f, SIP6, 16);
	put(f, dip, 16);
}

static void udp(struct frame *f, unsigned sp, unsigned dp, unsigned ck)
{
	static const uint8_t pay[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };

	put16(f, sp);
	put16(f, dp);
	put16(f, 24);
	put16(f, ck);
	put(f, pay, sizeof pay);
}

static void tcp(struct frame *f, unsigned off, unsigned fl)
{
	unsigned i;

	put16(f, 40000);
	put16(f, 80);
	put32(f, 1);
	put32(f, 2);
	put16(f, off << 12 | fl);
	put16(f, 1000);
	put32(f, 0);
	for (i = 5; i < off; i++)
		put32(f, 0x01010101);
	put32(f, 0xdeadbeef);	/* payload */
	put32(f, 0xdeadbeef);
}

/* ---- checks ---- */

#define F(n)	(1ull << (n))
enum { ISL_SPECIAL = 0, PTP_HOST = 2, ISL = 3, VLAN = 4, VLAN1 = 6, IP = 8, IPV6 = 9,
       DGLORT = 10, MCAST = 11, BCAST = 12, MCIP = 13, HEADFRAG = 14, TWO_TAGS = 15,
       TCP_CTL = 16, TTL_LOW = 17, PTP_EVENT = 18, PTP_EVENT2 = 19, PRIO_TAG = 20,
       L4_NOCK = 21, UDP = 22, TAG = 23, OPTIONS = 24, ARP = 26, FRAGMENT = 27,
       TCP_EST = 28, ARP_ODD = 36, CSUM = 37, INCOMPLETE = 38 };

static const uint16_t front_init[8] = { 0x0101, 0x03ee, 0x0001, 0x0001, 0, 0, 0, 0 };
static const uint16_t host_init[8] = { 0, 0x0001, 0x0001, 0, 0, 0, 0, 0 };

static void expect(const char *what, unsigned port, const struct frame *f, uint64_t flags,
		   const unsigned *fv /* {index, value} pairs, ending at index 99 */)
{
	struct result r;
	unsigned i;

	parse(port, f->b, f->n, port == 0 || port == 1 ? host_init : front_init, &r);
	if (r.flags != flags) {
		printf("FAIL: %s: flags", what);
		for (i = 0; i < 40; i++)
			if ((r.flags ^ flags) >> i & 1)
				printf(" %s%u", r.flags >> i & 1 ? "+" : "-", i);
		printf("\n");
		failures++;
	}
	for (i = 0; fv != NULL && fv[i] != 99; i += 2)
		if (r.fields[fv[i]] != fv[i + 1]) {
			printf("FAIL: %s: FIELDS[%u] = %04x, want %04x\n", what, fv[i],
			       r.fields[fv[i]], fv[i + 1]);
			failures++;
		}
}

#define FRONT	40u	/* a front-panel port (et1) */
#define HOST	0u
#define CPUP	1u
#define INTERNAL 3u

static void l2_cases(void)
{
	static const uint8_t bc[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	static const uint8_t mc[6] = { 0x01, 0x00, 0x5e, 0x00, 0x00, 0x05 };
	struct frame f;

	eth(&f, bc); put16(&f, 0x88b5); put32(&f, 0); put32(&f, 0);
	expect("broadcast, unknown EtherType", FRONT, &f, F(BCAST),
	       (unsigned[]){ 7, 0xffff, 6, 0xffff, 5, 0xffff, 14, 0x02aa, 13, 0xbbcc, 12, 0xddee,
			     15, 0x88b5, 99 });
	eth(&f, mc); put16(&f, 0x88b5); put32(&f, 0); put32(&f, 0);
	expect("multicast DMAC", FRONT, &f, F(MCAST), (unsigned[]){ 15, 0x88b5, 99 });

	eth(&f, MAC_US); put16(&f, 0x8100); put16(&f, 0x2064); put16(&f, 0x88b5); put32(&f, 0);
	expect("one 802.1Q tag: TCI to VID1", FRONT, &f, F(VLAN) | F(VLAN1) | F(TAG),
	       (unsigned[]){ 1, 0x2064, 15, 0x88b5, 99 });
	eth(&f, MAC_US); put16(&f, 0x88a8); put16(&f, 0x00c8); put16(&f, 0x8100); put16(&f, 0x0064);
	put16(&f, 0x88b5); put32(&f, 0);
	expect("802.1ad + 802.1Q: outer TCI kept", FRONT, &f,
	       F(VLAN) | F(VLAN1) | F(TAG) | F(TWO_TAGS), (unsigned[]){ 1, 0x00c8, 15, 0x88b5, 99 });
	eth(&f, MAC_US); put16(&f, 0x8100); put16(&f, 0xa000); put16(&f, 0x88b5); put32(&f, 0);
	expect("priority tag: TCI aside, VID1 left alone", FRONT, &f,
	       F(VLAN) | F(VLAN1) | F(TAG) | F(PRIO_TAG), (unsigned[]){ 42, 0xa000, 1, 0x03ee, 99 });
	eth(&f, MAC_US); put16(&f, 0x8100); put16(&f, 0x0064); put16(&f, 0x8100); put16(&f, 0x0065);
	put16(&f, 0x8100); put16(&f, 0x0066); put16(&f, 0x0800); put32(&f, 0);
	expect("three tags: more than is followed", FRONT, &f,
	       F(VLAN) | F(VLAN1) | F(TAG) | F(TWO_TAGS), (unsigned[]){ 1, 0x0064, 15, 0, 99 });

	eth(&f, MAC_US); put16(&f, 0x0806);
	put16(&f, 1); put16(&f, 0x0800); put16(&f, 0x0604); put16(&f, 1);
	put(&f, MAC_PEER, 6); put32(&f, 0x0a010101); put32(&f, 0); put16(&f, 0); put32(&f, 0x0a020202);
	put32(&f, 0); put32(&f, 0); put32(&f, 0); put32(&f, 0);
	expect("ARP: target address extracted", FRONT, &f, F(ARP),
	       (unsigned[]){ 15, 0x0806, 23, 0x0a02, 22, 0x0202, 99 });
	f.b[15] = 6;	/* hardware type 6 */
	expect("ARP that is not IPv4 over Ethernet", FRONT, &f, F(ARP) | F(ARP_ODD),
	       (unsigned[]){ 23, 0, 99 });
}

static void ipv4_cases(void)
{
	static const uint8_t bc[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	struct frame f;

	eth(&f, MAC_US); put16(&f, 0x0800);
	ipv4(&f, 5, 0xb8, 44, 0, 64, 17, 0x0a010101, 0x0a020202, 0);
	udp(&f, 1234, 5678, 0);
	expect("IPv4 UDP, no UDP checksum", FRONT, &f, F(IP) | F(HEADFRAG) | F(UDP) | F(L4_NOCK),
	       (unsigned[]){ 15, 0x0800, 16, 0x00b8, 18, 44, 19, 0x4011, 21, 0x0a01, 20, 0x0101,
			     23, 0x0a02, 22, 0x0202, 24, 1234, 25, 5678, 10, 0x0506, 11, 0x0708, 99 });
	eth(&f, MAC_US); put16(&f, 0x0800);
	ipv4(&f, 5, 0, 44, 0, 64, 17, 0x0a010101, 0x0a020202, 0);
	udp(&f, 1234, 5678, 0xbeef);
	expect("IPv4 UDP with a checksum", FRONT, &f, F(IP) | F(HEADFRAG) | F(UDP), NULL);
	eth(&f, MAC_US); put16(&f, 0x0800);
	ipv4(&f, 5, 0, 44, 0, 64, 17, 0x0a010101, 0x0a020202, 1);
	udp(&f, 1234, 5678, 0);
	expect("IPv4 header checksum wrong", FRONT, &f,
	       F(IP) | F(HEADFRAG) | F(UDP) | F(L4_NOCK) | F(CSUM), NULL);
	eth(&f, MAC_US); put16(&f, 0x0800);
	ipv4(&f, 6, 0, 48, 0, 64, 17, 0x0a010101, 0x0a020202, 0);
	udp(&f, 1234, 5678, 0);
	expect("IPv4 options", FRONT, &f, F(IP) | F(HEADFRAG) | F(UDP) | F(L4_NOCK) | F(OPTIONS),
	       (unsigned[]){ 24, 1234, 25, 5678, 99 });
	eth(&f, MAC_US); put16(&f, 0x0800);
	ipv4(&f, 5, 0, 44, 0x0001, 64, 17, 0x0a010101, 0x0a020202, 0);
	udp(&f, 1234, 5678, 0);
	expect("IPv4 later fragment: no L4", FRONT, &f, F(IP) | F(FRAGMENT),
	       (unsigned[]){ 24, 0, 25, 0, 99 });
	eth(&f, MAC_US); put16(&f, 0x0800);
	ipv4(&f, 5, 0, 44, 0x2000, 64, 17, 0x0a010101, 0x0a020202, 0);
	udp(&f, 1234, 5678, 0);
	expect("IPv4 first fragment: L4 parsed", FRONT, &f,
	       F(IP) | F(HEADFRAG) | F(FRAGMENT) | F(UDP) | F(L4_NOCK),
	       (unsigned[]){ 24, 1234, 99 });
	eth(&f, bc); put16(&f, 0x0800);
	ipv4(&f, 5, 0, 44, 0, 1, 89, 0x0a010101, 0xe0000005, 0);
	put32(&f, 0); put32(&f, 0);
	expect("OSPF to 224.0.0.5, TTL 1", FRONT, &f,
	       F(BCAST) | F(IP) | F(HEADFRAG) | F(MCIP) | F(TTL_LOW), (unsigned[]){ 19, 0x0159, 99 });

	eth(&f, MAC_US); put16(&f, 0x0800);
	ipv4(&f, 5, 0, 60, 0, 64, 6, 0x0a010101, 0x0a020202, 0);
	tcp(&f, 5, 0x002);
	expect("TCP SYN", FRONT, &f, F(IP) | F(HEADFRAG) | F(L4_NOCK) | F(TCP_CTL),
	       (unsigned[]){ 24, 40000, 25, 80, 8, 0x5002, 99 });
	eth(&f, MAC_US); put16(&f, 0x0800);
	ipv4(&f, 5, 0, 60, 0, 64, 6, 0x0a010101, 0x0a020202, 0);
	tcp(&f, 5, 0x010);
	expect("TCP ACK", FRONT, &f, F(IP) | F(HEADFRAG) | F(L4_NOCK) | F(TCP_EST), NULL);
	eth(&f, MAC_US); put16(&f, 0x0800);
	ipv4(&f, 5, 0, 60, 0, 64, 6, 0x0a010101, 0x0a020202, 0);
	tcp(&f, 8, 0x012);
	expect("TCP SYN ACK, with options", FRONT, &f,
	       F(IP) | F(HEADFRAG) | F(L4_NOCK) | F(TCP_CTL) | F(TCP_EST), (unsigned[]){ 8, 0x8012, 99 });

	eth(&f, MAC_US); put16(&f, 0x0800);
	ipv4(&f, 5, 0, 44, 0, 64, 17, 0x0a010101, 0x0a020202, 0);
	f.n = 30;	/* ends after the source address */
	expect("IPv4 header cut short", FRONT, &f, F(IP) | F(HEADFRAG) | F(CSUM) | F(INCOMPLETE), NULL);
	eth(&f, MAC_US); put16(&f, 0x0800);
	ipv4(&f, 5, 0, 44, 0, 64, 17, 0x0a010101, 0x0a020202, 0);
	expect("UDP missing entirely", FRONT, &f, F(IP) | F(HEADFRAG) | F(INCOMPLETE), NULL);
	/* A minimum-size frame: 60 bytes, padded after a 26-byte payload
	 * protocol nothing parses. */
	eth(&f, MAC_US); put16(&f, 0x0800);
	ipv4(&f, 5, 0, 46, 0, 64, 89, 0x0a010101, 0x0a020202, 0);
	memset(f.b + f.n, 0, 26); f.n += 26;
	expect("minimum-size frame, unparsed protocol", FRONT, &f, F(IP) | F(HEADFRAG), NULL);
}

static void ipv6_cases(void)
{
	struct frame f;

	eth(&f, MAC_US); put16(&f, 0x86dd);
	ipv6(&f, 0x2e, 24, 17, 64, DIP6);
	udp(&f, 1234, 5678, 0);
	expect("IPv6 UDP", FRONT, &f, F(IP) | F(IPV6) | F(HEADFRAG) | F(UDP) | F(L4_NOCK),
	       (unsigned[]){ 15, 0x86dd, 16, 0x162e, 17, 0x2345, 18, 24,
			     19, 0x0011, 33, 0x2001, 32, 0x0db8, 21, 0x0004, 20, 0x0005,
			     31, 0x2001, 30, 0x0db8, 23, 0x000d, 22, 0x000e, 24, 1234, 25, 5678, 99 });
	eth(&f, MAC_US); put16(&f, 0x86dd);
	ipv6(&f, 0, 32, 0, 1, DIP6);
	put16(&f, 17 << 8 | 0); put16(&f, 0); put32(&f, 0);	/* hop-by-hop, 8 octets */
	udp(&f, 1234, 5678, 0);
	expect("IPv6 hop-by-hop, hop limit 1", FRONT, &f,
	       F(IP) | F(IPV6) | F(HEADFRAG) | F(UDP) | F(L4_NOCK) | F(OPTIONS) | F(TTL_LOW),
	       (unsigned[]){ 19, 0x0011, 24, 1234, 99 });
	eth(&f, MAC_US); put16(&f, 0x86dd);
	ipv6(&f, 0, 32, 44, 64, DIP6);
	put16(&f, 17 << 8); put16(&f, 8 << 3); put32(&f, 7);	/* fragment, offset 8 */
	udp(&f, 1234, 5678, 0);
	expect("IPv6 later fragment: no L4", FRONT, &f, F(IP) | F(IPV6) | F(FRAGMENT),
	       (unsigned[]){ 19, 0x0011, 24, 0, 99 });
	eth(&f, MAC_US); put16(&f, 0x86dd);
	ipv6(&f, 0, 24, 58, 255, MC6);
	put16(&f, 0x8000); put16(&f, 0); put32(&f, 0); put32(&f, 0); put32(&f, 0);
	expect("ICMPv6 echo to ff02::1", FRONT, &f, F(IP) | F(IPV6) | F(HEADFRAG) | F(MCIP),
	       (unsigned[]){ 8, 0x8000, 19, 0x003a, 99 });
	eth(&f, MAC_US); put16(&f, 0x86dd);
	ipv6(&f, 0, 8, 60, 64, DIP6);
	put16(&f, 59 << 8 | 0); put16(&f, 0); put32(&f, 0);	/* destination options */
	expect("frame ends with an extension header: legal", FRONT, &f,
	       F(IP) | F(IPV6), (unsigned[]){ 19, 0x003b, 99 });
	eth(&f, MAC_US); put16(&f, 0x86dd);
	ipv6(&f, 0, 24, 17, 64, DIP6);
	f.b[14] = 0x40;		/* version 4 under the IPv6 EtherType */
	udp(&f, 1234, 5678, 0);
	expect("IPv6 EtherType, IPv4 version: not IP", FRONT, &f, 0, (unsigned[]){ 15, 0x86dd, 18, 0, 99 });
	eth(&f, MAC_US); put16(&f, 0x86dd);
	ipv6(&f, 0, 24, 50, 64, DIP6);
	put32(&f, 0x1000); put32(&f, 1); put32(&f, 0);
	expect("IPv6 ESP: nothing past it", FRONT, &f, F(IP) | F(IPV6), (unsigned[]){ 19, 0x0032, 99 });
}

static void port_cases(void)
{
	static const uint8_t ptp[6] = { 0x01, 0x1b, 0x19, 0x00, 0x00, 0x00 };
	struct frame f;

	/* The host port: frames from the CPU carry an F64 tag after the SMAC. */
	eth(&f, MAC_US); put16(&f, 0); put16(&f, 0x0064); put16(&f, 0x0036); put16(&f, 0x0014);
	put16(&f, 0x0800);
	ipv4(&f, 5, 0, 44, 0, 64, 17, 0x0a010101, 0x0a020202, 0);
	udp(&f, 1234, 5678, 0);
	expect("host port: F64 tag", HOST, &f,
	       F(ISL) | F(VLAN) | F(VLAN1) | F(DGLORT) | F(IP) | F(HEADFRAG) | F(UDP) | F(L4_NOCK),
	       (unsigned[]){ 0, 0x0000, 1, 0x0064, 3, 0x0036, 4, 0x0014, 15, 0x0800, 24, 1234, 99 });
	eth(&f, MAC_US); put16(&f, 0x8000); put16(&f, 0x0064); put16(&f, 0); put16(&f, 0);
	put16(&f, 0x88b5); put32(&f, 0);
	expect("host port: special F64 frame", HOST, &f, F(ISL) | F(ISL_SPECIAL),
	       (unsigned[]){ 0, 0x8000, 15, 0x88b5, 99 });
	eth(&f, ptp); put16(&f, 0x0100); put16(&f, 0x0064); put16(&f, 0x0036); put16(&f, 0);
	put16(&f, 0x88f7); put16(&f, 0x0002); put16(&f, 44); put32(&f, 0); put32(&f, 0);
	expect("host port: PTP Sync", HOST, &f,
	       F(ISL) | F(VLAN) | F(VLAN1) | F(MCAST) | F(PTP_HOST) | F(PTP_EVENT),
	       (unsigned[]){ 15, 0x88f7, 41, 0x0002, 99 });
	eth(&f, MAC_US); put16(&f, 0x0100); put16(&f, 0x0064); put16(&f, 0x0036); put16(&f, 0);
	put16(&f, 0x0800);
	ipv4(&f, 5, 0, 52, 0, 64, 17, 0x0a010101, 0x0a020202, 0);
	put16(&f, 1234); put16(&f, 320); put16(&f, 32); put16(&f, 0);
	put16(&f, 0x0802); put16(&f, 44); put32(&f, 0); put32(&f, 0);
	expect("host port: PTP over UDP (general message)", HOST, &f,
	       F(ISL) | F(VLAN) | F(VLAN1) | F(IP) | F(HEADFRAG) | F(PTP_HOST),
	       (unsigned[]){ 25, 320, 41, 0x0802, 10, 0, 99 });
	eth(&f, ptp); put16(&f, 0x88f7); put16(&f, 0x0002); put32(&f, 0);
	expect("front port: PTP is just an EtherType", FRONT, &f, F(MCAST),
	       (unsigned[]){ 15, 0x88f7, 41, 0, 99 });

	/* The CPU port and the internal port parse to the EtherType only. */
	eth(&f, MAC_US); put16(&f, 0); put16(&f, 0x0064); put16(&f, 0x0036); put16(&f, 0);
	put16(&f, 0x0800);
	ipv4(&f, 5, 0, 44, 0, 64, 17, 0x0a010101, 0x0a020202, 0);
	expect("CPU port: L2 only", CPUP, &f, F(ISL) | F(VLAN) | F(VLAN1),
	       (unsigned[]){ 3, 0x0036, 15, 0x0800, 18, 0, 99 });
	eth(&f, MAC_US); put16(&f, 0x8100); put16(&f, 0x0064); put16(&f, 0x0800);
	ipv4(&f, 5, 0, 44, 0, 64, 17, 0x0a010101, 0x0a020202, 0);
	expect("internal port: tags, then the EtherType only", INTERNAL, &f,
	       F(VLAN) | F(VLAN1) | F(TAG), (unsigned[]){ 1, 0x0064, 15, 0x0800, 18, 0, 99 });
}

int main(void)
{
	static struct fm_ucode u;
	unsigned s, written;

	image = calloc(IMAGE_WORDS, sizeof(*image));
	if (image == NULL)
		return 1;
	if (fm_ucode_build(&u) != 0) {
		printf("FAIL: the program does not fit (a slice ran out of entries)\n");
		return 1;
	}
	for (s = 0; s < FM_UCODE_SLICES; s++) {
		if (u.used[s] > FM_UCODE_ENTRIES) {
			printf("FAIL: slice %u holds %u entries\n", s, u.used[s]);
			failures++;
		}
		/* Entry 0 is the no-match action: its CAM must never match. */
		if ((u.cam[s][0][0] | u.cam[s][0][2]) != 0 || (u.cam[s][0][1] | u.cam[s][0][3]) != 0) {
			printf("FAIL: slice %u entry 0 can match\n", s);
			failures++;
		}
	}
	if (fm_ucode_load(NULL, &u, &written) != FM_OK) {
		printf("FAIL: loading\n");
		return 1;
	}
	if (image[0x108000u + 2 * 40] != fm_ucode_init_state(FM_UCODE_PORT_ETHERNET) ||
	    image[0x108000u + 2 * 0] != fm_ucode_init_state(FM_UCODE_PORT_HOST) ||
	    image[0x108000u + 2 * 2] != fm_ucode_init_state(FM_UCODE_PORT_UNUSED)) {
		printf("FAIL: the ports' initial states\n");
		failures++;
	}

	l2_cases();
	ipv4_cases();
	ipv6_cases();
	port_cases();

	if (failures) {
		printf("ucode: %d checks failed\n", failures);
		return 1;
	}
	for (s = 0, written = 0; s < FM_UCODE_SLICES; s++)
		written = u.used[s] > written ? u.used[s] : written;
	printf("ucode: parser program fits (fullest slice %u of %u entries); L2, IPv4, IPv6, "
	       "host, CPU and internal port frames parse as specified -- ok\n", written,
	       FM_UCODE_ENTRIES);
	return 0;
}
