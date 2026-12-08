# DirectX (Windows Guest Target)

> **Scope.** The Windows guest path: stock signed `nvlddmkm.sys`, WDDM,
> Direct3D 11/12, and Windows CUDA: as Open-IOV's **next OS bring-up target**.
> On Linux guests today, Direct3D 9–11 titles already run on hardware via
> **DXVK-Native** (e.g., Half-Life 2 at `93–114 FPS` 1080p on Turing TU104);
> native Windows WDDM guests have not yet been booted on `vgsp.ko`.
> Canonical sources: [`../docs/03-architecture/02-guest-stack-and-cudasw.md`](../docs/03-architecture/02-guest-stack-and-cudasw.md)
> and [`../docs/06-portability/hardware-software-matrix.md`](../docs/06-portability/hardware-software-matrix.md).

Status: **2026-12-08 (`master @ a224386c`, `v1.0.0-prerelease`)**; `[target]` (next OS milestone after Linux Turing + Blackwell parity).

---

## 1. Windows Graphics Stack vs. Linux

```text
Direct3D 12 / 11 / 9 or Windows CUDA application
  -> DXGI (swap chains, adapters, presentation)
  -> User-Mode Driver (UMD): nvd3dumx / nvwgf2umx / nvcuda
  -> Kernel-Mode Driver (KMD): stock signed nvlddmkm.sys (under WDDM / dxgkrnl)
  -> Open-IOV vgsp.ko (PCIe / BAR0-3 / MSI-X / GSP-RM / Verbatim Execution Plane)
```

Two differences from Linux drive the Windows bring-up checklist:

1. **WDDM (`dxgkrnl`) owns residency, scheduling, and TDR:** Unlike Linux
   where `nvidia.ko` manages its own memory residency and KMS directly, WDDM's
   `VidMm` and GPU scheduler issue paging buffers, context switches, and TDR
   reset sequences through `nvlddmkm.sys`.
2. **Windows device bring-up expectations:** Windows PCIe display adapters
   probe a valid VBIOS/ROM image, VIDPN display topology, and Dx power-state
   transitions during `StartDevice`. Below `nvlddmkm.sys`, however, Turing and
   newer Windows drivers speak the **exact same GSP-RM firmware protocol and
   hardware engine classes** that `vgsp.ko` already implements for Linux.

---

## 2. Measured Bring-Up Ladder (`[target]`)

| Stage | Acceptance Check | State (2026-12-08) |
|---|---|---|
| **W1: PCIe / ROM / MSI-X Probe** | Windows Device Manager loads signed `nvlddmkm.sys` with zero Code 43 | `[target]` |
| **W2: VIDPN & Display Presentation** | Desktop renders over virtual head / Looking Glass KVMFR (`-vga none`) | `[target]` |
| **W3: Windows CUDA Compute** | `nvidia-smi.exe` + CUDA vector-add / GEMM verified (`bad=0`, `0` faults) | `[target]` |
| **W4: Direct3D 11 / 12 Rendering** | Native D3D11/D3D12 benchmarks & games via verbatim GR0/CE execution lanes | `[target]` |
| **W5: Multi-VM Mixed OS** | Co-resident Linux AI VM + Windows workstation VM on one physical GPU | `[target]` |

---

## 3. Hard Project Rules That Still Apply

* **Zero guest modifications:** Stock, Microsoft/NVIDIA-signed `nvlddmkm.sys`
  only, no unsigned test-signing hacks, no patched binaries, no custom guest
  vGPU driver.
* **Shared host mediator:** Linux and Windows guests share the exact same
  `vgsp.ko` host module and verbatim execution plane.
* **Want to help bring up Windows guests?** See
  [`Developer-Onboarding.md`](Developer-Onboarding.md) and
  [`Looking-Glass-KVMFR.md`](Looking-Glass-KVMFR.md).

---

## 4. Related Pages

* [`Graphics-Execution.md`](Graphics-Execution.md) · [`OpenGL.md`](OpenGL.md) · [`Vulkan.md`](Vulkan.md) · [`Virtual-Display.md`](Virtual-Display.md)
* [`Looking-Glass-KVMFR.md`](Looking-Glass-KVMFR.md) · [`LIME-Is-Mediated-Emulation.md`](LIME-Is-Mediated-Emulation.md)
* [`Hardware-Software-Matrix.md`](Hardware-Software-Matrix.md)
