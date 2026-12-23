#!/usr/bin/env bash
# Usage: private_driver_cache.sh <test> [args...]
#
# Runs a test with the Mesa shader cache in a private directory in memory instead of on the disk
# that holds the build, where a pause in file creation can block the driver in the middle of a
# frame. The test replaces this process, and a detached helper removes the directory after the
# test's last process ends. If the helper is killed too, a run a day later removes the directory.
# With under 32 MiB free in memory, no private directory, or a cache already chosen, the test runs
# unchanged.

use_private_cache() {
  # Locals, so that the test still sees a variable of the same name that the caller exported.
  local root="${DONNER_DRIVER_CACHE_ROOT:-/dev/shm}" room dir alive
  [[ -z "${MESA_SHADER_CACHE_DIR:-}${MESA_SHADER_CACHE_DISABLE:-}" && -d "$root" ]] || return
  room="$(stat -f -c '%a*%S' "$root" 2>/dev/null)"
  [[ "$room" =~ ^[0-9]+\*[0-9]+$ ]] && ((room >= 32 << 20)) || return
  dir="$(mktemp -d "$root/donner-driver-cache.XXXXXXXXXX" 2>/dev/null)" || return
  find -H "$root" -maxdepth 1 -name 'donner-driver-cache.*' -user "$UID" -mmin +1440 \
    -exec rm -rf -- {} + 2>/dev/null
  # The test inherits the pipe's only write end, so the helper reads end-of-file when the test's
  # last process ends. It keeps no descriptor of the test, and job control keeps signals to the
  # test's process group from it.
  if mkfifo "$dir/alive" 2>/dev/null && { exec {alive}<>"$dir/alive"; } 2>/dev/null &&
    (
      cd /proc/self/fd || exit
      for fd in *; do
        ((fd <= 2)) || eval "exec $fd>&-"
      done
      cd / && set -m
      { read -r _; rm -rf -- "$dir"; } <&0 &
    ) <"$dir/alive" >/dev/null 2>&1; then
    export MESA_SHADER_CACHE_DIR="$dir"
    export MESA_SHADER_CACHE_MAX_SIZE="${MESA_SHADER_CACHE_MAX_SIZE:-16M}"
  else
    rm -rf -- "$dir"
  fi
}

# Never stops the test, even if the caller exported errexit.
use_private_cache || true
exec "$@"
