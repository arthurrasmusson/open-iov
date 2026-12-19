# Open-IOV vGSP

**Open-IOV is an open-source GMMU hypervisor for NVIDIA GPUs.** Share one
physical GPU across Linux and Windows KVM guests with completely unmodified
stock drivers and no proprietary vGPU license.

> **[Join the Open-IOV Community Discord](https://discord.gg/Rb9K9DYxKK)** —
> for users and developers: come here if you need install or setup support,
> want to help test new hardware, are building software that uses our APIs, or
> are a kernel developer looking to contribute.

Unlike API-remoting or paravirtualized GPUs that translate graphics and
compute calls in host software, Open-IOV uses the GPU's own **GMMU page
tables** and hardware channel scheduling to isolate guest memory and execute
native CUDA, Direct3D, OpenGL and Vulkan directly on silicon. Unlike
proprietary **NVIDIA vGPU (GRID / VGX)**, it needs no special guest drivers,
no license server and no datacenter-only card: one open-source Linux module
(`vgsp.ko`) runs on GPUs you already own.

[Quick start](#quick-start) · [Supported hardware](#supported-hardware) · [Choose where to run](#choose-where-to-run) · [Architecture](#how-it-works) · [Portability](#portability-across-gpus-and-firmware) · [Documentation](docs/README.md) · [Wiki](https://open-iov.org/) · [Contribute](#contribute)

![Open-IOV vGSP. The vgsp.ko module loads first, boots the physical GSP and presents virtual GPUs to stock drivers. The GMMU separates their address spaces. One example shows Windows VM (Direct3D 11/12, Vulkan, OpenGL, CUDA) and Linux VM (CUDA, Vulkan, OpenGL, DXVK) in KVM guests alongside native Linux host (OpenGL, Vulkan, CUDA).](assets/readme-topology.png)

*One example with experimental host acceleration. The illustration includes a
frame from the native OpenGL demo. [Looking Glass](wiki/Looking-Glass-KVMFR.md)
can show each guest in a window on the Linux desktop.*

## Quick start

Give **one powered-off Linux VM** a **2 GiB virtual GPU** in five steps.
This walkthrough uses Ubuntu 24.04 on x86_64 with a Q35 guest and a Turing
TU104 GPU. Keep the host desktop on an integrated GPU (or run headless) for
your first run. On Arm64, follow the
[DGX Spark instructions](docs/02-getting-started/01-install-and-first-run.md)
for firmware, guest memory and `virtio-iommu-pci`.

**Before you begin:**
- Enable CPU virtualization and the IOMMU in your system firmware.
- Check your GPU against [Supported hardware](#supported-hardware).
- Have a guest VM you can already reach over SSH, then power it off.

### 1. Prepare the host and VM

```bash
sudo apt update
sudo apt install git build-essential linux-headers-$(uname -r) uuid-runtime \
  qemu-kvm libvirt-daemon-system libvirt-clients virt-manager
sudo virt-host-validate qemu
sudo virsh -c qemu:///system list --all
```

**New to KVM?** [Install libvirt](https://documentation.ubuntu.com/server/how-to/virtualisation/libvirt/)
and use [virt-manager](https://virt-manager.org/) to create a VM on the
**QEMU/KVM system** connection. Install the guest OS as usual, confirm you
can reach it over SSH, then shut it down. Already have a VM? Use its name
from `list --all` in step 4.

### 2. Install Open-IOV and initialize the GPU

Build the [1.0.6 release](https://github.com/arthurrasmusson/open-iov/releases/tag/1.0.6)
from source and run the rootless checks (`47/47` assertions; this does not claim the GPU yet):

```bash
git clone --branch 1.0.6 https://github.com/arthurrasmusson/open-iov.git
cd open-iov
make kernel
make test-fast
```

**Prefer automatic kernel-upgrade rebuilds on Debian or Ubuntu?** Download
the release's DKMS package and `.sha256` checksum instead, verify the digest,
run `sudo apt install ./vgsp-dkms_1.0.6_all.deb`, and check `dkms status vgsp`.
Secure Boot requires a module signed by an enrolled key.

**Load `vgsp.ko` first for the shared GPU.** A running display server must
release the physical card before the module can take ownership. See the
[release walkthrough](wiki/Install-and-First-Run.md) and follow **Path B** in
[Install and First Run](docs/02-getting-started/01-install-and-first-run.md)
for the board-specific firmware and options to pass to `sudo insmod kernel/vgsp.ko`
or `sudo modprobe vgsp` (DKMS). Complete the
[physical startup checks](docs/eng-ops.md#103-the-routine-supervised-cycle),
including the Turing RM steps `5 → 3 → 4`, then verify state:

```bash
sudo grep -E '^(stage|rm_call|faults):' /sys/kernel/debug/vgsp/gsp-phys-state
```

On this Turing setup, look for `rm_init_done=1`, `stage=4`, `last_ret=0` and
`faults: seen=0`. If a step fails, check the [runbook](docs/RUNBOOK.md) before
proceeding.

### 3. Create a virtual GPU

Find the physical card with `lspci -Dnn` and substitute its address below.
Each profile reports how many more instances fit in the remaining memory
budget:

```bash
GPU=0000:01:00.0
TYPES=/sys/bus/pci/devices/$GPU/mdev_supported_types
for profile in "$TYPES"/*; do
  printf '%s: %s available\n' "${profile##*/}" "$(cat "$profile/available_instances")"
done
```

Pick an available profile, create a transient device and **save the printed
UUID** (it identifies the GPU slice, independently of the VM's own UUID):

```bash
UUID=$(uuidgen)
printf '%s\n' "$UUID" | sudo tee "$TYPES/pci-nvidia-vgpu-turing-2g/create"
```

### 4. Attach the slice to the guest

```bash
VM=ubuntu-gpu  # Replace with your VM name
sudo virsh -c qemu:///system edit "$VM"
```

Add this [host device](https://libvirt.org/formatdomain.html#host-device-assignment)
inside `<devices>`, replacing the example UUID with yours. The second address
places the device behind an unused [Q35 PCIe root port](https://libvirt.org/pci-hotplug.html#q35-machine-type).
Here the port has `index='2'`, so `bus='0x02'`. Match the
[controller index](https://libvirt.org/pci-addresses.html) in your VM:

```xml
<hostdev mode='subsystem' type='mdev' model='vfio-pci' display='off'>
  <source>
    <address uuid='a834ab4c-9df2-4a86-bcc6-28c670dbeca1'/>
  </source>
  <address type='pci' domain='0x0000' bus='0x02' slot='0x00' function='0x0'/>
</hostdev>
```

<details>
<summary>Using QEMU directly or configuring shared guest RAM?</summary>

For a [direct QEMU launch](https://www.qemu.org/docs/master/system/introduction.html#running),
these are the equivalent device arguments for an x86_64 Q35 machine. Use a
free slot and a unique port ID. `-vga none` removes the emulated VGA fallback.

```text
-device pcie-root-port,id=vgpuport,chassis=1,slot=1,bus=pcie.0
-device vfio-pci,bus=vgpuport,sysfsdev=/sys/bus/mdev/devices/$UUID,display=off
-vga none
```

For the file-backed Turing setup, give each VM its own preallocated, shared
RAM file. See [libvirt memory backing](https://libvirt.org/formatdomain.html#memory-backing).
Start paused (`virsh start --paused` or QEMU `-S`). After VFIO opens the device,
register the VM's actual RAM ranges in `gsp-phys-guest-ram`, keyed by its mdev
UUID, before resuming. The [reference launcher](tools/test_multi_tenant.py#L296-L310)
shows the low and high RAM ranges for its Q35 layout. Use the memory map of
your own VM. This file is separate from the display's shared memory.

</details>

### 5. Start the guest and verify acceleration

Start the VM with `sudo virsh -c qemu:///system start "$VM"` (use `resume` if
already paused and configured). Install the stock NVIDIA driver **inside the
guest** and run `nvidia-smi` to confirm the device and driver. Then verify
your workload:

| Goal | Check inside the VM |
| --- | --- |
| CUDA or inference | With CUDA-enabled PyTorch, run `python3 -c 'import torch; print(torch.ones(4, device="cuda").sum().item())'`. Expect `4.0`. |
| Linux graphics | Run `glxinfo -B` or `vulkaninfo --summary` in the guest desktop. Check that the renderer is NVIDIA. |
| Windows graphics | Install the signed Windows driver. Check the adapter in Device Manager and the Display tab in `dxdiag`. |

**Viewing guest desktops:** Set up a separate [IVSHMEM region](https://looking-glass.io/docs/stable/install_libvirt/)
per VM. The [Looking Glass capture app](https://looking-glass.io/docs/stable/install_host/)
runs in the guest and its [viewer](https://looking-glass.io/docs/stable/install_client/)
runs on the host (use a capture build compatible with each guest OS).
`display='off'` disables QEMU's own display path for this device while
leaving guest rendering available.

**Adding more VMs or tearing down:** Repeat steps 3 and 4 with a fresh UUID
for each additional VM. To keep a device across boots, see
[persistent mediated devices](https://libvirt.org/drvnodedev.html#mediated-devices-mdevs).
For a temporary setup, shut down the guest, remove its `<hostdev>` entry and
[release the slice](docs/02-getting-started/01-install-and-first-run.md#7-observing-vgspko-telemetry--clean-teardown).
After the last client exits, `vgsp.ko` can hand the physical GPU back to the
stock host driver; verify the original PCI address with `nvidia-smi`.

<details>
<summary>Enable the experimental host device for bare-metal or hybrid use</summary>

The [virtual host device](wiki/Host-Video-Output.md) ships in `v1.0.5` behind a
dual feature flag (disabled by default at both build and load time:
`VGSP_EXP_HOST_VIDEO=0`, `vgsp_exp_host_video=0`). Build the opt-in variant
**after** `make test-fast`, which restores the default build:

```bash
make test-fast
make -C kernel VGSP_EXP_HOST_VIDEO=1 VGSP_DEBUG=0
```

At physical GPU startup, add `vgsp_exp_host_video=1` (plus `vgsp_exp_host_vram_mb=1280`
and `vgsp_exp_host_disp_passthrough=1` for discrete host display) to the board's
module options. The [host device implementation](kernel/vgsp_host_video.c) creates a
software PCI domain (`8000:00:00.0`). Once it appears, the stock host `nvidia.ko` can
bind to the new function. Use `nvidia-uvm` for CUDA and `nvidia-modeset` plus
`nvidia-drm modeset=1 fbdev=0` (after starting `nvidia-persistenced`) for display.
Check the binding with `lspci -Dnnk`.

For host-only operation, run your application on Linux. For hybrid operation,
attach guest slices as above. The [display acceptance checks](tests/acceptance/t/08-host-video.sh)
cover the virtual device, CUDA initialization, display forwarding and GPU faults.

</details>

## Supported hardware

| Hardware | Status | Documented configurations |
| --- | --- | --- |
| GeForce RTX 2080 SUPER, Turing TU104 | Reference | Linux 6.8 on x86_64. Linux CUDA, PyTorch, OpenGL, Vulkan and DXVK; Windows 10 WDDM, Direct3D 11/12 and CUDA. |
| DGX Spark, Blackwell GB10 | Supported | Linux 7.0 on Arm64 with unified memory. Linux guests and two-node DeepSeek-V4.1-Flash-1017 inference with `TP=2`. |
| RTX 3090 (GA102) and RTX 5090 (GB202) | Experimental | Community ports based on [Luke Hubbard's Rust implementation](https://github.com/luke/open-iov-rs). [Physical testing needed](docs/06-portability/04-rtx-3090-5090-testing-guide.md). |

Check the [hardware and driver matrix](wiki/Hardware-Software-Matrix.md)
for tested combinations. Host acceleration is experimental even on reference
hardware. The Turing example uses Reverse PRIME for an external display. The
GB10 host example is for compute.

<details>
<summary>What has run on real hardware?</summary>

These are individual [reference runs](docs/README.md#2-where-is-the-project-today-v105-2026-12-17),
not simultaneous results from the illustrated desktop unless stated otherwise.
A memory quota does not reserve a fraction of the GPU's compute time.

| Workload | Observation |
| --- | --- |
| Linux on TU104 | 15/15 CUDA checks passed. PyTorch FP16 matrix multiplication reached 21.79 TFLOPS. |
| Windows 10 on TU104 | Unigine Heaven 4.0 ran at 60 to 77 FPS with Direct3D 11 and a stock WDDM driver (`572.83` and `621.47`). |
| Two TU104 guests | The 64 MiB reuse test found zero words matching the previous tenant's pattern. The sibling VM's canary had zero mismatches under 32-stream load (`0` faults, clean host rebind). |
| 3-hour 3-OS hybrid soak on TU104 (`v1.0.5`) | 297/297 consecutive cycles (`10,802 s`) running Host `620.73.04-open` (BenQ `2560x1440@60Hz` Reverse PRIME + CUDA/VK/GL) + Win10 `621.47` (D3D11/D3D12/VK/GL/CUDA/Heaven) + Linux `620.85.02` (CUDA/VK/GL/Heaven) simultaneously with `0` GPU faults and flat VRAM/ioremap counters. |
| Two DGX Spark GB10 nodes (`v1.0.5`) | DeepSeek-V4.1-Flash-1017 (`TP=2`) passed 90-min `EXP=0` (49/49) + 2-VM multi-tenant (`39,375.7 GFLOP/s`, Jain `0.941`) + `EXP=1` host+VM coexistence + 90-min `EXP=1` (49/49, `pp32k` up to `2999.7 tok/s`), `0` faults on both nodes. |

</details>

## Choose where to run

With whole-device PCI passthrough, one VM gets the card. With Open-IOV, each
guest gets a **VFIO mediated device** (`mdev`). You choose its memory profile
and attach it with QEMU or libvirt. The guests share the physical engines.
The number of devices depends on the profiles and available memory.

| Setup | What gets a GPU | When to use it |
| --- | --- | --- |
| **VMs** (standard build) | One `mdev` per guest | Run headless compute, a graphics workstation or both. Keep the host display on a separate GPU. |
| **Per-application microVMs** (deployment pattern) | A small PCIe-capable KVM guest and its own `mdev` for each application | Give a renderer or a CUDA worker its own OS, dependencies and GPU memory budget. |
| **Bare-metal host** (experimental) | A virtual PCIe device on the Linux host | Run applications directly on Linux through Open-IOV, without a VM or QEMU. |
| **Hybrid** (experimental) | The host device and one `mdev` per guest | Keep a native desktop, a Windows graphics app and a Linux CUDA job running together. |
| **Distributed compute** | A GPU on each node | Connect workers across hosts with [RoCE](wiki/P2PDMA-and-RoCE-RDMA.md). |

**A microVM can live as long as one job.** For example, boot a minimal Linux
guest with the stock driver, mount the input scene, run a renderer, collect
the frames and release the device after shutdown. The VM is the unit of
separation. Two programs inside one VM do not get independent vGPUs
automatically. This [deployment pattern](wiki/GPU-Deployment-Models.md) needs
a machine model with PCIe and VFIO `mdev` support, such as QEMU Q35.

**Moving a CUDA job to the host?** Linux can use the same `nvidia.ko`,
`nvidia-uvm.ko` and compatible CUDA libraries in either place. In the
experimental host mode, the driver discovers a virtual PCIe function directly
on Linux. QEMU is only in the guest path.

## How it works

Open-IOV is a **Type-1 GPU hypervisor**. Its Linux kernel module, `vgsp.ko`,
owns the physical GPU and boots its firmware **before the NVIDIA drivers bind
to their virtual devices**. That's what Type-1 means here: even the host's
NVIDIA driver sits above the GPU hypervisor. KVM remains the system hypervisor,
QEMU presents the VM's hardware, and libvirt manages its lifecycle.

### One module, two roles

On a supported NVIDIA GPU, the **GPU System Processor (GSP)** runs firmware
called **GSP-RM**. Its Resource Manager (RM) handles requests such as creating
a command channel or setting up an address space. Open-IOV speaks that protocol
in both directions:

1. **Server to the drivers.** Each guest sees a virtual GPU through VFIO.
   Linux `nvidia.ko` and Windows `nvlddmkm.sys` act as RM clients of their own
   virtual GSP (vGSP). In host mode, the host's `nvidia.ko` binds to a separate
   virtual PCIe function, for example `8000:00:00.0`. It's an RM client of the
   same emulated interface, with no VM in its path.
2. **Client of the physical GSP.** `vgsp.ko` answers requests about virtual
   state locally. When a driver needs a physical resource, the module translates
   the request and issues it through its own RM session with the real GSP.

**Emulate the interface. Pass through the work.** Once the channels and memory
mappings are in place, the physical GPU executes the shaders, CUDA kernels and
copies submitted by the applications. The host and guest drivers,
GPU firmware, KVM and QEMU need no patches. No Open-IOV driver goes in the
guest, and Open-IOV requires no proprietary vGPU license.

[Follow a request from boot to shutdown](wiki/diagrams/rendered/Open-IOV-GSP-Dual-Mode-Protocol.png) · [GSP-RM protocol](wiki/GSP-and-GSP-RM.md) · [GPU execution](wiki/Execution-Plane.md)

### Portability across GPUs and firmware

Open-IOV is built as an independent IP block designed to compose cleanly with
KVM/QEMU, libvirt and [Looking Glass](wiki/Looking-Glass-KVMFR.md). The GPU
interface lives in `vgsp.ko`. Other [integration targets](wiki/Projects.md)
include Xen, Qubes OS / Qubes Air and OpenXT / Argo.

Open-IOV shares one execution model across GPU microarchitectures: create a
channel, give it an address space, execute commands and report completion.
Three things can change independently:

| What changes | What the implementation adapts |
| --- | --- |
| GPU and memory architecture | The [PCI device selection](kernel/include/nvidia-vgpu-vfio.h#L44-L88) distinguishes the GPU family from the memory system. Turing TU104 uses discrete GDDR6 and GMMUv2. Blackwell GB10 uses unified memory, GMMUv3 and an Arm SMMU. Both use the same VM attachment model. |
| Guest driver | The [virtual RM server](kernel/gsp_rm_emulation.c#L6904-L6933) recognizes multiple message layouts. For example, it distinguishes 24-byte and 40-byte control headers using the message and parameter lengths. |
| Physical GSP firmware | The [physical client](kernel/gsp_phys_booter.c) boots firmware matched to the board and speaks its version of the protocol. The guest driver and physical firmware can follow different release schedules. |

**Future GSP firmware** follows the same [porting procedure](wiki/Porting-vGSP.md).
Compare boot, queue framing, control layouts and replies with a known working
pair. Adapt the affected path, then verify driver initialization, real
workloads, memory isolation and clean teardown on the target hardware.
These internal interfaces can change, so support applies to
[tested combinations](#supported-hardware).

### Same address, different memory

Suppose a shader in Windows and a CUDA kernel in Linux both read GPU address
`0x40002A`. Which byte comes back? **The active channel selects a page-table
root.** Open-IOV preserves the virtual address embedded in the command or
data structure, but builds the hardware mappings from the owning virtual
GPU's backing pages. The GPU memory management unit (GMMU) can then translate
the same number to a texture in one VM and a tensor in another.

![A guest CPU uses its MMU and KVM second stage. A GPU uses its own GMMU to reach local VRAM or a DMA address. For translated DMA the IOMMU or Arm SMMU maps that address to system RAM. Two GPU page tables map 0x40002A to byte 42 of different pages.](assets/gmmu-isolation.svg)

The **CPU MMU** translates a process address, with a second stage managed by
KVM for a guest. The **GMMU** starts from a GPU address. Access to local VRAM
stays on the GPU. For translated DMA to system RAM, the **IOMMU** (an **SMMU**
on Arm) also checks the device's mapping. A device DMA domain can serve
multiple GPU contexts, so the host still has to check page ownership.

<details>
<summary>Walk 0x40002A through GMMUv2 and GMMUv3</summary>

For a 4 KiB page, the low 12 bits are the byte offset: `0x02A`, or 42.
The next nine bits select page table entry (PTE) 0. Bits 28 through 21 select
page directory entry (PDE) 2 at the last directory, PD0. All higher indices
are zero in this example. Turing starts at PD3. Blackwell GB10 adds PD4
and widens PD3, extending the virtual address from 49 to 57 bits.

![GPU directory indices, page index and offset for 0x40002A. GMMUv2 stores the system page number at bits 53:8 and GMMUv3 at 51:12. Both give 0x1234502A for the example page base 0x12345000.](assets/gmmu-page-walk.svg)

The [guest walker](kernel/gsp_phys_verbatim.c#L2979-L3110) resolves a single
address. The [mirror builder](kernel/gsp_phys_verbatim.c#L3496) constructs
the mappings the physical GPU uses. On GB10, [one 2 MiB leaf](kernel/gsp_phys_verbatim.c#L2791-L2941)
can replace 512 small entries when attributes match and the DMA mapping is
contiguous and aligned. The walk then ends at PD0. See the
[worked page walks](wiki/GMMU-Page-Walks.md) for both entry formats and the
64 KiB path.

</details>

**Quotas limit capacity. Page tables limit reach.** Before a page changes
owners, the host needs to retire outstanding work, remove the old mapping
and invalidate cached translations. On Turing the copy engine also scrubs
eligible VRAM before reuse. The [multi-VM suite](tools/test_multi_tenant.py) checks budgets,
reuse and integrity under load. These checks cover specific workloads;
hostile multi-tenancy still needs independent review.
[Isolation design](wiki/GMMU-Multi-Tenant-Protection.md) · [Security policy](SECURITY.md)

## Contribute

A useful first contribution can be as small as a reproducible observation.
Pick a question close to your work:

| Area | First contribution | Start here |
| --- | --- | --- |
| **NVIDIA drivers and firmware** | Compare the first channel allocation on two driver versions. Which requests can the virtual RM answer locally? | [NVIDIA GSP overview](https://download.nvidia.com/XFree86/Linux-x86_64/560.28.03/README/gsp.html) · [Driver lifecycle](docs/03-architecture/07-driver-lifecycle-field-guide.md) |
| **Linux, KVM and libvirt** | Reproduce a guest boot and clean device release on Fedora or Red Hat Enterprise Linux. Share the kernel and QEMU versions, sanitized domain XML and binding results. | [VFIO mediated devices](https://docs.kernel.org/driver-api/vfio-mediated-device.html) · [Porting guide](docs/06-portability/03-device-validation-and-porting-sequence.md) |
| **GPU and firmware ports** | Record the PCI ID, memory type, firmware version, kernel and guest driver. Identify the first point where behavior differs from a tested combination. | [Hardware matrix](wiki/Hardware-Software-Matrix.md) · [Firmware workflow](docs/05-operations/02-debugging-and-maintenance-workflows.md#41-new-firmware--driver-version-upgrade-runbook) |

### A possible upstream integration: Nova-Core

The Linux [Nova-Core (`nova-core`) driver](https://docs.kernel.org/gpu/nova/index.html#nova-core)
provides common hardware and firmware interfaces for higher-level drivers.
Today `vgsp.ko` initializes the physical GSP itself. An open question is whether
Open-IOV could use upstream `nova-core` for GSP initialization while keeping
virtual devices, per-client mappings and guest protocol handling in `vgsp.ko`.
This is a [proposal](https://github.com/arthurrasmusson/open-iov/issues/10),
not an installation requirement.

[Open an issue](https://github.com/arthurrasmusson/open-iov/issues) · [Contributing guide](CONTRIBUTING.md) · [Testing and CI](docs/07-developers/04-testing-and-ci.md) · [Join the community](https://discord.gg/Rb9K9DYxKK)

<details>
<summary>Explore the source and engineering notes</summary>

| Area | Code and reading |
| --- | --- |
| GPU ownership and virtual PCIe devices | [Host module](kernel/) · [Physical GPU integration](docs/03-architecture/08-physical-gpu-integration.md) · [Host device](kernel/vgsp_host_video.c) |
| Address translation and command submission | [GPU page tables](docs/03-architecture/05-gmmu-amap-hal-gr.md) · [Execution plane](kernel/gsp_phys_verbatim.c) · [Scheduling](docs/03-architecture/10-interaction-and-scheduling.md) |
| Building and testing | [DKMS](packaging/dkms/) · [Userspace tests](userspace/tests/) · [Acceptance suite](tests/acceptance/) · [Firmware workbench](docs/05-operations/04-risc-v-gsp-rm-debugger-user-guide.md) |
| Project resources | [Wiki](https://open-iov.org/) · [Technical article](https://vgpu.io/blog/open-iov-vgsp/) · [Ecosystem](wiki/Projects.md) · [Git mirror](https://git.vgpu.io/open-iov.git/) · [Bill of materials](SBOM.md) |

</details>

## License

[BSD-3-Clause](LICENSE) for userspace, tools and scripts. Linux kernel modules
are GPL-2.0. Per-file SPDX identifiers govern. Published wiki content is
CC-BY-4.0. NVIDIA drivers and firmware are distributed separately under their
own terms. [Licensing details](docs/09-reference/legal-and-licensing.md)
