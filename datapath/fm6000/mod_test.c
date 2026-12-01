/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The egress modify program, run.
 *
 * The program mod.c builds is loaded through fm_mod_load() into a register
 * image, and frames are run through a simulator of modify as the datasheet
 * describes it (331496-002 section 5.21) with the command encoding measured
 * on the chip (the board's hardware.md, "Egress modify"): per command slice
 * the highest matching entry's command, in slice order; value bytes in
 * value-slice order, bytes A and C of a slice taking the high byte of a
 * 16-bit channel, B and D the low; checksum deltas accumulated per byte
 * position.
 *
 * Each case states, from the protocol, what must leave the port: MACs,
 * tags, DSCP, TTL and a valid IPv4 header checksum, the F64 tag towards the
 * CPU, and PAUSE / PFC frames. The program was also compared frame for frame
 * with another program for the same pipeline (tools/l2ar/moddiff.py); that
 * program is not in this repository, nor is anything taken from it.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "mod.h"
#include "pci.h"

#define BASE	0x158000u
#define WORDS	0x1800u
static uint32_t image[WORDS];
static int failures;

int fm_wr(struct fm6000 *d, uint32_t word, uint32_t val)
{
	(void)d;
	if (word < BASE || word >= BASE + WORDS)
		return FM_ERR;
	image[word - BASE] = val;
	return FM_OK;
}

#define CAM(s, e)	(image + 0x80u * (s) + 4u * (e))
#define CMD(r, e)	(image[0x1000u + 0x20u * (r) + (e)])
#define VAL(r, e)	(image + 0x1400u + 0x40u * (r) + 2u * (e))

static int hit(unsigned s, uint64_t key)
{
	const uint64_t all = (1ull << 48) - 1;
	int e;

	for (e = FM_MOD_ENTRIES - 1; e >= 0; e--) {
		const uint32_t *w = CAM(s, (unsigned)e);
		uint64_t inv = w[0] | (uint64_t)w[1] << 32, k = w[2] | (uint64_t)w[3] << 32;

		if (((k | inv) & all) != all)
			continue;	/* an unused entry: matches nothing */
		/* a 1 needs Key, a 0 needs KeyInvert */
		if ((key & ~k & all) == 0 && (~key & ~inv & all) == 0)
			return e;
	}
	return -1;
}

struct chan {
	uint8_t w8[8];
	uint16_t w16[16];
};

static size_t run(uint64_t key, const struct chan *ch, const uint8_t *in, size_t len, uint8_t *out)
{
	uint8_t cmds[20], vals[64];
	unsigned nc = 0, nv = 0, iv = 0, s, j, r;
	size_t i = 0, o = 0;
	uint64_t acc_in = 0, acc_out = 0;
	int e;

	for (s = 0; s < 16; s++)
		if ((e = hit(s, key)) >= 0 && (CMD(s, e) >> 14 & 1))
			cmds[nc++] = CMD(s, e) & 0xff;
	if ((e = hit(16, key)) >= 0)
		for (j = 0; j < 4; j++)
			if (CMD(16 + j, e) >> 14 & 1)
				cmds[nc++] = CMD(16 + j, e) & 0xff;
	for (r = 0; r < 14; r++) {
		if ((e = hit(17 + r, key)) < 0)
			continue;
		for (j = 0; j < 4; j++) {
			const uint32_t *w = VAL(r, e);
			unsigned spec = w[1] >> (24 - 8 * j) & 0xff, t = spec >> 5, sel = spec & 31;
			unsigned c = w[0] >> (24 - 8 * j) & 0xff, d, P, Q, X, Y;

			if (t == 0)
				continue;
			d = sel < 8 ? ch->w8[sel] : (ch->w16[sel - 16] >> (j % 2 ? 0 : 8)) & 0xff;
			P = d >> 4; Q = d & 15; X = c >> 4; Y = c & 15;
			vals[nv++] = (uint8_t)(t == 1 ? c : t == 2 ? d : t == 3 ? Q << 4 | P : t == 4 ? X << 4 | Q :
					       t == 5 ? X << 4 | P : t == 6 ? P << 4 | Y : Q << 4 | Y);
		}
	}
#define TAKE()	(iv < nv ? vals[iv++] : 0)
#define ACC(a, pos, b)	((a) += ((pos) % 2 ? (uint64_t)(b) : (uint64_t)(b) << 8))
	for (j = 0; j < nc; j++) {
		unsigned c = cmds[j], ck = c & 0x20, n, k;

		switch (c >> 6) {
		case 0:
			for (n = (c & 31) + 1, k = 0; k < n && i < len; k++, i++, o++) {
				if (ck) { ACC(acc_in, i, in[i]); ACC(acc_out, o, in[i]); }
				out[o] = in[i];
			}
			break;
		case 1:
			n = (c & 15) + 1;
			if (c & 16) {
				for (k = 0; k < n; k++, i++)
					if (ck)
						ACC(acc_in, i, in[i]);
			} else {
				for (k = 0; k < n; k++, o++) {
					out[o] = TAKE();
					if (ck)
						ACC(acc_out, o, out[o]);
				}
			}
			break;
		case 2:
			if (c & 16) {
				unsigned m = c & 15, v = TAKE(), b, res = 0;

				for (b = 0; b < 8; b++)
					res |= (((m >> (b / 2) & 1) ? v : in[i]) >> b & 1) << b;
				if (ck) { ACC(acc_in, i, in[i]); ACC(acc_out, o, res); }
				out[o++] = (uint8_t)res; i++;
			} else {
				for (n = (c & 15) + 1, k = 0; k < n; k++, i++, o++) {
					out[o] = TAKE();
					if (ck) { ACC(acc_in, i, in[i]); ACC(acc_out, o, out[o]); }
				}
			}
			break;
		default:
			if (c & 16) {
				/* RFC 1624: HC' = HC + m + ~m' (ones complement) */
				uint64_t sum = (uint64_t)(in[i] << 8 | in[i + 1]) + acc_in + (0xffffffffull - acc_out);
				unsigned delta = TAKE() << 8;

				delta |= TAKE();
				sum += 0xffffu - delta;
				while (sum >> 16)
					sum = (sum & 0xffff) + (sum >> 16);
				out[o++] = (uint8_t)(sum >> 8); out[o++] = (uint8_t)sum; i += 2;
				acc_in = acc_out = 0;
			} else {
				unsigned res = (in[i] - 1) & 0xff;	/* DEC (the only form used) */

				if (ck) { ACC(acc_in, i, in[i]); ACC(acc_out, o, res); }
				out[o++] = (uint8_t)res; i++;
			}
		}
	}
	while (i < len)
		out[o++] = in[i++];
	return o;
}

/* ---- keys and frames ---- */

#define FRONT	(0x130ull << 12)
#define HOST	(0x002ull << 12 | 2ull << 10)	/* port 0 */
#define CPU1	(0x132ull << 12 | 2ull << 10)	/* port 1 */
#define V1T	(1ull << 22)
#define VID_EQ	(1ull << 8)
#define F(n)	(1ull << (24 + (n)))
#define ROUTED4	(F(8) | F(14) | F(16) | F(17))
#define ROUTED6	(ROUTED4 | F(9))
#define TAGGED	(F(4) | F(23))

static const uint8_t RMAC[6] = { 0x02, 0x1c, 0x73, 0x11, 0x22, 0x33 };

static size_t ip4_frame(uint8_t *f, int tagged)
{
	static const uint8_t ip[20] = { 0x45, 0x01, 0x00, 0x2e, 0x12, 0x34, 0x40, 0x00, 0x40, 0x11, 0, 0,
					10, 1, 1, 2, 10, 2, 2, 3 };
	size_t n = 0;
	unsigned k, sum = 0;

	memcpy(f, "\x02\xaa\xaa\xaa\xaa\x01\x02\xbb\xbb\xbb\xbb\x02", 12); n = 12;
	if (tagged) { memcpy(f + n, "\x81\x00\x00\x64", 4); n += 4; }
	f[n++] = 0x08; f[n++] = 0x00;
	memcpy(f + n, ip, 20);
	for (k = 0; k < 20; k += 2)
		sum += f[n + k] << 8 | f[n + k + 1];
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	f[n + 10] = (uint8_t)(~sum >> 8); f[n + 11] = (uint8_t)~sum;
	n += 20;
	for (k = 0; k < 26; k++)
		f[n++] = (uint8_t)(0x50 + k);
	return n;
}

static size_t ip6_frame(uint8_t *f)
{
	size_t n = 0, k;

	memcpy(f, "\x02\xaa\xaa\xaa\xaa\x01\x02\xbb\xbb\xbb\xbb\x02\x86\xdd", 14); n = 14;
	memcpy(f + n, "\x60\x10\x00\x00\x00\x08\x11\x40", 8); n += 8;	/* TC 0x01, hop 64 */
	for (k = 0; k < 32; k++)
		f[n++] = (uint8_t)k;
	for (k = 0; k < 8; k++)
		f[n++] = (uint8_t)(0x70 + k);
	return n;
}

static void expect(const char *name, const uint8_t *got, size_t gn, const uint8_t *want, size_t wn)
{
	size_t k;

	if (gn == wn && memcmp(got, want, wn) == 0)
		return;
	failures++;
	printf("FAIL %s\n  got ", name);
	for (k = 0; k < gn; k++)
		printf("%02x", got[k]);
	printf("\n want ");
	for (k = 0; k < wn; k++)
		printf("%02x", want[k]);
	printf("\n");
}

static int ip4_csum_ok(const uint8_t *ip)
{
	unsigned k, sum = 0;

	for (k = 0; k < 20; k += 2)
		sum += ip[k] << 8 | ip[k + 1];
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	return sum == 0xffff;
}

int main(void)
{
	static struct fm_mod m;
	struct chan ch;
	uint8_t in[128], out[256], want[256];
	size_t n, o, k;

	if (fm_mod_build(&m, RMAC) != 0 || fm_mod_load(NULL, &m, NULL) != FM_OK) {
		printf("FAIL build/load\n");
		return 1;
	}
	memset(&ch, 0, sizeof ch);
	ch.w8[0] = 0x05;			/* ISL priority 5 */
	ch.w8[1] = 0xb8;			/* DSCP EF (46 << 2) */
	ch.w16[0] = 0x2064;			/* VPRI1 1, VID1 100 */
	ch.w16[1] = 0x00c8;			/* VLAN2 200 */
	ch.w16[7] = 0x8100;			/* TPID1 */
	ch.w16[8] = 0x88a8;			/* TPID2 */
	ch.w16[9] = 0x0aaa;			/* W16A: source GLORT */
	ch.w16[10] = 0x0bbb;			/* W16B: DGLORT */
	ch.w16[12] = 0x0605;			/* next hop 02:01:04:03:06:05 */
	ch.w16[13] = 0x0403;
	ch.w16[14] = 0x0201;
	ch.w16[15] = 0x3c00;			/* W8D 0x3c */

	/* Switched: untouched. */
	n = ip4_frame(in, 0);
	o = run(FRONT, &ch, in, n, out);
	expect("switched", out, o, in, n);

	/* Routed IPv4: next-hop DMAC, router SMAC, DSCP EF with the ECN bits
	 * kept, TTL 63, and a header checksum that still checks. */
	o = run(FRONT | ROUTED4, &ch, in, n, out);
	memcpy(want, in, n);
	memcpy(want, "\x02\x01\x04\x03\x06\x05", 6);
	memcpy(want + 6, RMAC, 6);
	want[15] = 0xb9; want[22] = 0x3f;
	memcpy(want + 24, out + 24, 2);
	expect("routed v4", out, o, want, n);
	if (!ip4_csum_ok(out + 14)) {
		failures++;
		printf("FAIL routed v4: header checksum %02x%02x does not check\n", out[24], out[25]);
	}

	/* ...not on its own VLAN (VID_EQ), nor to the host side (port 0). */
	o = run(FRONT | ROUTED4 | VID_EQ, &ch, in, n, out);
	expect("routed v4, VID_EQ", out, o, in, n);
	o = run(HOST | ROUTED4, &ch, in, n, out);
	/* port 0 takes the F64 tag, but no L3 edit */
	if (o != n + 8 || memcmp(out, in, 12) != 0 || memcmp(out + 20, in + 12, n - 12) != 0) {
		failures++;
		printf("FAIL routed v4 to port 0: edited\n");
	}

	/* The MAC flags without flag 14 are not a routed frame: towards the
	 * CPU they arrive so, and a rewrite there loses the frame (install384:
	 * et2's traffic to the CPU). */
	o = run(CPU1 | F(16) | F(17), &ch, in, n, out);
	if (o != n + 8 || memcmp(out, in, 12) != 0) {
		failures++;
		printf("FAIL MAC flags without 14, to the CPU: MACs rewritten\n");
	}
	o = run(FRONT | F(17), &ch, in, n, out);
	expect("MAC flag without 14", out, o, in, n);

	/* A tag that comes in and stays (flag 23 without 4): the IP edits land
	 * past it. */
	{
		uint8_t tin[128];
		size_t tn = ip4_frame(tin, 1);

		o = run(FRONT | F(23) | ROUTED4, &ch, tin, tn, out);
		memcpy(want, tin, tn);
		memcpy(want, "\x02\x01\x04\x03\x06\x05", 6);
		memcpy(want + 6, RMAC, 6);
		want[19] = 0xb9; want[26] = 0x3f;
		memcpy(want + 28, out + 28, 2);
		expect("routed v4, tag kept", out, o, want, tn);
		if (!ip4_csum_ok(out + 18)) {
			failures++;
			printf("FAIL routed v4, tag kept: header checksum does not check\n");
		}
	}

	/* Routed IPv6: traffic class from DSCP EF (ECN kept), hop limit 63. */
	n = ip6_frame(in);
	o = run(FRONT | ROUTED6, &ch, in, n, out);
	memcpy(want, in, n);
	memcpy(want, "\x02\x01\x04\x03\x06\x05", 6);
	memcpy(want + 6, RMAC, 6);
	want[14] = 0x6b; want[15] = 0x90; want[21] = 0x3f;	/* TC 0xb9 */
	expect("routed v6", out, o, want, n);

	/* A tag in, none out; none in, one out (V1T). */
	n = ip4_frame(in, 1);
	o = run(FRONT | TAGGED, &ch, in, n, out);
	k = ip4_frame(want, 0);
	expect("tag removed", out, o, want, k);
	n = ip4_frame(in, 0);
	o = run(FRONT | V1T, &ch, in, n, out);
	memcpy(want, in, 12); memcpy(want + 12, "\x81\x00\x20\x64", 4); memcpy(want + 16, in + 12, n - 12);
	expect("tag added", out, o, want, n + 4);

	/* To the CPU: the F64 tag after the MACs -- {ISL priority, W8D, VLAN,
	 * source GLORT, DGLORT}; a trap rewrites the DGLORT (and, for 5 and 18,
	 * clears the VLAN). */
	{
		static const struct { const char *name; uint64_t f; uint8_t tag[8]; } cpu[] = {
			{ "cpu",          0,     { 0x05, 0x3c, 0x20, 0x64, 0x0a, 0xaa, 0x0b, 0xbb } },
			{ "cpu trap 5",   F(5),  { 0x05, 0x3c, 0x00, 0x00, 0x0a, 0xaa, 0xff, 0x05 } },
			{ "cpu trap 18",  F(18), { 0x05, 0x3c, 0x00, 0x00, 0x0a, 0xaa, 0xff, 0x83 } },
			{ "cpu trap 20",  F(20) | F(5), { 0x05, 0x3c, 0x20, 0x64, 0x0a, 0xaa, 0xff, 0x85 } },
		};
		for (k = 0; k < sizeof cpu / sizeof cpu[0]; k++) {
			o = run(CPU1 | cpu[k].f, &ch, in, n, out);
			memcpy(want, in, 12); memcpy(want + 12, cpu[k].tag, 8); memcpy(want + 20, in + 12, n - 12);
			expect(cpu[k].name, out, o, want, n + 8);
		}
		/* an F64 tag in the stored frame goes */
		memcpy(in + 20, in + 12, n - 12); memcpy(in + 12, "\x01\x02\x03\x04\x05\x06\x07\x08", 8);
		o = run(FRONT | F(3), &ch, in, n + 8, out);
		k = ip4_frame(want, 0);
		expect("F64 removed", out, o, want, k);
	}

	/* PAUSE: 802.3x with the pause time, or zero when no class is paused;
	 * 802.1Qbb with each paused class's time. */
	{
		static const uint8_t zero[64];
		uint8_t hdr[14] = { 0x01, 0x80, 0xc2, 0x00, 0x00, 0x01 };

		memcpy(hdr + 6, RMAC, 6); hdr[12] = 0x88; hdr[13] = 0x08;
		ch.w16[0] = 0xfffe;
		o = run(1 | FRONT | 0x01ull << 26, &ch, zero, 64, out);
		memcpy(want, hdr, 14); memcpy(want + 14, "\x00\x01\xff\xfe", 4); memcpy(want + 18, zero, 64);
		expect("pause", out, o, want, 82);
		o = run(1 | FRONT, &ch, zero, 64, out);
		memcpy(want + 14, "\x00\x01\x00\x00", 4);
		expect("pause, resume", out, o, want, 82);
		o = run(1 | FRONT | F(0) | 0xa5ull << 26, &ch, zero, 64, out);
		memcpy(want + 14, "\x01\x01\x00\xff", 4);
		for (k = 0; k < 8; k++) {
			want[18 + 2 * k] = (0xa5 >> k & 1) ? 0xff : 0;
			want[19 + 2 * k] = (0xa5 >> k & 1) ? 0xfe : 0;
		}
		memcpy(want + 34, zero, 64);
		expect("pfc", out, o, want, 98);
	}

	if (failures) {
		printf("mod: %d failures\n", failures);
		return 1;
	}
	printf("mod: ok\n");
	return 0;
}
