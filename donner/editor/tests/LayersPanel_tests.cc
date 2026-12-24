#include "donner/editor/LayersPanel.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "donner/base/tests/Runfiles.h"
#include "donner/editor/CompositorDebugPanel.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/ElementDependents.h"
#include "donner/editor/ImGuiIncludes.h"
#include "donner/editor/LayerTreeModel.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/core/Event.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/RendererInterface.h"
#include "donner/svg/renderer/tests/RgbaTestMatchers.h"
#include "donner/svg/tests/RenderTreeTestUtils.h"

namespace donner::editor {
namespace {

constexpr std::string_view kSvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
  <g id="groupA">
    <rect id="rectTop" x="0" y="0" width="10" height="10" fill="red"/>
    <rect id="rectBottom" x="0" y="20" width="10" height="10" fill="blue"/>
  </g>
  <circle id="leaf" cx="50" cy="50" r="5" fill="purple"/>
</svg>)";

// Index of the first visible row with display name `name`, or -1.
int RowIndex(const LayersPanel& panel, std::string_view name) {
  const auto& rows = panel.rows();
  for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
    if (rows[i].displayName == name) {
      return i;
    }
  }
  return -1;
}

// The Layers panel is a distinct type from the compositor diagnostics panel.
static_assert(!std::is_same_v<LayersPanel, CompositorDebugPanel>,
              "LayersPanel must be a distinct type from CompositorDebugPanel");

// Row thumbnail pixels, whichever side of the presentation split the backend uses.
//
// Backends that present textures directly (Geode) keep row thumbnails on the GPU, so reading
// pixels here costs the explicit readback `svg::RendererImage::bitmap()` documents for capture,
// diagnostics, and tests. The panel's own render path never takes it.
std::optional<svg::RendererBitmap> RowThumbnailBitmap(const LayersPanel& panel,
                                                      std::uint64_t stableId) {
  const svg::RendererImage* image = panel.rowThumbnail(stableId);
  if (image == nullptr || image->bitmap().empty()) {
    return std::nullopt;
  }
  return image->bitmap();
}

// True when the row carries a rendered thumbnail on either presentation path.
bool HasRowThumbnail(const LayersPanel& panel, std::uint64_t stableId) {
  return panel.rowThumbnail(stableId) != nullptr;
}

TEST(LayersPanelTest, PlainClickSelectsRowElement) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));

  LayersPanel panel;
  panel.refreshSnapshot(app);

  const int leafIdx = RowIndex(panel, "leaf");
  ASSERT_GE(leafIdx, 0);
  const svg::SVGElement leafElement = panel.rows()[leafIdx].element;
  panel.handleRowClick(app, static_cast<std::size_t>(leafIdx), LayersPanel::ClickModifiers{});

  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_EQ(app.selectedElements().front(), leafElement);
  EXPECT_TRUE(panel.consumeSelectionChanged());
}

TEST(LayersPanelTest, SwatchesOnlyRefreshDoesNotRasterizeThumbnails) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));

  LayersPanel panel;
  panel.refreshSnapshot(app, nullptr, LayersPanel::ThumbnailRefreshMode::SwatchesOnly);

  EXPECT_EQ(panel.thumbnailRefreshStats().renderedCount, 0u);
  EXPECT_EQ(panel.thumbnailRefreshStats().reusedCount, 0u);
  ASSERT_FALSE(panel.rows().empty());
  EXPECT_FALSE(HasRowThumbnail(panel, panel.rows().front().stableId));
  EXPECT_TRUE(panel.hasThumbnailOrSwatch(panel.rows().front().stableId));
}

TEST(LayersPanelTest, ShiftClickSelectsContiguousRange) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));

  LayersPanel panel;
  panel.refreshSnapshot(app);
  // At least the root <svg>, groupA, and leaf rows are visible without
  // expanding anything; that is enough to exercise a contiguous range.
  ASSERT_GE(panel.visibleRowCount(), 2u);

  // Anchor on the first row, then shift-click the last visible row: the range
  // selection should span more than one element.
  panel.handleRowClick(app, 0, LayersPanel::ClickModifiers{});
  LayersPanel::ClickModifiers shift;
  shift.shift = true;
  panel.handleRowClick(app, panel.visibleRowCount() - 1, shift);

  EXPECT_GT(app.selectedElements().size(), 1u)
      << "shift-click should select a contiguous range of rows";
}

TEST(LayersPanelTest, CtrlClickTogglesMembership) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));

  LayersPanel panel;
  panel.refreshSnapshot(app);

  const int leafIdx = RowIndex(panel, "leaf");
  const int groupAIdx = RowIndex(panel, "groupA");
  ASSERT_GE(leafIdx, 0);
  ASSERT_GE(groupAIdx, 0);

  panel.handleRowClick(app, static_cast<std::size_t>(leafIdx), LayersPanel::ClickModifiers{});
  EXPECT_EQ(app.selectedElements().size(), 1u);

  LayersPanel::ClickModifiers ctrl;
  ctrl.ctrl = true;
  panel.handleRowClick(app, static_cast<std::size_t>(groupAIdx), ctrl);
  EXPECT_EQ(app.selectedElements().size(), 2u) << "ctrl-click adds to selection";

  panel.handleRowClick(app, static_cast<std::size_t>(groupAIdx), ctrl);
  EXPECT_EQ(app.selectedElements().size(), 1u) << "ctrl-click again toggles it back off";
}

TEST(LayersPanelTest, EveryVisibleRowHasThumbnailOrSwatch) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));

  LayersPanel panel;
  panel.refreshSnapshot(app);

  ASSERT_GT(panel.visibleRowCount(), 0u);
  for (const LayerTreeRow& row : panel.rows()) {
    EXPECT_TRUE(panel.hasThumbnailOrSwatch(row.stableId))
        << "row '" << row.displayName << "' must have a thumbnail handle or fallback swatch";
    EXPECT_TRUE(panel.rowFallbackSwatch(row.stableId).has_value())
        << "row '" << row.displayName << "' must expose a fallback swatch color";
  }
}

TEST(LayersPanelTest, RowsAreDomBacked) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));

  LayersPanel panel;
  panel.refreshSnapshot(app);

  const int leafIdx = RowIndex(panel, "leaf");
  ASSERT_GE(leafIdx, 0);
  // Each Layers row maps to a real DOM element (distinct from the compositor
  // tile panel, which describes render payloads, not editable elements).
  const xml::XMLQualifiedNameRef tagName = panel.rows()[leafIdx].element.tagName();
  EXPECT_FALSE(std::string_view(tagName.name).empty());
  EXPECT_EQ(std::string_view(tagName.name), "circle");
}

// Parse `svg` into `app`, asserting success. `EditorApp` is non-copyable and
// non-movable, so callers construct it in place and pass it by reference
// (mirroring the existing tests' `EditorApp app; app.loadFromString(...)`).
void LoadDocument(EditorApp& app, std::string_view svg) {
  ASSERT_TRUE(app.loadFromString(svg));
}

// Copy of the snapshot row whose display name matches `name`, or nullopt.
std::optional<LayerTreeRow> FindRow(const LayersPanel& panel, std::string_view name) {
  const int index = RowIndex(panel, name);
  if (index < 0) {
    return std::nullopt;
  }
  return panel.rows()[static_cast<std::size_t>(index)];
}

using svg::tests::CountRenderingInstances;
using svg::tests::CountRenderingInstancesForDataEntity;

TEST(LayersPanelTest, MissingRowPreviewQueriesReturnEmpty) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));

  LayersPanel panel;
  panel.refreshSnapshot(app);

  const std::uint64_t missingStableId = std::numeric_limits<std::uint64_t>::max();
  EXPECT_FALSE(panel.hasThumbnailOrSwatch(missingStableId));
  EXPECT_FALSE(panel.rowFallbackSwatch(missingStableId).has_value());
  EXPECT_FALSE(HasRowThumbnail(panel, missingStableId));
}

TEST(LayersPanelTest, RefreshSnapshotWithoutDocumentClearsRowsAndThumbnailState) {
  EditorApp app;

  LayersPanel panel;
  panel.refreshSnapshot(app);

  EXPECT_EQ(panel.visibleRowCount(), 0u);
  EXPECT_TRUE(panel.rows().empty());
  EXPECT_EQ(panel.thumbnailRefreshStats().rowCount, 0u);
  EXPECT_EQ(panel.thumbnailRefreshStats().renderedCount, 0u);
  EXPECT_EQ(panel.thumbnailRefreshStats().reusedCount, 0u);
  EXPECT_EQ(panel.thumbnailRefreshStats().skippedForCanvasInvalidationCount, 0u);
  EXPECT_FALSE(panel.hasThumbnailOrSwatch(1u));
}

TEST(LayersPanelTest, EmptyStateDistinguishesAnEmptyDocumentFromNoDocument) {
  const auto emptyStateFor = [](const EditorApp& app) {
    LayersPanel panel;
    panel.refreshSnapshot(app);
    return std::string(panel.emptyStateMessage());
  };
  const auto loaded = [](std::string_view svg) {
    auto app = std::make_unique<EditorApp>();
    EXPECT_TRUE(app->loadFromString(svg)) << svg;
    return app;
  };

  EXPECT_EQ(emptyStateFor(EditorApp()), "(no document)");
  // Open documents with nothing drawable, for example after Select All and Delete.
  EXPECT_EQ(emptyStateFor(*loaded(
                R"(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200"></svg>)")),
            "(empty document)");
  EXPECT_EQ(
      emptyStateFor(*loaded(R"(<svg xmlns="http://www.w3.org/2000/svg" width="0" height="0"/>)")),
      "(empty document)");
  EXPECT_EQ(emptyStateFor(*loaded(kSvg)), "");
}

TEST(LayersPanelTest, BeginRenameFindsVisibleRowsAndIgnoresMissingRows) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));

  LayersPanel panel;
  panel.refreshSnapshot(app);

  constexpr std::uint64_t kMissingStableId = std::numeric_limits<std::uint64_t>::max();
  panel.beginRename(kMissingStableId);
  EXPECT_EQ(panel.renamingStableId(), std::nullopt);

  const std::optional<LayerTreeRow> leaf = FindRow(panel, "leaf");
  ASSERT_TRUE(leaf.has_value());
  panel.beginRename(leaf->stableId);
  EXPECT_EQ(panel.renamingStableId(), std::optional(leaf->stableId));

  panel.beginRename(kMissingStableId);
  EXPECT_EQ(panel.renamingStableId(), std::optional(leaf->stableId))
      << "beginRename should leave the current edit alone when the target row is gone";
}

TEST(LayersPanelTest, HoveredRowTracksValidRowsAndClearsInvalidRows) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));

  LayersPanel panel;
  panel.refreshSnapshot(app);

  const int leafIdx = RowIndex(panel, "leaf");
  ASSERT_GE(leafIdx, 0);
  const svg::SVGElement leafElement = panel.rows()[static_cast<std::size_t>(leafIdx)].element;

  panel.noteRowHovered(static_cast<std::size_t>(leafIdx));
  ASSERT_TRUE(panel.hoveredElement().has_value());
  EXPECT_EQ(*panel.hoveredElement(), leafElement);

  panel.noteRowHovered(panel.rows().size());
  EXPECT_EQ(panel.hoveredElement(), std::nullopt);

  panel.noteRowHovered(static_cast<std::size_t>(leafIdx));
  ASSERT_TRUE(panel.hoveredElement().has_value());
  panel.noteRowHovered(std::nullopt);
  EXPECT_EQ(panel.hoveredElement(), std::nullopt);
}

TEST(LayersPanelTest, LockedFlashIgnoresElementsNotInVisibleRows) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  EditorApp otherApp;
  LoadDocument(otherApp, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="foreign" x="0" y="0" width="10" height="10"/>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);

  const std::optional<svg::SVGElement> foreignElement =
      otherApp.document().document().querySelector("#foreign");
  ASSERT_TRUE(foreignElement.has_value());

  panel.setLockedRejectionFlash(
      LayersLockedRejectionFlash{.element = *foreignElement, .intensity = 0.75f});
  EXPECT_EQ(panel.flashedRowIndex(), std::nullopt);
  EXPECT_FLOAT_EQ(panel.lockedRejectionFlashIntensity(), 0.75f);
}

TEST(LayersPanelTest, RefreshSnapshotDropsStaleRowStateAndThumbnailsAfterReload) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg" width="40" height="40">
    <rect id="a" x="0" y="0" width="10" height="10" fill="red"/>
    <rect id="b" x="10" y="0" width="10" height="10" fill="green"/>
    <rect id="c" x="20" y="0" width="10" height="10" fill="blue"/>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);
  const int cIndex = RowIndex(panel, "c");
  ASSERT_GE(cIndex, 0);
  const std::uint64_t staleStableId = panel.rows()[static_cast<std::size_t>(cIndex)].stableId;
  ASSERT_TRUE(HasRowThumbnail(panel, staleStableId));

  panel.handleRowClick(app, static_cast<std::size_t>(cIndex), LayersPanel::ClickModifiers{});

  ASSERT_TRUE(app.loadFromString(R"(<svg xmlns="http://www.w3.org/2000/svg"/>)"));
  panel.refreshSnapshot(app);

  EXPECT_EQ(panel.visibleRowCount(), 0u);
  EXPECT_FALSE(panel.hasThumbnailOrSwatch(staleStableId));
  EXPECT_FALSE(panel.rowFallbackSwatch(staleStableId).has_value());
  EXPECT_FALSE(HasRowThumbnail(panel, staleStableId));
}

TEST(LayersPanelTest, RowClickOutOfRangeIsNoOpAndShiftWithoutAnchorSelectsClickedRow) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));

  LayersPanel panel;
  panel.refreshSnapshot(app);

  panel.handleRowClick(app, panel.rows().size(), LayersPanel::ClickModifiers{});
  EXPECT_TRUE(app.selectedElements().empty());
  EXPECT_FALSE(panel.consumeSelectionChanged());

  const int leafIdx = RowIndex(panel, "leaf");
  ASSERT_GE(leafIdx, 0);
  const svg::SVGElement leafElement = panel.rows()[static_cast<std::size_t>(leafIdx)].element;
  panel.handleRowClick(app, static_cast<std::size_t>(leafIdx),
                       LayersPanel::ClickModifiers{.shift = true});

  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_EQ(app.selectedElements().front(), leafElement);
  EXPECT_TRUE(panel.consumeSelectionChanged());
}

// ---------------------------------------------------------------------------
// Inline rename + drag-to-reorder (wires the DOM-level rename/reorder engines)
// ---------------------------------------------------------------------------

TEST(LayersPanelTest, RowRenameChangesIdAndSelectsRow) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="rect1" x="0" y="0" width="10" height="10"/>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);
  const int index = RowIndex(panel, "rect1");
  ASSERT_GE(index, 0);
  const svg::SVGElement element = panel.rows()[static_cast<std::size_t>(index)].element;

  EXPECT_TRUE(panel.handleRowRename(app, static_cast<std::size_t>(index), "renamed"));
  EXPECT_TRUE(app.document().flushFrame());

  // The element kept its identity but took the new id, and the rename selected it.
  EXPECT_EQ(element.id(), RcString("renamed"));
  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_EQ(app.selectedElements().front(), element);
  EXPECT_TRUE(panel.consumeSelectionChanged());

  panel.refreshSnapshot(app);
  EXPECT_EQ(RowIndex(panel, "rect1"), -1);
  EXPECT_GE(RowIndex(panel, "renamed"), 0);
}

TEST(LayersPanelTest, RowRenameRepointsReferences) {
  EditorApp app;
  LoadDocument(app, R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="r" x="0" y="0" width="10" height="10"/>
    <use id="u" href="#r"/>
  </svg>)svg");

  LayersPanel panel;
  panel.refreshSnapshot(app);
  const int rIndex = RowIndex(panel, "r");
  ASSERT_GE(rIndex, 0);

  // Rename the rect via its Layers row; the engine repoints the <use href>.
  EXPECT_TRUE(panel.handleRowRename(app, static_cast<std::size_t>(rIndex), "r2"));
  EXPECT_TRUE(app.document().flushFrame());

  const std::optional<svg::SVGElement> use = app.document().document().querySelector("#u");
  ASSERT_TRUE(use.has_value());
  EXPECT_EQ(use->getAttribute("href"), std::optional(RcString("#r2")));
}

TEST(LayersPanelTest, RowRenameRejectsDuplicateId) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="a" x="0" y="0" width="10" height="10"/>
    <rect id="b" x="0" y="20" width="10" height="10"/>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);
  const int aIndex = RowIndex(panel, "a");
  ASSERT_GE(aIndex, 0);

  // Renaming "a" to the already-used "b" is refused by the engine.
  EXPECT_FALSE(panel.handleRowRename(app, static_cast<std::size_t>(aIndex), "b"));
  EXPECT_FALSE(app.document().flushFrame());
}

TEST(LayersPanelTest, RejectedRowRenamePreservesAlreadyQueuedMutationSignal) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="a" x="0" y="0" width="10" height="10"/>
    <rect id="b" x="0" y="20" width="10" height="10"/>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);
  const int aIndex = RowIndex(panel, "a");
  ASSERT_GE(aIndex, 0);

  panel.handleEyeClick(app, static_cast<std::size_t>(aIndex));
  EXPECT_FALSE(panel.handleRowRename(app, static_cast<std::size_t>(aIndex), "b"));
  EXPECT_TRUE(panel.consumeQueuedMutation())
      << "a failed rename must not clear an earlier queued show/hide mutation";
}

TEST(LayersPanelTest, RowRenameOutOfRangeIsNoOp) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="rect1" x="0" y="0" width="10" height="10"/>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);
  EXPECT_FALSE(panel.handleRowRename(app, panel.rows().size() + 5u, "x"));
  EXPECT_FALSE(app.document().flushFrame());
}

TEST(LayersPanelTest, RowReorderMovesElementAmongSiblings) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <g id="g">
      <rect id="a" x="0" y="0" width="10" height="10"/>
      <rect id="b" x="0" y="20" width="10" height="10"/>
    </g>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);
  const int aIndex = RowIndex(panel, "a");
  const int bIndex = RowIndex(panel, "b");
  ASSERT_GE(aIndex, 0);
  ASSERT_GE(bIndex, 0);
  const svg::SVGElement a = panel.rows()[static_cast<std::size_t>(aIndex)].element;

  // Drag "a" onto "b" (downward): "a" moves to after "b". Now "b" precedes "a".
  EXPECT_TRUE(panel.handleRowReorder(app, static_cast<std::size_t>(aIndex),
                                     static_cast<std::size_t>(bIndex)));
  EXPECT_TRUE(app.document().flushFrame());

  panel.refreshSnapshot(app);
  EXPECT_LT(RowIndex(panel, "b"), RowIndex(panel, "a"));
  EXPECT_FALSE(a.nextSibling().has_value()) << "a should now be the last child of g";
}

TEST(LayersPanelTest, RowReorderMovesElementUpwardAmongSiblings) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <g id="g">
      <rect id="a" x="0" y="0" width="10" height="10"/>
      <rect id="b" x="0" y="20" width="10" height="10"/>
    </g>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);
  const int aIndex = RowIndex(panel, "a");
  const int bIndex = RowIndex(panel, "b");
  ASSERT_GE(aIndex, 0);
  ASSERT_GE(bIndex, 0);
  const svg::SVGElement b = panel.rows()[static_cast<std::size_t>(bIndex)].element;

  EXPECT_TRUE(panel.handleRowReorder(app, static_cast<std::size_t>(bIndex),
                                     static_cast<std::size_t>(aIndex)));
  EXPECT_TRUE(app.document().flushFrame());

  panel.refreshSnapshot(app);
  EXPECT_LT(RowIndex(panel, "b"), RowIndex(panel, "a"));
  EXPECT_FALSE(b.previousSibling().has_value()) << "b should now be the first child of g";
}

TEST(LayersPanelTest, RowReorderRejectsCrossParent) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <g id="g1"><rect id="a" x="0" y="0" width="10" height="10"/></g>
    <g id="g2"><rect id="b" x="0" y="20" width="10" height="10"/></g>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);
  const int aIndex = RowIndex(panel, "a");
  const int bIndex = RowIndex(panel, "b");
  ASSERT_GE(aIndex, 0);
  ASSERT_GE(bIndex, 0);

  // "a" and "b" live under different groups; the move is rejected.
  EXPECT_FALSE(panel.handleRowReorder(app, static_cast<std::size_t>(aIndex),
                                      static_cast<std::size_t>(bIndex)));
  EXPECT_FALSE(app.document().flushFrame());
}

TEST(LayersPanelTest, RowReorderOutOfRangeIsNoOp) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="a" x="0" y="0" width="10" height="10"/>
    <rect id="b" x="0" y="20" width="10" height="10"/>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);
  EXPECT_FALSE(panel.handleRowReorder(app, panel.rows().size(), 0u));
  EXPECT_FALSE(panel.handleRowReorder(app, 0u, panel.rows().size()));
  EXPECT_FALSE(app.document().flushFrame());
}

TEST(LayersPanelTest, RowReorderSameIndexIsNoOp) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="a" x="0" y="0" width="10" height="10"/>
    <rect id="b" x="0" y="20" width="10" height="10"/>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);
  const int aIndex = RowIndex(panel, "a");
  ASSERT_GE(aIndex, 0);
  EXPECT_FALSE(panel.handleRowReorder(app, static_cast<std::size_t>(aIndex),
                                      static_cast<std::size_t>(aIndex)));
  EXPECT_FALSE(app.document().flushFrame());
}

TEST(LayersPanelTest, RowZOrderRejectsAlreadyFrontElementAndPreservesQueuedMutationSignal) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="only" x="0" y="0" width="10" height="10"/>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);
  const int index = RowIndex(panel, "only");
  ASSERT_GE(index, 0);

  EXPECT_FALSE(
      panel.handleRowZOrder(app, static_cast<std::size_t>(index), EditorApp::ZOrder::BringToFront));
  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_EQ(app.selectedElements().front().id(), RcString("only"));
  EXPECT_TRUE(panel.consumeSelectionChanged());
  EXPECT_FALSE(panel.consumeQueuedMutation());
  EXPECT_FALSE(app.document().flushFrame());

  panel.handleLockClick(app, static_cast<std::size_t>(index));
  EXPECT_FALSE(
      panel.handleRowZOrder(app, static_cast<std::size_t>(index), EditorApp::ZOrder::BringToFront));
  EXPECT_TRUE(panel.consumeQueuedMutation())
      << "a rejected z-order command must not clear an earlier queued mutation";
}

TEST(LayersPanelTest, RowZOrderBringsElementForward) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <g id="g">
      <rect id="a" x="0" y="0" width="10" height="10"/>
      <rect id="b" x="0" y="20" width="10" height="10"/>
    </g>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);
  const int aIndex = RowIndex(panel, "a");
  ASSERT_GE(aIndex, 0);

  // "a" paints first (back). Bring it to front -> it moves after "b".
  EXPECT_TRUE(panel.handleRowZOrder(app, static_cast<std::size_t>(aIndex),
                                    EditorApp::ZOrder::BringToFront));
  EXPECT_TRUE(app.document().flushFrame());

  panel.refreshSnapshot(app);
  EXPECT_LT(RowIndex(panel, "b"), RowIndex(panel, "a"));
  // The reorder selected the acted-on row.
  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_EQ(app.selectedElements().front().id(), RcString("a"));
}

TEST(LayersPanelTest, RowZOrderOutOfRangeIsNoOp) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="a" x="0" y="0" width="10" height="10"/>
  </svg>)");
  LayersPanel panel;
  panel.refreshSnapshot(app);
  EXPECT_FALSE(
      panel.handleRowZOrder(app, panel.rows().size() + 5u, EditorApp::ZOrder::BringForward));
  EXPECT_FALSE(app.document().flushFrame());
}

TEST(LayersPanelTest, LockClickOutOfRangeIsNoOp) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="rect1" x="0" y="0" width="10" height="10"/>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);
  panel.handleLockClick(app, panel.rows().size() + 5u);
  EXPECT_FALSE(app.document().flushFrame());
  EXPECT_FALSE(panel.consumeQueuedMutation());
}

// ---------------------------------------------------------------------------
// Feature 1: show/hide eye button
// ---------------------------------------------------------------------------

TEST(LayersPanelTest, EyeClickTogglesVisibility) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="rect1" x="0" y="0" width="10" height="10"/>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);
  const int index = RowIndex(panel, "rect1");
  ASSERT_GE(index, 0);
  ASSERT_TRUE(panel.rows()[static_cast<std::size_t>(index)].isVisible);

  // Hide: the eye click issues a display:none style mutation, so after the
  // queued command is applied and the snapshot rebuilt the row reads hidden.
  panel.handleEyeClick(app, static_cast<std::size_t>(index));
  EXPECT_TRUE(app.document().flushFrame());
  panel.refreshSnapshot(app);
  const std::optional<LayerTreeRow> hidden = FindRow(panel, "rect1");
  ASSERT_TRUE(hidden.has_value());
  EXPECT_FALSE(hidden->isVisible);

  // Show: toggling again restores visibility.
  panel.handleEyeClick(app, static_cast<std::size_t>(RowIndex(panel, "rect1")));
  EXPECT_TRUE(app.document().flushFrame());
  panel.refreshSnapshot(app);
  const std::optional<LayerTreeRow> shown = FindRow(panel, "rect1");
  ASSERT_TRUE(shown.has_value());
  EXPECT_TRUE(shown->isVisible);
}

// The eye affordance drives the `display` axis only. A row hidden by computed
// `visibility` keeps a closed eye after a click, so the panel keeps offering
// Show for an element it cannot actually reveal.
TEST(LayersPanelTest, EyeClickOnVisibilityHiddenRowKeepsEyeClosed) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="rect1" visibility="hidden" x="0" y="0" width="10" height="10"/>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);
  const int index = RowIndex(panel, "rect1");
  ASSERT_GE(index, 0);
  ASSERT_FALSE(panel.rows()[static_cast<std::size_t>(index)].isVisible);

  panel.handleEyeClick(app, static_cast<std::size_t>(index));
  EXPECT_TRUE(app.document().flushFrame());
  panel.refreshSnapshot(app);

  const std::optional<LayerTreeRow> row = FindRow(panel, "rect1");
  ASSERT_TRUE(row.has_value());
  EXPECT_FALSE(row->isVisible)
      << "the eye toggle writes `display` and cannot clear a `visibility` hide";
  EXPECT_EQ(row->element.getAttribute("display"), "inline");
}

TEST(LayersPanelTest, RefreshSnapshotPreservesVisibilityRenderInvalidation) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="rect1" x="0" y="0" width="10" height="10"/>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);
  const int index = RowIndex(panel, "rect1");
  ASSERT_GE(index, 0);
  const svg::SVGElement target = panel.rows()[static_cast<std::size_t>(index)].element;

  panel.handleEyeClick(app, static_cast<std::size_t>(index));
  EXPECT_TRUE(app.document().flushFrame());

  ASSERT_TRUE(svg::tests::ElementHasRenderInstanceDirtyFlag(target));

  panel.refreshSnapshot(app);

  EXPECT_TRUE(svg::tests::ElementHasRenderInstanceDirtyFlag(target))
      << "Layer thumbnails must not consume the render invalidation before the canvas renderer.";
  EXPECT_TRUE(svg::tests::DocumentNeedsFullStyleRecompute(app.document().document()));
}

TEST(LayersPanelTest, RefreshSnapshotSkipsLiveThumbnailRenderWhileCanvasInvalidationPending) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg" width="40" height="40">
    <rect id="background" width="40" height="40" fill="red"/>
    <rect id="foreground" x="10" y="10" width="10" height="10" fill="blue"/>
  </svg>)");

  svg::Renderer renderer;
  renderer.draw(app.document().document());

  LayersPanel panel;
  panel.refreshSnapshot(app);
  const int index = RowIndex(panel, "background");
  ASSERT_GE(index, 0);
  const svg::SVGElement target = panel.rows()[static_cast<std::size_t>(index)].element;
  const Entity targetEntity = target.entity();
  ASSERT_GT(CountRenderingInstancesForDataEntity(app.document().document(), targetEntity), 0);

  panel.handleEyeClick(app, static_cast<std::size_t>(index));
  EXPECT_TRUE(app.document().flushFrame());

  const int renderInstancesBeforeRefresh =
      CountRenderingInstancesForDataEntity(app.document().document(), targetEntity);
  ASSERT_GT(renderInstancesBeforeRefresh, 0)
      << "The live render tree must still contain the pre-hide instance until the canvas "
         "compositor consumes the invalidation.";

  panel.refreshSnapshot(app);

  EXPECT_EQ(CountRenderingInstancesForDataEntity(app.document().document(), targetEntity),
            renderInstancesBeforeRefresh)
      << "Layer thumbnail refresh must not prepare the live render tree before the canvas "
         "compositor consumes a pending invalidation.";
}

TEST(LayersPanelTest, CurrentCanvasPresentationAllowsThumbnailRenderWithoutConsumingInvalidation) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg" width="40" height="40">
    <rect id="background" width="40" height="40" fill="red"/>
    <rect id="foreground" x="10" y="10" width="10" height="10" fill="blue"/>
  </svg>)");

  svg::Renderer renderer;
  renderer.draw(app.document().document());

  LayersPanel panel;
  panel.refreshSnapshot(app);
  const int index = RowIndex(panel, "background");
  ASSERT_GE(index, 0);
  const svg::SVGElement target = panel.rows()[static_cast<std::size_t>(index)].element;

  panel.handleEyeClick(app, static_cast<std::size_t>(index));
  EXPECT_TRUE(app.document().flushFrame());
  ASSERT_TRUE(svg::tests::ElementHasRenderInstanceDirtyFlag(target));

  panel.refreshSnapshot(app, &renderer, LayersPanel::ThumbnailRefreshMode::Render,
                        /*canvasPresentationCurrent=*/true);

  EXPECT_EQ(panel.thumbnailRefreshStats().skippedForCanvasInvalidationCount, 0u);
  EXPECT_TRUE(svg::tests::ElementHasRenderInstanceDirtyFlag(target))
      << "thumbnail rendering may inspect an already-presented version but must restore its "
         "live invalidation for later document work";
}

TEST(LayersPanelTest, RefreshSnapshotUsesLiveRenderTreeForThumbnailsWhenCanvasIsClean) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg" width="40" height="40">
    <rect id="background" width="40" height="40" fill="red"/>
    <rect id="foreground" x="10" y="10" width="10" height="10" fill="blue"/>
  </svg>)");
  ASSERT_EQ(CountRenderingInstances(app.document().document()), 0);

  LayersPanel panel;
  panel.refreshSnapshot(app);

  EXPECT_GT(CountRenderingInstances(app.document().document()), 0)
      << "Layer thumbnails must render through the live SVGDocument graph when no canvas "
         "invalidation is pending; reparsing a duplicate thumbnail SVGDocument is not allowed.";
  ASSERT_GE(RowIndex(panel, "background"), 0);
  ASSERT_GE(RowIndex(panel, "foreground"), 0);
}

// Regression for the "hidden layer ghost": a show/hide (or lock) click queues a
// DOM mutation but changes no selection, so it emits no `selectionChanged_`
// signal. EditorShell relies on `consumeQueuedMutation()` to know it must flush
// the queued mutation and re-render; without it the canvas kept presenting the
// pre-toggle frame. Pin that the mutation handlers latch the signal.
TEST(LayersPanelTest, EyeAndLockClicksSignalQueuedMutation) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="rect1" x="0" y="0" width="10" height="10"/>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);
  const int index = RowIndex(panel, "rect1");
  ASSERT_GE(index, 0);

  // No interaction yet: nothing queued.
  EXPECT_FALSE(panel.consumeQueuedMutation());

  // Hide queues a `display` mutation and must signal a re-render.
  panel.handleEyeClick(app, static_cast<std::size_t>(index));
  EXPECT_TRUE(panel.consumeQueuedMutation())
      << "hiding a layer must signal EditorShell to flush + re-render, else the canvas ghosts";
  // Consuming clears the latch.
  EXPECT_FALSE(panel.consumeQueuedMutation());
  EXPECT_TRUE(app.document().flushFrame());
  panel.refreshSnapshot(app);

  // Lock likewise queues a mutation and signals.
  panel.handleLockClick(app, static_cast<std::size_t>(RowIndex(panel, "rect1")));
  EXPECT_TRUE(panel.consumeQueuedMutation());
}

// An out-of-range eye click queues no mutation, so it must not signal a
// re-render (no spurious flush/repaint on a dead click).
TEST(LayersPanelTest, NoOpClickDoesNotSignalQueuedMutation) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="rect1" x="0" y="0" width="10" height="10"/>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);
  panel.handleEyeClick(app, panel.rows().size() + 5u);
  EXPECT_FALSE(panel.consumeQueuedMutation());
}

TEST(LayersPanelTest, EyeClickOutOfRangeIsNoOp) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="rect1" x="0" y="0" width="10" height="10"/>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);

  // The seam bounds-checks the row index; an out-of-range click queues nothing.
  // (The live-app null guard is enforced at the render() call site, mirroring
  // the existing selection-click guard, so it is exercised there rather than
  // through this non-ImGui seam.)
  panel.handleEyeClick(app, panel.rows().size() + 5u);
  EXPECT_FALSE(app.document().flushFrame());
}

// ---------------------------------------------------------------------------
// Feature 2: lock + edit-gating
// ---------------------------------------------------------------------------

TEST(LayersPanelTest, LockClickSetsLockedAttribute) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="rect1" x="0" y="0" width="10" height="10"/>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);
  const std::optional<LayerTreeRow> row = FindRow(panel, "rect1");
  ASSERT_TRUE(row.has_value());
  EXPECT_FALSE(IsLocked(row->element));
  EXPECT_FALSE(row->isLocked);

  // Lock: the attribute is set and the rebuilt row reflects it.
  panel.handleLockClick(app, static_cast<std::size_t>(RowIndex(panel, "rect1")));
  EXPECT_TRUE(app.document().flushFrame());
  panel.refreshSnapshot(app);
  const std::optional<LayerTreeRow> locked = FindRow(panel, "rect1");
  ASSERT_TRUE(locked.has_value());
  EXPECT_TRUE(IsLocked(locked->element));
  EXPECT_TRUE(locked->isLocked);

  // Unlock: toggling again clears the locked state by REMOVING the attribute
  // (not by writing data-donner-locked="false").
  panel.handleLockClick(app, static_cast<std::size_t>(RowIndex(panel, "rect1")));
  EXPECT_TRUE(app.document().flushFrame());
  panel.refreshSnapshot(app);
  const std::optional<LayerTreeRow> unlocked = FindRow(panel, "rect1");
  ASSERT_TRUE(unlocked.has_value());
  EXPECT_FALSE(IsLocked(unlocked->element));
  EXPECT_FALSE(unlocked->isLocked);
  EXPECT_FALSE(unlocked->element.getAttribute("data-donner-locked").has_value())
      << "unlock should remove data-donner-locked, not set it to \"false\"";
}

TEST(LayersPanelTest, LockClickDeselectsLockedSubtreeAndPreservesOtherSelection) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <g id="group1">
      <rect id="child" x="0" y="0" width="10" height="10"/>
    </g>
    <rect id="outside" x="20" y="0" width="10" height="10"/>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);
  const std::optional<LayerTreeRow> child = FindRow(panel, "child");
  const std::optional<LayerTreeRow> outside = FindRow(panel, "outside");
  ASSERT_TRUE(child.has_value());
  ASSERT_TRUE(outside.has_value());
  app.setSelection(std::vector<svg::SVGElement>{child->element, outside->element});

  panel.handleLockClick(app, static_cast<std::size_t>(RowIndex(panel, "group1")));

  EXPECT_THAT(app.selectedElements(), testing::ElementsAre(outside->element));
  EXPECT_TRUE(panel.consumeSelectionChanged());
}

TEST(LayersPanelTest, LockSurvivesLoadFromSource) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="rect1" data-donner-locked="true" x="0" y="0" width="10" height="10"/>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);
  const std::optional<LayerTreeRow> row = FindRow(panel, "rect1");
  ASSERT_TRUE(row.has_value());
  // A `data-donner-locked` attribute present in the loaded source must be
  // detected - otherwise locks do not survive save/reload (or any full reparse).
  EXPECT_TRUE(IsLocked(row->element))
      << "data-donner-locked loaded from source was not detected by IsLocked";
  EXPECT_TRUE(row->isLocked);
}

TEST(LayersPanelTest, IsLockedReportsDescendantsLocked) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <g id="group1">
      <rect id="rect1" x="0" y="0" width="10" height="10"/>
    </g>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);
  const std::optional<LayerTreeRow> group = FindRow(panel, "group1");
  const std::optional<LayerTreeRow> child = FindRow(panel, "rect1");
  ASSERT_TRUE(group.has_value());
  ASSERT_TRUE(child.has_value());
  EXPECT_FALSE(IsLocked(group->element));
  EXPECT_FALSE(IsLocked(child->element));

  // Locking the group locks the group and its descendant.
  panel.handleLockClick(app, static_cast<std::size_t>(RowIndex(panel, "group1")));
  EXPECT_TRUE(app.document().flushFrame());
  panel.refreshSnapshot(app);
  const std::optional<LayerTreeRow> lockedGroup = FindRow(panel, "group1");
  const std::optional<LayerTreeRow> lockedChild = FindRow(panel, "rect1");
  ASSERT_TRUE(lockedGroup.has_value());
  ASSERT_TRUE(lockedChild.has_value());
  EXPECT_TRUE(IsLocked(lockedGroup->element));
  EXPECT_TRUE(IsLocked(lockedChild->element));
  EXPECT_TRUE(lockedChild->isLocked);

  // Unlocking the group releases the descendant too.
  panel.handleLockClick(app, static_cast<std::size_t>(RowIndex(panel, "group1")));
  EXPECT_TRUE(app.document().flushFrame());
  panel.refreshSnapshot(app);
  const std::optional<LayerTreeRow> unlockedGroup = FindRow(panel, "group1");
  const std::optional<LayerTreeRow> unlockedChild = FindRow(panel, "rect1");
  ASSERT_TRUE(unlockedGroup.has_value());
  ASSERT_TRUE(unlockedChild.has_value());
  EXPECT_FALSE(IsLocked(unlockedGroup->element));
  EXPECT_FALSE(IsLocked(unlockedChild->element));
}

TEST(LayersPanelTest, LockedElementTransformIsNoOp) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="locked" x="0" y="0" width="10" height="10"/>
    <rect id="free" x="20" y="0" width="10" height="10"/>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);
  const svg::SVGElement lockedElement = FindRow(panel, "locked")->element;
  const svg::SVGElement freeElement = FindRow(panel, "free")->element;

  // Lock the first rect.
  panel.handleLockClick(app, static_cast<std::size_t>(RowIndex(panel, "locked")));
  EXPECT_TRUE(app.document().flushFrame());
  ASSERT_TRUE(IsLocked(lockedElement));

  const Transform2d translation = Transform2d::Translate({5.0, 7.0});

  // A transform on the locked element is dropped: its transform stays identity.
  app.applyMutation(EditorCommand::SetTransformCommand(lockedElement, translation));
  (void)app.document().flushFrame();
  EXPECT_TRUE(lockedElement.cast<svg::SVGGraphicsElement>().transform().isIdentity());

  // The same transform on the unlocked element is applied.
  app.applyMutation(EditorCommand::SetTransformCommand(freeElement, translation));
  EXPECT_TRUE(app.document().flushFrame());
  EXPECT_FALSE(freeElement.cast<svg::SVGGraphicsElement>().transform().isIdentity());
}

TEST(LayersPanelTest, LockedElementDeleteIsNoOp) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="locked" x="0" y="0" width="10" height="10"/>
    <rect id="free" x="20" y="0" width="10" height="10"/>
  </svg>)");

  LayersPanel panel;
  panel.refreshSnapshot(app);
  const svg::SVGElement lockedElement = FindRow(panel, "locked")->element;
  const svg::SVGElement freeElement = FindRow(panel, "free")->element;

  panel.handleLockClick(app, static_cast<std::size_t>(RowIndex(panel, "locked")));
  EXPECT_TRUE(app.document().flushFrame());
  ASSERT_TRUE(IsLocked(lockedElement));

  // Deleting a locked element is dropped: it stays attached to the tree.
  app.applyMutation(EditorCommand::DeleteElementCommand(lockedElement));
  (void)app.document().flushFrame();
  EXPECT_TRUE(lockedElement.parentElement().has_value());

  // Deleting the unlocked element detaches it from the tree.
  app.applyMutation(EditorCommand::DeleteElementCommand(freeElement));
  EXPECT_TRUE(app.document().flushFrame());
  EXPECT_FALSE(freeElement.parentElement().has_value());
}

// ---------------------------------------------------------------------------
// Rendered thumbnails (Layers-panel previews are real Donner rasters, not
// ImGui-synthesized vector silhouettes -- CLAUDE.md "No Rendering Vector
// Graphics With ImGui").
// ---------------------------------------------------------------------------

namespace {

constexpr int kMaxThumbnailWidthPx = 42;
constexpr int kMaxThumbnailHeightPx = 24;

using svg::test::Alpha;
using svg::test::Near;
using svg::test::Rgba;

// Read the RGBA pixel at (x, y) from a renderer bitmap (row-bytes aware).
std::array<uint8_t, 4> ThumbnailPixelAt(const svg::RendererBitmap& bitmap, int x, int y) {
  const std::size_t index =
      static_cast<std::size_t>(y) * bitmap.rowBytes + static_cast<std::size_t>(x) * 4u;
  return {bitmap.pixels[index + 0], bitmap.pixels[index + 1], bitmap.pixels[index + 2],
          bitmap.pixels[index + 3]};
}

template <typename Predicate>
int CountThumbnailPixelsMatching(const svg::RendererBitmap& bitmap, Predicate predicate) {
  int count = 0;
  for (int y = 0; y < bitmap.dimensions.y; ++y) {
    for (int x = 0; x < bitmap.dimensions.x; ++x) {
      if (predicate(ThumbnailPixelAt(bitmap, x, y))) {
        ++count;
      }
    }
  }
  return count;
}

template <typename Predicate>
double AverageThumbnailXMatching(const svg::RendererBitmap& bitmap, Predicate predicate) {
  double sumX = 0.0;
  int count = 0;
  for (int y = 0; y < bitmap.dimensions.y; ++y) {
    for (int x = 0; x < bitmap.dimensions.x; ++x) {
      if (predicate(ThumbnailPixelAt(bitmap, x, y))) {
        sumX += static_cast<double>(x);
        ++count;
      }
    }
  }
  return count == 0 ? 0.0 : sumX / static_cast<double>(count);
}

bool IsBrightWarmThumbnailPixel(const std::array<uint8_t, 4>& px) {
  return px[3] > 180 && px[0] > 170 && px[1] > 110 && px[2] < 130;
}

bool IsDarkOpaqueThumbnailPixel(const std::array<uint8_t, 4>& px) {
  return px[3] > 220 && px[0] < 45 && px[1] < 60 && px[2] < 80;
}

std::string ReadFixture(std::string_view path) {
  std::ifstream input{donner::Runfiles::instance().Rlocation(std::string(path))};
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

}  // namespace

TEST(LayersPanelTest, RowThumbnailIsRealRender) {
  // A red rect row yields a thumbnail whose center pixel is red -- proving the
  // preview is a Donner raster of the element, not a normalized point list.
  EditorApp app;
  ASSERT_TRUE(
      app.loadFromString(R"SVG(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
    <rect id="solidRed" x="10" y="10" width="80" height="80" fill="rgb(220,0,0)"/>
  </svg>)SVG"));

  LayersPanel panel;
  panel.refreshSnapshot(app);

  const std::optional<LayerTreeRow> row = FindRow(panel, "solidRed");
  ASSERT_TRUE(row.has_value());

  const std::optional<svg::RendererBitmap> thumbnail = RowThumbnailBitmap(panel, row->stableId);
  ASSERT_TRUE(thumbnail.has_value()) << "geometry row must have a rendered thumbnail bitmap";
  ASSERT_FALSE(thumbnail->empty());
  ASSERT_EQ(thumbnail->dimensions, Vector2i(24, 24));

  const std::array<uint8_t, 4> center = ThumbnailPixelAt(*thumbnail, 12, 12);
  EXPECT_THAT(center, Rgba(Near(220, 6), Near(0, 6), Near(0, 6), Near(255, 6)))
      << "thumbnail center should be red";
}

TEST(LayersPanelTest, RowThumbnailIsCroppedToElementBounds) {
  // A small, far-off element should still fill its thumbnail. Rendering the
  // whole document viewport would leave the center transparent.
  EditorApp app;
  ASSERT_TRUE(
      app.loadFromString(R"SVG(<svg xmlns="http://www.w3.org/2000/svg" width="1000" height="1000">
    <rect id="smallOffOrigin" x="900" y="900" width="20" height="20" fill="rgb(20,180,40)"/>
  </svg>)SVG"));

  LayersPanel panel;
  panel.refreshSnapshot(app);

  const std::optional<LayerTreeRow> row = FindRow(panel, "smallOffOrigin");
  ASSERT_TRUE(row.has_value());

  const std::optional<svg::RendererBitmap> thumbnail = RowThumbnailBitmap(panel, row->stableId);
  ASSERT_TRUE(thumbnail.has_value()) << "geometry row must have a rendered thumbnail bitmap";
  ASSERT_FALSE(thumbnail->empty());
  ASSERT_EQ(thumbnail->dimensions, Vector2i(24, 24));

  const std::array<uint8_t, 4> center = ThumbnailPixelAt(*thumbnail, 12, 12);
  EXPECT_THAT(center, Rgba(Near(20, 6), Near(180, 6), Near(40, 6), Near(255, 6)))
      << "thumbnail center should show the off-origin rect fill";

  EXPECT_THAT(ThumbnailPixelAt(*thumbnail, 0, 12), Alpha(Near(255, 6)))
      << "the returned variable-sized thumbnail should be tight to the square element";
  EXPECT_THAT(ThumbnailPixelAt(*thumbnail, 23, 12), Alpha(Near(255, 6)))
      << "the returned variable-sized thumbnail should be tight to the square element";
  EXPECT_THAT(ThumbnailPixelAt(*thumbnail, 12, 0), Alpha(Near(255, 6)))
      << "row thumbnail should not leave top padding";
  EXPECT_THAT(ThumbnailPixelAt(*thumbnail, 12, 23), Alpha(Near(255, 6)))
      << "row thumbnail should not leave bottom padding";
}

TEST(LayersPanelTest, GroupThumbnailComposesChildren) {
  EditorApp app;
  ASSERT_TRUE(
      app.loadFromString(R"SVG(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
    <g id="halves">
      <rect x="0" y="0" width="50" height="100" fill="rgb(80,200,255)"/>
      <rect x="50" y="0" width="50" height="100" fill="rgb(210,210,0)"/>
    </g>
  </svg>)SVG"));

  LayersPanel panel;
  panel.refreshSnapshot(app);

  const std::optional<LayerTreeRow> group = FindRow(panel, "halves");
  ASSERT_TRUE(group.has_value());

  const std::optional<svg::RendererBitmap> thumbnail = RowThumbnailBitmap(panel, group->stableId);
  ASSERT_TRUE(thumbnail.has_value()) << "a group row composes its descendants into one thumbnail";
  ASSERT_FALSE(thumbnail->empty());
  ASSERT_EQ(thumbnail->dimensions, Vector2i(24, 24));

  const std::array<uint8_t, 4> leftPixel = ThumbnailPixelAt(*thumbnail, 6, 12);
  const std::array<uint8_t, 4> rightPixel = ThumbnailPixelAt(*thumbnail, 17, 12);
  EXPECT_THAT(leftPixel, Rgba(Near(80, 8), Near(200, 8), Near(255, 8), testing::_))
      << "left half should be blue";
  EXPECT_THAT(rightPixel, Rgba(Near(210, 8), Near(210, 8), testing::_, testing::_))
      << "right half should be yellow";
}

TEST(LayersPanelTest, DonnerSplashDonnerRowThumbnailShowsLetterFill) {
  EditorApp app;
  const std::string source = ReadFixture("donner_splash.svg");
  ASSERT_FALSE(source.empty());
  ASSERT_TRUE(app.loadFromString(source));

  LayersPanel panel;
  panel.refreshSnapshot(app);

  const std::optional<LayerTreeRow> row = FindRow(panel, "Donner");
  ASSERT_TRUE(row.has_value());

  const std::optional<svg::RendererBitmap> thumbnail = RowThumbnailBitmap(panel, row->stableId);
  ASSERT_TRUE(thumbnail.has_value());
  ASSERT_FALSE(thumbnail->empty());
  ASSERT_GT(thumbnail->dimensions.x, thumbnail->dimensions.y)
      << "the Donner wordmark thumbnail should use a wide content-sized bitmap";
  ASSERT_LE(thumbnail->dimensions.x, kMaxThumbnailWidthPx);
  ASSERT_LE(thumbnail->dimensions.y, kMaxThumbnailHeightPx);

  EXPECT_THAT(ThumbnailPixelAt(*thumbnail, 0, 0), Alpha(Near(0, 2)))
      << "the Donner row thumbnail should not include the document background";
  EXPECT_GT(CountThumbnailPixelsMatching(*thumbnail, IsBrightWarmThumbnailPixel), 30)
      << "the Donner row thumbnail should show yellow/white letter fill pixels";
  EXPECT_NEAR(AverageThumbnailXMatching(*thumbnail, IsBrightWarmThumbnailPixel),
              (static_cast<double>(thumbnail->dimensions.x) - 1.0) * 0.5, 3.0)
      << "the Donner letters should be centered in the row thumbnail";
  EXPECT_LT(CountThumbnailPixelsMatching(*thumbnail, IsDarkOpaqueThumbnailPixel),
            thumbnail->dimensions.x * thumbnail->dimensions.y / 2)
      << "a dark thumbnail means the row is showing background-like pixels instead of letters";
}

TEST(LayersPanelTest, DonnerSplashSunburstRowThumbnailCentersBrightContent) {
  EditorApp app;
  const std::string source = ReadFixture("donner_splash.svg");
  ASSERT_FALSE(source.empty());
  ASSERT_TRUE(app.loadFromString(source));

  LayersPanel panel;
  panel.refreshSnapshot(app);

  const std::optional<LayerTreeRow> row = FindRow(panel, "Sunburst");
  ASSERT_TRUE(row.has_value());

  const std::optional<svg::RendererBitmap> thumbnail = RowThumbnailBitmap(panel, row->stableId);
  ASSERT_TRUE(thumbnail.has_value());
  ASSERT_FALSE(thumbnail->empty());
  ASSERT_LE(thumbnail->dimensions.x, kMaxThumbnailWidthPx);
  ASSERT_LE(thumbnail->dimensions.y, kMaxThumbnailHeightPx);

  const int warmPixels = CountThumbnailPixelsMatching(*thumbnail, IsBrightWarmThumbnailPixel);
  ASSERT_GT(warmPixels, 35) << "the Sunburst row thumbnail should include the sun";
  EXPECT_NEAR(AverageThumbnailXMatching(*thumbnail, IsBrightWarmThumbnailPixel),
              (static_cast<double>(thumbnail->dimensions.x) - 1.0) * 0.5, 3.0)
      << "the sun should be centered in the row thumbnail instead of clipped to an edge";
}

TEST(LayersPanelTest, DonnerSplashSunburstRowThumbnailUsesFullElementBounds) {
  EditorApp app;
  const std::string source = ReadFixture("donner_splash.svg");
  ASSERT_FALSE(source.empty());
  ASSERT_TRUE(app.loadFromString(source));

  LayersPanel panel;
  panel.refreshSnapshot(app);

  const std::optional<LayerTreeRow> row = FindRow(panel, "Sunburst");
  ASSERT_TRUE(row.has_value());

  const std::optional<svg::RendererBitmap> thumbnail = RowThumbnailBitmap(panel, row->stableId);
  ASSERT_TRUE(thumbnail.has_value());
  ASSERT_FALSE(thumbnail->empty());

  EXPECT_EQ(thumbnail->dimensions.x, 41);
  EXPECT_EQ(thumbnail->dimensions.y, 24);
}

TEST(LayersPanelTest, DonnerSplashBlueCenterBurstRowThumbnailUsesFullElementBounds) {
  EditorApp app;
  const std::string source = ReadFixture("donner_splash.svg");
  ASSERT_FALSE(source.empty());
  ASSERT_TRUE(app.loadFromString(source));

  LayersPanel panel;
  panel.refreshSnapshot(app);

  const std::optional<LayerTreeRow> row = FindRow(panel, "Blue_center_burst");
  ASSERT_TRUE(row.has_value());

  const std::optional<svg::RendererBitmap> thumbnail = RowThumbnailBitmap(panel, row->stableId);
  ASSERT_TRUE(thumbnail.has_value());
  ASSERT_FALSE(thumbnail->empty());

  EXPECT_EQ(thumbnail->dimensions.x, 21);
  EXPECT_EQ(thumbnail->dimensions.y, 24);
}

TEST(LayersPanelTest, DonnerSplashBackgroundStickerThumbnailIsStableAfterCanvasRender) {
  EditorApp app;
  const std::string source = ReadFixture("donner_splash.svg");
  ASSERT_FALSE(source.empty());
  ASSERT_TRUE(app.loadFromString(source));

  svg::Renderer thumbnailRenderer;
  LayersPanel panel;
  panel.refreshSnapshot(app, &thumbnailRenderer);

  const std::optional<LayerTreeRow> firstRow = FindRow(panel, "Background_sticker");
  ASSERT_TRUE(firstRow.has_value());
  const std::optional<svg::RendererBitmap> firstThumbnail =
      RowThumbnailBitmap(panel, firstRow->stableId);
  ASSERT_TRUE(firstThumbnail.has_value());
  ASSERT_FALSE(firstThumbnail->empty());
  const svg::RendererBitmap first = *firstThumbnail;

  svg::Renderer canvasRenderer;
  canvasRenderer.draw(app.document().document());

  for (int refreshIndex = 0; refreshIndex < 3; ++refreshIndex) {
    panel.refreshSnapshot(app, &thumbnailRenderer);

    const std::optional<LayerTreeRow> row = FindRow(panel, "Background_sticker");
    ASSERT_TRUE(row.has_value());
    const std::optional<svg::RendererBitmap> thumbnail = RowThumbnailBitmap(panel, row->stableId);
    ASSERT_TRUE(thumbnail.has_value());
    ASSERT_FALSE(thumbnail->empty());
    CompareBitmapToBitmap(
        *thumbnail, first,
        "background_sticker_thumbnail_refresh_" + std::to_string(refreshIndex + 1),
        tests::PixelmatchIdentityParams());
  }
}

TEST(LayersPanelTest, RefreshSnapshotReusesThumbnailsWhenDocumentFrameIsUnchanged) {
  EditorApp app;
  ASSERT_TRUE(
      app.loadFromString(R"SVG(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="50">
    <rect id="left" x="0" y="0" width="50" height="50" fill="red"/>
    <rect id="right" x="50" y="0" width="50" height="50" fill="blue"/>
  </svg>)SVG"));

  svg::Renderer renderer;
  LayersPanel panel;
  panel.refreshSnapshot(app, &renderer);
  const LayersPanel::ThumbnailRefreshStats firstStats = panel.thumbnailRefreshStats();
  ASSERT_GT(firstStats.renderedCount, 0u);
  ASSERT_EQ(firstStats.reusedCount, 0u);

  panel.refreshSnapshot(app, &renderer);
  const LayersPanel::ThumbnailRefreshStats secondStats = panel.thumbnailRefreshStats();
  EXPECT_EQ(secondStats.documentFrameVersion, firstStats.documentFrameVersion);
  EXPECT_EQ(secondStats.renderedCount, 0u)
      << "idle sidebar frames must reuse thumbnails instead of rasterizing every row";
  EXPECT_EQ(secondStats.reusedCount, firstStats.renderedCount);

  const std::optional<svg::SVGElement> left = app.document().document().querySelector("#left");
  ASSERT_TRUE(left.has_value());
  app.applyMutation(EditorCommand::SetAttributeCommand(*left, "fill", "green"));
  ASSERT_TRUE(app.flushFrame());

  svg::Renderer canvasRenderer;
  canvasRenderer.draw(app.document().document());
  panel.refreshSnapshot(app, &renderer);
  const LayersPanel::ThumbnailRefreshStats changedStats = panel.thumbnailRefreshStats();
  EXPECT_NE(changedStats.documentFrameVersion, firstStats.documentFrameVersion);
  EXPECT_GT(changedStats.renderedCount, 0u)
      << "a real document-frame change must invalidate cached layer thumbnails";
}

TEST(LayersPanelTest, IncrementalRefreshRendersAtMostOneStaleThumbnailPerPass) {
  EditorApp app;
  ASSERT_TRUE(
      app.loadFromString(R"SVG(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="40">
    <rect id="left" x="0" y="0" width="40" height="40" fill="red"/>
    <rect id="middle" x="40" y="0" width="40" height="40" fill="green"/>
    <rect id="right" x="80" y="0" width="40" height="40" fill="blue"/>
  </svg>)SVG"));

  svg::Renderer renderer;
  LayersPanel panel;
  panel.refreshSnapshot(app, &renderer, LayersPanel::ThumbnailRefreshMode::RenderIncremental);
  const std::size_t rowCount = panel.thumbnailRefreshStats().rowCount;
  ASSERT_GT(rowCount, 1u);
  EXPECT_EQ(panel.thumbnailRefreshStats().renderedCount, 1u);
  EXPECT_EQ(panel.thumbnailRefreshStats().reusedCount, 0u);
  EXPECT_EQ(panel.thumbnailRefreshStats().deferredCount, rowCount - 1u);
  EXPECT_EQ(panel.thumbnailRefreshStats().snapshotRebuildCount, 1u);
  EXPECT_TRUE(panel.hasThumbnailRenderDemand());

  for (std::size_t pass = 1; pass < rowCount; ++pass) {
    panel.refreshSnapshot(app, &renderer, LayersPanel::ThumbnailRefreshMode::RenderIncremental);
    EXPECT_EQ(panel.thumbnailRefreshStats().renderedCount, 1u) << "pass=" << pass;
    EXPECT_EQ(panel.thumbnailRefreshStats().reusedCount, pass) << "pass=" << pass;
    EXPECT_EQ(panel.thumbnailRefreshStats().deferredCount, rowCount - pass - 1u) << "pass=" << pass;
    EXPECT_EQ(panel.thumbnailRefreshStats().snapshotRebuildCount, 0u)
        << "incremental thumbnail frames must not rebuild the full row/style snapshot; pass="
        << pass;
    EXPECT_EQ(panel.hasThumbnailRenderDemand(), pass + 1u < rowCount) << "pass=" << pass;
  }

  panel.refreshSnapshot(app, &renderer, LayersPanel::ThumbnailRefreshMode::RenderIncremental);
  EXPECT_EQ(panel.thumbnailRefreshStats().renderedCount, 0u);
  EXPECT_EQ(panel.thumbnailRefreshStats().reusedCount, rowCount);
  EXPECT_EQ(panel.thumbnailRefreshStats().deferredCount, 0u);
  EXPECT_EQ(panel.thumbnailRefreshStats().snapshotRebuildCount, 0u);
  EXPECT_FALSE(panel.hasThumbnailRenderDemand())
      << "a fully current cache must not arm another foreground-presentation wake";
}

TEST(LayersPanelTest, SwatchesOnlyReportsOnlyStaleThumbnailDemand) {
  EditorApp app;
  ASSERT_TRUE(
      app.loadFromString(R"SVG(<svg xmlns="http://www.w3.org/2000/svg" width="40" height="40">
    <rect id="shape" width="40" height="40" fill="red"/>
  </svg>)SVG"));

  LayersPanel panel;
  panel.refreshSnapshot(app, nullptr, LayersPanel::ThumbnailRefreshMode::SwatchesOnly,
                        /*canvasPresentationCurrent=*/false);
  ASSERT_GT(panel.visibleRowCount(), 0u);
  EXPECT_TRUE(panel.hasThumbnailRenderDemand());
  const std::size_t inspections = panel.thumbnailCacheInspectionCountForTesting();
  ASSERT_GT(inspections, 0u);
  EXPECT_TRUE(panel.hasThumbnailRenderDemand());
  EXPECT_EQ(panel.thumbnailCacheInspectionCountForTesting(), inspections)
      << "an unchanged demand query must use prepared queue metadata instead of rescanning rows";

  svg::Renderer renderer;
  panel.refreshSnapshot(app, &renderer, LayersPanel::ThumbnailRefreshMode::Render,
                        /*canvasPresentationCurrent=*/true);
  ASSERT_FALSE(panel.hasThumbnailRenderDemand());

  panel.refreshSnapshot(app, nullptr, LayersPanel::ThumbnailRefreshMode::SwatchesOnly,
                        /*canvasPresentationCurrent=*/false);
  EXPECT_FALSE(panel.hasThumbnailRenderDemand())
      << "a fully current cache must not request a presentation wake in swatches mode";
}

// The approved thumbnail PNGs are default-renderer goldens. The Geode wrapper
// keeps backend-independent layer panel behavior covered by the semantic tests
// below.
#if !defined(DONNER_EDITOR_WGPU)
struct LayerThumbnailGoldenCase {
  std::string_view displayName;
  std::string_view goldenPath;
};

constexpr std::array<LayerThumbnailGoldenCase, 9> kDonnerSplashLayerThumbnailGoldenCases = {{
    {"Background", "donner/editor/tests/testdata/layer_thumbnails/donner_splash_background.png"},
    {"Sunburst", "donner/editor/tests/testdata/layer_thumbnails/donner_splash_sunburst.png"},
    {"Background_sticker",
     "donner/editor/tests/testdata/layer_thumbnails/donner_splash_background_sticker.png"},
    {"Blue_center_burst",
     "donner/editor/tests/testdata/layer_thumbnails/donner_splash_blue_center_burst.png"},
    {"Lightning_logo_hit_bursts",
     "donner/editor/tests/testdata/layer_thumbnails/"
     "donner_splash_lightning_logo_hit_bursts.png"},
    {"Donner", "donner/editor/tests/testdata/layer_thumbnails/donner_splash_donner.png"},
    {"Donner_line", "donner/editor/tests/testdata/layer_thumbnails/donner_splash_donner_line.png"},
    {"Lightning_glow_dark",
     "donner/editor/tests/testdata/layer_thumbnails/donner_splash_lightning_glow_dark.png"},
    {"Lightning_glow_bright",
     "donner/editor/tests/testdata/layer_thumbnails/donner_splash_lightning_glow_bright.png"},
}};

TEST(LayersPanelTest, DonnerSplashRowThumbnailsMatchApprovedRendererGoldens) {
  EditorApp app;
  const std::string source = ReadFixture("donner_splash.svg");
  ASSERT_FALSE(source.empty());
  ASSERT_TRUE(app.loadFromString(source));

  LayersPanel panel;
  panel.refreshSnapshot(app);

  ASSERT_THAT(panel.rows(), testing::SizeIs(153));
  for (const LayerTreeRow& row : panel.rows()) {
    EXPECT_THAT(panel.rowThumbnail(row.stableId), testing::NotNull())
        << "Missing splash thumbnail for " << row.displayName;
  }

  for (const LayerThumbnailGoldenCase& testCase : kDonnerSplashLayerThumbnailGoldenCases) {
    const std::optional<LayerTreeRow> row = FindRow(panel, testCase.displayName);
    ASSERT_TRUE(row.has_value()) << "Missing layer row " << testCase.displayName;

    const svg::RendererImage* thumbnail = panel.rowThumbnail(row->stableId);
    ASSERT_NE(thumbnail, nullptr) << "Layer " << testCase.displayName
                                  << " must have a rendered thumbnail";
    CompareBitmapToGolden(thumbnail->bitmap(), testCase.goldenPath, testCase.displayName,
                          tests::PixelmatchIdentityParams());
  }
}
#endif

// ---------------------------------------------------------------------------
// Render-path: the right-aligned eye/lock buttons must actually receive clicks.
// Regression for a QA-found "lock/hide buttons don't respond" - the full-width
// SpanAllColumns row Selectable needs AllowOverlap or it eats the buttons' clicks.
// ---------------------------------------------------------------------------

class LayersPanelImGuiTest : public ::testing::Test {
protected:
  struct CheckerboardDiagnostics {
    int lightRectCount = 0;
    float maxLightRectWidth = 0.0f;
    float maxLightRectHeight = 0.0f;
  };

  struct LabelAlignmentDiagnostics {
    bool foundPreview = false;
    bool foundLabel = false;
    float previewCenterY = 0.0f;
    float labelCenterY = 0.0f;
  };

  struct ThumbnailImageDiagnostics {
    ImVec2 uvBottomRight;
    ImVec2 size;
  };

  struct IconButtonDiagnostics {
    int providerCalls = 0;
    int nonEmptyBitmaps = 0;
    int retinaBitmaps = 0;
    int imageQuads = 0;
  };

  struct FocusedFrameDiagnostics {
    int totalVertices = 0;
    bool popupOpen = false;
    bool hadKeyboardFocus = false;
  };

  // The panel draws its rows into a scrolling child region with its own draw list. Re-entering
  // that child by id after `render` (inside the same window) returns the list the rows drew into.
  static const ImDrawList* RowsDrawList() {
    ImGui::BeginChild(LayersPanel::kRowsChildId);
    const ImDrawList* drawList = ImGui::GetWindowDrawList();
    ImGui::EndChild();
    return drawList;
  }

  void SetUp() override {
    IMGUI_CHECKVERSION();
    ctx_ = ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(400, 300);
    io.ConfigMacOSXBehaviors = false;
    io.Fonts->Build();
  }

  void TearDown() override {
    if (ctx_ != nullptr) {
      ImGui::DestroyContext(ctx_);
      ctx_ = nullptr;
    }
  }

  // Render one Layers-panel frame in a fixed window with the given mouse state.
  void Frame(LayersPanel& panel, EditorApp& app, const ImVec2& mouse, bool down) {
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(400, 300);
    io.AddMousePosEvent(mouse.x, mouse.y);
    io.AddMouseButtonEvent(0, down);
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(300, 250), ImGuiCond_Always);
    ImGui::Begin("##layers_test", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar);
    panel.render(&app);
    ImGui::End();
    ImGui::Render();
  }

  FocusedFrameDiagnostics RenderFocusedFrame(
      LayersPanel& panel, EditorApp* liveApp, const std::vector<ImGuiKey>& pressedKeys = {},
      std::optional<std::uint64_t> popupStableId = std::nullopt, bool forceFocus = true) {
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(400, 300);
    io.AddMousePosEvent(-1.0f, -1.0f);
    io.AddMouseButtonEvent(0, false);
    for (ImGuiKey key : pressedKeys) {
      io.AddKeyEvent(key, true);
    }

    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(300, 250), ImGuiCond_Always);
    if (forceFocus) {
      ImGui::SetNextWindowFocus();
    }
    ImGui::Begin("##layers_focused_frame_test", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar);
    if (popupStableId.has_value()) {
      panel.openRowContextMenu(*popupStableId);
    }
    panel.render(liveApp);
    FocusedFrameDiagnostics diagnostics;
    if (popupStableId.has_value()) {
      diagnostics.popupOpen = panel.contextMenuStableId() == popupStableId;
    }
    diagnostics.hadKeyboardFocus = panel.hasKeyboardFocus();
    ImGui::End();
    ImGui::Render();
    if (const ImDrawData* drawData = ImGui::GetDrawData(); drawData != nullptr) {
      diagnostics.totalVertices = drawData->TotalVtxCount;
    }
    for (ImGuiKey key : pressedKeys) {
      io.AddKeyEvent(key, false);
    }
    return diagnostics;
  }

  int RenderCompositorDebugPanelFrame(
      CompositorDebugPanel& panel,
      const std::vector<svg::compositor::CompositorController::CompositeTileSnapshot>& tiles,
      const svg::compositor::CompositorController::StateSnapshot& state,
      Entity workerCompositorEntity, const Vector2i& viewportDesiredCanvas,
      const Vector2i& documentCanvas) {
    const PresentationCoverageDiagnostics coverageDiagnostics{
        .activeTilesViewportBounded = true,
        .overviewInfillAvailable = true,
        .activeRasterDocumentRect = Box2d::FromXYWH(0.0, 0.0, 50.0, 40.0),
        .overviewRasterDocumentRect = Box2d::FromXYWH(-10.0, -20.0, 100.0, 80.0),
        .activeOutputSizePx = Vector2i(160, 120),
        .overviewOutputSizePx = Vector2i(320, 240),
    };
    const svg::compositor::CompositorController::FastPathCounters fastPath{
        .fastPathFrames = 4,
        .slowPathFramesWithDirty = 2,
        .noDirtyFrames = 1,
    };
    const svg::compositor::CompositorController::RenderFrameStats renderStats{
        .immediateRasterizeMs = 1.25,
        .cachedRasterizeMs = 4.5,
        .immediateTileCount = 2,
        .cachedTileCount = 3,
    };

    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(720, 540);
    io.AddMousePosEvent(-1.0f, -1.0f);
    io.AddMouseButtonEvent(0, false);
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(700, 500), ImGuiCond_Always);
    ImGui::Begin("##compositor_debug_panel_test", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoSavedSettings);
    panel.render(tiles, state, workerCompositorEntity, /*viewportZoom=*/2.0,
                 /*viewportDpr=*/1.5, viewportDesiredCanvas, documentCanvas, coverageDiagnostics,
                 fastPath, renderStats);
    ImGui::End();
    ImGui::Render();

    const ImDrawData* drawData = ImGui::GetDrawData();
    return drawData != nullptr ? drawData->TotalVtxCount : 0;
  }

  int CountRightAffordanceTextRuns(LayersPanel& panel, EditorApp& app) {
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(400, 300);
    io.AddMousePosEvent(-1.0f, -1.0f);
    io.AddMouseButtonEvent(0, false);
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(300, 250), ImGuiCond_Always);
    ImGui::Begin("##layers_affordance_text_test", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar);
    panel.render(&app);
    const ImDrawList* drawList = RowsDrawList();
    const ImU32 textColor = ImGui::GetColorU32(ImGuiCol_Text);
    const float affordanceTextMinX =
        ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x - 72.0f;

    int count = 0;
    for (int i = 0; i < drawList->VtxBuffer.Size;) {
      if (drawList->VtxBuffer[i].col != textColor) {
        ++i;
        continue;
      }

      ImVec2 min = drawList->VtxBuffer[i].pos;
      ImVec2 max = drawList->VtxBuffer[i].pos;
      int j = i + 1;
      for (; j < drawList->VtxBuffer.Size && drawList->VtxBuffer[j].col == textColor; ++j) {
        const ImVec2 pos = drawList->VtxBuffer[j].pos;
        min.x = std::min(min.x, pos.x);
        min.y = std::min(min.y, pos.y);
        max.x = std::max(max.x, pos.x);
        max.y = std::max(max.y, pos.y);
      }

      const float width = max.x - min.x;
      const float height = max.y - min.y;
      if (min.x >= affordanceTextMinX && width <= 18.0f &&
          height <= ImGui::GetTextLineHeight() + 2.0f) {
        ++count;
      }
      i = j;
    }

    ImGui::End();
    ImGui::Render();
    return count;
  }

  IconButtonDiagnostics MeasureIconButtons(LayersPanel& panel, EditorApp& app) {
    constexpr ImTextureID kIconTexture = static_cast<ImTextureID>(0x5678);
    IconButtonDiagnostics diagnostics;
    const LayersPanel::IconTextureProvider iconTextureProvider =
        [&diagnostics](std::uint64_t, const EmbeddedSvgIconRaster& raster) {
          ++diagnostics.providerCalls;
          if (!raster.empty() && raster.dimensionsPx.x > 0 && raster.dimensionsPx.y > 0) {
            ++diagnostics.nonEmptyBitmaps;
          }
          if (!raster.empty() && raster.dimensionsPx.x >= 28 && raster.dimensionsPx.y >= 28) {
            ++diagnostics.retinaBitmaps;
          }
          return LayersPanel::IconTexture{
              .texture = kIconTexture,
              .uvBottomRight = Vector2d(1.0, 1.0),
          };
        };

    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(400, 300);
    io.AddMousePosEvent(-1.0f, -1.0f);
    io.AddMouseButtonEvent(0, false);
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(300, 250), ImGuiCond_Always);
    ImGui::Begin("##layers_icon_button_test", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar);
    panel.render(&app, {}, iconTextureProvider);
    const ImDrawList* drawList = RowsDrawList();
    for (int cmdIndex = 0; cmdIndex < drawList->CmdBuffer.Size; ++cmdIndex) {
      const ImDrawCmd& cmd = drawList->CmdBuffer[cmdIndex];
      if (cmd.GetTexID() == kIconTexture) {
        diagnostics.imageQuads += static_cast<int>(cmd.ElemCount / 6u);
      }
    }
    ImGui::End();
    ImGui::Render();
    return diagnostics;
  }

  // Render one Layers-panel frame and return how many vertices in the window's
  // draw list carry the locked-rejection flash red (RGBA 0xFF,0x1A,0x1A, any
  // alpha). The flash row paints a filled rect in that color via the draw-list
  // channel split, so a positive count proves the row background flashed red.
  // Alpha is ignored so the count is stable across fade intensity (the
  // intensity-driven alpha is asserted at the seam level instead).
  int CountFlashRedVertices(LayersPanel& panel, EditorApp& app) {
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(400, 300);
    io.AddMousePosEvent(-1.0f, -1.0f);  // mouse off-panel so hover chrome stays clear
    io.AddMouseButtonEvent(0, false);
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(300, 250), ImGuiCond_Always);
    ImGui::Begin("##layers_flash_test", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar);
    panel.render(&app);
    const ImDrawList* drawList = RowsDrawList();
    int count = 0;
    for (int i = 0; i < drawList->VtxBuffer.Size; ++i) {
      const ImU32 col = drawList->VtxBuffer[i].col;
      const int r = static_cast<int>((col >> IM_COL32_R_SHIFT) & 0xff);
      const int g = static_cast<int>((col >> IM_COL32_G_SHIFT) & 0xff);
      const int b = static_cast<int>((col >> IM_COL32_B_SHIFT) & 0xff);
      const int a = static_cast<int>((col >> IM_COL32_A_SHIFT) & 0xff);
      if (r == 0xff && g == 0x1a && b == 0x1a && a > 0) {
        ++count;
      }
    }
    ImGui::End();
    ImGui::Render();
    return count;
  }

  CheckerboardDiagnostics MeasureCheckerboard(LayersPanel& panel, EditorApp& app) {
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(400, 300);
    io.AddMousePosEvent(-1.0f, -1.0f);
    io.AddMouseButtonEvent(0, false);
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(300, 250), ImGuiCond_Always);
    ImGui::Begin("##layers_checkerboard_test", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar);
    panel.render(&app);
    const ImDrawList* drawList = RowsDrawList();

    constexpr ImU32 kLightCheckerColor = IM_COL32(120, 120, 120, 255);
    CheckerboardDiagnostics diagnostics;
    for (int i = 0; i + 3 < drawList->VtxBuffer.Size;) {
      bool isLightRect = true;
      for (int j = 0; j < 4; ++j) {
        if (drawList->VtxBuffer[i + j].col != kLightCheckerColor) {
          isLightRect = false;
          break;
        }
      }
      if (!isLightRect) {
        ++i;
        continue;
      }

      ImVec2 min = drawList->VtxBuffer[i].pos;
      ImVec2 max = drawList->VtxBuffer[i].pos;
      for (int j = 1; j < 4; ++j) {
        const ImVec2 pos = drawList->VtxBuffer[i + j].pos;
        min.x = std::min(min.x, pos.x);
        min.y = std::min(min.y, pos.y);
        max.x = std::max(max.x, pos.x);
        max.y = std::max(max.y, pos.y);
      }
      ++diagnostics.lightRectCount;
      diagnostics.maxLightRectWidth = std::max(diagnostics.maxLightRectWidth, max.x - min.x);
      diagnostics.maxLightRectHeight = std::max(diagnostics.maxLightRectHeight, max.y - min.y);
      i += 4;
    }

    ImGui::End();
    ImGui::Render();
    return diagnostics;
  }

  LabelAlignmentDiagnostics MeasureLabelAlignment(LayersPanel& panel, EditorApp& app,
                                                  std::string_view label) {
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(400, 300);
    io.AddMousePosEvent(-1.0f, -1.0f);
    io.AddMouseButtonEvent(0, false);
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(300, 250), ImGuiCond_Always);
    ImGui::Begin("##layers_label_alignment_test", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar);
    panel.render(&app);
    const ImDrawList* drawList = RowsDrawList();

    struct RectBounds {
      ImVec2 min;
      ImVec2 max;
    };

    constexpr ImU32 kLightCheckerColor = IM_COL32(120, 120, 120, 255);
    std::vector<RectBounds> lightRects;
    for (int i = 0; i + 3 < drawList->VtxBuffer.Size;) {
      bool isLightRect = true;
      for (int j = 0; j < 4; ++j) {
        if (drawList->VtxBuffer[i + j].col != kLightCheckerColor) {
          isLightRect = false;
          break;
        }
      }
      if (!isLightRect) {
        ++i;
        continue;
      }

      ImVec2 min = drawList->VtxBuffer[i].pos;
      ImVec2 max = drawList->VtxBuffer[i].pos;
      for (int j = 1; j < 4; ++j) {
        const ImVec2 pos = drawList->VtxBuffer[i + j].pos;
        min.x = std::min(min.x, pos.x);
        min.y = std::min(min.y, pos.y);
        max.x = std::max(max.x, pos.x);
        max.y = std::max(max.y, pos.y);
      }
      if (std::abs((max.x - min.x) - 4.0f) <= 0.001f &&
          std::abs((max.y - min.y) - 4.0f) <= 0.001f) {
        lightRects.push_back(RectBounds{.min = min, .max = max});
      }
      i += 4;
    }
    std::ranges::sort(lightRects, [](const RectBounds& lhs, const RectBounds& rhs) {
      if (std::abs(lhs.min.y - rhs.min.y) > 0.001f) {
        return lhs.min.y < rhs.min.y;
      }
      return lhs.min.x < rhs.min.x;
    });

    LabelAlignmentDiagnostics diagnostics;
    std::vector<RectBounds> previews;
    constexpr int kFullSizeLightRectsPerPreview = 18;
    for (std::size_t rectIndex = 0; rectIndex + kFullSizeLightRectsPerPreview <= lightRects.size();
         rectIndex += kFullSizeLightRectsPerPreview) {
      RectBounds preview = lightRects[rectIndex];
      for (std::size_t j = rectIndex + 1; j < rectIndex + kFullSizeLightRectsPerPreview; ++j) {
        preview.min.x = std::min(preview.min.x, lightRects[j].min.x);
        preview.min.y = std::min(preview.min.y, lightRects[j].min.y);
        preview.max.x = std::max(preview.max.x, lightRects[j].max.x);
        preview.max.y = std::max(preview.max.y, lightRects[j].max.y);
      }
      previews.push_back(preview);
    }
    if (!previews.empty()) {
      diagnostics.foundPreview = true;
      diagnostics.previewCenterY = (previews.front().min.y + previews.front().max.y) * 0.5f;
    }

    const ImU32 textColor = ImGui::GetColorU32(ImGuiCol_Text);
    const float expectedLabelWidth =
        ImGui::CalcTextSize(label.data(), label.data() + label.size()).x;
    for (int i = 0; i < drawList->VtxBuffer.Size;) {
      if (drawList->VtxBuffer[i].col != textColor) {
        ++i;
        continue;
      }

      ImVec2 min = drawList->VtxBuffer[i].pos;
      ImVec2 max = drawList->VtxBuffer[i].pos;
      int j = i + 1;
      for (; j < drawList->VtxBuffer.Size && drawList->VtxBuffer[j].col == textColor; ++j) {
        const ImVec2 pos = drawList->VtxBuffer[j].pos;
        min.x = std::min(min.x, pos.x);
        min.y = std::min(min.y, pos.y);
        max.x = std::max(max.x, pos.x);
        max.y = std::max(max.y, pos.y);
      }

      const float width = max.x - min.x;
      if (diagnostics.foundPreview && min.x > 40.0f &&
          std::abs(width - expectedLabelWidth) <= 4.0f &&
          std::abs(((min.y + max.y) * 0.5f) - diagnostics.previewCenterY) < 16.0f) {
        diagnostics.foundLabel = true;
        diagnostics.labelCenterY = (min.y + max.y) * 0.5f;
        break;
      }
      i = j;
    }

    ImGui::End();
    ImGui::Render();
    return diagnostics;
  }

  // `textureSnapshotProvider` mirrors the shell: backends that keep thumbnails on the GPU deliver
  // them through the snapshot provider, and `LayersPanel::render` prefers it when a row has a
  // texture. Tests pass both so the same case covers either presentation path.
  std::optional<ThumbnailImageDiagnostics> ThumbnailImageDrawDiagnostics(
      LayersPanel& panel, EditorApp& app,
      const LayersPanel::ThumbnailTextureProvider& textureProvider, ImTextureID texture,
      const LayersPanel::ThumbnailTextureSnapshotProvider& textureSnapshotProvider = {}) {
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(400, 300);
    io.AddMousePosEvent(-1.0f, -1.0f);
    io.AddMouseButtonEvent(0, false);
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(300, 250), ImGuiCond_Always);
    ImGui::Begin("##layers_thumbnail_uv_test", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar);
    panel.render(&app, textureProvider, LayersPanel::IconTextureProvider{},
                 /*minimumInteractionHeight=*/0.0f, textureSnapshotProvider);
    const ImDrawList* drawList = RowsDrawList();
    std::optional<ThumbnailImageDiagnostics> diagnostics;
    for (int cmdIndex = 0; cmdIndex < drawList->CmdBuffer.Size; ++cmdIndex) {
      const ImDrawCmd& cmd = drawList->CmdBuffer[cmdIndex];
      if (cmd.GetTexID() != texture) {
        continue;
      }

      ImVec2 maxUv(0.0f, 0.0f);
      ImVec2 minPos(FLT_MAX, FLT_MAX);
      ImVec2 maxPos(-FLT_MAX, -FLT_MAX);
      for (unsigned int elemOffset = 0; elemOffset < cmd.ElemCount; ++elemOffset) {
        const int idxOffset = static_cast<int>(cmd.IdxOffset + elemOffset);
        const int vertexIndex =
            static_cast<int>(cmd.VtxOffset) + static_cast<int>(drawList->IdxBuffer[idxOffset]);
        const ImVec2 uv = drawList->VtxBuffer[vertexIndex].uv;
        const ImVec2 pos = drawList->VtxBuffer[vertexIndex].pos;
        maxUv.x = std::max(maxUv.x, uv.x);
        maxUv.y = std::max(maxUv.y, uv.y);
        minPos.x = std::min(minPos.x, pos.x);
        minPos.y = std::min(minPos.y, pos.y);
        maxPos.x = std::max(maxPos.x, pos.x);
        maxPos.y = std::max(maxPos.y, pos.y);
      }
      diagnostics = ThumbnailImageDiagnostics{
          .uvBottomRight = maxUv,
          .size = ImVec2(maxPos.x - minPos.x, maxPos.y - minPos.y),
      };
      break;
    }
    ImGui::End();
    ImGui::Render();
    return diagnostics;
  }

  ImGuiContext* ctx_ = nullptr;
};

TEST_F(LayersPanelImGuiTest, CompositorDebugPanelRendersStateAndTileBranchesWithoutTextures) {
  using Controller = svg::compositor::CompositorController;
  using Tile = Controller::CompositeTileSnapshot;
  using Kind = Tile::Kind;
  using RefusalReason = Controller::PromoteRefusalReason;

  CompositorDebugPanel panel;
  Controller::StateSnapshot state{
      .activeHintsCount = 2,
      .layerCount = 3,
      .splitPathActive = true,
      .splitStaticLayersEntity = static_cast<Entity>(7u),
      .canvasSize = Vector2i(128, 128),
      .lastPromoteRefusalReason = RefusalReason::MemoryLimit,
      .lastPromoteRefusalEntity = static_cast<Entity>(9u),
  };

  EXPECT_GT(RenderCompositorDebugPanelFrame(panel, {}, state, entt::null, Vector2i(256, 256),
                                            Vector2i(256, 256)),
            0);

  std::vector<Tile> tiles;
  auto addTile = [&tiles](Kind kind, std::string id, std::string label) -> Tile& {
    Tile& tile = tiles.emplace_back();
    tile.kind = kind;
    tile.id = std::move(id);
    tile.label = std::move(label);
    tile.bitmapDims = Vector2i(64, 32);
    tile.thumbnailDims = Vector2i::Zero();
    tile.boundsCanvas = Box2d::FromXYWH(2.0, 3.0, 40.0, 20.0);
    tile.visible = true;
    return tile;
  };

  Tile& background = addTile(Kind::Background, "bg", "background");
  background.generation = 10;

  Tile& staticSegment = addTile(Kind::Segment, "seg:0", "segment 0");
  staticSegment.generation = 11;
  staticSegment.lastRasterizeMs = 0.75;
  staticSegment.immediate = true;
  staticSegment.staticHeuristicImmediate = true;
  staticSegment.immediateBudgetChargeMs = 0.5;
  staticSegment.immediateBudgetMs = 2.0;
  staticSegment.estimatedDrawOps = 3;
  staticSegment.estimatedPathVerbs = 15;
  staticSegment.spanRangeLabel = "rect..circle";

  Tile& dynamicSegment = addTile(Kind::Segment, "seg:1", "segment 1");
  dynamicSegment.generation = 12;
  dynamicSegment.lastRasterizeMs = 6.5;
  dynamicSegment.immediate = true;
  dynamicSegment.dynamicHeuristicImmediate = true;
  dynamicSegment.immediateBudgetMs = 2.0;
  dynamicSegment.estimatedDrawOps = 7;
  dynamicSegment.estimatedPathVerbs = 21;

  Tile& layer = addTile(Kind::Layer, "layer:5", "layer #5");
  layer.generation = 13;
  layer.lastRasterizeMs = 4.25;
  layer.demotedDynamicImmediate = true;
  layer.estimatedRetainedBytes = 8192;
  layer.hasValidBitmap = true;
  layer.isDragTarget = true;
  layer.spanRangeLabel = "drag target";

  Tile& foreground = addTile(Kind::Foreground, "fg", "foreground");
  foreground.generation = 14;

  EXPECT_GT(RenderCompositorDebugPanelFrame(panel, tiles, state, static_cast<Entity>(7u),
                                            Vector2i(512, 512), Vector2i(256, 256)),
            0);

  state.lastPromoteRefusalReason = RefusalReason::None;
  state.lastPromoteRefusalEntity = entt::null;
  EXPECT_GT(RenderCompositorDebugPanelFrame(panel, tiles, state, entt::null, Vector2i(512, 512),
                                            Vector2i(512, 512)),
            0);
}

TEST_F(LayersPanelImGuiTest, CheckerboardUsesFourPixelCells) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="rect1" x="0" y="0" width="10" height="10" fill="red"/>
  </svg>)");
  LayersPanel panel;
  panel.refreshSnapshot(app);

  const CheckerboardDiagnostics checkerboard = MeasureCheckerboard(panel, app);
  EXPECT_EQ(checkerboard.lightRectCount, static_cast<int>(panel.visibleRowCount()) * 18);
  EXPECT_NEAR(checkerboard.maxLightRectWidth, 4.0f, 0.001f);
  EXPECT_NEAR(checkerboard.maxLightRectHeight, 4.0f, 0.001f);
}

TEST_F(LayersPanelImGuiTest, RowLabelIsVerticallyCenteredInThumbnailRow) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="rect1" x="0" y="0" width="10" height="10" fill="red"/>
  </svg>)");
  LayersPanel panel;
  panel.refreshSnapshot(app);

  const LabelAlignmentDiagnostics alignment = MeasureLabelAlignment(panel, app, "rect1");
  ASSERT_TRUE(alignment.foundPreview) << "expected to find the rect row preview cell";
  ASSERT_TRUE(alignment.foundLabel) << "expected to find the rect row label text";
  EXPECT_NEAR(alignment.labelCenterY, alignment.previewCenterY, 0.75f)
      << "layer row text should be vertically centered against the rectangular thumbnail";
}

TEST_F(LayersPanelImGuiTest, ThumbnailImageUsesPayloadUv) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <g id="wide">
      <circle cx="5" cy="50" r="5" fill="red"/>
      <circle cx="95" cy="50" r="5" fill="blue"/>
    </g>
  </svg>)");
  LayersPanel panel;
  panel.refreshSnapshot(app);

  ImTextureID texture = static_cast<ImTextureID>(0x1234);
  const auto uploadWideThumbnail = [texture](const Vector2i& dimensions) {
    if (dimensions.x != 42 || dimensions.y >= 24) {
      return LayersPanel::ThumbnailTexture{};
    }
    return LayersPanel::ThumbnailTexture{
        .texture = texture,
        .uvBottomRight = Vector2d(42.0 / 64.0, 5.0 / 8.0),
    };
  };
  const LayersPanel::ThumbnailTextureProvider textureProvider =
      [&uploadWideThumbnail](std::uint64_t,
                             const svg::RendererBitmap& bitmap) -> LayersPanel::ThumbnailTexture {
    return uploadWideThumbnail(bitmap.dimensions);
  };
  const LayersPanel::ThumbnailTextureSnapshotProvider textureSnapshotProvider =
      [&uploadWideThumbnail](std::uint64_t,
                             const std::shared_ptr<const svg::RendererTextureSnapshot>& snapshot)
      -> LayersPanel::ThumbnailTexture { return uploadWideThumbnail(snapshot->dimensions()); };

  const std::optional<ThumbnailImageDiagnostics> diagnostics =
      ThumbnailImageDrawDiagnostics(panel, app, textureProvider, texture, textureSnapshotProvider);
  ASSERT_TRUE(diagnostics.has_value()) << "expected the row thumbnail to emit an image draw";
  EXPECT_NEAR(diagnostics->uvBottomRight.x, 42.0f / 64.0f, 0.001f);
  EXPECT_NEAR(diagnostics->uvBottomRight.y, 5.0f / 8.0f, 0.001f);
  EXPECT_NEAR(diagnostics->size.x, 42.0f, 0.001f);
  EXPECT_LT(diagnostics->size.y, 10.0f)
      << "wide, short thumbnails should draw at their returned content-sized height instead of "
         "stretching to the full row slot";
}

TEST_F(LayersPanelImGuiTest, DonnerSplashThumbnailImageDrawsAtRenderedBitmapSize) {
  EditorApp app;
  const std::string source = ReadFixture("donner_splash.svg");
  ASSERT_FALSE(source.empty());
  ASSERT_TRUE(app.loadFromString(source));

  LayersPanel panel;
  panel.refreshSnapshot(app);

  const std::optional<LayerTreeRow> donnerRow = FindRow(panel, "Donner");
  ASSERT_TRUE(donnerRow.has_value());
  const std::optional<svg::RendererBitmap> thumbnail =
      RowThumbnailBitmap(panel, donnerRow->stableId);
  ASSERT_TRUE(thumbnail.has_value());
  ASSERT_FALSE(thumbnail->empty());

  ImTextureID texture = static_cast<ImTextureID>(0x3456);
  const auto uploadTargetRow = [targetStableId = donnerRow->stableId,
                                texture](std::uint64_t stableId) {
    if (stableId != targetStableId) {
      return LayersPanel::ThumbnailTexture{};
    }
    return LayersPanel::ThumbnailTexture{
        .texture = texture,
        .uvBottomRight = Vector2d(1.0, 1.0),
    };
  };
  const LayersPanel::ThumbnailTextureProvider textureProvider =
      [&uploadTargetRow](std::uint64_t stableId,
                         const svg::RendererBitmap&) -> LayersPanel::ThumbnailTexture {
    return uploadTargetRow(stableId);
  };
  const LayersPanel::ThumbnailTextureSnapshotProvider textureSnapshotProvider =
      [&uploadTargetRow](std::uint64_t stableId,
                         const std::shared_ptr<const svg::RendererTextureSnapshot>&)
      -> LayersPanel::ThumbnailTexture { return uploadTargetRow(stableId); };

  const std::optional<ThumbnailImageDiagnostics> diagnostics =
      ThumbnailImageDrawDiagnostics(panel, app, textureProvider, texture, textureSnapshotProvider);
  ASSERT_TRUE(diagnostics.has_value()) << "expected the Donner row thumbnail to emit an image draw";
  EXPECT_NEAR(diagnostics->size.x, static_cast<float>(thumbnail->dimensions.x), 0.001f);
  EXPECT_NEAR(diagnostics->size.y, static_cast<float>(thumbnail->dimensions.y), 0.001f);
}

TEST_F(LayersPanelImGuiTest, LayerAffordancesDoNotDrawTextGlyphPlaceholders) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="rect1" x="0" y="0" width="10" height="10"/>
  </svg>)");
  LayersPanel panel;
  panel.refreshSnapshot(app);

  EXPECT_EQ(CountRightAffordanceTextRuns(panel, app), 0)
      << "layer visibility/lock affordances must be rendered SVG bitmap buttons, not the "
         "legacy one-character text placeholders";
}

TEST_F(LayersPanelImGuiTest, LayerAffordancesRenderSvgBitmapButtons) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="rect1" x="0" y="0" width="10" height="10"/>
  </svg>)");
  LayersPanel panel;
  panel.refreshSnapshot(app);

  const IconButtonDiagnostics diagnostics = MeasureIconButtons(panel, app);
  EXPECT_GE(diagnostics.providerCalls, 2)
      << "visible/unlocked rows should request eye and lock icon textures";
  EXPECT_EQ(diagnostics.providerCalls, diagnostics.nonEmptyBitmaps)
      << "icon texture requests must carry Donner-rendered Bootstrap SVG bitmaps";
  EXPECT_EQ(diagnostics.providerCalls, diagnostics.retinaBitmaps)
      << "layer affordance icons are drawn at 14 logical px and must be rasterized at 2x or "
         "higher before ImGui scales them";
  EXPECT_GE(diagnostics.imageQuads, 2) << "eye/lock controls should emit image quads";
}

TEST_F(LayersPanelImGuiTest, LayerAffordancesRenderHiddenAndLockedIconVariants) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="rect1" x="0" y="0" width="10" height="10"/>
  </svg>)");
  LayersPanel panel;
  panel.refreshSnapshot(app);
  const int rectIndex = RowIndex(panel, "rect1");
  ASSERT_GE(rectIndex, 0);

  panel.handleEyeClick(app, static_cast<std::size_t>(rectIndex));
  panel.handleLockClick(app, static_cast<std::size_t>(rectIndex));
  ASSERT_TRUE(app.document().flushFrame());
  panel.refreshSnapshot(app);
  const std::optional<LayerTreeRow> row = FindRow(panel, "rect1");
  ASSERT_TRUE(row.has_value());
  EXPECT_FALSE(row->isVisible);
  EXPECT_TRUE(row->isLocked);

  const IconButtonDiagnostics diagnostics = MeasureIconButtons(panel, app);
  EXPECT_GE(diagnostics.providerCalls, 2)
      << "hidden/locked rows should request the alternate eye and lock icon textures";
  EXPECT_EQ(diagnostics.providerCalls, diagnostics.nonEmptyBitmaps);
  EXPECT_EQ(diagnostics.providerCalls, diagnostics.retinaBitmaps);
  EXPECT_GE(diagnostics.imageQuads, 2);
}

TEST_F(LayersPanelImGuiTest, InlineRenameFieldRendersForTheActiveRow) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="rect1" x="0" y="0" width="10" height="10"/>
  </svg>)");
  LayersPanel panel;
  panel.refreshSnapshot(app);
  const std::optional<LayerTreeRow> row = FindRow(panel, "rect1");
  ASSERT_TRUE(row.has_value());

  panel.beginRename(row->stableId);
  EXPECT_EQ(panel.renamingStableId(), std::optional(row->stableId));

  const FocusedFrameDiagnostics diagnostics = RenderFocusedFrame(panel, &app);
  EXPECT_GT(diagnostics.totalVertices, 0);
  EXPECT_EQ(panel.renamingStableId(), std::optional(row->stableId))
      << "the inline rename edit should stay open until Enter or focus loss";
}

TEST_F(LayersPanelImGuiTest, RowContextMenusRenderVisibleAndLockedActionsWithoutImplicitMutation) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="visible" x="0" y="0" width="10" height="10"/>
    <rect id="hiddenLocked" x="20" y="0" width="10" height="10"/>
  </svg>)");
  LayersPanel panel;
  panel.refreshSnapshot(app);
  const int hiddenLockedIndex = RowIndex(panel, "hiddenLocked");
  ASSERT_GE(hiddenLockedIndex, 0);
  panel.handleEyeClick(app, static_cast<std::size_t>(hiddenLockedIndex));
  panel.handleLockClick(app, static_cast<std::size_t>(hiddenLockedIndex));
  ASSERT_TRUE(app.document().flushFrame());
  EXPECT_TRUE(panel.consumeQueuedMutation());
  panel.refreshSnapshot(app);

  const std::optional<LayerTreeRow> visible = FindRow(panel, "visible");
  const std::optional<LayerTreeRow> hiddenLocked = FindRow(panel, "hiddenLocked");
  ASSERT_TRUE(visible.has_value());
  ASSERT_TRUE(hiddenLocked.has_value());
  EXPECT_TRUE(visible->isVisible);
  EXPECT_FALSE(visible->isLocked);
  EXPECT_FALSE(hiddenLocked->isVisible);
  EXPECT_TRUE(hiddenLocked->isLocked);

  EXPECT_TRUE(RenderFocusedFrame(panel, &app, {}, visible->stableId).popupOpen);
  EXPECT_TRUE(RenderFocusedFrame(panel, &app, {}, hiddenLocked->stableId).popupOpen);
  EXPECT_FALSE(panel.consumeSelectionChanged());
  EXPECT_FALSE(panel.consumeQueuedMutation());
}

TEST_F(LayersPanelImGuiTest, KeyboardNavigationSelectsAdjacentRows) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);
  ASSERT_GE(panel.visibleRowCount(), 2u);
  const svg::SVGElement firstRow = panel.rows()[0].element;
  const svg::SVGElement secondRow = panel.rows()[1].element;

  RenderFocusedFrame(panel, &app, {ImGuiKey_DownArrow});
  RenderFocusedFrame(panel, &app, {ImGuiKey_Enter});
  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_EQ(app.selectedElements().front(), secondRow);
  EXPECT_TRUE(panel.consumeSelectionChanged());

  RenderFocusedFrame(panel, &app, {ImGuiKey_UpArrow});
  RenderFocusedFrame(panel, &app, {ImGuiKey_KeypadEnter});
  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_EQ(app.selectedElements().front(), firstRow);
  EXPECT_TRUE(panel.consumeSelectionChanged());
}

TEST_F(LayersPanelImGuiTest, KeyboardLeftAndRightToggleActiveGroupExpansion) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);
  const int groupIndex = RowIndex(panel, "groupA");
  ASSERT_GE(groupIndex, 0);
  const LayerTreeRow groupRow = panel.rows()[static_cast<std::size_t>(groupIndex)];
  ASSERT_TRUE(groupRow.hasChildren);
  ASSERT_TRUE(groupRow.isExpanded);

  panel.handleRowClick(app, static_cast<std::size_t>(groupIndex), LayersPanel::ClickModifiers{});
  RenderFocusedFrame(panel, &app, {ImGuiKey_LeftArrow});
  EXPECT_FALSE(panel.model().isExpanded(groupRow.stableId));

  panel.refreshSnapshot(app);
  RenderFocusedFrame(panel, &app, {ImGuiKey_RightArrow});
  EXPECT_TRUE(panel.model().isExpanded(groupRow.stableId));
}

TEST_F(LayersPanelImGuiTest, KeyboardLeftOnLeafMovesActiveRowToVisibleParent) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);
  const int rectIndex = RowIndex(panel, "rectTop");
  const int groupIndex = RowIndex(panel, "groupA");
  ASSERT_GE(rectIndex, 0);
  ASSERT_GE(groupIndex, 0);
  const svg::SVGElement groupElement = panel.rows()[static_cast<std::size_t>(groupIndex)].element;

  panel.handleRowClick(app, static_cast<std::size_t>(rectIndex), LayersPanel::ClickModifiers{});
  RenderFocusedFrame(panel, &app, {ImGuiKey_LeftArrow});
  RenderFocusedFrame(panel, &app, {ImGuiKey_Enter});

  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_EQ(app.selectedElements().front(), groupElement);
}

TEST_F(LayersPanelImGuiTest, LockButtonReceivesClick) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="rect1" x="0" y="0" width="10" height="10"/>
  </svg>)");
  LayersPanel panel;
  panel.refreshSnapshot(app);
  ASSERT_TRUE(FindRow(panel, "rect1").has_value());
  ASSERT_FALSE(FindRow(panel, "rect1")->isLocked);

  // The lock button is the right-most affordance on row 0. With the window at
  // (0,0) sized 300×250 (no title bar), the content right edge is ~292px and the
  // lock button sits just inside it on the first row's line (~16px down).
  const ImVec2 lockButton(284.0f, 16.0f);
  Frame(panel, app, lockButton, /*down=*/false);  // hover / settle layout
  Frame(panel, app, lockButton, /*down=*/true);   // press
  Frame(panel, app, lockButton, /*down=*/false);  // release → SmallButton fires

  EXPECT_TRUE(app.document().flushFrame()) << "clicking the lock button should queue a mutation";
  panel.refreshSnapshot(app);
  const std::optional<LayerTreeRow> locked = FindRow(panel, "rect1");
  ASSERT_TRUE(locked.has_value());
  EXPECT_TRUE(locked->isLocked) << "lock button click was eaten by the row Selectable";
}

// ---------------------------------------------------------------------------
// Locked-rejection row flash: clicking a locked element flashes its Layers row
// red in sync with the canvas outline flash.
// ---------------------------------------------------------------------------

// Seam-level: an active flash whose element matches a visible row reports that
// row index + its fade intensity; an unset/zero-intensity flash reports none.
TEST(LayersPanelTest, LockedFlashReportsRowAndIntensity) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);

  // No flash set: nothing flashes.
  EXPECT_EQ(panel.flashedRowIndex(), std::nullopt);
  EXPECT_FLOAT_EQ(panel.lockedRejectionFlashIntensity(), 0.0f);

  const int leafIdx = RowIndex(panel, "leaf");
  ASSERT_GE(leafIdx, 0);
  const svg::SVGElement leafElement = panel.rows()[static_cast<std::size_t>(leafIdx)].element;

  panel.setLockedRejectionFlash(
      LayersLockedRejectionFlash{.element = leafElement, .intensity = 0.6f});
  ASSERT_TRUE(panel.flashedRowIndex().has_value());
  EXPECT_EQ(*panel.flashedRowIndex(), static_cast<std::size_t>(leafIdx));
  EXPECT_FLOAT_EQ(panel.lockedRejectionFlashIntensity(), 0.6f);

  // A fully-faded (intensity 0) flash maps to no row even though it is set.
  panel.setLockedRejectionFlash(
      LayersLockedRejectionFlash{.element = leafElement, .intensity = 0.0f});
  EXPECT_EQ(panel.flashedRowIndex(), std::nullopt);

  // Clearing the flash drops it entirely.
  panel.setLockedRejectionFlash(
      LayersLockedRejectionFlash{.element = leafElement, .intensity = 0.6f});
  panel.setLockedRejectionFlash(std::nullopt);
  EXPECT_EQ(panel.flashedRowIndex(), std::nullopt);
  EXPECT_FLOAT_EQ(panel.lockedRejectionFlashIntensity(), 0.0f);
}

// ImGui-frame: an active flash paints the matching row's background red; no
// flash (or zero intensity) paints no red.
TEST_F(LayersPanelImGuiTest, LockedFlashPaintsRowBackgroundRed) {
  EditorApp app;
  LoadDocument(app, R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="rect1" x="0" y="0" width="10" height="10"/>
    <rect id="rect2" x="0" y="20" width="10" height="10"/>
  </svg>)");
  LayersPanel panel;
  panel.refreshSnapshot(app);
  const std::optional<LayerTreeRow> rect2Row = FindRow(panel, "rect2");
  ASSERT_TRUE(rect2Row.has_value());

  // No flash: the panel paints no flash-red anywhere.
  EXPECT_EQ(CountFlashRedVertices(panel, app), 0)
      << "Layers panel painted flash-red with no active locked-rejection flash";

  // Flash rect2's row: a red background rect appears (the row-rect quad
  // contributes flash-red vertices).
  panel.setLockedRejectionFlash(
      LayersLockedRejectionFlash{.element = rect2Row->element, .intensity = 1.0f});
  EXPECT_GT(CountFlashRedVertices(panel, app), 0)
      << "flashed locked row did not paint a red background";

  // Clearing the flash removes the red again.
  panel.setLockedRejectionFlash(std::nullopt);
  EXPECT_EQ(CountFlashRedVertices(panel, app), 0)
      << "row stayed red after the locked-rejection flash was cleared";
}

// --------------------------------------------------------------------------
// Subtree preview regression tests: row thumbnails must reflect exactly the
// row's subtree, including shadow-tree (<use>) expansions and text content.
// --------------------------------------------------------------------------

TEST(LayersPanelSubtreePreviewTest, LeafThumbnailExcludesOverlappingSibling) {
  EditorApp app;
  ASSERT_TRUE(
      app.loadFromString(R"SVG(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
    <g id="grp">
      <rect id="under" x="0" y="0" width="60" height="60" fill="rgb(220,0,0)"/>
      <rect id="over" x="30" y="30" width="60" height="60" fill="rgb(0,0,220)"/>
    </g>
  </svg>)SVG"));

  svg::Renderer renderer;
  auto under = app.document().document().querySelector("#under");
  auto over = app.document().document().querySelector("#over");
  ASSERT_TRUE(under.has_value());
  ASSERT_TRUE(over.has_value());

  const svg::RendererBitmap underBitmap = renderer.renderElement(*under, Vector2i(42, 24)).bitmap();
  ASSERT_FALSE(underBitmap.empty());
  const int bluePixelsInUnder = CountThumbnailPixelsMatching(
      underBitmap, [](const std::array<uint8_t, 4>& px) { return px[2] > 150 && px[0] < 100; });
  EXPECT_EQ(bluePixelsInUnder, 0) << "sibling content leaked into leaf thumbnail";

  const svg::RendererBitmap overBitmap = renderer.renderElement(*over, Vector2i(42, 24)).bitmap();
  ASSERT_FALSE(overBitmap.empty());
  const int redPixelsInOver = CountThumbnailPixelsMatching(
      overBitmap, [](const std::array<uint8_t, 4>& px) { return px[0] > 150 && px[2] < 100; });
  EXPECT_EQ(redPixelsInOver, 0) << "sibling content leaked into leaf thumbnail";
}

TEST(LayersPanelSubtreePreviewTest, NestedGroupThumbnailUnderTransformedParent) {
  EditorApp app;
  ASSERT_TRUE(
      app.loadFromString(R"SVG(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
    <g id="outer" transform="translate(100,100)">
      <g id="inner">
        <rect x="0" y="0" width="40" height="40" fill="rgb(0,200,0)"/>
      </g>
    </g>
  </svg>)SVG"));

  svg::Renderer renderer;
  auto inner = app.document().document().querySelector("#inner");
  ASSERT_TRUE(inner.has_value());
  const svg::RendererBitmap bitmap = renderer.renderElement(*inner, Vector2i(42, 24)).bitmap();
  ASSERT_FALSE(bitmap.empty());
  const std::array<uint8_t, 4> center =
      ThumbnailPixelAt(bitmap, bitmap.dimensions.x / 2, bitmap.dimensions.y / 2);
  EXPECT_THAT(center, Rgba(Near(0, 8), Near(200, 8), Near(0, 8), Near(255, 8)))
      << "nested group thumbnail should be tightly cropped to its own content";
}

TEST(LayersPanelSubtreePreviewTest, GroupThumbnailIncludesUseChild) {
  EditorApp app;
  ASSERT_TRUE(
      app.loadFromString(R"SVG(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
    <defs>
      <rect id="proto" x="0" y="0" width="50" height="100" fill="rgb(0,0,220)"/>
    </defs>
    <g id="grp">
      <rect x="50" y="0" width="50" height="100" fill="rgb(220,0,0)"/>
      <use href="#proto"/>
    </g>
  </svg>)SVG"));

  svg::Renderer renderer;
  auto grp = app.document().document().querySelector("#grp");
  ASSERT_TRUE(grp.has_value());
  const svg::RendererBitmap bitmap = renderer.renderElement(*grp, Vector2i(42, 24)).bitmap();
  ASSERT_FALSE(bitmap.empty());
  const int bluePixels = CountThumbnailPixelsMatching(
      bitmap, [](const std::array<uint8_t, 4>& px) { return px[2] > 150 && px[0] < 100; });
  EXPECT_GT(bluePixels, 0) << "use child missing from group thumbnail";
}

TEST(LayersPanelSubtreePreviewTest, HiddenSiblingExcludedFromGroupThumbnail) {
  EditorApp app;
  ASSERT_TRUE(
      app.loadFromString(R"SVG(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
    <g id="grp">
      <rect id="shown" x="0" y="0" width="100" height="100" fill="rgb(220,0,0)"/>
      <rect id="hidden" x="0" y="0" width="100" height="100" fill="rgb(0,0,220)" visibility="hidden"/>
    </g>
  </svg>)SVG"));

  svg::Renderer renderer;
  auto grp = app.document().document().querySelector("#grp");
  ASSERT_TRUE(grp.has_value());
  const svg::RendererBitmap bitmap = renderer.renderElement(*grp, Vector2i(42, 24)).bitmap();
  ASSERT_FALSE(bitmap.empty());
  const int bluePixels = CountThumbnailPixelsMatching(
      bitmap, [](const std::array<uint8_t, 4>& px) { return px[2] > 150 && px[0] < 100; });
  EXPECT_EQ(bluePixels, 0) << "visibility:hidden sibling rendered into group thumbnail";
}

TEST(LayersPanelSubtreePreviewTest, GroupThumbnailIncludesTextChild) {
  EditorApp app;
  ASSERT_TRUE(
      app.loadFromString(R"SVG(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
    <g id="grp">
      <rect x="0" y="0" width="10" height="10" fill="rgb(220,0,0)"/>
      <text x="20" y="60" font-size="40" fill="rgb(0,0,220)">Hello</text>
    </g>
  </svg>)SVG"));

  svg::Renderer renderer;
  auto grp = app.document().document().querySelector("#grp");
  ASSERT_TRUE(grp.has_value());
  const svg::RendererBitmap bitmap = renderer.renderElement(*grp, Vector2i(42, 24)).bitmap();
  ASSERT_FALSE(bitmap.empty());
  const int bluePixels = CountThumbnailPixelsMatching(
      bitmap, [](const std::array<uint8_t, 4>& px) { return px[2] > 150 && px[0] < 100; });
  EXPECT_GT(bluePixels, 0) << "text child missing from group thumbnail";
}

TEST(LayersPanelSubtreePreviewTest, UseLeafRowThumbnailShowsReferencedContent) {
  EditorApp app;
  ASSERT_TRUE(
      app.loadFromString(R"SVG(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
    <defs>
      <rect id="proto" x="0" y="0" width="100" height="100" fill="rgb(0,0,220)"/>
    </defs>
    <use id="theUse" href="#proto"/>
  </svg>)SVG"));

  LayersPanel panel;
  panel.refreshSnapshot(app);
  const std::optional<LayerTreeRow> useRow = FindRow(panel, "theUse");
  ASSERT_TRUE(useRow.has_value());
  const std::optional<svg::RendererBitmap> bitmap = RowThumbnailBitmap(panel, useRow->stableId);
  ASSERT_TRUE(bitmap.has_value()) << "use row has no rendered thumbnail (fell back to swatch)";
  const int bluePixels = CountThumbnailPixelsMatching(
      *bitmap, [](const std::array<uint8_t, 4>& px) { return px[2] > 150 && px[0] < 100; });
  EXPECT_GT(bluePixels, 0) << "use row thumbnail missing referenced content";
}

TEST(LayersPanelSubtreePreviewTest, SubtreeThumbnailsViaPanelForNestedRows) {
  // Drive the real panel path: the outer top-level group default-expands, so
  // the nested subgroup rows are visible and get their own thumbnails.
  EditorApp app;
  ASSERT_TRUE(
      app.loadFromString(R"SVG(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
    <g id="outer">
      <g id="left">
        <rect x="0" y="0" width="100" height="100" fill="rgb(220,0,0)"/>
      </g>
      <g id="right">
        <rect x="100" y="0" width="100" height="100" fill="rgb(0,0,220)"/>
      </g>
    </g>
  </svg>)SVG"));

  LayersPanel panel;
  panel.refreshSnapshot(app);
  const std::optional<LayerTreeRow> left = FindRow(panel, "left");
  const std::optional<LayerTreeRow> right = FindRow(panel, "right");
  ASSERT_TRUE(left.has_value());
  ASSERT_TRUE(right.has_value());

  const std::optional<svg::RendererBitmap> leftBitmap = RowThumbnailBitmap(panel, left->stableId);
  ASSERT_TRUE(leftBitmap.has_value());
  const int blueInLeft = CountThumbnailPixelsMatching(
      *leftBitmap, [](const std::array<uint8_t, 4>& px) { return px[2] > 150 && px[0] < 100; });
  EXPECT_EQ(blueInLeft, 0) << "left subgroup thumbnail contains right subgroup content";

  const std::optional<svg::RendererBitmap> rightBitmap = RowThumbnailBitmap(panel, right->stableId);
  ASSERT_TRUE(rightBitmap.has_value());
  const int redInRight = CountThumbnailPixelsMatching(
      *rightBitmap, [](const std::array<uint8_t, 4>& px) { return px[0] > 150 && px[2] < 100; });
  EXPECT_EQ(redInRight, 0) << "right subgroup thumbnail contains left subgroup content";
}

// ---------------------------------------------------------------------------
// Delete, New Layer, Duplicate, Group and Ungroup from the Layers panel.
// ---------------------------------------------------------------------------

using ::testing::ElementsAre;
using ::testing::HasSubstr;

/// Ids of the editor's selected elements, in selection order.
std::vector<std::string> SelectedIds(const EditorApp& app) {
  std::vector<std::string> ids;
  for (const svg::SVGElement& element : app.selectedElements()) {
    ids.emplace_back(element.id().str());
  }
  return ids;
}

/// Ids of the document root's element children, in document order.
std::vector<std::string> RootChildIds(EditorApp& app) {
  std::vector<std::string> ids;
  for (std::optional<svg::SVGElement> child = app.document().document().svgElement().firstChild();
       child.has_value(); child = child->nextSibling()) {
    ids.emplace_back(child->id().str());
  }
  return ids;
}

/// Click the row named @p name with @p mods, asserting it exists.
void ClickRow(LayersPanel& panel, EditorApp& app, std::string_view name,
              LayersPanel::ClickModifiers mods = {}) {
  const int index = RowIndex(panel, name);
  ASSERT_GE(index, 0) << "missing row " << name;
  panel.handleRowClick(app, static_cast<std::size_t>(index), mods);
}

/// Lock the row named @p name through the panel and apply it.
void LockRow(LayersPanel& panel, EditorApp& app, std::string_view name) {
  const int index = RowIndex(panel, name);
  ASSERT_GE(index, 0) << "missing row " << name;
  panel.handleLockClick(app, static_cast<std::size_t>(index));
  ASSERT_TRUE(app.flushFrame());
  ASSERT_TRUE(panel.consumeQueuedMutation());
  panel.refreshSnapshot(app);
}

constexpr std::string_view kReferencedSvg = R"(<svg xmlns="http://www.w3.org/2000/svg">
  <rect id="target" width="10" height="10" fill="red"/>
  <use href="#target" x="20"/>
  <use href="#target" x="40"/>
  <circle id="free" cx="50" cy="50" r="5"/>
</svg>)";

TEST(LayersPanelEditTest, SelectionActionsFollowTheSelection) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);

  LayersPanel::SelectionActions actions = LayersPanel::selectionActions(app);
  EXPECT_FALSE(actions.canDelete);
  EXPECT_FALSE(actions.duplicate.canApply);

  const svg::SVGElement root = app.document().document().svgElement();
  app.setSelection(root);
  actions = LayersPanel::selectionActions(app);
  EXPECT_FALSE(actions.canDelete) << "the document root is never deleted";
  EXPECT_FALSE(actions.duplicate.canApply);

  ClickRow(panel, app, "leaf");
  actions = LayersPanel::selectionActions(app);
  EXPECT_TRUE(actions.canDelete);
  EXPECT_TRUE(actions.duplicate.canApply);
}

TEST(LayersPanelEditTest, NewLayerIsUnavailableWithAReasonWithoutAnEditableSource) {
  EditorApp app;
  EXPECT_FALSE(LayersPanel::addLayerAvailability(app).canApply);
  EXPECT_THAT(LayersPanel::addLayerAvailability(app).reason, ::testing::HasSubstr("Open"));

  app.document().setDocument(svg::SVGDocument());
  ASSERT_TRUE(app.hasDocument());
  ASSERT_FALSE(app.document().document().hasSourceStore());
  const LayersPanel::ActionAvailability availability = LayersPanel::addLayerAvailability(app);
  EXPECT_FALSE(availability.canApply);
  EXPECT_THAT(availability.reason, ::testing::HasSubstr("no editable source"))
      << "the footer button's tooltip explains why it is disabled";

  ASSERT_TRUE(app.loadFromString(kSvg));
  EXPECT_TRUE(LayersPanel::addLayerAvailability(app).canApply);
}

TEST(LayersPanelEditTest, NewLayerRefusedForAnIncompleteReferenceScanShowsItsReason) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);
  panel.setDependentScanLimits({.maxElements = 1});

  EXPECT_FALSE(panel.handleAddLayer(app));
  EXPECT_THAT(panel.refusalNotice(), ::testing::HasSubstr("too large"))
      << "the footer shows why nothing was added";
  EXPECT_FALSE(panel.consumeQueuedMutation());

  panel.setDependentScanLimits({});
  EXPECT_TRUE(panel.handleAddLayer(app));
  EXPECT_THAT(panel.refusalNotice(), ::testing::IsEmpty()) << "a successful edit clears it";
}

TEST(LayersPanelEditTest, RefusalNoticeClearsWhenTheDocumentOrSelectionChanges) {
  const auto refuse = [](EditorApp& app, LayersPanel& panel) {
    panel.refreshSnapshot(app);
    panel.setDependentScanLimits({.maxElements = 1});
    ASSERT_FALSE(panel.handleAddLayer(app));
    ASSERT_THAT(panel.refusalNotice(), ::testing::Not(::testing::IsEmpty()));
    panel.setDependentScanLimits({});
    panel.refreshSnapshot(app);
    ASSERT_THAT(panel.refusalNotice(), ::testing::Not(::testing::IsEmpty()))
        << "an unchanged document keeps the notice";
  };

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  LayersPanel panel;

  refuse(app, panel);
  ASSERT_TRUE(app.loadFromString(kSvg));
  panel.refreshSnapshot(app);
  EXPECT_THAT(panel.refusalNotice(), ::testing::IsEmpty()) << "a new document clears it";

  ASSERT_TRUE(app.addLayer().has_value());
  ASSERT_TRUE(app.flushFrame());
  refuse(app, panel);
  app.undo();
  ASSERT_TRUE(app.flushFrame());
  panel.refreshSnapshot(app);
  EXPECT_THAT(panel.refusalNotice(), ::testing::IsEmpty()) << "an undo clears it";

  refuse(app, panel);
  const std::optional<svg::SVGElement> other = app.document().document().querySelector("g");
  ASSERT_TRUE(other.has_value());
  app.setSelection(*other);
  panel.refreshSnapshot(app);
  EXPECT_THAT(panel.refusalNotice(), ::testing::IsEmpty()) << "a selection change clears it";
}

TEST(LayersPanelEditTest, RefusalNoticeSurvivesFramesThatDoNotEditTheDocument) {
  constexpr std::string_view kAnimated =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
  <g id="groupA"><rect id="rectTop" width="10" height="10" fill="red"/></g>
  <circle id="leaf" cx="50" cy="50" r="5" fill="purple">
    <animate attributeName="r" begin="leaf.mousedown" dur="1s" to="20"/>
  </circle>
</svg>)";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kAnimated));
  LayersPanel panel;
  panel.refreshSnapshot(app);
  panel.setDependentScanLimits({.maxElements = 1});
  ASSERT_FALSE(panel.handleAddLayer(app));
  ASSERT_THAT(panel.refusalNotice(), ::testing::Not(::testing::IsEmpty()));
  panel.setDependentScanLimits({});

  // Playback and preview mouse events advance the frame version without editing the document.
  const std::uint64_t frameVersion = app.document().currentFrameVersion();
  ASSERT_TRUE(app.document().setAnimationTime(0.25));
  const std::optional<svg::SVGElement> leaf = app.document().document().querySelector("#leaf");
  ASSERT_TRUE(leaf.has_value());
  EXPECT_TRUE(app.document().dispatchMouseEvent(svg::EventType::MouseDown, *leaf));
  ASSERT_NE(app.document().currentFrameVersion(), frameVersion);
  panel.refreshSnapshot(app);
  EXPECT_THAT(panel.refusalNotice(), ::testing::HasSubstr("too large"))
      << "a frame that edits nothing keeps the notice";

  ASSERT_TRUE(app.addLayer().has_value());
  ASSERT_TRUE(app.flushFrame());
  panel.refreshSnapshot(app);
  EXPECT_THAT(panel.refusalNotice(), ::testing::IsEmpty()) << "a real edit clears it";
}

TEST(LayersPanelEditTest, RefusalNoticeSurvivesARefreshAfterChangesItAlreadySaw) {
  // The panel can skip refreshes while the renderer is busy. A refusal made after an edit or a
  // selection change that no refresh saw describes the current state, so the next refresh keeps it.
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);

  ASSERT_TRUE(app.addLayer().has_value());
  ASSERT_TRUE(app.flushFrame());
  panel.setDependentScanLimits({.maxElements = 1});
  ASSERT_FALSE(panel.handleAddLayer(app));
  panel.refreshSnapshot(app);
  EXPECT_THAT(panel.refusalNotice(), ::testing::HasSubstr("too large"))
      << "an edit made before the refusal";

  const std::optional<svg::SVGElement> leaf = app.document().document().querySelector("#leaf");
  ASSERT_TRUE(leaf.has_value());
  app.setSelection(*leaf);
  ASSERT_FALSE(panel.handleAddLayer(app));
  panel.refreshSnapshot(app);
  EXPECT_THAT(panel.refusalNotice(), ::testing::HasSubstr("too large"))
      << "a selection change made before the refusal";
}

TEST(LayersPanelEditTest, NewLayerUnderALockedRootIsRefusedWithTheFlashRequest) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg" id="root"
      data-donner-locked="true"><rect id="a" width="10" height="10"/></svg>)svg"));
  LayersPanel panel;
  panel.refreshSnapshot(app);

  EXPECT_FALSE(panel.handleAddLayer(app));
  const std::optional<svg::SVGElement> flashed = panel.consumeLockedRejectionRequest();
  ASSERT_TRUE(flashed.has_value());
  EXPECT_EQ(flashed->id(), "root");
  EXPECT_FALSE(panel.consumeQueuedMutation());
}

TEST(LayersPanelEditTest, DuplicateIsRefusedWithAReasonForElementsWithoutAFactory) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
      <filter id="f"><feFlood id="flood"/></filter>
      <rect id="r" width="10" height="10"/>
    </svg>)svg"));
  const std::optional<svg::SVGElement> flood = app.document().document().querySelector("#flood");
  ASSERT_TRUE(flood.has_value());
  app.setSelection(*flood);
  LayersPanel panel;
  panel.refreshSnapshot(app);

  const LayersPanel::SelectionActions actions = LayersPanel::selectionActions(app);
  EXPECT_FALSE(actions.duplicate.canApply);
  EXPECT_THAT(actions.duplicate.reason, ::testing::HasSubstr("cannot be duplicated"))
      << "the disabled menu item shows the reason as its tooltip";
  EXPECT_FALSE(panel.handleDuplicateSelection(app));
  EXPECT_FALSE(app.duplicateSelection());
  EXPECT_FALSE(panel.consumeQueuedMutation()) << "nothing was queued";
}

TEST(LayersPanelEditTest, DeleteRemovesSelectedRowsAsOneUndoStepThatRestoresTheSelection) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);
  const std::string sourceBefore(app.document().document().source());
  ClickRow(panel, app, "rectTop");
  ClickRow(panel, app, "leaf", {.ctrl = true});
  ASSERT_THAT(SelectedIds(app), ElementsAre("rectTop", "leaf"));

  EXPECT_EQ(panel.requestDeleteSelection(app), LayersPanel::DeleteRequestResult::Deleted);
  EXPECT_TRUE(panel.consumeQueuedMutation());
  ASSERT_TRUE(app.flushFrame());
  panel.refreshSnapshot(app);
  EXPECT_EQ(RowIndex(panel, "rectTop"), -1);
  EXPECT_EQ(RowIndex(panel, "leaf"), -1);
  EXPECT_GE(RowIndex(panel, "rectBottom"), 0);
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(app.document().document().source(), sourceBefore);
  EXPECT_THAT(SelectedIds(app), ElementsAre("rectTop", "leaf"));

  app.redo();
  ASSERT_TRUE(app.flushFrame());
  panel.refreshSnapshot(app);
  EXPECT_EQ(RowIndex(panel, "rectTop"), -1);
  EXPECT_EQ(RowIndex(panel, "leaf"), -1);
}

TEST(LayersPanelEditTest, DeleteRefusesWhenAnySelectedRowIsLockedAndRequestsTheFlash) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);
  LockRow(panel, app, "leaf");
  const std::string sourceBefore(app.document().document().source());
  ClickRow(panel, app, "rectTop");
  ClickRow(panel, app, "leaf", {.ctrl = true});

  EXPECT_EQ(panel.requestDeleteSelection(app), LayersPanel::DeleteRequestResult::RefusedLocked);
  const std::optional<svg::SVGElement> flashed = panel.consumeLockedRejectionRequest();
  ASSERT_TRUE(flashed.has_value());
  EXPECT_EQ(flashed->id(), "leaf");
  EXPECT_FALSE(panel.consumeLockedRejectionRequest().has_value()) << "the request is consumed";
  EXPECT_FALSE(panel.consumeQueuedMutation());
  EXPECT_FALSE(app.flushFrame());
  EXPECT_EQ(app.document().document().source(), sourceBefore);
  EXPECT_THAT(SelectedIds(app), ElementsAre("rectTop", "leaf"));
}

TEST(LayersPanelEditTest, DeleteRefusesAChildOfALockedGroup) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);
  LockRow(panel, app, "groupA");
  ClickRow(panel, app, "rectTop");

  EXPECT_EQ(panel.requestDeleteSelection(app), LayersPanel::DeleteRequestResult::RefusedLocked);
  const std::optional<svg::SVGElement> flashed = panel.consumeLockedRejectionRequest();
  ASSERT_TRUE(flashed.has_value());
  EXPECT_EQ(flashed->id(), "rectTop");
  EXPECT_FALSE(app.flushFrame());
}

TEST(LayersPanelEditTest, DeleteOfAReferencedElementAsksFirstAndCancelKeepsEverything) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kReferencedSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);
  const std::string sourceBefore(app.document().document().source());
  ClickRow(panel, app, "target");

  EXPECT_EQ(panel.requestDeleteSelection(app), LayersPanel::DeleteRequestResult::NeedsConfirmation);
  ASSERT_TRUE(panel.pendingDeletePrompt().has_value());
  EXPECT_EQ(panel.pendingDeletePrompt()->dependents,
            (ElementDependents{.count = 2, .complete = true}));
  EXPECT_THAT(panel.pendingDeletePrompt()->message, HasSubstr("2 objects reference the selection"));
  EXPECT_FALSE(panel.consumeQueuedMutation()) << "nothing is deleted until the prompt is answered";
  EXPECT_FALSE(app.flushFrame());

  panel.cancelPendingDelete();
  EXPECT_FALSE(panel.pendingDeletePrompt().has_value());
  EXPECT_FALSE(app.flushFrame());
  EXPECT_EQ(app.document().document().source(), sourceBefore);
}

TEST(LayersPanelEditTest, ConfirmingTheDependentPromptDeletesAsOneUndoStep) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kReferencedSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);
  const std::string sourceBefore(app.document().document().source());
  ClickRow(panel, app, "target");
  ASSERT_EQ(panel.requestDeleteSelection(app), LayersPanel::DeleteRequestResult::NeedsConfirmation);

  EXPECT_TRUE(panel.confirmPendingDelete(app));
  EXPECT_FALSE(panel.pendingDeletePrompt().has_value());
  EXPECT_TRUE(panel.consumeQueuedMutation());
  ASSERT_TRUE(app.flushFrame());
  EXPECT_FALSE(app.document().document().querySelector("#target").has_value());
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(app.document().document().source(), sourceBefore);
  EXPECT_THAT(SelectedIds(app), ElementsAre("target"));
}

TEST(LayersPanelEditTest, UnreferencedElementsDeleteWithoutAPrompt) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kReferencedSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);
  ClickRow(panel, app, "free");

  EXPECT_EQ(panel.requestDeleteSelection(app), LayersPanel::DeleteRequestResult::Deleted);
  EXPECT_FALSE(panel.pendingDeletePrompt().has_value());
}

TEST(LayersPanelEditTest, ConfirmDoesNothingWhenTheSelectionChangedSinceThePrompt) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kReferencedSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);
  const std::string sourceBefore(app.document().document().source());
  ClickRow(panel, app, "target");
  ASSERT_EQ(panel.requestDeleteSelection(app), LayersPanel::DeleteRequestResult::NeedsConfirmation);
  ClickRow(panel, app, "free");

  EXPECT_FALSE(panel.confirmPendingDelete(app));
  EXPECT_FALSE(panel.pendingDeletePrompt().has_value());
  EXPECT_FALSE(app.flushFrame());
  EXPECT_EQ(app.document().document().source(), sourceBefore);
}

TEST(LayersPanelEditTest, DependentPromptSaysWhenTheCountCouldNotFinish) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kReferencedSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);
  panel.setDependentScanLimits(DependentScanLimits{.maxElements = 3});
  ClickRow(panel, app, "free");

  EXPECT_EQ(panel.requestDeleteSelection(app), LayersPanel::DeleteRequestResult::NeedsConfirmation)
      << "an unfinished count asks even when it found nothing yet";
  ASSERT_TRUE(panel.pendingDeletePrompt().has_value());
  EXPECT_FALSE(panel.pendingDeletePrompt()->dependents.complete);
  EXPECT_THAT(panel.pendingDeletePrompt()->message, HasSubstr("could not all be counted"));
}

TEST(LayersPanelEditTest, DeleteWithNothingDeletableIsANoOp) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);

  EXPECT_EQ(panel.requestDeleteSelection(app), LayersPanel::DeleteRequestResult::NothingToDelete);
  app.setSelection(app.document().document().svgElement());
  EXPECT_EQ(panel.requestDeleteSelection(app), LayersPanel::DeleteRequestResult::NothingToDelete);
  EXPECT_FALSE(app.flushFrame());
}

TEST(LayersPanelEditTest, NewLayerGoesAboveTheSelectedLayerIsSelectedAndStartsRename) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);
  const std::string sourceBefore(app.document().document().source());
  ClickRow(panel, app, "rectTop");

  ASSERT_TRUE(panel.handleAddLayer(app));
  EXPECT_TRUE(panel.consumeQueuedMutation());
  ASSERT_TRUE(app.flushFrame());
  panel.refreshSnapshot(app);

  EXPECT_THAT(RootChildIds(app), ElementsAre("groupA", "layer-2", "leaf"));
  EXPECT_THAT(SelectedIds(app), ElementsAre("layer-2"));
  const std::optional<LayerTreeRow> layerRow = FindRow(panel, "layer-2");
  ASSERT_TRUE(layerRow.has_value()) << "an empty layer still gets a row";
  EXPECT_TRUE(layerRow->isSelected);
  EXPECT_EQ(panel.renamingStableId(), std::optional(layerRow->stableId))
      << "inline rename starts on the new layer";
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(app.document().document().source(), sourceBefore);
  EXPECT_THAT(SelectedIds(app), ElementsAre("rectTop"));
}

TEST(LayersPanelEditTest, NewLayerGoesOnTopWithNothingSelected) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);

  ASSERT_TRUE(panel.handleAddLayer(app));
  ASSERT_TRUE(app.flushFrame());
  panel.refreshSnapshot(app);

  EXPECT_THAT(RootChildIds(app), ElementsAre("groupA", "leaf", "layer-2"));
  ASSERT_FALSE(panel.rows().empty());
  EXPECT_EQ(panel.rows().back().displayName, "layer-2") << "the top layer is the last row";
}

TEST(LayersPanelEditTest, DuplicateCopiesTheSelectedRowAboveItselfAsOneUndoStep) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);
  const std::string sourceBefore(app.document().document().source());
  ClickRow(panel, app, "groupA");

  ASSERT_TRUE(panel.handleDuplicateSelection(app));
  EXPECT_TRUE(panel.consumeQueuedMutation());
  ASSERT_TRUE(app.flushFrame());
  panel.refreshSnapshot(app);

  EXPECT_THAT(RootChildIds(app), ElementsAre("groupA", "groupA_copy", "leaf"));
  EXPECT_THAT(SelectedIds(app), ElementsAre("groupA_copy"));
  EXPECT_TRUE(app.document().document().querySelector("#rectTop_copy").has_value())
      << "ids inside the copy are made unique";
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(app.document().document().source(), sourceBefore);
  EXPECT_THAT(SelectedIds(app), ElementsAre("groupA"));
}

TEST(LayersPanelEditTest, DuplicateRefusesALockedRowAndRequestsTheFlash) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);
  LockRow(panel, app, "leaf");
  ClickRow(panel, app, "leaf");

  EXPECT_FALSE(panel.handleDuplicateSelection(app));
  const std::optional<svg::SVGElement> flashed = panel.consumeLockedRejectionRequest();
  ASSERT_TRUE(flashed.has_value());
  EXPECT_EQ(flashed->id(), "leaf");
  EXPECT_FALSE(app.flushFrame());
}

TEST(LayersPanelEditTest, GroupAndUngroupRouteThroughTheEditorCommands) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="a" width="10" height="10"/>
    <rect id="b" x="20" width="10" height="10"/>
  </svg>)"));
  LayersPanel panel;
  panel.refreshSnapshot(app);
  const std::string sourceBefore(app.document().document().source());

  ClickRow(panel, app, "a");
  EXPECT_FALSE(LayersPanel::selectionActions(app).group.canApply) << "one element is not groupable";
  EXPECT_FALSE(panel.handleGroupSelection(app, /*ungroup=*/false));

  ClickRow(panel, app, "b", {.ctrl = true});
  ASSERT_TRUE(LayersPanel::selectionActions(app).group.canApply);
  ASSERT_TRUE(panel.handleGroupSelection(app, /*ungroup=*/false));
  EXPECT_TRUE(panel.consumeQueuedMutation());
  ASSERT_TRUE(app.flushFrame());
  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_EQ(app.selectedElements().front().type(), svg::ElementType::G);

  ASSERT_TRUE(LayersPanel::selectionActions(app).ungroup.canApply);
  ASSERT_TRUE(panel.handleGroupSelection(app, /*ungroup=*/true));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(RootChildIds(app), ElementsAre("a", "b"));
  EXPECT_THAT(SelectedIds(app), ElementsAre("a", "b"));

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(app.document().document().source(), sourceBefore);
}

TEST_F(LayersPanelImGuiTest, DeleteAndBackspaceDeleteTheSelectionWhenThePanelHasFocus) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);

  ClickRow(panel, app, "leaf");
  EXPECT_TRUE(RenderFocusedFrame(panel, &app, {ImGuiKey_Delete}).hadKeyboardFocus);
  EXPECT_TRUE(panel.consumeQueuedMutation());
  ASSERT_TRUE(app.flushFrame());
  EXPECT_FALSE(app.document().document().querySelector("#leaf").has_value());

  panel.refreshSnapshot(app);
  ClickRow(panel, app, "rectTop");
  RenderFocusedFrame(panel, &app, {ImGuiKey_Backspace});
  EXPECT_TRUE(panel.consumeQueuedMutation());
  ASSERT_TRUE(app.flushFrame());
  EXPECT_FALSE(app.document().document().querySelector("#rectTop").has_value());
  EXPECT_EQ(app.undoTimeline().entryCount(), 2u);
}

TEST_F(LayersPanelImGuiTest, KeyboardFocusLapsesWhenThePanelIsNotDrawn) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);

  ASSERT_TRUE(RenderFocusedFrame(panel, &app).hadKeyboardFocus);
  EXPECT_TRUE(panel.hasKeyboardFocus());

  // Two frames that do not draw the panel, as when another compact sheet replaces it.
  for (int frame = 0; frame < 2; ++frame) {
    ImGui::NewFrame();
    ImGui::Render();
  }
  EXPECT_FALSE(panel.hasKeyboardFocus())
      << "a panel that is not drawn must not hold back the canvas Delete shortcut";
}

TEST_F(LayersPanelImGuiTest, DeleteKeyRefusesLockedRowsWithTheFlashRequest) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);
  LockRow(panel, app, "leaf");
  ClickRow(panel, app, "leaf");

  RenderFocusedFrame(panel, &app, {ImGuiKey_Delete});
  const std::optional<svg::SVGElement> flashed = panel.consumeLockedRejectionRequest();
  ASSERT_TRUE(flashed.has_value());
  EXPECT_EQ(flashed->id(), "leaf");
  EXPECT_FALSE(app.flushFrame());
}

TEST_F(LayersPanelImGuiTest, BackspaceWhileRenamingEditsTheNameInsteadOfDeleting) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);
  ClickRow(panel, app, "leaf");
  const std::optional<LayerTreeRow> row = FindRow(panel, "leaf");
  ASSERT_TRUE(row.has_value());
  panel.beginRename(row->stableId);

  RenderFocusedFrame(panel, &app);
  RenderFocusedFrame(panel, &app, {ImGuiKey_Backspace});
  EXPECT_FALSE(panel.consumeQueuedMutation());
  EXPECT_FALSE(app.flushFrame());
  EXPECT_TRUE(app.document().document().querySelector("#leaf").has_value());
}

TEST_F(LayersPanelImGuiTest, DependentPromptRendersAsAModalAndEscapeCancels) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kReferencedSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);
  ClickRow(panel, app, "target");

  // Once the prompt is up, frames leave focus where ImGui puts it (on the modal). ImGui applies
  // one event per key per frame, so an empty frame separates each key's release from its next
  // press.
  const auto promptFrame = [&](const std::vector<ImGuiKey>& keys) {
    RenderFocusedFrame(panel, &app, keys, std::nullopt, /*forceFocus=*/false);
  };

  RenderFocusedFrame(panel, &app, {ImGuiKey_Delete});
  ASSERT_TRUE(panel.pendingDeletePrompt().has_value());
  EXPECT_TRUE(panel.deletePromptShown()) << "the prompt opens in the same frame as the key";

  promptFrame({});
  EXPECT_TRUE(panel.deletePromptShown());
  promptFrame({ImGuiKey_Delete});
  promptFrame({});
  EXPECT_TRUE(panel.pendingDeletePrompt().has_value())
      << "Delete while the prompt is open does not answer it";
  EXPECT_TRUE(panel.deletePromptShown());
  EXPECT_FALSE(app.flushFrame());

  promptFrame({ImGuiKey_Escape});
  promptFrame({});
  EXPECT_FALSE(panel.pendingDeletePrompt().has_value());
  EXPECT_FALSE(panel.deletePromptShown());
  EXPECT_FALSE(app.flushFrame());
  EXPECT_TRUE(app.document().document().querySelector("#target").has_value());
}

TEST_F(LayersPanelImGuiTest, DependentPromptStaysPendingWhenFocusMovesAway) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kReferencedSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);
  ClickRow(panel, app, "target");

  RenderFocusedFrame(panel, &app, {ImGuiKey_Delete});
  ASSERT_TRUE(panel.pendingDeletePrompt().has_value());
  // Forcing focus back to the panel window closes ImGui popups; the question is still unanswered.
  for (int frame = 0; frame < 4; ++frame) {
    RenderFocusedFrame(panel, &app);
    EXPECT_TRUE(panel.pendingDeletePrompt().has_value()) << "frame " << frame;
  }
  EXPECT_FALSE(app.flushFrame());
}

TEST_F(LayersPanelImGuiTest, FooterButtonsSitOnTheSpacingGridAndShowDisabledState) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);

  RenderFocusedFrame(panel, &app);
  ASSERT_TRUE(panel.footerLayout().has_value());
  LayersPanel::FooterLayout layout = *panel.footerLayout();
  EXPECT_TRUE(layout.addLayerEnabled);
  EXPECT_FALSE(layout.deleteEnabled) << "Delete is disabled with nothing selected";
  for (const Box2d& button : {layout.addLayerButton, layout.deleteButton}) {
    EXPECT_DOUBLE_EQ(button.width(), 24.0);
    EXPECT_DOUBLE_EQ(button.height(), 24.0);
    EXPECT_LE(button.bottomRight.y, 250.0) << "the footer stays inside the panel";
  }
  EXPECT_DOUBLE_EQ(layout.deleteButton.topLeft.x - layout.addLayerButton.bottomRight.x, 4.0)
      << "buttons are one spacing unit apart";
  EXPECT_DOUBLE_EQ(layout.deleteButton.topLeft.y, layout.addLayerButton.topLeft.y);

  ClickRow(panel, app, "leaf");
  RenderFocusedFrame(panel, &app);
  EXPECT_TRUE(panel.footerLayout()->deleteEnabled);

  // Compact touch layouts grow the buttons to the 44 px target, still on the 4 px grid.
  ImGui::GetIO().AddMousePosEvent(-1.0f, -1.0f);
  ImGui::NewFrame();
  ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(300, 250), ImGuiCond_Always);
  ImGui::Begin(
      "##layers_compact_test", nullptr,
      ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings);
  panel.render(&app, {}, {}, /*minimumInteractionHeight=*/44.0f);
  ImGui::End();
  ImGui::Render();
  EXPECT_DOUBLE_EQ(panel.footerLayout()->deleteButton.width(), 44.0);
}

TEST_F(LayersPanelImGuiTest, FooterButtonsAddALayerAndDeleteTheSelectionOnClick) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);
  ClickRow(panel, app, "leaf");
  Frame(panel, app, ImVec2(-1.0f, -1.0f), /*down=*/false);
  ASSERT_TRUE(panel.footerLayout().has_value());

  const auto clickAt = [&](const Box2d& bounds) {
    const ImVec2 center(static_cast<float>((bounds.topLeft.x + bounds.bottomRight.x) * 0.5),
                        static_cast<float>((bounds.topLeft.y + bounds.bottomRight.y) * 0.5));
    Frame(panel, app, center, /*down=*/false);
    Frame(panel, app, center, /*down=*/true);
    Frame(panel, app, center, /*down=*/false);
  };

  clickAt(panel.footerLayout()->deleteButton);
  EXPECT_TRUE(panel.consumeQueuedMutation());
  ASSERT_TRUE(app.flushFrame());
  EXPECT_FALSE(app.document().document().querySelector("#leaf").has_value());

  panel.refreshSnapshot(app);
  clickAt(panel.footerLayout()->addLayerButton);
  EXPECT_TRUE(panel.consumeQueuedMutation());
  ASSERT_TRUE(app.flushFrame());
  EXPECT_TRUE(app.document().document().querySelector("#layer-2").has_value());
}

TEST_F(LayersPanelImGuiTest, RightClickOnAnUnselectedRowSelectsItAndOpensItsMenu) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);
  ClickRow(panel, app, "rectTop");
  const std::optional<LayerTreeRow> leafRow = FindRow(panel, "leaf");
  ASSERT_TRUE(leafRow.has_value());

  // The leaf is the last of four rows (groupA, rectTop, rectBottom, leaf); each row is one
  // preview cell tall, starting below the window padding.
  const ImVec2 leafCenter(120.0f, 8.0f + 24.0f * 3.5f + ImGui::GetStyle().ItemSpacing.y * 3.0f);
  ImGuiIO& io = ImGui::GetIO();
  const auto rightClickFrame = [&](bool down) {
    io.AddMousePosEvent(leafCenter.x, leafCenter.y);
    io.AddMouseButtonEvent(1, down);
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(300, 250), ImGuiCond_Always);
    ImGui::Begin("##layers_test", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar);
    panel.render(&app);
    ImGui::End();
    ImGui::Render();
  };
  rightClickFrame(false);
  rightClickFrame(true);
  rightClickFrame(false);

  EXPECT_THAT(SelectedIds(app), ElementsAre("leaf"));
  EXPECT_EQ(panel.contextMenuStableId(), std::optional(leafRow->stableId));
}

TEST_F(LayersPanelImGuiTest, RowContextMenuStaysOpenWithTheEditingItems) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  LayersPanel panel;
  panel.refreshSnapshot(app);
  ClickRow(panel, app, "leaf");
  const std::optional<LayerTreeRow> leafRow = FindRow(panel, "leaf");
  ASSERT_TRUE(leafRow.has_value());

  const FocusedFrameDiagnostics withMenu = RenderFocusedFrame(panel, &app, {}, leafRow->stableId);
  EXPECT_TRUE(withMenu.popupOpen);
  EXPECT_TRUE(withMenu.hadKeyboardFocus) << "an open panel menu counts as panel focus";
  EXPECT_FALSE(panel.consumeQueuedMutation()) << "opening the menu edits nothing";
}

TEST(LayersPanelTest, ThumbnailsOfAnUndrawnConcurrentDocumentWithAnInlineSvgImage) {
  EditorApp app;
  ASSERT_THAT(app.loadFromString(
                  R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
  <image width="9" height="9" href="data:image/svg+xml;utf8,%3Csvg%20xmlns='http://www.w3.org/2000/svg'%20width='4'%20height='4'/%3E"/>
  <rect y="20" width="9" height="9"/>
</svg>)svg"),
              testing::IsTrue());
  app.document().document().setThreadingMode(svg::ThreadingMode::ConcurrentDom);
  svg::Renderer renderer;
  LayersPanel panel;
  std::size_t rendered = 0;
  for (int pass = 0; pass < 4; ++pass) {
    panel.refreshSnapshot(app, &renderer, LayersPanel::ThumbnailRefreshMode::RenderIncremental,
                          /*canvasPresentationCurrent=*/true);
    rendered += panel.thumbnailRefreshStats().renderedCount;
  }
  EXPECT_THAT(rendered, testing::Ge(1u));
}

}  // namespace
}  // namespace donner::editor
