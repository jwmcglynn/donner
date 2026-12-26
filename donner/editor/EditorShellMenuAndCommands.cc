/// @file
/// Menu actions, global shortcuts, internal helpers, and animation preview for EditorShell.

#define IMGUI_DEFINE_MATH_OPERATORS
#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>

#include "donner/editor/EditorShell.h"
#if DONNER_THREADING_ENABLED
#include <future>
#endif
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <emscripten/threading.h>
#include <malloc.h>

#include "donner/editor/wasm/EditorTaskScheduler.h"
#endif

#include "GLFW/glfw3.h"
#include "donner/base/MemoryAttribution.h"
#include "donner/base/RcString.h"
#include "donner/base/StringUtils.h"
#include "donner/css/CSS.h"
#include "donner/css/parser/ColorParser.h"
#include "donner/css/parser/ValueParser.h"
#include "donner/editor/AttributeWriteback.h"
#include "donner/editor/CssSourceSyntax.h"
#include "donner/editor/DisclosureChevron.h"
#include "donner/editor/DocumentSave.h"
#include "donner/editor/DragCoalesce.h"
#include "donner/editor/EditorDockLayout.h"
#include "donner/editor/EditorFrameScheduling.h"
#include "donner/editor/EditorParseOptions.h"
#include "donner/editor/EditorSampleCatalog.h"
#include "donner/editor/EditorShellInternal.h"
#include "donner/editor/EditorShellPresentation.h"
#include "donner/editor/EditorSymbolGlyphs.h"
#include "donner/editor/EditorTheme.h"
#include "donner/editor/EmbeddedSvgIcon.h"
#include "donner/editor/ExternalUrlLauncher.h"
#include "donner/editor/FillStrokeWidget.h"
#include "donner/editor/FocusView.h"
#include "donner/editor/FrameMissTelemetry.h"
#include "donner/editor/ImGuiClipboard.h"
#include "donner/editor/ImGuiInternalIncludes.h"
#include "donner/editor/KeyboardShortcutPolicy.h"
#include "donner/editor/LockState.h"
#include "donner/editor/NativeWindowChrome.h"
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
#include "donner/editor/NativeMenuMac.h"
#endif
#include "donner/editor/PinchZoomPolicy.h"
#include "donner/editor/SelectionTransformHandles.h"
#include "donner/editor/SerialRenderer.h"
#include "donner/editor/SessionUiShapes.h"
#include "donner/editor/ShapeClipboardCommands.h"
#include "donner/editor/ShapeClipboardPayload.h"
#include "donner/editor/SourceSelection.h"
#include "donner/editor/SourceSync.h"
#include "donner/editor/StyleSourceAnnotations.h"
#include "donner/editor/TextToOutlines.h"
#include "donner/editor/ToolbarIconSet.h"
#include "donner/editor/TracyWrapper.h"
#include "donner/editor/UndoTimeline.h"
#include "donner/editor/ViewportSvgExport.h"
#include "donner/editor/WholeAppWorkerBridge.h"
#include "donner/editor/XmlAutocomplete.h"
#include "donner/editor/gui/EditorWindow.h"
#include "donner/editor/gui/UiTextureRegistration.h"
#ifndef __EMSCRIPTEN__
#include "donner/editor/repro/ReplayResourceBudget.h"
#include "donner/editor/repro/ReproFile.h"
#include "donner/editor/repro/ReproRecorder.h"
#endif
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGTSpanElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/SVGUseElement.h"
#include "donner/svg/internal/PresentedRootViewport.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/properties/PaintServer.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/renderer/RendererGeode.h"
#include "donner/svg/renderer/RendererInterface.h"
#include "donner/svg/renderer/geode/GeodeCheckerboardPipeline.h"
#include "donner/svg/renderer/geode/GeodeDevice.h"
#include "donner/svg/resources/FontManager.h"
#include "embed_resources/FiraCodeFont.h"
#include "embed_resources/RobotoFont.h"

namespace donner::editor {

namespace {

bool ShouldRequestOpenShortcut(bool allowed, bool anyPopupOpen, bool command, bool shift,
                               bool keyPressed) {
  return allowed && !anyPopupOpen && command && !shift && keyPressed;
}

bool ShouldRequestSaveShortcut(bool allowed, bool anyPopupOpen, bool command, bool keyPressed) {
  return allowed && !anyPopupOpen && command && keyPressed;
}

}  // namespace

namespace internal {

bool DeferSourceFocusWhileAwaitingEdits(TextEditor& textEditor, bool focusEnabled) {
  if (!focusEnabled) {
    textEditor.clearFocusPartition();
  }
  return focusEnabled;
}

std::string PaintServerForDiagnostics(const svg::PaintServer& paint) {
  std::ostringstream stream;
  stream << paint;
  return stream.str();
}

std::string EscapeXmlText(std::string_view text) {
  std::string escaped;
  escaped.reserve(text.size());
  for (char c : text) {
    switch (c) {
      case '&': escaped += "&amp;"; break;
      case '<': escaped += "&lt;"; break;
      case '>': escaped += "&gt;"; break;
      case '"': escaped += "&quot;"; break;
      case '\'': escaped += "&apos;"; break;
      default: escaped.push_back(c); break;
    }
  }
  return escaped;
}

std::string FontPreviewSvg(std::string_view family) {
  const std::string escaped = EscapeXmlText(family);
  return "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 196 24\">"
         "<text x=\"1\" y=\"18\" font-family=\"" +
         escaped + "\" font-size=\"16\" fill=\"#fff\">" + escaped + "</text></svg>";
}

std::uint64_t FontPreviewKey(std::string_view family) {
  std::uint64_t hash = 14695981039346656037ULL;
  for (unsigned char c : family) {
    hash ^= static_cast<unsigned char>(StringUtils::ToLowerAscii(static_cast<char>(c)));
    hash *= 1099511628211ULL;
  }
  return hash;
}

std::string PersistentFontIdentity(const svg::FontFaceAvailability& availability) {
  if (availability.contentId.empty()) {
    return {};
  }
  return availability.contentId + ":" + std::to_string(availability.contentGeneration);
}

bool ResourceDiagnosticsEnabled() {
  return std::getenv("DONNER_EDITOR_RESOURCE_LOG") != nullptr;
}

bool FrameMissTelemetryEnabled() {
  const char* value = std::getenv("DONNER_EDITOR_FRAME_MISS_LOG");
  if (value == nullptr) {
    return ResourceDiagnosticsEnabled();
  }

  const std::string_view valueView(value);
  return valueView != "0" && valueView != "false";
}

bool FrameMissTelemetryTargetIsStderr(std::string_view target) {
  return target.empty() || target == "1" || target == "true" || target == "stderr";
}

std::uint64_t MegabytesRoundedUp(std::uint64_t bytes) {
  constexpr std::uint64_t kBytesPerMiB = 1024u * 1024u;
  return (bytes + kBytesPerMiB - 1u) / kBytesPerMiB;
}

FrameMemorySample MemorySampleFromPresentationResources(
    const PresentationResourceStats& resources) {
  return FrameMemorySample{
      .activeTileBytes = resources.activeTileBytes,
      .overviewTileBytes = resources.overviewTileBytes,
      .retiredBytes = resources.pendingRetiredBytes + resources.agedRetiredBytes,
      .totalTrackedBytes = resources.totalTrackedBytes,
      .peakTrackedBytes = resources.peakTrackedBytes,
      .wgpuLifetimeTextureCreates = resources.wgpuLifetimeTextureCreates,
      .wgpuLifetimeBufferCreates = resources.wgpuLifetimeBufferCreates,
  };
}

FrameMissResourceTelemetry FrameMissTelemetryFromPresentationResources(
    const PresentationResourceStats& resources) {
  return FrameMissResourceTelemetry{
      .activeTileBytes = resources.activeTileBytes,
      .overviewTileBytes = resources.overviewTileBytes,
      .retiredBytes = resources.pendingRetiredBytes + resources.agedRetiredBytes,
      .totalTrackedBytes = resources.totalTrackedBytes,
      .peakTrackedBytes = resources.peakTrackedBytes,
      .wgpuLifetimeTextureCreates = resources.wgpuLifetimeTextureCreates,
      .wgpuLifetimeBufferCreates = resources.wgpuLifetimeBufferCreates,
  };
}

PenCursorHint PenCursorHintForIntent(PenHoverIntent intent) {
  switch (intent) {
    case PenHoverIntent::ClosePath: return PenCursorHint::Close;
    case PenHoverIntent::InsertAnchor: return PenCursorHint::Add;
    case PenHoverIntent::DragAnchor:
    case PenHoverIntent::PlaceAnchor: break;
  }
  return PenCursorHint::Base;
}

ImGuiMouseCursor CursorForTransformHandleIntent(const SelectionTransformHandleIntent& intent) {
  if (intent.kind == SelectionTransformHandleKind::Rotate) {
    return ImGuiMouseCursor_ResizeAll;
  }

  if (intent.kind != SelectionTransformHandleKind::Resize) {
    return ImGuiMouseCursor_Arrow;
  }

  switch (intent.corner) {
    case SelectionTransformCorner::TopLeft:
    case SelectionTransformCorner::BottomRight: return ImGuiMouseCursor_ResizeNWSE;
    case SelectionTransformCorner::TopRight:
    case SelectionTransformCorner::BottomLeft: return ImGuiMouseCursor_ResizeNESW;
  }
  return ImGuiMouseCursor_ResizeAll;
}

void SetImGuiOsCursorManagementEnabled(bool enabled) {
  ImGuiIO& io = ImGui::GetIO();
  if (enabled) {
    io.ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange;
  } else {
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
  }
}

bool ContainsScreenPoint(const Box2d& rect, const ImVec2& point) {
  return point.x >= rect.topLeft.x && point.x <= rect.bottomRight.x && point.y >= rect.topLeft.y &&
         point.y <= rect.bottomRight.y;
}

std::optional<Box2d> TextFormatBarScreenRect(const ImVec2& paneOrigin, const ImVec2& contentRegion,
                                             const Box2d& toolPaletteRect, bool visible,
                                             float barHeight) {
  if (!visible) {
    return std::nullopt;
  }

  constexpr float kHorizontalInset = 8.0f;
  const float maxWidth = std::max(0.0f, contentRegion.x - 2.0f * kHorizontalInset);
  const float barWidth = std::min(TextFormatBarPresenter::PreferredWidth(), maxWidth);
  if (barWidth <= 0.0f || barHeight <= 0.0f) {
    return std::nullopt;
  }

  const float idealX =
      static_cast<float>((toolPaletteRect.topLeft.x + toolPaletteRect.bottomRight.x) * 0.5) -
      barWidth * 0.5f;
  const float minX = paneOrigin.x + kHorizontalInset;
  const float maxX = paneOrigin.x + contentRegion.x - kHorizontalInset - barWidth;
  const float barX = std::clamp(idealX, minX, std::max(minX, maxX));
  const float barY = static_cast<float>(toolPaletteRect.bottomRight.y) + 8.0f;
  return Box2d::FromXYWH(barX, barY, barWidth, barHeight);
}

std::string CompactElementId(const svg::SVGElement& element) {
  std::string name = element.id().str();
  if (name.size() > 40) {
    std::size_t limit = 40;
    while ((static_cast<unsigned char>(name[limit]) & 0xc0) == 0x80) {
      --limit;
    }
    name.resize(limit);
    name += "...";
  }
  return name;
}

IsolationTrail EditingScopeTrail(const EditorApp& app) {
  if (!app.editingScope()) {
    return {};
  }
  const auto& scope = *app.editingScope();
  auto name = CompactElementId(scope);
  if (app.editingUseDefinition()) {
    const auto instance = CompactElementId(*app.focusedUse());
    return {instance.empty() ? "Instance" : "Instance " + instance,
            name.empty() ? "Definition" : "Definition " + name};
  }
  const auto parent = scope.parentElement();
  std::string context = parent ? CompactElementId(*parent) : "";
  if (context.empty()) {
    context = parent && parent->tryType() == svg::ElementType::G ? "Group" : "Artwork";
  }
  return {std::move(context), name.empty() ? "Group" : std::move(name)};
}

std::optional<Box2d> EditingScopeBreadcrumbScreenRect(const ImVec2& paneOrigin,
                                                      const Box2d& toolPaletteRect,
                                                      const IsolationTrail& trail,
                                                      double paneWidth) {
  if (trail.subject.empty()) {
    return std::nullopt;
  }
  const float labelsWidth =
      ImGui::CalcTextSize(trail.context.c_str()).x + ImGui::CalcTextSize(trail.subject.c_str()).x;
  const float width =
      std::min(labelsWidth + 82.0f, std::max(1.0f, static_cast<float>(paneWidth) - 24.0f));
  const float height = ImGui::GetFrameHeight() + 6.0f;
  const float x = paneOrigin.x + 12.0f;
  float y = paneOrigin.y + kToolPaletteTopInset;
  if (x + width + 8.0f > toolPaletteRect.topLeft.x) {
    y = static_cast<float>(toolPaletteRect.bottomRight.y) + 8.0f;
  }
  return Box2d::FromXYWH(x, y, width, height);
}

bool CanvasChromeCapturesInput(const ImVec2& point, const std::optional<Box2d>& referenceChipRect,
                               const Box2d& toolPaletteRect,
                               const std::optional<Box2d>& textFormatBarRect,
                               const std::optional<Box2d>& editingScopeBreadcrumbRect,
                               const Box2d& canvasZoomControlRect,
                               const std::optional<Box2d>& compactPanelRect) {
  return (referenceChipRect.has_value() && ContainsScreenPoint(*referenceChipRect, point)) ||
         ContainsScreenPoint(toolPaletteRect, point) ||
         (textFormatBarRect.has_value() && ContainsScreenPoint(*textFormatBarRect, point)) ||
         (editingScopeBreadcrumbRect.has_value() &&
          ContainsScreenPoint(*editingScopeBreadcrumbRect, point)) ||
         ContainsScreenPoint(canvasZoomControlRect, point) ||
         (compactPanelRect.has_value() && ContainsScreenPoint(*compactPanelRect, point));
}

bool CanvasScrollbarsCaptureInput(bool scrollbarsVisible, const ViewportState& viewport,
                                  const Vector2d& screenPoint) noexcept {
  return scrollbarsVisible && CanvasScrollbarsContain(viewport, screenPoint);
}

bool GroupOperationCanDispatch(bool rendererBusy,
                               const GroupOperationAvailability& availability) noexcept {
  return !rendererBusy && availability.canApply;
}

bool PendingDocumentReplacementCanProcess(bool hasPendingRequest, bool documentWriteAvailable,
                                          bool hasPendingMutations) noexcept {
  return hasPendingRequest && documentWriteAvailable && !hasPendingMutations;
}

std::string ToolTooltipText(ToolId tool) {
  const ToolDescriptor& descriptor = DescriptorForTool(tool);
  return std::string(descriptor.displayName) + " (" + descriptor.shortcut + ")";
}

/// The ImGui key for a tool shortcut, which `ToolDescriptor.h` limits to A to Z and the keys in
/// `kToolShortcutPunctuation`.
ImGuiKey ToolShortcutKey(char shortcut) {
  return shortcut == '\\' ? ImGuiKey_Backslash
                          : static_cast<ImGuiKey>(ImGuiKey_A + (shortcut - 'A'));
}

float ColorChannelToFloat(std::uint8_t value) {
  return static_cast<float>(value) / 255.0f;
}

ImVec4 ColorToImVec4(const css::RGBA& color) {
  return ImVec4(ColorChannelToFloat(color.r), ColorChannelToFloat(color.g),
                ColorChannelToFloat(color.b), ColorChannelToFloat(color.a));
}

css::RGBA ColorFromPicker(const float color[4]) {
  const auto channel = [](float value) {
    return static_cast<std::uint8_t>(
        std::clamp(static_cast<int>(std::lround(value * 255.0f)), 0, 255));
  };
  return css::RGBA(channel(color[0]), channel(color[1]), channel(color[2]), channel(color[3]));
}

std::string ColorToSvgAttribute(const css::RGBA& color) {
  return color.toHexString();
}

std::optional<css::RGBA> ParseColorAttribute(std::string_view value) {
  const std::optional<css::Color> color = ParseAuthoredColor(value);
  if (!color.has_value()) {
    return std::nullopt;
  }
  return color->isCurrentColor() ? css::RGBA::RGB(0, 0, 0) : color->asRGBA();
}

css::RGBA CurrentColorForElement(const svg::SVGElement& element) {
  return element.getComputedStyle().resolveColor(css::Color(css::Color::CurrentColor()));
}

css::RGBA PaintServerFallbackColor() {
  return css::RGBA::RGB(74, 89, 112);
}

ToolbarPaintSlotState ToolbarPaintSlotStateForActiveAttribute(std::string_view value) {
  ToolbarPaintSlotState state;
  if (value == "none") {
    return state;
  }

  state.isNone = false;
  const std::optional<css::RGBA> parsedColor = ParseColorAttribute(value);
  state.color = parsedColor.value_or(PaintServerFallbackColor());
  state.isCustom = !parsedColor.has_value();
  if (state.isCustom) {
    state.customLabel = std::string(value);
  }
  return state;
}

std::optional<SourceByteRange> ResolveReferenceSourceRange(svg::SVGDocument& document,
                                                           std::string_view source,
                                                           const svg::Reference& reference) {
  if (reference.isExternal()) {
    return std::nullopt;
  }

  return document.withReadAccess(
      [source, &reference](svg::DocumentReadAccess& access) -> std::optional<SourceByteRange> {
        const std::optional<svg::ResolvedReference> resolved = reference.resolve(access.registry());
        if (!resolved.has_value() || !resolved->valid()) {
          return std::nullopt;
        }

        return EntitySourceByteRange(resolved->handle, source);
      });
}

ToolbarPaintReferenceState ToolbarPaintReferenceStateFor(svg::SVGDocument* document,
                                                         std::optional<std::string_view> source,
                                                         const svg::Reference& reference) {
  ToolbarPaintReferenceState state;
  state.href = std::string(std::string_view(reference.href));
  state.external = reference.isExternal();

  if (document != nullptr && source.has_value() && !state.external) {
    state.sourceRange = ResolveReferenceSourceRange(*document, *source, reference);
  }

  return state;
}

ToolbarPaintSlotState ToolbarPaintSlotStateForPaintServer(const svg::PaintServer& paint,
                                                          const css::RGBA& currentColor,
                                                          svg::SVGDocument* document,
                                                          std::optional<std::string_view> source) {
  ToolbarPaintSlotState state;
  state.color = PaintServerFallbackColor();

  if (paint.is<svg::PaintServer::None>()) {
    state.isNone = true;
    return state;
  }

  if (paint.is<svg::PaintServer::Solid>()) {
    state.isNone = false;
    state.color = paint.get<svg::PaintServer::Solid>().color.resolve(currentColor, 1.0f);
    return state;
  }

  if (paint.is<svg::PaintServer::ElementReference>()) {
    const auto& ref = paint.get<svg::PaintServer::ElementReference>();
    state.isNone = false;
    state.isCustom = true;
    state.reference = ToolbarPaintReferenceStateFor(document, source, ref.reference);
    state.reference->fallback = ref.fallback;
    if (ref.fallback.has_value()) {
      state.color = ref.fallback->resolve(currentColor, 1.0f);
    }
    return state;
  }

  state.isNone = false;
  state.isCustom = true;
  state.customLabel = paint.is<svg::PaintServer::ContextFill>() ? "context-fill" : "context-stroke";
  return state;
}

/// Solid or fallback color of \p paint, unless it is `currentColor`.
std::optional<css::Color> LiteralPaintColor(const svg::PaintServer& paint) {
  std::optional<css::Color> color;
  if (paint.is<svg::PaintServer::Solid>()) {
    color = paint.get<svg::PaintServer::Solid>().color;
  } else if (paint.is<svg::PaintServer::ElementReference>()) {
    color = paint.get<svg::PaintServer::ElementReference>().fallback;
  }
  return color && !color->isCurrentColor() ? color : std::nullopt;
}

/// Returns the text of the color at the end of \p values if it is \p color. A paint is either a
/// color or a reference followed by its fallback color.
std::optional<std::string> TrailingColorText(std::span<const css::ComponentValue> values,
                                             const css::Color& color) {
  while (!values.empty() && values.back().isToken<css::Token::Whitespace>()) {
    values = values.first(values.size() - 1);
  }
  if (values.empty()) {
    return std::nullopt;
  }
  // The text is rebuilt from tokens without comments, which can join two numbers into one. Only
  // text that still parses as the same color is usable.
  std::string text = values.back().toCssText();
  const auto parsed = css::parser::ColorParser::ParseString(text);
  if (!parsed.hasResult() || parsed.result() != color) {
    return std::nullopt;
  }
  return text;
}

/// Returns \p color as \p element declares it. An authored color such as `oklch()` can lie outside
/// sRGB, so its text must be kept to move the paint without changing it.
std::optional<std::string> AuthoredColorText(const svg::SVGElement& element,
                                             std::string_view attrName, const css::Color& color) {
  std::optional<std::string> text;
  if (const std::optional<RcString> style = element.getAttribute("style")) {
    for (const css::Declaration& declaration :
         css::CSS::ParseStyleAttribute(std::string_view(*style))) {
      if (declaration.name.equalsLowercase(attrName)) {
        text = TrailingColorText(declaration.values, color);
      }
    }
  }
  if (!text) {
    if (const std::optional<RcString> attribute =
            element.getAttribute(xml::XMLQualifiedNameRef(attrName))) {
      text = TrailingColorText(css::parser::ValueParser::Parse(*attribute), color);
    }
  }
  return text;
}

ToolbarPaintSlotState ToolbarPaintSlotStateForElement(const svg::SVGElement& element,
                                                      std::string_view attrName,
                                                      svg::SVGDocument* document,
                                                      std::optional<std::string_view> source) {
  const auto& style = element.getComputedStyle();
  const svg::PaintServer paint =
      attrName == "fill" ? style.fill.get().value() : style.stroke.get().value();
  ToolbarPaintSlotState state =
      ToolbarPaintSlotStateForPaintServer(paint, CurrentColorForElement(element), document, source);

  if (const std::optional<css::Color> color = LiteralPaintColor(paint)) {
    state.authoredColor = element.withReadAccess(
        [&element, attrName, &color](svg::DocumentReadAccess&, EntityHandle) {
          return AuthoredColorText(element, attrName, *color);
        });
  }

  if (state.isCustom || !state.isNone) {
    return state;
  }

  const std::optional<RcString> attribute =
      element.withReadAccess([&element, attrName](svg::DocumentReadAccess&, EntityHandle) {
        return element.getAttribute(xml::XMLQualifiedNameRef(attrName));
      });
  if (attribute.has_value() && std::string_view(*attribute) != "none") {
    state = ToolbarPaintSlotStateForActiveAttribute(std::string_view(*attribute));
  }
  return state;
}

ToolbarPaintState ToolbarPaintStateForActivePaint(const ActivePaintStyle& paintStyle) {
  ToolbarPaintState state;
  state.fill = ToolbarPaintSlotStateForActiveAttribute(paintStyle.fill);
  state.stroke = ToolbarPaintSlotStateForActiveAttribute(paintStyle.stroke);
  return state;
}

void OverridePaintStateFromElement(ToolbarPaintState* state, const svg::SVGElement& element,
                                   svg::SVGDocument* document,
                                   std::optional<std::string_view> source) {
  state->fill = ToolbarPaintSlotStateForElement(element, "fill", document, source);
  state->stroke = ToolbarPaintSlotStateForElement(element, "stroke", document, source);
}

ToolbarPaintState ToolbarPaintStateForApp(EditorApp& app, std::optional<std::string_view> source) {
  ToolbarPaintState state = ToolbarPaintStateForActivePaint(app.activePaintStyle());
  if (app.hasSelection()) {
    OverridePaintStateFromElement(&state, app.selectedElements().front(),
                                  app.hasDocument() ? &app.document().document() : nullptr, source);
  }
  return state;
}

std::string PaintChipLabel(std::string_view prefix, const ToolbarPaintSlotState& state) {
  std::string value = state.reference.has_value() ? state.reference->href : state.customLabel;
  if (value.empty()) {
    value = "custom";
  }
  constexpr std::size_t kMaxValueLength = 12;
  if (value.size() > kMaxValueLength) {
    value = value.substr(0, kMaxValueLength - 3) + "...";
  }
  return std::string(prefix) + " " + value;
}

std::string SelectionSizeChipLabel(const Box2d& screenBounds) {
  const int width = std::max(0, static_cast<int>(std::lround(std::abs(screenBounds.width()))));
  const int height = std::max(0, static_cast<int>(std::lround(std::abs(screenBounds.height()))));
  return std::to_string(width) + " x " + std::to_string(height);
}

std::string SelectionPositionChipLabel(const Box2d& documentBounds) {
  const int x = static_cast<int>(std::lround(documentBounds.topLeft.x));
  const int y = static_cast<int>(std::lround(documentBounds.topLeft.y));
  return "(" + std::to_string(x) + ", " + std::to_string(y) + ")";
}

std::string SelectionAngleChipLabel(const Transform2d& documentFromStartDocument) {
  double degrees =
      std::atan2(documentFromStartDocument.data[1], documentFromStartDocument.data[0]) *
      kRadiansToDegrees;
  while (degrees <= -180.0) {
    degrees += 360.0;
  }
  while (degrees > 180.0) {
    degrees -= 360.0;
  }
  return std::to_string(static_cast<int>(std::lround(degrees))) + " deg";
}

float SelectionSizeChipFontSize() {
  return std::max(kSelectionSizeChipMinFontSize,
                  ImGui::GetFontSize() - kSelectionSizeChipFontStepDown);
}

ImFont* SelectionSizeChipFont(ImFont* uiFontBold) {
  return uiFontBold != nullptr ? uiFontBold : ImGui::GetFont();
}

ImVec2 SelectionSizeChipTextSize(std::string_view label, ImFont* font) {
  return font->CalcTextSizeA(SelectionSizeChipFontSize(), FLT_MAX, -1.0f, label.data(),
                             label.data() + label.size());
}

Box2d TransformDocumentBox(const Box2d& box, const Transform2d& documentFromBoundsDocument) {
  const std::array<Vector2d, 4> corners{
      box.topLeft,
      Vector2d(box.bottomRight.x, box.topLeft.y),
      box.bottomRight,
      Vector2d(box.topLeft.x, box.bottomRight.y),
  };

  Box2d transformed = Box2d::CreateEmpty(documentFromBoundsDocument.transformPosition(corners[0]));
  for (const Vector2d& corner : corners) {
    transformed.addPoint(documentFromBoundsDocument.transformPosition(corner));
  }
  return transformed;
}

float ClampSourcePaneWidthForWindow(float requestedWidth, float windowWidth) {
  const float sourcePaneUpperBound = std::max(
      0.0f, std::min(kMaxSourcePaneWidth, windowWidth - kMinRightPaneWidth - kMinRightPaneWidth));
  const float sourcePaneLowerBound = std::min(kMinSourcePaneWidth, sourcePaneUpperBound);
  return std::clamp(requestedWidth, sourcePaneLowerBound, sourcePaneUpperBound);
}

std::string ReferenceHighlightChipLabel(const ReferenceHighlightSummary& summary) {
  std::vector<std::string> parts;
  if (!summary.referencedElements.empty()) {
    parts.push_back("-> " + std::to_string(summary.referencedElements.size()));
  }
  if (!summary.referencingElements.empty()) {
    parts.push_back("<- " + std::to_string(summary.referencingElements.size()));
  }

  std::string label;
  for (std::size_t i = 0; i < parts.size(); ++i) {
    if (i != 0) {
      label += "  ";
    }
    label += parts[i];
  }
  return label;
}

float ReferenceHighlightChipFontSize() {
  return std::max(kReferenceChipMinFontSize, ImGui::GetFontSize());
}

ImVec2 ReferenceHighlightChipTextSize(std::string_view label) {
  ImFont* font = ImGui::GetFont();
  return font->CalcTextSizeA(ReferenceHighlightChipFontSize(), FLT_MAX, -1.0f, label.data(),
                             label.data() + label.size());
}

void AddUniqueElements(std::vector<svg::SVGElement>* target,
                       std::span<const svg::SVGElement> elements) {
  for (const svg::SVGElement& element : elements) {
    if (std::ranges::find(*target, element) == target->end()) {
      target->push_back(element);
    }
  }
}

bool ContainsElement(std::span<const svg::SVGElement> elements, const svg::SVGElement& element) {
  return std::ranges::find(elements, element) != elements.end();
}

std::string ElementContextMenuLabel(const svg::SVGElement& element) {
  return element.withReadAccess([&element](svg::DocumentReadAccess&, EntityHandle) {
    const std::string tagName(element.tagName().name);
    std::string label = "<";
    label.append(tagName);
    label.push_back('>');

    const RcString id = element.id();
    const std::string_view idSv = id;
    if (!idSv.empty()) {
      label.push_back(' ');
      label.push_back('#');
      label.append(idSv.data(), idSv.size());
    }

    return label;
  });
}

std::optional<std::string> LoadFile(const std::string& filename) {
  std::ifstream file(filename, std::ios::binary);
  if (!file) {
    return std::nullopt;
  }

  file.seekg(0, std::ios::end);
  const std::streamsize length = file.tellg();
  if (length < 0 ||
      static_cast<uint64_t>(length) > svg::parser::SVGParser::kDefaultMaximumInputSize) {
    return std::nullopt;
  }

  std::string result(static_cast<size_t>(length), '\0');
  file.seekg(0, std::ios::beg);
  file.read(result.data(), length);
  if (file.bad() || file.gcount() != length) {
    return std::nullopt;
  }
  return result;
}

std::string InitialDocumentSyncSource(const EditorShellOptions& options) {
  if (options.initialSource.has_value()) {
    return *options.initialSource;
  }
  return LoadFile(options.svgPath).value_or("");
}

std::string CanonicalizeForTextEditor(std::string_view source) {
  std::string result(source);
  if (!result.empty() && result.back() == '\n') {
    result.pop_back();
  }
  return result;
}

std::size_t FirstSourceContentOffset(std::string_view source, std::size_t lineStart) {
  std::size_t offset = std::min(lineStart, source.size());
  while (offset < source.size() && source[offset] != '\n' && source[offset] != '\r' &&
         StringUtils::IsAsciiWhitespace(source[offset])) {
    ++offset;
  }
  return offset;
}

Box2d ResolveDocumentViewBoxWithAccess(svg::SVGDocument& document) {
  // The stage shows what the frame shows, so an animated viewBox or root size applies. A
  // zero-size viewBox disables rendering, so ignore it here to keep an artboard to edit on.
  if (const std::optional<Box2d> viewBox = svg::internal::PresentedRootViewBox(document);
      viewBox && !viewBox->isEmpty()) {
    return *viewBox;
  }
  // SPEC: SVG 2 sections 8.4 and 8.12 establish user units at the viewport origin and derive
  // intrinsic dimensions from absolute root sizes. When available, use those sizes: feeding the
  // committed raster size back as document geometry multiplies it by zoom and DPR on each commit.
  if (const std::optional<Vector2d> size = svg::internal::PresentedRootSize(document).sizePx) {
    return Box2d::FromXYWH(0.0, 0.0, size->x, size->y);
  }
  // INVARIANT: Fall back to the raster canvas only when the root cannot supply a size.
  const Vector2i intrinsic = document.canvasSize();
  if (intrinsic.x > 0 && intrinsic.y > 0) {
    return Box2d::FromXYWH(0.0, 0.0, static_cast<double>(intrinsic.x),
                           static_cast<double>(intrinsic.y));
  }
  return Box2d::FromXYWH(0.0, 0.0, 1.0, 1.0);
}

Box2d ResolveDocumentViewBox(svg::SVGDocument& document) {
  svg::DocumentReadAccess access = document.readAccess();
  return ResolveDocumentViewBoxWithAccess(document);
}

std::optional<Box2d> ResolveDocumentViewBoxForFrame(svg::SVGDocument& document, bool rendererBusy) {
  if (rendererBusy) {
    // INVARIANT: Keep the last viewport geometry while the worker owns the document. Acquiring
    // read access here could block the UI while the worker needs it for GPU progress.
    return std::nullopt;
  }
  return ResolveDocumentViewBox(document);
}

}  // namespace internal

using namespace internal;

void EditorShell::applySessionRecordingToolbarAction(const MenuBarActions& menuActions) {
  if (menuActions.openSessionRecording) {
    openSessionRecordingToolbar();
  }
}

void EditorShell::openSessionRecordingToolbar() {
  sessionRecordingToolbarOpen_ = true;
  window_.wakeEventLoop();
}

void EditorShell::applyOverlayStateChanges(bool compositorTileOverlayBefore,
                                           bool geometryDebugOverlayBefore) {
  if (geometryDebugOverlay_ != geometryDebugOverlayBefore) {
    renderCoordinator_.renderWorker().setGeometryDebugOverlayEnabled(geometryDebugOverlay_);
    // INVARIANT: Geometry debug repaints the same document version. The refreshed full-canvas tile
    // can reuse its cache key, so old uploads would hide the change.
    textures_.resetComposited();
    renderCoordinator_.requestPresentationRefresh();
    requestRenderAtEndOfFrame_ = true;
  }
  if (compositorTileOverlay_ && compositorTileOverlay_ != compositorTileOverlayBefore) {
    // INVARIANT: The first direct frame can precede deferred tile metadata. Request another frame
    // so the compositor overlay can draw once that metadata exists.
    renderCoordinator_.requestPresentationRefresh();
    requestRenderAtEndOfFrame_ = true;
  }
  if (compositorTileOverlay_ != compositorTileOverlayBefore ||
      geometryDebugOverlay_ != geometryDebugOverlayBefore) {
    window_.wakeEventLoop();
  }
}

void EditorShell::handleFileShortcuts(bool anyPopupOpen, bool cmd, bool shift) {
  if (anyPopupOpen || !cmd) {
    return;
  }

  if (!shift && ImGui::IsKeyPressed(ImGuiKey_N, /*repeat=*/false)) {
    cancelSampleThumbnailGeneration();
    cancelPendingSampleLoad();
    requestNewDocument();
  }

  if (ShouldRequestOpenShortcut(options_.allowFileSystemActions, anyPopupOpen, cmd, shift,
                                ImGui::IsKeyPressed(ImGuiKey_O, /*repeat=*/false))) {
    dialogPresenter_.requestOpenFile(app_.currentFilePath());
  }

  if (!shift && ImGui::IsKeyPressed(ImGuiKey_Q, /*repeat=*/false)) {
    glfwSetWindowShouldClose(window_.rawHandle(), GLFW_TRUE);
  }

  if (ShouldRequestSaveShortcut(options_.allowFileSystemActions, anyPopupOpen, cmd,
                                ImGui::IsKeyPressed(ImGuiKey_S, /*repeat=*/false))) {
    if (shift) {
      requestSaveAs();
    } else {
      requestSave();
    }
  }
}

void EditorShell::applyZoomActions(const MenuBarActions& actions) {
  if (actions.zoomIn) {
    if (interactionController_.applyZoom(kKeyboardZoomStep,
                                         interactionController_.viewport().paneCenter())) {
      requestRenderAtEndOfFrame_ = true;
    }
  }
  if (actions.zoomOut) {
    if (interactionController_.applyZoom(1.0 / kKeyboardZoomStep,
                                         interactionController_.viewport().paneCenter())) {
      requestRenderAtEndOfFrame_ = true;
    }
  }
  if (actions.zoomToFit) {
    // INVARIANT: Fit after the render pane lays out. The geometry available to the shortcut still
    // includes window padding.
    zoomToFitPending_ = true;
    requestRenderAtEndOfFrame_ = true;
    window_.wakeEventLoop();
  }
  if (actions.actualSize) {
    if (interactionController_.resetToActualSize()) {
      requestRenderAtEndOfFrame_ = true;
    }
  }
  applySourceFontSizeActions(actions);
}

void EditorShell::applySourceFontSizeActions(const MenuBarActions& actions) {
  if (actions.increaseSourceFontSize) {
    sourceFontSizePercent_ = std::min(sourceFontSizePercent_ + 10, 300);
  }
  if (actions.decreaseSourceFontSize) {
    sourceFontSizePercent_ = std::max(sourceFontSizePercent_ - 10, 50);
  }
  if (actions.resetSourceFontSize) {
    sourceFontSizePercent_ = 100;
  }
}

bool EditorShell::handleSelectionTextFormatShortcuts(bool cmd, bool shift, bool anyPopupOpen,
                                                     bool sourcePaneFocused) {
  if (!isSelectionToolActive() || sourcePaneFocused || anyPopupOpen || !cmd || shift) {
    return false;
  }
  const std::vector<svg::SVGElement>& selection = app_.selectedElements();
  if (selection.size() != 1u || selection.front().type() != svg::ElementType::Text) {
    return false;
  }
  FormatBarActions actions;
  actions.toggleBold = ImGui::IsKeyPressed(ImGuiKey_B, /*repeat=*/false);
  actions.toggleItalic = ImGui::IsKeyPressed(ImGuiKey_I, /*repeat=*/false);
  actions.toggleUnderline = ImGui::IsKeyPressed(ImGuiKey_U, /*repeat=*/false);
  if (!actions.toggleBold && !actions.toggleItalic && !actions.toggleUnderline) {
    return false;
  }
  FormatBarState state;
  ReadTextFormatState(selection.front(), &state);
  applyFormatBarActions(state, actions);
  return true;
}

void EditorShell::handleHistoryShortcuts(bool pressedZ, bool cmd, bool shift,
                                         bool sourcePaneFocused) {
  if (sourcePaneFocused) {
    return;
  }
  if (pressedZ && cmd && !shift) {
    requestHistoryAction(HistoryAction::Undo);
  } else if (pressedZ && cmd && shift) {
    requestHistoryAction(HistoryAction::Redo);
  }
}

bool EditorShell::canvasHasSelectableElements() {
  if (!app_.hasDocument()) {
    return false;
  }
  return !app_.selectableElements().empty();
}

void EditorShell::selectAllCanvasElements() {
  if (!app_.hasDocument()) {
    return;
  }
  selectTool_.setDirectSelection(activeTool_ == ToolId::DirectSelect);
  std::vector<svg::SVGElement> targets;
  for (const auto& element : app_.selectableElements()) {
    const auto target = selectTool_.selectionTarget(app_, element);
    if (std::find(targets.begin(), targets.end(), target) == targets.end()) {
      targets.push_back(target);
    }
  }
  app_.setSelection(std::move(targets));
}

void EditorShell::copySelectedShapesToClipboard() {
  if (!app_.hasDocument() || !app_.hasSelection() || shapeClipboard_ == nullptr) {
    return;
  }
  std::optional<ShapeClipboardPayload> payload =
      copySelectionToPayload(app_.document().document(), app_.selectedElements());
  if (!payload.has_value()) {
    return;
  }
  shapeClipboard_->setText(payload->toClipboardText());
}

void EditorShell::cutSelectedShapesToClipboard() {
  if (!app_.hasDocument() || shapeClipboard_ == nullptr) {
    return;
  }
  // A draft in progress finishes first, so the cut takes the finished element and the draft does
  // not write it back.
  finishToolDraftsExcept(std::nullopt);
  if (!app_.hasSelection()) {
    return;
  }
  // INVARIANT: Delete only after serialization succeeds. A failed Cut must preserve the artwork.
  std::optional<ShapeClipboardPayload> payload =
      copySelectionToPayload(app_.document().document(), app_.selectedElements());
  if (!payload.has_value()) {
    return;
  }
  shapeClipboard_->setText(payload->toClipboardText());
  std::ignore = app_.deleteSelectionWithUndo();
}

void EditorShell::pasteShapesFromClipboard(bool inFront) {
  if (!app_.hasDocument() || shapeClipboard_ == nullptr) {
    return;
  }
  const std::string clipboardText = shapeClipboard_->getText();
  std::optional<ShapeClipboardPayload> payload = ShapeClipboardPayload::parse(clipboardText);
  if (!payload.has_value()) {
    return;
  }

  svg::SVGDocument& document = app_.document().document();
  if (!document.hasSourceStore()) {
    return;
  }

  std::optional<svg::SVGElement> selectedGroup;
  if (!inFront && app_.selectedElements().size() == 1u) {
    const svg::SVGElement& only = app_.selectedElements().front();
    const xml::XMLQualifiedName tag = only.tagName();
    if (tag.name == "g" || tag.name == "svg") {
      selectedGroup = only;
    }
  }

  const std::string sourceBefore(document.source());
  app_.recordDocumentSourceUndoOnNextFlush("Paste shapes", document.svgElement(), sourceBefore);
  app_.applyMutation(
      EditorCommand::PasteShapesCommand(std::move(*payload), inFront, std::move(selectedGroup)));
}

namespace {

/// Opt-in, bounded numeric trace: epoch milliseconds, phase, event, target, sample time, changed.
/// Capture phase carries target presence only; dispatch phase resolves its id under write access.
/// Phase three records later timeline samples only after a click changes animation state.
void TracePreviewAdvance([[maybe_unused]] int outcome, [[maybe_unused]] bool eventFrame = false) {
#ifdef __EMSCRIPTEN__
  // clang-format off
  EM_ASM({
    const counts = globalThis['__donnerPreviewAdvanceCounts'];
    if (Array.isArray(counts) && counts.length === 9) ++counts[$0 + Number($1)];
  }, outcome, eventFrame);
  // clang-format on
#endif
}

void TracePreviewPointer([[maybe_unused]] int phase, [[maybe_unused]] int event,
                         [[maybe_unused]] uint32_t targetId, [[maybe_unused]] double sampleTime,
                         [[maybe_unused]] bool changed = false) {
#ifdef __EMSCRIPTEN__
  // clang-format off
  EM_ASM({
    const trace = globalThis['__donnerPreviewPointerTrace'];
    if (Array.isArray(trace) && trace.length < 128) {
      if ($0 === 2 && $1 === 0 && $4) trace['clickArmed'] = true;
      if ($0 !== 3 || trace['clickArmed']) {
        trace.push([Date.now(), $0, $1, $2, $3, Boolean($4)]);
      }
    }
  }, phase, event, targetId, sampleTime, changed);
  // clang-format on
#endif
}

/// Test-only opt-in. The browser pulse probes set `__donnerFramePacedPreviewClock` in the worker
/// that runs this shell, so each admitted sample advances preview time one 60 Hz tick instead of
/// following the wall clock, and a slow host frame cannot carry the timeline past the window they
/// observe. Input still dispatches at the wall-clock time. Like the other preview trace hooks it
/// is a worker global that no product code sets; native builds never take this path.
bool FramePacedPreviewClockRequested() {
#ifdef __EMSCRIPTEN__
  // clang-format off
  return EM_ASM_INT({ return globalThis['__donnerFramePacedPreviewClock'] === true ? 1 : 0; }) != 0;
  // clang-format on
#else
  return false;
#endif
}

}  // namespace

void EditorShell::rebasePreviewClock(double nowSeconds, double seconds) {
  // INVARIANT: Keep the wall-clock start inside the current sample when releasing frame pacing.
  animationPreviewStartSeconds_ = nowSeconds - seconds - 0.5 / 60.0;
}

void EditorShell::resetPreviewPointer() {
  pendingPreviewWebUrl_.reset();
  previewPointerInput_ = {};
  previewPointerEdges_.clear();
  previewHoveredElement_.reset();
  previewHoveredPath_.clear();
  previewHoveredInstancePath_.clear();
  previewPressedElement_.reset();
  previewPressedInstancePath_.clear();
  previewPreviousPointerPosition_.reset();
  previewPressedDoubleClick_ = false;
  previewPointerOverflow_ = false;
}

void EditorShell::capturePreviewPointer(bool canvasHovered, bool spaceHeld, bool overScrollbar) {
  if (!animationPreview_) {
    return;
  }
  const bool eligible = canvasHovered && !spaceHeld && !overScrollbar &&
                        !interactionController_.panning() && !ImGui::GetIO().AppFocusLost;
  const ImVec2 position = ImGui::GetMousePos();
  previewPointerInput_ = {
      .point = eligible ? std::make_optional(Vector2d(position.x, position.y)) : std::nullopt,
      .pressed = ImGui::IsMouseClicked(ImGuiMouseButton_Left),
      .released = ImGui::IsMouseReleased(ImGuiMouseButton_Left),
      .doubleClick = ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left),
  };
  const auto frame = renderCoordinator_.framePresentation();
  if (frame && previewPointerInput_.point) {
    if (auto hit = frame->pointerEventTargetAt(*previewPointerInput_.point)) {
      previewPointerInput_.target = std::move(hit->element);
      previewPointerInput_.instancePath = std::move(hit->instancePath);
    }
    previewPointerInput_.documentGeneration = frame->identity().documentGeneration;
  } else {
    previewPointerInput_.documentGeneration = app_.document().documentGeneration();
  }
  if (ImGui::GetIO().AppFocusLost) {
    previewPointerEdges_.clear();
    previewPointerOverflow_ = true;
  }
  queuePreviewPointerEdge();
}

void EditorShell::queuePreviewPointerEdge() {
  if ((!previewPointerInput_.pressed && !previewPointerInput_.released) ||
      previewPointerOverflow_) {
    return;
  }
  constexpr std::size_t kMaximumQueuedPointerEdges = 32;
  if (previewPointerEdges_.size() == kMaximumQueuedPointerEdges) {
    previewPointerEdges_.clear();
    previewPointerOverflow_ = true;
    return;
  }
  previewPointerEdges_.push_back(previewPointerInput_);
  TracePreviewPointer(
      1, (previewPointerInput_.pressed ? 1 : 0) | (previewPointerInput_.released ? 2 : 0),
      previewPointerInput_.target.has_value() ? 1u : 0u, animationPreviewLastTime_);
}

namespace {

std::vector<svg::SVGElement> PreviewElementAncestry(std::optional<svg::SVGElement> element) {
  std::vector<svg::SVGElement> path;
  while (element && path.size() < 128) {
    path.push_back(*element);
    element = element->parentElement();
  }
  if (element) {
    path.clear();
  }
  return path;
}

}  // namespace

void EditorShell::collectPreviewHoverEvents(const std::optional<svg::SVGElement>& target,
                                            std::vector<PreviewMouseDispatch>& events,
                                            const std::vector<svg::SVGElement>& instancePath) {
  if (target == previewHoveredElement_ && instancePath == previewHoveredInstancePath_) {
    return;
  }
  auto previous = previewHoveredPath_;
  auto next = PreviewElementAncestry(target);
  next.insert(next.begin(), instancePath.begin(), instancePath.end());
  previewHoveredPath_ = next;
  while (!previous.empty() && !next.empty() && previous.back() == next.back()) {
    previous.pop_back();
    next.pop_back();
  }
  if (previewHoveredElement_) {
    events.push_back(
        {svg::EventType::MouseOut, *previewHoveredElement_, previewHoveredInstancePath_});
  }
  for (const auto& element : previous) {
    events.push_back({svg::EventType::MouseLeave, element});
  }
  if (target) {
    events.push_back({svg::EventType::MouseOver, *target, instancePath});
  }
  for (auto it = next.rbegin(); it != next.rend(); ++it) {
    events.push_back({svg::EventType::MouseEnter, *it});
  }
  previewHoveredElement_ = target;
  previewHoveredInstancePath_ = instancePath;
}

void EditorShell::collectPreviewButtonEvents(const PreviewPointerInput& input,
                                             const std::optional<svg::SVGElement>& target,
                                             std::vector<PreviewMouseDispatch>& events) {
  if (input.pressed) {
    previewPressedElement_ = target;
    previewPressedInstancePath_ = input.instancePath;
    previewPressedDoubleClick_ = input.doubleClick;
    if (target) {
      events.push_back({svg::EventType::MouseDown, *target, input.instancePath});
    }
  }
  if (!input.released) {
    return;
  }
  const auto releasedTarget = target ? target : previewPressedElement_;
  if (releasedTarget) {
    events.push_back({svg::EventType::MouseUp, *releasedTarget,
                      target ? input.instancePath : previewPressedInstancePath_});
  }
  if (target && target == previewPressedElement_ &&
      input.instancePath == previewPressedInstancePath_) {
    events.push_back({svg::EventType::Click, *target, input.instancePath});
    if (previewPressedDoubleClick_) {
      events.push_back({svg::EventType::DblClick, *target, input.instancePath});
    }
  }
  previewPressedElement_.reset();
  previewPressedInstancePath_.clear();
  previewPressedDoubleClick_ = false;
}

void EditorShell::collectPreviewPointerEvents(const PreviewPointerInput& input,
                                              std::vector<PreviewMouseDispatch>& events) {
  if (input.documentGeneration != app_.document().documentGeneration()) {
    return;
  }
  const auto& target = input.target;
  collectPreviewHoverEvents(target, events, input.instancePath);
  if (target && input.point != previewPreviousPointerPosition_) {
    events.push_back({svg::EventType::MouseMove, *target, input.instancePath});
  }
  previewPreviousPointerPosition_ = input.point;
  collectPreviewButtonEvents(input, target, events);
}

void EditorShell::collectPreviewCancellationEvents(std::vector<PreviewMouseDispatch>& events) {
  if (previewPointerOverflow_) {
    if (previewPressedElement_) {
      events.push_back(
          {svg::EventType::MouseUp, *previewPressedElement_, previewPressedInstancePath_});
    }
    previewPressedElement_.reset();
    previewPressedInstancePath_.clear();
    previewPointerOverflow_ = false;
  }
}

std::optional<std::vector<EditorShell::PreviewMouseDispatch>>
EditorShell::collectQueuedPreviewPointerEvents() {
  std::vector<PreviewMouseDispatch> events;
  collectPreviewCancellationEvents(events);
  for (const auto& input : previewPointerEdges_) {
    collectPreviewPointerEvents(input, events);
    if (events.size() > 256) {
      resetPreviewPointer();
      return std::nullopt;
    }
  }
  PreviewPointerInput hoverOnly = previewPointerInput_;
  hoverOnly.pressed = hoverOnly.released = hoverOnly.doubleClick = false;
  collectPreviewPointerEvents(hoverOnly, events);
  if (events.size() > 256) {
    resetPreviewPointer();
    return std::nullopt;
  }
  return events;
}

bool EditorShell::canApplyPreviewPointerInput() const {
  return animationPreview_ && !animationResetPending_ && animationFramePresented() &&
         !renderCoordinator_.renderWorker().isBusy() &&
         animationPreviewDocumentGeneration_ == app_.document().documentGeneration();
}

bool EditorShell::hasPreviewPointerChanges() const {
  return !previewPointerEdges_.empty() || previewPointerOverflow_ ||
         previewPointerInput_.target != previewHoveredElement_ ||
         previewPointerInput_.instancePath != previewHoveredInstancePath_ ||
         previewPointerInput_.point != previewPreviousPointerPosition_;
}

void EditorShell::applyPreviewPointerInput(double nowSeconds) {
  if (!canApplyPreviewPointerInput() || !hasPreviewPointerChanges()) {
    return;
  }
  const auto seconds = animationPreviewTimeAt(nowSeconds);
  if (!seconds) {
    return;
  }
  const auto access = app_.document().document().tryWriteAccess();
  if (!access) {
    return;
  }
  // INVARIANT: Retain queued input and interaction state when the dispatch clock cannot advance.
  auto previousState = std::make_tuple(previewHoveredElement_, previewHoveredPath_,
                                       previewHoveredInstancePath_, previewPressedElement_,
                                       previewPressedInstancePath_, previewPreviousPointerPosition_,
                                       previewPressedDoubleClick_, previewPointerOverflow_);
  const auto events = collectQueuedPreviewPointerEvents();
  if (!events) {
    return;
  }
  if (!events->empty() && !applyAnimationPreviewTime(*seconds)) {
    std::tie(previewHoveredElement_, previewHoveredPath_, previewHoveredInstancePath_,
             previewPressedElement_, previewPressedInstancePath_, previewPreviousPointerPosition_,
             previewPressedDoubleClick_, previewPointerOverflow_) = std::move(previousState);
    return;
  }
  previewPointerEdges_.clear();
  // INVARIANT: Use targets captured from the presented frame. Re-hit-testing after sampling can
  // deliver the same click to a different element.
  for (const auto& event : *events) {
    dispatchPreviewMouseEvent(event);
  }
}

void EditorShell::dispatchPreviewMouseEvent(const PreviewMouseDispatch& event) {
  const bool changed =
      app_.document().dispatchMouseEvent(event.type, event.target, event.instancePath);
  requestRenderAtEndOfFrame_ |= changed;
  TracePreviewPointer(2, static_cast<int>(event.type), entt::to_integral(event.target.entity()),
                      app_.document().document().currentTime(), changed);
  if (event.type != svg::EventType::Click) {
    return;
  }
  if (const auto target = event.target.tryCast<svg::SVGGraphicsElement>()) {
    if (const auto link = svg::DonnerController::LinkForTarget(*target, event.instancePath)) {
      followPreviewLink(link->href);
    }
  }
}

void EditorShell::followPreviewLink(const RcString& href) {
  if (IsPreviewWebUrl(href)) {
    pendingPreviewWebUrl_ = href;
    return;
  }
  const auto target = app_.document().document().resolveFragment(href);
  if (!target) {
    return;
  }
  const auto bounds = SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(&*target, 1));
  if (!bounds.empty()) {
    auto& viewport = interactionController_.viewport();
    const Vector2d center = (bounds.front().topLeft + bounds.front().bottomRight) * 0.5;
    viewport.panBy(viewport.paneOrigin + viewport.paneSize * 0.5 -
                   viewport.documentToScreen(center));
    requestRenderAtEndOfFrame_ = true;
  }
}

void EditorShell::stopSessionRecordingForPreview(bool enabled) {
  if (enabled) {
    stopSessionRecording(std::chrono::steady_clock::now());
  }
}

void EditorShell::setAnimationPreview(bool enabled) {
  if (enabled == animationPreview_) {
    return;
  }
  if (enabled && (!app_.hasDocument() || showSamplePicker_ || selectTool_.isDragging() ||
                  penTool_.isDrafting() || interactionController_.pendingClick().has_value())) {
    return;
  }
  commitTextToolIfNeeded();
  cancelEyedropper(true);
  resetPreviewPointer();
  stopSessionRecordingForPreview(enabled);
  previewPaused_ = false;
  previewDragging_ = false;
  pendingPreviewSeek_.reset();
  previewRange_.reset();
  previewSchedule_ = {};
  animationPreview_ = enabled;
  motionRecording_ = false;
  motionSeek_.reset();
  if (!enabled && motionTimelineOpen_) {
    seekMotionFrame(motionFrame_);
  }
  if (enabled) {
    suspendAuxiliaryPreviewGeneration();
  }
  renderCoordinator_.setPointerTargetCaptureEnabled(enabled);
  animationResetPending_ = true;
  animationPreviewStartSeconds_ = AnimationPreviewClockSeconds();
  animationPreviewLastTime_ = -1.0;
  animationPreviewDocumentGeneration_ = app_.document().documentGeneration();
  window_.wakeEventLoop();
}

void EditorShell::restartPreviewClock(double nowSeconds) {
  if (!app_.document().restartAnimations()) {
    TracePreviewAdvance(8);
    return;
  }
  TracePreviewAdvance(1);
  animationResetPending_ = false;
  animationPreviewStartSeconds_ = nowSeconds;
  animationPreviewLastTime_ = 0.0;
  requestRenderAtEndOfFrame_ = true;
}

bool EditorShell::holdPreviewTransport(double nowSeconds) {
  if (!previewRange_) {
    previewRange_ = app_.document().previewRange();
  }
  return servicePreviewSeek(nowSeconds) || previewPaused_ || previewDragging_;
}

bool EditorShell::holdMotionPlayhead(double nowSeconds) {
  if (!editingMotionTimeline()) {
    return false;
  }
  if (motionSeek_) {
    if (applyAnimationPreviewTime(*motionSeek_)) {
      rebasePreviewClock(nowSeconds, *motionSeek_);
      motionSeek_.reset();
    }
    return true;
  }
  return motionPaused_;
}

bool EditorShell::resetAnimationClockIfStale() {
  if (!app_.hasDocument() ||
      app_.document().documentGeneration() != animationPreviewDocumentGeneration_) {
    animationPreview_ = false;
    resetMotionDocument();
    animationResetPending_ = false;
    renderCoordinator_.setPointerTargetCaptureEnabled(false);
    resetPreviewPointer();
    return true;
  }
  if (showSamplePicker_) {
    closeMotionTimeline();
    setAnimationPreview(false);
  }
  return !animationClockActive() && !animationResetPending_;
}

void EditorShell::advanceAnimationPreview(double nowSeconds, EditorFrameKind frameKind) {
  if (resetAnimationClockIfStale() || renderCoordinator_.renderWorker().isBusy()) {
    TracePreviewAdvance(0);
    return;
  }
  if (animationResetPending_) {
    restartPreviewClock(nowSeconds);
    return;
  }
  if ((animationPreview_ && holdPreviewTransport(nowSeconds)) || holdMotionPlayhead(nowSeconds)) {
    return;
  }
  if (frameKind == EditorFrameKind::Event || !animationFramePresented()) {
    TracePreviewAdvance(2, frameKind == EditorFrameKind::Event);
    return;
  }
  tickAnimationPreview(nowSeconds);
}

namespace {

float RoundUpWakeSeconds(double delta) {
  float wake = static_cast<float>(std::max(0.0, delta));
  if (static_cast<double>(wake) < delta) {
    wake = std::nextafter(wake, std::numeric_limits<float>::infinity());
  }
  return wake;
}

std::optional<float> UnpresentedAnimationWakeSeconds(bool viewportInitialized,
                                                     bool retryBackoffActive,
                                                     bool hasQueuedRender) {
  if (!viewportInitialized || retryBackoffActive) {
    return std::nullopt;
  }
  if (hasQueuedRender) {
    return 0.0f;
  }
#ifdef __EMSCRIPTEN__
  return 0.0f;
#else
  return 1.0f / 60.0f;
#endif
}

float ContinuousAnimationWakeSeconds(double previewStartSeconds, double currentTime) {
#ifdef __EMSCRIPTEN__
  (void)previewStartSeconds;
  (void)currentTime;
  // INVARIANT: Browser callbacks are already paced by rAF; a second deadline drops ready ticks.
  return 0.0f;
#else
  const double elapsed = std::max(0.0, AnimationPreviewClockSeconds() - previewStartSeconds);
  const double base = std::max(elapsed, currentTime);
  const double delta = (std::floor(base * 60.0) + 1.0) / 60.0 - elapsed;
  return RoundUpWakeSeconds(delta);
#endif
}

}  // namespace

std::optional<float> EditorShell::discreteAnimationWakeSeconds(double nextBoundary) const {
  const double now = AnimationPreviewClockSeconds();
  if (!std::isfinite(now) || !std::isfinite(animationPreviewStartSeconds_) ||
      !std::isfinite(nextBoundary)) {
    return std::nullopt;
  }
  const double elapsed = std::max(0.0, now - animationPreviewStartSeconds_);
  if (elapsed >= nextBoundary) {
    return 0.0f;
  }
  constexpr double kMaxIdleWakeSeconds = 3600.0;
  const double delta = nextBoundary - elapsed;
  if (delta >= kMaxIdleWakeSeconds) {
    return static_cast<float>(kMaxIdleWakeSeconds);
  }
  return RoundUpWakeSeconds(delta);
}

AsyncSVGDocument::AnimationFrameSchedule EditorShell::previewFrameSchedule() {
  const auto version = app_.document().currentFrameVersion();
  if (!previewSchedule_.available || previewScheduleVersion_ != version) {
    previewSchedule_ = app_.document().nextAnimationFrameSchedule();
    previewScheduleVersion_ = version;
  }
  return previewSchedule_;
}

std::optional<float> EditorShell::nextActiveAnimationWakeSeconds() {
  if (!animationFramePresented()) {
    return UnpresentedAnimationWakeSeconds(
        viewportInitialized_, renderCoordinator_.nextNothingToPresentRetryWakeSeconds().has_value(),
        requestRenderAtEndOfFrame_ || app_.document().hasPendingMutations());
  }
  if (animationPreview_ && (previewPaused_ || previewDragging_)) {
    return std::nullopt;
  }
  return nextPlayingWakeSeconds();
}

std::optional<float> EditorShell::nextAnimationPreviewWakeSeconds() {
  if (!app_.hasDocument() || (!animationClockActive() && !animationResetPending_) ||
      renderCoordinator_.renderWorker().isBusyWithIdleWake()) {
    return std::nullopt;
  }
  if (animationResetPending_ || motionSeek_ || pendingPreviewSeek_) {
    return 0.0f;
  }
  if (editingMotionTimeline() && motionPaused_) {
    return std::nullopt;
  }
  return nextActiveAnimationWakeSeconds();
}

std::optional<float> EditorShell::nextPlayingWakeSeconds() {
  const auto schedule = previewFrameSchedule();
  if (!schedule.available) {
#ifdef __EMSCRIPTEN__
    return 0.0f;
#else
    return 1.0f / 60.0f;
#endif
  }
  if (!schedule.nextFrameTime.has_value()) {
    if (!motionLoopPlaying()) {
      return std::nullopt;
    }
    return animationPreviewLastTime_ >= 2.0 ? std::optional(0.0f)
                                            : discreteAnimationWakeSeconds(2.0);
  }
  if (*schedule.nextFrameTime > schedule.currentTime) {
    auto wake = discreteAnimationWakeSeconds(*schedule.nextFrameTime);
    if (wake && previewRange_ && previewRange_->duration > 0 &&
        AnimationPreviewClockSeconds() >= animationPreviewStartSeconds_) {
      return std::min(*wake, 0.1f);
    }
    return wake;
  }
  return ContinuousAnimationWakeSeconds(animationPreviewStartSeconds_, schedule.currentTime);
}

void EditorShell::tickAnimationPreview(double nowSeconds) {
  const double elapsed = nowSeconds - animationPreviewStartSeconds_;
  const bool loopBoundaryReached =
      animationPreviewLastTime_ >= 2.0 || (std::isfinite(elapsed) && elapsed >= 2.0);
  if (motionLoopPlaying() && loopBoundaryReached) {
    rebasePreviewClock(nowSeconds, 0.0);
    applyAnimationPreviewTime(0.0);
    motionFrame_ = 0;
    return;
  }
  const auto schedule = previewFrameSchedule();
  if (!schedule.available || !schedule.nextFrameTime.has_value()) {
    TracePreviewAdvance(schedule.available ? 4 : 7);
    return;
  }
  if (FramePacedPreviewClockRequested()) {
    const double lastTick = std::round(std::max(0.0, animationPreviewLastTime_) * 60.0);
    double seconds = (lastTick + 1.0) / 60.0;
    if (motionLoopPlaying() && seconds >= 2.0) {
      seconds = 0.0;
      motionFrame_ = 0;
    }
    rebasePreviewClock(nowSeconds, seconds);
    applyAnimationPreviewTime(seconds);
    return;
  }
  tickScheduledAnimationPreview(nowSeconds, schedule);
}

void EditorShell::tickScheduledAnimationPreview(
    double nowSeconds, const AsyncSVGDocument::AnimationFrameSchedule& schedule) {
  if (!std::isfinite(nowSeconds) || !std::isfinite(animationPreviewStartSeconds_)) {
    TracePreviewAdvance(5);
    return;
  }
  const double elapsed = std::max(0.0, nowSeconds - animationPreviewStartSeconds_);
  if (!std::isfinite(elapsed)) {
    TracePreviewAdvance(5);
    return;
  }
  if (*schedule.nextFrameTime > schedule.currentTime) {
    if (elapsed < *schedule.nextFrameTime) {
      TracePreviewAdvance(4);
      return;
    }
    applyAnimationPreviewTime(elapsed);
    return;
  }
  const auto seconds = animationPreviewTimeAt(nowSeconds);
  if (!seconds || *seconds == animationPreviewLastTime_) {
    TracePreviewAdvance(seconds ? 4 : 5);
    return;
  }
  applyAnimationPreviewTime(*seconds);
}

std::optional<double> EditorShell::animationPreviewTimeAt(double nowSeconds) const {
  if (!std::isfinite(nowSeconds) || !std::isfinite(animationPreviewStartSeconds_)) {
    return std::nullopt;
  }
  if (previewPaused_ || previewDragging_) {
    return std::max(0.0, animationPreviewLastTime_);
  }
  const double ticks = std::max(0.0, nowSeconds - animationPreviewStartSeconds_) * 60.0;
  if (!std::isfinite(ticks)) {
    return std::nullopt;
  }
  const double quantized = std::floor(ticks) / 60.0;
  return animationPreviewLastTime_ > quantized ? std::optional(animationPreviewLastTime_)
                                               : std::optional(quantized);
}

bool EditorShell::applyAnimationPreviewTime(double seconds) {
  if (app_.document().setAnimationTime(seconds)) {
    requestRenderAtEndOfFrame_ = true;
  } else {
    const auto access = app_.document().document().tryReadAccess();
    if (!access.has_value() || app_.document().document().currentTime() != seconds) {
      TracePreviewAdvance(7);
      return false;
    }
  }
  TracePreviewAdvance(6);
  animationPreviewLastTime_ = seconds;
  animationResetPending_ = false;
  TracePreviewPointer(3, 0, 0, seconds);
  return true;
}

bool EditorShell::animationFramePresented() const {
  const auto frame = renderCoordinator_.framePresentation();
  return frame != nullptr && !app_.document().hasPendingMutations() &&
         frame->identity().documentGeneration == app_.document().documentGeneration() &&
         frame->identity().version == app_.document().currentFrameVersion();
}

Box2d EditorShell::animationPreviewControlScreenRect() const {
  return animationPreviewControlRect_;
}

bool EditorShell::servicePreviewSeek(double now) {
  if (!pendingPreviewSeek_) {
    return false;
  }
  const double seconds = *pendingPreviewSeek_;
  if (applyAnimationPreviewTime(seconds)) {
    animationPreviewStartSeconds_ = now - seconds;
    pendingPreviewSeek_.reset();
  }
  return true;
}

void EditorShell::togglePreviewPlayback(double now) {
  if (!previewPaused_) {
    pendingPreviewSeek_ = std::max(0.0, now - animationPreviewStartSeconds_);
    if (previewRange_ && previewRange_->duration > 0 && !previewRange_->loops) {
      pendingPreviewSeek_ = std::min(*pendingPreviewSeek_, previewRange_->duration);
    }
  }
  if (previewPaused_ && previewRange_ && !previewRange_->loops && previewRange_->duration > 0 &&
      animationPreviewLastTime_ >= previewRange_->duration) {
    pendingPreviewSeek_ = 0;
  }
  previewPaused_ = !previewPaused_;
  animationPreviewStartSeconds_ =
      now - pendingPreviewSeek_.value_or(std::max(0.0, animationPreviewLastTime_));
  window_.wakeEventLoop();
}

namespace {
std::string PreviewTimeLabel(double seconds) {
  return std::format("{:.0f}:{:02}.{}", std::floor(seconds / 60),
                     static_cast<int>(std::fmod(seconds, 60)),
                     static_cast<int>(std::fmod(seconds, 1) * 10));
}

bool PreviewTimeSlider(double& seconds, double limit, float width) {
  const EditorTheme& theme = EditorTheme::Active();
  const double zero = 0;
  ImGui::SetNextItemWidth(width);
  ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 0.0f);
  const bool changed = ImGui::SliderScalar(
      "##preview_playhead", ImGuiDataType_Double, &seconds, &zero, &limit, "",
      ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoRoundToFormat | ImGuiSliderFlags_NoInput);
  ImGui::PopStyleVar();
  const ImVec2 pos = ImGui::GetItemRectMin();
  const float mid = pos.y + ImGui::GetFrameHeight() * 0.5f;
  const float inset = 2 + ImGui::GetStyle().GrabMinSize * 0.5f;
  const float left = pos.x + inset, right = pos.x + width - inset;
  const float x = std::lerp(left, right, static_cast<float>(seconds / limit));
  ImDrawList* draw = ImGui::GetWindowDrawList();
  draw->AddLine({left, mid}, {right, mid}, theme.borderStrong, 4);
  draw->AddLine({left, mid}, {x, mid}, theme.accentDefault, 4);
  draw->AddCircleFilled({x, mid}, ImGui::IsItemActive() ? 6.5f : 5.5f, theme.textPrimary);
  return changed;
}
}  // namespace

void EditorShell::renderPreviewTransport() {
  if (!animationPreview_ || contentOnlyCaptureThisFrame_ || showSamplePicker_) {
    return;
  }
  const auto& viewport = interactionController_.viewport();
  const float width = static_cast<float>(std::min(520.0, viewport.paneSize.x - 16));
  if (width < 120) {
    return;
  }
  const auto center =
      viewport.paneOrigin + Vector2d(viewport.paneSize.x * 0.5, viewport.paneSize.y);
  const auto& theme = EditorTheme::Active();
  ImGui::SetNextWindowPos(ImVec2(center.x, center.y - 12), ImGuiCond_Always, ImVec2(0.5f, 1));
  ImGui::SetNextWindowSize(ImVec2(width, 0));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {12, 7});
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 12.0f);
  ImGui::PushStyleColor(ImGuiCol_WindowBg, WithAlpha(theme.surfaceRaised, 245));
  ImGui::Begin("##preview_transport", nullptr,
               ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoDocking |
                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove |
                   ImGuiWindowFlags_NoFocusOnAppearing);
  ImGui::PopStyleColor();
  ImGui::PopStyleVar(2);
  const double now = AnimationPreviewClockSeconds();
  if (TransportButton("##preview_play", previewPaused_ ? TransportIcon::Play : TransportIcon::Pause,
                      previewPaused_ ? "Play" : "Pause")) {
    togglePreviewPlayback(now);
  }
  ImGui::SameLine();
  renderPreviewPlayhead(now, width >= 260);
  ImGui::End();
}

double EditorShell::displayedPreviewTime(double now) const {
  const bool held = previewPaused_ || previewDragging_ || !previewSchedule_.nextFrameTime;
  return pendingPreviewSeek_.value_or(
      std::max(0.0, held ? animationPreviewLastTime_ : now - animationPreviewStartSeconds_));
}

void EditorShell::renderPreviewPlayhead(double now, bool showTimes) {
  const auto [extent, loop] = previewRange_.value_or(AsyncSVGDocument::PreviewRange{});
  double time = displayedPreviewTime(now);
  if (loop) {
    time = std::fmod(time, extent);
  }
  const double limit = extent > 0 ? extent : std::max(10.0, std::ceil(time));
  time = std::min(time, limit);
  auto label = PreviewTimeLabel(time) + " / " + PreviewTimeLabel(limit);
  const float reserve =
      showTimes ? ImGui::CalcTextSize(label.c_str()).x + ImGui::GetStyle().ItemSpacing.x : 0;
  if (PreviewTimeSlider(time, limit, std::max(28.0f, ImGui::GetContentRegionAvail().x - reserve))) {
    pendingPreviewSeek_ = loop && time == limit ? std::nextafter(limit, 0.0) : time;
    resetPreviewPointer();
    window_.wakeEventLoop();
  }
  if (ImGui::IsItemDeactivated()) {
    animationPreviewStartSeconds_ = now - time;
  }
  previewDragging_ = ImGui::IsItemActive();
  if (showTimes) {
    ImGui::SameLine();
    ImGui::TextUnformatted(label.c_str());
  }
}

void EditorShell::renderAnimationModePanel() {
  if (contentOnlyCaptureThisFrame_ || showSamplePicker_ || !app_.hasDocument()) {
    animationPreviewControlRect_ = {};
    return;
  }
  const bool compact = adaptiveUiLayout_.compactTouch();
  if (compact) {
    const ViewportState& viewport = interactionController_.viewport();
    const Box2d palette = toolPaletteScreenRect(
        ImVec2(static_cast<float>(viewport.paneOrigin.x),
               static_cast<float>(viewport.paneOrigin.y)),
        ImVec2(static_cast<float>(viewport.paneSize.x), static_cast<float>(viewport.paneSize.y)));
    ImGui::SetNextWindowPos(
        ImVec2(static_cast<float>(viewport.paneOrigin.x + viewport.paneSize.x) - 204.0f,
               static_cast<float>(palette.bottomRight.y) + 12.0f));
    ImGui::SetNextWindowSize(ImVec2(200.0f, 40.0f));
  } else {
    ImGui::SetNextWindowSize(ImVec2(200.0f, 40.0f), ImGuiCond_FirstUseEver);
  }
  const ImGuiWindowFlags flags =
      ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
      (previousFrameWasContentOnlyCapture_ ? ImGuiWindowFlags_NoFocusOnAppearing : 0) |
      (compact ? ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings : 0);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f, 4.0f));
  const bool visible =
      ImGui::Begin(compact ? "##animation_mode_panel" : kAnimationModeWindowName, nullptr, flags);
  ImGui::PopStyleVar();
  if (!visible) {
    animationPreviewControlRect_ = {};
    ImGui::End();
    return;
  }
  const ImVec2 cursor = ImGui::GetCursorScreenPos();
  const float availWidth = std::max(0.0f, ImGui::GetContentRegionAvail().x);
  const float width = std::min(184.0f, availWidth);
  if (width < 2.0f) {
    animationPreviewControlRect_ = {};
    ImGui::End();
    return;
  }
  const float x = cursor.x + (availWidth - width) * 0.5f;
  const float y = ImGui::GetWindowPos().y + (ImGui::GetWindowSize().y - 32.0f) * 0.5f;
  animationPreviewControlRect_ = Box2d::FromXYWH(x, y, width, 32.0f);
  renderAnimationPreviewControl();
  ImGui::End();
}

namespace {

ImU32 AnimationModeSegmentBackground(const EditorTheme& theme, bool selected, bool hovered,
                                     bool active) {
  if (selected) {
    return active ? theme.accentActive : hovered ? theme.accentHover : theme.accentDefault;
  }
  return active ? theme.surfaceCanvas : hovered ? theme.surfaceHover : theme.surfaceOverlay;
}

}  // namespace

void EditorShell::renderAnimationModeSegment(bool preview, const ImVec2& position, float width) {
  if (width <= 0.0f) {
    return;
  }
  const EditorTheme& theme = EditorTheme::Active();
  const char* label = preview ? "Preview" : "Edit";
  ImGui::SetCursorScreenPos(position);
  if (ImGui::InvisibleButton(label, ImVec2(width, 32.0f), ImGuiButtonFlags_EnableNav)) {
    setAnimationPreview(preview);
  }
  const bool selected = animationPreview_ == preview;
  const bool hovered = ImGui::IsItemHovered();
  const ImVec2 min = ImGui::GetItemRectMin();
  const ImVec2 max = ImGui::GetItemRectMax();
  ImDrawList* drawList = ImGui::GetWindowDrawList();
  drawList->AddRectFilled(
      min, max, AnimationModeSegmentBackground(theme, selected, hovered, ImGui::IsItemActive()),
      theme.radiusControl, preview ? ImDrawFlags_RoundCornersRight : ImDrawFlags_RoundCornersLeft);
  const ImVec2 textSize = ImGui::CalcTextSize(label);
  drawList->AddText(
      ImVec2(min.x + (width - textSize.x) * 0.5f, min.y + (32.0f - textSize.y) * 0.5f),
      selected ? theme.accentInk : theme.textPrimary, label);
  ImGui::RenderNavCursor(ImRect(min, max), ImGui::GetItemID());
  if (hovered) {
    ImGui::SetTooltip(preview ? "Play SVG animations from the beginning" : "Stop and edit the SVG");
  }
}

void EditorShell::renderAnimationPreviewControl() {
  const Box2d rect = animationPreviewControlScreenRect();
  const EditorTheme& theme = EditorTheme::Active();
  const float segmentWidth = static_cast<float>(rect.width()) * 0.5f;
  if (segmentWidth <= 0.0f || rect.height() <= 0.0) {
    return;
  }
  ImGui::PushID("animation_mode");
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
  renderAnimationModeSegment(
      false, ImVec2(static_cast<float>(rect.topLeft.x), static_cast<float>(rect.topLeft.y)),
      segmentWidth);
  renderAnimationModeSegment(
      true,
      ImVec2(static_cast<float>(rect.topLeft.x) + segmentWidth, static_cast<float>(rect.topLeft.y)),
      segmentWidth);
  ImDrawList* drawList = ImGui::GetWindowDrawList();
  const float dividerX = static_cast<float>(rect.topLeft.x) + segmentWidth;
  drawList->AddLine(ImVec2(dividerX, static_cast<float>(rect.topLeft.y) + 6.0f),
                    ImVec2(dividerX, static_cast<float>(rect.bottomRight.y) - 6.0f),
                    theme.borderStrong);
  drawList->AddRect(
      ImVec2(static_cast<float>(rect.topLeft.x), static_cast<float>(rect.topLeft.y)),
      ImVec2(static_cast<float>(rect.bottomRight.x), static_cast<float>(rect.bottomRight.y)),
      theme.borderStrong, theme.radiusControl);
  ImGui::PopStyleVar();
  ImGui::PopID();
}

}  // namespace donner::editor
