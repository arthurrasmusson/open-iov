obj-m += vgsp.o

vgsp-y := \
	main.o \
	mdev_compat.o \
	bar_init.o \
	bar_emulation.o \
	bar1_mmu.o \
	gsp_comm.o \
	gsp_emulation.o \
	gsp_rm_emulation.o \
	gsp_sema_service.o \
	gsp_display_engine.o \
	gsp_cuda_bridge.o \
	gsp_rpc_client.o \
	gsp_rpc_integration.o \
	memory.o \
	irq.o \
	migration.o \
	ioctl.o \
	firmware_analyzer.o \
	dynamic_rpc_dispatcher.o \
	gsp_phys_gpu.o \
	gsp_phys_boot.o \
	gsp_phys_vbios.o \
	gsp_phys_fwsec.o \
	gsp_phys_booter.o \
	gsp_phys_verbatim.o \
	architecture/architecture.o \
	version/version.o

KVER ?= $(shell uname -r)
KDIR ?= /lib/modules/$(KVER)/build

VGSP_DEBUG ?= 0
VGSP_NOVA_CORE ?= 1
VGSP_RUST ?= 0
VGSP_EXP_HOST_VIDEO ?= 0

ifeq ($(VGSP_NOVA_CORE),1)
vgsp-y += vgsp_nova_core.o
ccflags-y += -DCONFIG_VFIO_VGSP_NOVA_CORE=1
endif

ifeq ($(VGSP_RUST),1)
ifneq ($(KERNELRELEASE),)
	vgsp-y += rust/vgsp_rust_iso.o
ccflags-y += -DCONFIG_VFIO_VGSP_RUST=1
RUSTC ?= rustc
ifeq ($(ARCH),arm64)
_VGSP_RUST_TGT := $(shell $(RUSTC) --print target-list 2>/dev/null | grep -qx aarch64-unknown-none-softfloat && $(RUSTC) --target=aarch64-unknown-none-softfloat --print sysroot >/dev/null 2>&1 && echo --target=aarch64-unknown-none-softfloat)
_VGSP_RUST_FLAGS := $(_VGSP_RUST_TGT) --edition=2021 --crate-type=lib --emit=obj -O --cfg 'feature="kernel-obj"' -C panic=abort -C code-model=small -C relocation-model=pic -C target-feature=-neon
else
_VGSP_RUST_TGT := $(shell test -d "$$($(RUSTC) --print sysroot)/lib/rustlib/x86_64-unknown-none" && echo --target=x86_64-unknown-none)
_VGSP_RUST_FLAGS := $(_VGSP_RUST_TGT) --edition=2021 --crate-type=lib --emit=obj -O --cfg 'feature="kernel-obj"' -C panic=abort -C code-model=kernel -C relocation-model=static -C no-redzone=yes $(if $(_VGSP_RUST_TGT),,-C target-feature=-mmx,-sse,-sse2,-avx,-avx2)
endif
$(obj)/rust/vgsp_rust_iso.o: $(src)/rust/src/lib.rs $(src)/rust/src/rpc.rs $(src)/rust/src/gmmu.rs $(src)/rust/src/vram.rs $(src)/rust/src/nova_abi.rs FORCE
	@mkdir -p $(dir $@)
	$(RUSTC) $(_VGSP_RUST_FLAGS) -o $@ $(src)/rust/src/lib.rs
	@echo "cmd_$@ := $(RUSTC) $(_VGSP_RUST_FLAGS) -o $@ $(src)/rust/src/lib.rs" > $(dir $@).$(notdir $@).cmd
endif
endif

ifeq ($(VGSP_EXP_HOST_VIDEO),1)
vgsp-y += vgsp_host_video.o
ccflags-y += -DCONFIG_VFIO_VGSP_EXP_HOST_VIDEO=1
ifneq ($(wildcard $(KDIR)/include/linux/irqchip/irq-msi-lib.h),)
ccflags-y += -DVGSP_HAVE_MSI_PARENT_LIB=1
endif
ifneq ($(shell grep -q "(\*map_phys)" $(KDIR)/include/linux/dma-map-ops.h 2>/dev/null && echo 1),)
ccflags-y += -DVGSP_HAVE_DMA_MAP_PHYS=1
endif
endif

ccflags-y += -I$(src)/include -I$(src)/architecture -I$(src)/version -DVGSP_DEBUG=$(VGSP_DEBUG) -Wall -Wextra -Wno-error -Wno-unused-parameter -Wno-unused-function

# mdev dependencies
KBUILD_MODPOST_WARN := 1

# Use symbols from host nvidia.ko when the optional OpenRM submodule is built
_NV_SYMVERS := $(abspath $(src)/../nvidia-open-gpu-kernel-modules/kernel-open/Module.symvers)
ifneq ($(wildcard $(_NV_SYMVERS)),)
KBUILD_EXTRA_SYMBOLS := $(_NV_SYMVERS)
endif

# Use $(CURDIR), NOT $(PWD): when invoked via the top-level Makefile
# (make -C kernel), $(PWD) still points at the caller's directory and kbuild
# silently builds nothing (the "stale .ko" trap).
all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

install:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules_install
	depmod -a $(KVER)

# Verify release builds (VGSP_DEBUG=0) strip arbitrary guest memory, fault
# injection, and diagnostic debugfs/module_param attack surfaces.
elf-audit: vgsp.ko
	@echo "Auditing vgsp.ko (VGSP_DEBUG=$(VGSP_DEBUG))..."
	@if [ "$(VGSP_DEBUG)" != "0" ]; then \
		echo "SKIP: elf-audit enforces release surface (VGSP_DEBUG=0)"; \
	else \
		BAD=$$(strings vgsp.ko | grep -E '^(parm=)?(poke_guest|dump_guest|scan_guest_ram|scan_vidmem|scan_seq|shadow_dump|shadow_scan|poke_fill|poke_vidmem|fill_vidmem|dump_vidmem|dump_bar0|scan_bar0|gsp_phys_fault_inject|grfaultpoke|oserrlog|inject_irq|rmpost|vgsp-vdisp|gsp-phys-va-read|gsp-phys-pgraph-rw|gsp-phys-gr-raw|gsp-phys-gr-override|gsp-phys-mme-dump|gsp-phys-ds-spy|gsp-phys-ctx-read|gsp-phys-ctx-dump|gsp-phys-pbdma|gsp-phys-userd-set)(:|$$)' | sort -u); \
		if [ -n "$$BAD" ]; then \
			echo "ELF AUDIT FAIL: forbidden debug hooks present in release vgsp.ko:"; \
			echo "$$BAD"; \
			exit 1; \
		fi; \
		NPARAMS=$$(modinfo -p vgsp.ko | wc -l); \
		echo "ELF AUDIT PASS: 0 forbidden debug hooks, $$NPARAMS operational module_params"; \
	fi

.PHONY: all clean install elf-audit