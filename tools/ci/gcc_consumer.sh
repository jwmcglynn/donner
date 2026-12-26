#!/usr/bin/env bash
set -euo pipefail

# Build and test examples/bazel_consumer against this checkout using GCC.
# Optional arguments are forwarded to bazelisk (for example, --jobs=8).

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
CONSUMER_DIR="$REPO_ROOT/examples/bazel_consumer"

export CC="${CC:-gcc}"
export CXX="${CXX:-g++}"

cc_version="$("$CC" --version)"
cc_version="${cc_version%%$'\n'*}"
cxx_version="$("$CXX" --version)"
cxx_version="${cxx_version%%$'\n'*}"
echo "CC=$CC ($cc_version)"
echo "CXX=$CXX ($cxx_version)"

if [[ "$cc_version" != *"GCC"* && "$cc_version" != *"gcc"* && "$cc_version" != *"Free Software Foundation"* ]]; then
  echo "ERROR: CC=$CC does not report as GCC" >&2
  exit 1
fi
if [[ "$cxx_version" != *"g++"* && "$cxx_version" != *"GCC"* && "$cxx_version" != *"Free Software Foundation"* ]]; then
  echo "ERROR: CXX=$CXX does not report as GCC" >&2
  exit 1
fi

cd "$CONSUMER_DIR"
bazelisk test --override_module=donner-svg=../.. "$@" //:all
bazelisk build --override_module=donner-svg=../.. "$@" \
  @donner//donner/base:base \
  @donner//donner/css:css \
  @donner//donner/svg:svg \
  @donner//donner/svg/renderer:renderer
