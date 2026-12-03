# The Host Module (vgsp.ko)

> **Scope.** The host-side kernel module that presents one virtual
> Turing-class GPU per `mdev` instance: the virtual device, the emulation
> engine, the guest-memory model and the work-forwarding design. Canonical
> source: [`../docs/03-architecture/06-host-module-and-hybrid-model.md`](../docs/03-architecture/06-host-module-and-hybrid-model.md);
> the docs tree wins on disagreement with this page.
>
> Status: 2026-12-03, tree `vgpu/master @ 3cc887ac` (the 2026-12-03
master tip: host demand-paged BAR1 GMMU, verbatim GL/CE execution, the
60 FPS virtual display and same-boot OpenGL+CUDA coexistence). Tags: `[live]` observed with
> the stock guest driver; `[wip]` demonstrated live, being productized;
> `[gated]` implemented default-off behind supervised gates; `[wall]` known
> blocking limit; `[target]` designed, not built; `[planned]` roadmap.

## 1. Role and position

```text
guest VM ── PCIe MMIO / DMA / MSI-X through the hypervisor
   (KVM/QEMU or Xen: VFIO mdev transport, IOMMU)
   │
vgsp.ko: virtual device · emulation core · memory model · work path
   │
physical GPU + GSP firmware, driven by this module (host driver unmodified)
```

The module registers as an **mdev parent** on the physical GPU, exposing one
device type per supported profile; each `mdev` is an independent virtual GPU
([`System-Overview.md`](System-Overview.md), [`Execution-Plane.md`](Execution-Plane.md)).

## 2. The virtual device

The guest sees a plausible Turing-class GPU (IDs, class code, BARs, capability
list). Some fields exist only for validation: PCIe link capabilities (the
hypervisor can rewrite them), MSI-X masking state, and non-SR-IOV VF windows.

| BAR | Size | Backing | Contents |
|---|---|---|---|
| BAR0 | 16 MB | host `vzalloc` shadow | boot, doorbells, VF registers, PRAMIN window, VBIOS |
| BAR1 | 256 MB | host `vzalloc` vidmem buffer | guest-visible VRAM aperture |
| BAR3 | — | instance window | instance/PRAMIN behaviour |

MMIO is served by VFIO region callbacks or directly from the shadow when
mapped into the guest. BAR1 is host RAM today — correctness first: the real
GPU cannot read it, so forwarding must later migrate objects to real VRAM or
expose DMA-mapped system memory [target] ([`Physical-GPU-Backend.md`](Physical-GPU-Backend.md)).

## 3. The emulation core

A kernel thread drives the device's "firmware" behaviour [live]:

```text
BAR0 doorbell / VF-register write → read msgq element from guest memory
   → dispatch RPC → write reply → inject MSI-X (eventfd → irqfd)
```

Guest memory is reached via `vfio_dma_rw()` from kernel-thread context. The
RPC philosophy: correct shape first (or the driver walks off into
uninitialized memory), plausible values second (values must be
self-consistent), never invent input (in/out parameter blocks are echoed;
zeroing the `GSP_RM_ALLOC` reply once faulted `libcuda`). Handlers cover
boot/static-info exchanges, device/FB/BUS/INTR tables, CE and GMMU queries,
reserved-PDE contracts, channel/CE allocation and an unknown-control fallback.
Push buffers are decoded as method streams and executed in software —
memsets, copies, semaphore releases — a **correctness bridge, not the data
plane** [wip]; emulation-mode CUDA is verified end to end (`vectorAdd` over
1M elements, `bad=0`) [live]. Physical-GSP boot is default-off [gated]; the
firmware analyzer, version tables, HAL tables and dynamic RPC dispatcher are
not yet on the live path [target].

## 4. The guest-memory model

**What the client gives us:** channel memory descriptors
(`NV_MEMORY_DESC_PARAMS`) with *physical* addresses (instance memory, method
buffer, userd, ramfc, error notifiers) and the page-table contract for
server-owned VA ranges (`COPY_SERVER_RESERVED_PDES` — table-level PAs, page
shifts, VA range, *empty* leaves). It gives us none of its own sysmem maps.

**What we derive instead** [live] — the module rebuilds the missing mappings
from the guest's own bookkeeping, with no cooperation from the guest driver:

1. **VA↔PA pairs live in guest memory**: UVM and RM record both the GPU VA and
   the kernel CPU VA per object (`uvm_rm_mem_t.vas[CPU]/vas[GPU]` +0x30/+0x38).
2. **CPU VAs are direct-map addresses**: `PA = cpu_va - page_offset_base`, the
   base recovered from guest memory or `/proc/kallsyms` during development.
3. **Exception:** control-device `mmap()` pages have no leaf PTEs; verified
   pairs arrive via `sema_map_add` until a durable join exists. The page-granular
   cache is fed by a trusted GMMU walk ([`Introduction-to-GMMU.md`](Introduction-to-GMMU.md)).

**Load-bearing copy invariants:** (1) a copy runs at most once per GPFIFO
entry — replays are suppressed by entry-word identity plus an executed-operation
bitmap; (2) a virtual operand translates per 4 KB page (195 of 256 pages were
contiguous in one observed 1 MB range); (3) a consumed slot's work never runs
later — the per-put-epoch mark is authoritative until a put wrap.

## 5. The forwarding path (design)

```text
guest push submitted
   → detect (doorbell / GPPUT / push-buffer scan), decode the method stream
   → EMULATE state/notification (release, membar, fence) or
     FORWARD real engine work (GR launch, CE copy, memop)
   → FORWARD: submit equivalent work on a real channel bound to the physical GPU
   → relay completions (semaphore / fault / interrupt) back into guest memory
```

Proxying through the distribution host driver has **no callable entry point
from kernel context**, so the module **owns the device and runs its real GSP
firmware as the resource-manager server**, with emulation as the control
plane. CE copies, release and fault relay are implemented default-off and
verified live [gated]; forwarded guest CUDA launches execute on the engine
with engine-authored completions relayed to the guest; the guest's real GL
draws now forward and execute on the physical GR engine (`work_gr
backend_ok=5-7`, `backend_timeout=0`), the DDX 3D replay reads back a real
pixel, and graphics method streams execute in three shapes,
including the direct GL client's own GR/CE channels
([`Execution-Frontier.md`](Execution-Frontier.md),
[`Graphics-Execution.md`](Graphics-Execution.md)).

The same plane carries the display/modeset path [live in the campaign
configuration]: the module serves the guest display engine's push-buffer
channels (core `0xc57d`, window `0xc57e`, immediate/window `0xc57b`), authors
the notifier/`UPDATE` completion with a class-aware arm (the window class has
no NOTIFY bit; a bound notifier is the arm) and a force-retry for a deferred
event, completes the X DDX's `0x8000 -> 0` notifications, and lets
nvidia-modeset/NvKms register (`/dev/dri`), X settle and GLX clients obtain a
real GL context. The display-capability seam is parameterised. For the DDX's
own 2D push buffers the remaining host levers are publishing/advancing the
GPU-written engine get word and recycling the notifier to `0xffff` after
completion. The DDX 3D replay renders and reads back a pbuffer pixel
(`pixel=ff0000ff`), the off-screen frame path produced 500/500 non-black
animated frames per run and captured videos (45.4 s and 50 s), the RM
write-lock holder (Xorg in the DDX vidheap scrub wait) is fixed
(`df6e71bb`), X and the stock GLX path bring up on a good boot (`glxinfo -B`
returns OpenGL 4.6.0 direct rendering; the old direct-GL stack measured
0.255 FPS in `glxgears`, r64-r72 — now history), the X
DDX/ScreenInit stability walls are closed (X green >10 minutes), and the
direct-GL ring/VAS and USERD machinery is
hardened (verified page-directory discovery, eager push pins,
client-allocated USERD resolution, foreign-USERD skip). The direct-GL
submission is fully decoded (macro-driven; no classic draw header), the
recycled pushes are recovered by the content-gated FB-shadow and LOW-band
rescues, and the client's draw-state push opens, captures and reaches the
engine with the golden MME overlay. The 11-16 wave then proved the **host-side draw chain deterministic end to
end**: the real frame pushes are admitted (a persisted colour-target bind
carried from an earlier trusted push, draw markers accepted inside counted
method runs, the 14.8-thousand-word window replayed as 40 chunks, a
data-led start snap and a 128-slot candidate ring), the beef draw lane
latches a **clean DS** (`DS-FAST2 ... ds_after=80000000`, c963) at the
live-derived GS attribute map, capture-less boots get a **golden 2799-word
MME pack** built from the golden library, and `MME-CALL-HOLD ->
MME-CARRY-SAVE -> MME-CARRY-FIRE -> MME-PACK-REARM -> MME-SA-REARM` fires
with the prelude latch kept across the per-fire channel recycle
(`MME-LATCH-KEEP`); admitted-window chunks are forwarded in order. At that point the decisive finding was
guest-side: across 36 boots (c990-c1019) the client never submitted a
non-null `CALL(34)` draw macro — every `0x3910/0x3914` hit
is an interior method write with `data=0x0`, no CALL header exists in the
admitted windows, and those cycles logged guest EGL/dri2 failures and OOM
kills. The **late-11-16 wave crossed the guest submission gap**: an
offscreen EGL/GBM shim gives GZDoom a real NVIDIA GL context without
Xorg/DDX, the real op=4 `CALL(0)` `0x3800` draw is admitted and replayed,
`CALL(0)` executes its captured macro without trapping (the immediate
resolves through client SA[0] then golden; not-resident calls are elided),
and the first DS with real stage data is reached. The **GL pixel gate then
closed on 2026-11-18** (`b5a68b9a`) without the per-draw MME macro body: the
first clear/CALL(0)-bearing window is archived and replayed, the engine clear
stores red on the guest surface, and the CE readback follows the copy's
source VA with a generation-pinned snapshot (two consecutive boots
`GL_FRAME nonblack=291840`; live `t/04` was green on that proof, red on the
readback pin/copy race in the latest full run). The 2026-11-24/25 wave then
closed the partial-MME/DS-poison class on the measured lane: the client's
captured macro body executes from a resident pack (`cb95d43a`), the V_Init
4 GiB wave was fixed by serving the TU104 MEMSYS static config, the guest-RAM
file layout was corrected to its real 2 GiB base, state-window admission plus
the window's own `SET_REPORT_SEMAPHORE` apply makes the real draw windows admit
and retire, and the synthetic `DRAW_IAB` executes with zero DS fault (vid169;
the prior poison was a DS fault `EN+VSA+SPH18_ERR` from a missing slot-j1
bind, not an MME data fault). The 2026-11-26 → 11-29 wave then narrowed the
frontier: the synthetic store hunt was closed by elimination (constant banks,
VTG body, position-only shader, vertex bind, GS/TCS; 0/900 FBO pages), the
white-colour store was falsified, the client's own draw path was shown to
fault in its program page (`fault_et=0xd`), and the era stack (guest
6.8.0-149, 3 GiB map, source-rebuilt vid76 module) reproduced 209 guest-page
stores while a host dump of the resolved 1552x991 scene surface was noise
only. The module now also exports read-only `gsp-phys-surf-map` /
`gsp-phys-surf` debugfs files for the resolved big-surface alias pages, so
the host can sample the scene surface without a guest readback. **The
2026-12-03 pivot closed the present wall** with two new module pieces: a host
**demand-paged BAR1 GMMU** (`kernel/bar1_mmu.c`, `bar1_mmu=1`: `BAR3`/`PDB3`
latch, Turing `VER2` walk, `MMU_INVALIDATE` zap, `DUAL_PDE_BIG` shift-8 fix)
and the **verbatim GL/CE execution plane** (`kernel/gsp_phys_verbatim.c`,
`gsp_phys_verbatim_gl=2`, `gsp_phys_verbatim_ce=1`) that runs the guest's GL
and copies as submitted. The module also exports `/sys/kernel/debug/vgsp/
gsp-phys-bar1` for **read-only `mmap()`** (`e8a2fa52`, `75503a65`), so a host
tool captures the NVA080 surface zero-copy and encodes 1080p60 with Intel
VA-API — no `glReadPixels`, no guest readback. Same-boot OpenGL + CUDA 12.8
coexistence is live (UVM SYSMEM/CE-pool isolation, CUDA USERD/autopin/CE
stride under `bar1_mmu`, licensed-state BINAPI `0x20810109`, dirty recycled
`GP_GET` handling). Measured: GZDoom MAP01 94.23 fps mean, capture 60.00 fps,
0/1800 black frames ([`Virtual-Display.md`](Virtual-Display.md),
[`Graphics-Execution.md`](Graphics-Execution.md) §71).

## 6. Debug parameters

`/sys/module/vgsp/parameters/*` makes guest memory and the emulated device
inspectable without rebuilding:

| Parameter | Purpose |
|---|---|
| `scan_guest_ram=<v>` / `scan_vidmem=<v>` | find a 64-bit value in guest RAM (0–8 GB) or the VRAM shadow |
| `scan_seq=<v1,...>` / `scan_pt=<pa>` / `scan_masked=<v>,<mask>` | find a 32-bit sequence, entries pointing at a PA, or `(x & mask) == v` |
| `dump_vidmem=<off>,<len>` / `fill_vidmem=<v>` | dump/scan or fill the VRAM shadow |
| `poke_guest=<gpa>,<v>` / `poke_fill=<gpa>,<v>,<n>` | write a 32-bit value / fill a range in guest physical memory |
| `sema_probe=<gpu_va>[,count]` / `sema_map_add=<va>,<pa>` | probe a semaphore VA / teach one verified VA→PA pair |
| `dump_guest=<gpa>,<len>` | dump guest physical memory (capped) |

The physical-backend path adds a default-off set of backend controls
(documented in the repository; workflows in
[`../docs/05-operations/02-debugging-and-maintenance-workflows.md`](../docs/05-operations/02-debugging-and-maintenance-workflows.md)).

## 7. Build and symbol contracts

* `vgsp.ko` exports the `nvidia_vgpu_vfio_*` interface (`probe`/`remove`, ops
  get/set, mdev parent registration) to pair the device with OpenRM host
  modules.
* OpenRM modules built from source need
  `KBUILD_EXTRA_SYMBOLS=$(pwd)/kernel/Module.symvers` and must build **after**
  this module (missing symbols and stale build caches are common otherwise).
* On single-GPU developer systems the distribution driver owns the physical
  GPU and the module runs standalone; the OpenRM path is only for native-vGPU
  management, not QEMU.

## 8. Implemented vs designed

| Area | Status |
|---|---|
| mdev/VFIO device, config space, BARs, MSI-X; BAR0 state machine; boot handshake [live] | implemented |
| Message queues + RPC + init controls (stock 570.144) [live] | implemented |
| Guest sysmem access + VA↔PA discovery [wip] | debug-grade, to be productized |
| Push decoding + semaphore completion [wip] | demonstrated live, being productized |
| Emulation-mode CUDA end-to-end [live] | repeatable 1M-element `vectorAdd`, `bad=0` |
| Guest-RAM physical path + server-owned page-table population [gated] | default-off; GPA→HPA via shared-file page cache verified live on the CE |
| GPU work forwarding: CE copy, release and fault relay [gated] | default-off, verified live; GR execution live for forwarded CUDA launches |
| Execution backend (module-owned GPU, direct real-GSP session) [live] | boot, static configuration, CE copies and GR execution proven; failed mutating attempts park the device in a locked fail-safe, never auto-retried |
| Host demand-paged BAR1 GMMU (`kernel/bar1_mmu.c`, `bar1_mmu=1`) [live] | implemented; Turing VER2 walk, `MMU_INVALIDATE` zap, `DUAL_PDE_BIG` fix; zero SPH errors, zero GPU faults |
| Verbatim GL/CE execution plane (`gsp_phys_verbatim_gl=2`, `gsp_phys_verbatim_ce=1`) [live] | implemented; the guest's own GL draws and copies execute on the physical engines |
| Zero-copy BAR1 virtual-display capture (`gsp-phys-bar1` read-only `mmap()`) [live] | implemented; TU104 GOB de-tile + Intel VA-API 1080p60, no `glReadPixels` |
| Same-boot OpenGL + CUDA 12.8 coexistence [live] | implemented; UVM SYSMEM/CE-pool isolation, CUDA USERD/autopin/CE stride, licensed-state BINAPI, dirty recycled `GP_GET` |
| Real VRAM backing [target]; Windows, Xen, aarch64 [planned] | designed, not implemented |

## 9. Related documentation

* Canonical chapter: [`../docs/03-architecture/06-host-module-and-hybrid-model.md`](../docs/03-architecture/06-host-module-and-hybrid-model.md) — the source of this condensation.
* [`GSP-RPC-Emulation.md`](GSP-RPC-Emulation.md), [`BAR-Emulation-Specification.md`](BAR-Emulation-Specification.md), [`WPR-Management.md`](WPR-Management.md); [`Physical-GPU-Backend.md`](Physical-GPU-Backend.md), [`Execution-Frontier.md`](Execution-Frontier.md), [`Guest-Stack-and-CUDASW.md`](Guest-Stack-and-CUDASW.md).
