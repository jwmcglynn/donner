#!/bin/bash -e
cd "$(dirname "$0")/.."

bazel run //tools/compile_commands:refresh_compile_commands
