/* SPDX-License-Identifier: GPL-2.0-only
 *
 * PCIe link bring-up and BAR1 resize for the CMP 170HX.
 *
 * Derived from cmpunlocker (GPL-2.0-only) driver/dynfb/hooks/nv_gen4.c, whose
 * Gen2 floor is cmpunlocker commit 2d10f891's pcie-gen2.patch as confirmed on
 * hardware by the driverless refire chain. gpu-unlock 3.0.0-beta's pcie.c is
 * the source of the BAR1 resize mechanics. What that file does *not* contain
 * is any of the Gen4 ladder: its GA100 relink table stops at Gen2, because it
 * is the table the A100 never needed to go past.
 *
 *
 * WHY THIS RUNS AFTER THE DRIVER, NOT DURING THE BOOT TRANSACTION
 *
 * cmpunlocker tried the GSP-bootstrap copy first and it does not work
 * (nv_gen4.c:28-33): "RM's own PCIe init rewrites LINK_CONFIG_0 back to Gen2
 * afterwards, so nv.c entered with CYA_0 already holding the E1 value
 * (0x060711b2) and the rate field back at Gen2, and the pass that mattered
 * replayed nothing." The verified placement is driver post-init, which for a
 * standalone module means the runtime layer: after the nvidia driver owns the
 * card, behind the BAR0 access gate in runtime/gate.c. gu_pcie_gen_up() is
 * therefore called from there, not from the boot transaction.
 *
 * The boot transaction still gets one job, gu_pcie_relink(): put the card on
 * the Gen2 baseline before the driver ever loads, for the case where no nvidia
 * driver binds at all. It does exactly nothing when the recipe asks for no
 * generation, which is how the two converted A100 80GB PCIe cards in a mixed
 * machine keep the link and the BARs the board firmware gave them.
 *
 *
 * WHY THE CARD'S OWN FUSES DECIDE THE TARGET
 *
 * The Supported Link Speeds Vector of the card's LNKCAP2 comes from the PCIe
 * speed fuse group, and it separates the cards that may be pushed from the
 * cards that may not without a card table (nv_gen4.c:41-50, measured on the
 * bench: soft-unlocked cards report 0x00000006, Gen1/Gen2 only; a card with
 * that fuse group cleared reports 0x0180001e). A card that reports Gen2 is left
 * on Gen2 whatever the operator asked for, which is also what keeps a mixed box
 * serving both kinds of card from one build.
 *
 * The config-space word is read, not the BAR0 shadow at 0x880a4: sysfs refuses
 * to map resource0 while the driver owns the BAR, and the config-space value is
 * the one the rest of the link sees anyway.
 */
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/log2.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/timekeeping.h>

#include "pcie.h"
#include "recipes.h"
#include "registers.h"

/* Poll budget. cmpunlocker's nv_gen4.c:95-100 polls every 50 ms and gives the
 * Gen3 rung 600 ms on the reasoning that a retrain aimed at Gen3 runs no
 * equalisation handshake. Neither half of that survived the first hardware run
 * of this ladder. The budget: the first run could not tell "the link never
 * moved" from "the link moved and something moved it back", because a push-back
 * faster than 50 ms is invisible at 50 ms, so the polls are 10 ms apart and the
 * highest speed seen anywhere in a walk is reported. The duration: a speed
 * change to 8 GT/s is an equalised speed change, so a rung that aims above where
 * the link stands gets the same budget as the target rather than the reference's
 * shorter one. Both are upper bounds: a retrain that lands usually lands in the
 * first poll or two. */
#define GU_RETRAIN_POLL_MS	10
#define GU_RETRAIN_POLLS_TRAIN	10	/* 100 ms: wait out a training already in progress */
#define GU_RETRAIN_POLLS_GEN3	200
#define GU_RETRAIN_POLLS_TARGET	200
#define GU_RETRAIN_POLLS_GEN2	200	/* 2 s; the patch this came from used 20 x 100 ms */
#define GU_WALK_SETTLE_MS	250	/* let the Gen3 rung sit before aiming above it */
#define GU_E1_SETTLE_MS		100	/* let the PHY settle after the E1 block */
/* The strap shadow latches after the write burst, so the retrain that has to act on
 * them waits this long first (gpu-unlock's GU_RELINK_SETTLE_MS). */
#define GU_STRAP_LATCH_MS	200
#define GU_BAR0_LINK_MAP	0x90000u	/* the window the reference ioremap()s */

/* BAR0 offsets and fields the ladder needs beyond the recipe table's names.
 * Names follow cmpunlocker's, and the two encodings that are easy to get wrong
 * are marked: LINK_CONFIG_0[19:18] is REVERSE encoded (0 = Gen4) while
 * PL_LINK_RATE[19:16] and LNKCTL2's target speed are FORWARD encoded. Writing
 * 2 into the LINK_CONFIG field to "ask for Gen4" pins the link at Gen2, which
 * is what an A100 register dump looks like it says at a glance (nv_gen4.c:22). */
#define GU_XP_LC0_RATE_MASK		0x000c0000u
#define GU_XP_LC0_RATE_SHIFT		18
/* Phase A clears [20:18] and sets bit 22 along with the Gen3 code; the field
 * meanings beyond the rate are the A100 DevInit state being replayed. */
#define GU_XP_LC0_ASK_G3_MASK		0x001c0000u
#define GU_XP_LC0_ASK_G3_VALUE		((1u << GU_XP_LC0_RATE_SHIFT) | 0x00400000u)
#define GU_XP_LC0_LTSSM_MASK		0x0000001fu
#define GU_XP_LC0_LTSSM_RESTART		0x00000001u
#define GU_XP_CYA0_DIS_G2		(1u << 2)
#define GU_XP_CYA0_DIS_G3		(1u << 3)
/* The delta between the VBIOS value (0x060731b2) and what A100's DevInit leaves
 * (0x060711b2). Re-arming it is what gives a repeated E1 replay an edge: without
 * it the second pass writes back the word it just read (nv_gen4.c:88-93). */
#define GU_XP_CYA0_PHY_INIT_EDGE	(1u << 13)
#define GU_XP_CYA0_A100			0x060711b2u
#define GU_XP_PLRATE_SPEED_MASK		0x000f0000u
#define GU_XP_PLRATE_SPEED_SHIFT	16
#define GU_XP_PLRATE_GEN2		0x00240036u
#define GU_XP_PLRATE_GEN4		0x00040036u
#define GU_XP_DLMGR_TAKE		(1u << 2)
#define GU_XVE_OVR_GEN2_CLAMP		0x00000006u	/* what the booter leaves */
#define GU_XVE_OVR_OPEN			0x00000008u	/* what gets the clamp off */
#define GU_XVE_LCTL2_SPEED_MASK		0x0000000fu
#define GU_XVE_HIER_GEN3_HINT		(1u << 12)
#define GU_XP_EQ_CONFIG_4_GEN4		0x00000014u
#define GU_XP_EQ_CONFIG_0_MASK		0x0000003fu
#define GU_XP_EQ_CONFIG_0_GEN4		0x00000006u
/* Secondary PCIe Express capability (ID 0x19) + Link Control 3, whose bit 1 is
 * "Perform Equalization". Not in every kernel's pci_regs.h, so spelled out. */
#define GU_SECPCI_LINK_CTRL3		0x04
#define GU_LNKCTL3_PERFORM_EQ		(1u << 1)
#define GU_LINKSTA_SPEED(sta)		((sta) & PCI_EXP_LNKSTA_CLS)

static bool inaccessible(u32 value)
{
	return value == ~0u || (value & 0xffff0000u) == 0xbadf0000u;
}

static bool bar_ok(resource_size_t len)
{
	return len >= GU_BAR0_LINK_MAP;
}

/* ------------------------------------------------------------------ *
 * Config space: what the link actually does
 * ------------------------------------------------------------------ */

/*
 * Read both ends' LnkSta. Returns the speed of the slower end, 0 when no end
 * has named a speed, or -1 when the card's own config space would not answer.
 *
 * The all-ones handling is not cosmetic. pcie_capability_read_word() reports
 * success for an all-ones read, which is what a port does for the few hundred
 * milliseconds a retrain takes, and 0xf in the speed field satisfies every
 * ">= gen" test in this file: cmpunlocker caught a walk declaring the rung
 * reached while the link was still in Recovery, then aiming the rate fields at
 * an encoding that has no value above Gen4 (nv_gen4.c:178-190).
 */
static int link_now(struct pci_dev *pdev, struct pci_dev *bridge, u16 *ep,
		    u16 *up)
{
	u16 mine = 0xffff, theirs = 0xffff;
	int speed;

	if (pcie_capability_read_word(pdev, PCI_EXP_LNKSTA, &mine))
		return -1;
	/* A port that does not answer is not a port that reported a slower
	 * speed: it is left out of the answer and marked in the log instead. */
	if (pcie_capability_read_word(bridge, PCI_EXP_LNKSTA, &theirs))
		theirs = 0xffff;

	if (ep)
		*ep = mine;
	if (up)
		*up = theirs;
	if (mine == 0xffff)
		return 0;

	speed = GU_LINKSTA_SPEED(mine);
	if (theirs != 0xffff && GU_LINKSTA_SPEED(theirs) < speed)
		speed = GU_LINKSTA_SPEED(theirs);
	return speed;
}

/* Highest generation in the Supported Link Speeds Vector, bits [7:1]. Zero when
 * the word cannot be read, which is not the same as "Gen1 only". */
static unsigned int advertised_gen(struct pci_dev *dev)
{
	u32 cap2 = 0;
	unsigned int vector, gen = 0;

	if (pcie_capability_read_dword(dev, PCI_EXP_LNKCAP2, &cap2) || !cap2)
		return 0;
	vector = (cap2 >> 1) & 0xf;
	for (gen = 0; gen < 4 && (vector & (1u << gen)); gen++)
		;
	return gen;
}

/* Ask for the 16 GT/s equalisation process to run on the next speed change.
 * Both ends, and twice per walk: the Gen3 retrain can consume the request
 * before the aim at the target gets to use it (nv_gen4.c:509-513).
 *
 * The write is not read back here because on this card there is nothing to read:
 * a raw config-space dump of the card's Secondary PCIe capability at 0x900 shows
 * LnkCtl3 at 0x904 reading 0x00000000, and it reads 0 immediately after a write
 * of 0x1 as well as after 0x2, so the word is not implemented as writable rather
 * than merely self-clearing. The card cannot be asked, at any time, on this
 * machine. The port's same word does accept writes, and lnkctl3= and
 * port_lnkctl3= on the ladder's lines report both after the fact; a request bit
 * still standing there at the end of a walk is a request nothing consumed.
 * Nothing in this file can distinguish that from "never asked", which is why the
 * words are printed instead of interpreted. */
static void request_equalization(struct pci_dev *dev)
{
	int pos = pci_find_ext_capability(dev, PCI_EXT_CAP_ID_SECPCI);
	u32 lc3;

	if (!pos)
		return;
	if (pci_read_config_dword(dev, pos + GU_SECPCI_LINK_CTRL3, &lc3))
		return;
	pci_write_config_dword(dev, pos + GU_SECPCI_LINK_CTRL3,
			       lc3 | GU_LNKCTL3_PERFORM_EQ);
}

/* The raw LnkSta2 word of one end, 0 where it cannot be read.
 *
 * Reported on the lines that say a rung was refused, because the two things that
 * produce an identical refusal say different things about the board and about
 * this module. A link that never began the equalisation handshake leaves LnkSta2
 * where it was, which points at the rate fields and the presets written here; a
 * link that began the handshake and failed points at the slot, the retimers and
 * whether the presets are adequate for the length of lane. The first hardware
 * run of this ladder could not make that distinction afterwards - the only
 * LnkSta2 readings of that boot were taken long after the walk, by which time
 * the driver's own link management had written these registers too - which is
 * why the word is printed at the refusal. lspci(8) names these bits on the same
 * machine, in the line it prints as LnkSta2. */
static u16 linksta2(struct pci_dev *dev)
{
	u16 v = 0;

	if (pcie_capability_read_word(dev, PCI_EXP_LNKSTA2, &v))
		return 0;
	return v;
}

/* The raw LnkCtl2 word of one end, 0 where it cannot be read: the target speed
 * this end is asking for, after every writer has had it. retrain_to() writes it
 * on both ends and the driver's own link management writes the same word, so a
 * refusal line that does not quote it can be read as "the ask was never made" or
 * as "the ask was made and the link refused it". lspci(8) prints the same word
 * and names the field Target Link Speed; a value of 0 there reads as "Unknown". */
static u16 lnkctl2(struct pci_dev *dev)
{
	u16 v = 0;

	if (pcie_capability_read_word(dev, PCI_EXP_LNKCTL2, &v))
		return 0;
	return v;
}

/* The Link Control 3 word of one end, 0 where there is no Secondary PCIe
 * capability to read it from. Its bit 1 is Perform Equalization: the request
 * this file makes before every retrain, and the register the equalisation phase
 * consumes. Read back after the write because request_equalization() cannot tell
 * a capability the device does not implement from a write the device dropped,
 * and those two are the difference between "this link cannot equalise" and "we
 * did not ask it to". lspci(8) names the bit PerformEqu. */
static u32 lnkctl3(struct pci_dev *dev)
{
	int pos = pci_find_ext_capability(dev, PCI_EXT_CAP_ID_SECPCI);
	u32 v = 0;

	if (!pos || pci_read_config_dword(dev, pos + GU_SECPCI_LINK_CTRL3, &v))
		return 0;
	return v;
}

/* The card's link policy as the PL block holds it now. The override words exist only
 * through BAR0: config space shows none of them, so a ladder that reads only config
 * space cannot tell "this card has no 8 GT/s to offer" from "this card's overrides
 * were not in place when the retrain ran". The vector is the supported-speed word the
 * reference gates its ask on, read at the ask rather than after it. Printed on the
 * lines that describe an ask.
 */
struct gu_link_straps {
	u32 cap2;
	u32 vsec;
	u32 ovr0;
	u32 val0;
	u32 ovr3;
	u32 val3;
	u32 opt_gen23;
	u32 opt_magic;
};

static void read_straps(void __iomem *bar, struct gu_link_straps *s)
{
	s->cap2 = readl(bar + GU_XVE_LINK_CAP_2_OFFSET);
	s->vsec = readl(bar + GU_XVE_VSEC_HIERARCHY_OFFSET);
	s->ovr0 = readl(bar + GU_XP3G_OVR(0));
	s->val0 = readl(bar + GU_XP3G_VAL(0));
	s->ovr3 = readl(bar + GU_XP3G_OVR(3));
	s->val3 = readl(bar + GU_XP3G_VAL(3));
	s->opt_gen23 = readl(bar + GU_OPT_PCIE_GEN23_OFFSET);
	s->opt_magic = readl(bar + GU_OPT_PCIE_MAGIC_OFFSET);
}

#define GU_STRAP_FMT "cap2mmio=%#x vsec=%#x xp3g_ovr0=%#x xp3g_val0=%#x xp3g_ovr3=%#x xp3g_val3=%#x opt_gen23=%#x opt_magic=%#x\n"
#define GU_STRAP_ARGS(s) (s)->cap2, (s)->vsec, (s)->ovr0, (s)->val0, \
			 (s)->ovr3, (s)->val3, (s)->opt_gen23, (s)->opt_magic

/*
 * Whether the card is the only device on the link we are about to retrain.
 *
 * Retrain Link is written to the upstream port, and a retrain drops that whole
 * link: everything riding it loses the bus for as long as Recovery lasts. A
 * switch downstream port is supposed to carry exactly one endpoint, but the
 * aggregate ports real bring-up boxes ship with do not honour that - the
 * development machine this ladder was first walked on has a PEX880xx port whose
 * subordinate carries the CMP *and* the NVMe that holds the root filesystem, so
 * retraining it to chase Gen4 would blackout storage under a live mount.
 *
 * Anything we cannot answer confidently (no subordinate bus at all) is not
 * exclusive: the ladder then leaves the link exactly where the firmware trained
 * it and says so, rather than gambling on a retrain.
 */
static bool link_is_exclusive(struct pci_dev *pdev, struct pci_dev *bridge,
			      unsigned int *siblings)
{
	struct pci_dev *tmp = NULL;
	unsigned int n = 0;

	if (siblings)
		*siblings = 0;
	if (!bridge || !bridge->subordinate)
		return false;
	/* pci_get_device() drops the reference to `from` on each call, so the
	 * only reference that outlives the loop is the one it returns with the
	 * NULL that ends it - which there is none of. */
	while ((tmp = pci_get_device(PCI_ANY_ID, PCI_ANY_ID, tmp)))
		if (tmp->bus == pdev->bus && tmp != pdev)
			n++;
	if (siblings)
		*siblings = n;
	return n == 0;
}

/*
 * Refuse to touch a link the card does not own, and say why in the boot log:
 * the operator has to be able to tell "Gen4 is not reachable on this card" from
 * "Gen4 was not attempted on this card because of its neighbours".
 */
static bool link_guard(struct pci_dev *pdev, struct pci_dev *bridge,
		       const char *stage)
{
	unsigned int siblings = 0;

	if (link_is_exclusive(pdev, bridge, &siblings))
		return true;
	pci_warn(pdev, "a100_unlock: stage=link event=%s-skipped reason=link-not-exclusive siblings=%u bridge=%s; the card keeps the link the firmware trained\n",
		 stage, siblings,
		 bridge ? pci_name(bridge) : "none");
	return false;
}

/*
 * Aim both ends at gen and ask the port to retrain, through config space.
 *
 * Both ends, always: a speed the partner is not asking for is a speed the link
 * will not reach. That is the measured EPYC lesson (nv_gen4.c:64-81) - a pass
 * that raised only the card's own rate fields left the link at 5 GT/s, because
 * the port's LNKCTL2 still said Gen2 and an AMD root port honours what it is
 * told. A PEX880xx switch hides the same one-sided step, which is why the miss
 * went unnoticed on the bench this bring-up was developed on.
 *
 * Retrain Link is set on the port and never on the endpoint, where it is
 * reserved.
 *
 * The one deliberate gap, stated rather than left to be rediscovered: the caller
 * holds the card's pci device lock, which is what the kernel's own retrain path
 * holds, but the port's LNKCTL2/LNKCTL/LNKCTL3 are read-modified-written here
 * without the port's own lock or pci_cfg_access_lock(bridge). What that can cost
 * is a lost update against a concurrent writer of those same words (a hotplug or
 * AER path on the port), not a hang and not a lifetime problem: individual config
 * accesses are serialized by the kernel's accessors, and @bridge stays valid
 * while we hold the child. cmpunlocker's in-driver hook had the same shape - the
 * RM API lock excluded the GPU, never the port - so this matches the
 * implementation this sequence was measured on rather than the kernel's own
 * convention. pci_cfg_access_lock(bridge) is the native fix; it is not taken
 * because its lock order against our device lock is a question worth settling on
 * its own, not in a passing edit.
 *
 * @peak, when given, takes the highest speed seen anywhere in this poll. It is
 * the field that separates a link that never moved from one that moved and was
 * moved back before the walk's next read; in LnkSta alone those two are the same
 * boot, and on the first hardware run they were not separable.
 */
static int retrain_to(struct pci_dev *pdev, struct pci_dev *bridge,
		      unsigned int gen, unsigned int polls, u16 *ep, u16 *up,
		      unsigned int *peak)
{
	unsigned int pass;
	u16 mine, theirs;
	int ret, speed;

	/* Wait out a training already in progress before touching anything. The
	 * kernel's own retrain path does this first, because an RL write that lands
	 * during a training can be swallowed (pcie_retrain_link(), and the
	 * Implementation Note at the end of PCIe r6.1 sec 7.5.3.7). That function is
	 * not exported, so this file reproduces the one property that matters. It is
	 * not hypothetical: the ladder sets RL more than once within a few hundred
	 * ms, and pcie_bwctrl is bound to the port above the card and can set it at
	 * any time. Doing this before the target-speed writes means a
	 * pcie_set_target_speed() landing here has its own value overwritten by ours,
	 * rather than overwriting ours on the way to its RL write. */
	for (pass = 0; pass < GU_RETRAIN_POLLS_TRAIN; pass++) {
		u16 sta;

		if (pcie_capability_read_word(bridge, PCI_EXP_LNKSTA, &sta))
			break;	/* config space gone: the poll below reports it */
		if (!(sta & PCI_EXP_LNKSTA_LT))
			break;
		msleep(GU_RETRAIN_POLL_MS);
	}

	ret = pcie_capability_read_word(pdev, PCI_EXP_LNKCTL2, &mine);
	if (!ret)
		ret = pcie_capability_read_word(bridge, PCI_EXP_LNKCTL2, &theirs);
	if (ret)
		return pcibios_err_to_errno(ret);

	/* LNKCTL2 target speed is forward encoded in the four low bits, 1 = Gen1
	 * .. 4 = Gen4. That is the encoding the kernel's own header names
	 * (PCI_EXP_LNKCTL2_TLS is 0x000f, PCI_EXP_LNKCTL2_TLS_16_0GT is 4), the
	 * encoding pcie_bwctrl_select_speed() computes, and the encoding lspci(8)
	 * prints; a reading of the same word taken through the older bits[3:1]
	 * convention would ask for one generation less than intended, silently. */
	mine = (mine & ~PCI_EXP_LNKCTL2_TLS) | (u16)gen;
	theirs = (theirs & ~PCI_EXP_LNKCTL2_TLS) | (u16)gen;
	ret = pcie_capability_write_word(pdev, PCI_EXP_LNKCTL2, mine);
	if (!ret)
		ret = pcie_capability_write_word(bridge, PCI_EXP_LNKCTL2, theirs);
	if (ret)
		return pcibios_err_to_errno(ret);

	/* Read the ask back while it can still be attributed to this write, and
	 * while only one config write separates it from the Retrain Link below. On
	 * this machine the port's LNKCTL2 belongs to pcie_bwctrl, which is bound to
	 * the port, and the value found there after the first hardware run was 0xc -
	 * outside the 1..6 range pcie_valid_speed() accepts, so not a value this file
	 * wrote. Without this readback, "the port was asking for gen N when RL was
	 * set" is an assumption; a speed change is only possible for a speed both
	 * ends are asking for, so an ask that is not in place makes the rung's
	 * refusal meaningless as evidence about the slot. The refusal lines report
	 * these same words again at the end of the poll, which is a different
	 * reading, taken after anything could have had them. */
	if (!pcie_capability_read_word(pdev, PCI_EXP_LNKCTL2, &mine) &&
	    !pcie_capability_read_word(bridge, PCI_EXP_LNKCTL2, &theirs)) {
		if ((mine & PCI_EXP_LNKCTL2_TLS) != (u16)gen ||
		    (theirs & PCI_EXP_LNKCTL2_TLS) != (u16)gen)
			dev_warn(&pdev->dev, "a100_unlock: stage=link event=ask-refused want=gen%u card_lnkctl2=%#x port_lnkctl2=%#x\n",
				 gen, mine, theirs);
	}

	ret = pcie_capability_read_word(bridge, PCI_EXP_LNKCTL, &theirs);
	if (!ret)
		ret = pcie_capability_write_word(bridge, PCI_EXP_LNKCTL,
						 theirs | PCI_EXP_LNKCTL_RL);
	if (ret)
		return pcibios_err_to_errno(ret);

	for (pass = 0; pass < polls; pass++) {
		msleep(GU_RETRAIN_POLL_MS);
		speed = link_now(pdev, bridge, ep, up);
		if (speed < 0)
			continue;	/* config space briefly gone: keep polling */
		if (peak && speed > 0 && (unsigned int)speed > *peak)
			*peak = speed;
		if ((unsigned int)speed >= gen)
			return speed;
	}
	speed = link_now(pdev, bridge, ep, up);
	if (speed > 0 && peak && (unsigned int)speed > *peak)
		*peak = speed;
	return speed;
}

/*
 * Bring the link to rest on a speed it has already been seen to train at both
 * ends. The card's own rate fields go there too, not only both ends' target
 * speed, so a later retrain is not left chasing a speed this link has shown it
 * cannot hold (nv_gen4.c:295-318). speed is 2..4; the caller clamps.
 *
 * @bar is trusted to reach the registers named here: gu_pcie_gen_up() checks the
 * mapping once, before the first rung, and these helpers do not re-check a
 * property that cannot change underneath a walk holding the device lock.
 */
static int link_settle(struct pci_dev *pdev, struct pci_dev *bridge,
		       void __iomem *bar, unsigned int speed,
		       u16 *ep, u16 *up, unsigned int *peak)
{
	writel((readl(bar + GU_XP_PL_LINK_RATE_OFFSET) & ~GU_XP_PLRATE_SPEED_MASK) |
	       (((speed & 0xf) << GU_XP_PLRATE_SPEED_SHIFT) & GU_XP_PLRATE_SPEED_MASK),
	       bar + GU_XP_PL_LINK_RATE_OFFSET);
	writel((readl(bar + GU_XP_LINK_CONFIG_0_OFFSET) & ~GU_XP_LC0_RATE_MASK) |
	       (((GU_LINK_GEN_MAX - speed) << GU_XP_LC0_RATE_SHIFT) &
		GU_XP_LC0_RATE_MASK),
	       bar + GU_XP_LINK_CONFIG_0_OFFSET);
	return retrain_to(pdev, bridge, speed, GU_RETRAIN_POLLS_GEN3, ep, up, peak);
}

/* ------------------------------------------------------------------ *
 * Phase A: the Gen3 step (nv_gen4.c:323-384)
 *
 * Nothing above Gen2 trains from 5 GT/s, so the card's own rate fields go to
 * Gen3 and the LTSSM is taken through Recovery. By the end of it the PHY is
 * running and the E1 block has something to work on. The card's link policy is
 * applied again first, because the driver's devinit rewrote it after the boot
 * transaction had it.
 * ------------------------------------------------------------------ */

/* The two equalisation preset words A100's DevInit leaves behind, which the E1
 * block replays and the CMP VBIOS's PCIe table does not carry
 * (nv_gen4.c:561-573). */
static void program_eq_presets(void __iomem *bar)
{
	u32 v = readl(bar + GU_XP_CE0_OFFSET);

	writel(GU_XP_EQ_CONFIG_4_GEN4, bar + GU_XP_CE4_OFFSET);
	writel((v & ~GU_XP_EQ_CONFIG_0_MASK) | GU_XP_EQ_CONFIG_0_GEN4,
	       bar + GU_XP_CE0_OFFSET);
}

/* The E1 block: the PHY-init the CMP's own VBIOS suppresses, written as A100's
 * DevInit leaves it (nv_gen4.c:561-573). CYA_0 going to the A100 word is the act
 * of running it: the VBIOS value and the post-init value differ in exactly the
 * PHY-init edge bit, so re-arming that bit first is what makes a replay an edge
 * rather than a restate. The rate narrowing is per ask and not part of it. */
static void phy_init_replay(void __iomem *bar, unsigned int target)
{
	unsigned int rate = target >= 4 ? 0 : 1;	/* LINK_CONFIG_0, reverse */
	u32 v;

	program_eq_presets(bar);
	writel(GU_XP_CYA0_A100, bar + GU_XP_CYA_0_OFFSET);
	writel(GU_XP_PLRATE_GEN4, bar + GU_XP_PL_LINK_RATE_OFFSET);
	v = readl(bar + GU_XP_LINK_CONFIG_0_OFFSET);
	writel((v & ~GU_XP_LC0_RATE_MASK) |
	       (rate << GU_XP_LC0_RATE_SHIFT), bar + GU_XP_LINK_CONFIG_0_OFFSET);
	writel(0x00001001u, bar + GU_XVE_VSEC_HIERARCHY_OFFSET);
}

static void phase_a_gen3_step(struct pci_dev *pdev, void __iomem *bar,
			      resource_size_t len)
{
	struct gu_link_straps s;
	unsigned int poll;
	u32 v, dlmgr;

	/* The driver's devinit rewrites these shadows, so the policy goes in again
	 * here, immediately before the retrain that has to act on it. An entry the
	 * driver took back is reported by gu_host_writes() itself. */
	gu_host_writes(&pdev->dev, bar, len, &gu_pcie_gen2_straps, "link-rearm");
	msleep(GU_STRAP_LATCH_MS);

	/* The presets go in before the retrain this function starts, and not only in
	 * the E1 block that follows it. On the first hardware run of this ladder the
	 * aim at Gen3 was refused twice with the rate fields and the clamp
	 * demonstrably programmed (the readbacks on the phase-a line are the
	 * evidence), while the block that owned these two words sits behind the rung
	 * those words are needed to reach: the walk printed no phase-b line at all,
	 * so the presets were never written on a boot that asked for Gen4. A rung at
	 * 8 GT/s is an equalised rung, so the presets belong to the first ask. */
	program_eq_presets(bar);

	/* cmpunlocker's exact pair: set 11 and 13, clear 12, 14, 31 and 30. The
	 * set bits must not appear in the clear mask, or the write clears what it
	 * immediately asked for. */
	v = readl(bar + GU_XVE_PRIV_MISC_1_OFFSET);
	writel((v | ((1u << 11) | (1u << 13))) &
	       ~((1u << 12) | (1u << 14) | 0xc0000000u),
	       bar + GU_XVE_PRIV_MISC_1_OFFSET);
	writel(readl(bar + GU_XP_CYA_0_OFFSET) & ~(GU_XP_CYA0_DIS_G2 |
						   GU_XP_CYA0_DIS_G3),
	       bar + GU_XP_CYA_0_OFFSET);
	writel((readl(bar + GU_XVE_LINK_CTRL_2_OFFSET) & ~GU_XVE_LCTL2_SPEED_MASK) | 3,
	       bar + GU_XVE_LINK_CTRL_2_OFFSET);
	writel((readl(bar + GU_XP_PL_LINK_RATE_OFFSET) & ~GU_XP_PLRATE_SPEED_MASK) |
	       (3u << GU_XP_PLRATE_SPEED_SHIFT), bar + GU_XP_PL_LINK_RATE_OFFSET);
	writel(readl(bar + GU_XVE_VSEC_HIERARCHY_OFFSET) | GU_XVE_HIER_GEN3_HINT,
	       bar + GU_XVE_VSEC_HIERARCHY_OFFSET);
	/* REVERSE encoded: clearing [20:18] and setting bit 18 asks for Gen3.
	 * Putting 2 in this field to "ask for Gen4" pins the link at Gen2. */
	writel((readl(bar + GU_XP_LINK_CONFIG_0_OFFSET) & ~GU_XP_LC0_ASK_G3_MASK) |
	       GU_XP_LC0_ASK_G3_VALUE, bar + GU_XP_LINK_CONFIG_0_OFFSET);

	/* Take the LTSSM away and hand it back; DL_MGR and the LTSSM field are
	 * read back rather than trusted. */
	dlmgr = readl(bar + GU_XP_DLMGR_OFFSET);
	writel(dlmgr | GU_XP_DLMGR_TAKE, bar + GU_XP_DLMGR_OFFSET);
	v = ~0u;
	for (poll = 0; poll < 200; poll++) {
		v = readl(bar + GU_XP_LINK_CONFIG_0_OFFSET);
		if (!(v & GU_XP_LC0_LTSSM_MASK) || inaccessible(v))
			break;
		msleep(1);
	}
	if (!inaccessible(v) && !(v & GU_XP_LC0_LTSSM_MASK)) {
		writel((v & ~0xf) | GU_XP_LC0_LTSSM_RESTART,
		       bar + GU_XP_LINK_CONFIG_0_OFFSET);
		for (poll = 0; poll < 200; poll++) {
			v = readl(bar + GU_XP_LINK_CONFIG_0_OFFSET);
			if (!(v & GU_XP_LC0_LTSSM_MASK) || inaccessible(v))
				break;
			msleep(1);
		}
	}
	if (!inaccessible(v))
		writel(dlmgr, bar + GU_XP_DLMGR_OFFSET);

	/*
	 * Take the booter's Gen2 clamp off, on every path and not only when the
	 * LTSSM was caught idle. With XVE_OVR still at 6 the PHY is clamped to
	 * 5 GT/s and the Gen3 ask that follows is refused no matter what
	 * LNKCTL2 says at either end: a clamp left in place by a poll that timed
	 * out is the one failure this walk cannot retry out of, and it is the
	 * exact shape of the field report - six identical refusals on a board
	 * whose root port advertises 8 GT/s (nv_gen4.c:375-382).
	 */
	writel(GU_XVE_OVR_OPEN, bar + GU_XVE_OVERRIDE_OFFSET);
	/*
	 * A write that did not stay is a different failure than a rung that was
	 * refused, and the two call for different reactions, so say which one
	 * happened here rather than letting the first one surface as the second.
	 * Every write above went to an XVE or XP register, and this is the one
	 * whose value the walk cannot proceed without: if the override went back
	 * to what it was, the PHY is still clamped and nothing further in this
	 * function had any effect either. Reaching this line from the runtime
	 * layer means the driver's own init has run since the Booter opened these
	 * windows, which is exactly when "did we keep the window" stops being
	 * obvious and starts being worth measuring.
	 */
	v = readl(bar + GU_XVE_OVERRIDE_OFFSET);
	if (v != GU_XVE_OVR_OPEN)
		dev_warn(&pdev->dev, "a100_unlock: stage=link event=priv-refused wrote=%#x readback=%#x\n",
			 GU_XVE_OVR_OPEN, v);
	read_straps(bar, &s);
	dev_info(&pdev->dev, "a100_unlock: stage=link event=phase-a lnkcfg0=%#x cya0=%#x plrate=%#x ovr=%#x " GU_STRAP_FMT,
		 readl(bar + GU_XP_LINK_CONFIG_0_OFFSET),
		 readl(bar + GU_XP_CYA_0_OFFSET),
		 readl(bar + GU_XP_PL_LINK_RATE_OFFSET),
		 readl(bar + GU_XVE_OVERRIDE_OFFSET), GU_STRAP_ARGS(&s));
}

/* ------------------------------------------------------------------ *
 * Phase B: the PHY-init block the CMP VBIOS skips, as A100's DevInit leaves it.
 * Two call sites: early=%u is the one that runs before the first ask, on a card
 * whose own VBIOS never ran this block; early=0 is the replay over a PHY already
 * standing at 8 GT/s, which is the case the reference measured (nv_gen4.c:561).
 * ------------------------------------------------------------------ */
static void phase_b_e1(struct pci_dev *pdev, void __iomem *bar,
		       unsigned int target, bool replay_e1, bool early)
{
	u32 v;

	if (replay_e1) {
		phy_init_replay(bar, target);
	} else {
		unsigned int rate = target >= 4 ? 0 : 1;	/* LINK_CONFIG_0, reverse */

		v = readl(bar + GU_XP_LINK_CONFIG_0_OFFSET);
		writel((v & ~GU_XP_LC0_RATE_MASK) |
		       (rate << GU_XP_LC0_RATE_SHIFT),
		       bar + GU_XP_LINK_CONFIG_0_OFFSET);
	}

	dev_info(&pdev->dev, "a100_unlock: stage=link event=phase-b e1=%u early=%u lnkcfg0=%#x cya0=%#x plrate=%#x ce4=%#x\n",
		 replay_e1, early, readl(bar + GU_XP_LINK_CONFIG_0_OFFSET),
		 readl(bar + GU_XP_CYA_0_OFFSET),
		 readl(bar + GU_XP_PL_LINK_RATE_OFFSET),
		 readl(bar + GU_XP_CE4_OFFSET));
}

/* ------------------------------------------------------------------ *
 * The ladder
 * ------------------------------------------------------------------ */

/*
 * Walk E1 -> Gen3 -> E1 -> target, asking and confirming at both ends, and keep
 * the highest rung the link actually stood on.
 *
 * The first E1 is the difference from the sequence this was ported from:
 * cmpunlocker runs the block after the Gen3 rung because the card it measured had
 * already had its PHY-init run by the A100 VBIOS it carries. A rung is offered by
 * a PHY that was initialised for it, so on a card that never had it the block goes
 * in before the first ask.
 *
 * The fallback is a floor as much as a partial success: a walk that reached
 * 8 GT/s at both ends and was then refused 16 GT/s does not belong on the Gen2
 * recipe, because the board was measured to carry the lower rung and the
 * refusal says nothing about it. Only a walk that never stood above Gen2 lands
 * there (nv_gen4.c:52-62).
 */
static int walk_ladder(struct pci_dev *pdev, struct pci_dev *bridge,
		       void __iomem *bar, resource_size_t len,
		       unsigned int target, unsigned int walks, bool replay_e1,
		       unsigned int started, unsigned int *achieved)
{
	struct gu_link_straps s;
	u16 ep = 0, up = 0;
	unsigned int held = 0, attempt;
	unsigned int partner = advertised_gen(bridge);
	unsigned int peak = 0;
	int trained;

	for (attempt = 1; attempt <= walks; attempt++) {
		if (replay_e1) {
			/* Re-arm the PHY-init edge so the block below is an edge
			 * and not a restate of the word the last pass left. */
			writel(readl(bar + GU_XP_CYA_0_OFFSET) |
			       GU_XP_CYA0_PHY_INIT_EDGE, bar + GU_XP_CYA_0_OFFSET);
			dev_info(&pdev->dev, "a100_unlock: stage=link event=walk attempt=%u/%u cya0 rearmed=%#x\n",
				 attempt, walks,
				 readl(bar + GU_XP_CYA_0_OFFSET));
			phase_b_e1(pdev, bar, target, replay_e1, true);
			msleep(GU_E1_SETTLE_MS);
		}

		phase_a_gen3_step(pdev, bar, len);
		request_equalization(pdev);
		request_equalization(bridge);
		msleep(50);

		trained = retrain_to(pdev, bridge, 3, GU_RETRAIN_POLLS_GEN3, &ep,
				     &up, &peak);
		if (trained < 3) {
			/* found= and peak_gen= say what the walk was given and what it saw;
			 * plrate= is the PHY's own rate field after the refused retrain, which is
			 * how a write that did not stay reads differently from a rung the link
			 * itself refused. The strap words say whether the card had 8 GT/s to
			 * offer at the moment of the refusal. */
			read_straps(bar, &s);
			dev_warn(&pdev->dev, "a100_unlock: stage=link event=rung-refused target=gen%u rung=gen3 found=gen%u peak_gen=gen%u lnksta=%#x plrate=%#x ovr=%#x lnkctl2=%#x lnkctl3=%#x port_lnksta=%#x port_lnkctl2=%#x port_lnkctl3=%#x port_fuses=gen%u lnksta2=%#x port_lnksta2=%#x " GU_STRAP_FMT,
				 target, started, peak, ep,
				 readl(bar + GU_XP_PL_LINK_RATE_OFFSET),
				 readl(bar + GU_XVE_OVERRIDE_OFFSET),
				 lnkctl2(pdev), lnkctl3(pdev), up,
				 lnkctl2(bridge), lnkctl3(bridge), partner,
				 linksta2(pdev), linksta2(bridge),
				 GU_STRAP_ARGS(&s));
			if (trained < 0)
				break;	/* config space gone: not owed a retrain */
			if (partner && partner < 3)
				break;	/* the board does not do 8 GT/s */
			continue;
		}
		/* The link stands on this rung at both ends, and from here the
		 * card has that rung under it. */
		held = trained;
		if ((unsigned int)trained >= target)
			goto done;

		msleep(GU_WALK_SETTLE_MS);
		phase_b_e1(pdev, bar, target, replay_e1, false);
		msleep(GU_E1_SETTLE_MS);

		/* Programming the PHY can drop the link out of Recovery, and
		 * the equalisation the target needs only runs from 8 GT/s. */
		if (link_now(pdev, bridge, &ep, &up) < 3) {
			trained = retrain_to(pdev, bridge, 3, GU_RETRAIN_POLLS_GEN3,
					     &ep, &up, &peak);
			if (trained < 3) {
				dev_warn(&pdev->dev, "a100_unlock: stage=link event=rung-lost target=gen%u rung=gen3 peak_gen=gen%u lnksta=%#x port_lnksta=%#x\n",
					 target, peak, ep, up);
				break;
			}
			held = trained;
		}

		/* Phase C: retrain through config space, because RM reports
		 * NOT_SUPPORTED for a speed its SKU says the GPU cannot do. */
		request_equalization(pdev);
		request_equalization(bridge);
		trained = retrain_to(pdev, bridge, target, GU_RETRAIN_POLLS_TARGET,
				     &ep, &up, &peak);
		if ((unsigned int)trained >= target)
			goto done;
		if (trained < 0) {
			dev_err(&pdev->dev, "a100_unlock: stage=link event=config-space-lost target=gen%u\n",
				target);
			held = 0;
			break;
		}
		if (trained >= 3) {
			/* The link trains, but below the ceiling the fuses allow: the
			 * partner's doing, not something a retry fixes. Fuses say
			 * what a card may do, not what the slot will carry. */
			unsigned int rest = trained > GU_LINK_GEN_MAX ?
					    GU_LINK_GEN_MAX : trained;

			dev_info(&pdev->dev, "a100_unlock: stage=link event=capped target=gen%u trained=gen%d peak_gen=gen%u lnksta=%#x port_lnksta=%#x port_fuses=gen%u\n",
				 target, trained, peak, ep, up, partner);
			trained = link_settle(pdev, bridge, bar, rest, &ep, &up, &peak);
			if (trained >= (int)rest)
				goto done;
			held = 0;
			break;
		}
		dev_info(&pdev->dev, "a100_unlock: stage=link event=nothing-above-gen2 attempt=%u/%u target=gen%u found=gen%u peak_gen=gen%u lnksta=%#x port_lnksta=%#x port_fuses=gen%u lnksta2=%#x port_lnksta2=%#x\n",
			 attempt, walks, target, started, peak, ep, up, partner,
			 linksta2(pdev), linksta2(bridge));
	}

	/* Nothing above Gen2 held on this walk, or the rung came back refused
	 * after an earlier pass had it. Settle on the highest rung that was
	 * really stood on; only a card that never left Gen2 goes back to the
	 * Gen2 recipe. */
	if (held >= 3) {
		/* Clamped for the same reason as the capped branch, and the clamp
		 * matters here in a way it does not there: link_settle() encodes the
		 * speed as a supported-vector bit, so a held above this ladder's
		 * top rung would encode an invalid value. A link standing on a
		 * generation newer than the ladder knows about has already beaten
		 * the ask, so settling it at the top rung and calling that held is
		 * the correct reading - comparing against the unclamped held would
		 * fail and drop the link to Gen2 for having done better than asked. */
		unsigned int rest = held > GU_LINK_GEN_MAX ? GU_LINK_GEN_MAX : held;

		dev_info(&pdev->dev, "a100_unlock: stage=link event=settling target=gen%u held=gen%u lnksta=%#x port_lnksta=%#x\n",
			 target, held, ep, up);
		trained = link_settle(pdev, bridge, bar, rest, &ep, &up, &peak);
		if (trained >= (int)rest)
			goto done;
	}
	/* The floor, and the one thing about it that can cost the operator
	 * something: a card the firmware or the driver had left above Gen2 is
	 * brought down to the recipe's own baseline here. That is deliberate - a
	 * walk that already ran cannot sensibly be left half-programmed, and a
	 * link standing on a known baseline beats one standing on a half-written
	 * strap - but it means a failed ladder can be a downgrade rather than a
	 * no-op. Three fields make that visible from this line alone rather than from a
	 * later read of a link this stage has already moved and the driver's own link
	 * management has rewritten since: found= is the generation the walk started
	 * from, peak_gen= the highest generation seen anywhere during the walk,
	 * trained= where it was left. found= above trained= says the ask cost the card
	 * a rung. peak_gen= above trained= says the link did move and something moved
	 * it down again; peak_gen= equal to found= says it never moved, which is a
	 * different question from a slot that refuses to carry a speed. */
	trained = link_settle(pdev, bridge, bar, GU_LINK_GEN_MIN, &ep, &up, &peak);
	dev_warn(&pdev->dev, "a100_unlock: stage=link event=fallback target=gen%u found=gen%u peak_gen=gen%u trained=gen%d lnksta=%#x port_lnksta=%#x lnksta2=%#x port_lnksta2=%#x\n",
		 target, started, peak, trained, ep, up, linksta2(pdev),
		 linksta2(bridge));
	if (achieved)
		*achieved = trained > 0 ? trained : 0;
	/* -ETIMEDOUT and not 0: the ladder was asked for and did not deliver. The
	 * runtime layer reports the rate and keeps going, and the boot transaction
	 * treats an optional step's failure as an optional step's failure, but
	 * neither of them should read this as a success. */
	if (trained == -1)
		/* link_now()'s "the endpoint's config space did not answer" value, and
		 * pcibios_err_to_errno() passes
		 * a value that is already <= 0 straight through, so returning it
		 * here would reach the log as ret=-1 and be read as -EPERM. Say
		 * what actually happened: the device stopped answering, which is a
		 * different fix from "no rung held" and a different story from
		 * anything the slot did. */
		return -ENODEV;
	return trained < 0 ? pcibios_err_to_errno(trained) : -ETIMEDOUT;

done:
	dev_info(&pdev->dev, "a100_unlock: stage=link event=trained gen=%u lnksta=%#x port_lnksta=%#x\n",
		 trained, ep, up);
	if (achieved)
		*achieved = trained;
	return 0;
}

/*
 * The Gen3/E1/Gen4 ladder, for the runtime layer to call after the nvidia
 * driver's devinit has had its say about LINK_CONFIG_0.
 *
 * policy->link_speed is the ask; the card's own fuses are the ceiling, and a
 * card whose fuse vector stops at Gen2 is left exactly where it is. That last
 * rule is what makes one build safe on a mixed box: the soft-unlocked CMPs in
 * the same machine as a burned one stay on the Gen2 path (nv_gen4.c:414-433).
 *
 * pci_upstream_bridge() hands back an unreferenced pointer, valid for as long
 * as the caller holds the child device (drivers/pci/pci.c says so where its own
 * callers do the same). Both callers here do hold it - the boot transaction owns
 * the card, the runtime layer holds it across the device lock - so no
 * pci_dev_put() belongs on @bridge, and adding one would be the bug.
 */
int gu_pcie_gen_up(struct pci_dev *pdev, void __iomem *bar, resource_size_t len,
		   const struct gu_pcie_policy *policy, unsigned int *achieved)
{
	struct pci_dev *bridge = pci_upstream_bridge(pdev);
	unsigned int target, fused, reached, walks;
	unsigned int partner = bridge ? advertised_gen(bridge) : 0;
	struct gu_link_straps s;
	u16 ep = 0, up = 0;
	bool replay_e1;
	int trained;

	if (achieved)
		*achieved = 0;
	if (!policy || policy->link_speed <= GU_LINK_GEN_MIN)
		return 0;			/* A100, and any card left alone */
	if (!bridge || !pci_is_pcie(pdev) || !pci_is_pcie(bridge)) {
		pci_warn(pdev, "a100_unlock: stage=link event=no-bridge; not retraining\n");
		return -ENODEV;
	}
	if (!bar || !bar_ok(len))
		return -ERANGE;
	/* Same gate as the boot baseline, and the same reason: every rung of the
	 * ladder retrains the upstream port. */
	if (!link_guard(pdev, bridge, "ladder")) {
		trained = link_now(pdev, bridge, NULL, NULL);
		if (achieved)
			*achieved = trained > 0 ? (unsigned int)trained : 0;
		return 0;
	}

	/* The fuses are the ceiling. Asked for more than they allow is reported
	 * and then capped, not refused: an operator asking for Gen4 on a card
	 * that cannot do it is a thing worth logging once per boot. */
	fused = advertised_gen(pdev);
	target = policy->link_speed;
	if (target > GU_LINK_GEN_MAX)
		target = GU_LINK_GEN_MAX;
	if (fused && target > fused) {
		pci_info(pdev, "a100_unlock: stage=link event=fuse-capped asked=gen%u fuses=gen%u asking=gen%u\n",
			 target, fused, fused);
		target = fused;
	}
	if (target <= GU_LINK_GEN_MIN) {
		pci_info(pdev, "a100_unlock: stage=link event=staying-at-gen2 fuses=gen%u asked=gen%u\n",
			 fused, policy->link_speed);
		if (achieved)
			*achieved = GU_LINK_GEN_MIN;
		return 0;
	}
	/* Clamped the way the reference clamps its retry count: the sleep budget in
	 * runtime/link.c's header comment and in RISKS R21 is a function of this
	 * number. Three is what the reference's activation loop asks for, and a rung
	 * that needs re-taking is what the extra walks are for. */
	walks = policy->walks ? policy->walks : 3;	/* cmpunlocker: 1 + retries */
	if (walks > 4)
		walks = 4;
	if (!walks)
		walks = 1;
	replay_e1 = policy->replay_e1;

	trained = link_now(pdev, bridge, &ep, &up);
	reached = trained > 0 ? trained : 0;
	if (reached == target) {
		pci_info(pdev, "a100_unlock: stage=link event=already-there gen=%u\n",
			 reached);
		if (achieved)
			*achieved = reached;
		return 0;
	}
	if (!replay_e1)
		pci_info(pdev, "a100_unlock: stage=link event=e1-off; the VBIOS's suppressed PHY-init stays suppressed\n");

	/*
	 * The state the walk starts from, printed by the walk itself rather than
	 * left to be imagined. It exists for one reason: from the runtime layer
	 * this call happens after the driver's own PCIe init has rewritten these
	 * same registers, so "what is in them now" is no longer something the
	 * boot transaction can answer. Compared against the phase-a line that
	 * follows, it says in plain text whether our writes to the PHY's own
	 * blocks had any effect at this point in the driver's life, which is the
	 * difference between "this ladder does not work here" and "we were not
	 * allowed to run it here" - and those two have different fixes.
	 *
	 * card_fuses= is in this line because the first hardware run printed the
	 * port's vector and not the card's, and the two answer different questions.
	 * A retrain can only land on a speed both ends advertise, and this recipe
	 * has already written a Gen2 floor into the card's own strap overrides by
	 * the time the walk starts. A refusal reading card_fuses=gen2 therefore
	 * says the card was not offering 8 GT/s at all, which is a question about
	 * the floor and the strap overrides; a refusal reading card_fuses=gen4 says
	 * the speed was offered and the link did not take it, which is a question
	 * about the equalisation phase and the slot. The first run could not tell
	 * those apart, and they do not have the same next change.
	 *
	 * The BAR0 strap words here are what the driver's devinit left; the phase-a
	 * line that follows has what this module re-applied. Identical means the
	 * re-arm was refused.
	 */
	read_straps(bar, &s);
	pci_info(pdev, "a100_unlock: stage=link event=ladder-start asked=gen%u found=gen%u lnksta=%#x port_lnksta=%#x card_fuses=gen%u port_fuses=gen%u lnkcfg0=%#x cya0=%#x plrate=%#x ovr=%#x lnkctl2=%#x lnkctl3=%#x port_lnkctl2=%#x port_lnkctl3=%#x lnksta2=%#x port_lnksta2=%#x " GU_STRAP_FMT,
		 target, reached, ep, up, fused, partner,
		 readl(bar + GU_XP_LINK_CONFIG_0_OFFSET),
		 readl(bar + GU_XP_CYA_0_OFFSET),
		 readl(bar + GU_XP_PL_LINK_RATE_OFFSET),
		 readl(bar + GU_XVE_OVERRIDE_OFFSET),
		 lnkctl2(pdev), lnkctl3(pdev),
		 lnkctl2(bridge), lnkctl3(bridge),
		 linksta2(pdev), linksta2(bridge), GU_STRAP_ARGS(&s));

	return walk_ladder(pdev, bridge, bar, len, target, walks, replay_e1,
			   reached, achieved);
}

/* ------------------------------------------------------------------ *
 * The Gen2 baseline, for the boot transaction
 * ------------------------------------------------------------------ */

/*
 * gpu-unlock 3.0.0-beta's GA100 relink table, from cmpunlocker 2d10f891's
 * pcie-gen2.patch as distilled by the driverless refire chain that confirmed
 * LnkCap2 0x2 -> 0x6 on hardware. Every entry is optional: the OPT and XVE
 * strap mirrors keep their fuse value (0x82057c reads 1, 0x8c1c0 bit 21 reads
 * 0), so this table is judged by LnkSta afterwards and not by its own
 * readbacks. Applied twice: by the boot transaction, and again by Phase A before
 * every retrain, because the driver's devinit rewrites these shadows in between.
 */
static const struct gu_reg_write cmp_gen2_straps[] = {
	GU_OPTIONAL(GU_OPT_PCIE_GEN23_OFFSET,  0x00000000),
	GU_OPTIONAL(GU_OPT_PCIE_MAGIC_OFFSET,  0x00200000),
	GU_OPTIONAL(GU_XP3G_VAL(0),            0x00000000),
	GU_OPTIONAL(GU_XP3G_OVR(0),            0x00000001),
	GU_OPTIONAL(GU_XP3G_VAL(3),            0x00200000),
	GU_OPTIONAL(GU_XP3G_OVR(3),            0x00000004),
	GU_OPTIONAL_RMW(GU_XVE_VSEC_HIERARCHY_OFFSET, 0x00000001, ~0x1001u),
	GU_OPTIONAL_RMW(GU_XVE_PRIV_MISC_1_OFFSET, (1u << 11) | (1u << 13),
			~((1u << 11) | (1u << 12) | (1u << 13) | (1u << 14))),
	GU_OPTIONAL_RMW(GU_XP_CYA_0_OFFSET, 0x00000000, ~GU_XP_CYA0_DIS_G2),
	GU_OPTIONAL_RMW(GU_XP_LINK_CONFIG_0_OFFSET, 2u << GU_XP_LC0_RATE_SHIFT,
			~(3u << GU_XP_LC0_RATE_SHIFT)),
	/* The whole word the patch writes for a link it wants at Gen2: the rate
	 * field is 4, because this word states what the PHY can do, and the Gen2
	 * floor is the LINK_CONFIG_0 field above and the clamp below. */
	GU_OPTIONAL(GU_XP_PL_LINK_RATE_OFFSET, GU_XP_PLRATE_GEN2),
	GU_OPTIONAL_RMW(GU_XVE_LINK_CTRL_2_OFFSET, GU_LINK_GEN_MIN,
			~GU_XVE_LCTL2_SPEED_MASK),
	GU_OPTIONAL(GU_XVE_OVERRIDE_OFFSET, GU_XVE_OVR_GEN2_CLAMP),
};

const struct gu_write_table gu_pcie_gen2_straps =
	GU_WRITE_TABLE(cmp_gen2_straps);

/*
 * The Gen2 recipe, run once before the initial retrain while the boot
 * transaction still holds the PLMs. Kept for pcie_gen=2 and for the case where
 * no nvidia driver binds at all, since then nothing else will run this.
 *
 * The ladder's Phase A takes the 0x8872c clamp back off, so applying this and
 * later asking for Gen4 is not a contradiction: it is the order cmpunlocker
 * itself runs them in, Gen2 floor first and the ladder after devinit.
 */
int gu_pcie_relink(struct pci_dev *pdev, void __iomem *bar, resource_size_t len,
		   const struct gu_pcie_policy *policy, unsigned int *achieved)
{
	struct pci_dev *bridge = pci_upstream_bridge(pdev);
	u16 ep = 0, up = 0;
	int ret, trained;
	int was = 0;

	if (achieved)
		*achieved = 0;
	if (!policy->relink)
		return 0;			/* A100: the board's link is left alone */
	if (!bar_ok(len))
		return -ERANGE;

	/* Read the rate before anything is written, because this stage is what takes
	 * the link away from whatever the firmware trained: the table below pins the
	 * PHY at Gen2 and the retrain that follows agrees with it. A report that could
	 * quote only the state afterwards could not tell "this slot does not do Gen4"
	 * apart from "this module moved the link down", which is the difference
	 * between leaving the recipe alone and leaving the ask alone. */
	if (bridge && pci_is_pcie(pdev) && pci_is_pcie(bridge)) {
		was = link_now(pdev, bridge, &ep, &up);
		if (was < 0)
			was = 0;	/* config space did not answer: unknown, not Gen0 */
	}

	ret = gu_host_writes(&pdev->dev, bar, len, policy->relink, "link");
	if (ret)
		return ret;
	if (!policy->boot_gen)
		return 0;
	if (policy->boot_gen < GU_LINK_GEN_MIN || policy->boot_gen > GU_LINK_GEN_MAX) {
		pci_warn(pdev, "a100_unlock: stage=link event=baseline-ignored boot_gen=%u is not 2..4\n",
			 policy->boot_gen);
		return 0;
	}
	if (!bridge || !pci_is_pcie(pdev) || !pci_is_pcie(bridge))
		return -ENODEV;
	/* The strap shadows are the card's own registers and already landed; the
	 * retrain is the part that reaches across the link. */
	if (!link_guard(pdev, bridge, "baseline")) {
		trained = link_now(pdev, bridge, &ep, &up);
		if (achieved)
			*achieved = trained > 0 ? (unsigned int)trained : 0;
		return 0;
	}

	trained = retrain_to(pdev, bridge, policy->boot_gen,
			     GU_RETRAIN_POLLS_GEN2 * 2, &ep, &up, NULL);
	if (achieved)
		*achieved = trained > 0 ? trained : 0;
	if (trained < (int)policy->boot_gen) {
		pci_warn(pdev, "a100_unlock: stage=link event=baseline-refused was=gen%d target=gen%u trained=gen%d lnksta=%#x port_lnksta=%#x\n",
			 was, policy->boot_gen, trained, ep, up);
		return -ETIMEDOUT;
	}
	pci_info(pdev, "a100_unlock: stage=link event=baseline-trained was=gen%d gen=%d lnksta=%#x port_lnksta=%#x\n",
		 was, trained, ep, up);
	return 0;
}

/* ------------------------------------------------------------------ *
 * BAR1
 * ------------------------------------------------------------------ */

/*
 * cmpunlocker 2d10f891 bar1-resize-unlock.patch: two XVE writes that advertise
 * BAR1 sizes up to 64 GiB and switch the decoder over at once, so the resize
 * that follows has something to resize into. cmpunlocker reads the card's REBAR
 * table as topping out at 64 GiB, and the table is read-only through both write
 * paths, so a framebuffer larger than that - the 80 GiB layout - cannot be
 * covered by BAR1 at all, and the driver's forced-static-BAR1 check calls that
 * fatal. See docs/RISKS.md before raising expectations about peer access above
 * 64 GiB.
 *
 * That ceiling is cmpunlocker's reading and not ours: the resize has never run
 * on hardware here, so this module prints the vector it actually reads as
 * supported= on the event=result line instead of quoting a constant from a patch.
 * In the kernel's encoding bit N means 2^(N+20) bytes, so 1 MiB through 64 GiB
 * is bits 0..16, 0x0001ffff - which is also why a hand-written vector is easy to
 * misread and worth printing.
 */
static const struct gu_reg_write cmp_bar1_decoder[] = {
	GU_OPTIONAL(GU_XVE_BAR1_CYA_OFFSET,   0x00000030),
	GU_OPTIONAL(GU_XVE_BAR1_REBAR_OFFSET, 0x8000000a),
};

const struct gu_write_table gu_pcie_bar1_decoder =
	GU_WRITE_TABLE(cmp_bar1_decoder);

/* BAR3 shares BAR1's prefetchable bridge window, so it moves with it. */
#define GU_BAR1 1
#define GU_BAR3 3

static DEFINE_MUTEX(bar1_lock);
static const unsigned int resize_bars[] = { GU_BAR1, GU_BAR3 };

static int resize_bar1(struct pci_dev *pdev, int size)
{
#ifdef GU_RESIZE_EXCLUDE_BARS
	/* BAR0 is mapped by the unlock transaction and must not move. */
	return pci_resize_resource(pdev, GU_BAR1, size, BIT(0));
#else
	return pci_resize_resource(pdev, GU_BAR1, size);
#endif
}

static bool bars_assigned(struct pci_dev *pdev)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(resize_bars); i++) {
		unsigned int bar = resize_bars[i];

		if (!(pdev->resource[bar].flags & IORESOURCE_MEM) ||
		    (pdev->resource[bar].flags &
		     (IORESOURCE_UNSET | IORESOURCE_DISABLED)) ||
		    !pdev->resource[bar].parent || !pdev->resource[bar].start ||
		    pdev->resource[bar].end < pdev->resource[bar].start ||
		    !pci_resource_len(pdev, bar))
			return false;
	}
	return true;
}

static int bar1_control(struct pci_dev *pdev)
{
	unsigned int i, count;
	int pos;
	u32 ctrl;
	int ret;

	pos = pci_find_ext_capability(pdev, PCI_EXT_CAP_ID_REBAR);
	if (!pos)
		return -ENODEV;
	ret = pci_read_config_dword(pdev, pos + PCI_REBAR_CTRL, &ctrl);
	if (ret)
		return pcibios_err_to_errno(ret);
	count = (ctrl & PCI_REBAR_CTRL_NBAR_MASK) >> PCI_REBAR_CTRL_NBAR_SHIFT;
	for (i = 0; i < count; i++, pos += 8) {
		ret = pci_read_config_dword(pdev, pos + PCI_REBAR_CTRL, &ctrl);
		if (ret)
			return pcibios_err_to_errno(ret);
		if ((ctrl & PCI_REBAR_CTRL_BAR_IDX) == GU_BAR1)
			return pos + PCI_REBAR_CTRL;
	}
	return -ENOENT;
}

/* The unlock changes the decoder before Linux can allocate its new window.
 * Restore the old size so a failed resize rolls back to what was working. */
static int set_bar1_size(struct pci_dev *pdev, int control, int size)
{
	u32 ctrl, observed;
	int ret;

	ret = pci_read_config_dword(pdev, control, &ctrl);
	if (ret)
		return pcibios_err_to_errno(ret);
	ctrl = (ctrl & ~PCI_REBAR_CTRL_BAR_SIZE) |
	       (size << PCI_REBAR_CTRL_BAR_SHIFT);
	ret = pci_write_config_dword(pdev, control, ctrl);
	if (!ret)
		ret = pci_read_config_dword(pdev, control, &observed);
	if (ret)
		return pcibios_err_to_errno(ret);
	return (observed & PCI_REBAR_CTRL_BAR_SIZE) ==
	       (ctrl & PCI_REBAR_CTRL_BAR_SIZE) ? 0 : -EIO;
}

static int restore_bars(struct pci_dev *pdev, int control, int size,
			const struct resource *saved)
{
	unsigned int i;
	int ret;

	ret = set_bar1_size(pdev, control, size);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(resize_bars); i++) {
		pci_release_resource(pdev, resize_bars[i]);
		if (pdev->resource[resize_bars[i]].parent)
			return -EBUSY;
	}
	/* Allocation failure may clear flags as well as address and size.
	 * Restore the geometry, never stale resource-tree links. */
	for (i = 0; i < ARRAY_SIZE(resize_bars); i++) {
		struct resource *res = &pdev->resource[resize_bars[i]];

		res->start = saved[i].start;
		res->end = saved[i].end;
		res->flags = saved[i].flags;
	}
	for (i = 0; i < ARRAY_SIZE(resize_bars); i++) {
		unsigned int bar = resize_bars[i], j;
		struct resource *res = &pdev->resource[bar];
		u64 address;

		ret = pci_claim_resource(pdev, bar);
		if (ret)
			return ret;
		/* pci_update_resource() is not exported to modules. */
		address = pci_bus_address(pdev, bar) |
			  (res->flags & ~PCI_BASE_ADDRESS_MEM_MASK);
		for (j = 0; j < ((res->flags & IORESOURCE_MEM_64) ? 2 : 1); j++) {
			int reg = PCI_BASE_ADDRESS_0 + (bar + j) * 4;
			u32 value = address >> (j * 32), observed;

			ret = pci_write_config_dword(pdev, reg, value);
			if (!ret)
				ret = pci_read_config_dword(pdev, reg, &observed);
			if (ret)
				return pcibios_err_to_errno(ret);
			if (observed != value)
				return -EIO;
			pdev->saved_config_space[reg / 4] = value;
		}
	}
	return bars_assigned(pdev) ? 0 : -ENODEV;
}

/*
 * Grow BAR1 to the largest size the bridge window still fits. Peer mappings and
 * GPUDirect Storage reach a card's framebuffer through BAR1, so BAR1 smaller
 * than the framebuffer is the wall those two features die at: the driver's
 * forced-static-BAR1 check refuses the boot, and its AUTO branch drops static
 * BAR1 and carries on without it. enable=0 reports the size without moving
 * anything, which is what `a100-config status` uses.
 */
int gu_pcie_bar1_resize(struct pci_dev *pdev, void __iomem *bar,
			resource_size_t len, const struct gu_pcie_policy *policy,
			bool enable, u64 fb_bytes, resource_size_t *new_len)
{
	struct resource saved[ARRAY_SIZE(resize_bars)];
	unsigned int i;
	int old, control, size, ret = 0, error;
	u64 sizes = 0;	/* 0 until the decoder writes have landed: see result */
	u16 cmd;

	if (new_len)
		*new_len = pci_resource_len(pdev, GU_BAR1);
	if (!policy->bar1 || !policy->bar1->count)
		return 0;			/* A100: BARs as the firmware left them */
	if (!enable) {
		pci_info(pdev, "a100_unlock: stage=bar1 event=skipped size_mib=%llu reason=bar1=off\n",
			 (unsigned long long)(pci_resource_len(pdev, GU_BAR1) >> 20));
		return 0;
	}
	/* Different cards can resize the same upstream bridge window: three
	 * cards in one machine resize one at a time, not concurrently. */
	mutex_lock(&bar1_lock);
	if (pci_find_host_bridge(pdev->bus)->preserve_config ||
	    !pci_rebar_get_possible_sizes(pdev, GU_BAR1)) {
		pci_info(pdev, "a100_unlock: stage=bar1 event=unavailable size_mib=%llu reason=no resizable BAR (firmware or host bridge)\n",
			 (unsigned long long)(pci_resource_len(pdev, GU_BAR1) >> 20));
		goto out;
	}
	if (!bars_assigned(pdev)) {
		ret = -ENODEV;
		goto out;
	}
	old = pci_rebar_bytes_to_size(pci_resource_len(pdev, GU_BAR1));
	control = bar1_control(pdev);
	if (control < 0) {
		ret = control;
		goto out;
	}
	for (i = 0; i < ARRAY_SIZE(resize_bars); i++)
		saved[i] = pdev->resource[resize_bars[i]];
	ret = pci_read_config_word(pdev, PCI_COMMAND, &cmd);
	if (ret) {
		ret = pcibios_err_to_errno(ret);
		goto out;
	}
	/* Opens the decoder and advertises the large sizes; the size vector
	 * below is only readable after this. */
	ret = gu_host_writes(&pdev->dev, bar, len, policy->bar1, "bar1");
	if (ret)
		goto out;
	sizes = pci_rebar_get_possible_sizes(pdev, GU_BAR1);

	/* The kernel requires memory decoding off while BARs move. */
	ret = pci_write_config_word(pdev, PCI_COMMAND, cmd & ~PCI_COMMAND_MEMORY);
	if (ret) {
		ret = pcibios_err_to_errno(ret);
		goto out;
	}
	ret = restore_bars(pdev, control, old, saved);
	if (ret)
		goto out;
	for (size = fls64(sizes) - 1; size > old; size--) {
		if (!(sizes & BIT_ULL(size)))
			continue;
		/* Older kernels require both resources released by the caller. */
		for (i = 0; i < ARRAY_SIZE(resize_bars); i++)
			pci_release_resource(pdev, resize_bars[i]);
		ret = resize_bar1(pdev, size);
		if (!ret) {
			/* Not "re-read this BAR": reassign every BAR on this
			 * bridge's secondary bus, which is what puts the grown
			 * window into the kernel's own resource tree. That is a
			 * boot-transaction operation - it moves windows out from
			 * under anything that has them mapped, and on a switched
			 * board "anything" includes the devices next to this
			 * card. Hence: call this from the pre-driver transaction,
			 * never from the runtime layer. */
			pci_assign_unassigned_bus_resources(pdev->bus);
			if (bars_assigned(pdev))
				break;
			ret = -ENOSPC;
		}
		/* Reclaim the working windows before another attempt; if none
		 * of the larger sizes fits, these are the successful fallback. */
		error = restore_bars(pdev, control, old, saved);
		if (error) {
			ret = error;
			goto out;
		}
		if (ret != -ENOSPC)
			break;
		ret = 0;
	}
	error = pci_write_config_word(pdev, PCI_COMMAND, cmd);
	if (!ret && error)
		ret = pcibios_err_to_errno(error);
out:
	if (ret)
		pci_err(pdev, "a100_unlock: stage=bar1 event=failed ret=%d size_mib=%llu\n",
			ret, (unsigned long long)(pci_resource_len(pdev, GU_BAR1) >> 20));
	if (new_len)
		*new_len = pci_resource_len(pdev, GU_BAR1);
	/*
	 * The one number the operator cannot get wrong: whether BAR1 covers the
	 * framebuffer. It is printed here rather than left to be inferred,
	 * because the answer decides whether peer access and GPUDirect Storage's
	 * direct I/O into BAR1 can exist for this card at all - and on a layout
	 * wider than the card's REBAR table reaches, it says no even when every
	 * write above succeeded. fb_bytes is 0 when the caller does not know it,
	 * which is reported as unknown rather than as a pass.
	 */
	if (new_len && *new_len) {
		bool covers = !fb_bytes || *new_len >= fb_bytes;

		/* supported= is what separates the two ways this can come back
		 * short. A vector that has no larger bit set is the card's own
		 * ceiling and no configuration fixes it; a vector that does, with
		 * a size_mib still at the old value, means the resize was refused
		 * from the bridge side - the window above the card, or
		 * preserve_config - and is the bridge's answer, not this module's.
		 * sizes is 0 when the decoder writes did not land, which is a third
		 * answer. */
		pci_info(pdev, "a100_unlock: stage=bar1 event=result ret=%d size_mib=%llu fb_mib=%llu covers_fb=%d supported=%#llx\n",
			 ret, (unsigned long long)(*new_len >> 20),
			 (unsigned long long)(fb_bytes >> 20), covers,
			 (unsigned long long)sizes);
	}
	mutex_unlock(&bar1_lock);
	return ret;
}
