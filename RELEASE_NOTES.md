# Donner

## v0.8.1

_Date: <unreleased>_

v0.8.1 is v0.8.0 plus seven memory-safety fixes, a fix for a crash on embedded SVG images in the
editor, a fix for the lock that lets several threads share a document, limits on the work that a
small file can cause, and a fix for shapes that vanished after an edit. If you render SVG files
you do not trust, use the Donner SVG Editor, change documents through the API, or use
`ThreadingMode::ConcurrentDom`, update to it.

### Before you update: the Bazel module is now called `donner-svg`

If you use Donner from Bazel, change its name in your `MODULE.bazel`:

```py
bazel_dep(name = "donner-svg", version = "0.8.1", repo_name = "donner")
```

With `repo_name = "donner"`, all your `@donner//` labels and the `donner` module extension keep
working, so nothing else in your build files changes. If you have a `git_override`,
`archive_override` or `local_path_override` for Donner, set `module_name = "donner-svg"` there too.
If you use `--override_module` on the command line, write `--override_module=donner-svg=...`.
Scripts that read files below `bazel-bin/external/donner+/`, such as the license notices, find them
in `bazel-bin/external/donner-svg+/` now. Bazel 7 writes `~` instead of `+` in these names.

If you move to v0.8.1 and keep the old name, Bazel stops before it builds anything. With an override
it says that Donner's `MODULE.bazel` file "declares a different name (donner-svg)". Without one it
says that `donner@0.8.1` was "not found in registries". A build that stays on v0.8.0 is not
affected.

Your project needs Bazel 7 or 8. Bazel 9 does not work with v0.8.1. The license notice targets need
Bazel 8. With Bazel 7, use the `NOTICE` file from Donner's repository, which has the same text as
`notice_default`.

C++ code needs no change: include paths, namespaces and target names are the same. CMake builds are
not affected either.

### Fixed

- **Crash on stylesheets that use `:defined`.** Rendering an SVG whose stylesheet has a rule with
  the `:defined` pseudo-class could read out of bounds and crash. While computing styles, Donner
  also matches rules against the XML document node, which has no SVG element type, and `:defined`
  read that missing type. An ordinary render is enough to reach it, including when the file is
  embedded through `<image>` or the pseudo-class is nested, as in `:is(:defined)`. `:defined` now
  matches only elements that Donner knows as SVG elements.
- **Leftover memory in the pixels of broken PNG and JPEG images.** If a PNG used colors past the end
  of its palette, or a JPEG was missing some of its image data, Donner could fill those pixels from
  memory that was never set. Data that the program had used before could then show up in the
  picture. An ordinary render of an SVG that embeds such an image is enough to reach it. Donner now
  clears that memory first.
- **Out-of-bounds read when moving an element that contains text or whitespace.** Moving an element
  whose source has text or whitespace beside its child elements, such as an indented group, could
  read memory out of bounds, or lose track of where elements inside it are in the source text. The
  editor could crash or behave unpredictably. In the editor, reordering, dragging, grouping and
  ungrouping reached it. In the API, `insertElement`, `insertBefore`, `appendChild` and
  `replaceChild` did. Donner now keeps detached child nodes alive until the move is finished.
- **Crash when an `:empty` rule meets a copy of a removed element.** Donner keeps copies of a
  pattern's content, and of the content a `<use>` shows, until the next frame. If an `:empty` rule
  matched an element in a pattern, removing the shape and the pattern that fills it and then
  redrawing could crash. In the editor, deleting another shape, that shape and its pattern in one
  step could crash the next frame. Asking for a text's bounds before the next frame could also crash
  if the text contains a `<use>` and a matching element it shows was removed. An `:empty` rule no
  longer matches a copy of a removed element.
- **Crash when measuring a shape after a group that its `<use>` shows is removed.** If a shape
  contains a `<use>` of a group, and a group inside that one is removed, setting a transform on the
  shape and calling `worldBounds()` before the next frame could crash. With a CSS `transform` rule
  that matches the removed group, a new element's `transform()` value could be overwritten instead.
  Donner now measures the copy without the removed group's own `transform` attribute, and changes no
  other element.
- **Out-of-bounds read when editing through `SVGDocument::xmlDocument()`.** Calling
  `applySourceEdit` or `insertNode` on the XML document that this function returns could read out of
  bounds and crash, if the edit removed or replaced child elements. Donner now keeps the removed
  nodes until the edit is finished. The editor and `SVGDocument::applySourceEdit` do not edit in
  this way. As before, an `XMLNode` does not keep its node alive, so do not use one after its
  element was removed.
- **Out-of-bounds write in the editor's dash pattern field.** The Donner SVG Editor copies the dash
  pattern of the selected element into a field that holds up to 127 characters. It checked the
  length of the wrong pattern. If an element with a longer pattern had been selected, and "Dashed
  line" was then turned on for an element without dashes while the "Custom" pattern field was open,
  the copy could write past the end of the field. That includes turning the dashes of one element
  off and on again, and the longer pattern can also come from another file that was open before.
  Donner now checks the pattern that it copies.
- **Crash on an SVG embedded in another SVG.** The Donner SVG Editor closed when it opened a file
  that has another SVG embedded as an image, in a `data:image/svg+xml` URL, or when an edit added
  one, and unsaved work could be lost. Code that uses the library was affected only in
  `ThreadingMode::ConcurrentDom`. In that mode, an SVG image that was loaded before the document was
  shared could also be used by another thread without a lock, or stop a build with assertions.
  Donner now parses embedded SVG images while the document is locked, and lets every thread that may
  use the document use its SVG images.
- **Document lock that could let a reader and a writer in together, or never let a writer in.** In
  `ThreadingMode::ConcurrentDom`, `DocumentAccessLock` keeps one thread from reading a document
  while another changes it. A reader and a writer that arrived at the same moment could miss each
  other and both enter, and a writer could wait forever for a reader that had already left. The lock
  now orders these steps so that at least one side sees the other. In builds with assertions,
  turning a write lock into a read lock could also stop the program while another reader was backing
  off, although the lock was in a valid state. That assertion is gone.
- **Limits on strokes, dashes and nested clip paths.** A small file with curves at an extreme scale,
  or with clip paths that refer to each other many times, could take very long to draw and use very
  much memory. The CPU renderer now limits the size of an expanded stroke outline, for one stroke
  and for a whole frame, and the work of placing the dashes of a frame. Past a limit, it does not
  draw that stroke or anything after it in the frame, and `RendererResourceStats` reports
  `drawBudgetRejected`, as for the limits it already had. The clip path of one element may now nest
  64 references and use 4096 in total. An element whose clip path needs more is not drawn. Files
  within the limits draw as before.
- **Crash when a draw is refused inside a group.** The CPU renderer refuses a draw that would take
  too much work. If the refused draw was inside an element with a filter, a mask, a blend mode or an
  opacity below 1, Donner stopped the program. Opening or drawing a file was enough to reach this.
  Donner now leaves that element out, keeps what it drew before it, and reports the refusal in
  `RendererResourceStats`.
- **Arithmetic on extreme coordinates.** Rounding a very large rectangle in the CPU renderer could
  overflow an integer, and `Renderer::renderElement()` could compute an image size from bounds that
  are not finite. Such a rectangle is now rejected, and `renderElement()` returns an empty image.
- **Shapes that vanished after a setter call.** After a document was drawn, calling a typed geometry
  setter such as `SVGRectElement::setX` or `SVGPolygonElement::setPoints` made the shape disappear
  from the next drawing. This affected `rect`, `circle`, `ellipse`, `line`, `polygon` and
  `polyline`. The shape is now drawn with its new geometry.

Of the seven memory-safety problems, opening or drawing a file reaches only the first two. The next
four also need a change to the document, and the dash pattern problem needs the steps in the editor
described above. The crash on embedded SVG images is not one of the seven, but in the editor,
opening such a file is enough to reach it.

The lock problem is separate. It needs a document in `ThreadingMode::ConcurrentDom` that several
threads use at once, for example when one thread draws it while another changes it. The Donner SVG
Editor turns that mode on, and code that uses the library can. The default,
`ThreadingMode::SingleThreaded`, does not use the lock.

The limits, the crash on a refused draw, the arithmetic fixes and the setter fix are not
memory-safety fixes. Opening or drawing a file is enough to reach the work limits, that crash and
the rectangle rounding.

Every earlier release, back to v0.1.0, contains the `:defined` problem and the same image decoder
code. For `:defined`, only v0.8.0 was run, and it crashed in most runs but not all, because an
out-of-bounds read does not always crash. The other six, and the crash on embedded SVG images, were
confirmed on the v0.8.1 branch before their fixes, and v0.8.0 has the same code. The dash pattern
problem and the crash on embedded SVG images were confirmed in test builds on Linux, not with the
published application.

The lock problem was seen in tests that use the lock directly. A reader and a writer were in
together on x86-64 Linux, and a writer never got in on arm64 Linux when built for `armv8.3-a`.
Neither was seen on macOS, but macOS may still be affected. No security impact has been shown.
v0.8.0 has the same lock code, and earlier releases do not have the lock.

Fixes are made only for v0.8, so users of older versions should move to v0.8.1.

### Changed

- **The GitHub repository is now called `donner-svg`.** It moved from `jwmcglynn/donner` to
  `jwmcglynn/donner-svg`. Links to the old name on github.com redirect to the new one, and so do Git
  remotes. The documentation moved to <https://jwmcglynn.github.io/donner-svg/>. Its old address,
  `https://jwmcglynn.github.io/donner/`, no longer works and does not redirect, so please update
  your bookmarks and links. If your build downloads the source archive that GitHub makes for a tag,
  use the attached `donner-0.8.1.tar.gz` instead: the folder name inside GitHub's archive follows
  the repository name, so its checksum changes too.
- **The Bazel module is now called `donner-svg`**, as described at the top.

### Upgrading

There are no breaking API changes. New public names include `Path::kMaximumStrokeOutputPoints`, the
fields `strokeOutputPoints` and `dashMeasureSteps` of `RendererResourceStats`, and the matching
limits and counters of `RendererDrawBudget`. `MODULE.bazel` no longer sets
`compatibility_level = 0`, which is the default, so that changes nothing for you.

As before, Donner stops the program if it has to call your own SVG parse callback or resource loader
while the document is locked for writing. In `ThreadingMode::ConcurrentDom`, Donner holds that lock
while it prepares a document for drawing, which is also when it loads what the document refers to.
If your application sets either of them, load the images, fonts and other external files before you
turn that mode on, for example by drawing the document once. An edit that adds a new one later can
still stop the program.

### What's Included

- `donner-0.8.1.tar.gz`, the source archive for Bazel and CMake builds.
- `donner-svg_linux_x86_64` and `donner-svg_darwin_arm64`, the command-line tool.
- `donner-editor_darwin_arm64.zip`, the Donner SVG Editor for Apple silicon Macs. The application is
  Developer ID signed and notarized, like the current v0.8.0 download.

Each download has a `.sha256` checksum file.

Code that renders with v0.8.0 needs no change. As before, this parses an SVG, finds an element by
its `data-*` attribute, restyles it and renders it to a PNG:

<!-- example: examples/svg_quickstart.cc [quickstart] -->

```cpp
constexpr std::string_view kSvg = R"(
  <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
    <rect data-role="status" width="64" height="64" fill="gray" />
  </svg>)";

donner::ParseWarningSink warnings;
donner::ParseResult<donner::svg::SVGDocument> maybeDocument =
    donner::svg::parser::SVGParser::ParseSVG(kSvg, warnings);
if (maybeDocument.hasError()) {
  std::cerr << "Parse Error: " << maybeDocument.error() << "\n";
  return 1;
}

donner::svg::SVGDocument document = std::move(maybeDocument.result());

// Custom data-* attributes are kept by default, so attribute selectors match them.
std::optional<donner::svg::SVGElement> status = document.querySelector("[data-role=status]");
if (!status) {
  std::cerr << "No element has data-role=status\n";
  return 1;
}
status->setStyle("fill: green");

donner::svg::Renderer renderer;
renderer.draw(document);
if (!renderer.save("output.png")) {
  std::cerr << "Could not save output.png\n";
  return 1;
}
```

The complete program is `examples/svg_quickstart.cc`; run it with
`bazel run //examples:svg_quickstart`.

**Full Changelog:** [v0.8.0...v0.8.1](https://github.com/jwmcglynn/donner-svg/compare/v0.8.0...v0.8.1)

## v0.8: Donner SVG Editor & Engine

_Date: 2026-10-23_

v0.8 makes Donner both an SVG editor and an engine you can embed. The editor runs on the desktop
and in the browser on Donner's own GPU renderer, and the engine adds declarative animation, a
native GPU backend, and hardened handling of untrusted documents, while the compact tiny-skia CPU
renderer stays the default for embedders.

### Highlights

- **Donner SVG Editor**: a first working editor, native on macOS and Linux, and in the browser.
  Select and transform shapes, draw paths with the Pen tool, edit text, and organize Layers, with
  an XML source view that stays in sync with the canvas.
- **Geode GPU renderer**: Geode renders through Donner's own GPU runtime, on Metal on macOS,
  Vulkan on Linux, and WebGPU in the browser, and drives the editor canvas. Its WGSL shaders are
  compiled while Donner builds, and shipped products need no Rust toolchain or Rust-built GPU
  library. A hung GPU is reported as a lost device instead of a hung process. Enable it with
  `--config=geode`; see the [GPU Runtime Reference](docs/gpu_runtime.md).
- **tiny-skia by default**: the compact CPU renderer remains the default backend for Bazel,
  Bazel Central Registry and CMake consumers, with no GPU dependency.
- **Declarative animation**: `<animate>`, `<set>`, `<animateTransform>`, `<animateMotion>` and
  `<mpath>` parse by default, with clock, event, syncbase and repeat timing and linear, discrete,
  paced and spline interpolation. The host supplies the clock with `SVGDocument::setTime()` and
  delivers pointer events; the editor's Preview mode plays animations, and
  `donner-svg --gif` exports animated GIFs. See
  "Animating an SVG" in [Getting Started](docs/getting_started.md).
- **Text**: create and edit text in the editor, with Bold, Italic and Underline, and convert it to
  path outlines. A frame now draws up to 65,536 glyphs by default, configurable with
  `RendererInterface::setMaximumGlyphs`.
- **Security hardening**: bounded parsing, decoding and rendering of untrusted SVG, CSS, images
  and fonts, continuous fuzzing that now includes rasterizing documents with the default renderer,
  and fixes for two heap buffer overflows in tiny-skia filter region clipping. Secure processing
  modes keep SVG images static and offline. The [threat model](docs/threat-model.md) documents the
  trust boundaries.

### Behavior Changes

- **User-defined attributes are kept by default.** `SVGParser::Options::disableUserAttributes`
  now defaults to `false`, so `data-*` and other custom attributes survive parsing and match CSS
  attribute selectors. Set it to `true` to skip them.
- **Foreign-namespace elements are kept in the tree and never render.** They count against the
  parser's tree size and depth limits.
- **Filter graphs built in code** resolve an unset second input of `feComposite`, `feBlend` and
  `feDisplacementMap` to the previous primitive's result. Parsed documents are unaffected.
- **`Path::strokeToFill`** returns overlapping positive-winding pieces that must be filled with
  `FillRule::NonZero`, and returns an empty path when the outline cannot be represented. Path
  producers can request that result with the new `PathBuilder::rejectRemainingCommands`.
- **CSS filter functions**: a negative amount in `grayscale()`, `invert()`, `opacity()` or
  `sepia()` rejects the whole `filter` declaration instead of clamping to zero. In presentation
  attributes, `blur()` accepts a unitless length, as in `filter="blur(4)"`.
- **`DONNER_GPU_BACKEND`** accepts only `metal` or `vulkan`, and an unset or empty value selects
  the platform's backend. Any other value, including the former `wgpu`, or a backend the process
  cannot open, stops the process with an error.

### Removed

- The full Skia renderer backend; use tiny-skia or Geode.
- The transitional WebGPU adapter and its Rust-built wgpu-native libraries from every production
  build.
- `RendererTextMaterializationBudget::kMaximumUniqueOutlines`,
  `RendererTextMaterializationBudget::kMaximumGlyphOccurrences` and
  `GeodeGlyphCache::kDefaultMaxEntries`, replaced by `kDefaultMaximumGlyphs` and
  `RendererInterface::setMaximumGlyphs`.

### Security support

v0.8 is the only version supported with security updates; v0.5 and v0.1 are no longer supported.
See `SECURITY.md`.

### What's Included

- The Donner SVG Editor as a native desktop application and a WebAssembly edition.
- `donner-editor_darwin_arm64.zip` for Apple silicon Macs, containing `Donner SVG Editor.app`,
  `LICENSE` and `NOTICE.txt`, with a checksum sidecar. The application is
  Developer ID-signed and Apple-notarized as of the October 26, 2026 signing update.
- `donner-svg`, a CLI tool that renders SVG files to PNG or animated GIF and previews them in the
  terminal.
- An embeddable C++20 API for parsing, inspecting, modifying, animating and rendering SVGs.
- Prebuilt `donner-svg_linux_x86_64` and `donner-svg_darwin_arm64` binaries, each with a checksum.
  Build provenance and third-party license notices are retained in the verified Actions artifacts.

Parse an SVG, find an element by its `data-*` attribute, restyle it, and render it to a PNG with
the default renderer:

<!-- example: examples/svg_quickstart.cc [quickstart] -->

```cpp
constexpr std::string_view kSvg = R"(
  <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
    <rect data-role="status" width="64" height="64" fill="gray" />
  </svg>)";

donner::ParseWarningSink warnings;
donner::ParseResult<donner::svg::SVGDocument> maybeDocument =
    donner::svg::parser::SVGParser::ParseSVG(kSvg, warnings);
if (maybeDocument.hasError()) {
  std::cerr << "Parse Error: " << maybeDocument.error() << "\n";
  return 1;
}

donner::svg::SVGDocument document = std::move(maybeDocument.result());

// Custom data-* attributes are kept by default, so attribute selectors match them.
std::optional<donner::svg::SVGElement> status = document.querySelector("[data-role=status]");
if (!status) {
  std::cerr << "No element has data-role=status\n";
  return 1;
}
status->setStyle("fill: green");

donner::svg::Renderer renderer;
renderer.draw(document);
if (!renderer.save("output.png")) {
  std::cerr << "Could not save output.png\n";
  return 1;
}
```

The complete program is `examples/svg_quickstart.cc`; run it with
`bazel run //examples:svg_quickstart`.

**Full Changelog:** [v0.5.0...v0.8.0](https://github.com/jwmcglynn/donner/compare/v0.5.0...v0.8.0)

## v0.5.0

Major release adding a software rendering backend, complete text rendering, all 17 SVG filter
primitives, and a CLI tool — while maintaining the existing Skia backend.

### Highlights

- **`<text>` support** — Full `<text>`, `<tspan>`, and `<textPath>` support with per-character
  positioning, text-anchor, text-decoration, and all baseline properties. Fonts are loaded from
  `@font-face` rules (TTF, OTF, WOFF, WOFF2). An optional HarfBuzz tier (`--config=text-full`)
  adds complex script shaping.
- **`<filter>` support — all 17 SVG filter primitives** — feGaussianBlur, feColorMatrix,
  feComposite, feBlend, feTurbulence, feConvolveMatrix, feDiffuseLighting, feSpecularLighting,
  feDisplacementMap, feComponentTransfer, feMorphology, feFlood, feOffset, feMerge, feTile,
  feImage, feDropShadow. Float-precision pipeline with SIMD (NEON) optimizations. CSS shorthand
  filter functions (`blur()`, `brightness()`, `drop-shadow()`, etc.) also supported.
- **tiny-skia software renderer** — A new default rendering backend written in C++ that requires no
  external GPU libraries. Achieves performance within 1.5x of Skia across all rendering operations.
  The Skia backend remains available as a build option. A vectorized WASM SIMD128 backend ships
  alongside the existing ARM NEON / x86 AVX2 / scalar paths and is selected automatically when
  Donner is compiled with Emscripten's `-msimd128`.
- **`donner-svg` CLI tool** — Render SVGs to PNG, preview in the terminal, or interactively
  inspect elements with mouse selection.
- **WebAssembly build** — Donner's renderer and parser now build through the Emscripten toolchain
  via `bazel build --config=wasm //...`, with an `examples/svg_viewer` demo that parses and
  renders SVGs entirely in the browser using ImGui + emscripten-glfw.
- **Donner Editor** — A new in-tree SVG editor lives under `donner/editor/`, shipping both as a
  native desktop application and as a WebAssembly edition that runs entirely in the browser.
- **`.svgz` support** — `SVGParser` auto-detects the gzip magic bytes and decompresses `.svgz`
  input transparently, so gzipped SVG files load without any extra ceremony at the call site.

### What's Changed

- **Renderer architecture** — Abstract `RendererInterface` with `RendererDriver` traversal,
  enabling backend-agnostic rendering. Both Skia and tiny-skia implement the same interface.
- **Incremental invalidation** — Dirty flags on DOM mutations with O(1) fast path for unchanged
  documents. `StyleSystem` performs selective per-entity recomputation.
- **External SVG references** — `<image>` and `<use>` elements can reference external `.svg` files
  with sandboxed resource loading.
- **`<clipPath>` `<use>` support** — `<use>` children inside `<clipPath>` now resolve correctly.
- **`transform-origin` presentation attribute** — Accepted as both a presentation attribute
  and a CSS property, with the single-keyword grammar (`top`/`bottom`/`left`/`right`/`center`)
  parsed per the spec.
- **XML entity support** — Custom `<!ENTITY>` declarations in doctypes are now parsed by default.
- **XML parser conformance** — `Name` token validation per XML 1.0 spec.
- **CSS Color 4** — Full CSS Color 4 parsing plus `color-profile` aliases and modern color
  function grammar. Hex colors, `rgb()`/`rgba()`, `hsl()`/`hsla()`, `hwb()`, `lab()`, `lch()`,
  `oklab()`, `oklch()`, and `color()` all round-trip through the parser.
- **Unified parser diagnostics** — `ParseDiagnostic` replaces `ParseError`, carries a
  `DiagnosticSeverity` and half-open `SourceRange`, and routes non-fatal warnings through
  a lazy-evaluated `ParseWarningSink`. Clang/rustc-style source-context rendering via
  `DiagnosticRenderer`.
- **CMake support** — Full CMake build for both Skia and tiny-skia backends with feature toggles
  for text, WOFF2, and filters.
- **Fuzzing** — Continuous fuzzing harness with Docker support; all parser surfaces fuzz-tested.
- **81.7% line coverage** across production code (84.0% function coverage, 73.4% branch
  coverage).

### Fixes and Internals

- **`CompileTimeMap` 32-bit correctness fix** — The compile-time perfect-hash map used for CSS
  named colors, presentation attributes, and shape property tables was silently broken on
  32-bit targets: the splitmix64 finalizer performed a `>> 33` shift on `std::size_t`, which is
  undefined behavior when `size_t` is 32 bits. The hash has been reworked to use explicit
  `uint64_t` arithmetic. Native builds (where `size_t` is already 64-bit) are unaffected, but
  WebAssembly builds now produce correct lookups for every property map.
- **Modular EnTT headers** — Switched from the monolithic `entt.hpp` amalgamation to the
  modular EnTT headers, improving clean-build compile time and making incremental rebuilds
  after ECS-adjacent edits measurably cheaper.
- **resvg test suite upgraded** — Upgraded the vendored `resvg-test-suite` snapshot and
  reworked the skip mechanism to carry a reason string per skipped test, which made it
  straightforward to enable another wave of previously-skipped cases.
- **Filter-function CSS shorthand** — 30 additional `filter: blur()` / `brightness()` /
  `drop-shadow()` / ... resvg tests now pass.

### Breaking API Changes

v0.5 includes a substantial API refactor to prepare for future GPU rendering and to unify parser
error reporting. Callers upgrading from v0.1 will need to update the following:

- **`Transform` → `Transform2`, `Box` → `Box2`** — 2D math types are renamed to make room for
  future 3D variants. No compatibility aliases are provided; callers must update to the new
  names (and the `Transform2f`/`Transform2d`/`Box2d` shorthand typedefs).
- **`PathSpline` replaced by immutable `Path` + `PathBuilder`** — The mutable `PathSpline` class
  is removed. Paths are now constructed via `PathBuilder` and consumed as immutable `Path`
  values. `Path` exposes geometric queries (`bounds`, `transformedBounds`, `pathLength`,
  `pointAt`, `tangentAt`, `normalAt`, `strokeMiterBounds`, `isInside`, `isOnPath`, `vertices`)
  and conversions (`cubicToQuadratic`, `toMonotonic`, `flatten`, `strokeToFill`). `PathBuilder`
  supports native `QuadTo` and full SVG Appendix F.6 arc decomposition.
- **`BezierUtils`** — New public utility with `EvalQuadratic/Cubic`, `SplitQuadratic/Cubic`,
  `ApproximateCubicWithQuadratics`, `QuadraticYExtrema/CubicYExtrema`, and
  `QuadraticBounds/CubicBounds`.
- **`FillRule` moved from `donner::svg` to `donner`** — Now lives in the base namespace since
  it is shared across the path and rendering layers.
- **`PathParser` emits native `QuadTo`** — Previously quadratic segments were degree-elevated to
  cubics. Consumers that assumed only cubic segments will need to handle `QuadTo` as well.
- **Unified parser diagnostics (`ParseError` → `ParseDiagnostic`)** — All parser APIs now return
  `ParseDiagnostic` instead of `ParseError`. Diagnostics carry a `DiagnosticSeverity`
  (`Error`/`Warning`), a reason string, and a half-open `SourceRange` (replacing the previous
  single `FileOffset`). Use `ParseDiagnostic::Error()` / `ParseDiagnostic::Warning()` factories
  to construct them.
- **`ParseWarningSink`** — Parser entry points now accept a `ParseWarningSink&` for collecting
  non-fatal warnings, replacing `std::vector<ParseError>*` out-parameters. The sink uses lazy
  factory-callable evaluation, so warning construction is zero-cost when no sink is attached.
  A new `DiagnosticRenderer` produces clang/rustc-style output with source context and
  caret/tilde indicators.

**Full Changelog**: https://github.com/jwmcglynn/donner/compare/v0.1.2...v0.5.0

### What's Included

- `donner-svg`, a CLI tool for rendering and previewing SVG files.
- An embeddable C++ API for parsing, inspecting, modifying, and rendering SVGs.

```cpp
ParseResult<SVGDocument> maybeDocument = SVGParser::ParseSVG(fileData);
if (maybeDocument.hasError()) {
  std::cerr << "Parse Error: " << maybeDocument.error() << "\n";
  std::abort();
}

Renderer renderer;
renderer.draw(maybeDocument.result());

const bool success = renderer.save("output.png");
```

To use the CLI tool:

```sh
# Render to PNG
donner-svg input.svg --output output.png

# Show a terminal preview
donner-svg input.svg --preview

# Interactive terminal mode with mouse selection
donner-svg input.svg --interactive
```

Or when building from source:

```sh
bazel run //donner/svg/tool -- input.svg --output output.png
```

---

## v0.1.2

This release provides an embeddable SVG2 library, which includes CSS3 with a Skia-based renderer.

Large portions of the SVG2 static spec are implemented, including all shapes, markers, gradients,
`<use>`, etc. Text is not yet implemented but is planned for `v0.2.0`.

### What's Changed

- Add support for the [`<symbol>`](https://jwmcglynn.github.io/donner/xml_symbol.html) element.
- Experimentally support XML `<!ENTITY ...>` references in the doctype (behind the off-by-default
  [`enableExperimental` Option](https://jwmcglynn.github.io/donner/structdonner_1_1svg_1_1parser_1_1SVGParser_1_1Options.html)).
- Various dependency updates.

**Full Changelog**: https://github.com/jwmcglynn/donner/compare/v0.1.1...v0.1.2

### What's Included

- `svg_to_png`, which is a standalone tool to render an SVG using Donner.
- An embeddable C++ API that allows rendering and manipulating SVGs.

---

## v0.1.1

This release provides an embeddable SVG2 library, which includes CSS3 with a Skia-based renderer.

Large portions of the SVG2 static spec are implemented, including all shapes, markers, gradients,
`<use>`, etc. Text is not yet implemented but is planned for `v0.2.0`.

### What's Changed

- Improve error handling in `svg_to_png` app.
- Fixed `SVGElement::tryCast` and `SVGElement::isa` with intermediate classes like
  `SVGGraphicsElement`.
- Always build Skia optimized, even in debug builds.
- Fixed source offsets for namespace mismatch errors in XML.
- Remove dependency on absl, replace `absl::from_chars` with a hand-rolled float parser.
- Various dependency updates.

**Full Changelog**: https://github.com/jwmcglynn/donner/compare/v0.1.0...v0.1.1

### What's Included

- `svg_to_png`, which is a standalone tool to render an SVG using Donner.
- An embeddable C++ API that allows rendering and manipulating SVGs.

---

## v0.1.0

Donner SVG's first release!

This release provides an embeddable SVG2 library, which includes CSS3 with a Skia-based renderer.

Large portions of the SVG2 static spec are implemented, including all shapes, markers, gradients, `<use>`, etc.

Included in the release are:

- `svg_to_png`, which is a standalone tool to render an SVG using Donner.
- An embeddable C++ API that allows rendering and manulating SVGs.

```cpp
ParseWarningSink warnings;
ParseResult<SVGDocument> maybeDocument = SVGParser::ParseSVG(fileData, warnings);
if (maybeDocument.hasError()) {
  std::cerr << "Parse Error: " << maybeDocument.error() << "\n";
  std::abort();
}

Renderer renderer;
renderer.draw(maybeDocument.result());

const bool success = renderer.save("output.png");
```

To use svg_to_png:

```sh
./svg_to_png donner_splash.svg
```

Or when building from source:

```sh
bazel run --run_under="cd $PWD &&" //examples:svg_to_png -- donner_splash.svg
```
