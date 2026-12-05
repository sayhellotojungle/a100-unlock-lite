/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * a100_unlock runtime layer - shared internals.
 *
 * Not a public header: only the runtime layer sources may include it. The
 * public contract lives in api.h.
 *
 * Register offsets, the FB-stop/PLL transition sequence and the activity
 * counter polling are derived from gpu-unlock 3.0.0-beta (GPL-2.0-only),
 * kernel/gpu_unlock/hbm.c + hbm_work.c, which is the sequence already verified
 * to coexist with the out-of-tree nvidia driver at run time. The NDIV register
 * semantics (COEFF bits[15:8], MDIV bits[7:0], PLDIV bits[21:16], the multicast
 * write aliases and the "keep everything outside NDIV" rule) come from
 * cmpunlocker (GPL-2.0-only), driver/inc/cmp_hbm_ndiv_impl.h.
 *
 * f_MHz = 27 MHz * NDIV / MDIV / PLDIV.
 */
#ifndef A100_RUNTIME_INTERNAL_H
#define A100_RUNTIME_INTERNAL_H

#include <linux/errno.h>
#include <linux/io.h>
#include <linux/kobject.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include "api.h"

/* ------------------------------------------------------------------ */
/* Tunables and limits                                                 */
/* ------------------------------------------------------------------ */

/* BAR0 must be long enough for pci_iomap() to cover every offset this module
 * actually reads or writes. The reach is set by the fixed top-level FBPA-side
 * registers, not by the per-instance FBPA window: the per-instance accesses all
 * live below 0x00960000 (base 0x900000 + up to 23 * 0x4000 stride + a largest
 * per-instance offset of ~0x3c98, e.g. 0x95fc98), whereas the read-only HBM
 * ECC/status block at 0x009a1004 and the top-level FBPA HBM-PLL PLM at
 * 0x009a3c7c are absolute registers outside that window. Rounding the top of
 * the 0x9a3c7c block up to a page yields the 0x9a4000 requirement; it is NOT
 * the address of a 24th per-instance FBPA (that would be a per-instance
 * 0x900000 + i * 0x4000 access, which stops far lower). */
#define A100_BAR0_MIN_LEN		0x9a4000u
#define A100_FBPA_MAX			24u
#define A100_DRIVER_NAME		"nvidia"

#define A100_NDIV_MIN			30
#define A100_NDIV_MAX			80

/* Defaults for the module parameters that main.c defines; documented here so
 * the runtime layer stays meaningful even if the core forgets to set them.
 * The module itself is the opt-in (empty `targets=` returns from init before
 * any of this runs), so the governor keeps its documented default. */
#define A100_HBM_IDLE_MS_DEFAULT	0	/* governor off by default; see main.c */
#define A100_HBM_IDLE_NDIV_DEFAULT	20

#define A100_POLL_MS			20	/* HBM governor sampling period */
#define A100_SLOW_POLL_MS		1000	/* governor off: maintenance only */
#define A100_REF_CLK_MHZ		27u
#define A100_IDLE_REFRESH		48u	/* refresh interval units, << 3 */
#define A100_MAX_SAMPLE_NS		1000000000ull
#define A100_LOG_INTERVAL_NS		5000000000ull
/*
 * A PLL LOCK wait is bounded by wall-clock time, not a spin count. The whole
 * wait runs under the pci device lock (a100_gate_lock()), so a fixed
 * A100_POLL_TRIES-style busy loop could hold that lock for an unbounded time on
 * a part whose PLL never locks. 200 ms per leg is far past any real HBM PLL
 * lock and still keeps the device lock bounded; the poll is off-CPU (usleep)
 * rather than a tight MMIO spin.
 */
#define A100_PLL_WAIT_MS		200u
/*
 * How many times a failed transition may clear the profile and relearn the live
 * HBM PLL before we give up and declare the card unaccountable (needs a power
 * cycle). See the B1/B2 state machine in mclk.c.
 */
#define A100_RELEARN_MAX		3u
#define A100_FB_WAIT_TRIES		1000u
#define A100_WRITE_DRAIN		500u

/* PMU activity-counter slots we are allowed to parasitise. */
#define A100_COUNTER_SLOTS		16u
#define A100_COUNTER_REGS		5	/* 3 mask banks + control + threshold */
#define A100_COUNTER_BANKS		3

/* ------------------------------------------------------------------ */
/* BAR0 offsets (names follow the pinned NVIDIA headers used by both
 * upstream projects; FBPA offsets are per-instance)                   */
/* ------------------------------------------------------------------ */

#define A100_FBPA_BASE			0x00900000u
#define A100_FBPA_STRIDE		0x00004000u
#define A100_FBPA_CFG1			0x00000204u	/* instance present if readable && != 0 */
#define A100_FBPA_REFRESH_PLM		0x00000168u	/* PLM for REFRESH, bit4 = host write */
#define A100_FBPA_REFRESH		0x000002a0u
#define A100_FBPA_SOFTWARE_REF		0x00000310u	/* software refresh request */
#define A100_FBPA_PLL_PLM		0x00003c7cu	/* PLM for the HBM PLL, bit4 = host write */
#define A100_FBPA_PLL_CFG		0x00003c90u
#define A100_FBPA_PLL_COEFF		0x00003c98u

/* Multicast aliases: writes must always go here so every present instance sees
 * them; reads must always come from the per-instance addresses above. */
#define A100_PLL_MC_CFG			0x0098bc90u
#define A100_PLL_MC_COEFF		0x0098bc98u
#define A100_PRI_FENCE			0x001211fcu	/* serial-priv fence */

/*
 * Top-level FBPA HBM-PLL write gate. registers.h names it
 * GU_FBPA_HBMPLL_PLM_OFFSET; the runtime layer keeps its own copy because it
 * does not include the core header.
 *
 * Measured on an A100 VBIOS: this window and every other FBPA PLM read back
 * all-ones while the per-instance PLL, the refresh register, the geometry and
 * the feature block are all live. The gate is therefore write-only in
 * practice, and it has to be taken again at run time because the boot-time
 * privileged transaction that opens it is undone by the GSP bring-up.
 */
#define A100_PLL_TOP_PLM		0x009a3c7cu

#define A100_PLL_NDIV_MASK		0x0000ff00u
#define A100_PLL_MDIV_MASK		0x000000ffu
#define A100_PLL_PLDIV_MASK		0x003f0000u
#define A100_PLL_CLOCK_MASK		(A100_PLL_NDIV_MASK | A100_PLL_PLDIV_MASK)

#define A100_PLL_ENABLE			(1u << 0)
#define A100_PLL_LOCK			(1u << 5)
/* Observed together with LOCK across a completed transition; both must be
 * clear/consistent before and after a coefficient change (gpu-unlock). */
#define A100_PLL_UNSTABLE		(1u << 7)
#define A100_PLL_BYPASS			(1u << 10)

#define A100_REFRESH_MASK		0x00007ff8u
#define A100_PLM_HOST_WRITE		0x00000010u	/* level-0 (host) write granted */

#define A100_FB_STOP_OUTPUT		0x0010a7c0u
#define A100_FB_STOP_INPUT		0x0010a7c4u	/* the ACK side */
#define A100_FB_STOP_SET		0x0010a7e0u
#define A100_FB_STOP_CLEAR		0x0010a7e4u
#define A100_FB_STOP			(1u << 2)

/* Firmware readiness gate. */
#define A100_GFW_BOOT			0x00118234u	/* low byte 0xff = booted */
#define A100_GSP_RISCV			0x00111240u	/* bits[2:0] in {3,5} = ready */

/* PMU activity counters, configured by the RM; we only read them. */
#define A100_PMU_THRESHOLD		0x0010be00u
#define A100_PMU_MASK0			0x0010be40u
#define A100_PMU_MASK1			0x0010be80u
#define A100_PMU_MASK2			0x0010bec0u
#define A100_PMU_CONTROL		0x0010bfc0u	/* must read 2 to be usable */
#define A100_PMU_COUNT			0x0010bf80u
#define A100_COUNT_MASK			0x7fffffffu

/* Status probes for the sysfs summary (read-only, cosmetic). */
#define A100_P2P_SECURE			0x00821030u	/* 0 once the read override is in */
#define A100_SM_SPEED_0			0x0082381cu	/* FEATURE_OVERRIDE_SM_SPEED low */
#define A100_SM_SPEED_1			0x00823820u	/* FEATURE_OVERRIDE_SM_SPEED high */
#define A100_SM_SPEED_0_VALUE		0x88888888u
#define A100_SM_SPEED_1_VALUE		0x00000008u
#define A100_FEAT_ECC_READOUT		0x00823814u	/* bit15 LTC, bit16 DRAM */
#define A100_FBPA_HBM_CFG0		0x009a1004u	/* bit9 HBM ECC */

/* ------------------------------------------------------------------ */
/* Small helpers shared by all runtime files                           */
/* ------------------------------------------------------------------ */

/*
 * A PRI read that comes back as an error pattern is not data. Both projects
 * use a slightly different mask, so accept neither.
 */
static inline bool inaccessible(u32 value)
{
	return value == ~0u || (value & 0xffff0000u) == 0xbadf0000u ||
	       (value & 0xfff00000u) == 0xbad00000u;
}

static inline u32 a100_fbpa(unsigned int index)
{
	return A100_FBPA_BASE + index * A100_FBPA_STRIDE;
}

static inline u32 a100_coeff_ndiv(u32 coeff)
{
	return (coeff & A100_PLL_NDIV_MASK) >> 8;
}

static inline u32 a100_coeff_mdiv(u32 coeff)
{
	return coeff & A100_PLL_MDIV_MASK;
}

static inline u32 a100_coeff_pldiv(u32 coeff)
{
	return (coeff & A100_PLL_PLDIV_MASK) >> 16;
}

static inline u32 a100_coeff_mhz(u32 coeff)
{
	u32 mdiv = a100_coeff_mdiv(coeff), pldiv = a100_coeff_pldiv(coeff);

	if (!mdiv || !pldiv)
		return 0;
	return A100_REF_CLK_MHZ * a100_coeff_ndiv(coeff) / mdiv / pldiv;
}

/* COEFF with only NDIV replaced; MDIV and PLDIV (and every other field) keep
 * the value they have in @base, so a transition never needs the bypass path. */
static inline u32 a100_coeff_with_ndiv(u32 base, u32 ndiv)
{
	return (base & ~A100_PLL_NDIV_MASK) | ((ndiv << 8) & A100_PLL_NDIV_MASK);
}

struct a100_counter {
	u32 mask[A100_COUNTER_BANKS];
	u32 control, threshold, count, delta;
};

/*
 * One instance per target card (the module supports up to four identical
 * cards). @lock serialises every register-touching transition between the
 * sysfs paths, the poll work and the notifiers; the two use the same FB-stop
 * ownership and PLL primitives, so they must never run concurrently.
 *
 * Lock order, always: pci device lock (a100_gate_lock()) -> card->lock.
 * Never take the device lock while holding card->lock.
 */
struct a100_card {
	struct pci_dev *pdev;		/* owned by the core; we never put/get it */
	void __iomem *bar;
	struct list_head node;
	struct kobject *kobj;		/* /sys/kernel/a100_unlock/<pci_name> */
	struct mutex lock;

	struct delayed_work work;
	struct notifier_block pci_nb, pm_nb;
	bool pci_registered, pm_registered;

	/* FB stop / PLL profile, captured once the firmware is up. */
	u32 fbpas;			/* bitmask of present memory controllers */
	/*
	 * Snapshot of the controllers the stop was asserted against (taken by
	 * a100_fb_stop() together with the ownership reference, cleared only by
	 * a verified release in a100_fb_start()). The fail-closed release check
	 * walks card->fbpas | card->stopped_mask, so a re-enumeration that
	 * silently drops an affected controller during the transition cannot
	 * shrink the checked set: every controller we ever stopped is still
	 * accounted for until the stop verifiably came off.
	 */
	u32 stopped_mask;
	u32 first_fbpa;
	u32 stock_coeff;		/* COEFF as captured at first capture */
	u32 busy_coeff;			/* baseline the idle governor returns to */
	u32 idle_coeff;			/* busy COEFF with the idle NDIV spliced in */
	u32 busy_refresh[A100_FBPA_MAX];
	bool profile, fb_stopped, idle, plm_warned;
	/*
	 * FB-stop recovery state machine (see the long comment at
	 * a100_clock_apply() in mclk.c).
	 *
	 * needs_power_cycle latches once we are holding the framebuffer stop but
	 * can no longer name a safe HBM PLL to hand traffic back to: the only
	 * way out is a power cycle, so we deliberately keep the stop asserted
	 * rather than risk hanging the memory controller. relearn_attempts bounds
	 * how many failed transitions we tolerate while trying to relearn the
	 * live COEFF before latching that terminal state.
	 */
	bool needs_power_cycle;
	unsigned int relearn_attempts;
	/*
	 * Pre-exit lifetime pin. True while this card holds one extra module
	 * reference because it owns risky hardware state: claimed by
	 * a100_fb_stop() at the exact moment the framebuffer stop is asserted
	 * (and carried across the whole idle-clock episode that a transition
	 * enters while the stop is ours), see a100_card_take_ownership() in
	 * mclk.c. The reference is claimed with the state-checked
	 * try_module_get() at the moment the state is taken - claiming it
	 * during module_exit instead would be too late to stop the unload -
	 * and is released only at a verified-quiet completion point (guard:
	 * neither fb_stopped nor idle set); the teardown retain path
	 * deliberately keeps it. Guarded by card->lock.
	 */
	bool owns_ref;

	/* User-visible HBM frequency target (mclk). */
	int ndiv_target;		/* 0 = restore stock COEFF */
	int ndiv_applied;		/* NDIV currently believed to be programmed */
	int param_ndiv;			/* last value seen of a100_mclk_ndiv */
	/*
	 * ndiv_target was set through the sysfs store. The a100_mclk_ndiv module
	 * parameter only drives the target while this is false, so a value the
	 * user wrote to sysfs is never silently stolen by the parameter. Editing
	 * the parameter clears this flag (a deliberate hand-back of control).
	 */
	bool ndiv_user_override;
	bool overclock;			/* ndiv_target above the stock value */
	bool mclk_blocked;		/* the PLMs said no; stop retrying until rebind */
	bool idle_reject_logged;	/* logged the idle>busy refusal once (M6) */

	/* Activity counters (HBM idle governor). */
	struct a100_counter counter[A100_COUNTER_SLOTS];
	u32 coverage[A100_COUNTER_BANKS];
	u16 counters, active_counters;
	u64 sampled, quiet_since;
	bool baseline;

	/*
	 * PCIe link (link.c). `link` is the core's own policy for this card -
	 * the writable family copy main.c already narrowed with pcie_gen= and
	 * bar1= - and it is stable and unmodified for as long as this card is
	 * registered. Only link.c ever dereferences it; everything else here
	 * works from the cached copies below, which is what keeps the sysfs
	 * paths free of the core's headers.
	 *
	 * link_walked is per driver init, not per boot: nvidia's devinit puts
	 * LINK_CONFIG_0 back on Gen2 every time it probes, so a rebind has to
	 * walk the ladder again (see a100_link_reset()). link_boot_ns is when
	 * the gate first saw the firmware up, i.e. when the arming timer for the
	 * walk started; 0 = not armed yet.
	 */
	const struct gu_pcie_policy *link;
	bool link_walked;
	u64 link_boot_ns;
	unsigned int stat_link_ask;	/* policy ask, cached at add(): 0 = none */
	unsigned int stat_link_gen;	/* what LnkSta reports, 0 = unknown */
	resource_size_t stat_bar1;	/* BAR1 as the kernel sees it, 0 = unknown */

	/* Gate / work bookkeeping, read without locks for logging. */
	bool bound, paused, stopping, boot_seen;
	/*
	 * dead is set once teardown has begun (before BAR0 is released). Every
	 * sysfs show()/store() checks it under card->lock and returns -ENODEV,
	 * so an attribute that raced the removal never reads a freed card or a
	 * torn-down mapping. See a100_card_release().
	 */
	bool dead;
	/*
	 * The FP64/ECC/P2P overrides did not survive the last S3 resume (the
	 * post-resume re-unlock failed, most likely because the nvidia driver's
	 * own resume already restored GSP and we were met with -EBUSY). Set by
	 * the core through a100_runtime_resume_lost(); only surfaced in status
	 * so the situation is not silent (M3).
	 */
	bool resume_lost;

	/* Diagnostics, rate limited by the poll work. */
	const char *reason;
	u32 reg, value;
	int last_error, last_access;
	const char *last_reason;
	u64 last_report, last_status;

	/* Cached summary for sysfs; refreshed by the poll work only, so that
	 * no show() path ever touches BAR0. stat_valid says whether the last
	 * refresh actually read the hardware: while it is false the cached
	 * values are stale and no show() path may present them as a fresh
	 * reading. Written under card->lock, read locklessly via READ_ONCE. */
	u32 stat_coeff, stat_mhz, stat_ndiv;
	bool stat_fma, stat_ecc, stat_p2p;
	bool stat_valid;
};

/* ------------------------------------------------------------------ */
/* gate.c - who is allowed to touch BAR0 right now                     */
/* ------------------------------------------------------------------ */

/* GFW boot + GSP RISCV status. Nothing in the runtime layer may write until
 * this is true. */
bool a100_pri_booted(void __iomem *bar);

/*
 * a100_gate_check() must be called with the pci device lock held. It returns
 * a value >= 0 when BAR0 is safe to touch: > 0 means the caller owes one
 * pm_runtime_put() (released by a100_gate_put()/a100_gate_unlock()), 0 means
 * runtime PM is not holding a reference for us. Negative is -errno and the
 * device is not to be touched.
 */
int  a100_gate_check(struct a100_card *card);
void a100_gate_put(struct a100_card *card, int pm);
/* Takes the device lock (blocking or try) and then runs the gate chain.
 * On success (>= 0) the device lock is held and must be dropped with
 * a100_gate_unlock(). */
int  a100_gate_lock(struct a100_card *card, bool blocking);
void a100_gate_unlock(struct a100_card *card, int pm);

/* The driver core assigns and clears pdev->dev.driver under the pci device
 * lock, so the authoritative "bound to nvidia" test - the one that
 * dereferences the driver pointer - belongs to that lock:
 * a100_gate_bound_locked() may only be called with it held. There is no
 * unlocked variant: device_is_bound()-style lockless peeks at the binding
 * have an unsettled contract, and an unlocked driver->name dereference is a
 * UAF window against a concurrent unbind. Callers that do not hold the device
 * lock use the card->bound flag, which the bus notifier maintains under the
 * device lock; the gate chain re-tests the truth on every gated access, so a
 * stale cached flag can only select the wrong polling interval.
 */
bool a100_gate_bound_locked(struct a100_card *card);
int  a100_gate_register(struct a100_card *card);
void a100_gate_unregister(struct a100_card *card);

/* ------------------------------------------------------------------ */
/* mclk.c - FB stop / refresh / PLL primitives and the card lifecycle  */
/* ------------------------------------------------------------------ */

int  a100_reason(struct a100_card *card, int error, const char *reason, u32 reg, u32 value);

/* Profile capture. -EAGAIN when the hardware is not ready yet, -EACCES when
 * the boot-time privileged transaction left the PLMs closed. */
int  a100_profile_capture(struct a100_card *card);
/* Re-enumerate the present controllers just before a transition. Returns the
 * instance scan's error: a caller that already owns the framebuffer stop must
 * fail closed on it, because a failed scan means the set of affected
 * controllers is not known. */
int  a100_profile_refresh(struct a100_card *card);
/* Drop all cached governor state. a100_card_reset() requires card->lock;
 * contexts that do not hold it (the poll work's gate-failure branch, the PM
 * post-suspend notifier, the tail of a100_card_quiesce()) must use
 * a100_card_reset_unlocked(), which takes the lock itself. Resetting the
 * governor state unlocked raced with the transition paths that read it under
 * the lock. */
void a100_card_reset(struct a100_card *card);
void a100_card_reset_unlocked(struct a100_card *card);
/* Pre-exit module pin for risky hardware ownership (fb stop asserted or idle
 * clock programmed); both require card->lock. See struct a100_card owns_ref. */
bool a100_card_take_ownership(struct a100_card *card);
void a100_card_drop_ownership_if_quiet(struct a100_card *card);

/* All of these require card->lock held, a successful gate and a captured
 * profile. a100_pll_apply() additionally requires the framebuffer stopped. */
int  a100_fb_stop(struct a100_card *card);
int  a100_fb_start(struct a100_card *card);
int  a100_pll_apply(struct a100_card *card, u32 coeff);
/* Full FB stop -> refresh shorten -> PLL -> refresh restore -> FB start
 * sequence, including the fail-closed release rule: the stop is only handed
 * back after EVERY controller in card->fbpas | card->stopped_mask (the live
 * enumeration unioned with the snapshot taken when the stop was asserted)
 * reads back locked and on a coefficient this module can account for;
 * otherwise the stop stays asserted and the recovery state machine takes
 * over. @idle selects the refresh profile of the target. */
int  a100_clock_apply(struct a100_card *card, u32 coeff, bool idle);
/* Restore the busy baseline (used by the HBM governor on any activity). */
int  a100_clock_restore_busy(struct a100_card *card);
/* Program the user NDIV (0 = restore the boot-time stock COEFF). */
int  a100_clock_set_ndiv(struct a100_card *card, int ndiv);
/* The NDIV the user wants right now (sysfs/parameter target, or the boot-time
 * value when the override is off). The HBM governor's busy baseline. */
int  a100_mclk_target_ndiv(struct a100_card *card);
/* Poll-work hook: applies a pending a100_mclk_ndiv change. 0 when there was
 * nothing to do or the change landed; -errno is reported by the shared
 * rate-limited logger. */
int  a100_mclk_maintain(struct a100_card *card);
void a100_card_update_status(struct a100_card *card);

/* ------------------------------------------------------------------ */
/* link.c - the Gen3 -> E1 -> Gen4 ladder, walked after the driver init */
/* ------------------------------------------------------------------ */

/* Takes the card's PCIe ask and caches what the sysfs summary reports without
 * touching hardware. Called by a100_runtime_add() before the card is listed. */
void a100_link_setup(struct a100_card *card, const struct gu_pcie_policy *pcie);
/* The poll-work hook: refreshes the cached link reading and, once the driver's
 * own PCIe init has had its say, walks the ladder. Requires a successful gate
 * and card->lock. @now is the poll work's own timestamp. */
void a100_link_maintain(struct a100_card *card, u64 now);
/* Forget that the ladder ran, so the next driver init walks it again. Called
 * from the bus notifier's unbind edge, with the pci device lock held. */
void a100_link_reset(struct a100_card *card);

/* ------------------------------------------------------------------ */
/* hbm.c - the poll work, the idle governor and the PM notifier        */
/* ------------------------------------------------------------------ */

/* Re-arm the per-card delayed work (also used by the gate notifier). */
void a100_card_queue(struct a100_card *card, unsigned long delay);
/* The single per-card work item: gate -> mclk maintenance -> HBM governor. */
void a100_hbm_work(struct work_struct *work);
int  a100_hbm_start(struct a100_card *card);
void a100_hbm_stop(struct a100_card *card);

/* Restore the busy profile and drop all cached hardware state. Called from
 * notifier context with the pci device lock already held. */
void a100_card_quiesce(struct a100_card *card);

#endif /* A100_RUNTIME_INTERNAL_H */
