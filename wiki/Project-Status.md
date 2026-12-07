# Project Status

> **What this page is.** The honest, dated state of the project: what works
> today, what is in progress, and what is not started. It is refreshed
> periodically and each claim maps to a maintained document in the repository.
> Canonical sources: [`../docs/README.md`](../docs/README.md) (project front
> door), [`../docs/04-implementation/01-known-knowns-and-unknowns.md`](../docs/04-implementation/01-known-knowns-and-unknowns.md)
> (known-knowns and known-unknowns) and
> [`../docs/04-implementation/03-execution-frontier.md`](../docs/04-implementation/03-execution-frontier.md)
> (the execution frontier). When this page and the docs disagree, the docs tree
> wins.

Status: 2026-12-07, tree `master` (**multi-architecture: x86_64 Turing TU104 + aarch64 Blackwell GB10 / DGX Spark SM 12.1**; coherent host PMA GDDR6 VRAM on TU104, 0FB coherent unified memory + 5-level Blackwell GMMU v3 + SEC2 EMEM COT v2 + in-module `mdev_compat` for Linux 7.0 on GB10; P0 boost clocks, 28 GR0 / 32 CE verbatim hardware lanes, 1080p60 OpenGL 4.6 + Vulkan 1.4 + PyTorch/CUDA coexistence with zero host faults). Tags: `[live]` proven with the stock guest driver; `[gated]`
implemented, default-off or behind supervised gates; `[wip]` partially
implemented; `[wall]` current blocker; `[target]` named success state;
`[planned]` designed, not built.

## 1. Milestone ladder

| Milestone | State |
|---|---|
| Emulated vGPU device (PCI, BARs, MSI-X, VFIO mdev) | `[live]` working |
| GSP boot emulation (FWSEC / booter / RISCV handshake) | `[live]` working |
| GSP-RM message queues and RPC transport | `[live]` working |
| Stock guest driver probe and `nvidia-smi` (TU104 & GB10) | `[live]` working — stock `570.144` on x86_64 TU104 and stock `580.196.07` on aarch64 GB10 (DGX Spark, Linux 7.0) |
| aarch64 + Blackwell GB10 (DGX Spark, `10de:2e12`, SM 12.1, Linux 7.0) | `[live]` (2026-12-07) — full host `vgsp.ko` support with in-module `mdev_compat` (`!CONFIG_VFIO_MDEV`), SEC2 EMEM COT v2 + 580 GSP-RM boot, eager golden GR0 context init (ELPG intact), 5-level Blackwell GMMU v3 mirroring + ARM SMMUv3 DMA mapping, and clean 11 ms GSP-RM suspend/hand-back to stock host `nvidia`. Unmodified aarch64 KVM guest (`nvidia 580.196.07`, P0 `2418 MHz`): **OpenGL 4.6** (`glmark2 1280x720` Score **1,556**: `shading:phong` **3,139 FPS**, `build` **2,579 FPS**, `bump` **2,544 FPS**, `jellyfish` **587 FPS**; Geometry + Mesh shaders pass), **Vulkan 1.4** (`vkmark 1280x720` Score **1,204**: `effect2d` **1,276 FPS**, `shading` **1,258 FPS**, `texture` **1,236 FPS**, `cube` **1,135 FPS**; `vkcube` 1000 frames), **PyTorch CUDA** (FP32/FP16/BF16 4096² GEMM + CUDA Graphs `max_err=0.000000`), and **simultaneous OpenGL 4.6 + Vulkan 1.4 + PyTorch CUDA** recorded uncut at 1080p60 with **zero host faults** |
| CUDA userspace init and the driver-API smoke (`cuInit`, device enumeration, `cuCtxCreate`, allocation, copies, free, destroy) | `[live]` working — the smoke prints `ALL OK` and the 64-byte payload round-trips exactly |
| Guest CUDA kernel execution on real hardware | `[live]` working — verified green on fresh boots: the vector-add (`VADD n=32768 bad=0`), matrix-multiply (`MATMUL n=256 bad=0`) and transformer (`dh=256 seq=64 bad=0`, `FFN4 layers=4 bad=0`) clients print `STATUS OK`, engine-authored completions relay to the guest and its synchronisation waits resolve. A ring-block ownership defect that could stall the first client after a reboot was root-caused and fixed. On 2026-11-19 the battery gate **closed** (round 59): two consecutive clean-boot `guest-accept --cuda` runs printed `VADD n=32768 bad=0` + `STATUS OK`, and the live `t/03` lane is green with `EXPECT_CUDA_BATTERY=closed` (`artifacts/acceptance/20261119T225057Z`, 10 assertions, 0 failed), re-proven in r63 (two consecutive t/03 greens) and later rounds (r67d, r68b-t03). The passage took a sequence of bounded root causes: CE rings resolved from content (`36cbfe66`), the channel-VAS tracker wrap (`47c849a0`), GR ring pairing (`3be286ac`), the CE pool layout (`d7d2164e`), GR ctx-init semaphores (`e462ab74`), CE pool ordinal pairing (`5369dbf8`), the client's payload-2 CE push (`443dc9c8`), the GR ctx-init payload 2 (`eb386166`), dropping the host-path SW methods from the init preamble after the `SET_VALID_SPAN_OVERFLOW_AREA` trio was found to reset FECS (`41c97e61`), the inline re-rooter program-page fix (`951790a3`), the pa=0 fill/relocate fix (`f384a1dc`), the compute-lane inline-retarget gate (`335c05b0`), and a launch-lottery retry plus a CE-init UBSAN fix (`8566a61f`). The TSG engine-inheritance checkpoint (`5b23a983`) was falsified by two clean boots and reverted (`b26452fb`). The latest full acceptance run (2026-11-20 19:49Z) is red on the known UVM/GR-wait lottery (`victory_mail rc=1`, 205 s); the gate flag stays closed. Remaining: the staged-transfer class (some large multi-chunk clients still mis-verify; the failure modes are proven and under repair), the every-boot acceptance campaign, and per-guest execution isolation for simultaneous CUDA guests |
| Physical backend on real hardware (module-owned GPU running its real GSP-RM) | `[live]` boot, RPC session, object creation, copy-engine work and GR execution proven — the verified guest CUDA kernel clients execute through this backend, and graphics method streams execute on the engine ([`Graphics-Execution.md`](Graphics-Execution.md)) |
| Display and KMS on the emulated vGPU (nvidia-modeset/NvKms, `/dev/dri`, X) | `[live]` in the campaign configuration — the emulated display engine serves the guest's display push-buffer channels (notifier plus `UPDATE -> FINISHED`), nvidia-modeset/NvKms registers (`/dev/dri/card0`, `renderD128`, `fb0`), `nvidia-smi -L` enumerates and X settles. The X DDX idle-DMA/ScreenInit, USERD-latch lifetime, re-probe-thrash, Xorg kernel-mode-spin and flip-event walls were closed (X green for >10 minutes in a validated window). The per-boot first-generation X behaviour is now deterministic under the virtual-display recipe: the first X of a boot flips the shared nvClip `screens[0].modeNum` odd, and a restarted X holds an even word (15,458/15,458 samples in the `vid1` cycle), so the VBO gate is green (`glBufferData err=0`, `glMapBufferRange` non-NULL). The **host vGPU display-control lane** (`0xA083` head queries plus `0xA080` config/set-surface/cleanup, a surface record and a pitch-linear present into the emulated BAR1 window) is implemented and wire-correct; the stock DDX cannot select its built-in virtual HAL because the guest kernel's TU104 class list does not advertise `0xA083`, so the supported presentation route is the guest **virtual-display program** ([`Virtual-Display.md`](Virtual-Display.md)) |
| Multi-tenant isolation (mdev per VM, per-context page directories) | `[wip]` device-level coexistence works — multiple mediated devices with different emulated VRAM sizes and multiple guests coexist (two guests demonstrated); per-guest execution isolation for simultaneous CUDA guests is in progress |
| OpenGL (3D graphics) | `[live]` (2026-12-05) — with physical GDDR6 PMA VRAM + P0 boost clocks, stock NVIDIA OpenGL 4.6.0 (`570.144`) runs GZDoom at **~244 fps** edge-to-edge `1920x1080` fullscreen (`-vga none`, zero faults), building on the 2026-12-03 **1080p60 virtual display** milestone: GZDoom MAP01 at **94.23 fps mean** on a 1920×1080 XFCE desktop, captured zero-copy from BAR1 at **60.00 fps** with **0/1800 black frames** and 0 tears, and a same-boot showcase adds stock driver info + DOOM 1 E1M1 (75.2 fps active) + live post-Doom CUDA 12.8 (`victory_mail rc=0`, `STATUS OK`). The host demand-paged BAR1 GMMU + verbatim GL/CE execution plane made this work without any guest driver change. History: the display/KMS stack registers, X and the stock NVIDIA GLX path bring up on a good boot (`glxinfo -B` returns OpenGL 4.6.0 with direct rendering), and the **first non-black GPU-rendered output** is proven (the old direct-GL stack measured 0.255 FPS in `glxgears`, r64-r72; that is history — see the 2026-12-03 result below): the pbuffer frame path produced 500/500 non-black 640x480 frames per run and captured videos (45.4 s on 2026-11-11; a 50 s 640x480 h264 capture on 2026-11-12). GZDoom reaches `V_Init: allocate screen` with its GL 4.6.0 context whenever the shared nvClip `modeNum` is even. **The direct-GL submission is now fully decoded:** no client push carries a method-grammar draw header — the channel's 9 NV906F entries tile one contiguous buffer and its per-frame work is carried as rewritten data-block blobs plus small state pushes (324/476/728 B) that invoke MME macros (the QMD-carrier hypothesis was tested and refuted). A content-gated FB-shadow rescue and a LOW-band rescue recover the recycled pushes: the client's draw-state push now opens a C597 section, is captured and marked for the verbatim 3D lane (the first direct-GL stream3d marks), and reaches the engine (`GR LAUNCH submitted`/`OK`, golden MME overlay accepted). **The MME chain now completes and executes the draw macro.** The multi-part keep-window mechanism won multi-frame windows; the part-launch poison was eliminated (the real fault was the client's own `SET_REPORT_SEMAPHORE`/`SET_NOTIFY` writes to client VAs that the host scratch page-table pool remaps — redirected to a mapped scratch slot; 49 cycles with zero poison and zero MMU faults); the 2799-word pack completes (2799/2799); engine-global completion plus keep-done-across-recycle produced the first `MME-PACK-REARM`; the fixed-CB region is aliased; and the released calls run macros through to **`DRAW_IAB` (`mac=0x22`)**. Two synthesized-prelude defects were then fixed: the SPH-BIND prelude self-destructed because an auto-dropped run broke its kept/final count (`444ae2c1`), and the stage block was silently skipped by a double-counted budget; with both fixed the prelude emits 84 words and the DS stage VAs populate (one validated boot carried the full post-REARM chain, `mac=0x22` and `DS 86040624`). **The DS stage-0/1 image is now authored and live**: a VTG SPH is written at `family+0x900` (`SPH-AUTHOR`, first word `020a0481`), the window's own later `0x2054` slot-1 bind is rewritten to the authored page (`SPH-SLOT1-REWRITE`), and the DS latch reads the authored image for both vertex slots (`DS-IMAGE st0=st1=020a0481 code=ff007321`; the DS value fell `0x86040626 -> 0x84000420`), reproduced on two boots. The 11-16 wave then proved the **host-side chain end to end**: the real frame pushes are admitted (a persisted colour-target bind carried from an earlier trusted push, draw markers accepted inside counted method runs, the 40-chunk full-window replay, a data-led window-start snap), the beef draw lane latches a **clean DS** (`DS-FAST2 ... ds_after=80000000`, c963, at the live-derived GS map), capture-less boots get the **golden 2799-word MME pack** (`MME-PRELUDE`, `MME-CARRY-FIRE`, `MME-PACK-REARM`, `MME-SA-REARM`), the prelude latch survives the per-fire channel recycle, and every admitted-window chunk is forwarded in order. At that point the decisive finding was guest-side: across 36 boots (c990-c1019) the client never submitted a non-null `CALL(34)` draw macro — every `0x3910/0x3914` hit is an interior method write with `data=0x0`, no CALL header exists in the admitted windows, and the same cycles logged guest EGL/dri2 failures and OOM kills, so the guest GL path was not producing a real draw submission. The **late-11-16 wave then crossed the guest submission gap**: an offscreen SDL EGL/GBM shim gives GZDoom a real NVIDIA GL context without Xorg/DDX (`GL_RENDERER: NVIDIA GeForce RTX 2080 SUPER/PCIe/SSE2`, `GL_VERSION: 4.6.0 NVIDIA 570.144`), and the real 12068-B draw window (op=4 `CALL(0)` method `0x3800`, imm `0xd48`, plus slots 44/57/58) is admitted, chunked and replayed verbatim. `CALL(0)` no longer wedges: eng89t resolves the immediate through client SA[0] (then golden) and elides a not-resident call to a NOP; c1026/c1027 entered the captured macro without trapping and c1027 produced the first DS with real stage data. The remaining gate then narrowed to the client's per-draw MME macro body (never captured; the prelude carries only the 12 setup macros) and the store. **2026-11-18: the pixel gate closed.** The readback path now follows the client's own copies instead of the macro body: the first clear/CALL(0)-bearing window is archived and replayed (`f2a4f1be`), the captured surface resolves through the engine HPA (`0393a7c6`), zero-read pages are healed from the client allocation window (`5bfc0681`), the low-aperture readback fence is delivered with the copy (`7fa7528e`, `439c52c9`; measured wait 11.03-11.05 s -> 2.3-7.2 ms), and the CE D2H copy's source VA is adopted as the readback surface (`b5a68b9a`, `RB-SURF adopt`). Two consecutive boots read `GL_FRAME nonblack=291840 px0=(255,0,0)` and live `t/04` was green on that proof (`EXPECT_GL_PIXELS=closed`), re-confirmed by the r62b two-boot proof; the latest full acceptance run (2026-11-20 19:49Z) is red on the readback pin/copy race. What remains is the **window/screen present**. The 0.255 FPS floor (r64-r72) was measured and its diagnosis corrected (r72b): the PBDMA fetches the `0xbeef0100` launch in ~1 ms and the engine writes the channel release; the floor was host-side (a 2.8 s forensic MME spin enabled by debug params, plus a ~2.45 s no-write retirement wait when the window stores 0 pages). r73's beef read-only election cuts the retire wait (1337→12 ms) and r75 mirrors the VTG program image into the win0 shadow (`3f34d58a`). The 2026-11-22 wave then resolved the native-X11 buffer/display deadlock by presenting through a guest **virtual-display program**: the deterministic mode-parity gate holds an even nvClip word (15,458/15,458 samples), the VBO gate is green (`glBufferData err=0`, `glMapBufferRange` non-NULL), r1783's tail trim removes the emitted-window engine data faults (zero `Ch ... Off`, zero `ILLEGAL_OPCODE`), and r1784 removes the 4 GiB context-buffer/OOM class. The 2026-11-24/25 wave then closed the partial-MME/DS-poison class on the measured lane: the V_Init 4 GiB wave was the guest MEMSYS static config (`comprPageSize=0` -> alignment `0xFFFFFFFF`, fixed by serving the TU104 MEMSYS static config), the client's own MME macro body was captured and executes with a resident pack (`cb95d43a`, the `sema_gl_mme_iram_gate_break` gate), the guest-RAM file layout was corrected to its real 2 GiB base (a 3 GiB offset had been wrong for the whole campaign), state-window admission plus the window's own `SET_REPORT_SEMAPHORE` apply made the real draw windows admit and retire, and the synthetic `DRAW_IAB` now executes on the physical engine with zero DS fault (vid169: `reloc=3/3`, `MME-EXEC-CALL slot=34 mac=0x22`, `trap=80000000 ds_esr=80000000`, no WEDGE). The DS poison was a DS fault (`EN+VSA+SPH18_ERR`) from a missing slot-j1 (VTG) bind, not an MME data fault. `master` was merged from `campaign/r76` (`e0990c00`, 59 commits) on 2026-11-24. **The 2026-11-26 → 11-29 wave narrowed the frontier to the present path.** The synthetic `DRAW_IAB` store hunt was closed by elimination: pass-through constant banks, the VTG stage body, a position-only vertex shader, the vertex layout/attribute bind and the GS/TCS stage were each tested and exonerated, and the anchored synthetic draw retires with zero fragments (`0/900` FBO pages; the 2-page red sliver was the synthetic clear). The synthetic white-colour store was falsified, and the client's own draw path was shown to fault in its program page (`FAULT-CAP ... prog_va=0x1e8200/0x1e0200 ... fault_et=0xd`, Illegal Instruction Encoding) while the engine does dispatch client shaders. An EGL offscreen path gives a real NVIDIA EGL 4.6 context without SDL/GLX window creation, but its shim FBO readback is still black. On the era stack (guest kernel 6.8.0-149, the 3 GiB guest-RAM split and the source-rebuilt vid76 module) the client pipeline stores again: `MME-PACK-REARM` x5, `SHADOW-VTG` x14, zero FAULT-CAP/Class Error and 209 `GUEST-WIT` guest-page stores. The host capture lane gained read-only `gsp-phys-surf-map`/`gsp-phys-surf` debugfs exports of the resolved big-surface alias pages, but a host dump of that 1552x991 surface is noise only — the 209 stored pages are not the visible scene. The current wall (2026-11-29) is the **GLX X11 window map/present**: on both 151-rebuilt modules the X server stalls in the DDX GPU-channel wait (`Wait for channel idle timed out`; the `0xbfef0002` nvPush notifier class 0x3e/0x40, raw slot 19/27/77) and GZDoom hangs at `Creating window [640x480]`, while GL context probes without a mapped window pass. `sdl_cap`/x11grab produce zero bytes. A reboot to host 6.8.0-149 (where the original vid76 module loads) is requested and awaiting human approval. No non-black window frame or video exists yet. The boot lottery (~1/3 good boots) remains a throughput limiter. **2026-12-03: the video gate is met.** The host demand-paged BAR1 GMMU (`kernel/bar1_mmu.c`, `bar1_mmu=1`, Turing VER2 walk, `MMU_INVALIDATE`, the `DUAL_PDE_BIG` shift-8 fix) plus the verbatim GL/CE execution plane (`gsp_phys_verbatim_gl=2`, `gsp_phys_verbatim_ce=1`) removed the black-pixel/SPH class and ran the guest's own GL and copies verbatim; the module exports `gsp-phys-bar1` for read-only `mmap()` so a host tool captures the NVA080 surface zero-copy (no `glReadPixels`) and encodes 1080p60 with Intel VA-API. Measured: `vdisp13` GZDoom MAP01 **94.23 fps mean** on a 1920×1080 desktop, capture **60.00 fps**, **0/1800 black frames**, 0 tears; `showcase2` shows stock driver info + DOOM 1 E1M1 (75.2 fps active) + live post-Doom CUDA 12.8 `victory_mail` `rc=0` `STATUS OK` on one boot (0/7380 black frames). Same-boot OpenGL 4.6 + CUDA 12.8 coexistence is live (`coexist5`: `pass assertions=6 failed=0`). Both 1080p60 videos and driver tarballs are uploaded and full-decode verified ([`OpenGL.md`](OpenGL.md), [`Graphics-Execution.md`](Graphics-Execution.md), [`Virtual-Display.md`](Virtual-Display.md)) |
| Vulkan (3D/compute & DXVK) | `[live]` (2026-12-05) — stock NVIDIA Vulkan `1.4.303` (`570.144`) runs full 3D games end to end on coherent physical GDDR6 PMA VRAM + P0 boost clocks: GZDoom Vulkan at **~89 fps** (`1920x1080`) and **Half-Life 2** (DXVK-Native D3D9Ex → Vulkan) live City 17 gameplay at **93–114 fps** (`1920x1080`, zero MMU faults). See [`Vulkan.md`](Vulkan.md) |
| PyTorch & vLLM (AI/ML inference) | `[live]` (2026-12-05) — verified on the same 2 GiB vGPU VM boot after OpenGL/Vulkan/Half-Life 2 and 15/15 CUDA 12.8: **PyTorch 2.6.0+cu124** passes FP32 GEMM (`max_abs_err=3.815e-05`), sustains **21.79 TFLOPS** FP16 4096×4096 GEMM and **300.6 GB/s** physical GDDR6 D2D bandwidth (256 MiB); **vLLM** (`Qwen2.5-0.5B-Instruct`, FP16, **CUDA Graphs enabled**) reaches **104.0 tok/s** (B=1) and **439.0 tok/s** (B=4) |
| DirectX / Windows guests | `[planned]` (next target) — no Windows guest booted yet; the architecture is OS-agnostic ([`DirectX.md`](DirectX.md)) |
| Video (NVENC/NVDEC) | `[planned]` |
| Xen / Argo / OpenXT / Qubes Air transports | `[planned]` (the emulation core is hypervisor-independent by construction) |
| Live migration | `[planned]` |
| Performance numbers | `[live]` (reference RTX 2080 SUPER Mobile / Max-Q TU104, 2 GiB vGPU, stock 570.144, 2026-12-05) — physical GDDR6 PMA VRAM + P0 boost clocks reach **300.6 GB/s** D2D GDDR6 bandwidth, **21.79 TFLOPS** FP16 GEMM, **104.0 / 439.0 tok/s** vLLM Qwen2.5-0.5B (B=1/B=4 CUDA Graphs), **93–114 fps** Half-Life 2 (1080p DXVK-Native), **~244 fps** DOOM OpenGL and **~89 fps** DOOM Vulkan in one uncut 1080p60 VM session alongside 15/15 CUDA 12.8 (`bad=0`, zero MMU faults). Single-host reference numbers; formal multi-host A/B suites live in [`Performance.md`](Performance.md) |

## 2. What "CUDA works" means here

A green `nvidia-smi` or even a passing driver-API smoke is not "CUDA works".
The project's definition of done for CUDA requires all of the following
([`../docs/04-implementation/01-known-knowns-and-unknowns.md`](../docs/04-implementation/01-known-knowns-and-unknowns.md)):

1. Stock guest driver probe, `nvidia-smi`, device enumeration — done.
2. Context creation and the full driver-API surface (`cuMemAlloc`, copies,
   free, destroy) — done.
3. A guest kernel launch that **executes on real hardware** and is proven by an
   engine-authored completion — demonstrated: the verified clients execute on
   the physical engine and the engine-authored completions relay to the guest.
4. Memory the guest's work refers to resolving correctly end to end (the VA↔PA
   model) — partially, for the paths exercised so far.
5. Correct completion, semaphore and fault semantics back to the guest — the
   GR completion path now relays (engine-authored releases wake the guest's
   synchronisation waits); fault semantics remain partial.
6. Reproducibility: every boot, not a lucky one — two root causes landed: the
   boot-poisoning defect (the wrong status-queue consumption cursor could
   desynchronise the reply ring under load) and the ring-block ownership
   defect that could stall the first client after a reboot. Green clients are
   reproduced across fresh boots; a formal every-boot acceptance campaign is
   the remaining work.
7. No ad-hoc default-off parameters required for the canonical path — still
   open (the forwarding and graphics seams remain parameterised while they
   are validated).

Until every gate holds, the honest formulation is: **initialization, the
driver-API path and kernel execution on the physical GPU work and verify;
the staged-transfer class, per-guest isolation and the graphics
direct-GL/present/first-frame frontier remain.**

## 3. How to see it yourself

The reference setup takes about half an hour from a fresh host
([`Install-and-First-Run.md`](Install-and-First-Run.md)); the current expected
outcome is exactly the ladder above — driver probe, `nvidia-smi`, the full
driver-API smoke, and guest CUDA kernels executing and verifying on the
physical GPU. On the graphics side the same setup brings up the display/KMS
stack and the X server on the emulated vGPU (`glxinfo` reports OpenGL 4.6.0
with direct rendering). Since 2026-12-03 the measured configuration produces
a **real 1080p60 virtual display**: GZDoom MAP01 at 94.23 fps mean, captured
at 60.00 fps with 0/1800 black frames, and a same-boot stock-driver + DOOM 1
E1M1 + post-Doom CUDA 12.8 showcase (see §1). The older off-screen path
produced a 500-frame 45.4 s video on 2026-11-11 and a 50 s capture on
2026-11-12; the old direct-GL `glxgears` figure of 0.255 FPS (r64-r72) is
history.
The host-side draw chain is proven end to end — admission of the real
frame pushes, a clean DS (`DS-FAST2 ds_after=80000000` on the draw lane), the
golden 2799-word MME pack, the CALL hold, the release carrier and the SA
re-arm all fire — and the late-11-16 wave crossed the guest submission gap:
an offscreen EGL/GBM shim gives GZDoom a real NVIDIA GL context without
Xorg/DDX, and the real `CALL(0)` `0x3800` draw is admitted, chunked and
replayed. On 2026-11-18 the **pixel gate closed** on a narrower path: the
first clear-bearing window is archived and replayed, the engine's clear
stores red on the guest surface, and the client's CE readback follows the
copy's source VA with a generation-pinned snapshot and a with-the-copy
fence, so a stock guest `glReadPixels` now reads a non-black frame
(`GL_FRAME nonblack=291840 px0=(255,0,0)`, two consecutive boots; live
`t/04` green, `EXPECT_GL_PIXELS=closed`), re-verified on the later
CUDA-side rounds. On the CUDA side the battery gate is closed: expect
`VADD ... bad=0` + `STATUS OK` and the live `t/03` lane green
(`EXPECT_CUDA_BATTERY=closed`). On the graphics side expect X/GLX bring-up on
a good boot (the old direct-GL stack measured ~0.255 FPS in `glxgears`, now
history — see the 2026-12-03 result in §1): the PBDMA fetch and the channel
release are proven (r72b), and the 2026-11-22 virtual-display wave made the
mode-parity gate deterministic and the VBO gate green, removed the
emitted-window engine data faults (r1783) and the 4 GiB context-buffer/OOM
class (r1784). The 2026-11-24/25 wave then executed the draw on the physical
engine: the client's captured macro body runs from a resident pack
(`cb95d43a`), the guest-RAM file layout is corrected to its real 2 GiB base,
state-window admission makes the real draw windows admit and retire, and the
synthetic `DRAW_IAB` completes with zero DS fault (vid169). The 2026-11-26 →
11-29 wave then narrowed the frontier to the present path: the synthetic
store hunt was closed by elimination (constant banks, VTG body, a
position-only shader, the vertex bind and the GS/TCS stage exonerated; 0/900
FBO pages), the synthetic white-colour store was falsified, the client's own
draw path was shown to fault in its program page (`fault_et=0xd`, Illegal
Instruction Encoding), and the era stack (guest 6.8.0-149, 3 GiB map,
source-rebuilt vid76 module) reproduced 209 `GUEST-WIT` guest-page stores
while a host dump of the resolved 1552x991 scene surface was noise only. The
current wall is the **GLX X11 window map/present**: the X server stalls in
the DDX GPU-channel wait on both 151-rebuilt modules and GZDoom hangs at
`Creating window [640x480]`. (That reboot-to-149 request was superseded by
the 12-03 pivot, which works on the current 6.8.0-151 host.) The boot lottery
as the other limiter (see
[`OpenGL.md`](OpenGL.md) and [`Virtual-Display.md`](Virtual-Display.md)). The
risc-v-gsp-rm-debugger workbench
([`Riscv-GSP-RM-Debugger.md`](Riscv-GSP-RM-Debugger.md)) is the host-side
tooling used to study the firmware side of that frontier.

## 4. How this page is maintained

Every claim above carries a date and a tag, maps to a maintained document in
the repository, and is refreshed as milestones land. The execution story, with
its evidence, its resolved theories and its open work, is on
[`Execution-Frontier.md`](Execution-Frontier.md).

## 5. Related pages

* [`Install-and-First-Run.md`](Install-and-First-Run.md)
* [`System-Overview.md`](System-Overview.md)
* [`Execution-Frontier.md`](Execution-Frontier.md)
* [`Hardware-Software-Matrix.md`](Hardware-Software-Matrix.md) — which
  hardware and software combinations are Reference, Target or Experimental.
* [`FAQ.md`](FAQ.md)
