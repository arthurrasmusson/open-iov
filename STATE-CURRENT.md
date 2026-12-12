# Open-IOV Current State

> **Snapshot: 2026-12-11 (`v1.0.1` release, `master`, mirrored identically on
> both `github` (`github.com/arthurrasmusson/open-iov`) and `vgpu`
> (`git.vgpu.io/open-iov.git`); supersedes the `v1.0.0` entry below).**
> **Open-IOV (`vgsp.ko`) `1.0.1` adds in-tree C support for NVIDIA GeForce RTX
> 3090 (Ampere `GA102`, `10de:2204`, `24 GiB` GDDR6X) and NVIDIA GeForce RTX
> 5090 (Blackwell PCIe `GB202`, `10de:2b85`, `32 GiB` GDDR7) ported from Luke
> Hubbard's Rust fork [`luke/open-iov-rs`](https://github.com/luke/open-iov-rs),
> fixes a multi-VM `gsp-sema-svc` VFIO-close UAF race (`vfio_io_rwsem` +
> `get_device`/`put_device`), and passes full zero-regression verification on
> Turing Linux + Windows 10 WDDM and 2× DGX Spark Blackwell `GB10` (`0` faults).**
>
> - **New GPU Support in `v1.0.1` (Experimental — Community Physical Hardware Validation Needed):**
>   * **RTX 3090 (`GA102`, `10de:2204`):** `enum vgsp_gpu_arch` runtime dispatch;
>     VBIOS FWSEC V3 (RSA3K PKC) descriptor parsing; GA102 BROM RSA3K engine +
>     `nvfw` `booter_load-570.144.bin`/`booter_unload-570.144.bin` on SEC2;
>     `bootloader-570.144.bin`, `.fwsignature_ga10x`, `CORE_RESUME` handoff,
>     `GR_LMEM_TPC_SIZE = 0x4b0000`, Ampere engine classes
>     (`0xc56f/0xc7b5/0xc797/0xc7c0`), `nvidia-vgpu-ga102-{2g,4g,8g,12g,20g}`
>     profiles (`22 GiB` guest budget), `32 GiB` Host PMA cap, ReBAR `256 MiB`
>     guest BAR1 clamp (`bar_init.c` + `0x20801803`), and slice-patched live
>     `GET_GSP_STATIC_INFO`.
>   * **RTX 5090 (`GB202`, `10de:2b85`):** FSP EMEM ch0 COT v2 physical + guest
>     boot (`0x8f2ac0/ac4/c00/c04/c80/c84`, `THERM_I2CS_SCRATCH 0xad00bc == 0xff`,
>     `fmc-570.144.bin` ELF32 ECDSA P-384, vidmem-only FRTS `0x01c00000`,
>     `.fwsignature_gb20x`), `UNLOADING_GUEST_DRIVER` + RISC-V halt teardown
>     (no legacy Booter Unload), `XAL_EP_BAR0_WINDOW` (`0x10fd40`) PRAMIN
>     window, SCI timer (`0x118f54/58`, `0x118df4/df8`), `NV_EP_PCFGM`
>     (`0x92000`), 5-level 57-bit Blackwell GMMU v3 over discrete GDDR7 Host PMA
>     (`0x000000fffffff000ULL` VID / `0x000ffffffffff000ULL` SYS), Blackwell-A
>     classes (`0xca6f/0xcab5/0xcd97/0xcdc0`), and
>     `nvidia-vgpu-gb202-{4g,8g,16g,28g}` profiles (`30 GiB` guest budget).
>   * **Testing status:** Physical RTX 3090 and RTX 5090 silicon is not yet in
>     our lab; community hardware owners can follow
>     [`docs/06-portability/04-rtx-3090-5090-testing-guide.md`](docs/06-portability/04-rtx-3090-5090-testing-guide.md)
>     to validate Stage A (host boot + clean teardown) and Stage B (guest VM).
> - **Multi-VM Teardown Race Fix (`kernel/gsp_sema_service.c`, `kernel/main.c`):**
>   * Caught during live Turing multi-tenant cycling: `svc_thread` now holds a
>     device reference (`get_device`/`put_device`) across each per-vGPU pass, and
>     `svc_read`/`svc_write` synchronize against `nv_vgpu_vfio_dev_close()` via
>     per-vGPU `vfio_io_rwsem` so `vfio_dma_rw()` can never race VFIO container
>     teardown.
> - **Full `v1.0.1` Zero-Regression Verification (2026-12-11):**
>   * **Static & build acceptance:** `make test-fast` **40 / 40 PASSED**
>     (`00-static.sh` 31/31, `01-build.sh` 9/9).
>   * **Turing `TU104` Linux Multi-Tenant (`tools/test_multi_tenant.py`):**
>     **ALL PASS** — 6/6 sysfs global VRAM budget (20 mdev types registered);
>     1-VM baseline **`3,987.4 GFLOP/s`**, D2D **`313.60 GB/s`**; post-teardown
>     GDDR6 zero-scrub **`leaked_words=0`**; 1-VM bench **`4,531.4 GFLOP/s`** /
>     `302.45 GB/s` (Jain `1.000`); 2-VM concurrent **`4,481.8 GFLOP/s`**
>     (`2,208.1` + `2,273.7`, Jain `0.9998`, `0` canary mismatches); 32-stream
>     noisy-neighbor containment PASS; clean WPR2 teardown & host `nvidia` rebind.
>   * **Turing `TU104` Windows 10 WDDM (stock WHQL `572.83`):** **ALL PASS** —
>     `nvidia-smi.exe` (`572.83` / `CUDA 12.8`, `dwm.exe` + `explorer.exe`),
>     `d3d_test.exe` (`D3D11CreateDevice fl=0xb100`, `cuInit rc=0`),
>     `step_probe.exe` (`0xffcc6633`), `step_tri.exe` HLSL (`0xff40ee20`),
>     `step_cuda2.exe` (`VERIFY=PASS` 256/256), clean WPR2 teardown & rebind.
>   * **2× DGX Spark Blackwell `GB10` (`aarch64` Linux `7.0.0-1019-nvidia`,
>     MOK-signed `vgsp.ko` sha256 `74ae4cc7...`):** `DeepSeek-V4.1-Flash`
>     (`s016-ci`, `TP=2`, dual ConnectX-7 RoCE + `vhost-blk-uring`) — `smoke.py`
>     **3/3 PASS** (`text`, `tools`, `vision`), `PREFILL 8192` **`641.2 tok/s`
>     median / `672.0 tok/s` warm**, 256-token DSpark decode PASS (~15 tok/s
>     end-to-end), **`faults: seen=0`** on both `spark-0` and `spark-1`.
>
> **Snapshot: 2026-12-11 (`v1.0.0` release, `master @ dd55bd3` + release docs,
> mirrored identically on both `github` (`github.com/arthurrasmusson/open-iov`)
> and `vgpu` (`git.vgpu.io/open-iov.git`); supersedes the 2026-12-08 entry
> below).**
> **Open-IOV (`vgsp.ko`) `1.0.0` is released: unmodified stock NVIDIA Linux
> (`570.144` Turing, `580.196.07` Blackwell GB10) AND Windows 10 WDDM
> (`572.83` WHQL) drivers execute directly on physical RTX and Blackwell GB10
> silicon with multi-tenant VRAM budget enforcement, post-teardown zero-scrub,
> noisy-neighbor fault containment, Direct3D 11/12 + OpenGL 4.6 + Vulkan 1.4 +
> CUDA 12.8/13.0, and 2-node 128 GiB `DeepSeek-V4.1-Flash` (`TP=2`) inference
> over dual-rail ConnectX-7 RoCE + `vhost-blk-uring`, with `0` GPU/MMU faults.**
>
> - **Windows 10 WDDM Physical RTX Support (`x86_64` Turing `TU104`, stock WHQL
>   `572.83` `nvlddmkm.sys`, Looking Glass KVMFR, `master @ dd55bd3`,
>   2026-12-11):**
>   * **APIs verified on physical GDDR6 PMA:** Direct3D 11, Direct3D 12,
>     OpenGL 4.6, Vulkan 1.4, and CUDA 12.8 — completely stock Microsoft/NVIDIA
>     signed `nvlddmkm.sys`, zero guest patches, `-vga none`, Looking Glass
>     KVMFR (`vsync=yes`, `doubleBuffer=yes`, SPICE audio/input/clipboard).
>   * **Kernel engineering landed in `1.0.0`:** multi-VAS GDDR6 residency
>     coherence (`gddr6_state_gen` + deferred promote reconciliation), 128 GR0
>     physical lanes + 256 MiB Turing PMA context arena, promotion of non-KMD
>     user D3D11/D3D12/Vulkan CE queues (`eng=10..13`, including D3D11 COPY1
>     block-linear/3D LUT texture uploads) onto physical CE lanes, zero-init of
>     `struct svc_memset_op`, packet-boundary self-modifying GPFIFO sync cuts
>     with host GPFIFO slot reservation, and `win_deferred` fast-shape hazard
>     protection.
>   * **Workloads verified (0 GPU/MMU faults):**
>     - **Unigine Heaven 4.0:** Direct3D 11 (`60–77 FPS` tessellated) and
>       OpenGL (`38+ FPS`), repeated API switching with `faults: seen=0`.
>     - **Crysis Remastered (Medium settings, `1280×800` fullscreen):** full
>       `6m 44s` showcase from Windows 10 desktop launch through Mission 1
>       intro, C-17, HALO jump + Night Vision, splashdown, swimming ashore, and
>       Lingshan beach (`CHECKPOINT REACHED`), plus `RESTART LEVEL` stress test,
>       zero graphical glitches and `faults: seen=0` (`3.3 GB` GDDR6 promoted).
>       Capture verified on `files.vgpu.io/files/crysis-remastered-win10-vgsp-medium-20261211`
>       (`SHA-256: db383977455bacc13249a0355cdd04caa705f0f6079efecf1325fd9c243590ee`).
> - **Multi-Tenant Isolation, Security Hardening & Scaling (`tools/test_multi_tenant.py`
>   on `master @ dd55bd3`, Turing `TU104`, 2026-12-11):**
>   * **Global VRAM budget enforcement (6/6 PASS):** mixed `4g`/`2g`/`1g`
>     budget tracking, 6 concurrent `1g` mdevs, overcommit and 7th-mdev
>     creation rejected by kernel, clean restore on removal.
>   * **Post-teardown VRAM zero-scrub (PASS):** Tenant A writes 64 MiB magic
>     canary -> teardown -> Tenant B scans 64 MiB -> **`leaked_words=0`**.
>   * **Concurrent 2-VM execution & noisy-neighbor containment (PASS):**
>     1-VM baseline **`4,121.4 GFLOP/s`**, D2D **`318.33 GB/s`**; 2-VM
>     concurrent **`10,101.1 GFLOP/s`** (`245.1%` aggregate scaling), agg D2D
>     **`351.75 GB/s`**, Jain fairness `0.787`, zero canary mismatches on both
>     VMs; 32-stream noisy-neighbor fault-injection stress leaves sibling
>     victim VM1 (`mismatches=0`) and post-stress VM0 (`mismatches=0`) intact.
> - **2× DGX Spark GB10 Regression Verification on `master @ dd55bd3` (2026-12-11):**
>   * Rebuilt & MOK-signed `vgsp.ko` (`dd55bd3`) on both `spark-0` and
>     `spark-1` (`Linux 7.0.0-1019-nvidia` `aarch64`), serving
>     `DeepSeek-V4.1-Flash` (`s016-ci`, `TP=2`, dual ConnectX-7 RoCE +
>     `vhost-blk-uring`): `smoke.py` **3/3 PASS** (`text`, `tools`, `vision`),
>     `PREFILL 8192` **`588.4 tok/s` median / `661.3 tok/s` warm** (`658.1 /
>     736.3 tok/s` warm on `c179e8a`), `DECODE code` **`10.82–16.15 tok/s`**,
>     **`faults: seen=0`** on both Sparks, `0` XIDs.
> - **Host acceptance suite:** `make test-fast` **36 / 36 PASSED** (`00-static.sh`
>   27/27, `01-build.sh` 9/9).
> - **Honest post-`1.0.0` frontiers:** Independent third-party security audit &
>   adversarial RPC/pushbuffer/GMMU fuzzing for hostile untrusted multi-tenancy;
>   discrete-VRAM guest `dma-buf` / PCI P2PDMA export (`CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED`);
>   Xen / Qubes OS Air / OpenXT (Argo) transports; broader native GPU profiles
>   (Ampere, Ada Lovelace, Hopper, PCIe Blackwell; community RTX 3090 Rust fork
>   at `github.com/luke/open-iov-rs`); NVENC/NVDEC and live migration.
>
> **Snapshot: 2026-12-08 ~17:00 (comprehensive docs/wiki/blog refresh; code tip
> `master @ a224386ce0ae72a16937f1de2385badd60d6281e`, mirrored identically on
> both `github` (`github.com/arthurrasmusson/open-iov`) and `vgpu`
> (`git.vgpu.io/open-iov.git`); supersedes the 2026-12-03 entry below).**
> **Open-IOV (`vgsp.ko`) now runs stock, unmodified NVIDIA Linux drivers across
> two architectures: x86_64 Turing (`TU104`, `570.144`) and aarch64 Blackwell
> (`DGX Spark GB10 / GB20B SM 12.1`, Linux `7.0`, `580.196.07`): delivering
> bare-metal-class compute, 1080p60 OpenGL 4.6 + Vulkan 1.4 / DXVK graphics,
> and 2-node 128 GiB tensor-parallel LLM inference (`DeepSeek-V4.1-Flash-1017`,
> `TP=2`) over dual-rail ConnectX-7 RoCE + zero-coroutine `io_uring` storage at
> 96%–103% of bare-metal prefill and 113%–144% of bare-metal decode, with zero
> GPU/MMU faults and zero XIDs.**
>
> - **Reference Turing TU104 (`x86_64`, Linux `6.8`, stock `570.144`, RTX 2080
>   SUPER Max-Q, 2 GiB vGPU, `-vga none`, 2026-12-05, `07854999`).**
>   Coherent Host PMA **GDDR6 VRAM** (`gsp_phys_gddr6_vram=1`, 64 KiB
>   residency state machine, `bDisableCompbitBacking=1`), `PERF_BOOST_SET_2X`
>   **P0 boost clocks**, **28 GR0 / 32 CE** verbatim hardware lanes, shared host
>   TSG + ContextShare, `NV902D` Z-clear guard (`0x02b8`), Turing sparse PTEs
>   (`VALID=0, VOL=1`), 8 GiB VAS mirror with 2M/64K fast-skip, and 24-slot
>   status-ring reply headroom. Single-boot uncut 1080p60 showcase verified
>   (`files.vgpu.io/files/open-iov-vgsp-1080p60-showcase-20261205`):
>   * **GDDR6 D2D (256 MiB, PyTorch):** **300.6 GB/s**; **FP16 4096² GEMM:**
>     **21.79 TFLOPS**; **FP32 512²:** `max_abs_err=3.815e-05` PASS.
>   * **vLLM (`Qwen2.5-0.5B-Instruct`, FP16, 4/4 CUDA Graphs):** **104.0 tok/s**
>     (B=1) / **439.0 tok/s** (B=4).
>   * **CUDA 12.8 compute battery:** **15 / 15 PASS** (`bad=0`, `1.87–2.31 s`
>     per binary).
>   * **Graphics (1920×1080, zero faults):** DOOM OpenGL 4.6 **~244 FPS**, DOOM
>     Vulkan 1.4 **~89 FPS**, Half-Life 2 DXVK-Native **93–114 FPS**.
>   * Clean GSP-RM suspend (`229 ms`, `MAILBOX0=0x80000000`, `WPR2` down) and
>     host `nvidia` rebind without reboot.
> - **Supported DGX Spark Blackwell GB10 (`aarch64`, Linux `7.0.0-1019-nvidia`,
>   MOK-signed, stock guest `580.196.07`, `10de:2e12` SM 12.1, 2026-12-07,
>   `9e239194`).**
>   In-module `mdev_compat.c` (`!CONFIG_VFIO_MDEV`), SEC2 EMEM COT v2 boot +
>   `580.178.04/gsp_ga10x.bin` (`.fwsignature_gb20y`), 0FB coherent unified
>   LPDDR5X memory, 5-level 57-bit Blackwell GMMU v3 (`PCF` uncached ACE vs.
>   cached, sparse PTE `PCF=1 = 0x8`), eager golden GR0 context init at boot
>   (preventing GR-ELPG corruption with ELPG intact), Blackwell `CA6F`
>   tail-semaphore ring-wrap tracking (50×–64× 3D speedup), `SET_PB_SEGMENT_EXTENDED_BASE`,
>   host carveout isolation (`0x20801360`), and 0FB graphics/UVM VAS isolation.
>   Uncut 1080p60 showcase verified (`files.vgpu.io/files/open-iov-vgsp-gb10-spark-1080p60-20261207`):
>   * **OpenGL 4.6 (`glmark2 1280×720`):** Score **1,556** (`shading:phong`
>     **3,139 FPS**, `build` **2,579 FPS**, `bump` **2,544 FPS**, `jellyfish`
>     **587 FPS**; Geometry + `GL_NV_mesh_shader` PASS).
>   * **Vulkan 1.4 (`vkmark 1280×720`):** Score **1,204** (`effect2d` **1,276
>     FPS**, `shading` **1,258 FPS**, `texture` **1,236 FPS**; `vkcube` 1,000
>     frames).
>   * **Simultaneous triple coexistence:** OpenGL (`385 FPS`) + Vulkan + PyTorch
>     CUDA Graphs (`max_err=0.000000`), **0 faults**, **11 ms** clean GSP-RM
>     suspend and host `nvidia` hand-back.
> - **Multi-Node 128 GiB GB10 Scale, Dual-Rail ConnectX-7 RoCE & Zero-Coroutine
>   `io_uring` Storage (2026-12-08, `master @ a224386c`).**
>   Dedicated `gsp-verbatim` polling kthread (`11–20 µs` submit/done), hardware
>   non-stall IRQ wakeup (`CPU_INTR` W1C/W1S, fixing 100 ms `cudaEventBlockingSync`
>   stalls), Blackwell 2 MiB `PD0.big` huge-leaf PTEs + contiguous ARM SMMUv3
>   `sg_table`, 128 GiB VAS mirror (`nvidia-vgpu-gb10-128g`, 65,536 windows,
>   65,536-bucket O(1) ownership hash), zero-`vfio_dma_rw` pinned USERD
>   (`0.22 µs` vs. `5.9 µs`), GPFIFO (`0.62 µs` vs. `38.4 µs`), PT cache
>   (`pt_cache_ht`), and GSP-RM `cmd_queue` header (`51,257 -> 0` reads),
>   race-free `pte_smart=1` (`pte_settle_ms=100`, 600 s fallback), Tegra BPMP
>   Fmax + `CONTINUATION_RECORD` (fn 71) `rpc_sequence` fix + `0x2080e0af` GPC
>   clock lock, **64-deep GPFIFO pipelining** (`64 × 64 B` tails when `l2flush=0`),
>   10 ms status-drain coalescing, adaptive idle backoff (cutting host CPU burn
>   & shared SoC TDP contention), and **`tools/vhost-blk-uring/`** (zero-dep
>   multi-queue `io_uring` `vhost-user-blk` daemon: `17k–53k -> 179k–204k IOPS`
>   at `qd=64`, `38k–56k -> 200k–351k IOPS` at `qd=128`, 91% raw NVMe).
>   * **2× DGX Spark `DeepSeek-V4.1-Flash-1017` (`TP=2`, `s016-ci`, dual-rail
>     ConnectX-7 VFIO RoCE `216.85 Gb/s` = 100% bare metal, `NCCL 2.30.7` 8 MB
>     AllReduce `17.92 GB/s`, `B12X_ROCENANTE` 80-op CUDAGraph `1.55 ms`):**
>     `smoke.py` **3/3 PASS** (text, tool calling, vision), prefill 8k
>     **596–737 tok/s** (peak `757.7`, **96%–101%** of same-day bare metal),
>     prefill 32k **674–706 tok/s** (peak `772.8`, **98%–103%** BM), decode
>     `C=1` code **12.77** (**134%** BM), `C=1` prose **11.73** (**144%** BM),
>     `C=2` code **18.54 tok/s agg** (**113%** BM), FP8 4096³ **64.65–67.28
>     TFLOPS** (**101.1%** BM), BF16 **36.13–36.58 TFLOPS** (**99.6%** BM),
>     **0 GPU/MMU faults**, **0 XIDs**. *(Same-day hardware note: both bare-metal
>     and VM runs were subject to identical host-level `SW Power Capping`.)*
> - **Honest open frontiers (2026-12-08):**
>   * **Security & stability hardening** before untrusted multi-tenant production
>     (adversarial RPC/pushbuffer/GMMU fuzzing, strict fault containment and
>     channel-reset recovery, formal audit).
>   * **Strict multi-tenant enforcement**: multi-mdev coexistence works; hard
>     concurrent VRAM quotas, fair-share GPU scheduling, and end-to-end
>     multi-tenant GMMU enforcement are active engineering work.
>   * **Guest `dma-buf` / discrete-VRAM PCI P2PDMA export**: guest
>     `CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED` currently reports `0` (not needed
>     for 0FB unified-memory RoCE with `B12X_ROCENANTE` or `NCCL 2.30.7`;
>     required for discrete-VRAM GPUDirect RDMA over `ibv_reg_dmabuf_mr`).
>   * **Windows guests (WDDM / DirectX 11/12)** and **non-KVM hypervisor
>     transports** (Xen, Qubes OS Air, OpenXT/Argo).
>   * **Broader GPU matrix** (community RTX 3090 Ampere Rust fork at
>     `github.com/luke/open-iov-rs`; expanding native `vgsp.ko` support
>     across Ampere, Ada Lovelace, Hopper, and Blackwell).
> - **Host unit/regression suite:** `make test-fast` **32 / 32 PASSED** (x86_64
>   Linux 6.8 + aarch64 Linux 7.0 clean builds).
>
> **Snapshot: 2026-12-03 ~14:50 (observer wiki/status round; code tip
> `vgpu/master @ 8c29daca`; supersedes the 2026-11-29 ~12:35 entry below).**
> **The graphics video gate is met.** The host demand-paged BAR1 GMMU plus the
> verbatim GL/CE execution plane put real stock-guest GZDoom and DOOM 1 frames
> on a **1080p60 virtual display**, captured zero-copy from BAR1; OpenGL 4.6 +
> CUDA 12.8 coexist in one boot. Two 1080p60 videos and driver src+bin
> tarballs are uploaded and full-decode verified.
>
> - **Mechanism.** Host demand-paged BAR1 GMMU (`kernel/bar1_mmu.c`,
>   `bar1_mmu=1` default; `BAR3`/`PDB3` latch, Turing `VER2` walk,
>   `MMU_INVALIDATE` zap, `DUAL_PDE_BIG` shift-8 fix) removes the black-pixel /
>   Xorg `seq=17` SPH-error class (zero SPH, zero GPU faults). The verbatim
>   GL/CE plane (`kernel/gsp_phys_verbatim.c`, `gsp_phys_verbatim_gl=2`,
>   `gsp_phys_verbatim_ce=1`) runs the guest's own GL and copies verbatim, no
>   guest driver change. `/sys/kernel/debug/vgsp/gsp-phys-bar1` is exported for
>   read-only `mmap()`; a host tool de-tiles the NVA080 surface (TU104 512 B
>   GOB) and encodes 1080p60 with Intel VA-API, no `glReadPixels`.
> - **Frame-rate recovery.** `3cad7fa5` skips idle async-CE BAR1 scans (which
>   quantized `wait_us` 12–55 ms under `verbatim_lock`); `9268b57a` widens the
>   verbatim-busy deferral 100→2000 ms for rebuild/sweep-slice/DDX-reprobe
>   (removing 65–247 ms stutters and a 2.38 s mid-video rebuild freeze).
> - **Same-boot OpenGL + CUDA 12.8.** `774c7346` isolates the UVM SYSMEM
>   semaphore pool and CE-pool pushes from the Xorg GPU-VA overlap
>   (`PAIR_MAX=65536` via `kvmalloc_array`); `37176549` fixes CUDA
>   channel-pool USERD registration/autopin/CE-stride under `bar1_mmu`;
>   `bb700705` reports licensed state 5 at BINAPI `0x20810109`;
>   `c3a78b82` handles dirty recycled VRAM `GP_GET` and shifted CE rings.
> - **Measured deliverables (`3cc887ac`).**
>   * `vdisp13`: XFCE 1920×1080 + windowed 1280×720 GZDoom (Freedoom MAP01),
>     **94.23 fps mean** (3454 swaps), `p50=9 ms`, `p95=16 ms`, 98.2% <20 ms;
>     capture 1800 frames / 29.998 s = **60.00 fps**, `mean_work=2.99 ms`,
>     **0/1800 black frames**, 0 tears, 1736/1800 unique.
>   * `showcase2`: one boot - stock driver info, DOOM 1 E1M1 (75.2 fps active,
>     2280 frames), live post-Doom CUDA 12.8 (`victory_mail rc=0`, 61 s,
>     `VADD n=32768 bad=0`, `STATUS OK`); capture 7380 frames / 123.011 s =
>     59.99 fps, **0/7380 black frames**.
>   * `coexist5`: CUDA acceptance pass (`pass assertions=6 failed=0`);
>     `victory_mail rc=0` 53.085 s with `glburn` 558 frames before it.
> - **Uploads.** `gzdoom-x11-vgpu-20261203-60fps-vdisp13`
>   (video sha256 `a00af9e0…`, 26,835,897 B) and
>   `doom1-e1m1-cuda-vgpu-20261203-60fps-showcase2`
>   (video sha256 `32b00b73…`, 37,051,792 B) on files.vgpu.io, with matching
>   driver src+bin tarballs; all full-decode verified.
> - **Host display preparation for `graphical.target` (no reboot yet).** The
>   host is prepared to run GNOME/GDM on the Intel UHD 630 iGPU while leaving
>   the NVIDIA RTX 2080 SUPER free (`0 MiB`) for `vgsp`: `systemctl set-default
>   graphical.target`, `gpu-manager.service` masked, and
>   `/etc/X11/xorg.conf.d/10-intel-only.conf` written (`AutoAddGPU false`,
>   `Driver "modesetting"`, `BusID "PCI:0:2:0"`). A live 4 s Intel-only Xorg
>   check (`:9`) bound `card1`/`i915`, enabled glamor on the Intel UHD, logged
>   `0` `(EE)`, and kept `nvidia-smi` at `0 MiB`. **The switch takes effect on
>   the next boot; reboot readiness is READY: awaiting explicit human
>   `yes/no`** (HardRule `reboot-approval`). No reboot has occurred (uptime
>   ~5 d 6 h; `gdm` inactive; default target now `graphical.target`).
> - **Wiki round.** `open-iov/wiki/` refreshed on 12 pages (Project-Status,
>   Project-Goals, Project-Plan, FAQ, System-Overview, Host-Module,
>   Physical-GPU-Backend, Execution-Frontier, Execution-Plane,
>   Graphics-Execution, OpenGL, Virtual-Display) plus the site-only Main Page,
>   and this snapshot; **published** to open-iov.org and audited with
>   `check_site.py` (69 pages, 0 problems). Committed `8c29daca` and pushed to
>   `vgpu/master`. This round also marks the superseded reboot-to-149
>   references as history and records the `graphical.target` preparation.
>
> Live at check (read-only): host kernel `6.8.0-151-generic`, uptime ~5 d 6 h;
> `vgsp` unloaded; no mdev; no QEMU; `/dev/shm` empty; the distribution
> `nvidia` driver owns the physical GPU (`nvidia-smi` 0 MiB, ~52 °C). No module
> action, no guest command, no reboot initiated during this check.


> **Snapshot: 2026-11-29 ~12:35 (observer wiki/status round; code tip
> `vgpu/campaign/r76 @ 9e5c101d`; `vgpu/master` at `6b62730f`; both carry the
> 2026-11-25 docs refresh; the campaign work is on `b1-sa-stub`
> (`ff9b7156`) and `vid76-bar1` (`992bd413`), both pushed; supersedes the
> 2026-11-25 ~12:10 entry below).**
> The graphics frontier moved from "the draw executes but stores nothing" to
> the **GLX X11 window map/present**, and the era stack reproduces client-page
> stores again. No non-black window frame, video or upload exists yet. (The
> reboot-to-149 request below was superseded by the 2026-12-03 pivot, which
> works on the current 6.8.0-151 host.)
>
> - **11-26/27 synthetic-store wave.** The anchored synthetic `DRAW_IAB`
>   store hunt was closed by elimination: pass-through constant banks, the
>   VTG stage body, a position-only vertex shader, the vertex
>   layout/attribute bind and the GS/TCS stage were each tested and
>   exonerated, and the draw retires with zero fragments (`0/900` FBO pages;
>   the 2-page red sliver was the synthetic clear). A teardown Oops
>   (`svc_read_ap` null `memcpy` in the GSP service) wedged `vgsp` in
>   "Unloading"; the 2026-11-28 boot cleared it.
> - **11-28 wave.** The synthetic white-colour store was falsified. The
>   client's own draw path faults in its program page (`FAULT-CAP ...
>   prog_va=0x1e8200/0x1e0200 ... fault_et=0xd`, Illegal Instruction
>   Encoding) while the engine does dispatch client shaders. The EGL
>   offscreen path gives a real NVIDIA EGL 4.6 context without SDL/GLX
>   window creation, but the shim FBO readback is still black. The era stack
>: guest kernel 6.8.0-149, the 3 GiB guest-RAM split and the
>   source-rebuilt vid76 module - reproduces the client pipeline:
>   `MME-PACK-REARM` x5, `SHADOW-VTG` x14, zero FAULT-CAP/Class Error and
>   209 `GUEST-WIT` guest-page stores. The EGL ring stayed black.
> - **Host capture lane.** The era module source now exports read-only
>   `gsp-phys-surf-map` and `gsp-phys-surf` debugfs files (the resolved
>   big-surface alias pages), so the host can sample the scene surface with
>   no guest/GPU readback (`992bd413`, module `c210d128`). A host dump of the
>   1502-page 1552x991 surface after a synced EGL run is noise only; the 209
>   stored guest pages are not the visible scene.
> - **Current wall (2026-11-29).** On both 151-rebuilt modules the GLX X11
>   window map/present stalls in the DDX GPU-channel wait (`Wait for channel
>   idle timed out`; the `0xbfef0002` nvPush notifier class 0x3e/0x40, raw
>   slot 19/27/77), and GZDoom hangs at `Creating window [640x480]` while GL
>   context probes that do not map a visible window still pass. `sdl_cap`
>   and x11grab produce zero bytes. The boot lottery (~1/3 good boots)
>   remains the throughput limiter.
> - **Pending reboot (superseded).** The 11-29 request for host
>   `6.8.0-149-generic` (so the original vid76 module could load) was
>   **superseded by the 2026-12-03 pivot**, which works on the current
>   `6.8.0-151-generic` host. Separately, on 2026-12-03 the host was prepared
>   for `graphical.target` (Intel-only GNOME; NVIDIA reserved for `vgsp`):
>   `systemctl set-default graphical.target`, `gpu-manager.service` masked,
>   `/etc/X11/xorg.conf.d/10-intel-only.conf` written, and Intel-only Xorg
>   verified live (NVIDIA 0 MiB). That switch takes effect only on the next
>   boot and is **READY: awaiting explicit human `yes/no`**; no reboot has
>   occurred (host uptime ~5 d 6 h at this check; `gdm` inactive).
> - **Commits since the 11-25 snapshot:** `cbd9b48a`, `9e5c101d`
>   (`campaign/r76`; 2 GiB/3 GiB cycle variants and the BAR1 capture
>   helper), `ff9b7156` (`b1-sa-stub`, QMD-entry VTG author), `2d405cab` and
>   `992bd413` (`vid76-bar1`, BAR1 capture backport and the surf dump).
>   All pushed.
> - **Wiki round.** `open-iov/wiki/` refreshed on 12 pages (Project-Status,
>   Project-Goals, Project-Plan, FAQ, System-Overview, Host-Module,
>   Physical-GPU-Backend, Execution-Frontier, Execution-Plane,
>   Graphics-Execution, OpenGL, Virtual-Display) plus the site-only Main
>   Page; **published** to open-iov.org (revs 24311-24323) and audited with
>   `check_site.py`: **69 pages, 0 problems**; live diffs for Project Status,
>   Virtual Display and the Main Page are identical to the tracked sources.
>   Software-rendering references remain absent.
>
> Live at check (read-only): host uptime 1 d 4 h (boot 2026-11-28 ~08:17);
> `vgsp` unloaded; no mdev; no QEMU; `/dev/shm` holds only stale
> `kvmfr-*`/`kvmsr-*` segments (no guest RAM); the distribution `nvidia`
> driver owns the physical GPU (0 MiB used, 54 C); 2 users logged in. No
> module action, no guest command, no reboot initiated during this check.

> **Snapshot: 2026-11-25 ~12:10 (observer wiki/status round; code tip
> `e0990c00`; this refresh is `e7660ca9` on `vgpu/master` and
> `vgpu/campaign/r76`; the working tree carries the acting session's
> uncommitted guest-RAM low-split fix and an untracked
> `tools/guest-diag/bar1_cap.c`, both left untouched; supersedes the
> 2026-11-22 ~16:40 entry below).**
> `master` was merged from `campaign/r76` (59 commits) on 2026-11-24. The
> partial-MME/DS-poison class that blocked the draw is closed on the measured
> lane and the synthetic `DRAW_IAB` executes on the physical engine with zero
> DS fault. The remaining wall is the draw's **store** and the GL client's
> **completion wait**. No non-black window frame or video exists yet.
>
> - **Master merge (2026-11-24 19:35).** `master` = `e0990c00`, a `--no-ff`
>   merge of `campaign/r76` (59 commits); `campaign/r76` was fast-forwarded to
>   it and both were pushed. The only conflicts were the wiki/status docs; the
>   resolution takes the 2026-11-22 refresh (it explicitly supersedes the
>   2026-11-20 entry, which stays in history). `make kernel` green on
>   6.8.0-151. The earlier "no master merge until the video" note is
>   superseded by this owner-approved merge; there is still no release tag.
> - **r1786-r1813 (11-22 18:45 -> 11-24 00:15), in order.** The V_Init 4 GiB
>   wave was root-caused to the guest MEMSYS static config (`comprPageSize=0`
>   -> alignment `0xFFFFFFFF`) and fixed by serving the TU104 MEMSYS static
>   config (`2f967be9`), so GZDoom passed V_Init to MAP01. The client's own
>   MME macro body was captured (r1793, `c2397004`); the guest-RAM map was
>   corrected for the then-known layout (r1794); the in-game fetch stall was
>   fixed with the DDX early kick + re-arm extended to the GL draw ring
>   (r1795); the per-fire context reset made the client body re-publish and
>   the pack complete 2799/2799 (r1797); the 12-bit section count was fixed
>   and the 8-call draw window launched (r1798/r1799); the release tail
>   subchannel and CB aperture were fixed (r1800/r1801); the window-only
>   replay drained when it carried the pack prelude and the first draws
>   executed (r1805/r1806); the warm-sem gate class was fixed (r1807/r1808);
>   pack residency was root-caused to the r1810 over-capture (r1811/r1812,
>   `75ec0896`); and the IRAM-gate break
>   (`sema_gl_mme_iram_gate_break=1`, `cb95d43a`) made the client's `CALL(0)`
>   execute from the client body with verified IRAM and no poison. The wall
>   became the draw's stores (NO-STORES).
> - **11-24 post-reboot wave.** The first 3D draw window retires; the X/DDX
>   kicks are skipped (`sema_gr_skip_ddx=1`) and a strict non-3D GL gate stops
>   the 227-word startup push from parking the engine. The host BAR1 sampler
>   path was committed (`5bbdd3a7`): the scene surface is a contiguous VRAM
>   shadow run readable from the host without a guest/GPU readback, and the
>   60 fps encoder is in place. The B1 diagnostics in `/tmp/opencode/wt-b1`
>   (local branch `b1-sa-stub`, commits `a5c53833`, `4ddce26b`, `0918e393`;
>   **not pushed**) established that the MME is not waiting (ESR bit 31 is
>   `_EN`, not a fault), stubbed the only real SA collision (slot 58 inside
>   golden slot 57), added a gated PBDMA `GP_GET` writeback, and added the
>   final-window CALL elision. The boot lottery became the limiter: on 11-24
>   roughly half the boots reached a 3D window (guest panics/soft-locks on the
>   others); `e2fsck -fy` does not remove the instability.
> - **11-25 wave (guest-RAM split + admission + DRAW_IAB).** The guest-RAM
>   file layout is **2 GiB-based, not 3 GiB**: six independent guest pages
>   (pagemap PA vs the lkr found in `/dev/shm/vgpu-guest-ram`) prove file
>   offset = GPA - 0x80000000 for the high range. `tools/guest-diag/cycle-r1780.sh`
>   now sets `LOW_SZ=2 GiB` (a one-line local change, uncommitted; the
>   `HIGH_SZ` expression still uses the old 3 GiB subtraction and was left to
>   the acting session). State-window admission
>   (`sema_gl_win_state_admit`) plus a `SET_REPORT_SEMAPHORE` forward-only
>   apply makes the 165/258-word state windows replay and the real draw
>   windows admit and retire (`3D mark admitted ...`, 8-50 ms,
>   `ch_rel=0xc0ffee02`, no MME poison with `sph_gs_addr=0/maps=6`). The
>   alias-of-alias fix (an operand already inside a `gsp_phys_gr_surf[].alias`
>   run is left unchanged; the discarded DRAW_IAB miss is rolled back) and the
>   j1 (VTG) bind (bind the already-authored VTG SPH page, keeping the builtin
>   author only for a GZDoom-CALL(0) window) make the synthetic `DRAW_IAB`
>   execute on the physical engine with **zero DS fault** (vid169:
>   `SPH-SLOT1-BIND`, `MME-DRAW-IAB-SYNTH ... reloc=3/3`, `MME-EXEC-CALL
>   slot=34 addr=0x265 mac=0x22`, `trap=80000000 ds_esr=80000000`, no WEDGE).
>   The prior "MME poison" was a DS fault (`EN+VSA+SPH18_ERR`) from the
>   missing slot-j1 bind, not an MME data fault. The 1280x720 virtual screen
>   (900 pages) makes the surface alias build succeed; 1920x1080 exhausted the
>   scratch budget.
> - **Current wall (2026-11-25).** The draw executes but writes nothing the
>   guest can see: `GR-PHASE ... tracked=900 wrote=0 ro=0`, `GUEST-WIT` shows
>   no relocated operand page changed (a black store is invisible, so
>   zero-store is the conservative reading). The GL client still spins in
>   `libnvidia-glcore` (`sched_yield`) for a completion; the module publishes
>   on its own ladder lane (`publish_locked(bar0, rmcall_va_pb)`), not the
>   client's `channel+0x1b028`, and the client's report-semaphore tail
>   (`sem_va=0x10c004 payload=0xc0ffee02`) is not satisfied. Ranked candidate
>   fixes: author the client's own report semaphore forward-only and post the
>   channel event; raise the low-VA floor (`SVC_LOW_REL_VA_LO` 0x4000000
>   rejects `0x10c004`); fix the unmapped engine tail; then test
>   `channel+0x1b028`. GZDoom still stops at `V_Init: allocate screen`; no
>   frames/MAP01; no video.
> - **Release plan.** v1.0.0-rc1 was retracted (2026-11-20). No release tag
>   until CUDA, Chrome, GZDoom, the GL draw-store and the X/DDX FPS gates are
>   green and the acceptance suite passes. The 11-22 master-merge rule was
>   resolved by the 2026-11-24 merge above.
> - **Commits since the 11-22 snapshot:** `464fac2e` through `cb95d43a`
>   (r1786-r1813), `46798f31`, `5bbdd3a7`, `e0990c00` (master merge), and this
>   docs refresh `e7660ca9` (on both `master` and `campaign/r76`). The local
>   B1 commits (`a5c53833`, `4ddce26b`, `0918e393`) are not pushed.
> - **Wiki round.** `open-iov/wiki/` refreshed on 12 pages (Project-Status,
>   Project-Goals, Project-Plan, FAQ, System-Overview, Host-Module,
>   Physical-GPU-Backend, Execution-Frontier, Execution-Plane,
>   Graphics-Execution, OpenGL, Virtual-Display) plus the site-only Main Page;
>   **published** to open-iov.org (revs 24297-24310) and audited with
>   `check_site.py`: **69 pages, 0 problems**; live diffs for Project Status,
>   Virtual Display and the Main Page are identical to the tracked sources.
>   Software-rendering references remain absent; software rendering is not a
>   deliverable.
>
> Live at check (read-only): host uptime 14 h 33 m (boot 2026-11-24 ~21:34);
> a campaign cycle is **live** (`vid178`): `vgsp` loaded, one mdev
> (`50544102-12fb-4033-af4c-d2928196bbac`), QEMU PID 105644, `/dev/shm`
> populated (`vgpu-guest-ram` 12 GiB, kvmfr/kvmsr), 2 users logged in. The GPU
> is bound to the vGPU service, so host `nvidia-smi` reports no supported GPU
> by design. No module action, no guest command, no reboot initiated during
> this check.

> **Snapshot: 2026-11-22 ~16:40 (SESSION 157 continued; HEAD `1c4c9bd2` ==
> `vgpu/campaign/r76`; the working tree carries only this docs refresh; no
> master merge until the video gate is green; supersedes the 2026-11-20 ~15:45
> entry below).**
> The virtual-display route is implemented and the mode-parity and VBO gates
> are green; the remaining wall is MME pack residency on the second direct-GL
> window. No vGPU-rendered video exists yet.
>
> - **Correction to the 2026-11-20 morning entry (r72b).** `GR-FETCH-EDGE
>   ... gpget 6->7 at +1ms` proves the PBDMA does fetch the `0xbeef0100`
>   launch and the engine writes the channel release; r71's "GP_GET frozen"
>   reading was wrong. The 0.255 FPS floor was host-side: the synchronous
>   forensic MME spin (2.8 s, enabled only by debug params) plus the ~2.45 s
>   no-write retirement wait when the GL window stores 0 of 1024 tracked
>   pages. r73's beef `GR-FAST-RO` election cuts `retire_ms` 1337 -> 12 and
>   `post_ms` 1118 -> 52; the beef lane still wrote 0 pages and raised
>   `SHADER-EXC 0x1528` / `Illegal Instruction Encoding`.
> - **r74/r75 (`3f34d58a`).** The `+0xb00` QMD entry is inside the VTG
>   SPH+SASS image; the known-good VTG image is mirrored into the win0
>   program shadow on the GL draw ring (`gsp_phys_gr_shadow_vtg`, default 1).
>   r75a: 11 `SHADOW-VTG` mirrors, 0 `Illegal Instruction` on the X/DDX lane,
>   DDX launches 109-131 ms; the beef lane has no measurement yet.
> - **11-21/11-22: native GL objects root-caused to nvClip mode parity.**
>   The r84-r84f family fixed the DDX tracker/notifier path; the display
>   engine re-baselines the EVO control page on every `0xa58` (`ea07f8e1`).
>   A one-pDevice structural deadlock was proven and recorded (`0ba6b534`):
>   the buffer-location path needs a GPU-screen association whose
>   `ScreenInit` flips `screens[0].modeNum` odd, while even parity without the
>   association leaves no GLS render device.
> - **Guest virtual display (owner directive: one mdev, guest program
>   allowed).** The host vGPU display lane is implemented and merged
>   (`36dcc2dc`, merge `4c5f72ba`): `0xA083` head queries and `0xA080`
>   config/set-surface/cleanup controls, a per-vgpu surface record, and a
>   pitch-linear present into the emulated BAR1 scanout window. The guest
>   package `tools/guest-diag/vdisp/` (`7f70995b`) provides the
>   LD_PRELOAD `glXSwapBuffers` sink (`glFinish` + `glReadPixels(GL_BACK)` ->
>   FIFO -> `ffmpeg`), the NoScanout X config, `mode-even-gate.sh`,
>   `globjprobe`, `glburn`, the upload sink and the host/guest drivers.
>   Decisive negative: the stock DDX's built-in virtual HAL requires
>   `0xA083` in the guest kernel's class list, and the stock TU104 list does
>   not advertise it, so that HAL cannot be selected; the guest-side program
>   is the supported route.
> - **Deterministic mode parity + VBO gate (`61043b10`).** The first X of a
>   boot flips the shared word 2->3 ~0.7-0.9 s after GLS enable; a restarted
>   X starts at 2 and stays even (15,458/15,458 `MODE 2` samples in `vid1`).
>   With the campaign module and the gate: `glBufferData(data)` `err=0`,
>   `glMapBufferRange` non-NULL, content `0xa5`; FBO remains `0x8cdd`.
> - **r1783/r1784/r1785.** `3b7310e1` (r1783) walks the emitted 3D window
>   with the FIFO run grammar and cuts it at the last complete run boundary:
>   zero `Ch 00000001 ... Off 0x1654/0x1b34/...` data faults, zero
>   `ILLEGAL_OPCODE`, launches complete. `841b51b5` (r1784) clamps seven
>   `NV_U32_MAX` entries in the physical KGR context-buffer snapshot,
>   removing the 4 GiB/OOM class. `1c4c9bd2` (r1785) adds BLOCKVAL with the
>   hardware's 13-bit count plus the emitted-block dump.
> - **Current wall (named).** GZDoom stops at `V_Init: allocate screen`; the
>   guest GL thread spins in `libnvidia-glcore` (`sched_yield`) for a GPU
>   completion. The second direct-GL `0xbeef0100` window runs against a
>   partial MME pack (`ir_words=1608/2805`, `pack_done_gen=0`); the missing
>   continuation is never emitted, the MME latches `esr=badf1201 pc=513`, and
>   the lane is poisoned. A/Bs: prelude off = 0 poison but `has_draw=0`;
>   partial-keep-window off = 19 timeouts; block cap 3968/split off = same
>   poison. Zero captured frames (`sdl_cap frame=0`, `mp4=0`) in every cycle.
> - **Release plan.** v1.0.0-rc1 was retracted; v1.0.0 only after CUDA,
>   Chrome, GZDoom, the GL draw-store and the X/DDX FPS gates are green and
>   the acceptance suite passes. No master merge until then (owner rule).
> - **Commits since the 11-20 snapshot:** `ea07f8e1`, `c7500398`,
>   `0ba6b534`, `36dcc2dc`, `4c5f72ba`, `7f70995b`, `3b7310e1`, `61043b10`,
>   `cfa58bf5`, `841b51b5`, `1c4c9bd2` (r84-r84f precede `c7500398`); HEAD
>   `1c4c9bd2` == `vgpu/campaign/r76`, pushed. `vgpu/master` stays the docs
>   line at `a10d6561`.
> - **Wiki round:** `open-iov/wiki/` refreshed on 12 pages plus the site-only
>   Main Page, Documentation and Sidebar; a new **Virtual Display** page
>   documents the guest sink, the deterministic mode-parity gate, the host
>   `NVA080`/`NVA083` lane, the A/Bs and the named next step. Published to
>   open-iov.org (revs 24280-24295; `check_site.py`: **69 pages, 0
>   problems**). Software-rendering/llvmpipe references were removed from
>   the wiki: software rendering is not a deliverable.
>
> Live at check (read-only): host uptime 4 h 58 m (boot 2026-11-22 ~11:38);
> `vgsp` not loaded; no mdev; no QEMU; `/dev/shm` empty; `nvidia` loaded for
> the host's own GPU; pstore empty; no Xid/Oops; no module action, no guest
> command, no reboot initiated during the check.

> **Snapshot: 2026-11-20 ~15:45 (SESSION 157 continued; HEAD `3f34d58a` ==
> `vgpu/master`; working tree clean; the host is clean (no QEMU, no mdev,
> `vgsp` unloaded); supersedes the 2026-11-20 ~11:40 entry below).**
> The CUDA battery and GL pixel gates were closed on two-boot proofs, but the
> **latest full acceptance run is red** on their known reproducibility classes;
> the X/DDX FPS gate is open and its original diagnosis was corrected.
>
> - **r71's "GP_GET frozen" was WRONG (r72b, 11-20).** The PBDMA fetched the
>   `0xbeef0100` launch in ~1 ms (`GR-FETCH-EDGE ... gpget 6->7 at +1ms`) and
>   the engine wrote the channel release; the 0.255 FPS floor was host-side:
>   the forensic MME spin (2.8 s, enabled only by the debug params used in the
>   ad-hoc recipes) plus the ~2.45 s no-write retirement wait when the GL
>   window stores 0 of 1024 tracked pages. r66/r65 completion edges are not the
>   wall; neither is a missing release author.
> - **r73 beef read-only election (uncommitted proof, now in `3f34d58a`).**
>   Extending the r68 first-scan-zero election to the beef GL ring cut
>   `retire_ms` 1337 -> 12 ms and `post_ms` 1118 -> 52 ms (r73a). The FPS gate
>   is still not reached: every beef launch wrote 0 tracked pages, and the
>   engine raises `SHADER-EXC 0x1528` / `Illegal Instruction Encoding` on the
>   draw.
> - **r75 program-page root cause + shadow mirror (`3f34d58a`, 11-20 15:08).**
>   The QMD program entry `+0xb00` lies **inside** the VTG SPH+SASS image
>   authored at `family+0x900`; r74's `skip=prog-overlap` guard was the wrong
>   action (it traded a clobber for an empty stage). r75 mirrors the known-good
>   VTG image into the win0 program shadow on the GL draw ring
>   (`gsp_phys_gr_shadow_vtg`, default 1; r74 guard reverted) and keeps the r73
>   election (`gsp_phys_gr_ro_beef`). r75a: 11 `SHADOW-VTG` mirrors and 0
>   `Illegal Instruction` on the X/DDX lane, DDX launches 109-131 ms; the beef
>   lane has **no measurement yet** (GLX bring-up lottery; draw-synth RT0
>   admission rejected; one admitted push produced no launch/store).
> - **GLX/dma-fence bring-up lottery now dominates.** A hung GLX client blocks
>   in `poll()` on an unsignalled dma-fence `sync_file`; a DDX channel-idle
>   timeout leads to `Failed to initialize DMA` and Xorg exit. Beef was
>   reached in 2/4 boots (r75) and 2/7 (r71).
> - **Latest acceptance run `20261120T194942Z` (11-20 14:49 local) is RED.**
>   Host boot 11/11 green; `t/03` red (`victory_mail rc=1 STATUS FAIL`,
>   205318 ms - the known UVM/GR-wait lottery) and `t/04` red
>   (`GL_FRAME nonblack=0` - the readback pin/copy race: the store and copy-out
>   are red in the log, no `RB-SNAP copy` served). The gate flags were **not**
>   flipped; both gates remain `closed`, so the suite is red until they
>   reproduce every boot. r75d also saw a 400 s `t/03` timeout.
> - **v1.0.0-rc1 RETRACTED (owner instruction).** No release candidate while
>   the gates are open: the local tag was deleted and the rc1 src/bin tarballs
>   moved to `/tmp/opencode/retracted-rc1/`; nothing rc1 remains in the repo or
>   `dist/`. The final v1.0.0 tag + video + tarballs are produced only after
>   CUDA, Chrome, GZDoom, the GL draw-store and the X/DDX FPS gate are flawless
>   and the acceptance suite is green.
> - **Four read-only sub-agent closure campaigns opened:** (a) deterministic
>   beef draw-synth admission / RT0 bind, (b) RB-SNAP replay-on-arm, (c) the
>   GLX/dma-fence bring-up lottery, (d) the CUDA `victory_mail` 400 s UVM/GR
>   wait flake. Each returns a patch + build sha + proof log lines; live
>   testing stays serialized under `/tmp/opencode/vgpu-live.lock`.
> - Commits since the last snapshot: `66b87078` (docs/wiki), `3f34d58a`
>   (r75 checkpoint: GL program shadow mirror + beef read-only election, 89
>   insertions in `kernel/gsp_phys_booter.c`); HEAD `3f34d58a` ==
>   `vgpu/master`, tree clean, no tags.
>
> Live at check (read-only): host uptime 3 d 2 h 52 m (boot 2026-11-17
> ~12:46); `vgsp` unloaded; no mdev; no QEMU; `/dev/shm` empty; the live lock
> is free; `nvidia` loaded for the host's own GPU; pstore empty; no Xid/Oops;
> no module action, no guest command, no reboot initiated during the check.
> The open-iov.org wiki was refreshed alongside this snapshot (11 pages plus
> the Main Page; `check_site.py` 68 pages, 0 problems).
>
> **Snapshot: 2026-11-20 ~11:40 (SESSION 157 continued; HEAD `f8942390` ==
> `vgpu/master`; working tree clean; an orphaned r72b QEMU was still running
> at check; supersedes the 2026-11-18 ~22:30 entry below).**
> The CUDA battery gate is closed and the graphics pixel gate held; the X/GLX
> speed gate is open and its wall is named.
>
> - **CUDA battery gate CLOSED (2026-11-19, round 59).** `MAIL` correct,
>   `VADD n=32768 bad=0` and `STATUS OK` on two consecutive clean-boot
>   `guest-accept --cuda` runs (r59d/e); live `t/03` green with
>   `EXPECT_CUDA_BATTERY=closed` (`artifacts/acceptance/20261119T225057Z`,
>   10 assertions, 0 failed). The gate was re-proven through later rounds
>   (r63a/b two consecutive t/03 greens; r67d, r68b-t03).
> - The wall was crossed by a sequence of bounded fixes, not one change:
>   CE rings resolved from content (`36cbfe66`), the channel-VAS tracker wrap
>   (`47c849a0`), GR ring pairing (`3be286ac`), the CE pool layout
>   (`d7d2164e`), GR ctx-init semaphores (`e462ab74`), CE pool ordinal
>   pairing (`5369dbf8`), the client's payload-2 CE push (`443dc9c8`), the
>   GR ctx-init payload 2 (`eb386166`), dropping the host-path SW methods
>   from the init preamble after the `SET_VALID_SPAN_OVERFLOW_AREA` trio was
>   found to reset FECS (`41c97e61`), the inline re-rooter program-page fix
>   (`951790a3`), the pa=0 fill/relocate fix (`f384a1dc`), the compute-lane
>   inline-retarget gate (`335c05b0`), and the launch-lottery retry plus the
>   CE-init UBSAN fix (`8566a61f`). An earlier TSG engine-inheritance change
>   (`5b23a983`) was falsified by two clean boots and reverted (`b26452fb`).
> - **GL pixel gate held.** The r62b kept-clear replay at keep time
>   (`016e4cb6`) gave two consecutive clean-boot `t/04` greens
>   (`GL_FRAME nonblack=291840`); r63c and r67f re-confirmed. Later `t/04`
>   reds are the pre-existing readback pin/copy boot race (zero `RB-SNAP`
>   lines all boot), not a regression from the CUDA/X work.
> - **X/DDX gate still open; the FPS wall is now named (r64-r71).** X starts
>   on some boots, `glxinfo -B` reports the real NVIDIA renderer and direct
>   rendering, but `glxgears` measures **0.255 FPS** (r64-r71, ~3 frames in
>   11.7 s). The DDX completion edge was fixed and committed (`8a66919e`: the
>   `GR-REL-PAIR` authorship plus a bounded cross-channel fair-share), and
>   the DDX launch retirement was cut from ~2.5 s to a 10-18 ms read-only fast
>   path (checkpoint `f8942390`; per-launch p50 221 ms), but FPS did not move.
>   r69 named the real wall: the **direct-GL client-ring launch completion**
>   (`h=0xbeef0100`, `push=0x400108c`, 59580 B), which has no QMD module-sem
>   word (`qmd_rel=0`); its channel word `0xc0ffee02` lands only seconds
>   later. r70's fetch-gated host author was **disproven** by r71: `GP_GET`
>   stays frozen (`gp_put` advances, `GP_GET` never does), so the PBDMA never
>   fetches the launch and no release word can legitimately be authored.
>   The X/GLX bring-up also remains a lottery: a hung GLX client blocks in
>   `poll()` on an unsignalled dma-fence `sync_file`, and a DDX channel-idle
>   timeout leads to `Failed to initialize DMA` and Xorg exit. Chrome 158 is
>   installed in the guest, but its GPU probe is `none` while headless.
> - **Release plan (owner decision, unchanged):** close all gates first, then
>   tag v1.0.0 and package source + binary tarballs; the only video in the
>   tree is the 0.9.9 preview, so it is not the 1.0.0 deliverable.
> - Commits since the last snapshot: `b26452fb`, `36cbfe66`, `47c849a0`,
>   `3be286ac`, `d7d2164e`, `e462ab74`, `5369dbf8`, `443dc9c8`, `eb386166`,
>   `41c97e61`, `951790a3`, `f384a1dc`, `b5b4de81`, `335c05b0`, `016e4cb6`,
>   `8566a61f`, `8a66919e`, `f8942390`; HEAD `f8942390` == `vgpu/master`,
>   tree clean.
>
> Live at check (read-only): host uptime 2 d 22 h 41 m (boot 2026-11-17
> ~12:46); `vgsp` loaded (refcount 0); no live mdev (`/sys/bus/mdev/devices/`
> empty); no cycle script holds `/tmp/opencode/vgpu-live.lock`; an **orphaned
> r72b QEMU** (PID 838610, started 2026-11-20 09:25) is still running with
> its guest RAM and kvmfr/kvmsr files in `/dev/shm` (12 GiB), and the r72
> instrumentation patch is preserved uncommitted in the r72 evidence
> directory; `nvidia` loaded for the host's own GPU; pstore empty; no
> Xid/Oops; no module action, no guest command, no reboot initiated during
> the check.
> The open-iov.org wiki was refreshed alongside this snapshot (11 pages plus
> the Main Page; `check_site.py` 68 pages, 0 problems).
>
> **Snapshot: 2026-11-18 ~22:30 (SESSION 157 continued; HEAD `5b23a983` ==
> `vgpu/master`; the working tree is clean; the round-31 launch is pending and
> an orphaned r31b QEMU is still running; supersedes the 2026-11-18 ~12:40
> entry below).**
> The graphics gate held; the CUDA wall moved twice and is now inside the
> guest's UVM registration path.
>
> - **GL pixel gate held.** Re-verified on clean boots with the new modules:
>   `GL_FRAME nonblack=291840` and `t/04` green (r27e, r28d, r29c, r31b;
>   `# gl: 5 assertions, 0 failed`, gl.5 XFAIL on the open X DDX gate). No
>   regression from the CUDA-side changes.
> - **CUDA device enumeration held** (`DEVICE NVIDIA GeForce RTX 2080 SUPER
>   cc=7.5 sm=48`; t/03 4/4 with cuda.3 XFAIL).
> - **CE push page fixed (`e5507958`, 11-18 14:00).** The 124 B UVM CE push
>   class was a learned identity pair (`svc.map` answered
>   `va=0x120021d30 -> pa=0x120021d30`, a zero page); `svc_lookup_trusted()`
>   now skips learned identity pairs, and short CE/UVM pool pushes are
>   resolved through the content-discovered directory under a full stream +
>   this-channel-release proof. r27d/e/f: 53 pushes/releases consumed (was
>   138 `plausible=0 unreadable=1`); the discovered walk agrees with the boot
>   cache.
> - **Fresh-CE ring-walk seed proven (`d992c23b`, 11-18 14:33).** The pump
>   started a fresh CE channel at idx 38/expected 39, so entries 0..37 never
>   decoded. The seed sets `last_get = put - min(put, entries-1)` and
>   `expected_sem_payload = 1`; r28b: `channel 0xcaf00012
>   gpfifo=0x121010000 entries=1024 eng=11`, `fresh CE walk seed ... put=1
>   last=0 -> 0 exp=1`, entry 0 decodes (`want=1 exp=1`), backlog through
>   idx 37, tracker release lands (`pool-wr cur=37 -> val=38`).
> - **Current CUDA wall (named, guest-side): the UVM page-tree-init push.**
>   `UVM_REGISTER_GPU` (`ioctl(0x25)`) takes `g_uvm_global.parents_lock` and
>   spins in `uvm_push_end_and_wait` inside `uvm_page_tree_init`, waiting for
>   a channel tracking-semaphore value the emulation never completes; the
>   lock is self-held by the client's own thread, every later CUDA attempt
>   queues on it, and teardown trips `0x100000001`. r29 proved there is no
>   boot-time leak (`owner=0` before CUDA). r29b's host log shows no CUDA RM
>   ALLOC at all (only the X/DDX CE channels `0xcaf00012..0xcaf00049` and
>   three TSGs): the page-tree-init push's channel was never registered with
>   us, and r29a got past it on the same code, so this is a boot-dependent
>   race, not a fixed absence. The 124 B page class is fixed; the battery
>   still ends `rc=137` and `EXPECT_CUDA_BATTERY=open`.
> - **Checkpoint `5b23a983` (11-18 22:21) - unverified for CUDA.** It carries
>   round 30's TSG engine-inheritance change (a class-`0xc46f` channel with
>   engineType 0 inherits a copy-engine type >= 9 from its `0xa06c` TSG; the
>   TSG note now requires `params_size >= 16` and records `params+12`
>   engineType), so the CUDA/UVM channel-pool pushes are no longer classified
>   as GR. It was not booted for CUDA before commit; r31b (GL only) ran on
>   the same dirty tree and passed `t/04` (`nonblack=291840`). Round 31 must
>   build it, find the page-tree-init push's channel and author its release
>   forward-only, and require two consecutive boots past `cudaMalloc` before
>   flipping the gate.
> - **Acceptance state:** `t/03` green as designed (DEVICE + 4/4, cuda.3
>   XFAIL); `t/04` green with the gate closed (5/5, gl.5 XFAIL). The live lane
>   still SKIPs when a campaign holds the lock.
> - **Release plan (owner decision):** close all gates first, then tag v1.0.0
>   and package source + binary tarballs; the only video in the tree is the
>   0.9.9 preview, so it is not the 1.0.0 deliverable.
> - Commits since the last snapshot: `e5507958`, `d992c23b`, `5b23a983`;
>   HEAD `5b23a983` == `vgpu/master`, tree clean.
>
> Live at check (read-only): host uptime 1 d 9 h 36 m (boot 2026-11-17 ~12:46);
> an **orphaned r31b QEMU** (PID 341707, started 2026-11-18 16:46) is still
> running although its mdev is gone (`/sys/bus/mdev/devices/` empty) and no
> cycle script is active; `vgsp` is loaded (refcount 0) and `/dev/shm` still
> holds the 12 GiB guest RAM plus the kvmfr/kvmsr files; `nvidia` loaded for
> the host's own GPU; pstore empty; no Xid/Oops; no module action, no guest
> command, no reboot initiated during the check. The orphan is a cleanup item
> for the acting session, not an active campaign.
> The open-iov.org wiki was refreshed alongside this snapshot (11 pages plus
> the Main Page; `check_site.py` 68 pages, 0 problems).
>
> **Snapshot: 2026-11-18 ~12:40 (SESSION 157 continued; HEAD `78a63e3c` ==
> `vgpu/master`; the working tree carries only this docs refresh; a round-26
> campaign (r26a) was starting at check; supersedes the 2026-11-17 ~01:20
> entry below).**
> The graphics front closed its **pixel gate**, and the CUDA front got its
> device enumerating again on the acceptance battery.
>
> - **GL pixel gate closed (`b5a68b9a`, 2026-11-18 10:42).** A stock guest GL
>   readback now reads a **non-black frame produced by the physical engine
>   through the emulated vGPU**: two consecutive boots printed `GL_FRAME
>   nonblack=291840 px0=(255,0,0)`, and the live acceptance lane is green
>   (`t/04`: 5 assertions, 0 failed; `artifacts/acceptance/20261118T153847Z`).
>   `EXPECT_GL_PIXELS=closed` in `tests/acceptance/expectations.env`; the
>   proof frame is `backups/evidence-20261002-victory/r1780/r23j-artifact/`
>   (`frame.raw/ppm/png/mp4`).
> - **The readback chain, in order:** deterministic accepted-window selection
>   (`f2a4f1be`: the first clear/CALL(0)-bearing window is archived once the
>   surface alias exists and replayed when a later window carries neither);
>   captured-surface engine-HPA notes (`0393a7c6`); zero-read pages healed
>   from the client allocation window (`5bfc0681`); the low-aperture
>   `SET_SEMAPHORE` readback fence and live destination page (`7fa7528e`);
>   the fence delivered with the copy (11.03-11.05 s measured wait down to
>   2.3-7.2 ms) plus a generation-pinned snapshot (`439c52c9`); and the D2H
>   copy's source VA adopted as the readback surface (`b5a68b9a`,
>   `RB-SURF adopt`). Receipts in the winning boots: `GL-WIN-SELECT keep ...
>   clear=0 call0=1 alias_gen=1`, engine clear red (`OUT-UNCH ...
>   guest=ff0000ff`), `RB-SNAP armed why=copy gen=300 first0=ff0000ff
>   adopt=1`, `RB-REPLAY done=0x96000`, then the fence.
> - **CUDA device enumerates (`78a63e3c`).** The CUDA kernel-RM GR channels
>   now inherit the context-share (class `0x9067`) VA space when
>   `hVASpace==0`, so they register `vas=0x5c000007 vas_known=1`; a deferred
>   `DUP_OBJECT` VAS alias is recorded; the t/03 budget is 60 s. r25j:
>   `CUDA_TEST victory_mail rc=137 ms=60093 DEVICE NVIDIA GeForce RTX 2080
>   SUPER cc=7.5 sm=48 mem=1971585024`; `# cuda: 4 assertions, 0 failed`
>   (`artifacts/acceptance/20261118T172545Z`) - there was no DEVICE line
>   before this round.
> - **Remaining CUDA wall (new, narrower):** after DEVICE the client stalls in
>   `cudaMalloc` because it creates only the 20 GR channels - the CE TSG
>   `0x5c00003b` (engineType 11) has **no CE channel**, so the UVM
>   PTE-clear/`cudaMalloc` path has nowhere to submit. The battery still ends
>   `rc=137` (`EXPECT_CUDA_BATTERY=open`); the 124 B page `va=0x12002cbf0`
>   (and `0x12005d728`) still reads all-zero.
> - **GL gate re-checked in r25j:** `t/04` green `GL_FRAME nonblack=192246`
>   (`artifacts/acceptance/20261118T172344Z`); the first run in the same boot
>   was black - the known boot lottery, not a regression.
> - **The acceptance suite is the project gate now** (`1615f3cd`, 2026-11-17):
>   `tests/acceptance/` fast/live/nightly lanes with TAP output, a CI nightly
>   adapter, and explicit `EXPECT_*` gate flags (`EXPECT_GL_PIXELS=closed`,
>   `EXPECT_CUDA_BATTERY=open`, `EXPECT_X_DDX=open`). The live lane SKIPs when
>   a campaign holds the lock.
> - Commits since the last snapshot: the round-13..23 wave (`360658dd`,
>   `13b5e2d1`, `39ee162a`, `389c82f2`, `2182bbd5`, `96afb8d0`, `fc5efeaa`,
>   `e090bcf1`, `fb11cd2e`, `64504976`, `b8aaa3dd`, `1ac583a6`, `e8debb87`,
>   `912c1015`, `f000875d`, `dfaecc2d`, `ff5f5b45`, `6829cb2c`, `3c1b4a5d`,
>   `5221e33c`, `7dc86d22`, `53da87e9`, `0393a7c6`, `f2a4f1be`, `5bfc0681`,
>   `7fa7528e`, `439c52c9`, `b5a68b9a`), the acceptance suite and video
>   tooling (`91405559`, `09848ccf`, `1615f3cd`, `3dee8976`, `82549107`,
>   `3f029484`, `dde55e2d`), and the CUDA context-share VAS fix
>   (`78a63e3c`); HEAD `78a63e3c` == `vgpu/master`, tree clean before this
>   refresh.
>
> Live at check (read-only): host uptime 23 h 47 m (boot 2026-11-17 ~12:46);
> a round-26 campaign (`r26a`) was in progress (the first observation caught
> its early cycle; by the end of the docs round `vgsp` was loaded, an mdev was
> created and QEMU was running); `nvidia` loaded for the host's own GPU;
> pstore empty; no Xid/Oops; no module action, no guest command, no reboot
> initiated during the check.
> The open-iov.org wiki was refreshed alongside this snapshot (11 pages plus
> the Main Page; `check_site.py` 68 pages, 0 problems).
>
> **Snapshot: 2026-11-17 ~01:20 (SESSION 157 continued; HEAD `1db3831e` ==
> `vgpu/master`; the working tree carries only this docs refresh; supersedes
> the 2026-11-16 ~22:55 entry below).**
> The graphics front crossed the **real GPU-GL gate**: the guest now renders
> through the real NVIDIA driver without Xorg/DDX, and the host admits,
> chunks and replays the **real client draw**. The remaining wall is one
> missing input: the client's per-draw MME macro body.
>
> - **Real NVIDIA GL in the guest, no Xorg/DDX.** An offscreen SDL EGL/GBM
>   shim (`GZ_EGL`, `tools/guest-diag/gz_es.c`) gives GZDoom a real NVIDIA
>   context: `GL_RENDERER: NVIDIA GeForce RTX 2080 SUPER/PCIe/SSE2`,
>   `GL_VERSION: 4.6.0 NVIDIA 570.144` (not llvmpipe).
> - **The real draw is decoded, admitted and replayed.** The GZDoom draw
>   window is 12068 B at push `0x402f9d8` (3017 words) and has no
>   `0x3910/0x3914`: its draw is an op=4 IMMD `CALL(0)` to method `0x3800`
>   (`imm=0xd48=3400`) plus CALL slots 44/57/58 (`0x3960/0x39c8/0x39d0`) and
>   7x `0x1b00` inline uploads. It carries no colour-target bind, so
>   RT-gated admission had refused it; recognition now covers the real
>   marker, admission is bind-free, the CALL-bearing chunk is forced first,
>   and every chunk replays verbatim (c1025: `GL-FLUSH admitted=1`,
>   `DRAW-WRITE m=0x3800 op=4`, `3D chunk launch ... draw=1`,
>   `MME-CALL-ARGS slot=0 data=0xd48`, `MME-EXEC-CALL slot=0`).
> - **`CALL(0)` executes without wedging.** eng89t resolves the immediate as
>   an IR address through client SA[0] (then golden) and elides a
>   not-resident op=4 CALL(0) to a NOP (`MME-CALL-UNMAPPED
>   reason=not-resident`). c1026/c1027 entered the captured macro
>   (`macro-status=00000004`, `mpc` 0->4) with no trap; c1027 reached the
>   first DS with real stage data (`DS-FAST2 ds_after=83044206
>   stage=015e0900,015e0a00,015c0400`). Trap `0x80001528` is decoded as a
>   sticky `NV_PGRAPH_TRAPPED_ADDR` latch (bit31 INVALID, subch 0, method
>   `0x1528` = `SET_SHADER_EXCEPTIONS`), not a cause/PC.
> - **Remaining gap (precise): the per-draw MME macro body was never
>   captured.** The 59580-byte prelude carries only the 12 setup macros
>   (573 code words, pc 0..0x98); the draw push has no `0x114/0x11c`; and
>   `0xd48` is a macro length/argument, not an IR entry. The surviving wedge
>   is the synthetic golden body (`badf1201 pc=513 mac=0xf1`) on a
>   non-CALL(0) launch. Next: capture the per-draw `0x114` upload (every
>   beef push plus the X/2D channel) or implement/verify the MME64 body,
>   install it before the draw launch, then check `DS-FAST2 ds_after=8[01]`,
>   `GUEST-WIT va=0x15d`, `wrote>0`, `px0!=0`. No vGPU surface store or
>   pixel exists yet (`wrote=0`, no `px_nonblack`).
> - **GZDoom software-GL video unchanged and verified** (Mesa llvmpipe; four
>   files, 22 s flight + 18 s orbit, 640x480/1280x960, 30 fps) at
>   `https://files.vgpu.io/files/open-iov-gzdoom-20261116`; a
>   guaranteed-quality deliverable, not a vGPU rendering claim.
> - Commits since the last snapshot: `9386fe4b` (`phys_gr_dump_push`),
>   `10e03cd7` (eng89s: real `CALL(0)` `0x3800` draw + GZ_EGL harness),
>   `1db3831e` (eng89t: CALL(0) resolve + no-wedge fallback); HEAD
>   `1db3831e` == `vgpu/master`, working tree clean before this refresh.
>
> CUDA front unchanged (backgrounded while graphics holds the device; its
> 10-30 status stands): `41343c63` green (`victory_mail` `VADD bad=0` +
> `STATUS OK`; `vecadd_loop` 100 launches PASS); the fresh-boot battery's red
> class is D2H-stage with release-discipline fixes staged; the SESSION 143
> Vulkan fence regression is not re-measured.
>
> Live at check (read-only): host uptime 16 h 03 m (boot 2026-11-16 ~09:13);
> the campaign finished its last cycle and the module was unloaded cleanly at
> 00:09:59 (`nv_vgpu_exit` completed; no mdev, no QEMU; host idle); `nvidia`
> stays loaded for the host's own GPU; pstore empty; no Xid/Oops; no reboot
> initiated during the check. The open-iov.org wiki was refreshed alongside
> this snapshot (11 pages, revs 24221-24231; 68 pages audited, 0 problems).
>
> **Snapshot: 2026-11-16 ~22:55 (SESSION 157 continued; HEAD `a06d4b13` ==
> `vgpu/master`; the working tree carries only this docs refresh; supersedes
> the 2026-11-16 ~00:35 entry below).**
> The graphics front crossed from "the `DRAW_IAB` macro executes end to end"
> to "the **host-side draw chain is proven end to end; the decisive wall is
> guest-side submission**".
>
> - **The host chain is deterministic.** The real frame pushes are admitted
>   (a persisted colour-target bind carried from an earlier trusted push,
>   draw markers accepted inside counted method runs, the 14.8-thousand-word
>   window replayed as 40 chunks, a data-led window-start snap, a 128-slot
>   candidate ring); the beef draw lane latches a **clean DS**
>   (`DS-FAST2 ... ds_after=80000000`, c963) at the live-derived GS attribute
>   map (maps=6, no SPH18), with the draw anchor moved after the first
>   `0x3810` vertex-stream run and the raster enables emitted. Capture-less
>   boots get a **golden 2799-word MME pack** from the golden library
>   (`MME-GOLDEN`/`MME-PRELUDE`), and `MME-CALL-HOLD -> MME-CARRY-SAVE ->
>   MME-CARRY-FIRE -> MME-PACK-REARM -> MME-SA-REARM` fires; the prelude
>   latch survives the per-fire channel recycle (`MME-LATCH-KEEP`) and every
>   admitted-window chunk is forwarded in order.
> - **The decisive finding is guest-side** (c990-c1019, 36 boots): the client
>   never submits a non-null `CALL(34)` draw macro: every `0x3910/0x3914`
>   hit is an interior method write with `data=0x0`, no CALL header exists in
>   the admitted windows (`DRAW-SCAN-PRE` found=0), and those cycles logged
>   guest EGL/dri2 failures and OOM kills (six missions `frames=0`). The vGPU
>   path still stores nothing (`wrote=0`, `0/1025`, `px0=0`); the next work
>   is guest-first: repair/verify the guest GL/EGL path and memory, then
>   capture one real frame submission.
> - **GZDoom video delivered** through the guest's **software GL** path (Mesa
>   llvmpipe), not the emulated GPU: four byte-verified files (22 s flight +
>   18 s orbit, 640x480/1280x960, 30 fps) at
>   `https://files.vgpu.io/files/open-iov-gzdoom-20261116`. It is a
>   guaranteed-quality deliverable, not a vGPU rendering claim.
> - **Host incident and recovery:** `vgsp` stuck in the UNLOADING state at
>   09:12 (a sema-service work item never completed; `refcnt=-1`, both
>   `rmmod` and `insmod` blocked). An approved reboot was executed and the
>   host recovered; follow-up: make the sema-service work quiesce bounded so
>   a stuck item can never wedge unload again.
> - Commits since the last snapshot: eng89..eng89r (`ed8a9c6b`, `630f5a0d`,
>   `d2f08383`, `42a9a97b`, `cb008b85`, `4e888f4d`, `9c09d3bf`, `60b1bf75`,
>   `9731649e`, `d9645c7d`, `47a82e6a`, `ffa7e596`, `1ae572c9`, `ebacf220`,
>   `a644d254`, `f0e34c4f`, `116b0ba7`, `a06d4b13`), plus the guest tooling
>   `9c36fba4`; HEAD `a06d4b13` == `vgpu/master`, working tree clean before
>   this refresh.
>
> CUDA front unchanged (backgrounded while graphics holds the device; its
> 10-30 status stands): `41343c63` green (`victory_mail` `VADD bad=0` +
> `STATUS OK`; `vecadd_loop` 100 launches PASS); the fresh-boot battery's red
> class is D2H-stage with release-discipline fixes staged; the SESSION 143
> Vulkan fence regression is not re-measured.
>
> Live at check (read-only): host uptime 13 h 38 m (boot 2026-11-16 ~09:13,
> the approved recovery reboot); `vgsp` loaded (refcount 0); the campaign
> rotated its mdev from `6034deec-1bab-4ecc-b383-5608be912e18` to
> `5aafbae7-de3d-44e0-acaa-8b1d97cbdbfb` at 22:52 with a fresh QEMU cycle
> (12 GiB file-backed guest, kvmfr ivshmem); X alive (display-channel polls
> advancing); `nvidia-smi` reports no GPU (the claim is held); pstore empty;
> no Xid/Oops; no reboot initiated during the check. The open-iov.org wiki
> was refreshed alongside this snapshot (11 pages, revs 24210-24220; 68
> pages audited, 0 problems).
>
> **Snapshot: 2026-11-16 ~00:35 (SESSION 157 continued; HEAD `88d5005a` ==
> `vgpu/master`; working tree clean; supersedes the 2026-11-15 ~16:35 entry
> below).**
> The graphics front crossed a second major gate since the last snapshot:
> **the `DRAW_IAB` macro now executes end to end**, and the remaining wall is
> the **store** (the draw's vertex buffer and render-target visibility).
>
> - c788 (module `6aeb20c7`) is the milestone: the chained saved-window
>   release fired (`MME-CARRY-FIRE mode=release held=68 win=240 push=0x6d6d6500`)
>   -> `MME-PACK-REARM gen=5` -> `MME-SA-REARM 7 slot(s)` ->
>   `MME-DRAW-PLAN slot=34 src_off=0x334 dst_off=0x204 span=14` ->
>   `MME-DRAW-MOVE` -> `MME-FAST ... macro-status=00122266(mpc=614 mac=0x22
>   run=1)`: the draw call runs. Stores still 0 (`NOWRITE-CONFIRMED
>   wrote=0`; two operand pages changed).
> - TCS-off (`45dbcdcd`, eng65) clears the DS latch entirely (the
>   `0x84000420` was the synthesized TCS bind); c792 has no `DS-FAST` line.
> - The `DRAW_IAB` body was decoded with the public Mesa MME toolchain
>   (`mme_tu104_sim`): slot 34 (`0x265`) is a 25-instruction macro that emits
>   **8 draws of 3 vertices** (`SET_VERTEX_ARRAY_START` 0..21,
>   `DRAW_VERTEX_ARRAY` 3). The macro is correct; the no-store cause is
>   downstream.
> - eng66-68 (`ef2e68b9`, `dab4a02c`, `3481e62d`): DRAW-STATE/CALL-ARGS
>   census, synthetic full-RT viewport, release chained after any GR launch.
> - eng69-74 (`5ff47a95`..`88d5005a`): vertex-stream census/persistence and
>   `sema_gl_vs_autobind` (scan a launch data page for a float2 vertex block
>   and prepend VS0 + the Turing size pair on release saves); `GUEST-WIT`
>   widened to launch pages and the big-surface alias pages.
> - c807/c811/c817/c819/c820/c822/c823: the replay is now **syntactically
>   complete**: call order, SA[34], DS (TCS-off clean), viewport 1920x1080,
>   RT0/RT1 alias, nonzero `VS0`/`SZ0`, `mac=0x22`, yet the render target
>   still receives nothing (`wrote=0`, `0/1025`) and `GUEST-WIT` shows only
>   CB/GR-context/report pages written. The 151-word DRAW window carries no
>   vertex format/location/size at all, and the client's captured pushes
>   never bind the stream directly (the only `0x1c00` census hits are
>   SPH-payload false positives).
> - **Remaining hard blockers:** (a) the true per-draw vertex buffer is
>   unidentified (the eng71 scan's CB-page candidate is a heuristic, score 8;
>   a nonzero stale `VS0` also stores nothing); (b) render-target
>   store/alias visibility is unproven (the big-surface alias pages do not
>   populate the WIT, so an RT store would be invisible today). eng74 (`88d5005a`)
> dumps the scanned candidate blob (`VS-BLOB`) and records the
> surface-alias RT pages in the `GUEST-WIT`, so both blockers are
> measurable on the next boot.
> - Throughput: the pack-completion and shallow-boot/X-start lotteries
>   continue (c783-c785, c789-c791, c804 shallow; c823 ran 4 frames black).
>
> CUDA front unchanged (backgrounded while graphics holds the device; its
> 10-30 status stands): `41343c63` green (`victory_mail` `VADD bad=0` +
> `STATUS OK`; `vecadd_loop` 100 launches PASS); the fresh-boot battery's red
> class is D2H-stage with release-discipline fixes staged; the SESSION 143
> Vulkan fence regression is not re-measured.
>
> Live at check (read-only): host uptime 14 h 32 m (boot 2026-11-15 ~10:03);
> `vgsp` loaded (refcount 0) + mdev
> `3b5523a9-ef3a-4f83-8091-da29dce26265` + QEMU cycle c823 (PID 109722, 12 GiB
> file-backed guest, kvmfr ivshmem, since 19:36); X alive (display-channel
> polls advancing); `nvidia-smi` reports no GPU (the claim is held); pstore
> empty; no Xid/Oops; no reboot during the check. The open-iov.org wiki was
> refreshed alongside this snapshot (11 pages, revs 24199-24209; 68 pages
> audited, 0 problems).
>
> **Snapshot: 2026-11-15 ~16:35 (SESSION 157 continued; HEAD `6aeb20c7` ==
> `vgpu/master`; the working tree carries only this docs refresh; supersedes
> the 2026-11-15 ~13:55 entry below).**
> The graphics front moved from "the DS stage image is live" to "the release
> path is deterministic; the blocker is the draw call's **order**". The
> **held-call release path is now host-driven**: a saved-window release
> carrier snapshots the held window at `MME-CALL-HOLD` and re-submits it with
> the calls released once the pack is resident: proved end to end on c772
> (`MME-CARRY-SAVE win=240 held=68` -> `MME-CARRY-FIRE mode=release` ->
> synthetic `GR LAUNCH push=0x6d6d6500` -> `MME-PACK-REARM` gen=5 ->
> `DS-FAST 0x84000420` + `DS-IMAGE st0=st1=020a0481` ->
> `MME-CARRY-COMPLETE`). The slot-34 `DRAW_IAB` question is settled: the call
> **is** in the saved 728-B window and its host entry is correct
> (`MME-CALL-TARGET slot=34 method=0x3910 client=0x265 golden=0x265
> used=0x265`; `MME-CALL-CENSUS ... calls=11 slot34=1`), and the SA[34] golden
> fill lands `entry=0x265` (75-word IR body) without overwriting a live client
> entry. The **remaining blocker is call order**, not window choice or SA
> residency: c780's release replay ran `mac=0x33/0x39/0x0` because the 728-B
> state window places the slot-34 CALL at `off=0x340`, after the `0x33/0x39`
> setup; the last `0x39` latches DS `0x84000420` and the MFE never reaches
> CALL(34). c716's 324-B DRAW window has CALL(34) first (off `0x1c0`) and ran
> `mac=0x22`. A release-window reorder (`a03a68ea`: `[head binds][slot-34
> run][rest]`, receipts `MME-DRAW-PLAN`/`MME-DRAW-MOVE`) is landed but **not
> yet exercised**: the c781/c782 boots never completed the pack. Pack
> completion itself is still a per-boot lottery with three observed classes: a
> poisoned pack-part (c777, `badf1201` / `CARRY-CANCEL ctx-wipe`), no pump pass
> after `MME-CARRY-ARM` (c779), and carry-armed-never-fired (c781/c782; one
> `CANCEL chan-ctx-reset`). eng64 (`6aeb20c7`, landed) chains the release
> behind a successful pack carrier and names a stalled carrier's gate
> (`MME-CARRY-WAIT reason=...`), addressing the c779 no-pump-pass class;
> validation pending. The DS stage image and the authored VTG SPH remain
> live and stable (`st0=st1=020a0481 code=ff007321`; DS `0x84000420` = TI +
> SPH5/10/18), and the DS `0x84000420` bits are the raster gate after the
> draw-issue call; stores are still 0 (`NOWRITE-CONFIRMED ... wrote=0`). The
> latest batch (c783-c785) was shallow: X green, `gl_frames` 3/3 black,
> GZDoom rc=255, no chain, i.e. the X/GL start lottery remains the run-rate
> limiter.
>
> CUDA front unchanged (backgrounded while graphics holds the device; its
> 10-30 status stands): `41343c63` green (`victory_mail` `VADD bad=0` +
> `STATUS OK`; `vecadd_loop` 100 launches PASS); the fresh-boot battery's red
> class is D2H-stage with release-discipline fixes staged; the SESSION 143
> Vulkan fence regression is not re-measured.
>
> Live at check (read-only): host uptime 6 h 32 m (fresh boot 2026-11-15
> ~10:03); `vgsp` loaded (refcount 0) + mdev
> `6320cb2a-5e86-4e37-a21b-3defbff5bbec` + QEMU cycle c786 (PID 76485, 12 GiB
> file-backed guest, kvmfr ivshmem, since 16:34); `nvidia-smi` reports no GPU
> (the claim is held); pstore empty; no Xid/Oops; no reboot during the check.
> The open-iov.org wiki was refreshed alongside this snapshot (11 pages, revs
> 24177-24187; 68 pages audited, 0 problems).
>
> **Snapshot: 2026-11-15 ~13:55 (SESSION 157 continued; HEAD `692a7eb0` ==
> `vgpu/master`; the working tree carries only the campaign parameter file
> `tools/guest-diag/params-r1624.txt`; supersedes the 2026-11-14 ~10:55 entry
> below).**
> The graphics front moved two rungs since the last snapshot: the **MME
> multi-part gate closed** (multi-frame keep-windows; the part-launch poison
> eliminated; the 2799-word pack completes; `MME-PACK-REARM` fires; the fixed-CB
> region is aliased; the released calls run macros through to `DRAW_IAB`,
> `mac=0x22`), and the **DS stage image is authored and live**. The DS gate was
> pinned precisely: the synthesized prelude's j1 override is overwritten at
> execution time by the window's own later `0x2054` slot-1 bind pair, so the
> module now authors a 640-B VTG SPH at `family+0x900` (`SPH-AUTHOR ... first
> word 020a0481 w6=0000f00f`) and **rewrites the window's own slot-1 pair
> operand** to that page (`SPH-SLOT1-REWRITE old=0x01e00300 new=0x01e00900`,
> `692a7eb0`). The DS latch now reads the authored image for both vertex
> slots: `DS-IMAGE st0 w0=020a0481 code=ff007321 st1 w0=020a0481
> code=ff007321`, and the DS value fell **`0x86040626 -> 0x84000420`**
> (`M_PIPE_STAGE TI` + SPH5/SPH10/SPH18): reproduced on two boots (c749,
> c754). A hostile second-family window (a 640-B candidate with `w6=0`, whose
> range overlaps `+0x900`) is guarded: the candidate scan rejects `w6==0` and
> falls back to the builtin image (c748's `badf1201` poison class).
>
> **What remains is the draw-issue call and the stores.** The 728-B draw
> window's released macros are `0x33/0x39/0x1/0x0`; `DRAW_IAB` (`mac=0x22`) is
> not among them, so the draws still do not store (`output retirement wait:
> 0/1030`, `wrote=0`, `px0=0`). c716 ran `0x22` on a 324-B window whose held
> calls had been released by a cross-lane `MME-PACK-REARM` before the launch;
> the next levers are the 324-B window class or the window's own call/SA slot
> census. Fixes along the way: the pump atomic-sleep hoist (the r707e VAS
> verify moved out of `svc.chan_lock`, with `in_atomic()` guards: c741 showed
> the `BUG: scheduling while atomic`), the DDX ring-head tracker decode
> (`sema_ddx_tracker_auth`) plus the `sema_gr_scan_top` raise to 12 GiB, the
> default-off MME pack carrier, and `timeout -k` in the mission tooling.
>
> **X/GL start remains the run-rate limiter.** The per-boot first-generation
> lottery is frequent: c756 reached authoring/pack-parts only, c757/c758 saw no
> chain (and c753 none): the follow-up A/B boots mostly did not survive X plus
> the draw-synth window. Remaining named gates: the stage type/context bits
> (SPH5/SPH10/SPH18), the `mac=0x22` call and stores, then the window/screen
> present.
>
> CUDA front unchanged (backgrounded while graphics holds the device; its
> 10-30 status stands): `41343c63` green (`victory_mail` `VADD bad=0` +
> `STATUS OK`; `vecadd_loop` 100 launches PASS); the fresh-boot battery's red
> class is D2H-stage with release-discipline fixes staged; the SESSION 143
> Vulkan fence regression is not re-measured.
>
> Live at check (read-only): host uptime 3 h 53 m (fresh boot 2026-11-15
> ~10:03); `vgsp` loaded (refcount 0) + mdev
> `c0ba3c27-7923-4131-a127-759315bd7e72` + QEMU cycle c758 (PID 41318, 12 GiB
> file-backed guest, kvmfr ivshmem, since 13:27); display-channel polls
> advancing (X alive); `gl_frames` 2/2 black (`px0=0`); `nvidia-smi` reports no
> GPU (the claim is held); pstore empty; no Xid/Oops; no reboot during the
> check. The open-iov.org wiki was refreshed alongside this snapshot (11 pages,
> revs 24155-24165; 68 pages audited, 0 problems).
>
> **Snapshot: 2026-11-14 ~10:55 (SESSION 157 continued; HEAD `339da842` ==
> `vgpu/master`; working tree clean; supersedes the 2026-11-13 ~11:10 entry
> below).**
> The graphics front crossed the **push-delivery wall** and moved to **MME
> macro completion**. The direct-GL client's submission is now fully decoded:
> no client push carries a method-grammar draw header: its nine NV906F GPFIFO
> entries tile one contiguous buffer, and the per-frame work is carried as
> rewritten data-block blobs plus small real state pushes (324/476/728 B, head
> `90110087 80000800`) that invoke **MME macros** (the QMD-carrier hypothesis
> was tested and refuted: the entry format has no QMD bit, the blob is not a
> QMD, no QMD magic exists in 256 MiB BAR1). Delivery then landed: a
> content-gated FB-shadow rescue (`e1eac368`) and the LOW-band rescue
> (`b7f09616`) recover the recycled client pushes, the 324-B draw-state push
> opens a `C597` section, is captured and marked for the verbatim 3D lane
> (the first direct-GL stream3d marks), and with the golden MME overlay
> satisfying the prelude gate it **reaches the engine** (`GR LAUNCH submitted`
> + OK, MME-PRELUDE pack 1701 IR words, MME-GOLDEN slot 0 accepted).
>
> **The wall is the MME multi-part program gate.** The beef lane's 2799-word
> packed program cannot complete inside its <=2048-word block together with
> the 156-400-word draw window, so the load-only carrier gate drops every
> beef window (`MME-LOAD-ONLY carrier h=0xbeef0100 ... window=156 ...
> dropped`) and `live_gen` never promotes (completion launches end
> GP_GET-frozen / `MISSING_MACRO_DATA`+poison). A multi-part keep-window
> mechanism is committed default-off (`b44694b5`) and enabled in the campaign
> parameters (`339da842`); the A/B is pending. Two hypotheses were closed on
> the way: **RT routing** is not the store cause (the client clear targets RT0
> while the window binds RT1; binding RT0 is verified 16x with correct
> target/geometry, yet 61/61 launches still `wrote=0`) and the **QMD carrier**
> theory is refuted; the `CODESRC` fault-park class is **prevented**
> (`17c7ed7c`: a suspect program page is relocated to the engine-mapped
> window-0 shadow, launch refused if mapping fails; one validated boot: 31
> relocations, 51 GR launches, 79 GP_GET advances, 0 `FAULT_PDE`, 0
> `WEDGE-REARM`, `backend_ok=35`, `fault=0`).
>
> **X start is now the throughput limiter.** The DDX/ScreenInit, USERD-latch,
> re-probe, kernel-mode-spin and flip-event walls stay fixed when X starts
> (validated >10-minute windows), but the first-generation start lottery is
> frequent: eng29-eng37 saw long dead-start stretches (X-DEAD, GLX-hung,
> ScreenInit-failed; 40+ dead starts in c374-c380, roughly 1/9 green), with
> one first-start green boot (c382) validating RT0 bind. `gl_frames` remains
> black (px0=0 x3 in c346, ~12-15 s/frame), `wrote=0`, and the off-screen
> mission stays held.
>
> CUDA front unchanged (backgrounded while graphics holds the device; its
> 10-30 status stands): `41343c63` green (`victory_mail` `VADD bad=0` +
> `STATUS OK`; `vecadd_loop` 100 launches PASS); the fresh-boot battery's
> red class is D2H-stage with release-discipline fixes staged; the SESSION
> 143 Vulkan fence regression is not re-measured.
>
> Live at check (read-only): host uptime 1 d 15 h (fresh boot 2026-11-12
> ~19:16); `vgsp` loaded (refcount 1) + mdev
> `00dfe88e-0697-4aae-91fd-ddccfe584038` + QEMU cycle c402 (PID 241478,
> 12 GiB file-backed guest, kvmfr ivshmem, launched 10:50; X start 10:51);
> campaign knobs `partial_keep=N rt0=1 synth=Y grace=500`; `nvidia-smi`
> reports no GPU (the claim is held); pstore empty; no Xid/Oops; no reboot
> during the check. The open-iov.org wiki was refreshed alongside this
> snapshot (11 pages, revs 24144-24154; 68 pages audited, 0 problems).
>
> **Snapshot: 2026-11-13 ~11:10 (SESSION 157 continued; HEAD `436cbf9d` ==
> `vgpu/master`; working tree carries one in-flight kernel file
> (`M kernel/gsp_sema_service.c`, eng20 experiment); supersedes the
> 2026-11-12 ~19:05 entry below).**
> The graphics front advanced on both sides of the same wall. The **X/DDX
> stability class is largely closed**: the idle-DMA/ScreenInit wall, the USERD
> latch lifetime (`13a0c5d6`), the same-pass re-probe thrash (`acb51d53`), the
> post-ScreenInit Xorg kernel-mode spin (a display-engine GET-past-PUT on a
> driver ring wrap, `6ebc7cd4`), the flip-event timeout (`770d6b4a`) and the
> garbage-USERD admission (`b9213c57`) were fixed, and adoption grace plus
> parking the proven PA (`29690635`) held X green for **>10 minutes** (c195;
> c198 >2 minutes). What remains is a per-boot **first-generation lottery**:
> only an X started immediately after boot passes the DDX DMA init (3/7
> windows in the eng runoff), and later DMA instances can still fail. The
> **GR forward lane was fixed** (`78225d9c`, the lost per-boot ladder step):
> captured GL sections now execute on the engine (`GR LAUNCH submitted` /
> `GUEST GR LAUNCH OK`) and the data-window fix (`579e29b6`) populated it
> (`n_data` 0 -> 1024). The **engine-zero-write campaign then relocated the
> store wall**: the replayed 221-word window contains no draw, the front end
> was parking on a pre-poisoned CWD only as a consequence, and the CWD-clear /
> CB-parser fixes (`ac741b2a`, `6668e2d0`) landed as hygiene rather than as
> the cause: the store wall is **upstream in the direct-GL client's push
> delivery**.
>
> **The push-delivery wall is now precisely measured.** The dense-lookalike
> gate (`7d27df77`) refuses the repeating-pointer page; the live-PA bound was
> raised from a compile-time 10 GiB to the registered guest-RAM top (14 GiB,
> `436cbf9d`), so the direct-GL client's 13+ GiB page directory walks and its
> push bodies decode as **real GR method streams** (`src=4 plausible=1`; e.g.
> `SET_SUBDEVICE_MASK` + `LAUNCH_DMA`): reads that were impossible before.
> The exact remaining gap is registration: the GL setup push (59,556 bytes at
> VA `0x4001004`) and the draw pushes (`0x4250000`/`0x4250110`) still resolve
> to zero/implausible PAs, and a walk probe during `gl_frames` shows **no
> registered VAS maps them**: the payloads live in the client's user/UVM VAS,
> which the service never registers. Consequently `0 section captured` /
> `0 CB-DIAG` for `0xbeef0100` on every eng19/eng20 cycle (the X channel
> `0x1000013` still captures and launches), `gl_frames` remains 5/5 black
> (`px0=00000000`), and the off-screen mission stays held. Next: register or
> verify the client user/UVM VAS at the ring latch (`COPY_SERVER_PDES` /
> `vas_shared`, now that the bound admits 13+ GiB page directories) or pin the
> payload set from the guest pagemap, then setup push -> C597 stream ->
> `section captured` -> draws -> wrote/px0 -> mission.
>
> CUDA front unchanged (backgrounded while graphics holds the device; its
> 10-30 status stands): `41343c63` green (`victory_mail` `VADD bad=0` +
> `STATUS OK`; `vecadd_loop` 100 launches PASS); the fresh-boot battery's
> red class is D2H-stage with release-discipline fixes staged; the SESSION
> 143 Vulkan fence regression is not re-measured.
>
> Live at check (read-only): host uptime ~16 h (fresh boot 2026-11-12
> ~19:16); `vgsp` loaded (refcount 0) + mdev
> `63ba069e-85ae-49c2-894d-f2cb0a3e5edf` + QEMU cycle c307 (PID 126822,
> 12 GiB file-backed guest, kvmfr ivshmem, since 11:08); `0000:01:00.0` on
> `open-iov-gsp-phys`; `gl_frames` at ~12 s/frame black; ring `0xbeef0100`
> mapped by VAS `0xbeef0300` (pdb >13 GiB) with releases decoding, while
> `0xbeef0101` still misses; `nvidia-smi` reports no GPU (the claim is held);
> pstore empty; no Xid/Oops; no reboot during the check. The open-iov.org wiki
> was refreshed alongside this snapshot (11 pages).
>
> **Snapshot: 2026-11-12 ~19:05 (SESSION 156 continued; HEAD `800c108f`, one
> unpushed commit on `master`; working tree clean; supersedes the 2026-11-11
> ~10:45 entry below).**
> The graphics front consolidated and the **X/GLX path is fully green** on the
> stock guest driver: `glxinfo -B` returns 0 with OpenGL 4.6.0 direct
> rendering, `glxgears` renders ~520 FPS on the emulated GPU's NVIDIA
> renderer, and the Xorg channel-idle WAIT count is zero (`91aa8d91`). The
> **first non-black GPU-rendered output** remains proven and now has two
> captures: the 45.4 s 640x480 h264 video (2026-11-11) and a 500/500
> non-black-frame 50 s capture (2026-11-12, c71; frames:
> pbuffer -> guest sysmem -> kvmfr ivshmem -> host reader). Both are
> **off-screen pbuffer** captures, not window/screen captures.
>
> **The top wall is delivery of the direct-GL client's own command stream.**
> The ring/VAS anchor and USERD machinery were substantially hardened
> (verified page-directory discovery, per-rank content scans, eager push pins
> at the ring latch, client-allocated USERD resolution via
> `hUserdMemory`/`userdOffset`, foreign-USERD skip, aperture-aware wire
> fallback, wrapped-PUT acceptance), and the direct-GL GR ring resolves with
> advancing releases. But the client's **59,556-byte setup push (GPU VA
> `0x4024004`)** is still not resolvable/readable host-side while the client's
> page-directory incarnation churns (the pages sit in the emulated FB
> aperture beyond the visible window; the CE ring sibling `0xbeef0101`
> resolves only intermittently), so no GL draw section opens, no `GR LAUNCH`
> is submitted for the direct client, and GZDoom spins in its GL pipeline
> after `V_Init` with a black window.
>
> **Guest-init and sizing regressions root-caused and fixed.** The
> c81-c85 "adapter init fails" class (`0x24:0x72:1512`, then
> `0x62:0x40:2520` on retries) was a kernel-cmdline `NVreg_RegistryDwords`
> override that replaced the `modprobe.d` value and dropped the all-sysmem
> `RMInstLoc` configuration; without it the driver's BAR2 verify ran against
> mismatched emulated BAR shadows and failed. With `nvidia-instloc.conf` as
> the single source (instloc + scrub disabled), cold boots give
> `nvidia-smi -L` green and X + GLX green again. The emulated FB info replies
> are in **kilobytes** (`8c7bf295`) and the GART defaults to **256 MiB**
> (`d1dc85a2`); together they removed the 4 GiB guest-allocation/OOM class.
> The shared nvClip `modeNum` must be even for the GL client's userspace
> state init (odd = guest userspace state, cleared by one X restart; not a
> host bug). The offscreen SDL GLX-pbuffer harness (`gz_pbuf.c`) reaches
> context creation and `SwapWindow`, but the pipeline work it submits is not
> completed; an offscreen llvmpipe capture is an explicitly excluded
> fallback, not the goal.
>
> Walls ranked: (1) direct-GL command-stream delivery (setup push + CE ring);
> (2) window/screen present (the DDX shared-surface `gpuRefCount`/
> `lastKickoffRefCount` poll still must be satisfied through a verified
> surface VA; glxgears' window is black); (3) X screen-init stability (the
> DDX idle-DMA ScreenInit lottery); (4) non-black window frames and sustained
> rate.
>
> CUDA front unchanged (backgrounded while graphics holds the device; its
> 10-30 status stands): `41343c63` green (`victory_mail` `VADD bad=0` +
> `STATUS OK`; `vecadd_loop` 100 launches PASS); the fresh-boot battery's
> red class is D2H-stage with release-discipline fixes staged; the SESSION
> 143 Vulkan fence regression is not re-measured.
>
> Live at check (read-only): two clean reboots today (09:32, which moved the
> host kernel to 6.8.0-149, and 17:04); `vgsp` loaded (refcount 0) + mdev
> `347752a4-85e5-4894-b24a-73ae4389c0ec` + QEMU cycle gzA1 live (PID 12256,
> launched 18:50); `0000:01:00.0` bound to `open-iov-gsp-phys`; dmesg shows
> the ring-latch push pins for the RC-watchdog channel and no `GR LAUNCH`
> yet this cycle; pstore empty; no Xid/Oops. The open-iov.org wiki was
> refreshed alongside this snapshot (11 pages, revs 24125-24132; 68 pages
> audited, 0 problems).
>
> **Snapshot: 2026-11-11 ~10:45 (SESSION 156 continued; HEAD `4acac093` ==
> `vgpu/master`; working tree carries in-flight kernel work; supersedes the
> 2026-11-10 ~16:45 entry below).**
> The **first non-black GPU-rendered GL output and the first captured video**
> landed on the emulated vGPU. r1764 (`131d44e0`) proved the pbuffer path: the
> probe returns `PROBE rc=0 err=0x0 pixel=ff0000ff` and the off-screen frame
> producer published 40/40 animated 640x480 frames rendered on the physical
> GPU (pbuffer -> sysmem -> kvmfr ivshmem -> host `frame_reader.py`). r1769
> validated the V6 ring-ledger scrub release (`f6184ac3`): X green 4/4 cycles,
> zero panics/wedges, `gl_frames 500/500` non-black, 454 PPMs, and a 640x480
> h264 10 fps 45.4 s video
> (`backups/evidence-20261002-victory/r1769/vgpu-gl-animation.mp4`). The
> scrubber release value is the guest's `lastSubmittedWorkId`; the ring ledger
> counts GPFIFO pushes and advances fin forward-only (never all-ones), so the
> fin=12 underflow class is closed.
>
> Commit `4acac093` (V9/V10) resolves the **direct-GL GR ring `0xbeef0100`**
> (beef-family always-probe, per-channel promote backoff, rank-collision
> fallback, parked-candidate eviction). Receipts: `RING-VAS` mapped, RAM scan
> `va=0x4020000 -> pa=0x1ee8000`, 132 `sema-push`, 101 `sema-sw` releases
> advancing `0x1 -> 0x27` (39 frames); glxgears 504-516 FPS with no
> regression; a ~120 s GZDoom run had zero DDX channel-idle timeouts. GZDoom
> now **passes the VBO wall whenever the shared nvClip `modeNum` is even**:
> on a fresh X it logs window -> `GL_VERSION 4.6.0` -> 640x480 -> `I_Init` ->
> `V_Init: allocate screen` with 0 SIGSEGV, and its direct-GL channels
> register with the GR lane live. The SIGSEGV at `0x20` was root-caused
> (coredump + LD_PRELOAD shim + host gdb) to `FFlatVertexBuffer::Copy` ->
> `memcpy(NULL, ..., 640)` because `glMapBufferRange`/`glBufferData` return
> NULL + `0x505` when the client's `__glNVStateInit` fails the modeswitch
> test with an odd `modeNum` (live read: wedged X = 3, fresh X = 2). The +1
> is the guest kernel's nvKms deferred close (the host completes
> UPDATE -> FINISHED but no control arrives at the +1) - guest-side, not
> module-induced.
>
> **New top wall:** the direct-GL **CE ring `0xbeef0101` (gpfifo=0x4100000)
> never resolves** - `VAS-PROMOTE cand pdb=0x108eb3000 walk rc=-2` plus
> `NOT mapped by any registered VAS` every ~7 s - so GZDoom's CE work never
> executes and the guest wedges ~90 s after `V_Init`. Next: walk all parked
> candidates regardless of owner VAS and/or keep >=2 fresh same-VAS parks.
> **Window/screen pixels remain unproven:** glxgears' window is still black
> (the GLX probe/frames path is a per-window lottery), and X window creation
> wedges on 3/6 boots in an unkillable Xorg spin (`_nv052600rm+0x7b`); one
> cycle also saw 2x "Wait for channel idle timed out".
>
> Walls ranked: (1) direct-GL CE ring `0xbeef0101` resolution (blocks the
> GZDoom game loop); (2) window/screen pixels and the GLX per-window lottery;
> (3) X startup/stability and the VASpace/ScreenInit allocation lottery
> (`_nv052600rm+0x7b`, `0x51`, vmalloc); (4) the DDX 4 GB sysmem
> allocation/OOM (12 GB guest); (5) sustained non-black window frames.
>
> CUDA front unchanged (backgrounded while graphics holds the device; its
> 10-30 status stands): `41343c63` green (`victory_mail` `VADD bad=0` +
> `STATUS OK`; `vecadd_loop` 100 launches PASS); the fresh-boot battery's
> red class is D2H-stage with release-discipline fixes staged; the SESSION
> 143 Vulkan fence regression is not re-measured.
>
> Live at check (read-only): HEAD `4acac093` == `vgpu/master`; working tree
> `M kernel/gsp_sema_service.c` (in-flight campaign work); evidence under
> `backups/evidence-20261002-victory/r1769/`, `r1774/`, `r1775/`; pstore
> empty; no reboot during the check.
>
> **Snapshot: 2026-11-10 ~16:45 (SESSION 156 continued; HEAD `df6e71bb`,
> tree has in-flight kernel/tool work; supersedes the 06:10 entry below).**
> The **first real GPU readback** landed: a guest
> `glClear(red)+glFinish+glReadPixels` pbuffer probe returned
> `rc=0 err=0x0 pixel=ff0000ff` (r1734), with the host logging
> `section captured` plus `GR LAUNCH submitted` on the DDX channel
> `0x1000014`. That proves the emulated path can render and read back through
> the unmodified guest driver. The RM write-lock holder was identified as
> Xorg in the DDX vidheap scrub wait (NVOS32 `ALLOC_SIZE` 0xa0000, spinning
> on `vmap+0x6c004`); `df6e71bb` authors the all-ones release pair for a
> scanner-registered scrub buffer with no USERD GP_PUT, which released the
> lock and made the readback work.
>
> Still open: the direct-GL client channel `0xbfef0002` opens a C597 section
> but emits only 32/64-byte setup/notify kicks (`ops_runs=0`, `section
> captured`/`GR LAUNCH` 0) - the GL draws never reach the host. A synchronous
> window draw wedges X (`xwd -root` writes 0 bytes) while the pbuffer probe
> works, so screen capture must use the ivshmem frame path. X startup remains
> a lottery (`Failed to initialize DMA` / push-buffer `0x51` / occasional
> vmalloc 96 GB) and X can die after forward activity. No non-black screen
> pixels yet. Milestone position: between M-GL1 and M-GL2; the readback pixel
> is execution proof, not a screen frame.
>
> Walls ranked: (1) direct-GL draw submission/capture on `0xbfef0002`;
> (2) window/screen present and X stability; (3) X startup/RM degradation
> (`0x51`); (4) the DDX 4 GB sysmem allocation/OOM (12 GB guest); (5)
> non-black screen frames and sustained rate.
>
> CUDA front unchanged (backgrounded while graphics holds the device; its
> 10-30 status stands): `41343c63` green (`victory_mail` `VADD bad=0` +
> `STATUS OK`; `vecadd_loop` 100 launches PASS); the fresh-boot battery's
> red class is D2H-stage with release-discipline fixes staged; the SESSION
> 143 Vulkan fence regression is not re-measured.
>
> Live at check (read-only): host up ~42 h (fresh boot 2026-11-08 22:29);
> `vgsp` loaded + live cycle (QEMU 128357, mdev
> `c949938a-0391-4aa0-8d49-1679878fe5cd`); `tree` has the campaign's in-flight
> kernel/tool work (HEAD `df6e71bb`); pstore empty; no reboot during the
> check.
>
> **Snapshot: 2026-11-10 ~06:10 (SESSION 156 continued; HEAD `bb802909`,
> tree has in-flight kernel work from the campaign; supersedes the 05:30
> entry below).**
> The X and GR reliability work landed. `ebf3130f` fixes the X DMA-init path
> (the pristine-FB USERD scan now runs when the ring is present but unusable,
> the foreign-FB claim is offset-correct, the parked VAS candidate is
> content-validated at the pump turn, and the owner-VAS fallback covers
> `hVASpace==0`) and flips the GR pair-close/pair-safe replay fixes to default
> ON. Result: **X direct rendering green on attempt 1 in three consecutive
> cycles (r1687/1688/1689)**, `backend_timeout=0` (was 6), `backend_ok=5-7`,
> and draws retire in 3-2400 ms. `bb802909` (WIP beef-ring promote +
> draw-channel CB scan) is committed; the campaign has uncommitted kernel work
> in flight.
>
> The remaining wall is still the **replayed draw writes 0 pages** (render
> target unchanged; `bounce copy-out` reports 0 changed). It is now precise:
> (1) the beef GR ring resolution race - `0xbeef0100` registers with `vas=0`
> before its CE siblings publish `0xbeef0300`; the VAS is then registered
> UNVERIFIED by the 1 ms age-out, so the ring at `0x4020000` stays
> `ring_pa=0` and the fixed-CB scan (gated to the `0xbeef0000` family) never
> runs. The fix is to gate the candidate promote on *verified* rather than
> *known* and retry every pump turn. (2) Even when the scan runs (`r1687`), it
> decodes 1492 `0x3800` offsets plus 1497 `0x39c8` data runs (1092 words) but
> the image's `0x80` MVP block is zero; identified parser bugs (subchannel
> bits 15:13, `0x238c` ONE_INC inline data, selector B/C swap) are not yet
> applied, and the MVP may live at an offset >= `0x1000` or a selector B/C
> binding. (3) The render-target bind (`svc_surf_prelude_capture`,
> last-trusted-bind-wins) must be confirmed to match the page the copy-out
> compares.
>
> The 2D path is green end-to-end, the guest's real GL draws forward and
> execute on the physical GPU, and X is reliable; no rendered pixel through
> the emulated vGPU yet. Milestone position: between M-GL1 and M-GL2.
> Estimate (subjective): first non-black frame hours-to-days if the beef-ring
> and CB decode behave like their predecessors; the two-VM GPU-accelerated
> video after that.
>
> CUDA front unchanged (backgrounded while graphics holds the device; its
> 10-30 status stands): `41343c63` green (`victory_mail` `VADD bad=0` +
> `STATUS OK`; `vecadd_loop` 100 launches PASS); the fresh-boot battery's
> red class is D2H-stage with release-discipline fixes staged; the SESSION
> 143 Vulkan fence regression is not re-measured.
>
> Live at check (read-only): r1691 VM up (QEMU 80456, mdev
> `eba5a4f0-ef85-4ea5-9fb4-4ef1a6b04a3b`), X green on attempt 1, glxgears
> 300x300 black, `work_gr backend_ok=5 timeout=0`, `bounce copy-out 0
> changed`, beef ring unresolved; `vgsp` loaded (HEAD `bb802909` plus the
> campaign's in-flight kernel work), `guest_ram active=1`; pstore empty; no
> reboot during the check.
>
> **Snapshot: 2026-11-10 ~05:30 (SESSION 156 continued; HEAD `cb8e822b`,
> tree clean, `vgpu/master` in sync; supersedes the 19:15 entry below).**
> The execution chain came alive overnight. The guest's **real GL draws now
> forward and execute on the physical GPU** (`work_gr backend_ok=9` on r1683,
> `backend_ok=5` on r1685), the 2D path is green end-to-end (accelerated X
> fills read back correctly via `xwd`), and the earlier glxgears poll hang is
> gone: the GSP event-IRQ fix (`a478f0b4`) now sets the RISC-V SWGEN0
> IRQSTAT/IRQMASK/IRQDEST and latches the CPU-tree leaf so the guest services
> the event. The working recipe is a 12 GB file-backed guest
> (`-object memory-backend-file ... /dev/shm/vgpu-guest-ram`), the
> `gsp-phys-guest-ram` debugfs translation, the RM-call ladder stages 5/3/4,
> the full r1624 module-argument set, and `sema_vas_cand_ms=1` (which made X
> green on attempt 1 in r1685). The beef GR channel `0xbeef0100` now captures
> real GL draw sections (`len=4808`, `win=1201 words`, `prog=0x4390900`).
>
> The new frontier is the **constant buffer**: the draw executes but the
> engine writes 0 pages, and `bounce copy-out` reports 0 changed. The GL
> draw's constant-buffer source is forced to the seed page because
> `sema-gl: cb-copy src=0x0cd70000 ... first8=00000000 ... src=synthetic-id`
> reads all zeros; a guest-RAM scan found no MVP matrix, and the
> `0x3f800000` hits in vidmem are shader microcode immediates, not matrices.
> With a zero MVP every vertex collapses to the origin, so there are no
> fragments regardless of viewport/render-target. The next step is to decode
> the CB-bind method on the beef channel, resolve that VA through the channel
> VAS, and copy the real page into the seed page. Secondary walls: the MME
> front-end busy/deferred class, the GR stale-wedge recovery, the X DDX
> push-buffer get-word/notifier recycle (X can still die after a few forward
> frames into the RM-degraded state), and the DDX's 4 GB sysmem allocation
> that forces the 12 GB guest.
>
> Honest state: still no rendered pixel through the emulated vGPU and no
> video. The execution chain (submit -> forward -> physical GR -> stores) is
> now live for the guest's own GL work; the first pixel is gated on the MVP
> constant-buffer content and the present/copy-out. Milestone position:
> between M-GL1 and M-GL2. Estimate (subjective): a first non-black frame
> hours-to-days if the constant-buffer decode behaves like its predecessors;
> the two-VM GPU-accelerated video after that.
>
> CUDA front unchanged (backgrounded while graphics holds the device; its
> 10-30 status stands): `41343c63` green (`victory_mail` `VADD bad=0` +
> `STATUS OK`; `vecadd_loop` 100 launches PASS); the fresh-boot battery's
> red class is D2H-stage with release-discipline fixes staged; the SESSION
> 143 Vulkan fence regression is not re-measured.
>
> Live at check (read-only): r1685 VM up (QEMU 72960, mdev
> `0dcda61f-a8ef-4111-8993-35942d2d5392`), X green, glxgears 300x300
> rendering black, `work_gr backend_ok=5`; `vgsp` loaded (HEAD `cb8e822b`
> plus the runtime parameters above), `guest_ram active=1`, ladder stage 4;
> pstore empty; no reboot during the check.
>
> **Snapshot: 2026-11-09 ~19:15 (SESSION 156 continued; HEAD `21e0d611`,
> tree clean; supersedes the 19:05 entry below).**
> The forced-GLX path moved the renderer wall: with
> `SDL_VIDEO_X11_FORCE_EGL=0` + OpenGL, GZDoom and glxgears now use
> `libnvidia-glcore` (the EGL/Mesa fallback is gone). The minimal windowed
> reproducer (`glxgears`) then hangs in the glcore kick wait: the client polls
> the per-slot `/dev/nvidia-modeset` fd (`poll(POLLIN, 1 s)`); the host's
> sweep completes the beef notifier memory (`kick-slot completed
> h=0xbeef0101 ...`, `client-slot cleared h=0xbeef0100`), but the guest kernel
> never signals the event the poll waits on. The remaining edge is
> kernel-visible completion: complete the exact notifier page the guest
> kernel watches and signal the guest event (the kick-notify executor), not
> just write the memory. GZDoom's window creation fails/hangs at the same step
> and can still allocate the DDX's 4 GB sysmem block, which occasionally OOMs
> the 12 GB guest.
>
> Current walls, ranked: (1) the kernel-visible GL present/kick completion
> above; (2) the X DDX push-buffer get-word/notifier recycle (a diagnostic
> get-word write released the DDX and let GZDoom reach `MAP01` on llvmpipe
> earlier, but the kernel lever is not implemented); (3) the DDX's 4 GB
> sysmem allocation (12 GB guest workaround; suspected emulation gap); (4)
> the direct-GL draws still report `forwarded=0` - decoded and host-completed,
> not dispatched to the physical GR engine. No rendered frame through the
> emulated vGPU yet; the earlier `MAP01` was a llvmpipe datapoint, not the
> target. Milestone position: between M-GL1 and M-GL2.
>
> CUDA front unchanged (backgrounded while graphics holds the device; its
> 10-30 status stands): `41343c63` green (`victory_mail` `VADD bad=0` +
> `STATUS OK`; `vecadd_loop` 100 launches PASS); the fresh-boot battery's
> red class is D2H-stage with release-discipline fixes staged; the SESSION
> 143 Vulkan fence regression is not re-measured.
>
> Live at check (read-only): host up 20 h (fresh boot 2026-11-08 22:29);
> `vgsp` loaded (refcount 0) + mdev
> `d22c826b-871d-4540-9fc6-63cf3e87f823` + QEMU r1679 live (12 GB guest,
> glxgears spinning); `nvidia-smi` reports no supported GPU (the vgsp claim
> is held); pstore empty; no reboot during the check.
>
> **Snapshot: 2026-11-09 ~19:05 (SESSION 156 continued; HEAD `e342bd0f`,
> tree clean, `vgpu/master` in sync; supersedes the 12:45 entry below).**
> Since the 12:45 entry the campaign closed the X-side execution machinery
> and moved the pixel gate to concrete blockers. The X server's deaths were
> separated from driver bugs: the DDX waits are fixed by `408d67d3`
> (class-aware display arm - the 0xc57e window class has no NOTIFY bit, so a
> bound notifier is the arm; bfef `0x8000 -> 0` NvNotification completion;
> the decoded GL release is applied via `sema_gl_hold_apply`, default off;
> the 0x8000 sweep is extended to the X DDX's own RM channels), on top of the
> PMA-scrub deadlock fixes (`3701f985`, `ad93b227`) and the channel-VAS push
> read (`c3887218`). The residual death is an OOM: the X DDX allocates 4 GB
> of system pages at startup (kprobe and gdbstub: `nv_alloc_pages` count
> 1048576 from Xorg), which an 8 GB guest cannot absorb once GZDoom adds its
> own footprint; the current run uses a 12 GB guest.
>
> With the DDX unblocked, GZDoom reached `MAP01` for the first time, but on
> **Mesa llvmpipe**: the NVIDIA Vulkan ICD fails `vkCreateDevice` and the
> default OpenGL/EGL path falls back to Mesa (`libEGL ... failed to create
> dri2 screen`). The emulated-vGPU render path is therefore not the one that
> rendered; the campaign is forcing GLX (`SDL_VIDEO_X11_FORCE_EGL=0`) on the
> 12 GB run and has fully decoded the DDX push-buffer wait: the 2D reserve
> exits only when the GPU-written engine get word advances (`get <= put`) and
> the kick requires the notifier to be recycled to `0xffff` after completion.
> A diagnostic host write of the get word released the loop and let GZDoom
> reach `MAP01`; the kernel levers (publish/advance the get word; recycle the
> notifier) are the next implementation.
>
> Honest state: still no rendered frame through the emulated vGPU and no
> video; GZDoom's `MAP01` is a llvmpipe datapoint, not the target. Milestone
> position: between M-GL1 and M-GL2. Current walls, ranked: (1) renderer
> selection - the NVIDIA Vulkan ICD must create a device or the forced-GLX
> path must reach glcore; (2) the DDX push-buffer get-word/notifier
> completion; (3) the 4 GB X DDX sysmem allocation (suspected emulation gap)
> that forces the 12 GB guest; (4) the direct-GL draws still report
> `forwarded=0` - decoded and host-completed, not dispatched to the physical
> GR engine. Estimate (subjective): a first NVIDIA-path frame hours-to-days
> if these behave like their predecessors; the two-VM GPU-accelerated video
> after that.
>
> CUDA front unchanged (backgrounded while graphics holds the device; its
> 10-30 status stands): `41343c63` green (`victory_mail` `VADD bad=0` +
> `STATUS OK`; `vecadd_loop` 100 launches PASS); the fresh-boot battery's
> red class is D2H-stage with release-discipline fixes staged; the SESSION
> 143 Vulkan fence regression is not re-measured.
>
> Live at check (read-only): host up 20 h (fresh boot 2026-11-08 22:29);
> `vgsp` loaded (refcount 0) + mdev
> `d3a9e554-f948-45df-b81b-b5e987b0bee8` + QEMU r1678 live (12 GB guest);
> `nvidia-smi` reports no supported GPU (the vgsp claim is held); pstore
> empty; no reboot during the check.
>
> **Snapshot: 2026-11-09 ~12:45 (SESSION 156; HEAD `4acc81e8`, tree clean,
> `vgpu/master` in sync; supersedes the 2026-11-06 ~19:00 entry below).**
> The graphics front moved from the DS SPH validation gate to a working
> display/GL stack with one named X-side completion wall. Since 11-06 the
> 38-commit arc ending at `4acc81e8` landed: the host-side EVO display engine
> (`035d033c`: core/window/imm channels 0xc57d/0xc57e/0xc57b, NV-DMA push
> parser, SET_NOTIFIER/UPDATE-FINISHED, raster line) makes the guest display
> chain real only with `disp_caps_seed=1` (the caps window reads all-zero
> otherwise -> "Unsupported base display class"); the display instance table
> is resolved in the guest BAR2 aperture as Linux enumerates it (BAR3) and
> notifier writes are routed by target (FB shadow vs guest PA);
> `SET_NOTIFIER_DMA` is `valid=1` and `UPDATE -> FINISHED` is 12/12; lost
> completion events are force-retried. With that, nvidia-modeset/NvKms
> register (`/dev/dri/card0` + `renderD128` + `fb0`, `nvidia-smi -L` green),
> X settles, `glxinfo` reports OpenGL 4.6.0 NVIDIA 570.144 with direct
> rendering, and GZDoom obtains a real GL context. The approved reboot
> (2026-11-08 22:29) cleared the stale host GSP-RM state that had wedged
> every boot in `NV_ESC_RM_VID_HEAP_CONTROL`; post-reboot runs reproduce
> none of it.
>
> The windowed path then exposed and closed three completion walls:
> (a) the UVM channel-pool tracker - a channel rank N owns pool slot N (the
> earlier rank+1 model pre-satisfied the next rank and lost the write), the
> release is fanned through every published VAS translation (the pool page
> moves between RM-memdesc and VAS-walk pages; `80cbbd04`, `a3060a54`) and
> the init slot escalates 1..4 (`f10714c9`), so six UVM channels now pass
> their init waits; (b) the direct-GL GR release - the deferral is scoped to
> the push's own candidate (a global cross-pass arm let stale candidates
> defer every later release; `1ad9216a`) and `sema-sw` writes now land for
> `beef0100`; (c) the direct-GL CE channels `beef0101/0102` - a VRAM-shape
> USERD scan for the beef CE family (`f2476897`) finds their rings and their
> submissions retire; the X DDX kick channel `bfef0002` decodes its ring head
> without a USERD and authors the class-2d notification (`4acc81e8`).
> Fullscreen GZDoom's mode set still wedges X; the campaign path is a
> settled X + windowed GZDoom.
>
> Honest state: GATE1 still not met - no rendered GZDoom frame and no
> emulated-vGPU video. Current wall (r1664): Xorg spins ~30-41% CPU in
> `_nv018351rm` while GZDoom blocks on the X GLX reply
> (`_xcb_wait_for_reply`) then returns to its glcore spin. The remaining
> objects are the X RM ioctl behind `_nv018351rm`, the X GLX
> context-creation completion (direct-GL channel completion vs a display
> flip notifier), and the GZDoom kick-slot word (not the RM notifier page).
> Milestone position: between M-GL1 and M-GL2 (the client and display stacks
> execute; pixels are the gate). Estimate (subjective): a first windowed
> GZDoom frame hours-to-days if the wall behaves like its predecessors; the
> two-VM GPU-accelerated video follows after a real frame, with 60 fps/no
> forcing weeks after that.
>
> CUDA front unchanged (backgrounded while graphics holds the device; its
> 10-30 status stands): `41343c63` green (`victory_mail` `VADD bad=0` +
> `STATUS OK`; `vecadd_loop` 100 launches PASS); the fresh-boot battery's
> red class is D2H-stage with release-discipline fixes staged; the SESSION
> 143 Vulkan fence regression is not re-measured. Watch next: the
> `_nv018351rm` ioctl identification, the X GLX completion object, and the
> client kick-slot word - then a rendered windowed GZDoom before any
> capture.
>
> Live at check (read-only): host up 14 h (fresh boot 2026-11-08 22:29);
> `vgsp` loaded (refcount 0) + mdev
> `dc0cfb79-fd4e-490a-8f08-e5228caeaed0` + QEMU r1664 live; `nvidia-smi`
> reports no supported GPU (the vgsp claim is held); pstore empty; no
> reboot during the check.
>
> **Snapshot: 2026-11-06 ~19:00 (SESSION 155 continued; r1562 committed
> post-reboot; HEAD `2f5b838c`, 1 unpushed; supersedes the ~12:55 entry
> below).** The DS SPH validation wall narrowed to a single bit this
> afternoon: r1562 (per-stage synth SPH disable mask, `2f5b838c`) reached
> `ds 80000000->81040000` = **SPH18 only** (GS check2, the geometry-stage
> attribute map) with the client's own stage VAs
> (0x01990900/0x01990300/0x01990200/0x01990000 across j0/j1/j2/j5). Two
> fixes got there: the pair-safe synth bind (`fe03bfe8`) emits the class's
> own END ahead of a carried-open BEGIN/END pair and orders TYPE/
> REGISTER_COUNT before the SPH address pair - the r1558 EC 0x0d
> ILLEGAL_METHOD_IN_BEGIN_END class is gone (r1560: 13 beef launches,
> 3 DS-FAST, 0 Class Error); and the client's own stage-disable records
> (`0x2000<-0`, `0x2080<-0x20`, `0x20c0<-0x30`, `0x2100<-0x40`) cleared
> the VSB 5/7 tess-mode pair (r1561), proving the DS validates every
> stage - even a disabled one. The DS bitmap is decoded: `SPH<n>`,
> n = stage*4 + check over VSA/VSB/TCS/TES/GS/PS, with four checks
> (type/version, mpipe/stage binding, attribute map, stream-out).
>
> The r1562 run then poisoned (`badf1201` priv-error, TSG preempt +
> resched) and entered the known GR timeout/wedge cascade (MME-REGS /
> FETCH-WIT / MME-FAST spin, 18:47:21); the VM was closed and the host was
> rebooted cleanly (logind `systemd-reboot` 18:47:20-24; pstore empty, no
> crash). The reboot is not recorded in the acting handoff (last write
> 17:59) - reason inferable from dmesg; no post-reboot plan written
> there. Post-reboot: fresh boot 18:47:56; apt nvidia 570.211.01 green
> (RTX 2080 Super Max-Q); `vgsp` was down at the check moment; the acting
> session resumed the stack at 18:56 (vfio prereqs) and r1563 is in
> preparation (18:57).
>
> Afternoon wave since the 12:55 entry: `5fad0adb` (slot-selective
> `sema_sph_bind_mask`), `c822fa34` (engine-visible MME selector + RT0
> third-dimension seeds), `3bb62602` (bounded setup-push hold; hold>0
> stalls the ring behind the unreadable 60216 B setup entry - 0 is the
> reproducible base), `fe03bfe8` (pair-safe + per-stage bind disable),
> `91a4b48e` (docs: real render walls), `2f5b838c` (r1562). Earlier in
> the wave (r1541-r1558): the PS-stage-only bind, the `0x2390`
> CB-selector poison fix, the EC 0xd2 colour-target third-dimension
> decode and the completed RT0 bind - the draw validates and stage5
> populates.
>
> Honest state: GATE1 still not met - r1561's two captures 60 s apart are
> identical and nonblack=0 (black 800x600 window and black root); the
> best copy-out is 1-2 engine-changed pages that do not land on the
> visible surface. Milestone position: between M-GL1 and M-GL2. Estimate
> (subjective): GS 18 is a single named wall (GS-specific attribute/
> stream state - glxgears emits no GEOMETRY SPH), first non-black frames
> hours-to-days if it behaves like its predecessors; 60 fps/no-forcing
> and a video on the emulated vGPU weeks after that; full CUDA breadth,
> multi-VM and Windows months.
>
> CUDA front unchanged (backgrounded while graphics holds the device; its
> 10-30 status stands): `41343c63` green (`victory_mail` `VADD bad=0` +
> `STATUS OK`; `vecadd_loop` 100 launches PASS); the fresh-boot battery's
> red class is D2H-stage with release-discipline fixes staged; the
> SESSION 143 Vulkan fence regression is not re-measured. Watch next:
> r1563's DS bitmap (does GS 18 clear?), then a non-poison DS transition
> with >2 changed pages before any pixel capture.
>
> **Snapshot: 2026-11-06 ~12:55 (SESSION 155 continued; r1538 live;
> HEAD `81bde9b7`; supersedes the ~01:00 entry below).** The graphics
> campaign moved from "the DRAW macro executes" to "**the first calls-kept
> draw windows execute with engine-authored stores, and the DS SPH
> validation is the last gate before pixels**". The fixed-CB upload is
> decoded end-to-end (MME-wrapper form, the assembler image delivered to
> the engine-visible seed page, real-CB receipts gating it). The
> class-error wall that had kept the first calls-kept window from
> executing was a BEGIN/END pair carried across the window boundary;
> `81bde9b7` (`sema_gl_pair_close_entry`) emits the driver's own END form
> (`0x1614` + event word) before the first window run when the tracker
> carries an open pair. r1529 (P0 config + close): 44 beef launches,
> **0 Class Error**, `mac=0x22` x16, and 1-2 engine-changed copy-out
> pages per launch - the slot-34 DRAW_IAB macro (IRAM entry 0x265, 75
> words) executes (r1526, before the fix: 11 launches, first calls-kept
> window poisoned at SET_FRONT_FACE `0x191c`, error 0x0d
> ILLEGAL_METHOD_IN_BEGIN_END).
>
> The close is not default yet: r1532 (close + SPH window 0x10004)
> misfired after 14 failed launches - the injected END itself faulted
> (`0x1614`, error 0x0d) because the tracker believed a pair was open
> that the front end had already lost - so it stays default-off until the
> pair model is committed only on retire. The SPH version window is not
> the DS gate: r1535 (P0 + close + `sema_sph_version_val=0x10004`) ran 49
> launches with 0 Class Error and `mac=0x22` x18, but the DS still
> escalated `80000000->84000420->86040624->86040666` and only 1-2 pages
> changed (seed bi=768, clear bi=772/773). The DS signature
> (`stage=00000000,01990900,01990200,00000000,00000000,01990000`,
> `region=0/0`) is SPH2|SPH5|SPH9|SPH10|SPH18 with M_PIPE_STAGE=VSB|TI;
> the three stage VAs are legal V4 headers, so the failing entries are
> channel-level (cache/other binds), not those headers. Ranked next:
> (1) skip binds whose page does not start with SPH version 4
> (`sema_sph_bind_filter`, receipt `SPH-BIND-FILTER`); (2) emit the
> program region as one 2-word INC run and fix the MME shadow read index
> to `(mthd >> 2) & 0xfff` before trusting the `scratch[0x78]` evidence;
> (3) make the pair model transactional (commit pair state only on
> retire, then re-enable pair-close by default); (4) sweep every bound
> SPH VA's first word and the per-stage bind list.
>
> Live at check (read-only): host up 5 h 13 m (fresh boot this morning);
> `vgsp` loaded (refcount 0) + mdev
> `c71c1617-b502-4ff0-9659-64df695aaa27` + QEMU 484365; r1538 (SPH
> bind/region experiment) is live and left running; its early receipts
> show `SPH-BIND emitted` and `SPH-REGION emitted` (bases
> 0x1500000/0x15c0000/0x1990000/0x1ab0000), mixed 1-2/0 changed-page
> copy-outs, and a 0-byte screen-capture fetch (no non-black frame yet);
> `pstore` empty; no reboot during the check (in-session cycles only);
> HEAD `81bde9b7` == `vgpu/master`, tree clean; `nvidia-smi` reports no
> GPU (the vgsp claim is held).
>
> CUDA front (backgrounded while the graphics campaign holds the device;
> its 10-30 status stands): the physical-engine path is green
> (`41343c63`; `victory_mail` `VADD bad=0` + `STATUS OK`; `vecadd_loop`
> 100 launches PASS); the fresh-boot battery's red class is D2H-stage
> (release-before-work, ledger-vs-writer divergence, memset
> readback/writeback race - all proven; release-discipline fixes staged,
> not yet validated); the SESSION 143 Vulkan fence/completion regression
> is still not re-measured, and the guest Vulkan pipeline renders
> end-to-end but black (the inline-to-memory upload arm is its named
> gap). Two guests with two mdevs coexist at boot level (guest-B CUDA
> awaits per-guest ownership). The Vulkan black-frame path and the GL
> pixel gate are separate; the GL draw is the one currently executing.
>
> Honest state: GATE1 is not met - the X screen is black/static and the
> best capture remains the earlier 2.08% non-black static twin frames
> (not pixels); the app's ~450 FPS is fence-level completion. The
> milestone position is between M-GL1 and M-GL2 (the gate = a swap-hook
> capture with real motion). Estimate (subjective): first non-black
> frames hours-to-days if the DS gate behaves like its predecessors;
> 60 fps / no-forcing and a video on the emulated vGPU weeks after that;
> full CUDA breadth, multi-VM and Windows months. Watch next: r1538's DS
> result, the SPH bind-filter / region-form fixes, and a first non-black
> xwd on a fresh cycle.
>
> **Snapshot: 2026-11-04 ~12:45 (graphics-execution campaign, SESSION
> 153/154 continued, r1442-r1451; HEAD `bbda751e`, tree clean,
> `vgpu/master` in sync).** Since the 10-30 snapshot the active front is
> **graphics execution**: the emulated vGPU went from "the method stream
> retires but writes nothing" to "the direct GL client's DRAW macro
> executes to completion and the engine writes pages - rasterised pixels
> are the remaining wall". Engine-verified milestones since 10-30: the
> first beef launches retiring (`fdfb4673`) and the byte-exact
> present-blit proof (`eef52abe`); the first full window retire
> (`e3ecd6a3`) and the DRAW-class window retire with stubbed macros
> (`8528df77`); full MME macro-program capture with the offline proof that
> the packed image equals the live program (`66d95894`, `ffaa39f3`); the
> first engine store retirements (`output retirement 2/901 pages changed`,
> CONT-104) with `0x2390` root-caused to LOAD_CONSTANT_BUFFER and the
> constant-buffer-selector slot fix; the MME IRAM readback gate whose live
> debug-port reads match the packed image at macro entry, and slot-57
> macro execution to its last instruction with stores growing 9 -> 238 ->
> 305 of ~903 (CONT-107/CONT-109, `8df33f1f`, `0eb64118`); the first
> engine-changed render-target pages in the completion copy-out (r1385,
> CONT-111); SESSION 154's client-formation protocol (one X-client
> teardown + re-create makes formation reliable), the golden macro overlay
> (`94c432d9`) and the first slot-34 (DRAW_IAB) execution via the
> pipeline-stage bind lever (`b0171765`); and the 11-03/11-04
> release-sequencing wave (settle hold, strict release, front-end-busy
> deferral, window hold) plus the pipeline-binding emission fix
> (`79545530`) together with carrying the program-address pair - the two
> walls that blocked the called-macro path (`0x2090` binding rejection,
> the VA-0 constant fetch) are down: on the best boot both called macros
> reach their ends (slot 57 `mpc=930`, slot 2 `mpc=22`), 9 launches clean
> (7 consecutive), store retirements and engine-changed copy-out pages
> observed. Current graphics walls (ranked): (a) residual per-launch
> poison classes under the call/window-content lottery (`0x2390` LCB,
> `0x1614`, the `0x100 deaddead` cascade), with levers built or in flight -
> the latest (`bbda751e`) drops the attr-prelude SET_PIPELINE run the front
> end refuses cold; (b) the newly named **raster blocker** - draws retire
> without storing to the X framebuffer, so render-target/surface binding
> is the next gate; (c) the present/capture path once (b) lands. Honest
> state: GATE1 is not met - the X screen is static/black and the guest
> glxgears window reads 2.08% non-black static twin frames (not pixels);
> the app loop's ~450 FPS is fence-level completion, not rendering; the
> milestone position is between M-GL1 and M-GL2 (the gate = a swap-hook
> capture with real motion). **CUDA front (backgrounded while the
> graphics campaign holds the device; its 10-30 status stands):** the
> physical-engine path is green (`41343c63` cross-class ring-claim fix;
> `victory_mail` `VADD bad=0` + `STATUS OK`; `vecadd_loop` 100 launches
> PASS); the fresh-boot battery's red class is D2H-stage
> (release-before-work, a ledger-vs-writer divergence, a memset
> readback/writeback race - all proven; release-discipline/opdef-deadline
> fixes staged, not yet validated); the SESSION 143 Vulkan fence/
> completion regression is still not re-measured, and the guest Vulkan
> pipeline renders end-to-end but black (the inline-to-memory upload arm
> is its named gap). Two guests with two mdevs coexist at boot level
> (guest-B CUDA awaits per-guest ownership). Live at check (read-only):
> host up 1 d 20 h; `vgsp` loaded (refcount 0) + mdev
> `6daed337-d05d-4185-a6fa-5a978d7d1cc7` + QEMU `e726ba0b`; campaign r1451
> in flight (the run at the check instant showed the known
> WEDGE-REARM/`-110` failure class); pstore empty; `nvidia-smi` reports no
> GPU (the claim is held). Commits this arc (about 90,
> `fdfb4673`..`bbda751e`): the retire ladder, `2bc41213`..`ffaa39f3`
> (first stores), `8df33f1f`/`0eb64118`/`e2560a54` (macro completion,
> engine-changed pages), `94c432d9`, `b0171765`, and the SESSION 154
> ladder `63541b75`..`bbda751e`.
>
> **Snapshot: 2026-10-30 ~12:20 (SESSION 153, r1013 live; HEAD `a64169db`).**
> The arc since the SESSION 143 snapshot split in two. Guest CUDA on the
> physical engine: the post-reboot stall is root-caused and fixed - the GR
> ring-autopin fallback and the CE first-submission capture each guarded
> block ownership only within their own engine class, so a channel could
> latch a live foreign FB block (`41343c63`: cross-class block claims,
> pre-latch CE reservations, own-block latch semantics) - and the fixed
> build is green repeatedly (`victory_mail` `VADD bad=0` + `STATUS OK`;
> `vecadd_loop` 100 launches PASS). The fresh-boot battery's remaining red
> class is D2H-stage (release-before-work, a ledger-vs-writer page
> divergence and a memset readback/writeback race are all proven;
> release-discipline fixes are staged but uncommitted; the opdef-deadline
> slot-complete path is the next fix). X/GL on the emulated vGPU: the wall
> that stood since the early sessions is closed - `fffae7b1` gets Xorg `:0`
> through the nvidia-push DMA sanity push and ScreenInit (`glxinfo` =
> OpenGL 4.6.0 NVIDIA 570.144, direct rendering, GZDoom launches), with the
> RC watchdog channel registered/serviced (`8898bd00`+`42c9626b`) and
> per-client VAS resolution (`38ba1e2d`: a channel's VAs resolve through
> its own VAS first). The app-side 10 s/frame waits are the client's own
> give-up manager; the `sema_xw_mirror` pair completes presents (glxgears
> latches 128-146 FPS, 200+ in the later shim runs) but produces no
> rendered output - the GL draw stream is marshalled, not executed. The
> engine now executes the real GL method stream in two forms: the C597
> section capture + synthesized compute launch retires its QMD on real
> sm_75 SASS (`0ee574a3`..`595e023a`), and the verbatim 3D method-stream
> replay lane retires real 3D methods with no QMD (r932); the hard limit
> is that rasterised GL pixels still need the real 3D pipeline. SESSION
> 153's headline: the direct GL client's device-init gate is root-caused to
> the driver-shared memfd slot word (bit 0 set = glcore skips its
> class-0xc46f channel creation); cleared, the client allocates its
> channels (0xbeef0100/0101/0102 plus 0x902d/0xc5b5/0xc597/0x9072/0xa140/
> 0x90f1) and `glReadPixels` returns with GL error 0 - fixed field-side by
> the kernel keeper `sema_shared_hold_pa` (`a64169db`, holds bit0 clear
> deterministically) plus host hold/toggle automation (the MakeCurrent
> handshake needs the 2<->3 transition). Current walls (ranked): (a) the
> fresh-boot Xorg DMA-init failure in r1013 (a 10 s `Failed to initialize
> DMA` -> no X server, so no client; a different wait from the member-spin
> class); (b) the client PUT-visibility wall - the direct client's channels
> never submit (its process writes no GP_PUT anywhere, the BAR0/BAR1-shadow
> premise was falsified by direct measurement, and the submitting DDX-side
> channel's USERD is guest RAM already tracked by the RAM scan); (c) the
> pixel wall - no render content reaches any ring (X-side pushes are 32-64
> B housekeeping BEGINs; every capture/readback is black). Landmine:
> killing/exiting a direct client can trip a 4 GB `nv_alloc_system_pages`
> guest-kernel oops - never kill clients; re-cycle instead. Delivered on
> the emulated vGPU: the R18 CUDA-animation video (`70134652`; 60/60
> frames zero faults, frames exact vs CPU math, single-page kernels only -
> the window-0 code shadow carries one 4 KB page, so kernels >4 KB stay
> hostile until it grows) and two two-VM GZDoom videos (`375d627a` tools;
> the GPU-accelerated one runs on virtio-gpu/virgl on the host iGPU, not
> the emulated vGPU, which remains the core frontier). Host clean, pstore
> empty; live: r1013 mdev `95446a6c-d5da-4e74-920b-5ac0d7ccc303`, QEMU
> 2335256, guest no Xorg/no GL client, pin/sem helpers up. Also open: the
> SESSION 143 Vulkan-client completion regression (fence timeout with the
> push re-completed) - not re-measured since r816, priority moved to the
> GL path. Commits this arc: `41343c63`, `fffae7b1`, `8898bd00`,
> `42c9626b`, `38ba1e2d`, `6f2e6193`, `0ee574a3`..`595e023a`, `70134652`,
> `375d627a`, `1fd8d50a`, `f500779b`..`a64169db` (SESSION 153 ladder).
>
> **Snapshot: 2026-10-26 (SESSION 143, post-reboot).** The r800 walk guard
> holds and the `gsp_phys_gr_min_data=0` bypass reaches the real engine: the
> guest Vulkan compute launch is now *submitted* (no oops, no degenerate-set
> refusal), the engine fetches the host-deposited QMD and the firmware reports
> a real `MMU Fault ... @ 0xdf_d8feb000, FAULT_PDE` at the guest program VA -
> the channel/context are alive, the program page is empty and unmapped. The
> util-sweep channel-visibility work (per-channel begin/skip/read=none lines)
> proves the Vulkan copy-class channels (0xbeef0101/0xbeef0102, engines 11/12)
> are registered and swept but never pushed, and that no channel carries
> program bytes or a `LAUNCH_DMA`: the code page (0x62b000 / rotating 0xc8b000)
> never fills. The frontier is therefore (1) the driver's staging-ring ->
> code-heap upload copy, which is not among the decoded pushes, and (2) the
> engine page-table mapping for the program VA. Separately, the refusal path no
> longer reaches the earlier three-black-frame baseline (`SYNTH-FAULT` vs the
> software completion/fence ordering), which must be restored before further
> observation. Docs: `docs/04-implementation/04-real-render-walls.md` sections
> 20-21. Commits: `34e611f4`, `c5510744`, `28def33e`, `0ca8ff9f`.
>
> **Snapshot: 2026-11-06 ~01:00 (the guest's REAL Vulkan pipeline now
> renders on the emulated vGPU: the first `VKFRAME seq=1..3` /
> `VKFRAME_DONE frames=3 640x480 saved=3` / `VKFRAME_IDLE ok` runs
> end-to-end: instance, device, allocation, image/view/buffer/shader/
> descriptor/pipeline/command-buffer/fence, queue submit, fence release
> and frame readback all complete with a zero-touch service pipeline.
> The chain of fixes behind it: the push-stream parser now accepts the
> driver's real shapes (the `0x0001fff0` SET_SUBDEVICE_MASK bracket and
> zero NOP gaps: the class that silently skipped every large push), the
> fence fold (`sema_gr_ahead`) sweeps the pre-built GPFIFO continuation
> beyond GP_PUT and applies the submit's INC-5 RELEASE groups
> forward-only, the host-triggered VAS page-directory anchoring verifies
> the parked `COPY_SERVER_PDES` candidate against a content-located ring
> pair so the walk resolves every push VA before its first read, the
> COMPR+2MB VidHeap class is downgraded at the ioctl so
> `vkAllocateMemory` succeeds, the SEC2 scrubber's finish payload is
> authored by the service, the `0x9096` VidHeap enumeration and the
> `FIFO_GET_ENGINE_CONTEXT_PROPERTIES` ZCULL geometry are answered, and
> the C5C0-section -> vendor-launch translator found the real dispatch
> (a `SET_INLINE_QMD_ADDRESS_B` + 64-word run building QMD `0x4b85f00`,
> grid 40x30, plus the C5B5 copy-out). The frames are still BLACK: the
> driver delivers SASS/descriptors through its MME program + inline-to-
> memory stream (decoded in full; the payload rides the next GPFIFO
> entry as a source-view call), and the utility/copy-channel
> `LOAD_INLINE_DATA` arm that must materialize those writes is the
> current frontier (arbitration + `sema-utildec` witness landed). CUDA
> meanwhile: the best fresh-boot battery is 8 pass / 3 fail / 1 hang
> (the Vulkan work does not regress CUDA; always battery-first on a
> fresh boot); GL runs on the guest GPU (next wall = the FBO class); the
> Looking Glass frame path is proven end-to-end (guest render -> KVMFR
> ivshmem -> host PNG frame); two guests with 512M + 1GiB emulated VRAM
> coexist at boot level; the 0.9.9 release-preview demo video v1 is
> synced to files.vgpu.io (the updated video with GZDOOM working is the
> next publish). Frontier = non-black frames, then Xorg -> GZDOOM
> (GL/Vulkan) -> KVMFR/LG frames -> CUDA 15/15 + soak -> the perfect
> 1.0.0 video -> Windows guests).**
> This is a dated public
> status page, not live state; it is refreshed on every progress check. Live
> working notes are maintained outside this repository; the public
> known-knowns/unknowns document is authoritative here:
> [`docs/04-implementation/01-known-knowns-and-unknowns.md`](docs/04-implementation/01-known-knowns-and-unknowns.md).
> The former 2026-09-21 snapshot (`STATE.md`) is retired; its content remains
> in the git history.


## Objective, status and blockers (this snapshot)

**Objective.** Land the first green execution of an unmodified guest CUDA
program against the physical TU104 backend (a `vectorAdd`-class kernel whose
results verify), then the remaining open gates (multi-VM, 3D, Windows,
isolation, performance, portability).

**Graphics objective (companion).** Land the first rasterised frame from an
unmodified guest graphics client on the emulated vGPU - the graphics ladder
**M-GL1** (client context-init executes) -> **M-GL2** (`glxgears` non-black
with motion) -> **M-GL3** (GZDoom GL through the mdev) -> **M-GL4** (60 fps,
no forcing) -> **M-GL5/M-GL6** (two VMs; video) - with gate definitions in
[`docs/04-implementation/05-graphics-execution-plan.md`](docs/04-implementation/05-graphics-execution-plan.md).
The current position is between M-GL1 and M-GL2: the display and GL stacks
now execute in the guest (NvKms registers, `/dev/dri`, X settles, `glxinfo`
4.6.0 direct, GZDoom obtains a real GL context), the off-screen GPU frame
path and the X/DDX stability walls are proven/closed, the direct-GL
submission is fully decoded (macro-driven), and the client's draw-state push
opens, captures and reaches the engine; the remaining gate is MME macro
completion (multi-part keep-window A/B pending) plus the window/screen
present before a rendered frame, with the X first-generation start lottery as
the throughput limiter (see the snapshot above). Both objectives are needed
for the 1.0 mission; the CUDA front is backgrounded while the graphics
campaign holds the device.

**Status.**

- **Emulation front: GREEN.** The driver-API smoke completes end-to-end
  (`ALL OK`, payload 64/64); the runtime client initializes with `rc=0` and
  queues a kernel launch, whose execution requires the backend.
- **Physical backend: live on the real TU104.** Supervised full boot lifecycle
  (FWSEC -> Booter Load -> RISC-V active -> RM init-done `0x1001`,
  `rpc_result=0`), static-config RPC served, RM objects + a real channel
  allocated, and a real copy-engine 4 KiB copy executed (`REAL COPY OK`,
  semaphore released, destination equals source). Guest CE copies are
  hardware-authored with engine-authored releases via the P6b/P6c forwarding
  and relay paths (all parameters default off; one relayed copy's data
   mismatch is under triage), and the host GR ladder allocates a GR0 channel +
   compute object. **Update 2026-10-05 ~12:00:** the promote wall is crossed on
   the shared-management VAS - with the srvctx registry profile
   (`RMSetClientRMAllocatedCtxBuffer=0`, `RMSplitVasMgmtServerClientRm=0`; both
   default off), the V5 channel and the client `MAP_MEMORY_DMA` path, the
   `TURING_COMPUTE_A` compute-object alloc succeeds, the promote/commit passes
   and the ladder completes stage 3 (`hGr`, clean releases, no server wedge,
   no reboot needed) - the first time. **Update 2026-10-05 ~12:16:** the
   stage-4 frontier moved - with a client page-table install (`UPDATE_PDE_2`)
   plus a cache flush/PT refill, the GR push is now fetched (`GPGet=1`), but
   the GR engine faults during context switch
   (`ROBUST_CHANNEL_GR_FAULT_DURING_CTXSW`), so no release lands (`-110`); 10
   clean cycles, no wedge, no Xid. **Update 2026-10-05 ~14:50:** the rung-2
   campaign decompiled the commit chain end-to-end (`PROMOTE_CTX` handler
   `0x526a530` -> engine-class commit `0x5350078` -> per-entry `0x5290a48` ->
   per-buffer commit `0x5b00d2c` -> engine-ctx memdesc install `0x514cab8` ->
   record/instance/RAMFC/engine HAL); the fixed `GR_GET_CTX_BUFFER_INFO` ABI
   (80-byte entries, params 5136) returns the server's 8 buffers with
   MAIN/PATCH geometry visible; the server-managed engine-ctx `vaList` is
   pre-booked, so the UVM-shape VA-only promote is structurally blocked
   (`vaListSetManaged(NV_FALSE)` -> `NV_ERR_INVALID_STATE` 0x40), `EVICT_CTX`
   does not release it, and PA-only entries are accepted but never reach the
   commit; V6 (`SKIP_CTXBUFFER_ALLOC`) is a dead end (the `TURING_COMPUTE_A`
   construct gets no context memdesc -> -5). The one remaining shape is the
   `hVirtMemory` no-entry promote with a physical FBMEM client memdesc
   (mode 23), which bypasses the booked `vaList` and hands the memdesc to
   `0x5b00d2c`; it was built (`3bf3e2b2...`, uncommitted) and run
   (`grv23`/`grv23v6`): `PROMOTE_CTX hVirtMemory ... status=0x1f`, a soft-stop
   before BIND, clean release, no wedge. Next: mode 24 (`GPU_INITIALIZE_CTX`
   with the same FBMEM handle, then the mode-23 promote). **Update 2026-10-05
   ~15:55:** mode 23 was run on both registries - V5+srvctx soft-fails `0x1f`
   (the hVirt branch needs the KMD/V6 channel), while V6+client-managed
   reaches the per-buffer commit `0x5b00d2c` and dies at its hard
   `pEngCtx->pMemDesc == NULL` gate (`0x5b01210`): the server never installed
   a MAIN memdesc on the skip-ctxbuffer channel. Root cause (570.144 source):
   the GR-instance/golden-image initialization
   (`kgraphicsCreateGoldenImageChannel`) runs only in the host client
   (`PF_KERNEL_ONLY`), never in GSP-RM, and no control/RPC triggers it. First
   golden-replay iteration (`grgold22`/`grgold23`): the golden VAS alloc is
   green, the PB sysmem step is client-local (`rpc_result=0x22`), and a bare
   `TURING_A` (0xc597) class alloc on the ladder channel does not initialize
   the instance (NOCAT byte-identical to grs22). Next named step: the full
    FWCLIENT client-managed construct (client MAIN/PATCH/PM/global allocs +
    channel-VAS mapping + the reference promote set). Two clean cycles, GPU
    green. **Update 2026-10-06 ~10:55:** the golden-replay ladder and the
    client-managed FWCLIENT construct were exercised through their full
    elimination matrix (all supervised, clean teardowns; in-session PCI
    function-level reset where an RM task hung - no reboots). Results:
    (a) individual-entry bisection shows the resource manager accepts PM,
    PATCH, PRIV_ACCESS_MAP and UNRESTRICTED_PRIV_ACCESS_MAP context buffers
    one at a time and refuses FECS_EVENT (`0x1f`), so the context can be
    partially completed but not completed; (b) the "golden execution lane" is
    walled - an RM-managed golden channel tolerates only its exact captured
    server-owned shape, and attaching client submission wiring (GPFIFO ring
    or system-memory USERD) makes the next GR object construct hang;
    (c) the full captured 208-dword guest launch push is decoded and
    byte-validated and the forward maps every page, yet across the whole
    hypothesis matrix (verbatim replay, QMD prewrite + explicit PCAS,
    INITIALIZE_CTX, per-channel compute init, no-SET_OBJECT, sized FBMEM aux,
    server-managed context) the physical GR engine still never processes the
    forwarded launch: the inline-QMD destination stays zero, no release
    fires, no engine fault is recorded. Correction to earlier notes: GPFIFO
    GET progress and the channel report semaphore are authored by the
    front-end (PBDMA), not by the GR engine, so they do not prove engine
    execution. A full individual acceptance-sweep cycle was live at snapshot
    time. The intermittent guest `cudaMalloc` stall class now has concrete
     (unvalidated) fix candidates: pool-VA resolution ordering before fallback,
     and verification of an unreadable entry before it is consumed. Host
     clean; pstore empty. **Update 2026-10-06 ~18:15:** the forwarded-launch
     campaign closed the context and deposit gaps and exhausted the
     method-form space. (a) The TSG-sibling commit lane (mode 31) gives the
     execution channel a committed engine context (`ENG_CTX_VALID` set,
     stage 3/4 green, no wedge) - the KMD skip-ctx channel alone cannot;
     FBMEM context buffers, a free ChID for the sibling, and dropping the
     shared-global FECS entry from the sibling's promote were each required
     and accepted. (b) The inline-QMD copy was proven to execute: when the
     destination is a module page inside the engine's proven ring-lookup
     window the front-end deposits the QMD (the guest-VA destination never
     received one despite an accepted PDE install) - a correction to the
     earlier "destination stays zero" note. (c) With a committed context and
     a working deposit the schedule is still absent across every method form
     (stock window-only window, explicit copy PCAS, the QMD-virtualization
     enable, and the two-step require-scheduling flow); the program-pointer
     page offset is now preserved and the runner gained a launch-failure
     fast-exit plus a flake-only retry wrapper. (d) A wired golden sibling
     cannot carry a class object (constructs refused before/after its
     promote), closing the golden-execution lane without a shared
     subcontext. Ranked next: the context-share (VEID subcontext) route; an
     init-fidelity sweep (shared-memory window and valid-span overflow area);
     resolving the privileged register aperture for a real front-end /
     scheduler readback; and a supervised working-channel capture for a
     function-level diff. Host clean, GPU green, same boot, no reboots
     (in-session function-level reset recovery only).
     **Update 2026-10-07 ~01:15 (major):** the real-client GR lane broke
     through twice. (a) The `0xc5c0` compute-object construct is GREEN on the
     TSG+share lane: a mapped MAIN promote alone left the server's per-VAS
     context-buffer maps unbooked (the construct skips its own mapping once
     MAIN is initialized); a 10-entry VA-only booking promote (the real
     client's shape) books them and the construct returns success. (b) The
     forwarded guest QMD now ENQUEUES AND IS SCHEDULED: the missing real-client
     step was the lane-enable tail (context-switch preemption mode = CILP,
     timeslice 0x800, device scheduling enable); with it the front-end deposit
     and the scheduler's context-work-descriptor entry appear (QMD id = the
     relocated QMD page) and the scheduler's context machinery loads the
     channel's engine context (VALID) - the same transient class a live CUDA
     channel shows. Register ground truth was captured read-only from the
     working distribution driver during live CUDA (context-validity bit,
     scheduler CWD table, GR FIFO) and the sampler/analyzer are committed
     under `tools/gr-regs/`. Remaining wall: the GR engine core does not
     execute the scheduled QMD (no release is written anywhere, including a
     module semaphore; no fault is visible - the per-TSG fault buffers are
     server FBMEM and a sysmem registration is refused). Eliminated along the
     way: shadow-window choice, program content and prefetch, instance
     aperture. Ranked next: read the server-FBMEM fault buffer via a
     copy-engine transfer, per-VEID/compute-context execution requirements,
     and the scheduler CWD field semantics. Host clean, GPU green, no reboots.
     **Update 2026-10-14 ~13:30 (major - guest compute runs on the physical
     engine):** the physical-backed guest campaign now runs a multi-client
     CUDA battery against the real TU104 with the host CUDA bridge disabled
     (`cuda_bridge=0`, GR forwarding on). In one cycle (r137) the first client
     (`victory_mail`: `MAIL` + `VADD bad=0` + `STATUS OK`) and the second
     client (`smiley`: `STATUS OK`) are both green on the physical backend,
     and the guest's compute launches execute on the physical GR engine (the
     window-attribution defects where kernels wrote into the wrong window are
     fixed; first-client guest VADD results verify). The 2026-10-08..12
     second-client campaign closed its chain (CE USERD location, CE
     push-buffer pin delivery, a channel-anchored CE pool resolver
     `ade77d9a`, session-flush pin semantics, data-argument resolution
     order). Wall closure since 2026-10-07: (a) the third-client
     (`victory_matmul`) PMA-scrub freeze is root-caused live - the
     boot-session scrubber channel's finish word is a guest-RAM vmap that
     collides with a client VA - and fixed by authoring the scrubber
     channel's progress (`624438bb` + guest scanner `80af379d`), so
     `victory_matmul` gets past `cudaMalloc`; (b) the intermittent
     GR-forward launch timeout is root-caused: the host publishes forwarded
     launches modulo an 8-entry ladder ring while the user-lane channel was
     declared with 1024 GPFIFO entries, so after the first host-ring wrap the
     front-end's GET/PUT became inconsistent and it stopped fetching
     (`074f493c` fixes the lane depth to 8; the earlier two-client acceptance
     never wrapped and had masked the regression). The r139 cycle validated
     the ring fix: the 100-launch soak crossed the host-ring wrap cleanly
     (`LOOP launches=100 bad=0 STATUS OK`; the previous cycle died at launch
     8), c1 `victory_mail` is green (60 s), and `smiley` green on a later
     retry. The residual is an intermittent cold-context/fetched-not-executed
     launch race (18 failed launches in the cycle: 6 never fetched by the
     front-end, 12 fetched but not completed by the engine; some later
     clients intermittently return all-zero results), for which a bounded
     in-submit retry with a fresh ring entry plus a cold pre-warm is being
     implemented; the "OK with 0 changed" change-counter is not a reliable
     execution witness - the client's own `STATUS` is the acceptance signal.
     Host clean all session, no Xid in the campaign logs, pstore empty, no
     reboots (in-session PCI function-level reset recovery where needed).
     ISSUE-0002 (second client in one boot): the sequential case can pass
     (first two clients green in one cycle; smiley green on retry in the
     next) but is not yet deterministic; the issue remains open pending
     repeat-run plus concurrent/simultaneous validation. Active front:
     the multi-client battery on the physical backend plus launch-latency
     robustness.
     **Update 2026-10-14 ~15:40 (afternoon wave, r140-r143):** the full fix
     set is committed and pushed (HEAD `17393a74`: ring depth `074f493c`,
     scrubber `624438bb`/`80af379d`, bounded fresh-entry launch retry
     `6b090f70`, 208-page budgeted data window `fce5ab8d`/`4a23c196`). r142:
     c1 `victory_mail` and c2 `smiley` GREEN; c3 `victory_matmul` FAIL
     (all-wrong operands - the three 256 KB operands resolved only ~32 of the
     needed 64+ pages each); launch counters `ok=86 failed=10 retries=4`
     (the retry recovers a subset of the cold-context timeouts silently);
     then `victory_saxpy`/`memcpy_roundtrip` stalled and the guest SSH wedged
     - the intermittent stall/wedge class survives. r143 (live at this
     check, same fix set): c1 green within ~2 min; c3 matmul launched and
     improved to `bad=8192` of 65536 with a non-zero checksum (operand
     resolution now 68/64/64 pages) - STATUS FAIL. **Root cause found
     (sub-agent, evidence-grounded): the win0 QMD shadow pool base was still
     `0x190000` (main-PT slots 0x190..0x197), which lies INSIDE the enlarged
     208-page bounce window (`0x110000..0x1df000`); the win0 plant runs on
     every `pdb_build()` while the bounce plant is one-shot, so win0 stole the
     PTEs for bounce pages 128..135 = C rows 0..31 = exactly `bad=8192`. Fix
     landed (unvalidated live at pause): `GSP_PHYS_RMCALL_VA_GR_SHADOW0_BASE`
     moved to `0x1e0000` (slots 0x1e0..0x1e7, above the mail/marker pages,
     below the 0x200000 guest window) plus a `static_assert` invariant and
     comment/log corrections.** Ranked next blockers: (1) the 256 KB operand
     data-path placement; (2) the intermittent client stall/wedge class
     (the top reliability blocker; needs the stalled-client capture);
     (3) the cold-context launch race (cold GR-sem pre-warm designed);
     (4) then multi-mdev, two guests, VRAM sizes and the concurrent/full
     soak. Host clean, GPU green, no reboots.
     **Update 2026-10-15 ~18:15 (resume + parallel workstreams; pause snapshot):**
      the host rebooted (the OS moved the kernel to 6.8.0-147; the module was rebuilt
      for it). The r155 cycle on the physical backend: ladder green; `victory_mail`
      (`VADD bad=0` + `STATUS OK`) and `victory_matmul` (`MATMUL n=256 bad=0` +
      `STATUS OK`) both green end-to-end, and a 100-launch `vecadd_loop` passed; the
      sequential battery then hit the known acked-no-write class on `streams2`
      (all-zero output despite `qmd_rel=0x6` completion acks -> `STATUS FAIL`). Three
      offline workstreams landed as pushed branches: (a) `bigpath` - a 64 MiB
      boot-fixed data-bounce region (stage-3-planted PTEs) with fail-closed cap
      semantics, unblocking large operands (victory_math 512 KB, vector_add 4 MB,
      memcpy_roundtrip 8 MB); (b) `dual` - per-mdev separation (per-guest channel
      keys, session records, guest-RAM records, forward-request ownership) for two
      simultaneous guests; (c) `lottery` - analysis proving the completion ack is not
      an execution witness, rejecting naive fail-closed (idempotent-client false
      positives), and ranking the next experiments (win0 bank rotation, qmdwin
       double-buffer, warm-sem retry, executed-vs-wedged discriminator). Host clean,
       GPU green, VM left live; user-requested poweroff at pause.
      **Update 2026-10-16 ~15:30 (integration wave; five fixes landed; no reboots):**
       bigpath + dual merged to master; then, pushed through `7d123630`: qmdwin
       double-buffering (E3); a warm-sem-push discriminator on zero-write retries (E5 -
       proved the engine is ALIVE during the acked-no-execute class, so it is a
       launch-form/dispatch race, not an engine wedge); R1/m157-m159 - busy-refused GR
       captures now wait (bounded) and retry inline, so multi-launch clients' kernels all
       execute (streams2's three kernels ran serially on the physical engine); and a
       guest-side demand-pin offset fix (CE-window mask `&0xFFFFF` folded every 1 MB rank
       to page 0) that removed the repeat-client stall class. Verified live (r161/r162,
       512M mdev): the exact user repro (`victory_mail` then `victory_matmul`) green
       back-to-back with `bad=0` + `STATUS OK`, and a four-consecutive-client green boot
       (`victory_mail` x2, `victory_matmul`, `smiley`). Remaining single-guest gaps: the
       intermittent acked-no-execute launch lottery (one `smiley` pass in r162) and a
       streams2 second-channel capture miss (entry consumed before its push page was
       readable); both characterized with fix directions in the private handoff.
       **1.0 multi-tenant:** two mdevs of different VRAM sizes (512M + 2 GiB) and two
       QEMU guests coexist; guest B reports `memory.total = 2048 MiB` with `nvidia-smi`
       green. Guest-B CUDA is blocked by the shared host pin table (cross-guest
       contamination demonstrated live) and needs the per-guest ownership rework
       (owner-tagged pin/map/pending lookups) before any dual-CUDA claim. No reboot;
       host GPU green; both guests left running.
      **Update 2026-10-16 ~22:35, extended ~23:05 (reliability wave 2, m163-m170; cycles r169-r177, no host reboots):**
       the stall classes that made clients freeze at DEVICE are largely closed. Fixed and
       verified across boots r172/r174/r175/r177: the session flush can no longer wipe a live
       session (a deferred flush executed with the client's channels valid, dropped its
       queued launch release, and froze it in the tracker wait); GR entries whose decode
       sees QMD words but builds no launch candidate are held and re-captured instead of
       consumed silently; a failed device-destination copy holds its entry instead of
       silently dropping the data; pool releases apply at fresh-pin time instead of
       registration+5 s; the timeout ladder fails fast when the engine is wedged; argument
       spans whose first page resolves nothing hold the launch (bounded) instead of
       forwarding stale operands; device-destination copies answered only by a page-table
       walk wait (bounded 3 s) for a pin. `victory_mail`, `victory_matmul` and `smiley`
       are green on every boot of the wave, including the user's exact repro and mail as
       the eighth client of a used boot; r177 ran mail, matmul, smiley, matmul (repeat)
       and mail GREEN back-to-back as its first five clients. streams2/memset2d/saxpy no
       longer wedge - they
       now fail fast (~35-60 s) on the remaining data class: an H2D into a device buffer
       that does not land where the launch's data fill later reads the operand (the
       vidmem write path vs the fill's read path divergence; analysis and the ranked
       ledger fix are in the private handoff, cont. 23).
      **Update 2026-10-17 ~01:00 (stall pinpointed on r179; diagnostics only, no tree change yet):**
       a minimal repro (`cudaEventCreate` + `cudaEventRecord` on the default stream +
       `cudaEventSynchronize`) sits forever after the record - the first CUDA call pinned down
       as a hard hang. A 3-stream workload using event record/wait/elapsed time stalls even as
       the very first client of a fresh boot (intrinsic, not position- or poison-dependent;
       unclean client kills were tested and do not break the next client). On a used boot the
       user's `victory_mail`/`victory_matmul` hit the same wait: the client spins in driver
       userspace while a background worker polls the interrupt-service RM control once per
       second. The host's event-registration table and post path exist (register on NV01_EVENT
       alloc, retire on free, per-channel/all post helpers) and the stall windows still show
       frequent post failures with EINVAL; the host sema side is verified healthy at the stall
       (client pushes decode, pool releases apply to the correct page, then the machine idles).
       Cross-boot matrix: mail/matmul/smiley green early; strided/atomics/memset2d/saxpy fail
       fast on the remaining data class at any position; event-sync stalls always. Next: fix
       the completion post so the recorded event wakes (details in the private handoff, cont. 24).
      **Update 2026-10-16 ~18:40 (reliability wave m160-m162 + harness fixes; verified battery, no reboots):**
       five cycles (r163-r167) landed and verified the bounds of the earlier "STATUS FAIL /
       freeze" repro. Fixed and live-verified across boots: `victory_mail` and
       `victory_matmul` (repeats), `smiley`, `vector_add`, `victory_math`, `victory_strided`
       and `vecadd_loop` (100 launches) all green on the physical engine; the acked-no-execute
       class is recovered by outcome retries (fresh release-word ack, fresh inline-QMD bank +
       rebuilt method block: a launch with zero engine writes recovered on retry 2 with its
       full 1024-page output). A hardware fetch witness (QMD sentinel) now distinguishes
       fetched-vs-not in every retry log. The post-teardown DEVICE-freeze cascade was rooted in
       the pin-feeder tooling: blocked guest-trace reads over the guest agent stopped the
       pool/tracker pin flow after ~5 client cycles and every later client froze in
       `uvm_tracker_wait`; the trace reads are now remotely timed and SSH-preferred, and the
       demand-pin content resolver searches a learned per-allocation offset. Remaining
       characterized gaps (evidence in the private handoff): a fetched-but-not-executed launch
        class, a no-ack front-end stall class, the multi-buffer streams2 reloc/copy-out
        mismatch, and the 8 MB CE roundtrip demand-resolution crawl (scanner fix landed,
        retest pending).
       **Update 2026-10-20 ~05:30 (boot lottery root-caused and fixed; guest CUDA kernels green end-to-end; transformer verified):**
        the user's reported repro (`victory_mail` `STATUS FAIL`, `victory_matmul` freeze) was
        reproduced and root-caused: under the driver's status-queue SWAP_RX mode the
        emulation's status free-space check read the status queue's mirrored RX header
        (which the emulation publishes itself) instead of the peer consumption cursor in
        the command queue's RX header. With the guest mid-drain the status ring was
        declared full, replies were written anyway, unread records were overwritten, and
        the guest RM read a record one full ring lap ahead
        (`GspMsgQueueReceiveStatus: Bad sequence number`), after which every RPC failed
        and the first client's `cudaMalloc` returned "device busy or unavailable" -
        poisoning the whole boot (the boot lottery). Fixed (`c72f8948`, pushed): the
        cursor is read from the command queue's RX header per the driver's swap-mode
        semantics; per-client channel unregister and session flush work again (one
        unregister in the poisoned boot; 79 with one flush per client after). Verified on
        fresh boots: `victory_mail` (`VADD n=32768 bad=0` + `STATUS OK`), `victory_matmul`
        (`n=256 bad=0` + `STATUS OK`) and a transformer kernel (`dh=256 seq=64 bad=0`,
        `FFN4 layers=4 bad=0` + `STATUS OK`) all green.
        Remaining large-buffer class (current frontier): a `vector_add` cold-run content
        gap (a staging read/write race between the emulated CE copy and the guest's
        staging ping-pong: ~0.68 MB of the third MB reads the previous staging content),
        `smiley` all-bad, `streams2` `bad=65503`, and a `memcpy_roundtrip`/`vecadd_loop`
        hang class correlated with a boot where the injected-pin stream never re-targeted
        the live client (ipins=0 vs ~15k on green boots). A guest-kernel corruption class
        (RM object fields overwritten with client data; stale system-memory destination
        resolution on freed staging pages) is characterized but open. Next: pin-stream
        re-targeting, then the staging-race and stale-destination fixes; then the
        boot-lottery re-measure over fresh boots, the full battery + soak, two guests,
        multi-mdev and the VRAM sizes. Host clean, GPU green, no reboots; demo VM live
        with the three green kernels.
       **Update 2026-10-20 ~20:00 (pin-wins corruption fix; multi-tenant live; battery frontier):**
        a second, independent fix landed after the SWAP_RX cursor: the emulation's
        write-side ledger could redirect a copy to the page an earlier write landed
        on even when the guest had already remapped or freed that VA (4448 such
        divergences in the failing run), so guest-kernel memory could receive client
        copy data - observed as an RM object's pointer field holding client float
        data, a free-path traversal faulting, and a guest panic
        ("Attempted to kill init") on the `vector_add` client. With a pin-backed
        translation (guest pagemap truth) now winning the divergence and the ledger
        re-homing after the write (`720d3f5f`): `vector_add` cold AND warm run
        `bad=0` + `STATUS OK` and the guest survives; the cold-run content gap
        class is cured with it. Battery on fresh boots: `victory_mail`,
        `vecadd_loop` (100 launches), `victory_matmul` (a first-run all-bad flake,
        green on immediate retry), `victory_strided`, `victory_math`,
        `vector_add`, and a transformer kernel (`dh=256`/`FFN4` `bad=0`) are green;
        streams2's ordering class is root-caused (core CUDA starts compute-channel
        pushes with a C56F host-semaphore acquire that the decoder ignored, so a
        D2H readback ran before the scale launch it waits for) and the multi-pass
        content class is the remaining frontier (multi-launch/accumulating kernels
        wrong; `victory_reduce` is exactly 2x - the engine never wrote on five
        launch-shaped pushes of a one-launch client). Multi-tenant: two mediated
        devices (512M + 1GiB) and two guests coexist; guest B reports its 1GiB
        VRAM with `nvidia-smi` green; guest-B CUDA awaits its own pin stream. Host
        clean, no reboots.
- **Guest frontier: FIRST GREEN END-TO-END GUEST CUDA, NOW UNDER HARDENING
  (2026-10-04 ~16:20; hardening 2026-10-05 overnight).** The emulation-only
  ("no-claim") campaign runs an unmodified guest CUDA program to completion
  with verified results: `MAIL the little gpu man says you've got mail`,
  `VADD n=1048576 bad=0 checksum=392344090.500000`, `STATUS OK`, deterministic
  (identical IN/OUT hashes), pixel-verified by the host bridge daemon, and
  committed (`cf6ff542`). Three data-path/hazard classes were then closed:
  replayed GPFIFO entries never re-run work (per-slot entry identity, then a
  per-op executed bitmap); a slot consumed by a grace fake is epoch-marked so
  its work can never run later against a refilled staging buffer (plus an FNV
  content witness in the once gate); and the CE pending-entry grace was widened
  8 s -> 15 s so a copy's first run precedes its fallback release. Measured
  effect: first-attempt acceptance moved from 86% to ~94-95% across campaigns
  and fakes/run fell 3.39 -> 0.61. A further experiment (hold every unreadable
  CE entry for the bounded grace, delete the silent pre-rescue fake, grace
  25 s) is now committed (`4115f1dd`, module `e7ff3bf7`) and under live
  validation: campaign `239..262` is running with `239-242` green on the
  deterministic acceptance (`241a`/`243a` harness push failures retried) and
  `243b` in progress at the 10:38 check.
  Residual classes: late-decode corruption (~3-5%), an early UVM
  channel-manager stall (~5-10%), and a guest init panic (~1/10, retried).
  The vadd executes via the host CUDA bridge daemon; forwarding guest engine
  work to the physical GPU remains the open backend wall. **Update 2026-10-05
  ~12:10:** the validation campaign was green through `242` when a later,
  uncommitted follow-on experiment (refusing pool writes) **panicked the host
  kernel at 11:18** - a sleeping VFIO mutex taken from the sema service's GMMU
  walk in atomic context, then a vmalloc fatal exception in the bridge marshal
  path; the experiment was saved as a patch, reverted, and a reboot restored
  the host. Per the 2026-10-05 directive, priority is now **native guest
  execution without the host CUDA bridge**, so this front is a stability
  exercise rather than the destination. **Update 2026-10-05 ~13:10:** the
  per-type emulated-VRAM fix (`c527727a`) is validated live
  (`nvidia-vgpu-turing` = `framebuffer=512M`/`max_instance=2`,
  `nvidia-vgpu-turing-1g` = `framebuffer=1024M`; the guest boots to
  `DEVICE ...` with ~347 MiB free of the 512 MiB FB); the follow-up
  acceptance run (`reb1`) hit the known stall class (`held=4300 starved=1
  ring_auto=6 nomap=4300 faked=0`, the client stuck after `DEVICE`), not a
  VRAM regression - zero Xid, clean teardown. The campaign stays demoted per
  the 10:50 directive.
- **Hardware incident + recovery (2026-10-03).** The first emulation-only
  (no-claim) acceptance run exposed real GPU BAR2 PFNs to the guest while the
  host driver owned the device and triggered an uncorrectable ECC Xid, after
  which `RmInitAdapter` failed persistently even after a full driver reload.
  The host recovered after a reboot (~20:11); `nvidia-smi -L` is green and the
  device is healthy. The fix (shadow BAR2 in emulation-only mode) is committed
  (in `cf6ff542`) and has held across the acceptance campaigns since - no Xid
  observed. **2026-10-05 midday:** a second Xid 140 fired ~12:17 during the
  first no-claim acceptance run of that boot (after 13 clean GR cycles; the
  BAR2 shadow held, so the trigger is under review), leaving
  `RmInitAdapter` failed; a manual reboot recovered the device. A second
  reboot was needed after the 13:40 external-VAS VA-promote wedge (GSP-RM
  stopped replying, WPR2 up); both reboots were operator-executed and fully
  recovered (`nvidia-smi -L` green, no Xid since). **2026-10-05 ~15:20
  (`reb2`):** a no-claim acceptance run left the GPU in `RmInitAdapter
  failed! (0x62:0x65:2522)` with no Xid and pstore empty; a driver reload did
  not recover it, but an NVIDIA-unbound PCI function-level reset (FLR)
  restored the device in-session - **no reboot needed**. The no-claim
  campaign has now damaged the GPU twice (Xid 140, this RmInitAdapter latch):
  treat it as GPU-risky and keep GR work first.
- **Simulator workstream:** see the section below (separate, development-only).

**Blockers (current walls).**

1. **GR context commit/execution.** The promote-side wall is root-caused
   (the ladder VA space was externally owned, so the engine-context commit was
   skipped and a promote VA was never booked). A default-off shared-management
   address space gets past it, but the next RM call (`TURING_COMPUTE_A`
   compute-object alloc) wedges the server; three further cycles closed the
   client-promote shape space on the default external VAS with a soft
   `NV_ERR_INVALID_STATE` (0x40) each. The V5 commit assert `0x52a8b04` is a
   secondary failure. Offline (2026-10-05): the promote control handler and its
   commit chain are decompiled; the external-VAS branch is confirmed in
   `kchannelMapEngineCtxBuf_IMPL` (a externally-owned VAS requires the engine
   context VA to be booked in the server's `vaList`, which a raw-PTE client map
   never creates, while a non-external VAS is mapped and booked by the server);
   the V6 soft-0x40 is the known rec-677 message emitted through the promote
   error machinery. The rec-677 format text lives in runtime-inflated metadata
   (not in the shipped image), so naming it needs a live-GSP metadata dump.
    Next routes: name the soft-0x40 record from live metadata, root-cause the V5
    first failure (the log call site before the assert is now identified), or
    root-cause the shared-management `TURING_COMPUTE_A` wedge; physical cycles
    only with a named hypothesis and supervision. **Update 2026-10-05 ~12:00:
    this wall moved.** The untested combination (shared-management VAS +
    srvctx registry + V5 channel + no client promote) is confirmed with **no
    wedge**: `TURING_COMPUTE_A` succeeds, the promote/commit passes and the
    ladder completes stage 3 with clean releases, once the srvctx registry
    also disables split VAS management (`RMSplitVasMgmtServerClientRm=0`) and
    the client sends `MAP_MEMORY_DMA` for the ladder buffers - on a shared VAS
    the server owns the lower page tables, so raw client PTEs are not
    authoritative. **Update 2026-10-05 ~12:16:** the stage-4 frontier moved -
    a client page-table install plus a cache flush/PT refill makes the GR
    PBDMA fetch the submitted push (`GPGet=1`), but the GR engine faults during
    context switch (`ROBUST_CHANNEL_GR_FAULT_DURING_CTXSW`), so no release
    lands (`-110`). Next: root-cause the ctxsw fault (engine-context buffer
    init, subcontext header, or a VA+PA promote); 10 clean cycles, no wedge.
    **Update 2026-10-05 ~14:50:** the wall is now one promote/commit shape.
    The rung-2 campaign decompiled the full commit chain (`0x526a530` ->
    `0x5350078` -> `0x5290a48` -> `0x5b00d2c` -> `0x514cab8` -> record/
    instance/RAMFC/engine HAL) and fixed `GR_GET_CTX_BUFFER_INFO` (80-byte
    entry, params 5136; the server's 8 buffers now visible). On `srvctx=1`
    the server pre-books MAIN in the engine-ctx `vaList`, so the UVM-shape
    VA-only promote returns 0x40 at `vaListSetManaged(NV_FALSE)` and
    `EVICT_CTX` does not release it; PA-only is accepted but never commits;
    V6 is a dead end; an external-VAS VA promote wedged GSP-RM (recovered by
    reboot). Mode 23 (the `hVirtMemory` no-entry promote with a physical
    FBMEM client memdesc - the one shape that bypasses the booked `vaList`)
     was built and run (`grv23`/`grv23v6`): soft-stop at `PROMOTE_CTX
     hVirtMemory ... status=0x1f`, clean release, no wedge. Next: mode 24 =
     `GPU_INITIALIZE_CTX` with the same FBMEM handle, then the mode-23
     promote. **Update 2026-10-05 ~15:55:** V5+srvctx `0x1f` confirmed as the
     hVirt branch's KMD/V6 requirement; V6+client-managed reached `0x5b00d2c`
     and died at the `pEngCtx->pMemDesc == NULL` gate (`0x5b01210`). The
     missing provider is the client-side GR-instance/golden init
     (`kgraphicsCreateGoldenImageChannel`, host-client-only) - hypothesis
     H-GI. First replay iteration (golden VAS green; PB sysmem is client-local
     `0x22`; bare `TURING_A` alloc insufficient) leads to the named next step:
     the full FWCLIENT client-managed construct (client ctx buffers + VAS
     mapping + reference promote set), then the server commit. See ADDENDUM
     53/54.
     **Update 2026-10-14:** this wall moved decisively - the physical GR
     engine now executes forwarded guest compute launches, and the first two
     battery clients are green end-to-end on the physical backend (host CUDA
     bridge disabled). The remaining items are launch-latency robustness (a
     first launch after an idle can time out and is auto-retried to success)
     and the third-client chain; see the status update above.
2. **Hardening the accepted no-claim path.** The first green guest CUDA
   acceptance has landed and is holding; the residual classes are (a) corruption
   via a late first decode behind pump backlog (~3-5% of runs; the experiment
   deleting the silent pre-rescue fake and holding every unreadable CE entry
   for a 25 s bounded grace is committed and under live validation), (b) an early stall
   before any push reaches the service (client waits in
   `uvm_channel_manager_create`/`channel_pool_add`; `ring_auto=6` vs 26 is the
   discriminator; ~5-10%, retried by the campaign), and (c) the guest init
   panic class (~1/10, retried; host unaffected). Remaining work: settle or
   fail-loud the residual classes, trim/re-run with the bounded diagnostics,
   and extend acceptance to a second workload. Guest-truth kernel probes
    (installed per guest boot) are load-bearing for the GPU-only pool/push-buffer
    translations; without them the host falls back to content heuristics. The
    2026-10-05 continuation experiment (refusing pool writes) panicked the host
    and is reverted; the directive now prioritizes bridge-free guest GR
    execution, so this front continues as a stability exercise on the
    committed hold-all-unreadable build (`4115f1dd`).
3. **Relay data-mismatch triage** (one relayed copy of 68 failed the host-side
   data compare; handled fail-closed, parameter default-off).
4. **Known hazards, mitigated, never unattended:** P1 async FWSEC boot defect
   (`staging not visible before kick`; fail-open, quarantined off the critical
   path); the D0/D3cold power-gating freeze hazard (default-latched locks,
   exactly 5 power-domain locks per release); and the **no-claim BAR2
   exposure** (real GPU MMIO mapped to the guest in emulation-only mode
   can drive the host-owned device to an ECC Xid; shadowed BAR2 prevents it -
    committed and holding, no Xid since). Recurring and separate: guest-kernel boot
    panics (a NULL-in-interrupt/swap class) can kill a no-claim run at startup -
   guest-side only, host stays healthy. A new host panic class was logged
   2026-10-05 11:18 with the (saved, reverted) pool-write-refusal experiment: a
   sleeping VFIO mutex taken in atomic context in the sema GMMU walk plus a
   vmalloc fatal exception in the bridge marshal path; reboot recovered the
   host, no Xid.
5. **Graphics execution (the display/GL campaign; current top front).** The
   production display and GL stacks now run end-to-end in the guest - the host
   EVO display engine serves the push-buffer channels, NvKms registers, X
   settles, `glxinfo` is green and GZDoom obtains a real GL context - and the
   direct-GL GR/CE channels submit. The remaining gates are: (a) the X RM
   ioctl behind `_nv018351rm` and the GLX context-creation completion
   (direct-GL channel completion vs a display flip notifier); (b) the GZDoom
   kick-slot word (the client polls a kick-slot GPU VA, not the RM notifier
   page); (c) the raster/present path once (a)-(b) complete. Fullscreen
   GZDoom's mode set still wedges X; the campaign path is a settled X +
   windowed GZDoom. GATE1 (a non-black frame with motion) is unmet. Full
   context: the 2026-11-09 and 2026-11-06 snapshots above and
   [`docs/04-implementation/05-graphics-execution-plan.md`](docs/04-implementation/05-graphics-execution-plan.md).

## Options to accelerate debugging toward end-to-end CUDA (candidate techniques; not directives)

> Added 2026-10-05. These are options the project can pick up when it fits the
> current campaign; they do not redirect the work in progress and are not
> commitments. Each is a tool/workflow introduction and would need a
> `docs/eng-ops.md` admission record (scenario + measurable outcome + baseline +
> evaluation threshold + failure signal) before adoption.

The present issues they target: (a) the residual no-claim failure classes - a
late-decode corruption (~3-5% of runs: a queued copy's first run can land after
the client has refilled its staging buffer), an early stall before pushes reach
the service (~5-10%; the client waits in the UVM channel-manager path), and a
guest-kernel init panic (~1/10, retried); (b) the physical GR engine-context
commit wall (external-VAS booking; the shared-management `TURING_COMPUTE_A`
wedge; the rec-677 soft-0x40 message); (c) the cost of a supervised cycle (a
wedge currently ends in a reboot). The end-to-end objective is an unmodified
guest CUDA workload executing on the physical GPU; the nearer objective is a
settled, repeatable acceptance on the no-claim bridge.

1. **Deterministic fault injection for the service pump.** The pump's hostile
   interleavings (translation latency, replay/rewind, grace fakes, staging
   refill) are reachable today only by waiting for a low-probability schedule.
   Debug knobs that force each one would turn the 3-5% classes into 100%
   reproductions and let a hostile-interleaving suite run every build.
   *Helps now:* residual corruption/stall fixes become fast and testable
   instead of probabilistic. *End-to-end:* removes the replay/fake hazard class
   from the acceptance path and gives a deterministic regression gate for every
   future workload. *Status:* not in use (threshold parameters exist; no
   forced-interleaving surface).

2. **Offline replay and an invariant model of the pump.** The decision logic
   (hold/retry, once-gate, epoch marks, fakes) is instrumented and mostly
   isolated; replaying captured push bytes plus translation/release timings
   through a userspace mirror, and property-checking the invariants
   (exactly-once work per slot/push generation; no work after the client has
   observed a release; fakes only after bounded retries and marked consumed),
   would find holes in minutes instead of supervised cycles. *Helps now:* the
   residual classes are exactly invariant violations. *End-to-end:* a checked
   model of the bridge's safety contract is reusable for GR forwarding and
   future workloads. *Status:* not in use; the simulator workstream is
   firmware-focused and this would be its host-side sibling.

3. **Structured host tracing instead of printk floods.** Pump decisions are
   traced as text today; runs have produced hundreds of MB of kernel log, slow
   to collect and hard to order. ftrace trace events (or `trace_printk`) with a
   binary ring and a per-run timeline, plus eBPF/bpftrace kprobes on the
   service functions for latency histograms and stack traces without rebuilds,
   would give ordered evidence at low overhead. *Helps now:* the residual bugs
   are ordering bugs. *End-to-end:* a permanent low-overhead tracing surface
   for every future performance/porting question. *Status:* not in use on the
   host (guest kprobes are in use).

4. **Guest-memory forensics for the panic/corruption class.** The init panic
   has no identified writer. The QEMU gdbstub is already listening, so hardware
   watchpoints on the guest address mapping the corrupted page plus a
   `dump-guest-memory` at panic would name a CPU writer; a KVM dirty-log view
   would attribute writes per guest frame; a diagnostic guest kernel with
   KASAN/KFENCE/slub_debug (product guests stay stock) would catch a
   guest-software wild write; and because device DMA bypasses CPU watchpoints,
   host-side checks on every module/bridge write to guest page-table frames are
   the complement. *Helps now:* converts an unexplained ~1/10 flake into a
   located bug. *End-to-end:* guest-memory integrity is a prerequisite for
   multi-tenancy/isolation and for trusting any physical-backend result.
   *Status:* named as a next step but not executed.

5. **Physical GR wall: runtime metadata, a golden reference, static-analysis
   throughput.** Three independent moves: (a) snapshot the runtime-inflated
   logging metadata from a live boot to name the rec-677 soft-0x40 message (the
   format text is not in the shipped image); (b) use a host RM client as a
   golden reference - the userspace oracle showed the engine-context controls
   are not reachable from userspace, so a kernel-side RM client is the plausible
   path to run the real promote/allocate sequence and diff shapes against our
   ladder; (c) restore Ghidra headless scripting (batch decompile and xrefs) or
   use an alternate static-analysis engine for targeted "which check returns
   0x40" queries - the promote path has multi-KB functions that are impractical
   to read by hand. *Helps now:* each shortens the GR commit investigation.
   *End-to-end:* GR execution is the remaining gate between the host-bridge
   acceptance and real guest compute on the GPU. *Status:* (a) identified, not
   done; (b) oracle exists, userspace route proven blocked; (c) headless
   scripting currently unavailable.

6. **Cut the supervised-cycle cost.** A wedged GSP boot currently ends in a
   supervised reboot, which caps experiment throughput. The tree already has a
   WPR2-clear utility (BAR0 MMIO) and a designed fail-safe; extending the
   supervised recovery path to use them, or restarting only the GSP boot ladder
   instead of the host, would multiply cycles per hour. *Helps now:* every
   residual-class fix and every GR hypothesis gets more attempts. *End-to-end:*
   shortens the critical path to physical GR proof and to multi-version/
   multi-device porting. *Status:* utilities exist; not part of the routine
   recovery flow.

7. **Concurrency and robustness checks on the host module.** KCSAN (data
   races), lockdep (the stuck-daemon class seen after the service thread oops),
   KFENCE (the slot-reuse use-after-free class), and sparse/smatch over the
   large service file would catch hazard classes before they surface as oopses
   in supervised runs. *Helps now:* the module has had both a use-after-free
   and a lock-hold failure. *End-to-end:* hardening needed for long-running
   multi-VM operation. *Status:* not in use.

8. **Wire the existing analysis tools into the loop.** The failure classifier
   and guest-init monitor exist; running them automatically per cycle and
   tracking acceptance rates and hazard-branch coverage per commit would turn
   the campaign into a regression gate and make sure the once-gate/fake/epoch
   paths are exercised deliberately rather than by luck. *Helps now:* rates are
   currently hand-tallied. *End-to-end:* the acceptance suite becomes CI for
   future workloads and versions. *Status:* tools exist; not automated.

## Simulator workstream (risc-v-gsp-rm-debugger)

Development-only tooling for simulating and inspecting GSP firmware runtime
memory; never shipped, never a guest dependency, no GPU/mdev/kernel-module
touch. Status 2026-10-03:

- **S1 device model + boot ladder:** the real 570.144 image boots natively to
  rung **`B2`** (relocation copy; 14,682 instructions, 0 unknown MMIO, 2-run
  determinism), two rungs past the QEMU first fault; `B3/B4` (message loop)
  are the targets. Docs: `debug/risc-v-gsp-rm-vm/docs/35` (design, Phase S/G)
  and `36` (device model, `B0`-`B2`).
- **Evaluation harness:** `harness/sim_qemu_line.py` runs the simulator-vs-QEMU
  A/B on frozen thresholds; verdict **`above`** on the S1 path (docs/37).
- **One-command triage:** `./risc-v-gsp-rm-debugger.sh triage` (or
  `python3 harness/triage.py --firmware <new> --out dumps/triage`) chains
  identity/probe/native-boot/A-B/version-diff into one report (docs/40).
- **Tests:** **290 collected on 2026-10-03** (`make test` in the tool
  directory; audit baseline 155; docs/00 §Status, docs/27).
- **Docs index:** `debug/risc-v-gsp-rm-vm/docs/00-OVERVIEW.md` + README
  document map (docs 30-40, one line each).

## Mission

Run **unmodified NVIDIA guest drivers** in VMs with full GPU functionality
(CUDA, graphics, video, AI/ML) on consumer/data-center GPUs without
proprietary GRID licenses - via host-side GSP emulation in
`vgsp.ko`. The guest stays stock: no guest patches, no guest-side
Open-IOV code.

Architecture stance: *emulate the interface, pass the work through to real
hardware, never patch anyone.* The control plane is emulated; the work is
meant to execute on the physical GPU.

## Milestone ladder (this snapshot)

| Milestone | Status |
|---|---|
| GSP boot handshake, GSP-RM message queues/RPC, BAR/PCI/MSI-X emulation | ✅ |
| Stock 570.144 guest driver probe / `RmInitAdapter` | ✅ |
| `nvidia-smi -L` enumerates the emulated TU104 | ✅ |
| CUDA userspace: `cuInit`, `cuDeviceGetCount`, `cuDeviceGet` | ✅ |
| `cuCtxCreate` returns | ✅ (the whole smoke test now completes) |
| `cuMemAlloc` + `cuMemcpy` roundtrip (`ALL OK` in the smoke test) | ✅ payload roundtrip verified 64/64 in the guest |
| Full `nvidia-smi` output / kernel launch | 🟡 the static runtime initializes end-to-end with **real releases**; a full `nvidia-smi` (per-process/utilization) remains unverified |
| CUDA kernel execution (`vectorAdd`) | ✅ **Guest CUDA executes on the physical GR engine (host bridge disabled, since 2026-10-14):** `victory_mail` `VADD bad=0` + `STATUS OK` and `vecadd_loop` 100 launches PASS; matmul/transformer green after the 2026-10-20 boot-lottery fix (`c72f8948`). Remaining red class: the D2H-stage data classes (release-discipline fixes staged); launch-latency robustness; then battery/soak/multi-tenant breadth. |
| Graphics execution - OpenGL/X on the emulated vGPU | 🟡 the production display/GL stack now runs: nvidia-modeset/NvKms register (`/dev/dri/card0`, `renderD128`, `fb0`; `nvidia-smi -L`), X settles, `glxinfo` reports 4.6.0 (NVIDIA, direct rendering), GZDoom obtains a real GL context, and the direct-GL GR/CE channels submit (`beef0100/0101/0102`); the UVM channel-pool, GR release-deferral and CE USERD walls are closed. **No rendered frame yet:** the remaining gate is the X RM ioctl/GLX completion (`_nv018351rm`) plus the client kick-slot word; fullscreen GZDoom's mode set still wedges X, so the campaign uses a settled X + windowed GZDoom. Ladder position: between M-GL1 and M-GL2. |
| Vulkan on the emulated vGPU | 🟡 the guest pipeline renders end-to-end but black; the inline-to-memory upload arm is the named gap; the SESSION 143 fence/completion regression is still open. |
| Video | 🟡 R18 CUDA-animation video on the emulated vGPU (60/60 frames, exact vs CPU math); two two-VM GZDoom videos (the GPU-accelerated one is the labelled virtio-gpu/virgl path, not the emulated vGPU); the two-VM GPU-accelerated GZDoom video on the emulated vGPU is not yet produced. |
| Faults, multi-version, Windows, migration, multi-tenancy, performance | ❌ |

Test status is tracked with the CUDA driver-API smoke test
([`tools/test/cuda_drv_test.c`](tools/test/cuda_drv_test.c)): it exercises
`cuInit -> cuDeviceGetCount/Get -> cuCtxCreate -> cuMemAlloc -> cuMemcpyHtoD/
DtoH -> cuMemFree -> cuCtxDestroy` and prints `ALL OK` only when the whole
chain succeeds.

## Milestone index (granular IDs; full detail in the milestone log below)

| ID | Milestone | When | State |
|---|---|---|---|
| MS-20261020-01 | Boot lottery root-caused and fixed (status-queue SWAP_RX cursor); guest CUDA kernels green end-to-end | 2026-10-20 ~03:00-05:30 | `c72f8948`; mail `VADD n=32768 bad=0` + matmul `n=256 bad=0` + transformer `dh=256 bad=0`/`FFN4 4 layers bad=0` all `STATUS OK` on fresh boots; per-client unregister/flush restored; remaining: large-buffer class (staging race, smiley/streams2, hang vs un-targeted pin stream), then battery/soak/two-guest/multi-mdev/VRAM |
| MS-20261005-05 | Mode-23 root-caused to the missing GR-instance init (H-GI); golden replay first iteration | 2026-10-05 15:35-15:55 | V5+srvctx 0x1f (hVirt needs KMD/V6); V6+client-managed reaches `0x5b00d2c` -> 0x40 at `pEngCtx->pMemDesc == NULL`; goldens create only in the host client (`PF_KERNEL_ONLY`); `grgold22/23` clean, PB step client-local (0x22), bare `TURING_A` alloc insufficient; next: full FWCLIENT construct; FLR recovery banked after the reb2 RmInitAdapter incident |
| MS-20261005-04 | GR rung 2: ctx-query ABI fixed, commit chain decompiled, mode 23 soft-stop | 2026-10-05 13:00-14:48 | `GR_GET_CTX_BUFFER_INFO` fixed (80 B entry, params 5136; 8 buffers); VA-only promote blocked by the server-booked `vaList` (`vaListSetManaged` -> 0x40), `EVICT_CTX` no-op, external-VAS promote wedge (reboot), V6 dead end (`TURING_COMPUTE_A` -5); mode 23 (`hVirtMemory` + FBMEM memdesc) built (`3bf3e2b2...`, uncommitted) and run twice: `PROMOTE_CTX hVirtMemory status=0x1f`, clean release, no wedge; next mode 24 (`GPU_INITIALIZE_CTX` + mode 23) |
| MS-20261005-03 | Per-type emulated VRAM (1.0) validated live | 2026-10-05 ~13:05 | `c527727a`; `nvidia-vgpu-turing` = 512M/max 2, `nvidia-vgpu-turing-1g` = 1024M; guest sees ~347 MiB free of the 512 MiB FB; `reb1` acceptance failed on the known UVM-channel stall class (no Xid, clean teardown) |
| MS-20261005-02 | GR promote wall crossed on the shared-VAS+srvctx path; new wall = GR ctxsw fault after push fetch | 2026-10-05 ~12:16 | srvctx registry (`RMSetClientRMAllocatedCtxBuffer=0`, `RMSplitVasMgmtServerClientRm=0`) + V5 + mode 17 + client page-table install/cache flush; stage 3 completes (`hGr`, clean release, no wedge); stage 4 fetches (`GPGet=1`) but GR faults during ctxsw (`ROBUST_CHANNEL_GR_FAULT_DURING_CTXSW`), no release, `-110`; 10 clean cycles |
| MS-20261005-01 | Hardening the accepted no-claim path (hazard classes closed; rates up) | 2026-10-05 overnight | per-op once bitmap + epoch/content-hash gate + grace 15 s (`b645cf6b`, `3b094c2d`, `c3cd4631`); first-attempt 86% -> ~94-95%; fakes/run 3.39 -> 0.61; hold-all-unreadable/25 s experiment committed (`4115f1dd`, module `e7ff3bf7`), campaign `239..262` validating (`239-242` green; `241a`/`243a` infra retries; `243b` live) |
| MS-20261004-04 | **First green end-to-end guest CUDA acceptance** | 2026-10-04 ~16:20 | `noclaim38/39/40` `MAIL` + `VADD n=1048576 bad=0 checksum=392344090.500000` + `STATUS OK`, deterministic, committed `cf6ff542`; 14/15 green in the repeat campaign |
| MS-20261004-01 | No-claim bridge reaches the guest `vectorAdd` launch | 2026-10-04 ~14:45 | guest-truth pins + DtoH mail read-back fix + FB 512 MiB; `cudaMalloc` unblocked; no `STATUS OK` yet |
| MS-20261004-02 | Latent bridge pending-slot oops found, fixed; reboot | 2026-10-04 ~14:45-15:00 | `cubb_pend_release` slot reuse -> NULL deref; fixed `85539844...`; approved reboot restored the GPU |
| MS-20261004-03 | Post-reboot acceptance run blocked by guest boot panic | 2026-10-04 15:03 | `noclaim32` `accepted: 0`, clean teardown; fixed module's deep path unverified |
| MS-20261003-01 | Guest reaches first `cudaMalloc`; emulation pipeline live | 2026-10-03 ~06:10 | 101+ GR pushes, 219 GR releases, ~165k publishes, 88 forwarded works; hang in UVM tracker pool-sem VA->PA |
| MS-20261003-02 | Hardware incident (Xid 140) + reboot recovery | 2026-10-03 13:47 / ~20:11 | no-claim BAR2 exposure faulted the GPU; reboot restored it; fix in flight |
| MS-20261003-03 | Large-push parser wall fixed; UVM fully engaged | 2026-10-03 ~00:10 | `NON_INC` count>64 / zero-padding parser fix; `verify_ok=62` forwarded guest copies |
| MS-20261002-01 | First real guest CUDA program vs the physical backend | 2026-10-02 ~22:01 | device props enumerated; stalls in first alloc/UVM; clean teardown |
| MS-20261002-02 | GR promote-side wall root-caused; current wall shared-mgmt GR alloc | 2026-10-02 ~17:35 | default-off change; server wedge on `TURING_COMPUTE_A`; fail-safe held |
| MS-20261002-03 | Guest-submission relay + fault relay (P6c) | 2026-10-02 07:43-08:07 | landed default-off; `relays=64`; one data-mismatch under triage |
| MS-20261002-04 | Host GR ladder (H1) opened | 2026-10-02 08:29 | GR0 channel + compute object; first submit `CTXNOTVALID` |
| MS-20261002-05 | risc-v-gsp-rm-debugger status (tool) | 2026-10-02 08:36 | superseded 2026-10-03: see the Simulator workstream section |
| MS-20261002-06 | P6a trigger-path fix | 2026-10-02 07:10 | guest G2H/W2G copy green; PTE self-test green |
| MS-20261002-07 | P6b wave 2 (hardware-primary copies) | 2026-10-02 | `copy_skipped=119`; queued guest copies 100/100 verified |
| MS-20261002-08 | P6b wave 1 (guest CE forwarding) | 2026-10-02 | `req=42 ok=42 verify_ok=42`; 512-pair scratch-pool rule |
| MS-20261002-09 | P6a guest-page DMA proven on the physical engine | 2026-10-02 | G2H + W2G 4 KiB with semaphore; guest observed the write |
| MS-20261002-10 | P6 guest-memory first attempts | 2026-10-02 ~02:42 | resolved by P6a |
| MS-20261002-11 | P5 wave 1 guest-submission shadow execution | 2026-10-02 ~02:00 | 514 real CE copies; 194 coalesced drops |
| MS-20261002-12 | P3 read-only control forwarding | 2026-10-02 01:33 | `ok=22 fallback=2 timeout=0`; smoke green |
| MS-20261002-13 | P2 guest-facing identity overlay | 2026-10-02 01:20 | live Product Name A/B (overlay 4x/0) |
| MS-20261002-14 | G0 freeze-fix bundle validated live | 2026-10-02 ~00:57 | 2/2 green cycles; committed `56766b2` |
| MS-20261002-15 | P1 mdev-owned lifecycle (fail-open) | 2026-10-02 ~00:58 | retested after G0; no freeze |
| MS-20261001-01 | Guest-wiring rung opened (P1) | 2026-10-01 22:00 | backend-session API inert; baseline re-verified |
| MS-20261001-02 | Submission rung: real CE copy on the physical engine | 2026-10-01 17:24-21:05 | `REAL COPY OK`; clean release each cycle |
| MS-20261001-03 | GSP-RM serves the static-config RPC | 2026-10-01 16:45 | `rpc_result=0`; 1656-byte config; graceful unload |
| MS-20261001-04 | Driver-API baseline re-verified green | 2026-10-01 14:20 | `ALL OK` 64/64; `faked=0 miss=0 stale=0` |
| MS-20261001-05 | First real GSP boot + live GSP-RM session | 2026-10-01 | WPR2 up; RISC-V active; first event `0x1002` |
| MS-LEGACY-01..06 | Emulation-campaign milestones (pre-2026-10-01) | 2026-09-26..09-30 | details in the milestone log/archive below |

## Milestone log - current frontier and recent milestones (granular IDs in each entry)

- `MS-20261020-01` **Boot lottery root-caused and fixed (status-queue SWAP_RX
  cursor); guest CUDA kernels green end-to-end on fresh boots (2026-10-20
  ~03:00-05:30).** The user's exact repro (`victory_mail` `STATUS FAIL`,
  `victory_matmul` freeze) was reproduced as a poisoned boot: the guest RM
  logged `GspMsgQueueReceiveStatus: Bad sequence number` and every RPC failed
  (`0x25`) from the first client's `cudaMalloc` ("device busy or unavailable")
  onward. Root cause: under `MSGQ_FLAGS_SWAP_RX` the driver's status readPtr
  lives in the command queue's RX header (the driver's swap-mode semantics),
  while the status queue's own RX header is the mirror the emulation publishes
  (its own command-queue read position); the status free-space check read the
  mirror, so with the guest mid-drain the ring was declared full and replies
  were written over unread records. Fix (`c72f8948`): read the peer
  consumption cursor from the command queue's RX header. Verified on fresh
  boots: `victory_mail` (`VADD n=32768 bad=0`), `victory_matmul` (`n=256
  bad=0`) and a transformer kernel (`dh=256 bad=0`, `FFN4 layers=4 bad=0`)
  all green with `STATUS OK`; per-client channel unregister + session flush
  restored (1 unregister in the poisoned boot vs 79 after). Remaining
  frontier: the large-buffer class (`vector_add` cold-run staging race,
  `smiley`, `streams2`, `memcpy_roundtrip`/`vecadd_loop` hang correlated with
  an un-targeted injected-pin stream), then boot-lottery re-measure, full
  battery + soak, two guests, multi-mdev, VRAM sizes. Evidence:
  `backups/evidence-20261002-victory/` cycles r330-r335; demo VM live in
  tmux session 0 (SSH to the guest, three green kernels).
- `MS-20261005-05` **Mode-23 root-caused to the missing GR-instance init (H-GI);
  golden replay first iteration (2026-10-05 15:35-15:55).** The mode-23
  hVirtMemory+FBMEM runs were dissected: `grv23` (V5+shared+srvctx) returns
  `0x1f` because the hVirt branch requires the KMD/V6 channel; `grv23v6`
  (V6+external+client-managed) returns `0x40` but **reaches the per-buffer
  commit `0x5b00d2c`** and dies at its hard `pEngCtx->pMemDesc == NULL` gate
  (`0x5b01210` from `0x5b00dd8`) because the server never installed a MAIN
  memdesc on the skip-ctxbuffer channel (modes 10/11/14/15/16/18/22 instead
  die earlier at `0x52a94f8`, gated by graphics-context `+0x135`). Source
  root cause: the GR-instance/golden-image initialization
  (`kgraphicsCreateGoldenImageChannel`) runs only in the host client
  (`PF_KERNEL_ONLY`, `kfifoStatePostLoad_GM107`); GSP-RM does not run it and
  no CTRL/RPC triggers it. First replay iteration: `grgold22` (golden VAS
  alloc green; PB `NV01_MEMORY_SYSTEM` physical rejected `rpc_result=0x22` -
  client-local on GSP) and `grgold23` (best-effort replay; `TURING_A` 0xc597
  alloc on the ladder channel status 0, but NOCAT byte-identical to grs22 -
  a bare class alloc does not initialize the instance). Named next step: the
  full FWCLIENT client-managed construct (client MAIN/PATCH/PM/global allocs
  + channel-VAS mapping + the reference promote set). Both cycles clean, GPU
  green. Also in this window: the `reb2` no-claim run left `RmInitAdapter
  failed! (0x62:0x65:2522)` (no Xid); an NVIDIA-unbound PCI FLR recovered it
  in-session - **no reboot needed** - a new banked recovery capability.
  Evidence: `backups/evidence-20261002-gr/*-grgold22/23*`,
  `backups/evidence-20261002-victory/run-noclaim-reb2.log`.
- `MS-20261005-04` **GR rung 2: the commit chain is decompiled and the promote
  shape space is closed to one remaining form (2026-10-05 13:00-14:48).** After
  stage 3 first completed on the shared-VAS+srvctx path, the campaign ran six
  supervised cycles (`grctx1-6`) that (1) fixed the `GR_GET_CTX_BUFFER_INFO`
  ABI - the entry is 80 B (uuid at 60, flags 56), `paramSize=5136`; the query
  now returns the server's 8 context buffers (MAIN `0x133000` FBMEM, PATCH
  `0x5000`, plus type 3/4/5/6/10/11) with status 0; (2) decompiled the real
  promote commit chain (`PROMOTE_CTX` handler `0x526a530` -> engine-class
  commit `0x5350078` -> per-entry `0x5290a48` -> per-buffer commit
  `0x5b00d2c` -> engine-ctx memdesc install `0x514cab8` -> record/instance/
  RAMFC/engine HAL, the `channelCommitEngineContext_HAL` analogue); (3)
  proved the UVM-shape VA-only promote returns 0x40 at
  `vaListSetManaged(NV_FALSE)` (`0x52915e8`) because the server pre-books
  MAIN in the engine-ctx `vaList` when it manages the ctx buffers, and
  `EVICT_CTX` does not release that booking; PA-only entries are accepted
  (status 0) but never take the commit branch, so RAMFC stays zero and no
  engine-context pointer appears. The external-VAS VA-promote variant
  wedged GSP-RM (`-110`, WPR2 up) and needed an operator reboot (the exact
  shape must not be repeated). Post-reboot: V6 (`SKIP_CTXBUFFER_ALLOC`) is a
  dead end (the `TURING_COMPUTE_A` construct fails -5 without a ctx
  memdesc), and the registry semantics were resolved from source (default =
  client-managed; `srvctx=1` = server-managed). The one remaining shape is
  the `hVirtMemory` no-entry promote with a physical FBMEM client memdesc
  (mode 23), which bypasses the booked `vaList`; it was implemented
  (uncommitted, module `3bf3e2b2...`) and run twice (`grv23` V5+srvctx and
  `grv23v6`): `PROMOTE_CTX hVirtMemory ... status=0x1f` at stage 3, a
  soft-stop before BIND, clean release each time, no wedge, `nvidia-smi`
  green. Next: mode 24 = `GPU_INITIALIZE_CTX` with the same FBMEM handle,
  then the mode-23 promote. Evidence:
  `backups/evidence-20261005-grctx/` (`REPORT-GR-PROMOTE-COMMIT.md` +
  Addendum A, `REPORT-GR-CTX-SOURCE.md`, `REPORT-GR-EVIDENCE-DECODE.md`,
  `REPORT-GR-FORWARDING-DESIGN.md`), `backups/evidence-20261002-gr/
  gr-run-grctx{1..6}.log`, `gr-run-grv23.log`, `gr-run-grv23v6.log`.
- `MS-20261005-03` **Per-type emulated VRAM (1.0) validated live (2026-10-05
  ~13:05).** The per-mdev emulated-VRAM fix (`c527727a`) resolves the earlier
  multi-size regression (a `sysfs_name` prefix strip plus a non-canonical FB
  encoder): `nvidia-vgpu-turing` reports `framebuffer=512M`,
  `max_instance=2`, and the new `nvidia-vgpu-turing-1g`
  `framebuffer=1024M`; a guest on the 512 MiB type boots to `DEVICE NVIDIA
  GeForce RTX 2080 SUPER cc=7.5 sm=48` with ~347 MiB free FB. The follow-up
  no-claim acceptance run (`reb1`) then hit the known emulation-front stall
  class (`held=4300 starved=1 ring_auto=6 nomap=4300 faked=0`, the client
  stuck after `DEVICE`), explicitly not a VRAM regression: zero Xid, clean
  teardown, `nvidia-smi` green. The no-claim campaign stays demoted per the
  2026-10-05 directive; multi-mdev (two available instances) is parked.
- `MS-20261005-02` **GR promote wall crossed on the shared-management path
  (2026-10-05 ~12:00).** The untested GR-ladder combination - shared-management
  VAS, the srvctx pre-boot registry (`RMSetClientRMAllocatedCtxBuffer=0`),
  a V5 (non-skip) channel and no client promote - gets past the promote wall
  with **no wedge**: the `TURING_COMPUTE_A` compute-object alloc succeeds (the
  earlier shared-VAS assert storm does not recur), BIND/schedule/token are
  accepted, and the ladder completes stage 3 for the first time (`hGr`
  allocated; clean releases; WPR2 down; device rebound). Two further
  requirements were source-confirmed and implemented: on a shared VAS the
  server owns the lower page tables, so the client must send
  `MAP_MEMORY_DMA` for the ladder buffers, and GSP-RM only serves that RPC
  when the srvctx registry also sets `RMSplitVasMgmtServerClientRm=0`. **Update
  ~12:16:** the stage-4 frontier moved - with a client page-table install
  (`UPDATE_PDE_2`) plus a cache flush/PT refill, the GR PBDMA now fetches the
  submitted push (`GPGet=1`), but the GR engine faults during context switch
  (`ROBUST_CHANNEL_GR_FAULT_DURING_CTXSW`), so no release lands (`-110`). All
  ladder cycles released the device cleanly (no reboot, no Xid, pstore empty);
  the fixes are now committed (`79d5b65e`).
- `MS-20261005-01` **Hardening the accepted no-claim path (2026-10-05
  overnight).** Three kernel-side fixes closed the replay/fake hazard classes
  after the first acceptance: (1) a held-entry retry must not re-run completed
  ops - per-slot executed-op bitmap plus a complete flag, persisted in the
  snapshot (`b645cf6b`); (2) a slot consumed by a grace fake is epoch-marked so
  its work can never run later against a refilled staging buffer, and the
  once gate gained an FNV content witness so a rewritten push is treated as
  new (`3b094c2d`); (3) the CE pending-entry grace widened 8 s -> 15 s so a
  copy's first run precedes its fallback release (`c3cd4631`). Measured:
  first-attempt acceptance 86% -> ~94-95% across campaigns, fakes/run
  3.39 -> 0.61. Two further experiments were tested and reverted (a
  defer-the-release branch missed the late-first-decode path); a third (hold
  every unreadable CE entry, delete the silent pre-rescue fake, 25 s grace) is
  now committed (`4115f1dd`, module `e7ff3bf7`) and under live validation
  (campaign `239..262`; `239-242` green, the only failures being harness pushes
  at `241a`/`243a`, retried; `243b` live at the 10:38 check).
  Residual classes: late-decode corruption (~3-5%), early UVM channel-manager
  stall (~5-10%), guest init panic (~1/10, retried).
- `MS-20261004-04` **First green end-to-end guest CUDA acceptance (2026-10-04
  ~16:20).** After `noclaim32` (guest double-fault) and `noclaim33` (vadd data
  corrupt), two data-path defects were root-caused with bounded
  instrumentation and fixed: (1) a replayed GPFIFO entry re-executed its CE
  copies - the pump rewinds `last_get` on each injected-translation batch and
  the replay suppression missed some, so a replayed multi-MB HtoD re-copied a
  staging buffer the client had already refilled; fixed with per-slot
  raw-entry identity so a matching replay re-applies releases but never
  re-runs operations; (2) `svc_copy` copied a multi-page virtual operand
  linearly from its first page while client staging ranges are split; fixed
  with page-granular re-resolution for virtual operands. Then `noclaim38`
  reported `INCHECK/OUTCHECK bad=0` and the guest printed
  `VADD n=1048576 bad=0 checksum=392344090.500000` -> `STATUS OK`;
  `noclaim39/40` repeated green on the same module (`582bf1da...`) with
  identical hashes. A repeat-run stability campaign since is at 14 of 15 green
  (one guest-side flake failure). The vadd executes through the host CUDA
  bridge daemon; forwarding guest engine work to the physical GPU remains the
  backend wall.
- `MS-20261004-01` **The no-claim bridge reaches the guest `vectorAdd` launch
  (2026-10-04 ~14:45).** The emulation-only campaign fixed three defects in one
  window: the guest-truth UVM kernel probes were never installed, so the
  GPU-only pool/push-buffer translations fell back to content heuristics (with
  the probes the pushes decode with no fakes and the bridge completes); the QMD
  accumulator's address window swallowed the copy-class DtoH operands, so the
  read-back never ran; and at 256 MiB the guest had too little free FB. After
  the fixes the guest prints its full acceptance string, the DtoH mail read-back
  works, `cudaMalloc` is unblocked by a 512 MiB emulated FB, and the client
  reaches the `vadd` launch (`grid=4096,1,1 ... n=1048576`). Not yet green: no
  `STATUS OK`/`bad=0` captured.
- `MS-20261004-02` **Latent bridge pending-slot defect found, fixed, and reboot
  (2026-10-04 ~14:45-15:00).** A freed bridge pending slot was reused with a
  stale `have_done`/`done_out_len`, so the next pass copied from a NULL blob and
  dereferenced NULL in the sema service; the fix clears the done flags on release
  and on staging plus a defensive guard. The oops had killed the service thread
  holding its lock, so `rmmod` failed and an approved reboot (~15:00) restored the
  host; the GPU is healthy and `nvidia-smi -L` is green.
- `MS-20261004-03` **Post-reboot acceptance run blocked by a guest boot panic
  (2026-10-04 15:03).** The first post-reboot no-claim run (`noclaim32`) loaded
  the fixed module, created an mdev and booted the guest, but the guest kernel
  panicked ~11 s into boot (a NULL-in-interrupt/swap class), so the client could
  not be pushed (`accepted: 0`). Teardown was clean (`rmmod rc=0`, nvidia
  rebound, pstore empty); the fixed module's deep launch/vadd path is still
  unexercised.
- `MS-20261003-01` **The emulation pipeline is live and the guest reaches its first `cudaMalloc`
  (2026-10-03 ~00:10-06:10).** The method-stream parser that could never
  validate UVM's large page-table pushes (`NON_INC` methods with count > 64,
  pushes with leading zero padding) was fixed; UVM is now fully engaged
  (11,867 pushes in ~10 s, `walks=124/178`, 62 guest copies forwarded to the
  physical GPU with `verify_ok=62`). The victory wave then decoded 101+ GR
  pushes, 219 GR releases and ~165k completion-counter publishes, auto-pinned
  all 20 GR rings, and verified 88 forwarded works. The first `cudaMalloc`
  now proceeds further but hangs on the UVM page-table tracker: the pool
  semaphore at GPU-only VA `0x121000000` has no CPU pagemap, so the host
  resolves a different physical address across runs and the guest never
  observes the releases. Immediate blocker: authoritative GPU-only VA->PA.
- `MS-20261003-02` **Hardware incident and recovery (2026-10-03).** The first
  emulation-only (no-claim) acceptance run had the module map real GPU BAR2
  PFNs to the guest while the host driver owned the device; this triggered an
  uncorrectable ECC Xid and persistent `RmInitAdapter` failure that survived a
  full driver reload. The host was recovered by a reboot (~20:11):
  `nvidia-smi -L` green, device bound and healthy, no Xid this boot. The
  no-claim BAR2 shadow fix is in flight and gates further no-claim runs.
- `MS-20261003-03` **Large-push parser wall fixed (2026-10-03 ~00:10).** The
  parser rejected `NON_INC` method streams over 64 methods and pushes with
  leading zero padding, so no rescue could validate UVM's page-table pushes;
  after the fix UVM's page-table pushes execute and the guest advances past
  the previous registration stall. This is the enabling fix for
  `MS-20261003-01`.
- `MS-20261002-01` **First real guest CUDA program exercised against the physical backend
  (2026-10-02 ~22:01).** A fresh supervised module-owned cycle (claim + full
  GSP-RM boot + guest RAM + hardware-primary work forwarding) booted the real
  server (`stage 3e complete`, init event `0x1001`, `rpc_result=0` in ~952 ms),
  the host ladder ran its `REAL COPY OK`, and the guest enumerated
  `NVIDIA GeForce RTX 2080 SUPER`. The static-runtime victory program
  (`tools/cuda-ab/victory_mail.cu`) was pushed and started: it printed
  `DEVICE ... cc=7.5 sm=48 mem=134152192`, so device-property enumeration now
  returns in the guest, then stalled in its first device allocation / UVM
  channel path before any kernel executed (only a handful of forwarded ops
  reached the host, `work_guest req=3 ok=3`). Teardown was clean (QEMU stopped,
  mdev removed, protected region down, host driver healthy, pstore empty). This
  is the first time a real CUDA program ran that far in the guest against the
  real backend; it is not yet a green execution.
- `MS-20261002-02` **GR context campaign: the promote-side wall is root-caused; the current
  wall is the shared-management GR object alloc (2026-10-02 ~17:35).** The
  long-running context-promote wall was the ladder's virtual address space
  being allocated as *externally owned* (the client owns page tables, VA
  bookings and engine-context commitment), so the server skipped the
  engine-context commit and asserted when a promote VA had never been booked.
  Switching the ladder's address space to *shared management* with a
  UVM-sized (128 TB) range is a default-off change now in the working tree; it
  gets past the promote wall entirely - the shared space is accepted and a
  kernel-managed channel allocates (both firsts on this path) - but the next
  resource-manager call, the `TURING_COMPUTE_A` compute-object alloc, then
  stops replying and wedges the server (no reply; the fail-safe holds the
  protected region). The same alloc wedges on both the kernel-managed and the
  normal channel variants, so the gate is the server-internal
  context/global-buffer mapping under shared management, not the channel kind
  or the promote shape. Since then three more supervised cycles (modes 20, 21
  and 22, module `1c69c03b…`) closed out the client-promote shape space on the
  default external VAS: every kernel-managed-channel variant - single MAIN,
  VA-only, bare VA+size, `hVirtMemory`, and `GPU_INITIALIZE_CTX` followed by
  `hVirtMemory` - returns the same soft `NV_ERR_INVALID_STATE` (0x40) with a
  clean release each time; adding the initialize step does not move it. The
  five-element engine-class table decode and the Ghidra headless helper
  scripts are recorded in the handoff (Addendum 25); the V5 path's commit
  assert `0x52a8b04` is a secondary failure after an earlier non-zero commit
  status. Current wall: commit the GR engine context and make the engine
  execute the submitted compute block. Next routes: name the soft-0x40 check
  in the commit helper, root-cause the V5 assert's first failure, or rehost
  the promote flow in risc-v-gsp-rm-debugger. All parameters remain default
  off; the software path is unchanged with them off. The guest-runnable
  victory client (`tools/cuda-ab/victory_mail.cu`, host-oracle green) has now
  run under the full physical-backed stack (front bullet above): the guest
  enumerates and reads device properties, then stalls in its first device
  allocation / UVM channel path before any kernel executes - the first green
  guest execution remains the immediate goal.
- `MS-20261002-03` **Guest-submission relay and fault relay landed, default off (P6c
  C0/C1/C3, 2026-10-02 07:43-08:07).** With `gsp_phys_relay=1` the physical
  engine authors the guest CE copy and the release semaphore: the
  engine-authored release was observed in the guest page (`relays=64`),
  releases are delivered exactly once (deferred hold), and the relay-on run
  stayed green (`requested=68 ok=67 fallback=9`, smoke `ALL OK` 64/64). A
  forced-unresolvable control proved the software fallback recovers every
  copy exactly once. One relayed copy of 68 released its semaphore but failed
  the host-side data compare; it was handled fail-closed (software apply) and
  the parameter stays default-off pending triage, with hardening now in
  place: retry-once, snapshot capture and relay counters. `gsp_phys_fault_relay=1`
  relays forwarded-engine faults to the guest channel notifier/event path; it
  delivered a real CE0 fault live (default off), and the auxiliary event post
  reported `no_event`. The software path is unchanged with all parameters off.
- `MS-20261002-04` **Host GR ladder (H1) opened and hit the GR context wall (2026-10-02
  08:29).** The host resource-manager ladder is now selectable to the compute
  engine (`gsp_phys_rmcall_engine=1`, default off) and brings up a GR0
  channel with a `TURING_COMPUTE_A` compute object on the live GSP-RM
  (`engine=GR0 hGr=0xcaf0002c`), but the first host GR semaphore push faults:
  the submit timed out (`-110`) with no release and the drained fault records
  read `CTXNOTVALID` - the external-VAS context was never committed. The
  copy-engine control run stayed green (`REAL COPY OK`), and both runs
  released latched and clean (protected region down, distribution driver
  rebound, exactly 5 power-domain locks, 0 rail cycles, same boot). The
  follow-up context-promote binding attempt wedged GSP-RM (host assert,
  fuse-locked WPR2) - see the top bullet. Current wall: commit the GR context
  and make the engine execute the submitted compute block. Next: host
  `vectorAdd`, then guest GR forwarding.
- `MS-20261002-05` **Experimental tooling: risc-v-gsp-rm-debugger (2026-10-02 08:36, in development).**
  `debug/risc-v-gsp-rm-vm/` boots GSP/uproc firmware in a RISC-V QEMU VM
  with a GDB stub and adds Frida-like runtime inspection, a scripting/plugin
  API and a Ghidra bridge for GSP-RM runtime-memory analysis and
  emulation-accuracy measurement. It is debug tooling only (no product code
  changes); the in-development notices were removed 2026-10-02 after the tool
  audit and value validation; see
  [`docs/05-operations/03-risc-v-gsp-rm-vm.md`](docs/05-operations/03-risc-v-gsp-rm-vm.md).
- `MS-20261002-06` **P6a trigger-path fix landed (2026-10-02 07:10).** The debug copy
  triggers now resolve the guest page host-physical address at trigger time
  through the fresh-scratch-line path, retiring the stale-PTE data-check
  failure (live: `GUEST G2H COPY OK`, `GUEST W2G COPY OK verify_ok=1`, PTE
  self-test and ladder `REAL COPY OK`, clean release). Forwarding was never
  affected (HPAs are resolved at submit time).
- `MS-20261002-07` **Guest CE copies are hardware-authored with verified data, with deferred
  exactly-once release (P6b waves 1.5 and 2, 2026-10-02, run p6w2d;
  superseded as a frontier by the P6c relay and H1 bullets above).** Wave
  1.5 (run p6w15), with `gsp_phys_work_defer_release=1` (plus
  `gsp_phys_work_forward=1 gsp_phys_guest_mem=1`): a forwarded guest push's
  releases are recorded and its GPFIFO entry is held until the hardware copy
  completes, then the service thread delivers the releases; the software copy
  still runs. Live: `engaged=75 applied=75 timeouts=0 canceled=0 overflow=0
  pending=0`, the CUDA driver-API smoke stayed green (`ALL OK` 64/64),
  releases exactly once, clean release. Wave 2, with
  `gsp_phys_work_hw_primary=1` added: the software copy is skipped for
  forwarded operations, so the physical engine authors the data and the guest
  reads it back correctly. Live: `copy_skipped=119`, queued
  guest copies `req=100 ok=100 verify_ok=100 verify_fail=0 fallback=0
  timeouts=0`, and the full CUDA smoke stayed green (`matched=64/64`,
  `ALL OK`). The 19 remaining skipped copies were software-authored inline
  fallbacks when the single forward slot was busy (`copy_soft=19
  copy_fail=0`), the designed fail-closed path; a separate run with the
  guest-RAM ranges unregistered (p6w2c) proved the fallback again
  (`copy_skipped=121`, recovered once each by the software copy,
  `copy_fail=0`, smoke still green). The software fallback therefore remains
  for any unqueued or failed copy. Residual: the P6a
  debug-trigger path pre-builds its page-table slots once during ladder stage
  3, and a guest page's host physical address can change between translations
  (observed `0x13a591000` then `0x3b8318000` for the same GPA); a runtime PTE
  update into an already-fetched 128-byte line is invisible, so the later
  write-direction trigger failed its data check. Forwarding is unaffected
  (HPAs are resolved at submit time); the follow-up is fresh scratch lines for
  the debug triggers (the forwarding path) or pinning the translated page. All
  parameters default off and the software path is unchanged with them off;
  release stayed latched in every run (distribution driver rebound, protected
  region down, exactly 5 power-domain locks held, 0 rail cycles, no reboot).
  Module sha256 `5fb5bfbe...`. **Next: P6c** (completion/fault relay, real
  guest page tables/channels, `vectorAdd`) plus the trigger-page pinning
  follow-up; the wave-1 forwarding bullet below is subsumed by this result.
  The trigger-path fix, the P6c relay/fault relay and the host GR ladder have
  since landed (bullets above); the relay data-mismatch triage and the GR
  execution wall are the open items.
- `MS-20261002-08` **Guest CE copies run on the physical engine with verified data (P6b wave 1,
  2026-10-02, run p6run13; superseded by the P6b wave-2 result above).**
  With `gsp_phys_work_forward=1 gsp_phys_guest_mem=1` during a full CUDA
  driver-API smoke, the sema service captures the first eligible copy per push
  from the software path's own resolved operands - both real push shapes (a
  physical emulated-VRAM
  destination plus a virtual source, and vice versa; a mix of sysmem guest RAM
  and emulated-VRAM shadow pages) - resolves each side to a host physical
  address (guest RAM through the QEMU shared-file page cache; shadow pages
  through the vmalloc-to-physical mapping of the emulated VRAM shadow), maps
  both sides onto fresh module-built GMMU scratch slots and submits a real
  copy-engine copy on the module-owned channel. Any miss falls back to the
  existing ladder-buffer shadow copy; the software pump stays authoritative.
  **PTE fetch-line rule (learned live):** the engine caches PTE fetches at
  128-byte granularity and there is no invalidate path, so a scratch copy
  pair consumes one whole 128-byte line (16 PTEs) from a pool of 16 zeroed
  page-table pages built before the first engine access: capacity 512 pairs
  per boot, and a line is never reused within a boot. **Live:** `req=42
  ok=42 verify_ok=42 verify_fail=0 fallback=0 resolve_fail=0
  pool_exhausted=0 refused=0` (503 ladder shadow copies also ran); the guest
  smoke stayed green (`matched=64/64`, `ALL OK`), the P6a guest-page read/write
  proof and the informational PTE self-test stayed green, and release stayed
  latched (distribution driver rebound, protected region down, exactly 5
  power-domain locks held, 0 rail cycles, no reboot). Shadow-mode limits: the
  software copy already applied the same bytes, so the hard evidence is
  acceptance of the translated-HPA submission, the semaphore release and the
  host-side data-consistency verification (`verify_ok`); a late hardware write
  can theoretically race guest reuse within the submit window. Module sha256
  `9d444908...`. **Next: P6b wave 2** (hardware-primary release relay), then
  **P6c** (real guest page tables/channels).
- `MS-20261002-09` **Guest-page DMA proven on the physical engine (P6a, 2026-10-02; superseded
  by the P6b wave-1 result above).** The
  IOMMU/DMA reachability known-unknown is closed on the reference host: the
  physical GPU's IOMMU group is an identity domain (all-RAM identity) and the
  mediated device registers as an emulated-IOMMU VFIO device, so its type-1
  container keeps guest DMA mappings privately and no kernel `iommu_domain`
  exists for guest GPAs - `iommu_iova_to_phys` cannot translate them. Guest
  RAM is instead a QEMU file-backed shared-memory region
  (`memory-backend-file,share=yes,prealloc=on` under `/dev/shm`); the module
  opens that file and translates GPA -> HPA through its page cache
  (`read_cache_page` + `page_to_phys` + `pfn_valid`, behind the active-mdev
  gate), under the new default-off `gsp_phys_guest_mem` parameter and
  write-only `gsp-phys-guest-ram` / `gsp-phys-guest-gpa` debugfs controls
  (the ladder trigger gained host->guest write, guest->host read and a
  fresh-slot PTE self-test). On the reference q35 4 GiB guest, GPA equals file
  offset below 4 GiB and offset = GPA - 0x80000000 above it (the 2 GiB 32-bit
  PCI hole). Channel page-table slots for the guest window are pre-built during
  ladder stage 3 before any engine access: a PTE written into a page-table line
  the GMMU had already walked was accepted but never completed, and no
  TLB-invalidate path exists yet. Live: the physical copy engine copied 4 KiB
  from a real guest RAM page into a module buffer (G2H) and back into the same
  page (W2G) with the semaphore released; the guest process observed the write
  in its own page; the driver-API smoke stayed GREEN `ALL OK` 64/64 and the
  informational PTE self-test passed. Release stayed latched as designed:
  distribution driver rebound, protected region down, exactly 5 power-domain
  locks intentionally held, 0 in-window rail cycles, no reboot. Module sha256
  `e1bce651...`. **Next: P6b** - forwarding guest submissions (page-directory
  shadowing, real guest channels, push forwarding) - landed afterwards
  (superseded by the P6b/P6c bullets above).
- `MS-20261002-10` **Guest-memory path (P6) first attempts (2026-10-02 ~02:42 onward; resolved
  by the P6a result above).** The
  rung puts guest memory into the real execution path: guest RAM is now a
  QEMU file-backed `pc.ram` region (`/dev/shm/vgpu-guest-ram`, 4096M,
  `share=yes`, `prealloc=on`) that the host module can map, under a new
  `gsp_phys_guest_mem` parameter plus guest-GPA and guest-RAM debugfs
  interfaces, with a small guest pagemap probe (`tools/test/gpage_test.c`)
  that publishes its own guest-physical address for a host-side
  guest-to-host / host-to-guest copy check. The full boot + RM ladder
  (`REAL COPY OK`) and the latched clean release remain green on every
  attempt, but the data path is not yet green: the first attempts exposed
  two concrete host-side defects - the guest physical address resolved to
  no host translation through the active mediated device's VFIO domain, and
  the guest-RAM file setup failed with EOVERFLOW because the host-side file
  open omitted the large-file flag on the 4 GiB shared-memory file (the
  latter was root-caused in-run). The P6 code was uncommitted at the time of
  that snapshot; the follow-up attempt resolved both defects (P6a result
  above).
- `MS-20261002-11` **Guest-submission shadow execution (P5 wave 1) landed and verified live
  (2026-10-02 ~02:00-02:20).** Under the new `gsp_phys_work_forward` parameter
  (bool, default off) the sema pump requests ONE shadow copy for each eligible
  CE push through a dedicated ordered workqueue (`gsp-phys-work`),
  coalescing/dropping requests while one is in flight; the work item runs the
  ladder channel's module-owned 4 KiB copy via the shared refactored
  `gsp_phys_backend_ce_copy_submit()` (rm lock only for clear+methods+GPFIFO+
  GP_PUT+doorbell, then a lock-free semaphore poll <=200 ms). The software
  release path remains authoritative and unchanged; refusals/timeouts/drops
  are counted; no guest memory or guest VA is touched in wave 1. Full guest
  smoke stayed GREEN `ALL OK` 64/64 while the shadow ran **514 real CE copies**
  on the physical engine (bytes=4096, elapsed 7-9 ms), with **194 requests
  dropped while one was in flight, 0 submit refusals, 0 copy timeouts**.
  Release ran latched as designed: rebound `nvidia` (rc=1), exactly 5 `power
  domain left LOCKED`, WPR2 down, 0 in-window rail cycles, host stable, no
  reboot. Module sha256 `83952506...`; code HEAD `82fc7a8` (`56766b2` carries
  the G0+P2/P3/P5-wave-1 code, `82fc7a8` the STATE-CURRENT/design-doc update).
  Ladder regression order: trigger 5 (adopt handles) -> trigger 3 (VAS/TSG/
  channel, variant V5 engine COPY0) -> trigger 4 (`REAL COPY OK`); trigger 4
  alone on a fresh session fails at stage 1 with `NV01_ROOT 0x23`, which is
  pre-existing expected behavior. **Next: P6** (guest page tables/memory into
  the real MMU so guest data itself executes on hardware; includes the
  IOMMU/DMA reachability known-unknown), with optional **P5 wave 2**
  (hardware-primary release relay with a non-applying decode mode; **subsumed**
  by P6b wave 2 + the P6c relay above); **P4**
  remains deferred.
- `MS-20261002-12` **Read-only control forwarding (P3) landed and verified live (2026-10-02
  01:33-01:45).** `GSP_RM_CONTROL` (fn76) forwards a whitelist of
  side-effect-free queries (`BUS_GET_PCI_BAR_INFO`, `BUS_GET_INFO_V2`,
  `FB_GET_INFO_V2`, `INTERNAL_GMMU_GET_STATIC_INFO`) from the live GSP-RM
  under the new `gsp_phys_ctrl_forward` parameter (bool, default off). The
  guest's emulated internal handles are translated to the snapshot's adopted
  server handles before the forward, and the server's echoed params become the
  guest reply; everything else falls back to the existing emulated handler
  (fail-open), counted as forwarded/fallback/timeout. A/B on the full guest
  smoke: forwarding ON stayed GREEN `ALL OK` 64/64 with counters ok=22
  fallback=2 timeout=0, zero reply-send failures and `nvidia-smi -q` working;
  OFF showed zero forward counters and a healthy guest. Release ran latched as
  designed: WPR2 down, exactly 5 power locks intentionally held, 0 in-window
  rail cycles, host stable, no reboot. Module sha256 `30dfd311...`. **P5 wave 1
  has since landed** (guest submissions shadow-executed on the physical copy
  engine; bullet above). **P4 is deliberately deferred**: the P2-P5
  plan itself states P5 wave 1 does not require it, and adopting real handles
  would change guest-visible handles and risk the currently green guest path.
  The P2/P3/P5-wave-1 bundles and the G0 freeze fix are now committed
  (`56766b2`, `82fc7a8`; HEAD `82fc7a8`).
- `MS-20261002-13` **Guest-facing identity wiring (P2) landed and verified live (2026-10-02
  01:20-01:45).** On a module-owned live GSP-RM session the emulation
  overlays the server's real static configuration identity into the
  guest-facing `GET_GSP_STATIC_INFO` reply under the new
  `gsp_phys_static_live` parameter (bool, default off): a bounded 2 s wait on
  the READY-time snapshot, fail-open; the snapshot cache is generation-keyed
  and invalidated on session changes. A/B on the full guest smoke: with the
  overlay ON the guest's `nvidia-smi -q` Product Name is `NVIDIA GeForce RTX
  2080 Super with Max-Q Design` (live; overlay applied 4x) and with it OFF it
  is `NVIDIA GeForce RTX 2080 SUPER` (overlay applied 0); the driver-API
  smoke stays GREEN `ALL OK` 64/64. FB geometry, masks, engine caps, PDE
  bases and handles remain emulated in P2. One overlay-OFF full run hit a
  pre-existing emulated-path flake (the guest wedged in `cuInit` with
  `rmapiControlCacheSet ... NV_ERR_INVALID_PARAMETER`; no host abort); a
  subsequent OFF quick run was green, so it is not a P2 regression and is
  being watched. Release ran latched as designed: WPR2 down, distribution
  driver rebound, exactly 5 power locks intentionally left held, 0 in-window
  rail cycles, host stable, no reboot. Module sha256 `69eac176...`. P3
  read-only control forwarding has since landed and verified live (bullet
  above). At that point guest work was not yet forwarded to the physical
  engine (the P6b/P6c forwarding results are above). The
  P2 bundle and the G0 freeze fix have since been committed (`56766b2`).
- `MS-20261002-14` **G0 fix bundle built after the P1 release-path freeze (2026-10-02 00:55).**
  The first P1 mdev-owned acceptance cycle ended in the known hard freeze
  (journal stops, pstore empty): the P1 release path ran outside the supervised
  D0 pre-lock window and the teardown restored `power/control=auto`, re-arming
  D3cold; the resume ladder ran 22:32:11-22:32:44 and the host froze at
  22:32:53. The same cycle's first async boot failed at FWSEC - the staging DMA
  never landed after an RTD3 rail cycle - yet the backend was marked READY. The
  G0 bundle: a new `gsp_phys_repower` parameter (default 0) makes the power
  unlock latch the D0/D3cold locks instead of releasing them; release gains a
  10 s post-rebind readiness gate; claim gains a 2 s D0 settle/verify before
  the unbind; READY is granted only when the boot proves a live RM session;
  FWSEC reads back the IMEM/DMEM staging before the kick; and the claim
  harness leaves the board latched by default (`--restore-power` opts out).
  Implemented, rebuilt clean, two clean no-param insmod/rmmod smoke cycles at
  00:55, then **validated live** (2026-10-02 ~00:57-00:58): two module-owned
  supervised claim/boot cycles were 2/2 green - claim, FWSEC, booter, RISC-V
  active, init-done (`0x1001`, `rpc_result=0` in ~955 ms), WPR2 down,
  `released 0000:01:00.0; rebound to nvidia (rc=1)`, exactly 5 `power domain
  left LOCKED` lines, 0 in-window rail cycles, host survived, pstore empty;
  module sha256 `dde36d92...`. Committed in `56766b2`.
- `MS-20261002-15` **Guest-wiring lifecycle (P1) implemented and exercised; retested after G0
  (2026-10-02 ~00:58).** A module parameter selects a lifecycle where the
  physical-GPU claim and boot are deferred to the first mediated device create
  and released on the last remove, run asynchronously and **fail-open**: if the
  backend boot fails the device keeps serving the emulation path. The first
  acceptance cycle verified the deferred claim, the fail-open behaviour (the
  boot failed at the secure verification stage, yet the smoke test still passed
  `ALL OK` payload 64/64 while the backend stayed off), and the release on
  remove; the release/rebind was followed by a host power-management freeze of
  the known kind (the GPU power-gating hazard), which needed an unplanned
  reboot; the release path now latches the D0/D3cold locks by default (the new
  `gsp_phys_repower=0` default in the G0 bundle above), keeping the board
  powered through the driver resume. Retested with the fixed module, the exact
  path that hard-froze now **fails open safely**: the first mdev create
  schedules the async claim, the new READY gate finds no live GSP-RM session
  (`rm_init_done=0 unload_submitted=0`) and releases the claim latched (5
  `power domain left LOCKED`, `released 0000:01:00.0; rebound to nvidia
  (rc=1)`); the host survives, no freeze. The async FWSEC boot itself still
  fails (`staging not visible before kick` - DMEM0/IMEM all zero, the falcon
  is not accepting DMA - aborting before STARTCPU -> `FWSEC/FRTS execution
  failed: -5`), surfaced in milliseconds by the new pre-kick readback instead
  of the old 5 s halt timeout; it is an open, fail-open-safe defect off the
  critical path (an isolation experiment ruled out the obvious hypotheses -
  stopping `nvidia-persistenced` and setting `power/control=on` plus waiting
  runtime active before mdev create gives the identical signature, and the
  module-owned path succeeds with the very same preconditions in the same
  boot). Guest wiring proceeds on the module-owned live session
  (`gsp_phys_gpu=1` claim+boot at load, proven); the P1 async claim stays
  fail-open. At that point no guest work was forwarded to the physical engine
  yet (the P6b/P6c forwarding results are above).
- `MS-20261001-01` **Guest-wiring rung opened (2026-10-01 22:00): the first backend-session
  API code is in the tree, inert.** A skeleton that exposes the live physical
  session to the device layer (session request entry points plus a static-info
  snapshot helper) was added behind the existing gates and does not yet alter
  behaviour. In the same window the driver-API baseline was **re-verified green
  on the current build**: a fresh VM cycle ran the smoke test end-to-end
  (`ALL OK`, payload 64/64) with real releases (`faked=0 miss=0 stale=0`), so
  the emulation front is intact ahead of the wiring work. The phased plan for
  connecting the live session to the guest-facing path is
  [`docs/03-architecture/11-physical-backend-guest-wiring.md`](docs/03-architecture/11-physical-backend-guest-wiring.md).
  Post-single-VM-CUDA research notes (concurrent multi-VM virtual functions,
  3D acceleration, and a native-vs-guest performance program; and a host-side
  acceleration feasibility study) were produced and are kept in the local
  evidence archive (untracked).
- `MS-20261001-02` **Submission-rung milestone (2026-10-01 17:24-21:05): real work now executes
  on the physical engine.** The host resource-manager client allocated a
  virtual-address-space object with a committed page directory, a channel-group
  object and a real copy-engine channel, bound and scheduled it, obtained a
  work-submit token, and filed a copy work item in the channel's GPFIFO. The
  engine's first fetches faulted; draining and decoding the status queue then
  exposed the wrong virtual address in the fetch, and with that fixed the
  physical copy engine executed the block: `REAL COPY OK sem=0xc0ffee01
  src=0x1170d5000 dst=0x11ccbd000 bytes=4096 GPGet=1 GPPut=1 words=26
  token=0x00000001` - a 4 KiB copy with the semaphore released and destination
  equal to source. Every cycle ran under the supervised harness and released the
  device cleanly (server shutdown, protected region down, distribution driver
  rebound); no reboot was needed and the host stayed healthy. The next rung is
  wiring this live session into the guest-facing mdev/vfio path so guest
  submissions execute on the physical engine (phased plan:
  [`docs/03-architecture/11-physical-backend-guest-wiring.md`](docs/03-architecture/11-physical-backend-guest-wiring.md)).
  Evidence: the local evidence archive (cycle 18 through cycle 25 runs, with
  per-wall reports).
- `MS-20261001-03` **Physical-backend milestone (2026-10-01 16:45): the host-owned GSP-RM
  completes initialization on the real TU104 and serves the static-config
  RPC.** Three supervised cycles, no reboot, clean release each time:
  1. the resource-manager log ring is now registered correctly (its libos
     init-argument id was malformed), which made the server's previously
     invisible first error readable: a device-name lookup failing because the
     server's chip device-id was zero (cycle 11);
  2. the pre-boot system-information payload now carries the raw PCI
     config-space identity dwords (`device<<16|vendor`) instead of unpacked
     16-bit fields, and the static-config RPC now declares the full reply
     payload; the server then reports init-done with `rpc_result=0`
     (cycle 12);
  3. the static-config RPC returns the full 1656-byte configuration - GPU
     name `NVIDIA GeForce RTX 2080 Super with Max-Q Design`, short `TU104-B`,
     8 GiB FB, internal client/device/subdevice handles, BAR PDE bases,
     engine caps - and shutdown runs through the unload RPC (GSP-RM processor
     suspended in ~220 ms, handoff bits complete) with WPR2 down and the
     distribution driver rebound (cycle 13).

  The physical backend is now a live, queryable GSP-RM: the host can boot it,
  send RM RPCs and receive full replies, and shut it down gracefully. The
  next rung is to drive the guest-facing emulation from this backend.
  Evidence: the local evidence archive (cycles 11-13).
- `MS-20261001-04` **Driver-API baseline re-verified green on the current build** (2026-10-01
  14:20): the smoke test passes end-to-end (`ALL OK`, payload 64/64) with
  real releases (`faked=0`, `miss=0`, `stale=0`); the source-level root-cause
  campaign (cycles 4-10) did not regress it.
- `MS-20261001-05` **Physical-backend milestone (2026-10-01)**: the module-owned GPU path
  reached the first successful secure-verification (FWSEC) carve of the
  protected region on the real TU104 under the verified D0 power-domain
  harness. The teardown of a FWSEC-only carve is not host-recoverable on this
  fused part (both the secure-scratch and MMU privilege masks are fuse-locked,
  so the bootloader handoff cannot be seeded and WPR2 cannot be unlocked from
  the host), so the fail-safe deliberately held the device and an **approved
  reboot restored it** (distribution driver rebound, `nvidia-smi -L` green,
  host healthy, no crash record). The one-way stage is now retired: the only
  device-write path is a single supervised full boot lifecycle (secure
  verification -> bootloader -> RISC-V start -> resource-manager
  initialization). That lifecycle is now implemented in the module sources
  (bootloader runner + generated verification/boot image data) and has run
  live under the supervised harness: the first real boot succeeded (see the
  section below), and a second live cycle on the rung-4 build repeated the
  boot and reached the server's run-sequencer request; the executor's size
  cap rejected the real request value (16354), which was diagnosed from a
  raw host-memory read of the message, fixed, and rebuilt. The post-reboot
  recovery is now verified and the zero-timeout REG_POLL default fix
  (commit `98b861d`, build `87309e3a…`) was confirmed live. Cycles 2-3
  (2026-10-01 11:40 and 11:46) then reached **stage 3e on real hardware**:
  the real GSP-RM executed the full 165-command/490-dword sequencer and
  reported RM init failure `0x59` (`NV_ERR_OPERATING_SYSTEM`) on both
  firmware pairings (the default 570.211.01 image and a verified matching
  570.144 image - the image-pairing hypothesis is disproven). Each failed
  cycle now **releases cleanly back to the distribution driver without a
  reboot**: the server's own shutdown sets the remaining secure-scratch
  handoff bit, so all four handoff bits are set and a single `rmmod` clears
   the protected region, rebinds the distribution driver and releases the
   power-domain locks. The error-journal capture has since run on ten supervised
   cycles (each one attempt, each released cleanly with no reboot): the journal
   was read, and the failure was root-caused to two pre-boot initialization
   messages the matching driver queues before the kernel kick (a
   system-information message and a packed registry table) - our boot queue was
   empty. That handshake is
   now implemented and **verified live**: the boot consumes a true
   system-information message and a real registry profile, the registry
   transport and packing are proven (a display-disable key took effect in the
   server's journal), the journal collapsed from 29 unique/851 total records to
   4 unique/5, the pre-kick GPU timer is programmed (the live timer line was
   observed, and the generation-correct zero timer offset was confirmed), and
   the chipset/bridge block of the system information is populated from live
   values. Init now reaches the server's **static-config collection** and fails
   there (`0x59`); the device-id override key was exercised with no change, and
   a display-disable experiment showed display is not the first error. The
   collector's failing step is not visible in the server journal (its log ring
   is enabled only after the collector, and the protected region blocks host
   reads). A source-level review had **closed the host-side input campaign**
   and named a server-PMU dependency as the one hard requirement. **That
   verdict was superseded by cycles 11-13**: the log ring was in fact never
   mapped (its init-argument id was malformed), and once it was registered the
   failure was a zero server-side device-id caused by our unpacked identity
   payload - the PMU path itself was fine. The raw config-space identity fix
   completed initialization (see the milestone bullet above).
- `MS-LEGACY-01` **The full CUDA driver-API smoke test passes with correct data**: the client
  completes `cuCtxCreate -> cuMemAlloc -> cuMemcpyHtoD -> cuMemcpyDtoH ->
  cuMemFree -> cuCtxDestroy` and prints `ALL OK`, with the 64-byte payload
  roundtripping exactly (64/64 verified in the guest).
- `MS-LEGACY-02` **The last two walls**: the GPU page-table walk's address decode (child
  pointers and leaves were 16x too low; fixed with the real entry encoding -
  walks now succeed at scale) and the device-to-host copy (a copy-engine
  class transfer bound on a compute channel whose work was denied by the
  engine-type gate; trusted host-injected pushes may now execute copy-engine
  work as well).
- `MS-LEGACY-03` **Baseline green and quiet**: the payload roundtrip is back to 64/64
  (`ALL OK`), the staging buffer's translation stays resolvable via pins
  streamed from the guest, and high-frequency diagnostics are now gated
  behind a default-off debug switch - a normal boot+run produces a ~520-line
  log instead of a flood (verified twice). The page-directory entry writes
  have since been captured live and validated (the earlier all-zero boots
  were operation-skipped/pre-pin boots); the remaining question is the
  device-address walk gap for the runtime's own buffers.
- Recap of the fixes behind this point: all 20/20 compute-channel releases
  land (three decode paths routed to the exact counter slot); registration
  delivers the incrementing tracking release for every consumed submission;
  the copy-engine push buffer is pinned from guest truth on every boot; and
  the copy-engine decoder consults pinned translations before the scanned
  map, so every push-data operation executes (`memset=19473`, `ringops=10551`
  live).
- `MS-LEGACY-04` **The runtime client now initializes and reaches kernel launch**: with a
  static-runtime `vectorAdd` client, `cudaGetDeviceCount`, `cudaSetDevice`,
  `cudaFree`, three `cudaMalloc`, the HtoD copies and `cudaGetLastError` all
  return success. The client then parks in `cudaDeviceSynchronize` - the
  launch is queued but never **executed**, because real execution requires
  the physical-GPU backend (the next project).
- `MS-LEGACY-05` **What fixed it**: the failing call was never a kernel call - it was the
  clock-domain probe inside libcuda (two device attributes) whose three
  legacy clock controls were answered with zeros; they are now populated
  with exactly the fields the helper checks.
- `MS-LEGACY-06` **Real-release mode now reaches the same rc=0 chain**: the earlier
  per-push 8 s stall was two pump bookkeeping bugs (release detection keyed on
  an unchanged semaphore VA; rewind replays re-entering the CE grace path) -
  both fixed, and the runtime init completes in ~1 min with real releases.
  The content rescue also learned the real method encoding (NON_INC/IMMD/
  ONE_INC/END_PB headers).
- Active work: the owed driver-API smoke-test rerun is now **verified 64/64
  (`ALL OK`)** on the current commits, so the recent pump/parser changes did
  not regress the baseline. The device-claim bring-up verified ownership,
  firmware staging and the boot layout, but unbinding the distribution driver
  can power-gate this laptop's dGPU and hard-freeze the host (two occurrences,
  now root-caused), so that path is disabled behind a two-parameter hazard
  gate. A power-domain lock that keeps the board in D0 across the handoff is
  implemented and **verified across three supervised claim/release cycles on
  2026-10-01** (zero power-domain cycles, zero failed resumes, distribution
  driver rebound cleanly each time, host healthy); the verified launch
  harness holds the GPU and root port in D0 before the distribution driver is
  stopped, and the root-port hold is the load-bearing invariant. The real GSP
  boot has since run live on this path (see the 2026-10-01 section below).
- Observability: a size-keyed copy watch, a VRAM shadow dump/search, and an
  operation log are now module parameters, and the test's output survives
  guest-agent stalls via the serial console.
- Guest health note: agent/SSH timeouts during long runs are the guest-side
  trace reader flooding the ring; they recover on their own, so a first
  timeout is not a reason to restart the VM. Separately, one no-watcher boot
  crashed the guest kernel (a NULL callback in interrupt context) before any
  emulation channel existed - guest-side and untriaged; treat no-watcher runs
  as a known risk. The host stays stable throughout.
- Execution backend (chosen; ownership hazard mitigated and verified): the
  module owns the physical GPU and will run its real GSP firmware as the
  resource-manager server, so real work executes with an unmodified host
  driver and no host daemon; see
  [`docs/03-architecture/08-physical-gpu-integration.md`](docs/03-architecture/08-physical-gpu-integration.md).
  The ownership path was verified live (release the distribution driver from
  the device, bind the module, map the BARs, sample the falcon state, then
  release and rebind the distribution driver); with the device owned, the
  matching GSP image is fetched and validated (ELF64 RISC-V, loadable
  image/version/signature sections identified) and the protected-region
  video-memory/boot layout is computed and logged - all without device writes.
  The unbind/rebind hazard is mitigated by the D0 power-domain lock, verified
  over three supervised cycles; the ownership handoff is now also hardened
  against the distribution driver's udev bind-event power-policy write, and a
  reusable supervised claim-cycle harness exists
  (`tools/guest-diag/phys_claim_cycle.sh`). The real-GSP-boot design is
  complete: exact secure-verification/booter/RISC-V/RM-init sequence and boot
  artifacts (booter/FMC/SEC2 BL bindata; VBIOS BIT FWSEC blob). The real FB
  size (8 GiB, decoded from the local-memory-range register - the BAR1-aperture
  approximation is retired) and the protected-region boot layout have been
  verified live under the supervised claim harness (three green claim/release
  cycles; the root-port D0 hold is the load-bearing invariant), and the
  secure-verification stage (VBIOS security-blob extraction, falcon reset and
  staging) was validated offline and in a read-only dry-run, then run **live
  under the supervised claim harness**: it raised the protected region (WPR2
  up) for the first time on real hardware. Its release teardown, however,
  could not clear WPR2, and the fail-safe deliberately held the device
  (distribution driver unbound, power-domain locks held) rather than hand it
  back; a rescue path is being debugged (or, failing that, an approved
  reboot). A distribution-driver bus-master quirk on the claim path was also
  found and fixed in this run. The bootloader/RISC-V/resource-manager-init
  stages are now implemented in the module sources (bootloader runner plus
  generated boot and verification image data) and have now run live: the
  boot completed through an active RISC-V core and the module received the
  first real GSP-RM message (see the section below); a clean release is
  pending the server shutdown RPC.
- Host stability: the host hang class observed on 2026-09-28 (kernel stack
  overflow in a channel snapshot path) is fixed and frame-audited; repeated
  VM load/attach/teardown cycles run without panics or pstore records. A
  second, distinct freeze class was root-caused on 2026-09-30: the dGPU
  board's power rail is gated by an ACPI power resource behind its root
  port, released through an embedded-controller command. Unbinding the
  distribution driver (as the physical-GPU claim path does) lets the device
  runtime-suspend, the rail is cut, and the re-bind intermittently fails to
  power it back (`not ready ... after resume`), with the host hard-freezing
  about a minute later (no crash record; journal stops, pstore empty; both
  occurrences followed an unbind/rebind, and prior log history has no other
  instance). The claim path refuses to run unless both `gsp_phys_gpu=1` and
  `gsp_phys_hazard_ack=1` are passed, and the power-domain lock (hold the GPU
  and its board functions plus the root port in D0 across the handoff,
  aborting and holding the locks on any power-loss signature) is now
  **implemented and verified across three supervised claim/release cycles**
  (2026-10-01: zero power-domain cycles, zero failed resumes, clean rebind,
  host healthy). The verified launch harness holds the GPU and root port in
  D0 before the distribution driver is stopped; the root-port hold is the
  load-bearing invariant. The path must still not run unattended and every
  cycle is supervised. The device has since been restored by the approved
  reboot (distribution driver rebound, GPU healthy); the secure-verification
  stage is now folded into a single full boot lifecycle, and normal module/VM
  work does not touch the driver binding and is unaffected. See
  [`docs/03-architecture/08-physical-gpu-integration.md`](docs/03-architecture/08-physical-gpu-integration.md).


---

## Evidence pointers

- **Module sha256 (latest runs):** no-claim incident run `30a13ab4...`
  (2026-10-03, emulation-only acceptance); earlier `e5318ee0...` (large-push
  parser fix), P6b `5fb5bfbe...`/`9d444908...`, P6a `e1bce651...`, P3
  `30dfd311...`, P2 `69eac176...`, G0 `dde36d92...`, P5 wave 1 `83952506...`.
  The host was rebooted 2026-10-03 ~20:11 (previous boot `12cf3a41-...`); the
  module was rebuilt 21:10:57 and reloaded 21:12 with the post-incident
  no-claim fixes. **2026-10-05 onward:** acceptance builds `e7ff3bf7` (hold
  all unreadable) and `cb1724d3` (per-type VRAM); GR rung-2 builds
  `19d1e0fc`, `1783dade`, `c998abef`, `b6a9d4eb`, `9075bf57`, `69500d6e`
  (grctx1-6), `c5c3f396` (grv6a), `3bf3e2b2...` (mode 23; committed `4212cdb8`),
  `c905e9da` (grgold22), and `f17b35d6...` (grgold23, golden replay +
  on-ladder 3D; uncommitted in `gsp_phys_booter.c`, `gsp_phys_gpu.[ch]`).
  GR reports: `backups/evidence-20261005-grctx/REPORT-GR-PROMOTE-COMMIT.md`
  (+ Addendum A), `REPORT-GR-CTX-SOURCE.md`, `REPORT-GR-EVIDENCE-DECODE.md`,
  `REPORT-GR-FORWARDING-DESIGN.md`, `NEXT-BOOT-GR-RUNBOOK.md`; run logs
  `backups/evidence-20261002-gr/gr-run-grctx{1..6}.log`, `gr-run-grv6a.log`,
  `gr-run-grv23.log`, `gr-run-grv23v6.log`, `gr-run-grgold22.log`,
  `gr-run-grgold23.log` with the `06/20/21/30/31/32-*` capture sets, plus
  `backups/evidence-20261002-victory/run-noclaim-reb2.log`. HEAD `072b13ba`
  (check-back commits; `master` in sync with `vgpu/master`); the working tree
  carries the uncommitted golden-replay edits (`gsp_phys_booter.c`,
  `gsp_phys_gpu.c`, `gsp_phys_gpu.h`).
- **Campaign detail:** the private live campaign narrative (handoff/logs,
  maintained outside this repository) is authoritative; this page is the dated
  public snapshot.
- **Local evidence archive:** `open-iov/backups/evidence-20261002-victory/`
  (`*-victory8/9`, `14-guest-dmesg-fail-*`, `20-gsp-phys-state-*`); earlier
  cycle 11-25 runs with per-wall reports (local archive, untracked).
- **Simulator sessions:** `debug/risc-v-gsp-rm-vm/dumps/gsp-boot-b1-run1/2`,
  `b2-run1/2`, and `debug/risc-v-gsp-rm-vm/harness/qemu_line/` (docs/36 §4,
  docs/37 §4.3).
- **Definition of done:** `docs/04-implementation/01-known-knowns-and-unknowns.md`
  §4 + the open-gates section (archived below).

## Archive - historical narrative (pre-2026-10-02)

The sections from here down are the dated historical record kept for evidence; the current state is in the top sections of this page. The 2026-10-02 milestone-ladder mega-summary is preserved verbatim below.

### Preserved mega-summary (2026-10-02 milestone-ladder cell, verbatim)

> | CUDA kernel execution (`vectorAdd`) | 🟡 execution backend: physical ownership + firmware staging verified; the unbind/rebind freeze hazard is mitigated by the supervised D0 power-domain lock (3/3 green claim cycles; the 2026-10-01 P1 mdev-owned release path initially ran outside that pre-lock window and re-armed D3cold, freezing the host at 22:32:53 - the G0 fix bundle now latches the D0/D3cold locks by default; see the frontier section), and the real FB size (8 GiB) and boot layout are verified live. The supervised live secure-verification run raised the protected region (WPR2 up) for the first time, then proved a secure-verification-only carve is not host-recoverable on this fused part, so the fail-safe held the device and an approved reboot restored it (distribution driver rebound, GPU healthy). That one-way stage is now retired: the only device-write path is a single full boot lifecycle (secure verification -> bootloader -> RISC-V start -> resource-manager initialization), whose code is implemented in the module sources and has now run live: the first real boot raised WPR2, passed Booter Load and went RISC-V active, and the module received the first real GSP-RM message (event 0x1002); init-done (0x1001) and a clean release are the next steps (see the 2026-10-01 section). A second live boot on 2026-10-01 proved the full boot sequence again (protected region up, bootloader halt, RISC-V active, first GSP-RM message) and reached the resource-manager's inline CPU-sequencer request; the host executor rejected the real request because of an over-strict internal size cap, which was found with a raw read of the message in host memory, fixed, and rebuilt. Cycles 2-3 then ran the real sequencer and received init-done with an RM init failure (`0x59`), which reproduces on a verified matching firmware image; the   server's own shutdown supplied the last handoff bit, so each failed cycle
>   completed a **clean release without a reboot**. Cycles 4-10 then captured
>   the resource-manager's own error journal and root-caused the failure: the
>   boot queue was missing the two pre-boot initialization messages the matching
>   driver queues before the kernel kick (a system-information message and a
>   packed registry table). That handshake is now implemented and **verified
>   live**: the registry transport and packing are proven (a display-disable key
>   took effect in the server's journal), the GPU timer is programmed before
>   the kick, and the chipset/bridge block of the system information is
>   populated from live values. Init now reaches the server's **static-config
>   collection** and fails there (`0x59`); the device-id override key was
>   exercised with no change, and a display-disable experiment showed display is
>   not the first error. A source-level review of the failing collector has now
>   closed the host side: it reads none of the remaining host-supplied fields
>   (the one registry key on its call graph can only clear an error), so the
>   ACPI/workspace/zeroed-field leads are retired. The one hard dependency left
>   runtime is enabled only after the collector and the protected region blocks
>   host reads). **Cycles 11-13 resolved this wall**: the resource-manager log
>   ring had never actually been mapped (its libos init-argument id was
>   malformed), which is why the first error was invisible; with the ring live
>   the failure traced to the server's chip device-id reading as zero because
>   the pre-boot identity fields were sent unpacked instead of as raw PCI
>   config-space dwords. Fixing the payload made the server report init-done
>   with a zero result and serve the full static-config reply (GPU name, 8 GiB
>   FB, internal handles, BAR PDE bases, engine caps), and graceful shutdown
>   works through the unload RPC. Each of cycles 4-13 released the device
>   cleanly with no reboot.   Since 2026-10-01 17:24 the next rung has both code
>   and live results: a host resource-manager client creates memory and
>   channel-group objects on the booted server, allocates and programs the
>    page-directory base of a virtual-address-space object, and **allocates a real
>    channel** on the live server. In cycles 18-25 it went all the way to
>    execution: the channel was bound and scheduled, a work-submit token was
>    obtained, a copy work item was placed in its GPFIFO and the doorbell rung,
>    and after the engine's fetch and method-path faults were diagnosed and fixed
>    the physical copy engine ran it - a 4 KiB copy with the semaphore released
>    and destination equal to source. Every cycle released the device cleanly
>    with no reboot; the next rung is wiring the live physical session into the
>    guest-facing mdev/vfio path
>    ([`docs/03-architecture/11-physical-backend-guest-wiring.md`](docs/03-architecture/11-physical-backend-guest-wiring.md)). The guest-wiring rung then advanced: an inert backend-session API was added, and the mediated-device-owned lifecycle (P1, see the frontier section) was implemented and exercised - deferring the physical claim/boot to the first device create, releasing it on the last remove, with fail-open behaviour. The first P1 acceptance cycle exposed two defects - an asynchronous boot marked READY after a failed FWSEC boot, and the P1 release path freezing the host (see the frontier section). The G0 fix bundle (default-latched D0/D3cold locks, post-rebind readiness gate, pre-claim D0 settle, READY gated on a proven boot, pre-kick staging readback) is implemented, built, smoke-tested and now **validated live**: two module-owned supervised cycles (2026-10-02 ~00:57-00:58) were 2/2 green through claim, FWSEC, booter, RISC-V active, init-done (`0x1001`, `rpc_result=0` in ~955 ms) and a latched release with WPR2 down, exactly 5 `power domain left LOCKED` lines, 0 in-window rail cycles, host alive and pstore empty. The retested P1 mdev-owned path - the exact path that hard-froze on 2026-10-01 - now fails open safely (the READY gate releases the claim when no live GSP-RM session exists; no freeze), while the async FWSEC boot defect (`staging not visible before kick` -> `FWSEC/FRTS execution failed: -5`) remains open, quarantined off the critical path; guest wiring proceeds on the module-owned live session. The bundle was later committed (`56766b2`). Guest-wiring P2 (static-config identity overlay) has since landed and verified live (2026-10-02 01:20-01:45): with `gsp_phys_static_live=1` the guest's `nvidia-smi -q` Product Name comes from the live session (`NVIDIA GeForce RTX 2080 Super with Max-Q Design`) versus the emulated `NVIDIA GeForce RTX 2080 SUPER` with it off (A/B; overlay applied 4x/0), while the guest smoke stays GREEN `ALL OK` 64/64; one overlay-OFF full run hit a pre-existing emulated-path flake, watched. P3 (read-only control forwarding) has since landed and verified live (2026-10-02 ~01:33-01:45): the `gsp_phys_ctrl_forward` whitelist served 22 controls live with 2 fallbacks and 0 timeouts while the guest smoke stayed GREEN `ALL OK` 64/64; **P5 wave 1 (guest-submission shadow execution) has since landed and verified live** (2026-10-02 ~02:00-02:20): with `gsp_phys_work_forward=1` the sema pump shadow-executes eligible CE pushes on the physical engine through a dedicated ordered workqueue - 514 real 4 KiB copies during a GREEN guest smoke (`ALL OK` 64/64), 194 requests coalesced/dropped while one was in flight, 0 refusals, 0 timeouts - while the software release path stays authoritative and no guest memory or guest VA is touched; P6 has since proven guest-page DMA live (P6a, 2026-10-02: the physical copy engine copied 4 KiB to and from a real guest RAM page with the semaphore released while the guest smoke stayed GREEN `ALL OK` 64/64 and release stayed latched with no reboot) and then **P6b wave 1** (2026-10-02, run p6run13): with `gsp_phys_work_forward=1 gsp_phys_guest_mem=1` the sema service resolved real guest CE-copy operands to host physical addresses and executed them on the physical copy engine through module-built GMMU scratch slots (`req=42 ok=42 verify_ok=42 verify_fail=0`, 503 ladder shadow copies also ran) while the software release path stayed authoritative - guest CE copies now execute on hardware and are **hardware-authored with verified data** while the software copy remains the fail-closed fallback for unqueued or failed copies: wave 1.5 added deferred, exactly-once release (`engaged=75 applied=75`), and wave 2 added `gsp_phys_work_hw_primary=1`, which skips the software copy for forwarded ops (`copy_skipped=119`, `req=100 ok=100 verify_ok=100`, smoke `matched=64/64` `ALL OK`, 19 inline software fallbacks `copy_soft=19 copy_fail=0`, and a 121-copy fallback-recovery run with guest-RAM ranges unregistered). The guest smoke stayed GREEN `ALL OK` 64/64 and release stayed latched with no reboot. Real page-directory shadowing and guest channels (P6c: completion/fault relay, guest page tables, `vectorAdd`) have since been reached: guest CE copies and their releases are forwarded with release and fault relay in place (P6c C0/C1/C3, default off); the host GR ladder (H1) brings up a GR0 channel and a `TURING_COMPUTE_A` object, but the first push faults `CTXNOTVALID` (the external-VAS context was never committed) and the promote-binding attempt wedged GSP-RM (host assert,   fuse-locked WPR2), so the fail-safe held the device until an approved reboot restored it (see the frontier section). Real guest page tables/channels and GR execution remain, along with the P6a trigger-page pinning follow-up, and P4 (alloc/free handle adoption) remains deliberately deferred. |

## First real GSP boot + live GSP-RM session (2026-10-01)

Cycle 09:53:27–09:54:59 on the supervised D0 harness (`--boot --keep`),
`vgsp.ko` sha256 `7815dacc…`, srcversion `2993AF5C…`. The boot order
observed on the physical TU104:

1. **FWSEC**: WPR2 came up; FRTS error code 0; `WPR2_LO=0x01ffe000`,
   `WPR2_HI=0x01ffee00`.
2. **Booter Load** on SEC2: halted with `M0=0x0` after 146 ms.
3. **RISC-V active**: `RISCV_STATUS=0x00000035` (active bit 0),
   `FALCON_OS=0`; secure scratch14 raw `0x11000000` (booter-load handoff bit
   24 = 1, booter binary version 1).
4. **First real GSP-RM message**: the staged status queue linked and the
   server's first event was `function=0x1002`
   (`NV_VGPU_MSG_EVENT_GSP_RUN_CPU_SEQUENCER`, `rpc_result=0`), carrying a
   command buffer the host must execute; `GSP_INIT_DONE` (0x1001) follows only
   after that sequencer runs and was not observed in the 60 s poll.

This was the first host↔real-GSP-RM exchange on the physical path. At that
point a clean release was not yet possible: the Booter Unload gate requires
all four secure scratch14 handoff bits (24–27); a host-driven boot set only
bit 24, and bit 27 was expected from the server's shutdown path (host RPC
`UNLOADING_GUEST_DRIVER`, not yet implemented then). The host-side seed/unlock
alternative is fuse-locked on this part. The session was therefore
intentionally left claimed (`--keep`): the GPU was bound to
`open-iov-gsp-phys` and runtime-active; `nvidia` stayed unbound (host
headless; `nvidia-smi` fails by design); host healthy, pstore empty. A fresh
live cycle needed a power cycle at that point. **Status update (cycles 2-3,
same day):** this limitation is retired - the server's shutdown set the
remaining handoff bit and a single `rmmod` released the device without a
reboot (see the frontier section).

**Next steps:** (a) execute the 0x1002 sequencer command buffer in the module
and log 0x1001 as `stage 3e complete`; (b) send `UNLOADING_GUEST_DRIVER` on
the command queue so the server shuts down, sets the remaining handoff bit and
teardown can hand the GPU back without a reboot; (c) prove a request/reply
round trip with the server. All three were implemented, built and have now
run live: cycles 2-3 executed the sequencer and reached init-done, and the
server's own shutdown supplied the missing handoff bit, so each failed cycle
released without a reboot; a request/reply round trip remains to be
exercised. The module sources contain the sequencer executor (BAR0
register-write/modify/poll, delay, store and core-resume opcodes), a
generalized msgq producer (multi-element records,
checksum/sequence/free-space rules, doorbell) with the unload RPC, a
reply-matching status-queue reader, and a debugfs probe that requests the
server's static configuration after init-done; the rung 4a/4b/4c code passed
an adversarial wire-format review plus its fixes.

**Prepared for the next cycle (now history):** an early build (`f61308bd…`)
ran the boot green but the server's run-sequencer request was rejected by an
over-strict host-side cap on the request's own buffer size. The message was
read raw from host memory, the cap corrected (build `87309e3a…`), and the
sequencer then ran live in cycles 2-3 (see the frontier section).

Ending a claimed session: `sudo rmmod vgsp`, then `echo auto | sudo
tee /sys/bus/pci/devices/0000:01:00.0/power/control` and the same for
`0000:00:01.0`, then `sudo systemctl start nvidia-persistenced`. Since cycles
2-3 this passes the handoff gate (the server's shutdown sets the last handoff
bit) and completes without a power cycle; if the protected region survives
teardown the fail-safe keeps the locks and a power cycle is still required,
with approval.

## Initialization, work and teardown path

Status tags: `[done]`, `[frontier]` (actively worked), `[partial]`,
`[not yet]`.

```
        HOST SIDE                                        GUEST (stock driver, unmodified)
        =========                                        ================================

 [done] build + load vgsp.ko
        |  (module first: exports the symbols the NVIDIA open modules link against)
        v
 [done] mdev create ------------------------------------>  /
        |  BAR/PCI/MSI-X emulation; GSP emulation thread
        v
 [done] VM attach (QEMU q35 + pcie-root-port) ---------->  config space read; BAR mmap
        |
        v
 [done] GSP boot handshake (emulated) ------------------>  nvidia.ko probe / RmInitAdapter
        |
        v
 [done] GSP-RM message queues / RPC / controls --------->  object + client setup
        |
        v
 [done] engine + class lists --------------------------->  GPU_GET_ENGINES, class DB
        |                                                  (two-GRCE fix; async copy engine)
        v
 [done] ------------------------------------------------>  nvidia-smi -L enumerates TU104
        |
        v
 [done] ------------------------------------------------>  cuInit / DeviceGetCount / DeviceGet
        |
        v
 [done] ------------------------------------------------>  cuCtxCreate
        |                                                  UVM register GPU; channel manager
        |                                                  GR + CE channels; push buffers
        |                                                  semaphore pool; completion counters
        v
 [done] ------------------------------------------------>  cuMemAlloc + cuMemcpy roundtrip
        |                                                  (passes end-to-end; payload 64/64 correct)
 [partial] --------------------------------------------->  full nvidia-smi output / kernel launch
        |                                                  (runtime init rc=0; launch queued;
        |                                                   execution awaits the backend)
```

Work execution (host service vs client synchronization):

```
 [done] host decodes guest pushes (method streams): memsets, copies, releases
           - CE pushes execute at scale; the compute-class inline-DMA HtoD and
             the copy-engine-on-compute DtoH both execute; payload 64/64
           - the runtime client now initializes (rc=0) and queues a kernel
             launch; the queued compute pushes decode but are not executed
 [partial] GPU VA -> guest PA translation: page-table walk fixed and succeeding;
           server-owned page-table population still in progress
 [done]    real work executes on the physical GPU: the host RM client's copy
           engine block runs on the physical CE - 4 KiB copied, semaphore
           released, destination equals source
 [partial] guest-submitted work relayed to the physical engine: eligible guest
           CE copies execute on hardware with hardware-authored data, deferred
           exactly-once release, engine-authored release semaphores and
           forwarded-fault relay (all default off; one relay data-mismatch
           under triage; software fail-closed fallback remains); a host GR
           ladder allocates a GR channel + compute object but the first
           submit faulted `CTXNOTVALID` and the promote fix wedged the server
           (fail-safe held the device until an approved reboot restored it) -
           real guest page tables/channels and GR execution remain
 [not yet] correct results (vectorAdd)
```

Teardown and recovery:

```
 [done]    happy-path teardown exercised end-to-end (cuCtxDestroy OK)
 [done]    VM stop -> mdev remove -> rmmod, in order; never rmmod with a live VM attached
 [done]    crash recovery: pstore inspection; the host hang class is fixed and frame-audited
```

Recent chain of walls removed (2026-09-28 to 2026-09-30):

```
 host hang (stack overflow) -> pump state persistence -> map collapse (merge rebuild)
   -> rescue overhaul -> four-word semaphore releases -> counter injection (all 20)
   -> stale semaphore-pool translation -> fake-only proven insufficient
   -> push buffer found and validated -> per-page pins -> authoritative pin table
   -> deterministic chain solved -> pin-drop and release-push fixes
   -> copy-engine data path executes -> compute-window pinning
   -> registration release delivery -> 20/20 counter slots -> GR-info clock fix
   -> cuCtxCreate OK; payload found (compute-class inline DMA)
   -> GMMU walk decode fixed (child/leaf encoding) -> inline HtoD lands
   -> DtoH copy-engine-on-compute allowed -> payload roundtrip 64/64
   -> runtime client initializes rc=0 (legacy clock-domain fix) -> kernel launch
      queued -> real-release chain rc=0 (pump bookkeeping fixes) -> execution
      backend bring-up -> real GSP-RM session -> host RM client -> real CE copy
      on the physical engine -> guest CE copies hardware-authored with
      engine-authored releases -> forwarded-fault relay -> host GR ladder
      -> GR ctx CTXNOTVALID fault -> promote-ctx server assert + designed
      locked fail-safe (cleared by an approved reboot) -> GR execution is the next wall
```

## Tools, code paths and fixes behind this progress

```
 KERNEL MODULE (vgsp.ko)                GUEST-SIDE TOOLS (tracked)
 ================================                ==========================
 gsp_emulation.c      boot, doorbells, MSI-X      tools/test/cuda_drv_test.c   smoke test
 gsp_rm_emulation.c   msgq, RPC, controls         tools/guest-diag/vmrestart.sh
   gsp_rm_tu104.h       two-GRCE engine fix       tools/guest-diag/cuda_cycle.sh
 gsp_sema_service.c   THE WORKHORSE               tools/guest-diag/push_guest_tools.sh
   channel pump, method decode, rescue,           tools/guest-diag/inject_counters.sh
   map rebuild, pins, counters, releases          tools/guest-diag/semfix_watch.py
 bar_emulation.c      BAR shadows                 tools/guest-diag/track_waits.sh
 main.c               mdev/VFIO lifecycle         tools/guest-diag/trkinfo.py
   stack-frame audit (-Wframe-larger-than)        tools/guest-diag/bp999.py / scanerr.py
 dynamic_rpc_dispatcher.c  firmware load fix      tools/guest-diag/read_va.py
                                                  tools/guest-diag/guest_kprobes.sh

 DATA STRUCTURES                                 DEBUG PLANES
 ===============                                 ============
 channel table (handle, GPFIFO, USERD,           module stats: applied / miss / memset /
   notifier, ring)                                 ringops / nomap / skip / faked /
 VA->PA map (merge rebuild, hot pages, cache)      pins / ipins
 pin table + authoritative injected pin table    debug params: sema_probe, sema_counter,
 completion counter table (per channel)            sema_map_add, chan_dump, shadow_dump
 semaphore pool page (GPU VA 0x121000000)        QMP gva2gpa + guest gdbstub reads
 push buffer allocation (GPU VA 0x120000000)     guest kprobes; /proc/<pid>/pagemap
  client trackers / RM error record chain         marker-based /dev/kmsg parsing
```

Experimental developer tooling (not part of the product path): **risc-v-gsp-rm-debugger**
(`debug/risc-v-gsp-rm-vm/`) boots GSP/uproc firmware in a RISC-V QEMU VM with
a GDB stub and adds Frida-like runtime inspection, a scripting/plugin API and
a Ghidra bridge for GSP-RM runtime-memory analysis and emulation-accuracy
measurement. Status is tracked by the tool audit
(`debug/risc-v-gsp-rm-vm/docs/27-TOOL-AUDIT.md`); the in-development notices
were removed 2026-10-02 after the then-194-test suite and end-to-end value
demonstrations (`debug/risc-v-gsp-rm-vm/docs/25-VALUE-VALIDATION.md`); the
2026-10-03 Phase S wave (device model `B0`-`B2`, A/B line, triage; 290 tests)
is summarised in the "Simulator workstream" section above (docs 35-40). See
[`docs/05-operations/03-risc-v-gsp-rm-vm.md`](docs/05-operations/03-risc-v-gsp-rm-vm.md).

| Wall | Fix |
|---|---|
| Host panic: oversized stack frame in a channel snapshot path | static buffers; frame-size audit on every build |
| Channel pump lost per-pass state (stale entries re-run; rate limit dead) | write-back of rescue/payload state; one-retry skip for compute channels |
| VA-to-PA map collapsed after client teardown | merge rebuild instead of wholesale replace |
| Rescue slow / false candidates | hot-page-first scan; full method-stream validation; retry limits |
| Four-word semaphore releases ignored | decode both release encodings |
| Only 4 of 20 completion counters ever moved | async injection queue; fast injector; per-boot pin, order fixed |
| UVM tracker wait never cleared | stale pool translation found; pool page pinned from guest truth each boot |
| Acknowledging releases without executing work | proven insufficient; pushes must be read and executed |
| Push buffers unreadable | located by CPU VA; per-page translation; authoritative injected pin table |
| Injected pins silently dropped once a pin-table cluster grew | authoritative injected-pin table checked first; larger table, longer probe |
| Real release pushes rejected as implausible (non-zero method start) | decode release-only when the translation came from injected pins |
| Completion release decoded but deferred (counter page untranslated) | pin the compute-channel mapping window from guest truth each boot |

## What "CUDA works" means (open gates)

Per [`docs/04-implementation/01-known-knowns-and-unknowns.md`](docs/04-implementation/01-known-knowns-and-unknowns.md)
section 4, a defensible claim needs **all** of:

1. every guest-to-device message for the CUDA path answered or forwarded,
   with coherent replies for consumed fields;
2. every work VA translatable and server-owned page-table ranges populated;
3. launches of a grid of thread blocks (a CUDA kernel dispatch, e.g.
   `vectorAdd`'s `<<<blocks, threads>>>`) actually executed on the physical
   GPU's compute engine - not merely acknowledged - and copies executing on
   real hardware with correct results;
4. completion (semaphores, events, faults) behaving as the guest expects;
5. at least two driver families passing;
6. tenant isolation;
7. measured performance within an agreed factor of native.

Until then the honest statement is: **initialization works; execution is in
progress.**

## Deferred goals

- Host NVIDIA driver (`nvidia.ko`) over a virtual function: host OS
  acceleration / host display from the open-iov device model: is a
  **post-1.0 stretch goal we are still only considering**. We may work on it at
  some point; we will probably take a crack at it because it is a great
  feature, but **do not block on it, pursue it, or design around it**. It is
  strictly lower priority than every baseline goal (guest CUDA execution,
  multi-VM, 3D, Windows, isolation, performance, portability). It is
  **never pursued automatically**; it requires a human decision once we are
  certain there is no risk (which we are not certain of now) and it may be
  scrapped on architectural grounds. Treat it until further notice as
  **do not implement**.
  - First design (`13-host-vf-acceleration-design.md`) was written and then
    **reverted on 2026-10-02** after independent reviews falsified its
    load-bearing mechanisms; all associated doc edits were reverted.
  - The corrected record, candidate approaches, experimental gating policy and
    revisit criteria are in the post-1.0 document
    [`docs/10-post-1.0/experimental-host-acceleration.md`](docs/10-post-1.0/experimental-host-acceleration.md)
    (intentionally not linked from the docs front door and not part of the
    active reading order; don't index it and don't design toward it).
  - Earlier verdict and options:
    [`docs/03-architecture/12-host-vf-acceleration-future-goal.md`](docs/03-architecture/12-host-vf-acceleration-future-goal.md).

## Environment

- Host GPU: NVIDIA TU104 (RTX 2080 SUPER Mobile), PCI `10de:1ed3`.
- Host OS: Ubuntu, kernel 6.8.0-146; the distribution NVIDIA driver manages
  the physical GPU; `vgsp.ko` loads as an independent module.
- Guest: Ubuntu 24.04.5 LTS, stock NVIDIA 570.144 driver, QEMU/KVM q35 with a
  `pcie-root-port` for the vGPU, SeaBIOS, mdev passthrough.
- Firmware: TU104 GSP 570.144 (public release).

## Build and load order

Build: host module first (it generates the symbol versions the NVIDIA open
kernel modules link against), then the NVIDIA open kernel modules, then
userspace.

Load: VFIO prerequisites, then `vgsp.ko`, then create the mdev and
attach it to the VM. Unload in reverse; never `rmmod` while a VM holds the
device.

## See also

- [`docs/README.md`](docs/README.md) - documentation front door
- [`docs/04-implementation/01-known-knowns-and-unknowns.md`](docs/04-implementation/01-known-knowns-and-unknowns.md) - known-knowns, known-unknowns, definition of done
- [`userspace/cuda/READ-ME-FIRST.md`](userspace/cuda/READ-ME-FIRST.md) - CUDA analysis entry point
- [`docs/03-architecture/08-physical-gpu-integration.md`](docs/03-architecture/08-physical-gpu-integration.md) - chosen execution backend (module-owned GPU + real GSP session)
- [`docs/03-architecture/09-full-system-picture.md`](docs/03-architecture/09-full-system-picture.md) - visual end-to-end system map with status tags
- [`docs/03-architecture/10-interaction-and-scheduling.md`](docs/03-architecture/10-interaction-and-scheduling.md) - cross-component interaction, queues, interrupts, scheduling detail
- [`docs/05-operations/03-risc-v-gsp-rm-vm.md`](docs/05-operations/03-risc-v-gsp-rm-vm.md) - risc-v-gsp-rm-debugger GSP RISC-V VM runtime analysis (status: docs/27 tool audit, docs/25 value validation)

---

*Refresh this page on every progress check (snapshot time in the header);
prefer moving detail into the `docs/` tree and keeping this page short.*
