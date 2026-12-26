#!/usr/bin/env bash
#
# determine_targets.sh - the CI workflow's target selection: which Bazel targets a run builds and
# tests, and which optional lanes it needs. Each subcommand is one step of the workflow's
# determine-targets job and writes that step's outputs to $GITHUB_OUTPUT.
#
# Usage: tools/ci/determine_targets.sh pr-meta|determine|determine-hosted-editor|select-wgpu-reference|skip-docs-only
#        bazel run //tools/ci:plan -- pr-meta|determine|determine-hosted-editor|select-wgpu-reference|skip-docs-only
#
#   pr-meta                The revision whose bazel-diff hashes the job restores or saves
#                          (`base_sha`): for a pull request, its test merge's first parent, or
#                          the payload's base commit when the checkout is the head itself, or
#                          empty for any other checkout; this commit on a main push; otherwise
#                          empty.
#   determine              The affected targets (`fallback`, `affected`, `full_test`) and the
#                          hints that gate optional lanes (`browser_affected`,
#                          `metal_affected` and the `wgpu_reference_*` outputs).
#   determine-hosted-editor  Whether a hosted PR needs the full graph or a proven browser subset.
#   select-wgpu-reference  Whether a pull request runs the Linux WebGPU resvg reference (`run`),
#                          from the `determine` outputs passed in WGPU_REFERENCE_AFFECTED,
#                          WGPU_REFERENCE_CHANGED, WGPU_REFERENCE_UNKNOWN and FULL_TEST (each
#                          may be unset, which reads as empty).
#   skip-docs-only         Whether a docs-only pull request skips the test jobs (`skip`): only when
#                          DOCS_ONLY is `true` and AFFECTED, the `determine` selection, is the
#                          no-affected-targets placeholder. Some tests read documentation files, so
#                          a documentation change they read runs them.
#
# Run from the workspace checkout. The subcommands read the GitHub Actions default environment
# (GITHUB_EVENT_NAME, GITHUB_EVENT_PATH, GITHUB_REF, GITHUB_SHA, GITHUB_WORKSPACE, RUNNER_TEMP).
# `determine` runs the bazel-diff JAR that tools/ci/fetch_bazel_diff.sh saved in $RUNNER_TEMP,
# java, git and bazelisk.

# Each output is appended as its own line, in the order the selection decides it.
# shellcheck disable=SC2129

set -euo pipefail

# The largest affected-target list, in bytes, that `determine` passes inline in a job output.
# Downstream jobs put the inline output into one environment variable, and Linux rejects any
# single environment or argument string over 128 KiB. When a selection exceeds 96 KiB, `determine`
# writes it to `$RUNNER_TEMP/affected-targets.txt`, sets `affected_overflow=true` with an empty
# `affected`, and the workflow hands the file to downstream jobs as a run artifact instead of
# falling back to //... Queries inside this script always use `--query_file`.
readonly kMaxInlineSelectionBytes=98304

# `bazel run` starts in the runfiles tree; the selection reads the checkout.
if [[ -n "${BUILD_WORKSPACE_DIRECTORY:-}" ]]; then
  cd "${BUILD_WORKSPACE_DIRECTORY}"
fi

# Writes the bazel-diff hash of every target in the workspace $1 to the file $2. Every hashing
# runs through here, with the same options:
# - --no-keep_going: a query error fails the hashing, so no selection rests on a partial graph.
# - --excludeExternalTargets: do not query //external:all-targets. That package does not exist
#   when WORKSPACE is disabled, as it is here, and the query fails. bazel-diff skips it by itself
#   only when `bazel mod graph` succeeds, and that command evaluates the module extensions of
#   the whole dependency graph, including ones no build here loads, so it fails on this
#   workspace. With --keep_going the failed query was ignored, so skipping it hashes exactly
#   what was hashed before.
generate_hashes() {
  java -jar "$RUNNER_TEMP/bazel-diff.jar" generate-hashes \
    --includeTargetType --no-keep_going --excludeExternalTargets \
    -w "$1" \
    -b bazelisk \
    "$2"
}

read_pr_event() {
  eval "$(
    python3 -c 'import json, os, shlex; event = json.load(open(os.environ["GITHUB_EVENT_PATH"], encoding="utf-8")); pr = event.get("pull_request", {}); labels = [label.get("name", "") for label in pr.get("labels", [])]; values = {"BASE_SHA": pr.get("base", {}).get("sha", ""), "HEAD_SHA": pr.get("head", {}).get("sha", ""), "FORCE_FULL_TEST": "true" if "ci:full-test" in labels else "false"}; print("\n".join(f"{key}={shlex.quote(value)}" for key, value in values.items()))'
  )"
}

# The event payload's base commit lags the base branch once other changes merge, while the
# test merge is built on the branch tip: compare with the merge's first parent, and require its
# second parent to be this PR head. A checkout of the head itself compares with the payload's
# base commit. Any other checkout fails, including one too shallow to list the merge's parents:
# `determine` then selects full coverage and `pr-meta` reports no base to restore.
tested_base() {
  [[ -n "$BASE_SHA" && -n "$HEAD_SHA" ]] || return 1
  local ancestry checkout first second extra
  ancestry=$(git rev-list --parents -1 HEAD) || return 1
  read -r checkout first second extra <<< "$ancestry"
  if [[ "$checkout" == "$HEAD_SHA" ]]; then
    # A caller checking out the PR head directly has no synthetic merge parent.
    printf '%s\n' "$BASE_SHA"
  elif [[ -n "$first" && "$second" == "$HEAD_SHA" && -z "$extra" ]]; then
    printf '%s\n' "$first"
  else
    return 1
  fi
}

# Only an identical base, PR head and actual build checkout prove there is no source delta.
# An unavailable Git object, base drift or a full-suite override takes the normal planning path.
identical_pr_tree() {
  local base_tree head_tree checkout_tree
  [[ -n "$BASE_SHA" && -n "$HEAD_SHA" && "$FORCE_FULL_TEST" == "false" ]] || return 1
  base_tree=$(git rev-parse --verify "${BASE_SHA}^{tree}") || return 1
  head_tree=$(git rev-parse --verify "${HEAD_SHA}^{tree}") || return 1
  [[ -n "$base_tree" && "$base_tree" == "$head_tree" ]] || return 1
  checkout_tree=$(git rev-parse --verify 'HEAD^{tree}') || return 1
  [[ "$base_tree" == "$checkout_tree" ]]
}

pr_meta() {
  base_sha=""
  if [[ "$GITHUB_EVENT_NAME" == "pull_request" ]]; then
    read_pr_event
    base_sha=$(tested_base) || base_sha=""
    BASE_SHA="$base_sha"
    if identical_pr_tree; then
      echo "identical_tree=true" >> "$GITHUB_OUTPUT"
    fi
  elif [[ "$GITHUB_REF" == "refs/heads/main" ]]; then
    # Pre-warm the cache for future PRs whose base is this main commit.
    base_sha="$GITHUB_SHA"
  fi
  echo "base_sha=$base_sha" >> "$GITHUB_OUTPUT"
}

select_hosted_editor() {
  local graph="$1" planner="$2"
  local roots
  if ! roots="$(cd "$graph/head" && bazelisk query --nokeep_going \
      'tests(//tools/ci:hosted_editor_wasm_graph + //tools/ci:hosted_wasm_budgets) + //tools/ci:hosted_editor_wasm_package + //tools/ci:editor_wasm_package')"; then
    echo "Hosted Editor Wasm root query failed; keeping the full graph."
    return
  fi
  printf '%s\n' "$roots" > "$graph/hosted-roots.txt"
  python3 "$planner/hosted_editor_selection.py" "$graph/affected.txt" "$graph/hosted-roots.txt" >> "$GITHUB_OUTPUT"
}

# Some inputs change the hosted workflow without a Bazel edge: the scripts its build job
# runs, sources or imports. Keep the complete graph if a change might reach these or
# dependencies outside the loading graph.
hosted_editor_unhashed_input() {
  local path
  while IFS= read -r path; do
    case "$path" in
      .github/workflows/editor_wasm.yml|tools/ci/editor_wasm*|tools/ci/hosted_editor_selection.py|tools/run-browser-ci.sh|\
      tools/ci_check_runner_disk.sh|tools/ci_select_macos_xcode.sh|tools/ci_macos_xcode.txt|\
      tools/ci_disk_cache.py|tools/render_notice.py|tools/release_cli.py|tools/native_delivery.py|\
      tools/ci/free_hosted_macos_disk.sh|tools/ci/lane.sh|tools/ci/macos_remote_shadow.py)
        return 0
        ;;
    esac
  done
  return 1
}

# Writes the final selection inline when it fits in one environment variable, or to
# `$RUNNER_TEMP/affected-targets.txt` for artifact handoff when it does not.
publish_selection() {
  local LC_ALL=C
  local affected="$1"
  local affected_file="$2"
  if (( ${#affected} <= kMaxInlineSelectionBytes )); then
    echo "fallback=false" >> "$GITHUB_OUTPUT"
    echo "affected=$affected" >> "$GITHUB_OUTPUT"
    return
  fi
  if [[ -z "${RUNNER_TEMP:-}" ]]; then
    echo "::error::RUNNER_TEMP is unset; cannot stage large affected-target list (${#affected} bytes)."
    exit 1
  fi
  local staged="$RUNNER_TEMP/affected-targets.txt"
  cp "$affected_file" "$staged"
  echo "The affected-target list has ${#affected} bytes (over ${kMaxInlineSelectionBytes});" \
    "staging it as $staged for artifact handoff instead of falling back to //...."
  echo "fallback=false" >> "$GITHUB_OUTPUT"
  echo "affected=" >> "$GITHUB_OUTPUT"
  echo "affected_overflow=true" >> "$GITHUB_OUTPUT"
}

# Maps a changed path under a vendored local repository declared in MODULE.bazel to its
# repository name. `determine_targets_tests.py` keeps this mapping equal to MODULE.bazel.
vendored_repo_for_path() {
  case "$1" in
    third_party/css-parsing-tests/*) printf '%s\n' "css-parsing-tests" ;;
    third_party/entt/*) printf '%s\n' "entt" ;;
    third_party/stb/*) printf '%s\n' "stb" ;;
    third_party/tiny-skia-cpp/*) printf '%s\n' "tiny-skia-cpp" ;;
    *) return 1 ;;
  esac
}

# Adds the transitive main-repository consumers of each changed vendored local repository to
# `$2` (the affected-targets file), using a single loading-phase query over `//...`. Assumes the
# four vendored local repositories are leaf repos with no external-repo indirection between them
# and the main repository. Fails (returns non-zero) if the query fails, the output cannot be
# parsed, or any changed vendored repository has zero direct consumers in the main repository graph.
add_vendored_repo_consumers() {
  local head_dir="$1" affected_file="$2" repos_list="$3" graph_json="$4"
  if ! (
    cd "$head_dir" &&
    bazelisk query --nokeep_going --noimplicit_deps --output=streamed_jsonproto \
      --proto:output_rule_attrs=name --noproto:default_values 'kind(".* rule", //...)'
  ) > "$graph_json"; then
    return 1
  fi
  python3 - "$graph_json" "$affected_file" "$repos_list" <<'PYTHON'
from collections import defaultdict, deque
import json
from pathlib import Path
import sys

graph_path, affected_path = Path(sys.argv[1]), Path(sys.argv[2])
repos = [repo for repo in sys.argv[3].splitlines() if repo]
if not repos:
    sys.exit(0)

direct = {repo: set() for repo in repos}
rdeps = defaultdict(set)
rule_names = set()

def matching_repo(label):
    if not label.startswith("@") or "//" not in label:
        return None
    repo_part = label.split("//", 1)[0].lstrip("@")
    for repo in repos:
        if repo_part == repo or repo_part.endswith("+" + repo):
            return repo
    return None

with graph_path.open(encoding="utf-8") as handle:
    for line in handle:
        line = line.strip()
        if not line:
            continue
        item = json.loads(line)
        rule = item.get("rule")
        if not rule:
            continue
        name = rule["name"]
        rule_names.add(name)
        for out in rule.get("ruleOutput", []):
            rdeps[name].add(out)
        for inp in rule.get("ruleInput", []):
            if inp.startswith("//"):
                rdeps[inp].add(name)
            else:
                repo = matching_repo(inp)
                if repo is not None:
                    direct[repo].add(name)

missing = [repo for repo in repos if not direct[repo]]
if missing:
    print(f"No direct main-repository consumers found for vendored repo(s): {', '.join(missing)}")
    sys.exit(1)

impacted = set()
for repo in repos:
    queue = deque(direct[repo])
    visited = set(direct[repo])
    while queue:
        current = queue.popleft()
        for parent in rdeps.get(current, ()):
            if parent not in visited:
                visited.add(parent)
                queue.append(parent)
    reached_rules = visited & rule_names
    print(f"Vendored repo @{repo}: {len(direct[repo])} direct, {len(reached_rules)} transitive main-repo rule(s).")
    impacted |= reached_rules

impacted &= rule_names

existing = {line.strip() for line in affected_path.read_text(encoding="utf-8").splitlines() if line.strip()}
merged = sorted(existing | impacted)
affected_path.write_text("\n".join(merged) + ("\n" if merged else ""), encoding="utf-8")
PYTHON
}

determine() {
  local selection="${1:-standard}"
  local planner_dir
  planner_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
  if [[ "$GITHUB_EVENT_NAME" != "pull_request" ]]; then
    echo "Non-PR event; keeping full //... coverage."
    echo "fallback=true" >> "$GITHUB_OUTPUT"
    echo "affected=" >> "$GITHUB_OUTPUT"
    echo "full_test=false" >> "$GITHUB_OUTPUT"

    if [[ "$GITHUB_REF" == "refs/heads/main" ]]; then
      cached="$HOME/.cache/bazel-diff-base-hashes/$GITHUB_SHA.json"
      if [[ ! -f "$cached" ]]; then
        echo "Pre-warming bazel-diff hash cache for $GITHUB_SHA."
        mkdir -p "$(dirname "$cached")"
        # A failure fails the job: hashing that fails here fails for every pull request against
        # this commit, so main turns red instead of the selection breaking silently.
        if ! generate_hashes "$GITHUB_WORKSPACE" "$cached"; then
          rm -f "$cached"
          echo "::error::bazel-diff could not hash $GITHUB_SHA; the target selection is broken."
          exit 1
        fi
      fi
    fi
    exit 0
  fi

  read_pr_event

  if [[ -z "$BASE_SHA" || -z "$HEAD_SHA" ]]; then
    echo "Missing PR base/head SHA; falling back to //...."
    echo "fallback=true" >> "$GITHUB_OUTPUT"
    echo "affected=" >> "$GITHUB_OUTPUT"
    echo "full_test=false" >> "$GITHUB_OUTPUT"
    echo "wgpu_reference_unknown=true" >> "$GITHUB_OUTPUT"
    exit 0
  fi

  if [[ "$FORCE_FULL_TEST" == "true" ]]; then
    echo "ci:full-test label present; forcing full //... coverage."
    echo "fallback=true" >> "$GITHUB_OUTPUT"
    echo "affected=" >> "$GITHUB_OUTPUT"
    echo "full_test=true" >> "$GITHUB_OUTPUT"
    exit 0
  fi

  echo "full_test=false" >> "$GITHUB_OUTPUT"

  if ! BASE_SHA=$(tested_base); then
    echo "Cannot bind the tested checkout to the PR head; selecting full //... coverage."
    echo "fallback=true" >> "$GITHUB_OUTPUT"
    echo "affected=" >> "$GITHUB_OUTPUT"
    echo "wgpu_reference_unknown=true" >> "$GITHUB_OUTPUT"
    exit 0
  fi

  if identical_pr_tree; then
    if [[ "$selection" == "hosted-editor" ]]; then
      echo "hosted_editor_mode=unaffected" >> "$GITHUB_OUTPUT"
      return
    fi
    echo "Identical source trees; no affected build or test targets."
    echo "browser_affected=false" >> "$GITHUB_OUTPUT"
    echo "metal_affected=false" >> "$GITHUB_OUTPUT"
    echo "fallback=false" >> "$GITHUB_OUTPUT"
    echo "affected=//tools/ci:no_affected_targets" >> "$GITHUB_OUTPUT"
    exit 0
  fi

  # Use the merge base of the tested base and PR head for path hints. A two-dot diff from the
  # tested base also sees main's changes since the fork and can incorrectly trigger full CI for
  # an unrelated workflow edit. Fail closed: if merge-base cannot be computed, diff from the
  # tested base (over-inclusion only ever widens to the fallback path, never skips it).
  if diff_base="$(git merge-base "$BASE_SHA" "$HEAD_SHA")"; then
    echo "Using merge-base $diff_base as diff basis."
  else
    echo "git merge-base failed; using base tip $BASE_SHA as diff basis."
    diff_base="$BASE_SHA"
  fi
  changed_files="$(git diff --name-only "$diff_base" "$HEAD_SHA")"

  if [[ -z "$changed_files" ]]; then
    echo "No changed files detected; falling back to //...."
    echo "fallback=true" >> "$GITHUB_OUTPUT"
    echo "affected=" >> "$GITHUB_OUTPUT"
    echo "wgpu_reference_unknown=true" >> "$GITHUB_OUTPUT"
    exit 0
  fi

  # Workflow logic kept in scripts so the workflow files stay thin. A change to one of
  # them changes what CI runs exactly as a workflow edit does, so it selects the same
  # coverage as a change to this workflow. List only scripts moved out of a workflow, and the
  # lane entry point and table that hold the Bazel steps' commands.
  is_workflow_logic() {
    case "$1" in
      tools/ci/bazel_watchdog.sh|tools/ci/determine_targets.sh|tools/ci/fetch_bazel_diff.sh)
        return 0
        ;;
      tools/ci/lane.py|tools/ci/lanes.py)
        return 0
        ;;
    esac
    return 1
  }

  # Direct renderer/GPU/image inputs and this lane's workflow still select the oracle
  # when an infra change makes bazel-diff fall back before it can report affected targets.
  wgpu_reference_changed=false
  while IFS= read -r path; do
    if is_workflow_logic "$path"; then
      wgpu_reference_changed=true
      break
    fi
    case "$path" in
      donner/svg/renderer/*|donner/gpu/*|donner/svg/resources/*|donner/svg/components/resources/*)
        wgpu_reference_changed=true
        break
        ;;
      donner/svg/SVGImageElement.*|donner/svg/SVGFEImageElement.*|third_party/resvg-test-suite/*)
        wgpu_reference_changed=true
        break
        ;;
      third_party/bazel/non_bcr_deps.bzl|third_party/BUILD.wgpu_native*|MODULE.bazel|MODULE.bazel.lock|.bazelrc)
        wgpu_reference_changed=true
        break
        ;;
      build_defs/*.bzl|build_defs/BUILD.bazel|.github/workflows/main.yml)
        wgpu_reference_changed=true
        break
        ;;
    esac
  done <<< "$changed_files"
  echo "wgpu_reference_changed=$wgpu_reference_changed" >> "$GITHUB_OUTPUT"

  # The browser tests' npm lockfile and Playwright browser manifest reach Bazel
  # through module extensions, not as files in the build graph, so bazel-diff
  # cannot attribute a change to them. A change to them adds every browser test to
  # the selection below. (The tests list package.json as a data file, so bazel-diff
  # sees it, but a dependency bump changes it together with the lockfile.)
  browser_inputs_changed=false
  while IFS= read -r path; do
    case "$path" in
      donner/editor/wasm/tests/package.json|donner/editor/wasm/tests/package-lock.json|donner/editor/wasm/tests/pnpm-lock.yaml|donner/editor/wasm/tests/browsers.*.json)
        echo "Browser test dependency change selects the browser partitions: $path"
        browser_inputs_changed=true
        break
        ;;
    esac
  done <<< "$changed_files"

  # Inputs bazel-diff cannot attribute to targets: Bazel's own configuration and module
  # definition, build_defs/BUILD.bazel (changing a bool_flag default or config_setting alters
  # select() consumers that bazel-diff does not report), the composite actions, and this
  # workflow and the one that calls it on a base change. Another workflow cannot change this
  # workflow's Bazel commands, and bazel-diff accurately hashes build_defs/*.bzl rule/macro
  # definitions and constants loaded by BUILD files.
  # Vendored local repositories declared in MODULE.bazel are separate Bazel repositories that
  # bazel-diff does not hash (--excludeExternalTargets skips //external), so a change below any
  # of their paths is mapped to the exact transitive main-repository reverse-dependency closure
  # below (failing closed to //... if the query fails or finds no direct consumers). A policy test
  # in determine_targets_tests.py keeps vendored_repo_for_path equal to MODULE.bazel.
  should_fallback=false
  vendored_repo_changed=false
  vendored_repos_changed=""
  while IFS= read -r path; do
    [[ -z "$path" ]] && continue
    if [[ "$should_fallback" != "true" ]]; then
      if is_workflow_logic "$path"; then
        echo "Infra change requires full //... coverage: $path"
        should_fallback=true
      else
        case "$path" in
          MODULE.bazel|.bazelversion|WORKSPACE|WORKSPACE.*|.bazelrc|build_defs/BUILD.bazel)
            echo "Infra change requires full //... coverage: $path"
            should_fallback=true
            ;;
          .github/actions/*|.github/workflows/main.yml|.github/workflows/pr_base_change.yml)
            echo "Infra change requires full //... coverage: $path"
            should_fallback=true
            ;;
        esac
      fi
    fi
    if repo_name="$(vendored_repo_for_path "$path")"; then
      vendored_repo_changed=true
      case $'\n'"$vendored_repos_changed"$'\n' in
        *$'\n'"$repo_name"$'\n'*) ;;
        *)
          echo "Vendored repository change maps to @${repo_name} consumers: $path"
          vendored_repos_changed+="${vendored_repos_changed:+$'\n'}$repo_name"
          ;;
      esac
    fi
  done <<< "$changed_files"

  if [[ "$should_fallback" == "true" ]]; then
    if [[ "$selection" == "hosted-editor" ]]; then
      return
    fi
    # A full selection skips the graph diff, so without this a change to an input of the
    # hashing itself (these scripts, this workflow, the action that pins bazel-diff, or Bazel's
    # version, configuration, modules and rules) would first fail on main. Hash this revision
    # once, fail on error, and discard the hashes. It costs one query of the graph.
    echo "Checking that bazel-diff can hash this revision."
    self_check="$(mktemp)"
    if ! generate_hashes "$PWD" "$self_check"; then
      rm -f "$self_check"
      echo "::error::bazel-diff could not hash this revision; the target selection is broken."
      exit 1
    fi
    rm -f "$self_check"
    echo "fallback=true" >> "$GITHUB_OUTPUT"
    echo "affected=" >> "$GITHUB_OUTPUT"
    if [[ "$vendored_repo_changed" == "true" ]]; then
      echo "wgpu_reference_unknown=true" >> "$GITHUB_OUTPUT"
    fi
    exit 0
  fi

  # Succeeds when a path on standard input reaches Bazel other than as a hashed graph file.
  has_unhashed_input() {
    local path
    while IFS= read -r path; do
      case "$path" in
        BUILD|*/BUILD|BUILD.*|*/BUILD.*|*.BUILD|*.bzl|MODULE.bazel*|.bazel*|*/.bazel*|WORKSPACE*)
          return 0
          ;;
        third_party/*|*package-lock.json|*pnpm-lock.yaml)
          return 0
          ;;
        # The native Metal job's inputs that it runs outside Bazel.
        tools/ci/verify_unified_tests.py|tools/ci_metal_toolchain.py|tools/ci_select_macos_xcode.sh|tools/ci_macos_xcode.txt|\
        tools/ci_bazel_test.sh)
          return 0
          ;;
      esac
    done
    return 1
  }

  if [[ "$selection" == "hosted-editor" ]]; then
    # Match the actual compared trees for inputs outside Bazel. The PR's fork-point
    # hint list above is useful for ordinary CI but cannot prove hosted irrelevance.
    local hosted_changed
    hosted_changed="$(git diff --name-only "$BASE_SHA" HEAD)"
    if [[ "$browser_inputs_changed" == "true" ]] ||
        has_unhashed_input <<< "$hosted_changed" ||
        hosted_editor_unhashed_input <<< "$hosted_changed"; then
      echo "Hosted Editor Wasm input requires full graph coverage."
      return
    fi
  fi

  work_dir="$(mktemp -d)"
  base_dir="$work_dir/base"
  head_dir="$work_dir/head"
  cleanup() {
    git worktree remove --force "$base_dir" 2>/dev/null || true
    git worktree remove --force "$head_dir" 2>/dev/null || true
    rm -rf "$work_dir"
  }
  trap cleanup EXIT

  # Hash the tested base against the actual checkout. This excludes changes
  # already on main and includes reverse dependencies first introduced on main.
  merge_sha="$(git rev-parse HEAD)"
  git worktree add --detach "$head_dir" "$merge_sha"

  cached_base="$HOME/.cache/bazel-diff-base-hashes/$BASE_SHA.json"
  if [[ -s "$cached_base" ]]; then
    echo "Using cached bazel-diff base hashes for $BASE_SHA."
    cp "$cached_base" "$work_dir/base-hashes.json"
  else
    git worktree add --detach "$base_dir" "$BASE_SHA"
    generate_hashes "$base_dir" "$work_dir/base-hashes.json"
    # Pull request runs only restore the Actions cache; main pushes save it.
    mkdir -p "$(dirname "$cached_base")"
    cp "$work_dir/base-hashes.json" "$cached_base"
  fi

  generate_hashes "$head_dir" "$work_dir/head-hashes.json"

  java -jar "$RUNNER_TEMP/bazel-diff.jar" get-impacted-targets \
    -tt Rule \
    -w "$head_dir" \
    -b bazelisk \
    -sh "$work_dir/base-hashes.json" \
    -fh "$work_dir/head-hashes.json" \
    -o "$work_dir/affected.txt"

  # bazel-diff can report a changed repository as //external:name even when
  # hashing excludes the old WORKSPACE package. Bazel 9 cannot query that
  # marker, and it alone does not identify the repository's consumers.
  if grep -q '^//external:' "$work_dir/affected.txt"; then
    echo "Repository change reported by bazel-diff; keeping full graph coverage."
    if [[ "$selection" != "hosted-editor" ]]; then
      echo "fallback=true" >> "$GITHUB_OUTPUT"
      echo "affected=" >> "$GITHUB_OUTPUT"
      echo "wgpu_reference_unknown=true" >> "$GITHUB_OUTPUT"
    fi
    return
  fi

  if [[ "$selection" == "hosted-editor" ]]; then
    # Hosted test labels are manual and would be discarded by the ordinary planner.
    select_hosted_editor "$work_dir" "$planner_dir"
    return
  fi

  if [[ "$vendored_repo_changed" == "true" ]]; then
    if ! add_vendored_repo_consumers "$head_dir" "$work_dir/affected.txt" \
        "$vendored_repos_changed" "$work_dir/main-rules.jsonl"; then
      echo "Could not map vendored repository consumers; falling back to //...."
      echo "fallback=true" >> "$GITHUB_OUTPUT"
      echo "affected=" >> "$GITHUB_OUTPUT"
      echo "wgpu_reference_unknown=true" >> "$GITHUB_OUTPUT"
      exit 0
    fi
  fi

  if grep -Eq ':ci_(darwin_|linux_build_|linux_gpu_)|:linux_hardware_gpu_tests$' "$work_dir/affected.txt"; then
    (
      cd "$head_dir"
      bazelisk query --nokeep_going 'kind("ci_platform_(test|build) rule", attr(tags, "ci-darwin-(test|build)", //...)) union kind("filegroup rule", attr(tags, "ci-linux-build-only", //...)) union kind("(ci_platform_test|test_suite) rule", attr(tags, "ci-linux-hardware-gpu", //...))'
    ) > "$work_dir/darwin-variants.txt"
    python3 - "$work_dir/affected.txt" "$work_dir/darwin-variants.txt" <<'PYTHON'
from pathlib import Path
import sys

affected, variants = map(Path, sys.argv[1:])
generated = set(variants.read_text().splitlines())
affected.write_text("".join(line for line in affected.read_text().splitlines(keepends=True)
                            if line.rstrip("\n") not in generated))
PYTHON
  fi

  # Drop blank lines and surrounding whitespace while preserving target order.
  python3 - "$work_dir/affected.txt" <<'PYTHON'
from pathlib import Path
import sys

path = Path(sys.argv[1])
labels = [line.strip() for line in path.read_text(encoding="utf-8").splitlines() if line.strip()]
path.write_text("\n".join(labels) + ("\n" if labels else ""), encoding="utf-8")
PYTHON

  # An empty difference selects nothing only when it is proof that no target changed: both
  # revisions were hashed completely and compared (the hashing runs its queries without
  # --keep_going, so a query error fails it, and any failure ends this step with an error and no
  # selection), and every changed path reaches Bazel only as a file of the hashed build graph.
  # Inputs Bazel reads outside that graph fall back to //... instead: the browser tests'
  # module extension manifests, lockfiles and Bazel configuration, BUILD and rule definition
  # files, third_party, which holds the source trees of local repositories, and the files the
  # native Metal job runs outside Bazel. The selection is then a target that builds and tests
  # nothing, so every lane reports an empty test set and the gated lanes skip.
  if [[ ! -s "$work_dir/affected.txt" && "$browser_inputs_changed" != "true" ]] &&
      ! has_unhashed_input <<< "$changed_files"; then
    echo "bazel-diff hashed both revisions and found no affected target, and every changed" \
      "path is a file of the build graph; nothing to build or test."
    echo "browser_affected=false" >> "$GITHUB_OUTPUT"
    echo "metal_affected=false" >> "$GITHUB_OUTPUT"
    echo "fallback=false" >> "$GITHUB_OUTPUT"
    echo "affected=//tools/ci:no_affected_targets" >> "$GITHUB_OUTPUT"
    exit 0
  fi
  if [[ ! -s "$work_dir/affected.txt" ]]; then
    echo "bazel-diff produced no affected targets; falling back to //...."
    echo "fallback=true" >> "$GITHUB_OUTPUT"
    echo "affected=" >> "$GITHUB_OUTPUT"
    exit 0
  fi

  # The manual reference is removed from normal affected targets below. Capture its
  # pre-filter impact so only PRs that reach the pixel corpus run its 16 Linux shards.
  reference_targets="$(
    cd "$head_dir"
    bazelisk query --keep_going \
      'tests(//tools/ci:linux_wgpu_resvg_reference) union labels(dep, tests(//tools/ci:linux_wgpu_resvg_reference))'
  )"
  if [[ -z "$reference_targets" ]]; then
    echo "::error::Linux WebGPU resvg suite has no test target."
    exit 1
  fi
  printf '%s\n' "$reference_targets" > "$work_dir/reference-targets.txt"
  if python3 - "$work_dir/affected.txt" "$work_dir/reference-targets.txt" <<'PYTHON'
from pathlib import Path
import sys

affected = set(Path(sys.argv[1]).read_text(encoding="utf-8").splitlines())
reference = {line.strip() for line in Path(sys.argv[2]).read_text(encoding="utf-8").splitlines() if line.strip()}
sys.exit(0 if affected & reference else 1)
PYTHON
  then
    echo "wgpu_reference_affected=true" >> "$GITHUB_OUTPUT"
  fi

  # Quote each label once: npm package labels contain query operators such as `+`.
  python3 - "$work_dir/affected.txt" "$work_dir/quoted-affected.txt" <<'PYTHON'
from pathlib import Path
import sys

labels = [line.strip() for line in Path(sys.argv[1]).read_text(encoding="utf-8").splitlines() if line.strip()]
Path(sys.argv[2]).write_text(" ".join(f'"{label}"' for label in labels), encoding="utf-8")
PYTHON

  # BEGIN macos-metal selection (metal_affected).
  # The native Metal job reruns fixed suites with test caching off, so it runs only when
  # Bazel finds a test of those suites in the affected set (bazel-diff marks a test
  # affected when anything it depends on changed), or a changed path is one bazel-diff
  # cannot attribute or one the job runs outside Bazel. The dependency inputs are the
  # WebGPU reference list's (non-registry dependency definitions, the module lockfile)
  # plus every third-party BUILD overlay. It reads the selection before manual targets
  # are filtered out, like the reference above. Fail closed: any query failure, or suites
  # with no tests, selects the job.
  metal_affected=false
  while IFS= read -r path; do
    case "$path" in
      third_party/bazel/non_bcr_deps.bzl|MODULE.bazel.lock|third_party/BUILD.*|third_party/*.BUILD|\
      tools/ci/verify_unified_tests.py|tools/ci_metal_toolchain.py|tools/ci_select_macos_xcode.sh|tools/ci_macos_xcode.txt|tools/ci_bazel_test.sh)
        echo "Metal job input changed: $path"
        metal_affected=true
        break
        ;;
    esac
  done <<< "$changed_files"
  if [[ "$metal_affected" != "true" ]]; then
    metal_suites='tests(//tools/ci:metal_full_validation + //tools/ci:metal_preflight + //tools/ci:metal_offline_compiler + //tools/ci:metal_native)'
    printf 'set(%s) intersect %s\n' "$(<"$work_dir/quoted-affected.txt")" "$metal_suites" > "$work_dir/metal-query.txt"
    if metal_tests="$(cd "$head_dir" && bazelisk query --keep_going "$metal_suites")" &&
        [[ -n "$metal_tests" ]] &&
        metal_targets="$(cd "$head_dir" && bazelisk query --keep_going --query_file="$work_dir/metal-query.txt")"; then
      if [[ -n "$metal_targets" ]]; then
        echo "Affected Metal suite tests:"
        printf '%s\n' "$metal_targets"
        metal_affected=true
      fi
    else
      echo "Metal suite query failed or found no tests; selecting the native Metal job."
      metal_affected=true
    fi
  fi
  echo "metal_affected=$metal_affected" >> "$GITHUB_OUTPUT"
  # END macos-metal selection.

  printf 'attr("tags", "manual", set(%s))\n' "$(<"$work_dir/quoted-affected.txt")" > "$work_dir/manual-query.txt"
  manual_affected="$(
    cd "$head_dir"
    bazelisk query --keep_going --query_file="$work_dir/manual-query.txt"
  )"
  if [[ -n "$manual_affected" ]]; then
    printf '%s\n' "$manual_affected" > "$work_dir/manual-affected.txt"
    python3 - "$work_dir/affected.txt" "$work_dir/manual-affected.txt" <<'PYTHON'
from pathlib import Path
import sys

affected_path, manual_path = map(Path, sys.argv[1:])
manual = {line.strip() for line in manual_path.read_text(encoding="utf-8").splitlines() if line.strip()}
labels = [line.strip() for line in affected_path.read_text(encoding="utf-8").splitlines() if line.strip() and line.strip() not in manual]
affected_path.write_text("\n".join(labels) + ("\n" if labels else ""), encoding="utf-8")
PYTHON
    echo "Filtered $(grep -c . "$work_dir/manual-affected.txt") manual-tagged affected target(s)."
  fi

  if [[ ! -s "$work_dir/affected.txt" ]]; then
    echo "Only manual-tagged affected targets detected; falling back to //... coverage."
    echo "fallback=true" >> "$GITHUB_OUTPUT"
    echo "affected=" >> "$GITHUB_OUTPUT"
    exit 0
  fi

  # The default-text and Geode wrappers keep all resvg cases. The scoped max wrapper
  # covers the full shaping tier's text cases in affected PRs. Omit the nontext
  # duplicate only when the default wrapper is in the exact selection. Wildcard
  # fallback and full-graph CI still run both max partitions.
  python3 - "$work_dir/affected.txt" <<'PYTHON'
from pathlib import Path
import sys

path = Path(sys.argv[1])
max_nontext = "//donner/svg/renderer/tests:resvg_test_suite_max_nontext"
default_resvg = "//donner/svg/renderer/tests:resvg_test_suite_default_text"
labels = [line.strip() for line in path.read_text(encoding="utf-8").splitlines() if line.strip()]
if max_nontext in labels and default_resvg in labels:
    labels = [label for label in labels if label != max_nontext]
    path.write_text("\n".join(labels) + ("\n" if labels else ""), encoding="utf-8")
PYTHON

  # Dependency manifests feed every browser test: add them all to the selection, so
  # each browser partition sees the changed dependency inputs. Fail closed: if they
  # cannot be listed, fall back to //....
  if [[ "$browser_inputs_changed" == "true" ]]; then
    if manifest_tests="$(
      cd "$head_dir"
      bazelisk query --keep_going \
        'attr("tags", "launches-browser", tests(//...)) except attr("tags", "manual", //...)'
    )" && [[ -n "$manifest_tests" ]]; then
      manifest_labels=()
      while IFS= read -r label; do
        if [[ -n "$label" ]]; then
          manifest_labels+=("$label")
          printf '%s\n' "$label" >> "$work_dir/affected.txt"
        fi
      done <<< "$manifest_tests"
      echo "Added browser tests for changed dependency manifests: ${manifest_labels[*]}"
    else
      echo "Could not list browser tests for changed dependency manifests; falling back to //...."
      echo "fallback=true" >> "$GITHUB_OUTPUT"
      echo "affected=" >> "$GITHUB_OUTPUT"
      exit 0
    fi
  fi

  # Trusted PRs split browser tests between the VM and native desktop. Ask
  # the PR's merge graph whether any affected test launches a browser. bazel-diff hashes
  # every transitive input in the build graph, including the Wasm package and the spec
  # files these tests read; changed dependency manifests added their tests above.
  # Fail closed: a failed query selects the browser job.
  python3 - "$work_dir/affected.txt" "$work_dir/browser-query.txt" <<'PYTHON'
from pathlib import Path
import sys

labels = [line.strip() for line in Path(sys.argv[1]).read_text(encoding="utf-8").splitlines() if line.strip()]
quoted = " ".join(f'"{label}"' for label in labels)
Path(sys.argv[2]).write_text(f'attr("tags", "launches-browser", set({quoted}))\n', encoding="utf-8")
PYTHON
  if browser_targets="$(
    cd "$head_dir"
    bazelisk query --keep_going --query_file="$work_dir/browser-query.txt"
  )"; then
    if [[ -n "$browser_targets" ]]; then
      echo "Affected browser targets:"
      printf '%s\n' "$browser_targets"
      echo "browser_affected=true" >> "$GITHUB_OUTPUT"
    else
      echo "browser_affected=false" >> "$GITHUB_OUTPUT"
    fi
  else
    echo "Browser target query failed; selecting the native desktop browser job."
    echo "browser_affected=true" >> "$GITHUB_OUTPUT"
  fi

  affected="$(
    python3 -c 'import pathlib, sys; labels = [line.strip() for line in pathlib.Path(sys.argv[1]).read_text(encoding="utf-8").splitlines() if line.strip()]; print(" ".join(labels))' "$work_dir/affected.txt"
  )"
  publish_selection "$affected" "$work_dir/affected.txt"
}

select_wgpu_reference() {
  run_reference=false
  # The workflow step passes the `determine` outputs in its env; an unset one reads as empty.
  if [[ "${WGPU_REFERENCE_AFFECTED:-}" == "true" ||
        "${WGPU_REFERENCE_CHANGED:-}" == "true" ||
        "${WGPU_REFERENCE_UNKNOWN:-}" == "true" ||
        "${FULL_TEST:-}" == "true" ]]; then
    run_reference=true
  fi
  echo "run=$run_reference" >> "$GITHUB_OUTPUT"
}

skip_docs_only() {
  skip=false
  if [[ "${DOCS_ONLY:-}" == "true" && "${AFFECTED:-}" == "//tools/ci:no_affected_targets" ]]; then
    skip=true
  fi
  echo "skip=$skip" >> "$GITHUB_OUTPUT"
}

usage() {
  echo "usage: tools/ci/determine_targets.sh pr-meta|determine|determine-hosted-editor|select-wgpu-reference|skip-docs-only" >&2
  exit 2
}

[[ $# -eq 1 ]] || usage
if [[ -z "${GITHUB_OUTPUT:-}" ]]; then
  echo "determine_targets.sh writes step outputs to the file named by GITHUB_OUTPUT; set it." >&2
  exit 2
fi
case "$1" in
  pr-meta) pr_meta ;;
  determine) determine ;;
  determine-hosted-editor) determine hosted-editor ;;
  select-wgpu-reference) select_wgpu_reference ;;
  skip-docs-only) skip_docs_only ;;
  *) usage ;;
esac
