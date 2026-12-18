#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
# 00-static.sh - repo hygiene, firmware identity, syntax checks.  No root, no
# hardware; this is the pre-commit / fast-lane gate.
set -u
T_ID=static
. "$(dirname "$0")/../lib.sh"

FW="$REPO/firmware/57X-GSP/570.144/gsp-570.144.fwimage.bin"
if [ -f "$FW" ]; then
    t_ok "GSP 570.144 firmware present"
    md5=$(md5sum "$FW" | cut -d' ' -f1)
    if [ "$md5" = "13ce12a392a31eeb79a2e6ebd3a4a93a" ]; then
        t_ok "GSP 570.144 firmware md5 matches the pinned image"
    else
        t_not_ok "GSP 570.144 firmware md5 matches the pinned image" "got $md5"
    fi
else
    t_skip "GSP 570.144 firmware present" "untracked proprietary blob absent ($FW)"
    t_skip "GSP 570.144 firmware md5 matches the pinned image" "firmware blob absent"
fi

for f in kernel/Makefile userspace/Makefile \
         scripts/stack_manager.sh \
         tools/guest-diag/cycle-r1780.sh \
         tools/guest-diag/push_gl_tools.sh \
         tools/guest-diag/final-video-record.sh \
         tests/acceptance/run.sh; do
    [ -e "$REPO/$f" ] && t_ok "required file: $f" || t_not_ok "required file: $f" "missing"
done
if [ -e "$REPO/scripts/vgpu_vm.py" ]; then
    t_ok "optional local harness: scripts/vgpu_vm.py"
else
    t_skip "optional local harness: scripts/vgpu_vm.py" "gitignored local QEMU wrapper absent"
fi

# Shell syntax of the suite plus the live harness scripts we depend on.
bad=0
for f in "$HERE"/run.sh "$HERE"/lib.sh "$HERE"/expectations.env \
         "$REPO"/tools/guest-diag/cycle-r1780.sh \
         "$REPO"/tools/guest-diag/push_gl_tools.sh \
         "$REPO"/tools/guest-diag/push_cuda_battery.sh \
         "$REPO"/tools/guest-diag/cuda-battery.sh \
         "$REPO"/tools/guest-diag/final-video-scene.sh \
         "$REPO"/tools/guest-diag/final-video-record.sh \
         "$REPO"/scripts/vgpu_vm.py; do
    [ -f "$f" ] || continue
    case "$f" in *.py) python3 -c 'import ast, sys; ast.parse(open(sys.argv[1]).read(), sys.argv[1])' "$f" 2>/dev/null || bad=$((bad + 1)) ;;
                  *) bash -n "$f" 2>/dev/null || bad=$((bad + 1)) ;; esac
done
[ "$bad" -eq 0 ] && t_ok "suite and live-harness scripts parse" || \
    t_not_ok "suite and live-harness scripts parse" "$bad file(s) failed"

# Python sources of the live harness compile.
bad=0
for f in "$REPO"/scripts/vgpu_vm.py "$REPO"/tools/guest-diag/qga_fetch.py \
         "$REPO"/tools/guest-diag/scrub_pin_qmp.py; do
    [ -f "$f" ] || continue
    python3 -c 'import ast, sys; ast.parse(open(sys.argv[1]).read(), sys.argv[1])' "$f" 2>/dev/null || bad=$((bad + 1))
done
[ "$bad" -eq 0 ] && t_ok "host python harness compiles" || \
    t_not_ok "host python harness compiles" "$bad file(s) failed"

# The expectations file must name every gate the tests branch on.
. "$HERE/expectations.env" 2>/dev/null || true
for k in EXPECT_GL_PIXELS EXPECT_CUDA_BATTERY EXPECT_X_DDX; do
    case "$(eval "printf '%s' \"\${$k:-}\"")" in
        open|closed) t_ok "expectation $k is set" ;;
        *) t_not_ok "expectation $k is set" "missing or invalid" ;;
    esac
done

# Performance thresholds must be numeric (nightly lane uses them).
for k in PERF_GSP_ARM_MS_MAX PERF_CUDA_MAIL_MS_MAX PERF_GL_FRAME_MS_MAX; do
    v=$(eval "printf '%s' \"\${$k:-}\"")
    case "$v" in ''|*[!0-9]*) t_not_ok "perf threshold $k is numeric" "got '$v'" ;;
                  *) t_ok "perf threshold $k is numeric ($v)" ;; esac
done

# Kernel GDDR6 / GR0 slot / UVM / NV902D / multi-tenant isolation invariants.
grep -q 'GSP_PHYS_HW_LANE_SLOT_MAX.*128u' "$REPO/kernel/gsp_phys_booter.c" && \
    grep -q 'GSP_VERBATIM_HW_GR_MAX.*128u' "$REPO/kernel/gsp_phys_verbatim.c" && \
    grep -q 'GSP_PHYS_HW_GR_VA_SLOT_MAX.*128u' "$REPO/kernel/gsp_phys_booter.c" && \
    grep -q 'GSP_VERBATIM_GR_VA_SLOTS.*128u' "$REPO/kernel/gsp_phys_verbatim.c" && \
    t_ok "GR0 HW slots (128) and per-VAS VA slices (128) synchronized across booter and verbatim" || \
    t_not_ok "GR0 HW slots (128) and per-VAS VA slices (128) synchronized across booter and verbatim" "mismatch"

grep -q 'gsp_phys_gddr6_slice_alloc' "$REPO/kernel/gsp_phys_booter.c" && \
    grep -q 'gsp_phys_gddr6_slice_free' "$REPO/kernel/gsp_phys_booter.c" && \
    ! grep -q 'static u8 verbatim_gddr6_blk\[' "$REPO/kernel/gsp_phys_verbatim.c" && \
    t_ok "GDDR6 backing uses per-vGPU disjoint slices and per-vGPU coherence tables" || \
    t_not_ok "GDDR6 backing uses per-vGPU disjoint slices and per-vGPU coherence tables" "missing or global array present"

grep -q 'nv_vgpu_total_vram_budget_mb' "$REPO/kernel/main.c" && \
    grep -q '\.max_instances = 32,' "$REPO/kernel/main.c" && \
    grep -q 'vgpus\[32\]' "$REPO/kernel/gsp_phys_verbatim.c" && \
    grep -q 'SVC_MAX_GUESTS.*32' "$REPO/kernel/gsp_sema_service.c" && \
    t_ok "Multi-tenant 32-instance scaling and global VRAM budget enforcement present" || \
    t_not_ok "Multi-tenant 32-instance scaling and global VRAM budget enforcement present" "missing"

! grep -q 'static u64 last_vgpu_mid_irq_ns' "$REPO/kernel/gsp_phys_verbatim.c" && \
    ! grep -q 'static int poll_count' "$REPO/kernel/gsp_emulation.c" && \
    ! grep -q 'static u64 gb10b_last_rm_ns' "$REPO/kernel/gsp_emulation.c" && \
    grep -q 'gsp_phys_verbatim_tenant_quota' "$REPO/kernel/gsp_phys_verbatim.c" && \
    t_ok "Per-vGPU polling/IRQ state and multi-tenant HW lane/VAS quotas enforced" || \
    t_not_ok "Per-vGPU polling/IRQ state and multi-tenant HW lane/VAS quotas enforced" "missing or static state present"

grep -q 'svc_cur_vgpu' "$REPO/kernel/gsp_sema_service.c" && \
    grep -q 'svc_lat_flush_vgpu_locked' "$REPO/kernel/gsp_sema_service.c" && \
    grep -q 'if (p->vgpu && p->vgpu != vgpu)' "$REPO/kernel/gsp_sema_service.c" && \
    t_ok "Semaphore service VAS, pending, pool, and discovery caches are tenant-scoped" || \
    t_not_ok "Semaphore service VAS, pending, pool, and discovery caches are tenant-scoped" "missing"

grep -q 'out_params\[3\] = 1;' "$REPO/kernel/gsp_rm_emulation.c" && \
    t_ok "MEMSYS_GET_STATIC_CONFIG advertises bDisableCompbitBacking=1" || \
    t_not_ok "MEMSYS_GET_STATIC_CONFIG advertises bDisableCompbitBacking=1" "missing"

grep -q 'if (!is_pool && gsp_phys_verbatim_page_owned(' "$REPO/kernel/gsp_sema_service.c" && \
    t_ok "UVM pool semaphores exempt from verbatim page-ownership suppression" || \
    t_not_ok "UVM pool semaphores exempt from verbatim page-ownership suppression" "missing"

grep -q 'NV902D-ZETA-GUARD' "$REPO/kernel/gsp_phys_verbatim.c" && \
    t_ok "NV902D Z-surface clear guard present in verbatim submit path" || \
    t_not_ok "NV902D Z-surface clear guard present in verbatim submit path" "missing"

grep -q 'GSPRM_STAT_REPLY_RESERVE_CRIT' "$REPO/kernel/gsp_rm_emulation.c" && \
    t_ok "Status ring reserves reply headroom against POST_EVENT floods" || \
    t_not_ok "Status ring reserves reply headroom against POST_EVENT floods" "missing"

grep -q 'VGSP_ARCH_GA102' "$REPO/kernel/include/nvidia-vgpu-vfio.h" && \
    grep -q 'VGSP_ARCH_GB202' "$REPO/kernel/include/nvidia-vgpu-vfio.h" && \
    grep -q 'nvidia-vgpu-ga102-4g' "$REPO/kernel/main.c" && \
    grep -q 'nvidia-vgpu-gb202-4g' "$REPO/kernel/main.c" && \
    t_ok "GA102 (RTX 3090) and GB202 (RTX 5090) architectures and mdev profiles registered" || \
    t_not_ok "GA102 (RTX 3090) and GB202 (RTX 5090) architectures and mdev profiles registered" "missing"

grep -q 'gsp_phys_fwsec_ga102_run' "$REPO/kernel/gsp_phys_fwsec.c" && \
    grep -q 'gsp_phys_fwsec_ga102_release' "$REPO/kernel/gsp_phys_fwsec.c" && \
    grep -q 'gsp_phys_ga102_boot_run' "$REPO/kernel/gsp_phys_booter.c" && \
    grep -q 'GSP_PHYS_FALCON_UCODE_DESC_V3_SIZE' "$REPO/kernel/gsp_phys_vbios.c" && \
    t_ok "GA102 FWSEC V3 RSA3K BROM and nvfw booter physical bring-up/teardown present" || \
    t_not_ok "GA102 FWSEC V3 RSA3K BROM and nvfw booter physical bring-up/teardown present" "missing"

grep -q 'gsp_phys_gb202_boot_run' "$REPO/kernel/gsp_phys_booter.c" && \
    grep -q 'gsp_phys_gb202_quiesce' "$REPO/kernel/gsp_phys_booter.c" && \
    grep -q '0x8f2c00' "$REPO/kernel/bar_emulation.c" && \
    grep -q '0x10fd40ULL' "$REPO/kernel/bar_emulation.c" && \
    t_ok "GB202 FSP EMEM COT v2 physical+guest boot, halt teardown, and XAL BAR0 window present" || \
    t_not_ok "GB202 FSP EMEM COT v2 physical+guest boot, halt teardown, and XAL BAR0 window present" "missing"

grep -q 'gsp_rm_patch_slice_static_info' "$REPO/kernel/gsp_rm_emulation.c" && \
    grep -q '0x20801803u' "$REPO/kernel/gsp_rm_emulation.c" && \
    grep -q 'min_t(u64, bar_size, 256ULL \* 1024 \* 1024)' "$REPO/kernel/bar_init.c" && \
    t_ok "Discrete GA102/GB202 slice static-info patching and ReBAR 256 MiB BAR1 clamp present" || \
    t_not_ok "Discrete GA102/GB202 slice static-info patching and ReBAR 256 MiB BAR1 clamp present" "missing"

! grep -rq --include='*.[ch]' '\bstrncpy(' "$REPO/kernel/" && \
    t_ok "No deprecated strncpy() calls remain in kernel/ (Linux 7.3+ compat)" || \
    t_not_ok "No deprecated strncpy() calls remain in kernel/ (Linux 7.3+ compat)" "found strncpy()"

# Experimental host video output: dual-gated OFF by default + required safety invariants.
grep -q '^VGSP_EXP_HOST_VIDEO ?= 0$' "$REPO/kernel/Makefile" && \
    grep -q 'config VFIO_VGSP_EXP_HOST_VIDEO' "$REPO/kernel/Kconfig" && \
    grep -q 'static bool vgsp_exp_host_video_param;' "$REPO/kernel/vgsp_host_video.c" && \
    t_ok "Experimental host video output is dual-gated OFF by default (compile + runtime)" || \
    t_not_ok "Experimental host video output is dual-gated OFF by default (compile + runtime)" "default gate mismatch"

[ -f "$REPO/kernel/vgsp_host_video.c" ] && [ -f "$REPO/kernel/include/vgsp_host_video.h" ] && \
    grep -q 'vgsp_host_iova_to_hpa' "$REPO/kernel/vgsp_host_video.c" && \
    grep -q 'nv_vgpu_bar1_resolve_page_atomic' "$REPO/kernel/bar1_mmu.c" && \
    grep -q 'vgsp_remap_pfn_pre' "$REPO/kernel/vgsp_host_video.c" && \
    grep -q 'vgsp_vmf_insert_pfn_pre' "$REPO/kernel/vgsp_host_video.c" && \
    grep -q 'vgsp_host_sync_scanout_to_gddr6' "$REPO/kernel/vgsp_host_video.c" && \
    grep -q 'adapt_0a01_32' "$REPO/kernel/vgsp_host_video.c" && \
    grep -q 'gsp_rm_vgpu_disp_enabled' "$REPO/kernel/gsp_rm_emulation.c" && \
    t_ok "Experimental host video BAR0/BAR1 mmap redirect, GDDR6 scanout mirror, and R620 display bridge present" || \
    t_not_ok "Experimental host video BAR0/BAR1 mmap redirect, GDDR6 scanout mirror, and R620 display bridge present" "missing"

bash -n "$HERE/t/08-host-video.sh" 2>/dev/null && \
    t_ok "host-video acceptance script (08-host-video.sh) parses" || \
    t_not_ok "host-video acceptance script (08-host-video.sh) parses" "syntax error or missing"

# Upstream nova-core 2nd-level auxiliary-bus client backend (non-fork).
[ -f "$REPO/kernel/vgsp_nova_core.c" ] && \
    [ -f "$REPO/kernel/include/vgsp_nova_core.h" ] && \
    [ -f "$REPO/kernel/include/vgsp_nova_core_abi.h" ] && \
    [ -f "$REPO/patches/nova-core/0001-gpu-nova-core-add-C-API-and-auxiliary-device-for-2nd-level-vGPU-drivers.patch" ] && \
    grep -q 'config VFIO_VGSP_NOVA_CORE' "$REPO/kernel/Kconfig" && \
    grep -q 'auxiliary_driver_register' "$REPO/kernel/vgsp_nova_core.c" && \
    grep -q 'vgsp_nova_core_pdev_uses_nova' "$REPO/kernel/gsp_phys_gpu.c" && \
    t_ok "Upstream nova-core 2nd-level auxiliary-bus client, C ABI, and non-unbind guard present" || \
    t_not_ok "Upstream nova-core 2nd-level auxiliary-bus client, C ABI, and non-unbind guard present" "missing"

# Opt-in #![no_std] Rust isolation core (VGSP_RUST=0 default, clean C fallback).
[ -f "$REPO/kernel/rust/Cargo.toml" ] && \
    [ -f "$REPO/kernel/rust/src/lib.rs" ] && \
    [ -f "$REPO/kernel/rust/src/rpc.rs" ] && \
    [ -f "$REPO/kernel/rust/src/gmmu.rs" ] && \
    [ -f "$REPO/kernel/rust/src/vram.rs" ] && \
    [ -f "$REPO/kernel/rust/src/nova_abi.rs" ] && \
    [ -f "$REPO/kernel/include/vgsp_rust_iso.h" ] && \
    grep -q '^VGSP_RUST ?= 0$' "$REPO/kernel/Makefile" && \
    grep -q 'config VFIO_VGSP_RUST' "$REPO/kernel/Kconfig" && \
    t_ok "Opt-in #![no_std] Rust isolation core (RPC/GMMU/VRAM/nova-core) present and OFF by default" || \
    t_not_ok "Opt-in #![no_std] Rust isolation core (RPC/GMMU/VRAM/nova-core) present and OFF by default" "missing"

rm -rf "$REPO/scripts/__pycache__" "$REPO/tools/guest-diag/__pycache__" 2>/dev/null || true
t_finish
