#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
# 07-multi-tenant.sh - Multi-tenant VRAM budget, isolation, zero-scrub,
# fault containment, and scaling acceptance test.
set -u
T_ID=mt
. "$(dirname "$0")/../lib.sh"

if [ ! -d /sys/module/vgsp ]; then
    t_skip "multi-tenant isolation & scaling" "vgsp.ko not loaded"
    t_finish; exit $?
fi

mtlog=$(log_file multi-tenant)
MT_MODE="${MT_MODE:-sysfs}"
MT_VM_COUNTS="${MT_VM_COUNTS:-2}"

if sudo python3 "$REPO/tools/test_multi_tenant.py" \
    --mode "$MT_MODE" --vm-counts "$MT_VM_COUNTS" \
    --json-out "$ART/multi-tenant.json" >"$mtlog" 2>&1; then
    t_ok "multi-tenant isolation & scaling suite (mode=$MT_MODE)"
else
    t_not_ok "multi-tenant isolation & scaling suite (mode=$MT_MODE)" "see $mtlog"
fi

t_finish
