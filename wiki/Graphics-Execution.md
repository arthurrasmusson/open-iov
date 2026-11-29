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

Status: 2026-11-29, tree `vgpu/campaign/r76 @ 9e5c101d` (`vgpu/master @
6b62730f`; both carry the 2026-11-25 docs refresh). Tags: `[live]`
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
   without a mapped window pass. A reboot to host 6.8.0-149 (where the
   original vid76 module loads) is requested and awaiting approval.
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
| The second direct-GL window runs against a partial MME pack (`ir_words=1608/2805`, `pack_done_gen=0`); the missing continuation is never emitted, the MME latches `esr=badf1201 pc=513`, and the lane is poisoned; GZDoom stops at `V_Init: allocate screen` and never reaches a swap | `[wall]` |
| Captured virtual-display frames (`sdl_cap` frames > 0, non-black, motion) | `[wall]` |
| X/GLX bring-up lottery: a hung GLX client blocks in `poll()` on an unsignalled dma-fence `sync_file`; a DDX channel-idle timeout leads to `Failed to initialize DMA`/`Failed to allocate push buffer` and Xorg exit; r70 reached a beef launch in 0/5 boots, r71 in 2/7 | `[wall]` |
| Pack-completion and shallow-boot lotteries gate the deterministic release (throughput limiters) | `[wip]` |
| Window/screen present produces non-black window pixels | `[wall]` |
| X screen-init first-generation lottery (`modeNum` parity; only an immediately-post-boot X passes DDX DMA init; dominant throughput limiter) | `[wip]` |
| Non-black **window/screen** pixels from the emulated vGPU's 3D pipeline | `[wall]` |
| Windows/DirectX guests | `[planned]` |

## 8. What is not claimed

* No **window/screen** pixel has been produced by the emulated vGPU's 3D
  pipeline yet; every vGPU screen capture so far is black. What is proven is
  a **guest GL readback**: a stock `glReadPixels` reads a non-black frame
  (`GL_FRAME nonblack=291840 px0=(255,0,0)`, two consecutive boots) produced
  by the physical engine through the emulated vGPU, enforced by the live
  acceptance lane (`EXPECT_GL_PIXELS=closed`). The non-black frames and the
  videos (45.4 s and 50 s) also come from the off-screen pbuffer path
  (pbuffer -> sysmem -> kvmfr ivshmem -> host reader), not from a windowed X
  screen capture.
* **The 2026-11-22 virtual-display work is not yet a captured-frame result.**
  The deterministic mode-parity gate, the VBO gate, r1783's tail trim and
  r1784's context-buffer clamp are green, but the second direct-GL window runs
  against a partial MME pack (1608/2805 IR words), the MME priv-error poisons
  the lane, and GZDoom stops at `V_Init: allocate screen`; no swap is reached
  and the capture sink produced **zero frames** (`mp4=0`) in every cycle.
  [`Virtual-Display.md`](Virtual-Display.md) records the gates, the A/Bs and
  the named next step.
* **No vGPU-rendered GZDoom video exists yet.** The virtual-display gates are
  green up to the partial-MME-pack wall; no swap and no captured frame have
  been reached ([`Virtual-Display.md`](Virtual-Display.md)).
* Display/KMS bring-up (NvKms, `/dev/dri`, X, a real GL context) is not a
  rendered-frame claim. GZDoom reaching `V_Init: allocate screen` proves the
  client's GL init, not the game loop or a presented frame. The late-11-16
  wave went further — a real NVIDIA GL context without Xorg/DDX, the real
  op=4 CALL(0) draw admitted and replayed, `CALL(0)` entering its captured
  macro without trapping, and a clean DS with real stage data — but the
  client's per-draw MME macro body was never captured, the surviving wedge
  is the synthetic golden body, and no surface store or pixel exists yet
  (`wrote=0`, no `px_nonblack`), so the window stays black.
* The real-NVIDIA EGL context is a guest-GL-path result, not a vGPU pixel
  result: it proves the guest's GL stack now submits through the emulated
  device, not that the draw's stores reached a render target.
* The engine-zero-write (NOWRITE) campaign is not a rendering result: it and
  the draw census together proved the submission is macro-driven (no
  method-grammar draw header exists), that RT routing is not the cause, and
  that the store wall is macro/front-end execution; they are measurements of
  the wall, not a 3D-pipeline defect or a pixels claim.
* No frame-rate **claim**: the one measured number is the current X/GLX floor
  (`glxgears` 0.255 FPS, r64-r72), reported as a wall measurement, not as a
  performance result. The scheduled 60 fps target (over 60 s, no forcing) is
  not met.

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
