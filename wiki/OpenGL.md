# OpenGL

> **How stock guest OpenGL 4.6 / GLX / EGL applications run at full hardware
> speed on `vgsp.ko`: across both Turing (`TU104`) and Blackwell (`DGX Spark
> GB10`).** Shared graphics pipeline: [`Graphics-Execution.md`](Graphics-Execution.md).

Status: **2026-12-08 (`master @ a224386c`)**; `[live]` across **x86_64 Turing
(`570.144`)** and **aarch64 Blackwell (`580.196.07`)** with strict `-vga none`
(zero software rendering).

---

## 1. The Unmodified Guest OpenGL Stack

```text
OpenGL / GLX / EGL Application (GZDoom, glmark2, XFCE compositor)
  -> libGL / libGLX_nvidia / libEGL_nvidia + libnvidia-glcore (stock NVIDIA)
  -> ioctls + mmaps -> stock nvidia.ko & nvidia-modeset.ko (NvKms)
  -> Xorg + stock NVIDIA DDX (screens, drawables, presents)
  -> vgsp.ko Verbatim Execution Plane (28 GR0 + 32 CE physical hardware lanes)
```

Both direct-rendering GLX clients (`0xbeef0100` GR + `0xbeef0101`/`0xbeef0102`
CE channels) and Xorg DDX channels (`0x1000014`) execute **verbatim** on
physical GR0 and CE engines against mirrored host VASes backed by physical
GDDR6 (Turing) or coherent 0FB unified LPDDR5X (Blackwell GB10).

---

## 2. Verified Live Status (2026-12-08)

| Platform & Workload | Verified Result | Notes |
|---|---|---|
| **Turing `TU104`** (RTX 2080 SUPER Max-Q, 2 GiB vGPU, stock `570.144`, `1920×1080`) | **DOOM (GZDoom OpenGL 4.6):** **~244 FPS** fullscreen (`4 ms/frame`) | Physical Host PMA GDDR6 (`bDisableCompbitBacking=1`), P0 boost, `bar1_mmu=1`, zero faults |
| **Turing `TU104`** (XFCE `1920×1080` + windowed `1280×720` GZDoom) | **94.23 FPS mean** (`p50=9 ms`, `p95=16 ms`), zero-copy BAR1 capture **60.00 FPS** (`0/1800` black frames) | Same-boot OpenGL 4.6 + CUDA 12.8 coexistence verified (`coexist5` / `showcase2` / `vllm36`) |
| **Blackwell `GB10`** (DGX Spark `aarch64`, Linux `7.0`, stock `580.196.07`) | **`glmark2 1280×720`:** **Score 1,556** (`shading:phong` **3,139 FPS**, `build` **2,579 FPS**, `bump` **2,544 FPS**, `jellyfish` **587 FPS**, `refract` **371 FPS**, `terrain` **124 FPS**) | Headless NVIDIA Xorg `:1`, eager golden GR0 (ELPG intact), `CA6F` tail-sem ring wrap, `0` faults |
| **Blackwell `GB10`**: Programmable Pipeline Verification | **Geometry Shaders** (`vs=3, gs=1, fs=4096`) & **`GL_NV_mesh_shader`** (`ms=1, fs=4096`) **PASS** | Exact RGB pixel verification + 385 FPS concurrent with Vulkan `vkcube` & PyTorch |

---

## 3. Key Host Mechanisms Enabling Full-Speed OpenGL

1. **Demand-Paged BAR1 GMMU (`kernel/bar1_mmu.c`):** Resolves guest BAR1 CPU
   mappings on Turing without black pixels or SPH faults, and exports read-only
   `gsp-phys-bar1` for zero-copy 1080p60 host capture.
2. **Physical GDDR6 3D Surface Routing (`ed723114`):** Advertising
   `bDisableCompbitBacking=1` routes guest OpenGL color/depth surfaces directly
   into physical GDDR6 (`300.6 GB/s`) rather than PCIe SYSMEM.
3. **`GF100_DISP_SW` (`0x9072`) Clean Rejection (`266af2cc`):** Returning
   `NV_ERR_NOT_SUPPORTED` in both `status` and `rpc_result` stops GL/DDX
   swapchains from emitting unhandled subch-6 software VBlank methods.
4. **Blackwell Eager Golden GR0 + 0FB VAS Isolation (`fe1b99cd`, `2d46579a`):**
   Prevents GR-ELPG corruption of idle PGRAPH state on GB10 and isolates 0FB
   Xorg/GL VASes from UVM semaphore lookups so OpenGL and CUDA coexist cleanly.

---

## 4. Open Work

* Concurrent multi-VM OpenGL rendering with fair-share scheduling and VRAM quotas (M-GL5).
* Broad OpenGL CTS coverage and Wayland compositor testing across host/guest stacks.

## 5. Related Pages

* [`Graphics-Execution.md`](Graphics-Execution.md) · [`Vulkan.md`](Vulkan.md) · [`Virtual-Display.md`](Virtual-Display.md) · [`Performance.md`](Performance.md)
