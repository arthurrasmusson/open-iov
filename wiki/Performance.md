# Performance

> **Cost model, tracing methodology, verified single-node and multi-node
> bare-metal A/B benchmarks, and remaining optimization frontiers.** Every
> number carries its exact hardware, driver versions, commit hash, and caveats.
> Canonical contract:
> [`../docs/05-operations/01-performance-correctness-security.md`](../docs/05-operations/01-performance-correctness-security.md),
> [`../docs/03-architecture/15-p2pdma-and-roce-rdma.md`](../docs/03-architecture/15-p2pdma-and-roce-rdma.md),
> and [`../docs/03-architecture/16-vhost-blk-uring-storage.md`](../docs/03-architecture/16-vhost-blk-uring-storage.md).

Status: **`v1.0.0` (2026-12-11)**.

---

## 1. Performance Principles & Cost Model

Every vGPU session's latency and throughput break down across four layers:

| Layer | What Drives Cost | Achieved State (`master @ a224386c`) |
|---|---|---|
| **Control Plane (RPC)** | Guest `cmdq` polling, `statq` reply latency, `CONTINUATION_RECORD` | Pinned `cmdq` header (`51,257 -> 0` reads in prefill), 24-slot reply headroom, adaptive `500–1000 µs` idle backoff (`0.9%` idle CPU) |
| **Submission Hot Path** | Doorbell wake → `USERD`/`GPFIFO` read → VAS sync → HW submit | Dedicated `gsp-verbatim` kthread (`11–20 µs` round-trip), pinned `USERD` (`0.22 µs`, 27× faster), pinned `GPFIFO` (`0.62 µs`, 62× faster), pinned PT cache (`pt_cache_ht`), 64-deep GB10B pipelining (`18.3 µs/op` eager / `2.75 µs/op` CUDAGraph) |
| **Memory & Completion** | Physical memory bandwidth, TLB coverage, sync wakeup | Turing coherent Host PMA **GDDR6** (`300.6 GB/s`); GB10 **2 MiB `PD0.big` huge-leaf PTEs** + ARM SMMUv3 `sg_table` (up to 128 GiB); GB10B HW non-stall IRQ wakeup (`~4.1 ms` vs `101 ms`) |
| **Companion I/O** | Inter-node collectives & disk-backed LLM tables | VFIO dual-rail ConnectX-7 RoCE (`216.85 Gb/s` = 100% BM); `tools/vhost-blk-uring` (`179k–351k` 4 KiB IOPS = up to 91% raw NVMe) |

**Measurement rules:** (1) Correctness before speed (zero GPU/MMU faults,
verified outputs); (2) Same-host bare-metal A/B methodology wherever possible;
(3) Zero timing claims from the offline `risc-v-gsp-rm-debugger` simulator
(L0/L1 semantics only).

---

## 2. Multi-Node A/B: 2× DGX Spark `DeepSeek-V4.1-Flash-1017` (`TP=2`, 2026-12-08)

Apples-to-apples same-day comparison on the exact same two NVIDIA DGX Spark
nodes (`aarch64`, Linux `7.0.0-1019-nvidia`, `121 GiB` LPDDR5X, dual ConnectX-7
QSFP, `460 GiB` NVMe model disk, container `s016-ci`, `master @ a224386c`,
`nvidia-vgpu-gb10-128g`, `tools/vhost-blk-uring`, **0 GPU/MMU faults, 0 XIDs**):

| Benchmark (`2× DGX Spark`, `TP=2`, `s016-ci`) | Bare Metal (`nvidia 580.178.04`) | `vGSP` KVM VMs (`master @ a224386c`) | `vGSP` / Bare Metal |
|---|---|---|---|
| **`smoke.py`** (text / tool calling / vision) | 3/3 PASS | **3/3 PASS** (`0` faults, `0` XIDs) | **100%** |
| **Prefill `8192` tokens** (`bench.py`) | `624.2–728.2 tok/s` | **`596.2–737.4 tok/s`** (peak `757.7`, `10.81 s`) | **96%–101%** |
| **Prefill `32768` tokens** (`bench.py`) | `688.2 tok/s` | **`674.0–706.0 tok/s`** (peak `772.8`, `42.40 s`) | **98%–103%** |
| **`C=1` Code Decode** (512 tok greedy) | `9.55 tok/s` (`53.50 s`) | **`12.77 tok/s`** (`40.03 s`) | **134%** |
| **`C=1` Prose Decode** (512 tok greedy) | `8.15 tok/s` (`62.70 s`) | **`11.73 tok/s`** (`43.56 s`) | **144%** |
| **`C=2` Code Decode** (512 tok × 2 agg) | `16.41 tok/s` (`[8.40, 9.34]`) | **`18.54 tok/s`** (`[9.25, 13.01]`) | **113%** |
| **FP8 4096³ GEMM** (`spark-0` / `spark-1`, `cu130`) | `63.97 / 49.45 TFLOPS` | **`64.65–67.28 / 49.68 TFLOPS`** | **101.1% / 100.5%** |
| **BF16 4096³ GEMM** (`spark-0` / `spark-1`, `cu130`) | `36.29 / 27.51 TFLOPS` | **`36.13–36.58 / 27.65 TFLOPS`** | **99.6% / 100.5%** |
| **Decode GEMV / 40-Layer Graph GEMV** | `163.8 / 184.1–193.4 GB/s` | **`162.3–163.4 / 162.5–218.5 GB/s`** | **~100%** |
| **Dual-Rail ConnectX-7 RoCE** (`ib_write_bw -x 3`) | `216.85 Gb/s` | **`216.85 Gb/s`** | **100.0%** |
| **`NCCL 2.30.7` 8 MB AllReduce / `B12X_ROCENANTE`** | - | **`17.92 GB/s`** / `80×` Graph **`1.55 ms`** | Bare-metal class |
| **Guest Random 4 KiB `O_DIRECT` Storage** (`qd=64 / 128`) | `222k–381k / 307k–385k IOPS` | **`179k–204k / 200k–351k IOPS`** (was `17k–56k`) | **up to 91%** raw NVMe |

> **Hardware Caveat (2026-12-08):** Both bare-metal and `vGSP` runs above were
> executed back-to-back on the exact same two Spark hosts while both units were
> experiencing host-level `SW Power Capping` (`spark-0` at `806–825 MHz`,
> `spark-1` at `611 MHz` even on stock bare metal). Absolute throughput scales
> linearly with clock headroom; the `vGSP` / bare-metal ratio directly measures
> virtualization overhead.

---

## 3. Single-Node Turing `TU104` Reference Measurements (2026-12-05)

Measured on **RTX 2080 SUPER Mobile / Max-Q (`TU104`, 80 W TDP, PCIe Gen3 x8)**,
`2048 MiB` vGPU mdev, Ubuntu 24.04 KVM guest (`-vga none`, stock NVIDIA
`570.144`, Host PMA GDDR6 + P0 boost, one uncut `1920×1080@60` session, **zero
MMU faults**):

| Workload | Verified Result (2026-12-05) | Notes |
|---|---|---|
| **GDDR6 Device-to-Device (256 MiB, PyTorch)** | **300.6 GB/s** | Physical Host PMA GDDR6 (`gsp_phys_gddr6_vram=1`) |
| **FP16 4096×4096 GEMM (PyTorch `2.6.0+cu124`)** | **21.79 TFLOPS** | P0 boost (`PERF_BOOST_SET_2X`) |
| **FP32 512×512 GEMM Accuracy** | `max_abs_err = 3.815e-05` (`[PASS]`) | Verified against CPU FP32 reference |
| **vLLM (`Qwen2.5-0.5B-Instruct`, FP16, CUDA Graphs)** | **104.0 tok/s** (B=1) / **439.0 tok/s** (B=4) | `enforce_eager=False`, 4/4 CUDA graphs |
| **CUDA 12.8 Compute Battery** | **15 / 15 PASSED (`bad=0`)** | `1.87–2.31 s` per binary incl. process init |
| **Half-Life 2 (DXVK-Native D3D9Ex → Vulkan 1.4.303)** | **93–114 FPS** (`1920×1080`) | Live City 17 gameplay, zero faults |
| **DOOM OpenGL 4.6 / Vulkan 1.4 (GZDoom)** | **~244 FPS** GL / **~89 FPS** VK (`1920×1080`) | Fullscreen edge-to-edge, zero-copy BAR1 capture |
| **Windows 10 WDDM — Unigine Heaven 4.0 (`572.83`)** | **60–77 FPS** D3D11 / **38+ FPS** OpenGL | Tessellated D3D11 + OpenGL, Looking Glass KVMFR, `0` faults |
| **Windows 10 WDDM — Crysis Remastered (`572.83`)** | **~70–75 FPS** menus/cutscenes (Medium, `1280×800`) | Full desktop-to-Mission-1 beach gameplay + `RESTART LEVEL`, `0` glitches, `0` faults |
| **Multi-Tenant Linux (`tools/test_multi_tenant.py`, `v1.0.0`)** | **4,121.4 GFLOP/s** (1-VM) / **10,101.1 GFLOP/s** (2-VM agg) | D2D `318.33` / `351.75 GB/s`, zero-scrub `leaked_words=0`, noisy-neighbor PASS |

---

## 4. Single-Node DGX Spark `GB10` 3D & Coexistence Measurements (2026-12-07)

Measured on **NVIDIA DGX Spark (`GB10 / GB20B SM 12.1`, `aarch64`, Linux `7.0`)**,
unmodified Ubuntu 24.04 `aarch64` KVM guest (`stock 580.196.07`, P0 `2418 MHz`,
ELPG intact, **`faults: seen=0`**):

| Workload | Verified Result (2026-12-07) |
|---|---|
| **OpenGL 4.6 (`glmark2 1280×720`)** | **Score 1,556** (`shading:phong` **3,139 FPS**, `build` **2,579 FPS**, `bump` **2,544 FPS**, `jellyfish` **587 FPS**) |
| **Vulkan 1.4 (`vkmark 1280×720`)** | **Score 1,204** (`effect2d` **1,276 FPS**, `shading` **1,258 FPS**, `texture` **1,236 FPS**, `cube` **1,135 FPS**) |
| **Simultaneous Triple Coexistence** | OpenGL `jellyfish` (**385 FPS**) + Vulkan `vkcube` + PyTorch CUDA Graphs (`max_err=0.000000`), **0 faults**, **11 ms** clean host hand-back |

---

## 5. Remaining Performance Frontiers

| Frontier | Current State | Improvement Plan |
|---|---|---|
| **Multi-tenant fairness under contention** | Multi-mdev coexistence works; contention fairness unmeasured | Define fairness metrics, run two-VM contention A/Bs, implement quota & TSG fair-share scheduler |
| **Discrete-VRAM `dma-buf` / PCI P2PDMA** | 0FB unified-memory RoCE at 100% BM; guest `dma-buf` currently `0` | Implement guest `dma-buf` export backed by host PCI P2PDMA for zero-copy NIC-to-GDDR6 transfers |
| **Turing pinned hot paths** | Pinned USERD/GPFIFO/PT & 64-deep pipelining proven on GB10B | Port identical pinned fast paths & non-stall IRQ wakeup to Turing/Ampere/Ada discrete GPUs |
| **Automated multi-host A/B CI** | Single-host and 2-node manual A/B suites run per wave | Automate repeatable B/A regression gates across hardware targets |

## 6. Related Pages

* [`P2PDMA-and-RoCE-RDMA.md`](P2PDMA-and-RoCE-RDMA.md): dual-rail ConnectX-7 RoCE RDMA, 2 MiB THP shared RAM, and discrete-VRAM P2PDMA roadmap.
* [`Vhost-Blk-Uring-Storage.md`](Vhost-Blk-Uring-Storage.md): deep dive into `vhost-blk-uring` and `a224386c` optimizations.
* [`Execution-Plane.md`](Execution-Plane.md): pinned fast paths & 64-deep pipelining.
* [`Host-Module.md`](Host-Module.md): internal thread backoff schedules & CPU/TDP hygiene.
