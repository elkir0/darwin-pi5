SHELL := /bin/bash
.DEFAULT_GOAL := help

BOARD ?= pi5
XNU_VERSION ?= xnu-12377.121.6
KERNEL ?= build/kernel.development.bcm2712

# kexts/DtvGraphics, built and prelinked per ADR 0020 (scripts/build-kext.sh)
KERNEL_SYMBOLS ?= $(KERNEL).unstripped
COLLECTION ?=
KEXT_OUT ?= build/kexts/kernel.kext.macho
PRELINK_ARGS ?=

# the installer factory (docs/installer-factory.md): tools.installer kit
CROSS_COMPILE ?= aarch64-linux-gnu-
INSTALLER_ARGS ?=

.PHONY: help bootstrap check lint test fmt docs loader qemu testpayload xnu-fetch xnu-patches fetch-dtb refs netboot payload kext installer installer-loader clean

help:
	@echo "darwin-pi5"
	@echo "  make bootstrap      install host dependencies in .venv"
	@echo "  make check          lint + tests + docs + shell/C checks"
	@echo "  make loader         build bootloader/build/$(BOARD)/loader8.img"
	@echo "  make qemu           run a loader under QEMU (default BOARD=qemu-raspi4b;"
	@echo "                      BOARD=qemu-virt-dtb boots it the way the Pi firmware does)"
	@echo "  make testpayload    handoff test stub (BOARD=qemu-virt-dtb or pi5; VARIANT=probe,"
	@echo "                      gpu, or gpu-power [pi5 only]; see scripts/mktestpayload.sh)"
	@echo "  make docs           build the MkDocs site"
	@echo "  make xnu-fetch      fetch XNU $(XNU_VERSION) into third_party/xnu"
	@echo "  make xnu-patches    apply patches/ to third_party/xnu"
	@echo "  make payload        pack KERNEL into build/payload.bin"
	@echo "  make kext           build kexts/DtvGraphics and prelink it into a kernel (ADR 0020):"
	@echo "                      scripts/build-kext.sh with KERNEL, KERNEL_SYMBOLS, COLLECTION,"
	@echo "                      KEXT_OUT and PRELINK_ARGS -- the tools.prelink arguments of"
	@echo "                      the closure, starting with --, e.g."
	@echo "                      PRELINK_ARGS='-- --root com.apple.filesystems.hfs.kext --anchor 0xfffffff007c00000 --rewrite-pac'"
	@echo "  make installer      assemble dist/darwin-pi5-installer-VERSION.zip from the builds, or refuse"
	@echo "                      (INSTALLER_ARGS='--inputs FILE' says where they are; docs/installer-factory.md)"
	@echo "  make installer-loader  the loader of a disk, bootloader/build/installer/loader8.img"
	@echo "  make clean          remove build output"

bootstrap:
	./scripts/bootstrap.sh

check:
	./scripts/check.sh

lint:
	ruff check .
	ruff format --check .
	shellcheck scripts/*.sh
	clang-format --dry-run --Werror bootloader/src/*.c bootloader/include/*.h

test:
	pytest -q

fmt:
	ruff check --fix .
	ruff format .
	clang-format -i bootloader/src/*.c bootloader/include/*.h

docs:
	mkdocs build --strict

loader:
	$(MAKE) -C bootloader BOARD=$(BOARD)

qemu:
	# Only the qemu-* boards run under QEMU; any other BOARD value keeps the
	# default machine, as before this target took BOARD into account.
	./scripts/run-qemu.sh $(if $(filter qemu-%,$(BOARD)),$(BOARD),qemu-raspi4b)

testpayload:
	./scripts/mktestpayload.sh $(VARIANT)

xnu-fetch:
	./scripts/fetch-xnu.sh $(XNU_VERSION)

xnu-patches:
	./scripts/apply-patches.sh

fetch-dtb:
	./scripts/fetch-dtb.sh

refs:
	./scripts/fetch-refs.sh

payload:
	./scripts/mkpayload.sh $(KERNEL)

kext:
	scripts/build-kext.sh --kernel "$(KERNEL)" --kernel-symbols "$(KERNEL_SYMBOLS)" \
	    --collection "$(COLLECTION)" --output "$(KEXT_OUT)" $(PRELINK_ARGS)

netboot:
	./scripts/make-netboot-dir.sh

installer:
	python3 -m tools.installer kit $(INSTALLER_ARGS)

installer-loader:
	python3 -m tools.installer loader --out bootloader/build/installer/loader8.img \
	    --cross-compile "$(CROSS_COMPILE)"

clean:
	$(MAKE) -C bootloader clean
	rm -rf site .pytest_cache .ruff_cache .mypy_cache
