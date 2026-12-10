#!/usr/bin/env bash
set -euo pipefail

exec /opt/donner/toolchains/511ed431ff4dce8de84ea266c0dfcddeec9b118977be79e75d34c42a8e50c4c1/llvm/bin/llvm-symbolizer "$@"
