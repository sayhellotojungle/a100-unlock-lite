// SPDX-License-Identifier: GPL-2.0-only
/*
 * GA100 recipes: the A100 80GB PCIe (devId 0x20B5) and the CMP 170HX
 * (devId 0x20C2, and the 10-partition 0x2082 that ships with nothing to open).
 *
 * Derived from gpu-unlock 3.0.0-beta (GPL-2.0-only, Zagitta / ExplorerXie),
 * whose GA100 path was validated on 0x20B5 for the PLM opening. Register and
 * gadget sequences originate from cmpunlocker commit 2d10f891 and Petri
 * Krohn's Booter gadget chain; Falcon and WPR metadata layouts follow
 * NVIDIA's open-gpu-kernel-modules (MIT). See NOTICE.
 */
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "cmp170hx.h"
#include "recipes.h"
#include "registers.h"

/* GA100 six-write chain. The first two writes use the re-entrant 0x10b9
 * engine and the proven refire cleanup, which releases the SE mutex while the
 * booter's DIC entry is still live. The 0xccb return is then redirected to a
 * -0x1344 stack pivot (0x7934), a +0x38 pivot (0x717), and the 0x8fe reload
 * gadget, which seeds r3=0x6340 and the third write's parameters from a lower
 * frame at 0xED14. The last four writes land there and exit through 0x7f2f.
 * Slots 3 and 4 move to 0xE504/0xE508 and 0xE520/0xE524 so they do not overlap
 * the first pair's standard stack frames. The image is otherwise zero, so the
 * 0xF800 signature DMA overwrites the booter's per-boot TRNG guard at 0x6340
 * (image 0x5B40) and every saved canary copy with the same zero; the guard
 * checks then compare 0 == 0. On hardware 0x6340 is a random canary before
 * that DMA, not zero.
 *
 * The gadget offsets come from cmpunlocker 2d10f891 and the signed GA100 SEC2
 * Booter it targets; keep them byte-for-byte with that image. */
static const struct gu_payload_word ga100_words[] = {
	{ 0x1100, 0x00000007 },
	{ 0xe4bc, 0x00000717 },	/* -0x1344 pivot lands here; B pivot */
	{ 0xe4d0, 0x00006340 },	/* 0x717 r3 pop */
	{ 0xe4f4, 0x000008fe },	/* 0x717 ret -> 0x8fe reload */
	{ 0xe4fc, 0x00006340 },	/* reload r3 */
	{ 0xe514, 0x000010b9 },	/* reload ret -> write 3 */
	{ 0xe518, 0x00006340 },	/* write 3 frame r3 */
	{ 0xe52c, 0x000010b9 },	/* write 3 ret -> write 4 */
	{ 0xe530, 0x00006340 },	/* write 4 frame r3 */
	{ 0xe544, 0x000010b9 },	/* write 4 ret -> write 5 */
	{ 0xe548, 0x00006340 },	/* write 5 frame r3 */
	{ 0xe55c, 0x000010b9 },	/* write 5 ret -> write 6 */
	{ 0xe560, 0x00006340 },	/* write 6 frame r3 */
	{ 0xe574, 0x00007f2f },	/* write 6 exit */
	{ 0xf748, 0x00006340 },	/* write 1 frame r3 */
	{ 0xf75c, 0x000010b9 },	/* write 1 ret -> write 2 */
	{ 0xf760, 0x00006340 },	/* write 2 frame r3 */
	{ 0xf774, 0x000010b9 },	/* write 2 ret -> write 3 */
	{ 0xf778, 0x00006340 },	/* frame 3 r3 */
	{ 0xf78c, 0x0000815a },	/* refire cleanup entry */
	{ 0xf790, 0x00008e18 },	/* cleanup block address */
	{ 0xf794, 0x00000000 },
	{ 0xf798, 0x0000815a },
	{ 0xf79c, 0x00000000 },
	{ 0xf7a0, 0x00000000 },
	{ 0xf7a4, 0x00001fbd },
	{ 0xf7b0, 0x0000ffbc },
	{ 0xf7b8, 0x0000582d },
	{ 0xf7c4, 0x00000000 },
	{ 0xf7c8, 0x00000cbd },
	{ 0xf7d8, 0x00000003 },
	{ 0xf7e0, 0x00001fbd },
	{ 0xf7f4, 0x00000ccb },
	{ 0xf7f8, 0x00007934 },	/* cleanup return -> -0x1344 pivot */
};
static const struct gu_payload_slot ga100_slots[] = {
	{ 0xf750, 0xf754 },
	{ 0xf768, 0xf76c },
	{ 0xe504, 0xe508 },
	{ 0xe520, 0xe524 },
	{ 0xe538, 0xe53c },
	{ 0xe550, 0xe554 },
};
static const struct gu_payload ga100_payload = {
	.name = "ga100",
	.size = 0xf800,
	.slots = ga100_slots,
	.writes = sizeof(ga100_slots) / sizeof(ga100_slots[0]),
	.words = ga100_words,
	.word_count = sizeof(ga100_words) / sizeof(ga100_words[0]),
	.completion = GU_PAYLOAD_HALT_RESET_PLM,
};

/* Selectors are written at level 3; their default PLMs already admit SEC2.
 * Host access is read-only, so no FEAT permission opening is needed. Kept
 * exactly as gpu-unlock documents it: opening FEAT_PLM here would be wrong. */
static const struct gu_feature_layout ampere_features = {
	.plm = GU_FEAT_PLM_OFFSET,
	.ss0 = GU_FEAT_SS0_OFFSET, .ss1 = GU_FEAT_SS1_OFFSET,
	.readout = GU_FEAT_READOUT_1_OFFSET,
	.ecc = GU_FEAT_ECC_0_OFFSET, .ecc_readout = GU_FEAT_ECC_READOUT_OFFSET,
};

static const struct gu_reg_write ampere_selectors[] = {
	GU_WRITE(GU_FEAT_SS0_OFFSET, GU_SS0_UNLOCK),	/* FP64 and full-rate SS0 */
	GU_WRITE(GU_FEAT_SS1_OFFSET, GU_SS1_UNLOCK),	/* SS1 */
};

/* Shared Ampere workaround. Install match/data before arming trap 30; the
 * order is fixed and TRAP_ACTION must stay last. */
static const struct gu_reg_write p2p_privileged[] = {
	GU_WRITE(GU_P2P_PLM_OFFSET, 0xffffffff),
	GU_WRITE(GU_P2P_TRAP_PLM_OFFSET, 0xfffffb9f),
	GU_WRITE(GU_P2P_TRAP_MATCH_OFFSET, GU_P2P_SECURE_OFFSET),
	GU_WRITE(GU_P2P_TRAP_MASK_OFFSET, 0xfc000000),
	GU_WRITE(GU_P2P_TRAP_DATA1_OFFSET, 0),
	GU_WRITE(GU_P2P_TRAP_DATA2_OFFSET, 0),
	GU_WRITE(GU_P2P_TRAP_CFG_OFFSET, 0x3c060),
	GU_WRITE(GU_P2P_TRAP_ACTION_OFFSET, 0x11),
};

/* cmpunlocker 2d10f891, sec2-postbl-plm-ss-cfg.patch, plmTable, then the
 * PLMs pcie-gen2.patch and ecc-enable.patch open. Ordinary configuration
 * follows here. cmpunlocker carries on when the later PLMs do not read back,
 * so they are optional here. PCIe retraining and BAR1 resize have their own
 * sequences in gpu-unlock and are deliberately not part of this module.
 */
static const struct gu_reg_write ga100_privileged[] = {
	GU_WRITE(GU_FBPA_PLM_OFFSET, 0xffffffff),
	GU_WRITE(GU_WPR_PLM_OFFSET, 0xffffffff),
	GU_WRITE(GU_XVE_PLM_OFFSET, 0xffffffff),
	GU_WRITE(GU_XVE_B_PLM_OFFSET, 0xffffffff),
	GU_WRITE(GU_XVE_C_PLM_OFFSET, 0xffffffff),
	GU_WRITE(GU_FEAT2_PLM_OFFSET, 0xffffffff),
	GU_WRITE(GU_OPT_PLM_OFFSET, 0xffffffff),
	GU_WRITE(GU_RECONFIG_PLM_OFFSET, 0xffffffff),
	GU_WRITE(GU_PJTAG_PLM_OFFSET, 0xffffffff),
	GU_WRITE(GU_PJTAG_SEC_PLM_OFFSET, 0xffffffff),
	GU_OPTIONAL(GU_XP3G_PLM(0),          	0xffffffff),
	GU_OPTIONAL(GU_XP3G_PLM(1),          	0xffffffff),
	GU_OPTIONAL(GU_XP3G_PLM(2),          	0xffffffff),
	GU_OPTIONAL(GU_XP3G_PLM(3),          	0xffffffff),
	GU_OPTIONAL(GU_XVE_D_PLM(0),         	0xffffffff),
	GU_OPTIONAL(GU_XVE_D_PLM(1),         	0xffffffff),
	GU_OPTIONAL(GU_XVE_D_PLM(2),         	0xffffffff),
	GU_OPTIONAL(GU_OPT_BLOCK_PLM(0xd0),  	0xffffffff),
	GU_OPTIONAL(GU_OPT_BLOCK_PLM(0xd4),  	0xffffffff),
	GU_OPTIONAL(GU_OPT_BLOCK_PLM(0xdc),  	0xffffffff),
	GU_OPTIONAL(GU_OPT_BLOCK_PLM(0xe0),  	0xffffffff),
	GU_OPTIONAL(GU_OPT_BLOCK_PLM(0xe4),  	0xffffffff),
	GU_OPTIONAL(GU_OPT_BLOCK_PLM(0xe8),  	0xffffffff),
	GU_OPTIONAL(GU_OPT_BLOCK_PLM(0xec),  	0xffffffff),
	GU_OPTIONAL(GU_OPT_BLOCK_PLM(0xf0),  	0xffffffff),
	GU_OPTIONAL(GU_OPT_BLOCK_PLM(0xf4),  	0xffffffff),
	GU_OPTIONAL(GU_FEAT_ECC_PLM_OFFSET,  	0xffffffff),
	GU_OPTIONAL(GU_MMU_LOCK_CFG_PLM_OFFSET,	0xffffffff),
	GU_OPTIONAL(GU_WPR_PLM_C0_OFFSET,    	0xffffffff),
	GU_OPTIONAL(GU_WPR_PLM_D0_OFFSET,    	0xffffffff),
	GU_WRITE(GU_FBPA_CONFIG_PLM_OFFSET, 0xffffffff),
	GU_WRITE(GU_FBPA_HBMPLL_PLM_OFFSET, 0xffffffff),
	/* FBPA PLL1/PLL2 permissions, so the runtime layer can reach the HBM
	 * clock NDIV registers after the handover. Not in gpu-unlock's GA100
	 * table, which has no runtime clock work: optional, because a part that
	 * has them fused off must not fail the transaction. */
	GU_OPTIONAL(GU_FBPA_PLL1_PLM_OFFSET, 0xffffffff),
	GU_OPTIONAL(GU_FBPA_PLL2_PLM_OFFSET, 0xffffffff),
	/* SM-RECONFIG, cmpunlocker sec2-postbl-plm-ss-cfg.patch. Idempotent and
	 * harmless: kept so the card is left in the state cmpunlocker produces. */
	GU_OPTIONAL(GU_SM_RECONFIG_OVR(0), 0x000000ff),
	GU_OPTIONAL(GU_SM_RECONFIG_OVR(1), 0x000000ff),
	GU_OPTIONAL(GU_SM_RECONFIG_OVR(2), 0x000000ff),
	GU_OPTIONAL(GU_SM_RECONFIG_OVR(3), 0x000000ff),
	GU_OPTIONAL(GU_SM_RECONFIG_OVR(4), 0x000000ff),
	GU_OPTIONAL(GU_SM_RECONFIG_OVR(5), 0x000000ff),
	GU_OPTIONAL(GU_SM_RECONFIG_OVR(6), 0x000000ff),
	GU_OPTIONAL(GU_SM_RECONFIG_OVR(7), 0x000000ff),
	/* WPR1 must stay down for every following Booter launch. */
	GU_WRITE(GU_WPR1_ADDR_HI_OFFSET, 0),
	GU_WRITE(GU_WPR1_ADDR_LO_OFFSET, 0x1ffffe00),
};

/* Fused defaults leave ECC disabled; only override them when EEN requests it.
 * MASTER_EN is read-only; change only SIDEBAND_EN in FBPA_ECC_CONTROL.
 * The three feature overrides and sideband setting must share a launch:
 * restarting Booter between them fails its WPR range validation. That is what
 * the batch alignment in gu_recipe_prepare() guarantees: the first five
 * entries always land in one Booter invocation. */
static const struct gu_reg_write ga100_ecc_enable[] = {
	GU_WRITE_MASK(GU_FEAT_ECC_0_OFFSET, 0x999999, 0, 0x111111),
	GU_WRITE_MASK(GU_FEAT_ECC_1_OFFSET, 0x3ffebf, 0, 0x155415),
	GU_WRITE_MASK(GU_FEAT_ECC_2_OFFSET,      0xf, 0, 0x5),
	GU_WRITE_MASK(GU_FBPA_ECC_CONTROL_OFFSET, 0x40, ~0x40u, 0x40),
	GU_WRITE_MASK(GU_FBPA_HBM_CFG0_OFFSET,   0x200, ~0x200u, 0x200),
	GU_WRITE_MASK(GU_DRAM_MODE_4_OFFSET,       0x3, ~0x3u, 0x3),
	GU_WRITE_MASK(GU_FB_L2_ECC_CONFIG_OFFSET,  0x1, ~0x1u, 0x1),
	GU_WRITE_MASK(GU_L2_DATA_CONFIG_OFFSET,    0x1, ~0x1u, 0x1),
	GU_WRITE_MASK(GU_L2_INPUT_QUEUE_CONFIG_OFFSET, 0x1, ~0x1u, 0x1),
	/* Post-ECO GA100 repurposes SM_TTU as the poison-disable signal.
	 * Select its feature override and clear the inverted disable bit.
	 * The old GLOBAL_POISON_DIS fuse is ineffective on these revisions. */
	GU_WRITE_MASK(GU_FEAT_POISON_CONTROL_OFFSET, 0x02000000, ~0x03000000u, 0x03000000),
	GU_WRITE(GU_NISO_SCRUB_PLM_OFFSET, 0xffffffff),
};

/* GA100 needs no permission-opening prepare block (the mode writes run at
 * level 3) and no ECC-specific host handover: the FBPA and scrubber PLMs stay
 * open for the runtime layer. */
static const struct gu_ecc_recipe ga100_ecc = {
	.carveout_reg = GU_INFOROM_CARVEOUT_OFFSET,
	.min_subrevision = 1, /* GA100 A01P: poison ECO */
	.enabled = GU_WRITE_TABLE(ga100_ecc_enable),
};

/* Close temporary host permissions after the last dependent host write.
 * All-ones PLMs legitimately look absent to the host, so locks are optional. */
#define GU_HOST_LOCK_OPEN(plm) GU_OPTIONAL_RMW(plm, 0, ~GU_PLM_HOST_WRITE)

/* Post-FLR values measured on CMP 170HX. WPR1 is restored by SEC2; WPR2
 * is disabled by the last payload slot. These ranges use separate gates.
 * The list deliberately omits 0x9a0168 (FBPA config/status PLM) and 0x9a3c7c
 * (HBMPLL PLM): the runtime layer writes the memory-clock and HBM-idle NDIV
 * through them after the handover, so both stay open to the host. */
static const struct gu_reg_write ga100_handover[] = {
	GU_OPTIONAL(GU_WPR_ADDR_HI_08_OFFSET,   0x00000000),
	GU_OPTIONAL(GU_WPR_ADDR_LO_04_OFFSET,   0x1ffff000),
	GU_OPTIONAL(GU_MMU_LOCK_ADDR_HI_OFFSET, 0x00000000),
	GU_OPTIONAL(GU_MMU_LOCK_ADDR_LO_OFFSET, 0x1ffffff0),
	GU_OPTIONAL(GU_WPR_CTL_0C_OFFSET,       0x00000028),
	GU_HOST_LOCK_OPEN(GU_FBPA_PLM_OFFSET),
	GU_HOST_LOCK_OPEN(GU_XVE_PLM_OFFSET),
	GU_HOST_LOCK_OPEN(GU_OPT_BLOCK_PLM(0xd0)),
	GU_HOST_LOCK_OPEN(GU_OPT_BLOCK_PLM(0xdc)),
	GU_HOST_LOCK_OPEN(GU_WPR_PLM_C0_OFFSET),
	GU_HOST_LOCK_OPEN(GU_WPR_PLM_D0_OFFSET),
	GU_HOST_LOCK_OPEN(GU_MMU_LOCK_CFG_PLM_OFFSET),
	GU_HOST_LOCK_OPEN(GU_WPR_PLM_OFFSET),
};

/* The CMP's handover is the A100's minus three locks, and those three are
 * exactly what its PCIe path needs afterwards.
 *
 * The Gen4 ladder and the BAR1 decoder write 0x8872c (XVE override, the Gen2
 * clamp), 0x880a8 (XVE link control 2), 0x88610 (XVE BAR1 CYA) and 0x8841c
 * (XVE REBAR) after the transaction, from the runtime layer on the ladder's
 * side and from the boot transaction's own tail on the BAR1 side. Closing the
 * XVE PLM and the two OPT block PLMs here - which is right for the A100, whose
 * recipe never returns to those blocks - would leave the CMP's link strapped to
 * whatever the booter left, silently: those four are optional writes, so a
 * locked register reads back as a refusal that is not reported.
 *
 * Everything else is identical, WPR and MMU-lock bookkeeping included. */
static const struct gu_reg_write ga100_cmp_handover[] = {
	GU_OPTIONAL(GU_WPR_ADDR_HI_08_OFFSET,   0x00000000),
	GU_OPTIONAL(GU_WPR_ADDR_LO_04_OFFSET,   0x1ffff000),
	GU_OPTIONAL(GU_MMU_LOCK_ADDR_HI_OFFSET, 0x00000000),
	GU_OPTIONAL(GU_MMU_LOCK_ADDR_LO_OFFSET, 0x1ffffff0),
	GU_OPTIONAL(GU_WPR_CTL_0C_OFFSET,       0x00000028),
	GU_HOST_LOCK_OPEN(GU_FBPA_PLM_OFFSET),
	GU_HOST_LOCK_OPEN(GU_WPR_PLM_C0_OFFSET),
	GU_HOST_LOCK_OPEN(GU_WPR_PLM_D0_OFFSET),
	GU_HOST_LOCK_OPEN(GU_MMU_LOCK_CFG_PLM_OFFSET),
	GU_HOST_LOCK_OPEN(GU_WPR_PLM_OFFSET),
};

static const struct gu_booter sec2_ga100 = {
	.file = GU_FW_BOOTER_GA100,
	.launch = GU_SEC2_DIRECT,
	.payload = &ga100_payload,
	.expect = {
		.image_size = 60160,
		.num_sigs = 1,
		.sig_bytes = 384,
		.os_data_off = 34560,
		.os_data_size = 25600,
		.app_code_size = 34304,
		.patch_loc = 35072,
		.ucode_id = 3,
	},
};

static const struct gu_fw_desc ga100_fw = {
	.gsp = GU_FW_GSP_GA100,
	.boot = GU_FW_BOOT_GA100,
	.desc = GU_FW_DESC_GA100,
	.signature_section = ".fwsignature_ga100",
	.boot_size = 4096,
};

/* Per-GPC OPT_TPC_GPC disable and defective masks, read for the boot
 * snapshot. GA100 has eight GPCs with eight TPC bits each. */
static const u32 ga100_tpc_disable[] = {
	0x820760, 0x820764, 0x820768, 0x82076c, 0x820770, 0x820774, 0x820778, 0x82077c,
};
static const u32 ga100_tpc_defect[] = {
	0x8205c8, 0x820508, 0x82050c, 0x820514, 0x820564, 0x8205ac, 0x820b84, 0x820b80,
};
static const struct gu_fuse_layout ga100_fuse = {
	.base = 0x820000, .addr_bits = 9, .tpc_bits = 8, .gpcs = 8, .ampere = true,
	.tpc_disable = ga100_tpc_disable, .tpc_defect = ga100_tpc_defect,
};

/* The single A100 recipe of this module: A100 80GB PCIe.
 *  - selectors carry SS0/SS1 (FP64 and full rate);
 *  - privileged is the full GA100 PLM table plus WPR1 down and SM_RECONFIG;
 *  - p2p adds the mailbox permissions and trap 30, verified host side;
 *  - ecc is the 11-write enable block, gated by the module parameter and by
 *    the InfoROM EEN object plus the silicon subrevision;
 *  - pcie is all zero: this card is not retrained, its BARs are not resized,
 *    and it has no geometry to write. The board firmware's link and BAR
 *    assignment is left byte for byte as it was found, which is the contract
 *    the A100 side of a mixed machine is verified against.
 * gpu-unlock's separate "A100 80GB PCIe" HBM-access family is covered here,
 * because this table is a superset of it. */
static const struct gu_family ga100_a100 = {
	.ecc = &ga100_ecc,
	.name = "GA100 A100 80GB PCIe",
	.memory = GU_MEMORY_RANGE,
	.fuse = &ga100_fuse,
	.selectors = GU_WRITE_TABLE(ampere_selectors),
	.privileged = GU_WRITE_TABLE(ga100_privileged),
	.p2p = true,
	.handover = GU_WRITE_TABLE(ga100_handover),
	.fw = &ga100_fw,
	.booter = &sec2_ga100,
	.loader = NULL,
	.fwsec_version = 2,
	.frts = false,
	.pmu_riscv = false,
	.feat = &ampere_features,
	.scrub_via_dmactl = true,
	.sm_reconfig = true,
};

/* The CMP 170HX: the same GA100 die under a different SKU, so the Booter, the
 * payload, the PLM tables, the fuse layout and the ECC block are the A100's
 * verbatim. Four things make it its own family, and all four are what
 * cmpunlocker brings up that gpu-unlock does not:
 *
 *  - it has a memory geometry to open (family->geometry, filled per card by
 *    cmp170hx_select() once the card's own two layout words have been read);
 *  - its VBIOS suppresses the PHY-init block the Gen4 ladder needs, and pins
 *    the link at Gen2, so it gets the Gen2 strap shadows at boot and the ladder
 *    afterwards;
 *  - its BAR1 has to be grown by us to cover a framebuffer the board never
 *    advertised one for, which needs the XVE decoder writes;
 *  - its handover therefore leaves the XVE and OPT block PLMs open.
 *
 * The pcie members are the ask, not a promise: pcie_gen=0 and bar1=0 zero
 * link_speed and bar1, the card's own LNKCAP2 fuses cap the ladder, and a link
 * the card does not own exclusively is refused outright by link_guard() in pcie.c.
 * What they do not zero is relink and boot_gen: this recipe's Gen2 strap shadows
 * and the Gen2 retrain are bring-up, not part of the ask, so a CMP gets them on
 * every boot and prints a baseline-* line to say so. */
static const struct gu_family ga100_cmp = {
	.ecc = &ga100_ecc,
	.name = "GA100 CMP 170HX",
	.memory = GU_MEMORY_RANGE,
	.fuse = &ga100_fuse,
	.selectors = GU_WRITE_TABLE(ampere_selectors),
	.privileged = GU_WRITE_TABLE(ga100_privileged),
	.p2p = true,
	.handover = GU_WRITE_TABLE(ga100_cmp_handover),
	.pcie = {
		.relink = &gu_pcie_gen2_straps,
		.boot_gen = 2,
		.link_speed = 4,
		.walks = 3,	/* the reference retries the whole relink 3 times */
		.replay_e1 = true,
		.bar1 = &gu_pcie_bar1_decoder,
	},
	.fw = &ga100_fw,
	.booter = &sec2_ga100,
	.loader = NULL,
	.fwsec_version = 2,
	.frts = false,
	.pmu_riscv = false,
	.feat = &ampere_features,
	.scrub_via_dmactl = true,
	.sm_reconfig = true,
};

#define GA100_A100(id) { .device = (id), .chip = 0x170, .family = &ga100_a100 }
#define GA100_CMP(id) { .device = (id), .chip = 0x170, .family = &ga100_cmp }

static const struct gu_card cards[] = {
	/* A100 80GB PCIe. A CMP 170HX re-flashed with a genuine A100 VBIOS
	 * enumerates here, and gets the A100 treatment: no geometry write,
	 * because a card that reports itself as an A100 has no hidden FBP pair
	 * for us to go looking for. */
	GA100_A100(0x20b5),
	/* The two CMP 170HX SKUs, named by full device id and never by a
	 * wildcard: 0x20c2 is the 8 GiB-decoding part with a pair of FBP still
	 * fused off, 0x2082 the 10 GiB-decoding part that is already using all
	 * of what it has. Both share the family; which geometry pair, if any,
	 * each card gets is decided per card from its own CFG1 and LMR, and a
	 * card the table has no measured pair for is left alone rather than
	 * assumed (cmp170hx_select()). */
	GA100_CMP(0x20c2),
	GA100_CMP(0x2082),
};

const struct gu_card *gu_card_find(u16 device)
{
	size_t i;

	for (i = 0; i < sizeof(cards) / sizeof(cards[0]); i++)
		if (cards[i].device == device)
			return &cards[i];
	return NULL;
}

/* SM-RECONFIG is one contiguous register per GPC sitting inside the
 * privileged table, between the FBPA PLL permission windows and the WPR1
 * write. sm_reconfig=0 drops that group in place rather than pulling the
 * entries into a table of their own: their position in the sequence is the
 * reason they are there, and moving them past the WPR1 write would change an
 * order this project has no hardware evidence about. */
static bool gu_is_sm_reconfig(u32 addr)
{
	return addr >= GU_SM_RECONFIG_OVR(0) &&
	       addr < GU_SM_RECONFIG_OVR(GU_SM_RECONFIG_GPC_COUNT);
}

static bool gu_write_kept(const struct gu_family *family,
			  const struct gu_reg_write *write)
{
	return family->sm_reconfig || !gu_is_sm_reconfig(write->addr);
}

/* Flatten the recipe into the single sequence the Booter executor consumes.
 * The executor owns the payload's last slot for the WPR2 restore, so five of
 * the six slots carry configuration writes per launch. */
int gu_recipe_prepare(const struct gu_family *family, bool ecc_enabled,
		      struct gu_reg_write **writes, size_t *count,
		      size_t *ecc_start)
{
	const struct gu_ecc_recipe *ecc = family->ecc;
	const struct cmp_geometry *geom = family->geometry;
	const struct gu_write_table tables[] = {
		family->selectors,
		family->privileged,
		{ .entries = p2p_privileged,
		  .count = family->p2p ? ARRAY_SIZE(p2p_privileged) : 0 },
		ecc_enabled ? ecc->prepare : (struct gu_write_table) { },
	};
	struct gu_reg_write suffix[2] = { };
	struct gu_reg_write *prepared;
	size_t prefix = 0, enable_count, suffix_count = 0, total, used = 0, i;
	size_t slots = family->booter->payload->writes;

	*writes = NULL;
	*count = 0;
	*ecc_start = 0;
	if ((ecc_enabled && !ecc) || slots < 2 || slots > GU_PAYLOAD_MAX_WRITES)
		return -EINVAL;
	/* The executor owns the last slot for WPR2 restoration. */
	slots--;
	if (geom) {
		/* Mandatory writes, both read back in full: a geometry the card
		 * did not take is a card that cannot address its own framebuffer,
		 * and that is a failed transaction, not a feature to run without. */
		suffix[0] = (struct gu_reg_write)GU_WRITE(GU_FBPA_CFG1_OFFSET,
							 geom->fbpa_cfg1);
		suffix[1] = (struct gu_reg_write)GU_WRITE(GU_LOCAL_MEMORY_RANGE_OFFSET,
							 geom->range);
		suffix_count = ARRAY_SIZE(suffix);
	}
	for (i = 0; i < ARRAY_SIZE(tables); i++) {
		size_t j;

		for (j = 0; j < tables[i].count; j++)
			if (gu_write_kept(family, &tables[i].entries[j]))
				prefix++;
	}
	enable_count = ecc_enabled ? ecc->enabled.count : 0;
	/* Keep dependent ECC mode writes together on a fresh launch: the
	 * prefix is padded up to the launch boundary, so the whole ECC block
	 * starts at the first slot of its own Booter invocation. */
	if (enable_count)
		prefix = roundup(prefix, slots);
	total = prefix + enable_count;
	if (suffix_count)
		/* Same rule as the ECC block, for the same reason: CFG1 carries
		 * the width of a partition and LMR its count, so a decoder left
		 * with one new value and one old one describes a layout no
		 * silicon implements. Landing the pair at the end also puts it
		 * after the FBPA and WPR PLMs that admit those two registers were
		 * opened, which is why cmpunlocker writes them from inside the
		 * Booter sequence at all rather than from the host. */
		total = roundup(total, slots) + suffix_count;
	prepared = kcalloc(total, sizeof(*prepared), GFP_KERNEL);
	if (!prepared)
		return -ENOMEM;
	/* Copied entry by entry rather than per table, so a group the module
	 * parameters dropped is left out without disturbing the order of what
	 * remains. This runs once per boot transaction. */
	for (i = 0; i < ARRAY_SIZE(tables); i++) {
		size_t j;

		for (j = 0; j < tables[i].count; j++) {
			const struct gu_reg_write *write = &tables[i].entries[j];

			if (gu_write_kept(family, write))
				prepared[used++] = *write;
		}
	}
	while (used < prefix) {
		prepared[used] = prepared[used - 1];
		used++;
	}
	if (enable_count)
		memcpy(prepared + prefix, ecc->enabled.entries,
		       enable_count * sizeof(*prepared));
	used = prefix + enable_count;
	if (suffix_count) {
		/* Pad with the last real write: repeating one is idempotent, and
		 * repeating the geometry itself is what is left if there is
		 * nothing before it, which keeps the pair whole either way. */
		while (used < total - suffix_count) {
			prepared[used] = used ? prepared[used - 1] : suffix[0];
			used++;
		}
		memcpy(prepared + used, suffix, sizeof(suffix));
	}
	*writes = prepared;
	*count = total;
	/* The launches that touch this index or any later one may not be replayed
	 * on a mismatching readback: the ECC block changes what the memory
	 * decodes, and everything after it is the geometry pair. Reported as an
	 * index rather than as a length because the suffix that follows it is not
	 * part of the ECC block, and the executor would otherwise have to know
	 * whether one was appended. */
	*ecc_start = prefix;
	return 0;
}
