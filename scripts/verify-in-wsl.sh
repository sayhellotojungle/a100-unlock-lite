#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Run the five checks that have to run on Linux, without a container and without
# root, in a Windows-host WSL distribution.
#
# This is the no-Docker sibling of scripts/build-in-docker.sh, for the machine
# where Docker is not available but WSL is. It covers the same ground the CI-style
# checks cover and nothing more:
#
#   1. the CLI suite            packaging/tests/test-a100-config.sh, fake root
#   2. the Kbuild object list   make check-kbuild
#   3. a real compile           make module, against distribution headers
#   4. shellcheck               every shell file the package ships
#   5. the parameter list       modinfo -p, against the count the docs quote
#
# What it does NOT prove: anything about hardware. Check 3 compiles the module
# against the headers named below, which are not necessarily the target's kernel
# (see KDIR), and checks 1 and 4 read a dmesg fixture rather than a ring buffer.
# A green run here means "this tree is internally consistent and compiles"; the
# verification matrix in AGENTS.md §3 still has to be run on the machine.
#
# Rootless by design: check-kbuild, the test suite and shellcheck need no
# privileges, and the module build only needs a readable kernel tree. The
# toolchain (make, shellcheck, linux-headers) is expected to already be present;
# see TOOLCHAIN below for where this script looks.
#
# Usage:
#   scripts/verify-in-wsl.sh                  # run all five checks
#   scripts/verify-in-wsl.sh --keep           # leave the working copy in place
#   KDIR=/usr/src/linux-headers-... \
#     scripts/verify-in-wsl.sh                # build against a specific tree
#
# Environment overrides:
#   KDIR       kernel build tree to compile against. Default: the newest
#              linux-headers-* found under TOOLCHAIN or /usr/src. Quote the
#              version in any report: a module built against 7.0 headers has not
#              been built against the 6.12 tree the target runs.
#   TOOLCHAIN  prefix holding usr/bin and usr/lib (default: $HOME/a100build/root,
#              for a toolchain unpacked with dpkg-deb -x and no sudo; /usr works
#              too on a machine where the packages are installed normally)
#   DST        where the working copy goes (default: $HOME/a100t)
#
# The copy matters twice over. Files in a Windows working tree carry CRLF because
# the repository is checked out with core.autocrlf=true, and bash reads a
# trailing CR as part of the line; and the exec bits do not survive the mount. So
# every file is normalised and the entry points are made executable here, in the
# copy, never in place.
set -u
set -o pipefail

B=${TOOLCHAIN:-$HOME/a100build/root}
DST=${DST:-$HOME/a100t}
SRC=$(cd "$(dirname "$0")/.." && pwd)
KEEP=${KEEP:-0}
[ "${1:-}" = --keep ] && KEEP=1

export PATH=$B/usr/bin:$PATH
# The checker itself is linked against libnuma, which an unpacked toolchain has
# to be pointed at explicitly; harmless when the library is already on the
# default path. (This comment must not start with the directive word, or the
# checker tries to parse it as one.)
export LD_LIBRARY_PATH=$B/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}

if [ -z "${KDIR:-}" ]; then
	# Two roots, two layouts: an unpacked toolchain puts headers under the prefix
	# given above, a normally installed one under /usr/src. Newest wins, by
	# version and not by byte: a plain sort would put 6.9 above 6.12.
	KDIR=$(find "$B" /usr/src -maxdepth 4 -type d -name 'linux-headers-*' 2>/dev/null |
		sort -V | tail -1)
fi

fail=0
step() { printf '\n############ %s\n' "$1"; }

if [ ! -d "$SRC/kernel/a100_unlock" ]; then
	echo "$SRC does not look like this repository" >&2
	exit 2
fi
if [ ! -d "$KDIR" ]; then
	echo "no kernel build tree found; set KDIR (looked under $B/usr/src and /usr/src)" >&2
	exit 2
fi

rm -rf "$DST"
cp -r "$SRC" "$DST" || exit 1
rm -rf "$DST/.git"
# Drop artifacts a previous run may have left in the source tree, including the
# build/kmod that scripts/build-in-docker.sh writes. cp carries mtimes, so a
# stale .ko would look up to date, make would compile nothing, and check 3 would
# report "artifact built" for a build that never ran.
find "$DST" \( -name '*.o' -o -name '*.ko' -o -name '*.mod' -o -name '*.mod.c' \) \
	-delete 2>/dev/null
rm -rf "$DST/build" "$DST/kernel/a100_unlock/.tmp_versions" \
	"$DST/kernel/a100_unlock/modules.order" \
	"$DST/kernel/a100_unlock/Module.symvers"
cd "$DST" || exit 1
while IFS= read -r f; do
	tr -d '\r' <"$f" >"$f.n" && mv "$f.n" "$f"
done < <(find . -type f)
chmod +x packaging/a100-config packaging/install.sh packaging/remove.sh \
	packaging/tests/*.sh scripts/*.sh 2>/dev/null

step "1/5 CLI test suite"
if bash packaging/tests/test-a100-config.sh >"$DST/.tests.log" 2>&1; then
	tail -1 "$DST/.tests.log"
else
	fail=1
	tail -30 "$DST/.tests.log"
fi

step "2/5 Kbuild object list"
if out=$(make check-kbuild 2>&1); then
	printf '%s\n' "$out" | tail -1
else
	fail=1
	printf '%s\n' "$out" | tail -10
fi

step "3/5 compile the module against $(basename "$KDIR")"
ARTIFACT=kernel/a100_unlock/a100_unlock.ko
if out=$(make module KDIR="$KDIR" 2>&1); then
	printf 'objects: %s\n' "$(printf '%s\n' "$out" | grep -c 'CC \[M\]')"
	# Two diagnostics are environment noise rather than source findings: these
	# headers were built by a different gcc, and BTF generation with a pahole that
	# is not the one used for the kernel. They are reported as noise and excluded
	# from the finding count, so a clean compile reads as zero, not as two.
	noise=$(printf '%s\n' "$out" | grep -E 'warning:|error:' |
		grep -c 'pahole\|compiler differs' || true)
	all=$(printf '%s\n' "$out" | grep -Ec 'warning:|error:' || true)
	printf 'source diagnostics: %s (plus %s environment notices: header tree and pahole were built with a different toolchain)\n' \
		"$((all - noise))" "$noise"
	printf '%s\n' "$out" | grep -E 'warning:|error:' |
		grep -v 'pahole\|compiler differs' | head -20
	if [ -f "$ARTIFACT" ]; then
		echo "artifact: $ARTIFACT built"
	else
		echo "no .ko produced: the build did not finish"
		fail=1
	fi
else
	fail=1
	printf '%s\n' "$out" | tail -40
fi

step "4/5 shellcheck"
# SC1091: the sourced library is found at run time, not by the checker.
# SC2034: globals the library exports for its callers. Only the shell files are
# handed over: the other four in packaging/boot are initramfs config fragments,
# and feeding a non-script to a shell checker invents findings.
out=$(shellcheck -s bash -S warning -x -e SC1091,SC2034 \
	packaging/a100-config packaging/lib/a100-common.sh packaging/tests/*.sh \
	packaging/install.sh packaging/remove.sh \
	packaging/boot/initramfs-tools-init-top scripts/*.sh 2>&1)
if [ -z "$out" ]; then
	echo "clean at severity=warning"
else
	fail=1
	printf '%s\n' "$out" | head -30
fi

step "5/5 module parameters"
# Against this build's own artifact, the same rule build-in-docker.sh follows: a
# stale .ko must never be able to answer this question.
n=0
if [ -f "${ARTIFACT:-}" ]; then
	n=$(modinfo -p "$ARTIFACT" 2>/dev/null | grep -c .)
fi
printf 'parameters: %s (docs quote 13)\n' "$n"
[ "$n" = 13 ] || fail=1

echo
if [ "$fail" = 0 ]; then
	echo "RESULT: all five checks passed against $(basename "$KDIR")"
else
	echo "RESULT: at least one check failed"
fi
[ "$KEEP" = 1 ] && echo "working copy left in $DST (--keep)"
exit "$fail"
