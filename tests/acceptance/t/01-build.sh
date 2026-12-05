#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
# 01-build.sh - the full build is the first regression gate.  No root needed.
set -u
T_ID=build
. "$(dirname "$0")/../lib.sh"

build_one() {   # build_one <name> <make args...>
    local name="$1"; shift
    local log
    log=$(log_file "build-$name")
    if ( cd "$REPO" && timeout -k 10 900 make "$@" -j"$(nproc)" ) >"$log" 2>&1; then
        t_ok "make $* succeeds"
    else
        t_not_ok "make $* succeeds" "see $log"
    fi
}

build_one kernel kernel
build_one userspace userspace
build_one tests tests

for f in kernel/vgsp.ko kernel/tests/gsp_emulation_test.ko \
         userspace/tests/test_vgpu_userspace \
         userspace/tests/test_vgsp_regressions; do
    [ -f "$REPO/$f" ] && t_ok "build artifact: $f" || t_not_ok "build artifact: $f" "missing"
done

if "$REPO/userspace/tests/test_vgsp_regressions" >/dev/null 2>&1; then
    t_ok "host unit regressions (test_vgsp_regressions) PASS"
else
    t_not_ok "host unit regressions (test_vgsp_regressions) PASS" "unit test failed"
fi

# The shipped module may embed the public repo path (Kbuild does), but it
# must not carry a private study tree or private notes reference.
if strings "$REPO/kernel/vgsp.ko" | grep -qE 'nvidia-570\.144-reference|PRIVATE-|ARCHAEOLOGY'; then
    t_not_ok "vgsp.ko carries no private study references" "strings match"
else
    t_ok "vgsp.ko carries no private study references"
fi

t_finish
