// SPDX-License-Identifier: GPL-2.0-only
/*
 * xcat_kdrv -- the kernel half of the Prestera xCat datapath (nosd-xcat).
 *
 * The switch core of the Juniper EX2200-C-12T-2G sits on the Kirkwood's
 * internal bus: one 64 MB mbus window (target 0x0c, attribute 0x00), with no
 * PCI between the CPU and the chip. This module owns everything taken from
 * GPL sources, and exposes it as /dev/xcat to the Apache-2.0 daemon above:
 *
 *   register access   the paged window, from Marvell's GPL Prestera HAL
 *   SMI               the PHY management interface, as mainline mvmdio.c
 *   init tables       Marvell's GPL chip bring-up (xcat_tables.h)
 *   CPU port          SDMA rings and DSA tags, from the GPL HAL's
 *                     mvPrestera.c; DRAM decode windows as mv643xx_eth.c
 *
 * What the ports should do -- PHY setup, VLANs, which frames reach the CPU --
 * is policy, and lives in nosd-xcat.
 *
 * THE PAGED WINDOW. The 64 MB window shows one 16 MB page of the chip's 32-bit
 * address space at a time. Offset 0 holds the page selector; an access goes
 * through the aperture at offset 0x03000000:
 *
 *     saved = read(0)              the page selector
 *     write(0, addr & 0xff000000)  select the page
 *     access (addr & 0x00ffffff) through the aperture
 *     write(0, saved)              ALWAYS restore
 *
 * Every access does all four under one lock. A page left selected, or two
 * users interleaving, reads the wrong page and looks like the chip changing
 * underneath you.
 *
 * READS THAT HANG THE CHIP. Reading 0x09803200-0x098033ff, or anything in the
 * lane group at 0x0980b000, wedges the bus until the board is power-cycled.
 * Some status registers also clear on read. The register ioctls refuse the
 * first two. Nothing here reads blindly. Writes to 0x09803200-0x098033ff are
 * fine -- Marvell's own init writes that range and never reads it. Writes to
 * the lane group are refused too, conservatively: only the read hazard there
 * is measured, and nothing here has exercised a write to confirm it is safe.
 *
 * BINDING. The board's device tree describes the window as
 * "marvell,prestera-xcat" with its interrupt and DMA region. A kernel booted
 * without that node (a rescue kernel) can load the module with standalone=1,
 * which registers the device at the window's fixed address.
 *
 * ---------------------------------------------------------------------------
 * Copyright (C) Marvell International Ltd. and its affiliates
 * Copyright 2026 The NOSaic Authors
 *
 * Register addresses, descriptor and DSA tag layouts and the CPU port
 * procedure in this file were learned from
 * Marvell's Prestera HAL (arch/arm/plat-feroceon/mv_hal/prestera/: mvPrestera.c,
 * mvPresteraPriv.h, mvPrestera.h, mvPresteraEEPROM.c), as
 * distributed in D-Link's GPL source release for the DGS-1500, part of a
 * Linux 2.6.22 kernel released under the GPL. Marvell offers those files under
 * a choice of a commercial, a GPL and a BSD licence; as their header asks of
 * anyone distributing them, this file elects the GPL option, and is
 * distributed under the GNU General Public License version 2 (June 1991)
 * only. The other two alternatives are deleted, and Marvell's copyright notice
 * above is kept. THE FILE IS DISTRIBUTED AS-IS, WITHOUT WARRANTY OF ANY KIND,
 * AND THE IMPLIED WARRANTIES OF MERCHANTABILITY OR FITNESS FOR A PARTICULAR
 * PURPOSE ARE EXPRESSLY DISCLAIMED.
 *
 * Modified by The NOSaic Authors, 2026 (GPL-2.0 section 2(a)): this is a new
 * implementation for Linux 6.12, written for this board, not a copy of the
 * HAL's functions. The SMI access follows the register layout mainline
 * drivers/net/ethernet/marvell/mvmdio.c uses, and the DRAM decode windows the
 * layout of mv643xx_eth.c (both GPL-2.0); no code is copied from either.
 * ---------------------------------------------------------------------------
 */
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/hrtimer.h>
#include <linux/io.h>
#include <linux/mbus.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include "xcat_uapi.h"
#include "xcat_tables.h"

#define XCAT_WIN_BASE   0xf4000000UL	/* standalone only: the window's address */
#define XCAT_WIN_SIZE   0x04000000UL
#define XCAT_PAGE_REG   0x00000000UL
#define XCAT_APERTURE   0x03000000UL
#define XCAT_APER_SIZE  0x01000000UL

/* Identification, mvPrestera.h */
#define PRESTERA_DEV_ID_REG     0x4c
#define PRESTERA_VENDOR_ID_REG  0x50
#define MV_VENDOR_ID            0x11ab

/* SMI: one register per interface, command and data together (mvmdio.c). */
static const u32 xcat_smi_reg[2] = { 0x04004054, 0x05004054 };
#define SMI_DATA_MASK      0xffff
#define SMI_PHY_ADDR_SHIFT 16
#define SMI_PHY_REG_SHIFT  21
#define SMI_READ_OP        BIT(26)
#define SMI_READ_VALID     BIT(27)
#define SMI_BUSY           BIT(28)
#define SMI_TIMEOUT_US     1000

/* SDMA, mvPresteraPriv.h */
#define SDMA_CFG_REG            0x2800
#define SDMA_RX_CAUSE_REG       0x280c
#define SDMA_RX_CURR_DESC(q)    (0x260c + (q) * 0x10)
#define SDMA_RX_QUEUE_CMD_REG   0x2680
#define SDMA_TX_CURR_DESC(q)    (0x26c0 + (q) * 4)
#define SDMA_TX_QUEUE_CMD_REG   0x2868
#define SDMA_TX_FIXED_PRIO_REG  0x2870
#define SDMA_TX_WRR_TOKEN_REG   0x2874
/* Host decode windows, the mv643xx_eth layout */
#define SDMA_WIN_BASE(i)        (0x30c + (i) * 8)
#define SDMA_WIN_SIZE(i)        (0x310 + (i) * 8)
#define SDMA_WIN_ENABLE_REG     0x34c
#define SDMA_NUM_WIN            6

/* Descriptor bits */
#define DESC_OWN        BIT(31)
#define RX_EN_INTR      BIT(29)
#define TX_FIRST        BIT(21)
#define TX_LAST         BIT(20)
#define TX_GEN_CRC      BIT(12)

#define NRXQ    8
#define NRX     32		/* descriptors per RX queue */
#define NTX     64
#define BUFSZ   2048
#define DSA_LEN 8		/* extended DSA tag */
#define CRC_LEN 4
#define MIN_FRAME 64		/* on the wire, with the DSA tag, before CRC */

struct xcat_desc {
	__le32 cmd_sts;
	__le32 bc;
	__le32 buf;
	__le32 next;
};

struct xcat {
	struct device *dev;
	void __iomem *page;
	void __iomem *aper;
	spinlock_t lock;		/* the page selector */
	struct mutex smi_lock;
	struct miscdevice misc;
	struct file *cpu_owner;		/* rx_lock + tx_lock */

	/* CPU port */
	bool cpu_up;
	u32 devnum;
	struct xcat_desc *desc;		/* RX rings, then the TX ring */
	dma_addr_t desc_dma;
	void *rxbuf[NRXQ];
	dma_addr_t rxbuf_dma[NRXQ];
	void *txbuf;
	dma_addr_t txbuf_dma;
	int rxhead[NRXQ], rxq_next, txhead;
	struct mutex rx_lock, tx_lock;
	wait_queue_head_t rxwq;
	struct hrtimer poll_timer;
	u8 frame[BUFSZ + sizeof(struct xcat_pkt)];	/* rx_lock */
	u8 txframe[BUFSZ + DSA_LEN];	/* tx_lock */

	unsigned long st_rx, st_tx, st_not_to_cpu, st_fwd, st_short, st_txfull,
		      st_rxq_restart;
};

static bool standalone;
module_param(standalone, bool, 0444);
MODULE_PARM_DESC(standalone,
		 "register the switch at its fixed address when the device tree has no node for it");

/* ----- register access ---------------------------------------------------- */

static bool xcat_hazard(u32 addr, bool write)
{
	if (addr >= 0x0980b000 && addr < 0x0980c000)
		return true;
	return !write && addr >= 0x09803200 && addr < 0x09803400;
}

static u32 xcat_rd(struct xcat *x, u32 addr)
{
	unsigned long flags;
	u32 saved, v;

	spin_lock_irqsave(&x->lock, flags);
	saved = readl(x->page + XCAT_PAGE_REG);
	writel(addr & 0xff000000, x->page + XCAT_PAGE_REG);
	v = readl(x->aper + (addr & 0x00ffffff));
	writel(saved, x->page + XCAT_PAGE_REG);
	spin_unlock_irqrestore(&x->lock, flags);
	return v;
}

static void xcat_wr(struct xcat *x, u32 addr, u32 val)
{
	unsigned long flags;
	u32 saved;

	spin_lock_irqsave(&x->lock, flags);
	saved = readl(x->page + XCAT_PAGE_REG);
	writel(addr & 0xff000000, x->page + XCAT_PAGE_REG);
	writel(val, x->aper + (addr & 0x00ffffff));
	writel(saved, x->page + XCAT_PAGE_REG);
	spin_unlock_irqrestore(&x->lock, flags);
}

/* ----- SMI ------------------------------------------------------------------ */

static int xcat_smi_idle(struct xcat *x, u32 r)
{
	int i;

	for (i = 0; i < SMI_TIMEOUT_US; i++) {
		if (!(xcat_rd(x, r) & SMI_BUSY))
			return 0;
		udelay(1);
	}
	return -ETIMEDOUT;
}

static int xcat_smi_read(struct xcat *x, u32 bus, u32 phy, u32 reg, u32 *val)
{
	u32 r = xcat_smi_reg[bus], v;
	int i, rv;

	mutex_lock(&x->smi_lock);
	rv = xcat_smi_idle(x, r);
	if (rv)
		goto out;
	xcat_wr(x, r, (phy << SMI_PHY_ADDR_SHIFT) | (reg << SMI_PHY_REG_SHIFT) |
		      SMI_READ_OP);
	rv = -ETIMEDOUT;
	for (i = 0; i < SMI_TIMEOUT_US; i++) {
		v = xcat_rd(x, r);
		if (v & SMI_READ_VALID) {
			*val = v & SMI_DATA_MASK;
			rv = 0;
			break;
		}
		udelay(1);
	}
out:
	mutex_unlock(&x->smi_lock);
	return rv;
}

static int xcat_smi_write(struct xcat *x, u32 bus, u32 phy, u32 reg, u32 val)
{
	u32 r = xcat_smi_reg[bus];
	int rv;

	mutex_lock(&x->smi_lock);
	rv = xcat_smi_idle(x, r);
	if (!rv)
		xcat_wr(x, r, (phy << SMI_PHY_ADDR_SHIFT) |
			      (reg << SMI_PHY_REG_SHIFT) | (val & SMI_DATA_MASK));
	/* A command issued while the last one is still going is dropped, so
	 * the next one waits; and so does this one's caller, before it reads. */
	if (!rv)
		rv = xcat_smi_idle(x, r);
	mutex_unlock(&x->smi_lock);
	return rv;
}

/* ----- init tables ------------------------------------------------------- */

static void xcat_apply(struct xcat *x, const struct xcat_init_op *op, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++, op++) {
		if (op->addr == XCAT_T_DELAY) {
			usleep_range(op->val, op->val + 100);
			continue;
		}
		/* Read, write, read back: the access pattern these tables were
		 * proven with. */
		(void)xcat_rd(x, op->addr);
		xcat_wr(x, op->addr, op->val);
		(void)xcat_rd(x, op->addr);
	}
}

/*
 * The CPU port's host decode windows, one per DRAM chip select, written the
 * way mv643xx_eth.c writes the same block -- which reproduces what this board
 * measured: 0x30c = 0x00000e00, 0x314 = 0x10000d00, enable = 0x3c. Without
 * them the SDMA engine reports TxError on any buffer above the first window.
 * Then fixed-priority TX scheduling (at reset it is WRR with parameters that
 * never grant a queue) and the byte order: TX swap off, RX swap on, with
 * descriptors in host order.
 */
static int xcat_init_sdma(struct xcat *x)
{
	const struct mbus_dram_target_info *dram = mv_mbus_dram_info();
	u32 enable = 0x3f;
	int i;

	if (!dram) {
		dev_err(x->dev, "no mbus DRAM information: cannot set the DMA windows\n");
		return -ENODEV;
	}
	for (i = 0; i < SDMA_NUM_WIN; i++) {
		xcat_wr(x, SDMA_WIN_BASE(i), 0);
		xcat_wr(x, SDMA_WIN_SIZE(i), 0);
	}
	for (i = 0; i < dram->num_cs && i < SDMA_NUM_WIN; i++) {
		const struct mbus_dram_window *cs = dram->cs + i;

		xcat_wr(x, SDMA_WIN_BASE(i), (cs->base & 0xffff0000) |
			   (cs->mbus_attr << 8) | dram->mbus_dram_target_id);
		xcat_wr(x, SDMA_WIN_SIZE(i), (cs->size - 1) & 0xffff0000);
		enable &= ~BIT(i);
	}
	xcat_wr(x, SDMA_WIN_ENABLE_REG, enable);
	xcat_wr(x, SDMA_TX_FIXED_PRIO_REG, 0xff);
	xcat_wr(x, SDMA_TX_WRR_TOKEN_REG, 0xffffffc1);
	xcat_wr(x, SDMA_CFG_REG, 0x8000ffc8);
	dev_info(x->dev, "SDMA: %d DRAM window%s, enable %#x\n", dram->num_cs,
		 dram->num_cs == 1 ? "" : "s", enable);
	return 0;
}

/* ----- FDB ------------------------------------------------------------------ */

#define FDB_MSG_REG(i)   (0x06000040 + (i) * 4)
#define FDB_MSG_CTRL_REG 0x06000050
#define CPU_PORT         63
#define DA_CMD_TRAP      2
#define FDB_DA_ROUTE     BIT(30)	/* message word 2 */

/*
 * A static FDB entry for one of the CPU's own MACs: destination port 63, DA
 * command trap-to-CPU. The "message from CPU" the GPL HAL's
 * mvBrgTeachNewAddress builds for setCPUAddressInMACTAble -- five words, then
 * bit 0 of the control register, which the chip clears when it is done.
 */
static int xcat_fdb_cpu(struct xcat *x, const struct xcat_fdb *e)
{
	u32 w[5] = { 0 };
	int i;

	w[0] = (u32)(e->mac[5] | e->mac[4] << 8) << 16;
	w[1] = (u32)e->mac[3] | e->mac[2] << 8 | e->mac[1] << 16 | (u32)e->mac[0] << 24;
	w[2] = CPU_PORT << 18 | (e->vid & 0xfff);
	w[3] = (x->devnum & 0x1f) << 7 | BIT(18) /* static */;
	if (e->flags & XCAT_FDB_ROUTE)
		w[2] |= FDB_DA_ROUTE;		/* DA command 0: forward */
	else
		w[3] |= DA_CMD_TRAP << 21;
	mutex_lock(&x->smi_lock);	/* one message at a time */
	for (i = 0; i < 5; i++)
		xcat_wr(x, FDB_MSG_REG(i), w[i]);
	xcat_wr(x, FDB_MSG_CTRL_REG, 1);
	for (i = 0; i < 100; i++) {
		if (!(xcat_rd(x, FDB_MSG_CTRL_REG) & 1))
			break;
		udelay(10);
	}
	mutex_unlock(&x->smi_lock);
	if (i == 100) {
		dev_warn(x->dev, "FDB message for %pM not taken\n", e->mac);
		return -ETIMEDOUT;
	}
	return 0;
}

/* ----- CPU port ------------------------------------------------------------- */

#define RXD(x, q, i) (&(x)->desc[(q) * NRX + (i)])
#define TXD(x, i)    (&(x)->desc[NRXQ * NRX + (i)])
#define DESC_DMA(x, k) ((u32)((x)->desc_dma + (k) * sizeof(struct xcat_desc)))

static void xcat_rx_arm(struct xcat *x, int q, int i)
{
	struct xcat_desc *d = RXD(x, q, i);

	d->bc = cpu_to_le32(BUFSZ);
	d->buf = cpu_to_le32((u32)(x->rxbuf_dma[q] + i * BUFSZ));
	d->next = cpu_to_le32(DESC_DMA(x, q * NRX + (i + 1) % NRX));
	wmb();
	d->cmd_sts = cpu_to_le32(DESC_OWN | RX_EN_INTR);
	wmb();
}

/* Point a queue at a descriptor. Disable, set, and the same again: the
 * pattern the CPU-port bring-up was proven with. */
static void xcat_q_point(struct xcat *x, u32 cmd, u32 cur, int q, u32 dma)
{
	xcat_wr(x, cmd, BIT(q + 8));
	xcat_wr(x, cur, dma);
	xcat_wr(x, cmd, BIT(q + 8));
	xcat_wr(x, cur, dma);
}

static void xcat_cpu_free(struct xcat *x)
{
	int q;

	if (x->desc)
		dma_free_coherent(x->dev, (NRXQ * NRX + NTX) * sizeof(struct xcat_desc),
				  x->desc, x->desc_dma);
	for (q = 0; q < NRXQ; q++)
		if (x->rxbuf[q])
			dma_free_coherent(x->dev, NRX * BUFSZ, x->rxbuf[q], x->rxbuf_dma[q]);
	if (x->txbuf)
		dma_free_coherent(x->dev, NTX * BUFSZ, x->txbuf, x->txbuf_dma);
	x->desc = NULL;
	memset(x->rxbuf, 0, sizeof(x->rxbuf));
	x->txbuf = NULL;
}

static enum hrtimer_restart xcat_poll_fn(struct hrtimer *t);

static int xcat_cpu_start(struct xcat *x, u32 devnum)
{
	int q, i;

	if (x->cpu_up)
		return -EBUSY;
	x->desc = dma_alloc_coherent(x->dev, (NRXQ * NRX + NTX) * sizeof(struct xcat_desc),
				     &x->desc_dma, GFP_KERNEL);
	for (q = 0; q < NRXQ && x->desc; q++)
		x->rxbuf[q] = dma_alloc_coherent(x->dev, NRX * BUFSZ, &x->rxbuf_dma[q],
						 GFP_KERNEL);
	x->txbuf = dma_alloc_coherent(x->dev, NTX * BUFSZ, &x->txbuf_dma, GFP_KERNEL);
	if (!x->desc || !x->txbuf || !x->rxbuf[NRXQ - 1]) {
		xcat_cpu_free(x);
		return -ENOMEM;
	}
	memset(x->desc, 0, (NRXQ * NRX + NTX) * sizeof(struct xcat_desc));
	x->devnum = devnum & 0x1f;

	for (i = 0; i < NTX; i++)
		TXD(x, i)->next = cpu_to_le32(DESC_DMA(x, NRXQ * NRX + (i + 1) % NTX));
	wmb();
	xcat_q_point(x, SDMA_TX_QUEUE_CMD_REG, SDMA_TX_CURR_DESC(0), 0,
		     DESC_DMA(x, NRXQ * NRX));
	x->txhead = 0;

	for (q = 0; q < NRXQ; q++) {
		for (i = 0; i < NRX; i++)
			xcat_rx_arm(x, q, i);
		x->rxhead[q] = 0;
		xcat_q_point(x, SDMA_RX_QUEUE_CMD_REG, SDMA_RX_CURR_DESC(q), q,
			     DESC_DMA(x, q * NRX));
	}
	xcat_wr(x, SDMA_RX_CAUSE_REG, 0);
	for (q = 0; q < NRXQ; q++)
		xcat_wr(x, SDMA_RX_QUEUE_CMD_REG, BIT(q));

	x->cpu_up = true;
	hrtimer_start(&x->poll_timer, ns_to_ktime(500 * NSEC_PER_USEC), HRTIMER_MODE_REL);
	dev_info(x->dev, "CPU port up: %d RX queues x %d, TX %d, device number %u\n",
		 NRXQ, NRX, NTX, x->devnum);
	return 0;
}

static void xcat_cpu_stop(struct xcat *x)
{
	int q;

	if (!x->cpu_up)
		return;
	hrtimer_cancel(&x->poll_timer);
	for (q = 0; q < NRXQ; q++)
		xcat_wr(x, SDMA_RX_QUEUE_CMD_REG, BIT(q + 8));
	xcat_wr(x, SDMA_TX_QUEUE_CMD_REG, BIT(8));
	udelay(100);
	x->cpu_up = false;
	xcat_cpu_free(x);
	dev_info(x->dev, "CPU port down: rx %lu (forwarded %lu) tx %lu, not-to-cpu %lu short %lu tx-full %lu rxq-restarts %lu\n",
		 x->st_rx, x->st_fwd, x->st_tx, x->st_not_to_cpu, x->st_short, x->st_txfull,
		 x->st_rxq_restart);
}

static bool xcat_rx_ready(struct xcat *x)
{
	int q;

	if (!x->cpu_up)
		return false;
	for (q = 0; q < NRXQ; q++)
		if (!(le32_to_cpu(READ_ONCE(RXD(x, q, x->rxhead[q])->cmd_sts)) & DESC_OWN))
			return true;
	return false;
}

/* The engine stops a queue whose ring it filled. Once the frames are taken,
 * point it back at its head and start it again. */
static void xcat_rx_restart_stopped(struct xcat *x)
{
	u32 c = xcat_rd(x, SDMA_RX_QUEUE_CMD_REG);
	int q;

	for (q = 0; q < NRXQ; q++) {
		if (c & BIT(q))
			continue;
		xcat_wr(x, SDMA_RX_CAUSE_REG, 0);
		xcat_q_point(x, SDMA_RX_QUEUE_CMD_REG, SDMA_RX_CURR_DESC(q), q,
			     DESC_DMA(x, q * NRX + x->rxhead[q]));
		xcat_wr(x, SDMA_RX_QUEUE_CMD_REG, BIT(q));
		x->st_rxq_restart++;
	}
}

static enum hrtimer_restart xcat_poll_fn(struct hrtimer *t)
{
	struct xcat *x = container_of(t, struct xcat, poll_timer);

	if (xcat_rx_ready(x))
		wake_up_interruptible(&x->rxwq);
	hrtimer_forward_now(t, ns_to_ktime(500 * NSEC_PER_USEC));
	return HRTIMER_RESTART;
}

/*
 * Take one frame off the rings: struct xcat_pkt plus the frame into x->frame.
 * Returns its total length, 0 if none is waiting. TO_CPU tag word 0
 * (mvPrestera.c): [31:30] = 0 TO_CPU, [29] arrived tagged, [23:19] source
 * port, [15:13] user priority, [11:0] VID.
 */
static int xcat_rx_take(struct xcat *x)
{
	int tries;

	for (tries = 0; tries < NRXQ * NRX; tries++) {
		int q = -1, i, k, len, out;
		struct xcat_desc *d;
		struct xcat_pkt *h = (struct xcat_pkt *)x->frame;
		u8 *f = x->frame + sizeof(*h);
		u32 w0;

		for (k = 0; k < NRXQ; k++) {
			int c = (x->rxq_next + k) % NRXQ;

			if (!(le32_to_cpu(READ_ONCE(RXD(x, c, x->rxhead[c])->cmd_sts)) & DESC_OWN)) {
				q = c;
				break;
			}
		}
		if (q < 0)
			return 0;
		x->rxq_next = (q + 1) % NRXQ;
		i = x->rxhead[q];
		d = RXD(x, q, i);
		rmb();
		len = (le32_to_cpu(d->bc) >> 16) & 0x3fff;
		if (len > BUFSZ)
			len = BUFSZ;
		memcpy(f, x->rxbuf[q] + i * BUFSZ, len);
		xcat_rx_arm(x, q, i);
		x->rxhead[q] = (i + 1) % NRX;

		if (len < 12 + DSA_LEN + CRC_LEN + 2) {
			x->st_short++;
			continue;
		}
		w0 = (u32)f[12] << 24 | f[13] << 16 | f[14] << 8 | f[15];
		/*
		 * TO_CPU (0), and FORWARD (3): a frame the bridge forwarded to
		 * port 63 by an FDB entry with DA command forward, as a router
		 * MAC's is. Both carry the source port in [23:19], tagged in
		 * [29] and the VLAN in [11:0]. The first few FORWARD tags are
		 * logged, to show what the chip sends.
		 */
		if ((w0 >> 30) == 3) {
			if (x->st_fwd++ < 4)
				dev_info(x->dev, "FORWARD tag %08x %02x%02x%02x%02x\n", w0,
					 f[16], f[17], f[18], f[19]);
		} else if (w0 >> 30) {
			x->st_not_to_cpu++;
			continue;
		}
		if (w0 & BIT(29)) {
			u16 tci = ((w0 >> 13) & 7) << 13 | (w0 & 0xfff);

			f[12] = 0x81;
			f[13] = 0x00;
			f[14] = tci >> 8;
			f[15] = tci;
			memmove(f + 16, f + 12 + DSA_LEN, len - 12 - DSA_LEN);
			out = len - 4 - CRC_LEN;
		} else {
			memmove(f + 12, f + 12 + DSA_LEN, len - 12 - DSA_LEN);
			out = len - DSA_LEN - CRC_LEN;
		}
		h->port = (w0 >> 19) & 0x1f;
		h->vid = w0 & 0xfff;
		h->flags = w0 & BIT(29) ? XCAT_PKT_TAGGED : 0;
		h->len = out;
		x->st_rx++;
		return sizeof(*h) + out;
	}
	return 0;
}

/*
 * Send one frame out of a port: FROM_CPU extended DSA tag after the MAC
 * addresses, the frame padded so that it is at least 64 bytes with the tag,
 * and the CRC generated by the engine. Word 0: [31:30] = 1 FROM_CPU,
 * [29] TrgTagged, [28:24] target device, [23:19] target port, [12] extended
 * (a second word follows), [11:0] VID; word 1: [30] egress filter
 * registered, [10] target port bit 5.
 */
static int xcat_tx_one(struct xcat *x, const u8 *eth, int len, int port, int vid,
		       unsigned int flags)
{
	struct xcat_desc *d = TXD(x, x->txhead);
	u8 *b = x->txbuf + x->txhead * BUFSZ, *f = x->txframe;
	u32 w0, w1;
	int flen;

	if (le32_to_cpu(READ_ONCE(d->cmd_sts)) & DESC_OWN) {
		x->st_txfull++;
		return -EAGAIN;
	}
	w0 = 0x40001000u | (x->devnum << 24) | ((u32)(port & 0x1f) << 19) |
	     (u32)(vid >= 1 && vid <= 4095 ? vid : 1);
	w1 = BIT(30) | ((u32)((port >> 5) & 1) << 10);
	if (flags & XCAT_PKT_TAGGED)
		w0 |= BIT(29);
	memcpy(f, eth, 12);
	f[12] = w0 >> 24; f[13] = w0 >> 16; f[14] = w0 >> 8; f[15] = w0;
	f[16] = w1 >> 24; f[17] = w1 >> 16; f[18] = w1 >> 8; f[19] = w1;
	memcpy(f + 12 + DSA_LEN, eth + 12, len - 12);
	flen = len + DSA_LEN;
	if (flen < MIN_FRAME + 4) {
		memset(f + flen, 0, MIN_FRAME + 4 - flen);
		flen = MIN_FRAME + 4;
	}
	memcpy(b, f, flen);
	d->bc = cpu_to_le32((u32)(flen + CRC_LEN) << 16);
	d->buf = cpu_to_le32((u32)(x->txbuf_dma + x->txhead * BUFSZ));
	wmb();
	d->cmd_sts = cpu_to_le32(DESC_OWN | TX_FIRST | TX_LAST | TX_GEN_CRC);
	wmb();
	xcat_wr(x, SDMA_TX_QUEUE_CMD_REG, BIT(0));
	x->txhead = (x->txhead + 1) % NTX;
	x->st_tx++;
	return 0;
}

/* ----- /dev/xcat ----------------------------------------------------------- */

static struct xcat *file_xcat(struct file *f)
{
	return container_of(f->private_data, struct xcat, misc);
}

static int xcat_release(struct inode *ino, struct file *f)
{
	struct xcat *x = file_xcat(f);

	mutex_lock(&x->rx_lock);
	mutex_lock(&x->tx_lock);
	if (x->cpu_owner == f) {
		xcat_cpu_stop(x);
		x->cpu_owner = NULL;
	}
	mutex_unlock(&x->tx_lock);
	mutex_unlock(&x->rx_lock);
	return 0;
}

static ssize_t xcat_read(struct file *f, char __user *buf, size_t count, loff_t *pos)
{
	struct xcat *x = file_xcat(f);
	int n;

	if (count < sizeof(struct xcat_pkt) + BUFSZ)
		return -EINVAL;
	for (;;) {
		if (mutex_lock_interruptible(&x->rx_lock))
			return -ERESTARTSYS;
		if (x->cpu_owner != f) {
			mutex_unlock(&x->rx_lock);
			return -EPERM;
		}
		n = xcat_rx_take(x);
		xcat_rx_restart_stopped(x);
		if (n > 0) {
			if (copy_to_user(buf, x->frame, n))
				n = -EFAULT;
			mutex_unlock(&x->rx_lock);
			return n;
		}
		mutex_unlock(&x->rx_lock);
		if (f->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (wait_event_interruptible(x->rxwq, xcat_rx_ready(x) || !x->cpu_up))
			return -ERESTARTSYS;
	}
}

static ssize_t xcat_write(struct file *f, const char __user *buf, size_t count,
			  loff_t *pos)
{
	struct xcat *x = file_xcat(f);
	struct xcat_pkt h;
	u8 *eth;
	int rv;

	if (count < sizeof(h) + 14 || count > sizeof(h) + BUFSZ - DSA_LEN - 16)
		return -EINVAL;
	if (copy_from_user(&h, buf, sizeof(h)))
		return -EFAULT;
	if (h.len != count - sizeof(h) || h.port > 63)
		return -EINVAL;
	eth = kmalloc(h.len, GFP_KERNEL);
	if (!eth)
		return -ENOMEM;
	if (copy_from_user(eth, buf + sizeof(h), h.len)) {
		kfree(eth);
		return -EFAULT;
	}
	mutex_lock(&x->tx_lock);
	rv = x->cpu_owner == f ? xcat_tx_one(x, eth, h.len, h.port, h.vid, h.flags) : -EPERM;
	mutex_unlock(&x->tx_lock);
	kfree(eth);
	return rv ? rv : count;
}

static __poll_t xcat_poll(struct file *f, poll_table *wait)
{
	struct xcat *x = file_xcat(f);
	__poll_t m = EPOLLOUT | EPOLLWRNORM;

	poll_wait(f, &x->rxwq, wait);
	if (xcat_rx_ready(x))
		m |= EPOLLIN | EPOLLRDNORM;
	return m;
}

static long xcat_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct xcat *x = file_xcat(f);
	void __user *up = (void __user *)arg;
	struct xcat_reg r;
	struct xcat_smi s;
	u32 v;
	int rv;

	switch (cmd) {
	case XCAT_IOC_VERSION:
		v = XCAT_ABI_VERSION;
		return put_user(v, (u32 __user *)up);

	case XCAT_IOC_REG_READ:
		if (copy_from_user(&r, up, sizeof(r)))
			return -EFAULT;
		if (xcat_hazard(r.addr, false) || (r.addr & 3))
			return -EPERM;
		r.val = xcat_rd(x, r.addr);
		return copy_to_user(up, &r, sizeof(r)) ? -EFAULT : 0;

	case XCAT_IOC_REG_WRITE:
		if (copy_from_user(&r, up, sizeof(r)))
			return -EFAULT;
		if (xcat_hazard(r.addr, true) || (r.addr & 3))
			return -EPERM;
		xcat_wr(x, r.addr, r.val);
		return 0;

	case XCAT_IOC_SMI_READ:
	case XCAT_IOC_SMI_WRITE:
		if (copy_from_user(&s, up, sizeof(s)))
			return -EFAULT;
		if (s.bus > 1 || s.phy > 31 || s.reg > 31)
			return -EINVAL;
		if (cmd == XCAT_IOC_SMI_WRITE)
			return xcat_smi_write(x, s.bus, s.phy, s.reg, s.val);
		rv = xcat_smi_read(x, s.bus, s.phy, s.reg, &s.val);
		if (rv)
			return rv;
		return copy_to_user(up, &s, sizeof(s)) ? -EFAULT : 0;

	case XCAT_IOC_INIT:
		switch (arg) {
		case XCAT_INIT_NETWORK:
			xcat_apply(x, xcat_init_network, ARRAY_SIZE(xcat_init_network));
			return 0;
		case XCAT_INIT_STACK:
			xcat_apply(x, xcat_init_stack, ARRAY_SIZE(xcat_init_stack));
			return 0;
		case XCAT_INIT_SDMA:
			return xcat_init_sdma(x);
		}
		return -EINVAL;

	case XCAT_IOC_CPU_START:
		mutex_lock(&x->rx_lock);
		mutex_lock(&x->tx_lock);
		rv = xcat_cpu_start(x, (u32)arg);
		if (!rv)
			x->cpu_owner = f;
		mutex_unlock(&x->tx_lock);
		mutex_unlock(&x->rx_lock);
		return rv;

	case XCAT_IOC_FDB_CPU: {
		struct xcat_fdb e;

		if (copy_from_user(&e, up, sizeof(e)))
			return -EFAULT;
		if (e.vid < 1 || e.vid > 4095 ||
		    ((e.mac[0] & 1) && (e.flags & XCAT_FDB_ROUTE)) ||
		    (e.flags & ~XCAT_FDB_ROUTE))
			return -EINVAL;
		return xcat_fdb_cpu(x, &e);
	}
	}
	return -ENOTTY;
}

static const struct file_operations xcat_fops = {
	.owner          = THIS_MODULE,
	.release        = xcat_release,
	.read           = xcat_read,
	.write          = xcat_write,
	.poll           = xcat_poll,
	.unlocked_ioctl = xcat_ioctl,
	.llseek         = noop_llseek,
};

/* ----- platform driver ----------------------------------------------------- */

static int xcat_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct resource *res;
	struct xcat *x;
	u32 id, vendor;
	int rv;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || resource_size(res) < XCAT_WIN_SIZE)
		return dev_err_probe(dev, -EINVAL, "need the 64 MB switch window\n");

	x = devm_kzalloc(dev, sizeof(*x), GFP_KERNEL);
	if (!x)
		return -ENOMEM;
	x->dev = dev;
	/* Not requested: the window has no other user in a kernel with this
	 * driver, and leaving it unclaimed lets /dev/mem tools look at the
	 * chip while the driver is loaded. */
	x->page = devm_ioremap(dev, res->start + XCAT_PAGE_REG, PAGE_SIZE);
	x->aper = devm_ioremap(dev, res->start + XCAT_APERTURE, XCAT_APER_SIZE);
	if (!x->page || !x->aper)
		return -ENOMEM;
	spin_lock_init(&x->lock);
	mutex_init(&x->smi_lock);
	mutex_init(&x->rx_lock);
	mutex_init(&x->tx_lock);
	init_waitqueue_head(&x->rxwq);
	hrtimer_init(&x->poll_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	x->poll_timer.function = xcat_poll_fn;

	rv = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (rv)
		return dev_err_probe(dev, rv, "no 32-bit DMA\n");

	vendor = xcat_rd(x, PRESTERA_VENDOR_ID_REG);
	id = xcat_rd(x, PRESTERA_DEV_ID_REG);
	if ((vendor & 0xffff) != MV_VENDOR_ID)
		return dev_err_probe(dev, -ENODEV,
				     "vendor register reads %#x, not Marvell: not binding\n",
				     vendor);
	/* [19:4] device id, [3:0] revision; the family is the id's [15:10]. */
	dev_info(dev, "Prestera device %#06x rev %u (family %#x), vendor %#x\n",
		 (id >> 4) & 0xffff, id & 0xf, (id >> 14) & 0x3f, vendor & 0xffff);

	x->misc.minor = MISC_DYNAMIC_MINOR;
	x->misc.name = "xcat";
	x->misc.fops = &xcat_fops;
	x->misc.parent = dev;
	rv = misc_register(&x->misc);
	if (rv)
		return rv;
	platform_set_drvdata(pdev, x);
	return 0;
}

static void xcat_remove(struct platform_device *pdev)
{
	struct xcat *x = platform_get_drvdata(pdev);

	misc_deregister(&x->misc);
	xcat_cpu_stop(x);
}

static const struct of_device_id xcat_of_match[] = {
	{ .compatible = "marvell,prestera-xcat" },
	{ }
};
MODULE_DEVICE_TABLE(of, xcat_of_match);

static struct platform_driver xcat_driver = {
	.probe  = xcat_probe,
	.remove = xcat_remove,
	.driver = {
		.name           = "xcat",
		.of_match_table = xcat_of_match,
	},
};

static struct platform_device *xcat_standalone_pdev;

static int __init xcat_init(void)
{
	int rv = platform_driver_register(&xcat_driver);

	if (rv || !standalone)
		return rv;
	{
		struct resource res = DEFINE_RES_MEM(XCAT_WIN_BASE, XCAT_WIN_SIZE);
		struct platform_device_info info = {
			.name     = "xcat",
			.id       = PLATFORM_DEVID_NONE,
			.res      = &res,
			.num_res  = 1,
			.dma_mask = DMA_BIT_MASK(32),
		};

		xcat_standalone_pdev = platform_device_register_full(&info);
		if (IS_ERR(xcat_standalone_pdev)) {
			rv = PTR_ERR(xcat_standalone_pdev);
			xcat_standalone_pdev = NULL;
			platform_driver_unregister(&xcat_driver);
		}
	}
	return rv;
}

static void __exit xcat_exit(void)
{
	if (xcat_standalone_pdev)
		platform_device_unregister(xcat_standalone_pdev);
	platform_driver_unregister(&xcat_driver);
}

module_init(xcat_init);
module_exit(xcat_exit);

MODULE_DESCRIPTION("Marvell Prestera xCat on the Kirkwood internal bus: registers, SMI, init, CPU port");
MODULE_LICENSE("GPL");
