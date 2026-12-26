# Donner SVG Editor & Engine

[![Build Status](https://github.com/jwmcglynn/donner-svg/actions/workflows/main.yml/badge.svg)](https://github.com/jwmcglynn/donner-svg/actions/workflows/main.yml) [![License: ISC](https://img.shields.io/badge/License-ISC-blue.svg)](https://opensource.org/licenses/ISC)
[![CodeFactor](https://www.codefactor.io/repository/github/jwmcglynn/donner-svg/badge)](https://www.codefactor.io/repository/github/jwmcglynn/donner-svg)
<br>
[![Code coverage %](https://codecov.io/gh/jwmcglynn/donner-svg/branch/main/graph/badge.svg?token=Z3YJZNKGU0)](https://codecov.io/gh/jwmcglynn/donner-svg)
![Product lines of code](https://gist.githubusercontent.com/jwmcglynn/91f7f490a72af9c06506c8176729d218/raw/loc.svg)
![Test lines of code](https://gist.githubusercontent.com/jwmcglynn/91f7f490a72af9c06506c8176729d218/raw/loc-tests.svg)
![Comments %](https://gist.githubusercontent.com/jwmcglynn/91f7f490a72af9c06506c8176729d218/raw/comments.svg)

Donner is a native SVG editor, and the SVG2 and CSS3 engine that powers it, written from scratch in
C++20. The engine aims for the correctness, security, and performance you'd expect from a browser,
and you can embed it in your own application.

![Donner splash image](donner_splash.svg)

[Try the editor in your browser](https://jwmcglynn.github.io/donner-editor/)

## Why Donner

- **Editor**: Move, resize, and rotate shapes, draw paths with the pen tool, and edit text using
  real fonts. There are layers and undo, and the XML source sits next to the canvas: change one and
  the other follows. You're always editing the SVG file itself, on the desktop or in the browser.
- **Animation**: `<animate>`, `<set>`, `<animateTransform>`, and `<animateMotion>` work by default,
  and your application controls the clock. You can play animations and try out pointer events in the
  editor's Preview mode, or export an animated GIF from the command line.
- **Rendering**: Donner supports SVG 2 with CSS3 styling, including gradients, patterns, markers,
  masks, clipping, and all 17 filter primitives. CI checks the results against the resvg test suite.
- **CPU or GPU**: Both renderers share one API. The default is tiny_skia, a compact CPU renderer.
  Geode renders on the GPU with Vulkan, Metal, or WebGPU, and it's what draws the editor's canvas.
- **Text**: The small built-in font stack handles `<text>`, `<tspan>`, and `<textPath>`. For more
  complex scripts and WOFF2 web fonts, switch to the full stack, which uses FreeType and HarfBuzz.
  The [text layout notes](docs/design_docs/0069-bidi_text_layout.md#current-implementation-scope)
  explain what works today for right-to-left and mixed-direction text.
- **Security**: Donner is designed to open files you don't trust. Parsing and decoding have limits,
  fuzzers run every day, and the library never touches the network unless your application provides
  a resource loader.
- **Embedding**: Add Donner to your project as a Bazel module or with CMake. The C++20 API doesn't
  use exceptions or RTTI, and there's a build optimized for size.

The [SVG element reference](https://jwmcglynn.github.io/donner-svg/SvgElementReference.html) covers
each element in detail, and known gaps are in the
[issue tracker](https://github.com/jwmcglynn/donner-svg/issues).

## Command line: donner-cli

Use `donner-cli` to render an SVG to a file or look at it right in your terminal:

```sh
bazel run //donner/svg/tool:donner-cli -- donner_splash.svg --output output.png  # Save as PNG
bazel run //donner/svg/tool:donner-cli -- donner_splash.svg --preview  # Show it in the terminal
bazel run //donner/svg/tool:donner-cli -- donner_splash.svg --interactive  # Select with the mouse
```

The [donner-cli docs](https://jwmcglynn.github.io/donner-svg/DonnerSvgTool.html) list every option,
including animated GIF export.

If you still use the old Bazel label `//donner/svg/tool:donner-svg`, please switch to `:donner-cli`.
The old label runs the same program, but it's deprecated and will be removed in the next breaking
version. The short alias `:tool` still works too.

## C++ API examples

### Inspect and edit an SVG

Parse a document, find an element, measure its path, and change its style:

```cpp
const std::string_view source =
    R"(<svg xmlns="http://www.w3.org/2000/svg"><path d="M1 1 L4 5"/></svg>)";
donner::ParseWarningSink warnings;
auto parsed = donner::svg::parser::SVGParser::ParseSVG(source, warnings);
if (parsed.hasError()) return 1;

auto document = std::move(parsed.result());
auto element = document.querySelector("path");
if (!element || !element->isa<donner::svg::SVGPathElement>()) return 1;
auto path = element->cast<donner::svg::SVGPathElement>();
if (auto spline = path.computedSpline()) {
  std::cout << spline->pathLength() << '\n';
}
path.setStyle("stroke: red");
```

The full program is in [svg_tree_interaction.cc](examples/svg_tree_interaction.cc), and there's an
[annotated version](https://jwmcglynn.github.io/donner-svg/svg_tree_interaction_8cc-example.html) in
the docs. To run it: `bazel run //examples:svg_tree_interaction`.

### Render an SVG to PNG

Load a file, draw it, and save the result:

```cpp
if (argc != 2) return 1;
auto file = donner::ReadFileBounded(
    argv[1], donner::svg::parser::SVGParser::kDefaultMaximumInputSize);
const auto* source = std::get_if<std::string>(&file);
if (!source) return 1;
donner::ParseWarningSink warnings;
auto parsed = donner::svg::parser::SVGParser::ParseSVG(*source, warnings);
if (parsed.hasError()) return 1;

auto document = std::move(parsed.result());
donner::svg::Renderer renderer;
renderer.draw(document);
return renderer.save("output.png") ? 0 : 1;
```

The full program is in [svg_to_png.cc](examples/svg_to_png.cc), and there's an
[annotated version](https://jwmcglynn.github.io/donner-svg/svg_to_png_8cc-example.html) in the docs.
To run it: `bazel run //examples:svg_to_png -- donner_splash.svg`.

## Documentation

- New to Donner? Start with
  [Getting Started](https://jwmcglynn.github.io/donner-svg/GettingStarted.html), then try the
  [examples](https://jwmcglynn.github.io/donner-svg/examples.html).
- For details, see the
  [API documentation](https://jwmcglynn.github.io/donner-svg/DonnerAPI.html) and the
  [SVG element reference](https://jwmcglynn.github.io/donner-svg/SvgElementReference.html).
- [Building Donner](https://jwmcglynn.github.io/donner-svg/BuildingDonner.html) covers Bazel and the
  [CMake build](https://jwmcglynn.github.io/donner-svg/BuildingDonner.html#cmake-build),
  which uses the tiny_skia renderer.
- To see how it all fits together, read about the
  [system architecture](https://jwmcglynn.github.io/donner-svg/SystemArchitecture.html) and the
  [threat model](docs/threat-model.md).
- [Project Status](https://github.com/jwmcglynn/donner-svg/issues/149) shows what's done and what's
  next, and the [build report](docs/build_report.md) has code size and test coverage.

## Other libraries

If Donner isn't the right fit, one of these might be:

- C++ | **[LunaSVG](https://github.com/sammycage/lunasvg)**: A lightweight library with its own
  renderer, well suited to embedded applications.
- C++ | **[ThorVG](https://github.com/thorvg/thorvg)**: A production vector graphics engine with
  software, OpenGL/ES, and WebGPU backends. It also plays Lottie animations, and targets SVG Tiny
  1.2 rather than full SVG.
- C | **[NanoSVG](https://github.com/memononen/nanosvg)**: A minimal single-header parser and
  rasterizer. It supports a small subset of SVG and is widely used where size matters.
- Rust | **[librsvg](https://gitlab.gnome.org/GNOME/librsvg)**: Renders an SVG in one go, without a
  DOM or animation.
- Rust | **[resvg](https://github.com/RazrFalcon/resvg)**: Focuses on correctness, safety, and
  portability for static SVGs.
- Rust | **[Vello](https://github.com/linebender/vello)**: A 2D renderer from the Linebender project
  that does most of its work in GPU compute shaders. SVG support comes from companion crates.
- Java | **[Apache Batik](https://xmlgraphics.apache.org/batik/)**: A full implementation of dynamic
  SVG, with a DOM, scripting, and declarative animation. It's the closest you'll get to a browser's
  dynamic SVG outside a browser.

## Acknowledgments

Thanks to [BuildBuddy](https://www.buildbuddy.io/) for providing remote build execution and caching
for Donner's CI.

<a href="https://www.buildbuddy.io/">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/img/acknowledgments/buildbuddy_white.svg">
    <img src="docs/img/acknowledgments/buildbuddy.svg" alt="BuildBuddy" height="32">
  </picture>
</a>
