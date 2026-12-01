/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The cold boot's SRAM initialisation: every SRAM-backed table written once
 * by the Counter Rate Monitor's "set memory" command, so that its ECC is
 * valid before the pipeline reads it (sram_tab.c; sramgen.py says which
 * tables, why that order and those values).
 *
 * One command at a time on slot 0: the command, the register description,
 * the value, a zero period ("as fast as possible"), then CRM_CTRL Run with
 * slot 0 as both first and last command, and wait for CRM_STATUS to show
 * the engine stopped -- all of CRM_STATUS zero, as a vendor boot waits,
 * not just Running clear (the first version did that and the box hung on
 * install415; whether that was the cause is not yet known). Waiting per fill keeps one table's walk from racing
 * the next one's set-up. The status reads are the cold boot's, before the
 * register cache is up: fm_rd_hazardous, as the boot's other polls.
 */
#include <time.h>

#include "pci.h"
#include "regs.h"
#include "sram.h"

#define SRAM_WAIT_MS	2000

static int wait_stopped(struct fm6000 *d)
{
	struct timespec half = { 0, 500000L };
	uint32_t st = 1;
	unsigned i;

	for (i = 0; i < 2u * SRAM_WAIT_MS; i++) {
		if (fm_rd_hazardous(d, FM6000_CRM_STATUS, &st) == FM_OK && st == 0)
			return FM_OK;
		nanosleep(&half, NULL);
	}
	return FM_ETIMEOUT;
}

int fm_sram_fill(struct fm6000 *d, unsigned *failed)
{
	unsigned i;
	int rv;

	for (i = 0; i < fm_sram_nfills; i++) {
		const struct fm_sram_fill *f = &fm_sram_fills[i];

		if ((rv = fm_wr(d, FM6000_CRM_COMMAND(0), f->cmd_lo)) != FM_OK ||
		    (rv = fm_wr(d, FM6000_CRM_COMMAND(0) + 1u, f->cmd_hi)) != FM_OK ||
		    (rv = fm_wr(d, FM6000_CRM_REGISTER(0), f->reg_lo)) != FM_OK ||
		    (rv = fm_wr(d, FM6000_CRM_REGISTER(0) + 1u, f->reg_hi)) != FM_OK ||
		    (rv = fm_wr(d, FM6000_CRM_PARAM(0), f->value)) != FM_OK ||
		    (rv = fm_wr(d, FM6000_CRM_PERIOD(0), 0)) != FM_OK ||
		    (rv = fm_wr(d, FM6000_CRM_PERIOD(0) + 1u, 0)) != FM_OK ||
		    (rv = fm_wr(d, FM6000_CRM_CTRL, FM6000_CRM_CTRL_RUN)) != FM_OK ||
		    (rv = wait_stopped(d)) != FM_OK) {
			if (failed)
				*failed = i;
			return rv;
		}
	}
	return FM_OK;
}
