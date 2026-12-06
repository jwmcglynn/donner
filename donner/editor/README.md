# Donner Editor

The Donner editor is a browser-based and desktop SVG editor built on top of the
Donner SVG engine. The interactive editor parses and renders in-process through
the selected `Renderer` backend.

## Visual design language

The editor uses the shared Graphite design language documented in
[Editor Design Language](../../docs/editor_design_language.md). `EditorTheme`
owns surfaces, text, Signal Teal interaction state, semantic colors, spacing,
radii, and fixed control dimensions. Custom canvas chrome reads the active
theme instead of introducing widget-local colors.

When extending the UI:

- reuse `EditorTheme` tokens instead of raw product-chrome color literals
- keep spacing and fixed control dimensions on the 4 px grid
- use Donner-rendered SVG assets for tool icons
- keep debug telemetry in explicit diagnostics surfaces
- update the focused theme or visual replay coverage for changed contracts

The source pane is collapsed on startup behind the left reveal rail. Source-navigation commands
open it automatically through a fixed-width slide, so the source text does not compress during the
transition. Transform controls use responsive Position, Size, and Rotation rows; the
advanced matrix remains available through its disclosure. Numeric fields drag to adjust and enter
text mode on a simple click-release. Tool and cursor SVGs use black cores with white halos so they
remain legible over light and dark content. The toolbar exposes only ready tools; unfinished path
editing remains hidden until its interaction is complete.

New text inherits the current fill. Selecting or editing one text element opens a compact floating
font toolbar below the canvas tools. Point-text frames use stable font em-box height, reveal on
pointer movement, and fade while typing. Frame resize keeps its preview on the UI thread and performs
DOM rewrap and source writeback once on release; text and select handles share the same dimensions.

Text input is coalesced into one document synchronization per UI frame. Active move chrome uses
gesture-owned bounds instead of rewalking selected path geometry, and cached drag pixels are matched
to live selections by entity identity. Source reveal preserves the canvas center and keeps the
existing full-document raster when a pane-bounded raster would be larger. Reference ropes are
clipped by their complete route, so the visible middle remains drawn when both endpoints are above
and below the fold, while fully offscreen routes retain no simulation state. CSS source annotations
run against an isolated source snapshot and are applied only after revision validation.

## Animation preview

Open the **Animation** sample and choose **Preview** in the mode control above Layers. The pads
highlight on hover, change while pressed, and pulse the moving circle when clicked. The circle uses
spline-eased motion. **Edit** stops
playback and resets animation state without changing SVG source or undo history.

The host drives the document clock and mouse events. Declarative animation `begin` and `end`
attributes accept mouse event names (`click`, `mouseover`, `mouseout`, `mousedown`, `mouseup`,
`mousemove`, `mouseenter`, `mouseleave`, `dblclick`) and ID-qualified forms such as
`begin="pulse.click"`. `mouseover`/`mouseout` and button events bubble through ancestors.
Clock lists, event offsets, syncbase references, and repeat-event timing are supported. CSS
interaction pseudo-classes and script execution remain separate features. Middle-button or Space dragging and the wheel retain viewport navigation.

Drag the playhead at the bottom of the canvas to seek forward or backward. Pause to inspect a frame, then press Play to resume from that time. Session recordings show one loop on the timeline.

Preview captures bounded hit geometry with each rendered frame so queued clicks target the
visible shape, including when that shape is moving. These geometry snapshots add no GPU readback.
Secure SVG subdocuments do not accept interactive event dispatch. Focused contracts are covered by
`//donner/editor/tests:async_svg_document_tests` and `//donner/editor/tests:editor_shell_tests`.

### Compare Preview screenshots with Firefox

Run the macOS screenshot test to compare the same SVG at fixed playback times. The default
fixture moves a cursor through a referenced viewport and seeks backward. To compare another
self-contained recording, make the SVG available as a Bazel file label and run

```sh
bazel test //donner/editor/wasm/tests:preview_firefox_screenshot_test \
  --//donner/editor/wasm/tests:preview_comparison_svg=//your/package:recording.svg \
  --test_env=DONNER_PREVIEW_TIMES=0,1.25,0.25
```

Use a macOS test runner with a graphics session. The harness uses the recording's intrinsic
width and height (up to 2048 pixels per side), one device pixel per CSS pixel, and a self-contained
SVG with a matching viewBox aspect ratio. Each timestamp waits for a presented Preview frame.
Open `report.html` in the test outputs to inspect the full-resolution Firefox and Donner PNGs.
`comparison.tsv` gives the exact pixelmatch count at each timestamp. A difference fails the test
and retains a diff image. Differences can include renderer antialiasing.

## Motion timeline

Choose **Window → Timeline** to open the bottom motion dock while staying in Edit mode. The
Layers tree, Inspector, and canvas tools remain active until you choose an object to pose. Select
an element and click the hollow diamond beside **Transform** in the Inspector (or select an
authored track row) to activate posing for that object; click the filled diamond or click outside
the target on the canvas to resume ordinary editing.

While posing a target, scrub the 24 fps ruler (`0` to `2s`), drag the target on the stage or edit
its X/Y offset fields, and commit keys with **Set key (`F6`)** or the **Record** auto-key toggle.
Keys are stored directly in the DOM as standard portable `<animateTransform attributeName="transform"
type="translate" data-donner-motion="position" additive="sum" dur="2s" calcMode="spline"
fill="freeze">` elements, preserving the authored artwork and undo/redo history through Save and
Reopen.

## Record an editing session

Choose **File → Session Recording...** to open the controls above the canvas. Click **Record** to start the 3–2–1 countdown. Press **Esc** to cancel during the countdown.
A filled red dot beside the timer indicates recording. Press **Esc** or click the stop square to
choose a filename. The X closes the toolbar and stops an active recording. Reopen the toolbar and
use the save icon to export that recording or reopen a canceled save dialog. On compact layouts the recording icon opens the same controls.

Playback uses inline SVG shapes and SMIL animation tracks for changes to geometry, paint, and
transforms. The recording also includes the canvas cursor and selection overlays. The initial
visible document rectangle sets the capture bounds. Image elements come from the source artwork.

Recorded text uses the editor's positioned glyph outlines when available, so playback preserves the
font metrics used by the selection handles. On macOS, the I-beam uses the system cursor artwork
and hotspot. Recording reuses unchanged canvas controls and document geometry across samples.

Recording runs in Edit mode and stops after 30 seconds or 32 MiB of retained frame data.
Playback loops in SVG viewers with SMIL support.

## Building

### Desktop (default - Geode on native Metal or Vulkan)

```sh
bazel build //donner/editor
bazel run //donner/editor -- donner_splash.svg
```

The editor target applies a Geode transition internally, so no `--config=geode`
flag is needed for the desktop editor.
On macOS, the build also produces `bazel-bin/donner/editor/Donner.app`, and
`bazel run //donner/editor` launches its embedded executable. The
`//donner/editor:editor_binary` target retains the transitioned raw binary
launcher for command-line use and tests. On Linux, `//donner/editor` remains
that raw launcher.

The app icon is `art/Donner.icns`, generated from the repository's
`donner_icon.svg` with `//donner/svg/tool` at 1024 pixels, then resized into
the standard macOS iconset sizes and packed with `iconutil`.

### Desktop - TinySkia backend

```sh
bazel build //donner/editor:editor_impl
```

`editor_impl` is the untransitioned implementation target and inherits the
command-line renderer backend. It is primarily useful for backend debugging.

### WASM (default - Geode on browser WebGPU)

```sh
bazel build --config=editor-wasm //donner/editor/wasm:wasm
bazel run --config=editor-wasm //donner/editor/wasm:serve_http
```

## Renderer backend selection

The editor uses the backend-agnostic `Renderer` wrapper
(`donner/svg/renderer/Renderer.h`). The public desktop editor target selects
Geode at build time with a Bazel transition; the editor WASM config also selects
Geode by default. No runtime flags or C++ code branches are needed:

| Target / config               | Backend                             |
| ----------------------------- | ----------------------------------- |
| `//donner/editor`             | Geode - native Metal or Vulkan      |
| `--config=editor-wasm`        | Geode - browser WebGPU              |
| `//donner/editor:editor_impl` | Inherits command-line renderer flag |

Desktop presentation is also selected at build time:

- Geode uses a GLFW `GLFW_NO_API` window that presents through the Donner GPU
  runtime: a Metal layer on macOS and a Vulkan surface on Linux. `RendererGeode`
  exports `RendererGeodeTextureSnapshot` payloads, and the editor registers them
  with its UI texture registry and draws them directly through the runtime ImGui
  renderer. Normal Geode editor presentation intentionally does not fall back to
  `takeSnapshot()` or GL texture upload. See the
  [GPU runtime reference](../../docs/gpu_runtime.md).
- TinySkia debugging builds use the existing GLFW OpenGL host. Renderer outputs
  are CPU `RendererBitmap` payloads that `GlTextureCache` uploads to GL textures.

## Running tests

```sh
bazel test //donner/editor/...
```

Run an Inspector UI mutation campaign under AddressSanitizer with a disposable corpus:

```sh
CORPUS="$(mktemp -d)"
cp -R donner/editor/tests/testdata/inspector_ui_fuzzer_corpus/. "$CORPUS/"
bazel run --config=asan-fuzzer //donner/editor/tests:inspector_ui_fuzzer_bin -- "$CORPUS" \
  -max_total_time=30 -max_len=4096 -timeout=5
```

The `//donner/editor/tests:inspector_ui_fuzzer` target replays the checked-in seed files once. Use
the `_bin` target with a writable corpus directory when mutation fuzzing is required.
