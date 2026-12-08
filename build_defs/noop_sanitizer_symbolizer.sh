#!/usr/bin/env bash
set -euo pipefail

echo "No llvm-symbolizer is configured for this execution platform." >&2
exit 127
