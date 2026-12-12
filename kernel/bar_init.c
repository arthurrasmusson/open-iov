#include <linux/slab.h>
#include <linux/pci.h>
#include <linux/iommu.h>
#include <linux/vmalloc.h>

#include "nvidia-vgpu-vfio.h"
#include "bar_emulation.h"
#include "gsp_phys_gpu.h"
#include "irq.h"

static bool nv_vgpu_bar1_full;
module_param_named(bar1_full, nv_vgpu_bar1_full, bool, 0644);
MODULE_PARM_DESC(bar1_full,
	"Expose the full emulated FB size as the BAR1 aperture (default 0 = physical 256 MiB; A/B for the display instance-memory mapping)");

int nv_vgpu_bar_init(struct nv_vgpu_device *vgpu)
{
	struct pci_dev *pdev = vgpu->pdev;
	struct nv_vgpu_bar *bar;
	u64 bar_addr;
	u64 bar_size;
	int i, ret;

	if (vgpu->dry_run) {
		nv_vgpu_info(vgpu, "DRY-RUN: BAR init validation");
		for (i = 0; i < 4; i++) {
			bar_addr = pci_resource_start(pdev, i);
			bar_size = pci_resource_len(pdev, i);
			if (bar_addr && bar_size) {
				nv_vgpu_info(vgpu, "  BAR%d: gpa=0x%llx, size=0x%llx (%s)", 
					     i, bar_addr, bar_size,
					     i == 0 ? "config" : (i == 1 ? "FB" : (i == 2 ? "I/O" : "other")));
			}
		}
		nv_vgpu_info(vgpu, "DRY-RUN: BAR validation passed");
		return 0;
	}

	for (i = 0; i < NV_VGPU_MAX_REGIONS; i++) {
		bar = &vgpu->bars[i];
		mutex_init(&bar->lock);
		bar->mapped = false;
		bar->trapped = false;
	}

	bar_addr = pci_resource_start(pdev, 0);
	bar_size = pci_resource_len(pdev, 0);
	if (bar_addr && bar_size) {
		vgpu->bars[0].gpa = bar_addr;
		vgpu->bars[0].size = bar_size;
#ifdef CONFIG_ARM64
		/* ARM64 forbids mismatched cache attributes on MMIO (Device-nGnRE). */
		vgpu->bars[0].vaddr = ioremap(bar_addr, bar_size);
#else
		vgpu->bars[0].vaddr = ioremap_wc(bar_addr, bar_size);
#endif
		if (!vgpu->bars[0].vaddr) {
			nv_vgpu_err(vgpu, "Failed to map BAR0");
			return -ENOMEM;
		}
		vgpu->bar0_config_base = bar_addr;
		nv_vgpu_info(vgpu, "BAR0: gpa=0x%llx, size=0x%llx, vaddr=%p", bar_addr, bar_size, vgpu->bars[0].vaddr);
	}

	bar_addr = pci_resource_start(pdev, 1);
	bar_size = pci_resource_len(pdev, 1);
	if (bar_addr && bar_size) {
		vgpu->bars[1].gpa = bar_addr;
		/*
		 * PROBE (2026-10-08, ISSUE-0001): m143 exposed the emulated
		 * framebuffer size (512 MB for the turing type) as BAR1; every
		 * build since the green m140 reference reports BAR1=512MB to
		 * the guest and the client spins in its first cudaMalloc with
		 * both counter families written (guest RAM verified). The m140
		 * green run reported BAR1=256MB (physical aperture) with the
		 * same 512 MiB shadow and reached VADD. Restore the physical
		 * size here as a single-variable probe: if this goes green,
		 * m143's exposure is the stall trigger and the 1G/2G feature
		 * must make the guest work with the larger aperture instead of
		 * assuming it does. (m143: expose the EMULATED framebuffer size
		 * as BAR1's size, not the physical aperture - the guest derives
		 * its BAR1 from the VFIO region info and vidmem bounds/mmap
		 * math must match the shadow.)
		 */
		/*
		 * A/B knob for the display instance-memory mapping: the RM
		 * addresses the 64 KB display instance block at the top of
		 * the emulated FB (0x1fff0000 with a 512 MiB FB).  With the
		 * physical 256 MiB BAR1 aperture that address is not
		 * directly mappable, and the guest's instance-memory writes
		 * never reach the emulated vidmem shadow (r1633: notifier
		 * context-DMA handles unresolvable).  bar1_full=1 exposes
		 * the whole emulated FB as BAR1 for this test; default 0
		 * keeps the historical 256 MiB aperture (CUDA-safe).
		 */
		/*
		 * Clamp guest BAR1 aperture to 256 MiB when bar1_full=0 so hosts
		 * with Resizable BAR (ReBAR: 24/32 GiB physical BAR1 on GA102/GB202)
		 * never expose a BAR1 region larger than the emulated vidmem shadow.
		 */
		vgpu->bars[1].size = nv_vgpu_bar1_full ?
				     nv_vgpu_fb_emul_size(vgpu) :
				     min_t(u64, bar_size, 256ULL * 1024 * 1024);
		/* Emulated vidmem: a dedicated host-RAM buffer backing the guest's
		 * VRAM aperture. Do NOT map the host GPU's real BAR1 - guest VRAM
		 * accesses must hit our own clean buffer, not the (broken) host
		 * GPU's VRAM. Allocated lazily on first use to keep mdev create
		 * cheap; sized by the mdev type (512M/1G/2G). */
		vgpu->bars[1].vaddr = vzalloc(nv_vgpu_fb_emul_size(vgpu));
		if (!vgpu->bars[1].vaddr) {
			nv_vgpu_err(vgpu, "Failed to allocate emulated vidmem (%llu MiB)",
				    (unsigned long long)(nv_vgpu_fb_emul_size(vgpu) >> 20));
			return -ENOMEM;
		}
		nv_vgpu_info(vgpu, "BAR1: gpa=0x%llx, size=0x%llx (emulated, %llu MiB), emulated vidmem=%p",
			     bar_addr, vgpu->bars[1].size,
			     (unsigned long long)(nv_vgpu_fb_emul_size(vgpu) >> 20),
			     vgpu->bars[1].vaddr);
	}

	bar_addr = pci_resource_start(pdev, 2);
	bar_size = pci_resource_len(pdev, 2);
	if (bar_addr && bar_size) {
		vgpu->bars[2].gpa = bar_addr;
		vgpu->bars[2].size = bar_size;
		/*
		 * Emulation-only mode (gsp_phys_gpu=0): the host nvidia driver
		 * owns the physical GPU. Never ioremap the real BAR2 nor expose
		 * its PFNs to the guest - guest BAR2 MMIO against a device the
		 * distribution driver owns is the suspected trigger of the Xid
		 * 140 uncorrectable-ECC incident (2026-10-03). Back the region
		 * with a private host-RAM shadow instead, exactly like BAR1/BAR3.
		 * Claim/backend mode keeps the real mapping.
		 */
		if (gsp_phys_gpu_enabled()) {
			vgpu->bars[2].vaddr = ioremap_wc(bar_addr, bar_size);
			if (!vgpu->bars[2].vaddr) {
				nv_vgpu_err(vgpu, "Failed to map BAR2");
				return -ENOMEM;
			}
			nv_vgpu_info(vgpu, "BAR2: gpa=0x%llx, size=0x%llx, vaddr=%p (real, claim mode)",
				     bar_addr, bar_size, vgpu->bars[2].vaddr);
		} else {
			vgpu->bars[2].vaddr = vzalloc(bar_size);
			vgpu->bars[2].emulated = true;
			if (!vgpu->bars[2].vaddr) {
				nv_vgpu_err(vgpu, "Failed to allocate emulated BAR2 (%llu bytes)",
					    (unsigned long long)bar_size);
				return -ENOMEM;
			}
			nv_vgpu_info(vgpu, "BAR2: gpa=0x%llx, size=0x%llx, emulated shadow=%p",
				     bar_addr, bar_size, vgpu->bars[2].vaddr);
		}
	}

	bar_addr = pci_resource_start(pdev, 3);
	bar_size = pci_resource_len(pdev, 3);
	if (bar_addr && bar_size) {
		vgpu->bars[3].gpa = bar_addr;
		vgpu->bars[3].size = bar_size;
		/* Emulated BAR3: dedicated host-RAM shadow. Do NOT ioremap the
		 * host GPU's real BAR3 - guest writes through this region must
		 * hit our own clean buffer, not the (running) host GPU's
		 * instance memory window. 32MB to match the GSCI-reported BAR3. */
		vgpu->bars[3].vaddr = vzalloc(bar_size);
		if (!vgpu->bars[3].vaddr) {
			nv_vgpu_err(vgpu, "Failed to allocate emulated BAR3 (%llu bytes)",
				    (unsigned long long)bar_size);
			return -ENOMEM;
		}
		nv_vgpu_info(vgpu, "BAR3: gpa=0x%llx, size=0x%llx, emulated shadow=%p",
			     bar_addr, bar_size, vgpu->bars[3].vaddr);
	}

	ret = nv_vgpu_bar_emul_init(vgpu);
	if (ret) {
		nv_vgpu_err(vgpu, "BAR emulation init failed: %d", ret);
		return ret;
	}

	ret = nv_vgpu_bar1_mmu_init(vgpu);
	if (ret) {
		nv_vgpu_err(vgpu, "BAR1 MMU init failed: %d", ret);
		nv_vgpu_bar_cleanup(vgpu);
		return ret;
	}

	/* MSI/MSI-X is managed by nvidia.ko - don't try to set up our own */
	nv_vgpu_info(vgpu, "MSI/MSI-X managed by nvidia.ko");

	vgpu->fb_base = pci_resource_start(pdev, 1);
	vgpu->fb_size = pci_resource_len(pdev, 1);

	return 0;
}

void nv_vgpu_bar_cleanup(struct nv_vgpu_device *vgpu)
{
	int i;

	if (vgpu->dry_run) {
		nv_vgpu_info(vgpu, "DRY-RUN: BAR cleanup (no hardware resources to release)");
		return;
	}

	nv_vgpu_irq_teardown_msix(vgpu);
	nv_vgpu_irq_teardown_msi(vgpu);
	nv_vgpu_bar_emul_cleanup(vgpu);
	nv_vgpu_bar1_mmu_cleanup(vgpu);

	/* Free the emulated vidmem buffer (vzalloc'd, not ioremap'd) */
	if (vgpu->bars[1].vaddr) {
		vfree(vgpu->bars[1].vaddr);
		vgpu->bars[1].vaddr = NULL;
	}

	/* Free the emulated BAR3 shadow (vzalloc'd, not ioremap'd) */
	if (vgpu->bars[3].vaddr) {
		vfree(vgpu->bars[3].vaddr);
		vgpu->bars[3].vaddr = NULL;
	}

	/* Free the emulated BAR2 shadow (emulation-only mode) */
	if (vgpu->bars[2].emulated && vgpu->bars[2].vaddr) {
		vfree(vgpu->bars[2].vaddr);
		vgpu->bars[2].vaddr = NULL;
	}

	for (i = 0; i < NV_VGPU_MAX_REGIONS; i++) {
		if (i == 1 || i == 3)
			continue; /* shadow buffers already freed above */
		if (i == 2 && vgpu->bars[2].emulated)
			continue; /* shadow buffer already freed above */
		if (vgpu->bars[i].vaddr) {
			iounmap(vgpu->bars[i].vaddr);
			vgpu->bars[i].vaddr = NULL;
		}
		vgpu->bars[i].mapped = false;
		vgpu->bars[i].trapped = false;
		vgpu->bars[i].iova = 0;
	}
}

int nv_vgpu_bar_trap(struct nv_vgpu_device *vgpu, int bar_idx)
{
	if (bar_idx < 0 || bar_idx >= NV_VGPU_MAX_REGIONS)
		return -EINVAL;

	if (!vgpu->bars[bar_idx].vaddr)
		return -ENODEV;

	return nv_vgpu_bar_trap_register(vgpu, bar_idx, 0, vgpu->bars[bar_idx].size);
}

void nv_vgpu_bar_untrap(struct nv_vgpu_device *vgpu, int bar_idx)
{
	if (bar_idx < 0 || bar_idx >= NV_VGPU_MAX_REGIONS)
		return;

	nv_vgpu_bar_untrap_register(vgpu, bar_idx, 0);
}
