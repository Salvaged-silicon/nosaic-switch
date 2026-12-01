// SPDX-License-Identifier: GPL-2.0-only
/*
 * fm6000_kdrv — minimal PCI driver for the Intel FM6000 DMA endpoint.
 *
 * The FM6000 self-resets (FATAL) 220+ times during boot.  Each reset bounces
 * the PCIe link (bus 2).  Config Writes to bus 2 that race a link bounce
 * cause a Completion Timeout.  On AMD RS780, the CTO fires SERR# → NMI,
 * which deadlocks with pci_conf1_write's spinlock (kernel path) or panics
 * the kernel (user-space iopl path).
 *
 * probe() applies three mitigations, all targeting bus 0 (the parent root
 * port, handled locally by the root complex — never stalls or fires SERR):
 *   1. Keeps SERR enabled (AMD RS780 only releases a CF8/CFC stall via
 *      SERR#; pci=noaer in the cmdline makes the resulting NMI safe).
 *   2. Clears DLLSCE + PDCE + HPIE in the slot control register, stopping
 *      pciehp from generating further hot-plug events for link bounces and
 *      the associated device-enumeration Config Writes.
 *   3. Clears PMEIE in the Root Control register, preventing the pcie_pme
 *      work function from reading FM6000 config space during link training
 *      (pcie_pme_work_fn → pci_check_pme_status → CF8/CFC to bus 2 →
 *      AMD RS780 stall → kernel freeze).
 *
 * probe() does NOT call pcim_enable_device or pci_set_master.  Bus Master
 * is managed by nosd-fm6000 via fm_pcie_enable_portio(), which clears SERR
 * and polls Link Active before each CF8/CFC write.
 */
#include <linux/module.h>
#include <linux/pci.h>

static const struct pci_device_id fm6000_kdrv_ids[] = {
	{ PCI_DEVICE(0x8086, 0x155b) },	/* Intel/Fulcrum FM6000 "Alta" DMA ep */
	{ }
};
MODULE_DEVICE_TABLE(pci, fm6000_kdrv_ids);

static int fm6000_kdrv_probe(struct pci_dev *pdev,
			     const struct pci_device_id *id)
{
	/*
	 * Do NOT call pcim_enable_device here.
	 *
	 * The FM6000 self-resets (FATAL) 181+ times during ring init and ~39
	 * more during SPICO firmware download.  Each reset bounces its PCIe
	 * link (bus 2).  Two mitigations guard against racing Config Writes:
	 *
	 *   1. SERR is kept ENABLED (see inline comment below).  On AMD RS780
	 *      a CF8/CFC stall is only released when SERR# fires; clearing
	 *      SERR leaves any such stall permanent.  pci=noaer in the kernel
	 *      cmdline eliminates the AER NMI handler that used to deadlock on
	 *      pci_lock, making SERR# → NMI safe (unknown-NMI path, no locks).
	 *
	 *   2. Hot-plug interrupts are masked so pciehp never queues link-bounce
	 *      device-enumeration work that would race CF8/CFC writes to bus 2.
	 *
	 * Bus Master is managed exclusively by nosd-fm6000 via
	 * fm_pcie_enable_portio(), which re-enables SERR and polls Link Active
	 * on the parent before issuing each CF8/CFC write.
	 */
	if (pdev->bus && pdev->bus->self) {
		struct pci_dev *parent = pdev->bus->self;

		/*
		 * Do NOT clear SERR Enable here.
		 *
		 * pci=noaer (in the kernel cmdline) disables the AER MSI handler
		 * that previously deadlocked with pciehp on pci_lock_rescan_remove.
		 * With that handler gone, SERR# → NMI goes to the benign
		 * unknown-NMI path (printk only, no pci_lock).  Keeping SERR
		 * enabled is critical: on AMD RS780, the root port synthesises the
		 * error completion that releases a stalled CF8/CFC instruction ONLY
		 * when SERR# fires.  Clearing SERR leaves any CF8/CFC access to
		 * bus 2 stalled indefinitely if the link is momentarily down —
		 * including accesses from SMI/ACPI handlers that the OS cannot
		 * intercept.  (install113: this freeze manifested deterministically
		 * during phase3's 500 ms nanosleeps.)
		 */

		/* 2. Silence hot-plug interrupt sources for this slot. */
		pcie_capability_clear_word(parent, PCI_EXP_SLTCTL,
					   PCI_EXP_SLTCTL_DLLSCE |
					   PCI_EXP_SLTCTL_PDCE |
					   PCI_EXP_SLTCTL_HPIE);

		/*
		 * 3b. Disable PME interrupt from the root port.
		 *
		 * pcie_pme runs as a native PCIe service (pcie_ports=native).
		 * Its work function (pcie_pme_work_fn) calls
		 * pci_check_pme_status() → pci_read_config_word() to the
		 * FM6000 (bus 2).  On AMD RS780 that CF8/CFC read stalls
		 * indefinitely if the link is transitioning → kernel freeze.
		 *
		 * pcie_pme's own probe sets PCI_EXP_RTCTL_PMEIE on the root
		 * port.  Clearing it here (after fm6000_kdrv binds, which is
		 * after the endpoint rescan at t≈86 s) prevents the root port
		 * from asserting its PME IRQ line for the rest of boot.  Power
		 * management for the FM6000 is not used; the switch never
		 * sleeps and never wakes via PME.
		 */
		pcie_capability_clear_word(parent, PCI_EXP_RTCTL,
					   PCI_EXP_RTCTL_PMEIE);

		/*
		 * 3. Disable AER error interrupt generation from this root
		 *    port.  A CTO on bus 2 (FM6000 link mid-training) fires the
		 *    AER root interrupt.  The AER core's find_source_device()
		 *    then scans bus 2 via CF8/CFC legacy I/O.  On AMD RS780
		 *    there is no Completion Timeout on the CF8/CFC path; the
		 *    CPU spins forever → kernel freeze.
		 *
		 *    Clearing the three error-reporting-enable bits in the AER
		 *    Root Error Command register prevents the root port from
		 *    asserting its AER MSI/INTx during the FM6000's ~5 s
		 *    link-training window.  Errors are still latched in hardware
		 *    registers and nosd clears them via fm_pcie_enable_command()
		 *    once the link is stable.
		 */
		{
			int aer_pos = pci_find_ext_capability(parent,
							      PCI_EXT_CAP_ID_ERR);
			if (aer_pos > 0) {
				/*
				 * Disable AER root interrupt generation first, then
				 * clear any latched errors from the PCIe training
				 * window (install113: ~5 s of link training with
				 * Link Disable set on the upstream port).  Clearing
				 * Root Error Status after masking the command prevents
				 * a race where a latched error fires an IRQ after
				 * probe() returns.  Root Error Status bits are RW1C
				 * (write 1 to clear).
				 */
				pci_write_config_dword(parent,
						       aer_pos + PCI_ERR_ROOT_COMMAND,
						       0);
				pci_write_config_dword(parent,
						       aer_pos + PCI_ERR_ROOT_STATUS,
						       0xffffffffu);
			}
		}
	}

	dev_info(&pdev->dev,
		 "FM6000 DMA endpoint bound; SERR on; pciehp + AER + PME IRQ silenced\n");
	return 0;
}

static void fm6000_kdrv_remove(struct pci_dev *pdev)
{
}

/*
 * PCI error recovery handlers.
 *
 * The FM6000 self-resets frequently during ring initialisation (SSCHED
 * NEXT_CHAIN settle and PCIe SerDes SPICO microcode loading).  Each reset
 * fires an AER uncorrectable error (completion timeout / unexpected
 * completion).  Without these handlers the kernel's generic AER path tries
 * to serialise recovery with any other ongoing PCIe operation on bus 2 --
 * which, during nosd-fm6000's boot sequence, can be an in-flight BAR0 MMIO
 * write.  The result is a deadlock: the AER handler holds pci_lock waiting
 * for nosd's write to complete; nosd's write is waiting for the link to come
 * back up; the link-up event is blocked by the AER handler.
 *
 * With these handlers the AER subsystem follows the documented recovery path:
 *   1. error_detected()  -- tell AER we can recover; no lock conflict.
 *   2. slot_reset()      -- re-enable Memory Space + Bus Master after the
 *                           link comes back; no sysfs-path lock conflict.
 *   3. resume()          -- restore master; no-op here.
 *
 * nosd-fm6000 uses /dev/mem for BAR0 (not ioremap) so the mapping stays
 * valid across resets; it just sees garbage or zeros while the link is down.
 */
static pci_ers_result_t
fm6000_kdrv_error_detected(struct pci_dev *pdev, pci_channel_state_t state)
{
	dev_dbg(&pdev->dev, "AER: error detected state=%d\n", (int)state);
	return PCI_ERS_RESULT_CAN_RECOVER;
}

static pci_ers_result_t fm6000_kdrv_slot_reset(struct pci_dev *pdev)
{
	/*
	 * Do NOT call pcim_enable_device or pci_set_master here.
	 *
	 * AER fires during the FM6000's ~5 s PCIe SerDes link-training window
	 * (fm_pcie_serdes_init).  Any Config Space access via CF8/CFC during
	 * that window stalls the CPU indefinitely on AMD RS780 (no Completion
	 * Timeout on the legacy I/O port path) → kernel freeze.
	 *
	 * Memory Space and Bus Master are managed exclusively by nosd-fm6000:
	 * it calls fm_pcie_enable_command() after fm_wait_pcie_alive() confirms
	 * the link is stable, and re-maps BAR0 via fm_attach_pcie().  The
	 * /dev/mem mapping survives resets without any kernel-side restore.
	 */
	return PCI_ERS_RESULT_RECOVERED;
}

static void fm6000_kdrv_resume(struct pci_dev *pdev) {}

static const struct pci_error_handlers fm6000_kdrv_err_handlers = {
	.error_detected = fm6000_kdrv_error_detected,
	.slot_reset     = fm6000_kdrv_slot_reset,
	.resume         = fm6000_kdrv_resume,
};

static struct pci_driver fm6000_kdrv = {
	.name        = "fm6000_kdrv",
	.id_table    = fm6000_kdrv_ids,
	.probe       = fm6000_kdrv_probe,
	.remove      = fm6000_kdrv_remove,
	.err_handler = &fm6000_kdrv_err_handlers,
};

module_pci_driver(fm6000_kdrv);

MODULE_AUTHOR("NOSaic contributors");
MODULE_DESCRIPTION("Intel FM6000 DMA endpoint driver (Memory Space keeper)");
MODULE_LICENSE("GPL v2");
