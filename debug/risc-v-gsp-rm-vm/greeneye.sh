#!/usr/bin/env bash
# green-eye launcher: run the package from this directory without installation.
# TOOL IN DEVELOPMENT - NOT READY YET!
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
export PYTHONPATH="$HERE${PYTHONPATH:+:$PYTHONPATH}"
export GREENEYE_DUMPS="${GREENEYE_DUMPS:-$HERE/dumps}"
exec python3 -m greeneye "$@"
