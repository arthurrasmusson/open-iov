# The Execution Frontier

> **What this page is.** The state of guest-facing execution: the chain that
> must fire for a stock guest CUDA kernel to run on the physical GPU, what has
> been proven about it, how we know, and where the leading edge is now. The
> chain fires end to end: verified guest CUDA clients execute on the physical
> GPU and wake up correctly; the leading edge is now breadth and hardening. A
> **parallel graphics frontier** (OpenGL/Vulkan execution) shares the same
> submission machinery at a different execution layer —
> [`Graphics-Execution.md`](Graphics-Execution.md),
> [`OpenGL.md`](OpenGL.md), [`Vulkan.md`](Vulkan.md). It
> is evidence-led: every statement carries a live observation, a
> decompilation finding, or a clearly labelled theory. Condensed from
> [`../docs/04-implementation/03-execution-frontier.md`](../docs/04-implementation/03-execution-frontier.md);
> the docs tree wins on disagreement.

Status: 2026-12-03, tree `vgpu/master @ 3cc887ac` (the 2026-12-03
master tip: host demand-paged BAR1 GMMU, verbatim GL/CE execution, the
60 FPS virtual display and same-boot OpenGL+CUDA coexistence). Tags: `[live]` observed; `[wip]` partial; `[wall]` current blocker; theories
are labelled as such.

## 1. The chain that should fire

A guest CUDA launch becomes a **method stream** in a push buffer, referenced
by a **GPFIFO ring entry**, announced by a **doorbell**. The host emulation
decodes it and forwards an equivalent method stream to a real channel owned by
the module's resource-manager session. The hardware **front-end** fetches and
executes the methods, the launch descriptor (**QMD**) is materialised and read
by the **GR engine**, the grid is dispatched to the SMs, and completion is
published as **semaphores** the guest waits on.

```text
guest: builds launch + method stream
       GPFIFO entry + doorbell
   -> host: doorbell trap, decode, rebuild forward stream,
            prewrite QMD, ring/USERD, doorbell
   -> front-end: fetch GPFIFO entry (ring cursor advances)
   -> front-end: execute methods (object bind, cache ops, report sem)
   -> front-end: install inline QMD into the descriptor buffer
   -> GR engine: read QMD through the channel's page tables
   -> context switch loads the channel context (FECS/ucode)
   -> GR: dispatch grid to the SMs
   -> engine authors release semaphore + channel semaphore
   -> host polls release, relays to guest; CUDA wakes
```

| # | Stage | State |
|---|---|---|
| 1 | Guest builds launch + method stream | `[live]` observed (stock driver, unmodified) |
| 2 | GPFIFO entry + doorbell | `[live]` observed |
| 3 | Host decode + forward stream + QMD prewrite + ring/USERD | `[live]` observed |
| 4 | Front-end fetches the ring entry | `[live]` observed (ring cursor advances) |
| 5 | Front-end executes methods | `[live]` observed (object bind, cache ops, report semaphore) |
| 6 | **Inline-QMD install** (descriptor materialised) | `[live]` observed |
| 7 | **Engine reads the QMD** | `[live]` observed |
| 8 | Context switch loads the channel context | `[live]` context validity at dispatch is ruled in |
| 9 | GR dispatches the grid to the SMs | `[live]` observed (the guest's results verify) |
| 10 | Engine authors release + channel semaphore | `[live]` engine-authored releases relay to the guest |
| 11 | Host relays completion; guest wakes | `[live]` the guest's synchronisation waits resolve |

**One-line summary:** the whole chain is live; the leading edge is now breadth
and hardening — the large-buffer staged-transfer class, reproducibility across
boots, and per-guest execution isolation.

## 2. Where the leading edge is

A stock, unmodified guest CUDA program executes its kernels on the physical
GPU and verifies its results. On fresh boots the vector-add client
(`victory_mail`) prints `VADD n=32768 bad=0` + `STATUS OK`, the
matrix-multiply client (`victory_matmul`) prints `MATMUL n=256 bad=0` +
`STATUS OK`, and a transformer kernel prints `dh=256 seq=64 bad=0`,
`FFN4 layers=4 bad=0` + `STATUS OK`. The executing engine is the physical GPU
under the module's own real GSP-RM session; the host CUDA bridge is not part
of this path. Engine-authored completions relay to the guest and its
synchronisation waits resolve.

On 2026-11-19 the acceptance battery gate **closed** (round 59): two
consecutive clean-boot `guest-accept --cuda` runs printed `MAIL` correct,
`VADD n=32768 bad=0` and `STATUS OK` (r59d/e), and the live `t/03` lane is
green (`artifacts/acceptance/20261119T225057Z`: `# cuda: 4 assertions, 0
failed`, `GUEST_ACCEPT_RESULT pass`; `EXPECT_CUDA_BATTERY=closed`). The gate
was re-proven in r63 (two consecutive clean-boot t/03 greens) and in later
rounds (r67d, r68b-t03). The latest full acceptance run (2026-11-20 19:49Z)
is red on the known UVM/GR-wait lottery (`victory_mail rc=1`, 205 s), so the
gate is not yet every-boot green. The wall was crossed by a sequence of bounded
root causes, not one change: the CE rings resolved from content
(`36cbfe66`), the channel-VAS tracker wrap (`47c849a0`), GR ring pairing
(`3be286ac`), the CE pool layout (`d7d2164e`), the GR ctx-init semaphores
(`e462ab74`), CE pool ordinal pairing (`5369dbf8`), the client's payload-2 CE
push (`443dc9c8`), the GR ctx-init payload 2 (`eb386166`), dropping the
host-path SW methods from the init preamble after the
`SET_VALID_SPAN_OVERFLOW_AREA` trio was found to reset FECS (`41c97e61`),
the inline re-rooter program-page fix (`951790a3`), the pa=0 fill/relocate
fix (`f384a1dc`), the compute-lane inline-retarget gate (`335c05b0`), and a
launch-lottery retry plus a CE-init UBSAN fix (`8566a61f`). The TSG
engine-inheritance checkpoint (`5b23a983`) was falsified by two clean boots
and reverted (`b26452fb`).

The leading edge has moved from the launch chain itself — it fires and its
battery gate is closed — to breadth and hardening around it:

* **The staged-transfer class.** Multi-megabyte transfers between guest memory
  and device memory are under repair: some large multi-chunk clients still
  mis-verify, with the failure modes proven (a release applied before the op
  it owes, a ledger-vs-writer page divergence, and a readback racing a
  writeback).
* **Reproducibility across boots.** Two defects landed and were fixed: the
  boot-poisoning defect (under the driver's status-queue mode the emulation
  read the wrong queue cursor, so under load the reply ring could
  desynchronise and the first CUDA client would fail) and a ring-block
  ownership defect that could stall the first client after a reboot. Green
  clients reproduce across fresh boots; a formal every-boot campaign remains.
* **Per-guest execution isolation.** Multiple mediated devices with different
  emulated VRAM sizes and multiple guests already coexist at the device level
  (two guests demonstrated); per-guest execution isolation for multiple
  simultaneous CUDA guests is in progress.

### A parallel frontier: 3D graphics

> **Met 2026-12-03.** The graphics frontier now produces a real 1080p60
> virtual display: GZDoom MAP01 at 94.23 fps mean, captured at 60.00 fps with
> 0/1800 black frames, and OpenGL 4.6 + CUDA 12.8 coexist in one boot. The
> mechanism is the host demand-paged BAR1 GMMU + verbatim GL/CE execution
> plane with zero-copy BAR1 capture
> ([`Graphics-Execution.md`](Graphics-Execution.md) §71). The text below is
> the pre-pivot history.

Graphics execution shares this page's submission and completion machinery but
runs a different engine workload. The display and GL stacks now run end to
end in the guest: the emulated display engine serves the modeset push buffers,
nvidia-modeset/NvKms registers (`/dev/dri`), X settles, and the stock NVIDIA
GLX path brings up on a good boot (`glxinfo -B` OpenGL 4.6.0 direct; the old
direct-GL stack measured 0.255 FPS in `glxgears`, r64-r72). The X
DDX waits are fixed and its 3D
replay executes; the **first non-black GPU-rendered output** landed: a
pbuffer probe returns `pixel=ff0000ff`, the off-screen path produced 500/500
non-black 640x480 frames per run and captured videos (45.4 s on 2026-11-11, a
50 s capture on 2026-11-12), and GZDoom reaches `V_Init: allocate screen`
with its GL 4.6.0 context when the shared nvClip `modeNum` is even. The X
side of the path was hardened in the 11-12/11-13 wave (DDX idle-DMA/ScreenInit,
USERD-latch, re-probe, kernel-mode spin and flip-event walls closed; X green
for more than 10 minutes), captured GL sections now execute on the engine, and
the direct-GL submission is fully decoded: no client push carries a
method-grammar draw header — the work is macro-driven (data-block blobs plus
small state pushes invoking MME macros) — and the recycled pushes are now
recovered, so the client's draw-state push opens a `C597` section, captures,
and reaches the engine with the golden MME overlay. The MME chain then
advanced from the multi-part gate to **draw-macro execution**: multi-frame
keep-windows land, the part-launch poison is eliminated (the client's own
`SET_REPORT_SEMAPHORE`/`SET_NOTIFY` writes to remapped client VAs were the
real fault; they are redirected to a mapped scratch slot), the 2799-word pack
completes (2799/2799), the first `MME-PACK-REARM` fires, the fixed-CB region
is aliased, and `DRAW_IAB` (`mac=0x22`) runs with the SPH-BIND prelude intact
(84 words) and the DS stage VAs populated. The **DS stage-0/1 image is now
authored and live**: a VTG SPH at `family+0x900` (`SPH-AUTHOR`, first word
`020a0481`) is what both vertex slots fetch (`DS-IMAGE st0=st1=020a0481
code=ff007321`), the window's own later slot-1 bind is rewritten to it, and
the DS value fell `0x86040626 -> 0x84000420` (reproduced on two boots). The
release path is now host-deterministic when the pack completes: the
saved-window release carrier snapshots the held window and re-submits it with
the calls released once the pack is resident (c772 end to end: save 240/68 ->
fire -> synthetic `GR LAUNCH 0x6d6d6500` -> `MME-PACK-REARM` -> DS
`0x84000420`), and the held-CALL census plus the SA[34] golden fill prove the
`DRAW_IAB` call and its target are present (`MME-CALL-TARGET slot=34
method=0x3910 client=0x265 golden=0x265 used=0x265`). What was missing then was
**window/screen pixels through the NVIDIA path** (now delivered 2026-12-03:
the host demand-paged BAR1 GMMU + verbatim GL/CE plane, with GZDoom MAP01 at
94.23 fps captured at 60.00 fps and 0/1800 black frames). The draw macro executes end
to end (c788 ran `DRAW_IAB` (`mac=0x22`) on a released held window after the
`MME-DRAW-MOVE` reorder; TCS-off, `45dbcdcd`, clears the DS latch; a synthetic
full-RT viewport, `dab4a02c`, and a chained release, `3481e62d`, complete the
replay; the body decodes with the public Mesa MME toolchain as 8 draws of 3
vertices), and the **11-16 wave proved the host-side chain deterministic end
to end**: the real frame pushes are admitted (persisted colour-target bind,
draw markers inside counted runs, a 14.8-thousand-word window replayed as 40
chunks, a 128-slot candidate ring), the beef draw lane latches a **clean DS**
(`DS-FAST2 ... ds_after=80000000`, c963) at the live-derived GS attribute map,
capture-less boots get a **golden 2799-word MME pack**, and
`MME-CALL-HOLD -> MME-CARRY-SAVE -> MME-CARRY-FIRE -> MME-PACK-REARM ->
MME-SA-REARM` fires with the prelude latch kept across the channel recycle.
The **late-11-16 wave crossed the guest submission gap**: an offscreen SDL
EGL/GBM shim gives GZDoom a real NVIDIA GL context without Xorg/DDX
(`GL_RENDERER: NVIDIA GeForce RTX 2080 SUPER/PCIe/SSE2`, `GL_VERSION: 4.6.0
NVIDIA 570.144`), and the real draw window surfaced — 12068 B
at push `0x402f9d8`, an op=4 IMMD `CALL(0)` to method `0x3800` (`imm=0xd48`)
plus slots 44/57/58 (`0x3960/0x39c8/0x39d0`), with no `0x3910/0x3914` and no
colour-target bind of its own. Recognition covers the real marker, admission
happens on the marker even without a bind, the CALL-bearing chunk is forced
first and every chunk replays verbatim. `CALL(0)` no longer wedges: the
immediate is resolved as an IR address through client SA[0] (then golden)
and a not-resident call is elided to a NOP; c1026/c1027 entered the captured
macro without trapping and c1027 produced the first DS with real stage data
(`DS-FAST2 ds_after=83044206 stage=015e0900,015e0a00,015c0400`). The
**GL pixel gate closed on 2026-11-18** (`b5a68b9a`) without that
per-draw macro body: the first clear/CALL(0)-bearing window is archived and
replayed, the engine's clear stores red on the guest surface, and the client's
CE readback follows the copy's source VA with a generation-pinned snapshot
and a fence delivered with the copy (the measured ~11 s wait fell to
2.3-7.2 ms). Two consecutive boots read `GL_FRAME nonblack=291840
px0=(255,0,0)`, live `t/04` was green on that proof, and
`EXPECT_GL_PIXELS=closed` remains set (re-confirmed by the r62b two-boot
proof; the latest full run is red on the readback pin/copy race); the
proof frame is `r23j-artifact/`. At that point what remained was the **X/GLX
frame rate** (0.255 FPS; the PBDMA fetch and release are proven, the draw
still stored 0 pages and faulted `Illegal Instruction Encoding`, and X/GLX
bring-up was a lottery). The 2026-12-03 pivot replaced that path with the host
BAR1 GMMU + verbatim GL/CE plane and closed it, delivering a 1080p60 virtual
display (GZDoom 94.23 fps mean, capture 60.00 fps, 0/1800 black frames). The guest Vulkan
pipeline's inline-to-memory upload arm is its gap. The full picture lives on
[`Graphics-Execution.md`](Graphics-Execution.md).

No breadth beyond these is claimed: Windows guests, migration and
multi-tenant present numbers remain planned. The 2026-12-03 graphics result is
a per-run measurement on the reference RTX 2080 SUPER / TU104 / stock 570.144,
not a general performance claim.

## 3. How we know (observables and their limits)

| Observable | What it proves | What it does not prove |
|---|---|---|
| Client verification output (`bad=0` + `STATUS OK`) | the guest executed its kernel and verified its results | by itself, which engine produced the results |
| Engine-authored release relayed to the guest | the engine executed the launch and the relay works | nothing about other launches |
| The guest's synchronisation wait resolving | completion reached the guest through the relay | nothing about other launches |
| Ring entry consumed; ring cursor advances | the front-end is alive and fetching | **not** engine execution — front-end signals are necessary but not sufficient |
| Reproduction across fresh boots | the path is not a lucky boot | no "every boot" claim yet while re-measurement is in progress |
| No GR fault recorded | the engine did not raise this error | silence is not health: a skipped launch is silent by construction |

**Consequence:** acceptance is verified guest results plus the engine-authored
release; a green run counts as progress only when it reproduces across fresh
boots.

## 4. What is exonerated (do not relitigate)

* Context validity at dispatch — the channel's context is valid when the
  launch is submitted (instance flag set).
* The descriptor destination window mapping — installed in the engine's table
  view at submit.
* Front-end fetch and control-block alignment — the entry is consumed with the
  host control block at offset 0.
* The shared context-buffer one-shot rule — traced to a shared per-GPU buffer
  already initialised in the same cycle; not the dispatch delta.
* Parenting/TSG for the fetch — both variants fetch identically.
* The copy-engine path — CE-class work, releases and fault relay are live
  (default off); the GR path is separate.
* The descriptor-gate line of investigation (the old T1–T4 theories) — the
  inline-descriptor install, the engine read, the dispatch, the
  engine-authored release and the guest wake-up are all observed; closed by
  observation.
* The old boot-poisoning defect — root-caused to the status-queue consumption
  cursor and fixed.

## 5. The clear issues (ranked)

**Current state (2026-12-03) — graphics met; compute hardening continues.**
The compute battery gate is closed and the graphics present gate is now met in
the measured configuration (1080p60 virtual display, GZDoom 94.23 fps,
OpenGL + CUDA 12.8 same-boot). The 11-29 GLX X11 window map/present wall is
history, recorded next. The 2026-11-22 → 11-25
wave closed the partial-MME/DS-poison class: the V_Init 4 GiB wave was the
guest MEMSYS static config (`comprPageSize=0` -> alignment `0xFFFFFFFF`,
fixed by serving the TU104 MEMSYS static config), the client's own macro body
was captured (r1793) and executes from a resident pack after the IRAM-gate
break (`cb95d43a`), the guest-RAM file layout was corrected to its real
2 GiB base, state-window admission plus the window's own
`SET_REPORT_SEMAPHORE` apply makes the real draw windows admit and retire
(8-50 ms), and the synthetic `DRAW_IAB` executes on the physical engine with
zero DS fault (vid169: `reloc=3/3`, `MME-EXEC-CALL slot=34 addr=0x265
mac=0x22`, `trap=80000000 ds_esr=80000000`, no WEDGE). `master` was merged
from `campaign/r76` (`e0990c00`, 59 commits) on 2026-11-24. The 2026-11-26 →
11-29 wave then narrowed the store frontier by elimination: pass-through
constant banks, the VTG stage body, a position-only vertex shader, the
vertex layout/attribute bind and the GS/TCS stage were each tested and
exonerated, and the anchored synthetic draw retires with zero fragments
(`0/900` FBO pages; the 2-page red sliver was the synthetic clear). The
synthetic white-colour store was falsified, and the client's own draw path
was shown to fault in its program page (`FAULT-CAP ... prog_va=0x1e8200/
0x1e0200 ... fault_et=0xd`, Illegal Instruction Encoding) while the engine
does dispatch client shaders. An EGL offscreen path gives a real NVIDIA EGL
4.6 context without SDL/GLX window creation, but its shim FBO readback is
still black. The era stack (guest kernel 6.8.0-149, 3 GiB guest-RAM split,
source-rebuilt vid76 module) reproduces 209 `GUEST-WIT` guest-page stores
with zero FAULT-CAP/Class Error, and read-only `gsp-phys-surf-map`/
`gsp-phys-surf` debugfs exports let the host dump the resolved 1552x991
scene surface without a guest readback; that dump is noise only, so the 209
stored pages are not the visible scene. What remains is the **GLX X11 window
map/present**: on both 151-rebuilt modules the X server stalls in the DDX
GPU-channel wait (`Wait for channel idle timed out`; the `0xbfef0002` nvPush
notifier class 0x3e/0x40, raw slot 19/27/77) and GZDoom hangs at `Creating
window [640x480]`, while GL context probes without a mapped window pass.
`sdl_cap`/x11grab produce zero bytes. (That reboot-to-149 request was
superseded: the 12-03 BAR1 GMMU + verbatim pivot works on the current
6.8.0-151 host and delivered the 1080p60 display.) The boot lottery
(~1/3 good boots) also remained a throughput limiter at that time.

**Issue A — the staged-transfer class.** Multi-megabyte transfers between
guest memory and device memory are under repair: some large multi-chunk
clients still mis-verify, with the failure modes proven and named.

**Issue B — every-boot reproducibility (acceptance campaign).** The
boot-poisoning defect and the post-reboot ring-block ownership defect were
root-caused and fixed, and green clients reproduce on fresh boots; the formal
every-boot acceptance campaign is the remaining work.

**Issue C — per-guest execution isolation.** Multiple mediated devices with
different emulated VRAM sizes and multiple guests coexist at the device level
(two guests demonstrated); per-guest execution isolation for simultaneous
CUDA guests is in progress.

**Issue D — the graphics speed frontier.** The guest GL readback pixel gate
closed on 2026-11-18, the host-side draw chain is proven, and the
partial-MME/DS-poison class was closed on 2026-11-24/25: the client's captured
macro body executes from a resident pack (`cb95d43a`), state-window admission
makes the real draw windows admit and retire, and the synthetic `DRAW_IAB`
executes with zero DS fault (vid169). The 2026-11-26 → 11-29 wave then
exonerated the synthetic store path by elimination (0/900 FBO pages),
falsified the white-colour store, showed the client's own draw path faults in
its program page (`fault_et=0xd`), and reproduced 209 guest-page stores on
the era stack while the host-read scene surface stayed noise. The current
wall is the **GLX X11 window map/present**: the X server stalls in the DDX
GPU-channel wait on both 151-rebuilt modules and GZDoom hangs at `Creating
window [640x480]`. (The reboot-to-149 request was superseded by the 12-03
pivot, which works on the current 6.8.0-151 host.) The boot lottery
(~1/3 good boots) remains a throughput
limiter ([`Graphics-Execution.md`](Graphics-Execution.md),
[`Virtual-Display.md`](Virtual-Display.md)).

## 6. Lines of investigation (live)

**Current work unit (2026-12-03):** hardening and multi-tenancy. Graphics
present is met in the measured configuration; the open work is multi-tenant
presents (M-GL5), the every-boot acceptance campaign, and the Windows path.
History of the 11-29 unit: make a mapped GLX window present. The
2026-11-26 → 11-29 wave closed the synthetic store hunt by elimination
(constant banks, VTG body, position-only shader, vertex bind, GS/TCS; 0/900
FBO pages), falsified the white-colour store, showed the client's own draw
path faults in its program page (`fault_et=0xd`), and reproduced 209
guest-page stores on the era stack (guest 6.8.0-149, 3 GiB map,
source-rebuilt vid76 module) while a host dump of the resolved 1552x991 scene
surface was noise only. The wall is now the **GLX X11 window map/present**:
the X server stalls in the DDX GPU-channel wait on both 151-rebuilt modules
(`Wait for channel idle timed out`; the `0xbfef0002` nvPush notifier class
0x3e/0x40, raw slot 19/27/77) and GZDoom hangs at `Creating window [640x480]`,
while GL context probes without a mapped window pass. The next unit was a
reboot to host 6.8.0-149 so the original vid76 module loads; that was
superseded by the 12-03 pivot (host BAR1 GMMU + verbatim GL/CE plane on the
current 6.8.0-151 host, which delivered the 1080p60 display). In
parallel: the client-program fix (author the VTG image at the QMD entry the
engine actually fetches, `FAULT-CAP off=0x200`) and the DDX notifier
completion (slot 19/27/77 at `push+0x420`) as the fallback. The boot lottery
(~1/3 good boots) is the throughput work. `glxgears` must exceed 30 FPS on
two consecutive clean boots before `EXPECT_X_DDX` flips. Keep the closed CUDA
and GL gates green on the same builds.

1. **Repair the staged-transfer class** — the green clients
   stay the regression battery and must remain green throughout.
2. **Complete the every-boot acceptance campaign** — demonstrate the fixed boot
   path across a defined run of fresh boots before claiming boot-to-boot
   reproducibility.
3. **Per-guest execution isolation** — build from the device-level coexistence
   to isolation for simultaneous CUDA guests.
4. **Hold the acceptance battery** — vector-add, matrix-multiply and the
   transformer kernel; each entry is accepted only on its own verification
   output (`bad=0` + `STATUS OK`).
5. **The graphics speed frontier** — the guest GL readback pixel gate is
   closed (2026-11-18, re-confirmed r62b/r63c), and the compute battery gate
   is closed (2026-11-19); the latest full acceptance run is red on the known
   flake/race classes, so every-boot green is still the bar. Next: make the
   beef draw store pixels (the PBDMA fetch and release are proven; the
   zero-write retire wait is bounded; the program shadow carries the VTG
   SASS), reduce the X/GLX bring-up lottery, and keep both closed gates green;
   the lanes, the walls and the milestone ladder are on
   [`Graphics-Execution.md`](Graphics-Execution.md).

## 7. Theories, resolved

The descriptor-gate theories (T1–T4) are resolved and are not kept as open:
the inline-descriptor install, the engine's QMD read, the grid dispatch, the
engine-authored release and the guest wake-up are all directly observed, so
the launch chain they questioned is proven end to end. The remaining work is
engineering (staged transfers, an every-boot acceptance campaign, per-guest
isolation, the graphics pixel frontier), each with an acceptance signal named
before the work.

## 8. Claim discipline

* **Engine-authored release is the acceptance signal for execution** — now
  observed end to end; the guest's own verification (`bad=0` + `STATUS OK`)
  is the guest-side acceptance signal.
* **Front-end signals are necessary but not sufficient.** Ring cursor and
  front-end method execution can be front-end-authored; they never substitute
  for the engine-authored release.
* **Silence is not health.** No fault recorded does not mean no fault
  occurred.
* **Emulator verdicts are instruction/memory-level.** They bound behaviour,
  never timing or device environment.
* **A green run counts only when it reproduces across fresh boots.**
* **A wall is closed only by an acceptance signal**, named before the
  experiment.

## 9. Related pages

* [`Project-Status.md`](Project-Status.md) — the project-level ladder.
* [`CUDA-Userspace-Driver.md`](CUDA-Userspace-Driver.md) — the guest-side
  client path.
* [`Physical-GPU-Backend.md`](Physical-GPU-Backend.md) — the backend the work
  is forwarded to.
* [`Graphics-Execution.md`](Graphics-Execution.md) — the parallel graphics
  frontier (OpenGL/Vulkan), sharing this machinery.
* [`Execution-Plane.md`](Execution-Plane.md) — the execution layer's design.
* [`Introduction-to-GMMU.md`](Introduction-to-GMMU.md) — page tables, QMDs and
  the engines.
* [`../docs/04-implementation/03-execution-frontier.md`](../docs/04-implementation/03-execution-frontier.md) —
  the canonical, continuously-updated version with the full evidence tables.
