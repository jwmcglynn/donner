# Design: SVG Public API Facade Boundary

**Status:** Implemented
**Author:** Not attributed
**Model:** Withheld
**Requested by:** Jeff McGlynn
**Created:** 2026-12-01

## Context

Donner presents a browser-shaped C++ DOM API (`SVGDocument`, `SVGElement`, and concrete
`SVG*Element` wrappers in `//donner/svg`) on top of an internal EnTT Entity-Component-System
(`Registry`, `Entity`, components, and `*System` classes in `//donner/svg/components/**`).

Without an explicit dependency and responsibility boundary, two regressions creep in:

1. Core runtime systems take upward build or header dependencies on `SVG*` facade types, coupling
   ECS pipelines to the 70+ DOM wrapper compilation units in `//donner/svg:svg_element_impl` and
   creating layering cycles or bloated link closures.
2. Internal subsystems and host bridges (such as `//donner/editor` or animation scheduling) route
   internal queries through new public methods on `SVGDocument` or `SVG*Element` instead of calling
   the owning system directly, expanding public API surface area for internal coordination.

## Decision

1. **`SVG*` APIs are strictly a one-way public DOM facade.** `SVGDocument`, `SVGElement`, and
   `SVG*Element` (`//donner/svg:svg_element_impl`, `//donner/svg:svg_core`, `//donner/svg`)
   translate public DOM operations and `DocumentReadAccess`/`DocumentWriteAccess` locking into ECS
   component reads/writes and `*System` calls.
2. **Core systems never depend on `SVG*` facade targets.** Core ECS components, systems, resource
   loaders, property parsers, core SVG parsers, text engines, and render-tree preparation
   (`//donner/svg/components/**`, `//donner/svg/resources/**`, `//donner/svg/properties/**`,
   `//donner/svg/parser:parser_core`, `//donner/svg/text/**`,
   `//donner/svg/renderer:rendering_context`, aggregated by
   `//donner/svg:svg_system_implementations`) operate on `Registry`, `Entity`, components, and
   narrow handle or value types (`SVGDocumentHandle`, `DocumentState`, `ElementType`,
   `//donner/svg/core`). They must never take a Bazel or `#include` dependency on `SVG*` facade
   targets (`//donner/svg:svg_element_impl`, `//donner/svg:svg_core`, `//donner/svg`).
3. **Subsystem operations and internal queries belong on the owning system, not on `SVGDocument`.**
   Implement subsystem queries and algorithms on the owning `*System` operating on `Registry&` (for
   example, `components::AnimationSystem::nextAnimationFrameTime(Registry&)`). Internal callers
   that already hold document access (such as `//donner/editor` bridges) invoke the system directly
   rather than adding internal-only methods to `SVGDocument` or `SVG*Element`. Add a public `SVG*`
   method only when an intentional public DOM capability is warranted, and keep it a thin wrapper
   delegating to the owning system.

```mermaid
flowchart TB
  facade["Public DOM facade<br/>SVGDocument, SVGElement, SVG*Element<br/>//donner/svg:svg_element_impl"]
  systems["Core systems and runtime pipelines<br/>StyleSystem, LayoutSystem, ShapeSystem, AnimationSystem,<br/>RenderingContext, ResourceManagerContext, TextEngine<br/>//donner/svg:svg_system_implementations"]
  storage["ECS storage and narrow handles<br/>Registry, Entity, Components, SVGDocumentHandle, ElementType"]

  facade -->|"delegates under document access guard"| systems
  facade --> storage
  systems --> storage
```

## Consequences

- Core systems remain acyclic, independently testable against a `Registry`, and free of the
  `//donner/svg:svg_element_impl` wrapper layer, keeping link closures minimal and text-tier
  compilation isolated.
- Public `SVGDocument` and `SVG*Element` headers stay small, stable, and free of internal
  scheduling or pipeline plumbing, while user guides and `examples/` remain free of ECS internals.
- Internal consumers such as `//donner/editor` depend on the specific system header/library they
  need (for example, `//donner/svg/components/animation:animation_system`) and invoke it under
  their existing document access guard.

## Enforcement and Verification

- `//donner/svg:svg_systems_facade_boundary_audit_test`,
  `//donner/svg:none_svg_systems_facade_boundary_audit_test`, and
  `//donner/svg:full_svg_systems_facade_boundary_audit_test` (`configured_dependency_audit_test`
  targets in `donner/svg/BUILD.bazel`, run in `bazel test //...`) fail if
  `//donner/svg:svg_system_implementations` transitively reaches `//donner/svg:svg`,
  `//donner/svg:svg_core`, or `//donner/svg:svg_element_impl` in any text tier.
- `//donner/svg:svg_element_impl` remains package-private in `donner/svg/BUILD.bazel`, preventing
  direct dependencies from `//donner/svg/components/**` or other subpackages.
- `//donner/svg:svg_core_audit_text_dependencies_test` enforces text-tier neutrality on
  `//donner/svg:svg_element_impl`.
