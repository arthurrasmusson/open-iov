# Graphics Execution

> **How unmodified OpenGL 4.6, Vulkan 1.4, and DXVK-Native workloads execute on
> physical GPU silicon through `vgsp.ko`: alongside CUDA on the same boot.**
> Canonical historical plans & ledgers:
> [`../docs/04-implementation/05-graphics-execution-plan.md`](../docs/04-implementation/05-graphics-execution-plan.md)
> and [`../docs/04-implementation/04-real-render-walls.md`](../docs/04-implementation/04-real-render-walls.md).

Status: **2026-12-08 (`master @ a224386c`)**; `[live]` across **x86_64 Turing
(`TU104`, `570.144`)** and **aarch64 Blackwell (`DGX Spark GB10`, `580.196.07`)**
with strict `-vga none` anti-fallback verification (zero VirtIO/QXL/`llvmpipe`/
software rendering).

![Open-IOV Graphics Execution and Zero-Copy Virtual Display Pipeline](diagrams/rendered/Open-IOV-Graphics-and-Virtual-Display.png)

---

## 1. What "Real Pixels" Means (Anti-Fallback Discipline)

Every graphics claim in Open-IOV obeys four non-negotiable rules:
1. **Pure `vgsp` (`-vga none`):** Guest `lspci` shows only the `vgsp` NVIDIA
   GPU, `/sys/class/drm` shows only `nvidia`, `glxinfo -B` reports NVIDIA
   hardware OpenGL 4.6, and `vulkaninfo --summary` reports only the discrete
   NVIDIA GPU (all software/VirtIO ICDs removed or blacklisted).
2. **Physical fixed-function & shader execution:** Vertex fetch, primitive
   assembly, rasterization, geometry/mesh/fragment shaders, and ROP writes run
   on physical GR0 silicon.
3. **Zero guest patches:** Stock `libGLX_nvidia`, `libnvidia-glcore`,
   `nvidia_icd.json`, `nvidia.ko`, and `nvidia-modeset.ko` run unmodified.
4. **Coexistence:** OpenGL 4.6, Vulkan 1.4, and CUDA/PyTorch coexist cleanly on
   the same VM boot with zero GPU/MMU faults.

---

## 2. How the Live Verbatim Graphics Architecture Works

Early bring-up prototypes tried to capture and re-synthesize individual 3D draw
windows through a single shared ladder channel. That proved shader/MME contact
but hit diminishing returns on complex swapchains and modern engines. Starting
in December 2026 (`3cc887ac` → `ed723114` → `fe1b99cd` → `a5174935`), Open-IOV
moved all 3D and compute graphics onto the **Verbatim Execution Plane
(`kernel/gsp_phys_verbatim.c`)**:

### 2.1 Turing (`TU104`, `x86_64`, Stock `570.144`)
* **Host Demand-Paged BAR1 GMMU (`kernel/bar1_mmu.c`, `bar1_mmu=1`):**
  Walks the guest's Turing VER2 BAR1 `PDB3` on demand (`VM_PFNMAP`), zaps VMAs
  on `MMU_INVALIDATE`, and fixes `DUAL_PDE_BIG` addressing: permanently
  eliminating black frames and Xorg `seq=17` SPH faults (`0` SPH, `0` faults).
* **Physical Host PMA GDDR6 3D VRAM (`gsp_phys_gddr6_vram=1`, `ed723114`):**
  Setting `bDisableCompbitBacking = 1` in `MEMSYS_GET_STATIC_CONFIG` routes 3D
  color/depth surfaces and textures into uncompressed real physical GDDR6
  (`300.6 GB/s`) instead of falling back to 7.3 GB/s PCIe SYSMEM.
* **28 GR0 + 32 CE Hardware Lanes & Method Sanitization (`ed723114`):**
  * `verbatim_sanitize_kind()` preserves uncompressed Turing kinds
    (`0x00..0x06`, `0x0f`) and remaps compressed kinds `0x08..0x0e`.
  * `verbatim_patch_2d_zeta_clear()` (`NV902D-ZETA-GUARD`) splices `0x02b8`
    (`SET_DST_COLOR_RENDER_TO_ZETA_SURFACE`) around unguarded Vulkan `NV902D`
    depth-pool zero-clears (`0` `2D KIND Violation` or `3D-Z KIND Violation`
    faults across DOOM Vulkan and 30+ Half-Life 2 depth pools).
  * Returning `NV_ERR_NOT_SUPPORTED` for `GF100_DISP_SW` (`0x9072`) prevents
    Xorg/GL/Vulkan swapchain channels from emitting unhandled subch-6 SW VBlank
    methods (`266af2cc`).
  * Turing sparse PTEs (`VALID=0, VOL=1 -> 0x8`) let DXVK/Vulkan sparse
    resources run fault-free (`038e573b`).
* **Zero-Copy 1080p60 Virtual Display:** Host reads `/sys/kernel/debug/vgsp/gsp-phys-bar1`
  via read-only `mmap()`, de-tiles TU104 512 B GOBs, and encodes 1080p60 with
  Intel VA-API (or feeds Looking Glass KVMFR): zero `glReadPixels`
  ([`Virtual-Display.md`](Virtual-Display.md)).

### 2.2 Blackwell (`DGX Spark GB10 / GB20B SM 12.1`, `aarch64`, Stock `580.196.07`)
* **Eager Golden GR0 Context Init (`fe1b99cd`):** Building the golden GR0 image
  immediately after `GSP_INIT_DONE` (at `t < 1 s`) prevents GR-ELPG / TPC-PG
  power gating from corrupting uninitialized PGRAPH/TPCCS/FE state after ~10 s
  idle, keeping ELPG enabled while unlocking full rasterization, geometry
  shaders, and `GL_NV_mesh_shader`.
* **Blackwell `CA6F` Ring-Wrap Tracking (`a5174935`):** Because `0xca6f`
  removed `GPGet` from USERD, tracking ring progress via hardware tail
  semaphores eliminates stalls at entry 4,095 and yields a **50×–64×** 3D
  speedup.
* **Carveout & 0FB Graphics/UVM VAS Isolation (`a5174935`, `2d46579a`,
  `d77255ce`):** Isolates host display carveout queries (`0x20801360`),
  supports `SET_PB_SEGMENT_EXTENDED_BASE` (`op=4`), retains kernel scrubber
  PDBs, and prevents 0FB Xorg/GL/Vulkan mappings from colliding with UVM's
  `0x121000000` semaphore pool, enabling simultaneous OpenGL + Vulkan +
  PyTorch with `faults: seen=0`.

---

## 3. Verified Live Graphics Results (Zero GPU/MMU Faults)

| Platform & Stack | Workload | Verified Measurement |
|---|---|---|
| **Turing `TU104`** (RTX 2080 SUPER Max-Q, 2 GiB vGPU, stock `570.144`, `1920×1080`) | **DOOM (GZDoom OpenGL 4.6)** | **~244 FPS** fullscreen edge-to-edge (`4 ms/frame`) |
| **Turing `TU104`** (`1920×1080`) | **DOOM (GZDoom Vulkan 1.4.303)** | **~89 FPS** fullscreen edge-to-edge (`10 ms/frame`) |
| **Turing `TU104`** (`1920×1080`) | **Half-Life 2 (DXVK-Native D3D9Ex → Vulkan)** | **93–114 FPS** live City 17 gameplay (`0` faults) |
| **Turing `TU104`** (`1920×1080@60`) | **Zero-Copy BAR1 Capture + Coexistence** | **60.00 FPS** capture, `0/17,323` black frames, coexisting with 15/15 CUDA + PyTorch + vLLM |
| **Blackwell `GB10`** (DGX Spark `aarch64`, Linux `7.0`, stock `580.196.07`) | **OpenGL 4.6 (`glmark2 1280×720`)** | **Score 1,556** (`shading:phong` **3,139 FPS**, `build` **2,579 FPS**, `bump` **2,544 FPS**, `jellyfish` **587 FPS**; Geometry + `GL_NV_mesh_shader` PASS) |
| **Blackwell `GB10`** (`1280×720`) | **Vulkan 1.4 (`vkmark` + `vkcube`)** | **Score 1,204** (`effect2d` **1,276 FPS**, `shading` **1,258 FPS**, `texture` **1,236 FPS**; `vkcube` 1,000 frames) |
| **Blackwell `GB10`** (Concurrent) | **Simultaneous Triple Coexistence** | OpenGL `jellyfish` (**385 FPS**) + Vulkan `vkcube` + PyTorch CUDA Graphs concurrently, `faults: seen=0` |

---

## 4. Evolution & Key Resolved Historical Walls (Summary)

| Era | Historical Wall | How It Was Permanently Solved |
|---|---|---|
| **Nov 2026** | Xorg DDX DMA timeouts, `modeNum` parity, single-slot MME macro pack & synthetic `DRAW_IAB` zero-stores | Superseded cleanly on 2026-12-03 by host demand-paged BAR1 GMMU (`bar1_mmu.c`) + verbatim GL/CE execution (`3cc887ac`) |
| **Dec 3, 2026** | 12–55 ms `wait_us` quantization & 2.38 s mid-video rebuild freezes | Skipped idle async-CE BAR1 scans under `verbatim_lock` (`3cad7fa5`) and widened verbatim-busy deferral (`9268b57a`) → 94+ FPS GZDoom on 1080p60 |
| **Dec 4–5, 2026** | 3D fallback to PCIe SYSMEM (78/26 FPS), Vulkan `2D KIND Violation`, HL2 `0xbeea0100` USERD double-offset, `GF100_DISP_SW` SW methods | `bDisableCompbitBacking=1` physical GDDR6 routing, `NV902D` Z-clear guard, `hUserdMemory != 0` slotting fix, `0x9072` `NV_ERR_NOT_SUPPORTED` (`266af2cc`, `ed723114`) → 244 FPS GL / 114 FPS HL2 |
| **Dec 6–7, 2026** | GB10B 0-fragment rasterizer stall (GR-ELPG after 10 s idle), `CA6F` wrap stall at entry 4095, 0FB Xorg/UVM VAS collision | Eager golden GR0 init (`fe1b99cd`), tail-sem `CA6F` wrap tracking (`a5174935`), 0FB graphics VAS isolation (`2d46579a`, `d77255ce`) → `glmark2` 1,556 / `vkmark` 1,204 |

---

## 5. Open Graphics Frontiers

* **Multi-VM concurrent 3D isolation (M-GL5):** Two simultaneous VMs rendering
  independent 3D workloads with hard VRAM quotas and fair-share frame pacing.
* **Conformance & features:** Broad OpenGL / Vulkan CTS sweeps, ray-tracing
  extensions, and NVENC/NVDEC video engines.
* **Windows WDDM & DirectX 11/12:** Unmodified `nvlddmkm.sys` bring-up
  ([`DirectX.md`](DirectX.md)).

## 6. Related Pages

* [`OpenGL.md`](OpenGL.md) · [`Vulkan.md`](Vulkan.md) · [`DirectX.md`](DirectX.md) · [`Virtual-Display.md`](Virtual-Display.md)
* [`Execution-Plane.md`](Execution-Plane.md) · [`Performance.md`](Performance.md)
