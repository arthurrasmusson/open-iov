# GMMU Multi-Tenant Protection

> **Defense-in-depth isolation model for sharing one physical GPU across
> multiple VMs and AI tenants.** Condenses the canonical isolation architecture
> in [`../docs/03-architecture/14-multi-tenant-gmmu-protection.md`](../docs/03-architecture/14-multi-tenant-gmmu-protection.md)
> (covering multi-mdev isolation, per-tenant GMMU page directories, and
> PagedAttention / KV-cache separation for vLLM / High Assurance Platform + AI).

Status: **`v1.0.0` (2026-12-11)**; **Layer 1 (KVM + IOMMU/SMMU)** is
hardware-enforced, and **Layer 2/3 multi-tenant controls** (sysfs global VRAM
budget + overcommit rejection, per-tenant GDDR6 PMA / VAS / TSG isolation,
post-teardown VRAM zero-scrub `leaked_words=0`, and 2-VM noisy-neighbor fault
containment) are verified live via `tools/test_multi_tenant.py`. Independent
third-party security auditing and continuous adversarial fuzzing remain
recommended before exposing hosts to hostile untrusted multi-tenant guests.

![Open-IOV Multi-Tenant Isolation Model: Defense-in-Depth Across IOMMU, mdev and GMMU](diagrams/rendered/Open-IOV-Multi-Tenant-Isolation.png)

---

## 1. Three-Layer Isolation Architecture

| Layer | Enforcer | Guarantee | Current State (`v1.0.0`, 2026-12-11) |
|---|---|---|---|
| **Layer 1: Hypervisor & Platform Silicon** | KVM (VT-x / AMD-V / ARM EL2), EPT/Stage-2, Platform IOMMU / ARM SMMUv3 + VFIO Containers | Hardware-enforced separation of guest CPU state and guest RAM DMA domains | `[live]` enforced by silicon |
| **Layer 2: `vgsp.ko` Mediation Boundary** | Per-mdev state, global sysfs VRAM budget enforcement (overcommit rejected), VFIO pin bounds, O(1) ownership hash (`verbatim_page_ht`), `GSP_VERBATIM_AP_PT`/`LANE` unmap segregation, carveout isolation (`0x20801360`), method/kind sanitization | Prevents guest-crafted RPCs, page tables, or pushbuffers from naming pages outside the owning VM's VFIO container or exceeding allocated VRAM | `[live]` verified (`test_multi_tenant.py` 6/6 sysfs + containment PASS); formal audit & fuzzing ongoing |
| **Layer 3: Physical GPU Hardware** | Disjoint host GMMU Page Directories (`PDB A != PDB B`), disjoint physical GDDR6 PMA / 0FB allocations, synchronous post-teardown VRAM zero-scrub, separate host TSGs & ContextShares | Engines executing Tenant A's channels cannot address Tenant B's weights, activations, KV cache, or framebuffers, and released VRAM is zeroed before reuse | `[live]` verified (2-VM concurrent `10,101 GFLOP/s`, `mismatches=0`, zero-scrub `leaked_words=0`, 32-stream noisy-neighbor PASS) |

---

## 2. Hardware Primitives: Proven vs. Open

* **Proven hardware primitive:** Per-context GMMU Page Directory Base (`PDB`)
  on both Turing VER2 (4-level, 49-bit) and Blackwell VER3 (5-level, 57-bit).
  Neither format carries a hardware tenant-ID/ACL field inside PTEs (`peer_id`
  selects a fabric peer, not a security domain), so isolation is strictly
  **topological**: a physical page is reachable by a channel if and only if
  `vgsp.ko` mirrors it into that channel's host PDB.
* **Open verification:** Hardware `read_only` (bit 6) enforcement under
  adversarial shader stores and encrypted-memory (CCS) semantics remain to be
  formally probed and audited before relying on shared read-only weight pages
  across untrusted tenants.

---

## 3. Attention Isolation for Multi-Tenant LLM Serving & AI Agents

Two high-value deployment patterns motivate this design:

1. **AI-Agent VM Compartmentalization (`High Assurance Platform + AI`):**
   An untrusted coding or computer-use agent runs in VM A while the local model
   server (`vLLM` / `SGLang`) runs in VM B on the same physical GPU. Even if
   the agent is fully compromised, KVM + IOMMU + disjoint host GMMU PDBs
   prevent it from inspecting the model server's weights, prompts, or KV cache.
2. **Per-Tenant PagedAttention / KV-Cache Protection:** Within an inference
   deployment, mapping each tenant's KV-cache blocks (or per-tenant mdev
   instances) into disjoint GMMU directories ensures a bug or exploit in one
   tenant's serving context cannot read another tenant's active conversation
   state.

---

## 4. Security Hardening Roadmap

1. **Adversarial fuzzing** of `gsp_rm_emulation.c` RPCs, `bar1_mmu.c` walks,
   and `gsp_phys_verbatim.c` pushbuffer/PT mirroring.
2. **Fault containment & channel-reset recovery** so a hostile guest triggering
   an MMU/class/shader fault resets only its own host TSG without impacting
   peer VMs or host stability.
3. **Hard concurrent VRAM quotas & fair-share scheduling** across simultaneous
   mdevs (closing graphics milestone M-GL5 and evaluation Rung 5).
4. **Independent security audit** building on
   [`../docs/05-operations/05-gpubreach-audit.md`](../docs/05-operations/05-gpubreach-audit.md).

## 5. Related Pages

* [`Introduction-to-GMMU.md`](Introduction-to-GMMU.md): VER2 & VER3 page-table mechanics.
* [`High-Assurance-Platform-AI-and-Collaboration.md`](High-Assurance-Platform-AI-and-Collaboration.md): compartmentalized edge/workstation platform architecture.
* [`Host-Module.md`](Host-Module.md): lock DAG and per-mdev ownership inside `vgsp.ko`.
* [`../docs/03-architecture/14-multi-tenant-gmmu-protection.md`](../docs/03-architecture/14-multi-tenant-gmmu-protection.md): full canonical specification.
