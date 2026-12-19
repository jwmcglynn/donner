# Design: CSS Cascade Performance, Custom Properties, Layers, Live Editing and Parallelism

**Status:** Implemented
**Author:** Claude Fable 5.2
**Drafted by:** Claude Opus 5.5
**Requested by:** Jeff McGlynn
**Created:** 2026-11-23
**Tracking:** [#2660](https://github.com/jwmcglynn/donner/issues/2660)
**Implementation review:** [#2804](https://github.com/jwmcglynn/donner/pull/2804)

## Summary

Donner's SVG cascade indexes candidate rules, filters ancestor-dependent selectors, shares
immutable computed-style records, and selectively invalidates styles after source edits. It
supports bounded CSS custom properties and `var()` substitution, cascade layers and layered
imports, incremental stylesheet reparsing, CSS source highlighting and completion, and eligible
parallel style passes.

The living developer reference is \ref CssArchitecture "CSS". Source-to-style navigation is
documented in \ref EditorSourceFocus "Source Focus", edit transactions in
\ref StructuredSourceEditing "Structured Source Editing", and document ownership in
\ref Multithreading "Multithreading". The worker scheduler is documented by
[0073-task_scheduler](0073-task_scheduler.md).

The [original full design](https://github.com/jwmcglynn/donner/blob/cf0862913607db4dee8abb722f400cde5f94e0de/docs/design_docs/0072-css_cascade.md)
is preserved in immutable Git history with its rationale, benchmark plan, milestone estimates and
original anchors.

## Shipped Scope

- The full cascade visits indexed rule candidates once per element, rejects impossible ancestor
  matches, and shares identical computed records through the matched-properties cache.
- Custom properties cascade into immutable retained maps. Selected-fallback `var()` resolution is
  iterative, cycle-aware and bounded, and substituted values use the ordinary typed-property
  parser.
- Named, dotted, nested, anonymous and imported layers participate in document order, including
  importance reversal and presentation-attribute precedence.
- Source edits reparse a verified rule window when possible and selectively restyle the elements
  affected by the old and new rules. Unbounded changes fall back to a full parse or style pass.
- The source editor tokenizes CSS regions and completes selectors, properties, values and custom
  property names without replacing XML completion.
- Large eligible native passes run in parallel through the public renderer's default scheduler or
  a caller-supplied `RendererOptions::scheduler`, using prepared worker contexts and publishing
  results in document order. Preparation is serial when renderer options request it, threading is
  compiled out, a direct backend has no supplied scheduler, or admission refuses the work.

## Guarantees and Boundaries

- Indexed, filtered, cached and parallel execution remain value-equivalent to their reference
  paths. Differential tests compare computed styles, ordered diagnostics, logical work, resource
  refusals and record sharing.
- Variable expansion never returns partial output after invalid input or a resource refusal.
  Cascade work, imported CSS, layer structure, generated declarations and retained style storage
  all have explicit limits documented in \ref CssArchitecture "CSS".
- External imports use the application's resource loader and its existing fetch policy and
  aggregate budgets. The default and editor configurations do not grant network access.
- Core SVG document and element mutation semantics are unchanged. Public `SVGStyleQuery` APIs
  provide read-only matched-rule, source-mapping and bounded custom-property provenance for source
  tooling. Public `donner/css` declarations, selector rules, stylesheets and specificity expose
  the variable and layer metadata needed by embedders.
- Unsupported features include dynamic variable names, `env()`, typed `attr()`, custom-property
  animation, conditional import evaluation and `revert-layer`.

## Verification

The primary gates are `//donner/css:css_tests`, `//donner/css/parser:parser_tests`,
`//donner/svg/components/style:style_system_tests`,
`//donner/svg/components/style:style_cascade_feature_tests`,
`//donner/svg/components/style:style_parallel_tests`,
`//donner/svg/components/style:ci_tsan_style_parallel_tests`,
`//donner/svg/renderer/tests:style_index_differential_tests`,
`//donner/svg/renderer/tests:resvg_test_suite`,
`//donner/benchmarks:css_cascade_perf_tests_correctness`,
`//donner/benchmarks:css_cascade_perf_tests_wallclock`, and
`//donner/editor/wasm:wasm_geode_package_size_tests`. The CSS developer reference explains what
each target owns, how to reproduce the benchmark, and where new conformance cases belong.

## Acceptance Evidence

| Item | Immutable evidence and takeaway | Current gate |
| --- | --- | --- |
| A1 counters and baseline | The [measured baseline](https://github.com/jwmcglynn/donner/blob/cf0862913607db4dee8abb722f400cde5f94e0de/docs/design_docs/0072-css_cascade.md#measured-baseline) records 57,838 rule tests for the 622-element Splash and 408,608 for the 2,003-element synthetic document. The [benchmark implementation](https://github.com/jwmcglynn/donner/commit/244f2415da59615273ae37f3cc25b2ee3a4b540b) makes the method reproducible. | `//donner/benchmarks:css_cascade_perf_tests_correctness`, `//donner/benchmarks:css_cascade_perf_tests_wallclock`, and `//donner/benchmarks:css_cascade_perf_bench` |
| A2 one cascade | The [single-cascade implementation](https://github.com/jwmcglynn/donner/commit/45e7517c560230366114aee73f932890304be37e) reduces a forced Splash restyle to one pass over 622 styled entities. | The counter target, `//donner/svg/renderer/tests:renderer_driver_tests`, and `//donner/svg/renderer/tests:full_restyle_corpus_tests` |
| A3 indexed candidates | The [rule-index implementation](https://github.com/jwmcglynn/donner/commit/458485bad3dab7d3cdcf8982439e499bdf7f6770) reduces the measured Splash count from 57,838 to 1,384 and the synthetic count from 408,608 to 3,543. | The counter target, `//donner/svg/renderer/tests:style_index_differential_tests`, and `//donner/svg/components/style:style_cascade_differential_fuzzer` |
| A5 selective edits | The [style-edit evidence](https://github.com/jwmcglynn/donner/blob/cf0862913607db4dee8abb722f400cde5f94e0de/docs/design_docs/0072-css_cascade.md#style-edit-measurements) records the named Splash class edit at 176 cascaded entities instead of 622 and the solid inline fill at one. The [selective routing](https://github.com/jwmcglynn/donner/commit/5b9d399f4d4c5a1ec13cc5c40233d12abcfeb7a4) and [retained update](https://github.com/jwmcglynn/donner/commit/a2ce29535a8cf7f599388762ae9eaa206f42c84c) preserve full-rebuild fallback. | `//donner/benchmarks:css_cascade_perf_tests_correctness` and `//donner/svg/renderer/tests:style_index_differential_tests` |

The [bounded cascade feature completion](https://github.com/jwmcglynn/donner/commit/11a3510b34b123fb4fca74bb1e2ea6e5dd88034f)
and [default renderer scheduling](https://github.com/jwmcglynn/donner/commit/0add455ca6874cab1e28659f9900d758c1f4fcba)
complete the shipped scope enforced by the CSS, parallel, differential, resvg and Wasm package
gates above.

## Scheduler Stack Admission

Native Linux and Apple parallel style tasks require 64 KiB of live client-stack headroom above the
scheduler's separate 32 KiB reporting reserve after their stylesheets and local declarations pass
the shallow-input admission checks. This is an admission requirement, not a fixed stack
allocation. Other platforms and unsupported inputs stay serial. See the
[original stack-admission rationale](https://github.com/jwmcglynn/donner/blob/cf0862913607db4dee8abb722f400cde5f94e0de/docs/design_docs/0072-css_cascade.md#scheduler-stack-admission)
and [0073-task_scheduler](0073-task_scheduler.md).

## Remaining Work

Ordinary documents that do not use custom properties or layers retain accepted constant overhead.
Further optimization must preserve cascade and inheritance semantics, imports, cache identity,
mutation invalidation, resource accounting, shipped-size gates and the differential test corpus.
The scheduler's peer-benchmark and other-client work remains tracked by
[0073-task_scheduler](0073-task_scheduler.md); the CSS cascade client and the public renderer's
default scheduler wiring are shipped.
