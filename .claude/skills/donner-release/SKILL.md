---
name: donner-release
description: >-
  Cutting a Donner release end-to-end: pre-release quality gates, RELEASE_NOTES.md rules, the
  dedicated build-report commit that gets tagged, GitHub Release + binary verification, Bazel
  Central Registry (BCR) publishing pre-flight, and dependency-update handling. Use when preparing
  or cutting a release, editing RELEASE_NOTES.md, running tools/generate_build_report.py,
  preparing BCR publication (.bcr/, bcr_preflight.yml, publish_bcr.yml), or handling Renovate/dependency PRs.
---

# Donner Release Engineering

Canonical docs — read these before improvising; this skill is the map, they are the territory:

| Doc                                            | What it holds                                                                                               |
| ---------------------------------------------- | ----------------------------------------------------------------------------------------------------------- |
| `docs/release_checklists/release_checklist.md` | The release checklist template. Work it top to bottom.                                                      |
| `docs/design_docs/0018-bcr_release.md`         | BCR publishing runbook + common-failures table.                                                             |
| `docs/design_docs/0011-v0_5_release.md`        | v0.5 milestone plan; §"v0.5 Retrospective" lists release-process bugs carried forward.                      |
| `docs/design_docs/0028-v1_0_release.md`        | v1.0 plan; Phase 1 tracks the BCR publish root-cause.                                                       |
| `docs/updating_dependencies.md`                | Dependency pinning rule and the LLVM toolchain update flow.                                                 |
| `docs/ProjectRoadmap.md`                       | Roadmap source of truth; update post-release.                                                               |
| `docs/release_checklists/`                     | Per-release manual checklists (currently `v0_8_showcase_checklist.md`, the showcase-asset authoring steps). |

0011 and 0028 are milestone plans; for execution only the cited sections matter (0011 §"v0.5
Retrospective" and §"Phase 2: Fuzzer Run", 0028 Phase 1) — skip the phase-by-phase implementation
logs.

`.claude/agents/ReleaseBot.md` encodes the same guardrails for the agent persona.

## Release sequence (order matters)

1. Pre-release quality gates (below) — all green.
2. Documentation audit (checklist §Pre-Release: Documentation).
3. Write the `RELEASE_NOTES.md` entry for the new version.
4. Bump `module(name = "donner-svg", version = ...)` in `MODULE.bazel` to the release version (drop
   the `-pre` suffix). Required for **every** release, not just BCR publishes — a tag whose
   MODULE.bazel still says `-pre` is a defect. `docs/release_checklists/release_checklist.md` has no version-bump
   item (the step only appears as BCR pre-flight gate #1 in 0018); do it anyway.
5. **Last of all**: the dedicated build-report commit. It is the commit that gets tagged.
6. Qualify the exact main commit with BCR Preflight (dispatch it on `main`; pushes do not run
   it), then tag, push the tag, create the GitHub Release and verify that its artifacts match
   the qualified bytes.
7. (If BCR publish is in scope) obtain separate approval and prepare the fork — see §BCR publishing.
8. Post-release: update `docs/ProjectRoadmap.md` (mark milestone shipped), announce.

Any code fix discovered after the tag is a point-release concern. The tag never moves
retroactively — moving it breaks the GitHub source-tarball integrity hash that BCR records.

## Pre-release quality gates

From `docs/release_checklists/release_checklist.md` (each gate exists because a past release shipped without it):

- **Warning-clean build**: `bazel build //donner/...` with zero warnings. Warnings do NOT fail
  the build (no `-Werror` in `.bazelrc`) and Bazel does not re-emit warnings for cached actions,
  so an incremental build hides them. Run `bazel clean`, then run
  `bazel build //donner/... > /tmp/donner-build.log 2>&1`. Verify that the build succeeds before
  checking that `grep -Ei '(^|: )warning:' /tmp/donner-build.log` prints nothing.
- **Doxygen warning-free**: run `tools/doxygen.sh > /tmp/donner-doxygen.log 2>&1`, verify the wrapper
  succeeds, then verify `grep -Ei '(^|: )warning:' /tmp/donner-doxygen.log` prints nothing. The
  wrapper keeps local QA aligned with the deployed version stamp and Doxygen binary. Common causes:
  unescaped `@font-face` in comments (use backticks), broken `\ref` targets, undocumented public
  compounds.
  The gate was waived once, for v0.5, by explicit operator decision (0011 §Retrospective) - treat it
  as a hard gate; only the operator can waive it, per release.
- **Tests green**: `bazel test //...` - the single validation command. The `donner_cc_test`
  variant wrappers (`*_tiny` / `*_text_full` / `*_geode`; `build_defs/rules.bzl`) make it cover
  the TinySkia / text-full / Geode lanes with no separate `--config=` invocation.
- **Fuzzers run** with no new crashes. Precedent (v0.5, 0011 §"Phase 2: Fuzzer Run"): all 21
  fuzzers for 10 minutes each under `--config=asan-fuzzer` — see donner-fuzzing.
- **CMake build verified** — `python3 tools/cmake/gen_cmakelists.py --check --build` plus a CMake
  build/test pass. See donner-build-test.
- **Showcase demo generates and renders** (v0.8 onward):
  `//donner/editor/tests:showcase_asset_tests` (defined in `donner/editor/tests/BUILD.bazel`)
  generates the derived SVG from `donner_splash.svg` and fails if generation, parsing, or
  rendering is invalid. `//donner/editor/tests:editor_sample_catalog_tests` verifies that the
  built-in Donner Showcase entry generates the same kind of derived output at runtime.
  `//donner/editor/tools:generate_showcase_asset_cli_tests` rejects same-path, symlink, and hard-link
  output aliases so the generator cannot overwrite the canonical input.
- **Live showcase is styled and recorded** (v0.8): complete the interactive walkthrough and recording
  review in `docs/release_checklists/v0_8_showcase_checklist.md`. The automated fixture is a workflow
  smoke test and does not prescribe the release-facing composition.
- **Experimental gates removed from shipped features**: delete
  `static constexpr bool IsExperimental = true` declarations entirely (absence is the
  non-experimental default — do not set to `false`).

## RELEASE_NOTES.md rules

- **Shipped entries are frozen history. Never retroactively edit them**, not even to "clarify".
  Historical notes record what was true at ship time; corrections and new information go in the
  next release's section. If asked to update an old entry, decline and add to the next one.
- You MAY draft/edit the section for the **unreleased** in-progress version (marked
  `*Date: <unreleased>*`) freely, including typo/link fixes.
- Entry shape (follow prior entries): high-level summary, categorized "What's Changed" bullets,
  breaking changes, "What's Included" build artifacts, a minimal usage code example, and a full
  changelog link (`compare/vOLD...vNEW`).

## The build-report commit invariant

The build report is regenerated as a **dedicated commit containing nothing else**, landing
**after** every other release-blocking change including the `RELEASE_NOTES.md` update. Rationale:
this commit is the one that gets tagged, so the report must describe exactly the tagged tree, and
mixing other changes in would invalidate CI evidence for them.

```sh
python3 tools/generate_build_report.py --all --save docs/build_report.md
```

- `--all` runs every section (coverage, tests, binary size, documentation link, public targets,
  external deps) — it is slow. For a fast partial while iterating: `--binary-size --public-targets`.
- The coverage section requires `lcov` and `genhtml` on `$PATH` (`brew install lcov` /
  `apt install lcov`) — install them before the release run, or the tool reports them missing.
- The run also refreshes `docs/reports/coverage.zip` (lcov HTML repacked as one archive) and
  `docs/reports/binary-size/`; commit those alongside `docs/build_report.md`
  (`tools/build_docs.sh` extracts them into the Doxygen site).
- Commit message pattern: `Release vX.Y.Z: regenerate build report`.
- Verify this commit is CI-green end-to-end before tagging it.
- If a license annotation is missing from the external-deps section, the repo-name join key is not
  matching — see `_normalize_external_dependency_repo`, `_PACKAGE_URL_FALLBACKS`, and
  `_PACKAGE_LICENSE_KIND_OVERRIDES` in `tools/generate_build_report.py`.

## Tag + GitHub Release

```sh
git tag -a vX.Y.Z -m "Donner SVG vX.Y.Z"        # on the build-report commit
git push origin vX.Y.Z
gh release create vX.Y.Z --title "Donner SVG vX.Y.Z" --notes-file release_body.md
```

- `release_body.md` is a scratch file: the new `RELEASE_NOTES.md` section body **without** the
  `## vX.Y.Z` heading (the `--title` flag supplies the title), plus exactly one
  `Release-Candidate-Preflight: <run-id>/<attempt>` line for the reviewed successful attempt.
  The Release workflow rejects a missing or ambiguous marker. Write the scratch file under
  `/tmp` (or the scratchpad) or delete it before the next commit.
- Publishing the release triggers `.github/workflows/release.yml`, which downloads the selected
  BCR Preflight attempt and attaches its already qualified source archive and Linux/macOS CLI
  binaries. The Release workflow verifies the retained bytes and does not rebuild them.
- Verify on the release page: correct tag, both binaries attached, body renders correctly.
- Existing tags (query, don't assume): `git tag -l 'v*'`.

## BCR publishing (Bazel Central Registry)

`docs/design_docs/0018-bcr_release.md` is the runbook. Before preparing a registry entry,
inspect existing Donner entries and PRs, the approved Release run, and the exact preflight
attempt. Do not create another release tag to retry a registry-only error. Useful queries:

```sh
gh pr list --repo bazelbuild/bazel-central-registry --search "donner in:title" --state all
gh run list --repo jwmcglynn/donner-svg --workflow=publish_bcr.yml
gh run view <run-id> --repo jwmcglynn/donner-svg --log-failed
```

### How the pipeline works

`BCR Preflight` qualifies the source archive and CLI binaries for an exact main commit. The
Release workflow publishes those retained bytes. A separate, manually dispatched
`.github/workflows/publish_bcr.yml` checks the successful Release run and its candidate record
(`donner-X.Y.Z.candidate.json`, the digest in the release body, and its attestation), and takes
the approved archive SHA-256 and preflight attempt from the record. Tokenless jobs stage the
registry entry that preflight generated and admission-validated (the record's `bcr-entry`),
never regenerating it: its module, presubmit and source files byte for byte, and `metadata.json`
derived from the current registry's history and the template. They verify source integrity,
module files and metadata, and retain and recheck a Git bundle. The protected push job uses no
external actions: it downloads the same artifact with the runner's GitHub CLI and verifies its
digest, base, commit and tree before the final push step.
Only that step receives the fork-only contents-write `PUBLISH_TOKEN` from the
`bcr-fork-preparation` environment. The empty-expected ref lease rejects any existing branch.
The workflow prints a compare link and suggested title/body. Opening an upstream PR requires a
separate approval of the exact destination and content.

### What BCR consumers get

Tiny-skia renderer + text-base (`stb_truetype`) only. text-full (HarfBuzz/WOFF2) and the Geode
GPU backend are **not** BCR-consumable: their repos are fetched by the `dev_dependency = True`
module extension `third_party/bazel/non_bcr_deps.bzl`, which Bazel strips when Donner is consumed
as a `bazel_dep`. Any target reaching one of those hidden repos must be gated with
`target_compatible_with` on the relevant config_setting, or BCR presubmit breaks.

### Pre-flight gates (run all; each has bitten before)

1. **Version match**: `grep -n '^module(' MODULE.bazel` — the `version` must equal the tag being
   pushed (a `-pre` suffix like `0.8.0-pre` means the bump has not been stamped yet).
2. **No non-dev overrides**:
   ```sh
   grep -nE '^(git_repository|new_git_repository|git_override|archive_override)' MODULE.bazel
   ```
   Interpret matches, don't just count them: a `git_override` is acceptable **only if** the module
   it overrides is declared `bazel_dep(..., dev_dependency = True)` (consumers never resolve dev
   deps, and overrides in a non-root module are ignored anyway). A `git_override` on a
   **non-dev** dep is a release blocker: consumers would silently ignore the override and try to
   fetch a version (often `0.0.0`) that does not exist on BCR. The `use_repo_rule` import line
   also matches — ignore it.
3. **Consumer simulation cquery** (the most important gate): run the `bazel cquery` from
   0018 §"BCR-consumer simulation" over the BCR target allowlist and grep for
   `@skia|@harfbuzz|@woff2|@wgpu_native|@resvg-test-suite|@bazel_clang_tidy` source files. Must
   return zero matches; a match means a target on the allowlist needs `target_compatible_with`
   gating.
4. **Presubmit allowlist current**: `.bcr/presubmit.yml` `build_targets` must cover every new
   top-level public library added under `//donner` since the last release — new libraries are not
   picked up automatically.
5. **Tarball layout**: `.bcr/source.template.json` `strip_prefix` is `donner-{VERSION}` (GitHub
   archive convention: repo name + version).

Failure signature → fix table: 0018 §"Common failures & fixes". A missing protected fork token
stops preparation; an existing branch causes the create-only push to fail for manual inspection.

## Dependency updates (Renovate + toolchains)

`renovate.json` (query it — these settings drift): schedule "on the 1st through 7th day of the
month"; PRs labeled `bot`; `ignorePaths: **/third_party/**` (vendored code is updated by hand);
digest pinning disabled for `com_google_absl` and `imgui`; `skia` rate-limited to a monthly
schedule. Treat Renovate PRs like any other PR: full `bazel test //...` before merge, and
cross-check the CMake mirror in `tools/cmake/gen_cmakelists.py`: deps in
`_MODULE_TO_FETCHCONTENT` pick up the MODULE.bazel version at generation time, but
`_HARDCODED_FETCHCONTENT` (currently absl, entt) pins versions by hand and Renovate never touches
that file — bump the pin there too, then run
`python3 tools/cmake/gen_cmakelists.py --check --build` (see donner-pr-ci, donner-build-test).

Pin every dependency to a release tag or version, never a commit (`AGENTS.md`, General
Practices): for a dependency Renovate tracks, a commit pin makes it propose every upstream commit,
and `third_party/` fetches, which Renovate ignores, follow the same rule by hand. To content-pin a
non-BCR fetch, use the release's published asset, or its tag source archive if it publishes none,
with its `sha256`.

LLVM toolchain: `MODULE.bazel` declares `toolchains_llvm` as a BCR `bazel_dep` that a
version-less `single_version_override` patches (`third_party/patches/`).
`docs/updating_dependencies.md` describes the version bump, the patch, and the
`local_path_override` flow for testing a sibling checkout.

## Volatile facts — query, never trust memory

| Fact                     | Query                                                                       |
| ------------------------ | --------------------------------------------------------------------------- |
| Current module version   | `grep -n '^module(' MODULE.bazel`                                           |
| Existing release tags    | `git tag -l 'v*'`                                                           |
| BCR generator pin        | `grep -n -e 'contrib/publish-to-bcr@v' .github/workflows/bcr_preflight.yml` |
| Unreleased notes section | `grep -n 'unreleased' RELEASE_NOTES.md`                                     |
| BCR presubmit allowlist  | `grep -A40 'build_targets' .bcr/presubmit.yml`                              |

## Related skills

- donner-build-test — bazel configs (`text-full`, variants), CMake mirror gate.
- donner-pr-ci — CI lanes, merge policy (never merge without operator approval; squash only).
- donner-fuzzing — running the fuzz targets for the pre-release gate.
- donner-docs — Doxygen build, docs-site generation (`tools/build_docs.sh`).
- donner-embedding — what BCR/CMake consumers see; consumer-facing API surface.
