# Vulkan

> **Scope.** How a stock guest Vulkan application runs on the emulated vGPU:
> the guest-side stack, the verbatim submit/completion path on physical GDDR6,
> and the current live status — including full 1080p Vulkan and DXVK-Native
> gaming (GZDoom Vulkan and Half-Life 2). The shared host machinery is on
> [`Graphics-Execution.md`](Graphics-Execution.md); the CUDA compute chain is
> on [`Execution-Frontier.md`](Execution-Frontier.md). Canonical sources:
> [`../docs/04-implementation/04-real-render-walls.md`](../docs/04-implementation/04-real-render-walls.md)
> and
> [`../docs/04-implementation/05-graphics-execution-plan.md`](../docs/04-implementation/05-graphics-execution-plan.md);
> the docs tree wins on disagreement.

Status: 2026-12-05, tree `master` (coherent host PMA GDDR6 VRAM, P0 boost
clocks, verbatim GR/CE execution). Tags: `[live]` observed with the stock guest
driver; `[wip]` partial; `[wall]` current blocker; `[target]` defined success
state.

## 1. The guest Vulkan stack

A Vulkan application loads the **loader** (`libvulkan.so`), which dispatches to
an **installable client driver (ICD)** — for NVIDIA GPUs, the NVIDIA Vulkan
driver. On Linux, Vulkan compute does not require an X server; the display
path does (through `nvidia-modeset`/DRM for presentation). The kernel-side
requirements are the same as CUDA's: `nvidia.ko`, the GSP client, channels,
memory objects and fences.

At device creation the driver also walks the **display/modeset device**
allocation path (the `ALLOC_DEVICE` class family) — on a vGPU-style device the
driver expects the host to provide those display classes, which the emulation
must answer for `vkCreateDevice` to succeed. Past that gate, the driver
behaves much like the compute stack: memory types through its VidHeap classes,
queues as channels, and work as method streams.

## 2. The submit and completion path (observed)

```mermaid
sequenceDiagram
  participant App as Guest app
  participant ICD as NVIDIA Vulkan driver
  participant KMD as nvidia.ko + GSP client
  participant VG as vgsp.ko emulation
  participant GPU as Physical GPU (GR/CE)
  App->>ICD: record command buffer, then vkQueueSubmit(fence)
  ICD->>KMD: push buffer + GPFIFO entry + doorbell
  KMD-->>VG: method stream (compute C5C0 shape + copy shapes)
  VG->>VG: capture the section, translate to a vendor launch,<br/>relocate operands into reachable shadow pages
  VG->>GPU: submit on a real channel (launch descriptor install)
  GPU-->>VG: engine-authored release
  VG-->>KMD: completion relay (MSI-X + poller)
  KMD-->>App: fence released, vkWaitForFences returns
  App->>App: reuse buffers, read back the frame
```

```text
app: vkQueueSubmit(fence)
  -> NVIDIA driver: push buffer + GPFIFO entry + doorbell
  -> vgsp.ko: capture section, translate to a vendor launch,
     relocate operands into shadow pages, submit on a real channel
  -> physical GPU: front-end fetch, engine executes, authors release
  -> vgsp.ko: completion relay (MSI-X + poller) back to the guest
  -> app: fence releases; frame readback proceeds
ASCII fallback above; the sequence shows one queue submit end to end.
```

Two mechanics make this work today: the emulation decodes the driver's
compute-dispatch shape — a **direct method stream** (object bind, window runs,
code runs, a subchannel data-port stream) with **no inline launch descriptor**
— and *translates* it into a launch the real engine accepts, and it derives
the submit's release groups from the driver's own push words so the fence
value is released when the engine completes (the "fence fold": the pre-built
GPFIFO continuation beyond the put pointer is swept and the submit's release
groups are applied forward-only).

## 3. Status on the emulated vGPU (2026-12-05)

| Item | State |
|---|---|
| `vkCreateDevice` on the emulated vGPU (Vulkan `1.4.303`, stock `570.144`) | `[live]` |
| Full pipeline: instance, device, GDDR6 allocation, images/views/buffers/shaders, descriptors, command buffers, fences, WSI presentation | `[live]` |
| Verbatim GR0/CE hardware execution + coherent physical GDDR6 PMA VRAM + P0 boost clocks | `[live]` |
| Full 1080p 3D Vulkan rendering — GZDoom Vulkan (`~89 fps` @ `1920x1080`) | `[live]` |
| DXVK-Native (D3D9Ex → Vulkan `1.4.303`) — **Half-Life 2** live City 17 gameplay at **93–114 FPS** (`1920x1080`, zero faults) | `[live]` |
| Multi-host / multi-GPU architecture Vulkan CTS validation | `[planned]` |

## 4. How the verbatim Vulkan path works

Early prototypes translated individual compute dispatches and ran into shader
delivery and page-table walls (the historical black-frame stage). The live
architecture replaces per-dispatch translation with **verbatim execution**:

1. **8 GiB VAS mirror with fast-skip PDB walks** — guest GMMU page tables
   (2 MiB and 64 KiB pages) are mirrored onto host hardware VAS channels,
   mapping shader/program pages, descriptors, textures, and render targets at
   their native guest virtual addresses.
2. **Coherent host PMA GDDR6 VRAM** — guest VIDMEM allocations are backed by
   real physical GDDR6 on the host GPU (with `VOLATILE=1` on SYSMEM PTEs and
   `bDisableCompbitBacking=1`), giving Vulkan and DXVK native device-local
   bandwidth without CPU-side surface readback.
3. **28 GR0 / 32 CE hardware lanes with method sanitization** — guest push
   streams replay directly on real hardware channels with safety guards (such
   as sanitizing host-unsafe `NV902D` Z-clear / privileged methods and
   matching USERD/display synchronization) while engine-authored releases wake
   guest fences cleanly.

## 5. Scope and open work

* Proven on the reference TU104 host (RTX 2080 SUPER Mobile / Max-Q, stock
  Linux NVIDIA `570.144`, `-vga none`) with both native Vulkan (GZDoom) and
  DXVK-Native (Half-Life 2).
* Broader Vulkan CTS coverage, ray-tracing/mesh-shader extensions, multi-VM
  simultaneous 3D isolation, and Windows WDDM Vulkan guests remain open.

## 6. Related pages

* [`Graphics-Execution.md`](Graphics-Execution.md) — the shared lanes, the
  `0xC597` graphics stream and the ranked walls.
* [`OpenGL.md`](OpenGL.md) — the GL path through the X server.
* [`DirectX.md`](DirectX.md) — the Windows/DirectX target.
* [`CUDA-Userspace-Driver.md`](CUDA-Userspace-Driver.md) — the userspace
  driver model the Vulkan ICD mirrors in structure.
* [`Introduction-to-GMMU.md`](Introduction-to-GMMU.md) — translation and the
  engines.
* [`../docs/04-implementation/04-real-render-walls.md`](../docs/04-implementation/04-real-render-walls.md) —
  the measured wall ledger, with every experiment and its verdict.
