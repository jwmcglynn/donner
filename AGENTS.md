# AGENT Instructions for Donner Repository

Modern C++20 SVG project. Source lives in `donner/`.

## Coding Style

- [Google C++ Style Guide](https://google.github.io/styleguide/cppguide.html) with C++20 and SVG naming modifications; 100-char line limit enforced by `.clang-format`.
- Folders: `lower_snake_case`. Files: `UpperCamelCase` (matching main class), `.cc`/`.h`/`_tests.cc`. Headers: `#pragma once`, then `/// @file`.
- Includes: project `#include "donner/path/file.h"` (repo-relative), system/third-party `#include <lib/header.h>`.
- Doxygen on all public APIs: `///` single-line, `/** */` multi-line, `//!<` trailing. `@param` for all params. Use `\ref` for cross-references. Encouraged on internal/private APIs too, not just public ones.
- **Inline comments are precise and rare, not decorative.** Default to no comment; add one only for a non-obvious WHY (hidden constraint, workaround, invariant), in a single line wherever possible. A multi-line block that restates the code or over-explains a mechanism is noise — shrink or delete it. **Doxygen doc comments are the exception** — apply them liberally, public or internal (per the line above); that's documentation, not the noise this rule targets.
- All code in `donner` namespace (sub-namespaces like `donner::svg`).
- Naming: Classes `UpperCamelCase`, methods `lowerCamelCase`, static/global functions `UpperCamelCase`, members `trailingUnderscore_`, constants `kUpperCamelCase`, enum values `UpperCamelCase`. Include units in names (`timeoutMs`) or use strong types. Properties use `thing()` / `setThing()`.
- Strings: `std::string_view` (non-owning), `RcString` (owning), `RcStringOrRef` (flexible API param). Helpers in `"donner/base/StringUtils.h"`.
- **Non-owning view return types are a dangling-reference footgun (issue #603).** `*Ref` view
  types (`XMLQualifiedNameRef`, `RcStringOrRef`), `std::string_view`, `std::span`, and `const T&`
  to a temporary are for **in-parameters**, not return types or data members, unless the lifetime
  contract is documented and enforced. The reported bug: `tagName().name` cached as a
  `std::string_view` across statements dereferenced the small-string-optimized inline bytes of the
  destroyed temporary `XMLQualifiedNameRef`. Prefer returning an owning type (`RcString`,
  `XMLQualifiedName`) when it is cheap. When a view return is genuinely warranted (it aliases stable
  storage), annotate the aliasing accessor with `UTILS_LIFETIME_BOUND` (from `base/Utils.h`, which
  maps to `[[clang::lifetimebound]]`/`[[msvc::lifetimebound]]` and is a no-op on GCC) so Clang's
  `-Werror=dangling` (enabled in `.bazelrc` for Donner-owned sources) and `--config=clang-tidy`
  (`clang-diagnostic-dangling` under `WarningsAsErrors: "*"`) reject binding the view to a
  temporary. Never cache `view.member` of a returned temporary `*Ref` in a local
  `std::string_view`; copy into an owning `RcString`/`std::string` instead.
- Use `enum class` with `operator<<` for debugging. Prefer `operator<=>` with explicit `operator==` (gtest bug workaround).
- Use `auto` sparingly — only when type is obvious or for standard patterns (iterators, `ParseResult`).
- Assert with `UTILS_RELEASE_ASSERT` / `UTILS_RELEASE_ASSERT_MSG` (release) or `assert(cond && "msg")` (debug).
- **No C++ exceptions** — do not use `throw`, `try`, `catch`, or target-specific
  `-fexceptions`; return explicit error/status values instead.
- **No `std::any`** — use concrete types, `std::variant`, forward declarations, or existing handle/value wrappers.

## Architecture

Donner is a dynamic SVG engine (browser-like, not a static renderer). It builds an in-memory DOM that can be inspected, modified, styled, and re-rendered.

### Public API Boundary

- The ECS is an internal implementation detail. It may be discussed in developer docs, design docs,
  and internal architecture notes, but public-facing docs should describe Donner in terms of the
  SVG DOM, documents, elements, styles, resources, and rendering.
- Do not expose new public APIs whose names or required concepts depend on ECS internals, including
  entities, components, registries, systems, raw entity handles, or EnTT types, unless explicitly
  approved as an advanced escape hatch. Prefer DOM-shaped wrappers and typed value handles.
- Public Doxygen for user-facing APIs must not require users to understand the ECS. If a public
  method touches internal storage for legacy or advanced use, document it as an advanced/internal
  escape hatch and keep it out of general API guides, getting-started docs, examples, and release
  notes.
- **`SVG*` APIs are strictly a one-way facade — core systems never depend on them.** `SVGDocument`,
  `SVGElement`, and `SVG*Element` (`//donner/svg:svg_element_impl`, `//donner/svg:svg_core`,
  `//donner/svg`) are thin DOM wrappers over the ECS. Core systems (`//donner/svg/components/**`,
  `//donner/svg/renderer:rendering_context`, `//donner/svg/resources/**`,
  `//donner/svg/properties/**`, `//donner/svg/parser:parser_core`, `//donner/svg/text/**`) must
  never take a build or header dependency on `SVG*` facade targets, and subsystem logic or internal
  queries (such as `components::AnimationSystem::nextAnimationFrameTime(Registry&)`) belong on the
  owning `*System` rather than on `SVGDocument` or `SVG*Element`. Internal callers invoke the
  owning system directly under document access instead of adding internal-only methods to
  `SVGDocument`. See `docs/design_docs/0076-svg_facade_boundary.md`; enforced by
  `//donner/svg:svg_systems_facade_boundary_audit_test`.

### Core Components

- **Parser Suite**: Layered parsers — `donner::xml` (XML/document tree), `donner::svg::parser` (SVG structure/attributes), `donner::css::parser` (stylesheets/selectors/values), `donner::parser` (shared types: numbers, lengths).
- **CSS** (`donner::css`): CSS3 toolkit producing `SelectorRule` and `Declaration` objects.
- **Styling** (`Property`, `PropertyRegistry`, `StyleSystem`): Consumes CSS data, implements SVG style model (presentation attributes, cascading, inheritance) → `ComputedStyleComponent`.
- **Document Model (ECS)**: Built on **EnTT**. Entities = SVG elements, Components = data (`TreeComponent`, `StyleComponent`, `PathComponent`), Systems = logic (`LayoutSystem`, `StyleSystem`, `ShapeSystem`).
- **API Frontend** (`donner::svg::SVG*Element`): User-facing wrappers around ECS entities/components.
- **Rendering**: `RendererDriver` emits commands through `RendererInterface`. **TinySkia** is the
  default software renderer. **Geode** uses native Metal on macOS, native Vulkan on Linux and the
  browser GPU runtime in WebAssembly; enable it with `--config=geode`. A pinned Linux test-only
  wgpu-native implementation remains for resvg pixel comparison. `Renderer` is the public facade;
  CMake uses `DONNER_RENDERER_BACKEND` where supported.
- **Base Library** (`donner::base`): Common utilities (`RcString`, `Vector2`, `Transform`, `Length`).

### Rendering Pipeline

Stages transform components through the ECS:

1. **Parsing** → Initial ECS tree (`TreeComponent`, `StyleComponent`, `PathComponent`, etc.)
2. **System Execution** (sequential, dependency-ordered):
   - `StyleSystem`: `StyleComponent` + CSS rules + hierarchy → `ComputedStyleComponent`
   - `LayoutSystem`: Computes bounding boxes (`ComputedSizedElementComponent`), world transforms (`ComputedAbsoluteTransformComponent`), viewport/viewBox handling
   - `ShapeSystem`: `PathComponent`/`RectComponent` + computed styles → `ComputedPathComponent` (with `Path`). Handles SVG2 CSS-defined geometry.
   - `TextSystem`: `TextComponent` → `ComputedTextComponent` (laid-out text)
   - `ShadowTreeSystem`: Instantiates shadow trees for `<use>`, `<pattern>`, `<mask>`, `<marker>` → `ShadowTreeComponent`, `ComputedShadowTreeComponent` (main + offscreen branches)
   - `FilterSystem`: `FilterComponent` → `ComputedFilterComponent`
   - `PaintSystem`: Gradients/patterns → `ComputedGradientComponent`, `ComputedPatternComponent`
3. **Rendering Instantiation** (`RenderingContext`): Traverses computed tree, creates `RenderingInstanceComponent` per visible element with resolved references (paint, clip, mask, marker, filter), offscreen subtrees, layer isolation (opacity < 1, filters, masks), and `drawOrder`.
4. **Backend** (TinySkia or Geode): `RendererDriver` iterates `RenderingInstanceComponent`s in draw order, emitting commands to a `RendererInterface` implementation — sets canvas state, handles layers, draws shapes, configures paint (including offscreen subtree rendering for patterns/markers).

## GPU Rendering and Readback Boundaries

- **Ordinary GPU rendering, retained tiles, composition, and presentation stay GPU resident.** Do not add or broaden CPU snapshot/readback/re-upload fallbacks to solve threading, browser compatibility, allocation failure, or visual correctness. An existing fallback is architectural debt, not permission to extend it. A failed GPU capture must preserve a usable frame or enter the bounded failure/recovery path.
- **Browser composition shares the desktop path.** The application thread owns the browser GPU device and canvas; raster workers dispatch commands and resource identities. Retained tile pixels stay on that device and draw directly into the acquired backbuffer. Do not transport per-tile pixels, ImageBitmaps or browser texture objects across workers, or add an intermediate full-frame copy for presentation.
- **The app pthread must service GPU dispatch while blocked.** Emscripten's main-runtime-thread wait processing does not cover `PROXY_TO_PTHREAD`. Keep the editor's owner-only futex adapter, nonblocking dispatch callbacks, and the prohibition on GPU Promise waits under document access together when changing ownership. Proxy callbacks enqueue borrowed requests and may immediately execute a single request only when no backlog exists. Stop starting inline callbacks after 32 calls or 2 ms of callback CPU; only a later owner pulse renews that budget, bounding the runtime's otherwise unbounded drain. A running callback is not preempted. Deferred work executes in detached batches. Defer asynchronous batches during acquired-canvas drawing/retirement, retain dependency progress through the futex adapter, and fail closed after owner shutdown. Coalesce proxied vsync until the actual frame finishes and invalidate delayed callbacks before destroying editor state.
- **Worker completion wakes presentation directly.** A browser raster-state wake requests a coalesced event frame; setting a flag and waiting for worker rAF can delay an already-completed result. Keep ordinary UI/animation wakes rAF-paced, defer event frames across an active frame, invalidate delayed generations before shutdown, and do not count event frames as rAF ticks. The normal browser smoke gate includes a deliberately delayed rAF callback and requires the completed result to be presented by a frame outside every delayed callback; it asserts that the first presentation admitted after the poll carries the matching capture, using a window-owned admission sequence and producer lifetime. Retain successful older in-flight completions as visible backlog; already accepted GPU work cannot be canceled, and its completion is distinct from a post-poll admission miss. GPU completion is not physical scanout. A frame denied a presentation slot uses a bounded, coalesced progress poll that does not draw or confirm waits; it retains the original submission deadline and posts an event frame on readiness or expiry.
- **Nominal completed-result performance.** The fixed Chromium carousel workload has a separately named provisional 1000 ms completion-to-presentation bound above the documented 400-560 ms healthy range. It is a performance-lane gate (`completedResultHandoff` in `browser-responsiveness.perf.ts`), not a smoke assertion: the presenting frame's GPU work can retire behind other GPU work on a shared runner. The smoke carousel cases assert only ordering (presenting frame, document generation and frame version) and report the handoff. Preserve raw backlog and timing evidence rather than subtracting it to pass the gate. The delayed-presentation control holds owner event tasks only after its render has finished, while GPU progress pulses continue, and asserts that presentation follows their release. The 400-560 ms healthy range was measured on the smoke carousel workload; the performance lane clicks the same tiles after its pipeline compiles settle, on its own browser configuration. Bind results to the actual backend, browser, viewport, DPR, package hashes and fixture, and qualify both a healthy run and an injected-delay run (`DONNER_CAROUSEL_CANVAS_GPU_DELAY`) before relying on the gate.
- **Separate capability from transport.** GPU composition support, device/thread ownership, worker-to-UI transport, and explicit CPU capture are independent contracts. Use `supportsTextureSnapshotCompositing()` for compositor payload decisions. `requiresTextureSnapshotPresentation()` describes presentation handoff policy and must never select compositor or tile-cache payloads. A worker-local GPU object table does not imply that composition inside that worker needs CPU pixels.
- **CPU reads need an explicit consumer.** Bounded export, screenshot, pixel-query, diagnostic, and CPU-output test requests may read pixels. Keep them out of ordinary frame updates and document locks; name the reason and record actual count, bytes, and time. Software-renderer bitmaps and CPU-authored assets remain valid. A new routine readback requires an explicit architecture decision from the user; do not infer one from legacy code or comments.
- **Audit the entire pixel path when changing RHI, renderer, compositor, or worker ownership.** Review producer, retained payload, transport, consumer, and retirement together, including copies, pixel format/premultiplication, submission ordering, cancellation, resource bounds, and device failure. Replace guidance that conflicts with the GPU contract in the same change; do not preserve a compatibility workaround as the intended architecture.
- **Pixels and dependency closure are separate from data-path qualification.** Exercise the shipped Wasm branch and the mixed case where GPU composition works but direct worker handoff does not. Assert no GPU-to-CPU snapshot or CPU bitmap upload during ordinary composition, and no CPU fallback when GPU capture fails. Measure actual readbacks separately at composition, handoff, and explicit capture; zero at one stage does not qualify another. Keep explicit screenshots/readbacks outside timed interaction workloads.
- **Enforcement and limits:** `//build_defs:check_banned_patterns_tests` and `tools/lint.sh` reject the presentation-policy coupling in production compositor code. `//donner/svg/compositor:compositor_tests` covers mixed GPU-composition/CPU-handoff capability and failed GPU capture. These guards do not prove end-to-end browser transport is GPU resident. Bind browser performance/resource evidence to the exact package, backend, browser, viewport, DPR, and input sequence; an opt-in diagnostic or a successful canary is not ordinary CI coverage. Do not claim unexplained browser memory growth is fixed without measuring its owner.

## Editor: DOM-Level Editing Only

- **All editor operations mutate the DOM (or above), never the source text directly.** Edits go DOM-first; the structured-editing infrastructure reflects the change back into the source (`SVGDocument::insertElement` / `removeElement` / attribute setters return `ApplySourceEditResult` source deltas the reflection layer applies). The source is a _projection_ of the DOM, not what edits operate on.
- **Source-string surgery is banned for structural edits** (reorder/z-order, rename, insert/delete/move element, group/ungroup, attribute change). Reorder = `removeElement` + `insertElement` on the DOM, not a text-span move. Rename = a DOM attribute change with reference updates on the DOM, not find/replace over source.
- **Even text typing is DOM-aware:** the source/text-editor pane is where the user authors raw characters, but typing should **incrementally reparse and update the live DOM tree in place** (preserving entity identity where possible), not full-replace-and-reparse the document. It never licenses a destructive source-replace, nor structural ops skipping the DOM.
- Actions issued _from_ the text view (e.g. drag-handle reorder) are still DOM operations whose result is reflected back into the text — the text view is just another surface for DOM edits.
- See the project `CLAUDE.md` § "DOM-Level Editing Only" for the full rule.

## Source Text: Markup Comes From the Parser

- **Production code never scans raw XML/SVG text for markup boundaries.** There is one strict XML parser (`donner::xml::XMLParser`) and one error-recovery tokenizer (`donner::xml::Tokenize`); every other consumer derives boundaries from the parse or token stream it already has: `XMLNode` location accessors (`getNodeLocation()`, `getOpeningTagLocation()`, `getClosingTagLocation()`), attribute source locations, `XMLParser::GetAttributeLocation`, or `xml::Tokenize` for tolerant cursor, highlight and source-bounds work. Banned: `find`/`rfind`/`starts_with` on tag punctuation (`<`, `>`, `</`, `<svg`, `<!--`, `<![CDATA[`, `<?`), `find('>')` without quote awareness, manual element-depth counting, manual quote skipping or attribute parsing, and manual `href`/`url(#` scanning. The only exceptions are `xml-parser` and `xml-tokenizer` (the parser and tokenizer themselves), `xml-writer` (delimiter validation in the XML writer before emitting CDATA or processing instructions), `dirty-range-fallback` (fallback scans inside the XML document implementation, which must fail closed), `syntax-highlight` (display-only per-line punctuation emission), `css-tokenizer` (the CSS tokenizer), and `test-literal` (test-only literal searches); outside the parser, tokenizer, CSS tokenizer and test files, which are exempt by path, an exception carries `// NOLINT(banned_patterns: xml-scan <exception>)` with one of those seven names. Existing sites in the per-file allowlist in `build_defs/check_banned_patterns.py` are grandfathered until they are touched; any new or modified site needs the named marker or a parser-derived replacement. `tools/lint.sh` enforces the search-call shape and the allowlist caps, which must match each file's current count.

## Pull Request Workflow

**NEVER merge a PR without explicit operator approval.** Agents open, update, monitor, and review PRs — but `gh pr merge` (any flavor) is operator-gated: the operator must approve merging that specific PR in the current conversation. Green CI, passing reviews, or "obviously safe" changes do not substitute for approval.

### Coordinated delivery

When parallel delivery is requested, the controller divides the project into independent,
outcome-oriented units that can become coherent pull requests, and assigns explicit file, branch,
and integration ownership. Specialist profiles describe expertise; they do not grant exclusive
editing rights. Overlapping files have one writer, shared Git operations have one owner, and an
occupied checkout is preserved unless its owner releases it. A user-designated existing checkout
may be used as a staging lane only after verifying its path, base, branch, dirty state, and owner;
that designation does not authorize cleanup.

Pipeline reviewable units through independent review and CI repair as soon as each qualifies. When
reviewable work remains unpublished, prioritize publishing or repairing it before starting another
unit. Each unit remains independently understandable and testable; coordination must not weaken
quality gates or cause every worker to repair the same unrelated failure.

Keep the native CI graph in one Bazel build/test invocation. Use target-level transitions
for platform, backend, and hardware variants. An invocation can compose multiple `--config`
flags. Add new variants to the same invocation and its affected selection.

When creating a pull request:

1. **Update against the actual PR base** before pushing. Independent PRs normally target
   `origin/main`; genuine dependent PRs use the supported stacked-PR workflow and retain their
   reviewed parent base. Rebase only a branch you own, and never run Git commands in another
   worker's checkout.
2. **Run `bazel test //...`** before opening the PR by default. This is the single source of truth for full local validation — it covers:
   - Unit tests across the default config AND the `tiny` / `text_full` / `geode` variant lanes (auto-emitted as `*_tiny` / `*_text_full` / `*_geode` wrappers by `donner_cc_test(variants=…)`).
     On Intel Arc Xe hosts the Geode lane needs `--test_env=VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json --test_env=XDG_RUNTIME_DIR=/tmp` to fall back to llvmpipe.
     Also run, separately:
   - **Geode editor integration:** for renderer changes, also run `bazel test --config=geode`
     with `//donner/editor/tests:editor_window_tests_geode`, `//donner/editor/tests:layer_thumbnail_golden_tests_geode`,
     `//donner/editor/tests:render_worker_tests_geode`, `//donner/editor/tests:rnr_replay_tests_geode`, and
     `//donner/editor/tests:gl_rnr_replay_tests_geode`. This matches the separate CI editor lane;
     run it explicitly in addition to the Geode variants covered by the default `//...` gate.
   - **`tools/lint.sh`** (~3 s) - the banned-patterns gate over `donner/`, `examples/` and `tools/` C++ (`.cc`, `.h`, `.cpp`, `.hpp`, `.mm`): `long long`, `std::aligned_storage`, user-defined literal operators, hidden Unicode whitespace/punctuation, and hand-rolled XML markup searches. This is one repo-wide scan, not a bazel test; it replaced 476 per-target `*_lint` py_tests that cost 31% of the suite's CPU to do the same work.
   - **Workflow changes:** run `bazel test //tools:ci_concurrency_policy_tests
     //tools:macos_cache_key_parity_tests //tools:security_workflow_policy_tests
     //tools:supply_chain_policy_tests` before publication. Syntax lint alone does not check the
     reviewed secret consumers, token scopes, environment bindings, runner setup or concurrency
     policy. Update exact inventories with their owning changes and preserve negative controls.
   - **`tools/ci/lint_lane.sh`** - the whole Lint workflow lane: `tools/lint.sh` plus the brace-lint regression, design-doc provenance, private-detail and no-Rust-dependency checks, in CI order. Run it when the change touches anything those checks scan.
   - `python3 tools/cmake/gen_cmakelists.py --check` (CMake generator + output validator; runs outside bazel because it uses `bazel query`).
   - **`tools/format/clang_format.sh -i` on every modified C/C++ file** before committing. It runs the pinned clang-format 21.1.6 that the Lint lane checks the whole tree with; `bazel test //...` also checks the plain `srcs`/`hdrs` of every `donner_cc_library`/`donner_cc_test`/`donner_cc_binary` (a `{target}_format` validation). Xcode 27.1's `xcrun clang-format` matched it byte for byte when it was pinned. Other clang-format versions can differ (for example on `Foo::* member` and `struct stat s{}`).
3. **For fuzzer-sensitive changes**, run `bazel test --config=asan-fuzzer <fuzzer target>`. macOS needs this config because Apple Clang lacks `libclang_rt.fuzzer_osx.a`; `--config=asan-fuzzer` activates the LLVM toolchain which provides it.
4. **Do not publish draft diffs** — agents must not open draft pull requests. Keep unfinished
   work local; once the change is coherent and reviewable, open a normal PR.
5. **Requested early-delivery mode:** a coherent unit may be pushed and opened as a normal PR
   after its affected tests, applicable formatting and generator checks, an independent
   non-implementing review of the exact diff, and a full security/privacy review bound to the exact
   candidate pass. Mark an irrelevant review surface not applicable only with a reviewable
   rationale. Schedule full qualification immediately and drive the PR green; do not skip it. New
   source changes invalidate affected evidence. Before declaring merge readiness, require a green
   `bazel test //...`, the existing Geode editor integration matrix where applicable, every required
   and advisory CI check, no unaddressed actionable review comments or unresolved review threads,
   and no merge conflict. Outside requested early-delivery mode, the full pre-push gate remains the
   default.
6. **Monitor CI and code review by default for every created PR** — use supported event waits when
   available; otherwise use bounded polling only while the owning task is active. Confirm all wake
   data against GitHub. Do not use a persistent loop, background shell sleep, or fixed polling
   interval.
7. **No agent branding in PR titles** — do not prefix pull request titles with agent names or other tool branding. Use a plain project-style title that describes the change.
8. **Omit `## Summary` in PR descriptions** — the first paragraph or bullet list is implicitly the
   summary, so start with the summary content directly instead of adding a redundant heading.
9. **Complete review of the current PR head before declaring merge readiness.** Wait for every
   triggered automated code and security review to finish on the exact current head. Inspect all PR
   comments, submitted reviews, inline threads, check annotations, and linked external or advisory
   reports, even when CI is green. Address every actionable finding and answer and resolve its
   thread where applicable; findings outside inline threads also require disposition. Re-read the
   feedback immediately before merging and confirm the head, required and advisory checks, and
   conflict state are still current. A changed head or new feedback requires renewed review.
   Never call a PR ready or mergeable based on CI alone. A `jwmcglynn` review and explicit operator
   merge approval remain required; automated approval does not grant merge authority.
10. **Transient CI failures** (apt/bazel fetch/chromium rate-limits) are retried automatically. Test, compile, linker, and pixel-diff failures are never transient — investigate the root cause, don't re-run blindly.
11. **Fix CI diagnosability gaps** — if a CI failure cannot be diagnosed because logs, test output,
    screenshots, undeclared outputs, pixel diffs, artifacts, or job summaries are missing or
    inaccessible, treat that as a CI bug and fix the workflow/test harness to expose the missing
    evidence. Do not leave failures opaque or rely on blind reruns when better GitHub Actions
    artifacts or logs would make the next failure actionable.

See `docs/design_docs/0016-ci_escape_prevention.md` for the full rationale behind these checks and the taxonomy of CI escapes they prevent.

## Filing Issues

- **Set the issue type on every issue you file: `Bug`, `Feature` or `Task`.** Labels do not replace
  the type. `gh issue create` does not set it, so set it right after creating the issue and read it
  back:

  ```sh
  gh api -X PATCH repos/jwmcglynn/donner-svg/issues/<number> -f type=Bug -q '.type.name'
  ```

  Use `Bug` for a defect in shipped behavior, including a flaky or crashing test; `Feature` for new
  user-visible capability; `Task` for everything else (cleanup, tooling, CI, documentation,
  follow-up work).
- Add the labels that apply (`correctness`, `crash`, `perf`, `editor`, `text`, `css`, `resvg`,
  `tech debt`, ...) in addition to the type. There is no `bug` label; the type carries that.
- Check that the issue body is not empty after creating it, and follow the AI comment convention in
  `CLAUDE.md`: the description carries no agent marker.

## General Practices

- Prefer existing Donner utilities (`Transform2d`, `RcString`, `StringUtils`) before adding dependencies.
- **Pin third-party dependencies to release tags or versions, never to a bare commit.** Renovate
  follows releases, and for a dependency it tracks, a bare commit pin makes it propose every
  upstream commit instead; `third_party/` fetches, which Renovate ignores, are bumped by hand under
  the same rule. When a fetch also needs a content pin, for example to answer a finding about a
  mutable tag, fetch the release's published asset, or its tag source archive if it publishes none,
  with its `sha256`; do not replace the tag with a commit. **Exception for GitHub Actions (`uses:`
  in `.github/`):** pin each external action to its immutable 40-character release commit SHA with
  an inline SemVer comment (`uses: owner/action@<40-char-sha> # vX.Y.Z`), paired with
  `"helpers:pinGitHubActionDigestsToSemver"` in `renovate.json` so Renovate tracks SemVer releases
  rather than arbitrary commits. Older commit pins predate this rule and are not a pattern to copy.
  If an upstream has no usable release, ask the operator instead of pinning a commit.
- **No private-infra references.** Donner is public: never cite the operator's private repos, their design-doc numbers, or personal notes in code, comments, commits, or PRs. State the motivation in self-contained terms instead. See `CLAUDE.md` §"No Private-Infra References".
- **No design-doc or planning references in code comments, including Donner's own.** Never cite `docs/design_docs/` numbers, milestones ("Milestone 3", "M2", "M4.2"), waves, tiers, phases, packets, bullets, or slices in a comment; write the invariant, constraint, or measured fact inline so the comment stands alone. Design docs may reference code; code never references design docs. Remove violations you touch, even preexisting ones. See `CLAUDE.md` §"No Design-Doc or Milestone References in Code Comments".
- Docs: follow `docs/AGENTS.md`, use templates under `docs/design_docs/`. Run `tools/doxygen.sh` to regenerate.
- **All code changes should include tests.** Use gMock/gTest. Add fuzzers for parser paths when practical.
- Fix root causes, not symptoms; include necessary error handling without asking. Mainline must stay green — investigate failures rather than dismissing them as pre-existing.
- **Flaky tests are fixed at the root cause, as a high priority.** A test that fails twice on unrelated changes gets a root-cause investigation, not a third rerun. Never mask a flake with a longer timeout, a retry, or a weakened assertion: find the wrong observable (a wait on state that does not prove what the assertion measures) or the product race, and fix that.
- **No dead code, refactor in-place.** Modify existing types/functions/modules step by step — do NOT build a parallel new implementation alongside the old one with the intent to "switch over later." Orphaned `.cc`/`.h` whose only consumers are their own tests are dead code and must be deleted in the same commit that severs their last live caller. See `CLAUDE.md` §"No Dead Code, Refactor In-Place" for the policy that drives this. Transitional exception: while a feature is being implemented in reviewed stages under a tracking issue, a stage may land before its first production consumer exists; the tracking issue names that consumer.
- **Prefer replacement over parallel paths.** When adding or switching behavior, such as moving a comparison path to pixelmatch, aggressively remove the old implementation, output fields, docs, and tests instead of keeping multiple code paths unless compatibility or rollback is explicitly required.
- **Pixel-diff tests use `donner/editor/tests:bitmap_golden_compare` (`CompareBitmapToBitmap` / `CompareBitmapToGolden`) + pixelmatch.** No private `composeOver` helpers; no percentage-divergence thresholds — either identity or inspectable `actual_*`/`expected_*`/`diff_*.png` under `$TEST_UNDECLARED_OUTPUTS_DIR`. See `CLAUDE.md` §"Pixel-Diff Tests".
- **Text indexing units follow their consumer.** SVG positioning lists use Unicode codepoints;
  DOM text methods use UTF-16 code units. Test supplementary characters and transparent nested
  spans when changing text indices, rather than treating existing counters as a specification.
- **New renderer regressions use independently authored, self-contained cases.** Keep vendored
  resvg SVG/PNG fixtures in the resvg suite; do not load them in renderer regression tests.
- **New bitmap comparisons call the canonical `bitmap_golden_compare` API directly.** Existing
  local comparison wrappers are not authorization to bypass `CompareBitmapToBitmap` or
  `CompareBitmapToGolden`; use `PixelmatchIdentityParams` for exact live-bitmap comparisons.
- **Never implement, duplicate, or emulate pixel-comparison logic.** Pixel acceptance decisions must
  go through the project's pixelmatch helper. If pixelmatch cannot express a required comparison,
  stop and obtain operator approval instead of adding channel loops, private comparators, or a
  parallel tolerance API.
- **Render SVGs with Donner, even from the terminal.** For local SVG previews or PNG
  generation, use `bazel run //donner/svg/tool:donner-cli -- <input.svg> --output <out.png>` or
  Donner renderer test utilities. Do not use external SVG renderers such as `rsvg-convert`,
  ImageMagick, browser screenshots, or resvg unless the task explicitly compares Donner against
  another engine.
- **Regression tests must fail against the broken code before the fix lands.** Run the targeted test before applying the fix, retain the failure evidence, and verify that the fixed code passes. The test and fix may be committed together. See `CLAUDE.md` §"Debugging Discipline" and §"Bug-Fix Commit Discipline".
- **Editor visual bugs use the visual debugging playbook.** Start with a live `.rnr`/screenshot
  repro, then work down the editor stack using
  [`docs/editor_visual_debugging.md`](docs/editor_visual_debugging.md). Generate reproducible
  screenshots with `bazel run --config=geode //donner/editor/tests:editor_rnr_gl_replay -- ...`;
  use `--crop document-canvas` for canvas bugs and `--crop full` for ImGui chrome, sidebars, and
  layer thumbnails.
- **Editor QA bugs follow the MCP-first red→green workflow.** Before fixing an editor QA
  issue, first make the editor-control MCP capable of reproducing the user-visible behavior. If the
  MCP lacks the needed gesture, viewport, capture, or assertion surface, add the smallest MCP
  feature first and prove it can drive the repro. Then add an isolated unit/integration regression
  test that fails at HEAD, fix the underlying editor issue so that test turns green, and finally
  rerun the MCP repro to verify the actual editor-facing behavior is fixed. Do not stop at a unit
  test when the user-reported failure is visual or interaction-driven; the MCP verification is the
  end-to-end guard that the test models the real bug.
- **Editor path overlays must match the presented shapes below them in the same frame.** During
  pan, zoom, drag, or worker stalls, never show a newer overlay transform over stale document
  pixels; either keep both on the presented transform or move both together.
- **Do not fix editor presentation bugs by clearing broad render caches.** Avoid
  `resetComposited()`, `resetForLoadedDocument()`, full compositor resets, whole presentation-cache
  clears, or forced full reparses for incremental editor mutations such as delete, pathfinder,
  drag, transform, attribute, or source-writeback changes. Those create one-frame checkerboard
  flashes and hide the real invalidation bug. Use targeted entity/tile/region invalidation,
  structural remap, dirty flags, or an explicit render handoff instead. A broad clear is allowed
  only for true document/file replacement or renderer teardown, and the reason must be covered by a
  regression test or design note.

## Building

Bazel is primary. CMake is experimental.

```sh
# Bazel
bazel build //donner/...          # build all
bazel test //donner/base/...      # scope tests to specific dirs (renderer is slow)

# CMake
python3 tools/cmake/gen_cmakelists.py && cmake -S . -B build && cmake --build build -j$(nproc)
```

## Transform Naming Convention

Use **destFromSource** naming for every `Transform2d` — locals, fields, parameters, struct members, return values, everything. The destFromSource name _is_ the documentation; a value whose direction lives only in a comment will eventually be composed wrong.

- ✅ `entityFromWorldTransform`, `deviceFromPattern`, `canvasFromDocumentWorldTransform_`, `bitmapEntityFromEntity`, `worldFromPreviousWorld`.
- ❌ `delta`, `xform`, `transform`, `mat`, `t`, `temp` — and `deviceToLocal` / `worldToEntity` (wrong direction word).

Composition reads left-to-right: `Transform2d::operator*` is left-first (`A * B` means "apply A, then B"), so `B_from_A * C_from_B` produces `C_from_A` — the dest of the left factor must equal the source of the right factor (e.g. `worldFromEntityTransform * surfaceFromCanvasTransform_` in `RendererDriver`). If your composition doesn't spell out a valid `dest_from_source` chain when you read the names, the math is wrong.

Inverses get the swapped name: `bitmapEntityFromWorld.inverse()` is `worldFromBitmapEntity`. Don't keep the original name on a local that holds the inverse.

## Feature Flags & Build Configurations

Features are controlled by Bazel flags under `--//donner/svg/renderer:`. Use `--config=` shortcuts for common combos.

### Renderer Backend

Flag: `--//donner/svg/renderer:renderer_backend` (default: `tiny_skia`)

| Config           | Backend                       | Notes                                                                        |
| ---------------- | ----------------------------- | ---------------------------------------------------------------------------- |
| (default)        | TinySkia (`RendererTinySkia`) | Lightweight software rasterizer, no external deps                            |
| `--config=geode` | Geode (`RendererGeode`)       | Native Metal/Vulkan and browser GPU runtime with Slug; default in the editor |

### Text Rendering

Text is **on by default** (basic tier). Two tiers controlled by flags `--//donner/svg/renderer:text` and `--//donner/svg/renderer:text_full`:

| Config               | Layout Engine                                   | Description                                  |
| -------------------- | ----------------------------------------------- | -------------------------------------------- |
| (default)            | stb_truetype (`TextBackendSimple`)              | Basic kern-table kerning, glyph outlines     |
| `--config=text-full` | FreeType + HarfBuzz (`TextBackendFull`) + WOFF2 | Full OpenType shaping (GSUB/GPOS), web fonts |

`text-full` implicitly enables `text`. Disable text entirely with `--config=no-text`. When making text changes, test all applicable tiers.

### Filters

Flag: `--//donner/svg/renderer:filters` (default: `true` — **enabled**)

SVG `<filter>` support (filter graph executor + filter primitives). Disable with `--config=no-filters`. Supported in both the TinySkia and Geode backends (Geode via `GeodeFilterEngine`).

### Examples

```sh
bazel test --config=text-full //donner/svg/renderer/tests:resvg_test_suite
# Update goldens:
UPDATE_GOLDEN_IMAGES_DIR=$(bazel info workspace) bazel run //donner/svg/renderer/tests:renderer_tests
```

## Test Diagnosability (gmock + ToTT)

- **Prioritize gmock (`EXPECT_THAT` + matchers) over `EXPECT_TRUE(a == b)`-style asserts.** A failure must localize the bug without a rerun — match the whole value and print expected-vs-actual, not a bare boolean (the "Testing on the Toilet" standard). Promote repeated assertion shapes into a named matcher with a descriptive failure message (e.g. the `Rgba`/`Alpha` pixel matchers in `RendererGeode_tests.cc`). See CLAUDE.md §"Test Diagnosability".
- **All new or edited tests must follow the ToTT checklist.** Use `EXPECT_THAT` and matchers for arrays, buffers, records, structs, pixels, geometry, optionals, variants, and related fields; scalar `EXPECT_EQ` is fine only when it already prints the full contract. Avoid bare `EXPECT_TRUE`/`EXPECT_FALSE`/`ASSERT_TRUE` conditions unless the condition itself is the named contract, and add `PrintTo`/`operator<<` or a named helper when the default failure output is opaque.
- **Keep each local developer test case's expected runtime under 10s.** Agent-authored or agent-edited gtest cases whose passing run exceeds 10s on a local dev box are bugs to fix by splitting the case, sampling expensive replays, replacing sleeps with deterministic hooks, or refactoring the code under test. Put genuinely long coverage/perf scenarios behind explicit `manual` or `perf` targets with justification; do not make >10s cases part of the normal local/PR gate.
- **Hang guards are exempt from the 10s cap.** Generous stall/hang guards (`kHangGuard` and `HangGuard` in `donner/base/tests/StallGuard.h`, the per-case watchdog in `//donner/base:gtest_timeout_main`) only turn a deadlock into a named failure; they never bind on a passing run and are never a timing budget (one deliberate exception: the watchdog also stops a run still going 5 s before its Bazel `TEST_TIMEOUT`, counted from `main()`, because Bazel would kill it unnamed moments later; such a target needs a larger `size` or `timeout`), and a case that needs a guard's headroom to pass still violates the cap. Do not shorten them to fit the cap, and do not lengthen one to hide a slow or flaky case. Correctness tests assert ordering; latency budgets belong in `perf` targets. See the CLAUDE.md "Test Diagnosability" section.

## Full Metal Validation Before Merge

- Hosted macOS CI, including every `main` run, runs no Metal shader validation: the hosted image's virtual GPU cannot (`docs/metal_validation.md`). Every PR that reaches the Metal suites (a full `//...` CI selection, an affected test of the native Metal job's suites, or a change to one of that job's own scripts or to a dependency input bazel-diff cannot attribute; the `determine-targets` job's `metal_affected` output says which, as `docs/metal_validation.md` explains) needs full Metal validation on capable hardware at the exact current head before merge. A PR that reaches none of them cannot change what they test and needs none. The trusted Linux job's mixed-platform step supplies full validation when its exact-head receipt reports the Metal profile, preflight, compiler and native suites. Every other such PR, including a labeled trusted PR, needs a receipt from `tools/verify_metal_validation.py`, run from a clean committed checkout with the required execution configuration.
- Missing capability, missing or stale evidence, skipped cases, or any failed gate blocks merging. A new PR head invalidates the previous local receipt. A CI lane counts as equivalent only when it runs the strict capability gate and complete full-validation Metal suite for that candidate.
- Keep receipts and raw build evidence local. Never infer shader-validation coverage from hosted green checks, disable shader validation on capable hardware, weaken pixel assertions, or accept a disabled validation profile on any new runtime without causal evidence and review.

- Python verifier/parser changes must pass the changed-code guards in `tools/lint.sh`, their security regression tests, and a security scan before pushing; the verifier itself is part of the CI surface. See `docs/metal_validation.md`.

## Pixel Diff & Threshold Philosophy

- **Root-cause pixel diffs, always** — even in vendored libraries like tiny-skia-cpp. Don't bump thresholds or inflate max-diff pixels to mask failures; investigate _why_ pixels differ. Threshold changes are a last resort requiring explicit human approval.
- **Red herrings**: "glyph outline differences" for resvg failures, "only N pixels off" for any failure. Treat as red herrings without strong evidence — even 200 pixels off can hide real bugs.

### Resvg Test Threshold Conventions

- Pixel diffs <100: **omit the entry** — default `Params()` applies via `getTestsInCategory`.
- Non-default thresholds require human review.
- Prefer adjusting the float threshold first (for minor AA/shading diffs).
- Only add `Params::WithThreshold(threshold, N)` after root-cause investigation.
- Don't add `{"test.svg", Params()}` entries — omit entirely.
- `Params::Skip()` for tests that can't pass yet.
- Skipped resvg comparisons are emitted as `DISABLED_...` gtest names. To triage one without
  editing skip tables or adding custom env flags, run with a narrow `--gtest_filter` plus
  `--gtest_also_run_disabled_tests`.
- Only two factories render without comparing: `Params::UndefinedBehavior(reason)` for undefined
  or implementation-defined behavior and UB marker goldens, and `Params::DeprecatedInSVG2(reason)`
  for features SVG 2 removed or deprecated. Everything else that cannot pass is `Params::Skip()`
  with a reason (enforced by `//tools/resvg_parity:parity_report_tests`).

## Development Notes

- Format: `clang-format -i` (`git clang-format` for pending changes) for C++, `dprint` for TS/JSON/Markdown (line width 100, indent 2), `buildifier` for Bazel files. Don't format `third_party/` or `external/`. Doc-only changes skip formatting; CI skips their builds and tests only when no target reads the changed files.
- Generated docs: `tools/doxygen.sh` → `generated-doxygen/html/`. Coverage: `tools/coverage.sh`.
- Coverage CI (`coverage.yml`) runs nightly and on manual dispatch, on `main` only, and uploads the complete-tree report to Codecov as the project baseline. Pull requests get no coverage run and no Codecov patch status or comment; run `tools/coverage.sh` locally to measure a change. A failed Codecov upload is retried by re-running only the `upload-coverage` job.
- IDE false positives (`entt.hpp` not found, unknown `Registry`) are from missing Bazel context — verify with `bazel build`.
- **LLM quiet mode**: `LLM=1` suppresses verbose renderer test output (pixel dumps, terminal previews, SVG echoes). Set in `.bazelrc`. Re-enable with `DONNER_RENDERER_TEST_VERBOSE=1`. In-repo Claude/Codex settings set `LLM=1` by default.

## Working with Resvg Test Suite

The reusable native C++ GoogleTest/pixelmatch harness is documented in
[`tools/svg_suite/README.md`](tools/svg_suite/README.md). Its default bundle includes the pinned
resvg corpus and Donner extension cases. Follow its scoped `AGENTS.md` for autonomous triage: keep
measured outcomes and source hashes, distinguish incomplete execution from failure, and do not infer
causes or propose tolerances from pixel counts alone. The optional MCP helper presents evidence and
unverified hypotheses; it never authorizes changing references, thresholds or skips.

The resvg test suite (`//donner/svg/renderer/tests:resvg_test_suite`) provides comprehensive SVG validation.

`//donner/svg/renderer/tests:wpt_svg_reftests_default_text` (also `_max` and `_geode`) runs the script-free
web-platform-tests SVG reference tests. When a fix makes a listed test identical to its reference, the test fails until
you remove its entry from `KnownFailures()` or `GeodeKnownFailures()` in `wpt_svg_reftests.cc`.

### Test-Driven Development

Identify relevant resvg tests before implementing a feature, use them as acceptance criteria, and triage failures per [README_resvg_test_suite.md](donner/svg/renderer/tests/README_resvg_test_suite.md#triaging-test-failures).

### Triage Quick Reference

```sh
bazel run //donner/svg/renderer/tests:resvg_test_suite -c dbg -- '--gtest_filter=*TextLetterSpacing*'
bazel run //donner/svg/renderer/tests:resvg_test_suite -c dbg -- \
  '--gtest_filter=*TextLetterSpacing*filter_bbox*' --gtest_also_run_disabled_tests
# Examine failing SVG, then fix root cause or add skip (keyed by bare filename within the category):
{"filter-bbox.svg", Params::Skip("Bug: letter-spacing edge cases")},
```

**Skip comment conventions**: `Not impl: <feature>`, `Bug #NNNN: <description>` (or `Bug: <description>` before an issue exists), `Reference disagreement: <why Donner follows the specification>`, `Harness mismatch: <description>`, `API policy: <policy>`, `Larger threshold due to <reason>`.

### MCP Test Triage Server

The `resvg-test-triage` MCP server provides 8 tools for automated test analysis:

| Tool                              | Purpose                                                   |
| --------------------------------- | --------------------------------------------------------- |
| `analyze_test_failure`            | Analyze single failure with feature detection             |
| `batch_triage_tests`              | Process multiple failures, group by feature               |
| `detect_svg_features`             | Parse SVG to identify tested features                     |
| `suggest_skip_comment`            | Generate formatted skip comments                          |
| `suggest_implementation_approach` | Suggest files to modify + implementation hints            |
| `find_related_tests`              | Find tests failing for same feature (batch opportunities) |
| `generate_feature_report`         | Progress reports by category                              |
| `analyze_visual_diff`             | Categorize failure types from diff images                 |

Setup & docs: [tools/mcp-servers/resvg-test-triage/README.md](tools/mcp-servers/resvg-test-triage/README.md)
