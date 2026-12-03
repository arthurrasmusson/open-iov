# Graphics Execution

> **Scope.** How the emulated vGPU runs **3D graphics** work — the OpenGL and
> Vulkan command streams a stock guest submits — on the physical GPU, and what
> is proven about it. This is the shared machinery behind
> [`OpenGL.md`](OpenGL.md), [`Vulkan.md`](Vulkan.md) and the Windows/DirectX
> target ([`DirectX.md`](DirectX.md)); CUDA compute uses the same submission and
> completion path for a different engine workload
> ([`Execution-Frontier.md`](Execution-Frontier.md)). Canonical sources:
> [`../docs/04-implementation/05-graphics-execution-plan.md`](../docs/04-implementation/05-graphics-execution-plan.md)
> (the plan and milestone ladder) and
> [`../docs/04-implementation/04-real-render-walls.md`](../docs/04-implementation/04-real-render-walls.md)
> (the measured walls); the docs tree wins on disagreement.

Status: 2026-12-03, tree `vgpu/master @ 3cc887ac` (the 2026-12-03
master tip: host demand-paged BAR1 GMMU, verbatim GL/CE execution, the
60 FPS virtual display and same-boot OpenGL+CUDA coexistence). Tags: `[live]`
observed end to end; `[wip]` partially built; `[wall]` current blocker;
`[target]` defined success state; `[planned]` designed, not built.

## 1. What "real pixels" means

The acceptance target is strict: a **stock** guest GL or Vulkan application's
draw commands are executed by the physical GPU's fixed-function 3D pipeline
(vertex fetch, primitive assembly, rasterisation, fragment work, ROP), the
render target is readable by the guest, and that image reaches the capture
path through the emulated mdev.

## 2. The path a graphics command takes

```mermaid
graph TD
  APP["Guest applications<br/>OpenGL · Vulkan · CUDA"] --> LIB["Guest user space<br/>GL: GLX client + the driver's GL core<br/>Vulkan: the NVIDIA ICD<br/>CUDA: libcuda"]
  APP --> X["X server (Linux GL)<br/>GLX module + the NVIDIA DDX"]
  LIB --> KMD["Guest kernel: nvidia.ko<br/>RM core, GSP client, channels, modeset/drm"]
  X --> KMD
  KMD -- "GPFIFO rings + doorbell;<br/>method streams in push buffers" --> VG["Host module vgsp.ko<br/>device model + emulation core"]
  VG --> L1["Lane 1: verbatim 3D<br/>method-stream replay"]
  VG --> L2["Lane 2: synthesized launch<br/>from a captured section"]
  VG --> L3["Lane 3: forwarded CUDA<br/>launch (compute)"]
  L1 --> FE["Physical GPU<br/>front-end fetch -> GR engine"]
  L2 --> FE
  L3 --> FE
  FE -- "engine-authored releases<br/>(semaphores in guest memory)" --> VG
  VG -- "completion relay: MSI-X +<br/>poller/event wake the guest" --> KMD
```

```text
guest apps (GL / Vulkan / CUDA)
  -> guest user space (GLX client + GL core, Vulkan ICD, libcuda)
  -> guest X server (GLX module + NVIDIA DDX)           [OpenGL]
  -> nvidia.ko: channels, GPFIFO rings, doorbells       [all APIs]
  -> vgsp.ko: capture sections, decode pushes, forward
  -> physical GPU front-end -> GR engine (3D + compute) / copy engines
  <- engine-authored releases written into guest memory
  <- completion relay (MSI-X + wakes) back to the guest
ASCII fallback above; the diagram shows the three execution lanes.
```

## 3. The three execution lanes

Graphics work reaches the engines today in one of three shapes, in increasing
fidelity:

1. **Verbatim 3D method-stream replay** `[live]`. The emulation captures the
   X server's graphics-class (`0xC597`, `TURING_A`) section from its channel,
   relocates the operand addresses into host-built shadow pages the engine can
   reach, and submits the stream unchanged. The engine retires it: the uploads
   (`LINE_LENGTH_IN`/`LAUNCH_DMA`), the state, program and texture binds, and
   the release all execute with no MMU fault. This proves the *mechanics* of
   3D execution — object bind, window placement, operand relocation,
   completion — on real hardware.
2. **Synthesized launch from a captured section** `[live]`. A compute-shaped
   launch built from the captured section (operand list, program, a 64-word
   launch descriptor) reaches the engine and retires real `sm_75` SASS; the
   Turing shader-program-header form (`V3`) is accepted with zero header
   faults across repeated launches. This proved engine-side dispatch before
   the verbatim lane existed. The program itself is still a development
   stand-in at this rung — execution proof, not pixels.
3. **Forwarding the client's own pushes** `[wip]`. The X DDX channel
   `0x1000014` executes its 3D replay (12 launches per cycle), the 2D path is
   green, and a guest pbuffer `glClear(red)+glFinish+glReadPixels` probe
   returns a real pixel (`pixel=ff0000ff`): the replay and readback machinery
   works. The off-screen frame path then produced **500/500 non-black 640x480
   animated frames** per run and captured videos (45.4 s on 2026-11-11; a
   50 s 640x480 h264 capture on 2026-11-12). X and the stock NVIDIA GLX path
   bring up on a good boot (`glxinfo -B` OpenGL 4.6.0 direct; the current
   direct-GL stack measures 0.255 FPS in `glxgears`, r64-r72), and GZDoom
   reaches `V_Init: allocate screen` with its GL 4.6.0
   context whenever the shared nvClip `modeNum` is even. The direct-GL
   ring/VAS anchor and USERD machinery are substantially hardened (verified
   page-directory discovery, per-rank content scans, eager push pins,
   client-allocated USERD resolution, foreign-USERD skip, aperture-aware
   fallback, wrapped-PUT acceptance), and the 11-12/11-13 wave closed the X
   side of the path: the DDX idle-DMA/ScreenInit wall, the USERD-latch
   lifetime, the same-pass re-probe thrash, the post-ScreenInit Xorg
   kernel-mode spin (a display-engine GET-past-PUT on a driver ring wrap) and
   the flip-event timeout are all fixed, and captured GL sections now
   execute on the engine (`GR LAUNCH submitted` / `GUEST GR LAUNCH OK`) with
   the data window populated (`n_data` 0 -> 1024). The direct-GL client's
   submission is now **fully decoded**: no client push carries a
   method-grammar draw header — its nine NV906F GPFIFO entries tile one
   contiguous buffer and its per-frame work is carried as rewritten
   data-block blobs plus small real state pushes (324/476/728 B, head
   `90110087 80000800`) that invoke MME macros (the QMD-carrier hypothesis was
   tested and refuted: the entry format has no QMD bit, the blob is not a QMD,
   and no QMD magic exists in the 256 MiB BAR1). Delivery into the lane then
   landed: a content-gated FB-shadow rescue (`e1eac368`) and the LOW-band
   rescue (`b7f09616`) recover the recycled client pushes, the 324-B
   draw-state push opens a `C597` section, is captured and marked for the
   verbatim 3D lane (the first direct-GL stream3d marks), and with the golden
   MME overlay satisfying the prelude gate it **reaches the engine**
   (`GR LAUNCH submitted` + OK, MME-PRELUDE pack 1701 IR words, MME-GOLDEN
   slot 0 accepted). The MME chain then advanced from the multi-part gate to
   **draw-macro execution**: the multi-part keep-window mechanism won
   multi-frame windows, the part-launch poison was eliminated (the real fault
   was the client's own `SET_REPORT_SEMAPHORE`/`SET_NOTIFY` writes to client
   VAs remapped by the host scratch page-table pool — redirected to a mapped
   scratch slot; 49 cycles with zero poison and zero MMU faults), the
   2799-word pack completes (2799/2799), engine-global completion plus
   keep-done-across-recycle produced the first `MME-PACK-REARM`, the fixed-CB
   region is aliased, and the released calls run macros through to
   **`DRAW_IAB` (`mac=0x22`)**. Two synthesized-prelude defects were then
   fixed: the SPH-BIND prelude self-destructed because an auto-dropped run
   broke its kept/final count (`444ae2c1`), and the stage block was silently
   skipped by a double-counted budget; with both fixed the prelude emits 84
   words and the DS stage VAs populate (one validated boot carried the full
   post-REARM chain, `mac=0x22` and `DS 86040624`). The **DS stage-0/1 image is
   now authored and live**: the module writes a VTG SPH at `family+0x900`
   (`SPH-AUTHOR`, first word `020a0481`), rewrites the window's own later
   `0x2054` slot-1 bind to the authored page (`SPH-SLOT1-REWRITE`), and the DS
   latch reads the authored image for both vertex slots (`DS-IMAGE
   st0=st1=020a0481 code=ff007321`; the DS value fell
   `0x86040626 -> 0x84000420`), reproduced on two boots. The release path is
   now host-deterministic when the pack completes: a saved-window release
   carrier snapshots the held window at `MME-CALL-HOLD` and re-submits it with
   the calls released once the pack is resident (c772: `MME-CARRY-SAVE
   win=240 held=68` -> `MME-CARRY-FIRE mode=release` -> synthetic `GR LAUNCH
   push=0x6d6d6500` -> `MME-PACK-REARM` gen=5 -> DS `0x84000420` ->
   `MME-CARRY-COMPLETE`), and the held-CALL census plus the SA[34] golden fill
   prove the `DRAW_IAB` call and its target are present
   (`MME-CALL-TARGET slot=34 method=0x3910 client=0x265 golden=0x265
   used=0x265`; `MME-GOLDEN sa-fill slot=34 entry=0x265`). **The draw macro
   now executes end to end.** c788 proved `DRAW_IAB` (`mac=0x22`) running on
   the released held window after the `MME-DRAW-PLAN`/`MME-DRAW-MOVE` reorder
   (`MME-FAST ... mac=0x22 run=1`), and the per-stage SPH disable (TCS off,
   `45dbcdcd`) clears the DS latch entirely — the `0x84000420` was the
   synthesized TCS bind. The DRAW_IAB body decodes with the public Mesa MME
   toolchain (`mme_tu104_sim`): slot 34 (`0x265`) emits 8 draws of 3 vertices
   (`SET_VERTEX_ARRAY_START` 0..21, `DRAW_VERTEX_ARRAY` 3). A synthetic
   full-RT viewport (`dab4a02c`) and a release chained after any GR launch
   (`3481e62d`) complete the replay. **The 11-16 wave then proved the host-side chain end to end.** The real
   frame pushes are admitted: the colour-target bind is persisted from an
   earlier trusted push (`RT-PERSIST`; the client binds the target once, not
   per frame), draw markers are accepted inside counted method runs, and the
   14.8-thousand-word window is admitted and replayed as 40 chunks with a
   data-led start snap (`WIN-START-SNAP`) and a 128-slot candidate ring. The
   beef draw lane latches a **clean DS** (`DS-FAST2 ... ds_after=80000000`,
   c963) at the live-derived GS attribute map (maps=6), with no SPH18; the
   draw anchor now moves the call after the first `0x3810` vertex-stream run
   and the raster enables are emitted. Capture-less boots get a **golden
   2799-word MME pack** built from the golden library (`MME-GOLDEN`,
   `MME-PRELUDE`), and the chain `MME-CALL-HOLD -> MME-CARRY-SAVE ->
   MME-CARRY-FIRE -> MME-PACK-REARM -> MME-SA-REARM` fires; the prelude latch
   survives the per-fire channel recycle (`MME-LATCH-KEEP`) and every
   admitted-window chunk is forwarded in order. **The late-11-16 wave crossed the guest submission gap.** An offscreen
   SDL EGL/GBM shim (`GZ_EGL`) gives the guest a real NVIDIA GL context
   without Xorg/DDX (`GL_RENDERER: NVIDIA GeForce RTX 2080 SUPER/PCIe/SSE2`,
   `GL_VERSION: 4.6.0 NVIDIA 570.144`). The real GZDoom draw
   window then surfaced: 12068 B at push `0x402f9d8` (3017 words), carrying
   no `0x3910/0x3914` write. Its draw is an IMMD (op 4) CALL to method
   `0x3800` (`imm=0xd48` = 3400) plus CALL slots 44/57/58 (`0x3960`,
   `0x39c8`, `0x39d0`), 7x `0x1b00` inline uploads, and state words. The
   window carries no colour-target bind of its own, so RT-gated admission
   had refused it (it retired through the compute-QMD lane); recognition now
   covers the real marker (`0x3800` op=4 with `imm>=0x100`, plus the three
   secondaries; `0x3910/0x3914` kept), admission happens on the real marker
   even without a bind, the CALL-bearing chunk is forced first, and every
   chunk is replayed verbatim. c1025 receipts: `GL-FLUSH ... admitted=1`,
   `DRAW-WRITE ... m=0x3800 op=4 data=0xd48`, `3D mark admitted (CALL(0)
   0x3800 draw marker)`, `3D stream chunked` (4 chunks), `3D chunk launch
   ... draw=1`, `MME-CALL-ARGS slot=0 data=0xd48`, `MME-EXEC-CALL slot=0`.
   **CALL(0) no longer wedges**: eng89t resolves the CALL(0) immediate as an
   IR address through the client SA[0] (then golden) and elides an op=4
   CALL(0) whose body is not resident for this launch to a NOP
   (`MME-CALL-UNMAPPED ... reason=not-resident`) so the ladder continues.
   On c1026/c1027 the real draw's CALL(0) entered its captured macro
   (`macro-status=00000004`, `mpc` 0->4) without trapping, and c1027
   produced the first DS with real stage data (`DS-FAST2
   ds_after=83044206 stage=015e0900,015e0a00,015c0400`). The trap code
   `0x80001528` is decoded as the sticky `NV_PGRAPH_TRAPPED_ADDR` latch
   (bit31 INVALID, subch 0, method `0x1528` = `SET_SHADER_EXCEPTIONS`), not
   a cause/PC; the surviving wedge is the synthetic golden macro body
   (`badf1201 pc=513 mac=0xf1`) on a non-CALL(0) launch. **Remaining gap
   (precise):** the client's per-draw MME macro body was never captured —
   the 59580-byte prelude carries only the 12 setup macros (573 code words,
   pc 0..0x98), the draw push has no `0x114/0x11c`, and `0xd48` is a macro
   length/argument, not an IR entry. The engine has the real draw method
   stream but not the body to execute. Next: capture the per-draw `0x114`
   upload (every beef push plus the X/2D channel) or implement/verify the
   MME64 body, install it before the draw launch, then check `DS-FAST2
   ds_after=8[01]`, `GUEST-WIT va=0x15d`, `wrote>0`, `px0!=0`. No vGPU
   surface store or pixel is proven yet (`wrote=0`, no `px_nonblack`); the
   pack-completion and X-start lotteries still gate run rate.
## 4. The channel and object picture

* **Every submission lives on a channel**: a GPFIFO ring plus engine objects,
  with a USERD the driver advances its put pointer in and a doorbell the host
  module traps. Channels are typed by engine: a graphics channel carries 3D
  state and draws; copy-class channels carry memory movements.
* **The graphics object class** the guest's 3D stream binds is the Turing
  graphics class, `0xC597`. Streams now come from both the **X server's
  channel** and the **direct GL client's own channels** (`0xbeef0100` GR plus
  the `0xbeef0101`/`0xbeef0102` CE siblings); the 2D present/readback work
  rides lighter 2D-class and copy-engine shapes.
* **Display and modeset** `[live]`. The guest's modeset path is served by an
  emulated display engine: the display push-buffer channels (core `0xc57d`,
  window `0xc57e`, immediate/window `0xc57b`) are registered, their push
  buffers parsed, and the notifier/`UPDATE` completion authored. The arm is
  class-aware (the window class has no NOTIFY bit; a bound notifier is the
  arm), and the X DDX's `0x8000 -> 0` notification completion is authored.
  This is what lets nvidia-modeset/NvKms register (`/dev/dri`), X settle and
  GLX clients obtain a real GL context. The display-capability seam is
  parameterised in the campaign configuration.
* **Cells of state**: 3D streams are long—hundreds of method words per draw —
  and mix state binds (viewport, render target, ZS, blend/ROP), program and
  constant binds, vertex/index streams and draw-issuing methods. The capture
  machinery recognises the init-shaped operands today; the per-draw state
  vocabulary is being extended ([G-B in the plan](
  ../docs/04-implementation/05-graphics-execution-plan.md)).
* **Synchronisation**: tracking semaphores, notifications and fence values
  written by the engine; the guest's swap/present waits sit on top of those.

## 5. Completion, fences and presents

The acceptance signal is the **engine-authored release**: a semaphore the
engine writes when the work completes. For GL, completion flows through the
channel's semaphores/notifications to the X server and the app's swap wait;
for Vulkan, the client's fence value is released; for CUDA, the launch's
release group wakes the client. The emulation relays engine completions into
guest-observable memory (MSI-X plus a poller), and the guest resumes from
there.

For the display path, completion is the notifier write and `UPDATE ->
FINISHED`; a completion event deferred by the reply path is force-retried
until it posts, so the X server's mode set finishes. For the X DDX's own 2D
push buffers, completion also requires the GPU-written engine get word to
advance and the notifier to be recycled to `0xffff` after a kick; both are
host-side levers now, and a diagnostic write of the get word released the
DDX's reserve loop. For a windowed GL client the present is a kick; the GSP
event-IRQ fix now sets the RISC-V SWGEN0 IRQSTAT/IRQMASK/IRQDEST and latches
the CPU-tree leaf, so the guest services the event and glxgears completes
swaps, and the GR backend no longer times out (the pair-close/pair-safe
   replay fixes are default ON; draws retire in 3-2400 ms). The stock GLX
   path brings up on a good boot (`glxinfo -B` OpenGL 4.6.0 direct
   rendering; the current direct-GL stack measures **0.255 FPS** in
   `glxgears`, r64-r72, not the older ~520 FPS figure; the Xorg channel-idle
   WAIT count is
   zero), the DDX 3D replay renders and reads back a pbuffer pixel
   (`pixel=ff0000ff`), the off-screen frame path produced non-black animated
   frames and captured videos (45.4 s and 50 s), the RM write-lock holder
   (Xorg in the DDX vidheap scrub wait) is fixed (`df6e71bb`), the X
   DDX/ScreenInit stability walls are closed, and the direct-GL ring/USERD
   machinery is hardened. The MME pack completes and the draw macro runs, and
   the authored DS stage image is live for both vertex slots; the released
   replay executes the `DRAW_IAB` (`mac=0x22`) with a synthetic viewport, and
   the 11-16 wave proved the whole host chain deterministic (admission of the
   real pushes, clean DS, golden pack, CALL hold, carry fire, SA re-arm). The
   late-11-16 wave then crossed the guest submission gap: a real NVIDIA EGL
   context without Xorg/DDX, the real GZDoom op=4 `CALL(0)` `0x3800` draw
   admitted and replayed, `CALL(0)` entering its captured macro without
   trapping, and the first DS with real stage data. The **GL pixel gate closed on 2026-11-18** (`b5a68b9a`): a stock guest
   `glReadPixels` now reads a non-black frame produced by the physical engine
   through the emulated vGPU (`GL_FRAME nonblack=291840 px0=(255,0,0)`, two
   consecutive boots; live `t/04` was green on that proof,
   `EXPECT_GL_PIXELS=closed`, re-confirmed by the r62b two-boot proof; the
   latest full acceptance run (2026-11-20 19:49Z) is red on the readback
   pin/copy race). The 2026-11-22 wave moved presentation to a guest
   virtual-display program (deterministic mode parity, VBO gate green), and
   the 2026-11-24/25 wave closed the partial-MME/DS-poison class: the client's
   captured macro body executes from a resident pack (`cb95d43a`), the
   guest-RAM file layout was corrected to its real 2 GiB base, state-window
   admission makes the real draw windows admit and retire, and the synthetic
   `DRAW_IAB` executes with zero DS fault (vid169). The 2026-11-26 → 11-29
   wave then exonerated the synthetic store path by elimination (constant
   banks, VTG body, position-only shader, vertex bind, GS/TCS; 0/900 FBO
   pages), falsified the white-colour store, showed the client's own draw
   path faults in its program page (`fault_et=0xd`), and reproduced 209
   guest-page stores on the era stack (guest 6.8.0-149, 3 GiB map,
   source-rebuilt vid76 module) while a host dump of the resolved 1552x991
   scene surface was noise only. The **current wall is the GLX X11 window
   map/present**: the X server stalls in the DDX GPU-channel wait on both
   151-rebuilt modules and GZDoom hangs at `Creating window [640x480]`, while
   GL context probes without a mapped window pass. A reboot to host 6.8.0-149
   (where the original vid76 module loads) is requested and awaiting
   approval. The boot lottery (~1/3 good boots) is the other limiter.

During bring-up the module also carries a **diagnostics-only mirror** for apps
that spin on a shared progress word; it exists so a run can proceed while the
natural completion path is being finished. The 60-fps milestone explicitly
requires it switched off, along with any external poke.

## 6. Where the frontier is (ranked walls)

> **Superseded 2026-12-03.** The ranked walls below are the 2026-11-25 →
> 11-29 record. They were closed by the host BAR1 GMMU + verbatim execution
> plane pivot: real GZDoom and DOOM 1 frames now present on a 1080p60 virtual
> display, and OpenGL + CUDA 12.8 coexist in one boot (§71). Read the wall
> list as history; the live status is §71 and the tables in §7/§8 below are
> updated to match.

**Closed - the GL pixel gate (2026-11-18).** The long per-draw-MME-macro
investigation ended without that body being needed. The host archives the
first accepted window that carries the client clear (0x19d0) or the direct-GL
CALL(0) marker and replays it when a later window of the same channel carries
neither (`f2a4f1be`, `sema_gl_win_keep`; receipt `GL-WIN-SELECT keep ...
clear=0 call0=1 win=369 alias_gen=1`); the engine clear then stores red on
the guest surface (`OUT-UNCH ... guest=ff0000ff`, `GUEST-WIT retire ...
changed`); the CE D2H readback follows the copy's source VA rather than the
X-screen guess (`b5a68b9a`, `RB-SURF adopt`), with a generation-pinned
snapshot (`439c52c9`) and the low-aperture fence delivered with the copy
(`7fa7528e`, `439c52c9`; the driver's measured ~11 s wait fell to 2.3-7.2 ms
in the winning boots). Two consecutive boots read `GL_FRAME nonblack=291840
px0=(255,0,0)`; live `t/04` was green on that proof (`EXPECT_GL_PIXELS=closed`; the latest full run is red on the readback pin/copy race); the gate was re-verified in r27e/r28d/r29c/r31b; the proof frame is `r23j-artifact/{frame.raw,ppm,png,mp4}`. The
per-draw macro body remains a research path (`[wip]`), not a pixel blocker.
The boot lottery (an engine store after the guest's read, or no store at all)
survives as a hardening item.

**The remaining walls are measured, not guessed (2026-11-25).**

1. **The native-X11 buffer/display deadlock** `[closed by the virtual-display
   route]`. On one vGPU pDevice the buffer-location path needs a bound
   GPU-screen association whose `ScreenInit` flips the shared nvClip
   `screens[0].modeNum` odd, and an odd word makes every buffer-object
   allocation fail (`GL_OUT_OF_MEMORY 0x505`, `NULL` map). Even parity without
   the association leaves the GLS adapter set with no render device. The
   project therefore presents through a **guest virtual-display program**
   instead, and the mode-parity gate + the campaign module made the VBO gate
   green: `glBufferData(data)` `err=0`, `glMapBufferRange` non-`NULL`, mapped
   content `0xa5`. The host `NVA080`/`NVA083` display-control lane is also
   implemented and wire-correct, but the stock DDX cannot select its virtual
   HAL because the guest kernel's TU104 class list does not advertise
   `0xA083`. Details: [`Virtual-Display.md`](Virtual-Display.md).
2. **The draw's store and the GLX X11 window map/present** `[wall]`. The
   2026-11-24/25 wave closed the earlier partial-MME/DS-poison class on the
   measured lane. The V_Init 4 GiB wave was the guest MEMSYS static config
   (`comprPageSize=0` -> alignment `0xFFFFFFFF`; fixed by serving the TU104
   MEMSYS static config). The client's own MME macro body was captured (r1793)
   and executes from a resident pack after the IRAM-gate break
   (`sema_gl_mme_iram_gate_break=1`, `cb95d43a`). The guest-RAM file layout was
   corrected to its real 2 GiB base (six measured guest pages; a 3 GiB offset
   had been wrong for the whole campaign). State-window admission
   (`sema_gl_win_state_admit`) plus the window's own
   `SET_REPORT_SEMAPHORE` apply makes the 165/258-word state windows replay and
   the real draw windows admit and retire (8-50 ms). The alias-of-alias fix
   and the j1 (VTG) bind make the synthetic `DRAW_IAB` execute on the physical
   engine with zero DS fault (vid169: `reloc=3/3`,
   `MME-EXEC-CALL slot=34 addr=0x265 mac=0x22`, `trap=80000000
   ds_esr=80000000`, no WEDGE); the prior poison was a DS fault
   (`EN+VSA+SPH18_ERR`) from the missing slot-j1 bind, not an MME data fault.
   The 2026-11-26 → 11-29 wave then closed the synthetic store hunt by
   elimination: pass-through constant banks, the VTG stage body, a
   position-only vertex shader, the vertex layout/attribute bind and the
   GS/TCS stage were each tested and exonerated, and the anchored synthetic
   draw retires with zero fragments (`0/900` FBO pages; the 2-page red sliver
   was the synthetic clear). The synthetic white-colour store was falsified,
   and the client's own draw path was shown to fault in its program page
   (`FAULT-CAP ... prog_va=0x1e8200/0x1e0200 ... fault_et=0xd`, Illegal
   Instruction Encoding) while the engine does dispatch client shaders. An
   EGL offscreen path gives a real NVIDIA EGL 4.6 context without SDL/GLX
   window creation, but its shim FBO readback is still black. The era stack
   (guest kernel 6.8.0-149, 3 GiB guest-RAM split, source-rebuilt vid76
   module) reproduces 209 `GUEST-WIT` guest-page stores with zero
   FAULT-CAP/Class Error, and read-only `gsp-phys-surf-map`/`gsp-phys-surf`
   debugfs exports let the host dump the resolved 1552x991 scene surface
   without a guest readback; that dump is noise only. The current wall is the
   **GLX X11 window map/present**: on both 151-rebuilt modules the X server
   stalls in the DDX GPU-channel wait (`Wait for channel idle timed out`; the
   `0xbfef0002` nvPush notifier class 0x3e/0x40, raw slot 19/27/77) and
   GZDoom hangs at `Creating window [640x480]`, while GL context probes
   without a mapped window pass. (A reboot to host 6.8.0-149 was requested
   then; it was superseded by the 12-03 pivot, which works on the current
   6.8.0-151 host — see §71.)
3. **Boot lottery** `[wall]`. On 2026-11-24 roughly half the boots reached a
   3D window: vid131 panicked (double fault in interrupt), vid132/134/135
   never admitted a window (GZDoom stuck at `V_Init`), vid136 soft-locked
   CPU0 in systemd. `e2fsck -fy` repairs the filesystem free counts but not
   the instability; the 2026-11-28 measurement put the good-boot rate at
   roughly 1/3 (panics at ~9 s during guest nvidia probe; QGA-dead and
   X-gate-fail boots are the other classes). The classic shape is a hung GLX
   client blocking in `poll()` on an unsignalled dma-fence `sync_file`
   (in-guest `nfds=1`, `timeout=-1`), and a DDX `Wait for channel idle`
   timeout leading to `Failed to initialize DMA` -> `Failed to allocate push
   buffer` and Xorg exit; in r70 only 0 of 5 boots reached a beef launch, r71
   reached it in 2 of 7.
4. **Sustained rate and multi-tenant presents** `[target]`. After the first
   captured frame: 60 fps in one VM with no forcing, then two VMs on two
   mediated devices with non-black frames in both.

## 7. What is proven today

| Capability | State |
|---|---|
| X server initialises on the emulated vGPU (driver DMA sanity push, ScreenInit) | `[live]` |
| Display engine serves the modeset push buffers; notifier plus `UPDATE -> FINISHED` | `[live]` (campaign configuration) |
| nvidia-modeset/NvKms registers (`/dev/dri/card0`, `renderD128`, `fb0`); `nvidia-smi -L` enumerates | `[live]` |
| `glxinfo` reports the emulated GPU with the NVIDIA renderer (OpenGL 4.6.0, direct rendering) | `[live]` |
| X brings up on attempt 1 in three consecutive cycles (`ebf3130f`) and `glxinfo -B` reports OpenGL 4.6.0 direct rendering on a good boot; the current direct-GL stack measures **0.255 FPS** in `glxgears` (r64-r72), not the older ~520 FPS figure | `[live]` |
| GSP event-IRQ fix wakes the guest poll; glxgears completes swaps | `[live]` |
| 2D path end-to-end: accelerated X fills read back via `xwd` | `[live]` |
| Guest's real GL draws forward and execute on the physical GPU (`work_gr backend_ok=5-7`) | `[live]` |
| GR backend timeouts fixed (`backend_timeout=0`; draws retire in 3-2400 ms) | `[live]` |
| DDX 3D replay executes (`section captured` + `GR LAUNCH` on `0x1000014`, 12 launches/cycle) | `[live]` |
| First real GPU readback: pbuffer `glClear(red)+glReadPixels` -> `pixel=ff0000ff` | `[live]` |
| First non-black GPU-rendered frames: 500/500 off-screen 640x480 frames per run; 45.4 s video (`r1769`) and a 50 s capture (2026-11-12) | `[live]` |
| Direct-GL GR ring `0xbeef0100` resolves; releases advance; ring/VAS anchor hardened (verified page-directory discovery, eager push pins, per-rank scans) | `[live]` |
| Client-allocated USERD resolved from the channel's memory objects (`hUserdMemory`/`userdOffset`); foreign-USERD adoption skipped; aperture-aware wire fallback | `[live]` |
| Guest adapter init with the all-sysmem instance configuration (`RMInstLoc`) — the BAR2-verify trap | `[live]` |
| X DDX idle-DMA/ScreenInit, USERD-latch lifetime, re-probe thrash, Xorg kernel-mode spin (GET-past-PUT) and flip-event walls closed; X green for >10 minutes (`13a0c5d6`, `acb51d53`, `6ebc7cd4`, `770d6b4a`, `b9213c57`, `29690635`) | `[live]` |
| Captured GL sections execute on the engine (`GR LAUNCH submitted` / `GUEST GR LAUNCH OK`); data window populated (`n_data` 0 -> 1024) | `[live]` |
| Client push bodies decode as real GR method streams above 10 GiB through the VAS walk (live-PA bound raised to the registered guest-RAM top, `436cbf9d`; lookalike gate `7d27df77`) | `[live]` |
| Direct-GL submission fully decoded: nine NV906F entries tile one contiguous buffer; no method-grammar draw header in any push; per-frame work is data-block blobs + real state pushes (324/476/728 B) invoking MME macros; QMD-carrier hypothesis refuted | `[live]` |
| Recycled direct-GL pushes recovered (content-gated FB-shadow rescue `e1eac368`, LOW-band rescue `b7f09616`); client draw-state push opens a `C597` section, captures and is marked for the verbatim 3D lane | `[live]` |
| Direct-GL state push reaches the engine with the golden MME overlay (`GR LAUNCH submitted` + OK; MME-PRELUDE pack 1701 IR words; MME-GOLDEN slot 0 accepted) | `[live]` |
| `CODESRC` fault-park class prevented: suspect program page relocated to the engine-mapped window-0 shadow (`17c7ed7c`; validated boot 31 relocations, 51 GR launches, 79 GP_GET advances, 0 `FAULT_PDE`, 0 `WEDGE-REARM`, `backend_ok=35`) | `[live]` |
| RT routing tested and refuted as the store cause: RT0 bind verified 16x with correct target/geometry, still 61/61 `wrote=0` | `[live]` (negative result) |
| GZDoom passes `V_Init: allocate screen` with GL 4.6.0 when shared nvClip `modeNum` is even | `[live]` |
| RM write-lock holder identified (Xorg in the DDX vidheap scrub wait) and fixed (`df6e71bb`) | `[live]` |
| GL section capture: the X channel's `0xC597` stream decoded | `[live]` |
| Verbatim 3D method-stream replay retired by the engine (no MMU fault) | `[live]` |
| Synthesized launch executes real `sm_75` SASS; Turing `V3` program header accepted | `[live]` |
| Emulated FB/GART sizing traps fixed (FB info replies in KB; GART default 256 MiB), removing the 4 GiB guest-allocation class | `[live]` |
| Multi-part MME keep-window: multi-frame windows admitted; the 2799-word pack completes (2799/2799) | `[live]` |
| Part-launch poison eliminated: client `SET_REPORT_SEMAPHORE`/`SET_NOTIFY` targets redirected to a mapped scratch slot (49 cycles, 0 poison, 0 MMU faults) | `[live]` |
| First `MME-PACK-REARM` captured (engine-global completion plus keep-done-across-recycle); fixed-CB region aliased; released calls run macros | `[live]` |
| `DRAW_IAB` (`mac=0x22`) executes on the released held window after the `MME-DRAW-PLAN`/`MME-DRAW-MOVE` reorder (c788: `MME-FAST ... mac=0x22 run=1`); the body decodes with the public Mesa MME toolchain (`mme_tu104_sim`: slot 34, 8 draws of 3 vertices) | `[live]` |
| DS stage-0/1 image: a VTG SPH is authored at `family+0x900` and the window's own slot-1 bind rewritten to it; the DS latch reads `st0=st1=020a0481` | `[live]` |
| Saved-window release carrier (held window snapshotted at `MME-CALL-HOLD` and re-submitted with calls released once the pack is resident, c772); held-CALL census + SA[34] golden fill (`client=golden=used=0x265`); synthetic full-RT viewport (`dab4a02c`); release chained after any GR launch (`3481e62d`) | `[live]` |
| Per-stage SPH disable (TCS off, `45dbcdcd`) clears the DS latch (the `0x84000420` was the synthesized TCS bind) | `[live]` |
| Real frame pushes admitted: persisted colour-target bind from an earlier trusted push (`RT-PERSIST`), draw markers accepted inside counted method runs, 14.8-thousand-word window admitted and replayed as 40 chunks (`3D stream chunked ... -> 40 chunk(s)`), data-led start snap (`WIN-START-SNAP`), 128-slot candidate ring | `[live]` |
| Clean DS on the beef draw lane after the full-window chunking (`DS-FAST2 ... ds_after=80000000`, c963) at the live-derived GS attribute map (maps=6), no SPH18; draw anchor after the first `0x3810` and raster enables emitted | `[live]` |
| Golden 2799-word MME pack on capture-less boots (`MME-GOLDEN overlay`, `MME-PRELUDE pack ir_words=2799`); `MME-CALL-HOLD -> MME-CARRY-SAVE -> MME-CARRY-FIRE -> MME-PACK-REARM -> MME-SA-REARM` fires; prelude latch kept across the per-fire channel recycle (`MME-LATCH-KEEP`); admitted-window chunks forwarded in order | `[live]` |
| Guest GL submission crossed (late 11-16): offscreen SDL EGL/GBM shim (`GZ_EGL`) gives GZDoom a real NVIDIA GL context without Xorg/DDX (`GL_RENDERER: NVIDIA GeForce RTX 2080 SUPER/PCIe/SSE2`, `GL_VERSION: 4.6.0 NVIDIA 570.144`) | `[live]` |
| Real GZDoom draw decoded and admitted: 12068 B window at push `0x402f9d8`, op=4 IMMD CALL to method `0x3800` (`imm=0xd48`) plus slots 44/57/58 (`0x3960/0x39c8/0x39d0`), no `0x3910/0x3914`; marker recognition, bind-free admission, draw-chunk-first, verbatim chunk replay (`3D chunk launch ... draw=1`) | `[live]` |
| `CALL(0)` executes without trapping: immediate resolved as an IR address through client SA[0] then golden (`MME-CALL-RESOLVE`), not-resident calls elided (`MME-CALL-UNMAPPED ... reason=not-resident`); c1026/c1027 entered the captured macro (`macro-status=00000004`, mpc 0->4), first DS with real stage data (`DS-FAST2 ds_after=83044206 stage=015e0900,015e0a00,015c0400`); trap `0x80001528` decoded as a sticky TRAPPED_ADDR latch, not a cause/PC | `[live]` |
| The GL pixel gate, closed 2026-11-18 (`b5a68b9a`): the first clear/CALL(0)-bearing window is archived and replayed, the engine clear stores red on the guest surface, the readback fence is delivered with the copy (11.03-11.05 s -> 2.3-7.2 ms), and the CE D2H copy's source VA is adopted as the readback surface; two consecutive boots read `GL_FRAME nonblack=291840 px0=(255,0,0)`, live `t/04` green; re-verified in r27e/r28d/r29c/r31b | `[live]` |
| Per-draw MME macro body capture (research path, not on the pixel critical path): never captured; the synthetic golden body (`badf1201`) remains the wedge on a non-CALL(0) launch | `[wip]` |
| The X/DDX completion edge is fixed and committed (`8a66919e`): `GR-REL-PAIR` authors the missing host release word on the same poll edge, and a bounded cross-channel fair-share stops the single forwarding slot starving the GL ring; 96 DDX launches completed in one 40 s X run | `[live]` |
| The DDX read-only retirement fast path (`f8942390`) cuts the launch from 2474-2555 ms to 10-18 ms (per-launch total p50 221 ms), verified on 40 launches | `[live]` |
| The 0.255 FPS floor is measured and its diagnosis corrected (r72b): the PBDMA fetches the `0xbeef0100` launch in ~1 ms and the engine writes the channel release; the floor was the debug-only forensic MME spin (2.8 s) plus the host no-write retirement wait (~2.45 s when the window stores 0 of 1024 pages) | `[live]` (measurement) |
| The beef read-only election (r73) cuts the zero-write retirement wait: `retire_ms` 1337 -> 12, `post_ms` 1118 -> 52 on the GL draw ring; the remaining FPS blocker is the draw's zero stores plus the engine `Illegal Instruction Encoding` fault | `[live]` (measurement) |
| The program-shadow VTG mirror (`3f34d58a`, r75): the QMD entry at `+0xb00` lies inside the VTG SPH+SASS image; the known-good VTG image is mirrored into the win0 program shadow on the GL draw ring (`SHADOW-VTG`, default 1), with 0 `Illegal Instruction` on the X/DDX lane and DDX launches at 109-131 ms; the beef lane is not yet measured | `[wip]` |
| One-pDevice structural deadlock recorded (`0ba6b534`): the buffer-location path needs a GPU-screen association whose `ScreenInit` flips nvClip `screens[0].modeNum` odd; even parity without it leaves no GLS render device. The virtual-display route is the separate path ([`Virtual-Display.md`](Virtual-Display.md)) | `[live]` (measurement) |
| Guest virtual-display program package (`7f70995b`): LD_PRELOAD `glXSwapBuffers` sink (`glFinish` + `glReadPixels(GL_BACK)` -> FIFO -> `ffmpeg`), NoScanout accelerated X config, `mode-even-gate.sh`, `globjprobe`, `glburn`, upload sink, host/guest drivers; one mdev, stock driver; the application's own GL renderer produces the pixels | `[live]` (mechanism) |
| Deterministic mode-parity gate (`61043b10`): the first X of a boot flips the word 2->3 ~0.7-0.9 s after GLS enable; a restarted X stays even — 15,458/15,458 `MODE 2` samples across the `vid1` cycle including the GZDoom window | `[live]` |
| VBO gate green with the gate + campaign module: `glBufferData(data)` `err=0`, `glMapBufferRange` non-`NULL`, mapped content `0xa5`; FBO still `0x8cdd` | `[live]` |
| Host vGPU display-control lane: `0xA083` head queries and `0xA080` config/set-surface/cleanup answered, per-vgpu surface record, pitch-linear present into the emulated BAR1 scanout window (`36dcc2dc`, merged `4c5f72ba`); wire-correct but not selected by the stock DDX because the guest kernel class list does not advertise `0xA083` | `[gated]` |
| r1783 tail-trim (`3b7310e1`): the emitted 3D window is walked with the FIFO run grammar and cut at the last complete run boundary; measured zero `Ch ... Off` data faults, zero `ILLEGAL_OPCODE`, direct-GL launches complete | `[live]` |
| r1784 KGR snapshot clamp (`841b51b5`): seven `NV_U32_MAX` entries in the physical context-buffer snapshot are clamped to 0; the 4 GiB/OOM class is gone | `[live]` |
| r1785 diagnostics (`1c4c9bd2`): BLOCKVAL with the hardware's 13-bit count plus an emitted-block dump; 0 bad words in every emitted block, confirming the window grammar and tail trim | `[live]` (diagnostic) |
| **Host demand-paged BAR1 GMMU** (`kernel/bar1_mmu.c`, `bar1_mmu=1`): `BAR3`/`PDB3` latch, Turing `VER2` walk, `MMU_INVALIDATE` zap, `DUAL_PDE_BIG` shift-8 fix; zero SPH errors, zero GPU faults (the black-pixel/`seq=17` `ESR 0x405840` class is gone) | `[live]` |
| **Verbatim GL/CE execution plane** (`gsp_phys_verbatim_gl=2`, `gsp_phys_verbatim_ce=1`): the guest's own GL and copy submissions execute on the physical engines; no guest driver change | `[live]` |
| **60 FPS zero-copy virtual-display capture**: read-only `mmap()` of `gsp-phys-bar1`, TU104 512 B GOB de-tile, isolated Intel VA-API `h264_vaapi`, no `glReadPixels` | `[live]` |
| **Non-black window/screen pixels from the emulated vGPU's 3D pipeline** — GZDoom MAP01 at 94.23 fps mean on a 1920×1080 desktop; capture 60.00 fps, 0/1800 black frames, 0 tears | `[live]` |
| **Same-boot OpenGL 4.6 + CUDA 12.8 coexistence** — X + GZDoom, then `victory_mail` `rc=0` `STATUS OK` (`VADD bad=0`) on the same boot; `coexist5` and `showcase2` | `[live]` |
| Captured 1080p60 videos: `vdisp13` (30 s GZDoom) and `showcase2` (123 s driver + DOOM 1 E1M1 + post-Doom CUDA), both full-decode verified | `[live]` |
| X/GLX bring-up lottery (`modeNum` parity, the DDX channel-idle timeout, ~1/3 good boots) still limits run rate, though the video path no longer depends on the DDX present | `[wip]` (throughput) |
| Multi-tenant presents (two VMs, two mdevs, non-black frames in both) | `[target]` |
| Windows/DirectX guests | `[planned]` |

## 8. What is not claimed

> **Updated 2026-12-03.** The 11-29 "no window pixels / no video" statements
> below are superseded: non-black window pixels and 1080p60 videos now exist
> in the measured configuration (§71). What remains unclaimed is stated after
> the historical record.

* **Historic (2026-11-18 → 11-29).** At that point no **window/screen** pixel
  had been produced by the emulated vGPU's 3D pipeline; every vGPU screen
  capture was black. The proven result then was a **guest GL readback**
  (`GL_FRAME nonblack=291840 px0=(255,0,0)`, two consecutive boots) and the
  off-screen pbuffer videos (45.4 s and 50 s), not a windowed X capture. The
  2026-11-22 virtual-display gates were green up to the partial-MME-pack wall
  (1608/2805 IR words), the MME priv-error poisoned the lane, GZDoom stopped
  at `V_Init: allocate screen`, and the capture sink produced zero frames.
* **No frame-rate claim beyond the measured runs.** The 94.23 fps GZDoom mean
  (`vdisp13`) and the 60.00 fps capture are measurements of those specific
  runs on the reference host (RTX 2080 SUPER, TU104, stock guest 570.144);
  they are not a general performance guarantee. `glxgears` on the old direct-GL
  stack measured 0.255 FPS; that figure is history, not the current result.
* **Not yet claimed:** multi-tenant presents (two VMs, two mdevs, non-black
  frames in both), an every-boot acceptance campaign for graphics, the
  Windows/DirectX path, and hardware other than the TU104 reference. The
  boot lottery (~1/3 good boots on the old X/DDX path) still limits run rate,
  though the video path no longer depends on the DDX present.
* **Not a latency/isolation claim.** The capture path is a host read of the
  BAR1 scanout surface; it says nothing about guest-visible present latency
  or per-tenant isolation.

## 9. Related pages

* [`OpenGL.md`](OpenGL.md) — the guest OpenGL path and its status.
* [`Virtual-Display.md`](Virtual-Display.md) — the virtual-display program,
  the mode-parity gate and the host vGPU display controls.
* [`Vulkan.md`](Vulkan.md) — the guest Vulkan path and its status.
* [`DirectX.md`](DirectX.md) — Windows guests and the DirectX target.
* [`Execution-Frontier.md`](Execution-Frontier.md) — the CUDA compute chain,
  proven end to end.
* [`Physical-GPU-Backend.md`](Physical-GPU-Backend.md) — the backend the work
  is forwarded to.
* [`Introduction-to-GMMU.md`](Introduction-to-GMMU.md) — channels, GPFIFO,
  engines, and page tables.
* [`Host-Module.md`](Host-Module.md) — where capture, decode and forwarding
  live.
* [`../docs/04-implementation/05-graphics-execution-plan.md`](../docs/04-implementation/05-graphics-execution-plan.md) —
  the canonical plan: gap list, three approaches, and the M-GL1..M-GL6
  milestone ladder with gates.

## 10. 2026-11-29 correction: the engine fetch is not the wall

A fresh measurement corrects the "GR launch does not fetch" reading that
drove the previous round of work. The GR engine **does** fetch forwarded
launches: the USERD `GP_GET` advances past the published slot, and the
PBDMA's own `GP_PUT/GP_GET/GP_FETCH` follow. Two host-side artefacts made
this look like a frozen channel:

* **Wrong PBDMA register window.** The diagnostics read `0x400000` on
  TU104, which returns the `0xbadf5040` read sentinel on every access. The
  live PBDMA0 window is `0x40000`: an idle engine reads
  `gp_put=gp_get=gp_fetch=2` with a valid `PB_FETCH`. After the correction
  the fetch receipt reads e.g. `gp_put=3 gp_get=3 gp_fetch=3
  pbfetch=0x102ea8 (at-block-end (walked))`, i.e. the block was walked to
  its end.
* **The recovery path killed a live FE.** When a fetched launch did not
  write its release within the poll window, `MME-PARK-FORCE` ran a hard
  TSG preempt. Measured: `FE_0=0x00000002` (`CTXSW_VLD`, not preempted)
  before the preempt; the preempt itself moved `FE_0` to `0x42`
  (`CONTEXT_PREEMPTED`) and every later launch was never fetched. The
  guard now skips the hard re-arm when the USERD `GP_GET` proves the entry
  was fetched (`MME-PARK-SKIP ... entry fetched, release missing; NOT
  preempting a live FE`), and the FE stays at `0x02` across repeated
  launches.

With the engine kept alive, the remaining wall is precisely **the MME
program and the draw window**, not the ring, runlist, USERD aperture or
RAMFC:

* Loading the client's own prelude verbatim in one four-page block
  (prelude-pack off, 3968-word cap, 3737 words) executes with no poison
  (`trap=0x1528` is the normal shader-exception write) and the PBDMA walks
  the whole block, but the end-of-block release is not written.
* The following 219-word client draw window (it carries the real
  `CALL_MME_MACRO` 0x3800/0x39c8 runs) traps on an invalid method
  (`TRAPPED_ADDR=0x000120e0`: method `0x00e0`, subchannel 1, data `0x607`),
  which escalates to the FECS priv-error sentinel `0xbadf1201` and the
  wedge recovery. The low 12 bits (`0x0e0`) are the shifted method field;
  the fault note's own class error names `Off 0x20e0`, a reserved pipeline
  method, not `0x00e0`. The sampled "MME-generated" bit was not
  substantiated, so this receipt does not by itself prove the IRAM held a
  foreign program (see §11 for the readback).
* The packed/golden image (3198 IR words, 3390-word block, four pages)
  fetches and walks, then leaves `FE_0=0` (front end stopped) and the next
  entry is not fetched; it is not executable as emitted.

The A080 display surface stayed byte-identical across this measurement
series (`sha256 5fe35efae4b111bb81eb00db0e33680af7addc3e47d9e2140542e33b6cb05160`);
the only earlier change was the client's own one-time context upload at
bring-up (`09f02352...` -> `5fe35ef...`), not an engine store. The whole-vidmem bracket does show
one changed page outside the surface on some launches (`0x14f000`,
`0x80000`), so the engine is executing real method streams; the draw's
render-target path is what is missing.

Next single defect: make the client's MME macro program resident and
correct (IRAM load / SA entry correspondence), then re-run the 219-word
draw window and require an A080-surface hash change. The synthetic
`DRAW_IAB` remains unavailable until a window carries a `CALL(0)` IMMD run
(`MME-DRAW-IAB-NOCALL`), and the external display-surface FB range still
overlaps guest GL context allocations (`walk_probe` code VA -> FB
`0x26c000`, inside `0x200000..0xa0e000`).


## 11. 2026-11-29 correction: the IRAM readback names a partial load, not a foreign program

The IRAM/SA capture was decoded against the golden library and then read
back from the live MME debug port. The capture is the client's program:
the START-ADDRESS RAM table (slots 0..53, 57, 58) matches the golden
entry map exactly, the captured code words at the entries inspected are
word-exact, and the packed image hash is stable across boots.

The remaining defect is **partial residency**. With the packed image
emitted as one 3198-word `LOAD_MME_INSTRUCTION_RAM` run, the readback gate
reports `checked=54 match=33 zero=21`, first bad slot 34 at IR entry
`0x265` (the live group reads zero while the packed image holds
`00000003 18100000 31c20300`). Re-emitting the same image as 768-word and
then 192-word runs at the same IR pointers produces the identical
33/54/21 split, so the run size is not the shape of the failure. The
engine loads every captured slot through entry `0x232` and stops before
slot 34's body; the boundary is the same on every boot and independent of
the block's total size (3441..3501 words, all fetched to block end).

Two host fixes make this measurable without burning the lane:

* A no-draw MME pack carrier (no `CALL_MME_MACRO` in its emitted window)
  now retires as soon as PBDMA0 has fetched to the block end: the host
  authors the completion word it owns (`WALKED-REL ... hpa/off`). Before
  this, a fetched carrier held the single-inflight GR lane for the full
  timeout ladder (up to 60 s); now it retires in ~100 ms.
* The IRAM gate runs on that early break, so the readback is taken before
  any draw-bearing window executes and the 33/54 split is reproducible.

The A080 display surface is still the client's own context code
(`sha256 09f02352...` at bring-up, `157fc498...` after the client's
writes in the series); no engine pixel store has landed. The video gate
is therefore still closed.

Next: dump the emitted block around IR `0x265` and compare the packed
word with the live IRAM at both the instruction and word port bases; if
the pack is emitted correctly, the next candidate is a hardware IRAM
write/partition boundary at that instruction, not the SA table. The
client calls (`CALL(0)`/`CALL(57)`) must not be released until that
slot's body is verified resident.

## 12. 2026-11-30: the partial load was the oversized block; the ~2048-word fetch wall

The partial residency in §11 is a **host block-size bug**, not an engine
IRAM limit. The packed-image block was emitted with
`sema_gl_mme_block_cap=3968`, producing 3050–3577-word pushbuffer blocks
(one 3198-word IR run, 192-word chunks, or 54 per-slot runs). The engine
processes only the first ~2048 method words of such a block: the loader
writes IR words 0..1845 and stops mid-instruction, which is exactly the
"through slot 33 at `0x232`, nothing before slot 34 at `0x265`" boundary
of §11. The boundary moved slightly with the run layout (per-slot reached
`0x266`) because the method overhead before the truncation changed, not
because the run shape or an IRAM partition changed. The debug-port
readback was correct.

**Fix:** keep each emitted block under the ~2048-word wall and let the
existing split cursor carry the program across launches.
`sema_gl_mme_block_cap=2000` with `sema_gl_mme_pack_split=1` produces:

```
MME-PRELUDE pack-part ir_words=1536/3198 sa=54 split=1
MME-PRELUDE pack ir_words=3198 runs=67 sa=54
MME-IRAM-GATE pass break gen=6 base=1 checked=54 run=0
MME-IRAM-GATE pass build gen=6 base=1 checked=54 run=1..3
```

The readback at the break now matches every covered SA entry, including
`0x232`, `0x265`, `0x364` and `0x3a3`; the build gates pass on the next
three calls-bearing windows. The one-run 2799-word golden image and the synthetic-golden image
are not needed for residency once the block is inside the wall; they were
A/B shapes for the same boundary.

**New wall after residency:** the executed draw window now reaches the
constant-buffer macros and parks the MME at IR `0x3a3` (slot 58,
`LOAD_CONSTANT_BUFFER_OFFSET`) with a clean `MME_HWW_ESR`. The host's
`nop_param_mask` + `nop_drop` pair drops the method-level
`CALL_MME_MACRO(57)` runs (`MME-CALL-DROP ... dropped_mask=0x200000000000000`)
but not slot 58, so the call that parks the engine is either a
`CALL_MME_MACRO(58)` the drop filter did not classify or a code-level
call from the client draw body. The A080 display surface still receives no
engine pixel store; the video gate stays closed.

Reproduce: `sema_gl_mme_block_cap=2000`, `sema_gl_mme_pack_split=1`,
`sema_gl_mme_prelude_pack=1`, `sema_gl_mme_golden=1`,
`sema_gl_mme_golden_force=1`, `sema_gl_mme_hold_calls=1`,
`sema_gl_mme_iram_gate=1`, `sema_gl_mme_iram_gate_advisory=1`,
`sema_gl_mme_reload_win=0`, `sema_gl_mme_load_only_emit=1`.

## 13. 2026-11-30 (r76l): ONE_INC is one call; slot 0's SA entry was stale; the park is a code-level chain into slot 58

The §12 "CALL(58)" reading is corrected by the client's own encoding. A
`SEC_OP_ONE_INC` (op 5) run is **one** call: the first data word goes to
`CALL_MME_MACRO(j)` and every remaining word feeds `CALL_MME_DATA(j)`.
The same rule makes the client's `0x114` IR uploads work (`a0100045` writes
the pointer then the code stream). The interior method words of
`a0090e72` (`0x39c8`, `0x39cc`, `0x39d0`, ...) are therefore the
parameters of macro 57, not `CALL(57)/CALL(58)/CALL(59)` triggers. The
drop/census walkers must treat op 5 as a header-only call; treating the
interior words as calls drops the whole parameter run (and starves the
macro).

With the parameter run kept and the pack resident (`MME-IRAM-GATE pass
checked=54`), the engine still parks at IR `0x3a3` (slot 58,
`LOAD_CONSTANT_BUFFER_OFFSET`) with `mme_esr=80000000`, `pc_valid=1`,
`macro_addr=0`, and the slot-58 body in `INFO2/3/4`
(`71cc0301,18c0034a,1c34238f`). The window's post-drop call census
(`MME-WIN-CALL`/`MME-WIN-CENSUS`) lists only slots 0, 37, 48, 51 (and the
3D-state calls 38-42); **no call targets slot 58**. Slot 58 is reached by
fall-through from the client's linear macro program: every slot body's
last instruction has `end_next=0`, and slot 58's first instruction
(`71cc0301`) is the first `end_next=1` terminator in that chain.

Two host defects were found around that park:

* **The pack SA table skipped IR entry 0.** Both the packed SA pairs and
  the per-window re-arm tested `sa_ent[j]` for truthiness, so slot 0
  (whose entry is the valid IR address 0) was never published. The
  engine's SA[0] was whatever the stale/pre-arm state held; a stale entry
  that points into the program makes every window `CALL(0)`
  (`SETUP_FIXED_CONST`) jump into the wrong body and park with
  `macro_addr=0`. `sema_gl_mme_sa_arm_all` publishes every present entry
  (entry 0 included) from the host table before each replayed window; the
  engine's table then matches `MME-PRE-SAN` and the CALL(0) path is
  clean.
* **A blanked slot body is not enough.** Replacing slot 58's six words
  with the Mesa end-noop pair in the packed image (`sema_gl_mme_blank_mask`,
  `MME-BLANK slot=58 entry=0x3a3`) leaves the engine parked at the same
  PC with the stub in `INFO2/3/4`. The engine fetches the instruction but
  does not complete it, so the stall is in the macro invocation/data
  context, not in the slot-58 instruction stream. The body cannot simply
  be stubbed away; the chain that enters it (and the data context that
  the earlier calls leave behind) must be resolved.

Measured receipts: `evidence-r76l1` (SA[0] stale, park moved from the
CALL(0) path to the chain), `r76l2` (blank applied, park at the stub),
`r76l3` (parameter run kept, original slot-58 body, park at 931 with the
original IR). Reproduce the r76l3 shape with `sema_gl_mme_sa_arm_all=1`,
`sema_gl_mme_call_census=1`, `sema_gl_mme_nop_drop=0`,
`sema_gl_mme_blank_mask=0`, block cap 2000, split pack, IRAM gate on.

**Next single defect:** the macro-data context of the chain entry. The
slot-58 instruction reads `LOAD0`; the chain is entered by a method-level
call to an earlier slot (the census lists 0/37/48/51) and reaches 58 by
fall-through. The next discriminating runs are: (a) stub the *entry*
macro of the chain (not slot 58) with `sema_gl_mme_nop_drop` on a boot
with `sema_gl_mme_hold_calls=0` so the drop applies to the emitted
window rather than a saved release; (b) compare the live `LOAD0/LOAD1`
provenance by dumping the MME shadow RAM at the park; (c) if the data
port is the blocker, forward the MME data-RAM/DMA setup methods
(`0x550/0x554/0x558/0x55c`) from the dropped 59 KB context-setup push,
which the host currently discards whole.

## 14. 2026-11-30 (r76l): clean-cycle confirmation — the slot-58 park is window-call independent

A clean guest cycle with the §13 build reproduces the residency and the
park in one run: `MME-PRELUDE pack-part ir_words=1536/3198` then
`MME-PRELUDE pack ir_words=3198 runs=67 sa=54`,
`MME-IRAM-GATE pass ... checked=54`, and
`MME-SA-ARM-ALL 55 slot(s) ... (SA[0]=0x0)` before every window. The
post-drop census reads `win=340 held=33 calls=67
targets=0x200000000000001 slot34=0`: only slots 0 and 57 are
window-level targets. Every launch then parks at MME `pc=2793` words =
IR instruction 931 = `0x3a3` (slot 58,
`LOAD_CONSTANT_BUFFER_OFFSET`) with `esr=80000000`, `macro_addr=0`, and
no engine store (`VIDMEM-BRACKET changed<=2/65536`, `GUEST-WIT` none,
bounce copy-out 0 changed pages).

The window-call A/Bs are all negative:

* dropping both window CALLs (`sema_gl_mme_nop_drop` bits 0 and 57 with
  `sema_gl_mme_hold_calls=0`) does not move the park;
* `sema_gl_mme_call_sel=0` (keep the captured runs) does not move it;
* the synthetic DRAW_IAB plus its clear (`sema_gl_mme_draw_iab=8`,
  `sema_gl_clear_synth=1`, `sema_gl_mme_draw_rt0=1`) is emitted
  (`MME-DRAW-IAB-CLEAR synth r=1.0 ... rt0=1`) but is never reached;
* the synthesized RT0 bind is skipped because the window already binds
  `0x800` (`RT0-BIND skipped (window already binds 0x800)`).

The park therefore precedes every window-level call: the packed linear
macro program executes to its slot-58 terminator and stops on the
`LOAD0`-predicated instruction because the macro data port is not
loaded. Dropping or repointing calls, and blanking slot 58's body
(§13/r76l2), cannot help. The coloured A080 content observed during one
X restart was client/context traffic, not a frame: it reverted to the
context baseline as soon as the prelude was replayed, while every store
witness stayed at zero.

**Next single defect:** the macro data port. Populate `LOAD0/LOAD1`
from the CALL run's data tail / the MME data-RAM-DMA state
(`0x550..0x568`), and provide a way to reset the MME PC between
launches; re-tuning window calls is closed.

## 15. 2026-11-30 (r76m): the slot-58 "park" is IDLE, and the timeout probe was overwriting the pending window

The r76l clean-cycle conclusion in §14 is corrected by a macro-status read
and a full emitted-block dump. Two independent receipts:

* **The MME is not stuck.** `NV_PGRAPH_PRI_MME_MACRO_STATUS` (0x4044b4)
  reads `pc=931, macro=0, run=0` (or `pc=2793, macro=0, run=0` when the
  prelude was built from the longer capture) at every timeout. PC 931 is
  the instruction after slot 57's `end_next` terminator; `run=0` means the
  macro returned. The INFO PC is the post-completion fetch pointer, not a
  stalled `LOAD0` read. The macro data port is populated: the synthetic
  DRAW_IAB call is the ten-word ONE_INCR run at 0x3910
  (`hdr=0xa00a0e44`, args `4,8,3,6,9,12,15,18,21,24`), and the client's
  CALL(57) runs carry their own data tails verbatim.
* **The first timeout recovery overwrote the pending window.** The GR
  alive probe (`gsp_phys_rmcall_gr_sem_push_locked`) publishes its 11-word
  block at the engine's GP_GET slot. While a forwarded 3D launch is still
  pending (`GP_PUT != GP_GET`) that write replaces the pending GPFIFO entry
  with a block at a different VA (live: slot 4's 220-word 3D entry became
  the 0x10a000 probe), so the PBDMA fetched `pbfetch=0x10a02c` and the
  channel never saw the 3D block again. `sema_gl_mme_probe_skip_pending`
  (default 1) skips the probe publish while an entry is pending and logs
  `SEM-PUSH-SKIP`; the FECS preempt/restore and the reschedule still run.

With the overwrite fixed the PBDMA does fetch the real block
(`pbfetch` reaches the block end), but the first 456-word client window
(684-word emitted block) still does not retire: `grfifo=08081602` is
stable, the DS/MME/trap latches are clean, and the release semaphore stays
0. Removing the synthetic DRAW_IAB and restarting X does not change it;
the same 220..241-word release-only launches then time out. The channel's
single-inflight GP_GET therefore stays at the unretired slot and every
later launch is published into it.

**Next single defect:** the FE execution of the first real window. It is
fetched whole with clean latches, so the FE is waiting on an in-window
operation (the `LAUNCH_DMA` inline upload family / the long zero tail)
rather than on the MME. Bisect the window families at emission, one at a
time, until the release tail retires; then re-add the draw. The A080
surface remains at the uninitialised X surface (host BAR1 is blocklinear
noise), so the video gate stays closed.

## 16. 2026-11-30 (r76n): the first 3D window's FE never decodes — the attr prelude, FLUSH_PENDING_WRITES and the "zero tail" are exonerated; the wall is the FE 3D context load

The r76m next-defect bisect is complete and negative on every emission
family; it also corrects one decode error in the r76m record:

* **The FE never decodes a window.** `FE-STATE` (read-only
  `PRI_FE_DECODE_STATE(0)`, `PRI_FE_METHOD_STATE`, `FECS_CTXSW_STATUS_FE_0`
  and the FE semaphore state) at every window timeout reads
  `grf=08081602 fecs0=00000002 (context valid, not preempted)
  fedec0=00000000 (mthd=0 fsm=0 vld=0) mme run=0`, and the MME PC stays at
  the post-pack-program pointer (931/2793): no `CALL_MME_MACRO` from the
  window ever executes. The pending release semaphore is latched in
  `PRI_FE_SEMAPHORE_STATE_A..D` while the method FIFO holds its entries.
* **Pack carriers execute; window blocks do not.** The 1900-word load-only
  MME pack carriers engine-retire in 0.3-2.8 s (`ch_rel`
  0xb/0x1a/0xc0ffee02). Every window-bearing launch (416..663-word emitted
  blocks) times out.
* **The attr prelude is exonerated.** With `sema_gl_attr_prelude=0`
  (dropping `FLUSH_PENDING_WRITES` 0x1144 and the 0x2000..0x205c
  pipeline/program binds) the first window stalls identically.
* **The "long zero tail" was a decode artifact.** The FIFO run grammar
  count field is 13 bits (28:16); a 12-bit decode splits runs at bit 28 and
  invents op-0 zero headers. The real client windows are dense (zero
  header count 0), so the 0x4 drop bit is a no-op and the r76m "drop the
  zero tail" hypothesis is closed.
* **Emission filtering is only safe on whole runs.** The first bisect
  filter dropped a 17-word 0x1100 run that ended at 0x1144 and left the
  survivor starting mid-run (`window=384->196`). The committed
  `sema_gl_win_drop_fams` filter now drops only runs wholly inside the
  named family.
* **Fetched-entry doorbell kicks do not schedule the context.** Ringing
  the work doorbell every 3 ms for 32 times while the entry was
  PBDMA-fetched and the release unset left `fe0=0x2` and
  `grfifo=08081602` unchanged; the timeout resched and the fast fresh-entry
  re-arm also fail. The PBDMA fetch and the FECS context load are
  independent.
* **Without the pack the window still fails.** With
  `sema_gl_mme_prelude_pack=0`, `sema_gl_mme_prelude=0` and the goldens
  off, the first windows fail with `fe0=00000000` (no valid FE context)
  and are completed by the failure edge; no window ever executes.

**Next single defect:** the FE 3D context load for a window launch (the
promoted GR context image is compute-shaped) or the FECS schedule for that
context. Window-call tuning, MME pack ordering, `FLUSH_PENDING_WRITES`, the
zero runs and the emission families are closed as blockers. The A080
surface remains the uninitialised X surface; the video gate is still closed.

## 17. 2026-11-30 (r76o): the context image is populated and the FE executes 3D-class blocks; the window's CALL_MME_MACRO region is the stall

The r76n "FE 3D context load" hypothesis is narrowed with engine-side
instruments that do not involve a guest window:

* **The promoted context image is populated.** The stage-4 CE read-back
  (`gsp_phys_rmcall_gr_img_probe`, now also an on-demand debugfs trigger
  `gsp-phys-ctx-image`) reads header sentinels `cafe0000` (0x04) and
  `600dc0de` (0xfc), the MAIN size `0xf2d00`, the PM size `0xd100` and the
  PATCH/MAIN/FECS/UNR VAs (0x2340000/0x2200000/0x2350000/0x23e0000) in both
  the MAIN header and the VEID0 subctx header at 0xf3000; the PATCH and PM
  pages are populated (187/1024 and 756/1024 non-zero words). The image is
  not empty and not compute-only at the header level.
* **A valid, current context still does not decode the window.** With the
  beef early re-arm disabled, the first window timeout reads
  `fecs0=0x00000002` (VLD, not preempted), `fedec0 vld=0` and a latched
  release semaphore; the FE holds the context but never starts the window.
  The early re-arm's `GR_SET_CTXSW_PREEMPTION_MODE` (CILP) does additionally
  latch `CONTEXT_PREEMPTED` and FECS_A/B recType=3 records when it fires, so
  it is never a neutral probe.
* **The 3D class and the lane execute.** A minimal TURING_A (0xc597)
  subchannel-0 release (SET_OBJECT, SET_REPORT_SEMAPHORE A..D, END) retires
  on the ladder channel (`REAL GR SEM OK`, 11 words). Releases padded with
  50-350 NO_OPERATION pairs (111-711 words) retire as well, with one
  transient 511-word failure that retired on the next size in the same arm.
  The 3D class context, the FE decode engine and the block delivery are not
  the wall, and neither is a hard block-size limit in this range.
* **The window's CALL region is the stall.** A new debugfs trigger
  `gsp-phys-gr-raw` replays an arbitrary hex method list after SET_OBJECT
  C597 with the module release tail appended. Replaying the recorded failing
  window block (347 words) reproduces `NO-RETIRE` in ~2 s with no guest. The
  recorded prelude (211 words), its setup part, its SA-ARM part and the RT0
  bind all retire. RT0 + `SET <- 0x80000000` (9 words) retires; adding the
  next pair `0x8d480e00 0x20100458` (11 words) stalls, and replacing that
  pair with NO_OPERATION retires. The pair is the client's real direct-GL
  CALL_MME_MACRO(0): the immediate 0xd48 (3400) is the macro program length
  (the established eng89s encoding), followed by the sparse macro-data image
  (`0xa0090e72 00000008 3f800000 ...`). Sending the same 11 words directly
  after a prelude that retired still stalls, so a merely resident prelude
  does not change it. The captured program is `code_words=3265`, 135 words
  short of the 3400 the call declares - one candidate for a macro fetch past
  the loaded IR; another is the macro's data extent.
* **Carrier "OK" was host-authored.** The no-draw pack carriers' `GUEST GR
  LAUNCH OK` comes from the WALKED-RELEASE path, which writes the module
  release word itself after the PBDMA fetch. It is not evidence that the
  carrier executed; the only real execution witnesses are the warm-sem
  release and the raw/sized injections.

**Next single defect:** validate the captured window as a FIFO method stream
and reconstruct the CALL_MME_MACRO run with its macro data before replay: the
present emission copies a sparse window image verbatim, and the FE stops
exactly at the CALL/data pair. The engine-side bisect is now seconds per
step (`gsp-phys-gr-raw`) with no guest. The A080 surface and video gates stay
closed; no GZDoom was started.

## 18. 2026-11-30 (r76p): the CALL run is valid; the window's own CONSTANT_BUFFER selector is the fetch wall

The r76o "the CALL/data pair stalls" reading is a **replay reconstruction
artifact**, corrected here with the host-only raw lane plus one guest cycle.

* **The `0xd48` immediate is not a program length.** It is the client's
  constant-buffer **byte offset** (`imm << 2 = 0x3520`) and the same window
  writes `LOAD_CONSTANT_BUFFER_OFFSET(0x238c) = 0x3520`. The engine-visible
  selector group (`0x2380..0x238c`, size 0x7000, VA `0x1da0000`) in the same
  window is the proof. The `code_words=3265` vs 3400 comparison measured two
  unrelated quantities and is closed.
* **The CALL(0) run retires when the program is resident.** A raw stream
  `w9 || CALL(0) imm 0xd48 || the complete 16-data-word op-1 run` retires
  (`RETIRED`, engine release) as long as the golden slot-0 body is loaded
  first with `LOAD_MME_INSTRUCTION_RAM` (15 words at IR 0). The earlier
  11-word tests omitted the 16 data words the op-1 run declares, so the
  host release tail was swallowed by the run and the FE waited for data;
  that is not an engine refusal.
* **The first real stall is CALL(57)'s constant-buffer fetch.** A window
  prefix through the selector/SET state retires; adding the client's
  `CALL_MME_MACRO(57)` run (`a0090e72` + 9 data) parks the FE. Pointing the
  window's `0x2388` selector at a mapped module page (and its size/offset at
  that page) retires the same prefix. The client's guest VA `0x1da0000` is
  not fetchable through the replayed channel's GMMU in the host-only lane;
  the macro's `LOAD_CONSTANT_BUFFER_OFFSET` then never completes.
* **Fix: translate the window's own selector (`sema_gl_win_cb_xlat`).** The
  host already aliases the 7-page fixed-CB region for its seed, but the
  client window writes `0x2380..0x238c` *after* the seed, so the raw guest
  VA wins. The new final-window pass resolves `B:C` through the same
  `gsp_phys_gr_cb_alias_locked()` alias (resolved pages, dummy zero page for
  an unresolvable tail) and rewrites C (and B) in place. A/B:
  `sema_gl_win_cb_xlat=0` keeps verbatim bytes.
* **Guest-cycle status (r76p1/r76p2).** The fix is landed, the guest GL
  stack still reports 4.6.0, `FBO complete=1`, but the window is black and
  no engine store lands. Both cycles show the same remaining blocker ahead
  of the window: the sema capture forwards tiny head slices (7-8 words) as
  load-only carriers; the WALKED-RELEASE path does not fire for them (the
  PBDMA does not walk to the block end), the single-inflight lane wedges,
  and the saved 448-word draw window never becomes the executed launch.
  The r76p2 run also emitted no `MME-PRELUDE` pack at all (the load-only
  carrier shape was disabled), confirming the pack must be drained by the
  carrier path before a window can run.

**Next single defect:** make the head-slice carrier walk to its block end
(or skip forwarding a slice that carries no client release) so the lane is
free for the saved draw window; then the landed CB-selector translation can
be exercised end-to-end. Do not re-tune the CALL grammar, the MME pack
ordering, or the zero/family filters: the CALL region is closed by the raw
witness above.

## 19. 2026-11-30 (r76q): whole-window admission, data-block resync, and the golden-pack residency gate — first engine stores from a replayed window

Three narrow defects were fixed and one new wall measured. The video gate is
still closed (the FBO readback stays black), but a replayed direct-GL window
now reaches the engine and changes FB pages with engine content.

* **The 448-word cap is conservative, not a hardware limit.** The r76o
  engine-side sweep retired 3D-class blocks up to 711 words. The r76o2
  window that stalled on the constant-buffer fetch was a 448-word block, not
  a size failure. `sema_gl_win_max_words` (default 448) admits one verbatim
  window up to the clamp (2048); with it, the client's 650-word and
  1135-word windows were replayed whole instead of being sliced into
  head/tail fragments whose fragments wedge the FE.
* **The window's data block is not method stream; resync, do not truncate.**
  The direct-GL push interleaves the client's constant/vertex DATA with the
  method stream. The 650-word window starts with a real RT bind run followed
  by raw float data; `WIN-TAIL-TRIM` cut it at word 7 (the first data word
  decodes as an overrunning op-1 run), so only the RT bind ever reached the
  engine. `sema_gl_win_resync` (default 0) applies the head-trim's
  header-plausibility rule mid-window, skips the unparseable data block and
  keeps the CALL/draw region. Measured receipt: `WIN-RESYNC old=558 new=86
  resync=5 dropped=472`, followed by `MME-IRAM-GATE pass build` and a launch
  that changed two FB pages (`VIDMEM-BRACKET launch changed=2/65536`) - the
  first engine-authored FB content from a replayed direct-GL window.
* **Golden residency is not a per-generation latch.** The IRAM gate required
  `latch_now && live_now`, i.e. the *current capture generation's* prelude
  had been emitted. The forced golden pack is generation-independent (r1788)
  and `gsp_phys_gr_mme_gen_resident()` already accepts it for a later
  capture generation, but the latch clause still dropped every later
  generation's window to a windowless load-only carrier. Those carriers are
  the ones that wedge the FE (`grfifo=08081602`), and the stuck FE then
  starves the pack loader for the rest of the boot. The gate now keys on
  `live_now` alone; a launch that emits the final part itself still keeps
  `live_now` false until its poll promotes it, so the same-launch hold is
  unchanged.
* **New wall: a small no-call clear/state window still parks the FE.** After
  the resynced 650-word window wrote two pages and retired, the following
  71-word window (`MME-WIN-CENSUS calls=0`, a clear/state push) was
  submitted with the pack resident; the FE read `grfifo=07071602` at +150 ms
  and never decoded it. The FE state after the successful window is also
  `07071602` (low byte 2, FECS preempted), not the settled `...0001` class.
  The failure edge's hard re-arm (`WEDGE-REARM ... engine ALIVE`) does not
  clear the FE FIFO, and the next draw window is then dropped as a load-only
  carrier. The single-inflight lane is not the blocker here: the FE FIFO
  state survives the re-arm.

**Next single defect:** the FE FIFO drain/reset after a content-bearing
window. The candidates, in order: (a) a post-success drain gate that does
not submit the next 3D launch until `0x400504` reads the settled class
(low byte 1), with a bounded wait and a *non-destructive* reschedule; (b) a
channel/context reset that actually clears the FE FIFO (the current
TSG-preempt re-arm sets `fe0=0x42` but leaves `grfifo=07071602`); (c) skip
the small no-call clear/state windows until the FE drain is understood, so
the draw window is not queued behind a fragment that parks the FE. Do not
re-tune the CALL grammar, the CB selector translation, the pack ordering or
the slot-58 PC: all remain closed.

## 20. 2026-11-30 (r76r): resync anchors, windowless pack carriers, the X-lane wedge, and a guest-kernel panic

The r76q FE wall decomposed into three independent defects. Two are fixed;
the remaining one is the content draw's FE semaphore wait. The latest
guest run also ended in a guest-kernel panic, so guest work is stopped
until the engine-write range is audited.

* **The r76q resync kept data as methods.** Its mid-window rule accepted
  op 0/2 zero/data words and any op-4 immediate, unlike the head trim. The
  650-word window therefore became a short block of zero method-0 writes
  plus `0x80000000` SASS CALL words, and the FE parked. The resync now uses
  the head-trim anchor (`gsp_phys_gr_win_anchor`): op 1/3/5 need a bounded
  count; op 4 anchors only a real method address (`m >= 0x100`; `0x80000000`
  is a SASS CALL, not `CALL_MME_MACRO`); op 0/2 are data. The scan also
  covers the whole window instead of the old 512-word cap. Receipts:
  `WIN-RESYNC old=558 new=7 resync=3 dropped=551` (only the RT bind
  survives), and the draw `old=1103 new=864 resync=6 dropped=239`.
* **The split MME pack must drain on windowless carriers.** With
  `sema_gl_mme_load_only_any=1` the 1536/3198-word parts go out without a
  window, the completion records (`MME-PACK-EMIT ... pack_done_gen=7`), and
  the IRAM gate passes. With the knob 0 a 7/10-word no-call window rode the
  partial pack and the FE parked at `grfifo=08081602`.
* **No-call windows are safe only after a pack completion.** The new
  `WIN-SKIP-NOCALL` drop turns them into the proven windowless carrier
  plus CLEAR-PIN; a content-bearing launch then changes 2-3 FB pages.
* **The hard FIFO clear and the drain gate do not unwedge a stopped FE.**
  `GRFIFO-DRAIN grf 08081602->08081602 waited=1500ms busy=1` and
  `GRFIFO-HARD ctl=00010001 grf 08081602->08081602`; a live-CUDA ground
  truth sample shows the settled class is low byte 1 with a moving 0xNNNN
  counter, so a permanent byte-2 is stopped, not busy.
* **The X/DDX lane is the next parking lane.** Its 352-word context window
  executes CALL runs against the beef golden image after the pack completes
  and parks the FE at `grfifo=07071602` (`mme PC 0x3a3`), so the beef draw
  is never submitted. A foreign-channel CALL hold was added; the next
  single defect is the draw's own FE semaphore wait:
  `FE-STATE timeout ... grf=07071602 fecs0=00000002 ...
  sema/b/c/d/r=0/0010c004/0/00000104 loc=0 op=4 mme=... mpc=2793` — the
  draw macro ran, then the FE waited on a semaphore. The host release tail
  already sets FLUSH_DISABLE, and its 0x104 word already has bit 2, so the
  waiting semaphore is a client-side operation; identify its VA/payload and
  satisfy or hold it.
* **Guest-kernel panic is a safety blocker.** The last even-MODENUM GL probe
  ended in `RIP: psi_group_change`, `CR2` non-canonical and
  `Kernel panic - not syncing: Fatal exception in interrupt` while active
  3D windows were executing. A wrong engine store into guest RAM is a
  plausible cause; audit every engine write against the guest-RAM map (the
  A080 alias range and the code VA walk target) before any further guest
  boot. No GZDoom was started and no video was captured.

**Next single defect:** (a) prove the engine alias/RT stores stay inside
the A080 surface range; (b) identify and satisfy or hold the draw's FE
semaphore; (c) then require an A080/BAR1 hash change with engine content
before a GZDoom launch. Do not re-tune the CALL grammar, the 0xd48
immediate, the pack ordering, the zero/family filters or the slot-58 PC.

## 21. 2026-11-30 (r77): the engine-write audit closes the A080 range; the FE latch is a pipeline release, not a value wait; the SA-arm carrier wedge is fixed

The r76r next-defect list was worked host-first. The audit now proves the
A080 alias cannot leave the display surface, the FE semaphore latch was
decoded against the class method layout, and the pack carrier that wedged
the FE is fixed by the minimal window re-arm. The warm draw still has no
client draw body, so no video was produced.

* **A080 write audit (pass).** Every declared page of the captured surface
  alias is resolved through the owner-VAS surface resolver and checked
  against the FB window `0x200000..0xa0e000`; an out-of-window page is
  replaced by the module zero page. Receipt: `SURF-WRITE-AUDIT
  va=0x121000000 pages=2025 checked=2025 rejected=0 pa0=0x200000
  window=0x200000..0xa0e000 alias=0x1580000/0x4000000`. A separate
  `RT-AUDIT` walks the first 128 words of the final window, logs every RT0
  `0x800` pair outside the alias, and redirects it to the alias when the
  reject knob is on. The head bound keeps CALL_MME_MACRO data/SASS out of
  the rewrite.
* **The FE latch is the release, not a value wait.** `FE-SEM-DECODE`
  decodes the latched address/payload with the C597 class-D layout and
  compares the module semaphore word. The warm draw's latch is the host/
  client release at the guest sem (`addr=0x1580c30`, `payload=0`,
  `class_op=RELEASE`, `flush_disable=1`, `likely_wait=0`) while
  `grf=0d0d1602` and the MME is idle at PC 2793: the FE is held by the
  pipeline flush, not by an unsatisfied semaphore value. A REPORT_ONLY
  release (`0x10100006`) A/B left the latch and FIFO unchanged.
* **SA-arm carrier fix (positive).** The 1799-word pack carrier drains when
  the host re-arms only the window's CALL slots
  (`sema_gl_mme_sa_arm_all=0`, `sema_gl_mme_sa_rearm=1`). Post-ok FE state
  is settled (`grf=02020001`) and the module semaphore word equals the
  payload. The full 55-slot re-arm is what stopped the FE 22 words before
  the release tail.
* **The warm draw still has no draw body.** `MME-CALL0-BODY ... w0..5=...
  golden0-same=1 (setup body; draw absent)`: the client's slot-0 body is
  the golden setup macro, and no DRAW_IAB slot is resident in the capture.
  The draw's RT0 was the client's FBO (relocated single-page alias
  `0x4810000`, outside the A080 alias); the audit redirects it to the
  display alias, but the release still waits because the setup macro's
  pipeline never retires. No frame is produced; the FBO/window readback
  stays black.

**Next single defect:** publish the client's real slot-0 draw body (or the
`0x3910` DRAW_IAB slot) so the warm draw's MME pipeline retires. Do not
re-tune the release operation word, the CALL grammar, the `0xd48`
immediate, the pack ordering, the zero/family filters or the slot-58 PC.

## 22. 2026-11-30 (r78): the MME shadow-control mode and a 512-word cap retire the app windows; the client's direct draw methods are present; the clear still targets the guest FBO

The r77 next-defect question ("is the client draw body missing?") was
answered with a new draw-method census and a controlled sweep of the MME
shadow-control mode. The app's windows now retire; the remaining wall is
the client clear's render target, not a missing draw body.

* **The MME shadow-control mode is a real variable.** The component's
  clear path selects `SET_MME_SHADOW_RAM_CONTROL` MODE PASSTHROUGH around
  a clear and TRACK_WITH_FILTER otherwise. The campaign had forced MODE
  TRACK. Measured on the same window: TRACK wedges every window (FE FIFO
  full, count 22); TRACK_WITH_FILTER retires the first two windows but
  the 1103-word constant upload still wedges; PASSTHROUGH plus a
  512-word window cap splits the constant upload into 57-word slices and
  every slice retires (`GUEST GR LAUNCH OK`, `ch_rel` lands). The
  mode/cap pair is now the campaign base (`sema_gl_mme_track=2`,
  `sema_gl_win_max_words=512`).
* **The client's direct draw methods are present.** `DRAW-CENSUS` names
  the draw-class methods in the emitted window. The probe window
  `push=0x403fbb4` carries `DRAW_INDEX_BUFFER_BE_A/B` (`0x268`/`0x26c`)
  and `DRAW_VERTEX_ARRAY_BE_A/B` (`0x270`/`0x274`) with the probe's own
  buffer data. The "draw absent" reading came from looking only at the
  CALL(0)/CALL(57) constant upload, not the whole window.
* **The synthetic DRAW_IAB retires and its release lands.** With the
  golden slot-34 body, a synthetic clear, an A080 RT0 bind and the
  track=2/512 base: `MME-DRAW-IAB-RES ... PASS`, `MME-EXEC-CALL slot=34
  addr=0x265 mac=0x22`, `GUEST GR LAUNCH OK ... ch_rel=0x1a`. The A080
  surface hash changes with the engine store. This is the first warm
  draw whose client release landed.
* **The clear still targets the guest FBO.** The small clear window
  retires, but its `GUEST-WIT` store is the guest FBO/state page
  `0x41b1000`, not the display surface `0x121000000`. The clear-pin
  carrier pinned the clear runs but no RT0 bind, so the clear inherited
  the previous RT. The FBO readback stays black. GZDoom's first windows
  retire; its 3D draw window still wedges. The DDX lane with
  `skip_ddx=0` writes black over the desktop; `skip_ddx=1` leaves the
  static desktop.
* **New host change (untested in a guest): `CLEAR-RT0-BIND`.** The
  clear-pin carrier now prepends the configured `sema_gl_rt0_target` bind
  (the same 0x800 group + CT select shape the synthetic draw uses)
  before the pinned clear runs, so the client clear can target the A080
  display surface. The window dump cap was raised from 640 to 2048 words.

**Next single defect:** run the clear-RT0 build with the track=2/512 base
and confirm `CLEAR-RT0-BIND` moves the client clear's store from the
guest FBO page to the A080; then the remaining wall is the GZDoom 3D
draw window. Do not re-tune the release operation word, the CALL grammar,
the `0xd48` immediate, the pack ordering, the zero/family filters or the
slot-58 PC.

## 23. 2026-11-30 (r78k–r78m): CLEAR-RT0-BIND lands the client clear on the A080; the deferred draw's release is a module-semantic mismatch; GZDoom's 3D window has no CALL(0)

The r78 next-defect was worked on the r78d `track=2`/512 base. The
clear-RT0 change is confirmed in a guest; the draw wall is narrowed to
the deferred-window release and the GZDoom window shape.

* **CLEAR-RT0-BIND works (decisive).** The pinned clear only reaches the
  clear-pin carrier when `sema_gl_mme_carrier_bare=0` (the campaign base
  had 1, which suppresses the window-derived clear-pin runs). With
  `sema_gl_mme_carrier_bare=0`, `sema_gl_rt0_bind=1` and
  `sema_gl_rt0_target=0x121000000`, the probe cycle reads
  `CLEAR-RT0-BIND target=0x121000000 1920x1080 fmt=0xe6`, then
  `CLEAR-PIN emitted 11 word(s) from window=79 (load-only)`, then
  `VIDMEM-BRACKET launch changed=1/65536` (page `0x14f`) with no
  relocated guest page changed. The clear-pin carrier is the first
  app-window launch whose store leaves the guest FBO page and reaches
  the display surface. The earlier r78d reading (clear-pin pinned only
  the `0xd80..0xd8c` runs) came from a boot where the clear was launched
  as a normal window, not the load-only carrier.
* **The deferred draw replay used the wrong release semantic.** The
  first submission of the probe draw window retires when it runs with
  the client channel release (`ch_rel=0x1a` at `sem 0x1580c30`; r78f
  shape). When the window is deferred (pack not resident at entry) and
  replayed as the saved-window release carrier, the state did not keep
  the client semaphore: the replay used the module semaphore
  (`0x10c004`/`c0ffee02`, `class_op=RELEASE`, `flush_disable=1`) and the
  FE parked with `sema b=0x0010c004 ... op=4` while the MME was idle
  (`mpc=2793`, `mac=0`) and the FIFO read `...1602`. The saved-window
  state now preserves `sem_hpa/sem_off/sem_payload` and the replay fills
  `out->sem_*`, so the deferred window executes with the client release
  (`3D-REL-D ... sem_va=0x1580c30 payload=0x1d`). **This is necessary
  but not sufficient:** the replayed probe draw still times out, so the
  app draw body leaves the FE pipeline in a state the release cannot
  settle.
* **The client's slot-0 body is not the draw.** `MME-CALL0-BODY ...
  golden0-same=1 (setup body; draw absent)` on every probe draw. The
  six slot-48 calls and the slot-57 CB loads run, then the FE waits; the
  synthetic slot-34 DRAW_IAB (which retires, `mac=0x22`) is the only
  draw body proven to complete.
* **GZDoom admission is a separate gate.** With `sema_gl_draw_synth=1`
  GZDoom's first 32 KB shader/context push is rejected
  (`3D mark rejected (beef draw-synth: no valid last colour-target bind)`,
  `DRAW-MISMATCH interior=1`) and the client blocks in GL init. With
  `sema_gl_draw_synth=0` and `sema_gl_win_rt0_admit=0`, GZDoom reaches
  the map: four `0x428b640` windows retire, then the 3D draw window
  (290..384 words) launches with the module semaphore and parks the FE
  (`MME-DRAW-IAB-NOCALL`, i.e. the window has no CALL(0) IMMD run, so
  the synthetic DRAW_IAB cannot be inserted at the E4 site). The clean
  capture is still blocked by this window.

**Next single defect:** make the non-CALL(0) draw window complete. The
candidates are (a) an E4-equivalent synthetic draw site keyed on the
window's real draw call family instead of CALL(0), with the client's
vertex-stream payload (`gsp_sema_gl_vs_call`/scan) as the vertex source,
or (b) identify the pipeline operation the slot-48/slot-57 body leaves
pending. Do not re-tune the release operation word, the CALL grammar,
the `0xd48` immediate, the pack ordering, the zero/family filters or the
slot-58 PC.

## 24. 2026-11-30 (r78n–r78q): a non-CALL(0) synthetic draw site retires the pack carrier and reaches the A080; GZDoom's own draw window still parks before its release

The r78 next-defect (a) was implemented and A/B'd host-first. The site
question is answered by measurement; the in-game draw window remains the
blocker.

* **New knob: `sema_gl_mme_draw_iab_nocall` (default 0).** It admits the
  existing E4 synthetic DRAW_IAB block on an admitted 3D window with no
  CALL(0) IMMD run. The vertex source is unchanged (`sema_gl_vs_call`,
  data-page scan, or the `draw_iab_vb` authored block); slot-34/SA and
  every relocation still fail closed.
* **First-run placement is wrong (r78n).** With the block inserted after
  the window's first complete run (the client colour-target bind, 7
  words), the launch retires but the *next* replay parks the FE
  (`grf=06061602`, client release `0x1a` never lands). The state
  window's `CALL(0)/CALL(57)` setup and pixel/DS state follow that run, so
  the DRAW_IAB executes against an unprogrammed pipeline.
* **A cached prelude alias must not be re-relocated (r78n).** The
  draw block's own `0x800` RT0 pair inherited the SURF prelude's cached
  target. That cache holds the engine alias (`<4 GiB`), so the next
  launch re-relocated an alias as a guest VA (`pair addr=0x800
  va=0x4000000 -> MISS`) and dropped the synthetic draw. Only a guest-VA
  prelude target may override `sema_gl_rt0_target` now.
* **Window-end placement works on the carrier (r78p).** Appending the
  block after the client's whole window (still before the host release
  tail) gives: `MME-DRAW-IAB-NOCALL-SITE ins=39 window=39`,
  `MME-DRAW-IAB-SYNTH ... at=39`, `GUEST GR LAUNCH OK ch_rel=0x0e`,
  `VIDMEM-BRACKET launch changed=1/65536` (page `0x80`), and a settled FE
  (`grf=0f0f0001`). The synthetic draw is the first r78 warm draw to
  change an A080-adjacent FB page without parking the FE.
* **GZDoom's own draw window still parks (r78p).** With the pack
  resident, the in-game window (`push=0x4248ab8`, 444 words) carries the
  client `CALL(0)` at window word 22 and `CALL(34)` after it, but the
  launch still times out (`grf=02021602`, `mme mpc=2793`, client sem
  `0x1580c30` payload 0). The probe's own FBO readback stays black
  (`PROBE WINDOW nonblack=0`). The synthetic body now runs in the same
  window as the client's GZDoom SPH state, which is the remaining
  mismatch.
* **The SPH-bind prelude A/B regressed the guest (r78q).** With
  `sema_gl_sph_bind=1`/`sph_version=1`, GZDoom never reaches its first
  draw push and blocks in a GLX `pipe_read`; only two stream sections are
  captured. The SPH-bind path is not the missing piece for the in-game
  window.

**Next single defect:** make the client's own `CALL(0)/CALL(57)` window
retire (the same wall as §21–§23, now measured with the synthetic draw
present). The two candidates are: (i) bind the golden VTG/FS stage images
for the synthetic body *without* the SPH-bind prelude that regressed the
X lane, or (ii) satisfy the pipeline operation the client's setup leaves
pending before the release. The A080 carrier store is not a deliverable
frame; no GZDoom video, upload or merge.

## 25. 2026-11-30 (r79a): the golden pixel-stage bind is emitted and harmless; the client draw window still parks, and a non-C597 0x280 data run follows the draw

The §24 option (i) was tested at runtime in one clean guest cycle. The
minimal golden-stage bind works; it does not move the park. A new precise
candidate is named.

* **The PS-only golden bind is emitted (positive).** With
  `sema_gl_sph_bind=0`, `sema_sph_bind_mask=0x20`,
  `sema_gl_sph_ps_auth=1`, `sema_gl_sph_vtg_auth=1`,
  `sema_gl_sph_version=1`, `sema_gl_sph_stage_disable=0x04`, the probe's
  draw window logs `SPH-AUTHOR … src=builtin`, `SPH-PS-AUTHOR … len=384`,
  `SPH-SLOT1-REWRITE`, `SPH-STAGE-DISABLE mask=0x4`, `SPH-BIND emitted …
  j5=… j1-type=0x11` and `SPH-BIND-MASK mask=0x20 j5=1`. The golden
  fragment stage and the authored VTG are bound, TESS_CONTROL is
  disabled, and the window still times out. So the bind is not the park.
* **First drawless submission retires; the draw-bearing one parks.** The
  first client submission (a resynced window without the DRAW region,
  carrying the pack part) retires natively: `GUEST GR LAUNCH OK …
  ch_rel=0x1a elapsed_ms=845`. The next submission (the full window with
  its own `CALL_DRAW_IAB` and the E4 synthetic draw) parks with
  `grf=03031602`, `mme mpc=2793 run=0`, and the stale client-sem latch.
* **Call holds and family drops do not unwedge it.** `call_sel=3` +
  `nop_drop=1<<57`, and `win_drop_fams=0x20` (drop every CALL/MME run),
  still park. An X restart creates a new GL context but does not clear
  the FE wedge (`MME-PACK-SUPPRESS … FE never idle`), so one clean
  first-draw per cycle is the rule.
* **New candidate: a non-C597 0x280 data run after the draw.** The first
  draw window carries `200d00a0` + 13 high-entropy words after the
  DRAW_IAB (window words 369..383). It decodes as op 1, count 13, method
  0x280 and the resync keeps it; C597 defines no method in 0x280..0x2b4
  (`clc597.h` jumps 0x27c to 0x2b8), so it is the client's data, and the
  FE stops on it before the release.
* **The C597 gap guard is implemented and verified (r79c).** A
  `gsp_phys_gr_c597_method_gap()` rule now rejects 0x280..0x2b4 in the
  header-plausibility and anchor tests, and in the resync's inline run
  check. Receipt: `WIN-RESYNC-ANCHOR from=376 to=388 hdr=80000800`, then
  `WIN-RESYNC old=421 new=408 resync=2 dropped=13`, i.e. exactly the
  13-word data run is dropped and the following RT bind is kept.
  The draw window still parks (`want=0x1a`, `mme pc=931`), so the run was
  a real defect but not the only one.
* **A host release carrier can race the client window.** In one boot the
  pack completed on a carrier and the module-semaphore release carrier
  fired (`GUEST GR LAUNCH OK … ch_rel=0xc0ffee02`) before the client's
  window; the client window then parked at `mpc=2793`. In the other boot
  the carrier was cancelled at pack completion and the same client
  window retired (`ch_rel=0x1a`). The carrier's module-sem tail leaves
  the pipeline in a state the client release cannot settle.
* **Separate release defect.** The first launch uses the client
  semaphore; the client's next submission of the same window falls back
  to the module semaphore because the guest sem word is already at the
  payload (forward-only guard), and the module-sem tail cannot settle.

**Next single defect:** suppress the module-semaphore release carrier
when the next client 3D window is already pending (or make the carrier
keep the client semaphore target), so the client's draw window is not
queued behind a module-sem flush. Then re-check the raster store on the
first draw window. The C597 data gap is closed. Do not re-tune the
release operation word, the CALL grammar, the `0xd48` immediate, the
pack ordering, the zero/family filters or the slot-58 PC.


## 26. 2026-11-30 (r79d–r79g): the module-semaphore release tail is suppressed on a satisfied 3D window; three consecutive probe draw windows retire; GZDoom's in-game window still parks at the slot-58 MME pc=931 wall

The §25 next defect (the module-semaphore release carrier racing a pending
client window) was implemented and verified in three clean cycles. The
carrier no longer fires ahead of a client 3D window whose release is already
satisfied, and the probe now retires consecutive draw windows. GZDoom's
in-game window reaches its own draw-ordered window and still parks at the
pre-existing slot-58 MME `pc=931` state; that wall was not re-tuned.

* **The forward-only module redirect is the defect.** The direct-GL window
  reuses its fence payload on the second and later submissions (the probe's
  `glXSwapBuffers` after the readback, every GZDoom frame). With the guest
  word already at the payload the release guard zeroed the client target and
  the launch carried `ch_rel=0xc0ffee02` instead. Cross-boot A/B (r79a vs
  r79c) showed the module-sem replay landing the pack completion immediately
  before the pending client window leaves the FE in a state the client
  release cannot settle, while the same window with the client target retires
  (`ch_rel=0x1a`). The fix keeps the client target on any beef 3D window
  whose guest release word reads at/behind the payload
  (`sema_gl_win_pending`, default on): the backend zeroes and rewrites the
  same value, idempotent for a client that already observed it. Receipts:
  `GR-REPLAY-CLIENT-SEM ... word=0000001d pay=29 (replay keeps the client
  target; module-sem tail suppressed)` followed by `GUEST GR LAUNCH OK ...
  ch_rel=0x0000001d`.
* **One cycle A/B: r79d (replay-only gate) still parked the second frame;
  r79f/r79g (any satisfied 3D window) retires it.** r79d kept the client
  target only on records marked as replays; the probe's on-screen clear is a
  fresh capture with the same payload and still took the module tail
  (`want=0xc0ffee02`, timeouts). Broadening the gate to every satisfied 3D
  window removed it.
* **Three consecutive probe draw windows retire (r79g).** One clean boot:
  `GUEST GR LAUNCH OK ... ch_rel=0x0000001d ok=1` (3.3 s, pack deferral),
  `ok=2` (854 ms, full 468-word retry), `ok=3` (808 ms, the 421→408 resync
  with the 13-word C597 data gap dropped). No module-semaphore tail and no
  `FE-STATE timeout` on the probe lane.
* **The non-CALL(0) synthetic DRAW_IAB now survives the window resync.**
  GZDoom's in-game window has no CALL(0); the E4 draw is appended at the
  window tail (`MME-DRAW-IAB-NOCALL-SITE ins=396 window=396`). The client's
  last captured run is truncated at the capture boundary and its declared
  span crosses into the appended block, so the resync parsed the synthetic
  words as the client's run data and dropped the draw (`old=460 new=200
  dropped=260`). The backend now publishes the appended block length and the
  resync compacts only the client region and carries the tail verbatim
  (`WIN-RESYNC ... old=460 new=200 resync=4 dropped=260 tail=57`). The
  synthetic block reaches the emitted window; the probe is unaffected
  (`tail=0` on the CALL(0) site).
* **GZDoom still parks at the slot-58 MME wall.** With the carrier defect
  removed and the synthetic tail carried, GZDoom's first in-game window
  (`push=0x4228e40`) launches but times out at
  `MME-REGS ... pc=931 mpc=931 run=0 ir=71cc0301,18c0034a,1c34238f` — the
  same slot-58 park class named in §23/§25, not re-tuned here. The client
  clear does land: the A080 surface content is replaced by the GZDoom
  clear (black) during the attempt; the draw never executes. `xwd` blocks
  on the wedged X server; no video.
* **Module/build/params/evidence.** r79g module sha256
  `587af5b1c853b2f74c308f43139576339b486c441fdd36c189db5edfc90c0703`
  (source `ec623a47`, 6.8.0-151). Params `/tmp/opencode/vdisp/params-r79a.txt`;
  evidence `/tmp/opencode/vdisp/evidence-r79d|r79e|r79f|r79g/` (watch logs,
  receipts, surface dumps, module sha). Guest 6.8.0-149, stock 570.144,
  `gate-init.gdb` runtime patches only; X MODENUM 2; the probe reaches
  GL 4.6.0 / FBO complete and `WINDOW nonblack=0` (the FBO clear is
  redirected to the A080 surface by design). Host clean at close; no
  reboot; no merge.

**Next single defect:** GZDoom's in-game window park at MME `pc=931`
(`ir=71cc0301,18c0034a,1c34238f`, `run=0`). The carrier and resync defects
are closed; this is the slot-58 state named in §23 and was explicitly out of
scope for r79. Do not re-tune the release operation word, the CALL grammar,
the `0xd48` immediate, the pack ordering, the zero/family filters or the
slot-58 PC.

## 27. 2026-11-30 (r79h–r79l): read-only FE/MME forensic sampling proves the in-game park is a silent front-end stop; the CB-alias and VTG/PS-mask A/Bs are negative; the A080 clear stores, the in-game draw does not

The §26 next defect was instrumented, not re-tuned. Read-only FE/MME
sampling was enabled for the GZDoom lane (`sema_mme_forensic=1`,
`sema_mme_fast_ms=200`, `sema_mme_post_ms=3000`; the IRAM debug-port probe
stayed off because it writes during a live launch) and the in-game window
was reproduced in a clean cycle. The park is a **silent front-end stop**:
the FE reports no trap, no class error, no exception and no interrupt, the
method FIFO stays full with no decode, and the MME is idle at the slot-58
prelude end. Two narrow parameter A/Bs were run on the same shape and both
are negative.

* **The in-game park, sampled (r79i).** With the draw-bearing window
  (`push=0x4229004`, 206-word resynced window, client `CALL(0)` at 298,
  `CALL_DRAW_IAB` at 345, release at the client semaphore), the launch
  times out with `MME-REGS timeout esr=80000000(pc_valid=1 illegal=0
  miss=0 extra=0) pc=931 macro_addr=0x0
  ir=71cc0301,18c0034a,1c34238f trapped=80000000
  macst=000003a3(mpc=931 mac=0x0 run=0)`. `FE-STATE timeout` reads
  `grf=02021602 fecs0=00000002 fedec0=00000000(mthd=000 fsm=0 vld=0)
  mme=00000ae9(mpc=2793 mac=000 run=0)`. `MME-FAST` records `events=0`
  for the launch and the post-timeout spin, `trap=80000000`,
  `cls=0`, `exc=0`, `intr=0`. The front end is not executing an illegal
  method and is not reporting a fault; it stops popping the remaining
  entries. The MME is idle at the slot-58 entry (the packed macro
  program's end), so the park is not an MME stall.
* **The first launch stores the clear; the in-game window stores
  nothing.** In the r79k run the first (drawless/pack) launch reports
  `VIDMEM-BRACKET launch changed=2021/65536`, i.e. the whole A080
  surface range is rewritten by the client clear; every later
  in-game draw window reports `changed=0/65536`. The surface content is
  the black clear, not engine draw content.
* **A/B 1 — the CB alias is not the blocker.** With
  `sema_gl_win_cb_xlat=0` (the client constant-buffer selector is kept;
  no alias rewrite, `WIN-CB-XLAT` absent) the same in-game window still
  parks at `pc=931` with the same `ir` and the same FE state. The
  alias mapping is therefore not what stops the front end.
* **A/B 2 — the PS-only vs VTG+PS stage mask is not the blocker.** With
  `sema_sph_bind_mask=0x22` (the golden fragment stage plus the authored
  VTG stage; the r78q full-prelude regression is not involved) the
  in-game window still parks at `pc=931`. The r79a PS-only bind and the
  VTG+PS bind behave the same on this park.
* **Downstream surface-layout defect (new, separate).** In the r79l
  boot the surface write audit rejected 523 of 2025 pages as outside
  the A080 window (`SURF-WRITE-AUDIT va=0x121000000 pages=2025
  checked=2025 rejected=523 pa0=0x121000000 window=0x200000..0xa0e000`):
  the surface alias PTEs resolved to guest VAs, not FB PAs, so those
  pages were replaced by the zero page. This is a second, downstream
  defect: even a retiring draw cannot store the A080 surface until the
  alias PTE layout is fixed. It does not explain the FE stop (the stop
  precedes the draw), but it must be fixed before any frame can land.
* **The FE stop is the current wall.** The MME's slot-57 body ends with
  an `OUT` instruction (`endNext`), and the FE's FIFO is full
  (`0x400504` count 22, read==write) with no decode; the release tail
  after the window is never executed. The r1803 `GRFIFO_CONTROL` access
  pulse (`sema_gl_grfifo_resync`) and the full clear
  (`sema_gl_grfifo_hard`) are the two bounded FE-FIFO-credit levers; the
  hard clear was already on in these runs and did not drain the FIFO.
  The next single defect is the emitted-method handshake / FIFO credit,
  not the slot-58 PC: one variable at a time, starting with the
  r1803 access pulse on a clean first-draw boot.
* **Evidence and state.** Module `587af5b1…` (source `ec623a47`,
  6.8.0-151), unchanged this session. Params: the r79a base plus
  `sema_gl_mme_cb_alias=0`/forensic (r79i), `sema_gl_win_cb_xlat=0`
  (r79j/r79l), `sema_sph_bind_mask=0x22` (r79k). Guest 6.8.0-149,
  stock 570.144, `gate-init.gdb` runtime patches only; X MODENUM 2;
  GZDoom reached `MAP01` in r79k. No video, no upload, no merge; host
  left clean (no QEMU/mdev/vgsp, `/dev/shm` empty, GPU 0 MiB), no
  reboot.

**Next single defect:** the FE's silent stop after the slot-57 macro
return (FIFO full, no decode, no trap) on the in-game draw window. Do not
re-tune the slot-58 PC, the release operation word, the CALL grammar, the
`0xd48` immediate, the pack ordering or the zero/family filters. After a
retiring draw, the separate A080 alias-PTE layout (523/2025 pages outside
the surface) must be fixed before the engine store can land.

## 28. 2026-11-30 (r80a–r80g): the A080 alias is laid out from the A080 geometry (rejected=0); the pre-launch and post-stop GRFIFO pulses are negative; the draw-order tail retires a probe window and stores engine content, but GZDoom's in-game window still parks

The §27 next defects were attacked with one host change and three
parameter A/Bs. The A080 alias-PTE layout is fixed and verified; the
GRFIFO-credit A/B is negative in both its pre-launch and post-stop forms;
the synthetic-draw tail now survives the resync and retires a
previously-parking probe window, which stores non-black engine content.
GZDoom's in-game window still parks at the slot-58 FE state, so there is
still no video.

* **A080 alias layout fixed (r80a/r80e).** The captured virtual-display
  surface is laid out by the A080 `SET_SURFACE` control (`fb_offset`
  0x200000, pitch 7680, 1920x1080), not by the guest VAS. The alias
  builder now derives page `k` as FB page `0x200000 + k*4K` and points
  the PTE at the BAR1 shadow page the display present path reads; the
  guest resolver is recorded only as a diagnostic (`SURF-A080-XLAT`).
  Every audited boot reads `SURF-WRITE-AUDIT ... checked=2025
  rejected=0 pa0=0x200000`. The r79l 523/2025 guest-VA/identity class is
  structurally gone (a resolver answer outside the window can no longer
  reach the PTE), and the r79l-style failure boot would now redirect to
  the A080 page instead of the zero page.
* **GRFIFO credit A/B negative (r80a).** With
  `sema_gl_grfifo_resync=1` the pre-launch access pulse fired only when
  the FIFO was already settled (`GRFIFO-RESYNC ... grf 01010001 ->
  01010001`), so it could not act on the mid-block stop. A post-stop
  pulse through the live PGRAPH register lab (clear `ACCESS`, re-enable
  `ACCESS|SEMAPHORE_ACCESS`) left `GRFIFO_STATUS` at `06061602`
  (FULL, count 22, read_ptr==write_ptr) unchanged. The access credit is
  not what the FE is waiting on.
* **The FE wait decoded with the register definitions.** In the stopped
  state `PGRAPH_STATUS=00000003` (STATE=BUSY, FE_METHOD_UPPER=BUSY; the
  method-lower, funnel, semaphore, CWD, RASTWOD, FB, SKED, GPC and BE
  blocks are idle), `FE_DECODE_STATE=0` (no current method), `MME_STATUS`
  CPU-upper=5 (stalled) with no MME error bit, `MME_STATUS_MACRO` PC at
  the program end and `RUNNING=0`, and `FE_GO_IDLE_INFO` reports
  `GFX_LAST_EMITTER_IS_GO_IDLE`. The FE method FIFO is full while the
  method upper is the only busy consumer.
* **Draw-order tail carried (r80d/r80e/r80g).** `sema_gl_mme_draw_order=1`
  used to append the synthetic DRAW_IAB at the last CALL run and the
  window resync then dropped it (`tail=0`). The tail now appends the
  block after the client's whole window and publishes its length, so the
  resync keeps it (`WIN-RESYNC ... tail=57`). The probe's 383-word clear
  window, which parked in r80a/r80d, now retires
  (`GUEST GR LAUNCH OK ... ch_rel=0x0000001a elapsed_ms=838`) and the
  A080 surface receives non-black engine content (416425/2073600
  non-zero components; the decoded image is the authored synthetic
  triangle and the golden fragment stage, not a GZDoom frame). The next
  submission of the same shape parks again, so the retirement is not yet
  repeatable.
* **GZDoom's in-game window still parks (r80f/r80g).** With the draw
  carried at the window tail the in-game window (`push=0x423ab58`,
  `ch_rel=0x6d`) still times out at `MME-REGS ... pc=931
  ir=71cc0301,18c0034a,1c34238f mac=0x0 run=0` with the same FIFO state.
  With `sema_gl_mme_draw_iab_vb=0` the window reports
  `MME-DRAW-IAB-NOVB` (no slot-2 payload, no scan block, no authored
  vertex block), i.e. the client's vertex payload is not in this window.
  GZDoom reached `D_CheckNetGame` but not `MAP01` inside the 110 s run;
  `sdl_cap` produced zero frames and no video file.
* **Evidence, module and state.** Kernel module sha256
  `251f05c4ddb65beffbdbddacf1aeab6f2a0d5a6cffa44228bdbce318100b2540`
  (6.8.0-151), source this commit. Params:
  `/tmp/opencode/vdisp/params-r80a.txt` (resync A/B),
  `params-r80f.txt` (client-VS draw), `params-r80g.txt` (authored VB,
  window-end draw). Evidence:
  `/tmp/opencode/vdisp/evidence-r80a/`, `evidence-r80e/`,
  `evidence-r80f/`, `evidence-r80g/`. Guest 6.8.0-149, stock 570.144,
  `gate-init.gdb` runtime patches only; X MODENUM 2. Host left clean (no
  QEMU/mdev/vgsp, `/dev/shm` empty, GPU 0 MiB); no reboot, no merge, no
  upload.

**Next single defect:** the GZDoom in-game window's FE wait, now that the
alias layout and the synthetic-draw tail are closed. The window has no
captured client vertex payload (`NOVB`) and the FE stops with the method
upper busy while every downstream block reports idle. The next
discriminator is the in-game window's own method stream and the
FE-upper handshake (a window that retires vs the same window that parks,
with the draw present in both), not the alias geometry or the tail
carrier.

## 29. 2026-11-30 (r80h–r80j): the client vertex stream is captured and present in the in-game draw window; the park is the slot-58 LOAD0 macro handshake after the draw/constant-load tail; CALL(57) drop, synthetic-draw off and a probe-free boot are negative

The §28 next defects were attacked with one host change and three live
A/Bs. The client vertex-stream capture is now independent of the MME
census budget, the scan reaches the client's own 0x04xxxxxx VA band, and
the emitted window keeps the client's 0x3810 VERTEX_STREAM_TURING call
and 0x1c00 location pair. GZDoom reached MAP01 with the stock 570.144
OpenGL driver for the first time in this state. The in-game draw window
still parks at the MME slot-58 entry, and the A/Bs show the park is not
the client-VS payload, not CALL(57), and not the synthetic draw: it is
the FE/MME macro-data handshake at slot 58 after the draw/constant-load
tail. There is still no video.

* **Unconditional VS capture (r80h).** The 0x3810 payload and the
  0x1c00/0x1c04/0x1c08 location pair are now recorded from every decoded
  beef push (`svc_gl_vs_capture`), not only from the hit-line-budgeted
  MME census. The boot shows `VS-CALL 0x3810 payload=00000000,00000000,
  08249000,00000000,04540000` and the matching stream-1 payload (base
  `...0c`), followed by `MME-VSTREAM ... stream=0 end=00000000:04930000
  base=00000000:04940000 (post-reloc)` once the pair is relocated. The
  in-game 88-word draw window carries its own `0x3810` calls
  (`[0,0,0x0bf52000,0,0x08249000]`) and a `0x1c00` pair
  (`00001014 00000000 0493000c`), so the client VS payload is present in
  the window that is replayed.
* **VS scan reaches the client band.** `gsp_phys_gr_vs_scan` now also
  considers tracked pages in the client's `0x04xxxxxx` VA band (the
  0x3810 payload family), with the same 24x20 B float2 score gate; the
  per-boot scan budget is 32 instead of 4, and the synthetic DRAW_IAB
  falls back to the sticky setup-stream base (`vsrc=sticky`) before the
  scan.
* **GZDoom reached MAP01.** With the r80h recipe (probe first, then
  GZDoom) the guest log reaches `MAP01 - Hydroelectric Plant`,
  `GL_RENDERER: NVIDIA GeForce RTX 2080 SUPER/PCIe/SSE2`,
  `GL_VERSION: 4.6.0 NVIDIA 570.144 (Core profile)` at 1280x720.
  `sdl_cap` produced zero frames and `MP4=0` because the draw window
  parks; this is the first MAP01 in this window class.
* **The first park is a draw/constant-load window.** The probe's
  143-word draw window (`push=0x422ddd0`, client direct BEGIN/
  DRAW_VERTEX_ARRAY + synthetic DRAW_IAB tail) times out at
  `pc=931 ir=71cc0301,18c0034a,1c34238f`; the GZDoom 292-word setup
  window (`push=0x4047b80`, `CALL(0) 0xc74 + CALL(57) 9` twice) and the
  88-word draw window (`push=0xd71d428`, client `0x3810` + `CALL(34)`
  DRAW_IAB) time out at the same entry. The probe's clear windows retire
  (`ch_rel=0x0e/0x1a`); every window that carries the draw/constant-load
  tail parks.
* **The stopped state is unchanged and now names the FE witness.** The
  live registers at the park: `GRFIFO_STATUS=14141602` (FULL, count 22,
  read==write 0x14), `PGRAPH_STATUS=3` (FE method upper busy),
  `FE_SETOBJ_STATE(0/2)=80000d18/80000d19` (mthd d18/d19),
  `FE_DECODE_STATE(0)=0`, `FE_DECODE_STATE_EX(0..3)=0`, `MME_STATUS=0x2d`
  (CPU upper status 5), `MME_STATUS_MACRO=0x3a3` (PC 931, macro 0,
  RUNNING=0), `FE_GO_IDLE_INFO=01000700` (last emitter go-idle). The
  MME is held at the first instruction of slot 58, which reads `LOAD0`
  (macro input word 0) and has `endNext`; the FE method FIFO stays full
  while the MME reports not-running with no wait bit. This is a
  macro-data/return handshake at slot 58 (`LOAD_CONSTANT_BUFFER_OFFSET`)
  after the draw/constant-load tail, not a fetch wall or a fault.
* **A/B 1 — dropping CALL(57) is negative.** With
  `sema_gl_win_drop=0x39c8` every `CALL_MME_DATA(57)` run is stripped
  (`3D win-drop ... list=[0x39c8]`); the probe's clear windows still
  retire, and the draw window still parks at the same slot-58 entry.
  CALL(57) is not the transition into the stall.
* **A/B 2 — synthetic draw off is negative.** With
  `sema_gl_mme_draw_iab=0` the client draw window is replayed verbatim
  with its own CALL(34) DRAW_IAB; it parks at the same entry. The
  synthetic block is not the cause.
* **A/B 3 — a probe-free boot does not initialize the GL lane.** With no
  `globjprobe2` run (r80i) GZDoom hangs at `Creating window [1280x720]`
  and no GL window reaches the host; the probe's first GL context is
  part of the working recipe. After a parked probe draw (r80h A/B window)
  the FE stays wedged: `MME-PACK-SUPPRESS ... FE never idle` for every
  later window and a GZDoom relaunch does not get past window creation.
  A fresh boot per A/B (or a working MME recovery) is required.
* **A/B 4 — dropping the draw/constant-load calls frees the window but
  not the pixels (r80k).** With `sema_gl_win_drop=0x3910,0x39c8` (the
  client CALL(34) DRAW_IAB and every CALL(57)) the probe's three draw
  windows retire (`GUEST GR LAUNCH OK ... ch_rel=0x1d` three times) and
  the probe completes instead of timing out, but `PROBE WINDOW
  nonblack=0`: the client's direct BEGIN/DRAW_VERTEX_ARRAY/END methods do
  not produce visible pixels by themselves. GZDoom reaches MAP01 again,
  but the next 395-word window still carries two CALL(0) `0x3800` runs
  and parks at slot 58; a runtime widening of the filter to
  `0x3800-0x3a00` takes effect (`3D win-drop ... list=[0x3800-0x3a00]`)
  but the already-wedged FE does not recover, so the launch still times
  out. The MME draw/constant/setup macros are both the pixel path and the
  park; the direct-method path alone is black.
* **The next discriminator.** In a fresh boot, confirm that
  `sema_gl_win_drop=0x3800-0x3a00` retires every window (release path
  healthy) and then re-express the draw as direct methods (BEGIN/
  SET_VERTEX_ARRAY_START/DRAW_VERTEX_ARRAY/END) driven by the captured
  client VS and the golden stages, or make the DRAW_IAB/constant-load
  macro return without the nested slot-58 call. A/B one variable at a
  time. Do not re-tune the release operation word, the CALL grammar, the
  `0xd48` immediate, the pack ordering, the zero/family filters or the
  carrier.
* **Evidence, module and state.** Tested module `kernel/vgsp.ko` sha256
  `fcff538f7187ee8a7f45bd7c727b66ab89346c0452fd351a697b8c239f32cd61`
  (6.8.0-151, r80h source). Params `params-r80h.txt` (client VS:
  `draw_iab=8`, `draw_iab_vb=0`, `vs_autobind=2`, `draw_order=1`,
  `nocall=1`), `params-r80i.txt` (no synthetic draw), `params-r80j.txt`
  (`win_drop=0x39c8`). Evidence `/tmp/opencode/vdisp/evidence-r80h/`
  (watch, receipts, FE registers, guest MAP01 log),
  `evidence-r80i/`, `evidence-r80j/` (watch, params, module sha). Guest
  6.8.0-149, stock 570.144, `gate-init.gdb` runtime patches only; X
  MODENUM 2. Host left clean (no QEMU/mdev/vgsp, `/dev/shm` empty,
  GPU 0 MiB); no reboot, no merge, no upload.

## 30. 2026-11-30 (r80m–r81): WAIT_FOR_IDLE drop, TRACK mode and window chunking are negative; the TU104 MME_STATUS at the park is CPU_SADDR/CPU_UPPER STALLED with no wait bits; the client's own IR/SA is already the golden program; a 1:1 host macro translator is implemented and exercised but the FE still stops

The §29 next defect (the slot-58 macro-data/return handshake) was attacked
with three runtime A/Bs and one host change. None produced a frame; the
TU104 MME register/class definitions closed the "which side is blocked"
question and the macro translator is now a working, off-by-default tool for
the next session. There is still no video.

* **A/B 1 — dropping WAIT_FOR_IDLE is negative (r80m).** With
  `sema_gl_win_drop=0x110` the drop reaches the replay
  (`3D win-drop ... list=[0x110]`) and the probe still reads `WINDOW
  nonblack=0`; GZDoom reaches MAP01 and `sdl_cap` stays at 0 frames. The
  `WAIT_FOR_IDLE(0)` in the window is not the head-of-line stall.
* **A/B 2 — dropping CALL(57) and chunking are negative (r80n).** With
  `sema_gl_win_max_words=384` the 431-word in-game window is chunked
  (`3D stream chunked ... 2256 words -> 7 chunks`). The chunk path used its
  own release identity and the first chunk timed out with
  `ch_rel=0x000c01f7 want=0x002c06b6`; the draw chunk
  (`3D chunk launch ... draw=1`) then hit the same slot-58 park. The probe
  ran on a boot where the X/GLX lane had already parked the FE
  (`pc=2793, ir=0`), so this A/B is also a **boot-lottery** witness: the
  pack-residency gate can release calls before the IRAM holds the program.
* **A/B 3 — METHOD_TRACK (track=0) is negative (r80o).** On a clean boot
  (`MME_STATUS=0`) the probe and GZDoom ran; the FE parked at 17:49:29
  with `pc=931, ir=71cc0301,...` and GZDoom never reached MAP01. TRACK
  with filtering off re-wedges; PASSTHROUGH remains the least-bad mode.
* **The park decoded with the TU104 MME register definitions.** At the
  park `0x4044b0` (MME_STATUS) reads `0x2d`:
  `CPU_SADDR_STATUS=5 (STALLED)`, `CPU_UPPER_STATUS=5 (STALLED)`,
  `CPU_LOWER=0`, all `CPU_WAIT_FOR_*` bits 0; `0x4044b4` (STATUS_MACRO)
  reads `0x3a3` (`RUNNING=0`). `0x4044a4` (HWW_ESR_INFO_EX) reads `0x4`:
  DATA_FIFO_SIZE=4 (16 KB encoded) and LOADSOURCE=MTHD, so the macro data
  FIFO is configured and the macro input is the method path.
  `0x404498` (MME_CONFIG) reads `0x1` (shadow filter enabled). Several MME
  registers (`0x4044a0`, `0x404480`, `0x40446c`, `0x404468`) read the
  hardware `0xbadf5040` sentinel in that state. The MME is idle by
  `RUNNING`, but its SADDR/UPPER method pipes report STALLED while the FE
  method FIFO is full: the blocked side is the MME-emitted method path,
  not a macro body or a load.
* **The client uploads the exact golden program.** The prelude dump of the
  in-game generation reads `ir_end=0x42a sa_mask=0x63fffefffffffff
  covered=55 code_words=3265`; its SA pairs are `[0]=0, [1]=5, [2]=0xa,
  ... [57]=0x364, [58]=0x3a3`, i.e. byte-identical addresses to the
  golden library. `SET_MME_VERSION` (0x234) reads 0 on this client. The
  replay's program is therefore the driver's own microcode, not a
  reconstruction.
* **The macro translator (r81, `sema_gl_mme_xlat`).** The window builder
  now has an off-by-default pass that re-expresses the **executed** MME
  macros as the exact class methods their bodies emit:
  CALL(57) -> NON_INC `LOAD_CONSTANT_BUFFER(0)` writes for its
  `[count][data]` input; CALL(58) -> one `LOAD_CONSTANT_BUFFER_OFFSET`
  (0x238c) write; CALL(34) -> the DRAW_IAB `BEGIN/SET_VERTEX_ARRAY_START/
  DRAW_VERTEX_ARRAY/END` sequence per count with the NV9097_BEGIN fake
  begin/end split modes. CALL(0) is left on the MME (proven safe alone in
  r80k). The pass runs after every append/reorder, so the synthetic
  DRAW_IAB tail is translated with the client runs. It is a 1:1 replay of
  the emitted methods, not a synthetic draw. Receipts: `MME-XLAT ...
  window=449->496`, `120->172`, `11->11`.
* **The translator ran but the FE still stopped (r81).** On a clean boot
  (`MME_STATUS=0` before the run) the translated probe still read
  `WINDOW nonblack=0`; GZDoom reached MAP01, `sdl_cap` stayed at 0 frames,
  and the in-game push (`0xddfd514`, 852-word capture, release
  `0x4004c30/14`) timed out with `pc=931 ir=71cc0301,18c0034a,1c34238f`
  and `ch_rel=0xff000001 want=0x0000000e` in the chunk path. The MME PC
  is stale (the translated window contains no CALL(57)/CALL(34)); the FE
  stop therefore survives removing the macro-emitted method path and the
  remaining candidates are the translated stream's own grammar and the
  chunk/release identity.
* **Evidence, module and state.** Tested modules: r80m/r80n/r80o =
  `fcff538f...` (r80h source), r81 = `30d49a9e36c154cceb4f7d79edd2f0d372a5e98359f3947efbb536be3acf75e7`
  (this entry; commit build adds a zero-count guard only). Params
  `params-r80m.txt`, `params-r80n.txt`, `params-r80o.txt`, `params-r81.txt`.
  Evidence `evidence-r80m/`, `evidence-r80n/`, `evidence-r80o/`,
  `evidence-r81/` (watch, receipts, module sha, params, guest summary/obj).
  Guest 6.8.0-149, stock 570.144, `gate-init.gdb` runtime patches only; X
  MODENUM 2. Host left clean (no QEMU/mdev/vgsp, `/dev/shm` empty,
  GPU 0 MiB); no reboot, no merge, no upload.

**Next single defect:** the FE stop after the translated window. Dump the
**translated** emitted block (not the captured window) and verify its
grammar end-to-end: every NON_INC `LOAD_CONSTANT_BUFFER` run's method
field, every direct DRAW_IAB sequence's BEGIN split-mode bits, and that
the release tail follows the last complete run. Then A/B one variable:
(a) translate CALL(0) too and disable the MME pack for translated
windows; (b) replay the translated window through `gsp-phys-gr-raw` on a
host-only ladder arm (seconds, no guest); (c) give the chunk path the
client release identity (`ch_rel=0xff000001` is the chunk witness, not
the guest's payload). Do not re-tune the release operation word, the CALL
grammar, the `0xd48` immediate, the pack ordering, the zero/family
filters or the carrier fix.

## 31. 2026-11-30 (r82): THE MME DEBUG LATCH IS THE SILENT-STOP ROOT CAUSE; THE CALL45 SIZE RELOC AND THE CROSS-WINDOW PAIR DRAIN ARE FIXED; THE GZDOOM DRAW NOW REACHES THE CLASS AND RETIRES VIA THE SOFTWARE EDGE, BUT STORES 0 TO THE A080

The §30 next defect was attacked with a host-only raw proof and five
kernel fixes. The silent FE stop after the MME pack gate is explained and
removed: the IRAM readback port leaves the macro engine stopped. Two more
real defects surfaced behind it (a constant-buffer size relocation and a
carried-open begin/end pair) and are fixed. The in-game GZDoom draw now
reaches the class and completes, but the first attempt still class-errors
on a constant-buffer write for windows without a direct selector group,
and the completion is the host's software edge, not an engine store
(`VIDMEM-BRACKET changed=0/65536`, `sdl_cap` 0 frames). No video.

* **The MME debug latch (root cause of the silent stop).** The IRAM
  readback helper enables `NV_PGRAPH_PRI_MME_DEBUG.ENABLE` (bit 1) for the
  fetch, but never disabled it. On the physical engine `ENABLE=1` reads
  back with `STATUS=STOPPED` (0x3) and the macro engine stops; the next
  macro CALL backs the FE method FIFO up with no release. Host-only proof
  on the ladder arm with a known-good golden-slot0 + CALL(0) stream:
  `ENABLE=0` RETIRED, `ENABLE=1` NO-RETIRE, clear to `0` RETIRED again.
  The helper now writes 0 after every read (`MME-DBG-OFF after IRAM read
  ... dbg=...->0`). The gate and the diagnostic probe also skip the port
  while `MME_STATUS_MACRO.RUNNING` is set, because the debug read rewrites
  IRAM_PC and redirects a macro in flight.
* **The MME is no longer parked at the IRAM-scan address.** The old
  "slot-58 park" signature (`pc=931`, `RUNNING=0`, CPU_SADDR/UPPER
  STALLED) was the gate's last read address, not a macro handshake. After
  the fix the first GZDoom draw executes macros and the GSP-RM reports
  the real fault instead.
* **CALL45 constant-buffer size relocation (r82e).** `mme-reloc
  addr=0x3968 wi=0 w=0x10000 -> 0x48a0000` rewrote the size word of
  `SET_CONSTANT_BUFFER_SELECTOR_FOR_BINDING` as if it were a guest VA.
  The class rejected `SELECTOR_A_SIZE=0x48a0000` with
  `Offset 0x2380 Data 0x48a0000 ErrorCode 0xc
  ERROR_INVALID_UNUSED_FIELD`. Only the lower address word (wi=2) is a
  VA now; size and upper stay verbatim. The same guard applies to the
  slot-44 variant.
* **Cross-window pair drain (r82h).** The class refuses a normal/normal
  BEGIN..END pair at its END when the previous pair was not drained by
  WAIT_FOR_IDLE. The host inserted the drain only between pairs of the
  same window, so the first pair of a window that followed any earlier
  pair raised `EC 0xd ILLEGAL_METHOD_IN_BEGIN_END` at END 0x1614. The
  same emitted block RETIRED on the raw lane (fresh context, no prior
  pair). A `PAIR-DIRTY-DRAIN WAIT_FOR_IDLE(0x110)<-0` is now emitted
  ahead of a new window's first BEGIN when a prior window ran a pair.
* **CALL(0) direct selector translation (r82l/r82m).** With the
  translator on, the direct LOAD_CONSTANT_BUFFER writes raced the MME's
  CALL(0) selector emission and the first CB write raised
  `Offset 0x2390 Data 0x3f800000 ErrorCode 0x3 ERROR_INVALID_OPERATION`.
  The translator pre-scans the window for the client's own
  0x2380..0x2388 selector group (already rewritten through the CB alias)
  and re-emits CALL(0) as direct 0x2380..0x238c writes before the
  CALL(57) data. This is complete for windows that carry a selector
  group; windows without one still leave CALL(0) on the MME and hit the
  same class error.
* **A draw reaches completion, but no store.** The in-game draw push
  `0xe5ca98c` (MAP01 reached) reports a first-attempt class error at
  0x2390 and a later `GUEST GR LAUNCH OK ch_rel=0x17`. The byte bracket
  reads `VIDMEM-BRACKET launch changed=0/65536` and
  `GUEST-WIT retire: 0/2036 relocated-operand guest page(s) changed`:
  the completion is the host's software edge, not engine content.
  `sdl_cap` stays at 0 frames / `MP4=48` (header only).
* **Guest recipe notes.** The guest now loads an uncompressed
  `nvidia.ko` from the modules tree (the kernel's zstd decompressor
  intermittently fails with status 22 on the compressed file while
  user-space zstd passes); `modprobe` with the package registry options
  (`RMInstLoc`, scrub-disable) is then required. X/GL context creation
  still crashes Xorg intermittently (`libnvidia-glcore` segfault); a
  fresh boot or a further X start recovers.
* **Evidence and modules.** Tested modules: `b6926fc3...` (debug latch),
  `cd8787a1...` (gate RUNNING guard), `ac64fb91...` (CALL45 reloc),
  `a4241cf4...` (pair drain), `39f9ef28...` (CALL0 translation + all of
  the above; 6.8.0-151). Params `/tmp/opencode/vdisp/params-r82*.txt`;
  evidence `/tmp/opencode/vdisp/evidence-r82{a..n}/` (watch logs with
  the raw proof, class errors, pair receipts, VIDMEM bracket, module sha,
  params). Raw proof streams `raw-*.hex`; guest 6.8.0-149, stock 570.144,
  `gate-init.gdb` runtime patches only; X MODENUM 2. Host clean at close.

**Next single defect:** for a draw window that carries no direct
0x2380..0x2388 group, derive the CALL(0) selector from the host's
fixed-CB alias (`gsp_phys_gr_cb_alias_locked` on the seeded
FIXED_CONSTANT_BUFFER VA) instead of leaving the call on the MME, so the
direct LOAD_CONSTANT_BUFFER writes are valid and an engine store can
land on the A080. If the store still reads 0, verify the vertex stream
(CALL(2)) and the viewport state on the same push. Do not re-tune the
release operation word, the 0xd48 immediate, the pack ordering, the
zero/family filters or the carrier fix.

**Addendum (r82o, module `b2a11d61...`).** The prelude's MME-CB-STATE
group already writes the host-aliased fixed constant-buffer selector
(0x2380..0x2388) before the window. When the window carries no group,
CALL(0) is now reduced to the 0x238c offset update instead of being left
on the MME (which raced its emitted selector past the direct writes).
On a clean r82o boot a draw launch retires and `VIDMEM-BRACKET launch
changed=4/65536` — the first non-zero engine store of the campaign — and
the A080 pages 0x1e0..0x1e2 carry non-zero hashes. A later window
(`push=0xe5907c4`) still raises the 0x2390 constant-buffer class error
(data 0x3f800000, EC 0x3) on launches where the prelude selector is not
in force, and then poisons the MME (`badf1201 miss=1`) on an untranslated
macro; `sdl_cap` stays at 0 frames. The remaining single defect is the
CB selector for those windows: derive it from the prelude/alias state at
build time and keep it valid for every launch of the saved window, then
decode the remaining CALL runs (CALL(2) VERTEX_STREAM and CALL(48)
SET_PER_PASS are the candidates still on the MME) if the store still
reads short.

## 32. 2026-11-30 (r82p): THE RESYNC NOW SKIPS A NON-ANCHOR RUN'S DATA WORDS AND CALL(2) IS TRANSLATED; THE HCE FAULT IS GONE AND STORES RISE TO 963/65536, BUT THE DRAW'S GEOMETRY COVERAGE IS STILL TINY

Two narrow, evidence-first fixes were landed after the r82o window dump
named the real fault. No video; host left clean; no reboot; no merge.

* **The HCE fault was a data word anchored as a macro call.** The r82o
  chunk-2 block faulted with `exceptType=0x20`, `HCE_DBG0 0x39c8`,
  `HCE_DBG1 0xc6a`: the MME executed the data word `0x8c6a8e72` as an
  op-4 `CALL_MME_MACRO(57)` with immediate `0xc6a`. The word is the first
  data dword of the client's `0x200d00a0` SASS block (op 1, count 13,
  method 0x280). The resync rejected the gap header but restarted its
  anchor scan at `r+1`, so the block's data became the next anchor. The
  fix skips the complete FIFO run (`header + count data words`) before
  scanning for the next anchor. Receipt: `WIN-RESYNC ... dropped=14`,
  anchor `hdr=80000800`; the HCE fault no longer appears.
* **CALL(2) VERTEX_STREAM is translated.** The per-frame draw's
  `CALL_MME_MACRO(2)` runs (`op 5`, method 0x3810, payload
  `[j][limit_hi][limit_lo][offset_hi][offset_lo]`) were left on the MME;
  the emitted stream location stayed 0 and the PE faulted at VA 0
  (`GPC* GPCCLIENT_PE_0 ... @ 0x0 FAULT_PTE`). The translator now emits
  the exact `VertexStreamTuring` methods:
  `SET_VERTEX_STREAM_A_LOCATION_A(j) 0x1c04+j*16 <- (offset_hi & 0xff),
  offset_lo` and `SET_VERTEX_STREAM_SIZE_A(j) 0x0600+j*8 <- (size >> 32) & 0xff,
  (limit-offset, clamped)`, two dwords each. The PE VA-0 fault is gone.
* **Measured result.** In the r82p guest cycle GZDoom reaches MAP01 with
  its own draw windows (`push=0x422ad88`), `CLEAR-RT0-BIND target=
  0x121000000` fires, the RT audit redirects the outside target to alias
  `0x4000000`, and launches retire with `VIDMEM-BRACKET launch
  changed=0..3/65536` per draw (one earlier probe launch reached
  `963/65536`). The draw is executing against the A080 alias but covers
  only a tiny page set, and `sdl_cap`/`xwd` remains 0 frames/black.
* **Next single defect.** Geometry coverage on the A080 alias: the
  translated `DRAW_IAB` counts (`4/8/3/6/9/...`) and the stream-0 bind
  (`0x1c00=0x1014`, location `0x496000c`) reach the class, but the draw
  stores only a handful of pages. Decode the window's remaining
  `CALL(44)/45/48/41/42` runs and the VTG/PS stage records on the same
  push, then require the A080 store bracket over the full surface and the
  `sdl_cap`/x11grab gate. Do not re-tune the release operation word, the
  `0xd48` immediate, pack ordering, zero/family filters or the carrier.
* **Evidence.** `/tmp/opencode/vdisp/evidence-r82{p,r}/` (watch logs,
  module sha, params, guest GZDoom log); module
  `7a933f23…` (resync fix) and `5d55e61a…` (CALL(2) translation), both
  6.8.0-151; guest 6.8.0-149, stock 570.144, `gate-init.gdb` runtime
  patches only; X virtual config MODENUM 2. Host clean at close (GPU
  0 MiB, no QEMU, mdev removed, vgsp unloaded, `/dev/shm` empty). No
  reboot request.

## 33. 2026-11-30 (r82s): THE FIRST IN-GAME DRAW ARRIVES WITH ZERO HPAS AND IS REFUSED; THE SURFACE TRACKING RUN SEES 1 OF 1024 PAGES

One guest cycle launched directly (no globjprobe warm-up), using the same
params as the earlier r82r run. No video; no reboot; host left with no QEMU and
no mdev.

* The first in-game draw window was refused:
  `launch refused: page va=0x123198000 hpa=0x0 qmd_word=36 has no Tier-1
  mapping and no captured inline data`. The refusal is a stale/zeroed HPA in
  the launch page set, not a missing guest mapping: the same VAs resolved
  moments earlier in the same guest (`page[1] va=0x123198000 hpa=0x1bb28b000`).
* The same cycle's surface tracking run reports `surf-rec incomplete` and only
  one REC-DUMP entry for the 1024-page surface (`REC-DUMP[0/1]
  va=0x121000000`), so the A080 bracket cannot cover the surface even when the
  launch is accepted.
* A host-side candidate fix was added in `svc_fwd_gr_work`: when a launch page
  entry has a zero HPA, refresh it from the matching resolved data extent
  before submit. It builds; it is not yet guest-verified, and it does not by
  itself cover QMD pointer pages that are absent from the resolved data list.
* Next: review how the launch page set's PA is populated for QMD pointer pairs
  (vs the resolved candidate list), then one guest cycle to require the A080
  store bracket. Do not re-tune the release op, the 0xd48 constant, the
  carrier fix, or the resync data-extent fix.

## 34. 2026-11-30 (r83): THE COLOUR-TARGET CONSTRAINT IS NOW KEYED TO THE BIND TARGET (HOST-PROVEN); THE SYNTHESIZED CLEAR BINDS THE SURFACE ALIAS; GZDOOM REACHES MAP01, BUT THE IN-GAME CLEAR LAUNCH FAULTS THE SM AND THE DDX LANE WEDGES. NO VIDEO.

The r82t/r82u memory-safety question was attacked as the next single
defect: the engine's colour-target store must never be able to leave the
intended surface. The fix is host-only verified; one guest cycle exercised
it end to end and moved the wall.

* **The audit was keyed to the wrong surface.** `gsp_phys_gr_rt_audit`
  resolved the redirect alias from the *current capture VA*
  (`gsp_sema_surf_va_get`). In-game the capture is a client FBO while the
  colour binds the engine executes name the long-lived X screen VA
  `0x121000000`, whose alias was built at X start under an older capture.
  The audit therefore logged `alias=0x0 pages=0` and left the synthesized
  `CLEAR-RT0-BIND` targeting the raw guest VA - a target the engine's own
  (stale or shared) page table can resolve to guest RAM, the r82u
  `0xff000000` perf-slab corruption class.
* **Per-target resolution (r83a).** The audit now resolves the alias from
  the bind target itself: an entry whose surface VA equals the target, or
  a target already inside a known alias range. A target with no own alias
  is constrained to the configured display surface's alias (the A080
  shadow the present path reads); if no alias can bound the store the
  launch fails closed through the existing pre-doorbell MISS-ABORT. The
  surface table grew to 8 entries.
* **The synthesized clear binds the alias.** `CLEAR-RT0-BIND` now calls
  the same ensure/lookup and emits the alias VA instead of the raw guest
  VA (`CLEAR-RT0-BIND target=0x121000000 emit=0x4000000 ... (alias)`).
* **Host-only proof (debugfs `gsp-phys-gr-rt-test`).** Seeding the A080
  surface entry and running the final-bytes audit over a synthetic window
  proves all three cases without a GPU claim, ladder or guest:
  `bind1 target=0x121000000 -> 0x5000000 (redirected)`,
  `bind2 target=0xdead0000 -> 0x5000000 (constrained)`,
  `bind3 target=0x5002000 -> 0x5002000 (untouched)`, `unbounded=0`.
* **Guest cycle (r83a/r83b/r83c).** GZDoom reaches `MAP01 -
  Hydroelectric Plant`; the physical backend submits 72 launches
  (`backend_ok=62`, `backend_refused=8`, `backend_timeout=15`); the clear
  window now carries the alias. The first in-game clear launch
  (`push=0xe5bf284`, 460 bytes) times out and the engine reports
  `Graphics SM Warp Exception on (GPC 0, TPC 0, SM 0): Out Of Range
  Register` / `Multiple Warp Errors`, then `Class 0000c597, Offset 0`.
  The emitted clear block is the synthesized RT0 bind plus the pinned
  clear runs; the fault is inside the 3D class execution, not a PTE fault.
* **Address-space ambiguity is the next single defect.** The client's own
  colour binds in the same boot carry small targets (`0x49e0000`,
  `0x49f0000`) that look like vidmem-aperture offsets, not VAs, while the
  A080 bind is a 4.8 GiB VA. The audit redirects both to the scratch
  alias VA. A first A/B must establish whether the C597 colour-target
  address is a VA or a vidmem offset for each memory/format form, then
  emit the matching form: raw VA (engine walk) versus a vidmem-offset
  alias inside the A080 shadow. The clear must retire with the alias
  before any more draw work.
* **The X/DDX lane is a separate wall in these boots.** The guest X
  server wedges in `NVIDIA: Wait for channel idle timed out` and becomes
  unkillable (D state in the driver); a fresh boot is required. The
  wedge reproduces with and without the GL client, so it is the known
  per-submission present wait, not the RT change: no RT-AUDIT line is
  emitted for the X channel (its windows are software-completed).
* **No video, no upload, no merge.** `sdl_cap` stayed at 0 frames
  (one early 1-frame header-only capture) and the host-side A080 read
  decodes the X root weave, not GZDoom content. Host left clean: QEMU
  stopped by exact PID, mdev removed, `vgsp` unloaded, GPU 0 MiB,
  `/dev/shm` empty, no reboot.

**Next single defect:** settle the C597 colour-target address space
(VA vs vidmem offset) with a host-only raw-lane A/B of the exact clear
block (raw target vs alias), then make the synthesized clear target the
form the engine accepts while staying bound to the A080 shadow; require
the clear launch to retire and the A080 bracket to change before another
draw cycle. Do not re-tune the release operation word, the `0xd48`
immediate, pack ordering, zero/family filters or the carrier fix.

## 35. 2026-11-30 (r84a–r84c): THE C597 COLOUR TARGET IS A GPU VA; THE RAW DISPLAY VA IS UNSAFE ON THE CURRENT ENGINE MAPPING (GUEST-RAM CORRUPTION), THE SCRATCH ALIAS IS SAFE BUT NOT ENGINE-VISIBLE, AND THE CLEAR STILL NEEDS THE MME PROGRAM RESIDENT. NO VIDEO.

The §34 next defect was attacked as stated: settle the C597 colour-target
address space with a host-only raw-lane A/B, then make the synthesized
clear target the accepted form while staying bound to the A080 shadow.
The address space is settled, but the result is negative and narrows the
next defect away from the target form.

* **The C597 target is a GPU virtual address.** The public
  `nvidia-3d` colour-target interface passes a `surfaceGpuAddress` to
  `SET_COLOR_TARGET_A`; the field is not a vidmem byte offset. The
  client's small targets (`0x49e0000`, `0x48e0000`) and the display
  surface (`0x121000000`) are both VAs in the guest's address space.
* **Host-only raw-lane A/B (r84a, no guest draw).** With the tested
  module (`e2d491e1…`) and the campaign params, the raw lane replayed the
  exact clear shape (bind + `SET_COLOR_CLEAR_VALUE(0)` + `CLEAR_SURFACE
  0x3c`) with four targets: the scratch alias `0x4000000`, the raw A080
  VA `0x121000000`, a client-like VA `0x49e0000`, and the FB offset
  `0x200000`. Every replay reported `RETIRED`; the A080 hash was
  byte-identical before and after each (`09f02352…`). The raw lane has no
  MME prelude resident, so the direct clear method is not a store
  witness; the A/B settles only that the FE/class accepts every form.
* **The raw target stored once, then became unsafe.** The r79k boot's
  first raw-target clear stored `VIDMEM-BRACKET launch changed=2021/65536`
  A080 pages; every later raw clear stored 0. The r84c boot (raw clear
  emit, alias audit) reached `D_CheckNetGame`, then the guest Xorg died
  in `_nv040854rm+0x15/0x70 [nvidia]` with `RAX=0xff000000ff000000` and
  `R12=0xbeef9097` - the r82u guest-RAM corruption class. On the current
  engine mapping the raw display VA is resolved through a stale/shared
  PTE and the clear lands in the guest's driver memory, not the A080
  shadow.
* **The scratch alias is safe but not engine-visible.** The r83
  alias-target clears retired and the guest reached MAP01, but every
  A080 bracket stayed `changed=0/65536`; the r84b alias audit with a raw
  clear also stored 0 and the `MME-IRAM-GATE` readback failed
  (`zero=54`, `got=00000000,00000000,00000000`). The alias PTEs are
  correct host-side (`SURF-WRITE-AUDIT ... rejected=0`), but the C597
  target walk does not store through the fresh scratch line.
* **The raw audit redirect is a regression.** Redirecting the client's
  own `0x800/0x840` binds to the raw display VA (r84b) stalled GZDoom in
  `Texman.Init`; its FBO reads came back from the wrong surface. The r83
  alias redirect reaches MAP01 and is the client-safe form.
* **The clear still depends on the MME program.** The client's clear is
  an MME macro; the pinned `CLEAR_SURFACE` run only stores when the
  packed MME prelude is resident (r79k `MME-IRAM-GATE pass`, first clear
  stored 2021 pages). The r83/r84 boots fail the IRAM readback and the
  clear stores 0 even with the raw target. This is the next single
  defect: make the packed MME program resident/visible before the
  clear-pin launch (or emit the clear on a launch after `pack_done`),
  then re-check the A080 bracket before any draw work. The target form
  is not the blocker.
* **State/evidence.** Tested modules (6.8.0-151): `e2d491e1…` (r83,
  alias clear, MAP01, SM fault), `5f9cae5d…` (r84b, raw clear + raw
  audit, Texman stall, IRAM zero), `dc90255f…` (r84c, raw clear + alias
  audit, Xorg oops). The source was reverted to `b84a0e6f` and the
  module rebuilt to `e2d491e1…`. Params `params-r82d.txt`; evidence
  `/tmp/opencode/vdisp/evidence-r84{a,b,c}/` (raw-lane A/B hashes,
  live dmesg, A080 before/after, guest logs, oops). Guest 6.8.0-149,
  stock 570.144, `gate-init.gdb` runtime patches only. Host left clean:
  QEMU stopped by exact PID, mdev removed, `vgsp` unloaded, `/dev/shm`
  empty, GPU 0 MiB. No video, no upload, no merge; reboot readiness NO.

## 36. 2026-11-30 (r85a–r85d): THE BREAK PROMOTION BYPASSED THE IRAM GATE; THE FIX MAKES THE PACK RESIDENCY GREEN AND THE CLEAR PIN FAIL CLOSED. GZDOOM GETS A REAL GL 4.6 CONTEXT AND REACHES `V_Init`, THEN THE SCREEN-TEXTURE UPLOAD POISONS THE MME; THE X/DDX SPIN IS THE OTHER DOMINANT GATE. NO VIDEO.

The §35 next defect was "make the packed MME program resident before the
clear-pin launch". The host-side defect was an ordering bug, not an engine
limit, and it is fixed and proven green in the guest.

* **The poll-break promotion cleared the gate input.** The break log
  promoted `pending_gen -> live_gen` and zeroed `pending_gen` on GP_GET
  advance; the IRAM readback gate runs later in the same poll-break path,
  so it always saw `pending_gen == 0` and never executed. The r84b boot
  is the receipt: pack gen 7 completed, the beef channel recycled, and the
  next build gate read a ZERO IRAM (`zero=54`), while the completion
  record had already been marked resident. The promotion now happens only
  after a passing (or advisory) readback; a failed readback rewinds the
  pack and holds the calls.
* **The completion is reverified on the next idle 3D build.** A pack that
  completed or was kept across a channel re-register arms a strict
  readback (`MME-REVERIFY`). If the context lost the image the pack is
  rewound and the same build re-emits from word 0; the readback is skipped
  while the MME is running and retried on the next idle build.
* **The clear pin fails closed.** Every r83/r84 pin was exactly the
  11-word RT bind (`0xd80..0xd8c`/`0x19d0` never fit or were not in the
  resynced chunk), so a bind-only pin changed no pixel. The pin now
  resolves the clear runs first, defers when the bind + runs do not fit,
  and skips entirely when no clear run exists. It also saves the last
  client clear seen on any 3D window and uses it when the surviving chunk
  lacks the runs.
* **Residency is green (r85b, module `f792e941…`, commit `864959c7`).**
  `MME-IRAM-GATE pass break h=0xbeef0100 gen=5` followed by
  `pass build ... run=1..7`, all `checked=54` - the exact inverse of the
  r84b `zero=54`. The GZDoom beef lane then opened a real GL context
  (`GL_RENDERER: NVIDIA GeForce RTX 2080 SUPER/PCIe/SSE2`,
  `GL_VERSION: 4.6.0 NVIDIA 570.144`), created its 1280x720 window and
  reached `V_Init: allocate screen`.
* **The A080 alias store path is live.** The boot built
  `SURFACE alias va=0x121000000 pages=2025 -> 0x15a0000` with
  `SURF-WRITE-AUDIT ... rejected=0 pa0=0x200000 window=0x200000..0xa0e000`.
  During the client's context-setup windows the 1920x1080 A080 shadow
  changed from the X weave (`9972cee7…`, 973673 non-zero bytes) to a
  fully cleared surface (`31eecc1c…`, 6 non-zero bytes). The value and
  timing match the client's clear; the pin itself was `CLEAR-PIN skip`
  (GZDoom's windows carry no `0xd80`/`0x19d0` runs), so the pin was not
  the source. The engine PTEs for the A080 were constrained by the audit
  (`rejected=0`), which makes the engine store the lead attribution;
  a 2D/DDX fill of the same surface is not yet excluded with a per-launch
  bracket, and that A/B is the first step of the next cycle.
* **New wall at `V_Init`.** After nine uploaded screen-texture launches
  the MME latched the FECS priv-error sentinel (`WEDGE-RECOVER priv-error
  poison seen (grfifo=0xbadf1201)`), the context wipe cleared the prelude
  latch, and the following upload launches timed out
  (`MME-REGS timeout ... pc=0/macst=0`) - the client's fence never
  signalled and GZDoom stayed in `V_Init` (55 launches submitted, 52
  retired, 16-20 timeouts). Disabling the break-site readback
  (`sema_gl_mme_iram_gate_break=0`, the module's documented default and
  the r1374 live-launch FIFO-fill suspect) did not remove the poison on
  the next boot because the X lane wedged first.
* **The X/DDX kernel-mode spin is the dominant gate.** r85a/c/d wedged
  the X server in `NVIDIA: Wait for channel idle timed out` with
  `WAIT (0-S, 17, idx, GET, PUT==GET)` before GZDoom could create a video
  window; `xdpyinfo`/`glxinfo` time out and the process is unkillable
  (kernel spin). Early-boot X (r85a/c), settled-uptime X >=245 s (r85d)
  and the tracked NoScanout config all hit it; the NoScanout config is
  rejected on this virtual-display GPU (`UseDisplayDevice "None" is not
  supported with virtual display`). Only r85b kept X alive long enough
  for the GL/V_Init result above.
* **Page-cache corruption class observed.** During/after the A080 clear
  storm, newly started guest `ffmpeg` processes aborted in `ld.so`
  (`elf_machine_rela_relative` assertion) while already-loaded processes
  and `cat`/`true` still worked; a fresh boot or cache drop is required.
  This is a guest user-space corruption side effect of the engine store
  path and is recorded, not explained.
* **State/evidence.** Module `f792e941…` (source `864959c7`, campaign/r76),
  params `params-r82d.txt` (r85a/b) and `params-r85c.txt` (break-site gate
  off, r85c/d). Evidence `/tmp/opencode/vdisp/evidence-r85{a,b,c,d}/`
  (A080 hashes, live dmesg, gate receipts, GZDoom/X logs). Host left
  clean: QEMU stopped by exact PID, mdev removed, `vgsp` unloaded,
  `/dev/shm` empty, GPU 0 MiB. No video, no upload, no merge; reboot
  readiness NO.

## 37. 2026-11-30 (r86a–r86h): A SMALL WINDOW LETS X SURVIVE AND GZDOOM REACHES MAP01; THE CE-READBACK BACKLOG IS THE X WAIT, THE WIPE-RECARRY CARRIER IS ARMED BUT BLOCKED BY THE IN-FLIGHT UPLOAD, AND A GUEST HEAP CORRUPTION KILLS GZDOOM AT MAP01. NO VIDEO.

The §36 next defect was attacked on two fronts: the X/DDX spin and
the post-poison MME starvation.  Both moved; neither closed.

* **The X wait is a CE-readback counter backlog, not the 12-record
  page.**  The X driver's wait loop (file offset `+0x92d22`, after its
  progress call at `+0x92780`) read `progress=0x63/0x9d` against
  `target=0x64/0x9e` - exactly one behind and looping.  `+0x92780`
  reads each subchannel's GET pointer (`pb+0x420+i*8`) and the 16-byte
  record at `ptr+index*16`, returning the minimum over the masked
  subchannels.  The live pointer page is the same guest page the CE
  page resolves to (guests pagemap PA `0x11bbb8000`), but the later
  X log shows a much larger gap on the GL/2D lanes:
  `WAIT (1-S/2-S, 17, idx, GET=0x1208, PUT=0x41b0)`.  A progress-page
  mirror that advances records 0..11 for the whole X family was built
  and run (r86b: `DDX-GET-MIRROR` max 9..13, wrote 10/11), but it did
  not clear the wait; the missing edge is the CE readback
  completion/backlog on the GL/2D lanes, not the record page.  Those
  mirror changes were reverted before the code commit.
* **A small window keeps X alive (r86d).**  With the default virtual X
  config and a 640x400 GZDoom window (no `sdl_cap`), X survived two
  `Wait for channel idle timed out` messages and GZDoom reached
  `Using video driver x11`, a real GL 4.6 NVIDIA context, `V_Init`,
  `Texman.Init`, `D_CheckNetGame` and `MAP01 - Hydroelectric Plant`.
  This is the furthest guest result so far: in-game MAP01 with X alive.
  The A080 surface stayed the X weave (no client present).
* **The recarry fix fires (r86e).**  After the V_Init 30 KB uploads the
  engine latched the `0xbadf1201` FECS priv-error and the context wipe
  cleared every pack cursor.  The new `MME-WIPE-RECARRY` path re-armed
  the completed forced-golden pack from word 0:
  `MME-CARRY-ARM h=0xbeef0100 gen=10 off=0/3198` then
  `MME-WIPE-RECARRY ... ir_words=3198 push=0x423dd64 (context wipe;
  golden pack re-emission armed)`.  The carrier was then blocked by
  `MME-CARRY-WAIT reason=client-candidate` because the client's upload
  window was already queued.
* **Carry-first is not enough (r86f/h).**  A follow-up gate lets the
  recarry carrier pre-empt a queued client window while the pack is
  not resident (`gsp_phys_gr_mme_pack_resident()` false).  The carrier
  then passed the client-candidate gate but was blocked by
  `MME-CARRY-WAIT reason=request-inflight` and `self-busy` while the
  failing upload held the request slot; `MME-REGS timeout ... pc=0`
  repeated and no frame was produced.  The in-flight starvation needs
  its own cancellation/priority rule before the carrier can be the
  recovery edge.
* **Guest heap corruption is now the MAP01 killer (r86f).**  With
  `sdl_cap` + `GZCAP_NOSWAP=1`, GZDoom reached MAP01 and then died with
  `*** Fatal Error *** Address not mapped to object (signal 11)` at
  `Address: 0x40202a220`.  The crash frame is a `std::string` assign
  reading the pointer `0x40202a220` - a GPU virtual address - so an
  engine store wrote a GPU VA into GZDoom's heap.  That is the
  r82u/r84c guest-RAM corruption class reaching user space and it
  invalidates the capture before the first swap (three black frames
  were encoded).  A fresh guest boot is required after this class.
* **Page-cache corruption still gates new processes.**  A new
  `gzdoom` started after the A080/MME storm died in `ld.so`
  (`elf_machine_rela_relative` assertion); already-loaded processes
  continued.  Start the capture ffmpeg and GZDoom before the storm, or
  use a fresh boot.
* **State/evidence.**  Tested modules: `35c93daa…` (recarry + mirror,
  r86a), `6d804599…` (mirror family/rec0 + win-scan + quick-pass,
  r86b–r86e), `ad0403bb…` (carry-first, r86f/r86g), `e742c26d…`
  (mirror reverted, carry-first, r86h).  Params `params-r82d.txt`.
  Evidence `/tmp/opencode/vdisp/evidence-r86{a,b,c,d,e,f,g,h}/`
  (summaries, gz logs, X logs, the r86f crash log and the three-frame
  mp4, the r86h host dmesg).  Code commit `809ad9fe` on
  `campaign/r76` keeps only the recarry and the pack-resident gate.
  Host left clean: QEMU stopped by exact PID, mdev removed, `vgsp`
  unloaded, `/dev/shm` empty, GPU 0 MiB, guest root fsck'd.  No video,
  no upload, no merge; reboot readiness NO.

## 38. 2026-12-01 (r87/r88): THE 3D-LANE STORE BRACKET IS IMPLEMENTED (HOST-ONLY, UNTESTED LIVE); THE GATE ARMS RELIABLY WITH A SOFTWARE BREAKPOINT; THE CE-READBACK X BACKLOG STILL BLOCKS GZDOOM BEFORE THE 3D LANE. NO VIDEO.

The §37 next defect was attacked on the heap-corruption side but the
live path never reached the 3D lane.

* **The 3D-lane store bracket landed (host-only).**  A new module
  parameter `sema_gr_store_bracket` (default on) bounds every 3D launch
  copy-out target (`req->stream` set) to the captured A080 surface span
  (VA `0x121000000`, FB `0x200000..0xa0e000`), the tracked
  `gsp_sema_surf_va_get` span, or the launch's `prog_va` page.  A target
  outside those ranges is skipped before the `memcpy` with a bounded
  `STORE-BRACKET` warning; both the tracked and the gap copy-outs count
  it (`bracket-skipped`) and fold it into the COPY-TRUNC accounting.
  This is the r82u/r86 heap-corruption candidate; it never fired in the
  r88 run because the 3D lane was unreachable.
* **The gate arms reliably with a software breakpoint.**  The hardware
  breakpoint in `gate-init.gdb` set but missed the `do_init_module` stop
  on a fresh boot (the module load ran on a different vCPU).  A copy
  using `gdb.BP_BREAKPOINT` hit on the first load and patched both the
  A083 gate (`mov eax,1; ret`) and the NVA080 VgpuApi constructor
  (`74 29` -> `90 90`), each with a read-back `ok=True`.
* **r88: X reaches MODENUM 2 but the CE-readback wait persists.**
  After a QMP `system_reset`, the gate was re-applied (software BP),
  the ladder armed at stage 4 and the guest-RAM ranges registered.  X
  started and `guest_mode.sh` read MODENUM 2, but `glxinfo -B` hangs
  and GZDoom stalls at `S_Init: Setting up sound.`.  The X log shows
  `WAIT (2-S, 17, 0x0085, GET=0x8d4, PUT=0x40c4)` with the GET static
  while the doorbell index advances.  Host dmesg is
  `completion hint rc=-11` (event-post dedup) with no `DDX-NOTIF-*`,
  no `GR-DDX-SKIP` and no `STORE-BRACKET`.  The DDX lane 0xbeef0101's
  ring (gpfifo 0x4110000) is not mapped by any registered VAS: the walk
  resolves the page (`pa=0x10f582000`) but the entry reads zero, while
  the GL lane 0xbeef0100's ring (0x4030000) maps through VAS 0xbeef0300
  with a real entry.  Setting `sema_ddx_rebuild_hold_ms=0` at runtime
  removed the "rebuild deferred" hold but did not complete the DDX
  notification.
* **Correlation with the carry-first gate.**  The r86d module
  `6d804599` (before the 0xbeef recarry/carry-first change) had X
  survive to MAP01.  The r86f/r86h/r87/r88 modules (with the recarry +
  carry-first gate) get the X CE-readback wait: the carry-first gate
  passes a queued client window when the pack is not resident, and the
  DDX lane's window is such a candidate, so its ring never gets mapped.
  The carrier-fix constraint was respected this cycle.
* **No video, no upload.**  The x11grab MP4 is 48 bytes (no frames);
  no `sdl_cap` frames were produced.  A black/empty capture was not
  uploaded.
* **State/evidence.**  Module `0d9f4577…` (source `809ad9fe` + the
  local store bracket), params `params-r82d.txt`.  Evidence
  `/tmp/opencode/vdisp/evidence-r88/` (guest logs, host dmesg, module
  sha, params).  The store-bracket edit is uncommitted on
  `campaign/r76`; HEAD `514d6f3e`.  Host left clean: QEMU stopped by
  exact PID, mdev removed, `vgsp` unloaded, `/dev/shm` empty, GPU
  0 MiB.  No merge; reboot readiness NO.

## 39. 2026-12-01 (r89–r95): THE X/DDX COMPLETION PATH IS RESTORED (KARM-FIRST GATED OFF, WINDOW SCAN + TRACKER ANCHOR); GZDOOM REACHES A REAL GL 4.6 CONTEXT AND MAP01 WITH X ALIVE, BUT THE IN-GAME MME DRAW STILL PARKS AND SWAPS ARE BLACK. NO VIDEO.

The §38 next defect was the X/DDX lane.  It moved: the GLX client
now reaches a native NVIDIA GL 4.6 context and GZDoom's in-game MAP01
with X alive.  The remaining wall is the in-game draw, not the X path.

* **Carry-first is gated off by default.**  The r86f pre-emption of a
  queued client window is now `sema_gl_mme_carry_first` (default 0);
  the r86d client-first rule is the default again while the wipe-
  recarry stays armed and fires only when no client candidate is
  queued.  The r88 DDX-ring/notification failure no longer reproduces
  on the r89+ modules.
* **The 2D CE release-group scan runs on the idle and kick lanes.**
  The X push window at GPU VA `0x120020004` carries the client's own
  release groups (`0x20028090 <hi> <lo> 0x20018092 <pay> ... 0x200180c0
  0x30d`) targeting the per-subchannel progress page
  `0x12000c000+0x10/0x20`.  The scan now runs from the idle-USERD
  branch and for both the `0x01xxxxxx` DDX and the `0xbfef` kick
  families, and writes through the content-verified translation that
  read the push window (read-back proven).  The r88 write path could
  name an older progress-page incarnation.
* **The tracker follower now anchors from the tail decoder.**  On a
  boot where the declared USERD resolves (`put != 0`), only the tail
  scan sees the C36F tracker entries; it now derives the segment base
  and next cursor from the client-authored payload, so
  `svc_ddx_tracker_follow()` runs instead of waiting for a head decode
  that never happens.  Live logs show `sema-ddx: follow h=0x1000014
  ... proven=1` and `DDX-WIN-REL` for both families.
* **A second X client is the difference between MAP01 and a wedged X.**
  Starting `ffmpeg -f x11grab` or `xwd` before GZDoom leaves X in
  repeated `WAIT (0-S/2-S, 17, ...)` loops and GZDoom sticks at
  `S_Init`/window creation.  Starting GZDoom alone (640x400 windowed,
  no capture client) passes `S_Init`, `Using video driver x11`, a
  native `GL 4.6.0 NVIDIA 570.144` context, `V_Init`, `Texman.Init`,
  `D_CheckNetGame` and `MAP01 - Hydroelectric Plant`; X survives two
  to three `Wait for channel idle timed out` messages with no further
  wait.
* **Capture without an X client.**  `sdl_cap` plus a FIFO-fed ffmpeg
  (`-f rawvideo`, not `-f x11grab`) preserves the X path.  r95
  produced six 1280x720 frames over ~100 s, but every frame decodes
  black (YAVG 16; zero non-black pixels): the in-game draw never
  completes.
* **The in-game draw still parks at the MME pack gate.**  After MAP01
  the client 3D lane submits (`GR LAUNCH submitted`, 12–14 pages), then
  the MME reads `MME-REGS timeout ... pc=931` followed by
  `MME-PARK-FORCE`, a context wipe and `MME-WIPE-RECARRY`; the recarry
  is cancelled by the IRAM gate/context reset and the pack gate drops
  the partial window (`MME-PACK-GATE ... pack_done_gen=0`).  The
  store bracket never fired because the 3D copy-out never completed.
  The black swaps are therefore the §36 MME pack/draw wall, not the
  X/DDX wait.
* **No video, no upload, no merge.**  The r95 `cap.mp4` is four black
  frames at 60 fps, and the later FIFO capture is six black frames; a
  black proof was not uploaded.  Host left clean: QEMU stopped by
  exact PID, mdev removed, `vgsp` unloaded, `/dev/shm` empty, GPU
  0 MiB, guest root fsck'd.
* **State/evidence.**  Module `d3b4f29b…` (source `a1ccc29c`);
  params `params-r82d.txt`.  Evidence
  `/tmp/opencode/vdisp/evidence-r95/` (gz/X logs, host dmesg, module
  sha, params, black `cap.mp4`).  Commits on `campaign/r76`:
  `a1ccc29c` (carry-first gate, window scan, tracker anchor).  No
  merge (video/readiness gate red).  Reboot readiness NO.

## 40. 2026-12-01 (r96): THE WIPE-RECARRY IS RECONCILED WITH THE IRAM GATE AND OWNER-CHANNEL RECYCLES; THE IN-GAME PACK NOW COMPLETES AND VERIFIES, AND THE DRAW EXECUTES. THE COLOUR TARGET STILL GOES TO THE SCRATCH ALIAS, THE DISPLAY SURFACE IS NEVER BOUND, AND ALL FRAMES ARE BLACK.

The §39 next defect was the in-game MME pack/draw at `pc=931`: the
context wipe armed `MME-WIPE-RECARRY`, but the IRAM-gate failure and
the per-fire owner-channel re-register cancelled that carrier, so
`pack_done_gen` stayed 0 and the pack gate dropped every later client
window.  r96 reconciles those three paths.

* **The gate failure re-arms the recarry instead of cancelling it.**
  `gsp_phys_gr_mme_recarry_arm()` is now shared by the genuine context
  wipe, the IRAM-gate failure and the partial-pack owner re-register.
  A gate failure rewinds the pack and arms the same deterministic
  golden carrier from word 0; a partial-pack owner recycle no longer
  cancels the carrier (`MME-RECARRY-KEEP`), and a completed pack keeps
  the historical keep-latch shape.
* **An all-zero readback with a completion record refuses the
  advisory escape.**  The advisory tolerance may accept individual
  mismatches, never an empty IRAM: that state means the live context
  lost the whole image and releasing the calls there parks the MME at
  the first macro fetch (`pc=931`/`0x3a3`, `ir=0`).  The gate now
  fails closed in that case, so the caller rewinds and the recarry
  reloads.
* **Live result: the pack chain completes after the wipe.**  One guest
  cycle (guest 6.8.0-149, stock 570.144, X `MODENUM 2` on the second X
  start, native `GL 4.6.0`) reached MAP01.  After the in-game context
  wipe the log shows `MME-WIPE-RECARRY ... reason=ctx-wipe`, then
  `MME-CARRY-COMPLETE h=0xbeef0100 gen=6 off=3198/3198` and
  `MME-IRAM-GATE pass break/build ... checked=54`; no partial chain
  was killed by a `chan-ctx-reset` cancel.
* **Runtime A/B `sema_gl_mme_reload_win=1` moves the wall to the
  colour target.**  Per-window `MME-RELOAD-WIN` plus `MME-CB-STATE`
  remove the null constant-buffer read (the earlier `GPC0
  GPCCLIENT_GCC @ 0x0 FAULT_PTE`), and the draw windows retire
  (`GUEST GR LAUNCH OK`, `ch_rel=0x1d`).  But the RT audit/SURF
  preference redirects the draw's colour target to the scratch alias
  base `0x4000000`; no `CLEAR-RT0-BIND` fires in-game; the display
  surface `0x121000000` is never bound; some launches still fault
  `GPC2 GPCCLIENT_PROP_0 @ 0x1_2375c000 FAULT_PDE VIRT_WRITE` on the
  raw display VA (`sema-twod-dst 0x123758000` + `0x4000`).  The
  captured frames stay black (5/9/5 frames across three runs, zero
  non-black pixels).  The `sema_gl_mme_slot0_entry=0x265` A/B is
  negative (more `pc=931` parks).
* **Next single defect.**  The draw's colour target: bind it to the
  engine-visible A080 alias (or the target's exact alias offset) and
  audit the full window (the client RT group sits past the 128-word
  audit cap), keep the pack + CB state resident on the per-fire
  incarnation, and require a non-black `sdl_cap` or A080 surface frame
  before any capture work.  Do not reopen the release operation word,
  the `0xd48` immediate, pack ordering, the zero/family filters or the
  carrier fix.
* **No video, no upload, no merge.**  r96 modules `e5764678…` (source
  below); params `params-r82d.txt` plus runtime `reload_win=1`.
  Evidence `/tmp/opencode/vdisp/evidence-r96/` (host live dmesg, gz
  logs, black captures, fsck).  Host left clean: QEMU stopped by exact
  PID, mdev removed, `vgsp` unloaded, `/dev/shm` empty, GPU 0 MiB.
  Reboot readiness NO.

## 41. 2026-12-01 (r97–r99): THE A080 ALIAS IS ENGINE-VISIBLE AND THE DRAW'S COLOUR TARGET IS ALREADY THE ALIAS; THE BLOCKER MOVES TO THE MME PACK/CONTEXT-RESET AND THE `pc=931` SETUP BODY. NO VIDEO.

The §40 next defect was the draw's colour target: bind it to the
engine-visible A080 alias, audit the whole client window, keep the
pack/CB state on the per-fire incarnation.  r97–r99 closed the first
two questions with direct evidence and found that the remaining wall is
the MME pack/carry path, not the colour target.

* **The A080 alias is engine-visible (host-only proof).**  A raw CLEAR
  method stream written to `gsp-phys-gr-raw` and bound to alias
  `0x4000000` rewrote the whole BAR1/A080 shadow (the first MiB changed
  from the X weave to a uniform `0xfffe0000`/zero pattern; SHA changed);
  the same stream bound to `0x15b0000` in the same boot changed nothing
  (that VA is not a live alias there).  The extension scratch alias the
  r96 boot rebuilt to (`0x4000000`) is a real engine write target; the
  engine-store path is not the blocker.
* **The full-window audit finds the draw's binds at the alias.**  The
  new full-window scan (2048 words, geometry-gated) logs the in-game
  draw windows as `RT-BIND ... m=0x800/0x840 t=0x4000000 1920x1080
  fmt=0xe6` at indices 0/9 (SURF prelude) and 115 (synthetic DRAW_IAB
  block), with `outside=0 redirected=0 unbounded=0`.  The head-only
  128-word cap was not hiding a later client-FBO bind in these windows.
  The draw window's own method stream also carries
  `0x2410 BIND_GROUP_CONSTANT_BUFFER`, the `0x39c8` constant loads, the
  `0x3810` VERTEX_STREAM binds and a direct `0x1618 BEGIN`/`0xd74
  DRAW` pair: the direct-method draw exists in the client bytes.
* **The pack is still dropped before the draw executes.**  r99 run #1
  (`reload_win=0`) reached MAP01 and the draw window bound the alias,
  but the window was a load-only carrier:
  `MME-PRELUDE pack-part ir_words=1152/3198`,
  `MME-PACK-GATE ... pack_done_gen=0 window=452 dropped`,
  `MME-LOAD-ONLY carrier ... dropped until the IRAM gate verifies`,
  then `MME-CARRY-CANCEL reason=chan-ctx-reset` and
  `MME-RECARRY-KEEP`.  The MME parks at `pc=931`
  (`macst=0x3a3`, IR zero - the golden setup body's hole) and the
  synthetic DRAW_IAB call poisons at `pc=513` with `0xbadf1201`.  The
  r96 recarry keeps the carrier across the recycle, but the draw still
  never runs on that window.
* **The A080 surface is written, but only by the clear.**  During run
  #1 the BAR1/A080 shadow changed once from the X weave (`973831`
  non-zero bytes) to a partial clear (`270845` non-zero bytes, mean
  2.3): the client's clear reaches the surface, but no game frame
  follows.  The post-change frame decodes as a mostly black surface
  with the old weave bands and no GZDoom content.
* **`reload_win=1` is not deterministic.**  r99 run #2 (same boot,
  `reload_win=1`) reached MAP01 in the guest log but the host stayed in
  a `MME-REGS timeout pc=931` / `MME-WIPE-RECARRY reason=ctx-wipe` loop
  and the A080 surface never changed.  The r96b draw-window success is
  an ordering artefact of the earlier run, not a stable path.
* **Do not kill X while the lane is parked.**  r98 ended in a guest
  kernel oops in `memcpy` (`RDI=0xff000000ff000000`) when X was killed
  after a stalled GL lane: the r82u/r86 guest-RAM corruption class.
  The full-window audit's later-bind redirect now bounds a client-FBO
  bind to the alias, but the safe recipe is to let the game timeout and
  reuse the X session, or take a fresh guest boot after the stall.
* **State/evidence.**  r99 module `83eeb75c…` (source `9e3417c6` plus
  this commit; the final tree builds `07b47a12…` after a log-only
  tidy), params `params-r82d.txt` plus runtime `reload_win`.  Evidence
  `/tmp/opencode/vdisp/evidence-r97/`, `evidence-r98/`,
  `evidence-r99/` (A080 manifests/raw/PNGs including the partial-clear
  frame, host live dmesg with `RT-BIND`/`MME-PACK-GATE`, X logs, guest
  capture).  Commit `c2089862` (full-window audit + draw-class window
  dump), pushed to `vgpu` with the docs commit.
* **Next single defect.**  The MME pack/context-reset and the `pc=931`
  setup body: either fill/redirect the setup body's 931 hole to the
  golden draw macro, or run the client's direct `0x1618`/`0xd74` draw
  with the client's own CB loads (A/B `sema_gl_mme_draw_iab=0`) so the
  synthetic slot-34 call is not the only draw path.  The colour target
  is proven; do not reopen it, the release operation word, the `0xd48`
  immediate, pack ordering, the zero/family filters or the carrier fix.
* **r100 A/B not reached.**  A fresh cycle with the final module
  `07b47a12…` booted, but the bringup found the guest unresponsive and
  the serial log shows a kernel panic in interrupt before the nvidia
  gate; the guest root was fsck'd.  The `sema_gl_mme_draw_iab=0`
  direct-method A/B is untested and is the first step of the next
  cycle.
* **No video, no upload, no merge.**  Host left clean: QEMU stopped by
  exact PID, mdev removed, `vgsp` unloaded, `/dev/shm` empty, GPU
  0 MiB.  Reboot readiness NO.

## 42. 2026-12-01 (r101–r104): THE HOST PACK CURSOR COMPLETES BUT THE LIVE MME IRAM IS EMPTY PER-CHANNEL; SKIPPING THE SETUP BODY AVOIDS THE GUEST PANIC BUT THE DRAW STILL DIES AT THE 0x201 HOST POISON. NO VIDEO.

The §41 next defect was the `pc=931` setup body and the direct-method
A/B.  Four cycles moved the attribution from "the pack never completes"
to "the pack completes host-side but no single live channel holds it".

* **`park_pc=931` completes the host pack cursor.**  Replacing the
  stalled instruction at IR 931 with the packed end-noop lets the pack
  reach `ir_words=3198`; the previous `chan-ctx-reset` rewind loop is
  gone.  But the IRAM gate still reads `zero=54` (empty) and the
  recarry churns (`iram-gate-fail`/`ctx-wipe`).  The cumulative cursor
  is a cross-launch accounting; the live channel does not hold the
  image.
* **The direct-method A/B is not memory-safe.**  `sema_gl_mme_draw_iab=0`
  lets the client's own direct draw issue, but the engine stores land in
  guest RAM (`ff000000ff000000` in the guest ext4 path) and the guest
  panics.  The r83 bind-target alias audit does not cover the direct
  draw's target.
* **Gate-off releases the calls but fetches the host poison.**  With the
  IRAM gate disabled and residency published at complete, the pack is
  treated as resident (`held=0 decision=PASS`), the RT binds the A080
  alias (`t=0x4000000`), and the launches retire.  The draw then fetches
  the host's wedge marker `0xbadf1201` at `pc=513` (0x201, golden slot
  25 `TOKEN_SCISSOR`), because the gate-off path never reloads the pack
  over it.
* **Skipping the setup body keeps the guest alive.**  `stub_body_only=1`
  points SA[0] at the packed end-noop (`entry=0x42a`), so `CALL(0)` does
  not run the 931 setup and the guest survives.  The synthetic DRAW_IAB
  is still selected and resident, but its own `JAL` sub-macros reach the
  same 0x201 poison.
* **`block_cap=3968` does not load atomically.**  The cap is applied,
  but the emission still splits; the pack completes on a windowless
  carrier and the draw window is dropped by `MME-PACK-GATE`.  The draw
  window (200–450 words) plus the 3204-word pack, the 162-word SA and
  the fixed methods exceed the 3968-word clamp, and >2048-word blocks
  are the documented never-starts class.
* **The precise wall.**  The in-game per-fire channel family loses the
  MME IRAM on re-register, and the 3204-word golden pack cannot be
  loaded atomically with the draw window in the 4096-word method buffer.
  The draw therefore always executes on a channel whose IRAM is empty or
  poisoned at 0x201.  The colour target and the release operation word
  are not the blockers.
* **Next single defect.**  Make the pack atomic per channel: compact the
  golden bodies to only the draw-called slots and remap the SA table so
  pack+window fits one <=2048-word block on the draw's own channel; or
  guarantee the reload overwrites the 0x201 poison on the same channel
  incarnation; or fix the alias GPU page table so the engine store
  cannot land in guest RAM.
* **State.**  Module `07b47a12…` (source `0aa08b49`, host 6.8.0-151);
  runtime-knob A/Bs only (no new code commit).  Evidence
  `evidence-r101/`, `evidence-r102/`, `evidence-r103/`.  Guest root
  fsck'd after the two panics.  Host clean: no QEMU, no mdev, `vgsp`
  unloaded, `/dev/shm` empty, GPU 0 MiB.  No video, no upload, no
  merge.  Reboot readiness NO.

## 43. 2026-12-01 (r105–r107): THE DRAW'S COLOUR TARGET IS A 64-BIT HDR FBO; ITS SPLIT BIND IS NOW FULLY ALIASED AND THE DRAW REACHES THE ENGINE, WHICH NOW FAULTS IN THE SM SHADER FETCH. NO VIDEO.

The §42 next defect was the pack/IRAM per-channel residency and the
`0xbadf1201` "poison at 0x201".  Two things were corrected before any
new code: (a) `0xbadf1201` is the FECS PRI priv-error sentinel, not an
IRAM word at IR 0x201 (the low 12/8 bits are the sentinel's own
`0x201`/`0xf1`); the "JAL sub-macros fetch 0x201" reading was that
same artefact, and (b) with `sema_gl_mme_xlat=1` the client's
CALL(34)/CALL(57)/CALL(58)/CALL(2) are re-expressed as direct class
methods, so the MME IRAM is not on the draw path at all.  The live
block dump confirms it: the emitted draw window carries only
BEGIN(0x1618)/SET_VERTEX_ARRAY_START(0xd74)/DRAW_VERTEX_ARRAY(0xd78)/
END(0x1614) runs, no CALL(34) run.

* **The colour target is the HDR scene FBO.**  The emitted final bind
  is `0x800..0x81c target=0x4820000 1280x720 fmt=0xca` — an
  RF16_GF16_BF16_AF16 (64-bit) FBO, bound through the client's normal
  0x800 cnt=2 + 0x808 cnt=6 split form.  The existing colour-target
  audit and alias builder accepted only the 32bpp 0xe6/0xd5 formats
  and the split reader was gated behind `sema_gl_rt0_fix(2)`, so this
  bind was never aliased and never audited: the engine stored through
  the raw guest VA (the r82t/r101 guest-RAM corruption class and the
  r103 draw wedge).
* **The fix is host-only and proven live.**  Colour-target aliases now
  use the true bytes-per-pixel (8 for 0xca), the split 0x800/0x808
  form is decoded in the booter alias scan regardless of the capture
  A/B bit, and a 0xca target is built trusted from the owner-VAS pages
  from the first scan.  Live receipts: `SURFACE alias va=0x120a61000
  pages=1800 (1280x720 fmt=0xca) -> 0x4000000 (contiguous shadow run;
  operands rewritten trusted=1)`, `SURF-WRITE-AUDIT ... checked=1800
  rejected=0`, and `pair addr=0x800 va=0x120a61000 -> 0x4000000`.
  A second boot also aliased two more HDR targets (0x122558000,
  pages=1800), so the binding is not a one-window artefact.
* **The draw now reaches the engine.**  GZDoom reaches MAP01 with the
  native GL 4.6.0 570.144 context; the in-game window (push
  `0xe5aebe0`, 440-word replay) is emitted with the full direct draw
  and is bound to the A080 alias (`0x800 target=0x15a0000 1920x1080
  fmt=0xe6`).  The pack gate still drops the first window while the
  pack is partial, but after `MME-PACK-REARM ... pack complete +
  contiguous load` the replay carries the draw and the launch retires.
* **The wall is now the SM shader fetch.**  The first in-game window
  (`push=0xe5ae414`) faults with `Graphics SM Warp Exception on (GPC 0,
  TPC 0, SM 0): Illegal Instruction Encoding` and `Class 0xc597 Offset
  0 Data 0`, followed by the FECS poison.  `FAULT-CAP prog_va=0x1e0e00
  code_src=win0 off=0xe00 code64=237a0e03...` shows the QMD page at the
  entry; the VTG mirror copied 1408 B to +0x900 (`SHADOW-VTG ... now
  SASS`).  The A/B `gsp_phys_gr_shadow_vtg=0` removes the mirror, the
  QMD entry becomes `81040a02 00000000...` (non-SASS), and the same
  illegal-instruction fault remains — so the mirror is necessary but
  not sufficient; the failing fetch is a shader program page, not the
  MME and not the HDR alias.  The fault address `0x4c1eb72` from the
  0x504728 ESR register points into the client program heap, consistent
  with the PS/j5 program pair rather than the QMD VS page.
* **The A080 partial clear is not a frame.**  r107's A080 surface
  moves to the partial-clear class (`nz~270846`, mean 2.306) but the
  sdl_cap frames stay black; r106's A080 stayed the static X weave.
  Neither is a non-black proof.
* **Do not reopen.**  The pack/IRAM per-channel theory, the 0x201
  "poison", the colour-target alias and the release word are no longer
  blockers.  The next single defect is the SM instruction fetch: decode
  the j5/PS program pair (0x2154/0x2158) and its SPH PROGRAM_ADDRESS,
  make the PS SASS engine-fetchable through the same shadow/alias
  builder as the VS image, and require a non-black sdl_cap swap before
  any capture.  The FAULT-CAP `code64` at the QMD entry is the
  pre/post discriminator.
* **State/evidence.**  Module `bf9b28fa…` (source `2c6a2889` plus the
  runtime A/Bs); params `params-r106.txt`/`params-r107.txt` plus the
  runtime `stub_body_only=1`, `iram_gate=0`, `live_at_complete=1`,
  `draw_iab=8`; guest 6.8.0-149, stock 570.144, `gate-init.gdb`
  runtime patches only.  Evidence `/tmp/opencode/vdisp/evidence-r105/`,
  `evidence-r106/`, `evidence-r107/` (host live dmesg, FAULT-CAP,
  SURFACE alias receipts, GZDoom/X logs, black caps, fsck).  Host
  clean: QEMU by exact PID, mdev removed, `vgsp` unloaded, `/dev/shm`
  empty, GPU 0 MiB, guest root fsck'd.  No video, no upload, no merge.
  Reboot readiness NO.

## 44. 2026-12-01 (r108–r115): THE 0x504728 "CLIENT PC" IS A CONSTANT WARP-ESR REPORT MASK; IN-FLIGHT SM PC SAMPLING IS DEFEATED BY THE FECS POISON; A VB PRELUDE MOVES THE FIRST IN-GAME DRAW TO AN SM "OUT OF RANGE REGISTER". NO VIDEO.

The §43 next defect was the SM instruction fetch and the reading that
the `0x504728` ESR word `0x4c1eb72` "points into the client program
heap, consistent with the PS/j5 program pair".  This cycle corrected
that premise with two independent receipts and then attacked the SM
fault directly.

* **`0x4c1eb72` is the WARP_ESR_REPORT_MASK reset value, not a VA.**
  The Turing PRI register file names the four words
  `0x504728 = GPC0/TPC0/SM0 HWW_WARP_ESR_REPORT_MASK`,
  `0x50472c = ... GLOBAL_ESR_REPORT_MASK`, `0x504730 = ... WARP_ESR`,
  `0x504734 = ... GLOBAL_ESR`, and the faulting instruction address is
  the sibling pair `0x504738/0x50473c`.  A read-only BAR0 sample with
  no guest running returns exactly
  `0x504728=0x04c1eb72`, `0x50472c=0x00000174`, `0x504730=0`,
  `0x504734=0`, `0x504738=0`, `0x50473c=0`.  The two "fault words"
  were the two report masks; the r105–r107 SM/PS attribution built on
  them is withdrawn.
* **The real SM ESR is not host-observable in flight.**  The host now
  reads and logs `0x504730/0x504734/0x504738/0x50473c` at the relayed
  `0x1006` consume, in the 5 ms sked poll, and in the MMIO-rate
  post-doorbell spin.  Across six guest cycles every transition is
  `WARP_ESR 0 -> 0xbadf1201` with the PC pair first reading
  `0xbadf120100000000`: the FECS priv-error poison overwrites the per-SM
  registers before the host's next MMIO read, while the firmware's own
  `0x1006` string still carries the real ESR (`0x504730=0x1c0009` in
  r106).  A host-side PC read must therefore come from the firmware's
  own snapshot, not from a post-fault MMIO read.
* **Registry PC logging is a dead lever on TU104.**  The RM's SM
  exception handler only logs `HWW_WARP_ESR_PC` to MODS when
  `PDB_PROP_GR_LOG_WARP_ESR_PC_TO_MODS` is set, and the only open
  registry read that sets that property is the Kepler GR init
  (`RMLogWarpEsrPcToMods=1`).  The host registry image was extended
  with that key (37 entries / 1384 B, accepted by `SET_REGISTRY` and
  followed by a normal boot), but no PC line appeared in any relayed
  SM exception.  The key was reverted; the experiment is a negative
  result, not a fix.
* **A VB prelude changes the wall to a real SM execution fault.**  On
  the r106 base, the first in-game window is often admitted as a
  "3D STREAM replay ... verbatim (no prelude/QMD)" and either faults
  the PE at VA 0 (the client menu window carries the `0x1c00`
  format but no stream location) or latches the `0x2390` constant-load
  class error.  With `sema_gl_mme_draw_iab_vb=1` the synthetic
  DRAW_IAB emits the VTG stream bind from the captured MME payload and
  the first in-game window reaches a genuine SM warp exception
  ("Out Of Range Register", GPC0/TPC0/SM0) in three consecutive
  launches.  That is the first evidence in this campaign that the SM
  executes the authored stage image on the in-game draw; the same boot
  still carries the known r96 `GPCCLIENT_PROP_0` raw-display VA write.
* **The wall is now the register/attribute interface.**  The authored
  VTG image is the client's own 512 B inline upload when captured, but
  the win0 shadow mirror still delivers the 1408 B known-good image at
  the QMD entry.  The builtin VS begins `ALD.96 R4, a[0xa0]` (attribute
  register 40); a window whose attribute map/stream format declares
  fewer attributes can raise OOR_REG even though the DS accepts the
  SPH.  The next single defect is the stage/attribute-map agreement for
  the authored VS (use the client's own image, or a matching minimal
  VS), with the `Out Of Range Register` class as the discriminator.
* **Practical blocker: window-admission lottery.**  The same parameters
  produce, boot to boot, the QMD draw window, the stream replay, a menu
  window with the synthetic draw, or an MMU/constant-load fault.  A
  controlled A/B needs deterministic admission (saved-window replay or
  a fixed admission rule); otherwise each guest cycle tests a different
  window and attributions are not comparable.
* **State/evidence.**  Module with the read-only SM diagnostics only:
  `8e852e26…`; the cycles used `4fb6f40d…` (r111, same diagnostics) and
  `ff7c258d…` (r112–r115, plus the reverted registry key).  Params
  `params-r106.txt` plus runtime `stub_body_only=1`, `iram_gate=0`,
  `live_at_complete=1`, plus `draw_iab=0/8` and `draw_iab_vb=0/1`
  A/Bs.  Evidence `/tmp/opencode/vdisp/evidence-r108/` …
  `evidence-r115/` (host live dmesg, SM sampler, FAULT-CAP, OOR_REG
  receipts, SET_REGISTRY receipt, A080 manifest, fsck).  Host clean:
  no QEMU, no mdev, `vgsp` unloaded, `/dev/shm` empty, GPU 0 MiB,
  guest root fsck'd.  No video, no upload, no merge.  Reboot readiness
  NO.

## 45. 2026-12-01 (r116–r117): A CONTENT-BASED DRAW ADMISSION AND A TRACKED-SURFACE STORE BRACKET GET THE FIRST NON-BLACK GAME PIXELS AND RETIRE THE IN-GAME WORLD DRAW; THE WORLD FBO COPY-OUT AND THE A080 PRESENT REMAIN THE WALL. NO VIDEO.

The §44 next defect was the window-admission lottery and the
stage/attribute interface.  This cycle replaced the per-boot DRAW_IAB
budget race with a content signature, kept the client's own VTG image
at the QMD entry, and exercised the r86 store bracket live.

* **Fixed admission by the client-VS entry.**  The in-game GZDoom draw
  delivers its own TURING VTG upload (`SHADER_TYPE=1`, first word
  `000a0881`) exactly at the QMD program entry VA.  The pre-game X/GLX
  windows carry their uploads elsewhere on the family page.  New
  `sema_gl_draw_iab_entry` spends the synthetic DRAW_IAB budget only on
  a window whose QMD entry carries that client upload; new
  `sema_gl_shadow_vtg_client` keeps the client image in the win0
  shadow instead of mirroring the built-in 1408 B image over it.  Live
  receipts: `SHADOW-VTG-CLIENT keep ... entry=0x...` and
  `MME-DRAW-IAB-ADMIT skip reason=no-client-entry-vs`.
* **The in-game world draw now retires.**  With the client VS at the
  entry plus the captured attribute prelude and the VTG stream prelude
  (`sema_gl_attr_prelude=1`, `sema_gl_vs_prelude=1`,
  `sema_gl_mme_draw_iab=0`), the world draw window (prog family page
  with entry `+0x800`) stops raising `GPCCLIENT_PE_0 @ 0x0` and
  retires: `GUEST GR LAUNCH OK ... ok=65`.  The attribute/pipeline
  state that the client set in earlier pushes is what the replay
  context lacked; the prelude supplies it.  The `Out Of Range
  Register` class from r114 does not reappear on these windows.
* **The store bracket was exercised live, and its first form was too
  broad.**  The 3D copy-out reached the FBO pages
  (`0x120a00000`, `0x122558000`, `0x123098000`, `0xc9b0c000`,
  `0x120a40000`) and the r86 bracket refused every one as "outside
  tracked surface/program".  The open-bracket A/B (`sema_gr_store_bracket=0`)
  produced the campaign's first non-black game-derived sdl_cap pixels
  (4486 non-zero bytes, max 255, two scanlines of HUD/2D content), but
  the unconstrained copy-out reproduced the r82u/r86 guest-heap
  corruption class: `MCE: Killing gzdoom:1946 due to hardware memory
  corruption fault`, then a GZDoom SIGSEGV.  Open bracket is not
  usable.
* **The safe bracket accepts tracked surfaces only.**  The bracket now
  also accepts any VA inside a registered surface alias span
  (`gsp_phys_gr_surf[]`, the same table the SURFACE alias builder and
  the operand rewrite use) and the captured surface rec set; every
  other target is still refused.  This keeps the heap-corruption guard
  while unblocking legitimate FBO copy-out.  The in-game world FBO
  (`0x120a00000`) is still outside the tracked spans, so the world
  draw's stores are refused and the guest reads a black FBO.
* **The A080 display shadow is static.**  The world draw's colour bind
  is rewritten to the engine-visible alias (`SURF-ALIAS-PREF pair=1
  target=0x4000000`, `RT-BIND ... t=0x4000000 1920x1080 fmt=0xe6`), but
  the A080 sampler records 1480/1480 non-black, 0 changed frames over
  200 s: the display surface stays the X weave.  The sdl_cap frames are
  black except a two-row HUD strip (1011 non-zero bytes); no game
  world pixels reach the swap.
* **State/evidence.**  Tested module `e615786b…` (r116, admission +
  open-bracket A/B) and `f3940bc4…` (r117, safe bracket + the same
  admission), both host 6.8.0-151.  Params `params-r117.txt`
  (`sema_gl_vs_prelude=1`, `sema_gl_attr_prelude=1`,
  `sema_gl_mme_draw_iab=0`, `sema_gl_shadow_vtg_client=1`,
  `sema_gl_draw_iab_entry=1`) plus runtime `stub_body_only=1`,
  `iram_gate=0`, `live_at_complete=1`.  Evidence
  `/tmp/opencode/vdisp/evidence-r116/` and `evidence-r117/` (host live
  dmesg, guest MCE/gz logs, sdl_cap raw frames and PNGs, A080 manifest,
  module shas, fsck).  No video, no upload, no merge; host clean, no
  reboot.
* **Next single defect.**  Register the world draw's real colour
  target (`0x120a00000` and the `0xb8817000` class) as a tracked
  engine-visible alias span (or accept the launch's own bound RT pages
  in the bracket) so its copy-out lands, then require a non-black
  sdl_cap swap or an A080 surface change before any capture work.  The
  open-bracket corruption proves the target must stay page-typed, not
  blanket-allowed.

## 46. 2026-12-01 (r118–r119): THE SURFACE-TRACKING TABLE SATURATED AT EIGHT ENTRIES, SO THE IN-GAME FBOs WERE ALIASED-BUT-UNTRACKED; A BOUNDED LRU TABLE NOW KEEPS THE WORLD DRAW'S REAL 1280x720 HDR TARGET AND THE DISPLAY UPDATES, BUT THE DRAW STILL WRITES NO COLOUR. NO VIDEO.

The §45 next defect asked for the world draw's real colour target to be
registered as a tracked engine-visible alias span.  The root cause was
not a missing builder but the bookkeeping table itself.

* **The eight-entry table saturated before the game started.**  The
  surface table (`gsp_phys_gr_surf[]`, one entry per tracked colour
  target with its contiguous scratch-PT alias) filled by the sixth
  distinct surface of a boot.  The live r117 log shows the in-game
  targets built *after* the fill (the 1280x720 HDR scene FBO
  `0x122558000`, the 1296x847 window FBO `0x120e20000`, the 216x162
  mirrors) printing `SURFACE alias … planned` but never entering the
  table, so the operand rewrite could not find them and the r117 store
  bracket refused their copy-outs.  The r117 "world FBO outside the
  tracked span" observation is this saturation, not a builder gap.
* **Bounded table with LRU eviction.**  `GSP_PHYS_GR_SURF_MAX` is now
  32 entries; each add/rebuild stamps a monotonic `seq`, and a full
  table replaces its coldest entry while never evicting the captured
  virtual-display surface or the A080 screen.  Eviction only drops the
  tracking record: alias fetch lines are never reused, so an evicted
  span cannot be reached through a stale alias and a later store to it
  is refused again (fail-closed).  Receipts: `SURFACE alias … tracked=1`
  and `SURFACE evict …` lines; the in-game FBO is now tracked from the
  first bind.
* **The world draw now binds its own tracked FBO.**  With the fix the
  in-game windows bind `RT-BIND … t=0x4f70000 1280x720 fmt=0xca` — the
  alias of the real HDR scene FBO `0x122558000` — in the same window
  that carries the 16x16/32x64 `0xd5` render-to-texture bind.  The
  window retires (`GUEST GR LAUNCH OK ok=11..17`) and the client VS +
  attribute prelude remain in place.
* **The display surface moves for the first time in three cycles.**
  The A080 sampler (BAR1 linear, 1920x1080) recorded the X weave for
  all of r117.  In r119 it records the desktop plus the GZDoom window:
  the top panel/titlebar rows are bright, the game area is black, and
  the level-load clear changes ~703 KB of the surface at 53.9 s, with
  small clock/cursor deltas afterwards.  The game window itself stays
  black.
* **The draw still produces no colour writes.**  The retirement
  witnesses show only 0–2 guest pages changed per launch (the
  program/method page class); no FBO page changes and no copy-out
  changes (`bounce copy-out: 0 changed`).  The replay executes the
  window's setup and RT-bind state but issues no rasterising draw: the
  client's DRAW_IAB is not in these windows, and the synthetic DRAW_IAB
  is not a safe substitute (below).
* **The synthetic draw corrupts even with the table fixed.**  r118 ran
  `sema_gl_mme_draw_iab=8` + `sema_gl_mme_draw_iab_vb=1` with the new
  table and the safe bracket: GZDoom reached the first in-game window
  and the guest died with the known heap-corruption MCE within seconds
  (`MCE: Killing gzdoom … hardware memory corruption fault`).  r120 ran
  the same budget with the VB prelude *off* (`draw_iab_vb=0`) and the
  guest hit the identical fault during game start (`System BUS error`,
  address `0x6045f78eb591`, byte-for-byte the r118 address): the
  synthetic DRAW_IAB is itself the wild writer, independent of the
  prelude and of the store bracket.  Do not use it for the video lane.
* **sdl_cap cannot reach 60 fps.**  The GL swap shim captured five
  frames in 180 s (all black): the replayed draws cost seconds each,
  so the guest swap rate is ~1 frame/20–50 s.  Even with a correct
  present the current replay speed cannot produce a 60 fps capture; the
  video gate needs the draw and the replay rate.
* **Residual anomaly: small `0xd5` RTTs are redirected to the screen.**
  The RT audit rewrites the 16x16/32x64 `0xd5` binds
  (`0x57b0400`, `0x5750e00`, `0x5940c00`) to the 1920x1080 screen alias
  (`RT-AUDIT-ALIAS … -> 0x4000000`).  That keeps the store bounded but
  points a render-to-texture pass at the display surface; with
  `sema_gl_rt0_fix=0` a one-page `0xd5` target cannot be aliased (the
  builder requires two pages).  This is the first candidate for the
  missing render-to-texture content.
* **State/evidence.**  Tested module `69342f73…` (md5 `e7504bd2…`),
  built from the tree at `08f207d7` + the table fix, host 6.8.0-151,
  guest 6.8.0-149, stock 570.144, `gate-init.gdb` patches only.
  Params `params-r119-insmod.txt` (params-r106 + `vs_prelude=1`,
  `attr_prelude=1`, `draw_iab=0`, `shadow_vtg_client=1`,
  `draw_iab_entry=1`, `stub_body_only=1`, `iram_gate=0`,
  `live_at_complete=1`).  Evidence `/tmp/opencode/vdisp/evidence-r119/`
  (full dmesg follower log, `tracked=1` receipts, world-draw RT binds,
  retirement witnesses, A080 manifest/raw/PNGs, sdl_cap raw, module sha,
  serial, fsck).  No video, no upload, no merge; host clean (QEMU by
  exact PID, mdev removed, `vgsp` unloaded, `/dev/shm` empty, GPU
  0 MiB), no reboot.
* **Next single defect.**  The in-game window carries no client
  DRAW_IAB, so the replayed draw never rasterises.  Find where the
  client's draw call is lost between the captured push and the emitted
  window (the 3D window drop/replay path), or make the synthetic
  DRAW_IAB safe by aliasing the vertex stream it binds; in parallel,
  either alias the one-page `0xd5` RTTs or keep them out of the screen
  alias.  Require `GUEST-WIT retire` colour-page changes on the tracked
  FBO, then a non-black sdl_cap swap/A080 game area, before capture.

## 47. 2026-12-01 (r121–r124): THE DRAW CALL WAS NEVER MISSING — A NON-DRAW CARRIER STUBBED THE ENGINE-GLOBAL SA[0] AND LOCKED OUT THE CLIENT BODY; THE CLIENT BODY NOW EXECUTES AND THE REAL WORLD DRAW METHODS ARE SEEN, BUT THE DRAW WINDOW STILL RETIRES WITHOUT COLOUR AND THE CLIENT-BODY LANE REPRODUCES THE WILD-WRITE CRASH. NO VIDEO.

The §46 next defect was "find where the client draw call is lost".
The r121–r124 receipts answer it: the call is `CALL_MME_MACRO(0)`
(`0x8d480e00`, imm `0xd48`) and it was in every in-game window.  It was
not dropped by `3D win-drop`; it was **held because the host had
rewritten the client's START-ADDRESS RAM slot 0 to the packed end-noop
stub**.

* **The stub decision mutated an engine-global table.**  The
  `sema_gl_mme_stub_body_only` lane installs the two-NOP stub at
  `SA[0]` and calls `gsp_sema_mme_sa_force(0, stub)` — a write into the
  one host table the per-launch SA re-arm publishes to the engine.  The
  predicate also required the *current* window to carry the GZDoom
  CALL word.  A prelude carrier or an early setup chunk without it thus
  installed the stub and permanently pointed `SA[0]` at the end-noop;
  every later draw window resolved `CALL(0)` to that entry with
  `cov=0` and was held.  Live receipts: r119 `MME-STUB-BODY slot=0
  entry=0x42a (was=0x0)`, r121 `entry=0x4c2 (was=0x0)`, then every
  in-game `MME-CALL-SEL-HELD slot=0 addr=0x42a/0x4c2 reason=stub-body`.
* **Fix (host-only).**  The service keeps the client's own last-wins SA
  table separately (`gsp_sema_mme_sa_client_get`), updated only by the
  client's `0x11c/0x120` uploads, never by host forces or golden fills.
  The booter's "is the client body resident?" check reads that table,
  keeps a covered non-stub client body independent of the current
  window shape, and re-publishes the client entry when a draw build
  finds a previous stub in the mutable table.  An uncovered body still
  gets the fail-closed stub.
* **The draw now executes.**  r122/r123 show
  `MME-CALL-SEL-EXEC slot=0 addr=0x0 src=client-capture draw=1` on the
  in-game windows, the tracked 1280x720 FBO alias is registered
  (`SURFACE alias va=0x122558000 ... -> 0x4f60000 tracked=1`,
  `RT-BIND ... t=0x4f60000 1280x720 fmt=0xca`), and the replay reaches
  the real world draw methods: `VERTEX_STREAM_FORMAT 0x1c00`
  (`fmt=0x1014`), `CALL_SETUP_FIXED_CONST`, `BEGIN 0x1618`,
  `SET_VERTEX_ARRAY_START 0xd74`, `DRAW_VERTEX_ARRAY 0xd78`, `END
  0x1614`, and a `DRAW_INDEX_BUFFER_BE_A/B` + `DRAW_VERTEX_ARRAY_BE_A`
  indexed window.  The level-load clear still moves the screen
  (321–323 pages zeroed), and the display shows the desktop plus the
  window.
* **The capture cap is load-bearing.**  Raising the MME prelude buffer
  3584 -> 6144 captured the seven previously dropped tail runs (named
  by the new `sema-mme-prelude DROP addr/span/pc` receipt: pc `0x42a`,
  `0x442`, `0x456`, `0x46f`, `0x47d`, `0x48b`, `0x496`), but the tail
  also carries a ~1024-word `LOAD_CONSTANT_BUFFER(0x2390)` run that the
  replay channel cannot retire: every load-only carrier sticks at
  `WINPROBE P0 hdr=604008e4 (NON_INC m=0x2390)`, the long form overruns
  the block, and the pack image inflates 2799 -> 3654 words.  The cap
  stays 3584; the drop receipt makes a future capture change
  evidence-driven.
* **Two negatives define the next wall.**
  (a) Executing the client CALL(0) body on the in-game window
  reproduces the same wild-write class as the synthetic DRAW_IAB:
  `System BUS error (signal 7)` after MAP01 and 321–323 pages of guest
  memory zeroed.  The body is the SETUP_FIXED_CONST macro
  (`MME-CALL0-BODY ... golden0-same=1 (setup body; draw absent)`), not
  the world draw.
  (b) The r1794 safe mode 3 (`sema_gl_mme_call_sel=3`, hold every
  CALL(0) body) is clean — all in-game CALLs log
  `MME-CALL-SEL-HELD reason=mode3-hold-all` — and the world draw
  windows are submitted with the real methods, but their launches do
  not retire: `GR LAUNCH FAILED ... ch_rel=0x00000024/0x64/0x107
  want=0x0000000e`, `GUEST-WIT retire: 0–2 changed` pages, no colour.
  The engine writes a stale client release value instead of the host
  tail, and the next window eventually poisons (`mme_pc=513
  mac=0xf1`).  Mode 3 is the safe lane; its completion/target path is
  the missing piece.
* **The one-page `0xd5` anomaly did not reproduce.**  r122/r123
  `RT-AUDIT ... outside=0 redirected=0`; the tracked aliases are the
  1280x720 `0xca` targets (`0x4810000`, `0x4f60000`, `0x5c60000`).
  The screen alias rewrite remains only for bind groups that already
  name the screen.
* **Display/pixels.**  sdl_cap remains black (r122/r124: 0–20 non-zero
  bytes, RGB all zero); the A080 sampler's green 973k-byte pattern is
  the X wallpaper, not game content, and the desktop plus a black
  GZDoom area is what the display carries.  No video, no upload.
* **State/evidence/commits.**  Host 6.8.0-151, guest 6.8.0-149, stock
  570.144, repo `gate-init.gdb` patches only.  Tested module
  `5fb53a12…` (r124; the final tree with a comment-only edit builds
  `da48cf56…`).  Params `params-r119-insmod.txt` (r121–r123) and
  `params-r124-insmod.txt` (`sema_gl_mme_call_sel=3`); r121/r122 also
  tried `sema_gl_mme_block_cap=1024`.  Evidence
  `/tmp/opencode/vdisp/evidence-r121/` … `evidence-r124/` (full dmesg
  follower logs, capture/drop receipts, CALL-SEL receipts, `tracked=1`
  aliases, world DRAW-CENSUS, GUEST-WIT retirement pages, A080
  manifests/PNGs, sdl_cap raws, guest dmesg, fsck).  No video, no
  upload, no merge; host clean (QEMU by exact PID, mdev removed,
  `vgsp` unloaded, `/dev/shm` empty, GPU 0 MiB), no reboot.
* **Next single defect.**  The draw window's completion/target path.
  With the CALLs safely held (mode 3), decode why the submitted
  1280x720 draw window retires with a stale client release
  (`ch_rel=0x24/0x64/0x107` vs the host `0xe`) and why the bound RT
  alias still has no colour pages.  A host-authored solid clear into
  the tracked FBO alias is the control that separates "engine cannot
  store the FBO" from "the draw methods never reach the store".  Do not
  reopen the colour target/release word/`0xd48` immediate/pack
  ordering/zero filters/carrier fix; do not execute the client CALL(0)
  body on the in-game window again until its DS/CB/VS state is proven
  complete; do not use the synthetic DRAW_IAB.

## 48. 2026-12-01 (r125): THE TRACKED-FBO CLEAR CONTROL FIRES ON THE IN-GAME WINDOW, BUT THE LAUNCH NEVER FETCHES (GP_GET FROZEN, PACK PARTIAL) SO THE CLEAR CANNOT STORE; THE EMITTED COLOUR BIND IS THE 6-WORD FORM. NO VIDEO.

The §47 next defect was the draw window's completion/target path, with a
host-authored solid clear into the tracked FBO as the control.  This
wave built and ran that control.

* **The emitted colour bind is the 6-word 0x800 form.**  The in-game
  window opens
  `20060200 00000000 04000000 00000780 00000438 000000e6 00000040
  20010487 0fac6882` — a 6-data-word colour-target group (VA
  `0x4000000`, 1920x1080, fmt 0xe6) followed by the CT select.  The
  first control revision required eight data words and therefore never
  matched; accepting both the 6- and 11-word forms makes it fire:
  `CLEAR-PROBE bind=0x4000000 va=0x121000000 1920x1080 fmt=0xe6 at=7
  call=23 window=432->439`.
* **The probe.**  `sema_gl_clear_probe=1` inserts a host-authored
  magenta `SET_COLOR_CLEAR_VALUE` (0xd80..0xd8c) + `CLEAR_SURFACE`
  (0x19d0 <- 0x3c) run immediately after the window's own matching
  0x800 bind and before the first CALL, because a held CALL parks the
  fetch before the release tail.  The bind is the client's own, already
  rewritten to the tracked alias by the patch pass; the target geometry
  comes from the existing RT0 parameters.  Default off = byte-identical
  windows.
* **The store cannot be observed because the launch never executes.**
  The probed window was submitted/retried with `qmd_rel=0`, `ch_rel=0`
  (or the client's stale `0x7949`) and no fetch; the pack gate logs
  `MME-PACK-GATE ... pack_done_gen=0 ... dropped (packed program
  partial)`.  A 4 s A080 sample after the probe (9 frames) reads
  `nz=270830`, zero magenta pixels, unchanged.  The control therefore
  proves the insertion position, the aliasing and the gate, not the
  store path.
* **Alias resolution census.**  A new host-only census records per
  non-A080 alias how each PTE was resolved (owner-VAS resolver / launch
  page set / reloc cache / dummy / audit reject).  The 216x162 `0xca`
  FBO alias resolves `res=101 dummy=0 audit=0`; the 1280x720 HDR target
  did not appear before the pack wall in these boots.
* **Scope limit of the VA-read witness.**  A new `gsp-phys-va-read`
  debugfs snapshots a guest GPU VA through the owner-VAS resolver, but
  outside a launch it resolves only the first page of a 0xca FBO
  (`resolved=1 unresolved=19`); the in-build census resolves all 101.
  The census is the authoritative resolution source.
* **Boot lottery.**  Of six cycles, one reached a working GLX context;
  the others held the DDX lane (`head-decode MISS ... no-release`,
  `DDX-REL-AUTH ... already`, `rebuild deferred (DDX active)`) and the X
  driver logged `Wait for channel idle timed out`.  The good boots still
  wedged later at the MME `pc=931`/pack wall.  A stale bringup habit of
  re-writing the guest-RAM ranges with a 3 GiB split (after the cycle's
  correct q35 2 GiB split) was removed; it can corrupt translations and
  must not be reintroduced.
* **Next single defect (revised).**  The in-game window's fetch/execute
  and the MME pack completion, not the store path.  The clear probe is
  ready; acceptance remains a fetched window, a colour-page change on
  the tracked target, and a non-black sdl_cap/A080 game area.  No video,
  no upload, no merge; host clean, no reboot.

## 49. 2026-12-01 (r126): THE PARK-PATCHED PACK COMPLETES, THE IN-GAME WINDOW FETCHES, AND THE HOST-AUTHORED CLEAR STORES INTO THE A080 DISPLAY (921600 PURE MAGENTA PIXELS); THE GAME'S OWN WORLD DRAW STILL DOES NOT PRESENT. NO VIDEO.

The §48 next defect was the in-game window's fetch/execute and the MME pack
completion, with the clear probe as the control.  This wave combined the r101
park-patch recipe with the r124 client-SA fix and got the first engine store
through a real in-game window.

* **The park patch completes the pack.**  With
  `sema_gl_mme_park_pc=931` (the end-noop written at word 2793, the slot-58
  entry the MME stalls on), `sema_gl_mme_iram_gate=0`,
  `sema_gl_mme_live_at_complete=1` and `stub_body_only=1`, the run logs
  `MME-PARK-PATCH pc=931 word=2793`, then
  `MME-PRELUDE pack ir_words=3198 runs=67 sa=54`,
  `MME-PRELUDE emitted gen=6 words=3580`,
  `MME-PACK-EMIT ... pack_done_gen=6` and
  `MME-PACK-REARM ... pack complete + contiguous load; calls released`.
  The previous boot never left `pack_done_gen=0` because every state-only
  MME park ran the bounded force-complete, which wipes the context and
  rewinds the pack; patching the stalled instruction ends that loop.
* **The windows fetch and retire.**  Immediately after the rearm the in-game
  windows report `GUEST GR LAUNCH OK` (`ok=13..25`, `ch_rel=0x17/0x1a`, one
  pack emission per launch) and the later game-channel windows retire
  (`ok=26..50`, `ch_rel=0x24/0x32/0x38`).  `MME-PACK-GATE ... dropped` no
  longer fires for those windows.
* **The clear probe stores.**  `CLEAR-PROBE bind=0x4000000
  va=0x121000000 1920x1080 fmt=0xe6 at=7 call=56 window=419->426
  push=0x422c530` is emitted, the same launch retires (`ok=19`), and the
  A080 raw frame taken after it contains exactly 921600 pixels of pure
  `(255,0,255)` - a 1280x720 engine store into the screen alias.  The
  surface returns to the X weave after the single store, so the probe is a
  control, not a persistent paint.  This closes the §47/§48 "the clear
  cannot store" question: the in-game window fetch, the aliasing and the
  store path all work.
* **The world draw reaches its tracked FBO but does not present.**  The
  first game window after the channel transition (`push=0xe5ad428`, 88
  words, client VS entry, `BEGIN 0x1618` / `SET_VERTEX_ARRAY_START 0xd74` /
  `DRAW_VERTEX_ARRAY 0xd78` / `END 0x1614`) is fetched (`WINPROBE gp_get=4`)
  but holds on the re-registered channel's stale release (`ch_rel=0x24`
  vs the captured `want=0xe`); the later windows bind the tracked 1280x720
  `0xca` FBO alias (`RT-BIND ... t=0x6570000`, source `va=0x122558000`,
  `tracked=1`) and retire, and one launch changes 1170/2040 relocated
  operand pages, but the FBO-to-screen present stays black (`bounce
  copy-out: 0 pages`, A080 game area black, sdl_cap frames black).
* **X boot and same-boot reuse.**  The r125c start sequence (wait for an
  even modeNum, kill only an X that stayed odd) reached GLX on attempt 2;
  a second game run in the same boot needed one more X start after the
  first run before GLX returned, then reached the tracked FBO bind and the
  clear probe again (one partial 95696-pixel magenta frame).
* **Next single defect.**  The game world draw's FBO-to-screen present and
  the shared release semaphore across channel incarnations: a deferred
  world draw must not wait 20 s for a captured payload once the client's
  own release word has advanced, and the composited 0xca FBO must reach
  the screen alias the clear probe already stores into.  Acceptance is
  unchanged: a non-black sdl_cap swap or A080 game area, then a capture.
  No video, no upload, no merge; host clean, no reboot.

## 50. 2026-12-01 (r127): THE DEFERRED-RELEASE REDIRECT AND THE GENERATION REVERIFY ARM FIRE, BUT THE IN-GAME DRAW STILL WILD-WRITES GUEST KERNEL MEMORY AND PRESENTS NOTHING. NO VIDEO.

The §49 next defect was the deferred world draw's stale channel release and the
composited FBO reaching the screen.  This wave implemented both host-side
guards, ran one cycle, and moved the wall to a harder failure: the in-game
lane's engine stores are not bounded to the tracked surface, and they corrupt
guest kernel memory before any non-black frame is presented.

* **Deferred-release redirect.**  Before zeroing a resolved client release
  word, the backend now reads it.  When it already carries a different payload
  (the semaphore is shared with a newer channel incarnation) the word is left
  alone and the launch's completion moves to the module semaphore; once the
  PBDMA has walked the block the launch retires instead of holding the
  single-inflight lane for the timeout ladder.  Live receipts:
  `GR-REL-AHEAD ... ch=00097202 want=00000032` and
  `GR-REL-AHEAD ... ch=00000031 want=0000000e` (push `0x422fb10`,
  `0x4205dd0`).
* **Generation reverify.**  A capture-generation change while a complete pack
  is kept arms the strict IRAM readback on the next idle build
  (`MME-REVERIFY-ARM gen=5 cur=7`); a resident image passes, a lost one rewinds
  and re-emits (the window is deferred, never faulted).
* **The game ran and retired windows.**  X/GLX was green on attempt 2
  (`MODENUM 2`, 570.144).  MAP01 loaded, windows retired (`GUEST GR LAUNCH OK
  ok=24..28`, ~800 ms), and the clear probe fired
  (`CLEAR-PROBE ... push=0x4205dd0`).
* **No game frame is presented.**  The A080 sampler (983 frames) records only
  the synthetic magenta clear (frames 303-315, 403-407 decode to pure
  `(255,0,255)`) and otherwise the X weave.  Every game frame stays black.
* **The guest kernel is corrupted.**  After the draw windows the guest hits
  general protection faults in `kmem_cache_alloc` on `jbd2/sda1-8`, `qemu-ga`
  and `cron` with the same non-canonical slab pointer
  `0x1ff2370226da3a10` (Oops #4-#7), then a page fault in
  `rwsem_down_read_slowpath`; the guest is unrecoverable.  This is the
  r124/r86 wild-write class reaching kernel memory.
* **Next single defect.**  Bound the engine's store target, not only the
  bounce copy-out: a calls-bearing window whose RT alias geometry (span, pitch,
  format) overflows the tracked surface must be deferred before submission.
  Acceptance is unchanged: a non-black sdl_cap swap or A080 game area, then a
  capture.  No video, no upload, no merge; host clean, no reboot.

## 51. 2026-12-01 (r128): THE COLOUR-TARGET GEOMETRY GATE AND THE INHERITED-STATE REASSERT LAND; THE GUEST KERNEL SURVIVES THE RUN AND THE WALL MOVES TO THE LOST-PACK LANE HOLD. NO VIDEO.

The §50 next defect was the unbounded engine store.  This wave implements the
geometry validation on the engine's own colour-target path (not only the
bounce copy-out), adds the inherited RT0/RT1 re-assert the r127 class needs,
runs one guest cycle, and lands on a narrower failure: after a lost MME pack
the deferred carrier holds the single-inflight lane.

* **Geometry gate.**  Before a calls-bearing window is submitted, every
  `0x800`/`0x840` bind that executes before the first CALL (`0x3800..0x39fc`)
  must carry its own width/height/format (same-run or the adjacent `0x808`
  split form).  The bind's true footprint - `w * fmt_bpp * h`, with the
  `THIRD_DIMENSION`/`ARRAY_PITCH` layer bound when present - must fit the
  tracked surface span (declared pages plus the alias slack).  An untracked
  target is accepted only when its geometry matches the tracked fallback
  exactly.  A failure is counted (`RT-GEOM-GATE`) and the launch is deferred
  through the pre-doorbell `MISS-ABORT` path; this gate itself never fails
  open.
* **Inherited-state re-assert.**  The engine's colour-target state survives
  between windows; the host-built carriers bind RT1 only and inherit RT0.
  Before the first CALL, each selector the window does not bind is re-asserted
  at the window head from the last validated bind (or the tracked display
  surface when none has been learned), at the CURRENT tracked alias with an
  explicit geometry and memory word (`RT-PERSIST-REASSERT`).  A liveness check
  refuses a re-assert whose owner VAS now answers a different first page.
  The surface table records the declared geometry it was built for.
* **The guest kernel survived.**  One fresh cycle (host 6.8.0-151, guest
  6.8.0-149, stock 570.144, repo init-gate patches only) brought X/GLX up on
  attempt 2 (`MODENUM 2`), loaded MAP01, fired the re-assert 18x, kept every
  audited bind inside its tracked alias (`RT-AUDIT hits=2..3 outside=0
  redirected=0 unbounded=0`), and fired no geometry gate.  The guest stayed
  alive to uptime 582 s with zero general-protection/Oops/BUG lines - past
  the r127 oops window (t=275-313 s).  The caveat is explicit: the lane
  stalled after ten launches, so the exact r127 sequence was not re-exercised;
  this is a first clean cycle, not a full A/B.
* **The clear still stores.**  `CLEAR-PROBE bind=0x4000000 va=0x121000000
  1920x1080 fmt=0xe6` fired and retired; `GUEST-WIT retire` recorded 962/2031
  changed pages on the display alias.  No game frame was presented.
* **The wall: a lost pack holds the lane.**  `MME-REVERIFY FAIL gen=8`
  reports the kept pack lost; the client retries the draw every ~19 s,
  `GR-REL-AHEAD` fires on each retry, but the block never retires
  (`poll ch_rel=0x21`, rearm ladder repeating).  The FE parks at the held CALL
  because the macro body is not resident, so the PBDMA never walks the block
  and every later draw waits.  No `sdl_cap` frame and no A080 game area
  appeared (971 static X-weave frames).
* **Next single defect.**  Bound the lost-pack episode: when the kept pack
  fails the reverify and the re-emission cannot restore it, the launch must
  retire through the deferred/software-completion path within a fixed ladder
  instead of polling forever, so the game's next window can run.  Then the
  present (`0xca` FBO -> screen) and the capture.  No video, no upload, no
  merge; host clean, no reboot.


## 52. 2026-12-01 (r129): THE LOST-PACK LANE DEADLOCK IS BROKEN - THE GOLDEN PACK-CARRY REBUILDS THE PACK IN 0.8-10 s, THE LANE KEEPS RETIRING, AND THE GAME'S SCREEN CLEAR LANDS; THE WORLD DRAW'S CONTENT IS STILL BLACK. NO VIDEO.

The §51 next defect was the unbounded lost-pack lane hold: after the kept
pack failed the strict reverify, the client's in-game windows carried only a
partial pack prefix, the pack gate deferred them, and the MISS-RETRY tick
kept re-offering the same dropped window while the host golden pack-carry -
the only mechanism that can rebuild the full 3198-word image - never fired
because an unoffered client candidate always stood in front of it.  This
wave bounds the episode and gives the re-emission its own turn.

* **LOST-PACK-RETIRE.**  The strict IRAM readback failure that voids a
  completed pack now opens a bounded lost-pack episode (30 s or until the
  pack completes).  While it is active a deferred client launch is retired
  through the existing software-completion path instead of being re-armed
  for a retry: the launch itself still runs the proven LOAD-ONLY carrier
  shape, its emission is kept, and its guest release is authored, but it no
  longer holds the single-inflight lane with a launch that cannot execute
  against a partial program.  The submit also skips its multi-entry
  re-publish ladder on the first timeout for this class
  (`GR-LOSTPACK-FAIL`).
* **The pack carrier goes first.**  While the episode is active the
  pack-continuation carrier is offered before the pass's client candidates
  (and its request gate accepts an unoffered candidate).  The deferred
  windows are dropped by the pack gate anyway; letting one queue first only
  kept the lane busy with a launch that could not run.
* **It rebuilds the pack.**  One guest cycle (host 6.8.0-151, guest
  6.8.0-149, stock 570.144, repo init-gate patches only) brought X/GLX up
  on attempt 2, loaded MAP01, and fired `MME-LOSTPACK begin` seven times.
  Six episodes ended `pack-complete` after 0.8-10.2 s, four via
  `MME-CARRY-FIRE h=0xbeef0100 gen=N off=0/3198` (the carrier launch
  retired in 315-319 ms), and 61 launches retired (`GUEST GR LAUNCH OK`,
  `ok` up to 61).  The A/B matters: the first build of this wave (retire
  only, carrier still post-loop) let the second episode run into its 30 s
  deadline and fall back to the old re-offer loop; adding the pre-loop
  carrier offer is what made the rebuild deterministic.
* **The game's screen clear lands.**  The in-game window that binds the
  tracked 1920x1080 display alias (`RT-BIND ... t=0x4000000 1920x1080
  fmt=0xe6`) executes: `GUEST-WIT retire` records 962/2038 changed pages,
  each magenta (`0x00ff00ff`) word cleared to zero - the game's own
  clear/present into the A080 display alias, not the synthetic clear probe.
  The A080 sampler shows the corresponding frames (mean 74.699 on the
  magenta probe frames, 18.033 on the X weave).
* **The world draw's content is still black.**  The sdl_cap FIFO produced
  only 8 frames (0.13 s, all black) before the client stopped swapping;
  the A080 game area is black, the tracked 1280x720 `0xca` FBO source VA no
  longer resolves through the owner VAS after the channel recycle (1/512
  pages), and the game keeps pushing scene windows
  (`DRAW-SCAN-PRE ... found=378`) whose completion the client's own GL
  fence waits on.  The lane is healthy; the remaining wall is the draw's
  DS/CB/VS state and its client body, as §49/§50 predicted.
* **The guest survived.**  Zero general-protection/Oops/BUG lines, guest
  uptime 572 s, QGA responsive through the whole game run (300 s) and the
  shutdown; no wild-write recurrence.
* **Next single defect.**  Make the in-game window's client draw body run
  against complete DS/CB/VS state (the attr/VTG prelude now reaches the
  game channel - `SHADOW-VTG-CLIENT keep`, `SPH-SLOT1-BIND`,
  `MME-VS-BIND/CALL synth`) and let its completion reach the client's GL
  fence, so the `0xca` FBO rasterises a non-black world frame and the
  present composites it.  Acceptance is unchanged: a non-black sdl_cap
  swap or A080 game area, then a 20-40 s capture.  No video, no upload, no
  merge; host clean, no reboot.

## 53. 2026-12-01 (r130-r134): THE CLIENT FBO IS NO LONGER ALIASED TO THE DISPLAY GEOMETRY; THE DISPLAY DETECTION IS EXACT-VA NOW; THE VERTEX-STREAM SHADOW IS THE NEXT NAMED WALL. NO VIDEO.

The §52 next defect was attacked in five guest cycles. One real
aliasing defect was found and fixed; two state hypotheses were falsified;
the vertex-fetch wall is now named with a receipt. No video, no upload,
no merge; host clean, no reboot.

* **r130 (negative): boot-wide raster/viewport prelude.**  With
  `sema_gl_raster_prelude=1`, `sema_gl_viewport=1` and
  `sema_gl_viewport_ctl=0xf` the first game windows logged
  `RASTER-ENABLE` and `VIEWPORT emitted` (1024x768 / 1920x1080 from the
  stale C597 shadow), but GZDoom stalled before MAP01 and the lost-pack
  carrier went `MME-CARRY-WAIT reason=self-busy` for minutes instead of
  rebuilding the pack in <10 s.  The large `GUEST-WIT 769/2032` stores in
  that boot are the client's own screen clear (magenta probe content
  cleared to zero), not draw stores.  The prelude is not a safe default;
  drop it.
* **r131 (root cause found): a client FBO was aliased to the display.**
  The boot reached MAP01, then the game process died with
  `Bad page cache` / `BUG: Bad rss-counter` in the guest kernel and a
  SIGBUS in `threaded-ml`.  Host receipts showed the 1296x847 client
  surface at VA `0x1217d8000` built as `SURFACE alias ... trusted=0`
  with `SURF-WRITE-AUDIT ... rejected=1018/1072`: the alias builder's
  display test was a VA span
  `[0x121000000, 0x121000000 + 0x80e000)`, so every client FBO in the
  screen's VA neighbourhood was aliased to the A080 display geometry.
  The first 54 pages of the client window were drawn into the display
  tail; the remaining 1018 were replaced by the module zero page.  That
  is both a black-FBO and a store-target-confusion class.
* **Fix (source `r130`).**  `gsp_phys_gr_surface_alias_locked()` now
  treats a surface as the display only at the exact A080 VA
  (`0x121000000`).  The captured colour-target VA is deliberately not
  used: in-game the capture follows the client's own 0xe6 window FBO, so
  using it would re-create the same span confusion.
* **r132 (fix verified): the client FBO gets real pages.**  The 1296x847
  surface now builds `trusted=0 res=0 launch=1 reloc=1103 dummy=0` and
  `SURF-WRITE-AUDIT ... rejected=0`; the 1280x720 `0xca` scene FBO builds
  `trusted=1 res=1832 dummy=0`.  The guest kernel reported no
  `Bad page cache`/Oops in this cycle.  GZDoom still died at MAP01, but
  the crash changed class: a plain user-space null dereference
  (`segfault at 8 ... in gzdoom`, `mov eax,[rdi+8]`), i.e. a GZDoom/GL
  resource object is NULL, not guest-memory corruption.
* **r133 (negative): the clear probe is load-bearing.**  Turning
  `sema_gl_clear_probe` off (r133) stalled the game at the menu with zero
  sdl_cap frames; the host-authored magenta clear is what wakes the
  client's completion path in the current state.  It stays a diagnostic,
  never a proof frame.
* **r134/r135: vertex-stream FB walk (validated, not sufficient).**
  The in-game `MME-VSTREAM-LINE` receipt from §52 shows
  `pages=2 dummy=0 vid=0 ... hpa0=<host page> first8=00000000 ...`: the
  client's vertex stream is a vidmem page whose emulated shadow is empty,
  and the pin-first resolver answered a SYS page, so the vidmem path
  (`vid=1`, real FBMEM PTE) never fired.  `gsp_sema_gr_fb_walk()` now
  walks every published VAS and returns an FB-aperture answer;
  `gsp_phys_gr_fetch_vid_off_locked()` uses it when the FB shadow is
  empty or absent, pointing the fetch line at the real FBMEM page.  The
  r135 boot reached the in-game window and logged
  `MME-VSTREAM-LINE ... dummy=0 vid=1 fb0=0x11b0000` three times, so the
  fix works.  It is not sufficient: GZDoom still died at MAP01
  (`MCE: Killing gzdoom:1446 due to hardware memory corruption fault at
  59ec1f94d8b8`, then `BUG: Bad rss-counter state`); sdl_cap captured 3
  frames (2 swaps) and the 0xca scene FBO still changed 0 pages.  The
  remaining wild store is not the vertex fetch.
* **MISS-ABORT witness.**  The pre-doorbell abort now prints up to four
  missed operand page VAs and the captured surface VA
  (`MISS-ABORT ... va=[...] cap=0x...`), closing the diagnostic gap that
  hid the release carrier's two unresolvable operands in §52.
* **State.**  Tested modules: `85a1df81…` (exact-VA fix + MISS witness),
  `c6082459…` (exact-VA only), `8a44d73d…` (+ VSTREAM-FB), final source
  build `e5717611…` (comment placement only).  Params:
  `params-r133-insmod.txt` (probe off), otherwise the §52
  `params-r126-insmod.txt`.  Evidence: `evidence-r130/` … `evidence-r134/`
  (host live dmesg, A080 manifests, bringup logs, module sha, params,
  fsck).  Guest root fsck'd each cycle; host clean after each: QEMU by
  exact PID, mdev removed, `vgsp` unloaded, `/dev/shm` empty, GPU 0 MiB.
* **Next single defect.**  Validate the VSTREAM-FB fix on a boot that
  reaches the in-game window and require `MME-VSTREAM-LINE ... vid=1` on
  the client's stream VA; then require the draw to fetch real vertices
  (`GUEST-WIT` pages on the `0xca` FBO) and the null-deref to disappear.
  If the in-game window still shows `vid=0`, the FB walk's aperture or
  VAS selection is the next variable.  Do not reopen the colour
  target/release word/`0xd48`/pack ordering/zero filters/carrier fix; do
  not use the synthetic DRAW_IAB; do not upload a synthetic/black proof.

## 54. 2026-12-01 (r136-r138): THE WILD SURFACE STORE IS GATED ON THE SUBMITTING CHANNEL'S VAS; MAP01 SURVIVES; THE PARTIAL-PACK DEADLOCK IS BROKEN; THE FE PB FETCH RESET IS THE NEXT WALL. NO VIDEO.

The §53 next defect was attacked in four boots on 6.8.0-151 (guest
6.8.0-149, stock 570.144, repo `gate-init.gdb` only). Two product-side
defects were fixed with live A/B receipts; a third change (PB start-page
rotation) is implemented and receipted negative. No video, no upload, no
merge; host clean, no reboot.

* **r136/r136c (owner-VAS store gate).** The in-game 1296x847 client FBO
  (`0x1217d8000`) was aliased from the VA-keyed general chain
  (`reloc=1104`, `trusted=0`), which can answer a previous allocation or
  another client's page for the same VA. The r135 MCE/Bad-rss class is
  an engine store through such a page. `gsp_sema_gr_surf_owner_prove()`
  now resolves each non-display surface-alias page through the page
  tables of the VAS owned by the submitting GR channel; a page that VAS
  does not map at that VA is mapped to the module zero page (fail
  closed). Live receipts: `SURF-OWNER-GATE ... proved=1800 miss=0` for
  the 1280x720 scene FBOs and `proved=1072 miss=0` for the 1296x847
  client FBO (r136c), and `proved=968 miss=104` when the tail pages were
  no longer mapped (r138; dummies, no corruption). The r136/r136c boots
  reached MAP01 and ran 380 s with zero MCE / `Bad page cache` /
  `Bad rss-counter` lines - the first cycles in this campaign with a
  live in-game window and an intact guest kernel.
* **r133 negative, r137 fix (partial-pack continuation deadlock).** A
  partial packed MME prelude (1536/3198) whose host continuation carrier
  was blocked behind an unoffered client candidate deadlocked the
  single-inflight lane: `MME-CARRY-WAIT reason=client-candidate` /
  `self-busy`, the window re-deferred every pass, the client GL fence
  never completed. The existing lost-pack episode (r129) now also opens
  on this partial-pack stall: the deferred window is retired through
  software completion and the golden carrier owns the lane. r137 logged
  `MME-LOSTPACK begin reason=pack-partial-stall` then
  `MME-LOSTPACK end reason=pack-complete waited_ms=1455`; the in-game
  window (client FBO alias proved 1072/1072, RT0/RT1 to the display and
  `t=0x47a0000 1296x847`) then submitted.
* **r137/r138 remaining wall: the PBDMA never restarts the block.** The
  real in-game window is a second short block on the same channel after
  a retired 349-word load-only launch. Its entry is fetched
  (`gp_fetch=5 gp_get=5`) but the PB fetch pointer stays at the previous
  block's end (`pbfetch=0x101574 = 349*4`, `voff=349/530`,
  `pc_valid=0`): the FE parks instead of loading the new e0. PB-ALT
  alternates the start page for short blocks (r138: `e0=0x00102000`,
  `block_va=0x102000`) and still shows the stale pointer
  (`pbfetch=0x101334 = 205*4` of the previous block). A later wedge
  re-arm recovered the lane (`fe0=0x00020003`) but the client had
  already stopped. The FE/PBDMA fetch reset before the next
  calls-bearing entry is the next named defect.
* **State/evidence.** Tested modules: `69c9f08c…` (owner gate; r136,
  r136b, r136c), `e7ca0f4a…` (owner gate + partial-pack episode; r137),
  `ab7dd87b…` (owner gate + pack episode + PB-ALT; r138). Params are the
  §52 `params-r126-insmod.txt` in all cycles. Evidence:
  `evidence-r136/`, `evidence-r136b/`, `evidence-r136c/`,
  `evidence-r137/`, `evidence-r138/` (host-live logs, A080 manifests,
  bringup logs, module sha, params, fsck). Commit `23f29a43` on
  `campaign/r76`. Master / `b1-sa-stub` / `vid76-bar1` untouched. No
  merge (video/readiness gate red). The graphical.target / Looking Glass
  plan remains `0ee80d29`, not executed.
* **Next single defect.** The replay lane must reset the PBDMA PB fetch
  pointer (or re-fetch the entry through the wedge path) before the next
  calls-bearing window after a retired short block; then the in-game
  window must retire and the tracked `0xca` scene FBO must store pages,
  then the present composites. Do not reopen the colour target/release
  word/`0xd48`/pack ordering/zero filters/carrier fix; do not use the
  synthetic DRAW_IAB; do not upload a synthetic/black proof.

## 55. 2026-12-01 (r139-r139c): THE PBDMA PB FETCH POINTER IS RESET TO THE NEXT BLOCK'S e0 AND THE IN-GAME ENTRY STARTS; THE REMAINING PARK IS A PENDING/PREFETCHED ENTRY AND THE HELD CALL LANE. NO VIDEO.

The §54 next defect was the replay lane's PB fetch reset. This wave implemented
the register-level reset, validated it on a host-only ladder and in three guest
cycles, and named the next two classes with receipts. No video, no upload, no
merge; host clean, no reboot.

* **Host-only register proof first.** The PBDMA `PB_FETCH`/`PB_FETCH_HI`
  registers are documented RW (`dev_pbdma.h`: ADDR 31:2, HI ADDR 7:0, LEVEL 9,
  SYNC 10, LENGTH 31:11). On a host-only stage-4 ladder, moving the pointer to
  the probe block's e0 with `LENGTH = words << 11` and then publishing a
  23-word 3D-class block retired it; a deliberately wrong LENGTH (5) made the
  same block park. This fixes the field semantics (LENGTH is in dwords at
  `31:11`) and proves the write is effective while the PBDMA is idle
  (`GP_PUT == GP_GET`).
* **Product helper (`23f29a43` base, r139 source).**
  `gsp_phys_gr_pb_fetch_reset_locked()` runs in the shared publish tail before
  the GPFIFO entry is written: when the entry's e0 is inside the PB arena and
  the live fetch pointer is a different arena address, it writes
  `PB_FETCH = e0` and `PB_FETCH_HI = (addr_hi | words << 11)`, reads back, and
  logs `PB-FETCH-RESET ... (applied|not-applied)`. A pointer outside the arena
  (the probe/ladder path) is never touched. Default on
  (`sema_gl_pb_fetch_reset=1`); PB-ALT's start-page rotation is retained only
  as the A/B path when the reset is off.
* **r139 guest validation (16 resets).** Live receipts:
  `PB-FETCH-RESET e0=0x101000 words=568 old=0x101914 newhi=0011c000 gp=0/0
  (applied)` and `e0=0x101000 words=1812 old=0x10292c ... (applied)`. The
  in-game window then starts at its own e0: `WINPROBE P0 pbfetch=0x101080
  pbf_hi=0010c000(len=536) voff=32/568` with `gp_get=1` for slot 0. The
  r137/r138 stale-pointer class (the fetch pointer parked at the previous
  block's end) is closed for an idle PBDMA.
* **The next class: a prefetched entry while the host publishes.** r139 then
  showed a 1780-word launch whose reset was skipped because the PBDMA held a
  prefetched, unconsumed entry (`GP_PUT != GP_GET`); the new block was written
  over the pending slot and the remaining-length field underflowed
  (`pbf_hi=0xffffd800` = -5 dwords). The helper now refuses to move a live
  fetch and logs `PB-FETCH-RESET-SKIP ... reason=pending-entry`. r139b/r139c
  logged 13/15 such skips once the partial-pack path left a pending entry.
* **r139b negative: PAIR-CHAIN off cuts a pack run.** With
  `sema_gl_pair_chain=0` the first stuck block was a 156-word MME pack part
  whose head is `a0c10045` (INC_ONCE method 0x114, LOAD_MME_INSTRUCTION_RAM,
  count 193 -> 194 words needed). The PBDMA overran the block
  (`pbfetch=0x101330`, remaining length -20) and every later window hit the
  pending-entry skip. The partial-pack emission must never truncate a run;
  PAIR-CHAIN stays default on.
* **r139c block-head witness.** A bounded `GR-BLOCK-HEAD` dump of the FINAL
  emitted block (`sema_gl_block_head=1`) shows the 568-word window's head:
  `SET_OBJECT c597`, the MME state seeds (0xd18/0xd19/0xd25..0xd2a, 0x8e0..)
  and the `0x11c/0x120` SA rearm pairs, then the client window. The r139
  "word 32" park is a stale-length/pending-entry artefact at that boundary,
  not a rejected class method. In this boot the same window reset
  (`gp=4/4 applied`) and retired (`GUEST GR LAUNCH OK ok=4`, 674 ms,
  `ch_rel=0` through `GR-REL-AHEAD`); the client CALLs remained held by the
  safe mode 3 (`MME-CALL-SEL-HELD reason=mode3-hold-all`), so the `0xca` scene
  FBO still stored 0 pages and the A080 stayed on the X weave.
* **Diagnostics left in the tree (host-only).** `gsp-phys-pbdma` (read PBDMA
  progress/PB fetch, write `"LO [HI]"` for the host-only A/B),
  `sema_gl_probe_arena` (publish raw/sized probe blocks on the PB arena for the
  A/B), `PB-FETCH-RESET-SKIP` receipts and the `GR-BLOCK-HEAD` dump.
* **State.** Module `b64e5759…` (r139) and `63b90a6f…` (r139b/r139c, the final
  tree). Params are the §52 `params-r126-insmod.txt`; r139b added
  `pair_chain=0`, r139c added `block_head=1`. Evidence
  `/tmp/opencode/vdisp/evidence-r139/`, `evidence-r139b/`, `evidence-r139c/`
  (host-live logs, A080 manifests, summaries, module sha, params, fsck). Guest
  serials: zero MCE / Bad page / Bad rss-counter / Oops / segfault in all
  three cycles. Host left clean: QEMU stopped by exact PID, mdev removed,
  `vgsp` unloaded, `/dev/shm` empty, GPU 0 MiB, nvidia rebound; guest root
  fsck'd (3029945/12844795 blocks, 0.2% non-contiguous).
* **Next single defect (ranked).** (a) Never publish a replay block into a
  GPFIFO slot whose entry the PBDMA already prefetched but did not consume:
  wait for `GP_GET == GP_PUT` (bounded) or defer the window, and make the
  partial-pack emission split only on complete run boundaries (the r139b
  156-word `0x114` run proves a cut). (b) Then re-run the in-game 568-word
  window with the reset applied and require the held-CALL lane's DS/CB/VS state
  to become complete so the tracked `0xca` scene FBO stores and the present
  composites. Do not reopen the colour target/release word/`0xd48`/pack
  ordering/zero filters/carrier fix; do not use the synthetic DRAW_IAB; do not
  upload a synthetic/black proof.

## 56. 2026-12-01 (r140/r140b): THE PENDING-ENTRY PUBLISH GATE LANDS (BOUNDED WAIT, PARK RECOVERY, CORRECTIVE PB-FETCH RESET); THE DISPLAY-ALIAS WINDOW RETIRES; THE HELD CALL(0) BODY IS THE REMAINING WALL. NO VIDEO.

The §55 next defect was the prefetched/unconsumed GPFIFO entry. This wave
implemented a publish gate, proved it host-only, found and fixed its
defer-only deadlock in a live cycle, and closed the pending-entry class.
No video, no upload, no merge; host clean, no reboot.

* **Host-only register proof first.** The ladder publisher now waits
  (bounded, default 100 ms) for the PBDMA to consume a pending entry
  (`GP_PUT == GP_GET` in the channel USERD) before writing the next entry. A
  new development-only `gsp-phys-userd-set` debugfs stages `GET PUT` on the
  sysmem USERD so the gate is testable without a guest. Gate on: a staged
  `gp=5/6` produced `PUBLISH-DEFER ... new entry NOT written` and the GR
  sized trigger returned `-EAGAIN` with no `GFX-PUB`. Gate off restores the
  r139 publisher and logs the exact hazard (`GFX-PUB slot=5 usr_gpput=6
  usr_gpget=5`).
* **The defer-only form deadlocked (r140).** One in-game 1812-word window
  timed out and its entry stayed pending (`gp=2/3`). With no owner left to
  run the timeout ladder, every later window deferred forever and the guest
  Xorg Oopsed in `_nv013263rm` (t=266 s). Defer-only is a negative.
* **The shipped fallback (r140b).** When the bounded wait fails, the
  publisher runs the proven park recovery (TSG preempt + resched) once,
  waits again, and only if the entry still sits there forces the publish
  and sets a one-shot flag so `gsp_phys_gr_pb_fetch_reset_locked()` moves
  `PB_FETCH`/`PB_FETCH_HI` to the NEW block's e0/length
  (`PB-FETCH-RESET-FORCE`). A failed publish also rolls the split-pack and
  prelude cursors back (`PUBLISH-ROLLBACK`). New params
  `sema_gl_publish_gate` (default 1), `sema_gl_publish_wait_ms` (100),
  `sema_gl_publish_force_pending` (default 1).
* **Live receipts (r140b, module `d2a3b653…`, source `5fe56b79`).** Two
  pending episodes both drained: `PUBLISH-DEFER gp=2/3` ->
  `WEDGE-REARM preempt/resched ret=0` -> `PUBLISH-WAIT gp=4/4 drained` ->
  the real window published at slot 4. No length underflow, no permanent
  `reason=pending-entry` skip. The in-game display-alias window carrying
  the host-authored clear (`CLEAR-PROBE ... 1920x1080 fmt=0xe6`) retires
  (`GR-PHASE total_ms=1204`, `GUEST GR LAUNCH OK ok=5`). Guest serial: zero
  MCE / Bad page / Bad rss-counter / Oops / segfault.
* **The remaining wall.** The tracked `0xca` scene FBO still stores 0 pages
  because every CALL(0) body stays held (`MME-CALL-SEL-STUB-SKIP slot=0
  mode=3`). The state inputs are now all visible on the in-game windows:
  `MME-CB-STATE sel=... xlat=1`, `SPH-SLOT1-BIND`, `ATTR-PRELUDE emitted
  gen=16 words=58/58`, `MME-STATE-SEED d19/d26..d2a`. The next wave must
  decide a *state-gated* CALL release (DS/CB + VS + resident pack + covered
  client body) rather than re-enabling mode 1 or executing the partial body
  blind. No synthetic clear is a video proof.
* **Next single defect.** Implement and validate the state-gated CALL(0)
  release so the `0xca` FBO rasterises a non-black world frame and the
  present composites; acceptance is a non-black sdl_cap swap or A080 game
  area, then a 20-40 s capture. Do not reopen the colour target/release
  word/`0xd48`/pack ordering/zero filters/carrier fix; do not use the
  synthetic DRAW_IAB; do not upload a synthetic/black proof.

## 57. 2026-12-01 (r141): THE STATE-GATED CALL(0) RELEASE (MODE 4) RUNS THE BODY TO THE PARK STUB WITH ZERO GUEST FAULTS; THE SCENE-FBO RANGE CHANGES; THE PRESENT IS STILL BLACK. NO VIDEO.

One guest cycle tested the opt-in `call_sel=4` gate added on top of the r140b
publish gate. The body ran safely and the client fence was released; the
`park_pc=931` end-noop still truncates the world draw. No video, no upload, no
merge; host clean, no reboot.

* **Mode 4 (default stays 3).** Commit `6e6f4e79`. CALL(0) is released only
  when the launch emitted DS/CB state (`mme_cb_state_ok`), emitted the VS/attr
  prelude (`attr_pre_n > 0`), holds a resident packed program
  (`gsp_phys_gr_mme_gen_resident(pl_gen)`) and the client capture covers
  SA[0]. Missing any input keeps the hold and logs
  `MME-CALL-SEL-HELD ... reason=mode4-state-gate state/cb/vs/cov`.
* **r141 receipts (module `65c24703…`, source `6e6f4e79`).** 16
  `MME-CALL-SEL-EXEC slot=0 ... src=client-capture draw=1` receipts on
  push=0x422ad88. The macro ran to the `park_pc=931` end-noop
  (`mme_pc=2793 mac=0x2a`); two in-game windows retired
  (`GUEST GR LAUNCH OK ok=6/7`, client fence `ch_rel=0xc0ffee02`); one later
  window timed out at the stubbed instruction and the FE context was
  re-established without the `0xbadf1201` poison. `GUEST-WIT retire` logged
  the first changed pages in the scene-FBO VA range
  (`0x121703000/0x121704000/0x121705000`). Guest serial: zero MCE / Bad page /
  Bad rss-counter / Oops / segfault / BUG.
* **Present.** A080 763 frames, 9 hashes (X-weave variation only, no game
  area); sdl_cap 3 swaps, cap.mp4 48 bytes. No non-black game frame.
* **Next single defect.** The `park_pc=931` body: execute the parked
  instruction against its complete DS/CB/VS state instead of the end-noop stub
  (see the FECS wall and `sema_gl_cb_*` / `d19/d25..d2a` work), so the world
  draw rasterises; then the present/composite. Keep mode 4 opt-in until this
  passes. Do not reopen the colour target/release word/`0xd48`/pack
  ordering/zero filters/carrier fix; do not use the synthetic DRAW_IAB; do not
  upload a synthetic/black proof.

## 58. 2026-12-01 (r142): THE STATE-COMPLETE PARK BODY IS INSTALLED (mode 1), THE FIRST IN-GAME WINDOWS RETIRE, BUT THE TRACKED 0xca FBO STORES NOTHING AND THE LANE WEDGES IN THE r140 PENDING-ENTRY/PB-FETCH CLASS; THE GUEST NVIDIA DRIVER THEN TAKES A WILD-WRITE GPF. NO VIDEO.

One guest cycle attacked the §57 next defect: replace the `park_pc=931`
end-noop with a body that writes the slot-58 `0x238c`
LOAD_CONSTANT_BUFFER_OFFSET value from the seeded DS/CB state instead of the
undefined LOAD0 macro-data port. The body was installed and the first
in-game windows retired, but the lane died one entry later before any scene
store, and the guest driver took the known wild-write GPF at cleanup. No
video, no upload, no merge; host clean, no reboot.

* **The new body (opt-in, default off).** `sema_gl_mme_park_body` extends
  the existing `sema_gl_mme_park_pc` patch:
  `0` = r126/r140b end-noop stub (default), `1` = one instruction that
  emits `0x238c <- sema_gl_mme_cb_off` from a constant ALU result, `2` =
  three instructions (load R0 with the offset, then the driver's own
  slot-58 instruction with R0 as its data source). Both forms end with
  `end_next` + the required delay NOP.  The emitted method is exactly the
  one slot 58 owns; this is not a synthetic draw.
* **Live receipts (module `9f030f22…`, source `campaign/r76@37cd8910` +
  this change; params = r126 recipe with `sema_gl_mme_call_sel=4`,
  `sema_gl_mme_park_body=1`, `sema_gl_mme_draw_iab=0`,
  `sema_gl_mme_draw_iab_vb=0`).** `MME-PARK-BODY pc=931 word=2793 mode=1
  off=0x3520 words=6 w0..2=00000000 18c00d48 318c0001 maxa=3198` is in the
  packed image. The in-game push 0x42282f8 retires
  `MME-CALL-SEL-EXEC ... draw=1` with `GUEST GR LAUNCH OK ok=1..3`, and
  `RT-BIND ... t=0x4000000 1280x720 fmt=0xca` binds the tracked scene
  alias. The scene target still stores nothing: `GUEST-WIT ... 0/3829
  changed`.
* **The prior wall moved.** After the third window the publisher hits the
  r140 class: `PUBLISH-DEFER gp=4/5`, one `PUBLISH-PENDING-FORCE` with
  `PB-FETCH-RESET e0=0x101000 words=150`, then the PBDMA fault loop
  (`PB-FAULT-DUMP` repeats; the MME reads `pc=0`/IR zero). Every later
  window is dropped (`MME-PACK-GATE ... partial`) and the macro-57
  fall-through never reaches the patched instruction on a failing window.
  Mode 1 is therefore **unvalidated**, not a fix.
* **Hard negative.** The guest serial is not clean this cycle. At t=266 s
  the guest `nvidia` driver faults in `memset_orig` (`RDI/R12 =
  0xff000000ff000000`) from `os_mem_set`/`_nv012750rm` during
  `nvidia_close` of gzdoom. This is the campaign's known wild-write poison
  pattern; it is a hard negative for the mode-1 recipe even though the
  first windows retired.
* **Present.** A080 695 frames, one 99-pixel change at t=61.9 s (X weave
  otherwise); sdl_cap one swap, `cap.mp4` 48 bytes, no encoded frames. No
  non-black game frame.
* **Next single defect (revised by evidence).** The live pending-entry
  continuation, not the parked instruction: when a partial pack carrier is
  pending at `gp=put-1`, the forced publish plus `PB-FETCH-RESET` starts a
  150-word block whose decoded stream still carries a 193-data-word
  `0x114` upload, and the PBDMA never advances past it. A correct next
  block must either (a) carry the complete `0x114` run on a fresh PB page
  with the GPFIFO get advanced, or (b) defer/rollback without overwriting
  the pending entry. Only after that can the mode-2 / client-DS-CB-VS body
  A/B be judged. Do not use mode 1 as a default; do not reopen the colour
  target/release word/`0xd48`/pack ordering/zero filters/carrier fix; do
  not use the synthetic DRAW_IAB; do not upload a synthetic/black proof.

## 59. 2026-12-01 (r143–r146): THE PENDING-ENTRY OVERWRITE CLASS IS CLOSED; THE REPLAY LANE RETIRES WINDOWS AGAIN WITH A CLEAN GUEST, BUT THE WORLD DRAW STILL STORES ONLY 1–2 SCENE-FBO PAGES. NO VIDEO.

Four guest cycles attacked §58's ranked defect. The pre-copy publish gate
and the PB line-accounting measures close the overwrite/underflow class:
the guest serial is clean on every cycle and 11 in-game windows retired in
the best cycle. The tracked `0xca` scene FBO still stores only 1–2 pages
per window, sdl_cap sees 3 black frames and A080 is a single static hash.
No video; no upload; no merge; host clean; no reboot.

* **Pre-copy gate (`e301bef3`).** The r140 publisher gate ran after the
  GR builder had copied the block into the PB page, so a deferred publish
  overwrote a fetched-but-unconsumed entry (r142's 150→1770-word
  replacement and the 193-data-word `0x114` mis-walk). The bounded wait +
  one park recovery now run before the copy; a pending entry defers with
  the PB page byte-identical and the pack/prelude cursors roll back. A
  walked-but-unretired entry is consumed by advancing the USERD `GP_GET`
  (`PUBLISH-GET-ADVANCE`), never by rewriting the block or the entry.
* **PB line accounting (`37e197ae`).** The PBDMA fetches 64-byte
  (16-dword) lines and charges the whole line against `PB_FETCH_HI`
  LENGTH. r143/r144 measured a 150-word block ending mid-line: the fetch
  pointer stood at word 160 with `pbf_hi=0xffffb000` (−10 dwords) and
  hardware `GP_GET` froze. Every emitted block length is now padded to a
  multiple of 16 words with `END_SEG`; the unused arena words after each
  block are also `END_SEG` so a speculative prefetch cannot latch the
  previous block's `0x114` run; and the PB fetch pointer is re-applied
  once at the engine-fetch edge when it is outside the block or the
  length is negative (safety net; it did not fire because the failing
  entries were never fetched).
* **Live receipts.** r143 `8faf96…`: `PUBLISH-GET-ADVANCE slot=4 gp=4/5`;
  the next 150-word block's prefetch overran to `old=0x101280
  oldhi=ffffb000`; 32 pre-copy deferrals; `GUEST GR LAUNCH OK ok=1..3`.
  r144 `3d80d0…`: a 150-word window retired (`ok=3`), the publisher's
  reset skipped on the pending entry, the next 1805-word block was never
  fetched. r145 `a7f7c1…`: 64/1488/1888-word blocks (all 16-aligned)
  retired `ok=1..6` at ~1.4 s each, then the host USERD / hardware
  `GP_GET` drift wrapped the ring (`gp=6/0`) and deferrals resumed.
  r146 (same module, `sema_gl_mme_park_body=2`): `MME-PARK-BODY pc=931
  mode=2 w0..2=00000000 00000d48 31800000`; **11 in-game windows
  retired** (`ok=1..11`, 758–1090 ms), 32 `MME-CALL-SEL-EXEC draw=1`,
  `RT-BIND ... t=0x4f70000 1280x720 fmt=0xca`; `GUEST-WIT` 1–2 changed
  scene pages per retire; then the same push timed out and the gate
  deferred.
* **Guest/present.** All four cycle serials have 0 general protection /
  Oops / segfault / Bad page / MCE / BUG / panic; the r142
  `0xff000000ff000000` wild-write class did not recur. A080: 763 frames,
  one hash (static X desktop); sdl_cap 3 swaps (`cap.mp4` 4.2 KB), frames
  black except 40–41 pixels. No non-black game frame.
* **Residual blocker (ranked).** (a) The world draw stores 1–2 scene-FBO
  pages, not a frame. The r146 mode-2 draw window carries a `0x3810`
  VERTEX_STREAM payload whose two VA words relocate to `0x8249000 /
  0x4540000` (delta `0x3d09000`), which is far larger than the r1494
  stream-line's 64 KB window; the pair mapping therefore falls back to
  the per-word pass and the post-reloc pair becomes `end=0x56b0000
  base=0x56c000c` (negative length), so the VTG gets no vertices. The
  next measurement is the `0x3810` payload semantics (limit vs end vs
  base) and a safe pair mapping (or clamp) for deltas beyond one shadow
  line; do not reopen the colour target/release word/`0xd48`/pack
  ordering/zero filters/carrier fix without new evidence. (b) Hardware `GP_GET` lags the host USERD
  because windows are retired by host-authored release/REL-AHEAD while
  the PBDMA's own GET stays behind; after ~6–11 entries the ring wraps
  and the pre-copy gate defers. A future lane needs a hardware-visible
  retire (or a bounded ring drain) instead of host-only USERD
  advancement. (c) Only then can the present/composite (A080) be judged.
* **Evidence/commits.** `/tmp/opencode/vdisp/evidence-r143` …
  `evidence-r146` and `open-iov/backups/evidence-20261201-r146/`
  (gzipped host-live, dmesg, serials with 0 faults, A080 manifests,
  cap.mp4, summary). `campaign/r76` = `e301bef3`, `37e197ae` (pushed).
  Master, `b1-sa-stub` and `vid76-bar1` untouched. No merge. Host clean;
  no reboot.

## 60. 2026-12-01 (r147-r149): THE VERTEX_STREAM CLAMP MAPS THE FULL CLIENT VERTEX PREFIX WITH A POSITIVE SIZE; GZDOOM RUNS MAP01 FOR 165 S WITH A CLEAN GUEST, BUT AN HCE FAULT FREEZES GP_GET AND THE PRE-COPY GATE DROPS EVERY LATER WINDOW. NO VIDEO.

The §59 ranked defect (the 61 MB `0x3810` pair falling back to the
per-word pass with `END < BASE`) is fixed and proven live. The wall moved
to the forwarded channel's fault recovery, but the draw's vertex state is
no longer the blocker.

* **The clamp (r147).** `gsp_phys_rmcall_gr_stream_line_locked()` now
  takes a page budget and maps up to `sema_gl_vstream_pages` pages across
  consecutive 64 KB scratch-PT lines, returning the mapped end; a cache
  keyed by (base page, first-page HPA, page count) makes a per-frame bind
  reuse the same never-rewritten lines. The `0x3810` branch calls it when
  the pair's range exceeds the budget and rewrites both payload words from
  the contiguous window. A range that fits the old 16-page window keeps
  the exact client limit. New receipts: `MME-VSTREAM-LINE ... pages=64/15625
  clamp=1 lines=4 dummy=0` and `MME-VSTREAM-MAP ... mapped_end=...
  post_end=... post_base=...`.
* **Live proof (r149, module `7e66df23...`).** Both 61 MB streams map
  64 pages with `dummy=0` and real vertex floats
  (`first8=... 00006523 5641b4bc bf800000`); the post-relocation pairs are
  `end=0x5c50000 base=0x5c1000c` (size `0x3fff4`) and
  `end=0x5ce0000 base=0x5ca0000` (size `0x40000`). 24 `MME-VSTREAM-MAP`
  and 15 `MME-VSTREAM-LINE` receipts. GZDoom reaches `MAP01 -
  Hydroelectric Plant`, runs 165 s, swaps 8 times, and the guest serial
  has 0 general protection / Oops / segfault / Bad page / MCE / BUG /
  panic.
* **The scene FBO is still not stored.** `RT-BIND ... t=0x4810000
  1280x720 fmt=0xca` binds the tracked scene alias and
  `SURFACE alias va=0x120a61000 pages=1800 ... tracked=1` is built, but
  `GUEST-WIT retire` changes only 0-2 pages per in-game window. The
  `MME-CALL0-BODY ... (setup body; draw absent)` receipt still names the
  CALL(0) body as the setup macro.
* **New wall: an HCE fault freezes GP_GET.** At 14:09:44 the forwarded
  channel faults with `fault_et=0x20`, `fault_chid=4`,
  `fault_err="Channel ID 00000004 intr0 00040000"` on `push=0x422c530`
  (21296 B, 32 MME hits; `code_src=win0 off=0x200 code64=81040a02...`).
  The wedge re-arm reports the engine ALIVE, but hardware GP_GET stays 1
  while GP_PUT is 2, so the pre-copy gate cannot prove the pending block
  walked and defers with the PB page byte-identical. The clamped
  `0x3810` builds at 14:10:23 are therefore built and dropped before
  publish; every later window defers (`gp=1/2`).
* **Present.** A080 is the X desktop plus a black GZDoom window (the
  1024x768 crop's non-zero count falls 720718 -> 39936 when the window
  maps); sdl_cap frames decode black except 44-48 pixels. No video, no
  upload.
* **Next single defect.** Recover the GPFIFO after the HCE fault without
  overwriting the pending entry: a fault-gated USERD GET drain (the
  poisoned entry is dead after the wedge re-arm), or a hardware-visible
  retire, so the clamped `0x3810` windows publish. Then require scene-FBO
  page stores and a non-black swap. Do not reopen the colour target /
  release word / `0xd48` / pack ordering / zero filters / carrier fix; do
  not use the synthetic DRAW_IAB; do not upload a synthetic/black proof.
* **Evidence/state.** `/tmp/opencode/vdisp/evidence-r147` …
  `evidence-r149` and `open-iov/backups/evidence-20261201-r149/`
  (gzipped host-live, dmesg, clean serial, params, module sha, A080
  manifest, cap.mp4, gz.log, summary). Host left clean: QEMU by exact
  PID, mdev removed, `vgsp` unloaded, `/dev/shm` empty, GPU 0 MiB,
  nvidia rebound. No merge; no reboot.

## 61. 2026-12-01 (r150): THE FAULT-GATED GPFIFO DRAIN FIRES AND THE LANE RETIRES AGAIN; THE DOMINANT WALL IS THE CHID-1 GR CLASS ERROR (MME DATA EXECUTED AS CLASS METHODS). NO VIDEO.

One host change on top of §60, one guest cycle (module `692a39dc...`,
r149 params + `sema_gl_publish_fault_drain=1`).

* **The drain.** The pre-copy gate records the fault epoch when it
  publishes a GPFIFO entry. If a later GR fault lands on the forwarded
  channel (chid 4) while that entry is still pending, the entry is dead
  after the wedge re-arm; the gate advances USERD GP_GET to GP_PUT (no
  block/entry rewrite) and lets the current build publish at the next
  slot. Live receipt: `PUBLISH-FAULT-DRAIN ladder h=0xbeef0100
  push=0xe5ab028 slot=4 gp=4/6 type=0x20 chid=4 epoch=9->25`.
* **The lane retires again.** 11 `GUEST GR LAUNCH OK`, 24
  `MME-VSTREAM-MAP` (the clamped 64-page streams publish), GZDoom
  `MAP01 - Hydroelectric Plant`, 12 sdl_cap swaps over 177 s, guest
  serial 0 general protection / Oops / segfault / Bad page / MCE / BUG /
  panic.
* **The new dominant fault.** The GR class rejects the block:
  `exceptType=0x45 chid=1 ... Class Error: ChId 0001, Class 0000c597,
  Offset 00000d40, Data 18c00338, ErrorCode 00000004`, then a sweep of
  offsets (`0xfac`, `0x120c`, `0x147c`, `0x1780`, `0x19ec`, `0x1c50`,
  `0x1ebc`, `0x211c`, `0x237c`, `0x2600`, `0x2a00`, `0x2c6c`) with MME
  instruction data words. `exceptType=0x1f` (83) and `0xb` (7) recur.
  This is a method-stream desync: MME data/method words are being
  executed as class methods.
* **Present.** `GUEST-WIT retire` 0-1 pages per window; sdl_cap frames
  black except 44 pixels; A080 crop is the X desktop plus a black game
  window. No video, no upload.
* **Next single defect.** Isolate the first invalid method word on the
  offending push (`WINPROBE`/`BLOCKVAL`/`MME-WINRUN`) and fix the
  emission/resync, not the GPFIFO. Only then can the clamped draw windows
  store the scene FBO and present. Do not reopen the colour target /
  release word / `0xd48` / pack ordering / zero filters / carrier fix; do
  not use the synthetic DRAW_IAB; do not upload a synthetic/black proof.
* **Evidence/state.** `evidence-r150/` and
  `open-iov/backups/evidence-20261201-r150/` (gzipped host-live, dmesg,
  clean serial, params, module sha, A080 manifest, cap.mp4, gz.log,
  summary). Host clean: QEMU by exact PID, mdev removed, `vgsp`
  unloaded, `/dev/shm` empty, GPU 0 MiB (62 C), nvidia rebound. No
  merge; no reboot.

## 62. 2026-12-01 (r151): TURNING THE PUBLISH-PENDING FORCE OFF REMOVES THE CHID-1 CLASS ERRORS BUT EXPOSES A GUEST MCE (HARDWARE MEMORY CORRUPTION); THE WALL IS THE EARLY-RETIRE/PB-OVERWRITE RACE AND THE IRAM-LOAD STALL. NO VIDEO.

One parameter A/B on the r150 module `692a39dc...` (source 5716b83f):
the r150 recipe plus `sema_gl_publish_force_pending=0` (the r150 fault
drain stays enabled). No code change.

* **The class errors are gone.** The r150 chid-1 `0x45`/`0xb` class-error
  sweep does not recur: zero `Class Error` records in the host log.
* **The draw window executes once.** The first in-game window
  (`push=0x42282f8`, 160 words, `CALL slot 0`) retires
  (`GUEST GR LAUNCH OK ok=3`) and `GUEST-WIT retire` changes 3 pages,
  including the tracked scene range `0x121703000`.
* **Then the lane wedges.** A chid-4 PBDMA fault
  (`Channel ID 00000004 intr 08000000`) parks the fetch at word 32 of the
  PB page (`WINPROBE pbfetch=0x101080 grfifo=10100001`). The IRAM gate
  finds one corrupted word at slot 31
  (`got=00140003,1d000638,00040004 want=...71c08300`), rewinds the pack
  (`MME-LOSTPACK begin ... kept-pack-lost`), and the synthetic release
  carrier (`push=0x6d6d6500`) cannot publish: repeated
  `PUBLISH-DEFER` + fault drain on slots 0..4 with no progress.
* **Hard negative: the guest is not clean.** GZDoom is killed at guest
  uptime 247 s by `MCE: ... hardware memory corruption fault at
  5c3da65fef60`, followed by `BUG: Bad rss-counter state`. The same
  recipe is therefore NOT shippable and must not replace the r150
  force-on lane.
* **What the evidence says about the emission.** The r150 emitted blocks
  parse cleanly: every `0x114` run is contiguous (pointers 0,0x40,...,
  0x417; counts 193, the last part 127) with no overrun, verified
  offline from the r150 `BLK`/`MME-PRE` dumps. This is not an emission
  grammar bug. The r151 park at word 32 of a `0x114` run is an
  IRAM-load stall, and the subsequent overwrite/MCE follows the host
  retiring an entry on the PBDMA *prefetch* (`PB_FETCH` at block end)
  while the engine is still parked mid-run.
* **Next (ranked).** (1) Do not retire a draw-bearing entry on
  `PB_FETCH` alone; require an engine-side completion witness (channel
  release/GP_GET advance, decoded END_SEG, or MME idle) before the next
  build copies the page. (2) Gate the `0x114` pack re-emission on MME
  idle and a recovered context; the r151 park is the IRAM-load stall,
  not a GPFIFO overwrite. (3) Keep r150 (force on) as the cleanest live
  lane (no guest MCE; black frames) until (1)/(2) land.
* **Present/evidence.** sdl_cap 2 swaps (`cap.mp4` 48 bytes), frames
  black; A080 is the X desktop. No non-black game frame; nothing
  uploaded. Durable evidence:
  `open-iov/backups/evidence-20261201-r151/` (gzipped host-live/dmesg,
  serial with the MCE, params, module sha, A080 dir, cap.mp4, gz.log,
  summary). Host clean: QEMU by exact PID, mdev removed, `vgsp`
  unloaded, `/dev/shm` empty, GPU 0 MiB (54 C), nvidia rebound. No
  merge; no reboot.

## 63. 2026-12-01 (r152): THE PB COPY NOW REQUIRES AN ENGINE-SIDE COMPLETION WITNESS (MME IDLE); THE GUEST STAYS CLEAN AND THE IRAM REVERIFY IS FOUND BLIND IN THE RECYCLED CONTEXT, BUT THE WORLD DRAW STILL STORES 0-1 PAGES AND PRESENTS NOTHING. NO VIDEO.

The r151 wall was the host retiring a load carrier on the PBDMA
*prefetch* (`PB_FETCH` at the block end) while the MME was still
consuming the block's `0x114` image; the next build copied a new block
over the PB page mid-load, one IRAM word changed (slot 31), the pack was
rewound, and the guest took a hardware-corruption MCE.

* **Host change.** `gsp_phys_gr_publish_precopy_gate_locked()` now reads
  `MME_STATUS_MACRO.RUNNING` (0x4044b4 bit 20, the same plain read the
  IRAM gate uses) and refuses to let a build rewrite the ladder PB page
  while the macro engine is busy: bounded wait
  (`sema_gl_publish_mme_wait_ms`, default 1200), then a deferral with the
  page untouched and the pack/prelude cursors rolled back. GET-ADVANCE
  and the two prefetch-based retire paths (WALKED-REL,
  REL-AHEAD-RETIRE) also require MME idle. New `sema_gl_publish_mme_gate`
  (default 1).
* **r152b (reverify=1, force=1).** 9 `GUEST GR LAUNCH OK`, 9 client draw
  windows, 983 `GUEST-WIT retire` receipts, one pre-recycle draw changing
  1 page and releasing real client values (`ch_rel=0x0e/0x1a`); guest
  serial **0** MCE / Oops / GPF / segfault / Bad page / BUG / Bad
  rss-counter. `PUBLISH-MME-BUSY`/`-IDLE` never fired (the engine was idle
  at every gated copy). After the 14:58:16 client capture-generation
  change, every idle build's reverify read 54/54 zero entries
  (base=instruction) and the draw windows stopped retiring: 24
  `MME-IRAM-GATE FAIL`, 30 `MME-REVERIFY FAIL`, 31 `MME-LOSTPACK end`.
* **r152c A/B (reverify=0).** The readback has never passed a gate in this
  recycled context. With reverify off: 19 `GUEST GR LAUNCH OK`, 32 client
  draw windows, 0 IRAM-gate failures, 17 chid-4 PBENTRY faults with 16
  `PUBLISH-PENDING-FORCE` + 14 `PUBLISH-FAULT-DRAIN`, 0 Class Error, 0
  guest corruption. Still no frame: 8 sdl_cap frames all black, the A080
  display unchanged during the game, and `GUEST-WIT` 0-1 page per window
  (one 3-page clear).
* **Reading.** The copy/retire safety change is live and the guest stayed
  clean; the pack-readback gate, not the copy path, stalls window
  throughput after a client capture-generation change. Turning it off is
  diagnostic only until the store/present path is fixed. The next single
  defect remains the bound `0xca` scene-FBO store and the FBO->screen
  present: 32 retiring draw windows still change at most a page and the
  display never moves.
* **Evidence.** `/tmp/opencode/vdisp/evidence-r152b/`,
  `evidence-r152c/`, durable
  `open-iov/backups/evidence-20261201-r152b/` and `-r152c/` (gzipped
  host-live/dmesg, clean serial, params, module sha, A080 dir, cap.mp4,
  gz.log, summary). Module `f54cca51...`. No video; no upload; no merge;
  no reboot.

## 64. 2026-12-01 (r153): THE HOST-AUTHORED SCENE-FBO CLEAR LANDS — THE ENGINE STORE PATH INTO THE TRACKED 0xca FBO IS PROVEN; THE WORLD DRAW STILL STORES 0-1 PAGES AND THE PRESENT STAYS BLACK. NO VIDEO.

The r152 next-defect plan asked one question: can the engine store the
bound `0xca` scene FBO at all? The r153 control answers it.

* **Host change.** `sema_gl_clear_probe` is now a mode: `0` off, `1` the
  configured `sema_gl_rt0_target` (the r125/r126 display control), `2`
  the window's own tracked fmt=0xca scene FBO. Mode 2 decodes the
  client's normal split colour-target form (`0x800` cnt=2 + `0x808`
  cnt=4..6) with the same reader the alias scan and RT audit use,
  matches the tracked surface by the emitted alias/VA and recorded
  geometry, and inserts the host-authored magenta clear
  (`0xd80..0xd8c` + `0x19d0 <- 0x3c`) after the whole bind group. A scene
  bind that follows the window's early setup-macro calls is accepted;
  the display mode keeps the strict before-first-CALL rule.
* **r153e (mode 2, reverify off).** Three `CLEAR-PROBE mode=2` receipts
  on `bind=0x4810000 va=0x120a61000 1280x720 fmt=0xca`
  (push=0x42282f8), then the 216x162 shadow FBOs. The clear lands:
  `GUEST-WIT retire changed va=0x120a61000.. post=0x3c003c0000003c00`
  (magenta RGBA16F 1,0,1,1). The 4096-page witness set is shared with
  the 2025-page display, so the 47-page report is a lower bound, not the
  clear footprint. The world draw still retires with `GUEST-WIT
  0/2084`/`1/2077` even when the window binds the scene FBO
  (`RT-BIND idx=84/81/114 m=0x800 t=0x4810000 1280x720 fmt=0xca`). The
  guest reached MAP01; boot serial clean. Present: sdl_cap 8 frames all
  black, A080 mostly static.
* **r153v1 (same boot, `sema_gl_viewport=1`, `sema_gl_viewport_ctl=0xf`,
  clear probe off).** The full-RT `VIEWPORT emitted 1920x1080` and the
  `VIEWPORT-CTL ctl=0xf` fire on every game window, but the draw still
  stores 0 pages and the game swaps 4 times in 180 s; cap.mp4 all black.
  The viewport is not the wall.
* **Reading.** The scene-FBO alias/page-table/store path is valid; the
  world-draw state/raster path is the defect, and the present is
  downstream of the same draw machinery. Next: the world draw's
  vertex/primitive state (direct `BEGIN 0x1618 / SET_VERTEX_ARRAY_START
  0xd74 / DRAW_VERTEX_ARRAY 0xd78 / END 0x1614` windows and the CALL(0)
  macro path), starting from the VS fetch/stride/start
  (`MME-VSTREAM` base/end vs the bound `0x1c00` run) and the 4-vertex
  quad's input positions. Do not reopen the colour target/release
  word/`0xd48`/pack ordering/zero filters/carrier fix; do not use the
  synthetic DRAW_IAB.
* **Evidence.** `/tmp/opencode/vdisp/evidence-r153/` and
  `open-iov/backups/evidence-20261201-r153/` (host logs, clear/witness
  receipts, params, module sha, A080 manifest, cap.mp4, gz.log,
  summary). Module `f39b845a...`. No video; no upload; no merge; no
  reboot.

## 65. 2026-12-01 (r154–r157): THE WORLD DRAW IS AN INDEXED 12-INDEX DRAW FROM ONE VIDMEM PAGE; VTX-FETCH/COVER DIAGNOSTICS LAND; THE STICKY ATTR-BANK RE-ASSERT IS A WILD-WRITE NEGATIVE; THE IDX-VID FIX IS IMPLEMENTED BUT UNEXERCISED. NO VIDEO.

The r153 next-defect plan asked for the world draw's vertex/primitive
state. Four guest cycles named the draw precisely and produced one
unsafe fix candidate and one plausible, still-untested fix.

* **The world draw's identity.** The 432-word window `push=0xe5b0d44`
  decodes as `BEGIN 4` (TRIANGLES) -> `SET_INDEX_BUFFER 0x17c8`
  (vidmem) -> `0x17d8=2` (32-bit indices) -> `0x17dc [first=0,
  count=12]` -> END, with `SET_VERTEX_ATTRIBUTE_A(0..2)` =
  0x38400000/0x38800001/0x11400002 and three vidmem streams from the
  single page `0x4003000..` (`MME-VSTREAM-LINE vid=1
  fb0=0x11b0000`). The 113-word windows are display/clear draws
  (A0/A1 only). The split E/F form (0x17d8 one word + 0x17dc pair) is
  the form the old draw-args decoder missed.
* **New host-only diagnostics (default-off unless noted).** VTX-FETCH
  and GL-COVER now decode the direct non-indexed form (BEGIN op-1
  topology + 0xd74 [first,count]) and the split indexed form, prefer
  the position attribute's own 0x3810 stream base, and log the raw
  fetched words (always-on, read-only, bounded). `sema_gl_draw_state`
  reads the C597 shadow DRAW-STATE after verbatim replays;
  `sema_gl_attr_dump` dumps the patched attr prelude.
  `sema_gl_attr_bank` re-asserts the client SET_VERTEX_ATTRIBUTE_A
  bank (0 off, 1 sticky, 2 minimal A0).
* **Live data (r154a).** `VTX-FETCH base=0x454000c stride=32 first=5492
  w=3f400000 3f000000 ...` (0.75/0.5...), `GL-COVER` with the fixed-CB
  identity matrix clips 2/4 vertices. The patched `ATTR-PRELUDE-WORDS`
  dump proves the prelude carries no 0x1160 run, so the big windows'
  attribute state depends on class stickiness.
* **The attr-bank re-assert is unsafe (r155a).** A0=0x38400000,
  A1=0x38800001, A2=0x3a400042 captured and emitted once; the launch
  timed out and the guest hit `MCE: Killing gzdoom ... hardware memory
  corruption fault`, `Bad page cache`, `Bad rss-counter`. Mode 1 is a
  hard negative; the default stays 0. A0-only (mode 2) is untested.
* **IDX-VID (r156a, untested live).** A 0x17c8 index pair whose page
  the guest VAS names in vidmem is now mapped through the FBMEM vid
  PTE path (`gsp_phys_rmcall_gr_3d_reloc_vid` -> the same stream-line
  mapper as 0x3810, `PAIR-VID` receipt), never through the generic
  guest-VAS shadow that answers zero for a vidmem page. It is gated by
  the existing `sema_gl_idx_reloc` (default 0). No `PAIR-VID` fired in
  r156a because the world window never replayed.
* **The lane still fails first.** r156a/r157a reached MAP01 but every
  world window timed out (`ch_rel=0x2e` never written), including the
  r157a `idx_reloc=0` A/B; no `GUEST-WIT retire` fired for a world
  window. sdl_cap frames are RGB-zero (alpha 255). No video, no upload.
* **Code state.** Diagnostics + IDX-VID land default-off (except the
  read-only VTX/COVER decode). Final module
  `1be13b5f...`, built for 6.8.0-151, load/unload smoke-tested.
  Tested live modules: r154a `91dac649...`, r155a `5f57f852...`, r156a
  `4e63c56e...`. Evidence `/tmp/opencode/vdisp/evidence-r154a..r157a`
  and `open-iov/backups/evidence-20261201-r154-r157/`. No merge; no
  reboot; host clean.
* **Next single defect.** Make the world window execute (the
  release-write path for `ch_rel=0x2e` after the scene bind), then
  exercise IDX-VID and require a scene-FBO store; only then judge the
  A0-only attribute state. Do not retry the A1/A2 bank; do not reopen
  the colour target / release word / `0xd48` / pack ordering / zero
  filters / carrier fix; do not use the synthetic DRAW_IAB; do not
  upload a synthetic/black proof.

## 66. 2026-12-01 (r158–r160): DEFERRED-WINDOW RELEASE RETIREMENT AND GOLDEN-PACK REGENERATION RESTORE WINDOW THROUGHPUT; THE A0-ONLY ATTRIBUTE BANK IS SAFE BUT STILL NO FRAME; THE EARLY RETIRE WITHOUT AN ENGINE-FETCH WITNESS IS A CORRUPTION NEGATIVE.

Three host changes and four live launches (r158a, r159a, r160a with
four extra relaunches; r160b the A0-only A/B in the same boot).

* **Deferred-window release (r158).** A replayed window captured on an
  older channel incarnation carries a release payload the client has
  already moved past. The bind-time ahead path now keeps watching the
  CLIENT word (never zeroing it), adopts the client's current value as
  the completion payload, and retires the launch once the engine fetched
  its entry. A resolved client word that advances past the captured
  payload after the launch retires the launch after 100 ms when the entry
  was fetched and the macro engine is idle. Receipts: `GR-REL-AHEAD`,
  `GR-REL-ADV-RETIRE`, `GR-REL-AHEAD-RETIRE`.
* **Golden-pack regeneration (r158).** The split packed MME cursor can
  already sit at the end of the deterministic golden image when a new
  client capture generation arrives. The old branch emitted nothing and
  left `pack_done_gen` pinned to the previous generation, so every CALL
  in every later window stayed held for the rest of the boot. With the
  forced golden overlay and the existing gen-resident acceptance, the
  completion and prelude latch now move to the new generation
  (`MME-PACK-REGEN`). Live: without it (r158a) every post-gen-8 world
  chunk was windowless and GZDoom swapped 6 times in 240 s; with it
  (r159a) 38 launches retired, 11 swaps were captured, and 18 world
  blocks carried the real direct draw (`WORLD-BLOCK ... begin=18`).
* **The early retire without an engine-fetch witness is unsafe.** r160a
  relaxed the release-match break to retire a bind-time-ahead window
  after 50 ms even when USERD GP_GET never advanced. The lane reached 38
  successful launches and 11 swaps, but the guest later logged `BUG: Bad
  rss-counter state` (the wild-write class). The relaxation is reverted;
  the shipped tree requires an engine-fetch witness for every early
  retire. The safe module is `f1573b87…` (r159a, clean guest serial).
* **A0-only attribute bank (r160b, same boot).** `sema_gl_attr_bank=2`
  emitted the minimal A0 position bank on every draw window (28
  `ATTR-BANK emitted mode=2` receipts) with no MCE/Oops, but still no
  world store; one captured frame had 104 non-black HUD pixels. Do not
  retry the sticky A1/A2 bank (r155a hard negative).
* **Where it stands.** World windows now retire and the emitted block can
  carry the client's BEGIN run, yet every `GUEST-WIT retire` remains
  0/20xx and the C597 DRAW-STATE census reads RT0/VS0/VP0/DRAW/VA=0.
  IDX-VID still has no `PAIR-VID` receipt because these boots' world draw
  is the direct form, not the 0x17c8 indexed form.
* **Evidence.** `/tmp/opencode/vdisp/evidence-r158a..r160b` and durable
  `open-iov/backups/evidence-20261201-r158-r160/` (gzipped host live
  logs, params, module shas, cap.mp4, guest logs, serials). No video; no
  upload; no merge; host left clean; no reboot.

## 67. 2026-12-02 (r162): THE WORLD-BLOCK METHODS DO LAND — THE DRAW-STATE CENSUS WAS BLIND BECAUSE THE WINDOW SETS SHADOW MODE PASSTHROUGH; RETIRE-EDGE SAMPLING AND A CENSUS-ONLY TRACK MODE LAND.

The r161 next-defect question was whether the emitted world window's
methods reach the C597 class or whether the DRAW-STATE shadow read is
blind. The host-only r162 discriminator answers it: the methods land; the
census was not tracking them.

* **The block.** The r161a world block (`push=0x422c530`, 567 words) sets
  `SET_MME_SHADOW_RAM_CONTROL (0x124) = 2` (PASSTHROUGH) at words 9/47.
  The C597 method-shadow RAM only records methods in TRACK /
  TRACK_WITH_FILTER mode, so a verbatim replay leaves the shadow stale.
  The post-retire census then reads the previous context's values (the
  observed `RT0=0/0/0x400/0x300/0xcf`, 1024x768) — not evidence that the
  window's methods failed.
* **Host-only proof (raw lane, final module `f2893268…`).** Replaying
  block #5 words 0..140 verbatim reproduces the stale values. Replaying
  the same prefix with only the two 0x124 data words patched to 1
  (`TRACK_WITH_FILTER`) reads back the block's own state exactly:
  `DRAW-STATE when=raw-retire … RT0=00000000/04000000/00000780/00000438/000000e6`
  and the same for RT1 (1920x1080, fmt 0xe6). The RT0/RT1 binds land.
* **Resident context.** The census now logs
  `NV_PGRAPH_PRI_FECS_CURRENT_CTX/NEW_CTX` (0x409b00/04) and the ladder
  engine-context PA. On the host-only lane the retire-edge sample reads
  `cur=b0135c07 new=b0135c07 ladder_ctx=0x22f3000` and the replay's
  writes are visible through the shadow port. In the guest case the
  post-OK sample can run after the GSP-RM switches the FE back to the
  guest's own channel, so the retire edge is the authoritative sample.
* **Fix (diagnostic-only).** `kernel/gsp_phys_booter.c`:
  `gsp_phys_draw_state_log_at(..., when)` logs the live context and is
  called at the forwarded-launch poll break and at the raw-lane sem
  retire as well as post-OK; when `sema_gl_draw_state=1` the replay uses
  TRACK_WITH_FILTER and the final window filter drops the window's own
  0x114..0x124 runs, so the shadow captures the state the class consumes.
  The census budget is 24 lines/boot.
* **Rasterized primitive — not reached.** The raw lane has no MME golden
  pack/SA table: a raw `CALL_MME_MACRO(34)` (0x3910, args
  4/8/3/6/9/12/15/18/21/24) stalls the FE, so the world draw's
  MME-emitted BEGIN/SVS/DRAW/END cannot be exercised there. A direct
  minimal draw needs the client VS constant bank (the embedded
  `svc_gl_vs_img` reads c[0]) and an engine-visible shader/vertex page;
  authoring those host-only is the next experiment. The synthetic
  DRAW_IAB is not used.
* **Evidence.** `/tmp/opencode/vdisp/r162/` (`NOTES.md`, raw word lists,
  `evidence-r162b-dmesg.txt`, params, module sha). Module
  `f289326807a6311e8aa294ec4447c8eeff257a5c0de6a30ab97b1fa202cd6b86`
  for 6.8.0-151. No QEMU/mdev; vgsp unloaded; GPU 0 MiB; no reboot.
* **Next.** One guest cycle with the new module to read the world
  window's retire-edge `DRAW-STATE` (expected RT0/RT1 1920x1080 0xe6 and
  any VS/VP/DRAW/VA the window carries), then the host-owned minimal
  C597 draw above.

## 68. 2026-12-02 (r163): A GATED RT-WIT AND AN MME MACRO WITNESS; GLBURN'S SWAPS DO NOT REACH THE SCREEN TARGET; THE IN-GAME WORLD WINDOW IS A DIRECT BEGIN/DRAW WINDOW WHOSE PUSH STALLS AFTER MAP01. NO VIDEO.

The r162 next question was whether a world launch changes the bound RT0
target, and whether the client's MME macro calls run with the client's
own instruction image. r163 answers the first with a targeted witness
and finds counter-evidence for the second.

* **RT-WIT gate.** The r162c fingerprint budget was spent on pre-game
  X/DDX launches (they bind the same A080 screen alias), so the world
  windows were never watched once the game started. The capture now
  runs only for draw-bearing windows: a window carrying a BEGIN/vertex/
  index method (`0x1618`, `0xd74`, `0xd78`, `0x17c8`, `0x17dc`) or a
  `CALL_MME_MACRO(48)` ONEINC run (method `0x3980`) whose
  `CALL_MME_DATA(48)` word names one of the client's draw macro byte
  offsets (`0xdc0/0xdc4/0xdc8/0x156c/0x15bc/0x187c`). The X/DDX setup
  carries only `0x130c`, so the predicate separates the lanes exactly.
  The witness logs the pre/post BAR1 fingerprint of the RT0 target
  (`0x4000000` alias of the `0x121000000` screen surface, 1920x1080,
  fmt `0xe6`, BAR1 `0x200000`, 8,294,400 B) and, at retire, the MME
  MACRO_STATUS (PC/MACRO/RUNNING), ESR and INFO, plus the live
  `sema_gl_mme_xlat` state.
* **glburn present probe.** A guest GLX clear spinner (`glburn`) got a
  direct NVIDIA context (`GL_RENDERER NVIDIA GeForce RTX 2080
  SUPER/PCIe/SSE2`) and spun for 18 s. Four host samples of the X
  screen target 12 s apart were byte-identical: the swap path does not
  reach the sampled screen alias. Present is broken independently of
  the world draw.
* **World-run result.** GZDoom reached MAP01 with GL 4.6 on 570.144,
  but swapped only 4 times in 200 s and every captured frame is black
  (4 frames, 0 non-black pixels). The in-game lane produced 33 GR
  retires and 22 timeouts; after MAP01 the world push `0x4231874`
  timed out 15 times (GP_GET frozen / pending entry, PB-FAULT-DUMP
  mid-block at the first draw run).
* **RT0 target delta.** Eight gated fingerprints, all on the same
  target. The five pre-game macro-bearing windows (`world=0xdc0`) gave
  two small changes (-36 and -2 nonzero bytes) and three zero deltas.
  The three in-game BEGIN windows (`world=0`) gave zero and, on one
  timeout, -334 nonzero bytes. Every nonzero delta is a *decrease* in
  nonzero bytes (zero stores); no launch produced non-zero rasterized
  pixels in the RT0 target.
* **MME macro verdict.** The `MME-CALL-RESOLVE/EXEC-CALL` machinery
  only covers slots 0/34/44/57/58 (plus the translated
  `0x3800/0x3910/0x39c8/0x39d0/0x3810` forms); it never resolves the
  world block's `0x3980` `CALL_MME_MACRO(48)` runs. Those runs do reach
  the final emitted block, but MME MACRO_STATUS is constant
  (`macst=0x0002a2fa`, pc=762, mac=0x2a, run=0) before and after every
  world window and ESR stays idle (`0x80000000`): there is no positive
  evidence that the client draw macros execute. The client's own IR
  image was captured (`MME-PRE-DUMP words=3572 ir_end=0x42a covered=55
  code_words=3265`, gen 4), but from gen 7 every pack regen reports
  `(golden image already resident)` / `golden=1`, i.e. the resident
  image behind those generations is the golden overlay, not the
  client's capture.
* **xlat A/B.** `sema_gl_mme_xlat=1 -> 0 -> 1` was toggled during the
  run. The two `world=0xdc0`/BEGIN reports in the off phase were zero
  deltas, and the translation routine has no `0x3980/0x3984` case at
  all, so xlat cannot be the lever for the client draw-macro path.
* **Diagnostic left for the next run.** `MME-CLIENT-IMG` dumps, on a
  draw-bearing pack regen, the packed IR words at the client draw
  offset, the client SA[48]/SA[49], the words at SA[48], and whether
  SA[48] is client-covered.
* **Evidence.** `/tmp/opencode/vdisp/evidence-r163a/` (glburn BAR1
  samples, gz log) and `evidence-r163b/` (host live/dmesg, cap.mp4,
  gz.log) plus `/tmp/opencode/vdisp/r163/NOTES-C.md`. Live-tested
  module `69c0939d...`; final tree module `1a24f5d5...` (diagnostic
  addition, build only), both for 6.8.0-151. No QEMU/mdev; vgsp
  unloaded; GPU 0 MiB; no reboot.
* **Next.** One guest cycle with `sema_gl_mme_golden_force=0` and
  `sema_gl_mme_sa_golden_fill=0` (client image/SA only) plus
  `sema_gl_block_dump=32`: gate on `MME-CLIENT-IMG` showing the client
  words at the draw offsets and covered48=1, MACRO_STATUS naming slots
  48/49 after a world macro window, a nonzero RT-WIT world delta, and
  non-black sdl_cap. If the client image is resident but the draw still
  stores nothing, diff the in-game emitted BEGIN/DRAW/END state against
  the client census.

## 69. 2026-12-02 (r164): THE CALL(48) RUNS ARE SET_PER_PASS STATE, NOT DRAWS; THE CLIENT MME IMAGE IS NOW KEPT RESIDENT ACROSS CAPTURE GENERATIONS; GLBURN'S CLEAR STILL DOES NOT REACH A READABLE BACK BUFFER. NO VIDEO.

The r163 next question was whether the world block's `CALL_MME_MACRO(48)`
runs execute against the client MME image. r164 answers both the macro
question and corrects the premise.

* **Correction: slot 48 is SET_PER_PASS, not a draw.** The macro at
  SA[48] (`entry=0x337`, client-covered, body byte-identical to the
  golden library slot 48) takes `[pass][real method][value]` and emits
  the real class method only when the ZPREPASS_ENABLE scratch equals the
  pass. The six "offsets" in the world block are class methods:
  `0xdc0` SET_POLY_OFFSET_POINT, `0xdc4` SET_POLY_OFFSET_LINE, `0xdc8`
  SET_POLY_OFFSET_FILL, `0x156c` SET_SLOPE_SCALE_DEPTH_BIAS, `0x15bc`
  SET_DEPTH_BIAS, `0x187c` SET_DEPTH_BIAS_CLAMP. They are conditional
  state emissions for pass 0 (zprepass disabled); the driver's own
  captured command lists only carry pass 0. Slot 49 is the
  SCISSOR_DRAW_TEXTURE_N_V body; the block does not call it. The world
  block carries no BEGIN/DRAW at all. `MME-WORLD-IMG` receipts show
  `sa48=0x337 cov48=1 img48=00000003,1d000000,31c10300` (the
  SET_PER_PASS prologue) and `sa49=0x33e cov49=1` on the world windows.
* **Fix: client-image residency across capture generations.** The pack
  cursor/completion were only generation-independent under the forced
  golden overlay; with `sema_gl_mme_golden_force=0` every append-only
  capture bump rewound and re-emitted the pack (r164a: 34 prelude parts,
  31 completions, 0 MME-PACK-REARM, 0 final CALL execution, in-game
  windows `PUBLISH-ROLLBACK`). `sema_gl_mme_pack_regen_client` (default
  1) freezes the capture-prefix hash and the client SA table at pack
  completion; a later generation with the same prefix and SA table is
  accepted as the same resident client image, the rewind is skipped and
  the existing PACK-REGEN branch publishes the latch/completion.
  `gsp_phys_gr_mme_gen_resident()` and the MME-PACK-REARM gate accept
  that generation. r164b receipts: 16 `MME-PACK-REGEN ... (client image
  already resident)`, 8 `MME-PACK-REARM`, 32 `MME-CALL-SEL-EXEC`, no
  `MME-CALL-UNMAPPED`.
* **Pass-0 SET_PER_PASS host expansion.** `sema_gl_mme_xlat_perpass`
  (default 1) re-expresses an op-5 `0x3980` run's pass-0 payload as the
  real class method write in the xlat pass; other passes and implausible
  methods stay verbatim.
* **glburn sdl_cap verdict (cycles 1 and 2).** glburn obtained the
  NVIDIA GLX context and swapped 2 times in 15 s (cycle 1) and 5 times
  in 30 s after a 25 s warm-up (cycle 2). The captured `glReadPixels`
  GL_BACK frames are all-zero (cycle 2's best frame is a single R=3
  pixel). The host side shows the clear's large push is `flush skip ...
  prog=0x0 param=0x0 ... (no operands, no hold)`: the client clear window
  is not admitted by the draw scanner. Even a plain client clear does
  not reach a readable back buffer in this lane; this is a replay
  admission gap for the clear form, independent of the world draw.
* **GZDoom result (r164b).** MAP01 was reached with GL 4.6 / 570.144,
  but the guest swapped 3 times in 260 s and every captured frame is
  black. The MME calls now execute against the client image, yet the
  in-game direct windows are mostly dropped (`PUBLISH-ROLLBACK`) and
  the lane records 111 `PB-FAULT-DUMP` entries with 5 GR retires and 2
  timeouts. RT-WIT sees the world state windows (`world=0xdc0`, RT0
  `0x4000000` 1920x1080 fmt `0xe6`) with `changed=0`; the only retire
  report is also `changed=0`. No world launch stores pixels into RT0.
* **State.** Live-tested modules: cycle 1 `3854fce0...` (client A/B
  without the residency fix, params `params-r164a-insmod.txt`), cycle 2
  `ae3f3c881d6f6b0f50e82e43215cfede478c4e5aa71df8be3c2f33c0694c59ae`
  (fix, params `params-r164b-insmod.txt`), both for 6.8.0-151. Commit
  `bd121359` (campaign/r76, pushed `vgpu`). Evidence
  `/tmp/opencode/vdisp/evidence-r164a/` and `evidence-r164b/` plus
  `/tmp/opencode/vdisp/r164/NOTES-D.md`. Host clean after both cycles:
  QEMU stopped by exact PID, mdev removed, `vgsp` unloaded, `/dev/shm`
  empty, GPU 0 MiB. No reboot.
* **Next single experiment.** Name and admit the client clear form (the
  `flush skip ... no operands` window from the GL context bring-up) and
  the in-game direct window's PBDMA fault class: dump the clear push's
  method stream and either decode its clear method or synthesize the
  equivalent store into the GLX back buffer; then re-run glburn under
  sdl_cap as the gate before any world-draw work. Do not re-open the
  slot-48/49 macro question: it is state, and the client image is now
  proven resident and covered.

## 70. 2026-12-02 (r166): A SENTINEL ANY-CHANGE WITNESS REPLACES THE NONZERO-COUNT BLIND SPOT; THE GLBURN CLEAR IS NAMED (ZERO-HEAD RELEASE PUSH) AND ADMITTED; THE CLIENT STORES INTO RT0 ARE PROVEN BUT THE SCENE FBO RECEIVES NOTHING AND THE IN-GAME LANE IS PB-FETCH-FAULT DOMINATED. NO VIDEO.

The r165 next question was whether the "no world pixels" verdicts were real or
a witness artifact: the client world block clears RT0 TO BLACK, so a
nonzero-byte witness (and a full-content hash over an already-black target)
reports `changed=0` for a legitimate store. r166 fixes the measurement first.

* **Sentinel witness (`sema_gl_rt_sentinel`, default 0).** Before a
  draw/clear-bearing launch the host fills the bound RT0 display alias (BAR1
  `0x200000`) and the tracked `0xca` scene FBO with a known position-dependent
  non-black pattern; at retire it counts bytes differing from the pattern:
  `delta==0` NO-STORE, `delta>0,nz==0` BLACK-STORE, `delta>0,nz>0` STORE. An
  exported BAR1 shadow write counterpart to the existing read lands the fill.
  The nonzero/hash RT-WIT stays as the secondary signal.
* **The glburn clear is named and admitted.** It is form (b): a zero-head
  1740-B release push (`0x422983c` class, first8=0, have_rel=1) that never
  opened a section. A zero-head census past the zero lead decodes RT0 split
  bind `0x800/0x808` (`0x120a00000` alias `0x4810000`, 80x191 fmt `0xe6`), RT1
  `0x840` (`0x4000000` 1920x1080), `SET_COLOR_CLEAR_VALUE 0xd80` =
  `3f030120,3e4ccccd,3f4ccccd,3f800000` (the client's own clear colour) and
  `CLEAR_SURFACE 0x19d0 <- 0x3c`. `sema_gl_clear_admit2` (default 0) opens a
  section past the zero lead (and extends a prefix clear back to its bind);
  the emitted block carries the full bind+colour+clear sequence verbatim, the
  setup calls are released, and the launch retires OK.
* **Sentinel verdict — the measurement correction.** glburn's admitted clear
  stores NOTHING into its back buffer (`0x120a00000`, delta=0 NO-STORE) nor
  RT1; the alias is owner-proven (miss=0, rejected=0, dummy=0), so this is a
  real engine no-store, not a fill mismatch. In GZDoom the scene FBO
  (`0x120a61000` 1280x720 `0xca`) is NO-STORE, but the in-game direct windows
  (`0xe5ad300/0xe5ad428/0xe5aebe0`) DO store ~1 page into RT0 at offset
  `0x700000` (delta~3838, STORE). Client stores into RT0 are therefore proven;
  the earlier "no world pixels" was partly a witness artifact. No full frame
  lands and the present stays black (4 swaps/260 s, all black).
* **The in-game lane is PB-fetch-fault dominated.** 17 GR retires vs 2162
  `PB-FAULT-DUMP`. The faulting 160-word block at `pb_va=0x101000` carries
  `a0c10045` (op5 INC_ONCE `m=0x114` SET_MME_SHADOW_RAM_CONTROL cnt=193) at
  word 32, overrunning the block and disagreeing with the PBDMA NON_INC header
  shadow; the emitted 132-word window has different content there. The PBDMA
  fetches a PB shadow that does not match the emitted window (the r140
  PB-copy/overwrite class).
* **State.** Commit `bc666231` (campaign/r76, pushed `vgpu`). Live-tested
  module `d7e336fd…` for 6.8.0-151, params = r165b + `sema_gl_rt_sentinel=1` +
  `sema_gl_clear_admit2=1`, `clear_probe=0`. Evidence
  `/tmp/opencode/vdisp/evidence-r166a/`, `evidence-r166b/`, `r166/NOTES-F.md`.
  Two guest cycles; host clean after each (GPU 0 MiB; vgsp unloaded; shm
  empty). No video; no upload; no reboot.
* **Next single experiment.** Make the PBDMA fetch exactly the emitted world
  window: compare the PB shadow page against the emitted block at the fault
  offset and fix the copy/overwrite so the world block retires without
  PB-FAULT; gate on the scene-FBO sentinel flipping NO-STORE -> STORE. Keep
  the sentinel as the store truth; do not reopen the closed items.

## 71. 2026-12-03 (r1770–r1813, `3cc887ac`): THE PIVOT LANDS — THE HOST BAR1 GMMU AND THE VERBATIM EXECUTION PLANE PUT REAL GZDOOM AND DOOM FRAMES ON A 1080p60 VIRTUAL DISPLAY, AND OPENGL + CUDA 12.8 COEXIST IN ONE BOOT. THE VIDEO GATE IS MET.

The 11-29 wall was the GLX X11 window map/present: the client's draw retired but
stored nothing visible, the present stalled in the DDX GPU-channel wait, and
every host capture was black. The 12-02 → 12-03 wave stopped trying to make the
X/DDX path present and instead ran the guest's own GL and CE submissions
verbatim on a host-owned BAR1 GMMU, then captured the guest's virtual-display
surface directly from BAR1. That pivot is the breakthrough.

* **Host demand-paged BAR1 GMMU (`kernel/bar1_mmu.c`, `bar1_mmu=1` default).**
  The host now owns a demand-paged GPU page table over BAR1: a `BAR3`/`PDB3`
  latch, the Turing `VER2` walk, and an `MMU_INVALIDATE` zap translate the guest's
  BAR1 window on demand. The `DUAL_PDE_BIG` shift-8 defect was fixed. This
  removes the black-pixel / Xorg `seq=17` SPH-error class
  (`ESR 0x405840=0xa2040800`): zero SPH errors, zero GPU faults.
* **Verbatim GL/CE execution plane (`kernel/gsp_phys_verbatim.c`,
  `gsp_phys_verbatim_gl=2`, `gsp_phys_verbatim_ce=1`).** The guest's own GL and
  copy submissions are executed verbatim on the physical engines instead of
  being re-synthesized from captured windows. `mode=2` promotes the Xorg
  `0x1000014` draw directly; the CE lane runs the guest's copies. No guest
  driver change.
* **60 FPS zero-copy virtual-display capture.** The module exports
  `/sys/kernel/debug/vgsp/gsp-phys-bar1` for **read-only `mmap()`**
  (`e8a2fa52`, `75503a65`). A host capture tool maps the NVA080 primary surface
  (`off=0x200000`, TU104 512 B GOB block-linear de-tile, `layout=0`, `blk=4`,
  `pitch=7680`, `fmt=0xcf`, `1920x1080`, `raw_size=0x870000`) and feeds an
  Intel VA-API `h264_vaapi` encoder on an isolated core. There is **no
  `glReadPixels`** and no guest readback.
* **Frame-rate recovery (`3cad7fa5`, `9268b57a`).** Idle async-CE lanes were
  scanning 512 MiB of BAR1 every 25 ms inside the verbatim tick while holding
  `verbatim_lock`, quantizing `wait_us` by 12–55 ms; the scan is now skipped
  while sibling lanes are inflight/empty. Unguarded `svc_userd_ddx_reprobe()`
  (a 512 MiB RAM scan) caused 65–247 ms stutters and a 2.38 s mid-video
  `rebuild` freeze; the verbatim-busy hold is widened from 100 ms to 2000 ms.
* **Same-boot OpenGL + CUDA 12.8 coexistence.** Three fixes make a stock CUDA
  client run in the same boot as the X desktop and GZDoom: the UVM SYSMEM
  semaphore pool and CE-pool pushes are isolated from the Xorg GPU-VA overlap
  (`774c7346`, `PAIR_MAX` 65536 via `kvmalloc_array`); CUDA channel-pool USERD
  registration, `svc_gr_ring_autopin` and CE stride are fixed under `bar1_mmu`
  (`37176549`); BINAPI `0x20810109` reports `currentState=5` (licensed) when the
  vGPU display is enabled (`bb700705`), which removes
  `CUDA_ERROR_DEVICE_NOT_LICENSED`; and dirty recycled VRAM `GP_GET` plus
  shifted CE rings after desktop/3D use are handled (`c3a78b82`).

**Measured deliverables (all on `3cc887ac`; the video gate is met).**

* `vdisp13` — XFCE 1920×1080 desktop + windowed 1280×720 GZDoom (Freedoom
  MAP01) on stock guest 570.144: **94.23 fps mean** (3454 swaps), `p50=9 ms`
  (111 fps), `p95=16 ms`, 98.2% of intervals <20 ms. Capture: 1800 frames in
  29.998 s = **60.00 fps**, 0 overruns, `mean_work=2.99 ms`; **0/1800 black
  frames**, 0 tears, 0 freezes; 1736/1800 unique (57.87 unique fps).
* `showcase2` — one boot showing stock driver info, then DOOM 1 E1M1 (Hangar)
  at 75.2 fps active gameplay (2280 frames), then live post-Doom CUDA 12.8
  (`victory_mail` `rc=0`, 61 s, `VADD n=32768 bad=0`, `STATUS OK`). Capture:
  7380 frames in 123.011 s = 59.99 fps, **0/7380 black frames**, 0 tears.
* `coexist5` — CUDA acceptance pass (`GUEST_ACCEPT_RESULT pass assertions=6
  failed=0`), `victory_mail rc=0` 53.085 s with `glburn` 558 frames before it.

**State.** `master` = `3cc887ac` (pushed `vgpu/master`); `kernel/vgsp.ko`
sha256 `d420df3c…`. Two videos and driver src+bin tarballs were uploaded and
round-trip verified. Host clean after every cycle (GPU 0 MiB, `vgsp` unloaded,
no QEMU, `/dev/shm` empty). No reboot. This closes the M-GL2/M-GL3/M-GL4/M-GL6
graphics ladder rungs in the measured configuration; the remaining work is
multi-tenant presents, the every-boot campaign, and hardening — not the
present path.
