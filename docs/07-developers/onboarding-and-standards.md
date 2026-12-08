# Developer Onboarding, Standards, and Tools

> Everything a new contributor needs: what to read, how to build and test, how
> we write code, and how to land a change.

## 1. Your first day

### 1.1 Reading order (about 3 hours)

1. [`../README.md`](../README.md): the project front door (20 min).
2. [`../01-orientation/01-purpose-and-scope.md`](../01-orientation/01-purpose-and-scope.md)
   and [`../01-orientation/02-the-ai-edge-and-ecosystem.md`](../01-orientation/02-the-ai-edge-and-ecosystem.md)
: why the project exists (30 min).
3. [`../03-architecture/01-system-overview.md`](../03-architecture/01-system-overview.md)
: the architecture in one document (30 min).
4. [`../03-architecture/06-host-module-and-hybrid-model.md`](../03-architecture/06-host-module-and-hybrid-model.md)
, where the code lives (30 min).
5. [`../04-implementation/01-known-knowns-and-unknowns.md`](../04-implementation/01-known-knowns-and-unknowns.md)
: what to work on and what is hard (30 min).
6. Working on CUDA: [`../../userspace/cuda/READ-ME-FIRST.md`](../../userspace/cuda/READ-ME-FIRST.md)
: CUDA stack analysis, tooling, and the current blockers.
7. The subsystem doc for whatever you plan to touch.

### 1.2 Environment & Fast Verification

```bash
git clone https://github.com/arthurrasmusson/open-iov.git
# Mirror: git clone https://git.vgpu.io/open-iov.git
cd open-iov
make kernel                      # builds kernel/vgsp.ko (Linux 6.8 native mdev & Linux 7.0 mdev_compat)
make userspace                   # builds libiov.so + regression binaries
make test-fast                   # 32/32 rootless static + unit assertions (must stay green)
make -C tools/vhost-blk-uring    # optional zero-coroutine io_uring vhost-user-blk daemon
```

You will need: kernel headers for your running kernel, `gcc`/`make`, and (for
live physical-backend tests) a supported NVIDIA GPU (Turing `TU104` `x86_64` or
Blackwell `GB10` `aarch64`), IOMMU enabled, and QEMU/KVM. Always read
[`../../CONTRIBUTING.md`](../../CONTRIBUTING.md) (branching, testing, and
zero-regression merge gates) and [`../eng-ops.md`](../eng-ops.md) (Part II:
supervised live hardware safety) before touching live hardware.

### 1.3 High-Impact Contribution Tracks

| Track | Where to Start | High-Value Open Work |
|---|---|---|
| **Security & Hardening** | `kernel/gsp_rm_emulation.c`, `kernel/gsp_phys_verbatim.c`, [`../05-operations/05-gpubreach-audit.md`](../05-operations/05-gpubreach-audit.md) | Adversarial fuzzing of guest GSP-RM RPCs, pushbuffer sanitizers, and GMMU mirrors; channel-reset fault containment |
| **Multi-Tenancy & Scheduling** | [`../03-architecture/14-multi-tenant-gmmu-protection.md`](../03-architecture/14-multi-tenant-gmmu-protection.md) | Hard per-mdev VRAM quotas, fair-share GPU runlist/TSG scheduling, two-VM contention benchmarks |
| **GPU & Driver Porting** | [`../06-portability/hardware-software-matrix.md`](../06-portability/hardware-software-matrix.md), [`../06-portability/03-device-validation-and-porting-sequence.md`](../06-portability/03-device-validation-and-porting-sequence.md) | Ampere (`GA102`), Ada Lovelace (`AD102`), Hopper (`GH100`), runtime YAML profile loading |
| **Windows WDDM / DirectX** | [`../../wiki/DirectX.md`](../../wiki/DirectX.md), `kernel/bar_emulation.c` | Unmodified `nvlddmkm.sys` bring-up, VBIOS/ROM provisioning, WDDM Dx power transitions |
| **P2PDMA & Discrete `dma-buf`** | [`../03-architecture/15-p2pdma-and-roce-rdma.md`](../03-architecture/15-p2pdma-and-roce-rdma.md) | Guest `CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED=1` for discrete-VRAM GPUDirect RDMA over PCI P2PDMA |
| **High-IOPS Virtual Storage** | [`../03-architecture/16-vhost-blk-uring-storage.md`](../03-architecture/16-vhost-blk-uring-storage.md), `tools/vhost-blk-uring/` | `io_uring` `vhost-user-blk` registered buffers, multi-disk tuning, and storage benchmarks |
| **Hypervisor Transports** | `kernel/main.c`, `kernel/mdev_compat.c` | Xen (`xen-pci` / Grant Tables / Event Channels), Qubes Air, OpenXT Argo, Cloud Hypervisor |
| **Firmware Runtime Analysis** | [`../05-operations/04-risc-v-gsp-rm-debugger-user-guide.md`](../05-operations/04-risc-v-gsp-rm-debugger-user-guide.md) | Device-model boot stages (`B3`/`B4`), version-diff triage automation |

## 2. Repository map

```
open-iov/
├── kernel/               vgsp.ko host module (VFIO/mdev, mdev_compat, BAR1 GMMU,
│                         GSP-RM emulation, verbatim execution plane, physical backend)
├── tools/vhost-blk-uring/ zero-coroutine multi-queue io_uring vhost-user-blk daemon
├── tools/                guest-diag, site publisher (tools/site/), rmq, ghidra helpers
├── userspace/            libiov.so management library, examples, unit regression tests
├── tests/acceptance/     fast (rootless), live, and nightly TAP acceptance suites
├── debug/risc-v-gsp-rm-vm/ risc-v-gsp-rm-debugger firmware runtime workbench (dev-only)
├── scripts/              build/load/test automation, GB20B bundle extractor, link checker
├── config/               hardware/version profile schemas
├── firmware/             versioned firmware analysis scripts & documentation (no blobs)
├── docs/                 canonical documentation tree (entry: docs/README.md)
└── wiki/                 public wiki sources + PlantUML diagrams (wiki/diagrams/)
```

## 3. Coding standards

### 3.1 Kernel module (`kernel/`)

* Linux kernel C style (tabs, 80-column-ish, `checkpatch` clean where
  practical).
* **No comments explaining *what* the code does: comments explain *why*,
  especially protocol quirks.** Our code encodes observations from hardware;
  the observation must be recorded next to the code that depends on it.
* Every handler logs its request/reply in a reconstructible form (the
  trace-first policy). A handler that silently succeeds is an anti-pattern.
* Never trust guest input: validate sizes, handles, indices, and sequences.
  A malformed element must not be able to steer a write outside guest memory.
* Memory: `kmalloc`/`vzalloc` per the use; DMA access through the hypervisor
  interface only.
* Error paths: fail closed, log once with context, and give up the device
  cleanly.
* **Guard every allocation** (`kmalloc`/`vzalloc`/`kzalloc`) and propagate
  `-ENOMEM` with clean unwinding (`goto err_...` in reverse init order).

The following rules each come from a real bug and are enforced in review:

* **Never `virt_to_phys()` on vmalloc/ioremap memory.** Use
  `is_vmalloc_addr() ? vmalloc_to_pfn() : virt_to_phys() >> PAGE_SHIFT`
  (see `nv_vgpu_mmap_virt_to_pfn`). A bad PFN in a VFIO mmap puts a garbage
  PFN in the guest's EPT and wedges the guest in an EPT-violation livelock: 
  case study in
  [`../05-operations/02-debugging-and-maintenance-workflows.md`](../05-operations/02-debugging-and-maintenance-workflows.md) §5.3.
* **`dma_addr_t` for every DMA address.** Never truncate it into `int`/`u32`:
  IOMMU IOVAs can exceed 32 bits.
* **Every `get` needs a `put`**: `pci_dev_get`/`pci_dev_put`,
  `eventfd_ctx_fdget`/`eventfd_ctx_put`, `vfio_alloc_device`/`vfio_put_device`,
  module references. Unbalanced gets become leaks that block unload.
* **Remove paths must fully unwind init paths** (including `list_del` and
  kthread stop); a remove that forgets one leaves the module unloadable.
* **Fail fast in emulation mode**: never `gsp_rpc_submit_raw()` from the
  emulation path: it writes into the same mailbox and rings the same
  doorbell our own thread polls, a self-triggered RPC livelock. Return
  `-ENOTSUPP` with `pr_warn_ratelimited` until a real handler exists.
* **Log through the NULL-tolerant `nv_vgpu_*` wrappers and rate-limit**
  anything a guest can spam.
* `vgsp.ko` is **standalone**: no `MODULE_SOFTDEP`/dependency on
  `nvidia`: `nvidia.ko` imports our symbols, not the other way around.
* VM access in tooling goes through `scripts/vgpu_vm.py`; do not invoke
  QEMU directly.
* Scripts never reboot or otherwise change system state without explicit
  operator action (project hard rule).
* Do not widen an API's hardware assumptions silently: if a function needs
  `vgpu->pdev` (or similar), say so in the comment: unit tests cannot call
  those paths.
* The guest is stock: **no Open-IOV code in the guest, ever**, no guest
  agent, no driver patch, no extra kernel parameters.

### 3.2 Userspace and tools (`userspace/`, `tools/`, `scripts/`)

* **C: 4-space indentation, ~100 columns**: deliberately *not* the kernel
  style. This is the style the existing sources use (`libvgpu.c`,
  `rpc_emulator.c`, the test binaries); the per-area configs are
  `userspace/.clang-format` and `tools/.clang-format` (LLVM base). Do not
  mass-reformat existing files; the config governs new code and hunks you
  are already editing.
* C naming and structure: `snake_case` functions and structs
  (`gsp_alloc_args`, `rpc_emu_bar_config`), types as `*_t`
  (`vgpu_error_t`), `_LIBVGPU_H_`-style include guards, and prototypes in
  the matching header with `extern "C"` for the public API.
* C error handling: return the library's status type (`vgpu_error_t`), not
  raw `errno`; translate at the syscall boundary (`map_errno`), check every
  allocation and return value, and fail closed. No `abort()`/`exit()` in
  library code: the caller owns the error.
* Every C/Python/shell source file starts with
  `SPDX-License-Identifier: BSD-3-Clause` plus a one-line copyright;
  kernel sources use `GPL-2.0` instead. Per-file identifiers govern (see
  [`../README.md`](../README.md) §7).
* Python/shell: `shellcheck` clean shell, `python3` with no exotic
  dependencies; scripts must be re-runnable and idempotent. Shell scripts
  start with `set -e`; operational scripts use the full `set -euo pipefail`.
* Tools must live **in-tree** (never in `/tmp`) so they survive reboots and
  are reviewable.

### 3.3 Documentation

* Every behaviour change updates the doc that describes it. Docs are part of
  the definition of done.
* Debugging discoveries go into the failure taxonomy in
  [`../05-operations/02-debugging-and-maintenance-workflows.md`](../05-operations/02-debugging-and-maintenance-workflows.md)
  so the next person does not rediscover them.
* Prefer a table or a decision tree over prose for anything an operator will
  follow under pressure.
* Protocol facts (IDs, offsets, structures) must cite their source (a live
  trace, or an analysis artifact). Userspace (`libcuda`) addresses are *file
  virtual addresses* (`libcuda+0x...`); Ghidra loads that library at **image
  base `0x100000`**, so old decompilations produced without translating the
  offset are 0x100000 too low (the wrong functions): re-derive any conclusion
  drawn from them.

### 3.4 Tracked conventions (de facto)

These are the practices review already expects; they are written down so new
contributors do not have to infer them.

* **Commit messages**: `<subsystem>: <description>`; an imperative,
  lower-case subsystem token (`vgsp`, `vgsp-rm`, `sema`, `guest-diag`,
  `scripts`, `tools`, `debug/issue`), then what changed. Cite issues inline
  as `(ISSUE-0001)`; the register is
  [`../../debug/issue/README.md`](../../debug/issue/README.md). Commit
  messages are public: describe behaviour and evidence (same rule as tracked
  docs).
* **Document status and change markers**: long-lived deep-dive documents open
  with a `> Status: ...` preamble under the H1 and append a
  `<!-- change (YYYY-MM-DD): ... -->` comment recording substantive edits - 
  see
  [`../../debug/risc-v-gsp-rm-vm/docs/00-OVERVIEW.md`](../../debug/risc-v-gsp-rm-vm/docs/00-OVERVIEW.md).
* **Config and firmware layout**: `config/hardware/` holds per-architecture
  profiles and `config/versions/` per-driver-version profiles: portability
  work is a config change before it is a code change. A versioned firmware
  tree is `firmware/<SERIES>-GSP/<MAJOR.MINOR>/` (images fetched by
  `install.sh`; analysis artifacts tracked). See
  [`../06-portability/hardware-software-matrix.md`](../06-portability/hardware-software-matrix.md).
* **SPDX enforcement point**: the per-file `SPDX-License-Identifier` governs
  a file's license regardless of its directory; every new source file must
  carry one (BSD-3-Clause for userspace/tools/scripts/docs, GPL-2.0 for
  `kernel/**`).

## 4. Tooling

| Tool | Purpose |
|---|---|
| `scripts/stack_manager.sh` | build/load/status/test/unload with correct ordering |
| `scripts/vgpu_vm.py` | VM lifecycle incl. guest-agent exec/shell |
| `tools/guest-diag/` | guest-side diagnostics (ioctl tracer, engines, probes, push helper) |
| `userspace/cuda/tools/` | CUDA binary analysis (crash decoder, callgraph walk, decompile-at, corpus annotation) |
| `tools/cuda-ab/` | host-vs-guest CUDA A/B harness (one deterministic workload, diffed results) |
| `tools/rmq/` | host RM-API oracle for ground-truth GPU/RM data |
| `tools/firmware_analyzer.py` + Ghidra scripts | firmware analysis pipeline |
| module debug parameters | guest-memory scanning/poking, VRAM inspection; physical-backend parameters and debugfs state/control files (see [`../eng-ops.md`](../eng-ops.md) Part II) |
| QEMU gdbstub workflow | guest virtual-memory inspection/writing |
| `debug/risc-v-gsp-rm-vm/` (risc-v-gsp-rm-debugger) | implemented, documented and tested ([audit](../../debug/risc-v-gsp-rm-vm/docs/27-TOOL-AUDIT.md); [value demos](../../debug/risc-v-gsp-rm-vm/docs/25-VALUE-VALIDATION.md)): RISC-V GSP/uproc VM runtime inspection, session recording and `vgsp` accuracy measurement (see [`../05-operations/03-risc-v-gsp-rm-vm.md`](../05-operations/03-risc-v-gsp-rm-vm.md)) |
| `wiki/` documents | protocol and firmware deep dives |

## 5. Landing a change

1. **Pick from the known-unknowns list** or a bug with a reproduction.
2. **Reproduce** with the standard captures; write the decision tree if new.
3. **Implement** with tests: host-side unit tests where possible; a scripted
   guest scenario where not.
4. **Evidence**: attach the rung-ladder result (see the evaluation doc) and
   the before/after trace excerpt.
5. **Docs**: update the affected documents (including the known-unknowns entry
   if you closed one).
6. **Review**: a reviewer must be able to reproduce your evidence from the
   PR description alone.

## 6. Makefile targets

```bash
make kernel        # vgsp.ko (first!)
./scripts/build_nvidia_openrm.sh   # optional OpenRM modules, KBUILD_EXTRA_SYMBOLS from kernel/Module.symvers
make userspace     # libiov.so, examples
make all           # in the correct order
make tests         # build the host test binaries only (does not run them)
./scripts/stack_manager.sh test    # run the host test suite
make clean
```

## 7. Testing discipline

* Kernel changes: at minimum, load/unload cycle ×3, mdev create/destroy, and a
  guest boot + `nvidia-smi`.
* Protocol changes: diff the RPC inventory before/after; attach both.
* Memory-model changes: re-run the VA↔PA discovery tooling and a guest CUDA
  start-up; attach the trace.
* Live physical-backend cycles are **supervised only**: one cycle at a time,
  never unattended, with the module sha256 recorded before and after and the
  clean-release checklist walked every time. Do not retry after a
  mutating-RPC failure or a wedge. A requested reboot needs a written reason
  and a post-reboot plan before approval is asked (project hard rule). See
  [`../eng-ops.md`](../eng-ops.md) Part II.
* Never land a change that makes a rung regress, even "temporarily".

## 8. Security hygiene for contributors

* Do not add code paths that map or copy memory outside the hypervisor-provided
  DMA interface.
* Treat guest input as hostile; treat debug parameters as privileged.
* If you add a debug surface, document it in the debugging doc and gate it.
* If you discover a protocol fact that implies a security-relevant assumption
  (e.g. "the guest can ask us to write anywhere"), stop and escalate: it is a
  design issue, not a code issue.

## 9. Getting unstuck

* Start with the guest's own diagnostics (it is the oracle).
* Then the host trace; the answer is almost always in the last RPC before the
  failure.
* Then memory observation (scan/poke), but write down what you learn; the
  next person needs it.
* Ask in the project channels with a *reproduction*, not a summary.
