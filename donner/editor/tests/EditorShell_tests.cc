#define IMGUI_DEFINE_MATH_OPERATORS
#include "donner/editor/tests/EditorShellTestFixture.h"

namespace donner::editor {

TEST(EditorShellFocusProjectionTest, SelectedOnlyReplicasDropOldHoleAndKeepOwnScale) {
  const std::array<std::optional<Box2d>, 2> stationary{std::nullopt, std::nullopt};
  const std::array<Box2d, 2> presentedSelection{Box2d::FromXYWH(40, 50, 20, 20),
                                                Box2d::FromXYWH(140, 50, 40, 10)};

  const auto holes = ComposeEditingFocusBounds(stationary, presentedSelection);

  ASSERT_THAT(holes, testing::SizeIs(2));
  EXPECT_EQ(holes[0], presentedSelection[0]);
  EXPECT_EQ(holes[1], presentedSelection[1]);
  EXPECT_FALSE(holes[0].contains(Vector2d(10, 10)));
  EXPECT_NE(holes[0].size(), holes[1].size());
}

TEST(EditorShellFocusProjectionTest, HandlesBelongOnlyToActiveOccurrence) {
  const std::array bounds{Box2d::FromXYWH(10, 20, 20, 20), Box2d::FromXYWH(110, 120, 120, 120)};

  EXPECT_THAT(FocusedUseHandleBounds({}, bounds), testing::Optional(bounds.front()));
  EXPECT_THAT(FocusedUseHandleBounds(bounds, {}),
              testing::Optional(Box2d::FromXYWH(10, 20, 220, 220)));
  EXPECT_THAT(FocusedUseHandleBounds({}, {}), testing::Eq(std::nullopt));
}

TEST(EditorShellTest, DocumentCropUsesEffectiveFramebufferScaleAndClipsVisibleEdges) {
  // INVARIANT: Forced 2x readback scale can coexist with either OS-reported viewport ratio.
  const std::array<std::pair<int, int>, 3> cases = {{{1, 1}, {2, 1}, {2, 2}}};
  for (const auto& [scale, reportedDpr] : cases) {
    svg::RendererBitmap framebuffer;
    framebuffer.dimensions = Vector2i(100 * scale, 80 * scale);
    framebuffer.rowBytes = static_cast<std::size_t>(framebuffer.dimensions.x) * 4u;
    framebuffer.pixels.resize(framebuffer.rowBytes * framebuffer.dimensions.y);
    for (int y = 0; y < framebuffer.dimensions.y; ++y) {
      for (int x = 0; x < framebuffer.dimensions.x; ++x) {
        const std::size_t offset = static_cast<std::size_t>(y) * framebuffer.rowBytes + x * 4u;
        framebuffer.pixels[offset] = static_cast<std::uint8_t>(x);
        framebuffer.pixels[offset + 1] = static_cast<std::uint8_t>(y);
        framebuffer.pixels[offset + 3] = 255;
      }
    }
    ViewportState viewport;
    viewport.zoom = 1.0;
    viewport.devicePixelRatio = static_cast<double>(reportedDpr);
    viewport.panScreenPoint = Vector2d(10.0, 20.0);
    const svg::RendererBitmap crop =
        CropDocumentRect(framebuffer, viewport, scale, Box2d::FromXYWH(4.0, 5.0, 3.0, 2.0));
    ASSERT_EQ(crop.dimensions, Vector2i(3 * scale, 2 * scale));
    ASSERT_FALSE(crop.empty());
    EXPECT_EQ(crop.pixels[0], 14 * scale);
    EXPECT_EQ(crop.pixels[1], 25 * scale);
    const std::size_t last = crop.pixels.size() - 4u;
    EXPECT_EQ(crop.pixels[last], 17 * scale - 1);
    EXPECT_EQ(crop.pixels[last + 1], 27 * scale - 1);

    const svg::RendererBitmap visibleBottom =
        CropDocumentRect(framebuffer, viewport, scale, Box2d::FromXYWH(4.0, 55.0, 3.0, 10.0));
    ASSERT_EQ(visibleBottom.dimensions, Vector2i(3 * scale, 5 * scale));
    EXPECT_EQ(visibleBottom.pixels[1], 75 * scale);
    EXPECT_EQ(visibleBottom.pixels[visibleBottom.pixels.size() - 3u], 80 * scale - 1);
    EXPECT_TRUE(CropDocumentRect(framebuffer, viewport, scale, Box2d::FromXYWH(4.0, 61.0, 3.0, 2.0))
                    .empty());
  }
}

TEST(EditorShellInternalTest, MapsPresentationResourcesToTelemetrySamples) {
  PresentationResourceStats resources{
      .activeTileBytes = 22,
      .overviewTileBytes = 33,
      .pendingRetiredBytes = 44,
      .agedRetiredBytes = 55,
      .totalTrackedBytes = 66,
      .peakTrackedBytes = 77,
      .wgpuLifetimeTextureCreates = 88,
      .wgpuLifetimeBufferCreates = 99,
  };

  const FrameMemorySample memory = internal::MemorySampleFromPresentationResources(resources);
  EXPECT_EQ(memory.activeTileBytes, 22u);
  EXPECT_EQ(memory.overviewTileBytes, 33u);
  EXPECT_EQ(memory.retiredBytes, 99u);
  EXPECT_EQ(memory.totalTrackedBytes, 66u);
  EXPECT_EQ(memory.peakTrackedBytes, 77u);
  EXPECT_EQ(memory.wgpuLifetimeTextureCreates, 88u);
  EXPECT_EQ(memory.wgpuLifetimeBufferCreates, 99u);

  const FrameMissResourceTelemetry telemetry =
      internal::FrameMissTelemetryFromPresentationResources(resources);
  EXPECT_EQ(telemetry.activeTileBytes, memory.activeTileBytes);
  EXPECT_EQ(telemetry.overviewTileBytes, memory.overviewTileBytes);
  EXPECT_EQ(telemetry.retiredBytes, memory.retiredBytes);
  EXPECT_EQ(telemetry.totalTrackedBytes, memory.totalTrackedBytes);
  EXPECT_EQ(telemetry.peakTrackedBytes, memory.peakTrackedBytes);
  EXPECT_EQ(telemetry.wgpuLifetimeTextureCreates, memory.wgpuLifetimeTextureCreates);
  EXPECT_EQ(telemetry.wgpuLifetimeBufferCreates, memory.wgpuLifetimeBufferCreates);
}

TEST(EditorShellPresentationTest, PresentationUsesFramebufferScaleInsteadOfRasterDpr) {
  ViewportState viewport;
  viewport.devicePixelRatio = 1.0;
  viewport.zoom = 1.0;
  viewport.panScreenPoint = Vector2d(320.0, 240.0);
  viewport.panDocPoint = Vector2d(100.0, 60.0);

  const Transform2d framebufferFromDocument =
      PresentedFramebufferFromDocumentTransform(viewport, Vector2d(2.0, 2.0));
  EXPECT_EQ(framebufferFromDocument.transformPosition(Vector2d(0.0, 0.0)), Vector2d(440.0, 360.0));
  EXPECT_EQ(framebufferFromDocument.transformPosition(Vector2d(200.0, 120.0)),
            Vector2d(840.0, 600.0));
}

TEST(EditorShellInternalTest, CursorForTransformHandleIntentMapsResizeAndRotateHandles) {
  EXPECT_EQ(internal::CursorForTransformHandleIntent(
                SelectionTransformHandleIntent{.kind = SelectionTransformHandleKind::None}),
            ImGuiMouseCursor_Arrow);
  EXPECT_EQ(internal::CursorForTransformHandleIntent(
                SelectionTransformHandleIntent{.kind = SelectionTransformHandleKind::Rotate}),
            ImGuiMouseCursor_ResizeAll);
  EXPECT_EQ(internal::CursorForTransformHandleIntent(SelectionTransformHandleIntent{
                .kind = SelectionTransformHandleKind::Resize,
                .corner = SelectionTransformCorner::TopLeft,
            }),
            ImGuiMouseCursor_ResizeNWSE);
  EXPECT_EQ(internal::CursorForTransformHandleIntent(SelectionTransformHandleIntent{
                .kind = SelectionTransformHandleKind::Resize,
                .corner = SelectionTransformCorner::BottomRight,
            }),
            ImGuiMouseCursor_ResizeNWSE);
  EXPECT_EQ(internal::CursorForTransformHandleIntent(SelectionTransformHandleIntent{
                .kind = SelectionTransformHandleKind::Resize,
                .corner = SelectionTransformCorner::TopRight,
            }),
            ImGuiMouseCursor_ResizeNESW);
  EXPECT_EQ(internal::CursorForTransformHandleIntent(SelectionTransformHandleIntent{
                .kind = SelectionTransformHandleKind::Resize,
                .corner = SelectionTransformCorner::BottomLeft,
            }),
            ImGuiMouseCursor_ResizeNESW);
}

// INVARIANT: DragAnchor has a dedicated cursor in the shell; use the plain nib here only as
// an inert fallback for the test helper.
TEST(EditorShellInternalTest, PenCursorHintForIntentMapsEachHoverIntentToItsNib) {
  EXPECT_EQ(internal::PenCursorHintForIntent(PenHoverIntent::PlaceAnchor), PenCursorHint::Base);
  EXPECT_EQ(internal::PenCursorHintForIntent(PenHoverIntent::ClosePath), PenCursorHint::Close);
  EXPECT_EQ(internal::PenCursorHintForIntent(PenHoverIntent::InsertAnchor), PenCursorHint::Add);
  EXPECT_EQ(internal::PenCursorHintForIntent(PenHoverIntent::DragAnchor), PenCursorHint::Base);
}

TEST(EditorShellInternalTest, TextToolHintShowsOnlyWhileIdle) {
  const std::string_view idleHint =
      internal::TextToolHintLabel(/*isEditing=*/false, /*isDraggingBox=*/false);
  EXPECT_NE(idleHint.find("Double-click"), std::string_view::npos) << idleHint;
  EXPECT_NE(idleHint.find("Drag"), std::string_view::npos) << idleHint;

  EXPECT_TRUE(internal::TextToolHintLabel(/*isEditing=*/true, /*isDraggingBox=*/false).empty());
  EXPECT_TRUE(internal::TextToolHintLabel(/*isEditing=*/false, /*isDraggingBox=*/true).empty());
  EXPECT_TRUE(internal::TextToolHintLabel(/*isEditing=*/true, /*isDraggingBox=*/true).empty());
}

TEST(EditorShellInternalTest, ActiveAttributePaintSlotHandlesNoneColorAndCustomValues) {
  const internal::ToolbarPaintSlotState none =
      internal::ToolbarPaintSlotStateForActiveAttribute("none");
  EXPECT_TRUE(none.isNone);
  EXPECT_FALSE(none.isCustom);

  const internal::ToolbarPaintSlotState color =
      internal::ToolbarPaintSlotStateForActiveAttribute("#123456");
  EXPECT_FALSE(color.isNone);
  EXPECT_FALSE(color.isCustom);
  EXPECT_EQ(color.color, css::RGBA::RGB(0x12, 0x34, 0x56));

  const internal::ToolbarPaintSlotState custom =
      internal::ToolbarPaintSlotStateForActiveAttribute("url(#paint)");
  EXPECT_FALSE(custom.isNone);
  EXPECT_TRUE(custom.isCustom);
  EXPECT_EQ(custom.color, internal::PaintServerFallbackColor());
  EXPECT_EQ(custom.customLabel, "url(#paint)");
}

TEST(EditorShellInternalTest, PaintServerSlotHandlesVariantPaintSources) {
  const css::RGBA currentColor = css::RGBA::RGB(0x10, 0x20, 0x30);

  const internal::ToolbarPaintSlotState none = internal::ToolbarPaintSlotStateForPaintServer(
      svg::PaintServer(svg::PaintServer::None{}), currentColor, nullptr, std::nullopt);
  EXPECT_TRUE(none.isNone);

  const internal::ToolbarPaintSlotState solid = internal::ToolbarPaintSlotStateForPaintServer(
      svg::PaintServer(svg::PaintServer::Solid(css::Color(css::Color::CurrentColor{}))),
      currentColor, nullptr, std::nullopt);
  EXPECT_FALSE(solid.isNone);
  EXPECT_FALSE(solid.isCustom);
  EXPECT_EQ(solid.color, currentColor);

  const internal::ToolbarPaintSlotState referenced = internal::ToolbarPaintSlotStateForPaintServer(
      svg::PaintServer(svg::PaintServer::ElementReference(
          svg::Reference("other.svg#paint"), css::Color(css::RGBA::RGB(0x80, 0x40, 0x20)))),
      currentColor, nullptr, std::nullopt);
  EXPECT_FALSE(referenced.isNone);
  EXPECT_TRUE(referenced.isCustom);
  ASSERT_TRUE(referenced.reference.has_value());
  EXPECT_EQ(referenced.reference->href, "other.svg#paint");
  EXPECT_TRUE(referenced.reference->external);
  EXPECT_EQ(referenced.color, css::RGBA::RGB(0x80, 0x40, 0x20));

  const internal::ToolbarPaintSlotState contextFill = internal::ToolbarPaintSlotStateForPaintServer(
      svg::PaintServer(svg::PaintServer::ContextFill{}), currentColor, nullptr, std::nullopt);
  EXPECT_FALSE(contextFill.isNone);
  EXPECT_TRUE(contextFill.isCustom);
  EXPECT_EQ(contextFill.customLabel, "context-fill");

  const internal::ToolbarPaintSlotState contextStroke =
      internal::ToolbarPaintSlotStateForPaintServer(
          svg::PaintServer(svg::PaintServer::ContextStroke{}), currentColor, nullptr, std::nullopt);
  EXPECT_FALSE(contextStroke.isNone);
  EXPECT_TRUE(contextStroke.isCustom);
  EXPECT_EQ(contextStroke.customLabel, "context-stroke");
}

TEST(EditorShellInternalTest, PaintChipLabelUsesReferenceCustomAndFallbackText) {
  internal::ToolbarPaintSlotState referenced;
  referenced.reference = internal::ToolbarPaintReferenceState{.href = "#very_long_gradient_name"};
  EXPECT_EQ(internal::PaintChipLabel("Fill", referenced), "Fill #very_lon...");

  internal::ToolbarPaintSlotState custom;
  custom.customLabel = "context-fill";
  EXPECT_EQ(internal::PaintChipLabel("Stroke", custom), "Stroke context-fill");

  internal::ToolbarPaintSlotState fallback;
  EXPECT_EQ(internal::PaintChipLabel("Fill", fallback), "Fill custom");
}

TEST(EditorShellInternalTest, SelectionChipLabelsClampAndNormalizeValues) {
  EXPECT_EQ(internal::SelectionSizeChipLabel(Box2d::FromXYWH(10.0, 20.0, -13.6, 7.4)), "14 x 7");
  EXPECT_EQ(internal::SelectionPositionChipLabel(Box2d::FromXYWH(-2.4, 3.6, 10.0, 20.0)),
            "(-2, 4)");
  EXPECT_EQ(internal::SelectionAngleChipLabel(Transform2d::Rotate(0.0)), "0 deg");
  EXPECT_EQ(internal::SelectionAngleChipLabel(Transform2d::Rotate(3.5)), "-159 deg");
}

TEST(EditorShellInternalTest, GeometryHelpersClampPaneWidthAndTransformBounds) {
  EXPECT_TRUE(
      internal::ContainsScreenPoint(Box2d::FromXYWH(10.0, 20.0, 30.0, 40.0), ImVec2(40.0f, 60.0f)));
  EXPECT_FALSE(
      internal::ContainsScreenPoint(Box2d::FromXYWH(10.0, 20.0, 30.0, 40.0), ImVec2(40.1f, 60.0f)));

  EXPECT_FLOAT_EQ(internal::ClampSourcePaneWidthForWindow(500.0f, 1100.0f), 500.0f);
  EXPECT_FLOAT_EQ(internal::ClampSourcePaneWidthForWindow(50.0f, 1100.0f), 240.0f);
  EXPECT_FLOAT_EQ(internal::ClampSourcePaneWidthForWindow(1200.0f, 1100.0f), 660.0f);

  const Box2d transformed = internal::TransformDocumentBox(
      Box2d::FromXYWH(0.0, 0.0, 10.0, 20.0), Transform2d::Translate(Vector2d(5.0, -3.0)));
  EXPECT_EQ(transformed.topLeft, Vector2d(5.0, -3.0));
  EXPECT_EQ(transformed.bottomRight, Vector2d(15.0, 17.0));
}

TEST(EditorShellInternalTest, TextFormatBarCapturesCanvasInputWithinItsLayoutRect) {
  const Box2d toolPaletteRect = Box2d::FromXYWH(210.0, 40.0, 180.0, 44.0);
  const std::optional<Box2d> formatBarRect = internal::TextFormatBarScreenRect(
      ImVec2(10.0f, 20.0f), ImVec2(580.0f, 360.0f), toolPaletteRect,
      /*visible=*/true, /*barHeight=*/48.0f);
  ASSERT_TRUE(formatBarRect.has_value());
  EXPECT_DOUBLE_EQ(formatBarRect->topLeft.y, 92.0);
  EXPECT_DOUBLE_EQ(formatBarRect->width(), TextFormatBarPresenter::PreferredWidth());

  const Box2d referenceChipRect = Box2d::FromXYWH(20.0, 300.0, 80.0, 24.0);
  const Box2d editingScopeBreadcrumbRect = Box2d::FromXYWH(20.0, 40.0, 96.0, 32.0);
  const Box2d zoomControlRect = Box2d::FromXYWH(520.0, 320.0, 48.0, 28.0);
  const ImVec2 formatControlPoint(static_cast<float>(formatBarRect->topLeft.x + 20.0),
                                  static_cast<float>(formatBarRect->topLeft.y + 20.0));
  EXPECT_TRUE(internal::CanvasChromeCapturesInput(formatControlPoint, referenceChipRect,
                                                  toolPaletteRect, formatBarRect,
                                                  editingScopeBreadcrumbRect, zoomControlRect));
  EXPECT_TRUE(internal::CanvasChromeCapturesInput(ImVec2(40.0f, 50.0f), referenceChipRect,
                                                  toolPaletteRect, formatBarRect,
                                                  editingScopeBreadcrumbRect, zoomControlRect));
  EXPECT_FALSE(internal::CanvasChromeCapturesInput(ImVec2(150.0f, 220.0f), referenceChipRect,
                                                   toolPaletteRect, formatBarRect,
                                                   editingScopeBreadcrumbRect, zoomControlRect));

  EXPECT_FALSE(internal::TextFormatBarScreenRect(ImVec2(10.0f, 20.0f), ImVec2(580.0f, 360.0f),
                                                 toolPaletteRect,
                                                 /*visible=*/false, /*barHeight=*/48.0f)
                   .has_value());
}

TEST(EditorShellInternalTest, DisabledSourceFocusClearsBeforePendingEditsReachThePane) {
  for (const bool flushBeforeDisable : {false, true}) {
    SCOPED_TRACE(flushBeforeDisable ? "writeback awaiting source pane" : "queued insertion");
    EditorApp app;
    ASSERT_THAT(app.loadFromString(kInitialSvg), testing::Eq(true));
    auto target = app.document().document().querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    app.setSelection(*target);
    TextEditor source;
    source.setText(kInitialSvg);
    source.resetTextChanged();
    source.setFocusPartition(ComputeFocusPartition(app.document().document(), *target));
    ASSERT_THAT(source.hasFocusPartition(), testing::Eq(true));

    svg::SVGDocument& document = app.document().document();
    svg::SVGRectElement inserted = svg::SVGRectElement::Create(document);
    inserted.setAttribute("id", "inserted");
    app.applyMutation(EditorCommand::InsertElementCommand(document.svgElement(), inserted));
    if (flushBeforeDisable) {
      ASSERT_THAT(app.flushFrame(), testing::Eq(true));
      ASSERT_THAT(app.document().hasUnmirroredSourceDeltas(), testing::Eq(true));
    } else {
      ASSERT_THAT(app.document().hasPendingMutations(), testing::Eq(true));
    }
    const std::string beforeText = source.getText();
    const auto beforeVersion = app.document().currentFrameVersion();
    const bool beforePending = app.document().hasPendingMutations();
    const bool beforeUnmirrored = app.document().hasUnmirroredSourceDeltas();

    EXPECT_THAT(internal::DeferSourceFocusWhileAwaitingEdits(source, /*focusEnabled=*/false),
                testing::Eq(false));
    EXPECT_THAT(source.hasFocusPartition(), testing::Eq(false));
    EXPECT_THAT(source.getText(), testing::Eq(beforeText));
    EXPECT_THAT(source.isTextChanged(), testing::Eq(false));
    EXPECT_THAT(app.document().currentFrameVersion(), testing::Eq(beforeVersion));
    EXPECT_THAT(app.document().hasPendingMutations(), testing::Eq(beforePending));
    EXPECT_THAT(app.document().hasUnmirroredSourceDeltas(), testing::Eq(beforeUnmirrored));
  }
}

TEST(EditorShellInternalTest, EnabledSourceFocusRetainsPartitionWhileAwaitingEdits) {
  TextEditor source;
  source.setText("root\nhidden\ntarget");
  source.resetTextChanged();
  source.setFocusPartition(FocusPartition{
      .fullColor = {{.startLine = 2, .endLine = 3}},
      .hidden = {{.startLine = 1, .endLine = 2}},
  });
  ASSERT_THAT(source.hasFocusPartition(), testing::Eq(true));

  EXPECT_THAT(internal::DeferSourceFocusWhileAwaitingEdits(source, /*focusEnabled=*/true),
              testing::Eq(true));
  EXPECT_THAT(source.hasFocusPartition(), testing::Eq(true));
  EXPECT_THAT(source.isPositionInsideFocusRange(Coordinates(2, 0)), testing::Eq(true));
  EXPECT_THAT(source.isPositionInsideFocusRange(Coordinates(1, 0)), testing::Eq(false));
  EXPECT_THAT(source.getText(), testing::Eq("root\nhidden\ntarget"));
  EXPECT_THAT(source.isTextChanged(), testing::Eq(false));
}

TEST(EditorShellInternalTest, StructuralDocumentActionsWaitForExclusiveDomOwnership) {
  EXPECT_FALSE(internal::GroupOperationCanDispatch(
      /*rendererBusy=*/true, GroupOperationAvailability{.canApply = true}));
  EXPECT_FALSE(internal::GroupOperationCanDispatch(
      /*rendererBusy=*/false, GroupOperationAvailability{.reason = "Select more elements"}));
  EXPECT_TRUE(internal::GroupOperationCanDispatch(
      /*rendererBusy=*/false, GroupOperationAvailability{.canApply = true}));

  EXPECT_FALSE(internal::PendingDocumentReplacementCanProcess(
      /*hasPendingRequest=*/false, /*documentWriteAvailable=*/true,
      /*hasPendingMutations=*/false));
  EXPECT_FALSE(internal::PendingDocumentReplacementCanProcess(
      /*hasPendingRequest=*/true, /*documentWriteAvailable=*/false,
      /*hasPendingMutations=*/false));
  EXPECT_FALSE(internal::PendingDocumentReplacementCanProcess(
      /*hasPendingRequest=*/true, /*documentWriteAvailable=*/true,
      /*hasPendingMutations=*/true));
  EXPECT_TRUE(internal::PendingDocumentReplacementCanProcess(
      /*hasPendingRequest=*/true, /*documentWriteAvailable=*/true,
      /*hasPendingMutations=*/false));
}

TEST(EditorShellInternalTest, CompactChromeCapturesSheetAndUsesTouchHint) {
  const Box2d panelRect = Box2d::FromXYWH(480.0, 52.0, 360.0, 338.0);
  EXPECT_TRUE(internal::CanvasChromeCapturesInput(
      ImVec2(500.0f, 100.0f), std::nullopt, Box2d::FromXYWH(20.0, 70.0, 156.0, 60.0), std::nullopt,
      std::nullopt, Box2d::FromXYWH(20.0, 320.0, 44.0, 44.0), panelRect));
  EXPECT_NE(internal::TextToolHintLabel(/*isEditing=*/false, /*isDraggingBox=*/false,
                                        /*touchPreferred=*/true)
                .find("Double-tap"),
            std::string_view::npos);
}

TEST(EditorShellInternalTest, HiddenCanvasScrollbarsDoNotCaptureCanvasInput) {
  ViewportState viewport;
  viewport.paneOrigin = Vector2d(0.0, 0.0);
  viewport.paneSize = Vector2d(100.0, 100.0);
  viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, 400.0, 400.0);
  viewport.zoom = 1.0;
  viewport.panDocPoint = Vector2d(50.0, 50.0);
  viewport.panScreenPoint = Vector2d(50.0, 50.0);

  const Vector2d bottomRailPoint(50.0, 95.0);
  EXPECT_TRUE(internal::CanvasScrollbarsCaptureInput(true, viewport, bottomRailPoint));
  EXPECT_FALSE(internal::CanvasScrollbarsCaptureInput(false, viewport, bottomRailPoint));
}

TEST(EditorShellInternalTest, XrayPointerMovementUsesTwoScreenPixelThreshold) {
  const Vector2d start(100.0, 80.0);
  constexpr double kPixelsPerDocUnit = 0.68;
  EXPECT_FALSE(internal::XrayPointerMoved(start, start + Vector2d(1.0 / kPixelsPerDocUnit, 0.0),
                                          kPixelsPerDocUnit));
  EXPECT_FALSE(internal::XrayPointerMoved(start, start + Vector2d(0.5, 0.0), kPixelsPerDocUnit));
  EXPECT_TRUE(internal::XrayPointerMoved(start, start + Vector2d(4.0, 0.0), kPixelsPerDocUnit));
}

TEST(EditorShellInternalTest, ActivePaintStateUsesFillAndStrokeAttributes) {
  ActivePaintStyle style;
  style.fill = "#ff0000";
  style.stroke = "url(#paint)";

  const internal::ToolbarPaintState state = internal::ToolbarPaintStateForActivePaint(style);

  EXPECT_FALSE(state.fill.isNone);
  EXPECT_FALSE(state.fill.isCustom);
  EXPECT_EQ(state.fill.color, css::RGBA::RGB(0xff, 0x00, 0x00));
  EXPECT_FALSE(state.stroke.isNone);
  EXPECT_TRUE(state.stroke.isCustom);
  EXPECT_EQ(state.stroke.customLabel, "url(#paint)");
}

TEST(EditorShellInternalTest, ActivePaintStyleDefaultsToWhiteFillBlackStroke) {
  const ActivePaintStyle style;
  EXPECT_EQ(style.fill, "white");
  EXPECT_EQ(style.stroke, "black");
}

TEST(EditorShellInternalTest, SwapActivePaintSwapsFillAndStroke) {
  ActivePaintStyle style;
  style.fill = "#112233";
  style.stroke = "#445566";
  internal::SwapActivePaint(style);
  EXPECT_EQ(style.fill, "#445566");
  EXPECT_EQ(style.stroke, "#112233");

  ActivePaintStyle fresh;
  internal::SwapActivePaint(fresh);
  EXPECT_EQ(fresh.fill, "black");
  EXPECT_EQ(fresh.stroke, "white");
}

TEST(EditorShellInternalTest, SvgPaintStringForSlotCoversNoneSolidAndReference) {
  internal::ToolbarPaintSlotState none;
  none.isNone = true;
  EXPECT_EQ(internal::SvgPaintStringForSlot(none), "none");

  internal::ToolbarPaintSlotState solid;
  solid.isNone = false;
  solid.color = css::RGBA::RGB(0x11, 0x22, 0x33);
  EXPECT_EQ(internal::SvgPaintStringForSlot(solid), css::RGBA::RGB(0x11, 0x22, 0x33).toHexString());

  solid.authoredColor = "oklch(0.7 0.4 150)";
  EXPECT_EQ(internal::SvgPaintStringForSlot(solid), "oklch(0.7 0.4 150)");

  internal::ToolbarPaintSlotState reference;
  reference.isNone = false;
  reference.isCustom = true;
  internal::ToolbarPaintReferenceState ref;
  ref.href = "#grad";
  reference.reference = ref;
  EXPECT_EQ(internal::SvgPaintStringForSlot(reference), "url(#grad)");

  internal::ToolbarPaintSlotState withFallback = reference;
  withFallback.reference->fallback = css::Color(css::RGBA::RGB(0, 251, 41));
  EXPECT_EQ(internal::SvgPaintStringForSlot(withFallback), "url(#grad) #00fb29");
  withFallback.authoredColor = "color(display-p3 0 1 0)";
  EXPECT_EQ(internal::SvgPaintStringForSlot(withFallback), "url(#grad) color(display-p3 0 1 0)");

  reference.reference->href = "#a (%2520b";
  EXPECT_THAT(internal::SvgPaintStringForSlot(reference), testing::Eq(R"(url(#a\20 \28 %2520b))"));

  internal::ToolbarPaintSlotState context;
  context.isNone = false;
  context.isCustom = true;
  context.customLabel = "context-fill";
  EXPECT_EQ(internal::SvgPaintStringForSlot(context), "context-fill");
}

TEST(EditorShellInternalTest, ReferencedPaintSerializerRetainsUnresolvedFallbackColors) {
  const css::RGBA currentColor = css::RGBA::RGB(0x33, 0x66, 0x99);
  for (const auto& [color, expected] : std::vector<std::pair<css::Color, std::string>>{
           {css::Color(css::RGBA::RGB(255, 0, 0)), "url(#missing) #ff0000"},
           {css::Color(css::RGBA(0x33, 0x66, 0x99, 0x80)), "url(#missing) #33669980"},
           {css::Color(css::Color::CurrentColor()), "url(#missing) currentColor"}}) {
    SCOPED_TRACE(expected);
    const svg::PaintServer paint(svg::PaintServer::ElementReference("#missing", color));
    const auto state =
        internal::ToolbarPaintSlotStateForPaintServer(paint, currentColor, nullptr, std::nullopt);
    EXPECT_EQ(internal::SvgPaintStringForSlot(state), expected);
  }
}

TEST(EditorShellInternalTest, FillStrokeWidgetLayoutAndHitTestClassifyRegions) {
  const ImVec2 widgetMin(100.0f, 200.0f);
  const ImVec2 widgetMax(widgetMin.x + 120.0f, widgetMin.y + 44.0f);
  const internal::FillStrokeWidgetLayout layout =
      internal::ComputeFillStrokeWidgetLayout(widgetMin, widgetMax);

  const auto center = [](const ImVec2& a, const ImVec2& b) {
    return ImVec2((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f);
  };
  const auto hit = [&](const ImVec2& p, bool fillCustom, bool strokeCustom, bool fillActive) {
    return internal::HitTestFillStrokeWidget(layout, p, fillCustom, strokeCustom, fillActive);
  };

  EXPECT_EQ(hit(center(layout.swapMin, layout.swapMax), false, false, true),
            internal::FillStrokeWidgetRegion::Swap);
  EXPECT_EQ(hit(center(layout.noneMin, layout.noneMax), false, false, true),
            internal::FillStrokeWidgetRegion::SetNone);

  const ImVec2 overlap(layout.fillMax.x - 3.0f, layout.fillMax.y - 3.0f);
  EXPECT_EQ(hit(overlap, false, false, true), internal::FillStrokeWidgetRegion::FillSwatch);
  EXPECT_EQ(hit(overlap, false, false, false), internal::FillStrokeWidgetRegion::StrokeSwatch);
  const ImVec2 fillOnly(layout.fillMin.x + 4.0f, layout.fillMin.y + 4.0f);
  const ImVec2 strokeOnly(layout.strokeMax.x - 4.0f, layout.strokeMax.y - 4.0f);
  EXPECT_EQ(hit(fillOnly, false, false, false), internal::FillStrokeWidgetRegion::FillSwatch);
  EXPECT_EQ(hit(strokeOnly, false, false, true), internal::FillStrokeWidgetRegion::StrokeSwatch);

  const ImVec2 fillChip = center(layout.fillChipMin, layout.fillChipMax);
  EXPECT_EQ(hit(fillChip, false, false, true), internal::FillStrokeWidgetRegion::None);
  EXPECT_EQ(hit(fillChip, true, false, true), internal::FillStrokeWidgetRegion::FillChip);
  const ImVec2 strokeChip = center(layout.strokeChipMin, layout.strokeChipMax);
  EXPECT_EQ(hit(strokeChip, false, true, true), internal::FillStrokeWidgetRegion::StrokeChip);
}

TEST(EditorShellInternalTest, FillStrokeWidgetInteractionStateIgnoresBusyHandoffsDuringDrag) {
  const internal::FillStrokeWidgetInteractionState idleDrag =
      internal::ResolveFillStrokeWidgetInteractionState(
          /*hasDocument=*/true, /*rendererBusy=*/false, /*canvasInteractionActive=*/true,
          /*paintSnapshotMatchesSelection=*/true);
  const internal::FillStrokeWidgetInteractionState busyDrag =
      internal::ResolveFillStrokeWidgetInteractionState(
          /*hasDocument=*/true, /*rendererBusy=*/true, /*canvasInteractionActive=*/true,
          /*paintSnapshotMatchesSelection=*/true);
  EXPECT_EQ(idleDrag.canEdit, busyDrag.canEdit);
  EXPECT_EQ(idleDrag.refreshPaintSnapshot, busyDrag.refreshPaintSnapshot);
  EXPECT_FALSE(idleDrag.canEdit);
  EXPECT_FALSE(idleDrag.refreshPaintSnapshot);

  const internal::FillStrokeWidgetInteractionState firstDragFrame =
      internal::ResolveFillStrokeWidgetInteractionState(
          /*hasDocument=*/true, /*rendererBusy=*/false, /*canvasInteractionActive=*/true,
          /*paintSnapshotMatchesSelection=*/false);
  EXPECT_FALSE(firstDragFrame.canEdit);
  EXPECT_TRUE(firstDragFrame.refreshPaintSnapshot);

  const internal::FillStrokeWidgetInteractionState settled =
      internal::ResolveFillStrokeWidgetInteractionState(
          /*hasDocument=*/true, /*rendererBusy=*/false, /*canvasInteractionActive=*/false,
          /*paintSnapshotMatchesSelection=*/true);
  EXPECT_TRUE(settled.canEdit);
  EXPECT_TRUE(settled.refreshPaintSnapshot);
}

TEST(EditorShellInternalTest, SourceHelpersPreferInitialSourceAndCanonicalizeTrailingNewline) {
  const std::filesystem::path path = TempPathForTest("initial.svg");
  WriteTextFile(path, "<svg id=\"from-file\"/>\n");

  EditorShellOptions sourceOptions;
  sourceOptions.svgPath = path.string();
  sourceOptions.initialSource = "<svg id=\"from-memory\"/>";
  EXPECT_EQ(internal::InitialDocumentSyncSource(sourceOptions), "<svg id=\"from-memory\"/>");

  EditorShellOptions fileOptions;
  fileOptions.svgPath = path.string();
  EXPECT_EQ(internal::InitialDocumentSyncSource(fileOptions), "<svg id=\"from-file\"/>\n");

  EditorShellOptions missingOptions;
  missingOptions.svgPath = path.string() + ".missing";
  EXPECT_TRUE(internal::InitialDocumentSyncSource(missingOptions).empty());

  EXPECT_EQ(internal::CanonicalizeForTextEditor("abc\n"), "abc");
  EXPECT_EQ(internal::CanonicalizeForTextEditor("abc"), "abc");
  EXPECT_TRUE(internal::CanonicalizeForTextEditor("").empty());
}

TEST(EditorShellInternalTest, ReferenceHighlightChipLabelCombinesDirections) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kReferencedSvg));
  auto target = app.document().document().querySelector("#target");
  auto paint = app.document().document().querySelector("#paint");
  auto referrer = app.document().document().querySelector("#referrer");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(paint.has_value());
  ASSERT_TRUE(referrer.has_value());

  ReferenceHighlightSummary summary;
  EXPECT_TRUE(internal::ReferenceHighlightChipLabel(summary).empty());

  summary.referencedElements = {*target, *paint};
  EXPECT_EQ(internal::ReferenceHighlightChipLabel(summary), "-> 2");

  summary.referencingElements = {*target, *paint, *referrer};
  EXPECT_EQ(internal::ReferenceHighlightChipLabel(summary), "-> 2  <- 3");

  summary.referencedElements.clear();
  EXPECT_EQ(internal::ReferenceHighlightChipLabel(summary), "<- 3");
}

TEST(EditorShellInternalTest, ElementCollectionHelpersKeepUniqueElementsAndLabels) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kReferencedSvg));

  auto target = app.document().document().querySelector("#target");
  auto paint = app.document().document().querySelector("#paint");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(paint.has_value());

  std::vector<svg::SVGElement> elements;
  internal::AddUniqueElements(&elements, std::vector<svg::SVGElement>{*target, *paint, *target});

  ASSERT_EQ(elements.size(), 2u);
  EXPECT_TRUE(internal::ContainsElement(elements, *target));
  EXPECT_TRUE(internal::ContainsElement(elements, *paint));
  EXPECT_EQ(internal::ElementContextMenuLabel(*target), "<rect> #target");
  EXPECT_EQ(internal::ElementContextMenuLabel(*paint), "<linearGradient> #paint");
}

TEST(EditorShellInternalTest, ResolveDocumentViewBoxUsesViewBoxIntrinsicSizeAndDefault) {
  EditorApp viewBoxApp;
  ASSERT_TRUE(viewBoxApp.loadFromString(kInitialSvg));
  EXPECT_EQ(internal::ResolveDocumentViewBox(viewBoxApp.document().document()),
            Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));

  EditorApp intrinsicApp;
  ASSERT_TRUE(intrinsicApp.loadFromString(kIntrinsicSizeSvg));
  EXPECT_EQ(internal::ResolveDocumentViewBox(intrinsicApp.document().document()),
            Box2d::FromXYWH(0.0, 0.0, 160.0, 90.0));

  EditorApp defaultApp;
  ASSERT_TRUE(defaultApp.loadFromString("<svg xmlns=\"http://www.w3.org/2000/svg\"/>"));
  EXPECT_EQ(internal::ResolveDocumentViewBox(defaultApp.document().document()),
            Box2d::FromXYWH(0.0, 0.0, 512.0, 512.0));
}

/// A root viewBox with a zero size draws nothing, but the stage keeps an artboard to edit on.
TEST(EditorShellInternalTest, ResolveDocumentViewBoxIgnoresZeroSizeViewBox) {
  EditorApp sizedApp;
  ASSERT_TRUE(sizedApp.loadFromString(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="40" height="30" viewBox="5 5 0 10"/>)svg"));
  EXPECT_THAT(internal::ResolveDocumentViewBox(sizedApp.document().document()),
              testing::Eq(Box2d::FromXYWH(0.0, 0.0, 40.0, 30.0)));

  EditorApp defaultApp;
  ASSERT_TRUE(defaultApp.loadFromString(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="5 5 10 0"/>)svg"));
  EXPECT_THAT(internal::ResolveDocumentViewBox(defaultApp.document().document()),
              testing::Eq(Box2d::FromXYWH(0.0, 0.0, 512.0, 512.0)));
}

/// The stage shows the part of the document that the frame shows, so it follows an animated viewBox
/// and returns to the authored one after the animation.
TEST(EditorShellInternalTest, ResolveDocumentViewBoxFollowsTheAnimatedViewBox) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="40" height="40" viewBox="0 0 10 10">
        <set attributeName="viewBox" to="20 20 80 80" dur="2s"/>
        <rect width="100" height="100"/></svg>)svg"));
  svg::SVGDocument& document = app.document().document();
  svg::Renderer renderer;

  document.setTime(1.0);
  renderer.draw(document);
  EXPECT_EQ(internal::ResolveDocumentViewBox(document), Box2d::FromXYWH(20.0, 20.0, 80.0, 80.0));

  document.setTime(3.0);
  renderer.draw(document);
  EXPECT_EQ(internal::ResolveDocumentViewBox(document), Box2d::FromXYWH(0.0, 0.0, 10.0, 10.0));
}

/// Without a viewBox the stage has the root size of the frame, during and after an animation, and
/// whether an attribute or a stylesheet sets that size. The raster canvas never changes it.
TEST(EditorShellInternalTest, ResolveDocumentViewBoxFollowsTheAnimatedRootSize) {
  struct Case {
    std::string_view label;
    std::string_view source;
  };
  for (const Case& testCase :
       {Case{"attribute",
             R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="40" height="40">
               <set attributeName="width" to="80" dur="2s"/><rect width="9" height="9"/></svg>)svg"},
        Case{"stylesheet",
             R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="10" height="10">
               <style>svg { width: 40px; height: 40px }</style>
               <set attributeName="width" to="80" dur="2s"/><rect width="9" height="9"/></svg>)svg"},
        Case{"style attribute",
             R"svg(<svg xmlns="http://www.w3.org/2000/svg" style="width: 40px; height: 40px">
               <set attributeName="width" to="80" dur="2s"/>
               <rect width="9" height="9"/></svg>)svg"}}) {
    SCOPED_TRACE(testCase.label);
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(testCase.source));
    svg::SVGDocument& document = app.document().document();
    svg::Renderer renderer;
    const auto verifyStageMatchesFrameAt = [&](double time, const Vector2i& size) {
      SCOPED_TRACE(time);
      document.setTime(time);
      renderer.draw(document);
      EXPECT_THAT(renderer.takeSnapshot().dimensions, testing::Eq(size));
      const auto isFrameSize = BoxEq(
          Vector2Eq(0.0, 0.0), Vector2Eq(static_cast<double>(size.x), static_cast<double>(size.y)));
      EXPECT_THAT(internal::ResolveDocumentViewBox(document), isFrameSize);

      for (const int zoom : {2, 7}) {
        document.setCanvasSize(size.x * zoom, size.y * zoom);
        EXPECT_THAT(internal::ResolveDocumentViewBox(document), isFrameSize);
        renderer.draw(document);
        EXPECT_THAT(internal::ResolveDocumentViewBox(document), isFrameSize);
      }
      document.useAutomaticCanvasSize();
    };
    verifyStageMatchesFrameAt(1.0, Vector2i(80, 40));
    verifyStageMatchesFrameAt(3.0, Vector2i(40, 40));
  }
}

/// The stage is sized when a document opens, before anything renders it.
TEST(EditorShellInternalTest, ResolveDocumentViewBoxUsesAStylesheetSizeBeforeTheFirstRender) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="10" height="10">
        <style>svg { width: 80px; height: 40px }</style></svg>)svg"));
  EXPECT_THAT(internal::ResolveDocumentViewBox(app.document().document()),
              BoxEq(Vector2Eq(0.0, 0.0), Vector2Eq(80.0, 40.0)));
}

TEST(EditorShellInternalTest, ResolveDocumentViewBoxIgnoresCommittedRasterCanvasSize) {
  // INVARIANT: Hold the authored dimensions fixed while changing the raster canvas. Reading
  // back the committed raster dimensions would feed zoom and DPR into the next viewport size.
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kIntrinsicSizeSvg));
  // INVARIANT: Emulate a raster commit at twice the authored dimensions.
  app.document().document().setCanvasSize(320, 180);
  EXPECT_EQ(internal::ResolveDocumentViewBox(app.document().document()),
            Box2d::FromXYWH(0.0, 0.0, 160.0, 90.0));

  app.document().document().setCanvasSize(8192, 4608);
  EXPECT_EQ(internal::ResolveDocumentViewBox(app.document().document()),
            Box2d::FromXYWH(0.0, 0.0, 160.0, 90.0));
}

TEST(EditorShellInternalTest, BusyFrameReusesCachedViewBoxWithoutWaitingForDocumentAccess) {
  svg::SVGDocument document;
  document.setThreadingMode(svg::ThreadingMode::ConcurrentDom);

  std::atomic<bool> writerReady = false;
  std::atomic<bool> releaseWriter = false;
  std::thread writer([document, &writerReady, &releaseWriter]() mutable {
    svg::DocumentWriteAccess access = document.writeAccess();
    writerReady.store(true, std::memory_order_release);
    while (!releaseWriter.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
  });
  while (!writerReady.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }

  std::future<std::optional<Box2d>> frameViewBox = std::async(std::launch::async, [&] {
    return internal::ResolveDocumentViewBoxForFrame(document, /*rendererBusy=*/true);
  });
  const std::future_status status = frameViewBox.wait_for(std::chrono::milliseconds(100));
  releaseWriter.store(true, std::memory_order_release);
  writer.join();

  ASSERT_EQ(status, std::future_status::ready)
      << "A UI frame must never block on the worker's document write guard.";
  EXPECT_FALSE(frameViewBox.get().has_value())
      << "nullopt tells updatePaneLayout to retain its immutable cached viewBox epoch.";
}

TEST(EditorShellInternalTest, PaintReferenceStateIncludesSameDocumentSourceRange) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kPaintToolbarSvg));
  svg::SVGDocument& document = app.document().document();

  const internal::ToolbarPaintReferenceState local = internal::ToolbarPaintReferenceStateFor(
      &document, document.source(), svg::Reference("#paint"));
  EXPECT_EQ(local.href, "#paint");
  EXPECT_FALSE(local.external);
  ASSERT_TRUE(local.sourceRange.has_value());
  EXPECT_NE(std::string_view(document.source())
                .substr(local.sourceRange->start, local.sourceRange->end - local.sourceRange->start)
                .find("<linearGradient id=\"paint\""),
            std::string_view::npos);

  const internal::ToolbarPaintReferenceState withoutSource =
      internal::ToolbarPaintReferenceStateFor(&document, std::nullopt, svg::Reference("#paint"));
  EXPECT_FALSE(withoutSource.sourceRange.has_value());

  const internal::ToolbarPaintReferenceState external = internal::ToolbarPaintReferenceStateFor(
      &document, document.source(), svg::Reference("other.svg#paint"));
  EXPECT_TRUE(external.external);
  EXPECT_FALSE(external.sourceRange.has_value());
}

TEST(EditorShellTest, AnimationPreviewWaitsForPresentationAndRestartsWithoutEdits) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  EditorApp& app = EditorShellTestAccess::App(shell);
  const std::string source(app.document().document().source());
  const bool dirty = app.isDirty();
  const bool canUndo = app.canUndo();

  EditorShellTestAccess::SetAnimationPreview(shell, true);
  EXPECT_TRUE(EditorShellTestAccess::IsAnimationPreview(shell));
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.0);
  const std::uint64_t initialVersion = app.document().currentFrameVersion();
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.008);
  EXPECT_EQ(app.document().currentFrameVersion(), initialVersion);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.017);
  EXPECT_DOUBLE_EQ(app.document().document().currentTime(), 0.0);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.5);
  EXPECT_DOUBLE_EQ(app.document().document().currentTime(), 0.0);

  EditorShellTestAccess::SetAnimationPreview(shell, false);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 11.0);
  EXPECT_DOUBLE_EQ(app.document().document().currentTime(), 0.0);
  const std::uint64_t stoppedVersion = app.document().currentFrameVersion();
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 20.0);
  EXPECT_EQ(app.document().currentFrameVersion(), stoppedVersion);
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 20.0);
  EXPECT_DOUBLE_EQ(app.document().document().currentTime(), 0.0);
  EXPECT_EQ(app.document().document().source(), source);
  EXPECT_EQ(app.isDirty(), dirty);
  EXPECT_EQ(app.canUndo(), canUndo);
}

TEST(EditorShellTest, AnimationPreviewEventFrameDoesNotStartAnotherOrdinaryTick) {
  constexpr std::string_view source = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="16">
      <rect width="8" height="8"><animate attributeName="x" from="0" to="16" dur="2s"/></rect>
    </svg>)svg";
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(source));
  auto& document = EditorShellTestAccess::App(shell).document();
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  const tests::HangGuard guard;
  while (!EditorShellTestAccess::PreviewInputReady(shell) && guard.active()) {
    if (!EditorShellTestAccess::AnimationResetPending(shell)) {
      EditorShellTestAccess::HoldAnimationAtStart(shell);
    }
    RunShellFrame(window, shell);
  }
  ASSERT_TRUE(EditorShellTestAccess::PreviewInputReady(shell));
  ASSERT_DOUBLE_EQ(document.document().currentTime(), 0.0);
  EditorShellTestAccess::SetPreviewStart(shell, 10.0);
  const auto version = document.currentFrameVersion();
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.25, EditorFrameKind::Event);
  EXPECT_DOUBLE_EQ(document.document().currentTime(), 0.0);
  EXPECT_EQ(document.currentFrameVersion(), version);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.25, EditorFrameKind::Scheduled);
  EXPECT_DOUBLE_EQ(document.document().currentTime(), 0.25);
  EXPECT_GT(document.currentFrameVersion(), version);

  EditorShellTestAccess::SetAnimationPreview(shell, false);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 11.0, EditorFrameKind::Event);
  EXPECT_DOUBLE_EQ(document.document().currentTime(), 0.0);
  EXPECT_FALSE(EditorShellTestAccess::AnimationResetPending(shell));
  EXPECT_EQ(document.document().source(), source);
}

namespace {

std::string MakeTwoFrameGifSvg(std::uint16_t delayCentiseconds, std::uint16_t loopCount) {
  constexpr int kSize = 8;
  svg::GifEncoder encoder({.width = kSize, .height = kSize, .loopCount = loopCount});
  const auto fillFrame = [](std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(kSize) * kSize * 4u, 255u);
    for (std::size_t i = 0; i < pixels.size(); i += 4u) {
      pixels[i] = r;
      pixels[i + 1u] = g;
      pixels[i + 2u] = b;
    }
    return pixels;
  };
  encoder.addFrame(fillFrame(255u, 0u, 0u), kSize, delayCentiseconds);
  encoder.addFrame(fillFrame(0u, 0u, 255u), kSize, delayCentiseconds);
  const std::vector<std::uint8_t> gif = encoder.finish();
  return "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"8\" height=\"8\">"
         "<image width=\"8\" height=\"8\" href=\"data:image/gif;base64," +
         std::string(EncodeBase64Data(gif)) + "\"/></svg>";
}

}  // namespace

TEST(EditorShellTest, AnimationPreviewStaticDocumentStaysIdleAfterInitialPresentation) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  EditorShellTestAccess::DropBackgroundFontPreviews(shell);
  auto& document = EditorShellTestAccess::App(shell).document();
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  const tests::HangGuard guard;
  while (!EditorShellTestAccess::PreviewInputReady(shell) && guard.active()) {
    if (!EditorShellTestAccess::AnimationResetPending(shell)) {
      EditorShellTestAccess::HoldAnimationAtStart(shell);
    }
    RunShellFrame(window, shell);
  }
  ASSERT_TRUE(EditorShellTestAccess::PreviewInputReady(shell));
  ASSERT_DOUBLE_EQ(document.document().currentTime(), 0.0);

  EditorShellTestAccess::SetPreviewStart(shell, 10.0);
  const std::uint64_t versionBefore = document.currentFrameVersion();
  EXPECT_THAT(shell.nextIdleWakeSeconds(), testing::Eq(std::nullopt));
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.5, EditorFrameKind::Scheduled);
  EXPECT_EQ(document.currentFrameVersion(), versionBefore);
  EXPECT_DOUBLE_EQ(document.document().currentTime(), 0.0);
}

TEST(EditorShellTest, AnimationPreviewRedrawsAnimatedGifOnlyAtReportedFrameBoundaries) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  // INVARIANT: This GIF's repeat count adds one play after the first, ending on frame 1 at 210 ms.
  const std::string gifSvg = MakeTwoFrameGifSvg(/*delayCentiseconds=*/7, /*loopCount=*/1);
  EditorShell shell(window, OptionsWithSource(gifSvg));
  EditorShellTestAccess::DropBackgroundFontPreviews(shell);
  auto& app = EditorShellTestAccess::App(shell);
  auto& document = app.document();

  EditorShellTestAccess::SetAnimationPreview(shell, true);
  const tests::HangGuard guard;
  while (!EditorShellTestAccess::PreviewInputReady(shell) && guard.active()) {
    if (!EditorShellTestAccess::AnimationResetPending(shell)) {
      EditorShellTestAccess::HoldAnimationAtStart(shell);
    }
    RunShellFrame(window, shell);
  }
  ASSERT_TRUE(EditorShellTestAccess::PreviewInputReady(shell));
  ASSERT_DOUBLE_EQ(document.document().currentTime(), 0.0);

  // INVARIANT: Start in the future to clamp elapsed time to zero despite host scheduling.
  // Use a 70 ms GIF frame so its wake cannot pass on a 60 Hz tick by coincidence.
  EditorShellTestAccess::SetPreviewStart(shell, PreviewSteadyClockSeconds() + 10.0);
  EXPECT_THAT(shell.nextIdleWakeSeconds(), testing::Optional(testing::FloatNear(0.07f, 1e-4f)));

  EditorShellTestAccess::SetPreviewStart(shell, 10.0);
  const std::uint64_t v0 = document.currentFrameVersion();
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.02, EditorFrameKind::Scheduled);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.06, EditorFrameKind::Scheduled);
  EXPECT_EQ(document.currentFrameVersion(), v0);
  EXPECT_DOUBLE_EQ(document.document().currentTime(), 0.0);

  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.07, EditorFrameKind::Scheduled);
  EXPECT_NEAR(document.document().currentTime(), 0.07, 1e-12);
  EXPECT_EQ(document.currentFrameVersion(), v0 + 1u);

  while (!EditorShellTestAccess::PreviewInputReady(shell) && guard.active()) {
    // The test supplies all scheduled ticks. Drain presentation and cursor setup without
    // advancing the GIF by the wall time these tasks take on the host.
    shell.setNextFrameKind(EditorFrameKind::Event);
    RunShellFrame(window, shell);
  }
  ASSERT_TRUE(EditorShellTestAccess::PreviewInputReady(shell));
  EditorShellTestAccess::SetPreviewStart(shell, 10.0);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.21, EditorFrameKind::Scheduled);
  EXPECT_NEAR(document.document().currentTime(), 0.21, 1e-12);
  while (!EditorShellTestAccess::PreviewInputReady(shell) && guard.active()) {
    RunShellFrame(window, shell);
  }
  ASSERT_TRUE(EditorShellTestAccess::PreviewInputReady(shell));
  const std::uint64_t vFinal = document.currentFrameVersion();
  EXPECT_THAT(shell.nextIdleWakeSeconds(), testing::Eq(std::nullopt));
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.5, EditorFrameKind::Scheduled);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 12.0, EditorFrameKind::Scheduled);
  EXPECT_EQ(document.currentFrameVersion(), vFinal);

  EditorShellTestAccess::SetAnimationPreview(shell, false);
  while ((EditorShellTestAccess::AnimationResetPending(shell) ||
          !EditorShellTestAccess::PreviewInputReady(shell)) &&
         guard.active()) {
    RunShellFrame(window, shell);
  }
  EXPECT_DOUBLE_EQ(document.document().currentTime(), 0.0);
  EXPECT_FALSE(app.isDirty());
  EXPECT_FALSE(app.canUndo());
}

TEST(EditorShellTest, AnimationPreviewSchedulesDiscreteContinuousAndClampedLargeWakes) {
  auto settlePreview = [](gui::EditorWindow& window, EditorShell& shell) {
    EditorShellTestAccess::DropBackgroundFontPreviews(shell);
    EditorShellTestAccess::SetAnimationPreview(shell, true);
    const tests::HangGuard guard;
    while (!EditorShellTestAccess::PreviewInputReady(shell) && guard.active()) {
      if (!EditorShellTestAccess::AnimationResetPending(shell)) {
        EditorShellTestAccess::HoldAnimationAtStart(shell);
      }
      RunShellFrame(window, shell);
    }
    ASSERT_TRUE(EditorShellTestAccess::PreviewInputReady(shell));
  };

  {
    gui::EditorWindow& window = AcquireReusableHiddenWindow();
    ASSERT_TRUE(window.valid());
    constexpr std::string_view kSetSvg =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
          <rect width="32" height="32" fill="red">
            <set attributeName="fill" to="blue" begin="0.5s" dur="1s"/>
          </rect>
        </svg>)svg";
    EditorShell shell(window, OptionsWithSource(kSetSvg));
    settlePreview(window, shell);
    EditorShellTestAccess::SetPreviewStart(shell, PreviewSteadyClockSeconds() + 10.0);
    EXPECT_THAT(shell.nextIdleWakeSeconds(), testing::Optional(testing::FloatNear(0.5f, 1e-4f)));
  }

  {
    gui::EditorWindow& window = AcquireReusableHiddenWindow();
    ASSERT_TRUE(window.valid());
    constexpr std::string_view kAnimateSvg =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
          <rect width="32" height="32" fill="red">
            <animate attributeName="opacity" from="1" to="0" begin="0s" dur="1s"/>
          </rect>
        </svg>)svg";
    EditorShell shell(window, OptionsWithSource(kAnimateSvg));
    settlePreview(window, shell);
    EditorShellTestAccess::SetPreviewStart(shell, PreviewSteadyClockSeconds() + 10.0);
    EXPECT_THAT(shell.nextIdleWakeSeconds(),
                testing::Optional(testing::FloatNear(1.0f / 60.0f, 1e-4f)));
  }

  {
    gui::EditorWindow& window = AcquireReusableHiddenWindow();
    ASSERT_TRUE(window.valid());
    constexpr std::string_view kHugeBeginSvg =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
          <rect width="32" height="32" fill="red">
            <set attributeName="fill" to="blue" begin="1e38s" dur="1s"/>
          </rect>
        </svg>)svg";
    EditorShell shell(window, OptionsWithSource(kHugeBeginSvg));
    settlePreview(window, shell);
    EditorShellTestAccess::SetPreviewStart(shell, PreviewSteadyClockSeconds() + 10.0);
    const auto wake = shell.nextIdleWakeSeconds();
    ASSERT_TRUE(wake.has_value());
    EXPECT_TRUE(std::isfinite(*wake));
    EXPECT_FLOAT_EQ(*wake, 3600.0f);
  }
}

TEST(EditorShellTest, AnimationPreviewHeaderRespondsToMouse) {
  gui::EditorWindow window(TestWindowOptions(
      {.title = "Animation header", .initialWidth = 1600, .initialHeight = 900}, 1.0));
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  RunShellFrame(window, shell);
  RunShellFrame(window, shell);
  const Box2d rect = EditorShellTestAccess::AnimationControlRect(shell);
  ASSERT_GT(rect.width(), 0.0);
  const ImGuiWindow* layers = ImGui::FindWindowByName(kLayersWindowName);
  ASSERT_NE(layers, nullptr);
  EXPECT_LE(rect.bottomRight.y, layers->Pos.y);
  const ImVec2 previewPoint(static_cast<float>(rect.topLeft.x + rect.width() * 0.75),
                            static_cast<float>(rect.topLeft.y + rect.height() * 0.5));
  for (const bool down : {false, true, false}) {
    ImGui::GetIO().AddMousePosEvent(previewPoint.x, previewPoint.y);
    ImGui::GetIO().AddMouseButtonEvent(0, down);
    RunShellFrame(window, shell);
  }
  EXPECT_TRUE(EditorShellTestAccess::IsAnimationPreview(shell));
}

TEST(EditorShellTest, AnimationPreviewPresentsSuccessiveFrames) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  const EditorSample* sample = FindEditorSample("animation");
  ASSERT_NE(sample, nullptr);
  EditorShell shell(window, OptionsWithSource(sample->source));
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
  while (EditorShellTestAccess::Coordinator(shell).framePresentation() == nullptr &&
         std::chrono::steady_clock::now() < deadline) {
    RunShellFrame(window, shell);
  }
  ASSERT_NE(EditorShellTestAccess::Coordinator(shell).framePresentation(), nullptr);
  const auto initialVersion =
      EditorShellTestAccess::Coordinator(shell).framePresentation()->identity().version;
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  std::set<std::uint64_t> presentedVersions;
  while (presentedVersions.size() < 3 && std::chrono::steady_clock::now() < deadline) {
    RunShellFrame(window, shell);
    const auto frame = EditorShellTestAccess::Coordinator(shell).framePresentation();
    if (frame != nullptr && frame->identity().version > initialVersion) {
      presentedVersions.insert(frame->identity().version);
    }
  }
  EXPECT_THAT(presentedVersions, testing::SizeIs(3));
}

TEST(EditorShellTest, PreviewHoverUsesCapturedTargetsWithoutSelectingOrEditing) {
  constexpr std::string_view source = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <rect id="pad" x="10" y="10" width="80" height="80" fill="red">
        <set attributeName="fill" to="blue" begin="mouseover" end="mouseout"/>
      </rect>
    </svg>)svg";
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(source));
  auto& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#pad");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
  std::optional<Vector2d> screenPoint;
  while (std::chrono::steady_clock::now() < deadline) {
    RunShellFrame(window, shell);
    if (!EditorShellTestAccess::AnimationResetPending(shell)) {
      EditorShellTestAccess::HoldAnimationAtStart(shell);
    }
    const auto frame = EditorShellTestAccess::Coordinator(shell).framePresentation();
    if (frame) {
      const Vector2d point = frame->viewport().documentToScreen(Vector2d(50, 50));
      if (frame->pointerTargetAt(point).has_value()) {
        screenPoint = point;
        break;
      }
    }
  }
  ASSERT_TRUE(screenPoint.has_value());
  const auto versionBefore = app.document().currentFrameVersion();
  while (EditorShellTestAccess::PreviewHoveredElement(shell) != target &&
         std::chrono::steady_clock::now() < deadline) {
    ImGui::GetIO().AddMousePosEvent(static_cast<float>(screenPoint->x),
                                    static_cast<float>(screenPoint->y));
    RunShellFrame(window, shell);
  }
  EXPECT_EQ(EditorShellTestAccess::PreviewHoveredElement(shell), target);
  EXPECT_GT(app.document().currentFrameVersion(), versionBefore);
  EXPECT_FALSE(app.hasSelection());
  EXPECT_FALSE(app.isDirty());
  EXPECT_FALSE(app.canUndo());
}

TEST(EditorShellTest, QueuedPreviewClickStartsAtCurrentTimeUsingItsCapturedTarget) {
  constexpr std::string_view source = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
      <circle id="orb" cx="60" cy="45" r="10" pointer-events="none">
        <animate attributeName="r" values="10;30;10" begin="pad.click" dur="0.6s"/>
      </circle>
      <defs>
        <rect id="pad" x="10" y="90" width="40" height="20">
          <animate attributeName="x" from="10" to="70" dur="1s" fill="freeze"/>
        </rect>
      </defs>
      <use id="pad-instance" href="#pad"/>
    </svg>)svg";
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(source));
  auto& app = EditorShellTestAccess::App(shell);
  auto& document = app.document().document();
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
  while (!EditorShellTestAccess::PreviewInputReady(shell) &&
         std::chrono::steady_clock::now() < deadline) {
    if (!EditorShellTestAccess::AnimationResetPending(shell)) {
      EditorShellTestAccess::HoldAnimationAtStart(shell);
    }
    RunShellFrame(window, shell);
  }
  ASSERT_TRUE(EditorShellTestAccess::PreviewInputReady(shell));
  ASSERT_DOUBLE_EQ(document.currentTime(), 0);
  const auto frame = EditorShellTestAccess::Coordinator(shell).framePresentation();
  const Vector2d point = frame->viewport().documentToScreen(Vector2d(30, 100));
  const auto target = frame->pointerEventTargetAt(point);
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  EXPECT_EQ(target->element, *document.querySelector("#pad-instance"));
  EXPECT_THAT(target->instancePath, testing::ElementsAre(*document.querySelector("#pad")));
  const std::string sourceBefore(document.source());

  EditorShellTestAccess::ClearPreviewPointer(shell);
  EditorShellTestAccess::SetPreviewStart(shell, 10);
  EditorShellTestAccess::ApplyPreviewInputAt(shell, 20);
  EXPECT_DOUBLE_EQ(document.currentTime(), 0) << "Empty input leaves normal ticking in charge";
  EditorShellTestAccess::QueuePreviewClick(shell, target->element, point, target->instancePath);
  EditorShellTestAccess::ApplyPreviewInputAt(shell, std::numeric_limits<double>::quiet_NaN());
  EXPECT_EQ(EditorShellTestAccess::QueuedPreviewEdges(shell), 2u);
  EXPECT_DOUBLE_EQ(document.currentTime(), 0);
  EditorShellTestAccess::SetPreviewResetPending(shell, true);
  EditorShellTestAccess::ApplyPreviewInputAt(shell, 20);
  EXPECT_EQ(EditorShellTestAccess::QueuedPreviewEdges(shell), 2u);
  EXPECT_DOUBLE_EQ(document.currentTime(), 0);
  EditorShellTestAccess::SetPreviewResetPending(shell, false);
  EditorShellTestAccess::ApplyPreviewInputAt(shell, 20);
  EXPECT_DOUBLE_EQ(document.currentTime(), 10);
  EXPECT_EQ(EditorShellTestAccess::QueuedPreviewEdges(shell), 0u);

  svg::Renderer renderer;
  const auto access = document.tryWriteAccess();
  ASSERT_TRUE(access.has_value());
  for (const auto [time, diameter] : {std::pair(10.3, 60.0), std::pair(10.7, 20.0)}) {
    SCOPED_TRACE(time);
    document.setTime(time);
    renderer.draw(document);
    const auto bounds =
        document.querySelector("#orb")->cast<svg::SVGGeometryElement>().worldBounds();
    ASSERT_TRUE(bounds.has_value());
    EXPECT_NEAR(bounds->width(), diameter, 1e-6);
    const auto padBounds =
        document.querySelector("#pad")->cast<svg::SVGGeometryElement>().worldBounds();
    ASSERT_TRUE(padBounds.has_value());
    EXPECT_NEAR(padBounds->topLeft.x, 70, 1e-6) << "The captured target moved before dispatch";
  }
  EXPECT_EQ(document.source(), sourceBefore);
  EXPECT_FALSE(app.hasSelection());
  EXPECT_FALSE(app.isDirty());
  EXPECT_FALSE(app.canUndo());
}

TEST(EditorShellTest, PreviewHoverDoesNotLeaveTheSharedAncestor) {
  constexpr std::string_view source = R"svg(
    <svg id="root" xmlns="http://www.w3.org/2000/svg"><g id="group">
      <rect id="a" width="10" height="10"/><rect id="b" x="20" width="10" height="10"/>
    </g></svg>)svg";
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(source));
  auto& document = EditorShellTestAccess::App(shell).document().document();
  const auto first = document.querySelector("#a");
  const auto second = document.querySelector("#b");
  ASSERT_THAT(first, testing::Ne(std::nullopt));
  ASSERT_THAT(second, testing::Ne(std::nullopt));
  const auto pair = [](svg::EventType type, const char* id) {
    return std::pair(type, RcString(id));
  };
  EXPECT_THAT(EditorShellTestAccess::HoverTransition(shell, first),
              testing::ElementsAre(pair(svg::EventType::MouseOver, "a"),
                                   pair(svg::EventType::MouseEnter, "root"),
                                   pair(svg::EventType::MouseEnter, "group"),
                                   pair(svg::EventType::MouseEnter, "a")));
  EXPECT_THAT(EditorShellTestAccess::HoverTransition(shell, second),
              testing::ElementsAre(
                  pair(svg::EventType::MouseOut, "a"), pair(svg::EventType::MouseLeave, "a"),
                  pair(svg::EventType::MouseOver, "b"), pair(svg::EventType::MouseEnter, "b")));
}

/// Run Preview frames until the presented frame resolves \p documentPoint to a pointer target.
/// @return The screen position of \p documentPoint in that frame, or nullopt on timeout.
std::optional<Vector2d> AwaitPreviewPointerTarget(gui::EditorWindow& window, EditorShell& shell,
                                                  const Vector2d& documentPoint) {
  for (const tests::HangGuard guard; guard.active();) {
    RunShellFrame(window, shell);
    const auto frame = EditorShellTestAccess::Coordinator(shell).framePresentation();
    if (frame) {
      const Vector2d screenPoint = frame->viewport().documentToScreen(documentPoint);
      if (frame->pointerTargetAt(screenPoint).has_value()) {
        return screenPoint;
      }
    }
  }
  return std::nullopt;
}

TEST(EditorShellTest, PreviewPointerOverUseTargetsTheStableUseElementAcrossTicks) {
  constexpr std::string_view source = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <defs><rect id="tile" width="80" height="70" fill="red">
        <animate attributeName="fill" values="red;blue" dur="1s" repeatCount="indefinite"/>
      </rect></defs>
      <use id="u" x="10" y="10" href="#tile"/>
      <rect id="entered" y="90" width="10" height="10" visibility="hidden">
        <set attributeName="visibility" to="visible" begin="tile.mouseover"/>
      </rect>
      <rect id="left" x="20" y="90" width="10" height="10" visibility="hidden">
        <set attributeName="visibility" to="visible" begin="u.mouseout"/>
      </rect>
    </svg>)svg";
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(source));
  auto& app = EditorShellTestAccess::App(shell);
  auto& document = app.document().document();
  const auto use = document.querySelector("#u");
  ASSERT_THAT(use, testing::Ne(std::nullopt));
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  const std::optional<Vector2d> point = AwaitPreviewPointerTarget(window, shell, Vector2d(50, 50));
  ASSERT_TRUE(point.has_value());
  for (const tests::HangGuard guard;
       EditorShellTestAccess::PreviewHoveredElement(shell) != use && guard.active();) {
    ImGui::GetIO().AddMousePosEvent(static_cast<float>(point->x), static_cast<float>(point->y));
    RunShellFrame(window, shell);
  }
  ASSERT_EQ(EditorShellTestAccess::PreviewHoveredElement(shell), use);

  // INVARIANT: Rebuilt use-shadow content must resolve to the same event target. Otherwise
  // each tick can deliver a false pointer leave and enter.
  const auto hoveredFrame = EditorShellTestAccess::Coordinator(shell).framePresentation();
  ASSERT_NE(hoveredFrame, nullptr);
  const auto hoveredVersion = hoveredFrame->identity().version;
  std::set<std::uint64_t> versions;
  std::optional<svg::SVGGraphicsElement> enteredFlag;
  std::optional<svg::SVGGraphicsElement> leftFlag;
  for (const tests::HangGuard guard; (versions.size() < 3 || !enteredFlag) && guard.active();) {
    ImGui::GetIO().AddMousePosEvent(static_cast<float>(point->x), static_cast<float>(point->y));
    RunShellFrame(window, shell);
    const auto frame = EditorShellTestAccess::Coordinator(shell).framePresentation();
    if (frame == nullptr || frame->identity().version <= hoveredVersion ||
        !versions.insert(frame->identity().version).second) {
      continue;
    }
    const auto target = frame->pointerTargetAt(*point);
    EXPECT_THAT(target, testing::Optional(*use));
    const auto eventTarget = frame->pointerEventTargetAt(*point);
    ASSERT_THAT(eventTarget, testing::Ne(std::nullopt));
    EXPECT_THAT(EditorShellTestAccess::HoverTransition(shell, target, eventTarget->instancePath),
                testing::IsEmpty());
    enteredFlag = frame->pointerTargetAt(frame->viewport().documentToScreen(Vector2d(5, 95)));
    if (const auto left =
            frame->pointerTargetAt(frame->viewport().documentToScreen(Vector2d(25, 95)))) {
      leftFlag = left;
    }
  }
  EXPECT_THAT(versions, testing::SizeIs(testing::Ge(3u)));
  EXPECT_GT(document.currentTime(), 0.0);
  EXPECT_THAT(enteredFlag, testing::Optional(*document.querySelector("#entered")))
      << "mouseover on the instance starts timing on its referenced element";
  EXPECT_EQ(leftFlag, std::nullopt) << "re-instantiated <use> content dispatched a mouseout";
  EXPECT_FALSE(app.hasSelection());
  EXPECT_FALSE(app.isDirty());
}

TEST(EditorShellTest, LeavingPreviewRestoresAnAnimatedUseToItsAuthoredPosition) {
  constexpr std::string_view source = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <defs><rect id="tile" width="20" height="20" fill="blue"/></defs>
      <use id="u" href="#tile" x="10" y="40">
        <set attributeName="x" to="70" begin="click"/>
      </use>
    </svg>)svg";
  const Vector2d authoredPoint(20, 50);
  const Vector2d animatedPoint(80, 50);
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(source));
  auto& app = EditorShellTestAccess::App(shell);
  const auto use = app.document().document().querySelector("#u");
  ASSERT_THAT(use, testing::Ne(std::nullopt));
  const std::string sourceBefore(app.document().document().source());

  EditorShellTestAccess::SetAnimationPreview(shell, true);
  const std::optional<Vector2d> point = AwaitPreviewPointerTarget(window, shell, authoredPoint);
  ASSERT_TRUE(point.has_value());
  for (const bool down : {false, true, false}) {
    ImGui::GetIO().AddMousePosEvent(static_cast<float>(point->x), static_cast<float>(point->y));
    ImGui::GetIO().AddMouseButtonEvent(0, down);
    RunShellFrame(window, shell);
  }
  std::optional<svg::SVGElement> animatedTarget;
  for (const tests::HangGuard guard; animatedTarget != use && guard.active();) {
    RunShellFrame(window, shell);
    if (const auto frame = EditorShellTestAccess::Coordinator(shell).framePresentation()) {
      animatedTarget = frame->pointerTargetAt(frame->viewport().documentToScreen(animatedPoint));
    }
  }
  ASSERT_THAT(animatedTarget, testing::Optional(testing::AllOf(
                                  testing::Property("id", &svg::SVGElement::id, testing::Eq("u")),
                                  testing::Eq(*use))))
      << "clicking the <use> in Preview starts its animation";

  ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
  RunShellFrame(window, shell);
  ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);
  RunShellFrame(window, shell);
  ASSERT_FALSE(EditorShellTestAccess::IsAnimationPreview(shell));
  for (const tests::HangGuard guard;
       !EditorShellTestAccess::PreviewInputReady(shell) && guard.active();) {
    RunShellFrame(window, shell);
  }
  ASSERT_TRUE(EditorShellTestAccess::PreviewInputReady(shell));

  const auto authoredHit = app.hitTest(authoredPoint);
  ASSERT_THAT(authoredHit, testing::Ne(std::nullopt));
  EXPECT_THAT(authoredHit->id(), testing::Eq("u"));
  EXPECT_THAT(app.hitTest(animatedPoint), testing::Eq(std::nullopt))
      << "the <use> stayed at its Preview position after leaving Preview";
  EXPECT_EQ(app.document().document().source(), sourceBefore);
  EXPECT_FALSE(app.isDirty());
}

TEST(EditorShellTest, PreviewOnGeodeSplashResolvesUseContentToDocumentElements) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  const EditorSample* splash = FindEditorSample("geode-splash");
  ASSERT_NE(splash, nullptr);
  EditorShell shell(window, OptionsWithSource(splash->source, "geode_splash.svg"));
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  ASSERT_TRUE(AwaitPreviewPointerTarget(window, shell, Vector2d(10, 10)).has_value());
  const auto frame = EditorShellTestAccess::Coordinator(shell).framePresentation();
  ASSERT_NE(frame, nullptr);
  std::set<RcString> hitIds;
  for (double y = 340; y <= 690; y += 10) {
    for (double x = 300; x <= 640; x += 10) {
      const auto target =
          frame->pointerTargetAt(frame->viewport().documentToScreen(Vector2d(x, y)));
      ASSERT_TRUE(target.has_value()) << "the background covers the canvas at " << x << "," << y;
      ASSERT_THAT(target->tryType(), testing::Ne(std::nullopt));
      hitIds.insert(target->id());
    }
  }
  // INVARIANT: Later-painted shapes cover the other use instances at these probe positions.
  EXPECT_THAT(hitIds, testing::Contains(RcString("quartz-face")))
      << "Hits on <use> content resolve to the <use> element";
}

TEST(EditorShellTest, SelectToolDragsAUseInstanceAndUndoRestoresIt) {
  constexpr std::string_view source = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <defs><rect id="tile" width="40" height="40" fill="blue"/></defs>
      <use id="u" x="10" y="10" href="#tile"/>
    </svg>)svg";
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(source));
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto use = app.document().document().querySelector("#u");
  ASSERT_THAT(use, testing::Ne(std::nullopt));
  const auto runFrameWithMouse = [&](const Vector2d& documentPoint, bool mouseDown) {
    const Vector2d screen = shell.viewportForReadback().documentToScreen(documentPoint);
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(static_cast<float>(screen.x), static_cast<float>(screen.y));
    io.AddMouseButtonEvent(0, mouseDown);
    RunShellFrame(window, shell);
  };
  const auto settle = [&] {
    for (const tests::HangGuard guard; guard.active();) {
      runFrameWithMouse(Vector2d(-20, -20), /*mouseDown=*/false);
      if (!EditorShellTestAccess::HasPendingClick(shell) && !app.document().hasPendingMutations() &&
          !app.document().hasUnmirroredSourceDeltas() &&
          !EditorShellTestAccess::RendererBusy(shell) &&
          EditorShellTestAccess::DisplayedDocVersion(shell) ==
              app.document().currentFrameVersion()) {
        return true;
      }
    }
    return false;
  };
  ASSERT_TRUE(settle());

  app.setSelection(*use);
  ASSERT_TRUE(settle());

  RenderWorker& renderer = shell.renderWorkerForReplay();
  renderer.setReplayRenderDelayIgnoresCancellationForTesting(true);
  renderer.setReplayRenderDelayForTesting(std::chrono::milliseconds(1000));
  EditorShellTestAccess::RequestPresentationRefresh(shell);
  EditorShellTestAccess::SetRequestRenderAtEndOfFrame(shell);
  runFrameWithMouse(Vector2d(20, 20), /*mouseDown=*/false);
  ASSERT_TRUE(EditorShellTestAccess::RendererBusy(shell));
  for (const tests::HangGuard guard;
       app.document().document().tryWriteAccess().has_value() && guard.active();) {
    std::this_thread::sleep_for(tests::kPollInterval);
  }
  ASSERT_FALSE(app.document().document().tryWriteAccess().has_value());
  runFrameWithMouse(Vector2d(20, 20), /*mouseDown=*/true);
  runFrameWithMouse(Vector2d(35, 28), /*mouseDown=*/true);
  runFrameWithMouse(Vector2d(35, 28), /*mouseDown=*/false);
  ASSERT_TRUE(EditorShellTestAccess::HasPendingClick(shell))
      << "The release must happen before the worker yields document access";
  renderer.setReplayRenderDelayForTesting(std::chrono::milliseconds(0));
  renderer.setReplayRenderDelayIgnoresCancellationForTesting(false);
  ASSERT_TRUE(settle());

  ASSERT_THAT(app.selectedElement(), testing::Optional(*use));
  EXPECT_EQ(use->cast<svg::SVGGraphicsElement>().transform(), Transform2d::Translate(15.0, 8.0));
  EXPECT_THAT(use->getAttribute("transform"), testing::Ne(std::nullopt));

  ASSERT_TRUE(app.canUndo());
  app.undo();
  ASSERT_TRUE(settle());
  EXPECT_EQ(use->cast<svg::SVGGraphicsElement>().transform(), Transform2d());
  EXPECT_THAT(app.document().document().source(), testing::Eq(source));
}

TEST(EditorShellTest, ReplacingDocumentStopsAnimationPreview) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.0);
  ASSERT_TRUE(EditorShellTestAccess::App(shell).loadFromString(kInitialSvg));
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 11.0);
  EXPECT_FALSE(EditorShellTestAccess::IsAnimationPreview(shell));
  EXPECT_DOUBLE_EQ(EditorShellTestAccess::App(shell).document().document().currentTime(), 0.0);
}

TEST(EditorShellTest, HiddenWindowShellConstructsAndRunsFrames) {
  RunHiddenWindowShellConstructsAndRunsFrames(kTestContentScale);
}

#ifndef __EMSCRIPTEN__
TEST(EditorShellTest, EmbeddedIconsStayGpuResidentThroughFirstFrame) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "WGPU hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::IsTrue());

  const EmbeddedSvgIconCacheStats bootCache = GetEmbeddedSvgIconCacheStats();
  EXPECT_GT(bootCache.entries, 0u);
  EXPECT_GT(bootCache.gpuAtlases, 0u);
  EXPECT_GT(bootCache.gpuBytes, 0u);
  EXPECT_EQ(bootCache.cpuBytes, 0u);
  EXPECT_EQ(EditorShellTestAccess::PeekIconRendererReadbacks(shell).count, 0);
  EXPECT_THAT(EditorShellTestAccess::NativeCursorsValid(shell), testing::IsFalse());
  EXPECT_THAT(EditorShellTestAccess::ApplyNativeSelectCursor(shell), testing::IsFalse())
      << "the first interaction keeps the platform's standard arrow until custom art is ready";

  RunShellFrame(window, shell);
  EXPECT_EQ(EditorShellTestAccess::PeekIconRendererReadbacks(shell).count, 0);

  const tests::HangGuard guard;
  while (!EditorShellTestAccess::NativeCursorFirstPresentationObserved(shell) && guard.active()) {
    RunShellFrame(window, shell);
    EXPECT_EQ(EditorShellTestAccess::PeekIconRendererReadbacks(shell).count, 0);
  }
  ASSERT_THAT(EditorShellTestAccess::NativeCursorFirstPresentationObserved(shell),
              testing::IsTrue());
  ASSERT_THAT(window.lastFullyPresentedDocumentFrame(), testing::Optional(testing::_));
  EXPECT_THAT(EditorShellTestAccess::NativeCursorsValid(shell), testing::IsFalse());

  RunShellFrame(window, shell);
  EXPECT_EQ(EditorShellTestAccess::PeekIconRendererReadbacks(shell).count, 1);
  ASSERT_THAT(EditorShellTestAccess::NativeCursorsValid(shell), testing::IsTrue());
  EXPECT_THAT(EditorShellTestAccess::ApplyNativeSelectCursor(shell), testing::IsTrue());
  const std::optional<EditorCursorVariant> active =
      EditorShellTestAccess::ActiveNativeCursor(shell);
  ASSERT_THAT(active, testing::Optional(testing::_));
  EXPECT_EQ(active->kind, EditorCursor::Select);
  EXPECT_EQ(active->corner, SelectionTransformCorner::TopLeft);
}
#endif

TEST(EditorShellTest, FramesRetireReplacedLayerThumbnailSnapshots) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  auto& cache = EditorShellTestAccess::ThumbnailTextures(shell);
  constexpr std::uint64_t kProbeKey = std::numeric_limits<std::uint64_t>::max();
  std::weak_ptr<const svg::RendererTextureSnapshot> retired;
  {
    const auto first = EditorShellTestAccess::RenderProbeThumbnail(shell);
    const auto second = EditorShellTestAccess::RenderProbeThumbnail(shell);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    ASSERT_NE(first, second);
    ASSERT_NE(cache.retainThumbnailTextureSnapshot(kProbeKey, first).texture, 0u);
    ASSERT_NE(cache.retainThumbnailTextureSnapshot(kProbeKey, second).texture, 0u);
    retired = first;
  }
  ASSERT_FALSE(retired.expired());
  ASSERT_EQ(cache.presentationResourceStats().pendingRetiredTextures, 1);
  for (int frame = 0; frame < 3; ++frame) {
    RunShellFrame(window, shell);
    EXPECT_FALSE(retired.expired()) << "Keep replaced thumbnails through the safety window";
  }
  RunShellFrame(window, shell);
  EXPECT_TRUE(retired.expired()) << "Normal editor frames must retire old layer thumbnails";
}

TEST(EditorShellTest, FramesRetireReplacedSampleThumbnailSnapshots) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_THAT(window.valid(), testing::IsTrue());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  auto& cache = EditorShellTestAccess::SampleThumbnailTextures(shell);
  constexpr std::uint64_t kProbeKey = std::numeric_limits<std::uint64_t>::max();
  std::weak_ptr<const svg::RendererTextureSnapshot> retired;
  {
    const auto first = EditorShellTestAccess::RenderProbeThumbnail(shell);
    const auto second = EditorShellTestAccess::RenderProbeThumbnail(shell);
    ASSERT_THAT(first, testing::NotNull());
    ASSERT_THAT(second, testing::NotNull());
    ASSERT_THAT(cache.retainThumbnailTextureSnapshot(kProbeKey, first).contentAccepted,
                testing::IsTrue());
    ASSERT_THAT(cache.retainThumbnailTextureSnapshot(kProbeKey, second).contentAccepted,
                testing::IsTrue());
    retired = first;
  }
  ASSERT_THAT(retired.expired(), testing::IsFalse());
  for (int frame = 0; frame < 3; ++frame) {
    RunShellFrame(window, shell);
    EXPECT_THAT(retired.expired(), testing::IsFalse());
  }
  RunShellFrame(window, shell);
  EXPECT_THAT(retired.expired(), testing::IsTrue());
}

TEST(EditorShellTest, AlphaMaskModeIsPartOfSnapshotRegistrationIdentity) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "WGPU hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  auto& cache = EditorShellTestAccess::ThumbnailTextures(shell);
  const auto snapshot = EditorShellTestAccess::RenderProbeThumbnail(shell);
  ASSERT_THAT(snapshot, testing::NotNull());
  constexpr std::uint64_t kProbeKey = std::numeric_limits<std::uint64_t>::max() - 1u;
  const auto artwork = cache.retainThumbnailTextureSnapshot(kProbeKey, snapshot,
                                                            /*alphaMask=*/false);
  const auto mask = cache.retainThumbnailTextureSnapshot(kProbeKey, snapshot,
                                                         /*alphaMask=*/true);
  EXPECT_NE(artwork.texture, 0u);
  EXPECT_NE(mask.texture, 0u);
  EXPECT_NE(artwork.texture, mask.texture);
  EXPECT_EQ(cache.presentationResourceStats().pendingRetiredTextures, 1);
}

TEST(EditorShellTest, UiRuntimeProducersUseFramebufferDevice) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "WGPU hidden editor window is unavailable on this host";
  }
  const std::shared_ptr<geode::GeodeDevice> primary = window.geodeDevice();
  const std::shared_ptr<geode::GeodeDevice> framebuffer = window.geodeFramebufferDevice();
  ASSERT_NE(primary, nullptr);
  ASSERT_NE(framebuffer, nullptr);
  const std::uint64_t primaryDeviceId = primary->runtimeDevice().deviceId();
  const std::uint64_t framebufferDeviceId = framebuffer->runtimeDevice().deviceId();
  ASSERT_NE(primaryDeviceId, framebufferDeviceId);

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  const std::uint64_t uploadDeviceId =
      EditorShellTestAccess::UploadPresentationBitmapDeviceId(shell);
  EXPECT_THAT(uploadDeviceId, testing::Eq(framebufferDeviceId));
  EXPECT_THAT(uploadDeviceId, testing::Ne(primaryDeviceId));
  EXPECT_THAT(EditorShellTestAccess::RenderLayerThumbnailDeviceId(shell),
              testing::Eq(framebufferDeviceId));
}

TEST(EditorShellTest, CpuAdoptionDoesNotStartPreviewsBeforeForegroundPresentation) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Blocked first-frame preview admission",
      .initialWidth = 1600,
      .initialHeight = 900,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "WGPU hidden editor window is unavailable on this host";
  }
  std::uint64_t completedSerial = std::numeric_limits<std::uint64_t>::max();
  window.setPresentationCompletionProbeForTesting([&] { return completedSerial; });

  EditorShellOptions options = OptionsWithSource(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="640" height="400" viewBox="0 0 640 400"/>)");
  options.showWelcome = true;
  EditorShell shell(window, options);
  ASSERT_TRUE(shell.valid());
  // INVARIANT: Hold the debounce because a HiDPI canvas commit posts a result that these
  // directly driven sidebar frames do not poll, leaving the renderer busy at host-dependent times.
  RenderCoordinatorTestAccess::useFakeSchedulingClock(EditorShellTestAccess::Coordinator(shell));
  for (int frame = 0; frame < 3; ++frame) {
    RunShellFrame(window, shell);
  }
  const auto oldPresentation = window.lastFullyPresentedDocumentFrame();
  ASSERT_TRUE(oldPresentation.has_value());
  completedSerial = 0;
  ASSERT_FALSE(EditorShellTestAccess::AdaptiveUiLayout(shell).compactTouch());
  // INVARIANT: Fill the UI queue before loading so no adopted capture can be admitted even
  // if its worker result arrives immediately.
  for (int frame = 0; frame < 3; ++frame) {
    RunShellFrame(window, shell);
  }
  const std::uint64_t blockedAdmission = window.presentationAdmissionSequence();
  RunShellFrame(window, shell);
  ASSERT_EQ(window.presentationAdmissionSequence(), blockedAdmission)
      << "presentation admission must be blocked before the sample load";

  EditorShellTestAccess::QueueSampleLoad(shell, "basic-shapes");
  EditorShellTestAccess::ConfirmPendingSampleLoadDiscard(shell);
  EditorShellTestAccess::ProcessPendingSampleLoad(shell);
  EditorShellTestAccess::PrepareSingleFontPreviewRequest(shell, "Bebas Neue");
  ASSERT_EQ(EditorShellTestAccess::PendingFontPreviewCount(shell), 1u);
  const std::size_t layerRendersBefore = EditorShellTestAccess::RenderedLayerThumbnailCount(shell);
  const std::size_t previewRequestsBefore =
      EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell);

  bool adopted = false;
  const auto adoptionDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < adoptionDeadline) {
    shell.prepareFrame();
    RunShellFrame(window, shell);
    if (EditorShellTestAccess::DisplayedDocVersion(shell) ==
        EditorShellTestAccess::App(shell).document().currentFrameVersion()) {
      adopted = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ASSERT_TRUE(adopted) << "The CPU result did not adopt while presentation admission was blocked";
  ASSERT_EQ(window.presentationAdmissionSequence(), blockedAdmission)
      << "a frame drawing the adopted capture was admitted for presentation";
  ASSERT_FALSE(EditorShellTestAccess::ShowSamplePicker(shell));

  const auto acceptedFrame = EditorShellTestAccess::Coordinator(shell).framePresentation();
  ASSERT_NE(acceptedFrame, nullptr);
  EditorShellTestAccess::InstallFramePresentation(shell, nullptr);
  EXPECT_FALSE(EditorShellTestAccess::ForegroundPresentationAcknowledged(shell));
  EditorShellTestAccess::InstallFramePresentation(shell, acceptedFrame);
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));

  const std::uint64_t blockedWakeSerial = window.wakeEventLoopRequestSerialForTesting();
  for (int frame = 0; frame < 3; ++frame) {
    window.beginFrame();
    EditorShellTestAccess::RenderSidebars(shell);
    EditorShellTestAccess::AdvanceFontPreviewGeneration(shell);
    window.endFrame();
    EXPECT_EQ(window.wakeEventLoopRequestSerialForTesting(), blockedWakeSerial);
  }
  EXPECT_EQ(EditorShellTestAccess::RenderedLayerThumbnailCount(shell), layerRendersBefore);
  EXPECT_EQ(EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell), previewRequestsBefore);
  EXPECT_EQ(EditorShellTestAccess::PendingFontPreviewCount(shell), 1u);

  // INVARIANT: Fence retirement opens admission. A failed UI pass still cannot acknowledge
  // the adopted capture.
  completedSerial = std::numeric_limits<std::uint64_t>::max();
  window.forceUiPassFailureForTesting(true);
  const std::uint64_t owedWakeSerial = window.presentedDocumentWakeSerialForTesting();
  window.beginFrame();
  window.endFrame();
  EXPECT_EQ(window.presentedDocumentWakeSerialForTesting(), owedWakeSerial);
  EXPECT_FALSE(EditorShellTestAccess::ForegroundPresentationAcknowledged(shell));
  EXPECT_EQ(EditorShellTestAccess::RenderedLayerThumbnailCount(shell), layerRendersBefore);
  EXPECT_EQ(EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell), previewRequestsBefore);
  EXPECT_EQ(EditorShellTestAccess::PendingFontPreviewCount(shell), 1u);

  window.forceUiPassFailureForTesting(false);
  window.setPresentationFrameIdentity(/*frameId=*/999, oldPresentation->captureId,
                                      oldPresentation->documentGeneration,
                                      oldPresentation->frameVersion,
                                      /*pointerX=*/0.0, /*pointerY=*/0.0,
                                      /*mouseDown=*/false,
                                      /*dragging=*/false,
                                      /*inputRepresented=*/true, /*viewportZoom=*/1.0);
  window.beginFrame();
  window.endFrame();
  EXPECT_FALSE(EditorShellTestAccess::ForegroundPresentationAcknowledged(shell));
  EXPECT_EQ(window.presentedDocumentWakeSerialForTesting(), owedWakeSerial);

  // INVARIANT: Only completion of the matching adopted capture releases preview work.
  // Keep cached previews and pending jobs available throughout the hold.
  EditorShellTestAccess::InstallFramePresentation(shell, acceptedFrame);
  window.beginFrame();
  window.endFrame();
  window.pollIdleGpu();
  EXPECT_EQ(window.presentedDocumentWakeSerialForTesting(), owedWakeSerial + 1u);
  ASSERT_TRUE(EditorShellTestAccess::ForegroundPresentationAcknowledged(shell));
  window.beginFrame();
  window.endFrame();
  EXPECT_EQ(window.presentedDocumentWakeSerialForTesting(), owedWakeSerial + 1u);
  window.beginFrame();
  EditorShellTestAccess::RenderSidebars(shell);
  EditorShellTestAccess::AdvanceFontPreviewGeneration(shell);
  window.endFrame();
  EXPECT_GT(EditorShellTestAccess::RenderedLayerThumbnailCount(shell), layerRendersBefore);
  EXPECT_GT(EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell), previewRequestsBefore);
}

TEST(EditorShellTest, SettledEmptyDocumentDoesNotBlockFontPreviews) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "WGPU hidden editor window is unavailable on this host";
  }
  EditorShell shell(
      window,
      OptionsWithSource(R"(<svg xmlns="http://www.w3.org/2000/svg" width="0" height="0"/>)"));
  ASSERT_TRUE(shell.valid());
  RenderCoordinator& coordinator = EditorShellTestAccess::Coordinator(shell);
  ASSERT_EQ(coordinator.framePresentation(), nullptr);
  ASSERT_TRUE(EditorShellTestAccess::ForegroundPresentationAcknowledged(shell));

  const std::size_t requestedBefore = EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell);
  EditorShellTestAccess::RequestFontPreviews(shell, {"Bebas Neue"});
  EditorShellTestAccess::AdvanceFontPreviewGeneration(shell);
  EXPECT_GT(EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell), requestedBefore);
}

TEST(EditorShellTest, InputFramesLeaveActiveFontPreviewRunning) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "WGPU hidden editor window is unavailable on this host";
  }
  EditorShell shell(
      window,
      OptionsWithSource(R"(<svg xmlns="http://www.w3.org/2000/svg" width="0" height="0"/>)"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::DropBackgroundFontPreviews(shell);
  RunShellFrame(window, shell);
  auto& worker = EditorShellTestAccess::Coordinator(shell).renderWorker();
  // The delay only holds the preview on the worker across the input frame; nothing asserts on it.
  worker.setSampleThumbnailRenderDelayForTesting(std::chrono::seconds(2));
  EditorShellTestAccess::PrepareSingleFontPreviewRequest(shell, "Bebas Neue");
  EditorShellTestAccess::AdvanceVisiblePreviews(shell);
  const bool started = tests::WaitUntil([&] { return worker.sampleThumbnailRenderStats().active; });
  worker.setSampleThumbnailRenderDelayForTesting(std::chrono::milliseconds(0));
  ASSERT_THAT(started, testing::IsTrue())
      << "stats=" << testing::PrintToString(worker.sampleThumbnailRenderStats());
  const std::uint64_t cancelledBefore = worker.sampleThumbnailRenderStats().cancelled;

  // Only the preview step runs inside the input frame, so no foreground render can preempt the
  // preview and stand in for the guard.
  ImGui::GetIO().AddMousePosEvent(2.0f, 2.0f);
  window.beginFrame();
  ASSERT_THAT(window.inputEventsConsumedThisFrame(), testing::IsTrue());
  EditorShellTestAccess::AdvanceVisiblePreviews(shell);
  window.endFrame();

  const bool finished =
      tests::WaitUntil([&] { return !worker.sampleThumbnailRenderStats().active; });
  ASSERT_THAT(finished, testing::IsTrue());
  EXPECT_THAT(worker.sampleThumbnailRenderStats(),
              testing::Field("cancelled", &SampleThumbnailRenderStats::cancelled, cancelledBefore))
      << "the sample picker's input guard must not reach format-bar font previews";
  FormatBarFontPreview preview;
  for (const tests::HangGuard guard; guard.active() && !preview.available();) {
    EditorShellTestAccess::AdvanceVisiblePreviews(shell);
    preview = EditorShellTestAccess::FontPreviewForFamily(shell, "Bebas Neue");
    if (!preview.available()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }
  EXPECT_THAT(preview.available(), testing::IsTrue());
}

TEST(EditorShellTest, SidebarPresentationWakeTracksOnlyRenderableRasterDemand) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Sidebar presentation wake policy",
      .initialWidth = 844,
      .initialHeight = 390,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "WGPU hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::SetForegroundPresentationObligation(
      shell, {.documentGeneration = 91, .frameVersion = 7, .captureId = 3});
  EditorShellTestAccess::SetSidebarSnapshotRefreshPending(shell, true);

  const EditorAdaptiveUiLayout compact = ComputeEditorAdaptiveUiLayout({
      .windowWidth = 844.0f,
      .windowHeight = 390.0f,
      .preferTouch = true,
  });
  ASSERT_TRUE(compact.compactTouch());
  EditorShellTestAccess::SetAdaptiveUiLayout(shell, compact);
  EditorShellTestAccess::SetCompactPanelVisible(shell, true);
  window.beginFrame();
  EditorShellTestAccess::RenderSidebars(shell);
  EXPECT_FALSE(window.hasPendingPresentedDocumentWakeForTesting())
      << "compact swatches never consume raster thumbnails and must not arm their wake";
  window.endFrame();

  EditorShellTestAccess::SetAdaptiveUiLayout(shell, ComputeEditorAdaptiveUiLayout({
                                                        .windowWidth = 1600.0f,
                                                        .windowHeight = 900.0f,
                                                        .preferTouch = false,
                                                    }));
  EditorShellTestAccess::SetCompactPanelVisible(shell, false);
  EditorShellTestAccess::SetSidebarSnapshotRefreshPending(shell, false);
  window.beginFrame();
  EditorShellTestAccess::RenderSidebars(shell);
  EXPECT_TRUE(window.hasPendingPresentedDocumentWakeForTesting())
      << "a non-sample first load with stale rows must arm one wake without font demand";
  window.endFrame();
}

TEST(EditorShellTest, NewShellInvalidatesPriorProducerPresentationAck) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Reused-window presentation producer",
      .initialWidth = 1600,
      .initialHeight = 900,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "WGPU hidden editor window is unavailable on this host";
  }
  std::uint64_t completedSerial = std::numeric_limits<std::uint64_t>::max();
  window.setPresentationCompletionProbeForTesting([&] { return completedSerial; });

  gui::EditorWindow::PresentedDocumentFrameIdentity firstIdentity;
  std::uint64_t previousProducerSerial = 0;
  // INVARIANT: Freeze the debounce so a slow host cannot replace the capture identity while
  // the comparison runs. A HiDPI commit would create a different capture.
  {
    EditorShell first(window, OptionsWithSource(kInitialSvg));
    ASSERT_TRUE(first.valid());
    RenderCoordinatorTestAccess::useFakeSchedulingClock(EditorShellTestAccess::Coordinator(first));
    bool acknowledged = false;
    for (int attempt = 0; attempt < 200; ++attempt) {
      first.prepareFrame();
      RunShellFrame(window, first);
      const auto frame = EditorShellTestAccess::Coordinator(first).framePresentation();
      const auto presented = window.lastFullyPresentedDocumentFrame();
      if (frame != nullptr && frame->identity().captureId > 0 && presented.has_value() &&
          *presented == gui::EditorWindow::PresentedDocumentFrameIdentity{
                            .documentGeneration = frame->identity().documentGeneration,
                            .frameVersion = frame->identity().version,
                            .captureId = frame->identity().captureId}) {
        firstIdentity = *presented;
        acknowledged = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(acknowledged);
    ASSERT_GT(firstIdentity.captureId, 0u);

    completedSerial = 0;
    for (int frame = 0; frame < 3; ++frame) {
      RunShellFrame(window, first);
    }
    ASSERT_EQ(window.lastFullyPresentedDocumentFrame(), firstIdentity);
    previousProducerSerial = window.geodeFramebufferDevice()->runtimeDevice().lastSubmittedSerial();
  }

  EditorShell second(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(second.valid());
  RenderCoordinatorTestAccess::useFakeSchedulingClock(EditorShellTestAccess::Coordinator(second));
  EXPECT_FALSE(window.lastFullyPresentedDocumentFrame().has_value());
  const std::size_t layerRendersBefore = EditorShellTestAccess::RenderedLayerThumbnailCount(second);

  bool adopted = false;
  for (int attempt = 0; attempt < 200; ++attempt) {
    second.prepareFrame();
    RunShellFrame(window, second);
    if (EditorShellTestAccess::DisplayedDocVersion(second) ==
            EditorShellTestAccess::App(second).document().currentFrameVersion() &&
        EditorShellTestAccess::Coordinator(second).framePresentation() != nullptr) {
      adopted = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ASSERT_TRUE(adopted);
  const auto secondIdentity = EditorShellTestAccess::ForegroundPresentationObligation(second);
  ASSERT_TRUE(secondIdentity.has_value());
  ASSERT_EQ(*secondIdentity, firstIdentity);
  EXPECT_EQ(EditorShellTestAccess::RenderedLayerThumbnailCount(second), layerRendersBefore);
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(second.renderWorkerForReplay()));

  EditorShellTestAccess::PrepareSingleFontPreviewRequest(second, "Bebas Neue");
  ASSERT_EQ(EditorShellTestAccess::PendingFontPreviewCount(second), 1u);
  const std::size_t previewRequestsBefore =
      EditorShellTestAccess::RequestedAuxiliaryPreviewCount(second);

  window.beginFrame();
  EditorShellTestAccess::AdvanceFontPreviewGeneration(second);
  EditorShellTestAccess::RenderSidebars(second);
  window.endFrame();
  EXPECT_FALSE(EditorShellTestAccess::ForegroundPresentationAcknowledged(second));
  EXPECT_EQ(EditorShellTestAccess::RenderedLayerThumbnailCount(second), layerRendersBefore);
  EXPECT_EQ(EditorShellTestAccess::RequestedAuxiliaryPreviewCount(second), previewRequestsBefore);
  EXPECT_EQ(EditorShellTestAccess::PendingFontPreviewCount(second), 1u);

  completedSerial = previousProducerSerial;
  window.pollIdleGpu();
  EXPECT_THAT(EditorShellTestAccess::ForegroundPresentationAcknowledged(second), testing::IsFalse())
      << "old producer completions cannot acknowledge a reused document/capture token";
  window.beginFrame();
  window.endFrame();
  EXPECT_THAT(EditorShellTestAccess::ForegroundPresentationAcknowledged(second), testing::IsFalse())
      << "the new producer's accepted frame is still waiting for GPU completion";
  completedSerial = std::numeric_limits<std::uint64_t>::max();
  window.pollIdleGpu();
  EXPECT_THAT(EditorShellTestAccess::ForegroundPresentationAcknowledged(second), testing::IsTrue());
}

/// Drives one shell whose only artwork is `#target`, a magenta rectangle, and compares the
/// presented document area with the same document before the rectangle was ever visible, or with
/// that page and the rectangle drawn at its place.
class EditorShellEmptyFrameTest : public testing::Test {
protected:
  static constexpr std::string_view kNoRendering = R"(display="none")";
  static constexpr std::string_view kVisible = R"(class="shown")";

  void TearDown() override {
    // INVARIANT: Destroy the shell before the next test borrows the shared hidden window.
    shell_.reset();
  }

  void open(std::string_view source) {
    window_ = &AcquireReusableHiddenWindow({
        .width = 800,
        .height = 600,
        .contentScale = kTestContentScale,
        .forceOffscreenRenderTarget = true,
        .enableFramebufferReadback = true,
    });
    if (!window_->valid()) {
      GTEST_SKIP() << "Framebuffer readback is unavailable on this host";
    }
    shell_ = std::make_unique<EditorShell>(*window_, OptionsWithSource(source));
    ASSERT_TRUE(shell_->valid());
    RenderCoordinatorTestAccess::useFakeSchedulingClock(coordinator());
    // INVARIANT: Only the document may use the render worker, so every counted render is its own.
    EditorShellTestAccess::DropBackgroundFontPreviews(*shell_);
    EditorShellTestAccess::SetSourcePaneVisible(*shell_, true);
    settle();
  }

  /// Opens the document without visible artwork, records it, then shows the rectangle.
  /// @param targetBody Ends the rectangle's start tag, which may get more attributes.
  /// @param beforeTarget Goes before the rectangle, such as the start tag of a group.
  /// @param opacity Opacity that these attributes and groups give the rectangle.
  void openThenShow(std::string_view targetBody = "/>", std::string_view beforeTarget = "",
                    double opacity = 1.0) {
    open(std::format(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80">
  <clipPath id="away"><rect x="100" y="60" width="10" height="10"/></clipPath>
  <filter id="shift"><feOffset dx="0" dy="0"/></filter>
  {}<rect id="target" x="10" y="12" width="40" height="24" fill="#ff00ff" {}{}
</svg>
)svg",
                     beforeTarget, kNoRendering, targetBody));
    if (IsSkipped() || HasFatalFailure()) {
      return;
    }
    // The source edits below may outline the rectangle, so only its inside has a known color.
    const Box2d inside = Box2d::FromXYWH(14.0, 16.0, 32.0, 16.0);
    blankFrame_ = CaptureShellFrame(*window_, *shell_);
    blank_ = crop(blankFrame_, canvas_);
    ASSERT_FALSE(blank_.empty());
    replaceSource(kNoRendering, kVisible);
    settle();
    const svg::RendererBitmap shownFrame = CaptureShellFrame(*window_, *shell_);
    shown_ = crop(shownFrame, canvas_);
    tests::CompareBitmapToBitmap(crop(shownFrame, inside),
                                 paintedWithTarget(crop(blankFrame_, inside), opacity),
                                 "rectangle_is_shown", tests::PixelmatchIdentityParams());
  }

  RenderCoordinator& coordinator() { return EditorShellTestAccess::Coordinator(*shell_); }
  EditorApp& app() { return EditorShellTestAccess::App(*shell_); }

  void settle() {
    RunIdleFramesToQuiescence(*window_, *shell_, 5);
    RenderCoordinatorTestAccess::makeCanvasCommitDue(coordinator());
    RenderCoordinatorTestAccess::makeRasterViewportSettled(coordinator());
    RunIdleFramesToQuiescence(*window_, *shell_, 5);
  }

  /// Replaces text through the source pane, as typing does, and waits for the document to change.
  void replaceSource(std::string_view from, std::string_view to) {
    SCOPED_TRACE(from);
    TextEditor& source = EditorShellTestAccess::Source(*shell_);
    source.resetTextChanged();
    const std::size_t begin = source.getText().find(from);
    ASSERT_NE(begin, std::string::npos);
    source.setSelection(source.getCoordinatesAtByteOffset(begin),
                        source.getCoordinatesAtByteOffset(begin + from.size()));
    const std::uint64_t versionBefore = app().document().currentFrameVersion();
    source.insertText(to);
    for (const tests::HangGuard guard;
         guard.active() && app().document().currentFrameVersion() == versionBefore;) {
      RunShellFrame(*window_, *shell_);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_NE(app().document().currentFrameVersion(), versionBefore);
  }

  /// Cuts a document area out of a captured frame, at the current view.
  svg::RendererBitmap crop(const svg::RendererBitmap& framebuffer, const Box2d& documentRect) {
    return CropDocumentRect(framebuffer, shell_->viewportForReadback(), window_->displayScale(),
                            documentRect);
  }

  /// Captures the next frame's document area.
  svg::RendererBitmap documentPixels() {
    return crop(CaptureShellFrame(*window_, *shell_), canvas_);
  }

  /// Returns the opaque picture \p page after the rectangle's color was painted over all of it.
  static svg::RendererBitmap paintedWithTarget(svg::RendererBitmap page, double opacity) {
    constexpr std::array<double, 4> kMagenta = {255.0, 0.0, 255.0, 255.0};
    for (std::size_t i = 0; i < page.pixels.size(); ++i) {
      page.pixels[i] = static_cast<std::uint8_t>(
          std::lround(std::lerp(static_cast<double>(page.pixels[i]), kMagenta[i % 4], opacity)));
    }
    return page;
  }

  void expectCurrentVersionPresented() {
    EXPECT_EQ(EditorShellTestAccess::DisplayedDocVersion(*shell_),
              app().document().currentFrameVersion());
  }

  /// The presented frame is final: no result counted as a failure, and no later render follows.
  void expectNoRetries() {
    EXPECT_EQ(coordinator().nothingToPresentResultTotalForDiagnostics(), 0u);
    EXPECT_THAT(coordinator().nextNothingToPresentRetryWakeSeconds(), testing::Eq(std::nullopt));
    int posted = 0;
    const auto countPosts = [&] {
      for (int frame = 0; frame < 3; ++frame) {
        RunIdleFramesToQuiescence(*window_, *shell_, 0);
        posted += EditorShellTestAccess::RenderRequestsPosted(*shell_);
      }
    };
    for (const std::chrono::milliseconds delay : NothingToPresentRetry::kRetryDelays) {
      RenderCoordinatorTestAccess::advanceFakeSchedulingClock(delay);
      countPosts();
    }
    EXPECT_EQ(posted, 0) << "a settled document must not be rendered again";
  }

  gui::EditorWindow* window_ = nullptr;
  std::unique_ptr<EditorShell> shell_;
  const Box2d canvas_ = Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0);
  svg::RendererBitmap blankFrame_;  //!< Whole frame without artwork.
  svg::RendererBitmap blank_;       //!< Document area without artwork: the page background alone.
  svg::RendererBitmap shown_;       //!< Document area with the rectangle.
};

/// A source edit that hides the rectangle. The views always refer to string literals.
struct HidingEdit {
  std::string_view name;
  std::string_view from;
  std::string_view to;

  friend std::ostream& operator<<(std::ostream& os, const HidingEdit& edit) {
    return os << edit.name;
  }
};

class EditorShellHidingEditTest : public EditorShellEmptyFrameTest,
                                  public testing::WithParamInterface<HidingEdit> {};

TEST_P(EditorShellHidingEditTest, ClearsTheOldFrameAndRestoresIt) {
  openThenShow();
  if (IsSkipped() || HasFatalFailure()) {
    return;
  }
  ASSERT_NO_FATAL_FAILURE(replaceSource(GetParam().from, GetParam().to));
  settle();
  tests::CompareBitmapToBitmap(documentPixels(), blank_, "hidden",
                               tests::PixelmatchIdentityParams());
  expectCurrentVersionPresented();
  expectNoRetries();

  ASSERT_NO_FATAL_FAILURE(replaceSource(GetParam().to, GetParam().from));
  settle();
  tests::CompareBitmapToBitmap(documentPixels(), shown_, "restored",
                               tests::PixelmatchIdentityParams());
  expectCurrentVersionPresented();
}

constexpr std::string_view kShownTarget =
    R"(<rect id="target" x="10" y="12" width="40" height="24" fill="#ff00ff" class="shown"/>)";

constexpr HidingEdit kHidingEdits[] = {
    {"MoveLeft", R"(x="10" y="12")", R"(x="-500" y="12")"},
    {"MoveRight", R"(x="10" y="12")", R"(x="5000" y="12")"},
    {"MoveUp", R"(x="10" y="12")", R"(x="10" y="-500")"},
    {"MoveDown", R"(x="10" y="12")", R"(x="10" y="5000")"},
    {"DisplayNone", R"(class="shown")", R"(display="none")"},
    {"Opacity", R"(class="shown")", R"(opacity="0")"},
    {"Visibility", R"(class="shown")", R"(visibility="hidden")"},
    {"ClippedAway", R"(class="shown")", R"attr(clip-path="url(#away)")attr"},
    {"DeleteLastElement", kShownTarget, "<!-- -->"},
    {"ZeroSizeViewBox", R"(height="80">)", R"(height="80" viewBox="0 0 0 0">)"},
};

INSTANTIATE_TEST_SUITE_P(Edits, EditorShellHidingEditTest, testing::ValuesIn(kHidingEdits),
                         [](const testing::TestParamInfo<HidingEdit>& testInfo) {
                           return std::string(testInfo.param.name);
                         });

TEST_F(EditorShellEmptyFrameTest, DocumentWithoutElementsPresentsItsPage) {
  open("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"120\" height=\"80\">\n</svg>\n");
  if (IsSkipped() || HasFatalFailure()) {
    return;
  }
  ASSERT_NE(coordinator().framePresentation(), nullptr);
  const svg::RendererBitmap empty = documentPixels();
  expectNoRetries();

  ASSERT_NO_FATAL_FAILURE(replaceSource(
      "\n</svg>", "\n<rect width=\"120\" height=\"80\" fill=\"red\" display=\"none\"/></svg>"));
  settle();
  tests::CompareBitmapToBitmap(documentPixels(), empty, "undisplayed_element",
                               tests::PixelmatchIdentityParams());
  expectCurrentVersionPresented();
}

/// Ordinary artwork outside the canvas. Drawn before a layer, it leaves the compositor without any
/// tile to draw once the layer is outside too. The root element alone would get a transparent tile.
constexpr std::string_view kArtworkOutside = R"(<rect x="-900" width="10" height="10"/>)";

/// How the rectangle is painted: alone, or in a compositor layer of its own. The views always refer
/// to string literals.
struct TargetLayer {
  std::string_view name;
  std::string_view targetBody = "/>";
  std::string_view beforeTarget = "";
  double opacity = 1.0;

  friend std::ostream& operator<<(std::ostream& os, const TargetLayer& layer) {
    return os << layer.name;
  }
};

class EditorShellLayeredEmptyFrameTest : public EditorShellEmptyFrameTest,
                                         public testing::WithParamInterface<TargetLayer> {
protected:
  void openThenShowLayer() {
    openThenShow(GetParam().targetBody, GetParam().beforeTarget, GetParam().opacity);
  }
};

// With opacity 0.6 the exact blend of two 8-bit colors is never halfway between two values, so its
// rounding is certain.
constexpr TargetLayer kTargetLayers[] = {
    {"NoLayer"},
    {"Opacity", R"(opacity="0.6"/>)", kArtworkOutside, 0.6},
    {"Filter", R"attr(filter="url(#shift)"/>)attr", kArtworkOutside},
    {"IsolatedGroup", "/></g>",
     R"(<rect x="-900" width="10" height="10"/><g style="isolation: isolate">)"},
    // The layer is the only drawn content.
    {"OnlyAnOpacityGroup", "/></g>", R"(<g opacity="0.6">)", 0.6},
};

INSTANTIATE_TEST_SUITE_P(Layers, EditorShellLayeredEmptyFrameTest, testing::ValuesIn(kTargetLayers),
                         [](const testing::TestParamInfo<TargetLayer>& testInfo) {
                           return std::string(testInfo.param.name);
                         });

TEST_P(EditorShellLayeredEmptyFrameTest, MoveOffTheCanvasClearsTheOldFrame) {
  openThenShowLayer();
  if (IsSkipped() || HasFatalFailure()) {
    return;
  }
  ASSERT_NO_FATAL_FAILURE(replaceSource(R"(x="10" y="12")", R"(x="5000" y="12")"));
  settle();
  tests::CompareBitmapToBitmap(documentPixels(), blank_, "moved_away",
                               tests::PixelmatchIdentityParams());
  expectCurrentVersionPresented();
  expectNoRetries();

  ASSERT_NO_FATAL_FAILURE(replaceSource(R"(x="5000" y="12")", R"(x="10" y="12")"));
  settle();
  tests::CompareBitmapToBitmap(documentPixels(), shown_, "moved_back",
                               tests::PixelmatchIdentityParams());
  expectCurrentVersionPresented();
}

TEST_F(EditorShellEmptyFrameTest, DeletingTheLastChildOfASelectedGroupClearsTheOldFrame) {
  openThenShow("/></g>", std::format(R"({}<g id="group">)", kArtworkOutside));
  if (IsSkipped() || HasFatalFailure()) {
    return;
  }
  app().setSelection(app().document().document().querySelector("#group").value());
  settle();
  ASSERT_NO_FATAL_FAILURE(replaceSource(kShownTarget, "<!-- -->"));
  settle();
  tests::CompareBitmapToBitmap(documentPixels(), blank_, "group_without_children",
                               tests::PixelmatchIdentityParams());
  expectCurrentVersionPresented();
  expectNoRetries();
}

TEST_P(EditorShellLayeredEmptyFrameTest, ZoomedViewWithoutArtworkPresentsItsPage) {
  openThenShowLayer();
  if (IsSkipped() || HasFatalFailure()) {
    return;
  }
  ViewportState view = shell_->viewportForReadback();
  view.zoom = 30.0;
  view.panDocPoint = Vector2d(90.0, 60.0);
  view.panScreenPoint = view.paneOrigin + view.paneSize * 0.5;
  shell_->overrideViewportForReplay(view);
  settle();
  ASSERT_TRUE(shell_->viewportForReadback().rasterViewport().viewportBounded);
  const auto visiblePixels = [&] {
    return crop(CaptureShellFrame(*window_, *shell_), Box2d::FromXYWH(89.0, 59.0, 2.0, 2.0));
  };
  const svg::RendererBitmap page = visiblePixels();
  ASSERT_FALSE(page.empty());
  expectNoRetries();

  ASSERT_NO_FATAL_FAILURE(replaceSource(R"(x="10" y="12")", R"(x="70" y="50")"));
  settle();
  tests::CompareBitmapToBitmap(visiblePixels(), paintedWithTarget(page, GetParam().opacity),
                               "artwork_entered_the_view", tests::PixelmatchIdentityParams());

  ASSERT_NO_FATAL_FAILURE(replaceSource(R"(x="70" y="50")", R"(x="10" y="12")"));
  settle();
  tests::CompareBitmapToBitmap(visiblePixels(), page, "artwork_left_the_view",
                               tests::PixelmatchIdentityParams());
  expectNoRetries();
}

TEST_F(EditorShellEmptyFrameTest, FailedRenderKeepsTheOldFrameAndRetries) {
  openThenShow();
  if (IsSkipped() || HasFatalFailure()) {
    return;
  }
  RenderWorker& worker = coordinator().renderWorker();
  worker.setWithholdCompositorTilesForTesting(true);
  ASSERT_NO_FATAL_FAILURE(replaceSource(R"(x="10" y="12")", R"(x="5000" y="12")"));
  settle();
  tests::CompareBitmapToBitmap(documentPixels(), shown_, "failed_render_keeps_frame",
                               tests::PixelmatchIdentityParams());
  const std::uint64_t failures = coordinator().nothingToPresentResultTotalForDiagnostics();
  EXPECT_GE(failures, 1u);
  EXPECT_THAT(coordinator().nextNothingToPresentRetryWakeSeconds(), testing::Optional(testing::_));

  worker.setWithholdCompositorTilesForTesting(false);
  RenderCoordinatorTestAccess::advanceFakeSchedulingClock(NothingToPresentRetry::kRetryDelays[0]);
  RunIdleFramesToQuiescence(*window_, *shell_, 3);
  EXPECT_EQ(coordinator().nothingToPresentResultTotalForDiagnostics(), failures);
  tests::CompareBitmapToBitmap(documentPixels(), blank_, "retry_presents_empty_frame",
                               tests::PixelmatchIdentityParams());
  expectCurrentVersionPresented();

  worker.setWithholdCompositorTilesForTesting(true);
  ASSERT_NO_FATAL_FAILURE(replaceSource(R"(x="5000" y="12")", R"(x="10" y="12")"));
  settle();
  EXPECT_GT(coordinator().nothingToPresentResultTotalForDiagnostics(), failures);
  EXPECT_THAT(coordinator().nextNothingToPresentRetryWakeSeconds(), testing::Optional(testing::_));
  worker.setWithholdCompositorTilesForTesting(false);
  RenderCoordinatorTestAccess::advanceFakeSchedulingClock(NothingToPresentRetry::kRetryDelays[0]);
  RunIdleFramesToQuiescence(*window_, *shell_, 3);
  tests::CompareBitmapToBitmap(documentPixels(), shown_, "retry_presents_artwork",
                               tests::PixelmatchIdentityParams());
  expectCurrentVersionPresented();
}

TEST_F(EditorShellEmptyFrameTest, DragOffTheCanvasAndBackFollowsThePointer) {
  openThenShow();
  if (IsSkipped() || HasFatalFailure()) {
    return;
  }
  const ViewportState viewport = shell_->viewportForReadback();
  const auto pointerFrame = [&](const Vector2d& documentPoint, bool down) {
    gui::EditorWindowInputOverride input{.mousePosition = viewport.documentToScreen(documentPoint)};
    input.mouseDown[0] = down;
    ExpectPresentationSlot(*window_);
    window_->beginFrameWithInput(input);
    shell_->runFrame();
    window_->endFrame();
    const tests::HangGuard guard;
    ASSERT_TRUE(coordinator().renderWorker().waitUntilNoRenderInFlightForTesting(guard.deadline()));
  };
  const auto dragTo = [&](const Vector2d& documentPoint) {
    for (int frame = 0; frame < 4; ++frame) {
      ASSERT_NO_FATAL_FAILURE(pointerFrame(documentPoint, true));
    }
  };
  // INVARIANT: The selection outline and the size chip are drawn over the document while dragging,
  // so held poses compare a strip inside the rectangle's top edge that neither covers.
  const auto rectangleStrip = [&](const svg::RendererBitmap& framebuffer) {
    return CropDocumentRect(framebuffer, viewport, window_->displayScale(),
                            Box2d::FromXYWH(14.0, 13.0, 20.0, 2.0));
  };
  const auto heldCapture = [&](const Vector2d& documentPoint) {
    gui::EditorWindowInputOverride input{.mousePosition = viewport.documentToScreen(documentPoint)};
    input.mouseDown[0] = true;
    ExpectPresentationSlot(*window_);
    window_->beginFrameWithInput(input);
    shell_->runFrame();
    return window_->endFrameAndReadPixels();
  };
  const svg::RendererBitmap shownStrip = rectangleStrip(CaptureShellFrame(*window_, *shell_));

  constexpr Vector2d kGrab(40.0, 24.0);
  constexpr Vector2d kAway(40.0, 124.0);
  ASSERT_NO_FATAL_FAILURE(pointerFrame(kGrab, false));
  ASSERT_NO_FATAL_FAILURE(pointerFrame(kGrab, true));
  ASSERT_NO_FATAL_FAILURE(dragTo(Vector2d(40.0, 60.0)));
  ASSERT_TRUE(EditorShellTestAccess::SelectToolIsDragging(*shell_));
  ASSERT_NO_FATAL_FAILURE(dragTo(kAway));
  tests::CompareBitmapToBitmap(rectangleStrip(heldCapture(kAway)), rectangleStrip(blankFrame_),
                               "held_off_canvas", tests::PixelmatchIdentityParams());
  ASSERT_NO_FATAL_FAILURE(dragTo(kGrab));
  tests::CompareBitmapToBitmap(rectangleStrip(heldCapture(kGrab)), shownStrip, "held_on_canvas",
                               tests::PixelmatchIdentityParams());
  ASSERT_NO_FATAL_FAILURE(dragTo(kAway));
  ASSERT_NO_FATAL_FAILURE(pointerFrame(kAway, false));
  settle();
  tests::CompareBitmapToBitmap(documentPixels(), blank_, "released_off_canvas",
                               tests::PixelmatchIdentityParams());
  expectCurrentVersionPresented();

  app().clearSelection();
  settle();
  tests::CompareBitmapToBitmap(documentPixels(), blank_, "deselected_off_canvas",
                               tests::PixelmatchIdentityParams());
  expectCurrentVersionPresented();
  expectNoRetries();
}

TEST_F(EditorShellEmptyFrameTest, AnimationThatLeavesAndReturnsPresentsEachPose) {
  openThenShow(
      R"(><animate attributeName="x" values="10;5000;10" dur="3s" calcMode="discrete"/></rect>)");
  if (IsSkipped() || HasFatalFailure()) {
    return;
  }
  EditorShellTestAccess::SetAnimationPreview(*shell_, true);
  settle();
  const auto seek = [&](double seconds) {
    EditorShellTestAccess::SeekPausedPreview(*shell_, seconds);
    for (const tests::HangGuard guard;
         guard.active() && app().document().document().currentTime() != seconds;) {
      RunIdleFramesToQuiescence(*window_, *shell_, 0);
    }
    ASSERT_DOUBLE_EQ(app().document().document().currentTime(), seconds);
    settle();
  };
  ASSERT_NO_FATAL_FAILURE(seek(0.5));
  tests::CompareBitmapToBitmap(documentPixels(), shown_, "animated_on_canvas",
                               tests::PixelmatchIdentityParams());
  ASSERT_NO_FATAL_FAILURE(seek(1.5));
  tests::CompareBitmapToBitmap(documentPixels(), blank_, "animated_away",
                               tests::PixelmatchIdentityParams());
  expectCurrentVersionPresented();
  ASSERT_NO_FATAL_FAILURE(seek(2.5));
  tests::CompareBitmapToBitmap(documentPixels(), shown_, "animated_back",
                               tests::PixelmatchIdentityParams());
  expectCurrentVersionPresented();
  EXPECT_EQ(coordinator().nothingToPresentResultTotalForDiagnostics(), 0u);
}

TEST(EditorShellTest, NothingToPresentRetriesPostFromIdleFrames) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  ExpectTestWindowScale(window, Vector2i(640, 480), kTestContentScale);
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  RenderCoordinator& coordinator = EditorShellTestAccess::Coordinator(shell);
  RenderCoordinatorTestAccess::useFakeSchedulingClock(coordinator);
  coordinator.renderWorker().setWithholdCompositorTilesForTesting(true);
  // INVARIANT: Remove startup font jobs so unrelated previews cannot consume the worker
  // between this test's posted renders.
  EditorShellTestAccess::DropBackgroundFontPreviews(shell);
  const std::size_t previewRequestsBefore =
      EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell);

  const auto runIdleFrames = [&](int frames) {
    RunIdleFramesToQuiescence(window, shell, frames);
    return coordinator.nothingToPresentResultTotalForDiagnostics();
  };

  std::ignore = runIdleFrames(30);
  RenderCoordinatorTestAccess::makeCanvasCommitDue(coordinator);
  RenderCoordinatorTestAccess::makeRasterViewportSettled(coordinator);
  const std::uint64_t settled = runIdleFrames(10);
  const std::uint64_t retryVersion =
      EditorShellTestAccess::App(shell).document().currentFrameVersion();
  const Vector2i retryCanvas = EditorShellTestAccess::App(shell).document().document().canvasSize();
  ASSERT_GE(settled, 1u) << "the editor's first render must have produced nothing to present";
  EXPECT_EQ(runIdleFrames(10), settled) << "no retry before its delay has passed";

  std::uint64_t expected = settled;
  for (const std::chrono::milliseconds delay : NothingToPresentRetry::kRetryDelays) {
    RenderCoordinatorTestAccess::advanceFakeSchedulingClock(delay);
    ++expected;
    EXPECT_EQ(runIdleFrames(10), expected)
        << "the retry due after " << delay.count() << " ms must post from an idle frame; "
        << RenderCoordinatorTestAccess::overviewScheduleState(
               coordinator, EditorShellTestAccess::App(shell), shell.viewportForReadback());
    EXPECT_THAT(EditorShellTestAccess::App(shell).document().currentFrameVersion(),
                testing::Eq(retryVersion));
    EXPECT_THAT(EditorShellTestAccess::App(shell).document().document().canvasSize(),
                testing::Eq(retryCanvas));
  }
  RenderCoordinatorTestAccess::advanceFakeSchedulingClock(std::chrono::minutes(1));
  EXPECT_EQ(runIdleFrames(10), expected) << "after the last retry, idle frames post nothing";
  EXPECT_EQ(coordinator.nextNothingToPresentRetryWakeSeconds(), std::nullopt);
  EXPECT_EQ(EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell), previewRequestsBefore)
      << "no preview work may share the render worker with the retries";
}

TEST(EditorShellTest, DueNothingToPresentRetryWaitsForTheSamplePickerWithoutWaking) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  RenderCoordinator& coordinator = EditorShellTestAccess::Coordinator(shell);
  RenderCoordinatorTestAccess::useFakeSchedulingClock(coordinator);
  coordinator.renderWorker().setWithholdCompositorTilesForTesting(true);
  EditorShellTestAccess::DropBackgroundFontPreviews(shell);
  const auto runIdleFrames = [&](int frames) {
    RunIdleFramesToQuiescence(window, shell, frames);
    return coordinator.nothingToPresentResultTotalForDiagnostics();
  };
  const std::uint64_t settled = runIdleFrames(30);
  ASSERT_GE(settled, 1u);

  EditorShellTestAccess::SetShowSamplePicker(shell, true);
  RenderCoordinatorTestAccess::advanceFakeSchedulingClock(
      NothingToPresentRetry::kRetryDelays.front());
  EXPECT_EQ(runIdleFrames(10), settled) << "the picker covers the canvas, so nothing renders";
  EXPECT_EQ(coordinator.nextNothingToPresentRetryWakeSeconds(), std::nullopt)
      << "a due retry that cannot post must not keep the idle loop awake";

  EditorShellTestAccess::SetShowSamplePicker(shell, false);
  EXPECT_EQ(runIdleFrames(10), settled + 1) << "the due retry posts once the picker closes";
}

TEST(EditorShellTest, SessionUiReusesUnchangedGlyphsAndGeometry) {
  auto window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  RunShellFrame(window, shell);
  window.beginFrame();
  auto& list = *ImGui::GetForegroundDrawList();
  const auto first = list.IdxBuffer.Size;
  list.AddText(ImVec2(40, 60), IM_COL32_WHITE, "SVG  100%  Recording");
  list.AddRectFilled(ImVec2(40, 90), ImVec2(240, 120), IM_COL32_WHITE, 4);
  const Box2d crop = Box2d::FromXYWH(0, 0, 300, 160);
  const auto expected = CaptureSessionUiShapes(list, first, crop, {});
  ASSERT_FALSE(expected.empty());
  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < 100; ++i) {
    ASSERT_EQ(CaptureSessionUiShapes(list, first, crop, {}), expected);
  }
  const auto before = std::chrono::steady_clock::now();
  SessionUiShapeCache cache;
  for (int i = 0; i < 100; ++i) {
    ASSERT_EQ(cache.capture(list, first, crop, {}), expected);
  }
  const auto after = std::chrono::steady_clock::now();
  RecordProperty("uncached_ui_us",
                 std::chrono::duration_cast<std::chrono::microseconds>(before - start).count());
  RecordProperty("cached_ui_us",
                 std::chrono::duration_cast<std::chrono::microseconds>(after - before).count());
  list.AddCircleFilled(ImVec2(20, 20), 8, IM_COL32_WHITE);
  EXPECT_NE(cache.capture(list, first, crop, {}), expected);
  window.endFrame();
}

// INVARIANT: The Firefox screenshot consumer needs each seek to present before readback.
TEST(EditorShellTest, DISABLED_ComparePreviewScreenshots) {
  const char* fixture = std::getenv("DONNER_PREVIEW_SVG");
  const char* directory = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR");
  ASSERT_NE(fixture, nullptr);
  ASSERT_NE(directory, nullptr);
  const std::filesystem::path output(directory);
  std::ifstream samples(output / "samples.txt");
  std::ofstream report(output / "comparison.tsv");
  report << "index\tseconds\tdifferent_pixels\n";
  int width = 0, height = 0;
  ASSERT_TRUE(samples >> width >> height);
  ASSERT_GT(width, 0);
  ASSERT_GT(height, 0);
  gui::EditorWindow window(TestWindowOptions({.title = "SVG preview comparison",
                                              .initialWidth = width + 640,
                                              .initialHeight = height + 160,
                                              .forceOffscreenRenderTarget = true,
                                              .enableFramebufferReadback = true},
                                             1.0));
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(ReadTextFile(fixture)));
  EditorShellTestAccess::DropBackgroundFontPreviews(shell);
  RunShellFrame(window, shell);
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  // INVARIANT: Pause before waiting so animation does not replace the target frame during polling.
  EditorShellTestAccess::SeekPausedPreview(shell, 0.0);
  ASSERT_TRUE(tests::WaitUntil([&] {
    RunShellFrame(window, shell);
    return EditorShellTestAccess::PreviewInputReady(shell);
  }));
  auto view = shell.viewportForReadback();
  ASSERT_GT(view.documentViewBox.width(), 0);
  view.zoom = width / view.documentViewBox.width();
  view.panDocPoint = view.documentViewBox.topLeft;
  view.panScreenPoint = Vector2d(std::ceil((view.paneOrigin.x + 1) / 32) * 32,
                                 std::ceil((view.paneOrigin.y + 1) / 32) * 32);
  ASSERT_NEAR(view.imageScreenRect().height(), height, 0.01);
  ASSERT_TRUE((Box2d(view.paneOrigin, view.paneOrigin + view.paneSize))
                  .contains(view.imageScreenRect().bottomRight));
  shell.overrideViewportForReplay(view);
  int index = 0;
  double seconds;
  while (samples >> seconds) {
    SCOPED_TRACE(seconds);
    EditorShellTestAccess::SeekPausedPreview(shell, seconds);
    ASSERT_TRUE(tests::WaitUntil([&] {
      RunShellFrame(window, shell);
      return EditorShellTestAccess::PreviewInputReady(shell) &&
             EditorShellTestAccess::App(shell).document().document().currentTime() == seconds;
    }));
    const auto frame = CaptureShellFrame(window, shell, true);
    ASSERT_FALSE(frame.empty());
    const auto rect = shell.viewportForReadback().imageScreenRect();
    const auto bitmap =
        tests::CropBitmap(frame, Vector2i(std::lround(rect.topLeft.x), std::lround(rect.topLeft.y)),
                          Vector2i(width, height));
    const auto actual = output / std::format("donner-{}.png", index);
    ASSERT_TRUE(svg::RendererImageIO::writeRgbaPixelsToPngFile(actual.c_str(), bitmap.pixels, width,
                                                               height, bitmap.rowBytes / 4));
    auto reference = svg::RendererImageTestUtils::readRgbaImageFromPngFile(
        (output / std::format("firefox-{}.png", index)).c_str());
    ASSERT_TRUE(reference);
    svg::RendererBitmap expected{Vector2i(reference->width, reference->height),
                                 std::move(reference->data), reference->strideInPixels * 4u,
                                 svg::AlphaType::Unpremultiplied};
    int different = -1;
    tests::CompareBitmapToBitmap(bitmap, expected, std::format("seek-{}", index),
                                 tests::PixelmatchIdentityParams(), &different);
    report << index << '\t' << seconds << '\t' << different << '\n';
    ++index;
  }
  EXPECT_GT(index, 0);
}
TEST(EditorShellTest, PreviewTransportSeeksForwardAndBackwardWhilePaused) {
  gui::EditorWindow window(TestWindowOptions({.title = "Preview transport",
                                              .initialWidth = 1200,
                                              .initialHeight = 720,
                                              .forceOffscreenRenderTarget = true,
                                              .enableFramebufferReadback = true},
                                             1.0));
  ASSERT_TRUE(window.valid());
  constexpr std::string_view source =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect width="100" height="100"><animate attributeName="fill" values="red;blue"
      dur="10s" calcMode="discrete" repeatCount="indefinite"/></rect></svg>)";
  EditorShell shell(window, OptionsWithSource(source));
  RunShellFrame(window, shell);
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  auto settle = [&] {
    for (int i = 0; i < 200; ++i) {
      RunShellFrame(window, shell);
      if (EditorShellTestAccess::PreviewInputReady(shell)) {
        return;
      }
    }
  };
  settle();
  RunShellFrame(window, shell);
  const auto* bar = ImGui::FindWindowByName("##preview_transport");
  ASSERT_NE(bar, nullptr);
  const float y = bar->Pos.y + bar->Size.y * 0.5f;
  auto click = [&](float x) {
    ClickAt(window, shell, {bar->Pos.x + x, y});
    settle();
  };
  click(30);
  click(bar->Size.x * 0.63f);
  auto& doc = EditorShellTestAccess::App(shell).document();
  const double later = doc.document().currentTime();
  EXPECT_GT(later, 5);
  click(bar->Size.x * 0.3f);
  const double earlier = doc.document().currentTime();
  EXPECT_GT(earlier, 0);
  EXPECT_LT(earlier, later);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, PreviewSteadyClockSeconds() + 5);
  EXPECT_DOUBLE_EQ(doc.document().currentTime(), earlier);
  if (const char* dir = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR")) {
    const auto frame = CaptureShellFrame(window, shell);
    const auto path = std::filesystem::path(dir) / "preview-transport.png";
    EXPECT_TRUE(svg::RendererImageIO::writeRgbaPixelsToPngFile(
        path.c_str(), frame.pixels, frame.dimensions.x, frame.dimensions.y, frame.rowBytes / 4));
  }
  click(30);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, PreviewSteadyClockSeconds() + 6);
  EXPECT_GT(doc.document().currentTime(), earlier);
  EXPECT_EQ(doc.document().source(), source);
}

svg::RendererBitmap DrawRetinaDragFrame(gui::EditorWindow& window, EditorShell& shell,
                                        const Vector2d& documentPoint, bool mouseDown,
                                        bool capture) {
  const Vector2d screen = shell.viewportForReadback().documentToScreen(documentPoint);
  ImGuiIO& io = ImGui::GetIO();
  io.AddMousePosEvent(static_cast<float>(screen.x), static_cast<float>(screen.y));
  io.AddMouseButtonEvent(0, mouseDown);
  if (capture) {
    shell.setContentOnlyCaptureForNextFrameForReplay(true);
  }
  window.beginFrame();
  shell.runFrame();
  if (capture) {
    return window.endFrameAndReadPixels();
  }
  window.endFrame();
  return svg::RendererBitmap{};
}

svg::RendererBitmap RunRetinaDragFrame(gui::EditorWindow& window, EditorShell& shell,
                                       const Vector2d& documentPoint, bool mouseDown,
                                       bool capture) {
  svg::RendererBitmap bitmap =
      DrawRetinaDragFrame(window, shell, documentPoint, mouseDown, capture);
  if (capture && bitmap.empty() &&
      WaitForPresentationSlot(window) == gui::EditorWindow::PresentationProgress::Ready) {
    // INVARIANT: A frame that ended before capture cannot acknowledge readiness. Admit a new frame.
    return DrawRetinaDragFrame(window, shell, documentPoint, mouseDown, true);
  }
  return bitmap;
}

void DeferRetinaCapture(gui::EditorWindow& window, EditorShell& shell,
                        const Vector2d& documentPoint, std::uint64_t& completionProbes) {
  window.setPresentationCompletionProbeForTesting([] { return std::uint64_t{0}; });
  for (int frame = 0; frame < 3; ++frame) {
    (void)RunRetinaDragFrame(window, shell, documentPoint, false, false);
  }
  window.setPresentationCompletionProbeForTesting([&completionProbes] {
    return ++completionProbes < 3 ? std::uint64_t{0} : std::numeric_limits<std::uint64_t>::max();
  });
}

void RunGeodeColdDirectRetinaDrag(std::string_view id, bool selectFromLayers,
                                  bool waitForSelectedPrewarm = false,
                                  bool deferInitialCapture = false) {
  std::uint64_t completionProbes = 0;
  gui::EditorWindow window(TestWindowOptions({
      .title = "Geode direct Retina pointer drag",
      .initialWidth = 1600,
      .initialHeight = 900,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "Retina framebuffer readback is unavailable on this host";
  }
  const EditorSample* splash = FindEditorSample("geode-splash");
  ASSERT_NE(splash, nullptr);
  EditorShell shell(window, OptionsWithSource(splash->source, "geode_splash.svg"));
  ASSERT_TRUE(shell.valid());
  DriveGlobalShortcut(shell, {ImGuiKey_A});
  ASSERT_NEAR(window.displayScale(), 2.0, 1e-6);
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto frame = [&](const Vector2d& documentPoint, bool mouseDown, bool capture) {
    return RunRetinaDragFrame(window, shell, documentPoint, mouseDown, capture);
  };
  for (const tests::HangGuard coldGuard; coldGuard.active();) {
    (void)frame(Vector2d(-100.0, -100.0), false, false);
    if (!shell.renderWorkerForReplay().waitUntilNoRenderInFlightForTesting(coldGuard.deadline())) {
      break;
    }
    if (EditorShellTestAccess::DisplayedDocVersion(shell) == app.document().currentFrameVersion()) {
      break;
    }
  }
  ASSERT_EQ(EditorShellTestAccess::DisplayedDocVersion(shell),
            app.document().currentFrameVersion());
  (void)frame(Vector2d(-100.0, -100.0), false, false);
  (void)frame(Vector2d(-100.0, -100.0), false, false);

  const auto target = app.document().document().querySelector("#" + std::string(id));
  ASSERT_TRUE(target.has_value());
  const Entity targetEntity = target->entity();
  const auto bounds = target->cast<svg::SVGGeometryElement>().worldBounds();
  ASSERT_TRUE(bounds.has_value());
  std::optional<Vector2d> hitPoint;
  const Vector2d center = (bounds->topLeft + bounds->bottomRight) / 2.0;
  if (selectFromLayers) {
    // INVARIANT: Select from Layers because later-painted facets cover the silhouette; a canvas
    // click would select a different shape before the held-drag test starts.
    hitPoint = center;
  } else {
    double bestDistance = std::numeric_limits<double>::infinity();
    for (int y = 1; y < 17; ++y) {
      for (int x = 1; x < 17; ++x) {
        const Vector2d point =
            bounds->topLeft + Vector2d(bounds->width() * x / 17.0, bounds->height() * y / 17.0);
        const auto hit = app.hitTest(point);
        const double distance = (point - center).lengthSquared();
        if (hit.has_value() && hit->id() == id && distance < bestDistance) {
          hitPoint = point;
          bestDistance = distance;
        }
      }
    }
  }
  ASSERT_TRUE(hitPoint.has_value()) << id << " has no canvas hit point";
  const ViewportState viewport = shell.viewportForReadback();
  const Box2d crop = Box2d::FromXYWH(bounds->topLeft.x - 8.0, bounds->topLeft.y - 8.0,
                                     bounds->width() + 90.0, bounds->height() + 16.0);
  if (deferInitialCapture) {
    DeferRetinaCapture(window, shell, *hitPoint, completionProbes);
  }
  const svg::RendererBitmap before = frame(*hitPoint, false, true);
  window.setPresentationCompletionProbeForTesting({});
  ASSERT_GE(before.dimensions.x, 3000);
  ASSERT_GE(before.dimensions.y, 1600);
  const svg::RendererBitmap beforeCrop =
      CropDocumentRect(before, viewport, window.displayScale(), crop);
  ASSERT_FALSE(beforeCrop.empty());
  if (selectFromLayers) {
    shell.renderWorkerForReplay().setReplayRenderDelayForTesting(std::chrono::milliseconds(45));
    app.setSelection(*target);
    EditorShellTestAccess::SetRequestRenderAtEndOfFrame(shell);
    (void)frame(*hitPoint, false, false);
    if (waitForSelectedPrewarm) {
      const auto awaitSelectedPrewarm = [&] {
        for (const tests::HangGuard settledGuard; settledGuard.active();) {
          (void)frame(*hitPoint, false, false);
          if (!shell.renderWorkerForReplay().waitUntilNoRenderInFlightForTesting(
                  settledGuard.deadline())) {
            break;
          }
          if (!EditorShellTestAccess::RendererBusy(shell) &&
              EditorShellTestAccess::DisplayedDocVersion(shell) ==
                  app.document().currentFrameVersion()) {
            return true;
          }
        }
        return false;
      };
      ASSERT_TRUE(awaitSelectedPrewarm())
          << "The selected silhouette prewarm did not settle before mouse-down";
      ASSERT_FALSE(EditorShellTestAccess::RendererBusy(shell))
          << "The selected silhouette prewarm did not settle before mouse-down";
      ASSERT_GT(EditorShellTestAccess::DisplayedSelectionBoundsCount(shell), 0u);
      const auto coveringHit = app.hitTest(*hitPoint);
      ASSERT_TRUE(coveringHit.has_value());
      ASSERT_NE(coveringHit->id(), id);
      (void)frame(*hitPoint, true, false);
      (void)frame(*hitPoint, false, false);
      ASSERT_TRUE(app.selectedElement().has_value());
      EXPECT_EQ(app.selectedElement()->id(), coveringHit->id())
          << "A click without dragging must select the topmost covering facet";

      app.setSelection(*target);
      EditorShellTestAccess::SetRequestRenderAtEndOfFrame(shell);
      (void)frame(*hitPoint, false, false);
      ASSERT_TRUE(awaitSelectedPrewarm());

      // INVARIANT: Release the selection click before starting the independent drag gesture.
      window.beginFrameWithInput({
          .deltaSeconds = ImGui::GetIO().MouseDoubleClickTime + 1.0 / 60.0,
          .mousePosition = shell.viewportForReadback().documentToScreen(*hitPoint),
      });
      shell.runFrame();
      window.endFrame();
    }
  }
  const std::uint64_t displayedBefore = EditorShellTestAccess::DisplayedDocVersion(shell);
  (void)frame(*hitPoint, true, false);
  ASSERT_THAT(ImGui::GetIO().MouseClickedCount[0], ::testing::Eq(1))
      << "The drag must start as a separate single-click gesture";

  tests::BitmapGoldenCompareParams signalParams = tests::PixelmatchIdentityParams();
  signalParams.maxMismatchedPixels = std::numeric_limits<int>::max();
  bool activeDrag = false;
  bool wrongActiveDragEntity = false;
  int requestsPosted = 0;
  constexpr double kFirstHeldDx = 12.0;
  // INVARIANT: Move before the stationary X-ray hold opens, and keep both probe points inside
  // the clip so they remain visibly distinct.
  constexpr double kInitialMovementScreenPx = 3.0;
  ASSERT_GT(viewport.pixelsPerDocUnit(), 0.0);
  const double firstMovementDx = kInitialMovementScreenPx / viewport.pixelsPerDocUnit();
  ASSERT_LT(firstMovementDx, kFirstHeldDx)
      << "logical pixels per document unit: " << viewport.pixelsPerDocUnit();
  for (int move = 1; move <= 24; ++move) {
    const double dx =
        firstMovementDx + (kFirstHeldDx - firstMovementDx) * static_cast<double>(move - 1) / 23.0;
    (void)frame(*hitPoint + Vector2d(dx, 0.0), true, false);
    const LayerInspectorStatusReadback status = shell.layerInspectorStatusForReadback();
    if (status.activeDragPreview.has_value()) {
      activeDrag = true;
      wrongActiveDragEntity |= status.activeDragPreview->entity != targetEntity;
    }
    requestsPosted += EditorShellTestAccess::RenderRequestsPosted(shell);
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
  }
  std::ostringstream heldDiagnostics;
  std::optional<svg::RendererBitmap> lastHeldFrame;
  std::optional<svg::RendererBitmap> lastHeldCrop;
  const auto awaitHeldPixels = [&](double dx, std::uint64_t minimumVersion,
                                   const svg::RendererBitmap& prior,
                                   std::string_view phase) -> std::optional<svg::RendererBitmap> {
    const Vector2d pointer = *hitPoint + Vector2d(dx, 0.0);
    const tests::HangGuard guard;
    for (int tick = 0; guard.active(); ++tick) {
      (void)frame(pointer, true, false);
      requestsPosted += EditorShellTestAccess::RenderRequestsPosted(shell);
      const LayerInspectorStatusReadback status = shell.layerInspectorStatusForReadback();
      if (status.activeDragPreview.has_value()) {
        activeDrag = true;
        wrongActiveDragEntity |= status.activeDragPreview->entity != targetEntity;
      }
      const std::uint64_t currentVersion = app.document().currentFrameVersion();
      const bool pendingTransform = app.document().hasPendingMutations();
      const bool rendererBusy = EditorShellTestAccess::RendererBusy(shell);
      if (currentVersion <= minimumVersion || status.displayedDocVersion < currentVersion ||
          pendingTransform) {
        heldDiagnostics << "\n  phase=" << phase << " wait=" << tick
                        << " current=" << currentVersion
                        << " displayed=" << status.displayedDocVersion
                        << " pendingTransform=" << pendingTransform
                        << " rendererBusy=" << rendererBusy;
        (void)shell.renderWorkerForReplay().waitUntilNoRenderInFlightForTesting(guard.deadline());
        continue;
      }
      svg::RendererBitmap held = frame(pointer, true, true);
      requestsPosted += EditorShellTestAccess::RenderRequestsPosted(shell);
      const LayerInspectorStatusReadback capturedStatus = shell.layerInspectorStatusForReadback();
      const svg::RendererBitmap heldCrop =
          CropDocumentRect(held, viewport, window.displayScale(), crop);
      EXPECT_EQ(heldCrop.dimensions, prior.dimensions)
          << "The same fixed document crop changed size during a held drag";
      int baselinePixels = -1;
      int successivePixels = -1;
      if (!heldCrop.empty()) {
        const std::string label =
            std::string(id) + "_" + std::string(phase) + "_" + std::to_string(tick);
        tests::CompareBitmapToBitmap(heldCrop, beforeCrop, label + "_baseline", signalParams,
                                     &baselinePixels);
        tests::CompareBitmapToBitmap(heldCrop, prior, label + "_successive", signalParams,
                                     &successivePixels);
      }
      heldDiagnostics << "\n  phase=" << phase << " capture=" << tick
                      << " current=" << app.document().currentFrameVersion()
                      << " displayed=" << capturedStatus.displayedDocVersion << " translationX="
                      << (capturedStatus.activeDragPreview.has_value()
                              ? capturedStatus.activeDragPreview->translation.x
                              : std::numeric_limits<double>::quiet_NaN())
                      << " baselinePixels=" << baselinePixels
                      << " successivePixels=" << successivePixels << " displayedPreviewX="
                      << (capturedStatus.displayedDragPreview.has_value()
                              ? capturedStatus.displayedDragPreview->translation.x
                              : std::numeric_limits<double>::quiet_NaN())
                      << " activeTileDraws="
                      << capturedStatus.frameCost.directPresentation.activeTileDrawCount
                      << " tiles=" << capturedStatus.tiles.size() << " pendingSelectedRaster="
                      << (capturedStatus.pendingSelectedLayerRasterizationEntity != entt::null)
                      << " pendingSelectedVersion="
                      << capturedStatus.pendingSelectedLayerRasterizationVersion;
      for (const LayerInspectorStatusReadback::Tile& tile : capturedStatus.tiles) {
        if (tile.isDragTarget) {
          heldDiagnostics << " targetTile=" << tile.id << ":" << tile.generation
                          << " presentedX=" << tile.presentedDragTranslationDoc.x
                          << " payload=" << tile.bitmapDimsPx.x << "x" << tile.bitmapDimsPx.y
                          << " metadataOnly=" << tile.metadataOnly;
        }
      }
      int loggedOwnerTiles = 0;
      for (const LayerInspectorStatusReadback::Tile& tile : capturedStatus.tiles) {
        if (tile.kind == RenderResult::CompositedTile::Kind::Layer && loggedOwnerTiles < 12) {
          heldDiagnostics << " ownerTile=" << tile.id << ":" << tile.generation
                          << " presentedX=" << tile.presentedDragTranslationDoc.x
                          << " payload=" << tile.bitmapDimsPx.x << "x" << tile.bitmapDimsPx.y;
          ++loggedOwnerTiles;
        }
      }
      lastHeldFrame = std::move(held);
      lastHeldCrop = heldCrop;
      if (successivePixels > 0 && capturedStatus.activeDragPreview.has_value() &&
          capturedStatus.activeDragPreview->entity == targetEntity &&
          std::abs(capturedStatus.activeDragPreview->translation.x - dx) < 0.5) {
        return heldCrop;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return std::nullopt;
  };
  // INVARIANT: Keep translations within the unmoved crystal clip. Outside it, two correctly
  // drawn frames can both be empty and make the pixel comparison meaningless.
  const auto firstHeld = awaitHeldPixels(kFirstHeldDx, displayedBefore, beforeCrop, "first_held");
  if (!firstHeld.has_value() && lastHeldFrame.has_value() && lastHeldCrop.has_value()) {
    if (const char* outputDir = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR")) {
      const std::array<std::pair<const char*, const svg::RendererBitmap*>, 4> frames = {
          std::pair{"before_full", &before}, std::pair{"last_held_full", &*lastHeldFrame},
          std::pair{"before_crop", &beforeCrop}, std::pair{"last_held_crop", &*lastHeldCrop}};
      for (const auto& [stage, bitmap] : frames) {
        const std::filesystem::path path =
            std::filesystem::path(outputDir) / (std::string(id) + "_" + stage + ".png");
        (void)svg::RendererImageIO::writeRgbaPixelsToPngFile(
            path.string().c_str(), bitmap->pixels, bitmap->dimensions.x, bitmap->dimensions.y,
            bitmap->rowBytes / 4u);
      }
    }
  }
  ASSERT_TRUE(firstHeld.has_value())
      << "The first held position never reached the canvas before mouse-up; posted="
      << requestsPosted << " busy=" << EditorShellTestAccess::RendererBusy(shell)
      << " logicalPixelsPerDocUnit=" << viewport.pixelsPerDocUnit()
      << " firstMovementDx=" << firstMovementDx
      << " cropFrameOrigin=" << viewport.documentToScreen(crop.topLeft) * window.displayScale()
      << " cropDims=" << beforeCrop.dimensions.x << "x" << beforeCrop.dimensions.y
      << " framebufferDims=" << before.dimensions.x << "x" << before.dimensions.y
      << heldDiagnostics.str();
  const std::uint64_t firstVersion = app.document().currentFrameVersion();
  (void)frame(*hitPoint + Vector2d(20.0, 0.0), true, false);
  requestsPosted += EditorShellTestAccess::RenderRequestsPosted(shell);
  const auto secondHeld = awaitHeldPixels(20.0, firstVersion, *firstHeld, "second_held");
  ASSERT_TRUE(secondHeld.has_value())
      << "The second held position never produced distinct canvas pixels before mouse-up; "
      << "posted=" << requestsPosted << " busy=" << EditorShellTestAccess::RendererBusy(shell)
      << heldDiagnostics.str();
  ASSERT_TRUE(app.selectedElement().has_value());
  EXPECT_EQ(app.selectedElement()->id(), id)
      << "chosen hitPoint=" << *hitPoint << " center=" << center << " viewportAfter="
      << shell.viewportForReadback().screenToDocument(viewport.documentToScreen(*hitPoint));
  EXPECT_TRUE(activeDrag) << "A direct canvas press did not begin the selected shape drag";
  EXPECT_FALSE(wrongActiveDragEntity) << "The held native gesture dragged another Geode element";
  EXPECT_GT(requestsPosted, 0) << "No raster request was posted during the held gesture";
  (void)frame(*hitPoint + Vector2d(20.0, 0.0), false, false);
}

TEST(EditorShellTest, GeodeCrownColdDirectRetinaDragPresentsBeforeMouseUp) {
  RunGeodeColdDirectRetinaDrag("central-crown-face-2", /*selectFromLayers=*/false);
}

TEST(EditorShellTest, GeodeSilhouetteColdDirectRetinaDragPresentsBeforeMouseUp) {
  RunGeodeColdDirectRetinaDrag("central-silhouette", /*selectFromLayers=*/true);
}

TEST(EditorShellTest, GeodeSilhouetteRetinaCaptureWaitsForPresentationAdmission) {
  RunGeodeColdDirectRetinaDrag("central-silhouette", /*selectFromLayers=*/true,
                               /*waitForSelectedPrewarm=*/false, /*deferInitialCapture=*/true);
}

TEST(EditorShellTest, GeodeSilhouetteSettledLayersSelectionStillDragsSelectedShape) {
  RunGeodeColdDirectRetinaDrag("central-silhouette", /*selectFromLayers=*/true,
                               /*waitForSelectedPrewarm=*/true);
}

}  // namespace donner::editor
