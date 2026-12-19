# Open KV Cache GPU isolation profile v1

**Experimental, default off.** A connector registers existing buffers once per
rank. `vgsp.ko` resolves the executing context and owns the mapping and
submission decisions. LightBits Labs' independent `vllm-fort` is one reference
consumer. The serving engine, scheduling algorithm and data connector remain
outside the provider. [Design background](14-multi-tenant-gmmu-protection.md)
and [Tokenium: All You Need Is MMU](https://vgpu.io/blog/tokenium-all-you-need-is-mmu/).

![The two control routes and independent GPU roots](../../wiki/diagrams/rendered/Open-IOV-Open-KV-Control.png)

## 1. Threat model and adoption

* The host, guest kernel/driver, admission service and connector are trusted.
  The service selects the effective tenant, agent session, logical namespace
  and epoch. The profile adds a worker generation and one rank in a TP group.
  Use a fresh generation for a new allocation lifetime. Do not accept identity
  fields from requests. The kernel cannot authenticate a remote tenant or
  distinguish requests sharing one CUDA context.
* A rank uses a distinct process, one GPU VAS and fixed private cache. Different
  domains may use the same numeric virtual addresses or logical block IDs.
  Cross-domain writable or read-only aliases are not supported. A VER2 bit 6
  or VER3 PCF `[7:3]` value is not a proof of read-only enforcement. CPU spill,
  external cache access, remote DMA, timing, denial of service, attestation,
  and a compromised host or guest OS are outside this profile.
* This is a proposed extension, not an assigned Open KV Cache command or a
  storage conformance level. A connector keeps ordinary metadata and storage
  semantics. The following tag and encoding belong to the GPU profile only.

## 2. Direct control ABI

The normative declarations are in
[`vgsp_open_kv.h`](../../kernel/include/vgsp_open_kv.h). Integers are little
endian, no native pointers. The host virtual GPU requires the existing host
video gate. Only GB10 with 4 KiB host pages and the full system-memory mirror
can bind. The research build flag is `VGSP_EXP_KV_ISOLATION=1`; an operator
must also opt in at module load with `vgsp_exp_kv_isolation=1`. Both default
off. No code in vLLM, the GPU driver, firmware or hypervisor is patched.

| Offset | Request (512 bytes) |
| --- | --- |
| 0 | `OKV1`, u32 IEEE CRC32 over the whole request with the CRC word zeroed |
| 8 | u64 fresh nonzero nonce, u64 opaque provider lease (zero for discovery and first bind) |
| 24 | u32 sequence, u16 operation, u16 used TLV bytes |
| 32 | u64 collective mask: all rank bits for commit/stop, otherwise zero |
| 40 | First TLV: u16 `0xf601`, u16 value length `52 + 16*N`, u32 PID |
| 48 | Five nonzero u64 handles: tenant, agent session, logical namespace, epoch, generation |
| 88 | u16 rank, u16 ranks (1..64), u32 flags (zero only) |
| 96 | 1..26 ordered disjoint `(u64 GPU VA, u64 size)` pairs, 4 KiB aligned, nonzero, total ≤16 GiB |
| then | Opaque `(u16 tag, u16 length, value)` metadata in original order. No zero tag, duplicate domain, truncation or nonzero tail. |

`PROBE=0` carries no TLVs, sequence, mask or lease. `PREPARE=1` starts at
sequence 1. Each later command increments by exactly one, echoes the lease,
and repeats all TLVs byte-for-byte. `COMMIT=2` activates a prepared binding,
`AUDIT=3` rechecks an active one, `STOP=4` fences it, `ABORT=5` quarantines it.
The trusted connector compares identity, phase and transport over its existing
rank group. The provider checks mask completeness and local GPU state. A mask
does not independently authenticate another physical host.

Receipt (48 bytes): `OKVR`, s32 status (0 or negative errno), u64 nonce,
u64 lease, u32 request CRC, u32 covered 4 KiB pages, u16 compute and u16 copy
channel counts, u16 state (0 idle, 1 prepared, 2 active, 3 draining,
4 quarantined), u16 transport (1 host, 2 guest), u32 successful submissions,
u32 IEEE CRC32 of the preceding 44 bytes. Error receipts omit grants. A
transport success, CRC or aggregate statistic never grants permission.

### Host

One `/dev/vgsp-kv` open per worker. `VGSP_OKV_SUBMIT` is
`_IOW(0xb7, 0x56, struct vgsp_okv_request)` (`0x4200b756` on Linux arm64 and
x86-64). The driver copies a single immutable request. Read exactly one
receipt before another ioctl. The file is bound to the opener's address
space and process. A different process or an exec cannot inherit authority.
Only trusted workers may open this device (default mode 0600).

### Dedicated VM

An ordinary guest syscall does not reach the host. The SDK serializes the
same `_IOW` word and request via the virtual GPU's **PCI config** vendor
capability. It does not issue a literal `ioctl(2)` inside the guest. Config
cycles target the existing VFIO region. No userspace helper, guest kernel
extension, physical device command or mapped BAR write participates.

1. On the emulated GB10 function check `10de:2e12`, MSI-X next pointer
   `0xb1=0xc0`, capability header `0x01400009` at `0xc0` and `OKV1` at `0xc4`.
2. One trusted issuer per mdev. Write `OKV1` to `0xc8`, then 128 little-endian
   dwords to `0xcc`. Write the ioctl number to `0xc8` to commit once. Read
   the 48-byte result at `0xd0`. The FIFO is per device, resets on VFIO reset
   and close, and rejects partial, repeated or overlong transactions.
3. The last config write is the intended VM exit. Verify a matching receipt
   **and** a `guest_commands` delta on the corresponding host. A stock guest
   may lack permission to access PCI configuration or the platform may mask
   a capability. Refuse rather than falling back to another route. No live
   guest exit has yet been verified for this interface.

## 3. Provider decisions

The [transport](../../kernel/vgsp_kv_isolation.c) uses the same
[parser and transition rules](../../kernel/vgsp_open_kv_core.h) on both
paths. No payload may supply physical addresses, channel handles or a root.

1. [The execution guard](../../kernel/vgsp_kv_verbatim.h) matches the
   scoped PID to a unique ready VAS and real GR and CE lanes. The host uses
   the kernel TGID. A guest PID is a selector within one trusted, dedicated
   mdev. A mismatched PID namespace or multiple candidate VASes fails closed.
2. It checks installed leaves and DMA addresses, including every subpage of a
   GB10 2 MiB leaf. It reserves host PFNs, then scans the existing mirrors for
   aliases under their individual locks. Conflicting roots, duplicate frames,
   holes or incomplete coverage roll back the whole preparation. New DMA
   mappings check PFNs before either the 4 KiB or 2 MiB installation path.
3. Under the execution lock the guard checks the active generation, root,
   worker and physical lane just before submission. Faults, channel loss,
   root changes, and changes to the protected mappings fence the binding.
   No control ioctl or collective is performed per token. This does not
   establish zero overhead: reservation, an initial scan, submission checks,
   audits and pinned memory all have costs to measure.
4. `STOP` requires an idle rank and matching page and channel evidence, then
   synchronously revokes the bound 2 MiB / 4 KiB GPU PTEs, issues an explicit
   hardware TLB invalidation (`gsp_phys_hw_tlb_invalidate`), unmaps SMMU/IOMMU
   DMA mappings, and zero-scrubs + verifies every protected page. Post-runner
   VAS teardown (`verbatim_vas_mirror_teardown_locked`) completes hardware VAS
   destruction and cleanly retires drained, verified-scrubbed leases (host
   placements additionally require `page_count == 1` and zero CPU mappings,
   reaping on `/dev/vgsp-kv` release). Retired generation watermarks remain
   enforced (`-ESTALE`) and are exported via `/sys/class/misc/vgsp-kv/retired`.
   Abnormal exits, faults, `ABORT`, or failed invalidation/scrub remain
   quarantined until backend shutdown. Eight active guards and 32 GiB of
   cumulative active reservations bound this experiment.

## 4. Reproduce and audit

```sh
make -C userspace/tests test-kv
make -C kernel VGSP_DEBUG=0 VGSP_EXP_HOST_VIDEO=1 VGSP_EXP_KV_ISOLATION=1 W=1
make -C kernel VGSP_DEBUG=0 VGSP_EXP_HOST_VIDEO=1 VGSP_EXP_KV_ISOLATION=1 elf-audit
```

`test_vgsp_open_kv` exercises framing, scope, rank masks, sequence, PCI FIFO
and receipts. `--vector` emits a deterministic request/receipt pair, SHA256
`b54f312fdf4a5159a189fad6ef056cb510132a7f536e4fdf690f998a6279ba62`.
`test_vgsp_kv_guard` compiles the same guard against fixture roots and
pages. `test_vgsp_kv_isolation` covers the historical mailbox policy model
and PTE decoders, not a live command path. All three are offline.

For a supervised trial follow [engineering operations](../eng-ops.md).
Collect `/sys/class/misc/vgsp-kv/{stats,evidence}` on the enforcing hosts,
the boot and module identity, fault logs, actual request outputs and timings,
and teardown evidence. The root-only evidence rows identify hardware VAS
slots, lease and rank, page and channel counts, state and submissions. Compare
identical input/output streams on the same optimized engine. Prove private
prefix reuse, disjoint domains, containment and clean retirement separately.
The older VM serving reference and CPU tests do not certify these properties.

Adjacent `PRIVATE-OPEN-KV.md` is part of the private analysis when available.
