# SPDX-License-Identifier: GPL-2.0-only
#
# Top-level build and packaging entry points for a100-unlock.
#
# Targets:
#   module             build kernel/a100_unlock against $(KDIR)
#   clean              remove build/ and the kbuild artifacts
#   inputs             download the pinned NVIDIA inputs into $(INPUTS)
#   firmware           extract the GA100 firmware set into $(ASSETS)
#   install-dkms       stage the module source + dkms.conf for the dkms daemon
#   install-firmware   stage the extracted firmware and the NVIDIA license
#   install-initramfs  stage the modprobe.d and initramfs-generator drop-ins
#   install-licenses   stage licenses/ under /usr/share/licenses
#   install-config     stage the a100-config CLI and its shared shell library
#   dist               source tarball in build/dist
#
# Everything under install-* honours DESTDIR, so a package build can stage the
# tree without touching the running system. Run packaging/install.sh instead of
# these by hand for a normal machine.
# check-kbuild uses process substitution, which /bin/sh does not always have.
SHELL          := /bin/bash
VERSION        := $(shell cat VERSION)
NV             := 610.43.03
MODULE         := a100_unlock
PKG            := a100-unlock
PYTHON         ?= python3
DESTDIR        ?=
DISTDIR        ?= build/dist
KDIR           ?= /lib/modules/$(shell uname -r)/build
CACHE          ?= $(HOME)/.cache/a100-unlock
INPUTS         ?= $(CACHE)/inputs
ASSETS         ?= $(CACHE)/assets
DKMSDIR        ?= /usr/src/$(PKG)-$(VERSION)
FWDIR          ?= /usr/lib/firmware/$(PKG)/$(NV)
LICENSEDIR     ?= /usr/share/licenses/$(PKG)
BOOTDIR        ?= packaging/boot
# Source of the management CLI and the shell library it shares with the boot
# hooks; PKGDIR is packaging/, the parent of BOOTDIR's own subdirectory.
PKGDIR         ?= packaging
CLI            ?= a100-config
SHAREDIR       ?= /usr/share/$(PKG)

# What dkms needs to find in /usr/src. Wildcards on purpose: kernel/a100_unlock
# is being written in parallel, so the file set is still moving. The Kbuild
# object list, not this variable, decides what actually links.
#
# runtime/ is staged as its own directory: Kbuild links runtime/mclk.o,
# runtime/hbm.o, runtime/gate.o and runtime/link.o by that path, so flattening
# the files into the package root would leave the object list pointing at
# nothing and dkms would fail to build a module that compiles fine in-tree.
MODULE_FILES   := $(wildcard kernel/$(MODULE)/*.c) $(wildcard kernel/$(MODULE)/*.h) \
                  kernel/$(MODULE)/Kbuild kernel/$(MODULE)/Makefile kernel/$(MODULE)/dkms.conf
MODULE_RUNTIME := $(wildcard kernel/$(MODULE)/runtime/*.c) $(wildcard kernel/$(MODULE)/runtime/*.h)

# The GA100-only set produced by firmware/extract.py.
FIRMWARE_FILES := gsp_tu10x.bin gsp_boot_ga100.bin gsp_boot_desc_ga100.bin \
                  booter_load_ga100.bin falcon_loader.bin
LICENSES       := licenses/GPL-2.0.txt licenses/NVIDIA-MIT.txt licenses/CMP40HX-MIT.txt

TARBALL        := $(abspath $(DISTDIR))/$(PKG)-$(VERSION).tar.xz

.PHONY: all module clean inputs firmware install-dkms install-firmware \
        install-initramfs install-licenses install-config dist check-kbuild check-dkms-version

all: module

# Build the module for the running kernel. Override KDIR to build elsewhere,
# or use scripts/build-in-docker.sh when there is no Linux here at all.
module:
	$(MAKE) -C kernel/$(MODULE) KDIR="$(KDIR)"

clean:
	rm -rf $(DISTDIR)
	@if [ -e "$(KDIR)/Makefile" ]; then \
		$(MAKE) -C kernel/$(MODULE) KDIR="$(KDIR)" clean; \
	else \
		echo "no kernel build tree at $(KDIR); removing artifacts by hand"; \
		rm -f kernel/$(MODULE)/*.o kernel/$(MODULE)/*.ko kernel/$(MODULE)/*.mod \
			kernel/$(MODULE)/*.mod.c kernel/$(MODULE)/*.mod.o \
			kernel/$(MODULE)/modules.order kernel/$(MODULE)/Module.symvers; \
		rm -rf kernel/$(MODULE)/.tmp_versions kernel/$(MODULE)/.cache_tmp \
			kernel/$(MODULE)/.*.cmd; \
	fi

# The two NVIDIA inputs. Cached, and never executed.
inputs:
	$(PYTHON) firmware/fetch_artifacts.py $(INPUTS)

# GA100 firmware, extracted from the cached inputs into $(ASSETS).
firmware:
	$(PYTHON) firmware/extract.py --inputs $(INPUTS) --output $(ASSETS)

# Guard the two places the version is recorded.
check-dkms-version:
	@grep -qx 'PACKAGE_VERSION="$(VERSION)"' kernel/$(MODULE)/dkms.conf || { \
		echo "kernel/$(MODULE)/dkms.conf PACKAGE_VERSION disagrees with VERSION ($(VERSION))" >&2; \
		exit 1; }

# Report whether Kbuild's object list matches the .c files on disk. Reports the
# diff instead of failing while the module sources are still arriving; the
# build itself is the real gate. Needs bash for process substitution.
check-kbuild:
	@listed=$$(sed -e 's/[#].*//' kernel/$(MODULE)/Kbuild | tr ' \t' '\n' \
		| grep -E '^[A-Za-z0-9_]+\.o$$' | sed -e 's/[.]o$$//' \
		| grep -v '^$(MODULE)$$' | sort -u); \
	present=$$(for f in kernel/$(MODULE)/*.c; do [ -e "$$f" ] || continue; \
		basename "$$f" .c; done | sort -u); \
	echo "Kbuild objects : $$(printf '%s ' $$listed)"; \
	echo "Source files   : $$(printf '%s ' $$present)"; \
	missing=$$(comm -13 <(printf '%s\n' $$listed | sed -e '/^$$/d') \
		<(printf '%s\n' $$present | sed -e '/^$$/d') | tr '\n' ' '); \
	extra=$$(comm -23 <(printf '%s\n' $$listed | sed -e '/^$$/d') \
		<(printf '%s\n' $$present | sed -e '/^$$/d') | tr '\n' ' '); \
	if [ -z "$${missing}$${extra}" ]; then \
		echo "OK: Kbuild's a100_unlock-y matches kernel/$(MODULE)/*.c"; \
	else \
		[ -n "$$missing" ] && echo "MISSING FROM a100_unlock-y: $$missing"; \
		[ -n "$$extra" ] && echo "LISTED WITHOUT .c SOURCE: $$extra"; \
		exit 1; \
	fi

install-dkms: check-dkms-version
	install -d $(DESTDIR)$(DKMSDIR) $(DESTDIR)$(DKMSDIR)/runtime
	install -m644 $(MODULE_FILES) $(DESTDIR)$(DKMSDIR)/
	install -m644 $(MODULE_RUNTIME) $(DESTDIR)$(DKMSDIR)/runtime/

install-firmware:
	install -Dm644 -t $(DESTDIR)$(FWDIR) $(addprefix $(ASSETS)/,$(FIRMWARE_FILES))
	install -Dm644 $(ASSETS)/NVIDIA-LICENSE $(DESTDIR)$(LICENSEDIR)/NVIDIA-LICENSE
	install -Dm644 firmware/NOTICE.md $(DESTDIR)$(LICENSEDIR)/NOTICE.md

# Boot-time drop-ins. All three initramfs generators are staged; a distro that
# does not have one of them never reads its file.
install-initramfs:
	install -Dm644 $(BOOTDIR)/modprobe.conf $(DESTDIR)/etc/modprobe.d/$(PKG).conf
	install -Dm644 $(BOOTDIR)/dracut.conf $(DESTDIR)/usr/lib/dracut/dracut.conf.d/$(PKG).conf
	install -Dm644 $(BOOTDIR)/initramfs-tools.conf \
		$(DESTDIR)/usr/share/initramfs-tools/modules.d/$(PKG).conf
	install -Dm755 $(BOOTDIR)/initramfs-tools-init-top \
		$(DESTDIR)/usr/share/initramfs-tools/scripts/init-top/$(PKG)
	install -Dm644 $(BOOTDIR)/mkinitcpio.conf $(DESTDIR)/etc/mkinitcpio.conf.d/zz-$(PKG).conf

install-licenses:
	install -Dm644 -t $(DESTDIR)$(LICENSEDIR) $(LICENSES) licenses/README.md

# The operator-facing CLI and the shell library it (and, for the boot command
# line, remove.sh) sources. Staged with the rest of the plain file copies, so a
# machine can be armed from the source tree without a distro package in the way.
install-config:
	install -Dm755 -t $(DESTDIR)/usr/sbin $(PKGDIR)/$(CLI)
	install -Dm644 -t $(DESTDIR)$(SHAREDIR)/lib $(PKGDIR)/lib/a100-common.sh

# Source-only tarball, no build artifacts and no NVIDIA inputs inside. Built
# from the working tree rather than git archive, so it also works before the
# repository has its first commit.
dist:
	rm -rf $(DISTDIR)/$(PKG)-$(VERSION)
	mkdir -p $(DISTDIR)/$(PKG)-$(VERSION)
	tar -cf - --exclude=./build --exclude=./.git --exclude=__pycache__ \
		--exclude='*.pyc' -C $(CURDIR) . | \
		tar -xf - -C $(DISTDIR)/$(PKG)-$(VERSION)
	mkdir -p $(dir $(TARBALL))
	rm -f $(TARBALL)
	tar -cJf $(TARBALL) -C $(DISTDIR) $(PKG)-$(VERSION)
	rm -rf $(DISTDIR)/$(PKG)-$(VERSION)
	@ls -l $(TARBALL)
