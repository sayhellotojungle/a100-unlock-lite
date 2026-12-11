#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# One-shot installer for a100-unlock on the target Linux machine.
#
#   1. build kernel/a100_unlock against the running kernel
#   2. stage the source under /usr/src and install it through dkms
#   3. fetch and extract the GA100 firmware, install it under
#      /usr/lib/firmware/a100-unlock/<driver version>/
#   4. install the modprobe.d and initramfs-generator drop-ins and the licenses
#   5. install the a100-config management CLI and the shell library it shares
#   6. rebuild the initramfs of the running kernel
#   7. tell the user how to arm the unlock with the a100-config CLI
#
# It never touches the bootloader and never loads or unloads a driver: the last
# step is telling you what to change, so the card is only ever disturbed by a
# deliberate reboot. The bootloader edit belongs to the CLI step 5 installs, and
# runs only when you invoke a100-config yourself.
#
# Usage:
#   sudo ./packaging/install.sh [options]
#     --offline DIR     use DIR as the NVIDIA input cache, no downloads
#     --no-firmware     skip step 3 (firmware already installed by other means)
#     --skip-build      skip step 1 (dkms still builds the module)
#     --no-initramfs    skip step 6; rebuild the image yourself
#     --dry-run         print what would run, change nothing
#     -y, --yes         do not ask before installing
#     -h, --help        this text
#
# Requires root, a Linux kernel build tree for the running kernel, and dkms.
set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd -- "${SCRIPT_DIR}/.." && pwd)

VERSION=$(tr -d '[:space:]' < "${ROOT}/VERSION")
NV_VERSION=610.43.03			# keep in sync with firmware/*.py and the Makefile
PKG=a100-unlock
MODULE=a100_unlock
CLI=a100-config				# the management CLI install-config stages
FWDIR=/usr/lib/firmware/${PKG}/${NV_VERSION}
CACHE=${CACHE:-${HOME}/.cache/a100-unlock/inputs}
ASSETS=${ROOT}/build/firmware

OFFLINE=""
WITH_FIRMWARE=1
WITH_BUILD=1
WITH_INITRAMFS=1
DRY_RUN=0
ASSUME_YES=0

die()  { printf '%s: %s\n' "${PKG}/install" "$*" >&2; exit 1; }
step() { printf '\n\033[1;34m==> %s\033[0m\n' "$*"; }
warn() { printf '%s: warning: %s\n' "${PKG}/install" "$*" >&2; }

# run <cmd...>: the single place every change to the system goes through, so
# --dry-run can stop all of them at once.
run() {
	printf '    + %s\n' "$*"
	if [ "${DRY_RUN}" -eq 1 ]; then
		return 0
	fi
	"$@"
}

# need <message> <test...>: a hard precondition. In a real run a missing tool or
# file is fatal. Under --dry-run it is only reported, so the plan can still be
# printed on a machine that is not provisioned yet and without the artifacts the
# run would produce; the read-only test itself still executes.
need() {
	local msg=$1
	shift
	if "$@" >/dev/null 2>&1; then
		return 0
	fi
	if [ "${DRY_RUN}" -eq 1 ]; then
		warn "dry-run: ${msg} (a real install would stop here)"
		return 0
	fi
	die "${msg}"
}

# Prints the header comment above: line 3 through the last "#" before
# `set -euo pipefail` (line 31). Change the range together with that block.
usage() { sed -n '3,30p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; }

while [ $# -gt 0 ]; do
	case $1 in
	--offline)      [ $# -ge 2 ] || die "--offline needs a directory"; OFFLINE=$2; shift 2 ;;
	--no-firmware)  WITH_FIRMWARE=0; shift ;;
	--skip-build)   WITH_BUILD=0; shift ;;
	--no-initramfs) WITH_INITRAMFS=0; shift ;;
	--dry-run)      DRY_RUN=1; shift ;;
	-y|--yes)       ASSUME_YES=1; shift ;;
	-h|--help)      usage; exit 0 ;;
	*) die "unknown option: $1 (try --help)" ;;
	esac
done

cd "${ROOT}"

# ---------------------------------------------------------------- preconditions
[ "$(uname -s)" = Linux ] || die "this installer runs on the target Linux machine, not on $(uname -s)"
[ "$(id -u)" = 0 ] || die "run as root (sudo ./packaging/install.sh)"

# Through need(): a real install still stops on any of these, but --dry-run only
# reports them, so the plan can be previewed before the toolchain or the
# generated module sources are present.
need "make is required" command -v make
need "dkms is required; install it first (see docs/BUILD-ON-TARGET.md)" command -v dkms
need "no kernel build tree for $(uname -r); install the headers package for this kernel" test -d "/lib/modules/$(uname -r)/build"

if [ "${WITH_FIRMWARE}" -eq 1 ]; then
	need "python3 is required to extract the firmware (or use --no-firmware)" command -v python3
	need "the zstd binary is required to read the NVIDIA installer payload (or use --no-firmware)" command -v zstd
fi

need "kernel/${MODULE} has no sources yet; nothing to install" ls "${ROOT}/kernel/${MODULE}"/*.c

if ! modinfo nvidia >/dev/null 2>&1; then
	warn "no nvidia module found for this kernel: the unlock is applied before nvidia binds the card, so it is useless without nvidia-open installed"
fi

echo "${PKG} ${VERSION} firmware-source ${NV_VERSION} kernel $(uname -r)"
if [ "${ASSUME_YES}" -ne 1 ] && [ "${DRY_RUN}" -ne 1 ]; then
	printf 'Install %s %s into the running system? [y/N] ' "${PKG}" "${VERSION}"
	read -r answer
	case ${answer:-n} in [yY]*) ;; *) die "aborted" ;; esac
fi

# ------------------------------------------------------------------- 1. compile
if [ "${WITH_BUILD}" -eq 1 ]; then
	step "Building ${MODULE} for $(uname -r)"
	# Through run(), so --dry-run neither invokes make here (it does not need the
	# toolchain just to print the plan) nor reports a spurious Kbuild mismatch.
	run make check-kbuild || warn "the Kbuild object list disagrees with kernel/${MODULE}/*.c"
	run make module
else
	step "Skipping the direct build (--skip-build)"
fi

# ----------------------------------------------------------------- 2. dkms tree
step "Installing the dkms source tree to /usr/src/${PKG}-${VERSION}"
run make install-dkms
# A stale registration of the same version makes `dkms add` fail, so drop it
# first. Nothing is registered on a first install, and dkms exits non-zero for
# exactly that case, so the removal must not end the script under set -e.
run dkms remove "${PKG}/${VERSION}" --all || true
run dkms add "${PKG}/${VERSION}"
run dkms build -m "${PKG}" -v "${VERSION}" -k "$(uname -r)"
run dkms install -m "${PKG}" -v "${VERSION}" -k "$(uname -r)"

# `dkms install` exits 0 and copies nothing when it believes the module is
# already installed, and its record can outlive the file: a remove.sh run whose
# dkms state was not cleared, or a module deleted by hand, leaves dkms saying
# "already installed ... skip" over an empty /lib/modules. Measured on the
# reference machine: install.sh reported success, the unxz step below found no
# .ko.xz and skipped, depmod was happy, the initramfs rebuilt without the module
# and the machine booted looking normal with the unlock never running. The
# recorded state is not evidence that the artifact exists, so check the artifact.
#
# --force is what makes dkms write over its own record, so it is the retry, not
# the default: a normal install should never need it.
MODPATH="/lib/modules/$(uname -r)/updates/dkms"
module_installed() {
	[ -f "${MODPATH}/a100_unlock.ko.xz" ] || [ -f "${MODPATH}/a100_unlock.ko" ]
}
if ! module_installed && [ "${DRY_RUN}" -ne 1 ]; then
	warn "dkms install left no a100_unlock module in ${MODPATH}; retrying with --force"
	run dkms install --force -m "${PKG}" -v "${VERSION}" -k "$(uname -r)"
fi
if ! module_installed; then
	if [ "${DRY_RUN}" -eq 1 ]; then
		warn "dry run: ${MODPATH}/a100_unlock.ko(.xz) does not exist (expected, nothing was built)"
	else
		# Captured, not piped: under pipefail a `grep -q` that matches early
		# SIGPIPEs dkms and turns a present record into a failed pipeline.
		dkms_state=""
		if command -v dkms >/dev/null 2>&1; then
			dkms_state=$(dkms status -m "${PKG}" -v "${VERSION}" 2>/dev/null || true)
		fi
		case ${dkms_state} in
		*installed*)
			die "dkms says ${PKG}/${VERSION} is installed for $(uname -r) but no a100_unlock module is in ${MODPATH}; dkms' record has drifted from the filesystem, clear it with 'dkms remove ${PKG}/${VERSION} --all' and install again"
			;;
		esac
		die "no a100_unlock module in ${MODPATH} after installing ${PKG}/${VERSION} for $(uname -r)"
	fi
fi

# ------------------------------------------------------------------ 3. firmware
if [ "${WITH_FIRMWARE}" -eq 1 ]; then
	step "Fetching and extracting the GA100 firmware"
	if [ -n "${OFFLINE}" ]; then
		run python3 firmware/fetch_artifacts.py "${OFFLINE}" --offline
		run python3 firmware/extract.py --inputs "${OFFLINE}" --output "${ASSETS}"
	else
		run python3 firmware/fetch_artifacts.py "${CACHE}"
		run python3 firmware/extract.py --inputs "${CACHE}" --output "${ASSETS}"
	fi
	for blob in gsp_tu10x.bin gsp_boot_ga100.bin gsp_boot_desc_ga100.bin \
		booter_load_ga100.bin falcon_loader.bin; do
		# Under --dry-run the extractor above never ran, so the blobs are
		# legitimately absent; need() reports rather than aborts.
		need "firmware/${blob} was not produced" test -s "${ASSETS}/${blob}"
	done
	run make install-firmware ASSETS="${ASSETS}"
elif [ ! -d "${FWDIR}" ]; then
	warn "--no-firmware, but ${FWDIR} is not populated: the module will fail its request_firmware() calls"
fi

# ------------------------------------------------- 4. modprobe / initramfs glue
# `make install-initramfs` stages the five drop-ins in packaging/boot/ at the
# one destination each of them documents in its own header, and packaging/
# remove.sh deletes exactly that list:
#
#   boot/modprobe.conf            -> /etc/modprobe.d/a100-unlock.conf
#   boot/dracut.conf              -> /usr/lib/dracut/dracut.conf.d/a100-unlock.conf
#   boot/initramfs-tools.conf     -> /usr/share/initramfs-tools/modules.d/a100-unlock.conf
#   boot/initramfs-tools-init-top -> /usr/share/initramfs-tools/scripts/init-top/a100-unlock
#   boot/mkinitcpio.conf          -> /etc/mkinitcpio.conf.d/zz-a100-unlock.conf
#
# The modprobe drop-in ships with its `options a100_unlock targets=...` line
# COMMENTED OUT: an empty target list makes the module return from init before
# it enumerates PCI, requests firmware or touches a register, so installing the
# file changes no machine by itself. Arming is one deliberate edit by the
# operator. The targets parser takes two spellings per entry, comma separated:
# a `vendor:device` pair (10de:20b5) or a full PCI BDF as `lspci -D` prints it
# (0000:01:00.0). A BDF names exactly one slot and is the form to prefer; a
# device id names every card with that ID and the module warns when it matched
# more than one. There is no `all` keyword -- it is refused.
step "Installing the modprobe.d and initramfs drop-ins"
run make install-initramfs
run make install-licenses

# modprobe.d/softdep only matters once the module is visible to modprobe.
#
# dkms installs through `make modules_install`, which honours the kernel's
# CONFIG_MODULE_COMPRESS_XZ and writes a100_unlock.ko.xz. A kernel that
# advertises CONFIG_MODULE_DECOMPRESS=y can still refuse that file at load time
# - measured on Debian 6.12.118+deb13-amd64: `insmod a100_unlock.ko.xz` fails
# with "Invalid parameters" and leaves no dmesg record at all, so init-top's
# silent `modprobe -q` dropped the module and the boot transaction never ran,
# while the same bytes decompressed load fine. Store it uncompressed: the
# smaller file offers no benefit here and risks a silent, hard-to-diagnose failure.
# MODPATH is set above, together with the existence check that stops this step
# from being the silent no-op it once was.
if [ "${DRY_RUN}" -eq 1 ]; then
	printf '    + unxz -f %s/a100_unlock.ko.xz (if present)\n' "${MODPATH}"
elif [ -f "${MODPATH}/a100_unlock.ko.xz" ]; then
	run unxz -f "${MODPATH}/a100_unlock.ko.xz"
fi

run depmod -a "$(uname -r)"

# -------------------------------------------------------- 5. management CLI
# The operator-facing knob: a100-config writes the kernel command line for the
# GRUB backend it can confirm and refuses everywhere else, so it is the tool the
# next steps point at. It is a plain file copy that nothing in the initramfs
# reads, which is why it is staged here with the other files rather than after
# the image rebuild.
step "Installing the ${CLI} management CLI"
# Both halves ship together: the CLI sources the library at
# /usr/share/${PKG}/lib/, so a tree missing either one cannot produce a working
# CLI. need() rather than a bare test, so --dry-run still prints the plan on a
# tree that has not got them yet.
need "packaging/${CLI} is missing from this tree" test -f packaging/${CLI}
need "packaging/lib/a100-common.sh is missing from this tree" test -f packaging/lib/a100-common.sh
run make install-config

# ------------------------------------------------------------ 6. initramfs work
# rebuild_initramfs reports how it went instead of swallowing the result, so a
# failed rebuild can no longer masquerade as a clean install:
#   0  the image was rebuilt (or, under --dry-run, would have been)
#   1  a rebuild tool was present but its command failed
#   2  no supported rebuild tool exists on this machine
# The caller turns a genuine failure (1) into a non-zero exit; the missing-tool
# case (2) was only ever a warning and stays one.
rebuild_initramfs() {
	local k
	k=$(uname -r)
	if command -v dracut >/dev/null 2>&1; then
		step "Rebuilding the initramfs with dracut"
		if run dracut -f "/boot/initramfs-${k}.img" "${k}"; then
			return 0
		fi
		warn "dracut failed: ${MODULE} may be missing from the initramfs, so the unlock will not run before udev loads nvidia"
		return 1
	fi
	if command -v update-initramfs >/dev/null 2>&1; then
		step "Rebuilding the initramfs with initramfs-tools"
		if run update-initramfs -u -k "${k}"; then
			return 0
		fi
		warn "update-initramfs failed: ${MODULE} may be missing from the initramfs, so the unlock will not run before udev loads nvidia"
		return 1
	fi
	if command -v mkinitcpio >/dev/null 2>&1; then
		step "Rebuilding the initramfs with mkinitcpio"
		if [ -f /etc/mkinitcpio.d/linux.preset ]; then
			if run mkinitcpio -p linux; then
				return 0
			fi
			warn "mkinitcpio -p linux failed: ${MODULE} may be missing from the initramfs"
			return 1
		fi
		warn "no /etc/mkinitcpio.d/linux.preset; building a standalone image"
		if run mkinitcpio -g "/boot/initramfs-${k}.img"; then
			return 0
		fi
		warn "mkinitcpio failed to build a standalone image: ${MODULE} may be missing from the initramfs"
		return 1
	fi
	warn "no dracut, update-initramfs or mkinitcpio found: rebuild the initramfs by hand or the unlock will not run before udev loads nvidia"
	return 2
}

REBUILD_STATUS=0
if [ "${WITH_INITRAMFS}" -eq 1 ]; then
	rebuild_initramfs || REBUILD_STATUS=$?
fi

# ---------------------------------------------------------------- 7. next steps
step "Done. Two kernel command-line settings are still required"
cat <<EOF
   1. arm the unlock for your card
        a100_unlock.targets=10de:20b5
     the equivalent of gpu-unlock's gpu_unlock.targets=. Without it the module
     loads and stays idle. Add every card you want unlocked, comma separated.
     Each entry is either a vendor:device pair (10de:20b5) or a full PCI address
     as \`lspci -D\` prints it (0000:01:00.0): the module's targets parser takes
     both. The full address is the precise form -- one slot, not every card with
     that device id, which the module warns about when it matches more than one.
     There is no \`all\` keyword; it is refused. /etc/modprobe.d/${PKG}.conf was
     installed with its options line commented out, so the module stays inert
     until you either uncomment it there or pass this on the command line.
   2. make sure this card's DMA reaches the device untranslated
        iommu=pt
     That is the usual way, not the requirement itself: if the IOMMU is off in
     firmware and the card sits in no IOMMU group at all, no kernel argument is
     needed (measured on the reference machine). Check the fact, not the command
     line. If the kernel turns the IOMMU on by default, add intel_iommu=on on
     Intel hosts or amd_iommu=on on AMD hosts alongside iommu=pt.

   Set both with the CLI this installer just put in /usr/sbin/a100-config:

        sudo a100-config set --preset unlocked --targets detect
        sudo a100-config apply

   set records what you want armed, apply writes it into the bootloader and
   regenerates the boot configuration. apply only does that once it has
   confirmed the machine runs GRUB through /etc/default/grub and update-grub; on
   any other backend it refuses to touch the boot files and prints the recipe
   for that backend instead. So try the CLI first, and fall back to the edit
   below where it refuses -- on RHEL and Fedora (grub2-mkconfig), on Arch, and on
   any systemd-boot host it will refuse, because that is not a backend it owns:

     With GRUB, edit /etc/default/grub and append targets= to GRUB_CMDLINE_LINUX
     (add iommu=pt too only if your card's DMA is translated, per the check above),
     then run update-grub (Debian/Ubuntu) or grub2-mkconfig -o /boot/grub2/grub.cfg
     (Fedora/RHEL). With systemd-boot add them to the options line of the entry in
     /boot/loader/entries/.

   Neither this installer nor the CLI touches the bootloader on its own: apply
   runs only when you run it, so the machine is still inert until you do.

  Then reboot -- a full power cycle, not a driver reload: the PLM overrides are
  only accepted while the card is still in the pre-booter state nvidia leaves it
  in at cold boot.

  Check after boot:
       dmesg | grep ${MODULE}
       lsmod | grep ${MODULE}
       ls /usr/lib/firmware/${PKG}/${NV_VERSION}

  Roll back with:
       sudo ./packaging/remove.sh
EOF

# Exit non-zero when a rebuild tool ran but its command failed, so neither a
# caller nor the operator mistakes a half-built initramfs for a finished install.
# The summary above already printed, so what changed and what did not is visible.
if [ "${REBUILD_STATUS}" -eq 1 ]; then
	warn "the initramfs rebuild failed; rebuild it by hand before rebooting or the unlock will not arm"
	exit 1
fi
