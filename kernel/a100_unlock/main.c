// SPDX-License-Identifier: GPL-2.0-only
/*
 * a100_unlock - GA100 (A100 80GB PCIe, 0x20b5) pre-driver register unlock.
 *
 * One out-of-tree module, loaded from the initramfs before nvidia binds, that
 * performs a single SEC2 Booter transaction per card and then hands the card
 * back exactly as it found it:
 *
 *   - FP64 / full-rate SM speed selectors (SS0/SS1), unless fma=0
 *   - the per-GPC SM-RECONFIG TPC overrides, unless sm_reconfig=0
 *   - PCIe P2P mailbox permissions and secure-option read override, unless p2p=0
 *   - HBM/L2 ECC enable, unless ecc=0 (ecc=1 skips it when the board declines)
 *   - the FBPA PLL/refresh PLMs the runtime layer needs later
 *
 * Nothing here runs unless an operator names the cards to unlock in the
 * `targets` module parameter - the shipped configuration is inert - and a card
 * is only ever transacted while no driver owns it. The boot transaction is not
 * replayed after suspend; see unlock_cards() and a100_pm_notify().
 *
 * The runtime layer (a100_runtime_*) takes over once nvidia is bound: it owns
 * the sysfs knobs for the memory clock and the HBM idle governor.
 *
 * Derived from gpu-unlock 3.0.0-beta (GPL-2.0-only), which in turn carries the
 * cmpunlocker PLM tables and the Petri Krohn Booter gadget chain. See NOTICE.
 */
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/suspend.h>

#include "device.h"
#include "firmware.h"
#include "recipes.h"
#include "unlock.h"
#include "runtime/api.h"

static char *targets;
module_param(targets, charp, 0444);
MODULE_PARM_DESC(targets,
	"comma-separated PCI addresses (0000:31:00.0) or vendor:device pairs (10de:20b5) to unlock; "
	"empty (the default) does nothing, there is no \"all\"; read-only, set it on the "
	"kernel command line, needs a cold boot");

static bool fma = true;
module_param(fma, bool, 0444);
MODULE_PARM_DESC(fma, "write the SM speed selectors; read-only, set it on the kernel "
		     "command line, needs a cold boot (default: on)");

/* cmpunlocker's SM-RECONFIG overrides: one per-GPC TPC enable register, kept
 * so the card is left in the state that patch produces. Nothing in this module
 * depends on them, so they are a switch of their own rather than part of fma -
 * that one is the FP64/full-rate unlock, this one has no measured effect. */
static bool sm_reconfig = true;
module_param(sm_reconfig, bool, 0444);
MODULE_PARM_DESC(sm_reconfig,
	"write the per-GPC SM-RECONFIG TPC overrides; read-only, set it on the kernel "
	"command line, needs a cold boot (default: on)");

static int ecc = 1;
module_param(ecc, int, 0444);
MODULE_PARM_DESC(ecc, "0=off, 1=enable when the board asks for it, 2=force; read-only, set it on the kernel "
		     "command line, needs a cold boot (default: 1)");

static bool p2p = true;
module_param(p2p, bool, 0444);
MODULE_PARM_DESC(p2p, "open the PCIe P2P mailbox permissions; read-only, set it on the kernel "
		     "command line, needs a cold boot (default: on)");

static char *cmp170hx_geometry = "auto";
module_param(cmp170hx_geometry, charp, 0444);
MODULE_PARM_DESC(cmp170hx_geometry,
	"CMP 170HX memory layout: auto, off, 40, 64 or 80; read-only, set it on the kernel "
	"command line, needs a cold boot (default: auto, which reads the card's own CFG1/LMR)");

static uint cmp170hx_cfg1;
module_param(cmp170hx_cfg1, uint, 0444);
MODULE_PARM_DESC(cmp170hx_cfg1,
	"NV_PFB_FBPA_CFG1 value to write instead of the measured pair; read-only, needs a cold boot "
	"(default: 0, use the table)");

static uint cmp170hx_range;
module_param(cmp170hx_range, uint, 0444);
MODULE_PARM_DESC(cmp170hx_range,
	"NV_PFB_PRI_MMU_LOCAL_MEMORY_RANGE value to write instead of the measured pair; read-only, "
	"needs a cold boot (default: 0, use the table)");

static int pcie_gen;
module_param(pcie_gen, int, 0444);
MODULE_PARM_DESC(pcie_gen,
	"PCIe generation the link ladder aims at, on the CMP 170HX only: 0 = off (default), 2 = ask for nothing (the ladder starts above Gen2), 3 or 4; "
	"read-only, set it on the kernel command line, needs a cold boot. The card's own LNKCAP2 "
	"fuses cap it, and a link the card does not own exclusively is refused outright");

static bool bar1;
module_param(bar1, bool, 0444);
MODULE_PARM_DESC(bar1,
	"grow the CMP 170HX BAR1 to cover its framebuffer; read-only, set it on the kernel "
	"command line, needs a cold boot (default: off)");

/* Read by the runtime layer on every poll; see runtime/api.h. */
int a100_mclk_ndiv;
module_param(a100_mclk_ndiv, int, 0644);
MODULE_PARM_DESC(a100_mclk_ndiv, "HBM PLL NDIV override, 30..80, 0 = keep the boot profile");

/*
 * The idle governor ships off.
 *
 * It works - measured on a converted A100: 30 s after the last activity the
 * PLL coefficient goes to NDIV 20 and the refresh interval follows - but it
 * provides no benefit on this part. The HBM does not train at a low enough
 * voltage for a lower clock to save measurable power, so the only thing the
 * extra transitions add is risk surface: every drop and every restore stops
 * the framebuffer to move the PLL. The feature stays available for a user who
 * wants it (`a100_hbm_idle_ms=30000`), and 0 is an explicit, documented off
 * switch that a100_hbm_sample() honours by restoring the busy clock and going
 * quiet.
 *
 * The real opt-in for touching the card at all is still `targets=`: with no
 * target the module returns from init before it enumerates PCI, requests
 * firmware or creates any runtime state.
 */
int a100_hbm_idle_ms;
module_param(a100_hbm_idle_ms, int, 0644);
MODULE_PARM_DESC(a100_hbm_idle_ms, "quiet time in ms before the HBM clock drops to the idle NDIV, 0 disables the governor (default: 0, off)");

int a100_hbm_idle_ndiv = 20;
module_param(a100_hbm_idle_ndiv, int, 0644);
MODULE_PARM_DESC(a100_hbm_idle_ndiv, "HBM NDIV used while idle");

/* One card that is ours to unlock. The family copy is what the module
 * parameters narrow before each transaction; the recipe table stays const so
 * that cards of the same type can share it. */
struct a100_card {
	struct list_head node;
	struct gu_device device;
	struct gu_family *family;
	bool resume_warned;
	bool unlocked;
};

static LIST_HEAD(cards);
static struct a100_unlock_shared shared;

/* ------------------------------------------------------------------ targets */

static bool parse_hex(const char *s, const char *e, u16 *out)
{
	unsigned long v = 0;

	if (e - s > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
		s += 2;
	if (s >= e || e - s > 4)
		return false;
	for (; s < e; s++) {
		unsigned int d;

		if (*s >= '0' && *s <= '9')
			d = *s - '0';
		else if (*s >= 'a' && *s <= 'f')
			d = *s - 'a' + 10;
		else if (*s >= 'A' && *s <= 'F')
			d = *s - 'A' + 10;
		else
			return false;
		v = (v << 4) | d;
	}
	*out = (u16)v;
	return true;
}

static unsigned int colons(const char *s, const char *e)
{
	unsigned int n = 0;

	for (; s < e; s++)
		if (*s == ':')
			n++;
	return n;
}

/* Full BDF, exactly as pci_name() prints it. */
static bool match_bdf(const struct pci_dev *pdev, const char *s, const char *e)
{
	const char *name = pci_name(pdev);
	size_t len = e - s;

	return strlen(name) == len && !strncasecmp(name, s, len);
}

static bool match_vendor_device(const struct pci_dev *pdev, const char *s, const char *e)
{
	const char *colon = memchr(s, ':', e - s);
	u16 vendor, device;

	if (!colon)
		return false;
	if (!parse_hex(s, colon, &vendor) || !parse_hex(colon + 1, e, &device))
		return false;
	return pdev->vendor == vendor && pdev->device == device;
}

/* True when the comma-separated targets list names this device. Both a full
 * BDF (0000:01:00.0), which names exactly one slot, and a vendor:device pair
 * (10de:20b5), which names every card enumerating with that ID, are accepted;
 * warn_id_wildcards() reports what an ID entry pulled in.
 *
 * There is deliberately no "all" keyword: a single module parameter must not
 * be able to select every supported card in the machine. Anything the list does
 * not name exactly is not targeted, so a malformed entry fails closed and is
 * reported by report_unmatched(). */
static bool targeted(const struct pci_dev *pdev)
{
	const char *entry, *end;

	for (entry = targets; *entry; entry = *end ? end + 1 : end) {
		end = strchrnul(entry, ',');
		if (end == entry)
			continue;
		if (colons(entry, end) == 2 && match_bdf(pdev, entry, end))
			return true;
		if (colons(entry, end) == 1 && match_vendor_device(pdev, entry, end))
			return true;
	}
	return false;
}

static void report_unmatched(void)
{
	const char *entry, *end;

	for (entry = targets; *entry; entry = *end ? end + 1 : end) {
		struct a100_card *card;
		bool matched = false;

		end = strchrnul(entry, ',');
		if (end == entry)
			continue;
		list_for_each_entry(card, &cards, node) {
			struct pci_dev *pdev = card->device.pdev;
			size_t len = end - entry;

			if (strlen(pci_name(pdev)) == len &&
			    !strncasecmp(pci_name(pdev), entry, len)) {
				matched = true;
				break;
			}
			if (colons(entry, end) == 1 &&
			    match_vendor_device(pdev, entry, end)) {
				matched = true;
				break;
			}
		}
		if (!matched)
			pr_err("a100_unlock: no supported card at \"%.*s\"\n",
			       (int)(end - entry), entry);
	}
}

/* A vendor:device entry names a chip, not a card: on an eight-GPU node it
 * pulls in all eight, and every one of them gets the transaction. Count what
 * such an entry matched and make the operator see it, so "unlock my converted
 * card" cannot silently become "unlock the whole box". A BDF entry names
 * exactly one slot and needs no warning. */
static void warn_id_wildcards(void)
{
	const char *entry, *end;

	for (entry = targets; *entry; entry = *end ? end + 1 : end) {
		struct a100_card *card;
		unsigned int matched = 0;

		end = strchrnul(entry, ',');
		if (end == entry || colons(entry, end) != 1)
			continue;
		list_for_each_entry(card, &cards, node) {
			if (match_vendor_device(card->device.pdev, entry, end))
				matched++;
		}
		if (matched > 1)
			pr_warn("a100_unlock: \"%.*s\" is a device id, it matched %u cards "
				"and every one is targeted; name PCI addresses "
				"(0000:31:00.0) to unlock a single card\n",
				(int)(end - entry), entry, matched);
	}
}

/* --------------------------------------------------------------- card list */

/* Refresh the writable family copy from the recipe and from the parameters.
 * Structural pointers (fw, booter, feat, fuse) are never edited. */
static void prepare_family(struct a100_card *card)
{
	int ecc_mode = clamp(ecc, 0, 2);

	*card->family = *card->device.recipe->family;
	if (!fma)
		card->family->selectors.count = 0;
	if (!sm_reconfig)
		card->family->sm_reconfig = false;
	if (!p2p)
		card->family->p2p = false;
	if (ecc_mode == 0)
		card->family->ecc = NULL;
	/*
	 * The PCIe ask is narrowed here and never widened. bar1=0 drops the
	 * decoder writes, and pcie_gen=0 drops the ladder; a non-zero pcie_gen
	 * picks a rung at or below the one the recipe names, so pcie_gen=3 on a
	 * recipe that asks for Gen4 is a legitimate "Gen3 is enough" and
	 * pcie_gen=4 on the A100 recipe is still no ladder at all. That last one
	 * is the point of testing the recipe's own value instead of assigning:
	 * the A100's link is the board firmware's, and no parameter on this
	 * module's command line may turn another device into the experiment.
	 */
	if (!bar1)
		card->family->pcie.bar1 = NULL;
	if (pcie_gen == 0)
		card->family->pcie.link_speed = 0;
	else if (card->family->pcie.link_speed)
		card->family->pcie.link_speed = min_t(u8, pcie_gen, GU_LINK_GEN_MAX);
	card->device.family = card->family;
	card->device.ecc_forced = ecc_mode == 2;
	card->device.cmp_policy = cmp170hx_geometry;
	card->device.cmp_cfg1 = cmp170hx_cfg1;
	card->device.cmp_range = cmp170hx_range;
	card->device.cmp_geometry = NULL;
	card->device.cmp_booter_timeout = false;
}

static void drop_card(struct a100_card *card)
{
	list_del(&card->node);
	kfree(card->family);
	pci_dev_put(card->device.pdev);
	kfree(card);
}

static struct a100_card *add_card(struct pci_dev *pdev, const struct gu_card *recipe)
{
	struct a100_card *card;

	card = kzalloc(sizeof(*card), GFP_KERNEL);
	if (!card)
		return NULL;
	card->family = kzalloc(sizeof(*card->family), GFP_KERNEL);
	if (!card->family) {
		kfree(card);
		return NULL;
	}
	card->device.pdev = pci_dev_get(pdev);
	card->device.recipe = recipe;
	*card->family = *recipe->family;
	card->device.family = card->family;
	list_add_tail(&card->node, &cards);
	return card;
}

/* -------------------------------------------------------------------- unlock */

/*
 * Who owns the card, read the only way it may be read: the driver core
 * assigns pdev->driver in pci_device_probe() and clears it in
 * pci_device_remove(), both with the pci device lock held. Reading it outside
 * the lock is a data race on a pointer this module then dereferences for
 * ->name, so a driver that unbinds mid-check leaves a print of freed module
 * text. Both the test and the name it logs therefore stay inside the lock.
 *
 * Caller must hold pci_dev_lock().
 */
static bool card_bound_locked(struct pci_dev *pdev, const char *stage)
{
	const struct pci_driver *drv = pdev->driver;

	if (!drv)
		return false;
	pci_info(pdev, "a100_unlock: %s: bound to %s, left alone\n", stage, drv->name);
	return true;
}

/* Same question for a caller that is not holding the lock yet. */
static bool card_bound(struct pci_dev *pdev, const char *stage)
{
	bool bound;

	pci_dev_lock(pdev);
	bound = card_bound_locked(pdev, stage);
	pci_dev_unlock(pdev);
	return bound;
}

/*
 * Run every selected cold card once, and only while no driver owns it. Serial
 * on purpose: one transaction is short, and a boot-time queue of four cards
 * does not need concurrency to stay inside the initramfs budget.
 *
 * Two ownership gates wrap the transaction, both taken under pci_dev_lock():
 *
 *   1. before the round's firmware assets are grouped, so a card that cannot
 *      be used never opens a firmware request or a devres group on a device a
 *      probe is in flight on (firmware.c scopes each request with
 *      devres_open_group()/devres_release_group(), and really_probe() refuses
 *      a device carrying devres), and
 *   2. immediately before a100_unlock_run(), whose contract is a cold, unbound
 *      card and which requires the lock.
 *
 * The gates are not redundant, and the lock must not be held across gate 1:
 * a100_unlock_load_shared() ends in request_firmware(), which can block for an
 * unbounded time on the uevent/fallback path and needs userspace to make that
 * progress - while the very bind/unbind sysfs paths udev drives take this same
 * device lock. Sleeping on it across a firmware wait would deadlock against
 * the side that has to answer it, so the ownership state is re-read at gate 2
 * rather than assumed from gate 1.
 *
 * Both gates fail closed: a card anybody owns is left exactly as found.
 */
static void unlock_cards(void)
{
	struct a100_card *card;
	int ret;

	list_for_each_entry(card, &cards, node) {
		struct pci_dev *pdev = card->device.pdev;

		if (card_bound(pdev, "preparation"))
			continue;

		prepare_family(card);
		ret = a100_unlock_load_shared(&card->device, &shared);
		if (ret) {
			pci_err(pdev, "a100_unlock: firmware load failed (%d)\n", ret);
			continue;
		}

		pci_dev_lock(pdev);
		if (card_bound_locked(pdev, "transaction")) {
			pci_dev_unlock(pdev);
			continue;
		}
		for (;;) {
			const struct cmp_geometry *geom = card->device.cmp_geometry;
			const struct cmp_geometry *next;

			ret = a100_unlock_run(&card->device, &shared, GU_UNLOCK_BOOT);
			next = card->device.cmp_booter_timeout && ret ?
				cmp170hx_fallback(geom) : NULL;
			if (!next)
				break;
			/* What is being asked for, not what will be written: the
			 * retry re-reads the card's own two layout words, and a card
			 * that already decodes at least that wide gets nothing
			 * written and says so with its own reason= line. */
			pci_warn(pdev, "a100_unlock: the %s geometry did not boot, asking for one step down at %s\n",
				 geom ? geom->name : "requested", next->name);
			card->device.cmp_booter_timeout = false;
			card->device.cmp_policy = next->name;
		}
		pci_dev_unlock(pdev);

		if (ret) {
			pci_err(pdev, "a100_unlock: unlock failed (%d)\n", ret);
			continue;
		}
		pci_info(pdev, "a100_unlock: unlocked\n");
		card->unlocked = true;
		/* The runtime layer keeps this pointer: the family copy is what
		 * the parameters narrowed, it is not freed while the card is
		 * registered, and nothing writes it after this point. */
		if (a100_runtime_add(pdev, &card->family->pcie))
			pci_warn(pdev, "a100_unlock: runtime layer did not attach\n");
	}
	a100_unlock_release_shared(&shared);
}

/*
 * The boot transaction is not replayed here.
 *
 * Every card still on the list at this point is bound to nvidia - that is what
 * it was suspended with - and the SEC2 window the transaction needs is closed
 * for the rest of the power cycle once the driver has restored GSP from its own
 * dev_pm_ops (docs/RISKS.md R4). There is no alternative boot or firmware
 * mechanism that could reopen it, so a replay on an already-bound card could
 * only fight the driver for BAR0, the DMA buffers and WPR2 and end in -EBUSY,
 * exactly the "card left half-transacted under a live driver" failure the rest
 * of this module is written to avoid. Re-running it here is also unsafe by
 * construction: a PM notifier must not block on pci_dev_lock() - the driver and
 * PM core can hold it across the whole transition, which is why the runtime
 * layer's notifiers only ever trylock it - and the transaction requires it.
 *
 * So PM_POST_SUSPEND records what was lost and touches no register. The card
 * keeps whatever state came back with power; a100_runtime_resume_lost() keeps
 * that visible in the sysfs status line, and re-applying the transaction means
 * a cold boot, or an explicit unbind/rebind the operator drives from outside.
 *
 * Nothing is read from pdev->driver here either: the answer is already known
 * and lockless reads of it are what card_bound_locked() exists to prevent.
 */
static int a100_pm_notify(struct notifier_block *nb, unsigned long event, void *unused)
{
	struct a100_card *card;

	if (event != PM_POST_SUSPEND)
		return NOTIFY_DONE;
	list_for_each_entry(card, &cards, node) {
		if (!card->unlocked)
			continue;
		/* The selectors are power-on state and there is no second
		 * chance until the next cold boot, so say so once per card. */
		if (!card->resume_warned) {
			card->resume_warned = true;
			pci_warn(card->device.pdev,
				 "a100_unlock: unlock not replayed after resume; the card keeps "
				 "its post-power-on state, a cold boot re-applies it\n");
		}
		a100_runtime_resume_lost(card->device.pdev, true);
	}
	return NOTIFY_DONE;
}

static struct notifier_block a100_pm_nb = {
	.notifier_call = a100_pm_notify,
	.priority = 1,
};

/* ---------------------------------------------------------------------- init */

static int __init a100_unlock_init(void)
{
	struct pci_dev *pdev = NULL;
	struct a100_card *card, *next;
	const struct gu_card *recipe;
	int ret;

	/* Loaded ahead of nvidia on every boot, and inert unless the operator
	 * opted in: nothing is named, so nothing is touched. The shipped
	 * /etc/modprobe.d/a100-unlock.conf deliberately leaves this empty. */
	if (!targets || !*targets)
		return 0;
	/* Not a target list, and never was a safe one: it would transact every
	 * supported card in the machine, including the ones the operator did
	 * not mean. Refuse it loudly rather than narrow it silently. */
	if (!strcasecmp(targets, "all")) {
		pr_err("a100_unlock: targets=\"all\" is not supported; name cards explicitly - "
		       "PCI addresses (0000:31:00.0) for one card, vendor:device (10de:20b5) "
		       "for every card enumerating with that id\n");
		return 0;
	}
	if (ecc < 0 || ecc > 2) {
		pr_warn("a100_unlock: ecc=%d is not 0, 1 or 2, clamping\n", ecc);
		ecc = clamp(ecc, 0, 2);
	}
	if (a100_mclk_ndiv && (a100_mclk_ndiv < 30 || a100_mclk_ndiv > 80)) {
		pr_warn("a100_unlock: a100_mclk_ndiv=%d is outside 30..80, ignoring it\n",
			a100_mclk_ndiv);
		a100_mclk_ndiv = 0;
	}
	if (!cmp170hx_policy_valid(cmp170hx_geometry)) {
		/* Not auto. The default is auto, and on a card whose fuses are
		 * burned auto means the widest pair this module carries, so a
		 * malformed value would have requested the largest decode the card
		 * can take - the opposite of what an unreadable value should
		 * decide. Write nothing and say so. */
		pr_warn("a100_unlock: cmp170hx_geometry=\"%s\" is not auto, off, 40, 64 or 80; writing no geometry\n",
			cmp170hx_geometry);
		cmp170hx_geometry = "off";
	}
	if (pcie_gen && (pcie_gen < GU_LINK_GEN_MIN || pcie_gen > GU_LINK_GEN_MAX)) {
		pr_warn("a100_unlock: pcie_gen=%d is not 0, 2, 3 or 4, ignoring it\n", pcie_gen);
		pcie_gen = 0;
	}

	ret = a100_runtime_init();
	if (ret)
		pr_warn("a100_unlock: runtime layer unavailable (%d), clock and idle knobs disabled\n",
			ret);

	while ((pdev = pci_get_device(PCI_VENDOR_ID_NVIDIA, PCI_ANY_ID, pdev))) {
		recipe = gu_card_find(pdev->device);
		if (!recipe)
			continue;
		if (!targeted(pdev))
			continue;
		if (!add_card(pdev, recipe)) {
			pr_err("a100_unlock: out of memory while enumerating\n");
			break;
		}
	}
	if (pdev)
		pci_dev_put(pdev);

	report_unmatched();
	warn_id_wildcards();
	if (list_empty(&cards)) {
		pr_info("a100_unlock: no targeted card present\n");
		a100_runtime_exit();
		return 0;
	}

	unlock_cards();

	list_for_each_entry_safe(card, next, &cards, node)
		if (!card->unlocked)
			drop_card(card);
	if (list_empty(&cards)) {
		a100_runtime_exit();
		return 0;
	}
	register_pm_notifier(&a100_pm_nb);
	return 0;
}

static void __exit a100_unlock_exit(void)
{
	struct a100_card *card, *next;

	if (!list_empty(&cards))
		unregister_pm_notifier(&a100_pm_nb);
	list_for_each_entry_safe(card, next, &cards, node) {
		a100_runtime_remove(card->device.pdev);
		drop_card(card);
	}
	a100_runtime_exit();
}

module_init(a100_unlock_init);
module_exit(a100_unlock_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("A100 (GA100 0x20b5) pre-driver register unlock");
MODULE_VERSION("0.1.0");
