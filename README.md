# a100-unlock-lite

A Linux kernel module for a **CMP 170HX that has already been flashed to A100**
(GA100, `10de:20b5`). It does not touch the NVIDIA driver. Before the driver
binds the card, it runs one register transaction that enables what the
conversion leaves disabled:

| Capability | Switch |
|---|---|
| FP64 and full SM speed | `fma` |
| 4 extra SM units | `sm_reconfig` |
| PCIe P2P | `p2p` |
| HBM ECC | `ecc` |
| Memory clock control | `a100_mclk_ndiv` + sysfs |
| HBM idle downclocking | `a100_hbm_idle_ms` / `a100_hbm_idle_ndiv` (off by default) |

FP64, P2P and ECC are written in one transaction at boot. The memory clock and
the idle governor are driven by the same module after the driver has bound.

Chinese: [`README_zh.md`](README_zh.md).

## Verification status

Measured on a converted CMP 170HX (A100 80GB PCIe), Debian 13, kernel 6.12.118,
driver 615.71.09. A second machine, running a CMP 170HX under its own identity
(`10de:20c2`) behind a PCIe switch next to two genuine A100s, confirmed the CMP
switches: a 64 GiB geometry pair the driver accepted, and `--pcie-gen 4` ending in
`event=trained gen=4` with `link_gen=4` (a register readback; no bandwidth
measurement was taken):

- The boot transaction succeeded and logged `unlocked`; the FP64, P2P and ECC
  configuration writes read back correctly.
- Memory clock went from 1512 MHz to **1728 MHz** (NDIV 64), PLL coefficient
  `0x00014001` confirmed by readback.
- CUDA reports **122 SM** with `sm_reconfig` on. This is above the 108 SM of the
  A100 80GB PCIe specification and below the 128 of a full GA100: a converted
  card's fuses define their own baseline, and this switch adds the last 4 units
  to it.
- **Driver-side behaviour is not verified** for FP64, P2P and ECC. Configured
  and read back is not the same as observed in an application — see
  [`docs/VALIDATION.md`](docs/VALIDATION.md) before relying on any of them.

Two readings are routinely misinterpreted:

- `nvidia-smi` does **not** show the overclocked memory clock. The A100 memory
  clock field is a fixed value reported by RM (always 1512). Read
  `/sys/kernel/a100_unlock/<bdf>/mclk_mhz` instead.
- `nvidia-smi` reports ECC as `N/A`, always. ECC is active (`hbm_ecc=1`, and a
  full 80 GiB scrub runs), but this card's InfoROM has no A100 EEN object, so the
  driver's ECC query returns `NOT_SUPPORTED`. Keep `ecc=2`: protection is active
  regardless of counter visibility.

## Card requirements

1. **One of the two identities the module knows.** `lspci -nd ::0302` must report
   `10de:20b5` (a card whose fuses were changed and a genuine A100 VBIOS —
   92.00.A0.00.03 — flashed), or one of the two CMP 170HX ids, `10de:20c2` /
   `10de:2082`. Any other identity: the module logs `no supported card` and does
   nothing. On a CMP, the memory layout, the link ladder and the BAR1 resize are
   separate, opt-in switches (`--cmp-geometry`, `--pcie-gen`, `--bar1`); on
   `10de:20b5` they are ignored, because a card that reports itself as an A100 has
   no unlisted FBP pair to select.
2. **Secure Boot disabled**, or the module signed by the operator.
3. **That card's DMA bypasses the IOMMU.** Often this means `iommu=pt` on the
   command line; if the BIOS has IOMMU disabled and the card is in no group,
   it is not needed. The test is "DMA passes through", not "the flag is
   present" — see [`docs/RISKS.md`](docs/RISKS.md) R5.
4. A build tree for the running kernel, plus `dkms`, on the target machine.

## Install

From the repository root, on the target machine:

```sh
./packaging/install.sh --dry-run    # print the planned actions, write nothing
sudo ./packaging/install.sh         # build, dkms, firmware, initramfs, CLI
```

The installer never touches the bootloader and never loads or unloads the
driver, so the card state is unchanged until a reboot.

## Enabling features

```sh
sudo a100-config set --preset unlocked --targets detect   # record what to enable
sudo a100-config apply                                    # prints a diff, then prompts
# full power cycle (not reboot), then:
sudo a100-config verify
```

Three layers, one function each: `set` writes the configuration file, `apply`
writes the bootloader, a cold boot makes the configuration active. A command
exiting 0 does not mean the card changed.

`--preset unlocked` is `fma=on sm_reconfig=on p2p=on ecc=2`. Memory clock and
idle downclocking are **not** included; they must be requested explicitly.

`apply` only writes the one backend it can revert — `/etc/default/grub` plus
`update-grub`. It backs up first, re-reads the generated config, and restores
the backup if the two disagree. On a systemd-boot or `grub2-mkconfig` machine it
refuses and prints the manual-edit route instead. Full command reference:
[`docs/CONFIG.md`](docs/CONFIG.md).

### `set` options

| Option | Values | What it sets |
|---|---|---|
| `--preset unlocked` | — | the four cold-boot switches at once: `fma=on sm_reconfig=on p2p=on ecc=force`. Excludes the memory clock, the idle governor and every CMP switch: those change what the card decodes and must be named explicitly |
| `--targets detect` | — | scan `lspci -Dn` for `10de:20b5` / `20c2` / `2082`, write the full BDFs |
| `--targets clear` | — | name no card; the module stays inactive even when loaded |
| `--target <bdf\|vendor:device>` | repeatable | name one card; each occurrence replaces the whole list |
| `--fma` | `on` `off` `default` | FP64 and full SM speed |
| `--sm-reconfig` | `on` `off` `default` | the 4 extra SM units |
| `--p2p` | `on` `off` `default` | PCIe peer-to-peer |
| `--ecc` | `off` `auto` `force` `default` | HBM ECC. `auto` = `ecc=1` (only if the board requests it), `force` = `ecc=2` — the value a converted card requires |
| `--mclk <MHz>` | `default` | memory clock; MHz is converted to NDIV (`27 × NDIV`) |
| `--hbm-idle <ms>` | `default` | idle time before downclocking, `0` = off |
| `--hbm-idle-ndiv <n>` | `default` | NDIV used while idle |
| `--cmp-geometry` | `auto` `off` `40` `64` `80` `default` | CMP only: which memory layout the card decodes. `auto` selects the pair from the card's own CFG1/LMR |
| `--cmp-cfg1` / `--cmp-range` | `<hex>` `default` | CMP only, expert: supply those two decode registers directly instead of the measured pair |
| `--pcie-gen` | `0` `2` `3` `4` `default` | CMP only: the generation the link ladder targets. `0` (default) leaves the link where the boot transaction trained it |
| `--bar1` | `on` `off` `default` | CMP only: grow BAR1 to cover the framebuffer. Leave off when the firmware already provides a sufficient window |
| `--once` | — | with the three runtime options: write sysfs only, no persistence |
| `--dry-run` | — | print the planned action, write neither file nor sysfs |

A value of `default` deletes the key, which means "follow the module default".
The other commands are `status` (config / this boot / readback side by side),
`unset <KEY>...`, `verify` (post-boot check), `doctor` (installation diagnosis),
`help` and `version`.

Typical sequences:

```sh
# full unlock on both cards, no overclock
sudo a100-config set --preset unlocked --targets detect
sudo a100-config apply          # then power-cycle, then verify

# try 1728 MHz for this boot only, keep nothing
sudo a100-config set --mclk 1728 --once
cat /sys/kernel/a100_unlock/0000:41:00.0/mclk_mhz

# stop unlocking, keep everything installed
sudo a100-config set --targets clear && sudo a100-config apply
```

No feature is active by default: with an empty `targets` the module returns
before reading PCI configuration space, so an installed module does nothing
until a card is named.

## Risks in brief

- Do not run work on this machine that cannot be lost. **Power-cycling
  the card returns it to the unlocked state** — this module never writes VBIOS,
  fuses or memory geometry — but a wrong memory clock or an ECC event can corrupt
  the job and the filesystem above it first, and that part does not come back.
- Physical power control is required. If the card is left in a bad state,
  `reboot` is not enough.
- The worst case is not a missing feature but a memory controller that can only
  be reset by removing power.

Read [`docs/RISKS.md`](docs/RISKS.md) before you start. Work through
[`docs/VALIDATION.md`](docs/VALIDATION.md) stage by stage and stop at the first
stage that fails.

## Uninstall

```sh
sudo ./packaging/remove.sh
```

Removes the dkms module, firmware, modprobe and initramfs drop-ins, the CLI and
its config, and strips every `a100_unlock.*` token from the bootloader before
regenerating it. `--keep-config` keeps the config file. **Cold boot afterwards**
so the register state is removed with the power.

To disable temporarily instead: `sudo a100-config set --targets clear`, then
`apply`, then cold boot.

## Out of scope

Writes no fuses and no InfoROM; does not load, unload or patch the NVIDIA
driver; does not replace user-space components. The only bootloader write is the
one triggered by `a100-config apply`.

The memory and link behaviour is opt-in and off by default. Nothing changes what
a card decodes until it is named: `--cmp-geometry` (a CMP's memory layout),
`--pcie-gen` (the link ladder: it re-applies the recipe's PHY strap table, replays
the equalisation block, then walks Gen3 and Gen4 from the runtime layer, after the
driver's own PCIe init) and `--bar1` (resizing BAR1 through the kernel's resource
path) are all inactive on a card that reports itself as an A100, and all three are
volatile — a power cycle returns the card to the state described by its VBIOS and
firmware. The ladder and the geometry pair have both been observed on hardware:
`event=trained gen=4` with `link_gen=4`, and a 64 GiB pair that the driver accepted.
Those are register readbacks; only a bandwidth measurement shows traffic running at
that rate. The BAR1 resize has never executed on a real machine, so where the
platform already provides a sufficient BAR1 window, keep `bar1=off`
([docs/RISKS.md R21](docs/RISKS.md)).

## Relation to other projects

Unlocking a 170HX is a longer procedure than this module implements: dump the
card, derive a per-card plan, open the fuse gate, verify the plan with volatile
writes, and only then decide whether to burn anything. **This module implements
the branch that burns nothing** — it replays the volatile overlay at every boot,
the reversible stopping point named explicitly by the community guide.

None of the following is required to use this module, and none of it is
affiliated with it.

| Project | Description |
|---|---|
| [Allspark: CMP 170HX to A100 unlock guide](https://cmp.wiki/wiki/Allspark:_CMP_170HX_to_A100_unlock_guide) (cmp.wiki) | The community walkthrough of the whole chain — fuse dump, per-card plan, opening the gate, volatile test, burn, A100 VBIOS. The register-level claims this module implements at boot are argued there. |
| [nvflashk-linux](https://github.com/y0usaf/nvflashk-linux) | An auditable patcher that makes a user-supplied Linux NVFlash accept a mismatched VBIOS: the step that first makes a 170HX report as an A100. |
| [cmp170hx-ffcalc](https://github.com/sayhellotojungle/cmp170hx-ffcalc) | Computes and cross-checks a card's FF unlock data, and reports what its fuses can still yield (VRAM / SMs / PCIe). It burns fuses — irreversible, and deliberately out of scope here. |
| [esp32-ga100vfi](https://github.com/sayhellotojungle/esp32-ga100vfi) | An ESP32-S3 voltage-glitch rig for opening that gate on a card that does not open by other means. Same result, hardware route, fuses burned. |
| [gpu-unlock](https://github.com/Zagitta/gpu-unlock) | Zagitta's module for GeForce 20/30/40 tensor throughput. This repository is derived from its 3.0.0-beta and shares the V67/PLM plus pre-driver-timing approach. |

## Further documentation

- [`AGENTS.md`](AGENTS.md) — deployment guide written for an AI agent: checks, decision points, troubleshooting
- [`docs/CONFIG.md`](docs/CONFIG.md) — every `a100-config` command, the config format, apply's safety mechanisms
- [`docs/FEATURES.md`](docs/FEATURES.md) — which registers each feature writes, and why
- [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) — the two layers, transaction stages, runtime gating
- [`docs/RISKS.md`](docs/RISKS.md) — risk register, read before you start
- [`docs/BUILD-ON-TARGET.md`](docs/BUILD-ON-TARGET.md) — building, firmware extraction, target-machine details
- [`firmware/NOTICE.md`](firmware/NOTICE.md) — where the firmware comes from, and its licence

Development happens on macOS or Windows, without a kernel tree. Build checks run
in a container, or in WSL without one:

```sh
./scripts/build-in-docker.sh          # removes build/kmod/, fails if the .ko is missing
./scripts/verify-in-wsl.sh            # same checks under WSL: no Docker, no root
bash packaging/tests/test-a100-config.sh   # runs inside a fake root; never touches /etc
```

## Licence

GPL-2.0-only. Derived from gpu-unlock 3.0.0-beta, carrying cmpunlocker's PLM
tables and Petri Krohn's Booter gadget chain. The NVIDIA firmware binaries are
not part of this repository; `packaging/install.sh` extracts them from an NVIDIA
release under NVIDIA's own terms. See [`licenses/`](licenses/) and
[`firmware/NOTICE.md`](firmware/NOTICE.md).
