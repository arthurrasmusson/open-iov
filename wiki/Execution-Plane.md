# The vGSP Execution Plane (vEP)

> **Canonical, maintained version of this page:**
> [`../docs/03-architecture/13-vexecution-plane.md`](../docs/03-architecture/13-vexecution-plane.md).
> This wiki page is the condensed public deep-dive: what the layer is, how a
> guest CUDA launch flows through it, where it stands today, and where it is
> going. It is condensed from the canonical document and its cited evidence;
> when the two disagree, the docs tree wins. Front door:
> [`../docs/README.md`](../docs/README.md).

Status: 2026-12-03, tree `vgpu/master @ 3cc887ac` (the 2026-12-03
master tip: host demand-paged BAR1 GMMU, verbatim GL/CE execution, the
60 FPS virtual display and same-boot OpenGL+CUDA coexistence). Tags: `[live]` proven with the
stock guest driver; `[gated]` implemented, default-off or parameter-gated;
`[wip]` partial; `[wall]` current blocker; `[target]` named success latch;
`[planned]` designed, not built.

## 1. What it is

**vGSP (virtual GSP)** is our host-side reimplementation of the GPU System
Processor interface: the virtual device plus the emulated GSP-RM service the
stock guest driver talks to, implemented by `vgsp.ko`. The **vGSP Execution
Plane (vEP)** is the half of vGSP that turns guest-authored GPU work into
physical execution and guest-visible completion: channel ring and USERD
discovery, GPU VA-to-PA truth, semaphore-release application, completion
counters and notifiers, QMD handling for forwarded launches, and submission to
the physical GPU's engines under the module-owned backend session.

The other half — the control plane (boot handshake, message queues, RPC, RM
objects, BAR shadows) — makes the guest driver *run*. The vEP makes the
guest's work *run*. The canonical document defines the name and rejects the
alternates ("work plane", "submission plane", "forwarding plane", ...) that
would collide with existing project vocabulary.

**Four work domains** organize the subsystem:

| Domain | Question | Implemented by |
|---|---|---|
| Scheduler | which channel's work runs, at what pace | doorbell steering, the per-channel pump, discovery cadence, one ordered workqueue, one in-flight request |
| Allocator | where rings, USERDs, counters, notifiers and scratch windows live | ring/USERD autopin and pins, content-keyed pairing, counter derive, ladder scratch/PT pools, the BAR1 vidmem shadow |
| Control | which RM objects/controls shape execution | channel and event registration, `SET_PAGE_DIRECTORY`, `PROMOTE_CTX`, engine topology, the mode matrix |
| Share | how clients/mdevs share the one GPU | mdev backend refcount, one real session under a single lock, one workqueue; two guests with different emulated VRAM sizes coexist at the device level, per-guest execution isolation is in progress |

## 2. The shape of the plane

```mermaid
flowchart TB
  subgraph GUEST["Guest VM - stock software"]
    APP["CUDA application -> libcuda -> nvidia.ko<br/>push + QMD + GPFIFO + doorbell"]
  end
  subgraph VEP["vGSP Execution Plane inside vgsp.ko"]
    DB["doorbell steering"] --> PUMP["channel pump"]
    PUMP --> DISC["ring/USERD discovery + pins"]
    DISC --> TRUTH["VA-to-PA truth<br/>walk, rescue, pins"]
    TRUTH --> DEC["push decode + QMD capture"]
    DEC --> REL["release apply + counters + notifiers"]
    DEC --> WQ["ordered workqueue<br/>one in-flight request"]
    WQ --> SUB["ladder submission<br/>mode matrix"]
  end
  subgraph PHY["Physical backend"]
    LAD["module-owned ladder channel"] --> GSP["real GSP-RM server"]
    GSP --> ENG["GR / CE engines"]
  end
  APP -->|"MMIO + DMA"| DB
  REL -->|"release, counter, event"| APP
  SUB --> LAD
  ENG -->|"engine-authored release"| SUB
```

ASCII fallback:

```text
guest: push + QMD + GPFIFO entry + doorbell (BAR0 0x88704)
  -> pump (per-channel) -> ring/USERD discovery -> VA-to-PA truth -> decode
  -> release apply + counter publish + notifier/event -> MSI-X -> guest wakes
  -> (for real work) ordered workqueue -> ladder submission -> real GSP/engines
  -> engine-authored release -> poll -> completion publication
```

## 3. One CUDA kernel launch, end to end

1. **Launch build (guest).** `libcuda`/`nvidia.ko` build the GR push: context
   methods, the inline launch descriptor (QMD), SASS and parameter pointers,
   and a release target. They append a GPFIFO entry and ring the BAR0
   doorbell. `[live]` observed with the stock driver.
2. **Steering and truth (host).** The doorbell wakes the service thread; the
   pump resolves the channel's ring VA and USERD, reads `GP_PUT`, fetches the
   GPFIFO entry and decodes the method stream. Translations are read-back
   proven from driver-published page directories, pins, or content-rescue.
   `[live]` for CE; `[wip]` for GR (discovery now succeeds, see §4).
3. **Capture.** The decoder accumulates the QMD window and captures the launch
   candidate; the sema service queues one request on the single ordered
   workqueue. `[live]` observed (ring consumed, methods execute).
4. **Physical submit.** The backend relocates the QMD, copies program/param
   pages into module shadow windows whose PTEs were planted before the channel
   commit (the engine never sees a late PTE write — it caches 128-byte fetch
   lines with no invalidate), builds the launch method block, publishes it to
   the ladder channel's GPFIFO and rings the real doorbell. `[live]` —
   exercised on every verified guest launch (default-off while the seams are
   validated).
5. **Engine.** The front-end fetches the entry and executes methods; the
   inline launch descriptor installs and the engine reads it, the grid
   dispatches to the SMs, and the engine authors the release. `[live]` —
   context validity, destination mapping and fetch/alignment were exonerated
   on the way.
6. **Completion.** The engine authors the QMD release word and the channel
   release; the host applies the deferred release exactly once, publishes the
   completion counter, clears the notifier and posts the channel event; MSI-X
   wakes the guest. `[live]` for CE and GR: engine-authored completions relay
   to the guest and its synchronisation waits resolve.

## 4. How work is found: discovery, truth, completion

* **Ring/USERD discovery** has three cooperating sources: injected pins, a
  kernel-native trusted walk of driver-published page directories, and
  content-keyed discovery when neither names the ring. Content discovery
  scans **both apertures** (emulated vidmem and guest RAM), runs the FB scan
  first on a 2-second cadence, pairs a ring with the rank's staged ctx-init
  push, and validates the pair before pinning. Since the 2026-10-08 re-arm
  work (`7abd8f87`, `66388560`) the discovery no longer retires permanently
  at a pass cap.
* **The semaphore service** decodes releases, translates their target pages
  through the trusted resolver plus a driver-published-VAS pool resolver,
  defers untranslatable releases with retry telemetry, and applies each
  release exactly once — in software, or by letting the engine author it under
  the relay (default off).
* **Completion counters** use a fixed 20-slot pool (a partial live channel
  count poisoned slots before the fix); each decoded release lands in the
  channel's exact slot. **Notifiers** are serviced by the pump, and family
  events are delivered as RM events + MSI-X through the guest's registered
  event objects.

## 5. Challenges, honestly

* **The CUDA battery gate is closed (2026-11-19).** The page-tree-init push
  and its successors were resolved by the round-32..59 sequence: CE rings
  resolved from content (`36cbfe66`), the channel-VAS tracker wrap
  (`47c849a0`), GR ring pairing (`3be286ac`), the CE pool layout
  (`d7d2164e`), GR ctx-init semaphores (`e462ab74`), CE pool ordinal pairing
  (`5369dbf8`), the payload-2 pushes (`443dc9c8`, `eb386166`), dropping the
  host-path SW methods and the `SET_VALID_SPAN_OVERFLOW_AREA` trio that reset
  FECS (`41c97e61`), the inline re-rooter program page (`951790a3`), the
  pa=0 fill/relocate class (`f384a1dc`), the compute-lane retarget gate
  (`335c05b0`) and the launch-lottery retry (`8566a61f`). Two consecutive
  clean-boot accepts (`VADD bad=0`, `STATUS OK`) and a green live `t/03`
  closed the gate (`EXPECT_CUDA_BATTERY=closed`), re-proven in r63 and later
  rounds. The TSG engine-inheritance checkpoint was falsified and reverted
  (`b26452fb`).
* **The staged-transfer class (compute).** Some large multi-chunk CUDA clients
  still mis-verify; the failure modes are proven (a release applied before
  the op it owes, a ledger-vs-writer page divergence, a readback racing a
  writeback) and the fixes are in flight.
* **Every-boot reproducibility.** The boot-poisoning defect (wrong
  status-queue consumption cursor under the driver's swap mode) and the
  post-reboot ring-block ownership defect were root-caused and fixed; green
  clients reproduce across fresh boots, and the formal every-boot acceptance
  campaign is the remaining work.
* **Multiple clients and per-guest isolation.** Two guests with different
  emulated VRAM sizes coexist at the device level; per-guest execution
  isolation for simultaneous CUDA guests is in progress.
* **The graphics pixel frontier — met in the measured configuration
  (2026-12-03).** The plane now executes the guest's GL/CE verbatim on a host
  demand-paged BAR1 GMMU, and a read-only `gsp-phys-bar1` `mmap()` captures
  the NVA080 surface zero-copy at 60 fps: GZDoom MAP01 94.23 fps mean, capture
  60.00 fps, 0/1800 black frames, and OpenGL + CUDA 12.8 coexist in one boot
  ([`Graphics-Execution.md`](Graphics-Execution.md) §71). History: graphics
  work rides this plane in three shapes (verbatim 3D method-stream replay,
  synthesized launches, and the direct GL client's own GR/CE channels). The display/KMS path is served by
  the emulated display engine (modeset push buffers plus the
  notifier/`UPDATE` completion, class-aware arm), so NvKms registers, X
  settles and the stock NVIDIA GLX path brings up on a good boot
  (`glxinfo -B` OpenGL 4.6.0 direct; the old direct-GL stack measured
  0.255 FPS in `glxgears`, r64-r72, now history); the X DDX waits are fixed (the
  idle-DMA/ScreenInit, USERD-latch, re-probe, kernel-mode-spin and flip-event
  walls are closed, and X has stayed green >10 minutes), and the guest's real
  GL draws now forward and execute on the physical GPU (`backend_ok=5-7`,
  `backend_timeout=0`); captured GL sections execute on the engine
  (`GR LAUNCH submitted` / `GUEST GR LAUNCH OK`) with the data window
  populated, the DDX 3D replay executes, the 2D path is green, the
  direct-GL ring/VAS and USERD machinery is hardened, and the first non-black
  GPU-rendered frames are proven (500/500 off-screen frames per run plus
  captured 45.4 s and 50 s videos). The direct-GL submission is fully decoded
  (no method-grammar draw header; the work is macro-driven — data-block blobs
  plus small state pushes invoking MME macros), the recycled pushes are
  recovered, and the client's draw-state push opens, captures and reaches the
  engine (`GR LAUNCH submitted` + OK, golden MME overlay accepted). The 11-16 wave then proved the
  **host-side chain deterministic end to end**: the real frame pushes are
  admitted (persisted colour-target bind, draw markers inside counted runs, a
  14.8-thousand-word window replayed as 40 chunks, a 128-slot candidate ring),
  the beef draw lane latches a **clean DS** (`DS-FAST2 ... ds_after=80000000`,
  c963) at the live-derived GS attribute map, capture-less boots get a
  **golden 2799-word MME pack**, and `MME-CALL-HOLD -> MME-CARRY-SAVE ->
  MME-CARRY-FIRE -> MME-PACK-REARM -> MME-SA-REARM` fires with the prelude
  latch kept across the channel recycle. The **late-11-16
  wave crossed the guest submission gap**: an offscreen EGL/GBM shim gives
  GZDoom a real NVIDIA GL context without Xorg/DDX, and the real op=4
  `CALL(0)` `0x3800` draw is admitted and replayed; `CALL(0)` executes its
  captured macro without trapping (the immediate resolves through client
  SA[0] then golden, and not-resident calls are elided), and c1027 reached
  the first DS with real stage data. The **GL pixel gate then closed on
  2026-11-18** (`b5a68b9a`) without that per-draw macro body: the first
  clear/CALL(0)-bearing window is archived and replayed, the engine clear
  stores red on the guest surface, the readback fence is delivered with the
  copy (11.03-11.05 s measured down to 2.3-7.2 ms), and the CE D2H copy's
  source VA is adopted as the readback surface. Two consecutive boots read
  `GL_FRAME nonblack=291840 px0=(255,0,0)`, live `t/04` was green on that
  proof, and `EXPECT_GL_PIXELS=closed` remains set (re-confirmed by the r62b
  two-boot proof; the latest full run is red on the readback pin/copy race).
  At that point what remained was the **window/screen present**: `glxgears`
  measured 0.255 FPS on the direct-GL stack (r64-r72). **2026-12-03: met** —
  the host demand-paged BAR1 GMMU plus the verbatim GL/CE execution plane run
  the guest's GL/copies verbatim, and a read-only `gsp-phys-bar1` `mmap()`
  captures the NVA080 surface zero-copy at 60 fps; GZDoom MAP01 runs at 94.23
  fps mean and OpenGL + CUDA 12.8 coexist in one boot. The history: r72b
  corrected the earlier diagnosis: the
  PBDMA fetches the direct-GL client-ring launch (`h=0xbeef0100`,
  `push=0x400108c`, 59580 B) in ~1 ms and the engine writes the channel
  release; the floor was host-side (a 2.8 s forensic MME spin enabled by
  debug params, plus a ~2.45 s no-write retirement wait when the window
  stores 0 pages). r73's beef read-only election cuts the retire wait
  (1337 -> 12 ms) and r75 mirrors the VTG program image into the win0 shadow
  (`3f34d58a`). The 2026-11-24/25 wave then closed the partial-MME/DS-poison
  class: the client's captured macro body executes from a resident pack
  (`cb95d43a`), the V_Init 4 GiB wave was fixed by serving the TU104 MEMSYS
  static config, the guest-RAM file layout was corrected to its real 2 GiB
  base, state-window admission makes the real draw windows admit and retire,
  and the synthetic `DRAW_IAB` executes with zero DS fault (vid169). The
  2026-11-26 → 11-29 wave then narrowed the frontier by elimination (constant
  banks, VTG body, position-only shader, vertex bind, GS/TCS; 0/900 FBO
  pages), falsified the white-colour store, showed the client's own draw path
  faults in its program page (`fault_et=0xd`), and reproduced 209 guest-page
  stores on the era stack (guest 6.8.0-149, 3 GiB map, source-rebuilt vid76
  module) while a host dump of the resolved 1552x991 scene surface was noise
  only. The current wall is the **GLX X11 window map/present**: the X server
  stalls in the DDX GPU-channel wait on both 151-rebuilt modules and GZDoom
  hangs at `Creating window [640x480]`. (That reboot-to-149 request was
  superseded by the 12-03 pivot, which works on the current 6.8.0-151 host.)
  The boot lottery remains a throughput
  limiter ([`Virtual-Display.md`](Virtual-Display.md)). Those are
  the named blockers. The lanes and the ladder are on
  [`Graphics-Execution.md`](Graphics-Execution.md).

## 6. Portability

The **architecture** ports: observe pushes, resolve truth, decode,
execute/forward, publish completion. So does the **RPC/RM object model** and
the mode-matrix practice. What does **not** port is address-level fact: ring
conventions, VA windows, QMD offsets, context-image layout, PTE encodings,
engine inventories and scratch layouts must be re-derived per driver version
and GPU architecture by measurement, never guessed. A new version enters as a
profile plus a measured delta; driver 610 additionally sits behind an explicit
human approval gate.

## 7. Future

The planned next steps are the staged-transfer fixes, the every-boot
acceptance campaign, per-guest isolation, and the graphics pixel frontier
(offline-first with the RISC-V GSP-RM debugger where possible), then the
near-native performance program. The unsolved future classes — multi-tenant
fairness, fault replay/cancel, context switching between tenants, hostile-guest
hardening, and version drift — each have a proactive design direction in the
canonical document. 3D graphics reuses this pipeline and now executes across
three shapes, including the direct GL client's own GR/CE channels
([`Graphics-Execution.md`](Graphics-Execution.md)); it adds engine
breadth (video/image), more channels and synchronisation volume, and a much
larger method vocabulary, but not a new plane.

---

*Canonical document: [`docs/03-architecture/13-vexecution-plane.md`](../docs/03-architecture/13-vexecution-plane.md).
See also: [full system picture](../docs/03-architecture/09-full-system-picture.md),
[physical backend guest wiring](../docs/03-architecture/11-physical-backend-guest-wiring.md),
[the execution frontier](../docs/04-implementation/03-execution-frontier.md).*