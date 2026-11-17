# Testing and CI

> **Scope.** The test pyramid for the vGPU stack: what runs on every change,
> what runs on a real boot, what runs nightly, and how a gate becomes a hard
> regression guard.  The executable spec is `tests/acceptance/` (front door:
> `tests/acceptance/README.md`); this page is the policy.

## 1. The pyramid

```text
            nightly (60-120 min)
          performance + soak + full acceptance
          -------------------------------------
             live (15-30 min, real GSP boot)
        mdev + QEMU + guest CUDA/GL acceptance
        -------------------------------------
              fast (2-5 min, no root)
     static hygiene + full build + unit builds
```

* **fast** is the pre-commit/pre-push gate.  It catches build breaks, missing
  firmware, syntax errors and expectation drift before they reach a lab host.
* **live** boots the real stack: host GSP-RM ladder to stage 4, mdev, QEMU,
  guest agent, stock 570.x adapter, kernel unit modules, CUDA device/kernel,
  real NVIDIA GL context and frame readback.  This is the lane that proves
  "the product still works", not just "it compiles".
* **nightly** repeats the live lane with performance ceilings and a soak that
  watches guest memory and host/guest dmesg for OOM, BUG, panic and stack
  death.

Kernel code has self-test modules (`kernel/tests/`) that run on insmod and
print `ALL TESTS PASSED`; the live lane loads them.  The live lane also boots
GSP firmware on the physical backend - boot coverage is part of acceptance,
not a separate ritual.

## 2. Running

```bash
make test-fast                     # or tests/acceptance/run.sh --lane fast
make test-live                     # staffed lab host; takes the live lock
make test-nightly                  # full lane; JSON + artifacts
tools/ci/nightly.sh --lane nightly --keep 14   # CI adapter, retention
```

The live lane acquires `/tmp/opencode/vgpu-live.lock`; if a campaign or another
agent holds it the lane reports SKIP and does not touch the stack.  A stack
the suite started is torn down automatically (exact-PID kill, mdev removal,
`rmmod vgsp`).  `--keep-live` leaves it up deliberately.

Optional: `git config core.hooksPath .githooks` enables the fast-lane
pre-push hook (bypass with `git push --no-verify`).  Optional nightly timer
templates live in `tools/ci/open-iov-nightly.{service,timer}`; enable them
only on a staffed lab host.

## 3. Gating policy

* Every change adds or updates a test in the same change.  A new module
  parameter must be exercised by at least one lane.
* Known gaps are explicit: `tests/acceptance/expectations.env` names the gate
  (`EXPECT_GL_PIXELS`, `EXPECT_CUDA_BATTERY`, `EXPECT_X_DDX`).  While `open`,
  the specific assertion is XFAIL and the surrounding properties are still
  hard assertions.  Flip the flag in the commit that closes the gate; from
  then on it is a regression guard.
* Never weaken a test to make a run green.  Never skip a lane silently: the
  TAP output and per-test log are kept in the artifact directory.
* Performance tests fail only on a gross regression (generous ceilings in
  `expectations.env`); measured values are stored as JSON for trending.
* Tests are lab-safe: no reboot, no foreign-QEMU kill, no CUDA-process kill,
  no guest-driver patch, no host module changes outside the suite's own stack.

## 4. CI wiring

The lab host is a self-hosted runner.  `tools/ci/nightly.sh` is the adapter
used by a CI job or a systemd timer; it writes `artifacts/ci/<stamp>/result.json`,
keeps the last N runs and exits with the lane status.  For a remote CI system,
invoke the same script on the self-hosted runner and publish the JSON +
artifact directory.  Fast-lane CI (build only) can run anywhere a kernel
headers package is available.

## 5. The video runs the suite

The final deliverable video includes a terminal segment that runs
`guest-accept.sh` (the same guest-side acceptance the live lane drives) so the
video, the tests and the product cannot drift: the video shows the TAP output
it claims.
