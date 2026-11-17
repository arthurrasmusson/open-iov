# Acceptance & Regression Suite

One suite, three lanes, one exit code.  It is the contract for "we did not
break the vGPU": every change adds coverage, every lane stays green, and the
live lane never disturbs a running campaign.

```bash
tests/acceptance/run.sh --lane fast      # ~3 min, no root: static + full build
tests/acceptance/run.sh --lane live      # GSP boot + guest CUDA/GL acceptance
tests/acceptance/run.sh --lane nightly   # live + performance + soak
tests/acceptance/run.sh --lane fast --json out.json
```

`make test-fast`, `make test-live`, `make test-nightly` are the same commands.
CI adapter: `tools/ci/nightly.sh` (JSON result, artifact retention; optional
systemd timer in `tools/ci/`).  An optional pre-push fast lane lives in
`.githooks/pre-push` (`git config core.hooksPath .githooks`).

## Lanes

| Lane | Time | Root | What it proves |
|---|---|---|---|
| fast | 2-5 min | no | repo + firmware identity, every build, script/python syntax, expectation sanity |
| live | 15-30 min | yes | one real GSP boot (stage-4 ladder), mdev+QEMU, guest agent, kernel unit tests, real 570.x adapter, CUDA functional, real NVIDIA GL context + frame readback, X/glxgears |
| nightly | 60-120 min | yes | live plus performance ceilings and a repeated-work soak with OOM/dmesg assertions |

The live lane takes `/tmp/opencode/vgpu-live.lock` for its whole run.  If a
campaign (or another agent) holds the lock, the lane reports **SKIP**, not a
failure, and leaves the stack untouched.  That is deliberate: tests must not
slow development or collide with a capture run.  A stack the suite started is
always torn down (exact-PID kill, mdev removal, `rmmod vgsp`), unless
`--keep-live` is passed.

## What each test covers

* `t/00-static.sh` - firmware md5, required tooling, TAP/shell/python syntax,
  expectation and performance-threshold sanity.  No hardware.
* `t/01-build.sh` - `make kernel`, `make userspace`, `make tests`, artifacts,
  and no private build paths embedded in `vgsp.ko`.
* `t/02-host-boot.sh` - the real bring-up: GSP boot/ladder (stage 4), mdev,
  QEMU, debugfs `gsp-phys-state`, guest agent, RTX 2080 Super + stock 570.x,
  guest free memory >= 4 GiB (GART 512 MiB; the 4 GiB GART is banned), and the kernel GSP-emulation unit module
  (`ALL TESTS PASSED`).
* `t/03-guest-cuda.sh` - pushes the battery, runs the guest CUDA acceptance
  over QGA, asserts device visibility and kernel completion, records timings.
* `t/04-guest-gl.sh` - pushes the GL tools, asserts a real NVIDIA GL context
  and zero software-rasteriser strings, checks frame readback, `glxgears` on a
  healthy X, and (nightly) a GZDoom GL context.
* `t/05-perf.sh` - GSP-RM ladder depth/RPCs, GR completion wait ceiling, CUDA
  kernel wall time, GL selftest wall time.  Metrics land in `perf.json`.
* `t/06-soak.sh` - three repeated CUDA+GL passes: guest MemFree, guest/host
  dmesg (no OOM/BUG/panic), stack survival, timing stability.

Guest-side assertions come from `tools/guest-diag/guest-accept.sh` (TAP).  The
final video runs the same script in the terminal ("acceptance suite" scene),
so the deliverable and the tests never drift apart.

## Known gates vs regressions

`expectations.env` is the single source of truth:

* `EXPECT_GL_PIXELS=open|closed` - while open, the frame-readback assertion is
  **XFAIL** (suite green, gap recorded); everything around it (real NVIDIA
  context, no software renderer, frame produced) is still a hard assertion.
* `EXPECT_CUDA_BATTERY=open|closed` - same for CUDA kernel completion; device
  visibility stays hard.
* `EXPECT_X_DDX=open|closed` - same for `glxgears` on the guest X desktop.

Flip the flag **in the commit that closes the gate**: from that run onward the
assertion is a hard PASS/FAIL regression guard.  Never flip a flag to make a
run pass.  Skipped/failed live checks are never silently ignored: the runner
prints the TAP line and stores the log under `artifacts/acceptance/<stamp>/`.

## Best practices (enforced by review)

1. Every behaviour change adds or updates at least one assertion in the same
   change.  New module parameters get a lane that exercises them.
2. Fast lane is the pre-commit/pre-push gate; it must stay under ~5 minutes.
3. Live changes must be exercised with `--lane live` before they are declared
   done; nightly runs are the trend/regression record.
4. Never weaken a test to make a run green.  Use xfail only with an
   expectation flag and a tracked next step.
5. Tests never reboot, never kill a foreign QEMU or a CUDA process, and never
   modify the guest driver.  Cleanup happens for the stack the suite owns.
6. Artifacts are timestamped and kept outside git (`artifacts/`).
