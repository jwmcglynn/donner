#!/usr/bin/env bash
#
# lint.sh - run repo-wide source and formatting checks.
#
# The banned-patterns check used to be 476 per-target py_tests
# emitted by the donner_cc_* macros, which cost 714 of the test suite's 2297
# CPU-seconds to do work that takes about 2.5 seconds here, in one process.
#
# The file set is deliberately wider than the macros could see: they enumerated
# only plain-string `srcs`/`hdrs` of targets that `bazel test //...` reached, so
# `select()`-valued sources, label-form sources, `manual`-tagged targets, and
# files no target lists at all were never linted. This scans the trees.
#
# Checks enforced (see docs/coding_style.md and build_defs/check_banned_patterns.py):
# the repository's pinned clang-format (tools/format/clang_format.sh) including required braces,
# no `long long`, no `std::aligned_storage`,
# no user-defined literal operators, no hidden Unicode whitespace or typographic
# punctuation, no new hand-rolled XML markup scanning in non-test C++, and no new or worsened
# supported out-of-line method definition above the local decision-point complexity limit.
#
# Usage:
#   tools/lint.sh                 # lint donner/, examples/, tools/, benchmarks/, build_defs/
#   tools/lint.sh path [path...]  # lint specific files or directories

set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
repo_root="$(cd "${script_dir}/.." && pwd -P)"
cd "${repo_root}"

readonly kChecker="build_defs/check_banned_patterns.py"

# `examples/render_test.cc` and `examples/wasm_reproducer.cc` are excluded for the same reason the
# Lint workflow excluded them before this script existed.
readonly kExcludedPaths=(
  "examples/render_test.cc"
  "examples/wasm_reproducer.cc"
)

collect_sources() {
  local root="$1"
  local find_args=("${root}" \( -name .git -o -name node_modules -o -name third_party -o -name 'bazel-*' \) -prune -o -type f \( -name '*.cc' -o -name '*.h' -o -name '*.cpp' -o -name '*.hpp' \
    -o -name '*.mm' -o -name '*.bzl' -o -name '*.css' -o -name '*.html' -o -name '*.js' \
    -o -name '*.py' -o -name '*.sh' -o -name '*.ts' -o -name '*.tsx' \))
  local excluded
  for excluded in "${kExcludedPaths[@]}"; do
    find_args+=(! -path "${excluded}")
  done
  find_args+=(-print)
  find "${find_args[@]}"
}

selected_base=""
if [[ "${1:-}" == --changed-cpp ]]; then
  selected_base="$2"
  shift 2
  [[ "$selected_base" =~ ^[0-9a-f]{40}$ && $# -gt 0 ]] || exit 2
fi

lint_explicit_roots=$#
roots=("$@")
if [[ ${#roots[@]} -eq 0 ]]; then
  roots=(donner examples tools benchmarks build_defs)
fi

sources=()
for root in "${roots[@]}"; do
  if [[ -f "${root}" ]]; then
    sources+=("${root}")
    continue
  fi
  if [[ ! -d "${root}" ]]; then
    echo "lint.sh: no such file or directory: ${root}" >&2
    exit 1
  fi
  while IFS= read -r path; do
    sources+=("${path}")
  done < <(collect_sources "${root}" | sort)
done

if [[ ${#sources[@]} -eq 0 ]]; then
  echo "lint.sh: no sources found under: ${roots[*]}" >&2
  exit 1
fi

cpp_sources=()
for path in "${sources[@]}"; do
  case "$path" in
    *.cc|*.h|*.cpp|*.hpp|*.mm) cpp_sources+=("$path") ;;
  esac
done

# Formatting covers every tracked first-party C++ file. The banned-pattern policy covers
# the same source directories and exclusions as a full-tree run.
banned=("${sources[@]}")
if [[ -n "$selected_base" ]]; then
  banned=()
  for path in "${sources[@]}"; do
    case "$path" in
      examples/render_test.cc|examples/wasm_reproducer.cc) ;;
      donner/*|examples/*|tools/*|benchmarks/*|build_defs/*) banned+=("$path") ;;
    esac
  done
fi
if [[ ${lint_explicit_roots} -eq 0 ]]; then
  python3 "${kChecker}" --require-allowlisted-files -- "${sources[@]}"
elif [[ ${#banned[@]} -gt 0 ]]; then
  python3 "${kChecker}" -- "${banned[@]}"
fi

# The pinned clang-format (//tools/format:clang_format) is the repository's formatting baseline;
# `bazel test //...` checks the files Bazel targets list with the same binary. This full-tree
# check also covers files no target lists, and keeps InsertBraces enforcement independent of
# Bazel target reachability. Include tracked C++ utilities outside donner/ and examples/ while
# leaving vendored code alone. DONNER_CLANG_FORMAT overrides the command, for example with
# "xcrun clang-format" on Xcode 27.1, which matched the pinned binary when it was pinned.
format_sources=(${cpp_sources[@]+"${cpp_sources[@]}"})
if [[ ${lint_explicit_roots} -eq 0 ]]; then
  format_sources=()
  while IFS= read -r -d '' path; do
    if [[ "${path}" != third_party/* && -f "${path}" ]]; then
      format_sources+=("${path}")
    fi
  done < <(git ls-files -z -- '*.cc' '*.h' '*.cpp' '*.hpp' '*.mm')
fi
if [[ ${#format_sources[@]} -gt 0 ]]; then
  # An executable path is one word even with spaces; anything else is a command line.
  if [[ -n "${DONNER_CLANG_FORMAT:-}" && -x "${DONNER_CLANG_FORMAT}" ]]; then
    formatter=("${DONNER_CLANG_FORMAT}")
  else
    read -r -a formatter <<<"${DONNER_CLANG_FORMAT:-tools/format/clang_format.sh}"
  fi
  if ! command -v "${formatter[0]:-}" >/dev/null 2>&1; then
    echo "lint.sh: formatter not found: ${DONNER_CLANG_FORMAT:-tools/format/clang_format.sh}" >&2
    exit 1
  fi
  "${formatter[@]}" --dry-run --Werror --style="file:${repo_root}/.clang-format" \
    -- "${format_sources[@]}"
fi

# CodeFactor evaluates complexity only on changed methods. Mirror that locally without making
# existing repository debt block every lint run. The target branch can be overridden for stacked
# work with DONNER_LINT_BASE_REF; GitHub pull-request jobs supply GITHUB_BASE_REF; ordinary local
# branches compare to origin/main. Never use the feature branch's upstream, because an already
# pushed regression would then disappear from the next lint run.
if [[ -n "$selected_base" ]]; then
  # CI compared two immutable trees. They need not share locally available history.
  complexity_base_ref="$selected_base"
else
  complexity_base_ref="${DONNER_LINT_BASE_REF:-}"
  if [[ -z "${complexity_base_ref}" && -n "${GITHUB_BASE_REF:-}" ]]; then
    complexity_base_ref="origin/${GITHUB_BASE_REF}"
  fi
  if [[ -z "${complexity_base_ref}" ]]; then
    complexity_base_ref="origin/main"
  fi
  if ! complexity_target_commit=$(git rev-parse --verify --quiet "${complexity_base_ref}^{commit}"); then
    echo "lint.sh: cannot resolve complexity baseline '${complexity_base_ref}'" >&2
    echo "lint.sh: fetch the target branch or set DONNER_LINT_BASE_REF to its local ref" >&2
    exit 1
  fi
  # File selection and grandfathered complexity must use the same immutable ancestor. The target
  # may advance independently after a pull-request merge checkout was created.
  if ! complexity_base_ref=$(git merge-base "${complexity_target_commit}" HEAD); then
    echo "lint.sh: complexity target has no common ancestor with HEAD" >&2
    exit 1
  fi

fi

# Vendored code under third_party/ keeps its upstream style; the full-tree scan above skips it too.
complexity_sources=()
if [[ ${lint_explicit_roots} -gt 0 ]]; then
  complexity_sources=(${cpp_sources[@]+"${cpp_sources[@]}"})
else
  while IFS= read -r path; do
    if [[ -f "${path}" ]]; then
      complexity_sources+=("${path}")
    fi
  done < <(
    {
      git diff --name-only --diff-filter=ACMR "${complexity_base_ref}"...HEAD -- \
        '*.cc' '*.cpp' '*.h' '*.hpp' '*.mm'
      git diff --name-only --diff-filter=ACMR HEAD -- '*.cc' '*.cpp' '*.h' '*.hpp' '*.mm'
      git ls-files --others --exclude-standard -- '*.cc' '*.cpp' '*.h' '*.hpp' '*.mm'
    } | sort -u | grep -v '^third_party/'
  )
fi

if [[ ${#complexity_sources[@]} -gt 0 ]]; then
  python3 "${kChecker}" \
    --check-method-complexity \
    --complexity-baseline-ref "${complexity_base_ref}" \
    -- "${complexity_sources[@]}"
fi

[[ -z "$selected_base" ]] || exit 0

# Mirror the Python XML and complexity failures before the external review gate.
python_sources=()
while IFS= read -r path; do
  if [[ -f "${path}" ]]; then
    python_sources+=("${path}")
  fi
done < <(
  {
    git diff --name-only --diff-filter=ACMR "${complexity_base_ref}"...HEAD -- '*.py'
    git diff --name-only --diff-filter=ACMR HEAD -- '*.py'
    git ls-files --others --exclude-standard -- '*.py'
  } | sort -u
)
if [[ ${#python_sources[@]} -gt 0 ]]; then
  python3 tools/check_python_quality.py --base-ref "${complexity_base_ref}" "${python_sources[@]}"
fi
