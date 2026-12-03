# Project Goals

> **Scope.** What Open-IOV is for, what it is not for, and the dated status of
> each goal. Condensed from
> [`../docs/01-orientation/01-purpose-and-scope.md`](../docs/01-orientation/01-purpose-and-scope.md)
> (mission, scope and success criteria) and
> [`../docs/README.md`](../docs/README.md) (the project front door); the docs
> tree wins on disagreement. The live milestone ladder is on
> [`Project-Status.md`](Project-Status.md), and the current execution detail on
> [`Execution-Frontier.md`](Execution-Frontier.md) and
> [`Graphics-Execution.md`](Graphics-Execution.md).

Status: 2026-12-03, tree `vgpu/master @ 3cc887ac` (the 2026-12-03
master tip: host demand-paged BAR1 GMMU, verbatim GL/CE execution, the
60 FPS virtual display and same-boot OpenGL+CUDA coexistence). Tags: `[live]` working with the
stock guest driver; `[wip]` in progress; `[planned]` designed, not built;
`[target]` bring-up ahead; `[non-goal]` explicitly out of scope.

## 1. Mission

**Make NVIDIA GPUs fully virtualizable, by anyone, for any hypervisor, without
modifying NVIDIA software, firmware or hardware.**

Concretely, Open-IOV builds an independent, maintained IP block that:

* presents a virtual NVIDIA GPU to a guest operating system;
* lets the guest run the **stock NVIDIA driver** (Linux and Windows);
* supports **compute (CUDA)** first, then **3D graphics** and **video**;
* runs on ordinary NVIDIA GPUs already deployed in the field;
* isolates guests from each other and from the host;
* and requires no license key, no proprietary host service, no patched guest
  driver, and no specific hypervisor.

The guiding sentence is: ***Emulate the interface. Pass through the work.
Never patch anyone.***

## 2. The gap it fills

| Approach | Limitation |
|---|---|
| Discrete device assignment (VFIO passthrough) | One GPU per VM; no sharing; fragile on consumer/laptop systems. |
| NVIDIA proprietary vGPU | Requires a license and a vendor host stack; driver-version locked. |
| Software GPU emulation | No real CUDA; no real 3D performance; not usable for AI. |
| Cloud-only inference | Requires an external service; unacceptable for secure edge, offline, or private data. |

Open-IOV occupies the gap: **real GPU acceleration, multiple VMs, stock
drivers, no license.**

## 3. Goals and their status

| Goal | What success looks like | Status (2026-12-03) |
|---|---|---|
| Stock guest driver initialisation | The unmodified driver probes, initialises and enumerates as on bare metal (`nvidia-smi`) | `[live]` — TU104 reference platform |
| Full CUDA driver-API surface | Context creation, allocation, copies, free, destroy complete with correct results | `[live]` — the driver-API smoke prints `ALL OK`; the 64-byte payload round-trips |
| CUDA kernel execution on real hardware | Verified guest kernels execute on the physical GPU, with engine-authored completions waking the guest | `[live]` — vector-add, matrix-multiply and transformer clients green on fresh boots, and the acceptance battery gate is **closed** (2026-11-19, round 59): `VADD n=32768 bad=0` + `STATUS OK` on two consecutive clean-boot `guest-accept --cuda` runs and a green live `t/03` (`EXPECT_CUDA_BATTERY=closed`), re-proven in r63 and later rounds. The passage fixed the CE/GR ring and pool pairing, the GR ctx-init semaphores and payload 2, the init preamble (the host-path SW methods and the `SET_VALID_SPAN_OVERFLOW_AREA` trio were resetting FECS), the inline re-rooter program page, the pa=0 fill/relocate class, and the launch lottery (`36cbfe66` ... `8566a61f`); the TSG engine-inheritance checkpoint was falsified and reverted. The staged-transfer class, the every-boot acceptance campaign and per-guest isolation remain in progress ([`Execution-Frontier.md`](Execution-Frontier.md)). The latest full acceptance run (2026-11-20 19:49Z) is red on the known UVM/GR-wait lottery (`victory_mail rc=1`, 205 s); the gate flag stays closed |
| OpenGL (3D graphics) | Stock guest GL applications render real pixels through the emulated vGPU | `[live]` (measured configuration, 2026-12-03) — a stock guest GZDoom renders real pixels on a **1080p60 virtual display**: MAP01 at **94.23 fps mean**, captured zero-copy from BAR1 at 60.00 fps with 0/1800 black frames; a same-boot showcase runs DOOM 1 E1M1 and then live CUDA 12.8 (`victory_mail rc=0`). The host demand-paged BAR1 GMMU + verbatim GL/CE execution plane made it work with no guest driver change. History: the display/KMS stack and X run, the stock NVIDIA GLX path brings up on a good boot (`glxinfo -B` returns OpenGL 4.6.0 with direct rendering; the current direct-GL stack measures 0.255 FPS in `glxgears`, r64-r72, not the older ~520 FPS figure), the 2D path is green, the DDX 3D replay executes, the X DDX/ScreenInit stability walls are closed (X green >10 minutes), captured GL sections execute on the engine, the direct-GL submission is fully decoded (macro-driven, no classic draw header), the released replay executes `DRAW_IAB` (`mac=0x22`, c788), the DS stage image is authored and live for both vertex slots, and the first non-black GPU-rendered frames plus captured videos (45.4 s and 50 s) are proven off-screen; GZDoom reaches `V_Init`. The 11-16 wave proved the **host-side chain deterministic end to end**: real frame pushes admitted (persisted colour-target bind, draw markers inside counted runs, 40-chunk full-window replay, 128-slot candidate ring), a clean DS on the draw lane (`DS-FAST2 ds_after=80000000`, c963) at the live-derived GS map, a golden 2799-word MME pack on capture-less boots, CALL hold/carry fire/SA re-arm with the latch kept across the channel recycle. The **late-11-16 wave crossed the guest submission gap**: an offscreen EGL/GBM shim gives GZDoom a real NVIDIA GL context without Xorg/DDX (`GL_RENDERER: NVIDIA GeForce RTX 2080 SUPER`, `GL_VERSION: 4.6.0 NVIDIA 570.144`), and the real op=4 `CALL(0)` `0x3800` draw (12068 B at push `0x402f9d8`, slots 44/57/58) is admitted, chunked and replayed; `CALL(0)` executes its captured macro without trapping (eng89t resolves the immediate through client SA[0]/golden and elides not-resident calls), and c1027 reached the first DS with real stage data. **2026-11-18: the pixel gate closed.** The readback follows the client's own copies instead of the macro body: the first clear/CALL(0)-bearing window is archived and replayed, the engine clear stores red on the guest surface, the readback fence is delivered with the copy (11.03-11.05 s measured down to 2.3-7.2 ms), and the CE D2H copy's source VA is adopted as the readback surface. Two consecutive boots read `GL_FRAME nonblack=291840 px0=(255,0,0)` and live `t/04` was green on that proof (`EXPECT_GL_PIXELS=closed`, re-confirmed by the r62b two-boot proof; the latest full acceptance run is red on the readback pin/copy race). Window/screen present is the wall: `glxgears` measures 0.255 FPS on the direct-GL stack (r64-r72). r72b corrected the earlier diagnosis — the PBDMA fetches the direct-GL client-ring launch (`h=0xbeef0100`, `push=0x400108c`, 59580 B) in ~1 ms and the engine writes the channel release; the floor was host-side (a 2.8 s forensic MME spin enabled by debug params, plus a ~2.45 s no-write retirement wait when the window stores 0 pages). r73's beef read-only election cuts the retire wait (1337→12 ms) and r75 mirrors the VTG program image into the win0 shadow (`3f34d58a`); the remaining blockers are the draw's zero stores plus the engine `Illegal Instruction Encoding` fault, and the X/GLX bring-up lottery (a hung GLX client blocks in `poll()` on an unsignalled dma-fence `sync_file`; a DDX channel-idle timeout kills DMA init). The 2026-11-22 wave resolved the one-pDevice buffer/display deadlock by presenting through a guest virtual-display program (deterministic mode parity 15,458/15,458 samples, VBO gate green), removed the emitted-window engine data faults (r1783) and the 4 GiB context-buffer/OOM class (r1784). The 2026-11-24/25 wave closed the partial-MME/DS-poison class: the client's own macro body executes from a resident pack (`cb95d43a`), the guest-RAM file layout was corrected to its real 2 GiB base, state-window admission makes the real draw windows admit and retire, and the synthetic `DRAW_IAB` executes on the physical engine with zero DS fault (vid169). The current wall is the draw's store (`GR-PHASE ... wrote=0`, no `GUEST-WIT` change) and the GL client's completion wait, so no captured frame exists yet. The 2026-11-26 → 11-29 wave narrowed that frontier by elimination: constant banks, the VTG body, a position-only shader, the vertex bind and the GS/TCS stage were exonerated (0/900 FBO pages), the synthetic white-colour store was falsified, and the client's own draw path was shown to fault in its program page (`fault_et=0xd`, Illegal Instruction Encoding). The era stack (guest 6.8.0-149, 3 GiB map, source-rebuilt vid76 module) reproduces 209 `GUEST-WIT` guest-page stores, but the host-read scene surface is noise only. The current wall is the **GLX X11 window map/present**: the X server stalls in the DDX GPU-channel wait on both 151-rebuilt modules and GZDoom hangs at `Creating window [640x480]`; a reboot to host 6.8.0-149 was requested then (superseded by the 12-03 pivot, which works on 6.8.0-151). The boot lottery (~1/3 good boots) remains a throughput limiter, and the latest full acceptance run is red on the readback pin/copy race ([`OpenGL.md`](OpenGL.md), [`Virtual-Display.md`](Virtual-Display.md)) |
| Vulkan | Stock guest Vulkan applications render real pixels | `[wip]` — the pipeline runs end to end (device → command buffer → fence → readback); frames are black — program delivery and program-VA mapping are the frontier ([`Vulkan.md`](Vulkan.md)) |
| Windows guests (DirectX, CUDA) | A stock WDDM driver and stock D3D/CUDA applications run in Windows guests | `[target]` — not started; same emulation target ([`DirectX.md`](DirectX.md)) |
| Video (NVENC/NVDEC) | Encode/decode through the emulated device | `[planned]` |
| Multi-tenant isolation | Multiple VMs on one GPU, isolated by the IOMMU and the device model, with explicit scheduling | `[wip]` — two mediated devices (different emulated VRAM sizes) and two guests coexist; per-guest execution isolation is in progress ([`GMMU-Multi-Tenant-Protection.md`](GMMU-Multi-Tenant-Protection.md)) |
| Hypervisor portability | The same IP block attaches to KVM, Xen, Argo/OpenXT, Qubes OS Air, ... | `[planned]` — the emulation core is hypervisor-independent by construction; KVM/QEMU with VFIO mdev is the reference transport ([`Hardware-Software-Matrix.md`](Hardware-Software-Matrix.md)) |
| Version and hardware portability | New driver, firmware or GPU generations enter by configuration plus measurement | `[wip]` — 570.144/TU104 is the anchor; per-version evidence workflows exist; newer versions are gated work |
| Live migration | A VM migrates with its GPU state | `[planned]` — the protocol analysis is kept for the record ([`Migration-Protocol.md`](Migration-Protocol.md)) |
| Performance | Within an agreed factor of native for the supported cases, with published methodology | `[wip]` — the first measurements are published for the graphics path (2026-12-03): GZDoom MAP01 94.23 fps mean, `p50=9 ms`, `p95=16 ms`; host capture 60.00 fps, `mean_work=2.99 ms`, on the reference RTX 2080 SUPER / TU104 / stock 570.144. These are per-run numbers on one host with their methodology, not a general guarantee ([`Graphics-Execution.md`](Graphics-Execution.md)) |
| Security posture | Isolation survives adversarial review; the device fails closed | `[wip]` — fail-closed design and audit practice; per-tenant execution isolation is in progress ([`../docs/05-operations/01-performance-correctness-security.md`](../docs/05-operations/01-performance-correctness-security.md)) |

## 4. How success is judged

The project evaluates itself on five axes, each with a methodology document
in [`../docs/05-operations/01-performance-correctness-security.md`](../docs/05-operations/01-performance-correctness-security.md):

1. **Initialization** — the driver reaches bare-metal parity through boot,
   probe and initialisation.
2. **Runtime** — the guest runs real work: CUDA kernels with correct results,
   OpenGL/Vulkan rendering, encode/decode; repeated, sustained, resilient.
3. **Interoperability** — no changes anywhere: guest driver, host driver,
   firmware, hypervisor.
4. **Stability** — crash-free under stress: start/stop cycles, VM kill, driver
   reload, suspend/resume, migration.
5. **Performance and security** — within an agreed factor of native, with
   isolation that survives adversarial review.

## 5. Non-goals

* **Replacing bare-metal inference serving.** Continuous batching on
  bare-metal hosts remains the right answer for centralised datacenter
  inference; Open-IOV is for compute that must live *inside* guests.
* **Forking or patching** the NVIDIA driver (guest or host), the GPU firmware,
  or hypervisors to make the device work.
* **Anti-cheat / DRM circumvention.** The project interoperates with
  interfaces and implements **its own** device; it does not counterfeit
  vendor licensing.
* **Emulating GPU instruction execution in software.** Software emulation of
  CUDA kernels is orders of magnitude too slow; work must run on real silicon.

## 6. Related pages

* [`Project-Status.md`](Project-Status.md) — the dated milestone ladder.
* [`Execution-Frontier.md`](Execution-Frontier.md) — the compute execution
  frontier.
* [`Graphics-Execution.md`](Graphics-Execution.md) — the 3D execution
  frontier.
* [`HAAEEP-and-Collaboration.md`](HAAEEP-and-Collaboration.md) — the
  agent-edge use case and collaboration models.
* [`Hardware-Software-Matrix.md`](Hardware-Software-Matrix.md) — the support
  ladder.
* [`../docs/01-orientation/01-purpose-and-scope.md`](../docs/01-orientation/01-purpose-and-scope.md) —
  the canonical purpose-and-scope document.
