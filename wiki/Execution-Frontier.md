# The Execution Frontier

> **Evidence-led map of Open-IOV's execution pipeline and current engineering
> leading edge.** The entire CUDA compute and 3D graphics launch chain now
> executes **verbatim** on physical Turing (`TU104`) and Blackwell (`DGX Spark
> GB10`) silicon at bare-metal parity. This page summarizes the proven 11-stage
> launch chain, the observability discipline, and the **current 2026-12-08
> leading edge** (security hardening, multi-tenant enforcement, discrete
> `dma-buf`, Windows WDDM, and broader GPU profiles). Canonical source:
> [`../docs/04-implementation/03-execution-frontier.md`](../docs/04-implementation/03-execution-frontier.md).

Status: **2026-12-08 (`master @ a224386c`)**.

---

## 1. The 11-Stage Execution Chain (All Stages `[live]`)

| # | Stage | Status (2026-12-08) | Mechanism (`master @ a224386c`) |
|---|---|---|---|
| 1 | Guest builds launch / draw method stream | `[live]` | Unmodified `libcuda.so`, `libnvidia-glcore`, `nvidia_icd.json` |
| 2 | Guest appends GPFIFO entry + updates `USERD GP_PUT` + rings BAR0 doorbell | `[live]` | Standard stock `nvidia.ko` submission |
| 3 | Host wakes & reads channel state | `[live]` | Lockless `verbatim_doorbell_pokes` → `gsp-verbatim` kthread (`<2 µs`); pinned `USERD` (`0.22 µs`) & pinned `GPFIFO` (`0.62 µs`) |
| 4 | Host syncs guest GMMU page tables | `[live]` | 4-level Turing VER2 (8 GiB, GDDR6 PMA) / 5-level Blackwell VER3 (128 GiB, 2 MiB `PD0.big` + SMMUv3 `sg_table`), `pt_cache_ht`, `pte_smart`, sparse PTEs |
| 5 | Host sanitizes & submits verbatim batch | `[live]` | 28 GR0 + 32 CE physical lanes, shared host TSG + ContextShare, 64-deep GB10B pipelining, `NV902D` Z-clear guard |
| 6 | Physical PBDMA fetches guest pushbuffer | `[live]` | Direct hardware fetch at native guest GPU VAs |
| 7 | Front-end executes methods & QMD / 3D pipeline state | `[live]` | Full compute QMD, 3D rasterization, Geometry & Mesh shaders, MME macros |
| 8 | Hardware context switch loads channel state | `[live]` | Turing golden context; Blackwell eager golden GR0 (ELPG intact) |
| 9 | Physical GR0 / CE executes workload at P0 boost | `[live]` | Turing `21.79 TFLOPS` / `300.6 GB/s` / `244 FPS`; GB10 `67.3 TFLOPS` FP8 / `glmark2` 1,556 / 2-node DeepSeek `96–103%` BM prefill |
| 10 | Hardware authors guest & host release semaphores | `[live]` | Engine-authored completion words (`11–20 µs`); Blackwell `CA6F` tail-sem ring wrap |
| 11 | Host wakes guest synchronization waiters | `[live]` | GB10B hardware non-stall IRQ (`CPU_INTR`, `~4.1 ms` `Event(blocking=True)`) + coalesced RM events / MSI-X |

---

## 2. Where the Leading Edge Is Today (2026-12-08)

With single-VM compute, single-VM 3D graphics, multi-architecture Linux
(`x86_64` + `aarch64`), and multi-node 2× DGX Spark inference all `[live]` with
zero faults, the active engineering frontier has shifted decisively to five
hardening and breadth fronts:

1. **Adversarial security hardening (P4, top priority):** Fuzzing guest GSP-RM
   RPCs, pushbuffer sanitizers, BAR1 GMMU walks, and VAS mirroring; proving
   per-channel fault reset containment so a hostile guest cannot wedge peers or
   the host kernel.
2. **Strict multi-tenant quotas & fair-share scheduling (P4):** Enforcing hard
   per-mdev physical VRAM caps, fair-share GPU scheduling across concurrent VMs,
   and multi-VM 3D rendering (M-GL5): see
   [`GMMU-Multi-Tenant-Protection.md`](GMMU-Multi-Tenant-Protection.md).
3. **Discrete-VRAM `dma-buf` / PCI P2PDMA export (P5):** Raising guest
   `CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED` from `0` to `1` backed by host Linux
   PCI P2PDMA for discrete GPUDirect RDMA (unified-memory RoCE already runs at
   100% bare metal, see [`P2PDMA-and-RoCE-RDMA.md`](P2PDMA-and-RoCE-RDMA.md)).
4. **Windows WDDM / DirectX 11/12 guests (P5):** Unmodified `nvlddmkm.sys`
   bring-up ([`DirectX.md`](DirectX.md)).
5. **Broader GPU profiles & non-KVM hypervisors (P5/P6):** Expanding native
   support across Ampere/Ada/Hopper/Blackwell (alongside community work such as
   `luke/open-iov-3090-rs`) and Xen/Qubes Air/OpenXT transport backends.

---

## 3. Observables & Claim Discipline

Every execution claim in Open-IOV obeys strict observability rules:
* **End-to-end guest verification (`bad=0`, `max_abs_err < 1e-3`, `smoke.py`
  3/3 PASS, decoded video pixel audits)** is required: front-end cursor
  movement alone never proves execution.
* **Zero host GPU/MMU faults and zero XIDs** across the entire run, plus clean
  GSP-RM suspend and host `nvidia` driver rebind on teardown.
* **Offline simulator (`risc-v-gsp-rm-debugger`)** proves instruction and
  memory semantics (L0/L1) only: never timing or silicon acceptance.

## 4. Related Pages

* [`Execution-Plane.md`](Execution-Plane.md) · [`Graphics-Execution.md`](Graphics-Execution.md) · [`P2PDMA-and-RoCE-RDMA.md`](P2PDMA-and-RoCE-RDMA.md) · [`Vhost-Blk-Uring-Storage.md`](Vhost-Blk-Uring-Storage.md) · [`Project-Status.md`](Project-Status.md)
