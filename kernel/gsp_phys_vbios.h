/* SPDX-License-Identifier: GPL-2.0 */
#ifndef GSP_PHYS_VBIOS_H
#define GSP_PHYS_VBIOS_H

#include <linux/types.h>
#include <linux/pci.h>

/*
 * Real-GSP boot stage 3c support: video-BIOS access and parsing.
 *
 * The FWSEC image that verifies and carves WPR2 is not part of the GSP-RM
 * firmware file - it ships in the GPU's own VBIOS. This module reads the
 * VBIOS through the PROM window while the physical GPU is claimed, walks the
 * legacy PCI ROM header / ROM directory, then finds the BIOS Information
 * Table (BIT) and the FWSEC falcon-ucode entry in the expansion ROM.
 *
 * All accesses are read-only. Disabled unless stage 3c is enabled
 * (gsp_phys_fwsec=1); claim must be enabled too.
 */

/* Upper bound used by the distribution driver's ROM extraction (1 MB). */
#define GSP_PHYS_VBIOS_MAX_SIZE		0x00100000

/* PROM data window in BAR0: NV_PROM_DATA(i), 32-bit reads only. */
#define GSP_PHYS_VBIOS_PROM_WINDOW	0x00300000

/* FWSEC ucode application ids in the BIT falcon-ucode table. */
#define GSP_PHYS_FWSEC_APPID_FIRMWARE_SEC_LIC	0x05
#define GSP_PHYS_FWSEC_APPID_DEBUG		0x45
#define GSP_PHYS_FWSEC_APPID_PROD		0x85

/*
 * BIT token types: 6-byte tokens are "2b2w" (16-bit DataPtr at offset 4),
 * 8-byte tokens are "2b1w1d" (32-bit DataPtr).
 */
#define GSP_PHYS_BIT_TOKEN_SIZE_6		6
#define GSP_PHYS_BIT_TOKEN_SIZE_8		8

struct gsp_phys_vbios {
	u8 *data;			/* copied VBIOS image (host memory) */
	size_t size;			/* usable image size in bytes */
	u32 pci_offset;			/* image start offset of the base ROM */
	u32 expansion_rom_offset;	/* expansion ROM base, from image start */
	u32 ifr_version;		/* image-format-record version, 0 if none */
	u32 bit_addr;			/* BIT header offset, set by the parser */
	u32 bit_token_size;		/* BIT token type/stride (6 or 8 bytes) */
	u32 bit_token_entries;		/* BIT tokens walked by the parser */
	u64 version;			/* (binary version << 8) | OEM, 0 if absent */
};

/*
 * FWSEC falcon-ucode descriptor as found in the BIT.
 * Supports both V2 (Turing generic SEC2 boot-loader) and V3 (Ampere GA10x
 * boot-from-HS RSA3K PKC descriptor).
 */
struct gsp_phys_fwsec_desc {
	u32 app_id;
	u32 target_id;
	u32 desc_version;
	u32 desc_size;
	u32 desc_offset;		/* offset of the descriptor in the image */
	u32 stored_size;		/* V3 raw stored image size */
	u32 image_size;			/* V3 256B-aligned total image size */
	u32 pkc_data_off;		/* V3 DMEM offset of RSA3K sig slot */
	u32 imem_phys_base;
	u32 imem_load_size;
	u32 imem_virt_base;
	u32 imem_sec_base;
	u32 imem_sec_size;
	u32 dmem_offset;
	u32 dmem_phys_base;
	u32 dmem_load_size;
	u32 interface_offset;
	u32 virtual_entry;
	u16 engine_id_mask;		/* V3 BROM engine ID mask */
	u8 ucode_id;			/* V3 BROM ucode ID (1..16) */
	u8 sig_count;			/* V3 number of RSA3K signatures */
	u16 sig_versions;		/* V3 bitmask of fuse versions */
	u32 sig_offset;			/* V3 sig array offset in VBIOS copy */
	u32 sig_total;			/* V3 sig array size in bytes */
};

int gsp_phys_vbios_read(struct gsp_phys_vbios *img, struct pci_dev *pdev,
			void __iomem *bar0);
void gsp_phys_vbios_free(struct gsp_phys_vbios *img);

int gsp_phys_vbios_parse_fwsec(struct gsp_phys_vbios *img,
			       bool use_debug_app,
			       struct gsp_phys_fwsec_desc *desc);

#endif /* GSP_PHYS_VBIOS_H */
