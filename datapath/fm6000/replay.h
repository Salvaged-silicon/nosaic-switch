/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_FM6000_REPLAY_H
#define NOSAIC_FM6000_REPLAY_H

#include <stdint.h>

struct fm6000;

/*
 * Retiring the captured bring-up, one generator at a time.
 *
 * The pipeline is still configured by playing a vendor capture at the chip
 * (the *_eos.h tables, generated locally and never committed). Each block
 * NOSaic can generate itself is taken out of that playback -- its registers
 * become OWNED -- and written by our own code instead, after the playback.
 *
 * A block is owned only once its generator has been shown, against the
 * capture's final state, to write every address the capture writes in those
 * registers with the same value (datapath/fm6000 replay_test.c checks the
 * table; the comparison itself is in the board's todo.md).
 */

/* Whether the playback must skip this address: our code writes it. */
int fm_replay_owned(uint32_t word);

/* Write every owned block from our generators. Returns FM_OK, or the first
 * failure; *written counts words. */
int fm_replay_generate(struct fm6000 *d, unsigned *written);

/* The owned ranges, for reporting: count and the i'th [lo, hi) with its
 * generator's name. */
unsigned fm_replay_nowned(void);
void fm_replay_range(unsigned i, uint32_t *lo, uint32_t *hi, const char **by);

#endif /* NOSAIC_FM6000_REPLAY_H */
