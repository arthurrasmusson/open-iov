#!/usr/bin/env bash
# rmtop.sh - build-if-needed wrapper for the Open-IOV rmtop dashboard.
# Use --once for non-interactive capture; interactive mode needs a TTY.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
BIN="$ROOT/tools/rmtop/rmtop"
if [[ ! -x "$BIN" ]]; then
	make -C "$ROOT/tools/rmtop" >&2
fi
exec "$BIN" "$@"
