/* SPDX-License-Identifier: Apache-2.0 */
/*
 * vlan.c against a register file in memory: membership, tagging, native
 * VLANs, and the move between routed and switched -- checked by reading back
 * what the chip would hold, not what the code meant to write.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pci.h"
#include "portmap.h"
#include "routed.h"
#include "vlan.h"

pthread_mutex_t fm_cfg_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t *mem;
static int failures, svis, switched[FM6000_FRONT_PORTS + 1];

int fm_rd(struct fm6000 *d, uint32_t w, uint32_t *o) { (void)d; *o = mem[w]; return FM_OK; }
int fm_wr(struct fm6000 *d, uint32_t w, uint32_t v) { (void)d; mem[w] = v; return FM_OK; }

static int svi_hook(int vid, int add) { (void)vid; svis += add ? 1 : -1; return 0; }
static void sw_hook(unsigned fp, int s) { switched[fp] = s; }

static void check(int c, const char *what)
{
	if (!c) {
		printf("FAIL: %s\n", what);
		failures++;
	}
}

static int member(unsigned vid, unsigned hw)	/* flood and egress masks agree */
{
	uint32_t a = mem[0x18c000u + 4u * vid + hw / 32u], b = mem[0x190000u + 4u * vid + hw / 32u];

	return ((a >> (hw % 32u)) & 1u) && ((b >> (hw % 32u)) & 1u);
}

static int tagged(unsigned vid, unsigned hw)
{
	return (mem[0x150000u + 4u * vid + hw / 32u] >> (hw % 32u)) & 1u;
}

static unsigned pvid(unsigned hw) { return mem[0x108200u + 4u * hw] >> 16; }

int main(void)
{
	struct fm6000 dev;
	char err[160], buf[1024];
	unsigned et1 = fm6000_alta_of[1], et2 = fm6000_alta_of[2], et3 = fm6000_alta_of[3];
	FILE *f;

	mem = calloc(0x400000, sizeof(*mem));
	memset(&dev, 0, sizeof dev);
	/* VLAN 1 as the boot tables leave it: et2 a member. */
	mem[0x18c000u + 4u + et2 / 32u] = 1u << (et2 % 32u);
	mem[0x190000u + 4u + et2 / 32u] = 1u << (et2 % 32u);

	/*
	 * A learning rule as a forwarding chip has them: slice 0 rule 2, action
	 * MuxOutput_MA_WRITEBACK, SMASK allowing every port but the CPU and et1
	 * -- the capture's routed port. Segment 0: KeyInvert all ones, Key with
	 * bits 0 and 40 clear.
	 */
	mem[0x145400u + 4u] = 1u << 25;
	mem[0x140000u + 0x40u + 0] = 0xffffffffu;
	mem[0x140000u + 0x40u + 1] = 0xffffffffu;
	mem[0x140000u + 0x40u + 2] = 0xfffffffeu;
	mem[0x140000u + 0x40u + 3] = 0xfffffeffu;
	/* and segment 1's SMASK part (ports 64..75) open */
	/* plus a per-port template with NO ports, slice 0 rule 1: never touched */
	mem[0x145400u + 2u] = 1u << 25;
	mem[0x140000u + 0x20u + 0] = 0xffffffffu;
	mem[0x140000u + 0x20u + 1] = 0xffffffffu;
	mem[0x140000u + 0x44u + 0] = 0xffffffffu;
	mem[0x140000u + 0x44u + 2] = 0xffffffffu;

	fm_vlan_svi_hook = svi_hook;
	fm_vlan_switched_hook = sw_hook;
	fm_vlan_routed(1, 1006);
	fm_vlan_routed(2, 1007);
	check(fm_vlan_add(10, err, sizeof err) == -2, "unsupported until started");
	fm_vlan_start(&dev);
	check(!member(1, et2), "VLAN 1 emptied: a trunk's untagged frames go nowhere");

	check(fm_vlan_add(1006, err, sizeof err) == -1, "a routed port's VLAN is reserved");
	check(fm_vlan_add(10, err, sizeof err) == 0, "vlan 10");
	check(fm_vlan_add(20, err, sizeof err) == 0, "vlan 20");
	check(fm_vlan_port_set("et1", 99, 0, err, sizeof err) == -1, "no such vlan");
	check(fm_vlan_port_set("et99", 10, 0, err, sizeof err) == -1, "no such port");

	/* Access ports. */
	check(fm_vlan_port_set("et1", 10, 0, err, sizeof err) == 0, "et1 access 10");
	check(fm_vlan_port_set("et2", 10, 0, err, sizeof err) == 0, "et2 access 10");
	check(member(10, et1) && member(10, et2), "both in vlan 10");
	check(!tagged(10, et1) && !tagged(10, et2), "access ports send untagged");
	check(pvid(et1) == 10 && pvid(et2) == 10, "untagged frames land in 10");
	check(switched[1] && switched[2], "their routed interfaces go silent");
	check(!member(1006, et1), "et1 left its routed VLAN");
	check(mem[0x140043u] == 0xffffffffu, "a switch port learns: et1 (port 40) let into the learning rule");
	check(mem[0x140042u] == 0xfffffffeu, "and only its bit: the CPU stays out");
	check(mem[0x140023u] == 0, "a rule with no ports is not a learning rule and is left alone");

	/* A trunk with a native VLAN. */
	check(fm_vlan_port_set("et3", 10, 1, err, sizeof err) == 0, "et3 tagged 10");
	check(fm_vlan_port_set("et3", 20, 0, err, sizeof err) == 0, "et3 native 20");
	check(member(10, et3) && tagged(10, et3), "et3 carries 10 tagged");
	check(member(20, et3) && !tagged(20, et3) && pvid(et3) == 20, "and 20 native");

	/* A new native VLAN replaces the old: the port leaves it. */
	check(fm_vlan_port_set("et2", 20, 0, err, sizeof err) == 0, "et2 access 20");
	check(!member(10, et2) && member(20, et2) && pvid(et2) == 20, "et2 moved from 10 to 20");

	/* An SVI is the CPU in the VLAN, tagged. */
	check(fm_svi_add(10, err, sizeof err) == 0 && svis == 1, "svi 10");
	check(member(10, 0) && tagged(10, 0), "the CPU is a tagged member");
	check(fm_svi_add(30, err, sizeof err) == -1, "no svi without its vlan");

	/* The query. */
	f = fmemopen(buf, sizeof buf, "w");
	fm_vlan_query(f);
	fclose(f);
	check(strstr(buf, "{\"VID\":10,\"SVI\":true,\"Members\":[{\"Port\":\"et1\",\"Tagged\":false") != NULL,
	      "vlans reports vlan 10 with its SVI and et1 untagged");
	check(strstr(buf, "\"Port\":\"et3\",\"Tagged\":true") != NULL, "and et3 tagged");

	/* Leaving the last VLAN routes the port again. */
	check(fm_vlan_port_del("et1", 10, err, sizeof err) == 0, "et1 leaves 10");
	check(!switched[1] && pvid(et1) == 1006 && member(1006, et1), "et1 is a routed port again");
	check(mem[0x140043u] == 0xfffffeffu, "a routed port does not learn: et1 out of the rule again");
	check(fm_vlan_del(20, err, sizeof err) == 0, "vlan 20 deleted");
	check(!switched[2] && pvid(et2) == 1007, "et2, in no VLAN now, is routed again");
	check(!member(20, et3) && member(10, et3), "et3 keeps only vlan 10");
	check(fm_vlan_del(10, err, sizeof err) == 0 && svis == 0, "vlan 10 and its svi deleted");
	check(!member(10, 0) && !member(10, et3), "nothing left in vlan 10");
	check(pvid(et3) == 1, "a port with no VLAN and no routed role is back in VLAN 1");

	if (failures) {
		printf("vlan: %d checks failed\n", failures);
		return 1;
	}
	printf("vlan: membership, tagging, native VLANs, routed/switched -- ok\n");
	return 0;
}
