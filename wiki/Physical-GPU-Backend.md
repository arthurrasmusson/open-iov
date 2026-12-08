# Physical GPU Backend and Guest Wiring

> **How `vgsp.ko` owns physical silicon, boots real GSP firmware, unlocks full
> P0 boost clocks and physical GDDR6 / 0FB unified memory, and hands the GPU
> cleanly back to the stock host `nvidia` driver on unload.** Canonical
> sources: [`../docs/03-architecture/08-physical-gpu-integration.md`](../docs/03-architecture/08-physical-gpu-integration.md)
> and [`../docs/03-architecture/11-physical-backend-guest-wiring.md`](../docs/03-architecture/11-physical-backend-guest-wiring.md).

Status: **2026-12-08 (`master @ a224386c`)**; `[live]` across both **x86_64
Turing (`TU104`, `570.144`)** and **aarch64 Blackwell (`DGX Spark GB10`,
`580.178.04`/`580.196.07`)**.

---

## 1. Why Option (D): Module-Owned Real GSP-RM - Was Chosen

Open-IOV's constraints forbid patching the host `nvidia` driver, shipping a
proprietary host daemon, or emulating compute in software. Because the
distribution host NVIDIA driver exports no callable kernel-context RM
submission API (only peer-memory pinning hooks), `vgsp.ko` implements
**Option (D)**:

> **Claim the physical GPU exclusively while the vGPU service is active, boot
> its signed GSP firmware directly, and act as the host-side GSP-RM client.**

The distribution `nvidia` driver stays installed and 100% unmodified on disk: 
it is simply unbound while `vgsp.ko` runs, and cleanly rebound when `vgsp.ko`
unloads (host display continues undisturbed on an integrated GPU such as Intel
UHD `i915`).

---

## 2. Dual-Architecture Physical Bring-Up Ladder (`[live]`)

| Stage | Turing `TU104` (`x86_64`, Linux `6.8`) | Blackwell `GB10B` (`aarch64`, DGX Spark Linux `7.0`) |
|---|---|---|
| **1. Safe Claim & Power Lock** | Hold platform D0 lock across GPU + companions + root port (`gsp_phys_gpu.c`; never cycle power rails: `gsp_phys_repower=0`); unbind stock `nvidia` | Ensure `power/control=on` on `000f:00:00.0` & `000f:01:00.0`; unbind stock `nvidia` |
| **2. Firmware Staging** | Load stock `nvidia/570.144` GSP image (`gsp_tu10x.bin`), validate ELF & signature | Load stock `nvidia/580.178.04/gsp_ga10x.bin` (`.fwsignature_gb20y`) + `gb20b_boot_bundle.bin` |
| **3. Real GSP Boot** | FWSEC → FRTS → SEC2 Booter Load → RISC-V Start → CPU Sequencer (`0x1002`) → `GSP_INIT_DONE` (`0x1001`) | SEC2 EMEM COT v2 (`NVDM_TYPE_COT 0x14`) → 0FB sysmem WPR2 (133 MiB heap) → GSP-FMC → `GSP_INIT_DONE` |
| **4. Clocks & Golden Context** | `PERF_BOOST_SET_2X` (`0x20800a9a`, `CMD_MAX`) unlocks **P0 boost clocks** (with `CLEAR` on teardown) | Tegra BPMP Fmax clocks (`9f1a48c4`) + `CONTINUATION_RECORD` `0x2080e0af` GPC lock (`2418..3003 MHz`) + **eager golden GR0 init** right after `GSP_INIT_DONE` (prevents GR-ELPG corruption with ELPG intact, `fe1b99cd`) |
| **5. Physical Memory Backing** | **Host PMA Direct GDDR6 Arena (`gsp_phys_gddr6_vram=1`):** lower PMA `[0x04000000, gsp_fw_rsvd_start)` mapped via dedicated migration CE (slot 31) with fail-closed 4 KiB round-trip self-test, 64 KiB residency state machine, L2-cacheable PTEs (`300.6 GB/s` D2D) | **0FB Coherent Unified LPDDR5X:** 2 MiB THP guest RAM mapped via ARM SMMUv3 `dma_map_sgtable()` into 5-level `PD0.big` 2 MiB huge-leaf PTEs up to **128 GiB** (`nvidia-vgpu-gb10-128g`) |
| **6. Verbatim Execution** | 28 GR0 + 32 CE physical lanes, shared host TSG + ContextShare, `NV902D` Z-clear guard, Turing sparse PTEs | 28 GR0 + 32 CE physical lanes, **64-deep GPFIFO pipelining** (`l2flush=0`), Blackwell `CA6F` tail-sem wrap, hardware non-stall IRQ wakeup |
| **7. Clean Release & Rebind** | `UNLOADING_GUEST_DRIVER` suspends GSP-RM in **229 ms** (`MAILBOX0 = 0x80000000`, `WPR2` down), rebinds stock `nvidia` cleanly | `UNLOADING_GUEST_DRIVER` suspends GSP-RM in **11 ms** (`MAILBOX0 = 0x80000000`, `WPR2` down), rebinds stock `nvidia 580.178.04` cleanly |

---

## 3. Platform Safety & Fail-Closed Discipline

Operational hard rules enforced in [`../docs/eng-ops.md`](../docs/eng-ops.md)
(Part II):

* **Never cycle board power rails (`gsp_phys_repower=0`):** On laptop/muxless
  platforms where ACPI owns the board power domain, dropping D0 during
  unbind/rebind can hard-freeze the host. The D0 lock holds all companion
  functions active across the entire ownership window.
* **Fail-closed teardown:** Any failed mutating backend operation parks the
  device in a locked fail-safe without auto-retrying.
* **Supervised cycles & clean-release audit:** Every live physical cycle
  verifies `WPR2` down (`WPR2_LO=0x1ffffe00 WPR2_HI=0x0`), zero leaked QEMU
  processes or mdevs, `/dev/shm` clean, and healthy host `nvidia-smi` after
  `rmmod vgsp`.

---

## 4. Related Pages

* [`GSP-and-GSP-RM.md`](GSP-and-GSP-RM.md): dual-mode GSP-RM boot & RPC sequence diagram.
* [`Execution-Plane.md`](Execution-Plane.md): verbatim execution lanes, pinned hot paths, and VAS mirror.
* [`Host-Module.md`](Host-Module.md): internal threads, lock DAG, and module parameters.
* [`Install-and-First-Run.md`](Install-and-First-Run.md): supervised claim, guest launch, and clean teardown commands.
