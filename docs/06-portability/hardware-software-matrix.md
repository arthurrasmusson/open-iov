# Hardware and Software Matrix

> What Open-IOV runs on, what it targets, and exactly how support for a new
> hardware or software combination is added. Support here means *tested and
> documented*, not "should probably work".

### RTX 3080 community test (GA102, 10de:2206)

An EVGA RTX 3080 10 GiB stopped at stage 3e on Proxmox VE 9.3.1
(kernel 7.0.14-31-pve). The test used `f50b359` with local changes
to admit this device ID on the GA102 path. It used firmware 570.144.

The dry run detected 10 GiB. Booter Load completed. The first status
message for function `0x1002` reported two elements and 6,328 bytes.
The parser rejected the message against a single 4,096-byte element.
Booter Unload then failed with mailbox value `0x88`. A warm reboot
restored the card. The test stopped before guest startup.

This result applies to the modified revision only. The card remains unsupported.

## 1. Support ladder

| Level | Meaning |
|---|---|
| **Reference** | continuously tested; bugs block releases |
| **Supported** | tested per release; documented workarounds if any |
| **Experimental** | known to boot/test partially; may need configuration |
| **Target** | architecture designed for it; bring-up in progress |
| **Out of scope** | not planned |

## 2. Host platforms (`v1.0.1`, 2026-12-11)

| Platform | Status | Notes |
|---|---|---|
| x86_64 + NVIDIA Turing (`TU104`, RTX 2080 / 2080 SUPER / 2080 Ti) | **Reference** | Linux `6.8` (native `mdev.ko`), stock Linux `570.144` & Windows 10 WHQL `572.83` guests, Host PMA GDDR6 VRAM (`300.6–318.3 GB/s`), P0 boost, Direct3D 11/12, OpenGL 4.6, Vulkan 1.4, DXVK-Native, CUDA 12.8, PyTorch, vLLM CUDA Graphs, Looking Glass & 1080p60 virtual display, multi-tenant VRAM quotas + zero-scrub + 2-VM isolation |
| aarch64 + NVIDIA Blackwell `GB10` (`GB20B` / DGX Spark, `10de:2e12`, SM 12.1) | **Supported** | Linux `7.0.0-1019-nvidia` (in-module `kernel/mdev_compat.c`, Secure Boot MOK-signed), SEC2 EMEM COT v2 + `580.178.04/gsp_ga10x.bin`, 0FB unified memory, 5-level 57-bit GMMU v3 + 2 MiB `PD0.big` + ARM SMMUv3 up to 128 GiB, stock guest `580.196.07` (CUDA `13.0`), OpenGL 4.6 + Vulkan 1.4 + PyTorch + 2× DGX Spark `DeepSeek-V4.1-Flash` `TP=2` RoCE/`vhost-blk-uring` bare-metal parity |
| x86_64 + NVIDIA RTX 3090 (Ampere `GA102`, `10de:2204`, `24 GiB` GDDR6X) | **Experimental (Community Testing Needed)** | In-tree `vgsp.ko` (`v1.0.1`, `570.144`) ported from [`luke/open-iov-rs`](https://github.com/luke/open-iov-rs): FWSEC V3 RSA3K PKC BROM, `nvfw` Booter Load/Unload, `CORE_RESUME`, `0xc56f/0xc7b5/0xc797/0xc7c0`, `ga102-2g..20g` profiles, `32 GiB` Host PMA, ReBAR `256 MiB` BAR1 clamp. Needs physical RTX 3090 validation — see [04-rtx-3090-5090-testing-guide.md](04-rtx-3090-5090-testing-guide.md) |
| x86_64 + NVIDIA RTX 5090 (Blackwell PCIe `GB202`, `10de:2b85`, `32 GiB` GDDR7) | **Experimental (Community Testing Needed)** | In-tree `vgsp.ko` (`v1.0.1`, `570.144`) ported from [`luke/open-iov-rs`](https://github.com/luke/open-iov-rs): FSP EMEM ch0 COT v2 (`fmc-570.144.bin` ECDSA P-384), `0xca6f/0xcab5/0xcd97/0xcdc0`, 5-level 57-bit GMMU v3 over discrete GDDR7 Host PMA, `XAL_EP_BAR0_WINDOW` (`0x10fd40`), `gb202-4g..28g` profiles. Needs physical RTX 5090 validation — see [04-rtx-3090-5090-testing-guide.md](04-rtx-3090-5090-testing-guide.md) |
| x86_64 + Ada Lovelace consumer (in-tree `vgsp.ko`) | **Target** | Profile + measured hardware bring-up |
| x86_64 + Hopper / datacenter | **Target** | Requires MIG-aware policy for multi-tenancy |
| aarch64 + Grace-Hopper (`GH200`) / Grace-Blackwell (`GB200`/`GB300`) | **Target** | Builds directly on the verified GB10 aarch64 / Linux 7.0 / 5-level GMMU v3 port |
| Other NVIDIA generations | **Experimental** | Bring-up path documented in §5 |

The design direction is that **each new host platform should require
configuration + verification, not new code.** Today `vgsp.ko` supports
Turing (`TU104`), Ampere (`GA102`), Blackwell SoC (`GB10B`), and Blackwell PCIe
(`GB202`) from a single C codebase via runtime PCI device detection
(`enum vgsp_gpu_arch` / `nv_vgpu_find_parent_gpu()`), while external YAML
profile loading (`config/`) remains a design target (see §6).

## 3. Guest operating systems

| Guest | Status | Verified Capabilities |
|---|---|---|
| Linux `x86_64` (stock OpenRM `570.144` through `620.85.02`, `-vga none`) | **Reference** | Runtime wire-protocol auto-detection across all 7 OpenRM ABI epochs (`570`, `575`, `580`, `590`, `595`, `610`, `620+` incl. `MSGQ v2.0` register pointers, MCTP v1 `0x10` & MCTP v2 `0x18` framing, `GMCAPI`/`NVKV` init & suspend, 24B/40B `GSP_RM_CONTROL` headers, 5-layout `GspStaticConfigInfo` translation, `CONTINUATION_RECORD` sequence rules, `3212/3468B` FIFO, `2068/2112/2128B` INTR, `23072..81952B` KGR_SM_ORDER, and `368/376B` channel alloc layouts); live-verified with `nvidia-smi` + 64 MiB CUDA canary (`0` mismatches) + FP32/D2D bench on `570.144` (`4528–4706 GFLOP/s`, `314.8–318.1 GB/s`), `575.64.05` (`3979.6 GFLOP/s`, `315.7 GB/s`), `580.196.11` (`4203.4 GFLOP/s`, `318.2 GB/s`), `590.48.01` (`4372.7 GFLOP/s`, `313.9 GB/s`), `595.91.07` (`3978.9 GFLOP/s`, `318.1 GB/s`), `610.57.04` / CUDA 13.3 (`3988–4700 GFLOP/s`, `318.4 GB/s`, 5/5 reload cycles), and `620.85.02` / CUDA 13.5 (`4543.0 GFLOP/s`, `297.0 GB/s`); 15/15 CUDA 12.8 (`bad=0`), PyTorch (`21.79 TFLOPS`), vLLM CUDA Graphs (`104/439 tok/s`), OpenGL 4.6, Vulkan 1.4, DXVK-Native, multi-tenant isolation + zero-scrub (`leaked_words=0`), zero faults |
| Windows 10 `x86_64` (stock WHQL `572.83` `nvlddmkm.sys`, `-vga none`, Looking Glass KVMFR) | **Supported** | Direct3D 11 & 12, OpenGL 4.6, Vulkan 1.4, CUDA 12.8; Unigine Heaven 4.0 D3D11 (`60–77 FPS`) & OpenGL (`38+ FPS`); Crysis Remastered (Medium, `1280×800`) full Mission 1 desktop-to-beach gameplay & `RESTART LEVEL` with `0` graphical glitches and `0` GPU/MMU faults |
| Linux `aarch64` (stock `nvidia.ko` `580.196.07`, `virtio-iommu-pci`) | **Supported** | OpenGL 4.6 (`glmark2` 1,556 / 3,139 FPS peak), Vulkan 1.4 (`vkmark` 1,204 / 1,276 FPS peak), Geometry & Mesh Shaders, PyTorch SM 12.1 (`67.3 TFLOPS` FP8, 101% BM), CUDA canary + bench (`8425.7 GFLOP/s`, `231–232 GB/s` D2D, zero-scrub `leaked_words=0`, 16-instance sysfs budget checks), simultaneous triple coexistence, 2-node `DeepSeek-V4.1-Flash` `TP=2` at 96%–103% BM prefill & 113%–144% BM decode |
| Other Unix (FreeBSD, ...) | Out of scope until demand | |

**Guest rule:** the guest never contains Open-IOV code. No guest agent, no
driver patch, no VirtIO/software GPU fallback.

## 4. Hypervisors and transports

| Hypervisor | Status | Transport |
|---|---|---|
| [KVM](https://docs.kernel.org/virt/kvm/api.html) + [QEMU](https://www.qemu.org/docs/master/) ([VFIO `mdev`](https://docs.kernel.org/driver-api/vfio-mediated-device.html)) | **Reference** | VFIO `mdev` (native `mdev.ko` on 6.8; `mdev_compat.c` on 7.0) + `eventfd`/`irqfd` + DMA + optional `tools/vhost-blk-uring` |
| libvirt (`mdev` attach) | **Supported** | Same VFIO `mdev` transport via libvirt `<hostdev type='mdev'>` XML |
| [Xen](https://xenbits.xen.org/docs/) (incl. Argo / [OpenXT](https://openxt.org/)) | **Target** | Xen device model + [Grant Tables](https://wiki.xenproject.org/wiki/Grant_Table) + [Event Channels](https://wiki.xenproject.org/wiki/Event_Channel_Internals) |
| [Qubes OS](https://www.qubes-os.org/doc/) / Qubes Air | **Target** | Compartmentalized VMs; GPU per compartment |
| Cloud Hypervisor / crosvm | **Experimental** | Standard VFIO-based transport; needs validation |

The transport boundary (how the device registers with the hypervisor, how
guest memory is accessed, how interrupts are injected) is deliberately narrow
so new transports are a small, isolated implementation.

## 5. Adding a new combination

### 5.1 New GPU / hardware profile

1. Create a hardware profile: PCI IDs, BAR layout and sizes, memory geometry
   (FB size, BAR windows), engine inventory, interrupt topology, and the
   register values the guest driver validates during probe.
2. Run the evaluation ladder (see
   [`../05-operations/01-performance-correctness-security.md`](../05-operations/01-performance-correctness-security.md)).
3. Record the differences; prefer configuration over code.
4. Publish the profile, the evidence, and any workarounds.

**Risc-V GSP-RM debugger portability pipeline (experimental).**

<!-- change (2026-10-02): add the risc-v-gsp-rm-debugger portability pipeline to the new-GPU
procedure and point at the RUNBOOK/user guide; additive only. -->

Before the profile change lands, run the firmware-side pipeline from
`debug/risc-v-gsp-rm-vm/` and attach its output:
`./risc-v-gsp-rm-debugger.sh probe <image> --symbols <db> --record` for the first-touch map;
`./risc-v-gsp-rm-debugger.sh symbols export ...` for a provenance-carrying symbol DB;
`python3 harness/portability_matrix.py --target <reference> --target <candidate>
--out dumps/matrix-<candidate>` for per-pair sessions and `compare` reports;
then classify profile-versus-logic deltas with the decision table in
`debug/risc-v-gsp-rm-vm/docs/14-ADVERSARIAL-INTEROP-GUIDE.md` §4.1. The
command-level walkthrough is in the
[risc-v-gsp-rm-debugger user guide](../05-operations/04-risc-v-gsp-rm-debugger-user-guide.md); the
incident procedure, evidence expectations and rollback rules are in the
[Open-IOV Defensive Operations Runbook](../RUNBOOK.md) S5.

### 5.2 New firmware version

See [`../05-operations/02-debugging-and-maintenance-workflows.md`](../05-operations/02-debugging-and-maintenance-workflows.md) §4.1.
Firmware images are versioned under `firmware/<SERIES>-GSP/<VERSION>/` with
signatures and analysis artifacts. The defensive procedure, evidence bundle
and rollback rules for this path are in the
[Open-IOV Defensive Operations Runbook](../RUNBOOK.md) S1.

<!-- change (2026-10-02): cross-link the new firmware-version procedure to the
defensive-operations RUNBOOK S1; additive only. -->

### 5.3 New driver version

See the same document §4.2. The expected work per version is: run the trace,
diff the inventory, decode the differences against that version's reference
tree, add configuration/handlers, re-run the ladder.

## 6. Version matrix (maintained in the repository)

The version/hardware configuration lives in `config/`:

```
config/
  hardware/<arch>.yaml      # PCI IDs, BARs, memory geometry, engine lists
  versions/<driver>.yaml    # RPC/control inventories, capability tables
```

> **The `config/hardware/*.yaml` and `config/versions/*.yaml` files are
> design targets, not live configuration.** No code currently reads them:
> hardware/version selection is compile-time and the module is built for the
> TU104 profile. Treating the YAML surface as authoritative, or claiming
> "configuration-driven portability": is aspirational until the profiles are
> wired into the module's load path. There is no `profiles/` directory today;
> `config/` is the only profile surface.

**What "adding support" requires today** (TU104/570.144 is the reference):

1. New GPU: edit the compile-time hardware constants/table for the target
   (PCI IDs, BAR layout and sizes, memory geometry, engine inventory,
   interrupt topology, probe-time register values) and rebuild the module;
   the `config/hardware/*.yaml` file is documentation until the plumbing
   exists.
2. New driver/firmware family: capture the init trace, diff the
   RPC/control inventory, add version-keyed handlers, and register the
   firmware signature for runtime identification; the `config/versions/*.yaml`
   file is documentation until the plumbing exists.
3. Re-run the evaluation ladder and record the combination as
   "hardware X + driver family Y + firmware Z, tested at rung R on date D."
   Releases publish the table.

A profile is the *unit of support*: what is missing is the code that reads
the profile files, not the profile schema.

**Evidence expectations for adding support.**

<!-- change (2026-10-02): state the evidence required before a combination is
entered in the matrix, and link the RUNBOOK bundle checklist and risc-v-gsp-rm-debugger
portability pipeline; additive only. -->

A combination is entered in the matrix only with: the profile fields recorded;
the firmware/device pairing verified by hash and version string before any
debugging; a first-touch diff whose every changed address is explained as
profile or logic; a portability matrix report with per-pair `compare` results
and session hashes; the M1–M6 table with the reference-capture method and the
L2/L3 limits stated; and a supervised physical validation for the support
claim. "Tested and documented" is literal: an untested or simulator-only
combination stays **Target** or **Experimental**. The full bundle checklist
and fault tree are in the
[Open-IOV Defensive Operations Runbook](../RUNBOOK.md) §6–§7; the pipeline
commands are in the
[risc-v-gsp-rm-debugger user guide](../05-operations/04-risc-v-gsp-rm-debugger-user-guide.md).

### 6.1 Observed Driver & Firmware Anchors (Vendor-Internal, Not Guaranteed Forward-Compatible)

| Anchor Platform | Guest Driver (Observed) | Host Physical GSP Firmware (Observed) | Wire ABI Note |
|---|---|---|---|
| **Turing `TU104` (`x86_64` Linux)** | Stock NVIDIA **`570.144`** (CUDA `12.8`, md5 `ed5b2fc0044df6052df1d5113754c499`) | `nvidia/tu102/gsp/gsp-570.144.bin`; host oracle `570.211.01` | Observed `v03_00` GSP-RM RPC + Turing 4-level VER2 GMMU (2026-10..12) |
| **Turing `TU104` (`x86_64` Windows 10)** | Stock WHQL NVIDIA **`572.83`** (`nvlddmkm.sys`, WDDM, CUDA `12.8`) | `nvidia/tu102/gsp/gsp-570.144.bin` | Observed `v03_00` GSP-RM RPC + WDDM VidMm paging + 128 GR0 lanes + user COPY1/async-CE promotion (2026-12) |
| **Blackwell `GB10` (`aarch64` Linux)** | Stock NVIDIA **`580.196.07`** open kernel modules (CUDA `13.0`) | `nvidia/580.178.04/gsp_ga10x.bin` (`.fwsignature_gb20y`) + `gb20b_boot_bundle.bin` | Observed `v03_00` GSP-RM RPC + SEC2 EMEM COT v2 + Blackwell 5-level VER3 GMMU + `CA6F` GPFIFO (2026-12) |

* **Versioned vendor-internal surface:** The RM ioctl / class / control and
  GMMU interfaces are internal to each driver/firmware family: **not**
  vendor-documented stable ABIs. Every new driver series or silicon generation
  must be verified against the evaluation ladder and recorded with its exact
  date and version before claiming support. See
  [`../../userspace/cuda/docs/03-driver-and-gpu-interface.md`](../../userspace/cuda/docs/03-driver-and-gpu-interface.md).

### 6.2 Engine-list portability

The engine inventory, and how it is filtered by the class list (classDB), are
per-architecture and per-driver data. An earlier gap was concrete: a missing
async copy engine (`COPY14`) blocked context creation until the inventory was
completed, and it showed why the inventory belongs in the hardware
profile, validated against the host oracle per combination. For the
re-analysis workflow see
[`../../userspace/cuda/docs/07-version-upgrade-playbook.md`](../../userspace/cuda/docs/07-version-upgrade-playbook.md);
start at
[`../../userspace/cuda/READ-ME-FIRST.md`](../../userspace/cuda/READ-ME-FIRST.md).

## 7. Architecture properties that enable portability

| Property | Why it matters |
|---|---|
| No architecture-specific assumptions in the memory model | x86_64 and aarch64 hosts share the same code |
| RPC/handler layer keyed by version | new driver families are additive |
| Hardware constants in profiles | new GPUs are data |
| Transport behind a narrow interface | KVM today, Xen/Argo/Qubes tomorrow |
| Guest-independent design | Windows and Linux guests share the same host code |
| Firmware analysis toolchain is version-generic | new firmware is analyzed with the same scripts |

These are design properties, not a description of the current build: today the
module is compiled for one profile (TU104) and the `config/` YAML is not on the
load path (see §6).

## 8. Known portability risks

| Risk | Mitigation |
|---|---|
| Page-size/cache-attribute differences on aarch64 | keep memory model abstract; test on Grace early |
| Windows driver ROM/VBIOS expectations | explicit ROM/VBIOS provisioning in the device profile; measured bring-up |
| Xen interrupt/memory interfaces differ | narrow transport interface + Xen backend plan |
| Vendor ROMs and laptop firmware variants (GB10/Surface) | profile system supports per-device overrides |
| Driver-family drift (580/610+) | version-keyed handlers; matrix-driven testing |
