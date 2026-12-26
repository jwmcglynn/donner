# Donner API {#DonnerAPI}

\tableofcontents

## Overview

Donner provides several standalone APIs for core functionality which can be used in any project.

- SVG Object Model (\ref donner::svg)
- CSS Parsing and Cascading (\ref donner::css)
- SVG Rendering (\ref donner::svg::Renderer)
- SVG Parsing (\ref donner::svg::parser::SVGParser)
- XML Parsing (\ref donner::xml::XMLParser)

Each library has minimal dependencies and can be used in external projects. For example, the CSS API may be used to add CSS support to your project using an adapter that satisfies the \ref donner::ElementLike concept.

```mermaid
flowchart TD
  SVG(SVG)
  CSS(CSS)
  Rendering(SVG Rendering)
  SVGParsing(SVG Parsing)
  XML(XML Parsing)

  SVG --> CSS
  Rendering --> SVG
  SVGParsing --> SVG
  SVGParsing --> XML
```

## Principles

### Minimal memory allocations

- API invocations do not incur memory allocations unless required, and internally memory allocations are kept to a minimum. Supporting constructs such as \ref donner::RcString and \ref donner::SmallVector are used to reduce the number of allocations.

### Value types

- Implementation details about memory allocation are hidden, and the API is designed to be used with value types. For example, \ref donner::svg::SVGElement can be copied and passed by value.

### Error handling

- Donner does not use C++ exceptions.

- `std::optional` and \ref donner::ParseResult are used to return values from functions. This allows the caller to check for errors and handle them as needed. `ParseResult` can also hold a partial result together with an error.

- Callers can use `if` init-statements to check for success:

  ```cpp
  if (ParseResult<int> maybeInt = NumberParser::parse("123"); maybeInt.hasResult()) {
    int intValue = maybeInt.result();
  }
  ```

- Where a DOM method throws an exception, the Donner method returns \ref donner::Expected with a \ref donner::DomError. \ref donner::DomErrorName gives the name of the exception, such as `IndexSizeError`, so that a binding for a scripting language can raise it. After an error, the document is unchanged.

  ```cpp
  if (Expected<Vector2d, DomError> start = text.getStartPositionOfChar(0)) {
    std::cout << *start << "\n";
  } else {
    std::cerr << start.error() << "\n";  // "IndexSizeError: Character index out of range"
  }
  ```

- `querySelector`, `querySelectorAll`, `matches` and `closest` find nothing for an invalid selector. Use `tryQuerySelector`, `tryQuerySelectorAll`, `tryMatches` and `tryClosest` to get the DOM's `SyntaxError`.

- An `Expected` that holds a `bool` or a `std::optional` cannot be tested with `if (result)`, since that could mean the call succeeded or the answer is yes. Use `has_value()`.

- Not every DOM method reports its errors this way yet. In particular, some invalid tree changes, such as removing an element that is not a child, still stop the program.

### C++20 design patterns

- Donner uses C++20 features such as concepts when possible to improve usability and readability.

- For example, the \ref donner::ElementLike concept is used to make the CSS library usable without depending on the SVG library, or within a test context with `FakeElement`.

  ```cpp
  template <typename T>
  concept ElementLike = requires(const T t, const T otherT, const XMLQualifiedNameRef attribName) {
    { t.operator==(otherT) } -> std::same_as<bool>;
    { t.parentElement() } -> std::same_as<std::optional<T>>;
    // ...
  };
  ```

- Coroutine-based generators are used to implement tree traversal, see \ref ElementTraversalGenerators.h.

### String handling

- \ref donner::RcString is used to store strings. This is a reference counted string, which allows cheap copy and move operations. `RcString` implements the small-string optimization and does not allocate memory for strings of 31 characters or fewer (on 64-bit platforms).

- Use `std::string_view` for APIs that only need to read the input string and not store it.

- For APIs that want to store the string, use \ref donner::RcStringOrRef which can hold either a `std::string_view` or a \ref donner::RcString, and is used to avoid unnecessary copies. This allows string literals to be used at the API surface while still allowing RcString references to be transferred.

## Threading And Lifetime

`SVGDocument` uses single-threaded access by default for the lowest overhead. Applications that need
to inspect or mutate the same document from multiple threads can opt into concurrent DOM mode with
\ref donner::svg::SVGDocument::setThreadingMode "SVGDocument::setThreadingMode()".

For repeated reads or groups of writes, use the batching APIs:
\ref donner::svg::SVGDocument::withReadAccess "SVGDocument::withReadAccess()" and
\ref donner::svg::SVGDocument::withWriteAccess "SVGDocument::withWriteAccess()". Batching is more
efficient because it keeps one access scope for the whole operation instead of entering document
access for each individual DOM call.

See \ref SvgDomThreadingAndLifetime for the full public behavior, including removed-element
lifetime and rendering while the DOM is being modified.

## Details

### Namespace hierarchy

- \ref donner - top-level namespace
  - \ref donner::parser - common parsing utilities used by both CSS and SVG
  - \ref donner::css - CSS parsing and cascading logic
    - \ref donner::css::parser - the CSS parser
  - \ref donner::svg - SVG parsing and rendering
    - \ref donner::svg::parser - the SVG parser
  - \ref donner::xml - XML parsing

### Parsing an SVG

To parse an SVG document, use the `SVGParser` class:

\snippet svg_tree_interaction.cc svg_parse

\ref donner::ParseResult contains either the document or an error, which can be checked with `hasError()` and `error()`:

\snippet svg_tree_interaction.cc error_handling

\ref donner::svg::parser::SVGParser::ParseSVG accepts a string containing SVG data.

\snippet svg_to_png.cc load_file

Store the resulting \ref donner::svg::SVGDocument to keep the document in memory, then inspect or modify it.

For example, to get the \ref donner::svg::SVGPathElement for a \ref xml_path element:

\snippet svg_tree_interaction.cc get_path

### Using the DOM

\ref donner::svg::SVGElement implements a DOM-like API for querying and modifying the SVG document.

The document tree is traversable with `firstChild()`, `lastChild()`, `nextSibling()`, and `previousSibling()`. The element's tag name can be retrieved with `tagName()`.

Example iterating over children:

```cpp
for (std::optional<SVGElement> child = element.firstChild(); child;
      child = child->nextSibling()) {
  std::cout << "Child tag name: " << child->tagName() << "\n";
}
```

Every SVG element has its own DOM type:

- Use \ref donner::svg::SVGElement::isa<Derived>() to check if the element is of a specific type.
- Use \ref donner::svg::SVGElement::cast<Derived>() to cast to a derived type. This will assert if the element is not of the correct type.

```cpp
SVGElement element = ...;
if (element.isa<SVGCircleElement>()) {
  SVGCircleElement circle = element.cast<SVGCircleElement>();
  // Use circle
}
```

#### Full list of DOM types

| DOM Type                                   | XML Tag Name            |
| ------------------------------------------ | ----------------------- |
| \ref donner::svg::SVGAElement              | \ref xml_a              |
| \ref donner::svg::SVGAnimateElement        | \ref xml_animate        |
| \ref donner::svg::SVGAnimateMotionElement  | \ref xml_animateMotion  |
| \ref donner::svg::SVGAnimateTransformElement | \ref xml_animateTransform |
| \ref donner::svg::SVGAnimationElement      | (none, base class)      |
| \ref donner::svg::SVGCircleElement         | \ref xml_circle         |
| \ref donner::svg::SVGClipPathElement       | \ref xml_clipPath       |
| \ref donner::svg::SVGComponentTransferFunctionElement | (none, base class) |
| \ref donner::svg::SVGDefsElement           | \ref xml_defs           |
| \ref donner::svg::SVGDescElement           | \ref xml_desc           |
| \ref donner::svg::SVGElement               | (none, base class)      |
| \ref donner::svg::SVGEllipseElement        | \ref xml_ellipse        |
| \ref donner::svg::SVGFEGaussianBlurElement | \ref xml_feGaussianBlur |
| (+ 16 other filter primitive types)        | `<feBlend>`, `<feColorMatrix>`, etc. |
| \ref donner::svg::SVGFilterElement         | \ref xml_filter         |
| \ref donner::svg::SVGForeignObjectElement  | \ref xml_foreignObject  |
| \ref donner::svg::SVGGElement              | \ref xml_g              |
| \ref donner::svg::SVGGeometryElement       | (none, base class)      |
| \ref donner::svg::SVGGradientElement       | (none, base class)      |
| \ref donner::svg::SVGGraphicsElement       | (none, base class)      |
| \ref donner::svg::SVGImageElement          | \ref xml_image          |
| \ref donner::svg::SVGLinearGradientElement | \ref xml_linearGradient |
| \ref donner::svg::SVGLineElement           | \ref xml_line           |
| \ref donner::svg::SVGMarkerElement         | \ref xml_marker         |
| \ref donner::svg::SVGMaskElement           | \ref xml_mask           |
| \ref donner::svg::SVGMetadataElement       | \ref xml_metadata       |
| \ref donner::svg::SVGMPathElement          | \ref xml_mpath          |
| \ref donner::svg::SVGPathElement           | \ref xml_path           |
| \ref donner::svg::SVGPatternElement        | \ref xml_pattern        |
| \ref donner::svg::SVGPolygonElement        | \ref xml_polygon        |
| \ref donner::svg::SVGPolylineElement       | \ref xml_polyline       |
| \ref donner::svg::SVGRadialGradientElement | \ref xml_radialGradient |
| \ref donner::svg::SVGRectElement           | \ref xml_rect           |
| \ref donner::svg::SVGSetElement            | \ref xml_set            |
| \ref donner::svg::SVGStopElement           | \ref xml_stop           |
| \ref donner::svg::SVGStyleElement          | \ref xml_style          |
| \ref donner::svg::SVGSVGElement            | \ref xml_svg            |
| \ref donner::svg::SVGSwitchElement         | \ref xml_switch         |
| \ref donner::svg::SVGSymbolElement         | \ref xml_symbol         |
| \ref donner::svg::SVGTextElement           | \ref xml_text           |
| \ref donner::svg::SVGTextPathElement       | \ref xml_textPath       |
| \ref donner::svg::SVGTitleElement          | \ref xml_title          |
| \ref donner::svg::SVGTSpanElement          | \ref xml_tspan          |
| \ref donner::svg::SVGUnknownElement        | _any unknown tag_       |
| \ref donner::svg::SVGUseElement            | \ref xml_use            |
| \ref donner::svg::SVGViewElement           | \ref xml_view           |

#### Bounding boxes

\ref donner::svg::SVGGraphicsElement::getBBox "SVGGraphicsElement::getBBox()" returns an
element's bounding box in its own user coordinate system, following the SVG 2 bounding box
algorithm. \ref donner::svg::SVGBoundingBoxOptions selects whether the box includes the fill
geometry, the stroke, marker content, and clipping.

To find the elements drawn in an area, use
\ref donner::svg::SVGSVGElement::getIntersectionList "SVGSVGElement::getIntersectionList()" and
\ref donner::svg::SVGSVGElement::getEnclosureList "SVGSVGElement::getEnclosureList()".

#### Manipulating the tree

To add a child to an element, use one of these methods:

- \ref donner::svg::SVGElement::insertBefore "SVGElement::insertBefore(SVGElement child, SVGElement before)"
- \ref donner::svg::SVGElement::appendChild "SVGElement::appendChild(SVGElement child)"
- \ref donner::svg::SVGElement::replaceChild "SVGElement::replaceChild(SVGElement newChild, SVGElement oldChild)"

To remove an element from the tree:

- \ref donner::svg::SVGElement::remove() "SVGElement::remove()"
- \ref donner::svg::SVGElement::removeChild "SVGElement::removeChild(SVGElement child)"

Removed elements stay valid while user code holds an `SVGElement` handle to them. Donner reclaims
removed subtrees after public handles and in-progress renders no longer need them. See
\ref SvgDomThreadingAndLifetime for details.

To create an element, use the element-specific `Create` method:

\snippet svg_tree_interaction.cc add_circle

To create an element from a tag name that is known only at run time, use
\ref donner::svg::SVGElement::CreateElement "SVGElement::CreateElement()". It returns the same
element type as the parser, or an \ref donner::svg::SVGUnknownElement "SVGUnknownElement" for
other names.

To copy an element, use \ref donner::svg::SVGElement::cloneNode "SVGElement::cloneNode()". Pass
`true` to copy its text and descendants too.

#### Reading and changing text

\ref donner::svg::SVGElement::textContent "SVGElement::textContent()" returns the text of an element
and its descendants. \ref donner::svg::SVGElement::setTextContent "SVGElement::setTextContent()"
replaces all children with text and updates the source of a parsed document.

#### Changing classes

To change individual names in the `class` attribute, use:

- \ref donner::svg::SVGElement::addClass "SVGElement::addClass()"
- \ref donner::svg::SVGElement::removeClass "SVGElement::removeClass()"
- \ref donner::svg::SVGElement::toggleClass "SVGElement::toggleClass()"

\ref donner::svg::SVGElement::classList "SVGElement::classList()" returns the names as
`Expected<std::vector<RcString>, DomError>` (`OperationError` if the attribute exceeds the
document's limit for parsed values), and
\ref donner::svg::SVGElement::hasClass "SVGElement::hasClass()" scans for one without building a
list. Styles and selectors see each change.

As in the DOM, a name that is empty or contains whitespace is an error, and nothing is changed.

#### Coordinate systems

\ref donner::svg::SVGGraphicsElement::getCTM "SVGGraphicsElement::getCTM()" maps an element's
coordinates into the coordinate system of its nearest viewport, the element returned by
\ref donner::svg::SVGElement::viewportElement "SVGElement::viewportElement()".
\ref donner::svg::SVGGraphicsElement::getScreenCTM "SVGGraphicsElement::getScreenCTM()" maps them
to pixels of the rendered canvas. Both return `std::nullopt` for an element that is not in the
document. \ref donner::svg::SVGElement::ownerSVGElement "SVGElement::ownerSVGElement()" returns the
nearest enclosing `<svg>`.

\ref donner::svg::SVGGraphicsElement::transform "SVGGraphicsElement::transform()" returns the
computed transform as one matrix.
\ref donner::svg::SVGGraphicsElement::transformList "SVGGraphicsElement::transformList()" returns the
authored `transform` attribute as a list of \ref donner::svg::TransformFunction values, which keeps
the type and arguments of each function, so `rotate(30 10 10)` can be read, edited and written back
with `setTransformList()`. Gradients, patterns and clip paths have the same accessors for
`gradientTransform`, `patternTransform` and `transform`.

#### Lengths

Attribute getters such as \ref donner::svg::SVGRectElement::x return a \ref donner::Lengthd as
written, for example `50%` or `2em`. To get user units, or to convert between units, use the helpers
in `donner/svg/SVGLength.h`, which resolve relative units for a given element:

- \ref donner::svg::LengthToUserUnits returns the length in user units.
- \ref donner::svg::ConvertLengthToUnit returns the same length in another unit, or an
  `OperationError` if that is not possible, for example a percentage of an empty viewport.

Both return a `NotSupportedError` for a relative length on an element that is not in the document
tree.

```cpp
const donner::Lengthd x = rect.x();
const donner::Expected<double, donner::DomError> userUnits =
    LengthToUserUnits(rect, x, donner::Lengthd::Extent::X);
```

### Rendering

To render an SVG document, use the \ref donner::svg::Renderer class.

\snippet svg_to_png.cc render

`Renderer` resolves to the backend selected at build time, either tiny_skia or Geode.

A `Renderer` is constructed from \ref donner::svg::RendererOptions: verbosity, the Geode device to
share, and the task scheduler for frame preparation. **The public renderer defaults to the default
scheduler; a backend constructed directly uses only the scheduler it is given.** A `Renderer` given
no scheduler prepares frames on `tasks::DefaultTaskScheduler()` (see \ref Multithreading), while
`RendererTinySkia` constructed directly prepares serially unless handed a scheduler through
`RendererOptions`, and `RendererGeode` constructed directly prepares serially. To render serially
on the calling thread without creating a scheduler, or to use a scheduler of your own:

```cpp
#include "donner/svg/renderer/Renderer.h"

using donner::svg::Renderer;
using donner::svg::RendererOptions;
using donner::svg::RendererThreading;

Renderer threaded;                                                  // The default scheduler.
Renderer serial(RendererOptions{.threading = RendererThreading::Serial});
Renderer scheduled(RendererOptions{.scheduler = &myScheduler});    // Must outlive the renderer.
Renderer shared(RendererOptions{.geodeDevice = device});            // Share a Geode device.
```

The output is the same in every mode. With threading compiled out (\ref BuildingDonnerThreading),
every option is accepted and rendering is serial.

**Migrating from the earlier constructors.** `RendererOptions` replaces `Renderer(bool verbose)` and
`Renderer(std::shared_ptr<geode::GeodeDevice>, bool verbose)`; no overloads are kept.

| Before | After |
|--------|-------|
| `Renderer renderer;` | `Renderer renderer;` (now prepares on the default scheduler) |
| `Renderer renderer(verbose);` | `Renderer renderer(RendererOptions{.verbose = verbose});` |
| `Renderer renderer(device);` | `Renderer renderer(RendererOptions{.geodeDevice = device});` |
| `Renderer renderer(device, verbose);` | `Renderer renderer(RendererOptions{.verbose = verbose, .geodeDevice = device});` |

A null `device` still gives a renderer without a device, whose draw calls do nothing; leaving
`geodeDevice` unset leases a headless device as `Renderer(verbose)` did. A caller that relied on the
earlier serial preparation passes `.threading = RendererThreading::Serial`.

The output size comes from the \ref donner::svg::SVGDocument. It is detected from the file itself, or overridden with these APIs:

- \ref donner::svg::SVGDocument::setCanvasSize()
- \ref donner::svg::SVGDocument::useAutomaticCanvasSize()

A document is displayed through one of its `<view>` elements after
\ref donner::svg::SVGDocument::setCurrentView(), which takes the ID of the view. An `<image>` or
`<feImage>` that references an SVG file selects a view with a fragment, as in `sprites.svg#left`.

This also works for a `data:` URL. Its data ends at the first `#`, as in browsers, so write a `#`
that is part of the data as `%23`, for example `fill='%23ff0000'`.

CSS media queries use the size passed to `setCanvasSize()` as their viewport. Set the media type,
color scheme and resolution they are evaluated against with
\ref donner::svg::SVGDocument::setMediaSettings; see [Conditional Rules](css.md).

### Hit testing and link interaction

The \ref donner::svg::DonnerController class provides geometry-aware spatial queries on top of the
DOM, for pointer interaction in a viewer or editor. All queries take a point in SVG canvas
coordinates (the same space as the root `<svg>` element's viewBox) and honor `pointer-events`,
`visibility`, `display`, paint-order, transforms, and per-shape fill/stroke geometry. They are
independent of the active renderer.

- \ref donner::svg::DonnerController::findIntersecting returns the topmost painted element at a
  point.
- \ref donner::svg::DonnerController::findAllIntersecting returns every painted element at a point,
  front to back.
- \ref donner::svg::DonnerController::hitTestLink returns the hyperlink (\ref donner::svg::SVGAElement
  "&lt;a&gt;") at a point, if any.

`hitTestLink` returns the nearest enclosing `<a>` with an authored destination. When a point
hits content rendered through `<use>`, the query checks links in the instantiated branch
before checking the ancestors of the authored `<use>`. The returned `hitElement` is the
authored `<use>` in that case.

The library returns the raw `href` so the embedding application can resolve it against the
document's base URL and decide how to navigate, and the `target` of the link, such as `_blank`, so it
can decide where to open it. The same query serves click activation and
hover affordances such as a pointer cursor or tooltip.

```cpp
donner::svg::DonnerController controller(document);

// On a pointer move, for a hover affordance:
if (auto link = controller.hitTestLink(cursorPosition)) {
  setCursor(Cursor::Pointer);
  showTooltip(link->href);  // link->linkElement is the enclosing <a>
} else {
  setCursor(Cursor::Default);
  hideTooltip();
}

// On a click, to activate:
if (auto link = controller.hitTestLink(clickPosition)) {
  // The application resolves the URL and navigates.
  app.openUrl(link->href, /*newTab=*/link->target == "_blank");
}
```

### Using the CSS API {#UsingTheCssApi}

The CSS API is used internally within the SVG library, but can be used standalone.

To parse CSS stylesheets, style strings, or selectors, use the \ref donner::css::CSS wrapper API.

#### Parsing a stylesheet

- \ref donner::css::CSS::ParseStylesheet can parse a `.css` file into a \ref donner::css::Stylesheet "Stylesheet", which contains a list of \ref donner::css::SelectorRule "SelectorRule".

  \snippet custom_css_parser.cc parse_stylesheet

- `style="..."` attributes can be parsed with \ref donner::css::CSS::ParseStyleAttribute.

#### Matching selectors

- To use Selectors, implement the \ref donner::ElementLike concept for your own element type. This allows the CSS library to traverse your document tree.

- Selectors are available within a parsed stylesheet, or can be parsed from a string using \ref donner::css::CSS::ParseSelector(std::string_view).

  \snippet custom_css_parser.cc parse_selector

- Use \ref donner::css::Selector::matches "Selector::matches(const ElementLike& target)" to see if a selector matches against a specific element. This can be repeatedly applied to all elements of a document to find all matches.

  \snippet custom_css_parser.cc match_rules

<div class="section_buttons">

| Previous                               |                                                Next |
| :------------------------------------- | --------------------------------------------------: |
| [Getting started](GettingStarted.html) | [SVG DOM threading and lifetime](SvgDomThreadingAndLifetime.html) |

</div>
