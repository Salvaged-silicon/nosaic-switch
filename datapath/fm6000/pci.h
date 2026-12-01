/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Reaching the FM6000's registers, and surviving it.
 *
 * There is no BDE here because there is no CMIC. This file maps the chip's
 * register window and hands out two accessors over it.
 *
 * THERE ARE TWO WINDOWS, and which one you want depends on whether the chip has
 * been brought up yet.
 *
 *   FM_XPORT_PCIE   the FM6000's own BAR0, as an 8086:155b endpoint.
 *   FM_XPORT_LBUS   the same registers, seen through the Arista SCD's BAR1.
 *
 * ⚠ ON A COLD BOARD ONLY THE SECOND ONE EXISTS. The FM6000 does not enumerate
 * on PCIe until it has been configured, so a bring-up that waits for the
 * endpoint to appear waits forever -- which is exactly how this port lost
 * several days. The SCD is a PCI-to-LocalBus bridge and the chip's whole
 * register space is mapped into its 16 MB BAR1 at offset 0, word-addressed:
 * register word w is at byte 4*w. That window is live as soon as the SCD
 * enumerates, which it does unconditionally at power-on.
 *
 * The vendor OS does the same thing and says so in its own log -- it reports
 * "localBusHam for alta0" throughout bring-up and only switches to "pciHam for
 * alta0" at the very end, after the chip is configured. PCIe on this part is
 * for packet DMA, not for bring-up.
 *
 * Verified on the bench 2026-09-25 by reading four registers both ways on a
 * forwarding chip -- PIN_STRAP, BOOT_CTRL, SWEEPER and an EPL word all agreed
 * exactly -- and then reading PIN_STRAP over the local bus on a cold board with
 * the FM6000 absent from lspci.
 *
 * It is not a thin wrapper, and it should not become one. Two properties of
 * this silicon make unguarded access a liability rather than a convenience:
 *
 * 1. AN ILLEGAL ACCESS TAKES THE CHIP OFF THE PCIe BUS. Touching an
 *    ECC-uninitialised bank memory word raises an uncorrectable error the chip
 *    escalates to fatal. The endpoint then answers 0xffffffff to everything --
 *    config space included -- while the PCIe link stays up. Nothing raises an
 *    exception, nothing logs, and the failure surfaces minutes later as an MMIO
 *    stall or an RCU warning somewhere unrelated. Every accessor here checks
 *    for it and latches, so the first bad access is reported at the point it
 *    happened and the ten thousand after it never leave the host.
 *
 * 2. SOME ADDRESSES ARE ONLY SAFE AFTER PART OF BOOT HAS RUN. The bank
 *    memories are refused outright until something calls
 *    fm_bank_mark_initialised(). That is a deliberate obstacle: the whole
 *    reason it is awkward to read STATS on a cold chip is that doing so kills
 *    the chip.
 */
#ifndef NOSAIC_FM6000_PCI_H
#define NOSAIC_FM6000_PCI_H

#include <stddef.h>
#include <stdint.h>

#define FM_SLOT_LEN 16

enum fm_xport {
	FM_XPORT_PCIE,   /* the FM6000's own BAR0 -- only once it has enumerated */
	FM_XPORT_LBUS,   /* the SCD's BAR1 -- available cold, and the bring-up path */
	FM_XPORT_DEVMEM, /* /dev/mem at a known physical address; same path as LBUS */
};

struct fm6000 {
	/* The device whose BAR is mapped. For FM_XPORT_PCIE that is the
	 * FM6000; for FM_XPORT_LBUS it is the SCD, and the FM6000 has no PCI
	 * address of its own yet. */
	char               slot[FM_SLOT_LEN];  /* "0000:02:00.0" */
	enum fm_xport      xport;
	volatile uint32_t *regs;
	size_t             bar_bytes;
	int                bar_fd;

	/* PCIe BAR0 of the FM6000 itself, mapped by fm_attach_pcie() after the
	 * serdes init and PCI rescan succeed.  NULL until then.  Writes here go
	 * through PCIe resource0 rather than the SCD local-bus window, which is
	 * the only path that can reach the ESCHED block (0x002000-0x003fff). */
	volatile uint32_t *pcie_regs;
	size_t             pcie_bar_bytes;
	int                pcie_bar_fd;
	/* Physical start of FM6000 BAR0, cached on first successful
	 * fm_attach_pcie() so the device can be re-attached via /dev/mem
	 * without a sysfs rescan (install203). */
	unsigned long      pcie_bar_phys;

	/* Sticky. Once the chip has left the bus it does not come back without
	 * a reset, so there is nothing to be gained by trying again -- and a
	 * great deal of log noise to be had. */
	int                offbus;
	/* Set only when the bank memories have actually been initialised. */
	int                banks_ready;
	/* Set once the documented cold boot has run. Unlocks the EPL block,
	 * which is hazardous to read before it and safe after -- measured. It
	 * does NOT unlock the ECC bank memories; those wait for banks_ready,
	 * which is a later and separate thing. */
	int                boot_done;
	/* Set once the scheduler ring has been observed to circulate. Unlocks
	 * the ESCHED block, which until then is not merely unconfigured but
	 * actively fatal to touch -- see fm_sched_mark_ready(). */
	int                sched_ready;
	/* Whether every write is followed by a config-space check. See
	 * fm_set_write_check(). Defaults on. */
	int                check_writes;

	unsigned long long reads, writes, refused;
};

/*
 * Return values. Negative is failure; the distinction between them matters
 * because one of them means "the chip is gone" and the callers that must stop
 * immediately can only tell from this.
 */
#define FM_OK		0
#define FM_ERR		-1	/* ordinary failure: bad argument, no device */
#define FM_EOFFBUS	-2	/* the chip has left the PCIe bus */
#define FM_EUNSAFE	-3	/* refused: not safe to touch this yet */
/* A step we know we need and cannot do yet -- an address never established,
 * or a routine never decoded. Distinct from FM_ERR so a report can separate
 * "not implemented" from "went wrong", which are different kinds of news. */
#define FM_ENOADDR	-4
/* A wait that did not finish. Distinct from FM_ERR because it says the address
 * was right and the chip answered -- it just never set the bit, which points
 * at the step before rather than at this one. */
#define FM_ETIMEOUT	-5

/*
 * Find the chip and map its BAR0.
 *
 * `slot` may be a PCI address such as "0000:02:00.0", or NULL to search for
 * the first 8086:155b on the bus. Searching is the normal case; naming a slot
 * is for a board that somehow has two.
 *
 * ⚠ IF THIS FINDS NOTHING ON A 7150S, THE CHIP IS PROBABLY STILL IN RESET.
 * The SCD holds the FM6000 down from power-on and it does not appear on the
 * bus until released, so "no device" here is the expected state of an
 * un-initialised board rather than evidence of a fault. Releasing it is the
 * platform HAL's job, not this file's.
 */
int fm_open(struct fm6000 *d, const char *slot);

/*
 * Map the chip through the SCD's local-bus window instead. THIS IS THE ONE TO
 * USE FOR BRING-UP.
 *
 * `scd_slot` is the SCD's PCI address, "0000:04:00.0" on a 7150S-52, or NULL to
 * search for the first 3475:0001. It is board data and belongs in board.yml
 * rather than here.
 *
 * This reaches across into the platform's FPGA, which is not normally the
 * datapath's business. It is done deliberately: the local bus IS the SCD's BAR,
 * so there is no way to address the FM6000 cold without touching the SCD, and
 * hiding that behind the platform HAL would buy nothing but indirection.
 *
 * Releasing the FM6000's reset is still the platform HAL's job and is NOT done
 * here. Note that a release alone is not enough -- the chip answers this window
 * only after a reset PULSE (assert bits 1,2,8 in the SCD's resetSet, then clear
 * them in resetClear). Measured: with the resets merely left clear from boot,
 * every register reads 0.
 */
int fm_open_lbus(struct fm6000 *d, const char *scd_slot);

/*
 * Open the chip by mapping /dev/mem at a known physical address.
 *
 * Used when the SCD is not enumerated on PCI but its BAR1 (the FM6000
 * register window) is mapped at a fixed physical address. The FM_XPORT_DEVMEM
 * transport behaves identically to FM_XPORT_LBUS for all register accesses;
 * fm_scd_reset_pulse() is not available (returns FM_ERR).
 *
 * phys is the physical base address of the FM6000 register window.
 * bytes is the window size; 0x01000000 (16 MB) is the FM6000 BAR1 size.
 */
int fm_open_devmem(struct fm6000 *d, uintptr_t phys, size_t bytes);

/*
 * Reopen the SCD's LBUS window via /dev/mem after PCIe SerDes init.
 *
 * fm_open_lbus() cannot be used here: it calls pci_enable_device() via the
 * sysfs enable file, which deadlocks with the AER handler during PCIe link
 * training. This function reads BAR1's physical address from the sysfs
 * resource text file (safe: no pci_enable_device) and maps it via /dev/mem.
 *
 * scd_slot must be the SCD's PCI address ("0000:04:00.0"). NULL is not
 * accepted since there is no safe way to search for the slot while AER may
 * be running.
 */
int fm_reopen_lbus_devmem(struct fm6000 *d, const char *scd_slot);

/*
 * Open the chip whichever way it can be reached, and say which.
 *
 * Tries the FM6000's own BAR0 first and falls back to the SCD's local-bus
 * window. That order is not a preference so much as a diagnosis: if the
 * endpoint is there, the chip has already been configured by somebody, and if
 * it is not, this is a cold board and the local bus is the only way in.
 *
 * This is what the daemon uses, because a daemon that can only reach a chip
 * that is already working is no use on the boot where it is not.
 */
int fm_open_auto(struct fm6000 *d, const char *slot, const char *scd_slot);

void fm_close(struct fm6000 *d);

/*
 * Map the FM6000's own PCIe BAR0 (resource0) into d->pcie_regs.
 *
 * Call this ONLY after the PCIe serdes init sequence (pcie_serdes_init in
 * boot.c) and a PCI rescan have made the FM6000 enumerate as 8086:155b.
 * Before that it will not be found and this returns FM_ERR.
 *
 * On success, d->pcie_regs points at a 32 MB window and every word in the
 * FM6000's address space is reachable at d->pcie_regs[word]. The ESCHED
 * block (0x002000-0x003fff) is ONLY reachable this way; the LBUS path
 * (d->regs, via the SCD's BAR1) kills the chip on any write there.
 *
 * Does not replace d->regs -- the LBUS path stays for all ordinary access.
 * Calling a second time is a no-op (returns FM_OK).
 */
int fm_attach_pcie(struct fm6000 *d);

/*
 * Enable Memory Space and Bus Master in the FM6000's PCI command register.
 *
 * After PCIe link training, the chip enumerates with command=0x0000 (both
 * bits clear), so BAR0 reads return 0xffffffff until this is called. Must be
 * called AFTER fm_attach_pcie() and BEFORE any DMA register access.
 *
 * Returns FM_OK on success, FM_ERR if the config file could not be opened.
 */
int fm_pcie_enable_command(struct fm6000 *d);
void fm_pcie_serr_reenable(void);
void fm_pcie_serr_disable(void);
void fm_pcie_dev_memspc_disable(void);
void fm_pcie_dev_memspc_enable(void);
void fm_pcie_clear_root_aer_errors(void);
void fm_pcie_disable_root_aer_cmd(void);
void fm_pcie_restore_root_aer_cmd(void);
int  fm_pcie_smi_global_disable(void);   /* install208: 1=disabled, 0=PMIO not found */
void fm_pcie_smi_global_restore(void);
int  fm_pcie_clear_bridge_status(void);
int  fm_pcie_clear_bridge_status_sysfs(void);
void fm_pcie_serr_reenable_sysfs(void);
void fm_pcie_wait_dllla_stable(int required_stable, int enable_serr_on_dllla);
int  fm_pcie_ep_disable_error_reporting(uint8_t bus, uint8_t dev, uint8_t func);
int fm_pcie_enable_portio(uint8_t bus, uint8_t dev, uint8_t func);

/*
 * Release the FM6000 PCIe BAR0 mapping (d->pcie_regs).
 *
 * Counterpart to fm_attach_pcie. Call after ESCHED writes are complete.
 * The LBUS mapping (d->regs) is unaffected. Safe to call when pcie_regs
 * is already NULL (no-op).
 */
void fm_detach_pcie(struct fm6000 *d);
int  fm_reprogram_bar_portio(struct fm6000 *d);     /* install204 */
int  fm_reprogram_bar_and_cmd_portio(struct fm6000 *d); /* install219 */
int  fm_read_bar0_portio(struct fm6000 *d, uint32_t *bar_lo, uint32_t *cmd); /* install237 */
int  fm_pcie_retrain_link(void);                    /* install242 */

/*
 * Poll FM6000 PCIe config-space vendor ID until valid or max_ms expires.
 * Safe to call when LBUS reads would stall (goes through root complex, not
 * the SCD LocalBus bridge).  Returns FM_OK when alive, FM_ERR on timeout.
 */
int fm_wait_pcie_alive(int max_ms);

/*
 * Set or clear the Link Disable bit (bit 4) in the upstream port's
 * (0000:00:04.0) PCIe Link Control register.  Pass disable=1 to suppress
 * pciehp slot events during FM6000 SerDes initialisation, disable=0 to
 * re-enable link training and allow pciehp to enumerate the endpoint once
 * Config Space is stable.  Returns FM_OK on success, FM_ERR if the upstream
 * port's config file could not be opened or has no PCIe capability.
 */
int fm_upstream_link_disable(int disable);
int fm_upstream_sbr(int assert);      /* 1=assert SBR/PERST#, 0=deassert */
int fm_pcie_sltctl_clear_hpie(void);  /* clear HPIE/PDCE/DLLSCE on upstream port */
int fm_wait_link_active(int max_ms);  /* poll Link Status until L0, max_ms timeout */
int fm_pcieport_bind(int bind);  /* 0=unbind, 1=bind pcieport from/to 0000:00:04.0 */

/*
 * Pulse the FM6000's hardware reset via the SCD's BAR0 reset registers.
 *
 * Call this when the chip is SILENT (PIN_STRAP reads 0). It opens SCD BAR0
 * separately, asserts bits 1,2,8 in resetSet (+0x4000), waits 10 ms, then
 * deasserts them in resetClear (+0x4010). After the call, wait ~100 ms for
 * the chip to come back, then call fm_clear_offbus() before trying again.
 *
 * Returns FM_OK on success, FM_ERR if the SCD BAR0 could not be opened or
 * is smaller than expected. Only valid when xport == FM_XPORT_LBUS.
 */
int fm_scd_reset_pulse(struct fm6000 *d);

/*
 * Pulse the FM6000 reset via /dev/mem at a known SCD BAR0 physical address,
 * without needing the SCD in sysfs. Use when PCIe2 has no kernel driver.
 * On a 7150S-52, bar0_phys is 0xe1000000.
 */
int fm_scd_reset_pulse_devmem(uintptr_t bar0_phys);

/* Register access by 32-bit WORD address, which is how the chip's own
 * documentation and every address in regs.h are expressed. */
int fm_rd(struct fm6000 *d, uint32_t word, uint32_t *out);
int fm_wr(struct fm6000 *d, uint32_t word, uint32_t val);

/*
 * Held by any thread writing chip configuration after start-up. Not for
 * performance and not optional: the words of a multi-word table entry pass
 * through ONE staging register shared by the whole chip and commit on the
 * last word, so two threads each writing an entry can commit each other's
 * halves. The packet DMA path does not need it.
 */
#include <pthread.h>
extern pthread_mutex_t fm_cfg_lock;

/* Access by BYTE offset into BAR0, for the packet DMA block -- the one region
 * that is addressed that way. Kept separate rather than making callers
 * multiply, because getting this wrong reads a different block and the chip
 * answers plausibly. */
int fm_rd_byte(struct fm6000 *d, uint32_t off, uint32_t *out);
int fm_wr_byte(struct fm6000 *d, uint32_t off, uint32_t val);

/*
 * Whether to confirm after every write that the chip is still on the bus.
 *
 * DEFAULTS ON, and during bring-up it should stay on: a write is precisely
 * what kills this chip, a write cannot report failure by itself, and without
 * the check a caller keeps writing into a device that stopped existing several
 * hundred registers ago. The eventual symptom names none of them, which is how
 * the prior work on this chassis lost days.
 *
 * The check is a sysfs read, on the order of tens of microseconds. That is
 * nothing against a bring-up sequence and everything against a bulk memory
 * fill -- the ECC initialisation alone is over a million words, where a check
 * per word turns a second into half a minute.
 *
 * So bulk writers turn it off, and OWE A CHECK AT THE END: write the burst,
 * call fm_check_offbus() once, and treat a positive as "some write in that
 * burst did it" rather than as a mystery. That trade is honest -- it gives up
 * knowing WHICH write, which for a uniform fill is not information anyone
 * wanted -- and it is not a trade any bring-up code should make.
 */
void fm_set_write_check(struct fm6000 *d, int on);

/*
 * Ask the bus, not the BAR, whether the chip is still there.
 *
 * Reads the device's PCI config space through sysfs. A live endpoint answers
 * its vendor ID; one that has gone fatal answers 0xffff to config reads too,
 * which is what separates "this register genuinely contains 0xffffffff" from
 * "there is no longer a chip". Returns 1 if off-bus, 0 if present, negative if
 * the question could not be asked.
 */
int fm_check_offbus(struct fm6000 *d);

/*
 * Is the chip answering? Transport-appropriate, and the only honest check on
 * the local bus.
 *
 * On FM_XPORT_PCIE this is fm_check_offbus(): ask config space.
 *
 * On FM_XPORT_LBUS there is no config space to ask -- the SCD is perfectly
 * healthy whatever the FM6000 is doing, and its BAR keeps answering. So this
 * reads PIN_STRAP, a hardware strap that reads 0x208 on this board whether the
 * chip is cold or forwarding, and reports the chip dead when it reads 0.
 *
 * Returns 1 if alive, 0 if not, negative if the question could not be asked.
 */
int fm_alive(struct fm6000 *d);

/* True once the chip has been seen off-bus. Cheap; does not touch hardware. */
static inline int fm_is_offbus(const struct fm6000 *d) { return d->offbus; }

/*
 * Forget that the chip was ever off-bus.
 *
 * The latch is sticky because on PCIe a dead endpoint stays dead. On the local
 * bus that is not true: a reset pulse brings the chip back, reliably and in
 * under a second, which makes an experiment that kills it cheap to recover
 * from. Call this after pulsing, and only then -- clearing the latch without
 * actually reviving the chip just restores the log flood it exists to prevent.
 */
void fm_clear_offbus(struct fm6000 *d);

/*
 * Declare the ECC bank memories initialised, unlocking access to them.
 *
 * Call this ONLY after they really have been, and never to get past the guard.
 * The guard is the cheapest protection this port has.
 */
void fm_bank_mark_initialised(struct fm6000 *d);

/*
 * Declare the documented cold boot run, unlocking the EPL block.
 *
 * Separate from fm_bank_mark_initialised() because the two facts are separate.
 * Measured on this board 2026-09-25: reading an EPL word after nothing but a
 * reset pulse takes the chip off the local bus, and reading the same word after
 * Table 4-1 steps 5-10 returns 0x00080000 with the chip still answering. The
 * ECC bank memories are NOT made safe by that -- they need the memory
 * initialisation in step 12, which is a different guard.
 *
 * fm_boot_cold() calls this itself on success. Nothing else should.
 */
void fm_boot_mark_done(struct fm6000 *d);

/*
 * Declare that the scheduler engine is running.
 *
 * Call this only on positive evidence that the ring is advancing -- the
 * engine having found a token it was asked to find -- and never because the
 * ring was merely programmed. The difference between those two is the
 * difference between configuring the egress scheduler and power-cycling the
 * switch.
 */
void fm_sched_mark_ready(struct fm6000 *d);

/*
 * Read a word the guard refuses, on purpose.
 *
 * ⚠ THIS TAKES THE CHIP OFF THE BUS WHEN THE GUARD IS RIGHT, WHICH IS MOST
 * OF THE TIME. It exists because bring-up has a question the guard cannot
 * answer: "is this block reachable yet?" is exactly the read the guard is
 * there to prevent, so testing whether a fix worked means being able to take
 * the hazard deliberately.
 *
 * Legitimate only from the probe, only with a reset pulse to hand, and never
 * from the daemon. The daemon has no reason to ask -- if a block is not
 * reachable it has nothing to do there.
 */
int fm_rd_hazardous(struct fm6000 *d, uint32_t word, uint32_t *out);
int fm_wr_hazardous(struct fm6000 *d, uint32_t word, uint32_t val);

/*
 * The watchdog's record of the chip resetting itself.
 *
 * ⚠ This is not a nicety. An uncorrectable SRAM error, a CRM access timeout or
 * a direct write to FATAL_CODE all make the watchdog reset the management
 * module and the core fabric -- and the chip comes back on the local bus by
 * itself, so a sequence that was wiped half way through still reports every
 * step ok. Measured on this board: Table 4-1 resets the chip eight times and
 * the scheduler ring init another thirty-seven. See regs.h.
 *
 * So: read the count before a sequence and after it, and treat any increase as
 * failure no matter what the sequence said. `readable` is 0 if the chip could
 * not be read at all, which is different from a count of zero.
 */
struct fm_fatal {
	uint32_t code;		/* FATAL_CODE: pending, not yet acted on */
	uint32_t last;		/* LAST_FATAL_CODE: what caused the last reset */
	uint32_t count;		/* FATAL_COUNT: resets since the CHIP_RESET_N pulse */
	int	 readable;
};

/*
 * A fill that does not run flat out.
 *
 * ⚠ THE RATE EXPLANATION THIS COMMENT ONCE GAVE IS WRONG. It said some
 * memories cannot take back-to-back writes, from twenty spaced writes to
 * MCAST_DEST_TABLE words 0..19 succeeding where a 64-word fill failed. That
 * comparison was confounded -- the fill also covered words 20..63 -- and
 * pacing does not fix it: 1 us per word still dies. What is actually measured
 * is a cumulative count boundary, exact and reproducible: a fill of 54 words
 * is free, 55 words is fatal, and single writes to words 53, 54 and 55 are all
 * free on their own. See hardware.md.
 *
 * `every` is how many words to write between barriers; 1 means a barrier after
 * every word. 0 behaves like fm_mem_fill().
 *
 * ⚠ A BARRIER PER WORD IS NOT ENOUGH, measured: 64 words and 1024 words into
 * MCAST_DEST_TABLE with `every` = 1 both still take the chip off the bus. An
 * mmio barrier is an ordering fence, not a delay, so whatever gap that memory
 * needs is longer than one. The twenty writes that did succeed were separate
 * process invocations, which is milliseconds apart -- so the working gap is
 * somewhere between "a barrier" and "a process start", and has not been
 * bisected. This exists as the primitive to bisect it with.
 */
int fm_mem_fill_paced(struct fm6000 *d, uint32_t base, uint32_t words,
		      uint32_t val, unsigned every);

int fm_fatal_read(struct fm6000 *d, struct fm_fatal *out);

/* Just the count, for the before/after idiom. Returns 0 if unreadable, which
 * is indistinguishable from a real zero on purpose -- a caller comparing two
 * samples wants a delta, and an unreadable chip has bigger problems. */
uint32_t fm_fatal_count(struct fm6000 *d);

/*
 * Write `val` into every word of a bank memory, so its ECC bits become valid.
 *
 * This is Table 4-1 step 12's "software writes memory manually", and it is the
 * one function entitled to write into a bank the guard is still refusing --
 * refusing reads of an uninitialised bank is the whole point of the guard, and
 * the way out of that state is to write the bank, so the writer cannot be
 * subject to it. It is deliberately the only bypass, and it is here rather than
 * exposed as a flag so there is exactly one of them.
 *
 * ⚠ WRITES, NOT READS. Writing a full 32-bit word stores data and ECC together
 * and is safe on an uninitialised bank; READING one is what raises the
 * uncorrectable error that takes the chip off the bus. Nothing here reads.
 *
 * The per-write bus check is turned off for the burst and restored after --
 * 393,216 words with a sysfs read each would take half a minute for
 * information nobody wants per word -- and one check is done at the end. So a
 * failure says "some write in this bank did it", which for a uniform fill is
 * all there is to know.
 *
 * Returns FM_OK, or FM_EOFFBUS if the chip left the bus during the fill.
 */
int fm_mem_fill(struct fm6000 *d, uint32_t base, uint32_t words, uint32_t val);

/* Whether a word address falls in a bank memory. Exposed so a tool can say
 * why it will not read something. */
int fm_is_bank(uint32_t word);

/*
 * Why this address is refused before the chip is initialised, or NULL if it is
 * not. Covers the bank memories and the registers that are hazardous to READ
 * -- which is not an empty set on this chip, and is the trap that catches
 * someone debugging, because reading more registers is the obvious thing to do
 * when something is wrong.
 */
const char *fm_hazard(const struct fm6000 *d, uint32_t word, int writing);

/*
 * ⚠ DIRECTION MATTERS, AND CONFLATING IT COSTS REAL WRITES.
 *
 * Some of these addresses are dangerous to READ and perfectly normal to
 * write: ESCHED 0x2000 off-buses a cold chip when read, and the vendor's own
 * boot writes it. Others are the reverse: 0x240036 and 0x260014 are measured
 * fatal to WRITE and have never been read. A guard that refuses both
 * directions for everything is safe in the sense that a brick is safe, and it
 * blocked the egress scheduler's first register until this was split.
 */

/* Human-readable name for a word address's block, for diagnostics. Returns a
 * static string; never NULL. */
const char *fm_block_name(uint32_t word);

/*
 * Write one word via the FM6000's own PCIe BAR0.
 *
 * d->pcie_regs MUST be non-NULL (i.e. fm_attach_pcie() must have succeeded).
 * Unlike fm_wr(), this path has no hazard check, no offbus latch, and no
 * per-write config-space poll. It is for the ESCHED block and other addresses
 * that the LBUS cannot write; callers must check the chip's health themselves.
 *
 * The __sync_synchronize() is a full MMIO write barrier (MFENCE on x86).
 */
/* FM6000_SKIP_PCIE_INLINE: defined by unit tests that provide their own
 * fm_wr_pcie so they can intercept PCIe writes without real hardware. */
#ifndef FM6000_SKIP_PCIE_INLINE
static inline void fm_wr_pcie(struct fm6000 *d, uint32_t word, uint32_t val)
{
	d->pcie_regs[word] = val;
	/*
	 * Compiler barrier only -- no mfence.
	 *
	 * On x86, stores to UC (uncacheable) MMIO are strongly ordered: the
	 * CPU issues them in program order with no buffering or reordering.
	 * An mfence would wait for the store TLP to be *accepted* by the PCIe
	 * link layer, which stalls indefinitely if the FM6000 is mid-reset
	 * (the chip self-resets 462 times during the boot sequence; each reset
	 * briefly takes the PCIe link down, and an mfence during that window
	 * spins until the link recovers -- measured 157+ seconds).
	 *
	 * The compiler barrier prevents the compiler from reordering stores;
	 * the x86 TSO memory model prevents the CPU from doing so for UC
	 * MMIO.  The write ordering required by ESCHED init (DRR_Q first,
	 * CFG_4 last) is therefore preserved without the stall.
	 *
	 * dma.c's dma_wr() keeps its own mfence because DMA runs in steady
	 * state (link stable) and the doorbell MUST be seen after ring writes.
	 */
	__asm__ volatile("" ::: "memory");
}
#else
/* Declaration for the test-supplied version. */
void fm_wr_pcie(struct fm6000 *d, uint32_t word, uint32_t val);
#endif

#endif /* NOSAIC_FM6000_PCI_H */
