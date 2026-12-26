#!/usr/bin/env bash
#
# editor_wasm_lane.sh - the Bazel phases of the Editor WASM workflow's build job.
#
# prefetch resolves the same graph as build, so only repository downloads can be retried.
# build builds the hosted graph, then runs its package, pixel, size, link and browser tests.
# prove-lockfile SNAPSHOT retains the source-stamped candidate's update/error-mode lockfile proof.

set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
cd "${script_dir}/../.."

usage() {
  echo "Usage: tools/ci/editor_wasm_lane.sh prefetch | build | prove-lockfile SNAPSHOT" >&2
  sed -n '3,7p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//' >&2
  exit 2
}

# shellcheck source=tools/ci/lane.sh
source "tools/ci/lane.sh"

source_args=()
if [[ "${GITHUB_SHA+x}" == x ]]; then
  if [[ ! "${GITHUB_SHA}" =~ ^[0-9a-f]{40}$ ]]; then
    echo "GITHUB_SHA must be a full lowercase source commit" >&2
    exit 2
  fi
  source_args=("--//build_defs:release_source_commit=${GITHUB_SHA}")
fi

graph_roots=(//tools/ci:hosted_editor_wasm_graph //tools/ci:hosted_editor_wasm_package)
budget_suite=//tools/ci:hosted_wasm_budgets
# TODO(#3326): `enforce` runs the size tests in their default mode, which only reports byte sizes.
case "${PAYLOAD_BUDGET_MODE:-enforce}" in
  enforce) ;;
  report) budget_suite+=_report ;;
  *) echo "PAYLOAD_BUDGET_MODE must be enforce or report" >&2; exit 2 ;;
esac

graph_roots+=("$budget_suite")

# Only a proved browser-only PR subset uses these roots. A full build remains
# the producer of source-stamped artifacts and their complete browser receipt.
if [[ -n "${HOSTED_EDITOR_BROWSER_TARGETS:-}" ]]; then
  if [[ "${GITHUB_EVENT_NAME:-}" != "pull_request" ]]; then
    echo "Hosted browser subsets are only supported on pull requests." >&2
    exit 2
  fi
  python3 tools/ci/hosted_editor_selection.py --validate-browser-targets
  read -r -a graph_roots <<< "$HOSTED_EDITOR_BROWSER_TARGETS"
fi

prefetch() {
  lane_begin "Editor Wasm graph prefetch"
  lane_phase "Fetch hosted Editor Wasm graph" bazelisk fetch \
    ${source_args[@]+"${source_args[@]}"} "${graph_roots[@]}"
}

# Records the browser processes when a launch probe's browser does not close
# (browser-launch-probe.js). The record describes the host, so only GitHub's ephemeral runners
# make it; everywhere else, self-hosted runners included, it stays off.
stall_args=()
if [[ "${RUNNER_ENVIRONMENT:-}" == github-hosted ]]; then
  stall_args=(--test_env=DONNER_BROWSER_STALL_DIAGNOSTICS=launch-probe)
fi

# Runs `bazelisk COMMAND` on the graph. `build` and `test` take the same flags, so `test` finds
# the configuration `build` used and builds nothing that `build` has built.
graph_phase() {
  local phase="$1" command="$2"
  shift 2
  lane_phase "$phase" bazelisk "$command" ${source_args[@]+"${source_args[@]}"} \
    ${stall_args[@]+"${stall_args[@]}"} \
    --test_output=errors --keep_going --test_keep_going --nobuild_tests_only \
    --noskip_incompatible_explicit_targets --test_tag_filters= --flaky_test_attempts=1 \
    --local_resources=local_gpu=1 --zip_undeclared_test_outputs \
    --remote_download_outputs=toplevel '--remote_download_regex=.*(test[.]log|test[.]xml|outputs[.]zip)$' "$@"
}

build() {
  lane_begin "Hosted Editor Wasm graph"
  # A browser on the three-core hosted runner shares the CPU with whatever runs beside it, so
  # everything is built before the first browser starts. When a target fails to build (status 1),
  # the tests that could be built still run and report, and the lane still fails.
  local build_status=0
  (graph_phase "Build editor package and browser tests" build "${graph_roots[@]}") || build_status=$?
  if [[ "$build_status" -gt 1 ]]; then exit "$build_status"; fi
  graph_phase "Qualify editor package and browsers" test --nobuild_event_json_file_path_conversion \
    --build_event_json_file="${RUNNER_TEMP}/editor-wasm-graph.bep.json" "${graph_roots[@]}"
  exit "$build_status"
}

# The repository ignores MODULE.bazel.lock, so the builds before this resolved one in update mode.
# Rebuilding the package in error mode proves that generated lockfile is complete for the package
# configuration. Later steps may resolve more modules, so the proved lockfile is snapshotted here;
# the deployment candidate retains that snapshot and its digest, as the release CLIs do.
prove_lockfile() {
  local snapshot="$1"
  lane_begin "Prove the package's resolved module graph"
  lane_phase "Build package (lockfile update mode)" \
    bazelisk build --config=editor-wasm ${source_args[@]+"${source_args[@]}"} --lockfile_mode=update //tools/ci:editor_wasm_package
  lane_phase "Build package (lockfile error mode)" \
    bazelisk build --config=editor-wasm ${source_args[@]+"${source_args[@]}"} --lockfile_mode=error //tools/ci:editor_wasm_package
  lane_phase "Check generated lockfile" \
    python3 -B -m tools.release_cli check-lockfile --lockfile MODULE.bazel.lock
  lane_phase "Snapshot proved lockfile" cp MODULE.bazel.lock "${snapshot}"
}

[[ $# -ge 1 ]] || usage
command="$1"
shift
case "${command}" in
  prefetch | build)
    [[ $# -eq 0 ]] || usage
    "${command//-/_}"
    ;;
  prove-lockfile)
    [[ $# -eq 1 && -n "$1" ]] || usage
    prove_lockfile "$1"
    ;;
  *) usage ;;
esac
