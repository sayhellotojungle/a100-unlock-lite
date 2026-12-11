# shellcheck shell=bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Shared library for the a100-unlock host-side management tools.
#
# Sourced, never executed. It owns the paths, the parameter map and the small
# primitives: the config file, /etc/default/grub, the kernel command line, the
# module's sysfs files and dmesg. The executables own the flow.
#
# Every path into the running system is written against ${A100_ROOT}, empty by
# default, so a test can point the whole tool at a scratch tree instead of /etc:
#
#   A100_ROOT            prefix of every system path (tests: a mktemp -d tree)
#   A100_GRUB_CFG        generated bootloader file, default
#                        ${A100_ROOT}/boot/grub/grub.cfg
#   A100_DMESG_FILE      read the boot log from this file instead of dmesg
#   A100_KERNEL_RELEASE  kernel release used for the /lib/modules lookups
#   A100_REF_CLK_MHZ / A100_PLL_MDIV / A100_PLL_PLDIV  PLL clock model
#
# Anything that changes the system goes through run(), so --dry-run stops all of
# it in one place, exactly as packaging/install.sh does.
set -euo pipefail

# Guard against being sourced twice by the same shell.
if [ "${A100_COMMON_SH_LOADED:-}" = "1" ]; then
	return 0
fi
A100_COMMON_SH_LOADED=1

# ----------------------------------------------------------------- identity
A100_CLI=${A100_CLI:-a100-config}
A100_PKG=a100-unlock
A100_MODULE=a100_unlock
A100_TOKEN_PREFIX="${A100_MODULE}."
A100_CONFIG_PREFIX="A100_UNLOCK_"

# The PCI ids this CLI auto-detects, each named in full. Detection writes full
# BDFs, not the device id: an id entry names every card of that model and would
# silently unlock a third one added later (warn_id_wildcards() in
# kernel/a100_unlock/main.c). The two CMP 170HX ids are exactly the ones
# kernel/a100_unlock/recipes.c carries a measured geometry pair for; there is no
# class match and no wildcard, so a GA100 the module has no recipe for stays
# invisible to detection as well as to the module.
A100_PCI_IDS=(10de:20b5 10de:20c2 10de:2082)
A100_PCI_ID=$(IFS=,; printf '%s' "${A100_PCI_IDS[*]}")

# HBM PLL, from kernel/a100_unlock/runtime/internal.h:
#
#     f_MHz = A100_REF_CLK_MHZ * NDIV / MDIV / PLDIV      (27 MHz reference)
#
# The module only ever rewrites the NDIV field of COEFF, so MDIV and PLDIV keep
# what the VBIOS/GSP programmed. Measured on the reference A100 both are 1
# (docs/VALIDATION.md: pll_coeff=0x00014001 is NDIV 64 and mclk_mhz=1728), which
# is why MHz = 27 * NDIV there. They stay variables rather than constants
# because they are a property of the card, not of this script.
A100_REF_CLK_MHZ=${A100_REF_CLK_MHZ:-27}
A100_PLL_MDIV=${A100_PLL_MDIV:-1}
A100_PLL_PLDIV=${A100_PLL_PLDIV:-1}

# A100_NDIV_MIN / A100_NDIV_MAX from runtime/internal.h (also the range main.c
# accepts for a100_mclk_ndiv), and the clamp()s the idle governor applies in
# runtime/hbm.c: idle NDIV is clamped to 1..A100_NDIV_MAX, idle ms to 0..24h.
A100_NDIV_MIN=30
A100_NDIV_MAX=80
A100_HBM_IDLE_MS_MAX=86400000

# --------------------------------------------------------------- system paths
A100_ROOT=${A100_ROOT:-}
A100_CONFIG_FILE="${A100_ROOT}/etc/default/${A100_PKG}"
A100_GRUB_FILE="${A100_ROOT}/etc/default/grub"
A100_GRUB_CFG=${A100_GRUB_CFG:-${A100_ROOT}/boot/grub/grub.cfg}
A100_BACKUP_DIR="${A100_ROOT}/var/backups/${A100_PKG}"
A100_MODPROBE_FILE="${A100_ROOT}/etc/modprobe.d/${A100_PKG}.conf"
A100_PROC_CMDLINE="${A100_ROOT}/proc/cmdline"
A100_PROC_MODULES="${A100_ROOT}/proc/modules"
A100_SYSFS_DIR="${A100_ROOT}/sys/kernel/${A100_MODULE}"
A100_PARAM_DIR="${A100_ROOT}/sys/module/${A100_MODULE}/parameters"
A100_KERNEL_RELEASE=${A100_KERNEL_RELEASE:-$(uname -r)}
A100_MODULE_DIR="${A100_ROOT}/lib/modules/${A100_KERNEL_RELEASE}/updates/dkms"
A100_USR_SRC_DIR="${A100_ROOT}/usr/src"
A100_INSTALLED_CLI="${A100_ROOT}/usr/sbin/${A100_CLI}"
A100_INSTALLED_LIB="${A100_ROOT}/usr/share/${A100_PKG}/lib/a100-common.sh"
A100_DMESG_FILE=${A100_DMESG_FILE:-}

# The two GRUB variables this tool reads. Only the first one receives our
# tokens; ours are stripped from the second and that removal is reported.
A100_GRUB_VARS=(GRUB_CMDLINE_LINUX GRUB_CMDLINE_LINUX_DEFAULT)
A100_GRUB_TARGET_VAR=GRUB_CMDLINE_LINUX
A100_GRUB_DEFAULT_VAR=GRUB_CMDLINE_LINUX_DEFAULT

# ------------------------------------------------------------------ messages
a100_die()  { printf '%s: %s\n' "${A100_CLI:-}" "$*" >&2; exit 1; }
a100_warn() { printf '%s: warning: %s\n' "${A100_CLI:-}" "$*" >&2; }

a100_step() {
	if [ -t 1 ]; then
		printf '\n\033[1;34m==> %s\033[0m\n' "$*"
	else
		printf '\n==> %s\n' "$*"
	fi
}

a100_note() { printf '    %s\n' "$*"; }

# a100_output_has_line <captured-output> <prefix>: does any line of the captured
# output start with <prefix>?
#
# Do not pipe a command into `grep -q` in these scripts. They all run under
# `set -o pipefail`, grep exits the moment it matches, the producer then writes
# into a closed pipe, takes SIGPIPE, and the pipeline reports 141 - so a value
# that is present reads as absent. This was measured, not reasoned about: it
# made `verify` report a missing module on a machine that had just booted with
# that module in its initramfs (lsinitramfs prints ~1600 lines), and it made the
# dkms state checks in install.sh and remove.sh unreliable for the same reason.
# Capture the output first, then match it in the shell.
a100_output_has_line() {
	local out=${1-} prefix=${2-}
	[ -n "${prefix}" ] || return 1
	[[ $'\n'${out}$'\n' == *$'\n'"${prefix}"* ]]
}

# run <cmd...>: the single place every change to the system goes through, so
# --dry-run can stop all of them at once. A command that is allowed to fail
# carries its own "|| true" and says why, exactly as in install.sh.
a100_run() {
	printf '    + %s\n' "$*"
	if [ "${DRY_RUN:-0}" = "1" ]; then
		return 0
	fi
	"$@"
}

# A root-only tool, except that an injected A100_ROOT is a scratch tree by
# definition: a test (or a staging run against a mounted image) needs no
# privileges, and cannot reach the real /etc through it.
require_privilege() {
	if [ -n "${A100_ROOT:-}" ]; then
		return 0
	fi
	[ "$(id -u)" = 0 ] || a100_die "run as root (sudo ${A100_CLI:-} ${1:-})"
}

# The manual bootloader guidance, quoted from packaging/install.sh. Shown when
# this CLI refuses to touch an unsupported bootloader.
grub_manual_guidance() {
	cat <<'GUIDE'
   With GRUB, edit /etc/default/grub and append targets= to GRUB_CMDLINE_LINUX
   (add iommu=pt too only if your card's DMA is translated, per the check above),
   then run update-grub (Debian/Ubuntu) or grub2-mkconfig -o /boot/grub2/grub.cfg
   (Fedora/RHEL). With systemd-boot add them to the options line of the entry in
   /boot/loader/entries/. This installer does not modify the bootloader for you.
GUIDE
}

# ------------------------------------------------------ config keys and values
# The managed switches, in display order. The config key is A100_UNLOCK_<KEY>,
# the command-line token is a100_unlock.<param>.
A100_KEYS=(TARGETS FMA SM_RECONFIG P2P ECC MCLK_MHZ HBM_IDLE_MS HBM_IDLE_NDIV
	CMP_GEOMETRY CMP_CFG1 CMP_RANGE PCIE_GEN BAR1)

# a100_param_name <KEY>: the module parameter exactly as kernel/a100_unlock/main.c
# declares it. A key outside this table is not ours and is refused.
a100_param_name() {
	case $1 in
	TARGETS)        printf 'targets\n' ;;
	FMA)            printf 'fma\n' ;;
	SM_RECONFIG)    printf 'sm_reconfig\n' ;;
	P2P)            printf 'p2p\n' ;;
	ECC)            printf 'ecc\n' ;;
	MCLK_MHZ)       printf 'a100_mclk_ndiv\n' ;;
	HBM_IDLE_MS)    printf 'a100_hbm_idle_ms\n' ;;
	HBM_IDLE_NDIV)  printf 'a100_hbm_idle_ndiv\n' ;;
	CMP_GEOMETRY)   printf 'cmp170hx_geometry\n' ;;
	CMP_CFG1)       printf 'cmp170hx_cfg1\n' ;;
	CMP_RANGE)      printf 'cmp170hx_range\n' ;;
	PCIE_GEN)       printf 'pcie_gen\n' ;;
	BAR1)           printf 'bar1\n' ;;
	*)              return 1 ;;
	esac
}

a100_param_names() {
	local key
	for key in "${A100_KEYS[@]}"; do
		a100_param_name "${key}"
	done
}

# a100_key_of_param <param>: the inverse, for reading a token back.
a100_key_of_param() {
	local key
	for key in "${A100_KEYS[@]}"; do
		if [ "$(a100_param_name "${key}")" = "$1" ]; then
			printf '%s\n' "${key}"
			return 0
		fi
	done
	return 1
}

a100_is_known_key() {
	a100_param_name "$1" >/dev/null 2>&1
}

# Runtime knobs are re-read by the module while the machine is up; the others
# are read once at module init and therefore need a reboot.
a100_key_is_runtime() {
	case $1 in
	MCLK_MHZ | HBM_IDLE_MS | HBM_IDLE_NDIV) return 0 ;;
	*) return 1 ;;
	esac
}

# a100_normalize_key <name>: accept FMA, fma, --fma, A100_UNLOCK_FMA,
# sm-reconfig, mclk, hbm-idle.
a100_normalize_key() {
	local name=${1^^}
	name=${name#A100_UNLOCK_}
	name=${name//--/}
	name=${name//-/_}
	case ${name} in
	HBM_IDLE)           name=HBM_IDLE_MS ;;
	MCLK)               name=MCLK_MHZ ;;
	MCLK_NDIV)          name=MCLK_MHZ ;;
	TARGET)             name=TARGETS ;;
	HBM_IDLE_N_DIV)     name=HBM_IDLE_NDIV ;;
	CMP170HX_GEOMETRY)  name=CMP_GEOMETRY ;;
	GEOMETRY)           name=CMP_GEOMETRY ;;
	CMP170HX_CFG1)      name=CMP_CFG1 ;;
	CFG1)               name=CMP_CFG1 ;;
	CMP170HX_RANGE)     name=CMP_RANGE ;;
	RANGE)              name=CMP_RANGE ;;
	esac
	printf '%s\n' "${name}"
}

# A bool module parameter is spelled on/off in the config file and 1/0 on the
# kernel command line, the way the module's own module_param(bool) parses it.
a100_bool_to_token() {
	case $1 in
	on)  printf '1\n' ;;
	off) printf '0\n' ;;
	*)   return 1 ;;
	esac
}

a100_bool_from_token() {
	case $1 in
	1|y|Y|yes|YES|true|TRUE|on|ON)  printf 'on\n' ;;
	0|n|N|no|NO|false|FALSE|off|OFF) printf 'off\n' ;;
	*) return 1 ;;
	esac
}

# ecc: MODULE_PARM_DESC says 0=off, 1=enable when the board asks for it,
# 2=force, default 1.
a100_ecc_to_token() {
	case $1 in
	off)   printf '0\n' ;;
	auto)  printf '1\n' ;;
	force) printf '2\n' ;;
	*)     return 1 ;;
	esac
}

a100_ecc_from_token() {
	case $1 in
	0) printf 'off\n' ;;
	1) printf 'auto\n' ;;
	2) printf 'force\n' ;;
	*) return 1 ;;
	esac
}

# One target entry, in either spelling the module's targets parser accepts:
# domain:bus:device.function as lspci -D prints it, or vendor:device. "all" is
# refused by the module and here.
a100_valid_target_entry() {
	local entry=$1
	case ${entry} in
	all|ALL|All)   return 1 ;;
	'')            return 1 ;;
	*[!0-9a-fA-F:.]*) return 1 ;;
	esac
	local -a parts=()
	local saved_ifs=$IFS
	IFS=:
	read -r -a parts <<<"${entry}"
	IFS=${saved_ifs}
	case ${#parts[@]} in
	2)	# vendor:device, one to four hex digits each
		[ -n "${parts[0]-}" ] && [ -n "${parts[1]-}" ] || return 1
		[ ${#parts[0]} -le 4 ] && [ ${#parts[1]} -le 4 ] || return 1
		[[ ${parts[0]} =~ ^[0-9a-fA-F]+$ ]] && [[ ${parts[1]} =~ ^[0-9a-fA-F]+$ ]]
		;;
	3)	# domain:bus:device.function, the full BDF the module wants
		[ ${#parts[0]} -le 4 ] && [ ${#parts[1]} -le 2 ] || return 1
		[[ ${parts[0]} =~ ^[0-9a-fA-F]+$ ]] || return 1
		[[ ${parts[1]} =~ ^[0-9a-fA-F]+$ ]] || return 1
		[[ ${parts[2]} =~ ^[0-9a-fA-F]{1,2}\.[0-7]$ ]]
		;;
	*) return 1 ;;
	esac
}

a100_valid_targets() {
	local list=$1
	local -a entries=()
	local saved_ifs=$IFS entry
	IFS=,
	read -r -a entries <<<"${list}"
	IFS=${saved_ifs}
	[ ${#entries[@]} -gt 0 ] || return 1
	for entry in "${entries[@]}"; do
		a100_valid_target_entry "${entry}" || return 1
	done
}

# Sorted, de-duplicated, comma joined: the form two target lists are compared in.
a100_normalize_targets() {
	local list=${1-}
	[ -n "${list}" ] || return 1
	local sorted
	sorted=$(printf '%s\n' "${list}" | tr ',' '\n' | LC_ALL=C sort -u | paste -sd, -) || return 1
	[ -n "${sorted}" ] || return 1
	printf '%s\n' "${sorted}"
}

a100_is_uint() {
	[[ ${1-} =~ ^[0-9]+$ ]]
}

# MHz -> NDIV, rounding to the nearest PLL step. The caller checks the range and
# reports when the request was not exactly on a 27 MHz multiple.
a100_mhz_to_ndiv() {
	local mhz=$1 denom numer
	a100_is_uint "${mhz}" || return 1
	denom=$(( 2 * A100_REF_CLK_MHZ * A100_PLL_MDIV * A100_PLL_PLDIV ))
	numer=$(( mhz * 2 * A100_PLL_MDIV * A100_PLL_PLDIV + denom / 2 ))
	printf '%s\n' $(( numer / denom ))
}

a100_ndiv_to_mhz() {
	local ndiv=$1
	a100_is_uint "${ndiv}" || return 1
	printf '%s\n' $(( A100_REF_CLK_MHZ * ndiv / A100_PLL_MDIV / A100_PLL_PLDIV ))
}

a100_valid_ndiv() {
	a100_is_uint "$1" && [ "$1" -ge "${A100_NDIV_MIN:-}" ] && [ "$1" -le "${A100_NDIV_MAX:-}" ]
}

# a100_validate_value <KEY> <value>: the config-file spelling. Every accepted
# value is confined to a character set that needs no quoting in a shell file.
a100_validate_value() {
	local key=$1 value=$2 ndiv
	case ${key} in
	TARGETS)
		a100_valid_targets "${value}"
		;;
	FMA | SM_RECONFIG | P2P)
		case ${value} in on|off) return 0 ;; *) return 1 ;; esac
		;;
	ECC)
		case ${value} in off|auto|force) return 0 ;; *) return 1 ;; esac
		;;
	MCLK_MHZ)
		a100_is_uint "${value}" || return 1
		[ "${value}" -gt 0 ] || return 1
		ndiv=$(a100_mhz_to_ndiv "${value}") || return 1
		a100_valid_ndiv "${ndiv}"
		;;
	HBM_IDLE_MS)
		a100_is_uint "${value}" && [ "${value}" -le "${A100_HBM_IDLE_MS_MAX:-}" ]
		;;
	HBM_IDLE_NDIV)
		a100_is_uint "${value}" && [ "${value}" -ge 1 ] && [ "${value}" -le "${A100_NDIV_MAX:-}" ]
		;;
	CMP_GEOMETRY)
		case ${value} in auto|off|40|40g|64|64g|80|80g) return 0 ;; *) return 1 ;; esac
		;;
	CMP_CFG1 | CMP_RANGE)
		[[ ${value} =~ ^0[xX][0-9a-fA-F]{1,8}$ ]]
		;;
	PCIE_GEN)
		a100_is_uint "${value}" || return 1
		case ${value} in 0|2|3|4) return 0 ;; *) return 1 ;; esac
		;;
	BAR1)
		case ${value} in on|off) return 0 ;; *) return 1 ;; esac
		;;
	*)
		return 1
		;;
	esac
}

# a100_value_hint <KEY>: what to tell the user about the accepted values.
a100_value_hint() {
	case $1 in
	TARGETS)       printf 'comma separated PCI addresses (0000:41:00.0)\n' ;;
	FMA | SM_RECONFIG | P2P) printf 'on | off\n' ;;
	ECC)           printf 'off | auto | force\n' ;;
	MCLK_MHZ)      printf 'MHz, 27*NDIV with NDIV %d..%d (%d..%d)\n' \
			"${A100_NDIV_MIN:-}" "${A100_NDIV_MAX:-}" \
			$(( A100_REF_CLK_MHZ * A100_NDIV_MIN * A100_PLL_MDIV * A100_PLL_PLDIV )) \
			$(( A100_REF_CLK_MHZ * A100_NDIV_MAX * A100_PLL_MDIV * A100_PLL_PLDIV )) ;;
	HBM_IDLE_MS)   printf 'milliseconds, 0..%d (0 turns the governor off)\n' "${A100_HBM_IDLE_MS_MAX:-}" ;;
	HBM_IDLE_NDIV) printf 'NDIV, 1..%d\n' "${A100_NDIV_MAX:-}" ;;
	CMP_GEOMETRY)  printf 'auto | off | 40 | 64 | 80 (GiB the card decodes)\n' ;;
	CMP_CFG1)      printf 'hex register value, 0x........ (NV_PFB_FBPA_CFG1)\n' ;;
	CMP_RANGE)     printf 'hex register value, 0x........ (NV_PFB_PRI_MMU_LOCAL_MEMORY_RANGE)\n' ;;
	PCIE_GEN)      printf '0 (off) | 2 | 3 | 4\n' ;;
	BAR1)          printf 'on | off\n' ;;
	*)             printf 'unknown key\n' ;;
	esac
}

# a100_token_for <KEY> <value>: the kernel command-line token this entry
# produces.
a100_token_for() {
	local key=$1 value=$2 param token
	param=$(a100_param_name "${key}") || return 1
	case ${key} in
	TARGETS)
		token=${value}
		;;
	FMA | SM_RECONFIG | P2P)
		token=$(a100_bool_to_token "${value}") || return 1
		;;
	ECC)
		token=$(a100_ecc_to_token "${value}") || return 1
		;;
	MCLK_MHZ)
		token=$(a100_mhz_to_ndiv "${value}") || return 1
		;;
	HBM_IDLE_MS | HBM_IDLE_NDIV)
		a100_is_uint "${value}" || return 1
		token=${value}
		;;
	CMP_GEOMETRY | CMP_CFG1 | CMP_RANGE | PCIE_GEN)
		token=${value}
		;;
	BAR1)
		token=$(a100_bool_to_token "${value}") || return 1
		;;
	*)
		return 1
		;;
	esac
	printf '%s%s=%s\n' "${A100_TOKEN_PREFIX:-}" "${param}" "${token}"
}

# a100_value_from_token <KEY> <token value>: back to the config-file spelling, so
# that the config file, /proc/cmdline and /etc/default/grub can be compared as
# strings. An unparseable token comes back unchanged, which shows up as a
# mismatch rather than as a silently ignored value.
a100_value_from_token() {
	local key=$1 value=$2
	case ${key} in
	FMA | SM_RECONFIG | P2P) a100_bool_from_token "${value}" || printf '%s\n' "${value}" ;;
	ECC)                     a100_ecc_from_token "${value}" || printf '%s\n' "${value}" ;;
	TARGETS)                 a100_normalize_targets "${value}" || printf '%s\n' "${value}" ;;
	MCLK_MHZ)
		if a100_is_uint "${value}"; then
			a100_ndiv_to_mhz "${value}"
		else
			printf '%s\n' "${value}"
		fi
		;;
	HBM_IDLE_MS | HBM_IDLE_NDIV)
		printf '%s\n' "${value}"
		;;
	CMP_GEOMETRY | CMP_CFG1 | CMP_RANGE | PCIE_GEN)
		printf '%s\n' "${value}"
		;;
	BAR1)                    a100_bool_from_token "${value}" || printf '%s\n' "${value}" ;;
	*) return 1 ;;
	esac
}

# ---------------------------------------------------------------- config file
# Shell assignments, one key per line, prefix A100_UNLOCK_. A key that is absent
# follows the module default and produces no token: the file never restates a
# default the module already carries.
CFG_KEYS=()
CFG_VALS=()

cfg_is_assignment_line() {
	[[ ${1-} =~ ^[[:space:]]*[A-Za-z_][A-Za-z0-9_]*[[:space:]]*= ]]
}

cfg_is_our_line() {
	[[ ${1-} =~ ^[[:space:]]*${A100_CONFIG_PREFIX:-}[A-Za-z0-9_]+[[:space:]]*= ]]
}

# cfg_load: read and validate the config file into CFG_KEYS / CFG_VALS. An
# unknown key or an out-of-range value is fatal wherever the file is read, so a
# typo can never reach the bootloader.
cfg_load() {
	CFG_KEYS=()
	CFG_VALS=()
	[ -f "${A100_CONFIG_FILE:-}" ] || return 0
	local -a lines=()
	mapfile -t lines <"${A100_CONFIG_FILE:-}" || a100_die "cannot read ${A100_CONFIG_FILE:-}"
	local lineno=0 line key short value i dup
	for line in "${lines[@]}"; do
		lineno=$(( lineno + 1 ))
		case ${line} in
		'' | [[:space:]]#* | \#*) continue ;;
		esac
		cfg_is_assignment_line "${line}" \
			|| a100_die "${A100_CONFIG_FILE:-}:${lineno}: not a KEY=value line: ${line}"
		key=${line%%=*}
		key=${key//[[:space:]]/}
		value=${line#*=}
		value=${value#"${value%%[![:space:]]*}"}
		value=${value%"${value##*[![:space:]]}"}
		# Tolerate the quoting a hand edit tends to add. Nothing here is
		# evaluated: the value validators below accept only a fixed alphabet.
		case ${value} in
		\"*\") value=${value:1:${#value}-2} ;;
		\'*\') value=${value:1:${#value}-2} ;;
		esac
		if [[ ${key} != "${A100_CONFIG_PREFIX:-}"* ]]; then
			a100_die "${A100_CONFIG_FILE:-}:${lineno}: unexpected key ${key}; ${A100_CLI:-} only manages ${A100_CONFIG_PREFIX:-}* keys"
		fi
		short=${key#"${A100_CONFIG_PREFIX:-}"}
		if ! a100_is_known_key "${short}"; then
			a100_die "${A100_CONFIG_FILE:-}:${lineno}: unknown key ${key} (managed: ${A100_KEYS[*]})"
		fi
		dup=0
		for i in "${!CFG_KEYS[@]}"; do
			if [ "${CFG_KEYS[i]}" = "${short}" ]; then
				a100_warn "${A100_CONFIG_FILE:-}:${lineno}: ${key} is set twice; the last assignment wins"
				dup=1
			fi
		done
		if ! a100_validate_value "${short}" "${value}"; then
			a100_die "${A100_CONFIG_FILE:-}:${lineno}: invalid value for ${key}: '${value}' (expected: $(a100_value_hint "${short}"))"
		fi
		if [ "${dup}" = 1 ]; then
			for i in "${!CFG_KEYS[@]}"; do
				if [ "${CFG_KEYS[i]}" = "${short}" ]; then
					CFG_VALS[i]=${value}
					continue 2
				fi
			done
		fi
		CFG_KEYS+=("${short}")
		CFG_VALS+=("${value}")
	done
}

# cfg_get <KEY>: echo the configured value, non-zero when the key is absent
# (= follow the module default).
cfg_get() {
	local key=$1 i
	for i in "${!CFG_KEYS[@]}"; do
		if [ "${CFG_KEYS[i]}" = "${key}" ]; then
			printf '%s\n' "${CFG_VALS[i]}"
			return 0
		fi
	done
	return 1
}

# a100_expected_tokens: the token set the config file asks for, in key order.
a100_expected_tokens() {
	local i token
	for i in "${!CFG_KEYS[@]}"; do
		token=$(a100_token_for "${CFG_KEYS[i]}" "${CFG_VALS[i]}") \
			|| a100_die "cannot build a token for ${A100_CONFIG_PREFIX:-}${CFG_KEYS[i]}=${CFG_VALS[i]}"
		printf '%s\n' "${token}"
	done
}

# cfg_write_pairs <file-of-pairs...>: rewrite the config file from KEY=value
# pairs given as arguments, keeping every line that is not one of our keys where
# it is. A key that is not among the pairs is deleted, which is what unset and
# `default` do. The write itself lands through run().
cfg_write_pairs() {
	local -a pairs=("$@")
	local -a out=()
	local line key value i pair

	if [ -f "${A100_CONFIG_FILE:-}" ]; then
		local -a existing=()
		mapfile -t existing <"${A100_CONFIG_FILE:-}" || a100_die "cannot read ${A100_CONFIG_FILE:-}"
		for line in "${existing[@]}"; do
			cfg_is_our_line "${line}" && continue
			out+=("${line}")
		done
	else
		out+=("# ${A100_PKG:-} host configuration, managed by ${A100_CLI:-}.")
		out+=("# An absent key follows the module default; '${A100_CLI:-} unset <KEY>'")
		out+=("# puts a key back to that state. These values reach the module through")
		out+=("# the kernel command line: '${A100_CLI:-} apply' writes /etc/default/grub.")
		mkdir_parent_of "${A100_CONFIG_FILE:-}"
	fi

	local -a want_keys=() want_vals=()
	for pair in "${pairs[@]}"; do
		key=${pair%%=*}
		value=${pair#*=}
		a100_is_known_key "${key}" || a100_die "internal error: unmanaged key ${key}"
		a100_validate_value "${key}" "${value}" \
			|| a100_die "internal error: unvalidated value ${key}=${value}"
		for i in "${!want_keys[@]}"; do
			[ "${want_keys[i]}" != "${key}" ] || a100_die "internal error: ${key} given twice"
		done
		want_keys+=("${key}")
		want_vals+=("${value}")
	done

	# Emit in the canonical key order so the file is stable across runs.
	for key in "${A100_KEYS[@]}"; do
		for i in "${!want_keys[@]}"; do
			if [ "${want_keys[i]}" = "${key}" ]; then
				out+=("${A100_CONFIG_PREFIX:-}${key}=${want_vals[i]}")
			fi
		done
	done

	local content=""
	if [ ${#out[@]} -gt 0 ]; then
		for line in "${out[@]}"; do
			content+="${line}"$'\n'
		done
	fi

	if [ "${DRY_RUN:-0}" = "1" ]; then
		printf '    + write %s (%d line(s))\n' "${A100_CONFIG_FILE:-}" "${#out[@]}"
		return 0
	fi

	mkdir_parent_of "${A100_CONFIG_FILE:-}"
	local tmp
	tmp=$(mktemp "${A100_CONFIG_FILE:-}.tmp.XXXXXX") \
		|| a100_die "cannot create a temporary file next to ${A100_CONFIG_FILE:-}"
	printf '%s' "${content}" >"${tmp}" || { rm -f "${tmp}"; a100_die "cannot write ${tmp}"; }
	a100_run chmod 0644 "${tmp}"
	if [ -f "${A100_CONFIG_FILE:-}" ]; then
		a100_run chown --reference="${A100_CONFIG_FILE:-}" "${tmp}" 2>/dev/null || true
	else
		a100_run chown root:root "${tmp}" 2>/dev/null || true
	fi
	a100_run mv -f "${tmp}" "${A100_CONFIG_FILE:-}"
}

# cfg_pairs_for_unchanged_plus is deliberately not a thing: the CLI keeps its
# pending changes itself and hands them to cfg_write_pairs as arguments.
mkdir_parent_of() {
	local dir=${1%/*}
	[ -n "${dir}" ] || dir=/
	if [ ! -d "${dir}" ]; then
		a100_run mkdir -p "${dir}"
		if [ "${DRY_RUN:-0}" != "1" ] && [ ! -d "${dir}" ]; then
			{ a100_warn "cannot create ${dir}"; return 1; }
		fi
	fi
}

# ------------------------------------------------------------------- observed
read_sysfs_param() {	# <module parameter name>
	local f="${A100_PARAM_DIR:-}/$1"
	[ -f "${f}" ] || return 1
	local v
	v=$(tr -d '[:space:]' <"${f}") || return 1
	[ -n "${v}" ] || return 1
	printf '%s\n' "${v}"
}

write_sysfs_param() {	# <module parameter name> <value>
	local name=$1 value=$2 f="${A100_PARAM_DIR:-}/$1"
	if [ "${DRY_RUN:-0}" = "1" ]; then
		printf '    + echo %s > %s\n' "${value}" "${f}"
		return 0
	fi
	[ -f "${f}" ] || return 1
	printf '%s\n' "${value}" | a100_run tee "${f}" >/dev/null
}

# The runtime layer's cached summary, a100_status_line() in runtime/mclk.c: one
# segment per card, "; " separated, carrying pci=, fma=, ecc=, p2p=, idle=,
# ndiv=, mclk=MHz, mclk_valid= and friends, plus the two asks that outlive the
# boot transaction (link_ask=, link_walk=, link_gen= and bar1_mib=).
A100_STATUS_LINES=()

status_lines() {
	local f="${A100_SYSFS_DIR:-}/status"
	A100_STATUS_LINES=()
	[ -f "${f}" ] || return 1
	local raw
	raw=$(tr -d '\n' <"${f}") || return 1
	[ -n "${raw}" ] || return 1
	local saved_ifs=$IFS seg
	IFS=';'
	read -r -a A100_STATUS_LINES <<<"${raw}"
	IFS=${saved_ifs}
	local -a kept=()
	for seg in "${A100_STATUS_LINES[@]}"; do
		seg=${seg#"${seg%%[![:space:]]*}"}
		seg=${seg%"${seg##*[![:space:]]}"}
		[ -n "${seg}" ] && kept+=("${seg}")
	done
	A100_STATUS_LINES=("${kept[@]:-}")
	[ ${#A100_STATUS_LINES[@]} -gt 0 ]
}

# status_field <field>: a single value when every card agrees, an explicit
# "cards differ" otherwise, non-zero when nothing was observed at all. No
# substitute value is invented: an unobservable field stays unreported and the
# caller prints "—".
status_field() {
	local field=$1
	# A100_STATUS_LINES is the cached summary, filled by status_lines(), so that
	# call has to come first.
	status_lines || return 1
	local -a lines=(${A100_STATUS_LINES[@]+"${A100_STATUS_LINES[@]}"})
	local line value seen="" count=0 unique=1
	for line in ${lines[@]+"${lines[@]}"}; do
		[ -n "${line}" ] || continue
		if [[ ${line} =~ (^|[[:space:]])${field}=([^[:space:]]+) ]]; then
			value=${BASH_REMATCH[2]}
			count=$(( count + 1 ))
			if [ -z "${seen}" ]; then
				seen=${value}
			elif [ "${seen}" != "${value}" ]; then
				unique=0
			fi
		fi
	done
	[ "${count}" -gt 0 ] || return 1
	if [ "${unique}" = "1" ]; then
		printf '%s\n' "${seen}"
		return 0
	fi
	printf 'cards differ (at least %s)\n' "${seen}"
}

# Which cards the module actually took on, one full BDF per line. A kobject
# directory appears under ${A100_SYSFS_DIR} only for a card that made it through
# probe, and failing to create it fails the whole module load, so this listing is
# the authoritative count. That matters because the aggregate status file the
# readback column reads above contains only those cards: on a machine whose
# targets named three cards and where two were refused before registration, the
# aggregate still said 'p2p=1' - taken from the one surviving card - and every
# readback row looked green. Never conclude how many cards are unlocked from it.
registered_cards() {
	local d
	[ -d "${A100_SYSFS_DIR:-}" ] || return 0
	for d in "${A100_SYSFS_DIR:-}"/*/; do
		[ -d "${d}" ] || continue
		basename "${d}"
	done | sort
}

# One field from one card's own status file: the same format status_field()
# parses, but it can answer for a single card, which is the whole point.
card_field() {	# <bdf> <field>
	local f="${A100_SYSFS_DIR:-}/$1/status" field=$2 line value
	[ -f "${f}" ] || return 1
	# Not a while-read loop, which is what this looked like before it was tested
	# against a faithful fixture: a kobject attribute's show() ends with no newline,
	# and read reports EOF on that last unterminated line, so the body never runs and
	# every field comes back missing. status_lines() reads the aggregate the same way.
	line=$(tr '\n' ' ' <"${f}") || return 1
	[[ ${line} =~ (^|[[:space:]])${field}=([^[:space:]]+) ]] || return 1
	value=${BASH_REMATCH[2]}
	printf '%s\n' "${value}"
}

# What this boot was handed as `targets`, one entry per line, read from
# /sys/module/<module>/parameters/targets. That attribute is the module_param
# echo of the command-line string, so it is the request, not a resolution:
# vendor:device entries come back in that form, and an entry that matched no
# device stays in the file (the module reports those per entry, as
# 'no supported card at "<entry>"' in main.c). Two uses: a list that differs
# from the config file means the bootloader and the config drifted apart, and
# an empty file distinguishes "loaded and inert" from "not loaded at all"
# (the latter returns 1, because the file does not exist).
module_targets() {
	local f="${A100_PARAM_DIR:-}/targets" v
	[ -f "${f}" ] || return 1
	v=$(tr -d '[:space:]' <"${f}") || return 1
	[ -n "${v}" ] || return 0
	printf '%s\n' "${v}" | tr ',' '\n'
}

# The read-only BAR0 dump the runtime layer exposes, probe_show() in mclk.c:
# lines of "<name> 0xoffset = 0xvalue[(unreadable)]".
probe_value() {	# <entry name, e.g. top.ecc_ctrl> - the value alone
	local name=$1 d value
	[ -d "${A100_SYSFS_DIR:-}" ] || return 1
	for d in "${A100_SYSFS_DIR:-}"/*/; do
		[ -f "${d}probe" ] || continue
		value=$(awk -v want="${name}" '$1 == want { print $NF; exit }' "${d}probe" 2>/dev/null) || return 1
		case ${value} in
		'' | *unreadable*) return 1 ;;
		esac
		# The card's path used to be appended here. It cost the status table its
		# alignment (the value column is 28 wide) and bought little: per-card
		# detail is in /sys/kernel/a100_unlock/<bdf>/status.
		printf '%s\n' "${value}"
		return 0
	done
	return 1
}

dmesg_text() {
	if [ -n "${A100_DMESG_FILE:-}" ]; then
		[ -f "${A100_DMESG_FILE:-}" ] || return 0
		cat "${A100_DMESG_FILE:-}" 2>/dev/null || true
		return 0
	fi
	command -v dmesg >/dev/null 2>&1 || return 0
	dmesg 2>/dev/null || true
}

# yes | no | unknown. unknown means this machine offers no way to tell, which a
# report must never present as "not loaded".
query_module_loaded() {
	local names=
	if [ -f "${A100_PROC_MODULES:-}" ]; then
		names=$(awk '{ print $1 }' "${A100_PROC_MODULES:-}" 2>/dev/null) || names=
	elif command -v lsmod >/dev/null 2>&1; then
		names=$(lsmod 2>/dev/null | awk 'NR > 1 { print $1 }') || names=
	else
		printf 'unknown\n'
		return 0
	fi
	if [ -n "${names}" ] && printf '%s\n' "${names}" | grep -qxF "${A100_MODULE:-}"; then
		printf 'yes\n'
	else
		printf 'no\n'
	fi
}

cmdline_tokens() {
	[ -f "${A100_PROC_CMDLINE:-}" ] || return 1
	local raw
	raw=$(tr -d '\n' <"${A100_PROC_CMDLINE:-}") || return 1
	[ -n "${raw}" ] || return 1
	local -a arr=()
	read -r -a arr <<<"${raw}"
	local t
	for t in "${arr[@]:-}"; do
		[ -n "${t}" ] && printf '%s\n' "${t}"
	done
}

# value_seen_in_cmdline <KEY>: this boot's value, config-file spelling.
value_seen_in_cmdline() {
	local key=$1 param want t value
	param=$(a100_param_name "${key}") || return 1
	want="${A100_TOKEN_PREFIX:-}${param}="
	while IFS= read -r t; do
		[ "${t#"${want}"}" != "${t}" ] || continue
		value=${t#"${want}"}
		a100_value_from_token "${key}" "${value}"
		return 0
	done < <(cmdline_tokens 2>/dev/null || true)
	return 1
}

# value_seen_in_grub <file> <KEY>: what the last apply left in the variable this
# CLI writes, so a row can tell "applied, reboot pending" from "changed, not
# applied". GRUB_CMDLINE_LINUX_DEFAULT is deliberately not consulted: apply
# removes ours from there and never adds any, so a token found there is a stray,
# not a state this tool applied.
value_seen_in_grub() {
	local file=$1 key=$2 param want t value
	param=$(a100_param_name "${key}") || return 1
	want="${A100_TOKEN_PREFIX:-}${param}="
	local body
	if ! body=$(grub_var_body "${file}" "${A100_GRUB_TARGET_VAR:-}"); then
		return 1
	fi
	local -a arr=()
	read -r -a arr <<<"${body}"
	for t in "${arr[@]:-}"; do
		[ "${t#"${want}"}" != "${t}" ] || continue
		value=${t#"${want}"}
		a100_value_from_token "${key}" "${value}"
		return 0
	done
	return 1
}

# value_seen_in_module_param <KEY>: the live value of a runtime knob, read from
# /sys/module/<module>/parameters/, config-file spelling.
value_seen_in_module_param() {
	local key=$1 param raw
	a100_key_is_runtime "${key}" || return 1
	param=$(a100_param_name "${key}") || return 1
	raw=$(read_sysfs_param "${param}") || return 1
	a100_value_from_token "${key}" "${raw}"
}

# -------------------------------------------------------------------- lspci
# The cards to name: full BDFs of everything lspci reports under the A100
# device id, comma joined. Nothing is written when this comes back empty; the
# caller tells the two failure modes apart by the exit status:
#   0  at least one card found
#   1  lspci worked and no card matched
#   2  lspci is missing or produced nothing at all
detect_a100_bdfs() {
	command -v lspci >/dev/null 2>&1 || return 2
	local -a lines=()
	local line
	while IFS= read -r line; do
		[ -n "${line}" ] && lines+=("${line}")
	done < <(lspci -Dn 2>/dev/null || true)
	[ ${#lines[@]} -gt 0 ] || return 2
	# The class column of 'lspci -Dn' is not looked at: the device id is the
	# match, and a class check would only add a way to miss a card.
	# shellcheck disable=SC2034
	local found=() bdf class id rest want
	for line in "${lines[@]}"; do
		# lspci -Dn: "0000:41:00.0 0302: 10de:20b5 (rev a1)"
		read -r bdf class id rest <<<"${line}"
		[ -n "${bdf}" ] && [ -n "${id}" ] || continue
		id=${id%;}
		for want in "${A100_PCI_IDS[@]}"; do
			[ "${id,,}" = "${want,,}" ] || continue
			# Tolerate a domain-less print, normalise to the form the module wants.
			if [[ ${bdf} =~ ^[0-9a-fA-F]{1,4}:[0-9a-fA-F]{1,2}:[0-9a-fA-F]{1,2}\.[0-7]$ ]]; then
				found+=("${bdf}")
			elif [[ ${bdf} =~ ^[0-9a-fA-F]{1,2}:[0-9a-fA-F]{1,2}\.[0-7]$ ]]; then
				found+=("0000:${bdf}")
			fi
			break
		done
	done
	[ ${#found[@]} -gt 0 ] || return 1
	printf '%s\n' "${found[@]}" | LC_ALL=C sort -u | paste -sd, -
}

# -------------------------------------------------------------- grub rewriting
# The ownership rule is the token prefix and nothing else: a kernel command line
# is whitespace separated, so splitting the variable, dropping every token that
# starts with a100_unlock. and appending the current set is the whole operation.
# No BEGIN/END markers and no comments, so the file stays free of edit-conflict
# noise for whoever else edits /etc/default/grub.
A100_STRIPPED_TOKENS=()		# "VAR:token" entries removed from the file

# grub_parse_value <var> <raw text right of '='>: the value with its quoting
# removed. The forms this tool cannot rewrite safely are refused instead of
# being quietly mangled.
grub_parse_value() {
	local var=$1 raw=${2-} body quote
	body=${raw}
	body=${body#"${body%%[![:space:]]*}"}
	body=${body%"${body##*[![:space:]]}"}
	if [[ ${body} == *\\ ]]; then
		a100_warn "${A100_GRUB_FILE:-}: ${var} ends in a line continuation; edit that line by hand"; return 2
	fi
	if [[ ${body} == *[[:space:]]#* ]]; then
		a100_warn "${A100_GRUB_FILE:-}: ${var} carries a trailing comment; edit that line by hand"; return 2
	fi
	quote=
	case ${body} in
	\"*\") quote='"'; body=${body:1:${#body}-2} ;;
	\'*\') quote="'"; body=${body:1:${#body}-2} ;;
	\"* | \'*) a100_warn "${A100_GRUB_FILE:-}: ${var} uses unbalanced quotes; edit that line by hand"; return 2 ;;
	esac
	if [ -n "${quote}" ] && [[ ${body} == *"${quote}"* ]]; then
		a100_warn "${A100_GRUB_FILE:-}: ${var} uses nested quotes; edit that line by hand"; return 2
	fi
	if [[ ${body} == *\"* || ${body} == *\'* ]]; then
		a100_warn "${A100_GRUB_FILE:-}: ${var} contains a stray quote character; edit that line by hand"; return 2
	fi
	printf '%s\n' "${body}"
}

grub_line_matches_var() {	# <line> <var>
	[[ ${1} =~ ^[[:space:]]*${2}[[:space:]]*= ]]
}

# grub_var_body <file> <var>: the value of one GRUB variable, non-zero when the
# file does not assign it.
grub_var_body() {
	local file=$1 var=$2
	[ -f "${file}" ] || return 1
	local -a lines=()
	mapfile -t lines <"${file}" || { a100_warn "cannot read ${file}"; return 1; }
	local line raw="" hit=0
	for line in "${lines[@]}"; do
		grub_line_matches_var "${line}" "${var}" || continue
		raw=${line#*=}
		hit=1
	done
	[ "${hit}" = 1 ] || return 1
	grub_parse_value "${var}" "${raw}"
}

# grub_var_bodies <file>: the value of each managed variable we can read, one per
# line. Values with spaces never occur in a GRUB command line, so line output is
# safe here.
grub_var_bodies() {
	local file=$1 var body
	for var in "${A100_GRUB_VARS[@]}"; do
		if body=$(grub_var_body "${file}" "${var}"); then
			printf '%s\n' "${body}"
		fi
	done
	return 0
}

# grub_our_tokens <file>: every a100_unlock.* token in either managed variable.
grub_our_tokens() {
	local file=$1 body t
	local -a arr=()
	while IFS= read -r body; do
		[ -n "${body}" ] || continue
		read -r -a arr <<<"${body}"
		for t in "${arr[@]:-}"; do
			[ -n "${t}" ] || continue
			[[ ${t} == "${A100_TOKEN_PREFIX:-}"* ]] && printf '%s\n' "${t}"
		done
	done < <(grub_var_bodies "${file}")
	return 0
}

# grub_our_tokens_in_var <file> <var>: our tokens sitting in one specific
# variable. Used to point at the leftovers apply is about to remove.
grub_our_tokens_in_var() {
	local file=$1 var=$2 body t
	local -a arr=()
	if body=$(grub_var_body "${file}" "${var}"); then
		read -r -a arr <<<"${body}"
		for t in "${arr[@]:-}"; do
			[ -n "${t}" ] || continue
			[[ ${t} == "${A100_TOKEN_PREFIX:-}"* ]] && printf '%s\n' "${t}"
		done
	fi
	return 0
}

# grub_tokens_in_cfg <file>: every a100_unlock.* token anywhere in the generated
# grub.cfg. This is what the post-apply readback check compares against.
grub_tokens_in_cfg() {
	local file=$1
	[ -f "${file}" ] || return 1
	local line t
	local -a arr=()
	while IFS= read -r line; do
		read -r -a arr <<<"${line}"
		for t in "${arr[@]:-}"; do
			[ -n "${t}" ] || continue
			[[ ${t} == "${A100_TOKEN_PREFIX:-}"* ]] && printf '%s\n' "${t}"
		done
	done <"${file}"
	return 0
}

# A100_GRUB_* are the rendered result of one grub_render() call.
A100_GRUB_CONTENT=""
A100_GRUB_CHANGED=0
A100_GRUB_BEFORE=""
A100_GRUB_AFTER=""
A100_GRUB_BEFORE_DEFAULT=""
A100_GRUB_AFTER_DEFAULT=""

# grub_split_tokens <var> <body>: the body without our tokens. Fills the two
# global arrays A100_KEPT_TOKENS (the operator's tokens, in order) and appends
# what was dropped to A100_STRIPPED_TOKENS as "VAR:token". Callers must call this
# directly, never through a pipe or $( ) or a process substitution: a subshell
# loses both arrays, and a token that vanishes from A100_STRIPPED_TOKENS is a
# token that was silently removed from the file without appearing in the diff.
# The caller re-joins the kept tokens with a single space, which is what a kernel
# command line is anyway; the tokens themselves are never rewritten.
A100_KEPT_TOKENS=()
grub_split_tokens() {
	local var=$1 body=$2 t
	local -a arr=()
	A100_KEPT_TOKENS=()
	read -r -a arr <<<"${body}"
	for t in "${arr[@]:-}"; do
		[ -n "${t}" ] || continue
		if [[ ${t} == "${A100_TOKEN_PREFIX:-}"* ]]; then
			A100_STRIPPED_TOKENS+=("${var}:${t}")
		else
			A100_KEPT_TOKENS+=("${t}")
		fi
	done
}

# grub_render <file> [<token>...]: render the new file into A100_GRUB_CONTENT and
# set A100_GRUB_CHANGED. Our tokens go to GRUB_CMDLINE_LINUX only; ours in
# GRUB_CMDLINE_LINUX_DEFAULT are stripped and reported through
# A100_STRIPPED_TOKENS, because a token that survives there keeps applying.
grub_render() {
	local file=$1
	shift
	local -a ours=("$@")
	local -a lines=()

	A100_STRIPPED_TOKENS=()
	A100_GRUB_CONTENT=""
	A100_GRUB_CHANGED=0
	A100_GRUB_AFTER=""
	A100_GRUB_AFTER_DEFAULT=""

	[ -f "${file}" ] || { a100_warn "no ${file}"; return 1; }
	mapfile -t lines <"${file}" || { a100_warn "cannot read ${file}"; return 1; }

	# grub sources this file like a shell script, so a repeated assignment is
	# decided by the last one: only that line receives our tokens, the earlier
	# ones keep their content after the strip.
	local target_last=-1 default_last=-1 i
	for i in "${!lines[@]}"; do
		grub_line_matches_var "${lines[i]}" "${A100_GRUB_TARGET_VAR:-}" && target_last=$i
		grub_line_matches_var "${lines[i]}" "${A100_GRUB_DEFAULT_VAR:-}" && default_last=$i
	done

	A100_GRUB_BEFORE=$(grub_var_body "${file}" "${A100_GRUB_TARGET_VAR:-}" || true)
	A100_GRUB_BEFORE_DEFAULT=$(grub_var_body "${file}" "${A100_GRUB_DEFAULT_VAR:-}" || true)

	local -a out=()
	local line var body t kept joined seen_target=0
	for i in "${!lines[@]}"; do
		line=${lines[i]}
		var=
		if grub_line_matches_var "${line}" "${A100_GRUB_TARGET_VAR:-}"; then
			var=${A100_GRUB_TARGET_VAR:-}
		elif grub_line_matches_var "${line}" "${A100_GRUB_DEFAULT_VAR:-}"; then
			var=${A100_GRUB_DEFAULT_VAR:-}
		fi
		if [ -z "${var}" ]; then
			out+=("${line}")
			continue
		fi
		body=$(grub_parse_value "${var}" "${line#*=}") || return 3
		local -a kept=()
		grub_split_tokens "${var}" "${body}"
		kept=(${A100_KEPT_TOKENS[@]+"${A100_KEPT_TOKENS[@]}"})
		if [ "${var}" = "${A100_GRUB_TARGET_VAR:-}" ] && [ "$i" = "${target_last}" ]; then
			if [ ${#ours[@]} -gt 0 ]; then
				kept+=("${ours[@]}")
			fi
			seen_target=1
		fi
		if [ ${#kept[@]} -gt 0 ]; then
			joined="${kept[*]}"
		else
			joined=""
		fi
		if [ "${var}" = "${A100_GRUB_TARGET_VAR:-}" ] && [ "$i" = "${target_last}" ]; then
			A100_GRUB_AFTER=${joined}
		fi
		if [ "${var}" = "${A100_GRUB_DEFAULT_VAR:-}" ] && [ "$i" = "${default_last}" ]; then
			A100_GRUB_AFTER_DEFAULT=${joined}
		fi
		out+=("${var}=\"${joined}\"")
	done

	if [ "${seen_target}" != 1 ] && [ ${#ours[@]} -gt 0 ]; then
		a100_warn "${file} does not assign ${A100_GRUB_TARGET_VAR:-}; adding the assignment"
		local -a kept=()
		if [ ${#ours[@]} -gt 0 ]; then
			kept+=("${ours[@]}")
		fi
		A100_GRUB_AFTER="${kept[*]-}"
		out+=("${A100_GRUB_TARGET_VAR:-}=\"${A100_GRUB_AFTER:-}\"")
	fi

	local content=""
	for line in "${out[@]:-}"; do
		content+="${line}"$'\n'
	done
	A100_GRUB_CONTENT=${content}

	# $() drops the trailing newlines of the file on disk, so compare against the
	# rendered content with its single trailing newline removed: a file that
	# already says exactly this is "no change", with or without that newline.
	local current
	current=$(cat "${file}")
	if [ "${content%$'\n'}" = "${current}" ]; then
		A100_GRUB_CHANGED=0
	else
		A100_GRUB_CHANGED=1
	fi
}

# ------------------------------------------------ write / generate / read back
# Both 'a100-config apply' and packaging/remove.sh's boot strip end in the same
# sequence: back the file up, replace it atomically, regenerate the boot
# configuration and then believe only the regenerated file. It lives here once,
# because a second copy is how a rollback stops being a rollback.
#
# Nothing in this section exits: a caller that sourced this library in the middle
# of its own script (remove.sh, under set -e) has to be able to carry on after a
# refusal, so every failure is a non-zero return plus a100_warn.

A100_LAST_BACKUP=""
A100_COMMIT_STAGE=""
A100_BACKEND_TOOL=""

# a100_find_update_grub: where update-grub is, on stdout, or non-zero.
#
# `command -v` alone is not enough. update-grub lives in /usr/sbin, and a
# non-login `su` (no leading '-') keeps the invoking user's PATH, which does not
# carry /usr/sbin - so the tool is installed and still invisible, and apply would
# refuse on a machine that has grub. The fixed locations are only consulted on the
# real filesystem: a caller that redirected A100_ROOT is testing, and must not be
# handed the host's binary behind its back.
a100_find_update_grub() {
	local found candidate
	found=$(command -v update-grub 2>/dev/null) || found=""
	if [ -n "${found}" ]; then
		printf '%s\n' "${found}"
		return 0
	fi
	if [ -z "${A100_ROOT:-}" ]; then
		for candidate in /usr/sbin/update-grub /sbin/update-grub; do
			if [ -x "${candidate}" ]; then
				printf '%s\n' "${candidate}"
				return 0
			fi
		done
	fi
	return 1
}

# a100_grub_generator_probe: the one backend this code dares to regenerate, which
# is the same one apply writes to - /etc/default/grub plus update-grub. Non-zero,
# with the reason on stderr, when either is missing.
a100_grub_generator_probe() {
	A100_BACKEND_TOOL=""
	if [ ! -f "${A100_GRUB_FILE:-}" ]; then
		a100_warn "no ${A100_GRUB_FILE:-/etc/default/grub} on this machine"
		return 1
	fi
	local found
	if ! found=$(a100_find_update_grub); then
		a100_warn "update-grub not found, so the boot configuration cannot be regenerated"
		return 1
	fi
	A100_BACKEND_TOOL=${found}
	return 0
}

# a100_backup_path: a fresh UTC-timestamped name that never overwrites an earlier
# backup. A100_BACKUP_STAMP_OVERRIDE makes it reproducible for the tests.
a100_backup_path() {
	local stamp=${A100_BACKUP_STAMP_OVERRIDE:-}
	if [ -z "${stamp}" ]; then
		stamp=$(date -u +%Y%m%dT%H%M%SZ) || stamp=unknown
	fi
	local candidate="${A100_BACKUP_DIR}/grub.${stamp}" n=1
	while [ -e "${candidate}" ]; do
		candidate="${A100_BACKUP_DIR}/grub.${stamp}-${n}"
		n=$(( n + 1 ))
	done
	printf '%s\n' "${candidate}"
}

# a100_backup_grub <backup>: keep a copy of the file that is about to change.
a100_backup_grub() {
	local backup=${1:-}
	if [ -z "${backup}" ]; then
		a100_warn "a100_backup_grub needs a backup path"
		return 1
	fi
	mkdir_parent_of "${backup}" || return 1
	if [ "${DRY_RUN:-0}" = "1" ]; then
		return 0
	fi
	a100_run cp -p "${A100_GRUB_FILE}" "${backup}" || return 1
	[ -f "${backup}" ]
}

# a100_write_grub: replace ${A100_GRUB_FILE} with the A100_GRUB_CONTENT that
# grub_render produced, atomically, keeping the mode and owner of the file it
# replaces. A half-written /etc/default/grub is a machine that does not boot.
a100_write_grub() {
	mkdir_parent_of "${A100_GRUB_FILE}" || return 1
	if [ "${DRY_RUN:-0}" = "1" ]; then
		printf '    + write %s (%d line(s))\n' "${A100_GRUB_FILE}" \
			"$(printf '%s' "${A100_GRUB_CONTENT}" | wc -l | tr -d '[:space:]')"
		return 0
	fi
	local tmp mode owner
	mode=$(stat -c '%a' "${A100_GRUB_FILE}") || return 1
	owner=$(stat -c '%u:%g' "${A100_GRUB_FILE}") || owner=0:0
	tmp=$(mktemp "${A100_GRUB_FILE}.tmp.XXXXXX") || return 1
	if ! printf '%s' "${A100_GRUB_CONTENT}" >"${tmp}"; then
		rm -f "${tmp}"
		return 1
	fi
	a100_run chmod "${mode}" "${tmp}"
	a100_run chown "${owner}" "${tmp}"
	a100_run mv -f "${tmp}" "${A100_GRUB_FILE}"
	[ -f "${A100_GRUB_FILE}" ]
}

# a100_restore_grub <backup>: put the file back.
a100_restore_grub() {
	local backup=${1:-}
	if [ ! -f "${backup}" ]; then
		a100_warn "backup ${backup} is gone; ${A100_GRUB_FILE} was not restored"
		return 1
	fi
	a100_run cp -p "${backup}" "${A100_GRUB_FILE}"
	if [ "${DRY_RUN:-0}" = "1" ]; then
		return 0
	fi
	[ -f "${A100_GRUB_FILE}" ]
}

# a100_token_value_for_param <param> <token>...: the value that token list gives
# this module parameter, empty when it does not carry one.
a100_token_value_for_param() {
	local name=${1:-}
	shift || true
	local want="${A100_TOKEN_PREFIX}${name}=" t
	for t in "${@:-}"; do
		[ -n "${t}" ] || continue
		if [ "${t#"${want}"}" != "${t}" ]; then
			printf '%s\n' "${t#"${want}"}"
			return 0
		fi
	done
	printf '\n'
	return 0
}

# a100_readback_check [expected token...]: the evidence is the generated file,
# not the file that was just written. A managed parameter that is missing or
# carries the wrong value fails; a token outside the managed set only warns,
# because it belongs to another component (40_custom, for instance) and this
# tool must not fight it by restoring forever.
a100_readback_check() {
	if [ ! -f "${A100_GRUB_CFG}" ]; then
		a100_warn "no generated bootloader config at ${A100_GRUB_CFG} to read back"
		return 1
	fi

	local -a expected=()
	local e
	for e in "${@:-}"; do
		[ -n "${e}" ] && expected+=("${e}")
	done
	local -a observed=()
	local t
	while IFS= read -r t; do
		[ -n "${t}" ] && observed+=("${t}")
	done < <(grub_tokens_in_cfg "${A100_GRUB_CFG}")

	local name wanted got problems=0
	for name in $(a100_param_names); do
		wanted=$(a100_token_value_for_param "${name}" ${expected[@]+"${expected[@]}"})
		got=$(a100_token_value_for_param "${name}" ${observed[@]+"${observed[@]}"})
		if [ -z "${wanted}" ]; then
			if [ -n "${got}" ]; then
				printf '  ✗ %s%s=%s was not asked for by the config, yet appears in %s\n' \
					"${A100_TOKEN_PREFIX}" "${name}" "${got}" "${A100_GRUB_CFG}"
				problems=1
			fi
			continue
		fi
		if [ -z "${got}" ]; then
			printf '  ✗ %s missing: expected %s%s=%s\n' "${name}" "${A100_TOKEN_PREFIX}" "${name}" "${wanted}"
			problems=1
		elif [ "${got}" != "${wanted}" ]; then
			printf '  ✗ %s has the wrong value: expected %s, read %s\n' "${name}" "${wanted}" "${got}"
			problems=1
		fi
	done

	local unmanaged managed
	for t in ${observed[@]+"${observed[@]}"}; do
		[ -n "${t}" ] || continue
		unmanaged=${t%%=*}
		unmanaged=${unmanaged#"${A100_TOKEN_PREFIX}"}
		managed=0
		for name in $(a100_param_names); do
			[ "${name}" = "${unmanaged}" ] && managed=1
		done
		if [ "${managed}" != 1 ]; then
			a100_warn "${A100_GRUB_CFG} carries ${t}, which this tool does not own; it comes from elsewhere (for example /etc/grub.d/40_custom) and this tool will not fight it"
		fi
	done

	[ "${problems}" = 0 ]
}

# a100_grub_commit [expected token...]: backup -> atomic write -> regenerate ->
# read back, restoring the backup whenever the regenerated file does not agree
# with what was written. Expects grub_render to have run just before it, since
# that is what fills A100_GRUB_CONTENT, and a100_grub_generator_probe to have
# found the backend.
#
# Sets A100_LAST_BACKUP (the backup it took, which stays on disk for the
# operator) and A100_COMMIT_STAGE to where it stopped: ok, backup, write,
# generate or readback. Returns non-zero in every failing case without exiting.
# shellcheck disable=SC2120  # callers pass the expected tokens; boot_strip
# passes none on purpose, which is how it asks for a clean readback.
a100_grub_commit() {
	# A caller that announced the backup name up front (apply prints it before
	# asking for confirmation) pre-sets A100_LAST_BACKUP; anything else gets a
	# fresh one here.
	if [ -z "${A100_LAST_BACKUP:-}" ]; then
		A100_LAST_BACKUP=$(a100_backup_path)
	fi
	A100_COMMIT_STAGE="backup"
	a100_backup_grub "${A100_LAST_BACKUP}" || return 1

	A100_COMMIT_STAGE="write"
	a100_write_grub || return 1

	A100_COMMIT_STAGE="generate"
	if ! a100_run "${A100_BACKEND_TOOL}"; then
		# The generator failed while rewriting the file grub reads at boot, so
		# that file may now be truncated or half-written. Put the source back
		# and regenerate *from the restored source* - restoring the source alone
		# leaves a bootloader config that no longer matches it, which is the one
		# way this sequence could still brick a machine.
		a100_restore_grub "${A100_LAST_BACKUP}"
		a100_run "${A100_BACKEND_TOOL}" \
			|| a100_warn "${A100_GRUB_FILE} is back to its original content, but ${A100_GRUB_CFG} may no longer match it; re-run ${A100_BACKEND_TOOL} by hand"
		return 1
	fi

	A100_COMMIT_STAGE="readback"
	if ! a100_readback_check "$@"; then
		a100_warn "readback check failed; restoring from the backup and re-running ${A100_BACKEND_TOOL}"
		a100_restore_grub "${A100_LAST_BACKUP}"
		a100_run "${A100_BACKEND_TOOL}" \
			|| a100_warn "${A100_GRUB_FILE} is back to its original content, but the generated boot configuration may no longer match it; re-run update-grub by hand"
		return 1
	fi

	A100_COMMIT_STAGE="ok"
	return 0
}

# a100_boot_strip: remove every token prefixed a100_unlock. from the kernel
# command line in ${A100_GRUB_FILE}, from both managed variables, leaving the
# operator's own parameters untouched and in their original order, and then
# regenerate the boot configuration through the same commit sequence apply uses.
#
# packaging/remove.sh calls this through its own run(), which is why it must be
# non-fatal on every path: an unowned token in a command line is untidy, an
# uninstall that aborted half way through is worse.
#
#   0  nothing to do (no token of ours anywhere), or everything removed and the
#      boot configuration regenerated and read back clean
#   1  refused or failed; ${A100_GRUB_FILE} is unchanged, or was restored from
#      the backup named in A100_LAST_BACKUP
a100_boot_strip() {
	A100_LAST_BACKUP=""
	A100_COMMIT_STAGE=""

	if ! a100_grub_generator_probe; then
		a100_warn "refusing to strip ${A100_TOKEN_PREFIX}* parameters: unsupported bootloader backend"
		a100_warn "  this step only supports one backend: ${A100_GRUB_FILE} plus update-grub. In any other setup, delete the parameters by hand and regenerate the boot configuration yourself"
		return 1
	fi

	grub_render "${A100_GRUB_FILE}" || {
		a100_warn "cannot safely rewrite ${A100_GRUB_FILE}: the ${A100_GRUB_TARGET_VAR} line is written in a way this tool will not edit automatically; delete the ${A100_TOKEN_PREFIX}* parameters by hand"
		return 1
	}

	# Nothing of ours in the file: no backup, no rewrite, no regeneration. An
	# untouched bootloader config is worth more than a cosmetic rewrite.
	if [ "${A100_GRUB_CHANGED:-0}" != 1 ]; then
		return 0
	fi

	local s
	for s in ${A100_STRIPPED_TOKENS[@]+"${A100_STRIPPED_TOKENS[@]}"}; do
		a100_note "stripping ${s%%:*} ${s#*:}"
	done

	local -a expect_none=()
	if ! a100_grub_commit ${expect_none[@]+"${expect_none[@]}"}; then
		case ${A100_COMMIT_STAGE} in
		backup)
			a100_warn "cannot back up ${A100_GRUB_FILE}; refusing to modify it"
			;;
		write)
			a100_warn "writing ${A100_GRUB_FILE} failed; the original file is still in ${A100_LAST_BACKUP}"
			;;
		generate)
			a100_warn "${A100_BACKEND_TOOL} failed; ${A100_GRUB_FILE} restored from ${A100_LAST_BACKUP}"
			;;
		*)
			a100_warn "the regenerated ${A100_GRUB_CFG} still carries ${A100_TOKEN_PREFIX}* parameters; ${A100_GRUB_FILE} was restored from ${A100_LAST_BACKUP}"
			;;
		esac
		return 1
	fi

	a100_note "stripped from ${A100_GRUB_FILE} and ${A100_BACKEND_TOOL} regenerated ${A100_GRUB_CFG}; the original was backed up to ${A100_LAST_BACKUP}"
	return 0
}
