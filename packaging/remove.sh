#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Roll back what packaging/install.sh put on this machine.
#
#   1. drop the dkms registration and the staged source tree under /usr/src
#   2. remove the modprobe.d and initramfs-generator drop-ins
#   3. strip every a100_unlock.* parameter out of /etc/default/grub and
#      regenerate the boot configuration -- through the CLI's shared library,
#      so it runs while that library is still installed
#   4. remove the a100-config CLI, its shared library and
#      /etc/default/a100-unlock (unless --keep-config)
#   5. remove the firmware and the license directory (unless --keep-firmware)
#   6. run depmod again so the module index forgets a100_unlock
#   7. rebuild the initramfs images that still carry the module and its blobs
#
# The mirror image of install.sh, with one exception: it does write the boot
# configuration, but only to drop the parameters pointing at the module this
# script is deleting (step 3). Otherwise it never loads or unloads a driver and
# never deletes the NVIDIA input cache, so a reinstall costs no download.
#
# The unlock itself is not undone here. The register overrides live in an AON
# power island, so a warm reboot may keep them and a real rollback needs a cold
# power cycle (docs/RISKS.md R10).
#
# Usage:
#   sudo ./packaging/remove.sh [options]
#     --keep-firmware   leave /usr/lib/firmware/a100-unlock and the license
#                       directory alone (firmware installed by other means, or
#                       kept because a reinstall follows right away)
#     --keep-config     leave /etc/default/a100-unlock alone: the settings file
#                       the a100-config CLI writes, kept when a reinstall or a
#                       look at what was armed follows
#     --no-initramfs    skip step 7; rebuild the images yourself
#     --dry-run         print what would run, change nothing
#     -y, --yes         do not ask before removing
#     -h, --help        this text
#
# Requires root. Safe to run twice, and safe to run after parts of the
# installation were already removed by hand or by a package manager.
set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd -- "${SCRIPT_DIR}/.." && pwd)

NV_VERSION=610.43.03			# keep in sync with firmware/*.py and the Makefile
PKG=a100-unlock
MODULE=a100_unlock
FWROOT=/usr/lib/firmware/${PKG}
LICENSEDIR=/usr/share/licenses/${PKG}
CLI=a100-config				# the management CLI install.sh's install-config staged
SHAREDIR=/usr/share/${PKG}
A100_COMMON=${SHAREDIR}/lib/a100-common.sh
SYSCONFIG=/etc/default/${PKG}

KEEP_FIRMWARE=0
KEEP_CONFIG=0
WITH_INITRAMFS=1
DRY_RUN=0
ASSUME_YES=0

die()  { printf '%s: %s\n' "${PKG}/remove" "$*" >&2; exit 1; }
step() { printf '\n\033[1;34m==> %s\033[0m\n' "$*"; }
warn() { printf '%s: warning: %s\n' "${PKG}/remove" "$*" >&2; }

# run <cmd...>: the single place every change to the system goes through, so
# --dry-run can stop all of them at once. A command that is allowed to fail
# carries its own "|| true" and says why, exactly as in install.sh.
run() {
	printf '    + %s\n' "$*"
	if [ "${DRY_RUN}" -eq 1 ]; then
		return 0
	fi
	"$@"
}

# Prints the header comment above: line 3 through the last "#" before
# `set -euo pipefail`. Change the range together with that block.
usage() { sed -n '3,40p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; }

while [ $# -gt 0 ]; do
	case $1 in
	--keep-firmware) KEEP_FIRMWARE=1; shift ;;
	--keep-config)   KEEP_CONFIG=1; shift ;;
	--no-initramfs)  WITH_INITRAMFS=0; shift ;;
	--dry-run)       DRY_RUN=1; shift ;;
	-y|--yes)        ASSUME_YES=1; shift ;;
	-h|--help)       usage; exit 0 ;;
	*) die "unknown option: $1 (try --help)" ;;
	esac
done

# ---------------------------------------------------------------- preconditions
[ "$(uname -s)" = Linux ] || die "this remover runs on the target Linux machine, not on $(uname -s)"
[ "$(id -u)" = 0 ] || die "run as root (sudo ./packaging/remove.sh)"

# The version comes from the tree install.sh was run from. When that tree is
# gone, fall back to what is actually staged under /usr/src, so the rollback
# still works after the source directory was deleted.
VERSION=""
if [ -f "${ROOT}/VERSION" ]; then
	VERSION=$(tr -d '[:space:]' < "${ROOT}/VERSION")
else
	warn "${ROOT}/VERSION not found; looking for a staged ${PKG} tree instead"
fi
if [ -z "${VERSION}" ]; then
	# Only reached when the tree install.sh ran from is gone. Guess here is not
	# cheap: VERSION picks the ${DKMSDIR} the rm below deletes, and the
	# dkms.conf guard only proves a tree is ours, not that it is the version you
	# meant. So accept a single staged version, and stop instead of deleting an
	# arbitrary one when several are staged.
	shopt -s nullglob
	staged_versions=()
	for staged in /usr/src/"${PKG}"-*; do
		staged_versions+=( "${staged##*/"${PKG}"-}" )
	done
	shopt -u nullglob
	case ${#staged_versions[@]} in
	0) ;;
	1) VERSION=${staged_versions[0]} ;;
	*) die "several ${PKG} versions are staged under /usr/src (${staged_versions[*]}); run this from the source tree that names the one to remove" ;;
	esac
fi
[ -n "${VERSION}" ] || die "cannot tell which ${PKG} version is installed; run this from the source tree"
DKMSDIR=/usr/src/${PKG}-${VERSION}

# What `make install-initramfs` staged, plus the older name each drop-in used to
# have. The first of each pair is the name the target uses today, the second the
# name an earlier layout used; both go, so a rollback leaves nothing behind from
# either. The files `make install-config` staged are listed separately below, as
# CLI_FILES. Keep this list in step with the install-initramfs target.
DROPINS=(
	"/etc/modprobe.d/${PKG}.conf"
	"/usr/lib/modprobe.d/${PKG}.conf"
	"/usr/lib/dracut/dracut.conf.d/${PKG}.conf"
	"/usr/share/initramfs-tools/modules.d/${PKG}.conf"
	"/usr/share/initramfs-tools/scripts/init-top/${PKG}"
	"/usr/share/initramfs-tools/scripts/init-top/${MODULE}"
	"/etc/mkinitcpio.conf.d/zz-${PKG}.conf"
)

# What `make install-config` staged. These are listed apart from DROPINS because
# they go in their own step below, not in step 2: cleaning the kernel command
# line sources a100-common.sh out of ${SHAREDIR}/lib, so it has to happen first.
CLI_FILES=(
	"/usr/sbin/${CLI}"
	"${A100_COMMON}"
)

kept="removed"
[ "${KEEP_FIRMWARE}" -eq 1 ] && kept="kept (--keep-firmware)"
keptconfig="removed"
[ "${KEEP_CONFIG}" -eq 1 ] && keptconfig="kept (--keep-config)"
echo "${PKG} ${VERSION} firmware-source ${NV_VERSION} kernel $(uname -r)"
echo "  dkms tree    ${DKMSDIR}"
echo "  drop-ins     ${#DROPINS[@]} boot files"
echo "  cli          /usr/sbin/${CLI} and ${SHAREDIR}/lib"
echo "  config       ${SYSCONFIG}               -> ${keptconfig}"
echo "  firmware     ${FWROOT}/${NV_VERSION}  -> ${kept}"
echo "  licenses     ${LICENSEDIR}            -> ${kept}"
# Captured, not piped: `grep -q` exits early, lsmod takes SIGPIPE, and under
# pipefail the pipeline then reads as "not loaded" on a machine where it is.
lsmod_out=$(lsmod 2>/dev/null || true)
if [[ $'\n'${lsmod_out}$'\n' == *$'\n'"${MODULE} "* ]]; then
	warn "${MODULE} is still loaded: removing the files does not undo the unlock, and rmmod only succeeds on the clean path (docs/RISKS.md R7)"
fi

if [ "${ASSUME_YES}" -ne 1 ] && [ "${DRY_RUN}" -ne 1 ]; then
	printf 'Remove %s %s from the running system? [y/N] ' "${PKG}" "${VERSION}"
	read -r answer
	case ${answer:-n} in [yY]*) ;; *) die "aborted" ;; esac
fi

# ---------------------------------------------------------------------- 1. dkms
step "Removing the dkms registration"
if command -v dkms >/dev/null 2>&1; then
	# /var/lib/dkms is the build state dkms itself owns. Only drop it once dkms
	# has actually agreed to forget the package: if a teardown step reported a
	# failure we keep that bookkeeping so the operator can inspect or finish the
	# removal by hand, rather than be left with a half-cleaned dkms database and
	# no trail. It is also routed through run() so --dry-run only prints it.
	dkms_removal_ok=1
	dkms_out=$(dkms status 2>/dev/null || true)
	if [[ $'\n'${dkms_out}$'\n' == *$'\n'"${PKG}/${VERSION}"* ]]; then
		# Uninstall for the running kernel first; --all then covers the other
		# kernels. A failure does not abort the rollback, but it is recorded so
		# the bookkeeping cleanup below is skipped.
		if run dkms uninstall -m "${PKG}" -v "${VERSION}" -k "$(uname -r)"; then
			:
		else
			warn "dkms uninstall reported a failure for ${PKG}/${VERSION} on $(uname -r)"
			dkms_removal_ok=0
		fi
		if run dkms remove "${PKG}/${VERSION}" --all; then
			:
		else
			warn "dkms remove reported a failure for ${PKG}/${VERSION}"
			dkms_removal_ok=0
		fi
	else
		echo "    ${PKG}/${VERSION} is not registered with dkms"
	fi
	# dkms keeps its own tree under /var/lib/dkms; drop what survives a clean
	# removal, or what was left by a package dkms never had registered.
	if [ "${dkms_removal_ok}" -eq 1 ]; then
		run rm -rf "/var/lib/dkms/${PKG}/${VERSION}"
		run rmdir --ignore-fail-on-non-empty "/var/lib/dkms/${PKG}" 2>/dev/null || true
	else
		warn "leaving /var/lib/dkms/${PKG} in place: the dkms removal above failed, so its bookkeeping may still be needed to finish by hand"
	fi
else
	warn "dkms not found: skipping that step; leftovers it would have owned are ${DKMSDIR} and /var/lib/dkms/${PKG}"
fi

step "Removing the staged source tree and any module dkms left behind"
if [ -d "${DKMSDIR}" ]; then
	# Only delete a tree that is actually ours: its dkms.conf has to name this
	# package. Without that check a wrong VERSION would take out someone else's
	# /usr/src directory.
	if [ -f "${DKMSDIR}/dkms.conf" ] && grep -qx "PACKAGE_NAME=\"${PKG}\"" "${DKMSDIR}/dkms.conf"; then
		run rm -rf "${DKMSDIR}"
	else
		warn "${DKMSDIR} has no ${PKG} dkms.conf; leaving it alone"
	fi
fi
shopt -s nullglob
for orphan in /lib/modules/*/updates/dkms/${MODULE}.ko; do
	echo "    ${orphan} outlived the dkms removal"
	run rm -f "${orphan}"
done
shopt -u nullglob

# ------------------------------------------------- 2. modprobe / initramfs glue
step "Removing the modprobe.d and initramfs drop-ins"
for dropin in "${DROPINS[@]}"; do
	[ -e "${dropin}" ] || continue
	# The modprobe drop-in is the file an administrator most often edits (its
	# targets= line), so say so before deleting their work with ours.
	if [ "${dropin}" = "/etc/modprobe.d/${PKG}.conf" ] \
		&& [ -f "${ROOT}/packaging/boot/modprobe.conf" ] \
		&& ! cmp -s "${dropin}" "${ROOT}/packaging/boot/modprobe.conf"; then
		warn "${dropin} differs from packaging/boot/modprobe.conf and is removed with it; re-copy that file if the change was yours"
	fi
	run rm -f "${dropin}"
done

# ------------------------------------------------------ 3. boot command line
# The a100_unlock.* parameters on the kernel command line configured a module
# that is gone by the end of this script: left in place they point the kernel at
# files that no longer exist. Stripping them and regenerating the boot
# configuration is a100_boot_strip's job, taken from the library install.sh
# staged next to the CLI -- which is why this step runs before the one that
# deletes that library. When the library is not there (the machine was installed
# by an older install.sh), this degrades to a warning and the rollback carries
# on: a stale kernel parameter is untidy, but a removal aborted half way through
# is worse.
step "Stripping the ${MODULE}.* parameters from the kernel command line"
# The library was written for the CLI, which it must not be made to impersonate:
# its messages are prefixed with ${A100_CLI} (default "a100-config") and every
# path it touches hangs off ${A100_ROOT}. Both are settled before the source so
# a warning coming out of a100_boot_strip says "a100-unlock/remove", and so an
# injected A100_ROOT -- a test tree, or a mounted image being staged -- keeps
# working: a100_boot_strip rewrites ${A100_GRUB_FILE}, so the checks below read
# that same file instead of the literal /etc/default/grub. DRY_RUN needs no
# handling: the library's own a100_run honours the same ${DRY_RUN} this script's
# run() does, so --dry-run stops both layers.
# shellcheck disable=SC2034  # read by a100-common.sh, not by this script
A100_CLI="${PKG}/remove"
A100_ROOT=${A100_ROOT:-}
a100_common_ready() {
	[ -f "${A100_COMMON}" ] || return 1
	# A parse error inside a sourced file does not merely fail the source, it
	# takes the shell down with it, so a library left corrupt by an interrupted
	# install would abort the rollback here. Probing in a subshell keeps the
	# damage inside that subshell and costs only the warning below.
	# shellcheck disable=SC1090
	( . "${A100_COMMON}" >/dev/null 2>&1 && type a100_boot_strip >/dev/null 2>&1 ) || return 1
	# Verified above, so this defines a100_boot_strip in this shell for run().
	# shellcheck disable=SC1090
	. "${A100_COMMON}" >/dev/null 2>&1 || return 1
}
if ! a100_common_ready; then
	warn "${A100_COMMON} is not installed, so the ${MODULE}.* parameters cannot be stripped automatically: delete every token that starts with ${MODULE}. from /etc/default/grub by hand, then run update-grub (Debian/Ubuntu) or grub2-mkconfig -o /boot/grub2/grub.cfg (Fedora/RHEL)"
else
	grub_file="${A100_GRUB_FILE:-/etc/default/grub}"
	if [ ! -f "${grub_file}" ]; then
		echo "    no ${grub_file} on this machine, so nothing to strip from it; if the parameters live in another backend (systemd-boot's entries, for instance), delete every ${MODULE}.* token there by hand"
	elif grep -q "${MODULE}\." "${grub_file}"; then
		echo "    removing every ${MODULE}.* token from ${grub_file}, then regenerating the boot configuration"
		# Through run(), so --dry-run only prints the intent and the library is
		# never entered. a100_boot_strip asks nothing of its own -- the operator
		# confirmed the removal above -- never exits the shell on a failure path,
		# and returns 0 without touching the bootloader when it holds no token of
		# ours, which is why an unchanged /etc/default/grub costs no regeneration.
		if run a100_boot_strip; then
			:
		else
			warn "a100_boot_strip did not finish, so the ${MODULE}.* parameters are still in ${grub_file}: delete them by hand and regenerate the boot configuration yourself"
		fi
	else
		echo "    no ${MODULE}.* parameters in ${grub_file}; the boot configuration stays as it is"
	fi
fi

# -------------------------------------------------------- 4. management CLI
# The CLI is what wrote most of what step 3 just cleaned up, so it goes after
# that step rather than with the drop-ins above.
step "Removing the ${CLI} CLI and its shared library"
for cli_file in "${CLI_FILES[@]}"; do
	[ -e "${cli_file}" ] || continue
	run rm -f "${cli_file}"
done
if [ "${KEEP_CONFIG}" -eq 1 ]; then
	echo "    skipped with --keep-config: ${SYSCONFIG} stays as it is"
else
	run rm -f "${SYSCONFIG}"
fi
# Only the directories this project owns, and only once empty: rmdir, never
# rm -rf, so a ${SHAREDIR} somebody else has also written into keeps its files.
run rmdir --ignore-fail-on-non-empty "${SHAREDIR}/lib" 2>/dev/null || true
run rmdir --ignore-fail-on-non-empty "${SHAREDIR}" 2>/dev/null || true
if [ "${DRY_RUN}" -ne 1 ] && [ -d "${SHAREDIR}" ]; then
	echo "    ${SHAREDIR} still holds files this project did not install; left in place"
fi

# ------------------------------------------------------------------ 5. firmware
step "Removing the firmware and the licenses"
if [ "${KEEP_FIRMWARE}" -eq 1 ]; then
	echo "    skipped with --keep-firmware: ${FWROOT} and ${LICENSEDIR} stay as they are"
else
	# Every version directory we ever created goes, not only the pinned one:
	# an upgrade that moved NV_VERSION would otherwise leave the old blobs
	# behind for a module that no longer asks for them.
	shopt -s nullglob
	for dir in "${FWROOT}"/*; do
		case $(basename "${dir}") in
		[0-9]*.[0-9]*) run rm -rf "${dir}" ;;
		*) warn "unexpected entry ${dir} under ${FWROOT}; leaving it alone" ;;
		esac
	done
	shopt -u nullglob
	run rmdir --ignore-fail-on-non-empty "${FWROOT}" 2>/dev/null || true
	# NVIDIA-LICENSE and NOTICE.md live here too and travel with the blobs, so
	# they go in the same step as the blobs themselves.
	run rm -rf "${LICENSEDIR}"
fi

# ------------------------------------------------------------------- 6. depmod
step "Refreshing the module dependencies"
run depmod -a

# ------------------------------------------------------------- 7. initramfs work
# rebuild_initramfs reports how it went rather than swallowing the result, so a
# failed rebuild can never masquerade as a clean rollback:
#   0  the images were rebuilt (or, under --dry-run, would have been)
#   1  a rebuild tool was present but its command failed
#   2  no supported rebuild tool exists on this machine
# The caller turns a genuine failure (1) into a non-zero exit for the whole
# script; the missing-tool case (2) was only ever a warning and stays one.
rebuild_initramfs() {
	if command -v update-initramfs >/dev/null 2>&1; then
		step "Rebuilding every initramfs with initramfs-tools"
		if run update-initramfs -u -k all; then
			return 0
		fi
		warn "update-initramfs -u -k all failed: an initramfs that still holds ${MODULE} keeps the unlock armed"
		return 1
	fi
	if command -v dracut >/dev/null 2>&1; then
		step "Rebuilding the initramfs of every installed kernel with dracut"
		if run dracut --force --regenerate-all; then
			return 0
		fi
		warn "dracut --regenerate-all failed: an initramfs that still holds ${MODULE} keeps the unlock armed"
		return 1
	fi
	if command -v mkinitcpio >/dev/null 2>&1; then
		step "Rebuilding every mkinitcpio preset"
		if run mkinitcpio -P; then
			return 0
		fi
		warn "mkinitcpio -P failed: an initramfs that still holds ${MODULE} keeps the unlock armed"
		return 1
	fi
	warn "no dracut, update-initramfs or mkinitcpio found: an image that still holds ${MODULE} keeps the unlock armed until you rebuild it by hand"
	return 2
}

REBUILD_STATUS=0
if [ "${WITH_INITRAMFS}" -eq 1 ]; then
	rebuild_initramfs || REBUILD_STATUS=$?
fi

# ---------------------------------------------------------------- 8. next steps
step "Done. What a rollback does not reach"
cat <<EOF
  Gone: the dkms registration, ${DKMSDIR}, the ${#DROPINS[@]} boot drop-ins,
  $( [ "${KEEP_FIRMWARE}" -eq 1 ] \
	&& echo "the firmware under ${FWROOT} and ${LICENSEDIR} were kept" \
	|| echo "the firmware under ${FWROOT} and ${LICENSEDIR}" ).
  The CLI's own files, staged by make install-config and written by the CLI:
        ${CLI_FILES[0]}
        ${CLI_FILES[1]}
        ${SYSCONFIG}                 -> ${keptconfig}
  ${SHAREDIR} and its lib/ directory were removed only because they had gone
  empty: rmdir, never rm -rf, so anything another project left there stays.

  Still there, deliberately:
    1. iommu=pt, if you put it on the kernel command line: it was never this
       project's parameter to remove, and step 3 left it alone. The
       a100_unlock.* tokens themselves came out of /etc/default/grub and the
       boot configuration was regenerated. Where that file does not exist, or
       where the CLI's library was missing, the message above names what to
       clear by hand. With the module gone such a parameter is only ever
       ignored at boot, so it is untidy rather than harmful.
    2. the NVIDIA input cache (~/.cache/a100-unlock/inputs, ~370 MB), so a
       reinstall costs no download. It is NVIDIA's package under NVIDIA's
       license; delete it when you are done with the project.
    3. the nvidia driver itself, which this script never touches.

  Reboot to finish -- cold, not warm: the register overrides live in the card's
  AON island, so a warm reboot can keep them (docs/RISKS.md R10). If the card
  ended up half unlocked (rmmod refused, "firmware did not stop" in dmesg), a
  full power cycle is the only recovery (docs/RISKS.md R7).

  Check after boot:
       lsmod | grep ${MODULE}
       dkms status | grep ${PKG}
       ls /usr/lib/firmware/${PKG} 2>/dev/null

  Install again with:
       sudo ./packaging/install.sh
EOF

# Exit non-zero when a rebuild tool ran but its command failed, so a caller (or
# the next step in a script) cannot mistake an image that still holds the module
# for a finished rollback. The summary above already ran, so the operator still
# sees what did and did not go.
if [ "${REBUILD_STATUS}" -eq 1 ]; then
	warn "the initramfs rebuild failed; rebuild the images by hand before you rely on the unlock being gone"
	exit 1
fi
