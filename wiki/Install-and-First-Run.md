# Install and First Run

> **Scope.** Build `vgsp.ko` (`1.0.0`), verify rootless host regressions, launch
> a pure `-vga none` KVM guest on **x86_64 Turing (`TU104`, Linux `6.8`, Linux
> & Windows 10 guests)** or **aarch64 Blackwell (`DGX Spark GB10`, Linux
> `7.0`)**, install the completely unmodified stock NVIDIA guest driver, verify
> real hardware CUDA + Direct3D 11/12 + OpenGL + Vulkan execution, and cleanly
> hand the GPU back to the host without rebooting.
> Canonical guide:
> [`../docs/02-getting-started/01-install-and-first-run.md`](../docs/02-getting-started/01-install-and-first-run.md).

Status: **`v1.0.0` (2026-12-11)**.

---

## 1. Prerequisites

### Host (`x86_64` Turing Reference or `aarch64` DGX Spark Blackwell)
* **OS / Kernel:** Ubuntu 22.04/24.04 on `x86_64` Linux `6.8` (uses native
  `mdev.ko`) or DGX OS / Ubuntu on `aarch64` Linux `7.0` (automatically builds
  in-module `kernel/mdev_compat.c`; sign `vgsp.ko` with your enrolled MOK key
  if Secure Boot is enabled).
* **GPU & Host Driver:** Supported NVIDIA GPU (`TU104` Reference or `GB10`
  Supported, see [`Hardware-Software-Matrix.md`](Hardware-Software-Matrix.md))
  with a working stock host NVIDIA driver.
* **Platform Virtualization:** IOMMU enabled (`intel_iommu=on` / `amd_iommu=on`
  / ARM SMMUv3), kernel headers, `gcc`/`make`, and QEMU/KVM (`libvirt`
  optional).

### Guest VM
* **Linux:** Stock Ubuntu 24.04 (`x86_64` or `aarch64`) with **zero Open-IOV
  packages, zero patches, and `-vga none`**.
* **Windows 10 (`x86_64` Turing):** Stock Windows 10 (`OVMF`, `-vga none`,
  Looking Glass KVMFR `ivshmem-plain` + SPICE) with stock WHQL-signed NVIDIA
  driver `572.83`.

---

## 2. Clone (`1.0.0`), Build & Fast Rootless Verification

```bash
git clone --branch 1.0.0 https://github.com/arthurrasmusson/open-iov.git
# Mirror: git clone --branch 1.0.0 https://git.vgpu.io/open-iov.git
cd open-iov

make kernel                     # builds kernel/vgsp.ko (native mdev or mdev_compat)
make userspace                  # builds libiov.so + test binaries
make test-fast                  # 36/36 rootless static + regression assertions

# Optional: zero-coroutine multi-queue io_uring vhost-user-blk daemon
make -C tools/vhost-blk-uring
```

On Secure Boot hosts (such as Linux `7.0` DGX Spark), sign `kernel/vgsp.ko`
with your enrolled Machine Owner Key before `insmod`:

```bash
/usr/src/linux-headers-$(uname -r)/scripts/sign-file sha256 \
  /path/to/MOK.priv /path/to/MOK.der kernel/vgsp.ko
```

---

## 3. Load `vgsp.ko` & Create a Mediated Device

Read the live physical-backend safety rules in `docs/eng-ops.md` (Part II)
before claiming physical silicon.

```bash
# Quick Turing reference stack helper:
./scripts/stack_manager.sh load-stack
./scripts/stack_manager.sh mdev-create
./scripts/stack_manager.sh mdev-list
```

On DGX Spark GB10 (`aarch64`, Linux `7.0`), extract the host GB20B firmware
bundle once (`scripts/extract_gb20b_fw.sh`), load `vgsp.ko`, and create an mdev
under `nvidia-vgpu-gb10-128g` (or smaller profile).

---

## 4. Attach to QEMU / libvirt (`-vga none`)

```xml
<hostdev mode='subsystem' type='mdev' model='vfio-pci'>
  <source>
    <address uuid='<mdev-uuid>'/>
  </source>
</hostdev>
```

* **x86_64 root-port rule:** Always attach the `vfio-pci` mdev behind a
  `pcie-root-port`, never directly on `pcie.0` (QEMU rewrites PCIe link
  capabilities on root-complex-integrated endpoints).
* **aarch64 DGX Spark tuning:** Attach `virtio-iommu-pci` and back guest RAM
  with 2 MiB THP-enabled `tmpfs` (`share=on,prealloc=on,align=2M`) to unlock
  Blackwell 2 MiB `PD0.big` huge-leaf PTEs, dual-rail ConnectX-7 RoCE
  ([`P2PDMA-and-RoCE-RDMA.md`](P2PDMA-and-RoCE-RDMA.md)), and optional
  `tools/vhost-blk-uring` storage
  ([`Vhost-Blk-Uring-Storage.md`](Vhost-Blk-Uring-Storage.md)).

---

## 5. Install the Unmodified Stock Guest Driver & Verify

Inside the guest VM:

```bash
# x86_64 Turing guest (reference anchor: stock 570.144)
sudo apt update && sudo apt install -y linux-headers-generic build-essential
sudo sh ./NVIDIA-Linux-x86_64-570.144.run && sudo reboot

# aarch64 DGX Spark GB10 guest (supported anchor: stock 580.196.07 open modules)
sudo apt update && sudo apt install -y nvidia-driver-580-open && sudo reboot
```

Verify pure hardware execution (zero software fallback):

```bash
lspci -nn | grep -iE 'vga|3d|display'   # only the NVIDIA GPU present
nvidia-smi                               # RTX 2080 SUPER / NVIDIA GB10 P0
glxinfo -B | grep -iE 'renderer|version' # OpenGL 4.6.0 NVIDIA
vulkaninfo --summary                     # discrete NVIDIA Vulkan 1.4
python3 -c "import torch; print(torch.cuda.get_device_name(0), torch.cuda.is_available())"
```

---

## 6. Clean Teardown & Host Driver Hand-Back (No Reboot)

```bash
# 1. Power off the guest VM cleanly
# 2. Remove the mdev device (enforces -EBUSY if QEMU still holds VFIO fd)
echo 1 | sudo tee /sys/bus/mdev/devices/<mdev-uuid>/remove

# 3. Unload vgsp.ko (clean GSP-RM suspend: 11 ms GB10 / 229 ms TU104,
#    drops WPR2, and rebinds stock host nvidia.ko)
sudo rmmod vgsp
nvidia-smi
```

---

## 7. Telemetry & Troubleshooting

Watch live module logs (`vgsp` / `vgsp-<subsystem>:`):
```bash
sudo dmesg -w | grep -iE 'vgsp|bar1|verbatim'
```

| Symptom | Where to Look |
|---|---|
| `insmod` rejected on Linux 7.0 Secure Boot | Sign `kernel/vgsp.ko` with your enrolled MOK key |
| `remove` returns `-EBUSY` | QEMU still holds an open VFIO device fd: shut down VM first |
| Guest sees wrong PCIe link capabilities | Attach `vfio-pci` behind a `pcie-root-port` |
| Guest `nvidia.ko` probe fails | Capture host/guest `dmesg` + `lspci -vvv` → [`Driver-Lifecycle-Field-Guide.md`](Driver-Lifecycle-Field-Guide.md) |
| Low guest random NVMe IOPS during LLM prefill | Switch from QEMU `virtio-blk-pci` to `tools/vhost-blk-uring` → [`Vhost-Blk-Uring-Storage.md`](Vhost-Blk-Uring-Storage.md) |
