#pragma once
/// @file

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/Transform.h"
#include "donner/css/Color.h"
#include "donner/editor/CanvasScrollbars.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/EditorSymbolGlyphs.h"
#include "donner/editor/EditorTheme.h"
#include "donner/editor/EmbeddedSvgIcon.h"
#include "donner/editor/FocusView.h"
#include "donner/editor/FrameMissTelemetry.h"
#include "donner/editor/FramePresentation.h"
#include "donner/editor/GlTextureCache.h"
#include "donner/editor/ImGuiIncludes.h"
#include "donner/editor/OverlayRenderer.h"
#include "donner/editor/PenTool.h"
#include "donner/editor/RotateCursorSet.h"
#include "donner/editor/SelectionTransformHandles.h"
#include "donner/editor/SourceSelection.h"
#include "donner/editor/TextTool.h"
#include "donner/editor/ToolDescriptor.h"
#include "donner/editor/ViewportInteractionController.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/properties/PaintServer.h"
#include "donner/svg/resources/FontCatalogTypes.h"

namespace donner::editor {
struct EditorShellOptions;
struct IsolationTrail;
class TextEditor;
}  // namespace donner::editor

namespace donner::editor::internal {

/// Source range for a referenced paint server shown by the toolbar.
struct ToolbarPaintReferenceState {
  std::string href;                    //!< Authored paint-server reference.
  std::optional<css::Color> fallback;  //!< Unresolved authored fallback, including currentColor.
  bool external = false;  //!< Whether the reference points outside the current document.
  std::optional<SourceByteRange>
      sourceRange;  //!< Authored byte range of the reference, when available.
};

/// Paint slot presentation state for the fill/stroke toolbar.
struct ToolbarPaintSlotState {
  css::RGBA color =
      css::RGBA::RGB(0, 0, 0);  //!< Resolved solid color displayed by the paint swatch.
  bool isNone = true;           //!< Whether the slot represents no paint.
  bool isCustom =
      false;  //!< Whether the slot requires a custom-paint label instead of a solid swatch.
  std::optional<ToolbarPaintReferenceState>
      reference;            //!< Referenced paint-server state, when the slot uses a reference.
  std::string customLabel;  //!< Display label for paint not represented by a solid swatch.
  /// Solid or fallback color as the element declares it, when \ref color is only its sRGB value.
  std::optional<std::string> authoredColor;
};

/// Fill and stroke toolbar paint state.
struct ToolbarPaintState {
  ToolbarPaintSlotState fill;    //!< Current fill-slot presentation.
  ToolbarPaintSlotState stroke;  //!< Current stroke-slot presentation.
};

/// Copy presentation resource counters into a frame-history sample.
/// @param resources Current presentation resource accounting.
[[nodiscard]] FrameMemorySample MemorySampleFromPresentationResources(
    const PresentationResourceStats& resources);

/// Copy presentation resource counters into frame-miss telemetry.
/// @param resources Current presentation resource accounting.
[[nodiscard]] FrameMissResourceTelemetry FrameMissTelemetryFromPresentationResources(
    const PresentationResourceStats& resources);

/// Select the ImGui cursor for a transform-handle hit.
/// @param intent Transform action and corner under the pointer.
[[nodiscard]] ImGuiMouseCursor CursorForTransformHandleIntent(
    const SelectionTransformHandleIntent& intent);

/// Pen nib variant to show for @p intent.
///
/// \ref donner::editor::PenHoverIntent::DragAnchor "PenHoverIntent::DragAnchor" has no nib:
/// grabbing an existing anchor is not a nib gesture, so the shell shows the anchor-point cursor for
/// it and this returns the plain nib as an inert default.
///
/// @param intent What a pen-tool click under the pointer would do.
[[nodiscard]] PenCursorHint PenCursorHintForIntent(PenHoverIntent intent);

/// Test inclusive containment in a screen-space rectangle.
/// @param rect Rectangle in logical screen pixels.
/// @param point Point in the same coordinate system.
[[nodiscard]] bool ContainsScreenPoint(const Box2d& rect, const ImVec2& point);

/// Place the format bar below the tool palette, or return no rectangle when hidden or empty.
/// @param paneOrigin Render-pane origin in logical screen pixels.
/// @param contentRegion Available pane size in logical pixels.
/// @param toolPaletteRect Screen-space toolbar bounds used to align the format bar.
/// @param visible Whether the format bar is requested.
/// @param barHeight Requested height in logical pixels.
[[nodiscard]] std::optional<Box2d> TextFormatBarScreenRect(const ImVec2& paneOrigin,
                                                           const ImVec2& contentRegion,
                                                           const Box2d& toolPaletteRect,
                                                           bool visible, float barHeight);

/// Test whether a pointer lies in any visible canvas chrome control.
/// @param point Pointer position in logical screen pixels.
/// @param referenceChipRect Optional reference-chip bounds.
/// @param toolPaletteRect Tool-palette bounds.
/// @param textFormatBarRect Optional text-format bar bounds.
/// @param editingScopeBreadcrumbRect Optional editing-scope breadcrumb bounds.
/// @param canvasZoomControlRect Zoom-control bounds.
/// @param compactPanelRect Optional compact-panel bounds.
[[nodiscard]] bool CanvasChromeCapturesInput(
    const ImVec2& point, const std::optional<Box2d>& referenceChipRect,
    const Box2d& toolPaletteRect, const std::optional<Box2d>& textFormatBarRect,
    const std::optional<Box2d>& editingScopeBreadcrumbRect, const Box2d& canvasZoomControlRect,
    const std::optional<Box2d>& compactPanelRect = std::nullopt);

/// Test whether visible canvas scrollbars capture a screen-space pointer.
/// @param scrollbarsVisible Whether scrollbars are currently shown.
/// @param viewport Viewport used to compute scrollbar geometry.
/// @param screenPoint Pointer position in logical screen pixels.
[[nodiscard]] bool CanvasScrollbarsCaptureInput(bool scrollbarsVisible,
                                                const ViewportState& viewport,
                                                const Vector2d& screenPoint) noexcept;

/// Permit a group command only when the renderer is idle and the operation is available.
/// @param rendererBusy Whether the worker currently owns the document.
/// @param availability Precomputed availability of the requested group operation.
[[nodiscard]] bool GroupOperationCanDispatch(
    bool rendererBusy, const GroupOperationAvailability& availability) noexcept;

/// Permit a queued replacement only when document writes are available and mutations are drained.
/// @param hasPendingRequest Whether a replacement is queued.
/// @param documentWriteAvailable Whether the caller can write the document now.
/// @param hasPendingMutations Whether earlier mutations still need processing.
[[nodiscard]] bool PendingDocumentReplacementCanProcess(bool hasPendingRequest,
                                                        bool documentWriteAvailable,
                                                        bool hasPendingMutations) noexcept;

/// Whether a buffered X-ray press moved at least the shared two-screen-pixel drag threshold.
[[nodiscard]] bool XrayPointerMoved(const Vector2d& start, const Vector2d& current,
                                    double pixelsPerDocUnit);
/// Copy for the canvas notice shown when an opened document could not be loaded.
struct DocumentLoadFailureNotice {
  std::string title;   //!< One-line summary of why the canvas is empty.
  std::string detail;  //!< The problem, including the limit that was exceeded when there is one.

  /// Compare all members for value equality.
  /// @param other Value to compare.
  bool operator==(const DocumentLoadFailureNotice& other) const = default;

  /// Print both fields so a failed comparison shows which one changed.
  /// @param os Output stream.
  /// @param notice Notice to print.
  friend std::ostream& operator<<(std::ostream& os, const DocumentLoadFailureNotice& notice) {
    return os << "{title: \"" << notice.title << "\", detail: \"" << notice.detail << "\"}";
  }
};

/// Explain a fatal parse diagnostic for the canvas notice.
/// @param reason Parser diagnostic text.
/// @param line One-based source line of the problem, when known.
[[nodiscard]] DocumentLoadFailureNotice DocumentLoadFailureNoticeFor(
    std::string_view reason, std::optional<std::size_t> line);

/// Discoverability hint for the idle text tool ("double-click places point
/// text, drag draws a box"). Empty while a session or box drag is active -
/// the hint only shows when the next click/drag would act on empty canvas.
[[nodiscard]] std::string_view TextToolHintLabel(bool isEditing, bool isDraggingBox,
                                                 bool touchPreferred = false);

/// Convert a color channel to the [0, 1] float an ImGui color widget edits.
[[nodiscard]] float ColorChannelToFloat(std::uint8_t value);

/// Convert the RGBA floats of an ImGui color widget to a color, rounding each channel.
/// @param color Red, green, blue and alpha in [0, 1].
[[nodiscard]] css::RGBA ColorFromPicker(const float color[4]);

/// Side of the square paint type buttons in the fill and stroke popup, in logical pixels.
inline constexpr float kPaintTypeButtonSize = 28.0f;

/// Size of the gradient ramp preview in the fill and stroke popup, in logical pixels.
inline constexpr float kGradientRampWidth = 240.0f;
/// Height of the gradient ramp preview; stop markers sit in a band below it.
inline constexpr float kGradientRampHeight = 22.0f;
/// Height of the stop marker band below the gradient ramp, in logical pixels.
inline constexpr float kGradientStopBandHeight = 14.0f;

/// Return the neutral toolbar color used for paint that lacks a solid-color preview.
[[nodiscard]] css::RGBA PaintServerFallbackColor();

/// Build a toolbar swatch from an authored paint value, retaining custom values as labels.
/// @param value Authored fill or stroke value.
[[nodiscard]] ToolbarPaintSlotState ToolbarPaintSlotStateForActiveAttribute(std::string_view value);

/// Capture a paint reference and its available source location for the toolbar.
/// @param document Document used to resolve local references, or null.
/// @param source Synchronized source text when available.
/// @param reference Authored paint-server reference.
[[nodiscard]] ToolbarPaintReferenceState ToolbarPaintReferenceStateFor(
    svg::SVGDocument* document, std::optional<std::string_view> source,
    const svg::Reference& reference);

/// Build a toolbar swatch and reference metadata from resolved paint.
/// @param paint Paint server to display.
/// @param currentColor Color used to resolve currentColor paint.
/// @param document Document used to inspect local references, or null.
/// @param source Synchronized source text when available.
[[nodiscard]] ToolbarPaintSlotState ToolbarPaintSlotStateForPaintServer(
    const svg::PaintServer& paint, const css::RGBA& currentColor, svg::SVGDocument* document,
    std::optional<std::string_view> source);

/// Build fill and stroke toolbar presentation from the active paint style.
/// @param paintStyle Active fill and stroke values.
[[nodiscard]] ToolbarPaintState ToolbarPaintStateForActivePaint(const ActivePaintStyle& paintStyle);

/// Format the label of a toolbar paint chip.
/// @param prefix Role label, such as fill or stroke.
/// @param state Paint-slot presentation to describe.
[[nodiscard]] std::string PaintChipLabel(std::string_view prefix,
                                         const ToolbarPaintSlotState& state);

/// Format the selection bounds width and height for a toolbar chip.
/// @param screenBounds Bounds whose dimensions are displayed.
[[nodiscard]] std::string SelectionSizeChipLabel(const Box2d& screenBounds);

/// Format the document-space selection position for a toolbar chip.
/// @param documentBounds Selection bounds in document coordinates.
[[nodiscard]] std::string SelectionPositionChipLabel(const Box2d& documentBounds);

/// Format the rotation represented by a selection transform.
/// @param documentFromStartDocument Transform from gesture-start document coordinates to current
/// coordinates.
[[nodiscard]] std::string SelectionAngleChipLabel(const Transform2d& documentFromStartDocument);

/// Transform every box corner and return their axis-aligned document-space bounds.
/// @param box Bounds in the source coordinate system.
/// @param documentFromBoundsDocument Transform into destination document coordinates.
[[nodiscard]] Box2d TransformDocumentBox(const Box2d& box,
                                         const Transform2d& documentFromBoundsDocument);

/// Preserve enabled source focus while document edits await source-pane writeback.
/// Disabled focus clears the view-only partition immediately.
/// @param textEditor Source pane whose focus partition may be cleared.
/// @param focusEnabled Whether selected-element source focus is enabled.
/// @return True when the caller should defer focus recomputation until writeback completes.
[[nodiscard]] bool DeferSourceFocusWhileAwaitingEdits(TextEditor& textEditor, bool focusEnabled);

/// Clamp a requested source-pane width to the usable window range.
/// @param requestedWidth Requested width in logical pixels.
/// @param windowWidth Available window width in logical pixels.
[[nodiscard]] float ClampSourcePaneWidthForWindow(float requestedWidth, float windowWidth);

/// Format the toolbar label for the current reference-highlight summary.
/// @param summary Reference counts and highlight state.
[[nodiscard]] std::string ReferenceHighlightChipLabel(const ReferenceHighlightSummary& summary);

/// Append elements not already present in a destination list.
/// @param target Non-null destination list to update.
/// @param elements Elements to append without duplicates.
void AddUniqueElements(std::vector<svg::SVGElement>* target,
                       std::span<const svg::SVGElement> elements);

/// Test whether an element handle is present in a list.
/// @param elements Handles to search.
/// @param element Handle to find.
[[nodiscard]] bool ContainsElement(std::span<const svg::SVGElement> elements,
                                   const svg::SVGElement& element);

/// Build the display label for an element in the context menu.
/// @param element Element whose tag and identity are displayed.
[[nodiscard]] std::string ElementContextMenuLabel(const svg::SVGElement& element);

/// Use host-provided initial source, otherwise load the requested file or return empty text.
/// @param options Initial document source and path options.
[[nodiscard]] std::string InitialDocumentSyncSource(
    const ::donner::editor::EditorShellOptions& options);

/// Remove one final newline to match the text editor source representation.
/// @param source Source text to copy and normalize.
[[nodiscard]] std::string CanonicalizeForTextEditor(std::string_view source);

/// Resolve the authored viewBox, intrinsic dimensions, canvas size, or unit-box fallback under read
/// access.
/// @param document Document whose root geometry is inspected.
[[nodiscard]] Box2d ResolveDocumentViewBox(svg::SVGDocument& document);

/// Return no update while rendering is busy; otherwise resolve the document viewBox.
/// @param document Document whose root geometry is inspected while idle.
/// @param rendererBusy Whether the worker currently owns the document.
[[nodiscard]] std::optional<Box2d> ResolveDocumentViewBoxForFrame(svg::SVGDocument& document,
                                                                  bool rendererBusy);

/// Steady clock timestamp in seconds for animation preview timing.
[[nodiscard]] inline double AnimationPreviewClockSeconds() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

/// Permit a file action only when both allowed and requested.
[[nodiscard]] inline bool ShouldRequestFileAction(bool allowed, bool requested) {
  return allowed && requested;
}

/// Height of the docked session recording toolbar in logical pixels.
inline constexpr float kSessionRecordingToolbarHeight = 54.0f;

/// Render a square icon button with hover tooltip and optional selected chrome.
template <typename DrawIcon>
bool RenderToolbarIconButton(const char* id, float targetSize, const char* tooltip, bool enabled,
                             bool selected, DrawIcon drawIcon) {
  const EditorTheme& theme = EditorTheme::Active();
  if (selected) {
    ImVec4 selectedFill = ImGui::ColorConvertU32ToFloat4(theme.accentDefault);
    selectedFill.w = theme.selectionFillAlpha;
    ImGui::PushStyleColor(ImGuiCol_Button, selectedFill);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, selectedFill);
  }
  ImGui::BeginDisabled(!enabled);
  const bool clicked = ImGui::Button(id, ImVec2(targetSize, targetSize));
  const ImVec2 itemMin = ImGui::GetItemRectMin();
  const ImVec2 itemMax = ImGui::GetItemRectMax();
  const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
  ImGui::EndDisabled();
  drawIcon(itemMin, itemMax,
           enabled ? (selected ? theme.accentDefault : theme.textPrimary) : theme.textDisabled);
  if (selected) {
    ImGui::GetWindowDrawList()->AddRect(itemMin, itemMax, theme.accentDefault, theme.radiusControl,
                                        0, 1.5f);
  }
  if (hovered) {
    ImGui::SetTooltip("%s", tooltip);
  }
  if (selected) {
    ImGui::PopStyleColor(2);
  }
  return enabled && clicked;
}

/// Transport button icon glyph.
enum class TransportIcon { Play, Pause, Record, Stop, Save, Close };

/// Render a transport button with the requested glyph and tooltip.
[[nodiscard]] bool TransportButton(const char* id, TransportIcon icon, const char* tooltip,
                                   bool enabled = true);

/// Publish the active sample id to the browser host in Wasm builds.
void PublishActiveSampleId(const char* sampleId);

/// Convert the text tool's drag-to-create preview into the overlay snapshot's pushed-state form.
[[nodiscard]] std::optional<SelectionChromeSnapshot::TextBoxDragPreview> TextBoxDragPreviewFromTool(
    const std::optional<TextTool::DragPreviewChrome>& preview);

/// Registered texture coordinates for an embedded SVG icon raster.
struct RegisteredEmbeddedIcon {
  ImTextureID texture = 0;                      //!< Texture identifier usable by ImGui.
  Vector2d uvTopLeft = Vector2d::Zero();        //!< Top-left UV coordinate.
  Vector2d uvBottomRight = Vector2d(1.0, 1.0);  //!< Bottom-right UV coordinate.
};

/// Register or upload an embedded SVG icon raster into the texture cache.
[[nodiscard]] RegisteredEmbeddedIcon RegisterEmbeddedIconRaster(
    GlTextureCache& cache, std::uint64_t stableId, const EmbeddedSvgIconRaster& raster);

/// Adjust a drag-chip rectangle so it does not overlap an editing-focus chip.
[[nodiscard]] Box2d PlaceDragChip(Box2d placement, const std::optional<Box2d>& focusChip);

/// Test whether a presented frame's selection geometry matches the current app selection.
[[nodiscard]] bool FrameHasCurrentChipSelection(const FramePresentation& frame,
                                                const EditorApp& app);

inline constexpr float kMinSourcePaneWidth = 240.0f;
inline constexpr float kMaxSourcePaneWidth = 900.0f;
inline constexpr float kSourcePaneSplitterThickness = 6.0f;
inline constexpr float kSourcePaneRevealHandleWidth = 32.0f;
inline constexpr float kSourcePaneCollapseThreshold = kMinSourcePaneWidth;
inline constexpr float kKeyboardZoomStep = 1.5f;
inline constexpr float kMinRightPaneWidth = 220.0f;
inline constexpr float kMaxRightPaneWidth = 900.0f;
/// Blank document created by File > New and the sample picker's "New SVG".
inline constexpr std::string_view kNewDocumentSvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="640" height="400" viewBox="0 0 640 400"/>)";
#ifdef __EMSCRIPTEN__
inline constexpr double kTrackpadPanPixelsPerScrollUnit = 100.0;
#else
inline constexpr double kTrackpadPanPixelsPerScrollUnit = 10.0;
#endif
inline constexpr char kXrayPopup[] = "Objects under pointer##xray";
inline constexpr double kXrayHoldSeconds = 0.35;
inline constexpr ImU32 kXrayGreen = IM_COL32(83, 249, 147, 255);
inline constexpr double kXrayDragThresholdScreenPx = 2.0;
inline constexpr double kSelectMarqueeHoldDelaySeconds = 0.20;
inline constexpr int kMaxSaveSyncFlushPasses = 4;
inline constexpr float kSelectionSizeChipPaddingX = 6.0f;
inline constexpr float kSelectionSizeChipPaddingY = 3.0f;
inline constexpr float kSelectionSizeChipRadius = 5.0f;
inline constexpr float kSelectionSizeChipGapFromAabb = 4.0f;
inline constexpr float kSelectionSizeChipMinFontSize = 13.0f;
inline constexpr float kSelectionSizeChipFontStepDown = 2.0f;
inline constexpr double kRadiansToDegrees = 180.0 / 3.14159265358979323846;
inline constexpr float kReferenceChipPaddingX = 8.0f;
inline constexpr float kReferenceChipPaddingY = 5.0f;
inline constexpr float kReferenceChipRadius = 6.0f;
inline constexpr float kReferenceChipGapFromAabb = 30.0f;
inline constexpr float kReferenceChipMinFontSize = 15.0f;
inline constexpr float kToolPalettePaintWidgetHeight = 44.0f;
inline constexpr float kToolPaletteGap = 4.0f;
inline constexpr float kToolPalettePadding = 8.0f;
inline constexpr float kToolPalettePaintWidgetWidth = 120.0f;
inline constexpr float kToolPaletteTopInset = 12.0f;
inline constexpr float kCanvasZoomPaddingX = 8.0f;
inline constexpr float kCanvasZoomPaddingY = 4.0f;
inline constexpr float kCanvasZoomInset = 12.0f;
/// Space kept between a fitted document and the canvas edges, in logical pixels.
inline constexpr double kCanvasFitMarginPx = 40.0;
/// Space kept between a fitted document and the floating tool palette, in logical pixels.
inline constexpr double kCanvasFitToolPaletteGapPx = 16.0;
/// ImGui popup identifier for the canvas zoom control's menu.
inline constexpr const char* kCanvasZoomMenuId = "##canvas_zoom_menu";
inline constexpr std::string_view kRenderPaneContextMenuName = "Render Context Menu";

// INVARIANT: Use the same codepoints as chrome drawing so its glyphs exist in the atlas.
// ImGui requires sorted ranges with a zero terminator.
inline constexpr ImWchar kEditorSymbolGlyphRanges[] = {
    static_cast<ImWchar>(kEditorSymbolCodepoints[0]),
    static_cast<ImWchar>(kEditorSymbolCodepoints[0]),
    static_cast<ImWchar>(kEditorSymbolCodepoints[1]),
    static_cast<ImWchar>(kEditorSymbolCodepoints[1]),
    0,
};
static_assert(kEditorSymbolCodepoints.size() == 2u,
              "kEditorSymbolGlyphRanges enumerates the symbol codepoints by hand");
static_assert(kEditorSymbolCodepoints[0] < kEditorSymbolCodepoints[1],
              "ImGui glyph ranges must be ascending");

inline constexpr ImWchar kEditorGlyphRanges[] = {
    0x0020,
    0x00ff,
    kEditorSymbolGlyphRanges[0],
    kEditorSymbolGlyphRanges[1],
    kEditorSymbolGlyphRanges[2],
    kEditorSymbolGlyphRanges[3],
    0,
};

inline constexpr int kFontPreviewWidth = 196;
inline constexpr int kFontPreviewHeight = 24;

[[nodiscard]] std::string PaintServerForDiagnostics(const svg::PaintServer& paint);
[[nodiscard]] std::string EscapeXmlText(std::string_view text);
[[nodiscard]] std::string FontPreviewSvg(std::string_view family);
[[nodiscard]] std::uint64_t FontPreviewKey(std::string_view family);
[[nodiscard]] std::string PersistentFontIdentity(const svg::FontFaceAvailability& availability);
[[nodiscard]] bool ResourceDiagnosticsEnabled();
[[nodiscard]] bool FrameMissTelemetryEnabled();
[[nodiscard]] bool FrameMissTelemetryTargetIsStderr(std::string_view target);
[[nodiscard]] std::uint64_t MegabytesRoundedUp(std::uint64_t bytes);
void SetImGuiOsCursorManagementEnabled(bool enabled);
[[nodiscard]] std::string CompactElementId(const svg::SVGElement& element);
[[nodiscard]] IsolationTrail EditingScopeTrail(const EditorApp& app);
[[nodiscard]] std::optional<Box2d> EditingScopeBreadcrumbScreenRect(const ImVec2& paneOrigin,
                                                                    const Box2d& toolPaletteRect,
                                                                    const IsolationTrail& trail,
                                                                    double paneWidth);
[[nodiscard]] std::string ToolTooltipText(ToolId tool);
[[nodiscard]] ImGuiKey ToolShortcutKey(char shortcut);
[[nodiscard]] ImVec4 ColorToImVec4(const css::RGBA& color);
[[nodiscard]] std::string ColorToSvgAttribute(const css::RGBA& color);
[[nodiscard]] std::optional<css::RGBA> ParseColorAttribute(std::string_view value);
[[nodiscard]] css::RGBA CurrentColorForElement(const svg::SVGElement& element);
[[nodiscard]] std::optional<SourceByteRange> ResolveReferenceSourceRange(
    svg::SVGDocument& document, std::string_view source, const svg::Reference& reference);
[[nodiscard]] ToolbarPaintSlotState ToolbarPaintSlotStateForElement(
    const svg::SVGElement& element, std::string_view attrName, svg::SVGDocument* document,
    std::optional<std::string_view> source);
void OverridePaintStateFromElement(ToolbarPaintState* state, const svg::SVGElement& element,
                                   svg::SVGDocument* document,
                                   std::optional<std::string_view> source);
[[nodiscard]] ToolbarPaintState ToolbarPaintStateForApp(EditorApp& app,
                                                        std::optional<std::string_view> source);
[[nodiscard]] float SelectionSizeChipFontSize();
[[nodiscard]] ImFont* SelectionSizeChipFont(ImFont* uiFontBold);
[[nodiscard]] ImVec2 SelectionSizeChipTextSize(std::string_view label, ImFont* font);
[[nodiscard]] float ReferenceHighlightChipFontSize();
[[nodiscard]] ImVec2 ReferenceHighlightChipTextSize(std::string_view label);
[[nodiscard]] std::optional<std::string> LoadFile(const std::string& filename);
[[nodiscard]] std::size_t FirstSourceContentOffset(std::string_view source, std::size_t lineStart);
[[nodiscard]] Box2d ResolveDocumentViewBoxWithAccess(svg::SVGDocument& document);

}  // namespace donner::editor::internal
