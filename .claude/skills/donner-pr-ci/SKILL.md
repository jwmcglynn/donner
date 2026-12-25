---
name: donner-pr-ci
description: >
  PR lifecycle and CI triage playbook for Donner: the pre-push gate, PR hygiene rules
  (🤖 comment convention, no agent branding), bounded monitoring, merge rules,
  main.yml anatomy, and the transient-vs-real failure decision tree with artifact-driven
  diagnosis. Use when opening, updating, rebasing, or monitoring any PR; when responding to
  review comments; when a GitHub Actions check is red, hanging, or selected the wrong Bazel
  targets; or when deciding whether a PR is ready to merge.
---

# Donner PR & CI Playbook

## 1. Pre-push gate

1. Update against the actual PR base. Independent PRs normally target `origin/main`; genuine
   dependent PRs retain their reviewed parent through the supported stacked-PR workflow. Rebase
   only a branch you own, and never run Git commands in another worker's checkout. Stale bases hide
   merge conflicts and let bazel-diff pick the wrong targets.
2. `bazel test //...` — the default single source of truth for full local validation. It includes the
   `*_tiny` / `*_text_full` / `*_geode` variant wrappers.
   See the `donner-build-test` skill for flags and variant details.
3. `tools/lint.sh` — runs the repo-wide banned-patterns scan, pinned clang-format check, and
   changed-method complexity gate.
4. `python3 tools/cmake/gen_cmakelists.py --check` — validates the generated CMake mirror. If your
   change touches the mirror — anything under `tools/cmake/`, a generated `CMakeLists.txt`, or a
   `BUILD.bazel` change that adds/removes/renames targets or deps — also run it with
   `--check --build` (`--build` requires `--check`); plain `--check` is static and misses real
   compile drift that CI's CMake consumer builds (`main.yml` on Linux, `cmake.yml` on macOS)
   will catch.
5. `tools/format/clang_format.sh -i` on every modified C/C++ file: the pinned clang-format
   21.1.6 that `tools/lint.sh` and the Lint lane check with. Other versions can differ.
6. For fuzzer-sensitive changes (anything matching `fuzz.yml`'s PR paths:
   `**/*_fuzzer.{cc,cpp,h}`, `**/corpus/**`, `build_defs/rules.bzl`, or the workflow itself):
   `bazel test --config=asan-fuzzer <fuzzer target>`. On macOS this
   config is mandatory for fuzzers — Apple Clang lacks `libclang_rt.fuzzer_osx.a`, so without it
   fuzzers silently never link/run locally and the bug escapes to Linux CI. See `donner-fuzzing`.

There is no "preexisting failure" escape hatch: every red remains blocking. Fix failures within the
unit's scope. Route an unrelated base failure to the coordinator for one assigned repair owner and
linked repair; do not silently dismiss it or duplicate the fix across workers.

When the operator requests early delivery, a coherent unit may be pushed and opened as a normal PR
after affected tests, applicable formatting/generator checks, independent non-implementing review
of the exact diff, and a full security/privacy review bound to the exact candidate pass. Mark an
irrelevant review surface not applicable only with a reviewable rationale; the focused code review
does not replace this gate. Schedule the full gate and existing
applicable Geode editor integration matrix, then drive every required and advisory CI/review/conflict
gate green before merge readiness. New source changes invalidate affected evidence. Outside that
mode, complete the full gate before pushing.

## 2. Opening the PR

```sh
git push -u origin <branch>
gh pr create --title "..." --body "..."
```

Do not use draft PRs. Open a normal PR only when the unit is coherent and reviewable under the
default gate or the requested early-delivery gate above.

- **Title**: plain project-style description of the change. No agent branding — `[codex]`,
  `[claude]`, or tool-name prefixes are banned.
- **Description**: a normal, attribution-free summary. Do NOT put 🤖 in it and do NOT say it was
  written by an LLM or "opened on someone's behalf" — the 🤖 marker is reserved for _comments_.
- **No private-infrastructure references** anywhere (title, description, commits, comments):
  no private repo names, private design-doc numbers, or personal-notes links. Donner is public;
  state the motivation in self-contained terms.
- If bazel-diff target selection is likely wrong for your change (e.g. a data-file or generated
  dependency it can't see), force full coverage:

  ```sh
  gh pr edit <N> --add-label ci:full-test
  ```

  `determine-targets` in `main.yml` reads that label, falls back to `//...`, and sets its
  `full_test` output. A broader target selection preserves the trust and runner-routing gates.

## 3. Monitoring (default for every PR you create)

Use supported event waits when available. Otherwise poll at a bounded cadence only while the owning
task is active. Do not use a persistent loop, background shell sleep, or fixed polling interval.
Treat wake data as a prompt to confirm the real state through GitHub. Each pass:

```sh
gh pr checks <N>                                      # CI status
gh api repos/jwmcglynn/donner-svg/pulls/<N>/comments      # inline (diff) review comments
gh api repos/jwmcglynn/donner-svg/pulls/<N>/reviews       # review state + top-level review bodies
```

- `gh pr checks` exits non-zero whenever ANY check is non-passing — including still-pending
  ones — so a non-zero exit is routine mid-run. Parse the row text; don't gate on the exit code.
- The `/comments` endpoint only shows inline diff comments. Approval state (`APPROVED` vs
  `COMMENTED`) and top-level review summaries (e.g. the Codex review body) live in `/reviews` —
  that is where you check whether `jwmcglynn` has actually approved.
- Expect an automated code review within minutes of the PR opening. Address feedback with
  follow-up commits; reply to comments with a leading 🤖 (every AI-posted GitHub comment starts
  with 🤖 so humans can tell AI activity apart on the shared account).
- A Codex approval is NEVER sufficient — a `jwmcglynn` review is always required.

## 4. Merge gate (hard rules)

- **NEVER merge without explicit operator approval of that specific PR in the current
  conversation.** Green CI, Codex approval, and "obviously safe" do not substitute.
- When approved: `gh pr merge --squash` only. Merge commits and rebase-and-merge are banned on
  this repository.

## 5. main.yml anatomy (what each job means when triaging)

`main.yml` (workflow name "CI") runs on every push and on PRs targeting `main`. A PR runs it
when opened, reopened or pushed, not when its title or description is edited, so an edit does
not cancel or restart it. A base-branch change (retarget) runs the same jobs through
`pr_base_change.yml` (workflow "CI (base change)"), whose checks are named
`base-change-ci / <job>`. A later title or description edit never reruns it; the PR keeps
every run's checks on its head, so the base-change results stay visible until the next push.

A new head commit (PR opened, pushed or reopened) cancels the queued and in-progress runs of the
PR's earlier head in `main.yml`, `cmake.yml`, `lint.yml`, `bcr_preflight.yml`, `editor_wasm.yml`
and `sanitizers-pr.yml`: each groups those runs per workflow and PR number. A cancelled run for a
superseded commit is expected, not a failure, and needs no rerun. Nothing else cancels: pushes
(including `main`), schedules, dispatches, releases, label and edit events, base-change runs and
`pr_metadata.yml` each run in a group of their own. `tools/ci_concurrency_policy_tests.py` pins
the setting. Reopening a PR restarts its head's runs in place. Never rerun a run for a commit that
is no longer the PR's head: the rerun keeps its original event, rejoins the PR's group and cancels
the current head's run.

- **gatekeeper** — two outputs:
  - `is_duplicate_push`: a push to a branch that already has an open PR is skipped green
    (the PR-event run does the work). A green-skipped push run next to a PR run is intentional
    dedupe, not a failure. Pushes to `main` are never skipped.
  - `docs_only`: PRs touching only `docs/*`, `CHANGELOG*`, `.editorconfig`,
    `.gitignore`, or root-level `*.md` skip the build lanes. `.bazelignore` and `.gitmodules` are
    deliberately NOT in the allowlist (they change Bazel package discovery / vendored deps) —
    do not widen it. Some tests read documentation files, so determine-targets still runs for a
    docs-only PR, and its build lanes run when it selects a target.
- **determine-targets** — runs Tinder `bazel-diff` between the PR base and head SHAs to compute
  the affected target set. Key behaviors:
  - Base hashes are cached keyed on the base SHA (pushes to `main` pre-warm the cache).
  - Changes to `MODULE.bazel`, `WORKSPACE*`, `.bazelrc`, `build_defs/*`, `.github/workflows/*`,
    or `.github/actions/*` force full `//...` coverage automatically.
  - An empty affected set, missing SHAs, or the `ci:full-test` label also fall back to `//...`.
    The label additionally sets the job's `full_test` output without changing runner trust.
  - Check the job log before assuming under-selection — the fallback may already have fired.
- **linux** (ubuntu-24.04) and **macos** (xcode-27) - GitHub-hosted lanes running
  `bazelisk build/test --config=ci` on the selected targets. Note `test:ci` sets
  `--test_tag_filters=-perf`, so perf-tagged wall-clock tests never gate a PR (they run nightly
  in `perf.yml`).
- **linux-self-hosted** (ARM64) and **macos-self-hosted** - trusted PR lanes admitted by the
  runner gate. The per-OS repository switch, actor, triggering actor, PR author and repository
  provenance must all permit self-hosted execution. The macOS VM replaces the hosted `macos`
  build/test job; headless browser cases run there after native tests. The Linux lane runs
  selected native tests on ARM64; the coverage contract declares additional hosted-only
  obligations and accepted platform gaps. A full-test selection never overrides runner trust.
  Main pushes remain GitHub-hosted. Preserve the admission checks when changing lane membership.
- **macos-browser** (native ARM64) - runs only for trusted self-hosted macOS PRs with affected
  browser targets, including a full-graph fallback. It selects `requires_desktop_session` only;
  the VM selects `launches-browser` excluding those cases. Both partitions retain their own
  coverage receipts and failure artifacts. The native job uses the selected approved Xcode's
  BuildBuddy partition, a distinct test-result identity and unconditional credential cleanup.
  It restores no Actions snapshot and publishes no host-wide browser diagnostics. The dedicated
  `macos-metal` lane continues to own strict Metal validation and its negative canary.

Workflow map (all in `.github/workflows/`):

| Workflow             | Trigger                                                                                                                      | Role                                                                                                           |
| -------------------- | ---------------------------------------------------------------------------------------------------------------------------- | -------------------------------------------------------------------------------------------------------------- |
| `main.yml`           | push + PR (opened/synchronize/reopened) + `workflow_call`                                                                    | Required gate: Bazel build/test on Linux + macOS                                                               |
| `pr_base_change.yml` | PR edited                                                                                                                    | Calls `main.yml` only when the edit changed the base branch; a title or description edit skips                 |
| `pr_metadata.yml`    | PR opened/synchronize/reopened/edited                                                                                        | PR text checks (`tools/check_pr_body.py`); its own concurrency group, never touches CI                         |
| `cmake.yml`          | push to main + dispatch + PR touching CMake inputs (see its `paths`); branch push: Linux consumer only                       | macOS CMake build/ctest; branch-push Linux consumer with `--check`                                             |
| `lint.yml`           | push + PR                                                                                                                    | Whole-tree lint (`tools/ci/lint_lane.sh`)                                                                      |
| `sanitizers-pr.yml`  | PR touching Geode renderer paths                                                                                             | ASan+Geode suite                                                                                               |
| `sanitizers.yml`     | nightly cron + dispatch                                                                                                      | Full sanitizer sweep                                                                                           |
| `coverage.yml`       | nightly cron + dispatch (main only)                                                                                          | Complete-tree coverage; separate `upload-coverage` job sends it to Codecov (no PR runs or patch status)        |
| `fuzz.yml`           | nightly cron + dispatch + PR touching `**/*_fuzzer.{cc,cpp,h}`, `**/corpus/**`, `build_defs/rules.bzl`, or `fuzz.yml` itself | Fuzzer regression suite                                                                                        |
| `perf.yml`           | nightly cron + dispatch                                                                                                      | Wall-clock perf targets (discovered via `bazelisk query 'tests(//...) intersect attr("tags", "perf", //...)'`) |
| `editor_wasm.yml`    | nightly cron + dispatch                                                                                                      | Builds and browser-tests both editor backends; emits the reviewed Geode static-site candidate                  |
| `codeql.yml`         | disabled in repository settings (push + weekly cron when enabled)                                                            | CodeQL static analysis; not run while disabled, and not a release-candidate gate                               |
| `release.yml`        | release published/edited + manual dispatch                                                                                   | Release pipeline — see `donner-release`                                                                        |

**Check-name collisions**: `gh pr checks` interleaves every workflow's checks, and job names
repeat — `cmake.yml` also defines `gatekeeper`, `linux`, and `macos` (its build lanes show a
matrix suffix, e.g. `linux (tiny_skia)`). Other names you will see: `lint` and
`lint-self-hosted` (lint.yml), `asan-geode` (sanitizers-pr.yml). Disambiguate
by the run URL's workflow name, never by the job-name column alone.

## 6. Failure decision tree: transient vs real

**Transient means network-only.** Retry coverage is uneven: apt/brew installs in `main.yml`,
`fuzz.yml`, and `sanitizers*.yml` are wrapped in `nick-fields/retry` and retry automatically, but
`cmake.yml`'s install steps get zero automatic retries, and Bazel fetches are not retry-wrapped
either (the self-hosted LLVM fetch retries once by hand; GitHub-hosted lanes fetch inside the
build with no retry). chromium.googlesource.com rate limits are a known network flake class
(Skia CMake fetch is disabled in `cmake.yml` because of them). A manual rerun is acceptable for a
network failure that exhausted its automatic retries — or that never had any (e.g. `cmake.yml`
installs).

**Test, compile, linker, and pixel-diff failures are NEVER transient.** Root-cause them; never
blind-rerun. An unrelated base failure remains blocking: route it to the coordinator, who assigns
one repair owner and links the repair. Do not silently dismiss it or expand every parallel worker's
scope into the same fix.

Failure signatures and what they mean:

| Signature                                               | Likely cause                                                                 | First action                                                                                                                    |
| ------------------------------------------------------- | ---------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------- |
| `cmake.yml` red, `main.yml` green                       | CMake mirror drift the static check missed                                   | `python3 tools/cmake/gen_cmakelists.py --check --build` locally                                                                 |
| Linux-only compile error, macOS green                   | Type-width difference or macOS-only transitive include (doc 0016 Category 2) | Read the compiler error; add the missing include / fix the width                                                                |
| Fuzzer failure on Linux only                            | Fuzzers don't link on macOS without the LLVM toolchain (doc 0016 Category 3) | `bazel test --config=asan-fuzzer <target>` locally; see `donner-fuzzing`                                                        |
| Geode/Vulkan test fails on an Intel Arc Xe host locally | Hardware ICD picked over software rasterizer                                 | Add `--test_env=VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json --test_env=XDG_RUNTIME_DIR=/tmp` to fall back to llvmpipe |
| Pixel-diff failure                                      | Real rendering regression — never "anti-aliasing"                            | Pull the `actual_*/expected_*/diff_*.png` artifacts; see `donner-pixel-diff`                                                    |
| `sanitizers-pr.yml` failure                             | ASan finding under `--config=asan --config=geode` (blocking gate)            | Reproduce locally with the same configs; see `donner-geode-backend`                                                             |

## 7. Evidence gathering — download artifacts before theorizing

- Every failed `main.yml` lane uploads a `bazel-test-failure-<job>-<os>-<arch>` artifact
  containing `test.log`, `test.xml`, and everything under `test.outputs/` (undeclared outputs,
  including pixel-diff PNGs) from `bazel-testlogs`. Download it first:

  ```sh
  gh run download <run-id> -n 'bazel-test-failure-linux-Linux-X64' -D /tmp/ci-fail
  ```

  (List available names with `gh run view <run-id>` or `gh api` if unsure.)
- The self-hosted Linux lane additionally uploads `ci-diagnostics-<job>-<attempt>` on every run
  (3-day retention): `manifest.txt`, `target-list.txt`, `report.md`, and per-phase `profile.gz`
  plus any `stall.txt` under `build/` and `test/`. `report.md` is the full report, generated on
  the runner from the Bazel build event and execution logs; those raw logs stay on the runner
  because they record its effective Bazel configuration. Read `report.md` first. To re-derive
  the profile timing locally:

  ```sh
  gh run download <run-id> -n 'ci-diagnostics-<job>-<attempt>' -D /tmp/ci-diag
  python3 tools/ci_diagnostics_report.py /tmp/ci-diag
  ```

  Stdlib-only; prints Bazel phase timing plus the slowest compiles and links. Per-test wall
  times and console tails need the build event logs, so they appear only in the uploaded
  `report.md`. Safe on partial artifacts. The argument must be the real extracted directory — a
  wrong path silently yields a near-empty "No ... profile captured" report, not an error.
- **Diagnosability-gap rule** (AGENTS.md, Pull Request Workflow item 8): if a CI failure cannot be
  diagnosed because logs, screenshots, undeclared outputs, or artifacts are missing, that is a CI
  bug — fix the workflow/test harness to expose the evidence. Do not leave failures opaque or rely
  on blind reruns.

## 8. Deeper references

- `AGENTS.md` § Pull Request Workflow — the canonical 8-item checklist this skill expands.
- `CLAUDE.md` §§ Pull Requests, AI Comment Convention, Always-Green Main,
  No Private-Infra References.
- `docs/design_docs/0016-ci_escape_prevention.md` — the CI-escape taxonomy (Categories 1–9)
  behind the failure-signature table.
- `docs/design_docs/0031-ci_hardening_2026q2.md` — current CI architecture plan (workflow split,
  runtime reduction, sanitizer-lane status).
- Sibling skills: `donner-build-test` (Bazel commands, configs, variants),
  `donner-bugfix-discipline` (red→green requirements before a PR claims a fix),
  `donner-pixel-diff` (image-diff triage), `donner-fuzzing` (fuzzer repro/triage),
  `donner-release` (release.yml).
