/*
 * Real-GSP boot bring-up stage 3b: boot-argument allocation and WPR layout.
 *
 * A real GSP boot needs three host-DMA pages - the WPR metadata the booter
 * consumes, the libos init arguments, and the GSP/bootloader arguments - plus
 * the video-memory layout recorded in that metadata. This file mirrors the
 * layout computation the distribution driver performs for Turing, fills the
 * 256-byte WprMeta structure and logs every field.
 *
 * Stage 3b writes nothing to the device: the only device access is a
 * read-only sample of the video-memory-size register in BAR0; the metadata
 * page is filled in host memory only. Disabled by default (gsp_phys_layout=N);
 * claim must be enabled too (gsp_phys_gpu=1).
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/pci.h>
#include <linux/dma-mapping.h>
#include <linux/slab.h>
#include <linux/limits.h>
#include <linux/io.h>

#include "gsp_phys_boot.h"
#include "gsp_phys_booter.h"

static bool gsp_phys_layout_param;
module_param_named(gsp_phys_layout, gsp_phys_layout_param, bool, 0644);
MODULE_PARM_DESC(gsp_phys_layout,
		 "Allocate the GSP boot-argument pages and compute/log the WPR/FB layout on the claimed GPU (default 0, no device writes)");

bool gsp_phys_layout_enabled(void)
{
	return gsp_phys_layout_param;
}

/* Boot-argument allocation sizes (mirror of the reference allocator). */
#define GSP_PHYS_PAGE_SIZE		0x1000
#define GSP_PHYS_LIBOS_ARGS_SIZE	0x1000
#define GSP_PHYS_GSP_ARGS_SIZE		0x1000

/*
 * The boot binary ("bootloader"/SK ucode) is not a section of the staged
 * .fwimage; the distribution driver carries it as compiled-in bindata. The
 * Turing boot ucode image is 4 KB, but the staged image cannot confirm the
 * exact size, so this stays a clearly-named stub used for layout only.
 */
#define GSP_PHYS_BOOTLOADER_SIZE_STUB	0x1000

/* Turing-era layout constants (HAL values for TU102..AD10x). */
#define GSP_PHYS_FRTS_SIZE		(0x100 * 0x1000)
#define GSP_PHYS_WPR_END_ALIGN		0x20000
#define GSP_PHYS_BOOTBIN_ALIGN		0x1000
#define GSP_PHYS_FW_ALIGN		0x10000
#define GSP_PHYS_MB			(1ULL << 20)
#define GSP_PHYS_PRAMIN_SIZE		(1 * GSP_PHYS_MB)
#define GSP_PHYS_NON_WPR_HEAP_SIZE	(1 * GSP_PHYS_MB)
#define GSP_PHYS_FW_HEAP_OS_CARVEOUT	0
#define GSP_PHYS_FW_HEAP_BASE_RM_SIZE	(8 * GSP_PHYS_MB)
#define GSP_PHYS_FW_HEAP_PER_GB_FB	(96 * 1024)
#define GSP_PHYS_FW_HEAP_CLIENT_ALLOC	((48 * 1024) * 2048)
#define GSP_PHYS_FW_HEAP_MIN_MB		64
#define GSP_PHYS_FW_HEAP_MAX_MB		256
#define GSP_PHYS_PRESCRUBBED_TOP_FB	(256 * GSP_PHYS_MB)

/*
 * Video-memory size register in the PFB PRI MMU block (read-only). The VBIOS
 * devinit programs the lower bound of the usable local-memory range before
 * the driver runs: a 6-bit mantissa in bits 9:4 scaled by 2^(scale+20), with
 * the ECC carve-out reported in bit 30.
 */
#define GSP_PHYS_FB_LOCAL_MEMORY_RANGE	0x00100ce0
#define GSP_PHYS_FB_LOWER_SCALE		0x0000000f
#define GSP_PHYS_FB_LOWER_SCALE_SHIFT	0
#define GSP_PHYS_FB_LOWER_MAG		0x000003f0
#define GSP_PHYS_FB_LOWER_MAG_SHIFT	4
#define GSP_PHYS_FB_ECC_MODE		BIT(30)
#define GSP_PHYS_FB_SIZE_MIN		(256 * GSP_PHYS_MB)
#define GSP_PHYS_FB_SIZE_MAX		(64ULL << 30)

#define GSP_PHYS_WPR_META_MAGIC		0xdc3aae21371a60b3ULL
#define GSP_PHYS_WPR_META_REVISION	1
#define GSP_PHYS_WPR_META_FLAG_CLOCK_BOOST	(1U << 0)

/*
 * GspFwWprMeta, the 256-byte handoff structure the booter consumes from the
 * WPR metadata page. Field order and offsets follow the driver ABI (magic at
 * 0, revision at 8, layout fields from 88, verified at 248); the two unions
 * alias signature/free-list and partition/crash-queue members respectively.
 */
struct gsp_phys_wpr_meta {
	__u64 magic;
	__u64 revision;
	__u64 sysmem_addr_of_radix3_elf;
	__u64 size_of_radix3_elf;
	__u64 sysmem_addr_of_bootloader;
	__u64 size_of_bootloader;
	__u64 bootloader_code_offset;
	__u64 bootloader_data_offset;
	__u64 bootloader_manifest_offset;
	union {
		struct {
			__u64 sysmem_addr_of_signature;
			__u64 size_of_signature;
		};
		struct {
			__u32 gsp_fw_heap_free_list_wpr_offset;
			__u32 unused0;
			__u64 unused1;
		};
	};
	__u64 gsp_fw_rsvd_start;
	__u64 non_wpr_heap_offset;
	__u64 non_wpr_heap_size;
	__u64 gsp_fw_wpr_start;
	__u64 gsp_fw_heap_offset;
	__u64 gsp_fw_heap_size;
	__u64 gsp_fw_offset;
	__u64 boot_bin_offset;
	__u64 frts_offset;
	__u64 frts_size;
	__u64 gsp_fw_wpr_end;
	__u64 fb_size;
	__u64 vga_workspace_offset;
	__u64 vga_workspace_size;
	__u64 boot_count;
	union {
		struct {
			__u64 partition_rpc_addr;
			__u16 partition_rpc_request_offset;
			__u16 partition_rpc_reply_offset;
			__u32 elf_code_offset;
			__u32 elf_data_offset;
			__u32 elf_code_size;
			__u32 elf_data_size;
			__u32 ls_ucode_version;
		};
		struct {
			__u32 partition_rpc_padding[4];
			__u64 sysmem_addr_of_crash_report_queue;
			__u32 size_of_crash_report_queue;
			__u32 ls_ucode_version_padding[1];
		};
	};
	__u8 gsp_fw_heap_vf_partition_count;
	__u8 flags;
	__u8 padding[2];
	__u32 pmu_reserved_size;
	__u64 verified;
};

static u64 gsp_phys_align_down(u64 value, u64 align)
{
	return value & ~(align - 1);
}

static u64 gsp_phys_align_up(u64 value, u64 align)
{
	return (value + align - 1) & ~(align - 1);
}

/*
 * Decode the real usable FB size from the VBIOS-programmed local-memory-range
 * register: mantissa (bits 9:4) << (scale (bits 3:0) + 20), reduced by 1/16
 * when ECC is enabled (bit 30). Read-only. Returns 0 with the decoded byte
 * size, or a negative error when the register decodes to zero or garbage -
 * the caller must fail the layout, never fall back to the BAR1 aperture.
 */
static int gsp_phys_fb_size_decode(void __iomem *bar0, u64 fw_image_size,
				   u64 *out_fb_size)
{
	u32 reg, mag, scale;
	bool ecc;
	u64 fb_size;

	reg = readl(bar0 + GSP_PHYS_FB_LOCAL_MEMORY_RANGE);
	mag = (reg & GSP_PHYS_FB_LOWER_MAG) >> GSP_PHYS_FB_LOWER_MAG_SHIFT;
	scale = (reg & GSP_PHYS_FB_LOWER_SCALE) >> GSP_PHYS_FB_LOWER_SCALE_SHIFT;
	ecc = !!(reg & GSP_PHYS_FB_ECC_MODE);

	fb_size = (u64)mag << (scale + 20);
	if (ecc)
		fb_size = fb_size / 16 * 15;

	pr_info("vgsp-boot: FB size register[0x%06x]=0x%08x lowerMag=%u lowerScale=%u ecc=%u -> real usable FB size 0x%llx (%llu GiB)\n",
		GSP_PHYS_FB_LOCAL_MEMORY_RANGE, reg, mag, scale,
		(unsigned int)ecc, fb_size, fb_size >> 30);

	if (!mag || !fb_size) {
		pr_err("vgsp-boot: FB size register decodes to zero (reg=0x%08x mag=%u scale=%u); refusing layout\n",
		       reg, mag, scale);
		return -EINVAL;
	}
	if (fb_size < GSP_PHYS_FB_SIZE_MIN || fb_size > GSP_PHYS_FB_SIZE_MAX) {
		pr_err("vgsp-boot: decoded real FB size 0x%llx outside sane range [0x%llx..0x%llx]; refusing layout\n",
		       fb_size, (u64)GSP_PHYS_FB_SIZE_MIN,
		       (u64)GSP_PHYS_FB_SIZE_MAX);
		return -ERANGE;
	}
	if (!IS_ALIGNED(fb_size, GSP_PHYS_PAGE_SIZE)) {
		pr_err("vgsp-boot: decoded real FB size 0x%llx is not page-aligned; refusing layout\n",
		       fb_size);
		return -ERANGE;
	}
	if (fw_image_size && fb_size <= fw_image_size) {
		pr_err("vgsp-boot: decoded real FB size 0x%llx does not fit the staged GSP-RM image (0x%llx); refusing layout\n",
		       fb_size, fw_image_size);
		return -ERANGE;
	}

	*out_fb_size = fb_size;
	return 0;
}

/*
 * GSP FW (WPR) heap size for a bare-metal Turing part. Ported from the
 * reference: a base RM reservation, a per-GB-of-FB term, and a client-channel
 * allocation term, clamped to the architecture min/max and to the pre-scrubbed
 * top of FB (Turing has no scrubber ucode, so the heap must fit there).
 */
static u64 gsp_phys_fw_heap_size(u64 fb_size, u64 anterior, u64 posterior)
{
	const u64 fb_size_gb = gsp_phys_align_up(fb_size, 1ULL << 30) >> 30;
	u64 max_scrubbed_mb = U32_MAX;
	u64 heap;

	if (anterior + posterior < GSP_PHYS_PRESCRUBBED_TOP_FB)
		max_scrubbed_mb = (GSP_PHYS_PRESCRUBBED_TOP_FB -
				   anterior - posterior) >> 20;

	heap = GSP_PHYS_FW_HEAP_OS_CARVEOUT +
	       GSP_PHYS_FW_HEAP_BASE_RM_SIZE +
	       gsp_phys_align_up(GSP_PHYS_FW_HEAP_PER_GB_FB * fb_size_gb,
				 GSP_PHYS_MB) +
	       gsp_phys_align_up((u64)GSP_PHYS_FW_HEAP_CLIENT_ALLOC,
				 GSP_PHYS_MB);

	heap = max(heap, (u64)GSP_PHYS_FW_HEAP_MIN_MB * GSP_PHYS_MB);
	heap = min(heap, min((u64)GSP_PHYS_FW_HEAP_MAX_MB,
			     max_scrubbed_mb) * GSP_PHYS_MB);
	return heap;
}

static bool gsp_phys_wpr_layout_valid(const struct gsp_phys_wpr_meta *m)
{
	return m->frts_size <= m->gsp_fw_wpr_end &&
	       m->gsp_fw_offset < m->boot_bin_offset &&
	       m->boot_bin_offset < m->frts_offset &&
	       m->frts_offset < m->gsp_fw_wpr_end &&
	       m->gsp_fw_wpr_end <= m->vga_workspace_offset &&
	       m->gsp_fw_wpr_start < m->gsp_fw_heap_offset &&
	       m->non_wpr_heap_offset < m->gsp_fw_wpr_start &&
	       m->gsp_fw_rsvd_start == m->non_wpr_heap_offset &&
	       m->gsp_fw_offset > 0 &&
	       m->non_wpr_heap_offset > 0;
}

static void gsp_phys_wpr_meta_dump(const struct gsp_phys_wpr_meta *m)
{
	pr_info("vgsp-boot: GspFwWprMeta sizeof=%zu (must be 256) magic=0x%llx revision=%llu flags=0x%x\n",
		sizeof(*m), (u64)m->magic, (u64)m->revision, m->flags);
	pr_info("vgsp-boot:   fbSize=0x%llx vgaWorkspace=0x%llx - 0x%llx (0x%llx)\n",
		m->fb_size, m->vga_workspace_offset,
		m->vga_workspace_offset + m->vga_workspace_size - 1,
		m->vga_workspace_size);
	pr_info("vgsp-boot:   gspFwRsvdStart=0x%llx\n", m->gsp_fw_rsvd_start);
	pr_info("vgsp-boot:   nonWprHeap=0x%llx - 0x%llx (0x%llx)\n",
		m->non_wpr_heap_offset,
		m->non_wpr_heap_offset + m->non_wpr_heap_size - 1,
		m->non_wpr_heap_size);
	pr_info("vgsp-boot:   gspFwWprStart=0x%llx\n", m->gsp_fw_wpr_start);
	pr_info("vgsp-boot:   gspFwHeap=0x%llx - 0x%llx (0x%llx)\n",
		m->gsp_fw_heap_offset,
		m->gsp_fw_heap_offset + m->gsp_fw_heap_size - 1,
		m->gsp_fw_heap_size);
	pr_info("vgsp-boot:   gspFwOffset=0x%llx - 0x%llx (0x%llx)\n",
		m->gsp_fw_offset, m->gsp_fw_offset + m->size_of_radix3_elf - 1,
		m->size_of_radix3_elf);
	pr_info("vgsp-boot:   bootBinOffset=0x%llx - 0x%llx (0x%llx)\n",
		m->boot_bin_offset,
		m->boot_bin_offset + m->size_of_bootloader - 1,
		m->size_of_bootloader);
	pr_info("vgsp-boot:   frtsOffset=0x%llx - 0x%llx (0x%llx)\n",
		m->frts_offset, m->frts_offset + m->frts_size - 1, m->frts_size);
	pr_info("vgsp-boot:   gspFwWprEnd=0x%llx bootCount=%llu verified=%llu\n",
		m->gsp_fw_wpr_end, (u64)m->boot_count, (u64)m->verified);
	pr_info("vgsp-boot:   stubs: sysmemAddrOfRadix3Elf/Bootloader/Signature=0 crashReportQueue=0 (image not staged in 3b), bootloader offsets=0\n");
}

/*
 * Stage 3b entry: allocate the boot-argument pages on the claimed device and
 * compute/record the WPR layout in the metadata page. No device writes.
 */
int gsp_phys_boot_layout_init(struct gsp_phys_boot *boot, struct pci_dev *pdev,
			      void __iomem *bar0, u64 fw_image_size,
			      resource_size_t bar1_len)
{
	struct gsp_phys_wpr_meta *meta;
	u64 usable_fb_size;
	u64 vbios_reserved_offset;
	u64 non_wpr_heap_size, wpr_meta_size;
	u64 pre_wpr_heap, post_wpr_heap, wpr_heap_size;
	int ret;

	/*
	 * gsp_phys_boot/gsp_phys_boot_dryrun force the layout stage (the boot
	 * path cannot stage the boot images without the argument pages and the
	 * computed WPR layout); gsp_phys_layout keeps its standalone meaning.
	 */
	if ((!gsp_phys_layout_enabled() && !gsp_phys_boot_requested()) ||
	    boot->initialized)
		return 0;
	if (!pdev || !bar0 || !fw_image_size)
		return -EINVAL;

	BUILD_BUG_ON(sizeof(struct gsp_phys_wpr_meta) != 256);

	pr_info("vgsp-boot: stage 3b layout+allocation on %s (BAR0 read-only, no device writes)\n",
		pci_name(pdev));

	ret = gsp_phys_fb_size_decode(bar0, fw_image_size, &usable_fb_size);
	if (ret)
		return ret;

	pr_info("vgsp-boot: real FB size = 0x%llx (%llu GiB), replacing the BAR1-aperture approximation\n",
		usable_fb_size, usable_fb_size >> 30);
	pr_info("vgsp-boot: BAR1 aperture = 0x%llx (%llu MiB); decoded real FB size difference %+lld bytes\n",
		(u64)bar1_len, (u64)bar1_len >> 20,
		(long long)((s64)usable_fb_size - (s64)bar1_len));
	pr_info("vgsp-boot: staged GSP-RM image (.fwimage) size = 0x%llx\n",
		fw_image_size);
	pr_info("vgsp-boot: stub: boot binary size assumed 0x%x (boot ucode is compiled-in bindata, not a .fwimage section)\n",
		GSP_PHYS_BOOTLOADER_SIZE_STUB);
	pr_info("vgsp-boot: wprEndMargin=0 (reference normal first-boot path; no override/retry margin)\n");

	boot->wpr_meta_size = GSP_PHYS_PAGE_SIZE;
	boot->wpr_meta_va = dma_alloc_coherent(&pdev->dev, boot->wpr_meta_size,
					       &boot->wpr_meta_dma, GFP_KERNEL);
	if (!boot->wpr_meta_va) {
		pr_err("vgsp-boot: WPR meta page allocation failed\n");
		ret = -ENOMEM;
		goto err;
	}
	boot->libos_args_size = GSP_PHYS_LIBOS_ARGS_SIZE;
	boot->libos_args_va = dma_alloc_coherent(&pdev->dev, boot->libos_args_size,
						 &boot->libos_args_dma, GFP_KERNEL);
	if (!boot->libos_args_va) {
		pr_err("vgsp-boot: libos init arguments allocation failed\n");
		ret = -ENOMEM;
		goto err;
	}
	boot->gsp_args_size = GSP_PHYS_GSP_ARGS_SIZE;
	boot->gsp_args_va = dma_alloc_coherent(&pdev->dev, boot->gsp_args_size,
					       &boot->gsp_args_dma, GFP_KERNEL);
	if (!boot->gsp_args_va) {
		pr_err("vgsp-boot: GSP/bootloader arguments allocation failed\n");
		ret = -ENOMEM;
		goto err;
	}

	pr_info("vgsp-boot: WPR meta page 0x%zx bytes dma=0x%llx va=%p (coherent/uncached, zeroed)\n",
		boot->wpr_meta_size, (u64)boot->wpr_meta_dma, boot->wpr_meta_va);
	pr_info("vgsp-boot: libos args 0x%zx bytes dma=0x%llx va=%p (coherent, zeroed; filled in a later stage)\n",
		boot->libos_args_size, (u64)boot->libos_args_dma,
		boot->libos_args_va);
	pr_info("vgsp-boot: gsp args 0x%zx bytes dma=0x%llx va=%p (coherent, zeroed; filled in a later stage)\n",
		boot->gsp_args_size, (u64)boot->gsp_args_dma, boot->gsp_args_va);

	meta = boot->wpr_meta_va;

	/*
	 * Layout from the top of FB downward. Turing has no VBIOS MMU-lock
	 * region (the lock read is invalid on this generation), so the VGA
	 * workspace bottom is the reserved-area boundary.
	 */
	meta->fb_size = usable_fb_size;
	meta->vga_workspace_offset = usable_fb_size - GSP_PHYS_PRAMIN_SIZE;
	meta->vga_workspace_size = usable_fb_size - meta->vga_workspace_offset;
	vbios_reserved_offset = meta->vga_workspace_offset;

	meta->size_of_radix3_elf = fw_image_size;
	meta->gsp_fw_wpr_end = gsp_phys_align_down(vbios_reserved_offset,
						   GSP_PHYS_WPR_END_ALIGN);
	meta->frts_size = GSP_PHYS_FRTS_SIZE;
	meta->frts_offset = meta->gsp_fw_wpr_end - meta->frts_size;
	meta->size_of_bootloader = GSP_PHYS_BOOTLOADER_SIZE_STUB;
	meta->boot_bin_offset = gsp_phys_align_down(meta->frts_offset -
						    meta->size_of_bootloader,
						    GSP_PHYS_BOOTBIN_ALIGN);
	meta->gsp_fw_offset = gsp_phys_align_down(meta->boot_bin_offset -
						  meta->size_of_radix3_elf,
						  GSP_PHYS_FW_ALIGN);

	non_wpr_heap_size = gsp_phys_align_up((u64)GSP_PHYS_NON_WPR_HEAP_SIZE,
					      GSP_PHYS_MB);
	wpr_meta_size = gsp_phys_align_up((u64)sizeof(*meta), GSP_PHYS_MB);
	pre_wpr_heap = wpr_meta_size + non_wpr_heap_size;
	post_wpr_heap = gsp_phys_align_up(usable_fb_size - meta->gsp_fw_offset,
					  GSP_PHYS_MB);
	wpr_heap_size = gsp_phys_fw_heap_size(usable_fb_size, pre_wpr_heap,
					      post_wpr_heap);

	if (meta->gsp_fw_offset < pre_wpr_heap + wpr_heap_size) {
		pr_err("vgsp-boot: real FB size 0x%llx too small: image (0x%llx) + WPR heap (0x%llx) + pre-WPR regions (0x%llx) do not fit below the VGA workspace\n",
		       usable_fb_size, meta->size_of_radix3_elf, wpr_heap_size,
		       pre_wpr_heap);
		ret = -ERANGE;
		goto err;
	}

	meta->gsp_fw_heap_offset = gsp_phys_align_down(meta->gsp_fw_offset -
						       wpr_heap_size, GSP_PHYS_MB);
	meta->gsp_fw_heap_size = gsp_phys_align_down(meta->gsp_fw_offset -
						     meta->gsp_fw_heap_offset,
						     GSP_PHYS_MB);
	meta->gsp_fw_heap_vf_partition_count = 0;
	meta->gsp_fw_wpr_start = meta->gsp_fw_heap_offset - wpr_meta_size;
	meta->non_wpr_heap_size = non_wpr_heap_size;
	meta->non_wpr_heap_offset = meta->gsp_fw_wpr_start - non_wpr_heap_size;
	meta->gsp_fw_rsvd_start = meta->non_wpr_heap_offset;

	/* Sysmem image addresses are not staged yet (stage 3d fills them). */
	meta->sysmem_addr_of_radix3_elf = 0;
	meta->sysmem_addr_of_bootloader = 0;
	meta->bootloader_code_offset = 0;
	meta->bootloader_data_offset = 0;
	meta->bootloader_manifest_offset = 0;
	meta->sysmem_addr_of_signature = 0;
	meta->size_of_signature = 0;
	meta->sysmem_addr_of_crash_report_queue = 0;
	meta->size_of_crash_report_queue = 0;

	meta->boot_count = 0;
	meta->verified = 0;
	meta->revision = GSP_PHYS_WPR_META_REVISION;
	meta->magic = GSP_PHYS_WPR_META_MAGIC;
	meta->flags = GSP_PHYS_WPR_META_FLAG_CLOCK_BOOST;

	pr_info("vgsp-boot: FW heap size = 0x%llx (pre=0x%llx post=0x%llx, min %uMB max %uMB, pre-scrubbed top 0x%llx)\n",
		wpr_heap_size, pre_wpr_heap, post_wpr_heap,
		GSP_PHYS_FW_HEAP_MIN_MB, GSP_PHYS_FW_HEAP_MAX_MB,
		(u64)GSP_PHYS_PRESCRUBBED_TOP_FB);

	if (!gsp_phys_wpr_layout_valid(meta)) {
		pr_err("vgsp-boot: computed layout is inconsistent (frame too small for image/heap?)\n");
		ret = -EINVAL;
		goto err;
	}

	gsp_phys_wpr_meta_dump(meta);

	boot->fb_size = meta->fb_size;
	boot->vga_workspace_offset = meta->vga_workspace_offset;
	boot->vga_workspace_size = meta->vga_workspace_size;
	boot->gsp_fw_wpr_end = meta->gsp_fw_wpr_end;
	boot->frts_offset = meta->frts_offset;
	boot->frts_size = meta->frts_size;
	boot->boot_bin_offset = meta->boot_bin_offset;
	boot->size_of_bootloader = meta->size_of_bootloader;
	boot->gsp_fw_offset = meta->gsp_fw_offset;
	boot->size_of_radix3_elf = meta->size_of_radix3_elf;
	boot->gsp_fw_heap_offset = meta->gsp_fw_heap_offset;
	boot->gsp_fw_heap_size = meta->gsp_fw_heap_size;
	boot->gsp_fw_wpr_start = meta->gsp_fw_wpr_start;
	boot->non_wpr_heap_offset = meta->non_wpr_heap_offset;
	boot->non_wpr_heap_size = meta->non_wpr_heap_size;
	boot->gsp_fw_rsvd_start = meta->gsp_fw_rsvd_start;

	boot->initialized = true;
	pr_info("vgsp-boot: stage 3b complete: boot args allocated, WPR meta filled (no device writes)\n");
	return 0;

err:
	gsp_phys_boot_layout_fini(boot, pdev);
	return ret;
}

int gsp_phys_boot_layout_init_gb10b(struct gsp_phys_boot *boot,
				    struct pci_dev *pdev, u64 fw_image_size)
{
	struct gsp_phys_wpr_meta *meta;

	memset(boot, 0, sizeof(*boot));

	if (!fw_image_size) {
		pr_err("vgsp-boot: GB10B layout requires nonzero .fwimage size\n");
		return -EINVAL;
	}

	boot->wpr_meta_size = GSP_PHYS_PAGE_SIZE;
	boot->wpr_meta_va = dma_alloc_coherent(&pdev->dev, boot->wpr_meta_size,
					       &boot->wpr_meta_dma, GFP_KERNEL);
	if (!boot->wpr_meta_va)
		goto err;

	boot->libos_args_size = GSP_PHYS_LIBOS_ARGS_SIZE;
	boot->libos_args_va = dma_alloc_coherent(&pdev->dev,
						 boot->libos_args_size,
						 &boot->libos_args_dma,
						 GFP_KERNEL);
	if (!boot->libos_args_va)
		goto err;

	boot->gsp_args_size = GSP_PHYS_GSP_ARGS_SIZE;
	boot->gsp_args_va = dma_alloc_coherent(&pdev->dev, boot->gsp_args_size,
					       &boot->gsp_args_dma, GFP_KERNEL);
	if (!boot->gsp_args_va)
		goto err;

	memset(boot->wpr_meta_va, 0, boot->wpr_meta_size);
	memset(boot->libos_args_va, 0, boot->libos_args_size);
	memset(boot->gsp_args_va, 0, boot->gsp_args_size);

	/*
	 * GB10B (0FB coherent SoC, kgspPopulateWprMeta_GB10B):
	 * SEC2/ACR computes exact WPR2 carveout offsets in sysmem; Client RM
	 * provides only sizes/addresses and zeroes vgaWorkspaceSize,
	 * pmuReservedSize, nonWprHeapSize, and frtsSize.
	 */
	meta = boot->wpr_meta_va;
	meta->magic = GSP_PHYS_WPR_META_MAGIC;
	meta->revision = GSP_PHYS_WPR_META_REVISION;
	meta->size_of_radix3_elf = fw_image_size;
	meta->gsp_fw_heap_size = 0x08500000ULL; /* 133 MiB (stock 580 GB10B) */
	meta->non_wpr_heap_size = 0;
	meta->vga_workspace_size = 0;
	meta->pmu_reserved_size = 0;
	meta->frts_size = 0;
	meta->flags = 0;

	boot->fb_size = 0;
	boot->size_of_radix3_elf = fw_image_size;
	boot->gsp_fw_heap_size = meta->gsp_fw_heap_size;
	boot->initialized = true;

	pr_info("vgsp-boot: GB10B stage 3b complete: wprMeta=0x%llx libosArgs=0x%llx gspArgs=0x%llx fwImage=0x%llx heap=0x%llx (0FB sysmem)\n",
		(u64)boot->wpr_meta_dma, (u64)boot->libos_args_dma,
		(u64)boot->gsp_args_dma, fw_image_size,
		meta->gsp_fw_heap_size);
	return 0;

err:
	gsp_phys_boot_layout_fini(boot, pdev);
	return -ENOMEM;
}

/*
 * Stage 3b layout for Ampere GA102 (RTX 3090, 24 GiB GDDR6X).
 * Matches kgspInitRm / kgspGetFwHeapSize on GA102:
 *   - 22 MiB LibOS3 OS carveout + 8 MiB base + align_up(96 KiB * fb_gb, 1 MiB)
 *     + 96 MiB client alloc, clamped to [88 MiB, min(280 MiB, prescrubbed_cap)]
 *   - actual FMC bootloader size (0x6000 on 570.144)
 *   - GSP_PHYS_WPR_META_FLAG_CLOCK_BOOST set
 */
int gsp_phys_boot_layout_init_ga102(struct gsp_phys_boot *boot,
				    struct pci_dev *pdev, void __iomem *bar0,
				    u64 fw_image_size, u64 bootloader_size)
{
	struct gsp_phys_wpr_meta *meta;
	u64 usable_fb_size, fb_gb, per_gb, client_alloc, raw_heap;
	u64 non_wpr_heap_size, wpr_meta_size, anterior, posterior;
	u64 max_scrubbed, heap_cap, target_heap;
	int ret;

	if (!boot || !pdev || !bar0 || !fw_image_size)
		return -EINVAL;
	if (boot->initialized)
		return 0;
	if (!bootloader_size)
		bootloader_size = 0x6000ULL;

	BUILD_BUG_ON(sizeof(struct gsp_phys_wpr_meta) != 256);

	ret = gsp_phys_fb_size_decode(bar0, fw_image_size, &usable_fb_size);
	if (ret)
		return ret;

	boot->wpr_meta_size = GSP_PHYS_PAGE_SIZE;
	boot->wpr_meta_va = dma_alloc_coherent(&pdev->dev, boot->wpr_meta_size,
					       &boot->wpr_meta_dma, GFP_KERNEL);
	if (!boot->wpr_meta_va)
		goto err_oom;
	boot->libos_args_size = GSP_PHYS_LIBOS_ARGS_SIZE;
	boot->libos_args_va = dma_alloc_coherent(&pdev->dev,
						 boot->libos_args_size,
						 &boot->libos_args_dma,
						 GFP_KERNEL);
	if (!boot->libos_args_va)
		goto err_oom;
	boot->gsp_args_size = GSP_PHYS_GSP_ARGS_SIZE;
	boot->gsp_args_va = dma_alloc_coherent(&pdev->dev, boot->gsp_args_size,
					       &boot->gsp_args_dma, GFP_KERNEL);
	if (!boot->gsp_args_va)
		goto err_oom;

	memset(boot->wpr_meta_va, 0, boot->wpr_meta_size);
	memset(boot->libos_args_va, 0, boot->libos_args_size);
	memset(boot->gsp_args_va, 0, boot->gsp_args_size);

	meta = boot->wpr_meta_va;
	meta->fb_size = usable_fb_size;
	meta->vga_workspace_offset = usable_fb_size - GSP_PHYS_PRAMIN_SIZE;
	meta->vga_workspace_size = GSP_PHYS_PRAMIN_SIZE;
	meta->gsp_fw_wpr_end = gsp_phys_align_down(meta->vga_workspace_offset,
						   GSP_PHYS_WPR_END_ALIGN);
	meta->frts_size = GSP_PHYS_FRTS_SIZE;
	meta->frts_offset = meta->gsp_fw_wpr_end - meta->frts_size;
	meta->size_of_bootloader = bootloader_size;
	meta->boot_bin_offset = gsp_phys_align_down(meta->frts_offset -
						    bootloader_size,
						    GSP_PHYS_BOOTBIN_ALIGN);
	meta->size_of_radix3_elf = fw_image_size;
	meta->gsp_fw_offset = gsp_phys_align_down(meta->boot_bin_offset -
						  fw_image_size,
						  GSP_PHYS_FW_ALIGN);

	non_wpr_heap_size = GSP_PHYS_NON_WPR_HEAP_SIZE;
	wpr_meta_size = GSP_PHYS_MB;
	anterior = wpr_meta_size + non_wpr_heap_size;
	posterior = gsp_phys_align_up(usable_fb_size - meta->gsp_fw_offset,
				      GSP_PHYS_MB);
	fb_gb = gsp_phys_align_up(usable_fb_size, 1ULL << 30) >> 30;
	per_gb = gsp_phys_align_up(GSP_PHYS_FW_HEAP_PER_GB_FB * fb_gb,
				   GSP_PHYS_MB);
	client_alloc = gsp_phys_align_up((u64)GSP_PHYS_FW_HEAP_CLIENT_ALLOC,
					 GSP_PHYS_MB);
	raw_heap = (22ULL * GSP_PHYS_MB) + GSP_PHYS_FW_HEAP_BASE_RM_SIZE +
		   per_gb + client_alloc;

	if (anterior + posterior < GSP_PHYS_PRESCRUBBED_TOP_FB)
		max_scrubbed = (GSP_PHYS_PRESCRUBBED_TOP_FB -
				anterior - posterior) & ~(GSP_PHYS_MB - 1);
	else
		max_scrubbed = 280ULL * GSP_PHYS_MB;
	heap_cap = min_t(u64, 280ULL * GSP_PHYS_MB, max_scrubbed);
	target_heap = clamp_t(u64, raw_heap, 88ULL * GSP_PHYS_MB,
			      max_t(u64, heap_cap, 88ULL * GSP_PHYS_MB));

	if (meta->gsp_fw_offset < anterior + target_heap) {
		ret = -ERANGE;
		goto err;
	}
	meta->gsp_fw_heap_offset = gsp_phys_align_down(meta->gsp_fw_offset -
						       target_heap,
						       GSP_PHYS_MB);
	meta->gsp_fw_heap_size = gsp_phys_align_down(meta->gsp_fw_offset -
						     meta->gsp_fw_heap_offset,
						     GSP_PHYS_MB);
	meta->gsp_fw_wpr_start = meta->gsp_fw_heap_offset - wpr_meta_size;
	meta->non_wpr_heap_size = non_wpr_heap_size;
	meta->non_wpr_heap_offset = meta->gsp_fw_wpr_start - non_wpr_heap_size;
	meta->gsp_fw_rsvd_start = meta->non_wpr_heap_offset;
	meta->magic = GSP_PHYS_WPR_META_MAGIC;
	meta->revision = GSP_PHYS_WPR_META_REVISION;
	meta->flags = GSP_PHYS_WPR_META_FLAG_CLOCK_BOOST;
	meta->verified = 0;

	if (!gsp_phys_wpr_layout_valid(meta)) {
		ret = -ERANGE;
		goto err;
	}

	boot->fb_size = meta->fb_size;
	boot->vga_workspace_offset = meta->vga_workspace_offset;
	boot->vga_workspace_size = meta->vga_workspace_size;
	boot->gsp_fw_wpr_end = meta->gsp_fw_wpr_end;
	boot->frts_offset = meta->frts_offset;
	boot->frts_size = meta->frts_size;
	boot->boot_bin_offset = meta->boot_bin_offset;
	boot->size_of_bootloader = meta->size_of_bootloader;
	boot->gsp_fw_offset = meta->gsp_fw_offset;
	boot->size_of_radix3_elf = meta->size_of_radix3_elf;
	boot->gsp_fw_heap_offset = meta->gsp_fw_heap_offset;
	boot->gsp_fw_heap_size = meta->gsp_fw_heap_size;
	boot->gsp_fw_wpr_start = meta->gsp_fw_wpr_start;
	boot->non_wpr_heap_offset = meta->non_wpr_heap_offset;
	boot->non_wpr_heap_size = meta->non_wpr_heap_size;
	boot->gsp_fw_rsvd_start = meta->gsp_fw_rsvd_start;
	boot->initialized = true;

	gsp_phys_wpr_meta_dump(meta);
	pr_info("vgsp-boot: GA102 stage 3b complete: fb=%llu GiB heap=%llu MiB frts=0x%llx rsvdStart=0x%llx\n",
		boot->fb_size >> 30, boot->gsp_fw_heap_size >> 20,
		boot->frts_offset, boot->gsp_fw_rsvd_start);
	return 0;

err_oom:
	ret = -ENOMEM;
err:
	gsp_phys_boot_layout_fini(boot, pdev);
	return ret;
}

/*
 * Stage 3b layout for Blackwell PCIe GB202 (RTX 5090, 32 GiB GDDR7).
 * Matches kgspCalculateFbLayout_GH100 / gb202::encode_gb202_wpr_meta:
 * GSP-FMC/ACR dynamically lays out WPR2 in FB from requested sizes; host reads
 * total usable FB size from NV_USABLE_FB_SIZE_IN_MB (0x1183a4).
 */
int gsp_phys_boot_layout_init_gb202(struct gsp_phys_boot *boot,
				    struct pci_dev *pdev, void __iomem *bar0,
				    u64 fw_image_size)
{
	struct gsp_phys_wpr_meta *meta;
	u32 fb_mb;
	u64 fb_bytes;

	if (!boot || !pdev || !bar0 || !fw_image_size)
		return -EINVAL;
	if (boot->initialized)
		return 0;

	memset(boot, 0, sizeof(*boot));
	fb_mb = readl(bar0 + 0x001183a4u);
	if (!fb_mb || (fb_mb & 0xffff0000u) == 0xbadf0000u || fb_mb > 131072u)
		fb_mb = 32768u;
	fb_bytes = (u64)fb_mb << 20;

	boot->wpr_meta_size = GSP_PHYS_PAGE_SIZE;
	boot->wpr_meta_va = dma_alloc_coherent(&pdev->dev, boot->wpr_meta_size,
					       &boot->wpr_meta_dma, GFP_KERNEL);
	if (!boot->wpr_meta_va)
		goto err;
	boot->libos_args_size = GSP_PHYS_LIBOS_ARGS_SIZE;
	boot->libos_args_va = dma_alloc_coherent(&pdev->dev,
						 boot->libos_args_size,
						 &boot->libos_args_dma,
						 GFP_KERNEL);
	if (!boot->libos_args_va)
		goto err;
	boot->gsp_args_size = GSP_PHYS_GSP_ARGS_SIZE;
	boot->gsp_args_va = dma_alloc_coherent(&pdev->dev, boot->gsp_args_size,
					       &boot->gsp_args_dma, GFP_KERNEL);
	if (!boot->gsp_args_va)
		goto err;

	memset(boot->wpr_meta_va, 0, boot->wpr_meta_size);
	memset(boot->libos_args_va, 0, boot->libos_args_size);
	memset(boot->gsp_args_va, 0, boot->gsp_args_size);

	meta = boot->wpr_meta_va;
	meta->magic = GSP_PHYS_WPR_META_MAGIC;
	meta->revision = GSP_PHYS_WPR_META_REVISION;
	meta->size_of_radix3_elf = fw_image_size;
	meta->non_wpr_heap_size = 0x00220000ULL;	/* 2.125 MiB GB202 */
	meta->gsp_fw_heap_size = 135ULL << 20;		/* 135 MiB for 32 GiB */
	meta->frts_size = 0x00100000ULL;		/* 1 MiB FRTS */
	meta->vga_workspace_size = 0x00020000ULL;	/* 128 KiB VGA */
	meta->pmu_reserved_size = 0x01820000u;		/* GB202 PMU rsvd */
	meta->flags = 0;

	boot->fb_size = fb_bytes;
	boot->size_of_radix3_elf = fw_image_size;
	boot->gsp_fw_heap_size = meta->gsp_fw_heap_size;
	boot->non_wpr_heap_size = meta->non_wpr_heap_size;
	boot->frts_size = meta->frts_size;
	/* Conservative pre-ACR reservation bound; updated post-FSP from meta */
	boot->gsp_fw_rsvd_start = fb_bytes > (256ULL << 20) ?
				  (fb_bytes - (256ULL << 20)) : 0ULL;
	boot->initialized = true;

	pr_info("vgsp-boot: GB202 stage 3b complete: fb=%u MiB wprMeta=0x%llx libosArgs=0x%llx gspArgs=0x%llx fwImage=0x%llx heap=%llu MiB\n",
		fb_mb, (u64)boot->wpr_meta_dma, (u64)boot->libos_args_dma,
		(u64)boot->gsp_args_dma, fw_image_size,
		meta->gsp_fw_heap_size >> 20);
	return 0;

err:
	gsp_phys_boot_layout_fini(boot, pdev);
	return -ENOMEM;
}

void gsp_phys_boot_layout_fini(struct gsp_phys_boot *boot, struct pci_dev *pdev)
{
	if (!boot->initialized && !boot->wpr_meta_va && !boot->libos_args_va &&
	    !boot->gsp_args_va)
		return;
	if (!pdev)
		return;

	if (boot->wpr_meta_va)
		dma_free_coherent(&pdev->dev, boot->wpr_meta_size,
				  boot->wpr_meta_va, boot->wpr_meta_dma);
	if (boot->libos_args_va)
		dma_free_coherent(&pdev->dev, boot->libos_args_size,
				  boot->libos_args_va, boot->libos_args_dma);
	if (boot->gsp_args_va)
		dma_free_coherent(&pdev->dev, boot->gsp_args_size,
				  boot->gsp_args_va, boot->gsp_args_dma);

	boot->wpr_meta_va = NULL;
	boot->libos_args_va = NULL;
	boot->gsp_args_va = NULL;
	boot->initialized = false;
	pr_info("vgsp-boot: boot-argument pages freed\n");
}

int gsp_phys_boot_meta_set_sysmem_ex(struct gsp_phys_boot *boot,
				     u64 radix3_dma, u64 radix3_size,
				     u64 fmc_dma, u64 fmc_size,
				     u64 code_off, u64 data_off,
				     u64 manifest_off,
				     u64 sig_dma, u64 sig_size)
{
	struct gsp_phys_wpr_meta *meta;

	if (!boot || !boot->initialized || !boot->wpr_meta_va)
		return -EINVAL;
	if (!radix3_dma || !radix3_size || !fmc_dma || !fmc_size || !sig_dma ||
	    !sig_size) {
		pr_err("vgsp-boot: refusing to write zero sysmem addresses into the WPR meta (radix3=0x%llx fmc=0x%llx sig=0x%llx)\n",
		       radix3_dma, fmc_dma, sig_dma);
		return -EINVAL;
	}

	meta = boot->wpr_meta_va;
	meta->sysmem_addr_of_radix3_elf = radix3_dma;
	meta->size_of_radix3_elf = radix3_size;
	meta->sysmem_addr_of_bootloader = fmc_dma;
	meta->size_of_bootloader = fmc_size;
	meta->bootloader_code_offset = code_off;
	meta->bootloader_data_offset = data_off;
	meta->bootloader_manifest_offset = manifest_off;
	meta->sysmem_addr_of_signature = sig_dma;
	meta->size_of_signature = sig_size;
	meta->sysmem_addr_of_crash_report_queue = 0;
	meta->size_of_crash_report_queue = 0;

	if (meta->sysmem_addr_of_radix3_elf != radix3_dma ||
	    meta->sysmem_addr_of_bootloader != fmc_dma ||
	    meta->sysmem_addr_of_signature != sig_dma ||
	    meta->size_of_bootloader != fmc_size ||
	    meta->size_of_signature != sig_size) {
		pr_err("vgsp-boot: WPR meta sysmem readback mismatch\n");
		return -EIO;
	}

	pr_info("vgsp-boot: WPR meta sysmem addrs: radix3=0x%llx (0x%llx), bootloader=0x%llx (0x%llx, code=0x%llx data=0x%llx man=0x%llx), signature=0x%llx (0x%llx)\n",
		radix3_dma, radix3_size, fmc_dma, fmc_size,
		code_off, data_off, manifest_off, sig_dma, sig_size);
	return 0;
}

int gsp_phys_boot_meta_set_sysmem(struct gsp_phys_boot *boot,
				  u64 radix3_dma, u64 radix3_size,
				  u64 fmc_dma, u64 fmc_size,
				  u64 sig_dma, u64 sig_size)
{
	return gsp_phys_boot_meta_set_sysmem_ex(boot, radix3_dma, radix3_size,
						fmc_dma, fmc_size, 0, 0, 0,
						sig_dma, sig_size);
}
