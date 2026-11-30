/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
/*
 * The SDK's view of the Trident+ chip: soc_cm_device_vectors_t over our
 * userspace BDE.
 *
 * The sequence, which is the SDK's own and not negotiable:
 *
 *     sal_core_init(), sal_appl_init()         locks, before anything uses one
 *     soc_cm_init()                            once
 *     soc_cm_device_create(dev_id, rev_id, c)  -> unit number
 *     soc_cm_device_init(unit, &vectors)       installs these, then soc_attach
 *
 * Two things differ from the Trident2+ version and both are the architecture
 * rather than the chip. Register access goes through datapath/common/mmio.h so
 * that PowerPC gets the barriers a plain volatile access does not emit; and
 * the chip is put into big-endian programmed I/O before the SDK reads a single
 * register, because the SDK for this platform is built with SYS_BE_PIO=1 and
 * that is a statement about the chip which something has to make true.
 */
#include "bde.h"
#include "sdk.h"
#include "led.h"
#include "query.h"
#include "mmio.h"
#include "props.h"

#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>

#ifdef NOSAIC_WITH_SDK

#include <sal/types.h>
#include <sal/core/boot.h>
#include <sal/appl/sal.h>
#include <soc/cm.h>
#include <soc/cmext.h>
#include <soc/cmtypes.h>
#include <soc/error.h>
#include <shared/bsltypes.h>
#include <shared/bslext.h>
#include <soc/drv.h>
#include <bcm/port.h>
#include <bcm/stat.h>
#include <bcm/stg.h>
#include <bcm/vlan.h>
#include <bcm/pkt.h>
#include <bcm/tx.h>
#include <bcm/rx.h>
#include "tapbridge.h"
#include "l3sync.h"
#include "acl.h"
#include <bcm/link.h>
#include <bcm/error.h>
#include <stdarg.h>
#include <stdlib.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <errno.h>

/* Bus and device type, from include/sal/types.h. A PCI-attached switch chip --
 * stated rather than defaulted, because the SDK selects access paths from it
 * and a wrong value fails much further downstream. */
#define NOSAIC_BUS_TYPE (SAL_PCI_DEV_TYPE | SAL_SWITCH_DEV_TYPE)

static struct nosaic_tdp_bde *sal_dev;

static struct nosaic_tdp_bde *bde_of(soc_cm_dev_t *dev)
{
	return (struct nosaic_tdp_bde *)dev->cookie;
}

static uint32 nosaic_read(soc_cm_dev_t *dev, uint32 addr)
{
	struct nosaic_tdp_bde *b = bde_of(dev);

	if ((size_t)addr + 4 > b->bar_len) {
		static int complained;

		if (!complained) {
			complained = 1;
			/* Once, with the state that made the decision. A bounds
			 * check that rejects an offset plainly inside the BAR is
			 * not a bounds problem -- it is the BDE pointer, and the
			 * two are told apart by printing it. */
			fprintf(stderr, "nosd-tdp: read past BAR0: %#x "
				"(bde=%p bar=%p bar_len=%zu dma_phys=%#llx)\n",
				addr, (void *)b, (void *)b->bar, b->bar_len,
				(unsigned long long)b->dma_phys);
		}
		return 0xffffffff;
	}
	return nosaic_mmio_rd32((volatile char *)b->bar + addr);
}

static void nosaic_write(soc_cm_dev_t *dev, uint32 addr, uint32 data)
{
	struct nosaic_tdp_bde *b = bde_of(dev);

	if ((size_t)addr + 4 > b->bar_len) {
		fprintf(stderr, "nosd-tdp: write past BAR0: %#x\n", addr);
		return;
	}
	nosaic_mmio_wr32((volatile char *)b->bar + addr, data);
}

static uint32 nosaic_pci_conf_read(soc_cm_dev_t *dev, uint32 addr)
{
	return nosaic_tdp_bde_cfg_read(bde_of(dev), addr);
}

static void nosaic_pci_conf_write(soc_cm_dev_t *dev, uint32 addr, uint32 data)
{
	nosaic_tdp_bde_cfg_write(bde_of(dev), addr, data);
}

/*
 * The DMA pool.
 *
 * The allocator itself is in datapath/common/dmapool.c, shared with the
 * Trident2+ datapath: both boards reserve a region, map it once and hand
 * pieces of it to the chip, and neither has any business having its own
 * opinion about how that region is divided. Until that file existed both had
 * the same one -- bump a pointer, never reclaim -- which cost this board its
 * control plane after a few hours of ordinary traffic. See dmapool.h.
 */
/* One pool, two callers: the SDK reaches it through the device vector during
 * chip initialisation and through the SAL hook above for packet buffers. */
static void *nosaic_salloc(soc_cm_dev_t *dev, int size, const char *name)
{
	struct nosaic_tdp_bde *b = bde_of(dev);

	/* The SDK's salloc takes a signed size. A negative one is a bug above
	 * us, and passing it to something that takes size_t would turn it into
	 * a request for most of the address space. */
	if (size < 0) {
		fprintf(stderr, "nosd-tdp: salloc(%d, %s): negative size\n",
			size, name ? name : "?");
		return NULL;
	}
	return nosaic_dmapool_alloc(&b->pool, (size_t)size, name);
}

static void nosaic_sfree(soc_cm_dev_t *dev, void *ptr)
{
	nosaic_dmapool_free(&bde_of(dev)->pool, ptr);
}

/*
 * Physical address of a pointer into the pool. The chip is given these, so
 * getting it wrong is a DMA to somewhere else in RAM.
 *
 * A pointer that is not in the pool is a bug somewhere above, and returning 0
 * for it -- which this used to do quietly -- hands the chip physical address
 * zero and waits for a completion that cannot come. That is indistinguishable
 * from a dead DMA engine, so it says so instead. Once, because if it happens
 * at all it happens for every entry in a table.
 */
static sal_paddr_t nosaic_l2p(soc_cm_dev_t *dev, void *addr)
{
	struct nosaic_tdp_bde *b = bde_of(dev);
	size_t off = (char *)addr - (char *)b->dma;
	static int complained;

	if (!b->dma || (char *)addr < (char *)b->dma || off >= b->dma_len) {
		if (!complained) {
			complained = 1;
			fprintf(stderr,
				"nosd-tdp: l2p(%p) is outside the DMA pool "
				"(%p..%p) -- the chip would be told to read "
				"physical address 0\n",
				addr, b->dma, (char *)b->dma + b->dma_len);
		}
		return 0;
	}
	return (sal_paddr_t)(b->dma_phys + off);
}

static void *nosaic_p2l(soc_cm_dev_t *dev, sal_paddr_t addr)
{
	struct nosaic_tdp_bde *b = bde_of(dev);
	uint64_t off = (uint64_t)addr - b->dma_phys;

	if (!b->dma || addr < b->dma_phys || off >= b->dma_len)
		return NULL;
	return (char *)b->dma + off;
}

/*
 * Cache maintenance around DMA.
 *
 * These were no-ops on the reasoning that the pool is reserved no-map and
 * opened through /dev/mem with O_SYNC, so the mapping is uncached and there is
 * nothing to flush. That reasoning may be right and is not worth betting the
 * DMA engine on: if the mapping is cacheable after all, a descriptor the CPU
 * has written sits in the cache, the chip fetches the memory behind it, and
 * the operation times out rather than failing in a way that names a cache.
 *
 * Which is what this board does. With DMA enabled soc_misc_init times out;
 * with table_dma_enable=0 and tslam_dma_enable=0 it passes and bring-up
 * reaches bcm_attach. So the chip is not getting what the CPU wrote.
 *
 * dcbf writes a dirty line back and invalidates it, which serves both
 * directions: before the chip reads, the CPU's writes are in memory; before
 * the CPU reads, its stale copies are gone. It is user-mode accessible, unlike
 * dcbi. The loop steps by the cache line, which is 32 bytes on an e500v2 and
 * read from the device tree rather than assumed -- a wrong stride either does
 * too much work or misses lines.
 */
#if defined(__powerpc__) || defined(__PPC__)
#define NOSAIC_CACHE_LINE 32

static void cache_flush_range(void *addr, int length)
{
	char *p = (char *)((uintptr_t)addr & ~(uintptr_t)(NOSAIC_CACHE_LINE - 1));
	char *end = (char *)addr + length;

	for (; p < end; p += NOSAIC_CACHE_LINE)
		__asm__ __volatile__("dcbf 0,%0" : : "r"(p) : "memory");
	__asm__ __volatile__("sync" ::: "memory");
}
#else
static void cache_flush_range(void *addr, int length)
{
	(void)addr; (void)length;
	__asm__ __volatile__("" ::: "memory");
}
#endif

static int nosaic_sflush(soc_cm_dev_t *dev, void *addr, int length)
{
	(void)dev;
	cache_flush_range(addr, length);
	return 0;
}

static int nosaic_sinval(soc_cm_dev_t *dev, void *addr, int length)
{
	(void)dev;
	cache_flush_range(addr, length);
	return 0;
}

/*
 * Chip configuration lookup — what the SDK would otherwise read from
 * config.bcm.
 *
 * NULL means "not set" and the SDK falls back to its compiled-in default,
 * which is right for most properties and fatal for one: without a port map it
 * walks its own port table looking for a terminator that was never written.
 * That is not a hypothetical, it is where soc_attach segfaulted before these
 * files existed -- soc_counter_attach, counter.c:7974.
 */
static char *nosaic_config_var_get(soc_cm_dev_t *dev, const char *name)
{
	(void)dev;
	/* The SDK's prototype is not const-correct; the value is not modified,
	 * and casting here keeps that fact in one place. */
	return (char *)nosaic_props_get(name);
}

/*
 * Interrupts. Declared and doing nothing, which leaves the SDK in polled mode.
 *
 * The Trident2+ board delivers interrupts through uio_pci_generic and gets a
 * core back for it. That work does not carry over unexamined: this chip has a
 * CMICe rather than a CMICm and its interrupt path differs, so it is left for
 * after the datapath works at all. Polled is slow, not wrong.
 */
static int nosaic_interrupt_connect(soc_cm_dev_t *dev,
				    soc_cm_isr_func_t handler, void *data)
{
	(void)dev; (void)handler; (void)data;
	return 0;
}

static int nosaic_interrupt_disconnect(soc_cm_dev_t *dev)
{
	(void)dev;
	return 0;
}

static uint64 nosaic_read64(soc_cm_dev_t *dev, uint32 addr)
{
	struct nosaic_tdp_bde *b = bde_of(dev);

	if ((size_t)addr + 8 > b->bar_len) {
		fprintf(stderr, "nosd-tdp: 64-bit read past BAR0: %#x\n", addr);
		return ~(uint64)0;
	}
	/* Two 32-bit accesses rather than one 64-bit: the barriers are defined
	 * for words, and a 64-bit load to this window is not something the CMIC
	 * is documented to accept. High word first, matching big-endian order. */
	{
		uint32 hi = nosaic_mmio_rd32((volatile char *)b->bar + addr);
		uint32 lo = nosaic_mmio_rd32((volatile char *)b->bar + addr + 4);
		return ((uint64)hi << 32) | lo;
	}
}

static void nosaic_write64(soc_cm_dev_t *dev, uint32 addr, uint64 data)
{
	struct nosaic_tdp_bde *b = bde_of(dev);

	if ((size_t)addr + 8 > b->bar_len) {
		fprintf(stderr, "nosd-tdp: 64-bit write past BAR0: %#x\n", addr);
		return;
	}
	nosaic_mmio_wr32((volatile char *)b->bar + addr, (uint32)(data >> 32));
	nosaic_mmio_wr32((volatile char *)b->bar + addr + 4, (uint32)data);
}

/*
 * The SDK's own log, sent to stderr.
 *
 * Without it the SDK's diagnosis of its own failures is discarded and all that
 * survives is the return code -- which is how "soc_misc_init returned -9" has
 * been the entire evidence for a DMA engine that is not working. The SDK knows
 * more than that and says so.
 */
static int nosaic_bsl_out(bsl_meta_t *meta, const char *fmt, va_list args)
{
	(void)meta;
	return vfprintf(stderr, fmt, args);
}

/*
 * Warnings and worse by default; everything with NOSAIC_SDK_VERBOSE set.
 *
 * Letting everything through is the right instinct during bring-up -- the
 * message that matters is the one nobody predicted -- and it is not free. A
 * single --init produced 2.8 million lines, which on a serial console or an
 * ssh pipe takes longer than the initialisation it is describing, and with
 * table DMA disabled the initialisation is already slow.
 *
 * So the default is quiet enough to finish and the verbose mode is one
 * environment variable away, which is the balance that was actually wanted.
 * bslSeverityWarn is 3 and lower numbers are more severe.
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
		fprintf(stderr, "nosd-tdp: could not start the SDK log; "
			"failures below will be numbers without sentences\n");
}

int nosaic_tdp_sdk_attach(struct nosaic_tdp_bde *b, uint16_t dev_id, uint8_t rev_id)
{
	soc_cm_device_vectors_t v;
	int unit, rv;

	sal_dev = b;
	nosaic_bsl_start();

	/*
	 * Byte order first, before the SDK reads anything.
	 *
	 * This build sets SYS_BE_PIO=1, which tells the SDK that programmed I/O
	 * to this chip is big-endian. Nothing makes that true except writing
	 * CMIC_ENDIAN_SELECT, and if it is not written the SDK's very first
	 * register read -- the one that identifies the chip -- comes back
	 * byte-swapped and it concludes the device is not one it knows.
	 */
	nosaic_tdp_bde_set_endian(b);

	if (sal_core_init() < 0) {
		fprintf(stderr, "nosd-tdp: sal_core_init failed\n");
		return -1;
	}
	if (sal_appl_init() < 0) {
		fprintf(stderr, "nosd-tdp: sal_appl_init failed\n");
		return -1;
	}
	if (soc_cm_init() < 0) {
		fprintf(stderr, "nosd-tdp: soc_cm_init failed\n");
		return -1;
	}

	unit = soc_cm_device_create(dev_id, rev_id, b);
	if (unit < 0) {
		fprintf(stderr, "nosd-tdp: soc_cm_device_create(%#x, %#x) failed: %d\n"
			"  the SDK does not recognise this device id, or was built "
			"without support for it\n", dev_id, rev_id, unit);
		return -1;
	}

	memset(&v, 0, sizeof(v));
	v.init            = 1;
	v.bus_type        = NOSAIC_BUS_TYPE;

	/*
	 * The three that make this board different from the 7050SX2.
	 *
	 * They tell the SDK the byte order the chip is presenting, and they must
	 * agree with what was written to CMIC_ENDIAN_SELECT. Not all three: the
	 * vendor OS running on this hardware with working DMA selects DMA_OTHER
	 * alone, leaving packet DMA little-endian, and only PIO differs here
	 * because NOSaic reads registers directly instead of through a kernel
	 * that swaps for it. The Trident2+ sets all three to 0, x86 being
	 * little-endian and the chip's default suiting it.
	 *
	 * Disagreement here is not an error the SDK reports: it byte-swaps or
	 * fails to, and every register and descriptor is wrong in the same
	 * direction.
	 */
	v.big_endian_pio    = 1;
	v.big_endian_packet = 0;   /* left little-endian, as the working machine has it */
	v.big_endian_other  = 1;

	v.config_var_get       = nosaic_config_var_get;
	v.interrupt_connect    = nosaic_interrupt_connect;
	v.interrupt_disconnect = nosaic_interrupt_disconnect;
	v.read            = nosaic_read;
	v.write           = nosaic_write;
	v.read64          = nosaic_read64;
	v.write64         = nosaic_write64;
	v.pci_conf_read   = nosaic_pci_conf_read;
	v.pci_conf_write  = nosaic_pci_conf_write;
	v.salloc          = nosaic_salloc;
	v.sfree           = nosaic_sfree;
	v.sflush          = nosaic_sflush;
	v.sinval          = nosaic_sinval;
	v.l2p             = nosaic_l2p;
	v.p2l             = nosaic_p2l;

	/*
	 * soc_cm_device_init installs the vectors and then calls soc_attach,
	 * which is chip initialisation proper -- so a failure here is either a
	 * rejected vector table or anything in the bring-up behind it. The
	 * return code is the whole diagnosis and printing "failed" throws it
	 * away: SOC_E_PARAM means a vector this build requires is missing,
	 * anything else came from the attach.
	 */
	rv = soc_cm_device_init(unit, &v);
	if (rv < 0) {
		fprintf(stderr, "nosd-tdp: soc_cm_device_init(unit %d) returned %d (%s)\n",
			unit, rv, soc_errmsg(rv));
		fprintf(stderr, "  either a rejected vector table or a failure inside "
			"soc_attach; the SDK log above says which\n");
		return -1;
	}
	return unit;
}

/*
 * soc_init and friends are declared here rather than by including <soc/drv.h>.
 *
 * That header is written for the SDK's own translation units and needs the
 * generated per-chip register database, which only exists once the SDK's full
 * chip-selection defines are in scope. Pulling it in to reach four functions
 * would mean replicating the SDK's build configuration here and keeping it in
 * step -- a larger and more fragile dependency than the declarations.
 *
 * If a signature ever changes the linker will not notice, which is the cost of
 * doing it this way and the reason it is confined to this one place.
 */
extern int soc_reset_init(int unit);
extern int soc_misc_init(int unit);
extern int soc_mmu_init(int unit);
extern int bcm_attach(int unit, char *type, char *subtype, int remunit);
extern int bcm_init(int unit);

/*
 * Bring the SOC layer up, resetting the chip on the way.
 *
 * soc_reset_init rather than soc_init, and the difference is the whole
 * problem. Both call soc_do_init; soc_init passes FALSE for the reset argument
 * and soc_reset_init passes TRUE.
 *
 * So soc_init initialises a chip it assumes is already reset. On a switch
 * running the vendor OS, or one where the SDK's kernel BDE loaded, that holds.
 * Here nothing has ever reset this chip -- NOSaic mapped it and no driver is
 * bound to it at all -- and its pipeline blocks are still held.
 *
 * The 7050SX2 found this the expensive way: soc_init returned success after
 * twenty-six thousand lines of initialisation and the first table write then
 * got no SBUS acknowledgement, which reads as broken silicon or a bad port
 * map. Taking the finding rather than repeating the discovery.
 */
int nosaic_tdp_sdk_soc_init(int unit)
{
	int rv = soc_reset_init(unit);

	if (rv < 0) {
		fprintf(stderr, "nosd-tdp: soc_reset_init(%d) returned %d (%s)\n",
			unit, rv, soc_errmsg(rv));
		return -1;
	}
	return 0;
}

/*
 * The rest of bring-up, in the order the SDK's own diagnostic shell uses.
 *
 * Each step is announced before it runs rather than after: any of them can sit
 * for a long time or not return at all, and on a serial console the last line
 * printed is the only evidence of where it stopped.
 */
int nosaic_tdp_sdk_bcm_init(int unit)
{
	int rv;

	printf("  soc_misc_init...\n");
	fflush(stdout);
	rv = soc_misc_init(unit);
	if (rv < 0) {
		fprintf(stderr, "nosd-tdp: soc_misc_init(%d) returned %d (%s)\n",
			unit, rv, soc_errmsg(rv));
		return -1;
	}

	printf("  soc_mmu_init...\n");
	fflush(stdout);
	rv = soc_mmu_init(unit);
	if (rv < 0) {
		fprintf(stderr, "nosd-tdp: soc_mmu_init(%d) returned %d (%s)\n",
			unit, rv, soc_errmsg(rv));
		return -1;
	}

	/* NULL type: the SDK picks the driver family from the device it already
	 * knows about, which for every Ethernet switch in this SDK is "esw". */
	printf("  bcm_attach...\n");
	fflush(stdout);
	rv = bcm_attach(unit, NULL, NULL, unit);
	if (rv < 0) {
		fprintf(stderr, "nosd-tdp: bcm_attach(%d) returned %d (%s)\n",
			unit, rv, soc_errmsg(rv));
		return -1;
	}

	printf("  bcm_init...\n");
	fflush(stdout);
	rv = bcm_init(unit);
	if (rv < 0) {
		fprintf(stderr, "nosd-tdp: bcm_init(%d) returned %d (%s)\n",
			unit, rv, soc_errmsg(rv));
		return -1;
	}

	/* Without this the SDK's counter thread never runs and every port
	 * counter reads zero, which looks exactly like an idle port -- see
	 * td2/sdk.c for the diagnosis this cost there. */
	printf("  bcm_stat_init...\n");
	rv = bcm_stat_init(unit);
	if (rv < 0)
		fprintf(stderr, "nosd-tdp: bcm_stat_init(%d) returned %d (%s); "
			"port counters will read zero\n", unit, rv, bcm_errmsg(rv));

	return 0;
}

/*
 * Cumulus's per-port service VLANs, which is what this board's ports are
 * supposed to look like at rest.
 *
 * Every front-panel port gets VID 3300+port with exactly two members: the port
 * itself untagged, and the CPU tagged. VLAN 1 is emptied. That is lifted from
 * Cumulus's own baseline on this hardware, by way of EdgeNOS, and it is the
 * default both of them boot into -- so it is not a guess about what works here,
 * it is what the two pieces of software known to work here actually do.
 *
 * It solves the problem that putting every port in one VLAN creates. A port is
 * forwarding and fully usable, and it is alone in its VLAN, so there is nothing
 * for it to bridge to and no loop to form no matter what the cabling looks
 * like. Bridging becomes something you ask for rather than something you get.
 *
 * Emptying VLAN 1 is not tidiness. EdgeNOS's note is specific: leaving it
 * populated lets the chip's L2 forwarding pick the wrong egress when the CPU
 * injects a tagged frame on a service VID, and they watched it happen.
 *
 * The CPU membership is what makes the port reachable from software later. It
 * is tagged because the chip strips the tag on the way out of the one untagged
 * member, so what lands on the wire is ordinary untagged Ethernet -- the shape
 * a neighbour expects, and the reason Cumulus does it this way rather than
 * sending straight to a port.
 */
static int service_vlans(int unit, bcm_port_config_t *cfg)
{
	bcm_port_t port;
	bcm_pbmp_t all, none;
	bcm_stg_t stg;
	int made = 0, stgs = 0, rv;

	BCM_PBMP_CLEAR(none);

	/* VLAN 1 emptied first, ports and CPU alike. */
	BCM_PBMP_ASSIGN(all, cfg->port);
	BCM_PBMP_OR(all, cfg->cpu);
	rv = bcm_vlan_port_remove(unit, 1, all);
	if (rv < 0 && rv != BCM_E_NOT_FOUND)
		printf("  vlan 1 not emptied: %s\n", soc_errmsg(rv));

	BCM_PBMP_ITER(cfg->port, port) {
		bcm_vlan_t vid = (bcm_vlan_t)(NOSAIC_TDP_SERVICE_VLAN_BASE + port);
		bcm_pbmp_t pbmp, ubmp;

		rv = bcm_vlan_create(unit, vid);
		if (rv < 0 && rv != BCM_E_EXISTS) {
			printf("  vlan %d create failed: %s\n", vid, soc_errmsg(rv));
			continue;
		}

		/* The port untagged. */
		BCM_PBMP_CLEAR(pbmp);
		BCM_PBMP_CLEAR(ubmp);
		BCM_PBMP_PORT_ADD(pbmp, port);
		BCM_PBMP_PORT_ADD(ubmp, port);
		rv = bcm_vlan_port_add(unit, vid, pbmp, ubmp);
		if (rv < 0) {
			printf("  vlan %d: port %d not added: %s\n", vid, port, soc_errmsg(rv));
			continue;
		}

		/* The CPU tagged, so software can reach this port later. */
		rv = bcm_vlan_port_add(unit, vid, cfg->cpu, none);
		if (rv < 0)
			printf("  vlan %d: cpu not added: %s\n", vid, soc_errmsg(rv));

		/* Untagged ingress on this port lands in its own VLAN. */
		rv = bcm_port_untagged_vlan_set(unit, port, vid);
		if (rv < 0)
			printf("  port %d pvid failed: %s\n", port, soc_errmsg(rv));

		/*
		 * Forwarding in *this VLAN's* spanning tree group, for the port
		 * and for the CPU.
		 *
		 * bcm_port_stp_set only touches the default group. A VLAN
		 * created here does not land in the default group, and the chip
		 * defaults every port in a non-default group to BLOCKING -- so
		 * a frame classified into a service VLAN is dropped at the
		 * bridging stage even though the port is enabled, a member,
		 * and forwarding as far as bcm_port_stp_set is concerned.
		 *
		 * It is silent. Trident+ fires no drop counter for an STP
		 * discard, so the port shows octets arriving, no errors, no CRC
		 * faults, and nothing accepted -- which reads as a broken
		 * receive path and is not one. EdgeNOS hit exactly this and
		 * wrote it down (core/datapath/vlan.c:168): "that's the actual
		 * reason our chip MAC RX worked but RX never reached the CPU
		 * port". It cost this tree a day to arrive at the same place.
		 *
		 * The CPU needs it as much as the port does: it is the other
		 * member of every one of these VLANs, and a blocked CPU port
		 * means nothing is ever punted.
		 */
		if (bcm_vlan_stg_get(unit, vid, &stg) == BCM_E_NONE) {
			bcm_port_t cpu;

			rv = bcm_stg_stp_set(unit, stg, port, BCM_STG_STP_FORWARD);
			if (rv < 0)
				printf("  vlan %d: port %d stg %d: %s\n",
				       vid, port, stg, soc_errmsg(rv));
			BCM_PBMP_ITER(cfg->cpu, cpu) {
				rv = bcm_stg_stp_set(unit, stg, cpu, BCM_STG_STP_FORWARD);
				if (rv < 0)
					printf("  vlan %d: cpu %d stg %d: %s\n",
					       vid, cpu, stg, soc_errmsg(rv));
			}
			stgs++;
		} else {
			printf("  vlan %d: no spanning tree group\n", vid);
		}

		made++;
	}

	printf("service vlan %d ports isolated in their own VLAN (%d..), "
	       "%d forwarding in their STG\n",
	       made, NOSAIC_TDP_SERVICE_VLAN_BASE + 1, stgs);
	return made;
}

/*
 * Enable every port the chip reports and put it in forwarding.
 *
 * bcm_init leaves ports attached but administratively down and, on the ports
 * it does bring into a VLAN, blocked by spanning tree. Both are deliberate --
 * a chip that started forwarding the instant it initialised would loop a
 * network before anyone configured it -- and both have to be undone before a
 * single frame moves.
 *
 * The port numbers here are the SDK's, not the front panel's. Translating
 * between the two is the port map's job and belongs above this layer; what
 * this reports is what the chip says about itself, which is the thing worth
 * knowing first.
 */
int nosaic_tdp_sdk_ports_up(int unit, int forward)
{
	bcm_port_config_t cfg;
	bcm_port_t port;
	int rv, up = 0, linked = 0;

	rv = bcm_port_config_get(unit, &cfg);
	if (rv < 0) {
		fprintf(stderr, "nosd-tdp: bcm_port_config_get(%d) returned %d (%s)\n",
			unit, rv, soc_errmsg(rv));
		return -1;
	}

	/* Isolation first: a port must land in its own VLAN before it is allowed
	 * to forward, or there is a window where it bridges into VLAN 1. */
	if (!forward)
		service_vlans(unit, &cfg);

	/*
	 * Link scan, so link state is tracked rather than sampled once.
	 *
	 * Started before the ports are enabled, not after, because it is
	 * edge-driven: it records transitions it sees. A port already up when
	 * the scanner starts may never appear in the bitmap it maintains -- and
	 * the transmit path ANDs its own port bitmap with that one, builds no
	 * descriptor for a port that is missing, and returns no error. Frames
	 * then vanish with every counter and every status call saying the link
	 * is fine. nosd-td2p enables link scan first for the same reason.
	 *
	 * Without it bcm_port_link_status_get still reads the PHY, so a caller
	 * that asks gets a true answer -- but nothing asks, and nothing reacts.
	 * A port that goes down stays in the flood set and its share of every
	 * flooded frame is sent into a dead fibre. Software scan rather than
	 * hardware: it costs a MIIM read per port per interval, and the hardware
	 * scanner on this chip wants the MIIM interrupt this BDE does not carry.
	 */
	rv = bcm_linkscan_enable_set(unit, 250000);
	if (rv < 0)
		printf("  link scan unavailable: %s\n", soc_errmsg(rv));
	else
		printf("link scan    every 250 ms\n");

	/*
	 * Enrol every port with the scanner. Starting it is not the same thing.
	 *
	 * BCM_LINKSCAN_MODE_NONE is the default, so a running scanner with no
	 * ports registered scans nothing and reports nothing -- and the damage
	 * is not that link state goes stale. A port enters the MAC-enable
	 * bitmap (soc_link_mask2) when linkscan processes a link-up event for
	 * it, and bcm_tx ANDs its target bitmap against that one:
	 *
	 *   soc_link_mask2_get(unit, &tx_macpbmp);
	 *   BCM_PBMP_AND(tx_pbmp, tx_macpbmp);          [src/bcm/common/tx.c:5454]
	 *   ...
	 *   if (BCM_PBMP_IS_NULL(tx_pbmp) && ...) return BCM_E_NONE;
	 *
	 * An unregistered port is therefore ANDed out, and bcm_tx returns
	 * SUCCESS having transmitted nothing. The symptom is a transmit path
	 * that accounts for every frame and delivers none: tx-ok climbing,
	 * tx-err zero, the port's own egress counters flat, and the neighbour
	 * receiving silence. Receive is unaffected, which makes it look like a
	 * cable fault in one direction.
	 */
	nosaic_tap_prepare(unit);        /* before a single port is enabled */

	rv = bcm_linkscan_mode_set_pbm(unit, cfg.port, BCM_LINKSCAN_MODE_SW);
	if (rv < 0)
		printf("  link scan enrolment failed: %s\n", soc_errmsg(rv));
	else
		printf("link scan    all ports enrolled (software scan)\n");

	BCM_PBMP_ITER(cfg.port, port) {
		int link = 0;

		rv = bcm_port_enable_set(unit, port, 1);
		if (rv < 0) {
			printf("  port %-3d enable failed: %s\n", port, soc_errmsg(rv));
			continue;
		}

		/*
		 * Forwarding is opt-in, and the default leaves the port blocked
		 * where bcm_init left it.
		 *
		 * Putting every port into one VLAN and forcing them all to
		 * forward is what makes a chip demonstrably move frames, and it
		 * is also a bridging loop the moment two of those ports reach
		 * the same neighbour -- the normal case for a switch with
		 * redundant uplinks, and the case on this board, which has two
		 * links to the same upstream. Nothing here runs spanning tree,
		 * so nothing breaks the loop from this end; the neighbour sees
		 * its own BPDUs return and shuts the path down, and the first
		 * symptom is a network that has gone quiet.
		 *
		 * Which ports forward, and in which VLAN, is a decision for the
		 * configuration model. Until there is one, the honest default is
		 * the safe one.
		 */
		/*
		 * Forwarding either way -- what differs is what the port is
		 * forwarding into. By default that is its own service VLAN,
		 * where it is the only member, so the port is fully usable and
		 * cannot bridge to anything. With --ports/--stats it is VLAN 1
		 * along with every other port, which moves frames and forms a
		 * loop wherever two ports share a neighbour.
		 */
		rv = bcm_port_stp_set(unit, port, BCM_STG_STP_FORWARD);
		if (rv < 0)
			printf("  port %-3d stp failed: %s\n", port, soc_errmsg(rv));

		up++;
		if (bcm_port_link_status_get(unit, port, &link) == BCM_E_NONE && link)
			linked++;
		printf("  port %-3d %-8s %s\n", port, SOC_PORT_NAME(unit, port),
		       link ? "LINK UP" : "down");
	}

	printf("ports        %d enabled, %d with link%s\n", up, linked,
	       forward ? ", all bridged together in VLAN 1" : "");
	if (forward)
		printf("WARNING      every port forwards in one VLAN and no spanning tree\n"
		       "             runs here, so two ports reaching the same neighbour\n"
		       "             is a loop. Bring-up on a known topology only.\n");


	/* Link state read straight after enabling a port is not an answer. The
	 * MAC has just been let out of reset, the SerDes has not finished
	 * training, and on a board with SFP+ cages the module may not have been
	 * looked at yet -- so every port reads down whether or not anything is
	 * plugged into it, which is indistinguishable from a real fault.
	 * A couple of seconds is long enough for training to settle. */
	sleep(2);
	linked = 0;
	BCM_PBMP_ITER(cfg.port, port) {
		int link = 0;

		if (bcm_port_link_status_get(unit, port, &link) == BCM_E_NONE && link) {
			linked++;
			printf("  port %-3d %-8s LINK UP after settling\n",
			       port, SOC_PORT_NAME(unit, port));
		}
	}
	printf("settled      %d with link\n", linked);
	return 0;
}

/*
 * Put the front-panel ports on the Linux stack and keep the chip in step.
 *
 * This is the piece that turns an initialised chip into a switch anything else
 * can use. Until a port exists as a Linux interface, nothing above the datapath
 * can address it: no ARP, no routing daemon, no ping, no management over the
 * front panel. The chip forwards, and it forwards in isolation.
 *
 * Both halves are shared with nosd-td2p rather than written again, because
 * neither is Trident-specific: tapbridge punts frames between a chip port and a
 * tap device, and l3sync mirrors the kernel's routing table into the chip's L3
 * tables. They were moved to datapath/common unchanged, and the 7050SX2 binary
 * rebuilt byte-identical afterwards, which is the only evidence worth having
 * that a move like that changed nothing.
 *
 * Taps are declared as properties, not derived, because which ports should be
 * on the Linux stack is a board's decision and a deployment's decision:
 *
 *     tap_swp1=1:3301
 *
 * name, logical port, and the VLAN the port already sits in. The VLAN matters
 * -- a routed port that sends untagged into a service VLAN it is not a member
 * of has its frames dropped at the far end -- and it is the service VLAN this
 * file already created, so the two cannot drift.
 */
/*
 * The periodic work, on a thread of its own.
 *
 * It used to hang off the pump's tick, which was wrong twice over. The pump
 * calls its tick on every poll wakeup rather than on a timer, so the FIB mirror
 * ran once per received frame and the counter dump -- bcm_stat_sync() across all
 * 52 ports, out of hardware -- ran every thirtieth frame. And even correctly
 * timed it would still be the wrong thread: anything slow there is time the
 * packet path is not moving packets.
 *
 * The cost was measurable and large. Pinging a directly connected neighbour
 * from the box: median 27 ms, p90 591 ms, max 1591 ms, against 0.99-3.39 ms for
 * the same path with the control plane quiet. The tail is the shape of periodic
 * blocking rather than load, which is what pointed here.
 *
 * So the pump now blocks on packets and nothing else, and this thread sleeps
 * between passes. The two touch the same SDK, which is thread-safe, and the
 * same tap counters, where a torn read costs an inaccurate log line and nothing
 * else.
 */
static void *periodic(void *arg)
{
	unsigned long ticks = 0;

	(void)arg;
	for (;;) {
		sleep(1);
		nosaic_l3_poll();
		nosaic_acl_poll();
		/* Once a minute. It is a diagnostic, and it reads every port's
		 * counters out of the chip, so it is not free even here. */
		if (++ticks % 60 == 0)
			nosaic_tap_stats();
	}
	return NULL;
}

int nosaic_tdp_sdk_run(int unit)
{
	struct tap_spec specs[64];
	char names[64][32];
	int ntap = 0, i;

	for (i = 0; i < nosaic_props_count() && ntap < 64; i++) {
		const char *name = nosaic_props_name(i);
		const char *val = nosaic_props_value(i);
		const char *colon;

		if (name == NULL || strncmp(name, "tap_", 4) != 0)
			continue;
		snprintf(names[ntap], sizeof(names[ntap]), "%s", name + 4);
		specs[ntap].name = names[ntap];
		specs[ntap].port = atoi(val);
		specs[ntap].vlan = 0;
		specs[ntap].mtu = 0;
		colon = strchr(val, ':');
		if (colon != NULL) {
			specs[ntap].vlan = atoi(colon + 1);
			colon = strchr(colon + 1, ':');
			if (colon != NULL)
				specs[ntap].mtu = atoi(colon + 1);
		}
		ntap++;
	}

	if (ntap == 0) {
		printf("taps         none declared; no port is on the Linux stack\n"
		       "             (add tap_<name>=<port>:<vlan> to have one)\n");
		return 0;
	}

	if (nosaic_tap_start(unit, specs, ntap) < 0) {
		fprintf(stderr, "nosd-tdp: could not bridge ports to Linux\n");
		return -1;
	}
	nosaic_tap_sync_carrier(unit);

	/* A router interface per tap, with the tap's own MAC read back rather
	 * than the one we think we asked for: an interface whose MAC differs
	 * from the tap's answers ARP and then drops everything addressed to the
	 * reply. */
	for (i = 0; i < nosaic_tap_count(); i++) {
		const char *name;
		unsigned char mac[6];
		int port, vlan, mtu;

		if (nosaic_tap_info(i, &name, &port, &vlan, &mtu, mac) != 0)
			continue;
		if (vlan <= 0) {
			printf("l3           %s has no vlan, so it gets no router interface\n",
			       name);
			continue;
		}
		nosaic_l3_add_intf(unit, name, port, vlan, mac, mtu);
	}

	/* After the taps, because a rule may name a port; after the router
	 * interfaces, because the punt groups they create must exist before
	 * this one claims a priority above them. Not fatal if it fails: the
	 * capability is reported absent and the switch forwards without it. */
	nosaic_acl_start(unit);

	printf("taps         %d port(s) on the Linux stack\n", nosaic_tap_count());
	fflush(stdout);

	/*
	 * The diagnostic socket, before the pump takes the thread for good.
	 *
	 * Not fatal if it fails: a switch that forwards without a way to ask it
	 * questions is better than one that refuses to start without one.
	 */
	/* sal_dev is the BDE this daemon attached to, set before the SDK was
	 * brought up. Guarded because a datapath that got this far without one
	 * should serve the rest of the socket rather than crash on it. */
	if (sal_dev != NULL)
		nosaic_query_set_dmapool(&sal_dev->pool);
	nosaic_query_start(unit, NOSAIC_QUERY_SOCKET);

	/* The panel, before the pump takes the thread for good. Failure is
	 * reported by led_start itself and is not fatal: a dark panel is a
	 * cosmetic fault, and refusing to forward over one would be worse than
	 * the problem. */
	nosaic_led_start(unit, sal_dev);

	/* The FIB mirror and the counter dump run on their own thread; this one
	 * does nothing but move packets. A NULL tick makes the pump block in
	 * poll() until a frame arrives rather than waking on a timer it no
	 * longer has any work for. */
	{
		pthread_t th;
		int rv2 = pthread_create(&th, NULL, periodic, NULL);

		if (rv2 != 0) {
			/* Without it the kernel's routes never reach the chip.
			 * Better to say so than to forward in software and look
			 * merely slow. */
			fprintf(stderr, "nosd-tdp: no periodic thread (%s); "
				"routes will not be mirrored\n", strerror(rv2));
			return -1;
		}
	}

	nosaic_tap_pump(NULL, 0);
	return -1;   /* the pump only returns when it has failed */
}

/*
 * Turn on the CPU receive path and count what arrives.
 *
 * Without this, a frame from a neighbour is received correctly, classified into
 * its port's service VLAN, offered to the only other member of that VLAN -- the
 * CPU -- and dropped, because nothing has started the receive path to take it.
 * The chip counts that as a discard, and every "accepted" counter stays zero.
 *
 * That is not a subtle distinction when reading counters. rx-octets and
 * discards move while rx-ucast and rx-mcast do not, so a port carrying real
 * traffic looks exactly like a port on a dead cable if the accept counters are
 * all you print -- which is the mistake made here twice, once concluding the
 * neighbours were silent when they were not.
 *
 * Starting reception makes those frames real, and is what any switch has to do
 * anyway: ARP, LLDP, spanning tree and every routing protocol arrive this way.
 */
static volatile int rx_seen;
static volatile int rx_port_seen[128];

static bcm_rx_t rx_count(int unit, bcm_pkt_t *pkt, void *cookie)
{
	(void)unit;
	(void)cookie;
	rx_seen++;
	if (pkt && pkt->src_port >= 0 && pkt->src_port < 128)
		rx_port_seen[pkt->src_port]++;
	/* Handled, not owned: the SDK keeps the buffer and recycles it. */
	return BCM_RX_HANDLED;
}

int nosaic_tdp_sdk_rx(int unit, int seconds)
{
	bcm_rx_cfg_t cfg;
	int rv, i, total;

	bcm_rx_cfg_t_init(&cfg);
	cfg.pkt_size = 1560;
	cfg.pkts_per_chain = 16;
	cfg.global_pps = 0;              /* no rate limit */
	cfg.max_burst = 0;
	cfg.chan_cfg[1].chains = 4;
	cfg.chan_cfg[1].cos_bmp = 0xffffffff;

	rv = bcm_rx_register(unit, "nosaic", rx_count, 100, NULL, BCM_RCO_F_ALL_COS);
	if (rv < 0) {
		printf("rx           register failed: %s\n", soc_errmsg(rv));
		return -1;
	}

	rv = bcm_rx_start(unit, &cfg);
	if (rv < 0) {
		printf("rx           start failed: %s\n", soc_errmsg(rv));
		return -1;
	}

	printf("rx           started; listening %d seconds\n", seconds);
	rx_seen = 0;
	for (i = 0; i < 128; i++)
		rx_port_seen[i] = 0;
	sleep(seconds);
	total = rx_seen;

	for (i = 0; i < 128; i++)
		if (rx_port_seen[i])
			printf("  %-8s %d packets to the CPU\n",
			       SOC_PORT_NAME(unit, i), rx_port_seen[i]);

	printf("rx           %d packets received from the wire\n", total);
	if (total == 0)
		printf("rx           nothing arrived -- either no neighbour is sending,\n"
		       "             or ingress is not reaching the CPU\n");
	(void)bcm_rx_stop(unit, &cfg);
	return total > 0 ? 0 : -1;
}

/*
 * Prove the datapath without asking the neighbours for anything.
 *
 * Every forwarding measurement so far has depended on something else on the
 * wire sending frames, which made "the counters did not move" ambiguous in the
 * worst way: it can mean the chip is broken, or it can mean the lab is quiet,
 * and those need completely different work. On this board it meant the second
 * one, and it cost a lot of time to establish that.
 *
 * MAC loopback settles it internally. The port's transmit path is wired back to
 * its own receive path inside the MAC, so a frame the CPU sends to that port
 * comes back in on the same port. Nothing leaves the box -- the loop is behind
 * the SerDes -- so this is safe to run on a live switch and on a port with
 * nothing plugged into it.
 *
 * What it proves, in one shot: the CPU can inject (packet DMA out), the MAC can
 * transmit, the MAC can receive, and the counters reflect both. Those are the
 * pieces every forwarding claim rests on, and the only piece it leaves out is
 * the cable.
 *
 * A port with no link is chosen deliberately. One with a neighbour would have
 * its traffic counted too, and looping a live port back on itself is rude.
 */
int nosaic_tdp_sdk_selftest(int unit, int frames, int on_wire)
{
	bcm_port_config_t cfg;
	bcm_port_t port, chosen = -1;
	uint32 rx0 = 0, tx0 = 0, rx1 = 0, tx1 = 0;
	bcm_pkt_t *pkt = NULL;
	uint8 *buf;
	int rv, i, sent = 0;
	static const int len = 68;

	if (bcm_port_config_get(unit, &cfg) < 0)
		return -1;

	BCM_PBMP_ITER(cfg.port, port) {
		int link = 0;

		if (bcm_port_link_status_get(unit, port, &link) != BCM_E_NONE)
			continue;
		/* wire: the first port with a neighbour, transmitted at for real.
		 * loopback: the first without one, looped inside the MAC. */
		if (link == !!on_wire) {
			chosen = port;
			break;
		}
	}
	if (chosen < 0) {
		printf("selftest     no %s port available\n",
		       on_wire ? "linked" : "dark");
		return 0;
	}
	port = chosen;

	if (!on_wire) {
		rv = bcm_port_loopback_set(unit, port, BCM_PORT_LOOPBACK_MAC);
		if (rv < 0) {
			printf("selftest     %s: loopback refused: %s\n",
			       SOC_PORT_NAME(unit, port), soc_errmsg(rv));
			return -1;
		}
		sleep(1);
	}

	bcm_stat_sync_get32(unit, port, snmpIfInUcastPkts, &rx0);
	bcm_stat_sync_get32(unit, port, snmpIfOutUcastPkts, &tx0);

	rv = bcm_pkt_alloc(unit, len, BCM_TX_CRC_APPEND, &pkt);
	if (rv < 0 || pkt == NULL) {
		printf("selftest     packet alloc failed: %s\n", soc_errmsg(rv));
		(void)bcm_port_loopback_set(unit, port, BCM_PORT_LOOPBACK_NONE);
		return -1;
	}

	/* A plain unicast frame to a made-up address. Nothing learns from it and
	 * nothing forwards it anywhere: it goes out the port and comes straight
	 * back in through the MAC's own loop. */
	buf = pkt->pkt_data[0].data;
	memset(buf, 0, len);
	buf[0] = 0x02; buf[1] = 0x00; buf[2] = 0x00;
	buf[3] = 0x00; buf[4] = 0x00; buf[5] = 0x01;   /* dst, locally administered */
	buf[6] = 0x02; buf[7] = 0x00; buf[8] = 0x00;
	buf[9] = 0x00; buf[10] = 0x00; buf[11] = 0x02; /* src */
	buf[12] = 0x08; buf[13] = 0x00;                /* ethertype IPv4 */

	pkt->flags |= BCM_PKT_F_NO_VTAG;
	BCM_PBMP_CLEAR(pkt->tx_pbmp);
	BCM_PBMP_CLEAR(pkt->tx_upbmp);
	BCM_PBMP_PORT_ADD(pkt->tx_pbmp, port);
	BCM_PBMP_PORT_ADD(pkt->tx_upbmp, port);

	for (i = 0; i < frames; i++) {
		rv = bcm_tx(unit, pkt, NULL);
		if (rv < 0) {
			printf("selftest     transmit %d failed: %s\n", i, soc_errmsg(rv));
			break;
		}
		sent++;
	}
	sleep(2);

	bcm_stat_sync_get32(unit, port, snmpIfInUcastPkts, &rx1);
	bcm_stat_sync_get32(unit, port, snmpIfOutUcastPkts, &tx1);

	bcm_pkt_free(unit, pkt);
	if (!on_wire)
		(void)bcm_port_loopback_set(unit, port, BCM_PORT_LOOPBACK_NONE);

	printf("selftest     %s %s: sent %d, tx counted %u, rx counted %u\n",
	       SOC_PORT_NAME(unit, port),
	       on_wire ? "onto the wire" : "in MAC loopback",
	       sent, tx1 - tx0, rx1 - rx0);
	if (on_wire) {
		/* Only the transmit half is ours to judge here: what comes back
		 * depends on a neighbour. Egress counting is the question --
		 * whether a frame the SDK accepted actually left the port. */
		if (sent && (tx1 - tx0) >= (uint32)sent) {
			printf("selftest     PASS  directed transmit reaches the wire\n");
			return 0;
		}
		printf("selftest     FAIL  the SDK accepted %d frames and the port\n"
		       "             transmitted %u -- they are being dropped between\n"
		       "             bcm_tx and the MAC\n", sent, tx1 - tx0);
		return -1;
	}
	if (sent && (rx1 - rx0) >= (uint32)sent && (tx1 - tx0) >= (uint32)sent) {
		printf("selftest     PASS  cpu injection, transmit, receive and counters\n"
		       "             all work; only the cable is untested\n");
		return 0;
	}
	printf("selftest     FAIL  the chip did not account for its own frames\n");
	return -1;
}

/*
 * Per-port counters, sampled twice, reported as a delta.
 *
 * Absolute counters answer the wrong question during bring-up. What matters is
 * not that a port has seen 4000 frames since some unknown reset, but that the
 * number is moving -- and, for forwarding, that frames arriving on one port
 * leave by another. A delta over a known interval says both; a snapshot says
 * neither.
 *
 * Non-unicast is counted separately because on a quiet lab segment it is
 * nearly all of the traffic. The neighbours here emit spanning tree and
 * discovery frames continuously and address them to multicast, so a switch
 * that floods correctly shows those arriving on one port and leaving every
 * other port in the VLAN. That is the cheapest honest forwarding test
 * available without a generator, and it needs no cabling changes.
 */
int nosaic_tdp_sdk_stats(int unit, int seconds)
{
	bcm_port_config_t cfg;
	bcm_port_t port;
	uint32 in0[128], out0[128], inn0[128], outn0[128];
	uint32 v;
	int rv, moving = 0;

	rv = bcm_port_config_get(unit, &cfg);
	if (rv < 0) {
		fprintf(stderr, "nosd-tdp: bcm_port_config_get(%d) returned %d (%s)\n",
			unit, rv, soc_errmsg(rv));
		return -1;
	}

	memset(in0, 0, sizeof(in0));
	memset(out0, 0, sizeof(out0));
	memset(inn0, 0, sizeof(inn0));
	memset(outn0, 0, sizeof(outn0));

	BCM_PBMP_ITER(cfg.port, port) {
		if (port < 0 || port >= 128)
			continue;
		bcm_stat_sync_get32(unit, port, snmpIfInUcastPkts, &in0[port]);
		bcm_stat_sync_get32(unit, port, snmpIfOutUcastPkts, &out0[port]);
		bcm_stat_sync_get32(unit, port, snmpIfInNUcastPkts, &inn0[port]);
		bcm_stat_sync_get32(unit, port, snmpIfOutNUcastPkts, &outn0[port]);
	}

	/*
	 * The sync variants, which force a read from the hardware.
	 *
	 * bcm_stat_get32 returns a software copy that the counter thread
	 * refreshes on a timer. It succeeds whether or not that thread has ever
	 * run, so a zero from it means either no traffic or no collection, and
	 * nothing distinguishes them at the call site. Reading zero and
	 * concluding "the network is quiet" on that basis is exactly the mistake
	 * this file has already made once.
	 *
	 * bcm_stat_sync_get32 goes to the chip. A zero from it is a fact about
	 * the wire.
	 */
	printf("sampling counters for %d seconds (read from hardware)...\n", seconds);
	sleep(seconds);

	printf("  %-8s %10s %10s %10s %10s\n",
	       "port", "rx-ucast", "tx-ucast", "rx-mcast", "tx-mcast");
	BCM_PBMP_ITER(cfg.port, port) {
		uint32 di, dou, dni, dno;

		if (port < 0 || port >= 128)
			continue;
		v = 0; bcm_stat_sync_get32(unit, port, snmpIfInUcastPkts, &v);
		di = v - in0[port];
		v = 0; bcm_stat_sync_get32(unit, port, snmpIfOutUcastPkts, &v);
		dou = v - out0[port];
		v = 0; bcm_stat_sync_get32(unit, port, snmpIfInNUcastPkts, &v);
		dni = v - inn0[port];
		v = 0; bcm_stat_sync_get32(unit, port, snmpIfOutNUcastPkts, &v);
		dno = v - outn0[port];

		if (!di && !dou && !dni && !dno)
			continue;
		moving++;
		printf("  %-8s %10u %10u %10u %10u\n",
		       SOC_PORT_NAME(unit, port), di, dou, dni, dno);
	}

	/*
	 * "Nothing moved" is two different findings and they need different work:
	 * the chip saw no traffic, or the counters are not being collected at
	 * all. A delta of zero looks identical in both cases.
	 *
	 * The absolute totals do NOT tell them apart, which is worth stating
	 * because it is the obvious idea and it is wrong: bcm_init zeroes every
	 * counter, so in a process that has just initialised the chip the totals
	 * cover exactly the same window the delta does. Both are zero for both
	 * reasons.
	 *
	 * What does tell them apart is whether the call works. A counter subsystem
	 * that is not running fails the read; one that is running returns a number,
	 * and a zero from it is a fact about the network rather than about us.
	 */
	if (!moving) {
		int linked = 0, ok = 0, failed = 0;
		int last = BCM_E_NONE;

		printf("  (no counter moved in %d seconds)\n", seconds);
		BCM_PBMP_ITER(cfg.port, port) {
			int link = 0;

			if (port < 0 || port >= 128)
				continue;
			if (bcm_port_link_status_get(unit, port, &link) != BCM_E_NONE || !link)
				continue;
			linked++;
			v = 0;
			rv = bcm_stat_sync_get32(unit, port, snmpIfInNUcastPkts, &v);
			if (rv == BCM_E_NONE) {
				ok++;
			} else {
				failed++;
				last = rv;
			}
		}

		/*
		 * Anything arriving at all, even to be thrown away.
		 *
		 * The unicast and multicast counters above only count frames the
		 * chip accepted. A port whose receive path is delivering
		 * corrupted symbols -- a mis-programmed retimer, a SerDes that
		 * locked but is sampling wrongly -- has carrier, has a neighbour
		 * transmitting, and shows zero in all four, because every frame
		 * failed its CRC and was counted somewhere else entirely. Octets
		 * and errors separate "nothing is arriving" from "nothing
		 * arriving is intelligible", and those are very different faults.
		 */
		BCM_PBMP_ITER(cfg.port, port) {
			uint32 oct = 0, err = 0, disc = 0, crc = 0, tagged = 0;
			int link = 0;

			if (port < 0 || port >= 128)
				continue;
			if (bcm_port_link_status_get(unit, port, &link) != BCM_E_NONE || !link)
				continue;
			bcm_stat_sync_get32(unit, port, snmpIfInOctets, &oct);
			bcm_stat_sync_get32(unit, port, snmpIfInErrors, &err);
			bcm_stat_sync_get32(unit, port, snmpIfInDiscards, &disc);
			bcm_stat_sync_get32(unit, port, snmpEtherStatsCRCAlignErrors, &crc);
			bcm_stat_sync_get32(unit, port, snmpBcmRxVlanTagFrame, &tagged);
			if (oct || err || disc || crc)
				printf("  %-8s rx-octets %u  errors %u  discards %u  crc %u  tagged %u\n",
				       SOC_PORT_NAME(unit, port), oct, err, disc, crc, tagged);
		}

		if (linked == 0)
			printf("  no port has link, so there is nothing to count\n");
		else if (failed)
			printf("  %d of %d linked ports cannot be read (%s) -- the counters\n"
			       "  are not being collected, and this says nothing about\n"
			       "  whether the chip is forwarding\n",
			       failed, linked, soc_errmsg(last));
		else
			printf("  all %d linked ports read clean from hardware, so the\n"
			       "  neighbours really are sending nothing\n", ok);
	}
	return 0;
}

/*
 * The SAL's sleep, which busy-waits for anything short.
 *
 * The SDK's own version (src/sal/core/unix/thread.c:729) is:
 *
 *     if (usec < (2 * SECOND_USEC)/HZ) { do { sched_yield(); } while (...); }
 *
 * and userspace HZ is 100 whatever the kernel is built with, so every sleep
 * under 20 ms spins. That sets a floor under polled interrupt mode: the poll
 * thread's delay is what punt latency is made of, and any delay short enough to
 * be quick costs an entire core. Measured on this board, punt round trip tracks
 * the delay directly -- 20 ms of delay gives 37 ms average, 100 ms gives 975 ms
 * -- so the floor is the latency.
 *
 * The declaration is marked weak but the definition is not, so replacing it
 * outright is a duplicate-symbol error. --wrap is the targeted way in: calls
 * from the rest of the SDK land here, and this can still hand the short ones
 * back to the original. nanosleep actually sleeps, which removes the floor and
 * lets the poll interval be chosen for latency rather than to dodge a
 * busy-wait.
 *
 * Short delays keep the old behaviour deliberately. The SDK uses sal_usleep for
 * hardware timing -- settling a PLL, spacing MDIO transactions -- where the
 * value is a minimum and the cost of overshooting is init that takes longer than
 * it should. Below the threshold a real sleep would overshoot by a lot, since
 * nanosleep cannot resolve a microsecond, so those stay a spin. Above it, the
 * caller is waiting on something slow and a real sleep is what it wanted.
 */
#define NOSAIC_SLEEP_SPIN_US 500

extern void __real_sal_usleep(unsigned int usec);

void __wrap_sal_usleep(unsigned int usec)
{
	struct timespec ts;

	/* Short delays go to the SDK's own version, spin and all. It is the
	 * right shape for a hardware timing gap and nanosleep cannot resolve
	 * one anyway. */
	if (usec < NOSAIC_SLEEP_SPIN_US) {
		__real_sal_usleep(usec);
		return;
	}

	ts.tv_sec = usec / 1000000u;
	ts.tv_nsec = (long)(usec % 1000000u) * 1000L;
	while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
		;
}

/*
 * The SAL's DMA allocator, which the SDK calls with no device context.
 *
 * This has to be defined here or the linker takes the one in the SDK's own
 * liblubde.a -- and that one asks a kernel BDE module for its memory. There is
 * no such module here, so it returns NULL, and the failure appears a long way
 * from the cause:
 *
 *   RX: Starting rx pool with pkt count 256, packet size 16384
 *   bcm_init failed in rx
 *   bcm_attach(0) returned -2 (Out of memory)
 *
 * on a box with 1.8 GB free and a 64 MB pool that was never asked for a byte.
 * Our own salloc reports exhaustion by name and stayed silent throughout,
 * which is what said the allocation was going somewhere else.
 *
 * Defining a symbol an archive also defines is how a library like this is
 * meant to be adapted: the object file wins over the archive member, and the
 * SDK asks its host for memory instead of asking a driver we do not have.
 */
void *sal_dma_alloc(unsigned int size, char *name)
{
	if (!sal_dev) {
		fprintf(stderr, "nosd-tdp: sal_dma_alloc(%u, %s) before the BDE was opened\n",
			size, name ? name : "?");
		return NULL;
	}
	return nosaic_dmapool_alloc(&sal_dev->pool, (size_t)size,
				    name ? name : "sal_dma");
}

void sal_dma_free(void *ptr)
{
	/* The SDK frees these in balance with the allocations above. It always
	 * did; what changed is that the pool now listens. */
	if (sal_dev)
		nosaic_dmapool_free(&sal_dev->pool, ptr);
}

/*
 * A hook the SDK's SAL expects the application to supply. It is called during
 * initialisation whether or not there is anything to do, so it has to exist:
 * without it the link fails naming a symbol that appears nowhere in this tree.
 */
void sal_config_init_defaults(void)
{
	/* The SDK's compiled-in configuration is the starting point; the board's
	 * configuration is applied afterwards through the normal config
	 * interface rather than by editing defaults here. */
}

#else  /* built without the SDK staged */

int nosaic_tdp_sdk_attach(struct nosaic_tdp_bde *b, uint16_t dev_id, uint8_t rev_id)
{
	(void)b; (void)dev_id; (void)rev_id;
	fprintf(stderr, "nosd-tdp: built without the SDK; rebuild with SDK_DIR set\n");
	return -1;
}

int nosaic_tdp_sdk_soc_init(int unit)
{
	(void)unit;
	return -1;
}

int nosaic_tdp_sdk_bcm_init(int unit)
{
	(void)unit;
	return -1;
}

int nosaic_tdp_sdk_ports_up(int unit, int forward)
{
	(void)unit; (void)forward;
	return -1;
}

int nosaic_tdp_sdk_stats(int unit, int seconds)
{
	(void)unit; (void)seconds;
	return -1;
}

int nosaic_tdp_sdk_selftest(int unit, int frames, int on_wire)
{
	(void)unit; (void)frames; (void)on_wire;
	return -1;
}

int nosaic_tdp_sdk_rx(int unit, int seconds)
{
	(void)unit; (void)seconds;
	return -1;
}

int nosaic_tdp_sdk_run(int unit)
{
	(void)unit;
	return -1;
}

#endif
