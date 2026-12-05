/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * a100_unlock runtime layer - public contract.
 *
 * The symbols here are the only interface between the runtime layer
 * (runtime/mclk.c, runtime/hbm.c, runtime/gate.c) and the core of the module
 * (main.c, unlock.c, ...). The core owns the PCI driver and the unlock
 * transaction; the runtime layer only ever touches BAR0 while the nvidia
 * driver is bound and the device is accessible.
 *
 * Derived from gpu-unlock 3.0.0-beta (GPL-2.0-only) and cmpunlocker
 * (GPL-2.0-only).
 */
#ifndef A100_RUNTIME_API_H
#define A100_RUNTIME_API_H

#include <linux/pci.h>

struct gu_pcie_policy;	/* pcie.h; this layer only ever hands it back to pcie.c */

int  a100_runtime_init(void);
void a100_runtime_exit(void);
/*
 * a100_runtime_add() - attach the runtime layer to one unlocked card.
 * @pdev:  the card, unbound from any driver at the call site
 * @pcie:  the card's own PCIe policy, i.e. the writable family copy the core
 *         already narrowed with pcie_gen= and bar1=
 *
 * Called once per card, by the core, after its boot transaction succeeded. The
 * pointer is not copied and not written: it must stay valid and unmodified for
 * as long as the card is registered, which is what main.c's per-card family
 * copy guarantees. NULL means "this card has no PCIe ask at all". A failure is
 * not fatal to the unlock; it is returned, not logged twice.
 */
int  a100_runtime_add(struct pci_dev *pdev, const struct gu_pcie_policy *pcie);
void a100_runtime_remove(struct pci_dev *pdev);

/*
 * Tell the runtime layer whether this card's FP64/ECC/P2P overrides survived an
 * S3 resume. The core's PM_POST_SUSPEND path calls it with true when the
 * post-resume re-unlock failed (typically -EBUSY because the nvidia driver
 * restored GSP first, see main.c), and with false on success. It only feeds the
 * resume_lost field of the sysfs status line so the failure is not silent. Safe
 * to call for a card the runtime layer does not know (no-op).
 */
void a100_runtime_resume_lost(struct pci_dev *pdev, bool lost);

/*
 * Module parameters. Defined by main.c with module_param(); read by the
 * runtime layer on every poll, so changing them at runtime takes effect
 * without a reload.
 *
 *   a100_mclk_ndiv      HBM PLL NDIV override. 0 = do not override.
 *                       Valid override range is 30..80 (see A100_NDIV_MIN /
 *                       A100_NDIV_MAX). Applied once the card is bound to
 *                       nvidia and the GSP/GFW firmware is up.
 *   a100_hbm_idle_ms    Quiet time before the HBM clock is dropped.
 *                       0 = HBM idle governor disabled. Default 0: an
 *                       unconfigured module load never writes the clock -
 *                       the governor (and with it every idle clock write)
 *                       is opt-in.
 *   a100_hbm_idle_ndiv  NDIV used while idle. Default 20.
 */
extern int  a100_mclk_ndiv;      /* 0 = 不覆盖；30..80 合法 */
extern int  a100_hbm_idle_ms;    /* 0 = 关闭；默认 30000 */
extern int  a100_hbm_idle_ndiv;  /* 空闲目标 NDIV；默认 20 */

#endif /* A100_RUNTIME_API_H */
