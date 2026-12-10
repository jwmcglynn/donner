#include "donner/editor/RotateCursorSet.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#if defined(__EMSCRIPTEN__)
#include <emscripten.h>
#endif

#include "GLFW/glfw3.h"
#include "donner/base/FormatNumber.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/editor/PanClosedCursorSvg.h"
#include "donner/editor/PanCursorSvg.h"
#include "donner/editor/PathModifyCursorSvg.h"
#include "donner/editor/PenCursorSvg.h"
#include "donner/editor/RotateCursorSvg.h"
#include "donner/editor/ScaleCursorSvg.h"
#include "donner/editor/SelectCursorSvg.h"
#include "donner/editor/SerialRenderer.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"

namespace donner::editor {

namespace {

constexpr int kCursorSizePx = 32;
constexpr int kCursorRasterScale = 4;
constexpr int kCursorRasterSizePx = kCursorSizePx * kCursorRasterScale;
#ifndef __EMSCRIPTEN__
constexpr int kCursorHotspotPx = 16;
constexpr int kPanCursorHotspotPx = 15;
constexpr int kPenCursorHotspotXPx = 4;
constexpr int kPenCursorHotspotYPx = 4;
#endif
constexpr std::string_view kTextCursorSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32" viewBox="0 0 32 32">
  <path d="M10 6H22 M16 6V26 M10 26H22" fill="none" stroke="white" stroke-width="4"
        stroke-linecap="round"/>
  <path d="M10 6H22 M16 6V26 M10 26H22" fill="none" stroke="black" stroke-width="2"
        stroke-linecap="round"/>
</svg>)svg";
constexpr std::string_view kRotationPlaceholder = "rotate(0,16,16)";

#if defined(__EMSCRIPTEN__)
// A CSS cursor is browser main-thread DOM state. In the whole-app-worker build
// `main()` runs on a pthread (`PROXY_TO_PTHREAD`) whose JS context has no
// `document`, and `Module['canvas']` there is the transferred `OffscreenCanvas`
// wearing the inert `style` stand-in installed by WholeAppWorkerBridge, so a
// cursor write issued from the app thread is stored and dropped. The registry
// and every write below therefore run on the browser main thread; on a build
// where the app already runs there these macros execute inline.
//
// The bodies bind their arguments to named locals up front. That keeps the
// JavaScript readable, and it keeps the registration and application key
// spelled identically. Object and array literals are built field by field or
// wrapped in parentheses: the preprocessor does not treat `{}` or `[]` as
// grouping, so a literal spelled out inline would split the macro argument list.
//
// clang-format off: C++ formatting corrupts JavaScript operators and object literals.

/// Build the CSS cursor value for one variant and memoize it on the main thread.
///
/// Synchronous because the body reads @p svgSource and @p fallbackSource
/// straight out of linear memory; this runs once per variant from initialize().
bool RegisterBrowserCursor(int cursorId, int cornerIndex, const char* svgSource, int svgLength,
                           int hotspotX, int hotspotY, const char* fallbackSource,
                           int fallbackLength) {
  return MAIN_THREAD_EM_ASM_INT({
  const cursorId = $0;
  const cornerIndex = $1;
  const svgSource = $2;
  const svgLength = $3;
  const hotspotX = $4;
  const hotspotY = $5;
  const fallbackSource = $6;
  const fallbackLength = $7;

  const bytes = HEAPU8.subarray(svgSource, svgSource + svgLength);
  let binary = "";
  const chunkSize = 0x8000;
  for (let offset = 0; offset < bytes.length; offset += chunkSize) {
    binary += String.fromCharCode.apply(
        null, bytes.subarray(offset, Math.min(offset + chunkSize, bytes.length)));
  }

  const fallback = UTF8ToString(fallbackSource, fallbackLength);
  const dataUrl = "data:image/svg+xml;base64," + btoa(binary);
  const svgCssValue = "url(\"" + dataUrl + "\") " + hotspotX + " " + hotspotY + ", " + fallback;
  const svgSupported = !globalThis.CSS || globalThis.CSS.supports("cursor", svgCssValue);
  const cssValue = svgSupported ? svgCssValue : fallback;

  let registry = Module["__donnerBrowserCursorRegistry"];
  if (!registry) {
    registry = {};
    registry.entries = new Map();
    registry.active = false;
    registry.activeKey = null;
    registry.previousInlineCursor = "";
    registry.previousInlineCursorPriority = "";
    Module["__donnerBrowserCursorRegistry"] = registry;
  }
  const key = cursorId + ":" + cornerIndex;
  const entry = {};
  entry.cssValue = cssValue;
  entry.svgSupported = svgSupported;
  entry.hotspotX = hotspotX;
  entry.hotspotY = hotspotY;
  entry.fallback = fallback;
  registry.entries.set(key, entry);

  let svgSupportedCount = 0;
  registry.entries.forEach(function(each) {
    if (each.svgSupported) {
      svgSupportedCount += 1;
    }
  });
  let diagnostics = globalThis["__donnerBrowserCursorStats"];
  if (!diagnostics) {
    diagnostics = {};
    diagnostics.applied = 0;
    diagnostics.applyRequests = 0;
    diagnostics.domMutations = 0;
    diagnostics.registered = 0;
    diagnostics.redundantApplySkips = 0;
    diagnostics.svgSupported = 0;
    globalThis["__donnerBrowserCursorStats"] = diagnostics;
  }
  diagnostics.registered = registry.entries.size;
  diagnostics.svgSupported = svgSupportedCount;
  return 1;
  }, cursorId, cornerIndex, svgSource, svgLength, hotspotX, hotspotY, fallbackSource, fallbackLength) != 0;
}

/// Write a registered variant onto the page canvas.
///
/// Posted rather than awaited: the hover path re-asserts the same cursor every
/// frame, and a synchronous round trip per frame is exactly the cost this build
/// avoids. The same-key fast path stays inside the body so a repeat request
/// still costs no DOM mutation.
void ApplyBrowserCursor(int cursorId, int cornerIndex) {
  MAIN_THREAD_ASYNC_EM_ASM({
  const cursorId = $0;
  const cornerIndex = $1;
  const registry = Module["__donnerBrowserCursorRegistry"];
  const canvas = document.getElementById("canvas");
  if (!registry || !canvas) {
    return;
  }

  const key = cursorId + ":" + cornerIndex;
  const entry = registry.entries.get(key);
  if (!entry) {
    return;
  }
  const diagnostics = globalThis["__donnerBrowserCursorStats"];
  if (diagnostics) {
    diagnostics.applyRequests += 1;
  }
  if (registry.active && registry.activeKey === key) {
    if (diagnostics) {
      diagnostics.redundantApplySkips += 1;
    }
    return;
  }
  if (!registry.active) {
    registry.previousInlineCursor = canvas.style.getPropertyValue("cursor");
    registry.previousInlineCursorPriority = canvas.style.getPropertyPriority("cursor");
  }
  canvas.style.setProperty("cursor", entry.cssValue);
  registry.active = true;
  registry.activeKey = key;
  if (diagnostics) {
    diagnostics.applied += 1;
    diagnostics.domMutations += 1;
    diagnostics.lastKey = key;
    diagnostics.lastHotspot = ([entry.hotspotX, entry.hotspotY]);
    diagnostics.lastFallback = entry.fallback;
    diagnostics.lastSvgSupported = entry.svgSupported;
  }
  }, cursorId, cornerIndex);
}

void ClearBrowserCursor() {
  MAIN_THREAD_ASYNC_EM_ASM({
  const registry = Module["__donnerBrowserCursorRegistry"];
  const canvas = document.getElementById("canvas");
  if (!registry || !registry.active || !canvas) {
    return;
  }

  if (registry.previousInlineCursor) {
    canvas.style.setProperty(
        "cursor", registry.previousInlineCursor, registry.previousInlineCursorPriority);
  } else {
    canvas.style.removeProperty("cursor");
  }
  registry.active = false;
  registry.activeKey = null;
  registry.previousInlineCursor = "";
  registry.previousInlineCursorPriority = "";
  });
}

/// Synchronous so the page is back on its own cursor before teardown continues.
void DestroyBrowserCursorRegistry() {
  MAIN_THREAD_EM_ASM({
  const registry = Module["__donnerBrowserCursorRegistry"];
  if (!registry) {
    return;
  }

  const canvas = document.getElementById("canvas");
  if (registry.active && canvas) {
    if (registry.previousInlineCursor) {
      canvas.style.setProperty(
          "cursor", registry.previousInlineCursor, registry.previousInlineCursorPriority);
    } else {
      canvas.style.removeProperty("cursor");
    }
  }
  delete Module["__donnerBrowserCursorRegistry"];
  delete globalThis["__donnerBrowserCursorStats"];
  });
}
// clang-format on
#endif

bool ReplaceFirst(std::string* text, std::string_view needle, std::string_view replacement) {
  const std::size_t offset = text->find(needle);
  if (offset == std::string::npos) {
    return false;
  }

  text->replace(offset, needle.size(), replacement);
  return true;
}

std::size_t CornerIndex(SelectionTransformCorner corner) {
  switch (corner) {
    case SelectionTransformCorner::TopLeft: return 0;
    case SelectionTransformCorner::TopRight: return 1;
    case SelectionTransformCorner::BottomRight: return 2;
    case SelectionTransformCorner::BottomLeft: return 3;
  }
  return 0;
}

/// The pen nib variant for @p cursor, or nullopt when @p cursor is not a pen nib.
std::optional<PenCursorHint> PenCursorHintForCursor(EditorCursor cursor) {
  switch (cursor) {
    case EditorCursor::Pen: return PenCursorHint::Base;
    case EditorCursor::PenAdd: return PenCursorHint::Add;
    case EditorCursor::PenRemove: return PenCursorHint::Remove;
    case EditorCursor::PenClose: return PenCursorHint::Close;
    default: return std::nullopt;
  }
}

#ifndef __EMSCRIPTEN__
std::size_t PanCursorIndex(PanCursorKind kind) {
  switch (kind) {
    case PanCursorKind::OpenHand: return 0;
    case PanCursorKind::ClosedHand: return 1;
  }
  return 0;
}

std::size_t PenCursorIndex(PenCursorHint hint) {
  switch (hint) {
    case PenCursorHint::Base: return 0;
    case PenCursorHint::Add: return 1;
    case PenCursorHint::Remove: return 2;
    case PenCursorHint::Close: return 3;
  }
  return 0;
}
#endif

ResourceLease PenCursorSvgBytes(PenCursorHint hint) {
  switch (hint) {
    case PenCursorHint::Base: return embedded::kPenCursorSvg;
    case PenCursorHint::Add: return embedded::kPenAddCursorSvg;
    case PenCursorHint::Remove: return embedded::kPenRemoveCursorSvg;
    case PenCursorHint::Close: return embedded::kPenCloseCursorSvg;
  }
  return embedded::kPenCursorSvg;
}

double RotationDegreesForCorner(SelectionTransformCorner corner) {
  switch (corner) {
    case SelectionTransformCorner::TopLeft: return 0.0;
    case SelectionTransformCorner::TopRight: return 90.0;
    case SelectionTransformCorner::BottomRight: return 180.0;
    case SelectionTransformCorner::BottomLeft: return 270.0;
  }
  return 0.0;
}

std::string RotatedCursorSvg(ResourceLease bytes, SelectionTransformCorner corner) {
  std::string svg(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  // The cursor art is parsed as SVG, so its numbers must not follow the global locale.
  const std::string replacement =
      "rotate(" + detail::FormatNumberForSVG(RotationDegreesForCorner(corner)) + ",16,16)";
  ReplaceFirst(&svg, kRotationPlaceholder, replacement);
  return svg;
}

// Substitute the source SVG's declared 32px width/height for the 4x raster
// size, so Donner rasterizes the art at kCursorRasterSizePx before downsample.
void ApplyRasterSize(std::string* svg) {
  const std::string rasterSizeText = std::to_string(kCursorRasterSizePx);
  ReplaceFirst(svg, R"svg(width="32")svg", std::string("width=\"") + rasterSizeText + "\"");
  ReplaceFirst(svg, R"svg(height="32")svg", std::string("height=\"") + rasterSizeText + "\"");
}

// Raster-sized SVG for a fixed-orientation cursor.
std::string SizedCursorSvg(ResourceLease bytes) {
  std::string svg(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  ApplyRasterSize(&svg);
  return svg;
}

// Raster-sized SVG for a corner-oriented cursor: rewrites the
// `rotate(0,16,16)` placeholder on the glyph group to the corner's angle.
std::string SizedRotatedCursorSvg(ResourceLease bytes, SelectionTransformCorner corner) {
  std::string svg = RotatedCursorSvg(bytes, corner);
  ApplyRasterSize(&svg);
  return svg;
}

ResourceLease PanCursorSvgBytes(PanCursorKind kind) {
  switch (kind) {
    case PanCursorKind::OpenHand: return embedded::kPanCursorSvg;
    case PanCursorKind::ClosedHand: return embedded::kPanClosedCursorSvg;
  }
  return embedded::kPanCursorSvg;
}

}  // namespace

std::string EditorCursorSvg(EditorCursorVariant variant) {
  const auto [cursor, corner] = variant;
  if (cursor == EditorCursor::Text) {
    return std::string(kTextCursorSvg);
  }
  if (cursor == EditorCursor::Rotate) {
    return RotatedCursorSvg(embedded::kRotateCursorSvg, corner);
  }
  if (cursor == EditorCursor::Scale) {
    return RotatedCursorSvg(embedded::kScaleCursorSvg, corner);
  }
  if (cursor == EditorCursor::Select) {
    const ResourceLease bytes(embedded::kSelectCursorSvg);
    return std::string(bytes.text());
  }
  if (cursor == EditorCursor::DirectSelect) {
    const ResourceLease bytes(embedded::kDirectSelectCursorSvg);
    return std::string(bytes.text());
  }
  if (cursor == EditorCursor::PathModify) {
    const ResourceLease bytes(embedded::kPathModifyCursorSvg);
    return std::string(bytes.text());
  }
  if (cursor == EditorCursor::PanOpen || cursor == EditorCursor::PanClosed) {
    const auto bytes = PanCursorSvgBytes(
        cursor == EditorCursor::PanOpen ? PanCursorKind::OpenHand : PanCursorKind::ClosedHand);
    return std::string(bytes.text());
  }
  const auto bytes =
      PenCursorSvgBytes(static_cast<PenCursorHint>(int(cursor) - int(EditorCursor::Pen)));
  return std::string(bytes.text());
}

namespace {
#if defined(__EMSCRIPTEN__)
std::string_view ScaleCursorFallback(SelectionTransformCorner corner) {
  const bool diagonalDown = corner == SelectionTransformCorner::TopLeft ||
                            corner == SelectionTransformCorner::BottomRight;
  return diagonalDown ? "nwse-resize" : "nesw-resize";
}

bool UsesCrosshairFallback(EditorCursor cursor) {
  switch (cursor) {
    case EditorCursor::Pen:
    case EditorCursor::PenAdd:
    case EditorCursor::PenRemove:
    case EditorCursor::PenClose:
    case EditorCursor::PathModify: return true;
    default: return false;
  }
}

std::string_view BrowserCursorFallback(EditorCursor cursor, SelectionTransformCorner corner) {
  if (UsesCrosshairFallback(cursor)) {
    return "crosshair";
  }
  switch (cursor) {
    case EditorCursor::Select:
    case EditorCursor::DirectSelect: return "default";
    default: return "text";
    case EditorCursor::Rotate: return "all-scroll";
    case EditorCursor::Scale: return ScaleCursorFallback(corner);
    case EditorCursor::PanOpen: return "grab";
    case EditorCursor::PanClosed: return "grabbing";
  }
  return "default";
}

bool RegisterBrowserCursorVariant(EditorCursor cursor, SelectionTransformCorner corner) {
  const std::string svg = EditorCursorSvg({cursor, corner});
  const CursorHotspot hotspot = HotspotForCursor(cursor);
  const std::string_view fallback = BrowserCursorFallback(cursor, corner);
  return RegisterBrowserCursor(static_cast<int>(cursor), static_cast<int>(CornerIndex(corner)),
                               svg.data(), static_cast<int>(svg.size()), hotspot.x, hotspot.y,
                               fallback.data(), static_cast<int>(fallback.size()));
}

bool ApplyBrowserCursorVariant(EditorCursor cursor, SelectionTransformCorner corner) {
  ApplyBrowserCursor(static_cast<int>(cursor), static_cast<int>(CornerIndex(corner)));
  // The write is posted, so there is no style value to read back. Reporting
  // success on the strength of registration is equivalent: initialize() fails
  // the whole set unless every variant registered, and each caller has already
  // checked valid_, so the variant this asks for is always in the registry.
  return true;
}
#endif

bool IsValidAtlasRegion(const svg::RendererBitmap& bitmap, Vector2i originPx, int rasterScale) {
  if (bitmap.empty() || rasterScale <= 0 || originPx.x < 0 || originPx.y < 0) {
    return false;
  }
  const int tileSizePx = kCursorSizePx * rasterScale;
  return originPx.x + tileSizePx <= bitmap.dimensions.x &&
         originPx.y + tileSizePx <= bitmap.dimensions.y &&
         bitmap.rowBytes >= static_cast<std::size_t>(bitmap.dimensions.x) * 4u;
}

void SampleOutputCursorPixel(const svg::RendererBitmap& bitmap, Vector2i originPx, int rasterScale,
                             int x, int y, unsigned char* dst) {
  int premulR = 0;
  int premulG = 0;
  int premulB = 0;
  int alphaSum = 0;
  for (int dy = 0; dy < rasterScale; ++dy) {
    const int srcY = originPx.y + y * rasterScale + dy;
    const auto* srcRow = bitmap.pixels.data() + static_cast<std::size_t>(srcY) * bitmap.rowBytes;
    for (int dx = 0; dx < rasterScale; ++dx) {
      const int srcX = originPx.x + x * rasterScale + dx;
      const auto* src = srcRow + srcX * 4;
      const int alpha = src[3];
      alphaSum += alpha;
      if (bitmap.alphaType == svg::AlphaType::Premultiplied) {
        premulR += src[0];
        premulG += src[1];
        premulB += src[2];
      } else {
        premulR += (static_cast<int>(src[0]) * alpha + 127) / 255;
        premulG += (static_cast<int>(src[1]) * alpha + 127) / 255;
        premulB += (static_cast<int>(src[2]) * alpha + 127) / 255;
      }
    }
  }

  const int sourcePixelsPerOutputPixel = rasterScale * rasterScale;
  const int alpha = (alphaSum + sourcePixelsPerOutputPixel / 2) / sourcePixelsPerOutputPixel;
  if (alpha > 0) {
    const int avgPremulR = (premulR + sourcePixelsPerOutputPixel / 2) / sourcePixelsPerOutputPixel;
    const int avgPremulG = (premulG + sourcePixelsPerOutputPixel / 2) / sourcePixelsPerOutputPixel;
    const int avgPremulB = (premulB + sourcePixelsPerOutputPixel / 2) / sourcePixelsPerOutputPixel;
    dst[0] = static_cast<unsigned char>(std::clamp((avgPremulR * 255 + alpha / 2) / alpha, 0, 255));
    dst[1] = static_cast<unsigned char>(std::clamp((avgPremulG * 255 + alpha / 2) / alpha, 0, 255));
    dst[2] = static_cast<unsigned char>(std::clamp((avgPremulB * 255 + alpha / 2) / alpha, 0, 255));
  }
  dst[3] = static_cast<unsigned char>(std::clamp(alpha, 0, 255));
}

std::optional<std::vector<unsigned char>> DownsampleRegionToStraightAlphaTightRgba(
    const svg::RendererBitmap& bitmap, Vector2i originPx, int rasterScale) {
  if (!IsValidAtlasRegion(bitmap, originPx, rasterScale)) {
    return std::nullopt;
  }

  std::vector<unsigned char> result(kCursorSizePx * kCursorSizePx * 4u);
  for (int y = 0; y < kCursorSizePx; ++y) {
    for (int x = 0; x < kCursorSizePx; ++x) {
      const std::size_t dstOffset = (static_cast<std::size_t>(y) * kCursorSizePx + x) * 4u;
      SampleOutputCursorPixel(bitmap, originPx, rasterScale, x, y, result.data() + dstOffset);
    }
  }

  return result;
}

std::optional<std::vector<unsigned char>> DownsampleToStraightAlphaTightRgba(
    const svg::RendererBitmap& bitmap, int rasterScale) {
  if (bitmap.dimensions.x != kCursorSizePx * rasterScale ||
      bitmap.dimensions.y != kCursorSizePx * rasterScale) {
    return std::nullopt;
  }
  return DownsampleRegionToStraightAlphaTightRgba(bitmap, Vector2i::Zero(), rasterScale);
}

std::optional<RotateCursorImage> RenderImageFromSvg(
    std::string_view svgSource, std::shared_ptr<geode::GeodeDevice> geodeDevice) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parseResult = svg::parser::SVGParser::ParseSVG(svgSource, warnings);
  if (parseResult.hasError()) {
    return std::nullopt;
  }

  svg::SVGDocument document = std::move(parseResult.result());
  svg::Renderer renderer =
      geodeDevice ? CreateSerialRenderer(std::move(geodeDevice)) : CreateSerialRenderer();
  renderer.draw(document);
  svg::RendererBitmap bitmap = renderer.takeSnapshot();
  std::optional<std::vector<unsigned char>> rgba =
      DownsampleToStraightAlphaTightRgba(bitmap, kCursorRasterScale);
  if (!rgba.has_value()) {
    return std::nullopt;
  }

  return RotateCursorImage{
      .width = kCursorSizePx,
      .height = kCursorSizePx,
      .rgba = std::move(*rgba),
  };
}

}  // namespace

std::optional<RotateCursorImage> RenderRotateCursorImage(
    SelectionTransformCorner corner, std::shared_ptr<geode::GeodeDevice> geodeDevice) {
  return RenderImageFromSvg(SizedRotatedCursorSvg(embedded::kRotateCursorSvg, corner),
                            std::move(geodeDevice));
}

std::optional<RotateCursorImage> RenderScaleCursorImage(
    SelectionTransformCorner corner, std::shared_ptr<geode::GeodeDevice> geodeDevice) {
  return RenderImageFromSvg(SizedRotatedCursorSvg(embedded::kScaleCursorSvg, corner),
                            std::move(geodeDevice));
}

std::optional<RotateCursorImage> RenderSelectCursorImage(
    std::shared_ptr<geode::GeodeDevice> geodeDevice) {
  return RenderImageFromSvg(SizedCursorSvg(embedded::kSelectCursorSvg), std::move(geodeDevice));
}

std::optional<RotateCursorImage> RenderPathModifyCursorImage(
    std::shared_ptr<geode::GeodeDevice> geodeDevice) {
  return RenderImageFromSvg(SizedCursorSvg(embedded::kPathModifyCursorSvg), std::move(geodeDevice));
}

std::optional<RotateCursorImage> RenderPanCursorImage(
    PanCursorKind kind, std::shared_ptr<geode::GeodeDevice> geodeDevice) {
  return RenderImageFromSvg(SizedCursorSvg(PanCursorSvgBytes(kind)), std::move(geodeDevice));
}

std::optional<RotateCursorImage> RenderPenCursorImage(
    std::shared_ptr<geode::GeodeDevice> geodeDevice) {
  return RenderPenCursorImage(PenCursorHint::Base, std::move(geodeDevice));
}

std::optional<RotateCursorImage> RenderPenCursorImage(
    PenCursorHint hint, std::shared_ptr<geode::GeodeDevice> geodeDevice) {
  return RenderImageFromSvg(SizedCursorSvg(PenCursorSvgBytes(hint)), std::move(geodeDevice));
}

CursorHotspot HotspotForCursor(EditorCursor cursor) {
  switch (cursor) {
    case EditorCursor::Select:
    case EditorCursor::DirectSelect: return CursorHotspot{5, 4};
    case EditorCursor::Pen:
    case EditorCursor::PenAdd:
    case EditorCursor::PenRemove:
    case EditorCursor::PenClose: return CursorHotspot{4, 4};
    default: return CursorHotspot{16, 16};
    case EditorCursor::PathModify: return CursorHotspot{6, 6};
    case EditorCursor::PanOpen:
    case EditorCursor::PanClosed: return CursorHotspot{15, 15};
  }
  return CursorHotspot{0, 0};
}

bool CursorUsesCorner(EditorCursor cursor) {
  return cursor == EditorCursor::Rotate || cursor == EditorCursor::Scale;
}

std::optional<RotateCursorImage> RenderEditorCursorImage(
    EditorCursor cursor, SelectionTransformCorner corner,
    std::shared_ptr<geode::GeodeDevice> geodeDevice) {
  std::string source = EditorCursorSvg({cursor, corner});
  ApplyRasterSize(&source);
  return RenderImageFromSvg(source, std::move(geodeDevice));
}

RotateCursorSet::~RotateCursorSet() {
  destroy();
}

bool RotateCursorSet::initialize(GLFWwindow* window,
                                 std::shared_ptr<geode::GeodeDevice> geodeDevice) {
  destroy();
  window_ = window;
  if (window_ == nullptr) {
    return false;
  }

#ifdef __EMSCRIPTEN__
  (void)geodeDevice;
  for (EditorCursor cursor : kEditorCursors) {
    if (CursorUsesCorner(cursor)) {
      for (SelectionTransformCorner corner :
           {SelectionTransformCorner::TopLeft, SelectionTransformCorner::TopRight,
            SelectionTransformCorner::BottomRight, SelectionTransformCorner::BottomLeft}) {
        if (!RegisterBrowserCursorVariant(cursor, corner)) {
          destroy();
          return false;
        }
      }
    } else if (!RegisterBrowserCursorVariant(cursor, SelectionTransformCorner::TopLeft)) {
      destroy();
      return false;
    }
  }

  valid_ = true;
  return true;
#else
  struct NativeCursorSpec {
    std::string svg;
    int hotspotX = 0;
    int hotspotY = 0;
    GLFWcursor** slot = nullptr;
  };

  std::vector<NativeCursorSpec> specs;
  specs.reserve(16);

  const std::array<SelectionTransformCorner, 4> corners = {
      SelectionTransformCorner::TopLeft,
      SelectionTransformCorner::TopRight,
      SelectionTransformCorner::BottomRight,
      SelectionTransformCorner::BottomLeft,
  };
  for (SelectionTransformCorner corner : corners) {
    specs.push_back({SizedRotatedCursorSvg(embedded::kRotateCursorSvg, corner), kCursorHotspotPx,
                     kCursorHotspotPx, &rotateCursors_[CornerIndex(corner)]});
    specs.push_back({SizedRotatedCursorSvg(embedded::kScaleCursorSvg, corner), kCursorHotspotPx,
                     kCursorHotspotPx, &scaleCursors_[CornerIndex(corner)]});
  }
  for (PanCursorKind kind : {PanCursorKind::OpenHand, PanCursorKind::ClosedHand}) {
    specs.push_back({SizedCursorSvg(PanCursorSvgBytes(kind)), kPanCursorHotspotPx,
                     kPanCursorHotspotPx, &panCursors_[PanCursorIndex(kind)]});
  }
  for (PenCursorHint hint :
       {PenCursorHint::Base, PenCursorHint::Add, PenCursorHint::Remove, PenCursorHint::Close}) {
    specs.push_back({SizedCursorSvg(PenCursorSvgBytes(hint)), kPenCursorHotspotXPx,
                     kPenCursorHotspotYPx, &penCursors_[PenCursorIndex(hint)]});
  }
#if defined(__APPLE__)
  textCursor_ = glfwCreateStandardCursor(GLFW_IBEAM_CURSOR);
#else
  std::string textSource(kTextCursorSvg);
  ApplyRasterSize(&textSource);
  const CursorHotspot textHotspot = HotspotForCursor(EditorCursor::Text);
  specs.push_back({std::move(textSource), textHotspot.x, textHotspot.y, &textCursor_});
#endif
  const CursorHotspot selectHotspot = HotspotForCursor(EditorCursor::Select);
  const CursorHotspot pathModifyHotspot = HotspotForCursor(EditorCursor::PathModify);
  specs.push_back({SizedCursorSvg(embedded::kSelectCursorSvg), selectHotspot.x, selectHotspot.y,
                   &selectCursor_});
  specs.push_back({SizedCursorSvg(embedded::kDirectSelectCursorSvg), selectHotspot.x,
                   selectHotspot.y, &directSelectCursor_});
  specs.push_back({SizedCursorSvg(embedded::kPathModifyCursorSvg), pathModifyHotspot.x,
                   pathModifyHotspot.y, &pathModifyCursor_});

  // Batch all cursor SVGs into one atlas pass so startup pays a single GPU submission and readback.
  std::vector<svg::SVGDocument> documents;
  documents.reserve(specs.size());
  for (const NativeCursorSpec& spec : specs) {
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    auto parseResult = svg::parser::SVGParser::ParseSVG(spec.svg, warnings);
    if (parseResult.hasError()) {
      destroy();
      return false;
    }
    documents.push_back(std::move(parseResult.result()));
  }

  constexpr int kAtlasColumns = 4;
  const int atlasRows = (static_cast<int>(documents.size()) + kAtlasColumns - 1) / kAtlasColumns;
  std::vector<svg::AtlasDocumentPlacement> placements;
  placements.reserve(documents.size());
  for (std::size_t i = 0; i < documents.size(); ++i) {
    const int col = static_cast<int>(i) % kAtlasColumns;
    const int row = static_cast<int>(i) / kAtlasColumns;
    placements.push_back(svg::AtlasDocumentPlacement{
        .document = &documents[i],
        .originPx = Vector2i(col * kCursorRasterSizePx, row * kCursorRasterSizePx),
    });
  }

  svg::Renderer renderer =
      geodeDevice ? CreateSerialRenderer(std::move(geodeDevice)) : CreateSerialRenderer();
  const svg::RendererBitmap atlas = svg::RenderDocumentsToAtlasBitmap(
      renderer, placements,
      Vector2i(kAtlasColumns * kCursorRasterSizePx, atlasRows * kCursorRasterSizePx));
  if (atlas.empty()) {
    destroy();
    return false;
  }

  for (std::size_t i = 0; i < specs.size(); ++i) {
    std::optional<std::vector<unsigned char>> rgba =
        DownsampleRegionToStraightAlphaTightRgba(atlas, placements[i].originPx, kCursorRasterScale);
    if (!rgba.has_value()) {
      destroy();
      return false;
    }
    GLFWimage glfwImage{
        .width = kCursorSizePx,
        .height = kCursorSizePx,
        .pixels = rgba->data(),
    };
    GLFWcursor* cursor = glfwCreateCursor(&glfwImage, specs[i].hotspotX, specs[i].hotspotY);
    if (cursor == nullptr) {
      destroy();
      return false;
    }
    *specs[i].slot = cursor;
  }

  valid_ = true;
  return true;
#endif
}

bool RotateCursorSet::setRotateCursor(SelectionTransformCorner corner) {
  if (!valid_ || window_ == nullptr) {
    return false;
  }

#if defined(__EMSCRIPTEN__)
  if (!ApplyBrowserCursorVariant(EditorCursor::Rotate, corner)) {
    return false;
  }
#else
  GLFWcursor* cursor = rotateCursors_[CornerIndex(corner)];
  if (cursor == nullptr) {
    return false;
  }

  glfwSetCursor(window_, cursor);
#endif
  activeCursor_ = EditorCursorVariant{EditorCursor::Rotate, corner};
  return true;
}

bool RotateCursorSet::setScaleCursor(SelectionTransformCorner corner) {
  if (!valid_ || window_ == nullptr) {
    return false;
  }

#if defined(__EMSCRIPTEN__)
  if (!ApplyBrowserCursorVariant(EditorCursor::Scale, corner)) {
    return false;
  }
#else
  GLFWcursor* cursor = scaleCursors_[CornerIndex(corner)];
  if (cursor == nullptr) {
    return false;
  }

  glfwSetCursor(window_, cursor);
#endif
  activeCursor_ = EditorCursorVariant{EditorCursor::Scale, corner};
  return true;
}

bool RotateCursorSet::setSelectCursor(bool direct) {
  if (!valid_ || window_ == nullptr) {
    return false;
  }

#if defined(__EMSCRIPTEN__)
  if (!ApplyBrowserCursorVariant(direct ? EditorCursor::DirectSelect : EditorCursor::Select,
                                 SelectionTransformCorner::TopLeft)) {
    return false;
  }
#else
  GLFWcursor* cursor = direct ? directSelectCursor_ : selectCursor_;
  if (cursor == nullptr) {
    return false;
  }
  glfwSetCursor(window_, cursor);
#endif
  activeCursor_ = EditorCursorVariant{direct ? EditorCursor::DirectSelect : EditorCursor::Select};
  return true;
}

bool RotateCursorSet::setPathModifyCursor() {
  if (!valid_ || window_ == nullptr) {
    return false;
  }

#if defined(__EMSCRIPTEN__)
  if (!ApplyBrowserCursorVariant(EditorCursor::PathModify, SelectionTransformCorner::TopLeft)) {
    return false;
  }
#else
  if (pathModifyCursor_ == nullptr) {
    return false;
  }
  glfwSetCursor(window_, pathModifyCursor_);
#endif
  activeCursor_ = EditorCursorVariant{EditorCursor::PathModify};
  return true;
}

bool RotateCursorSet::setPanCursor(PanCursorKind kind) {
  if (!valid_ || window_ == nullptr) {
    return false;
  }

#if defined(__EMSCRIPTEN__)
  const EditorCursor cursorId =
      kind == PanCursorKind::OpenHand ? EditorCursor::PanOpen : EditorCursor::PanClosed;
  if (!ApplyBrowserCursorVariant(cursorId, SelectionTransformCorner::TopLeft)) {
    return false;
  }
#else
  GLFWcursor* cursor = panCursors_[PanCursorIndex(kind)];
  if (cursor == nullptr) {
    return false;
  }

  glfwSetCursor(window_, cursor);
#endif
  activeCursor_ = EditorCursorVariant{kind == PanCursorKind::OpenHand ? EditorCursor::PanOpen
                                                                      : EditorCursor::PanClosed};
  return true;
}

bool RotateCursorSet::setPenCursor() {
  return setPenCursor(PenCursorHint::Base);
}

bool RotateCursorSet::setPenCursor(PenCursorHint hint) {
  if (!valid_ || window_ == nullptr) {
    return false;
  }

  const EditorCursor cursorId = hint == PenCursorHint::Base     ? EditorCursor::Pen
                                : hint == PenCursorHint::Add    ? EditorCursor::PenAdd
                                : hint == PenCursorHint::Remove ? EditorCursor::PenRemove
                                                                : EditorCursor::PenClose;
#if defined(__EMSCRIPTEN__)
  if (!ApplyBrowserCursorVariant(cursorId, SelectionTransformCorner::TopLeft)) {
    return false;
  }
#else
  GLFWcursor* cursor = penCursors_[PenCursorIndex(hint)];
  if (cursor == nullptr) {
    return false;
  }

  glfwSetCursor(window_, cursor);
#endif
  activeCursor_ = EditorCursorVariant{cursorId};
  return true;
}

bool RotateCursorSet::setTextCursor() {
  if (!valid_ || window_ == nullptr) {
    return false;
  }
#if defined(__EMSCRIPTEN__)
  if (!ApplyBrowserCursorVariant(EditorCursor::Text, SelectionTransformCorner::TopLeft)) {
    return false;
  }
#else
  if (textCursor_ == nullptr) {
    return false;
  }
  glfwSetCursor(window_, textCursor_);
#endif
  activeCursor_ = EditorCursorVariant{EditorCursor::Text};
  return true;
}

bool RotateCursorSet::setCursor(EditorCursor cursor) {
  if (const std::optional<PenCursorHint> hint = PenCursorHintForCursor(cursor)) {
    return setPenCursor(*hint);
  }
  switch (cursor) {
    case EditorCursor::Select: return setSelectCursor(/*direct=*/false);
    case EditorCursor::DirectSelect: return setSelectCursor(/*direct=*/true);
    case EditorCursor::PathModify: return setPathModifyCursor();
    case EditorCursor::Text: return setTextCursor();
    default: return false;
  }
}

void RotateCursorSet::clearIfActive() {
  if (!activeCursor_ || window_ == nullptr) {
    return;
  }

#if defined(__EMSCRIPTEN__)
  ClearBrowserCursor();
#else
  glfwSetCursor(window_, nullptr);
#endif
  activeCursor_.reset();
}

void RotateCursorSet::destroy() {
  clearIfActive();
#if defined(__EMSCRIPTEN__)
  DestroyBrowserCursorRegistry();
#else
  const auto destroyOne = [](GLFWcursor*& cursor) {
    if (cursor != nullptr) {
      glfwDestroyCursor(cursor);
      cursor = nullptr;
    }
  };
  for (GLFWcursor*& cursor : rotateCursors_) {
    destroyOne(cursor);
  }
  for (GLFWcursor*& cursor : scaleCursors_) {
    destroyOne(cursor);
  }
  for (GLFWcursor*& cursor : panCursors_) {
    destroyOne(cursor);
  }
  for (GLFWcursor*& cursor : penCursors_) {
    destroyOne(cursor);
  }
  destroyOne(selectCursor_);
  destroyOne(directSelectCursor_);
  destroyOne(pathModifyCursor_);
  destroyOne(textCursor_);
#endif
  window_ = nullptr;
  valid_ = false;
}

}  // namespace donner::editor
