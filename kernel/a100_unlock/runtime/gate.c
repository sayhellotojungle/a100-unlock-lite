// SPDX-License-Identifier: GPL-2.0-only
/*
 * a100_unlock runtime layer - BAR0 access gate.
 *
 * Derived from gpu-unlock 3.0.0-beta (GPL-2.0-only), kernel/gpu_unlock/
 * hbm_work.c (begin()/end()/pci_notify()) and firmware.c (the GFW/GSP boot
 * check). See runtime/internal.h for the register documentation.
 *
 * Nothing in the runtime layer may touch BAR0 unless every one of these is
 * true, checked in this order while the pci device lock is held:
 *
 *   1. the nvidia driver currently owns the device (tracked through a pci bus
 *      notifier, re-validated on every access),
 *   2. the device is in PCI_D0,
 *   3. the GFW boot byte and the GSP RISCV status say the firmware is up,
 *   4. PCI_COMMAND has the MEMORY window enabled,
 *   5. the device is runtime-active (never resumed from here), and
 *   6. the caller holds the pci device lock (trylock from workqueue context).
 *
 * The boot-time privileged transaction owned by the core (main.c/unlock.c) is
 * what opens the PLL and refresh PLMs; if it did not run, a100_profile_capture()
 * returns -EACCES and says so.
 */
#include <linux/device.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/notifier.h>
#include <linux/pci.h>
#include <linux/pm_runtime.h>
#include <linux/string.h>

#include "internal.h"

bool a100_pri_booted(void __iomem *bar)
{
	u32 boot = readl(bar + A100_GFW_BOOT);
	u32 gsp = readl(bar + A100_GSP_RISCV);

	return !inaccessible(boot) && !inaccessible(gsp) &&
	       (boot & 0xff) == 0xff &&
	       ((gsp & 7) == 3 || (gsp & 7) == 5);
}

/*
 * nvidia owns the device.
 *
 * The driver core writes pdev->dev.driver (and only that pointer) under the
 * pci device lock, in pci_device_probe()/pci_device_remove(); a driver bound
 * under that pointer cannot have its module unloaded, so while we hold the
 * lock a single load of the pointer and the dereference of its stable name is
 * race-free. That is a100_gate_bound_locked(), and every authoritative use
 * (the gate chain, the bus notifier) runs under that lock.
 *
 * There is deliberately NO unlocked bound test: device_is_bound() and any
 * other lockless peek at the binding state have an unsettled locking contract
 * (the driver core updates it under the device lock), and an unlocked
 * dereference of dev->driver->name is a use-after-free window against a
 * driver that unbinds mid-check - the same hazard main.c's
 * card_bound_locked() exists to prevent. The poll work therefore never
 * re-reads the binding itself: card->bound is maintained by the bus notifier
 * (under the device lock) and the gate chain re-establishes the truth on
 * every gated access anyway, so a lost edge can only ever select the wrong
 * polling interval, never an unsafe access.
 */
bool a100_gate_bound_locked(struct a100_card *card)
{
	struct device_driver *drv = READ_ONCE(card->pdev->dev.driver);

	return drv && drv->name && !strcmp(drv->name, A100_DRIVER_NAME);
}

/*
 * A usage reference must already be held; never queue a resume here, or the
 * governor would wake a GPU that the driver had deliberately suspended.
 *
 * The "is it active" test and the reference take must be a single atomic step.
 * pm_runtime_suspended() + pm_runtime_get_noresume() as two unlocked reads
 * were not: they treat RPM_RESUMING as "not suspended", so a resume still
 * waiting for the device lock we hold let us MMIO a device that had not
 * reached D0 yet, and a suspend starting between the two reads only lost the
 * race on the suspend path's own locking. pm_runtime_get_if_in_use() checks
 * runtime_status == RPM_ACTIVE and usage_count > 0 under power.lock and
 * increments in the same critical section: we touch BAR0 only while the
 * nvidia driver itself is holding the device in use (which is exactly when
 * activity sampling matters), and a resuming, suspending or idle-eligible
 * device is a clean -EAGAIN.
 *
 * This call is pinned to pm_runtime_get_if_in_use(dev) deliberately: its
 * one-argument form and its (active && usage_count > 0) semantics are
 * identical in every kernel this module is built for - verified against the
 * v6.8 and v6.14 include/linux/pm_runtime.h and their runtime-PM
 * implementations. pm_runtime_get_if_active() is NOT portable across that
 * range: it takes a second bool (ign_usage_count) in v6.8 and has dropped it
 * again by v6.14. nvidia keeps its own usage references while the GPU is in
 * use, so this transient +1/-1 pair cannot strand the device either.
 */
static int a100_pm_active(struct pci_dev *pdev)
{
	if (!pm_runtime_enabled(&pdev->dev))
		return 0;			/* nothing will runtime-suspend it */
	if (pm_runtime_get_if_in_use(&pdev->dev) <= 0)
		return -EAGAIN;
	return 1;
}

/* Caller must hold the pci device lock. See internal.h for the contract. */
int a100_gate_check(struct a100_card *card)
{
	struct pci_dev *pdev = card->pdev;
	u16 command;
	int pm;

	if (!card->bar)
		return -ENXIO;
	/* Called with the device lock held: the authoritative bound test. */
	if (!a100_gate_bound_locked(card) || pdev->current_state != PCI_D0)
		return -ENODEV;
	pm = a100_pm_active(pdev);
	if (pm < 0)
		return -EAGAIN;
	if (pci_read_config_word(pdev, PCI_COMMAND, &command) || command == 0xffff ||
	    !(command & PCI_COMMAND_MEMORY))
		goto busy;
	if (!a100_pri_booted(card->bar))
		goto busy;
	return pm;

busy:
	if (pm > 0)
		pm_runtime_put(&pdev->dev);
	return -EAGAIN;
}

void a100_gate_put(struct a100_card *card, int pm)
{
	if (pm > 0)
		pm_runtime_put(&card->pdev->dev);
}

int a100_gate_lock(struct a100_card *card, bool blocking)
{
	struct device *dev = &card->pdev->dev;
	int pm;

	if (blocking) {
		if (device_lock_interruptible(dev))
			return -EINTR;
	} else if (!device_trylock(dev)) {
		return -EAGAIN;
	}

	pm = a100_gate_check(card);
	if (pm < 0) {
		device_unlock(dev);
		return pm;
	}
	return pm;
}

void a100_gate_unlock(struct a100_card *card, int pm)
{
	a100_gate_put(card, pm);
	device_unlock(&card->pdev->dev);
}

/*
 * BUS_NOTIFY_* runs with the pci device lock held. The poll work only ever
 * trylocks that lock, so cancelling it from here cannot wait on a lock that it
 * holds, and the a100_card_quiesce() calls below may take card->lock safely.
 */
static int a100_gate_notify(struct notifier_block *nb, unsigned long event, void *data)
{
	struct a100_card *card = container_of(nb, struct a100_card, pci_nb);

	if (data != &card->pdev->dev)
		return NOTIFY_DONE;

	switch (event) {
	case BUS_NOTIFY_BOUND_DRIVER:
	case BUS_NOTIFY_BIND_DRIVER:
		if (!a100_gate_bound_locked(card))
			break;
		WRITE_ONCE(card->bound, true);
		if (!READ_ONCE(card->stopping))
			a100_card_queue(card, 0);
		break;
	case BUS_NOTIFY_UNBIND_DRIVER:
	case BUS_NOTIFY_UNBOUND_DRIVER:
		WRITE_ONCE(card->bound, false);
		if (READ_ONCE(card->stopping))
			break;
		/* Whatever we leave programmed must be the safe profile. */
		a100_card_quiesce(card);
		/*
		 * The link ladder belongs to a driver init, not to a boot: the
		 * next probe re-runs RM's PCIe init, which puts the card's rate
		 * fields back on Gen2, and the walk has to follow it again. Not
		 * done for a sleep transition, whose arm below deliberately keeps
		 * link_walked set - nothing re-applies the Gen2 baseline after a
		 * resume either, so re-walking there would aim the ladder at a
		 * baseline that may not be there any more.
		 */
		a100_link_reset(card);
		dev_info(&card->pdev->dev,
			 "a100_unlock: %s: HBM governor stopped for driver unbind\n",
			 pci_name(card->pdev));
		break;
	default:
		break;
	}
	return NOTIFY_DONE;
}

int a100_gate_register(struct a100_card *card)
{
	int ret;

	card->pci_nb.notifier_call = a100_gate_notify;
	ret = bus_register_notifier(&pci_bus_type, &card->pci_nb);
	if (ret)
		return ret;
	card->pci_registered = true;
	/*
	 * The driver may already be bound and no notifier event will come for
	 * it, so seed the cached flag from one authoritative read: take the
	 * device lock only with the non-blocking try (this runs at probe
	 * registration; the core may hold the lock around our own probe path),
	 * and if it is not immediately free stay conservatively "bound" - the
	 * wrong answer only costs one fast poll before the gate chain, which
	 * tests the truth under the device lock itself, downgrades the
	 * interval. No lockless peek at the binding exists anywhere.
	 */
	if (device_trylock(&card->pdev->dev)) {
		WRITE_ONCE(card->bound, a100_gate_bound_locked(card));
		device_unlock(&card->pdev->dev);
	} else {
		WRITE_ONCE(card->bound, true);
	}
	return 0;
}

void a100_gate_unregister(struct a100_card *card)
{
	if (!card->pci_registered)
		return;
	bus_unregister_notifier(&pci_bus_type, &card->pci_nb);
	card->pci_registered = false;
}
