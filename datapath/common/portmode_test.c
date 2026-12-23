/* Regression test for QSFP 4x10G breakout SerDes property propagation
 * (portmode.c).
 *
 * Build and run:
 *     cc -Wall -Wextra -Werror -I. -o /tmp/portmode_test portmode_test.c portmode.c props.c && /tmp/portmode_test
 *
 * Proves that breaking out a 40G cage (such as Dell S6000-ON cage 29 where
 * phy_xaui_tx_polarity_flip_29=0x2 and phy_xaui_rx_polarity_flip_29=0x1)
 * splits the 4-bit polarity masks into per-subport bit-0 properties for
 * OpenBCM's TSCMOD_MULTI_PORT init and propagates xgxs_*_lane_map to all
 * four breakout logical ports.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "portmode.h"
#include "props.h"

static int failures;

static void check(int ok, const char *what)
{
	printf("%-64s %s\n", what, ok ? "ok" : "FAIL");
	if (!ok)
		failures++;
}

static int eq(const char *got, const char *want)
{
	return got != NULL && strcmp(got, want) == 0;
}

int main(void)
{
	int i;

	/* Place a real board-wide tap_mac_base BEFORE tap_swp29 whose leading
	 * octet happens to be "29" (matching cage 29) and all decimal octets,
	 * proving parse_tap_prop never mistakes it for a per-port tap. */
	nosaic_props_set("tap_mac_base", "29:10:20:30:40:50");

	/* Mirror Dell S6000-ON: 32 cages occupying logical ports 1..32,
	 * breakout pool starting at 33, cage 29 broken out to 4x10g. */
	for (i = 1; i <= 32; i++) {
		char k[32], v[32], tk[32], tv[32];
		snprintf(k, sizeof(k), "portmap_%d", i);
		snprintf(v, sizeof(v), "%d:40", i == 29 ? 93 : i * 4 - 3);
		nosaic_props_set(k, v);
		snprintf(tk, sizeof(tk), "tap_swp%d", i);
		snprintf(tv, sizeof(tv), "%d:%d:1500", i, 1000 + i);
		nosaic_props_set(tk, tv);
	}
	nosaic_props_set("nosaic_portmode_pool_start", "33");
	nosaic_props_set("nosaic_portmode_29", "4x10g");
	nosaic_props_set("phy_xaui_rx_polarity_flip_29", "0x1");
	nosaic_props_set("phy_xaui_tx_polarity_flip_29", "0x2");
	nosaic_props_set("xgxs_rx_lane_map_29", "0x1320");
	nosaic_props_set("xgxs_tx_lane_map_29", "0x2031");

	/* Also test an Arista-style cage (port 49, consecutive 49..52) with
	 * explicit pre-declared taps and multi-lane flips (0xa TX, 0x5 RX). */
	nosaic_props_set("portmap_49.0", "105:40");
	nosaic_props_set("nosaic_portmode_49", "4x10g");
	nosaic_props_set("tap_et49", "49:1049:1500");
	nosaic_props_set("tap_et50", "50:1050:1500");
	nosaic_props_set("tap_et51", "51:1051:1500");
	nosaic_props_set("tap_et52", "52:1052:1500");
	nosaic_props_set("phy_xaui_tx_polarity_flip_49.0", "0xa");
	nosaic_props_set("phy_xaui_rx_polarity_flip_49.0", "0x5");

	/* Also test an Arista-style cage where front-panel name does NOT match
	 * logical ASIC port (et53 = logical 65, et54 = logical 69) and where
	 * 1000+subs[1] (1066) collides with an existing tap's service VLAN. */
	nosaic_props_set("portmap_65.0", "109:40");
	nosaic_props_set("tap_et53", "65:1053:1600");
	nosaic_props_set("portmap_69.0", "113:40");
	nosaic_props_set("tap_et54", "69:1066:1600");
	nosaic_props_set("nosaic_portmode_65", "4x10g");

	/* Also test partial explicit subport declarations (only lane 1 declared):
	 * explicit taps stay untouched while missing lanes 2..3 still get taps. */
	nosaic_props_set("portmap_73.0", "121:40");
	nosaic_props_set("tap_et55", "73:1055:1500");
	nosaic_props_set("tap_et55_1", "74:1074:1500");
	nosaic_props_set("nosaic_portmode_73", "4x10g");

	check(nosaic_portmode_apply(0) == 4, "nosaic_portmode_apply breaks out all four cages");

	/* tap_mac_base must never be mistaken for a per-port tap declaration. */
	check(eq(nosaic_props_get("tap_mac_base"), "29:10:20:30:40:50"), "tap_mac_base untouched");

	/* S6000-ON cage 29 -> logical 29, 33, 34, 35 named swp29s0..swp29s3 */
	check(eq(nosaic_props_get_unit("portmap_29", 0), "93:10"), "port 29 -> 93:10");
	check(eq(nosaic_props_get_unit("portmap_33", 0), "94:10"), "port 33 -> 94:10");
	check(eq(nosaic_props_get_unit("portmap_34", 0), "95:10"), "port 34 -> 95:10");
	check(eq(nosaic_props_get_unit("portmap_35", 0), "96:10"), "port 35 -> 96:10");
	check(nosaic_props_get("tap_swp29") == NULL, "base tap_swp29 replaced by s0..s3");
	check(eq(nosaic_props_get("tap_swp29s0"), "29:1029:1500"), "tap_swp29s0 -> port 29");
	check(eq(nosaic_props_get("tap_swp29s1"), "33:1033:1500"), "tap_swp29s1 -> port 33");
	check(eq(nosaic_props_get("tap_swp29s2"), "34:1034:1500"), "tap_swp29s2 -> port 34");
	check(eq(nosaic_props_get("tap_swp29s3"), "35:1035:1500"), "tap_swp29s3 -> port 35");

	/* Explicit per-lane taps (et49..et52) are preserved untouched. */
	check(eq(nosaic_props_get("tap_et49"), "49:1049:1500"), "explicit tap_et49 preserved");
	check(eq(nosaic_props_get("tap_et50"), "50:1050:1500"), "explicit tap_et50 preserved");
	check(nosaic_props_get("tap_et49s0") == NULL, "no tap_et49s0 when explicit taps exist");

	/* Mismatched front-panel vs logical port: et53 (logical 65) -> et53s0..s3,
	 * preserving MTU 1600 and avoiding service VLAN 1066 collision with et54. */
	check(nosaic_props_get("tap_et53") == NULL, "base tap_et53 replaced by et53s0..s3");
	check(eq(nosaic_props_get("tap_et53s0"), "65:1053:1600"), "tap_et53s0 -> logical 65, VID 1053, MTU 1600");
	check(eq(nosaic_props_get("tap_et53s1"), "66:3800:1600"), "tap_et53s1 -> logical 66, VID 3800 (avoids 1066)");
	check(eq(nosaic_props_get("tap_et53s2"), "67:1067:1600"), "tap_et53s2 -> logical 67, VID 1067, MTU 1600");
	check(eq(nosaic_props_get("tap_et53s3"), "68:1068:1600"), "tap_et53s3 -> logical 68, VID 1068, MTU 1600");
	check(eq(nosaic_props_get("tap_et54"), "69:1066:1600"), "tap_et54 untouched with VID 1066");

	/* Partial explicit subports: et55 + et55_1 preserved, missing s2..s3 created. */
	check(eq(nosaic_props_get("tap_et55"), "73:1055:1500"), "partial explicit tap_et55 preserved");
	check(eq(nosaic_props_get("tap_et55_1"), "74:1074:1500"), "partial explicit tap_et55_1 preserved");
	check(eq(nosaic_props_get("tap_et55s2"), "75:1075:1500"), "partial missing lane 2 gets tap_et55s2");
	check(eq(nosaic_props_get("tap_et55s3"), "76:1076:1500"), "partial missing lane 3 gets tap_et55s3");

	/* TX polarity 0x2 => lane 1 (port 33) flipped, lanes 0/2/3 unflipped */
	check(eq(nosaic_props_get_unit("phy_xaui_tx_polarity_flip_29", 0), "0x0"), "port 29 TX polarity = 0x0");
	check(eq(nosaic_props_get_unit("phy_xaui_tx_polarity_flip_33", 0), "0x1"), "port 33 TX polarity = 0x1 (lane 1)");
	check(eq(nosaic_props_get_unit("phy_xaui_tx_polarity_flip_34", 0), "0x0"), "port 34 TX polarity = 0x0");
	check(eq(nosaic_props_get_unit("phy_xaui_tx_polarity_flip_35", 0), "0x0"), "port 35 TX polarity = 0x0");
	check(nosaic_props_get("phy_xaui_tx_polarity_flip_29") == NULL, "unsuffixed TX polarity mask unset");

	/* RX polarity 0x1 => lane 0 (port 29) flipped, lanes 1/2/3 unflipped */
	check(eq(nosaic_props_get_unit("phy_xaui_rx_polarity_flip_29", 0), "0x1"), "port 29 RX polarity = 0x1 (lane 0)");
	check(eq(nosaic_props_get_unit("phy_xaui_rx_polarity_flip_33", 0), "0x0"), "port 33 RX polarity = 0x0");
	check(eq(nosaic_props_get_unit("phy_xaui_rx_polarity_flip_34", 0), "0x0"), "port 34 RX polarity = 0x0");
	check(eq(nosaic_props_get_unit("phy_xaui_rx_polarity_flip_35", 0), "0x0"), "port 35 RX polarity = 0x0");

	/* Lane maps preserved on base port 29 and copied to subports 33..35 */
	check(eq(nosaic_props_get_unit("xgxs_rx_lane_map_29", 0), "0x1320"), "port 29 RX lane map preserved");
	check(eq(nosaic_props_get_unit("xgxs_tx_lane_map_29", 0), "0x2031"), "port 29 TX lane map preserved");
	check(eq(nosaic_props_get_unit("xgxs_rx_lane_map_33", 0), "0x1320"), "port 33 RX lane map propagated");
	check(eq(nosaic_props_get_unit("xgxs_tx_lane_map_33", 0), "0x2031"), "port 33 TX lane map propagated");
	check(eq(nosaic_props_get_unit("xgxs_rx_lane_map_34", 0), "0x1320"), "port 34 RX lane map propagated");
	check(eq(nosaic_props_get_unit("xgxs_tx_lane_map_34", 0), "0x2031"), "port 34 TX lane map propagated");
	check(eq(nosaic_props_get_unit("xgxs_rx_lane_map_35", 0), "0x1320"), "port 35 RX lane map propagated");
	check(eq(nosaic_props_get_unit("xgxs_tx_lane_map_35", 0), "0x2031"), "port 35 TX lane map propagated");

	/* Consecutive cage 49 -> 49..52 with multi-bit flips (0xa TX, 0x5 RX) */
	check(eq(nosaic_props_get_unit("phy_xaui_tx_polarity_flip_49", 0), "0x0"), "port 49 TX polarity = 0x0");
	check(eq(nosaic_props_get_unit("phy_xaui_tx_polarity_flip_50", 0), "0x1"), "port 50 TX polarity = 0x1");
	check(eq(nosaic_props_get_unit("phy_xaui_tx_polarity_flip_51", 0), "0x0"), "port 51 TX polarity = 0x0");
	check(eq(nosaic_props_get_unit("phy_xaui_tx_polarity_flip_52", 0), "0x1"), "port 52 TX polarity = 0x1");
	check(eq(nosaic_props_get_unit("phy_xaui_rx_polarity_flip_49", 0), "0x1"), "port 49 RX polarity = 0x1");
	check(eq(nosaic_props_get_unit("phy_xaui_rx_polarity_flip_50", 0), "0x0"), "port 50 RX polarity = 0x0");
	check(eq(nosaic_props_get_unit("phy_xaui_rx_polarity_flip_51", 0), "0x1"), "port 51 RX polarity = 0x1");
	check(eq(nosaic_props_get_unit("phy_xaui_rx_polarity_flip_52", 0), "0x0"), "port 52 RX polarity = 0x0");

	/* Error path: unset earlier portmode directives so we reach cage 61,
	 * then fill the props store leaving just enough slots for portmap+tap
	 * updates so SerDes property propagation fails and returns -1. */
	nosaic_props_unset("nosaic_portmode_29");
	nosaic_props_unset("nosaic_portmode_49");
	nosaic_props_unset("nosaic_portmode_65");
	nosaic_props_unset("nosaic_portmode_73");
	nosaic_props_set("portmap_61.0", "117:40");
	nosaic_props_set("nosaic_portmode_61", "4x10g");
	nosaic_props_set("phy_xaui_tx_polarity_flip_61", "0x3");
	nosaic_props_set("xgxs_tx_lane_map_61", "0x3210");
	/* portmap_62..64.0 (3 new) + tap_swp61s0..s3 (4 new) = 7 new slots;
	 * filling to 2040 leaves 8 slots so portmap+tap succeed (count=2047)
	 * and split_polarity fails on the 2nd of its 4 subports. */
	for (i = 0; nosaic_props_count() < 2040; i++) {
		char k[32];
		snprintf(k, sizeof(k), "pad_%d", i);
		if (nosaic_props_set(k, "1") != 0)
			break;
	}
	check(nosaic_portmode_apply(0) == -1, "full props store fails SerDes propagation with -1");
	check(eq(nosaic_props_get_unit("portmap_64", 0), "120:10"), "port 64 portmap succeeded before SerDes failure");

	return failures ? 1 : 0;
}
