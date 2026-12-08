# GSP and GSP-RM

> The GPU System Processor hosts NVIDIA's Resource Manager in firmware. Since
> Turing, the guest driver's management path is *talking to that firmware*, not
> to silicon. This document explains that architecture and the interface we
> emulate.

## 1. What the GSP is

The **GSP** is a small embedded RISC-V processor (RV64IMAC) inside NVIDIA GPUs.
It runs a firmware image (for the 570.144 generation, a ~28 MB ELF) that
contains, among other things, a full port of NVIDIA's **Resource Manager (RM)**
: the component that owns GPU initialization, memory, engines, interrupts and
scheduling.

Why this matters: a GPU driver as complex as NVIDIA's is not written to
program silicon directly. It is written to talk to an **RM**, and on modern
GPUs a *copy* of the RM runs on the GSP. The driver is then an **RM client**:
it issues requests, receives callbacks, and observes state through a
well-defined protocol.

```
   ┌──────────────────────────── GUEST ────────────────────────────┐
   │  nvidia.ko                                                   │
   │    RM client path ── RPC ──┐                                  │
   │    GSP boot code           │                                  │
   └────────────────────────────┼──────────────────────────────────┘
                                │  shared memory queues + doorbells
   ┌────────────────────────────┼──────────────────────────────────┐
   │  GSP (firmware, RISC-V)    │                                   │
   │    RM core (RMCore)  ◄─────┘                                   │
   │    RM API  (object model, clients, handles)                    │
   │    Resource server (resserv): allocation & lifetime            │
   │    Memory manager, GMMU, FIFO/runlist, interrupts, PMU         │
   └───────────────────────────────────────────────────────────────┘
```

## 2. GSP Boot: Turing FWSEC/Booter vs. Blackwell SEC2 EMEM COT v2

Open-IOV supports **two distinct physical and emulated GSP boot architectures**,
both observed on stock NVIDIA driver/firmware stacks (vendor-internal boot
protocols; no forward/backward compatibility guarantee across major GPU
generations):

### 2.1 Turing (`TU104`, observed on `570.144`, `x86_64`)
1. **WPR2 setup**: carve a firmware-protected region of VRAM and write
   descriptors into BAR0 registers (`wiki/WPR-Management.md`).
2. **FWSEC**: verify firmware signatures and program FRTS (`errorCode = 0`).
3. **SEC2 Booter Load**: boot ROM loads the signed RISC-V image into WPR2 and
   halts with `MAILBOX0 = 0`.
4. **RISC-V Start & CPU Sequencer**: RISC-V reports active
   (`RISCV_STATUS = 0x00000035`), sends event `0x1002`
   (`NV_VGPU_MSG_EVENT_GSP_RUN_CPU_SEQUENCER`), then `GSP_INIT_DONE` (`0x1001`).

### 2.2 Blackwell SoC (`GB10 / GB20B`, observed on `580.178.04` / `580.196.07`, `aarch64`)
Blackwell GB10B (`0FB` coherent unified LPDDR5X, no discrete GDDR VRAM) replaces
the Turing FWSEC/Booter sequence with **SEC2 EMEM Chain-of-Trust v2 (COT v2)**:
1. **Sysmem WPR & Boot Args:** `GspFwWprMeta` (`gsp_fw_heap_size = 0x08500000`,
   133 MiB; `vgaWorkspaceSize = pmuReservedSize = nonWprHeapSize = 0`) and
   `GSP_FMC_BOOT_PARAMS` live in coherent host/guest sysmem alongside the
   `.fwsignature_gb20y` signature extracted from `580.178.04/gsp_ga10x.bin`.
2. **SEC2 EMEM MCTP+NVDM Packet:** The driver writes a single `NVDM_TYPE_COT`
   (`0x14`) payload (`version=1`, 384 B signature, 384 B public key, 48 B
   SHA-384 hash, FMC sysmem offset, boot args offset) into SEC2 EMEM
   (`NV_PSEC_EMEMC(0) = 0x840ac0`, `EMEMD(0) = 0x840ac4`, `QUEUE_HEAD/TAIL =
   0x840c00/0x840c04`).
3. **GSP-FMC → GSP-RM & Eager Golden GR0:** SEC2 verifies COT v2 and boots
   GSP-FMC → GSP-RM (`GSP_INIT_DONE`). On physical GB10, `vgsp.ko` immediately
   builds the golden GR0 context image inside `gsp_phys_backend_static_probe()`
   before GR-ELPG power-gating can fire (~10–15 s idle), keeping ELPG enabled
   with zero register corruption (`fe1b99cd`).
4. **Clean Suspend & Rebind:** `UNLOADING_GUEST_DRIVER` (fn `47`) suspends the
   real GSP-RM (`MAILBOX0 = 0x80000000`) in **~11 ms** on GB10B (**~229 ms** on
   TU104), tearing down WPR2 so the stock host `nvidia` driver rebinds without
   rebooting.

![Open-IOV Dual-Mode GSP-RM Control Plane](../../wiki/diagrams/rendered/Open-IOV-GSP-Dual-Mode-Protocol.png)

The cross-component concurrency detail (pinned `cmdq` header, 10 ms coalesced
status drain, 24-slot reply headroom, lock DAG) is in
[`09-full-system-picture.md`](09-full-system-picture.md) and
[`10-interaction-and-scheduling.md`](10-interaction-and-scheduling.md).

## 3. The transport: message queues and RPC

GSP-RM's transport is a shared-memory message queue pair:

```
  guest system memory (allocated by the guest driver, registered with us)
  ┌───────────────────────────────┐
  │ command queue (guest→"GSP")   │  512 KB element ring, 4 KB elements
  ├───────────────────────────────┤
  │ status queue  ("GSP"→guest)   │  512 KB element ring
  └───────────────────────────────┘
     + a page table describing the queue pages (the buffer is
       NV_MEMORY_NONCONTIGUOUS: each 4 KB page is an independent allocation)
```

Each element begins with a transport header (`authTag`, `aad`, checksum,
sequence, element count) followed by an **RPC message**:

```
struct rpc_message_header_v {
    u32 header_version; u32 signature; u32 length; u32 function;
    u32 rpc_result; u32 rpc_result_private; u32 sequence;
    union { u32 spare; u32 cpuRmGfid; };
};   // 32 bytes; payload follows in a union of message structs
```

Observations worth knowing (all verified on live hardware):

* `length` is `sizeof(header) + sizeof(fixed message struct)`, for messages
  with variable payloads (e.g. `GSP_RM_ALLOC` with parameters) it does **not**
  include the parameters. Do not use it to bound a payload.
* Function numbers are a flat enum shared by several protocols
  (GSP-client RPCs, vGPU plugin RPCs). Examples observed from a stock 570.144
  guest: `SET_GUEST_SYSTEM_INFO` (1), `FREE` (10), `UNLOADING_GUEST_DRIVER`
  (47), `GET_GSP_STATIC_INFO` (65), `UPDATE_BAR_PDE` (70),
  `CONTINUATION_RECORD` (71), `GSP_SET_SYSTEM_INFO` (72), `SET_REGISTRY` (73),
  `GSP_RM_CONTROL` (76), `GSP_RM_ALLOC` (103).
* Timing matters: a reply must be matched to the request sequence number;
  the driver runs a reply-matching state machine, and a slow reply is
  indistinguishable from a hang.

## 4. RMCore, RM API and the resource server

Three concepts from the RM show up constantly in traces and in the guest's
driver. Understanding them makes every log readable.

### 4.1 RMCore

RMCore is the object system. Everything in the RM is an **object** with:

* a **class** (a 32-bit class ID, e.g. `0x2080` = `NV20_SUBDEVICE_0`,
  `0x906f`-family = channels, `0xc46f` = `TURING_CHANNEL_GPFIFO_A`),
* a **handle** allocated in a per-client handle space (e.g. `0xc1d00002`),
* a **parent** object (forming a tree rooted at a client).

Traces of `GSP_RM_ALLOC` are therefore traces of object creation, and traces
of `GSP_RM_CONTROL` are method calls on those objects.

### 4.2 RM API

The **RM API** is how in-kernel components (and user space via ioctls) allocate
objects and call controls. Two important variants exist in the client:

* `Alloc`: allocates an object with an implicit handle,
* `AllocWithHandle`: the caller chooses the handle.

For a GSP client, the *kernel-internal* API table is overridden so that some
calls become RPCs while others are handled locally. Knowing which is which is
the difference between "we see it in the trace" and "we must derive it another
way". Notably, memory objects are allocated **locally by the client RM** (the
pages are guest RAM), while *server-owned* ranges (see §5) are managed by the
GSP.

### 4.3 Resource server (`resserv`)

The resource server is the allocation authority: it owns the handle spaces,
enforces privileges, and tracks object lifetimes. Its directives include flags
that matter to us, for example `RMAPI_ALLOC_FLAGS_SERIALIZED` (the parameters
in an RPC are a serialized form that must be deserialized by the receiver) and
`RMAPI_ALLOC_FLAGS_SKIP_RPC` (the allocation is handled locally and never
reaches the server).

## 5. The client/server split (and why page tables are ours)

Modern RM has a **client/server** architecture:

* The **client** (guest `nvidia.ko`) owns per-process state and submits work.
* The **server** (GSP-RM on the GPU, under our emulation) owns GPU-global
  state: routing, page tables, scheduling domains, engine configuration.

For virtualized/partitioned setups, the client tells the server which VA
ranges it wants the *server* to own, and the server manages the deeper page
table levels for those ranges. We receive this contract explicitly in the
`NV90F1_CTRL_CMD_VASPACE_COPY_SERVER_RESERVED_PDES` control, which carries the
**physical addresses of the client's page-table levels** plus the VA range and
page shifts they cover:

```
levels[0] phys=0x1297ac000  pageShift=47   (root page directory)
levels[1] phys=0x1297ad000  pageShift=38
levels[2] phys=0x1297ae000  pageShift=29
```

In a real system, the server then *fills in* the lower levels for
server-owned ranges; the client never writes them. This is a central fact for
the forwarding work: **when the guest's UVM asks the "GPU" to map memory, the
mapping is expected to materialize in page tables that only we can write.**

## 6. Event channels and notifications

Beyond request/reply, the guest needs asynchronous events:

* **Event objects** (`NV01_EVENT_*` classes) are created by the client and
  registered with a *notification* configuration: MSI-X vector, or a memory
  "semaphore" the GPU can write.
* **Completion events** are delivered when objects change state (channels
  finish work, errors occur).
* `cl2080_notification.h` documents the notification layout; the emulation
  must deliver exactly the bit/handle/state triple the guest expects, on the
  exact vector.

Our MSI-X path is: emulation thread → `eventfd` → KVM → guest interrupt
vector. The PBA (pending bit array) is emulated so a masked vector's interrupt
is not lost.

## 7. What We Emulate & Forward Today (2026-12-08, `master @ a224386c`)

| Layer | Status | Notes & Observed Version Basis |
|---|---|---|
| GSP boot state machine (emulated + physical) | ✅ Live | Turing FWSEC/Booter (`570.144`) & Blackwell SEC2 EMEM COT v2 (`580.178.04`/`580.196.07`); clean 11–229 ms unload & host rebind |
| Message queue transport & pinned `cmdq` | ✅ Live | Non-contiguous queue PT, pinned `cmdq` header (`51,257 -> 0` `vfio_dma_rw` reads during prefill), 24-slot reply headroom in 63-slot `statq` |
| Multi-frame `CONTINUATION_RECORD` (fn `71`) | ✅ Live | Sequence-checked TX/RX (`rpc_sequence = tx_seq_num` on 580+ host RPCs; `sequence++` per guest continuation frame) for >64 KiB controls (e.g., `0x2080e0af` GPC lock, `0x2080a637`) |
| Static info & controls (`GSP_RM_CONTROL` 76) | ✅ Live | Backend-seeded static config + filtered forwarding (blocks slow `0x2080a6xx` PMGR polls & host-only `0x20801360` carveout queries on GB10B; sets `bDisableCompbitBacking=1` on TU104) |
| Object allocation (`GSP_RM_ALLOC` 103) | ✅ Live | Tracks clients, devices, VASpaces, TSGs, ContextShares, channels (`0xc46f`/`0xca6f`), GR/Compute/CE classes (`0xc597`/`0xc5c0`/`0xc5b5` and `0xce97`/`0xcec0`/`0xcab5`), and returns `NV_ERR_NOT_SUPPORTED` for `GF100_DISP_SW` (`0x9072`) |
| Event / notification delivery & non-stall IRQs | ✅ Live | Emulated MSI-X via `eventfd`/`irqfd`, 10 ms coalesced RM wake events, plus GB10B hardware non-stall IRQ wakeup (`CPU_INTR` W1C/W1S) |
| Real execution & page-table mirroring | ✅ Live | Verbatim execution on 28 GR0 / 32 CE physical lanes via 4-level Turing / 5-level Blackwell VAS mirrors ([`13-vexecution-plane.md`](13-vexecution-plane.md)) |
| Adversarial RPC fuzzing & strict quota enforcement | 🟡 Active | Required hardening milestone before untrusted multi-tenant production |

## 8. Where the firmware analysis lives

* `wiki/GSP-570.144W-Firmware-Analysis.md`: how the 28.5 MB image was
  decompiled, RPC dispatchers located, jump tables mapped.
* `wiki/Address-Reference.md`: firmware addresses for structures, functions
  and tables.
* `wiki/RPC-Message-Format.md`, `wiki/GSP-RPC-Emulation.md`: protocol details.
* `wiki/WPR-Management.md`: write-protected region semantics during boot.
* `kernel/gsp_rpc_client.c`: the firmware-derived handlers expressed as C.
