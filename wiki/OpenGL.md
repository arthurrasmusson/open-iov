# OpenGL

> **Scope.** How a stock guest OpenGL application's commands travel through the
> unmodified NVIDIA stack on the emulated vGPU, and the honest state of running
> OpenGL on it. The host-side execution machinery shared by all graphics APIs
> is on [`Graphics-Execution.md`](Graphics-Execution.md); CUDA compute is on
> [`Execution-Frontier.md`](Execution-Frontier.md). Canonical sources:
> [`../docs/04-implementation/05-graphics-execution-plan.md`](../docs/04-implementation/05-graphics-execution-plan.md)
> (the plan and milestones),
> [`../docs/04-implementation/04-real-render-walls.md`](../docs/04-implementation/04-real-render-walls.md)
> (the measured walls) and
> [`../docs/03-architecture/02-guest-stack-and-cudasw.md`](../docs/03-architecture/02-guest-stack-and-cudasw.md)
> (the guest stack). The docs tree wins on disagreement.

Status: 2026-12-03, tree `vgpu/master @ 3cc887ac` (the 2026-12-03
master tip: host demand-paged BAR1 GMMU, verbatim GL/CE execution, the
60 FPS virtual display and same-boot OpenGL+CUDA coexistence). Tags: `[live]`
observed with the stock guest driver; `[wip]` partial; `[wall]` current
blocker; `[target]` defined success state.

## 1. The guest OpenGL stack

On Linux, an OpenGL application does not talk to the kernel driver directly:
it talks to the GL implementation, and — when a display is involved — through
the X server's GLX extension:

```text
application (toolkit / SDL / GLFW / raw GLX)
  -> libGL (dispatch)                    -> libGLX_nvidia (NVIDIA GLX client)
  -> libnvidia-glcore (the vendor GL engine: state, programs, shaders, draws)
  -> ioctls + mappings to nvidia.ko      -> channels, buffers, synchronization
X server (Xorg)
  -> GLX extension module (glxserver_nvidia) and the NVIDIA DDX (X driver)
  -> owns the screen, drawables and the present path
```

Two forms of operation exist, and both are visible in the guest:

* **Direct rendering** — the normal desktop case. The GL client builds GPU
  commands in its own process and the X server coordinates buffers and
  presents. The client's channel is the source of truth for per-draw state.
* **Indirect GLX** — the client's GL protocol is serialised to the X server,
  which executes it against its own GL context. Here the X server's channel
  carries the graphics stream.

On the emulated vGPU the readable command sources today are the **direct GL
client's own channels** — the GR channel `0xbeef0100` and its CE siblings
`0xbeef0101`/`0xbeef0102` — and the **X server's channels**, whose
graphics-class (`0xC597`, `TURING_A`) sections the emulation captures and
whose DDX kick channel (`0xbfef0002`) is decoded from its ring head
([`Graphics-Execution.md`](Graphics-Execution.md) §3).

## 2. What an NVIDIA GL frame involves (observed shapes)

* **Context and state setup** — shader programs (SASS) uploaded to device
  memory, constant/descriptor banks, render targets and depth surfaces
  allocated and mapped.
* **Per-draw work** — a graphics-class method stream: state binds (viewport,
  render target, ZS, blend/ROP), program and constant binds, vertex/index
  data, and draw-issuing methods that drive the fixed-function pipeline
  (vertex fetch, primitive assembly, rasterisation, fragment work, ROP).
* **Program/descriptor delivery** — the driver uploads shader code and
  descriptors through its copy/utility-channel inline-data path. The GL draw
  path decodes these uploads and the engine executes the draw; Vulkan's
  inline-to-memory arm is the remaining mirror-image gap
  ([`Vulkan.md`](Vulkan.md)).
* **Present** — the X server's present/readback path runs as light 2D-class
  and copy-engine operations; the emulator decodes and executes those shapes.

## 3. Status on the emulated vGPU

Rated honestly, against the milestone ladder in the plan:

| Item | State |
|---|---|
| X server initialises on the emulated vGPU (driver push-DMA sanity test, ScreenInit) | `[live]` |
| nvidia-modeset/NvKms registers (`/dev/dri/card0`, `renderD128`, `fb0`); `nvidia-smi -L` enumerates | `[live]` (campaign configuration) |
| `glxinfo -B` reports the NVIDIA renderer (OpenGL 4.6.0, driver 570.144, direct rendering) | `[live]` |
| **A stock guest GZDoom renders real pixels on a 1080p60 virtual display (2026-12-03):** MAP01 at **94.23 fps mean** (`p50=9 ms`, `p95=16 ms`, 98.2% of intervals <20 ms), captured zero-copy from BAR1 at **60.00 fps** with **0/1800 black frames** and 0 tears; a same-boot showcase runs DOOM 1 E1M1 (75.2 fps active) then live CUDA 12.8 (`victory_mail rc=0`) | `[live]` |
| The stock GLX path brings up on a good boot: `glxinfo -B` returns OpenGL 4.6.0 with direct rendering (the old direct-GL stack measured **0.255 FPS** in `glxgears`, r64-r72; that figure is history, see the 2026-12-03 result above) | `[live]` |
| The X driver's RC-watchdog channel registers and its notifier is authored | `[live]` |
| X green on attempt 1 in three consecutive cycles (`ebf3130f`) | `[live]` |
| GSP event-IRQ fix wakes the guest poll; glxgears completes swaps | `[live]` |
| 2D path end-to-end: accelerated X fills read back via `xwd` | `[live]` |
| Guest's real GL draws forward and execute on the physical GPU (`work_gr backend_ok=5-7`) | `[live]` |
| GR backend timeouts fixed (`backend_timeout=0`; draws retire in 3-2400 ms) | `[live]` |
| DDX 3D replay executes (`section captured` + `GR LAUNCH` on `0x1000014`, 12 launches/cycle) | `[live]` |
| First real GPU readback: pbuffer `glClear(red)+glReadPixels` -> `pixel=ff0000ff` | `[live]` |
| First non-black GPU-rendered frames: 500/500 off-screen 640x480 frames per run; 45.4 s video (`r1769`) and a 50 s capture (2026-11-12) | `[live]` |
| Direct-GL GR ring `0xbeef0100` resolves; releases advance; ring/VAS anchor hardened (verified page-directory discovery, eager push pins, per-rank scans) | `[live]` |
| Client-allocated USERD resolved from the channel's memory objects (`hUserdMemory`/`userdOffset`); foreign-USERD adoption skipped; aperture-aware wire fallback | `[live]` |
| X DDX idle-DMA/ScreenInit, USERD-latch lifetime, re-probe thrash, Xorg kernel-mode spin (GET-past-PUT) and flip-event walls closed; X green >10 minutes (`13a0c5d6`, `acb51d53`, `6ebc7cd4`, `770d6b4a`, `b9213c57`, `29690635`) | `[live]` |
| Captured GL sections execute on the engine (`GR LAUNCH submitted` / `GUEST GR LAUNCH OK`); data window populated (`n_data` 0 -> 1024) | `[live]` |
| Client push bodies decode as real GR method streams above 10 GiB via the VAS walk (live-PA bound raised to the registered guest-RAM top, `436cbf9d`) | `[live]` |
| Direct-GL submission fully decoded: nine NV906F entries tile one contiguous buffer; no method-grammar draw header; per-frame work is data-block blobs + real state pushes (324/476/728 B) invoking MME macros; QMD-carrier hypothesis refuted | `[live]` |
| Recycled direct-GL pushes recovered (content-gated FB-shadow rescue `e1eac368`, LOW-band rescue `b7f09616`); the 324-B draw-state push opens a `C597` section, captures and is marked for the verbatim 3D lane | `[live]` |
| Direct-GL state push reaches the engine with the golden MME overlay (`GR LAUNCH submitted` + OK; MME-PRELUDE pack 1701 IR words; MME-GOLDEN slot 0 accepted) | `[live]` |
| `CODESRC` fault-park class prevented (program page relocated to the engine-mapped window-0 shadow, `17c7ed7c`; validated boot 31 relocations, 51 GR launches, 79 GP_GET advances, 0 `FAULT_PDE`, 0 `WEDGE-REARM`, `backend_ok=35`) | `[live]` |
| RT routing tested and refuted as the store cause: RT0 bind verified 16x with correct target/geometry, still 61/61 `wrote=0` | `[live]` (negative result) |
| GZDoom reaches `V_Init: allocate screen` with GL 4.6.0 when shared nvClip `modeNum` is even; completing that screen allocation remains the client-side gate | `[live]` (reach) |
| RM write-lock holder identified (Xorg in the DDX vidheap scrub wait) and fixed (`df6e71bb`) | `[live]` |
| Engine executes a launch built from the captured section (real `sm_75` SASS retired) | `[live]` |
| Verbatim 3D method-stream replay retired by the engine, no MMU fault | `[live]` |
| Emulated FB/GART sizing traps fixed (FB info replies in KB; GART default 256 MiB), removing the 4 GiB guest-allocation class | `[live]` |
| Multi-part MME keep-window: multi-frame windows admitted; the 2799-word pack completes (2799/2799) | `[live]` |
| Part-launch poison eliminated: client `SET_REPORT_SEMAPHORE`/`SET_NOTIFY` targets redirected to a mapped scratch slot (49 cycles, 0 poison, 0 MMU faults) | `[live]` |
| First `MME-PACK-REARM` captured (engine-global completion plus keep-done-across-recycle); fixed-CB region aliased; released calls run macros | `[live]` |
| `DRAW_IAB` (`mac=0x22`) executes on the released held window after the `MME-DRAW-PLAN`/`MME-DRAW-MOVE` reorder (c788: `MME-FAST ... mac=0x22 run=1`); the body decodes with the public Mesa MME toolchain (`mme_tu104_sim`: slot 34, 8 draws of 3 vertices) | `[live]` |
| DS stage-0/1 image: a VTG SPH is authored at `family+0x900` and the window's own slot-1 bind rewritten to it; the DS latch reads `st0=st1=020a0481` | `[live]` |
| Saved-window release carrier (held window snapshotted at `MME-CALL-HOLD` and re-submitted with calls released once the pack is resident, c772); held-CALL census + SA[34] golden fill (`client=golden=used=0x265`); synthetic full-RT viewport (`dab4a02c`); release chained after any GR launch (`3481e62d`) | `[live]` |
| Per-stage SPH disable (TCS off, `45dbcdcd`) clears the DS latch (the `0x84000420` was the synthesized TCS bind) | `[live]` |
| Real frame pushes admitted: persisted colour-target bind from an earlier trusted push (`RT-PERSIST`), draw markers accepted inside counted method runs, 14.8-thousand-word window admitted and replayed as 40 chunks, data-led start snap (`WIN-START-SNAP`), 128-slot candidate ring | `[live]` |
| Clean DS on the beef draw lane after the full-window chunking (`DS-FAST2 ... ds_after=80000000`, c963) at the live-derived GS attribute map (maps=6), no SPH18; draw anchor after the first `0x3810` and raster enables emitted | `[live]` |
| Golden 2799-word MME pack on capture-less boots (`MME-GOLDEN overlay`, `MME-PRELUDE pack ir_words=2799`); `MME-CALL-HOLD -> MME-CARRY-SAVE -> MME-CARRY-FIRE -> MME-PACK-REARM -> MME-SA-REARM` fires; prelude latch kept across the per-fire channel recycle (`MME-LATCH-KEEP`); admitted-window chunks forwarded in order | `[live]` |
| Guest GL submission crossed (late 11-16): offscreen SDL EGL/GBM shim (`GZ_EGL`) gives GZDoom a real NVIDIA GL context without Xorg/DDX (`GL_RENDERER: NVIDIA GeForce RTX 2080 SUPER/PCIe/SSE2`, `GL_VERSION: 4.6.0 NVIDIA 570.144`) | `[live]` |
| Real GZDoom draw decoded and admitted: 12068 B window at push `0x402f9d8`, op=4 IMMD CALL to method `0x3800` (`imm=0xd48`) plus slots 44/57/58 (`0x3960/0x39c8/0x39d0`), no `0x3910/0x3914`; marker recognition, bind-free admission, draw-chunk-first, verbatim chunk replay (`3D chunk launch ... draw=1`) | `[live]` |
| `CALL(0)` executes without trapping: immediate resolved as an IR address through client SA[0] then golden (`MME-CALL-RESOLVE`), not-resident calls elided (`MME-CALL-UNMAPPED ... reason=not-resident`); c1026/c1027 entered the captured macro (`macro-status=00000004`, mpc 0->4), first DS with real stage data (`DS-FAST2 ds_after=83044206 stage=015e0900,015e0a00,015c0400`); trap `0x80001528` decoded as a sticky TRAPPED_ADDR latch, not a cause/PC | `[live]` |
| The GL pixel gate, closed 2026-11-18 (`b5a68b9a`): the first clear/CALL(0)-bearing window is archived and replayed (`GL-WIN-SELECT keep ... clear=0 call0=1 win=369 alias_gen=1`), the engine clear stores red on the guest surface (`OUT-UNCH ... guest=ff0000ff`), the readback fence is delivered with the copy (measured wait 11.03-11.05 s -> 2.3-7.2 ms), and the CE D2H copy's source VA is adopted as the readback surface (`RB-SURF adopt`, `RB-SNAP armed ... first0=ff0000ff`); two consecutive boots read `GL_FRAME nonblack=291840 px0=(255,0,0)` and live `t/04` was green on that proof (`EXPECT_GL_PIXELS=closed`); the latest full run is red on the readback pin/copy race | `[live]` |
| Per-draw MME macro body capture (research path, no longer on the pixel critical path): never captured (the prelude carries only the 12 setup macros; `0xd48` is a length/argument); the synthetic golden body (`badf1201`) remains the wedge on a non-CALL(0) launch | `[wip]` |
| The one-pDevice buffer/display deadlock is recorded (`0ba6b534`): buffer locations need a GPU-screen association whose `ScreenInit` flips `screens[0].modeNum` odd; even parity without it leaves no GLS render device; the virtual-display route is the separate path ([`Virtual-Display.md`](Virtual-Display.md)) | `[live]` (measurement) |
| Deterministic mode-parity gate (`61043b10`): the first X of a boot flips the word 2->3 ~0.7-0.9 s after GLS enable; a restarted X stays even — 15,458/15,458 `MODE 2` samples across the `vid1` cycle including the GZDoom window | `[live]` |
| VBO gate green with the gate + campaign module: `glBufferData(data)` `err=0`, `glMapBufferRange` non-`NULL`, mapped content `0xa5`; FBO still `0x8cdd` | `[live]` |
| Guest virtual-display program (`7f70995b`): LD_PRELOAD `glXSwapBuffers` sink (`glFinish` + `glReadPixels(GL_BACK)` -> FIFO -> `ffmpeg`); one mdev, stock driver; the application's own GL renderer produces the pixels | `[live]` (mechanism) |
| Host vGPU display-control lane (`36dcc2dc`, merged `4c5f72ba`): `0xA083` head queries + `0xA080` config/set-surface/cleanup answered, surface record and pitch-linear present into the emulated BAR1 window; wire-correct but not selectable by the stock DDX (the guest kernel class list omits `0xA083`) | `[gated]` |
| r1783 tail-trim (`3b7310e1`): the emitted 3D window is cut at the last complete FIFO run boundary; zero `Ch ... Off` data faults, zero `ILLEGAL_OPCODE`, direct-GL launches complete | `[live]` |
| r1784 KGR snapshot clamp (`841b51b5`): seven `NV_U32_MAX` entries in the physical context-buffer snapshot are clamped to 0; the 4 GiB/OOM class is gone. r1785 (`1c4c9bd2`) adds BLOCKVAL diagnostics (0 bad words in every emitted block) | `[live]` |
| The partial-MME/DS-poison class is closed on the measured lane (2026-11-24/25): the client's captured macro body executes from a resident pack after the IRAM-gate break (`cb95d43a`); the guest-RAM file layout is corrected to its real 2 GiB base; state-window admission plus the window's own `SET_REPORT_SEMAPHORE` apply make the real draw windows admit and retire; the synthetic `DRAW_IAB` executes with zero DS fault (vid169: `reloc=3/3`, `MME-EXEC-CALL slot=34 mac=0x22`, `trap=80000000 ds_esr=80000000`) | `[live]` |
| The draw's store and the GL client completion wait: `GR-PHASE ... wrote=0` and `GUEST-WIT` shows no relocated operand page changed, so there are no visible pixels; the GL client spins in `libnvidia-glcore` waiting for a completion the module publishes on its own ladder lane, not the client's own report semaphore | `[wall]` |
| Pack-completion and shallow-boot lotteries gate the deterministic release (throughput limiters) | `[wip]` |
| Non-black **window/screen** pixels from the emulated vGPU's 3D pipeline (window/screen present) | `[wall]` |
| X screen-init first-generation lottery (`modeNum` parity; only an immediately-post-boot X passes DDX DMA init; dominant throughput limiter) | `[wip]` |
| 60 fps sustained, no forcing (M-GL4) | `[target]` |

## 4. How OpenGL runs are verified

Instruments that matter, in order of usefulness: the X server log and
`xdpyinfo` (did the server initialise?), `glxinfo -B` (which renderer is
real), the application's own progress output, and frame capture at the GL
source (a swap-hook capture is the ground truth for pixels — the X screen
itself is not, on some stacks). Captures are decoded offline and scored:
fraction of pixels above a luminance threshold, colour count, and
frame-to-frame motion. A run counts only when the capture shows motion with
the NVIDIA renderer in use.

## 5. Milestones on this path

The graphics plan defines M-GL1 (client context-init decodes and executes; the
client leaves its retry loop), M-GL2 (`glxgears` non-black), M-GL3 (GZDoom GL
non-black through the mdev), M-GL4 (60 fps, no forcing), M-GL5 (two VMs, two
mdevs), M-GL6 (split-screen video). **As of 2026-12-03, M-GL2/M-GL3/M-GL4/
M-GL6 are met in the measured configuration** via the host demand-paged BAR1
GMMU + verbatim GL/CE execution plane and zero-copy BAR1 capture (see the
status table above and [`Graphics-Execution.md`](Graphics-Execution.md) §71);
M-GL5 (two VMs, two mdevs) remains. History of how the ladder was reached: the
display/KMS stack registers,
X and the stock GLX path bring up on a good boot (`glxinfo -B` OpenGL 4.6.0
direct; the current direct-GL stack measures 0.255 FPS in `glxgears`,
r64-r72), the DDX/X-stability walls were closed (X green for
more than 10 minutes), the direct-GL ring/USERD machinery is hardened, and the
GPU-rendered pbuffer path produced non-black animated frames and captured
videos (45.4 s and 50 s). Captured GL sections now execute on the engine, and
the direct-GL client's submission is fully decoded: it carries no classic
draw header — the work is macro-driven (data-block blobs plus small state
pushes invoking MME macros), the recycled pushes are recovered, and the
client's draw-state push opens, captures and reaches the engine. The MME chain
now completes and executes the draw macro: multi-frame keep-windows land, the
2799-word pack completes (2799/2799), the first `MME-PACK-REARM` fires, the
fixed-CB region is aliased, and `DRAW_IAB` (`mac=0x22`) runs with the SPH-BIND
prelude intact (84 words) and the DS stage VAs populated. The **DS stage-0/1
image is now authored and live** (a VTG SPH at `family+0x900`, first word
`020a0481`, with the window's own slot-1 bind rewritten to it): the DS latch
reads `st0=st1=020a0481 code=ff007321` and the DS value falls
`0x86040626 -> 0x84000420`, reproduced on two boots. The release path is now
host-deterministic when the pack completes: the saved-window release carrier
snapshots the held window and re-submits it with the calls released once the
pack is resident (c772 end to end), and the held-CALL census plus the SA[34]
golden fill prove the slot-34 `DRAW_IAB` call and its target are present
(`MME-CALL-TARGET slot=34 method=0x3910 client=0x265 golden=0x265
used=0x265`). **The draw macro now executes end to end**: c788 ran
`DRAW_IAB` (`mac=0x22`) on a released held window after the
`MME-DRAW-PLAN`/`MME-DRAW-MOVE` reorder, TCS-off (`45dbcdcd`) clears the DS
latch (the `0x84000420` was the synthesized TCS bind), a synthetic full-RT
viewport (`dab4a02c`) and a release chained after any GR launch
(`3481e62d`) complete the replay, and the DRAW_IAB body decodes with the
public Mesa MME toolchain (`mme_tu104_sim`: slot 34, 8 draws of 3 vertices).
The 11-16 wave then proved the **host-side chain end to end**: the real
frame pushes are admitted (persisted colour-target bind from an earlier
trusted push, draw markers accepted inside counted method runs, the
14.8-thousand-word window admitted and replayed as 40 chunks with a data-led
start snap and a 128-slot candidate ring), the beef draw lane latches a
**clean DS** (`DS-FAST2 ... ds_after=80000000`, c963) at the live-derived GS
attribute map, capture-less boots get the **golden 2799-word MME pack** and
`MME-CALL-HOLD -> MME-CARRY-SAVE -> MME-CARRY-FIRE -> MME-PACK-REARM ->
MME-SA-REARM` fires, the prelude latch survives the per-fire channel recycle,
and chunks are forwarded in order. The **late-11-16 wave crossed the guest submission gap.** An offscreen SDL
EGL/GBM shim (`GZ_EGL`) gives GZDoom a real NVIDIA GL context without
Xorg/DDX (`GL_RENDERER: NVIDIA GeForce RTX 2080 SUPER/PCIe/SSE2`,
`GL_VERSION: 4.6.0 NVIDIA 570.144`), and the real draw window
surfaced: 12068 B at push `0x402f9d8`, an op=4 IMMD CALL to method `0x3800`
(`imm=0xd48`) plus CALL slots 44/57/58 (`0x3960/0x39c8/0x39d0`), with no
`0x3910/0x3914` and no colour-target bind of its own. Marker recognition now
covers the real draw, admission happens on the marker even without a bind,
the CALL-bearing chunk is forced first and every chunk is replayed verbatim.
**`CALL(0)` no longer wedges**: eng89t resolves the immediate as an IR
address through client SA[0] (then golden) and elides a not-resident call to
a NOP; c1026/c1027 entered the captured macro (`macro-status=00000004`,
`mpc` 0->4) without trapping, and c1027 produced the first DS with real
stage data (`DS-FAST2 ds_after=83044206 stage=015e0900,015e0a00,015c0400`).
The remaining gate at that point was precise: the **client's per-draw MME
macro body was never captured** (the 59580-byte prelude carries only the 12
setup macros; the draw push has no `0x114/0x11c`; `0xd48` is a
length/argument), and the surviving wedge was the synthetic golden body
(`badf1201 pc=513 mac=0xf1`). **The pixel gate then closed on 2026-11-18
without that body** (`b5a68b9a`): the host archives the first accepted
window that carries the client clear or the direct-GL CALL(0) marker and
replays it when a later window carries neither; the engine's clear stores
red on the guest surface; the readback no longer guesses the X-screen span
but adopts the CE D2H copy's source VA as the readback surface, with a
generation-pinned snapshot and a fence delivered with the copy (the driver's
~11 s wait fell to 2.3-7.2 ms in the measured boots). Two consecutive boots
read `GL_FRAME nonblack=291840 px0=(255,0,0)`, live `t/04` was green on that
proof, and `EXPECT_GL_PIXELS=closed` remains set (re-confirmed by the r62b
two-boot proof; the latest full run is red on the readback pin/copy race).
What then remained was the **screen present through X/GLX** (now met
2026-12-03, see above): the 0.255 FPS floor was measured and its diagnosis
corrected (r72b — the PBDMA fetches the launch and the engine releases it; the
floor was host-side), and the native-X11
buffer/display deadlock was resolved by presenting through the guest
virtual-display program (deterministic mode parity, VBO gate green). The
2026-11-24/25 wave then executed the draw through the client's own macro body
and closed the DS-poison class (below); the virtual-display path and its
gates are on [`Virtual-Display.md`](Virtual-Display.md).

**Wall history (closed 2026-11-24/25): the second direct-GL window's partial
MME pack.** This was the wall from 2026-11-22 until the IRAM-gate break and
the admission work: the mode-parity gate was already deterministic (the first
X of a boot flips the word 2->3; a restarted X holds 15,458/15,458 `MODE 2`
samples), the VBO gate already green, r1783's tail trim removed the
emitted-window data faults, and r1784 removed the 4 GiB context-buffer/OOM
class. The first `0xbeef0100` carrier then completed with a partial pack
(`1608/2805` IR words, `pack_done_gen=0`); the next carrier carried no pack
continuation, the MME latched `esr=badf1201 pc=513`, and the hard re-arm
could not recover. The wave that closed it, in order: the V_Init 4 GiB wave
was the guest MEMSYS static config (`comprPageSize=0` -> alignment
`0xFFFFFFFF`; fixed by serving the TU104 MEMSYS static config), the client's
own MME macro body was captured (r1793) and the in-game fetch/admission
decoded (r1794-r1806), pack residency was root-caused to an over-capture
(r1811/r1812), and `sema_gl_mme_iram_gate_break=1` (`cb95d43a`) let the
client `CALL(0)` execute from the client body with verified IRAM and no
poison. On 2026-11-24/25 the guest-RAM file layout was corrected to its real
2 GiB base (six independent pages; a 3 GiB offset had been wrong for the
whole campaign), state-window admission (`sema_gl_win_state_admit`) plus the
window's own `SET_REPORT_SEMAPHORE` apply made the 165/258-word state windows
replay and the real draw windows admit, and the alias-of-alias fix plus the
j1 (VTG) bind made the synthetic `DRAW_IAB` execute on the physical engine
with zero DS fault (vid169). The DS poison was a DS fault
(`EN+VSA+SPH18_ERR`) from the missing slot-j1 bind, not an MME data fault.

**Resolved 2026-12-03 (the 11-29 wall below is history).** The GLX X11 window
map/present wall was sidestepped, not fixed: the host demand-paged BAR1 GMMU
(`kernel/bar1_mmu.c`, `bar1_mmu=1`) plus the verbatim GL/CE execution plane
(`gsp_phys_verbatim_gl=2`, `gsp_phys_verbatim_ce=1`) run the guest's own GL and
copies verbatim, and a read-only `mmap()` of `gsp-phys-bar1` captures the
NVA080 surface zero-copy at 60 fps. Real GZDoom MAP01 (94.23 fps mean) and
DOOM 1 E1M1 present on a 1920×1080 virtual display, and OpenGL + CUDA 12.8
coexist in one boot. See [`Graphics-Execution.md`](Graphics-Execution.md) §71
and [`Virtual-Display.md`](Virtual-Display.md) §5.5.

**The 11-29 wall (history): the GLX X11 window map/present.** The draw now
executes (`MME-EXEC-CALL slot=34 addr=0x265 mac=0x22`, `trap=80000000
ds_esr=80000000`, no WEDGE) but the 2026-11-26 → 11-29 wave closed the
synthetic store hunt by elimination: pass-through constant banks, the VTG
stage body, a position-only vertex shader, the vertex layout/attribute bind
and the GS/TCS stage were each tested and exonerated, and the anchored
synthetic draw retires with zero fragments (`0/900` FBO pages; the 2-page red
sliver was the synthetic clear). The synthetic white-colour store was
falsified, and the client's own draw path was shown to fault in its program
page (`FAULT-CAP ... prog_va=0x1e8200/0x1e0200 ... fault_et=0xd`, Illegal
Instruction Encoding) while the engine does dispatch client shaders. An EGL
offscreen path gives a real NVIDIA EGL 4.6 context without SDL/GLX window
creation, but its shim FBO readback is still black. On the era stack (guest
kernel 6.8.0-149, the 3 GiB guest-RAM split and the source-rebuilt vid76
module) the client pipeline stores again: `MME-PACK-REARM` x5, `SHADOW-VTG`
x14, zero FAULT-CAP/Class Error and 209 `GUEST-WIT` guest-page stores. The
host capture lane gained read-only `gsp-phys-surf-map`/`gsp-phys-surf`
debugfs exports of the resolved big-surface alias pages, but a host dump of
that 1552x991 surface is noise only — the 209 stored pages are not the
visible scene. The current wall is the **GLX X11 window map/present**: on
both 151-rebuilt modules the X server stalls in the DDX GPU-channel wait
(`Wait for channel idle timed out`; the `0xbfef0002` nvPush notifier class
0x3e/0x40, raw slot 19/27/77) and GZDoom hangs at `Creating window
[640x480]`, while GL context probes without a mapped window pass.
`sdl_cap`/x11grab produce zero bytes. A reboot to host 6.8.0-149 (where the
original vid76 module loads) is requested and awaiting human approval. Chrome
158 is installed in the guest (158.0.8127.36) but reports no GPU while
headless; `chrome://gpu` on a healthy X desktop is the gate.

## 6. What is not claimed

* **Historic (2026-11-18 → 11-29).** At that point no **window/screen** frame
  had rendered real pixels through the emulated vGPU; every vGPU screen capture
  was black. The proven result then was a **guest GL readback**
  (`GL_FRAME nonblack=291840 px0=(255,0,0)`, two consecutive boots) plus the
  off-screen pbuffer videos (45.4 s and 50 s). That history is superseded by
  the 2026-12-03 result.
* **2026-12-03, claimed:** a stock guest GZDoom renders real pixels on a
  1080p60 virtual display (MAP01 94.23 fps mean; capture 60.00 fps, 0/1800
  black frames), and OpenGL 4.6 + CUDA 12.8 coexist in one boot
  (`victory_mail rc=0`, `STATUS OK`). These are measurements of the named runs
  on the reference RTX 2080 SUPER / TU104 / stock 570.144, with full-decode
  video verification.
* **Still not claimed:** multi-tenant presents (two VMs, two mdevs, non-black
  frames in both), an every-boot graphics acceptance campaign, the
  Windows/DirectX path, other hardware, and any guest-visible present-latency
  or isolation number. The `glxgears` 0.255 FPS figure is history, not the
  current performance.

## 7. Related pages

* [`Graphics-Execution.md`](Graphics-Execution.md) — the shared execution
  machinery and the ranked walls.
* [`Virtual-Display.md`](Virtual-Display.md) — the virtual-display program,
  the mode-parity gate and the host display controls.
* [`Vulkan.md`](Vulkan.md) — the sibling API path, further along in the
  pipeline lifecycle.
* [`DirectX.md`](DirectX.md) — the Windows/DirectX target.
* [`CUDA-Userspace-Driver.md`](CUDA-Userspace-Driver.md) — how the NVIDIA
  userspace stack is analysed.
* [`Install-and-First-Run.md`](Install-and-First-Run.md) — bringing the stack
  up.
* [`../docs/04-implementation/05-graphics-execution-plan.md`](../docs/04-implementation/05-graphics-execution-plan.md) —
  the canonical plan, gap list and gates.
