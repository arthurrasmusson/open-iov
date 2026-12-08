# vhost-blk-uring Virtual Storage

> **Scope.** How Open-IOV bypasses QEMU's coroutine block layer with a
> self-contained, zero-dependency, multi-queue Linux `io_uring`
> `vhost-user-blk` daemon (`tools/vhost-blk-uring/vhost_blk_uring.c`, commit
> `a224386c`), plus the companion `vgsp.ko` 64-deep GPFIFO pipelining and
> idle-spin optimizations that brought 2× DGX Spark
> `DeepSeek-V4.1-Flash-1017` (`TP=2`) prefill to **96%–103% of bare metal**.
> Canonical source:
> [`../docs/03-architecture/16-vhost-blk-uring-storage.md`](../docs/03-architecture/16-vhost-blk-uring-storage.md).
> For the companion multi-node GPU + RoCE RDMA and PCI P2PDMA / `dma-buf`
> subsystem, see [`P2PDMA-and-RoCE-RDMA.md`](P2PDMA-and-RoCE-RDMA.md).

Status: **2026-12-08 (`master @ a224386c`)**.

![High-IOPS Virtual Storage: tools/vhost-blk-uring Zero-Coroutine Multi-Queue io_uring Architecture](diagrams/rendered/Open-IOV-Vhost-Blk-Uring-Storage.png)

---

## 1. Interface Stability & Standards Boundary

| Interface | Stability Guarantee | Source / Observed Build |
|---|---|---|
| [Linux `io_uring`](https://docs.kernel.org/userspace-api/io_uring.html) | **Stable Linux UAPI** | Raw `<linux/io_uring.h>` syscalls (`IORING_SETUP_SINGLE_ISSUER`, `IORING_FEAT_SINGLE_MMAP`) |
| [QEMU `vhost-user` Protocol](https://www.qemu.org/docs/master/interop/vhost-user.html) & VirtIO 1.x | **Standardized specification** | `VHOST_USER_SET_MEM_TABLE` (`SCM_RIGHTS`), `VIRTIO_BLK_F_MQ`, `VIRTIO_RING_F_EVENT_IDX` |
| [Linux Transparent Huge Pages](https://docs.kernel.org/admin-guide/mm/transhuge.html) | **Standard Linux MM interface** | `shmem_enabled=always`, `tmpfs huge=always` (`align=2M`, `prealloc=on`) |
| Blackwell GB10B 64-slot `VA_PB_TAIL` & `gsp_phys_verb_gb10b_l2flush=0` | **Observed, not vendor-guaranteed** | Observed on DGX Spark GB10 / NVIDIA `580.178.04` & `580.196.07` (2026-12) |

---

## 2. Why QEMU's Block Layer Bottlenecked Prefill

Early 2× DGX Spark `DeepSeek-V4.1-Flash-1017` (`TP=2`) runs hit bare-metal
parity on decode (`100%–110%`) while 8k/32k prefill lagged at `56%–70%`.
Isolating the GPU via a repeating-n-gram 8k prefill (`0.03 s` disk I/O)
produced **`999.1 tok/s`**, proving the bottleneck was **storage**:

* DeepSeek-V4.1-Flash's 190 GiB disk-backed **Engram tables** issue
  **`374,257` random 4 KiB `O_DIRECT` reads per 8k prefill**.
* QEMU 8.2's built-in `virtio-blk-pci` (`aio=io_uring`) routes every 4 KiB
  request through QEMU's coroutine block layer, capping guest random 4 KiB IOPS
  at **`17k–53k` (`qd=64`)** and **`38k–56k` (`qd=128`)** on physical NVMe
  drives capable of **`222k–385k IOPS`**, adding `9.6–14.4 s` of pure
  storage latency per prefill.

---

## 3. Architecture of `tools/vhost-blk-uring` (`a224386c`)

Commit `a224386c` added **`tools/vhost-blk-uring/vhost_blk_uring.c`**: a
1,300-line, zero-dependency, BSD-3-Clause `vhost-user-blk` daemon that removes
QEMU completely from the block I/O data path:

* **One `pthread` + one `IORING_SETUP_SINGLE_ISSUER` ring per virtqueue** (up
  to 16 queues, 1,024 SQ/CQ entries, 512 inflight per queue), speaking raw
  `<linux/io_uring.h>` syscalls (`IORING_FEAT_SINGLE_MMAP`) with zero
  `liburing` dependency.
* **Zero-syscall CQE reaping during bursts:** Deliberately omits
  `IORING_SETUP_COOP_TASKRUN` so NVMe IRQ `task_work` posts CQEs directly into
  the shared CQ ring where the worker's adaptive busy-poll reaps them with zero
  syscalls.
* **Direct `O_DIRECT` DMA into shared guest RAM:** `mmap()`s guest RAM regions
  received over UNIX socket `SCM_RIGHTS` (`VHOST_USER_SET_MEM_TABLE`), routing
  all 4 KiB-aligned requests (~99.99% of Engram and `ext4` traffic) through
  `fd_direct` (`O_DIRECT`) and falling back seamlessly to `fd_buffered` for
  rare unaligned UEFI/superblock probes.
* **Kick suppression & 0.0% idle CPU:** Suppresses guest kick VM exits via
  `VIRTIO_RING_F_EVENT_IDX` during bursts (`--poll-us 500`), then re-arms
  notifications with a `SEQ_CST` barrier and sleeps in `poll()` when idle.

---

## 4. Companion `vgsp.ko` Kernel Scheduling Improvements (`a224386c`)

Alongside `vhost-blk-uring`, commit `a224386c` eliminated host CPU / SoC TDP
contention during disk-I/O-interleaved prefill and doubled eager launch
pipelining on GB10B:

* **64-deep GPFIFO pipelining (`kernel/gsp_phys_booter.c`, `gsp_phys_verbatim.c`):**
  When `gsp_phys_verb_gb10b_l2flush=0` (default on hardware-coherent GB10B),
  each tail pushbuffer is 11 dwords (`44 B <= 64 B`), fitting **64 disjoint
  64-byte slots** inside the 4 KiB `VA_PB_TAIL` page (`GSP_VERBATIM_PIPE_MAX =
  64`, doubling depth from 32).
* **Idle busy-spin storm eliminated (`verbatim_kthread_fn`):** Arms its
  `100 µs` spin window **only** when a doorbell poke or pumped batch occurred
  (sleeping `20 ms` when idle instead of burning `33.5%` host CPU spinning
  after every `2 ms` wait timeout).
* **10 ms coalesced physical status drain** (`gsp_phys_status_drain_tick`)
  preventing host booter mutex thrashing during high-rate prefill.
* **Idle housekeeping backoff:** `gsp-sema-svc` skips redundant guest-RAM push
  scans on GB10B while verbatim is active (`msleep(10)`), and `gsp_emu_0`
  backs off to `500–1000 µs` when idle (`5.3% -> 0.9%` host CPU).

---

## 5. Verified Measurements (2026-12-08, `master @ a224386c`)

| Metric (2× DGX Spark, same-day A/B, 0 GPU/MMU faults) | Before (`virtio-blk` / `884db8f4`) | After (`vhost-blk-uring` + `a224386c`) | Bare Metal (`nvidia 580.178.04`) | `vGSP` / Bare Metal |
|---|---|---|---|---|
| Guest Random 4 KiB `O_DIRECT` (`qd=64`) | `17k–53k IOPS` | **`179k–204k IOPS`** (`314–357 µs`) | `222k–381k IOPS` (`288 µs`) | up to 92% |
| Guest Random 4 KiB `O_DIRECT` (`qd=128`) | `38k–56k IOPS` | **`200k–351k IOPS`** | `307k–385k IOPS` | **up to 91%** |
| DeepSeek-V4.1-Flash Prefill `8192` | `350–512 tok/s` | **`596.2–737.4 tok/s`** (peak `757.7`) | `624.2–728.2 tok/s` | **96%–101%** |
| DeepSeek-V4.1-Flash Prefill `32768` | `385–422 tok/s` | **`674.0–706.0 tok/s`** (peak `772.8`) | `688.2 tok/s` | **98%–103%** |
| DeepSeek-V4.1-Flash `C=1` Code Decode | `13.88 tok/s` | **`12.77 tok/s`** (`40.03 s`) | `9.55 tok/s` (`53.50 s`) | **134%** |
| DeepSeek-V4.1-Flash `C=1` Prose Decode | `8.88 tok/s` | **`11.73 tok/s`** (`43.56 s`) | `8.15 tok/s` (`62.70 s`) | **144%** |
| DeepSeek-V4.1-Flash `C=2` Code Decode | `16.91 tok/s` | **`18.54 tok/s`** | `16.41 tok/s` | **113%** |

*(Hardware note: both bare-metal and `vGSP` runs were measured back-to-back on
the same two Spark units on 2026-12-08 under identical host-level `SW Power
Capping`; the ratio isolates virtualization overhead directly.)*

---

## 6. Related Pages

* [`P2PDMA-and-RoCE-RDMA.md`](P2PDMA-and-RoCE-RDMA.md): multi-node dual-rail ConnectX-7 RoCE RDMA and discrete-VRAM PCI P2PDMA / `dma-buf`.
* [`Performance.md`](Performance.md): full Turing + Blackwell benchmark tables.
* [`Execution-Plane.md`](Execution-Plane.md): pinned hot paths & 64-deep pipelining.
* [`Host-Module.md`](Host-Module.md): internal threads, backoff schedules & lock DAG.
* [`../docs/03-architecture/16-vhost-blk-uring-storage.md`](../docs/03-architecture/16-vhost-blk-uring-storage.md): full build, `tmpfs`, and QEMU deployment commands.
