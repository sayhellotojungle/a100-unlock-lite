/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef A100_UNLOCK_DEVICE_H
#define A100_UNLOCK_DEVICE_H

#include "cmp170hx.h"

struct pci_dev;
struct gu_card;
struct gu_family;

/* Resolved once during enumeration. The coordinator owns the PCI reference.
 * Firmware files and launch procedure come from recipe->family. Round-scoped
 * firmware assets are never stored here.
 *
 * family is a writable copy of recipe->family that main.c refreshes before
 * every transaction: the fma, sm_reconfig, p2p and ecc module parameters
 * decide there which of the recipe's tables actually run, and pcie_gen and bar1
 * zero the PCIe ask. The copy lets one card be narrowed without touching the
 * const table another card may share.
 *
 * The cmp_* fields are the CMP 170HX geometry contract, and they go both ways.
 * In, main.c copies what the operator asked for (cmp170hx_geometry= and the
 * explicit pair). Out, the transaction records what the card's own registers
 * said and what it therefore wrote, so main.c can retry one step down the
 * ladder and the sysfs status line can say which geometry this boot is running.
 * Zeroed by prepare_family(); a card that is not a CMP leaves all of them
 * untouched. */
struct gu_device {
	struct pci_dev *pdev;
	const struct gu_card *recipe;
	struct gu_family *family;
	bool ecc_forced; /* ecc=2: write the ECC recipe even when InfoROM declines */
	const char *cmp_policy; /* cmp170hx_geometry=: auto, off, 40, 64, 80 */
	u32 cmp_cfg1, cmp_range; /* cmp170hx_cfg1= / cmp170hx_range= */
	const struct cmp_geometry *cmp_geometry; /* what was written, NULL = none */
	struct cmp_geometry cmp_chosen; /* storage for an operator pair */
	bool cmp_booter_timeout; /* the Booter never halted: try the step down */
};

#endif
