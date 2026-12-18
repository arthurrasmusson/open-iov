# Upstream Readiness

**Updated 18 December 2026.** Live mirror of Open-IOV's tracked upstream Linux
kernel readiness ledger ([`docs/upstream.md`](https://github.com/arthurrasmusson/open-iov/blob/feat/nova-core-adoption/docs/upstream.md)).

## Two Upstream Tracks Kept at Full Parity

| Track | Branch | Physical GPU Owner | Status |
|---|---|---|---|
| **Track A - Pure C Standalone** | `master` (`v1.0.5`+) | Built-in `drivers/vfio/pci/vgsp/` | Clean `W=1` (0/0), `checkpatch.pl` (0 errors), `elf-audit` PASS, 3-hour TU104 3-OS soak & 2× DGX Spark GB10 soak PASS |
| **Track B - `nova-core` + Rust Isolation** | `feat/nova-core-adoption` + `feat/rust-isolation-components` | Upstream `nova-core` via `auxiliary_bus` (`nova-core.vgsp`), standalone fallback on LTS/`GB10` | 8-way `W=1` (0/0), `checkpatch.pl --strict` (0/0/0), `make test-fast` PASS, live `auxiliary_bus` mock bind + full live A/B & soak verification |

## Upstream Acceptance Gate Summary

* **Passing today:** `W=1` (0 warnings), `checkpatch.pl --strict` on new/modified
  code (0/0/0) and 0 errors across `kernel/`, 100% `SPDX-License-Identifier`,
  `VGSP_DEBUG=0` + `elf-audit` PASS, `EXPORT_SYMBOL` pruned `206 -> 12`, modern
  `VFIO_VGSP` `Kconfig`, cross-arch DKMS `.deb` and EL10 `.rpm`, and multi-hour
  zero-fault silicon verification on Turing `TU104` and Blackwell `GB10`.
* **Ready now for `[RFC]` mailing list review:** Yes - subsystem placement,
  `nova-core` C/Rust boundary, and Turing-first v1 scoping are ready for
  maintainer feedback on `kvm@vger.kernel.org` and `dri-devel@lists.freedesktop.org`.
* **Remaining before non-RFC `[PATCH v1]` merge:**
  1. Migrate the 5 legacy standalone Turing booter hex headers to `request_firmware()` (already bypassed on the `nova-core` path).
  2. Strip out-of-tree `LINUX_VERSION_CODE` / `mdev_compat.c` in the upstream patch series.
  3. Clear `sparse` (`C=1`) endianness/`__iomem`/`__user` checks.
  4. Split `gsp_phys_booter.c` and `gsp_sema_service.c` into `<2,500`-line reviewable patches.

See [Nova-Core Integration](Nova-Core-Integration.md) and
[`docs/upstream.md`](https://github.com/arthurrasmusson/open-iov/blob/feat/nova-core-adoption/docs/upstream.md) for the full gate table and
maintainer list.
