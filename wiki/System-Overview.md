# System Overview

> **What this page is.** The one page to read if you want to understand *how
> Open-IOV works* before diving into any subsystem. Condensed from
> [`../docs/03-architecture/01-system-overview.md`](../docs/03-architecture/01-system-overview.md)
> (with [`../docs/03-architecture/09-full-system-picture.md`](../docs/03-architecture/09-full-system-picture.md)
> and [`../docs/03-architecture/10-interaction-and-scheduling.md`](../docs/03-architecture/10-interaction-and-scheduling.md)
> for the full picture); the docs tree wins on disagreement.

Status: 2026-12-03, tree `vgpu/master @ 3cc887ac` (the 2026-12-03
master tip: host demand-paged BAR1 GMMU, verbatim GL/CE execution, the
60 FPS virtual display and same-boot OpenGL+CUDA coexistence). Tags: `[live]` proven with the
stock guest driver; `[gated]` implemented default-off; `[wip]` partial;
`[wall]` current blocker; `[target]` designed end state.

## 1. The core principle

**Emulate the interface. Pass through the work. Never patch anyone.**

A virtual GPU is a *mediated passthrough* device. The guest must believe it
owns a real NVIDIA GPU with a real GPU System Processor running firmware; the
host must arrange for the guest's work to execute on real hardware, because
emulating compute in software is orders of magnitude too slow to be useful.

```text
EMULATE  (software; the guest expects virtual hardware)
  PCI configuration space, capability structures, power management
  BAR0 register interface (shadow, not the physical GPU's BAR0)
  BAR1 VRAM aperture (guest-visible video memory)
  GSP firmware boot handshake (FWSEC -> booter -> RISCV -> boot complete)
  GSP-RM message queues, RPC transport, resource-manager controls
  event/notification channels; MSI-X injection (via eventfd)

PASS THROUGH  (real hardware; correctness and performance)
  GPU memory: guest VRAM objects backed by real VRAM       [target]
  page tables / GMMU state used by the GPU                 [wip]
  channel execution: guest push buffers on real channels   [wip]
  compute (CUDA) kernel launches on the real engine        [live]
  3D graphics method streams on the real engine            [live]
  rendered 3D pixels (guest readback proven 2026-11-18)    [live]
  window/screen present, video work                        [wip]
  DMA, completion and fault interrupts relayed to the guest
```

The line between the two is the **interface boundary**, and it moves as the
project matures: early work emulates everything the guest can observe; later
work forwards everything that must be fast.

## 2. Layer map

```text
GUEST
  application ── CUDA runtime (libcudart) ─┐
  application ── CUDA driver  (libcuda)   ─┤  userspace: CUDASW stack
  OpenGL/Vulkan ── libGLX/libvulkan ──────┘
        │  ioctls / mmaps
  nvidia.ko (unmodified)  ── RM core, resource server, UVM, modeset/drm
        │  MMIO + DMA + MSI-X   (a virtual PCIe device)
════════╪════════════════════════════════════════════════════════
HYPERVISOR (KVM/QEMU, later Xen/...)  VFIO mdev transport + IOMMU
        │
HOST MODULE  vgsp.ko
  ├─ virtual device: config space, BAR0/BAR1/BAR3 windows, MSI-X
  ├─ emulation core: GSP boot + GSP-RM (RPC msgq, controls, objects, events)
  ├─ memory model: guest RAM access, VA<->PA maps, VRAM backing
  └─ work path: channel/push forwarding to the physical GPU
        │ module-owned device + real GSP session
HOST BACKEND  the GPU's own hardware + GSP firmware, driven by this module
        │     (the distribution nvidia.ko stays unmodified and unbound in
        │      this mode)
        v
REAL HARDWARE (engines, memory, interrupts)
```

The guest never contains Open-IOV code; the host driver is unmodified; the
hypervisor is unmodified. The only new component is `vgsp.ko`.

## 3. How each side works

* **Guest side.** The stock driver performs the GSP boot handshake, sets up
  RPC message queues in guest memory, creates RM objects, programs channels
  and submits work — exactly as on bare metal
  ([`Guest-Stack-and-CUDASW.md`](Guest-Stack-and-CUDASW.md),
  [`CUDA-Userspace-Driver.md`](CUDA-Userspace-Driver.md),
  [`UVM-in-the-Guest.md`](UVM-in-the-Guest.md)).
* **Host module.** `vgsp.ko` is a VFIO mediated-device driver: it registers a
  parent on the physical GPU, exposes virtual GPU types, and each mdev is one
  virtual GPU for one VM. Inside, it presents a plausible Turing-class device
  (config space, BAR shadows, MSI-X), answers the GSP boot handshake and the
  RPC protocol with well-formed replies, and maintains the memory model that
  resolves guest physical addresses to host addresses
  ([`Host-Module.md`](Host-Module.md)).
* **The interface that makes this possible.** Since Turing, the driver's
  management path is not *silicon*, it is *firmware*: the GSP runs a version of
  NVIDIA's Resource Manager and the driver talks to it over shared-memory
  queues with a small RPC protocol. That protocol is small, stable and
  observable — so the project emulates **the firmware's interface** instead of
  emulating a GPU ([`GSP-and-GSP-RM.md`](GSP-and-GSP-RM.md),
  [`../docs/03-architecture/03-gsp-and-gsp-rm.md`](../docs/03-architecture/03-gsp-and-gsp-rm.md)).
* **Execution.** Guest work that must be fast (copies, kernels) is forwarded
  to a real pipeline driven through the module's own GSP-RM session
  ([`Execution-Plane.md`](Execution-Plane.md),
  [`Physical-GPU-Backend.md`](Physical-GPU-Backend.md),
  [`Execution-Frontier.md`](Execution-Frontier.md)).

## 4. Data flows

```text
MMIO from the guest:
  guest nvidia.ko writes BAR0 offset X
    -> KVM exit -> QEMU -> VFIO region write into the mdev
    -> BAR0 shadow state machine (doorbells, VF registers, notify)
    -> may wake the emulation thread

RPC from the guest to "firmware":
  guest writes a command-queue element into a guest-memory msgq
    -> doorbell (BAR0)
    -> emulation thread reads the queue through the hypervisor's guest-RAM
       accessor, parses the element, dispatches the RPC
    -> handler produces a reply element in the status queue
    -> emulation injects an MSI-X interrupt to the guest

Graphics work and display (2026-12-03 path):
  guest GL/CE submissions (verbatim)
    -> host demand-paged BAR1 GMMU translates the guest's BAR1 window on demand
       (Turing VER2 walk, MMU_INVALIDATE zap)
    -> the guest's draws and copies execute verbatim on the physical engines
    -> the rendered frame lands in the guest virtual-display (NVA080) surface
       in BAR1
    -> a host reader mmaps gsp-phys-bar1 read-only, de-tiles the TU104 GOB
       blocks and encodes 1080p60 with Intel VA-API (no glReadPixels)
```

## 5. What runs today

1. Guest boots, enumerates the virtual PCIe device, binds `nvidia.ko`.
2. The GSP boot handshake completes against the emulation.
3. Message queues are set up, versions negotiated, RM initialization
   exchanges complete; object creation, capability queries, vaspaces,
   channels and the engine inventory are answered with well-formed replies
   (a small set of control IDs is special-cased with real values; reply
   fidelity for consumed fields keeps improving).
4. `nvidia-smi -L` enumerates the device; CUDA userspace starts; context
   creation completes; the full driver-API smoke passes (`ALL OK`, 64-byte
   payload round-trips).
5. CE-class copies are forwarded to the physical copy engine (default off)
   with engine-authored semaphore releases and a fault relay. For GR
   (graphics/compute), forwarded guest CUDA launches execute on the engine
   with engine-authored completions relayed to the guest; the direct GL
   client's GR and CE channels submit and retire, and graphics method streams
   execute in three shapes ([`Graphics-Execution.md`](Graphics-Execution.md));
   guest-readable non-black frames were proven 2026-11-18, and since
   2026-12-03 a **real 1080p60 virtual display** presents stock GZDoom
   (94.23 fps mean, captured 60.00 fps, 0/1800 black frames) with OpenGL +
   CUDA 12.8 coexisting in one boot. On the compute side the acceptance
   battery gate is **closed** (2026-11-19): two consecutive clean-boot
   `guest-accept --cuda` runs and a green live `t/03`
   (`VADD n=32768 bad=0`, `STATUS OK`, `EXPECT_CUDA_BATTERY=closed`),
   re-proven in r63 and later rounds; the latest full acceptance run is red
   on the known UVM/GR-wait lottery
   ([`Execution-Frontier.md`](Execution-Frontier.md)).
6. On the graphics side, the emulated display engine serves the modeset push
   buffers and the display notifier/completion (class-aware arm), so
   nvidia-modeset/NvKms registers (`/dev/dri`), X settles and the stock NVIDIA
   GLX path brings up on a good boot (`glxinfo -B` OpenGL 4.6.0 direct; the
   old direct-GL stack measured 0.255 FPS in `glxgears`, r64-r72, now
   history); the X
   DDX waits are fixed (the idle-DMA/ScreenInit, USERD-latch,
   re-probe, kernel-mode-spin and flip-event walls are closed, and X has stayed
   green >10 minutes), the DDX 3D replay executes, captured GL sections now
   execute on the engine, the 2D path is green, the direct-GL ring/USERD
   machinery is hardened, the first non-black GPU-rendered frames and captured
   videos (45.4 s and 50 s) are proven off-screen, and the guest Vulkan
   pipeline runs end to end. The direct-GL submission is fully decoded: no
   client push carries a method-grammar draw header (the work is macro-driven
   — data-block blobs plus small state pushes invoking MME macros), the
   recycled pushes are recovered, and the client's draw-state push opens,
   captures and reaches the engine with the golden MME overlay. The 11-16 wave proved the **host-side draw chain deterministic end to
   end**: the real frame pushes are admitted (a persisted colour-target bind
   from an earlier trusted push, draw markers inside counted method runs, a
   14.8-thousand-word window replayed as 40 chunks, a 128-slot candidate
   ring), the beef draw lane latches a **clean DS** (`DS-FAST2 ...
   ds_after=80000000`, c963) at the live-derived GS attribute map,
   capture-less boots get a **golden 2799-word MME pack**, and
   `MME-CALL-HOLD -> MME-CARRY-FIRE -> MME-PACK-REARM -> MME-SA-REARM` fires
   with the prelude latch kept across the channel recycle. The **late-11-16
   wave crossed the guest submission gap**: an offscreen EGL/GBM shim gives
   GZDoom a real NVIDIA GL context without Xorg/DDX, the real op=4
   `CALL(0)` `0x3800` draw (12068 B at push `0x402f9d8`) is admitted and
   replayed, `CALL(0)` executes its captured macro without trapping (eng89t
   resolves the immediate through client SA[0]/golden and elides
   not-resident calls), and c1027 reached the first DS with real stage data.
   **The GL pixel gate then closed on 2026-11-18** (`b5a68b9a`): the first
   clear/CALL(0)-bearing window is archived and replayed, the engine clear
   stores red on the guest surface, and the client's CE readback follows the
   copy's source VA with a generation-pinned snapshot and a with-the-copy
   fence (the measured ~11 s wait fell to 2.3-7.2 ms). Two consecutive boots
   read `GL_FRAME nonblack=291840 px0=(255,0,0)`, live `t/04` was green on
   that proof and `EXPECT_GL_PIXELS=closed` remains set (re-confirmed by the
   r62b two-boot proof; the latest full run is red on the readback
   pin/copy race). The 2026-11-24/25 wave then closed the partial-MME/DS-poison
   class: the client's captured macro body executes from a resident pack
   (`cb95d43a`), the guest-RAM file layout was corrected to its real 2 GiB
   base, state-window admission makes the real draw windows admit and retire,
   and the synthetic `DRAW_IAB` executes with zero DS fault (vid169). The
   2026-11-26 → 11-29 wave narrowed that frontier: the synthetic store hunt
   was closed by elimination (constant banks, VTG body, position-only shader,
   vertex bind, GS/TCS; 0/900 FBO pages), the white-colour store was
   falsified, the client's own draw path was shown to fault in its program
   page (`fault_et=0xd`), and the era stack (guest 6.8.0-149, 3 GiB map,
   source-rebuilt vid76 module) reproduced 209 guest-page stores while a host
   dump of the resolved 1552x991 scene surface was noise only. The 11-29 wall
   was the **GLX X11 window map/present** (the X server stalls in the DDX
   GPU-channel wait and GZDoom hangs at `Creating window [640x480]`). **The
   2026-12-03 pivot closed it:** the host demand-paged BAR1 GMMU
   (`kernel/bar1_mmu.c`) plus the verbatim GL/CE execution plane
   (`gsp_phys_verbatim_gl=2`, `gsp_phys_verbatim_ce=1`) run the guest's GL and
   copies verbatim, and a read-only `gsp-phys-bar1` `mmap()` captures the
   NVA080 surface zero-copy at 60 fps. Real GZDoom (94.23 fps mean) and DOOM 1
   present on a 1080p60 virtual display, and OpenGL + CUDA 12.8 coexist in one
   boot. The boot lottery (~1/3 good boots on the old DDX path) still limits
   run rate but no longer gates the video
   ([`Virtual-Display.md`](Virtual-Display.md),
   [`Graphics-Execution.md`](Graphics-Execution.md),
   [`OpenGL.md`](OpenGL.md), [`Vulkan.md`](Vulkan.md)).

## 6. Where the detail lives

* [`GSP-and-GSP-RM.md`](GSP-and-GSP-RM.md) — the firmware/RM architecture and
  the transport we emulate.
* [`Host-Module.md`](Host-Module.md) — the module's internals.
* [`Guest-Stack-and-CUDASW.md`](Guest-Stack-and-CUDASW.md),
  [`CUDA-Userspace-Driver.md`](CUDA-Userspace-Driver.md) — the guest side.
* [`Introduction-to-GMMU.md`](Introduction-to-GMMU.md),
  [`UVM-in-the-Guest.md`](UVM-in-the-Guest.md) — memory and translation.
* [`Execution-Plane.md`](Execution-Plane.md),
  [`Physical-GPU-Backend.md`](Physical-GPU-Backend.md),
  [`Execution-Frontier.md`](Execution-Frontier.md) — work and execution.
* [`Hardware-Software-Matrix.md`](Hardware-Software-Matrix.md) — supported
  combinations and portability.
* [`../docs/03-architecture/01-system-overview.md`](../docs/03-architecture/01-system-overview.md)
  and the rest of the architecture corpus in the repository.
