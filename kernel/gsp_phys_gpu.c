// SPDX-License-Identifier: GPL-2.0
/*
 * Physical GPU ownership for the real-GSP execution backend.
 *
 * The vGPU work path executes guest pushes on the physical GPU. To talk to
 * the real GSP firmware the module must own the device: the distribution
 * driver is unbound (reversibly) and this module's pci_driver claims the
 * GPU, maps its BARs, and exposes the registers the backend needs.
 *
 * !!! HOST-FREEZE HAZARD (observed twice, 2026-09-30) !!!
 * Unbinding the distribution driver lets this laptop's dGPU board
 * power-gate (D3cold allowed, xHCI on the same board logs "root hub lost
 * power or was reset"). Re-binding the distribution driver must then
 * power the board back up, and that intermittently fails: the GPU never
 * answers config reads again ("not ready ... after resume; waiting" from
 * pci_bridge_wait_for_secondary_bus) and the host hard-freezes within a
 * minute with no crash record (no oops, pstore empty, journal stops).
 * Both observed freezes followed an nvidia unbind/rebind (a sysfs
 * unbind/bind test, and a claim/release cycle held only ~5 s vs the ~8 s
 * of the cycles that survived). Nothing in the module's own code
 * crashed; the trigger is the loss of the dGPU power domain.
 *
 * Mitigation (implemented here): before the unbind, the whole board - the
 * GPU, its same-vendor sibling functions on the bus (audio, xHCI, UCSI)
 * and the upstream root port - is locked into D0 with
 * pm_runtime_forbid() and pci_d3cold_disable(). The locks are held across
 * the whole unbind -> claim -> release window. The GPU config ID and the
 * root-port link status are re-read after the claim and again before
 * rebinding the distribution driver; an unresponsive board aborts the
 * handoff and the locks are deliberately left in place. The root-port lock
 * is the load-bearing one: once the port cannot enter D3, a driverless
 * GPU's own D3hot alone cannot cut the board rail. The GPU-side runtime-PM
 * forbid is best-effort only, because the distribution driver's remove may
 * itself consume the GPU's runtime-PM reference and a udev bind rule can
 * re-allow GPU runtime PM; the port lock and no_d3cold are the real
 * guarantees, backed by an extra runtime-PM usage reference taken once the
 * device is ours (gsp_phys_runtime_ref_hold()). Residual risk: a platform
 * power cut that is not driven by PCI D3 (EC/SMI or thermal) has the same
 * signature; if it happens, do not retry in that boot.
 *
 * Therefore claim now requires BOTH gsp_phys_gpu=1 AND
 * gsp_phys_hazard_ack=1, and must not be enabled without a reviewed
 * recovery plan. The normal emulation path (module load, mdev, VM) does
 * not unbind anything and is unaffected. The execution backend must be
 * redesigned to not unbind the distribution driver (host-RM proxy), see
 * the handoff.
 *
 * Disabled by default (gsp_phys_gpu=N). Claim only when no VM holds an mdev.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/pm_runtime.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/jiffies.h>
#include <linux/preempt.h>
#include <linux/slab.h>
#include <linux/elf.h>
#include <linux/crc32.h>
#include <linux/firmware.h>
#include <linux/string.h>
#include <linux/workqueue.h>
#include <linux/dma-mapping.h>
#include <linux/iommu.h>
#include <linux/mm.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/pagemap.h>
#include <linux/shmem_fs.h>
#include <linux/highmem.h>
#include <linux/clk.h>
#ifdef CONFIG_INTERCONNECT
#include <linux/interconnect.h>
#endif

#include "nvidia-vgpu-vfio.h"
#include "gsp_phys_gpu.h"
#include "vgsp_debug.h"
#include <linux/xarray.h>
#include "gsp_phys_boot.h"
#include "gsp_phys_booter.h"
#include "gsp_phys_verbatim.h"
#include "gsp_phys_fwsec.h"
#include "gsp_sema_service.h"
#include "vgsp_host_video.h"
#include "vgsp_nova_core.h"

#define GSP_PHYS_VENDOR			0x10de
#define GSP_PHYS_DEVICE			0x1ed3
#define GSP_PHYS_DEVICE_GA102		0x2204
#define GSP_PHYS_DEVICE_GA104		VGSP_PCI_DEVICE_GA104_RTXA4000 /* RTX A4000 */
#define GSP_PHYS_DEVICE_AD102		VGSP_PCI_DEVICE_AD102_RTX4090  /* RTX 4090 */
#define GSP_PHYS_DEVICE_GB10B		0x2e12
#define GSP_PHYS_DEVICE_GB202		0x2b85

static bool gsp_phys_gb10b_clk_boost = true;
module_param_named(gsp_phys_gb10b_clk_boost, gsp_phys_gb10b_clk_boost,
		   bool, 0644);
MODULE_PARM_DESC(gsp_phys_gb10b_clk_boost,
		 "Boost GB10B SoC GPC/SYS/UPROC/NVD clocks and interconnect bandwidth to Fmax via Tegra BPMP on claim (default 1)");

#define GSP_PHYS_GB10B_MAX_CLKS		6

/*
 * GSP firmware to run on the claimed GPU (backend rung 2). Default matches
 * the distribution driver that manages the physical GPU on this host; can be
 * overridden with gsp_phys_fw=<name, without /lib/firmware prefix>.
 */
#define GSP_PHYS_FW_DEFAULT		"nvidia/570.211.01/gsp_tu10x.bin"
#define GSP_PHYS_FW_DEFAULT_GA102	"nvidia/ga102/gsp/gsp-570.144.bin"
#define GSP_PHYS_FW_FALLBACK_GA102	"nvidia/570.144/gsp_ga10x.bin"
#define GSP_PHYS_FW_DEFAULT_AD102	"nvidia/ad102/gsp/gsp-570.144.bin"
#define GSP_PHYS_FW_FALLBACK_AD102	"nvidia/570.144/gsp_ga10x.bin"
#define GSP_PHYS_FW_DEFAULT_GB10B	"nvidia/580.178.04/gsp_ga10x.bin"
#define GSP_PHYS_FW_DEFAULT_GB202	"nvidia/gb202/gsp/gsp-570.144.bin"
#define GSP_PHYS_FW_FALLBACK_GB202	"nvidia/570.144/gsp_ga10x.bin"

/*
 * Signature section of the GSP-RM ELF the booter verifies against
 * (TU104=tu10x, GA102=ga10x, AD102=ad10x, GB10B=gb20y, GB202=gb20x).
 */
#define GSP_PHYS_FW_SIGNATURE_SECTION		".fwsignature_tu10x"
#define GSP_PHYS_FW_SIGNATURE_SECTION_GA102	".fwsignature_ga10x"
#define GSP_PHYS_FW_SIGNATURE_SECTION_AD102	".fwsignature_ad10x"
#define GSP_PHYS_FW_SIGNATURE_SECTION_GB10B	".fwsignature_gb20y"
#define GSP_PHYS_FW_SIGNATURE_SECTION_GB202	".fwsignature_gb20x"

static char *gsp_phys_fw_name;
module_param_named(gsp_phys_fw, gsp_phys_fw_name, charp, 0644);
MODULE_PARM_DESC(gsp_phys_fw, "GSP firmware image to load (default auto per GPU: tu10x, ga102, ad102, gb10b, gb202)");

/*
 * Set by gsp_phys_fw_load() when gsp_phys_fw named an image other than the
 * per-GPU default or its fallback.
 */
static bool gsp_phys_fw_loaded_override;

static char *gsp_phys_bdf_param;
module_param_named(gsp_phys_bdf, gsp_phys_bdf_param, charp, 0644);
MODULE_PARM_DESC(gsp_phys_bdf, "Optional PCI BDF filter (e.g. 0000:81:00.0) to target a single GPU on multi-GPU hosts");

static bool gsp_phys_auto_resume = true;
module_param_named(gsp_phys_auto_resume, gsp_phys_auto_resume, bool, 0644);
MODULE_PARM_DESC(gsp_phys_auto_resume, "Attempt pm_runtime_get_sync() on runtime-suspended non-Optimus GPUs before claim (default 1)");

/*
 * Second gate for the claim path: gsp_phys_gpu=1 alone is not enough.
 * The claim unbinds the distribution driver, which can power-gate the
 * dGPU board and hard-freeze the host on the rebind (see the hazard note
 * at the top of this file). Requiring an explicit acknowledgement keeps
 * a copied command line from ever re-triggering it.
 */
static bool gsp_phys_hazard_ack;
module_param_named(gsp_phys_hazard_ack, gsp_phys_hazard_ack, bool, 0644);
MODULE_PARM_DESC(gsp_phys_hazard_ack,
		 "Acknowledge the host-freeze hazard of unbinding the distribution driver; required in addition to gsp_phys_gpu=1 (default 0)");

/*
 * Ownership selector (P1). Default 0 keeps the supervised module-owned
 * behavior: gsp_phys_gpu=1 claims and boots at module load and releases at
 * rmmod. With 1, module load claims nothing; the first mdev create starts the
 * refcounted backend session (claim+boot asynchronously, so mdev create never
 * blocks) and the last mdev remove stops and releases it after the emulation
 * thread is stopped. Requires gsp_phys_gpu=1 and gsp_phys_hazard_ack=1; every
 * failure is fail-open - the backend stays OFF and the mdev keeps working on
 * the existing emulation path. READY is set only once the live GSP-RM session
 * is usable (gsp_phys_boot_rm_ready()); a claim whose boot did not come up is
 * released fail-open.
 */
static bool gsp_phys_mdev_owned_param;
module_param_named(gsp_phys_mdev_owned, gsp_phys_mdev_owned_param, bool, 0644);
MODULE_PARM_DESC(gsp_phys_mdev_owned,
		 "Let the first mdev create claim/boot the physical GPU and the last remove release it; requires gsp_phys_gpu=1 + gsp_phys_hazard_ack=1 (default 0)");

/*
 * P2 static-config identity overlay (default 0). When set, the guest's
 * GET_GSP_STATIC_INFO reply takes the GPU name, short name and VBIOS identity
 * from the live backend snapshot (bounded 2 s wait, then fail-open to the
 * emulated reply). FB geometry, masks, engine caps, PDE bases and handles
 * stay emulated in this phase. One-line rollback: gsp_phys_static_live=0.
 */
static bool gsp_phys_static_live_param;
vgsp_dbg_param_named(gsp_phys_static_live, gsp_phys_static_live_param, bool, 0644);
vgsp_dbg_param_desc(gsp_phys_static_live,
		 "Overlay the live GPU name/short-name/VBIOS identity onto the emulated GET_GSP_STATIC_INFO reply (default 0: emulated reply unchanged; falls back on any miss)");

bool gsp_phys_static_live_enabled(void)
{
	return gsp_phys_static_live_param;
}

/*
 * P3 read-only control forwarding (default 0). When set, a whitelist of
 * side-effect-free GSP_RM_CONTROL queries (BUS_GET_PCI_BAR_INFO,
 * BUS_GET_INFO_V2, FB_GET_INFO_V2, INTERNAL_GMMU_GET_STATIC_INFO) is sent to
 * the live backend with the snapshot's adopted internal handles; every miss
 * (no READY session, no valid snapshot, unmappable handle, backend
 * error/timeout, malformed reply) falls back to the emulated handler. One-line
 * rollback: gsp_phys_ctrl_forward=0.
 */
static bool gsp_phys_ctrl_forward_param;
vgsp_dbg_param_named(gsp_phys_ctrl_forward, gsp_phys_ctrl_forward_param, bool, 0644);
vgsp_dbg_param_desc(gsp_phys_ctrl_forward,
		 "Forward a whitelist of read-only GSP_RM_CONTROL queries to the live backend session (default 0: emulated control replies unchanged; falls back on any miss)");

bool gsp_phys_ctrl_forward_enabled(void)
{
	return gsp_phys_ctrl_forward_param;
}

/*
 * Server-managed GR context buffers (default 0). When set, the pre-boot
 * SET_REGISTRY profile is the variant with RMSetClientRMAllocatedCtxBuffer=0:
 * the GSP-RM allocates and commits the GR engine context on the physical-RM
 * path instead of requiring a client-owned-buffer GPU_PROMOTE_CTX (the flow
 * that kept returning NV_ERR_INVALID_STATE in every promote shape). The
 * registry key is read once at GPU init, so the profile is selected at boot
 * prime; a runtime change has no effect until the next boot.
 */
static bool gsp_phys_srv_ctxbuf_param;
vgsp_dbg_param_named(gsp_phys_srv_ctxbuf, gsp_phys_srv_ctxbuf_param, bool, 0644);
vgsp_dbg_param_desc(gsp_phys_srv_ctxbuf,
		 "Send the SET_REGISTRY profile with RMSetClientRMAllocatedCtxBuffer=0 so the GSP-RM manages the GR context buffers (default 0: host default profile, client-managed ctx buffers)");

bool gsp_phys_srv_ctxbuf_value(void)
{
	return gsp_phys_srv_ctxbuf_param;
}

/*
 * Server-managed GR context client-commit mode. 1 (default): map the
 * server/client MAIN at the ladder ctx VA, GPU_INITIALIZE_CTX installs the
 * memdesc, then the UVM-shape VA-only promote (bInitialize=0). 2 = client
 * (V6) variant only: no INITIALIZE_CTX and one combined PA+VA MAIN entry
 * with bInitialize=1, bNonmapped=0 (the init half plus the promote half), so
 * the first ctxsw initializes from the golden image. 0 = pure
 * server-managed, no client controls.
 */
static int gsp_phys_srv_ctxcommit_param = 1;
module_param_named(gsp_phys_rmcall_srv_ctxcommit, gsp_phys_srv_ctxcommit_param,
		   int, 0644);
MODULE_PARM_DESC(gsp_phys_rmcall_srv_ctxcommit,
		 "Server-managed GR ctx client commit: 1 = INITIALIZE_CTX + VA-only promote (default), 2 = V6 client combined init+VA entry without INITIALIZE_CTX, 0 = none");

bool gsp_phys_srv_ctxcommit_value(void)
{
	return gsp_phys_srv_ctxcommit_param != 0;
}

/*
 * Force the srv-ctx-commit CLIENT fallback (default 0): when set, a
 * server-reported MAIN context buffer is ignored and the client MAIN
 * INITIALIZE_CTX + VA-only promote path runs even after an initialized aux
 * entry made the server materialize a MAIN (the server-MAIN PA-only promote
 * then returns 0x1f and aborts the ladder).
 */
static bool gsp_phys_srv_main_ignore_param;
vgsp_dbg_param_named(gsp_phys_rmcall_srv_main_ignore,
		   gsp_phys_srv_main_ignore_param, bool, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_srv_main_ignore,
		 "1 = ignore the server-reported MAIN ctx buffer in the srv-ctx commit and force the client INITIALIZE_CTX+VA promote fallback");

bool gsp_phys_srv_main_ignore_value(void)
{
	return gsp_phys_srv_main_ignore_param;
}

int gsp_phys_srv_ctxcommit_mode(void)
{
	return gsp_phys_srv_ctxcommit_param;
}

/*
 * Force one channel-alloc variant id on the GR ladder (default 0 = the
 * promote-mode-selected default). 5 = V5 (client memdescs, no skip-ctxbuffer;
 * the server books its managed engine context), 6 = V6 (SKIP_CTXBUFFER_ALLOC,
 * KMD-managed: the server skips the ctx-buffer map/book, so a client VA-only
 * promote can add and commit the engine context VA).
 */
static int gsp_phys_rmcall_channel_param;
vgsp_dbg_param_named(gsp_phys_rmcall_channel, gsp_phys_rmcall_channel_param,
		   int, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_channel,
		 "Force one GR channel-alloc variant id (1/3/4/5/6); 0 = mode-selected default walk");

int gsp_phys_rmcall_channel_value(void)
{
	return gsp_phys_rmcall_channel_param;
}

/*
 * FWCLIENT promote entry-selection mask (mode 24 bisection; default 0x3f =
 * all six reference non-3D buffers). Bit i selects emitted entry i:
 * 0 MAIN, 1 PM, 2 PATCH, 3 FECS_EVENT, 4 PRIV_ACCESS_MAP,
 * 5 UNRESTRICTED_PRIV_ACCESS_MAP. Lets a bisection isolate which entry the
 * server refuses without a rebuild.
 */
static u32 gsp_phys_rmcall_fwclient_mask_param = 0x3fu;
module_param_named(gsp_phys_rmcall_fwclient_mask,
		   gsp_phys_rmcall_fwclient_mask_param, uint, 0644);
MODULE_PARM_DESC(gsp_phys_rmcall_fwclient_mask,
		 "Bitmask (default 0x3f) selecting the mode-24 FWCLIENT promote entries to emit: bit0 MAIN, bit1 PM, bit2 PATCH, bit3 FECS_EVENT, bit4 PRIV_ACCESS_MAP, bit5 UNRESTRICTED_PRIV_ACCESS_MAP");

u32 gsp_phys_rmcall_fwclient_mask_value(void)
{
	return gsp_phys_rmcall_fwclient_mask_param;
}

/*
 * Mode-28 golden execution channel shape bisection (default 7 = the full
 * client-visible target). Bits: 0 GPFIFO ring (gpFifoOffset=VA_GPFIFO), 1
 * gpFifoEntries=8 (else the captured 32), 2 sysmem USERD chunk memdesc
 * (else the captured FBMEM slice). Every shape keeps the captured channel
 * flags and the FBMEM instance/RAMFC/mthd slices; the bitmask exists because
 * the golden9-promote + GR-object-construct sequence deadlocks with the full
 * shape attached, so the poison must be bisected without a rebuild per step.
 */
static u32 gsp_phys_rmcall_golden_exec_shape_param = 7u;
vgsp_dbg_param_named(gsp_phys_rmcall_golden_exec_shape,
		   gsp_phys_rmcall_golden_exec_shape_param, uint, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_golden_exec_shape,
		 "Mode-28 golden execution channel shape bitmask (default 7): bit0 GPFIFO ring at VA_GPFIFO, bit1 gpFifoEntries=8 (else 32), bit2 sysmem USERD chunk (else FBMEM slice)");

u32 gsp_phys_rmcall_golden_exec_shape_value(void)
{
	return gsp_phys_rmcall_golden_exec_shape_param;
}

/*
 * Golden-image replay (default 0). When set (and gsp_phys_gpu=1), the rm-call
 * ladder's stage 3 replays the stock client's post-load golden-image channel
 * allocations (kgraphicsCreateGoldenImageChannel: a separate
 * FERMI_VASPACE_A, the GPFIFO pushbuffer as physical NV01_MEMORY_SYSTEM plus
 * its NV50_MEMORY_VIRTUAL mapping, the client USERD, a device-parented
 * TURING_CHANNEL_GPFIFO_A and a TURING_A 3D object) before the ladder's own
 * channel, so the server-side GR-instance state the GR engine-context commit
 * needs exists. With 0 the ladder is byte-identical to before.
 */
static bool gsp_phys_rmcall_golden_param;
module_param_named(gsp_phys_rmcall_golden, gsp_phys_rmcall_golden_param,
		   bool, 0644);
MODULE_PARM_DESC(gsp_phys_rmcall_golden,
		 "Replay the stock golden-image channel allocations in stage 3 before the ladder channel (default 0; requires gsp_phys_gpu=1)");

bool gsp_phys_rmcall_golden_enabled(void)
{
	return gsp_phys_rmcall_golden_param;
}

/*
 * Mode-31 share probe (default 0): allocate FERMI_CONTEXT_SHARE_A on the
 * ladder TSG before the golden replay for ANY GR promote mode, so the proven
 * mode-31 execution channel V6 (and the sibling A) attach to the share while
 * keeping mode 31's construct/commit flow. Tests whether the context share is
 * the QMD-dispatch discriminator. Requires gsp_phys_rmcall_vas_shared=1.
 */
static bool gsp_phys_rmcall_ctxshare_force_param;
vgsp_dbg_param_named(gsp_phys_rmcall_ctxshare_force,
		   gsp_phys_rmcall_ctxshare_force_param, bool, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_ctxshare_force,
		 "Force FERMI_CONTEXT_SHARE_A allocation before the golden replay for any GR promote mode (default 0; requires gsp_phys_rmcall_vas_shared=1)");

bool gsp_phys_rmcall_ctxshare_force_value(void)
{
	return gsp_phys_rmcall_ctxshare_force_param;
}

/*
 * P5 wave-1 shadow work forwarding (default 0). When set, the sema service
 * requests one real CE copy on the debugfs ladder's channel for each decoded
 * guest CE push, using only the ladder's module-owned buffers; the software
 * release path stays authoritative and unchanged. Refused/dropped/timeout
 * submissions never touch guest memory and never block the pump. One-line
 * rollback: gsp_phys_work_forward=0.
 */
static bool gsp_phys_work_forward_param;
module_param_named(gsp_phys_work_forward, gsp_phys_work_forward_param, bool, 0644);
MODULE_PARM_DESC(gsp_phys_work_forward,
		 "Shadow guest CE pushes as real copies on the debugfs ladder channel (default 0: software emulation only; module-owned buffers only, software release stays authoritative)");

bool gsp_phys_work_forward_enabled(void)
{
	return gsp_phys_work_forward_param;
}

/*
 * P6a guest-memory ladder support (default 0). When set, the debugfs rm-call
 * ladder's triggers 6 (W2G) and 7 (G2H) may point the real CE engine at one
 * pinned guest RAM page identified by GPA: the guest page's host PA is
 * resolved through the active mdev's VFIO type-1 domain and programmed into
 * the ladder's channel page tables, so the engine DMA-reaches real guest
 * memory. With 0, triggers 6/7 refuse and nothing about the existing 1..5
 * behavior changes. One-line rollback: gsp_phys_guest_mem=0.
 */
static bool gsp_phys_guest_mem_param;
module_param_named(gsp_phys_guest_mem, gsp_phys_guest_mem_param, bool, 0644);
MODULE_PARM_DESC(gsp_phys_guest_mem,
		 "Let the debugfs rm-call ladder triggers 6/7 run CE copies against one pinned guest RAM page (default 0: module-owned ladder buffers only; requires a live READY backend claim and an explicitly pinned GPA)");

bool gsp_phys_guest_mem_enabled(void)
{
	return gsp_phys_guest_mem_param;
}

/*
 * P6b wave-1.5 deferred guest release (default 0). When set together with
 * gsp_phys_work_forward=1 and gsp_phys_guest_mem=1, a decoded CE push whose
 * guest copy is forwarded to the real engine defers its guest-visible
 * semaphore release(s) until the hardware copy completes (or its bounded
 * window expires), then applies them from the service thread. The software
 * copy still runs inline, exactly as in wave 1. With 0, every release is
 * applied inline as before: byte-identical wave-1 behavior. One-line
 * rollback: gsp_phys_work_defer_release=0.
 */
static bool gsp_phys_work_defer_release_param;
vgsp_dbg_param_named(gsp_phys_work_defer_release, gsp_phys_work_defer_release_param,
		   bool, 0644);
vgsp_dbg_param_desc(gsp_phys_work_defer_release,
		 "Defer a forwarded CE push's guest-visible release until its hardware copy completes (default 0: releases apply inline, byte-identical wave-1 behavior; requires gsp_phys_work_forward=1 and gsp_phys_guest_mem=1)");

bool gsp_phys_work_defer_release_enabled(void)
{
	return gsp_phys_work_defer_release_param;
}

/*
 * P6b wave-2 hardware-primary guest copies (default 0). When set together
 * with gsp_phys_work_forward=1, gsp_phys_guest_mem=1 and
 * gsp_phys_work_defer_release=1, a decoded CE push whose copy is forwarded
 * to the real engine skips the software copy (the hardware authors the
 * data) while the wave-1.5 hold still withholds the guest-visible release
 * until the hardware copy completes. If the hardware path fails, times out,
 * is aborted, or the request cannot be queued as a guest copy, the service
 * thread performs the software copy exactly once before applying the
 * releases, so the guest always reads correct data. With 0, every behavior
 * is byte-identical to wave 1.5 (the software copy always runs inline and
 * copy_skipped stays 0). One-line rollback: gsp_phys_work_hw_primary=0.
 */
static bool gsp_phys_work_hw_primary_param;
module_param_named(gsp_phys_work_hw_primary, gsp_phys_work_hw_primary_param,
		   bool, 0644);
MODULE_PARM_DESC(gsp_phys_work_hw_primary,
		 "Skip the software copy for a forwarded guest CE push (hardware authors the data; the release still waits for hardware completion; one software fallback copy on any hardware/queue failure; default 0: wave-1.5 behavior; requires gsp_phys_work_forward=1 and gsp_phys_guest_mem=1 and gsp_phys_work_defer_release=1)");

bool gsp_phys_work_hw_primary_enabled(void)
{
	return gsp_phys_work_hw_primary_param;
}

/*
 * P6c completion relay (default 0). When set together with
 * gsp_phys_work_forward=1, gsp_phys_guest_mem=1 and
 * gsp_phys_work_defer_release=1, a forwarded guest CE copy additionally maps
 * the guest-visible semaphore page into the CE channel page tables and lets
 * the engine author one selected one-word release into it (custom payload).
 * The hold then verifies the guest word carries the payload and skips the
 * software apply of that one record; every refusal, hardware failure,
 * timeout, abort or failed verification leaves the unchanged software apply
 * in charge, so the release stays exactly-once. With 0, every behavior is
 * byte-identical to wave 2 (the module semaphore is polled; no guest
 * semaphore page is ever mapped or pinned). One-line rollback:
 * gsp_phys_relay=0.
 */
static bool gsp_phys_relay_param;
vgsp_dbg_param_named(gsp_phys_relay, gsp_phys_relay_param, bool, 0644);
vgsp_dbg_param_desc(gsp_phys_relay,
		 "Let the forwarded guest CE copy author the selected guest-visible semaphore release into the guest semaphore page (default 0: software release stays the sole author; requires gsp_phys_work_forward=1 and gsp_phys_guest_mem=1 and gsp_phys_work_defer_release=1)");

bool gsp_phys_relay_enabled(void)
{
	return gsp_phys_relay_param;
}

/*
 * P6c C3 engine-fault relay (default 0). When set together with
 * gsp_phys_relay=1, gsp_phys_work_forward=1, gsp_phys_guest_mem=1 and
 * gsp_phys_work_defer_release=1, a forwarded guest CE copy that times out
 * drains the GSP-RM status queue for the engine's fault record (function
 * 0x1006 OS_ERROR_LOG, corroborated by 0x1020 NOCAT when present), matches
 * its runlistId/chid against the ladder channel derived from the work-submit
 * token and, on a match, writes the guest channel's notifier (info32=
 * exceptType, info16=Nv2080 engine type, status=0xffff) and posts the channel
 * event through the existing MSI-X path. The software release fallback stays
 * in charge either way; no fault is delivered for a mismatch, a stale record
 * or a release that landed late. With 0, every relay-timeout behavior is
 * byte-identical to C0+C1. One-line rollback: gsp_phys_fault_relay=0.
 */
static bool gsp_phys_fault_relay_param;
vgsp_dbg_param_named(gsp_phys_fault_relay, gsp_phys_fault_relay_param, bool, 0644);
vgsp_dbg_param_desc(gsp_phys_fault_relay,
		 "Relay a real CE engine fault to the guest channel notifier when a forwarded relay copy times out (default 0: software fallback only; requires gsp_phys_relay=1 and gsp_phys_work_forward=1 and gsp_phys_guest_mem=1 and gsp_phys_work_defer_release=1)");

bool gsp_phys_fault_relay_enabled(void)
{
	return gsp_phys_fault_relay_param;
}

/*
 * P6c C3 fault-injection debug knob (default 0). When set, the source PTE of
 * a relayed pair is written as an invalid zero entry instead of the resolved
 * host PA, so the next relay submission faults on the engine and the fault
 * drain/decode/relay path can be observed on demand. Only a relayed pair
 * (nonzero sem_hpa) is affected; with 0 the PTE write is byte-identical.
 */
#if VGSP_DEBUG
static bool gsp_phys_fault_inject_param;
module_param_named(gsp_phys_fault_inject, gsp_phys_fault_inject_param, bool, 0644);
MODULE_PARM_DESC(gsp_phys_fault_inject,
		 "Write the relayed pair's source PTE as zero to force an engine fault on the next relay submission (debug, default 0: program the real source HPA)");
#endif

bool gsp_phys_fault_inject_enabled(void)
{
#if VGSP_DEBUG
	return gsp_phys_fault_inject_param;
#else
	return false;
#endif
}

/*
 * H1 rm-call ladder engine selector (default 0). 0 keeps the existing
 * COPY0/CE ladder byte-identical: TSG/channel engineType COPY0, the V5
 * variant walk, BIND engineType 0x9 and the CE copy method block. 1 selects
 * GR0 (NV2080_ENGINE_TYPE_GRAPHICS): the stage-3 snapshot builds the
 * TSG/channel with engineType 1, makes one (no-retry) V5 channel attempt,
 * allocates the TURING_COMPUTE_A (0xc5c0) engine object on the ladder
 * channel, BIND uses engineType 1 and stage 4 pushes a GR
 * SET_REPORT_SEMAPHORE release instead of a CE copy. The value is snapshotted
 * when stage 3 starts; a later sysfs change is logged once and ignored, so a
 * session can never mix a GR0 channel with a COPY0 BIND. Every CE forwarding
 * path (P5/P6a selftest/P6b/P6c) refuses cleanly on a GR ladder. One-line
 * rollback: gsp_phys_rmcall_engine=0.
 */
static int gsp_phys_rmcall_engine_param;
module_param_named(gsp_phys_rmcall_engine, gsp_phys_rmcall_engine_param, int,
		   0644);
MODULE_PARM_DESC(gsp_phys_rmcall_engine,
		 "RM-client ladder engine: 0 = COPY0 (default, existing CE copy ladder), 1 = GR0 (TURING_COMPUTE_A engine object and a GR semaphore release)");

int gsp_phys_rmcall_engine_value(void)
{
	return gsp_phys_rmcall_engine_param;
}

/*
 * H1 GR context-promote bisection selector (default 0). The p6h1b single
 * entry (value 1, size raw+subctx) made GSP-RM assert on submission (NOCAT
 * recType=5 errorCode=0x52a8b04, no fn76 reply) and WPR2 could not be
 * cleared afterwards, so every other promote shape is opt-in here:
 *   0 = PROMOTE_CTX is never sent (the GR ladder still runs the geometry
 *       queries, the context buffer/PT allocation, the PDB mapping and the
 *       channel/compute alloc, then stops before BIND with a clear log);
 *   1 = single MAIN entry, bInitialize=1/bNonmapped=0, size raw+subctx;
 *   2 = two-phase external-VAS shape (PA-only nonmapped first, then VA-only
 *       with the same PA/VA/size);
 *   3 = single MAIN entry like 1 but with size = the exact raw save size;
 *   4 = like 2 but the VA-only step is the reference client's zero-field
 *       entry (only bufferId/gpuVirtAddr/bNonmapped are set);
 *   5 = one control with entryCount=2: PA-only init + zero-field VA-only;
 *   6 = no-entry hVirtMemory: first allocate an NV01_MEMORY_VIRTUAL
 *       (class 0x70) VA-range object on the ladder VAS at the context
 *       window, then PROMOTE_CTX with hVirtMemory, virtAddress/size and
 *       entryCount=0 (the server creates the memdesc/vaList entry);
 *   7 = no-entry bare (virtAddress, size) with entryCount=0 and no
 *       hVirtMemory (the other documented no-entry branch);
 *   8 = single MAIN entry like 1 but on the KMD-managed channel variant V6
 *       (V5 plus NVOS04_FLAGS_SKIP_CTXBUFFER_ALLOC): the server takes its
 *       client-context-buffer path and creates the virtual context memdesc
 *       itself, instead of resolving our raw-PTE VA against a server-side
 *       booking (the mode-1/2/4 assert);
 *   9 = the stock 570 client's KMD-managed shape: the same V6 channel with
 *       the zero-field VA-only MAIN entry (bInitialize=0, bNonmapped=0,
 *       PA/size/physAttr zero) the client sends when the channel skips the
 *       context-buffer allocation;
 *   10 = the old-interface client-managed flow on the same V6 channel:
 *       GPU_INITIALIZE_CTX (0x2080012d) installs the physical context
 *       memdesc first, then PROMOTE_CTX with entryCount=0 and the bare
 *       (virtAddress, size) pair builds the virtual memdesc and binds it;
 *   11 = mode 10 with a server-owned FBMEM context buffer (VIDMEM physAttr
 *       0x4, local-aperture leaf PTEs) instead of host sysmem.
 * Live results: modes 1, 2 step 2 and 4 asserted GSP-RM (0x52a8b04) and
 * wedged the device; the PA-only nonmapped steps were accepted; mode 6
 * (hVirtMemory) was refused cleanly with NV_ERR_INVALID_ARGUMENT and a clean
 * release (no wedge) because the channel was not KMD-managed; mode 8 (V6
 * channel, init+VA entry) and mode 9 (V6 channel, zero-field VA-only entry)
 * both reached the KMD-managed path and were refused cleanly with
 * NV_ERR_INVALID_STATE (0x40), again with clean releases; mode 10's
 * GPU_INITIALIZE_CTX was accepted (status 0) but the following bare-VA
 * promote returned the same clean 0x40, pointing at the sysmem context
 * buffer the KMD machinery refuses - which mode 11 replaces with FBMEM.
 * The set callback clamps out-of-range values to 0 and warns on every nonzero
 * enable: a failed GR context promote can wedge the device and needs a reboot
 * with human approval, so run it only when reboot readiness is confirmed.
 * The value is snapshotted when stage 3 starts; later sysfs changes are noted
 * once and ignored, so a session can never mix promote shapes.
 */
static int gsp_phys_rmcall_gr_promote_param;

static int gsp_phys_rmcall_gr_promote_set(const char *val,
					  const struct kernel_param *kp)
{
	int ret = param_set_int(val, kp);

	if (ret)
		return ret;

	if (gsp_phys_rmcall_gr_promote_param < 0 ||
	    gsp_phys_rmcall_gr_promote_param > 35) {
		pr_warn("vgsp: gsp_phys_rmcall_gr_promote=%d is outside 0..35; clamping to 0 (no PROMOTE_CTX)\n",
			gsp_phys_rmcall_gr_promote_param);
		gsp_phys_rmcall_gr_promote_param = 0;
	}
	if (gsp_phys_rmcall_gr_promote_param != 0)
		pr_warn("vgsp: WARNING: gsp_phys_rmcall_gr_promote=%d enabled: a failed GR context promote can assert GSP-RM (NOCAT recType=5 errorCode=0x52a8b04) and wedge the device with WPR2 left up and teardown unable to clear it; recovery requires a reboot with human approval - run only when reboot readiness is confirmed\n",
			gsp_phys_rmcall_gr_promote_param);
	return 0;
}

static const struct kernel_param_ops gsp_phys_rmcall_gr_promote_ops = {
	.set = gsp_phys_rmcall_gr_promote_set,
	.get = param_get_int,
};

module_param_cb(gsp_phys_rmcall_gr_promote,
		&gsp_phys_rmcall_gr_promote_ops,
		&gsp_phys_rmcall_gr_promote_param, 0644);
MODULE_PARM_DESC(gsp_phys_rmcall_gr_promote,
		 "GR context-promote bisection (default 0: never send PROMOTE_CTX; 1: single entry init+nonmapped=0 size=raw+subctx, the p6h1b shape; 2: two-phase PA-only nonmapped then VA-only with the same fields; 3: single entry size=raw; 4: two-phase with a zero-field VA-only step; 5: batched entryCount=2 PA-only init + zero-field VA-only; 6: no-entry hVirtMemory, NV01_MEMORY_VIRTUAL (class 0x70) on the VAS at the context window + PROMOTE_CTX entryCount=0; 7: no-entry bare virtAddress+size, entryCount=0; 8: single MAIN entry like 1 on the KMD-managed channel (V6 SKIP_CTXBUFFER_ALLOC), server creates the virtual context memdesc itself; 9: same V6 channel with the stock client's zero-field VA-only MAIN entry, bInitialize=0; 10: same V6 channel, GPU_INITIALIZE_CTX (0x2080012d) installs the physical context memdesc then PROMOTE_CTX entryCount=0 bare virtAddress+size; 11: mode 10 with a server FBMEM context buffer, VIDMEM physAttr 0x4; 12: V5 UVM/vGPU-faithful PA-only MAIN entry (bInitialize=1 bNonmapped=1, no VA) and continue to BIND/SCHEDULE/submit; 13: mode 12 plus a PATCH PA-only promote first, sized from GET_ENGINE_CONTEXT_PROPERTIES engineId 0x10; 14: KMD channel (V6) + PATCH PA-only then the single-entry MAIN init+VA (the flow that books the context VA and commits ENG_CTX_VALID); 15: mode 14 with a server FBMEM MAIN context buffer and VIDMEM physAttr 0x4; 16: mode 14 plus a PM ctxsw PA-only promote first; 17: no client PROMOTE_CTX, paired with gsp_phys_srv_ctxbuf=1 so the GSP-RM server-manages and commits the context; 18: mode 8 shape plus a client FERMI_CONTEXT_SHARE_A on the TSG (hContextShare) whose construct allocates the GraphicsSubcontext; 19: the stock guest's exact 9-entry promote set (MAIN 2 MB PA+VA, PATCH, global buffers, FECS event, private access maps) on V5; 20: mode 6's no-entry hVirtMemory promote on the KMD-managed V6 channel (SKIP_CTXBUFFER_ALLOC), untested - the combination the V5 refusal (0x1f) points at; 21: mode 7's no-entry bare (virtAddress, size) promote on the V6 KMD-managed channel; 22: GPU_INITIALIZE_CTX then mode 20's no-entry hVirtMemory promote; 23: the hVirtMemory no-entry promote backed by the server-owned FBMEM context object (GSP_RM_ALLOC class 0x40) on the server-managed shared V5 channel - a physical memdesc reaches the per-buffer commit without the ADDR_VIRTUAL vaList gate; 24: the reference FWCLIENT non-3D set {MAIN, PM, PATCH, FECS_EVENT, PRIV_ACCESS_MAP, UNRESTRICTED_PRIV_ACCESS_MAP} as one control on the V6 KMD-managed channel, combined PA+VA entries where the ladder has a VA (MAIN PDB-mapped; PATCH/FECS/UNRESTRICTED booking-only), PM and PRIV_ACCESS_MAP init-only (no VA source), unsourceable buffers omitted and logged); 25: the real golden-client construct on the golden replay handles (captured channel flags 0x00200320 + single atomic 9-entry PROMOTE_CTX on the golden channel), then the V6 FWCLIENT follow-on promote on the golden-initialized GR-instance state; requires gsp_phys_rmcall_golden=1 and gsp_phys_rmcall_engine=1; 26/27: golden9 promote on the V6 execution channel (dead ends); 28: the golden execution lane - the golden channel gets a client GPFIFO ring (VA_GPFIFO), a sysmem host-writable USERD and the ladder TSG as parent, keeps the 9-entry promote, and the ladder switches execution to it (V6 stays unscheduled); 29: mode 28 minus the TURING_COMPUTE_A (0xc5c0) object construct on the client-wired golden channel (every GR object construct there deadlocks RM), i.e. the construct-last golden execution lane; 30: the TSG-sibling split: a clean unwired golden sibling A (captured shape, TSG-parented) runs the 9-entry promote and its own TURING_A first-init while V6 stays the execution channel (no swap) with its FWCLIENT promote suppressed; 31: mode-25's device-parented golden first-init (9-entry promote + TURING_A) followed by a clean TSG-parented sibling A whose 9-entry promote runs after V6's own constructs, so the TSG-wide server commit sets V6's instance pointer + RAMFC while V6 stays the execution channel and its own promote is suppressed; 33: mode 31 with the TSG sibling A wired as the object-carrying execution channel (mode-29 golden_exec_shape wiring: ring at VA_GPFIFO, 8 GPFIFO entries, ladder sysmem USERD, TSG parent, host USERD control offset 0 via shape bit7), A's 9-entry promote (skip_fecs), a TURING_COMPUTE_A (0xc5c0) object constructed on A after the accepted promote, and boot_stage.rmcall_channel swapped to A for stage 4 and all forwarded launches; requires gsp_phys_rmcall_golden=1, gsp_phys_gpu=1 and gsp_phys_rmcall_golden_exec_shape=0xE7; 34: the context-share golden lane - a FERMI_CONTEXT_SHARE_A (0x9067, TSG-parented, ladder SHARED_MANAGEMENT VAS, flags SYNC -> VEID 0) is allocated before the replay; the golden replay's channel A (0xcaf00054) joins the ladder TSG through hContextShare with hVASpace=0 while keeping the captured unwired shape, runs the 9-entry promote and carries TURING_A (0xc597) + TURING_COMPUTE_A (0xc5c0, handle 0xcaf00090); V6 (0xcaf00034) attaches to the same share, constructs nothing (a later construct would overwrite the shared VEID's subcontext header) and its promote is suppressed, so stage 4 BIND/SCHEDULE/token/GR-sem and every forwarded launch run on V6 inside A's shared VEID/subcontext; requires gsp_phys_rmcall_golden=1, gsp_phys_gpu=1 and gsp_phys_rmcall_vas_shared=1; values outside 0..34 clamp to 0 with a warning; 35: the real-client user lane - after the golden replay (mode-25/31 shape with the capture-refreshed FECS_EVENT/PRIV_ACCESS_MAP entries) the ladder promotes the two TSG fault-method buffers (0xa06c010a), allocates the mode-34 FERMI_CONTEXT_SHARE_A, builds V7 (0xcaf000a0: class 0xc46f, TSG parent, hVASpace=0, hContextShare, captured flags 0x00201320, internalFlags 0x1d, hObjectError/errorNotifierMem sysmem, FBMEM instance/ramfc, gpFifoEntries 8, sysmem USERD), sends the one atomic 3-entry MAIN/PM/PATCH PA-only nonmapped promote on V7 before any construct, constructs TURING_COMPUTE_A (0xc5c0) on V7 and swaps stage 4 + forwarding to V7; requires gsp_phys_rmcall_golden=1, gsp_phys_gpu=1 and gsp_phys_rmcall_vas_shared=1; values outside 0..35 clamp to 0 with a warning");

int gsp_phys_rmcall_gr_promote_value(void)
{
	return gsp_phys_rmcall_gr_promote_param;
}

/*
 * GR launch verbatim-prelude gate (default 0). 0 = skip the captured
 * 136-word verbatim guest prelude and emit the rebuilt inline-QMD window,
 * i.e. the proven init(152)+window(67)+PCAS(4)+sem(8) shape; 1 = replay the
 * verbatim prelude exactly as before. Read at each launch.
 */
static int gsp_phys_rmcall_gr_prelude_param;
vgsp_dbg_param_named(gsp_phys_rmcall_gr_prelude,
		   gsp_phys_rmcall_gr_prelude_param, int, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_gr_prelude,
		 "GR launch verbatim-prelude gate (default 0: skip the captured guest prelude and emit the rebuilt inline-QMD window; 1: replay the verbatim prelude)");

int gsp_phys_rmcall_gr_prelude_value(void)
{
	return gsp_phys_rmcall_gr_prelude_param;
}

/*
 * r597: emit the SEM_EXECUTE ACQUIRE groups found in the captured guest
 * prelude ahead of the rebuilt inline-QMD window (default 0). The verbatim
 * prelude replay breaks the launch (qmd_rel=0 after an 8.9 s stall, r599),
 * so the acquire cannot be taken by replaying the prelude; this gate takes
 * only the wait method groups and leaves the proven window in place.
 */
static int gsp_phys_rmcall_gr_acq_param;
vgsp_dbg_param_named(gsp_phys_rmcall_gr_acq, gsp_phys_rmcall_gr_acq_param,
		   int, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_gr_acq,
		 "Emit the captured prelude's SEM_EXECUTE ACQUIRE groups ahead of the rebuilt GR window (default 0)");

int gsp_phys_rmcall_gr_acq_value(void)
{
	return gsp_phys_rmcall_gr_acq_param;
}

/*
 * QMD virtualization control gate (default 0 after m26 falsified the
 * hypothesis: on Turing the context init value is 0, native CUDA never
 * writes 0x29c, and the nonzero enable alone does not schedule). When set,
 * the GR launch block emits NVC5C0_SET_QMD_VIRTUALIZATION_CONTROL (0x29c) =
 * IQ2M_ADDR_ENABLE (bit 16) | SEND_PCAS_ENABLE (bit 24) after the compute
 * init and before the inline-QMD window; 0 omits the method pair. Read at
 * each launch (controlled A/B knob only).
 */
static int gsp_phys_rmcall_gr_qmdvirt_param;
vgsp_dbg_param_named(gsp_phys_rmcall_gr_qmdvirt,
		   gsp_phys_rmcall_gr_qmdvirt_param, int, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_gr_qmdvirt,
		 "Emit NVC5C0_SET_QMD_VIRTUALIZATION_CONTROL (0x29c = IQ2M_ADDR_ENABLE|SEND_PCAS_ENABLE) in the GR launch block (default 0; 1 enables the A/B method pair)");

int gsp_phys_rmcall_gr_qmdvirt_value(void)
{
	return gsp_phys_rmcall_gr_qmdvirt_param;
}

/*
 * Explicit-PCAS gate (default 0 since r343 - the double-execution fix).
 * The rebuilt launch used to carry the vendor's turingPushPcas
 * (CU_PCAS_TYPE_COPY) pair (SEND_PCAS_A = QMD>>8 followed by
 * SEND_SIGNALING_PCAS_B = INVALIDATE|SCHEDULE) ADDED to the inline-QMD run
 * that the stock guest push already carries. The QMD's
 * REQUIRE_SCHEDULING_PCAS bit is clear, so the inline run schedules by
 * itself - the explicit pair was a SECOND scheduling edge and the same QMD
 * was dispatched twice (launch_count: one atomicAdd +100 landed as +200;
 * victory_reduce exactly 2x; scale/saxpy/memset2d doubled). The stock guest
 * push has NO PCAS pair (captured push dumps); default 0 restores that
 * single-edge form. 1 = re-add the pair (A/B debug only - with it on, the
 * grid executes twice).
 */
static int gsp_phys_rmcall_gr_pcas_param;
vgsp_dbg_param_named(gsp_phys_rmcall_gr_pcas,
		   gsp_phys_rmcall_gr_pcas_param, int, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_gr_pcas,
		 "Emit the explicit SEND_PCAS_A/SEND_SIGNALING_PCAS_B pair in the GR launch block (default 1 = vendor turingPushPcas copy form; 0 = window-only stock form)");

int gsp_phys_rmcall_gr_pcas_value(void)
{
	return gsp_phys_rmcall_gr_pcas_param;
}

/*
 * r434 CWD-slot-count path (gsp_phys_rmcall_gr_cwd_slot; default -1 = off).
 * On Volta+ the SET_CWD_SLOT_COUNT method is gated by the falcon PRI bit
 * NV_PGRAPH_PRI_SKED_DEBUG_1.ENABLE_CWD_SLOT_COUNT (the CUDA driver's
 * turingLaunchSetCwdSlotCount: a masked PRI write via SET_MME_SHADOW_SCRATCH
 * 0/1/2 + SET_FALCON04, then the method itself). When >= 0 the init preamble
 * emits that PRI write (ENABLE_CWD_SLOT_COUNT=1) followed by
 * SET_CWD_SLOT_COUNT with the given value, so the wedge's "grid truncated to
 * ~4 CTAs" signature can be A/B'd against the CWD slot-count watermark.
 * Read per launch; -1 restores the historical preamble byte-for-byte.
 */
static int gsp_phys_rmcall_gr_cwd_slot_param = -1;
vgsp_dbg_param_named(gsp_phys_rmcall_gr_cwd_slot,
		   gsp_phys_rmcall_gr_cwd_slot_param, int, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_gr_cwd_slot,
		 "r434: enable the CWD slot count PRI (SKED_DEBUG_1 bit11) and emit SET_CWD_SLOT_COUNT with this value in the GR init preamble (-1 = off, default)");

int gsp_phys_rmcall_gr_cwd_slot_value(void)
{
	return gsp_phys_rmcall_gr_cwd_slot_param;
}

/*
 * Two-step PCAS gate (default 0). With the explicit PCAS pair on, setting
 * this marks the QMD's REQUIRE_SCHEDULING_PCAS (w4 bit12) and emits the copy
 * PCAS (INVALIDATE only) followed by a schedule-only PCAS (SCHEDULE), the
 * dependent-QMD flow (cuda_device.h:1108-1113).
 */
static int gsp_phys_rmcall_gr_pcas_two_step_param;
vgsp_dbg_param_named(gsp_phys_rmcall_gr_pcas_two_step,
		   gsp_phys_rmcall_gr_pcas_two_step_param, int, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_gr_pcas_two_step,
		 "Two-step PCAS: set QMD REQUIRE_SCHEDULING_PCAS and emit copy PCAS then schedule-only PCAS (default 0; requires gsp_phys_rmcall_gr_pcas=1)");

int gsp_phys_rmcall_gr_pcas_two_step_value(void)
{
	return gsp_phys_rmcall_gr_pcas_two_step_param;
}

/*
 * Rank-2 qmdwin diagnostic (gsp_phys_rmcall_gr_qmdwin; default 0). When set,
 * a forwarded GR launch relocates its inline-QMD destination from the guest
 * QMD VA to a dedicated module page mapped at the ladder's own window-0 VA
 * 0x107000 (GSP_PHYS_RMCALL_VA_GR_QMDWIN): the same 2 MiB window and small-PT
 * page whose PTEs the GPFIFO/PB/REPORT_SEM legs have already proven
 * engine-reachable and engine-writable. The PTE is planted by
 * gsp_phys_rmcall_pdb_build() at stage 3, before the engine's first fetch of
 * that 128 B PTE fetch line (the GMMU caches fetch lines with no invalidate,
 * so a runtime PTE write into an already-fetched line would be invisible).
 * Slot 0x106 (VA 0x106000) is avoided because the legacy P6a guest-mem
 * pre-build owns it whenever a guest GPA is pinned; slot 0x107 is unused.
 * With 1, the prewrite and post-mortem use the module page only (no guest
 * page); 0 keeps the historical guest-VA destination byte-identical. Read at
 * stage 3 (PTE plant) and at each launch (destination choice); enabling it
 * after stage 3 falls back to the guest destination with a warning.
 */
static int gsp_phys_rmcall_gr_qmdwin_param;
module_param_named(gsp_phys_rmcall_gr_qmdwin,
		   gsp_phys_rmcall_gr_qmdwin_param, int, 0644);
MODULE_PARM_DESC(gsp_phys_rmcall_gr_qmdwin,
		 "Relocate the forwarded GR inline-QMD destination to a dedicated module page in the ladder window-0 PT line (default 0; 1 enables the Rank-2 qmdwin diagnostic)");

int gsp_phys_rmcall_gr_qmdwin_value(void)
{
	return gsp_phys_rmcall_gr_qmdwin_param;
}

/*
 * m64 forced module-semaphore release (gsp_phys_rmcall_gr_rel_mod).
 *
 * DEFAULT 1 since r453. When set, a forwarded GR launch ignores the resolved
 * guest release page and points QMD release0 at the module window-0 semaphore
 * VA (GSP_PHYS_RMCALL_VA_SEM), which the host polls at the SEM chunk's host
 * VA; the GUEST-VISIBLE release word is authored by the host only on the
 * completion edge - after the retire wait and after the bounce copy-out has
 * shipped the engine's stores to the guest pages. Evidence (r453, the FNV
 * change-detection fix on top):
 *   - with 0: the guest's release could be satisfied by the engine's own
 *     early write while the host copy-out was still pending, so a client's
 *     stream-ordered readback (streams2's c2, memcpy_roundtrip's memset
 *     phase, streams_events' chain) read PRE-launch content: 11/15 battery.
 *   - with 1: 13/15 battery (streams_events and memcpy_roundtrip flipped
 *     green), no stalls across the full battery, mail+saxpy clean.
 * The r414 stall hole (a launch that never reached the hold edge left the
 * guest word unauthored) is closed by the r420b per-outcome authoring path;
 * one-line rollback: echo 0 > .../parameters/gsp_phys_rmcall_gr_rel_mod.
 */
static int gsp_phys_rmcall_gr_rel_mod_param = 1;
vgsp_dbg_param_named(gsp_phys_rmcall_gr_rel_mod,
		   gsp_phys_rmcall_gr_rel_mod_param, int, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_gr_rel_mod,
		 "Force the forwarded GR QMD release0 to the module semaphore; guest release authored only on the post-copy-out completion edge (default 1 since r453; 0 = historical engine-authored guest release)");

int gsp_phys_rmcall_gr_rel_mod_value(void)
{
	return gsp_phys_rmcall_gr_rel_mod_param;
}

/*
 * m66 fault-buffer aperture (gsp_phys_rmcall_faultbuf_sys; default 0). When
 * set, the mode-35 TSG fault-method buffers are registered host sysmem chunks
 * (the aperture the capture itself used) instead of server FBMEM, so engine
 * fault entries written by the hardware after a launch are host-readable and
 * can be dumped in the post-mortem. Diagnostic only; the promote shape is
 * otherwise identical.
 */
static int gsp_phys_rmcall_faultbuf_sys_param;
vgsp_dbg_param_named(gsp_phys_rmcall_faultbuf_sys,
		   gsp_phys_rmcall_faultbuf_sys_param, int, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_faultbuf_sys,
		 "Register the mode-35 TSG fault buffers as host sysmem (captured aperture; default 0 = FBMEM first)");

int gsp_phys_rmcall_faultbuf_sys_value(void)
{
	return gsp_phys_rmcall_faultbuf_sys_param;
}

/*
 * m72 local-memory context block (gsp_phys_rmcall_gr_lmem_en; default 0).
 * When set, the forwarded GR launch prelude appends the vendor
 * turingLocalMemUpdate block (SET_SHADER_LOCAL_MEMORY_A/B 0x790/0x794,
 * SET_SHADER_LOCAL_MEMORY_NON_THROTTLED_A/B 0x2e4/0x2e8,
 * SET_SHADER_LOCAL_MEMORY_WINDOW_A/B 0x7b0/0x7b4), which the stock CUDA
 * driver emits at context init. Without it the channel's local-memory
 * context state is zero and SKED cancels the QMD at validation with
 * SKEDCHECK05 LOCAL_MEMORY_TOTAL_SIZE (SKED_HWW_ESR bit12) while still
 * allocating/deallocating a CWD entry (the m64-m71 signature). The base
 * (default 0x3000000 = CU_TURING_LMEM_WINDOW_BASE) and per-TPC size
 * (default 0x320000, derived for the TU104 QMD low=0/high=1600 footprint,
 * 48 SMs / 24 TPCs) are overridable for A/B runs.
 */
static int gsp_phys_rmcall_gr_lmem_en_param;
module_param_named(gsp_phys_rmcall_gr_lmem_en,
		   gsp_phys_rmcall_gr_lmem_en_param, int, 0644);
MODULE_PARM_DESC(gsp_phys_rmcall_gr_lmem_en,
		 "Append the vendor local-memory context block to the GR prelude (default 0; 1 = m72 SKEDCHECK05 fix)");

int gsp_phys_rmcall_gr_lmem_en_value(void)
{
	return gsp_phys_rmcall_gr_lmem_en_param;
}

static unsigned int gsp_phys_rmcall_gr_lmem_base_param = 0x3000000u;
vgsp_dbg_param_named(gsp_phys_rmcall_gr_lmem_base,
		   gsp_phys_rmcall_gr_lmem_base_param, uint, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_gr_lmem_base,
		 "Local-memory window/base VAS address for the m72 lmem block (default 0x3000000)");

unsigned int gsp_phys_rmcall_gr_lmem_base_value(void)
{
	return gsp_phys_rmcall_gr_lmem_base_param;
}

static unsigned int gsp_phys_rmcall_gr_lmem_tpc_size_param = 0x320000u;
vgsp_dbg_param_named(gsp_phys_rmcall_gr_lmem_tpc_size,
		   gsp_phys_rmcall_gr_lmem_tpc_size_param, uint, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_gr_lmem_tpc_size,
		 "Local-memory size per TPC for the m72 lmem block (default 0x320000)");

unsigned int gsp_phys_rmcall_gr_lmem_tpc_size_value(void)
{
	if (gsp_phys_rmcall_gr_lmem_tpc_size_param == 0x320000u &&
	    vgsp_arch_is_ga10x_or_ada(gsp_phys_gpu_arch()))
		return 0x4b0000u; /* GA10x/AD10x LMEM per TPC (prevents Xid 13 SKEDCHECK05) */
	return gsp_phys_rmcall_gr_lmem_tpc_size_param;
}

/*
 * m86 sticky override (gsp_phys_rmcall_gr_override_hex; default empty): hex
 * bytes stored into the program-page override at first forwarded launch, so
 * the override survives every module reload without a debugfs write.
 */
static char *gsp_phys_rmcall_gr_override_hex_param;
vgsp_dbg_param_named(gsp_phys_rmcall_gr_override_hex,
		   gsp_phys_rmcall_gr_override_hex_param, charp, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_gr_override_hex,
		 "Hex bytes applied to the forwarded launch's program page at the QMD offset (default empty)");

const char *gsp_phys_rmcall_gr_override_hex_value(void)
{
	return gsp_phys_rmcall_gr_override_hex_param;
}

/*
 * m84 ctx-image probe (gsp_phys_rmcall_gr_img_probe; default 0). After the
 * stage-4 GR sem proof the ladder re-binds the rmcall channel to COPY0,
 * copies the first 4 KB of the MAIN context image and of the VEID0 subctx
 * header into the DST sysmem chunk through the real CE, dumps them, and
 * re-binds GR0. Diagnostic only; each failure is logged and ignored.
 */
static int gsp_phys_rmcall_gr_img_probe_param;
vgsp_dbg_param_named(gsp_phys_rmcall_gr_img_probe,
		   gsp_phys_rmcall_gr_img_probe_param, int, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_gr_img_probe,
		 "Stage-4 CE read-back of the GR context image header + VEID0 subctx header (default 0)");

int gsp_phys_rmcall_gr_img_probe_value(void)
{
	return gsp_phys_rmcall_gr_img_probe_param;
}

/*
 * m83 sysmem error notifier (gsp_phys_rmcall_gr_notifier_sys; default 0).
 * The mode-35 V7 error notifier is normally a server FBMEM class-0x40 memory
 * object (unreadable). With 1 it is a host sysmem chunk registered as the
 * hObjectError memory object and carried in the channel's errorNotifierMem
 * with the SYS aperture, so the RM's asynchronous channel-error records for
 * the GPC exception are readable (dumped in the launch post-mortem).
 */
static int gsp_phys_rmcall_gr_notifier_sys_param;
vgsp_dbg_param_named(gsp_phys_rmcall_gr_notifier_sys,
		   gsp_phys_rmcall_gr_notifier_sys_param, int, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_gr_notifier_sys,
		 "Mode-35 error notifier as host sysmem (RM fault records readable; default 0)");

int gsp_phys_rmcall_gr_notifier_sys_value(void)
{
	return gsp_phys_rmcall_gr_notifier_sys_param;
}

/*
 * m78 lane-enable skip mask (gsp_phys_rmcall_gr_lane_skip; default 0). Bit 0
 * skips R2 #1059 GR_SET_CTXSW_PREEMPTION_MODE (CILP), bit 1 skips #1061
 * SET_TIMESLICE, bit 2 skips #1063 device-sched. Used to bisect which
 * lane-enable control arms the enqueue and which one leaves the scheduling
 * state that ends in the dispatch-time context save.
 */
static int gsp_phys_rmcall_gr_lane_skip_param;
vgsp_dbg_param_named(gsp_phys_rmcall_gr_lane_skip,
		   gsp_phys_rmcall_gr_lane_skip_param, int, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_gr_lane_skip,
		 "Skip lane-enable controls: 1=#1059 CILP, 2=#1061 timeslice, 4=#1063 device-sched (default 0)");

int gsp_phys_rmcall_gr_lane_skip_value(void)
{
	return gsp_phys_rmcall_gr_lane_skip_param;
}

/*
 * m76 lane tail (gsp_phys_rmcall_gr_lane_tail; default 0). When set, the
 * mode-35 lane enable also sends the R2 capture's tail after #1063: TSG
 * PREEMPT (bWait=1, #1073), device-sched disable (#1075) and the
 * PERF_BOOST_SET_2X control (#1077). The real client preempts its own TSG at
 * context creation so the first dispatch performs a clean context load; our
 * lane's context otherwise sits loaded from the ladder and task activation
 * ends in a save/unload instead of execution.
 */
static int gsp_phys_rmcall_gr_lane_tail_param;
vgsp_dbg_param_named(gsp_phys_rmcall_gr_lane_tail,
		   gsp_phys_rmcall_gr_lane_tail_param, int, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_gr_lane_tail,
		 "Send the R2 #1073/#1075/#1077 lane tail after the mode-35 lane enable (default 0)");

int gsp_phys_rmcall_gr_lane_tail_value(void)
{
	return gsp_phys_rmcall_gr_lane_tail_param;
}

/*
 * m74 R1/F2 ordering (gsp_phys_rmcall_gr_r1_first; default 0). 1 = send the
 * VA-only booking promote (R1) before F2's mapped-MAIN promote so the
 * one-shot context-image initializer (0x52a94f8, pEngCtx+0x135) sees the
 * per-VAS vaLists and writes their pointers into the GR context image;
 * 0 = legacy order (R1 after F2). The FECS-unload-at-dispatch signature of
 * m72/m73 is consistent with the image's aux pointers being zero.
 */
static int gsp_phys_rmcall_gr_r1_first_param;
module_param_named(gsp_phys_rmcall_gr_r1_first,
		   gsp_phys_rmcall_gr_r1_first_param, int, 0644);
MODULE_PARM_DESC(gsp_phys_rmcall_gr_r1_first,
		 "Send the R1 VA booking before F2's mapped-MAIN promote (default 0 = legacy order)");

int gsp_phys_rmcall_gr_r1_first_value(void)
{
	return gsp_phys_rmcall_gr_r1_first_param;
}

/*
 * r76o class-object order on the mode-35 execution lane V7
 * (gsp_phys_rmcall_gr_lane_class; default 0 = the plan-F order, TURING_COMPUTE_A
 * then TURING_A). The first GR object construct after the promote is what arms
 * the server's one-shot golden-image/first-init path, and the context image
 * the FE loads must carry the 3D (TURING_A 0xc597) state for a 3D window to
 * decode. This knob bisects the construct order without touching the promote:
 *   0 = compute then 3D (legacy/plan-F), 1 = 3D then compute,
 *   2 = 3D only, 3 = compute only.
 */
static int gsp_phys_rmcall_gr_lane_class_param;
vgsp_dbg_param_named(gsp_phys_rmcall_gr_lane_class,
		   gsp_phys_rmcall_gr_lane_class_param, int, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_gr_lane_class,
		 "Mode-35 V7 GR class object(s): 0 = compute then 3D (default), 1 = 3D then compute, 2 = 3D only, 3 = compute only");

int gsp_phys_rmcall_gr_lane_class_value(void)
{
	int v = gsp_phys_rmcall_gr_lane_class_param;

	if (v < 0 || v > 3)
		return 0;
	return v;
}

/*
 * m73 sysmem instance/RAMFC selector (gsp_phys_rmcall_gr_inst_sys; default 0).
 * The m70 capture-shape FBMEM instance/ramfc makes the FECS context load
 * never complete (sampler: NEW_CTX=V7 instance with VALID=0, then unloaded;
 * no GR execution), while the m62 host-visible sysmem chunks showed the load
 * completing (VALID=1, TARGET=3). 1 = m62 sysmem chunks for A/B runs.
 */
static int gsp_phys_rmcall_gr_inst_sys_param;
module_param_named(gsp_phys_rmcall_gr_inst_sys,
		   gsp_phys_rmcall_gr_inst_sys_param, int, 0644);
MODULE_PARM_DESC(gsp_phys_rmcall_gr_inst_sys,
		 "Use host-visible sysmem chunks for V7 instance/RAMFC (m62 shape; default 0 = FBMEM capture shape)");

int gsp_phys_rmcall_gr_inst_sys_value(void)
{
	return gsp_phys_rmcall_gr_inst_sys_param;
}

/*
 * m72 SKED transition recorder (gsp_phys_rmcall_gr_skedrec; default 0). When
 * set, the forwarded GR launch poll loop samples the SKED debug/CWD/HWW
 * registers every ~8 ms and logs a line only when a value changes, recording
 * the exact CWD allocate/cancel/dispatch sequence of the launch window.
 */
static int gsp_phys_rmcall_gr_skedrec_param;
module_param_named(gsp_phys_rmcall_gr_skedrec,
		   gsp_phys_rmcall_gr_skedrec_param, int, 0644);
MODULE_PARM_DESC(gsp_phys_rmcall_gr_skedrec,
		 "Log SKED CWD/HWW register transitions during the GR launch poll (default 0)");

int gsp_phys_rmcall_gr_skedrec_value(void)
{
	return gsp_phys_rmcall_gr_skedrec_param;
}

/*
 * m153 no-write/wrong-place launch retry (gsp_phys_rmcall_gr_nowrite_retry;
 * default 1). After a forwarded launch reports completion, the output
 * retirement wait measures how many resolved data pages the engine actually
 * changed. Two mis-execution signatures are known to be intermittent per
 * boot: the engine writes nothing at all, or it writes into a lower operand
 * window while the highest (output) operand stays untouched (a stale
 * constant-source state). Both re-execute correctly on a fresh ring entry
 * often enough to be worth a bounded retry: refill the bounce window from
 * the guest inputs, re-publish the same method block, re-issue the schedule
 * and re-poll, then re-wait. Set to 0 to disable the retry and accept the
 * first outcome unconditionally.
 */
static int gsp_phys_rmcall_gr_nowrite_retry_param = 1;
vgsp_dbg_param_named(gsp_phys_rmcall_gr_nowrite_retry,
		   gsp_phys_rmcall_gr_nowrite_retry_param, int, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_gr_nowrite_retry,
		 "Re-execute a forwarded GR launch whose retirement wait saw zero/wrong-place engine writes (default 1)");

int gsp_phys_rmcall_gr_nowrite_retry_value(void)
{
	return gsp_phys_rmcall_gr_nowrite_retry_param;
}

/*
 * F2 fast re-arm (gsp_phys_gr_retry_fast; default 1). r198: the first
 * forwarded-launch timeout costs 2x5 s before the fresh-entry ladder runs,
 * yet the m155 extended re-arm (lane-enable replay + GPFIFO/TSG schedule +
 * doorbell) plus one fresh ring entry recovers most of these launches. With
 * this on, the first timeout immediately runs that re-arm + a fresh entry
 * and re-polls with a short window; only if that still fails does the
 * historical timeout ladder continue. Set to 0 for today's exact behavior.
 */
static int gsp_phys_gr_retry_fast_param = 1;
vgsp_dbg_param_named(gsp_phys_gr_retry_fast,
		   gsp_phys_gr_retry_fast_param, int, 0644);
vgsp_dbg_param_desc(gsp_phys_gr_retry_fast,
		 "On the first GR launch timeout, run the extended re-arm + a fresh ring entry immediately and re-poll briefly (default 1; 0 = legacy ladder timing)");

int gsp_phys_gr_retry_fast_value(void)
{
	return gsp_phys_gr_retry_fast_param;
}

/*
 * F2 first-poll window (gsp_phys_gr_first_poll_ms; default 2500, clamped to
 * [50, 30000]). With gsp_phys_gr_retry_fast=1 the FIRST poll window of a
 * forwarded GR launch (before any re-arm) uses this instead of the fixed 5 s,
 * so the fast re-arm path above starts earlier; with retry_fast=0 the launch
 * keeps today's exact behavior and this knob is not read. The later ladder
 * windows keep their own constants. The lower clamp is 50 ms (was 1000) so a
 * live lane can A/B a short first window once the blocking forensic spins are
 * off. r9x2's successful beef0100 launch broke its poll after 10498 us (the
 * engine release was observable far earlier than the diagnostic budgets),
 * while the same launch's total elapsed was 2375 ms of host-side staging;
 * the window's job is only to observe the release, not to wait out a fault.
 */
static unsigned int gsp_phys_gr_first_poll_ms_param = 2500u;
vgsp_dbg_param_named(gsp_phys_gr_first_poll_ms,
		   gsp_phys_gr_first_poll_ms_param, uint, 0644);
vgsp_dbg_param_desc(gsp_phys_gr_first_poll_ms,
		 "First GR launch poll window in ms, clamped [50,30000], read when gsp_phys_gr_retry_fast=1 (default 2500)");

unsigned int gsp_phys_gr_first_poll_ms_value(void)
{
	unsigned int v = gsp_phys_gr_first_poll_ms_param;

	if (v < 50u)
		v = 50u;
	if (v > 30000u)
		v = 30000u;
	return v;
}

/*
 * M91 icache coherence (gsp_phys_gr_icache_inv; default 1). The m91 class is
 * the transient SM instruction-fetch lottery: the first attempt of a
 * mid-sequence launch faults on SM garbage ("Illegal Instruction Encoding" /
 * "Out Of Range Register") while a retry of the identical QMD and identical
 * shadow content succeeds. The window-0 shadow pool reuses code VAs across
 * launches (two 8-page banks alternate by submit epoch), so the bytes at a
 * program VA change between launches, and every captured guest QMD carries
 * the QMDV02_03 cache-control block with INVALIDATE_INSTRUCTION_CACHE (word 5
 * bit 30) CLEAR - the field the CUDA driver arms only under its
 * forceIcacheInvalidate knob. An SM fetch line cached for launch N can then
 * execute the previous kernel's bytes at the same VA in launch N+2. With this
 * on, the forwarded QMD sets that bit (only when the QMD carries the driver's
 * standard cache-control signature, bits 26..29 of word 5, so an unknown QMD
 * revision is never touched), forcing a refetch at dispatch. 0 restores the
 * exact pre-change QMD for a one-flip A/B.
 */
static int gsp_phys_gr_icache_inv_param = 1;
vgsp_dbg_param_named(gsp_phys_gr_icache_inv, gsp_phys_gr_icache_inv_param,
		   int, 0644);
vgsp_dbg_param_desc(gsp_phys_gr_icache_inv,
		 "Set QMDV02_03 INVALIDATE_INSTRUCTION_CACHE (word5 bit30) on forwarded GR launches whose QMD has the driver cache-control signature (default 1; 0 = pre-m91 QMD words)");

int gsp_phys_gr_icache_inv_value(void)
{
	return gsp_phys_gr_icache_inv_param;
}

/*
 * r433 RELEASE_MEMBAR_TYPE A/B (gsp_phys_gr_rel_membar; default 0). The
 * captured guest QMDs carry RELEASE_MEMBAR_TYPE=FE_NONE (QMDV00_06 word 11
 * bit 14 clear, w11=0x44010000), so when the front-end completes a grid it
 * writes the QMD release semaphore without first flushing its pending
 * system-memory stores. The post-dispatch store-loss signature (the engine
 * processes the QMD, writes the release, the grid completes and ZERO data
 * pages are host-visible) is exactly what an unflushed write-back L2 looks
 * like from the host: the release is host-visible while the data sits in the
 * GPU's L2. Forcing RELEASE_MEMBAR_TYPE=FE_SYSMEMBAR makes the release
 * ordering guarantee the stores are in memory before the semaphore write, so
 * the host's retire scan (and the copy-out) can never observe a completion
 * whose data has not landed. 0 keeps the guest's captured value (the
 * historical behaviour) for a one-flip A/B; read per launch.
 */
static int gsp_phys_gr_rel_membar_param;
vgsp_dbg_param_named(gsp_phys_gr_rel_membar, gsp_phys_gr_rel_membar_param,
		   int, 0644);
vgsp_dbg_param_desc(gsp_phys_gr_rel_membar,
		 "r433: force QMD RELEASE_MEMBAR_TYPE=FE_SYSMEMBAR (word11 bit14) on forwarded GR launches (default 0 = guest's captured FE_NONE)");

int gsp_phys_gr_rel_membar_value(void)
{
	return gsp_phys_gr_rel_membar_param;
}

/*
 * m179 no-write retry budget (gsp_phys_gr_nowrite_retries; default 3, clamped
 * to [0, 4]). The m153 outcome retry loop re-executes a data-bearing launch
 * whose retirement wait saw zero engine writes; it shared the timeout ladder's
 * attempt counter, so a launch that had already spent attempts on the ladder
 * (fast re-arm + fresh ring entries) reached the accept path with NO
 * re-execution at all - the r200/r201/r202 memcpy_roundtrip / multikernel
 * class (a lost launch silently accepted, client output all wrong). This
 * budget is dedicated to the no-write loop and independent of the ladder; it
 * is read once per submission. 0 keeps the accept-without-retry behavior
 * (still logged loudly). The clamp keeps the worst-case host publishes per
 * launch (initial + fast re-arm + 2 fresh entries + budget) within the
 * 8-entry GPFIFO ring.
 */
static int gsp_phys_gr_nowrite_retries_param = 3;
vgsp_dbg_param_named(gsp_phys_gr_nowrite_retries,
		   gsp_phys_gr_nowrite_retries_param, int, 0644);
vgsp_dbg_param_desc(gsp_phys_gr_nowrite_retries,
		 "Dedicated re-execution budget for a data-bearing GR launch that wrote nothing tracked, clamped [0,4] (default 3)");

/*
 * STALLFREE: absolute per-launch wall-clock budget (gsp_phys_gr_wait_max_ms;
 * default 60000, clamped [10000, 600000]; 0 disables the extra cap and the
 * built-in ladder bounds stand alone). The GR submit ladder and its retirement
 * (no-write) retries are individually bounded, but their SUM grows with every
 * re-arm/re-publish: a launch whose engine ack never arrives could hold the
 * single-inflight work item for tens of seconds while the guest client waits
 * on its QMD completion word. When this budget is crossed the submit stops its
 * ladder immediately (no further re-arm/publish/retry), logs
 * 'vgsp-gr: GR-STALL-wait-max ... action=fail' and returns -ETIMEDOUT; the
 * sema service's failure edge then authors the QMD completion release in
 * software, so the client always completes. A green launch (~0.2-11 s end to
 * end, including the fast-re-arm recovery) never approaches the default, so
 * the default does not change green behavior.
 */
static unsigned int gsp_phys_gr_wait_max_ms_param = 60000u;
vgsp_dbg_param_named(gsp_phys_gr_wait_max_ms,
		   gsp_phys_gr_wait_max_ms_param, uint, 0644);
vgsp_dbg_param_desc(gsp_phys_gr_wait_max_ms,
		 "Absolute per-launch GR submit budget in ms, clamped [10000,600000]; 0 = only the built-in per-ladder bounds (default 60000)");

unsigned int gsp_phys_gr_wait_max_ms_value(void)
{
	unsigned int v = gsp_phys_gr_wait_max_ms_param;

	if (!v)
		return 0;
	if (v < 10000u)
		v = 10000u;
	if (v > 600000u)
		v = 600000u;
	return v;
}

int gsp_phys_gr_nowrite_retries_value(void)
{
	int v = gsp_phys_gr_nowrite_retries_param;

	if (v < 0)
		v = 0;
	if (v > 4)
		v = 4;
	return v;
}

/*
 * r445 wedge hard re-arm (gsp_phys_gr_wedge_rearm; default 0 = off). When the
 * outcome-retry's warm GR semaphore probe proves the engine wedged for the
 * context (the proven-sticky post-dispatch no-store state), this knob makes
 * the submit attempt ONE bounded recovery instead of breaking immediately:
 * a TSG PREEMPT(bWait=1) forces the FECS to save/unload the channel's
 * context, then the mode-35 lane-enable tail + GPFIFO schedules are re-issued
 * (the m155 extended re-arm) and the semaphore probe is repeated. A pass
 * means the lane revived for this launch and the normal retry ladder
 * continues; a fail leaves the historical WEDGED break. Read once per wedge
 * episode. Off by default for A/B.
 */
static int gsp_phys_gr_wedge_rearm_param;
vgsp_dbg_param_named(gsp_phys_gr_wedge_rearm, gsp_phys_gr_wedge_rearm_param,
		   int, 0644);
vgsp_dbg_param_desc(gsp_phys_gr_wedge_rearm,
		 "r445: on the proven engine-wedged sem probe, attempt a bounded preempt+resched hard re-arm before giving up (default 0=off)");

int gsp_phys_gr_wedge_rearm_value(void)
{
	return gsp_phys_gr_wedge_rearm_param ? 1 : 0;
}

/*
 * r449 SHADER-CONSTANT-CACHE invalidate (gsp_phys_gr_ccache_inv; default 0).
 * The forwarded QMD's cache-control block (QMDV02_03 word 5) carries the
 * per-cache invalidate bits; the captured guest QMDs always set bits 26..29
 * (texture header/sampler/data + shader DATA) and the M91 fix adds bit 30
 * (INSTRUCTION), but bit 31 (SHADER CONSTANT - where a kernel's launch
 * parameters live) is never set. The forwarded launch's param page is
 * rewritten in place between launches (the two-bank win0 pool), so a stale
 * constant-cache line can serve the PREVIOUS launch's parameters - the
 * kernel then computes with the previous launch's pointers/sizes and the
 * current launch's tracked output pages stay untouched ("no stores").
 * Mode: 0 = off, 1 = set bit 31 only, 2 = force the full 0xff000000
 * invalidate set. Read at submission time, so it can be A/B'd at runtime.
 */
static int gsp_phys_gr_ccache_inv_param;
vgsp_dbg_param_named(gsp_phys_gr_ccache_inv, gsp_phys_gr_ccache_inv_param,
		   int, 0644);
vgsp_dbg_param_desc(gsp_phys_gr_ccache_inv,
		 "r449: forwarded-QMD shader-constant-cache invalidate: 0=off, 1=bit31, 2=all invalidate bits (default 0)");

unsigned int gsp_phys_gr_ccache_inv_value(void)
{
	if (gsp_phys_gr_ccache_inv_param < 0)
		return 0;
	if (gsp_phys_gr_ccache_inv_param > 2)
		return 2;
	return (unsigned int)gsp_phys_gr_ccache_inv_param;
}

/*
 * r410 wedge quiet window (gsp_phys_gr_wedge_quiet_ms; default 40000, clamped
 * [0,120000]; 0 disables). The sticky per-lane no-execute wedge (100% of
 * launches no-write while kept busy) is proven to CLEAR when the lane stays
 * quiet for tens of seconds (r409: a ~37 s client gap healed a wedged run;
 * r416: 58 consecutive no-write launches during a 126 s client run, first
 * launches green again after the lane sat ~52 s idle; r417: a 20 s host hold
 * did not heal, a 40 s hold did - "WEDGE-QUIET healed: engine wrote 1
 * page(s) after the 40000 ms hold"). Immediate retries and
 * re-arms do not heal it (r409/r154). So when a zero-write outcome follows a
 * previous accepted zero-write launch, the retry loop first holds this many ms
 * with NO submissions to the engine, then re-arms (lane enable + schedules)
 * and re-publishes once. The value doubles per further quiet retry. The
 * quiet window is recovery-only: a launch that wrote anything never enters it.
 */
static unsigned int gsp_phys_gr_wedge_quiet_ms_param = 40000u;
vgsp_dbg_param_named(gsp_phys_gr_wedge_quiet_ms,
		   gsp_phys_gr_wedge_quiet_ms_param, uint, 0644);
vgsp_dbg_param_desc(gsp_phys_gr_wedge_quiet_ms,
		 "Quiet-window ms before retrying a launch on a lane whose previous launch also no-wrote (0=disable, default 40000; r417: a 20 s hold did not heal, 40 s healed)");

unsigned int gsp_phys_gr_wedge_quiet_ms_value(void)
{
	unsigned int v = gsp_phys_gr_wedge_quiet_ms_param;

	if (v > 120000u)
		v = 120000u;
	return v;
}

/*
 * m69 window-0 shadow pool (gsp_phys_rmcall_gr_shadow_win0; default 0). When
 * set, the forwarded GR launch copies the QMD's program/param pages into the
 * window-0 shadow pool (module pages at VAs 0x108000..0x10f000, PTEs planted
 * at stage 3 in the proven GPFIFO/PB/QMDWIN small-PT line) and rewrites the
 * QMD pointer pairs there, instead of mapping them through the window-1
 * scratch range whose DMA_UPDATE_PDE_2 PT chain has never been proven
 * readable by the GR engine core.
 */
static int gsp_phys_rmcall_gr_shadow_win0_param;
module_param_named(gsp_phys_rmcall_gr_shadow_win0,
		   gsp_phys_rmcall_gr_shadow_win0_param, int, 0644);
MODULE_PARM_DESC(gsp_phys_rmcall_gr_shadow_win0,
		 "Copy forwarded GR program/param pages into the window-0 shadow pool (proven PT line; default 0)");

int gsp_phys_rmcall_gr_shadow_win0_value(void)
{
	return gsp_phys_rmcall_gr_shadow_win0_param;
}

/*
 * m91: keep the forwarded launch's QMD pointer pairs (param w32/33, program
 * w48/49, prefetch w8/w31) at the guest's original VAs instead of rewriting
 * them to the window-0 shadow copies (gsp_phys_rmcall_gr_ptr_guest; default
 * 0). Rationale: the m90/m91 trap shows the SM I-fetch at the shadow VA is
 * refused with WARP_ESR=MMU_NACK while the FE reads the same PT line fine,
 * so the SM walk appears to use the guest subctx page directory (which maps
 * the guest VAs) rather than the channel/ladder VAS. With this set, the
 * shadow copies are still made (for logs/bookkeeping) but unused, and the
 * engine sees exactly the pointer values the real driver's captured QMD
 * carries.
 */
static int gsp_phys_rmcall_gr_ptr_guest_param;
vgsp_dbg_param_named(gsp_phys_rmcall_gr_ptr_guest,
		   gsp_phys_rmcall_gr_ptr_guest_param, int, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_gr_ptr_guest,
		 "Keep forwarded QMD pointer pairs at the guest VAs (SM walk appears to use the guest subctx PDB; default 0)");

int gsp_phys_rmcall_gr_ptr_guest_value(void)
{
	return gsp_phys_rmcall_gr_ptr_guest_param;
}

/*
 * r1625: relocate a CODESRC-SUSPECT program page (gsp_phys_gr_codesrc_reloc;
 * default 1). The old conservative refusal left the QMD program pointer at
 * the guest VA when the program page read empty/PTE-shaped. That VA is above
 * every engine-PDB window, so the GPCCLIENT_GCC I-fetch raised a FAULT_PDE
 * and the FIFO parked (the c361-c368 wedge). With this set, the builder
 * instead copies the page into the window-0 shadow and rewrites
 * qmd[48]/[49] to the shadow VA; an empty/unsafe source is replaced by the
 * client's own known-good SPH+SASS image at the program offset (a raw
 * EXIT stub would be rejected by the SPH validation). If the shadow mapping
 * cannot be installed the launch is refused (fail-closed), so a QMD whose
 * program pointer is not engine-mapped is never published. 0 restores the
 * old guest-VA behaviour for a one-flip A/B.
 */
static int gsp_phys_gr_codesrc_reloc_param = 1;
vgsp_dbg_param_named(gsp_phys_gr_codesrc_reloc,
		   gsp_phys_gr_codesrc_reloc_param, int, 0644);
vgsp_dbg_param_desc(gsp_phys_gr_codesrc_reloc,
		 "Relocate a CODESRC-SUSPECT GR program page to an engine-mapped shadow page and rewrite the QMD pointer (default 1; 0 = keep the old guest-VA behaviour)");

int gsp_phys_gr_codesrc_reloc_value(void)
{
	return gsp_phys_gr_codesrc_reloc_param;
}

/*
 * m96: KIND (PTE bits 63:56) for the window-0 shadow pool PTEs. On Turing
 * the v2 PTE has no PITCH kind; UVM sets GENERIC_MEMORY (0x06). A kind=0
 * PTE is a candidate for the SM I-fetch MMU_NACK while the FE tolerates it.
 * Default 0 = keep the historical kind-0 encoding.
 */
static int gsp_phys_rmcall_gr_pte_kind_param;
vgsp_dbg_param_named(gsp_phys_rmcall_gr_pte_kind,
		   gsp_phys_rmcall_gr_pte_kind_param, int, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_gr_pte_kind,
		 "KIND (63:56) for window-0 shadow PTEs; 6 = GENERIC_MEMORY (default 0)");

int gsp_phys_rmcall_gr_pte_kind_value(void)
{
	return gsp_phys_rmcall_gr_pte_kind_param;
}

/*
 * m104: when the forwarded launch's bank-4 (c[0x4]) page is empty, inject the
 * demo message page (module chunk) at a server-managed VA and point
 * c[0x4][0x0] at it, so the mail_kernel's __device__ kMail read resolves.
 * Default 0.
 */
static int gsp_phys_rmcall_gr_mail_patch_param;
vgsp_dbg_param_named(gsp_phys_rmcall_gr_mail_patch,
		   gsp_phys_rmcall_gr_mail_patch_param, int, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_gr_mail_patch,
		 "Inject the mail_kernel message page when bank-4 is empty (default 0)");

int gsp_phys_rmcall_gr_mail_patch_value(void)
{
	return gsp_phys_rmcall_gr_mail_patch_param;
}

/*
 * m106: pre-install the fixed data PT pool (32 windows at
 * GSP_PHYS_RMCALL_VA_GR_DATA_BASE) during stage 3, before the channel
 * commit. Post-commit UPDATE_PDE_2 installs are accepted but ineffective
 * (m101-m105); the ctx-window installs show the pre-commit path is the
 * one the engine honours. Launch-time work is then only leaf PTE writes
 * into these freshly installed PT pages. Default 0.
 */
static int gsp_phys_rmcall_gr_data_prewin_param;
vgsp_dbg_param_named(gsp_phys_rmcall_gr_data_prewin,
		   gsp_phys_rmcall_gr_data_prewin_param, int, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_gr_data_prewin,
		 "Pre-install the data PT window pool in stage 3 (default 0)");

int gsp_phys_rmcall_gr_data_prewin_value(void)
{
	return gsp_phys_rmcall_gr_data_prewin_param;
}

/*
 * B-2: grown boot-fixed data-bounce region (gsp_phys_gr_data_region; default
 * 1). When set, gsp_phys_rmcall_pdb_build plants the 16384-page (64 MiB)
 * region at GSP_PHYS_RMCALL_GR_DATA_BOUNCE_VA0 (PD0 80..111) and the SVC
 * relocates operand pages into it; the booter's copy-in/copy-out index the
 * grown chunk. When 0, everything falls back to the legacy 205-page /
 * 68-pages-per-pointer window below the mail page, for one-flip A/B
 * trialing. Boot-fixed: it is read by the stage-3 plant, so set it at
 * insmod, not at runtime.
 */
static int gsp_phys_gr_data_region_param = 1;
vgsp_dbg_param_named(gsp_phys_gr_data_region,
		   gsp_phys_gr_data_region_param, int, 0644);
vgsp_dbg_param_desc(gsp_phys_gr_data_region,
		 "Use the grown 64 MiB data-bounce region for GR operands (default 1; 0 = legacy 205-page window)");

int gsp_phys_gr_data_region_value(void)
{
	return gsp_phys_gr_data_region_param;
}

/*
 * m113: after planting the launch's data mappings, re-register the VAS page
 * directory (UNSET+SET) to force the server walker to re-snapshot the tree;
 * all evidence says the SM walker resolves only the commit-time tree, and
 * late writes (leaf or table) are invisible. Default 0.
 */
static int gsp_phys_rmcall_gr_recommit_param;
vgsp_dbg_param_named(gsp_phys_rmcall_gr_recommit,
		   gsp_phys_rmcall_gr_recommit_param, int, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_gr_recommit,
		 "Re-register the VAS page directory after planting data (default 0)");

int gsp_phys_rmcall_gr_recommit_value(void)
{
	return gsp_phys_rmcall_gr_recommit_param;
}

/*
 * m95: program each GPC's MMU_CTRL from the hub's PFB MMU_CTRL (the real RM's
 * grInitGPCMmuPRIRegs matching-fields copy) before a forwarded launch. The
 * GPC-side walker refuses the SM I-fetch with MMU_NACK while hub-side reads
 * resolve; a GPC/hub MMU_CTRL mismatch is one candidate. Default 0.
 */
static int gsp_phys_rmcall_gr_gpc_mmu_init_param;
vgsp_dbg_param_named(gsp_phys_rmcall_gr_gpc_mmu_init,
		   gsp_phys_rmcall_gr_gpc_mmu_init_param, int, 0644);
vgsp_dbg_param_desc(gsp_phys_rmcall_gr_gpc_mmu_init,
		 "Program GPC MMU_CTRL from PFB MMU_CTRL matching fields before a forwarded launch (default 0)");

int gsp_phys_rmcall_gr_gpc_mmu_init_value(void)
{
	return gsp_phys_rmcall_gr_gpc_mmu_init_param;
}

/*
 * Ladder VAS ownership selector (gsp_phys_rmcall_vas_shared; default 0).
 * The H1 GR promote wall is a direct consequence of the ladder's
 * externally-owned FERMI_VASPACE_A: with IS_EXTERNALLY_OWNED the RM treats
 * the client (UVM) as the owner of all page tables, VA bookings and engine
 * context commitment, so the server never creates the context VA booking
 * itself and the kickoff either asserts in kchannelMapEngineCtxBuf
 * ("Externally owned object not found") or leaves the channel CTXNOTVALID.
 * The normal KMD client instead allocates the VAS with SHARED_MANAGEMENT
 * (nv_gpu_ops.c:2495): SET_PAGE_DIRECTORY is still legal (gpu_vaspace.c:
 * 3108) and migrates the ladder's committed root PDB into the RM page
 * walker, while the RM allocates the lower tables and maps/commits engine
 * contexts. 1 selects the shared-management VAS; 0 keeps the byte-identical
 * external path used by every previous cycle. Read once, at the stage-3
 * VAS alloc; a mid-session change is ignored (the VAS already exists).
 */
static bool gsp_phys_rmcall_vas_shared;
module_param_named(gsp_phys_rmcall_vas_shared, gsp_phys_rmcall_vas_shared,
		   bool, 0644);
MODULE_PARM_DESC(gsp_phys_rmcall_vas_shared,
		 "Ladder FERMI_VASPACE_A ownership (default 0: IS_EXTERNALLY_OWNED, the client owns page tables and VA/context commitment - the state under which every GR promote failed; 1: SHARED_MANAGEMENT, the client supplies the root PDB but the RM owns the lower page tables and maps/commits engine contexts, like the normal KMD client)");

bool gsp_phys_rmcall_vas_shared_value(void)
{
	return gsp_phys_rmcall_vas_shared;
}

/*
 * One-way power latch (default). Re-enabling runtime PM and D3cold after a
 * claim lets the board power-gate and the host hard-freeze on resume
 * (observed 2026-10-01); keep the pre-claim D0 policy instead and require
 * gsp_phys_repower=1 with a reviewed recovery plan to restore it.
 */
static bool gsp_phys_repower;
module_param_named(gsp_phys_repower, gsp_phys_repower, bool, 0644);
MODULE_PARM_DESC(gsp_phys_repower,
		 "Restore the pre-claim runtime-PM and D3cold policy when releasing the physical GPU (default 0: keep the board locked in D0 until reboot; on this host re-enabling D3cold after a claim can power-gate the board and hard-freeze the system)");

/* BAR0 registers sampled after claim as proof of live access. */
#define GSP_PHYS_BOOT_0		0x00000000
#define GSP_PHYS_BOOT_1		0x00000004
#define GSP_PHYS_FALCON_OS	0x00110080
#define GSP_PHYS_GSP_MAILBOX0	0x00110040
#define GSP_PHYS_GSP_MAILBOX1	0x00110044
#define GSP_PHYS_GSP_CPUCTL	0x00110100
#define GSP_PHYS_ENGINE		0x001103c0
#define GSP_PHYS_RISCV_STATUS	0x00111240
#define GSP_PHYS_WPR2_ADDR_LO	0x001fa824
#define GSP_PHYS_WPR2_ADDR_HI	0x001fa828
#define GSP_PHYS_SEC2_CPUCTL	0x00840100
#define GSP_PHYS_SEC2_MAILBOX0	0x00840040
#define GSP_PHYS_SEC2_MAILBOX1	0x00840044

/* Falcon CPUCTL bits (same encoding on the GSP and SEC2 falcons). */
#define GSP_PHYS_CPUCTL_STARTCPU	BIT(1)
#define GSP_PHYS_CPUCTL_HALTED		BIT(4)
#define GSP_PHYS_RISCV_ACTIVE		BIT(0)

/* Settle time after the distribution driver probes before releasing D0. */
#define GSP_PHYS_POWER_SETTLE_MS	1500
/* Bounded post-rebind readiness gate before the D0 locks are released. */
#define GSP_PHYS_REBIND_GATE_TRIES	200	/* 200 x 50 ms = 10 s */
#define GSP_PHYS_REBIND_GATE_POLL_MS	50
/* Bounded D0 settle check before the unbind. */
#define GSP_PHYS_D0_SETTLE_TRIES	100	/* 100 x 20 ms = 2 s */
#define GSP_PHYS_D0_SETTLE_POLL_MS	20
/* GPU + up to 7 sibling functions + upstream root port. */
#define GSP_PHYS_MAX_POWER_LOCKS	16

/*
 * One device held in D0 across the claim window. The pre-lock runtime-PM
 * and D3cold policy is recorded so the unlock restores exactly that policy.
 */
struct gsp_phys_power_lock {
	struct pci_dev *pdev;
	bool was_runtime_auto;
	bool was_d3cold_enabled;
};

struct gsp_phys_gpu {
	struct pci_dev *pdev;
	struct pci_dev *target_pdev;	/* exact GPU selected for claim (guards multi-GPU probe) */
	void __iomem *bar0;
	void __iomem *bar1;
	void __iomem *bar3;
	resource_size_t bar0_len;
	resource_size_t bar1_len;
	resource_size_t bar3_len;
	void *flush_va;		/* Discrete GPU sysmembar flush target page */
	dma_addr_t flush_dma;
	const struct firmware *fw;
	u32 fw_crc32;
	u64 fw_image_offset;
	u64 fw_image_size;
	u64 fw_sig_offset;
	u64 fw_sig_size;
	bool fw_loaded;
	bool enabled;
	bool regions;
	bool drv_registered;
	bool claimed;
	bool nova_core_adopted;
	bool direct_identity_dma;	/* verified 1:1 DMA when no IOMMU domain exists */
	int dma_domain_identity_cached;	/* -2 = uncached, else cached identity result */
	enum vgsp_gpu_arch arch;
	bool is_gb10b;
	/*
	 * Extra runtime-PM usage reference held on the GPU for the duration
	 * of the claim; see gsp_phys_runtime_ref_hold().
	 */
	bool runtime_ref_held;
	struct gsp_phys_boot boot;
	struct gsp_phys_power_lock locks[GSP_PHYS_MAX_POWER_LOCKS];
	unsigned int nr_locks;
	struct clk *gb10b_clks[GSP_PHYS_GB10B_MAX_CLKS];
	unsigned long gb10b_clk_orig[GSP_PHYS_GB10B_MAX_CLKS];
#ifdef CONFIG_INTERCONNECT
	struct icc_path *gb10b_icc_gpu;
	struct icc_path *gb10b_icc_nvd;
#endif
};

static struct gsp_phys_gpu phys = {
	.dma_domain_identity_cached = -2,
};
static DEFINE_MUTEX(phys_probe_lock);

const char *gsp_phys_bdf_filter(void)
{
	return (gsp_phys_bdf_param && gsp_phys_bdf_param[0]) ?
		gsp_phys_bdf_param : NULL;
}

bool gsp_phys_bdf_matches(const struct pci_dev *pdev)
{
	const char *bdf = gsp_phys_bdf_filter();

	if (!pdev)
		return false;
	if (!bdf)
		return true;
	return strcmp(pci_name((struct pci_dev *)pdev), bdf) == 0;
}

static void gsp_phys_gb10b_clks_boost(struct pci_dev *pdev, void __iomem *bar0)
{
	static const struct {
		const char *name;
		u32 fuse_bit;
		bool is_gpc;
		bool is_nvd;
	} tbl[GSP_PHYS_GB10B_MAX_CLKS] = {
		{ "gpc0clk",  BIT(0), true,  false },
		{ "gpc1clk",  BIT(1), true,  false },
		{ "gpc2clk",  BIT(2), true,  false },
		{ "nvdclk",   0,      false, true  },
		{ "sysclk",   0,      false, false },
		{ "uprocclk", 0,      false, false },
	};
	u32 gpc_fuse_mask = 0;
	unsigned long gpc_max = 0, nvd_max = 0;
	int i;

	if (!pdev || !READ_ONCE(gsp_phys_gb10b_clk_boost))
		return;
	if (bar0)
		gpc_fuse_mask = readl(bar0 + 0x00820c1c);

	for (i = 0; i < GSP_PHYS_GB10B_MAX_CLKS; i++) {
		struct clk *clk;
		unsigned long orig, target, after;
		long rounded;

		if (tbl[i].fuse_bit && gpc_fuse_mask &&
		    (gpc_fuse_mask & tbl[i].fuse_bit))
			continue;
		clk = clk_get(&pdev->dev, tbl[i].name);
		if (IS_ERR_OR_NULL(clk))
			continue;
		orig = clk_get_rate(clk);
		rounded = clk_round_rate(clk, ULONG_MAX);
		target = (rounded > 0) ? (unsigned long)rounded : 0;
		if (target)
			clk_set_rate(clk, target);
		after = clk_get_rate(clk);
		phys.gb10b_clks[i] = clk;
		phys.gb10b_clk_orig[i] = orig;
		if (tbl[i].is_gpc && after > gpc_max)
			gpc_max = after;
		if (tbl[i].is_nvd && after > nvd_max)
			nvd_max = after;
		pr_info("vgsp-gb10b: clk %-8s %lu -> %lu MHz (fmax=%lu MHz)\n",
			tbl[i].name, orig / 1000000UL, after / 1000000UL,
			target / 1000000UL);
	}

#ifdef CONFIG_INTERCONNECT
	if (gpc_max) {
		struct icc_path *p = of_icc_get(&pdev->dev, "gpu-write");

		if (!IS_ERR_OR_NULL(p)) {
			/* 8 MSS ports * 32 B * 0.4 efficiency factor */
			u32 kBps = Bps_to_icc((u64)gpc_max * 8ULL * 32ULL *
					      400ULL / 1000ULL);
			icc_set_bw(p, kBps, 0);
			phys.gb10b_icc_gpu = p;
			pr_info("vgsp-gb10b: icc gpu-write bw=%u kBps\n", kBps);
		}
	}
	if (nvd_max) {
		struct icc_path *p = of_icc_get(&pdev->dev, "video-write");

		if (!IS_ERR_OR_NULL(p)) {
			u32 kBps = Bps_to_icc((u64)nvd_max * 8ULL * 32ULL *
					      400ULL / 1000ULL);
			icc_set_bw(p, kBps, 0);
			phys.gb10b_icc_nvd = p;
			pr_info("vgsp-gb10b: icc video-write bw=%u kBps\n", kBps);
		}
	}
#endif
}

static void gsp_phys_gb10b_clks_release(void)
{
	int i;

#ifdef CONFIG_INTERCONNECT
	if (phys.gb10b_icc_gpu) {
		icc_set_bw(phys.gb10b_icc_gpu, 0, 0);
		icc_put(phys.gb10b_icc_gpu);
		phys.gb10b_icc_gpu = NULL;
	}
	if (phys.gb10b_icc_nvd) {
		icc_set_bw(phys.gb10b_icc_nvd, 0, 0);
		icc_put(phys.gb10b_icc_nvd);
		phys.gb10b_icc_nvd = NULL;
	}
#endif
	for (i = GSP_PHYS_GB10B_MAX_CLKS - 1; i >= 0; i--) {
		if (!phys.gb10b_clks[i])
			continue;
		if (phys.gb10b_clk_orig[i])
			clk_set_rate(phys.gb10b_clks[i], phys.gb10b_clk_orig[i]);
		clk_put(phys.gb10b_clks[i]);
		phys.gb10b_clks[i] = NULL;
		phys.gb10b_clk_orig[i] = 0;
	}
}

bool gsp_phys_gpu_claimed(void)
{
	return phys.claimed;
}

void __iomem *gsp_phys_gpu_bar0(void)
{
	return phys.bar0;
}

void __iomem *gsp_phys_gpu_doorbell_iomem(u64 *bar0_off_out, u64 *size_out)
{
	if (phys.nova_core_adopted) {
		void __iomem *io = vgsp_nova_core_doorbell_iomem(bar0_off_out,
								 size_out);

		if (io)
			return io;
	}
	if (!phys.bar0)
		return NULL;
	/* Standalone USERMODE doorbell window: BAR0 + 0x810000 (64 KiB). */
	if (bar0_off_out)
		*bar0_off_out = 0x00810000ULL;
	if (size_out)
		*size_out = 0x00010000ULL;
	return phys.bar0 + 0x00810000u;
}

void __iomem *gsp_phys_gpu_runlist_iomem(u64 *bar0_off_out, u64 *size_out)
{
	if (phys.nova_core_adopted) {
		void __iomem *io = vgsp_nova_core_runlist_iomem(bar0_off_out,
								size_out);

		if (io)
			return io;
	}
	if (!phys.bar0)
		return NULL;
	/* Standalone FIFO runlist window: BAR0 + 0x002000 (16 KiB). */
	if (bar0_off_out)
		*bar0_off_out = 0x00002000ULL;
	if (size_out)
		*size_out = 0x00004000ULL;
	return phys.bar0 + 0x00002000u;
}

/*
 * L2 invalidates on the physical GPU for a guest.
 *
 * A guest under vGPU cannot invalidate the L2 itself: its RM writes
 * NV_VIRTUAL_FUNCTION_PRIV_L2_{SYSMEM,PEERMEM}_INVALIDATE and expects the
 * host to do the work, and its user-mode pushes end frames with
 * subchannel-6 MEM_OP_D invalidates that only the host can service. Guest
 * work runs on the physical GPU here, so the physical L2 must be
 * invalidated too, or GPU reads (a semaphore acquire polling system memory)
 * keep seeing lines cached before the CPU wrote them.
 *
 * Turing to Ada: RM's kmemsysWriteL2{Sysmem,Peermem}InvalidateReg_TU102
 * writes PENDING to BAR0 + NV_VIRTUAL_FUNCTION_FULL_PHYS_OFFSET (0xb80000)
 * + 0xf00 / 0xf04 and polls until PENDING and OUTSTANDING read 0. Other
 * architectures: RM's HAL does nothing there, so neither do we.
 */
#define GSP_PHYS_VF_FULL_PHYS_OFFSET		0x00b80000u
#define GSP_PHYS_VF_L2_SYSMEM_INVALIDATE	0x00000f00u
#define GSP_PHYS_VF_L2_PEERMEM_INVALIDATE	0x00000f04u
#define GSP_PHYS_L2_INVAL_PENDING		BIT(0)
#define GSP_PHYS_L2_INVAL_OUTSTANDING		BIT(1)
#define GSP_PHYS_L2_INVAL_BUSY \
	(GSP_PHYS_L2_INVAL_PENDING | GSP_PHYS_L2_INVAL_OUTSTANDING)
#define GSP_PHYS_L2_INVAL_TIMEOUT_US		10000u
/*
 * An invalidate normally completes within a few microseconds, and the
 * verbatim submit path waits for two of them before each batch. Poll that
 * long without sleeping: a sleeping poll returns after about 13 us, which
 * doubled the round trip of small guest jobs. Longer waits sleep. Also how
 * long a request that timed out earlier may take to finish before the next
 * one is written (gsp_phys_l2_busy).
 */
#define GSP_PHYS_L2_INVAL_SPIN_US		50u
/* The spinning poll waits 1 us between reads. */
#define GSP_PHYS_L2_INVAL_SPIN_DELAY_US		1u
/* The sleeping poll waits 3 to 10 us between reads (as readl_poll_timeout). */
#define GSP_PHYS_L2_INVAL_SLEEP_MIN_US		3u
#define GSP_PHYS_L2_INVAL_SLEEP_MAX_US		10u
/* After a timeout, invalidates that may back off fail at once this long. */
#define GSP_PHYS_L2_INVAL_BACKOFF_MS		100u
#define GSP_PHYS_L2_INVAL_DOMAINS		2

/*
 * Serialises the invalidates, and keeps BAR0 mapped while one runs: every
 * path that clears phys.claimed does it under this lock
 * (gsp_phys_set_unclaimed()) before BAR0 can be unmapped. The callers run in
 * thread context, so a poll past GSP_PHYS_L2_INVAL_SPIN_US sleeps.
 */
static DEFINE_MUTEX(gsp_phys_l2_lock);

/*
 * Per domain, under gsp_phys_l2_lock: set when an invalidate of a caller that
 * may back off timed out. Until retry_at such a caller is not polled again,
 * so a stuck L2 costs it at most one timed-out poll per backoff period. Any
 * completed invalidate of the domain ends the backoff; a timeout of a caller
 * that never backs off (a ring batch) does not extend it.
 */
static bool gsp_phys_l2_stuck[GSP_PHYS_L2_INVAL_DOMAINS];
static unsigned long gsp_phys_l2_retry_at[GSP_PHYS_L2_INVAL_DOMAINS];

/*
 * Per domain, under gsp_phys_l2_lock: the last request written timed out,
 * that is the register still read PENDING or OUTSTANDING after the deadline
 * (the poll result before fault injection). Nothing documents that the
 * register accepts a new request while one is busy, so the next caller of
 * any kind first polls for both bits clear, for at most
 * GSP_PHYS_L2_INVAL_SPIN_US, and reports a timeout without writing when they
 * stay set. Cleared once they read clear. Kept across a release and a new
 * claim of the GPU: a request may still be busy then, and checking costs
 * one read.
 */
static bool gsp_phys_l2_busy[GSP_PHYS_L2_INVAL_DOMAINS];

#if VGSP_DEBUG
/*
 * Fault injection: the next N polled invalidates report a timeout after the
 * real poll.
 */
static unsigned int gsp_phys_l2_inval_fail;
vgsp_dbg_param_named(l2_inval_fail, gsp_phys_l2_inval_fail, uint, 0644);
vgsp_dbg_param_desc(l2_inval_fail,
		    "report the next N physical L2 invalidates as timed out");

static int gsp_phys_l2_inval_injected(int ret)
{
	unsigned int left = READ_ONCE(gsp_phys_l2_inval_fail);

	if (ret || !left)
		return ret;
	/* A concurrent write of the parameter wins. */
	if (cmpxchg(&gsp_phys_l2_inval_fail, left, left - 1) != left)
		return ret;
	pr_info("vgsp-phys: injected L2 invalidate timeout (%u left)\n",
		left - 1);
	return -ETIMEDOUT;
}
#else
static inline int gsp_phys_l2_inval_injected(int ret)
{
	return ret;
}
#endif

static void gsp_phys_set_claimed(void)
{
	unsigned int i;

	mutex_lock(&gsp_phys_l2_lock);
	for (i = 0; i < GSP_PHYS_L2_INVAL_DOMAINS; i++)
		gsp_phys_l2_stuck[i] = false;
	WRITE_ONCE(phys.claimed, true);
	mutex_unlock(&gsp_phys_l2_lock);
}

static void gsp_phys_set_unclaimed(void)
{
	mutex_lock(&gsp_phys_l2_lock);
	WRITE_ONCE(phys.claimed, false);
	mutex_unlock(&gsp_phys_l2_lock);
}

/*
 * Polls an invalidate register until PENDING and OUTSTANDING read clear, for
 * at most @timeout_us from @start, the time taken right before the request
 * was written. Reads are 1 us apart for the first GSP_PHYS_L2_INVAL_SPIN_US
 * (or @timeout_us, if shorter) and 3 to 10 us apart, sleeping, after that.
 * Both limits are absolute times on the monotonic clock, so time spent
 * preempted counts against them and does not extend the poll. When the
 * deadline has passed, in either stage, the register is read once more and
 * only that read decides: a request that finished while the thread was not
 * running is not reported as timed out.
 */
static int gsp_phys_l2_poll(void __iomem *reg, ktime_t start, u32 timeout_us,
			    u32 *val)
{
	ktime_t deadline = ktime_add_us(start, timeout_us);
	ktime_t spin_end = ktime_add_us(start, min(timeout_us,
						   GSP_PHYS_L2_INVAL_SPIN_US));
	ktime_t now;
	bool expired;
	u32 v;

	for (;;) {
		now = ktime_get();
		expired = ktime_after(now, deadline);
		/* The read below must not move before the deadline check. */
		barrier();
		v = readl(reg);
		if (!(v & GSP_PHYS_L2_INVAL_BUSY) || expired)
			break;
		if (ktime_before(now, spin_end))
			udelay(GSP_PHYS_L2_INVAL_SPIN_DELAY_US);
		else
			usleep_range(GSP_PHYS_L2_INVAL_SLEEP_MIN_US,
				     GSP_PHYS_L2_INVAL_SLEEP_MAX_US);
	}
	*val = v;
	return v & GSP_PHYS_L2_INVAL_BUSY ? -ETIMEDOUT : 0;
}

static bool gsp_phys_ptimer_word_bad(u32 v)
{
	return v == ~0u || (v & 0xffff0000u) == 0xbadf0000u;
}

#define GSP_PHYS_PTIMER_TIME_0		0x00009400u
#define GSP_PHYS_PTIMER_TIME_1		0x00009410u
#define GSP_PHYS_PTIMER_TRIES		3

/*
 * Reads the physical PTIMER for a guest's timer: TIME_1, TIME_0 and TIME_1
 * again, up to GSP_PHYS_PTIMER_TRIES times for a carry. The board's BAR0
 * stays mapped while gsp_phys_l2_lock is held and the board is claimed
 * (unclaim takes the lock before the unmap). Never waits for the lock:
 * -EBUSY, and the caller reads again later. -ENODEV when no board is
 * claimed, -EIO when a word reads all ones or as a PRI error (0xbadf....)
 * or the high word kept changing.
 */
int gsp_phys_gpu_read_ptimer(u64 *ns)
{
	int ret = -EIO;
	int i;

	if (!mutex_trylock(&gsp_phys_l2_lock))
		return -EBUSY;
	if (!READ_ONCE(phys.claimed) || !phys.bar0 ||
	    phys.bar0_len < GSP_PHYS_PTIMER_TIME_1 + 4) {
		ret = -ENODEV;
		goto out;
	}
	for (i = 0; i < GSP_PHYS_PTIMER_TRIES; i++) {
		u32 hi = readl(phys.bar0 + GSP_PHYS_PTIMER_TIME_1);
		u32 lo = readl(phys.bar0 + GSP_PHYS_PTIMER_TIME_0);
		u32 hi2 = readl(phys.bar0 + GSP_PHYS_PTIMER_TIME_1);

		if (gsp_phys_ptimer_word_bad(hi) ||
		    gsp_phys_ptimer_word_bad(lo) ||
		    gsp_phys_ptimer_word_bad(hi2))
			break;
		if (hi == hi2) {
			*ns = ((u64)hi << 32) | lo;
			ret = 0;
			break;
		}
	}
out:
	mutex_unlock(&gsp_phys_l2_lock);
	return ret;
}

int gsp_phys_gpu_l2_invalidate(enum gsp_phys_l2_inval what, bool may_back_off)
{
	unsigned int d = what == GSP_PHYS_L2_INVAL_PEERMEM ? 1 : 0;
	void __iomem *reg;
	bool not_written = false;
	ktime_t start;
	u32 off, val = 0;
	int ret;

	might_sleep();
	if (d)
		off = GSP_PHYS_VF_L2_PEERMEM_INVALIDATE;
	else
		off = GSP_PHYS_VF_L2_SYSMEM_INVALIDATE;

	mutex_lock(&gsp_phys_l2_lock);
	if (!READ_ONCE(phys.claimed) || !phys.bar0 ||
	    (phys.arch != VGSP_ARCH_TU104 &&
	     !vgsp_arch_is_ga10x_or_ada(phys.arch))) {
		mutex_unlock(&gsp_phys_l2_lock);
		return 0;
	}
	if (may_back_off && gsp_phys_l2_stuck[d] &&
	    time_before(jiffies, gsp_phys_l2_retry_at[d])) {
		mutex_unlock(&gsp_phys_l2_lock);
		return -EAGAIN;
	}
	reg = phys.bar0 + GSP_PHYS_VF_FULL_PHYS_OFFSET + off;
	/* Never write a request over one that timed out and is still busy. */
	if (gsp_phys_l2_busy[d] &&
	    gsp_phys_l2_poll(reg, ktime_get(), GSP_PHYS_L2_INVAL_SPIN_US,
			     &val)) {
		not_written = true;
		ret = -ETIMEDOUT;
	} else {
		/*
		 * The deadline starts with the request: no preemption between
		 * the clock sample and the write, so a just-written request is
		 * not timed out for time the thread spent descheduled before
		 * it. The poll may sleep, so it runs preemptible again.
		 */
		preempt_disable();
		start = ktime_get();
		iowrite32(GSP_PHYS_L2_INVAL_PENDING, reg);
		preempt_enable();
		ret = gsp_phys_l2_poll(reg, start,
				       GSP_PHYS_L2_INVAL_TIMEOUT_US, &val);
		/* What the hardware did, before fault injection. */
		gsp_phys_l2_busy[d] = ret != 0;
		/* The backoff below follows the result after injection. */
		ret = gsp_phys_l2_inval_injected(ret);
	}
	if (!ret) {
		gsp_phys_l2_stuck[d] = false;
	} else if (may_back_off) {
		gsp_phys_l2_stuck[d] = true;
		gsp_phys_l2_retry_at[d] = jiffies +
			msecs_to_jiffies(GSP_PHYS_L2_INVAL_BACKOFF_MS);
	}
	mutex_unlock(&gsp_phys_l2_lock);

	if (not_written)
		pr_warn_ratelimited("vgsp-phys: L2 %s invalidate not written: the one that timed out earlier is still busy (reg=0x%x val=0x%x)\n",
				    what == GSP_PHYS_L2_INVAL_PEERMEM ?
				    "peermem" : "sysmem",
				    GSP_PHYS_VF_FULL_PHYS_OFFSET + off, val);
	else if (ret)
		pr_warn_ratelimited("vgsp-phys: L2 %s invalidate timed out (reg=0x%x val=0x%x)\n",
				    what == GSP_PHYS_L2_INVAL_PEERMEM ?
				    "peermem" : "sysmem",
				    GSP_PHYS_VF_FULL_PHYS_OFFSET + off, val);
	return ret;
}

/*
 * CRC32 of the staged GSP firmware image (0 when no image is loaded). The
 * backend static-config snapshot caches it as its firmware key.
 */
u32 gsp_phys_gpu_fw_crc32(void)
{
	return phys.fw_crc32;
}

/*
 * P6 guest-RAM file translation (supersedes the dead VFIO-domain lookup).
 *
 * The mdev is registered with vfio_register_emulated_iommu_dev(): its VFIO
 * type-1 container keeps the guest DMA mappings privately, so
 * iommu_get_domain_for_dev(mdev_dev) returns NULL and the original
 * iommu_iova_to_phys() translation can never resolve a guest GPA at runtime
 * (observed live: every call returned -ENODEV). The authoritative source is
 * therefore the guest RAM backing file: QEMU starts the guest with
 * memory-backend-file,...,share=yes, so guest physical RAM is the page cache
 * of a shared file. A GPA is translated by reading the file page that holds
 * it (read_cache_page() pulls it into the page cache and pins it for the
 * read) and converting that page to a host PA with page_to_phys(). The
 * ranges map guest GPA windows to file offsets; up to four windows per file.
 *
 * Per-mdev records (dual-guest goal 1.0): a guest RAM backing file belongs
 * to ONE guest session, so the record moves with the mdev. Slot 0 is the
 * legacy record (vgpu == NULL): it is what the historical top-level
 * gsp-phys-guest-ram debugfs write configures and it serves the first/only
 * open mdev exactly as the pre-dual-guest code did (one guest: byte-identical
 * behaviour). A per-mdev record is configured with the mdev UUID as an extra
 * first token on the same debugfs file and serves only that mdev; the
 * record is released when the mdev is removed (gsp_phys_guest_ram_vgpu_clear)
 * or when the physical cycle ends (gsp_phys_guest_ram_clear).
 *
 * Locking: guest_ram_lock serialises configure/clear against each other and
 * against the translators; it is held across read_cache_page() (which may
 * sleep) so a clear cannot fput the file while a translation is using it.
 * Within one record the historical rule is unchanged: the first configure
 * opens the file, a different path is refused -EBUSY, more ranges of the
 * same file may be added.
 */
#define GSP_PHYS_GUEST_RAM_RANGES	4
/* Per-mdev guest-RAM records (up to 16 concurrent VMs). */
#define GSP_PHYS_GUEST_RAM_MDEVS	16

struct gsp_phys_guest_ram_range {
	u64 gpa_base;
	u64 file_offset;
	u64 size;
};

struct gsp_phys_guest_ram_rec {
	struct nv_vgpu_device *vgpu;	/* NULL = legacy (first/only open mdev) */
	struct file *file;
	char path[128];
	struct gsp_phys_guest_ram_range ranges[GSP_PHYS_GUEST_RAM_RANGES];
	unsigned int ranges_n;
	struct xarray vfio_pages;	/* gpa_pfn -> struct page * (vfio_pin_pages fallback) */
	bool vfio_xa_init;
};

static struct gsp_phys_guest_ram_rec guest_ram_legacy;
static struct gsp_phys_guest_ram_rec guest_ram_mdevs[GSP_PHYS_GUEST_RAM_MDEVS];
static DEFINE_MUTEX(guest_ram_lock);

/* Caller holds guest_ram_lock. NULL when this vgpu has no bound record. */
static struct gsp_phys_guest_ram_rec *
gsp_phys_guest_ram_rec_find_locked(const struct nv_vgpu_device *vgpu)
{
	unsigned int i;

	if (!vgpu)
		return NULL;
	for (i = 0; i < GSP_PHYS_GUEST_RAM_MDEVS; i++)
		if (guest_ram_mdevs[i].vgpu == vgpu)
			return &guest_ram_mdevs[i];
	return NULL;
}

/* Caller holds guest_ram_lock. NULL when every per-mdev slot is taken. */
static struct gsp_phys_guest_ram_rec *
gsp_phys_guest_ram_rec_alloc_locked(struct nv_vgpu_device *vgpu)
{
	unsigned int i;

	for (i = 0; i < GSP_PHYS_GUEST_RAM_MDEVS; i++)
		if (!guest_ram_mdevs[i].vgpu) {
			guest_ram_mdevs[i].vgpu = vgpu;
			return &guest_ram_mdevs[i];
		}
	return NULL;
}

/*
 * Number of mdevs whose VFIO device is currently open. Shared by the
 * per-mdev debugfs selector (which mdev does this UUID name?) and the
 * single-guest guard on the legacy test-only paths.
 */
int gsp_phys_open_mdev_count(void)
{
	struct nv_vgpu_device *d;
	int n = 0;

	mutex_lock(&nv_vgpu_driver.lock);
	list_for_each_entry(d, &nv_vgpu_driver.devices, list) {
		if (atomic_read(&d->vfio_dev_open_count) > 0)
			n++;
	}
	mutex_unlock(&nv_vgpu_driver.lock);
	return n;
}

/*
 * Resolve an OPEN mdev by its device name (the mdev UUID, e.g.
 * "b6acdc5e-..."). Returns the device or NULL. The caller must use the
 * result only while that mdev's VFIO fd is known to be open (the same
 * lifetime rule as the first-open resolution below): the driver list is
 * walked under nv_vgpu_driver.lock, but the returned pointer is not
 * reference-counted.
 */
struct nv_vgpu_device *gsp_phys_open_mdev_by_name(const char *name)
{
	struct nv_vgpu_device *d, *found = NULL;

	if (!name || !*name)
		return NULL;
	mutex_lock(&nv_vgpu_driver.lock);
	list_for_each_entry(d, &nv_vgpu_driver.devices, list) {
		if (atomic_read(&d->vfio_dev_open_count) > 0 && d->mdev &&
		    !strcmp(dev_name(&d->mdev->dev), name)) {
			found = d;
			break;
		}
	}
	mutex_unlock(&nv_vgpu_driver.lock);
	return found;
}

/*
 * Shared configure body for one record: open the record's file (first call)
 * and add (or replace, keyed by gpa_base) one GPA window. The first call
 * opens the file read-only and fixes the path for the record's lifetime;
 * later calls may only add ranges of that same file. The file must be a
 * regular file and every range must fit inside its current size, so a
 * translation can never index a page beyond EOF. Returns 0, -EBUSY for a
 * different path, -ENOSPC with all four ranges in use, or the
 * file/argument error. `who` is "" for the legacy record and
 * " for mdev <uuid>" for a per-mdev record; the legacy strings stay
 * byte-identical.
 */
static int gsp_phys_guest_ram_rec_configure(struct gsp_phys_guest_ram_rec *rec,
					    const char *path, u64 gpa_base,
					    u64 file_offset, u64 size,
					    const char *who)
{
	struct gsp_phys_guest_ram_range *range;
	struct file *f = NULL;
	unsigned int i;
	int ret = 0;

	if (!rec || !path || !*path)
		return -EINVAL;
	/*
	 * BAR1 and BAR2 map whole pages of the file: a range that starts or
	 * ends inside a page would show other bytes, or bytes past it.
	 */
	if (!PAGE_ALIGNED(gpa_base) || !PAGE_ALIGNED(file_offset) ||
	    !PAGE_ALIGNED(size)) {
		pr_err("vgsp: guest RAM range (gpa=0x%llx off=0x%llx size=0x%llx) is not whole pages; refusing\n",
		       gpa_base, file_offset, size);
		return -EINVAL;
	}

	mutex_lock(&guest_ram_lock);

	if (!rec->file) {
		/*
		 * O_LARGEFILE is required: the guest RAM file is multi-GiB and
		 * generic_file_open() (shmem's open) refuses a file beyond
		 * MAX_NON_LFS without it (-EOVERFLOW).
		 */
		f = filp_open(path, O_RDONLY | O_LARGEFILE, 0);
		if (IS_ERR(f)) {
			ret = PTR_ERR(f);
			goto out;
		}
		if (!S_ISREG(file_inode(f)->i_mode)) {
			pr_err("vgsp: guest RAM %s is not a regular file; refusing\n",
			       path);
			ret = -EINVAL;
			goto out_fput;
		}
		/*
		 * Reject a range that does not fit the file, including a
		 * file_offset + size overflow (a wrapped end would otherwise
		 * pass the size check and index nonsense).
		 */
		if (file_offset + size < file_offset ||
		    i_size_read(file_inode(f)) < file_offset + size) {
			pr_err("vgsp: guest RAM range (off=0x%llx size=0x%llx) does not fit %s (file size=0x%llx); refusing\n",
			       file_offset, size, path,
			       (u64)i_size_read(file_inode(f)));
			ret = -ERANGE;
			goto out_fput;
		}
		rec->file = f;
		strscpy(rec->path, path, sizeof(rec->path));
	} else if (strcmp(rec->path, path)) {
		if (who[0])
			pr_err("vgsp: guest RAM already configured from %s; one file per guest session (reload or mdev remove to switch); refusing %s\n",
			       rec->path, path);
		else
			pr_err("vgsp: guest RAM already configured from %s; one file per module cycle (reload to switch); refusing %s\n",
			       rec->path, path);
		ret = -EBUSY;
		goto out;
	}

	for (i = 0, range = NULL; i < rec->ranges_n; i++) {
		if (rec->ranges[i].gpa_base == gpa_base) {
			range = &rec->ranges[i];
			break;
		}
	}
	if (!range) {
		if (rec->ranges_n >= GSP_PHYS_GUEST_RAM_RANGES) {
			ret = -ENOSPC;
			goto out;
		}
		range = &rec->ranges[rec->ranges_n++];
		range->gpa_base = gpa_base;
	}
	range->file_offset = file_offset;
	range->size = size;

	pr_info("vgsp: guest RAM configured%s: path=%s gpa=0x%llx off=0x%llx size=0x%llx (ranges=%u)\n",
		who, rec->path, gpa_base, file_offset, size, rec->ranges_n);

out:
	mutex_unlock(&guest_ram_lock);
	return ret;

out_fput:
	fput(f);
	goto out;
}

/*
 * Configure the legacy guest RAM record (the historical top-level
 * gsp-phys-guest-ram write). Serves the first/only open mdev exactly as
 * before the per-mdev records existed.
 */
int gsp_phys_guest_ram_configure(const char *path, u64 gpa_base,
				 u64 file_offset, u64 size)
{
	return gsp_phys_guest_ram_rec_configure(&guest_ram_legacy, path,
						gpa_base, file_offset, size,
						"");
}

/*
 * Configure the guest RAM record bound to one mdev (per-mdev selector on the
 * debugfs write). A record for this vgpu is created on first use and closed
 * by gsp_phys_guest_ram_vgpu_clear() when the mdev is removed. A failed
 * first configure leaves no bound record behind.
 */
int gsp_phys_guest_ram_configure_vgpu(struct nv_vgpu_device *vgpu,
				      const char *path, u64 gpa_base,
				      u64 file_offset, u64 size)
{
	struct gsp_phys_guest_ram_rec *rec;
	char who[80];
	const char *name = (vgpu && vgpu->mdev) ?
			   dev_name(&vgpu->mdev->dev) : "?";
	bool fresh = false;
	int ret;

	if (!vgpu)
		return -EINVAL;

	mutex_lock(&guest_ram_lock);
	rec = gsp_phys_guest_ram_rec_find_locked(vgpu);
	if (!rec) {
		rec = gsp_phys_guest_ram_rec_alloc_locked(vgpu);
		if (!rec) {
			mutex_unlock(&guest_ram_lock);
			pr_err("vgsp: guest RAM: no free per-mdev record slot (max %u); refusing mdev %s\n",
			       GSP_PHYS_GUEST_RAM_MDEVS, name);
			return -ENOSPC;
		}
		fresh = true;
	}
	mutex_unlock(&guest_ram_lock);

	scnprintf(who, sizeof(who), " for mdev %s", name);
	ret = gsp_phys_guest_ram_rec_configure(rec, path, gpa_base,
					       file_offset, size, who);

	/*
	 * A fresh record whose first configure failed must not hold the slot
	 * (the vgpu pointer would otherwise be reserved with no file and the
	 * next attempt could not create a clean record).
	 */
	if (ret && fresh) {
		mutex_lock(&guest_ram_lock);
		if (rec->file)
			ret = 0;	/* raced with another configure; keep it */
		else
			rec->vgpu = NULL;
		mutex_unlock(&guest_ram_lock);
	}
	return ret;
}

/* Unpin all vfio_pin_pages() cached entries for one record without holding guest_ram_lock. */
static void gsp_phys_guest_ram_unpin_rec(struct gsp_phys_guest_ram_rec *rec)
{
	struct nv_vgpu_device *vgpu;
	unsigned long idx;
	void *entry;
	u64 batch[64];
	unsigned int n, unpinned = 0;

	for (;;) {
		n = 0;
		mutex_lock(&guest_ram_lock);
		vgpu = rec->vgpu;
		if (!rec->vfio_xa_init) {
			mutex_unlock(&guest_ram_lock);
			break;
		}
		xa_for_each(&rec->vfio_pages, idx, entry) {
			xa_erase(&rec->vfio_pages, idx);
			batch[n++] = (u64)idx << PAGE_SHIFT;
			if (n == ARRAY_SIZE(batch))
				break;
		}
		mutex_unlock(&guest_ram_lock);

		if (!n)
			break;
		if (vgpu) {
			unsigned int j;

			for (j = 0; j < n; j++)
				vfio_unpin_pages(&vgpu->vfio_dev,
						 (dma_addr_t)batch[j], 1);
		}
		unpinned += n;
	}
	if (unpinned)
		pr_info("vgsp: unpinned %u vfio_pin_pages() guest RAM page(s)\n",
			unpinned);
}

/* Lock held: close one record's file and drop its ranges. */
static void gsp_phys_guest_ram_rec_close(struct gsp_phys_guest_ram_rec *rec,
					 const char *release_log)
{
	if (rec->file) {
		pr_info("%s: path=%s ranges=%u\n", release_log,
			rec->path, rec->ranges_n);
		fput(rec->file);
		rec->file = NULL;
	}
	rec->path[0] = '\0';
	memset(rec->ranges, 0, sizeof(rec->ranges));
	rec->ranges_n = 0;
}

/*
 * Close every configured guest RAM record (legacy and per-mdev) and drop
 * every range. Called from the physical-GPU release path so module unload
 * and a backend release end the file references; a fresh cycle reconfigures
 * from debugfs. The legacy release log line is unchanged.
 */
void gsp_phys_guest_ram_clear(void)
{
	unsigned int i;

	for (i = 0; i < GSP_PHYS_GUEST_RAM_MDEVS; i++)
		gsp_phys_guest_ram_unpin_rec(&guest_ram_mdevs[i]);

	mutex_lock(&guest_ram_lock);
	gsp_phys_guest_ram_rec_close(&guest_ram_legacy,
				     "vgsp: guest RAM released");
	for (i = 0; i < GSP_PHYS_GUEST_RAM_MDEVS; i++) {
		gsp_phys_guest_ram_rec_close(&guest_ram_mdevs[i],
					     "vgsp: guest RAM released for mdev");
		guest_ram_mdevs[i].vgpu = NULL;
	}
	mutex_unlock(&guest_ram_lock);
}

/*
 * Release the guest RAM record bound to one mdev. Called from the mdev
 * cleanup path so the file reference and the vgpu pointer never outlive the
 * session (a removed mdev's translations must stop, and the record slot must
 * free up for a restarted guest).
 */
void gsp_phys_guest_ram_vgpu_clear(struct nv_vgpu_device *vgpu)
{
	unsigned int i;

	if (!vgpu)
		return;
	for (i = 0; i < GSP_PHYS_GUEST_RAM_MDEVS; i++) {
		mutex_lock(&guest_ram_lock);
		if (guest_ram_mdevs[i].vgpu != vgpu) {
			mutex_unlock(&guest_ram_lock);
			continue;
		}
		mutex_unlock(&guest_ram_lock);
		gsp_phys_guest_ram_unpin_rec(&guest_ram_mdevs[i]);
	}
	mutex_lock(&guest_ram_lock);
	for (i = 0; i < GSP_PHYS_GUEST_RAM_MDEVS; i++) {
		if (guest_ram_mdevs[i].vgpu == vgpu) {
			gsp_phys_guest_ram_rec_close(&guest_ram_mdevs[i],
						     "vgsp: guest RAM released for mdev");
			guest_ram_mdevs[i].vgpu = NULL;
		}
	}
	mutex_unlock(&guest_ram_lock);
}

bool gsp_phys_guest_ram_active(void)
{
	bool active = false;
	unsigned int i;

	mutex_lock(&guest_ram_lock);
	if (guest_ram_legacy.file)
		active = true;
	for (i = 0; !active && i < GSP_PHYS_GUEST_RAM_MDEVS; i++)
		if (guest_ram_mdevs[i].file)
			active = true;
	mutex_unlock(&guest_ram_lock);
	return active;
}

/*
 * Highest GPA any registered guest-RAM range covers. Conservative global
 * bound (max across the legacy and every per-mdev record) for consumers that
 * only need to reject translations pointing past RAM - e.g. the sema push
 * read's PA ceiling (r1127: a stale VAS walk answered 0x23921d000 = 8.89 GB
 * for the beef setup push; with the 8/10 GB guest layout the answer is
 * inside the registered ranges and reads padding zeros, so no bound alone
 * fixes it - the repeated-zero invalidation does - but any answer ABOVE
 * this top can never read content). 0 when nothing is registered.
 */
u64 gsp_phys_guest_ram_top(void)
{
	u64 top = 0;
	unsigned int i, j;

	mutex_lock(&guest_ram_lock);
	for (i = 0; i < GSP_PHYS_GUEST_RAM_MDEVS + 1; i++) {
		const struct gsp_phys_guest_ram_rec *rec =
			(i == 0) ? &guest_ram_legacy : &guest_ram_mdevs[i - 1];

		if (!rec->file)
			continue;
		for (j = 0; j < rec->ranges_n; j++) {
			u64 end = rec->ranges[j].gpa_base +
				  rec->ranges[j].size;

			if (end > top)
				top = end;
		}
	}
	mutex_unlock(&guest_ram_lock);
	return top;
}

/*
 * Lock-safe one-line snapshot for the gsp-phys-state dump: active flag,
 * path, range count and every range (gpa/offset/size). With only the legacy
 * record configured (the one-mdev campaign) the output is byte-identical to
 * the pre-dual-guest format; a per-mdev record adds its mdev UUID so a
 * dual-guest operator can tell the records apart.
 */
static void gsp_phys_guest_ram_rec_state(char *buf, size_t len,
					 unsigned int *n,
					 const struct gsp_phys_guest_ram_rec *rec,
					 const char *label)
{
	unsigned int i;

	if (*n >= len)
		return;
	*n += scnprintf(buf + *n, len - *n, "%s path=%s ranges=%u",
			label, rec->path, rec->ranges_n);
	for (i = 0; i < rec->ranges_n && *n < len; i++)
		*n += scnprintf(buf + *n, len - *n,
				" gpa=0x%llx off=0x%llx size=0x%llx",
				rec->ranges[i].gpa_base,
				rec->ranges[i].file_offset,
				rec->ranges[i].size);
}

void gsp_phys_guest_ram_state(char *buf, size_t len)
{
	unsigned int i, n = 0;
	bool any_mdev = false;

	if (!buf || !len)
		return;
	buf[0] = '\0';

	mutex_lock(&guest_ram_lock);
	for (i = 0; i < GSP_PHYS_GUEST_RAM_MDEVS; i++)
		if (guest_ram_mdevs[i].file) {
			any_mdev = true;
			break;
		}

	if (!any_mdev) {
		/*
		 * Legacy-only (or nothing): keep the historical shape - the
		 * campaign's parser (if any) sees the same text as before.
		 */
		if (!guest_ram_legacy.file) {
			scnprintf(buf, len, "active=0");
			mutex_unlock(&guest_ram_lock);
			return;
		}
		n += scnprintf(buf + n, len - n, "active=1");
		gsp_phys_guest_ram_rec_state(buf, len, &n,
					     &guest_ram_legacy, "");
		mutex_unlock(&guest_ram_lock);
		return;
	}

	n += scnprintf(buf + n, len - n, "active=1");
	if (guest_ram_legacy.file)
		gsp_phys_guest_ram_rec_state(buf, len, &n, &guest_ram_legacy,
					     " legacy");
	for (i = 0; i < GSP_PHYS_GUEST_RAM_MDEVS && n < len; i++) {
		char label[64];

		if (!guest_ram_mdevs[i].file)
			continue;
		scnprintf(label, sizeof(label), " mdev=%s",
			  (guest_ram_mdevs[i].vgpu && guest_ram_mdevs[i].vgpu->mdev) ?
			  dev_name(&guest_ram_mdevs[i].vgpu->mdev->dev) : "?");
		gsp_phys_guest_ram_rec_state(buf, len, &n,
					     &guest_ram_mdevs[i], label);
	}
	mutex_unlock(&guest_ram_lock);
}

/*
 * P6 guest GPA->HPA translation for the guest-memory CE ladder.
 *
 * History: this helper originally resolved the GPA through the active mdev's
 * VFIO type-1 UNMANAGED domain (iommu_get_domain_for_dev() +
 * iommu_iova_to_phys()). That path is dead at runtime: the mdev is
 * registered with vfio_register_emulated_iommu_dev(), so its container keeps
 * the guest DMA mappings privately and the mdev device has no IOMMU domain -
 * iommu_get_domain_for_dev() returns NULL and every call fails -ENODEV
 * (observed live). The authoritative path is now the guest RAM backing file
 * configured through debugfs gsp-phys-guest-ram: when a range covers the
 * GPA, the page holding that file offset is pinned via read_cache_page() and
 * page_to_phys() yields the host PA. pfn_valid() still guards the result, so
 * an unmapped hole or an MMIO frame can never be handed to the engine as
 * guest RAM.
 *
 * Guards kept from the original path: the mdev walk
 * (nv_vgpu_driver.lock for the bounded list scan) gates every translation -
 * the engine path must only run with a live guest session; a vgpu given by
 * the caller must itself be open, and no open session at all returns
 * -ENODEV. The IOMMU-domain query remains as a documented fallback for a
 * setup whose mdev has a real domain (it is inert with the emulated-IOMMU
 * mdev used here).
 *
 * Per-mdev resolution (dual-guest goal 1.0): the caller names the owning
 * vgpu (a captured forwarding request, a held release, ...). The vgpu's own
 * record resolves the translation; the legacy record (configured by the
 * historical top-level debugfs write) still serves the FIRST open mdev so
 * single-guest scripts are unchanged. vgpu == NULL keeps the historical
 * resolution: the first open mdev.
 *
 * Locking: guest_ram_lock is held across the range walk and the
 * read_cache_page() so a concurrent configure/clear cannot change the file
 * or the ranges mid-translation; nv_vgpu_driver.lock is taken only for the
 * bounded list walk (the same pattern gsp_sema_service.c uses). The returned
 * mdev pointer is used immediately after the unlock, under the VFIO device's
 * own lifetime guarantees for an open fd. No guest or rm lock may be held by
 * the caller.
 */
/*
 * Fetch and pin a backing page from a guest-RAM file (usually tmpfs/shmem in
 * /dev/shm). tmpfs sets address_space_operations.read_folio == NULL, so
 * calling read_cache_page() on a sparse/untouched page index jumps to NULL
 * in filemap_read_folio(). Route shmem mappings through
 * shmem_read_mapping_page() and guard regular mappings on a_ops->read_folio.
 */
static struct page *gsp_phys_ram_get_page(struct file *f, pgoff_t idx)
{
	if (!f || !f->f_mapping)
		return ERR_PTR(-EINVAL);
	if (shmem_mapping(f->f_mapping))
		return shmem_read_mapping_page(f->f_mapping, idx);
	if (!f->f_mapping->a_ops || !f->f_mapping->a_ops->read_folio)
		return ERR_PTR(-EOPNOTSUPP);
	return read_cache_page(f->f_mapping, idx, NULL, NULL);
}

int gsp_phys_gpa_to_hpa_vgpu(struct nv_vgpu_device *vgpu, u64 gpa,
			     u64 *hpa_out)
{
	struct nv_vgpu_device *d;
	struct nv_vgpu_device *first = NULL;
	struct gsp_phys_guest_ram_rec *rec = NULL;
	struct iommu_domain *dom;
	phys_addr_t p;
	unsigned int i;
	bool vgpu_gone = false;

	if (!hpa_out)
		return -EINVAL;
	if (vgsp_is_host_client(vgpu))
		return vgsp_host_iova_to_hpa(gpa, hpa_out, NULL);

	mutex_lock(&nv_vgpu_driver.lock);
	list_for_each_entry(d, &nv_vgpu_driver.devices, list) {
		if (atomic_read(&d->vfio_dev_open_count) > 0) {
			first = d;
			break;
		}
	}
	if (vgpu && atomic_read(&vgpu->vfio_dev_open_count) <= 0)
		vgpu_gone = true;	/* named session is gone: never retarget */
	mutex_unlock(&nv_vgpu_driver.lock);
	if (vgpu_gone)
		return -ENODEV;
	if (!vgpu)
		vgpu = first;	/* historical resolution: first open mdev */
	if (!vgpu)
		return -ENODEV;

	mutex_lock(&guest_ram_lock);
	rec = gsp_phys_guest_ram_rec_find_locked(vgpu);
	if (!rec && vgpu == first)
		rec = &guest_ram_legacy;	/* legacy file: first/only mdev */
	if (rec && rec->file) {
		for (i = 0; i < rec->ranges_n; i++) {
			const struct gsp_phys_guest_ram_range *r =
				&rec->ranges[i];
			struct page *page;
			u64 file_off;

			if (gpa < r->gpa_base ||
			    gpa - r->gpa_base >= r->size)
				continue;

			file_off = r->file_offset + (gpa - r->gpa_base);
			page = gsp_phys_ram_get_page(rec->file,
						     file_off >> PAGE_SHIFT);
			mutex_unlock(&guest_ram_lock);
			if (IS_ERR(page))
				return -ENOENT;

			p = page_to_phys(page) +
			    (file_off & (PAGE_SIZE - 1));
			put_page(page);
			if (!pfn_valid(p >> PAGE_SHIFT))
				return -ERANGE;

			*hpa_out = (u64)p;
			return 0;
		}
	}
	/* Check per-vGPU vfio_pin_pages() cache before dropping guest_ram_lock. */
	if (rec && rec->vfio_xa_init) {
		struct page *cached = xa_load(&rec->vfio_pages, gpa >> PAGE_SHIFT);

		if (cached) {
			p = page_to_phys(cached) + (gpa & (PAGE_SIZE - 1));
			mutex_unlock(&guest_ram_lock);
			if (!pfn_valid(p >> PAGE_SHIFT))
				return -ERANGE;
			*hpa_out = (u64)p;
			return 0;
		}
	}
	mutex_unlock(&guest_ram_lock);

	/*
	 * Universal VFIO page-pinning fallback (Issue #6): works transparently
	 * with standard anonymous QEMU RAM on discrete GPUs with zero debugfs
	 * gsp-phys-guest-ram setup and supports up to GSP_PHYS_GUEST_RAM_MDEVS
	 * (16) concurrent VMs.
	 */
	if (!vgpu->is_gb10b && !in_atomic()) {
		struct page *page = NULL;
		u64 gpa_page = gpa & PAGE_MASK;
		int npin = -ENODEV;

		down_read(&vgpu->vfio_io_rwsem);
		if (!atomic_read(&vgpu->vfio_closing) &&
		    atomic_read(&vgpu->vfio_dev_open_count) > 0)
			npin = vfio_pin_pages(&vgpu->vfio_dev,
					      (dma_addr_t)gpa_page, 1,
					      IOMMU_READ | IOMMU_WRITE, &page);
		up_read(&vgpu->vfio_io_rwsem);

		if (npin == 1 && page) {
			bool keep = false;

			mutex_lock(&guest_ram_lock);
			rec = gsp_phys_guest_ram_rec_find_locked(vgpu);
			if (!rec)
				rec = gsp_phys_guest_ram_rec_alloc_locked(vgpu);
			if (rec) {
				if (!rec->vfio_xa_init) {
					xa_init(&rec->vfio_pages);
					rec->vfio_xa_init = true;
				}
				if (xa_cmpxchg(&rec->vfio_pages,
					       gpa_page >> PAGE_SHIFT,
					       NULL, page, GFP_KERNEL) == NULL)
					keep = true;
			}
			mutex_unlock(&guest_ram_lock);

			p = page_to_phys(page) + (gpa & (PAGE_SIZE - 1));
			if (!keep)
				vfio_unpin_pages(&vgpu->vfio_dev,
						 (dma_addr_t)gpa_page, 1);
			if (!pfn_valid(p >> PAGE_SHIFT))
				return -ERANGE;
			*hpa_out = (u64)p;
			return 0;
		}
	}

	/*
	 * Fallback: no RAM file range or VFIO pin matched. With the emulated-IOMMU mdev
	 * there is no domain, so this is inert; kept for a real-domain setup.
	 */
	dom = iommu_get_domain_for_dev(vgpu->vfio_dev.dev);
	if (!dom)
		return -ENODEV;

	p = iommu_iova_to_phys(dom, gpa);
	if (!p)
		return -ENOENT;
	if (!PAGE_ALIGNED(p) || !pfn_valid(p >> PAGE_SHIFT))
		return -ERANGE;

	*hpa_out = (u64)p;
	return 0;
}

int gsp_phys_gpa_to_hpa_pin_vgpu(struct nv_vgpu_device *vgpu, u64 gpa,
				 u64 *hpa_out, struct page **page_out)
{
	struct nv_vgpu_device *d;
	struct nv_vgpu_device *first = NULL;
	struct gsp_phys_guest_ram_rec *rec = NULL;
	struct iommu_domain *dom;
	struct page *pg;
	phys_addr_t p;
	unsigned int i;
	bool vgpu_gone = false;

	if (!vgpu || !hpa_out || !page_out)
		return -EINVAL;
	if (vgsp_is_host_client(vgpu))
		return vgsp_host_iova_to_hpa(gpa, hpa_out, page_out);

	mutex_lock(&nv_vgpu_driver.lock);
	list_for_each_entry(d, &nv_vgpu_driver.devices, list) {
		if (atomic_read(&d->vfio_dev_open_count) > 0) {
			first = d;
			break;
		}
	}
	if (atomic_read(&vgpu->vfio_dev_open_count) <= 0)
		vgpu_gone = true;
	mutex_unlock(&nv_vgpu_driver.lock);
	if (vgpu_gone)
		return -ENODEV;

	mutex_lock(&guest_ram_lock);
	rec = gsp_phys_guest_ram_rec_find_locked(vgpu);
	if (!rec && vgpu == first)
		rec = &guest_ram_legacy;
	if (rec && rec->file) {
		for (i = 0; i < rec->ranges_n; i++) {
			const struct gsp_phys_guest_ram_range *r =
				&rec->ranges[i];
			struct page *page;
			u64 file_off;

			if (gpa < r->gpa_base ||
			    gpa - r->gpa_base >= r->size)
				continue;

			file_off = r->file_offset + (gpa - r->gpa_base);
			page = gsp_phys_ram_get_page(rec->file,
						     file_off >> PAGE_SHIFT);
			mutex_unlock(&guest_ram_lock);
			if (IS_ERR(page))
				return -ENOENT;

			p = page_to_phys(page) +
			    (file_off & (PAGE_SIZE - 1));
			if (!pfn_valid(p >> PAGE_SHIFT)) {
				put_page(page);
				return -ERANGE;
			}

			/* Refcount stays held until caller unpins post-TLB inval. */
			*hpa_out = (u64)p;
			*page_out = page;
			return 0;
		}
	}
	mutex_unlock(&guest_ram_lock);

	dom = iommu_get_domain_for_dev(vgpu->vfio_dev.dev);
	if (!dom)
		return -ENODEV;

	p = iommu_iova_to_phys(dom, gpa);
	if (!p)
		return -ENOENT;
	if (!PAGE_ALIGNED(p) || !pfn_valid(p >> PAGE_SHIFT))
		return -ERANGE;

	pg = pfn_to_page(p >> PAGE_SHIFT);
	get_page(pg);
	*hpa_out = (u64)p;
	*page_out = pg;
	return 0;
}

/*
 * Resolve a GPA against this vgpu's guest-RAM record (falling back to the
 * legacy record only when this vgpu has no per-mdev record) while taking ONLY
 * guest_ram_lock. Bumps the file refcount via get_file() before dropping
 * guest_ram_lock so callers can run read_cache_page() lock-free without
 * touching nv_vgpu_driver.lock, mmap_lock, or vfio_dma_rw().
 */
static int gsp_phys_guest_ram_lookup_direct(struct nv_vgpu_device *vgpu,
					    u64 gpa, struct file **file_out,
					    u64 *file_off_out, u64 *avail_out)
{
	struct gsp_phys_guest_ram_rec *rec;
	unsigned int i;

	if (!vgpu || vgsp_is_host_client(vgpu) ||
	    atomic_read(&vgpu->vfio_dev_open_count) <= 0)
		return -ENODEV;

	mutex_lock(&guest_ram_lock);
	rec = gsp_phys_guest_ram_rec_find_locked(vgpu);
	if ((!rec || !rec->file) && guest_ram_legacy.file)
		rec = &guest_ram_legacy;
	if (rec && rec->file) {
		for (i = 0; i < rec->ranges_n; i++) {
			const struct gsp_phys_guest_ram_range *r =
				&rec->ranges[i];

			if (gpa < r->gpa_base || gpa - r->gpa_base >= r->size)
				continue;

			*file_out = get_file(rec->file);
			*file_off_out = r->file_offset + (gpa - r->gpa_base);
			if (avail_out)
				*avail_out = r->size - (gpa - r->gpa_base);
			mutex_unlock(&guest_ram_lock);
			return 0;
		}
	}
	mutex_unlock(&guest_ram_lock);
	return -ENOENT;
}

bool gsp_phys_guest_ram_active_vgpu(struct nv_vgpu_device *vgpu)
{
	struct gsp_phys_guest_ram_rec *rec;
	bool active;

	if (!vgpu || vgsp_is_host_client(vgpu) ||
	    atomic_read(&vgpu->vfio_dev_open_count) <= 0)
		return false;

	mutex_lock(&guest_ram_lock);
	rec = gsp_phys_guest_ram_rec_find_locked(vgpu);
	if ((!rec || !rec->file) && guest_ram_legacy.file)
		rec = &guest_ram_legacy;
	active = (rec && rec->file && rec->ranges_n > 0);
	mutex_unlock(&guest_ram_lock);
	return active;
}

int gsp_phys_gpa_pin_vgpu_direct(struct nv_vgpu_device *vgpu, u64 gpa,
				 u64 *hpa_out, struct page **page_out)
{
	struct file *f = NULL;
	struct page *page;
	u64 file_off = 0;
	phys_addr_t p;
	int ret;

	if (!vgpu || !hpa_out || !page_out)
		return -EINVAL;
	if (vgsp_is_host_client(vgpu))
		return vgsp_host_iova_to_hpa(gpa, hpa_out, page_out);

	ret = gsp_phys_guest_ram_lookup_direct(vgpu, gpa, &f, &file_off, NULL);
	if (ret)
		return ret;

	page = gsp_phys_ram_get_page(f, file_off >> PAGE_SHIFT);
	fput(f);
	if (IS_ERR(page))
		return -ENOENT;

	p = page_to_phys(page) + (file_off & (PAGE_SIZE - 1));
	if (!pfn_valid(p >> PAGE_SHIFT)) {
		put_page(page);
		return -ERANGE;
	}

	*hpa_out = (u64)p;
	*page_out = page;
	return 0;
}

int gsp_phys_gpa_read_vgpu_direct(struct nv_vgpu_device *vgpu, u64 gpa,
				  void *buf, size_t len)
{
	size_t done = 0;

	if (!len)
		return 0;
	if (!vgpu || !buf)
		return -EINVAL;
	if (gpa + len < gpa)
		return -ERANGE;

	while (done < len) {
		struct file *f = NULL;
		u64 file_off = 0, avail = 0;
		size_t run_rem;
		int ret;

		ret = gsp_phys_guest_ram_lookup_direct(vgpu, gpa + done,
						       &f, &file_off, &avail);
		if (ret)
			return ret;

		run_rem = min_t(size_t, len - done,
				(size_t)min_t(u64, avail, (u64)(len - done)));
		if (!shmem_mapping(f->f_mapping) && run_rem > PAGE_SIZE) {
			loff_t pos = (loff_t)file_off;

			while (run_rem > 0) {
				ssize_t n = kernel_read(f, (u8 *)buf + done,
							run_rem, &pos);

				if (n <= 0) {
					fput(f);
					return n < 0 ? (int)n : -EIO;
				}
				done += (size_t)n;
				run_rem -= (size_t)n;
			}
			fput(f);
			continue;
		}
		while (run_rem > 0) {
			size_t pgoff = (size_t)(file_off & (PAGE_SIZE - 1));
			size_t chunk = min_t(size_t, run_rem, PAGE_SIZE - pgoff);
			struct page *page;
			void *kaddr;

			page = gsp_phys_ram_get_page(f, file_off >> PAGE_SHIFT);
			if (IS_ERR(page)) {
				fput(f);
				return -ENOENT;
			}
			kaddr = kmap_local_page(page);
			memcpy((u8 *)buf + done, (u8 *)kaddr + pgoff, chunk);
			kunmap_local(kaddr);
			put_page(page);

			file_off += chunk;
			done += chunk;
			run_rem -= chunk;
		}
		fput(f);
	}
	return 0;
}

int gsp_phys_gpa_write_vgpu_direct(struct nv_vgpu_device *vgpu, u64 gpa,
				   const void *buf, size_t len)
{
	size_t done = 0;

	if (!len)
		return 0;
	if (!vgpu || !buf)
		return -EINVAL;
	if (gpa + len < gpa)
		return -ERANGE;

	while (done < len) {
		struct file *f = NULL;
		u64 file_off = 0, avail = 0;
		size_t run_rem;
		int ret;

		ret = gsp_phys_guest_ram_lookup_direct(vgpu, gpa + done,
						       &f, &file_off, &avail);
		if (ret)
			return ret;

		run_rem = min_t(size_t, len - done,
				(size_t)min_t(u64, avail, (u64)(len - done)));
		while (run_rem > 0) {
			size_t pgoff = (size_t)(file_off & (PAGE_SIZE - 1));
			size_t chunk = min_t(size_t, run_rem, PAGE_SIZE - pgoff);
			struct page *page;
			void *kaddr;

			page = gsp_phys_ram_get_page(f, file_off >> PAGE_SHIFT);
			if (IS_ERR(page)) {
				fput(f);
				return -ENOENT;
			}
			kaddr = kmap_local_page(page);
			memcpy((u8 *)kaddr + pgoff, (const u8 *)buf + done,
			       chunk);
			kunmap_local(kaddr);
			set_page_dirty(page);
			put_page(page);

			file_off += chunk;
			done += chunk;
			run_rem -= chunk;
		}
		fput(f);
	}
	return 0;
}

/*
 * Historical entry point: resolve through the first open mdev (and that
 * mdev's own record, else the legacy record). Used by the single-guest
 * boot-ladder guest-GPA pin (test-only; see gsp_phys_guest_gpa_write) and
 * kept as the compatibility wrapper for callers without a request context.
 */
int gsp_phys_gpa_to_hpa(u64 gpa, u64 *hpa_out)
{
	return gsp_phys_gpa_to_hpa_vgpu(NULL, gpa, hpa_out);
}

/*
 * Is the claimed physical device's DMA domain an identity mapping? The P6a
 * engine path programs raw host PAs into the channel page tables, which is
 * only correct when the physical device's own DMA addresses are host PAs
 * (the Intel IDENTMAP_GFX default-domain quirk on this host). Any other
 * domain type (or no claim/domain at all) must refuse the copy. Read-only:
 * one IOMMU lookup, no lock and no device access.
 */
/*
 * When no IOMMU domain is attached to @pdev (e.g. host booted with iommu=off
 * or a nested-virtualisation KVM VM without a vIOMMU), verify empirically with
 * a single-page DMA mapping that dma_addr_t == phys_addr_t and no dma_range_map
 * offset exists. Never overrides an active translated IOMMU domain.
 */
static void gsp_phys_probe_direct_identity_dma(struct pci_dev *pdev)
{
	struct page *pg;
	dma_addr_t dma;
	phys_addr_t pa;

	phys.direct_identity_dma = false;
	WRITE_ONCE(phys.dma_domain_identity_cached, -2);
	if (!pdev)
		return;
	if (iommu_get_domain_for_dev(&pdev->dev))
		return;
	if (pdev->dev.dma_range_map)
		return;
	pg = alloc_page(GFP_KERNEL);
	if (!pg)
		return;
	pa = page_to_phys(pg);
	dma = dma_map_page(&pdev->dev, pg, 0, PAGE_SIZE, DMA_BIDIRECTIONAL);
	if (!dma_mapping_error(&pdev->dev, dma)) {
		if ((u64)dma == (u64)pa) {
			phys.direct_identity_dma = true;
			pr_info("vgsp: no IOMMU domain on %s; verified 1:1 direct identity DMA (pa=0x%llx)\n",
				pci_name(pdev), (u64)pa);
		} else {
			pr_info("vgsp: no IOMMU domain on %s; non-identity DMA (pa=0x%llx dma=0x%llx)\n",
				pci_name(pdev), (u64)pa, (u64)dma);
		}
		dma_unmap_page(&pdev->dev, dma, PAGE_SIZE, DMA_BIDIRECTIONAL);
	}
	__free_page(pg);
}

int gsp_phys_dma_domain_identity(void)
{
	struct iommu_domain *dom;
	struct pci_dev *pdev = READ_ONCE(phys.pdev);
	int cached, res;

	if (!pdev)
		return -1;
	cached = READ_ONCE(phys.dma_domain_identity_cached);
	if (cached != -2)
		return cached;
	dom = iommu_get_domain_for_dev(&pdev->dev);
	if (!dom)
		res = phys.direct_identity_dma ? 1 : -1;
	else
		res = dom->type == IOMMU_DOMAIN_IDENTITY ? 1 : 0;
	WRITE_ONCE(phys.dma_domain_identity_cached, res);
	return res;
}

/*
 * Defense in depth for the GPU side of the D0 hold. The distribution
 * driver's udev rule writes power/control="auto" for the GPU on the bind
 * event, which re-allows GPU runtime PM underneath us mid-claim and can
 * defeat the GPU-side pm_runtime_forbid(). Take an extra usage reference
 * with pm_runtime_get_noresume(): it bumps usage_count without resuming
 * the device and without changing runtime_auto, so it cannot leave an
 * `allow` mismatch behind and does not fight the udev policy. The
 * root-port lock remains the load-bearing guarantee; this hold merely
 * keeps the GPU itself from autosuspending while we own it.
 */
static void gsp_phys_runtime_ref_hold(struct pci_dev *pdev)
{
	pm_runtime_get_noresume(&pdev->dev);
	phys.runtime_ref_held = true;
	pr_debug("vgsp: runtime-PM reference held on %s\n", pci_name(pdev));
}

static void gsp_phys_runtime_ref_drop(struct pci_dev *pdev)
{
	if (!phys.runtime_ref_held)
		return;

	pm_runtime_put(&pdev->dev);
	phys.runtime_ref_held = false;
	pr_debug("vgsp: runtime-PM reference dropped on %s\n",
		 pci_name(pdev));
}

static void gsp_phys_fw_unload(void)
{
	if (!phys.fw)
		return;

	release_firmware(phys.fw);
	phys.fw = NULL;
	phys.fw_loaded = false;
	phys.fw_crc32 = 0;
	phys.fw_image_offset = 0;
	phys.fw_image_size = 0;
	phys.fw_sig_offset = 0;
	phys.fw_sig_size = 0;
}

static const char *gsp_phys_fw_section_name(const struct firmware *fw,
					    const Elf64_Shdr *shdr)
{
	const Elf64_Ehdr *eh = (const Elf64_Ehdr *)fw->data;
	const Elf64_Shdr *shstr;
	const char *base;

	if (eh->e_shstrndx >= eh->e_shnum)
		return "?";
	shstr = (const Elf64_Shdr *)(fw->data + eh->e_shoff +
				     (u64)eh->e_shstrndx * eh->e_shentsize);
	if (shstr->sh_offset + shstr->sh_size > fw->size ||
	    shdr->sh_name >= shstr->sh_size)
		return "?";
	base = (const char *)fw->data + shstr->sh_offset;
	return base + shdr->sh_name;
}

/*
 * Rung 2: fetch and validate the real GSP firmware image while the device
 * is owned. No GPU state is touched here - the image is held for the boot
 * rung. The image is the ELF the distribution driver would load
 * (nvidia/<version>/gsp_tu10x.bin).
 */
enum vgsp_gpu_arch gsp_phys_gpu_arch(void)
{
	if (!phys.claimed && vgsp_nova_core_is_bound())
		return vgsp_nova_core_arch();
	return phys.arch;
}

static struct pci_dev *gsp_phys_find_gpu(void)
{
	static const u16 supported_devs[] = {
		GSP_PHYS_DEVICE,
		GSP_PHYS_DEVICE_GA102,
		VGSP_PCI_DEVICE_GA102_RTX3090TI,
		VGSP_PCI_DEVICE_GA102_RTX3080TI,
		VGSP_PCI_DEVICE_GA102_RTX3080_12G,
		VGSP_PCI_DEVICE_GA102_RTX3080,
		VGSP_PCI_DEVICE_GA102_RTX3080_LHR,
		VGSP_PCI_DEVICE_GA102_RTXA6000,
		VGSP_PCI_DEVICE_GA102_RTXA5000,
		GSP_PHYS_DEVICE_GA104,
		VGSP_PCI_DEVICE_GA104_RTX3070TI,
		VGSP_PCI_DEVICE_GA104_RTX3070,
		VGSP_PCI_DEVICE_GA104_RTX3070_LHR,
		GSP_PHYS_DEVICE_AD102,
		VGSP_PCI_DEVICE_AD102_RTX4090D,
		VGSP_PCI_DEVICE_AD102_RTX6000ADA,
		VGSP_PCI_DEVICE_AD102_L40,
		VGSP_PCI_DEVICE_AD102_L40S,
		VGSP_PCI_DEVICE_AD103_RTX4080S,
		VGSP_PCI_DEVICE_AD103_RTX4080,
		VGSP_PCI_DEVICE_AD103_RTX4070TIS,
		VGSP_PCI_DEVICE_AD104_RTX4070TI,
		VGSP_PCI_DEVICE_AD104_RTX4070S,
		VGSP_PCI_DEVICE_AD104_RTX4070,
		VGSP_PCI_DEVICE_AD104_RTX4000SFF,
		VGSP_PCI_DEVICE_AD104_RTX4500ADA,
		VGSP_PCI_DEVICE_AD104_RTX4000ADA,
		VGSP_PCI_DEVICE_AD104_L4,
		VGSP_PCI_DEVICE_AD106_RTX4060TI,
		VGSP_PCI_DEVICE_AD106_RTX4060TI16,
		VGSP_PCI_DEVICE_AD106_RTX4060,
		VGSP_PCI_DEVICE_AD106_RTX4070M,
		VGSP_PCI_DEVICE_AD106_RTX3000M,
		VGSP_PCI_DEVICE_AD106_RTX4070M2,
		VGSP_PCI_DEVICE_AD107_RTX4060,
		VGSP_PCI_DEVICE_AD107_RTX4060M,
		VGSP_PCI_DEVICE_AD107_RTX4050M,
		VGSP_PCI_DEVICE_AD107_RTX2000ADA,
		VGSP_PCI_DEVICE_AD107_RTX4060M2,
		VGSP_PCI_DEVICE_AD107_RTX4050M2,
		GSP_PHYS_DEVICE_GB10B,
		GSP_PHYS_DEVICE_GB202,
		VGSP_PCI_DEVICE_GB202_RTX5090D,
		VGSP_PCI_DEVICE_GB202_PRO6000W,
		VGSP_PCI_DEVICE_GB202_PRO6000MQ,
		VGSP_PCI_DEVICE_GB202_PRO5000,
		VGSP_PCI_DEVICE_GB202_PRO6000S,
		VGSP_PCI_DEVICE_GB203_RTX5070TI,
	};
	const char *bdf = gsp_phys_bdf_filter();
	struct pci_dev *pdev = NULL;
	unsigned int i;

	if (bdf) {
		while ((pdev = pci_get_device(GSP_PHYS_VENDOR, PCI_ANY_ID, pdev)) != NULL) {
			if (strcmp(pci_name(pdev), bdf) == 0) {
				for (i = 0; i < ARRAY_SIZE(supported_devs); i++) {
					if (pdev->device == supported_devs[i])
						return pdev;
				}
				pr_err("vgsp: gsp_phys_bdf=%s matches unsupported PCI ID %04x:%04x\n",
				       bdf, pdev->vendor, pdev->device);
				pci_dev_put(pdev);
				return NULL;
			}
		}
		pr_err("vgsp: gsp_phys_bdf=%s not found among NVIDIA PCI devices\n", bdf);
		return NULL;
	}

	for (i = 0; i < ARRAY_SIZE(supported_devs); i++) {
		pdev = pci_get_device(GSP_PHYS_VENDOR, supported_devs[i], NULL);
		if (pdev)
			return pdev;
	}
	return NULL;
}

/* @ovr: a copy of gsp_phys_fw taken by gsp_phys_fw_load(), may be empty. */
static const char *gsp_phys_effective_fw_name(const char *ovr)
{
	if (ovr[0])
		return ovr;
	switch (phys.arch) {
	case VGSP_ARCH_GA102:
		return GSP_PHYS_FW_DEFAULT_GA102;
	case VGSP_ARCH_AD102:
		return GSP_PHYS_FW_DEFAULT_AD102;
	case VGSP_ARCH_GB10B:
		return GSP_PHYS_FW_DEFAULT_GB10B;
	case VGSP_ARCH_GB202:
		return GSP_PHYS_FW_DEFAULT_GB202;
	default:
		return GSP_PHYS_FW_DEFAULT;
	}
}

/* The image tried when the per-GPU default is missing, or NULL. */
static const char *gsp_phys_fw_fallback_name(void)
{
	switch (phys.arch) {
	case VGSP_ARCH_GA102:
		return GSP_PHYS_FW_FALLBACK_GA102;
	case VGSP_ARCH_AD102:
		return GSP_PHYS_FW_FALLBACK_AD102;
	case VGSP_ARCH_GB202:
		return GSP_PHYS_FW_FALLBACK_GB202;
	default:
		return NULL;
	}
}

static const char *gsp_phys_effective_sig_section(void)
{
	switch (phys.arch) {
	case VGSP_ARCH_GA102:
		return GSP_PHYS_FW_SIGNATURE_SECTION_GA102;
	case VGSP_ARCH_AD102:
		return GSP_PHYS_FW_SIGNATURE_SECTION_AD102;
	case VGSP_ARCH_GB10B:
		return GSP_PHYS_FW_SIGNATURE_SECTION_GB10B;
	case VGSP_ARCH_GB202:
		return GSP_PHYS_FW_SIGNATURE_SECTION_GB202;
	default:
		return GSP_PHYS_FW_SIGNATURE_SECTION;
	}
}

bool gsp_phys_fw_overridden(void)
{
	return READ_ONCE(gsp_phys_fw_loaded_override);
}

/* @ovr: the copy of gsp_phys_fw that gsp_phys_fw_load() took. */
static int gsp_phys_fw_load_name(const char *ovr)
{
	const char *sig_sec = gsp_phys_effective_sig_section();
	const char *fw_name;
	const Elf64_Ehdr *eh;
	int ret;

	fw_name = gsp_phys_effective_fw_name(ovr);
	/* Naming the default or its fallback is not an override. */
	WRITE_ONCE(gsp_phys_fw_loaded_override,
		   ovr[0] && strcmp(ovr, gsp_phys_effective_fw_name("")) &&
		   (!gsp_phys_fw_fallback_name() ||
		    strcmp(ovr, gsp_phys_fw_fallback_name())));
	ret = request_firmware(&phys.fw, fw_name,
			       phys.pdev ? &phys.pdev->dev : NULL);
	if (ret && !ovr[0]) {
		const char *fb = gsp_phys_fw_fallback_name();

		if (fb) {
			pr_info("vgsp-fw: %s unavailable (%d); trying fallback %s\n",
				fw_name, ret, fb);
			fw_name = fb;
			ret = request_firmware(&phys.fw, fw_name,
					       phys.pdev ? &phys.pdev->dev : NULL);
		}
	}
	if (ret) {
		pr_err("vgsp-fw: request_firmware(%s) failed: %d\n",
		       fw_name, ret);
		return ret;
	}

	eh = (const Elf64_Ehdr *)phys.fw->data;
	if (phys.fw->size < sizeof(*eh) ||
	    memcmp(eh->e_ident, ELFMAG, SELFMAG)) {
		pr_err("vgsp-fw: %s is not an ELF image (%zu bytes)\n",
		       fw_name, phys.fw->size);
		goto err;
	}
	if (eh->e_ident[EI_CLASS] != ELFCLASS64 ||
	    eh->e_machine != EM_RISCV) {
		pr_err("vgsp-fw: unexpected ELF (class=%u machine=%u)\n",
		       eh->e_ident[EI_CLASS], eh->e_machine);
		goto err;
	}

	phys.fw_crc32 = crc32_le(0, phys.fw->data, phys.fw->size);
	phys.fw_loaded = true;

	pr_info("vgsp-fw: loaded %s: %zu bytes, ELF64 RISC-V, entry=0x%llx shnum=%u crc32=0x%08x\n",
		fw_name, phys.fw->size, (u64)eh->e_entry,
		eh->e_shnum, phys.fw_crc32);

	if (eh->e_shoff && eh->e_shnum &&
	    eh->e_shentsize == sizeof(Elf64_Shdr) &&
	    eh->e_shoff + (u64)eh->e_shnum * eh->e_shentsize <= phys.fw->size) {
		unsigned int i;

		for (i = 0; i < eh->e_shnum; i++) {
			const Elf64_Shdr *sh = (const Elf64_Shdr *)
				(phys.fw->data + eh->e_shoff +
				 (u64)i * eh->e_shentsize);
			const char *name;

			if (sh->sh_offset > phys.fw->size ||
			    sh->sh_size > phys.fw->size - sh->sh_offset)
				continue;
			name = gsp_phys_fw_section_name(phys.fw, sh);
			if (!strcmp(name, ".fwimage")) {
				phys.fw_image_offset = sh->sh_offset;
				phys.fw_image_size = sh->sh_size;
			}
			if (!strcmp(name, sig_sec)) {
				phys.fw_sig_offset = sh->sh_offset;
				phys.fw_sig_size = sh->sh_size;
			}
			pr_info("vgsp-fw:   [%02u] %-24s type=%u addr=0x%llx off=0x%llx size=0x%llx\n", i, name,
				sh->sh_type, (u64)sh->sh_addr,
				(u64)sh->sh_offset, (u64)sh->sh_size);
		}

		if (phys.fw_image_size)
			pr_info("vgsp-fw: GSP-RM image section .fwimage off=0x%llx size=0x%llx (boot-layout input)\n",
				phys.fw_image_offset, phys.fw_image_size);
		if (phys.fw_sig_size)
			pr_info("vgsp-fw: boot signature section %s off=0x%llx size=0x%llx (boot input)\n",
				sig_sec,
				phys.fw_sig_offset, phys.fw_sig_size);
	}

	return 0;

err:
	gsp_phys_fw_unload();
	return -EINVAL;
}

/*
 * gsp_phys_fw is writable through sysfs: take one copy under the parameter
 * lock and use it for the name, the fallback decision and the recorded
 * override, so they agree and the name stays valid while it is used.
 */
static int gsp_phys_fw_load(void)
{
	char *ovr;
	int ret;

	kernel_param_lock(THIS_MODULE);
	ovr = kstrdup(gsp_phys_fw_name ? gsp_phys_fw_name : "", GFP_KERNEL);
	kernel_param_unlock(THIS_MODULE);
	if (!ovr)
		return -ENOMEM;
	ret = gsp_phys_fw_load_name(ovr);
	kfree(ovr);
	return ret;
}

/*
 * Discrete GPU sysmembar flush target page: the GPU issues a PCIe read to this
 * address on every sysmembar flush. After a previous driver unloads (or on cold
 * boot), the register can hold 0 or a freed IOVA, causing continuous DMAR read
 * faults on translated IOMMU domains (e.g. Linux 7.5 Intel VT-d DMA-FQ).
 * Allocate a dedicated coherent page at claim, program the arch register before
 * FWSEC/GSP boot, and zero it before freeing the page at release:
 *   - Turing (TU10x): 40-bit NV_PFB_NISO_FLUSH_SYSMEM_ADDR (0x100c10, >> 8)
 *   - Ampere/Ada (GA10x/AD10x): 47-bit 0x100c10 (>> 8) + _HI 0x100c40 (>> 40)
 *   - Blackwell (GB202): 52-bit NV_PFB_FBHUB0_PCIE_FLUSH_SYSMEM_ADDR_LO/HI
 *     (0x8a1d58/0x8a1d5c, raw 256-byte-aligned address)
 */
#define GSP_PHYS_NISO_FLUSH_SYSMEM_ADDR		0x00100c10u
#define GSP_PHYS_NISO_FLUSH_SYSMEM_ADDR_HI	0x00100c40u
#define GSP_PHYS_FBHUB0_FLUSH_SYSMEM_ADDR_LO	0x008a1d58u
#define GSP_PHYS_FBHUB0_FLUSH_SYSMEM_ADDR_HI	0x008a1d5cu

static u64 gsp_phys_sysmem_flush_read(void)
{
	if (phys.arch == VGSP_ARCH_GB202)
		return (u64)(readl(phys.bar0 + GSP_PHYS_FBHUB0_FLUSH_SYSMEM_ADDR_LO) &
			     0xffffff00u) |
		       ((u64)(readl(phys.bar0 + GSP_PHYS_FBHUB0_FLUSH_SYSMEM_ADDR_HI) &
			      0x000fffffu) << 32);
	if (vgsp_arch_is_ga10x_or_ada(phys.arch))
		return ((u64)readl(phys.bar0 + GSP_PHYS_NISO_FLUSH_SYSMEM_ADDR) << 8) |
		       ((u64)(readl(phys.bar0 + GSP_PHYS_NISO_FLUSH_SYSMEM_ADDR_HI) &
			      0x00ffffffu) << 40);
	return (u64)readl(phys.bar0 + GSP_PHYS_NISO_FLUSH_SYSMEM_ADDR) << 8;
}

static void gsp_phys_sysmem_flush_program(dma_addr_t dma)
{
	if (phys.arch == VGSP_ARCH_GB202) {
		writel(upper_32_bits((u64)dma) & 0x000fffffu,
		       phys.bar0 + GSP_PHYS_FBHUB0_FLUSH_SYSMEM_ADDR_HI);
		writel(lower_32_bits((u64)dma) & 0xffffff00u,
		       phys.bar0 + GSP_PHYS_FBHUB0_FLUSH_SYSMEM_ADDR_LO);
		(void)readl(phys.bar0 + GSP_PHYS_FBHUB0_FLUSH_SYSMEM_ADDR_LO);
		return;
	}
	if (vgsp_arch_is_ga10x_or_ada(phys.arch))
		writel((u32)((u64)dma >> 40),
		       phys.bar0 + GSP_PHYS_NISO_FLUSH_SYSMEM_ADDR_HI);
	writel((u32)((u64)dma >> 8),
	       phys.bar0 + GSP_PHYS_NISO_FLUSH_SYSMEM_ADDR);
	(void)readl(phys.bar0 + GSP_PHYS_NISO_FLUSH_SYSMEM_ADDR);
}

static int gsp_phys_sysmem_flush_init(struct pci_dev *pdev)
{
	unsigned int max_bits;
	u64 old;

	if (phys.arch == VGSP_ARCH_GB202)
		max_bits = 52;
	else if (vgsp_arch_is_ga10x_or_ada(phys.arch))
		max_bits = 47;
	else
		max_bits = 40;

	phys.flush_va = dma_alloc_coherent(&pdev->dev, PAGE_SIZE,
					   &phys.flush_dma,
					   GFP_KERNEL | GFP_DMA32);
	if (phys.flush_va &&
	    (!IS_ALIGNED((u64)phys.flush_dma, 256) ||
	     ((u64)phys.flush_dma >> max_bits))) {
		dma_free_coherent(&pdev->dev, PAGE_SIZE,
				  phys.flush_va, phys.flush_dma);
		phys.flush_va = NULL;
		phys.flush_dma = 0;
		if (!dma_set_coherent_mask(&pdev->dev,
					   DMA_BIT_MASK(max_bits))) {
			phys.flush_va = dma_alloc_coherent(&pdev->dev,
							   PAGE_SIZE,
							   &phys.flush_dma,
							   GFP_KERNEL);
			if (dma_set_coherent_mask(&pdev->dev, DMA_BIT_MASK(64)))
				pr_warn("vgsp: failed to restore 64-bit coherent DMA mask\n");
		}
	}
	if (!phys.flush_va)
		return -ENOMEM;
	if (!IS_ALIGNED((u64)phys.flush_dma, 256) ||
	    ((u64)phys.flush_dma >> max_bits)) {
		dma_free_coherent(&pdev->dev, PAGE_SIZE,
				  phys.flush_va, phys.flush_dma);
		phys.flush_va = NULL;
		phys.flush_dma = 0;
		return -ERANGE;
	}
	old = gsp_phys_sysmem_flush_read();
	pr_info("vgsp: %s sysmem flush page 0x%llx (was 0x%llx)\n",
		vgsp_arch_name(phys.arch), (u64)phys.flush_dma, old);
	gsp_phys_sysmem_flush_program(phys.flush_dma);
	return 0;
}

static void gsp_phys_sysmem_flush_fini(struct pci_dev *pdev)
{
	if (!phys.flush_va)
		return;
	if (phys.bar0)
		gsp_phys_sysmem_flush_program(0);
	dma_free_coherent(&pdev->dev, PAGE_SIZE, phys.flush_va, phys.flush_dma);
	phys.flush_va = NULL;
	phys.flush_dma = 0;
}

static void gsp_phys_unmap(struct pci_dev *pdev)
{
	gsp_phys_sysmem_flush_fini(pdev);
	phys.direct_identity_dma = false;
	WRITE_ONCE(phys.dma_domain_identity_cached, -2);
	if (phys.bar3) {
		pci_iounmap(pdev, phys.bar3);
		phys.bar3 = NULL;
	}
	if (phys.bar1) {
		pci_iounmap(pdev, phys.bar1);
		phys.bar1 = NULL;
	}
	if (phys.bar0) {
		pci_iounmap(pdev, phys.bar0);
		phys.bar0 = NULL;
	}
	if (phys.regions) {
		if (vgsp_exp_host_video_enabled())
			pci_release_region(pdev, 0);
		else
			pci_release_regions(pdev);
		phys.regions = false;
	}
	if (phys.enabled) {
		pci_disable_device(pdev);
		phys.enabled = false;
	}
}

/*
 * Rung 3 stage 3a: read-only falcon state probe. Logs the boot-relevant
 * register state before any boot attempt: both falcons' run/halt bits, the
 * RISC-V active bit, WPR2 up/down and the security-falcon mailboxes (the
 * booter reports its result there).
 */
static void gsp_phys_dump_falcon(void)
{
	u32 gsp_cpuctl = readl(phys.bar0 + GSP_PHYS_GSP_CPUCTL);
	u32 sec2_cpuctl = readl(phys.bar0 + GSP_PHYS_SEC2_CPUCTL);
	u32 riscv = readl(phys.bar0 + GSP_PHYS_RISCV_STATUS);
	u32 wpr2_lo = readl(phys.bar0 + GSP_PHYS_WPR2_ADDR_LO);
	u32 wpr2_hi = readl(phys.bar0 + GSP_PHYS_WPR2_ADDR_HI);

	pr_info("vgsp: GSP falcon CPUCTL=0x%08x [%s%s]\n", gsp_cpuctl,
		gsp_cpuctl & GSP_PHYS_CPUCTL_STARTCPU ? "started " : "",
		gsp_cpuctl & GSP_PHYS_CPUCTL_HALTED ? "halted" : "running");
	pr_info("vgsp: SEC2 falcon CPUCTL=0x%08x [%s%s] MAILBOX0=0x%08x MAILBOX1=0x%08x\n", sec2_cpuctl,
		sec2_cpuctl & GSP_PHYS_CPUCTL_STARTCPU ? "started " : "",
		sec2_cpuctl & GSP_PHYS_CPUCTL_HALTED ? "halted" : "running",
		readl(phys.bar0 + GSP_PHYS_SEC2_MAILBOX0),
		readl(phys.bar0 + GSP_PHYS_SEC2_MAILBOX1));
	pr_info("vgsp: RISCV_STATUS=0x%08x [%sactive] WPR2_LO=0x%08x WPR2_HI=0x%08x [%s]\n", riscv,
		riscv & GSP_PHYS_RISCV_ACTIVE ? "" : "not ",
		wpr2_lo, wpr2_hi, wpr2_hi ? "up" : "down");
}

static int gsp_phys_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	u32 boot0, boot1;
	u16 pci_cmd = 0;
	int ret;

	/*
	 * Multi-GPU guard: refuse any GPU that does not match gsp_phys_bdf=
	 * (or the exact target GPU we selected in gsp_phys_gpu_claim()), and
	 * never allow a second GPU to clobber the singleton phys.pdev state.
	 */
	if (!gsp_phys_bdf_matches(pdev)) {
		pr_info("vgsp: skipping non-matching GPU %s (gsp_phys_bdf=%s)\n",
			pci_name(pdev), gsp_phys_bdf_filter());
		return -ENODEV;
	}
	mutex_lock(&phys_probe_lock);
	if (phys.target_pdev && pdev != phys.target_pdev) {
		pr_info("vgsp: skipping secondary GPU %s (target is %s)\n",
			pci_name(pdev), pci_name(phys.target_pdev));
		mutex_unlock(&phys_probe_lock);
		return -ENODEV;
	}
	if (phys.pdev) {
		pr_warn("vgsp: refusing second GPU %s (already claimed %s)\n",
			pci_name(pdev), pci_name(phys.pdev));
		mutex_unlock(&phys_probe_lock);
		return -EBUSY;
	}
	phys.pdev = pdev;
	mutex_unlock(&phys_probe_lock);

	pr_info("vgsp: probe %s\n", pci_name(pdev));

	ret = pci_enable_device(pdev);
	if (ret) {
		pr_err("vgsp: pci_enable_device failed: %d\n", ret);
		return ret;
	}
	phys.enabled = true;

	/*
	 * The module now owns the device's DMA configuration: claim the full
	 * 64-bit mask explicitly instead of relying on the leftover mask a
	 * previously bound driver (nvidia.ko) happened to leave in place. All
	 * backend staging (FWSEC/boot/ladder buffers) is DMA-coherent on this
	 * device; a 64-bit dma_addr_t is what the PTE/PFN encoders assume.
	 */
	phys.arch = vgsp_arch_from_pci_dev(pdev->device);
	phys.is_gb10b = (phys.arch == VGSP_ARCH_GB10B);
	ret = dma_set_mask_and_coherent(&pdev->dev,
					phys.is_gb10b ? DMA_BIT_MASK(40) :
							DMA_BIT_MASK(64));
	if (ret) {
		pr_err("vgsp: dma_set_mask_and_coherent(%u-bit) failed: %d\n",
		       phys.is_gb10b ? 40u : 64u, ret);
		goto err_unmap;
	}
	dma_set_max_seg_size(&pdev->dev, UINT_MAX);

	/*
	 * The bootloader fetches its code/data over host-sysmem DMA before
	 * FWSEC runs, so the claimed GPU needs bus-master. The previous
	 * driver's remove path clears PCI_COMMAND_MASTER through
	 * pci_disable_device(), and pci_enable_device() alone does not
	 * restore it; without master the first bootloader DMA never
	 * completes. Set it and log the resulting command register at claim
	 * so the state is provable from the cycle log. The probe error path
	 * and remove both go through gsp_phys_unmap(), whose
	 * pci_disable_device() clears master again.
	 */
	pci_set_master(pdev);
	gsp_phys_probe_direct_identity_dma(pdev);
	pci_read_config_word(pdev, PCI_COMMAND, &pci_cmd);
	pr_info("vgsp: claim PCI_COMMAND=0x%04x [bus_master=%s mem=%s io=%s] dev->is_busmaster=%u\n",
		pci_cmd, pci_cmd & PCI_COMMAND_MASTER ? "on" : "OFF",
		pci_cmd & PCI_COMMAND_MEMORY ? "on" : "off",
		pci_cmd & PCI_COMMAND_IO ? "on" : "off", pdev->is_busmaster);

	/*
	 * When experimental host video output is enabled, claim only BAR0 so
	 * the host virtual PCI bridge can carve non-overlapping BAR1/BAR3
	 * child windows for stock host nvidia.ko / nvidia-drm.ko.
	 */
	if (vgsp_exp_host_video_enabled())
		ret = pci_request_region(pdev, 0, "open-iov-gsp-phys");
	else
		ret = pci_request_regions(pdev, "open-iov-gsp-phys");
	if (ret) {
		pr_err("vgsp: pci_request_regions failed: %d\n", ret);
		goto err_unmap;
	}
	phys.regions = true;

	phys.bar0 = pci_iomap(pdev, 0, 0);
	phys.bar0_len = pci_resource_len(pdev, 0);
	if (!phys.bar0) {
		pr_err("vgsp: BAR0 map failed\n");
		ret = -ENOMEM;
		goto err_unmap;
	}
	phys.bar1_len = pci_resource_len(pdev, 1);
	if (phys.bar1_len) {
		phys.bar1 = pci_iomap(pdev, 1, 0);
		if (!phys.bar1) {
			pr_err("vgsp: BAR1 map failed\n");
			ret = -ENOMEM;
			goto err_unmap;
		}
	} else if (!phys.is_gb10b) {
		pr_err("vgsp: BAR1 missing on discrete GPU\n");
		ret = -ENODEV;
		goto err_unmap;
	}
	phys.bar3_len = pci_resource_len(pdev, 3);
	if (phys.bar3_len) {
		phys.bar3 = pci_iomap(pdev, 3, 0);
		if (!phys.bar3) {
			pr_err("vgsp: BAR3 map failed\n");
			ret = -ENOMEM;
			goto err_unmap;
		}
	} else if (!phys.is_gb10b) {
		pr_err("vgsp: BAR3 missing on discrete GPU\n");
		ret = -ENODEV;
		goto err_unmap;
	}

	boot0 = readl(phys.bar0 + GSP_PHYS_BOOT_0);
	boot1 = readl(phys.bar0 + GSP_PHYS_BOOT_1);
	pr_info("vgsp: BAR0 len=0x%llx BAR1 len=0x%llx BAR3 len=0x%llx (arch=%s gb10b=%u)\n",
		(u64)phys.bar0_len, (u64)phys.bar1_len, (u64)phys.bar3_len,
		vgsp_arch_name(phys.arch), phys.is_gb10b);
	pr_info("vgsp: BOOT0=0x%08x BOOT1=0x%08x BOOT42=0x%08x\n",
		boot0, boot1, readl(phys.bar0 + 0xa00));
	if (vgsp_arch_is_ga10x_or_ada(phys.arch)) {
		/*
		 * The GA10x/AD10x family path is selected by PCI device ID;
		 * refuse to run FWSEC/Booter on a die other than the one the
		 * variant table describes (e.g. a die reusing an ID).
		 */
		const struct vgsp_ga10x_variant *v =
			vgsp_ga10x_variant(pdev->device);
		u32 want = vgsp_ga10x_boot0(v) & 0x1ff00000u;

		if ((boot0 & 0x1ff00000u) != want) {
			pr_err("vgsp: %04x:%04x BOOT0=0x%08x is not %s (want arch/impl 0x%03x); refusing claim\n",
			       pdev->vendor, pdev->device, boot0,
			       vgsp_arch_name(phys.arch), want >> 20);
			ret = -ENODEV;
			goto err_unmap;
		}
		pr_info("vgsp: %s variant %s (arch=0x%x impl=0x%x, %ux%ux%u SM)\n",
			vgsp_arch_name(phys.arch), v->name,
			v->arch_id ? v->arch_id : 0x17u, v->impl,
			v->n_gpc, v->tpc_per_gpc, v->sm_per_tpc);
	}
	if (!phys.is_gb10b) {
		ret = gsp_phys_sysmem_flush_init(pdev);
		if (ret)
			goto err_unmap;
	}
	if (phys.is_gb10b) {
		pr_info("vgsp: GB10B SEC2 M0=0x%08x M1=0x%08x QHEAD=0x%08x QTAIL=0x%08x GSP_HWCFG2=0x%08x\n",
			readl(phys.bar0 + 0x00840040),
			readl(phys.bar0 + 0x00840044),
			readl(phys.bar0 + 0x00840c00),
			readl(phys.bar0 + 0x00840c04),
			readl(phys.bar0 + 0x001100f4));
	} else if (phys.arch == VGSP_ARCH_GB202) {
		pr_info("vgsp: GB202 FSP THERM_SCRATCH=0x%08x FSP_QHEAD=0x%08x FSP_QTAIL=0x%08x WPR2_HI=0x%08x RISCV_CPUCTL=0x%08x\n",
			readl(phys.bar0 + 0x00ad00bc),
			readl(phys.bar0 + 0x008f2c00),
			readl(phys.bar0 + 0x008f2c04),
			readl(phys.bar0 + 0x001fa828),
			readl(phys.bar0 + 0x00111388));
	} else {
		pr_info("vgsp: GSP_CPUCTL=0x%08x MAILBOX0=0x%08x MAILBOX1=0x%08x ENGINE=0x%08x FALCON_OS=0x%08x\n",
			readl(phys.bar0 + GSP_PHYS_GSP_CPUCTL),
			readl(phys.bar0 + GSP_PHYS_GSP_MAILBOX0),
			readl(phys.bar0 + GSP_PHYS_GSP_MAILBOX1),
			readl(phys.bar0 + GSP_PHYS_ENGINE),
			readl(phys.bar0 + GSP_PHYS_FALCON_OS));

		gsp_phys_dump_falcon();
	}

	gsp_phys_set_claimed();
	pr_info("vgsp: claimed %s\n", pci_name(pdev));
	return 0;

err_unmap:
	gsp_phys_unmap(pdev);
	mutex_lock(&phys_probe_lock);
	if (phys.pdev == pdev)
		phys.pdev = NULL;
	mutex_unlock(&phys_probe_lock);
	return ret;
}

static void gsp_phys_remove(struct pci_dev *pdev)
{
	pr_info("vgsp: remove %s\n", pci_name(pdev));

	mutex_lock(&phys_probe_lock);
	if (phys.pdev && phys.pdev != pdev) {
		mutex_unlock(&phys_probe_lock);
		return;
	}
	gsp_phys_set_unclaimed();
	mutex_unlock(&phys_probe_lock);
	/*
	 * Unclaimed first, so the clock worker is not armed again; then no
	 * clock worker may touch BAR0 once it is unmapped.
	 */
	gsp_phys_clk_dyn_stop();
	mutex_lock(&phys_probe_lock);
	if (!phys.pdev || phys.pdev == pdev) {
		gsp_phys_unmap(pdev);
		phys.pdev = NULL;
	}
	mutex_unlock(&phys_probe_lock);
}

static const struct pci_device_id gsp_phys_ids[] = {
	{ PCI_DEVICE(GSP_PHYS_VENDOR, GSP_PHYS_DEVICE) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, GSP_PHYS_DEVICE_GA102) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_GA102_RTX3090TI) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_GA102_RTX3080TI) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_GA102_RTX3080_12G) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_GA102_RTX3080) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_GA102_RTX3080_LHR) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_GA102_RTXA6000) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_GA102_RTXA5000) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, GSP_PHYS_DEVICE_GA104) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_GA104_RTX3070TI) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_GA104_RTX3070) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_GA104_RTX3070_LHR) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, GSP_PHYS_DEVICE_AD102) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD102_RTX4090D) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD102_RTX6000ADA) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD102_L40) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD102_L40S) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD103_RTX4080S) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD103_RTX4080) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD103_RTX4070TIS) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD104_RTX4070TI) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD104_RTX4070S) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD104_RTX4070) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD104_RTX4000SFF) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD104_RTX4500ADA) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD104_RTX4000ADA) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD104_L4) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD106_RTX4060TI) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD106_RTX4060TI16) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD106_RTX4060) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD106_RTX4070M) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD106_RTX3000M) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD106_RTX4070M2) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD107_RTX4060) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD107_RTX4060M) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD107_RTX4050M) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD107_RTX2000ADA) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD107_RTX4060M2) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_AD107_RTX4050M2) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, GSP_PHYS_DEVICE_GB10B) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, GSP_PHYS_DEVICE_GB202) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_GB202_RTX5090D) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_GB202_PRO6000W) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_GB202_PRO6000MQ) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_GB202_PRO5000) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_GB202_PRO6000S) },
	{ PCI_DEVICE(GSP_PHYS_VENDOR, VGSP_PCI_DEVICE_GB203_RTX5070TI) },
	{ }
};
MODULE_DEVICE_TABLE(pci, gsp_phys_ids);

static struct pci_driver gsp_phys_driver = {
	.name = "open-iov-gsp-phys",
	.id_table = gsp_phys_ids,
	.probe = gsp_phys_probe,
	.remove = gsp_phys_remove,
#ifdef VGSP_HAVE_DRIVER_SUPPORT_OVERRIDE
	.driver = {
		.support_driver_override = true,
	},
#endif
};

/*
 * Power-domain lock: the board's ACPI power resource hangs off the root
 * port, so a D3 transition of the root port (or of the bridge below it)
 * cuts the whole board rail. A driverless GPU would let the root port
 * autosuspend. Forbid runtime PM and D3cold on the GPU, its sibling
 * functions and the root port before unbinding anything; both knobs live
 * in struct device and survive driver unbind. Only the exact devices that
 * were locked are unlocked, restoring their pre-lock policy.
 */
static bool gsp_phys_power_lock_one(struct pci_dev *pdev)
{
	struct gsp_phys_power_lock *lock;

	if (phys.nr_locks >= ARRAY_SIZE(phys.locks)) {
		pr_warn("vgsp: power-lock table full, %s left unlocked\n",
			pci_name(pdev));
		return false;
	}

	lock = &phys.locks[phys.nr_locks++];
	lock->pdev = pci_dev_get(pdev);
	lock->was_runtime_auto = pdev->dev.power.runtime_auto;
	lock->was_d3cold_enabled = !pdev->no_d3cold;

	pm_runtime_forbid(&pdev->dev);
	pci_d3cold_disable(pdev);

	pr_info("vgsp: power domain locked: %s (runtime_auto was %d, d3cold was %d)\n",
		pci_name(pdev), lock->was_runtime_auto,
		lock->was_d3cold_enabled);
	return true;
}

static int gsp_phys_power_lock(struct pci_dev *pdev)
{
	struct pci_dev *dev;
	int fn;

	/* The GPU must go first: if it cannot be locked, do not unbind. */
	if (!gsp_phys_power_lock_one(pdev))
		return -ENOSPC;

	/* Sibling functions of the same board (audio, xHCI, UCSI, ...). */
	for (fn = 0; fn < 8; fn++) {
		dev = pci_get_slot(pdev->bus,
				   PCI_DEVFN(PCI_SLOT(pdev->devfn), fn));
		if (!dev)
			continue;
		if (dev != pdev && dev->vendor == GSP_PHYS_VENDOR)
			gsp_phys_power_lock_one(dev);
		pci_dev_put(dev);
	}

	/* The root port whose D3 triggers the platform board power switch. */
	dev = pci_upstream_bridge(pdev);
	if (dev)
		gsp_phys_power_lock_one(dev);

	return 0;
}

static void gsp_phys_power_unlock(void)
{
	while (phys.nr_locks) {
		struct gsp_phys_power_lock *lock =
			&phys.locks[--phys.nr_locks];

		/*
		 * Default is a one-way latch: re-enabling runtime PM and D3cold
		 * after a claim can power-gate the board and hard-freeze the
		 * host on resume. The entries are still dropped; only the
		 * device policy stays held until reboot.
		 */
		if (gsp_phys_repower) {
			if (lock->was_runtime_auto)
				pm_runtime_allow(&lock->pdev->dev);
			if (lock->was_d3cold_enabled)
				pci_d3cold_enable(lock->pdev);

			pr_info("vgsp: power domain released: %s\n",
				pci_name(lock->pdev));
		} else {
			pr_info("vgsp: power domain left LOCKED (gsp_phys_repower=0): %s\n",
				pci_name(lock->pdev));
		}
		pci_dev_put(lock->pdev);
		lock->pdev = NULL;
	}
}

static const char *gsp_phys_link_speed(u16 lnksta)
{
	switch (lnksta & PCI_EXP_LNKSTA_CLS) {
	case PCI_EXP_LNKSTA_CLS_2_5GB:
		return "2.5GT/s";
	case PCI_EXP_LNKSTA_CLS_5_0GB:
		return "5.0GT/s";
	case PCI_EXP_LNKSTA_CLS_8_0GB:
		return "8.0GT/s";
	case PCI_EXP_LNKSTA_CLS_16_0GB:
		return "16.0GT/s";
	default:
		return "unknown";
	}
}

/*
 * Quiet liveness read for the post-rebind gate: a valid vendor ID means the
 * board still answers config reads. Unlike gsp_phys_board_check() this never
 * WARNs (it is polled) and never touches the root-port link status.
 */
static bool gsp_phys_board_live(struct pci_dev *pdev)
{
	u32 id = 0;

	pci_read_config_dword(pdev, PCI_VENDOR_ID, &id);
	return (id & 0xffff) == GSP_PHYS_VENDOR && !PCI_POSSIBLE_ERROR(id);
}

/*
 * Abort signal for the handoff. The board must answer config reads while
 * it is claimed and again just before it is handed back; an invalid ID
 * means the power domain was cut (or never came back) and neither the
 * deeper boot work nor the distribution driver's power-up path may run.
 */
static int gsp_phys_board_check(struct pci_dev *pdev, const char *phase)
{
	struct pci_dev *root = pci_upstream_bridge(pdev);
	u32 id = 0;
	u16 lnksta = 0;
	int ret;

	ret = pci_read_config_dword(pdev, PCI_VENDOR_ID, &id);
	if (ret != PCIBIOS_SUCCESSFUL || PCI_POSSIBLE_ERROR(id) ||
	    (id & 0xffff) != GSP_PHYS_VENDOR) {
		WARN(1, "vgsp: board unresponsive %s: %s config id=0x%08x rc=%d; aborting - do not retry in this boot\n",
		     phase, pci_name(pdev), id, ret);
		return -EIO;
	}

	if (root && pci_is_pcie(root)) {
		ret = pcie_capability_read_word(root, PCI_EXP_LNKSTA, &lnksta);
		if (ret != PCIBIOS_SUCCESSFUL)
			pr_warn("vgsp: %s: root port %s link status read failed (rc=%d)\n",
				phase, pci_name(root), ret);
		else
			pr_info("vgsp: board check %s: %s id=%04x:%04x, root %s link speed %s width x%u\n",
				phase, pci_name(pdev), id & 0xffff, id >> 16,
				pci_name(root), gsp_phys_link_speed(lnksta),
				(lnksta & PCI_EXP_LNKSTA_NLW) >>
					PCI_EXP_LNKSTA_NLW_SHIFT);
	} else {
		pr_info("vgsp: board check %s: %s id=%04x:%04x (no PCIe root port)\n",
			phase, pci_name(pdev), id & 0xffff, id >> 16);
	}

	return 0;
}

/*
 * Abort of a claim that did not get as far as owning the GPU: give the
 * device back to the distribution driver, let its probe settle, then
 * release the D0 locks.
 */
static void gsp_phys_claim_failed(struct pci_dev *pdev)
{
	struct device_driver *drv;
	int ret;

	if (phys.drv_registered) {
		pci_unregister_driver(&gsp_phys_driver);
		phys.drv_registered = false;
	}
	gsp_phys_set_unclaimed();

	ret = device_attach(&pdev->dev);
	drv = pdev->dev.driver;
	if (drv)
		pr_info("vgsp: claim aborted; %s rebound to %s (rc=%d)\n",
			pci_name(pdev), drv->name, ret);
	else
		pr_warn("vgsp: claim aborted; %s has no driver (rc=%d)\n",
			pci_name(pdev), ret);

	msleep(GSP_PHYS_POWER_SETTLE_MS);
	gsp_phys_power_unlock();
}

static void gsp_phys_fw_boot_sources(struct gsp_phys_boot_sources *src)
{
	src->fw_image = (const u8 *)phys.fw->data + phys.fw_image_offset;
	src->fw_image_size = phys.fw_image_size;
	src->fw_signature = (const u8 *)phys.fw->data + phys.fw_sig_offset;
	src->fw_signature_size = phys.fw_sig_size;
}

static int gsp_phys_gpu_adopt_nova_core(void)
{
	struct nova_core_vgpu_spec spec;
	struct nova_core_vgpu_static_info info;
	struct pci_dev *pdev;
	void __iomem *bar0;
	u64 bar0_len = 0, fb_size, rsvd_start;
	enum vgsp_gpu_arch arch;
	int ret;

	ret = vgsp_nova_core_get_spec(&spec);
	if (ret)
		return ret;
	ret = vgsp_nova_core_get_static_info(&info);
	if (ret)
		return ret;

	arch = vgsp_nova_core_arch();
	pdev = vgsp_nova_core_parent_pdev_get();
	bar0 = vgsp_nova_core_bar0_iomem(&bar0_len);
	fb_size = info.total_fb_end ? info.total_fb_end : info.vram_size;
	rsvd_start = vgsp_nova_core_gsp_fw_rsvd_start();

	phys.pdev = pdev;
	phys.arch = arch;
	phys.is_gb10b = (arch == VGSP_ARCH_GB10B);
	gsp_phys_probe_direct_identity_dma(pdev);
	phys.bar0 = bar0;
	phys.bar0_len = bar0_len ? bar0_len : info.bar0_size;
	phys.bar1_len = spec.bar1_size;
	phys.nova_core_adopted = true;
	phys.claimed = true;
	vgsp_nova_core_set_active(true);

	ret = gsp_phys_boot_adopt_nova_core(pdev, arch, fb_size, rsvd_start,
					    (const char *)info.fw_version);
	if (ret) {
		vgsp_nova_core_set_active(false);
		gsp_phys_set_unclaimed();
		phys.bar0 = NULL;
		phys.bar0_len = 0;
		phys.bar1_len = 0;
		phys.nova_core_adopted = false;
		if (phys.pdev) {
			pci_dev_put(phys.pdev);
			phys.pdev = NULL;
		}
		return ret;
	}

	if (vgsp_exp_host_video_enabled() && pdev && bar0 &&
	    gsp_phys_boot_rm_ready()) {
		int hv_ret = vgsp_host_video_start(pdev);

		if (hv_ret)
			pr_warn("vgsp: host video start over nova-core failed: %d\n",
				hv_ret);
	}

	pr_info("vgsp: adopted upstream nova-core physical backend (%s, arch=%s, bar0=%llu MiB, bar1=%llu MiB, fw=%s)\n",
		pdev ? pci_name(pdev) : "auxdev", vgsp_arch_name(arch),
		(unsigned long long)(phys.bar0_len >> 20),
		(unsigned long long)(phys.bar1_len >> 20),
		info.fw_version[0] ? (const char *)info.fw_version : "unknown");
	return 0;
}

void gsp_phys_gpu_nova_detach(void)
{
	if (!phys.nova_core_adopted)
		return;

	vgsp_host_video_stop();
	gsp_sema_service_work_quiesce();
	gsp_phys_verbatim_quiesce_all();
	gsp_phys_clk_dyn_stop();
	gsp_phys_boot_release_nova_core();

	vgsp_nova_core_set_active(false);
	gsp_phys_set_unclaimed();
	/* Not armed again once unclaimed; BAR0 goes away below. */
	gsp_phys_clk_dyn_stop();
	/* BAR0 and PCI device lifetime are owned by nova-core; do not unmap or disable. */
	phys.bar0 = NULL;
	phys.bar0_len = 0;
	phys.bar1_len = 0;
	phys.nova_core_adopted = false;
	WRITE_ONCE(phys.dma_domain_identity_cached, -2);
	if (phys.pdev) {
		pci_dev_put(phys.pdev);
		phys.pdev = NULL;
	}
	gsp_phys_guest_ram_clear();
	pr_info("vgsp: detached physical backend from upstream nova-core\n");
}

int gsp_phys_gpu_claim(void)
{
	struct pci_dev *pdev;
	int ret;

	if (phys.claimed)
		return 0;

	if (vgsp_nova_core_mode() == VGSP_BACKEND_MODE_NOVA_CORE) {
		if (vgsp_nova_core_is_bound())
			return gsp_phys_gpu_adopt_nova_core();
		pr_err("vgsp: vgsp_phys_backend=nova-core requires an active nova-core.vgsp auxiliary device; refusing standalone PCI unbind\n");
		return -ENODEV;
	}

	if (vgsp_nova_core_mode() == VGSP_BACKEND_MODE_AUTO &&
	    vgsp_nova_core_is_bound())
		return gsp_phys_gpu_adopt_nova_core();

	if (!gsp_phys_hazard_ack) {
		pr_err("vgsp: REFUSED: claiming the physical GPU unbinds the distribution NVIDIA driver; on this host that can leave the dGPU unresponsive and hard-freeze the system (observed 2026-09-30, no crash record). Pass gsp_phys_hazard_ack=1 only with a reviewed recovery plan and no other work on the host.\n");
		return -EPERM;
	}

	pdev = gsp_phys_find_gpu();
	if (!pdev) {
		pr_err("vgsp: supported physical GPU (10de:1ed3 or 10de:2e12) not found\n");
		return -ENODEV;
	}

	if (vgsp_nova_core_is_bound_for(pdev)) {
		pci_dev_put(pdev);
		return gsp_phys_gpu_adopt_nova_core();
	}
	if (vgsp_nova_core_pdev_uses_nova(pdev)) {
		pr_err("vgsp: %s is bound to upstream nova-core without a nova-core.vgsp auxiliary device; refusing to unbind nova-core\n",
		       pci_name(pdev));
		pci_dev_put(pdev);
		return -EBUSY;
	}

	/*
	 * Pre-lock readiness: on Optimus laptop TU104BM (10de:1ed3) an already
	 * runtime-suspended GPU/root-port may have cut the board ACPI rail, so
	 * keep the conservative refusal there unless power/control=on was set.
	 * On desktop/datacenter GPUs (GA102, GB202, GB10B), stock udev rules
	 * routinely leave power/control=auto after unloading nvidia; resume the
	 * upstream bridge and GPU cleanly into D0 via pm_runtime_get_sync()
	 * when gsp_phys_auto_resume=1.
	 */
	{
		struct pci_dev *root = pci_upstream_bridge(pdev);
		bool suspended = (pdev->dev.power.runtime_status == RPM_SUSPENDED) ||
				 (root && root->dev.power.runtime_status == RPM_SUSPENDED);

		if (suspended) {
			if (gsp_phys_auto_resume && pdev->device != GSP_PHYS_DEVICE) {
				pr_info("vgsp: %s runtime-suspended (status GPU=%d port=%d); resuming to D0\n",
					pci_name(pdev),
					pdev->dev.power.runtime_status,
					root ? root->dev.power.runtime_status : -1);
				if (root)
					pm_runtime_get_sync(&root->dev);
				pm_runtime_get_sync(&pdev->dev);
				pci_set_power_state(pdev, PCI_D0);
				ret = gsp_phys_power_lock(pdev);
				pm_runtime_put_noidle(&pdev->dev);
				if (root)
					pm_runtime_put_noidle(&root->dev);
				if (ret) {
					pci_dev_put(pdev);
					return ret;
				}
			} else {
				pr_err("vgsp: refusing claim: %s or root port already runtime-suspended; set power/control=on (e.g. echo on > /sys/bus/pci/devices/%s/power/control) or pass gsp_phys_auto_resume=1\n",
				       pci_name(pdev), pci_name(pdev));
				pci_dev_put(pdev);
				return -EBUSY;
			}
		} else {
			/*
			 * Lock the whole board and its root port into D0 before the unbind;
			 * see the hazard note at the top of this file.
			 */
			ret = gsp_phys_power_lock(pdev);
			if (ret) {
				pci_dev_put(pdev);
				return ret;
			}
		}
	}

	/*
	 * The pm_runtime_forbid() in the lock should have resumed both
	 * devices synchronously, but confirm they really are in D0 before
	 * unbinding: unbinding a suspended GPU is the observed freeze path.
	 * Refuse (and recover the distribution driver) if D0 is not reached.
	 */
	{
		struct pci_dev *root = pci_upstream_bridge(pdev);
		int i;

		for (i = 0; i < GSP_PHYS_D0_SETTLE_TRIES; i++) {
			if (READ_ONCE(pdev->dev.power.runtime_status) == RPM_ACTIVE &&
			    (!root ||
			     READ_ONCE(root->dev.power.runtime_status) == RPM_ACTIVE))
				break;
			msleep(GSP_PHYS_D0_SETTLE_POLL_MS);
		}
		if (READ_ONCE(pdev->dev.power.runtime_status) != RPM_ACTIVE ||
		    (root && READ_ONCE(root->dev.power.runtime_status) != RPM_ACTIVE)) {
			pr_err("vgsp: refusing to unbind: GPU/root port did not reach D0 (status GPU=%d port=%d)\n",
			       pdev->dev.power.runtime_status,
			       root ? root->dev.power.runtime_status : -1);
			ret = -EBUSY;
			goto err_recover;
		}
	}

	/* Let the engine clocks settle after the D0 transition. */
	msleep(100);

	if (pdev->dev.driver) {
		pr_info("vgsp: unbinding %s from %s\n",
			pdev->dev.driver->name, pci_name(pdev));
		device_release_driver(&pdev->dev);
	}
	if (pdev->dev.driver) {
		pr_err("vgsp: %s still bound after unbind (usage count?)\n",
		       pdev->dev.driver->name);
		ret = -EBUSY;
		goto err_recover;
	}

	mutex_lock(&phys_probe_lock);
	phys.target_pdev = pdev;
	mutex_unlock(&phys_probe_lock);

	ret = pci_register_driver(&gsp_phys_driver);
	if (ret) {
		mutex_lock(&phys_probe_lock);
		phys.target_pdev = NULL;
		mutex_unlock(&phys_probe_lock);
		pr_err("vgsp: register driver failed: %d\n", ret);
		goto err_recover;
	}
	phys.drv_registered = true;

	if (!phys.claimed) {
		mutex_lock(&phys_probe_lock);
		phys.target_pdev = NULL;
		mutex_unlock(&phys_probe_lock);
		pr_err("vgsp: our driver did not bind %s\n", pci_name(pdev));
#ifdef VGSP_HAVE_DRIVER_SUPPORT_OVERRIDE
		if (device_has_driver_override(&pdev->dev))
			pr_err("vgsp: %s has driver_override set; clear it or set it to %s\n",
			       pci_name(pdev), gsp_phys_driver.name);
#endif
		ret = -ENODEV;
		goto err_recover;
	}

	ret = gsp_phys_board_check(pdev, "after claim");
	if (ret)
		goto err_board;

	/*
	 * The device is ours and answers config reads: take the extra
	 * runtime-PM reference that keeps it from autosuspending under the
	 * udev bind-event policy for the rest of the claim window.
	 */
	gsp_phys_runtime_ref_hold(pdev);

	pci_dev_put(pdev);
	pr_info("vgsp: physical GPU claimed (backend rung 1)\n");

	if (gsp_phys_fw_load()) {
		pr_warn("vgsp: firmware load failed; backend stays at rung 1\n");
	} else {
		pr_info("vgsp: real GSP firmware staged (backend rung 2)\n");

		{
			bool boot = gsp_phys_boot_enabled();
			bool boot_dry = gsp_phys_boot_dryrun_enabled();
			bool fwsec = gsp_phys_fwsec_enabled();
			bool fwsec_dry = gsp_phys_fwsec_dryrun_enabled();

			/*
			 * Mutually exclusive stage combinations refuse loudly
			 * and write nothing. The boot lifecycle (gsp_phys_boot)
			 * owns the only device-writing FWSEC path: FWSEC alone
			 * is not host-recoverable (its WPR2 carve cannot pass
			 * the booter-unload handoff gate), so it is refused
			 * outright.
			 */
			if ((boot && boot_dry) || (boot && fwsec_dry) ||
			    (boot_dry && fwsec)) {
				pr_err("vgsp: REFUSED: conflicting stage parameters (gsp_phys_boot=%u gsp_phys_boot_dryrun=%u gsp_phys_fwsec=%u gsp_phys_fwsec_dryrun=%u); refusing all stages (nothing written)\n",
				       (unsigned int)boot, (unsigned int)boot_dry,
				       (unsigned int)fwsec,
				       (unsigned int)fwsec_dry);
			} else if (fwsec && !boot) {
				pr_err("vgsp-fwsec: REFUSED: FWSEC-only carve is not host-recoverable; use gsp_phys_boot=1 (full boot lifecycle) or gsp_phys_fwsec_dryrun=1 (read-only)\n");
			} else if (phys.is_gb10b &&
				   (gsp_phys_layout_enabled() ||
				    gsp_phys_boot_requested())) {
				if (gsp_phys_boot_layout_init_gb10b(
					    &phys.boot, phys.pdev,
					    phys.fw_image_size)) {
					pr_warn("vgsp: GB10B boot layout/allocation failed; backend stays at rung 2\n");
				} else if (boot || boot_dry) {
					struct gsp_phys_boot_sources src;

					if (!phys.fw_loaded || !phys.fw_image_size ||
					    !phys.fw_sig_size) {
						pr_err("vgsp: GB10B gsp_phys_boot=%u but firmware lacks .fwimage/%s\n",
						       (unsigned int)boot,
						       gsp_phys_effective_sig_section());
					} else {
						gsp_phys_fw_boot_sources(&src);
						if (gsp_phys_gb10b_boot_prime(
							    &phys.boot,
							    phys.pdev,
							    phys.bar0, &src,
							    boot_dry)) {
							pr_warn("vgsp: GB10B stage 3d prime failed\n");
						} else if (boot) {
							if (gsp_phys_gb10b_boot_run(
								    &phys.boot,
								    phys.pdev,
								    phys.bar0)) {
								pr_warn("vgsp: GB10B stage 3d boot failed\n");
							} else {
								pr_info("vgsp: GB10B stage 3d boot complete\n");
								gsp_phys_boot_rmwait(
									&phys.boot,
									phys.bar0,
									phys.bar0_len);
								gsp_phys_gb10b_clks_boost(
									phys.pdev,
									phys.bar0);
							}
						} else {
							pr_info("vgsp: GB10B stage 3d dry-run prime complete\n");
						}
					}
				}
			} else if (phys.arch == VGSP_ARCH_GB202 &&
				   (gsp_phys_layout_enabled() ||
				    gsp_phys_boot_requested())) {
				if (gsp_phys_boot_layout_init_gb202(
					    &phys.boot, phys.pdev, phys.bar0,
					    phys.fw_image_size)) {
					pr_warn("vgsp: GB202 boot layout/allocation failed; backend stays at rung 2\n");
				} else if (boot || boot_dry) {
					struct gsp_phys_boot_sources src;

					if (!phys.fw_loaded || !phys.fw_image_size ||
					    !phys.fw_sig_size) {
						pr_err("vgsp: GB202 gsp_phys_boot=%u but firmware lacks .fwimage/%s\n",
						       (unsigned int)boot,
						       gsp_phys_effective_sig_section());
					} else {
						gsp_phys_fw_boot_sources(&src);
						if (gsp_phys_gb202_boot_prime(
							    &phys.boot,
							    phys.pdev,
							    phys.bar0, &src,
							    boot_dry)) {
							pr_warn("vgsp: GB202 stage 3d prime failed\n");
						} else if (boot) {
							if (gsp_phys_gb202_boot_run(
								    &phys.boot,
								    phys.pdev,
								    phys.bar0)) {
								pr_warn("vgsp: GB202 stage 3d FSP-COT boot failed\n");
							} else {
								pr_info("vgsp: GB202 stage 3d FSP-COT boot complete\n");
								gsp_phys_boot_rmwait(
									&phys.boot,
									phys.bar0,
									phys.bar0_len);
							}
						} else {
							pr_info("vgsp: GB202 stage 3d dry-run prime complete\n");
						}
					}
				}
			} else if (vgsp_arch_is_ga10x_or_ada(phys.arch) &&
				   (gsp_phys_layout_enabled() ||
				    gsp_phys_boot_requested())) {
				if (gsp_phys_boot_layout_init_ga102(
					    &phys.boot, phys.pdev, phys.bar0,
					    phys.fw_image_size,
					    gsp_phys_ga102_bootloader_size(phys.pdev))) {
					pr_warn("vgsp: GA102 boot layout/allocation failed; backend stays at rung 2\n");
				} else if (boot || boot_dry) {
					struct gsp_phys_boot_sources src;

					if (!phys.fw_loaded || !phys.fw_image_size ||
					    !phys.fw_sig_size) {
						pr_err("vgsp: GA102 gsp_phys_boot=%u but firmware lacks .fwimage/%s\n",
						       (unsigned int)boot,
						       gsp_phys_effective_sig_section());
					} else if (boot &&
						   gsp_phys_fwsec_ga102_run(
							   &phys.boot,
							   phys.pdev,
							   phys.bar0)) {
						pr_warn("vgsp: GA102 stage 3c FWSEC-FRTS V3 failed\n");
					} else {
						gsp_phys_fw_boot_sources(&src);
						if (gsp_phys_ga102_boot_prime(
							    &phys.boot,
							    phys.pdev,
							    phys.bar0, &src,
							    boot_dry)) {
							pr_warn("vgsp: GA102 stage 3d prime failed\n");
						} else if (boot) {
							if (gsp_phys_ga102_boot_run(
								    &phys.boot,
								    phys.pdev,
								    phys.bar0)) {
								pr_warn("vgsp: GA102 stage 3d Booter Load failed\n");
							} else {
								pr_info("vgsp: GA102 stage 3d boot complete\n");
								gsp_phys_boot_rmwait(
									&phys.boot,
									phys.bar0,
									phys.bar0_len);
							}
						} else {
							pr_info("vgsp: GA102 stage 3d dry-run prime complete\n");
						}
					}
				}
			} else if (gsp_phys_layout_enabled() ||
				   gsp_phys_boot_requested() || fwsec_dry) {
				if (!gsp_phys_layout_enabled() &&
				    !gsp_phys_boot_requested() && fwsec_dry)
					pr_info("vgsp: gsp_phys_fwsec_dryrun set without gsp_phys_layout (or gsp_phys_boot); initialising the stage-3b boot layout for the read-only dry-run (nothing written)\n");
				if (gsp_phys_boot_layout_init(&phys.boot,
							      phys.pdev,
							      phys.bar0,
							      phys.fw_image_size,
							      phys.bar1_len)) {
					pr_warn("vgsp: boot layout/allocation failed; backend stays at rung 2\n");
				} else if (boot) {
					struct gsp_phys_boot_sources src;

					if (!phys.fw_loaded || !phys.fw_image_size ||
					    !phys.fw_sig_size) {
						pr_err("vgsp: gsp_phys_boot=1 but the staged firmware lacks .fwimage/%s; refusing the boot stages (no writes)\n",
						       GSP_PHYS_FW_SIGNATURE_SECTION);
					} else if (gsp_phys_fwsec_board_debug(phys.bar0)) {
						pr_err("vgsp: gsp_phys_boot=1 on a debug-fuse board but only production boot images are staged; refusing all boot stages before FWSEC (nothing written)\n");
					} else if (gsp_phys_fwsec_run(&phys.boot,
								      phys.pdev,
								      phys.bar0)) {
						pr_warn("vgsp: stage 3c FWSEC failed (see recovery log above)\n");
					} else {
						gsp_phys_fw_boot_sources(&src);
						pr_info("vgsp: stage 3c FWSEC complete (WPR2 up; release will tear it down)\n");
						if (gsp_phys_boot_prime(&phys.boot,
									phys.pdev,
									phys.bar0,
									&src,
									false)) {
							pr_warn("vgsp: stage 3d boot staging failed (see log above)\n");
						} else if (gsp_phys_boot_run(&phys.boot,
									     phys.pdev,
									     phys.bar0)) {
							pr_warn("vgsp: stage 3d boot failed (see log above); release runs the existing WPR2 teardown\n");
						} else {
							pr_info("vgsp: stage 3d boot complete\n");
							gsp_phys_boot_rmwait(&phys.boot,
									     phys.bar0,
									     phys.bar0_len);
						}
					}
				} else if (fwsec_dry || boot_dry) {
					struct gsp_phys_boot_sources src;

					if (fwsec_dry) {
						if (gsp_phys_fwsec_dryrun_run(
							    &phys.boot, phys.pdev,
							    phys.bar0))
							pr_warn("vgsp: stage 3c dry-run failed (read-only; see log above)\n");
						else
							pr_info("vgsp: stage 3c dry-run complete (read-only; nothing written)\n");
					}
					if (boot_dry) {
						if (!phys.fw_loaded ||
						    !phys.fw_image_size ||
						    !phys.fw_sig_size) {
							pr_warn("vgsp: stage 3d dry-run unavailable: staged firmware lacks .fwimage/%s (read-only)\n",
								GSP_PHYS_FW_SIGNATURE_SECTION);
						} else {
							gsp_phys_fw_boot_sources(&src);
							if (gsp_phys_boot_prime(
								    &phys.boot,
								    phys.pdev,
								    phys.bar0,
								    &src,
								    true))
								pr_warn("vgsp: stage 3d dry-run prime failed (read-only; see log above)\n");
							else
								pr_info("vgsp: stage 3d dry-run prime complete (read-only; nothing written)\n");
						}
					}
				}
			}
		}
	}
	/* Fail-closed: if gsp_phys_boot=1 was requested, Stage 3 boot must reach READY. */
	if (gsp_phys_boot_enabled() && !gsp_phys_boot_dryrun_enabled() &&
	    !gsp_phys_fwsec_dryrun_enabled() && !gsp_phys_boot_rm_ready()) {
		pr_err("vgsp: gsp_phys_boot=1 failed to bring GSP-RM to READY; releasing claim (fail-closed)\n");
		gsp_phys_gpu_release();
		return -EIO;
	}
	if (vgsp_exp_host_video_enabled() && gsp_phys_boot_rm_ready()) {
		ret = vgsp_host_video_start(phys.pdev);
		if (ret)
			pr_warn("vgsp: experimental host video device start failed: %d (mdev path unaffected)\n",
				ret);
	}
	return 0;

err_board:
	if (phys.drv_registered) {
		pci_unregister_driver(&gsp_phys_driver);
		phys.drv_registered = false;
	}
	mutex_lock(&phys_probe_lock);
	phys.target_pdev = NULL;
	mutex_unlock(&phys_probe_lock);
	gsp_phys_set_unclaimed();
	/*
	 * Balance note: the runtime-PM reference is taken only after this
	 * board check passes, so a claim that fails here never held one and
	 * has nothing to drop. The D0 locks are intentionally left in
	 * place.
	 */
	pr_err("vgsp: claim aborted with the power domain LOCKED and no driver on %s; not rebinding the distribution driver (do not retry in this boot)\n",
	       pci_name(pdev));
	pci_dev_put(pdev);
	return ret;

err_recover:
	mutex_lock(&phys_probe_lock);
	phys.target_pdev = NULL;
	mutex_unlock(&phys_probe_lock);
	gsp_phys_claim_failed(pdev);
	pci_dev_put(pdev);
	return ret;
}

void gsp_phys_gpu_release(void)
{
	struct pci_dev *pdev;
	struct device_driver *drv;
	bool was_gb202 = false;
	int ret, wpr2_ret = 0;
	int i;

	if (phys.nova_core_adopted) {
		gsp_phys_gpu_nova_detach();
		return;
	}

	if (!phys.drv_registered && !phys.claimed && !phys.nr_locks) {
		/*
		 * No claim/release work to do, but a debugfs-configured guest
		 * RAM file (if any) must still be closed on module unload.
		 */
		gsp_phys_guest_ram_clear();
		return;
	}

	/*
	 * Tear down any experimental host virtual vGSP PCI device (and detach
	 * host nvidia.ko if bound) BEFORE quiescing the physical backend.
	 */
	vgsp_host_video_stop();

	/*
	 * P5 wave 1: a shadow CE copy may be polling the ladder's module
	 * semaphore without gsp_phys_rm_lock. Stop new requests and wait for
	 * the in-flight one (bounded by the submit's 200 ms poll cap) before
	 * any staging is freed, so no poll can touch freed memory. No-op when
	 * forwarding never queued anything.
	 */
	gsp_sema_service_work_quiesce();
	gsp_phys_verbatim_quiesce_all();

	/*
	 * WPR2 teardown must run while this module still owns BAR0. A
	 * successful stage 3c leaves WPR2 carved in FB; the distribution
	 * driver refuses to boot against an unexpected WPR2, so it has to be
	 * removed (FWSEC-SB + booter unload) before the hand-back. If stage 3d
	 * issued a Booter Load kick, the GSP falcon is quiesced first; the boot
	 * staging is then freed only after the teardown has reset both falcons,
	 * so no ucode can still DMA from it. If the board stopped answering,
	 * skip device writes (staging is still freed) and let the fail-safe
	 * below refuse the hand-back.
	 */
	if (phys.pdev) {
		gsp_phys_clk_dyn_stop();
		if (gsp_phys_board_check(phys.pdev, "before WPR2 teardown")) {
			wpr2_ret = -EIO;
			gsp_phys_boot_staging_free(phys.pdev);
		} else {
			/*
			 * Clean GSP-RM shutdown: after a stage-3d boot, send
			 * UNLOADING_GUEST_DRIVER once (no-op otherwise) so
			 * GSP-RM suspends and sets the scratch14 handoff bits
			 * the Booter Unload gate needs; then quiesce the GSP
			 * falcon and run the existing FWSEC teardown. A failed
			 * RPC leaves the existing fail-safe in charge.
			 */
			gsp_phys_boot_rm_unload(phys.bar0);
			if (phys.is_gb10b) {
				gsp_phys_gb10b_clks_release();
				gsp_phys_gb10b_quiesce(phys.bar0);
				wpr2_ret = 0;
			} else if (phys.arch == VGSP_ARCH_GB202) {
				was_gb202 = true;
				wpr2_ret = gsp_phys_gb202_quiesce(phys.bar0);
			} else if (vgsp_arch_is_ga10x_or_ada(phys.arch)) {
				gsp_phys_boot_quiesce(phys.bar0);
				wpr2_ret = gsp_phys_fwsec_ga102_release(
					&phys.boot, phys.pdev, phys.bar0);
			} else {
				gsp_phys_boot_quiesce(phys.bar0);
				wpr2_ret = gsp_phys_fwsec_release(&phys.boot,
								  phys.pdev,
								  phys.bar0);
			}
			gsp_phys_boot_staging_free(phys.pdev);
		}
	}

	if (phys.pdev)
		gsp_phys_boot_layout_fini(&phys.boot, phys.pdev);

	gsp_phys_fw_unload();

	pdev = gsp_phys_find_gpu();

	if (phys.drv_registered) {
		pci_unregister_driver(&gsp_phys_driver);
		phys.drv_registered = false;
	}
	mutex_lock(&phys_probe_lock);
	phys.target_pdev = NULL;
	mutex_unlock(&phys_probe_lock);
	gsp_phys_set_unclaimed();

	if (pdev) {
		/*
		 * Fail-safe: a WPR2 that survived the teardown makes the
		 * distribution driver's boot path fail (or worse), so never
		 * hand the device back in that state. Keep the D0 locks and
		 * the runtime-PM reference, as with the unresponsive-board
		 * abort.
		 */
		if (wpr2_ret) {
			pr_err("vgsp: NOT rebinding %s: WPR2 teardown did not complete (WPR2 still up or board unresponsive); do not boot the distribution driver against it; power domain stays LOCKED (reboot with approval; do not retry in this boot)\n",
			       pci_name(pdev));
			if (phys.runtime_ref_held)
				pr_debug("vgsp: keeping the runtime-PM reference on %s held (WPR2 still up)\n",
					 pci_name(pdev));
			pci_dev_put(pdev);
			return;
		}

		/*
		 * On Blackwell PCIe (GB202), FSP Chain-of-Trust EMEM ch0 only
		 * accepts one COT boot per GPU reset. Issue a clean PCIe FLR
		 * after WPR2 teardown so subsequent vgsp claims and bare-metal
		 * nvidia.ko rebinds land on a fresh pre-COT FSP without reboot.
		 */
		if (was_gb202 && !wpr2_ret) {
			int flr_rc = pci_reset_function(pdev);

			pr_info("vgsp-gb202: post-quiesce PCIe FLR on %s rc=%d\n",
				pci_name(pdev), flr_rc);
			if (!flr_rc)
				msleep(1500);
		}

		/*
		 * Abort signal before handing the GPU back: if the board no
		 * longer answers config reads, do not run the distribution
		 * driver's power-up path. Keep the D0 locks so that a
		 * driverless board cannot be power-gated again.
		 */
		if (gsp_phys_board_check(pdev, "before rebind")) {
			pr_err("vgsp: NOT rebinding %s: board unresponsive; power domain stays LOCKED (do not retry in this boot)\n",
			       pci_name(pdev));
			/*
			 * Intentional imbalance: the claim's runtime-PM
			 * reference stays held together with the D0 locks so
			 * a board that no longer answers config reads cannot
			 * be power-gated again. A later successful release
			 * drops it; otherwise it stays held until reboot.
			 */
			if (phys.runtime_ref_held)
				pr_debug("vgsp: keeping the runtime-PM reference on %s held (intentional abort)\n",
					 pci_name(pdev));
			pci_dev_put(pdev);
			return;
		}

		ret = device_attach(&pdev->dev);
		drv = pdev->dev.driver;
		if (!drv) {
			pr_err("vgsp: %s did not rebind (rc=%d); power domain stays LOCKED; rebind the distribution driver manually (e.g. `modprobe nvidia`), then unload\n",
			       pci_name(pdev), ret);
			/*
			 * Same intentional imbalance as the unresponsive-board
			 * abort: nvidia did not rebind, the D0 locks stay and
			 * the runtime-PM reference stays held with them.
			 */
			if (phys.runtime_ref_held)
				pr_debug("vgsp: keeping the runtime-PM reference on %s held (no rebind)\n",
					 pci_name(pdev));
			pci_dev_put(pdev);
			return;
		}

		pr_info("vgsp: released %s; rebound to %s (rc=%d)\n",
			pci_name(pdev), drv->name, ret);

		/*
		 * Post-rebind readiness gate: the distribution driver's resume
		 * path can fail silently; dropping the D0 locks into that state
		 * re-arms D3cold and power-gates the board (the 2026-10-01 hard
		 * freeze). Wait, bounded, for a bound driver, RPM_ACTIVE and an
		 * answering config space before letting go.
		 */
		for (i = 0; i < GSP_PHYS_REBIND_GATE_TRIES; i++) {
			if (pdev->dev.driver &&
			    READ_ONCE(pdev->dev.power.runtime_status) == RPM_ACTIVE &&
			    gsp_phys_board_live(pdev))
				break;
			msleep(GSP_PHYS_REBIND_GATE_POLL_MS);
		}
		if (i == GSP_PHYS_REBIND_GATE_TRIES) {
			pr_err("vgsp: %s did not resume after the rebind (driver=%s status=%d); power domain stays LOCKED (do not retry in this boot)\n",
			       pci_name(pdev),
			       pdev->dev.driver ? pdev->dev.driver->name : "none",
			       pdev->dev.power.runtime_status);
			/*
			 * Intentional imbalance: keep the claim's runtime-PM
			 * reference held together with the D0 locks so a board
			 * that did not finish resuming cannot be power-gated
			 * again. It stays held until reboot.
			 */
			if (phys.runtime_ref_held)
				pr_debug("vgsp: keeping the runtime-PM reference on %s held (rebind gate timeout)\n",
					 pci_name(pdev));
			pci_dev_put(pdev);
			return;
		}

		msleep(GSP_PHYS_POWER_SETTLE_MS);

		/*
		 * The distribution driver has rebound, resumed and settled:
		 * drop the claim's runtime-PM reference exactly once, before
		 * the D0 locks are released (the unlock itself now latches
		 * when gsp_phys_repower=0).
		 */
		gsp_phys_runtime_ref_drop(pdev);
		pci_dev_put(pdev);
	}

	gsp_phys_power_unlock();

	/*
	 * All release work is done and the sema service was quiesced at the
	 * top of this function, so nothing can translate a guest GPA anymore:
	 * close the configured guest RAM file (if any). A fresh cycle
	 * reconfigures it from debugfs.
	 */
	gsp_phys_guest_ram_clear();
}

/*
 * Backend session state (P0 skeleton + P1 lifecycle). One physical GPU, one
 * live claim, refcounted between the module-owned load-time claim and the
 * guest-facing mdev owner. gsp_phys_session_lock is the outermost backend
 * lock: it is held for state/refcount/owner changes only and dropped before
 * gsp_phys_gpu_claim()/_release(), which take gsp_phys_rm_lock inside (lock
 * order: session lock outermost, rm lock inner; no guest lock is ever held
 * across either). The generation counter is bumped when the session leaves
 * READY so a forward that captured the previous value can re-check it under
 * the rm lock and refuse instead of racing the release.
 */
static DEFINE_MUTEX(gsp_phys_session_lock);

static struct gsp_phys_backend_session {
	enum gsp_phys_backend_state state;
	u32 refcount;
	u32 generation;
	u32 static_probe_generation;	/* generation whose snapshot probe ran */
	bool module_owned;
	bool releasing;
} backend = {
	.state = GSP_PHYS_BACKEND_OFF,
};

static void gsp_phys_backend_start_work(struct work_struct *work);
static DECLARE_WORK(gsp_phys_backend_start_work_item,
		    gsp_phys_backend_start_work);

bool gsp_phys_mdev_owned_enabled(void)
{
	return gsp_phys_mdev_owned_param;
}

int gsp_phys_backend_state(void)
{
	return READ_ONCE(backend.state);
}

u32 gsp_phys_backend_generation(void)
{
	return READ_ONCE(backend.generation);
}

/*
 * Static-config snapshot probe (P2): one fn1+fn65 cycle per backend
 * generation, run on a work item because the probe takes gsp_phys_rm_lock and
 * can wait seconds for the fn65 reply. The work item is coalesced by the
 * workqueue and additionally guarded by static_probe_generation, so a second
 * schedule for the same generation is a no-op.
 */
static void gsp_phys_backend_static_probe_work(struct work_struct *work);
static DECLARE_WORK(gsp_phys_static_probe_work_item,
		    gsp_phys_backend_static_probe_work);

static void gsp_phys_backend_static_probe_work(struct work_struct *work)
{
	u32 generation;
	int ret;

	mutex_lock(&gsp_phys_session_lock);
	if (backend.state != GSP_PHYS_BACKEND_READY) {
		mutex_unlock(&gsp_phys_session_lock);
		return;
	}
	generation = backend.generation;
	if (backend.static_probe_generation == generation) {
		mutex_unlock(&gsp_phys_session_lock);
		return;
	}
	backend.static_probe_generation = generation;
	mutex_unlock(&gsp_phys_session_lock);

	ret = gsp_phys_backend_static_probe();
	if (ret)
		pr_warn("vgsp: static-config probe failed: %d; the static overlay keeps the emulated model\n",
			ret);
}

/* Caller holds gsp_phys_session_lock. */
static void gsp_phys_backend_static_probe_schedule(void)
{
	if (backend.state != GSP_PHYS_BACKEND_READY)
		return;
	if (backend.static_probe_generation == backend.generation)
		return;
	schedule_work(&gsp_phys_static_probe_work_item);
}

/*
 * Claim the release of the session under the session lock. Returns true only
 * for the caller that must run the sleeping release sequence. A module-owned
 * claim is never released; a concurrent second stopper sees releasing=true
 * and returns without touching the device.
 */
static bool gsp_phys_backend_claim_release_locked(const char *who)
{
	if (backend.state == GSP_PHYS_BACKEND_OFF)
		return false;
	if (backend.module_owned) {
		pr_info("vgsp: backend %s: module-owned claim stays up (released at rmmod)\n",
			who);
		return false;
	}
	if (backend.releasing) {
		pr_info("vgsp: backend %s: release already in progress\n",
			who);
		return false;
	}
	if (backend.state != GSP_PHYS_BACKEND_STOPPING) {
		WRITE_ONCE(backend.state, GSP_PHYS_BACKEND_STOPPING);
		backend.generation++;
		pr_info("vgsp: backend %s: STOPPING (generation=%u, refcount=%u)\n",
			who, backend.generation, backend.refcount);
	}
	backend.releasing = true;
	return true;
}

/*
 * The sleeping half of a release: wait for an in-flight claim/boot worker to
 * finish (cancel_work_sync is a no-op when it never ran or already finished),
 * then release the claim and mark the session OFF. A worker that observes
 * STOPPING after its claim leaves the claim in place for this function to
 * release, so the device is never claimed without an owner.
 */
static void gsp_phys_backend_release_run(void)
{
	cancel_work_sync(&gsp_phys_backend_start_work_item);
	/*
	 * A running static-config probe may be mid-RPC on the real GSP; wait
	 * for it to finish (bounded by the probe's own timeouts) before the
	 * release touches the device.
	 */
	cancel_work_sync(&gsp_phys_static_probe_work_item);

	if (gsp_phys_gpu_claimed())
		gsp_phys_gpu_release();

	mutex_lock(&gsp_phys_session_lock);
	backend.refcount = 0;
	backend.module_owned = false;
	backend.releasing = false;
	WRITE_ONCE(backend.state, GSP_PHYS_BACKEND_OFF);
	mutex_unlock(&gsp_phys_session_lock);
	pr_info("vgsp: backend release: OFF (owner=mdev)\n");
}

int gsp_phys_backend_start(void)
{
	bool was_claimed;

	mutex_lock(&gsp_phys_session_lock);

	if (backend.state == GSP_PHYS_BACKEND_STOPPING) {
		mutex_unlock(&gsp_phys_session_lock);
		pr_info("vgsp: backend start refused: session is STOPPING\n");
		return -EAGAIN;
	}

	if (backend.state != GSP_PHYS_BACKEND_OFF) {
		backend.refcount++;
		pr_info("vgsp: backend start: joining live session (state=%d, refcount=%u, owner=%s)\n",
			backend.state, backend.refcount,
			backend.module_owned ? "module" : "mdev");
		mutex_unlock(&gsp_phys_session_lock);
		/* A new/joined session re-enables P5 shadow requests. */
		gsp_sema_service_work_resume();
		return 0;
	}

	/*
	 * Gate: an mdev-owned start requires gsp_phys_gpu=1; the claim itself
	 * additionally requires gsp_phys_hazard_ack=1 (gsp_phys_gpu_claim()
	 * refuses -EPERM without it). A pre-existing live claim is the
	 * load-time module-owned path and is joined, not claimed again.
	 */
	was_claimed = gsp_phys_gpu_claimed();
	if (!was_claimed && !gsp_phys_gpu_enabled()) {
		mutex_unlock(&gsp_phys_session_lock);
		pr_info("vgsp: backend start refused: gsp_phys_gpu=0, no claim requested (guest stays on emulation)\n");
		return -EOPNOTSUPP;
	}

	backend.refcount = 1;
	backend.module_owned = was_claimed;

	if (was_claimed) {
		if (!gsp_phys_boot_rm_ready())
			pr_warn("vgsp: backend start: joined the live module-owned claim but the GSP-RM session is not ready (init-done/unload bits); module-owned release is handled at rmmod\n");
		/*
		 * A new READY session: bump the generation (so a cache left
		 * from an earlier session can never match) and fill the
		 * static-config snapshot once, asynchronously.
		 */
		backend.generation++;
		gsp_phys_backend_static_invalidate();
		WRITE_ONCE(backend.state, GSP_PHYS_BACKEND_READY);
		pr_info("vgsp: backend start: joined the live module-owned claim (READY, generation=%u)\n",
			backend.generation);
		gsp_phys_backend_static_probe_schedule();
		mutex_unlock(&gsp_phys_session_lock);
		return 0;
	}

	backend.generation++;
	gsp_phys_backend_static_invalidate();
	WRITE_ONCE(backend.state, GSP_PHYS_BACKEND_CLAIMING);
	pr_info("vgsp: backend start: mdev-owned claim+boot scheduled (refcount=1, generation=%u)\n",
		backend.generation);
	schedule_work(&gsp_phys_backend_start_work_item);
	mutex_unlock(&gsp_phys_session_lock);
	/* A new session re-enables P5 shadow requests (gated on READY). */
	gsp_sema_service_work_resume();
	return 0;
}

/*
 * Asynchronous claim+boot worker (mdev-owned). The full claim lifecycle -
 * including the stage-3c/3d/3e boot when gsp_phys_boot=1 - runs here so mdev
 * create and init_work never block on the 60 s init-done poll. Any failure,
 * including a successful claim whose GSP-RM session never became usable,
 * leaves the backend OFF: the mdev keeps working on the existing emulation
 * path.
 */
static void gsp_phys_backend_start_work(struct work_struct *work)
{
	int ret;

	/*
	 * Re-check under the session lock: a stop that set STOPPING after
	 * schedule_work() but before this worker ran (cancel_work_sync loses
	 * the race when the worker is already running) must not trigger a
	 * pointless claim. The window is only narrowed, not closed - a stop
	 * arriving between this check and the claim is caught by the STOPPING
	 * re-check after the claim and released by the stopper.
	 */
	mutex_lock(&gsp_phys_session_lock);
	if (backend.state != GSP_PHYS_BACKEND_CLAIMING) {
		mutex_unlock(&gsp_phys_session_lock);
		pr_info("vgsp: backend start: worker aborted, session state=%d\n",
			backend.state);
		return;
	}
	mutex_unlock(&gsp_phys_session_lock);

	pr_info("vgsp: backend start: claiming + booting the physical GPU (mdev-owned)\n");

	ret = gsp_phys_gpu_claim();

	mutex_lock(&gsp_phys_session_lock);
	if (ret) {
		backend.refcount = 0;
		backend.module_owned = false;
		backend.generation++;
		WRITE_ONCE(backend.state, GSP_PHYS_BACKEND_OFF);
		mutex_unlock(&gsp_phys_session_lock);
		gsp_phys_backend_static_invalidate();
		pr_err("vgsp: backend start: claim/boot failed: %d; backend OFF, guest stays on emulation\n",
		       ret);
		return;
	}
	/*
	 * A successful claim is not enough: only a live GSP-RM session may be
	 * exposed as READY (a failed stage-3d boot leaves rm_init_done false
	 * and must not claim otherwise). Fail open by releasing the claim the
	 * way the stopper would; the emulation path keeps serving the guest.
	 */
	if (!gsp_phys_boot_rm_ready()) {
		u32 rm_init_done, rm_unload_submitted;

		gsp_phys_boot_rm_flags(&rm_init_done, &rm_unload_submitted);
		mutex_unlock(&gsp_phys_session_lock);
		pr_err("vgsp: backend start: claim succeeded but the live GSP-RM session is not ready (rm_init_done=%u unload_submitted=%u); releasing the claim (fail-open)\n",
		       rm_init_done, rm_unload_submitted);
		if (gsp_phys_gpu_claimed())
			gsp_phys_gpu_release();
		mutex_lock(&gsp_phys_session_lock);
		backend.refcount = 0;
		backend.module_owned = false;
		backend.generation++;
		WRITE_ONCE(backend.state, GSP_PHYS_BACKEND_OFF);
		mutex_unlock(&gsp_phys_session_lock);
		gsp_phys_backend_static_invalidate();
		return;
	}
	if (backend.state == GSP_PHYS_BACKEND_STOPPING) {
		mutex_unlock(&gsp_phys_session_lock);
		pr_info("vgsp: backend start: claim completed while STOPPING; release deferred to the stopper\n");
		return;
	}
	WRITE_ONCE(backend.state, GSP_PHYS_BACKEND_READY);
	pr_info("vgsp: backend start: READY (owner=mdev, refcount=%u)\n",
		backend.refcount);
	/*
	 * Fill the static-config snapshot once for this generation before any
	 * guest GET_GSP_STATIC_INFO can need it; the work item takes the rm
	 * lock itself and fails open.
	 */
	gsp_phys_backend_static_probe_schedule();
	mutex_unlock(&gsp_phys_session_lock);
}

void gsp_phys_backend_stop(void)
{
	bool release;

	mutex_lock(&gsp_phys_session_lock);
	if (backend.state == GSP_PHYS_BACKEND_OFF) {
		mutex_unlock(&gsp_phys_session_lock);
		pr_info("vgsp: backend stop: already OFF\n");
		return;
	}
	if (backend.refcount)
		backend.refcount--;
	if (backend.refcount) {
		pr_info("vgsp: backend stop: refcount=%u, session stays up (owner=%s)\n",
			backend.refcount,
			backend.module_owned ? "module" : "mdev");
		mutex_unlock(&gsp_phys_session_lock);
		return;
	}
	release = gsp_phys_backend_claim_release_locked("stop");
	mutex_unlock(&gsp_phys_session_lock);

	if (release)
		gsp_phys_backend_release_run();
}

/*
 * Two-phase stop for the module-exit path: begin_stop() gates the session
 * (STOPPING + generation bump) while the caller drains the emulation threads,
 * then end_stop() runs the release. Together they keep the section 1.4
 * ordering "STOPPING -> drain -> release" without holding the session lock
 * across the drain or the release.
 */
void gsp_phys_backend_begin_stop(void)
{
	/*
	 * Flush the static-config probe work item first (no session lock
	 * held): a running probe may be mid-RPC and must finish before the
	 * release touches the device. For a module-owned claim this is the
	 * only effect; the caller still releases the claim itself.
	 */
	cancel_work_sync(&gsp_phys_static_probe_work_item);

	mutex_lock(&gsp_phys_session_lock);
	if (backend.state == GSP_PHYS_BACKEND_OFF) {
		mutex_unlock(&gsp_phys_session_lock);
		return;
	}
	if (backend.module_owned) {
		mutex_unlock(&gsp_phys_session_lock);
		pr_info("vgsp: backend begin stop: module-owned claim; no state change\n");
		return;
	}
	if (backend.state != GSP_PHYS_BACKEND_STOPPING) {
		WRITE_ONCE(backend.state, GSP_PHYS_BACKEND_STOPPING);
		backend.generation++;
		pr_info("vgsp: backend begin stop: STOPPING (generation=%u, refcount=%u)\n",
			backend.generation, backend.refcount);
	}
	mutex_unlock(&gsp_phys_session_lock);
}

void gsp_phys_backend_end_stop(void)
{
	bool release;

	mutex_lock(&gsp_phys_session_lock);
	release = gsp_phys_backend_claim_release_locked("end stop");
	mutex_unlock(&gsp_phys_session_lock);

	if (release)
		gsp_phys_backend_release_run();
}
