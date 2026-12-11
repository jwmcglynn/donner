#include "donner/editor/LayersPanel.h"

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#include "donner/base/MathUtils.h"
#include "donner/editor/DisclosureChevron.h"
#include "donner/editor/EditorTheme.h"
#include "donner/editor/EmbeddedSvgIcon.h"
#include "donner/editor/ImGuiIncludes.h"
#include "donner/editor/LockState.h"
#include "donner/editor/SerialRenderer.h"
#include "donner/editor/ShapeClipboardCommands.h"
#include "donner/svg/ElementType.h"
#include "donner/svg/properties/PaintServer.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/renderer/Renderer.h"
#include "embed_resources/BootstrapIcons.h"
#include "imgui_internal.h"
#include "misc/cpp/imgui_stdlib.h"

namespace donner::editor {

namespace {

/// Pixel dimensions of the non-square preview cell drawn for each row.
constexpr int kPreviewWidthPx = 42;
constexpr int kPreviewHeightPx = 24;

/// Pixel size of the Bootstrap SVG icons inside the right-aligned row buttons.
constexpr float kAffordanceIconSize = 14.0f;

/// Raster size in device pixels for layer affordance icon textures.
constexpr int kAffordanceIconRasterSizePx = 32;

/// Footer button edge and icon edge, on the editor's 4 px grid (6 and 4 spacing units).
constexpr float kFooterButtonSize = 24.0f;
constexpr float kFooterIconSize = 16.0f;

/// Popup ids for the row context menu and the delete confirmation.
constexpr const char* kRowContextMenuId = "##layer_row_menu";
constexpr const char* kDeletePromptId = "Delete referenced objects?##layers_delete_prompt";

/// Footer height for @p minimumInteractionHeight: one spacing unit above and below a button row,
/// plus the hairline divider.
float FooterHeight(float minimumInteractionHeight) {
  const EditorTheme& theme = EditorTheme::Active();
  return std::max(kFooterButtonSize, minimumInteractionHeight) + theme.space1 * 2.0f;
}

/// Whether @p element or an ancestor is locked; selection-level refusals use the first match.
std::optional<svg::SVGElement> FirstLockedElement(std::span<const svg::SVGElement> elements) {
  for (const svg::SVGElement& element : elements) {
    if (IsLocked(element)) {
      return element;
    }
  }
  return std::nullopt;
}

/// The confirmation text for a delete that @p dependents reference.
std::string DeletePromptMessage(const ElementDependents& dependents) {
  if (!dependents.complete) {
    return "Other objects may reference the selection, but they could not all be counted within "
           "the scan limit (" +
           std::to_string(dependents.count) +
           " found so far). Deleting leaves those references pointing at nothing.";
  }
  const bool one = dependents.count == 1u;
  return std::to_string(dependents.count) + (one ? " object references" : " objects reference") +
         " the selection. Deleting leaves " + (one ? "that reference" : "those references") +
         " pointing at nothing.";
}

enum class LayerAffordanceIcon {
  Visible,
  Hidden,
  Locked,
  Unlocked,
  AddLayer,
  Delete,
};

std::uint64_t LayerAffordanceIconTextureKey(LayerAffordanceIcon icon) {
  constexpr std::uint64_t kIconTextureKeyBase = 0xf500000000000000ull;
  switch (icon) {
    case LayerAffordanceIcon::Visible: return kIconTextureKeyBase + 1u;
    case LayerAffordanceIcon::Hidden: return kIconTextureKeyBase + 2u;
    case LayerAffordanceIcon::Locked: return kIconTextureKeyBase + 3u;
    case LayerAffordanceIcon::Unlocked: return kIconTextureKeyBase + 4u;
    // 5 and 6 are the disclosure chevron variants (see DisclosureChevronTextureKey).
    case LayerAffordanceIcon::AddLayer: return kIconTextureKeyBase + 7u;
    case LayerAffordanceIcon::Delete: return kIconTextureKeyBase + 8u;
  }
  return kIconTextureKeyBase;
}

ResourceLease BootstrapSvgForIcon(LayerAffordanceIcon icon) {
  switch (icon) {
    case LayerAffordanceIcon::Visible: return embedded::kBootstrapEyeSvg;
    case LayerAffordanceIcon::Hidden: return embedded::kBootstrapEyeSlashSvg;
    case LayerAffordanceIcon::Locked: return embedded::kBootstrapLockSvg;
    case LayerAffordanceIcon::Unlocked: return embedded::kBootstrapUnlockSvg;
    case LayerAffordanceIcon::AddLayer: return embedded::kBootstrapPlusLgSvg;
    case LayerAffordanceIcon::Delete: return embedded::kBootstrapTrash3Svg;
  }
  return embedded::kBootstrapEyeSvg;
}

const std::optional<svg::RendererBitmap>& CachedBootstrapIconBitmap(LayerAffordanceIcon icon) {
  switch (icon) {
    case LayerAffordanceIcon::Visible: {
      static const std::optional<svg::RendererBitmap> bitmap = RenderEmbeddedSvgIcon(
          BootstrapSvgForIcon(LayerAffordanceIcon::Visible), kAffordanceIconRasterSizePx);
      return bitmap;
    }
    case LayerAffordanceIcon::Hidden: {
      static const std::optional<svg::RendererBitmap> bitmap = RenderEmbeddedSvgIcon(
          BootstrapSvgForIcon(LayerAffordanceIcon::Hidden), kAffordanceIconRasterSizePx);
      return bitmap;
    }
    case LayerAffordanceIcon::Locked: {
      static const std::optional<svg::RendererBitmap> bitmap = RenderEmbeddedSvgIcon(
          BootstrapSvgForIcon(LayerAffordanceIcon::Locked), kAffordanceIconRasterSizePx);
      return bitmap;
    }
    case LayerAffordanceIcon::Unlocked: {
      static const std::optional<svg::RendererBitmap> bitmap = RenderEmbeddedSvgIcon(
          BootstrapSvgForIcon(LayerAffordanceIcon::Unlocked), kAffordanceIconRasterSizePx);
      return bitmap;
    }
    case LayerAffordanceIcon::AddLayer: {
      static const std::optional<svg::RendererBitmap> bitmap = RenderEmbeddedSvgIcon(
          BootstrapSvgForIcon(LayerAffordanceIcon::AddLayer), kAffordanceIconRasterSizePx);
      return bitmap;
    }
    case LayerAffordanceIcon::Delete: {
      static const std::optional<svg::RendererBitmap> bitmap = RenderEmbeddedSvgIcon(
          BootstrapSvgForIcon(LayerAffordanceIcon::Delete), kAffordanceIconRasterSizePx);
      return bitmap;
    }
  }

  static const std::optional<svg::RendererBitmap> empty;
  return empty;
}

/// Display size (px) of the tree-disclosure chevron drawn in each expandable
/// row. Shared visual with the inspector tree via DisclosureChevron.
constexpr float kDisclosureChevronDisplayPx = 11.0f;

/// Texture-cache key for a shared disclosure chevron mask. Lives in the same
/// high `0xf5..` reserved space as the affordance icons so it can't collide
/// with per-row thumbnail stable ids; the low bit distinguishes the collapsed
/// and expanded variants.
std::uint64_t DisclosureChevronTextureKey(bool expanded) {
  return 0xf500000000000000ull + 5u +
         static_cast<std::uint64_t>(DisclosureChevronTextureVariant(expanded));
}

/// Draw the shared tree-disclosure chevron as a clickable cell. Returns true on
/// click. The chevron points right when collapsed and down when expanded, drawn
/// from the Donner-rendered chevron mask and tinted with the current text color.
bool DrawDisclosureChevronButton(const char* id, bool expanded,
                                 const LayersPanel::IconTextureProvider& iconTextureProvider,
                                 float minimumInteractionHeight) {
  const float targetSize = std::max(ImGui::GetFrameHeight(), minimumInteractionHeight);
  const ImVec2 cellSize(targetSize, targetSize);
  const ImVec2 cellMin = ImGui::GetCursorScreenPos();
  const bool clicked = ImGui::InvisibleButton(id, cellSize);
  if (iconTextureProvider) {
    const std::optional<svg::RendererBitmap>& bitmap = CachedDisclosureChevronBitmap(expanded);
    if (bitmap.has_value()) {
      const LayersPanel::IconTexture iconTexture =
          iconTextureProvider(DisclosureChevronTextureKey(expanded), *bitmap);
      const ImVec2 center(cellMin.x + cellSize.x * 0.5f, cellMin.y + cellSize.y * 0.5f);
      DrawDisclosureChevron(ImGui::GetWindowDrawList(), iconTexture.texture,
                            iconTexture.uvBottomRight, center, kDisclosureChevronDisplayPx,
                            ImGui::GetColorU32(ImGuiCol_Text));
    }
  }
  return clicked;
}

/// Draw @p icon centered in an invisible button of @p buttonSize, tinted with @p tint. The label
/// part of @p id (before any `##`) is the button's accessible name.
bool DrawIconButtonSized(const char* id, LayerAffordanceIcon icon,
                         const LayersPanel::IconTextureProvider& iconTextureProvider,
                         const ImVec2& buttonSize, float iconEdge, ImU32 tint) {
  const ImVec2 iconSize(iconEdge, iconEdge);
  const ImVec2 buttonMin = ImGui::GetCursorScreenPos();
  const bool clicked = ImGui::InvisibleButton(id, buttonSize);
  if (iconTextureProvider) {
    const std::optional<svg::RendererBitmap>& bitmap = CachedBootstrapIconBitmap(icon);
    if (bitmap.has_value()) {
      const LayersPanel::IconTexture iconTexture =
          iconTextureProvider(LayerAffordanceIconTextureKey(icon), *bitmap);
      if (iconTexture.texture != 0) {
        const ImVec2 iconMin(buttonMin.x + (buttonSize.x - iconSize.x) * 0.5f,
                             buttonMin.y + (buttonSize.y - iconSize.y) * 0.5f);
        const ImVec2 iconMax(iconMin.x + iconSize.x, iconMin.y + iconSize.y);
        const ImVec2 uvBottomRight(static_cast<float>(iconTexture.uvBottomRight.x),
                                   static_cast<float>(iconTexture.uvBottomRight.y));
        ImGui::GetWindowDrawList()->AddImage(iconTexture.texture, iconMin, iconMax,
                                             ImVec2(0.0f, 0.0f), uvBottomRight, tint);
      }
    }
  }
  return clicked;
}

bool DrawLayerIconButton(const char* id, LayerAffordanceIcon icon,
                         const LayersPanel::IconTextureProvider& iconTextureProvider,
                         float minimumInteractionHeight) {
  const ImGuiStyle& style = ImGui::GetStyle();
  const ImVec2 buttonSize(
      std::max(kAffordanceIconSize + style.FramePadding.x * 2.0f, minimumInteractionHeight),
      std::max(kAffordanceIconSize + style.FramePadding.y * 2.0f, minimumInteractionHeight));
  return DrawIconButtonSized(id, icon, iconTextureProvider, buttonSize, kAffordanceIconSize,
                             ImGui::GetColorU32(ImGuiCol_Text));
}

/// Draw a footer icon button and record its bounds. A disabled button draws its icon in
/// `textDisabled` and still shows its tooltip on hover. Returns true when an enabled button was
/// clicked.
bool DrawFooterButton(const char* id, LayerAffordanceIcon icon, bool enabled, const char* tooltip,
                      const LayersPanel::IconTextureProvider& iconTextureProvider,
                      const ImVec2& buttonSize, Box2d& bounds) {
  const EditorTheme& theme = EditorTheme::Active();
  const ImVec2 buttonMin = ImGui::GetCursorScreenPos();
  bounds = Box2d::FromXYWH(buttonMin.x, buttonMin.y, buttonSize.x, buttonSize.y);
  ImGui::BeginDisabled(!enabled);
  const bool clicked =
      DrawIconButtonSized(id, icon, iconTextureProvider, buttonSize, kFooterIconSize,
                          enabled ? theme.textPrimary : theme.textDisabled);
  if (enabled && (ImGui::IsItemHovered() || ImGui::IsItemActive())) {
    const ImGuiCol fill = ImGui::IsItemActive() ? ImGuiCol_ButtonActive : ImGuiCol_ButtonHovered;
    ImGui::GetWindowDrawList()->AddRectFilled(
        buttonMin, ImVec2(buttonMin.x + buttonSize.x, buttonMin.y + buttonSize.y),
        ImGui::GetColorU32(fill, 0.6f), theme.radiusControl);
  }
  ImGui::EndDisabled();
  if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
    ImGui::SetTooltip("%s", tooltip);
  }
  return clicked && enabled;
}

/// Whether Duplicate applies to @p selection, with the reason when it does not.
GroupOperationAvailability DuplicateAvailability(const std::vector<svg::SVGElement>& selection,
                                                 bool holdsRoot) {
  if (holdsRoot) {
    return {.canApply = false, .reason = "The document root cannot be duplicated."};
  }
  if (!std::ranges::all_of(selection, CanCloneElement)) {
    return {.canApply = false,
            .reason = "Filter primitives and animations cannot be duplicated on their own."};
  }
  return {.canApply = true};
}

/// Draw a menu item for an action with @p availability. A disabled item explains why with its
/// refusal reason as the tooltip, using the same text as the menu bar. Returns true when clicked.
bool AvailabilityMenuItem(const char* label, const char* shortcut,
                          const GroupOperationAvailability& availability) {
  const bool clicked = ImGui::MenuItem(label, shortcut, false, availability.canApply);
  if (!availability.canApply && !availability.reason.empty() &&
      ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
    ImGui::SetTooltip("%s", availability.reason.c_str());
  }
  return clicked;
}

/// The nearest `<g>` or `<svg>` ancestor of @p row's element, or the element itself when the row
/// is already a group or the root. The row context menu's Select Group target.
svg::SVGElement NearestGroupOrSelf(const LayerTreeRow& row) {
  if (row.kind == LayerRowKind::Group || row.kind == LayerRowKind::Root) {
    return row.element;
  }
  for (std::optional<svg::SVGElement> ancestor = row.element.parentElement(); ancestor.has_value();
       ancestor = ancestor->parentElement()) {
    const svg::ElementType type = ancestor->type();
    if (type == svg::ElementType::G || type == svg::ElementType::SVG) {
      return *ancestor;
    }
  }
  return row.element;
}

/// Draw a transparent-checkerboard background into the rect [min,max), so the
/// preview cell reads as "transparent canvas" behind a thumbnail's rendered
/// pixels (the standard alpha-checkerboard convention). Light/dark 4px squares,
/// clipped to the rounded cell by the caller's surrounding rect. This is plain
/// UI chrome (not a depiction of document geometry), so ImGui draws it.
void DrawCheckerboard(ImDrawList* drawList, const ImVec2& min, const ImVec2& max) {
  constexpr float kCell = 4.0f;
  constexpr ImU32 kLight = IM_COL32(120, 120, 120, 255);
  constexpr ImU32 kDark = IM_COL32(90, 90, 90, 255);
  drawList->AddRectFilled(min, max, kDark);
  int rowParity = 0;
  for (float y = min.y; y < max.y; y += kCell, ++rowParity) {
    const float cellMaxY = std::min(y + kCell, max.y);
    int col = rowParity & 1;
    for (float x = min.x; x < max.x; x += kCell, ++col) {
      if ((col & 1) == 0) {
        continue;
      }
      const float cellMaxX = std::min(x + kCell, max.x);
      drawList->AddRectFilled(ImVec2(x, y), ImVec2(cellMaxX, cellMaxY), kLight);
    }
  }
}

/// Neutral gray used for rows whose computed fill cannot be resolved to a solid
/// color (e.g. `none`, gradients/patterns, or `currentColor` without context).
constexpr css::RGBA kPlaceholderSwatch = css::RGBA(128, 128, 128, 255);

/// Resolve a deterministic preview swatch color from an element's computed fill.
///
/// The swatch is a solid-color UI rect (not a depiction of vector geometry) used
/// only as the fallback when no rendered thumbnail is available - e.g. a row
/// whose subtree has no boundable geometry, or a build with no GL texture
/// context. The real per-row preview is the Donner-rendered raster produced by
/// `svg::Renderer::renderElement` in `refreshSnapshot`.
css::RGBA SwatchColorForElement(const svg::SVGElement& element) {
  const svg::PropertyRegistry& style = element.getComputedStyle();
  const auto fill = style.fill.get();
  if (!fill.has_value()) {
    return kPlaceholderSwatch;
  }
  if (!fill->is<svg::PaintServer::Solid>()) {
    return kPlaceholderSwatch;
  }
  const css::Color& color = fill->get<svg::PaintServer::Solid>().color;
  if (color.hasRGBA()) {
    return color.rgba();
  }
  return kPlaceholderSwatch;
}

ImU32 ToImU32(const css::RGBA& rgba) {
  return IM_COL32(rgba.r, rgba.g, rgba.b, rgba.a);
}

}  // namespace

std::vector<EmbeddedSvgIconRequest> LayersPanelIconPrewarmRequests() {
  return {
      {BootstrapSvgForIcon(LayerAffordanceIcon::Visible), kAffordanceIconRasterSizePx,
       /*tintableMask=*/true},
      {BootstrapSvgForIcon(LayerAffordanceIcon::Hidden), kAffordanceIconRasterSizePx,
       /*tintableMask=*/true},
      {BootstrapSvgForIcon(LayerAffordanceIcon::Locked), kAffordanceIconRasterSizePx,
       /*tintableMask=*/true},
      {BootstrapSvgForIcon(LayerAffordanceIcon::Unlocked), kAffordanceIconRasterSizePx,
       /*tintableMask=*/true},
      {BootstrapSvgForIcon(LayerAffordanceIcon::AddLayer), kAffordanceIconRasterSizePx,
       /*tintableMask=*/true},
      {BootstrapSvgForIcon(LayerAffordanceIcon::Delete), kAffordanceIconRasterSizePx,
       /*tintableMask=*/true},
  };
}

std::vector<std::uint64_t> LayersPanel::SortedSelectionStableIds(const EditorApp& app) {
  std::vector<std::uint64_t> selectionStableIds;
  selectionStableIds.reserve(app.selectedElements().size());
  for (const svg::SVGElement& element : app.selectedElements()) {
    selectionStableIds.push_back(LayerTreeModel::StableIdFor(element));
  }
  donner::CompactSort(selectionStableIds.begin(), selectionStableIds.end());
  return selectionStableIds;
}

LayersPanel::RefusalContext LayersPanel::CurrentRefusalContext(
    const EditorApp& app, std::vector<std::uint64_t> selectionStableIds) {
  // The frame version is not used: playback, preview mouse events and font loads advance it
  // without editing anything. Every editor edit and undo rewrites the source, so the source
  // version advances only for those.
  return RefusalContext{
      .documentGeneration = app.document().documentGeneration(),
      .sourceVersion = app.hasDocument() ? app.document().document().sourceVersion() : 0u,
      .selectionStableIds = std::move(selectionStableIds),
  };
}

void LayersPanel::discardStaleRefusalNotice(const EditorApp& app,
                                            const std::vector<std::uint64_t>& selectionStableIds) {
  // A refusal describes the document and selection it was made for, so an edit, an undo, a new
  // document or a selection change makes it stale.
  RefusalContext context = CurrentRefusalContext(app, selectionStableIds);
  if (context != refusalContext_) {
    refusalNotice_.clear();
    refusalContext_ = std::move(context);
  }
}

void LayersPanel::setRefusalNotice(const EditorApp& app, std::string refusal) {
  refusalNotice_ = std::move(refusal);
  if (!refusalNotice_.empty()) {
    // Refreshes can be skipped while the renderer is busy, so the context the last refresh saw
    // may be older than the state this refusal describes.
    refusalContext_ = CurrentRefusalContext(app, SortedSelectionStableIds(app));
  }
}

void LayersPanel::refreshSnapshot(const EditorApp& app, svg::Renderer* renderer,
                                  ThumbnailRefreshMode mode, bool canvasPresentationCurrent) {
  ++thumbnailRefreshCount_;
  const auto renderStart = std::chrono::steady_clock::now();
  const auto finishTiming = [this, renderStart]() {
    thumbnailRefreshStats_.renderMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - renderStart)
            .count();
  };

  const bool hasDocument = app.hasDocument();
  snapshotHasDocument_ = hasDocument;
  const std::uint64_t documentGeneration = app.document().documentGeneration();
  const std::uint64_t documentFrameVersion = app.document().currentFrameVersion();
  std::vector<std::uint64_t> selectionStableIds = SortedSelectionStableIds(app);

  thumbnailRefreshStats_ = ThumbnailRefreshStats{
      .documentFrameVersion = documentFrameVersion,
  };

  discardStaleRefusalNotice(app, selectionStableIds);
  const bool rebuildSnapshot = modelRefreshRequested_ || !snapshotPrepared_ ||
                               snapshotDocumentGeneration_ != documentGeneration ||
                               snapshotDocumentFrameVersion_ != documentFrameVersion ||
                               snapshotSelectionStableIds_ != selectionStableIds;
  if (rebuildSnapshot) {
    model_.refresh(app);
    thumbnailRefreshStats_.snapshotRebuildCount = 1u;
    swatchByStableId_.clear();

    std::unordered_set<std::uint64_t> liveStableIds;
    liveStableIds.reserve(model_.rows().size());
    for (const LayerTreeRow& row : model_.rows()) {
      liveStableIds.insert(row.stableId);
      swatchByStableId_.emplace(row.stableId, SwatchColorForElement(row.element));
    }
    // Keep the previous non-empty thumbnail for a live row when an idle refresh
    // transiently misses renderable geometry; otherwise rows can flash back to
    // the fallback swatch until the next successful refresh.
    for (auto it = thumbnailByStableId_.begin(); it != thumbnailByStableId_.end();) {
      if (liveStableIds.count(it->first) == 0) {
        it = thumbnailByStableId_.erase(it);
      } else {
        ++it;
      }
    }

    snapshotPrepared_ = true;
    modelRefreshRequested_ = false;
    snapshotDocumentGeneration_ = documentGeneration;
    snapshotDocumentFrameVersion_ = documentFrameVersion;
    snapshotSelectionStableIds_ = std::move(selectionStableIds);
    thumbnailQueuePrepared_ = false;

    startPendingRename(documentFrameVersion);

    // Drop stale keyboard/range anchors if the rebuilt model is shorter.
    if (activeRowIndex_.has_value() && *activeRowIndex_ >= model_.rows().size()) {
      activeRowIndex_.reset();
    }
    if (anchorRowIndex_.has_value() && *anchorRowIndex_ >= model_.rows().size()) {
      anchorRowIndex_.reset();
    }
  }

  thumbnailRefreshStats_.rowCount = model_.rows().size();
  if (!hasDocument) {
    thumbnailByStableId_.clear();
    pendingThumbnails_.clear();
    pendingThumbnailCursor_ = 0;
    thumbnailQueuePrepared_ = false;
    finishTiming();
    return;
  }

  const bool thumbnailRenderingRequested = mode != ThumbnailRefreshMode::SwatchesOnly;
  const bool renderThumbnails =
      thumbnailRenderingRequested &&
      (canvasPresentationCurrent || !app.document().document().hasPendingRenderInvalidation());
  const Vector2i thumbnailMaxSizePx(kPreviewWidthPx, kPreviewHeightPx);
  if (thumbnailRenderingRequested && !renderThumbnails) {
    thumbnailRefreshStats_.skippedForCanvasInvalidationCount = model_.rows().size();
    thumbnailQueuePrepared_ = false;
    finishTiming();
    return;
  }
  if (!thumbnailQueuePrepared_) {
    pendingThumbnails_.clear();
    pendingThumbnailCursor_ = 0;
    thumbnailQueueBaseReusedCount_ = 0;
    pendingThumbnails_.reserve(model_.rows().size());
    for (const LayerTreeRow& row : model_.rows()) {
      ++thumbnailCacheInspectionCountForTesting_;
      const auto thumbnailIt = thumbnailByStableId_.find(row.stableId);
      if (thumbnailIt != thumbnailByStableId_.end() &&
          thumbnailIt->second.documentFrameVersion == documentFrameVersion &&
          thumbnailIt->second.maxSizePx == thumbnailMaxSizePx) {
        ++thumbnailQueueBaseReusedCount_;
      } else {
        pendingThumbnails_.push_back(
            PendingThumbnail{.stableId = row.stableId, .element = row.element});
      }
    }
    thumbnailQueuePrepared_ = true;
  }

  thumbnailRefreshStats_.reusedCount = thumbnailQueueBaseReusedCount_ + pendingThumbnailCursor_;
  thumbnailRefreshStats_.deferredCount = pendingThumbnails_.size() - pendingThumbnailCursor_;
  if (!thumbnailRenderingRequested) {
    finishTiming();
    return;
  }

  std::optional<svg::Renderer> fallbackRenderer;
  if (renderer == nullptr) {
    fallbackRenderer.emplace(CreateSerialRenderer());
    renderer = &*fallbackRenderer;
  }

  const std::size_t remaining = pendingThumbnails_.size() - pendingThumbnailCursor_;
  const std::size_t renderCount = mode == ThumbnailRefreshMode::RenderIncremental
                                      ? std::min<std::size_t>(1u, remaining)
                                      : remaining;
  for (std::size_t i = 0; i < renderCount; ++i) {
    const PendingThumbnail& pending = pendingThumbnails_[pendingThumbnailCursor_++];
    // Render the row's element subtree to a real RGBA thumbnail through the
    // Donner renderer. Rows whose subtree has no boundable geometry come back
    // empty and fall back to the swatch.
    ++thumbnailRefreshStats_.renderedCount;
    ++thumbnailRenderAttemptCount_;
    CachedThumbnail& cacheEntry = thumbnailByStableId_[pending.stableId];
    cacheEntry.documentFrameVersion = thumbnailRefreshStats_.documentFrameVersion;
    cacheEntry.maxSizePx = thumbnailMaxSizePx;
    // The renderer decides whether the row lands in a GPU texture or in CPU pixels; the upload
    // path below reads whichever one came back. Never read pixels back here: on a GPU backend
    // that would cost a readback plus a re-upload per row.
    svg::RendererImage thumbnail = renderer->renderElement(pending.element, thumbnailMaxSizePx);
    if (!thumbnail.empty()) {
      cacheEntry.image = std::move(thumbnail);
    }
  }
  thumbnailRefreshStats_.deferredCount = pendingThumbnails_.size() - pendingThumbnailCursor_;
  finishTiming();
}

std::optional<std::size_t> LayersPanel::rowIndexForStableId(std::uint64_t stableId) const {
  const std::vector<LayerTreeRow>& rows = model_.rows();
  for (std::size_t i = 0; i < rows.size(); ++i) {
    if (rows[i].stableId == stableId) {
      return i;
    }
  }
  return std::nullopt;
}

bool LayersPanel::hasThumbnailOrSwatch(std::uint64_t stableId) const {
  return swatchByStableId_.count(stableId) != 0;
}

bool LayersPanel::hasThumbnailRenderDemand() const {
  return thumbnailQueuePrepared_ && pendingThumbnailCursor_ < pendingThumbnails_.size();
}

std::optional<css::RGBA> LayersPanel::rowFallbackSwatch(std::uint64_t stableId) const {
  const auto it = swatchByStableId_.find(stableId);
  if (it == swatchByStableId_.end()) {
    return std::nullopt;
  }
  return it->second;
}

const svg::RendererImage* LayersPanel::rowThumbnail(std::uint64_t stableId) const {
  const auto it = thumbnailByStableId_.find(stableId);
  if (it == thumbnailByStableId_.end() || it->second.image.empty()) {
    return nullptr;
  }
  return &it->second.image;
}

bool LayersPanel::consumeSelectionChanged() {
  const bool changed = selectionChanged_;
  selectionChanged_ = false;
  return changed;
}

bool LayersPanel::consumeQueuedMutation() {
  const bool queued = mutationQueued_;
  mutationQueued_ = false;
  return queued;
}

void LayersPanel::setLockedRejectionFlash(std::optional<LayersLockedRejectionFlash> flash) {
  lockedRejectionFlash_ = std::move(flash);
}

std::optional<std::size_t> LayersPanel::flashedRowIndex() const {
  if (!lockedRejectionFlash_.has_value() || lockedRejectionFlash_->intensity <= 0.0f) {
    return std::nullopt;
  }
  const std::vector<LayerTreeRow>& rows = model_.rows();
  for (std::size_t i = 0; i < rows.size(); ++i) {
    if (rows[i].element == lockedRejectionFlash_->element) {
      return i;
    }
  }
  return std::nullopt;
}

void LayersPanel::noteRowHovered(std::optional<std::size_t> rowIndex) {
  const std::vector<LayerTreeRow>& rows = model_.rows();
  if (!rowIndex.has_value() || *rowIndex >= rows.size()) {
    hoveredElement_.reset();
    return;
  }
  hoveredElement_ = rows[*rowIndex].element;
}

void LayersPanel::handleRowClick(EditorApp& app, std::size_t rowIndex, ClickModifiers mods) {
  const std::vector<LayerTreeRow>& rows = model_.rows();
  if (rowIndex >= rows.size()) {
    return;
  }

  if (mods.shift && anchorRowIndex_.has_value() && *anchorRowIndex_ < rows.size()) {
    // Range select across the visible rows from the anchor to this row.
    const std::size_t lo = std::min(*anchorRowIndex_, rowIndex);
    const std::size_t hi = std::max(*anchorRowIndex_, rowIndex);
    std::vector<svg::SVGElement> rangeSelection;
    rangeSelection.reserve(hi - lo + 1);
    for (std::size_t i = lo; i <= hi; ++i) {
      rangeSelection.push_back(rows[i].element);
    }
    app.setSelection(std::move(rangeSelection));
  } else if (mods.ctrl) {
    app.toggleInSelection(rows[rowIndex].element);
    anchorRowIndex_ = rowIndex;
  } else {
    app.setSelection(rows[rowIndex].element);
    anchorRowIndex_ = rowIndex;
  }

  activeRowIndex_ = rowIndex;
  selectionChanged_ = true;
}

void LayersPanel::handleEyeClick(EditorApp& app, std::size_t rowIndex) {
  const std::vector<LayerTreeRow>& rows = model_.rows();
  if (rowIndex >= rows.size()) {
    return;
  }
  app.setElementVisible(rows[rowIndex].element, !rows[rowIndex].isVisible);
  // A show/hide toggle queues a DOM mutation but does not change the selection,
  // so it produces no `selectionChanged_` signal. Flag it separately so the
  // shell flushes the queued mutation and re-renders - otherwise the canvas
  // keeps showing the pre-toggle frame (the "hidden layer ghost" QA report).
  mutationQueued_ = true;
}

void LayersPanel::handleLockClick(EditorApp& app, std::size_t rowIndex) {
  const std::vector<LayerTreeRow>& rows = model_.rows();
  if (rowIndex >= rows.size()) {
    return;
  }
  const bool locking = !rows[rowIndex].isLocked;
  const std::size_t selectionSizeBefore = app.selectedElements().size();
  app.setElementLocked(rows[rowIndex].element, locking);
  if (locking && app.selectedElements().size() != selectionSizeBefore) {
    selectionChanged_ = true;
  }
  mutationQueued_ = true;
}

bool LayersPanel::handleRowRename(EditorApp& app, std::size_t rowIndex, std::string_view newId) {
  const std::vector<LayerTreeRow>& rows = model_.rows();
  if (rowIndex >= rows.size()) {
    return false;
  }
  // Select the row's element (you rename the thing you double-clicked), then run
  // the shared DOM-level rename engine, which also repoints references.
  app.setSelection(rows[rowIndex].element);
  selectionChanged_ = true;
  const bool renamed = app.renameSelectedElement(newId);
  mutationQueued_ = mutationQueued_ || renamed;
  return renamed;
}

bool LayersPanel::handleRowReorder(EditorApp& app, std::size_t fromIndex, std::size_t toIndex) {
  const std::vector<LayerTreeRow>& rows = model_.rows();
  if (fromIndex >= rows.size() || toIndex >= rows.size() || fromIndex == toIndex) {
    return false;
  }
  const svg::SVGElement moved = rows[fromIndex].element;
  const svg::SVGElement target = rows[toIndex].element;

  // Drop semantics on the flat row list: place `moved` at the target row's slot.
  // Dragging up (toIndex < fromIndex) inserts `moved` immediately before the
  // target; dragging down inserts it immediately after (i.e. before the target's
  // next sibling, or appends). reorderElementBeforeSibling rejects the move when
  // the two rows are not siblings of the same parent.
  std::optional<svg::SVGElement> referenceSibling;
  if (toIndex < fromIndex) {
    referenceSibling = target;
  } else {
    referenceSibling = target.nextSibling();
  }
  if (app.reorderElementBeforeSibling(moved, referenceSibling)) {
    app.setSelection(moved);
    selectionChanged_ = true;
    mutationQueued_ = true;
    return true;
  }
  return false;
}

bool LayersPanel::handleRowZOrder(EditorApp& app, std::size_t rowIndex,
                                  EditorApp::ZOrder direction) {
  const std::vector<LayerTreeRow>& rows = model_.rows();
  if (rowIndex >= rows.size()) {
    return false;
  }
  // Select the row's element, then run the shared paint-order engine (same path
  // as the canvas Arrange menu and the Cmd+[ / Cmd+] shortcuts).
  app.setSelection(rows[rowIndex].element);
  selectionChanged_ = true;
  const bool reordered = app.reorderSelectedElement(direction);
  mutationQueued_ = mutationQueued_ || reordered;
  return reordered;
}

LayersPanel::SelectionActions LayersPanel::selectionActions(const EditorApp& app) {
  SelectionActions actions;
  const std::vector<svg::SVGElement>& selection = app.selectedElements();
  if (app.hasDocument() && !selection.empty()) {
    const svg::SVGElement root = app.document().document().svgElement();
    const bool holdsRoot = std::ranges::find(selection, root) != selection.end();
    actions.canDelete = !holdsRoot || selection.size() > 1u;
    actions.duplicate = DuplicateAvailability(selection, holdsRoot);
  }
  actions.group = app.groupSelectionAvailability();
  actions.ungroup = app.ungroupSelectionAvailability();
  return actions;
}

bool LayersPanel::refuseIfSelectionLocked(const EditorApp& app) {
  if (const std::optional<svg::SVGElement> locked = FirstLockedElement(app.selectedElements())) {
    lockedRejectionRequest_ = *locked;
    return true;
  }
  return false;
}

std::optional<svg::SVGElement> LayersPanel::consumeLockedRejectionRequest() {
  return std::exchange(lockedRejectionRequest_, std::nullopt);
}

LayersPanel::DeleteRequestResult LayersPanel::requestDeleteSelection(EditorApp& app) {
  cancelPendingDelete();
  refusalNotice_.clear();
  deferredDeleteSelection_.reset();
  if (!selectionActions(app).canDelete) {
    return DeleteRequestResult::NothingToDelete;
  }
  if (refuseIfSelectionLocked(app)) {
    return DeleteRequestResult::RefusedLocked;
  }
  if (toolSessionHooks_.isLive && toolSessionHooks_.end && toolSessionHooks_.isLive()) {
    deferredDeleteSelection_ = app.selectedElements();
    return DeleteRequestResult::DeferredUntilToolSessionEnds;
  }
  return deleteCheckedSelection(app);
}

std::optional<LayersPanel::DeleteRequestResult> LayersPanel::finishDeferredDelete(EditorApp& app) {
  if (!deferredDeleteSelection_.has_value()) {
    return std::nullopt;
  }
  const std::vector<svg::SVGElement> selection = std::move(*deferredDeleteSelection_);
  deferredDeleteSelection_.reset();
  toolSessionHooks_.end();
  if (app.selectedElements() != selection) {
    return DeleteRequestResult::NothingToDelete;
  }
  return deleteCheckedSelection(app);
}

LayersPanel::DeleteRequestResult LayersPanel::deleteCheckedSelection(EditorApp& app) {
  const ElementDependents dependents = app.deletionDependents(dependentScanLimits_);
  if (dependents.count > 0u || !dependents.complete) {
    pendingDeletePrompt_ =
        DeletePrompt{.dependents = dependents, .message = DeletePromptMessage(dependents)};
    pendingDeleteSelection_ = app.selectedElements();
    return DeleteRequestResult::NeedsConfirmation;
  }

  if (!app.deleteSelectionWithUndo()) {
    return DeleteRequestResult::NothingToDelete;
  }
  mutationQueued_ = true;
  selectionChanged_ = true;
  return DeleteRequestResult::Deleted;
}

bool LayersPanel::confirmPendingDelete(EditorApp& app) {
  if (!pendingDeletePrompt_.has_value()) {
    return false;
  }
  const bool selectionUnchanged = pendingDeleteSelection_ == app.selectedElements();
  cancelPendingDelete();
  if (!selectionUnchanged || refuseIfSelectionLocked(app) || !app.deleteSelectionWithUndo()) {
    return false;
  }
  mutationQueued_ = true;
  selectionChanged_ = true;
  return true;
}

void LayersPanel::cancelPendingDelete() {
  pendingDeletePrompt_.reset();
  pendingDeleteSelection_.clear();
  deletePromptPopupOpened_ = false;
}

LayersPanel::ActionAvailability LayersPanel::addLayerAvailability(const EditorApp& app) {
  if (!app.hasDocument()) {
    return {.canApply = false, .reason = "Open a document to add layers."};
  }
  if (!app.document().document().hasSourceStore()) {
    return {.canApply = false, .reason = "This document has no editable source."};
  }
  return {.canApply = true};
}

bool LayersPanel::handleAddLayer(EditorApp& app) {
  refusalNotice_.clear();
  // A new layer goes under the editing scope or the document root; a lock there refuses it with
  // the same flash as other locked edits.
  if (app.hasDocument()) {
    const svg::SVGElement parent =
        app.editingScope().value_or(app.document().document().svgElement());
    if (const std::optional<svg::SVGElement> locked = LockedAncestor(parent)) {
      lockedRejectionRequest_ = *locked;
      return false;
    }
  }
  std::string refusal;
  const std::optional<svg::SVGElement> layer = app.addLayer(dependentScanLimits_, &refusal);
  setRefusalNotice(app, std::move(refusal));
  if (!layer.has_value()) {
    return false;
  }
  pendingRenameElement_ = *layer;
  pendingRenameFrameVersion_ = app.document().currentFrameVersion();
  mutationQueued_ = true;
  selectionChanged_ = true;
  return true;
}

bool LayersPanel::handleDuplicateSelection(EditorApp& app) {
  refusalNotice_.clear();
  if (!selectionActions(app).duplicate.canApply || refuseIfSelectionLocked(app)) {
    return false;
  }
  std::string refusal;
  const bool duplicated = app.duplicateSelection(dependentScanLimits_, &refusal);
  setRefusalNotice(app, std::move(refusal));
  if (!duplicated) {
    return false;
  }
  mutationQueued_ = true;
  selectionChanged_ = true;
  return true;
}

bool LayersPanel::handleGroupSelection(EditorApp& app, bool ungroup) {
  const GroupOperationAvailability availability =
      ungroup ? app.ungroupSelectionAvailability() : app.groupSelectionAvailability();
  if (!availability.canApply) {
    return false;
  }
  const bool queued = ungroup ? app.ungroupSelection() : app.groupSelection();
  if (queued) {
    mutationQueued_ = true;
    selectionChanged_ = true;
  }
  return queued;
}

bool LayersPanel::hasKeyboardFocus() const {
  if (ImGui::GetCurrentContext() == nullptr || ImGui::GetFrameCount() - keyboardFocusFrame_ > 1) {
    return false;
  }
  // Children and popups chain to the window that opened them through ParentWindow.
  for (const ImGuiWindow* window = GImGui->NavWindow; window != nullptr;
       window = window->ParentWindow) {
    if (window->ID == hostWindowId_) {
      return true;
    }
  }
  return false;
}

void LayersPanel::startPendingRename(std::uint64_t documentFrameVersion) {
  // Start the inline rename of a just-added layer once its row exists. A newer document frame
  // without the row (the add failed, or its parent row is collapsed) abandons the rename.
  if (!pendingRenameElement_.has_value()) {
    return;
  }
  const std::uint64_t pendingStableId = LayerTreeModel::StableIdFor(*pendingRenameElement_);
  if (rowIndexForStableId(pendingStableId).has_value()) {
    beginRename(pendingStableId);
    pendingRenameElement_.reset();
  } else if (documentFrameVersion > pendingRenameFrameVersion_) {
    pendingRenameElement_.reset();
  }
}

void LayersPanel::forwardLockedRejectionRequest(
    const std::function<void(const svg::SVGElement&)>& flash) {
  if (const std::optional<svg::SVGElement> locked = consumeLockedRejectionRequest()) {
    flash(*locked);
  }
}

void LayersPanel::openRowContextMenu(std::uint64_t stableId) {
  contextMenuOpenRequest_ = stableId;
}

std::string_view LayersPanel::emptyStateMessage() const {
  if (!model_.rows().empty()) {
    return {};
  }
  return snapshotHasDocument_ ? "(empty document)" : "(no document)";
}

void LayersPanel::beginRename(std::uint64_t stableId) {
  if (const auto rowIndex = rowIndexForStableId(stableId); rowIndex.has_value()) {
    renamingStableId_ = stableId;
    renameBuffer_ = model_.rows()[*rowIndex].displayName;
    renameFocusPending_ = true;
  }
}

void LayersPanel::render(EditorApp* liveApp, const ThumbnailTextureProvider& textureProvider,
                         const IconTextureProvider& iconTextureProvider,
                         float minimumInteractionHeight,
                         const ThumbnailTextureSnapshotProvider& textureSnapshotProvider) {
  contextMenuStableId_.reset();

  // Rows scroll in their own region so the footer stays pinned to the bottom of the panel.
  ImGui::BeginChild(kRowsChildId, ImVec2(0.0f, -FooterHeight(minimumInteractionHeight)));
  const std::vector<LayerTreeRow>& rows = model_.rows();
  if (rows.empty()) {
    const std::string_view emptyMessage = emptyStateMessage();
    ImGui::TextDisabled("%.*s", static_cast<int>(emptyMessage.size()), emptyMessage.data());
  }

  constexpr float kPreviewWidth = static_cast<float>(kPreviewWidthPx);
  constexpr float kPreviewHeight = static_cast<float>(kPreviewHeightPx);
  constexpr float kIndentStep = 14.0f;
  const float rowHeight = std::max(kPreviewHeight, minimumInteractionHeight);
  ImDrawList* drawList = ImGui::GetWindowDrawList();

  // The visible row (if any) whose element matches the active locked-rejection
  // flash. Its background flashes red in sync with the canvas outline flash; the
  // alpha tracks the flash fade intensity.
  const std::optional<std::size_t> flashRowIndex = flashedRowIndex();

  std::optional<std::size_t> hoveredRowIndex;
  for (std::size_t i = 0; i < rows.size(); ++i) {
    const LayerTreeRow& row = rows[i];
    ImGui::PushID(static_cast<int>(static_cast<std::uint32_t>(row.stableId)));

    // For the flashed row, capture the row's top-left in screen space and split
    // the draw list so the red highlight rect lands *behind* the row content
    // (chevron, preview, label, affordances). The rect is filled after the row
    // is laid out, when its full height is known. This is plain UI chrome (a row
    // background), not a depiction of vector artwork - see CLAUDE.md "No
    // Rendering Vector Graphics With ImGui".
    const bool isFlashRow = flashRowIndex.has_value() && *flashRowIndex == i;
    const ImVec2 rowFlashTopLeft = ImGui::GetCursorScreenPos();
    if (isFlashRow) {
      drawList->ChannelsSplit(2);
      drawList->ChannelsSetCurrent(1);
    }

    const float indent = static_cast<float>(row.depth) * kIndentStep;
    ImGui::Dummy(ImVec2(indent, 0.0f));
    ImGui::SameLine(0.0f, 0.0f);

    // Disclosure chevron for rows with children; clicking toggles expansion in
    // the owned model. A non-expandable row gets a same-width spacer so names
    // stay aligned.
    if (row.hasChildren) {
      if (DrawDisclosureChevronButton("##layer_disclosure", row.isExpanded, iconTextureProvider,
                                      minimumInteractionHeight)) {
        model_.toggleExpanded(row.stableId);
        modelRefreshRequested_ = true;
      }
    } else {
      ImGui::Dummy(ImVec2(std::max(ImGui::GetFrameHeight(), minimumInteractionHeight), 0.0f));
    }
    ImGui::SameLine();

    // Preview cell. The cell shows the row's Donner-rendered thumbnail
    // (the element subtree rasterized in refreshSnapshot, uploaded to an ImGui
    // texture by the shell-provided textureProvider and blitted via
    // ImGui::Image) over a transparent-canvas checkerboard. ImGui never draws
    // the vector geometry itself - only the Donner-produced texture. Rows with
    // no rendered thumbnail (or no GL texture context) fall back to the
    // deterministic fill swatch. See CLAUDE.md "No Rendering Vector Graphics
    // With ImGui".
    const ImVec2 slotCellMin = ImGui::GetCursorScreenPos();
    const ImVec2 slotMin(slotCellMin.x, slotCellMin.y + (rowHeight - kPreviewHeight) * 0.5f);
    const ImVec2 slotMax(slotMin.x + kPreviewWidth, slotMin.y + kPreviewHeight);
    const svg::RendererImage* thumbnailImage = nullptr;
    ThumbnailTexture thumbnailTexture;
    if (const auto thumbnailIt = thumbnailByStableId_.find(row.stableId);
        thumbnailIt != thumbnailByStableId_.end() && !thumbnailIt->second.image.empty()) {
      const svg::RendererImage& image = thumbnailIt->second.image;
      // A GPU-resident row goes straight to the texture uploader; only a CPU-resident row has
      // pixels to hand over, and asking a GPU-resident one for them would read the texture back.
      if (textureSnapshotProvider && image.textureSnapshot() != nullptr) {
        thumbnailImage = &image;
        thumbnailTexture = textureSnapshotProvider(row.stableId, image.textureSnapshot());
      } else if (textureProvider && image.textureSnapshot() == nullptr) {
        thumbnailImage = &image;
        thumbnailTexture = textureProvider(row.stableId, image.bitmap());
      }
    }

    ImVec2 thumbnailSize(kPreviewHeight, kPreviewHeight);
    if (thumbnailTexture.texture != 0 && thumbnailImage != nullptr) {
      const Vector2i dimensions = thumbnailImage->dimensions();
      thumbnailSize = ImVec2(std::min(kPreviewWidth, static_cast<float>(dimensions.x)),
                             std::min(kPreviewHeight, static_cast<float>(dimensions.y)));
    }

    const ImVec2 swatchMin(slotMin.x + (kPreviewWidth - thumbnailSize.x) * 0.5f,
                           slotMin.y + (kPreviewHeight - thumbnailSize.y) * 0.5f);
    const ImVec2 swatchMax(swatchMin.x + thumbnailSize.x, swatchMin.y + thumbnailSize.y);
    // Transparent-canvas checkerboard behind every rendered thumbnail, clipped
    // to the variable-sized preview rect so the visible cell follows the
    // element content aspect ratio.
    drawList->PushClipRect(swatchMin, swatchMax, /*intersect_with_current=*/true);
    DrawCheckerboard(drawList, swatchMin, swatchMax);
    drawList->PopClipRect();

    if (thumbnailTexture.texture != 0) {
      // Blit the Donner-rendered thumbnail texture over the checkerboard.
      const ImVec2 uvTopLeft(0.0f, 0.0f);
      const ImVec2 uvBottomRight(static_cast<float>(thumbnailTexture.uvBottomRight.x),
                                 static_cast<float>(thumbnailTexture.uvBottomRight.y));
      drawList->AddImage(thumbnailTexture.texture, swatchMin, swatchMax, uvTopLeft, uvBottomRight);
      drawList->AddRect(swatchMin, swatchMax, IM_COL32(255, 255, 255, 60), 3.0f);
    } else {
      // No rendered thumbnail available: draw the deterministic fill swatch over
      // the checkerboard. When the swatch is opaque it hides the checker; a
      // translucent/none fill lets the transparent backdrop show through.
      const auto swatchIt = swatchByStableId_.find(row.stableId);
      const css::RGBA swatch =
          swatchIt != swatchByStableId_.end() ? swatchIt->second : kPlaceholderSwatch;
      drawList->AddRectFilled(swatchMin, swatchMax, ToImU32(swatch), 3.0f);
      drawList->AddRect(swatchMin, swatchMax, IM_COL32(255, 255, 255, 60), 3.0f);
    }
    ImGui::Dummy(ImVec2(slotMax.x - slotMin.x, rowHeight));
    ImGui::SameLine();

    // Selection highlight. Only a *truly* selected row gets the filled row
    // highlight. A group that merely contains the selection (partial) gets a
    // subtle left-edge accent bar instead (drawn after the row), so selecting a
    // nested shape no longer paints every ancestor group - down to the
    // top-level `<g>[0]` - as if it were selected. That ancestor-fill was the
    // "selection defaults to the top <g>[0] at all times" report.
    const bool partialOnly = row.isPartiallySelected && !row.isSelected;
    const bool selected = row.isSelected;
    // Subtle hover/active tint for the row: the stock ImGui header-hover fill is
    // too bright for a dense layer list, so scale its alpha well down. These
    // derive from the EditorTheme surface ramp via the active
    // ImGui style, preserving the W10 subtle-hover subtlety.
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered,
                          ImGui::GetColorU32(ImGuiCol_HeaderHovered, 0.28f));
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImGui::GetColorU32(ImGuiCol_HeaderActive, 0.45f));
    // A truly selected row reads as accent-at-22%-fill rather than the neutral
    // surface (selection is a tinted fill, never a
    // solid accent). Only the selected fill is re-tinted; unselected rows keep
    // the neutral ramp, so the accent stays reserved for real selection.
    int pushedRowColors = 2;
    if (selected) {
      ImVec4 selectionFill = ImGui::ColorConvertU32ToFloat4(EditorTheme::Active().accentDefault);
      selectionFill.w = EditorTheme::Active().selectionFillAlpha;
      ImGui::PushStyleColor(ImGuiCol_Header, selectionFill);
      ++pushedRowColors;
    }
    const bool isRenamingThisRow =
        renamingStableId_.has_value() && *renamingStableId_ == row.stableId;
    if (isRenamingThisRow) {
      // Inline rename: draw an edit field in place of the row label. Commit on
      // Enter (DOM-level rename via the shared engine), cancel on focus loss or
      // Escape. Donner owns the id change; ImGui only hosts the text field.
      if (renameFocusPending_) {
        ImGui::SetKeyboardFocusHere();
        renameFocusPending_ = false;
      }
      ImGui::SetNextItemWidth(-FLT_MIN);
      const bool committed = ImGui::InputText(
          "##layer_row_rename", &renameBuffer_,
          ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
      const bool deactivated = ImGui::IsItemDeactivated();
      if (committed && liveApp != nullptr) {
        handleRowRename(*liveApp, i, renameBuffer_);
        renamingStableId_.reset();
      } else if (deactivated) {
        renamingStableId_.reset();  // Focus lost or Escape: abandon the edit.
      }
    } else {
      // AllowOverlap so the right-aligned eye/lock buttons (drawn after this
      // full-width Selectable) actually receive clicks - without it the
      // SpanAllColumns Selectable claims the whole row's hit area and the
      // buttons are dead.
      const ImVec2 labelMin = ImGui::GetCursorScreenPos();
      if (ImGui::Selectable("##layer_row_select", selected,
                            ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap,
                            ImVec2(0.0f, rowHeight))) {
        if (liveApp != nullptr) {
          ClickModifiers mods{
              .shift = ImGui::GetIO().KeyShift,
              .ctrl = ImGui::GetIO().KeyCtrl || ImGui::GetIO().KeySuper,
          };
          handleRowClick(*liveApp, i, mods);
        }
      }
      const ImVec2 labelPos(labelMin.x,
                            slotCellMin.y + (rowHeight - ImGui::GetTextLineHeight()) * 0.5f);
      drawList->AddText(labelPos, ImGui::GetColorU32(ImGuiCol_Text), row.displayName.c_str());
      // Track the hovered row so the canvas/source panes can highlight the
      // element under the cursor, mirroring source-pane hover. `IsItemHovered`
      // here refers to the row's selectable just drawn.
      if (ImGui::IsItemHovered()) {
        hoveredRowIndex = i;
        if (ImGui::IsMouseDoubleClicked(0) && liveApp != nullptr) {
          beginRename(row.stableId);  // Double-click to rename inline.
        }
      }

      // Drag-to-reorder: the row is a drag source carrying its visible index and
      // a drop target that issues a DOM move via the shared reorder engine.
      if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_None)) {
        const std::size_t payloadIndex = i;
        ImGui::SetDragDropPayload("DND_LAYER_ROW", &payloadIndex, sizeof(payloadIndex));
        ImGui::TextUnformatted(row.displayName.c_str());
        ImGui::EndDragDropSource();
      }
      if (ImGui::BeginDragDropTarget()) {
        if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("DND_LAYER_ROW")) {
          std::size_t fromIndex = 0;
          std::memcpy(&fromIndex, payload->Data, sizeof(fromIndex));
          if (liveApp != nullptr) {
            handleRowReorder(*liveApp, fromIndex, i);
          }
        }
        ImGui::EndDragDropTarget();
      }
    }
    ImGui::PopStyleColor(pushedRowColors);
    // Subtle partial-selection affordance: a thin accent bar at the row's left
    // edge marks a group that contains the selection, without the loud
    // full-row highlight a real selection gets. The bar uses the real accent
    // (the EditorTheme selection token), not the neutral header surface.
    if (partialOnly) {
      const ImU32 accent = WithAlpha(EditorTheme::Active().accentDefault, 230);
      const ImVec2 barMin(ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMin().x,
                          slotCellMin.y);
      const ImVec2 barMax(barMin.x + 2.0f, slotCellMin.y + rowHeight);
      drawList->AddRectFilled(barMin, barMax, accent, 1.0f);
    }

    // Right-aligned per-row affordances: a visibility (eye) toggle and a lock
    // toggle. Drawn after the Selectable so they paint on top and capture
    // clicks before the row's selection hit area. Both funnel through the
    // shared handleEyeClick / handleLockClick seams (the same path the context
    // menu uses) and are dropped when the worker owns the document (liveApp ==
    // nullptr), mirroring the selection-click guard.
    const LayerAffordanceIcon eyeIcon =
        row.isVisible ? LayerAffordanceIcon::Visible : LayerAffordanceIcon::Hidden;
    const LayerAffordanceIcon lockIcon =
        row.isLocked ? LayerAffordanceIcon::Locked : LayerAffordanceIcon::Unlocked;
    const ImGuiStyle& style = ImGui::GetStyle();
    const float buttonWidth =
        std::max(kAffordanceIconSize + style.FramePadding.x * 2.0f, minimumInteractionHeight);
    const float affordancesWidth = buttonWidth * 2.0f + style.ItemSpacing.x;
    ImGui::SameLine();
    ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - affordancesWidth);
    if (DrawLayerIconButton("##layer_eye", eyeIcon, iconTextureProvider,
                            minimumInteractionHeight) &&
        liveApp != nullptr) {
      handleEyeClick(*liveApp, i);
    }
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("%s", row.isVisible ? "Hide layer" : "Show layer");
    }
    ImGui::SameLine();
    if (DrawLayerIconButton("##layer_lock", lockIcon, iconTextureProvider,
                            minimumInteractionHeight) &&
        liveApp != nullptr) {
      handleLockClick(*liveApp, i);
    }
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("%s", row.isLocked ? "Unlock layer" : "Lock layer");
    }

    // Right-click anywhere on the row opens its context menu. The menu acts on the selection, so a
    // right-click on an unselected row selects it first, like a plain click.
    const ImVec2 rowMin(ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMin().x,
                        rowFlashTopLeft.y);
    const ImVec2 rowMax(ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x,
                        rowFlashTopLeft.y + rowHeight);
    if (liveApp != nullptr && ImGui::IsWindowHovered() &&
        ImGui::IsMouseHoveringRect(rowMin, rowMax) &&
        ImGui::IsMouseReleased(ImGuiMouseButton_Right)) {
      if (!row.isSelected) {
        handleRowClick(*liveApp, i, ClickModifiers{});
      }
      openRowContextMenu(row.stableId);
    }
    if (contextMenuOpenRequest_ == row.stableId) {
      ImGui::OpenPopup(kRowContextMenuId);
      contextMenuOpenRequest_.reset();
    }
    if (ImGui::BeginPopup(kRowContextMenuId)) {
      contextMenuStableId_ = row.stableId;
      renderRowContextMenu(liveApp, i);
      ImGui::EndPopup();
    }

    // Paint the locked-rejection flash behind the flashed row, then merge the
    // split channels so the red background sits under the row content. The red
    // matches the canvas outline flash color family (RGBA 0xFF,0x1A,0x1A); its
    // alpha scales with the flash fade intensity (1 -> 0).
    if (isFlashRow) {
      drawList->ChannelsSetCurrent(0);
      const float flashIntensity =
          std::clamp(lockedRejectionFlash_ ? lockedRejectionFlash_->intensity : 0.0f, 0.0f, 1.0f);
      const ImU32 flashColor =
          IM_COL32(0xff, 0x1a, 0x1a, static_cast<int>(flashIntensity * 160.0f));
      const float rowBottomY = ImGui::GetCursorScreenPos().y;
      const ImVec2 flashMin(ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMin().x,
                            rowFlashTopLeft.y);
      const ImVec2 flashMax(ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x,
                            rowBottomY);
      drawList->AddRectFilled(flashMin, flashMax, flashColor, 3.0f);
      drawList->ChannelsMerge();
    }

    ImGui::PopID();
  }

  noteRowHovered(hoveredRowIndex);
  ImGui::EndChild();

  handlePanelKeys(liveApp);
  renderFooter(liveApp, iconTextureProvider, minimumInteractionHeight);
  renderDeletePrompt(liveApp);
}

void LayersPanel::handlePanelKeys(EditorApp* liveApp) {
  // The shell treats open panel popups as panel focus; panel keys only act when the rows or
  // footer themselves have focus and no confirmation is waiting, so menu and dialog keys stay
  // with the popup.
  hostWindowId_ = ImGui::GetCurrentWindowRead()->ID;
  keyboardFocusFrame_ = ImGui::GetFrameCount();
  const bool panelKeysActive =
      liveApp != nullptr && !toolSessionOwnsKeyboard_ && !renamingStableId_.has_value() &&
      !pendingDeletePrompt_.has_value() && !ImGui::GetIO().WantTextInput &&
      ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows | ImGuiFocusedFlags_NoPopupHierarchy);
  if (!panelKeysActive) {
    return;
  }

  if (ImGui::IsKeyPressed(ImGuiKey_Delete, /*repeat=*/false) ||
      ImGui::IsKeyPressed(ImGuiKey_Backspace, /*repeat=*/false)) {
    std::ignore = requestDeleteSelection(*liveApp);
    return;
  }
  handleRowNavigationKeys(*liveApp);
}

void LayersPanel::handleRowNavigationKeys(EditorApp& app) {
  const std::vector<LayerTreeRow>& rows = model_.rows();
  if (rows.empty()) {
    return;
  }
  const std::size_t active = std::min(activeRowIndex_.value_or(0), rows.size() - 1);
  if (ImGui::IsKeyPressed(ImGuiKey_DownArrow, /*repeat=*/true)) {
    activeRowIndex_ = std::min(active + 1, rows.size() - 1);
  } else if (ImGui::IsKeyPressed(ImGuiKey_UpArrow, /*repeat=*/true)) {
    activeRowIndex_ = active == 0 ? 0 : active - 1;
  } else if (ImGui::IsKeyPressed(ImGuiKey_RightArrow, /*repeat=*/false)) {
    setRowExpandedOrMoveToParent(active, /*expand=*/true);
  } else if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow, /*repeat=*/false)) {
    setRowExpandedOrMoveToParent(active, /*expand=*/false);
  } else if (ImGui::IsKeyPressed(ImGuiKey_Enter, /*repeat=*/false) ||
             ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, /*repeat=*/false)) {
    app.setSelection(rows[active].element);
    anchorRowIndex_ = active;
    selectionChanged_ = true;
  }
}

void LayersPanel::setRowExpandedOrMoveToParent(std::size_t rowIndex, bool expand) {
  const LayerTreeRow& row = model_.rows()[rowIndex];
  if (row.hasChildren && row.isExpanded != expand) {
    model_.setExpanded(row.stableId, expand);
    modelRefreshRequested_ = true;
    return;
  }
  if (expand) {
    return;
  }
  // Left on a leaf or a collapsed group moves the active row to its parent's row.
  if (const std::optional<svg::SVGElement> parent = row.element.parentElement()) {
    if (const auto parentIdx = rowIndexForStableId(LayerTreeModel::StableIdFor(*parent))) {
      activeRowIndex_ = *parentIdx;
    }
  }
}

void LayersPanel::renderFooter(EditorApp* liveApp, const IconTextureProvider& iconTextureProvider,
                               float minimumInteractionHeight) {
  const EditorTheme& theme = EditorTheme::Active();
  const float buttonEdge = std::max(kFooterButtonSize, minimumInteractionHeight);
  const ImVec2 buttonSize(buttonEdge, buttonEdge);

  // Hairline divider between the rows and the footer.
  const ImVec2 dividerStart = ImGui::GetCursorScreenPos();
  ImGui::GetWindowDrawList()->AddLine(
      dividerStart, ImVec2(dividerStart.x + ImGui::GetContentRegionAvail().x, dividerStart.y),
      theme.borderSubtle);
  ImGui::SetCursorScreenPos(ImVec2(dividerStart.x, dividerStart.y + theme.space1));

  const SelectionActions actions =
      liveApp != nullptr ? selectionActions(*liveApp) : SelectionActions{};
  const ActionAvailability addLayer =
      liveApp != nullptr ? addLayerAvailability(*liveApp) : ActionAvailability{.canApply = false};
  FooterLayout layout;
  layout.addLayerEnabled = addLayer.canApply;
  layout.deleteEnabled = actions.canDelete;

  // A disabled button explains why in its tooltip; its accessible name stays "New layer".
  if (DrawFooterButton("New layer##layers_footer_add", LayerAffordanceIcon::AddLayer,
                       layout.addLayerEnabled,
                       addLayer.canApply ? "New layer" : addLayer.reason.c_str(),
                       iconTextureProvider, buttonSize, layout.addLayerButton)) {
    std::ignore = handleAddLayer(*liveApp);
  }
  ImGui::SameLine(0.0f, theme.space1);
  if (DrawFooterButton(
          "Delete selection##layers_footer_delete", LayerAffordanceIcon::Delete,
          layout.deleteEnabled,
          layout.deleteEnabled ? "Delete selection (Delete)" : "Select a layer to delete",
          iconTextureProvider, buttonSize, layout.deleteButton)) {
    std::ignore = requestDeleteSelection(*liveApp);
  }
  renderRefusalNotice();
  footerLayout_ = layout;
}

void LayersPanel::renderRefusalNotice() {
  if (refusalNotice_.empty()) {
    return;
  }
  const EditorTheme& theme = EditorTheme::Active();
  ImGui::SameLine(0.0f, theme.space2);
  ImGui::AlignTextToFramePadding();
  ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme.warning));
  ImGui::TextUnformatted(refusalNotice_.c_str());
  ImGui::PopStyleColor();
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("%s", refusalNotice_.c_str());
  }
}

void LayersPanel::renderDeletePrompt(EditorApp* liveApp) {
  deletePromptShown_ = false;
  if (!pendingDeletePrompt_.has_value()) {
    return;
  }
  if (!deletePromptPopupOpened_) {
    ImGui::OpenPopup(kDeletePromptId);
    deletePromptPopupOpened_ = true;
  }
  if (!ImGui::BeginPopupModal(
          kDeletePromptId, nullptr,
          ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings)) {
    // Closed by something other than its buttons (for example a focus change): the question is
    // still unanswered, so open it again next frame.
    deletePromptPopupOpened_ = false;
    return;
  }

  deletePromptShown_ = true;
  const EditorTheme& theme = EditorTheme::Active();
  ImGui::PushTextWrapPos(ImGui::GetFontSize() * 24.0f);
  ImGui::TextUnformatted(pendingDeletePrompt_->message.c_str());
  ImGui::PopTextWrapPos();
  ImGui::Dummy(ImVec2(0.0f, theme.space2));

  ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(theme.destructive));
  ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme.accentInk));
  const bool confirmed = ImGui::Button("Delete");
  ImGui::PopStyleColor(2);
  ImGui::SameLine(0.0f, theme.space2);
  const bool cancelled =
      ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape, /*repeat=*/false);
  if (confirmed && liveApp != nullptr) {
    std::ignore = confirmPendingDelete(*liveApp);
    ImGui::CloseCurrentPopup();
  } else if (cancelled || confirmed) {
    cancelPendingDelete();
    ImGui::CloseCurrentPopup();
  }
  ImGui::EndPopup();
}

void LayersPanel::renderRowContextMenu(EditorApp* liveApp, std::size_t rowIndex) {
  renderRowSelectItems(liveApp, rowIndex);
  renderRowStateItems(liveApp, rowIndex);
  // Selection actions. Each goes through the same editor command as its menu bar or keyboard
  // equivalent; locked selections are refused with the rejection flash.
  ImGui::Separator();
  renderSelectionEditItems(liveApp);
}

void LayersPanel::renderRowSelectItems(EditorApp* liveApp, std::size_t rowIndex) {
  const LayerTreeRow& row = model_.rows()[rowIndex];
  if (ImGui::MenuItem("Select") && liveApp != nullptr) {
    liveApp->setSelection(row.element);
    anchorRowIndex_ = rowIndex;
    selectionChanged_ = true;
  }
  if (ImGui::MenuItem("Select Group") && liveApp != nullptr) {
    liveApp->setSelection(NearestGroupOrSelf(row));
    selectionChanged_ = true;
  }
}

void LayersPanel::renderRowStateItems(EditorApp* liveApp, std::size_t rowIndex) {
  const LayerTreeRow& row = model_.rows()[rowIndex];
  // Visibility + lock toggles, routed through the same shared seams as the right-aligned row
  // buttons so there is a single mutation path.
  if (ImGui::MenuItem(row.isVisible ? "Hide" : "Show") && liveApp != nullptr) {
    handleEyeClick(*liveApp, rowIndex);
  }
  if (ImGui::MenuItem(row.isLocked ? "Unlock" : "Lock") && liveApp != nullptr) {
    handleLockClick(*liveApp, rowIndex);
  }
  // Rename starts the inline edit field on this row (Enter commits a DOM-level id change through
  // the shared engine). Disabled for locked rows, matching the engine's own refusal.
  if (ImGui::MenuItem("Rename", nullptr, false, !row.isLocked) && liveApp != nullptr) {
    beginRename(row.stableId);
  }
  // Arrange (paint/z-order) - routes through the shared reorderSelectedElement engine, same as
  // the canvas Arrange menu and the Cmd+[ / Cmd+] shortcuts.
  if (ImGui::BeginMenu("Arrange", !row.isLocked)) {
    renderArrangeItems(liveApp, rowIndex);
    ImGui::EndMenu();
  }
}

void LayersPanel::renderArrangeItems(EditorApp* liveApp, std::size_t rowIndex) {
  struct ArrangeItem {
    const char* label;
    const char* shortcut;
    EditorApp::ZOrder direction;
  };
  static constexpr ArrangeItem kArrangeItems[] = {
      {"Bring to Front", "Cmd+Shift+]", EditorApp::ZOrder::BringToFront},
      {"Bring Forward", "Cmd+]", EditorApp::ZOrder::BringForward},
      {"Send Backward", "Cmd+[", EditorApp::ZOrder::SendBackward},
      {"Send to Back", "Cmd+Shift+[", EditorApp::ZOrder::SendToBack},
  };
  for (const ArrangeItem& item : kArrangeItems) {
    if (ImGui::MenuItem(item.label, item.shortcut) && liveApp != nullptr) {
      handleRowZOrder(*liveApp, rowIndex, item.direction);
    }
  }
}

void LayersPanel::renderSelectionEditItems(EditorApp* liveApp) {
  const SelectionActions actions =
      liveApp != nullptr ? selectionActions(*liveApp) : SelectionActions{};
  if (AvailabilityMenuItem("Duplicate", nullptr, actions.duplicate) && liveApp != nullptr) {
    std::ignore = handleDuplicateSelection(*liveApp);
  }
  if (AvailabilityMenuItem("Group", "Cmd+G", actions.group) && liveApp != nullptr) {
    std::ignore = handleGroupSelection(*liveApp, /*ungroup=*/false);
  }
  if (AvailabilityMenuItem("Ungroup", "Cmd+Shift+G", actions.ungroup) && liveApp != nullptr) {
    std::ignore = handleGroupSelection(*liveApp, /*ungroup=*/true);
  }
  ImGui::Separator();
  if (ImGui::MenuItem("Delete", "Delete", false, actions.canDelete) && liveApp != nullptr) {
    std::ignore = requestDeleteSelection(*liveApp);
  }
}

}  // namespace donner::editor
