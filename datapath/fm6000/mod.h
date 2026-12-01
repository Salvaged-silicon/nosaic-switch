/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_FM6000_MOD_H
#define NOSAIC_FM6000_MOD_H

#include <stdint.h>

struct fm6000;

/*
 * The egress modify program: NOSaic's own, generated in mod.c. Modify is 32
 * TCAM slices of 32 entries over a 48-bit key (datasheet 331496-002 Table
 * 5-94): slices 0..15 each enable one command, slice 16 four, slices 17..30
 * four value bytes each; the serial modifier applies the commands in slice
 * order. The command encoding is in the board's hardware.md.
 */
#define FM_MOD_SLICES	32
#define FM_MOD_ENTRIES	32

struct fm_mod {
	uint32_t cam[FM_MOD_SLICES][FM_MOD_ENTRIES][4];	/* KeyInvert[47:0], Key[47:0] */
	uint32_t cmd[20][FM_MOD_ENTRIES];		/* MOD_COMMAND_RAM words */
	uint32_t val[15][FM_MOD_ENTRIES][2];		/* MOD_VALUE_RAM words */
	unsigned used[FM_MOD_SLICES];
};

/* Build the program; the router MAC is the source address of routed and
 * PAUSE frames. Returns 0, or -1 if a slice ran out of entries. */
int fm_mod_build(struct fm_mod *m, const uint8_t router_mac[6]);

/* Write it into the chip. */
int fm_mod_load(struct fm6000 *d, const struct fm_mod *m, unsigned *written);

#endif /* NOSAIC_FM6000_MOD_H */
