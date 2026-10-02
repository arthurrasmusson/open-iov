#!/usr/bin/env bash
# Start a risc-v-gsp-rm-debugger target and keep it alive for `risc-v-gsp-rm-debugger.sh attach`.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
exec "$HERE/../risc-v-gsp-rm-debugger.sh" launch "$@"
