# FAQ

> **What this page is.** The questions the project is asked most, answered
> honestly and with pointers to the maintained documents. Condensed from
> [`../docs/09-reference/glossary-and-faq.md`](../docs/09-reference/glossary-and-faq.md);
> the docs tree wins on disagreement.

Status: 2026-12-03, tree `vgpu/master @ 3cc887ac` (the 2026-12-03 master
tip: host demand-paged BAR1 GMMU, verbatim GL/CE execution, the 60 FPS
virtual display and same-boot OpenGL+CUDA coexistence).

## Project and positioning

**Is this a replacement for vLLM on bare metal?**
No. Continuous batching on a bare-metal host is the right answer for
centralized inference, and it stays that way. Open-IOV is for compute *inside
guests*: Linux and Windows CUDA, 3D, video, and secure edge isolation.

**Does the guest driver need to be patched?**
No, and that is a hard project rule: no guest driver patches, no host driver
patches, no firmware patches, no hypervisor patches. The guest runs the stock
NVIDIA driver, unmodified.

**Does the host driver need to be patched or replaced?**
No. In the standalone configuration the distribution driver owns the physical
GPU and Open-IOV is an independent kernel module. Building NVIDIA's OpenRM
modules from source is needed only for the native vGPU-management workflows,
not for the QEMU/emulated path
([`Install-and-First-Run.md`](Install-and-First-Run.md) §2).

**Why is `nvidia-smi` working but my CUDA kernel not running?**
It probably is running: guest CUDA kernels execute on the physical GPU and
verify — the vector-add, matrix-multiply and transformer clients are green on
fresh boots. If a specific workload fails, the known classes are: multi-megabyte
staged transfers between guest and device memory (under repair, failure modes
proven), and simultaneous CUDA guests (per-guest execution isolation is in
progress). The acceptance battery gate is **closed** (2026-11-19): two
consecutive clean-boot `guest-accept --cuda` runs printed `VADD n=32768 bad=0`
+ `STATUS OK`, and the live `t/03` lane is green (`EXPECT_CUDA_BATTERY=closed`),
re-proven in r63 and later rounds. The latest full acceptance run
(2026-11-20 19:49Z) is red on the known UVM/GR-wait lottery
(`victory_mail rc=1`, 205 s); the flag stays closed and the work is to make it
every-boot green. The path there fixed the CE/GR ring and
pool pairing, the GR ctx-init semaphores and payload 2, the init preamble (the
host-path SW methods and the `SET_VALID_SPAN_OVERFLOW_AREA` trio were resetting
FECS), the inline re-rooter program page, the pa=0 fill/relocate class and the
launch lottery. This is the project's known status, not a misconfiguration —
see [`Project-Status.md`](Project-Status.md) and
[`Execution-Frontier.md`](Execution-Frontier.md).

**Can I run OpenGL or Vulkan applications in the guest?**
Yes in the measured configuration (2026-12-03), and it remains an active
frontier for breadth. A stock guest GZDoom renders real pixels on a **1080p60
virtual display**: MAP01 at **94.23 fps mean**, captured zero-copy from BAR1
at 60.00 fps with 0/1800 black frames, and a same-boot showcase runs DOOM 1
E1M1 then live CUDA 12.8 (`victory_mail rc=0`, `STATUS OK`). The mechanism is
the host demand-paged BAR1 GMMU (`kernel/bar1_mmu.c`) plus the verbatim GL/CE
execution plane (`gsp_phys_verbatim_gl=2`, `gsp_phys_verbatim_ce=1`) with a
read-only `gsp-phys-bar1` `mmap()` capture — no guest driver change. History:
the display/KMS stack and the X server run on the emulated vGPU with the stock
driver (nvidia-modeset/NvKms registers, `glxinfo -B` OpenGL 4.6.0 direct; the
old direct-GL stack measured 0.255 FPS in `glxgears`, r64-r72, now history),
the 2D path is green and the DDX 3D replay executes. The
**first non-black GPU-rendered output** is proven: a pbuffer probe returns
`pixel=ff0000ff`, the off-screen path produced 500/500 non-black animated
frames per run, and videos were captured (45.4 s on 2026-11-11, 50 s on
2026-11-12). GZDoom reaches `V_Init: allocate screen` with its GL 4.6.0
context on an even modeNum. The X DDX idle-DMA/ScreenInit, USERD-latch,
re-probe, kernel-mode-spin and flip-event walls were closed (X green >10
minutes), captured GL sections now execute on the engine, and the direct-GL
submission is fully decoded: it carries no classic draw header (the work is
macro-driven; data-block blobs plus small state pushes invoking MME macros),
the recycled pushes are recovered, and the client's draw-state push opens,
captures and reaches the engine. The 11-16 wave then proved the **host-side draw chain end to
end**: the real frame pushes are admitted (a persisted colour-target bind
carried from an earlier trusted push, draw markers inside counted method
runs, the 14.8-thousand-word window replayed as 40 chunks, a 128-slot
candidate ring), the beef draw lane latches a **clean DS**
(`DS-FAST2 ... ds_after=80000000`, c963) at the live-derived GS attribute
map, capture-less boots get a **golden 2799-word MME pack**, and
`MME-CALL-HOLD -> MME-CARRY-SAVE -> MME-CARRY-FIRE -> MME-PACK-REARM ->
MME-SA-REARM` fires with the prelude latch kept across the channel recycle.
The **late-11-16 wave crossed the guest submission gap**: an offscreen SDL
EGL/GBM shim gives GZDoom a real NVIDIA GL context without Xorg/DDX
(`GL_RENDERER: NVIDIA GeForce RTX 2080 SUPER/PCIe/SSE2`, `GL_VERSION: 4.6.0
NVIDIA 570.144`), and the real draw window surfaced — 12068 B
at push `0x402f9d8`, an op=4 `CALL(0)` to method `0x3800` (`imm=0xd48`) plus
slots 44/57/58 — and is admitted, chunked and replayed verbatim. `CALL(0)`
no longer wedges: eng89t resolves the immediate through client SA[0] (then
golden) and elides not-resident calls to NOPs; c1026/c1027 entered the
captured macro without trapping and c1027 produced the first DS with real
stage data. **On 2026-11-18 the pixel gate closed** (`b5a68b9a`): the first
clear/CALL(0)-bearing window is archived and replayed, the engine clear
stores red on the guest surface, and the client's CE readback follows the
copy's source VA with a generation-pinned snapshot and a with-the-copy fence
(the measured ~11 s readback wait fell to 2.3-7.2 ms). Two consecutive boots
read `GL_FRAME nonblack=291840 px0=(255,0,0)` and the live acceptance lane was
green on that proof (`EXPECT_GL_PIXELS=closed`); the latest full run is red on
the readback pin/copy race. The 2026-11-22 wave then moved presentation to a
guest virtual-display program (deterministic mode parity, VBO gate green),
and the 2026-11-24/25 wave closed the partial-MME/DS-poison class: the
client's captured macro body executes from a resident pack (`cb95d43a`), the
V_Init 4 GiB wave was fixed by serving the TU104 MEMSYS static config, the
guest-RAM file layout was corrected to its real 2 GiB base, state-window
admission makes the real draw windows admit and retire, and the synthetic
`DRAW_IAB` executes with zero DS fault (vid169). The 2026-11-26 → 11-29 wave
then narrowed the frontier: the synthetic store hunt was closed by
elimination (constant banks, VTG body, position-only shader, vertex bind,
GS/TCS; 0/900 FBO pages), the white-colour store was falsified, the client's
own draw path was shown to fault in its program page (`fault_et=0xd`), and
the era stack (guest 6.8.0-149, 3 GiB map, source-rebuilt vid76 module)
reproduced 209 guest-page stores while a host dump of the resolved 1552x991
scene surface was noise only. That 11-29 wall was the **GLX X11 window
map/present** (the X server stalls in the DDX GPU-channel wait and GZDoom
hangs at `Creating window [640x480]`); the 2026-12-03 pivot closed it with the
host BAR1 GMMU + verbatim GL/CE plane and zero-copy BAR1 capture (see the
first answer above). The boot lottery (~1/3 good boots on the old DDX path)
still limits run rate but no longer gates the video. The
guest Vulkan pipeline runs end to end (device
→ command buffer → fence → readback) but frames are black. See
[`OpenGL.md`](OpenGL.md), [`Vulkan.md`](Vulkan.md) and
[`Graphics-Execution.md`](Graphics-Execution.md).

**How fast is it?**
The first measurements are published for the graphics path (2026-12-03):
GZDoom MAP01 **94.23 fps mean** (`p50=9 ms`, `p95=16 ms`, 98.2% of intervals
<20 ms), host capture **60.00 fps** with `mean_work=2.99 ms` / `max_work=10.17
ms`, on the reference RTX 2080 SUPER / TU104 / stock 570.144. These are per-run
numbers on one host with their methodology (full-decode video verification),
not a general guarantee. The old `glxgears` 0.255 FPS figure is history.

## Compatibility

**Will it support Windows guests?**
Yes, it is a target: same architecture, measured bring-up. No Windows guest
has been booted on the emulated vGPU yet; the Windows/DirectX path (WDDM,
`nvlddmkm`, Direct3D) is described on [`DirectX.md`](DirectX.md).
[`Hardware-Software-Matrix.md`](Hardware-Software-Matrix.md) lists the
support ladder.

**Can I run several VMs on one GPU?**
That is a core design goal: one mediated device per VM, IOMMU isolation, and
explicit scheduling at the GPU's memory-management unit. Multi-tenant maturity
depends on the scheduling and isolation work tracked in the project's
known-unknowns document.

**Does it support Xen / Qubes OS Air / Argo / OpenXT?**
Designed for them. The emulation core is hypervisor-independent by
construction; the transport backends are on the roadmap. KVM/QEMU with VFIO
mdev is the reference transport today.

**What about MIG?**
MIG is a hardware partitioning mechanism; the project's scheduling policy can
use it where available. It is part of the multi-tenancy work.

**Which GPUs are supported?**
Turing TU104 is the reference platform. Other generations are targets or
experimental combinations — see
[`Hardware-Software-Matrix.md`](Hardware-Software-Matrix.md) for the exact
ladder and what each status means.

## Legal and licensing

**How is this legal / license-clean?**
Open-IOV's own code is BSD-3-Clause (GPL-2.0 for the kernel modules that link
GPL-only kernel exports); NVIDIA's software is used unmodified and is not
redistributed. The project interoperates with the interfaces rather than
relicensing anything. Details: the repository `LICENSE` and the legal
reference in `docs/09-reference/`.

**Can my company use this commercially?**
Yes, under BSD-3-Clause (kernel modules GPL-2.0), with no fee. Co-development
is welcome — see [`HAAEEP-and-Collaboration.md`](HAAEEP-and-Collaboration.md).

## Contributing

**Where do I report bugs or ask for help?**
Open an issue in the repository with a reproduction and the standard captures
(host dmesg, guest dmesg, guest `lspci -vvv`, guest driver parameters). A
reproduction plus logs is worth more than a description.

**How do I contribute support for my GPU / driver / hypervisor?**
Start from [`Hardware-Software-Matrix.md`](Hardware-Software-Matrix.md) and
the portability workflow in the repository. The deliverable is a profile plus
evidence from the project's evaluation ladder.

**How do I debug the firmware side?**
The risc-v-gsp-rm-debugger workbench runs GSP firmware in a RISC-V virtual
machine with hooks, watchpoints and recorded sessions —
[`Riscv-GSP-RM-Debugger.md`](Riscv-GSP-RM-Debugger.md).
