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

ccflags-y := -I$(src)/include -I$(src)/architecture -I$(src)/version -Wall -Wextra -Wno-error -Wno-unused-parameter -Wno-unused-function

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
	$(MAKE) -C /lib/modules/$(shell uname -r)/build M=$(CURDIR) modules

clean:
	$(MAKE) -C /lib/modules/$(shell uname -r)/build M=$(CURDIR) clean

install:
	$(MAKE) -C /lib/modules/$(shell uname -r)/build M=$(CURDIR) modules_install
	depmod -a

.PHONY: all clean install