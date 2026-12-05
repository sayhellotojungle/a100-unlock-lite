// SPDX-License-Identifier: GPL-2.0-only
/*
 * a100_unlock runtime layer - HBM idle governor.
 *
 * Derived from gpu-unlock 3.0.0-beta (GPL-2.0-only), kernel/gpu_unlock/hbm.c
 * (activity-counter polling against the counters the RM already programmed)
 * and kernel/gpu_unlock/hbm_work.c (the delayed work, the gate chain, the pci
 * bus notifier and the PM notifier). See runtime/internal.h for the register
 * documentation.
 *
 * The governor never programs a PMU counter: it discovers the slots the RM is
 * already using, and if the required coverage cannot be found it stays busy
 * forever rather than guessing. Activity is any nonzero delta on any discovered
 * counter; a long quiet stretch drops the memory clock to the idle NDIV through
 * the very same FB-stop protected sequence the manual clock uses, so the two
 * features can never be reprogramming the PLL at the same time.
 *
 * Two deliberate differences from the reference implementation, both needed
 * because this module also lets the user move the busy clock at run time:
 *   - the busy baseline is re-captured whenever it no longer matches the user
 *     target, so the governor always returns to the frequency the user asked
 *     for, and an idle target above the busy clock is refused rather than
 *     silently rounding down;
 *   - the sleep notifier trylocks the device lock and defers to the poll work
 *     when the driver core holds it, rather than either blocking there or
 *     touching BAR0 unlocked.
 */
#include <linux/device.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/limits.h>
#include <linux/minmax.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/pci.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include <linux/timekeeping.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include "internal.h"

/*
 * PMU activity-counter slots. Only the RM programs these; the module reads the
 * three event-mask banks, the control word and the threshold of each slot, and
 * the counter itself separately. A slot is only usable when the control word
 * reads back as 2 (armed and not owned by us) and nothing moved across the
 * sample window.
 */
static const u32 a100_counter_addr[A100_COUNTER_REGS] = {
	A100_PMU_MASK0, A100_PMU_MASK1, A100_PMU_MASK2, A100_PMU_CONTROL, A100_PMU_THRESHOLD,
};

/* GR, all nine copy engines, and framebuffer requests. */
static const u32 a100_counter_required[A100_COUNTER_BANKS] = {
	0x00380081, 0x00700000, 0x00000007,
};

static int a100_idle_ms(void)
{
	return clamp(a100_hbm_idle_ms, 0, 24 * 60 * 60 * 1000);
}

static bool a100_governor_enabled(void)
{
	return a100_idle_ms() > 0;
}

/* ------------------------------------------------------------------ */
/* Transitions (always through the shared FB-stop protected sequence)   */
/* ------------------------------------------------------------------ */

/*
 * Return to the busy baseline. The baseline must be the frequency the user
 * asked for, so when the user moved the clock since the profile was captured,
 * drop the profile first: the next a100_clock_apply() re-reads COEFF, which is
 * the value the manual path just programmed.
 */
static int a100_hbm_restore_busy(struct a100_card *card)
{
	int ret;

	if (!card->idle && !card->fb_stopped) {
		/* Quiet: no risky hardware state left to keep the module down
		 * for; release the ownership reference if one is still held
		 * from an earlier stop/idle claim. */
		a100_card_drop_ownership_if_quiet(card);
		return 0;
	}
	if (!a100_pri_booted(card->bar))
		return -EAGAIN;
	if (card->profile &&
	    (int)a100_coeff_ndiv(card->busy_coeff) != a100_mclk_target_ndiv(card))
		card->profile = false;
	ret = a100_clock_apply(card, card->busy_coeff, false);
	if (ret)
		return ret;
	WRITE_ONCE(card->idle, false);
	a100_card_drop_ownership_if_quiet(card);
	card->baseline = false;		/* re-arm the quiet window from here */
	card->quiet_since = 0;
	return 0;
}

static int a100_hbm_enter_idle(struct a100_card *card)
{
	u32 busy_ndiv = a100_coeff_ndiv(card->busy_coeff);
	u32 idle_ndiv = (u32)clamp(a100_hbm_idle_ndiv, 1, A100_NDIV_MAX);
	int ret;

	/*
	 * The transition keeps MDIV and PLDIV exactly as they are, so the
	 * NDIV/PLDIV comparison of the reference implementation reduces to a
	 * plain NDIV compare. An idle target above the busy clock is a
	 * configuration mistake, so refuse it instead of "going idle" faster
	 * than the user's busy frequency.
	 */
	if (idle_ndiv > busy_ndiv) {
		if (!card->idle_reject_logged) {
			card->idle_reject_logged = true;
			dev_info(&card->pdev->dev,
				 "a100_unlock: %s: idle NDIV %u is above the busy NDIV %u, so HBM idle stays off until the busy clock rises\n",
				 pci_name(card->pdev), idle_ndiv, busy_ndiv);
		}
		return a100_reason(card, -EINVAL, "HBM idle target exceeds busy clock",
				   card->first_fbpa + A100_FBPA_PLL_COEFF, card->busy_coeff);
	}
	card->idle_reject_logged = false;

	/*
	 * No reference is claimed here: the pre-exit lifetime protection is
	 * taken by a100_fb_stop() at the exact moment the stop is asserted,
	 * which every transition here must pass through before a single clock
	 * register is written (and which refuses to start at all if the module
	 * is already going away). Claiming earlier would strand a reference
	 * when a100_clock_apply() bails before it ever touched the hardware.
	 * The card->idle=true below runs under the same card->lock as the
	 * transition, so the reference the stop path took is never dropped in
	 * the gap.
	 */
	card->idle_coeff = a100_coeff_with_ndiv(card->busy_coeff, idle_ndiv);
	ret = a100_clock_apply(card, card->idle_coeff, true);
	if (ret) {
		int back;

		/* a100_clock_apply() already refused to release the framebuffer
		 * while the PLL state was unknown; try the busy profile once
		 * more and let the next poll recover. If we ended up back on
		 * the busy profile and nobody holds the stop, the card is
		 * verifiably quiet and the reference the stop path claimed can
		 * go; while the stop is still ours the reference stays. */
		back = a100_clock_apply(card, card->busy_coeff, false);
		if (!back)
			WRITE_ONCE(card->idle, false);
		if (!card->fb_stopped && !card->idle)
			a100_card_drop_ownership_if_quiet(card);
		card->baseline = false;
		return ret;
	}
	WRITE_ONCE(card->idle, true);
	return 0;
}

/* ------------------------------------------------------------------ */
/* Activity counters                                                   */
/* ------------------------------------------------------------------ */

static bool a100_counter_sample(struct a100_card *card, unsigned int slot,
				struct a100_counter *c)
{
	u32 before[A100_COUNTER_REGS], after[A100_COUNTER_REGS];
	unsigned int i;

	for (i = 0; i < A100_COUNTER_REGS; i++)
		before[i] = readl(card->bar + a100_counter_addr[i] + slot * 4);
	c->count = readl(card->bar + A100_PMU_COUNT + slot * 4);
	c->delta = 0;
	for (i = 0; i < A100_COUNTER_REGS; i++)
		after[i] = readl(card->bar + a100_counter_addr[i] + slot * 4);

	for (i = 0; i < A100_COUNTER_REGS; i++)
		if (inaccessible(before[i]) || inaccessible(after[i]) ||
		    inaccessible(c->count))
			goto unavailable;
	/* A slot that changed underneath us, is not armed, or is not a plain
	 * 31-bit free-running counter cannot be trusted. */
	if (memcmp(before, after, sizeof(before)) || after[3] != 2 ||
	    (after[4] & ~A100_COUNT_MASK) || (c->count & ~A100_COUNT_MASK))
		goto unavailable;

	memcpy(c->mask, after, sizeof(c->mask));
	c->control = after[3];
	c->threshold = after[4];
	return true;

unavailable:
	a100_reason(card, -EAGAIN, "activity counter unavailable",
		    a100_counter_addr[3] + slot * 4, after[3]);
	return false;
}

/* Discover the RM-configured slots whose masks cover every required event. */
static bool a100_counters_discover(struct a100_card *card)
{
	unsigned int i, bank;

	memset(card->coverage, 0, sizeof(card->coverage));
	card->counters = 0;
	for (i = 0; i < A100_COUNTER_SLOTS; i++) {
		struct a100_counter c;
		bool useful = false;

		if (!a100_counter_sample(card, i, &c))
			continue;
		for (bank = 0; bank < A100_COUNTER_BANKS; bank++)
			if (c.mask[bank] & a100_counter_required[bank] & ~card->coverage[bank])
				useful = true;
		if (!useful)
			continue;
		card->counter[i] = c;
		card->counters |= 1u << i;
		for (bank = 0; bank < A100_COUNTER_BANKS; bank++)
			card->coverage[bank] |= c.mask[bank];
	}
	for (bank = 0; bank < A100_COUNTER_BANKS; bank++)
		if ((card->coverage[bank] & a100_counter_required[bank]) !=
		    a100_counter_required[bank]) {
			a100_reason(card, -EAGAIN, "activity counter coverage missing",
				    a100_counter_addr[bank], card->coverage[bank]);
			return false;
		}
	card->reason = NULL;
	return true;
}

/* ------------------------------------------------------------------ */
/* Governor polling                                                    */
/* ------------------------------------------------------------------ */

static int a100_hbm_sample(struct a100_card *card, u64 now)
{
	unsigned int i;
	bool busy = false;
	int ret;

	card->reason = NULL;
	card->active_counters = 0;

	if (!a100_pri_booted(card->bar)) {
		u32 boot = readl(card->bar + A100_GFW_BOOT);

		a100_card_reset(card);
		if (inaccessible(boot) || (boot & 0xff) != 0xff)
			return a100_reason(card, -EAGAIN, "waiting for GFW boot",
					   A100_GFW_BOOT, boot);
		return a100_reason(card, -EAGAIN, "waiting for GSP boot", A100_GSP_RISCV,
				   readl(card->bar + A100_GSP_RISCV));
	}
	/*
	 * B1: a failed transition may have left the framebuffer stop ours. Every
	 * poll round must then funnel through the recovery path in
	 * a100_clock_apply(); returning early on a capture failure here is how a
	 * stop gets orphaned for the rest of the boot.
	 */
	if (card->fb_stopped)
		return a100_hbm_restore_busy(card);

	if (!card->profile) {
		ret = a100_profile_capture(card);
		if (ret)
			return ret;
	}

	/* Governor switched off at run time: make sure nothing is left idling
	 * at the slow clock and stop touching the PMU slots. */
	if (!a100_governor_enabled()) {
		card->counters = 0;
		card->baseline = false;
		return a100_hbm_restore_busy(card);
	}

	if (!card->baseline) {
		ret = a100_hbm_restore_busy(card);
		if (ret)
			return ret;
		if (!a100_counters_discover(card))
			return -EAGAIN;	/* stay busy, never guess */
		card->baseline = true;
		card->sampled = card->quiet_since = now;
		return 0;
	}

	/* A gap this long means the work did not run (CPU starvation, long
	 * freeze): the deltas say nothing, so treat it as unknown. */
	if (now < card->sampled || now - card->sampled > A100_MAX_SAMPLE_NS) {
		a100_reason(card, -EAGAIN, "activity sample gap", 0, 0);
		goto unknown;
	}

	for (i = 0; i < A100_COUNTER_SLOTS; i++) {
		struct a100_counter c, *previous = &card->counter[i];

		if (!(card->counters & (1u << i)))
			continue;
		if (!a100_counter_sample(card, i, &c))
			goto unknown;
		/* The RM reprogramming a slot we sample makes every later delta
		 * meaningless. */
		if (memcmp(c.mask, previous->mask, sizeof(c.mask)) ||
		    c.control != previous->control || c.threshold != previous->threshold) {
			a100_reason(card, -EAGAIN, "activity counter configuration changed",
				    a100_counter_addr[0] + i * 4, c.mask[0]);
			goto unknown;
		}
		c.delta = (c.count - previous->count) & A100_COUNT_MASK;
		if (c.delta)
			card->active_counters |= 1u << i;
		busy |= c.delta != 0;
		*previous = c;
	}
	card->sampled = now;

	if (busy) {
		card->quiet_since = now;
		return a100_hbm_restore_busy(card);
	}
	if (!card->idle && a100_governor_enabled() &&
	    now - card->quiet_since >= (u64)a100_idle_ms() * 1000000ull)
		return a100_hbm_enter_idle(card);
	return 0;

unknown:
	card->baseline = false;
	ret = a100_hbm_restore_busy(card);
	return ret ? ret : -EAGAIN;
}

/* Rate limited bookkeeping; mirrors hbm_work.c sample(). */
static void a100_hbm_log(struct a100_card *card, int ret, u64 now)
{
	static const char * const none = "hardware unavailable";

	if (!ret) {
		if (card->last_error)
			dev_dbg(&card->pdev->dev,
				"a100_unlock: %s: HBM activity sampling active counters=%#x\n",
				pci_name(card->pdev), card->counters);
		card->last_report = now;
	} else if (ret != card->last_error || card->reason != card->last_reason ||
		   (ret != -EAGAIN && now - card->last_report >= A100_LOG_INTERVAL_NS)) {
		if (ret == -EAGAIN)
			dev_dbg(&card->pdev->dev,
				"a100_unlock: %s: HBM %s (%d) reg=%#x value=%#x\n",
				pci_name(card->pdev), card->reason ? card->reason : none,
				ret, card->reg, card->value);
		else
			dev_warn(&card->pdev->dev,
				 "a100_unlock: %s: HBM %s (%d) reg=%#x value=%#x busy_coeff=%#x "
				 "idle_coeff=%#x coverage=%#x/%#x/%#x idle=%d fb_stopped=%d\n",
				 pci_name(card->pdev), card->reason ? card->reason : none, ret,
				 card->reg, card->value, card->busy_coeff, card->idle_coeff,
				 card->coverage[0], card->coverage[1], card->coverage[2],
				 card->idle, card->fb_stopped);
		card->last_report = now;
	}
	if (now - card->last_status >= A100_LOG_INTERVAL_NS) {
		dev_dbg(&card->pdev->dev,
			"a100_unlock: %s: HBM status profile=%d baseline=%d idle=%d ndiv=%u "
			"mhz=%u quiet_ms=%llu active_counters=%#x\n",
			pci_name(card->pdev), card->profile, card->baseline, card->idle,
			card->stat_ndiv, card->stat_mhz,
			(unsigned long long)(card->baseline ?
				(now - card->quiet_since) / 1000000ull : 0),
			card->active_counters);
		card->last_status = now;
	}
	card->last_error = ret;
	card->last_reason = card->reason;
}

/* ------------------------------------------------------------------ */
/* The single per-card work item                                        */
/* ------------------------------------------------------------------ */

void a100_card_queue(struct a100_card *card, unsigned long delay)
{
	if (READ_ONCE(card->stopping) || READ_ONCE(card->paused))
		return;
	mod_delayed_work(system_freezable_wq, &card->work, delay);
}

static unsigned long a100_next_delay(struct a100_card *card)
{
	/* With the governor off there is nothing to sample, so the work only
	 * keeps the module parameter and the sysfs summary fresh. */
	if (!READ_ONCE(card->bound) || !a100_governor_enabled())
		return msecs_to_jiffies(A100_SLOW_POLL_MS);
	return msecs_to_jiffies(A100_POLL_MS);
}

void a100_hbm_work(struct work_struct *work)
{
	struct a100_card *card = container_of(work, struct a100_card, work.work);
	u64 now = ktime_get_ns();
	bool booted, bound;
	int pm, ret;

	if (READ_ONCE(card->paused) || READ_ONCE(card->stopping))
		return;

	/* The gate chain: bound to nvidia, D0, runtime-active and the device
	 * lock all have to be true before a single register is touched. */
	pm = a100_gate_lock(card, false);
	if (pm < 0) {
		/*
		 * No device lock is held here, so the binding is NOT re-read:
		 * there is no unlocked bound test any more (the driver core
		 * owns that state under the device lock). card->bound is
		 * maintained by the bus notifier under the same lock, and the
		 * gate chain itself re-tests the truth on every attempt, so at
		 * worst a lost edge only keeps the work on the wrong polling
		 * interval for a while - never an unsafe access.
		 *
		 * The governor state is only unwound while the card is still
		 * believed bound and no sleep transition is in progress:
		 * during PM the sleep notifier owns the card (paused) and its
		 * own quiesce/reset owns this unwinding, so a reset from here
		 * could clear state the deferred restore still depends on.
		 */
		bound = READ_ONCE(card->bound);
		if (pm != card->last_access)
			dev_dbg(&card->pdev->dev,
				"a100_unlock: %s: HBM waiting for an accessible PCI device (%d) "
				"state=%d bound=%d\n",
				pci_name(card->pdev), pm, card->pdev->current_state,
				bound);
		card->last_access = pm;
		if (bound && !READ_ONCE(card->paused))
			a100_card_reset_unlocked(card);
		a100_card_queue(card, a100_next_delay(card));
		return;
	}
	if (card->last_access)
		dev_dbg(&card->pdev->dev,
			"a100_unlock: %s: HBM PCI access resumed\n", pci_name(card->pdev));
	card->last_access = 0;

	booted = a100_pri_booted(card->bar);
	if (booted && !READ_ONCE(card->boot_seen))
		dev_dbg(&card->pdev->dev,
			"a100_unlock: %s: HBM firmware booted gfw=%#x gsp=%#x\n",
			pci_name(card->pdev), readl(card->bar + A100_GFW_BOOT),
			readl(card->bar + A100_GSP_RISCV));
	WRITE_ONCE(card->boot_seen, booted);

	if (mutex_lock_killable(&card->lock)) {
		/* Killed, but the governor must stay alive: re-arm and let the
		 * next round do the work. */
		a100_gate_unlock(card, pm);
		a100_card_queue(card, a100_next_delay(card));
		return;
	}
	/*
	 * PM/sysfs concurrency catch, second check: a sleep transition may
	 * have begun (and the notifier have set paused) between the check at
	 * the top and taking the locks here. Nothing new must start then -
	 * maintenance and the governor both reach a100_clock_apply(), and the
	 * sleep path's quiesce just ran (or is about to run) on the other
	 * side of our device-lock reference. Bail without re-arming; the
	 * PM_POST_* arm restarts the governor.
	 */
	if (READ_ONCE(card->paused)) {
		mutex_unlock(&card->lock);
		a100_gate_unlock(card, pm);
		return;
	}
	ret = a100_mclk_maintain(card);
	if (!ret)
		ret = a100_hbm_sample(card, now);
	/*
	 * The link ladder last, and inside card->lock: both it and the clock
	 * maintenance above are serialised by that lock, so a retrain can never
	 * overlap a clock transition, and running it here keeps the walk away
	 * from the write that may still be settling. Its own arming timer is what
	 * keeps it off the polls that run while the driver is still initialising.
	 */
	a100_link_maintain(card, now);
	/* A walk may have slept for seconds; everything below timestamps with
	 * `now`, so it has to stop being the instant this function began. */
	now = ktime_get_ns();
	a100_card_update_status(card);
	mutex_unlock(&card->lock);
	a100_hbm_log(card, ret, now);

	a100_gate_unlock(card, pm);
	a100_card_queue(card, a100_next_delay(card));
}

/* ------------------------------------------------------------------ */
/* Sleep/hibernate gate                                                */
/* ------------------------------------------------------------------ */

/*
 * Priority INT_MAX so we quiesce at the very start of the sleep chain, before
 * the GPU driver or the core's own notifiers have done anything.
 */
static int a100_pm_notify(struct notifier_block *nb, unsigned long event, void *unused)
{
	struct a100_card *card = container_of(nb, struct a100_card, pm_nb);

	switch (event) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
	case PM_RESTORE_PREPARE:
		/*
		 * The work only ever trylocks the device lock, so cancelling it
		 * here cannot wait behind a lock that it holds, and the
		 * a100_card_quiesce() calls below may take card->lock safely.
		 *
		 * paused=true also closes the window against sysfs: the
		 * mclk_ndiv store takes the device lock blocking, which the PM
		 * core / nvidia's suspend path may already hold, so a store can
		 * still arrive after this notifier. It therefore re-checks
		 * paused under card->lock (see mclk_ndiv_store) and refuses to
		 * start a transition into a sleep that has already begun; the
		 * only other transition runners are this work (cancelled here
		 * and re-armed by the PM_POST_* arm below) and quiesce itself.
		 */
		WRITE_ONCE(card->paused, true);
		cancel_delayed_work_sync(&card->work);
		dev_dbg(&card->pdev->dev, "a100_unlock: %s: HBM governor paused for sleep\n",
			pci_name(card->pdev));
		/*
		 * a100_card_quiesce() requires the pci device lock: it is what
		 * pins the device in D0 with memory decode on while BAR0 is
		 * touched. A PM notifier must not block on that lock (the driver
		 * core can hold it across the whole sleep transition), so trylock
		 * and leave the restore to the poll work when the device is busy
		 * (M1). Running the quiesce unlocked is exactly the TOCTOU window
		 * that can leave FB_STOP_SET behind without its CLEAR.
		 */
		if (device_trylock(&card->pdev->dev)) {
			a100_card_quiesce(card);
			device_unlock(&card->pdev->dev);
		} else {
			dev_dbg(&card->pdev->dev,
				"a100_unlock: %s: device busy at sleep, HBM restore deferred to the poll work\n",
				pci_name(card->pdev));
		}
		break;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
	case PM_POST_RESTORE:
		/* Notifier context: no card->lock is held here, so the reset
		 * (governor state shared with the transition paths) takes the
		 * lock itself. */
		a100_card_reset_unlocked(card);
		WRITE_ONCE(card->boot_seen, false);
		WRITE_ONCE(card->paused, false);
		dev_dbg(&card->pdev->dev,
			"a100_unlock: %s: HBM governor waiting for firmware after sleep\n",
			pci_name(card->pdev));
		a100_card_queue(card, 0);
		break;
	default:
		break;
	}
	return NOTIFY_DONE;
}

/* ------------------------------------------------------------------ */
/* Start / stop                                                        */
/* ------------------------------------------------------------------ */

int a100_hbm_start(struct a100_card *card)
{
	int ret;

	INIT_DELAYED_WORK(&card->work, a100_hbm_work);
	card->pm_nb.notifier_call = a100_pm_notify;
	/* Quiesce first, before any other sleeper in the chain. */
	card->pm_nb.priority = INT_MAX;

	ret = register_pm_notifier(&card->pm_nb);
	if (ret) {
		dev_warn(&card->pdev->dev,
			 "a100_unlock: %s: cannot register the sleep notifier (%d)\n",
			 pci_name(card->pdev), ret);
		return ret;
	}
	card->pm_registered = true;

	dev_info(&card->pdev->dev,
		 "a100_unlock: %s: HBM governor registered idle_ms=%d idle_ndiv=%d poll_ms=%d "
		 "transition=fb-stop\n",
		 pci_name(card->pdev), a100_hbm_idle_ms, a100_hbm_idle_ndiv, A100_POLL_MS);
	a100_card_queue(card, 0);
	return 0;
}

void a100_hbm_stop(struct a100_card *card)
{
	WRITE_ONCE(card->stopping, true);
	if (card->pm_registered) {
		unregister_pm_notifier(&card->pm_nb);
		card->pm_registered = false;
	}
	cancel_delayed_work_sync(&card->work);
}
