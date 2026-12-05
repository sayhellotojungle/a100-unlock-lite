/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef A100_UNLOCK_PCIE_H
#define A100_UNLOCK_PCIE_H

#include <linux/types.h>

struct pci_dev;
struct gu_write_table;

/*
 * PCIe policy of one card, as the recipe table fills it in and the module
 * parameters narrow it.
 *
 * Split out of struct gu_family so main.c can pass a per-card view: it zeroes
 * link_speed or bar1 on one card without editing the const recipe another card
 * shares. An empty or zero member means "this recipe does not ask for that
 * step", which is how the A100 80GB PCIe recipe keeps the link and the BARs
 * exactly as the board firmware left them: relink NULL, bar1 NULL, link_speed
 * 0. Both entry points return immediately on such a policy.
 *
 *  relink     the Gen2 strap shadows, applied while the boot transaction still
 *             holds the PLMs. NULL leaves the card's own strap state alone.
 *  boot_gen   the generation the boot transaction retrains to while applying
 *             those shadows (2 for the CMP: the floor the reference bring-up
 *             verified). 0 retrains nothing, which is what the A100 recipe wants.
 *             Narrowing a CMP's ask to pcie_gen=0 does not clear this one: it
 *             clears link_speed, so the ladder is what goes away, and the card
 *             still gets the strap shadows and the Gen2 retrain. The recipe
 *             treats that baseline as part of bring-up, not as part of the ask,
 *             and a100-config reports it separately for that reason (its boot
 *             bucket, not its link bucket).
 *  link_speed what the runtime ladder should aim at, 3 or 4. Two and zero mean
 *             "no ladder": the card stays on the boot baseline. The card's own
 *             LNKCAP2 fuse vector is the ceiling either way, so asking for
 *             Gen4 on a card whose speed fuses were never cleared is a log
 *             line and not a failure. The split from boot_gen is deliberate:
 *             RM's own PCIe init rewrites LINK_CONFIG_0 back to Gen2 after the
 *             boot transaction, so the aim above Gen2 only counts when it is
 *             applied after that, by the runtime layer.
 *  walks      how many walks of the ladder (1 + cmp_pcie_retries upstream).
 *  replay_e1  replay the PHY-init block the CMP VBIOS suppresses. Off, the
 *             ladder only moves the rate fields, which is enough for Gen3.
 *  bar1       the XVE decoder writes that advertise the large BAR1 sizes.
 */
struct gu_pcie_policy {
	const struct gu_write_table *relink;
	unsigned char boot_gen;
	unsigned char link_speed;
	unsigned int walks;
	bool replay_e1;
	const struct gu_write_table *bar1;
};

/* The two tables the recipes point at, exported so the recipe table and the
 * diagnostics name one copy of each. */
extern const struct gu_write_table gu_pcie_gen2_straps;
extern const struct gu_write_table gu_pcie_bar1_decoder;

/* The two generations beyond the card's own baseline that a policy can name. */
#define GU_LINK_GEN_MIN		2	/* the floor cmpunlocker verified on this card */
#define GU_LINK_GEN_MAX		4	/* nothing above this has an encoding to write */

/*
 * Gen2 floor, for the boot transaction: apply the strap-shadow table and
 * retrain to link_speed (which is 2). bar/len map BAR0 from offset 0 and must
 * cover 0x90000, the window the reference implementation ioremap()s.
 * *achieved receives the generation the link ended up at, 0 when nothing
 * named one. Not a judgement: the caller reports the link, LnkSta is.
 */
int gu_pcie_relink(struct pci_dev *pdev, void __iomem *bar, resource_size_t len,
		   const struct gu_pcie_policy *policy, unsigned int *achieved);

/*
 * The Gen3 -> E1 -> target ladder, for the runtime layer to call once the
 * nvidia driver's devinit has run: RM rewrites LINK_CONFIG_0 back to Gen2
 * during its own PCIe init, so the writes that matter have to come after it
 * (see the header comment in pcie.c on why the boot-time placement was tried
 * and does not work). Returns 0 when the link reached the card's ceiling,
 * -ETIMEDOUT when it settled lower, and the link it did reach in *achieved.
 */
int gu_pcie_gen_up(struct pci_dev *pdev, void __iomem *bar, resource_size_t len,
		   const struct gu_pcie_policy *policy, unsigned int *achieved);

/*
 * Advertise the large BAR1 sizes through the XVE decoder and grow BAR1 to the
 * largest size the bridge window still fits. Peer mappings and GPUDirect
 * Storage reach a card's framebuffer through BAR1, so BAR1 smaller than the
 * framebuffer is the wall those two features die at; fb_bytes is what the
 * caller decoded for this card, or 0 when it does not know yet.
 * enable=0 reports the current size through *new_len without moving anything.
 */
int gu_pcie_bar1_resize(struct pci_dev *pdev, void __iomem *bar, resource_size_t len,
			const struct gu_pcie_policy *policy, bool enable,
			u64 fb_bytes, resource_size_t *new_len);

#endif /* A100_UNLOCK_PCIE_H */
