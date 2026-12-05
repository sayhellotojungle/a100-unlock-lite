/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef A100_UNLOCK_CMP170HX_H
#define A100_UNLOCK_CMP170HX_H

#include <linux/device.h>
#include <linux/io.h>
#include <linux/types.h>

/*
 * CMP 170HX memory geometry.
 *
 * The CMP 170HX is a GA100 part whose fuses let the memory decoder see only
 * part of the HBM that is soldered on: the card boots with
 * NV_PFB_PRI_MMU_LOCAL_MEMORY_RANGE (LMR) decoding 8 GiB (device 0x20c2) or
 * 10 GiB (device 0x2082) while 64 GiB or 40 GiB of stacks are physically
 * present. cmpunlocker opens that capacity with two volatile writes - that one
 * plus NV_PFB_FBPA_CFG1 (CFG1, the per-partition size) - and it reads the
 * card's own two words to decide which pair to write, rather than trusting a
 * card table. This file does the same, in a standalone module.
 *
 * Both words are volatile: an FLR puts them back, which is why this module's
 * CMP handover runs without one, and nothing here touches fuses, the VBIOS or
 * the InfoROM (AGENTS.md hard rule 1, which rules out persistent writes). A
 * wrong pair does not damage the card, but it does leave it unable to address
 * its own framebuffer until the next power cycle. Hence: only pairs measured on
 * hardware are written without being requested explicitly, and the card itself
 * is read before anything is decided.
 */

#define CMP_DEV_8GB	0x20c2u  /* the SKU with a hidden FBP pair     */
#define CMP_DEV_10GB	0x2082u  /* ten partitions, nothing to unlock  */

/* Whether this device id is one of the CMP 170HX SKUs this file knows. The
 * card table in recipes.c maps exactly these two ids to the CMP family, so the
 * transaction asks this instead of re-reading the family pointer. */
static inline bool cmp170hx_is_cmp(u16 device)
{
	return device == CMP_DEV_8GB || device == CMP_DEV_10GB;
}

/* One geometry: the two register values and what the pair declares. */
struct cmp_geometry {
	u64 bytes;	    /* what the pair decodes to (physical)         */
	u32 fbpa_cfg1;	    /* NV_PFB_FBPA_CFG1   (0x009a0204)             */
	u32 range;	    /* NV_PFB_PRI_MMU_LOCAL_MEMORY_RANGE (0x100ce0) */
	u8 partitions;	    /* FBP count the pair declares: 8 or 10        */
	u8 part_bits;	    /* one partition, as a shift: 30 = 1 GiB       */
	bool verified;	    /* the pair comes from a measurement            */
	const char *name;   /* operator-facing label: dmesg, sysfs         */
};

/*
 * What the card reported about itself, read before anything was written.
 *
 * The timing matters: CFG1 and LMR are live registers this module itself
 * writes, so a snapshot taken after a geometry write describes our own write
 * and not the fuses. cmpunlocker learned that the hard way (see
 * docs/CMP170HX-FUSE-DATA.zh-CN.md, the section on the burn test racing the
 * geometry write): the same
 * physical card reported burned and unburned depending on when the snapshot
 * ran. Everything here is captured once, first thing, and 'burned' is only
 * ever set from that snapshot.
 */
struct cmp_probe {
	u32 stock_range;    /* LMR as found                 */
	u32 stock_cfg1;	    /* CFG1 as found                */
	u64 stock_bytes;    /* what the pair decodes, 0 = unreadable */
	u8 partitions;	    /* LMR[8:7]: 8, 10, 12 or 14    */
	u8 part_bits;	    /* CFG1[19:16] + 26, 0 = invalid */
	bool readable;	    /* both words answered          */
	bool burned;	    /* this SKU has a hidden FBP pair */
};

/*
 * Read the card's own memory configuration. Never writes; safe to call on a
 * card we end up refusing. Returns -EIO when neither word is readable, which
 * means BAR0 is not answering and nothing downstream can be trusted.
 */
int cmp170hx_probe(struct device *dev, void __iomem *bar, resource_size_t len,
		   u16 device, struct cmp_probe *probe);

/*
 * Decide the geometry to write for this card.
 *
 *   policy  the cmp170hx_geometry= value: auto, off, 40, 64 or 80.
 *   cfg1/range  an operator-supplied pair; when non-zero it replaces the
 *               table's values and the result is reported as unverified.
 *   scratch   storage for the operator pair (the return value may point here).
 *
 * Returns the pair to append to the Booter sequence, or NULL to leave the
 * card's fused decode alone: either nothing is known for this card, or the
 * card already decodes at least as much as was asked for. *reason always says
 * which rule decided, so the boot log records the choice and not the
 * intention.
 */
const struct cmp_geometry *cmp170hx_select(struct device *dev, u16 device,
					   const struct cmp_probe *probe,
					   const char *policy, u32 cfg1,
					   u32 range,
					   struct cmp_geometry *scratch,
					   const char **reason);

bool cmp170hx_policy_valid(const char *policy);

/*
 * The step down from a geometry the Booter could not boot with: 80 GiB -> 64
 * GiB -> NULL. cmpunlocker walks the same ladder and only walks it on a falcon
 * timeout, because that is the one failure the wide layout is known to cause
 * (the booter reached the old WPR at the old top). Any other failure leaves
 * the pair alone: changing CFG1/LMR after the Booter passed takes the card
 * down for the whole session, measured.
 */
const struct cmp_geometry *cmp170hx_fallback(const struct cmp_geometry *geom);

#endif /* A100_UNLOCK_CMP170HX_H */
