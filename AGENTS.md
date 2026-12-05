# AGENTS.md — deploying a100-unlock-lite

Audience: an AI agent, or an operator who wants the full decision tree. Human
overview: [`README.md`](README.md). CLI reference: [`docs/CONFIG.md`](docs/CONFIG.md).
Risk register: [`docs/RISKS.md`](docs/RISKS.md) — read it before you change
anything on a real machine.

This file tells you what to check, what to run, how to know it worked, and when
to stop. Follow it in order. Every step has a pass criterion; if a step does not
meet its criterion, stop there and report, do not "try the next step anyway".

## 0. Hard rules

These are not style preferences. Breaking one can leave a machine unbootable or
silently mislead the operator.

1. **Never write VBIOS, and never burn fuses.** Neither the module nor the agent
   does either. Everything the module writes is volatile — gone at power off,
   which is why a wrong value costs a reboot and not a card. On a CMP card that
   requested it, the writes cover: the framebuffer's geometry decode pair
   (`NV_PFB_FBPA_CFG1` and `NV_PFB_PRI_MMU_LOCAL_MEMORY_RANGE`); the XP3G/XVE
   strap and decoder mirrors behind `stage=link` and `stage=bar1`; the link
   control registers of **the upstream bridge**, a device this module does not
   own, which is why a retrain is a blackout (rule 9, RISKS R21); and BAR1 itself,
   moved through the kernel's own resource path. Memory timings and training data
   are never written.
2. **Never touch InfoROM.** The ECC counters are invisible because this card's
   InfoROM has no A100 EEN object. Adding one would provide visibility only; it is
   out of scope, and it is a route to an unusable card.
3. **Never widen the target list to a device-id wildcard to "make it work".**
   `--targets detect` emits full BDFs on purpose: a `10de:20b5` wildcard would
   silently unlock a third card added later. If detection finds nothing, the
   problem is upstream of the target list.
4. **Use exactly one parameter channel.** Either the kernel command line
   (`a100-config`) or `/etc/modprobe.d/a100-unlock.conf`. If both carry
   parameters, which one wins depends on kernel parse order and comparison
   experiments become meaningless. `verify` and `doctor` warn about this.
5. **A cold boot means power off, not `reboot`.** The PLM overrides are only
   accepted while the card is still in its pre-nvidia cold-boot state. A warm
   reboot or a driver reload can keep the old state (RISKS R10).
6. **Do not claim driver-side success from module logs.** `unlocked` and matching
   readbacks prove the writes landed, not that an application sees FP64, P2P or
   ECC. See the verification matrix in §3.
7. **Never run `remove.sh` as a "reset" while relying on the machine staying
   usable.** It rewrites the bootloader. Back up first, and expect to cold boot.
8. **Report what was not verified.** This project's own docs distinguish
   "configured and read back" from "observed in an application"; keep that
   distinction in every report.
9. **A link retrain is a bus blackout, so do not widen the ladder's reach.**
   `pcie_gen=` walks Gen3 → E1 → Gen4 from the runtime layer, after the driver's
   own PCIe init, and the module refuses to walk a link the card does not own
   exclusively. Do not attach another device below the card's upstream port to
   "see whether it works", and do not add a second walk while a workload is on the
   card: what would then be measured is a stalled DMA on a device this module does
   not own, not a Gen4 failure (RISKS R21).

## 1. Preflight — all of these must pass before installing

Run as root (`sudo -n` is fine). Record the output; you will compare against it
later.

```sh
# 1. Card identity. One of 20b5 (A100 80GB PCIe, incl. a CMP reflashed with the
#    genuine A100 VBIOS), 20c2 or 2082 (the two CMP 170HX SKUs). Anything else
#    this module has no recipe for.
lspci -Dn | grep -i '10de:'

# 2. Secure Boot state.
mokutil --sb-state 2>/dev/null || dmesg | grep -i 'secure boot'

# 3. IOMMU grouping for the card.
for d in /sys/kernel/iommu_groups/*/devices/*; do echo "$d"; done 2>/dev/null | grep -i '41:00\|81:00'

# 4. Build tree for the running kernel.
ls -d "/lib/modules/$(uname -r)/build"

# 5. dkms. It lives in /sbin, which is NOT in a non-root PATH.
sudo -n command -v dkms

# 6. Any module already loaded.
lsmod | grep a100_unlock

# 7. Current command line — note whether a100_unlock.* is already there.
cat /proc/cmdline

# 8. Firmware, if a previous install put it there.
ls /usr/lib/firmware/a100-unlock/ 2>/dev/null
```

Decision points:

- **Card reports none of `10de:20b5`, `10de:20c2`, `10de:2082`** → stop. The
  module refuses cards it does not recognise (`no supported card`) and that is
  correct behaviour, not a bug to work around. The two CMP ids are supported and
  get the CMP recipe; they are not a failure to reach `20b5`.
- **Secure Boot enabled and the module unsigned** → stop and ask. Signing is the
  operator's call.
- **Card sits in an IOMMU group and `iommu=pt` is absent** → the DMA must bypass
  the IOMMU. Either the BIOS disables IOMMU (then nothing is needed) or the
  command line needs `iommu=pt`. The criterion is "DMA passes through", not "the
  flag is present" (RISKS R5). This is a bootloader change of its own, outside
  what `a100-config` manages — ask before making it.
- **`a100_unlock` already loaded** → do not reinstall over it blindly. Read
  `dmesg | grep a100_unlock` first and find out which version is running.

## 2. Deploy

```sh
cd <repo>                                  # root of this repository
./packaging/install.sh --dry-run           # read every line it prints
sudo ./packaging/install.sh                # then for real
```

The installer has seven steps. What each one must leave behind:

| Step | Leaves behind | Check |
|---|---|---|
| build + dkms | module in `/lib/modules/$(uname -r)/updates/dkms/` | `modinfo -p a100_unlock` lists 13 parameters |
| firmware | 4 binaries under `/usr/lib/firmware/a100-unlock/<ver>/` | `ls` shows them |
| modprobe drop-in | `softdep nvidia pre: a100_unlock`, no `options` line | `cat /etc/modprobe.d/a100-unlock.conf` |
| initramfs hook | `scripts/init-top/a100-unlock` | `lsinitramfs /boot/initrd.img-$(uname -r) \| grep a100` |
| CLI | `/usr/sbin/a100-config`, `/usr/share/a100-unlock/lib/`, `/etc/default/a100-unlock` | `sudo a100-config doctor` |
| initramfs rebuild | module inside the initramfs | `sudo lsinitramfs /boot/initrd.img-$(uname -r) \| grep a100_unlock.ko` |
| (prompt) | tells the operator the next step | — |

Then, still before touching the bootloader:

```sh
sudo a100-config doctor
```

`doctor` must pass. It checks the installed copies, the dkms tree, and whether
the running module accepts the parameter names. A failure here means the install
is inconsistent; fix it before writing the bootloader.

Now record the intent:

```sh
sudo a100-config set --preset unlocked --targets detect
```

`--targets detect` prints the BDFs it found. **Compare them to the `lspci`
output recorded in §1.** If they differ, stop: the next step would target the
wrong cards. Zero cards found is a refusal, not a silent no-op.

Then review and apply:

```sh
sudo a100-config apply --dry-run     # inspect the diff it prints
sudo a100-config apply               # no --yes on a terminal; read the diff first
```

What `apply` does, and what to confirm in its output:

1. Refuses any backend other than `/etc/default/grub` + `update-grub`. If it
   refuses, use the hand-edit route it prints (§7) and cold boot.
2. Prints the token diff. Only `a100_unlock.*` tokens are touched; every other
   parameter on `GRUB_CMDLINE_LINUX` is preserved byte for byte.
3. Backs up to `/var/backups/a100-unlock/grub.<UTC>`.
4. Writes via temp file + atomic `mv`, preserving mode and owner.
5. Regenerates, then reads the generated `grub.cfg` back. If the tokens are not
   there it restores the backup *and* regenerates again.

Do not proceed past a readback failure. Report it with the path of the backup.

Then **power cycle** (not `reboot`), and verify:

```sh
sudo a100-config verify
```

`verify` is the single self-check. A non-zero exit or any `✗` means the boot did
not do what was asked; see §4.

## 3. Verification matrix

Never report more than this table supports.

| Feature | Read | Pass | Does NOT prove |
|---|---|---|---|
| boot transaction | `dmesg \| grep a100_unlock` | `unlocked` once per card, timestamped before nvidia's first log line | that any feature works in an application |
| transaction steps | `dmesg \| grep pass=` | `pass=66/66` when `sm_reconfig=1`, `pass=61/61` when `0`; **72/67 on a CMP that was given a geometry pair** (see §6) | — |
| FP64 / SM speed | `ss0`/`ss1` readback, or `nvidia-smi -q -d CLOCK` | `readout_1=0`; optionally a DGEMM A/B comparison | that a given framework uses FP64 |
| P2P | `nvidia-smi topo -m` | P2P path appears between the cards | that a transfer actually used it (bandwidth test needed) |
| PCIe link (CMP) | `dmesg \| grep stage=link`, then `link_gen=` in `/sys/kernel/a100_unlock/<bdf>/status` | `event=trained gen=N` for the asked generation, and `link_gen=N` afterwards | that a transfer ran at that rate — only a bandwidth test shows that. `link_walk=1` with a lower `link_gen=` means the walk ran and the link moved back |
| BAR1 (CMP) | `bar1_mib=` in the same status line, plus `stage=bar1 event=result` | `covers_fb=1` and `bar1_mib` at or above the framebuffer | that peer access or GPUDirect Storage reached through the window |
| memory geometry (CMP) | `dmesg \| grep stage=cmp-geometry` | the `name=` pair this card was given, chosen from its own two layout words | that the driver reports the larger capacity: RM reports what the VBIOS and InfoROM say |
| ECC | `nvidia-smi -q \| grep -i ecc` | **will say `N/A`. This is expected, not a failure.** | anything, on this card — see below |
| memory clock | `cat /sys/kernel/a100_unlock/<bdf>/mclk_mhz` | matches the NDIV you set (`freq = 27 × NDIV`) | `nvidia-smi` will still say 1512; that field is a fixed RM report |
| idle downclock | `mclk_mhz` after 30 s idle | drops to the idle NDIV | that it saves power — A100 HBM does not drop voltage |

ECC is the one that trips people up. `nvidia-smi` reports `N/A` for ECC on this
card because the driver's `GPU_QUERY_ECC_STATUS` returns `NOT_SUPPORTED` for
GA100: the InfoROM has no EEN object. The module's own readback shows
`hbm_ecc=1`, `ltc=1`, `dram=1`, `sideband=1` and a completed 80 GiB scrub. Keep
`ecc=2`; protection runs whether or not the counters are visible, and marginal
cells above roughly 93 °C produce silent DEDs with no Xid.

The three CMP rows need the extra care rule 8 asks for. All of them report a
register read back: say "LnkSta says Gen4 and BAR1 is 32 GiB", not "the card runs
at Gen4 with peer access". Reading them:

- **Link.** `ladder-start` carries `card_fuses=` and `port_fuses=`, read from each
  end's `LnkCap2` speed vector; the traditional `LnkCap:` field of a CMP still says
  `5GT/s` and is not the fuse reading. `was=` on a `baseline-*` line is the rate the
  firmware handed the link over at, `found=` on `fallback` the rate the walk started
  from, `peak_gen=` the highest rate seen during it — read those three before
  attributing a slow card to the slot, because a walk that does not deliver can stop
  the link one generation below where it found it. A refusal is only meaningful when
  both ends still hold the ask, so every refusal line carries `lnkctl2=` and
  `port_lnkctl2=`, and the ladder waits out a training already in progress and checks
  the ask before setting `Retrain Link` (`event=ask-refused`). Note that
  `pcie_bwctrl`, when it is bound to the port, also writes that port's target speed.
- **Whether the ladder ran at all** is what the three sysfs fields separate:
  `link_ask=` whether a generation was requested, `link_walk=` whether the walk ran
  for this driver init, `link_gen=` the current state. `link_walk=1` with
  `link_gen=` below the ask means the walk ran and the link moved back.
- **BAR1.** `bar1_mib=` shows the window the kernel holds, whether or not this module
  resized it. On a machine whose firmware opened the window beforehand it shows a
  large window with no `stage=bar1 event=result` line behind it; that pair means the
  window came from the firmware. Keep `bar1=off` on such a machine.

One further reading requires care: the geometry row of `status` prints `—` once
the `stage=cmp-geometry` line has scrolled out of the ring buffer, even when the
write did happen. A dash means "no record", never "nothing written", which is why
`pcie_gen` and `bar1` also report through sysfs fields.

Two further BAR1 readings are ambiguous without a second field. `event=result`
carries `supported=`: a vector with no larger bit set is the card's own limit and
no configuration changes it, while a vector with larger bits set and a `size_mib`
that did not change means the resize was refused by the bridge — two different
conclusions that both appear as `covers_fb=0` without the vector. `supported=0` is
a third conclusion: the decoder writes did not land.

## 4. Troubleshooting

| Symptom | Likely cause | What to do |
|---|---|---|
| `verify`: module not loaded | not in initramfs, or dkms drift | `lsinitramfs /boot/initrd.img-$(uname -r) \| grep a100_unlock.ko`; if absent, rebuild initramfs |
| `verify`: no `unlocked` in dmesg | module loaded too late, or `targets` empty | check `cat /proc/cmdline`; check the module's log line for its target list |
| `verify`: `pass=N/M` with N<M | some optional writes were refused | read the `optional privileged write ... readable=0` lines that follow; a refusal is not fatal |
| `verify`: "the ladder was skipped" | the card does not own its upstream port: another device sits below it | not a failure and not fixable by configuration; a retrain drops every device on that link, so the module left the link alone (rule 9) |
| `verify`: "no rung above Gen2 held" | the port above the card caps the rate, or the card's speed fuses stop at Gen2 | read `port_fuses=genN` and `lnksta=`/`port_lnksta=` on that line: port 4 with card 2 is the card, port 2 is the slot or BIOS |
| `stage=link`: `port_fuses=gen0` | the port above the card has no PCIe capability to read, so the ladder has no partner ceiling to compare against | the walk did not start from a measured ceiling; check `lspci -vv` on the bridge (`DevCap`/`LnkCap2`) before attributing the limit to the card |
| `stage=link`: `event=config-space-lost` | the card stopped answering config reads mid-retrain — the link came down under the walk | no other field on that line is reliable; cold boot (power off) and re-read. Do not inspect the slot's fuses for an explanation |
| `verify`: `unclassified stage=link events` | the module printed an event name this CLI does not know: a newer module against an older CLI, or documentation behind the code | compare the name against `pcie.c`'s `stage=link` prints; the boot may be normal, the report is what is out of date |
| `status`: `link_gen=0` | config space never answered, which is what an unbound or D3 card looks like | the field is refreshed by the poll work while nvidia is bound; check `bound=` on the same line |
| `doctor`: `unknown parameter` in dmesg | module version older than the parameter names | compare `modinfo -p a100_unlock` with `/usr/src/a100-unlock-*/main.c` |
| `status`: `⚠ config changed, not applied` | `set` without `apply` | run `apply`, then cold boot |
| `status`: `⚠ applied, needs a reboot` | applied, boot did not see it | cold boot |
| `status`: runtime row differs from config | a runtime knob was written by hand | re-`set` it, or reset to default |
| `apply`: `not a terminal; pass --yes` | non-interactive shell | that guard is intentional; review the diff and pass `--yes` deliberately |
| `apply`: refuses backend | systemd-boot, `grub2-mkconfig`, no `/etc/default/grub` | hand-edit route (§7) |
| `update-grub: not found` but it exists | non-login `su` / limited PATH | the CLI falls back to `/usr/sbin/update-grub`, `/sbin/update-grub`; if you call it yourself, use `sudo` |
| `a100-config: command not found` | `/usr/sbin` not in PATH | `sudo a100-config ...` |
| `tee` to a cold-boot parameter: `Permission denied` | those ten are `0444` by design | use `a100-config set` + `apply` + cold boot; they are read once at module init |
| dkms says installed but no `.ko` | dkms record drifted from the filesystem | `dkms remove a100-unlock/<ver> --all`, reinstall (RISKS R16b) |

When you are stuck, `sudo a100-config doctor` answers most of "is this machine
in the state I think it is" in one command. `status` answers "does the config
match this boot, and what does the hardware say".

## 5. Rollback

Three levels, cheapest first.

1. **Disable, keep installed:** `sudo a100-config set --targets clear`, `apply`,
   cold boot. The module still loads but names no card and stays inert.
2. **Uninstall:** `sudo ./packaging/remove.sh`. Removes dkms module, firmware,
   drop-ins, CLI and config, strips `a100_unlock.*` from the bootloader and
   regenerates. `--keep-config` keeps `/etc/default/a100-unlock`. Cold boot
   afterwards so the register state goes away.
3. **Panic path:** cut power. Nothing persistent is written; VBIOS, fuses and
   memory geometry are untouched, so the card comes back in its unlocked state.

There is nothing to reflash. If someone suggests flashing a VBIOS to "undo" this
module, they are wrong and the action is out of scope.

## 6. Facts you will need

Thirteen module parameters. Ten are read once at module init (**read-only in
sysfs, `0444`**); three are read on every poll (`0644`).

| Parameter | Default | When | Notes |
|---|---|---|---|
| `targets=<BDF,...>` | empty | cold boot | empty = inert. Accepts full BDF or `vendor:device`; no `all` |
| `fma=0/1` | 1 | cold boot | FP64 + full SM speed |
| `sm_reconfig=0/1` | 1 | cold boot | the last 4 SM units — CUDA reports 122 SM with it on. The off/on comparison itself is not recorded here; failure of these optional writes is not a transaction failure |
| `ecc=0/1/2` | 1 | cold boot | `2` = force; can only override "board says no", not missing silicon prerequisites |
| `p2p=0/1` | 1 | cold boot | PCIe peer-to-peer |
| `cmp170hx_geometry=<v>` | `auto` | cold boot | CMP only: `auto`/`off`/`40`/`64`/`80`. `auto` picks the pair from the card's own CFG1/LMR and writes nothing if it has no measured pair for that card |
| `cmp170hx_cfg1=<hex>` | 0 | cold boot | CMP only: override `NV_PFB_FBPA_CFG1` instead of the measured pair. Expert: nothing validates it but the driver's own probe |
| `cmp170hx_range=<hex>` | 0 | cold boot | likewise `NV_PFB_PRI_MMU_LOCAL_MEMORY_RANGE` |
| `pcie_gen=0/2/3/4` | 0 | cold boot, walk at runtime | CMP only, and it only ever *narrows* what the recipe asks for. The token is read at init; the ladder runs later, from the runtime layer, once per driver init (rule 9, RISKS R21) |
| `bar1=0/1` | 0 | cold boot | CMP only: grow BAR1 to cover the framebuffer, through the kernel's resource path, in the boot transaction. Leave it off when the firmware already gives a big enough window (RISKS R21) |
| `a100_mclk_ndiv=0..80` | 0 | runtime | 0 = follow boot frequency; `freq = 27 × NDIV` MHz |
| `a100_hbm_idle_ms` | 0 | runtime | 0 = off; experimental, saves no power |
| `a100_hbm_idle_ndiv` | 20 | runtime | 20 = 540 MHz |

Transaction step count: the base is `roundup(keep, 5) + 11`. With `sm_reconfig=1`
and ECC on, `keep=54` → **66**. With `sm_reconfig=0`, `keep=46` → **61**. The delta
is 5, not 8: the ECC prefix rounds up to a 5-slot boundary. If the count is 61
when `sm_reconfig=1` was requested, the parameter did not reach the module.

A CMP that was given a geometry pair gets two more writes, appended on their own
Booter launch boundary (`gu_recipe_prepare()`), so the pair can never land half
written: `roundup(66, 5) + 2` → **72**, or **67** with `sm_reconfig=0`. Padding up
that boundary is counted, because `pass=N/M` counts Booter steps, not distinct
registers. Read `stage=cmp-geometry` for the pair itself and `stage=bar1` for a
BAR1 resize; neither is a `pass=` line.

Paths that matter:

```
/etc/default/grub                          the only bootloader file a100-config writes
/etc/default/a100-unlock                   config file; keys are A100_UNLOCK_*
/etc/modprobe.d/a100-unlock.conf           the OTHER channel — softdep only, no options
/etc/initramfs-tools/scripts/init-top/a100-unlock   loads the module before nvidia,
                                            and preloads a bridge-window shim
                                            (bare token a100_preload=<a,b>, RISKS
                                            R16c; a100-config does not manage it)
/sys/module/a100_unlock/parameters/        10 read-only (0444), 3 writable (0644)
/sys/kernel/a100_unlock/<bdf>/             per-card status, mclk_mhz, mclk_ndiv, probe
                                           status carries link_ask= link_walk=
                                           link_gen= bar1_mib= per card
/var/backups/a100-unlock/                  grub backups, named by UTC timestamp
/usr/lib/firmware/a100-unlock/<ver>/       the 4 firmware binaries
```

`stage=link` has two buckets, and confusing them misreads a boot. `baseline-trained`,
`baseline-refused`, `baseline-skipped` and `baseline-ignored` come from the **boot
transaction**: the CMP recipe carries a Gen2 baseline unconditionally, so a CMP
prints one on every boot, with or without `pcie_gen`, and it says nothing about
whether a ladder was asked for. Everything else — `ladder-start`, `phase-a`,
`phase-b`, `walk`, `trained`, `capped`, `settling`, `fallback`, `rung-refused`,
`rung-lost`, `nothing-above-gen2`, `config-space-lost`, `priv-refused`,
`ask-refused`, `no-bridge`, `fuse-capped`, `staying-at-gen2`, `already-there`,
`e1-off`, `ladder-skipped`, `ladder-done` — is the **runtime ladder**, which only
exists if the ask reached this boot.
`a100-config verify` reports the two separately for exactly this reason.

`a100-config` three layers: `set` writes the config file, `apply` writes the
bootloader, a cold boot makes the kernel see it. A command exiting 0 means only
its own layer succeeded.

## 7. Hand-edit route (when `apply` refuses)

For systemd-boot, `grub2-mkconfig` machines, or any setup `apply` does not
recognise. Add to `GRUB_CMDLINE_LINUX` (or the systemd-boot entry's options),
then regenerate, then **cold boot**:

```text
a100_unlock.targets=0000:41:00.0,0000:81:00.0 a100_unlock.fma=1 a100_unlock.sm_reconfig=1 a100_unlock.p2p=1 a100_unlock.ecc=2
```

One line, no backslashes. Use every card's BDF, comma-separated. On this route
you must remember `ecc=2` yourself — `1` will not open ECC on a converted card.

The alternative channel is `/etc/modprobe.d/a100-unlock.conf`:

```sh
options a100_unlock targets=0000:41:00.0 fma=1 p2p=1 ecc=2
```

That route requires rebuilding the initramfs (`update-initramfs -u -k all` or
`dracut -f`) because the initramfs carries a copy of this configuration. Pick one
channel, never both.

## 8. Working on the repository

The development machine may be macOS, or Windows, with no kernel tree. Three
checks cover most mistakes:

```sh
./scripts/build-in-docker.sh              # compiles the module in a container
./scripts/verify-in-wsl.sh                # the same ground on WSL, no Docker, no root
bash packaging/tests/test-a100-config.sh  # 24 cases, runs in a fake root
```

`build-in-docker.sh` removes `build/kmod/` first and runs `modinfo` against the
`.ko` produced by that build, exiting 3 if the artifact is missing and 4 if
`modinfo` fails, so a stale artifact cannot be reported as a success.

`verify-in-wsl.sh` covers the same checks on a machine with WSL and no Docker: the
CLI suite, `make check-kbuild`, a real `make module`, shellcheck over every shipped
shell file, and `modinfo -p` against that build's own artifact. It copies the tree
first and strips CRLF there, because a Windows checkout carries it. Two limitations
apply to any report from it: it compiles against whichever `linux-headers-*` it
finds (it prints the version), **which is not the target's kernel**, and a passing
run means the tree is consistent and compiles — it says nothing about hardware, so
§3 still has to run on the machine.

`test-a100-config.sh` drives the CLI through `A100_ROOT` and `A100_GRUB_CFG`
injection and never reads or writes a real `/etc`. That constraint applies to new
tests as well: a test that modifies the host is a liability. A test that supplies
`dmesg` input must carry the `pci_info()` prefix (`<driver> <BDF>: `), otherwise
per-card attribution is not covered.

**SIGPIPE under `set -o pipefail`.** Every script here runs with `pipefail`. Do not
write `some_command | grep -q pattern`: `grep -q` exits on the first match, the
producer receives SIGPIPE, the pipeline reports 141, and "present" is evaluated as
"absent". The observed failure was `verify` reporting a missing module on a machine
that had just booted with it. Capture first, then match in the shell:

```sh
out=$(cmd 2>/dev/null || true)
[[ $'\n'${out}$'\n' == *$'\n'"prefix"* ]]
```

The library provides `a100_output_has_line` for the prefix form. Small
`printf | grep` pipelines are unaffected (a single write below the pipe buffer) and
are marked where they appear.

Style: the CLI, library, installer, remover, tests and all documentation are
**English**. Chinese is only in `README_zh.md`, which mirrors `README.md`.

## 9. Documentation map

| File | Purpose |
|---|---|
| `README.md` / `README_zh.md` | human entry point: what it is, install, risk, uninstall |
| `AGENTS.md` | this file: checks, decision points, troubleshooting |
| `docs/CONFIG.md` | every CLI command, config keys, apply's safety mechanisms |
| `docs/VALIDATION.md` | staged acceptance tests, and the measurement records |
| `docs/RISKS.md` | risk register (R1–R21, plus the R16a/b/c sub-items); referenced from code comments |
| `docs/FEATURES.md` | per-feature register recipes and why |
| `docs/ARCHITECTURE.md` | two layers, transaction stages, runtime gating |
| `docs/BUILD-ON-TARGET.md` | building on the target, firmware extraction |
