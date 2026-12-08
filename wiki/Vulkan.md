# Vulkan

> **How stock guest Vulkan 1.4 and DXVK-Native applications execute verbatim on
> physical Turing and Blackwell silicon through `vgsp.ko`.** Shared graphics
> architecture: [`Graphics-Execution.md`](Graphics-Execution.md).

Status: **2026-12-08 (`master @ a224386c`)**; `[live]` on both **x86_64 Turing
(`TU104`, Vulkan `1.4.303`, stock `570.144`)** and **aarch64 Blackwell (`DGX
Spark GB10`, Vulkan `1.4`, stock `580.196.07`)**.

![Verbatim Vulkan 1.4 / DXVK Queue Submit and Fence Completion Sequence](diagrams/rendered/Open-IOV-Vulkan-Submit-Sequence.png)

---

## 1. Guest Stack & Verbatim Submit Path

An unmodified guest Vulkan application loads `libvulkan.so`, which dispatches
to NVIDIA's stock installable client driver (`nvidia_icd.json`). Under our
strict `-vga none` policy, `vulkaninfo --summary` reports **only one discrete
device** (the `vgsp` NVIDIA GPU: zero `llvmpipe` or `virtio` ICDs).

When the guest calls `vkQueueSubmit(cmdBuf, fence)`:
1. The stock ICD appends command buffers to its guest pushbuffer, updates
   `USERD GP_PUT`, and rings a BAR0 channel doorbell.
2. `gsp-verbatim` wakes in `<2 µs`, reads pinned `USERD` (`0.22 µs`) and
   `GPFIFO` (`0.62 µs`), and fast-skip syncs the mirrored host VAS (preserving
   both Turing `VALID=0, VOL=1` and Blackwell `PCF=1` sparse tiles).
3. On Turing Z-kind VASes (`vas->has_z_kind`), `verbatim_patch_2d_zeta_clear()`
   automatically guards unguarded `NV902D` depth-pool clears with `0x02b8=TRUE/FALSE`.
4. Physical GR0 / CE hardware lanes execute shaders, draws, and copies directly
   against coherent physical **Host PMA GDDR6** (Turing, `bDisableCompbitBacking=1`)
   or **0FB unified LPDDR5X** (Blackwell GB10) and write both the guest fence
   semaphore and host tail semaphore.
5. `vgsp.ko` advances the guest ring cursor (`GP_GET` / Blackwell `CA6F`
   tail-sem tracker) and delivers completion wakeups via MSI-X / GB10B hardware
   non-stall IRQs (`CPU_INTR`) so `vkWaitForFences()` returns cleanly with zero
   100 ms poll timeouts.

---

## 2. Verified Live Status (2026-12-08)

| Platform & Workload | Verified Result | Notes |
|---|---|---|
| **Turing `TU104`** (stock `570.144`, `1920×1080`): **GZDoom Vulkan 1.4.303** | **~89 FPS** (`10 ms/frame`) | Physical Host PMA GDDR6, zero faults |
| **Turing `TU104`** (`1920×1080`): **Half-Life 2 (DXVK-Native D3D9Ex → Vulkan)** | **93–114 FPS** live City 17 (`d1_trainstation_01` / `02`) | Sparse PTEs + `NV902D` Z-clear guard + `0xbeea0100` USERD fix; 0 MMU faults, 0 watchdogs |
| **Blackwell `GB10`** (DGX Spark `aarch64`, Linux `7.0`, stock `580.196.07`): **`vkmark 1280×720`** | **Score 1,204** (`effect2d` **1,276 FPS**, `shading` **1,258 FPS**, `texture` **1,236 FPS**, `cube` **1,135 FPS**, `vertex` **1,117 FPS**) | `CA6F` tail-sem ring wrap + eager golden GR0 (ELPG enabled), `faults: seen=0` |
| **Blackwell `GB10`**: **`vkcube` + Triple Coexistence** | **1,000 frames clean** + concurrent OpenGL (`385 FPS`) + PyTorch CUDA Graphs | Zero DeviceLost, zero host faults |

---

## 3. Open Work

* Full Khronos Vulkan CTS test runs across Turing and Blackwell.
* Ray-tracing (`VK_KHR_ray_tracing_pipeline`) extension validation.
* Multi-VM simultaneous Vulkan isolation (M-GL5) and Windows WDDM Vulkan guests.

## 4. Related Pages

* [`Graphics-Execution.md`](Graphics-Execution.md) · [`OpenGL.md`](OpenGL.md) · [`Virtual-Display.md`](Virtual-Display.md) · [`Execution-Plane.md`](Execution-Plane.md)
