# Virtual Display

> **Scope.** How a guest's rendered frames are presented when there is no
> physical monitor attached to the GPU the guest is using — the **guest
> virtual-display program** that reads the real GL back buffer and streams it
> out, and the **host vGPU display-control lane** (`NVA080`/`NVA083`) that
> accepts a guest-supplied scanout surface. This page also records why a
> separate virtual-display path exists on a single emulated pDevice, and the
> gates that currently stand between a running GL client and captured frames.
> The shared 3D machinery is on [`Graphics-Execution.md`](Graphics-Execution.md);
> the guest OpenGL stack is on [`OpenGL.md`](OpenGL.md). Canonical sources:
> [`../docs/04-implementation/05-graphics-execution-plan.md`](../docs/04-implementation/05-graphics-execution-plan.md)
> (the plan and the separate-scanout decision) and the tracked
> `tools/guest-diag/vdisp/` guest program and its measured recipe.

Status: 2026-12-03, tree `vgpu/master @ 3cc887ac` (the 2026-12-03
master tip: host demand-paged BAR1 GMMU, verbatim GL/CE execution, the
60 FPS virtual display and same-boot OpenGL+CUDA coexistence). Tags: `[live]`
observed end to end; `[wip]` partially built; `[wall]` current blocker;
`[target]` defined success state.

## 1. Why a virtual display

The acceptance target is a stock guest application rendering through the
emulated vGPU, with the image observable without trusting the guest to
screenshot itself. On a normal desktop the last step is a physical scanout:
the X driver sets a mode on a connected display head and the GPU scans the
surface out. A virtualized GPU usually has no such head, and the project's
requirement is stronger: the presentation path must not depend on attaching
the emulated device to a host monitor, and it must not patch the guest
driver.

On a single vGPU pDevice the physical-display route also carries a specific
structural cost. A native X11 GL client needs two things at once:

* **Buffer locations** from the GLS adapter set, which require a bound
  GPU-screen/`GPUDevice` association and a real-mode primary surface.
* **An even `screens[0].modeNum`**, the shared nvClip progress word the
  client's `__glNVStateInit` tests. With an odd value the client clears its
  init bits, `BufferObjectExpandLocations` returns nothing, and every
  buffer-object allocation fails (`GL_OUT_OF_MEMORY 0x505`, a `NULL` map).

Binding the GPU screen closes/regenerates the master during `ScreenInit`,
and the screen-close path performs a raw `modeNum++` — about 0.5-0.9 s
after X starts, before any client can connect. Removing the association
keeps the word even but leaves the GLS adapter set with no render device.
With one pDevice the two requirements are mutually exclusive on the
physical-display path. The DDX also refuses a GPU screen on a pDevice that
already has a protocol screen, and VT switches only increment the counter
further. Recorded in the graphics plan as the two-path deadlock (2026-11-22).

The virtual-display route avoids the physical screen binding altogether: the
guest hands the surface (or the rendered pixels) to a presentation path that
does not own a display head. The project supports two independent halves of
that route, described below.

## 2. The guest virtual-display program `[live]`

> **Current (2026-12-03).** The measured 60 FPS path is now the host
> **zero-copy BAR1 capture** (§5.5): a read-only `mmap()` of
> `/sys/kernel/debug/vgsp/gsp-phys-bar1` de-tiles the NVA080 surface and
> encodes it with Intel VA-API, with no guest readback and no `glReadPixels`.
> The guest `sdl_cap` LD_PRELOAD sink described below is the earlier mechanism
> and remains useful for guest-side diagnostics; it is no longer the capture
> path used for the delivered videos.

The original presentation mechanism is a **guest userspace program**
that makes the real GL rendering observable without a second pDev and
without a host display round-trip. It lives in the tracked
`tools/guest-diag/vdisp/` package:

| Piece | Role |
|---|---|
| `sdl_cap.c` -> `sdl_cap.so` | LD_PRELOAD interposer on `glXSwapBuffers`. Before the real swap it calls `glFinish()` and `glReadPixels(GL_BACK)`, then streams raw RGBA frames to a FIFO. It is a **sink**, not a renderer: the pixels come from the guest NVIDIA GL driver's real back buffer for the X11 GLX drawable. |
| `win-run.sh` | Guest driver: wait for a settled boot, start the accelerated NoScanout X, apply the mode-parity gate, probe the GL object path, run the application with the capture shim, encode with `ffmpeg`. |
| `win-host.sh` | Host driver: flock-serialised cycle — module, one mdev, QEMU, guest asset push, guest gate, pull the `mp4` and logs back through the QEMU user-net upload sink. |
| `mode-even-gate.sh` | Deterministic mode-parity gate: start X on its own VT, sample the shared word, restart X once if it is odd, re-verify, then run the client with `DISPLAY` exported. |
| `globjprobe.c` | GLX gate: renderer check, non-`NULL` `glBufferData(data)`, `glMapBufferRange`, FBO completeness, non-black readback. |
| `glburn.c` | Keep-alive GLX client so the GLX screen device survives across clients. |
| `xorg.conf.guest-noscanout` | The proven accelerated headless X configuration (`UseDisplayDevice None`, `AllowEmptyInitialConfiguration`, `UseSysmemPixmapAccel False`, `Virtual 1920x1080`). |
| `guest_upload.py` / `upload_sink.py` | Guest-to-host transfer (the guest reaches the host at `10.0.2.2`). |

Properties of this route:

* **One mdev, one guest, stock driver.** No second pDevice, no guest-driver
  patch, no second VM.
* **Native rendering.** The application keeps its OpenGL renderer; the shim
  only reads the finished back buffer; the application itself renders it.
* **Source-level capture.** The sink observes the drawable the GL client
  actually rendered, not a host-side screen scrape; a capture is therefore
  evidence of the guest GL path, and the frame is checked for motion and
  colour offline.

## 3. The mode-parity gate `[live]`

The shared nvClip `screens[0].modeNum` is the client's
`__GL_DEV_MODESWITCH_TEST_COMPLETE` word. On this stack its first generation
has two writer classes in the X server process: the screen-close path does a
raw `modeNum++`, and the GLS server-device disable adds two and then sets the
low bit. A 5 ms sampler on a clean boot shows the lifecycle:

| t (s) | event |
|---|---|
| 242.850 | first X `ScreenInit`: GLS server-device enable -> **2** |
| 243.539 | first X: `+1` -> **3** (0.69 s after the enable, before GLX init) |
| 254.749 | first X killed: screen-close raw increment -> **4** |
| 254.757 | same kill: GLS server-device disable -> **7** |
| 255.108 | restarted X `ScreenInit` -> **2**, and it stays even |

The `+1` is a one-time first-generation event: it is independent of
`AutoAddGPU`/`AutoBindGPU`, of `-keeptty`, and of `-noreset`. A restarted X
does not repeat it, including when GL clients connect. The deterministic
recipe is therefore: start the accelerated NoScanout X, wait for it to
settle, sample the word, restart X once if it is odd, re-verify, and only
then start the application. `mode-even-gate.sh` encodes this.

Measured result: in the `vid1` cycle the gate read `MODE 3` on the first X,
restarted, then held **15,458/15,458 samples at `MODE 2`**, including the
whole GZDoom window. With the gate applied and the campaign module loaded,
the VBO gate is green: `glBufferData(data)` returns `err=0`,
`glMapBufferRange` returns a valid pointer, and the mapped content reads
`0xa5`. The FBO path still returns `0x8cdd` (unsupported) but no longer
blocks buffer objects.

## 4. The host vGPU display-control lane `[live]` (implemented, not selected by the stock DDX)

The X driver contains a vGPU virtual-display HAL that hands the guest's
scanout surface to the host instead of binding a physical GPU screen. It
uses two control classes:

* **`NVA083` (virtual-display head queries)** — `GET_NUM_HEADS`,
  `GET_MAX_RESOLUTION`, `GET_DEFAULT_EDID`, `IS_ACTIVE`, `IS_CONNECTED`,
  `GET_MAX_PIXELS`.
* **`NVA080` (`KEPLER_DEVICE_VGPU`)** — `VGPU_GET_CONFIG`,
  `VGPU_DISPLAY_SET_SURFACE_PROPERTIES` (head index, primary flag, memory
  handle, offset, layout, block height, pitch, format, width, height, rect,
  size) and `VGPU_DISPLAY_CLEANUP_SURFACE_PARAMS` on head teardown.

The host module implements this lane:

* `GET_CLASSLIST_V2` (`0x800292`) advertises the TU104 class list plus
  `0xA083`; `GET_VIRTUALIZATION_MODE` (`0x800289`) reports the vGPU mode; the
  `A083` queries and the `A080` config/set/cleanup controls are answered.
* A per-vgpu surface record is kept. The surface's `hMemory` is resolved
  through the RM memory-object table (sysmem only); an unresolved
  kernel-local vidheap handle still succeeds and records the metadata,
  without synthesising a physical address.
* A **pitch-linear present** copies the registered surface into the emulated
  BAR1 scanout window (default offset `0x200000`; no pixel synthesis; bounds
  64 MiB / 4096 px). Module parameters: `disp_vgpu` (enable),
  `disp_vgpu_present`, `disp_vgpu_surf_gpa` (evidence override) and
  `disp_vgpu_scanout_off`.

**Current limitation (measured).** The stock X driver's built-in virtual HAL
is selected only when the class list returned by
`NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2` (`0x800292`) advertises
`NVA083_GRID_DISPLAYLESS` (`0xA083`). The guest kernel answers that query
locally from its active TU104 class DB, not from the host's
`GET_CLASSLIST_V2` emulation. The compiled TU104 list in the guest module
does contain `0xA083` (and `0xA082`), but the active class DB is built per RM
client and the driver's GRID/displayless gate deletes `0xA083` before the DDX
queries the list. The live active class DB measured on 2026-11-29 had 44
entries, `NVA082` at index 25, and no `NVA083`; the DDX scans the returned
copy for `0xA083` at `nvidia_drv.so+0xe449d`. The host's
`GET_CLASSLIST_V2` emulation therefore never sees the query, and the stock
DDX cannot select the virtual HAL on its own. The guest-side virtual-display
program (§2) is the supported route; the host lane remains the interface for
a guest program that chooses to use the vGPU display controls directly.

### 4.1 Host-side `NVA083` class-list injection (pilot)

The host can make the stock DDX see `0xA083` without changing a guest driver
file by patching the active class DB in guest RAM during the DDX's class-list
query. Design and implementation:

* **Find the active DB.** The active class DB is an array of 8-byte
  `GPU_RESOURCE_DESC` records. Its first eight descriptors form a distinctive
  TU104 signature (including the classes whose engines are present); the
  `NVA082` descriptor is at index 25. `a083_inject.py` scans the QEMU RAM
  backing file for that signature, verifies the record is `0xA082`, and
  writes `0xA083` over it. It writes no guest file and changes no driver
  image; the guest boot is stock.
* **Inject inside the query window.** The class DB is per RM client and is
  freed when the X screen exits; a pre-X injection is lost. The host must
  catch the DDX's `0x800292` control after the X client's DB is built. Two
  triggers are implemented: a QEMU gdbstub hardware breakpoint at
  `__x64_sys_ioctl` (inspect the pt_regs argument and match the
  `NVOS54_PARAMETERS.cmd == 0x800292`), and a guest userspace `ioctl`
  interposer (`nvrm_pause.c`) that pauses on the control and waits for the
  host. The host injector runs while the guest is stopped.
* **Why the host can do this.** The class list is data, not executable code.
  Patching one record authors exactly the capability the compiled TU104 list
  already describes; the host is not adding a new class or synthesising a
  reply. The subsequent `NVA083` allocation and controls still go through
  the guest kernel's normal RM path and the host's `NVA080`/`NVA083` lane.

Measured status (2026-11-29, `r654j`/`r654l`): the active class DB is a
44-entry array of 8-byte `{externalClassId, engDesc}` records, present while
the X client's screen is alive and freed afterwards. The DDX's decision to
use the virtual HAL is **not** a plain "is `0xA083` in the list" test: the
DDX first scans the returned list for `NV04_DISPLAY_COMMON` (`0x73`, the
physical-display class) and only when it is absent does it scan the same
list for `0xA083` and allocate that class. Injecting `0xA083` alone is
therefore invisible: with `0x73` present the DDX allocates the physical
display object and the virtual path is never tried.

Two injection variants were measured end to end:

* `NVA083` in the `0x73` record's slot (carrying the display engine
  descriptor): `0x73` absent, `0xA083` present;
* `0x73` → `NVA082` and the index-25 `NVA082` → `NVA083` (so `NVA083`
  carries the `ENG_GPU` descriptor), keeping an `NVA082` entry.

In both cases the DDX received the patched reply (the list contained
`0xA083`, and the live gate scan read exactly that buffer), entered its A083
scan, and called the class allocation with `hClass = 0xA083` (the DDX
allocation helper at `nvidia_drv.so+0xf5100`). The guest kernel's RM
returned `NV_ERR_NOT_SUPPORTED` (`0x56`) for the A083 object; the request
never reached the host `GSP_RM_ALLOC` handler (no host allocation receipt).
The virtual HAL is therefore not selectable by the class-DB patch alone: the
guest driver's A083 object is only constructible for a vGPU whose
type/capability is GRID displayless, and this vGPU is not presented as one.
The remaining host-side lever is the vGPU type/config the guest sees at
boot, not the class list.

Trigger details measured on the same stack: the RM control ioctl arrives at
`__x64_sys_ioctl` as `0xc020462a` (low byte is `NV_ESC_RM_CONTROL`, `0x2a`),
not as a raw `0x2a`, and `$rdi` at the entry is a kernel `pt_regs *` whose
signed display needs unsigned masking before the `+0x68`/`+0x60`/`+0x70`
field reads. The class-list reply itself can be observed with a user-mode
read watchpoint on the params buffer: a user address cannot be read through
the gdbstub at the kernel-mode syscall stop under KPTI, but the watchpoint
fires when the DDX reads the reply in user mode.

The host `NVA080`/`NVA083` control handlers stay inert because the guest RM
never forwards an A083 control: the allocation fails first. The class-list
patch is therefore a validated *DDX-gate* experiment but not yet a present
route.

**Update 2026-11-29 17:10 — the guest is pass-through; the gate is
`_nv029353rm`.** `nvidia-smi -q` reports `Virtualization Mode: Pass-Through`:
the host sets `NV_PMC_BOOT_1.VGPU = REAL`, and the guest 570.144 build's
`os_is_grid_supported()` and `os_is_vgx_hyper()` are literal
`xor eax,eax; ret`. The guest A083 object is gated by `_nv029353rm` at guest
module base+`0x5b6350`: it returns true for `pGpu+0x620b`, a displayless
`KernelDisplay`, `pGpu+0x620c`, or the `RmForceGridDisplayless` registry
dword. `RmForceGridDisplayless=1` alone makes `RmInitAdapter` fail before
the falcon boot; it must be paired with a display-disabled host fuse. Host
levers added: `vdisp_pci_dev`/`vdisp_pci_subdev` (guest-visible PCI IDs;
`0x1e37` still inits) and `vdisp_display_fuse` (BAR0 fuse bit; 1 =
displayless). With `0x1e37` the class DB is still 44 entries, `0xA083`
absent and `0x73` at index 18. The next step is to make the gate true at
driver init and combine it with `vdisp_display_fuse=1`, so the master class
DB keeps `0xA083` and the DDX selects it naturally. The
`__x64_sys_ioctl` breakpoint's per-ioctl overhead wedges X; prefer a
user-mode read watchpoint on the class-list reply buffer, or patch the gate
before the driver's first `gpuStatePreInit`. If A083 cannot be made
constructible, the DDX per-submission present wait (`+0x92d22`) and the GR
client draw store remain the fallbacks.

## 5. Current state and walls (2026-12-03)

> **Met 2026-12-03.** A real 1080p60 virtual display now exists: the host
> demand-paged BAR1 GMMU (`kernel/bar1_mmu.c`, `bar1_mmu=1`) plus the verbatim
> GL/CE execution plane (`gsp_phys_verbatim_gl=2`, `gsp_phys_verbatim_ce=1`)
> run the guest's GL/CE verbatim, and a read-only `mmap()` of
> `gsp-phys-bar1` captures the NVA080 primary surface (`off=0x200000`, TU104
> 512 B GOB de-tile) zero-copy at 60 fps with no `glReadPixels`. Measured:
> GZDoom MAP01 at 94.23 fps mean, capture 60.00 fps, 0/1800 black frames,
> 0 tears (`vdisp13`); a same-boot showcase runs DOOM 1 E1M1 then live CUDA
> 12.8 (`showcase2`). §5.5 records the pivot; §5.1–§5.4 are the earlier
> history. The host display-control lane (§4) is still wire-correct but the
> capture path no longer depends on the DDX selecting it.

Both old blockers on the path to a captured frame are closed:

* **mode parity** is deterministic with the restarted-X gate (§3);
* **the VBO path** allocates and maps with an even word (§3);
* **the engine no longer faults on the emitted replay window**: `r1783`
  (`3b7310e1`) walks the emitted 3D window with the FIFO run grammar and cuts
  it at the last complete run boundary before any prepend. Measured: zero
  `Ch 00000001 ... Off 0x1654/0x1b34/0x2024/0x2294/0x2504/0x2774` data
  faults, zero `ILLEGAL_OPCODE`, and `GUEST GR LAUNCH OK` on the direct-GL
  launch.
* **the 4 GiB context-buffer class is gone**: `r1784` (`841b51b5`) clamps the
  seven `NV_U32_MAX` entries in the physical KGR context-buffer snapshot to 0
  before it is served (`KGR ctxbuf snapshot: clamped 7 ...`), removing the
  allocation/OOM class that killed earlier attempts.

The 2026-11-22 wall was **MME pack residency on the second direct-GL
window**, closed in the 2026-11-24/25 wave (§5.1). In the `vid2c` cycle the
first `0xbeef0100` carrier is load-only and reports
`MME-PRELUDE pack-part ir_words=1608/2805 split=1` with
`pack_done_gen=0`; the launch completes. The next carrier replays a shorter
window (178 words) with no IR continuation, and the MME latches
`esr=badf1201 pc_valid=1 pc=513 macro_addr=0xf1`. The lane is poisoned, the
hard re-arm cannot recover the context, and the launch ends in
`GR LAUNCH FAILED` timeouts. The guest's GL thread is then found spinning in
`libnvidia-glcore` (`sched_yield`), waiting for a GPU-side completion, not in
an X/GLX reply poll. The application stops at `V_Init: allocate screen` and
`glXSwapBuffers` is never reached, so the sink captures zero frames.

A/B results (all one mdev, stock guest driver):

| Arm | Result |
|---|---|
| Baseline (prelude + split pack) | Partial pack 1608/2805, second window poisons the MME (`esr=badf1201 pc=513`), no draw, no swap |
| `sema_gl_mme_prelude=0` (pack/golden off) | 0 poison, 0 wedge, 301/301 GR OK, engine stable — but no draw admission (`has_draw=0`) |
| `sema_gl_mme_partial_keep_window=0` | 0 poison/0 wedge, but 19 timeouts: the windowless pack-drain carriers themselves time out |
| `sema_gl_mme_block_cap=3968 sema_gl_mme_pack_split=0` | The >2000-word block does not start; 3 poisons, 9 re-arms, 6 park recoveries |
| `r1785` diagnostics (BLOCKVAL with the hardware's 13-bit count, emitted-block dump) | 0 bad words in every emitted block: the window grammar and the tail trim are correct; the poison is executing draw state while only 1608/2805 pack IR words are resident |

The negative result is itself useful: the window grammar is valid and the
emitted window is not malformed. The failure is the **pack drain**: the
missing pack continuation was never emitted on the next launch (the cursor
stayed at 1608, and no second `MME-PACK-EMIT` appeared).

The 2026-11-22 next steps were, in order:

1. Make the pack drain mandatory before any window: keep
   `pack_done_gen=0` launches windowless, or force the missing continuation
   onto the next launch, so the MME never executes draw state against a
   partial pack.
2. Keep the RT0 colour-target admission independent of the MME prelude so
   the prelude-off arm can still admit the draw.
3. Re-run the `vid1` recipe (`HOME=/root`, 1536x864, `sdl_cap.so` +
   `ffmpeg`) and require non-black captured frames with motion.
4. Only then treat the virtual-display path as ready for the release video.

### 5.1 The 2026-11-24/25 wave (supersedes the pack-drain steps)

The pack-residency and DS-poison class is closed on the measured lane:

* **V_Init 4 GiB wave** was the guest MEMSYS static config
  (`comprPageSize=0` -> alignment `0xFFFFFFFF`; fixed by serving the TU104
  MEMSYS static config, `2f967be9`). GZDoom then passed V_Init to MAP01.
* **The client's own MME macro body** was captured (r1793, `c2397004`) and
  the in-game fetch/admission decoded (r1794-r1806: the guest-RAM map, the
  DDX early kick/re-arm on the GL draw ring, the per-fire pack re-publish,
  the 12-bit section count, the release subchannel and CB aperture, the
  window-only replay with the pack prelude). Pack residency was root-caused
  to an over-capture (r1811/r1812, `75ec0896`), and
  `sema_gl_mme_iram_gate_break=1` (`cb95d43a`) let the client `CALL(0)`
  execute from the client body with verified IRAM and no poison.
* **Guest-RAM file layout is 2 GiB-based, not 3 GiB.** Six independent guest
  pages showed file offset = GPA - 0x80000000 for the high range; the 3 GiB
  assumption had been wrong for the whole campaign (a local,
  still-uncommitted one-line fix in `cycle-r1780.sh`).
* **State-window admission** (`sema_gl_win_state_admit`) plus the window's
  own `SET_REPORT_SEMAPHORE` apply makes the 165/258-word state windows
  replay and the real draw windows admit and retire (8-50 ms,
  `ch_rel=0xc0ffee02`, no MME poison with `sph_gs_addr=0/maps=6`).
* **Alias-of-alias + j1 (VTG) bind**: the relocation alias path and the
  surface-alias scan leave an operand already inside an alias run unchanged;
  the authored VTG SPH page binds slot j1 and is kept off the X/DDX lane.
  The synthetic `DRAW_IAB` then executes on the physical engine with zero DS
  fault (vid169: `SPH-AUTHOR already-authored src=page-vtg`,
  `SPH-SLOT1-BIND`, `MME-DRAW-IAB-SYNTH ... reloc=3/3`, `MME-EXEC-CALL
  slot=34 addr=0x265 mac=0x22`, `trap=80000000 ds_esr=80000000`, no WEDGE).
  The prior poison was a DS fault (`EN+VSA+SPH18_ERR`) from the missing
  slot-j1 bind, not an MME data fault.
* **Virtual screen 1280x720** (900 pages) makes the surface-alias build
  succeed; the earlier 1920x1080 surface (2025 pages) exhausted the
  32-rebuild scratch budget.

### 5.2 The 2026-11-26 → 11-29 wave (supersedes the store/completion steps)

The synthetic store hunt was closed by elimination: pass-through constant
banks, the VTG stage body, a position-only vertex shader, the vertex
layout/attribute bind and the GS/TCS stage were each tested and exonerated,
and the anchored synthetic `DRAW_IAB` retires with zero fragments (`0/900`
FBO pages; the 2-page red sliver was the synthetic clear). The synthetic
white-colour store was falsified, and the client's own draw path was shown to
fault in its program page (`FAULT-CAP ... prog_va=0x1e8200/0x1e0200 ...
fault_et=0xd`, Illegal Instruction Encoding) while the engine does dispatch
client shaders. An EGL offscreen path gives a real NVIDIA EGL 4.6 context
without SDL/GLX window creation, but its shim FBO readback is still black.

On the era stack — guest kernel 6.8.0-149, the 3 GiB guest-RAM split and the
source-rebuilt vid76 module — the client pipeline stores again:
`MME-PACK-REARM` x5, `SHADOW-VTG` x14, zero FAULT-CAP/Class Error and 209
`GUEST-WIT` guest-page stores. The module source now exports read-only
`gsp-phys-surf-map` and `gsp-phys-surf` debugfs files for the resolved
big-surface alias pages, so the host can sample the scene surface with no
guest/GPU readback; a host dump of that 1502-page 1552x991 surface after a
synced EGL run is noise only, so the 209 stored guest pages are not the
visible scene.

The remaining wall is the **GLX X11 window map/present**: on both
151-rebuilt modules the X server stalls in the DDX GPU-channel wait
(`Wait for channel idle timed out`; the `0xbfef0002` nvPush notifier class
0x3e/0x40, raw slot 19/27/77) and GZDoom hangs at `Creating window [640x480]`,
while GL context probes that do not map a visible window still pass.
`sdl_cap`/x11grab produce zero bytes. A fresh 2026-11-29 cycle with the
committed DDX completion mirror enabled (`sema_ddx_xring=1`,
`sema_ddx_get_mirror=1`) left the present wait unchanged: `xwd -root` still
hung, a restarted X still failed `glxinfo`, and `globjprobe` still reported
`WINDOW nonblack=0`. The X DDX head decode ran
(`sema-ddx: head-decode MISS h=0x1000013`), but no mirror-driven progress was
observable; the mirror is not the gate.

The class-list gate (§4.1) is now the best-understood path to the stock DDX
virtual HAL: with `0x73` removed and `0xA083` injected the DDX scans and
allocates A083, but the guest RM returns `NV_ERR_NOT_SUPPORTED` and never
forwards an A08x control. The next host-side lever is the vGPU type/config
the guest sees (GRID displayless capability), not the class list.

Next steps:

1. Make the guest see a GRID displayless vGPU type/capability at boot (host
   vGPU config/type path), so the guest RM's A083 object is constructible;
   then re-run the class-list injection and gate on host `0xA083` controls
   (`GET_NUM_HEADS`, `SET_SURFACE`) and a non-black frame.
2. In parallel, implement the DDX per-submission completion fix (the wait
   chases a per-submission target; one-shot GET pokes do not satisfy it).
3. If the window path is green, capture 60 fps of the X desktop + GZDoom
   window and upload the checksum-verified video.

### 5.3 The 2026-11-29 18:05 wave: A083 allocation reached; the DDX virtual gate is three-stage; VF state is the wall

A083 is no longer deleted. Patching the guest module's A083 gate
(`_nv029353rm`, module base + `0x5b6350`) to `mov eax,1; ret` **before the
module init runs** makes the master class DB keep A083, and the stock X
driver's A083 allocation then completes with `NV_OK`:

* The patch is applied with a QEMU gdbstub hardware breakpoint on
  `do_init_module`, filtered to `mod.name == "nvidia"`. At that stop the
  module's `mem[0].base` gives the text base and the gate is overwritten
  before `gpuStatePreInit` can delete A083. Tool:
  `tools/guest-diag/vdisp/gate-init.gdb`.
* With `vdisp_display_fuse=1` the same class DB has no `0x73`; with
  `UseDisplayDevice "None"` the DDX never selects the virtual subsystem
  (the driver itself contains "UseDisplayDevice \"None\" is not supported
  with virtual display"). Removing that option lets the virtual setup run.
* Removing `0x73` and keeping A083 in the DDX's reply gives a 36-class reply
  (`has73=0 hasA083=1`). An `LD_PRELOAD` observer/injector for the RM
  class-list control and the A08x controls
  (`tools/guest-diag/vdisp/nvrm_clslog.c`) records it and can replace the
  `0x73` record at the DDX boundary for A/B runs. The A083 allocation ioctl
  then returns rc=0 (`ALLOCLOG hClass=0xa083 rc=0`).

The DDX virtual gate has three stages after the class scan:

1. NV2081 BINAPI `0x20810103` (paramsSize=1) asks for a virtual-display
   support byte. The host generic control path answered zero, so the DDX
   abandoned the virtual HAL before the mode query. The host now answers
   one (`095cdd54`).
2. NV0080 `0x800289` GET_VIRTUALIZATION_MODE. The guest answers **NMOS (1)**
   because the GPU is passthrough (`pGpu+0x4486`), not VF. The handler's NMOS
   immediate is at module base + `0x5b1471` (one byte, `1 → 2`); with that
   change the guest itself reports VGX (2), including its internal setup
   callers.
3. The DDX then allocates the A080 vGPU device handle and exercises the
   virtual console setup. Measured result with mode VGX:
   `NVA080_CTRL_CMD_VGPU_DISPLAY_CLEANUP_SURFACE failed on vGPU`,
   `Console VNC clean up failed while destroying!`, and
   `Failed to select a display subsystem`; X exits with no screen.

Forcing the guest's `IS_VIRTUAL` byte (`pGpu+0xd48`) to one at the mode query
is fatal without a vGPU object: the guest panics in `_nv057431rm` (NULL
dereference) from the NVIDIA ISR. With the display fuse on and the virtual
path active the guest also panicked in `free_swap_cache` (RCU callback on a
bad page). The virtual display subsystem therefore needs a real vGPU/VF
object model, not only the A083 gate.

Measured A/B summary (same host, one mdev, stock guest 570.144):

| Arm | Class reply | A083 alloc | Mode | Result |
|---|---|---|---|---|
| fuse=1, gate unpatched | 35, no `0x73`, no A083 | not attempted | NMOS | NoScanout/physical |
| fuse=1, gate patched, `UseDisplayDevice None` | 36, A083 | rc=0 | NMOS | physical path, `WINDOW nonblack=0` |
| fuse=1, gate patched, no `None` | 36, A083 | rc=0 | NMOS | NoScanout fallback |
| + BINAPI support 1 + mode rewrite 2 | 36, A083 | rc=0 | VGX (rewritten) | virtual setup fails at A080 cleanup; no screen |
| + guest mode immediate `1 → 2` | 36, A083 | rc=0 | VGX (native) | same A080 failure |
| + `IS_VIRTUAL` forced | 36, A083 | rc=0 | VGX | guest panic in `_nv057431rm` |

Next: either build the guest-visible vGPU/VF object model, or return to the
physical NoScanout path and fix the GR draw admission/present wait so the FBO
clear is no longer black. Do not force `IS_VIRTUAL` without the object.

### 5.4 The 2026-11-29 18:40 wave: the A080 virtual console is fixed; the
host receives and can capture the guest X surface; the GL draw store is the
remaining video wall

The A080 failure in §5.3 was not the console cleanup: it was the missing
BINAPI replies that make the driver allocate the A080 device handle at all.
The 570.144 X driver's `nvInitDispHalVirtual()` does **not** query the A083
class for its head parameters. It asks:

* NV2081 BINAPI `0x20810105` for `{numHeads, maxNumHeads, maxPixels,
  per-head max resolution}`;
* NV2081 BINAPI `0x20810108` for the licensable-features blob. **Reply byte
  0 is the driver's `nvIsVgpu()` flag**; with it zero the driver skips
  `AllocVgpuDeviceHandle()`, later issues the surface cleanup on a null
  handle, and prints the `NVA080 ... CLEANUP_SURFACE failed` /
  `Failed to select a display subsystem` pair;
* NV2081 BINAPI `0x20810109` for the FRL/interrupt-optimization config.

The host now answers `0x20810105` with one 1920x1080 head, `0x20810108` with
`reply[0] = 1` (isVgpu) and zero license features, and `0x20810109` with
zeros. The A080 `KEPLER_DEVICE_VGPU` constructor
(`vgpuapiConstruct_IMPL`, guest module `_nv057435rm` at base+`0xf7f10`)
still tests `IS_VIRTUAL(pGpu)` and returns `NV_ERR_NOT_SUPPORTED` on this
pass-through guest. Only construct/destruct test that flag; the A080 control
handlers do not. The boot gate script (`gate-init.gdb`) therefore also NOPs
the two-byte conditional at base+`0xf7f2e` (`74 29` → `90 90`) before module
init, alongside the A083 gate. This is a runtime guest-RAM injection, not a
guest driver change; forcing `pGpu->isVirtual` itself remains forbidden (it
panics).

Measured with the stock 570.144 guest on one mdev (`vdisp_display_fuse=1`,
A083 gate + VGPUAPI constructor patch, class reply 36 with A083 and no
`0x73`, mode rewritten to VGX at the DDX boundary):

1. `ALLOCLOG hClass=0xa080 rc=0`; the driver allocates the A080 device
   handle and no longer logs the allocation failure.
2. The A080 controls reach the guest RM in order: `0xa0800301` GET_CONFIG,
   then `0xa0800103` SET_SURFACE_PROPERTIES with
   `head=0 primary=1 hMemory=0xcaf00006 off=0x200000 type=0 blk=4
   pitch=7680 fmt=0xcf 1920x1080`.
3. The guest kernel's `vgpuapiCtrlCmdVgpuDisplaySetSurfaceProperties_IMPL`
   resolves the X pixmap to a vGPU frame-buffer offset and forwards it as
   `NV_VGPU_MSG_FUNCTION_SET_SURFACE_PROPERTIES` (RPC function 45). The host
   handles that RPC, records the surface, and exposes it at
   `/sys/kernel/debug/vgsp-disp/surface`
   (`head=0 ... fb_offset=0x200000 layout=0 blk=4 pitch=7680 fmt=0xcf
   w=1920 h=1080 rect=1920x1080`). The emulated vGPU frame buffer is the BAR1
   shadow, so the surface is readable through `gsp-phys-bar1` at that offset
   and decodes as blocklinear (block height 16 GOBs).
4. With the X server's 2D acceleration disabled (`Option "Accel" "false"`,
   software fb) the xfce desktop is drawn into that surface; a host 30 fps
   capture of the BAR1 shadow decodes a 1920x1080 desktop frame that is 100%
   non-black (evidence
   `backups/evidence-20261122-vdisp/r76v2-vgpu-display/`). With 2D
   acceleration enabled the X server uses the DDX 2D engine, whose
   per-submission present wait is still the campaign wall, and `Accel false`
   removes the GLX extension (the NVIDIA GLX server module refuses a screen
   with acceleration disabled), so this desktop path cannot run GZDoom.

Remaining wall for the video: the client GL draw store and the DDX
per-submission present wait (§5.2/§5.3). The A080 virtual console itself is
no longer the blocker: the host has the guest X surface and can present /
capture it; what it does not yet have is non-black guest GL content in that
surface.


### 5.5 The 2026-12-03 pivot: BAR1 GMMU + verbatim execution + zero-copy BAR1 capture = a real 1080p60 virtual display

The 11-29 plan was to make the GLX X11 window map/present work through the DDX.
The 12-03 wave sidestepped it: the host runs the guest's own GL and CE
submissions verbatim on a host-owned BAR1 page table and captures the guest's
virtual-display surface straight out of BAR1.

* **Host demand-paged BAR1 GMMU** (`kernel/bar1_mmu.c`, `bar1_mmu=1`): a
  `BAR3`/`PDB3` latch, the Turing `VER2` walk and an `MMU_INVALIDATE` zap
  translate the guest's BAR1 window on demand; the `DUAL_PDE_BIG` shift-8
  defect was fixed. This removes the black-pixel / Xorg `seq=17` SPH-error
  class (`ESR 0x405840=0xa2040800`): zero SPH errors, zero GPU faults.
* **Verbatim GL/CE execution** (`gsp_phys_verbatim_gl=2`,
  `gsp_phys_verbatim_ce=1`): the guest's GL draws and copies execute on the
  physical engines as submitted. `mode=2` promotes the Xorg `0x1000014` draw
  directly; the CE lane runs the guest's copies. No guest driver change.
* **Zero-copy capture**: `/sys/kernel/debug/vgsp/gsp-phys-bar1` is exported
  for read-only `mmap()` (`e8a2fa52`, `75503a65`). A host tool maps the NVA080
  surface (`off=0x200000`, `layout=0`, `blk=4`, `pitch=7680`, `fmt=0xcf`,
  `1920x1080`, `raw_size=0x870000`), de-tiles the TU104 512 B GOB blocks, and
  feeds Intel VA-API `h264_vaapi` on an isolated core. There is no
  `glReadPixels` and no guest readback.
* **Frame-rate recovery** (`3cad7fa5`, `9268b57a`): idle async-CE lanes no
  longer scan 512 MiB of BAR1 every 25 ms under `verbatim_lock` (which
  quantized `wait_us` by 12–55 ms), and the verbatim-busy hold for
  `svc_rebuild`/`svc_apply_sweep_slice`/`svc_userd_ddx_reprobe` is widened
  from 100 ms to 2000 ms (removing 65–247 ms stutters and a 2.38 s
  mid-video `rebuild` freeze).
* **Same-boot OpenGL + CUDA 12.8**: the UVM SYSMEM semaphore pool and CE-pool
  pushes are isolated from the Xorg GPU-VA overlap (`774c7346`), CUDA
  channel-pool USERD/autopin/CE-stride are fixed under `bar1_mmu` (`37176549`),
  BINAPI `0x20810109` reports licensed state 5 (`bb700705`), and dirty recycled
  VRAM `GP_GET`/shifted CE rings are handled (`c3a78b82`).

Measured (`vdisp13`, `3cc887ac`): GZDoom MAP01 on a 1920×1080 XFCE desktop at
**94.23 fps mean** (`p50=9 ms`, `p95=16 ms`, 98.2% of intervals <20 ms); host
capture 1800 frames in 29.998 s = **60.00 fps**, 0 overruns, `mean_work=2.99
ms`, **0/1800 black frames**, 0 tears, 1736/1800 unique. `showcase2` adds stock
driver info + DOOM 1 E1M1 (75.2 fps active) + live post-Doom CUDA 12.8
(`victory_mail rc=0`, 61 s, `STATUS OK`) on one boot: 7380 frames, 59.99 fps,
0/7380 black. `coexist5` is the CUDA acceptance pass
(`pass assertions=6 failed=0`). Both 1080p60 videos and driver tarballs are
uploaded and full-decode verified.


## 6. How to run it

Host (clean host: `vgsp` unloaded, no QEMU, no mdev):

```sh
bash tools/guest-diag/vdisp/win-host.sh <tag>
```

That command runs the flock-serialised cycle (module + one mdev + QEMU),
pushes the guest package, applies the mode-parity gate, runs the GL object
probe and then the application with the capture shim, and pulls the evidence
back. The guest-side recipe (already encoded in `mode-even-gate.sh`) is:

```sh
# guest, as root, after a settled boot (uptime >= 240 s)
/tmp/mode-even-gate.sh <tag> /tmp/globjprobe
```

Build the guest-side binaries:

```sh
cc -O2 -o globjprobe globjprobe.c -lGL -lX11
cc -O2 -o glburn    glburn.c    -lGL -lX11
cc -shared -fPIC -O2 -o sdl_cap.so sdl_cap.c -lX11 -lGL -ldl
```

For the 2026-12-03 measured path (zero-copy BAR1 capture), a host reader maps
`/sys/kernel/debug/vgsp/gsp-phys-bar1` read-only, de-tiles the NVA080 surface
(TU104 512 B GOB) and feeds Intel VA-API `h264_vaapi`; see
[`Graphics-Execution.md`](Graphics-Execution.md) §71 for the mechanism and the
measured runs.

### 6.1 Host display target (`graphical.target`, prepared 2026-12-03)

The host can run GNOME/GDM on the Intel iGPU while the NVIDIA GPU stays free
(`0 MiB`) for `vgsp`. Preparation is applied and verified, but the switch
takes effect only on the next boot, which needs explicit human approval
(`AGENTS.md` reboot-approval HardRule):

* `systemctl set-default graphical.target`; `gpu-manager.service` masked;
  `/etc/X11/xorg.conf.d/10-intel-only.conf` binds host Xorg to Intel
  (`AutoAddGPU false`, `Driver "modesetting"`, `BusID "PCI:0:2:0"`).
* A live 4 s Intel-only Xorg check bound `card1`/`i915`, enabled glamor on the
  Intel UHD, logged `0` `(EE)`, and kept `nvidia-smi` at `0 MiB`.
* Known blocker before the Looking Glass step: the host
  `looking-glass-client` binary is broken on Ubuntu 24.04
  (`libbfd-2.38-system.so => not found`) and must be rebuilt.
* Read-only checker: `scripts/looking_glass_readiness.sh` (reports
  `not ready` only because KVMFR is absent while idle).

## 7. What is not claimed

* **Historic (2026-11-29).** At that point no vGPU-rendered video existed: the
  mode-parity, VBO and engine-fault gates were green and the era stack
  reproduced 209 guest-page stores, but the host-read scene surface was noise,
  the synthetic draw stored zero fragments, and the GLX X11 window map/present
  stalled in the DDX GPU-channel wait, so `sdl_cap` produced zero frames and
  `mp4=0` in every cycle.
* **2026-12-03, claimed:** a real 1080p60 virtual display now exists (§5.5) —
  GZDoom MAP01 94.23 fps mean, capture 60.00 fps with 0/1800 black frames
  (`vdisp13`), and a same-boot stock-driver + DOOM 1 E1M1 + post-Doom CUDA 12.8
  showcase (`showcase2`). Both videos and driver tarballs are full-decode
  verified. This is a measurement of the named runs on the reference RTX 2080
  SUPER / TU104 / stock 570.144.
* **Still not claimed:** multi-tenant presents (two VMs, two mdevs, non-black
  frames in both), an every-boot graphics acceptance campaign, other hardware,
  and any guest-visible present-latency number. The capture path is a host read
  of the BAR1 scanout surface; it does not by itself prove guest-visible
  present latency.
* The host `NVA080`/`NVA083` display-control lane is **implemented and
  wire-correct**, but the stock DDX does not select its virtual HAL on the
  stock guest kernel's class list. The 12-03 capture path does not depend on
  the DDX selecting it.

### 7.1 Mode parity is the GL-client gate (2026-11-29) — history, superseded 2026-12-03

> The observations in §7.1 and §7.2 are the 11-29 record and are kept for
> the audit trail. The 12-03 pivot (§5.5) makes the A080 surface change and
> be captured: real GZDoom and DOOM 1 frames present at 60 fps. Read §7.1/§7.2
> as what was true before the BAR1 GMMU + verbatim plane.

The first X server of a boot settles the shared `nvClip screens[0].modeNum`
at an **odd** value; a restarted X server settles it **even**. The parity is
the GL client's mode-switch-complete bit, and it gates object creation before
any host GR work:

| `modeNum` | `glBufferData` | `glMapBufferRange` | FBO | GL client channel and setup push |
|---|---|---|---|---|
| odd (3) | `0x505` | `NULL` | `0x8cdd` | never allocated/captured |
| even (2) | `err=0` | valid, mapped `0xa5` | `complete=1` | channel + full 59 KB context push captured |

With even parity the sweep captures the full MME program (`ir_words=3198
sa=54 covered=55`), the GL windows are admitted and launched, and the A080
surface becomes non-black. Bring-up therefore samples `/tmp/guest_mode.sh`
after X start and restarts X once when the word is odd
(`tools/guest-diag/vdisp/mode-even-gate.sh`).

The non-black content is **not** a rendered frame: the surface at BAR1
`0x200000` holds the GL client's own shader/context code (SASS words), and
the physical GR block is never fetched (`GFX-FETCH ... GP_GET-frozen`,
`ch_rel` software-authored). A whole-vidmem hash bracket shows zero A080
surface pages change across a glxgears run, and the raw surface bytes are
byte-identical before and after it. The earlier "the engine writes non-black
pixels" reading was a mis-attribution of the client's context upload (the
code VA resolves into the same FB range as the display surface). See §7.2.

Two host fixes made the lane observable and repeatable: the X/DDX
`0x1000014` 3D-replay channel is now in the DDX skip family (it used to hold
the single GR slot for the full 15 s ladder between GL windows), and the
surface alias now survives rebuilds (pool-boundary skip, dummy tail, alias
range guard, bounded failures). On the alias path `GR-PHASE ... wrote` counts
the tracked bounce pages and is 0; the store witness must be a byte/hash
scan of the BAR1 surface.

### 7.2 Correction: the GL launch does not fetch a block yet (2026-11-29) — history, superseded 2026-12-03

A targeted re-measurement of the §7.1 result on a fresh boot corrects it:

* `VIDMEM-BRACKET launch changed=0/65536` (whole 256 MiB BAR1 page hash)
  across the GL launches, and the 8.29 MiB A080 surface (`1920x1080`, BAR1
  `0x200000`) hashes to the same value before and after a 25 s glxgears run.
* The surface bytes are MME/SASS instructions from offset 0, not pixels.
  `walk_probe` resolves the client code VA `0x121201000` into the **same FB
  range** as the display surface (`pa=0x26c000`, inside
  `0x200000..0xa0e000`); the guest's GL context allocation and the external
  display surface overlap.
* In the measured boot the packed MME program stayed partial
  (`ir_words=1335/3198`) and every draw window was dropped
  (`MME-PACK-GATE ... dropped`), so the draw block was not emitted and the
  fetch froze (`FETCH-WIT ... GP_GET-frozen`, `GFX-FETCH ...
  (outside-block)`); the release was authored in software. In an earlier
  boot whose pack completed, one launch retired fast (`ch_rel` written in
  53 ms) and the surface still stayed byte-identical. A completed pack and
  an executed release are therefore necessary but not sufficient.
* The MME PC sits at the first stalled instruction of the client's packed
  setup body (`pc=931`); replacing that instruction with the packed end-noop
  terminator (`sema_gl_mme_park_pc=931`) changes the IR shown in `MME-REGS`
  but does not make the launch fetch or retire.
* Consequence: the "scrambled store" in the previous entry was not a store
  at all. The ordered next defects are (1) make the GR channel fetch and
  retire its block, (2) keep the pack complete long enough to emit the draw
  window, and (3) separate the guest GL context allocations from the
  external display-surface FB range. Only then can the draw target
  layout/format and the draw program be judged.

## 8. Related pages

* [`Graphics-Execution.md`](Graphics-Execution.md) — the 3D execution lanes,
  including the display engine that serves the guest's modeset push buffers.
* [`OpenGL.md`](OpenGL.md) — the guest OpenGL stack and the X/GLX speed wall.
* [`Project-Status.md`](Project-Status.md) — the dated project state.
* [`Project-Plan.md`](Project-Plan.md) — the graphics phase and its gates.
* [`Physical-GPU-Backend.md`](Physical-GPU-Backend.md) — how guest work
  reaches the physical GPU.
* [`Host-Module.md`](Host-Module.md) — where the display-control lane and the
  emulated scanout window live.
