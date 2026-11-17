#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
#
# nightly.sh - CI adapter: run the nightly acceptance lane, keep a timestamped
# JSON result, prune old artifacts and exit with the lane's status.  Suitable
# for a self-hosted CI runner or a systemd timer (see tools/ci/).
#
# Usage: tools/ci/nightly.sh [--lane nightly|fast|live] [--keep N] [--json FILE]
# Env:   OPEN_IOV_ROOT (default: repo root), CI_ARTIFACTS (default artifacts/ci)
set -u

HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
LANE=nightly
KEEP=14
JSON_OUT=""
while [ $# -gt 0 ]; do
    case "$1" in
        --lane) LANE="${2:-nightly}"; shift 2 ;;
        --keep) KEEP="${2:-14}"; shift 2 ;;
        --json) JSON_OUT="${2:-}"; shift 2 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done

ART_ROOT="${CI_ARTIFACTS:-$REPO/artifacts/ci}"
STAMP=$(date -u +%Y%m%dT%H%M%SZ)
OUT="$ART_ROOT/$STAMP"
mkdir -p "$OUT"
[ -n "$JSON_OUT" ] || JSON_OUT="$OUT/result.json"

start=$(date +%s)
bash "$REPO/tests/acceptance/run.sh" --lane "$LANE" --json "$JSON_OUT" \
    >"$OUT/run.log" 2>&1
rc=$?
end=$(date +%s)
printf '# lane=%s rc=%d duration_s=%d artifacts=%s\n' "$LANE" "$rc" "$((end - start))" "$OUT"
tail -5 "$OUT/run.log" 2>/dev/null || true

# Retention: keep the newest N runs (best-effort; never delete the top-level
# directory itself).
if [ "$KEEP" -gt 0 ]; then
    ls -1dt "$ART_ROOT"/*/ 2>/dev/null | tail -n +$((KEEP + 1)) | while read -r d; do
        rm -rf "$d" 2>/dev/null || true
    done
fi
exit "$rc"
