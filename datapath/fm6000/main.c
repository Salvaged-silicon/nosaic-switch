/* SPDX-License-Identifier: Apache-2.0 */
/*
 * nosd-fm6000 -- the datapath daemon for the Intel FM6000 "Alta".
 *
 * SPDX note aside, the first thing to say about this file is what it does NOT
 * do: it does not forward packets, it does not bring ports up, and it does not
 * program a forwarding table. The 7150S-52 port is at M1. Saying so here, in
 * the daemon's own banner and in the capabilities it reports, is deliberate --
 * a datapath that claims more than it does produces a switch that accepts
 * configuration and silently drops it on the floor.
 *
 * What it does today:
 *   - finds the chip, maps BAR0, and says whether it is really there
 *   - serves the switch-api socket, so the CLI works against this board and
 *     reports the truth about it
 *   - watches for the chip leaving the PCIe bus, and says so once, loudly
 *
 * That last one is not a placeholder for real work. On this silicon an
 * illegal access takes the endpoint off the bus while the link stays up, and
 * the host then sees stalls and RCU warnings somewhere unrelated, minutes
 * later, naming nothing. Something that watches for it and reports it at the
 * moment it happens is worth more than the next three features.
 *
 * There is no SDK under this. Every register this daemon will ever touch goes
 * through pci.c, and every address it uses is in regs.h with a note saying
 * where the address came from.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <sys/socket.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/neighbour.h>

static void kmsg(const char *msg)
{
	int fd = open("/dev/kmsg", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		write(fd, msg, strlen(msg));
		write(fd, "\n", 1);
		close(fd);
	}
	fprintf(stderr, "nosd-fm6000: KMSG: %s\n", msg);
}

#include "bist.h"
#include "boot.h"
#include "esched.h"
#include "dma.h"
#include "ffu.h"
#include "glort.h"
#include "l2f.h"
#include "lbs.h"
#include "memfill.h"
#include "parser.h"
#include "pci.h"
#include "pcie_init.h"
#include "routed.h"
#include "vlan.h"
#include "replay.h"
#include "mtu.h"
#include "sram.h"
#include "ring_own.h"
#include "boot_own.h"
#include "portmap.h"
#include "regs.h"
#include "saf.h"
#include "sbus.h"
#include "serdes.h"
#include "spico.h"
#include "ssched.h"
#include "sock.h"
#include "tap.h"

/*
 * How long to wait for the chip before failing.
 *
 * Long enough that the platform HAL releasing the ASIC from SCD reset is never
 * a race, short enough that a genuinely broken image fails its A/B trial while
 * somebody is still watching.
 */
#define FM_DEFAULT_WAIT_SECS 30

static volatile int running = 1;

/*
 * Pipeline init: the blocks that boot_cold() leaves zeroed and that the
 * forwarding path needs before frames can move.
 *
 * These are idempotent -- the same end state on every call -- so running them
 * on a chip that has already been through this once (e.g. nosd restarted) is
 * harmless. A nosd restart that skipped this and left the pipeline unconfigured
 * would be worse than one that re-ran 400 writes.
 */
static void pipeline_init(struct fm6000 *d)
{
	uint32_t fc_before, fc_after;
	unsigned n;
	int rv;

	fc_before = fm_fatal_count(d);
	kmsg("nosd-fm6000: pipeline_init entry");
	fprintf(stderr, "nosd-fm6000: pipeline_init entry: alive=%d fc=%u\n",
		fm_alive(d), fc_before);

	/*
	 * ESCHED is NOT written here. Writing the ESCHED block (0x002000-0x003fff)
	 * via PCIe while this daemon also holds the LBUS (SCD BAR1) mapping causes
	 * a chip fault that hangs the kernel. ESCHED is handled by the short-lived
	 * fm6000-esched-init tool, which holds only PCIe resource0 (no LBUS) and
	 * calls _exit(0) immediately after writing. Run it between fm6000-pcie-init
	 * and (re)starting this daemon.
	 */

	/*
	 * SAF init runs before fm_spico_load (see call site below) while
	 * BIST-established ECC is still valid. SPICO's ~39 soft resets corrupt
	 * SAF ECC, making fm_saf_init writes fatal here. Skip it.
	 */
	kmsg("nosd-fm6000: SAF init: skipped (written pre-SPICO)");
	fc_before = fm_fatal_count(d);

	/*
	 * Pre-initialise parser SRAM ECC with a zero-fill burst before
	 * writing the actual per-port seeds. The step-10 fill writes these
	 * banks early in the sequence; the ~235 resets from later banks clear
	 * all SRAM globally (soft self-resets preserve config registers, not
	 * SRAM); BIST does not cover these parser banks. After step 10+11 the
	 * ECC at 0x108200 is therefore uninitialised.
	 *
	 * A read from uninitialised ECC causes a HARD chip fault (needs SCD
	 * reset pulse -- measured 2026-10-13). A write from the management
	 * path also faults because the ECC RMW first reads the cluster and
	 * hits the bad ECC. The burst path (fm_mem_fill, check_writes off)
	 * matches how the step-10 fill initialised these banks and is the
	 * safe way to establish valid ECC before per-word writes follow.
	 *
	 * TICK_CFG=2 must be active before any write to parser SRAM; without
	 * it writes cause a hard chip fault (FATAL_COUNT 4→0) rather than the
	 * recoverable ECC soft-reset. It is written in boot.c before step 10's
	 * fill and must survive through BIST and esched init. Re-assert it
	 * here as a safeguard, and read it back first so the log can show
	 * whether the boot left it set (if 0x2 appears it was fine; if 0x0
	 * appears the fault was TICK_CFG dropping and this write fixes it).
	 */
	{
		uint32_t tick_cfg_val = 0;
		int pre_rv;

		(void)fm_rd(d, FM6000_SSCHED_TICK_CFG, &tick_cfg_val);
		/*
		 * TICK_CFG is 0x0 here: esched_init clears it (measured 2026-10-13)
		 * and writing 0x00f010 after the ring is running + ESCHED configured
		 * kills the chip (fatal write when ring is live, measured).
		 *
		 * Do NOT write TICK_CFG here. The ring clock domain is already running
		 * (kept by the FM6000 hardware once started); TICK_CFG=0 at this point
		 * is the hardware clearing the one-shot trigger after use. The parser
		 * SRAM pre-fill below goes through the burst path (fm_mem_fill,
		 * check_writes=0), which does not trigger ECC read-modify-write, so it
		 * initialises ECC without needing TICK_CFG=2 as an arming condition.
		 */
		fprintf(stderr, "nosd-fm6000: TICK_CFG at pipeline_init: 0x%x alive=%d\n",
			tick_cfg_val, fm_alive(d));

		kmsg("nosd-fm6000: parser pre-fill 0x100200 start");
		pre_rv = fm_mem_fill(d, 0x100200u, 14336u, 0u);
		fprintf(stderr, "nosd-fm6000: parser pre-fill 0x100200: %s\n",
			pre_rv == FM_OK ? "ok" : "failed");
		fc_after = fm_fatal_count(d);
		fprintf(stderr, "nosd-fm6000: parser pre-fill resets after: %u alive=%d\n",
			fc_after > fc_before ? fc_after - fc_before : 0,
			fm_alive(d));
		fm_clear_offbus(d);
		fc_before = fc_after;

		pre_rv = fm_mem_fill(d, 0x108000u, 152u, 0u);
		fprintf(stderr, "nosd-fm6000: parser pre-fill 0x108000: %s\n",
			pre_rv == FM_OK ? "ok" : "failed");

		pre_rv = fm_mem_fill(d, 0x108200u, 304u, 0u);
		fprintf(stderr, "nosd-fm6000: parser pre-fill 0x108200: %s alive=%d\n",
			pre_rv == FM_OK ? "ok" : "failed", fm_alive(d));
		fc_after = fm_fatal_count(d);
		fprintf(stderr, "nosd-fm6000: parser pre-fill resets: %u\n",
			fc_after > fc_before ? fc_after - fc_before : 0);
		fc_before = fc_after;
		fm_clear_offbus(d);
		{
			uint32_t ps = 0;
			char lbuf[80];
			(void)fm_rd(d, FM6000_PIN_STRAP, &ps);
			snprintf(lbuf, sizeof(lbuf),
				"nosd-fm6000: parser pre-fill done: pin_strap=0x%x alive=%d",
				ps, fm_alive(d));
			kmsg(lbuf);
		}
	}

	kmsg("nosd-fm6000: parser fields init start");
	rv = fm_parser_fields_init(d, &n);
	fc_after = fm_fatal_count(d);
	if (rv == FM_EOFFBUS) {
		fprintf(stderr,
			"nosd-fm6000: parser fields init: ECC pass (resets: %u); retrying\n",
			fc_after > fc_before ? fc_after - fc_before : 0);
		fc_before = fc_after;
		fm_clear_offbus(d);
		rv = fm_parser_fields_init(d, &n);
		fc_after = fm_fatal_count(d);
	}
	if (rv != FM_OK)
		fprintf(stderr, "nosd-fm6000: parser fields init failed (%d); resets during: %u\n",
			rv, fc_after > fc_before ? fc_after - fc_before : 0);
	else
		fprintf(stderr, "nosd-fm6000: parser fields: %u writes ok; resets during: %u\n",
			n, fc_after > fc_before ? fc_after - fc_before : 0);
	fc_before = fc_after;
	{
		uint32_t ps = 0;
		char lbuf[80];
		(void)fm_rd(d, FM6000_PIN_STRAP, &ps);
		snprintf(lbuf, sizeof(lbuf),
			"nosd-fm6000: parser fields done: pin_strap=0x%x alive=%d",
			ps, fm_alive(d));
		kmsg(lbuf);
	}

	/* CM watermarks (cmwm) and CM rest (cmrest) written in ssched.c
	 * post-settle block (TICK_CFG=2, IC=0).  Calling them here at
	 * TICK_CFG=0 with IC=1 kills the chip: the CM monitor catches
	 * SRAM mid-write → ECC fault. */
	/*
	 * Pre-fill LBS CAM before fm_lbs_init.
	 *
	 * LBS_CAM at 0x014000 is a 76-entry CAM. Like the CM-block SRAMs,
	 * its ECC is corrupted by SPICO's soft resets and must be initialized
	 * via the burst path before fm_lbs_init's fm_wr calls.
	 */
	{
		int pre_rv;

		pre_rv = fm_mem_fill(d, 0x014000u, 76u, 0u);  /* LBS_CAM: 76 ports */
		fc_after = fm_fatal_count(d);
		fm_clear_offbus(d);
		{
			uint32_t ps = 0;
			char lbuf[80];
			(void)fm_rd(d, FM6000_PIN_STRAP, &ps);
			snprintf(lbuf, sizeof(lbuf),
				"nosd-fm6000: LBS pre-fill: rv=%d pin_strap=0x%x alive=%d resets=%u",
				pre_rv, ps, fm_alive(d),
				fc_after > fc_before ? fc_after - fc_before : 0);
			kmsg(lbuf);
		}
		fc_before = fc_after;
	}

	kmsg("nosd-fm6000: LBS start");

	rv = fm_lbs_init(d, &n);
	if (rv != FM_OK)
		fprintf(stderr, "nosd-fm6000: LBS init failed (%d)\n", rv);
	else
		fprintf(stderr, "nosd-fm6000: LBS: %u writes ok\n", n);
	{
		uint32_t ps = 0;
		char lbuf[80];
		(void)fm_rd(d, FM6000_PIN_STRAP, &ps);
		snprintf(lbuf, sizeof(lbuf),
			"nosd-fm6000: LBS done: pin_strap=0x%x alive=%d",
			ps, fm_alive(d));
		kmsg(lbuf);
	}
	/*
	 * Pre-fill GLORT SRAM before fm_glort_init.
	 *
	 * fm_spico_load's ~39 chip soft self-resets corrupt GLORT_CAM (0x00e000)
	 * and GLORT_RAM (0x00e800) ECC. The first fm_wr inside fm_glort_init hits
	 * bad ECC in the chip's internal read-modify-write → hard chip fault, chip
	 * goes off the local bus. Established by install80 (2026-10-22): all phases
	 * through LBS show pin_strap=0x208; GLORT done shows pin_strap=0x0.
	 *
	 * The burst path (fm_mem_fill, check_writes=0) writes directly without ECC
	 * RMW, establishing valid ECC for value zero. Sizes from memfill.c banks[].
	 */
	kmsg("nosd-fm6000: GLORT pre-fill start");
	{
		int pre_rv;

		pre_rv = fm_mem_fill(d, 0x00e000u, 1024u, 0u);
		fprintf(stderr, "nosd-fm6000: GLORT_CAM pre-fill 0xe000: %s\n",
			pre_rv == FM_OK ? "ok" : "failed");

		pre_rv = fm_mem_fill(d, 0x00e800u, 2048u, 0u);
		fprintf(stderr, "nosd-fm6000: GLORT_RAM pre-fill 0xe800: %s\n",
			pre_rv == FM_OK ? "ok" : "failed");

		fc_after = fm_fatal_count(d);
		fprintf(stderr, "nosd-fm6000: GLORT pre-fill resets: %u alive=%d\n",
			fc_after > fc_before ? fc_after - fc_before : 0,
			fm_alive(d));
		fm_clear_offbus(d);
		fc_before = fc_after;
		{
			uint32_t ps = 0;
			char lbuf[80];
			(void)fm_rd(d, FM6000_PIN_STRAP, &ps);
			snprintf(lbuf, sizeof(lbuf),
				"nosd-fm6000: GLORT pre-fill done: pin_strap=0x%x alive=%d",
				ps, fm_alive(d));
			kmsg(lbuf);
		}
	}
	kmsg("nosd-fm6000: GLORT start");

	rv = fm_glort_init(d);
	{
		uint32_t glort_cam0 = 0xdeadbeef;
		uint32_t gt1 = 0xdeadbeef, gt3 = 0xdeadbeef;
		char lbuf[200];
		uint32_t ps = 0;
		/*
		 * GLORT_CAM[0] readback: verifies direct writes to 0xe000 landed.
		 * Also read GLORT_TABLE[1] and [3] -- the injection targets for et1
		 * and et2 respectively.  If these read 0 the forwarding table writes
		 * failed and DGLORT=1/3 injection would route nowhere.
		 *
		 * NOT reading MCAST_DEST_TABLE (0x240004/0x240005): that read caused
		 * a hard chip fault on 2026-10-22 (pin_strap 0x208→0x0), removed.
		 */
		if (rv == FM_OK) {
			(void)fm_rd(d, 0x00e000u, &glort_cam0);
			(void)fm_rd(d, 0x00014001u, &gt1);
			(void)fm_rd(d, 0x00014003u, &gt3);
		}
		(void)fm_rd(d, FM6000_PIN_STRAP, &ps);
		snprintf(lbuf, sizeof(lbuf),
			"nosd-fm6000: GLORT done: rv=%d pin_strap=0x%x alive=%d cam0=0x%x gt1=0x%08x gt3=0x%08x",
			rv, ps, fm_alive(d), glort_cam0, gt1, gt3);
		kmsg(lbuf);
		if (rv != FM_OK)
			fprintf(stderr, "nosd-fm6000: GLORT init failed (%d)\n", rv);
		else
			fprintf(stderr,
				"nosd-fm6000: GLORT: ok; CAM[0]=0x%08x "
				"TABLE[1]=0x%08x(et1,exp 0x0036ffc9) "
				"TABLE[3]=0x%08x(et2,exp 0x0035ffca)\n",
				glort_cam0, gt1, gt3);
	}
	/* FFU init is NOT called here: pipeline_init runs before AER is disabled
	 * (fm_pcie_serr_disable / fm_pcie_disable_root_aer_cmd at "install209").
	 * A chip self-reset during the 14,549-entry FFU bulk write causes a PCIe
	 * CTO, which fires AER while the mfence stalls, deadlocking the kernel.
	 * FFU is instead called in the pre-DMA block (after install209). */
	kmsg("nosd-fm6000: pipeline_init done");
}

static void nap_ms(long ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

	nanosleep(&ts, NULL);
}

/*
 * Forwarding state: DMA engine + TAP file descriptors for et1/et2.
 *
 * Only et1 and et2 are wired up -- they are the ports with cables in the lab.
 * Adding more ports is a matter of creating more TAPs and extending the table.
 */
#define FWD_NPORTS 2			/* the routed front-panel ports */
#define FWD_MAXSVI 16
#define FWD_MAXPORTS (FWD_NPORTS + FWD_MAXSVI)

struct fwd_port {
	int       tap_fd;
	uint16_t  glort;       /* ingress SGLORT (RX port identification) */
	uint16_t  tx_dglort;   /* inject DGLORT (TX destination) */
	uint16_t  tx_vlan;     /* install358: F64 tag VLAN field */
	char      name[16];
	unsigned  fp;          /* front-panel port of a routed port; 0 for an SVI */
	int       svi_vid;     /* the VLAN of an SVI; 0 for a routed port */
	volatile int switched; /* a routed port in a user VLAN: its tap is silent */
};

struct fwd_state {
	struct fm_dma    dma;
	struct fwd_port  ports[FWD_MAXPORTS];
};

static struct fwd_state g_fwd;
/*
 * Guards the port table against SVIs coming and going. Taken by the
 * forwarding thread around its uses of the table, and by the VLAN hooks --
 * which run under fm_cfg_lock, so the forwarding thread must never take
 * fm_cfg_lock while holding this (fib_sync runs outside it).
 */
static pthread_mutex_t g_fwd_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t g_router_mac[6];
static int g_have_router_mac;

static unsigned long g_rx_total = 0;

/* A received frame, its F64 tag and FCS removed, to a tap. */
static void rx_to_tap(int fd, const uint8_t *frame, uint16_t len)
{
	uint8_t stripped[4096];
	uint16_t stripped_len = len - FM6000_F64_LEN;

	if (stripped_len > sizeof(stripped))
		return;
	/* install366: the ASIC appends the 4-byte FCS to punted frames. */
	if (stripped_len >= 64)
		stripped_len -= 4;
	memcpy(stripped, frame, 12);				/* DMAC+SMAC */
	memcpy(stripped + 12, frame + 20, stripped_len - 12);	/* EType+payload */
	fm_tap_write(fd, stripped, stripped_len);
}

/* Called from DMA RX poll for each received frame. */
static void rx_deliver(void *ctx, const uint8_t *frame, uint16_t len)
{
	static unsigned long rx_unknown = 0;
	unsigned long rx_total;
	uint16_t sglort;
	int i;

	(void)ctx;

	/* Frame is DMAC(6) SMAC(6) F64(8) EType(2) Payload...
	 * Strip the F64 tag before delivering to the TAP.
	 * Minimum viable frame: 14 bytes of header + F64 + EType = 22 bytes. */
	if (len < 22)
		return;

	rx_total = ++g_rx_total;
	sglort = fm_f64_sglort(frame, len);

	/* Log first 8 frames with hex dump; every 100th unknown for diagnosis. */
	/* Diagnosis: while /tmp/rx-trace exists, every frame not sourced from
	 * our own router MAC is logged too (the CPU's own floods come back);
	 * with /tmp/rx-trace-all, those as well. */
	if (rx_total <= 32 || (rx_unknown > 0 && rx_unknown % 100 == 0) ||
	    ((!g_have_router_mac || memcmp(frame + 6, g_router_mac, 6) != 0) &&
	     access("/tmp/rx-trace", F_OK) == 0) ||
	    access("/tmp/rx-trace-all", F_OK) == 0) {
		uint16_t dump = len < 24 ? len : 24;
		uint16_t k;
		fprintf(stderr, "nosd-fm6000: DMA RX #%lu: sglort=%u len=%u bytes[0..%u]:",
			rx_total, sglort, len, dump - 1);
		for (k = 0; k < dump; k++)
			fprintf(stderr, " %02x", frame[k]);
		fprintf(stderr, "\n");
	}

	{
		/* The VLAN the frame was classified into, from the receive tag:
		 * an SVI's frames are its VLAN's, whichever port they came in on. */
		uint16_t vlan = (uint16_t)(((frame[14] << 8) | frame[15]) & 0x0fffu);
		int hit = -1;

		pthread_mutex_lock(&g_fwd_lock);
		for (i = 0; i < FWD_MAXPORTS; i++)
			if (g_fwd.ports[i].tap_fd >= 0 && g_fwd.ports[i].svi_vid == vlan) {
				hit = i;
				break;
			}
		for (i = 0; hit < 0 && i < FWD_NPORTS; i++)
			if (g_fwd.ports[i].tap_fd >= 0 && g_fwd.ports[i].glort == sglort &&
			    !g_fwd.ports[i].switched)
				hit = i;
		if (hit >= 0)
			rx_to_tap(g_fwd.ports[hit].tap_fd, frame, len);
		pthread_mutex_unlock(&g_fwd_lock);
		if (hit >= 0)
			return;
	}
	/* Not an SVI's VLAN and not a routed port's GLORT: nothing of ours. */
	rx_unknown++;
}

/*
 * Read FATAL_COUNT via a raw LBUS read (fm_rd_hazardous) that never touches
 * bus-2 Config Space.  fm_fatal_count() → fm_rd() → fm_check_offbus() reads
 * 0000:02:00.0/config (CF8/CFC) when LBUS returns 0xFFFF; on AMD RS780, that
 * Config Read stalls the CPU indefinitely when the FM6000 link is down.
 * Returns 0xFFFFFFFF when the chip is in FATAL (LBUS all-ones).
 */
static inline uint32_t fc_read_safe(struct fm6000 *d)
{
	uint32_t v;
	if (fm_rd_hazardous(d, FM6000_FATAL_COUNT, &v) != FM_OK)
		return 0xFFFFFFFFu;
	return v;
}

static void fc_mark(struct fm6000 *d, const char *tag)
{
	char b[224];
	uint32_t lfc = 0xFFFFFFFFu, ps = 0xFFFFFFFFu, ip[4] = {0}, fat[4] = {0};
	uint32_t fc = fc_read_safe(d);
	(void)fm_rd_hazardous(d, FM6000_LAST_FATAL_CODE, &lfc);
	(void)fm_rd_hazardous(d, FM6000_PIN_STRAP, &ps);
	for (int k = 0; k < 4; k++) {
		(void)fm_rd_hazardous(d, FM6000_SRAM_UNCORRECTABLE_IP + k, &ip[k]);
		(void)fm_rd_hazardous(d, FM6000_SRAM_UNCORRECTABLE_FATAL + k, &fat[k]);
	}
	snprintf(b, sizeof b, "nosd-fm6000: install287: fc=0x%08x lfc=0x%02x ps=0x%x"
		 " uip=%08x.%08x.%08x.%08x ufat=%08x.%08x.%08x.%08x @%s",
		 fc, lfc, ps, ip[3], ip[2], ip[1], ip[0], fat[3], fat[2], fat[1], fat[0], tag);
	kmsg(b);
}

#include "crm.h"
#include "crm_regions.h"
#include "crm_eos.h"
#include "bist_eos.h"
#include "ring_eos.h"
#include "player_eos.h"
#include "player2_eos.h"
#include "player3_eos.h"
#include "epl_eos.h"

#define INSTALL_BOOTCOLD 0

/* Vendor memory init: every region at its own register width, in hardware.
 * Returns 0, or -1 if the chip left the bus (the region named last did it). */
static int crm_init_regions_prefix(struct fm6000 *d, const char *prefix);
static int crm_fill_one(struct fm6000 *d, const struct fm_crm_region *g);

/* install338: EOS's own fill commands, verbatim, in order. Our generic
 * descriptor encoding got the size/shift geometry wrong for MCAST (SIZE_96
 * vs EOS SIZE_128, different block shifts), which hung the engine. */
static int crm_init_eos(struct fm6000 *d)
{
	char b[160];
	for (size_t k = 0; k < sizeof fm_crm_eos / sizeof fm_crm_eos[0]; k++) {
		const uint32_t *e = fm_crm_eos[k];
		uint32_t st = 1, ps = 0;
		int ms;
		(void)fm_wr(d, 0x01f080u, e[0]);
		(void)fm_wr(d, 0x01f081u, e[1]);
		(void)fm_wr(d, 0x01f100u, e[2]);
		(void)fm_wr(d, 0x01f101u, e[3]);
		(void)fm_wr(d, 0x01f200u, e[4]);
		(void)fm_wr(d, 0x01f180u, e[5]);
		(void)fm_wr(d, 0x01f181u, e[6]);
		(void)fm_wr(d, FM6000_CRM_CTRL, FM6000_CRM_CTRL_RUN);
		for (ms = 0; ms < 2000; ms++) {
			if (fm_rd_hazardous(d, FM6000_CRM_STATUS, &st) == FM_OK &&
			    !(st & FM6000_CRM_STATUS_RUNNING))
				break;
			nap_ms(1);
		}
		(void)fm_rd_hazardous(d, FM6000_PIN_STRAP, &ps);
		if (ps != 0x208u || ms >= 2000) {
			snprintf(b, sizeof b, "nosd-fm6000: install338: EOS fill #%zu base 0x%06x %s (status 0x%x ps 0x%x)",
				 k, e[2] & 0x3fffffu, ps != 0x208u ? "TOOK CHIP OFF BUS" : "TIMED OUT", st, ps);
			kmsg(b);
			if (ps != 0x208u)
				return -1;
		}
	}
	(void)fm_wr(d, FM6000_CRM_CTRL, 0u);
	snprintf(b, sizeof b, "nosd-fm6000: install338: all %zu EOS fills done", sizeof fm_crm_eos / sizeof fm_crm_eos[0]);
	kmsg(b);
	return 0;
}

/* install336: every region, in EOS's order, nothing skipped. */
static int crm_init_regions(struct fm6000 *d)
{
	if (1)
		return crm_init_eos(d);	/* install338 */
	char b[160];
	unsigned ok = 0, miss = 0;
	for (size_t k = 0; k < sizeof fm_crm_eos_order / sizeof fm_crm_eos_order[0]; k++) {
		const struct fm_crm_region *g = NULL;
		for (size_t r = 0; r < sizeof fm_crm_regions / sizeof fm_crm_regions[0]; r++)
			if (fm_crm_regions[r].base == fm_crm_eos_order[k]) { g = &fm_crm_regions[r]; break; }
		if (!g) { miss++; continue; }
		int rv = crm_fill_one(d, g);
		if (rv < 0) {
			snprintf(b, sizeof b, "nosd-fm6000: install336: EOS-order fill #%zu %s 0x%06x TOOK CHIP OFF BUS",
				 k, g->name, g->base);
			kmsg(b);
			return -1;
		}
		ok++;
	}
	snprintf(b, sizeof b, "nosd-fm6000: install336: EOS-order fills ok=%u not-in-table=%u", ok, miss);
	kmsg(b);
	return 0;
}

static int crm_fill_one(struct fm6000 *d, const struct fm_crm_region *g)
{
	static const unsigned size_of_width[5] = { 0, FM_CRM_SIZE_32, FM_CRM_SIZE_64,
						   FM_CRM_SIZE_96, FM_CRM_SIZE_128 };
	static const unsigned stride_of_width[5] = { 0, 1, 2, 4, 4 };
	uint32_t n0 = g->n0, n1 = g->n1, n2 = g->n2, s1 = g->s1, s2 = g->s2;
	char b[160];
	int rv = FM_OK;

	if (g->width < 1 || g->width > 4 || stride_of_width[g->width] != g->es)
		return 0;
	if (n1 > 1 && s1 == n0 * g->es) { n0 *= n1; n1 = 1; s1 = 0; }
	if (n1 == 1 && n2 > 1 && s2 == n0 * g->es) { n0 *= n2; n2 = 1; s2 = 0; }
	for (uint32_t i2 = 0; i2 < n2 && rv == FM_OK; i2++)
		for (uint32_t i1 = 0; i1 < n1 && rv == FM_OK; i1++)
			rv = fm_crm_memset(d, 0, g->base + i2 * s2 + i1 * s1, n0,
					   size_of_width[g->width], g->value);
	if (rv != FM_OK) {
		snprintf(b, sizeof b, "nosd-fm6000: install336: fill %s 0x%06x rv=%d fc=0x%x",
			 g->name, g->base, rv, fc_read_safe(d));
		kmsg(b);
	}
	{
		uint32_t ps = 0;
		(void)fm_rd_hazardous(d, FM6000_PIN_STRAP, &ps);
		return ps == 0x208u ? 0 : -1;	/* a dead chip reads 0 here */
	}
}

/* install317: only the regions whose name starts with prefix. */
static int crm_init_regions_prefix(struct fm6000 *d, const char *prefix)
{
	static const unsigned size_of_width[5] = { 0, FM_CRM_SIZE_32, FM_CRM_SIZE_64,
						   FM_CRM_SIZE_96, FM_CRM_SIZE_128 };
	static const unsigned stride_of_width[5] = { 0, 1, 2, 4, 4 };
	unsigned ok = 0, moved = 0, failed = 0;
	char b[192];

	for (size_t r = 0; r < sizeof fm_crm_regions / sizeof fm_crm_regions[0]; r++) {
		const struct fm_crm_region *g = &fm_crm_regions[r];
		if (strncmp(g->name, prefix, strlen(prefix)) != 0)
			continue;
		if (!*prefix && (strncmp(g->name, "ESCHED", 6) == 0 || strncmp(g->name, "MOD_", 4) == 0 || strncmp(g->name, "MCAST_", 6) == 0))
			continue;	/* install320/321: ESCHED and MOD fills time out and kill the chip */
		uint32_t n0 = g->n0, n1 = g->n1, n2 = g->n2, s1 = g->s1, s2 = g->s2;
		uint32_t fc0, fc1;
		int rv = FM_OK;

		if (g->width < 1 || g->width > 4 || stride_of_width[g->width] != g->es) {
			snprintf(b, sizeof b, "nosd-fm6000: install289: CRM %s SKIP width=%u es=%u",
				 g->name, g->width, g->es);
			kmsg(b);
			continue;
		}
		if (n1 > 1 && s1 == n0 * g->es) { n0 *= n1; n1 = 1; s1 = 0; }
		if (n1 == 1 && n2 > 1 && s2 == n0 * g->es) { n0 *= n2; n2 = 1; s2 = 0; }

		snprintf(b, sizeof b, "nosd-fm6000: install289: CRM %s 0x%06x begin", g->name, g->base);
		kmsg(b);
		fc0 = fc_read_safe(d);
		for (uint32_t i2 = 0; i2 < n2 && rv == FM_OK; i2++)
			for (uint32_t i1 = 0; i1 < n1 && rv == FM_OK; i1++)
				rv = fm_crm_memset(d, 0, g->base + i2 * s2 + i1 * s1, n0,
						   size_of_width[g->width], g->value);
		fc1 = fc_read_safe(d);
		if (fc1 == 0xFFFFFFFFu) {
			snprintf(b, sizeof b, "nosd-fm6000: install289: CRM %s TOOK CHIP OFF BUS rv=%d",
				 g->name, rv);
			kmsg(b);
			return -1;
		}
		if (rv != FM_OK || fc1 != fc0) {
			snprintf(b, sizeof b, "nosd-fm6000: install289: CRM %s rv=%d fc 0x%x->0x%x",
				 g->name, rv, fc0, fc1);
			kmsg(b);
			if (rv != FM_OK) failed++; else moved++;
		} else {
			ok++;
		}
	}
	snprintf(b, sizeof b, "nosd-fm6000: install289: CRM batch ok=%u fc_moved=%u failed=%u",
		 ok, moved, failed);
	kmsg(b);
	return 0;
}


static int g_install286_ran;
static int g_eos_ring342;
static int g_player343;
static int g_player348;
static int g_wd_fwd_hb;
static int g_late2000;
static int g_p3;

static unsigned g_cold_trial;
#define COLD_OWNTAIL	0x1u
static int g_epl354;	/* install354: also play EOS EPL writes */	/* install353: also play EOS trace 661176-end */	/* install352: EOS final SWEEPER_CFG_4=0x2000 after DMA init */	/* install351: heartbeats left before the watchdog is disarmed */

static void restore_bar_cmd(void);

static void bar0_probe(struct fm6000 *d, const char *tag)
{
	char b311[160];
	uint16_t c311 = 0;
	uint32_t bar311 = 0;
	int wla = fm_wait_link_active(2000);
	if (wla == FM_OK)
		restore_bar_cmd();
	int f311 = open("/sys/bus/pci/devices/0000:02:00.0/config", O_RDONLY);
	if (f311 >= 0) {
		(void)pread(f311, &c311, 2, 0x04);
		(void)pread(f311, &bar311, 4, 0x10);
		close(f311);
	}
	snprintf(b311, sizeof b311, "nosd-fm6000: install311: %s probe: link rv=%d cmd=0x%04x bar0=0x%08x regs=%p",
		 tag, wla, c311, bar311, (void *)d->pcie_regs);
	kmsg(b311);
	if (wla == FM_OK && d->pcie_regs && (c311 & 0x2)) {
		snprintf(b311, sizeof b311, "nosd-fm6000: install311: %s BAR0 READ next", tag);
		kmsg(b311);
		uint32_t v311 = d->pcie_regs[FM6000_DMA_STATUS / 4];
		snprintf(b311, sizeof b311, "nosd-fm6000: install311: %s BAR0 DMA_STATUS=0x%08x", tag, v311);
		kmsg(b311);
	}
}

/* The PCIe soft reset in the SerDes init zeroes the endpoint's own BAR0 and
 * Command. A rescan does not rewrite them for a device that never left the
 * bus, and memory requests to an undecoded BAR hang the RS780. */
static void restore_bar_cmd(void)
{
	const char *cfgp = "/sys/bus/pci/devices/0000:02:00.0/config";
	uint32_t bar0 = 0, bar1 = 0;
	uint16_t cmd = 0;
	char b[160];
	int fd = open(cfgp, O_RDWR);

	if (fd < 0) {
		kmsg("nosd-fm6000: install307: cannot open endpoint config");
		return;
	}
	(void)pread(fd, &cmd, 2, 0x04);
	(void)pread(fd, &bar0, 4, 0x10);
	(void)pread(fd, &bar1, 4, 0x14);
	snprintf(b, sizeof b, "nosd-fm6000: install307: endpoint before cmd=0x%04x bar0=0x%08x bar1=0x%08x",
		 cmd, bar0, bar1);
	kmsg(b);
	bar0 = 0xe2000000u; bar1 = 0; cmd = 0x0406;
	(void)pwrite(fd, &bar0, 4, 0x10);
	(void)pwrite(fd, &bar1, 4, 0x14);
	(void)pwrite(fd, &cmd, 2, 0x04);
	(void)pread(fd, &cmd, 2, 0x04);
	(void)pread(fd, &bar0, 4, 0x10);
	snprintf(b, sizeof b, "nosd-fm6000: install307: endpoint after cmd=0x%04x bar0=0x%08x", cmd, bar0);
	kmsg(b);
	close(fd);
}

/* install315: SCD watchdog (BAR0 0x120) around BAR0 probes, so a probe that
 * hangs the host power-cycles it in 60 s instead of needing the PDU. */
static volatile uint32_t *g_scd_wd;

static void wd_arm(void)
{
	if (!g_scd_wd) {
		int fd = open("/sys/bus/pci/devices/0000:04:00.0/resource0", O_RDWR | O_SYNC);
		if (fd >= 0) {
			void *m = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
			close(fd);
			if (m != MAP_FAILED)
				g_scd_wd = m;
		}
	}
	if (g_scd_wd)
		g_scd_wd[0x120 / 4] = 0xc0000000u | (g_scd_wd[0x120 / 4] & 0x1fff0000u) | 6000u;
}

static void wd_disarm(void)
{
	if (g_scd_wd)
		g_scd_wd[0x120 / 4] &= ~0x80000000u;
}

/* Read PIN_STRAP over BAR0 if the link is up and the endpoint decodes. */
static void bar0_mark(struct fm6000 *d, const char *tag)
{
	uint32_t vid = 0xffffffffu, v = 0xdeadbeefu;
	uint16_t cmd = 0;
	char b[192];
	int lk, fd;

	wd_arm();
	lk = fm_wait_link_active(500);
	fd = open("/sys/bus/pci/devices/0000:02:00.0/config", O_RDONLY);
	if (fd >= 0) {
		(void)pread(fd, &vid, 4, 0x00);
		(void)pread(fd, &cmd, 2, 0x04);
		close(fd);
	}
	if (lk == FM_OK && vid == 0x155b8086u && !(cmd & 0x2)) {
		restore_bar_cmd();
		fd = open("/sys/bus/pci/devices/0000:02:00.0/config", O_RDONLY);
		if (fd >= 0) {
			(void)pread(fd, &cmd, 2, 0x04);
			close(fd);
		}
	}
	if (lk == FM_OK && vid == 0x155b8086u && (cmd & 0x2) && d->pcie_regs) {
		snprintf(b, sizeof b, "nosd-fm6000: install315: %s BAR0 read next", tag);
		kmsg(b);
		nap_ms(400);	/* install316: let the 9600-baud console drain first */
		v = d->pcie_regs[FM6000_PIN_STRAP];
		snprintf(b, sizeof b, "nosd-fm6000: install315: %s BAR0 PIN_STRAP=0x%08x fc=0x%x",
			 tag, v, fc_read_safe(d));
	} else {
		snprintf(b, sizeof b, "nosd-fm6000: install315: %s BAR0 SKIPPED link=%d vid=0x%08x cmd=0x%04x regs=%p",
			 tag, lk, vid, cmd, (void *)d->pcie_regs);
	}
	kmsg(b);
	wd_disarm();
}

static void ring_mark(struct fm6000 *d, const char *tag)
{
	uint32_t trt = 0, jss = 0, pll = 0, ps = 0;
	char b[160];
	(void)fm_rd_hazardous(d, FM6000_SSCHED_TX_REPLACE_TOKEN, &trt);
	(void)fm_rd_hazardous(d, FM6000_JSS_CFG_8, &jss);
	(void)fm_rd_hazardous(d, FM6000_PLL_STATUS, &pll);
	(void)fm_rd_hazardous(d, FM6000_PIN_STRAP, &ps);
	snprintf(b, sizeof b, "nosd-fm6000: install301: TX_RT=0x%08x JSS_CFG_8=0x%x pll=0x%x ps=0x%x fc=0x%x @%s",
		 trt, jss, pll, ps, fc_read_safe(d), tag);
	kmsg(b);
}

/* PCIe SerDes re-init with the LBUS release/reopen install246 needs. */
static int pcie_lbus_cycle(struct fm6000 *d, int relink_only)
{
	char slot[FM_SLOT_LEN];
	volatile uint32_t *saved_regs = d->pcie_regs;
	size_t saved_bytes = d->pcie_bar_bytes;
	unsigned long saved_phys = d->pcie_bar_phys;
	int saved_fd = d->pcie_bar_fd;
	int br = d->banks_ready, bd = d->boot_done, sr = d->sched_ready;
	char b[128];
	int rv;

	snprintf(slot, sizeof slot, "%s", d->slot);
	if (relink_only == 1) {
		/* Link-down resets the chip's PCIe core; re-enable the endpoint
		 * with PCI_DMA_CFG set before the link comes back.
		 * install315: was `if (relink_only)`, which also caught mode 2, so
		 * the EdgeNOS-order branch below never ran. */
		(void)fm_upstream_link_disable(1);
		nap_ms(100);
		(void)fm_wr(d, FM6000_PCI_DMA_CFG, 0x35u);
		rv = fm_wr(d, FM6000_PCI_CORE_CTRL_1, 0x1c01fu);
	} else if (relink_only == 2) {
		/* install309: PCIe first, right after the reset, with the core
		 * fabric, mailbox and EPLs held -- the order the vendor's platform
		 * setup uses (ported from our EdgeNOS bring-up). */
		(void)fm_wr(d, FM6000_SCAN_CONFIG_DATA_IN, 0x88800000u); nap_ms(1);
		(void)fm_wr(d, FM6000_SCAN_CONFIG_DATA_IN, 0x88008000u); nap_ms(1);
		(void)fm_wr(d, FM6000_SCAN_CONFIG_DATA_IN, 0x80000040u);
		(void)fm_wr(d, FM6000_SCAN_CHAIN_DATA_IN, 0xffffffffu);
		(void)fm_wr(d, FM6000_DLL_CTRL, FM6000_DLL_CTRL_ENABLE); nap_ms(1);
		(void)fm_wr(d, FM6000_SOFT_RESET, 0x17u);
		(void)fm_wr(d, FM6000_SBUS_CFG, 0u); nap_ms(1);
		(void)fm_wr(d, FM6000_LCI_IM, 1u);
		(void)fm_wr(d, FM6000_SOFT_RESET, 0x16u);
		(void)fm_sbus_write(d, FM_SBUS_DEV_CONTROLLER, 0x0au, 0x4u);
		(void)fm_wr(d, FM6000_PCI_ENDIANISM, 0u);
		(void)fm_wr(d, FM6000_PCI_CFG_1, 0x02000000u);
		(void)fm_wr(d, FM6000_PCI_DMA_CFG, 0x35u);
		(void)fm_wr(d, FM6000_PCI_MASK_A, 0xffffffffu);
		(void)fm_wr(d, FM6000_PCI_MASK_B, 0xffffffffu);
		(void)fm_wr(d, FM6000_PCI_SERDES_CTRL_1, 0x0f121f34u);
		(void)fm_wr(d, FM6000_MGMT_PCIE_CLK, 0x3fffu);
		rv = fm_wr(d, FM6000_PCI_CORE_CTRL_1, 0x1c01fu);
	} else {
		rv = fm_pcie_serdes_init(d);
	}
	munmap((void *)d->regs, d->bar_bytes);
	close(d->bar_fd);
	d->regs = NULL;
	d->bar_fd = -1;
	nap_ms(5000);
	/* install315: mode 2 never disabled the link, so it does not touch the
	 * link-disable bit at all. */
	if (relink_only != 2)
		(void)fm_upstream_link_disable(0);
	{
		int lk = fm_wait_link_active(15000);
		for (int extra = 0; lk != FM_OK && relink_only == 2 && extra < 2; extra++)
			lk = fm_wait_link_active(15000);
		snprintf(b, sizeof b, "nosd-fm6000: install301: serdes rv=%d DLLLA rv=%d", rv, lk);
	}
	kmsg(b);
	if (fm_reopen_lbus_devmem(d, slot) != FM_OK) {
		kmsg("nosd-fm6000: install301: FATAL cannot reopen LBUS");
		return FM_ERR;
	}
	d->pcie_regs = saved_regs;
	d->pcie_bar_bytes = saved_bytes;
	d->pcie_bar_phys = saved_phys;
	d->pcie_bar_fd = saved_fd;
	d->banks_ready = br;
	d->boot_done = bd;
	d->sched_ready = sr;
	return rv;
}

/*
 * Keep the hardware IPv4 FIB in step with the kernel's.
 *
 * The kernel (and FRR above it) is the routing authority; this mirrors it:
 *   - every local address, and every front-panel connected subnet, goes to
 *     the CPU -- the second so the kernel can ARP for hosts it has not met;
 *   - every resolved ARP neighbour on a front-panel port becomes a next hop
 *     and a /32 to it;
 *   - every route via a front-panel gateway points at that gateway's next
 *     hop, or at the CPU until the gateway is resolved.
 * Routes out of the management port are not the switch's and are left out.
 * Rebuilt from scratch whenever the inputs change, never patched.
 */
#define FIB_MAX_NH	64
#define FIB_MAX_RT	480
#define FIB_NH_BASE	64u	/* clear of the indices the boot tables use */
#define FIB_MAX_GRP	32
#define FIB_GRP_BASE	1024u	/* ECMP groups' blocks */
#define FIB_GRP_SPAN	4096u
#define FIB_MAX_NHE	(FIB_MAX_NH + FIB_MAX_GRP * 4)	/* next hops plus group copies */

static int fwd_port_of(const struct fwd_state *fwd, const char *name)
{
	int k;

	for (k = 0; k < FWD_MAXPORTS; k++)
		if (fwd->ports[k].tap_fd >= 0 && !fwd->ports[k].switched &&
		    strcmp(name, fwd->ports[k].name) == 0)
			return k;
	return -1;
}

/* Kernel neighbours on the front-panel ports, both families, by netlink --
 * IPv6 neighbours are in no /proc file. */
struct fib_neigh {
	int family;
	uint8_t addr[16];
	uint8_t mac[6];
	int port;
};

static unsigned neigh_dump(const struct fwd_state *fwd, struct fib_neigh *out, unsigned max)
{
	struct {
		struct nlmsghdr nh;
		struct ndmsg nd;
	} req;
	static char buf[32768];
	unsigned n = 0;
	int fd, done = 0;

	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (fd < 0)
		return 0;
	memset(&req, 0, sizeof req);
	req.nh.nlmsg_len = NLMSG_LENGTH(sizeof(struct ndmsg));
	req.nh.nlmsg_type = RTM_GETNEIGH;
	req.nh.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	req.nd.ndm_family = AF_UNSPEC;
	if (send(fd, &req, req.nh.nlmsg_len, 0) < 0) {
		close(fd);
		return 0;
	}
	while (!done) {
		ssize_t len = recv(fd, buf, sizeof buf, 0);
		struct nlmsghdr *h;

		if (len <= 0)
			break;
		for (h = (struct nlmsghdr *)(void *)buf; NLMSG_OK(h, (unsigned)len);
		     h = NLMSG_NEXT(h, len)) {
			struct ndmsg *nd = NLMSG_DATA(h);
			struct rtattr *rta;
			int rl, have_dst = 0, have_ll = 0, port;
			char ifn[IF_NAMESIZE];
			struct fib_neigh e;

			if (h->nlmsg_type == NLMSG_DONE || h->nlmsg_type == NLMSG_ERROR) {
				done = 1;
				break;
			}
			if (h->nlmsg_type != RTM_NEWNEIGH ||
			    !(nd->ndm_state & (NUD_REACHABLE | NUD_STALE | NUD_DELAY |
					       NUD_PROBE | NUD_PERMANENT)) ||
			    if_indextoname((unsigned)nd->ndm_ifindex, ifn) == NULL ||
			    (port = fwd_port_of(fwd, ifn)) < 0)
				continue;
			memset(&e, 0, sizeof e);
			e.family = nd->ndm_family;
			e.port = port;
			rl = (int)RTM_PAYLOAD(h);
			for (rta = RTM_RTA(nd); RTA_OK(rta, rl); rta = RTA_NEXT(rta, rl)) {
				if (rta->rta_type == NDA_DST &&
				    RTA_PAYLOAD(rta) == (e.family == AF_INET ? 4u : 16u)) {
					memcpy(e.addr, RTA_DATA(rta), RTA_PAYLOAD(rta));
					have_dst = 1;
				} else if (rta->rta_type == NDA_LLADDR && RTA_PAYLOAD(rta) == 6) {
					memcpy(e.mac, RTA_DATA(rta), 6);
					have_ll = 1;
				}
			}
			if (have_dst && have_ll && n < max)
				out[n++] = e;
		}
	}
	close(fd);
	return n;
}

/* A kernel route out of the front panel: its paths as (gateway, port). */
#define FIB_MAX_PATHS 16
struct fib_kroute {
	int family;
	uint8_t dst[16];
	uint8_t plen;
	unsigned npath;
	struct { uint8_t gw[16]; int has_gw; int port; } path[FIB_MAX_PATHS];
};

/*
 * The main table's unicast routes, both families, by netlink: /proc/net/route
 * shows only the first next hop of a multipath route, which is exactly the
 * information ECMP needs. Routes with any path off the front panel are not
 * the switch's and are left out.
 */
static unsigned route_dump(const struct fwd_state *fwd, struct fib_kroute *out, unsigned max)
{
	struct {
		struct nlmsghdr nh;
		struct rtmsg rt;
	} req;
	static char buf[65536];
	unsigned n = 0;
	int fd, done = 0;

	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (fd < 0)
		return 0;
	memset(&req, 0, sizeof req);
	req.nh.nlmsg_len = NLMSG_LENGTH(sizeof(struct rtmsg));
	req.nh.nlmsg_type = RTM_GETROUTE;
	req.nh.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	req.rt.rtm_family = AF_UNSPEC;
	if (send(fd, &req, req.nh.nlmsg_len, 0) < 0) {
		close(fd);
		return 0;
	}
	while (!done) {
		ssize_t len = recv(fd, buf, sizeof buf, 0);
		struct nlmsghdr *h;

		if (len <= 0)
			break;
		for (h = (struct nlmsghdr *)(void *)buf; NLMSG_OK(h, (unsigned)len);
		     h = NLMSG_NEXT(h, len)) {
			struct rtmsg *rm = NLMSG_DATA(h);
			struct rtattr *rta;
			struct fib_kroute r;
			int rl, alen, oif = 0, bad = 0, has_gw = 0;
			uint8_t gw[16];
			uint32_t table;

			if (h->nlmsg_type == NLMSG_DONE || h->nlmsg_type == NLMSG_ERROR) {
				done = 1;
				break;
			}
			if (h->nlmsg_type != RTM_NEWROUTE || rm->rtm_type != RTN_UNICAST ||
			    (rm->rtm_family != AF_INET && rm->rtm_family != AF_INET6))
				continue;
			alen = rm->rtm_family == AF_INET ? 4 : 16;
			memset(&r, 0, sizeof r);
			memset(gw, 0, sizeof gw);
			r.family = rm->rtm_family;
			r.plen = rm->rtm_dst_len;
			table = rm->rtm_table;
			rl = (int)RTM_PAYLOAD(h);
			for (rta = RTM_RTA(rm); RTA_OK(rta, rl); rta = RTA_NEXT(rta, rl)) {
				if (rta->rta_type == RTA_TABLE && RTA_PAYLOAD(rta) == 4)
					memcpy(&table, RTA_DATA(rta), 4);
				else if (rta->rta_type == RTA_DST && (int)RTA_PAYLOAD(rta) == alen)
					memcpy(r.dst, RTA_DATA(rta), (size_t)alen);
				else if (rta->rta_type == RTA_GATEWAY && (int)RTA_PAYLOAD(rta) == alen) {
					memcpy(gw, RTA_DATA(rta), (size_t)alen);
					has_gw = 1;
				} else if (rta->rta_type == RTA_OIF && RTA_PAYLOAD(rta) == 4)
					memcpy(&oif, RTA_DATA(rta), 4);
				else if (rta->rta_type == RTA_MULTIPATH) {
					struct rtnexthop *nhp = RTA_DATA(rta);
					int ml = (int)RTA_PAYLOAD(rta);

					while (ml >= (int)sizeof(*nhp) && nhp->rtnh_len >= sizeof(*nhp) &&
					       (int)nhp->rtnh_len <= ml) {
						char ifn[IF_NAMESIZE];
						struct rtattr *a2 = RTNH_DATA(nhp);
						int al = nhp->rtnh_len - (int)sizeof(*nhp);

						if (r.npath < FIB_MAX_PATHS) {
							r.path[r.npath].port =
								if_indextoname((unsigned)nhp->rtnh_ifindex, ifn) != NULL
								? fwd_port_of(fwd, ifn) : -1;
							if (r.path[r.npath].port < 0)
								bad = 1;
							for (; RTA_OK(a2, al); a2 = RTA_NEXT(a2, al))
								if (a2->rta_type == RTA_GATEWAY &&
								    (int)RTA_PAYLOAD(a2) == alen) {
									memcpy(r.path[r.npath].gw, RTA_DATA(a2), (size_t)alen);
									r.path[r.npath].has_gw = 1;
								}
							r.npath++;
						}
						ml -= NLMSG_ALIGN(nhp->rtnh_len);
						nhp = RTNH_NEXT(nhp);
					}
				}
			}
			if (table != RT_TABLE_MAIN)
				continue;
			if (r.npath == 0) {
				char ifn[IF_NAMESIZE];

				r.path[0].port = oif && if_indextoname((unsigned)oif, ifn) != NULL
						 ? fwd_port_of(fwd, ifn) : -1;
				memcpy(r.path[0].gw, gw, sizeof gw);
				r.path[0].has_gw = has_gw;
				r.npath = 1;
				if (r.path[0].port < 0)
					bad = 1;
			}
			if (!bad && n < max)
				out[n++] = r;
		}
	}
	close(fd);
	return n;
}

static void fib_sync(struct fm6000 *d, const struct fwd_state *fwd)
{
	/* Next hops are (MAC, port), with an index that stays put: IPv4 .25 and
	 * its IPv6 link-local are one neighbour and share one entry. */
	static struct { uint8_t mac[6]; int port; } nh_key[FIB_MAX_NH];
	static unsigned nh_used;
	static uint64_t last_sig;
	static int have_last;
	static struct fib_neigh ne[2 * FIB_MAX_NH];
	static struct fm_fib6_route rt6[FIB_MAX_RT];
	static struct fm_fib_nh nh[FIB_MAX_NHE];
	static struct fm_fib_route rt[FIB_MAX_RT];
	unsigned nnh = 0, nrt = 0, nrt6 = 0, nne, nent = 0, k, j;
	uint64_t sig = 1469598103934665603ull;
	struct ifaddrs *ifa, *p;
	int rv, rv6 = FM_OK;

#define RT_ADD(n_, l_, h_) do { if (nrt < FIB_MAX_RT) { \
	rt[nrt].net = (n_); rt[nrt].plen = (uint8_t)(l_); rt[nrt].nh = (h_); rt[nrt].paths = 1; nrt++; } } while (0)
#define RT6_ADD(a_, l_, h_) do { if (nrt6 < FIB_MAX_RT) { \
	memcpy(rt6[nrt6].addr, (a_), 16); rt6[nrt6].plen = (uint8_t)(l_); rt6[nrt6].nh = (h_); rt6[nrt6].paths = 1; nrt6++; } } while (0)

	if (getifaddrs(&ifa) != 0)
		return;
	for (p = ifa; p != NULL; p = p->ifa_next) {
		if (p->ifa_addr == NULL)
			continue;
		if (p->ifa_addr->sa_family == AF_INET && p->ifa_netmask != NULL) {
			uint32_t a = ntohl(((const struct sockaddr_in *)(const void *)p->ifa_addr)->sin_addr.s_addr);
			uint32_t m = ntohl(((const struct sockaddr_in *)(const void *)p->ifa_netmask)->sin_addr.s_addr);

			if ((a >> 24) == 127)
				continue;
			RT_ADD(a, 32, -1);
			if (fwd_port_of(fwd, p->ifa_name) >= 0)
				RT_ADD(a & m, __builtin_popcount(m), -1);
		} else if (p->ifa_addr->sa_family == AF_INET6) {
			const uint8_t *a6 = ((const struct sockaddr_in6 *)(const void *)p->ifa_addr)->sin6_addr.s6_addr;

			/* Global addresses only; link-local is covered by fe80::/10. */
			if ((a6[0] & 0xe0) == 0x20)
				RT6_ADD(a6, 128, -1);
		}
	}
	freeifaddrs(ifa);
	{
		static const uint8_t ll[16] = { 0xfe, 0x80 };

		RT6_ADD(ll, 10, -1);
	}

	nne = neigh_dump(fwd, ne, 2 * FIB_MAX_NH);
	fm_mtu_begin();
	for (k = 0; k < nne; k++) {
		int idx;

		for (j = 0; j < nh_used; j++)
			if (nh_key[j].port == ne[k].port && memcmp(nh_key[j].mac, ne[k].mac, 6) == 0)
				break;
		if (j == nh_used) {
			if (nh_used >= FIB_MAX_NH)
				continue;
			memcpy(nh_key[j].mac, ne[k].mac, 6);
			nh_key[j].port = ne[k].port;
			nh_used++;
		}
		idx = (int)(FIB_NH_BASE + j);
		for (j = 0; j < nnh && nh[j].index != (unsigned)idx; j++)
			;
		if (j == nnh && nnh < FIB_MAX_NH) {
			nh[nnh].index = (unsigned)idx;
			memcpy(nh[nnh].mac, ne[k].mac, 6);
			nh[nnh].vlan = fwd->ports[ne[k].port].tx_vlan;
			/* the egress port's MTU class: a routed frame longer than
			 * its MTU is punted to the kernel (mtu.c, l3ar.c) */
			nh[nnh].mtu_class = (uint8_t)fm_mtu_class(d, fm_port_mtu_read(d,
				atoi(fwd->ports[ne[k].port].name + 2)));
			nnh++;
		}
		if (ne[k].family == AF_INET)
			RT_ADD(((uint32_t)ne[k].addr[0] << 24) | ((uint32_t)ne[k].addr[1] << 16) |
			       ((uint32_t)ne[k].addr[2] << 8) | ne[k].addr[3], 32, idx);
		else if ((ne[k].addr[0] & 0xe0) == 0x20)
			RT6_ADD(ne[k].addr, 128, idx);
	}

	/* The next hop for a gateway, by address and port; -1 (CPU) if unresolved. */
#define NH_OF(fam_, a_, port_) ({ int h_ = -1; \
	for (unsigned q_ = 0; q_ < nne; q_++) \
		if (ne[q_].family == (fam_) && ne[q_].port == (port_) && \
		    memcmp(ne[q_].addr, (a_), (fam_) == AF_INET ? 4 : 16) == 0) \
			for (unsigned r_ = 0; r_ < nh_used; r_++) \
				if (nh_key[r_].port == (port_) && memcmp(nh_key[r_].mac, ne[q_].mac, 6) == 0) \
					h_ = (int)(FIB_NH_BASE + r_); \
	h_; })

	/*
	 * Routes, both families, from netlink so every path of a multipath
	 * route is seen. A route via gateways points at the gateway's next
	 * hop; several gateways make an ECMP group -- a block of consecutive
	 * next-hop entries the chip picks among by L3 hash, kept at a stable
	 * base for the same member set. Any unresolved gateway sends the route
	 * to the CPU until it resolves. A route with no gateway is connected
	 * and goes to the CPU, which ARPs.
	 */
	{
		static struct fib_kroute kr[FIB_MAX_RT];
		static struct { unsigned n; int member[FIB_MAX_PATHS]; unsigned base; } grp[FIB_MAX_GRP];
		static unsigned ngrp, grp_next = FIB_GRP_BASE;
		unsigned nk = route_dump(fwd, kr, FIB_MAX_RT), r2;

		for (r2 = 0; r2 < nk; r2++) {
			struct fib_kroute *k = &kr[r2];
			int h[FIB_MAX_PATHS], nh_route = -1, paths = 1, connected = 1, ok = 1;
			unsigned p2, g;

			for (p2 = 0; p2 < k->npath; p2++) {
				if (!k->path[p2].has_gw) {
					h[p2] = -1;
					continue;
				}
				connected = 0;
				h[p2] = NH_OF(k->family, k->path[p2].gw, k->path[p2].port);
				if (h[p2] < 0)
					ok = 0;
			}
			if (connected) {
				if (k->family == AF_INET6 &&
				    (k->dst[0] == 0xff || (k->dst[0] == 0xfe && (k->dst[1] & 0xc0) == 0x80)))
					continue;	/* multicast, link-local: handled above */
			} else if (!ok) {
				nh_route = -1;		/* to the CPU until it resolves */
			} else if (k->npath == 1 || fm_nh_range(k->npath) < 0) {
				nh_route = h[0];	/* one path, or a count with no encoding */
			} else {
				/* Sorted, so the same set is the same group. */
				for (p2 = 1; p2 < k->npath; p2++)
					for (g = p2; g > 0 && h[g - 1] > h[g]; g--) {
						int t = h[g]; h[g] = h[g - 1]; h[g - 1] = t;
					}
				for (g = 0; g < ngrp; g++)
					if (grp[g].n == k->npath &&
					    memcmp(grp[g].member, h, k->npath * sizeof(int)) == 0)
						break;
				if (g == ngrp && ngrp < FIB_MAX_GRP &&
				    grp_next + k->npath < FIB_GRP_BASE + FIB_GRP_SPAN) {
					grp[g].n = k->npath;
					memcpy(grp[g].member, h, k->npath * sizeof(int));
					grp[g].base = grp_next;
					grp_next += k->npath;
					ngrp++;
				}
				if (g < ngrp) {
					/* The group's entries are copies of its members'. */
					for (p2 = 0; p2 < k->npath && nnh < FIB_MAX_NHE; p2++) {
						unsigned m;

						for (m = 0; m < nnh && nh[m].index != (unsigned)h[p2]; m++)
							;
						if (m == nnh)
							continue;
						nh[nnh] = nh[m];
						nh[nnh].index = grp[g].base + p2;
						nnh++;
					}
					nh_route = (int)grp[g].base;
					paths = (int)k->npath;
				} else {
					nh_route = h[0];
				}
			}
			if (k->family == AF_INET) {
				uint32_t a4 = ((uint32_t)k->dst[0] << 24) | ((uint32_t)k->dst[1] << 16) |
					      ((uint32_t)k->dst[2] << 8) | k->dst[3];

				if (nrt < FIB_MAX_RT) {
					rt[nrt].net = a4;
					rt[nrt].plen = k->plen;
					rt[nrt].nh = nh_route;
					rt[nrt].paths = (uint8_t)paths;
					nrt++;
				}
			} else if (nrt6 < FIB_MAX_RT) {
				memcpy(rt6[nrt6].addr, k->dst, 16);
				rt6[nrt6].plen = k->plen;
				rt6[nrt6].nh = nh_route;
				rt6[nrt6].paths = (uint8_t)paths;
				nrt6++;
			}
		}
	}
#undef NH_OF
#undef RT_ADD
#undef RT6_ADD

	/* Fingerprint the inputs; reprogram only on change. */
	for (k = 0; k < nrt; k++)
		sig = (sig ^ (((uint64_t)rt[k].net << 16) ^ ((uint64_t)rt[k].plen << 8) ^
			      ((uint64_t)rt[k].paths << 48) ^
			      (uint64_t)(uint32_t)rt[k].nh)) * 1099511628211ull;
	for (k = 0; k < nrt6; k++) {
		for (j = 0; j < 16; j++)
			sig = (sig ^ rt6[k].addr[j]) * 1099511628211ull;
		sig = (sig ^ ((uint64_t)rt6[k].plen << 8) ^ ((uint64_t)rt6[k].paths << 48) ^
		       (uint64_t)(uint32_t)rt6[k].nh) * 1099511628211ull;
	}
	for (k = 0; k < nnh; k++)
		for (j = 0; j < 6; j++)
			sig = (sig ^ nh[k].mac[j] ^ ((uint64_t)nh[k].index << 8) ^
			       ((uint64_t)nh[k].mtu_class << 40)) * 1099511628211ull;
	if (have_last && sig == last_sig)
		return;

	pthread_mutex_lock(&fm_cfg_lock);
	rv = fm_fib_program(d, nh, nnh, rt, nrt, &nent);
	if (rv == FM_OK)
		rv6 = fm_fib6_program(d, rt6, nrt6);
	pthread_mutex_unlock(&fm_cfg_lock);
	{
		char b2[200];

		snprintf(b2, sizeof b2,
			 "nosd-fm6000: fib: %u v4 routes -> %u entries (%s), %u v6 routes (%s), %u next hops",
			 nrt, nent, rv == FM_OK ? "ok" : "FAILED", nrt6,
			 rv != FM_OK ? "skipped" : rv6 == FM_OK ? "ok" : "FAILED", nnh);
		kmsg(b2);
	}
	if (rv == FM_OK && rv6 == FM_OK) {
		last_sig = sig;
		have_last = 1;
	}
}

static void *fwd_thread(void *arg)
{
	struct fwd_state *fwd = arg;
	uint8_t txbuf[4096];
	struct timeval tv;
	fd_set rfds;
	int maxfd, i, n;
	time_t last_log = 0;
	unsigned long rx_poll_count = 0;
	unsigned long tx_sent = 0, tx_ringfull = 0;
	uint32_t last_fc = fc_read_safe(fwd->dma.d);
	unsigned long poll_since_fc_check = 0;

	for (;;) {
		/* Poll DMA RX (non-blocking) */
		rx_poll_count++;
		poll_since_fc_check++;
		fm_dma_rx_poll(&fwd->dma, 16, rx_deliver, NULL);
		fm_dma_tx_reclaim(&fwd->dma);

		/* Check for chip self-resets every ~100ms (100 poll iterations).
		 * A soft self-reset clears DMA ring base address registers to 0;
		 * without reprogram the FM6000 DMA-writes received frames to
		 * physical address 0 (the x86 IDT), corrupting the kernel.
		 * Re-programming the rings after a reset restores correct addresses. */
		if (poll_since_fc_check >= 100) {
			uint32_t fc = fc_read_safe(fwd->dma.d);
			poll_since_fc_check = 0;
			/* install357: a single all-ones read is a local-bus glitch (another
			 * LBUS user such as fm6000-probe), not a reset: re-read 5 times
			 * over 50 ms and only act if the change persists. */
			if (fc != last_fc) {
				int k, same = 0;
				for (k = 0; k < 5; k++) {
					usleep(10000);
					if (fc_read_safe(fwd->dma.d) == last_fc)
						same++;
				}
				if (same > 0) {
					static unsigned long glitches;
					if (++glitches <= 20) {
						char gm[128];
						snprintf(gm, sizeof(gm),
							"nosd-fm6000: install357: FATAL_COUNT glitch %u->%u ignored (%d/5 reads normal)",
							last_fc, fc, same);
						kmsg(gm);
					}
					fc = last_fc;
				}
			}
			if (fc != last_fc) {
				char hb[128];
				snprintf(hb, sizeof(hb),
					"nosd-fm6000: RESET during DMA: fc %u->%u rx_polls=%lu -- awaiting stability",
					last_fc, fc, rx_poll_count);
				kmsg(hb);
				last_fc = fc;

				/* Wait for FATAL_COUNT to stabilise (2 s clean window)
				 * before restoring Bus Master or reprogramming DMA.
				 *
				 * Use fc_read_safe() (fm_rd_hazardous) not fm_fatal_count():
				 * fm_fatal_count → fm_rd → fm_check_offbus reads bus-2
				 * Config Space via CF8/CFC, which stalls the CPU indefinitely
				 * on AMD RS780 when the FM6000 link is down (FATAL). */
				{
					uint32_t prev_fc = fc_read_safe(fwd->dma.d);
					int stbl = 0, j;

					fm_clear_offbus(fwd->dma.d);
					for (j = 0; j < 40 && stbl < 4; j++) {
						struct timespec ts = { 0, 500000000L };
						uint32_t cur_fc;

						nanosleep(&ts, NULL);
						cur_fc = fc_read_safe(fwd->dma.d);
						if (cur_fc == prev_fc &&
						    cur_fc != 0xFFFFFFFFu)
							stbl++;
						else {
							stbl = 0;
							prev_fc = cur_fc;
							last_fc = cur_fc;
						}
					}
				}

				/* Restore Memory Space + Bus Master.
				 * pciehp's probe() no longer does this (DLLSCE disabled
				 * in fm6000_kdrv after the first stable probe).
				 * fm_pcie_enable_portio waits for Link Active before
				 * writing, so this is safe even if stability is marginal. */
				fm_pcie_enable_portio(2, 0, 0);

				/* After SSCHED MASTER_RESET, the PCIe link bounces.
				 * DL_Init runs while BusMaster=0 → FM6000 advertises
				 * 0 PD (Posted-Data) flow-control credits.  With 0 PD
				 * credits the RS780 cannot forward any Memory Write
				 * TLPs to the FM6000 (BAR0 or BAR1).  The first BAR0
				 * write in pipeline_init() stalls the CPU indefinitely
				 * in the RS780 posted-write buffer.
				 *
				 * fm_pcie_enable_portio() restores BusMaster=1.
				 * Calling fm_pcie_retrain_link() triggers a new DL_Init
				 * while DMAEn=1 in PCI_CORE_CTRL_1, so the FM6000
				 * allocates its DMA receive buffer and advertises
				 * nonzero PD credits.  BAR0 writes are then safe.
				 * [install248] */
				{
					struct timespec ts_retrain = { 0, 600000000L };
					char rb[96];
					int rv_retrain = fm_pcie_retrain_link();
					snprintf(rb, sizeof rb,
						"nosd-fm6000: RESET reprogram: retrain rv=%d [install248]",
						rv_retrain);
					kmsg(rb);
					nanosleep(&ts_retrain, NULL);
				}

				/* Re-initialize pipeline SRAM and FFU BEFORE starting
				 * DMA.  After a chip self-reset the DMA engine is
				 * stopped; fm_dma_reprogram's CMD_TX/CMD_RX restart it.
				 * If we start DMA while FFU is still empty, the first
				 * frame the fabric forwards hits no FFU rule and the
				 * chip self-resets again, creating an infinite loop.
				 * Run pipeline_init + ffu_init while DMA is stopped,
				 * then let fm_dma_reprogram start the engines safely. */
				{
					struct fm6000 *d = fwd->dma.d;
					int rv_fill4k, rv_fill256, rv_l2f, rv_ffu;
					char rp_buf[96];

					/* install260: after HARD FATAL + retrain, SCD BAR1
					 * (LBUS) and FM6000 BAR0 are both cleared (the FM6000
					 * endpoint reset cleared its BARs).  fm_pcie_retrain_link
					 * alone does NOT restore them — only a sysfs rescan
					 * forces the kernel to re-enumerate and write BAR0+Command.
					 * Without this, fm_mem_fill / pipeline_init / ffu_init
					 * all return rv=-2 (LBUS dead) indefinitely. */
					{
						int rfd260;
						char b260[128];
						int rv260_link;

						rfd260 = open("/sys/class/pci_bus/0000:02/rescan",
						              O_WRONLY);
						if (rfd260 >= 0) {
							(void)write(rfd260, "1\n", 2);
							close(rfd260);
							kmsg("nosd-fm6000: RESET reprogram: install260 bus=2 rescan done");
						} else {
							kmsg("nosd-fm6000: RESET reprogram: install260 WARNING bus=2 rescan open failed");
						}
						nap_ms(300);

						fm_detach_pcie(d);
						if (fm_attach_pcie(d) == FM_OK)
							kmsg("nosd-fm6000: RESET reprogram: install260 BAR0 remapped");
						else
							kmsg("nosd-fm6000: RESET reprogram: install260 WARNING BAR0 remap failed");

						/* Write PCI_DMA_CFG=0x35 NOW that LBUS is live again,
						 * then link_disable → DL_Init → nonzero PD credits. */
						(void)fm_wr(d, FM6000_PCI_DMA_CFG, 0x35u);
						kmsg("nosd-fm6000: RESET reprogram: install260 PCI_DMA_CFG=0x35 written");

						(void)fm_upstream_link_disable(1);
						usleep(150000);
						(void)fm_upstream_link_disable(0);
						rv260_link = fm_wait_link_active(10000);
						snprintf(b260, sizeof b260,
						         "nosd-fm6000: RESET reprogram: install260 DLLLA rv=%d",
						         rv260_link);
						kmsg(b260);

						rfd260 = open("/sys/class/pci_bus/0000:02/rescan",
						              O_WRONLY);
						if (rfd260 >= 0) {
							(void)write(rfd260, "1\n", 2);
							close(rfd260);
							kmsg("nosd-fm6000: RESET reprogram: install260 rescan2 done");
						} else {
							kmsg("nosd-fm6000: RESET reprogram: install260 WARNING rescan2 open failed");
						}
						nap_ms(300);

						fm_detach_pcie(d);
						if (fm_attach_pcie(d) == FM_OK)
							kmsg("nosd-fm6000: RESET reprogram: install260 BAR0 remapped2");
						else
							kmsg("nosd-fm6000: RESET reprogram: install260 WARNING BAR0 remap2 failed");
					}

					/*
					 * install270: ring_init + BIST + freelists + esched.
					 *
					 * install269's fm_boot_cold() crashed the system because
					 * its internal PCIe SerDes init fires 57 SPICO FATALs,
					 * each of which briefly takes the FM6000 off-bus.  The
					 * RS780 PCIe root port then stalls any pending non-posted
					 * transactions (Config Space reads via CF8/CFC, and /dev/mem
					 * Memory Reads via BAR0/BAR1) until the link recovers,
					 * freezing the x86 CPU indefinitely (PCIe CTO → NMI → panic).
					 *
					 * SerDes re-init is NOT needed after a chip autonomous
					 * self-reset: the PCIe link was already trained by the
					 * initial boot, and install260's DL_Init + rescan above
					 * re-establishes it.  What IS needed is:
					 *   1. SSCHED ring_init — ring probe fires ~160 FATALs,
					 *      circulates the IC flip-flop (persists through reset),
					 *      and makes LBUS register reads return valid data
					 *      (pin_strap=0x208).
					 *   2. BAR0 re-link (install270b) — ring_init's FATALs
					 *      bounce the PCIe link; a second DL_Init + rescan
					 *      restores d->pcie_regs before dma_reprogram uses it.
					 *   3. BIST — restores ESCHED/SAF ECC; must run with LBUS
					 *      alive (ring running) so the march engine can write.
					 *   4. fm_boot_freelists — SPICO wiped the freelist SRAM;
					 *      tokens must be re-injected for the SSCHED to schedule.
					 *   5. fm_esched_set_cfg2 — configures the CPU-port DRR
					 *      queue; needed so the first CPU-bound frame can exit
					 *      the egress scheduler without a FATAL.
					 *
					 * ring_init fires ~160 FATALs internally (the SSCHED probe
					 * phase).  BAR0 is detached before ring_init and must be
					 * re-attached after (install270b).  d->regs (LBUS via SCD
					 * BAR1) is unaffected — it stays valid through all FATALs.
					 * [install270]
					 */
					/* 270a: detach BAR0 so ring_init's FATALs cannot stall
					 * any thread via a dangling pcie_regs pointer.  Only
					 * fwd_thread uses pcie_regs (DMA functions), so the detach
					 * is safe from this call site.  d->pcie_bar_phys is
					 * preserved — fm_attach_pcie() will remap from it. */
					fm_detach_pcie(d);
					kmsg("nosd-fm6000: RESET reprogram: install270 BAR0 detached before ring_init");

					/* 270b: SCD reset pulse + ring_init.
					 *
					 * alive_wait [install272] confirmed: after a DMA FATAL the
					 * chip's internal RESET_N (from the DMA watchdog) clears
					 * SSCHED state but does NOT re-run SPICO ROM.  pin_strap
					 * stays 0x0 forever — 120 polls (120s) all returned alive=0.
					 *
					 * SPICO ROM only runs when the SCD hardware drives an
					 * EXTERNAL RESET_N via the RESET_N pin on the FM6000.
					 * fm_scd_reset_pulse() issues exactly that.  After the pulse,
					 * SPICO ROM runs and initialises the SSCHED ring; pin_strap
					 * returns 0x208 within ~100ms of the pulse (same path as
					 * boot.c:241 on initial cold boot).
					 *
					 * After the pulse the FM6000 PCIe endpoint also resets and
					 * re-trains (BAR values cleared by the chip; install270c's
					 * rescan re-enables them).  d->pcie_regs is already NULL
					 * (detached by install270a) so no BAR0 access races.
					 * [install273]
					 */
					{
						/* SCD reset pulse → SPICO ROM → ring alive */
						{
							int rv_pulse = fm_scd_reset_pulse(d);
							char pb[128];
							snprintf(pb, sizeof pb,
								"nosd-fm6000: RESET reprogram: scd_reset_pulse rv=%d [install273]",
								rv_pulse);
							kmsg(pb);
						}
						nap_ms(500); /* SPICO ROM start + initial PCIe re-train.
						 *
						 * install275 tried 10s but that did not help: ring_init
						 * with flags=0 does fm_mem_fill(0x118800) which zeroes
						 * SPICO ROM's ring memory and kills the ring every time
						 * regardless of how long we wait.
						 *
						 * The fix [install276] is to call ring_init with the
						 * same flags as the cold-boot path: NEXT_CHAIN |
						 * NO_SWEEPER.  NEXT_CHAIN skips the initial 0x118800
						 * fill, so SPICO ROM's ring stays alive.  The settle
						 * phase's ~163 ECC-init resets do not clear pin_strap,
						 * so fm_alive passes throughout.  After settle, the
						 * 0x118800 fill runs on a stopped chip (safe). */
						fm_clear_offbus(d);

						/* alive_wait: should be alive within 1–2 polls;
						 * keep up to 10s in case SPICO needs slightly more. */
						{
							char awb[128];
							for (int aw = 0; aw < 10; aw++) {
								fm_clear_offbus(d);
								int alive273 = fm_alive(d);
								snprintf(awb, sizeof awb,
									"nosd-fm6000: RESET reprogram: alive_wait aw=%d alive=%d [install273]",
									aw, alive273);
								kmsg(awb);
								if (alive273 == 1)
									break;
								nap_ms(1000);
							}
						}

						/* Post-pulse DLLLA wait [install274].
						 *
						 * ring_init's fm_sbus_start (first fm_wr) uses
						 * check_writes → fm_check_offbus reads PCIe vendor
						 * ID via /sys/.../config.  After the SCD reset pulse
						 * the FM6000 PCIe endpoint resets and re-trains; during
						 * re-training the vendor ID reads 0xFFFF → offbus=1 →
						 * ring_init exits in 0.3s with rv=-2.
						 *
						 * LBUS (pin_strap) becomes 0x208 within 500ms (as
						 * alive_wait confirms), but PCIe DLLLA takes longer.
						 * Waiting for DLLLA ensures the vendor ID is valid
						 * before ring_init's check_writes run. [install274]
						 */
						{
							int rv_link = fm_wait_link_active(10000);
							char lb[128];
							snprintf(lb, sizeof lb,
								"nosd-fm6000: RESET reprogram: post-pulse DLLLA rv=%d [install274]",
								rv_link);
							kmsg(lb);
							fm_clear_offbus(d);
						}

						/*
						 * install283: PLL setup before ring_init (boot.c step 6
						 * pattern), then ring_init with NEXT_SKIP_PLL.
						 *
						 * Root cause chain (install278-282):
						 * - RESET_N (SCD pulse) clears PLL_CTRL_0/1 to 0.
						 * - PLL_CTRL_0=0 powers down the PLL block entirely.
						 * - SPICO ROM re-runs after RESET_N and releases JSS from
						 *   SOFT_RESET (makes JSS active, starts SBus).
						 * - Writing PLL_CTRL_0=GOLDEN while JSS is active triggers
						 *   a HARD chip FATAL with internal RESET_N (not merely
						 *   an SSCHED SRAM wipe). After this internal RESET_N,
						 *   PLL_CTRL_0 is cleared to 0 again. This repeats: the
						 *   fm_rd_hazardous + 300ms wait in install282 never sees
						 *   pll != 0x0 because the FATAL keeps resetting the chip.
						 *
						 * Fix (install283): mirror boot.c steps 6-7 exactly.
						 * Before ring_init: hold JSS in SOFT_RESET, then write
						 * PLL_CTRL_0=GOLDEN safely (JSS not active, no FATAL),
						 * wait for PLL lock, then release JSS from SOFT_RESET.
						 * Then call ring_init with NEXT_SKIP_PLL so its NEXT_CHAIN
						 * does not re-write PLL_CTRL_0 (already set).
						 * boot.c: step6 (PLL, JSS held) -> step7 (release JSS)
						 *         -> ring_init.  We reproduce that here.
						 * [install283, 2026-11-21]
						 */
						{
							char spll[128];

							/* Hold JSS in SOFT_RESET (also holds SBus). */
							(void)fm_wr(d, FM6000_SOFT_RESET,
								    FM6000_SOFT_RESET_JSS);
							kmsg("nosd-fm6000: RESET reprogram: JSS held in SOFT_RESET [install283]");

							/* Write PLL_CTRL_0=GOLDEN (safe: JSS not active). */
							(void)fm_wr(d, FM6000_PLL_CTRL_0,
								    FM6000_PLL_CTRL_0_GOLDEN);
							(void)fm_wr(d, FM6000_PLL_CTRL_1,
								    FM6000_PLL_CTRL_1_GOLDEN);
							(void)fm_wr(d, FM6000_DLL_CTRL,
								    FM6000_DLL_CTRL_ENABLE);

							/* Wait for PLL lock (fm_rd_hazardous, 300ms). */
							{
								uint32_t pll283 = 0;
								unsigned w283;
								for (w283 = 0;
								     w283 < FM6000_PLL_LOCK_MAX_MS;
								     w283++) {
									if (fm_rd_hazardous(d,
									    FM6000_PLL_STATUS,
									    &pll283) == FM_OK &&
									    (pll283 & FM6000_PLL_STATUS_LOCKED_ALL) ==
									    FM6000_PLL_STATUS_LOCKED_ALL)
										break;
									usleep(1000);
								}
								snprintf(spll, sizeof spll,
									"nosd-fm6000: RESET reprogram: pre-ring PLL waited=%u pll=0x%08x [install283]",
									w283, pll283);
								kmsg(spll);
							}

							/* Release JSS from SOFT_RESET. */
							(void)fm_wr(d, FM6000_SOFT_RESET, 0);
							kmsg("nosd-fm6000: RESET reprogram: JSS released from SOFT_RESET [install283]");
						}

						{
							struct fm_ssched_report srep283 = {0};
							int circulating283 = 0;
							char sri[128];
							int rv_ri = FM_EOFFBUS;

							for (int ring_try = 0;
							     ring_try < 5 &&
							     rv_ri < 0 && rv_ri != FM_ERR;
							     ring_try++) {
								fm_clear_offbus(d);
								memset(&srep283, 0, sizeof srep283);
								circulating283 = 0;
								rv_ri = fm_ssched_ring_init(d,
									FM_SSCHED_NEXT_CHAIN |
									FM_SSCHED_NO_SWEEPER |
									FM_SSCHED_NEXT_SKIP_PLL,
									&circulating283, &srep283);
								snprintf(sri, sizeof sri,
									"nosd-fm6000: RESET reprogram: ring_init try=%d rv=%d circ=%d lf=0x%08x [install283]",
									ring_try, rv_ri, circulating283,
									srep283.last_fatal);
								kmsg(sri);
								if (rv_ri < 0)
									nap_ms(2000);
							}
						}
					}

					/* 270c: re-link PCIe after ring_init's FATALs.
					 * Same DL_Init + rescan + remap as install260 above. */
					{
						int rfd270;
						char b270[128];
						int rv270_link;

						rfd270 = open("/sys/class/pci_bus/0000:02/rescan", O_WRONLY);
						if (rfd270 >= 0) {
							(void)write(rfd270, "1\n", 2);
							close(rfd270);
							kmsg("nosd-fm6000: RESET reprogram: install270c rescan1 done");
						} else {
							kmsg("nosd-fm6000: RESET reprogram: install270c WARNING rescan1 failed");
						}
						nap_ms(300);

						if (fm_attach_pcie(d) == FM_OK)
							kmsg("nosd-fm6000: RESET reprogram: install270c BAR0 remapped");
						else
							kmsg("nosd-fm6000: RESET reprogram: install270c WARNING BAR0 remap failed");

						(void)fm_upstream_link_disable(1);
						usleep(150000);
						(void)fm_upstream_link_disable(0);
						rv270_link = fm_wait_link_active(10000);
						snprintf(b270, sizeof b270,
						         "nosd-fm6000: RESET reprogram: install270c DLLLA rv=%d",
						         rv270_link);
						kmsg(b270);

						rfd270 = open("/sys/class/pci_bus/0000:02/rescan", O_WRONLY);
						if (rfd270 >= 0) {
							(void)write(rfd270, "1\n", 2);
							close(rfd270);
							kmsg("nosd-fm6000: RESET reprogram: install270c rescan2 done");
						} else {
							kmsg("nosd-fm6000: RESET reprogram: install270c WARNING rescan2 failed");
						}
						nap_ms(300);

						fm_detach_pcie(d);
						if (fm_attach_pcie(d) == FM_OK)
							kmsg("nosd-fm6000: RESET reprogram: install270c BAR0 remapped2");
						else
							kmsg("nosd-fm6000: RESET reprogram: install270c WARNING BAR0 remap2 failed");

						(void)fm_wr(d, FM6000_PCI_DMA_CFG, 0x35u);
						kmsg("nosd-fm6000: RESET reprogram: install270c PCI_DMA_CFG=0x35");
					}

					/* 270d: esched only (bist+freelists moved to
					 * before ring_init by install277 above) */
					{
						char bc270[128];
						int rv_es = fm_esched_set_cfg2(d, FM_ESCHED_CFG2_SKIP_FP_PORTS);
						snprintf(bc270, sizeof bc270,
							"nosd-fm6000: RESET reprogram: esched_cfg2 rv=%d [install270]",
							rv_es);
						kmsg(bc270);
					}

					rv_fill4k = fm_mem_fill(d, 0x180000u, 16384u, 0u);
					rv_fill256 = fm_mem_fill(d, 0x1a0000u, 4096u, 0u);
					snprintf(rp_buf, sizeof rp_buf,
						"nosd-fm6000: RESET reprogram: L2F pre-fill rv4k=%d rv256=%d",
						rv_fill4k, rv_fill256);
					kmsg(rp_buf);
					rv_l2f = fm_l2f_init(d);
					snprintf(rp_buf, sizeof rp_buf,
						"nosd-fm6000: RESET reprogram: l2f_init rv=%d", rv_l2f);
					kmsg(rp_buf);
					pipeline_init(d);
					kmsg("nosd-fm6000: RESET reprogram: pipeline_init done");
					rv_ffu = fm_ffu_init(d);
					snprintf(rp_buf, sizeof rp_buf,
						"nosd-fm6000: RESET reprogram: ffu_init rv=%d", rv_ffu);
					kmsg(rp_buf);
				}

				fm_dma_reprogram(&fwd->dma);

					/*
					 * install268: refresh last_fc after reprogram.
					 *
					 * The stability loop exits when fc stabilises at any
					 * non-0xFFFFFFFF value.  If LBUS returned 0 during SPICO
					 * initialisation, it exits with last_fc=0.  After the
					 * chip fully recovers (SPICO done, PCIe retrain, rescan),
					 * the chip's actual FATAL_COUNT is N>0.  The first
					 * CHECK_PERIOD then sees N != 0 and fires a false RESET.
					 * Re-reading fc here (after LBUS is alive and DMA is
					 * reprogrammed) sets last_fc to the chip's actual count,
					 * preventing false RESET detection.  [install268]
					 */
					last_fc = fc_read_safe(fwd->dma.d);
				}
		}

		/* Log TX/RX activity every 1 second (diagnostic interval) */
		{
			time_t now = time(NULL);
			if (now - last_log >= 1) {
				last_log = now;
				fib_sync(fwd->dma.d, fwd);
				/* Dump first 4 TX descriptor STATUS bytes for diagnosis */
				{
					const struct fm_dma_ring *r = &fwd->dma.tx;
					uint32_t j;
					/* fc_read_safe: fm_fatal_count → fm_check_offbus reads bus-2
					 * config via CF8/CFC, which stalls on AMD RS780 when FM6000
					 * link is down.  Use hazardous path: MMIO only. */
					uint32_t fc = fc_read_safe(fwd->dma.d);
					fprintf(stderr,
						"nosd-fm6000: fwd heartbeat: rx_polls=%lu rx_frames=%lu tx_sent=%lu tx_ringfull=%lu tx_head=%u tx_tail=%u fc=%u\n",
						rx_poll_count, g_rx_total, tx_sent, tx_ringfull,
						r->head & r->mask, r->tail & r->mask, fc);
					fprintf(stderr, "nosd-fm6000: TX desc STATUS[0..7]:");
					for (j = 0; j < 8 && j < r->size; j++)
						fprintf(stderr, " %02x",
							*(const uint8_t *)(r->desc + (size_t)j * FM6000_DESC_STRIDE + FM6000_DESC_STATUS));
					fprintf(stderr, "\n");

					/* Dump RX descriptor STATUS bytes */
					{
						const struct fm_dma_ring *rx = &fwd->dma.rx;
						fprintf(stderr, "nosd-fm6000: RX desc STATUS[0..7]:");
						for (j = 0; j < 8 && j < rx->size; j++)
							fprintf(stderr, " %02x",
								*(const uint8_t *)(rx->desc + (size_t)j * FM6000_DESC_STRIDE + FM6000_DESC_STATUS));
						fprintf(stderr, "\n");
					}

					/* install351: keep the watchdog petted for the first 90 s of
					 * forwarding, then disarm -- a hang in that window self-recovers. */
					if (g_wd_fwd_hb > 0) {
						if (--g_wd_fwd_hb == 0) {
							wd_disarm();
							kmsg("nosd-fm6000: install351: 90 s forwarding healthy -- watchdog disarmed");
						} else {
							wd_arm();
						}
					}
					/* install356: runtime GLORT override for bring-up:
					 * /tmp/fm-glorts = "rx_et1 tx_et1 rx_et2 tx_et2" (decimal or 0x). */
					{
						FILE *gf = fopen("/tmp/fm-glorts", "r");
						if (gf != NULL) {
							unsigned v[4];
							int vl[4] = { -1, -1, -1, -1 };
							if (fscanf(gf, "%i %i %i %i", (int *)&v[0], (int *)&v[1], (int *)&v[2], (int *)&v[3]) == 4) {
								if (fscanf(gf, "%i %i %i %i", &vl[0], &vl[1], &vl[2], &vl[3]) >= 2) {
									int fcs = -1;
									if (vl[3] >= 0 && fscanf(gf, "%i", &fcs) == 1 && fcs >= 0 && fcs != fm_dma_tx_fcs) {
										char fm[80];
										fm_dma_tx_fcs = fcs;
										snprintf(fm, sizeof(fm), "nosd-fm6000: install366: tx fcs placeholder %d", fcs);
										kmsg(fm);
									}
									if (vl[3] >= 0 && vl[3] != fm_dma_tx_tagmode) {
										char tm[80];
										fm_dma_tx_tagmode = vl[3];
										snprintf(tm, sizeof(tm), "nosd-fm6000: install365: tag mode %d", vl[3]);
										kmsg(tm);
									}
									if (fwd->ports[0].tx_vlan != (uint16_t)vl[0] || fwd->ports[1].tx_vlan != (uint16_t)vl[1] ||
									    (vl[2] >= 0 && fm_dma_tx_ftype != (uint16_t)vl[2])) {
										char vm[128];
										fwd->ports[0].tx_vlan = (uint16_t)vl[0];
										fwd->ports[1].tx_vlan = (uint16_t)vl[1];
										if (vl[2] >= 0)
											fm_dma_tx_ftype = (uint16_t)vl[2];
										snprintf(vm, sizeof(vm), "nosd-fm6000: install358: tag vlan et1=0x%x et2=0x%x ftype=0x%x",
											vl[0], vl[1], fm_dma_tx_ftype);
										kmsg(vm);
									}
								}
								int k, chg = 0;
								for (k = 0; k < 2; k++) {
									if (fwd->ports[k].glort != (uint16_t)v[2*k] ||
									    fwd->ports[k].tx_dglort != (uint16_t)v[2*k+1])
										chg = 1;
									fwd->ports[k].glort = (uint16_t)v[2*k];
									fwd->ports[k].tx_dglort = (uint16_t)v[2*k+1];
								}
								if (chg) {
									char gm[160];
									snprintf(gm, sizeof(gm), "nosd-fm6000: install356: glorts et1 rx=0x%x tx=0x%x et2 rx=0x%x tx=0x%x",
										v[0], v[1], v[2], v[3]);
									kmsg(gm);
								}
							}
							fclose(gf);
						}
					}
					/*
					 * The console heartbeat, once a minute -- not once a
					 * second. kmsg goes to a 9600-baud serial console and the
					 * kernel prints it synchronously, so each line held this
					 * thread, and every frame to or from the CPU, for ~100 ms:
					 * pings through et1 peaked at 140 ms until it was taken
					 * off the console (measured, install378). The per-second
					 * line above still goes to stderr, i.e. the daemon's log.
					 */
					{
						static unsigned hb_n;

						if (hb_n++ % 60u == 0) {
							char hb[160];

							snprintf(hb, sizeof(hb),
								"nosd-fm6000: fwd heartbeat: rx_polls=%lu rx_frames=%lu tx_sent=%lu fc=%u",
								rx_poll_count, g_rx_total, tx_sent, fc);
							kmsg(hb);
						}
					}
					/* install266: bar_check (BAR0 DMA_CFG/STATUS reads) REMOVED.
					 * The read triggered a PCIe Completion Timeout (CTO) on the
					 * RS780 → non-correctable MCE → kernel panic at [161.9s].
					 * CTO happened because the FM6000 DMA block stalls non-posted
					 * transactions (BAR0 reads) when the DMA TX engine has not yet
					 * consumed any frames.  FATAL_COUNT was unchanged (chip alive),
					 * confirming the 0xffffffff was from CTO not chip self-reset.
					 * FATALs are detected via fc_read_safe (LBUS, not BAR0). */

				}
			}
		}

		/* Wait up to 1ms for TAP readability */
		FD_ZERO(&rfds);
		maxfd = -1;
		pthread_mutex_lock(&g_fwd_lock);
		for (i = 0; i < FWD_MAXPORTS; i++) {
			if (fwd->ports[i].tap_fd >= 0) {
				FD_SET(fwd->ports[i].tap_fd, &rfds);
				if (fwd->ports[i].tap_fd > maxfd)
					maxfd = fwd->ports[i].tap_fd;
			}
		}
		pthread_mutex_unlock(&g_fwd_lock);
		if (maxfd < 0) {
			usleep(1000);
			continue;
		}
		tv.tv_sec = 0; tv.tv_usec = 1000;
		n = select(maxfd + 1, &rfds, NULL, NULL, &tv);
		if (n <= 0)
			continue;

		pthread_mutex_lock(&g_fwd_lock);
		for (i = 0; i < FWD_MAXPORTS; i++) {
			ssize_t len;
			int fd = fwd->ports[i].tap_fd;

			if (fd < 0 || !FD_ISSET(fd, &rfds))
				continue;
			len = fm_tap_read(fd, txbuf, sizeof(txbuf));
			if (len < 14)
				continue;
			/* A switched port's routed interface has nothing to send to:
			 * the port belongs to its VLANs now. */
			if (fwd->ports[i].switched)
				continue;
			fm_dma_tx_vlan = fwd->ports[i].tx_vlan;
			if (fm_dma_tx(&fwd->dma, txbuf, (uint16_t)len,
				      FM6000_CPU_GLORT, fwd->ports[i].tx_dglort) == 0)
				tx_sent++;
			else
				tx_ringfull++;
		}
		pthread_mutex_unlock(&g_fwd_lock);
	}
	return NULL;
}

/*
 * Bring up the two front-panel ports that have cables in the lab.
 *
 * fm_lane_enable() runs the full SerDes init: SBus device reset, polarity,
 * rate select, PLL lock, TX/RX enable, EPL_CFG_A/B, per-lane SERDES regs,
 * and the TX equalizer.  Without this the physical ports never emit signal
 * and no frames flow regardless of the DMA state.
 */
static void bring_up_ports(struct fm6000 *d)
{
	static const int portlist[] = { 1, 2 };
	static const char *portnames[] = { "et1", "et2" };
	int saved_check;
	size_t i;

	kmsg("nosd-fm6000: bring_up_ports entry");

	/*
	 * Read EPL SERDES_CFG_LO before Si5338 runs, as a baseline.
	 * If it reads back a non-zero value after we write it below, EPL is
	 * clocked and registers are latching.  If it always reads 0, EPL has
	 * no clock and writes are not taking effect.
	 */
	{
		uint32_t cfg_lo = 0xdeadbeef;
		char sbuf[96];

		(void)fm_rd(d, FM6000_EPL_LANE(14, 0) + FM6000_EPL_SERDES_CFG_LO, &cfg_lo);
		snprintf(sbuf, sizeof(sbuf),
			"nosd-fm6000: pre-si5338: EPL14 SERDES_CFG_LO=0x%08x "
			"pll_status=0x%x",
			cfg_lo, 0u);
		{
			uint32_t pst = 0;
			(void)fm_rd(d, FM6000_PLL_STATUS, &pst);
			snprintf(sbuf, sizeof(sbuf),
				"nosd-fm6000: pre-si5338: EPL14 SERDES_CFG_LO=0x%08x "
				"pll_status=0x%08x",
				cfg_lo, pst);
		}
		kmsg(sbuf);
	}

	/*
	 * Si5338 NOTE (install84, 2026-10-22): PLLs are already locked (0xf) and
	 * EPL14 is clocked (non-zero readback) BEFORE fm6000-si5338 config runs.
	 * Running the config kills the PLLs (drops to 0, never recovers in 5s).
	 * The Si5338 NVM retains its EOS-programmed output from the previous boot.
	 * Skip the config program; the hardware is already in the correct state.
	 */
	kmsg("nosd-fm6000: Si5338 config skipped (NVM already correct)");

	/*
	 * Check PLL state before touching SerDes. Do NOT rewrite PLL_CTRL_0/1
	 * here: writing them while the chip is running resets the PLLs (measured
	 * install82, 2026-10-22 -- pll_status 0xf→0 after rewrite). The boot
	 * sequence left PLLs locked (pll_status=0xf confirmed at post_pipeline);
	 * a rewrite here undoes that work.
	 *
	 * Only write DLL_CTRL if DLLs are not already locked (bits 3:2 of
	 * PLL_STATUS). PLLs themselves (bits 1:0) auto-lock without intervention.
	 */
	{
		uint32_t pll_st = 0, cfg_lo = 0;
		char pbuf[160];

		(void)fm_rd(d, FM6000_PLL_STATUS, &pll_st);
		snprintf(pbuf, sizeof(pbuf),
			"nosd-fm6000: PLL_STATUS pre-serdes: 0x%08x", pll_st);
		kmsg(pbuf);

		if ((pll_st & FM6000_PLL_STATUS_LOCKED_ALL) != FM6000_PLL_STATUS_LOCKED_ALL) {
			/*
			 * PLLs or DLLs not locked. Write DLL_CTRL to enable DLLs
			 * (bits 3:2). Do NOT touch PLL_CTRL_0/1 -- only write if
			 * DLLs specifically are absent.
			 */
			(void)fm_wr(d, FM6000_DLL_CTRL, FM6000_DLL_CTRL_ENABLE);
			kmsg("nosd-fm6000: DLL_CTRL written (DLLs not locked)");
			nap_ms(100);
			(void)fm_rd(d, FM6000_PLL_STATUS, &pll_st);
			snprintf(pbuf, sizeof(pbuf),
				"nosd-fm6000: PLL_STATUS after DLL_CTRL: 0x%08x", pll_st);
			kmsg(pbuf);
		}

		/*
		 * Write SERDES_CFG_LO for EPL14 lane0 then immediately read it back.
		 * If EPL is clocked, the readback returns the written value.
		 * If EPL has no clock, the readback returns 0 (write not latched).
		 */
		(void)fm_wr(d, FM6000_EPL_LANE(14, 0) + FM6000_EPL_SERDES_CFG_LO,
			    FM6000_EPL_SERDES_CFG_LO_10G);
		(void)fm_rd(d, FM6000_EPL_LANE(14, 0) + FM6000_EPL_SERDES_CFG_LO,
			    &cfg_lo);
		snprintf(pbuf, sizeof(pbuf),
			"nosd-fm6000: EPL14 SERDES_CFG_LO after write: "
			"readback=0x%08x (want=0x%08x, 0=no_epl_clock)",
			cfg_lo, FM6000_EPL_SERDES_CFG_LO_10G);
		kmsg(pbuf);
	}

	/*
	 * Re-initialise the SBus master and log its state for diagnostics.
	 * fm_sbus_start() is a no-op when SBUS_CFG is already 0 (already running).
	 */
	{
		int sr;
		char buf[128];

		sr = fm_sbus_start(d);
		snprintf(buf, sizeof(buf),
			"nosd-fm6000: fm_sbus_start rv=%d", sr);
		kmsg(buf);

		{
			int p1 = fm_sbus_present(d, 0x49u); /* et1 EPL14 lane0 */
			int p2 = fm_sbus_present(d, 0x45u); /* et2 EPL16 lane0 */
			snprintf(buf, sizeof(buf),
				"nosd-fm6000: sbus_present: 0x49(et1)=%s 0x45(et2)=%s",
				p1 ? "OK" : "ABSENT", p2 ? "OK" : "ABSENT");
			kmsg(buf);
		}
	}

	/*
	 * Disable the per-write fm_check_offbus() sysfs reads for the duration.
	 * Each SBus write would otherwise open /sys/.../config, which acquires
	 * a kernel PCIe lock.  The DMA fwd_thread is already running at this
	 * point, and AER events from in-flight DMA traffic can hold that lock,
	 * producing a deadlock that freezes the kernel.
	 *
	 * The local bus reads 0x00000000 (not 0xffffffff) when the chip is
	 * off-bus, so fm_rd_byte never triggers the sysfs path either.
	 * fm_alive() is the right post-init check if we need one.
	 */
	saved_check = d->check_writes;
	d->check_writes = 0;

	for (i = 0; i < sizeof(portlist) / sizeof(portlist[0]); i++) {
		const struct fm_port *p = fm_port_lookup(portlist[i]);
		struct fm_lane_report rep;
		int rv;

		if (!p) {
			fprintf(stderr,
				"nosd-fm6000: port %d (%s) not in SerDes table\n",
				portlist[i], portnames[i]);
			continue;
		}
		{
			char buf[64];
			snprintf(buf, sizeof(buf), "nosd-fm6000: SerDes %s start", portnames[i]);
			kmsg(buf);
		}
		rv = fm_lane_enable(d, p, &rep);
		{
			char buf[128];
			snprintf(buf, sizeof(buf), "nosd-fm6000: SerDes %s %s ls=0x%08x ps=0x%08x",
				portnames[i], rv == FM_OK ? "up" : "FAILED",
				rep.lane_status, rep.port_status);
			kmsg(buf);
			/* On failure: log which step timed out or errored. */
			if (rv != FM_OK) {
				int si;
				for (si = 1; si < FM_LANE__COUNT; si++) {
					if (rep.step[si].rv != 0 && rep.step[si].rv != FM_ENOADDR &&
					    rep.step[si].what != NULL) {
						char b2[128];
						snprintf(b2, sizeof(b2),
							"nosd-fm6000: SerDes %s step %d rv=%d: %s",
							portnames[i], si, rep.step[si].rv,
							rep.step[si].what);
						kmsg(b2);
						break;
					}
				}
			}
		}
		fprintf(stderr,
			"nosd-fm6000: %s (port %d, EPL %d lane %d): SerDes %s\n",
			portnames[i], portlist[i], p->epl, p->lane,
			rv == FM_OK ? "up" : "FAILED");
		if (rv == FM_OK) {
			/*
			 * Re-seed the port's parser defaults now its SerDes is up
			 * (default VLAN 1 and its GLORT); a routed port is then
			 * given its own VLAN by fm_routed_port().
			 */
			int pr = fm_parser_port_link_up(d, portlist[i]);
			fprintf(stderr,
				"nosd-fm6000: %s parser seed link-up: %s\n",
				portnames[i], pr == FM_OK ? "ok" : "FAILED");
		}
	}

	d->check_writes = saved_check;
	kmsg("nosd-fm6000: bring_up_ports done");
}

/*
 * An SVI's interface: a vlanN tap with the router MAC, whose frames are sent
 * tagged with its VLAN -- the chip's destination mask, ANDed with the
 * VLAN's membership, picks the ports -- and to which frames classified into
 * that VLAN are delivered. Called from vlan.c under fm_cfg_lock.
 */
static int svi_hook(int vid, int add)
{
	char name[16];
	int i, rv = -1;

	snprintf(name, sizeof name, "vlan%d", vid);
	pthread_mutex_lock(&g_fwd_lock);
	if (add) {
		for (i = FWD_NPORTS; i < FWD_MAXPORTS; i++)
			if (g_fwd.ports[i].tap_fd < 0)
				break;
		if (i < FWD_MAXPORTS) {
			int fd = fm_tap_create(name);

			if (fd >= 0) {
				if (g_have_router_mac)
					(void)fm_tap_set_mac(name, g_router_mac);
				snprintf(g_fwd.ports[i].name, sizeof g_fwd.ports[i].name, "%s", name);
				g_fwd.ports[i].fp = 0;
				g_fwd.ports[i].glort = 0xffffu;	/* never a source GLORT */
				/* Flood GLORT 0xfffe: every front port, not the
				 * CPU (dmask.c). The VLAN in the tag, through egress
				 * VLAN filtering, leaves the VLAN's members. GLORT 1
				 * was used before -- et1 alone -- so an SVI could only
				 * reach a VLAN et1 was in. */
				g_fwd.ports[i].tx_dglort = 0xfffeu;
				g_fwd.ports[i].tx_vlan = (uint16_t)vid;
				g_fwd.ports[i].switched = 0;
				g_fwd.ports[i].svi_vid = vid;
				g_fwd.ports[i].tap_fd = fd;	/* last: now it is live */
				rv = 0;
			}
		}
	} else {
		for (i = FWD_NPORTS; i < FWD_MAXPORTS; i++)
			if (g_fwd.ports[i].tap_fd >= 0 && g_fwd.ports[i].svi_vid == vid) {
				int fd = g_fwd.ports[i].tap_fd;

				g_fwd.ports[i].tap_fd = -1;
				g_fwd.ports[i].svi_vid = 0;
				close(fd);
				rv = 0;
			}
	}
	pthread_mutex_unlock(&g_fwd_lock);
	{
		char b[96];

		snprintf(b, sizeof b, "nosd-fm6000: svi %s %s (%s)", name,
			 add ? "added" : "removed", rv == 0 ? "ok" : "FAILED");
		kmsg(b);
	}
	return rv;
}

static void switched_hook(unsigned fp, int switched)
{
	int i;

	pthread_mutex_lock(&g_fwd_lock);
	for (i = 0; i < FWD_NPORTS; i++)
		if (g_fwd.ports[i].fp == fp)
			g_fwd.ports[i].switched = switched;
	pthread_mutex_unlock(&g_fwd_lock);
}

static int start_forwarding(struct fm6000 *d)
{
	pthread_t tid;
	int i;

	if (d->pcie_regs == NULL) {
		fprintf(stderr, "nosd-fm6000: PCIe BAR0 not mapped; skipping DMA\n");
		return -1;
	}

	/*
	 * Pre-DMA FATAL_COUNT stability wait — two-phase approach.
	 *
	 * SPICO loading bounces the FM6000 PCIe endpoint (one hard reset that
	 * wipes fc back to 0).  With pcie_ports=native, pciehp processes each
	 * link bounce as a hot-plug cycle and fires a Config Space write to the
	 * FM6000 ~7 s after the link comes back.  FM6000 does not respond to
	 * Config TLPs until fm_pcie_serdes_init() re-trains the link.  On AMD
	 * RS780, a Config TLP with no response stalls the CPU in the CF8/CFC
	 * spin-loop indefinitely (no CTO).
	 *
	 * Old approach: long stability wait (up to 90 s), THEN SerDes re-init.
	 * Problem: pciehp fires at ~7 s into the stability wait → kernel freeze.
	 *
	 * Fix (install79c): two-phase approach.
	 *   Phase 1: poll via LBUS hazardous reads until fc first leaves
	 *            UINT32_MAX (chip returned from SPICO reset).  Exit immediately.
	 *   Phase 2: call SerDes re-init right away.  Link training takes ~5 s,
	 *            making Config Space accessible BEFORE pciehp's ~7 s timer.
	 *   Phase 3: full stability wait (10 stable × 500 ms) now that Config
	 *            Space works; pciehp events complete safely.
	 *
	 * All LBUS polls use fm_rd_hazardous() (SCD bus=0, never Config Space).
	 */
	{
		uint32_t fc = 0xFFFFFFFFu, fc2;
		int n_stable = 0;
		int i;
		char stab_msg[128];
		char scd_slot[FM_SLOT_LEN];
		int saved_banks_ready = d->banks_ready;
		int saved_boot_done   = d->boot_done;
		int saved_sched_ready = d->sched_ready;

		snprintf(scd_slot, sizeof scd_slot, "%s", d->slot);
		fm_clear_offbus(d);

		/* Phase 1: wait for chip to return from SPICO reset. */
		kmsg("nosd-fm6000: pre-DMA: waiting for FATAL_COUNT stability");
		for (i = 0; i < 60; i++) {
			struct timespec ts = { 0, 500000000L };
			char iter_msg[128];
			snprintf(iter_msg, sizeof iter_msg,
				 "nosd-fm6000: pre-DMA: iter %d sleep fc=%u stable=%d",
				 i, fc, n_stable);
			kmsg(iter_msg);
			nanosleep(&ts, NULL);
			snprintf(iter_msg, sizeof iter_msg,
				 "nosd-fm6000: pre-DMA: iter %d awake", i);
			kmsg(iter_msg);
			if (fm_rd_hazardous(d, FM6000_FATAL_COUNT, &fc2) != FM_OK)
				fc2 = 0xFFFFFFFFu;
			snprintf(iter_msg, sizeof iter_msg,
				 "nosd-fm6000: pre-DMA: iter %d fc=%u->%u stable=%d",
				 i, fc, fc2, n_stable);
			kmsg(iter_msg);
			fc = fc2;
			if (fc != 0xFFFFFFFFu)
				break;  /* chip is back; start SerDes re-init now */
		}

		/*
		 * Phase 2: PCIe SerDes re-init post-SPICO.
		 *
		 * install113: Link Disable + fm_pcie_serdes_init post-SPICO.
		 * install110 (no Link Disable) failed because pciehp fired a Config
		 * Write ~7 s after the link came back (CPU freeze).
		 *
		 * install244: drop the fm_upstream_link_disable(1) call.
		 * Root cause found: Link Disable on the RS780 root port causes the
		 * FM6000 to deallocate its PCIe posted-data receive buffer and
		 * advertise 0 PD flow-control credits in the subsequent DL_Init.
		 * With 0 PD credits the RS780 cannot forward Memory Write TLPs to
		 * the FM6000; the CPU hangs on the first dma_wr_nc() call (BAR0
		 * Memory Write stalls in the RS780 posted-write buffer indefinitely).
		 * The pciehp problem that forced install113 to add Link Disable is
		 * now gone: fm6000_kdrv silences pciehp slot events at bind time
		 * ("pciehp + AER + PME IRQ silenced"), so no Config Write races.
		 * fm_pcie_serdes_init (SOFT_RESET_PCIE) alone does NOT reset the
		 * PD credit advertiser — only the Link Disable / Electrical Idle
		 * transition does.  Skipping Link Disable preserves the nonzero PD
		 * credits set during the initial (T+55s) DL_Init.
		 * [install244, 2026-11-16]
		 */
		kmsg("nosd-fm6000: pre-DMA: SerDes re-init (no Link Disable — pciehp silenced) [install244]");

		{
			int rv_si = fm_pcie_serdes_init(d);
			char si_msg[80];
			snprintf(si_msg, sizeof si_msg,
				 "nosd-fm6000: pre-DMA: PCIe SerDes re-init rv=%d [install113]",
				 rv_si);
			kmsg(si_msg);
		}

		/* Release LBUS -- fm_pcie_serdes_init started link training via
		 * PCI_CORE_CTRL_1; SCD slot is disrupted and must not be used. */
		munmap((void *)d->regs, d->bar_bytes);
		close(d->bar_fd);
		d->regs   = NULL;
		d->bar_fd = -1;

		kmsg("nosd-fm6000: pre-DMA: waiting 5s for PCIe endpoint training");
		{
			struct timespec nap5s = { 5, 0 };
			nanosleep(&nap5s, NULL);
		}

		kmsg("nosd-fm6000: pre-DMA: clearing Link Disable [install113]");
		(void)fm_upstream_link_disable(0);

		(void)fm_wait_link_active(15000); /* 15 s for post-clear re-train */
		/*
		 * install203: skip fm_wait_pcie_alive — its internal rescan
		 * write is unsafe.  fm_wait_link_active above already confirmed
		 * DLLLA=1.  Call fm_pcie_enable_portio to confirm the link is
		 * stable and enable Memory Space via a CF8 posted write (no CTO
		 * stall risk).  fm_attach_pcie below uses the cached
		 * pcie_bar_phys to reprogram BAR0 and mmap without sysfs.
		 * [install203, 2026-10-29]
		 */
		{
			int rv203 = fm_pcie_enable_portio(2, 0, 0);
			char b203[128];
			snprintf(b203, sizeof b203,
				 "nosd-fm6000: install203: pre-DMA portio rv=%d"
				 " [install203]", rv203);
			kmsg(b203);
		}
		kmsg("nosd-fm6000: pre-DMA: endpoint alive; reopening LBUS");

		/*
		 * install204: save PCIe BAR cache before fm_reopen_lbus_devmem
		 * wipes the struct with memset(d, 0, sizeof(*d)).  The mapping
		 * (pcie_regs) is NOT munmap'd by the memset — the virtual pages
		 * stay mapped — so restoring the pointer after the reopen is
		 * safe.  [install204, 2026-10-29]
		 */
		{
			volatile uint32_t *saved_pcie_regs   = d->pcie_regs;
			size_t             saved_pcie_bytes   = d->pcie_bar_bytes;
			unsigned long      saved_pcie_phys    = d->pcie_bar_phys;
			int                saved_pcie_bar_fd  = d->pcie_bar_fd;

			if (fm_reopen_lbus_devmem(d, scd_slot) != FM_OK) {
				kmsg("nosd-fm6000: pre-DMA: LBUS reopen failed; aborting");
				return -1;
			}
			d->pcie_regs      = saved_pcie_regs;
			d->pcie_bar_bytes = saved_pcie_bytes;
			d->pcie_bar_phys  = saved_pcie_phys;
			d->pcie_bar_fd    = saved_pcie_bar_fd;
		}
		d->banks_ready = saved_banks_ready;
		d->boot_done   = saved_boot_done;
		d->sched_ready = saved_sched_ready;
		kmsg("nosd-fm6000: pre-DMA: LBUS reopened; attaching PCIe");

		/*
		 * install204: FM6000 self-resets clear its BAR0 register, so the
		 * existing /dev/mem mapping (obtained while the device was in
		 * sysfs) points at the right physical address but the chip is not
		 * decoding it.  Reprogram BAR0 via CF8 portio using the cached
		 * pcie_bar_phys, then keep the mapping — no detach/reattach.
		 *
		 * The detach+reattach path (install83) fails under STRICT_DEVMEM
		 * because after boot.c:820 removes the FM6000 from sysfs the
		 * kernel removes its iomem entry, and /dev/mem rejects mmap of
		 * that range.  install203's cached-path CF8 addresses were also
		 * wrong (bus=0,dev=2 instead of bus=2,dev=0).  Both issues are
		 * fixed here: BAR0 is reprogrammed with the correct CF8 addresses
		 * (0x80020010/14 = bus=2,dev=0,fn=0) and the mapping is kept.
		 * [install204, 2026-10-29]
		 */
		if (d->pcie_bar_phys != 0 && d->pcie_regs != NULL) {
			int rv204 = fm_reprogram_bar_portio(d);
			char b204[128];
			snprintf(b204, sizeof b204,
				 "nosd-fm6000: install204: BAR0 reprogram rv=%d"
				 " lo=0x%08x hi=0x%08x [install204]",
				 rv204,
				 (uint32_t)(d->pcie_bar_phys & 0xFFFFFFF0UL) | 0x4u,
				 (uint32_t)(d->pcie_bar_phys >> 32));
			kmsg(b204);
		} else {
			/* Fallback: BAR not cached or mapping lost; try detach+reattach */
			fm_detach_pcie(d);
			if (fm_attach_pcie(d) != FM_OK) {
				kmsg("nosd-fm6000: pre-DMA: PCIe attach failed; aborting");
				return -1;
			}
		}
		kmsg("nosd-fm6000: pre-DMA: PCIe attached; Bus Master enabled");

		/*
		 * POST-PCIE-INIT TABLE READBACK.
		 *
		 * The PCIe SerDes re-init above triggers link training, which may
		 * cause the FM6000 to soft-reset (FATAL_COUNT bump). A chip reset
		 * wipes all SRAM-based tables including GLORT_TABLE, GLORT_CAM,
		 * and L2F. If they read zero here, we must re-run pipeline_init()
		 * before starting DMA or injection frames will be silently dropped.
		 */
		{
			uint32_t gt1 = 0xdeadbeef, cam0 = 0xdeadbeef;
			uint32_t fc_now = 0;
			char post_msg[200];

			fm_rd_hazardous(d, FM6000_FATAL_COUNT, &fc_now);
			(void)fm_rd(d, 0x00014001u, &gt1);
			(void)fm_rd(d, 0x0000e000u, &cam0);
			snprintf(post_msg, sizeof post_msg,
				"nosd-fm6000: POST_PCIE_INIT: fc=%u TABLE[1]=0x%08x(want=0x0036ffc9) "
				"CAM[0]=0x%08x(want=0x007fffff) alive=%d",
				fc_now, gt1, cam0, fm_alive(d));
			kmsg(post_msg);

			if (gt1 == 0 || gt1 == 0xdeadbeef) {
				kmsg("nosd-fm6000: POST_PCIE_INIT: GLORT_TABLE wiped -- re-running pipeline_init");
				pipeline_init(d);
				kmsg("nosd-fm6000: POST_PCIE_INIT: pipeline_init re-run done");
				/*
				 * Also re-run L2F init since its SRAM would be wiped too.
				 * bring_up_ports and parser link-up are not re-run: parser
				 * SRAM needs the ECC pre-fill burst which fm_mem_fill does
				 * inside pipeline_init(), and the port link state is preserved
				 * by the SerDes (link is still up at the EPL level).
				 */
				{
					int rv2 = fm_l2f_init(d);
					char l2msg[80];
					snprintf(l2msg, sizeof l2msg,
						"nosd-fm6000: POST_PCIE_INIT: L2F re-init rv=%d", rv2);
					kmsg(l2msg);
				}
			}
		}

		/*
		 * Phase 3: full stability wait (10 stable × 500 ms).
		 *
		 * Config Space is now working (link trained).  pciehp events will
		 * complete without hanging.  Use hazardous LBUS reads throughout
		 * to avoid any remaining Config Space risk during this window.
		 * Wait until FATAL_COUNT does not change for 10 consecutive polls.
		 * Cap at 90 s for the pathological case where resets never settle.
		 */
		fc = 0xFFFFFFFFu;
		n_stable = 0;
		fm_clear_offbus(d);
		kmsg("nosd-fm6000: pre-DMA: phase3: full stability wait");
		for (i = 0; i < 180 && n_stable < 10; i++) {
			struct timespec ts = { 0, 50000000L };
			char iter_msg[128];
			snprintf(iter_msg, sizeof iter_msg,
				 "nosd-fm6000: pre-DMA: p3 %d sleep fc=%u stable=%d",
				 i, fc, n_stable);
			kmsg(iter_msg);
			nanosleep(&ts, NULL);
			if (fm_rd_hazardous(d, FM6000_FATAL_COUNT, &fc2) != FM_OK)
				fc2 = 0xFFFFFFFFu;
			snprintf(iter_msg, sizeof iter_msg,
				 "nosd-fm6000: pre-DMA: p3 %d fc=%u->%u stable=%d",
				 i, fc, fc2, n_stable);
			kmsg(iter_msg);
			if (fc2 == fc && fc2 != 0xFFFFFFFFu)
				n_stable++;
			else {
				fc = fc2;
				n_stable = 0;
			}
		}
		snprintf(stab_msg, sizeof stab_msg,
			 "nosd-fm6000: pre-DMA: stability done (fc=%u stable=%d/%d)",
			 fc, n_stable, i);
		kmsg(stab_msg);
	}

	/*
	 * install125: re-run NEXT_CHAIN ring_init with Memory Space disabled.
	 *
	 * Root cause of the TX ring being stuck (TX_RT=0x14, TX_FOUND=0) after
	 * install113's PCIe SerDes re-init:
	 *
	 *   1. Memory Space (PCI_COMMAND bit 1) is enabled on FM6000 when IC=1
	 *      fires.  boot.c established (install59, confirmed by the first TX
	 *      circulation in c5567d2) that enabling PCIe Memory Space before
	 *      IC=1 stalls the TX ring engine: TX_REPLACE_TOKEN sticks at ring
	 *      slot 0 and TX_FOUND never fires, regardless of token state.
	 *
	 *   2. install113's 180+ chip FALTALs (code 0x9a/0x97) flush the
	 *      INIT_TOKEN FIFO.  tx_reload re-writes NEXT_PORT but does NOT
	 *      reset or refill the FIFO.  IC=1 on a RUNNING engine with empty
	 *      FIFO: TX_FOUND=0, fc stable (no FATAL -- engine advances with no
	 *      tokens and no ring activity).
	 *
	 *   3. ESCHED set_cfg2 with TX_FOUND=0 triggers a chip FATAL (measured
	 *      install115).  With SERR# re-enabled, FATAL → ERR_FATAL → SERR# →
	 *      SMI → BIOS SMM → CF8/CFC bus=2 while link bouncing → CTO.
	 *      With SERR# disabled, FATAL → link bounce → kernel CF8/CFC bus=2
	 *      → no SERR# → AMD RS780 cannot generate error completion → stall.
	 *      Both paths deadlock the OS.
	 *
	 * Fix:
	 *   a. Disable SERR# on root ports: suppress SERR# → SMI → SMM path
	 *      for any residual resets during the ring re-init.
	 *   b. Disable Memory Space on FM6000 via CF8/CFC (bus=2 link is stable
	 *      after Phase 3 wait): replicates the pcie_regs==NULL condition
	 *      under which boot.c first achieved TX circulation (c5567d2).
	 *   c. Null d->pcie_regs temporarily: fm_esched_init inside ring_init
	 *      is a no-op when pcie_regs==NULL; ESCHED is restored separately
	 *      after TX has been confirmed circulating.
	 *   d. Run fm_ssched_ring_init(NEXT_CHAIN|NO_SWEEPER): resets the
	 *      INIT_TOKEN FIFO (fm_boot_freelists), re-writes NEXT_PORT scan
	 *      chain, loads 64 fresh tokens, and fires IC=1 on the RESET engine
	 *      (install113 FALTALs reset the IC flip-flop).  With Memory Space
	 *      off, TX circulates.
	 *   e. Restore pcie_regs; re-enable Memory Space after stability wait.
	 *   f. ESCHED set_cfg2 with TX circulating: no FATAL, no SMM path,
	 *      clean DRR_Q+CFG_1+CFG_2 restore.
	 *
	 * SERR# remains disabled until fm_pcie_enable_portio (portio) below,
	 * which re-enables it once the link is confirmed at L0.
	 * [RE 2026-10-27, install125]
	 */
	{
	int circ125 = 0;  /* declared here so ESCHED guard below can read it */

	/*
	 * install134: remove FM6000 from PCIe BEFORE RESET_N to prevent the
	 * pciehp/AER CF8/CFC deadlock that froze install133.
	 *
	 * install133 froze at ESCHED CFG_2 inside boot.c line 863.
	 * Root cause:
	 *   1. After main.c's pre-DMA PCIe SerDes re-init, fm6000_kdrv has an
	 *      active AER handler and pciehp is monitoring the FM6000 slot.
	 *   2. RESET_N drops the PCIe link.  pciehp sees the hot-removal and
	 *      starts polling Config Space; fm6000_kdrv's error_detected fires.
	 *      Both use CF8/CFC (I/O port 0xcf8/0xcfc) on AMD RS780.
	 *   3. boot_cold's fm_pcie_serdes_init fires ~57 SPICO FATALs, each
	 *      bouncing the PCIe link.  pciehp and AER race to do CF8/CFC
	 *      accesses during each bounce.  On AMD RS780 a CF8/CFC read to an
	 *      off-bus device holds the spinlock forever (no CTO for MMIO).
	 *      The kernel deadlocks.
	 *   4. fm_esched_set_cfg2 writes via d->pcie_regs (posted UC MMIO, no
	 *      stall), but the subsequent esched_dbg("done") calls write() (a
	 *      syscall).  With the kernel deadlocked, the syscall never returns.
	 *      Process appears frozen after logging "writing CFG_2".
	 *
	 * Fix:
	 *   a. Remove FM6000 from PCIe BEFORE RESET_N: fm6000_kdrv.remove()
	 *      tears down the AER handler; pciehp stops monitoring the slot.
	 *      No concurrent CF8/CFC during SerDes FALTALs.
	 *   b. fm_detach_pcie(d): fm_attach_pcie is a no-op when pcie_regs !=
	 *      NULL; clearing it ensures boot_cold's fm_attach_pcie re-reads
	 *      the BAR address and reprograms it after the rescan.
	 *   c. boot_cold runs ring_init(NEXT_CHAIN) + SerDes (no concurrent
	 *      CF8/CFC) + its own ESCHED write (boot.c line 863) + stability
	 *      wait.  Do NOT call fm_esched_set_cfg2 again below.
	 *   d. RESET_N wipes pipeline SRAM (parser, LBS, GLORT, L2F).
	 *      Re-run pipeline_init + fm_l2f_init after boot_cold returns.
	 *
	 * TXMP/RXMP root cause (install132): CM_PORT_TXMP_USAGE (0x118800)
	 * and CM_PORT_RXMP_USAGE (0x111000) hold stale non-zero values from
	 * the previous ring run.  RESET_N zeros them (power-on state).
	 * BIST+FREELISTS_ALL does not zero them.
	 * [RE 2026-10-27, install134]
	 */
	{
		struct fm_boot_report brep134;
		int rv_boot;
		char bmsg[192];

		/* a. Remove FM6000 from PCIe to stop pciehp monitoring + AER. */
		{
			int rfd = open("/sys/bus/pci/devices/0000:02:00.0/remove",
				       O_WRONLY);
			if (rfd >= 0) {
				(void)write(rfd, "1\n", 2);
				close(rfd);
				kmsg("nosd-fm6000: ring-reinit: FM6000 removed from PCIe (kills pciehp+AER)");
			} else {
				kmsg("nosd-fm6000: ring-reinit: WARNING: could not remove FM6000 from PCIe");
			}
		}

		/* b. Clear pcie_regs so boot_cold's fm_attach_pcie runs properly. */
		fm_detach_pcie(d);
		nap_ms(200);  /* let fm6000_kdrv.remove() and pciehp settle */

		/* c. RESET_N: zeros TXMP/RXMP; pciehp/AER already gone. */
		{
			int rv_reset = fm_scd_reset_pulse(d);
			snprintf(bmsg, sizeof bmsg,
				"nosd-fm6000: ring-reinit: reset_pulse rv=%d"
				" (zeros TXMP/RXMP; pciehp+AER already removed)",
				rv_reset);
			kmsg(bmsg);
		}
		nap_ms(100);
		fm_clear_offbus(d);

		rv_boot = fm_boot_cold(d, &brep134);
		circ125 = (rv_boot == FM_OK) ? 1 : 0;
		snprintf(bmsg, sizeof bmsg,
			"nosd-fm6000: ring-reinit: fm_boot_cold rv=%d circ=%d",
			rv_boot, circ125);
		kmsg(bmsg);

		/* d. pipeline_init: RESET_N wiped parser/LBS/GLORT/L2F SRAM. */
		if (circ125) {
			/*
			 * boot_cold clears HPIE/DLLSCE/PDCE on the upstream port
			 * (fm_pcie_sltctl_clear_hpie) before its ESCHED writes.
			 * That clearing persists through pipeline_init: no pciehp
			 * events fire on GLORT or other SRAM write FALTALs.
			 * [install137, 2026-10-27]
			 *
			 * install174: clear RS780 error accumulator bits and ENABLE
			 * SERR# before pipeline_init and fm_l2f_init.
			 *
			 * install173 froze immediately after "pipeline_init done"
			 * during fm_l2f_init.  Root cause: L2F SRAM writes trigger
			 * a 1-FATAL ECC soft-reset that briefly bounces the PCIe
			 * link.  The AMD SB700 periodic BIOS SMI timer caught that
			 * bounce; with SERR# disabled the CTO on bus=2 had no error
			 * completion → CPU stalled permanently in SMM.
			 *
			 * Fix: wait for link stability first (link may still be
			 * settling after ring-reinit boot_cold), clear bridge status
			 * to flush any CTOs accumulated during the wait, then enable
			 * SERR# so any subsequent BIOS timer CTO during L2F's brief
			 * FATAL gets an error completion and the SMM handler exits.
			 *
			 * install179: SERR# is re-disabled right after L2F (below).
			 *
			 * install180: moved fm_wait_link_active to before SERR# enable
			 * so the BIOS timer cannot catch a still-settling link with
			 * SERR# already on; added a second bridge-status clear after
			 * the wait to flush CTOs accumulated during wait; removed
			 * fm_pcie_clear_root_aer_errors() which (a) requires SERR#
			 * disabled per its own precondition and (b) is a no-op on
			 * RS780 (no AER extended cap — chain ends VSEC+VC, confirmed
			 * install167) while doing a sysfs pread that acquires kernel
			 * pci_lock, making it vulnerable to BIOS SMI deadlock.
			 * [install174+install180, 2026-10-27]
			 */
			fm_wait_link_active(10000);
			fm_pcie_clear_bridge_status();
			kmsg("nosd-fm6000: ring-reinit: bridge-status cleared [install180]");
			fm_pcie_serr_reenable();
			kmsg("nosd-fm6000: ring-reinit: SERR# enabled pre-l2f [install180]");

			/*
			 * install196: boot.c now pre-fills ALL ECC-sensitive SRAM tables
			 * (parser, LBS_CAM, GLORT, L2F) inside fm_boot_cold() before
			 * fm_esched_set_cfg2().  The fills below (L2F_TABLE_4K/256) are
			 * kept as defence-in-depth for the pipeline_init stage.
			 *
			 * Root cause (install195 freeze): after RESET_N the SRAM ECC is
			 * uninitialised.  fm_esched_set_cfg2()'s CFG_1 writes cause the
			 * ring tokens to access ECC-bad cells → sustained self-resets →
			 * BIOS periodic-timer CF8 fires during a FATAL → BIOS SERR#
			 * cascade → RS780 stalls.  boot.c's pre-fill ensures CFG_1's FATAL
			 * is brief (the normal 1–2 resets, not hundreds), so the cascade
			 * window is too narrow to complete.  [install195/196, 2026-10-28]
			 */
			{
				int rv_fill4k, rv_fill256;
				char fmsg[128];
				/* L2F_TABLE_4K: 4096 entries × 4 words = 16384 words */
				rv_fill4k = fm_mem_fill(d, 0x180000u, 16384u, 0u);
				/* L2F_TABLE_256: ~1024 entries × 4 words = 4096 words */
				rv_fill256 = fm_mem_fill(d, 0x1a0000u, 4096u, 0u);
				snprintf(fmsg, sizeof fmsg,
					"nosd-fm6000: ring-reinit: L2F pre-fill rv4k=%d rv256=%d [install196]",
					rv_fill4k, rv_fill256);
				kmsg(fmsg);
			}
			{
				int rv_l2f = fm_l2f_init(d);
				char l2msg[80];
				snprintf(l2msg, sizeof l2msg,
					"nosd-fm6000: ring-reinit: L2F pre-init rv=%d [install194]",
					rv_l2f);
				kmsg(l2msg);
			}
			kmsg("nosd-fm6000: ring-reinit: re-running pipeline_init (RESET_N wiped SRAM)");
			pipeline_init(d);
			kmsg("nosd-fm6000: ring-reinit: pipeline_init done [install194]");
			/* L2F SRAM already has valid ECC; no second fm_l2f_init needed */
			kmsg("nosd-fm6000: ring-reinit: SERR# stays enabled post-pipeline [install194]");
		}
	}

	/*
	 * install192: removed fm_pcie_serr_disable() and 300ms nanosleep that
	 * install189/190 inserted here.
	 *
	 * install191 showed both were dangerous: the serr_disable CF8 call fired
	 * the SB700 I/O-port SMI trap; the BIOS entered SMM and read bus=2 at
	 * the exact moment a post-L2F ring FATAL bounced the FM6000 link → CTO
	 * → cascading BIOS SERR# handler SMI → RS780 stall.  Every CF8 call in
	 * the post-L2F window carries this ~30% freeze risk.
	 *
	 * Fix: skip all CF8 calls here.  The sysfs rescan below (install184)
	 * uses kernel MMCONFIG — no SB700 I/O-port SMI trap, no bus=2 CTO risk.
	 * SERR# remains at whatever boot_cold(circ=1) left it (0x0107 from
	 * boot.c's serr_reenable before ESCHED).  With SERR# enabled and the
	 * FM6000 UP after L2F, the periodic BIOS timer reads bus=2 → valid
	 * response → no deadlock.
	 * [install192, 2026-10-28]
	 */
	kmsg("nosd-fm6000: install192: post-L2F going direct to sysfs rescan (no CF8)");

	/*
	 * install140: fm_pcie_dev_memspc_enable() removed.
	 * On AMD RS780, a CF8/CFC write to bus=2 with SERR# disabled has no
	 * error completion on CTO -- the outw stalls the CPU indefinitely if
	 * the PCIe link is still settling after ring-reinit boot_cold.
	 * Memory Space + Bus Master are restored safely by
	 * fm_pcie_enable_portio() below: SERR# re-enabled first, LNKSTA
	 * polled to L0, then CF8/CFC with bounded-stall protection.
	 * [install139 freeze, RE 2026-10-27]
	 */

	/*
	 * install134: fm_boot_cold ran ESCHED set_cfg2 internally (boot.c
	 * line 863) as part of its post-ring-init sequence.  Do NOT call it
	 * again here: a redundant ESCHED on an already-circulating ring with
	 * Memory Space potentially off will re-trigger the CF8/CFC freeze.
	 * [install133 lesson]
	 */
	if (!circ125)
		kmsg("nosd-fm6000: ring-reinit: boot_cold failed (circ=0) -- no ESCHED");
	else
		kmsg("nosd-fm6000: ring-reinit: boot_cold ESCHED done (boot.c:863)");
	} /* end circ125 scope */

	/*
	 * install182: remove the second pre-portio bridge_clear (install169).
	 *
	 * install181 showed (markers A-G) that the freeze is inside the
	 * fm_pcie_clear_bridge_status() call at marker E — AFTER markers A-D
	 * and dllla-stable all succeeded.  The BIOS periodic SMI timer fires
	 * every ~3-4s via CF8/CFC to bus=2; with SERR# disabled a CTO on that
	 * bus=2 read (FM6000 link momentarily down) stalls the CPU permanently
	 * in SMM.  The timer appears to fire deterministically at the point
	 * where the timing of the pre-portio bridge_clear aligns with the
	 * ~3-4s interval.
	 *
	 * The pre-portio bridge_clear is redundant: fm_pcie_enable_portio()
	 * already contains its own bridge-status clear (install168, visible in
	 * the log as "portio: bridge status cleared") before the bus=2 write.
	 * That inner clear covers the same status bits and is the last clear
	 * before the write TLP is posted.  Removing this outer clear eliminates
	 * one CF8/CFC exposure window and shifts the timing so the BIOS SMI
	 * timer fires after portio rather than during it.
	 *
	 * install179's bridge_clear (marker A) right after L2F + SERR# disable
	 * is kept: it flushes the fresh CTO latch from ring-reinit activity
	 * and gives a clean slate for portio's own install168 inner clear.
	 * [install182, 2026-10-27]
	 */
	/*
	 * install184: replace CF8/CFC portio with sysfs PCIe rescan +
	 * sysfs command-register write (fm_pcie_enable_command).
	 *
	 * Root cause of portio freezes (install181-183): fm_pcie_enable_portio
	 * uses iopl(3) + outl to 0xCF8 (x86 CF8/CFC legacy PCI config access).
	 * Every outl to 0xCF8 fires an AMD SB700 I/O-port SMI trap.  The BIOS
	 * SMM handler reads bus=2 (FM6000) via CF8/CFC.  The ring-reinit link
	 * bounce (second fm_boot_cold PCIe SerDes re-init) leaves a CTO latch
	 * in the RS780.  Any BIOS SMM bus=2 CF8/CFC read with the latch active
	 * stalls the CPU permanently in SMM (NMI deferred; no exit).
	 *
	 * Fix: the kernel uses MMCONFIG (ECAM) for PCIe config space access —
	 * no 0xCF8 I/O port write, no SB700 I/O-port SMI trap.  fm_boot_cold
	 * already uses this path (rescan sysfs + fm_pcie_enable_command sysfs
	 * pwrite) and it works reliably.  [install184, 2026-10-28]
	 */
	/*
	 * install200: gate the rescan on FATAL_COUNT stability.
	 *
	 * install199 root cause: the rescan write() stalled in SMM.  The ring
	 * still has FATALs after ESCHED completes; each FATAL briefly bounces
	 * the PCIe link.  The BIOS periodic-timer CF8/CFC read to bus=2 (every
	 * ~3.5 s) fires during a bounce → completion timeout → CPU stuck in SMM
	 * permanently.  The pci_scan_bus() call made by the rescan write() runs
	 * into this stall and never returns.  A fixed 2 s nap is not enough:
	 * ring-reinit FATALs can continue for > 2 s after ESCHED.
	 *
	 * Fix: replace the fixed nap with the same FATAL_COUNT stability poll
	 * used in boot.c:851–874 (pre-DMA stability wait).  Read fc every 500 ms;
	 * when it is unchanged for 20 consecutive polls (10 s of silence) the ring
	 * is quiet, all link bounces have died, and a BIOS SMI fired during the
	 * rescan will see a stable FM6000 on bus=2 → SMM exits normally.
	 *
	 * d->pcie_regs is valid here: fm_boot_cold's internal rescan (boot.c:763)
	 * called fm_attach_pcie(d) which maps BAR0; the subsequent device removal
	 * (boot.c:820) removes the kernel bus entry but leaves the BAR0 mmap intact.
	 * [install200, 2026-10-29]
	 */
	kmsg("nosd-fm6000: install200: clearing SLTCTL [install200]");
	fm_pcie_sltctl_clear_hpie();
	{
		int wla200 = fm_wait_link_active(10000);
		char wla_buf[96];
		snprintf(wla_buf, sizeof(wla_buf),
			 "nosd-fm6000: install200: link active rv=%d [install200]",
			 wla200);
		kmsg(wla_buf);
	}
	kmsg("nosd-fm6000: install201: fc stability poll start [install201]");
	{
		uint32_t fc200 = 0, fc200b = 0;
		int n_stable200 = 0;
		char fc_msg[128];
		fm_rd(d, 0x8, &fc200);
		snprintf(fc_msg, sizeof(fc_msg),
			 "nosd-fm6000: install201: initial fc=%u [install201]", fc200);
		kmsg(fc_msg);
		for (int i200 = 0; i200 < 120 && n_stable200 < 20; i200++) {
			struct timespec ts200 = { 0, 500000000L };
			nanosleep(&ts200, NULL);
			fm_rd(d, 0x8, &fc200b);
			if (fc200b == fc200) {
				n_stable200++;
			} else {
				fc200 = fc200b;
				n_stable200 = 0;
			}
		}
		snprintf(fc_msg, sizeof(fc_msg),
			 "nosd-fm6000: install201: fc=%u n_stable=%d [install201]",
			 fc200, n_stable200);
		kmsg(fc_msg);
	}
	/*
	 * install202: skip the sysfs rescan entirely.
	 *
	 * install200/install201 analysis (2026-10-29):
	 *
	 *   The sysfs write() to /sys/class/pci_bus/0000:02/rescan deadlocks the
	 *   CPU in BIOS SMM every time.  The root cause trace from pci.c and
	 *   fm6000_kdrv.c:
	 *
	 *     pci_scan_bus() reads FM6000 config space via MMCONFIG.  On AMD
	 *     RS780, an MMCONFIG read to bus=2 that coincides with a momentary
	 *     link glitch causes a Completion Timeout (CTO).  With SERR# enabled
	 *     the RS780 signals the BIOS SERR# SMI handler.  The SMM handler then
	 *     re-reads bus=2 via CF8/CFC to diagnose the fault.  CF8/CFC reads to
	 *     bus=2 stall the CPU indefinitely if the link is mid-training.  The
	 *     BIOS enters an infinite "retry the CF8 read" loop inside SMM, NMI is
	 *     deferred, and the CPU never returns to OS.  (Empirical: install113–
	 *     install200, all 8 attempts, same freeze at the rescan write.)
	 *
	 *   Memory Space + Bus Master are already ENABLED on the FM6000 hardware.
	 *   boot.c:784 called fm_pcie_enable_command() after Phase 2 boot_cold's
	 *   internal rescan, writing 0x0406 (MemSp + BusMaster + IntDis) to the
	 *   FM6000 Command register.  The subsequent device removal at boot.c:820
	 *   does NOT change the hardware Command register; it only removes the
	 *   kernel's software representation.  d->pcie_regs (mapped via /dev/mem)
	 *   remains valid for the same reason.
	 *
	 *   fm6000_kdrv probe() only silences pciehp, AER, and PME on the parent
	 *   root port; Phase 2's probe() (from the boot.c:763 internal rescan)
	 *   already did that, and remove() is a no-op, so those guards persist.
	 *   The kernel DMA API is not used; fm_dma_init() pins pages via mlock +
	 *   /proc/self/pagemap and reads d->pcie_regs directly.
	 *
	 *   Conclusion: the rescan serves no purpose that boot.c:784 has not
	 *   already fulfilled.  Skipping it avoids the SMM freeze entirely.
	 *
	 * fm_pcie_enable_portio() below confirms DLLLA=1 (link truly active,
	 * belt-and-suspenders after the fc poll above), clears residual bridge
	 * error bits, and re-writes 0x0406 to the FM6000 Command register via a
	 * posted CF8 write (posted = completes immediately from CPU's perspective,
	 * no CTO stall risk — install172 confirmed this).  No sysfs access, no
	 * kernel rescan, no SMM hazard.  [install202, 2026-10-29]
	 */
	/*
	 * install206: skip fm_pcie_enable_portio here.
	 *
	 * install202 called fm_pcie_enable_portio to re-confirm DLLLA and
	 * re-write Command=0x0406.  This CF8 portio write fires the AMD SB700
	 * I/O-port SMI trap; the BIOS SMM handler re-reads bus=2 via CF8/CFC.
	 * When the 2nd boot_cold (ring-reinit) used install205's portio path
	 * (no sysfs rescan), the FM6000 PCIe link had a residual CTO latch from
	 * the RESET_N pulse; the BIOS CF8 read stalls the CPU permanently in SMM.
	 *
	 * The portio call is redundant:
	 *   • DLLLA=1 was already confirmed by install200's fm_wait_link_active.
	 *   • Command=0x0406 (Memory Space + Bus Master + IntDis) was written by
	 *     fm_pcie_enable_portio() inside boot.c's install205 portio path AND
	 *     by fm_attach_pcie()'s cached path CF8 write (bus=2, reg=0x04).
	 *   • Bridge status was cleared by install180's fm_pcie_clear_bridge_status.
	 *
	 * Removing this CF8 call eliminates the SMM freeze.
	 * [install206, 2026-10-29]
	 */
	kmsg("nosd-fm6000: install206: portio skipped — Command+link confirmed by install200/205 [install206]");
	fm_pcie_sltctl_clear_hpie();
	{
		int rv184 = fm_pcie_enable_command(d);
		char buf184[96];
		snprintf(buf184, sizeof(buf184),
			 "nosd-fm6000: install184: enable_command rv=%d [install184]",
			 rv184);
		kmsg(buf184);
	}
	kmsg("nosd-fm6000: install184: MemSp+BM restored via sysfs [install184]");
	bar0_probe(d, "NORMAL-boot");

	/*
	 * install207: disable SERR# and Root AER Command before DMA init.
	 *
	 * DMA init programs FM6000 DMA-engine registers via d->pcie_regs.
	 * If any write triggers a FATAL (PCIe link bounce), two independent
	 * freeze paths open:
	 *
	 *   A. SERR# enabled: FATAL → SERR# → BIOS SMI → SMM reads CF8 to
	 *      bus=2; if the link is still mid-bounce the CF8 read stalls the
	 *      CPU in SMM permanently.
	 *
	 *   B. Root AER Command non-zero: FATAL → AER MSI → kernel aer_isr()
	 *      reads Root Error Source ID, then calls pci_read_config_dword on
	 *      bus=2; on AMD RS780 a config-space read to a bouncing endpoint
	 *      blocks the CPU permanently (no CTO).
	 *
	 * fm_pcie_disable_root_aer_cmd() was called before ESCHED writes in the
	 * ring-reinit path (inside boot.c) and restored afterwards.  The same
	 * disable was supposed to bracket DMA init here but the call was absent.
	 * [install207, 2026-10-29]
	 *
	 * install210: reorder to clear CTO latch and disable SMI BEFORE any CF8
	 * write (fm_pcie_serr_disable / fm_pcie_disable_root_aer_cmd both use
	 * CF8/CFC which fire the AMD SB700 I/O-port SMI trap).
	 *
	 * Root cause of install207–209 stall: fm_pcie_serr_disable() was called
	 * first; its outl(0xCF8) fired the SB700 I/O-port SMI trap; the BIOS
	 * SMM handler read bus=2 (FM6000) via CF8/CFC; a residual CTO latch
	 * from pipeline_init / bring_up_ports link activity stalled the CPU
	 * permanently in SMM (NMI deferred, no exit).
	 *
	 * Fix sequence:
	 *   1. fm_pcie_clear_bridge_status_sysfs() — MMCONFIG only, no CF8,
	 *      no SMI trap, flushes any CTO latch accumulated since install180.
	 *   2. fm_pcie_smi_global_disable() — CF8 to find PMIO base, fires SMI
	 *      once, but link is now stable and CTO latch is clear so BIOS SMM
	 *      reads bus=2 successfully and exits; GBL_SMI_EN then set to 0.
	 *   3. fm_pcie_serr_disable() — CF8 writes now fire I/O-port SMI trap
	 *      but GBL_SMI_EN=0 so no SMM is generated; safe.
	 *   4. fm_pcie_disable_root_aer_cmd() — likewise safe.
	 * [install210, 2026-11-06]
	 */
	fm_pcie_clear_bridge_status_sysfs();
	kmsg("nosd-fm6000: install210: bridge-status cleared (sysfs, no CF8) [install210]");
	if (fm_pcie_smi_global_disable())
		kmsg("nosd-fm6000: install211: SMI disabled; CF8 writes now safe [install211]");
	else
		kmsg("nosd-fm6000: install211: WARNING: SMI NOT disabled (PMIO not found) [install211]");

	/*
	 * install246: third fm_pcie_serdes_init() to get a DL_Init that runs
	 * with PCI_DMA_CFG=0x35 (DMAEn=1 → nonzero PD flow-control credits).
	 *
	 * Root cause of install241 BAR0 write stall (fully confirmed by install245):
	 *
	 * EVERY DL_Init triggered in this path is preceded by a FATAL that
	 * resets FM6000_PCI_DMA_CFG=0:
	 *
	 *   1. ring_reinit's fm_boot_cold: ~31 FAT ALs (freelists) reset all FM6000
	 *      registers.  fm_pcie_serdes_init (#2) writes PCI_DMA_CFG=0x35 then
	 *      PCI_CORE_CTRL_1 → DL_Init with DMAEn=1.  BUT the subsequent port /
	 *      pipeline init causes 1 more FATAL (confirmed: install201 fc=1) which
	 *      resets PCI_DMA_CFG=0.  The chip self-trains from Detect with
	 *      PCI_DMA_CFG=0 → PD credits=0.
	 *
	 *   2. install242 LNKCTL retrain: Recovery triggered another FATAL on
	 *      every attempt (confirmed: fc wraps on each retrain).  install245
	 *      re-wrote PCI_DMA_CFG=0x35 before the retrain, but the retrain's
	 *      FATAL zeroed it again before DL_Init ran.  Writing PCI_DMA_CFG=0x35
	 *      after a FATAL is always too late — PD credits are set at DL_Init
	 *      time and don't change until the next DL_Init.
	 *
	 * Fix: use fm_pcie_serdes_init() (SerDes re-init #3) after all FAT ALs
	 * are done.  Its sequence:
	 *   SOFT_RESET_PCIE cycle  — may cause a synchronous FATAL (clears fast)
	 *   SBus SerDes config writes
	 *   PCI_DMA_CFG = 0x35      — written AFTER any FATAL from SerDes init
	 *   PCI_CORE_CTRL_1 = 0x1c01f → DL_Init with DMAEn=1 → nonzero PD credits
	 *
	 * No subsequent FATAL follows (port/pipeline already done), so PD credits
	 * stay nonzero and BAR0 Memory Writes are accepted by the RS780.
	 * This matches the pcie_init_main.c (tool) flow that works.
	 *
	 * PCI_CORE_CTRL_1 disrupts the SCD slot; LBUS must be released immediately
	 * and reopened with the same recovery used after the second SerDes init
	 * in ring_reinit (munmap → wait 5s → fm_wait_link_active → fm_reopen_lbus).
	 * CF8 Config Writes to bus=2 deadlock after the sysfs rescan (install192),
	 * so fm_pcie_enable_portio(2,...) is intentionally skipped here; Command
	 * and BAR0 written earlier by boot.c:784 persist through SOFT_RESET_PCIE.
	 * [install246, 2026-11-16]
	 */
	{
		char               slot246[FM_SLOT_LEN];
		volatile uint32_t *saved_pcie_regs   = d->pcie_regs;
		size_t             saved_pcie_bytes  = d->pcie_bar_bytes;
		unsigned long      saved_pcie_phys   = d->pcie_bar_phys;
		int                saved_pcie_bar_fd = d->pcie_bar_fd;
		int                saved_banks_ready = d->banks_ready;
		int                saved_boot_done   = d->boot_done;
		int                saved_sched_ready = d->sched_ready;
		int                rv246;
		char               b246[128];

		snprintf(slot246, sizeof(slot246), "%s", d->slot);

		rv246 = fm_pcie_serdes_init(d);
		snprintf(b246, sizeof(b246),
			 "nosd-fm6000: install246: SerDes re-init #3 rv=%d [install246]",
			 rv246);
		kmsg(b246);

		/* PCI_CORE_CTRL_1 disrupted the SCD slot; release LBUS immediately. */
		munmap((void *)d->regs, d->bar_bytes);
		close(d->bar_fd);
		d->regs   = NULL;
		d->bar_fd = -1;

		kmsg("nosd-fm6000: install246: waiting 5s for SCD slot to stabilize [install246]");
		{
			struct timespec nap5 = { 5, 0 };
			nanosleep(&nap5, NULL);
		}

		(void)fm_upstream_link_disable(0);

		{
			int wla246 = fm_wait_link_active(15000);
			char b246w[128];
			snprintf(b246w, sizeof(b246w),
				 "nosd-fm6000: install246: DLLLA rv=%d [install246]",
				 wla246);
			kmsg(b246w);
		}

		/* fm_reopen_lbus_devmem clears d with memset; restore PCIe state after. */
		if (fm_reopen_lbus_devmem(d, slot246) != FM_OK) {
			kmsg("nosd-fm6000: install246: FATAL: cannot reopen LBUS after SerDes #3 [install246]");
			return -1;
		}
		d->pcie_regs      = saved_pcie_regs;
		d->pcie_bar_bytes = saved_pcie_bytes;
		d->pcie_bar_phys  = saved_pcie_phys;
		d->pcie_bar_fd    = saved_pcie_bar_fd;
		d->banks_ready    = saved_banks_ready;
		d->boot_done      = saved_boot_done;
		d->sched_ready    = saved_sched_ready;
		kmsg("nosd-fm6000: install246: LBUS reopened after SerDes #3 [install246]");

		/* FATAL_COUNT stability: up to 20 × 500ms, require 5 consecutive stable. */
		{
			uint32_t fc246a = 0, fc246b = 0;
			int n246 = 0, i246;
			char fb246[128];

			fm_rd(d, 0x8, &fc246a);
			for (i246 = 0; i246 < 20 && n246 < 5; i246++) {
				struct timespec ts = { 0, 500000000L };
				nanosleep(&ts, NULL);
				fm_rd(d, 0x8, &fc246b);
				if (fc246b == fc246a)
					n246++;
				else {
					fc246a = fc246b;
					n246 = 0;
				}
			}
			snprintf(fb246, sizeof(fb246),
				 "nosd-fm6000: install246: post-SerDes-3 fc=0x%08x n_stable=%d [install246]",
				 fc246a, n246);
			kmsg(fb246);
		}
		/* Confirm PCI_DMA_CFG=0x35 from fm_pcie_serdes_init; re-write if another FATAL reset it. */
		{
			uint32_t pdc246 = 0xdeadbeef;
			char b246d[192];

			fm_rd(d, FM6000_PCI_DMA_CFG, &pdc246);
			snprintf(b246d, sizeof(b246d),
				 "nosd-fm6000: install246: PCI_DMA_CFG=0x%05x [install246]",
				 pdc246);
			kmsg(b246d);
			if (pdc246 != 0x35u) {
				kmsg("nosd-fm6000: install246: WARNING PCI_DMA_CFG not 0x35"
				     " — another FATAL reset it; re-writing [install246]");
				fm_wr(d, FM6000_PCI_DMA_CFG, 0x35u);
			}
		}

		/*
		 * install247: sysfs rescan bus=2 + BAR0 remap after SerDes re-init #3.
		 *
		 * Root cause of bar_check: cfg=0xffffffff (confirmed install246):
		 *   fm_pcie_serdes_init's SOFT_RESET_PCIE clears the FM6000's PCIe BAR0
		 *   config register (0xe2000000 → 0x0).  pciehp also removes 0000:02:00.0
		 *   from sysfs when the link bounces.  Without a rescan:
		 *     a. The FM6000's BAR0 decoder no longer claims 0xe2000000 → all
		 *        BAR0 Memory Write TLPs are silently discarded.  DMA_CFG, CMD_TX,
		 *        CMD_RX never reach the DMA engine.
		 *     b. BAR0 Memory Read TLPs return CTO (0xffffffff) — the FM6000 has
		 *        no address decoder active for BAR0.
		 *     c. The DMA engine never starts; rx_frames=0 forever.
		 *
		 * Fix: rescan bus=2 (kernel re-enumerates FM6000, restores BAR0 and
		 * Command config registers via ECAM), then remap d->pcie_regs.
		 * Safe here: SMI is globally disabled (install211), SERR# is still
		 * enabled (install209 has not run), FM6000 is stable (install201 fc poll).
		 * [install247, 2026-11-16]
		 */
		{
			char b247[192];
			int  rfd247;

			rfd247 = open("/sys/class/pci_bus/0000:02/rescan", O_WRONLY);
			if (rfd247 >= 0) {
				(void)write(rfd247, "1\n", 2);
				close(rfd247);
				kmsg("nosd-fm6000: install247: bus=2 rescan done [install247]");
			} else {
				kmsg("nosd-fm6000: install247: WARNING bus=2 rescan open failed [install247]");
			}
			nap_ms(200); /* let fm6000_kdrv probe() settle */

			/* Remap BAR0: SOFT_RESET_PCIE clears the FM6000 BAR0 config register. */
			fm_detach_pcie(d);
			if (fm_attach_pcie(d) == FM_OK) {
				snprintf(b247, sizeof(b247),
					 "nosd-fm6000: install247: BAR0 remapped"
					 " regs=%p phys=0x%016lx [install247]",
					 (void *)d->pcie_regs, d->pcie_bar_phys);
				kmsg(b247);
			} else {
				kmsg("nosd-fm6000: install247: WARNING BAR0 remap failed; using saved mapping [install247]");
				/* Restore stale mapping as fallback; install221 will catch NULL. */
				d->pcie_regs      = saved_pcie_regs;
				d->pcie_bar_bytes = saved_pcie_bytes;
				d->pcie_bar_phys  = saved_pcie_phys;
				d->pcie_bar_fd    = saved_pcie_bar_fd;
			}
		}
	}

	/*
	 * install254: SERR# disabled BEFORE tx_reload.
	 *
	 * install253 diagnosis: tx_reload(SKIP_PLL) runs at ~90s with SERR#
	 * still enabled.  If the ring is STUCK, esched_set_cfg2(IC=0) fires a
	 * chip FATAL, which asserts SERR# → Linux AER handler → CF8 access to
	 * bus=2 stalls waiting for BIOS SMM → kernel deadlock → SSH unreachable
	 * from ~90s to reboot at ~374s.  The deadlock prevents reading dmesg.
	 *
	 * Fix: disable SERR# and AER before tx_reload so any FATAL during the
	 * SSCHED/ESCHED restore is silent.  The original install209 comment
	 * ("before DMA init") still holds — SERR# is never re-enabled after
	 * this point.  Moving the disable earlier is safe and allows the kernel
	 * to stay responsive so the tx_reload result can be read via SSH.
	 * [install254, 2026-11-18]
	 */
	fm_pcie_serr_disable();
	fm_pcie_disable_root_aer_cmd();
	kmsg("nosd-fm6000: install254: SERR#+AER-cmd disabled before tx_reload [install254]");

	/*
	 * install284: JSS-hold + PLL wait + ring_init after SerDes #3 (install246).
	 *
	 * install252/253's tx_reload(SKIP_PLL) left the SSCHED ring STUCK on cold
	 * boot (TX_RT=0x0, TX_FOUND=0 on probe): fc=177 in first 100 polls, tx_sent=0.
	 *
	 * Root cause: SOFT_RESET_PCIE (install246) resets PLL_CTRL_0=0, JSS_CFG_8=0
	 * (IC=0), and all FM6000 chip registers.  SSCHED SRAM (NEXT_PORT, freelist)
	 * is intact.  tx_reload writes NEXT_PORT scan chain but does NOT reload
	 * freelists or probe TX_FOUND/TX_RT, so a stuck ring stays stuck.
	 * ring_init includes freelists + probe and correctly un-sticks the ring.
	 *
	 * install249/250 (ring_init without JSS-hold): _need_reinit=1 (PLL_CTRL_0=0)
	 * → ring_init writes PLL_CTRL_0=GOLDEN → PLL re-lock triggers a true HARD
	 * FATAL (FATAL_COUNT++, SSCHED SRAM wiped, NEXT_PORT=0) → STUCK.
	 *
	 * Fix: mirror boot.c step 6–7 exactly (same as RESET reprogram install283):
	 * hold JSS in SOFT_RESET, write PLL_CTRL_0=GOLDEN safely, wait for PLL lock,
	 * release JSS, then ring_init with NEXT_SKIP_PLL.  On cold boot PLL=0x0
	 * after 300 ms (PLL not locked); ring_init fails rv=-5 on tries 0–4; ESCHED
	 * skip workaround confirms "link active after esched".  During later RESET
	 * reprogram cycles the PLL locks and ring_init succeeds rv=0 circ=1.
	 * [install284, 2026-11-26]
	 */
	{
		char spll284[128];

		ring_mark(d, "301-284-before-jss");
		(void)fm_wr(d, FM6000_SOFT_RESET, FM6000_SOFT_RESET_JSS);
		kmsg("nosd-fm6000: install284: JSS held in SOFT_RESET [install284]");

		/* install300: the SerDes init's fatals reset the management block,
		 * undoing boot step 5 (scan chain to normal mode). Redo it before
		 * the PLL, in boot.c's order. */
		{
			uint32_t p0 = 0, p1 = 0, ss0 = 0, ss1 = 0;
			char b300[160];
			(void)fm_rd_hazardous(d, FM6000_PLL_STATUS, &p0);
			(void)fm_rd_hazardous(d, FM6000_SCAN_STATUS, &ss0);
			(void)fm_wr(d, FM6000_SCAN_CONFIG_DATA_IN, 0x88800000u);
			(void)fm_wr(d, FM6000_SCAN_CONFIG_DATA_IN, 0x88008000u);
			(void)fm_wr(d, FM6000_SCAN_CONFIG_DATA_IN, 0x80000040u);
			(void)fm_wr(d, FM6000_SCAN_CONTROL, FM6000_SCAN_CHAIN_CORE);
			(void)fm_wr(d, FM6000_SCAN_CHAIN_DATA_IN, 0xffffffffu);
			nap_ms(10);
			(void)fm_rd_hazardous(d, FM6000_PLL_STATUS, &p1);
			(void)fm_rd_hazardous(d, FM6000_SCAN_STATUS, &ss1);
			snprintf(b300, sizeof b300,
				 "nosd-fm6000: install300: scan step5 pll 0x%x->0x%x scan 0x%x->0x%x",
				 p0, p1, ss0, ss1);
			kmsg(b300);
			fc_mark(d, "300-scan");
		}

		(void)fm_wr(d, FM6000_PLL_CTRL_0, FM6000_PLL_CTRL_0_GOLDEN);
		(void)fm_wr(d, FM6000_PLL_CTRL_1, FM6000_PLL_CTRL_1_GOLDEN);
		(void)fm_wr(d, FM6000_DLL_CTRL,   FM6000_DLL_CTRL_ENABLE);

		{
			uint32_t pll284 = 0;
			unsigned w284;
			for (w284 = 0; w284 < FM6000_PLL_LOCK_MAX_MS; w284++) {
				if (fm_rd_hazardous(d, FM6000_PLL_STATUS, &pll284) == FM_OK &&
				    (pll284 & FM6000_PLL_STATUS_LOCKED_ALL) ==
				    FM6000_PLL_STATUS_LOCKED_ALL)
					break;
				usleep(1000);
			}
			snprintf(spll284, sizeof spll284,
				"nosd-fm6000: install284: pre-ring PLL waited=%u pll=0x%08x [install284]",
				w284, pll284);
			kmsg(spll284);
		}

		(void)fm_wr(d, FM6000_SOFT_RESET, 0);
		kmsg("nosd-fm6000: install284: JSS released [install284]");

		{
			struct fm_ssched_report srep284 = {0};
			int circ284 = 0;
			char sri284[128];
			int rv_ri284 = FM_EOFFBUS;

			for (int ring_try284 = 0;
			     ring_try284 < 5 &&
			     rv_ri284 < 0 && rv_ri284 != FM_ERR;
			     ring_try284++) {
				fm_clear_offbus(d);
				memset(&srep284, 0, sizeof srep284);
				circ284 = 0;
				rv_ri284 = fm_ssched_ring_init(d,
					FM_SSCHED_NEXT_CHAIN |
					FM_SSCHED_NO_SWEEPER |
					FM_SSCHED_NEXT_SKIP_PLL,
					&circ284, &srep284);
				snprintf(sri284, sizeof sri284,
					"nosd-fm6000: install284: ring_init try=%d rv=%d circ=%d lf=0x%08x [install284]",
					ring_try284, rv_ri284, circ284,
					srep284.last_fatal);
				kmsg(sri284);
				if (rv_ri284 < 0)
					nap_ms(2000);
			}
			if (rv_ri284 >= 0) {
				(void)fm_wr(d, FM6000_SWEEPER_CFG_4, 0u);
				nap_ms(300);
				fc_mark(d, "300-284ring-cfg4-off");
			}

			{
				int rv_cfg2_284 = fm_esched_set_cfg2(d, FM_ESCHED_CFG2_SKIP_FP_PORTS);
				char b284e[128];
				snprintf(b284e, sizeof b284e,
					"nosd-fm6000: install284: esched_set_cfg2(SKIP_FP) rv=%d circ=%d [install284]",
					rv_cfg2_284, circ284);
				kmsg(b284e);
			}

			(void)fm_wait_link_active(2000);
			kmsg("nosd-fm6000: install284: link active after esched [install284]");

			/*
			 * install286: when cold-boot ring_init fails (rv_ri284 < 0),
			 * recover via SCD reset pulse.  After SOFT_RESET_PCIE (install246),
			 * PLL_CTRL_0=0 but SPICO ROM never re-ran — without SPICO ROM
			 * initialization the PLL hardware cannot lock regardless of
			 * PLL_CTRL_0 value → fm_boot_freelists inside ring_init times out
			 * → rv=-5 on all 5 tries.  Driving RESET_N via SCD forces SPICO
			 * ROM to re-run, PLL hardware initialises, ring_init succeeds rv=0
			 * circ=1 (pll=0x0000000f in 1 poll, same as install283).
			 *
			 * Sequence mirrors install270 (RESET reprogram path) exactly.
			 * [install286, 2026-11-27]
			 */
			if (rv_ri284 < 0) {
				kmsg("nosd-fm6000: install286: ring stuck on cold boot — SCD reset pulse [install286]");

				/* install292: same reset + documented cold init as ring-reinit:
				 * remove the endpoint, pulse, then fm_boot_cold (memfill, BIST,
				 * freelists). Only the ring start below differs. */
				{
					struct fm_boot_report brep292;
					char b292[128];
					fm_detach_pcie(d);
					snprintf(b292, sizeof b292, "nosd-fm6000: install292: reset_pulse rv=%d",
						 fm_scd_reset_pulse(d));
					kmsg(b292);
					nap_ms(100);
					fm_clear_offbus(d);
#if INSTALL_BOOTCOLD
					fm_boot_skip_pcie_serdes = 1;
					int rv292 = fm_boot_cold(d, &brep292);
					fm_boot_skip_pcie_serdes = 0;
					snprintf(b292, sizeof b292, "nosd-fm6000: install292: fm_boot_cold rv=%d", rv292);
					kmsg(b292);
					fm_boot_report_print(&brep292);
#else
					(void)brep292;
					nap_ms(400);
					for (int aw298 = 0; aw298 < 10; aw298++) {
						fm_clear_offbus(d);
						if (fm_alive(d) == 1)
							break;
						nap_ms(1000);
					}
#endif
					{
						uint32_t sr304 = 0xFFFFFFFFu;
						char bsr[96];
						(void)fm_rd_hazardous(d, FM6000_SOFT_RESET, &sr304);
						snprintf(bsr, sizeof bsr, "nosd-fm6000: install304: SOFT_RESET after pulse=0x%x", sr304);
						kmsg(bsr);
					}
					fc_mark(d, "292-reset");
					{
						char b309[128];
						int rfd309;
						{
							/* install310: let the SPI ROM boot finish first. */
							uint32_t bc310 = 0;
							int w310;
							for (w310 = 0; w310 < 20; w310++) {
								(void)fm_rd_hazardous(d, FM6000_BOOT_CTRL, &bc310);
								if (bc310 & 0x20u)
									break;
								nap_ms(1000);
							}
							snprintf(b309, sizeof b309,
								 "nosd-fm6000: install310: EepromLoadDone after %ds BOOT_CTRL=0x%08x", w310, bc310);
							kmsg(b309);
						}
						(void)pcie_lbus_cycle(d, 2);
						rfd309 = open("/sys/class/pci_bus/0000:02/rescan", O_WRONLY);
						if (rfd309 >= 0) {
							(void)write(rfd309, "1\n", 2);
							close(rfd309);
						}
						nap_ms(300);
						fm_detach_pcie(d);
						snprintf(b309, sizeof b309, "nosd-fm6000: install309: attach rv=%d", fm_attach_pcie(d));
						kmsg(b309);
						restore_bar_cmd();
						fc_mark(d, "309-pcie-early");
						bar0_mark(d, "early");
					}
				}
				{
					int rv286_lnk1 = fm_wait_link_active(10000);
					char b286b[128];
					snprintf(b286b, sizeof b286b,
						"nosd-fm6000: install292: post-boot DLLLA rv=%d", rv286_lnk1);
					kmsg(b286b);
					fm_clear_offbus(d);
				}

				fm_clear_offbus(d);

				/* install308: Table 4-1 step 5 -- core logic and EPLs to normal
				 * operating mode -- after the pulse and before the PLL. Without
				 * it the PCIe endpoint enumerates and answers config cycles but
				 * never completes a memory request (EdgeNOS found the same). */
				if (0) {	/* install315: pcie() above already did step 5 */
					uint32_t ss308 = 0;
					char b308[96];
					(void)fm_wr(d, FM6000_SCAN_CONFIG_DATA_IN, 0x88800000u);
					(void)fm_wr(d, FM6000_SCAN_CONFIG_DATA_IN, 0x88008000u);
					(void)fm_wr(d, FM6000_SCAN_CONFIG_DATA_IN, 0x80000040u);
					(void)fm_wr(d, FM6000_SCAN_CONTROL, FM6000_SCAN_CHAIN_CORE);
					(void)fm_wr(d, FM6000_SCAN_CHAIN_DATA_IN, 0xffffffffu);
					(void)fm_rd_hazardous(d, FM6000_SCAN_STATUS, &ss308);
					snprintf(b308, sizeof b308, "nosd-fm6000: install308: scan step5 SCAN_STATUS=0x%x", ss308);
					kmsg(b308);
					fc_mark(d, "308-scan");
				}

				fm_boot_cmd_idle_first = 1;	/* install345 */
				/* install343 DIAGNOSTIC: play EOS's own cold-boot sequence from
				 * just after pcie() through its memory fills, to learn whether
				 * the fills can pass on a pulsed chip at all. */
				{
					char b343[200];
					unsigned to = 0;
					int in_bist347 = 0;
					size_t k, kb0 = 0, kb1 = 0;
					int bistlate = access("/mnt/flash/bistlate", F_OK) == 0;	/* install359 */
						int bistinplace = access("/mnt/flash/bistinplace", F_OK) == 0;	/* install364 */
						int bm_polls = 0;
					for (k = 0; k < sizeof fm_eos_player / sizeof fm_eos_player[0]; k++) {
						const uint32_t *e = fm_eos_player[k];

						/* The capture's SBus status-read loop (entries 0..2751:
						 * op 0x22 on devices 1-4, registers 0x00 and 0x0f, 86
						 * rounds, nothing written) is not played: the boot is
						 * the same without it (cold-trial nosbus, install414). */
						if (e[1] >= 0x00f000u && e[1] <= 0x00f002u)
							continue;
						/* cold-trial owntail */
						if ((g_cold_trial & COLD_OWNTAIL) && ((k >= 3017u && k <= 3026u) || (k >= 4188u && k <= 4193u))) {
							if (k == 3017u) {
								unsigned q;

								for (q = 0; q < 4u; q++)
									(void)fm_wr(d, 0x01c048u + q, 0);
								(void)fm_wr(d, 0x01c04cu, 8u);		/* SchedPeriod 8 */
								(void)fm_wr(d, 0x008062u, 0);		/* RX_REPLACE_TOKEN */
								(void)fm_wr(d, 0x008022u, 0);		/* TX_REPLACE_TOKEN */
								(void)fm_wr(d, FM6000_SOFT_RESET, 0);	/* every module out of reset */
								snprintf(b343, sizeof b343, "nosd-fm6000: cold-trial owntail: tail written fc=0x%x",
									 fc_read_safe(d));
								kmsg(b343);
							}
							continue;
						}
						/* The reset, boot-command and PLL steps between the SBus and
						 * the ring (entries 2752..2839) are boot_own.c's
						 * (cold-trial ownboot, install418) */
						if (k >= 2752u && k <= 2839u) {
							if (k == 2752u) {
								int st = 0, brv = fm_cold_boot_steps(d, &st);

								snprintf(b343, sizeof b343, "nosd-fm6000: boot steps: rv=%d step %d fc=0x%x",
									 brv, st, fc_read_safe(d));
								kmsg(b343);
							}
							continue;
						}
						/* The segment scheduler's ring: the capture's first SSCHED
						 * block (its replace-token clears .. TX INIT_COMPLETE) is
						 * ring_own.c's (cold-trial ownring, install417: the boot
						 * and the pipeline suite as before) */
						if (e[1] >= 0x008000u && e[1] < 0x008080u) {
							static int ring_state;	/* 0 before, 1 in it, 2 after */

							if (ring_state == 0) {
								static struct fm_ring_image ri;
								unsigned q;

								fm_ring_own_build(&ri);
								for (q = 0; q < ri.n; q++)
									(void)fm_wr(d, ri.addr[q], ri.val[q]);
								ring_state = 1;
								snprintf(b343, sizeof b343, "nosd-fm6000: ring: %u ring writes fc=0x%x",
									 ri.n, fc_read_safe(d));
								kmsg(b343);
							}
							if (ring_state == 1) {
								if (e[0] == 0 && e[1] == 0x008021u)
									ring_state = 2;
								continue;
							}
						}
						/* The SRAMs: at the capture's first CRM write, NOSaic's own
						 * initialisation (sram.c) instead, and none of its CRM
						 * traffic (cold-trial ownfill, install416: the boot as
						 * before, the pipeline suite as before, FATAL_COUNT 0). */
						if (e[1] >= 0x01f000u && e[1] < 0x01f300u) {
							static int done;

							if (!done) {
								unsigned bad = 0;
								int frv = fm_sram_fill(d, &bad);

								done = 1;
								snprintf(b343, sizeof b343, "nosd-fm6000: sram: %u SRAM fills rv=%d%s%s fc=0x%x",
									 fm_sram_nfills, frv, frv ? " at " : "",
									 frv ? fm_sram_fills[bad].name : "", fc_read_safe(d));
								kmsg(b343);
							}
							continue;
						}
						/* install363: on a marched chip, skip EOS's CM_QUEUE_STATE_INIT
						 * (0x118800) CRM fills -- that fill kills a marched chip. */
						if (bistlate && kb1 > kb0 && e[0] == 0 && e[1] == 0x01f080u) {
							size_t q;
							int skipq = 0;
							for (q = k + 1; q < k + 4 && q < sizeof fm_eos_player / sizeof fm_eos_player[0]; q++)
								if (fm_eos_player[q][0] == 0 && fm_eos_player[q][1] == 0x01f100u &&
								    (fm_eos_player[q][2] & 0x3fffffu) == 0x118800u)
									skipq = 1;
							if (skipq) {
								while (k < sizeof fm_eos_player / sizeof fm_eos_player[0] &&
								       !(fm_eos_player[k][0] != 0 && fm_eos_player[k][1] == 0x01f001u))
									k++;
								kmsg("nosd-fm6000: install363: skipped CM_QUEUE_STATE_INIT fill");
								continue;
							}
						}
						if (e[0] == 0) {
							/* install346: freelist init (cmd 3) completes in our cold
							 * path, where FIBM and EPL are out of reset, and never at
							 * 0x16 after a pulse. */
							/* install347: skip the BIST march (scan setup 0x63 .. the
							 * normal-mode 0x1c03b write), SOFT_RESET left as EOS has it. */
							if (!bistinplace && e[1] == 0x01c03au && e[2] == 0x63u && kb0 == 0) {
								in_bist347 = 1;
								kb0 = k;
							}
							if (in_bist347) {
								if (e[1] == 0x01c03bu) {
									in_bist347 = 0;
									kb1 = k;
								}
								continue;
							}
							(void)fm_wr(d, e[1], e[2]);
							if (e[1] >= 0x01d200u && e[1] < 0x01d700u)
								usleep(50);	/* BM config: unpaced hangs the host */
						} else if (in_bist347) {
							continue;
						} else if (bistinplace && e[1] == 0x01d08eu && ++bm_polls == 2) {
							/* install364: EOS order, march in place; wait for it properly
							 * (busy 0x3fe..., then 0) before cmd1/cmd3. */
							uint32_t bv = 0, first = 0, busy = 0;
							int bms;
							for (bms = 0; bms < 20000; bms++) {
								(void)fm_rd_hazardous(d, 0x01d08eu, &bv);
								if (bms == 0)
									first = bv;
								if (bv != 0)
									busy++;
								if (bv == 0 && (busy > 0 || bms > 200))
									break;
								usleep(500);
							}
							snprintf(b343, sizeof b343, "nosd-fm6000: install364: in-place march first=0x%x busy=%u polls=%d end=0x%x", first, busy, bms, bv);
							kmsg(b343);
							sleep(1);
						} else {
							uint32_t v = ~e[2];
							int ms, lim = (e[1] == 0x01c022u && e[2] == 0x313u) ? 10000 : 2000;
							for (ms = 0; ms < lim; ms++) {
								if (fm_rd_hazardous(d, e[1], &v) == FM_OK && v == e[2])
									break;
								usleep(500);
							}
							if (e[1] == 0x01c022u && e[2] == 0x313u) {
								uint32_t pst = 0, pc0 = 0, pc1 = 0, sr = 0;
								(void)fm_rd_hazardous(d, 0x01c046u, &pst);
								(void)fm_rd_hazardous(d, 0x01c042u, &pc0);
								(void)fm_rd_hazardous(d, 0x01c043u, &pc1);
								(void)fm_rd_hazardous(d, FM6000_SOFT_RESET, &sr);
								snprintf(b343, sizeof b343, "nosd-fm6000: install344: cmd3 BOOT_CTRL=0x%x after %d polls; PLL_STAT=0x%x PLL_CTRL=0x%08x.%08x SOFT_RESET=0x%x",
									 v, ms, pst, pc0, pc1, sr);
								kmsg(b343);
								/* install359: run EOS's BIST march AFTER freelists
								 * (cmd3), so the ECC of the memories it covers (CM usage
								 * counters, stats) is valid without breaking cmd3. */
								if (bistlate && kb1 > kb0) {
									size_t j;
									unsigned bto = 0;
									snprintf(b343, sizeof b343, "nosd-fm6000: install359: late BIST march entries %zu..%zu", kb0, kb1);
									kmsg(b343);
									for (j = kb0; j <= kb1; j++) {
										const uint32_t *b = fm_eos_player[j];
										if (b[0] == 0) {
											(void)fm_wr(d, b[1], b[2]);
											if (b[1] >= 0x01d200u && b[1] < 0x01d700u)
												usleep(50);
										} else if (b[1] == 0x01d08eu && j > kb0 + 8) {
											/* install360: the completion poll. Wait for the engine to
											 * go busy (EOS sees 0x3fe first) and then idle. */
											uint32_t bv = 0, first = 0, busy = 0;
											int bms;
											for (bms = 0; bms < 20000; bms++) {
												(void)fm_rd_hazardous(d, 0x01d08eu, &bv);
												if (bms == 0)
													first = bv;
												if (bv != 0)
													busy++;
												if (bv == 0 && (busy > 0 || bms > 200))
													break;
												usleep(500);
											}
											{
												uint32_t r1 = 0, r2 = 0, r3 = 0, r4 = 0;
												(void)fm_rd_hazardous(d, 0x01d21bu, &r1);
												(void)fm_rd_hazardous(d, 0x01d407u, &r2);
												(void)fm_rd_hazardous(d, 0x01d487u, &r3);
												(void)fm_rd_hazardous(d, 0x01d08cu, &r4);
												snprintf(b343, sizeof b343, "nosd-fm6000: install360: march BM_ENGINE first=0x%x busy=%u polls=%d end=0x%x cdp0=0x%x spdp0=0x%x spdp1=0x%x 08c=0x%x",
													 first, busy, bms, bv, r1, r2, r3, r4);
												kmsg(b343);
											}
											sleep(3);
										} else {
											uint32_t bv = ~b[2];
											int bms;
											for (bms = 0; bms < 4000; bms++) {
												if (fm_rd_hazardous(d, b[1], &bv) == FM_OK && bv == b[2])
													break;
												usleep(500);
											}
											if (bv != b[2] && ++bto <= 6) {
												snprintf(b343, sizeof b343, "nosd-fm6000: install359: march poll 0x%06x want 0x%x got 0x%x",
													 b[1], b[2], bv);
												kmsg(b343);
											}
										}
									}
									{
										uint32_t ps = 0;
										(void)fm_rd_hazardous(d, FM6000_PIN_STRAP, &ps);
										snprintf(b343, sizeof b343, "nosd-fm6000: install359: late march done, %u poll timeouts, ps=0x%x fc=0x%x",
											 bto, ps, fc_read_safe(d));
										kmsg(b343);
										/* install361: the march wiped the freelists cmd3 built;
										 * redo PLL/SOFT_RESET/cmd1/cmd3 (the entries between the
										 * march end and our position). */
										for (j = kb1 + 1; j <= k; j++) {
											const uint32_t *b = fm_eos_player[j];
											if (b[0] == 0) {
												(void)fm_wr(d, b[1], b[2]);
											} else {
												uint32_t bv = ~b[2];
												int bms;
												for (bms = 0; bms < 20000; bms++) {
													if (fm_rd_hazardous(d, b[1], &bv) == FM_OK && bv == b[2])
														break;
													usleep(500);
												}
												snprintf(b343, sizeof b343, "nosd-fm6000: install361: redo poll 0x%06x want 0x%x got 0x%x after %d",
													 b[1], b[2], bv, bms);
												kmsg(b343);
											}
										}
									}
								}
							}
							if (v != e[2]) {
								to++;
								if (to <= 8) {
									snprintf(b343, sizeof b343, "nosd-fm6000: install343: poll #%zu 0x%06x want 0x%08x got 0x%08x",
										 k, e[1], e[2], v);
									kmsg(b343);
								}
							}
						}
						if ((k & 255) == 255 || (bistlate && k >= 3020 && k <= 3900 && fm_eos_player[k][0] != 0)) {
							uint32_t ps = 0;
							(void)fm_rd_hazardous(d, FM6000_PIN_STRAP, &ps);
							if (ps != 0x208u) {
								snprintf(b343, sizeof b343, "nosd-fm6000: install343: CHIP DEAD by entry %zu (0x%06x)", k, e[1]);
								kmsg(b343);
								break;
							}
						}
					}
					{
						uint32_t ps = 0, trt = 0;
						(void)fm_rd_hazardous(d, FM6000_PIN_STRAP, &ps);
						(void)fm_rd_hazardous(d, FM6000_SSCHED_TX_REPLACE_TOKEN, &trt);
						snprintf(b343, sizeof b343, "nosd-fm6000: install343: EOS player done %zu entries, %u poll timeouts, ps=0x%x TX_RT=0x%08x fc=0x%x",
							 k, to, ps, trt, fc_read_safe(d));
						kmsg(b343);
					}
					g_player343 = 1;
					g_eos_ring342 = 1;
				}
				bar0_mark(d, "343-player");
				if (!g_player343) {
				/* JSS-hold + PLL wait + ring_init (mirrors install283).
				 * install297: only when the PLL is not already locked; the
				 * cold boot locks it, and rewriting a locked PLL is not free. */
				uint32_t pll297 = 0;
				(void)fm_rd_hazardous(d, FM6000_PLL_STATUS, &pll297);
				if ((pll297 & FM6000_PLL_STATUS_LOCKED_ALL) == FM6000_PLL_STATUS_LOCKED_ALL) {
					char b297[96];
					snprintf(b297, sizeof b297, "nosd-fm6000: install297: PLL already locked (0x%x), no rewrite", pll297);
					kmsg(b297);
					/* install337: stay at 0x16 (as pcie() left it) for the boot
					 * commands, as EOS does. */
				} else {
					char spll286[128];
					(void)fm_wr(d, FM6000_SOFT_RESET, FM6000_SOFT_RESET_JSS | FM6000_SOFT_RESET_MSB);
					kmsg("nosd-fm6000: install304: JSS+MSB held in SOFT_RESET");

					(void)fm_wr(d, FM6000_PLL_CTRL_0, FM6000_PLL_CTRL_0_GOLDEN);
					(void)fm_wr(d, FM6000_PLL_CTRL_1, FM6000_PLL_CTRL_1_GOLDEN);
					(void)fm_wr(d, FM6000_DLL_CTRL,   FM6000_DLL_CTRL_ENABLE);

					{
						uint32_t pll286 = 0;
						unsigned w286;
						for (w286 = 0;
						     w286 < FM6000_PLL_LOCK_MAX_MS;
						     w286++) {
							if (fm_rd_hazardous(d,
							    FM6000_PLL_STATUS,
							    &pll286) == FM_OK &&
							    (pll286 & FM6000_PLL_STATUS_LOCKED_ALL) ==
							    FM6000_PLL_STATUS_LOCKED_ALL)
								break;
							usleep(1000);
						}
						snprintf(spll286, sizeof spll286,
							"nosd-fm6000: install286: pre-ring PLL waited=%u pll=0x%08x [install286]",
							w286, pll286);
						kmsg(spll286);
					}

					(void)fm_wr(d, FM6000_SOFT_RESET, FM6000_SOFT_RESET_MSB);
					kmsg("nosd-fm6000: install286: JSS released [install286]");
				}
				bar0_mark(d, "pll");
				/* install304: the boot commands before the core fabric, as
				 * Table 4-1 orders them; releasing MSB first leaves an
				 * unconfigured fabric that hangs every BAR0 write. */
				{
					char b304[128];
					/* install324: cmd 1 + 2 back, under the PCIe-first order. */
					/* install340: fusebox repair descriptors. Log what the pulse
					 * left, then load the values captured from this unit under
					 * EOS (EdgeNOS fm6000_i2c_bringup.c), before bank repair. */
					{
						static const struct { uint32_t a; uint8_t v; } fb[] = {
							{0x1D000,0x76},{0x1D001,0xeb},{0x1D002,0x02},{0x1D003,0xb8},{0x1D004,0x0d},
							{0x1D005,0x54},{0x1D006,0x49},{0x1D007,0xba},{0x1D008,0x75},{0x1D009,0xc5},
							{0x1D00a,0x24},{0x1D00b,0xb5},{0x1D00c,0xf7},{0x1D00d,0xbf},{0x1D00f,0x88},
							{0x1D010,0xf7},{0x1D011,0x3f},{0x1D012,0xff},{0x1D013,0x61},{0x1D014,0xf7},
							{0x1D015,0xbf},{0x1D016,0x02},{0x1D017,0x80},{0x1D018,0xf7},{0x1D019,0xbf},
							{0x1D01a,0x2a},{0x1D01b,0x80},{0x1D01c,0x99},{0x1D01d,0x97},{0x1D01f,0x98},
						};
						char b340[200];
						uint32_t v[32], sum = 0;
						for (int k = 0; k < 32; k++)
							(void)fm_rd_hazardous(d, 0x1D000u + k, &v[k]);
						(void)fm_rd_hazardous(d, 0x1D08Bu, &sum);
						snprintf(b340, sizeof b340, "nosd-fm6000: install340: fusebox after pulse: %02x %02x %02x %02x %02x %02x %02x %02x .. [12]=%02x [1f]=%02x summary=0x%x",
							 v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[0x12], v[0x1f], sum);
						kmsg(b340);
						for (size_t k = 0; k < sizeof fb / sizeof fb[0]; k++)
							(void)fm_wr(d, fb[k].a, fb[k].v);
						(void)fm_rd_hazardous(d, 0x1D000u, &v[0]);
						(void)fm_rd_hazardous(d, 0x1D01Fu, &v[1]);
						snprintf(b340, sizeof b340, "nosd-fm6000: install340: fusebox loaded: [0]=0x%x [1f]=0x%x", v[0], v[1]);
						kmsg(b340);
					}
					/* install337: EOS order 2, 1, 3, all under SOFT_RESET 0x16. */
					(void)fm_wr(d, FM6000_SOFT_RESET, 0x16u);
					int c2 = fm_boot_command(d, 2u);
					/* install341: the BIST march EOS runs between cmd 2 and cmd 1
					 * (scan setup, march table, memory-controller config, poll
					 * BM_ENGINE_STATUS, normal-mode scan), then its PLL_CTRL tweak. */
					{
						struct timespec pace = { 0, 50000L };
						uint32_t bm = 0xffffffffu, ps = 0, dummy;
						int poll = 0;
						char b341[160];
						for (size_t k = 0; k < sizeof fm_eos_bist / sizeof fm_eos_bist[0]; k++) {
							(void)fm_wr(d, fm_eos_bist[k][0], fm_eos_bist[k][1]);
							nanosleep(&pace, NULL);
							if (k == 0)
								(void)fm_rd_hazardous(d, 0x01c03cu, &dummy);
							if (fm_eos_bist[k][0] == 0x01d60bu) {
								for (poll = 0; poll < 2000; poll++) {
									(void)fm_rd_hazardous(d, 0x01d08eu, &bm);
									if (bm == 0)
										break;
									nap_ms(1);
								}
							}
						}
						(void)fm_wr(d, 0x01c042u, 0x20841438u);
						(void)fm_wr(d, 0x01c043u, 0x00005560u);
						(void)fm_rd_hazardous(d, FM6000_PIN_STRAP, &ps);
						snprintf(b341, sizeof b341, "nosd-fm6000: install341: EOS BIST march BM_ENGINE_STATUS=0x%x after %d ms, ps=0x%x",
							 bm, poll, ps);
						kmsg(b341);
					}
					int c1 = fm_boot_command(d, 1u);
					int c3 = fm_boot_command(d, FM6000_BOOT_CMD_FREELISTS_ALL);
					/* install342: EOS's own sequence after cmd 3 -- SSCHED ring at
					 * SOFT_RESET 0x16, sweeper 0..0x8, tokens, MRL, then the
					 * release -- in place of our ring_init (whose freelist step
					 * master-resets the chip and wipes the BIST march). */
					for (size_t k = 0; k < sizeof fm_eos_ring / sizeof fm_eos_ring[0]; k++)
						(void)fm_wr(d, fm_eos_ring[k][0], fm_eos_ring[k][1]);
					g_eos_ring342 = 1;
					snprintf(b304, sizeof b304,
						 "nosd-fm6000: install304: boot cmds rv=%d,%d,%d; MSB released", c1, c2, c3);
					kmsg(b304);
					fc_mark(d, "304-bootcmds");
				bar0_mark(d, "bootcmds");
				}
				}	/* install343 */


				{
					struct fm_ssched_report srep286 = {0};
					int circ286 = 0;
					char sri286[128];
					int rv_ri286 = g_eos_ring342 ? 0 : FM_EOFFBUS;	/* install342: ring done by EOS sequence */

					for (int ring_try286 = 0;
					     ring_try286 < 5 &&
					     rv_ri286 < 0 && rv_ri286 != FM_ERR;
					     ring_try286++) {
						fm_clear_offbus(d);
						memset(&srep286, 0, sizeof srep286);
						circ286 = 0;
						rv_ri286 = fm_ssched_ring_init(d,
							FM_SSCHED_NEXT_CHAIN |
							FM_SSCHED_NO_SWEEPER |
							FM_SSCHED_NEXT_SKIP_PLL |
							FM_SSCHED_NO_RXMP_FILL |
							FM_SSCHED_EOS_SWEEPER,
							&circ286, &srep286);
						snprintf(sri286, sizeof sri286,
							"nosd-fm6000: install286: ring_init try=%d rv=%d circ=%d lf=0x%08x [install286]",
							ring_try286, rv_ri286, circ286,
							srep286.last_fatal);
						kmsg(sri286);
						if (rv_ri286 < 0)
							nap_ms(2000);
					}
				}
				g_install286_ran = 1;
				fc_mark(d, "286-ring_init");
				bar0_mark(d, "ring_init");

				/* install299: disarm the CM monitor at once. Armed over
				 * uninitialised monitor state it fatals continuously, and each
				 * fatal resets the PCIe core, so nothing PCIe can be repaired
				 * until it is off. */
				/* install335: EOS's cold-boot sweeper state, not "off": all
				 * five words 0 except CFG_4 bit 3 (0x8), then the MRL rate
				 * limiter, exactly where its boot puts them (after the ring,
				 * before SOFT_RESET release and the memory fills). */
				(void)fm_wr(d, FM6000_SWEEPER_CFG_4 - 4, 0u);
				(void)fm_wr(d, FM6000_SWEEPER_CFG_4 - 3, 0u);
				(void)fm_wr(d, FM6000_SWEEPER_CFG_4 - 2, 0u);
				(void)fm_wr(d, FM6000_SWEEPER_CFG_4 - 1, 0u);
				(void)fm_wr(d, FM6000_SWEEPER_CFG_4, 0x8u);
				(void)fm_wr(d, 0x028022u, 0x500u);
				(void)fm_wr(d, 0x028020u, 0x40000100u);
				nap_ms(300);
				fc_mark(d, "299-cfg4-off");
				bar0_mark(d, "cfg4-off");
				ring_mark(d, "301-before-serdes");
				kmsg("nosd-fm6000: install309: late SerDes re-init skipped");
				ring_mark(d, "301-after-serdes");
				nap_ms(1000);
				ring_mark(d, "301-after-serdes+1s");

				/* install297: PCIe repair after ring_init, as the replay does. */
				/* Rescan1 + BAR0 remap (endpoint reset cleared BAR0). */
				{
					int rfd286 = open("/sys/class/pci_bus/0000:02/rescan", O_WRONLY);
					if (rfd286 >= 0) {
						(void)write(rfd286, "1\n", 2);
						close(rfd286);
						kmsg("nosd-fm6000: install286: rescan1 done [install286]");
					} else {
						kmsg("nosd-fm6000: install286: WARNING rescan1 failed [install286]");
					}
					nap_ms(300);
					if (fm_attach_pcie(d) == FM_OK)
						kmsg("nosd-fm6000: install286: BAR0 remapped [install286]");
					else
						kmsg("nosd-fm6000: install286: WARNING BAR0 remap failed [install286]");
				}

				/* install302: no link-disable toggle here. The SerDes re-init
				 * above trained the link with PCI_DMA_CFG=0x35 already set, and
				 * toggling it afterwards leaves it down. */
				{
					int rv286_lnk2 = fm_wait_link_active(2000);
					char b286c[128];
					snprintf(b286c, sizeof b286c,
						"nosd-fm6000: install286: post-linktoggle DLLLA rv=%d [install286]",
						rv286_lnk2);
					kmsg(b286c);
				}

				/* Rescan2 + BAR0 remap2 + PCI_DMA_CFG=0x35 (mirrors install270c). */
				{
					int rfd286b = open("/sys/class/pci_bus/0000:02/rescan", O_WRONLY);
					if (rfd286b >= 0) {
						(void)write(rfd286b, "1\n", 2);
						close(rfd286b);
						kmsg("nosd-fm6000: install286: rescan2 done [install286]");
					} else {
						kmsg("nosd-fm6000: install286: WARNING rescan2 failed [install286]");
					}
					nap_ms(300);
					fm_detach_pcie(d);
					if (fm_attach_pcie(d) == FM_OK)
						kmsg("nosd-fm6000: install286: BAR0 remapped2 [install286]");
					else
						kmsg("nosd-fm6000: install286: WARNING BAR0 remap2 failed [install286]");
					(void)fm_wr(d, FM6000_PCI_DMA_CFG, 0x35u);
					kmsg("nosd-fm6000: install286: PCI_DMA_CFG=0x35 [install286]");
				}

				fm_clear_offbus(d);
				fc_mark(d, "297-pcie");

				/* install305: fresh link init now that the rescan has set
				 * BusMaster, so the endpoint advertises posted credits. */
				{
					char b305[96];
					int rfd305;
					kmsg("nosd-fm6000: install306: relink skipped");
					rfd305 = open("/sys/class/pci_bus/0000:02/rescan", O_WRONLY);
					if (rfd305 >= 0) {
						(void)write(rfd305, "1\n", 2);
						close(rfd305);
					}
					nap_ms(300);
					fm_detach_pcie(d);
					snprintf(b305, sizeof b305, "nosd-fm6000: install305: attach rv=%d", fm_attach_pcie(d));
					kmsg(b305);
					ring_mark(d, "305-relink");
					restore_bar_cmd();
				}

				/* install290: stop uncorrectable-SRAM errors resetting the chip.
				 * Each fatal re-arms the mask, so retry until fc holds still. */
				{
					int t290, held = 0;
					for (t290 = 0; t290 < 40 && held < 3; t290++) {
						uint32_t f0, f1;
						for (int k = 0; k < 4; k++)
							(void)fm_wr(d, FM6000_SRAM_UNCORRECTABLE_FATAL + k, 0u);
						f0 = fc_read_safe(d);
						nap_ms(100);
						f1 = fc_read_safe(d);
						held = (f0 == f1 && f0 != 0xFFFFFFFFu) ? held + 1 : 0;
					}
					fc_mark(d, held >= 3 ? "290-mask-held" : "290-mask-FAILED");
				}
				for (int i290 = 0; i290 < 4; i290++) {
					nap_ms(250);
					fc_mark(d, "290-idle");
				}

				{
					uint32_t s0 = fc_read_safe(d), s1, ps291 = 0;
					nap_ms(1000);
					s1 = fc_read_safe(d);
					(void)fm_rd_hazardous(d, FM6000_PIN_STRAP, &ps291);
					if (s0 != s1 || ps291 != FM6000_PIN_STRAP_VALUE) {
						/* Diagnostic: does disarming the CM monitor stop it? */
						fc_mark(d, "298-before-cfg4-off");
						(void)fm_wr(d, FM6000_SWEEPER_CFG_4, 0u);
						for (int i291 = 0; i291 < 8; i291++) {
							nap_ms(250);
							fc_mark(d, "298-cfg4-off");
						}
						kmsg("nosd-fm6000: install292: storm present");
					} else {
						kmsg("nosd-fm6000: install292: CHIP QUIET with ring circulating");
					}
				}

				bar0_mark(d, "pre-esched");
				/* install317: hardware-init the ESCHED memories first. */
				/* install319: graded test of the CFG_4 / ESCHED-clock hypothesis. */
				int esched319 = 0;
				{
					char b319[128];
					uint32_t f0, f1;
					int r;
					r = g_player343 ? 0 : crm_init_regions(d);	/* install343: fills done by player */
					snprintf(b319, sizeof b319, "nosd-fm6000: install320: CRM all-but-ESCHED rv=%d", r);
					kmsg(b319);
					bar0_mark(d, "crm-all");
					/* install323: clock on (storm starts), then hardware-init the
					 * ESCHED memories under that clock, then see if it stays quiet. */
					r = 0;	/* install325: ESCHED fill times out in every state tried (install317/323/324) */
					snprintf(b319, sizeof b319, "nosd-fm6000: install323: CRM ESCHED under CFG_4 rv=%d", r);
					kmsg(b319);
					bar0_mark(d, "crm-esched-clk");
					/* install352: with the EOS player, EOS's own sweeper and ESCHED
					 * writes (in player2) are the only ones -- ours conflicted. */
					if (!g_player343) {
					/* install335: EOS order -- SWEEPER 0,0,0,0x000c0000,0x2008,
					 * then the whole ESCHED set, then watch. */
					f0 = fc_read_safe(d);
					(void)fm_wr(d, FM6000_SWEEPER_CFG_4 - 4, 0u);
					(void)fm_wr(d, FM6000_SWEEPER_CFG_4 - 3, 0u);
					(void)fm_wr(d, FM6000_SWEEPER_CFG_4 - 2, 0u);
					(void)fm_wr(d, FM6000_SWEEPER_CFG_4 - 1, 0x000c0000u);
					(void)fm_wr(d, FM6000_SWEEPER_CFG_4, 0x2008u);
					nap_ms(1000);
					f1 = fc_read_safe(d);
					snprintf(b319, sizeof b319, "nosd-fm6000: install335: SWEEPER=..,0xc0000,0x2008 1s fc 0x%x->0x%x", f0, f1);
					kmsg(b319);
					fc_mark(d, "335-sweeper-2008");
					bar0_mark(d, "335-sweeper-2008");
					if (f1 != 0xFFFFFFFFu && ((f1 - f0) & 0xff) < 3) {
						fm_esched_post_pulse = 1;
						fm_esched_mark = NULL;
						r = fm_esched_set_cfg2(d, 0);
						f0 = fc_read_safe(d);
						snprintf(b319, sizeof b319, "nosd-fm6000: install335: ESCHED written rv=%d fc=0x%x", r, f0);
						kmsg(b319);
						bar0_mark(d, "335-esched");
						nap_ms(2000);
						f1 = fc_read_safe(d);
						snprintf(b319, sizeof b319, "nosd-fm6000: install335: 2s later fc 0x%x->0x%x", f0, f1);
						kmsg(b319);
						fc_mark(d, "335-after-2s");
						bar0_mark(d, "335-after-2s");
						if (f1 != 0xFFFFFFFFu && f1 == f0)
							kmsg("nosd-fm6000: install335: *** QUIET with ESCHED written ***");
					} else {
						(void)fm_wr(d, FM6000_SWEEPER_CFG_4 - 1, 0u);
						(void)fm_wr(d, FM6000_SWEEPER_CFG_4, 0x8u);
						nap_ms(300);
						kmsg("nosd-fm6000: install335: storm with 0x2008 -- back to 0x8, ESCHED skipped");
					}
					}	/* install352 */
					esched319 = 0;	/* already written above */
					bar0_mark(d, "cfg4-test");
				}
				fm_esched_mark = bar0_mark;
				/* esched_set_cfg2 all ports: ring circulating, no EPL lanes active. */
				{
					/* install318: ESCHED writes take the chip off the bus
					 * (install316); skipped to test DMA on a live chip. */
					int rv_cfg2_286 = 0;
					if (esched319)
						rv_cfg2_286 = fm_esched_set_cfg2(d, 0);
					else
						kmsg("nosd-fm6000: install318: ESCHED post-ring SKIPPED");
					char b286e[128];
					snprintf(b286e, sizeof b286e,
						"nosd-fm6000: install286: esched_set_cfg2(all) rv=%d [install286]",
						rv_cfg2_286);
					kmsg(b286e);
				}
				fc_mark(d, "286-esched_all");
	bar0_mark(d, "esched");

				/* install348 DIAGNOSTIC: EOS's pipeline configuration after its
				 * fills (trace lines 6146-661175, PCIe/DMA and SBus omitted), in
				 * place of our l2f/pipeline/FFU init, to learn whether frames flow. */
				if (g_player343) {
					char b348[160];
					size_t k = 0, nall = sizeof fm_eos_player2 / sizeof fm_eos_player2[0];
					size_t rlo[8] = { 0 }, rhi[8] = { nall };
					int nr = 1, ours350 = 0;
					/* install351: ranges "lo hi lo hi ... [ours]" from flash. */
					{
						FILE *rf = fopen("/mnt/flash/player2-range", "r");
						if (rf) {
							char tok[32];
							unsigned long v[16];
							int nv = 0;
							while (fscanf(rf, "%31s", tok) == 1) {
								if (strcmp(tok, "ours") == 0)
									ours350 = 1;
								else if (strcmp(tok, "late2000") == 0)
									g_late2000 = 1;
								else if (strcmp(tok, "p3") == 0)
									g_p3 = 1;
								else if (strcmp(tok, "epl") == 0)
									g_epl354 = 1;
								else if (strcmp(tok, "epl1416") == 0)
									g_epl354 = 2;	/* install355: only et1/et2's EPLs */
								else if (nv < 16)
									v[nv++] = strtoul(tok, NULL, 0);
							}
							fclose(rf);
							if (nv >= 2) {
								nr = 0;
								for (int i = 0; i + 1 < nv && nr < 8; i += 2)
									if (v[i] < v[i + 1] && v[i + 1] <= nall) {
										rlo[nr] = v[i];
										rhi[nr] = v[i + 1];
										nr++;
									}
							}
						}
					}
					int g_own = access("/mnt/flash/replay-full", F_OK) != 0;
					/* NOSaic's own L3AR, L2AR and FFU scenario stage are the
					 * default (pipeline suite: as the capture's but two cases,
					 * both by design -- pipeline.md). /mnt/flash/pipeline-capture
					 * puts the capture's back, for an A/B boot. */
					fm_pipeline_nosaic = g_own && access("/mnt/flash/pipeline-capture", F_OK) != 0;
					kmsg(fm_pipeline_nosaic ?
					     "nosd-fm6000: pipeline: NOSaic's own L3AR, L2AR and FFU scenarios" :
					     "nosd-fm6000: pipeline: the capture's L3AR, L2AR and FFU (/mnt/flash/pipeline-capture or replay-full)");
					size_t own_skipped = 0;

					for (int r = 0; r < nr; r++) {
						snprintf(b348, sizeof b348, "nosd-fm6000: install351: player2 range [%zu,%zu)", rlo[r], rhi[r]);
						kmsg(b348);
						for (k = rlo[r]; k < rhi[r]; k++) {
							const uint32_t *e = fm_eos_player2[k];
							if (e[0] == 0 && !(g_own && fm_replay_owned(e[1])))
								(void)fm_wr(d, e[1], e[2]);
							else if (e[0] == 0)
								own_skipped++;
							if ((k & 1023) == 1023) {
								uint32_t ps = 0;
								(void)fm_rd_hazardous(d, FM6000_PIN_STRAP, &ps);
								if (ps != 0x208u) {
									snprintf(b348, sizeof b348, "nosd-fm6000: install348: CHIP DEAD by entry %zu (0x%06x)", k, e[1]);
									kmsg(b348);
									break;
								}
							}
						}
					}
					/* player3 is not played: what the ownership table still let
					 * through of it was EOS's run-time state -- semaphores, its
					 * own VLANs' tagging, lock entries, slow-port flags,
					 * interrupt masks, MSB_CFG (cold-trial nop3, install417/418) */
					if (g_p3)
						kmsg("nosd-fm6000: player3 not played (p3 ignored)");
					if (0) {
						size_t n3 = sizeof fm_eos_player3 / sizeof fm_eos_player3[0], j;
						for (j = 0; j < n3; j++) {
							const uint32_t *e = fm_eos_player3[j];
							if (e[0] == 0 && !(g_own && fm_replay_owned(e[1])))
								(void)fm_wr(d, e[1], e[2]);
							else if (e[0] == 0)
								own_skipped++;
							if ((j & 4095) == 4095) {
								uint32_t ps = 0;
								(void)fm_rd_hazardous(d, FM6000_PIN_STRAP, &ps);
								if (ps != 0x208u) {
									snprintf(b348, sizeof b348, "nosd-fm6000: install353: CHIP DEAD in player3 by entry %zu (0x%06x)", j, e[1]);
									kmsg(b348);
									break;
								}
							}
						}
						snprintf(b348, sizeof b348, "nosd-fm6000: install353: player3 done %zu/%zu entries fc=0x%x", j, n3, fc_read_safe(d));
						kmsg(b348);
					}
					if (g_epl354) {
						size_t ne = sizeof fm_eos_epl / sizeof fm_eos_epl[0], j;
						uint32_t ps = 0;
						size_t done = 0;
						for (j = 0; j < ne; j++) {
							uint32_t a = fm_eos_epl[j][0];
							unsigned epl = (a - 0xe0000u) / 0x400u;
							if (g_epl354 == 2 && epl != 14 && epl != 16)
								continue;
							(void)fm_wr(d, a, fm_eos_epl[j][1]);
							done++;
						}
						ne = done;
						(void)fm_rd_hazardous(d, FM6000_PIN_STRAP, &ps);
						snprintf(b348, sizeof b348, "nosd-fm6000: install354: EOS EPL writes %zu done ps=0x%x", ne, ps);
						kmsg(b348);
					}
					/*
					 * The blocks NOSaic generates itself (replay.c): the
					 * playback skipped them, and our code writes them now,
					 * after it. /mnt/flash/replay-full puts the capture back
					 * in charge of them, for an A/B comparison.
					 */
					if (g_own) {
						unsigned gw = 0;
						int grv = fm_replay_generate(d, &gw);

						snprintf(b348, sizeof b348,
							 "nosd-fm6000: replay: %u blocks generated by NOSaic (%u words, %s), %zu captured writes skipped",
							 fm_replay_nowned(), gw, grv == FM_OK ? "ok" : "FAILED", own_skipped);
						kmsg(b348);
					} else {
						kmsg("nosd-fm6000: replay: /mnt/flash/replay-full -- the capture configures every block");
					}
					snprintf(b348, sizeof b348, "nosd-fm6000: install348: EOS pipeline player done %zu entries fc=0x%x", k, fc_read_safe(d));
					kmsg(b348);
					g_player348 = !ours350;
					snprintf(b348, sizeof b348, "nosd-fm6000: install350: our l2f/pipeline/FFU %s", ours350 ? "RUN" : "skipped");
					kmsg(b348);
				}
				bar0_mark(d, "348-player2");
				/* Chip SRAM wiped by SCD-pulse watchdog resets: re-init pipeline + L2F. */
				if (!g_player348) {
					int rv_l2f286;
					char b286f[128];
					rv_l2f286 = fm_l2f_init(d);
					snprintf(b286f, sizeof b286f,
						"nosd-fm6000: install286: l2f_init rv=%d [install286]",
						rv_l2f286);
					kmsg(b286f);
				}
				fc_mark(d, "286-l2f");
	bar0_mark(d, "l2f");

				if (!g_player348)
					pipeline_init(d);
				kmsg("nosd-fm6000: install286: pipeline_init done [install286]");
				fc_mark(d, "286-pipeline");
	bar0_mark(d, "pipeline");
				for (int i287 = 0; i287 < 4; i287++) {
					nap_ms(500);
					fc_mark(d, "286-idle");
				}
			}
		}
	}

	/*
	 * install259: link-disable pulse + sysfs rescan to fix PD-credit=0 and
	 * IntDis=0 caused by the ESCHED CFG_1 HARD FATAL in esched_set_cfg2.
	 *
	 * Root cause: the CFG_1 writes in fm_esched_set_cfg2 trigger a HARD FATAL
	 * (confirmed by the FATAL_COUNT stability poll in esched.c:252).  The FATAL
	 * resets the FM6000's PCIe endpoint:
	 *   - PCI_DMA_CFG=0  → DL_Init advertises 0 PD credits → RS780 cannot
	 *     forward BAR0 Memory Write TLPs → DMA rings never programmed
	 *   - Command=0  → IntDis=0 → FM6000 may assert INTA# → kernel IRQ fires
	 *     during the 100ms usleep in program_rings → kernel IRQ handler grabs
	 *     logbuf_lock + stalls on ECAM read with SERR# disabled (no CTO error
	 *     completion on AMD RS780) → system-wide freeze at DMA init [117.4s]
	 *   - BAR0 config register=0  → FM6000 no longer claims 0xe2000000
	 *
	 * Fix:
	 *   1. Write PCI_DMA_CFG=0x35 via LBUS (link-disable does not reset it).
	 *   2. Link-disable pulse: Root Port disables link then re-enables.
	 *      DL_Init fires with PCI_DMA_CFG=0x35 → nonzero PD credits.
	 *   3. Sysfs rescan bus=2: kernel re-enumerates FM6000 and writes
	 *      BAR0=0xe2000000 + Command=0x0406 (IntDis=1, MemSp=1) via ECAM.
	 *      SERR# disabled (install254); FM6000 is responding → no ECAM stall.
	 *   4. fm_attach_pcie: remap d->pcie_regs to restored BAR0.
	 * [install259, 2026-11-20]
	 */
	if (g_install286_ran) {
		kmsg("nosd-fm6000: install302: install259 skipped (link trained by SerDes re-init)");
	} else {
		int rv259_link;
		char b259[128];
		int rfd259;

		/* Step 1: write PCI_DMA_CFG=0x35 via LBUS before link re-enables.
		 * DL_Init picks up this value at link-up time; link-disable does not
		 * reset internal FM6000 registers (only a HARD FATAL does). */
		fm_wr(d, FM6000_PCI_DMA_CFG, 0x35u);
		kmsg("nosd-fm6000: install259: PCI_DMA_CFG=0x35 written via LBUS [install259]");

		/* Step 2: link-disable pulse → new DL_Init with PCI_DMA_CFG=0x35.
		 * Uses CF8 portio on bus=0 (Root Port LNKCTL); never stalls. */
		(void)fm_upstream_link_disable(1);
		kmsg("nosd-fm6000: install259: link_disable(1) [install259]");
		usleep(150000);  /* 150ms hold */
		(void)fm_upstream_link_disable(0);
		kmsg("nosd-fm6000: install259: link_disable(0) released [install259]");

		rv259_link = fm_wait_link_active(10000);
		snprintf(b259, sizeof b259,
			 "nosd-fm6000: install259: DLLLA rv=%d [install259]",
			 rv259_link);
		kmsg(b259);

		/* Step 3: sysfs rescan restores BAR0=0xe2000000 + Command=0x0406
		 * (IntDis=1, MemSp=1, BusMaster=1).  SERR# disabled (install254);
		 * FM6000 is responding → Config TLPs complete normally → no stall. */
		rfd259 = open("/sys/class/pci_bus/0000:02/rescan", O_WRONLY);
		if (rfd259 >= 0) {
			(void)write(rfd259, "1\n", 2);
			close(rfd259);
			kmsg("nosd-fm6000: install259: bus=2 rescan done [install259]");
		} else {
			kmsg("nosd-fm6000: install259: WARNING bus=2 rescan open failed [install259]");
		}
		nap_ms(300); /* let fm6000_kdrv probe() settle */

		/* Step 4: remap d->pcie_regs to restored BAR0. */
		fm_detach_pcie(d);
		if (fm_attach_pcie(d) == FM_OK) {
			char b259r[128];
			snprintf(b259r, sizeof b259r,
				 "nosd-fm6000: install259: BAR0 remapped"
				 " regs=%p phys=0x%016lx [install259]",
				 (void *)d->pcie_regs, d->pcie_bar_phys);
			kmsg(b259r);
		} else {
			kmsg("nosd-fm6000: install259: WARNING BAR0 remap failed [install259]");
		}
	}
	fc_mark(d, "259");
	bar0_mark(d, "259");

	/*
	 * install221: d->pcie_regs validity check before DMA init.
	 *
	 * install259 (above) restored BAR0=0xe2000000 + Command=0x0406 via a
	 * link-disable pulse + sysfs rescan, so pcie_regs is valid here.
	 * The original install221 comment noted "nothing between install184 and
	 * install209 touches it", but the ESCHED CFG_1 HARD FATAL (install258 path)
	 * clears Command and BAR0 AFTER install254 (SERR# disable).  install259
	 * restores both via ECAM (safe with SERR# disabled when FM6000 is up).
	 * [install221, 2026-11-09; updated install259, 2026-11-20]
	 */
	{
		char buf221[256];
		snprintf(buf221, sizeof buf221,
			 "nosd-fm6000: install221: pre-DMA pcie_regs=%p"
			 " bar_phys=0x%016lx (BAR0+Cmd set by install184/192) [install221]",
			 (void *)d->pcie_regs, d->pcie_bar_phys);
		kmsg(buf221);

		if (d->pcie_regs == NULL) {
			int rv_a = fm_attach_pcie(d);
			char buf_a[128];
			snprintf(buf_a, sizeof buf_a,
				 "nosd-fm6000: install221: NULL-regs fallback"
				 " attach rv=%d [install221]",
				 rv_a);
			kmsg(buf_a);
			if (d->pcie_regs == NULL) {
				kmsg("nosd-fm6000: install221: FATAL pcie_regs NULL");
				return -1;
			}
		}
	}

	/* Re-run FFU just before DMA init.  RESET_N (triggered by any chip
	 * self-reset during the FATAL_COUNT stability wait above) wipes FFU SRAM.
	 * pipeline_init() runs earlier (before the stability wait) and is itself
	 * subject to those self-resets.  Running FFU here, after the chip has
	 * been declared stable, ensures the forwarding rules survive into the
	 * DMA-active window without being wiped by a subsequent self-reset. */
	if (!g_player348) {
		int rv_ffu = fm_ffu_init(d);
		if (rv_ffu != FM_OK) {
			char buf_ffu[128];
			snprintf(buf_ffu, sizeof buf_ffu,
				 "nosd-fm6000: pre-DMA FFU re-init failed rv=%d", rv_ffu);
			kmsg(buf_ffu);
		}
	}
	fc_mark(d, "pre-DMA");
	bar0_mark(d, "pre-DMA");
	if (d->pcie_regs) {
		char b306[128];
		wd_arm();
		kmsg("nosd-fm6000: install306: BAR0 READ probe of DMA_STATUS next");
		uint32_t v306 = d->pcie_regs[FM6000_DMA_STATUS / 4];
		snprintf(b306, sizeof b306, "nosd-fm6000: install306: BAR0 DMA_STATUS=0x%08x DMA_CFG=0x%08x",
			 v306, d->pcie_regs[FM6000_DMA_CFG / 4]);
		kmsg(b306);
	}
	kmsg("nosd-fm6000: DMA init start");
	if (fm_dma_init(&g_fwd.dma, d) < 0) {
		wd_disarm();
		return -1;
	}
	wd_disarm();
	bar0_mark(d, "post-DMA-init");
	kmsg("nosd-fm6000: DMA init done");
	if (g_late2000) {
		/* install352: EOS's final sweeper state, after DMA is up (before
		 * it, the first TX drops the PCIe link). */
		wd_arm();
		(void)fm_wr(d, FM6000_SWEEPER_CFG_4, 0x2000u);
		nap_ms(500);
		fc_mark(d, "352-late2000");
		bar0_mark(d, "352-late2000");
	}
	for (int i287 = 0; i287 < 4; i287++) {
		fc_mark(d, "post-DMA");
		nap_ms(100);
	}
	fm_pcie_smi_global_restore();
	/* install166: restore Root Error Command now that DMA is up and the
	 * FM6000 link is stable (no more training bounces expected). */
	fm_pcie_restore_root_aer_cmd();
	kmsg("nosd-fm6000: DMA: aer-cmd restored [install166]");
	/* install265: do NOT re-enable SERR# after DMA init.
	 *
	 * install262/263: re-enabling SERR# (fm_pcie_serr_reenable, CF8/CFC
	 * write) triggered NMI → BIOS SMM → platform reset → FM6000 PCIe
	 * permanently lost (BAR0 dead at [162s], link never recovered).
	 * The FATAL always happened ~200ms after the SERR# CF8 write.
	 *
	 * install264: added fm_pcie_clear_root_aer_errors() before the SERR#
	 * re-enable, but the CF8 write in fm_pcie_serr_reenable() then blocked
	 * in BIOS SMM forever (no message after AER clear, no forwarding thread).
	 * Conclusion: any CF8-based SERR# enable at this point is unsafe.
	 *
	 * SERR# is not required for forwarding: FATALs are detected via
	 * FATAL_COUNT polling (fc_read_safe / fm_rd_hazardous).  Leave SERR#
	 * in the state install254 set it to (disabled) for the life of the
	 * forwarding session. */
	kmsg("nosd-fm6000: DMA: SERR# re-enable SKIPPED (install265 — CF8 unsafe here)");

	/*
	 * et1 = front-panel port 1, alta 40.
	 *   glort=1:       ingress SGLORT assigned by parser (fm6000_glort_of(40)=1)
	 *   tx_dglort=1:   GLORT_TABLE[1]=0x0036ffc9 → et1; direct SRAM lookup,
	 *                  bypasses GLORT_CAM.  Previous value 0x03ef required the
	 *                  GLORT_CAM, which maps via a content-addressed search that
	 *                  produced no confirmed egress frames (install64).
	 */
	/* The SVI slots start empty -- fd 0 is stdin, not "no tap". */
	for (i = FWD_NPORTS; i < FWD_MAXPORTS; i++)
		g_fwd.ports[i].tap_fd = -1;

	snprintf(g_fwd.ports[0].name, sizeof g_fwd.ports[0].name, "et1");
	g_fwd.ports[0].fp       = 1;
	g_fwd.ports[0].glort    = 1;
	g_fwd.ports[0].tx_dglort = 1;
	/* install367: et1's routed VLAN in the EOS tables is 1006 (VLAN 1006 =
	 * {CPU, port 40}); frames from the CPU must carry it in the F64 tag. */
	g_fwd.ports[0].tx_vlan  = 0x3ee;
	g_fwd.ports[0].tap_fd   = fm_tap_create("et1");

	/*
	 * et2 = front-panel port 2, alta 20.
	 *   glort=2:       ingress SGLORT (fm6000_glort_of(20)=2)
	 *   tx_dglort=3:   GLORT_TABLE[3]=0x0035ffca → et2.  EOS places et2 at
	 *                  GLORT_TABLE index 3, not 2 (index 2 is absent from the
	 *                  captured snapshot).
	 */
	snprintf(g_fwd.ports[1].name, sizeof g_fwd.ports[1].name, "et2");
	g_fwd.ports[1].fp       = 2;
	g_fwd.ports[1].glort    = 2;
	g_fwd.ports[1].tx_dglort = 2;	/* install367: GLORT_RAM[0] base 1 -> dmask[glort+1]; dmask[3] = port 20 */
	g_fwd.ports[1].tx_vlan  = 0x3ef;	/* install367: et2 routed VLAN */
	g_fwd.ports[1].tap_fd   = fm_tap_create("et2");

	/*
	 * install369: program both ports as routed ports. For et1 this writes
	 * exactly what the forwarding chip already holds; et2 had no VLAN of
	 * its own and received nothing until these were written by hand.
	 * VLAN 1006/1007 and GLORT = front-panel number are this board's
	 * convention, kept so et1's existing entries stay valid.
	 */
	{
		static const struct fm_routed_port rps[FWD_NPORTS] = {
			{ 40, 1, 0x3ee },	/* et1 */
			{ 20, 2, 0x3ef },	/* et2 */
		};
		uint8_t mac[6];
		char b[160];
		int rv0, rv1, rvm;

		pthread_mutex_lock(&fm_cfg_lock);
		rv0 = fm_routed_port(d, &rps[0]);
		rv1 = fm_routed_port(d, &rps[1]);
		rvm = fm_router_mac(d, mac);
		pthread_mutex_unlock(&fm_cfg_lock);
		snprintf(b, sizeof b, "nosd-fm6000: install369: routed ports et1 %s, et2 %s",
			 rv0 == FM_OK ? "ok" : "FAILED", rv1 == FM_OK ? "ok" : "FAILED");
		kmsg(b);

		/*
		 * The CPU interfaces take the router MAC the chip's DMAC CAM
		 * accepts; any other MAC and unicast to them never reaches the
		 * CPU. Read from the chip, so it is right for whatever that CAM
		 * was programmed with rather than for one chassis.
		 */
		if (rvm == FM_OK) {
			for (i = 0; i < FWD_NPORTS; i++)
				if (g_fwd.ports[i].tap_fd >= 0 &&
				    fm_tap_set_mac(g_fwd.ports[i].name, mac) != 0)
					rvm = FM_ERR;
		}
		snprintf(b, sizeof b,
			 "nosd-fm6000: install369: router MAC %02x:%02x:%02x:%02x:%02x:%02x on et1/et2 %s",
			 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
			 rvm == FM_OK ? "ok" : "FAILED");
		kmsg(b);
		if (rvm == FM_OK) {
			memcpy(g_router_mac, mac, 6);
			g_have_router_mac = 1;
		}

		/* User VLANs and SVIs: the routed ports are routed until they
		 * join one. */
		fm_vlan_routed(1, rps[0].vlan);
		fm_vlan_routed(2, rps[1].vlan);
		fm_vlan_svi_hook = svi_hook;
		fm_vlan_switched_hook = switched_hook;
		fm_vlan_start(d);
	}

	for (i = 0; i < FWD_NPORTS; i++) {
		if (g_fwd.ports[i].tap_fd < 0)
			fprintf(stderr,
				"nosd-fm6000: WARNING: TAP %s failed to create\n",
				g_fwd.ports[i].name);
	}

	if (pthread_create(&tid, NULL, fwd_thread, &g_fwd) != 0) {
		fprintf(stderr, "nosd-fm6000: could not start forwarding thread\n");
		return -1;
	}
	pthread_detach(tid);
	fprintf(stderr, "nosd-fm6000: packet forwarding active (et1/et2)\n");
	kmsg("nosd-fm6000: forwarding thread started (et1/et2)");
	g_wd_fwd_hb = 90;
	wd_arm();
	return 0;
}

static void banner(const struct fm6000 *d)
{
	if (d->xport == FM_XPORT_LBUS)
		printf("nosd-fm6000: Intel FM6000 via SCD %s BAR1, %zu MB window\n",
		       d->slot, d->bar_bytes >> 20);
	else
		printf("nosd-fm6000: Intel FM6000 at %s, BAR0 %zu MB\n",
		       d->slot, d->bar_bytes >> 20);
	printf("nosd-fm6000: forwarding via DMA punt/inject; TAPs et1/et2\n");
	fflush(stdout);
}

static void usage(void)
{
	fprintf(stderr,
"usage: nosd-fm6000 [--slot ADDR] [--scd ADDR] [--socket PATH] [--no-boot]\n"
"\n"
"  --slot A  the FM6000's PCI address. Default: search for 8086:155b.\n"
"  --scd A   the SCD's PCI address, for the local-bus window. Default:\n"
"            search for 3475:0001. The chip is reached over the SCD when it\n"
"            is not on the PCI bus, which on a cold 7150S is always.\n"
"  --wait N  seconds to wait for the chip before failing (default %d).\n"
"            0 fails immediately. The wait exists because the SCD holds the\n"
"            ASIC in reset until the platform HAL releases it, so \"not there\n"
"            yet\" is a normal transient rather than a fault.\n"
"  --no-boot do NOT run the documented cold-boot sequence at start-up.\n"
"            The sequence runs by default, because on a cold board nothing\n"
"            else runs it and an image that boots to a prompt with a dead\n"
"            ASIC is not a shippable image. It is skipped automatically on a\n"
"            chip that has already been booted, so restarting this daemon\n"
"            does not disturb a running dataplane. Use this to hold a chip\n"
"            in its cold state for debugging.\n",
		FM_DEFAULT_WAIT_SECS);
}

/*
 * Cold-boot trials: /mnt/flash/cold-trial holds tokens naming a part of the
 * captured cold boot to replace with NOSaic's own (or drop). It is read and
 * DELETED before the chip is touched, so a trial that hangs the box costs one
 * power cycle: the next boot is the normal one.
 *	owntail	after the ring (player entries 3017..3026): SWEEPER_CFG with
 *		only SchedPeriod set (8), the ring's replace tokens cleared,
 *		SOFT_RESET released -- FC_MRL left as the chip resets it --
 *		and CM_PAUSE_CFG (4188..4193) not written: pause cannot fire
 *		with the RXMP pause watermarks at "never" (sram.c)
 * (nosbus, ownfill, ownring, ownboot, nop3 and nop2t passed and
 * are the defaults -- below, and replay.c / glob_own.c for nop2t)
 */

static void cold_trial_load(void)
{
	FILE *f = fopen("/mnt/flash/cold-trial", "r");
	char tok[32], b[160];

	if (f == NULL)
		return;
	while (fscanf(f, "%31s", tok) == 1)
		if (strcmp(tok, "owntail") == 0)
			g_cold_trial |= COLD_OWNTAIL;
		else
			fprintf(stderr, "nosd-fm6000: cold-trial: unknown token %s\n", tok);
	fclose(f);
	(void)unlink("/mnt/flash/cold-trial");
	sync();
	snprintf(b, sizeof b, "nosd-fm6000: cold-trial: 0x%x (flag file consumed)", g_cold_trial);
	kmsg(b);
}

int main(int argc, char **argv)
{
	struct fm6000 dev;
	const char *slot = NULL, *sockpath = NULL;
	int no_boot = 0, i, reported_offbus = 0, waited = 0;
	const char *scd_slot = NULL;
	int wait_secs = FM_DEFAULT_WAIT_SECS;

	cold_trial_load();
	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--slot") == 0 && i + 1 < argc)
			slot = argv[++i];
		else if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc)
			sockpath = argv[++i];
		else if (strcmp(argv[i], "--no-boot") == 0)
			no_boot = 1;
		else if (strcmp(argv[i], "--scd") == 0 && i + 1 < argc)
			scd_slot = argv[++i];
		else if (strcmp(argv[i], "--wait") == 0 && i + 1 < argc)
			wait_secs = atoi(argv[++i]);
		else {
			usage();
			return 2;
		}
	}

	/*
	 * Wait for the chip, up to a bound, and then give up.
	 *
	 * Both halves of that matter and they pull in opposite directions.
	 *
	 * GIVING UP IS REQUIRED. A datapath that cannot find its chip is exactly
	 * the condition A/B trial-confirm exists to catch: the supervisor sees
	 * nosd fail, the trial boot does not confirm itself healthy, and the
	 * switch rolls back to the slot that worked. A daemon that stayed up
	 * reporting "no chip" would defeat that by looking alive, and a bad
	 * image would be committed.
	 *
	 * WAITING IS ALSO REQUIRED, and this board is why. The FM6000 is held in
	 * reset by the SCD from power-on and does not appear on the PCI bus until
	 * the platform HAL releases it -- so "no chip yet" is a normal transient
	 * at start-up, not a fault, and a daemon that exits on the first look is
	 * racing something that is doing its job.
	 *
	 * Exiting instantly did both wrong at once. Measured on the switch: with
	 * the chip held in reset, `restart: always` respawned this several times
	 * a second, which printed a line each time and made the console unusable
	 * for the very debugging the restarts were evidence for. The exit was
	 * right and the cadence was not.
	 *
	 * So the wait is what bounds the restart rate, rather than a sleep bolted
	 * on before exit: while the chip is legitimately on its way this is not a
	 * failure at all, and once the deadline passes it is one.
	 */
	if (wait_secs > 0)
		fprintf(stderr, "nosd-fm6000: looking for the chip, up to %ds\n",
			wait_secs);
	while (fm_open_auto(&dev, slot, scd_slot) != FM_OK) {
		if (waited >= wait_secs) {
			fprintf(stderr,
"nosd-fm6000: could not reach the chip after %ds, either way.\n"
"nosd-fm6000: no 8086:155b on the PCI bus -- which on a 7150S is normal,\n"
"nosd-fm6000: the FM6000 does not enumerate until it has been configured --\n"
"nosd-fm6000: and no SCD (3475:0001) whose BAR1 would give us the local bus.\n"
"nosd-fm6000: Without one of those two there is no way to address the chip.\n",
				waited);
			return 1;
		}
		nap_ms(1000);
		waited++;
	}
	if (waited > 0)
		fprintf(stderr, "nosd-fm6000: chip appeared after %ds\n", waited);
	if (dev.xport == FM_XPORT_LBUS)
		fprintf(stderr, "nosd-fm6000: reaching the chip over the SCD's "
				"local bus at %s\n", dev.slot);
	banner(&dev);

	/*
	 * Bring the chip up, unless it is already up or we were told not to.
	 *
	 * ⚠ THIS IS THE DEFAULT, AND IT HAS TO BE. On a cold board nothing else
	 * runs Table 4-1: the platform HAL releases the reset and stops there,
	 * because what to do with a released chip is the datapath's business. A
	 * daemon that waited to be asked would ship an image that boots to a
	 * prompt with a dead ASIC and no indication why.
	 *
	 * ⚠ AND IT HAS TO BE CONDITIONAL. `restart: always` means this runs
	 * again every time nosd is restarted, and putting a forwarding chip back
	 * through the sequence would drop the dataplane on what should be a
	 * no-op. fm_boot_already_done() tests the end state rather than
	 * remembering anything, so it is still right after a crash, and right
	 * for a chip somebody else booted.
	 */
	if (!no_boot) {
		int done = fm_boot_already_done(&dev);

		if (done < 0) {
			fprintf(stderr, "nosd-fm6000: cannot read the chip to find "
					"out whether it has been booted; not writing to it\n");
			fm_close(&dev);
			return 1;
		}
		if (done == 1) {
			fprintf(stderr, "nosd-fm6000: the chip is already booted; "
					"leaving it alone\n");
			fm_boot_mark_done(&dev);
			/* Attach PCIe BAR0 for DMA (normally done inside
			 * fm_boot_cold step 9; must be explicit on warm restart). */
			if (fm_attach_pcie(&dev) != FM_OK)
				fprintf(stderr, "nosd-fm6000: PCIe attach failed on warm restart\n");
		} else {
			struct fm_boot_report rep;
			int rv;

			fprintf(stderr, "nosd-fm6000: cold chip -- running the "
					"documented boot sequence\n");
			rv = fm_boot_cold(&dev, &rep);
			fm_boot_report_print(&rep);
			if (rv == FM_EOFFBUS) {
				fprintf(stderr, "nosd-fm6000: the chip left the bus "
						"during boot. Not continuing.\n");
				fm_close(&dev);
				return 1;
			}
			if (rv != FM_OK) {
				fprintf(stderr, "nosd-fm6000: the boot sequence did not "
						"complete. Not continuing.\n");
				fm_close(&dev);
				return 1;
			}
		}
		/* Checkpoint: PLL state immediately after boot_cold / mark_done */
		{
			uint32_t pst=0, pc0=0, sr=0;
			char cb[128];
			fm_rd(&dev, FM6000_PLL_STATUS, &pst);
			fm_rd(&dev, FM6000_PLL_CTRL_0, &pc0);
			fm_rd(&dev, FM6000_SOFT_RESET, &sr);
			snprintf(cb, sizeof(cb),
				"nosd-fm6000: post_boot: pll_status=0x%x pll_ctrl_0=0x%x "
				"soft_reset=0x%x fatal=%u",
				pst, pc0, sr, fm_fatal_count(&dev));
			kmsg(cb);
		}
		/*
		 * Remove FM6000 from PCIe bus before fm_spico_load causes chip resets.
		 *
		 * boot.c step 9 already re-enumerated 0000:02:00.0 (via PCIe rescan
		 * at ~t+47s); pciehp is again monitoring the slot.  fm_spico_load
		 * causes ~39 chip self-resets, each a PCIe link bounce.  pciehp fires
		 * Config Space accesses (pci_restore_state) for each link-up.  On AMD
		 * RS780, a Config TLP with no Completion stalls the CF8/CFC loop
		 * forever.  Removing the device while the chip is on-bus (pll_status=
		 * 0xf, post fm_boot_cold) stops pciehp from monitoring the slot during
		 * fm_spico_load and the subsequent pipeline_init resets.
		 *
		 * The device is re-enumerated in start_forwarding() via an explicit
		 * rescan after SerDes link training completes (when Config Space works).
		 * [2026-10-25, install82]
		 */
		{
			int rfd = open("/sys/bus/pci/devices/0000:02:00.0/remove",
				       O_WRONLY);
			if (rfd >= 0) {
				(void)write(rfd, "1\n", 2);
				close(rfd);
				kmsg("nosd-fm6000: pre_spico: FM6000 removed from PCIe bus");
			} else {
				kmsg("nosd-fm6000: pre_spico: WARNING: could not open remove path");
			}
		}
		/*
		 * Load SPICO firmware after ring is confirmed circulating.
		 *
		 * fm_spico_load reads the 6000-word firmware from the EOS SWI
		 * (~2 s) and downloads it via SBus, causing ~39 chip self-resets.
		 * It calls fm_sbus_start() internally to recover SBUS_CFG after
		 * those resets.  Without SPICO running, the SerDes PLL does not
		 * lock (measured: 9 installs, step 6 FM_ETIMEOUT every time).
		 *
		 * ⚠ The ssched.c note "fibre ports work with zero Intel code"
		 * was inferred from EdgeNOS analysis, not from hardware measurement
		 * on this specific boot sequence.  It has not proven correct here.
		 */
		{
			int srv;
			kmsg("nosd-fm6000: fm_spico_load starting");
			srv = fm_spico_load(&dev);
			{
				char buf[64];
				snprintf(buf, sizeof(buf),
					"nosd-fm6000: fm_spico_load rv=%d", srv);
				kmsg(buf);
			}
		}
		/* Checkpoint: PLL state after SPICO load */
		{
			uint32_t pst=0, pc0=0;
			char cb[96];
			fm_rd(&dev, FM6000_PLL_STATUS, &pst);
			fm_rd(&dev, FM6000_PLL_CTRL_0, &pc0);
			snprintf(cb, sizeof(cb),
				"nosd-fm6000: post_spico: pll_status=0x%x pll_ctrl_0=0x%x "
				"fatal=%u",
				pst, pc0, fm_fatal_count(&dev));
			kmsg(cb);
		}
		pipeline_init(&dev);
		/* Checkpoint: PLL state after pipeline init.
		 * Also read PIN_STRAP (watchdog block, accessible without EPL clock) as
		 * a LBUS canary: 0x208 = LBUS works (reads are reliable); 0x0 = chip is
		 * off the local bus (all register reads return 0). */
		{
			uint32_t pst=0, pc0=0, ps=0;
			char cb[160];
			fm_rd(&dev, FM6000_PLL_STATUS, &pst);
			fm_rd(&dev, FM6000_PLL_CTRL_0, &pc0);
			fm_rd(&dev, FM6000_PIN_STRAP, &ps);
			snprintf(cb, sizeof(cb),
				"nosd-fm6000: post_pipeline: pll_status=0x%x pll_ctrl_0=0x%x "
				"pin_strap=0x%x(want=0x208) fatal=%u",
				pst, pc0, ps, fm_fatal_count(&dev));
			kmsg(cb);
		}

		bring_up_ports(&dev);
		{
			int rv;
			/*
			 * Pre-fill L2F SRAM block at 0x14080 before fm_l2f_init.
			 *
			 * fm_l2f_init writes to two disjoint ranges in 0x14xxx:
			 *   0x14000–0x1404b  (76 words) — covered by the LBS pre-fill above
			 *   0x14080–0x1408b  (12 words) — NOT covered; ECC uninitialized
			 *
			 * An fm_wr to ECC-uninit SRAM triggers an RMW fault → soft chip
			 * reset → PCIe link drop during init.  The LBS pre-fill happens
			 * long before bring_up_ports; SPICO may have issued more resets
			 * since then, so ECC at 0x14080 may be corrupted again.  Fill it
			 * here, immediately before the writes that land there.
			 */
			(void)fm_mem_fill(&dev, 0x014080u, 12u, 0u);
			kmsg("nosd-fm6000: L2F pre-fill 0x14080 done");
			kmsg("nosd-fm6000: L2F init start");
			rv = fm_l2f_init(&dev);
			if (rv != FM_OK)
				fprintf(stderr, "nosd-fm6000: L2F init failed (%d)\n", rv);
			else
				fprintf(stderr, "nosd-fm6000: L2F: ok\n");
			kmsg("nosd-fm6000: L2F init done");
		}
		start_forwarding(&dev);
	}

	if (fm_sock_start(&dev, sockpath) != 0)
		fprintf(stderr, "nosd-fm6000: could not serve %s -- carrying on "
				"without it\n",
			sockpath ? sockpath : NOSAIC_QUERY_SOCKET);

	/*
	 * The watch loop. One second is frequent enough that an operator
	 * watching the log sees the failure while they still remember what they
	 * did, and slow enough to cost nothing.
	 *
	 * It reports the transition ONCE. A chip that has gone off the bus does
	 * not come back without a reset, so repeating the message every second
	 * would bury the one line that says when it happened -- which is the
	 * only piece of information the message carries.
	 */
	while (running) {
		if (!reported_offbus && fm_alive(&dev) == 0) {
			fprintf(stderr,
"nosd-fm6000: ⚠ THE CHIP HAS STOPPED ANSWERING.\n"
"nosd-fm6000: this is what an uncorrectable ECC error on an uninitialised\n"
"nosd-fm6000: bank memory looks like. Over PCIe the endpoint reads all ones;\n"
"nosd-fm6000: over the local bus it reads all zeros. Either way it will not\n"
"nosd-fm6000: come back without a reset PULSE from the SCD.\n"
"nosd-fm6000: %llu reads, %llu writes, %llu refused before this.\n",
				dev.reads, dev.writes, dev.refused);
			reported_offbus = 1;
		}
		nap_ms(1000);
	}

	fm_close(&dev);
	return 0;
}
