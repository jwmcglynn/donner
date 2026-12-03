#!/usr/bin/env bash
# Emits the workspace Git HEAD commit for developer-fallback build metadata.
# CI and release builds pass --//build_defs:release_source_commit and do not consume this file.
set -euo pipefail
commit="$(git rev-parse HEAD 2>/dev/null || echo unknown)"
printf 'STABLE_GIT_COMMIT %s\n' "$commit"
