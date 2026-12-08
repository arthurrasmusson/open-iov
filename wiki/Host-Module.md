# The Host Module (`vgsp.ko`)

> **Inside the single standalone Linux kernel module that implements Open-IOV.**
> Covers the source map, virtual PCIe device, demand-paged BAR1 GMMU, coherent
> Host PMA GDDR6 / 0FB unified memory, internal kernel threads and scheduling
> cadences, strict acyclic lock DAG, Linux `7.0` `mdev_compat.c`, and debug
> controls. Canonical sources:
> [`../docs/03-architecture/06-host-module-and-hybrid-model.md`](../docs/03-architecture/06-host-module-and-hybrid-model.md)
> and [`../docs/03-architecture/10-interaction-and-scheduling.md`](../docs/03-architecture/10-interaction-and-scheduling.md).

Status: **2026-12-08 (`master @ a224386c`)**.

![vgsp.ko Internal Concurrency, Scheduling Cadences and Acyclic Lock Architecture](diagrams/rendered/Open-IOV-Internal-Scheduling-and-Threads.png)

---

## 1. Source Code Map (`kernel/`)

| Module File(s) | Subsystem | Key Responsibilities |
|---|---|---|
| `main.c`, `ioctl.c`, `bar_init.c` | VFIO / mdev parent & PCI config | Registers mdev types (`nvidia-vgpu-turing-{2g,4g}`, `nvidia-vgpu-gb10-{4g,8g,16g,128g}`), PCI config space (TU104 & GB10B capabilities), VFIO region/IRQ UAPI |
| `mdev_compat.c`, `include/mdev_compat.h`, `include/vgsp_compat.h` | Linux 7.0 & `aarch64` compatibility | Self-contained `mdev` bus/sysfs shim compiled automatically when `!IS_ENABLED(CONFIG_VFIO_MDEV)` (DGX Spark Linux 7.0), with `-EBUSY` guard on active VFIO fds |
| `bar_emulation.c`, `irq.c` | Virtual BAR0/3 & MSI-X | Trapped BAR0 registers, doorbells, GB10B `CPU_INTR` W1C/W1S non-stall IRQs, lockless `eventfd_signal()` MSI-X injection |
| `bar1_mmu.c` | Demand-paged BAR1 GMMU (Turing) | `VM_PFNMAP` `.fault` walker for Turing VER2 BAR1 `PDB3`, `MMU_INVALIDATE` VMA zap, `bar1_epoch` GDDR6 coherence, read-only `/sys/kernel/debug/vgsp/gsp-phys-bar1` `mmap()` |
| `gsp_emulation.c`, `gsp_rm_emulation.c`, `gsp_display_engine.c` | Emulated GSP-RM control plane | Per-mdev `gsp_emu_N` thread, FWSEC/Booter & SEC2 COT v2 boot emulation, pinned `cmdq` header, `CONTINUATION_RECORD` (fn 71), RM controls/objects, `NVA083`/`NVA080` display & KMS |
| `gsp_phys_verbatim.c`, `gsp_sema_service.c` | Verbatim Execution Plane (vEP) | Dedicated `gsp-verbatim` kthread, pinned USERD/GPFIFO/PT caches, 4-level/5-level VAS mirror, 28 GR0 + 32 CE lanes, 64-deep GB10B pipelining, `NV902D` Z-clear guard, `CA6F` wrap, UVM CE bootstrap pump |
| `gsp_phys_gpu.c`, `gsp_phys_boot.c`, `gsp_phys_booter.c`, `gsp_phys_fwsec.c`, `gsp_phys_vbios.c` | Physical GPU backend | Platform D0 power lock, real Turing/Blackwell GSP boot, P0 boost (`PERF_BOOST_SET_2X` / Tegra BPMP + `0x2080e0af`), Host PMA GDDR6 arena, eager GB10B golden GR0, clean suspend/rebind |

---

## 2. Virtual PCIe Device & Memory Architecture

| BAR | Turing TU104 (`x86_64`) | Blackwell GB10B (`aarch64`) |
|---|---|---|
| **BAR0** | `16 MiB` 32-bit trapped MMIO shadow (boot, doorbells, PRAMIN, VBIOS) | `64 MiB` 64-bit prefetchable trapped MMIO (SEC2 EMEM COT v2, bit-30 doorbell, `CPU_INTR` W1C/W1S) |
| **BAR1** | `256 MiB` `VM_PFNMAP` demand-paged BAR1 GMMU (`bar1_mmu.c`) + coherent Host PMA **GDDR6 VRAM** (64 KiB residency blocks, `300.6 GB/s`) | `0FB` unified coherent LPDDR5X (no discrete BAR1 framebuffer; 2 MiB THP guest RAM mapped via ARM SMMUv3 `sg_table` + `PD0.big` huge-leaf PTEs) |
| **MSI-X** | PCIe cap `@ 0x68`, emulated PBA, KVM `irqfd`/`eventfd` | PCIe cap `@ 0xb0`, hardware non-stall IRQ wakeup (`CPU_INTR`) + coalesced RM events |

---

## 3. Internal Threads, Adaptive Scheduling & Lock DAG

Preventing CPU burn, shared SoC TDP starvation, and lock inversions requires
explicit thread separation and strict lock ordering (`kernel/bar1_mmu.c`,
`kernel/gsp_phys_verbatim.c`, commit `a224386c`):

### 3.1 Thread Responsibilities & Backoff Schedules

1. **`gsp_emu_N` (`gsp_emulation.c`, per-mdev control plane):**
   * Polls pinned `cmd_hdr_page` (zero `vfio_dma_rw()` when idle; dropped
     `51,257 -> 0` reads during prefill).
   * Adaptive backoff: tight busy-wait during bursts → `50–150 µs` →
     **`500–1000 µs`** on GB10B after 50 ms idle (`5.3% -> 0.9%` CPU).
   * Calls `gsp_phys_verbatim_*` VAS/channel lifecycle hooks with zero locks
     held; reserves `24` of `63` `statq` slots strictly for synchronous RPC
     replies (`GSPRM_STAT_REPLY_RESERVE=24`).
2. **`gsp-verbatim` (`gsp_phys_verbatim.c`, dedicated data-plane kthread):**
   * Woken locklessly by BAR0 doorbell writes (`verbatim_doorbell_pokes`).
   * Arms a **`100 µs`** busy-spin **only** when a doorbell poke or pumped
     batch occurred (never on idle wakeup); backs off to `25–50 µs` while
     inflight, `40–80 µs` when busy, and **`20 ms`** interruptible wait when
     idle (eliminating a prior 33.5% idle host CPU burn).
   * Coalesces `gsp_phys_status_drain_tick()` and non-3D RM wake events to
     **`10 ms`** on GB10B.
3. **`gsp-sema-svc` (`gsp_sema_service.c`, UVM & bootstrap service):**
   * Drives UVM init CE channels and tracking semaphores (`cond_resched()` while
     actively pumping).
   * Skips legacy linear guest-RAM push scans (`svc_pb_discover` /
     `svc_apply_pushes`) once GB10B verbatim lanes are active (`msleep(10)` idle).
4. **BAR1 Fault Context (`bar1_mmu.c`, guest vCPU trap):**
   * Runs directly in the faulting QEMU/KVM vCPU thread, walks guest Turing
     BAR1 `PDB3`, triggers `gsp_phys_verbatim_fb_require_sysmem_epoch()` if a
     64 KiB block is resident in GDDR6, and inserts the host PFN via
     `vmf_insert_pfn()`.

### 3.2 Strict Acyclic Lock Hierarchy

```text
vfio_iommu_type1.lock  (VFIO DMA: NEVER acquired inside vm_ops->fault or BAR1 locks)
  -> mm->mmap_lock     (Linux mm / pin_user_pages_remote)
       -> vgpu->bar1_mmu_sem (rwsem)
            -> vgpu->bar1_sys_pin_lock / guest_ram_lock / ptl (leaf)
       -> vgpu->bar1_mapping_lock (never nested with bar1_mmu_sem)
            -> mapping->i_mmap_rwsem -> ptl / kvm mmu_lock

Independent Execution Path:
  verbatim_vgpu_rwsem -> verbatim_lock (mutex) -> gsp_phys_booter mutex (10 ms coalesced)
```

---

## 4. Key Runtime Parameters & Observability

Module parameters under `/sys/module/vgsp/parameters/*` and debugfs files under
`/sys/kernel/debug/vgsp/` are **explicitly non-stable bring-up / tuning
surfaces** ([`Interfaces-and-Stability.md`](Interfaces-and-Stability.md)):

| Surface | Role |
|---|---|
| `gsp_phys_gpu`, `gsp_phys_hazard_ack`, `gsp_phys_boot`, `gsp_phys_fw` | Supervised physical GPU claim & firmware selection (`570.144` TU104 / `580.178.04` GB10B) |
| `bar1_mmu` (default `1`), `gsp_phys_gddr6_vram`, `gsp_phys_perf_boost` | Turing demand-paged BAR1 GMMU, Host PMA GDDR6 backing, and P0 boost clocks |
| `gsp_phys_verbatim_gl`, `_ce`, `_cuda`, `_thread`, `_pipeline` | Verbatim GR0/CE/CUDA lane routing, dedicated kthread, and 64-deep GB10B pipelining |
| `gsp_phys_verb_gb10b_huge`, `_pte_mode`, `_l2flush`, `gsp_phys_verb_pte_smart` | GB10B 2 MiB `PD0.big` huge leaves, PTE cache attributes, L2-flush skip, and smart PT sync |
| `/sys/kernel/debug/vgsp/gsp-phys-bar1` | Read-only `mmap()` window for zero-copy 1080p60 virtual-display capture |

---

## 5. Related Pages

* [`Virtual-IO-Internals.md`](Virtual-IO-Internals.md): Linux VFIO / `mdev` / IOMMUFD UAPI underlying `vgsp.ko`.
* [`Execution-Plane.md`](Execution-Plane.md): deep dive into `gsp_phys_verbatim.c`.
* [`Physical-GPU-Backend.md`](Physical-GPU-Backend.md): physical GPU claim, boot, clocks, and clean hand-back.
* [`Developer-Onboarding.md`](Developer-Onboarding.md): kernel coding invariants and build/test commands.
