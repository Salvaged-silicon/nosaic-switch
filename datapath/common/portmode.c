/*
 * QSFP cage mode: one 40G port, or four 10G ports. See portmode.h.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "props.h"
#include "portmode.h"

/* A cage is four lanes, always. */
#define LANES 4

/*
 * One cage, from `portmap_<base>.<unit>=<physical>:<speed>`.
 *
 * The physical port is the cage's first lane and the remaining three follow it
 * consecutively -- that is what makes a QSFP a QSFP. The LOGICAL ports follow
 * consecutively too, which is why a 40G cage occupies four logical numbers and
 * the next cage starts four along: on the 7050TX-64 the cages are 49, 53, 57
 * and 61, not 49, 50, 51, 52.
 */
static int parse_portmap(const char *v, int *phys, int *speed)
{
	char *end;
	long p, s;

	p = strtol(v, &end, 10);
	if (end == v || *end != ':')
		return -1;
	s = strtol(end + 1, &end, 10);
	if (s <= 0)
		return -1;
	*phys = (int)p;
	*speed = (int)s;
	return 0;
}

static int split_polarity(int unit, int base, const int subs[LANES], const char *prefix)
{
	char key[64];
	const char *raw;
	unsigned long mask;
	int i;

	snprintf(key, sizeof(key), "%s_%d", prefix, base);
	raw = nosaic_props_get_unit(key, unit);
	if (raw == NULL)
		return 0;

	mask = strtoul(raw, NULL, 0);
	/*
	 * In 40G mode (TSCMOD_SINGLE_PORT) OpenBCM reads bits [3:0] of
	 * phy_xaui_{tx,rx}_polarity_flip_<base> for lanes 0..3. After 4x10G
	 * breakout (TSCMOD_MULTI_PORT) each logical subport subs[i] only
	 * consults bit 0 of its own phy_xaui_{tx,rx}_polarity_flip_<subs[i]>.
	 * Splitting the mask per lane keeps every breakout subport's PCB
	 * polarity intact instead of silently reverting lanes 1..3 to 0.
	 */
	for (i = 0; i < LANES; i++) {
		snprintf(key, sizeof(key), "%s_%d.%d", prefix, subs[i], unit);
		if (nosaic_props_set(key, ((mask >> i) & 1UL) ? "0x1" : "0x0") != 0)
			return -1;
	}
	/*
	 * Unset the bare (unit-less) 4-lane mask on unit 0 so it neither
	 * disagrees with the split entry nor trips nosaic_props_report_unused().
	 * Leave it intact for non-zero units in case other units share it.
	 */
	if (unit == 0) {
		snprintf(key, sizeof(key), "%s_%d", prefix, base);
		nosaic_props_unset(key);
	}
	return 0;
}

static int copy_lane_map(int unit, int base, const int subs[LANES], const char *prefix)
{
	char key[64], saved[64];
	const char *raw;
	int i;

	snprintf(key, sizeof(key), "%s_%d", prefix, base);
	raw = nosaic_props_get_unit(key, unit);
	if (raw == NULL)
		return 0;

	/* Copy raw before mutating props (nosaic_props_set may replace slots). */
	snprintf(saved, sizeof(saved), "%s", raw);
	for (i = 1; i < LANES; i++) {
		snprintf(key, sizeof(key), "%s_%d.%d", prefix, subs[i], unit);
		if (nosaic_props_set(key, saved) != 0)
			return -1;
	}
	return 0;
}

int nosaic_portmode_apply(int unit)
{
	int base, broken = 0;

	/*
	 * Walk every logical port that could be a cage. Cheap, and it avoids
	 * the board having to state where its cages are a second time: a port
	 * with no portmap entry is not a port, and one whose mode is unset or
	 * "40g" is left exactly as the generated map has it.
	 */
	for (base = 1; base <= 128; base++) {
		char key[48], val[64];
		const char *mode, *map;
		int phys = 0, speed = 0, i;

		snprintf(key, sizeof(key), "nosaic_portmode_%d", base);
		mode = nosaic_props_get_unit(key, unit);
		if (mode == NULL || strcmp(mode, "4x10g") != 0) {
			if (mode != NULL && strcmp(mode, "40g") != 0) {
				fprintf(stderr, "portmode: %s=%s is not a mode I know; "
					"use 40g or 4x10g\n", key, mode);
				return -1;
			}
			continue;
		}

		snprintf(key, sizeof(key), "portmap_%d", base);
		map = nosaic_props_get_unit(key, unit);
		if (map == NULL) {
			fprintf(stderr, "portmode: port %d is asked to break out and has "
				"no portmap entry; there is no cage there\n", base);
			return -1;
		}
		if (parse_portmap(map, &phys, &speed) != 0) {
			fprintf(stderr, "portmode: port %d has an unreadable portmap "
				"entry \"%s\"\n", base, map);
			return -1;
		}
		if (speed != 40000 && speed != 40) {
			fprintf(stderr, "portmode: port %d is %d, not 40G; only a 40G "
				"cage can be broken out\n", base, speed);
			return -1;
		}

		/*
		 * Prefer base+1..3 when free (the Arista layout: 49, 53, 57, 61).
		 * If occupied, refuse loudly unless the board explicitly declares a
		 * breakout logical-port pool via nosaic_portmode_pool_start (e.g.
		 * Dell S6000-ON where 32 cages occupy 1..32 and pool starts at 33).
		 */
		int subs[LANES];
		subs[0] = base;
		int conflict = 0;
		for (i = 1; i < LANES; i++) {
			snprintf(key, sizeof(key), "portmap_%d", base + i);
			if (nosaic_props_get_unit(key, unit) != NULL) {
				conflict = base + i;
				break;
			}
			subs[i] = base + i;
		}
		if (conflict != 0) {
			const char *pool = nosaic_props_get("nosaic_portmode_pool_start");
			int pool_start = (pool != NULL) ? atoi(pool) : 0;
			if (pool_start <= 0 || pool_start > 128) {
				fprintf(stderr, "portmode: port %d cannot be broken out -- "
					"logical port %d is already in use\n",
					base, conflict);
				return -1;
			}
			int cand = pool_start, found = 1;
			for (; cand <= 128 && found < LANES; cand++) {
				snprintf(key, sizeof(key), "portmap_%d", cand);
				if (nosaic_props_get_unit(key, unit) == NULL) {
					subs[found++] = cand;
				}
			}
			if (found < LANES) {
				fprintf(stderr, "portmode: no free logical ports to break out port %d\n",
					base);
				return -1;
			}
		}

		for (i = 0; i < LANES; i++) {
			snprintf(key, sizeof(key), "portmap_%d.%d", subs[i], unit);
			snprintf(val, sizeof(val), "%d:10", phys + i);
			if (nosaic_props_set(key, val) != 0) {
				fprintf(stderr, "portmode: no room to break out port %d\n",
					base);
				return -1;
			}
			if (i > 0) {
				snprintf(key, sizeof(key), "tap_swp%d", subs[i]);
				if (nosaic_props_get(key) == NULL) {
					snprintf(val, sizeof(val), "%d:%d:1500",
						 subs[i], 1000 + subs[i]);
					nosaic_props_set(key, val);
				}
			}
		}
		/* The unsuffixed form, if the generated map used one, would now
		 * disagree with what we just wrote. */
		snprintf(key, sizeof(key), "portmap_%d", base);
		nosaic_props_unset(key);

		if (split_polarity(unit, base, subs, "phy_xaui_tx_polarity_flip") != 0 ||
		    split_polarity(unit, base, subs, "phy_xaui_rx_polarity_flip") != 0 ||
		    copy_lane_map(unit, base, subs, "xgxs_tx_lane_map") != 0 ||
		    copy_lane_map(unit, base, subs, "xgxs_rx_lane_map") != 0) {
			fprintf(stderr, "portmode: no room to propagate SerDes properties "
				"for port %d breakout\n", base);
			return -1;
		}

		printf("portmode: port %d broken out -- %d:10 %d:10 %d:10 %d:10 "
		       "on logical %d %d %d %d\n", base,
		       phys, phys + 1, phys + 2, phys + 3,
		       subs[0], subs[1], subs[2], subs[3]);
		broken++;
	}
	if (broken)
		fflush(stdout);
	return broken;
}
