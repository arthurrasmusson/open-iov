/* SPDX-License-Identifier: GPL-2.0 */
/*
 * NVIDIA firmware container (nvfw_bin_hdr / nvfw_hs_header_v2) parser and
 * request_firmware() helpers for loading standard linux-firmware blobs
 * (booter_load, booter_unload, bootloader/FMC, and generic Falcon BL) without
 * embedding binary firmware hex arrays in the kernel tree.
 */
#ifndef GSP_PHYS_NVFW_H
#define GSP_PHYS_NVFW_H

#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/firmware.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>
#include "vgsp_compat.h"
#else
#include <errno.h>
#include <stddef.h>
#include <string.h>
#include <linux/types.h>
typedef __u8 u8;
typedef __u32 u32;
static inline u32 get_unaligned_le32(const void *p)
{
	u32 v;

	memcpy(&v, p, sizeof(v));
	return v;
}
#endif

#define GSP_PHYS_NVFW_VENDOR_NVIDIA	0x10deu
#define GSP_PHYS_NVFW_BIN_HDR_SIZE	24u
#define GSP_PHYS_NVFW_HS_HDR_V2_SIZE	36u

/*
 * Extract an unpatched payload from an NVIDIA nvfw_bin_hdr firmware file
 * (used for bootloader-570.144.bin / FMC and gp102/acr/bl.bin).
 */
static inline int gsp_phys_nvfw_extract_raw(const u8 *fw_data, size_t fw_size,
					    size_t expected_size,
					    const u8 **out_payload)
{
	u32 vendor_id, version, data_off, data_size;

	if (!fw_data || !out_payload || fw_size < GSP_PHYS_NVFW_BIN_HDR_SIZE)
		return -EINVAL;

	vendor_id = get_unaligned_le32(fw_data + 0);
	version = get_unaligned_le32(fw_data + 4);
	data_off = get_unaligned_le32(fw_data + 16);
	data_size = get_unaligned_le32(fw_data + 20);

	if (vendor_id != GSP_PHYS_NVFW_VENDOR_NVIDIA || version != 1u)
		return -EINVAL;
	if (data_size != expected_size)
		return -EINVAL;
	if ((size_t)data_off > fw_size || data_size > fw_size - data_off)
		return -EINVAL;

	*out_payload = fw_data + data_off;
	return 0;
}

/*
 * Extract a production-signed Falcon HS ucode payload from an NVIDIA
 * nvfw_bin_hdr + nvfw_hs_header_v2 firmware file (booter_load / booter_unload),
 * applying the production signature patch into out_buf[patch_off].
 */
static inline int gsp_phys_nvfw_extract_hs_patched(const u8 *fw_data,
						   size_t fw_size,
						   size_t expected_size,
						   u8 *out_buf)
{
	u32 vendor_id, version, hdr_off, data_off, data_size;
	u32 sig_prod_off, sig_prod_size, patch_loc_off, patch_off;

	if (!fw_data || !out_buf || fw_size < GSP_PHYS_NVFW_BIN_HDR_SIZE)
		return -EINVAL;

	vendor_id = get_unaligned_le32(fw_data + 0);
	version = get_unaligned_le32(fw_data + 4);
	hdr_off = get_unaligned_le32(fw_data + 12);
	data_off = get_unaligned_le32(fw_data + 16);
	data_size = get_unaligned_le32(fw_data + 20);

	if (vendor_id != GSP_PHYS_NVFW_VENDOR_NVIDIA || version != 1u)
		return -EINVAL;
	if (data_size != expected_size)
		return -EINVAL;
	if ((size_t)data_off > fw_size || data_size > fw_size - data_off)
		return -EINVAL;
	if ((size_t)hdr_off > fw_size ||
	    fw_size - hdr_off < GSP_PHYS_NVFW_HS_HDR_V2_SIZE)
		return -EINVAL;

	sig_prod_off = get_unaligned_le32(fw_data + hdr_off + 0);
	sig_prod_size = get_unaligned_le32(fw_data + hdr_off + 4);
	patch_loc_off = get_unaligned_le32(fw_data + hdr_off + 8);

	if (!sig_prod_size ||
	    (size_t)sig_prod_off > fw_size ||
	    sig_prod_size > fw_size - sig_prod_off ||
	    (size_t)patch_loc_off > fw_size ||
	    sizeof(u32) > fw_size - patch_loc_off)
		return -EINVAL;

	patch_off = get_unaligned_le32(fw_data + patch_loc_off);
	if ((size_t)patch_off > expected_size ||
	    sig_prod_size > expected_size - patch_off)
		return -EINVAL;

	memcpy(out_buf, fw_data + data_off, expected_size);
	memcpy(out_buf + patch_off, fw_data + sig_prod_off, sig_prod_size);
	return 0;
}

#ifdef __KERNEL__
static inline int gsp_phys_nvfw_load_raw(struct device *dev,
					 const char *const *paths,
					 size_t n_paths,
					 size_t expected_size,
					 u8 *out_buf)
{
	size_t i;
	int last_ret = -ENOENT;

	if (!dev || !paths || !n_paths || !out_buf)
		return -EINVAL;

	for (i = 0; i < n_paths; i++) {
		const struct firmware *fw = NULL;
		const u8 *payload = NULL;
		int ret;

		ret = firmware_request_nowarn(&fw, paths[i], dev);
		if (ret) {
			last_ret = ret;
			continue;
		}
		ret = gsp_phys_nvfw_extract_raw(fw->data, fw->size,
						expected_size, &payload);
		if (!ret)
			memcpy(out_buf, payload, expected_size);
		release_firmware(fw);
		if (!ret)
			return 0;
		last_ret = ret;
	}
	return last_ret;
}

static inline int gsp_phys_nvfw_load_hs(struct device *dev,
					const char *const *paths,
					size_t n_paths,
					size_t expected_size,
					u8 *out_buf)
{
	size_t i;
	int last_ret = -ENOENT;

	if (!dev || !paths || !n_paths || !out_buf)
		return -EINVAL;

	for (i = 0; i < n_paths; i++) {
		const struct firmware *fw = NULL;
		int ret;

		ret = firmware_request_nowarn(&fw, paths[i], dev);
		if (ret) {
			last_ret = ret;
			continue;
		}
		ret = gsp_phys_nvfw_extract_hs_patched(fw->data, fw->size,
						       expected_size, out_buf);
		release_firmware(fw);
		if (!ret)
			return 0;
		last_ret = ret;
	}
	return last_ret;
}
#endif

#endif /* GSP_PHYS_NVFW_H */
