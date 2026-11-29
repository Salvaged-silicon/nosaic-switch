/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_FM6000_UCODE_H
#define NOSAIC_FM6000_UCODE_H

#include <stdint.h>

struct fm6000;

/*
 * The parser microcode: NOSaic's own, generated here from a description of
 * the protocols it parses -- not taken from anyone's image. See ucode.c for
 * the state machine and the header-field and flag conventions it produces.
 *
 * The parser is 28 slices, each a 128-entry TCAM over {state, frame word}
 * and a 128-entry action RAM (datasheet 331496-002 section 5.5).
 */
#define FM_UCODE_SLICES		28
#define FM_UCODE_ENTRIES	128

struct fm_ucode {
	/* PARSER_CAM: KeyInvert[63:0] in words 0-1, Key[63:0] in words 2-3.
	 * Key bits 63:32 are the parse state, 31:0 the slice's frame word. */
	uint32_t cam[FM_UCODE_SLICES][FM_UCODE_ENTRIES][4];
	/* PARSER_RAM: the 110-bit action (Table 5-3), four words. */
	uint32_t ram[FM_UCODE_SLICES][FM_UCODE_ENTRIES][4];
	unsigned used[FM_UCODE_SLICES];	/* entries in use, entry 0 included */
};

/* The kind of port a frame arrives on decides how parsing starts. */
enum fm_ucode_port {
	FM_UCODE_PORT_ETHERNET,	/* a front-panel port */
	FM_UCODE_PORT_HOST,	/* port 0: frames from the CPU, F64-tagged */
	FM_UCODE_PORT_CPU,	/* port 1: F64-tagged, L2 only */
	FM_UCODE_PORT_INTERNAL,	/* port 3: plain Ethernet, L2 only */
	FM_UCODE_PORT_UNUSED,
};

/* Build the program. Returns 0, or -1 if a slice ran out of entries. */
int fm_ucode_build(struct fm_ucode *u);

/* The PARSER_INIT_STATE word a port of this kind starts in. */
uint32_t fm_ucode_init_state(enum fm_ucode_port kind);

/* Load a built program, and every port's initial state, into the chip. */
int fm_ucode_load(struct fm6000 *d, const struct fm_ucode *u, unsigned *written);

#endif /* NOSAIC_FM6000_UCODE_H */
