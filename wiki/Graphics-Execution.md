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

Status: 2026-11-20, tree `master @ 3f34d58a`. Tags: `[live]` observed end to
end; `[wip]` partially built; `[wall]` current blocker; `[target]` defined
success state; `[planned]` designed, not built.

## 1. What "real pixels" means

The acceptance target is strict: a **stock** guest GL or Vulkan application's
draw commands are executed by the physical GPU's fixed-function 3D pipeline
(vertex fetch, primitive assembly, rasterisation, fragment work, ROP), the
render target is readable by the guest, and that image reaches the capture
path through the emulated mdev. The pixels must not come from another GPU, a
software rasteriser, or a host display round-trip.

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
   `GL_VERSION: 4.6.0 NVIDIA 570.144` — no llvmpipe). The real GZDoom draw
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
   surface store or pixel is proven yet (`wrote=0`, no `px_nonblack`). The
   software-GL GZDoom video (four files, 22 s flight + 18 s orbit,
   640x480/1280x960, 30 fps, byte-verified) remains the guaranteed-quality
   deliverable and is not a vGPU rendering claim; the pack-completion and
   X-start lotteries still gate run rate.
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
   pin/copy race). The **current wall is the X/GLX frame rate**: `glxgears`
   measures 0.255 FPS (r64-r72). r72b corrected the earlier diagnosis: the
   PBDMA fetches the direct-GL client-ring launch (`h=0xbeef0100`,
   `push=0x400108c`, 59580 B) in ~1 ms and the engine writes the channel
   release; the floor was host-side — a 2.8 s forensic MME spin enabled by
   the debug params used in the ad-hoc recipes, plus a ~2.45 s no-write
   retirement wait when the window stores 0 of 1024 tracked pages. r73's beef
   read-only election cuts the retire wait (1337 -> 12 ms, post 1118 -> 52 ms)
   and r75 mirrors the VTG program image into the win0 shadow (`3f34d58a`);
   the remaining blockers are the draw's zero stores plus the engine
   `Illegal Instruction Encoding` fault, and the X/GLX bring-up lottery (a
   hung GLX client blocks in `poll()` on an unsignalled dma-fence
   `sync_file`; a DDX channel-idle timeout kills DMA init and Xorg exits).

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

**The remaining walls are measured, not guessed (2026-11-20).**

1. **X/GLX frame rate** `[wall]`. `glxgears` measures **0.255 FPS** (r64-r72:
   3 frames in 11.7 s) on the direct-GL stack. The X/DDX completion edge is
   fixed (`8a66919e`: `GR-REL-PAIR` plus a cross-channel fair-share) and the
   DDX launch retirement was cut from ~2.5 s to a 10-18 ms read-only fast path
   (`f8942390`; per-launch total p50 221 ms), yet FPS did not move. r72b
   corrected the earlier r71 diagnosis: the PBDMA fetches the direct-GL
   client-ring launch (`h=0xbeef0100`, `push=0x400108c`, 59580 B) in ~1 ms
   and the engine writes the channel release; the floor was the debug-only
   forensic MME spin (2.8 s) plus the host no-write retirement wait (~2.45 s
   when the window stores 0 of 1024 tracked pages). r73's beef read-only
   election cuts the retire wait to 12 ms (post 52 ms); r75 mirrors the VTG
   program image into the win0 shadow (`3f34d58a`), but the draw still stores
   0 pages and faults (`Illegal Instruction Encoding`). glxinfo reports
   `direct rendering: Yes`; the DDX channel is not the frame path (0 DDX
   submissions during a glxgears run).
2. **X/GLX bring-up lottery** `[wall]`. A clean boot does not reliably reach a
   real renderer plus a `0xbeef0100` launch: a hung GLX client blocks in
   `poll()` on an unsignalled dma-fence `sync_file` (in-guest `nfds=1`,
   `timeout=-1`), and a DDX `Wait for channel idle` timeout leads to
   `Failed to initialize DMA` -> `Failed to allocate push buffer` and Xorg
   exit (r70d). In r70 only 0 of 5 boots reached a beef launch; r71 reached it
   in 2 of 7.
3. **Screen present and sustained rate** `[target]`. The off-screen readback
   gate is closed; the window/screen present must land through the fixed
   completion edge, then 60 fps in one VM with no forcing, then two VMs on two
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
| Guest GL submission crossed (late 11-16): offscreen SDL EGL/GBM shim (`GZ_EGL`) gives GZDoom a real NVIDIA GL context without Xorg/DDX (`GL_RENDERER: NVIDIA GeForce RTX 2080 SUPER/PCIe/SSE2`, `GL_VERSION: 4.6.0 NVIDIA 570.144`; no llvmpipe) | `[live]` |
| Real GZDoom draw decoded and admitted: 12068 B window at push `0x402f9d8`, op=4 IMMD CALL to method `0x3800` (`imm=0xd48`) plus slots 44/57/58 (`0x3960/0x39c8/0x39d0`), no `0x3910/0x3914`; marker recognition, bind-free admission, draw-chunk-first, verbatim chunk replay (`3D chunk launch ... draw=1`) | `[live]` |
| `CALL(0)` executes without trapping: immediate resolved as an IR address through client SA[0] then golden (`MME-CALL-RESOLVE`), not-resident calls elided (`MME-CALL-UNMAPPED ... reason=not-resident`); c1026/c1027 entered the captured macro (`macro-status=00000004`, mpc 0->4), first DS with real stage data (`DS-FAST2 ds_after=83044206 stage=015e0900,015e0a00,015c0400`); trap `0x80001528` decoded as a sticky TRAPPED_ADDR latch, not a cause/PC | `[live]` |
| The GL pixel gate, closed 2026-11-18 (`b5a68b9a`): the first clear/CALL(0)-bearing window is archived and replayed, the engine clear stores red on the guest surface, the readback fence is delivered with the copy (11.03-11.05 s -> 2.3-7.2 ms), and the CE D2H copy's source VA is adopted as the readback surface; two consecutive boots read `GL_FRAME nonblack=291840 px0=(255,0,0)`, live `t/04` green; re-verified in r27e/r28d/r29c/r31b | `[live]` |
| Per-draw MME macro body capture (research path, not on the pixel critical path): never captured; the synthetic golden body (`badf1201`) remains the wedge on a non-CALL(0) launch | `[wip]` |
| GZDoom video via the guest **software GL** path (Mesa llvmpipe): four byte-verified files (22 s flight + 18 s orbit, 640x480/1280x960, 30 fps) — a guaranteed-quality deliverable, **not** a vGPU rendering claim | `[live]` (software path) |
| The X/DDX completion edge is fixed and committed (`8a66919e`): `GR-REL-PAIR` authors the missing host release word on the same poll edge, and a bounded cross-channel fair-share stops the single forwarding slot starving the GL ring; 96 DDX launches completed in one 40 s X run | `[live]` |
| The DDX read-only retirement fast path (`f8942390`) cuts the launch from 2474-2555 ms to 10-18 ms (per-launch total p50 221 ms), verified on 40 launches | `[live]` |
| The 0.255 FPS floor is measured and its diagnosis corrected (r72b): the PBDMA fetches the `0xbeef0100` launch in ~1 ms and the engine writes the channel release; the floor was the debug-only forensic MME spin (2.8 s) plus the host no-write retirement wait (~2.45 s when the window stores 0 of 1024 pages) | `[live]` (measurement) |
| The beef read-only election (r73) cuts the zero-write retirement wait: `retire_ms` 1337 -> 12, `post_ms` 1118 -> 52 on the GL draw ring; the remaining FPS blocker is the draw's zero stores plus the engine `Illegal Instruction Encoding` fault | `[live]` (measurement) |
| The program-shadow VTG mirror (`3f34d58a`, r75): the QMD entry at `+0xb00` lies inside the VTG SPH+SASS image; the known-good VTG image is mirrored into the win0 program shadow on the GL draw ring (`SHADOW-VTG`, default 1), with 0 `Illegal Instruction` on the X/DDX lane and DDX launches at 109-131 ms; the beef lane is not yet measured | `[wip]` |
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
* **The 2026-11-16 GZDoom video is a software-GL deliverable, not a vGPU
  result.** It was rendered by Mesa llvmpipe inside the guest
  (`GL_RENDERER: llvmpipe`) and captured through the same SDL hook; it exists
  as a guaranteed-quality demonstration while the GPU-GL pixel path is being
  worked. It must not be read as the emulated vGPU's 3D pipeline rendering
  GZDoom.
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
