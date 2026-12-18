# Nova-Core Adoption Debate: Hard Blockers, Firmware Evolution and Performance

> Part 1 of 3 in the [Nova-Core Adoption Debate](Nova-Core-Adoption-Debate.md).
> Covers every **hard technical blocker** in upstream Linux `v7.4-rc7`
> `nova-core`, the critical question of **future physical GSP-RM firmware
> extensibility**, and **hot-path performance / interrupt ownership**.

---

## 1. Hard Blockers Preventing Exclusive `nova-core` Adoption Today (`v7.4-rc7`)

Auditing `torvalds/linux` (`v7.4-rc7`, `drivers/gpu/nova-core/`) proves that
**exclusively** replacing `vgsp.ko`'s physical backend with `nova-core` today is
**strictly impossible without breaking every live Open-IOV workload**:

| # | Hard Blocker in Upstream `nova-core` (`v7.4-rc7`) | Evidence in Upstream Tree | Impact if Standalone Were Dropped Today |
|---|---|---|---|
| **B1** | **No RM Client / Device / Object / Control APIs** | `Documentation/gpu/nova/core/todo.rst` (`Client / Device APIs`: TODO); `api.rs` exposes only `gsp_static_info()`, `spec()`, and `bar1_size()`. | Cannot allocate physical VASes, TSGs, GR0/CE channels, or forward display/RM controls — **0% of CUDA, D3D11/12, OpenGL, or Vulkan runs**. |
| **B2** | **No FIFO, GR Golden Context, CE, or VFN IRQ APIs** | `todo.rst` (`FIFO engine`, `GR engine`, `CE engine`, `VFN IRQ controller`: all TODO). | Verbatim execution plane (`128` GR0 lanes, `32` CE lanes, GDDR6 zero-scrub, WDDM CE promotion) cannot allocate hardware lanes or submit work. |
| **B3** | **No `nova-core.vgsp` Auxiliary Device & No C API Wrapper** | `driver.rs` registers only `"nova-core.nova-drm"` with Rust-only `NovaCoreApi`; `todo.rst` lists `vGPU manager API` and `nova-core C API` as open TODOs. | Out-of-tree or in-tree C VFIO drivers have zero binding surface on stock `v7.4-rc7` without an upstream `nova-core` patch. |
| **B4** | **No Blackwell `GB10B` (`0x2e12` DGX Spark) Support** | `gpu.rs` `define_chipset!` lists `TU102`–`GB207` only; `GB10B` (0FB unified LPDDR5X, ARM SMMUv3, Tegra BPMP clocks) is absent. | Immediately breaks 2× DGX Spark `DeepSeek-V4.1-Flash-1017` (`TP=2`) — one of Open-IOV's two primary validated platforms. |
| **B5** | **SR-IOV / FSP PRC Gate in `vgpu.rs`** | `drivers/gpu/nova-core/vgpu.rs` disables vGPU mode unless `pdev.sriov_get_totalvfs() >= 2` **and** FSP PRC `VgpuMode::Enabled` is active. | Excludes **all consumer GeForce cards** (RTX 2080/3090/5090), which lack SR-IOV VFs and commercial vGPU FSP fuses — directly contradicting Open-IOV's mission ("hardware you own"). |
| **B6** | **Kernel & Rust Floor (`Linux 7.4+`, `CONFIG_RUST=y`)** | Ubuntu 24.04 (`6.8`), EL10 (`6.12`), and DGX OS (`7.0`) ship without `CONFIG_NOVA_CORE` (`CONFIG_RUST` disabled on Ubuntu `6.8` & DGX OS `7.0`). | Breaks all current DKMS `.deb` and EL10 `.rpm` users immediately. |

**Conclusion:** Any proposal that *replaces* `vgsp`'s standalone physical
backend with `nova-core` today is a **Hard No-Go**. Only an **additive
dual-backend** design (`vgsp_phys_backend=auto|standalone|nova-core`) is viable
in 2026–2027.

---

## 2. Future GSP-RM Firmware Evolution: Does `nova-core` Block Us?

This is one of the most consequential architectural questions for Open-IOV:

> **If NVIDIA ships future enhancements or breaking wire-format changes in
> physical GSP-RM firmware (e.g. R620+, new GPU classes, NVENC/NVDEC engines,
> new FSP/SEC2 boot protocols, ECC/FRTS layouts, or new RM controls), does
> depending on `nova-core` block `vGSP` from extending or adapting to them?**

### 2.1 The Structural Tension in `Documentation/gpu/nova/core/guidelines.rst`

Upstream `nova-core` enforces a strict rule:
> *"One main purpose of nova-core is to implement the abstraction around the
> firmware interface of GSP and provide a firmware (version) independent API for
> 2nd level drivers, such as nova-drm or the vGPU manager VFIO driver.
> **Therefore, it is not permitted to leak firmware (version) specifics, through
> the driver API, to 2nd level drivers.**"*

Analyze both consequences of that rule honestly:

1. **Where the rule HELPS `vGSP`:**
   * If NVIDIA changes physical GSP boot descriptors, FWSEC/FSP layouts, or
     internal struct field offsets for `GetGspStaticInfo` / `AllocRoot` /
     `AllocChannel` in firmware `620+` or `650+`, `nova-core` absorbs the
     versioned bindgen structs internally. `vGSP` benefits **without** carrying
     version-specific physical booters.
2. **Where the rule CAN BLOCK or SLOW `vGSP`:**
   * **Unmodeled physical RM controls & engines:** When a guest driver (Windows
     WHQL `621.47`, Linux `620.85.02`, NVENC/NVDEC, or a new CUDA 14 feature)
     needs a physical GSP-RM control or class that `nova-drm` does not use yet
     (for example: `0x20800a01` display static-info bridging, `0x0080200a`
     `SET_ZBC_REFERENCED`, `NV_PDISP` context-DMA instance-memory hashing,
     `PERF_BOOST_SET_2X`, `SKED_REFLECTED` PTE kinds, or NVENC/NVDEC classes),
     **`nova-core`'s opaque API will have no verb for it.**
   * Because `guidelines.rst` forbids leaking raw firmware-versioned RPCs across
     the `nova-core` boundary, `vGSP` **cannot** independently pass through or
     adapt that new physical GSP-RM command until:
     1. A firmware-independent abstraction is designed and reviewed on
        `dri-devel@` for `nova-core` itself;
     2. `nova-core` maintainers accept it (even if `nova-drm` doesn't need it);
     3. It lands across a 9–12 week Linux kernel merge window and reaches
        user distributions!
   * **Compare with Open-IOV's actual R620 & RTX A4000 velocity:** On our
     standalone physical client, we added full R570–R620+ cross-version
     translation, Blackwell `GB10B` 2 MiB huge-leaf splits, WDDM `621.47`
     support, experimental host HDMI display forwarding, and community
     GA104 NVENC/NVDEC bring-up in **days**, not kernel release cycles.

### 2.2 How to Mitigate the Extensibility Risk (If `nova-core` Is Adopted)

If Open-IOV adopts `nova-core` upstream, we MUST negotiate **one of two
architectural escapes** with `nova-core` maintainers during RFC review:
1. A well-scoped, capability-checked **opaque mediated RM control/alloc verb**
   for vGPU managers (with version metadata translated inside `nova-core`), **OR**
2. Retaining a documented **co-maintained vGPU extension module** inside
   `nova-core` (`drivers/gpu/nova-core/vgpu/`) so vGPU-specific physical
   GSP-RM capabilities (P0 boost, display forwarding, NVENC/NVDEC, consumer
   non-SR-IOV slicing) are first-class citizens — not blocked behind `nova-drm`
   priorities.

---

## 3. Execution-Plane Performance, Latency, and Interrupt Ownership

Open-IOV's competitive strength is **near-native silicon execution**:
* `5.0 µs` null kernel launch (`GB10`), `49 µs` small Vulkan job RTT (`GA104`),
  `300+ GB/s` GDDR6 D2D (`TU104`), `39,659 GFLOP/s` 2-VM `GB10`, and
  `2,053–2,999 tok/s` `DeepSeek-V4.1-Flash-1017` prefill.

Three concrete performance hazards must be guarded against under `nova-core`:

1. **Interrupt tree (`GIN`) ownership vs. low-latency non-stall wakeups:**
   * Upstream `nova-core` owns `Tree` (`drivers/gpu/nova-core/irq/interrupt_tree.rs`)
     and the PCI MSI-X vectors.
   * Meanwhile, latency work (such as GB10B non-stall `CPU_INTR` wakeup dropping
     completion latency from `101 ms -> 4.1 ms`, and community PR #4 reading
     `CPU_INTR_LEAF(0)` bit 0 to cut timeline semaphore waits from `4,320 µs ->
     56 µs`) requires **microsecond-latency non-stall interrupt delivery** to the
     2nd-level vGPU driver!
   * If `nova-core` only exposes slow workqueue callbacks or masks non-stall
     leaves for `nova-drm`, guest Vulkan/CUDA latency could regress **10×–50×**
     unless `nova-core` provides a fast hardirq/threaded-IRQ non-stall
     subscription hook.
2. **VRAM (`GpuMm` / `drm_buddy`) allocation granularity & zero-scrub speed:**
   * `vGSP` allocates coarse, contiguous per-mdev VRAM partitions (1–28 GiB)
     and runs hardware Copy Engine zero-scrubbing on teardown (`leaked_words=0`
     in `<20 ms`). `nova-core`'s `GpuMm` (`drm_buddy`) fits coarse slice
     allocation well **provided** `vGSP` receives physical FB offsets directly
     (zero per-draw bounce through `nova-core`) and can issue CE zero-scrubs
     synchronously before releasing a slice back to `GpuMm`.
3. **Doorbell & GMMU hot path must stay direct:**
   * `nova-core` must **never** sit in the per-kick doorbell or per-submission
     GPFIFO/GMMU-mirror hot path. `nova-core` should handle control-plane setup
     (PCI, GSP boot, VRAM slices, hardware lane allocation, teardown), while
     `vgsp` continues writing directly to pinned hardware `USERD`/`GPFIFO`/doorbell
     pages for its allocated lanes.

---

## 4. Hardware, LTS, and Portability Gaps

* **Consumer GPUs vs. SR-IOV cards:** Upstream `nova-core` is initially
  targeting `nova-drm` + NVIDIA's SR-IOV vGPU model (`vgpu.rs`). Consumer
  GeForce cards (RTX 20/30/40/50 series) have **no SR-IOV VFs**; Open-IOV's
  mediated GMMU hypervisor is specifically what unlocks license-free vGPU on
  consumer hardware. Adopting `nova-core` MUST NOT require `VgpuState::Enabled`
  (SR-IOV) to expose `"nova-core.vgsp"`.
* **Multi-hypervisor & OS portability:** Open-IOV targets KVM/QEMU today and
  Xen / Qubes Air / OpenXT / Cloud Hypervisor on the roadmap, plus LTS Linux
  `6.6`–`7.3` via DKMS `.deb`/`.rpm`. Keeping `vgsp_nova_core.c` strictly behind
  `CONFIG_VFIO_VGSP_NOVA_CORE` with `vgsp_phys_backend=auto` guarantees zero
  loss of LTS or portability coverage.

---

Next: **[Part 2 — Strategic Risks, Lost Freedoms, Both Sides & Unknowns](Nova-Core-Debate-Risks-and-Unknowns.md)** ·
Back: **[Nova-Core Adoption Debate Hub](Nova-Core-Adoption-Debate.md)**
