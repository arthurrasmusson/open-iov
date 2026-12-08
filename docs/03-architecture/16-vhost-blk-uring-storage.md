# High-IOPS Virtual Storage (`vhost-blk-uring`)

> **Scope.** How Open-IOV eliminates the QEMU coroutine block-layer bottleneck
> for disk-intensive AI inference and database/checkpoint workloads using
> `tools/vhost-blk-uring/vhost_blk_uring.c` (introduced in commit `a224386c`),
> paired with the companion `vgsp.ko` 64-deep GPFIFO pipelining and idle-spin
> optimizations that raised 2× DGX Spark `DeepSeek-V4.1-Flash-1017` (`TP=2`)
> prefill throughput from `56%–70%` to **96%–103% of bare metal**.
>
> For the companion multi-node GPU + RoCE RDMA and PCI P2PDMA / `dma-buf`
> architecture, see [`15-p2pdma-and-roce-rdma.md`](15-p2pdma-and-roce-rdma.md).

Status: **2026-12-08 (`master @ a224386ce0ae72a16937f1de2385badd60d6281e`)**.

![High-IOPS Virtual Storage: tools/vhost-blk-uring Zero-Coroutine Multi-Queue io_uring Architecture](../../wiki/diagrams/rendered/Open-IOV-Vhost-Blk-Uring-Storage.png)

---

## 1. Interface Stability & Standards Boundary

`vhost-blk-uring` builds exclusively on stable Linux kernel UAPI and the
standardized VirtIO / QEMU `vhost-user` protocol, while the companion kernel
tuning touches observed GPU scheduling parameters:

| Surface | Stability Class | Reference / Observed Version |
|---|---|---|
| Linux `io_uring` (`IORING_SETUP_SINGLE_ISSUER`, `IORING_FEAT_SINGLE_MMAP`, `IORING_OP_READ/READV`) | **Stable Linux UAPI** | [Linux `io_uring` docs](https://docs.kernel.org/userspace-api/io_uring.html) |
| VirtIO 1.x Block & QEMU `vhost-user` Protocol (`SCM_RIGHTS`, `EVENT_IDX`, `MQ`) | **Standardized specification** | [QEMU `vhost-user` spec](https://www.qemu.org/docs/master/interop/vhost-user.html) |
| Linux Transparent Huge Pages (`shmem_enabled=always`, `tmpfs huge=always`) | **Standard Linux MM interface** | [Linux THP docs](https://docs.kernel.org/admin-guide/mm/transhuge.html) |
| Linux `O_DIRECT` Block I/O & `mmap()` Shared Guest RAM | **Standard POSIX / Linux API** | Upstream Linux `6.8`–`7.0` |
| Blackwell GB10B 64-slot `VA_PB_TAIL` & `gsp_phys_verb_gb10b_l2flush=0` | **Observed, not vendor-guaranteed** | Observed on DGX Spark GB10 / NVIDIA `580.178.04` & `580.196.07` (2026-12) |

---

## 2. Empirical Root-Cause Diagnosis (Why Prefill Lagged Before `a224386c`)

During initial 2× DGX Spark `DeepSeek-V4.1-Flash-1017` (`TP=2`) benchmarking,
decode already matched or exceeded bare metal (`100%–110%`), while 8k/32k
prefill lagged at `56%–70%` (`350–512 tok/s` vs. `624–728 tok/s` bare metal).

A controlled A/B experiment isolated the bottleneck immediately:

1. **Compute-only control run:** Running an 8,192-token repeating-n-gram
   prefill (0% KV prefix-cache hit, only `0.03 s` of disk I/O) measured
   **`999.1 tok/s` (`8.20 s`)** inside the `vGSP` VM, proving the GPU +
   `vgsp.ko` + ConnectX-7 RoCE path was already at bare-metal speed.
2. **Real prefill I/O profile:** DeepSeek-V4.1-Flash's 190 GiB disk-resident
   **Engram tables** issue **`374,257` random 4 KiB `O_DIRECT` `io_uring` reads
   per 8k-token prefill**.
3. **QEMU coroutine ceiling:** Under QEMU 8.2's built-in `virtio-blk-pci`
   (`aio=io_uring`, single `iothread`), every single 4 KiB read traverses
   QEMU's coroutine block layer, capping guest random 4 KiB IOPS at
   **`17k–53k IOPS`** (`qd=64`) and **`38k–56k IOPS`** (`qd=128`) on NVMe
   drives natively delivering **`222k–385k IOPS`**, adding `9.6–14.4 s` of
   pure storage latency to every prefill.

---

## 3. Architecture of `tools/vhost-blk-uring/vhost_blk_uring.c`

Commit [`a224386c`](https://git.vgpu.io/open-iov.git/commit/?id=a224386ce0ae72a16937f1de2385badd60d6281e)
introduces a self-contained, 1,300-line, **zero-external-dependency** C
`vhost-user-blk` backend (`BSD-3-Clause`) that removes QEMU completely from
the block I/O data path (QEMU remains on the control socket only for initial
device setup and teardown):

1. **Direct Raw `<linux/io_uring.h>` Syscalls:** Talks directly to
   `__NR_io_uring_setup` and `__NR_io_uring_enter` with zero `liburing`
   dependency, mapping SQ/CQ rings via `IORING_FEAT_SINGLE_MMAP` and
   `MAP_POPULATE`.
2. **One Dedicated `pthread` + One `IORING_SETUP_SINGLE_ISSUER` Ring Per
   Virtqueue (`VHOST_MAX_QUEUES = 16`, `URING_ENTRIES = 1024`,
   `MAX_INFLIGHT = 512`):**
   * Intentionally omits `IORING_SETUP_COOP_TASKRUN` so NVMe IRQ `task_work`
     posts CQEs directly into the shared CQ ring, allowing the worker thread's
     adaptive userspace busy-poll to reap completions with **zero syscalls**.
   * Single-segment requests submit `IORING_OP_READ` / `IORING_OP_WRITE`
     directly; multi-segment scatter/gather chains submit `IORING_OP_READV` /
     `IORING_OP_WRITEV` (up to `VHOST_MAX_IOVS = 128`, supporting
     `VIRTIO_RING_F_INDIRECT_DESC`).
3. **Zero-Copy Shared Guest RAM Mapping:** On `VHOST_USER_SET_MEM_TABLE`, QEMU
   passes the guest RAM file descriptors over the UNIX domain socket via
   `SCM_RIGHTS`. `vhost-blk-uring` `mmap()`s each region directly and translates
   descriptor GPAs via `gpa_to_va()`, so host NVMe DMA lands directly in guest
   2 MiB THP buffers with zero bounce copies.
4. **Automatic `O_DIRECT` + Unaligned Fallback:** Opens the backing block device
   or raw image twice (`fd_direct = O_DIRECT`, `fd_buffered = buffered`). When
   sector offset, total length, and every `iov` base/length are 4,096-byte
   aligned (~99.99% of Engram and `ext4` traffic), requests take `fd_direct`;
   rare unaligned UEFI/superblock probes fall back seamlessly to `fd_buffered`.
5. **Adaptive Busy-Poll & Kick Suppression (`--poll-us`, default `500 µs`):**
   * While a burst is active (`did_work` or `inflight > 0`), the worker
     suppresses guest kick VM exits via `VIRTIO_RING_F_EVENT_IDX`
     (`avail_event = last_avail_idx - 1`) or `VRING_USED_F_NO_NOTIFY`, spinning
     lightly (`yield` on `aarch64`, `pause` on `x86_64`) to keep NVMe fully
     pipelined with zero `eventfd`/`poll()` syscalls.
   * When idle past `idle_poll_ns` (`min(poll_us, 50 µs)`), the worker re-arms
     guest notifications with a full `SEQ_CST` barrier, double-checks
     `avail->idx` to close the lost-wakeup race, and sleeps in `poll()` at
     **0.0% host CPU**.

---

## 4. Companion `vgsp.ko` Kernel Scheduling Improvements (`a224386c`)

During disk-I/O-interleaved prefill on a shared-TDP SoC (like DGX Spark GB10),
idle host CPU spinning steals thermal/power headroom from GPU clocks. Commit
`a224386c` landed four companion kernel improvements alongside
`vhost-blk-uring`:

| Component | Before (`884db8f4`) | After (`a224386c`) | Impact |
|---|---|---|---|
| **GB10B GPFIFO Pipelining** (`gsp_phys_booter.c`, `gsp_phys_verbatim.c`) | 32 × 128 B tail slots in `VA_PB_TAIL` | **64 × 64 B** disjoint tail pushbuffer slots (`GSP_VERBATIM_PIPE_MAX = 64` when `gsp_phys_verb_gb10b_l2flush=0`, 11 dwords = 44 B/tail; 32 × 128 B if `l2flush=1`) | 2× deeper eager prefill submission pipelining without flushing 24 MiB L2 per launch |
| **`verbatim_kthread_fn()` Idle Spin** (`gsp_phys_verbatim.c`) | Armed `250 µs` busy-spin unconditionally after every `2 ms` wait timeout (**33.5%** continuous host CPU burn) | Arm `100 µs` busy-spin **only** on doorbell poke or pumped work; sleep `20 ms` when truly idle (`25–50 µs` inflight, `40–80 µs` busy) | Eliminates idle CPU spin storm & frees shared GB10 SoC TDP for GPU clocks |
| **Physical Status Drain** (`gsp_phys_verbatim.c`) | Called `gsp_phys_status_drain_tick()` on every completed batch | Coalesced to **10 ms** intervals on GB10B alongside wake events | Removes host booter mutex thrashing under high-rate CUDA launches |
| **`gsp-sema-svc` & `gsp_emu_0` Backoff** (`gsp_sema_service.c`, `gsp_emulation.c`) | `gsp-sema-svc` ran `svc_pb_discover` / `svc_apply_pushes` at `msleep(2)` (10% CPU); `gsp_emu_0` polled at `50–150 µs` forever (5.3% CPU) | Skip redundant guest-RAM scans on GB10B once verbatim is active (`msleep(10)`); `gsp_emu_0` adaptive `500–1000 µs` backoff after 50 ms idle (`5.3% -> 0.9%` CPU) | Eliminates 500×/s unnecessary `vfio_dma_rw` sweeps during disk-I/O pauses |

---

## 5. Reproducible Deployment Recipe (DGX Spark GB10 + `vhost-blk-uring`)

```bash
# 1. Build vhost-blk-uring (zero external deps)
make -C tools/vhost-blk-uring

# 2. Configure 2 MiB THP-backed shared tmpfs for guest RAM
echo always | sudo tee /sys/kernel/mm/transparent_hugepage/shmem_enabled
sudo mkdir -p /mnt/vmram
sudo mount -t tmpfs -o size=120G,huge=always tmpfs /mnt/vmram

# 3. Launch vhost-blk-uring pinned to dedicated host cores (avoids vCPU contention)
sudo taskset -c 18,19 ./tools/vhost-blk-uring/vhost-blk-uring \
  --socket /tmp/vhost-model.sock \
  --image /path/to/model-disk.raw \
  --queues 8 --poll-us 500
```

Attach to QEMU alongside the `vgsp` mdev (and optional VFIO ConnectX-7 NICs):

```text
-machine virt,gic-version=3,accel=kvm,memory-backend=mem \
-object memory-backend-file,id=mem,size=117G,mem-path=/mnt/vmram/vgsp-vm.ram,share=on,prealloc=on,prealloc-threads=16,align=2M \
-chardev socket,id=charblk0,path=/tmp/vhost-model.sock \
-device vhost-user-blk-pci,chardev=charblk0,num-queues=8,queue-size=1024
```

---

## 6. Measured Impact (2026-12-08, `master @ a224386c`)

### 6.1 Storage IOPS (Guest Random 4 KiB `O_DIRECT` `io_uring`, DGX Spark)

| Queue Depth | QEMU `virtio-blk-pci` (`aio=io_uring`) | **`vhost-blk-uring` (`a224386c`)** | Host Raw NVMe | Speedup / Parity |
|---|---|---|---|---|
| `qd=64` | `17k–53k IOPS` | **`179k–204k IOPS`** (`314–357 µs` avg) | `222k–381k IOPS` (`288 µs`) | **4×–10×** faster |
| `qd=128` | `38k–56k IOPS` | **`200k–351k IOPS`** | `307k–385k IOPS` | **5×–9×** (**up to 91%** raw NVMe) |

### 6.2 End-to-End 2× DGX Spark `DeepSeek-V4.1-Flash-1017` (`TP=2`, Same-Day A/B)

| Benchmark (`s016-ci`, 0 GPU/MMU faults, 0 XIDs) | Before (`virtio-blk` / `884db8f4`) | After (`vhost-blk-uring` + `a224386c`) | Bare Metal (`nvidia 580.178.04`) | `vGSP` / Bare Metal |
|---|---|---|---|---|
| `smoke.py` (text / tool calling / vision) | 3/3 PASS | **3/3 PASS** | 3/3 PASS | 100% |
| Prefill `8192` tokens (`bench.py`) | `350–512 tok/s` | **`596.2–737.4 tok/s`** (peak `757.7`) | `624.2–728.2 tok/s` | **96%–101%** |
| Prefill `32768` tokens (`bench.py`) | `385–422 tok/s` | **`674.0–706.0 tok/s`** (peak `772.8`) | `688.2 tok/s` | **98%–103%** |
| `C=1` code decode (512 tok greedy) | `13.88 tok/s` | **`12.77 tok/s`** (`40.03 s`) | `9.55 tok/s` (`53.50 s`) | **134%** |
| `C=1` prose decode (512 tok greedy) | `8.88 tok/s` | **`11.73 tok/s`** (`43.56 s`) | `8.15 tok/s` (`62.70 s`) | **144%** |
| `C=2` code decode (512 tok × 2 agg) | `16.91 tok/s` | **`18.54 tok/s`** | `16.41 tok/s` | **113%** |

> **Methodology & Hardware Caveat:** Both bare-metal and `vGSP` runs were
> measured back-to-back on the exact same two DGX Spark hosts on 2026-12-08
> while both units exhibited host-level `SW Power Capping` (`spark-0` at
> `806–825 MHz`, `spark-1` at `611 MHz` even on stock bare metal). Absolute
> throughput scales linearly with clock headroom; the same-day `vGSP` /
> bare-metal ratio directly isolates virtualization overhead.

---

## 7. Related Documentation

* [`15-p2pdma-and-roce-rdma.md`](15-p2pdma-and-roce-rdma.md): Multi-node VFIO ConnectX-7 RoCE RDMA, 2 MiB THP memory sharing, and discrete-VRAM PCI P2PDMA / `dma-buf` architecture.
* [`13-vexecution-plane.md`](13-vexecution-plane.md): Verbatim execution plane, pinned USERD/GPFIFO/PT caches, and 64-deep pipelining.
* [`10-interaction-and-scheduling.md`](10-interaction-and-scheduling.md): Internal thread cadences and lock hierarchy.
* [`../../tools/vhost-blk-uring/README.md`](../../tools/vhost-blk-uring/README.md) & [`../../tools/vhost-blk-uring/vhost_blk_uring.c`](../../tools/vhost-blk-uring/vhost_blk_uring.c): Source code and CLI reference.
