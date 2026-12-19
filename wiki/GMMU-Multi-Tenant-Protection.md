# GMMU Multi-Tenant Protection

**A quota answers how much. A mapping answers which bytes. Retirement
answers when those bytes can have another owner.** All three matter when
several guests share a GPU. This page describes the 1.0.4 implementation,
its intended invariants and the scope of the measurements. It is not a
certification for mutually hostile workloads.

![Guest device identity scopes the host's mapping decisions. Separate page directories keep the same GPU address relative to each context. Retirement and reuse have their own checks.](diagrams/rendered/Open-IOV-Multi-Tenant-Isolation.png)

## 1. Admission is a capacity decision

The [availability calculation](https://git.vgpu.io/open-iov.git/tree/kernel/main.c?id=1.0.4#n138)
considers the profile limit, remaining device slots and remaining memory
budget. For a type with a nonzero requested size the calculation is equivalent
to the following, with zero returned if a limit is exhausted:

```text
available = min(type_limit - active_of_type,
                32 - total_active,
                floor((budget_MiB - used_MiB) / requested_MiB))
```

On a TU104 with a 6144 MiB budget, one 4096 MiB mdev leaves room for one
2048 MiB or two 1024 MiB devices. The counts are alternative uses of the same
capacity. Reading sysfs does not reserve anything. The [create path](https://git.vgpu.io/open-iov.git/tree/kernel/main.c?id=1.0.4#n797)
checks admission as the device is created. None of these numbers allocates
a fraction of the GPU's execution time.

## 2. The address-space root determines reachability

The driver can reuse a handle or GPU address another VM also uses. The host
needs the owning virtual device, client and address space to interpret that
number. A channel selects the root used for a hardware walk. An ordinary
program in one address space cannot reach a page simply because the numeric
address is meaningful in another. The host must still ensure that it installed
the right backing in each tree. Separate roots by themselves do not prevent
both roots from referencing the same physical page.

| Boundary | Implementation | What it does not decide |
| --- | --- | --- |
| Guest execution and RAM | KVM and the guest's second-stage memory mappings | Which GPU context should own an allocation |
| Device and resource identity | [VFIO open](https://git.vgpu.io/open-iov.git/tree/kernel/main.c?id=1.0.4#n928), [channel registration](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_sema_service.c?id=1.0.4#n3398) and [address-space registration](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_sema_service.c?id=1.0.4#n4750) | The permissions of an application request within a shared address space |
| GPU translation | [Host mirror](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n3277) and the hardware GMMU | Whether the host supplied the correct physical backing |
| Translated device DMA | Host DMA mapping and the platform IOMMU or Arm SMMU | Local VRAM addressing or a distinct DMA domain per mdev |

On TU104, the [GDDR6 allocator](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_booter.c?id=1.0.4#n68758)
tracks a slice by owner. GB10 instead uses [pinned system memory and DMA addresses](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n2282).
The [page-walk examples](GMMU-Page-Walks.md) show how the two formats differ.

## 3. Why release is a protocol

Suppose a copy is queued, then the driver unmaps the destination. The CPU
can finish changing a table while the copy engine still holds an older
translation. Clearing the table alone does not retire the copy, and clearing
the data alone does not revoke the address. The required ordering is:

1. **Stop new use and account for in-flight work.** The [lane teardown](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n4998) and [object retirement](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n5796) paths are distinct from returning a whole physical card.
2. **Retire mappings and translations.** [Guest invalidation](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n5896) selects matching active address spaces. [Physical publication](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_booter.c?id=1.0.4#n67682) handles table visibility and GPU translation invalidation. A CPU BAR1 mapping has its [own invalidation path](https://git.vgpu.io/open-iov.git/tree/kernel/bar1_mmu.c?id=1.0.4#n1304).
3. **Release backing.** The normal [commit and deferred unpin sequence](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n4498) separates a visible table edit from releasing the backing pages. [VFIO unmap](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n10631) and [whole-device cleanup](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n10779) are additional lifetime boundaries.
4. **Check reuse.** The Turing [slice release path](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_booter.c?id=1.0.4#n68836) uses the copy engine to zero the eligible region and logs the amount scrubbed. Verify the reported amount and the next owner's result. A successful removal is not itself evidence of a completed scrub.

## 4. What the measurements mean

The [test harness](https://git.vgpu.io/open-iov.git/tree/tools/test_multi_tenant.py?id=1.0.4#n401)
exercises different properties. The TU104 reference runs reported the
following observations. Keep the scope of each result with the number.

| Observation | Evidence | Limit |
| --- | --- | --- |
| Admission | Six budget and overcommit checks passed. | Capacity accounting, not scheduler fairness. |
| Reuse | `leaked_words=0` in the sampled 64 MiB region. | No match for the prior pattern in that sample. Not a proof over all storage. |
| Concurrent work | Two VMs completed canary work with `mismatches=0`. A 32-stream neighbor exercised contention. | Data integrity and progress in those workloads. Not a latency bound or a complete fault-containment result. |
| Teardown | Read `seen` and `wait_unmatched` after VM and mdev removal. Confirm clean physical hand-back after the last client. | A missing sample is incomplete. See the [development teardown observation](Execution-Frontier.md). |

## 5. Choose the right unit of isolation

A [per-application microVM](GPU-Deployment-Models.md) gives an application
its own VM and virtual device. A software block table, process label or CUDA
stream inside a shared context does not select another hardware page table.
Hardware protection of individual requests or attention-cache blocks in a
shared serving context is research, not a feature of this release. The
[design document](../docs/03-architecture/14-multi-tenant-gmmu-protection.md)
separates those proposals from the VM boundary. Independent review, fault
containment and scheduling fairness remain open. See [the security policy](../SECURITY.md).

## 6. Experimental connector registration

![The connector describes an existing allocation; vGSP checks each hardware root and its backing frames.](diagrams/rendered/Open-IOV-Open-KV-Control.png)

The [Open KV Cache GPU profile](../docs/03-architecture/17-vllm-fort-interface-contract.md)
is a separate, default-off experiment. A trusted connector can identify the
session and describe a cache allocation. It cannot select its own GPU root
or physical frame. The GB10 guard checks the host frames in every installed
leaf, including the last 4 KiB page of a 2 MiB mapping. One address space
serving a mixed batch still has only one set of GPU translations.

There are two distinct observations to make in a VM. The guest can confirm
the command/response bytes; the host must independently observe a config
exit for that device, a matching lease and actual submissions on the bound
lanes. The guest writes the command word through PCI configuration space;
the host uses a write-direction ioctl. A syscall in the guest alone would
not exit to the host. Neither reachability nor a successful STOP proves that
all aliases have been invalidated and the pages scrubbed. This prototype
quarantines the reservation rather than recycling it. Offline tests exercise
the policy, not hardware confidentiality or throughput.
