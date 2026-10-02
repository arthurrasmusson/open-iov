#!/usr/bin/env bash
# Start a green-eye target and keep it alive for `greeneye attach`.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
exec "$HERE/../greeneye.sh" launch "$@"
