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

Status: 2026-11-18, tree `master @ 5b23a983`.
Tags: `[live]` observed; `[wip]` partial; `[wall]` current blocker; theories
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

On the current fresh-boot battery the **device enumerates**: after the CUDA
kernel-RM GR channels inherit the context-share VAS (`78a63e3c`; five
channels register `vas=0x5c000007 vas_known=1`), the t/03 run prints
`CUDA_TEST victory_mail rc=137 ms=60093 DEVICE NVIDIA GeForce RTX 2080 SUPER
cc=7.5 sm=48 mem=1971585024` with `# cuda: 4 assertions, 0 failed`
(`artifacts/acceptance/20261118T172545Z`). The CE-channel work then landed:
the 124 B UVM CE push page is read from the content-discovered directory
(`e5507958`; 53 pushes/releases consumed, was 138 unreadable), and a fresh CE
channel's GPFIFO walk is seeded at slot 0 with `expected_sem_payload = 1`
(`d992c23b`; `channel 0xcaf00012 gpfifo=0x121010000 entries=1024 eng=11`,
entry 0 decodes, backlog through idx 37, tracker release lands).
**The current wall is guest-side and named:** `UVM_REGISTER_GPU`
(`ioctl(0x25)`) takes `g_uvm_global.parents_lock` and spins in
`uvm_push_end_and_wait` inside `uvm_page_tree_init`, waiting for a channel
tracking-semaphore value the emulation never completes. The lock is
self-held by the client's own thread, later CUDA attempts queue on it, and
teardown trips `0x100000001`; r29 proved there is no boot-time leak
(`owner=0` before CUDA). r29b's host log shows no CUDA RM ALLOC at all (only
the X/DDX CE channels `0xcaf00012..0xcaf00049` and three TSGs), and r29a got
past the same code, so the page-tree-init push's completion is a
boot-dependent race. The battery still ends `rc=137`
(`EXPECT_CUDA_BATTERY=open`). Checkpoint `5b23a983` (TSG engine
inheritance: a class-`0xc46f` channel with engineType 0 inherits a
copy-engine type >= 9 from its `0xa06c` TSG) is committed; r31b (GL only)
passed on the same build, but the change is not yet CUDA-validated.

The leading edge has moved from the launch chain itself — it fires — to
breadth and hardening around it:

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

Graphics execution shares this page's submission and completion machinery but
runs a different engine workload. The display and GL stacks now run end to
end in the guest: the emulated display engine serves the modeset push buffers,
nvidia-modeset/NvKms registers (`/dev/dri`), X settles, and the stock NVIDIA
GLX path is fully green (`glxinfo -B` returns 0 with OpenGL 4.6.0 and direct
rendering; `glxgears` renders ~520 FPS). The X DDX waits are fixed and its 3D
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
method=0x3910 client=0x265 golden=0x265 used=0x265`). What is missing is
**window/screen pixels through the NVIDIA path**. The draw macro executes end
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
NVIDIA 570.144`; no llvmpipe), and the real draw window surfaced — 12068 B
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
px0=(255,0,0)`, live `t/04` is green, and `EXPECT_GL_PIXELS=closed`; the
proof frame is `r23j-artifact/`. What remains is the **window/screen
present** (glxgears' window is black and a window draw can wedge X), X start
speed, and the boot lottery. A GZDoom video was separately delivered
through the guest's **software GL** path (Mesa llvmpipe) as a
guaranteed-quality deliverable; it is not a vGPU rendering claim. The guest Vulkan
pipeline's inline-to-memory upload arm is its gap. The full picture lives on
[`Graphics-Execution.md`](Graphics-Execution.md).

No breadth beyond these is claimed: Windows guests, migration and performance
numbers remain planned.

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

**Current wall (2026-11-18) — the UVM page-tree-init push.** The client
blocks in `uvm_page_tree_init -> uvm_push_end_and_wait` while holding the
UVM parents mutex; the push runs on a channel that was never registered
with the emulation (no CUDA RM ALLOC in r29b), and the completion is a
boot-dependent race (r29a got past it). The next work unit is to find that
channel and author its tracking release forward-only, never ahead of the
client's own payload.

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

**Issue D — the graphics pixel frontier.** The display/KMS stack and the GL
client now run end to end (NvKms registers, X settles, the stock GLX path is
fully green with glxinfo 4.6.0 and ~520 FPS glxgears, the DDX 3D replay
executes, the X DDX/ScreenInit stability walls are closed with X green >10
minutes, captured GL sections execute on the engine, the first non-black
GPU-rendered frames and videos are captured off-screen, and the direct-GL
ring/USERD machinery is substantially hardened); the direct-GL submission is
fully decoded (macro-driven; no method-grammar draw header in any push), the
recycled pushes are recovered, and the client's draw-state push opens,
captures and reaches the engine. The 11-16 wave then proved the **host-side draw chain deterministic end to
end**: the real frame pushes are admitted (a persisted colour-target bind
from an earlier trusted push, draw markers inside counted method runs, the
14.8-thousand-word window replayed as 40 chunks, a 128-slot candidate ring),
the beef draw lane latches a **clean DS** (`DS-FAST2 ... ds_after=80000000`,
c963) at the live-derived GS attribute map, capture-less boots get a
**golden 2799-word MME pack**, and
`MME-CALL-HOLD -> MME-CARRY-FIRE -> MME-PACK-REARM -> MME-SA-REARM` fires
with the prelude latch kept across the channel recycle. The **late-11-16
wave crossed the guest submission gap**: an offscreen EGL/GBM shim gives
GZDoom a real NVIDIA GL context without Xorg/DDX, the real op=4 `CALL(0)`
`0x3800` draw is admitted and replayed (12068 B at push `0x402f9d8`), and
`CALL(0)` executes its captured macro without trapping (eng89t resolves the
immediate through client SA[0]/golden and elides not-resident calls to
NOPs); c1027 reached the first DS with real stage data. The **GL pixel gate
then closed on 2026-11-18** (`b5a68b9a`): a stock guest `glReadPixels` reads
a non-black frame produced by the physical engine through the emulated vGPU
(`GL_FRAME nonblack=291840 px0=(255,0,0)`, two consecutive boots; live
`t/04` green, `EXPECT_GL_PIXELS=closed`). What remains is the **window/screen
present**, X start speed, and the boot lottery
([`Graphics-Execution.md`](Graphics-Execution.md)). A GZDoom video was
separately delivered through the guest's **software GL** path (Mesa
llvmpipe) as a guaranteed-quality deliverable; it is not a vGPU rendering
claim.

## 6. Lines of investigation (live)

**Current work unit (2026-11-18):** complete the UVM page-tree-init push.
Log every `GSP_RM_ALLOC class=0xc46f/0xa06c` from the CUDA client and every
channel registration in a boot that hangs in `uvm_page_tree_init`; author
the page-tree push's tracking release forward-only; require two consecutive
boots past `cudaMalloc` before flipping `EXPECT_CUDA_BATTERY` and running
`t/03` + `t/04` (the GL gate must stay green).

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
5. **The graphics pixel frontier** — the guest GL readback pixel gate is
   closed (2026-11-18: `GL_FRAME nonblack=291840`, live `t/04` green, the
   readback fence and surface adoption landed). Next: make the window/screen
   present land, reduce the per-boot X start lottery and the boot lottery,
   and keep the pixel gate green while the CUDA CE-channel work runs; the
   lanes, the walls and the milestone ladder are on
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
