/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef A100_UNLOCK_UNLOCK_H
#define A100_UNLOCK_UNLOCK_H

#include "firmware.h"

struct gu_device;

enum gu_unlock_mode {
	GU_UNLOCK_BOOT,  /* cold, unbound card */
	GU_UNLOCK_RESUME, /* bound to nvidia, which has suspended it */
};

/*
 * Run the card's recipe (device->family, the parameter-narrowed copy of the
 * recipe table) on a cold, unbound supported card, or on one nvidia suspended
 * before system suspend, which resumes after this returns. Callers hold
 * pci_dev_lock. Returns 0 when the card is unlocked and handed back as found;
 * otherwise a negative errno. A failed transaction may have applied a prefix
 * of the table: it must not be reported as ready. If quiescence cannot be
 * established, DMA buffers and BAR ownership are retained until power off.
 * Unlocks of different cards may run concurrently with the same
 * shared firmware.
 */
int a100_unlock_run(struct gu_device *device, const struct a100_unlock_shared *shared,
		    enum gu_unlock_mode mode);

#endif
