/* SPDX-License-Identifier: GPL-2.0 */
#ifndef GSP_PHYS_FWSEC_H
#define GSP_PHYS_FWSEC_H

#include <linux/types.h>
#include <linux/pci.h>
#include <linux/io.h>

#include "gsp_phys_boot.h"

/*
 * Real-GSP boot stage 3c: the FWSEC secure-verification run that carves
 * WPR2/FRTS on the claimed physical GPU, plus the teardown path that removes
 * WPR2 again before the device is handed back to the distribution driver.
 *
 * The stage is disabled by default (gsp_phys_fwsec=N); claim must be enabled
 * too (gsp_phys_gpu=1 + gsp_phys_hazard_ack=1) and the boot layout (stage 3b)
 * must have succeeded. Every step logs its register reads; failures abort and
 * the recovery path is attempted immediately.
 */

bool gsp_phys_fwsec_enabled(void);
bool gsp_phys_fwsec_dryrun_enabled(void);

/*
 * WPR2 state readers shared with the boot stages. WPR2 is up when the HI VAL
 * field is nonzero; the val accessors apply the register's DRF_VAL shift
 * (VALID bits live at 31:4). Read-only.
 */
bool gsp_phys_fwsec_wpr2_up(void __iomem *bar0);
u32 gsp_phys_fwsec_wpr2_lo_val(void __iomem *bar0);
u32 gsp_phys_fwsec_wpr2_hi_val(void __iomem *bar0);

/*
 * True when NV_FUSE_OPT_SECURE_GSP_DEBUG_DIS says the board is in debug mode
 * (fuse field 0). The stage-3d Booter Load path is built from the production
 * booter image and refuses a debug board through this predicate. Read-only
 * and logs the raw fuse read.
 */
bool gsp_phys_fwsec_board_debug(void __iomem *bar0);

/*
 * Decoded NV_PGC6_BSI_VPR_SECURE_SCRATCH_14 boot-sequence state: the ACR
 * binary version (bits 23:20), the four handoff bits (27:24, set in sequence
 * by Booter Load, AHESASC -> Booter Reload, Booter Reload -> ACR Unload and
 * ACR Unload -> Booter Unload) and the booter binary version (bits 31:28).
 * Read-only; shared by the stage-3d telemetry log.
 */
struct gsp_phys_scratch14 {
	u32 raw;
	u8 acr_version;			/* ACR binary version, bits 23:20 */
	u8 booter_load;			/* BOOTER_LOAD_HANDOFF, bit 24 */
	u8 ahesasc_booter_reload;	/* AHESASC_BOOTER_RELOAD_HANDOFF, bit 25 */
	u8 booter_reload_acr_unload;	/* BOOTER_RELOAD_ACR_UNLOAD_HANDOFF, 26 */
	u8 acr_unload_booter_unload;	/* ACR_UNLOAD_BOOTER_UNLOAD_HANDOFF, 27 */
	u8 booter_binary_version;	/* BOOTER_BINARY_VERSION, bits 31:28 */
};

void gsp_phys_fwsec_scratch14_read(void __iomem *bar0,
				   struct gsp_phys_scratch14 *s);

int gsp_phys_fwsec_run(struct gsp_phys_boot *boot, struct pci_dev *pdev,
		       void __iomem *bar0);

/*
 * Read-only subset of stage 3c: VBIOS/PROM read, IFR/expansion-ROM/BIT
 * parse, FWSEC ucode extraction, capacity-register reads and the complete
 * staging/placement computation, logged under the
 * "vgsp-fwsec-dryrun:" prefix. No BAR0 writes, no falcon resets, no DMA
 * kicks; readl() of state registers is the only device interaction. Mutually
 * exclusive with gsp_phys_fwsec=1 (both set is a hard refusal).
 */
int gsp_phys_fwsec_dryrun_run(struct gsp_phys_boot *boot, struct pci_dev *pdev,
			      void __iomem *bar0);

/*
 * Prepare the device for hand-back. If a FWSEC run programmed WPR2, run the
 * teardown (FWSEC-SB + booter unload) while the module still owns BAR0.
 * Returns nonzero when WPR2 could not be torn down: the caller must then
 * refuse to rebind the distribution driver and keep the power-domain locks.
 */
int gsp_phys_fwsec_release(struct gsp_phys_boot *boot, struct pci_dev *pdev,
			   void __iomem *bar0);

/*
 * Ampere GA102 (RTX 3090, 0x2204) BROM RSA3K heavy-secure execution,
 * FWSEC-FRTS V3 bring-up, nvfw Booter Load/Unload parser, and teardown.
 */
#define GSP_PHYS_GA10X_DMEM_VA_INVALID		0xffffffffu
#define GSP_PHYS_GA102_FUSE_GSP_DEBUG_DIS	0x0082074cu
#define GSP_PHYS_GA102_FUSE_SEC2_UCODE1		0x00824140u
#define GSP_PHYS_GA102_FUSE_GSP_UCODE1		0x008241c0u
#define GSP_PHYS_GA102_GSP_RISCV_BASE		0x00111000u
#define GSP_PHYS_GA102_SEC2_RISCV_BASE		0x00841000u
#define GSP_PHYS_GA102_GSP_RISCV_CPUCTL		0x00111388u
#define GSP_PHYS_GA102_GSP_RISCV_BCR_CTRL	0x00111668u
#define GSP_PHYS_GA102_RISCV_ACTIVE_BIT		BIT(7)

struct gsp_phys_ga10x_brom_params {
	u32 code_off;
	u32 imem_size;
	u32 imem_pa;
	u32 imem_va;
	u32 data_off;
	u32 dmem_size;
	u32 dmem_pa;
	u32 dmem_va;
	u32 sig_dmem_addr;
	u32 ucode_id;
	u32 engine_id_mask;
};

struct gsp_phys_nvfw_booter {
	u32 data_off;
	u32 data_size;
	u32 os_code_off;
	u32 os_code_size;
	u32 os_data_off;
	u32 os_data_size;
	u32 app_code_off;
	u32 app_code_size;
	u32 sig_off;
	u32 sig_total;
	u32 num_sigs;
	u32 sig_size;
	u32 patch_loc;
	u32 fuse_ver;
	u32 engine_id_mask;
	u32 ucode_id;
};

int gsp_phys_ga10x_decode_fuse_ver(u32 fuse_val, u32 *out_ver);
int gsp_phys_ga10x_reset_falcon(void __iomem *bar0, u32 falcon_base,
				u32 riscv_base, u32 pmc_boot0);
int gsp_phys_ga10x_reset_gsp_riscv(void __iomem *bar0, u32 pmc_boot0);
int gsp_phys_ga10x_hs_exec_brom(void __iomem *bar0, u32 falcon_base,
				u32 riscv_base, u64 image_dma, u32 image_size,
				const struct gsp_phys_ga10x_brom_params *p,
				u32 *mb0, u32 *mb1, u32 timeout_ms);
int gsp_phys_ga10x_parse_nvfw_booter(const u8 *blob, size_t len,
				     struct gsp_phys_nvfw_booter *out);
int gsp_phys_ga10x_build_booter_img(const u8 *blob, size_t len,
				    const struct gsp_phys_nvfw_booter *b,
				    u32 fuse_ver, u8 *dst, size_t dst_len,
				    struct gsp_phys_ga10x_brom_params *out_p);

bool gsp_phys_fwsec_ga102_board_debug(void __iomem *bar0);
int gsp_phys_fwsec_ga102_run(struct gsp_phys_boot *boot, struct pci_dev *pdev,
			     void __iomem *bar0);
int gsp_phys_fwsec_ga102_release(struct gsp_phys_boot *boot,
				 struct pci_dev *pdev, void __iomem *bar0);

#endif /* GSP_PHYS_FWSEC_H */
