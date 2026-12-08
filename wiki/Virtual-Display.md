# Virtual Display

> **Presenting guest-rendered GPU frames at 1080p60 with zero physical display
> outputs and zero `glReadPixels` overhead.** Covers Open-IOV's zero-copy host
> BAR1 capture (`gsp-phys-bar1`), the `NVA083`/`NVA080` display-control lane,
> Looking Glass KVMFR presentation, and Intel-only host `graphical.target`
> setup. Canonical docs:
> [`../docs/05-operations/06-guest-frame-path-and-looking-glass.md`](../docs/05-operations/06-guest-frame-path-and-looking-glass.md)
> and [`../docs/05-operations/08-graphical-target-looking-glass.md`](../docs/05-operations/08-graphical-target-looking-glass.md).

Status: **2026-12-08 (`master @ a224386c`)**; `[live]` at **1920×1080 @ 60.00
FPS** with zero black frames, zero tears, and zero `glReadPixels`.

---

## 1. Why a Virtual Display Path Matters

An emulated vGPU has no physical HDMI/DisplayPort connector. Yet desktop
environments (XFCE, GNOME, Xorg), OpenGL/Vulkan games, and computer-use AI
agents need a real hardware-accelerated display head (`nvidia-modeset`/NvKms,
`/dev/dri/card0`) whose rendered output can be viewed or captured by the host
at 60 FPS without dragging frames back through slow guest `glReadPixels`.

Open-IOV provides **two zero-copy presentation paths** on top of the emulated
display engine (`kernel/gsp_display_engine.c`):

---

## 2. Path 1: Zero-Copy Host BAR1 Surface Capture (`[live]`)

On Turing `TU104`, guest Xorg/NvKms renders the full desktop (`1920×1080`) into
its virtual display surface (`NVA080`) mapped inside the guest BAR1 aperture
(kept coherent in SYSMEM below `gsp_phys_gddr6_min_off = 32 MiB`):

1. **Read-Only Host `mmap()`:** `vgsp.ko` exports
   `/sys/kernel/debug/vgsp/gsp-phys-bar1` for read-only `mmap()` from host
   userspace (`e8a2fa52`, `75503a65`).
2. **Exact TU104 512 B GOB De-Tiling:** The host capture tool reads the
   block-linear scanout directly out of shared memory, de-tiles Turing's 512 B
   GOB sector layout (`b8=x5, b7=y2, b6=x4, b5=y1, b4=y0`), and encodes
   `1920×1080@60` H.264 via Intel VA-API on an isolated host core: with
   **zero guest `glReadPixels`** and **`2.99–4.77 ms` mean host work time**.
3. **Measured Proofs:**
   * `vdisp13`: `1,800` frames @ `60.00 FPS` (`0/1800` black, `0` tears, GZDoom
     window `94.23 FPS` mean).
   * `vllm36` master showcase (`2026-12-05`): `17,323` frames (`288.72 s`) at
     exact CFR `60/1 FPS` covering DOOM OpenGL (`~244 FPS`), DOOM Vulkan
     (`~89 FPS`), Half-Life 2 DXVK (`93–114 FPS`), 15/15 CUDA, PyTorch, and
     vLLM CUDA Graphs in one uncut take.

---

## 3. Path 2: Looking Glass KVMFR & Host `graphical.target`

For interactive host desktop viewing (keyboard, mouse, clipboard, sub-frame
latency), Open-IOV pairs cleanly with [`Looking-Glass-KVMFR.md`](Looking-Glass-KVMFR.md):

* **Host Display Isolation (`graphical.target`):** The host desktop
  (GNOME/GDM/Xorg) binds exclusively to the host's integrated GPU (e.g., Intel
  UHD `i915` via `/etc/X11/xorg.conf.d/10-intel-only.conf` with
  `Option "AutoAddGPU" "false"` and `gpu-manager.service` masked), keeping the
  dedicated NVIDIA GPU strictly at **`0 MiB`** free for `vgsp.ko`.
* **Guest-to-Host Frame Relay:** Looking Glass streams rendered frames through
  QEMU `IVSHMEM` (`kvmfr`) and input through SPICE (`vdagent`).

---

## 4. Emulated Display Engine & `NVA083`/`NVA080` Controls

`kernel/gsp_display_engine.c` and `kernel/gsp_rm_emulation.c` implement:
* Modeset push-buffer channels (`0xc57d` core, `0xc57e` window, `0xc57b`
  immediate) and class-aware notifier `UPDATE -> FINISHED` completions so
  stock `nvidia-modeset.ko` (NvKms) registers `/dev/dri/card0` cleanly.
* Wire-correct `NVA083` head queries and `NVA080` surface config/set-surface/
  cleanup controls (`36dcc2dc`), plus `binapi07_rep = 0x0101` default and
  licensed-state reporting (`currentState = 5` at BINAPI `0x20810109` when
  `disp_vgpu = 1`, eliminating `CUDA_ERROR_DEVICE_NOT_LICENSED` `0x66` during
  OpenGL+CUDA coexistence, `bb700705`).

---

## 5. Related Pages

* [`Graphics-Execution.md`](Graphics-Execution.md) · [`OpenGL.md`](OpenGL.md) · [`Vulkan.md`](Vulkan.md)
* [`Looking-Glass-KVMFR.md`](Looking-Glass-KVMFR.md): shared-memory host desktop relay.
* [`Host-Module.md`](Host-Module.md): `kernel/bar1_mmu.c` and `gsp-phys-bar1` debugfs export.
