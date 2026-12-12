#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/ktime.h>
#include <linux/io.h>
#include <linux/vmalloc.h>
#include <linux/pci.h>
#include <linux/mm.h>
#include <linux/highmem.h>
#include <linux/eventfd.h>
#include <linux/firmware.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>

#include "nvidia-vgpu-vfio.h"
#include "bar_emulation.h"
#include "gsp_comm.h"
#include "gsp_emulation.h"
#include "gsp_phys_verbatim.h"

#define NV_VGPU_BAR0_TRAP_REGIONS 64

/* VBIOS (PROM window) emulation - see nv_vgpu_bar_emul_init */
#define NV_VGPU_VBIOS_FW_NAME		"tu104_vbios.bin"
#define NV_VGPU_PROM_WINDOW_OFFSET	0x300000
#define NV_VGPU_VBIOS_MAX_SIZE		0x100000  /* 1MB (s_getBaseBiosMaxSize_TU102) */

/* MSI-X Table entry size (16 bytes: addr_lo, addr_hi, data, vector_control) */
#define NV_VGPU_MSIX_ENTRY_SIZE 16
#define NV_VGPU_MSIX_TABLE_ENTRIES 32
#define NV_VGPU_MSIX_TABLE_SIZE (NV_VGPU_MSIX_ENTRY_SIZE * NV_VGPU_MSIX_TABLE_ENTRIES)
#define NV_VGPU_MSIX_PBA_SIZE 8  /* 64 bits for 32 vectors */

static const struct {
	u32 offset;
	u32 size;
	const char *name;
} nv_vgpu_bar0_traps[] = {
	{ 0x000000, 0x1000, "PMC" },
	{ 0x001000, 0x1000, "PRAMIN" },
	{ 0x002000, 0x1000, "PCR" },
	{ 0x003000, 0x1000, "PRAMDAC" },
	{ 0x004000, 0x1000, "PVIO" },
	{ 0x005000, 0x1000, "PFIFO" },
	{ 0x006000, 0x1000, "PGRAPH" },
	{ 0x007000, 0x1000, "PTIMER" },
	{ 0x008000, 0x1000, "PFUSE" },
	{ 0x009000, 0x1000, "PBUS" },
	{ 0x00A000, 0x1000, "PCOP" },
	{ 0x00B000, 0x1000, "PVP" },
	{ 0x00C000, 0x1000, "PCE" },
	{ 0x00D000, 0x1000, "PDISP" },
	{ 0x00E000, 0x1000, "PNVDEC" },
	{ 0x00F000, 0x1000, "PNVENC" },
	{ 0x010000, 0x1000, "PSEC2" },
	{ 0x011000, 0x1000, "PMU" },
	{ 0x012000, 0x1000, "PGFX" },
	{ 0x013000, 0x1000, "PXVE" },
	{ 0x020000, 0x10000, "FIFO" },
	{ 0x040000, 0x10000, "GR" },
	{ 0x050000, 0x10000, "CE" },
	{ 0x060000, 0x10000, "NVDEC" },
	{ 0x070000, 0x10000, "NVENC" },
	{ 0x080000, 0x10000, "NVJPG" },
	{ 0x090000, 0x10000, "OFA" },
	{ 0x100000, 0x10000, "FB" },
	{ 0x110000, 0x10000, "LTC" },
	{ 0x120000, 0x10000, "GPC" },
	{ 0x130000, 0x10000, "TPC" },
	{ 0x140000, 0x10000, "ROP" },
	{ 0x150000, 0x10000, "HUB" },
	{ 0x160000, 0x10000, "NVLINK" },
	{ 0x170000, 0x10000, "GSP" },
	{ 0x180000, 0x10000, "RAP" },
	{ 0x190000, 0x10000, "SEC" },
	{ 0x1A0000, 0x10000, "PMU_RISCV" },
	{ 0x1B0000, 0x10000, "FALCON" },
	{ 0x1C0000, 0x10000, "XVE" },
	{ 0x1D0000, 0x10000, "DMCE" },
	{ 0x1E0000, 0x10000, "P2P" },
	{ 0x1F0000, 0x10000, "MISC" },
};

static void nv_vgpu_msix_init(struct nv_vgpu_bar_emul_ctx *ctx)
{
	memset(ctx->msix_table, 0, sizeof(ctx->msix_table));
	ctx->msix_pba = 0;
	spin_lock_init(&ctx->msix_lock);
	ctx->msix_enabled = false;
}

static void nv_vgpu_msix_write_table(struct nv_vgpu_bar_emul_ctx *ctx,
				      u32 offset, u64 val, u32 size)
{
	u32 entry_idx = offset / NV_VGPU_MSIX_ENTRY_SIZE;
	u32 entry_offset = offset % NV_VGPU_MSIX_ENTRY_SIZE;
	
	if (entry_idx >= NV_VGPU_MSIX_TABLE_ENTRIES)
		return;
	
	spin_lock(&ctx->msix_lock);
	
	switch (entry_offset) {
	case 0x0:  /* Message Address Low */
		ctx->msix_table[entry_idx].addr = (ctx->msix_table[entry_idx].addr & 0xFFFFFFFF00000000ULL) | val;
		break;
	case 0x4:  /* Message Address High */
		ctx->msix_table[entry_idx].addr = (ctx->msix_table[entry_idx].addr & 0x00000000FFFFFFFFULL) | (val << 32);
		break;
	case 0x8:  /* Message Data */
		ctx->msix_table[entry_idx].data = (u32)val;
		break;
	case 0xC:  /* Vector Control */
		ctx->msix_table[entry_idx].vector_control = (u32)val;
		break;
	}
	
	spin_unlock(&ctx->msix_lock);
}

static u64 nv_vgpu_msix_read_table(struct nv_vgpu_bar_emul_ctx *ctx,
				    u32 offset, u32 size)
{
	u32 entry_idx = offset / NV_VGPU_MSIX_ENTRY_SIZE;
	u32 entry_offset = offset % NV_VGPU_MSIX_ENTRY_SIZE;
	u64 val = 0;
	
	if (entry_idx >= NV_VGPU_MSIX_TABLE_ENTRIES)
		return 0;
	
	spin_lock(&ctx->msix_lock);
	
	switch (entry_offset) {
	case 0x0:  /* Message Address Low */
		val = ctx->msix_table[entry_idx].addr & 0xFFFFFFFF;
		break;
	case 0x4:  /* Message Address High */
		val = (ctx->msix_table[entry_idx].addr >> 32) & 0xFFFFFFFF;
		break;
	case 0x8:  /* Message Data */
		val = ctx->msix_table[entry_idx].data;
		break;
	case 0xC:  /* Vector Control */
		val = ctx->msix_table[entry_idx].vector_control;
		break;
	}
	
	spin_unlock(&ctx->msix_lock);
	return val;
}

static u64 nv_vgpu_msix_read_pba(struct nv_vgpu_bar_emul_ctx *ctx, u32 size)
{
	u64 val;
	spin_lock(&ctx->msix_lock);
	val = ctx->msix_pba;
	spin_unlock(&ctx->msix_lock);
	return val;
}

void nv_vgpu_msix_set_pending(struct nv_vgpu_device *vgpu, int vector)
{
	struct nv_vgpu_bar_emul_ctx *ctx = vgpu->bar_emul_ctx;
	
	if (!ctx || vector < 0 || vector >= NV_VGPU_MSIX_TABLE_ENTRIES)
		return;
	
	spin_lock(&ctx->msix_lock);
	ctx->msix_pba |= (1ULL << vector);
	spin_unlock(&ctx->msix_lock);
}

void nv_vgpu_msix_clear_pending(struct nv_vgpu_device *vgpu, int vector)
{
	struct nv_vgpu_bar_emul_ctx *ctx = vgpu->bar_emul_ctx;
	
	if (!ctx || vector < 0 || vector >= NV_VGPU_MSIX_TABLE_ENTRIES)
		return;
	
	spin_lock(&ctx->msix_lock);
	ctx->msix_pba &= ~(1ULL << vector);
	spin_unlock(&ctx->msix_lock);
}

static bool nv_vgpu_disp_caps_seed;
module_param_named(disp_caps_seed, nv_vgpu_disp_caps_seed, bool, 0644);
MODULE_PARM_DESC(disp_caps_seed,
	"Seed the NVC573 display caps window (BAR0+0x640000: head0|SOR0, windows 0-7) so the guest display subsystem selects the window path (default 0; A/B)");

/*
 * r654m: display-present fuse override.  The guest driver gates the
 * physical display engine on NV_FUSE_STATUS_OPT_DISPLAY (BAR0+0x21c04,
 * DATA bit 0: 0 = display enabled, 1 = display disabled).  Presenting a
 * display-disabled fuse makes the stock driver drop KernelDisplay and the
 * display classes, which is exactly the GRID-displayless shape the
 * NVA083 virtual HAL expects.  -1 = leave the shadow untouched (legacy).
 */
static int nv_vgpu_display_fuse = -1;
module_param_named(vdisp_display_fuse, nv_vgpu_display_fuse, int, 0644);
MODULE_PARM_DESC(vdisp_display_fuse,
	"Override NV_FUSE_STATUS_OPT_DISPLAY DATA bit (0=display, 1=displayless; -1=legacy)");

/*
 * r654n: NV_PMC_BOOT_1 override.  The stock guest driver decides its
 * virtualization mode from NV_PMC_BOOT_1.VGPU (bits 17:16: REAL=0, PV=1,
 * VF=2) and reports "Pass-Through" for REAL.  -1 keeps the captured
 * physical value (0x00000000).  A non-negative value seeds the shadow at
 * BAR0+0x004; the same word can be changed at runtime through the
 * /sys/kernel/debug/vgsp-vdisp/boot1 file so a guest driver reload can be
 * A/B tested without a host module cycle.
 */
static int nv_vgpu_boot1 = -1;
module_param_named(vdisp_boot1, nv_vgpu_boot1, int, 0644);
MODULE_PARM_DESC(vdisp_boot1,
	"Override NV_PMC_BOOT_1 (BAR0+0x004; VGPU field bits 17:16: 0=REAL, 1=PV, 2=VF; -1=legacy)");

/* Single active emulated device for the development debugfs knobs (the
 * campaign runs one mdev at a time).  Set in bar init, cleared in cleanup. */
static struct nv_vgpu_bar_emul_ctx *nv_vgpu_vdisp_dbg_ctx;
static struct dentry *nv_vgpu_vdisp_dbg_dir;

static ssize_t nv_vgpu_vdisp_boot1_read(struct file *file, char __user *ubuf,
					size_t count, loff_t *ppos)
{
	struct nv_vgpu_bar_emul_ctx *ctx = READ_ONCE(nv_vgpu_vdisp_dbg_ctx);
	char buf[32];
	int len;

	if (!ctx)
		return -ENODEV;
	len = scnprintf(buf, sizeof(buf), "0x%08x\n",
			*(u32 *)((u8 *)ctx->bar0_shadow + 0x004));
	return simple_read_from_buffer(ubuf, count, ppos, buf, len);
}

static ssize_t nv_vgpu_vdisp_boot1_write(struct file *file,
					 const char __user *ubuf,
					 size_t count, loff_t *ppos)
{
	struct nv_vgpu_bar_emul_ctx *ctx = READ_ONCE(nv_vgpu_vdisp_dbg_ctx);
	char buf[32];
	unsigned long flags;
	u32 val;
	int ret;

	if (!ctx)
		return -ENODEV;
	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	ret = kstrtou32(buf, 0, &val);
	if (ret)
		return ret;
	spin_lock_irqsave(&ctx->shadow_lock, flags);
	*(u32 *)((u8 *)ctx->bar0_shadow + 0x004) = val;
	spin_unlock_irqrestore(&ctx->shadow_lock, flags);
	pr_info("vgsp: vdisp boot1 -> 0x%08x\n", val);
	return count;
}

static const struct file_operations nv_vgpu_vdisp_boot1_fops = {
	.owner = THIS_MODULE,
	.read = nv_vgpu_vdisp_boot1_read,
	.write = nv_vgpu_vdisp_boot1_write,
	.llseek = default_llseek,
};

/*
 * Generic BAR0 shadow poke: write "0x<offset> 0x<value>" to set one 32-bit
 * word.  Used to exercise device registers the stock guest driver reads
 * before a driver reload (e.g. the vGPU register page at BAR0+0xf020) and
 * to change the fuse/display words without reloading vgsp.  Development
 * knob only.
 */
static ssize_t nv_vgpu_vdisp_bar0_write(struct file *file,
					const char __user *ubuf,
					size_t count, loff_t *ppos)
{
	struct nv_vgpu_bar_emul_ctx *ctx = READ_ONCE(nv_vgpu_vdisp_dbg_ctx);
	char buf[64], *sep;
	unsigned long flags;
	u32 off, val;
	int ret;

	if (!ctx)
		return -ENODEV;
	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	sep = strchr(buf, ' ');
	if (!sep)
		return -EINVAL;
	*sep = '\0';
	ret = kstrtou32(buf, 0, &off);
	if (ret)
		return ret;
	ret = kstrtou32(sep + 1, 0, &val);
	if (ret)
		return ret;
	if (off >= ctx->bar0_shadow_size || (off & 3))
		return -EINVAL;
	spin_lock_irqsave(&ctx->shadow_lock, flags);
	*(u32 *)((u8 *)ctx->bar0_shadow + off) = val;
	spin_unlock_irqrestore(&ctx->shadow_lock, flags);
	pr_info("vgsp: vdisp bar0[0x%x] -> 0x%08x\n", off, val);
	return count;
}

static const struct file_operations nv_vgpu_vdisp_bar0_fops = {
	.owner = THIS_MODULE,
	.write = nv_vgpu_vdisp_bar0_write,
	.llseek = default_llseek,
};

static void nv_vgpu_vdisp_debugfs_init(void)
{
	if (nv_vgpu_vdisp_dbg_dir)
		return;
	nv_vgpu_vdisp_dbg_dir = debugfs_create_dir("vgsp-vdisp", NULL);
	if (IS_ERR_OR_NULL(nv_vgpu_vdisp_dbg_dir)) {
		nv_vgpu_vdisp_dbg_dir = NULL;
		return;
	}
	debugfs_create_file("boot1", 0644, nv_vgpu_vdisp_dbg_dir, NULL,
			    &nv_vgpu_vdisp_boot1_fops);
	debugfs_create_file("bar0", 0200, nv_vgpu_vdisp_dbg_dir, NULL,
			    &nv_vgpu_vdisp_bar0_fops);
}

void nv_vgpu_vdisp_debugfs_fini(void)
{
	debugfs_remove_recursive(nv_vgpu_vdisp_dbg_dir);
	nv_vgpu_vdisp_dbg_dir = NULL;
}

int nv_vgpu_bar_emul_init(struct nv_vgpu_device *vgpu)
{
	struct nv_vgpu_bar_emul_ctx *ctx;
	int i, ret;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->vgpu = vgpu;
	ctx->bar0_shadow_size = vgsp_arch_is_blackwell(vgpu->arch) ?
				NV_VGPU_BAR0_SIZE_GB10B : NV_VGPU_BAR0_SIZE;
	ctx->bar0_shadow = vzalloc(ctx->bar0_shadow_size);
	if (!ctx->bar0_shadow) {
		ret = -ENOMEM;
		goto err_free;
	}

	spin_lock_init(&ctx->shadow_lock);
	ctx->trap_count = 0;

	for (i = 0; i < ARRAY_SIZE(nv_vgpu_bar0_traps); i++) {
		if (ctx->trap_count >= 256)
			break;
		ctx->trap_regs[ctx->trap_count].offset = nv_vgpu_bar0_traps[i].offset;
		ctx->trap_regs[ctx->trap_count].trapped = true;
		ctx->trap_count++;
	}

	/* Initialize MSI-X emulation */
	nv_vgpu_msix_init(ctx);

	if (vgpu->is_gb10b) {
		/*
		 * GB20B (DGX Spark GB10, 10de:2e12) physical register seeds
		 * captured from live spark-0 silicon:
		 *   NV_PMC_BOOT_0  (0x000)    = 0x1bb000a1 (GB20B rev A1)
		 *   NV_PMC_BOOT_1  (0x004)    = 0x00000000 (REAL physical path)
		 *   NV_PMC_BOOT_42 (0xa00)    = 0x1bba1000
		 *   GSP_HWCFG2     (0x1100f4) = 0x8187a7f7 (RISC-V enabled)
		 *   PGC6 GFW boot  (0x118128/0x118234) = 0x1 / 0xff
		 *   PTIMER PLM     (0x009430) = 0x10
		 *   VF fault/access buffer sizes (0xb83010/0xb83030/0xb83110)
		 */
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x000000) = 0x1bb000a1;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x000004) = 0x00000000;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x0005e0) = 0x000000ff; /* NV_PMC_ZB_SCRATCH_RESET_PLUS_2: FWSEC/SEC2 boot ready */
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x000a00) = 0x1bba1000;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x1100f4) = 0x8187a7f7;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x118128) = 0x00000001;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x118234) = 0x000000ff;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x009430) = 0x00000010;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0xB83010) = 0x00000800;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0xB83030) = 0x00000080;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0xB83110) = 0x00001000;
		/* SEC2 boot-ready scratch / idle EMEM queue state */
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x840c00) = 0x00000000;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x840c04) = 0x00000000;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x840c80) = 0x00000000;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x840c84) = 0x00000000;
		/* PCIe Gen3/x16 link caps mirror (NV_XTL_EP_PCFG_GPU @ 0x92000 + 0x6c/0x70 on GB20B) */
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x09206c) = 0x00000103;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x092070) = 0x01030000;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x08806c) = 0x00000103;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x088070) = 0x01030000;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x00006c) = 0x00000103;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x000070) = 0x01030000;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x088084) = 0x00000103;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x088088) = 0x01030000;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x000084) = 0x00000103;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x000088) = 0x01030000;
		vgpu->bar_emul_ctx = ctx;
		nv_vgpu_info(vgpu, "GB10B BAR0 emulation initialized (shadow=64MB, BOOT0=0x1bb000a1)");
		return 0;
	}

	if (vgpu->arch == VGSP_ARCH_GB202) {
		u64 fb = nv_vgpu_fb_emul_size(ctx->vgpu);
		u32 scale = 0, mag;

		while (scale < 15 && (fb >> (scale + 20)) > 0x3f)
			scale++;
		mag = (u32)(fb >> (scale + 20));
		while (scale < 15 && mag > 1 && !(mag & 1u)) {
			mag >>= 1;
			scale++;
		}

		/*
		 * GB202 (RTX 5090, 10de:2b85, 570.144) physical BAR0 seeds:
		 * FSP-COT boot path (THERM_I2CS_SCRATCH=0xff, FSP EMEM ch0 idle),
		 * unlocked GSP reset PLM, discrete VRAM size registers, and
		 * NV_EP_PCFGM Gen4 x16 link caps at 0x92000.
		 */
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x000000) = 0x1b2000a1;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x000004) = 0x00000000;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x000a00) = 0x1b2a1000;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x009430) = 0x00000010;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x100ce0) = ((mag & 0x3f) << 4) | (scale & 0xf);
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x1100f4) = 0x80000400;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x110100) = 0x00000010;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x110118) = 0x00000002;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x1103c4) = 0xfffff0ff;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x111668) = 0x00000001;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x118128) = 0x00000001;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x118234) = 0x000000ff;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x1183a4) = (u32)(fb >> 20);
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x82074c) = 0x00000001;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x8400f4) = 0x80000400;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x840100) = 0x00000010;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x840118) = 0x00000002;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x841668) = 0x00000001;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0xad00bc) = 0x000000ff;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0xB83010) = 0x00000800;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0xB83030) = 0x00000080;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0xB83110) = 0x00001000;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x003010) = 0x00000800;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x003030) = 0x00000080;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x003110) = 0x00001000;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x09206c) = 0x00000104;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x092070) = 0x01040000;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x088084) = 0x00000104;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x088088) = 0x01040000;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x000084) = 0x00000104;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x000088) = 0x01040000;

		/* Load GB202 VBIOS PROM from firmware file or live physical PROM window. */
		{
			const struct firmware *vbios_fw;
			int fw_ret = request_firmware(&vbios_fw, "gb202_vbios.bin",
						      &vgpu->pdev->dev);
			if (fw_ret == 0) {
				u32 copy_size = min_t(u32, vbios_fw->size,
						      NV_VGPU_VBIOS_MAX_SIZE);
				memcpy((u8 *)ctx->bar0_shadow + NV_VGPU_PROM_WINDOW_OFFSET,
				       vbios_fw->data, copy_size);
				release_firmware(vbios_fw);
				nv_vgpu_info(vgpu, "GB202 VBIOS loaded from gb202_vbios.bin (%u bytes)",
					     copy_size);
			} else if (vgpu->bars[0].vaddr &&
				   vgpu->bars[0].size >= NV_VGPU_PROM_WINDOW_OFFSET + NV_VGPU_VBIOS_MAX_SIZE) {
				memcpy_fromio((u8 *)ctx->bar0_shadow + NV_VGPU_PROM_WINDOW_OFFSET,
					      (u8 __iomem *)vgpu->bars[0].vaddr + NV_VGPU_PROM_WINDOW_OFFSET,
					      NV_VGPU_VBIOS_MAX_SIZE);
				nv_vgpu_info(vgpu, "GB202 VBIOS copied from physical PROM window");
			}
		}

		vgpu->bar_emul_ctx = ctx;
		nv_vgpu_info(vgpu, "GB202 BAR0 emulation initialized (shadow=64MB, BOOT0=0x1b2000a1, fb=%lluMB)",
			     (unsigned long long)(fb >> 20));
		return 0;
	}

	/*
	 * Seed PMC boot registers so the guest driver sees a REAL,
	 * PHYSICAL, non-virtual TU104 GPU. Values captured from the host's
	 * physical TU104 (RTX 2080 SUPER, PCI 0000:01:00.0):
	 *   NV_PMC_BOOT_0  (BAR0+0x000) = 0x164000a1  (arch TU104, rev A1)
	 *   NV_PMC_BOOT_1  (BAR0+0x004) = 0x00000000  (VGPU field = REAL,
	 *                                            no PV/VF - the guest
	 *                                            must take the physical
	 *                                            probe path, never a
	 *                                            para-virtual vGPU path)
	 *   NV_PMC_BOOT_42 (BAR0+0xa00) = 0x164a1000  (chip id / revision)
	 *
	 * The guest reads these via the VFIO-mmap'd shadow (and via VFIO
	 * region reads, which hit the same shadow). Without them the open
	 * driver's halmgrGetHalForGpu() fails and probe aborts with the
	 * "does not include the required GPU System Processor (GSP)" error.
	 */
	if (vgpu->arch == VGSP_ARCH_GA102) {
		u32 foff;
		u64 fb = nv_vgpu_fb_emul_size(ctx->vgpu);

		*(u32 *)((u8 *)ctx->bar0_shadow + 0x000) = 0xb72000a1;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x004) = 0x00000000;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0xa00) = 0x172a1000;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x1100f4) = 0x80000400;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x110118) = 0x00000002;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x111668) = 0x00000001;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x1183a4) = (u32)(fb >> 20);
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x82074c) = 0x00000001;
		for (foff = 0x824140; foff < 0x824180; foff += 4)
			*(u32 *)((u8 *)ctx->bar0_shadow + foff) = 0x00000001;
		for (foff = 0x8241c0; foff < 0x824200; foff += 4)
			*(u32 *)((u8 *)ctx->bar0_shadow + foff) = 0x00000002;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x8400f4) = 0x80000400;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x840100) = 0x00000010;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x840118) = 0x00000002;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x841668) = 0x00000001;
	} else {
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x000) = 0x164000a1;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x004) = 0x00000000;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0xa00) = 0x164a1000;
	}

	/*
	 * r654n: optional NV_PMC_BOOT_1 override (VGPU field, bits 17:16).
	 * See the module_param comment above.  Runtime A/B is available via
	 * /sys/kernel/debug/vgsp-vdisp/boot1 before a guest driver reload.
	 */
	if (nv_vgpu_boot1 >= 0) {
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x004) = (u32)nv_vgpu_boot1;
		nv_vgpu_info(vgpu, "boot1 override: BAR0+0x004 = 0x%08x",
			     (u32)nv_vgpu_boot1);
	}

	/*
	 * r654m: optional display-present fuse override.  A non-negative
	 * value sets NV_FUSE_STATUS_OPT_DISPLAY.DATA (BAR0+0x21c04 bit 0).
	 * See the module_param comment above.
	 */
	if (nv_vgpu_display_fuse >= 0) {
		u32 v = *(u32 *)((u8 *)ctx->bar0_shadow + 0x21c04);
		v = (v & ~1u) | ((u32)nv_vgpu_display_fuse & 1u);
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x21c04) = v;
		nv_vgpu_info(vgpu, "display fuse override: BAR0+0x21c04 = 0x%08x", v);
	}
	/*
	 * SESSION 155 CONT 32: display caps window seed (A/B, default 0).
	 * The guest NVIDIA display driver's NV_PGRAPH/NV_PDISP SYS_CAP /
	 * SYS_CAPB reads at BAR0+0x640000/0x640004 return 0 on the
	 * emulated vGPU, so the display subsystem selection sees
	 * UsableWindowCount=0, takes the base-channel path and fails the
	 * class-list check (0x927c) -> "Failed to select a display
	 * subsystem". Seed the NVC573 caps window (head0|SOR0,
	 * windows 0-7) so the driver selects the window path.
	 */
	if (READ_ONCE(nv_vgpu_disp_caps_seed)) {
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x640000) = 0x00000101;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x640004) = 0x000000ff;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x6405e8) = 0x00000085;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x640144) = 0x00000100;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x640608) = 0x003c0000;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x640680) = 0x0000021f;
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x640780) = 0x0000021f;
	}

	/*
	 * Pre-set the GSP secure-boot (GFW) completion state.
	 *
	 * During RmInitAdapter the guest driver waits for the GPU's
	 * post-FLR secure boot (kgspWaitForGfwBootOk -> gpuWaitForGfwBootComplete
	 * -> _gpuIsGfwBootCompleted_TU102 + kflcnWaitForHalt). On real hardware
	 * the boot ROM runs this automatically after reset; the driver only
	 * *waits* for it (it never kicks the falcon here). We present the
	 * "already booted" state so the wait succeeds immediately:
	 *   0x118128  NV_PGC6_AON_SECURE_SCRATCH_GROUP_05_PRIV_LEVEL_MASK
	 *             bit0 READ_PROTECTION_LEVEL0 = ENABLE (FWSEC lowered PLM)
	 *   0x118234  NV_PGC6_AON_SECURE_SCRATCH_GROUP_05_0_GFW_BOOT
	 *             bits7:0 PROGRESS = 0xFF (COMPLETED)
	 *   0x110100  GSP falcon CPUCTL bit4 = HALTED
	 *
	 * Driver-kicked falcon runs later (FWSEC/Booter) clear CPUCTL via
	 * STARTCPU; the GSP emulation thread re-completes those (see
	 * gsp_emu_poll_boot in gsp_emulation.c).
	 */
	*(u32 *)((u8 *)ctx->bar0_shadow + 0x118128) = 0x00000001;
	*(u32 *)((u8 *)ctx->bar0_shadow + 0x118234) = 0x000000ff;
	*(u32 *)((u8 *)ctx->bar0_shadow + 0x110100) = 0x00000010;

	/*
	 * More post-GFW-boot state the driver validates before/while booting
	 * GSP-RM:
	 *   0x1100f4  GSP falcon HWCFG2 bit10 RISCV = ENABLE. Checked by
	 *             kflcnIsRiscvCpuEnabled in kgspPrepareForBootstrap;
	 *             without it probe dies with "RISC-V core is not enabled".
	 *   0x009430  NV_PTIMER_TIME_PRIV_LEVEL_MASK bit4
	 *             WRITE_PROTECTION_LEVEL0 = ENABLE. FWSEC lowers PLMs
	 *             after GFW boot; driver asserts "Write to PTIMER
	 *             attempted even though Level 0 PLM is disabled" when
	 *             setting the GPU clock otherwise.
	 */
	*(u32 *)((u8 *)ctx->bar0_shadow + 0x1100f4) =
		(vgpu->arch == VGSP_ARCH_GA102) ? 0x80000400 : 0x00000400;
	*(u32 *)((u8 *)ctx->bar0_shadow + 0x009430) = 0x00000010;

	/*
	 * 0x100ce0  NV_PFB_PRI_MMU_LOCAL_MEMORY_RANGE - usable FB size.
	 * Encoded as fbSize = LOWER_MAG << (LOWER_SCALE + 20) (LOWER_SCALE
	 * bits 3:0, LOWER_MAG bits 9:4; kmemsysReadUsableFbSize_GP102).
	 * Set to 512MB (mag=1, scale=9 -> 1 << 29): on real hardware VBIOS
	 * devinit programs this after GFW boot; the guest driver's
	 * kgspPopulateWprMeta reads it via kmemsysGetUsableFbSize and uses
	 * it to compute the FRTS offset (fbSize - reservedFromEnd). With it
	 * 0, the FRTS offset underflows and FWSEC verification fails with
	 * "WPR2 initialized at an unexpected location". Must stay in
	 * lockstep with GSCI fb_length/frtsOffset and wpr2_addr_lo.
	 */
	{
		/*
		 * Derive the encoding from the mdev's emulated FB size:
		 * fbSize = MAG << (SCALE + 20), SCALE bits 3:0, MAG bits 9:4.
		 * 512 MiB -> mag=1 scale=9 -> 0x19 (the historical value);
		 * 1 GiB -> 0x1a; 2 GiB -> 0x1b. Sizes that are not exactly
		 * representable round down; the emulation keeps GSCI
		 * fb_length/frtsOffset derived from the same value, so the
		 * guest's fbSize - reserved arithmetic stays consistent.
		 */
		u64 fb = nv_vgpu_fb_emul_size(ctx->vgpu);
		u32 scale = 0, mag;

		/*
		 * Find the largest SCALE whose MAG fits the 6-bit field, then
		 * canonicalise: strip factors of two from MAG while SCALE can
		 * absorb them. 512 MiB -> mag=1,scale=9 -> 0x19 (the historical
		 * known-good value); 1 GiB -> 0x1a; 2 GiB -> 0x1b. Sizes that
		 * are not exactly representable round down.
		 */
		while (scale < 15 && (fb >> (scale + 20)) > 0x3f)
			scale++;
		mag = (u32)(fb >> (scale + 20));
		while (scale < 15 && mag > 1 && !(mag & 1u)) {
			mag >>= 1;
			scale++;
		}
		*(u32 *)((u8 *)ctx->bar0_shadow + 0x100ce0) =
			((mag & 0x3f) << 4) | (scale & 0xf);
	}

	/*
	 * NV_PCFG (BAR0+0x88000) - PCI config space mirror the driver reads
	 * via gpuReadBusConfigReg_HAL (GPU_BUS_CFG_RD32):
	 *   0x88084 NV_XVE_LINK_CAPABILITIES: MAX_LINK_SPEED 3:0 = 3 (8 GT/s,
	 *           Gen3), MAX_LINK_WIDTH 9:4 = 0x10 (x16).
	 *   0x88088 NV_XVE_LINK_CONTROL_STATUS: negotiated speed 19:16 = 3,
	 *           negotiated width 25:20 = 0x10 (x16).
	 * UVM's nvGpuOpsDeviceCreate -> getPCIELinkRateMBps ->
	 * kbifControlGetPCIEInfo -> kbifGetGpuLinkCapabilities reads 0x88084;
	 * zeros make calculatePCIELinkRateMBps log "Unknown PCIe speed" and
	 * return NV_ERR_INVALID_STATE, which fails cuInit
	 * (CUDA_ERROR_NOT_INITIALIZED in the guest).
	 *
	 * DEVICE_BASE(NV_PCFG) expands to 0 in this driver (nvmisc.h:
	 * "#define DEVICE_BASE(d) (0?d)"), so the read is actually
	 * gpuNvAddr + 0x84 - mirror the values at the low alias as well.
	 */
	*(u32 *)((u8 *)ctx->bar0_shadow + 0x88084) = 0x00000103;
	*(u32 *)((u8 *)ctx->bar0_shadow + 0x88088) = 0x01030000;
	*(u32 *)((u8 *)ctx->bar0_shadow + 0x00084) = 0x00000103;
	*(u32 *)((u8 *)ctx->bar0_shadow + 0x00088) = 0x01030000;
	/* Same values under the VF register window aliases, in case this
	 * driver reaches the config mirror through virtualRegPhysOffset. */
	*(u32 *)((u8 *)ctx->bar0_shadow + 0xB80084) = 0x00000103;
	*(u32 *)((u8 *)ctx->bar0_shadow + 0xB80088) = 0x01030000;
	*(u32 *)((u8 *)ctx->bar0_shadow + 0xB88084) = 0x00000103;
	*(u32 *)((u8 *)ctx->bar0_shadow + 0xB88088) = 0x01030000;
	*(u32 *)((u8 *)ctx->bar0_shadow + 0xC08084) = 0x00000103;
	*(u32 *)((u8 *)ctx->bar0_shadow + 0xC08088) = 0x01030000;

	/*
	 * Per-VF static sizes the driver reads through the VF register window
	 * (GPU_VREG_RD32 = BAR0 + sriovState.virtualRegPhysOffset, 0xB80000
	 * for a non-SRIOV virtual GPU). Both are read-only SIZE registers on
	 * real hardware; we pre-fill them so the local (non-RPC) paths agree
	 * with the GSP_RM_CONTROL replies in gsp_rm_emulation.c.
	 *
	 *  0x3010/0x3030 NV_VIRTUAL_FUNCTION_PRIV_MMU_FAULT_BUFFER_SIZE(0/1):
	 *      _VAL is in NVC369_BUF_SIZE (32B) units. 0x800 -> 64KB
	 *      replayable, 0x80 -> 4KB legacy; matches TU104_GMMU_*_SIZE.
	 *      kgmmuSetAndGetDefaultFaultBufferSize_TU102 writes SET_DEFAULT
	 *      (bit30) and reads _VAL back, so a pre-filled _VAL is all it
	 *      needs.
	 *  0x3110 NV_VIRTUAL_FUNCTION_PRIV_ACCESS_COUNTER_NOTIFY_BUFFER_SIZE:
	 *      UVM's uvmGetAccessCounterBufferSize_TU102 multiplies it by
	 *      NV_ACCESS_COUNTER_NOTIFY_BUF_SIZE (32B). 0x1000 -> 128KB, the
	 *      value the host's physical TU104 reports. Zero makes the
	 *      access-counter buffer a 0-byte allocation and cuInit fails in
	 *      uvmInitializeAccessCntrBuffer.
	 */
	*(u32 *)((u8 *)ctx->bar0_shadow + 0xB83010) = 0x00000800;
	*(u32 *)((u8 *)ctx->bar0_shadow + 0xB83030) = 0x00000080;
	*(u32 *)((u8 *)ctx->bar0_shadow + 0x003010) = 0x00000800;
	*(u32 *)((u8 *)ctx->bar0_shadow + 0x003030) = 0x00000080;
	*(u32 *)((u8 *)ctx->bar0_shadow + 0xB83110) = 0x00001000;
	*(u32 *)((u8 *)ctx->bar0_shadow + 0x003110) = 0x00001000;
	*(u32 *)((u8 *)ctx->bar0_shadow + 0xB8311C) = 0x00000000;
	*(u32 *)((u8 *)ctx->bar0_shadow + 0xB83118) = 0x00000000;


	/*
	 * Serve a valid VBIOS at the PROM window (BAR0+0x300000).
	 *
	 * The guest driver's physical GSP boot (kgspInitRm -> TU102 path)
	 * reads the VBIOS via NV_PROM_DATA (BAR0+0x300000) to extract the
	 * FWSEC ucode (mandatory on Turing: kgspGetFrtsSize is hardwired
	 * to 1MB, so FWSEC/FRTS cannot be skipped). Without a valid ROM
	 * signature the probe aborts with:
	 *   "kgspExtractVbiosFromRom_TU102: did not find valid ROM signature"
	 *
	 * The image is a dump of the host's physical TU104 VBIOS (read via
	 * its own PROM window), loaded from /lib/firmware/tu104_vbios.bin.
	 * Non-fatal if absent: probe then fails later in FWSEC, not here.
	 */
	{
		const struct firmware *vbios_fw;
		const char *vbios_name = (vgpu->arch == VGSP_ARCH_GA102) ?
					 "ga102_vbios.bin" : NV_VGPU_VBIOS_FW_NAME;
		int fw_ret = request_firmware(&vbios_fw, vbios_name,
					      &vgpu->pdev->dev);
		if (fw_ret == 0) {
			u32 copy_size = min_t(u32, vbios_fw->size,
					      NV_VGPU_VBIOS_MAX_SIZE);

			if (NV_VGPU_PROM_WINDOW_OFFSET + copy_size <= ctx->bar0_shadow_size) {
				memcpy((u8 *)ctx->bar0_shadow + NV_VGPU_PROM_WINDOW_OFFSET,
				       vbios_fw->data, copy_size);
				nv_vgpu_info(vgpu, "VBIOS loaded at BAR0+0x%x (%u bytes from %s)",
					     NV_VGPU_PROM_WINDOW_OFFSET, copy_size, vbios_name);
			} else {
				nv_vgpu_warn(vgpu, "VBIOS too large for PROM window (%u bytes)",
					     copy_size);
			}
			release_firmware(vbios_fw);
		} else if (vgpu->arch == VGSP_ARCH_GA102 && vgpu->bars[0].vaddr &&
			   vgpu->bars[0].size >= NV_VGPU_PROM_WINDOW_OFFSET + NV_VGPU_VBIOS_MAX_SIZE) {
			memcpy_fromio((u8 *)ctx->bar0_shadow + NV_VGPU_PROM_WINDOW_OFFSET,
				      (u8 __iomem *)vgpu->bars[0].vaddr + NV_VGPU_PROM_WINDOW_OFFSET,
				      NV_VGPU_VBIOS_MAX_SIZE);
			nv_vgpu_info(vgpu, "GA102 VBIOS copied from physical PROM window");
		} else {
			nv_vgpu_warn(vgpu, "VBIOS firmware %s not found (%d); "
				     "guest GSP boot will fail at ROM parse",
				     vbios_name, fw_ret);
		}
	}

	vgpu->bar_emul_ctx = ctx;
	WRITE_ONCE(nv_vgpu_vdisp_dbg_ctx, ctx);
	nv_vgpu_vdisp_debugfs_init();
	return 0;

err_free:
	kfree(ctx);
	return ret;
}

void nv_vgpu_bar_emul_cleanup(struct nv_vgpu_device *vgpu)
{
	struct nv_vgpu_bar_emul_ctx *ctx = vgpu->bar_emul_ctx;

	if (!ctx)
		return;

	if (READ_ONCE(nv_vgpu_vdisp_dbg_ctx) == ctx)
		WRITE_ONCE(nv_vgpu_vdisp_dbg_ctx, NULL);

	if (ctx->bar0_shadow)
		vfree(ctx->bar0_shadow);

	kfree(ctx);
	vgpu->bar_emul_ctx = NULL;
}

int nv_vgpu_bar_trap_register(struct nv_vgpu_device *vgpu, int bar_idx,
			       u32 offset, u32 size)
{
	struct nv_vgpu_bar_emul_ctx *ctx = vgpu->bar_emul_ctx;
	unsigned long flags;
	int i;

	if (!ctx || bar_idx != 0)
		return -EINVAL;

	spin_lock_irqsave(&ctx->shadow_lock, flags);

	for (i = 0; i < ctx->trap_count; i++) {
		if (ctx->trap_regs[i].offset == offset) {
			ctx->trap_regs[i].trapped = true;
			spin_unlock_irqrestore(&ctx->shadow_lock, flags);
			return 0;
		}
	}

	if (ctx->trap_count >= 256) {
		spin_unlock_irqrestore(&ctx->shadow_lock, flags);
		return -ENOSPC;
	}

	ctx->trap_regs[ctx->trap_count].offset = offset;
	ctx->trap_regs[ctx->trap_count].trapped = true;
	ctx->trap_count++;

	spin_unlock_irqrestore(&ctx->shadow_lock, flags);
	return 0;
}

int nv_vgpu_bar_untrap_register(struct nv_vgpu_device *vgpu, int bar_idx,
				 u32 offset)
{
	struct nv_vgpu_bar_emul_ctx *ctx = vgpu->bar_emul_ctx;
	unsigned long flags;
	int i;

	if (!ctx || bar_idx != 0)
		return -EINVAL;

	spin_lock_irqsave(&ctx->shadow_lock, flags);

	for (i = 0; i < ctx->trap_count; i++) {
		if (ctx->trap_regs[i].offset == offset) {
			ctx->trap_regs[i].trapped = false;
			spin_unlock_irqrestore(&ctx->shadow_lock, flags);
			return 0;
		}
	}

	spin_unlock_irqrestore(&ctx->shadow_lock, flags);
	return -ENOENT;
}

int nv_vgpu_bar_emul_read(struct nv_vgpu_device *vgpu, int bar_idx,
			   u64 offset, void *val, size_t size)
{
	struct nv_vgpu_bar_emul_ctx *ctx = vgpu->bar_emul_ctx;
	unsigned long flags;
	u8 *val8 = val;
	u16 *val16 = val;
	u32 *val32 = val;
	u64 *val64 = val;
	u64 msix_tbl_off, msix_pba_off;

	if (!ctx || bar_idx != 0 || offset + size > ctx->bar0_shadow_size)
		return -EINVAL;

	msix_tbl_off = vgpu->is_gb10b ? 0x00b90000ULL : GSP_EMU_MSIX_TABLE_OFFSET;
	msix_pba_off = vgpu->is_gb10b ? 0x00ba0000ULL : GSP_EMU_MSIX_PBA_OFFSET;

	/* Handle MSI-X Table reads */
	if (offset >= msix_tbl_off &&
	    offset < msix_tbl_off + NV_VGPU_MSIX_TABLE_SIZE) {
		u32 msix_offset = offset - msix_tbl_off;
		u64 v = nv_vgpu_msix_read_table(ctx, msix_offset, size);

		if (size == 4)
			*val32 = (u32)v;
		else if (size == 8)
			*val64 = v;
		return 0;
	}

	/* Handle MSI-X PBA reads */
	if (offset >= msix_pba_off &&
	    offset < msix_pba_off + NV_VGPU_MSIX_PBA_SIZE) {
		u64 v = nv_vgpu_msix_read_pba(ctx, size);

		if (size == 4)
			*val32 = (u32)v;
		else if (size == 8)
			*val64 = v;
		return 0;
	}

	if (vgpu->arch == VGSP_ARCH_GB202) {
		/* NV_EP_PCFGM (BAR0+0x92000..0x92fff) mirrors PCI config space */
		if (offset >= 0x92000ULL && offset + size <= 0x93000ULL) {
			memcpy(val, vgpu->pci_config + (offset - 0x92000ULL), size);
			return 0;
		}
		if (size == 4) {
			/* Live monotonic PTIMER + SCI secure timer */
			if (offset == 0x9400 || offset == 0x9410 ||
			    offset == 0xbb0080 || offset == 0xbb0084 ||
			    offset == 0x118f54 || offset == 0x118f58) {
				u64 ns = ktime_get_ns();

				*val32 = (offset == 0x9400 || offset == 0xbb0080 ||
					  offset == 0x118f54) ?
					 ((u32)ns & ~0x1fu) : (u32)(ns >> 32);
				return 0;
			}
			/* FSP EMEM ch0 data port read (NV_PFSP_EMEMD(0) = 0x8f2ac4) */
			if (offset == 0x8f2ac4) {
				spin_lock_irqsave(&ctx->shadow_lock, flags);
				{
					u32 emem_off = (ctx->sec2_ememc & 0xfffcu);
					u32 d = 0;

					if (ctx->sec2_resp_active &&
					    (emem_off / 4u) < ctx->sec2_resp_dwords)
						d = ctx->sec2_resp[emem_off / 4u];
					else if (emem_off + 4u <= sizeof(ctx->sec2_emem))
						memcpy(&d, ctx->sec2_emem + emem_off, 4);
					if (ctx->sec2_ememc & BIT(25)) { /* AINCR */
						u32 next = (emem_off + 4u) & 0xfffcu;
						ctx->sec2_ememc = (ctx->sec2_ememc & ~0xfffcu) | next;
					}
					*val32 = d;
				}
				spin_unlock_irqrestore(&ctx->shadow_lock, flags);
				return 0;
			}
			/* FSP EMEM ch0 control port read (NV_PFSP_EMEMC(0) = 0x8f2ac0) */
			if (offset == 0x8f2ac0) {
				spin_lock_irqsave(&ctx->shadow_lock, flags);
				*val32 = ctx->sec2_ememc;
				spin_unlock_irqrestore(&ctx->shadow_lock, flags);
				return 0;
			}
			/* Virtualized zero PCIe flush sysmem addr (never leak host PA) */
			if (offset == 0x8a1d58 || offset == 0x8a1d5c) {
				*val32 = 0;
				return 0;
			}
		}
	}

	if (vgpu->is_gb10b && size == 4) {
		static u32 gb10b_rd_log;

		/* Live monotonic PTIMER (NV_PTIMER_TIME_0/1 @ 0x9400/0x9410 and NV_USERMODE_TIME_0/1 @ 0xbb0080/0xbb0084).
		 * tmrGetTimeEx_GH100 requires TIME_0 low 5 bits == 0 (NSEC_SHIFT_MASK). */
		if (offset == 0x9400 || offset == 0x9410 ||
		    offset == 0xbb0080 || offset == 0xbb0084) {
			u64 ns = ktime_get_ns();

			*val32 = (offset == 0x9400 || offset == 0xbb0080) ?
				 ((u32)ns & ~0x1fu) : (u32)(ns >> 32);
			return 0;
		}
		/* SEC2 EMEM data port read (NV_PSEC_EMEMD(0) = 0x840ac4) */
		if (offset == 0x840ac4) {
			spin_lock_irqsave(&ctx->shadow_lock, flags);
			{
				u32 emem_off = (ctx->sec2_ememc & 0xfffcu);
				u32 d = 0;

				if (ctx->sec2_resp_active &&
				    (emem_off / 4u) < ctx->sec2_resp_dwords)
					d = ctx->sec2_resp[emem_off / 4u];
				else if (emem_off + 4u <= sizeof(ctx->sec2_emem))
					memcpy(&d, ctx->sec2_emem + emem_off, 4);
				if (ctx->sec2_ememc & BIT(25)) { /* AINCR */
					u32 next = (emem_off + 4u) & 0xfffcu;
					ctx->sec2_ememc = (ctx->sec2_ememc & ~0xfffcu) | next;
				}
				*val32 = d;
			}
			spin_unlock_irqrestore(&ctx->shadow_lock, flags);
			return 0;
		}
		/* SEC2 EMEM control port read */
		if (offset == 0x840ac0) {
			spin_lock_irqsave(&ctx->shadow_lock, flags);
			*val32 = ctx->sec2_ememc;
			spin_unlock_irqrestore(&ctx->shadow_lock, flags);
			return 0;
		}

		spin_lock_irqsave(&ctx->shadow_lock, flags);
		*val32 = *(u32 *)((u8 *)ctx->bar0_shadow + offset);
		spin_unlock_irqrestore(&ctx->shadow_lock, flags);

		static u64 last_rd_off = ~0ULL;

		if (gb10b_rd_log < 200 && offset != last_rd_off &&
		    offset != 0x9400 && offset != 0x9410 &&
		    offset != 0xbb0080 && offset != 0xbb0084 &&
		    offset != 0x840c80 && offset != 0x840c84 &&
		    offset != 0x840c00 && offset != 0x840c04) {
			last_rd_off = offset;
			gb10b_rd_log++;
			nv_vgpu_info(vgpu, "GB10B BAR0 RD #%u off=0x%llx -> 0x%08x",
				     gb10b_rd_log, offset, *val32);
		}
		return 0;
	}

	spin_lock_irqsave(&ctx->shadow_lock, flags);

	switch (size) {
	case 1:
		*val8 = *((u8 *)ctx->bar0_shadow + offset);
		break;
	case 2:
		*val16 = *(u16 *)((u8 *)ctx->bar0_shadow + offset);
		break;
	case 4:
		*val32 = *(u32 *)((u8 *)ctx->bar0_shadow + offset);
		break;
	case 8:
		*val64 = *(u64 *)((u8 *)ctx->bar0_shadow + offset);
		break;
	default:
		spin_unlock_irqrestore(&ctx->shadow_lock, flags);
		return -EINVAL;
	}

	spin_unlock_irqrestore(&ctx->shadow_lock, flags);
	return 0;
}

int nv_vgpu_bar_emul_write(struct nv_vgpu_device *vgpu, int bar_idx,
			    u64 offset, void *val, size_t size)
{
	struct nv_vgpu_bar_emul_ctx *ctx = vgpu->bar_emul_ctx;
	unsigned long flags;
	u8 *val8 = val;
	u16 *val16 = val;
	u32 *val32 = val;
	u64 *val64 = val;
	bool trapped = false;
	u64 msix_tbl_off;
	int i;

	if (!ctx || bar_idx != 0 || offset + size > ctx->bar0_shadow_size)
		return -EINVAL;

	msix_tbl_off = vgpu->is_gb10b ? 0x00b90000ULL : GSP_EMU_MSIX_TABLE_OFFSET;

	/* Handle MSI-X Table writes */
	if (offset >= msix_tbl_off &&
	    offset < msix_tbl_off + NV_VGPU_MSIX_TABLE_SIZE) {
		u32 msix_offset = offset - msix_tbl_off;
		u64 wv = (size == 4) ? (u64)*val32 : *val64;

		nv_vgpu_msix_write_table(ctx, msix_offset, wv, size);
		return 0;
	}

	/*
	 * Synchronous NV_PBUS_BAR0_WINDOW (0x1700) sliding PRAMIN window
	 * (BAR0+0x700000..0x7fffff, 1 MiB) <-> emulated VIDMEM (bars[1].vaddr).
	 * On each window switch, save the current PRAMIN contents back to the
	 * old VIDMEM base and load the new VIDMEM base into PRAMIN so multi-base
	 * BAR2/PRAMIN sequences (e.g. Windows WDDM kbusVerifyBar2 0x7ffc -> 0x30
	 * -> 0x7ffc) see exact hardware PRAMIN persistence.
	 */
	if (!vgpu->is_gb10b && size == 4 &&
	    (offset == 0x1700ULL ||
	     (vgpu->arch == VGSP_ARCH_GB202 && offset == 0x10fd40ULL))) {
		u32 w = *val32;
		u32 new_base = w & 0xFFFFFFu;
		u32 new_target = (w >> 24) & 0x3u;
		u64 fb_size = nv_vgpu_fb_emul_size(vgpu);
		u8 *fb = vgpu->bars[1].vaddr;
		u8 *pramin = (u8 *)ctx->bar0_shadow + 0x700000ULL;

		if (fb && ctx->bar0_shadow_size >= 0x800000ULL &&
		    (!ctx->bar0_win_valid || new_base != ctx->bar0_win_base ||
		     new_target != ctx->bar0_win_target)) {
			if (ctx->bar0_win_valid && ctx->bar0_win_target == 0) {
				u64 old_off = (u64)ctx->bar0_win_base << 16;

				if (old_off < fb_size) {
					size_t len = (size_t)min_t(u64, 0x100000ULL,
								   fb_size - old_off);
					gsp_phys_verbatim_fb_require_sysmem(
						vgpu, old_off, len, false);
					memcpy(fb + old_off, pramin, len);
				}
			}
			if (new_target == 0) {
				u64 new_off = (u64)new_base << 16;

				if (new_off < fb_size) {
					size_t len = (size_t)min_t(u64, 0x100000ULL,
								   fb_size - new_off);
					gsp_phys_verbatim_fb_require_sysmem(
						vgpu, new_off, len, false);
					memcpy(pramin, fb + new_off, len);
				} else {
					memset(pramin, 0, 0x100000ULL);
				}
			}
			ctx->bar0_win_base = new_base;
			ctx->bar0_win_target = new_target;
			ctx->bar0_win_valid = true;
		}
	}

	/*
	 * Hardware CPU interrupt tree W1C/W1S semantics (both GB10B and Turing,
	 * where [0xB81000..0xB82000) is excluded from sparse BAR0 mmap):
	 *  - 0xB81000..0xB8103C: CPU_INTR_LEAF[0..15] (W1C) + TOP sync
	 *  - 0xB81200..0xB8123C: CPU_INTR_LEAF_EN_SET[0..15] (W1S)
	 *  - 0xB81400..0xB8143C: CPU_INTR_LEAF_EN_CLEAR[0..15] (W1C)
	 *  - 0xB81608..0xB8160C: CPU_INTR_TOP_EN_SET[0..1] (W1S)
	 *  - 0xB81610..0xB81614: CPU_INTR_TOP_EN_CLEAR[0..1] (W1C)
	 */
	if (size == 4 && offset >= 0xB81000ULL && offset < 0xB81618ULL) {
		u32 w = *val32;

		if (offset >= 0xB81000ULL && offset < 0xB81040ULL) {
			u32 idx = (u32)((offset - 0xB81000ULL) >> 2);
			u32 subtree = idx >> 1;
			u32 *leaf, *top;

			spin_lock_irqsave(&ctx->shadow_lock, flags);
			leaf = (u32 *)((u8 *)ctx->bar0_shadow + 0xB81000ULL);
			top  = (u32 *)((u8 *)ctx->bar0_shadow + 0xB81600ULL);
			leaf[idx] &= ~w;
			if (leaf[subtree * 2u] | leaf[subtree * 2u + 1u])
				top[subtree >> 5] |= (1U << (subtree & 31u));
			else
				top[subtree >> 5] &= ~(1U << (subtree & 31u));
			spin_unlock_irqrestore(&ctx->shadow_lock, flags);
			return 0;
		}
		if (offset >= 0xB81200ULL && offset < 0xB81240ULL) {
			u32 idx = (u32)((offset - 0xB81200ULL) >> 2);
			u32 *en_set, *en_clr;

			spin_lock_irqsave(&ctx->shadow_lock, flags);
			en_set = (u32 *)((u8 *)ctx->bar0_shadow + 0xB81200ULL);
			en_clr = (u32 *)((u8 *)ctx->bar0_shadow + 0xB81400ULL);
			en_set[idx] |= w;
			en_clr[idx] = en_set[idx];
			spin_unlock_irqrestore(&ctx->shadow_lock, flags);
			return 0;
		}
		if (offset >= 0xB81400ULL && offset < 0xB81440ULL) {
			u32 idx = (u32)((offset - 0xB81400ULL) >> 2);
			u32 *en_set, *en_clr;

			spin_lock_irqsave(&ctx->shadow_lock, flags);
			en_set = (u32 *)((u8 *)ctx->bar0_shadow + 0xB81200ULL);
			en_clr = (u32 *)((u8 *)ctx->bar0_shadow + 0xB81400ULL);
			en_set[idx] &= ~w;
			en_clr[idx] = en_set[idx];
			spin_unlock_irqrestore(&ctx->shadow_lock, flags);
			return 0;
		}
		if (offset >= 0xB81608ULL && offset < 0xB81610ULL) {
			u32 idx = (u32)((offset - 0xB81608ULL) >> 2);
			u32 *en_set, *en_clr;

			spin_lock_irqsave(&ctx->shadow_lock, flags);
			en_set = (u32 *)((u8 *)ctx->bar0_shadow + 0xB81608ULL);
			en_clr = (u32 *)((u8 *)ctx->bar0_shadow + 0xB81610ULL);
			en_set[idx] |= w;
			en_clr[idx] = en_set[idx];
			spin_unlock_irqrestore(&ctx->shadow_lock, flags);
			return 0;
		}
		if (offset >= 0xB81610ULL && offset < 0xB81618ULL) {
			u32 idx = (u32)((offset - 0xB81610ULL) >> 2);
			u32 *en_set, *en_clr;

			spin_lock_irqsave(&ctx->shadow_lock, flags);
			en_set = (u32 *)((u8 *)ctx->bar0_shadow + 0xB81608ULL);
			en_clr = (u32 *)((u8 *)ctx->bar0_shadow + 0xB81610ULL);
			en_set[idx] &= ~w;
			en_clr[idx] = en_set[idx];
			spin_unlock_irqrestore(&ctx->shadow_lock, flags);
			return 0;
		}
	}

	if (vgpu->arch == VGSP_ARCH_GB202 && size == 4) {
		u32 w = *val32;

		if (offset == 0xB81640ULL) {
			u32 vec = w & 0xfffu;

			if (vec < 512u) {
				u32 leaf_idx = vec / 32u;
				u32 leaf_bit = vec % 32u;
				u32 subtree  = vec / 64u;
				u32 top_idx  = subtree / 32u;
				u32 top_bit  = subtree % 32u;
				u32 *leaf, *top;

				spin_lock_irqsave(&ctx->shadow_lock, flags);
				leaf = (u32 *)((u8 *)ctx->bar0_shadow + 0xB81000ULL);
				top  = (u32 *)((u8 *)ctx->bar0_shadow + 0xB81600ULL);
				leaf[leaf_idx] |= (1U << leaf_bit);
				top[top_idx]   |= (1U << top_bit);
				*(u32 *)((u8 *)ctx->bar0_shadow + 0xB81640ULL) = 0;
				spin_unlock_irqrestore(&ctx->shadow_lock, flags);
				if (vgpu->gsp_comm_ctx)
					gsp_emu_inject_completion_interrupt(
						vgpu->gsp_comm_ctx, 0);
			}
			return 0;
		}
		if (offset == 0x110004ULL) {
			spin_lock_irqsave(&ctx->shadow_lock, flags);
			*(u32 *)((u8 *)ctx->bar0_shadow + 0x110008ULL) &= ~w;
			spin_unlock_irqrestore(&ctx->shadow_lock, flags);
			return 0;
		}
		/* SCI timer offset 0 write clears TRIGGER bit 0 */
		if (offset == 0x118df4ULL) {
			spin_lock_irqsave(&ctx->shadow_lock, flags);
			*(u32 *)((u8 *)ctx->bar0_shadow + 0x118df4ULL) = w & ~1u;
			spin_unlock_irqrestore(&ctx->shadow_lock, flags);
			return 0;
		}
		/* FSP EMEM ch0 control port (NV_PFSP_EMEMC(0) = 0x8f2ac0) */
		if (offset == 0x8f2ac0) {
			spin_lock_irqsave(&ctx->shadow_lock, flags);
			ctx->sec2_ememc = w;
			spin_unlock_irqrestore(&ctx->shadow_lock, flags);
			return 0;
		}
		/* FSP EMEM ch0 data port (NV_PFSP_EMEMD(0) = 0x8f2ac4) */
		if (offset == 0x8f2ac4) {
			spin_lock_irqsave(&ctx->shadow_lock, flags);
			{
				u32 emem_off = (ctx->sec2_ememc & 0xfffcu);

				if (emem_off + 4u <= sizeof(ctx->sec2_emem))
					memcpy(ctx->sec2_emem + emem_off, &w, 4);
				if (ctx->sec2_ememc & BIT(24)) { /* AINCW */
					u32 next = (emem_off + 4u) & 0xfffcu;
					ctx->sec2_ememc = (ctx->sec2_ememc & ~0xfffcu) | next;
				}
			}
			spin_unlock_irqrestore(&ctx->shadow_lock, flags);
			return 0;
		}
		/* FSP EMEM ch0 command queue head (NV_PFSP_QUEUE_HEAD(0) = 0x8f2c00): trigger! */
		if (offset == 0x8f2c00) {
			u32 tail, dw0 = 0, dw1 = 0;
			u64 fmc_args_gpa = 0;
			u64 fb_sz = nv_vgpu_fb_emul_size(vgpu);
			bool got_cot = false;

			spin_lock_irqsave(&ctx->shadow_lock, flags);
			tail = *(u32 *)((u8 *)ctx->bar0_shadow + 0x8f2c04);
			*(u32 *)((u8 *)ctx->bar0_shadow + 0x8f2c00) = tail;
			if (tail >= 16u && tail + 4u <= sizeof(ctx->sec2_emem)) {
				memcpy(&dw0, ctx->sec2_emem + 0, 4);
				memcpy(&dw1, ctx->sec2_emem + 4, 4);
				if (dw1 == 0x1410de7eu && tail + 4u >= 868u) {
					memcpy(&fmc_args_gpa,
					       ctx->sec2_emem + 860u, 8);
					ctx->gb10b_fmc_args_gpa = fmc_args_gpa;
					ctx->gb10b_cot_pending = true;
					got_cot = true;
				}
			}
			ctx->sec2_resp[0] = 0xc0000000u;
			ctx->sec2_resp[1] = 0x1510de7eu;
			ctx->sec2_resp[2] = 0x00000000u;
			ctx->sec2_resp[3] = 0x00000014u;
			ctx->sec2_resp[4] = 0x00000000u;
			ctx->sec2_resp_dwords = 5u;
			ctx->sec2_resp_active = true;
			*(u32 *)((u8 *)ctx->bar0_shadow + 0x8f2c80) = 0x00000000u;
			*(u32 *)((u8 *)ctx->bar0_shadow + 0x8f2c84) = 0x00000010u;
			if (got_cot) {
				u32 wpr2_lo = (fb_sz >= 0x200000ULL) ?
					      (u32)(((fb_sz - 0x200000ULL) >> 12) << 4) : 0;
				u32 wpr2_hi = (fb_sz >= 0x100000ULL) ?
					      (u32)(((fb_sz - 0x100000ULL) >> 12) << 4) : 0x100000u;

				*(u32 *)((u8 *)ctx->bar0_shadow + 0x1fa824) = wpr2_lo;
				*(u32 *)((u8 *)ctx->bar0_shadow + 0x1fa828) = wpr2_hi;
				*(u32 *)((u8 *)ctx->bar0_shadow + 0x111388) = 0x00000080u;
				*(u32 *)((u8 *)ctx->bar0_shadow + 0x110040) = 0x00000000u;
				*(u32 *)((u8 *)ctx->bar0_shadow + 0x110044) = 0x00000000u;
			}
			spin_unlock_irqrestore(&ctx->shadow_lock, flags);
			nv_vgpu_info(vgpu, "GB202 FSP COT kick: head=0x%x tail=0x%x dw0=0x%08x dw1=0x%08x cot=%u fmc_args_gpa=0x%llx",
				     w, tail, dw0, dw1, got_cot, fmc_args_gpa);
			return 0;
		}
		/* FSP MSGQ ack (0x8f2c80/0x8f2c84) */
		if (offset == 0x8f2c80 || offset == 0x8f2c84) {
			spin_lock_irqsave(&ctx->shadow_lock, flags);
			*(u32 *)((u8 *)ctx->bar0_shadow + offset) = w;
			if (*(u32 *)((u8 *)ctx->bar0_shadow + 0x8f2c80) ==
			    *(u32 *)((u8 *)ctx->bar0_shadow + 0x8f2c84))
				ctx->sec2_resp_active = false;
			spin_unlock_irqrestore(&ctx->shadow_lock, flags);
			return 0;
		}
	}

	if (vgpu->is_gb10b && size == 4) {
		static u32 gb10b_wr_log;
		u32 w = *val32;
		if (offset == 0xB81640ULL) {
			u32 vec = w & 0xfffu;

			if (vec < 512u) {
				u32 leaf_idx = vec / 32u;
				u32 leaf_bit = vec % 32u;
				u32 subtree  = vec / 64u;
				u32 top_idx  = subtree / 32u;
				u32 top_bit  = subtree % 32u;
				u32 *leaf, *top;

				spin_lock_irqsave(&ctx->shadow_lock, flags);
				leaf = (u32 *)((u8 *)ctx->bar0_shadow + 0xB81000ULL);
				top  = (u32 *)((u8 *)ctx->bar0_shadow + 0xB81600ULL);
				leaf[leaf_idx] |= (1U << leaf_bit);
				top[top_idx]   |= (1U << top_bit);
				*(u32 *)((u8 *)ctx->bar0_shadow + 0xB81640ULL) = 0;
				spin_unlock_irqrestore(&ctx->shadow_lock, flags);
				if (vgpu->gsp_comm_ctx)
					gsp_emu_inject_completion_interrupt(
						vgpu->gsp_comm_ctx, 0);
			}
			return 0;
		}
		if (offset == 0x110004ULL) {
			spin_lock_irqsave(&ctx->shadow_lock, flags);
			*(u32 *)((u8 *)ctx->bar0_shadow + 0x110008ULL) &= ~w;
			spin_unlock_irqrestore(&ctx->shadow_lock, flags);
			return 0;
		}

		/* SEC2 EMEM control port (NV_PSEC_EMEMC(0) = 0x840ac0) */
		if (offset == 0x840ac0) {
			spin_lock_irqsave(&ctx->shadow_lock, flags);
			ctx->sec2_ememc = w;
			spin_unlock_irqrestore(&ctx->shadow_lock, flags);
			return 0;
		}
		/* SEC2 EMEM data port (NV_PSEC_EMEMD(0) = 0x840ac4) */
		if (offset == 0x840ac4) {
			spin_lock_irqsave(&ctx->shadow_lock, flags);
			{
				u32 emem_off = (ctx->sec2_ememc & 0xfffcu);

				if (emem_off + 4u <= sizeof(ctx->sec2_emem))
					memcpy(ctx->sec2_emem + emem_off, &w, 4);
				if (ctx->sec2_ememc & BIT(24)) { /* AINCW */
					u32 next = (emem_off + 4u) & 0xfffcu;
					ctx->sec2_ememc = (ctx->sec2_ememc & ~0xfffcu) | next;
				}
			}
			spin_unlock_irqrestore(&ctx->shadow_lock, flags);
			return 0;
		}
		/* SEC2 EMEM command queue head (NV_PSEC_QUEUE_HEAD(0) = 0x840c00): trigger! */
		if (offset == 0x840c00) {
			u32 tail, dw0 = 0, dw1 = 0;
			u64 fmc_args_gpa = 0;
			bool got_cot = false;

			spin_lock_irqsave(&ctx->shadow_lock, flags);
			tail = *(u32 *)((u8 *)ctx->bar0_shadow + 0x840c04);
			*(u32 *)((u8 *)ctx->bar0_shadow + 0x840c00) = tail;
			if (tail >= 16u && tail + 4u <= sizeof(ctx->sec2_emem)) {
				memcpy(&dw0, ctx->sec2_emem + 0, 4);
				memcpy(&dw1, ctx->sec2_emem + 4, 4);
				/*
				 * COT v2 NVDM packet: dw1 == 0x1410de7e; last 8 bytes
				 * of the COT payload are gspBootArgsSysmemOffset (fmc_args GPA).
				 */
				if (dw1 == 0x1410de7eu && tail + 4u >= 868u) {
					memcpy(&fmc_args_gpa,
					       ctx->sec2_emem + 860u, 8);
					ctx->gb10b_fmc_args_gpa = fmc_args_gpa;
					ctx->gb10b_cot_pending = true;
					got_cot = true;
				}
			}
			/* Queue 20-byte SEC2 MSGQ success response (matching live GB20B silicon). */
			ctx->sec2_resp[0] = 0xc0000000u;
			ctx->sec2_resp[1] = 0x1510de7eu;
			ctx->sec2_resp[2] = 0x00000000u;
			ctx->sec2_resp[3] = 0x00000014u;
			ctx->sec2_resp[4] = 0x00000000u;
			ctx->sec2_resp_dwords = 5u;
			ctx->sec2_resp_active = true;
			*(u32 *)((u8 *)ctx->bar0_shadow + 0x840c80) = 0x00000000u;
			*(u32 *)((u8 *)ctx->bar0_shadow + 0x840c84) = 0x00000010u;
			if (got_cot) {
				/* Mark GSP RISC-V core active and GSP-FMC boot status = 0 (OK) */
				*(u32 *)((u8 *)ctx->bar0_shadow + 0x111388) = 0x00000180u;
				*(u32 *)((u8 *)ctx->bar0_shadow + 0x1100f4) = 0x818787f7u;
				*(u32 *)((u8 *)ctx->bar0_shadow + 0x110040) = 0x00000000u;
				*(u32 *)((u8 *)ctx->bar0_shadow + 0x110044) = 0x00000000u;
			}
			spin_unlock_irqrestore(&ctx->shadow_lock, flags);
			nv_vgpu_info(vgpu, "GB10B SEC2 COT kick: head=0x%x tail=0x%x dw0=0x%08x dw1=0x%08x cot=%u fmc_args_gpa=0x%llx",
				     w, tail, dw0, dw1, got_cot, fmc_args_gpa);
			return 0;
		}
		/* SEC2 MSGQ ack */
		if (offset == 0x840c80 || offset == 0x840c84) {
			spin_lock_irqsave(&ctx->shadow_lock, flags);
			*(u32 *)((u8 *)ctx->bar0_shadow + offset) = w;
			if (*(u32 *)((u8 *)ctx->bar0_shadow + 0x840c80) ==
			    *(u32 *)((u8 *)ctx->bar0_shadow + 0x840c84))
				ctx->sec2_resp_active = false;
			spin_unlock_irqrestore(&ctx->shadow_lock, flags);
			return 0;
		}

		if (gb10b_wr_log < 120 &&
		    offset != 0x110c00 && offset != 0x840c04) {
			gb10b_wr_log++;
			nv_vgpu_info(vgpu, "GB10B BAR0 WR #%u off=0x%llx <- 0x%08x",
				     gb10b_wr_log, offset, w);
		}
	}

	spin_lock_irqsave(&ctx->shadow_lock, flags);

	for (i = 0; i < ctx->trap_count; i++) {
		if (ctx->trap_regs[i].offset == offset && ctx->trap_regs[i].trapped) {
			trapped = true;
			ctx->trap_regs[i].value = (size == 4) ? *val32 : (u32)*val64;
			ctx->trap_regs[i].is_write = true;
			break;
		}
	}

	switch (size) {
	case 1:
		*((u8 *)ctx->bar0_shadow + offset) = *val8;
		break;
	case 2:
		*(u16 *)((u8 *)ctx->bar0_shadow + offset) = *val16;
		break;
	case 4:
		*(u32 *)((u8 *)ctx->bar0_shadow + offset) = *val32;
		break;
	case 8:
		*(u64 *)((u8 *)ctx->bar0_shadow + offset) = *val64;
		break;
	default:
		spin_unlock_irqrestore(&ctx->shadow_lock, flags);
		return -EINVAL;
	}

	spin_unlock_irqrestore(&ctx->shadow_lock, flags);

	if (trapped) {
		nv_vgpu_dbg(vgpu, "BAR0 trap: offset=0x%llx, size=%zu, write=0x%x",
			    offset, size, (size == 4) ? *val32 : (u32)*val64);
		nv_vgpu_gsp_rpc_bar_trap(vgpu, offset, 1, size, *(u64 *)val, 0, NULL);
	}

	return 0;
}

int nv_vgpu_bar_emul_handle_fault(struct nv_vgpu_device *vgpu,
				   unsigned long addr, bool write)
{
	struct nv_vgpu_bar_emul_ctx *ctx = vgpu->bar_emul_ctx;
	struct nv_vgpu_bar *bar = &vgpu->bars[0];
	u64 offset = addr - (unsigned long)bar->vaddr;
	u32 val = 0;
	int ret;

	if (!ctx || !bar->mapped || !bar->trapped)
		return -EINVAL;

	if (write) {
		ret = nv_vgpu_bar_emul_write(vgpu, 0, offset, &val, 4);
	} else {
		ret = nv_vgpu_bar_emul_read(vgpu, 0, offset, &val, 4);
	}

	return ret;
}