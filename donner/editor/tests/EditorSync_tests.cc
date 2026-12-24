#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/Transform.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/XMLParser.h"
#include "donner/editor/AttributeWriteback.h"
#include "donner/editor/DocumentSyncController.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/EditorCommand.h"
#include "donner/editor/LayerTreeModel.h"
#include "donner/editor/SelectTool.h"
#include "donner/editor/SelectionAabb.h"
#include "donner/editor/SourceEditIntent.h"
#include "donner/editor/SourceSync.h"
#include "donner/editor/StructuredCssEdit.h"
#include "donner/editor/TextEditor.h"
#include "donner/editor/TextPatch.h"
#include "donner/editor/UndoTimeline.h"
#include "donner/editor/ViewportSvgExport.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/SVGUseElement.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/tests/RgbaTestMatchers.h"
#include "donner/svg/tests/SourceRecoveryPolicyTestUtils.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace donner::xml::internal {
std::uint64_t PublicParseInvocationCountForTesting();
std::uint64_t ProjectedTextSpanResolutionCountForTesting(const XMLNode& parent);
}  // namespace donner::xml::internal

namespace donner::editor {
namespace {

constexpr std::string_view kCircleSvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <circle id="c" cx="10" cy="10" r="5"/>
       </svg>)";

constexpr std::string_view kCircleAt40Svg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <circle id="c" cx="40" cy="40" r="10"/>
       </svg>)";

constexpr std::string_view kTwoRectsSvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <rect id="a" x="10" y="10" width="10" height="10"/>
         <rect id="b" x="40" y="10" width="10" height="10"/>
       </svg>)";

constexpr std::string_view kAdjacentUnidentifiedLettersSvg =
    "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"200\" height=\"100\">"
    "<g id=\"letters\"><polygon points=\"10 10 30 10 30 30 10 30\"/>"
    "<polygon points=\"50 10 70 10 70 30 50 30\"/></g></svg>";

void RemoveSubstringOrAssert(std::string* source, std::string_view needle) {
  const std::size_t pos = source->find(needle);
  ASSERT_NE(pos, std::string::npos) << "missing substring: " << needle;
  source->erase(pos, needle.size());
}

bool ApplyCompletedDragWriteback(std::string* source, const AttributeWritebackTarget& target,
                                 const Transform2d& transform) {
  const RcString serialized = toSVGTransformString(transform);
  if (std::string_view(serialized).empty()) {
    auto patch = buildAttributeRemoveWriteback(*source, target, "transform");
    if (!patch.has_value()) {
      return true;
    }

    const auto result = applyPatches(*source, {{*patch}});
    return result.applied == 1u;
  }

  auto patch = buildAttributeWriteback(*source, target, "transform", std::string_view(serialized));
  if (!patch.has_value()) {
    return false;
  }

  const auto result = applyPatches(*source, {{*patch}});
  return result.applied == 1u;
}

bool ApplyCompletedDragWriteback(std::string* source,
                                 const SelectTool::CompletedDragWriteback& writeback) {
  return ApplyCompletedDragWriteback(source, writeback.target, writeback.transform);
}

bool ApplyCompletedDragWriteback(std::string* source,
                                 const EditorApp::CompletedTransformWriteback& writeback) {
  return ApplyCompletedDragWriteback(source, writeback.target, writeback.transform);
}

bool ApplyElementRemoveWriteback(std::string* source, const AttributeWritebackTarget& target) {
  auto patch = buildElementRemoveWriteback(*source, target);
  if (!patch.has_value()) {
    return false;
  }

  const auto result = applyPatches(*source, {{*patch}});
  return result.applied == 1u;
}

std::optional<SourceRange> GetNodeLocation(const svg::SVGElement& element) {
  auto xmlNode = xml::XMLNode::TryCast(element.entityHandle());
  if (!xmlNode.has_value()) {
    return std::nullopt;
  }

  return xmlNode->getNodeLocation();
}

std::string SourceSlice(std::string_view source, const SourceRange& range) {
  if (!range.start.offset.has_value() || !range.end.offset.has_value()) {
    return {};
  }

  const std::size_t start = range.start.offset.value();
  const std::size_t end = range.end.offset.value();
  if (start > end || end > source.size()) {
    return {};
  }

  return std::string(source.substr(start, end - start));
}

bool QueueDragWritebackReparse(EditorApp& app, std::string* source, std::string* previousSourceText,
                               std::optional<std::string>* lastWritebackSourceText,
                               const SelectTool::CompletedDragWriteback& writeback) {
  if (!ApplyCompletedDragWriteback(source, writeback)) {
    return false;
  }

  QueueSourceWritebackReparse(app, *source, previousSourceText, lastWritebackSourceText);
  return true;
}

bool QueueTransformWritebackReparse(EditorApp& app, std::string* source,
                                    std::string* previousSourceText,
                                    std::optional<std::string>* lastWritebackSourceText,
                                    const EditorApp::CompletedTransformWriteback& writeback) {
  if (!ApplyCompletedDragWriteback(source, writeback)) {
    return false;
  }

  QueueSourceWritebackReparse(app, *source, previousSourceText, lastWritebackSourceText);
  return true;
}

bool FlushQueuedWritebackReparse(EditorApp& app, std::string_view source,
                                 std::string* previousSourceText,
                                 std::optional<std::string>* lastWritebackSourceText) {
  const auto dispatch =
      DispatchSourceTextChange(app, source, previousSourceText, lastWritebackSourceText);
  EXPECT_FALSE(dispatch.dispatchedMutation);
  EXPECT_TRUE(dispatch.skippedSelfWriteback);
  return app.flushFrame();
}

bool QueueElementRemoveWritebackReparse(EditorApp& app, std::string* source,
                                        std::string* previousSourceText,
                                        std::optional<std::string>* lastWritebackSourceText,
                                        const AttributeWritebackTarget& target) {
  if (!ApplyElementRemoveWriteback(source, target)) {
    return false;
  }

  QueueSourceWritebackReparse(app, *source, previousSourceText, lastWritebackSourceText);
  return true;
}

svg::SVGElement GetElementByIdOrDie(svg::SVGDocument& document, std::string_view selector) {
  auto element = document.querySelector(selector);
  EXPECT_TRUE(element.has_value()) << "missing element: " << selector;
  return *element;
}

std::optional<svg::SVGElement> ElementChildAt(svg::SVGElement parent, std::size_t targetIndex) {
  std::size_t currentIndex = 0;
  for (auto child = parent.firstChild(); child.has_value(); child = child->nextSibling()) {
    if (currentIndex == targetIndex) {
      return child;
    }
    ++currentIndex;
  }

  return std::nullopt;
}

svg::SVGDocument ParseOrDie(std::string_view source) {
  ParseWarningSink sink;
  auto result = svg::parser::SVGParser::ParseSVG(source, sink);
  EXPECT_TRUE(result.hasResult()) << source;
  return std::move(result.result());
}

/// Replace the first \p needle in \p source, returning the precise intent for that edit.
SourceEditIntent ReplaceFirstOrFail(std::string* source, std::string_view needle,
                                    std::string_view replacement) {
  const std::size_t pos = source->find(needle);
  EXPECT_NE(pos, std::string::npos) << "missing substring: " << needle;
  if (pos == std::string::npos) {
    return {};
  }

  source->replace(pos, needle.size(), replacement);
  return SourceEditIntent{
      .offset = pos, .removedLength = needle.size(), .replacement = std::string(replacement)};
}

/// Replace the one character at \p offset with \p replacement, as a keystroke over a selection
/// does.
SourceEditIntent RetypeCharacter(std::string* source, std::size_t offset,
                                 std::string_view replacement) {
  EXPECT_LT(offset, source->size());
  source->replace(offset, 1, replacement);
  return SourceEditIntent{
      .offset = offset, .removedLength = 1, .replacement = std::string(replacement)};
}

/// Dispatch \p editedSource from the source pane, through precise intents or a whole-text diff.
DispatchSourceTextChangeResult DispatchSourceEdit(EditorApp& app, bool preciseIntent,
                                                  const SourceEditIntent& intent,
                                                  std::string_view editedSource,
                                                  std::string* previousSourceText) {
  std::optional<std::string> lastWritebackSourceText;
  if (preciseIntent) {
    return DispatchSourceEditIntents(app, {intent}, editedSource, previousSourceText,
                                     &lastWritebackSourceText);
  }
  return DispatchSourceTextChange(app, editedSource, previousSourceText, &lastWritebackSourceText);
}

svg::RendererBitmap RenderDocument(svg::SVGDocument& document) {
  svg::Renderer renderer;
  renderer.draw(document);
  return renderer.takeSnapshot();
}

std::optional<SelectTool::CompletedDragWriteback> DragCircleBy(EditorApp& app, SelectTool& tool,
                                                               const Vector2d& startPoint,
                                                               double deltaX) {
  tool.onMouseDown(app, startPoint, MouseModifiers{});
  tool.onMouseMove(app, Vector2d(startPoint.x + deltaX, startPoint.y), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(startPoint.x + deltaX, startPoint.y));

  EXPECT_TRUE(app.flushFrame());
  return tool.consumeCompletedDragWriteback();
}

std::optional<SelectTool::CompletedDragWriteback> DragCircleBy(EditorApp& app, SelectTool& tool,
                                                               double deltaX) {
  return DragCircleBy(app, tool, Vector2d(10.0, 10.0), deltaX);
}

TEST(EditorSyncTest, DelayedDragWritebackDoesNotDependOnSelectionState) {
  EditorApp app;
  SelectTool tool;
  ASSERT_TRUE(app.loadFromString(kCircleSvg));

  std::string source(kCircleSvg);
  auto writeback = DragCircleBy(app, tool, 5.0);
  ASSERT_TRUE(writeback.has_value());

  // Simulate the drag completing on a frame where the main loop doesn't
  // write back immediately, and the selection changing before retry.
  app.clearSelection();
  EXPECT_TRUE(ApplyCompletedDragWriteback(&source, *writeback));
  EXPECT_NE(source.find("transform=\"translate(5)\""), std::string::npos);
}

TEST(EditorSyncTest, DragWritebackThenDeleteAttributeReparsesWithoutCrash) {
  EditorApp app;
  SelectTool tool;
  ASSERT_TRUE(app.loadFromString(kCircleSvg));

  std::string source(kCircleSvg);
  auto writeback = DragCircleBy(app, tool, 5.0);
  ASSERT_TRUE(writeback.has_value());
  ASSERT_TRUE(ApplyCompletedDragWriteback(&source, *writeback));

  RemoveSubstringOrAssert(&source, " cx=\"10\"");
  app.applyMutation(EditorCommand::ReplaceDocumentCommand(source));
  ASSERT_TRUE(app.flushFrame());

  auto circle = app.document().document().querySelector("#c");
  ASSERT_TRUE(circle.has_value());
  EXPECT_FALSE(circle->getAttribute("cx").has_value());
  EXPECT_DOUBLE_EQ(circle->cast<svg::SVGGraphicsElement>().transform().data[4], 5.0);
  EXPECT_TRUE(app.hasSelection());
  EXPECT_EQ(app.selectedElement()->id(), "c");
  EXPECT_FALSE(app.canUndo());
  EXPECT_FALSE(app.document().lastParseError().has_value());
}

TEST(EditorSyncTest, StaleSourceReplaceWinsCleanlyAndKeepsSelectionValid) {
  EditorApp app;
  SelectTool tool;
  ASSERT_TRUE(app.loadFromString(kCircleSvg));

  std::string staleEditedSource(kCircleSvg);
  auto writeback = DragCircleBy(app, tool, 5.0);
  ASSERT_TRUE(writeback.has_value());
  RemoveSubstringOrAssert(&staleEditedSource, " cx=\"10\"");

  app.applyMutation(EditorCommand::ReplaceDocumentCommand(staleEditedSource));
  ASSERT_TRUE(app.flushFrame());

  auto circle = app.document().document().querySelector("#c");
  ASSERT_TRUE(circle.has_value());
  EXPECT_FALSE(circle->getAttribute("cx").has_value());
  EXPECT_DOUBLE_EQ(circle->cast<svg::SVGGraphicsElement>().transform().data[4], 0.0);
  EXPECT_TRUE(app.hasSelection());
  EXPECT_EQ(app.selectedElement()->id(), "c");
  EXPECT_FALSE(app.canUndo());
  EXPECT_FALSE(app.document().lastParseError().has_value());
}

TEST(EditorSyncTest, UndoToIdentityRemovesTransformAttributeFromSource) {
  EditorApp app;
  SelectTool tool;
  ASSERT_TRUE(app.loadFromString(kCircleAt40Svg));

  std::string source(kCircleAt40Svg);
  auto writeback = DragCircleBy(app, tool, Vector2d(40.0, 40.0), 10.0);
  ASSERT_TRUE(writeback.has_value());
  ASSERT_TRUE(ApplyCompletedDragWriteback(&source, *writeback));
  EXPECT_NE(source.find("transform="), std::string::npos);

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  auto completedUndo = app.consumeTransformWriteback();
  ASSERT_TRUE(completedUndo.has_value());
  ASSERT_TRUE(ApplyCompletedDragWriteback(&source, SelectTool::CompletedDragWriteback{
                                                       .target = completedUndo->target,
                                                       .transform = completedUndo->transform,
                                                   }));

  EXPECT_EQ(source.find("transform="), std::string::npos);
  svg::SVGDocument reparsed = ParseOrDie(source);
  const auto circle = reparsed.querySelector("#c");
  ASSERT_TRUE(circle.has_value());
  EXPECT_FALSE(circle->getAttribute("transform").has_value());
  EXPECT_EQ(circle->getAttribute("cx"), std::optional<RcString>(RcString("40")));
  EXPECT_EQ(circle->getAttribute("cy"), std::optional<RcString>(RcString("40")));
  EXPECT_EQ(circle->getAttribute("r"), std::optional<RcString>(RcString("10")));
}

/// Undo replays attribute edits as these commands. They work on an attribute that a typed setter
/// added to the DOM only, and report the source deltas that the source pane mirrors.
TEST(EditorSyncTest, AttributeCommandsEditAttributeFromTypedSetter) {
  constexpr std::string_view kUseSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="a"/><rect id="b"/><use/></svg>)";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kUseSvg));
  svg::SVGDocument& document = app.document().document();
  svg::SVGUseElement use = document.querySelector("use")->cast<svg::SVGUseElement>();
  use.setHref(RcString("#a"));

  app.applyMutation(EditorCommand::SetAttributeCommand(use, "href", "#b"));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(app.document().lastFlushResult().sourceDeltas, testing::SizeIs(1));
  EXPECT_EQ(use.href(), "#b");
  EXPECT_THAT(document.source(), testing::HasSubstr(R"(<use href="#b"/>)"));

  app.applyMutation(EditorCommand::RemoveAttributeCommand(use, "href"));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(app.document().lastFlushResult().sourceDeltas, testing::SizeIs(1));
  EXPECT_EQ(document.source(), kUseSvg);

  use.setHref(RcString("#a"));
  app.applyMutation(EditorCommand::RemoveAttributeCommand(use, "href"));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(app.document().lastFlushResult().sourceDeltas, testing::IsEmpty());
  EXPECT_THAT(use.getAttribute("href"), testing::Eq(std::nullopt));
  EXPECT_EQ(document.source(), kUseSvg);
}

TEST(EditorSyncTest, DragWritebackReparsePreservesUndoAndReplaysAgainstLiveDocument) {
  EditorApp app;
  SelectTool tool;
  ASSERT_TRUE(app.loadFromString(kCircleAt40Svg));

  std::string source(kCircleAt40Svg);
  std::string previousSourceText = source;
  std::optional<std::string> lastWritebackSourceText;

  auto writeback = DragCircleBy(app, tool, Vector2d(40.0, 40.0), 10.0);
  ASSERT_TRUE(writeback.has_value());
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);
  EXPECT_TRUE(app.canUndo());

  ASSERT_TRUE(QueueDragWritebackReparse(app, &source, &previousSourceText, &lastWritebackSourceText,
                                        *writeback));
  ASSERT_TRUE(
      FlushQueuedWritebackReparse(app, source, &previousSourceText, &lastWritebackSourceText));
  EXPECT_TRUE(app.document().lastFlushResult().preserveUndoOnReparse);
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);
  EXPECT_TRUE(app.canUndo());

  app.undo();
  ASSERT_TRUE(app.flushFrame());

  auto circle = app.document().document().querySelector("#c");
  ASSERT_TRUE(circle.has_value());
  EXPECT_DOUBLE_EQ(circle->cast<svg::SVGGraphicsElement>().transform().data[4], 0.0);
  EXPECT_TRUE(app.consumeTransformWriteback().has_value());
}

TEST(EditorSyncTest, UserReplaceDocumentClearsUndoTimeline) {
  EditorApp app;
  SelectTool tool;
  ASSERT_TRUE(app.loadFromString(kCircleAt40Svg));

  ASSERT_TRUE(DragCircleBy(app, tool, Vector2d(40.0, 40.0), 5.0).has_value());
  ASSERT_EQ(app.undoTimeline().entryCount(), 1u);

  app.applyMutation(EditorCommand::ReplaceDocumentCommand(std::string(kCircleSvg)));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_FALSE(app.document().lastFlushResult().preserveUndoOnReparse);
  EXPECT_EQ(app.undoTimeline().entryCount(), 0u);
  EXPECT_FALSE(app.canUndo());
}

TEST(EditorSyncTest, MixedWritebackAndUserReplaceDocumentClearsUndoTimeline) {
  EditorApp app;
  SelectTool tool;
  ASSERT_TRUE(app.loadFromString(kCircleAt40Svg));

  std::string source(kCircleAt40Svg);
  std::string previousSourceText = source;
  std::optional<std::string> lastWritebackSourceText;

  auto writeback = DragCircleBy(app, tool, Vector2d(40.0, 40.0), 5.0);
  ASSERT_TRUE(writeback.has_value());
  ASSERT_EQ(app.undoTimeline().entryCount(), 1u);
  ASSERT_TRUE(QueueDragWritebackReparse(app, &source, &previousSourceText, &lastWritebackSourceText,
                                        *writeback));

  std::string userEditedSource = source;
  RemoveSubstringOrAssert(&userEditedSource, " cx=\"40\"");
  app.applyMutation(EditorCommand::ReplaceDocumentCommand(userEditedSource));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_FALSE(app.document().lastFlushResult().preserveUndoOnReparse);
  EXPECT_EQ(app.undoTimeline().entryCount(), 0u);
  EXPECT_FALSE(app.canUndo());

  auto circle = app.document().document().querySelector("#c");
  ASSERT_TRUE(circle.has_value());
  EXPECT_FALSE(circle->getAttribute("cx").has_value());
}

TEST(EditorSyncTest, DragUndoDragUndoChainSurvivesWritebackReparses) {
  EditorApp app;
  SelectTool tool;
  ASSERT_TRUE(app.loadFromString(kCircleAt40Svg));

  std::string source(kCircleAt40Svg);
  std::string previousSourceText = source;
  std::optional<std::string> lastWritebackSourceText;

  auto firstWriteback = DragCircleBy(app, tool, Vector2d(40.0, 40.0), 5.0);
  ASSERT_TRUE(firstWriteback.has_value());
  ASSERT_TRUE(QueueDragWritebackReparse(app, &source, &previousSourceText, &lastWritebackSourceText,
                                        *firstWriteback));
  ASSERT_TRUE(
      FlushQueuedWritebackReparse(app, source, &previousSourceText, &lastWritebackSourceText));
  EXPECT_TRUE(app.canUndo());

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  auto firstUndoWriteback = app.consumeTransformWriteback();
  ASSERT_TRUE(firstUndoWriteback.has_value());
  ASSERT_TRUE(QueueTransformWritebackReparse(app, &source, &previousSourceText,
                                             &lastWritebackSourceText, *firstUndoWriteback));
  ASSERT_TRUE(
      FlushQueuedWritebackReparse(app, source, &previousSourceText, &lastWritebackSourceText));

  auto circleAfterFirstUndo = app.document().document().querySelector("#c");
  ASSERT_TRUE(circleAfterFirstUndo.has_value());
  EXPECT_DOUBLE_EQ(circleAfterFirstUndo->cast<svg::SVGGraphicsElement>().transform().data[4], 0.0);

  auto secondWriteback = DragCircleBy(app, tool, Vector2d(40.0, 40.0), 8.0);
  ASSERT_TRUE(secondWriteback.has_value());
  ASSERT_TRUE(QueueDragWritebackReparse(app, &source, &previousSourceText, &lastWritebackSourceText,
                                        *secondWriteback));
  ASSERT_TRUE(
      FlushQueuedWritebackReparse(app, source, &previousSourceText, &lastWritebackSourceText));
  EXPECT_TRUE(app.canUndo());

  auto movedCircle = app.document().document().querySelector("#c");
  ASSERT_TRUE(movedCircle.has_value());
  EXPECT_DOUBLE_EQ(movedCircle->cast<svg::SVGGraphicsElement>().transform().data[4], 8.0);

  app.undo();
  ASSERT_TRUE(app.flushFrame());

  auto circleAfterSecondUndo = app.document().document().querySelector("#c");
  ASSERT_TRUE(circleAfterSecondUndo.has_value());
  EXPECT_DOUBLE_EQ(circleAfterSecondUndo->cast<svg::SVGGraphicsElement>().transform().data[4], 0.0);
}

TEST(EditorSyncTest, DeleteMutationWritesElementRemovalBackToSource) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTwoRectsSvg));

  std::string source(kTwoRectsSvg);
  const svg::SVGElement firstRect = GetElementByIdOrDie(app.document().document(), "#a");
  const auto target = captureAttributeWritebackTarget(firstRect);
  ASSERT_TRUE(target.has_value());

  app.enqueueElementRemoveWriteback(EditorApp::CompletedElementRemoveWriteback{.target = *target});
  app.applyMutation(EditorCommand::DeleteElementCommand(firstRect));
  ASSERT_TRUE(app.flushFrame());

  auto pendingRemove = app.consumeElementRemoveWritebacks();
  ASSERT_EQ(pendingRemove.size(), 1u);
  ASSERT_TRUE(ApplyElementRemoveWriteback(&source, pendingRemove.front().target));
  EXPECT_EQ(source.find("id=\"a\""), std::string::npos);
  EXPECT_NE(source.find("id=\"b\""), std::string::npos);
}

TEST(EditorSyncTest, DragWritebackReparseRefreshesNodeLocationAcrossRepeatedDrags) {
  EditorApp app;
  SelectTool tool;
  ASSERT_TRUE(app.loadFromString(kCircleAt40Svg));

  std::string source(kCircleAt40Svg);
  std::string previousSourceText = source;
  std::optional<std::string> lastWritebackSourceText;

  const svg::SVGElement originalCircle = GetElementByIdOrDie(app.document().document(), "#c");
  const auto originalLocation = GetNodeLocation(originalCircle);
  ASSERT_TRUE(originalLocation.has_value());
  ASSERT_TRUE(originalLocation->end.offset.has_value());

  auto firstWriteback = DragCircleBy(app, tool, Vector2d(40.0, 40.0), 5.0);
  ASSERT_TRUE(firstWriteback.has_value());
  ASSERT_TRUE(QueueDragWritebackReparse(app, &source, &previousSourceText, &lastWritebackSourceText,
                                        *firstWriteback));

  const auto firstDispatch =
      DispatchSourceTextChange(app, source, &previousSourceText, &lastWritebackSourceText);
  EXPECT_FALSE(firstDispatch.dispatchedMutation);
  EXPECT_TRUE(firstDispatch.skippedSelfWriteback);
  ASSERT_TRUE(app.flushFrame());

  auto firstCircle = app.document().document().querySelector("#c");
  ASSERT_TRUE(firstCircle.has_value());
  const auto firstLocation = GetNodeLocation(*firstCircle);
  ASSERT_TRUE(firstLocation.has_value());
  ASSERT_TRUE(firstLocation->end.offset.has_value());
  EXPECT_EQ(SourceSlice(source, *firstLocation),
            "<circle id=\"c\" cx=\"40\" cy=\"40\" r=\"10\" transform=\"translate(5)\"/>");
  EXPECT_GT(firstLocation->end.offset.value(), originalLocation->end.offset.value());

  auto secondWriteback = DragCircleBy(app, tool, Vector2d(45.0, 40.0), 5.0);
  ASSERT_TRUE(secondWriteback.has_value());
  ASSERT_TRUE(QueueDragWritebackReparse(app, &source, &previousSourceText, &lastWritebackSourceText,
                                        *secondWriteback));

  const auto secondDispatch =
      DispatchSourceTextChange(app, source, &previousSourceText, &lastWritebackSourceText);
  EXPECT_FALSE(secondDispatch.dispatchedMutation);
  EXPECT_TRUE(secondDispatch.skippedSelfWriteback);
  ASSERT_TRUE(app.flushFrame());

  auto secondCircle = app.document().document().querySelector("#c");
  ASSERT_TRUE(secondCircle.has_value());
  const auto secondLocation = GetNodeLocation(*secondCircle);
  ASSERT_TRUE(secondLocation.has_value());
  ASSERT_TRUE(secondLocation->end.offset.has_value());
  EXPECT_EQ(SourceSlice(source, *secondLocation),
            "<circle id=\"c\" cx=\"40\" cy=\"40\" r=\"10\" transform=\"translate(10)\"/>");
  EXPECT_GT(secondLocation->end.offset.value(), firstLocation->end.offset.value());
}

TEST(EditorSyncTest, StructuredSelfWritebackDoesNotRetargetRepeatedUnidentifiedSiblingDrag) {
  EditorApp app;
  app.setStructuredEditingEnabled(true);
  ASSERT_TRUE(app.loadFromString(kAdjacentUnidentifiedLettersSvg));

  std::string source(kAdjacentUnidentifiedLettersSvg);
  std::string previousSourceText = source;
  std::optional<std::string> lastWritebackSourceText;

  const svg::SVGElement letters = GetElementByIdOrDie(app.document().document(), "#letters");
  auto firstLetter = ElementChildAt(letters, 0);
  auto secondLetter = ElementChildAt(letters, 1);
  ASSERT_TRUE(firstLetter.has_value());
  ASSERT_TRUE(secondLetter.has_value());

  const auto firstTarget = captureAttributeWritebackTarget(*firstLetter);
  const auto secondTarget = captureAttributeWritebackTarget(*secondLetter);
  ASSERT_TRUE(firstTarget.has_value());
  ASSERT_TRUE(secondTarget.has_value());
  ASSERT_FALSE(firstTarget->elementId.has_value());
  ASSERT_FALSE(secondTarget->elementId.has_value());

  auto writeFirstLetterTransform = [&](double translateX) {
    auto liveFirstLetter = resolveAttributeWritebackTarget(app.document().document(), *firstTarget);
    ASSERT_TRUE(liveFirstLetter.has_value());

    const Transform2d letterFromParent = Transform2d::Translate(translateX, 0.0);
    app.applyMutation(EditorCommand::SetTransformCommand(*liveFirstLetter, letterFromParent));
    ASSERT_TRUE(app.flushFrame());

    ASSERT_TRUE(QueueTransformWritebackReparse(app, &source, &previousSourceText,
                                               &lastWritebackSourceText,
                                               EditorApp::CompletedTransformWriteback{
                                                   .target = *firstTarget,
                                                   .transform = letterFromParent,
                                               }));
    ASSERT_TRUE(
        FlushQueuedWritebackReparse(app, source, &previousSourceText, &lastWritebackSourceText));
    EXPECT_TRUE(app.document().lastFlushResult().preserveUndoOnReparse);
  };

  writeFirstLetterTransform(5.0);
  writeFirstLetterTransform(10.0);

  auto finalFirstLetter = resolveAttributeWritebackTarget(app.document().document(), *firstTarget);
  auto finalSecondLetter =
      resolveAttributeWritebackTarget(app.document().document(), *secondTarget);
  ASSERT_TRUE(finalFirstLetter.has_value());
  ASSERT_TRUE(finalSecondLetter.has_value());

  const Transform2d firstLetterFromParent =
      finalFirstLetter->cast<svg::SVGGraphicsElement>().transform();
  const Transform2d secondLetterFromParent =
      finalSecondLetter->cast<svg::SVGGraphicsElement>().transform();
  EXPECT_DOUBLE_EQ(firstLetterFromParent.data[4], 10.0);
  EXPECT_DOUBLE_EQ(firstLetterFromParent.data[5], 0.0);
  EXPECT_TRUE(secondLetterFromParent.isIdentity());
  EXPECT_FALSE(finalSecondLetter->getAttribute("transform").has_value());
}

TEST(EditorSyncTest, DeleteWritebackReparseRefreshesFollowingElementLocation) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTwoRectsSvg));

  std::string source(kTwoRectsSvg);
  std::string previousSourceText = source;
  std::optional<std::string> lastWritebackSourceText;

  const svg::SVGElement firstRect = GetElementByIdOrDie(app.document().document(), "#a");
  const svg::SVGElement secondRect = GetElementByIdOrDie(app.document().document(), "#b");
  const auto originalSecondLocation = GetNodeLocation(secondRect);
  ASSERT_TRUE(originalSecondLocation.has_value());
  ASSERT_TRUE(originalSecondLocation->start.offset.has_value());

  const auto target = captureAttributeWritebackTarget(firstRect);
  ASSERT_TRUE(target.has_value());
  app.enqueueElementRemoveWriteback(EditorApp::CompletedElementRemoveWriteback{.target = *target});
  app.applyMutation(EditorCommand::DeleteElementCommand(firstRect));
  ASSERT_TRUE(app.flushFrame());

  auto pendingRemove = app.consumeElementRemoveWritebacks();
  ASSERT_EQ(pendingRemove.size(), 1u);
  ASSERT_TRUE(QueueElementRemoveWritebackReparse(
      app, &source, &previousSourceText, &lastWritebackSourceText, pendingRemove.front().target));

  const auto dispatch =
      DispatchSourceTextChange(app, source, &previousSourceText, &lastWritebackSourceText);
  EXPECT_FALSE(dispatch.dispatchedMutation);
  EXPECT_TRUE(dispatch.skippedSelfWriteback);
  ASSERT_TRUE(app.flushFrame());

  auto updatedSecondRect = app.document().document().querySelector("#b");
  ASSERT_TRUE(updatedSecondRect.has_value());
  const auto updatedSecondLocation = GetNodeLocation(*updatedSecondRect);
  ASSERT_TRUE(updatedSecondLocation.has_value());
  ASSERT_TRUE(updatedSecondLocation->start.offset.has_value());
  EXPECT_EQ(SourceSlice(source, *updatedSecondLocation),
            "<rect id=\"b\" x=\"40\" y=\"10\" width=\"10\" height=\"10\"/>");
  EXPECT_LT(updatedSecondLocation->start.offset.value(),
            originalSecondLocation->start.offset.value());
}

void UndoStructuredCssForTest(EditorApp& app, DocumentSyncController& sync, TextEditor& text) {
  ASSERT_TRUE(app.canUndo());
  EXPECT_FALSE(text.canUndo());
  app.undo();
  ASSERT_TRUE(app.flushFrame());
  SelectTool selection;
  sync.applyPendingWritebacks(app, selection, text);
  EXPECT_FALSE(app.canUndo());
}

TEST(EditorSyncTest, StructuredCssChangeCommitsToDocumentAndUsesOneUndo) {
  constexpr std::string_view authored = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
<style>rect { fill : /* keep */ red; stroke:black }</style>
<rect id="r" width="10" height="10"/>
</svg>)svg";
  TextEditor text;
  text.setText(authored);
  std::string previous = text.getText();
  const std::string original = previous;
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(original));
  DocumentSyncController sync(original);
  const auto red = original.find("red;");
  const auto target = FindStructuredCssTarget(app, original, red);
  ASSERT_THAT(target, testing::Optional(testing::_));
  ASSERT_TRUE(ApplyStructuredCssEdit(app, sync, text, *target, StructuredCssOperation::ReplaceValue,
                                     "blue"));
  std::string expected = original;
  expected.replace(red, 3, "blue");
  EXPECT_EQ(text.getText(), expected);
  EXPECT_FALSE(
      ApplyStructuredCssEdit(app, sync, text, *target, StructuredCssOperation::RemoveDeclaration));

  EXPECT_TRUE(app.document().queue().empty());
  EXPECT_EQ(app.document().document().source(), expected);
  EXPECT_FALSE(text.hasPendingSourceEditIntents());
  UndoStructuredCssForTest(app, sync, text);
  EXPECT_EQ(text.getText(), original);
  EXPECT_EQ(app.document().document().source(), original);
}

TEST(EditorSyncTest, StructuredCssInlineTargetMapsEncodedNameAndPriority) {
  constexpr std::string_view authored = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
<rect id="r" style="--t&#111;ne : /* keep */ red  !important; fill:var(--tone)"/>
</svg>)svg";
  TextEditor text;
  text.setText(authored);
  const std::string original = text.getText();
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(original));
  DocumentSyncController sync(original);

  const auto target = FindStructuredCssTarget(app, original, original.find("red "));
  ASSERT_THAT(target, testing::Optional(testing::_));
  EXPECT_TRUE(target->inlineStyle);
  ASSERT_THAT(target->name, testing::Optional(testing::_));
  EXPECT_EQ(original.substr(target->name->start, target->name->end - target->name->start),
            "--t&#111;ne");
  EXPECT_FALSE(
      ApplyStructuredCssEdit(app, sync, text, *target, StructuredCssOperation::RemoveRule));
  ASSERT_TRUE(
      ApplyStructuredCssEdit(app, sync, text, *target, StructuredCssOperation::RemoveImportant));
  std::string expected = original;
  expected.erase(expected.find("!important"), std::string_view("!important").size());
  EXPECT_EQ(text.getText(), expected);
  EXPECT_EQ(app.document().document().source(), expected);
  EXPECT_FALSE(text.hasPendingSourceEditIntents());
  UndoStructuredCssForTest(app, sync, text);
  EXPECT_EQ(text.getText(), original);
}

TEST(EditorSyncTest, StructuredCssMoveLeavesTheSeparatorInPlace) {
  constexpr std::string_view authored = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
<style>rect { fill:red; /* separator */ stroke:black; }</style>
<rect id="r" width="10" height="10"/>
</svg>)svg";
  TextEditor text;
  text.setText(authored);
  const std::string original = text.getText();
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(original));
  DocumentSyncController sync(original);
  const auto fill = FindStructuredCssTarget(app, original, original.find("fill:"));
  const auto stroke = FindStructuredCssTarget(app, original, original.find("stroke:"));
  ASSERT_THAT(fill, testing::Optional(testing::_));
  ASSERT_THAT(stroke, testing::Optional(testing::_));
  ASSERT_TRUE(MoveStructuredCss(app, sync, text, *stroke, *fill, /*after=*/false));
  std::string expected = original;
  const auto start = expected.find("fill:");
  const auto end = expected.find("black;") + std::string_view("black;").size();
  expected.replace(start, end - start, "stroke:black; /* separator */ fill:red;");
  EXPECT_EQ(text.getText(), expected);
  EXPECT_FALSE(text.hasPendingSourceEditIntents());
  EXPECT_EQ(app.document().document().source(), text.getText());
  UndoStructuredCssForTest(app, sync, text);
  EXPECT_EQ(text.getText(), original);
  EXPECT_FALSE(text.canUndo());
}

TEST(EditorSyncTest, StructuredCssRuleMoveTransfersAcrossLayeredStylesheetOwners) {
  constexpr std::string_view authored = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
<style>@layer original { #r {fill:red;} /* stay */ }</style>
<style>@layer destination { #other {stroke:black;} }</style>
<rect id="r"/><rect id="other"/>
</svg>)svg";
  TextEditor text;
  text.setText(authored);
  const std::string original = text.getText();
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(original));
  DocumentSyncController sync(original);
  const auto from = FindStructuredCssTarget(app, original, original.find("#r {"));
  const auto to = FindStructuredCssTarget(app, original, original.find("#other {"));
  ASSERT_THAT(from, testing::Optional(testing::_));
  ASSERT_THAT(to, testing::Optional(testing::_));
  ASSERT_TRUE(MoveStructuredCss(app, sync, text, *from, *to, /*after=*/false));
  EXPECT_THAT(text.getText(), testing::HasSubstr("@layer original {  /* stay */ }"));
  EXPECT_THAT(text.getText(),
              testing::HasSubstr("@layer destination { #r {fill:red;} #other {stroke:black;} }"));
  EXPECT_FALSE(MoveStructuredCss(app, sync, text, *from, *to, /*after=*/false));

  EXPECT_EQ(app.document().document().source(), text.getText());
  EXPECT_FALSE(text.hasPendingSourceEditIntents());
  UndoStructuredCssForTest(app, sync, text);
  EXPECT_EQ(text.getText(), original);
  EXPECT_EQ(app.document().document().source(), original);
}

TEST(EditorSyncTest, StructuredCssCrossOwnerMovePreservesDocumentGenerationAndEntityIdentity) {
  {
    constexpr std::string_view authored = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
<style>#r { fill: red; }</style>
<rect id="middle" width="10" height="10"/>
<style>#other { stroke: black; }</style>
</svg>)svg";
    TextEditor text;
    text.setText(authored);
    const std::string original = text.getText();
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(original));
    DocumentSyncController sync(original);

    const std::uint64_t generationBefore = app.document().documentGeneration();
    const std::optional<svg::SVGElement> middleBefore =
        app.document().document().querySelector("#middle");
    ASSERT_THAT(middleBefore, testing::Optional(testing::_));

    const auto from = FindStructuredCssTarget(app, original, original.find("#r {"));
    const auto to = FindStructuredCssTarget(app, original, original.find("#other {"));
    ASSERT_THAT(from, testing::Optional(testing::_));
    ASSERT_THAT(to, testing::Optional(testing::_));

    ASSERT_TRUE(MoveStructuredCss(app, sync, text, *from, *to, /*after=*/false));
    EXPECT_EQ(app.document().documentGeneration(), generationBefore)
        << "cross-style rule move must not escalate to a full-document reparse";
    EXPECT_EQ(app.document().document().querySelector("#middle"), middleBefore);
    EXPECT_EQ(app.document().document().source(), text.getText());
  }

  {
    constexpr std::string_view authored = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
<rect id="r" style="fill: red;"/>
<rect id="middle" width="10" height="10"/>
<style>#other { stroke: black; }</style>
</svg>)svg";
    TextEditor text;
    text.setText(authored);
    const std::string original = text.getText();
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(original));
    DocumentSyncController sync(original);

    const std::uint64_t generationBefore = app.document().documentGeneration();
    const std::optional<svg::SVGElement> middleBefore =
        app.document().document().querySelector("#middle");
    ASSERT_THAT(middleBefore, testing::Optional(testing::_));

    const auto from = FindStructuredCssTarget(app, original, original.find("fill: red"));
    const auto to = FindStructuredCssTarget(app, original, original.find("stroke: black"));
    ASSERT_THAT(from, testing::Optional(testing::_));
    ASSERT_THAT(to, testing::Optional(testing::_));

    ASSERT_TRUE(MoveStructuredCss(app, sync, text, *from, *to, /*after=*/false));
    EXPECT_EQ(app.document().documentGeneration(), generationBefore)
        << "moving a declaration between style attribute and <style> must not reparse the document";
    EXPECT_EQ(app.document().document().querySelector("#middle"), middleBefore);
    EXPECT_EQ(app.document().document().source(), text.getText());
  }
}

TEST(EditorSyncTest, StructuredCssDeclarationMoveSeparatesAnUnterminatedDestination) {
  constexpr std::string_view authored = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
<style>rect { fill:red; /* keep */ } circle {stroke:black}</style>
</svg>)svg";
  TextEditor text;
  text.setText(authored);
  const std::string original = text.getText();
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(original));
  DocumentSyncController sync(original);
  const auto from = FindStructuredCssTarget(app, original, original.find("fill:"));
  const auto to = FindStructuredCssTarget(app, original, original.find("stroke:"));
  const auto rule = FindStructuredCssTarget(app, original, original.find("circle"));
  ASSERT_THAT(from, testing::Optional(testing::_));
  ASSERT_THAT(to, testing::Optional(testing::_));
  ASSERT_THAT(rule, testing::Optional(testing::_));
  EXPECT_FALSE(MoveStructuredCss(app, sync, text, *from, *rule, /*after=*/true));
  ASSERT_TRUE(MoveStructuredCss(app, sync, text, *from, *to, /*after=*/true));
  EXPECT_THAT(text.getText(),
              testing::HasSubstr("rect {  /* keep */ } circle {stroke:black; fill:red;}"));
  EXPECT_FALSE(text.hasPendingSourceEditIntents());
  EXPECT_EQ(app.document().document().source(), text.getText());
  UndoStructuredCssForTest(app, sync, text);
  EXPECT_EQ(text.getText(), original);
}

TEST(EditorSyncTest, StructuredCssMovePreservesEntitySpellingWithinAnInlineStyle) {
  constexpr std::string_view authored = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
<rect id="r" style="--a:'&lt;A &amp; B&gt;'; /* keep */ fill:red;"/>
</svg>)svg";
  TextEditor text;
  text.setText(authored);
  const std::string original = text.getText();
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(original));
  DocumentSyncController sync(original);
  const auto from = FindStructuredCssTarget(app, original, original.find("--a:"));
  const auto to = FindStructuredCssTarget(app, original, original.find("fill:red"));
  ASSERT_THAT(from, testing::Optional(testing::_));
  ASSERT_THAT(to, testing::Optional(testing::_));
  ASSERT_TRUE(MoveStructuredCss(app, sync, text, *from, *to, /*after=*/true));
  EXPECT_THAT(text.getText(), testing::HasSubstr("fill:red; /* keep */ --a:'&lt;A &amp; B&gt;';"));
  EXPECT_EQ(app.document().document().source(), text.getText());
  UndoStructuredCssForTest(app, sync, text);
  EXPECT_EQ(app.document().document().source(), original);
  EXPECT_FALSE(text.canUndo());
}

TEST(EditorSyncTest, StructuredCssMoveReencodesCDataIntoPlainStylesheetText) {
  constexpr std::string_view authored = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
<style><![CDATA[#r { --a: 'A & <B>'; }]]></style>
<style>#other {fill:red;}</style>
</svg>)svg";
  TextEditor text;
  text.setText(authored);
  const std::string original = text.getText();
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(original));
  DocumentSyncController sync(original);
  const auto from = FindStructuredCssTarget(app, original, original.find("#r {"));
  const auto to = FindStructuredCssTarget(app, original, original.find("#other {"));
  ASSERT_THAT(from, testing::Optional(testing::_));
  ASSERT_THAT(to, testing::Optional(testing::_));
  ASSERT_TRUE(MoveStructuredCss(app, sync, text, *from, *to, /*after=*/false));
  EXPECT_THAT(
      text.getText(),
      testing::HasSubstr("<style>#r { --a: 'A &amp; &lt;B&gt;'; } #other {fill:red;}</style>"));
  EXPECT_FALSE(text.hasPendingSourceEditIntents());
  EXPECT_EQ(app.document().document().source(), text.getText());
  UndoStructuredCssForTest(app, sync, text);
  EXPECT_EQ(text.getText(), original);
}

TEST(EditorSyncTest, StructuredCssMoveReencodesForTheDestinationAttributeQuote) {
  constexpr std::string_view authored = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
<rect style="--a:'A &amp; B';"/>
<circle style='fill:red;'/>
</svg>)svg";
  TextEditor text;
  text.setText(authored);
  const std::string original = text.getText();
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(original));
  DocumentSyncController sync(original);
  const auto from = FindStructuredCssTarget(app, original, original.find("--a:"));
  const auto to = FindStructuredCssTarget(app, original, original.find("fill:red"));
  ASSERT_THAT(from, testing::Optional(testing::_));
  ASSERT_THAT(to, testing::Optional(testing::_));
  ASSERT_TRUE(MoveStructuredCss(app, sync, text, *from, *to, /*after=*/false));
  EXPECT_THAT(text.getText(), testing::HasSubstr("style='--a:&apos;A &amp; B&apos;; fill:red;'"));
  EXPECT_FALSE(text.hasPendingSourceEditIntents());
  EXPECT_EQ(app.document().document().source(), text.getText());
  UndoStructuredCssForTest(app, sync, text);
  EXPECT_EQ(text.getText(), original);
}

TEST(EditorSyncTest, StructuredCssMovesDoNotTreatEntityEndAsADeclarationSeparator) {
  constexpr std::string_view authored = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
<rect id="r" style="fill:red; --x:&quot;x&quot;"/>
<circle id="other" style="stroke:blue&#59;"/>
</svg>)svg";
  TextEditor text;
  text.setText(authored);
  const std::string original = text.getText();
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(original));
  DocumentSyncController sync(original);
  const auto custom = FindStructuredCssTarget(app, original, original.find("--x:"));
  const auto fill = FindStructuredCssTarget(app, original, original.find("fill:red"));
  ASSERT_THAT(custom, testing::Optional(testing::_));
  ASSERT_THAT(fill, testing::Optional(testing::_));
  EXPECT_FALSE(custom->declarationIncludesSemicolon);
  ASSERT_TRUE(MoveStructuredCss(app, sync, text, *custom, *fill, /*after=*/false));
  EXPECT_THAT(text.getText(), testing::HasSubstr("--x:&quot;x&quot;; fill:red;"));
  const auto rect = app.document().document().querySelector("#r");
  ASSERT_THAT(rect, testing::Optional(testing::_));
  EXPECT_THAT(rect->getComputedStyle().fill.get(),
              testing::Optional(svg::PaintServer::Solid(css::Color(css::RGBA(255, 0, 0, 255)))));
  UndoStructuredCssForTest(app, sync, text);
  ASSERT_EQ(text.getText(), original);
}

TEST(EditorSyncTest, StructuredCssUsesLoadedSourceWithOptionalFinalNewline) {
  constexpr std::string_view body = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
<rect style="fill:red; stroke:blue;"/>
</svg>)svg";
  const auto check = [&](std::string_view ending, bool move) {
    SCOPED_TRACE(testing::PrintToString(ending));
    SCOPED_TRACE(move ? "move" : "edit");
    const std::string authored = std::string(body) + std::string(ending);
    TextEditor text;
    text.setText(authored);
    const std::string loaded = text.getText();
    const std::string_view expected =
        authored.ends_with('\n') ? std::string_view(authored).substr(0, authored.size() - 1)
                                 : std::string_view(authored);
    EXPECT_EQ(loaded, expected);
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(authored));
    DocumentSyncController sync(authored);
    const auto red = loaded.find("red");
    ASSERT_NE(red, std::string::npos);
    std::string stale = loaded;
    stale.replace(red, 3, "tan");
    EXPECT_THAT(FindStructuredCssTarget(app, stale, red), testing::Eq(std::nullopt));
    EXPECT_THAT(FindStructuredCssTarget(app, loaded + "\n\n\n", red), testing::Eq(std::nullopt));
    EXPECT_THAT(FindStructuredCssTarget(app, loaded, loaded.size()), testing::Eq(std::nullopt));

    const auto fill = FindStructuredCssTarget(app, loaded, red);
    ASSERT_THAT(fill, testing::Optional(testing::_));
    const std::string_view changed = move ? "stroke:blue; fill:red;" : "fill:tan;";
    if (move) {
      const auto stroke = FindStructuredCssTarget(app, loaded, loaded.find("stroke:"));
      ASSERT_THAT(stroke, testing::Optional(testing::_));
      ASSERT_TRUE(MoveStructuredCss(app, sync, text, *stroke, *fill, /*after=*/false));
    } else {
      ASSERT_TRUE(ApplyStructuredCssEdit(app, sync, text, *fill,
                                         StructuredCssOperation::ReplaceValue, "tan"));
    }
    EXPECT_THAT(text.getText(), testing::HasSubstr(changed));
    EXPECT_THAT(app.document().document().source(), testing::HasSubstr(changed));
    UndoStructuredCssForTest(app, sync, text);
    EXPECT_EQ(text.getText(), loaded);
    EXPECT_EQ(app.document().document().source(), authored);
  };
  for (std::string_view ending : {"", "\n", "\n\n", "\r\n"}) {
    check(ending, /*move=*/false);
    check(ending, /*move=*/true);
  }
}

TEST(EditorSyncTest, StructuredCssMoveRepairsInlineEofBeforeAddingSeparators) {
  const auto check = [](std::string_view body, std::string_view item, std::string_view anchor,
                        bool after, std::string_view expected) {
    SCOPED_TRACE(body);
    TextEditor text;
    text.setText(std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg">)svg") +
                 std::string(body) + "</svg>");
    const std::string original = text.getText();
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(original));
    DocumentSyncController sync(original);
    const auto from = FindStructuredCssTarget(app, original, original.find(item));
    const auto to = FindStructuredCssTarget(app, original, original.find(anchor));
    ASSERT_THAT(from, testing::Optional(testing::_));
    ASSERT_THAT(to, testing::Optional(testing::_));
    ASSERT_TRUE(MoveStructuredCss(app, sync, text, *from, *to, after));
    EXPECT_THAT(text.getText(), testing::HasSubstr(expected));
    EXPECT_EQ(app.document().document().source(), text.getText());
    const auto rect = app.document().document().querySelector("#r");
    ASSERT_THAT(rect, testing::Optional(testing::_));
    EXPECT_THAT(rect->getComputedStyle().fill.get(),
                testing::Optional(svg::PaintServer::Solid(css::Color(css::RGBA(255, 0, 0, 255)))));
    UndoStructuredCssForTest(app, sync, text);
    EXPECT_EQ(text.getText(), original);
    EXPECT_EQ(app.document().document().source(), original);
  };
  check(R"svg(<rect id="r" style="fill:red; --x:foo\"/>)svg", "--x:", "fill:red",
        /*after=*/false, R"(--x:foo\fffd; fill:red;)");
  check(R"svg(<rect id="r" style="fill:red; --x:'x&#92;"/>)svg", "fill:red", "--x:",
        /*after=*/true, R"(--x:'x'; fill:red;)");
  check(R"svg(<rect id="r" style="--x:'x&#92;"/><style>#r {fill:red;}</style>)svg",
        "--x:", "fill:red", /*after=*/false, R"(#r {--x:'x'; fill:red;})");
  check(R"svg(<style>#r {fill:red;}</style><rect id="r" style="--x:'x&#92;"/>)svg", "fill:red",
        "--x:", /*after=*/true, R"(--x:'x'; fill:red;)");
}

TEST(EditorSyncTest, StructuredCssMovePreservesXmlEncodedCssSeparator) {
  constexpr std::string_view authored = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
<rect id="r" style="--x:&quot;x&quot;"/>
<circle id="other" style="stroke:blue&#59;"/>
</svg>)svg";
  TextEditor text;
  text.setText(authored);
  const std::string original = text.getText();
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(original));
  DocumentSyncController sync(original);
  const auto stroke = FindStructuredCssTarget(app, original, original.find("stroke:blue"));
  const auto anchor = FindStructuredCssTarget(app, original, original.find("--x:"));
  ASSERT_THAT(stroke, testing::Optional(testing::_));
  ASSERT_THAT(anchor, testing::Optional(testing::_));
  EXPECT_TRUE(stroke->declarationIncludesSemicolon);
  ASSERT_TRUE(MoveStructuredCss(app, sync, text, *stroke, *anchor, /*after=*/true));
  EXPECT_THAT(text.getText(), testing::HasSubstr("--x:&quot;x&quot;; stroke:blue&#59;"));
  EXPECT_EQ(app.document().document().source(), text.getText());
  UndoStructuredCssForTest(app, sync, text);
  EXPECT_EQ(text.getText(), original);
}

TEST(EditorSyncTest, StructuredCssEmptyValueHasAnEditableInsertionPoint) {
  constexpr std::string_view authored = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
<style>rect { --accent: ; fill:var(--accent,red); }</style>
<rect id="r" style="--other: ;"/>
</svg>)svg";
  const auto check = [&](std::string_view name) {
    TextEditor text;
    text.setText(authored);
    const std::string original = text.getText();
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(original));
    DocumentSyncController sync(original);
    const auto start = original.find(name);
    const auto target = FindStructuredCssTarget(app, original, start);
    ASSERT_THAT(target, testing::Optional(testing::_));
    ASSERT_THAT(target->value,
                testing::Optional(SourceByteRange{start + name.size(), start + name.size()}));
    ASSERT_TRUE(ApplyStructuredCssEdit(app, sync, text, *target,
                                       StructuredCssOperation::ReplaceValue, " blue"));
    std::string expected = original;
    expected.insert(start + name.size(), " blue");
    EXPECT_EQ(app.document().document().source(), expected);
    EXPECT_EQ(text.getText(), expected);
    UndoStructuredCssForTest(app, sync, text);
    EXPECT_EQ(text.getText(), original);
  };
  check("--accent:");
  check("--other:");
}

TEST(EditorSyncTest, StructuredCssAppendClosesRecoveredInlineValuesAndUndoesOnce) {
  const auto check = [](std::string_view tail, std::string_view closedTail) {
    SCOPED_TRACE(tail);
    const std::string prefix =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" style="stroke:blue&#59; --note: )svg";
    constexpr std::string_view end = R"svg("/></svg>)svg";
    TextEditor text;
    text.setText(prefix + std::string(tail) + std::string(end));
    const std::string original = text.getText();
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(original));
    DocumentSyncController sync(original);
    // Choose the earlier declaration to ensure appending still repairs the final declaration.
    const auto target = FindStructuredCssTarget(app, original, original.find("stroke:"));
    ASSERT_THAT(target, testing::Optional(testing::_));
    ASSERT_TRUE(ApplyStructuredCssEdit(app, sync, text, *target,
                                       StructuredCssOperation::InsertDeclaration, "fill: red;"));
    const std::string expected =
        prefix + std::string(closedTail) + "; fill: red;" + std::string(end);
    EXPECT_EQ(text.getText(), expected);
    EXPECT_EQ(app.document().document().source(), expected);
    const std::size_t fillOffset = expected.find("fill:");
    const auto fill = FindStructuredCssTarget(app, expected, fillOffset);
    ASSERT_THAT(fill, testing::Optional(testing::_));
    EXPECT_THAT(fill->name, testing::Optional(testing::FieldsAre(fillOffset, fillOffset + 4)));
    const auto rect = app.document().document().querySelector("#r");
    ASSERT_THAT(rect, testing::Optional(testing::_));
    EXPECT_THAT(rect->getComputedStyle().fill.get(),
                testing::Optional(svg::PaintServer::Solid(css::Color(css::RGBA(255, 0, 0, 255)))));
    UndoStructuredCssForTest(app, sync, text);
    EXPECT_EQ(text.getText(), original);
    EXPECT_EQ(app.document().document().source(), original);
  };
  check("var(--x, calc(", "var(--x, calc())");
  check("var(--x, calc(1px))", "var(--x, calc(1px))");
  check("var(--x, [&quot;text&#92;", "var(--x, [&quot;text&quot;])");
  check("value/* comment", "value/* comment*/");
}

TEST(EditorSyncTest, StructuredCssInsertsBeforeDiscardedInlineTail) {
  const auto check = [](std::string_view value, std::string_view editedValue) {
    SCOPED_TRACE(value);
    constexpr std::string_view prefix =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" style=")svg";
    constexpr std::string_view suffix = R"svg("/></svg>)svg";
    TextEditor text;
    text.setText(std::string(prefix) + std::string(value) + std::string(suffix));
    const std::string original = text.getText();
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(original));
    DocumentSyncController sync(original);
    const auto target = FindStructuredCssTarget(app, original, prefix.size());
    ASSERT_THAT(target, testing::Optional(testing::_));
    ASSERT_TRUE(ApplyStructuredCssEdit(app, sync, text, *target,
                                       StructuredCssOperation::InsertDeclaration, "stroke: red"));
    const std::string expected =
        std::string(prefix) + std::string(editedValue) + std::string(suffix);
    EXPECT_EQ(text.getText(), expected);
    EXPECT_EQ(app.document().document().source(), expected);
    const auto rect = app.document().document().querySelector("#r");
    ASSERT_THAT(rect, testing::Optional(testing::_));
    EXPECT_THAT(rect->getComputedStyle().stroke.get(),
                testing::Optional(svg::PaintServer::Solid(css::Color(css::RGBA(255, 0, 0, 255)))));
    UndoStructuredCssForTest(app, sync, text);
    EXPECT_EQ(text.getText(), original);
  };
  check("fill:red&#59; /* pending", "fill:red&#59; stroke: red; /* pending");
  check("/* pending", "stroke: red;/* pending");
  check("fill:red; invalid calc(", "fill:red; stroke: red; invalid calc(");
}

TEST(EditorSyncTest, StructuredCssInsertsBeforeDiscardedEmbeddedTail) {
  const auto check = [](std::string_view styleText, std::string_view editedStyleText) {
    SCOPED_TRACE(styleText);
    constexpr std::string_view prefix = R"svg(<svg xmlns="http://www.w3.org/2000/svg"><style>)svg";
    constexpr std::string_view suffix = R"svg(</style><rect id="r"/></svg>)svg";
    TextEditor text;
    text.setText(std::string(prefix) + std::string(styleText) + std::string(suffix));
    const std::string original = text.getText();
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(original));
    DocumentSyncController sync(original);
    const auto target = FindStructuredCssTarget(app, original, original.find("rect"));
    ASSERT_THAT(target, testing::Optional(testing::_));
    EXPECT_TRUE(CanInsertStructuredCssDeclaration(app, original, *target));
    ASSERT_TRUE(ApplyStructuredCssEdit(app, sync, text, *target,
                                       StructuredCssOperation::InsertDeclaration, "stroke: red"));
    const std::string expected =
        std::string(prefix) + std::string(editedStyleText) + std::string(suffix);
    EXPECT_EQ(text.getText(), expected);
    EXPECT_EQ(app.document().document().source(), expected);
    const auto rect = app.document().document().querySelector("#r");
    ASSERT_THAT(rect, testing::Optional(testing::_));
    EXPECT_THAT(rect->getComputedStyle().stroke.get(),
                testing::Optional(svg::PaintServer::Solid(css::Color(css::RGBA(255, 0, 0, 255)))));
    UndoStructuredCssForTest(app, sync, text);
    EXPECT_EQ(text.getText(), original);
    EXPECT_EQ(app.document().document().source(), original);
  };
  check("rect { fill:red; invalid }", "rect { fill:red; stroke: red; invalid }");
  check("rect { invalid fn(a;b) }", "rect { stroke: red; invalid fn(a;b) }");
  check("rect &#123; fill:red&#59; invalid &#125;",
        "rect &#123; fill:red&#59; stroke: red; invalid &#125;");
  check("<![CDATA[rect { --note:{a;b}; invalid fn(a;b) }]]>",
        "<![CDATA[rect { --note:{a;b}; stroke: red; invalid fn(a;b) }]]>");
}

TEST(EditorSyncTest, StructuredCssDoesNotUseInnerBraceAsTheRuleInsertionPoint) {
  const auto check = [](std::string_view closingBrace) {
    TextEditor text;
    text.setText(
        std::string(
            R"svg(<svg xmlns="http://www.w3.org/2000/svg"><style>rect { --note: {value})svg") +
        std::string(closingBrace) + "</style><rect/></svg>");
    const std::string original = text.getText();
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(original));
    DocumentSyncController sync(original);
    const auto target = FindStructuredCssTarget(app, original, original.find("--note:"));
    if (closingBrace.empty()) {
      EXPECT_FALSE(target.has_value());
      EXPECT_EQ(app.document().document().source(), original);
      EXPECT_FALSE(app.canUndo());
      return;
    }
    ASSERT_THAT(target, testing::Optional(testing::_));
    ASSERT_TRUE(ApplyStructuredCssEdit(app, sync, text, *target,
                                       StructuredCssOperation::InsertDeclaration, "fill: red;"));
    EXPECT_THAT(text.getText(), testing::HasSubstr("rect { --note: {value}; fill: red;}"));
    UndoStructuredCssForTest(app, sync, text);
    EXPECT_EQ(text.getText(), original);
  };
  check("");
  check("}");
}

TEST(EditorSyncTest, StructuredCssEditEscapesXmlAttributeTextAndRejectsCDataTerminator) {
  {
    constexpr std::string_view authored = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
<rect id="r" style="fill: red" width="10" height="10"/>
</svg>)svg";
    TextEditor text;
    text.setText(authored);
    const std::string original = text.getText();
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(original));
    DocumentSyncController sync(original);

    const auto target = FindStructuredCssTarget(app, original, original.find("red"));
    ASSERT_THAT(target, testing::Optional(testing::_));
    ASSERT_TRUE(ApplyStructuredCssEdit(app, sync, text, *target,
                                       StructuredCssOperation::InsertDeclaration,
                                       R"(font-family: "Open Sans" & <tag>)"));
    EXPECT_THAT(text.getText(),
                testing::HasSubstr("font-family: &quot;Open Sans&quot; &amp; &lt;tag&gt;"));
    const auto rect = app.document().document().querySelector("#r");
    ASSERT_THAT(rect, testing::Optional(testing::_));
    EXPECT_THAT(rect->getAttribute("style"),
                testing::Optional(testing::HasSubstr(R"(font-family: "Open Sans" & <tag>)")));
  }

  {
    constexpr std::string_view authored = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
<style>rect { fill: red; }</style>
<rect id="r" width="10" height="10"/>
</svg>)svg";
    TextEditor text;
    text.setText(authored);
    const std::string original = text.getText();
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(original));
    DocumentSyncController sync(original);

    const auto target = FindStructuredCssTarget(app, original, original.find("red"));
    ASSERT_THAT(target, testing::Optional(testing::_));
    ASSERT_TRUE(ApplyStructuredCssEdit(app, sync, text, *target,
                                       StructuredCssOperation::InsertDeclaration,
                                       R"(content: "a < b & c")"));
    EXPECT_THAT(text.getText(), testing::HasSubstr(R"(content: "a &lt; b &amp; c")"));
    const auto style = app.document().document().querySelector("style");
    ASSERT_THAT(style, testing::Optional(testing::_));
  }

  {
    constexpr std::string_view authored = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
<style><![CDATA[rect { fill: red; }]]></style>
<rect id="r" width="10" height="10"/>
</svg>)svg";
    TextEditor text;
    text.setText(authored);
    const std::string original = text.getText();
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(original));
    DocumentSyncController sync(original);

    const auto target = FindStructuredCssTarget(app, original, original.find("red"));
    ASSERT_THAT(target, testing::Optional(testing::_));
    EXPECT_FALSE(ApplyStructuredCssEdit(app, sync, text, *target,
                                        StructuredCssOperation::InsertDeclaration,
                                        R"(content: "a]]>b")"));
    EXPECT_EQ(text.getText(), original);
    ASSERT_TRUE(ApplyStructuredCssEdit(app, sync, text, *target,
                                       StructuredCssOperation::InsertDeclaration,
                                       R"(content: "a < b & c")"));
    EXPECT_THAT(text.getText(), testing::HasSubstr(R"(content: "a < b & c")"));
  }
}

TEST(EditorSyncTest, StructuredSourceEditAppliesThroughXMLDocumentWithoutCommand) {
  constexpr std::string_view kSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" fill="red"/></svg>)";
  constexpr std::string_view kEditedSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" fill="blue"/></svg>)";

  EditorApp app;
  app.setStructuredEditingEnabled(true);
  ASSERT_TRUE(app.loadFromString(kSvg));

  std::string previousSourceText(kSvg);
  std::optional<std::string> lastWritebackSourceText;
  const std::uint64_t previousFrameVersion = app.document().currentFrameVersion();

  const auto dispatch =
      DispatchSourceTextChange(app, kEditedSvg, &previousSourceText, &lastWritebackSourceText);

  EXPECT_TRUE(dispatch.dispatchedMutation);
  EXPECT_FALSE(dispatch.skippedSelfWriteback);
  EXPECT_TRUE(app.document().queue().empty());
  EXPECT_FALSE(app.flushFrame());
  EXPECT_GT(app.document().currentFrameVersion(), previousFrameVersion);
  EXPECT_EQ(app.document().document().source(), kEditedSvg);
  EXPECT_EQ(previousSourceText, kEditedSvg);

  auto rect = app.document().document().querySelector("#r");
  ASSERT_TRUE(rect.has_value());
  std::optional<RcString> fill = rect->getAttribute("fill");
  ASSERT_TRUE(fill.has_value());
  EXPECT_EQ(*fill, RcString("blue"));
}

TEST(EditorSyncTest, StructuredSourceEditInsertsChildElementIncrementally) {
  // Inserting a brand-new child element by typing in the source pane is a
  // *structural* edit. Per #634 ("DOM-aware typing"), it must apply through the
  // incremental XMLDocument path - NOT a full-document ReplaceDocument - and must
  // preserve the entity identity of the untouched sibling, so selection,
  // compositor caches, and references survive the keystroke.
  EditorApp app;
  ASSERT_TRUE(app.structuredEditingEnabled());
  ASSERT_TRUE(app.loadFromString(kTwoRectsSvg));

  const svg::SVGElement firstRect = GetElementByIdOrDie(app.document().document(), "#a");
  const auto firstRectEntity = firstRect.entityHandle().entity();
  const auto secondRectEntity =
      GetElementByIdOrDie(app.document().document(), "#b").entityHandle().entity();

  std::string previousSourceText(kTwoRectsSvg);
  std::optional<std::string> lastWritebackSourceText;
  std::string editedSource(kTwoRectsSvg);
  const std::size_t pos = editedSource.find(R"(<rect id="b")");
  ASSERT_NE(pos, std::string::npos);
  constexpr std::string_view kInserted = R"(<rect id="c" x="70" y="10" width="10" height="10"/>
         )";
  editedSource.insert(pos, kInserted);

  // Drive the precise-offset intent path the live editor uses on a cursor insert.
  std::vector<SourceEditIntent> intents;
  intents.push_back(
      SourceEditIntent{.offset = pos, .removedLength = 0, .replacement = std::string(kInserted)});
  const auto dispatch = DispatchSourceEditIntents(app, intents, editedSource, &previousSourceText,
                                                  &lastWritebackSourceText);

  EXPECT_TRUE(dispatch.dispatchedMutation);
  EXPECT_FALSE(dispatch.skippedSelfWriteback);
  // Incremental: a fallback would queue a ReplaceDocumentCommand, which would make
  // flushFrame() return true. An incremental apply queues nothing.
  EXPECT_TRUE(app.document().queue().empty());
  EXPECT_FALSE(app.flushFrame());

  EXPECT_EQ(app.document().document().source(), editedSource);
  EXPECT_TRUE(app.document().document().querySelector("#c").has_value());
  EXPECT_TRUE(app.document().document().querySelector("#b").has_value());

  // Untouched siblings kept their entities (incremental child-reuse, not regen).
  EXPECT_EQ(GetElementByIdOrDie(app.document().document(), "#a").entityHandle().entity(),
            firstRectEntity);
  EXPECT_EQ(GetElementByIdOrDie(app.document().document(), "#b").entityHandle().entity(),
            secondRectEntity);
}

TEST(EditorSyncTest, TypedElementAndDeletedTextReachTheDocumentWithoutReplacingIt) {
  for (const bool preciseIntent : {true, false}) {
    SCOPED_TRACE(preciseIntent);
    EditorApp app;
    std::string source =
        "<svg xmlns='http://www.w3.org/2000/svg'><g id='g'>\n  \n</g><text id='t'>old</text></svg>";
    ASSERT_TRUE(app.loadFromString(source));
    const svg::SVGElement group = GetElementByIdOrDie(app.document().document(), "#g");
    const svg::SVGElement text = GetElementByIdOrDie(app.document().document(), "#t");
    app.setSelection(group);
    std::string previousSourceText = source;
    const auto generation = app.document().documentGeneration();
    const auto edit = [&](std::size_t offset, std::size_t removedLength,
                          std::string_view replacement) {
      source.replace(offset, removedLength, replacement);
      (void)DispatchSourceEdit(app, preciseIntent,
                               SourceEditIntent{.offset = offset,
                                                .removedLength = removedLength,
                                                .replacement = std::string(replacement)},
                               source, &previousSourceText);
      EXPECT_TRUE(app.document().queue().empty()) << source;
      EXPECT_THAT(app.document().document().source(), testing::Eq(source));
      EXPECT_THAT(app.selectedElement(), testing::Optional(group));
    };

    std::size_t cursor = source.find("\n</g>");
    for (const char character : std::string_view("<rect id='r'/>")) {
      EXPECT_THAT(app.document().document().querySelector("#r"), testing::Eq(std::nullopt));
      edit(cursor++, 0, std::string(1, character));
    }
    EXPECT_THAT(app.document().lastParseError(), testing::Eq(std::nullopt));
    EXPECT_THAT(GetElementByIdOrDie(app.document().document(), "#r").parentElement(),
                testing::Optional(group));

    edit(source.find("old"), 3, "");
    EXPECT_THAT(app.document().lastParseError(), testing::Eq(std::nullopt));
    EXPECT_THAT(text.cast<svg::SVGTextElement>().textContent(), testing::Eq(""));
    edit(source.find("</text>"), 0, "n");
    EXPECT_THAT(app.document().lastParseError(), testing::Eq(std::nullopt));
    EXPECT_THAT(text.cast<svg::SVGTextElement>().textContent(), testing::Eq("n"));
    EXPECT_FALSE(app.flushFrame());
    EXPECT_THAT(app.document().documentGeneration(), testing::Eq(generation));
  }
}

TEST(EditorSyncTest, SelfClosingElementThatGetsContentKeepsTheDocument) {
  for (const bool preciseIntent : {true, false}) {
    SCOPED_TRACE(preciseIntent);
    EditorApp app;
    std::string source = "<svg xmlns='http://www.w3.org/2000/svg'><g id='g'/></svg>";
    ASSERT_TRUE(app.loadFromString(source));
    const svg::SVGElement group = GetElementByIdOrDie(app.document().document(), "#g");
    app.setSelection(group);
    std::string previousSourceText = source;
    const SourceEditIntent intent = ReplaceFirstOrFail(&source, "/>", "><rect id='r'/></g>");
    const auto generation = app.document().documentGeneration();

    (void)DispatchSourceEdit(app, preciseIntent, intent, source, &previousSourceText);

    EXPECT_FALSE(app.flushFrame());
    EXPECT_THAT(app.document().documentGeneration(), testing::Eq(generation));
    EXPECT_THAT(app.document().lastParseError(), testing::Eq(std::nullopt));
    EXPECT_THAT(app.document().document().source(), testing::Eq(source));
    EXPECT_THAT(app.selectedElement(), testing::Optional(group));
    EXPECT_THAT(GetElementByIdOrDie(app.document().document(), "#r").parentElement(),
                testing::Optional(group));
  }
}

TEST(EditorSyncTest, RefusedMarkupInTextDoesNotReadTheDocumentAgain) {
  /// All views refer to string literals.
  struct TestCase {
    std::string_view name;
    std::string_view replacement;
    std::optional<std::size_t> maximumTreeDepth;
  };
  for (const TestCase& test : {
           TestCase{"half-typed element", "a<tspa", std::nullopt},
           TestCase{"element below the depth limit", "a<tspan>b</tspan>", 2},
       }) {
    SCOPED_TRACE(test.name);
    EditorApp app;
    std::string source =
        "<svg xmlns='http://www.w3.org/2000/svg'><text id='t'>old</text><rect id='r'/></svg>";
    ASSERT_TRUE(app.loadFromString(source));
    if (test.maximumTreeDepth) {
      app.document().document().xmlDocument().setSourceEditTreeLimits(1000, *test.maximumTreeDepth);
    }
    const svg::SVGElement text = GetElementByIdOrDie(app.document().document(), "#t");
    app.setSelection(text);
    std::string previousSourceText = source;
    const SourceEditIntent intent = ReplaceFirstOrFail(&source, "old", test.replacement);
    const auto generation = app.document().documentGeneration();

    (void)DispatchSourceEdit(app, /*preciseIntent=*/true, intent, source, &previousSourceText);

    EXPECT_TRUE(app.document().queue().empty());
    EXPECT_FALSE(app.flushFrame());
    EXPECT_THAT(app.document().documentGeneration(), testing::Eq(generation));
    EXPECT_THAT(app.document().lastParseError(), testing::Ne(std::nullopt));
    EXPECT_THAT(app.document().document().source(), testing::Eq(source));
    EXPECT_THAT(app.document().document().querySelector("tspan"), testing::Eq(std::nullopt));
    EXPECT_THAT(text.cast<svg::SVGTextElement>().textContent(), testing::Eq("old"));
    EXPECT_THAT(app.selectedElement(), testing::Optional(text));
  }
}

TEST(EditorSyncTest, StructuredSourceEditDeletesChildElementIncrementally) {
  // Deleting a whole element by selecting its source span and pressing delete is a
  // structural edit; same incremental + identity-preserving contract as the insert.
  EditorApp app;
  ASSERT_TRUE(app.structuredEditingEnabled());
  ASSERT_TRUE(app.loadFromString(kTwoRectsSvg));

  const svg::SVGElement secondRect = GetElementByIdOrDie(app.document().document(), "#b");
  const auto secondRectEntity = secondRect.entityHandle().entity();

  std::string previousSourceText(kTwoRectsSvg);
  std::optional<std::string> lastWritebackSourceText;
  std::string editedSource(kTwoRectsSvg);
  constexpr std::string_view kRectA = R"(<rect id="a" x="10" y="10" width="10" height="10"/>)";
  const std::size_t pos = editedSource.find(kRectA);
  ASSERT_NE(pos, std::string::npos);
  editedSource.erase(pos, kRectA.size());

  // Drive the precise-offset intent path the live editor uses on a cursor delete.
  std::vector<SourceEditIntent> intents;
  intents.push_back(SourceEditIntent{
      .offset = pos, .removedLength = kRectA.size(), .replacement = std::string()});
  const auto dispatch = DispatchSourceEditIntents(app, intents, editedSource, &previousSourceText,
                                                  &lastWritebackSourceText);

  EXPECT_TRUE(dispatch.dispatchedMutation);
  EXPECT_FALSE(dispatch.skippedSelfWriteback);
  EXPECT_TRUE(app.document().queue().empty());
  EXPECT_FALSE(app.flushFrame());

  EXPECT_EQ(app.document().document().source(), editedSource);
  EXPECT_FALSE(app.document().document().querySelector("#a").has_value());

  // The surviving sibling kept its entity.
  const svg::SVGElement reloadedSecondRect = GetElementByIdOrDie(app.document().document(), "#b");
  EXPECT_EQ(reloadedSecondRect.entityHandle().entity(), secondRectEntity);
}

TEST(EditorSyncTest, WholeTextDiffFallbackDoesNotDesyncDomFromSourceOnSimilarSiblingInsert) {
  // When a source change arrives WITHOUT precise SourceEditIntents (e.g. a
  // programmatic setText), DispatchSourceTextChange diffs the whole buffer with
  // BuildSingleSourceTextEdit. Inserting an element textually similar to an
  // adjacent sibling collapses under minimal prefix/suffix diffing into what
  // looks like a single-character `id="b"`->`id="c"` attribute edit. The
  // structured apply must NOT silently rename the existing sibling and drop the
  // new element: the DOM must stay consistent with the (correct) source bytes,
  // falling back to a full reparse if the incremental apply would desync.
  EditorApp app;
  ASSERT_TRUE(app.structuredEditingEnabled());
  ASSERT_TRUE(app.loadFromString(kTwoRectsSvg));

  std::string previousSourceText(kTwoRectsSvg);
  std::optional<std::string> lastWritebackSourceText;
  std::string editedSource(kTwoRectsSvg);
  const std::size_t pos = editedSource.find(R"(<rect id="b")");
  ASSERT_NE(pos, std::string::npos);
  editedSource.insert(pos, R"(<rect id="c" x="70" y="10" width="10" height="10"/>
         )");

  const auto dispatch =
      DispatchSourceTextChange(app, editedSource, &previousSourceText, &lastWritebackSourceText);
  EXPECT_TRUE(dispatch.dispatchedMutation);
  // A desync-detecting fallback may queue a ReplaceDocument; flush it so the DOM
  // reflects the final source either way.
  app.flushFrame();

  EXPECT_EQ(app.document().document().source(), editedSource);
  // All three elements must exist in the live DOM, matching the source bytes.
  EXPECT_TRUE(app.document().document().querySelector("#a").has_value());
  EXPECT_TRUE(app.document().document().querySelector("#b").has_value())
      << "the trailing sibling was dropped from the DOM (renamed to #c by the ambiguous diff)";
  EXPECT_TRUE(app.document().document().querySelector("#c").has_value());
}

TEST(EditorSyncTest, StructuredSourceEditingIsDefaultForNewEditorApps) {
  constexpr std::string_view kSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" fill="red"/></svg>)";
  constexpr std::string_view kEditedSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" fill="blue"/></svg>)";

  EditorApp app;
  ASSERT_TRUE(app.structuredEditingEnabled());
  ASSERT_TRUE(app.loadFromString(kSvg));

  std::string previousSourceText(kSvg);
  std::optional<std::string> lastWritebackSourceText;

  const auto dispatch =
      DispatchSourceTextChange(app, kEditedSvg, &previousSourceText, &lastWritebackSourceText);

  EXPECT_TRUE(dispatch.dispatchedMutation);
  EXPECT_FALSE(dispatch.skippedSelfWriteback);
  EXPECT_TRUE(app.document().queue().empty());
  EXPECT_FALSE(app.flushFrame());
  EXPECT_EQ(app.document().document().source(), kEditedSvg);
}

TEST(EditorSyncTest, StructuredSourceEditingRuntimeOptOutUsesDocumentReplace) {
  constexpr std::string_view kSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" fill="red"/></svg>)";
  constexpr std::string_view kEditedSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" fill="blue"/></svg>)";

  EditorApp app;
  app.setStructuredEditingEnabled(false);
  ASSERT_TRUE(app.loadFromString(kSvg));

  std::string previousSourceText(kSvg);
  std::optional<std::string> lastWritebackSourceText;

  const auto dispatch =
      DispatchSourceTextChange(app, kEditedSvg, &previousSourceText, &lastWritebackSourceText);

  EXPECT_TRUE(dispatch.dispatchedMutation);
  EXPECT_FALSE(dispatch.skippedSelfWriteback);
  EXPECT_FALSE(app.document().queue().empty());
  ASSERT_TRUE(app.flushFrame());
  EXPECT_TRUE(app.document().lastFlushResult().replacedDocument);
  EXPECT_EQ(app.document().document().source(), kEditedSvg);
}

TEST(EditorSyncTest, StructuredMalformedOpeningTagEditDoesNotQueueReplaceDocument) {
  constexpr std::string_view kSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" fill="red"/></svg>)";
  constexpr std::string_view kEditedSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" fill="red/></svg>)";

  EditorApp app;
  app.setStructuredEditingEnabled(true);
  ASSERT_TRUE(app.loadFromString(kSvg));

  std::string previousSourceText(kSvg);
  std::optional<std::string> lastWritebackSourceText;

  const auto dispatch =
      DispatchSourceTextChange(app, kEditedSvg, &previousSourceText, &lastWritebackSourceText);

  EXPECT_TRUE(dispatch.dispatchedMutation);
  EXPECT_FALSE(dispatch.skippedSelfWriteback);
  EXPECT_TRUE(app.document().queue().empty());
  EXPECT_FALSE(app.flushFrame());
  EXPECT_EQ(app.document().document().source(), kEditedSvg);
  ASSERT_TRUE(app.document().lastParseError().has_value());

  auto rect = app.document().document().querySelector("#r");
  ASSERT_TRUE(rect.has_value());
  std::optional<RcString> fill = rect->getAttribute("fill");
  ASSERT_TRUE(fill.has_value());
  EXPECT_EQ(*fill, RcString("red"));
}

TEST(EditorSyncTest, StructuredOpeningTagRecoveryClearsDiagnosticWithoutCommand) {
  constexpr std::string_view kSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" fill="red"/></svg>)";
  constexpr std::string_view kDirtySvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" fill="red/></svg>)";

  EditorApp app;
  app.setStructuredEditingEnabled(true);
  ASSERT_TRUE(app.loadFromString(kSvg));

  std::string previousSourceText(kSvg);
  std::optional<std::string> lastWritebackSourceText;
  ASSERT_TRUE(
      DispatchSourceTextChange(app, kDirtySvg, &previousSourceText, &lastWritebackSourceText)
          .dispatchedMutation);
  ASSERT_TRUE(app.document().lastParseError().has_value());

  const auto dispatch =
      DispatchSourceTextChange(app, kSvg, &previousSourceText, &lastWritebackSourceText);

  EXPECT_TRUE(dispatch.dispatchedMutation);
  EXPECT_FALSE(dispatch.skippedSelfWriteback);
  EXPECT_TRUE(app.document().queue().empty());
  EXPECT_FALSE(app.flushFrame());
  EXPECT_EQ(app.document().document().source(), kSvg);
  EXPECT_EQ(app.document().lastParseError(), std::nullopt);

  auto rect = app.document().document().querySelector("#r");
  ASSERT_TRUE(rect.has_value());
  std::optional<RcString> fill = rect->getAttribute("fill");
  ASSERT_TRUE(fill.has_value());
  EXPECT_EQ(*fill, RcString("red"));
}

TEST(EditorSyncTest, DispatchSourceTextChangeNoOpDoesNotDispatch) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kCircleSvg));

  std::string previousSourceText(kCircleSvg);
  std::optional<std::string> lastWritebackSourceText;

  const auto dispatch =
      DispatchSourceTextChange(app, kCircleSvg, &previousSourceText, &lastWritebackSourceText);

  EXPECT_FALSE(dispatch.dispatchedMutation);
  EXPECT_FALSE(dispatch.skippedSelfWriteback);
  EXPECT_EQ(previousSourceText, kCircleSvg);
  EXPECT_FALSE(lastWritebackSourceText.has_value());
  EXPECT_TRUE(app.document().queue().empty());
}

TEST(EditorSyncTest, DispatchSourceEditIntentsSkipsSelfWritebackEcho) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kCircleSvg));

  std::string previousSourceText(kCircleSvg);
  std::optional<std::string> lastWritebackSourceText{std::string(kCircleAt40Svg)};
  const std::vector<SourceEditIntent> ignoredIntents = {
      SourceEditIntent{.offset = kCircleSvg.size() + 1, .removedLength = 1, .replacement = "x"},
  };

  const auto dispatch = DispatchSourceEditIntents(app, ignoredIntents, kCircleAt40Svg,
                                                  &previousSourceText, &lastWritebackSourceText);

  EXPECT_FALSE(dispatch.dispatchedMutation);
  EXPECT_TRUE(dispatch.skippedSelfWriteback);
  EXPECT_EQ(previousSourceText, kCircleAt40Svg);
  EXPECT_FALSE(lastWritebackSourceText.has_value());
  EXPECT_TRUE(app.document().queue().empty());
}

TEST(EditorSyncTest, DispatchSourceEditIntentsNoOpDoesNotApplyStaleIntent) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kCircleSvg));

  std::string previousSourceText(kCircleSvg);
  std::optional<std::string> lastWritebackSourceText;
  const std::vector<SourceEditIntent> staleIntents = {
      SourceEditIntent{.offset = kCircleSvg.size() + 1, .removedLength = 1, .replacement = "x"},
  };

  const auto dispatch = DispatchSourceEditIntents(app, staleIntents, kCircleSvg,
                                                  &previousSourceText, &lastWritebackSourceText);

  EXPECT_FALSE(dispatch.dispatchedMutation);
  EXPECT_FALSE(dispatch.skippedSelfWriteback);
  EXPECT_EQ(previousSourceText, kCircleSvg);
  EXPECT_TRUE(app.document().queue().empty());
}

TEST(EditorSyncTest, DispatchSourceEditIntentsEmptyListDelegatesToTextChange) {
  constexpr std::string_view kSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" fill="red"/></svg>)";
  constexpr std::string_view kEditedSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" fill="blue"/></svg>)";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));

  std::string previousSourceText(kSvg);
  std::optional<std::string> lastWritebackSourceText;

  const auto dispatch =
      DispatchSourceEditIntents(app, {}, kEditedSvg, &previousSourceText, &lastWritebackSourceText);

  EXPECT_TRUE(dispatch.dispatchedMutation);
  EXPECT_FALSE(dispatch.skippedSelfWriteback);
  EXPECT_TRUE(app.document().queue().empty());
  EXPECT_FALSE(app.flushFrame());
  EXPECT_EQ(app.document().document().source(), kEditedSvg);
  EXPECT_EQ(previousSourceText, kEditedSvg);
}

TEST(EditorSyncTest, DispatchSourceEditIntentsInvalidIntentQueuesDocumentReplace) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kCircleSvg));

  std::string previousSourceText(kCircleSvg);
  std::optional<std::string> lastWritebackSourceText;
  const std::vector<SourceEditIntent> invalidIntents = {
      SourceEditIntent{.offset = kCircleSvg.size() + 1, .removedLength = 1, .replacement = "x"},
  };

  const auto dispatch = DispatchSourceEditIntents(app, invalidIntents, kCircleAt40Svg,
                                                  &previousSourceText, &lastWritebackSourceText);

  EXPECT_TRUE(dispatch.dispatchedMutation);
  EXPECT_FALSE(dispatch.skippedSelfWriteback);
  EXPECT_EQ(previousSourceText, kCircleAt40Svg);
  EXPECT_FALSE(lastWritebackSourceText.has_value());
  EXPECT_FALSE(app.document().queue().empty());
  ASSERT_TRUE(app.flushFrame());
  EXPECT_TRUE(app.document().lastFlushResult().replacedDocument);
  EXPECT_EQ(app.document().document().source(), kCircleAt40Svg);
}

TEST(EditorSyncTest, DispatchSourceEditIntentsStructuredOptOutQueuesDocumentReplace) {
  constexpr std::string_view kSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" fill="red"/></svg>)";
  constexpr std::string_view kEditedSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" fill="blue"/></svg>)";

  EditorApp app;
  app.setStructuredEditingEnabled(false);
  ASSERT_TRUE(app.loadFromString(kSvg));

  const std::size_t redOffset = kSvg.find("red");
  ASSERT_NE(redOffset, std::string_view::npos);
  const std::vector<SourceEditIntent> intents = {
      SourceEditIntent{.offset = redOffset, .removedLength = 3, .replacement = "blue"},
  };
  std::string previousSourceText(kSvg);
  std::optional<std::string> lastWritebackSourceText;

  const auto dispatch = DispatchSourceEditIntents(app, intents, kEditedSvg, &previousSourceText,
                                                  &lastWritebackSourceText);

  EXPECT_TRUE(dispatch.dispatchedMutation);
  EXPECT_FALSE(dispatch.skippedSelfWriteback);
  EXPECT_FALSE(app.document().queue().empty());
  ASSERT_TRUE(app.flushFrame());
  EXPECT_TRUE(app.document().lastFlushResult().replacedDocument);
  EXPECT_EQ(app.document().document().source(), kEditedSvg);
}

TEST(EditorSyncTest, DispatchSourceEditIntentsFinalMismatchQueuesDocumentReplace) {
  constexpr std::string_view kSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" fill="red"/></svg>)";
  constexpr std::string_view kIntentSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" fill="blue"/></svg>)";
  constexpr std::string_view kNewSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" fill="green"/></svg>)";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));

  const std::size_t redOffset = kSvg.find("red");
  ASSERT_NE(redOffset, std::string_view::npos);
  const std::vector<SourceEditIntent> intents = {
      SourceEditIntent{.offset = redOffset, .removedLength = 3, .replacement = "blue"},
  };
  std::string previousSourceText(kSvg);
  std::optional<std::string> lastWritebackSourceText;

  const auto dispatch = DispatchSourceEditIntents(app, intents, kNewSvg, &previousSourceText,
                                                  &lastWritebackSourceText);

  EXPECT_TRUE(dispatch.dispatchedMutation);
  EXPECT_FALSE(dispatch.skippedSelfWriteback);
  EXPECT_EQ(app.document().document().source(), kIntentSvg);
  EXPECT_FALSE(app.document().queue().empty());
  ASSERT_TRUE(app.flushFrame());
  EXPECT_TRUE(app.document().lastFlushResult().replacedDocument);
  EXPECT_EQ(app.document().document().source(), kNewSvg);
  EXPECT_EQ(previousSourceText, kNewSvg);
}

TEST(EditorSyncTest, DispatchSourceEditIntentsAppliesMultipleStructuredEdits) {
  constexpr std::string_view kSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" fill="red" stroke="black"/></svg>)";
  constexpr std::string_view kEditedSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" fill="tan" stroke="green"/></svg>)";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));

  const std::size_t redOffset = kSvg.find("red");
  const std::size_t blackOffset = kSvg.find("black");
  ASSERT_NE(redOffset, std::string_view::npos);
  ASSERT_NE(blackOffset, std::string_view::npos);
  const std::vector<SourceEditIntent> intents = {
      SourceEditIntent{.offset = redOffset, .removedLength = 3, .replacement = "tan"},
      SourceEditIntent{.offset = blackOffset, .removedLength = 5, .replacement = "green"},
  };
  std::string previousSourceText(kSvg);
  std::optional<std::string> lastWritebackSourceText;

  const auto dispatch = DispatchSourceEditIntents(app, intents, kEditedSvg, &previousSourceText,
                                                  &lastWritebackSourceText);

  EXPECT_TRUE(dispatch.dispatchedMutation);
  EXPECT_FALSE(dispatch.skippedSelfWriteback);
  EXPECT_TRUE(app.document().queue().empty());
  EXPECT_FALSE(app.flushFrame());
  EXPECT_EQ(app.document().document().source(), kEditedSvg);
  EXPECT_EQ(previousSourceText, kEditedSvg);

  auto rect = app.document().document().querySelector("#r");
  ASSERT_TRUE(rect.has_value());
  EXPECT_EQ(rect->getAttribute("fill"), std::optional<RcString>(RcString("tan")));
  EXPECT_EQ(rect->getAttribute("stroke"), std::optional<RcString>(RcString("green")));
}

TEST(EditorSyncTest, SelfInitiatedWritebackDoesNotDispatchDuplicateReplaceDocument) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kCircleSvg));

  std::string source(kCircleSvg);
  auto circle = app.document().document().querySelector("#c");
  ASSERT_TRUE(circle.has_value());

  auto patch = buildAttributeWriteback(source, *circle, "transform", "translate(5)");
  ASSERT_TRUE(patch.has_value());
  const auto patchResult = applyPatches(source, {{*patch}});
  ASSERT_EQ(patchResult.applied, 1u);

  std::string previousSourceText(kCircleSvg);
  std::optional<std::string> lastWritebackSourceText;
  QueueSourceWritebackReparse(app, source, &previousSourceText, &lastWritebackSourceText);

  const auto dispatch =
      DispatchSourceTextChange(app, source, &previousSourceText, &lastWritebackSourceText);
  EXPECT_FALSE(dispatch.dispatchedMutation);
  EXPECT_TRUE(dispatch.skippedSelfWriteback);

  auto effective = app.document().queue().flush();
  ASSERT_EQ(effective.effectiveCommands.size(), 1u);
  EXPECT_EQ(effective.effectiveCommands.front().kind, EditorCommand::Kind::ReplaceDocument);
  EXPECT_EQ(effective.effectiveCommands.front().bytes, source);
  EXPECT_TRUE(effective.effectiveCommands.front().preserveUndoOnReparse);
  EXPECT_TRUE(effective.hadReplaceDocument);
  EXPECT_TRUE(effective.preserveUndoOnReparse);
}

TEST(EditorSyncTest, SelectionSurvivesForcedReparseAfterDragWriteback) {
  EditorApp app;
  SelectTool tool;
  ASSERT_TRUE(app.loadFromString(kCircleAt40Svg));

  std::string source(kCircleAt40Svg);
  std::string previousSourceText = source;
  std::optional<std::string> lastWritebackSourceText;

  auto writeback = DragCircleBy(app, tool, Vector2d(40.0, 40.0), 5.0);
  ASSERT_TRUE(writeback.has_value());
  ASSERT_TRUE(QueueDragWritebackReparse(app, &source, &previousSourceText, &lastWritebackSourceText,
                                        *writeback));

  const auto dispatch =
      DispatchSourceTextChange(app, source, &previousSourceText, &lastWritebackSourceText);
  EXPECT_FALSE(dispatch.dispatchedMutation);
  EXPECT_TRUE(dispatch.skippedSelfWriteback);
  ASSERT_TRUE(app.flushFrame());

  ASSERT_TRUE(app.hasSelection());
  ASSERT_TRUE(app.selectedElement().has_value());
  EXPECT_EQ(app.selectedElement()->id(), "c");
  EXPECT_EQ(app.selectedElement()->cast<svg::SVGGraphicsElement>().transform().data[4], 5.0);
}

TEST(EditorSyncTest, SelectionRemapsByIdAcrossStructuralSourceEdit) {
  EditorApp app;
  ASSERT_TRUE(
      app.loadFromString("<svg xmlns=\"http://www.w3.org/2000/svg\"><g/><circle id=\"c\"/></svg>"));

  const svg::SVGElement circle = GetElementByIdOrDie(app.document().document(), "#c");
  app.setSelection(circle);

  app.applyMutation(EditorCommand::ReplaceDocumentCommand(
      "<svg xmlns=\"http://www.w3.org/2000/svg\"><rect/><g/><circle id=\"c\"/></svg>"));
  ASSERT_TRUE(app.flushFrame());
  ASSERT_TRUE(app.hasSelection());
  EXPECT_EQ(app.selectedElement()->id(), "c");
}

TEST(EditorSyncTest, SelectionClearsAndDisplayedBoundsClearWhenElementDisappears) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kCircleAt40Svg));

  const svg::SVGElement circle = GetElementByIdOrDie(app.document().document(), "#c");
  app.setSelection(circle);

  SelectionBoundsCache cache;
  const std::uint64_t initialVersion = app.document().currentFrameVersion();
  RefreshSelectionBoundsCache(cache, std::span<const svg::SVGElement>(app.selectedElements()),
                              initialVersion, initialVersion);
  ASSERT_FALSE(cache.displayedBoundsDoc.empty());

  app.applyMutation(
      EditorCommand::ReplaceDocumentCommand("<svg xmlns=\"http://www.w3.org/2000/svg\"/>"));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_FALSE(app.hasSelection());

  RefreshSelectionBoundsCache(cache, std::span<const svg::SVGElement>(app.selectedElements()),
                              app.document().currentFrameVersion(), initialVersion);
  EXPECT_TRUE(cache.displayedBoundsDoc.empty());
}

// Interleave of drag + source-pane edit + undo. The user:
//   1. Drags a shape (mutates DOM directly each frame).
//   2. The drag-release writeback fires, patching the source text.
//   3. The user types a character in the source pane - triggers a
//      full reparse that destroys every entity id the undo timeline's
//      `UndoSnapshot` references.
//   4. User hits Cmd+Z expecting their drag to undo.
//
// The undo path in `EditorApp::undo` re-applies the pre-drag
// `transform` via a `SetTransformCommand`. The snapshot holds the
// element's HANDLE (a post-reparse dangling reference). Without
// rehydration (matching the snapshot's `writebackTarget` against the
// current DOM), the undo silently does nothing or crashes.
//
// This test documents the invariant. `EditorApp::undo` rehydrates a stale
// `UndoSnapshot::element` by resolving `snapshot.writebackTarget` against the
// live post-reparse document (see `ResolveSnapshotElement` in EditorApp.cc)
// before replaying the transform, so the drag survives the reparse. This is
// the same rehydration story as `SelectionRemapsByIdAcrossStructuralSourceEdit`,
// but for the undo timeline instead of the selection.
TEST(EditorSyncTest, DragThenSourceEditThenUndoReplaysAgainstFreshlyParsedElement) {
  constexpr std::string_view kSvg = R"svg(<?xml version="1.0" encoding="UTF-8"?>
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <rect id="r" x="10" y="10" width="20" height="20" fill="red"/>
</svg>
)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  app.setCleanSourceText(kSvg);

  auto rect = app.document().document().querySelector("#r");
  ASSERT_TRUE(rect.has_value());

  const Transform2d before = Transform2d();
  const Transform2d after = Transform2d::Translate(Vector2d(25.0, 0.0));
  rect->cast<svg::SVGGraphicsElement>().setTransform(after);
  UndoSnapshot beforeSnapshot{.element = *rect,
                              .transform = before,
                              .writebackTarget = captureAttributeWritebackTarget(*rect)};
  UndoSnapshot afterSnapshot{.element = *rect,
                             .transform = after,
                             .writebackTarget = captureAttributeWritebackTarget(*rect)};
  app.undoTimeline().record("Drag r", std::move(beforeSnapshot), std::move(afterSnapshot));

  ASSERT_TRUE(app.canUndo());

  constexpr std::string_view kSvgAfterEdit = R"svg(<?xml version="1.0" encoding="UTF-8"?>
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <rect id="r" x="10" y="10" width="20" height="20" fill="blue" transform="translate(25,0)"/>
</svg>
)svg";
  app.applyMutation(EditorCommand::ReplaceDocumentCommand(std::string(kSvgAfterEdit),
                                                          /*preserveUndoOnReparse=*/true));
  ASSERT_TRUE(app.flushFrame());
  ASSERT_TRUE(app.document().lastFlushResult().preserveUndoOnReparse);

  app.undo();
  ASSERT_TRUE(app.flushFrame());

  auto rectAfterUndo = app.document().document().querySelector("#r");
  ASSERT_TRUE(rectAfterUndo.has_value());
  const Transform2d finalTransform = rectAfterUndo->cast<svg::SVGGraphicsElement>().transform();
  EXPECT_TRUE(finalTransform.isIdentity())
      << "undo after source-pane reparse failed to roll back the drag - snapshot dangled";
}

// Companion to `DragThenSourceEditThenUndoReplaysAgainstFreshlyParsedElement`,
// covering the failure side of rehydration: a structural edit (element
// deletion) after the snapshot was captured means the snapshot's
// `writebackTarget` can no longer resolve in the reparsed document.
// `ApplyTimelineSnapshot`/`ResolveSnapshotElement` in EditorApp.cc must skip
// this entry gracefully - it must NOT fall back to dereferencing the stale
// pre-reparse `snapshot.element` (which would otherwise risk applying a
// mutation, or computing a writeback target, against an orphaned document
// disconnected from what the user is looking at).
TEST(EditorSyncTest, UndoSkipsGracefullyWhenSnapshotTargetNoLongerResolvesAfterReparse) {
  constexpr std::string_view kSvg = R"svg(<?xml version="1.0" encoding="UTF-8"?>
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <rect id="r" x="10" y="10" width="20" height="20" fill="red"/>
</svg>
)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  app.setCleanSourceText(kSvg);

  auto rect = app.document().document().querySelector("#r");
  ASSERT_TRUE(rect.has_value());

  const Transform2d before = Transform2d();
  const Transform2d after = Transform2d::Translate(Vector2d(25.0, 0.0));
  rect->cast<svg::SVGGraphicsElement>().setTransform(after);
  UndoSnapshot beforeSnapshot{.element = *rect,
                              .transform = before,
                              .writebackTarget = captureAttributeWritebackTarget(*rect)};
  UndoSnapshot afterSnapshot{.element = *rect,
                             .transform = after,
                             .writebackTarget = captureAttributeWritebackTarget(*rect)};
  ASSERT_TRUE(beforeSnapshot.writebackTarget.has_value());
  app.undoTimeline().record("Drag r", std::move(beforeSnapshot), std::move(afterSnapshot));

  ASSERT_TRUE(app.canUndo());

  // Structural edit deletes `#r` entirely - the writeback target this undo
  // entry captured can never resolve again.
  constexpr std::string_view kSvgAfterDelete = R"svg(<?xml version="1.0" encoding="UTF-8"?>
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
</svg>
)svg";
  app.applyMutation(EditorCommand::ReplaceDocumentCommand(std::string(kSvgAfterDelete),
                                                          /*preserveUndoOnReparse=*/true));
  ASSERT_TRUE(app.flushFrame());

  // Must not crash, and must not resurrect `#r` or otherwise touch the live
  // (now-empty) document - the entry is skipped as unresolvable, so nothing
  // is queued and this is a no-op flush.
  app.undo();
  EXPECT_FALSE(app.flushFrame());

  EXPECT_FALSE(app.document().document().querySelector("#r").has_value());
}

// An incremental apply commits its source bytes before reparsing, so a failed fragment reparse
// records an unreparsed span while the source itself is already valid. Nothing forces a later
// edit to cover that span, so the editor must reconcile against a fresh parse whenever the new
// source parses: otherwise emptying an element's text in the source pane leaves a stale DOM
// behind valid source, and every consumer that fails closed on staleness (viewport export)
// stays refused until the document is reloaded.
TEST(EditorSyncTest, EmptiedTextInSourcePaneRemountsStaleTreeSoExportSucceeds) {
  constexpr std::string_view kSource =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"100\" height=\"100\">"
      "<text id=\"t\" x=\"10\" y=\"20\">hello</text>"
      "</svg>";
  constexpr std::string_view kEmptiedSource =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"100\" height=\"100\">"
      "<text id=\"t\" x=\"10\" y=\"20\"></text>"
      "</svg>";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSource));

  std::string previousSourceText(kSource);
  std::optional<std::string> lastWritebackSourceText;

  // A structured apply that handles the edit in place queues no mutation, so the flush is
  // best-effort here rather than an assertion about which path handled the keystroke.
  DispatchSourceTextChange(app, kEmptiedSource, &previousSourceText, &lastWritebackSourceText);
  (void)app.flushFrame();

  EXPECT_EQ(app.document().document().source(), kEmptiedSource);
  EXPECT_FALSE(app.document().document().xmlDocument().sourceDiagnostic().has_value())
      << "valid source must leave no unreparsed span behind";

  ViewportState viewport;
  viewport.paneOrigin = Vector2d::Zero();
  viewport.paneSize = Vector2d(100.0, 100.0);
  const Result<std::string, std::string> exported =
      ExportViewportAsSvg(app.document().document(), viewport,
                          Recti(Vector2i(0, 0), Vector2i(100, 100)), ViewportExportOptions());
  EXPECT_TRUE(exported.ok()) << exported.error;
}

constexpr std::string_view kForeignNamespaceUri = "http://example.test/foreign";
constexpr std::string_view kSvgNamespaceUri = "http://www.w3.org/2000/svg";

constexpr std::string_view kRedPngHref =
    "href=\"data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAYAAABytg0kAAAAEUlEQVR42mP4"
    "z8DwH4QZYAwAR8oH+Rq28akAAAAASUVORK5CYII=\"";

// A namespace edit that moves an `<image>` and a `<use>` into the SVG namespace builds them in
// place, with no document reparse: the red image fills the left half and the used green swatch
// the right half.
TEST(EditorSyncTest, NamespaceRebindBuildsTypedElementsWithoutReparse) {
  const std::string foreignSvg =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" xmlns:x=\"http://example.test/foreign\" "
      "width=\"16\" height=\"12\"><defs><rect id=\"swatch\" width=\"8\" height=\"12\" "
      "fill=\"green\"/></defs><x:image id=\"picture\" width=\"8\" height=\"12\" " +
      std::string(kRedPngHref) + "/><x:use id=\"copy\" x=\"8\" href=\"#swatch\"/></svg>";
  const std::string expectedSvg =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"16\" height=\"12\"><defs><rect "
      "id=\"swatch\" width=\"8\" height=\"12\" fill=\"green\"/></defs><image width=\"8\" "
      "height=\"12\" " +
      std::string(kRedPngHref) + "/><use x=\"8\" href=\"#swatch\"/></svg>";
  svg::SVGDocument expectedDocument = ParseOrDie(expectedSvg);
  const svg::RendererBitmap expected = RenderDocument(expectedDocument);
  ASSERT_THAT(svg::test::PixelAt(expected, 2, 6), testing::ElementsAre(255, 0, 0, 255));
  ASSERT_THAT(svg::test::PixelAt(expected, 12, 6), testing::ElementsAre(0, 128, 0, 255));

  for (const bool preciseIntent : {true, false}) {
    SCOPED_TRACE(preciseIntent ? "source edit intents" : "whole-text diff");
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(foreignSvg));
    ASSERT_EQ(GetElementByIdOrDie(app.document().document(), "#picture").type(),
              svg::ElementType::Unknown);
    const auto pictureEntity =
        GetElementByIdOrDie(app.document().document(), "#picture").entityHandle().entity();
    const auto swatchEntity =
        GetElementByIdOrDie(app.document().document(), "#swatch").entityHandle().entity();

    std::string previousSourceText(foreignSvg);
    std::string editedSource(foreignSvg);
    const SourceEditIntent intent =
        ReplaceFirstOrFail(&editedSource, kForeignNamespaceUri, kSvgNamespaceUri);
    const auto dispatch =
        DispatchSourceEdit(app, preciseIntent, intent, editedSource, &previousSourceText);

    EXPECT_TRUE(dispatch.dispatchedMutation);
    // Incremental: a document reparse would queue a ReplaceDocumentCommand.
    EXPECT_TRUE(app.document().queue().empty());
    EXPECT_FALSE(app.flushFrame());
    EXPECT_EQ(app.document().document().source(), editedSource);
    const svg::SVGElement picture = GetElementByIdOrDie(app.document().document(), "#picture");
    EXPECT_EQ(picture.type(), svg::ElementType::Image);
    EXPECT_EQ(picture.entityHandle().entity(), pictureEntity);
    EXPECT_EQ(GetElementByIdOrDie(app.document().document(), "#copy").type(),
              svg::ElementType::Use);
    EXPECT_EQ(GetElementByIdOrDie(app.document().document(), "#swatch").entityHandle().entity(),
              swatchEntity);
    tests::CompareBitmapToBitmap(
        RenderDocument(app.document().document()), expected,
        preciseIntent ? "namespace_rebind_through_intents" : "namespace_rebind_through_text_diff",
        tests::PixelmatchIdentityParams());
  }
}

TEST(EditorSyncTest, NamespaceRebindKeepsElementsTheProjectionBuildsIncremental) {
  constexpr std::string_view kForeignSvg =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" xmlns:x=\"http://example.test/foreign\" "
      "width=\"16\" height=\"12\"><x:rect id=\"shape\" width=\"16\" height=\"12\" "
      "fill=\"green\"/></svg>";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kForeignSvg));
  const auto shapeEntity =
      GetElementByIdOrDie(app.document().document(), "#shape").entityHandle().entity();

  std::string previousSourceText(kForeignSvg);
  std::string editedSource(kForeignSvg);
  const SourceEditIntent intent =
      ReplaceFirstOrFail(&editedSource, kForeignNamespaceUri, kSvgNamespaceUri);
  const auto dispatch =
      DispatchSourceEdit(app, /*preciseIntent=*/true, intent, editedSource, &previousSourceText);

  EXPECT_TRUE(dispatch.dispatchedMutation);
  // Incremental: a document reparse would queue a ReplaceDocumentCommand.
  EXPECT_TRUE(app.document().queue().empty());
  EXPECT_FALSE(app.flushFrame());
  EXPECT_EQ(app.document().document().source(), editedSource);
  const svg::SVGElement shape = GetElementByIdOrDie(app.document().document(), "#shape");
  EXPECT_EQ(shape.type(), svg::ElementType::Rect);
  EXPECT_EQ(shape.entityHandle().entity(), shapeEntity);
}

// A source insertion of an `<image>` builds it incrementally, with no document reparse, and the
// untouched sibling keeps its entity.
TEST(EditorSyncTest, SourceInsertedImageBuildsWithoutReparse) {
  constexpr std::string_view kSvg =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"16\" height=\"12\">"
      "<g id=\"host\"><rect id=\"old\" width=\"4\" height=\"4\"/>"
      "<rect id=\"kept\" x=\"8\" width=\"8\" height=\"12\" fill=\"green\"/></g></svg>";
  const std::string expectedSvg =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"16\" height=\"12\"><g><image width=\"8\" "
      "height=\"12\" " +
      std::string(kRedPngHref) +
      "/><rect x=\"8\" width=\"8\" height=\"12\" fill=\"green\"/></g></svg>";
  svg::SVGDocument expectedDocument = ParseOrDie(expectedSvg);
  const svg::RendererBitmap expected = RenderDocument(expectedDocument);
  ASSERT_THAT(svg::test::PixelAt(expected, 2, 6), testing::ElementsAre(255, 0, 0, 255));

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  const auto keptEntity =
      GetElementByIdOrDie(app.document().document(), "#kept").entityHandle().entity();

  std::string previousSourceText(kSvg);
  std::string editedSource(kSvg);
  const SourceEditIntent intent = ReplaceFirstOrFail(
      &editedSource, "<rect id=\"old\" width=\"4\" height=\"4\"/>",
      "<image id=\"picture\" width=\"8\" height=\"12\" " + std::string(kRedPngHref) + "/>");
  const auto dispatch =
      DispatchSourceEdit(app, /*preciseIntent=*/true, intent, editedSource, &previousSourceText);

  EXPECT_TRUE(dispatch.dispatchedMutation);
  // Incremental: a document reparse would queue a ReplaceDocumentCommand.
  EXPECT_TRUE(app.document().queue().empty());
  EXPECT_FALSE(app.flushFrame());
  EXPECT_EQ(app.document().document().source(), editedSource);
  EXPECT_EQ(GetElementByIdOrDie(app.document().document(), "#picture").type(),
            svg::ElementType::Image);
  EXPECT_EQ(GetElementByIdOrDie(app.document().document(), "#kept").entityHandle().entity(),
            keptEntity);
  tests::CompareBitmapToBitmap(RenderDocument(app.document().document()), expected,
                               "source_inserted_image", tests::PixelmatchIdentityParams());
}

TEST(EditorSyncTest, TagRenameKeepsCustomEntityPaintOnTheActualSvgDocument) {
  constexpr std::string_view kSvg =
      R"(<!DOCTYPE svg [<!ENTITY paint "red"><!ENTITY label "Hi">]><svg xmlns="http://www.w3.org/2000/svg" width="16" height="12"><rect id="shape" width="10" height="10" cx="5" cy="5" r="4" fill="&paint;"/><text id="label" x="12" y="11">&label;</text></svg>)";
  for (const bool preciseIntent : {true, false}) {
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(kSvg));
    const auto label = GetElementByIdOrDie(app.document().document(), "#label");
    app.setSelection(label);
    const auto priorBefore = captureAttributeSnapshot(label, "data-prior", std::nullopt);
    ASSERT_TRUE(app.setAttributeOnSelection("data-prior", "kept"));
    ASSERT_TRUE(app.flushFrame());
    app.undoTimeline().record("Earlier edit", priorBefore,
                              captureAttributeSnapshot(label, "data-prior", "kept"));
    const auto historyBefore = app.undoTimeline().entryCount();
    const std::string before(app.document().document().source());
    app.recordDocumentSourceUndoOnNextFlush("Rename", label, before, true);
    const std::size_t offset = before.find("<rect") + 1;
    std::string source(before);
    source.replace(offset, 4, "circle");
    std::string previous(before);
    const SourceEditIntent edit{.offset = offset, .removedLength = 4, .replacement = "circle"};
    const auto parseBefore = xml::internal::PublicParseInvocationCountForTesting();
    EXPECT_TRUE(DispatchSourceEdit(app, preciseIntent, edit, source, &previous).dispatchedMutation);
    EXPECT_FALSE(app.document().queue().empty())
        << "Entity documents use established full recovery";
    EXPECT_THAT(GetElementByIdOrDie(app.document().document(), "#shape").getAttribute("fill"),
                testing::Optional(testing::Eq("red")));
    ASSERT_TRUE(app.flushFrame());
    EXPECT_THAT(xml::internal::PublicParseInvocationCountForTesting() - parseBefore,
                testing::Eq(1u));
    EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(historyBefore + 1));
    EXPECT_THAT(app.document().document().source(), testing::Eq(source));
    EXPECT_THAT(app.document().document().xmlDocument().sourceDiagnostic(),
                testing::Eq(std::nullopt));
    EXPECT_THAT(GetElementByIdOrDie(app.document().document(), "#shape").getAttribute("fill"),
                testing::Optional(testing::Eq("red")));
    EXPECT_THAT(GetElementByIdOrDie(app.document().document(), "#label")
                    .cast<svg::SVGTextElement>()
                    .textContent(),
                testing::Eq("Hi"));
    EXPECT_THAT(app.selectedElements(),
                testing::ElementsAre(GetElementByIdOrDie(app.document().document(), "#label")));
    EXPECT_THAT(svg::test::PixelAt(RenderDocument(app.document().document()), 5, 5),
                testing::ElementsAre(255, 0, 0, 255));
    app.undo();
    ASSERT_TRUE(app.flushFrame());
    EXPECT_THAT(app.document().document().source(), testing::Eq(before));
    EXPECT_THAT(GetElementByIdOrDie(app.document().document(), "#shape").type(),
                testing::Eq(svg::ElementType::Rect));
    app.redo();
    ASSERT_TRUE(app.flushFrame());
    EXPECT_THAT(app.document().document().source(), testing::Eq(source));
    EXPECT_THAT(GetElementByIdOrDie(app.document().document(), "#shape").type(),
                testing::Eq(svg::ElementType::Circle));
  }
}

TEST(EditorSyncTest,
     RestrictiveEntityPolicyLeavesDraftAndLastValidProjectionWithoutDefaultRecovery) {
  constexpr std::string_view kSvg =
      R"(<!DOCTYPE svg [<!ENTITY paint "red">]><svg xmlns="http://www.w3.org/2000/svg"><rect id="shape" fill="&paint;"/></svg>)";
  for (const bool preciseIntent : {true, false}) {
    xml::XMLParser::Options policy;
    policy.parseCustomEntities = true;
    policy.maxEntitySubstitutions = 1;
    auto xmlResult = xml::XMLParser::Parse(kSvg, policy);
    ASSERT_TRUE(xmlResult.hasResult());
    ParseWarningSink sink;
    auto svgResult = svg::parser::SVGParser::ParseXMLDocument(std::move(xmlResult.result()), sink);
    ASSERT_TRUE(svgResult.hasResult());
    EditorApp app;
    app.document().setDocument(std::move(svgResult.result()));
    const auto original = app.document().document();
    const auto generation = app.document().documentGeneration();
    const std::size_t offset = kSvg.find("<rect") + 1;
    std::string source(kSvg);
    source.replace(offset, 4, "circle stroke='&paint;'");
    std::string previous(kSvg);
    const SourceEditIntent edit{
        .offset = offset, .removedLength = 4, .replacement = "circle stroke='&paint;'"};
    const auto count = xml::internal::PublicParseInvocationCountForTesting();
    EXPECT_TRUE(DispatchSourceEdit(app, preciseIntent, edit, source, &previous).dispatchedMutation);
    EXPECT_TRUE(app.document().queue().empty());
    (void)app.flushFrame();
    EXPECT_THAT(xml::internal::PublicParseInvocationCountForTesting(), testing::Eq(count));
    EXPECT_THAT(app.document().document(), testing::Eq(original));
    EXPECT_THAT(app.document().documentGeneration(), testing::Eq(generation));
    EXPECT_THAT(app.document().document().source(), testing::Eq(source));
    EXPECT_THAT(app.document().document().xmlDocument().sourceDiagnostic(),
                testing::Ne(std::nullopt));
    EXPECT_THAT(GetElementByIdOrDie(app.document().document(), "#shape").getAttribute("fill"),
                testing::Optional(testing::Eq("red")));
    EXPECT_THAT(GetElementByIdOrDie(app.document().document(), "#shape").type(),
                testing::Eq(svg::ElementType::Rect));
    const auto options = xml::XMLParser::SourceOptions(app.document().document().xmlDocument());
    ASSERT_THAT(options, testing::Ne(std::nullopt));
    EXPECT_THAT(options->maxEntitySubstitutions, testing::Eq(1u));
  }
}

TEST(EditorSyncTest, EntityIntentBatchQueuesAtMostOneOriginalPolicyRecovery) {
  constexpr std::string_view kSvg =
      R"(<!DOCTYPE svg [<!ENTITY paint "red">]><svg xmlns="http://www.w3.org/2000/svg"><rect id="shape" fill="&paint;"/></svg>)";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  std::vector<SourceEditIntent> intents;
  std::string source(kSvg);
  for (int i = 0; i < 100; ++i) {
    const std::size_t position = source.find("/>");
    intents.push_back(SourceEditIntent{.offset = position, .removedLength = 0, .replacement = " "});
    source.insert(position, " ");
  }
  std::string previous(kSvg);
  std::optional<std::string> writeback;
  const auto before = xml::internal::PublicParseInvocationCountForTesting();
  const auto began = std::chrono::steady_clock::now();
  EXPECT_TRUE(
      DispatchSourceEditIntents(app, intents, source, &previous, &writeback).dispatchedMutation);
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(xml::internal::PublicParseInvocationCountForTesting() - before, testing::Eq(1u));
  RecordProperty("entity_batch_input_bytes", std::to_string(source.size()));
  RecordProperty("entity_batch_parse_calls", "1");
  RecordProperty("entity_batch_recovery_us",
                 std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::steady_clock::now() - began)
                                    .count()));
  EXPECT_THAT(app.document().document().source(), testing::Eq(source));
  EXPECT_THAT(app.document().document().xmlDocument().sourceDiagnostic(),
              testing::Eq(std::nullopt));
}

TEST(EditorSyncTest, ChangedRecoveryPolicyRefusesAtQueueAndFlushWithoutReplacementEffects) {
  constexpr std::string_view kSvg =
      R"(<!DOCTYPE svg [<!ENTITY paint "red">]><svg xmlns="http://www.w3.org/2000/svg"><rect id="shape" fill="&paint;"/></svg>)";
  for (int mode = 0; mode < 6; ++mode) {
    for (const bool afterQueue : {false, true}) {
      SCOPED_TRACE(testing::Message() << "mode=" << mode << " afterQueue=" << afterQueue);
      EditorApp app;
      ASSERT_TRUE(app.loadFromString(kSvg));
      const auto shape = GetElementByIdOrDie(app.document().document(), "#shape");
      app.setSelection(shape);
      const auto priorBefore = captureAttributeSnapshot(shape, "data-prior", std::nullopt);
      ASSERT_TRUE(app.setAttributeOnSelection("data-prior", "kept"));
      ASSERT_TRUE(app.flushFrame());
      app.undoTimeline().record("Earlier edit", priorBefore,
                                captureAttributeSnapshot(shape, "data-prior", "kept"));
      const std::string before(app.document().document().source());
      const auto generation = app.document().documentGeneration();
      const auto history = app.undoTimeline().entryCount();
      int callbacks = 0;
      if (!afterQueue) {
        svg::test::ChangeSourceRecoveryPolicy(app.document().document(), mode, callbacks);
      }
      std::string source(before);
      const auto offset = source.find("<rect") + 1;
      source.replace(offset, 4, "circle");
      std::string previous(before);
      const auto parses = xml::internal::PublicParseInvocationCountForTesting();
      app.recordDocumentSourceUndoOnNextFlush("Rename", shape, before, true);
      EXPECT_TRUE(
          DispatchSourceEdit(
              app, true,
              SourceEditIntent{.offset = offset, .removedLength = 4, .replacement = "circle"},
              source, &previous)
              .dispatchedMutation);
      if (afterQueue) {
        svg::test::ChangeSourceRecoveryPolicy(app.document().document(), mode, callbacks);
      }
      EXPECT_FALSE(app.flushFrame());
      EXPECT_FALSE(app.document().lastFlushResult().replacedDocument);
      EXPECT_FALSE(app.document().lastFlushResult().appliedCommands);
      EXPECT_THAT(app.document().documentGeneration(), testing::Eq(generation));
      // The user's changed raw draft remains one undoable source edit; recovery adds no reset.
      EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(history + 1));
      EXPECT_THAT(xml::internal::PublicParseInvocationCountForTesting(), testing::Eq(parses));
      EXPECT_THAT(callbacks, testing::Eq(0));
      EXPECT_THAT(app.document().document().source(), testing::Eq(source));
      EXPECT_THAT(app.selectedElements(), testing::ElementsAre(shape));
      EXPECT_THAT(shape.getAttribute("fill"), testing::Optional(testing::Eq("red")));
      EXPECT_THAT(shape.type(), testing::Eq(svg::ElementType::Rect));
      EXPECT_THAT(app.document().document().xmlDocument().sourceDiagnostic(),
                  testing::Ne(std::nullopt));
    }
  }
}

TEST(EditorSyncTest, RefusedRecoveryKeepsEarlierValidCommandsBeforeCoalescing) {
  const std::string before =
      R"(<!DOCTYPE svg [<!ENTITY paint "red">]><svg xmlns="http://www.w3.org/2000/svg"><rect id="shape" fill="&paint;"/></svg>)";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(before));
  const auto shape = GetElementByIdOrDie(app.document().document(), "#shape");
  app.applyMutation(
      EditorCommand::SetTransformCommand(shape, Transform2d::Translate(Vector2d(7, 9))));
  const auto offset = before.find("<rect") + 1;
  std::string source(before);
  source.replace(offset, 4, "circle");
  std::string previous(before);
  EXPECT_TRUE(DispatchSourceEdit(
                  app, true,
                  SourceEditIntent{.offset = offset, .removedLength = 4, .replacement = "circle"},
                  source, &previous)
                  .dispatchedMutation);
  int callbacks = 0;
  svg::test::ChangeSourceRecoveryPolicy(app.document().document(), 1, callbacks);
  ASSERT_TRUE(app.flushFrame());
  EXPECT_FALSE(app.document().lastFlushResult().replacedDocument);
  EXPECT_TRUE(app.document().lastFlushResult().onlyTransformCommands);
  EXPECT_THAT(shape.cast<svg::SVGGraphicsElement>().transform(),
              testing::Eq(Transform2d::Translate(Vector2d(7, 9))));
  EXPECT_THAT(shape.type(), testing::Eq(svg::ElementType::Rect));
}

TEST(EditorSyncTest, NewerRawDraftInvalidatesQueuedRecoveryWithoutParsing) {
  const std::string before =
      R"(<!DOCTYPE svg [<!ENTITY paint "red">]><svg xmlns="http://www.w3.org/2000/svg"><rect id="shape" fill="&paint;"/></svg>)";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(before));
  const auto offset = before.find("<rect") + 1;
  std::string source(before);
  source.replace(offset, 4, "circle");
  std::string previous(before);
  EXPECT_TRUE(DispatchSourceEdit(
                  app, true,
                  SourceEditIntent{.offset = offset, .removedLength = 4, .replacement = "circle"},
                  source, &previous)
                  .dispatchedMutation);
  auto document = app.document().document().xmlDocument();
  const auto end = document.source().size();
  ASSERT_TRUE(document
                  .applySourceEdit(xml::XMLEditIntent{
                      .range = SourceRange{FileOffset::Offset(end), FileOffset::Offset(end)},
                      .replacement = " ",
                      .sourceVersion = document.sourceVersion()})
                  .applied);
  const auto parses = xml::internal::PublicParseInvocationCountForTesting();
  EXPECT_FALSE(app.flushFrame());
  EXPECT_THAT(xml::internal::PublicParseInvocationCountForTesting(), testing::Eq(parses));
  EXPECT_THAT(app.document().document().source(), testing::Eq(source + " "));
  EXPECT_THAT(GetElementByIdOrDie(app.document().document(), "#shape").type(),
              testing::Eq(svg::ElementType::Rect));
}

TEST(EditorSyncTest, LatestValidRecoveryCoalescesToOneParse) {
  const std::string before =
      R"(<!DOCTYPE svg [<!ENTITY paint "red">]><svg xmlns="http://www.w3.org/2000/svg"><rect id="shape" fill="&paint;"/></svg>)";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(before));
  const auto offset = before.find("<rect") + 1;
  std::string previous(before);
  std::string source(before);
  const auto parses = xml::internal::PublicParseInvocationCountForTesting();
  for (const std::string name : {"circle", "ellipse"}) {
    const auto oldLength = source.find(' ', offset) - offset;
    source.replace(offset, oldLength, name);
    EXPECT_TRUE(
        DispatchSourceEdit(
            app, true,
            SourceEditIntent{.offset = offset, .removedLength = oldLength, .replacement = name},
            source, &previous)
            .dispatchedMutation);
  }
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(xml::internal::PublicParseInvocationCountForTesting() - parses, testing::Eq(1u));
  EXPECT_THAT(app.document().document().source(), testing::Eq(source));
  EXPECT_THAT(GetElementByIdOrDie(app.document().document(), "#shape").type(),
              testing::Eq(svg::ElementType::Ellipse));
}

TEST(EditorSyncTest, UnacceptedNewPrologKeepsLaterFragmentsDiagnosticAndDecodedValues) {
  const std::string before =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="shape" fill="red"/></svg>)";
  const std::string invalidProlog = R"(<!DOCTYPE svg [<!ENTITY paint "blue">)";
  for (const bool flushInitial : {false, true}) {
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(before));
    std::string source = invalidProlog + before;
    std::string previous(before);
    EXPECT_TRUE(DispatchSourceEdit(
                    app, true,
                    SourceEditIntent{.offset = 0, .removedLength = 0, .replacement = invalidProlog},
                    source, &previous)
                    .dispatchedMutation);
    if (flushInitial) {
      (void)app.flushFrame();
    }
    const auto offset = source.find("red");
    source.replace(offset, 3, "&paint;");
    EXPECT_TRUE(
        DispatchSourceEdit(
            app, true,
            SourceEditIntent{.offset = offset, .removedLength = 3, .replacement = "&paint;"},
            source, &previous)
            .dispatchedMutation);
    (void)app.flushFrame();
    EXPECT_THAT(app.document().document().source(), testing::Eq(source));
    EXPECT_THAT(GetElementByIdOrDie(app.document().document(), "#shape").getAttribute("fill"),
                testing::Optional(testing::Eq("red")));
    EXPECT_THAT(app.document().document().xmlDocument().sourceDiagnostic(),
                testing::Ne(std::nullopt));
  }
}

TEST(EditorSyncTest, FreshDoctypeSourceRecoveryPreservesUndoTimeline) {
  const std::string initial = R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="shape"/></svg>)";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(initial));
  const auto shape = GetElementByIdOrDie(app.document().document(), "#shape");
  app.setSelection(shape);
  const auto priorBefore = captureAttributeSnapshot(shape, "data-prior", std::nullopt);
  ASSERT_TRUE(app.setAttributeOnSelection("data-prior", "kept"));
  ASSERT_TRUE(app.flushFrame());
  app.undoTimeline().record("Earlier edit", priorBefore,
                            captureAttributeSnapshot(shape, "data-prior", "kept"));
  const std::string before(app.document().document().source());
  const auto history = app.undoTimeline().entryCount();
  const std::string dtd = R"(<!DOCTYPE svg [<!ENTITY paint "red">]>)";
  const std::string source = dtd + before;
  std::string previous(before);
  app.recordDocumentSourceUndoOnNextFlush("Add doctype", shape, before, true);
  EXPECT_TRUE(DispatchSourceEdit(
                  app, true, SourceEditIntent{.offset = 0, .removedLength = 0, .replacement = dtd},
                  source, &previous)
                  .dispatchedMutation);
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(history + 1));
  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(app.document().document().source(), testing::Eq(before));
  app.redo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(app.document().document().source(), testing::Eq(source));
}

TEST(EditorSyncTest, LargeEntityTypingBatchUsesOneBoundedRecoveryParse) {
  std::string before =
      R"(<!DOCTYPE svg [<!ENTITY paint "red">]><svg xmlns="http://www.w3.org/2000/svg">)";
  for (int i = 0; i < 8000; ++i) {
    before += i < 900 ? R"(<rect fill="&paint;" width="1" height="1"/>)"
                      : R"(<rect fill="red" width="1" height="1"/>)";
  }
  before += "</svg>";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(before));
  std::string source(before);
  std::vector<SourceEditIntent> intents;
  for (int i = 0; i < 100; ++i) {
    const auto offset = source.rfind("/>");
    source.insert(offset, " ");
    intents.push_back(SourceEditIntent{.offset = offset, .removedLength = 0, .replacement = " "});
  }
  std::string previous(before);
  std::optional<std::string> writeback;
  const auto parses = xml::internal::PublicParseInvocationCountForTesting();
  const auto began = std::chrono::steady_clock::now();
  EXPECT_TRUE(
      DispatchSourceEditIntents(app, intents, source, &previous, &writeback).dispatchedMutation);
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(xml::internal::PublicParseInvocationCountForTesting() - parses, testing::Eq(1u));
  RecordProperty("entity_large_input_bytes", std::to_string(source.size()));
  RecordProperty("entity_large_element_count", "8001");
  RecordProperty("entity_large_custom_references", "900");
  RecordProperty("entity_large_parse_calls", "1");
  RecordProperty("entity_large_recovery_us",
                 std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::steady_clock::now() - began)
                                    .count()));
  EXPECT_THAT(app.document().document().source(), testing::Eq(source));
}

TEST(EditorSyncTest, ReplacedSourceStoreWithoutPolicyDoesNotAuthorizeDefaultRecovery) {
  constexpr std::string_view kSvg =
      R"(<!DOCTYPE svg [<!ENTITY paint "red">]><svg xmlns="http://www.w3.org/2000/svg"><rect id="shape" fill="&paint;"/></svg>)";
  for (const bool preciseIntent : {true, false}) {
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(kSvg));
    auto xmlDocument = app.document().document().xmlDocument();
    xmlDocument.setSource(std::string(kSvg));
    ASSERT_THAT(xml::XMLParser::SourceOptions(xmlDocument), testing::Eq(std::nullopt));
    const auto generation = app.document().documentGeneration();
    const auto offset = kSvg.find("<rect") + 1;
    std::string source(kSvg);
    source.replace(offset, 4, "circle");
    std::string previous(kSvg);
    const auto count = xml::internal::PublicParseInvocationCountForTesting();
    EXPECT_TRUE(DispatchSourceEdit(
                    app, preciseIntent,
                    SourceEditIntent{.offset = offset, .removedLength = 4, .replacement = "circle"},
                    source, &previous)
                    .dispatchedMutation);
    EXPECT_TRUE(app.document().queue().empty());
    (void)app.flushFrame();
    EXPECT_THAT(xml::internal::PublicParseInvocationCountForTesting(), testing::Eq(count));
    EXPECT_THAT(app.document().documentGeneration(), testing::Eq(generation));
    EXPECT_THAT(xmlDocument.sourceDiagnostic(), testing::Ne(std::nullopt));
    EXPECT_THAT(GetElementByIdOrDie(app.document().document(), "#shape").getAttribute("fill"),
                testing::Optional(testing::Eq("red")));
  }
}

// The reported source-pane sequence: typing into `<ellipse` turns it into an unknown element, and
// undoing the keystroke must bring the ellipse back. Both edits stay incremental, so the untouched
// sibling keeps its entity and no document reparse is queued.
TEST(EditorSyncTest, OpeningTagRenameAndUndoEditTheDocumentIncrementally) {
  constexpr std::string_view kSvg =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"16\" height=\"12\">"
      "<rect id=\"r\" width=\"4\" height=\"4\" fill=\"blue\"/>"
      "<ellipse id=\"e\" cx=\"10\" cy=\"6\" rx=\"4\" ry=\"3\" fill=\"green\"/></svg>";
  svg::SVGDocument expectedDocument = ParseOrDie(kSvg);
  const svg::RendererBitmap expected = RenderDocument(expectedDocument);
  ASSERT_THAT(svg::test::PixelAt(expected, 10, 6), testing::ElementsAre(0, 128, 0, 255));

  for (const bool preciseIntent : {true, false}) {
    SCOPED_TRACE(preciseIntent ? "source edit intents" : "whole-text diff");
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(kSvg));
    const auto rectEntity =
        GetElementByIdOrDie(app.document().document(), "#r").entityHandle().entity();

    // The keystrokes the source pane reports: type "X" inside the tag name, then undo it.
    const std::size_t keyOffset = std::string_view(kSvg).find("<ellipse") + 3;
    std::string previousSourceText(kSvg);
    std::string typedSource(kSvg);
    typedSource.insert(keyOffset, "X");
    const SourceEditIntent typed{.offset = keyOffset, .removedLength = 0, .replacement = "X"};
    EXPECT_TRUE(DispatchSourceEdit(app, preciseIntent, typed, typedSource, &previousSourceText)
                    .dispatchedMutation);
    // Incremental: a document reparse would queue a ReplaceDocumentCommand.
    EXPECT_TRUE(app.document().queue().empty());
    (void)app.flushFrame();
    EXPECT_EQ(app.document().document().source(), typedSource);
    EXPECT_THAT(app.document().document().xmlDocument().sourceDiagnostic(),
                testing::Eq(std::nullopt));
    EXPECT_EQ(GetElementByIdOrDie(app.document().document(), "#e").type(),
              svg::ElementType::Unknown);

    std::string undoneSource(typedSource);
    undoneSource.erase(keyOffset, 1);
    const SourceEditIntent undo{.offset = keyOffset, .removedLength = 1, .replacement = ""};
    EXPECT_TRUE(DispatchSourceEdit(app, preciseIntent, undo, undoneSource, &previousSourceText)
                    .dispatchedMutation);
    EXPECT_TRUE(app.document().queue().empty());
    (void)app.flushFrame();

    EXPECT_EQ(app.document().document().source(), kSvg);
    EXPECT_THAT(app.document().document().xmlDocument().sourceDiagnostic(),
                testing::Eq(std::nullopt));
    EXPECT_EQ(GetElementByIdOrDie(app.document().document(), "#e").type(),
              svg::ElementType::Ellipse);
    EXPECT_EQ(GetElementByIdOrDie(app.document().document(), "#r").entityHandle().entity(),
              rectEntity);
    tests::CompareBitmapToBitmap(
        RenderDocument(app.document().document()), expected,
        preciseIntent ? "tag_rename_undo_through_intents" : "tag_rename_undo_through_text_diff",
        tests::PixelmatchIdentityParams());
  }
}

// Renaming a group's closing tag and then its opening tag, as a person retyping both tags does,
// stays incremental: the whole-text path must not fall back to a document reparse.
TEST(EditorSyncTest, LoadingFormattedSiblingsHasLinearProjectionSpanWork) {
  constexpr std::size_t kSiblingCount = 4000;
  std::string source = R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">)";
  for (std::size_t i = 0; i < kSiblingCount; ++i) {
    source += "\n  <rect width=\"1\" height=\"1\"/>";
  }
  source += "\n</svg>";
  EditorApp app;
  ASSERT_THAT(app.loadFromString(source), testing::IsTrue());
  const auto root = app.document().document().xmlDocument().root().firstChild();
  ASSERT_THAT(root, testing::Optional(testing::_));
  const auto work = xml::internal::ProjectedTextSpanResolutionCountForTesting(*root);
  RecordProperty("initial_projection_span_resolutions", std::to_string(work));
  EXPECT_THAT(work, testing::Le(6 * (kSiblingCount + 1)));
  EXPECT_THAT(root->projectedTextChildren(), testing::SizeIs(kSiblingCount + 1));
  std::string previousSource(source);
  const std::size_t lastWidth = source.rfind("width=\"1\"");
  ASSERT_THAT(lastWidth, testing::Ne(std::string::npos));
  const auto edit = RetypeCharacter(&source, lastWidth + 7, "2");
  ASSERT_THAT(DispatchSourceEdit(app, true, edit, source, &previousSource).dispatchedMutation,
              testing::IsTrue());
  app.flushFrame();
  const auto beforeRefresh = xml::internal::ProjectedTextSpanResolutionCountForTesting(*root);
  EXPECT_THAT(root->projectedTextChildren(), testing::SizeIs(kSiblingCount + 1));
  const auto afterRefresh = xml::internal::ProjectedTextSpanResolutionCountForTesting(*root);
  RecordProperty("late_edit_projection_span_resolutions",
                 std::to_string(afterRefresh - beforeRefresh));
  EXPECT_THAT(afterRefresh - beforeRefresh, testing::Le(2 * (kSiblingCount + 1)));
  EXPECT_THAT(root->projectedTextChildren(), testing::SizeIs(kSiblingCount + 1));
  EXPECT_EQ(xml::internal::ProjectedTextSpanResolutionCountForTesting(*root), afterRefresh);
  ASSERT_THAT(app.loadFromString(source), testing::IsTrue());
  const auto reloaded = app.document().document().xmlDocument().root().firstChild();
  ASSERT_THAT(reloaded, testing::Optional(testing::_));
  const auto reloadWork = xml::internal::ProjectedTextSpanResolutionCountForTesting(*reloaded);
  RecordProperty("reload_projection_span_resolutions", std::to_string(reloadWork));
  EXPECT_THAT(reloadWork, testing::Le(6 * (kSiblingCount + 1)));
}

TEST(EditorSyncTest, RenamingBothTagsOfAGroupStaysIncremental) {
  constexpr std::string_view kSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="12">
  <!--before-->
  <rect id="r" width="4" height="4"/>
  <g id="grp">
    <rect id="inner" x="8" width="4" height="4"/>
  </g>
  <?after value?>
</svg>)svg";
  for (const bool preciseIntent : {true, false}) {
    SCOPED_TRACE(preciseIntent ? "source edit intents" : "whole-text diff");
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(kSvg));
    const auto rectEntity =
        GetElementByIdOrDie(app.document().document(), "#r").entityHandle().entity();

    std::string previousSourceText(kSvg);
    std::string source(kSvg);
    const SourceEditIntent closing = RetypeCharacter(&source, source.find("</g>") + 2, "a");
    EXPECT_TRUE(DispatchSourceEdit(app, preciseIntent, closing, source, &previousSourceText)
                    .dispatchedMutation);
    (void)app.flushFrame();
    const SourceEditIntent opening = RetypeCharacter(&source, source.find("g id="), "a");
    EXPECT_TRUE(DispatchSourceEdit(app, preciseIntent, opening, source, &previousSourceText)
                    .dispatchedMutation);
    EXPECT_TRUE(app.document().queue().empty()) << "no document reparse";
    (void)app.flushFrame();

    EXPECT_EQ(app.document().document().source(), source);
    EXPECT_THAT(app.document().document().xmlDocument().sourceDiagnostic(),
                testing::Eq(std::nullopt));
    EXPECT_EQ(GetElementByIdOrDie(app.document().document(), "#grp").tagName().toString(), "a");
    EXPECT_EQ(GetElementByIdOrDie(app.document().document(), "#r").entityHandle().entity(),
              rectEntity);
  }
}

/// All views refer to string literals.
struct RefusedEditCase {
  std::string_view name;
  std::string_view replacement;  ///< Replaces `<rect id='r'/>`.
  std::string_view reason;
};

// The document has 5 nodes and may have 8, with a depth of 3.
constexpr RefusedEditCase kRefusedEdits[] = {
    {"nodes", "<rect id='r'/><path/><path/><path/><path/>", "tree-node limit"},
    {"depth", "<g><g><rect id='r'/></g></g>", "tree-depth limit"},
};

constexpr std::string_view kLimitedSvg =
    "<svg xmlns='http://www.w3.org/2000/svg'><g id='g'><rect id='r'/></g><g id='h'/>"
    "<text id='t'/></svg>";

void LoadLimitedDocument(EditorApp& app) {
  ASSERT_TRUE(app.loadFromString(kLimitedSvg));
  app.document().document().xmlDocument().setSourceEditTreeLimits(/*maximumTreeNodes=*/8,
                                                                  /*maximumTreeDepth=*/3);
}

TEST(EditorSyncTest, EditRefusedAtALimitDoesNotReadTheDocument) {
  for (const RefusedEditCase& test : kRefusedEdits) {
    for (const bool preciseIntent : {true, false}) {
      SCOPED_TRACE(std::string(test.name) + (preciseIntent ? ", intent" : ", whole text"));
      EditorApp app;
      LoadLimitedDocument(app);
      const svg::SVGElement rect = GetElementByIdOrDie(app.document().document(), "#r");
      app.setSelection(rect);
      std::string previousSourceText(kLimitedSvg);
      std::string source(kLimitedSvg);
      const SourceEditIntent intent =
          ReplaceFirstOrFail(&source, "<rect id='r'/>", test.replacement);
      const auto generation = app.document().documentGeneration();

      const auto dispatch =
          DispatchSourceEdit(app, preciseIntent, intent, source, &previousSourceText);

      EXPECT_FALSE(dispatch.dispatchedMutation);
      EXPECT_TRUE(app.document().queue().empty());
      EXPECT_FALSE(app.flushFrame());
      EXPECT_THAT(app.document().documentGeneration(), testing::Eq(generation));
      EXPECT_THAT(app.document().lastParseError(), ParseErrorIs(testing::HasSubstr(test.reason)));
      EXPECT_THAT(app.document().document().source(), testing::Eq(kLimitedSvg));
      EXPECT_THAT(previousSourceText, testing::Eq(kLimitedSvg));
      EXPECT_THAT(app.selectedElement(), testing::Optional(rect));
    }
  }
}

// The steps of a batch reach the document together, so only its result has to fit.
TEST(EditorSyncTest, BatchWithARefusedStepIsAppliedAsOneEdit) {
  EditorApp app;
  LoadLimitedDocument(app);
  const svg::SVGElement text = GetElementByIdOrDie(app.document().document(), "#t");
  std::string previousSourceText(kLimitedSvg);
  std::string source(kLimitedSvg);
  const std::vector<SourceEditIntent> intents = {
      ReplaceFirstOrFail(&source, "id='h'", "id='i'"),
      ReplaceFirstOrFail(&source, "<rect id='r'/>", kRefusedEdits[0].replacement),
      ReplaceFirstOrFail(&source, "<path/><path/><path/>", ""),
  };
  const auto generation = app.document().documentGeneration();
  std::optional<std::string> lastWritebackSourceText;

  EXPECT_TRUE(
      DispatchSourceEditIntents(app, intents, source, &previousSourceText, &lastWritebackSourceText)
          .dispatchedMutation);

  EXPECT_TRUE(app.document().queue().empty());
  EXPECT_FALSE(app.flushFrame());
  EXPECT_THAT(app.document().documentGeneration(), testing::Eq(generation));
  EXPECT_THAT(app.document().lastParseError(), testing::Eq(std::nullopt));
  EXPECT_THAT(app.document().document().source(), testing::Eq(source));
  EXPECT_THAT(previousSourceText, testing::Eq(source));
  EXPECT_THAT(app.document().document().querySelector("#g > path"), testing::Ne(std::nullopt));
  EXPECT_THAT(app.document().document().querySelector("#t"), testing::Optional(text));
}

TEST(EditorSyncTest, BatchThatDoesNotFitKeepsItsEarlierEdits) {
  EditorApp app;
  LoadLimitedDocument(app);
  std::string previousSourceText(kLimitedSvg);
  std::string source(kLimitedSvg);
  std::vector<SourceEditIntent> intents = {ReplaceFirstOrFail(&source, "id='h'", "id='i'")};
  const std::string accepted = source;
  intents.push_back(ReplaceFirstOrFail(&source, "<rect id='r'/>", kRefusedEdits[1].replacement));
  intents.push_back(ReplaceFirstOrFail(&source, "id='t'", "id='u'"));
  const auto generation = app.document().documentGeneration();
  std::optional<std::string> lastWritebackSourceText;

  (void)DispatchSourceEditIntents(app, intents, source, &previousSourceText,
                                  &lastWritebackSourceText);

  EXPECT_TRUE(app.document().queue().empty());
  EXPECT_FALSE(app.flushFrame());
  EXPECT_THAT(app.document().documentGeneration(), testing::Eq(generation));
  EXPECT_THAT(app.document().lastParseError(),
              ParseErrorIs(testing::HasSubstr(kRefusedEdits[1].reason)));
  EXPECT_THAT(app.document().document().source(), testing::Eq(accepted));
  EXPECT_THAT(previousSourceText, testing::Eq(accepted));
}

TEST(EditorSyncTest, RefusedStepThatTheBatchTakesBackLeavesNoError) {
  EditorApp app;
  LoadLimitedDocument(app);
  std::string previousSourceText(kLimitedSvg);
  std::string source(kLimitedSvg);
  const std::vector<SourceEditIntent> intents = {
      ReplaceFirstOrFail(&source, "id='h'", "id='i'"),
      ReplaceFirstOrFail(&source, "<rect id='r'/>", kRefusedEdits[1].replacement),
      ReplaceFirstOrFail(&source, kRefusedEdits[1].replacement, "<rect id='r'/>"),
  };
  std::optional<std::string> lastWritebackSourceText;

  const auto dispatch = DispatchSourceEditIntents(app, intents, source, &previousSourceText,
                                                  &lastWritebackSourceText);

  EXPECT_TRUE(dispatch.dispatchedMutation);
  EXPECT_TRUE(app.document().queue().empty());
  EXPECT_THAT(app.document().lastParseError(), testing::Eq(std::nullopt));
  EXPECT_THAT(app.document().document().source(), testing::Eq(source));
  EXPECT_THAT(previousSourceText, testing::Eq(source));
}

// The new elements replace the old ones, so the result has no more nodes than before.
TEST(EditorSyncTest, ReplacedElementsAtTheNodeLimitKeepTheDocument) {
  EditorApp app;
  std::string rects;
  std::string paths;
  for (int i = 0; i < 100; ++i) {
    rects += "<rect/>";
    paths += "<path/>";
  }
  std::string source =
      "<svg xmlns='http://www.w3.org/2000/svg'><g id='g'>" + rects + "</g><text id='t'/></svg>";
  ASSERT_TRUE(app.loadFromString(source));
  app.document().document().xmlDocument().setSourceEditTreeLimits(/*maximumTreeNodes=*/110,
                                                                  /*maximumTreeDepth=*/3);
  const svg::SVGElement text = GetElementByIdOrDie(app.document().document(), "#t");
  std::string previousSourceText = source;
  const SourceEditIntent intent = ReplaceFirstOrFail(&source, rects, paths);
  const auto generation = app.document().documentGeneration();

  (void)DispatchSourceEdit(app, /*preciseIntent=*/true, intent, source, &previousSourceText);

  EXPECT_TRUE(app.document().queue().empty());
  EXPECT_FALSE(app.flushFrame());
  EXPECT_THAT(app.document().documentGeneration(), testing::Eq(generation));
  EXPECT_THAT(app.document().lastParseError(), testing::Eq(std::nullopt));
  EXPECT_THAT(app.document().document().source(), testing::Eq(source));
  EXPECT_THAT(app.document().document().querySelector("#t"), testing::Optional(text));
}

// The rows of the Layers panel refer to the replaced elements, so these stay alive next to the new
// ones, and both together exceed the limit. The result fits, so the document is read once. Most of
// the nodes are in <defs>, for which the panel has no rows.
TEST(EditorSyncTest, ReplacedElementsInTheLayersPanelReadTheDocumentOnce) {
  constexpr int kElements = 300;
  std::string stops;
  for (int i = 0; i < 65'000; ++i) {
    stops += "<stop/>";
  }
  for (const bool panelOpen : {false, true}) {
    SCOPED_TRACE(panelOpen ? "panel open" : "panel closed");
    EditorApp app;
    std::string rects;
    std::string paths;
    for (int i = 0; i < kElements; ++i) {
      rects += "<rect/>";
      paths += "<path/>";
    }
    std::string source = "<svg xmlns='http://www.w3.org/2000/svg'><g id='g'>" + rects +
                         "</g><text id='t'/><defs>" + stops + "</defs></svg>";
    ASSERT_TRUE(app.loadFromString(source));
    app.setSelection(GetElementByIdOrDie(app.document().document(), "#t"));
    LayerTreeModel layers;
    if (panelOpen) {
      layers.refresh(app);
      ASSERT_GT(layers.rows().size(), static_cast<std::size_t>(kElements));
    }
    std::string previousSourceText = source;
    const SourceEditIntent intent = ReplaceFirstOrFail(&source, rects, paths);
    const auto generation = app.document().documentGeneration();

    (void)DispatchSourceEdit(app, /*preciseIntent=*/true, intent, source, &previousSourceText);

    EXPECT_THAT(previousSourceText, testing::Eq(source));
    EXPECT_THAT(app.document().queue().empty(), testing::Eq(!panelOpen));
    EXPECT_THAT(app.flushFrame(), testing::Eq(panelOpen));
    EXPECT_THAT(app.document().documentGeneration() != generation, testing::Eq(panelOpen));
    EXPECT_THAT(app.document().lastParseError(), testing::Eq(std::nullopt));
    EXPECT_THAT(app.document().document().source(), testing::Eq(source));

    // The selection and the rows refer to the document that is shown now.
    const svg::SVGElement text = GetElementByIdOrDie(app.document().document(), "#t");
    EXPECT_THAT(app.selectedElement(), testing::Optional(text));
    layers.refresh(app);
    std::size_t pathRows = 0;
    for (const LayerTreeRow& row : layers.rows()) {
      EXPECT_NE(row.element.tagName(), xml::XMLQualifiedNameRef("rect"));
      pathRows += row.element.tagName() == xml::XMLQualifiedNameRef("path") ? 1 : 0;
      if (row.element.id() == "t") {
        EXPECT_EQ(row.element, text);
      }
    }
    EXPECT_THAT(pathRows, testing::Eq(static_cast<std::size_t>(kElements)));

    // The next key does not read the document again.
    const auto generationAfter = app.document().documentGeneration();
    const SourceEditIntent next = ReplaceFirstOrFail(&source, "id='t'", "id='u'");
    (void)DispatchSourceEdit(app, /*preciseIntent=*/true, next, source, &previousSourceText);
    EXPECT_TRUE(app.document().queue().empty());
    EXPECT_FALSE(app.flushFrame());
    EXPECT_THAT(app.document().documentGeneration(), testing::Eq(generationAfter));
    EXPECT_THAT(app.document().document().source(), testing::Eq(source));
  }
}

}  // namespace
}  // namespace donner::editor
