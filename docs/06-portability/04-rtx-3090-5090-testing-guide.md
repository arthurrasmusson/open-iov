# RTX 3090 (`GA102`) & RTX 5090 (`GB202`) Physical Hardware Testing Guide (`v1.0.1`)

> **Status (`v1.0.1`, 2026-12-11): Experimental — Community Hardware Validation Needed.**
> Native C support for **NVIDIA GeForce RTX 3090** (Ampere `GA102`, PCI `10de:2204`,
> `24 GiB` GDDR6X) and **NVIDIA GeForce RTX 5090** (Blackwell PCIe `GB202`, PCI
> `10de:2b85`, `32 GiB` GDDR7) was ported into `vgsp.ko` in **`v1.0.1`** based on
> the community Rust implementation [`luke/open-iov-rs`](https://github.com/luke/open-iov-rs).
> Zero-regression verification passed on Turing (`TU104`, Linux + Windows 10 WDDM)
> and 2× DGX Spark Blackwell (`GB10`, `DeepSeek-V4.1-Flash` `TP=2`), **but we do
> not yet have physical RTX 3090 or RTX 5090 silicon in our lab**. If you own an
> RTX 3090 or RTX 5090, please follow this guide and report results (pass or fail)
> with `dmesg` + `/sys/kernel/debug/vgsp/gsp-phys-state`!

---

## 1. Safety Rules (Read Before Running)

1. **Expect a clean reboot path** (SSH + console access) when testing new silicon
   bring-up for the first time.
2. **Never reload `vgsp.ko` if teardown reports `WPR2` still up** — reboot the host
   cleanly instead.
3. **Stop all host GPU consumers** (`gdm`/`sddm`/`lightdm`, `nvidia-persistenced`,
   host Xorg/Wayland sessions using the NVIDIA GPU) before claiming the physical
   GPU with `gsp_phys_gpu=1`.
4. **Keep the guest driver completely stock** — install unmodified NVIDIA Linux
   `570.144` (open kernel modules) inside the VM; never patch the guest driver.

---

## 2. Firmware Prerequisites (`570.144`)

`vgsp.ko` uses the stock `570.144` NVIDIA GSP firmware blobs under `/lib/firmware/`.
Extract or copy them from the official NVIDIA `570.144` Linux driver package (or
`linux-firmware`):

### RTX 3090 (`GA102`, `10de:2204`)
Verify these files exist under `/lib/firmware/nvidia/ga102/gsp/`:
```text
/lib/firmware/nvidia/ga102/gsp/gsp-570.144.bin
/lib/firmware/nvidia/ga102/gsp/bootloader-570.144.bin
/lib/firmware/nvidia/ga102/gsp/booter_load-570.144.bin
/lib/firmware/nvidia/ga102/gsp/booter_unload-570.144.bin
```
*(Fallback path `/lib/firmware/nvidia/570.144/gsp_ga10x.bin` is also probed for
the main GSP ELF if `ga102/gsp/gsp-570.144.bin` is absent. VBIOS PROM is
automatically copied from the host GPU's physical PROM window if
`/lib/firmware/ga102_vbios.bin` is not provided.)*

### RTX 5090 (`GB202`, `10de:2b85`)
Verify these files exist under `/lib/firmware/nvidia/gb202/gsp/`:
```text
/lib/firmware/nvidia/gb202/gsp/gsp-570.144.bin
/lib/firmware/nvidia/gb202/gsp/bootloader-570.144.bin
/lib/firmware/nvidia/gb202/gsp/fmc-570.144.bin
```
*(VBIOS PROM is automatically copied from the host GPU's physical PROM window if
`/lib/firmware/gb202_vbios.bin` is not provided. Resizable BAR / ReBAR hosts are
supported: guest BAR1 is automatically clamped to `256 MiB` in both `bar_init.c`
and `NV2080_CTRL_CMD_BUS_GET_PCI_BAR_INFO` (`0x20801803`).)*

---

## 3. Build & Static Self-Test

```bash
git clone --branch 1.0.1 https://github.com/arthurrasmusson/open-iov.git
cd open-iov
make -j$(nproc) kernel
make test-fast          # Expected: 40/40 assertions PASS
```

If Secure Boot is enabled on the host (e.g. Linux 6.19+/7.0), MOK-sign
`kernel/vgsp.ko` with your enrolled key before `insmod`.

---

## 4. Stage A — Physical GSP-RM Bring-Up & Clean Teardown Test (No VM Yet)

Always validate **host claim → GSP-RM boot → `GET_GSP_STATIC_INFO` → clean
teardown → host `nvidia` rebind** before launching a guest VM!

### 4.1 RTX 3090 (`GA102`)
```bash
sudo systemctl stop nvidia-persistenced 2>/dev/null || true
sudo modprobe vfio vfio_iommu_type1 mdev 2>/dev/null || true

sudo insmod kernel/vgsp.ko \
  gsp_phys_gpu=1 gsp_phys_hazard_ack=1 gsp_phys_boot=1 gsp_phys_nocat=1 \
  gsp_phys_fw=nvidia/ga102/gsp/gsp-570.144.bin \
  gsp_phys_guest_mem=1 gsp_phys_gr_forward=1 cuda_bridge=0 \
  gsp_phys_rmcall_engine=1 gsp_phys_rmcall_golden=1 gsp_phys_rmcall_gr_promote=35 \
  gsp_phys_rmcall_fwclient_mask=0xE3F gsp_phys_rmcall_vas_shared=1 \
  gsp_phys_rmcall_srv_ctxcommit=0 gsp_phys_rmcall_gr_qmdwin=1 \
  gsp_phys_rmcall_gr_shadow_win0=1 gsp_phys_rmcall_gr_lmem_en=1 \
  gsp_phys_rmcall_gr_skedrec=1 gsp_phys_rmcall_gr_inst_sys=1 \
  gsp_phys_rmcall_gr_r1_first=1 gsp_phys_gddr6_vram=1 \
  gsp_phys_perf_boost=1 gsp_phys_verbatim_gl=2 gsp_phys_verbatim_ce=1 \
  gsp_phys_verbatim_cuda=1 gsp_phys_verbatim_grwd=3

sleep 3
sudo cat /sys/kernel/debug/vgsp/gsp-phys-state | head -n 30
```

**Expected Stage-A output (GA102):**
* `stage: primed=1 kicked=1 ran=1 riscv_active=1 rm_init_done=1`
* `rm_probe: attempted=1 last_ret=0 last_function=65 last_payload_len=1656`
* `faults: seen=0`
* `dmesg` shows `GA102 FWSEC-FRTS` (`WPR2` up), `CORE_RESUME` handoff, and `GSP_INIT_DONE` (`0x1001`).

Arm the host RM ladder and verify clean teardown:
```bash
echo 5 | sudo tee /sys/kernel/debug/vgsp/gsp-phys-rm-call
echo 3 | sudo tee /sys/kernel/debug/vgsp/gsp-phys-rm-call
echo 4 | sudo tee /sys/kernel/debug/vgsp/gsp-phys-rm-call
sudo cat /sys/kernel/debug/vgsp/gsp-phys-state | grep -E 'rm_call:|gddr6_vram:|faults:'

# Clean unload & host nvidia rebind check:
sudo rmmod vgsp
sleep 1
nvidia-smi -L
sudo dmesg -T | grep -E 'vgsp-fwsec|vgsp-boot|vgsp:' | tail -n 25
```
Expected unload: `UNLOADING_GUEST_DRIVER done`, `FWSEC-SB` + `Booter Unload`, `WPR2 down`, and `nvidia-smi -L` lists your RTX 3090 cleanly without reboot.

### 4.2 RTX 5090 (`GB202`)
```bash
sudo systemctl stop nvidia-persistenced 2>/dev/null || true
sudo modprobe vfio vfio_iommu_type1 mdev 2>/dev/null || true

sudo insmod kernel/vgsp.ko \
  gsp_phys_gpu=1 gsp_phys_hazard_ack=1 gsp_phys_boot=1 gsp_phys_nocat=1 \
  gsp_phys_fw=nvidia/gb202/gsp/gsp-570.144.bin \
  gsp_phys_guest_mem=1 gsp_phys_gddr6_vram=1 gsp_phys_perf_boost=1 \
  gsp_phys_verbatim_gl=2 gsp_phys_verbatim_ce=1 gsp_phys_verbatim_cuda=1 \
  gsp_phys_verb_pte_smart=1 gsp_phys_verb_pte_settle_ms=100

sleep 3
sudo cat /sys/kernel/debug/vgsp/gsp-phys-state | head -n 30

# Clean unload & host nvidia rebind check:
sudo rmmod vgsp
sleep 1
nvidia-smi -L
sudo dmesg -T | grep -E 'vgsp-gb202|vgsp-boot|vgsp:' | tail -n 25
```
**Expected Stage-A output (GB202):**
* `stage: primed=1 kicked=1 ran=1 riscv_active=1 rm_init_done=1`
* `rm_probe: attempted=1 last_ret=0 last_function=65`
* `dmesg` shows FSP EMEM ch0 COT v2 boot, `GSP_INIT_DONE` (`0x1001`), and on
  `rmmod vgsp`: `UNLOADING_GUEST_DRIVER`, GSP RISC-V `HALTED` + `WPR2_HI=0x00000000`,
  and clean `nvidia-smi -L` recovery.

---

## 5. Stage B — Creating an mdev & Booting a Stock Linux `570.144` Guest

Once Stage A passes cleanly, reload `vgsp.ko` (and on GA102 run the `5 -> 3 -> 4`
RM ladder), then create an mdev from `/sys/bus/pci/devices/<BDF>/mdev_supported_types/`:

* **RTX 3090 (`GA102`, `22 GiB` guest budget):**
  `nvidia-vgpu-ga102-2g`, `nvidia-vgpu-ga102-4g`, `nvidia-vgpu-ga102-8g`,
  `nvidia-vgpu-ga102-12g`, `nvidia-vgpu-ga102-20g`
* **RTX 5090 (`GB202`, `30 GiB` guest budget):**
  `nvidia-vgpu-gb202-4g`, `nvidia-vgpu-gb202-8g`, `nvidia-vgpu-gb202-16g`,
  `nvidia-vgpu-gb202-28g`

Example (`4 GiB` vGPU):
```bash
BDF=0000:01:00.0
UUID=$(uuidgen)
TYPE=$(ls -d /sys/bus/pci/devices/$BDF/mdev_supported_types/*ga102-4g | head -n1)
# (or *gb202-4g for RTX 5090)
echo "$UUID" | sudo tee "$TYPE/create"
```

Launch a KVM/QEMU guest (`-machine q35,accel=kvm,memory-backend=pc.ram`,
`-vga none`, file-backed `/dev/shm/vgpu-guest-ram`, `-device vfio-pci,sysfsdev=/sys/bus/mdev/devices/$UUID`),
register the guest RAM GPA windows in `/sys/kernel/debug/vgsp/gsp-phys-guest-ram`
(one write per range: low `<2 GiB` + high `>=4 GiB`), and verify inside the guest:

```bash
lspci -nn | grep -i nvidia        # 10de:2204 (RTX 3090) or 10de:2b85 (RTX 5090)
nvidia-smi                        # Stock 570.144 driver, sliced VRAM size
# CUDA + multi-tenant probe:
gcc -O2 tools/mt_cuda_probe.c -ldl -lm -o /tmp/mt_cuda_probe
/tmp/mt_cuda_probe canary --tenant-id 1 --mb 64 --iters 10
/tmp/mt_cuda_probe bench --mb 64 --iters 10
```

For automated multi-VM testing (global VRAM budget, post-teardown zero-scrub
`leaked_words=0`, 2-VM concurrent scaling, noisy-neighbor containment):
```bash
sudo python3 tools/test_multi_tenant.py \
  --arch turing --pci 0000:01:00.0 \
  --mdev-type nvidia-nvidia-vgpu-ga102-4g \
  --mode live --vm-counts 1,2
```
*(Swap `--mdev-type nvidia-nvidia-vgpu-gb202-4g` on RTX 5090.)*

---

## 6. Reporting Results

Please open an issue or PR comment at
[github.com/arthurrasmusson/open-iov](https://github.com/arthurrasmusson/open-iov)
with:
1. GPU model, PCI ID (`lspci -nn -s <BDF>`), host kernel (`uname -r`), BIOS ReBAR state.
2. Whether **Stage A** (host boot + clean `rmmod` + `nvidia-smi -L`) passed.
3. Whether **Stage B** (guest `nvidia-smi`, `mt_cuda_probe canary/bench`, OpenGL/Vulkan, 2-VM) passed.
4. Attached outputs of `sudo cat /sys/kernel/debug/vgsp/gsp-phys-state` and
   `sudo dmesg -T | grep -i vgsp`.
