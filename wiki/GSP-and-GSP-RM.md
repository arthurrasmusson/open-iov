# GSP and GSP-RM

> **The firmware interface that makes clean-room NVIDIA GPU virtualization
> possible.** Since Turing, NVIDIA's driver manages the GPU by talking to
> RISC-V **GPU System Processor (GSP)** firmware (`GSP-RM`) over shared-memory
> message queues. Open-IOV operates in **dual mode**: emulating GSP-RM as a
> server toward each guest VM while acting as a real GSP-RM client toward the
> host physical GPU across both **Turing (`570.144`)** and **Blackwell GB10
> (`580.178.04`/`580.196.07`)**. Canonical source:
> [`../docs/03-architecture/03-gsp-and-gsp-rm.md`](../docs/03-architecture/03-gsp-and-gsp-rm.md).

Status: **2026-12-08 (`master @ a224386c`)**.

![Open-IOV Dual-Mode GSP-RM Control Plane: Emulated Server and Physical Client](diagrams/rendered/Open-IOV-GSP-Dual-Mode-Protocol.png)

---

## 1. What the GSP Does on Bare Metal

The **GSP** is an embedded 64-bit RISC-V microcontroller (`RV64IMAC`) inside
modern NVIDIA GPUs running signed firmware that hosts **GSP-RM**: NVIDIA's
Resource Manager (RMCore object tree, RM API, `resserv` handle server, GMMU
setup, engine scheduling/runlists, interrupt routing, and power/clock
management).

Instead of programming GPU registers directly for initialization and resource
management, stock `nvidia.ko` boots the GSP and becomes an **RM client**
issuing structured RPCs over non-contiguous system-memory rings (`cmdq` and
`statq`). That compact, observable RPC boundary is why Open-IOV can keep guest
drivers, host drivers, firmware, and hypervisors 100% unmodified.

---

## 2. Two Supported Boot Architectures (Observed Vendor-Internal Protocols)

> **Stability note:** Boot sequences, register offsets, and RPC wire layouts
> below are **observed on dated stock driver/firmware releases**: not
> vendor-documented stable interfaces guaranteed across future generations.

| Stage | Turing `TU104` (Observed `570.144`, `x86_64`) | Blackwell `GB10B` (Observed `580.178.04`/`580.196.07`, `aarch64`) |
|---|---|---|
| **WPR2 Location** | Protected region carved in discrete GDDR6 VRAM | Protected region in coherent 0FB unified sysmem (`gsp_fw_heap_size = 133 MiB`) |
| **Root-of-Trust Handshake** | `FWSEC` signature verification + FRTS → `SEC2` Booter Load (`MAILBOX0 = 0`) → RISC-V active (`RISCV_STATUS = 0x35`) | **SEC2 EMEM COT v2:** single MCTP+NVDM `NVDM_TYPE_COT (0x14)` packet (`sig=384 B`, `pkey=384 B`, `hash384=48 B`) via `NV_PSEC_EMEMC/D (0x840ac0/0x840ac4)` → `.fwsignature_gb20y` → `GSP-FMC` |
| **Init Ready** | CPU Sequencer (`0x1002`) → `GSP_INIT_DONE` (`0x1001`) | `GSP_INIT_DONE` (`0x1001`) → eager golden GR0 init inside `gsp_phys_backend_static_probe()` (prevents GR-ELPG corruption with ELPG intact, `fe1b99cd`) |
| **Clean Suspend & Host Rebind** | `UNLOADING_GUEST_DRIVER` (fn `47`) → `MAILBOX0 = 0x80000000` in **229 ms**, `WPR2` down | `UNLOADING_GUEST_DRIVER` (fn `47`) → `MAILBOX0 = 0x80000000` in **11 ms**, `WPR2` down |

---

## 3. Message Queues, `CONTINUATION_RECORD`, and Pinned `cmdq`

GSP-RM's transport is a pair of non-contiguous 4 KiB-paged system-memory rings
(`cmdq` guest→GSP, `statq` GSP→guest) described by a queue page table:

* **Pinned `cmd_queue` Header (`e2cb8671`):** `vgsp.ko` pins the guest `cmdq`
  header page (`cmd_hdr_page`), dropping `gsp_rm_read_buf()` `vfio_dma_rw()`
  traffic from `51,257 -> 0` calls during prefill.
* **Multi-Frame `CONTINUATION_RECORD` (fn `71`, `0e1b9619`, `b166cf74`, `e2cb8671`):**
  Payloads exceeding a single 64 KiB RPC frame span continuation records.
  On NVIDIA `580.x`, guest continuation frames increment `sequence++` per frame,
  while physical host multi-frame RPCs require `rpc_sequence = tx_seq_num`
  (fixing `0x2080e0af` GPC clock locking from `rpc_result=0x3f` to `status=0x0`).
* **Status-Ring Reply Headroom (`ed723114`):** Reserves `24` slots of the
  63-slot `statq` exclusively for synchronous RPC replies so high-rate async
  events cannot overwrite or starve `nvidia-smi` / RM calls.
* **Key Observed RPC Functions:** `SET_GUEST_SYSTEM_INFO` (`1`), `FREE` (`10`),
  `UNLOADING_GUEST_DRIVER` (`47`), `GET_GSP_STATIC_INFO` (`65`),
  `UPDATE_BAR_PDE` (`70`), `CONTINUATION_RECORD` (`71`), `GSP_SET_SYSTEM_INFO`
  (`72`), `SET_REGISTRY` (`73`), `GSP_RM_CONTROL` (`76`), `GSP_RM_ALLOC` (`103`).

---

## 4. Dual-Mode Operation: Emulated Server + Physical Client

1. **Toward Each Guest VM (`gsp_emulation.c`, `gsp_rm_emulation.c`):**
   `vgsp.ko` presents an emulated GSP-RM server. It answers boot stage polls,
   synthesizes/seeds static config, filters host-only controls (blocking slow
   `0x2080a6xx` PMGR polls and host carveout `0x20801360` on GB10B; setting
   `bDisableCompbitBacking=1` on TU104; returning `NV_ERR_NOT_SUPPORTED` for
   `GF100_DISP_SW` `0x9072`), tracks VAS/TSG/ContextShare/channel handles, and
   delivers MSI-X events.
2. **Toward Physical Silicon (`gsp_phys_booter.c`, `gsp_phys_gpu.c`):**
   `vgsp.ko` boots the real GPU's signed firmware, becomes a host-side RM
   client, locks P0 boost clocks (`PERF_BOOST_SET_2X` / Tegra BPMP +
   `0x2080e0af`), allocates real hardware GR0/CE channels and host VASes, and
   suspends GSP-RM cleanly on `rmmod vgsp`.

---

## 5. Related Pages

* [`Driver-Lifecycle-Field-Guide.md`](Driver-Lifecycle-Field-Guide.md): observed init sequence with real control IDs.
* [`Physical-GPU-Backend.md`](Physical-GPU-Backend.md): physical ownership, D0 power lock, and clean hand-back.
* [`GSP-570.144W-Firmware-Analysis.md`](GSP-570.144W-Firmware-Analysis.md) & [`Address-Reference.md`](Address-Reference.md): firmware decompilation record.
* [`Riscv-GSP-RM-Debugger.md`](Riscv-GSP-RM-Debugger.md): host-side RISC-V firmware workbench.
