// SPDX-License-Identifier: GPL-2.0-only
/*
 * a100_unlock runtime layer - the PCIe link ladder.
 *
 * cmpunlocker walks the Gen3 -> E1 -> Gen4 ladder from a patch inside the
 * NVIDIA driver: hooks/gen4_call.c inserts nv_cmp170hx_gen4_post() at the end
 * of nv.c's post-init, right after the Gen2 retrain its own pcie-gen2 patch
 * performs. This module patches nothing, so this file reproduces that
 * placement rather than the code's location: the walk runs here, after the
 * driver's PCIe init has already rewritten LINK_CONFIG_0 back to Gen2, which is
 * the one property that makes the sequence work at all (the boot transaction's
 * copy of it is exactly what cmpunlocker tried first and had to retract, see
 * the header comment in ../pcie.c).
 *
 * What the placement costs: the walk reaches across the link, so it takes the
 * pci device lock and the runtime PM reference like every other runtime access,
 * and it holds them for as long as a walk takes. Every rung has a bounded poll
 * and a bounded wait for a training already in progress (pcie.c's
 * GU_RETRAIN_POLLS_* and GU_RETRAIN_POLLS_TRAIN, each times GU_RETRAIN_POLL_MS),
 * the walk is clamped to four passes, and at HZ=1000 the rung budgets, the strap
 * latch and E1 settle sleeps (GU_STRAP_LATCH_MS and GU_E1_SETTLE_MS, twice a walk)
 * and the closing settle or fallback add up to a little under thirty seconds worst
 * case, with the normal case well under one. That figure is the sum of those
 * budgets and no more, which is the reason the budgets are named constants in one
 * place. The bound is a function of the tick, though, not a
 * constant: msleep() rounds up, so a kernel built for HZ=100 sleeps two ticks for
 * every 10 ms poll and doubles the whole sequence. cmpunlocker holds the RM API
 * lock across the same window; the difference is that an in-driver hook runs
 * while nothing else can ask for the card, and this one runs while a mounted root
 * filesystem can. Three conditions bound that window by state rather than by
 * duration: it opens once per driver init, before any workload is on the card;
 * pcie.c's
 * link_guard() refuses to walk a link the card does not own exclusively, which
 * is the case where the blackout would affect a device this module does not
 * own; and the poll work runs on system_freezable_wq, so a suspend that begins
 * during a walk waits for the walk rather than freezing the work item with the
 * link mid-retrain.
 *
 * The walk is deliberately not repeated later. A retrain is a bus blackout, and
 * RM, the BIOS or a hotplug event can move the link back on their own long after
 * this ran; chasing them with another walk under live traffic trades a
 * deterministic stall for an unpredictable one. What a link that fell back
 * after the walk costs is one measured number in the sysfs status line
 * (link_gen=, with link_walk= saying the walk did happen), not a retry.
 *
 * The cached reading is the card's own LnkSta, not the pair of them. LnkSta's
 * speed field is the negotiated link width and rate, so both ends report the
 * same number once training settled, and the slower-end view that the walk
 * itself uses is printed by pcie.c on every one of its own log lines. Reading
 * the port too would mean resolving the upstream bridge on a 20 ms path.
 */
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/types.h>

#include "../pcie.h"
#include "internal.h"

/* BAR1 is what peer mappings and GPUDirect Storage reach the framebuffer
 * through, so its size is the number that says whether the bar1= write
 * survived into this boot. Reported, never changed, by this layer. */
#define A100_BAR1			1u

/*
 * Grace between "the gate first saw the firmware up" and the walk.
 *
 * GSP and GFW come up early inside the driver's own init, and RM's PCIe init is
 * part of the same init, so "firmware is up" alone is not yet "RM has written
 * LINK_CONFIG_0 for the last time". Three seconds is well past a healthy
 * driver's devinit and still early enough to be over before the first workload.
 * It is a proxy, and it is the one number here that is a proxy: the placement
 * cmpunlocker verified is a call site, and a standalone module's closest
 * equivalent to that call site is a bounded wait behind the same gate.
 */
#define A100_LINK_ARM_NS		(3000ull * 1000000ull)

/*
 * One walk in this machine at a time.
 *
 * Each card's walk already holds its own card->lock and its own pci device lock,
 * which is what keeps two cards' poll work from corrupting each other's state.
 * That is not the same as keeping two retrains from happening at once: on a board
 * whose cards sit behind a switch, the links are separate but the switch is one
 * device, and there is no published statement about what a retrain on one of its
 * downstream ports does to its neighbours while a second one is retraining. What
 * is not debatable is attribution: one walk at a time makes the boot log a
 * sequence of statements about one card each, which is the difference between a
 * usable first hardware run and a pile of interleaved timings.
 *
 * Order against the rest of the module: this mutex is taken inside card->lock and
 * inside the pci device lock, and nothing here takes either of those while holding
 * it, so it cannot invert against card->lock or against the driver core.
 */
static DEFINE_MUTEX(a100_link_walk_lock);

/*
 * What this card's own LnkSta says the link speed is, 0 when config space would
 * not answer. All-ones is a refusal and not a speed: 0xf in the speed field of a
 * port that is not answering would read as "trained past Gen4".
 */
static unsigned int a100_link_self_gen(struct pci_dev *pdev)
{
	u16 sta = 0xffff;

	if (pcie_capability_read_word(pdev, PCI_EXP_LNKSTA, &sta) || sta == 0xffff)
		return 0;
	return sta & PCI_EXP_LNKSTA_CLS;
}

/* Runs from a100_runtime_add() before the card is on any list, so no lock and
 * no gate is needed, and none is available either: it caches what a show() path
 * may print without a device that is guaranteed to answer. */
void a100_link_setup(struct a100_card *card, const struct gu_pcie_policy *pcie)
{
	card->link = pcie;
	card->stat_link_ask = pcie ? pcie->link_speed : 0;
	card->stat_link_gen = a100_link_self_gen(card->pdev);
	card->stat_bar1 = pci_resource_len(card->pdev, A100_BAR1);
}

/*
 * The unbind edge. nvidia's devinit rewrites the card's rate fields every time
 * it probes, so the walk belongs to a driver init and not to a boot: forget
 * that it ran and let the next probe arm it again.
 *
 * The other half of the rule, for the operator rather than for this function:
 * a card that fell off the bus is not re-walked. A fall-off means the link, the
 * power state or the firmware is in a state that has not been characterised,
 * and aiming a retrain at that is a second experiment on top of the failure.
 * Cut power and start from the firmware's own state; see the risk register.
 *
 * Safe against the poll work without card->lock because both callers hold the
 * pci device lock - this one from the driver core, the poll work from
 * a100_gate_lock() - and link_walked and link_boot_ns are touched nowhere else.
 */
void a100_link_reset(struct a100_card *card)
{
	card->link_walked = false;
	card->link_boot_ns = 0;
}

/*
 * Poll-work hook. Requires a successful gate and card->lock, and it is the only
 * runtime path that may sleep for seconds: it runs with card->lock held, so a
 * concurrent mclk_ndiv store waits for the walk, and the same store would have
 * waited for cmpunlocker's in-driver hook for the same time.
 */
void a100_link_maintain(struct a100_card *card, u64 now)
{
	const struct gu_pcie_policy *policy = card->link;
	unsigned int gen, ask;
	resource_size_t bar1;
	int ret;

	/* Every card gets the reading, including one that asks for nothing: on a
	 * mixed machine the A100's own link is the control group that separates
	 * "this card's fuses stop at Gen2" from "this slot stops at Gen2". A
	 * failed read leaves the last good value standing rather than zeroing
	 * it, because config space going quiet for a retrain is normal. */
	gen = a100_link_self_gen(card->pdev);
	if (gen)
		WRITE_ONCE(card->stat_link_gen, gen);
	bar1 = pci_resource_len(card->pdev, A100_BAR1);
	WRITE_ONCE(card->stat_bar1, bar1);

	if (!policy || policy->link_speed <= GU_LINK_GEN_MIN || card->link_walked)
		return;
	/*
	 * Arming waits for the gate's own verdict rather than for a timestamp:
	 * the walk has to land after RM's PCIe init, and "GSP and GFW are up" is
	 * the runtime layer's only observation that the driver got that far. A
	 * driver that goes away again while we wait takes the timer with it, so
	 * the next init starts the wait from the beginning.
	 */
	if (!READ_ONCE(card->boot_seen)) {
		card->link_boot_ns = 0;
		return;
	}
	if (!card->link_boot_ns) {
		card->link_boot_ns = now;
		return;
	}
	if (now - card->link_boot_ns < A100_LINK_ARM_NS)
		return;

	ask = policy->link_speed;
	card->link_walked = true;
	mutex_lock(&a100_link_walk_lock);
	ret = gu_pcie_gen_up(card->pdev, card->bar,
			     pci_resource_len(card->pdev, 0), policy, &gen);
	mutex_unlock(&a100_link_walk_lock);
	/* Whatever pcie.c measured, the card's own LnkSta is what the operator is
	 * shown, and it is read again rather than trusted from the walk: the walk
	 * reports the slower of the two ends, this field is what this card's
	 * config space says right now. */
	gen = gen ? gen : a100_link_self_gen(card->pdev);
	WRITE_ONCE(card->stat_link_gen, gen);
	WRITE_ONCE(card->stat_bar1, pci_resource_len(card->pdev, A100_BAR1));
	dev_info(&card->pdev->dev,
		 "a100_unlock: stage=link event=ladder-done asked=gen%u ret=%d lnksta_gen=%u\n",
		 ask, ret, gen);
}
