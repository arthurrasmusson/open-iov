# Install and First Run

> **Goal:** Build `vgsp.ko` (`1.0.0`), verify host unit/regression tests,
> create a virtual GPU (`mdev`), and run **stock, unmodified NVIDIA Linux or
> Windows 10 drivers** inside a KVM/QEMU guest on **x86_64 Turing (`570.144`
> Linux / `572.83` Windows 10 WDDM)** or **aarch64 Blackwell DGX Spark GB10
> (`580.196.07`)**, with zero VirtIO/software GPU fallback (`-vga none`).
>
> **Safety prerequisite:** Before claiming a physical host GPU for live
> execution, read the supervised operational safety checklist and clean-release
> rules in [`../eng-ops.md`](../eng-ops.md) (Part II) and
> [`../RUNBOOK.md`](../RUNBOOK.md). Never enable `gsp_phys_repower`.

Status: **`v1.0.0` (2026-12-11)**.

---

## 1. Prerequisites

### Host (Validated Reference & Supported Platforms)

| Requirement | Reference: x86_64 Turing (`TU104`) | Supported: aarch64 Blackwell (`DGX Spark GB10`) |
|---|---|---|
| **OS & Kernel** | Ubuntu 22.04 / 24.04, Linux `6.8` (native `mdev.ko`) | Ubuntu 24.04 `aarch64`, Linux `7.0.0-1019-nvidia` (in-module `kernel/mdev_compat.c` compiled automatically when `!CONFIG_VFIO_MDEV`) |
| **GPU Silicon** | Turing RTX 2080 / 2080 SUPER / 2080 Ti (`10de:1ed3` / TU104) | NVIDIA GB10 / GB20B (`10de:2e12`, SM 12.1, 0FB coherent unified memory) |
| **Host Firmware** | Stock `nvidia/570.144` GSP image (`gsp_tu10x.bin`) | Stock `nvidia/580.178.04/gsp_ga10x.bin` (carries `.fwsignature_gb20y`) + extracted `gb20b_boot_bundle.bin` |
| **IOMMU** | `intel_iommu=on` or `amd_iommu=on` ([Linux VFIO docs](https://docs.kernel.org/driver-api/vfio.html)) | ARM SMMUv3 + `CONFIG_VFIO`, `CONFIG_IOMMUFD` |
| **Secure Boot** | Optional | Enroll Open-IOV MOK key (`mokutil --import`) so signed `vgsp.ko` loads under Secure Boot ([Linux module signing](https://docs.kernel.org/admin-guide/module-signing.html)) |
| **Display / GPU Isolation** | Keep host desktop on iGPU (e.g., Intel UHD `i915`) so physical NVIDIA GPU sits at `0 MiB` before claim | Stop `nvidia-persistenced` / `gnome-remote-desktop` so host `nvidia` unbinds cleanly |
| **Hypervisor** | `qemu-system-x86_64` + KVM (libvirt optional) | `qemu-system-aarch64` + KVM (`virtio-iommu-pci`) |

See [`../06-portability/hardware-software-matrix.md`](../06-portability/hardware-software-matrix.md)
for the complete support ladder (including the community Rust RTX 3090 fork at
`luke/open-iov-rs`).

### Guest

* **Linux (`x86_64` or `aarch64`):** Ubuntu 24.04 running the **stock,
  unmodified NVIDIA Linux driver** (`570.144` on Turing; `580.196.07` on GB10).
* **Windows 10 (`x86_64` Turing):** Stock Windows 10 `x86_64` VM running the
  **stock, WHQL-signed NVIDIA Windows driver (`572.83`)** with **Looking Glass
  KVMFR** (`ivshmem-plain` + SPICE audio/input/clipboard, `-vga none`, OVMF).
* **Zero Open-IOV code in the guest**: no patched drivers, no custom guest
  agent, and `-vga none` in QEMU so no VirtIO/QXL/software GPU exists in the VM.

---

## 2. Clone, Build & Verify (Rootless Fast Gate)

```bash
# Clone release tag 1.0.0 from GitHub or the self-hosted mirror:
git clone --branch 1.0.0 https://github.com/arthurrasmusson/open-iov.git
# Mirror: git clone --branch 1.0.0 https://git.vgpu.io/open-iov.git
cd open-iov

# 1. Build vgsp.ko (auto-detects Linux 6.8 native mdev vs Linux 7.0 mdev_compat)
make kernel

# 2. Build userspace library and host tests
make userspace

# 3. Run rootless static & regression suite (36/36 assertions must pass)
make test-fast

# 4. Optional (for high-IOPS virtual NVMe / Engram LLM workloads):
make -C tools/vhost-blk-uring
```

On Secure Boot hosts (such as DGX Spark Linux `7.0`), sign `kernel/vgsp.ko`
with your enrolled MOK key using `/usr/src/linux-headers-$(uname -r)/scripts/sign-file`.

---

## 3. Load `vgsp.ko` & Create a Virtual GPU (`mdev`)

### Path A: Standalone Emulated Control Plane (Quick Bring-Up)

```bash
./scripts/stack_manager.sh status        # inspect loaded modules and mdevs
./scripts/stack_manager.sh load-stack    # vfio/mdev prereqs -> vgsp.ko
./scripts/stack_manager.sh mdev-create   # create a mediated vGPU device
./scripts/stack_manager.sh mdev-list     # inspect /sys/bus/mdev/devices/
```

### Path B: Supervised Physical Backend (Full Hardware Compute & 3D Execution)

To execute guest CUDA, PyTorch, vLLM, OpenGL 4.6, and Vulkan 1.4 workloads on
real physical silicon, `vgsp.ko` claims exclusive ownership of the physical GPU
(while the distribution `nvidia` driver remains installed and unmodified,
temporarily unbound) and boots the physical GSP-RM session:

* **Turing TU104 (`x86_64`, Linux & Windows 10):** Load with physical backend
  enabled (`gsp_phys_gpu=1 gsp_phys_hazard_ack=1 gsp_phys_boot=1
  gsp_phys_fw=nvidia/tu102/gsp/gsp-570.144.bin gsp_phys_gddr6_vram=1
  gsp_phys_perf_boost=1 gsp_phys_verbatim_gl=2 gsp_phys_verbatim_ce=1
  gsp_phys_verbatim_cuda=1 bar1_mmu=1`), adding `vdisp_display_fuse=1
  vdisp_pci_dev=0x1e81 vdisp_pci_subdev=0x13a0` for Windows 10 WDDM virtual
  display / Looking Glass guests, arm the RM-call ladder (`5 -> 3 -> 4` via
  `/sys/kernel/debug/vgsp/gsp-phys-rm-call`), and create a Turing profile mdev
  (`pci-nvidia-vgpu-turing-{1g,2g,4g}`).
* **Blackwell GB10 (`aarch64`, DGX Spark):** Ensure `power/control=on` on
  `000f:00:00.0` & `000f:01:00.0`, extract `gb20b_boot_bundle.bin` via
  `scripts/extract_gb20b_bundle.py`, load MOK-signed `vgsp.ko` with
  `gsp_phys_gpu=1 gsp_phys_hazard_ack=1 gsp_phys_boot=1
  gsp_phys_fw=nvidia/580.178.04/gsp_ga10x.bin gsp_phys_verbatim_gl=2
  gsp_phys_verbatim_cuda=1 gsp_phys_verbatim_ce=1 gsp_phys_verb_pte_smart=1`,
  and create an mdev from `pci-nvidia-vgpu-gb10-{4g,8g,16g,128g}` (or
  `nvidia-nvidia-vgpu-gb10-128g`).
* **Multi-tenant validation (optional):** Run
  `sudo python3 tools/test_multi_tenant.py --arch turing --mode all --vm-counts 1,2`
  to verify global sysfs VRAM budget accounting, overcommit rejection,
  post-teardown zero-scrub (`leaked_words=0`), 2-VM concurrent isolation, and
  noisy-neighbor fault containment.

> **Module parameter stability notice:** The `gsp_phys_*` bring-up parameters
> are documented development controls while canonical defaults stabilize; see
> [`../../wiki/Interfaces-and-Stability.md`](../../wiki/Interfaces-and-Stability.md)
> and [`../eng-ops.md`](../eng-ops.md) (Part II) for exact supervised cycle
> recipes and clean-release checks.

---

## 4. Launch a KVM/QEMU Guest

Attach the created mdev UUID as a standard VFIO PCIe device behind a PCIe root
port, with `-vga none` (strict anti-fallback policy) and 2 MiB-aligned shared
guest RAM:

```xml
<!-- libvirt XML snippet -->
<hostdev mode='subsystem' type='mdev' model='vfio-pci'>
  <source>
    <address uuid='<mdev-uuid>'/>
  </source>
</hostdev>
```

* **Root-port requirement (x86_64):** Always place the `vfio-pci` mdev behind a
  `pcie-root-port`, not directly on `pcie.0`; QEMU rewrites PCIe link
  capabilities on root-complex-integrated endpoints.
* **aarch64 DGX Spark note:** Attach `virtio-iommu-pci` and back guest RAM with
  2 MiB THP-enabled `tmpfs` (`memory-backend-file,...,share=on,prealloc=on,align=2M`)
  to unlock Blackwell 2 MiB `PD0.big` huge-leaf PTEs, dual-rail ConnectX-7 RoCE
  ([`../03-architecture/15-p2pdma-and-roce-rdma.md`](../03-architecture/15-p2pdma-and-roce-rdma.md)),
  and optional `tools/vhost-blk-uring` storage
  ([`../03-architecture/16-vhost-blk-uring-storage.md`](../03-architecture/16-vhost-blk-uring-storage.md)).

---

## 5. Install the Stock NVIDIA Driver in the Guest

Inside the guest VM, install NVIDIA's completely unmodified stock driver:

```bash
# x86_64 Turing guest (reference anchor: 570.144)
sudo apt update && sudo apt install -y linux-headers-generic build-essential
sudo sh ./NVIDIA-Linux-x86_64-570.144.run
sudo reboot

# aarch64 DGX Spark GB10 guest (supported anchor: 580.196.07 open kernel modules)
sudo apt update && sudo apt install -y nvidia-driver-580-open
sudo reboot
```

---

## 6. Verify Hardware Execution & Anti-Fallback Proof

Inside the guest, confirm that **only** the physical-backed `vgsp` GPU is
present and that compute + 3D execute on real silicon:

```bash
# 1. Anti-fallback proof: only the NVIDIA GPU exists (zero virtio/llvmpipe)
lspci -nn | grep -iE 'vga|3d|display'
ls -l /sys/class/drm/
nvidia-smi

# 2. Graphics verification
glxinfo -B | grep -iE 'renderer|version|direct'
vulkaninfo --summary

# 3. Compute verification (CUDA / PyTorch / vLLM)
python3 -c "import torch; print(torch.cuda.get_device_name(0), torch.cuda.is_available())"
```

**Expected live results (2026-12-08):**
* **Turing TU104 (`570.144`):** `nvidia-smi` reports RTX 2080 SUPER / CUDA 12.8;
  `glxinfo` reports OpenGL 4.6.0 NVIDIA; `vulkaninfo` reports discrete Vulkan
  1.4.303; CUDA 15/15 battery passes (`bad=0`); PyTorch FP16 GEMM ~21.8 TFLOPS
  & GDDR6 D2D ~300 GB/s; vLLM CUDA Graphs ~104/439 tok/s; DOOM GL ~244 FPS,
  DOOM Vulkan ~89 FPS, Half-Life 2 DXVK 93–114 FPS.
* **Blackwell GB10 (`580.196.07`):** `nvidia-smi` reports NVIDIA GB10 / P0
  2418 MHz; `glmark2` 1,556 (3,139 FPS peak); `vkmark` 1,204 (1,276 FPS peak);
  PyTorch SM 12.1 FP8 ~65–67 TFLOPS & BF16 ~36.5 TFLOPS; simultaneous OpenGL +
  Vulkan + PyTorch with `0` host faults.

---

## 7. Observing `vgsp.ko` Telemetry & Clean Teardown

All kernel logs use the **`vgsp`** / **`vgsp-<subsystem>:`** prefix:

```bash
sudo dmesg -w | grep -iE 'vgsp|bar1|verbatim'
```

### Clean Teardown & Host Driver Hand-Back (No Reboot)

```bash
# 1. Power off the guest VM cleanly
# 2. Remove the mdev device (mdev_compat enforces -EBUSY if VFIO fd is still open)
echo 1 | sudo tee /sys/bus/mdev/devices/<mdev-uuid>/remove

# 3. Unload vgsp.ko (suspends physical GSP-RM cleanly in 11 ms GB10 / 229 ms TU104,
#    drops WPR2, and rebinds the stock host nvidia driver)
sudo rmmod vgsp
nvidia-smi   # confirms host GPU is back under stock host nvidia.ko
```

---

## 8. Troubleshooting Index

| Symptom | Where to Look |
|---|---|
| `vgsp.ko` refuses to load on Linux 7.0 Secure Boot | Sign `kernel/vgsp.ko` with your enrolled MOK key (`mokutil --list-enrolled`) |
| `echo 1 > .../remove` returns `-EBUSY` | QEMU still holds an open VFIO device fd; stop the VM first |
| Guest sees wrong PCIe link speed/width | Attach `vfio-pci` behind a `pcie-root-port`, not directly on `pcie.0` |
| Guest `nvidia.ko` probe fails | Capture host `dmesg`, guest `dmesg`, guest `lspci -vvv` → [`../03-architecture/07-driver-lifecycle-field-guide.md`](../03-architecture/07-driver-lifecycle-field-guide.md) |
| Physical backend unload / WPR2 check | [`../eng-ops.md`](../eng-ops.md) Part II & [`../RUNBOOK.md`](../RUNBOOK.md) |
| Low guest random NVMe IOPS during LLM prefill | Replace QEMU `virtio-blk-pci` with `tools/vhost-blk-uring` over 2 MiB THP `tmpfs` → [`../03-architecture/16-vhost-blk-uring-storage.md`](../03-architecture/16-vhost-blk-uring-storage.md) |
