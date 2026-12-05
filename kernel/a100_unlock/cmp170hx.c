// SPDX-License-Identifier: GPL-2.0-only
/*
 * CMP 170HX memory geometry: read the card's own two layout words, decide
 * which measured pair opens its HBM, and refuse when the evidence disagrees.
 *
 * Provenance of the three pairs below, all of them measured rather than
 * derived:
 *
 *   - gpu-unlock 3.0.0-beta, kernel/gpu_unlock/recipes.c (cmp170hx_8gb_geometry,
 *     cmp170hx_10gb_geometry), carrying cmpunlocker commit 2d10f891's
 *     common/constants.yaml "8gb" and "10gb" profiles.
 *   - cmpunlocker driver/dynfb/cmp_dynamic.h:38-40 for the wide layout
 *     (CMP_DYN_80G_CFG1 / CMP_DYN_80G_LMR), whose measurement record is the
 *     "final 80 GiB recipe, measured on card 09" section of
 *     docs/CMP170HX-FUSE-DATA.zh-CN.md in that repository: a log line of
 *     "CMP-DYN GEOM ... want CFG1=0x02779000 LMR=0x0000028b readback
 *     CFG1=0x02779000 LMR=0x0000028b", followed by a byte-exact 78 GiB
 *     fill/verify across all ten FBPs.
 *
 * gpu-unlock and constants.yaml name the profiles after what the card reports
 * *before* the write (the "8gb" and "10gb" SKUs); this file names them after
 * what the card decodes *after* it (64g, 40g, 80g), which is the number the
 * owner sees in nvidia-smi and the number the Booter's layout is sized
 * against. Both names appear in the log lines so a report from either tool
 * remains traceable.
 *
 * The two field encodings are cmpunlocker's, read off the card exactly as
 * _kgspCmpDynFbpCountWord() and _kgspCmpDynPartShiftWord() read them:
 *
 *   LMR[8:7]   FBP partition count: 0 -> 8, 1 -> 10, 2 -> 12, 3 -> 14
 *   CFG1[19:16] one partition: 4 -> 1 GiB, 6 -> 4 GiB, 7 -> 8 GiB (nibble + 26)
 *
 * That is a second, independent reading of the same capacity as the
 * multiplier/exponent decode in memory.c, and the two agreeing is the check
 * that the pair we are about to write is self-consistent.
 */
#include <linux/kernel.h>
#include <linux/string.h>

#include "cmp170hx.h"
#include "memory.h"
#include "registers.h"

#define SZ_8GiB		(8ull << 30)
#define SZ_10GiB	(10ull << 30)
#define SZ_40GiB	(40ull << 30)
#define SZ_64GiB	(64ull << 30)
#define SZ_80GiB	(80ull << 30)

#define CMP_LMR_COUNT_SHIFT	7u
#define CMP_LMR_COUNT_MASK	3u
#define CMP_CFG1_SIZE_SHIFT	16u
#define CMP_CFG1_SIZE_MASK	0xfu
#define CMP_CFG1_SIZE_MIN	4u	/* 1 GiB per partition  */
#define CMP_CFG1_SIZE_MAX	7u	/* 8 GiB per partition  */
#define CMP_BASE_PARTITIONS	8u

/*
 * The stock layout of an untouched card: eight partitions of one GiB. Not a
 * pair we write - the pair the card comes up with, and the reason the 10 GiB
 * SKU's 40 GiB pair looks odd next to the others (ten partitions, not eight).
 */
static const struct cmp_geometry *const cmp_geometry_all[] = {
	/* constants.yaml "10gb": the 10 GiB SKU, ten partitions of 4 GiB. */
	&(const struct cmp_geometry){
		.bytes = SZ_40GiB, .fbpa_cfg1 = 0x02669000, .range = 0x0000028a,
		.partitions = 10, .part_bits = 32, .verified = true,
		.name = "40g",
	},
	/* constants.yaml "8gb": the 8 GiB SKU with its pair still hidden. */
	&(const struct cmp_geometry){
		.bytes = SZ_64GiB, .fbpa_cfg1 = 0x02779000, .range = 0x0000020b,
		.partitions = 8, .part_bits = 33, .verified = true,
		.name = "64g",
	},
	/* cmp_dynamic.h:38-40, the 8 GiB SKU after its FBP pair was burned. */
	&(const struct cmp_geometry){
		.bytes = SZ_80GiB, .fbpa_cfg1 = 0x02779000, .range = 0x0000028b,
		.partitions = 10, .part_bits = 33, .verified = true,
		.name = "80g",
	},
};

static const struct cmp_geometry *by_name(const char *name)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(cmp_geometry_all); i++)
		if (!strcmp(cmp_geometry_all[i]->name, name))
			return cmp_geometry_all[i];
	return NULL;
}

static bool inaccessible(u32 value)
{
	return value == ~0u || (value & 0xffff0000u) == 0xbadf0000u ||
	       (value & 0xfff00000u) == 0xbad00000u;
}

static int probe_read(void __iomem *bar, resource_size_t len, u32 offset,
		      u32 *value)
{
	if ((u64)offset + 4 > len)
		return -ERANGE;
	*value = readl(bar + offset);
	return inaccessible(*value) ? -EIO : 0;
}

/* cmp_dynamic.h:_kgspCmpDynFbpCountWord */
static u8 lmr_partitions(u32 range)
{
	return CMP_BASE_PARTITIONS +
	       2u * ((range >> CMP_LMR_COUNT_SHIFT) & CMP_LMR_COUNT_MASK);
}

/* cmp_dynamic.h:_kgspCmpDynPartShiftWord: 0 when the nibble is out of range. */
static u8 cfg1_part_bits(u32 cfg1)
{
	u8 size = (cfg1 >> CMP_CFG1_SIZE_SHIFT) & CMP_CFG1_SIZE_MASK;

	if (size < CMP_CFG1_SIZE_MIN || size > CMP_CFG1_SIZE_MAX)
		return 0;
	return size + 26u;
}

/* What a pair declares, from the partition fields alone (cmp_dynamic.h's
 * _kgspCmpDynFbBytesPair). Zero when either field is unusable. */
static u64 pair_bytes(const struct cmp_geometry *geom)
{
	if (!geom->partitions || !geom->part_bits)
		return 0;
	return (u64)geom->partitions << geom->part_bits;
}

int cmp170hx_probe(struct device *dev, void __iomem *bar, resource_size_t len,
		   u16 device, struct cmp_probe *probe)
{
	struct gu_memory_info info = { };

	if (!bar || !probe)
		return -EINVAL;
	memset(probe, 0, sizeof(*probe));

	if (probe_read(bar, len, GU_LOCAL_MEMORY_RANGE_OFFSET,
		       &probe->stock_range))
		probe->stock_range = ~0u;
	if (probe_read(bar, len, GU_FBPA_CFG1_OFFSET, &probe->stock_cfg1))
		probe->stock_cfg1 = ~0u;
	if (!gu_memory_decode_range(probe->stock_range, &info))
		probe->stock_bytes = info.physical_bytes;
	if (probe->stock_range != ~0u)
		probe->partitions = lmr_partitions(probe->stock_range);
	if (probe->stock_cfg1 != ~0u)
		probe->part_bits = cfg1_part_bits(probe->stock_cfg1);
	probe->readable = probe->stock_range != ~0u && probe->stock_cfg1 != ~0u;

	/*
	 * The burn signal, on cmpunlocker's own two conditions. The device id
	 * is not decoration: the ten partitions of a 10 GiB SKU look exactly
	 * like the ten partitions of a burned 8 GiB SKU, and only one of the
	 * two has a partition pair to spare.
	 */
	probe->burned = device == CMP_DEV_8GB && probe->partitions > 8;

	dev_info(dev,
		 "a100_unlock: stage=cmp-probe device=%#x cfg1=%#x range=%#x stock=%llu MiB partitions=%u part_bits=%u burned=%u readable=%u\n",
		 device, probe->stock_cfg1, probe->stock_range,
		 (unsigned long long)(probe->stock_bytes >> 20),
		 probe->partitions, probe->part_bits, probe->burned,
		 probe->readable);
	return probe->readable ? 0 : -EIO;
}

static const char *bytes_name(u64 bytes)
{
	if (bytes == SZ_8GiB)
		return "8g";
	if (bytes == SZ_10GiB)
		return "10g";
	if (bytes == SZ_40GiB)
		return "40g";
	if (bytes == SZ_64GiB)
		return "64g";
	if (bytes == SZ_80GiB)
		return "80g";
	return "unknown";
}

/*
 * "64", "64g" and "G64" all mean the same thing to a person typing a module
 * parameter, and the unit is what nvidia-smi prints, so accept either form.
 */
static bool parse_policy(const char *policy, const char **name)
{
	static const struct { const char *asked, *entry; } sizes[] = {
		{ "40", "40g" }, { "64", "64g" }, { "80", "80g" },
	};
	unsigned int i;

	if (!policy || !*policy || !strcasecmp(policy, "auto"))
		return false;
	for (i = 0; i < ARRAY_SIZE(sizes); i++) {
		size_t len = strlen(sizes[i].asked);

		if (!strcasecmp(policy, sizes[i].asked) ||
		    (!strncasecmp(policy, sizes[i].asked, len) &&
		     (policy[len] | 0x20) == 'g' && !policy[len + 1]) ||
		    /* The unit in front, which is how a person writing a bare
		     * capacity often writes it. policy is known non-empty above,
		     * so policy + 1 cannot run off the end. */
		    ((policy[0] | 0x20) == 'g' &&
		     !strcasecmp(policy + 1, sizes[i].asked))) {
			*name = sizes[i].entry;
			return true;
		}
	}
	return false;
}

bool cmp170hx_policy_valid(const char *policy)
{
	const char *name = NULL;

	if (!policy || !*policy)
		return true;
	if (!strcasecmp(policy, "auto") || !strcasecmp(policy, "off"))
		return true;
	return parse_policy(policy, &name) && name;
}

/* The pair this card's SKU and fused partition count are measured for. */
static const struct cmp_geometry *auto_pair(u16 device,
					    const struct cmp_probe *probe)
{
	if (device == CMP_DEV_8GB)
		/* Burned cards declare what a real A100 80 GB declares. */
		return by_name(probe->burned ? "80g" : "64g");
	if (device == CMP_DEV_10GB)
		return by_name("40g");
	return NULL;
}

const struct cmp_geometry *cmp170hx_fallback(const struct cmp_geometry *geom)
{
	if (!geom)
		return NULL;
	if (!strcmp(geom->name, "80g"))
		return by_name("64g");
	return NULL; /* 64g and 40g are the bottom of the ladder */
}

static void log_choice(struct device *dev, const struct cmp_geometry *geom,
		       const struct cmp_probe *probe, const char *reason)
{
	dev_info(dev, "a100_unlock: stage=cmp-geometry name=%s cfg1=%#x range=%#x bytes=%llu MiB partitions=%u part_bits=%u verified=%u stock=%llu MiB reason=%s\n",
		 geom->name, geom->fbpa_cfg1, geom->range,
		 (unsigned long long)(geom->bytes >> 20), geom->partitions,
		 geom->part_bits, geom->verified,
		 (unsigned long long)(probe->stock_bytes >> 20), reason);
}

/*
 * The two words must agree with each other, not only with .bytes: LMR carries
 * the capacity in a multiplier/exponent field and the partition count in
 * [8:7], CFG1 carries the per-partition width, and the two readings are
 * independent encodings of one fact. An override pair whose fields disagree
 * describes a layout no card can boot, so it is refused here rather than
 * logged and written.
 */
static bool pair_consistent(struct device *dev, const struct cmp_geometry *geom)
{
	struct gu_memory_info info = { };
	u64 by_range, by_partitions;

	if (gu_memory_decode_range(geom->range, &info)) {
		dev_err(dev, "a100_unlock: cmp170hx: range=%#x does not decode\n",
			geom->range);
		return false;
	}
	by_range = info.physical_bytes;
	by_partitions = pair_bytes(geom);
	if (!by_partitions || by_range != by_partitions ||
	    by_range != geom->bytes) {
		dev_err(dev, "a100_unlock: cmp170hx: %s is internally inconsistent: cfg1=%#x range=%#x decodes %llu MiB but the partition fields (%u x %llu MiB) say %llu MiB\n",
			geom->name, geom->fbpa_cfg1, geom->range,
			(unsigned long long)(by_range >> 20), geom->partitions,
			geom->part_bits >= 20 ?
				1ull << (geom->part_bits - 20) : 0ull,
			(unsigned long long)(by_partitions >> 20));
		return false;
	}
	return true;
}

const struct cmp_geometry *cmp170hx_select(struct device *dev, u16 device,
					   const struct cmp_probe *probe,
					   const char *policy, u32 cfg1,
					   u32 range,
					   struct cmp_geometry *scratch,
					   const char **reason)
{
	const struct cmp_geometry *geom;
	struct gu_memory_info info = { };
	const char *name = NULL;
	bool asked;

	*reason = "not decided";
	if (!probe || !scratch)
		return NULL;

	/*
	 * Refuse to write blind. Both words answer pre-driver, so a card that
	 * does not answer here is a card whose memory layout cannot be checked,
	 * and a wrong pair costs the framebuffer the board is using until
	 * the power is removed.
	 */
	if (!probe->readable) {
		dev_err(dev, "a100_unlock: cmp170hx: CFG1/LMR unreadable (cfg1=%#x range=%#x); refusing to write a geometry\n",
			probe->stock_cfg1, probe->stock_range);
		*reason = "card did not answer";
		return NULL;
	}

	if (policy && !strcasecmp(policy, "off")) {
		dev_warn(dev, "a100_unlock: cmp170hx: writes disabled; the card keeps its fused decode of %llu MiB\n",
			 (unsigned long long)(probe->stock_bytes >> 20));
		*reason = "cmp170hx_geometry=off";
		return NULL;
	}

	/*
	 * An operator-supplied pair wins and is labelled what it is. It still
	 * has to decode to something bigger than the card already sees: the
	 * register only ever grows the decode here, and a pair that would
	 * shrink it is a mistake about the card rather than a plan.
	 */
	if (cfg1 || range) {
		if (!range || gu_memory_decode_range(range, &info) ||
		    !info.physical_bytes) {
			dev_err(dev, "a100_unlock: cmp170hx: cmp170hx_range=%#x does not decode to a size\n",
				range);
			*reason = "override range does not decode";
			return NULL;
		}
		geom = by_name(bytes_name(info.physical_bytes));
		if (!cfg1)
			cfg1 = geom ? geom->fbpa_cfg1 : 0;
		if (!cfg1) {
			dev_err(dev, "a100_unlock: cmp170hx: cmp170hx_range=%#x decodes %llu MiB, a size no measured pair decodes: name the partition configuration with cmp170hx_cfg1= too\n",
				range, (unsigned long long)(info.physical_bytes >> 20));
			*reason = "override has no CFG1";
			return NULL;
		}
		*scratch = (struct cmp_geometry){
			.bytes = info.physical_bytes,
			.fbpa_cfg1 = cfg1,
			.range = range,
			.partitions = lmr_partitions(range),
			.part_bits = cfg1_part_bits(cfg1),
			.verified = false,
			.name = "override",
		};
		if (scratch->bytes <= probe->stock_bytes) {
			dev_err(dev, "a100_unlock: cmp170hx: the override decodes %llu MiB, at or below the %llu MiB the card already sees\n",
				(unsigned long long)(scratch->bytes >> 20),
				(unsigned long long)(probe->stock_bytes >> 20));
			*reason = "override does not grow the decode";
			return NULL;
		}
		dev_warn(dev, "a100_unlock: cmp170hx: UNVERIFIED operator pair cfg1=%#x range=%#x; not measured on a CMP 170HX\n",
			 cfg1, range);
		*reason = "operator override";
		if (!pair_consistent(dev, scratch)) {
			*reason = "override pair disagrees with itself";
			return NULL;
		}
		log_choice(dev, scratch, probe, *reason);
		return scratch;
	}

	asked = parse_policy(policy, &name);
	if (!asked) {
		geom = auto_pair(device, probe);
		if (!geom) {
			dev_err(dev, "a100_unlock: cmp170hx: %#x is not a CMP 170HX id this module knows (cfg1=%#x range=%#x); refusing to write\n",
				device, probe->stock_cfg1, probe->stock_range);
			*reason = "unknown device id";
			return NULL;
		}
		*reason = probe->burned ?
			"auto: 8 GiB SKU with a hidden FBP pair" :
			"auto: measured pair for this SKU and fused partition count";
	} else {
		geom = by_name(name);
		*reason = "requested by name";
		/*
		 * Asking for the wide layout on a card whose fuses still report
		 * eight partitions declares ten where the silicon says eight.
		 * cmpunlocker gates this behind its burn signal; here it stays
		 * possible, loudly, because that signal is itself a register
		 * read and a dark BAR0 must not veto an operator who measured
		 * the card somewhere else.
		 */
		if (geom->partitions > probe->partitions &&
		    probe->partitions <= CMP_BASE_PARTITIONS) {
			u64 gib = 1ull << (geom->part_bits - 20);

			dev_warn(dev, "a100_unlock: cmp170hx: %s declares %u partitions, the card's fuses report %u; the top %llu MiB may not be populated\n",
				 geom->name, geom->partitions, probe->partitions,
				 (unsigned long long)((geom->partitions -
						       probe->partitions) * gib));
		}
	}

	if (geom->bytes <= probe->stock_bytes) {
		dev_info(dev, "a100_unlock: cmp170hx: card already decodes %llu MiB, %s would not grow it; leaving the layout alone\n",
			 (unsigned long long)(probe->stock_bytes >> 20),
			 geom->name);
		*reason = "card already at or above the requested decode";
		return NULL;
	}
	/*
	 * A card whose per-partition size is wider than the requested layout is
	 * a card this file has no business opening: that nibble is the only
	 * thing separating 40g from 64g, so shrinking it while growing the
	 * decode means the fused state is not one anybody published a pair for.
	 */
	if (probe->part_bits && geom->part_bits < probe->part_bits) {
		dev_err(dev, "a100_unlock: cmp170hx: %s sets one partition to %llu MiB; the card reports %llu MiB\n",
			geom->name, 1ull << (geom->part_bits - 20),
			1ull << (probe->part_bits - 20));
		*reason = "requested layout is narrower per partition";
		return NULL;
	}
	if (!pair_consistent(dev, geom)) {
		*reason = "pair disagrees with itself";
		return NULL;
	}
	log_choice(dev, geom, probe, *reason);
	return geom;
}
