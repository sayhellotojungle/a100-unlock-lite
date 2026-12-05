// SPDX-License-Identifier: GPL-2.0-only
/*
 * a100_unlock runtime layer - tunable HBM (memory) clock.
 *
 * Derived from gpu-unlock 3.0.0-beta (GPL-2.0-only), kernel/gpu_unlock/hbm.c
 * (fb_stop()/fb_start()/refresh()/pll_wait()/set_clock(), the sequence that is
 * already verified to work while the out-of-tree nvidia driver owns the card)
 * and from cmpunlocker (GPL-2.0-only), driver/inc/cmp_hbm_ndiv_impl.h (NDIV
 * register semantics and the "only touch the NDIV field" policy).
 *
 * This file owns everything that can move the memory clock:
 *   - the per-card FB-stop ownership and the HBM PLL primitives,
 *   - the user-visible NDIV target (module parameter and sysfs),
 *   - the card list and the /sys/kernel/a100_unlock directory,
 *   - the api.h entry points a100_runtime_{init,exit,add,remove}().
 *
 * Rules that must not be relaxed:
 *   - f_MHz = 27 * NDIV / MDIV / PLDIV, and only NDIV (COEFF bits[15:8]) is
 *     ever modified, so MDIV and PLDIV keep the values the VBIOS/GSP
 *     programmed. Because PLDIV never changes, the bypass leg of
 *     a100_pll_apply() is defensive only.
 *   - Writes always go to the multicast aliases (0x0098bc90 / 0x0098bc98) and
 *     every write is followed by the serial-priv fence at 0x001211fc plus a
 *     20ns delay. Reads always come from the per-instance
 *     0x00900000 + i * 0x4000 window.
 *   - A clock change only ever happens between FB stop and FB start, in the
 *     order stop -> shorten refresh -> switch PLL -> wait for LOCK per
 *     instance -> restore refresh -> start. If we still hold the stop and the
 *     PLL state is unknown, traffic stays stopped: never hand flow back to a
 *     memory controller whose clock we cannot account for.
 */
#include <linux/device.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/list.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/timekeeping.h>
#include <linux/types.h>

#include "internal.h"

/* /sys/kernel/a100_unlock */
static struct kobject *a100_sysfs;
static bool a100_status_published;
static LIST_HEAD(a100_cards);
static DEFINE_MUTEX(a100_cards_lock);

int a100_reason(struct a100_card *card, int error, const char *reason, u32 reg, u32 value)
{
	card->reason = reason;
	card->reg = reg;
	card->value = value;
	return error;
}

/* ------------------------------------------------------------------ */
/* Card list                                                           */
/* ------------------------------------------------------------------ */

static struct a100_card *a100_card_get(struct pci_dev *pdev)
{
	struct a100_card *card;

	list_for_each_entry(card, &a100_cards, node)
		if (card->pdev == pdev)
			return card;
	return NULL;
}

/*
 * Resolve the card a sysfs attribute belongs to from its kobject. A racing
 * removal is handled in two layers, NOT by the ordering claimed by an earlier
 * version of this comment: a100_runtime_remove() list_del()s the card from
 * a100_cards BEFORE a100_card_teardown() reaches sysfs_remove_group(), so after
 * that list_del a lookup here already returns NULL. card->dead (set at the top
 * of teardown) is the second guard: an attribute call that resolved the card
 * just before the list removal still checks dead under card->lock before it
 * touches the transition paths, so it bails with -ENODEV instead of running a
 * transition that is about to lose BAR0. sysfs_remove_group() in
 * a100_card_release() is what finally drains every in-flight show()/store().
 */
static struct a100_card *a100_card_from_kobj(struct kobject *kobj)
{
	struct a100_card *card;

	mutex_lock(&a100_cards_lock);
	list_for_each_entry(card, &a100_cards, node) {
		if (card->kobj == kobj) {
			mutex_unlock(&a100_cards_lock);
			return card;
		}
	}
	mutex_unlock(&a100_cards_lock);
	return NULL;
}

/* Checked by every show()/store() under card->lock so a removal that began
 * after the kobject lookup still makes the attribute return -ENODEV. */
static bool a100_card_is_dead(struct a100_card *card)
{
	bool dead;

	mutex_lock(&card->lock);
	dead = card->dead;
	mutex_unlock(&card->lock);
	return dead;
}

/* ------------------------------------------------------------------ */
/* Profile capture                                                     */
/* ------------------------------------------------------------------ */

/*
 * The PLMs that gate host writes to the HBM PLL and to the refresh
 * programming are opened by the boot-time privileged transaction in the core.
 *
 * On an A100 VBIOS those two windows are not exposed at all: they read back
 * all-ones while the per-instance PLL configuration, the refresh register, the
 * geometry and the feature block are all live (measured; see the probe in
 * tools/ga100_probe). Treating an unreadable PLM as "access denied" therefore
 * refused every clock transition on exactly the cards this module runs on,
 * even though the whole rest of the chain was readable. An unreadable window
 * now means "no gate to inspect here" and the write path proves itself the
 * only way it can: by reading the coefficient back.
 */
static int a100_plm_check(struct a100_card *card, u32 first)
{
	struct {
		u32 value;
		u32 offset;
	} gate[] = {
		{ readl(card->bar + first + A100_FBPA_PLL_PLM),
		  first + A100_FBPA_PLL_PLM },
		{ readl(card->bar + first + A100_FBPA_REFRESH_PLM),
		  first + A100_FBPA_REFRESH_PLM },
	};
	unsigned int i;

	/*
	 * Each gate is judged on its own. An unreadable window means it is not
	 * mapped on this VBIOS (see above), but that says nothing about the
	 * other one: short-circuiting the pair on either unreadable value would
	 * accept a gate this card has explicitly closed.
	 */
	for (i = 0; i < ARRAY_SIZE(gate); i++) {
		if (inaccessible(gate[i].value))
			continue;	/* no window here, nothing to judge */
		if (gate[i].value & A100_PLM_HOST_WRITE)
			continue;
		if (!card->plm_warned) {
			card->plm_warned = true;
			dev_warn(&card->pdev->dev,
				 "a100_unlock: %s: HBM clock writes are locked "
				 "(reg=%#010x value=%#010x): the boot-time privileged "
				 "transaction did not grant host write access, so NDIV cannot be "
				 "changed at run time\n",
				 pci_name(card->pdev), gate[i].offset, gate[i].value);
		}
		return a100_reason(card, -EACCES, "HBM PLL/refresh PLM closed",
				   gate[i].offset, gate[i].value);
	}
	return 0;
}

/*
 * Enumerate the present memory controllers into @mask/@first. @learn_refresh
 * says whether the busy refresh interval may be (re)learned from the register:
 * only a real capture (clocks known to be at the busy profile) passes true.
 * a100_profile_refresh() runs in the middle of a transition, when a100_refresh()
 * may already have shortened the interval, and re-learning there would latch the
 * shortened value as the busy baseline (M5). A never-seen instance (entry 0) is
 * filled even when @learn_refresh is false so a late enumeration cannot leave a
 * zero busy interval.
 */
static int a100_instances_scan(struct a100_card *card, u32 *mask, u32 *first,
			       bool learn_refresh)
{
	u32 found = 0, lead = 0;
	unsigned int i;

	for (i = 0; i < A100_FBPA_MAX; i++) {
		u32 base = a100_fbpa(i);
		u32 geometry = readl(card->bar + base + A100_FBPA_CFG1);
		u32 plm, refresh;

		/* An instance exists when CFG1 reads back as real data. */
		if (inaccessible(geometry) || !geometry)
			continue;
		plm = readl(card->bar + base + A100_FBPA_REFRESH_PLM);
		/*
		 * Only a PLM that is readable and explicitly closed is a refusal.
		 * An unreadable one means the window is not mapped on this VBIOS
		 * (an A100 VBIOS does exactly that, see a100_plm_check), and the
		 * refresh register right below it is the real test of whether
		 * this instance can be driven.
		 */
		if (!inaccessible(plm) && !(plm & A100_PLM_HOST_WRITE))
			return a100_reason(card, -EAGAIN, "refresh access closed",
					   base + A100_FBPA_REFRESH_PLM, plm);
		refresh = readl(card->bar + base + A100_FBPA_REFRESH);
		if (inaccessible(refresh) || !(refresh & A100_REFRESH_MASK))
			return a100_reason(card, -EAGAIN, "invalid refresh",
					   base + A100_FBPA_REFRESH, refresh);
		if (!found)
			lead = base;
		found |= 1u << i;
		if (learn_refresh || !card->busy_refresh[i])
			card->busy_refresh[i] = refresh;
	}
	if (!found)
		return a100_reason(card, -EAGAIN, "no accessible memory controllers",
				   A100_FBPA_BASE + A100_FBPA_CFG1, 0);
	*mask = found;
	*first = lead;
	return 0;
}

int a100_profile_capture(struct a100_card *card)
{
	u32 mask = 0, first = 0, coeff, cfg;
	int ret;

	if (!card->bar)
		return -ENODEV;
	ret = a100_instances_scan(card, &mask, &first, true);
	if (ret)
		return ret;
	cfg = readl(card->bar + first + A100_FBPA_PLL_CFG);
	coeff = readl(card->bar + first + A100_FBPA_PLL_COEFF);
	if (inaccessible(cfg) || (cfg & (A100_PLL_LOCK | A100_PLL_ENABLE |
					  A100_PLL_UNSTABLE)) !=
	    (A100_PLL_LOCK | A100_PLL_ENABLE) ||
	    (cfg & A100_PLL_BYPASS))
		return a100_reason(card, -EAGAIN, "HBM PLL not ready",
				   first + A100_FBPA_PLL_CFG, cfg);
	if (inaccessible(coeff) || !(coeff & A100_PLL_MDIV_MASK) ||
	    !(coeff & A100_PLL_PLDIV_MASK))
		return a100_reason(card, -EAGAIN, "invalid HBM PLL coefficient",
				   first + A100_FBPA_PLL_COEFF, coeff);
	ret = a100_plm_check(card, first);
	if (ret)
		return ret;

	card->fbpas = mask;
	card->first_fbpa = first;
	if (!card->stock_coeff) {
		/* Boot-time capture: the reference the sysfs write of 0 returns
		 * to, and the MDIV/PLDIV every later write inherits. */
		card->stock_coeff = coeff;
		dev_info(&card->pdev->dev,
			 "a100_unlock: %s: HBM profile captured coeff=%#010x ndiv=%u mdiv=%u "
			 "pldiv=%u %uMHz fbpas=%#x first=%#x\n",
			 pci_name(card->pdev), coeff, a100_coeff_ndiv(coeff),
			 a100_coeff_mdiv(coeff), a100_coeff_pldiv(coeff),
			 a100_coeff_mhz(coeff), mask, first);
	}
	card->busy_coeff = coeff;
	card->idle_coeff = a100_coeff_with_ndiv(coeff,
		(u32)clamp(a100_hbm_idle_ndiv, 1, A100_NDIV_MAX));
	card->profile = true;
	card->reason = NULL;
	return 0;
}

/*
 * Re-read the instance mask and the leading FBPA just before a transition; a
 * hot reset or a driver reload can change the mask, and a stale mask would
 * leave one memory controller stopped. This runs while a100_refresh() may have
 * already shortened the interval, so it must NOT re-learn busy_refresh[] from the
 * register (M5): pass learn_refresh=false and let a real capture own that
 * baseline.
 */
int a100_profile_refresh(struct a100_card *card)
{
	u32 mask = 0, first = 0;
	int ret = a100_instances_scan(card, &mask, &first, false);

	if (!ret) {
		card->fbpas = mask;
		card->first_fbpa = first;
	}
	return ret;
}

/*
 * The HBM governor and the manual clock share every bit of cached hardware
 * state, so a lost gate (driver unbind, suspend, failed access) drops it all.
 * The saved profile survives while we are still idle or still hold the stop,
 * exactly as gpu-unlock does, because that state must be unwound first.
 *
 * Every field touched here is read by the transition paths under card->lock,
 * so callers must hold it - the gate-failure branch of the poll work, the PM
 * post-suspend notifier and the tail of a100_card_quiesce() run unlocked and
 * use a100_card_reset_unlocked() instead. Dropping the profile also marks the
 * cached sysfs telemetry stale: with no profile there is nothing that proves
 * the cached reading still describes the hardware.
 */
void a100_card_reset(struct a100_card *card)
{
	card->baseline = false;
	card->counters = 0;
	card->active_counters = 0;
	card->mclk_blocked = false;
	if (!card->idle && !card->fb_stopped) {
		card->profile = false;
		WRITE_ONCE(card->stat_valid, false);
	}
	/*
	 * Deliberately no a100_card_drop_ownership_if_quiet() here: resets run
	 * from gate-failure and notifier paths that cannot verify against the
	 * hardware, and a reference may only be handed back after a verified
	 * quiet transition (a100_clock_restore_busy(), a100_clock_changed(),
	 * the governor's restore, the gate-verified path of
	 * a100_card_quiesce()) or by the fully quiesced clean teardown. If the
	 * flags here read quiet while an unwind is still pending, keeping the
	 * reference is the conservative error.
	 */
}

void a100_card_reset_unlocked(struct a100_card *card)
{
	mutex_lock(&card->lock);
	a100_card_reset(card);
	mutex_unlock(&card->lock);
}

/* ------------------------------------------------------------------ */
/* Serial-priv writes                                                  */
/* ------------------------------------------------------------------ */

static void a100_write(struct a100_card *card, u32 reg, u32 value)
{
	writel(value, card->bar + reg);
	writel(0, card->bar + A100_PRI_FENCE);
	/* NVIDIA's HBM sequence documents a serial-priv fence ordering hole. */
	ndelay(20);
}

static void a100_mc_write(struct a100_card *card, u32 reg, u32 value)
{
	/* Multicast: one write reaches every present FBPA. */
	a100_write(card, reg, value);
}

static void a100_write_drain(struct a100_card *card)
{
	unsigned int i;

	for (i = 0; i < A100_WRITE_DRAIN; i++)
		readl(card->bar + card->first_fbpa + A100_FBPA_PLL_CFG);
}

/* ------------------------------------------------------------------ */
/* Ownership lifetime (pre-exit module pin)                            */
/* ------------------------------------------------------------------ */

/*
 * While this card holds the framebuffer stop, or idles on our slow clock,
 * unloading the module must be impossible: teardown would otherwise orphan a
 * stop nobody can clear any more (a hung memory controller) or drop the
 * profile the next load needs to unwind it. Claiming a module reference during
 * unload is too late to work: rmmod has already passed the refcount gate when
 * module_exit runs, and __module_get() is a bare unguarded refcount increment
 * in every kernel this module is built for (verified against v6.8 and v6.14
 * kernel/module/main.c). The reference is therefore claimed here, up front,
 * at the exact points the risky hardware state is entered, through the
 * state-checked try_module_get(): if the module is already leaving, the
 * transition is refused instead of started, and the "keep the module until
 * power off" promise made by a100_card_teardown() is backed by a reference
 * that was really taken while the module was LIVE.
 *
 * Both helpers require card->lock. card->owns_ref keeps the take/drop exactly
 * balanced across the two states that need it (fb_stopped, idle): a take is
 * idempotent while claimed, and a drop only fires once both states are gone.
 */
bool a100_card_take_ownership(struct a100_card *card)
{
	if (card->owns_ref)
		return true;
	if (!try_module_get(THIS_MODULE))
		return false;
	card->owns_ref = true;
	return true;
}

void a100_card_drop_ownership_if_quiet(struct a100_card *card)
{
	if (!card->fb_stopped && !card->idle && card->owns_ref) {
		card->owns_ref = false;
		module_put(THIS_MODULE);
	}
}

/* ------------------------------------------------------------------ */
/* Framebuffer stop ownership                                          */
/* ------------------------------------------------------------------ */

static int a100_fb_wait(struct a100_card *card, bool stopped)
{
	u32 value = 0;
	unsigned int i;

	for (i = 0; i < A100_FB_WAIT_TRIES; i++) {
		value = readl(card->bar + A100_FB_STOP_INPUT);
		if (inaccessible(value))
			return a100_reason(card, -EIO, "HBM FB stop ACK unreadable",
					   A100_FB_STOP_INPUT, value);
		if (!!(value & A100_FB_STOP) == stopped)
			return 0;
		udelay(1);
	}
	return a100_reason(card, -ETIMEDOUT,
			   stopped ? "HBM FB stop ACK timeout" : "HBM FB resume ACK timeout",
			   A100_FB_STOP_INPUT, value);
}

/*
 * Ownership rules, unchanged from the verified gpu-unlock sequence:
 *   - a stop request asserted by firmware or another owner is never cleared by
 *     us, and we fail with -EBUSY instead of riding on it,
 *   - our own request from an earlier failed transition is reused,
 *   - an ACK that is still set while we believe we released the stop means the
 *     previous release lost its falling edge, so this is -EBUSY too.
 */
int a100_fb_stop(struct a100_card *card)
{
	u32 request = readl(card->bar + A100_FB_STOP_OUTPUT);
	u32 ack = readl(card->bar + A100_FB_STOP_INPUT);

	if (inaccessible(request) || inaccessible(ack))
		return a100_reason(card, -EIO, "HBM FB stop state unreadable",
				   inaccessible(request) ? A100_FB_STOP_OUTPUT : A100_FB_STOP_INPUT,
				   inaccessible(request) ? request : ack);
	if (request & A100_FB_STOP) {
		if (card->fb_stopped)
			return a100_fb_wait(card, true);
		return a100_reason(card, -EBUSY, "HBM FB stop already owned",
				   A100_FB_STOP_OUTPUT, request);
	}
	if ((ack & A100_FB_STOP) && !card->fb_stopped)
		return a100_reason(card, -EBUSY, "HBM FB stop ACK still set",
				   A100_FB_STOP_INPUT, ack);
	/*
	 * Pre-exit lifetime protection: claim the ownership reference before
	 * the stop is asserted, while asserting it can still be refused
	 * without leaving the hardware disturbed. A module that is already
	 * going away must not be able to start a transition it cannot
	 * guarantee to unwind.
	 */
	if (!card->fb_stopped && !a100_card_take_ownership(card))
		return a100_reason(card, -EBUSY,
				   "module is going away, not taking the HBM framebuffer stop",
				   A100_FB_STOP_OUTPUT, request);
	/*
	 * Snapshot the controllers this stop is asserted against. The
	 * fail-closed release checks fbpas | stopped_mask, so a later
	 * re-enumeration that loses a controller can never shrink the set of
	 * affected instances that must be proven locked before traffic comes
	 * back (a100_fbpas_all_known_locked()). Union, so a stop reused across
	 * an entry-recovery re-capture only ever grows the watched set.
	 */
	card->stopped_mask |= card->fbpas;
	WRITE_ONCE(card->fb_stopped, true);
	writel(A100_FB_STOP, card->bar + A100_FB_STOP_SET);
	writel(0, card->bar + A100_PRI_FENCE);
	ndelay(20);
	request = readl(card->bar + A100_FB_STOP_OUTPUT);
	if (inaccessible(request) || !(request & A100_FB_STOP))
		return a100_reason(card, -EIO, "HBM FB stop request did not latch",
				   A100_FB_STOP_OUTPUT, request);
	return a100_fb_wait(card, true);
}

int a100_fb_start(struct a100_card *card)
{
	u32 request;
	unsigned int i;
	int ret;

	/* NVIDIA's FB-start sequence issues the software refresh reference
	 * first so the memory clocks keep running across the release. */
	for (i = 0; i < A100_FBPA_MAX; i++)
		if (card->fbpas & (1u << i))
			writel(1, card->bar + a100_fbpa(i) + A100_FBPA_SOFTWARE_REF);
	writel(0, card->bar + A100_PRI_FENCE);
	ndelay(20);
	writel(A100_FB_STOP, card->bar + A100_FB_STOP_CLEAR);
	writel(0, card->bar + A100_PRI_FENCE);
	ndelay(20);
	request = readl(card->bar + A100_FB_STOP_OUTPUT);
	if (inaccessible(request) || (request & A100_FB_STOP))
		return a100_reason(card, -EIO, "HBM FB resume request did not clear",
				   A100_FB_STOP_OUTPUT, request);
	ret = a100_fb_wait(card, false);
	if (!ret) {
		/* Verified release: the stop request cleared and the ACK fell,
		 * so the snapshotted controllers are accounted for no more -
		 * the next a100_fb_stop() takes a fresh snapshot. */
		WRITE_ONCE(card->fb_stopped, false);
		card->stopped_mask = 0;
	}
	return ret;
}

/* ------------------------------------------------------------------ */
/* Refresh intervals                                                   */
/* ------------------------------------------------------------------ */

/*
 * Shorten the interval before increasing the clock and lengthen it again after
 * decreasing it. Anything outside the interval field is preserved, and an
 * interval that is already on the right side of the target is left alone.
 */
static int a100_refresh(struct a100_card *card, bool idle, bool before)
{
	unsigned int i;

	for (i = 0; i < A100_FBPA_MAX; i++) {
		u32 addr, value, target, old;

		if (!(card->fbpas & (1u << i)))
			continue;
		addr = a100_fbpa(i) + A100_FBPA_REFRESH;
		value = readl(card->bar + addr);
		if (inaccessible(value))
			return a100_reason(card, -EIO, "refresh read failed", addr, value);
		old = value & A100_REFRESH_MASK;
		target = idle ? A100_IDLE_REFRESH << 3 : card->busy_refresh[i] & A100_REFRESH_MASK;
		if (target == old || (target < old) != before)
			continue;
		writel((value & ~A100_REFRESH_MASK) | target, card->bar + addr);
		writel(0, card->bar + A100_PRI_FENCE);
		ndelay(20);
		value = readl(card->bar + addr);
		if (inaccessible(value) || (value & A100_REFRESH_MASK) != target)
			return a100_reason(card, -EIO, "refresh readback mismatch", addr, value);
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* PLL                                                                 */
/* ------------------------------------------------------------------ */

static int a100_pll_wait(struct a100_card *card, u32 coeff, bool bypass, const char *phase)
{
	u32 expected = A100_PLL_LOCK | A100_PLL_ENABLE |
		       (bypass ? A100_PLL_BYPASS : 0);
	unsigned int i;

	/*
	 * Bound each instance's wait by wall-clock time rather than a fixed
	 * spin count: the whole loop runs under the pci device lock, so an HBM
	 * PLL that never locks must not be able to hold that lock for an
	 * unbounded time (M7). A100_PLL_WAIT_MS per leg is orders of magnitude
	 * past a real lock. Non-present instances are skipped up front so we
	 * never poll a register that does not exist.
	 */
	for (i = 0; i < A100_FBPA_MAX; i++) {
		u32 reg = a100_fbpa(i) + A100_FBPA_PLL_CFG, value = 0;
		ktime_t deadline;

		if (!(card->fbpas & (1u << i)))
			continue;

		deadline = ktime_add_ms(ktime_get(), A100_PLL_WAIT_MS);
		for (;;) {
			reg = a100_fbpa(i) + A100_FBPA_PLL_CFG;
			value = readl(card->bar + reg);
			if (!inaccessible(value) &&
			    (value & (A100_PLL_LOCK | A100_PLL_ENABLE | A100_PLL_BYPASS |
				      A100_PLL_UNSTABLE)) == expected) {
				reg = a100_fbpa(i) + A100_FBPA_PLL_COEFF;
				value = readl(card->bar + reg);
				if (value == coeff)
					break;
			}
			if (ktime_after(ktime_get(), deadline))
				return a100_reason(card, -ETIMEDOUT, phase, reg, value);
			usleep_range(50, 100);
		}
	}
	return 0;
}

/*
 * Program COEFF to @coeff through the multicast alias and wait for every
 * instance to lock. Called with the framebuffer stopped and card->lock held.
 *
 * The bypass dance is only taken when PLDIV differs, which this module never
 * causes; it is kept from the reference so that a VBIOS/GSP change of PLDIV
 * under us cannot silently glitch the memory clock.
 */
int a100_pll_apply(struct a100_card *card, u32 coeff)
{
	u32 addr = card->first_fbpa + A100_FBPA_PLL_COEFF;
	u32 old = readl(card->bar + addr);
	u32 cfg = readl(card->bar + card->first_fbpa + A100_FBPA_PLL_CFG);
	bool bypass = (old ^ coeff) & A100_PLL_PLDIV_MASK;
	int ret;

	if (inaccessible(old))
		return a100_reason(card, -EIO, "HBM PLL coefficient unreadable", addr, old);
	if (inaccessible(cfg))
		return a100_reason(card, -EIO, "HBM PLL config unreadable",
				   card->first_fbpa + A100_FBPA_PLL_CFG, cfg);
	if (old != card->busy_coeff && old != card->idle_coeff)
		return a100_reason(card, -EIO, "HBM PLL configuration changed", addr, old);
	if ((cfg & (A100_PLL_LOCK | A100_PLL_ENABLE | A100_PLL_BYPASS |
		    A100_PLL_UNSTABLE)) != (A100_PLL_LOCK | A100_PLL_ENABLE))
		return a100_reason(card, -EIO, "HBM PLL not ready for transition",
				   card->first_fbpa + A100_FBPA_PLL_CFG, cfg);
	if (coeff == old)
		return 0;

	if (bypass) {
		/* Isolate the post divider from the active output; keep the VCO
		 * enabled and retain the trained timings and delay lines. */
		a100_mc_write(card, A100_PLL_MC_CFG, cfg | A100_PLL_BYPASS);
		ret = a100_pll_wait(card, old, true, "HBM bypass entry timeout");
		if (ret)
			goto rollback;
		udelay(2);
	}
	a100_mc_write(card, A100_PLL_MC_COEFF, coeff);
	a100_write_drain(card);
	ret = a100_pll_wait(card, coeff, bypass, "HBM PLL lock/coefficient timeout");
	if (ret)
		goto rollback;
	if (bypass) {
		a100_mc_write(card, A100_PLL_MC_CFG, cfg);
		udelay(2);
		ret = a100_pll_wait(card, coeff, false, "HBM bypass exit timeout");
		if (ret)
			goto rollback;
	}
	card->stat_coeff = coeff;
	return 0;

rollback:
	/* Restore both the coefficient field and the clock selection, whichever
	 * leg failed. The caller keeps the framebuffer stopped. */
	if (bypass) {
		a100_mc_write(card, A100_PLL_MC_CFG, cfg | A100_PLL_BYPASS);
		udelay(2);
	}
	a100_mc_write(card, A100_PLL_MC_COEFF, old);
	a100_write_drain(card);
	if (bypass) {
		a100_mc_write(card, A100_PLL_MC_CFG, cfg);
		udelay(2);
	}
	return ret;
}

/* ------------------------------------------------------------------ */
/* FB-stop recovery state machine (B1 / B2)                              */
/* ------------------------------------------------------------------ */

/*
 * A live COEFF is "known" only if it is one of the three profiles this module
 * has itself programmed and can therefore account for. Anything else (a value
 * GSP/RM wrote that we never saw, or an inaccessible read) must never be handed
 * live traffic with the framebuffer still running: the whole point of the
 * FB-stop ownership is that we do not release the stop onto an unknown clock.
 */
static bool a100_coeff_known(struct a100_card *card, u32 coeff)
{
	if (!coeff || inaccessible(coeff))
		return false;
	return coeff == card->stock_coeff || coeff == card->busy_coeff ||
	       coeff == card->idle_coeff;
}

/*
 * The fail-closed release rule, as one test: name every affected memory
 * controller and prove that each one is locked and reads back exactly @coeff,
 * or refuse to hand traffic back.
 *
 * Checking only the leading FBPA is not enough for two reasons:
 *   - the PLL coefficient writes go to the multicast alias, so they reach
 *     every present instance - including one that dropped out of our
 *     enumeration and is therefore not being watched any more,
 *   - a healthy leading instance says nothing about the LOCK state or the
 *     coefficient of the other controllers, and traffic released onto an
 *     unaccounted one is exactly the hang this module refuses to cause.
 *
 * An empty mask means the set of affected controllers is not known (no
 * successful enumeration to date), which fails closed the same way: no
 * release onto controllers we cannot name. Callers pass
 * card->fbpas | card->stopped_mask - the live enumeration unioned with the
 * snapshot taken when the stop was asserted - so a scan that failed (or
 * returned a smaller set) while the stop was ours can never omit a
 * controller that is actually affected. @bad_reg/@bad_val must be non-NULL
 * and receive the first offending read for the hold-stop report.
 */
static bool a100_fbpas_all_known_locked(struct a100_card *card, u32 coeff,
					u32 mask, u32 *bad_reg, u32 *bad_val)
{
	unsigned int i;

	if (!mask) {
		*bad_reg = A100_FBPA_BASE + A100_FBPA_CFG1;
		*bad_val = 0;
		return false;
	}
	for (i = 0; i < A100_FBPA_MAX; i++) {
		u32 base = a100_fbpa(i), cfg, live;

		if (!(mask & (1u << i)))
			continue;
		cfg = readl(card->bar + base + A100_FBPA_PLL_CFG);
		if (inaccessible(cfg) ||
		    (cfg & (A100_PLL_LOCK | A100_PLL_ENABLE | A100_PLL_BYPASS |
			    A100_PLL_UNSTABLE)) !=
		    (A100_PLL_LOCK | A100_PLL_ENABLE)) {
			*bad_reg = base + A100_FBPA_PLL_CFG;
			*bad_val = cfg;
			return false;
		}
		live = readl(card->bar + base + A100_FBPA_PLL_COEFF);
		if (inaccessible(live) || live != coeff) {
			*bad_reg = base + A100_FBPA_PLL_COEFF;
			*bad_val = live;
			return false;
		}
	}
	return true;
}

/*
 * Latch the terminal "we are still holding the framebuffer stop but cannot name
 * a safe HBM PLL" state. The stop is deliberately left asserted and the card is
 * reported as needing a power cycle: releasing onto an unknown clock would hang
 * the memory controller, which is strictly worse than a stopped one. Logged
 * once, not every poll, and reflected in the sysfs status line.
 */
static int a100_latch_power_cycle(struct a100_card *card, const char *why,
				  u32 reg, u32 value)
{
	if (!card->needs_power_cycle) {
		card->needs_power_cycle = true;
		dev_err(&card->pdev->dev,
			"a100_unlock: %s: %s (reg=%#x value=%#x): keeping the HBM framebuffer "
			"stop asserted - releasing it onto an unknown PLL would hang the memory "
			"controller; this card needs a power cycle\n",
			pci_name(card->pdev), why, reg, value);
	}
	return a100_reason(card, -EIO, why, reg, value);
}

/*
 * Shared decision for the "unknown HBM PLL while we still own the stop" case,
 * reached from both the failed-transition tail of a100_clock_apply() (B2) and
 * the entry recovery below (B1). It keeps the stop asserted. The first
 * A100_RELEARN_MAX times it drops the profile so the next attempt re-captures
 * whatever COEFF GSP/RM programmed (the busy baseline the guards compare against
 * can only be fixed by relearning it); past that budget it stops churning the
 * framebuffer stop and latches needs_power_cycle instead.
 */
static int a100_unknown_pll_hold_stop(struct a100_card *card, const char *why,
				       u32 reg, u32 cur)
{
	if (card->relearn_attempts >= A100_RELEARN_MAX)
		return a100_latch_power_cycle(card, why, reg, cur);

	card->relearn_attempts++;
	card->profile = false;
	return a100_reason(card, -EIO, why, reg, cur);
}

/*
 * Entry recovery: we arrived with the framebuffer stop still ours. This only
 * happens after a transition failed while owning the stop (a successful one
 * always releases it), so the top of a100_clock_apply() must never let a
 * profile-capture failure early-return here and orphan the stop forever - that
 * is the B1 bug (poll work / restore / quiesce all re-enter through this
 * function and would stop ever sending FB_STOP_CLEAR, hanging the memory
 * controller until the box is power cycled).
 *
 * We relearn opportunistically (a capture brings busy_coeff in line with what
 * the hardware actually holds) and then apply the same conservative known-COEFF
 * test as the transition tail: known -> release the stop and fall through to a
 * normal transition; unknown -> hold the stop under the B2 budget, or latch
 * needs_power_cycle. Returns 0 once the stop has been released; negative means
 * we are still holding it and the caller must not continue.
 */
static int a100_recover_stopped(struct a100_card *card)
{
	u32 reg, cur;

	/* Best effort: a successful capture refreshes busy_coeff to the live
	 * value and is the preferred way out of the stranded state. Its failure
	 * is not fatal here - the known-COEFF test below still works against
	 * the values we cached at the last good capture. */
	if (!card->profile)
		a100_profile_capture(card);

	if (!card->stock_coeff && !card->busy_coeff)
		return a100_unknown_pll_hold_stop(card,
			"HBM stopped with no learnable PLL profile",
			A100_FBPA_BASE + A100_FBPA_PLL_COEFF, 0);

	reg = card->first_fbpa + A100_FBPA_PLL_COEFF;
	cur = readl(card->bar + reg);
	if (!a100_coeff_known(card, cur))
		return a100_unknown_pll_hold_stop(card,
			"HBM stopped with an unknown PLL", reg, cur);

	/*
	 * The leading instance being known is necessary but not sufficient:
	 * the multicast writes of the transition that left us holding the stop
	 * reached every present FBPA, so every controller we have enumerated
	 * must agree that it is locked and on this same known coefficient
	 * before the stop may come off. Anything else keeps the stop under the
	 * B2 relearn budget.
	 */
	if (!a100_fbpas_all_known_locked(card, cur,
					 card->fbpas | card->stopped_mask,
					 &reg, &cur))
		return a100_unknown_pll_hold_stop(card,
			"HBM stopped: not every memory controller is on a known locked PLL",
			reg, cur);

	/* A known, safe clock: hand the memory controller back, then let the
	 * caller re-run a full transition. Clearing the terminal latch here is
	 * correct - this is the release that proves the controller accountable. */
	return a100_fb_start(card);
}

/*
 * The one and only clock-change sequence, shared by the manual NDIV target and
 * the HBM governor so that both obey the FB-stop ownership rules.
 */
int a100_clock_apply(struct a100_card *card, u32 coeff, bool idle)
{
	int ret, resumed;

	if (!card->bar)
		return -ENODEV;

	/*
	 * Terminal state (B1): the stop is asserted and we already proved we
	 * cannot name a safe PLL for it. Do not re-run anything, and above all
	 * do not release it; the poll work will keep landing here, log-free,
	 * until the card is power cycled.
	 */
	if (card->needs_power_cycle)
		return a100_reason(card, -EIO, "HBM clock held pending power cycle", 0, 0);

	/*
	 * B1: if we still own the stop, the wind-down must run FIRST and must
	 * never be skipped by a capture failure. a100_recover_stopped() either
	 * releases the stop (returns 0, fall through to a fresh transition) or
	 * keeps it and tells us why (return, stop intentionally still held).
	 */
	if (card->fb_stopped) {
		ret = a100_recover_stopped(card);
		if (ret)
			return ret;
	}

	if (!card->profile) {
		ret = a100_profile_capture(card);
		if (ret)
			/*
			 * Safe to bail here: we never reached a100_fb_stop(), so
			 * the framebuffer was not disturbed and nothing is left
			 * stopped (the entry recovery above already handled the
			 * "we were holding it" case).
			 */
			return ret;
	}

	ret = a100_fb_stop(card);
	if (ret)
		/* Either somebody else owns the stop or the stop registers are
		 * not readable: in both cases nothing was disturbed. */
		return ret;

	/*
	 * Re-open the HBM PLL write gate now that traffic is stopped.
	 *
	 * The boot-time privileged transaction opens this gate, but the GSP
	 * bring-up that runs when nvidia takes the card undoes it again, so on a
	 * live driver it has to be taken here. Doing it inside the stop is what
	 * makes the guarantee simple: every COEFF write this module can ever
	 * make happens after this line and after the framebuffer stopped.
	 *
	 * The window reads back all-ones on an A100 VBIOS, so there is nothing
	 * to verify here. A gate that did not open leaves the COEFF write
	 * dropped, and a100_pll_apply() catches that on its own readback and
	 * rolls back with the stop still held.
	 */
	a100_mc_write(card, A100_PLL_TOP_PLM, 0xffffffffu);

	/*
	 * A failed re-enumeration while we own the stop must not be swallowed:
	 * with a broken scan the set of affected controllers is not known, and
	 * neither the rest of this transition (which walks the possibly stale
	 * mask) nor a later release onto unnamed controllers is accountable.
	 * Fold it into @ret so the tail below treats the transition as failed.
	 */
	ret = a100_profile_refresh(card);
	if (!ret)
		ret = a100_refresh(card, idle, true);
	if (!ret)
		ret = a100_pll_apply(card, coeff);
	if (!ret)
		ret = a100_refresh(card, idle, false);

	if (!card->fb_stopped)
		return ret;
	{
		u32 expect = coeff, bad_reg = 0, bad_val = 0;
		int ready;

		if (ret) {
			/*
			 * Keep traffic stopped when the rollback could not leave a
			 * known, locked profile behind. B2: the previous code stayed
			 * here forever because card->profile kept the stale busy_coeff,
			 * so every retry hit the same guard. a100_unknown_pll_hold_stop()
			 * clears the profile for a bounded number of relearn rounds and
			 * only then gives up (B1's needs_power_cycle terminal).
			 */
			expect = readl(card->bar + card->first_fbpa +
				       A100_FBPA_PLL_COEFF);
			if (!a100_coeff_known(card, expect))
				return a100_unknown_pll_hold_stop(card,
					"HBM FB resume blocked by unknown PLL",
					card->first_fbpa + A100_FBPA_PLL_COEFF, expect);
		}
		/*
		 * Fail-closed release, on success as well as after a failed
		 * rollback: every enumerated controller must be locked and on
		 * the one coefficient we can account for - the target this
		 * transition programmed when it succeeded, the live (known)
		 * value the rollback left behind when it did not. The wait
		 * bounds the settle, the re-check immediately before
		 * a100_fb_start() catches anything that moved in between.
		 */
		ready = a100_pll_wait(card, expect, false,
				      ret ? "HBM FB resume blocked by PLL timeout"
					  : "HBM FB resume blocked, PLL not settled before release");
		if (ready)
			return ready;
		if (!a100_fbpas_all_known_locked(card, expect,
						 card->fbpas | card->stopped_mask,
						 &bad_reg, &bad_val))
			return a100_unknown_pll_hold_stop(card,
				"HBM FB resume blocked: an affected controller is not on a known locked PLL",
				bad_reg, bad_val);
	}
	resumed = a100_fb_start(card);
	if (resumed)
		return resumed;
	/*
	 * A transition that reached this point released the stop onto a known,
	 * locked clock: the relearn budget (B2) restarts and the terminal latch
	 * (if a previous failure had set it while we still held the stop) is
	 * cleared, because the controller is demonstrably accountable again.
	 */
	card->relearn_attempts = 0;
	card->needs_power_cycle = false;
	return ret;
}

int a100_clock_restore_busy(struct a100_card *card)
{
	int ret;

	if (!card->idle && !card->fb_stopped)
		return 0;
	/*
	 * If we still own the framebuffer stop we MUST reach a100_clock_apply()
	 * even with the profile dropped, because its entry recovery is the only
	 * thing that releases the stop (B1). Only when we hold neither the idle
	 * clock nor the stop is there genuinely nothing to restore.
	 */
	if (!card->profile && !card->fb_stopped)
		return a100_reason(card, -EAGAIN, "no HBM profile", 0, 0);
	if (!a100_pri_booted(card->bar))
		return -EAGAIN;
	ret = a100_clock_apply(card, card->busy_coeff, false);
	if (ret)
		return ret;
	/*
	 * Verified quiet: a100_clock_apply() only returns 0 after the
	 * fail-closed tail released the stop onto a known locked clock, so the
	 * idle claim is over - clear it and hand back the ownership reference
	 * that the stop/idle acquisition took. Runs under the caller's
	 * card->lock (the quiesce and governor paths both hold it here). When
	 * the apply failed the stop or the unknown state is still ours and the
	 * reference stays claimed with it.
	 */
	WRITE_ONCE(card->idle, false);
	a100_card_drop_ownership_if_quiet(card);
	return 0;
}

/* ------------------------------------------------------------------ */
/* User-visible frequency target                                       */
/* ------------------------------------------------------------------ */

static u32 a100_idle_ndiv(void)
{
	return (u32)clamp(a100_hbm_idle_ndiv, 1, A100_NDIV_MAX);
}

static u32 a100_live_coeff(struct a100_card *card)
{
	return readl(card->bar + card->first_fbpa + A100_FBPA_PLL_COEFF);
}

/* Everything the governor derives from the busy baseline. */
static void a100_recompute_idle_coeff(struct a100_card *card)
{
	card->idle_coeff = a100_coeff_with_ndiv(card->busy_coeff, a100_idle_ndiv());
}

/* Any clock change invalidates the governor's counter baseline: it must
 * re-discover the counters and restart the quiet window from scratch. A
 * successful manual transition ends on the busy profile, so the card is quiet
 * here (the caller's clock_apply released the stop) and the ownership
 * reference can go if nothing risky is left claimed. */
static void a100_clock_changed(struct a100_card *card)
{
	WRITE_ONCE(card->idle, false);
	card->baseline = false;
	card->counters = 0;
	card->active_counters = 0;
	a100_card_update_status(card);
	a100_card_drop_ownership_if_quiet(card);
}

/*
 * @ndiv is the user's request: 0 restores the boot-time stock COEFF, otherwise
 * it must already be inside A100_NDIV_MIN..A100_NDIV_MAX (checked by the
 * callers). Requires card->lock, a successful gate and a captured profile.
 */
int a100_clock_set_ndiv(struct a100_card *card, int ndiv)
{
	u32 stock_ndiv = a100_coeff_ndiv(card->stock_coeff);
	u32 want = ndiv ? (u32)ndiv : stock_ndiv;
	u32 live, base, target;
	bool overclock = want > stock_ndiv;
	int ret;

	if (!card->bar)
		return -ENODEV;
	if (ndiv && (ndiv < A100_NDIV_MIN || ndiv > A100_NDIV_MAX))
		return a100_reason(card, -EINVAL, "NDIV out of range", 0, (u32)ndiv);
	if (!a100_pri_booted(card->bar))
		return -EAGAIN;
	/*
	 * B1: never program a new target while still owning the framebuffer
	 * stop from a previous failed transition - the cached busy_coeff may be
	 * stale and reusing it would build a target out of the wrong MDIV/PLDIV.
	 * Drive clock_apply()'s entry recovery first: it releases the stop and
	 * relearns the profile, after which the target below is computed from a
	 * fresh baseline.
	 */
	if (card->fb_stopped) {
		ret = a100_clock_apply(card, card->busy_coeff, false);
		if (ret)
			return ret;
	}
	if (!card->profile) {
		ret = a100_profile_capture(card);
		if (ret)
			return ret;
		stock_ndiv = a100_coeff_ndiv(card->stock_coeff);
		want = ndiv ? (u32)ndiv : stock_ndiv;
		overclock = want > stock_ndiv;
	}

	/* NDIV is fully specified; every other field is inherited from what is
	 * programmed now, or from the boot-time capture when restoring stock. */
	base = ndiv ? card->busy_coeff : card->stock_coeff;
	target = a100_coeff_with_ndiv(base, want);
	live = a100_live_coeff(card);
	if (!inaccessible(live) && live == target && !card->idle && !card->fb_stopped) {
		card->ndiv_applied = (int)want;
		card->overclock = overclock;
		a100_recompute_idle_coeff(card);
		return 0;
	}

	if (overclock && !card->overclock)
		dev_warn(&card->pdev->dev,
			 "a100_unlock: %s: OVERCLOCK: HBM NDIV %u -> %u (%uMHz -> %uMHz, stock %uMHz); "
			 "memory margins are not guaranteed\n",
			 pci_name(card->pdev), a100_coeff_ndiv(card->busy_coeff), want,
			 a100_coeff_mhz(card->busy_coeff), A100_REF_CLK_MHZ * want /
			 a100_coeff_mdiv(card->busy_coeff) / a100_coeff_pldiv(card->busy_coeff),
			 a100_coeff_mhz(card->stock_coeff));

	ret = a100_clock_apply(card, target, false);
	if (ret) {
		/* busy_coeff is only ever the value believed to be programmed,
		 * so a failed attempt must not leave it pointing at target. */
		if (ret == -EACCES)
			card->mclk_blocked = true;
		return ret;
	}
	if (!card->ndiv_target && card->ndiv_applied == (int)want && !overclock)
		dev_info(&card->pdev->dev,
			 "a100_unlock: %s: HBM clock restored to the boot-time profile (NDIV %u, %uMHz)\n",
			 pci_name(card->pdev), want, A100_REF_CLK_MHZ * want /
			 a100_coeff_mdiv(target) / a100_coeff_pldiv(target));

	card->busy_coeff = target;
	card->ndiv_applied = (int)want;
	card->overclock = overclock;
	a100_recompute_idle_coeff(card);
	a100_clock_changed(card);
	dev_info(&card->pdev->dev,
		 "a100_unlock: %s: HBM NDIV now %u (%uMHz) coeff=%#010x\n",
		 pci_name(card->pdev), want,
		 A100_REF_CLK_MHZ * want / a100_coeff_mdiv(target) / a100_coeff_pldiv(target),
		 target);
	return 0;
}

static bool a100_ndiv_param_valid(int v)
{
	return v == 0 || (v >= A100_NDIV_MIN && v <= A100_NDIV_MAX);
}

/*
 * Called by the poll work with card->lock and the gate held. Keeps the
 * a100_mclk_ndiv module parameter and the hardware in step, which is how the
 * parameter gets applied once, after nvidia has bound and the firmware is up.
 *
 * The parameter is a fallback, not an override (M6): a value written through
 * the sysfs store owns ndiv_target until someone edits the parameter, which is a
 * deliberate hand-back of control. A parameter change therefore only drops the
 * sysfs "user" claim here; the effective target is re-derived below rather than
 * the sysfs value being stomped behind the user's back.
 */
int a100_mclk_maintain(struct a100_card *card)
{
	int ndiv = READ_ONCE(a100_mclk_ndiv);
	u32 live, want;

	if (!card->bar)
		return -ENODEV;
	/* Let the governor's own boot check report why nothing is possible. */
	if (!a100_pri_booted(card->bar))
		return -EAGAIN;

	if (ndiv != card->param_ndiv) {
		WRITE_ONCE(card->param_ndiv, ndiv);
		if (a100_ndiv_param_valid(ndiv)) {
			/* Editing the parameter gives control back to it; we do
			 * NOT touch ndiv_target directly - that happens below on
			 * the !user_override path, so the log and the applied
			 * value cannot disagree. */
			WRITE_ONCE(card->ndiv_user_override, false);
			dev_info(&card->pdev->dev,
				 "a100_unlock: %s: a100_mclk_ndiv=%d, HBM target queued\n",
				 pci_name(card->pdev), ndiv);
		} else {
			dev_warn(&card->pdev->dev,
				 "a100_unlock: %s: ignoring a100_mclk_ndiv=%d, valid values are %d..%d or 0\n",
				 pci_name(card->pdev), ndiv, A100_NDIV_MIN, A100_NDIV_MAX);
		}
	}

	/*
	 * While sysfs owns the target the parameter is inert; otherwise the
	 * (valid) parameter drives it. An out-of-range parameter leaves the last
	 * target untouched (the warn above already said why).
	 */
	if (!card->ndiv_user_override && a100_ndiv_param_valid(card->param_ndiv))
		WRITE_ONCE(card->ndiv_target, card->param_ndiv);

	if (card->idle || card->mclk_blocked)
		return 0;
	if (card->profile) {
		live = a100_live_coeff(card);
		want = (u32)a100_mclk_target_ndiv(card);
		if (inaccessible(live)) {
			/* Stale profile: force a re-capture on the next round. */
			card->profile = false;
			return -EIO;
		}
		if ((u32)a100_coeff_ndiv(live) == want) {
			card->ndiv_applied = (int)want;
			return 0;
		}
		/*
		 * A target of 0 ("keep the boot profile", the default) is an
		 * instruction to stay out of the driver's way, not to pin the
		 * stock NDIV against it. A live clock that differs from stock
		 * when this module never programmed the clock (ndiv_applied is
		 * still -1), or last left it exactly at stock, is the nvidia
		 * driver's own DVFS decision - reprogramming it every poll
		 * would fight the driver, so return without touching anything.
		 * A past override (ndiv_applied >= 0 and different from the
		 * stock target) is still ours to unwind, exactly once, through
		 * a100_clock_set_ndiv() below.
		 */
		if (!card->ndiv_target &&
		    (card->ndiv_applied < 0 || card->ndiv_applied == (int)want))
			return 0;
	}
	return a100_clock_set_ndiv(card, card->ndiv_target);
}

/* ------------------------------------------------------------------ */
/* Cached status for sysfs                                             */
/* ------------------------------------------------------------------ */

/*
 * Only ever called from the poll work and from gated store paths, with a
 * successful gate, under card->lock. The show() readers take no lock, so every
 * field goes out through WRITE_ONCE.
 *
 * stat_valid is the honesty flag for that cached telemetry: it is set only
 * when this call actually read a live PLL coefficient. The last reading must
 * never be presented as fresh when the profile is gone or the read came back
 * as an error pattern (a100_card_reset() clears it too, for the paths where
 * the gate is lost and no refresh happens at all). The cosmetic feature bits
 * keep their fail-closed false: an unreadable "not unlocked" is the only
 * answer they may show.
 */
void a100_card_update_status(struct a100_card *card)
{
	u32 ss0 = readl(card->bar + A100_SM_SPEED_0);
	u32 ss1 = readl(card->bar + A100_SM_SPEED_1);
	u32 ecc = readl(card->bar + A100_FEAT_ECC_READOUT);
	u32 hbm = readl(card->bar + A100_FBPA_HBM_CFG0);
	u32 p2p = readl(card->bar + A100_P2P_SECURE);

	/* Never read a PLL instance we have not enumerated: first_fbpa is only
	 * meaningful once the profile has been captured. */
	if (card->profile) {
		u32 coeff = a100_live_coeff(card);

		if (!inaccessible(coeff)) {
			WRITE_ONCE(card->stat_coeff, coeff);
			WRITE_ONCE(card->stat_ndiv, a100_coeff_ndiv(coeff));
			WRITE_ONCE(card->stat_mhz, a100_coeff_mhz(coeff));
			WRITE_ONCE(card->stat_valid, true);
		} else {
			WRITE_ONCE(card->stat_valid, false);
		}
	} else {
		WRITE_ONCE(card->stat_valid, false);
	}
	WRITE_ONCE(card->stat_fma,
		   !inaccessible(ss0) && !inaccessible(ss1) &&
		   ss0 == A100_SM_SPEED_0_VALUE && ss1 == A100_SM_SPEED_1_VALUE);
	WRITE_ONCE(card->stat_ecc,
		   !inaccessible(ecc) && !inaccessible(hbm) &&
		   (ecc & (1u << 15)) && (ecc & (1u << 16)) && (hbm & (1u << 9)));
	WRITE_ONCE(card->stat_p2p, !inaccessible(p2p) && p2p == 0);
}

/* The NDIV the user wants right now: the sysfs/parameter target, or the
 * boot-time value when the override is switched off. */
int a100_mclk_target_ndiv(struct a100_card *card)
{
	if (card->ndiv_target)
		return card->ndiv_target;
	return (int)a100_coeff_ndiv(card->stock_coeff);
}

/* ------------------------------------------------------------------ */
/* sysfs: /sys/kernel/a100_unlock                                      */
/* ------------------------------------------------------------------ */

/* Which knob is currently authoritative for ndiv_target (M6). Read from the
 * lockless show() paths, so every field comes in through READ_ONCE. */
static const char *a100_ndiv_src(struct a100_card *card)
{
	if (READ_ONCE(card->ndiv_user_override))
		return "sysfs";
	if (a100_ndiv_param_valid(READ_ONCE(card->param_ndiv)) &&
	    READ_ONCE(card->param_ndiv) != 0)
		return "param";
	return "boot";
}

/*
 * One line per card, and the only thing between the hardware and
 * `a100-config status`. Every field is a cached reading or a flag, never a
 * register access, and the whole line is assembled without the device lock.
 *
 * The link fields say three separate things, because they are three separate
 * questions an operator asks in that order: was a generation asked for
 * (link_ask), has the ladder run for this driver init (link_walk), and what the
 * card's own LnkSta reports now (link_gen, 0 = config space never answered).
 * Keeping them apart is what makes "Gen4 was refused", "Gen4 was not asked for"
 * and "Gen4 was trained and then lost" three different readings instead of one
 * ambiguous one. bar1_mib is BAR1 as the kernel sees it: peer access and
 * GPUDirect Storage reach the framebuffer through it, so its size, not the
 * driver's capacity report, is what decides whether those two can exist.
 */
static int a100_status_line(struct a100_card *card, char *buf, size_t size)
{
	bool d0 = card->pdev->current_state == PCI_D0;

	return scnprintf(buf, size,
			 "pci=%s bound=%d d0=%d mclk=%uMHz ndiv=%u mclk_valid=%d ndiv_src=%s idle=%d fma=%d ecc=%d p2p=%d fb_stopped=%d needs_power_cycle=%d resume_lost=%d link_ask=%u link_walk=%d link_gen=%u bar1_mib=%llu",
			 pci_name(card->pdev), READ_ONCE(card->bound), d0,
			 READ_ONCE(card->stat_mhz), READ_ONCE(card->stat_ndiv),
			 READ_ONCE(card->stat_valid),
			 a100_ndiv_src(card),
			 READ_ONCE(card->idle), READ_ONCE(card->stat_fma),
			 READ_ONCE(card->stat_ecc), READ_ONCE(card->stat_p2p),
			 READ_ONCE(card->fb_stopped), READ_ONCE(card->needs_power_cycle),
			 READ_ONCE(card->resume_lost),
			 READ_ONCE(card->stat_link_ask), READ_ONCE(card->link_walked),
			 READ_ONCE(card->stat_link_gen),
			 (unsigned long long)(READ_ONCE(card->stat_bar1) >> 20));
}

static ssize_t card_status_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct a100_card *card = a100_card_from_kobj(kobj);

	if (!card || a100_card_is_dead(card))
		return -ENODEV;
	return a100_status_line(card, buf, PAGE_SIZE);
}

static ssize_t a100_status_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	size_t size = PAGE_SIZE;
	struct a100_card *card;
	int len = 0, n;

	mutex_lock(&a100_cards_lock);
	list_for_each_entry(card, &a100_cards, node) {
		if (size <= 1)
			break;
		if (len) {
			n = scnprintf(buf + len, size, "; ");
			len += n;
			size -= n;
		}
		n = a100_status_line(card, buf + len, size);
		len += n;
		size -= n;
	}
	mutex_unlock(&a100_cards_lock);
	return len;
}

/*
 * The cached reading is telemetry only as long as it is fresh: without
 * stat_valid (no profile, gate lost, or an error-pattern read) there is no
 * live measurement behind the number, and the stale cache must not be
 * presented as one. 0 is not a reachable real HBM frequency (a valid COEFF
 * has nonzero MDIV and PLDIV), so it doubles as the "no fresh reading"
 * answer here and in the status line's mclk_valid flag.
 */
static ssize_t mclk_mhz_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct a100_card *card = a100_card_from_kobj(kobj);

	if (!card || a100_card_is_dead(card))
		return -ENODEV;
	if (!READ_ONCE(card->stat_valid))
		return scnprintf(buf, PAGE_SIZE, "0\n");
	return scnprintf(buf, PAGE_SIZE, "%u\n", READ_ONCE(card->stat_mhz));
}

static ssize_t mclk_ndiv_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct a100_card *card = a100_card_from_kobj(kobj);

	if (!card || a100_card_is_dead(card))
		return -ENODEV;
	/* The user's target, not a measurement - always legitimate to show. */
	return scnprintf(buf, PAGE_SIZE, "%d\n", READ_ONCE(card->ndiv_target));
}

static ssize_t mclk_ndiv_store(struct kobject *kobj, struct kobj_attribute *attr,
			       const char *buf, size_t count)
{
	struct a100_card *card = a100_card_from_kobj(kobj);
	long value;
	int ret, pm;

	if (!card)
		return -ENODEV;
	ret = kstrtol(buf, 0, &value);
	if (ret)
		return ret;
	/* 0 restores the boot-time stock COEFF. */
	if (value < 0 || value > A100_NDIV_MAX || (value && value < A100_NDIV_MIN))
		return -EINVAL;

	/* Lock order: pci device lock first, then the per-card mutex. */
	pm = a100_gate_lock(card, true);
	if (pm < 0)
		return pm;
	if (mutex_lock_killable(&card->lock)) {
		a100_gate_unlock(card, pm);
		return -EINTR;
	}
	/* Removal may have started after the kobject lookup. dead is only ever
	 * set under card->lock, so this is the authoritative re-check (M8). */
	if (card->dead) {
		mutex_unlock(&card->lock);
		a100_gate_unlock(card, pm);
		return -ENODEV;
	}
	/*
	 * PM/sysfs concurrency catch: this store takes the device lock
	 * blocking, so it can still arrive after the sleep notifier set
	 * paused (the PM core or nvidia may be holding or waiting for that
	 * very lock). Starting a clock transition into a sleep that has
	 * already begun can leave the card asleep on our clock - or with the
	 * stop ours behind the deferred quiesce - so refuse while paused and
	 * let the user retry after the resume; the poll work is likewise
	 * paused and the PM_POST_* arm restarts it.
	 */
	if (READ_ONCE(card->paused)) {
		mutex_unlock(&card->lock);
		a100_gate_unlock(card, pm);
		return -EAGAIN;
	}
	card->mclk_blocked = false;
	ret = a100_clock_set_ndiv(card, (int)value);
	if (!ret) {
		/* M6: a successful store claims the target. A later module
		 * parameter change only drops this claim (see a100_mclk_maintain),
		 * it never overwrites what the user just asked for. Written
		 * with WRITE_ONCE because the lockless show()/status paths read
		 * them. */
		WRITE_ONCE(card->ndiv_user_override, true);
		WRITE_ONCE(card->ndiv_target, (int)value);
	}
	else if (card->reason)
		pr_warn("a100_unlock: %s: mclk_ndiv=%ld rejected (%d) %s reg=%#x value=%#x\n",
			pci_name(card->pdev), value, ret, card->reason, card->reg, card->value);
	mutex_unlock(&card->lock);
	a100_gate_unlock(card, pm);
	if (ret)
		return ret;
	return count;
}

static struct kobj_attribute mclk_ndiv_attr = __ATTR(mclk_ndiv, 0644,
						     mclk_ndiv_show, mclk_ndiv_store);
static struct kobj_attribute mclk_mhz_attr = __ATTR(mclk_mhz, 0444, mclk_mhz_show, NULL);

/* ------------------------------------------------------------------ */
/* Read-only BAR0 window probe (diagnostic)                            */
/* ------------------------------------------------------------------ */

/*
 * Which windows still answer once nvidia/GSP has taken the card over cannot be
 * assumed, and the answer is not the same on every VBIOS: a per-instance FBPA
 * read can return 0xffffffff while a top-level or multicast alias on the same
 * card is still live. This attribute reads a fixed table and prints what came
 * back, so the question is answered by the card instead of by an assumption
 * baked into a transition path.
 *
 * It writes nothing and changes no state. A snapshot that races a clock
 * transition is still far more useful than a wrong belief about which addresses
 * exist; unreadable values are marked with the same test the transition code
 * uses, so the two can never disagree about what "unreadable" means.
 *
 * This is the only show() path in the module that touches BAR0, which is why it
 * also has to be the only one that serialises with teardown: a100_card_teardown()
 * clears card->bar under card->lock, and this takes the same lock across the
 * whole read loop, so the mapping and the reads that use it are one atomic step
 * against removal. The dead flag is re-checked inside the lock - the check
 * before it only proves the card was alive when the kobject lookup completed.
 */
struct a100_probe_entry {
	const char *name;
	u32 offset;
};

/*
 * Top-level FBPA aliases and the feature block sit outside the per-instance
 * window. registers.h names the first group GU_* for the core layer; the
 * runtime layer does not include that header, so the addresses are repeated
 * here together with the pinned name they came from. A100_PLL_TOP_PLM is the
 * one that already lives in internal.h - the table references it rather than
 * defining a second name for the same address.
 */
#define A100_PROBE_TOP_PLL_CFG		0x009a3c90u
#define A100_PROBE_TOP_PLL_COEFF	0x009a3c98u
#define A100_PROBE_TOP_FBPA_PLM		0x009a0148u	/* GU_FBPA_PLM_OFFSET */
#define A100_PROBE_TOP_FBPA_CFG_PLM	0x009a0168u	/* GU_FBPA_CONFIG_PLM_OFFSET */
#define A100_PROBE_TOP_FBPA_CFG1	0x009a0204u	/* GU_FBPA_CFG1_OFFSET */
#define A100_PROBE_TOP_ECC_PLM		0x009a0170u
#define A100_PROBE_TOP_ECC_CTRL		0x009a0470u
#define A100_PROBE_FEAT_ECC_READOUT	0x00823814u	/* GU_FEAT_ECC_READOUT_OFFSET */
#define A100_PROBE_FEAT_READOUT_1	0x00823818u	/* GU_FEAT_READOUT_1_OFFSET */
#define A100_PROBE_FEAT_SS0		0x0082381cu
#define A100_PROBE_FEAT_SS1		0x00823820u

static const struct a100_probe_entry a100_probe_table[] = {
	{ "top.pll_plm",	A100_PLL_TOP_PLM },
	{ "top.pll_cfg",	A100_PROBE_TOP_PLL_CFG },
	{ "top.pll_coeff",	A100_PROBE_TOP_PLL_COEFF },
	{ "top.fbpa_plm",	A100_PROBE_TOP_FBPA_PLM },
	{ "top.fbpa_cfg_plm",	A100_PROBE_TOP_FBPA_CFG_PLM },
	{ "top.fbpa_cfg1",	A100_PROBE_TOP_FBPA_CFG1 },
	{ "top.ecc_plm",	A100_PROBE_TOP_ECC_PLM },
	{ "top.ecc_ctrl",	A100_PROBE_TOP_ECC_CTRL },
	{ "mc.pll_cfg",		A100_PLL_MC_CFG },
	{ "mc.pll_coeff",	A100_PLL_MC_COEFF },
	{ "inst0.cfg1",		A100_FBPA_BASE + A100_FBPA_CFG1 },
	{ "inst0.refresh_plm",	A100_FBPA_BASE + A100_FBPA_REFRESH_PLM },
	{ "inst0.pll_plm",	A100_FBPA_BASE + A100_FBPA_PLL_PLM },
	{ "inst0.pll_cfg",	A100_FBPA_BASE + A100_FBPA_PLL_CFG },
	{ "inst0.pll_coeff",	A100_FBPA_BASE + A100_FBPA_PLL_COEFF },
	{ "inst1.cfg1",		A100_FBPA_BASE + A100_FBPA_STRIDE + A100_FBPA_CFG1 },
	{ "inst1.pll_coeff",	A100_FBPA_BASE + A100_FBPA_STRIDE + A100_FBPA_PLL_COEFF },
	{ "feat.ecc_readout",	A100_PROBE_FEAT_ECC_READOUT },
	{ "feat.readout_1",	A100_PROBE_FEAT_READOUT_1 },
	{ "feat.ss0",		A100_PROBE_FEAT_SS0 },
	{ "feat.ss1",		A100_PROBE_FEAT_SS1 },
	{ "fb_stop.output",	A100_FB_STOP_OUTPUT },
	{ "fb_stop.input",	A100_FB_STOP_INPUT },
};

static ssize_t probe_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct a100_card *card = a100_card_from_kobj(kobj);
	size_t size = PAGE_SIZE;
	int len = 0, n;
	unsigned int i;
	bool d0;

	if (!card || a100_card_is_dead(card))
		return -ENODEV;
	if (!card->bar)
		return -ENODEV;

	if (mutex_lock_interruptible(&card->lock))
		return -EINTR;
	if (card->dead || !card->bar) {
		mutex_unlock(&card->lock);
		return -ENODEV;
	}

	d0 = card->pdev->current_state == PCI_D0;
	n = scnprintf(buf + len, size,
		      "pci=%s d0=%d paused=%d bound=%d fb_stopped=%d needs_power_cycle=%d\n",
		      pci_name(card->pdev), d0, READ_ONCE(card->paused),
		      READ_ONCE(card->bound), READ_ONCE(card->fb_stopped),
		      READ_ONCE(card->needs_power_cycle));
	len += n;
	size -= n;

	for (i = 0; i < ARRAY_SIZE(a100_probe_table); i++) {
		const struct a100_probe_entry *e = &a100_probe_table[i];
		u32 value;

		/*
		 * Only touch BAR0 on a card that is powered and mapped: a read
		 * into a suspended function returns an error pattern rather
		 * than failing, which would be indistinguishable from a
		 * genuinely unreadable window.
		 */
		value = d0 ? readl(card->bar + e->offset) : 0;

		n = scnprintf(buf + len, size, "%-18s %#010x = %#010x%s\n",
			      e->name, e->offset, value,
			      !d0 ? "  (device not in D0)"
				  : (inaccessible(value) ? "  (unreadable)" : ""));
		len += n;
		size -= n;
		if (size <= 1)
			break;
	}
	mutex_unlock(&card->lock);
	return len;
}

static struct kobj_attribute probe_attr = __ATTR(probe, 0444, probe_show, NULL);
static struct kobj_attribute card_status_attr = __ATTR(status, 0444, card_status_show, NULL);
static struct kobj_attribute a100_status_attr = __ATTR(status, 0444, a100_status_show, NULL);

static struct attribute *a100_card_attrs[] = {
	&mclk_ndiv_attr.attr,
	&mclk_mhz_attr.attr,
	&card_status_attr.attr,
	&probe_attr.attr,
	NULL,
};

static const struct attribute_group a100_card_group = {
	.attrs = a100_card_attrs,
};

/* ------------------------------------------------------------------ */
/* Quiesce: leave the hardware on the safe profile                     */
/* ------------------------------------------------------------------ */

/*
 * Called from the pci bus notifier and the PM notifier with the pci device
 * lock already held, and from the remove path. Never touches BAR0 without a
 * successful gate, and never blocks on the device lock (the caller has it).
 */
void a100_card_quiesce(struct a100_card *card)
{
	int pm, ret = 0, did = 0;

	pm = a100_gate_check(card);
	if (pm >= 0) {
		if (!mutex_lock_killable(&card->lock)) {
			if (card->profile && (card->idle || card->fb_stopped)) {
				did = 1;
				ret = a100_clock_restore_busy(card);
			} else if (card->profile) {
				a100_card_update_status(card);
			}
			/*
			 * A successful gate makes this a verified-quiet
			 * context: if a100_clock_restore_busy() brought us
			 * back from stop/idle (it clears card->idle itself and
			 * drops there), or we never claimed anything, hand the
			 * ownership reference back here rather than letting a
			 * restored-to-busy card keep the module pinned. The
			 * guard inside stays silent while we still own the
			 * stop or the idle clock, and the gate-failure branch
			 * below deliberately performs no drop at all: an
			 * unverifiable card keeps its reference.
			 */
			a100_card_drop_ownership_if_quiet(card);
			mutex_unlock(&card->lock);
		} else {
			ret = -EINTR;
		}
		a100_gate_put(card, pm);
	} else if (READ_ONCE(card->idle) || READ_ONCE(card->fb_stopped)) {
		ret = pm;
	}
	if (ret)
		dev_warn(&card->pdev->dev,
			 "a100_unlock: %s: busy restore deferred (%d) %s reg=%#x value=%#x\n",
			 pci_name(card->pdev), ret,
			 card->reason ? card->reason : "device not accessible",
			 card->reg, card->value);
	else if (did)
		dev_info(&card->pdev->dev,
			 "a100_unlock: %s: busy HBM profile restored for detach or sleep\n",
			 pci_name(card->pdev));
	/* Called after card->lock was released above: the unlocked variant
	 * takes the lock for the shared governor state it drops. boot_seen is
	 * polled without the lock. */
	a100_card_reset_unlocked(card);
	WRITE_ONCE(card->boot_seen, false);
}

/* ------------------------------------------------------------------ */
/* Card lifecycle                                                      */
/* ------------------------------------------------------------------ */

static void a100_card_sysfs_drop(struct a100_card *card)
{
	if (card->kobj) {
		sysfs_remove_group(card->kobj, &a100_card_group);
		kobject_put(card->kobj);
		card->kobj = NULL;
	}
}

static void a100_card_release(struct a100_card *card)
{
	a100_card_sysfs_drop(card);
	mutex_destroy(&card->lock);
	kfree(card);
}

/* M3: the core reports that a resume-time unlock failed. Nothing else can
 * recover the selectors in that window, so at least make it visible. */
void a100_runtime_resume_lost(struct pci_dev *pdev, bool lost)
{
	struct a100_card *card;

	mutex_lock(&a100_cards_lock);
	card = a100_card_get(pdev);
	if (card)
		WRITE_ONCE(card->resume_lost, lost);
	mutex_unlock(&a100_cards_lock);
}

static void a100_card_teardown(struct a100_card *card)
{
	bool clean = true;
	unsigned int try;

	if (!card)
		return;
	WRITE_ONCE(card->stopping, true);
	/* Order matters: no new gate events, then no more work, then the
	 * hardware, and only then the sysfs and the memory. */
	a100_gate_unregister(card);
	a100_hbm_stop(card);

	/* M8: every show()/store() re-checks this under card->lock, so no new
	 * transition can start once teardown owns the card. */
	mutex_lock(&card->lock);
	card->dead = true;
	mutex_unlock(&card->lock);

	if (card->bar && (READ_ONCE(card->idle) || READ_ONCE(card->fb_stopped))) {
		/*
		 * B3: the framebuffer stop is ours. Unmapping BAR0 here would
		 * make the FB_STOP_CLEAR impossible for the rest of the boot and
		 * hang every later memory access, so wait for the device lock
		 * instead of giving up after a fixed timeout. A killable wait
		 * keeps a stuck rmmod interruptible, and an interrupted wait is
		 * handled the same way as a failure: retain, do not release -
		 * hence clean starts out false for this branch and only a
		 * completed quiesce that ended quiet may set it.
		 */
		clean = false;
		for (try = 0; ; try++) {
			if (device_trylock(&card->pdev->dev)) {
				a100_card_quiesce(card);
				device_unlock(&card->pdev->dev);
				clean = !READ_ONCE(card->idle) &&
					!READ_ONCE(card->fb_stopped);
				break;
			}
			if (msleep_interruptible(50))
				break;	/* interrupted: stays !clean */
			if (try && !(try % 200))
				dev_warn(&card->pdev->dev,
					 "a100_unlock: %s: waiting for the device lock to release the HBM stop\n",
					 pci_name(card->pdev));
		}
		if (!clean) {
			/*
			 * unlock.c's retained precedent: keep the mapping and the
			 * card until the next power cycle rather than free a stop
			 * nobody can release any more. The module is pinned
			 * already: asserting the stop took the ownership
			 * reference with the state-checked try_module_get(), so
			 * rmmod never reached module_exit with a stop held - and
			 * an ownership reference must never be re-acquired here,
			 * where it would be far too late to stop anything. The
			 * reference simply stays held together with the leaked
			 * card; nothing below this return ever runs again, so a
			 * forced unload still cannot execute against the state.
			 */
			a100_card_sysfs_drop(card);
			dev_err(&card->pdev->dev,
				"a100_unlock: %s: HBM framebuffer stop is still asserted (idle=%d fb_stopped=%d, needs_power_cycle=%d); keeping BAR0 and the module until power off\n",
				pci_name(card->pdev), card->idle, card->fb_stopped,
				card->needs_power_cycle);
			return;
		}
	} else if (card->bar) {
		if (device_trylock(&card->pdev->dev)) {
			a100_card_quiesce(card);
			device_unlock(&card->pdev->dev);
		}
	}

	/*
	 * Final convergence: the work is cancelled, the notifiers are gone and
	 * dead blocks every sysfs path, so this card will never act on hardware
	 * again - the one context where dropping a stale ownership reference
	 * (a take whose verified-quiet release point never ran) is safe even if
	 * the flags happen to disagree. A real stop/idle cannot get here: the
	 * retain path above returns first, and the guard inside the helper
	 * refuses to drop while either flag still claims the state.
	 */
	mutex_lock(&card->lock);
	a100_card_drop_ownership_if_quiet(card);
	mutex_unlock(&card->lock);

	/*
	 * Unmap under card->lock: probe_show() reads BAR0 while holding that
	 * same lock, so this is what keeps "card->bar is non-NULL" a safe test
	 * there. Nothing else touches the mapping after this point.
	 */
	mutex_lock(&card->lock);
	if (card->bar) {
		pci_iounmap(card->pdev, card->bar);
		card->bar = NULL;
	}
	mutex_unlock(&card->lock);
	a100_card_release(card);
}

int a100_runtime_add(struct pci_dev *pdev, const struct gu_pcie_policy *pcie)
{
	struct a100_card *card;
	int ret;

	/* a100_runtime_init() must have run, or the per-card directory would
	 * silently land at the root of /sys. */
	if (!a100_sysfs)
		return -EINVAL;

	card = kzalloc(sizeof(*card), GFP_KERNEL);
	if (!card)
		return -ENOMEM;
	card->pdev = pdev;	/* the core owns the reference and the lifetime */
	mutex_init(&card->lock);
	INIT_DELAYED_WORK(&card->work, a100_hbm_work);
	card->param_ndiv = a100_mclk_ndiv;
	card->ndiv_target = (a100_mclk_ndiv >= A100_NDIV_MIN &&
			    a100_mclk_ndiv <= A100_NDIV_MAX) ? a100_mclk_ndiv : 0;
	card->ndiv_applied = -1;
	/* The PCIe ask, cached before the card is reachable through sysfs. */
	a100_link_setup(card, pcie);

	if (!(pci_resource_flags(pdev, 0) & IORESOURCE_MEM) ||
	    pci_resource_len(pdev, 0) < A100_BAR0_MIN_LEN) {
		dev_warn(&pdev->dev, "a100_unlock: %s: BAR0 is not a %u byte memory window\n",
			 pci_name(pdev), A100_BAR0_MIN_LEN);
		ret = -ENODEV;
		goto err_card;
	}
	/* nvidia owns this BAR, so the region is deliberately not requested;
	 * pci_iomap() only creates our own mapping of it. */
	card->bar = pci_iomap(pdev, 0, 0);
	if (!card->bar) {
		dev_warn(&pdev->dev, "a100_unlock: %s: BAR0 mapping failed\n", pci_name(pdev));
		ret = -ENOMEM;
		goto err_card;
	}

	mutex_lock(&a100_cards_lock);
	if (a100_card_get(pdev)) {
		mutex_unlock(&a100_cards_lock);
		ret = -EBUSY;
		goto err_map;
	}
	list_add_tail(&card->node, &a100_cards);
	mutex_unlock(&a100_cards_lock);

	card->kobj = kobject_create_and_add(pci_name(pdev), a100_sysfs);
	if (!card->kobj) {
		ret = -ENOMEM;
		goto err_list;
	}
	ret = sysfs_create_group(card->kobj, &a100_card_group);
	if (ret)
		goto err_kobj;

	ret = a100_gate_register(card);
	if (ret)
		goto err_group;
	ret = a100_hbm_start(card);
	if (ret)
		goto err_gate;

	dev_info(&pdev->dev,
		 "a100_unlock: %s: runtime registered mclk_ndiv=%d hbm_idle_ms=%d hbm_idle_ndiv=%d "
		 "poll_ms=%d bar0=%#llx link_ask=%u bar1_mib=%llu\n",
		 pci_name(pdev), a100_mclk_ndiv, a100_hbm_idle_ms, a100_hbm_idle_ndiv,
		 A100_POLL_MS, (unsigned long long)pci_resource_start(pdev, 0),
		 card->stat_link_ask, (unsigned long long)(card->stat_bar1 >> 20));
	return 0;

err_gate:
	a100_gate_unregister(card);
err_group:
	sysfs_remove_group(card->kobj, &a100_card_group);
err_kobj:
	kobject_put(card->kobj);
	card->kobj = NULL;
err_list:
	mutex_lock(&a100_cards_lock);
	list_del(&card->node);
	mutex_unlock(&a100_cards_lock);
err_map:
	pci_iounmap(pdev, card->bar);
err_card:
	mutex_destroy(&card->lock);
	kfree(card);
	dev_warn(&pdev->dev, "a100_unlock: %s: runtime layer unavailable (%d)\n",
		 pci_name(pdev), ret);
	return ret;
}

void a100_runtime_remove(struct pci_dev *pdev)
{
	struct a100_card *card;

	mutex_lock(&a100_cards_lock);
	card = a100_card_get(pdev);
	if (card)
		list_del(&card->node);
	mutex_unlock(&a100_cards_lock);
	if (!card)
		return;
	a100_card_teardown(card);
	dev_info(&pdev->dev, "a100_unlock: %s: runtime unregistered\n", pci_name(pdev));
}

/* ------------------------------------------------------------------ */
/* Module-level lifecycle                                              */
/* ------------------------------------------------------------------ */

int a100_runtime_init(void)
{
	if (a100_sysfs)
		return -EBUSY;
	a100_sysfs = kobject_create_and_add("a100_unlock", kernel_kobj);
	if (!a100_sysfs) {
		pr_err("a100_unlock: cannot create /sys/kernel/a100_unlock\n");
		return -ENOMEM;
	}
	if (sysfs_create_file(a100_sysfs, &a100_status_attr.attr)) {
		pr_warn("a100_unlock: /sys/kernel/a100_unlock/status not published\n");
	} else {
		a100_status_published = true;
	}
	pr_info("a100_unlock: runtime layer ready (mclk_ndiv=%d hbm_idle_ms=%d hbm_idle_ndiv=%d)\n",
		a100_mclk_ndiv, a100_hbm_idle_ms, a100_hbm_idle_ndiv);
	return 0;
}

void a100_runtime_exit(void)
{
	if (!a100_sysfs)
		return;

	/* The core is supposed to have removed every card; drop stragglers so
	 * a partially torn down module never leaves the PLL stopped. */
	for (;;) {
		struct a100_card *card;

		mutex_lock(&a100_cards_lock);
		card = list_first_entry_or_null(&a100_cards, struct a100_card, node);
		if (card)
			list_del(&card->node);
		mutex_unlock(&a100_cards_lock);
		if (!card)
			break;
		pr_warn("a100_unlock: %s: runtime card was never removed\n",
			pci_name(card->pdev));
		a100_card_teardown(card);
	}

	if (a100_status_published) {
		sysfs_remove_file(a100_sysfs, &a100_status_attr.attr);
		a100_status_published = false;
	}
	kobject_put(a100_sysfs);
	a100_sysfs = NULL;
	pr_info("a100_unlock: runtime layer stopped\n");
}
