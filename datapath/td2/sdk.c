/*
 * The SDK's view of the chip: soc_cm_device_vectors_t over our userspace BDE.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * WHY THIS IS THE SHAPE IT IS
 *
 * The SDK reaches the device through these vectors and nothing else. That is
 * the property the whole design rests on: fill in fourteen function pointers
 * and everything above them is unmodified vendor code, including the Trident2
 * MMU and LLS initialisation that hand-reproduction repeatedly failed to match
 * on this silicon. Chip initialisation is deliberately not ours to write.
 *
 * The sequence the SDK expects (include/soc/cmext.h:13,75,121):
 *
 *     soc_cm_init()                            once
 *     soc_cm_device_create(dev_id, rev_id, c)  -> unit number
 *     soc_cm_device_init(unit, &vectors)       installs these
 *
 * The cookie passed to device_create comes back in every vector as
 * dev->cookie (include/soc/cmtypes.h:47), which is how a vector with no
 * context of its own finds the BDE it belongs to. That matters because it is
 * the only per-device state these functions get: everything else about the
 * mapping lives in struct nosaic_bde.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bde.h"
#include "mmio.h"
#include "props.h"
#include "phy.h"
#include "sdk.h"
#include "tapbridge.h"

/* The SDK's own headers. Included last: they define types with names general
 * enough to collide with anything declared after them. */
#include <errno.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#include "tapbridge.h"
#include "l3sync.h"
#include "vlan.h"
#include "lag.h"
#include <sal/types.h>
#include <sal/core/boot.h>
#include <sal/appl/sal.h>
#include <sal/core/time.h>
#include <soc/cm.h>
#include <soc/cmext.h>
#include <soc/cmtypes.h>
#include <soc/error.h>
#include <bcm/init.h>
#include <bcm/port.h>
#include <soc/phyctrl.h>
#include <bcm/vlan.h>
#include <bcm/link.h>
#include <bcm/stat.h>
#include <bcm/error.h>
#include <shared/bsltypes.h>
#include <shared/bslext.h>

/* Bus and device type, from include/sal/types.h:269,283. A PCI-attached switch
 * chip -- stated rather than defaulted, because the SDK selects access paths
 * from it and a wrong value here fails much further downstream. */
#define NOSAIC_BUS_TYPE (SAL_PCI_DEV_TYPE | SAL_SWITCH_DEV_TYPE)

static struct nosaic_bde *bde_of(soc_cm_dev_t *dev)
{
	return (struct nosaic_bde *)dev->cookie;
}

/*
 * Register access.
 *
 * addr is a byte offset into BAR0. It is bounds-checked on every access rather
 * than trusted: this is the path every register read and write in the SDK
 * takes, an out-of-range offset is a wild access into whatever follows the
 * mapping, and the cost of checking is nothing next to the cost of not.
 */
static uint32 nosaic_read(soc_cm_dev_t *dev, uint32 addr)
{
	struct nosaic_bde *b = bde_of(dev);

	if ((size_t)addr + 4 > b->bar_len) {
		fprintf(stderr, "nosd-td2: read past BAR0: %#x\n", addr);
		return 0xffffffff;
	}
	return nosaic_mmio_rd32((volatile char *)b->bar + addr);
}

static void nosaic_write(soc_cm_dev_t *dev, uint32 addr, uint32 data)
{
	struct nosaic_bde *b = bde_of(dev);

	if ((size_t)addr + 4 > b->bar_len) {
		fprintf(stderr, "nosd-td2: write past BAR0: %#x\n", addr);
		return;
	}
	nosaic_mmio_wr32((volatile char *)b->bar + addr, data);
}

/*
 * 64-bit register access.
 *
 * Some registers are 64 bits wide and the SDK reaches them through these
 * rather than through two 32-bit accesses -- which would not be equivalent on
 * a device where reading the low half latches the high one.
 */
static uint64 nosaic_read64(soc_cm_dev_t *dev, uint32 addr)
{
	struct nosaic_bde *b = bde_of(dev);

	if ((size_t)addr + 8 > b->bar_len) {
		fprintf(stderr, "nosd-td2: 64-bit read past BAR0: %#x\n", addr);
		return ~(uint64)0;
	}
	return *(volatile uint64 *)((volatile char *)b->bar + addr);
}

static void nosaic_write64(soc_cm_dev_t *dev, uint32 addr, uint64 data)
{
	struct nosaic_bde *b = bde_of(dev);

	if ((size_t)addr + 8 > b->bar_len) {
		fprintf(stderr, "nosd-td2: 64-bit write past BAR0: %#x\n", addr);
		return;
	}
	*(volatile uint64 *)((volatile char *)b->bar + addr) = data;
}

/* PCI configuration space, through sysfs rather than port I/O. */
static uint32 nosaic_pci_conf_read(soc_cm_dev_t *dev, uint32 addr)
{
	return nosaic_bde_cfg_read(bde_of(dev), addr);
}

static void nosaic_pci_conf_write(soc_cm_dev_t *dev, uint32 addr, uint32 data)
{
	nosaic_bde_cfg_write(bde_of(dev), addr, data);
}

/*
 * DMA memory.
 *
 * Drawn from the region reserved on the kernel command line and mapped through
 * /dev/mem, so it is physically contiguous -- which a pagemap walk over
 * ordinary anonymous memory cannot guarantee, and the SDK needs for a pool
 * rather than for one descriptor at a time.
 */
static void *nosaic_salloc(soc_cm_dev_t *dev, int size, const char *name)
{
	return sal_dma_alloc((unsigned int)size, (char *)name);
}

static void nosaic_sfree(soc_cm_dev_t *dev, void *ptr)
{
	sal_dma_free(ptr);
}

/*
 * Cache maintenance: nothing to do.
 *
 * x86 DMA is coherent, so there is no flush or invalidate to issue. Returning
 * success is correct here and would be a silent lie on an architecture where
 * it is not -- which is why it says so rather than being an empty function
 * someone later assumes was a stub.
 */
static int nosaic_sflush(soc_cm_dev_t *dev, void *addr, int length)
{
	return 0;
}

static int nosaic_sinval(soc_cm_dev_t *dev, void *addr, int length)
{
	return 0;
}

/*
 * Address translation.
 *
 * The DMA region sits at a known physical address and is mapped in one piece,
 * so translation is a base plus an offset in both directions. A pointer
 * outside the region is a bug in the caller and is reported rather than
 * translated into a plausible-looking address that would corrupt memory
 * somewhere else.
 */
static sal_paddr_t nosaic_l2p(soc_cm_dev_t *dev, void *addr)
{
	struct nosaic_bde *b = bde_of(dev);
	size_t off;

	if (addr == NULL)
		return 0;
	off = (size_t)((char *)addr - (char *)b->dma);
	if (off >= b->dma_len) {
		fprintf(stderr, "nosd-td2: l2p of %p, which is not in the DMA region\n", addr);
		return 0;
	}
	return (sal_paddr_t)(b->dma_phys + off);
}

static void *nosaic_p2l(soc_cm_dev_t *dev, sal_paddr_t addr)
{
	struct nosaic_bde *b = bde_of(dev);
	uint64_t off;

	if (addr == 0)
		return NULL;
	off = (uint64_t)addr - b->dma_phys;
	if (off >= b->dma_len) {
		fprintf(stderr, "nosd-td2: p2l of %#llx, which is not in the DMA region\n",
			(unsigned long long)addr);
		return NULL;
	}
	return (char *)b->dma + off;
}

/*
 * Interrupts, through uio_pci_generic.
 *
 * This used to return -1 and say so plainly, and the SDK fell back to its
 * polling thread. That was the right call during bring-up -- an interrupt path
 * is one more thing that can be wrong while the question is still whether the
 * chip initialises at all -- and it stopped being the right call once the cost
 * was measured. Polling holds a core permanently and still delivers about
 * twenty packets a second to the CPU, and no configuration fixes it:
 * sal_usleep busy-waits below 2*SECOND_USEC/HZ, so polled_irq_delay either
 * spins or polls fifty times a second.
 *
 * A blocking read() on /dev/uioN costs nothing while the chip is quiet and
 * wakes immediately when it is not.
 *
 * The thread is a SAL thread rather than a bare pthread because the handler it
 * calls is the SDK's own ISR and uses SAL primitives; a thread the SAL does not
 * know about is not a context those may be used from.
 */
static struct {
	struct nosaic_bde *bde;
	soc_cm_isr_func_t  handler;
	void              *data;
	volatile int       stop;
	int                running;
} irq_ctx;

static void nosaic_irq_thread(void *unused)
{
	COMPILER_REFERENCE(unused);

	/* Armed before the first wait, not after: uio_pci_generic masks INTx in
	 * its own handler, and the chip may already have an interrupt pending
	 * from initialisation. Waiting first would block on an interrupt that
	 * has already happened. */
	nosaic_bde_irq_arm(irq_ctx.bde);

	while (!irq_ctx.stop) {
		if (nosaic_bde_irq_wait(irq_ctx.bde) != 0) {
			if (irq_ctx.stop)
				break;
			continue;
		}
		if (irq_ctx.handler)
			irq_ctx.handler(irq_ctx.data);
		nosaic_bde_irq_arm(irq_ctx.bde);
	}
	irq_ctx.running = 0;
	sal_thread_exit(0);
}

static int nosaic_interrupt_connect(soc_cm_dev_t *dev,
				    soc_cm_isr_func_t handler, void *data)
{
	struct nosaic_bde *b = bde_of(dev);
	sal_thread_t t;

	if (b == NULL)
		return -1;
	if (nosaic_bde_irq_open(b) != 0) {
		/* Not bound to uio_pci_generic. Say so and refuse, rather than
		 * reporting success and installing nothing -- the SDK's fallback
		 * to polling is a decision it should get to make. */
		fprintf(stderr, "nosd-td2: no /dev/uio for %s; the device is not "
			"bound to uio_pci_generic, so interrupts are unavailable\n",
			b->bdf);
		return -1;
	}

	irq_ctx.bde     = b;
	irq_ctx.handler = handler;
	irq_ctx.data    = data;
	irq_ctx.stop    = 0;
	irq_ctx.running = 1;

	t = sal_thread_create("nosaicIRQ", SAL_THREAD_STKSZ, 50,
			      nosaic_irq_thread, NULL);
	if (t == SAL_THREAD_ERROR) {
		irq_ctx.running = 0;
		fprintf(stderr, "nosd-td2: could not start the interrupt thread\n");
		return -1;
	}
	printf("  interrupts connected (uio)\n");
	return 0;
}

static int nosaic_interrupt_disconnect(soc_cm_dev_t *dev)
{
	irq_ctx.stop = 1;
	return 0;
}

/*
 * Configuration properties.
 *
 * This is Broadcom's config.bcm mechanism seen from the inside: port maps,
 * per-port settings, feature overrides. NULL means "not set", which the SDK
 * reads as "use the default for this chip".
 *
 * The answers come from a file the board supplies, not from this code. A port
 * map is a fact about how one switch is wired, and every board with this ASIC
 * wires it differently -- compiling one in would make the thing that must vary
 * per board the one thing that cannot.
 */
static char *nosaic_config_var_get(soc_cm_dev_t *dev, const char *name)
{
	/* ⚠ RESOLVE THE UNIT SUFFIX, OR A REAL SWITCH'S CONFIGURATION IS INERT.
	 *
	 * The SDK asks for "portmap_1" and config.bcm spells it "portmap_1.0".
	 * Its own configuration layer bridges that; ours is the configuration
	 * layer here, so it has to. Without this the chip initialises on its
	 * built-in defaults with every property loaded, counted and unread --
	 * which is not a port map that is wrong, it is a port map that is
	 * absent while the console says it was loaded.
	 *
	 * Unit 0 because this daemon creates exactly one device, and the SDK
	 * asks these questions while creating it -- before there is a unit
	 * number to be had from anywhere else.
	 */
	(void)dev;
	/* The SDK's own prototype is not const-correct; the value is not
	 * modified, and casting here keeps that fact in one place. */
	return (char *)nosaic_props_get_unit(name, 0);
}

/*
 * The SDK's own log, sent to stderr.
 *
 * Worth doing before anything else. Every failure inside the SDK reports
 * itself through here first and then returns a small negative number, so
 * without a sink the caller gets the number and none of the sentence that
 * explains it -- which is the difference between "soc_attach returned -4" and
 * being told which parameter it objected to.
 */
static int nosaic_bsl_out(bsl_meta_t *meta, const char *fmt, va_list args)
{
	return vfprintf(stderr, fmt, args);
}

/*
 * Warnings and worse by default; everything with NOSAIC_SDK_VERBOSE set.
 *
 * This let everything through, and on a box that stays up it is not a logging
 * preference, it is a leak. Measured on the 7050SX2: 176 KB/s, continuously,
 * into /var/log/nosd.log. That board RAM-boots -- /mnt/data is a tmpfs -- so
 * the log had eaten all 1.9 GB of it and the root overlay was at 100% full,
 * which is where writes to /etc start returning I/O errors and everything else
 * starts behaving strangely. 15 GB a day refills it in about three hours.
 *
 * nosd-tdp has had this filter since its own log reached 2.8 million lines in a
 * single run; it was never brought back here. Same hook, same environment
 * variable, so a board being brought up loses nothing: NOSAIC_SDK_VERBOSE=1
 * restores every message exactly.
 *
 * bslSeverityWarn is 3, and lower numbers are more severe.
 */
static int nosaic_bsl_check(bsl_packed_meta_t meta)
{
	static int verbose = -1;

	if (verbose < 0)
		verbose = getenv("NOSAIC_SDK_VERBOSE") != NULL;
	if (verbose)
		return 1;
	return BSL_SEVERITY_GET(meta) <= bslSeverityWarn;
}

static void nosaic_bsl_start(void)
{
	bsl_config_t cfg;

	bsl_config_t_init(&cfg);
	cfg.out_hook = nosaic_bsl_out;
	cfg.check_hook = nosaic_bsl_check;
	if (bsl_init(&cfg) < 0)
		fprintf(stderr, "nosd-td2: could not start the SDK log; "
			"failures below will be numbers without sentences\n");
}

int nosaic_sdk_attach(struct nosaic_bde *b, uint16 dev_id, uint16 rev_id)
{
	soc_cm_device_vectors_t v;
	int unit, rv;

	/* The SAL DMA hooks carry no device context, so the BDE they draw from
	 * is set before anything in the SDK can call them. */
	nosaic_bde_set_sal_device(b);
	nosaic_bsl_start();

	/*
	 * The SDK's own abstraction layer, before anything that uses it.
	 *
	 * Nothing above works without this and the failure is not obviously
	 * related: soc_cm_init and soc_attach both complete, and soc_init then
	 * dies on an assertion deep in the lock implementation --
	 *
	 *   Assertion failed: (sl) at src/sal/core/unix/sync.c:972
	 *
	 * because a spinlock it takes was never created. The SDK's own startup
	 * does this first (systems/linux/user/common/socdiag.c:263) and so must
	 * anything else that drives it.
	 */
	if (sal_core_init() < 0) {
		fprintf(stderr, "nosd-td2: sal_core_init failed\n");
		return -1;
	}
	if (sal_appl_init() < 0) {
		fprintf(stderr, "nosd-td2: sal_appl_init failed\n");
		return -1;
	}

	if (soc_cm_init() < 0) {
		fprintf(stderr, "nosd-td2: soc_cm_init failed\n");
		return -1;
	}

	unit = soc_cm_device_create(dev_id, rev_id, b);
	if (unit < 0) {
		fprintf(stderr, "nosd-td2: soc_cm_device_create(%#x, %#x) failed: %d\n"
			"  the SDK does not recognise this device id, or was built "
			"without support for it\n", dev_id, rev_id, unit);
		return -1;
	}

	memset(&v, 0, sizeof(v));
	v.init                 = 1;
	v.bus_type             = NOSAIC_BUS_TYPE;
	v.big_endian_pio       = 0;
	v.big_endian_packet    = 0;
	v.big_endian_other     = 0;
	v.config_var_get       = nosaic_config_var_get;
	v.interrupt_connect    = nosaic_interrupt_connect;
	v.interrupt_disconnect = nosaic_interrupt_disconnect;
	v.read                 = nosaic_read;
	v.write                = nosaic_write;
	v.pci_conf_read        = nosaic_pci_conf_read;
	v.pci_conf_write       = nosaic_pci_conf_write;
	v.salloc               = nosaic_salloc;
	v.sfree                = nosaic_sfree;
	v.sflush               = nosaic_sflush;
	v.sinval               = nosaic_sinval;
	v.l2p                  = nosaic_l2p;
	v.p2l                  = nosaic_p2l;
	v.read64               = nosaic_read64;
	v.write64              = nosaic_write64;

	/*
	 * This is where the SDK takes over. soc_cm_device_init installs the
	 * vectors and then calls soc_attach (src/soc/common/cm.c), which is chip
	 * initialisation proper -- so a failure here can be a rejected vector
	 * table or anything in the entire bring-up sequence behind it.
	 *
	 * The return code is therefore the whole diagnosis, and throwing it away
	 * to print "failed" leaves nothing to work from. SOC_E_PARAM means a
	 * vector this build requires is missing; anything else came from the
	 * attach.
	 */
	rv = soc_cm_device_init(unit, &v);
	if (rv < 0) {
		fprintf(stderr, "nosd-td2: soc_cm_device_init(unit %d) returned %d (%s)\n",
			unit, rv, soc_errmsg(rv));
		fprintf(stderr, "  this is either a rejected vector table or a failure "
			"inside soc_attach; the SDK log above says which\n");
		return -1;
	}
	return unit;
}

/*
 * Finish bringing the chip up, and survey its ports.
 *
 * soc_attach leaves the device initialised but not running. The rest of the
 * sequence is the SDK's own, in the order its diagnostic shell uses
 * (src/appl/diag/dev.c:202, src/appl/diag/shell.c:4836):
 *
 *     soc_init(unit)                     the SOC layer
 *     bcm_attach(unit, "esw", NULL, 0)   the BCM layer for a switch device
 *     bcm_init(unit)                     the software layer above it
 *
 * "esw" is the driver family for every Ethernet switch device in this SDK, the
 * Trident2 included; the alternatives in that switch statement are for
 * Tomahawk3.
 */
/*
 * soc_init is declared here rather than by including <soc/drv.h>.
 *
 * That header is written for the SDK's own translation units and needs the
 * generated per-chip register database -- SOC_MAX_NUM_BLKS, NUM_SOC_REG and
 * the rest -- which only exists once the SDK's full chip-selection defines are
 * in scope. Pulling that in to reach one function would mean replicating the
 * SDK's build configuration here and keeping it in step, which is a larger and
 * more fragile dependency than the declaration itself.
 *
 * The signature is from include/soc/drv.h:6537. If it ever changes the linker
 * will not notice, which is the cost of doing it this way and the reason it is
 * confined to this one function.
 */
extern int soc_init(int unit);
extern int soc_reset_init(int unit);
extern int soc_misc_init(int unit);
extern int soc_mmu_init(int unit);

/*
 * Bring the SOC layer up, resetting the chip on the way.
 *
 * soc_reset_init rather than soc_init, and the difference is the whole
 * problem. Both call soc_do_init (src/soc/common/drv.c:361,489); soc_init
 * passes FALSE for the reset argument and soc_reset_init passes TRUE.
 *
 * soc_init therefore initialises a chip it assumes is already reset. On a
 * switch running the vendor OS, or one where the SDK's kernel BDE loaded, that
 * assumption holds. Here nothing has ever reset this chip: NOSaic released it
 * from the board controller's reset and mapped it, and no kernel driver is
 * bound to it at all. Its pipeline blocks are still held.
 *
 * The symptom was that everything appeared to work and nothing answered.
 * soc_init returned success after twenty-six thousand lines of initialisation,
 * and then the first table write in bcm_attach got no SBUS acknowledgement --
 * which reads as broken silicon or a bad port map. Two independent paths
 * agreeing that blocks were silent is what pointed here: S-Channel found no
 * block answering either, before and after soc_init alike.
 */
int nosaic_sdk_soc_init(int unit)
{
	int rv;

	rv = soc_reset_init(unit);
	if (rv < 0) {
		fprintf(stderr, "nosd-td2: soc_reset_init(%d) returned %d (%s)\n",
			unit, rv, soc_errmsg(rv));
		return -1;
	}
	return 0;
}

int nosaic_sdk_bcm_init(int unit)
{
	int rv;

	/*
	 * Two SOC-layer steps come between the chip reset and the BCM layer, and
	 * skipping them is why port probing failed with "Feature not initialized":
	 * the ports were probed against a device whose memory bounds and MMU had
	 * never been set up.
	 *
	 *   soc_misc_init  populates the memory-state index bounds
	 *   soc_mmu_init   _soc_trident2_mmu_init and soc_td2_lls_init -- the
	 *                  Trident2 MMU and link-list scheduler, and precisely the
	 *                  sequences that hand-reproduction failed to match on
	 *                  this silicon. Running the vendor's own is the reason
	 *                  the BDE exists.
	 */
	printf("  soc_misc_init...\n");
	rv = soc_misc_init(unit);
	if (rv < 0) {
		fprintf(stderr, "nosd-td2: soc_misc_init(%d) returned %d (%s)\n",
			unit, rv, soc_errmsg(rv));
		return -1;
	}

	printf("  soc_mmu_init...\n");
	rv = soc_mmu_init(unit);
	if (rv < 0) {
		fprintf(stderr, "nosd-td2: soc_mmu_init(%d) returned %d (%s)\n",
			unit, rv, soc_errmsg(rv));
		return -1;
	}

	/*
	 * type MUST be NULL. bcm_attach selects the driver family itself from the
	 * SOC_IS_* macros and falls through to "esw" for this chip. Passing a
	 * name here is how it gets rejected -- and "esw" happening to be the right
	 * family did not save it, because the last argument matters too: it is
	 * the remote unit, and it is the unit itself, not zero.
	 */
	printf("  bcm_attach...\n");
	rv = bcm_attach(unit, NULL, NULL, unit);
	if (rv < 0) {
		fprintf(stderr, "nosd-td2: bcm_attach(%d) returned %d (%s)\n",
			unit, rv, bcm_errmsg(rv));
		return -1;
	}

	printf("  bcm_init...\n");
	rv = bcm_init(unit);
	if (rv < 0) {
		fprintf(stderr, "nosd-td2: bcm_init(%d) returned %d (%s)\n",
			unit, rv, bcm_errmsg(rv));
		return -1;
	}
	/*
	 * Counter collection, which nothing was starting.
	 *
	 * bcm_stat_get reads a software cache that the SDK's counter thread
	 * fills; without bcm_stat_init that thread never runs and every counter
	 * on every port reads zero. That is the worst possible failure for a
	 * diagnostic, because zero is also what a genuinely idle port reads --
	 * so the numbers looked like an answer and were not one. On this board
	 * it cost a diagnosis: a 40G port carrying nothing and a 10G port
	 * carrying pings reported identical counters, and the 10G port was the
	 * control that proved the counters wrong rather than the port right.
	 *
	 * bcm_init does not do this. The SDK's own diag shell calls it
	 * separately, which is easy to miss when the init sequence is assembled
	 * by hand.
	 */
	printf("  bcm_stat_init...\n");
	rv = bcm_stat_init(unit);
	if (rv < 0)
		fprintf(stderr, "nosd-td2: bcm_stat_init(%d) returned %d (%s); "
			"port counters will read zero\n", unit, rv, bcm_errmsg(rv));

	printf("  init complete\n");
	return 0;
}

/*
 * Report every port the chip believes it has, and whether it has link.
 *
 * This is the measurement the port map needs. The configured map satisfies the
 * chip's constraints but says nothing about which physical lane reaches which
 * front-panel cage -- and link is a fact the chip reports rather than one
 * anybody has to be told. A cage with a cable in it lights up; the logical
 * port that reports it is the one wired to that cage.
 */
/* How long to wait for link after enabling ports. */
#define LINK_SETTLE_SECONDS 8

/* How long to count for. Long enough that a neighbour sending periodic
 * protocol traffic -- OSPF hellos every 10 s, say -- is certain to appear. */
#define COUNT_SECONDS 25

static uint64 stat_of(int unit, bcm_port_t port, bcm_stat_val_t t)
{
	uint64 v = 0;

	if (bcm_stat_get(unit, port, t, &v) < 0)
		return 0;
	return v;
}

/*
 * What a linked port has actually received and sent.
 *
 * This is the measurement polarity exists for. A link comes up whether or not
 * the lane is inverted -- inverting a 64b/66b stream turns the sync header 01
 * into 10, which is also legal -- so "UP" says nothing about whether frames
 * arrive intact. Only the counters do:
 *
 *   good packets rising, errors flat   the lane is the right way round
 *   errors rising, or nothing at all   it is not, whatever the link says
 *
 * The far end has to be sending something, which on a live network it always
 * is; a silent neighbour looks the same as a broken one here and the totals
 * being zero is reported rather than glossed.
 */
struct pcounters {
	uint64 rxpkt, rxoct, rxerr, crc, txpkt;
};

static void sample(int unit, bcm_port_t port, struct pcounters *c)
{
	c->rxpkt = stat_of(unit, port, snmpIfInUcastPkts);
	c->rxoct = stat_of(unit, port, snmpIfInOctets);
	c->rxerr = stat_of(unit, port, snmpIfInErrors);
	c->crc   = stat_of(unit, port, snmpEtherStatsCRCAlignErrors);
	c->txpkt = stat_of(unit, port, snmpIfOutUcastPkts);
}

/*
 * What a linked port received over an interval.
 *
 * Deltas rather than totals, because totals taken moments after a chip reset
 * say almost nothing: the link is still coming up, the neighbour has just seen
 * its own port bounce, and a handful of CRC errors during that is ordinary. It
 * is whether errors keep arriving that distinguishes a lane that is the wrong
 * way round from one that merely started badly.
 *
 * This is the measurement polarity exists for. A link comes up whether or not
 * the lane is inverted -- inverting a 64b/66b stream turns the sync header 01
 * into 10, which is also legal -- so "UP" says nothing about whether frames
 * arrive intact. Only the counters do.
 */
static void report_delta(bcm_port_t port, const struct pcounters *a,
			 const struct pcounters *b, int secs)
{
	unsigned long long dpkt = b->rxpkt - a->rxpkt;
	unsigned long long doct = b->rxoct - a->rxoct;
	unsigned long long derr = b->rxerr - a->rxerr;
	unsigned long long dcrc = b->crc - a->crc;
	unsigned long long dtx  = b->txpkt - a->txpkt;

	printf("         over %ds: rx %llu pkts / %llu octets, %llu errors, "
	       "%llu CRC; tx %llu pkts\n", secs, dpkt, doct, derr, dcrc, dtx);

	if (doct == 0)
		printf("         nothing arrived. Either the neighbour is silent, or\n"
		       "         this lane receives nothing intelligible at all.\n");
	else if (derr > 0 || dcrc > 0)
		printf("         STILL ERRORING: frames keep arriving damaged. On this\n"
		       "         board that is what a wrong RX polarity looks like --\n"
		       "         the link is up and the content is not.\n");
	else
		printf("         clean: %llu frames arrived intact, so this lane is the\n"
		       "         right way round.\n", dpkt);
}
/* Is this MAC interface one a 40G cage can actually run on?
 *
 * The list is every 40G attachment the SDK names, fibre and copper, because
 * which one is right depends on the optic in the cage and not on us. XGMII is
 * deliberately absent: it is the 10-Gigabit interface, and setting it here is
 * what kept every cage on this board dark.
 */
static int if_is_40g(bcm_port_if_t f)
{
	switch (f) {
	case BCM_PORT_IF_XLAUI:
	case BCM_PORT_IF_XLAUI2:
	case BCM_PORT_IF_CR4:
	case BCM_PORT_IF_SR4:
	case BCM_PORT_IF_LR4:
	case BCM_PORT_IF_KR4:
	case BCM_PORT_IF_CAUI:
		return 1;
	default:
		return 0;
	}
}

/*
 * A 40G port needs its interface and speed set through the API, not merely
 * declared in the port map.
 *
 * The map's ":40" tells the SDK how many lanes the port owns. It does not
 * bring the port up at 40G: port_init_speed and its friends configure a
 * default that suits the 10G cages, and a QSFP cage left on that default
 * enables, is polled by linkscan, and never links -- with no error anywhere,
 * because nothing failed.
 *
 * The sequence is EdgeNOS's, verified on a BCM56855 where it took a 40G uplink
 * to PCS lock: interface XGMII, speed 40000, full duplex, autoneg off because
 * an SR4 optic does not negotiate.
 *
 * Applied only to ports the map declares as 40G. The 10G cages reach link on
 * the property defaults, and there is no reason to touch what works.
 */
static int port_is_40g(int unit, int port)
{
	char key[32];
	const char *v;

	snprintf(key, sizeof(key), "portmap_%d", port);
	v = nosaic_props_get_unit(key, unit);
	if (v == NULL)
		return 0;
	v = strchr(v, ':');
	return v != NULL && atoi(v + 1) == 40;
}

static void bring_up_40g(int unit, bcm_port_t port)
{
	int rv, smax = 0, nlanes = 0;
	bcm_pbmp_t lanes;

	/* What the SDK thinks this port is, before we ask it for anything.
	 *
	 * speed_max tells us whether the port has four lanes or one: a TD2+
	 * XLPORT macro reports 40000 for a port that owns its whole macro and
	 * 10000 for one lane of a breakout. That is the difference between "the
	 * port map gave it four lanes and something else refuses 40G" and "the
	 * port map never gave it four lanes", which look identical from a
	 * failed speed_set.
	 */
	if (bcm_port_speed_max(unit, port, &smax) != BCM_E_NONE)
		smax = -1;
	BCM_PBMP_CLEAR(lanes);
	if (bcm_port_subsidiary_ports_get(unit, port, &lanes) == BCM_E_NONE)
		BCM_PBMP_COUNT(lanes, nlanes);

	/*
	 * What the port can actually do, as opposed to what it is configured to
	 * allow. BCM_E_PARAM from bcm_port_speed_set is an ability check, and
	 * ability and speed_max are different things -- speed_max is a
	 * configured ceiling, ability is what the PHY reports it can negotiate.
	 * They can disagree, and that gap is where a 40G-capable port that
	 * refuses 40G hides.
	 */
	{
		bcm_port_ability_t ab;

		if (bcm_port_ability_local_get(unit, port, &ab) == BCM_E_NONE)
			printf("port %d: speed_max=%d subsidiary=%d ability fd=0x%x hd=0x%x "
			       "intf=0x%x\n", port, smax, nlanes,
			       (unsigned)ab.speed_full_duplex, (unsigned)ab.speed_half_duplex,
			       (unsigned)ab.interface);
		else
			printf("port %d: speed_max=%d subsidiary=%d ability unavailable\n",
			       port, smax, nlanes);
	}

	/*
	 * The board's own bring-up, applied ONLY where the chip disagrees.
	 *
	 * ⚠ THIS FUNCTION USED TO DO NOTHING, AND THAT COST A LINK.
	 *
	 * It once forced interface, speed, duplex and autoneg on every 40G port
	 * unconditionally, and on the SIBLING board that was actively harmful:
	 * bcm_port_interface_set and bcm_port_speed_set take the XLPORT MAC
	 * through reset to apply a change, so applying a change a port already
	 * had left both its 40G ports linked at the PCS and deaf at the MAC.
	 * The cure was to stop setting anything at all.
	 *
	 * That cure was then imported to this board, where it is wrong. The
	 * predecessor's notes are explicit that the full sequence -- probe,
	 * interface, speed, duplex, autoneg, enable, linkscan -- "has only ever
	 * been run against port 61", and port 61 is the one cage here that
	 * reaches a neighbour the chip's own defaults cannot satisfy. Left
	 * alone, it locks onto the far end's light and reports up at 40000
	 * while the far end reports no link at all: a remote fault with a clean
	 * local receive.
	 *
	 * So: read first, write only on a genuine mismatch. That is the end
	 * state the working configuration reaches, without the re-apply that
	 * broke the sibling -- a port the chip already configured correctly is
	 * still not touched, because nothing differs to write.
	 */
	{
		bcm_port_if_t have_if;
		int have_speed = 0, have_duplex = 0, have_an = 0, wrote = 0;
		int want_cr4;

		/*
		 * ⚠ DO NOT bcm_port_probe A CAGE HERE. IT UNDOES THE FIRMWARE.
		 *
		 * This used to probe each cage first, on the reasoning that the
		 * board's working configuration probes as the first step of its
		 * per-port bring-up and that a probe is cheap and idempotent.
		 * Neither half survives contact with an external PHY that runs
		 * microcode.
		 *
		 * A BCM84328 has no firmware of its own until the SDK downloads
		 * it, and the download is a BROADCAST sequence over MDIO -- setup,
		 * enable, load, end -- run once for the whole chip, with every
		 * participating PHY held in broadcast mode for the duration.
		 * Probing a port re-initialises its PHY, and re-initialising one
		 * BCM84328 re-runs that sequence for that port alone. Six probes,
		 * six single-port broadcasts, after the chip-wide one had already
		 * run:
		 *
		 *   entered soc_phyctrl_mdio_ucode_bcst: unit 0, pbmp 0x1ff..ffe
		 *   entered soc_phyctrl_mdio_ucode_bcst: unit 0, pbmp 0x2000000000000
		 *   ... one per cage, bits 49 53 57 61 65 69 ...
		 *
		 * and never, anywhere in the log, the driver's own
		 * "PHY84328 Firmware revID=0x...". The part answers MDIO, reports
		 * its device ID out of hardwired registers, and reads zero for
		 * every register that firmware is supposed to populate -- signal
		 * detect included. The visible result is a cage that configures
		 * cleanly, reports SR4 and 40000, transmits well enough that the
		 * far end links, and never receives.
		 *
		 * The probe is not idempotent on a part that has to be told who it
		 * is. Leave the chip-wide download alone.
		 */

		/*
		 * ⚠ XGMII IS THE 10-GIGABIT INTERFACE. DO NOT SET IT ON A 40G CAGE.
		 *
		 * This used to read `have_if != BCM_PORT_IF_XGMII` and force XGMII,
		 * which is the right shape -- write only on a genuine mismatch --
		 * against the wrong target. On this board the chip brings a cage up
		 * as SR4 (28), which is correct and is what serdes_fiber_pref_<port>
		 * in the port map asks for, and every cage was then rewritten to a
		 * 10G interface. The visible result was a cage that configured
		 * cleanly, reported speed 40000, and never linked:
		 *
		 *     port 69: interface 28 -> XGMII (rv 0)
		 *     port 69: 40G cage, speed 40000, 1 setting(s) applied
		 *     2 of 54 ports have link.          <- both of them copper
		 *
		 * A 40G cage wants a 40G interface and the chip has already chosen
		 * one from the port map's ":40". Any of these is right and none of
		 * them is ours to second-guess; the sibling board reached the same
		 * conclusion the hard way and stopped writing this at all.
		 */
		/*
		 * ⚠ THE CHIP'S OWN "ALREADY 40G" DEFAULT IS SR4, EVEN FOR A
		 * CAGE WIRED WITH A DAC.
		 *
		 * The comment above is correct for every cage with an SR4/AOC
		 * optic -- SR4 (28) is what the chip brings a cage up as, and
		 * leaving it alone is right. It stops being right for a cage
		 * that is permanently wired with a passive copper DAC: the chip
		 * still defaults to SR4 there too (confirmed live: port 49
		 * reads "interface 28 is 40G already, left alone" at boot, on
		 * a cage that only ever carries a DAC), and SR4 on a DAC cage
		 * is a real mismatch that the "already 40G" check cannot see,
		 * because SR4 passes if_is_40g().
		 *
		 * There is no live module/medium read in this driver to settle
		 * CR4 vs SR4 per cage automatically (that is what NX-OS's own,
		 * richer driver does -- its `show interface transceiver`
		 * correctly names the DAC and the chip there runs that same
		 * cage as CR4). Short of porting that detection, which port is
		 * wired which way is a fact about this board's cabling, not
		 * about the silicon, so it is declared the same way the
		 * retimer tuning and the port map itself are: a property this
		 * board's own config supplies, not a default this code guesses
		 * at. `qsfp_cr4_<port>=1` means "this cage is a DAC; put it in
		 * CR4 even if the chip is already satisfied with SR4."
		 */
		{
			char key[32];
			snprintf(key, sizeof(key), "qsfp_cr4_%d", port);
			want_cr4 = nosaic_props_get_unit(key, unit) != NULL;
		}

		if (bcm_port_interface_get(unit, port, &have_if) == BCM_E_NONE &&
		    (!if_is_40g(have_if) ||
		     (want_cr4 && have_if != BCM_PORT_IF_CR4))) {
			bcm_port_if_t want = want_cr4 ? BCM_PORT_IF_CR4 : BCM_PORT_IF_SR4;
			/* Not a 40G interface at all, or a DAC cage the chip left
			 * at its SR4 default: a real mismatch either way. SR4 is
			 * the fallback because that is what this board's own
			 * serdes_fiber_pref says the cages are by default; CR4 is
			 * only ever explicit, from qsfp_cr4_<port> above. */
			rv = bcm_port_interface_set(unit, port, want);
			printf("port %d: interface %d -> %s (rv %d)\n",
			       port, have_if, want_cr4 ? "CR4" : "SR4", rv);
			wrote++;
		} else {
			printf("port %d: interface %d is 40G already, left alone\n",
			       port, have_if);
		}
		if (bcm_port_speed_get(unit, port, &have_speed) == BCM_E_NONE &&
		    have_speed != 40000) {
			rv = bcm_port_speed_set(unit, port, 40000);
			printf("port %d: speed %d -> 40000 (rv %d)\n", port, have_speed, rv);
			wrote++;
		}
		if (bcm_port_duplex_get(unit, port, &have_duplex) == BCM_E_NONE &&
		    have_duplex != BCM_PORT_DUPLEX_FULL) {
			rv = bcm_port_duplex_set(unit, port, BCM_PORT_DUPLEX_FULL);
			printf("port %d: duplex -> full (rv %d)\n", port, rv);
			wrote++;
		}
		/* Autoneg off: these cages carry SR4/AOC optics, which do not
		 * negotiate. A cage left negotiating transmits autoneg pages at a
		 * neighbour that is not listening for them. */
		if (bcm_port_autoneg_get(unit, port, &have_an) == BCM_E_NONE && have_an) {
			rv = bcm_port_autoneg_set(unit, port, 0);
			printf("port %d: autoneg on -> off (rv %d)\n", port, rv);
			wrote++;
		}

		/* The retimer's own enable, last, once the port's speed and
		 * interface are settled. See nosaic_phy_cage_enable. */
		if (nosaic_phy_cage_enable(unit, port) == 0)
			wrote++;

		if (bcm_port_speed_get(unit, port, &rv) == BCM_E_NONE)
			printf("port %d: 40G cage, speed %d, %d setting(s) applied\n",
			       port, rv, wrote);
	}
}

/* What the SDK believes is attached to this port, and where.
 *
 * ⚠ THE COPPER HALF OF THIS BOARD HIDES A DEAD MDIO BUS COMPLETELY.
 *
 * A BCM84848 autonegotiates 10GBASE-T on its own, so ports 1-48 link whether
 * or not the SDK ever speaks to them. The six cages are BCM84328 repeaters,
 * which carry nothing until configured. So an MDIO path that does not work
 * presents as "the copper is fine and the optics are broken" -- which is a
 * cabling fault, and is not what it is. A day went into fibres and modules
 * before anybody asked the SDK what it had found.
 *
 * This is the same thing the vendor's `phy info` prints: the driver the SDK
 * bound and the address it used. "no external PHY" here against BCM84848 or
 * BCM84328 on the vendor's OS, at the very same addresses out of this
 * board's own port map, is the whole fault in one line.
 */
static void report_phy(int unit, int port, const char *what)
{
	const char *name = soc_phyctrl_drv_name(unit, port);
	uint16 addr = 0;

	soc_phy_cfg_addr_get(unit, port, 0, &addr);
	printf("phy: port %d (%s) addr %#04x driver %s\n",
	       port, what, addr,
	       (name != NULL && *name != '\0') ? name : "NONE -- no external PHY bound");
}

int nosaic_sdk_ports(int unit)
{
	bcm_port_config_t cfg;
	bcm_port_t port;
	int rv, up = 0, total = 0, enable_failures = 0;
	bcm_port_t linked[16];

	bcm_port_config_t_init(&cfg);
	rv = bcm_port_config_get(unit, &cfg);
	if (rv < 0) {
		fprintf(stderr, "nosd-td2: bcm_port_config_get returned %d (%s)\n",
			rv, bcm_errmsg(rv));
		return -1;
	}

	/*
	 * Linkscan, and the ports enabled, before asking anything about link.
	 *
	 * Without these a survey reports every port down and means nothing by it.
	 * A disabled port cannot come up, and link state is not read from the
	 * hardware on demand -- linkscan is the thread that polls the PHYs and
	 * maintains it, so with linkscan stopped the answer is whatever the
	 * software last believed, which after init is "down" for everything.
	 *
	 * It matters beyond this survey: the transmit path ANDs its port bitmap
	 * with the link bitmap that only linkscan populates, and returns success
	 * having built no descriptor when that is empty. Every transmit then
	 * silently vanishes.
	 */
	/*
	 * Which of the map's ports the chip actually created.
	 *
	 * A port named in portmap_ that never appears in the chip's port bitmap
	 * was rejected at init, silently -- and the only symptom is that nothing
	 * ever touches it.
	 */
	{
		int p, missing = 0;

		for (p = 1; p <= 72; p++) {
			char key[32];

			snprintf(key, sizeof(key), "portmap_%d", p);
			if (nosaic_props_get_unit(key, unit) == NULL)
				continue;
			if (!BCM_PBMP_MEMBER(cfg.port, p)) {
				printf("port %d is in the map and NOT in the chip's port "
				       "bitmap\n", p);
				missing++;
			}
		}
		if (missing)
			printf("%d mapped port(s) were not created by the chip\n", missing);
	}

	nosaic_tap_prepare(unit);        /* before a single port is enabled */

	rv = bcm_linkscan_enable_set(unit, 250000);
	if (rv < 0) {
		fprintf(stderr, "nosd-td2: bcm_linkscan_enable_set returned %d (%s)\n",
			rv, bcm_errmsg(rv));
		return -1;
	}

	BCM_PBMP_ITER(cfg.port, port) {
		int erv;

		/* Before enabling: the interface type has to be right as the port
		 * comes up, not corrected afterwards. */
		if (port_is_40g(unit, port))
			bring_up_40g(unit, port);

		/* Every port, not just the cages: the copper half is the control.
		 * If bus 0 answers and bus 2 does not, the fault is one MDIO bus
		 * and not the board. */
		report_phy(unit, port, port_is_40g(unit, port) ? "cage" : "copper");

		erv = bcm_port_enable_set(unit, port, 1);

		if (erv < 0 && enable_failures++ == 0)
			fprintf(stderr, "nosd-td2: bcm_port_enable_set(port %d) returned "
				"%d (%s); further failures not reported\n",
				port, erv, bcm_errmsg(erv));
	}

	/*
	 * ⚠ EVERY PORT NEEDS A LINKSCAN MODE, AND THIS IS THE CALL THAT MAKES
	 * TRANSMIT WORK.
	 *
	 * This used to be done inside the 40G bring-up, so the four QSFP cages
	 * got a mode and the 48 copper ports never did. The copper ports then
	 * linked, negotiated, reported the right speed, sat in STP forwarding
	 * with the CPU in their VLAN and an L3 interface built -- and passed not
	 * one frame in either direction.
	 *
	 * The mechanism is in the SDK and it is silent by design. A port with no
	 * mode is not in the link bitmap linkscan maintains; the transmit path
	 * ANDs its port bitmap with that one (src/bcm/common/tx.c:5268), so the
	 * descriptor set comes out empty; and _bcm_tx's dv_vcnt == 0 branch then
	 * frees the descriptor, logs a warning and RETURNS BCM_E_NONE. Success,
	 * with nothing sent. Every counter above the MAC agrees the frame left.
	 *
	 * The warning it logs is "Could not send pkt with dv_vcnt = 0", and it
	 * was in our own log 51 times while this was being diagnosed from first
	 * principles. Grep the SDK's own output before theorising about it.
	 *
	 * HW for every port, including the copper ones behind external PHYs --
	 * that is what the predecessor does on this exact board, and its copper
	 * ports carried traffic.
	 */
	{
		int lrv = bcm_linkscan_mode_set_pbm(unit, cfg.port,
						    BCM_LINKSCAN_MODE_HW);

		if (lrv < 0)
			fprintf(stderr, "nosd-td2: bcm_linkscan_mode_set_pbm returned "
				"%d (%s); ports without a mode transmit nothing and "
				"report success doing it\n", lrv, bcm_errmsg(lrv));
	}

	/*
	 * ⚠ AND OUT OF VLAN 1 BEFORE THEY CAN CARRY ANYTHING.
	 *
	 * The taps take each port out of the default VLAN when they build its
	 * own, but that happens minutes later -- the PHY firmware download sits
	 * in between. Until then every port the loop above enabled is a member
	 * of one chip-wide broadcast domain, and on this board two copper ports
	 * are patched to each other for link testing, which closes a loop.
	 *
	 * Measured, on the boot that first fixed copper transmit but still left
	 * this window open: 23 million frames each way across the patch and 47
	 * million flooded out of a 40G port, all before the taps existed. It
	 * stopped the instant the taps removed the ports from VLAN 1, which is
	 * what identified the window.
	 *
	 * A port in no VLAN drops what arrives on it, and that is the right
	 * behaviour for a port nothing has configured yet.
	 */
	{
		int vrv = bcm_vlan_port_remove(unit, 1, cfg.port);

		if (vrv < 0)
			fprintf(stderr, "nosd-td2: bcm_vlan_port_remove(vlan 1) returned "
				"%d (%s); ports share one broadcast domain until their "
				"taps are built\n", vrv, bcm_errmsg(vrv));
	}

	/* Give the PHYs time to negotiate. A cage with a cable in it does not
	 * report link the instant it is enabled, and a survey run immediately
	 * finds nothing and looks like a wrong port map. */
	printf("linkscan running, ports enabled; waiting %d s for negotiation\n",
	       LINK_SETTLE_SECONDS);
	sal_sleep(LINK_SETTLE_SECONDS);

	printf("\n%-8s %-8s %-8s %s\n", "port", "link", "speed", "note");
	BCM_PBMP_ITER(cfg.port, port) {
		int status = 0, speed = 0;

		total++;
		if (bcm_port_link_status_get(unit, port, &status) < 0)
			status = -1;
		if (bcm_port_speed_get(unit, port, &speed) < 0)
			speed = -1;

		/* Only linked ports are printed. Fifty-four lines of "down" is
		 * not a survey, it is a haystack -- and what matters here is the
		 * short list of cages that actually have something in them. */
		if (status == BCM_PORT_LINK_STATUS_UP) {
			if (up < (int)(sizeof(linked) / sizeof(linked[0])))
				linked[up] = port;
			up++;
			printf("%-8d %-8s %-8d %s\n", port, "UP", speed,
			       "a cable is in this cage");
		}
	}
	/* Measure over an interval rather than reporting the totals that a chip
	 * reset left behind. */
	if (up > 0) {
		int n = up < (int)(sizeof(linked) / sizeof(linked[0]))
			? up : (int)(sizeof(linked) / sizeof(linked[0]));
		struct pcounters before[16], after[16];
		int i;

		printf("\nsampling the linked ports for %d s...\n", COUNT_SECONDS);
		for (i = 0; i < n; i++)
			sample(unit, linked[i], &before[i]);
		sal_sleep(COUNT_SECONDS);
		for (i = 0; i < n; i++) {
			sample(unit, linked[i], &after[i]);
			printf("port %d\n", linked[i]);
			report_delta(linked[i], &before[i], &after[i], COUNT_SECONDS);
		}
	}

	printf("\n%d of %d ports have link", up, total);
	if (enable_failures)
		printf("  (%d ports refused to enable)", enable_failures);
	printf(".\n");
	if (up == 0)
		printf("No link anywhere. Either nothing is plugged in, or the port map\n"
		       "does not reach the cages that are -- which is exactly what this\n"
		       "survey exists to tell apart, and it cannot until something is\n"
		       "known to be connected.\n");
	return 0;
}

static void *restart_after_reply(void *arg)
{
	(void)arg;
	usleep(200000);
	printf("portmode: restarting nosd-td2 to apply breakout change\n");
	fflush(stdout);
	_exit(0);
	return NULL;
}

static void schedule_restart(void)
{
	pthread_t tid;
	pthread_attr_t attr;

	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&tid, &attr, restart_after_reply, NULL) != 0)
		_exit(0);
	pthread_attr_destroy(&attr);
}

static int persist_portmode(int base, const char *mode, char *err, int errlen)
{
	const char *path = "/mnt/data/config/portmode.conf";
	const char *tmp = "/mnt/data/config/portmode.conf.tmp";
	char key[48];
	FILE *in, *out;
	char line[256];

	snprintf(key, sizeof(key), "nosaic_portmode_%d=", base);
	(void)mkdir("/mnt/data/config", 0755);
	out = fopen(tmp, "w");
	if (out == NULL) {
		snprintf(err, errlen, "open %s: %s", tmp, strerror(errno));
		return -1;
	}
	in = fopen(path, "r");
	if (in != NULL) {
		while (fgets(line, sizeof(line), in) != NULL) {
			if (strncmp(line, key, strlen(key)) != 0)
				fputs(line, out);
		}
		fclose(in);
	}
	fprintf(out, "%s%s\n", key, mode);
	if (fclose(out) != 0) {
		snprintf(err, errlen, "write %s: %s", tmp, strerror(errno));
		return -1;
	}
	if (rename(tmp, path) != 0) {
		snprintf(err, errlen, "rename %s: %s", path, strerror(errno));
		return -1;
	}
	return 0;
}

static void strip_subport_suffix(const char *name, char *out, size_t n)
{
	size_t len;

	if (n == 0)
		return;
	snprintf(out, n, "%s", name);
	/* Use the truncated length in out, never strlen(name). */
	len = strnlen(out, n - 1);
	if (len >= 3 && out[len - 2] == 's' && out[len - 1] >= '0' && out[len - 1] <= '3')
		out[len - 2] = '\0';
}

static void tap_name_for_port(int port, char *out, size_t n)
{
	int i;

	for (i = 0; i < nosaic_tap_count(); i++) {
		const char *nm = NULL;
		int p = -1;
		if (nosaic_tap_info(i, &nm, &p, NULL, NULL, NULL) == 0 &&
		    p == port && nm != NULL) {
			snprintf(out, n, "%s", nm);
			return;
		}
	}
	snprintf(out, n, "swp%d", port);
}

static int tap_find_by_name(const char *name, int *port_out, int *vid_out, int *mtu_out)
{
	int i;

	for (i = 0; i < nosaic_tap_count(); i++) {
		const char *nm = NULL;
		int p = -1, v = 0, m = 1500;
		if (nosaic_tap_info(i, &nm, &p, &v, &m, NULL) == 0 &&
		    nm != NULL && strcmp(nm, name) == 0) {
			if (port_out != NULL)
				*port_out = p;
			if (vid_out != NULL)
				*vid_out = v;
			if (mtu_out != NULL)
				*mtu_out = m;
			return 1;
		}
	}
	return 0;
}

static int live_tap_vid_in_use(int vid)
{
	int i;

	for (i = 0; i < nosaic_tap_count(); i++) {
		int v = 0;
		if (nosaic_tap_info(i, NULL, NULL, &v, NULL, NULL) == 0 && v == vid)
			return 1;
	}
	return 0;
}

static int alloc_live_tap_vid(int preferred)
{
	int v;

	if (preferred > 0 && preferred < 4000 && !live_tap_vid_in_use(preferred))
		return preferred;
	for (v = 3800; v < 4000; v++) {
		if (!live_tap_vid_in_use(v))
			return v;
	}
	return preferred;
}

int nosaic_sdk_port_breakout(int unit, const char *name, const char *mode,
			     char *err, int errlen)
{
	int base = -1, base_vid = 0, base_mtu = 1500, phys = 0, speed = 0, i, rv;
	char key[48], base_name[32], s0name[36];
	const char *map;
	size_t nlen;

	if (strcmp(mode, "4x10g") != 0 && strcmp(mode, "40g") != 0) {
		snprintf(err, errlen, "unsupported breakout mode %s (use 40g or 4x10g)", mode);
		return -1;
	}

	/*
	 * Resolve front-panel port name through the TAP table rather than
	 * assuming swp<N> == logical port N: on boards such as Arista
	 * 7050TX-64 / 7050SX2-72Q, front-panel names (et50, et53) map to
	 * non-matching logical ASIC ports (53, 65).
	 */
	nlen = strlen(name);
	if (nlen >= 3 && name[nlen - 2] == 's' && name[nlen - 1] >= '1' && name[nlen - 1] <= '3') {
		strip_subport_suffix(name, base_name, sizeof(base_name));
		snprintf(err, errlen, "port %s is a breakout sub-port; "
			 "specify the cage's base port (%s or %ss0)",
			 name, base_name, base_name);
		return -1;
	}
	if (tap_find_by_name(name, &base, &base_vid, &base_mtu)) {
		strip_subport_suffix(name, base_name, sizeof(base_name));
	} else {
		snprintf(s0name, sizeof(s0name), "%.28ss0", name);
		if (tap_find_by_name(s0name, &base, &base_vid, &base_mtu)) {
			snprintf(base_name, sizeof(base_name), "%s", name);
		} else {
			/* Fallback for untapped ports referenced as swp<N>. */
			char *end;
			long num = (strncmp(name, "swp", 3) == 0) ? strtol(name + 3, &end, 10) : 0;
			if (strncmp(name, "swp", 3) != 0 || end == name + 3 ||
			    *end != '\0' || num <= 0 || num > 128) {
				snprintf(err, errlen, "unknown port %s", name);
				return -1;
			}
			base = (int)num;
			base_vid = 1000 + base;
			snprintf(base_name, sizeof(base_name), "%s", name);
		}
	}

	snprintf(key, sizeof(key), "portmap_%d", base);
	map = nosaic_props_get_unit(key, unit);
	if (map == NULL) {
		snprintf(err, errlen, "port %s has no portmap entry", name);
		return -1;
	}
	if (sscanf(map, "%d:%d", &phys, &speed) != 2 || phys <= 0) {
		snprintf(err, errlen, "unreadable portmap entry %s for %s", map, name);
		return -1;
	}

	if (strcmp(mode, "4x10g") == 0) {
		int subs[4] = { base, 0, 0, 0 };
		int need_alloc = 0;
		bcm_port_resource_t res[5];

		if (speed != 40 && speed != 40000) {
			snprintf(err, errlen, "port %s is already %dG, not 40G", name, speed);
			return -1;
		}
		if (nosaic_vlan_port_switched(base) || nosaic_lag_port_claimed(base)) {
			snprintf(err, errlen, "port %s is switched or in a LAG; remove it first", name);
			return -1;
		}

		for (i = 1; i < 4; i++) {
			snprintf(key, sizeof(key), "portmap_%d", base + i);
			if (nosaic_props_get_unit(key, unit) != NULL) {
				need_alloc = 1;
				break;
			}
			subs[i] = base + i;
		}
		if (need_alloc) {
			int cand = 33, found = 1;
			for (; cand <= 128 && found < 4; cand++) {
				snprintf(key, sizeof(key), "portmap_%d", cand);
				if (nosaic_props_get_unit(key, unit) == NULL)
					subs[found++] = cand;
			}
			if (found < 4) {
				snprintf(err, errlen, "no free logical ports for %s breakout", name);
				return -1;
			}
		}

		bcm_port_enable_set(unit, base, 0);
		bcm_port_resource_t_init(&res[0]);
		res[0].port = base;
		res[0].physical_port = -1;
		for (i = 0; i < 4; i++) {
			bcm_port_resource_t_init(&res[1 + i]);
			res[1 + i].port = subs[i];
			res[1 + i].physical_port = phys + i;
			res[1 + i].speed = 10000;
			res[1 + i].lanes = 1;
			res[1 + i].encap = BCM_PORT_ENCAP_IEEE;
		}
		rv = bcm_port_resource_multi_set(unit, 5, res);
		if (rv == BCM_E_UNAVAIL) {
			/* Trident II (BCM56850) does not implement live
			 * bcm_port_resource_multi_set; persist portmode.conf
			 * and let the supervisor restart nosd-td2 cleanly. */
			bcm_port_enable_set(unit, base, 1);
			if (persist_portmode(base, mode, err, errlen) != 0)
				return -1;
			schedule_restart();
			return 0;
		}
		if (rv != BCM_E_NONE) {
			bcm_port_enable_set(unit, base, 1);
			snprintf(err, errlen, "flexport 4x10g failed: %s (%d)", bcm_errmsg(rv), rv);
			return -1;
		}
		snprintf(key, sizeof(key), "portmap_%d", base);
		nosaic_props_unset(key);
		{
			char oldname[32];
			nosaic_tap_port_del(base, oldname, sizeof(oldname));
			if (oldname[0] != '\0')
				nosaic_l3_del_intf(oldname);
		}
		for (i = 0; i < 4; i++) {
			char val[32], tname[32];
			unsigned char mac[6];
			int vid = (i == 0 && base_vid > 0) ? base_vid
							   : alloc_live_tap_vid(1000 + subs[i]);

			snprintf(key, sizeof(key), "portmap_%d.%d", subs[i], unit);
			snprintf(val, sizeof(val), "%d:10", phys + i);
			nosaic_props_set(key, val);
			bcm_port_enable_set(unit, subs[i], 1);
			bcm_linkscan_mode_set(unit, subs[i], BCM_LINKSCAN_MODE_SW);
			snprintf(tname, sizeof(tname), "%.28ss%d", base_name, i);
			if (nosaic_tap_port_add(unit, tname, subs[i], vid, base_mtu, mac) == 0)
				nosaic_l3_add_intf(unit, tname, subs[i], vid, mac, base_mtu);
		}
	} else {
		bcm_port_resource_t res[5];
		int del_ports[4] = { base, 0, 0, 0 };
		int nres = 0, p;

		if (speed == 40 || speed == 40000) {
			snprintf(err, errlen, "port %s is already 40G", name);
			return -1;
		}
		if ((phys - 1) % 4 != 0) {
			snprintf(err, errlen, "port %s (lane %d) is a breakout sub-port; "
				 "specify the cage's base port", name, phys);
			return -1;
		}

		for (p = 1; p <= 128; p++) {
			int p_phys = 0, p_spd = 0;
			const char *pm;
			snprintf(key, sizeof(key), "portmap_%d", p);
			pm = nosaic_props_get_unit(key, unit);
			if (pm != NULL && sscanf(pm, "%d:%d", &p_phys, &p_spd) == 2 &&
			    p_phys >= phys && p_phys < phys + 4) {
				if (nosaic_vlan_port_switched(p) || nosaic_lag_port_claimed(p)) {
					char pname[32];
					tap_name_for_port(p, pname, sizeof(pname));
					snprintf(err, errlen, "port %s is switched or in a LAG; "
						 "remove it first", pname);
					return -1;
				}
				del_ports[nres++] = p;
				if (nres == 4)
					break;
			}
		}
		if (nres != 4) {
			snprintf(err, errlen, "port %s has %d breakout lane(s), expected 4",
				 name, nres);
			return -1;
		}
		for (i = 0; i < nres; i++) {
			bcm_port_enable_set(unit, del_ports[i], 0);
			bcm_port_resource_t_init(&res[i]);
			res[i].port = del_ports[i];
			res[i].physical_port = -1;
		}
		bcm_port_resource_t_init(&res[nres]);
		res[nres].port = base;
		res[nres].physical_port = phys;
		res[nres].speed = 40000;
		res[nres].lanes = 4;
		res[nres].encap = BCM_PORT_ENCAP_IEEE;
		nres++;

		rv = bcm_port_resource_multi_set(unit, nres, res);
		if (rv == BCM_E_UNAVAIL) {
			for (i = 0; i < nres - 1; i++)
				bcm_port_enable_set(unit, del_ports[i], 1);
			if (persist_portmode(base, mode, err, errlen) != 0)
				return -1;
			schedule_restart();
			return 0;
		}
		if (rv != BCM_E_NONE) {
			for (i = 0; i < nres - 1; i++)
				bcm_port_enable_set(unit, del_ports[i], 1);
			snprintf(err, errlen, "flexport 40g failed: %s (%d)", bcm_errmsg(rv), rv);
			return -1;
		}
		for (i = 0; i < nres - 1; i++) {
			char oldname[32];
			nosaic_tap_port_del(del_ports[i], oldname, sizeof(oldname));
			if (oldname[0] != '\0')
				nosaic_l3_del_intf(oldname);
			snprintf(key, sizeof(key), "portmap_%d.%d", del_ports[i], unit);
			nosaic_props_unset(key);
			snprintf(key, sizeof(key), "portmap_%d", del_ports[i]);
			nosaic_props_unset(key);
		}
		{
			char val[32];
			unsigned char mac[6];
			int vid = (base_vid > 0) ? base_vid : alloc_live_tap_vid(1000 + base);

			snprintf(key, sizeof(key), "portmap_%d.%d", base, unit);
			snprintf(val, sizeof(val), "%d:40", phys);
			nosaic_props_set(key, val);
			if (nosaic_tap_port_add(unit, base_name, base, vid, base_mtu, mac) == 0)
				nosaic_l3_add_intf(unit, base_name, base, vid, mac, base_mtu);
		}
		bcm_port_enable_set(unit, base, 1);
		bcm_linkscan_mode_set(unit, base, BCM_LINKSCAN_MODE_SW);
	}

	if (persist_portmode(base, mode, err, errlen) != 0)
		return -1;
	return 0;
}
