#include "donner/editor/TextTool.h"

#include <array>
#include <chrono>
#include <cmath>
#include <string>
#include <string_view>
#include <thread>

#include "donner/base/tests/OptionalTestUtils.h"
#include "donner/base/xml/XMLQualifiedName.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/SelectionAabb.h"
#include "donner/svg/DocumentState.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGTSpanElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/SVGUseElement.h"
#include "donner/svg/core/TextDecoration.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace donner::editor {
namespace {

using testing::Eq;
using testing::Optional;

constexpr std::string_view kEmptySvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="400" height="400"></svg>)";

constexpr std::string_view kSvgWithRect =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="400" height="400"><rect id="r" x="0" y="0" width="10" height="10"/></svg>)";

class TextToolTest : public ::testing::Test {
protected:
  void SetUp() override { ASSERT_TRUE(app.loadFromString(kEmptySvg)); }

  /// Returns the single `<text>` element in the document.
  svg::SVGTextElement text() {
    auto element = app.document().document().querySelector("text");
    EXPECT_TRUE(element.has_value());
    return element->cast<svg::SVGTextElement>();
  }

  /// Whether the document currently contains any `<text>` element.
  bool hasTextElement() { return app.document().document().querySelector("text").has_value(); }

  /// Number of `<text>` elements directly under the root `<svg>`.
  int textElementCount() {
    int count = 0;
    svg::SVGElement root = app.document().document().svgElement();
    for (std::optional<svg::SVGElement> child = root.firstChild(); child.has_value();
         child = child->nextSibling()) {
      if (child->type() == svg::ElementType::Text) {
        ++count;
      }
    }
    return count;
  }

  /// Number of `<tspan>` children of the session's `<text>` element.
  int tspanCount() {
    int count = 0;
    svg::SVGTextElement element = text();
    for (std::optional<svg::SVGElement> child = element.firstChild(); child.has_value();
         child = child->nextSibling()) {
      if (child->type() == svg::ElementType::TSpan) {
        ++count;
      }
    }
    return count;
  }

  /// Returns the attribute value as a std::string, or empty if absent.
  static std::string attr(const svg::SVGElement& element, std::string_view name) {
    auto value = element.getAttribute(xml::XMLQualifiedNameRef(name));
    return value.has_value() ? std::string(std::string_view(*value)) : std::string();
  }

  /// Plain click (press + release at the same point). Moves the caret on the
  /// session's text, opens an edit session on existing text, and creates
  /// nothing on empty canvas.
  void clickAt(const Vector2d& documentPoint) {
    tool.onMouseDown(app, documentPoint, MouseModifiers{});
    tool.onMouseUp(app, documentPoint);
  }

  /// Double-click (press + release at the same point) to open a point-text
  /// session on empty canvas.
  void doubleClickAt(const Vector2d& documentPoint) {
    MouseModifiers modifiers;
    modifiers.doubleClick = true;
    tool.onMouseDown(app, documentPoint, modifiers);
    tool.onMouseUp(app, documentPoint);
  }

  /// Type a string of ASCII characters into the active session.
  void type(std::string_view characters) {
    for (const char ch : characters) {
      tool.insertCodepoint(app, static_cast<char32_t>(ch));
    }
  }

  EditorApp app;
  TextTool tool;
};

TEST_F(TextToolTest, DoubleClickOpensPointTextSession) {
  doubleClickAt(Vector2d(20.0, 30.0));

  EXPECT_TRUE(tool.isEditing());
  ASSERT_TRUE(hasTextElement());
  svg::SVGTextElement inserted = text();
  EXPECT_THAT(attr(inserted, "x"), Eq("20"));
  EXPECT_THAT(attr(inserted, "y"), Eq("30"));
  EXPECT_THAT(attr(inserted, "font-family"), Eq("sans-serif"));
  EXPECT_THAT(attr(inserted, "font-size"), Eq("32"));
  // Fill lands in the style attribute (the channel the fill-color picker
  // edits), not as a presentation attribute.
  EXPECT_THAT(attr(inserted, "style"), Eq("fill: white"));
  EXPECT_THAT(attr(inserted, "fill"), Eq(""));
  EXPECT_THAT(attr(inserted, "data-donner-text-box-width"), Eq(""));

  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_EQ(app.selectedElements().front(), inserted);
}

TEST_F(TextToolTest, PointTextInAUseScopeIsInsertedIntoItsSharedGroup) {
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="400" height="240">
      <defs><g id="definition"><rect width="20" height="20"/></g></defs>
      <use id="instance" href="#definition" x="100" y="35"/>
    </svg>)svg"));
  const auto instance = app.document().document().querySelector("#instance");
  const auto definition = app.document().document().querySelector("#definition");
  ASSERT_THAT(instance, testing::Ne(std::nullopt));
  ASSERT_THAT(definition, testing::Ne(std::nullopt));
  ASSERT_TRUE(app.enterUseEdit(*instance));

  doubleClickAt(Vector2d(150, 90));
  ASSERT_TRUE(tool.isEditing());
  const auto inserted = text();
  EXPECT_THAT(inserted.parentElement(), testing::Optional(*definition));
  EXPECT_THAT(attr(inserted, "x"), Eq("50"));
  EXPECT_THAT(attr(inserted, "y"), Eq("55"));
}

TEST_F(TextToolTest, NewTextKeepsCurrentForegroundFill) {
  app.setActiveFill("#31c6b3");

  doubleClickAt(Vector2d(20.0, 30.0));

  EXPECT_THAT(attr(text(), "style"), Eq("fill: #31c6b3"));
}

TEST_F(TextToolTest, NewSvgTextKeepsSampledTranslucentFill) {
  app.setActiveFill("#33669980");
  doubleClickAt(Vector2d(20.0, 30.0));
  type("SVG");

  EXPECT_THAT(attr(text(), "style"), Eq("fill: #33669980"));
  EXPECT_THAT(std::string(text().textContent()), Eq("SVG"));
}

TEST_F(TextToolTest, QueuedPointTextCharactersFlushAsOneBatch) {
  doubleClickAt(Vector2d(20.0, 30.0));
  const std::uint64_t versionBefore = app.document().currentFrameVersion();
  constexpr std::array<char32_t, 4> kCharacters{U'D', U'o', U'n', U'n'};

  tool.insertCodepoints(app, kCharacters);

  EXPECT_EQ(app.document().currentFrameVersion(), versionBefore + 1u);
  EXPECT_EQ(tool.sessionContent(), U"Donn");
  EXPECT_EQ(tool.caretIndex(), 4u);
  EXPECT_EQ(text().textContent(), "Donn");
  const auto chrome = tool.editingChrome(app);
  ASSERT_TRUE(chrome.has_value());
  EXPECT_GT(chrome->caretTopDoc.x, 20.0);
}

TEST_F(TextToolTest, DragOpensBoxTextSessionWithBoxAttributes) {
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(210.0, 120.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(210.0, 120.0));

  EXPECT_TRUE(tool.isEditing());
  ASSERT_TRUE(hasTextElement());
  svg::SVGTextElement inserted = text();
  // The origin is the box's top-left with the first baseline one font-size
  // below the top.
  EXPECT_THAT(attr(inserted, "x"), Eq("10"));
  EXPECT_THAT(attr(inserted, "y"), Eq("52"));
  EXPECT_THAT(attr(inserted, "data-donner-text-box-x"), Eq("10"));
  EXPECT_THAT(attr(inserted, "data-donner-text-box-y"), Eq("20"));
  EXPECT_THAT(attr(inserted, "data-donner-text-box-width"), Eq("200"));
  EXPECT_THAT(attr(inserted, "data-donner-text-box-height"), Eq("100"));
}

TEST_F(TextToolTest, HorizontalDragCreatesNothing) {
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(210.0, 20.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(210.0, 20.0));

  EXPECT_FALSE(tool.isEditing());
  EXPECT_FALSE(hasTextElement());
}

TEST_F(TextToolTest, NearHorizontalDragCreatesNothing) {
  // Height 2 stays below the 4-unit drag tolerance: not a box.
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(210.0, 22.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(210.0, 22.0));

  EXPECT_FALSE(tool.isEditing());
  EXPECT_FALSE(hasTextElement());
}

TEST_F(TextToolTest, VerticalDragCreatesNothing) {
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(10.0, 220.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(10.0, 220.0));

  EXPECT_FALSE(tool.isEditing());
  EXPECT_FALSE(hasTextElement());
}

TEST_F(TextToolTest, NearVerticalDragCreatesNothing) {
  // Width 2 stays below the 4-unit drag tolerance: not a box.
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(12.0, 220.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(12.0, 220.0));

  EXPECT_FALSE(tool.isEditing());
  EXPECT_FALSE(hasTextElement());
}

TEST_F(TextToolTest, ShallowDragGrowsToMinimumBoxHeight) {
  // Height 10 clears the drag tolerance but not the 32-unit minimum box
  // height, so the frame grows down and the first baseline lands on its
  // bottom edge instead of outside it.
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(210.0, 30.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(210.0, 30.0));

  EXPECT_TRUE(tool.isEditing());
  ASSERT_TRUE(hasTextElement());
  svg::SVGTextElement inserted = text();
  EXPECT_THAT(attr(inserted, "x"), Eq("10"));
  EXPECT_THAT(attr(inserted, "y"), Eq("52"));
  EXPECT_THAT(attr(inserted, "data-donner-text-box-x"), Eq("10"));
  EXPECT_THAT(attr(inserted, "data-donner-text-box-y"), Eq("20"));
  EXPECT_THAT(attr(inserted, "data-donner-text-box-width"), Eq("200"));
  EXPECT_THAT(attr(inserted, "data-donner-text-box-height"), Eq("32"));
}

TEST_F(TextToolTest, UpwardShallowDragClampsFromNormalizedTop) {
  // An upward drag normalizes before the minimum-height clamp, so the frame
  // still grows down from its top edge.
  tool.onMouseDown(app, Vector2d(210.0, 120.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(10.0, 110.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(10.0, 110.0));

  EXPECT_TRUE(tool.isEditing());
  ASSERT_TRUE(hasTextElement());
  svg::SVGTextElement inserted = text();
  EXPECT_THAT(attr(inserted, "x"), Eq("10"));
  EXPECT_THAT(attr(inserted, "y"), Eq("142"));
  EXPECT_THAT(attr(inserted, "data-donner-text-box-x"), Eq("10"));
  EXPECT_THAT(attr(inserted, "data-donner-text-box-y"), Eq("110"));
  EXPECT_THAT(attr(inserted, "data-donner-text-box-width"), Eq("200"));
  EXPECT_THAT(attr(inserted, "data-donner-text-box-height"), Eq("32"));
}

TEST_F(TextToolTest, DoubleClickHorizontalDragPlacesPointText) {
  // A horizontal drag carries no box intent, so the double-click fallback
  // still places point text at the press point.
  MouseModifiers modifiers;
  modifiers.doubleClick = true;
  tool.onMouseDown(app, Vector2d(20.0, 30.0), modifiers);
  tool.onMouseMove(app, Vector2d(220.0, 30.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(220.0, 30.0));

  EXPECT_TRUE(tool.isEditing());
  ASSERT_TRUE(hasTextElement());
  EXPECT_THAT(attr(text(), "x"), Eq("20"));
  EXPECT_THAT(attr(text(), "y"), Eq("30"));
  EXPECT_THAT(attr(text(), "data-donner-text-box-x"), Eq(""));
  EXPECT_THAT(attr(text(), "data-donner-text-box-y"), Eq(""));
  EXPECT_THAT(attr(text(), "data-donner-text-box-width"), Eq(""));
  EXPECT_THAT(attr(text(), "data-donner-text-box-height"), Eq(""));
}

TEST_F(TextToolTest, DoubleClickLargeDragStillCreatesBox) {
  // Box intent wins over the double-click fallback: a genuine two-dimensional
  // drag creates box text even when the press was a double-click.
  MouseModifiers modifiers;
  modifiers.doubleClick = true;
  tool.onMouseDown(app, Vector2d(10.0, 20.0), modifiers);
  tool.onMouseMove(app, Vector2d(210.0, 120.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(210.0, 120.0));

  EXPECT_TRUE(tool.isEditing());
  ASSERT_TRUE(hasTextElement());
  EXPECT_THAT(attr(text(), "data-donner-text-box-width"), Eq("200"));
  EXPECT_THAT(attr(text(), "data-donner-text-box-height"), Eq("100"));
}

TEST_F(TextToolTest, PlainClickOnEmptyCanvasCreatesNothing) {
  clickAt(Vector2d(20.0, 30.0));

  EXPECT_FALSE(tool.isEditing());
  EXPECT_FALSE(hasTextElement());
}

TEST_F(TextToolTest, DoubleClickWithShortDragStillPlacesPointText) {
  MouseModifiers modifiers;
  modifiers.doubleClick = true;
  tool.onMouseDown(app, Vector2d(20.0, 30.0), modifiers);
  tool.onMouseMove(app, Vector2d(22.0, 31.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(22.0, 31.0));

  EXPECT_TRUE(tool.isEditing());
  ASSERT_TRUE(hasTextElement());
  EXPECT_THAT(attr(text(), "data-donner-text-box-width"), Eq(""));
}

TEST_F(TextToolTest, TypingUpdatesTextContentAndCaret) {
  doubleClickAt(Vector2d(20.0, 30.0));
  type("Hi");

  EXPECT_EQ(text().textContent(), "Hi");
  EXPECT_EQ(tool.sessionContent(), U"Hi");
  EXPECT_EQ(tool.caretIndex(), 2u);
}

TEST_F(TextToolTest, CaretMovesWithinLine) {
  doubleClickAt(Vector2d(20.0, 30.0));
  type("Hi");

  tool.moveCaret(app, TextTool::CaretMove::Left);
  EXPECT_EQ(tool.caretIndex(), 1u);
  tool.moveCaret(app, TextTool::CaretMove::LineStart);
  EXPECT_EQ(tool.caretIndex(), 0u);
  tool.moveCaret(app, TextTool::CaretMove::Left);
  EXPECT_EQ(tool.caretIndex(), 0u);
  tool.moveCaret(app, TextTool::CaretMove::LineEnd);
  EXPECT_EQ(tool.caretIndex(), 2u);
  tool.moveCaret(app, TextTool::CaretMove::Right);
  EXPECT_EQ(tool.caretIndex(), 2u);
}

TEST_F(TextToolTest, CaretMovesAcrossHardBreakLines) {
  doubleClickAt(Vector2d(20.0, 30.0));
  type("Hi");
  tool.insertNewline(app);
  type("There");
  ASSERT_EQ(tool.caretIndex(), 8u);

  tool.moveCaret(app, TextTool::CaretMove::Up);
  // Column 5 clamps to the first line's visible length (2).
  EXPECT_EQ(tool.caretIndex(), 2u);
  tool.moveCaret(app, TextTool::CaretMove::Down);
  EXPECT_EQ(tool.caretIndex(), 5u);
  tool.moveCaret(app, TextTool::CaretMove::LineEnd);
  EXPECT_EQ(tool.caretIndex(), 8u);
  tool.moveCaret(app, TextTool::CaretMove::LineStart);
  EXPECT_EQ(tool.caretIndex(), 3u);
}

TEST_F(TextToolTest, InsertAtCaretAfterMove) {
  doubleClickAt(Vector2d(20.0, 30.0));
  type("Ho");
  tool.moveCaret(app, TextTool::CaretMove::Left);
  type("ell");

  EXPECT_EQ(text().textContent(), "Hello");
  EXPECT_EQ(tool.caretIndex(), 4u);
}

TEST_F(TextToolTest, BackspaceDeletesBeforeCaret) {
  doubleClickAt(Vector2d(20.0, 30.0));
  type("Hi");
  tool.backspace(app);

  EXPECT_EQ(text().textContent(), "H");
  EXPECT_EQ(tool.caretIndex(), 1u);

  tool.backspace(app);
  tool.backspace(app);  // No-op at the start of the content.
  EXPECT_EQ(text().textContent(), "");
  EXPECT_EQ(tool.caretIndex(), 0u);
}

TEST_F(TextToolTest, DeleteForwardDeletesAfterCaret) {
  doubleClickAt(Vector2d(20.0, 30.0));
  type("Hi");
  tool.moveCaret(app, TextTool::CaretMove::LineStart);
  tool.deleteForward(app);

  EXPECT_EQ(text().textContent(), "i");
  EXPECT_EQ(tool.caretIndex(), 0u);
}

TEST_F(TextToolTest, NewlineCreatesOneTspanPerLine) {
  doubleClickAt(Vector2d(20.0, 30.0));
  type("A");
  tool.insertNewline(app);
  type("B");

  EXPECT_EQ(tool.sessionContent(), U"A\nB");
  EXPECT_EQ(tspanCount(), 2);

  svg::SVGTextElement element = text();
  std::optional<svg::SVGElement> first = element.firstChild();
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(first->cast<svg::SVGTSpanElement>().textContent(), "A");
  EXPECT_THAT(attr(*first, "x"), Eq("20"));
  EXPECT_THAT(attr(*first, "dy"), Eq(""));
  std::optional<svg::SVGElement> second = first->nextSibling();
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(second->cast<svg::SVGTSpanElement>().textContent(), "B");
  EXPECT_THAT(attr(*second, "x"), Eq("20"));
  // dy = font-size (32) * line-height factor (1.2).
  EXPECT_THAT(attr(*second, "dy"), Eq("38.4"));
}

TEST_F(TextToolTest, DeletingNewlineCollapsesBackToSingleTextNode) {
  doubleClickAt(Vector2d(20.0, 30.0));
  type("A");
  tool.insertNewline(app);
  type("B");
  ASSERT_EQ(tspanCount(), 2);

  tool.moveCaret(app, TextTool::CaretMove::Left);
  tool.backspace(app);

  EXPECT_EQ(tool.sessionContent(), U"AB");
  EXPECT_EQ(tspanCount(), 0);
  EXPECT_EQ(text().textContent(), "AB");
}

TEST_F(TextToolTest, FormattingAtCaretAppliesOnlyToSubsequentTyping) {
  doubleClickAt(Vector2d(20.0, 30.0));
  type("Hi");

  tool.toggleBold(app);
  tool.toggleItalic(app);
  tool.toggleUnderline(app);
  type("!");
  EXPECT_THAT(attr(text(), "font-weight"), Eq(""));
  EXPECT_THAT(attr(text(), "font-style"), Eq(""));
  EXPECT_THAT(attr(text(), "text-decoration"), Eq(""));
  EXPECT_THAT(tool.sessionContent(), Eq(U"Hi!"));
  ASSERT_EQ(tspanCount(), 2);
  svg::SVGElement plain = *text().firstChild();
  svg::SVGElement styled = *plain.nextSibling();
  EXPECT_THAT(plain.cast<svg::SVGTSpanElement>().textContent(), Eq("Hi"));
  EXPECT_THAT(styled.cast<svg::SVGTSpanElement>().textContent(), Eq("!"));
  EXPECT_THAT(attr(styled, "font-weight"), Eq("bold"));
  EXPECT_THAT(attr(styled, "font-style"), Eq("italic"));
  EXPECT_THAT(attr(styled, "text-decoration"), Eq("underline"));

  tool.toggleBold(app);
  type("?");
  EXPECT_THAT(tool.sessionContent(), Eq(U"Hi!?"));
  EXPECT_THAT(attr(*text().firstChild()->nextSibling()->nextSibling(), "font-weight"), Eq(""));
}

TEST_F(TextToolTest, SelectedFormattingSurvivesTypingAndReopening) {
  doubleClickAt(Vector2d(20.0, 30.0));
  type("ABCD");
  tool.moveCaret(app, TextTool::CaretMove::LineStart);
  tool.moveCaret(app, TextTool::CaretMove::Right);
  tool.moveCaret(app, TextTool::CaretMove::Right, /*extendSelection=*/true);
  tool.moveCaret(app, TextTool::CaretMove::Right, /*extendSelection=*/true);
  ASSERT_THAT(tool.selectionRange(), Optional(TextTool::SelectionRange{1u, 3u}));

  tool.toggleBold(app);
  ASSERT_THAT(tool.selectionRange(), Optional(TextTool::SelectionRange{1u, 3u}));
  ASSERT_EQ(tspanCount(), 3);
  svg::SVGElement first = *text().firstChild();
  svg::SVGElement middle = *first.nextSibling();
  svg::SVGElement last = *middle.nextSibling();
  EXPECT_THAT(first.cast<svg::SVGTSpanElement>().textContent(), Eq("A"));
  EXPECT_THAT(middle.cast<svg::SVGTSpanElement>().textContent(), Eq("BC"));
  EXPECT_THAT(last.cast<svg::SVGTSpanElement>().textContent(), Eq("D"));
  EXPECT_THAT(attr(middle, "font-weight"), Eq("bold"));
  EXPECT_THAT(attr(first, "font-weight"), Eq(""));
  EXPECT_THAT(attr(last, "font-weight"), Eq(""));

  tool.insertCodepoint(app, U'x');
  EXPECT_THAT(tool.sessionContent(), Eq(U"AxD"));
  ASSERT_EQ(tspanCount(), 3);
  EXPECT_THAT(attr(*text().firstChild()->nextSibling(), "font-weight"), Eq("bold"));
  ASSERT_TRUE(tool.commit(app));
  EXPECT_THAT(std::string(app.document().document().source()),
              testing::HasSubstr("font-weight=\"bold\""));

  const Vector2d glyphStart = ValueOrTestFailure(text().getStartPositionOfChar(1));
  const Vector2d glyphEnd = ValueOrTestFailure(text().getEndPositionOfChar(1));
  clickAt(Vector2d(glyphStart.x + (glyphEnd.x - glyphStart.x) * 0.75, glyphStart.y));
  ASSERT_TRUE(tool.isEditing());
  EXPECT_THAT(tool.sessionContent(), Eq(U"AxD"));
  EXPECT_TRUE(tool.activeStyle().bold);
}

TEST_F(TextToolTest, StyledBoxTextKeepsSoftWrapOnReopen) {
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(70.0, 120.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(70.0, 120.0));
  type("MMMM MMMM");
  ASSERT_GE(tspanCount(), 2);

  for (int i = 0; i < 4; ++i) {
    tool.moveCaret(app, TextTool::CaretMove::Left, /*extendSelection=*/true);
  }
  tool.toggleItalic(app);
  ASSERT_THAT(tool.selectionRange(), Optional(TextTool::SelectionRange{5u, 9u}));
  EXPECT_THAT(tool.sessionContent(), Eq(U"MMMM MMMM"));
  ASSERT_TRUE(tool.commit(app));

  svg::SVGTextElement element = text();
  EXPECT_EQ(element.getNumberOfChars(), 9);
  const Vector2d glyphStart = ValueOrTestFailure(element.getStartPositionOfChar(8));
  const Vector2d glyphEnd = ValueOrTestFailure(element.getEndPositionOfChar(8));
  clickAt(Vector2d(glyphStart.x + (glyphEnd.x - glyphStart.x) * 0.75, glyphStart.y));
  ASSERT_TRUE(tool.isEditing());
  EXPECT_THAT(tool.sessionContent(), Eq(U"MMMM MMMM"));
  EXPECT_TRUE(tool.activeStyle().italic);
}

TEST_F(TextToolTest, PointerCaretUsesFormattingAtNewPosition) {
  doubleClickAt(Vector2d(20.0, 30.0));
  type("A");
  tool.toggleBold(app);
  type("B");
  ASSERT_TRUE(tool.activeStyle().bold);

  svg::SVGTextElement element = text();
  const Vector2d firstStart = ValueOrTestFailure(element.getStartPositionOfChar(0));
  const Vector2d firstEnd = ValueOrTestFailure(element.getEndPositionOfChar(0));
  clickAt(Vector2d(firstStart.x + (firstEnd.x - firstStart.x) * 0.75, firstStart.y));
  ASSERT_EQ(tool.caretIndex(), 1u);
  EXPECT_FALSE(tool.activeStyle().bold);
  type("x");
  EXPECT_THAT(tool.sessionContent(), Eq(U"AxB"));
  ASSERT_EQ(tspanCount(), 2);
  EXPECT_THAT(text().firstChild()->cast<svg::SVGTSpanElement>().textContent(), Eq("Ax"));
  EXPECT_THAT(attr(*text().firstChild()->nextSibling(), "font-weight"), Eq("bold"));
}

TEST_F(TextToolTest, CommitKeepsTextAndEndsSession) {
  doubleClickAt(Vector2d(20.0, 30.0));
  type("Hi");

  EXPECT_TRUE(tool.commit(app));
  EXPECT_FALSE(tool.isEditing());
  ASSERT_TRUE(hasTextElement());
  EXPECT_EQ(text().textContent(), "Hi");

  // Committing again with no session is a no-op.
  EXPECT_FALSE(tool.commit(app));
}

TEST_F(TextToolTest, CommitUndoRemovesTheWholeSessionAtOnce) {
  doubleClickAt(Vector2d(20.0, 30.0));
  type("Hi");
  tool.toggleBold(app);
  ASSERT_TRUE(tool.commit(app));
  // An extra no-op frame must not duplicate the completed session undo entry.
  app.flushFrame();

  ASSERT_TRUE(app.canUndo());
  app.undo();
  app.flushFrame();

  // The whole session (insert + typing + bold) is one undo step.
  EXPECT_FALSE(hasTextElement());
}

TEST_F(TextToolTest, EmptyCommitDeletesElementAndRestoresSelection) {
  ASSERT_TRUE(app.loadFromString(kSvgWithRect));
  auto rect = app.document().document().querySelector("#r");
  ASSERT_TRUE(rect.has_value());
  app.setSelection(*rect);

  doubleClickAt(Vector2d(20.0, 30.0));
  ASSERT_TRUE(hasTextElement());

  EXPECT_TRUE(tool.commit(app));

  EXPECT_FALSE(hasTextElement());
  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_EQ(app.selectedElements().front(), *rect);
}

TEST_F(TextToolTest, ClickAwayCommitsWithoutCreating) {
  doubleClickAt(Vector2d(20.0, 30.0));
  type("Hi");

  // A plain click far from the session's text commits it and creates nothing.
  clickAt(Vector2d(300.0, 300.0));

  EXPECT_FALSE(tool.isEditing());
  EXPECT_EQ(textElementCount(), 1);
  EXPECT_EQ(text().textContent(), "Hi");
}

TEST_F(TextToolTest, DoubleClickAwayCommitsAndStartsNewDraft) {
  doubleClickAt(Vector2d(20.0, 30.0));
  type("Hi");

  // A double-click far from the session's text commits it and starts a new
  // point-text draft.
  doubleClickAt(Vector2d(300.0, 300.0));

  EXPECT_TRUE(tool.isEditing());
  EXPECT_EQ(tool.sessionContent(), U"");
  EXPECT_EQ(textElementCount(), 2);
}

TEST_F(TextToolTest, EditingChromeTracksCaretAndBox) {
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(210.0, 120.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(210.0, 120.0));

  const auto chrome = tool.editingChrome(app);
  ASSERT_TRUE(chrome.has_value());
  // The caret starts at the origin (box top-left, baseline one font-size
  // below the top), spanning the first line.
  EXPECT_DOUBLE_EQ(chrome->caretTopDoc.x, 10.0);
  EXPECT_DOUBLE_EQ(chrome->caretBottomDoc.x, 10.0);
  EXPECT_LT(chrome->caretTopDoc.y, chrome->caretBottomDoc.y);
  ASSERT_TRUE(chrome->frameCornersDoc.has_value());
  const std::array<Vector2d, 4>& corners = *chrome->frameCornersDoc;
  EXPECT_EQ(corners[0], Vector2d(10.0, 20.0));    // Top-left.
  EXPECT_EQ(corners[1], Vector2d(210.0, 20.0));   // Top-right.
  EXPECT_EQ(corners[2], Vector2d(210.0, 120.0));  // Bottom-right.
  EXPECT_EQ(corners[3], Vector2d(10.0, 120.0));   // Bottom-left.

  // Typing a character advances the caret X by its measured width.
  type("M");
  const auto afterTyping = tool.editingChrome(app);
  ASSERT_TRUE(afterTyping.has_value());
  EXPECT_GT(afterTyping->caretTopDoc.x, chrome->caretTopDoc.x);
}

TEST_F(TextToolTest, PointTextFrameUsesStableFontExtentsAndFadesAfterTyping) {
  doubleClickAt(Vector2d(50.0, 80.0));

  // Empty point text has no frame. Typing creates font geometry, but the
  // frame remains hidden until pointer movement.
  ASSERT_TRUE(tool.editingChrome(app).has_value());
  EXPECT_FALSE(tool.editingChrome(app)->frameCornersDoc.has_value());
  type("x");
  const auto hidden = tool.editingChrome(app);
  ASSERT_TRUE(hidden.has_value());
  ASSERT_TRUE(hidden->frameCornersDoc.has_value());
  EXPECT_FLOAT_EQ(hidden->frameOpacity, 0.0f);
  const Vector2d topLeft = (*hidden->frameCornersDoc)[0];
  EXPECT_EQ(tool.frameHandleIntentAt(topLeft, /*pixelsPerDocUnit=*/1.0,
                                     /*includeRotate=*/true)
                .kind,
            SelectionTransformHandleKind::None);
  tool.onMouseDown(app, topLeft, MouseModifiers{});
  EXPECT_FALSE(tool.isAdjustingFrame());
  EXPECT_TRUE(tool.isEditing());
  EXPECT_EQ(tool.caretIndex(), 0u);
  tool.onMouseUp(app, topLeft);

  tool.notifyPointerMoved(Vector2d(50.0, 80.0));
  EXPECT_FLOAT_EQ(tool.editingChrome(app)->frameOpacity, 0.0f);
  tool.notifyPointerMoved(Vector2d(52.0, 80.0));
  const auto revealed = tool.editingChrome(app);
  ASSERT_TRUE(revealed.has_value());
  ASSERT_TRUE(revealed->frameCornersDoc.has_value());
  EXPECT_FLOAT_EQ(revealed->frameOpacity, 1.0f);
  EXPECT_EQ(tool.frameHandleIntentAt(topLeft, /*pixelsPerDocUnit=*/1.0,
                                     /*includeRotate=*/true)
                .kind,
            SelectionTransformHandleKind::Resize);
  const double stableHeight = (*revealed->frameCornersDoc)[3].y - (*revealed->frameCornersDoc)[0].y;

  // A glyph with different ink extents must not change the em-box height.
  type("A");
  const auto fading = tool.editingChrome(app);
  ASSERT_TRUE(fading.has_value());
  ASSERT_TRUE(fading->frameCornersDoc.has_value());
  const double heightAfterTyping =
      (*fading->frameCornersDoc)[3].y - (*fading->frameCornersDoc)[0].y;
  EXPECT_NEAR(heightAfterTyping, stableHeight, 1e-6);
  EXPECT_TRUE(tool.nextPointFrameFadeWakeSeconds().has_value());

  std::this_thread::sleep_for(std::chrono::milliseconds(220));
  EXPECT_FLOAT_EQ(tool.editingChrome(app)->frameOpacity, 0.0f);
  EXPECT_FALSE(tool.nextPointFrameFadeWakeSeconds().has_value());
}

TEST_F(TextToolTest, BoxTextWrapsToBoxWidth) {
  // A narrow box: a handful of 32px characters exceeds 60 doc units.
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(70.0, 120.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(70.0, 120.0));
  ASSERT_TRUE(tool.isEditing());

  type("MMMM MMMM");

  // The measured line exceeds the 60-unit box, so the content wraps at the
  // word boundary into one <tspan> per display line.
  EXPECT_GE(tspanCount(), 2);
  EXPECT_EQ(tool.sessionContent(), U"MMMM MMMM");
}

class TextToolExistingTextTest : public TextToolTest {
protected:
  static constexpr std::string_view kSvgWithText =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="400" height="400">
           <text id="t" x="50" y="80" font-size="20" font-family="sans-serif">Hello</text>
         </svg>)";

  void SetUp() override { ASSERT_TRUE(app.loadFromString(kSvgWithText)); }

  /// A document point inside the glyph cell of character @p charIndex:
  /// the left or right quarter point of its extent, on the baseline side.
  Vector2d pointInChar(std::size_t charIndex, bool rightHalf) {
    svg::SVGTextElement element = text();
    const Box2d extent =
        element.withWriteAccess([&element, charIndex](svg::DocumentWriteAccess&, EntityHandle) {
          return ValueOrTestFailure(element.getExtentOfChar(charIndex));
        });
    EXPECT_FALSE(extent.isEmpty());
    const double x = rightHalf ? extent.topLeft.x + extent.size().x * 0.75
                               : extent.topLeft.x + extent.size().x * 0.25;
    const double y = extent.topLeft.y + extent.size().y * 0.5;
    return Vector2d(x, y);
  }
};

TEST_F(TextToolExistingTextTest, ClickOnExistingTextOpensEditSessionWithCaretAtClick) {
  clickAt(pointInChar(1, /*rightHalf=*/false));

  EXPECT_TRUE(tool.isEditing());
  EXPECT_EQ(textElementCount(), 1);
  EXPECT_EQ(tool.sessionContent(), U"Hello");
  EXPECT_EQ(tool.caretIndex(), 1u);

  type("X");
  EXPECT_EQ(text().textContent(), "HXello");
}

TEST_F(TextToolExistingTextTest, ClickToEditUsesScopedAccessUnderConcurrentDom) {
  // The live editor runs with ConcurrentDom threading, where every DOM read
  // (children, textContent, attributes, transforms) must happen inside a
  // scoped access - the session-open path SIGABRTs on
  // assertScopedEntityHandleAccessAllowed otherwise.
  app.document().document().setThreadingMode(svg::ThreadingMode::ConcurrentDom);

  clickAt(pointInChar(1, /*rightHalf=*/false));

  EXPECT_TRUE(tool.isEditing());
  EXPECT_EQ(tool.sessionContent(), U"Hello");
  EXPECT_EQ(tool.caretIndex(), 1u);
}

TEST_F(TextToolExistingTextTest, ClickInTrailingHalfPlacesCaretAfterCharacter) {
  clickAt(pointInChar(1, /*rightHalf=*/true));

  EXPECT_TRUE(tool.isEditing());
  EXPECT_EQ(tool.caretIndex(), 2u);
}

TEST_F(TextToolExistingTextTest, DragSelectionIsReplacedByTyping) {
  clickAt(pointInChar(0, /*rightHalf=*/false));

  const Vector2d selectionStart = pointInChar(1, /*rightHalf=*/false);
  const Vector2d selectionEnd = pointInChar(3, /*rightHalf=*/true);
  tool.onMouseDown(app, selectionStart, MouseModifiers{});
  tool.onMouseMove(app, selectionEnd, /*buttonHeld=*/true);
  tool.onMouseUp(app, selectionEnd);

  const std::optional<TextTool::SelectionRange> selection = tool.selectionRange();
  ASSERT_TRUE(selection.has_value());
  EXPECT_EQ(selection->start, 1u);
  EXPECT_EQ(selection->end, 4u);
  const std::optional<TextTool::EditingChrome> chrome = tool.editingChrome(app);
  ASSERT_TRUE(chrome.has_value());
  svg::SVGTextElement element = text();
  const Box2d expectedSelection =
      element.withWriteAccess([&element](svg::DocumentWriteAccess&, EntityHandle) {
        const Box2d emBox = element.objectBoundingBox();
        return Box2d(
            Vector2d(ValueOrTestFailure(element.getStartPositionOfChar(1u)).x, emBox.topLeft.y),
            Vector2d(ValueOrTestFailure(element.getEndPositionOfChar(3u)).x, emBox.bottomRight.y));
      });
  ASSERT_EQ(chrome->selectionQuadsDoc.size(), 1u);
  EXPECT_EQ(chrome->selectionQuadsDoc[0],
            (std::array<Vector2d, 4>{
                expectedSelection.topLeft,
                Vector2d(expectedSelection.bottomRight.x, expectedSelection.topLeft.y),
                expectedSelection.bottomRight,
                Vector2d(expectedSelection.topLeft.x, expectedSelection.bottomRight.y),
            }));

  tool.insertCodepoint(app, U'X');

  EXPECT_EQ(tool.sessionContent(), U"HXo");
  EXPECT_EQ(text().textContent(), "HXo");
  EXPECT_FALSE(tool.selectionRange().has_value());
}

TEST_F(TextToolExistingTextTest, SelectionHeightIsStableAcrossGlyphShapes) {
  clickAt(pointInChar(0, /*rightHalf=*/false));

  const auto selectCharacter = [this](std::size_t charIndex) {
    const Vector2d start = pointInChar(charIndex, /*rightHalf=*/false);
    const Vector2d end = pointInChar(charIndex, /*rightHalf=*/true);
    tool.onMouseDown(app, start, MouseModifiers{});
    tool.onMouseMove(app, end, /*buttonHeld=*/true);
    tool.onMouseUp(app, end);
    const std::optional<TextTool::EditingChrome> chrome = tool.editingChrome(app);
    EXPECT_TRUE(chrome.has_value());
    EXPECT_EQ(chrome->selectionQuadsDoc.size(), 1u);
    return chrome->selectionQuadsDoc.front();
  };

  const std::array<Vector2d, 4> uppercaseSelection = selectCharacter(0u);
  const std::array<Vector2d, 4> lowercaseSelection = selectCharacter(1u);
  svg::SVGTextElement element = text();
  const Box2d emBox = element.withWriteAccess(
      [&element](svg::DocumentWriteAccess&, EntityHandle) { return element.objectBoundingBox(); });

  EXPECT_NEAR(uppercaseSelection[0].y, emBox.topLeft.y, 1e-6);
  EXPECT_NEAR(uppercaseSelection[3].y, emBox.bottomRight.y, 1e-6);
  EXPECT_NEAR(lowercaseSelection[0].y, emBox.topLeft.y, 1e-6);
  EXPECT_NEAR(lowercaseSelection[3].y, emBox.bottomRight.y, 1e-6);
}

TEST_F(TextToolTest, DragSelectionAcrossWhitespaceKeepsNearestCaret) {
  constexpr std::string_view kTextSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="240" height="140">
           <text id="label" x="30" y="75" font-family="sans-serif" font-size="32"
             >Hello text</text>
         </svg>)";
  ASSERT_TRUE(app.loadFromString(kTextSvg));

  clickAt(Vector2d(55.0, 67.0));
  ASSERT_TRUE(tool.isEditing());
  svg::SVGTextElement element = text();
  const Vector2d spacePoint =
      element.withWriteAccess([&element](svg::DocumentWriteAccess&, EntityHandle) {
        const Vector2d start = ValueOrTestFailure(element.getStartPositionOfChar(5u));
        const Vector2d end = ValueOrTestFailure(element.getEndPositionOfChar(5u));
        return Vector2d(start.x + (end.x - start.x) * 0.25, start.y - 8.0);
      });
  tool.onMouseDown(app, Vector2d(43.0, 67.0), MouseModifiers{});
  tool.onMouseMove(app, spacePoint, /*buttonHeld=*/true);

  EXPECT_EQ(tool.caretIndex(), 5u);
  EXPECT_THAT(tool.selectionRange(), Optional(TextTool::SelectionRange{1u, 5u}));

  tool.onMouseUp(app, spacePoint);
  EXPECT_EQ(tool.caretIndex(), 5u);
  EXPECT_THAT(tool.selectionRange(), Optional(TextTool::SelectionRange{1u, 5u}));
}

TEST_F(TextToolExistingTextTest, ShiftNavigationAndSelectAllMaintainLogicalRanges) {
  clickAt(pointInChar(1, /*rightHalf=*/false));

  tool.moveCaret(app, TextTool::CaretMove::Right, /*extendSelection=*/true);
  tool.moveCaret(app, TextTool::CaretMove::Right, /*extendSelection=*/true);
  ASSERT_TRUE(tool.selectionRange().has_value());
  EXPECT_EQ(tool.selectionRange()->start, 1u);
  EXPECT_EQ(tool.selectionRange()->end, 3u);

  tool.backspace(app);
  EXPECT_EQ(tool.sessionContent(), U"Hlo");
  EXPECT_FALSE(tool.selectionRange().has_value());

  tool.selectAll();
  ASSERT_TRUE(tool.selectionRange().has_value());
  EXPECT_EQ(tool.selectionRange()->start, 0u);
  EXPECT_EQ(tool.selectionRange()->end, 3u);
  tool.insertCodepoint(app, U'X');
  EXPECT_EQ(tool.sessionContent(), U"X");
}

TEST_F(TextToolExistingTextTest, EditingExistingTextCommitRecordsEditUndo) {
  clickAt(pointInChar(4, /*rightHalf=*/true));
  ASSERT_EQ(tool.caretIndex(), 5u);
  type("!");
  ASSERT_TRUE(tool.commit(app));
  app.flushFrame();

  EXPECT_EQ(text().textContent(), "Hello!");
  ASSERT_TRUE(app.undoTimeline().nextUndoLabel().has_value());
  EXPECT_EQ(*app.undoTimeline().nextUndoLabel(), "Edit text");

  app.undo();
  app.flushFrame();
  EXPECT_EQ(text().textContent(), "Hello");
}

TEST_F(TextToolExistingTextTest, NextBoxGestureKeepsTextSessionUndoAndRedoSeparate) {
  const std::string before(app.document().document().source());
  clickAt(pointInChar(4, /*rightHalf=*/true));
  type("!");
  const std::string afterEdit(app.document().document().source());

  tool.onMouseDown(app, Vector2d(250.0, 250.0), MouseModifiers{});
  EXPECT_EQ(app.canUndo(), true);
  tool.onMouseMove(app, Vector2d(380.0, 350.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(380.0, 350.0));
  type("Next");
  ASSERT_EQ(tool.commit(app), true);
  app.flushFrame();
  const std::string afterBox(app.document().document().source());
  EXPECT_EQ(textElementCount(), 2);

  ASSERT_EQ(app.canUndo(), true);
  app.undo();
  app.flushFrame();
  EXPECT_EQ(app.document().document().source(), afterEdit);
  ASSERT_EQ(app.canUndo(), true);
  app.undo();
  app.flushFrame();
  EXPECT_EQ(app.document().document().source(), before);
  EXPECT_EQ(app.canUndo(), false);
  app.redo();
  app.flushFrame();
  EXPECT_EQ(app.document().document().source(), afterEdit);
  EXPECT_EQ(textElementCount(), 1);
  app.redo();
  app.flushFrame();
  EXPECT_EQ(app.document().document().source(), afterBox);
  EXPECT_EQ(app.canRedo(), false);
}

TEST_F(TextToolExistingTextTest, CommitToEmptyCanvasFinalizesUndoImmediately) {
  const std::string before(app.document().document().source());
  clickAt(pointInChar(4, /*rightHalf=*/true));
  type("!");
  const std::string afterEdit(app.document().document().source());
  clickAt(Vector2d(300.0, 300.0));
  ASSERT_EQ(app.canUndo(), true);
  app.undo();
  app.flushFrame();
  EXPECT_EQ(app.document().document().source(), before);
  EXPECT_EQ(app.canUndo(), false);
  app.redo();
  app.flushFrame();
  EXPECT_EQ(app.document().document().source(), afterEdit);
  EXPECT_EQ(app.canRedo(), false);
}

TEST_F(TextToolExistingTextTest, CanceledNextGestureDoesNotDelayOrDuplicatePriorUndo) {
  const std::string before(app.document().document().source());
  clickAt(pointInChar(4, /*rightHalf=*/true));
  type("!");
  const std::string afterEdit(app.document().document().source());
  tool.onMouseDown(app, Vector2d(300.0, 300.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(360.0, 360.0), /*buttonHeld=*/true);
  tool.cancel();
  ASSERT_EQ(app.canUndo(), true);
  app.undo();
  app.flushFrame();
  EXPECT_EQ(app.document().document().source(), before);
  EXPECT_EQ(app.canUndo(), false);
  app.redo();
  app.flushFrame();
  EXPECT_EQ(app.document().document().source(), afterEdit);
  EXPECT_EQ(textElementCount(), 1);
}

TEST_F(TextToolExistingTextTest, EmptyNextSessionDoesNotPollutePriorRedo) {
  const std::string before(app.document().document().source());
  clickAt(pointInChar(4, /*rightHalf=*/true));
  type("!");
  const std::string afterEdit(app.document().document().source());
  doubleClickAt(Vector2d(300.0, 300.0));
  ASSERT_EQ(tool.commit(app), true);
  EXPECT_EQ(textElementCount(), 1);
  ASSERT_EQ(app.canUndo(), true);
  app.undo();
  app.flushFrame();
  EXPECT_EQ(app.document().document().source(), before);
  EXPECT_EQ(app.canUndo(), false);
  app.redo();
  app.flushFrame();
  EXPECT_EQ(app.document().document().source(), afterEdit);
  EXPECT_EQ(textElementCount(), 1);
}

TEST_F(TextToolExistingTextTest, CommitToExistingTextFinalizesPriorSessionBeforeEditing) {
  ASSERT_EQ(app.loadFromString(R"(<svg xmlns="http://www.w3.org/2000/svg" width="400" height="400">
      <text x="50" y="80" font-size="20">Hello</text>
      <text id="second" x="50" y="200" font-size="20">World</text></svg>)"),
            true);
  const std::string before(app.document().document().source());
  clickAt(pointInChar(4, /*rightHalf=*/true));
  type("!");
  const std::string afterFirst(app.document().document().source());
  auto second = app.document().document().querySelector("#second")->cast<svg::SVGTextElement>();
  const Box2d extent = second.withWriteAccess([&second](svg::DocumentWriteAccess&, EntityHandle) {
    return ValueOrTestFailure(second.getExtentOfChar(0));
  });
  clickAt((extent.topLeft + extent.bottomRight) * 0.5);
  ASSERT_EQ(tool.isEditing(), true);
  EXPECT_EQ(tool.sessionContent(), U"World");
  EXPECT_EQ(app.canUndo(), true);
  type("X");
  ASSERT_EQ(tool.commit(app), true);
  app.flushFrame();
  const std::string afterSecond(app.document().document().source());
  app.undo();
  app.flushFrame();
  EXPECT_EQ(app.document().document().source(), afterFirst);
  app.undo();
  app.flushFrame();
  EXPECT_EQ(app.document().document().source(), before);
  EXPECT_EQ(app.canUndo(), false);
  app.redo();
  app.flushFrame();
  EXPECT_EQ(app.document().document().source(), afterFirst);
  app.redo();
  app.flushFrame();
  EXPECT_EQ(app.document().document().source(), afterSecond);
}

TEST_F(TextToolExistingTextTest, ClickInAndAwayWithoutTypingRecordsNoUndo) {
  clickAt(pointInChar(0, /*rightHalf=*/false));
  ASSERT_TRUE(tool.isEditing());

  clickAt(Vector2d(300.0, 300.0));
  app.flushFrame();

  EXPECT_FALSE(tool.isEditing());
  EXPECT_EQ(text().textContent(), "Hello");
  EXPECT_FALSE(app.canUndo());
}

TEST_F(TextToolExistingTextTest, EmptyingExistingTextDeletesItUndoably) {
  clickAt(pointInChar(4, /*rightHalf=*/true));
  ASSERT_EQ(tool.caretIndex(), 5u);
  for (int i = 0; i < 5; ++i) {
    tool.backspace(app);
  }
  ASSERT_TRUE(tool.commit(app));
  app.flushFrame();

  EXPECT_FALSE(hasTextElement());
  ASSERT_TRUE(app.undoTimeline().nextUndoLabel().has_value());
  EXPECT_EQ(*app.undoTimeline().nextUndoLabel(), "Delete text");

  app.undo();
  app.flushFrame();
  ASSERT_TRUE(hasTextElement());
  EXPECT_EQ(text().textContent(), "Hello");
}

TEST_F(TextToolExistingTextTest, ExistingTspanLinesReconstructAsHardBreaks) {
  constexpr std::string_view kMultiLineSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="400" height="400">
           <text id="t" x="50" y="80" font-size="20" font-family="sans-serif"
             ><tspan x="50">One</tspan><tspan x="50" dy="24">Two</tspan></text>
         </svg>)";
  ASSERT_TRUE(app.loadFromString(kMultiLineSvg));

  clickAt(pointInChar(0, /*rightHalf=*/false));

  EXPECT_TRUE(tool.isEditing());
  EXPECT_EQ(tool.sessionContent(), U"One\nTwo");
}

TEST_F(TextToolExistingTextTest, SelectionCanDisableInheritedBold) {
  constexpr std::string_view kBoldTextSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="400" height="400">
           <text id="t" x="50" y="80" font-size="20" font-family="sans-serif"
                 font-weight="bold">Hello</text>
         </svg>)";
  ASSERT_TRUE(app.loadFromString(kBoldTextSvg));
  clickAt(pointInChar(2, /*rightHalf=*/true));
  tool.selectAll();
  tool.toggleBold(app);

  EXPECT_THAT(attr(text(), "font-weight"), Eq("bold"));
  ASSERT_EQ(tspanCount(), 1);
  EXPECT_THAT(attr(*text().firstChild(), "font-weight"), Eq("normal"));
  EXPECT_FALSE(tool.activeStyle().bold);
  EXPECT_THAT(tool.sessionContent(), Eq(U"Hello"));
}

TEST_F(TextToolExistingTextTest, NumericWeightObliqueAndCombinedDecorationAreActive) {
  constexpr std::string_view kStyledTextSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="400" height="400">
           <text id="t" x="50" y="80" font-size="20" font-family="sans-serif"
                 font-weight="700" font-style="oblique"
                 text-decoration="underline overline">Hello</text>
         </svg>)";
  ASSERT_TRUE(app.loadFromString(kStyledTextSvg));
  clickAt(pointInChar(2, /*rightHalf=*/true));

  EXPECT_TRUE(tool.activeStyle().bold);
  EXPECT_TRUE(tool.activeStyle().italic);
  EXPECT_TRUE(tool.activeStyle().underline);
}

TEST_F(TextToolExistingTextTest, ClassAndInlineStylesRemainActiveInEditedRuns) {
  constexpr std::string_view kCssTextSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="400" height="400">
           <style>.styled { font-weight: 700; font-style: oblique; }</style>
           <text id="t" class="styled" x="50" y="80" font-size="20"
                 style="text-decoration: underline overline">Hello</text>
         </svg>)";
  ASSERT_TRUE(app.loadFromString(kCssTextSvg));
  clickAt(pointInChar(2, /*rightHalf=*/true));
  EXPECT_TRUE(tool.activeStyle().bold);
  EXPECT_TRUE(tool.activeStyle().italic);
  EXPECT_TRUE(tool.activeStyle().underline);

  tool.selectAll();
  tool.toggleBold(app);
  EXPECT_FALSE(tool.activeStyle().bold);
  EXPECT_TRUE(tool.activeStyle().italic);
  EXPECT_THAT(attr(*text().firstChild(), "font-weight"), Eq("normal"));
  ASSERT_TRUE(tool.commit(app));
  clickAt(pointInChar(2, /*rightHalf=*/true));
  EXPECT_FALSE(tool.activeStyle().bold);
  EXPECT_TRUE(tool.activeStyle().italic);
  EXPECT_TRUE(tool.activeStyle().underline);
}

TEST_F(TextToolExistingTextTest, PartialUnderlineToggleKeepsOtherDecorationLines) {
  constexpr std::string_view kDecoratedTextSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="400" height="400">
           <text id="t" x="50" y="80" font-size="20" font-family="sans-serif"
                 style="text-decoration: underline overline">Hello</text>
         </svg>)";
  ASSERT_TRUE(app.loadFromString(kDecoratedTextSvg));
  clickAt(pointInChar(0, /*rightHalf=*/false));
  tool.moveCaret(app, TextTool::CaretMove::Right);
  tool.moveCaret(app, TextTool::CaretMove::Right, /*extendSelection=*/true);
  tool.moveCaret(app, TextTool::CaretMove::Right, /*extendSelection=*/true);
  ASSERT_THAT(tool.selectionRange(), Optional(TextTool::SelectionRange{1u, 3u}));
  tool.toggleUnderline(app);

  EXPECT_FALSE(tool.activeStyle().underline);
  ASSERT_EQ(tspanCount(), 3);
  svg::SVGElement first = *text().firstChild();
  svg::SVGElement middle = *first.nextSibling();
  svg::SVGElement last = *middle.nextSibling();
  EXPECT_THAT(attr(first, "text-decoration"), Eq("underline"));
  EXPECT_THAT(attr(middle, "text-decoration"), Eq(""));
  EXPECT_THAT(attr(last, "text-decoration"), Eq("underline"));
  EXPECT_THAT(text().getComputedStyle().textDecoration.get(),
              Optional(svg::TextDecoration::Overline));
}

TEST_F(TextToolExistingTextTest, ExistingTspanOverrideWinsOverRootStyle) {
  constexpr std::string_view kSpanOverrideSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="400" height="400">
           <text id="t" x="50" y="80" font-size="20" font-family="sans-serif"
                 style="font-weight: 700; font-style: oblique"
             ><tspan style="font-weight: normal; font-style: normal">Hi</tspan></text>
         </svg>)";
  ASSERT_TRUE(app.loadFromString(kSpanOverrideSvg));
  clickAt(pointInChar(0, /*rightHalf=*/true));

  EXPECT_FALSE(tool.activeStyle().bold);
  EXPECT_FALSE(tool.activeStyle().italic);
  EXPECT_THAT(tool.sessionContent(), Eq(U"Hi"));
}

TEST_F(TextToolExistingTextTest, PositionedStyledTspanIsNotDestructivelyRebuilt) {
  constexpr std::string_view kRichTextSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="400" height="400">
           <style>.accent { font-family: serif; }</style>
           <text id="t" x="50" y="80" font-size="20"
             ><tspan id="segment" x="90" dx="2" fill="red" class="accent">Hi</tspan></text>
         </svg>)";
  ASSERT_TRUE(app.loadFromString(kRichTextSvg));
  const std::string before(app.document().document().source());
  clickAt(pointInChar(0, /*rightHalf=*/true));

  EXPECT_FALSE(tool.isEditing());
  EXPECT_THAT(std::string(app.document().document().source()), Eq(before));
  EXPECT_TRUE(app.document().document().querySelector("#segment").has_value());
  EXPECT_EQ(app.document().queue().size(), 0u);
}

TEST_F(TextToolExistingTextTest, TransformedTextClickMapsThroughElementTransform) {
  constexpr std::string_view kTransformedSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="400" height="400">
           <text id="t" x="50" y="80" font-size="20" font-family="sans-serif"
                 transform="translate(100 40)">Hello</text>
         </svg>)svg";
  ASSERT_TRUE(app.loadFromString(kTransformedSvg));

  // pointInChar reads text-local extents; the click arrives in document
  // space, offset by the element transform.
  const Vector2d documentPoint = pointInChar(1, /*rightHalf=*/false) + Vector2d(100.0, 40.0);
  clickAt(documentPoint);

  EXPECT_TRUE(tool.isEditing());
  EXPECT_EQ(tool.caretIndex(), 1u);

  // The caret chrome maps back into document space through the transform.
  const auto chrome = tool.editingChrome(app);
  ASSERT_TRUE(chrome.has_value());
  svg::SVGTextElement element = text();
  const Box2d emBox = element.withWriteAccess(
      [&element](svg::DocumentWriteAccess&, EntityHandle) { return element.objectBoundingBox(); });
  EXPECT_NEAR(chrome->caretTopDoc.y, emBox.topLeft.y + 40.0, 1.0);
  EXPECT_NEAR(chrome->caretBottomDoc.y, emBox.bottomRight.y + 40.0, 1.0);
  EXPECT_GT(chrome->caretTopDoc.x, 150.0);
}

TEST_F(TextToolExistingTextTest, FocusedUseMapsCaretAndFrameIntoTheInstance) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="400" height="240">
      <defs><text id="t" x="10" y="40" font-size="20" font-family="sans-serif">Hello</text></defs>
      <use id="instance" href="#t" x="100" y="35"/>
    </svg>)svg";
  ASSERT_TRUE(app.loadFromString(kSvg));
  const auto instance = app.document().document().querySelector("#instance");
  ASSERT_THAT(instance, testing::Ne(std::nullopt));
  ASSERT_TRUE(app.enterUseEdit(*instance));

  clickAt(pointInChar(1, /*rightHalf=*/false) + Vector2d(100, 35));
  ASSERT_TRUE(tool.isEditing());
  EXPECT_EQ(tool.caretIndex(), 1u);
  const auto chrome = tool.editingChrome(app);
  ASSERT_THAT(chrome, testing::Ne(std::nullopt));
  EXPECT_GT(chrome->caretTopDoc.x, 110.0);
  EXPECT_GT(chrome->caretTopDoc.y, 45.0);
  EXPECT_GT(chrome->caretBottomDoc.y, 72.0);
  ASSERT_THAT(chrome->frameCornersDoc, testing::Ne(std::nullopt));
  EXPECT_GE(chrome->frameCornersDoc->front().x, 110.0);
}

TEST_F(TextToolExistingTextTest, FocusedUseUsesOccurrenceFontSizeForCaretAndFrame) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="500" height="240">
      <defs><text id="t" x="10" y="50" font-family="sans-serif">M😀MM</text></defs>
      <use id="instance" href="#t" x="100" y="35" font-size="40"/>
    </svg>)svg";
  ASSERT_TRUE(app.loadFromString(kSvg));
  const auto instance = app.document().document().querySelector("#instance");
  const auto source = app.document().document().querySelector("#t");
  ASSERT_THAT(instance, testing::Ne(std::nullopt));
  ASSERT_THAT(source, testing::Ne(std::nullopt));
  ASSERT_TRUE(app.enterUseEdit(*instance));
  const auto occurrence = svg::DonnerController(app.document().document())
                              .textOccurrenceGeometry(instance->cast<svg::SVGGraphicsElement>(),
                                                      source->cast<svg::SVGTextElement>());
  ASSERT_THAT(occurrence, testing::Ne(std::nullopt));
  ASSERT_THAT(occurrence->characters, testing::SizeIs(5));
  const auto& second = occurrence->characters[1];
  const Vector2d localPoint = (second.startPosition + second.endPosition) * 0.5;
  clickAt(app.focusedInstanceFromSource().transformPosition(localPoint));

  ASSERT_TRUE(tool.isEditing());
  EXPECT_EQ(tool.caretIndex(), 1u);
  const auto chrome = tool.editingChrome(app);
  ASSERT_THAT(chrome, testing::Ne(std::nullopt));
  ASSERT_THAT(chrome->frameCornersDoc, testing::Ne(std::nullopt));
  EXPECT_GT(chrome->frameCornersDoc->at(2).y - chrome->frameCornersDoc->at(0).y, 30.0);
  const Vector2d occurrenceBottomRight = chrome->frameCornersDoc->at(2);
  EXPECT_EQ(tool.frameHandleIntentAt(occurrenceBottomRight, 1.0, /*includeRotate=*/true).kind,
            SelectionTransformHandleKind::Resize);
  const Box2d authoredFrame = source->cast<svg::SVGTextElement>().objectBoundingBox();
  const Vector2d authoredBottomRight =
      app.focusedInstanceFromSource().transformPosition(authoredFrame.bottomRight);
  EXPECT_EQ(tool.frameHandleIntentAt(authoredBottomRight, 1.0, /*includeRotate=*/true).kind,
            SelectionTransformHandleKind::None);

  tool.onMouseDown(app, occurrenceBottomRight, MouseModifiers{});
  EXPECT_TRUE(tool.isAdjustingFrame());
  tool.onMouseUp(app, occurrenceBottomRight);
}

TEST_F(TextToolExistingTextTest, FocusedUseSelectionUsesOccurrenceCharacterPositions) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="500" height="240">
      <defs><text id="t" x="10" y="50" font-family="sans-serif">MMMM</text></defs>
      <use id="instance" href="#t" x="100" y="35" font-size="40"/>
    </svg>)svg";
  ASSERT_TRUE(app.loadFromString(kSvg));
  const auto instance = app.document().document().querySelector("#instance");
  const auto source = app.document().document().querySelector("#t");
  ASSERT_THAT(instance, testing::Ne(std::nullopt));
  ASSERT_THAT(source, testing::Ne(std::nullopt));
  ASSERT_TRUE(app.enterUseEdit(*instance));
  const auto occurrence = svg::DonnerController(app.document().document())
                              .textOccurrenceGeometry(instance->cast<svg::SVGGraphicsElement>(),
                                                      source->cast<svg::SVGTextElement>());
  ASSERT_THAT(occurrence, testing::Ne(std::nullopt));
  ASSERT_THAT(occurrence->characters, testing::SizeIs(4));
  clickAt(app.focusedInstanceFromSource().transformPosition(
      (occurrence->characters[0].startPosition + occurrence->characters[0].endPosition) * 0.5));
  tool.moveCaret(app, TextTool::CaretMove::LineStart);
  tool.moveCaret(app, TextTool::CaretMove::Right, /*extendSelection=*/true);
  tool.moveCaret(app, TextTool::CaretMove::Right, /*extendSelection=*/true);

  const auto chrome = tool.editingChrome(app);
  ASSERT_THAT(chrome, testing::Ne(std::nullopt));
  ASSERT_THAT(chrome->selectionQuadsDoc, testing::SizeIs(1));
  const double expectedStart =
      app.focusedInstanceFromSource().transformPosition(occurrence->characters[0].startPosition).x;
  const double expectedEnd =
      app.focusedInstanceFromSource().transformPosition(occurrence->characters[1].endPosition).x;
  EXPECT_NEAR(chrome->selectionQuadsDoc.front()[0].x, expectedStart, 1e-6);
  EXPECT_NEAR(chrome->selectionQuadsDoc.front()[1].x, expectedEnd, 1e-6);
}

TEST_F(TextToolExistingTextTest, FocusedUseSoftWrapCaretUsesNextOccurrenceLineStart) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="500" height="320">
      <defs><text id="t" x="10" y="50" font-family="sans-serif"
        data-donner-text-box-x="10" data-donner-text-box-y="10"
        data-donner-text-box-width="50" data-donner-text-box-height="180">MMMM MMMM</text></defs>
      <use id="instance" href="#t" x="100" y="35" font-size="40"/>
    </svg>)svg";
  ASSERT_TRUE(app.loadFromString(kSvg));
  const auto instance = app.document().document().querySelector("#instance");
  const auto source = app.document().document().querySelector("#t");
  ASSERT_THAT(instance, testing::Ne(std::nullopt));
  ASSERT_THAT(source, testing::Ne(std::nullopt));
  ASSERT_TRUE(app.enterUseEdit(*instance));
  auto occurrence = svg::DonnerController(app.document().document())
                        .textOccurrenceGeometry(instance->cast<svg::SVGGraphicsElement>(),
                                                source->cast<svg::SVGTextElement>());
  ASSERT_THAT(occurrence, testing::Ne(std::nullopt));
  clickAt(app.focusedInstanceFromSource().transformPosition(
      (occurrence->characters.front().startPosition + occurrence->characters.front().endPosition) *
      0.5));
  tool.insertCodepoint(app, U'X');
  occurrence = svg::DonnerController(app.document().document())
                   .textOccurrenceGeometry(instance->cast<svg::SVGGraphicsElement>(),
                                           source->cast<svg::SVGTextElement>());
  ASSERT_THAT(occurrence, testing::Ne(std::nullopt));
  ASSERT_GE(occurrence->characters.size(), 2u);
  const double firstBaseline = occurrence->characters.front().startPosition.y;
  const auto nextLine = std::ranges::find_if(occurrence->characters, [&](const auto& character) {
    return std::abs(character.startPosition.y - firstBaseline) > 0.25;
  });
  ASSERT_NE(nextLine, occurrence->characters.end());
  tool.moveCaret(app, TextTool::CaretMove::LineStart);
  tool.moveCaret(app, TextTool::CaretMove::Down);
  tool.moveCaret(app, TextTool::CaretMove::LineStart);

  const auto chrome = tool.editingChrome(app);
  ASSERT_THAT(chrome, testing::Ne(std::nullopt));
  const double expectedX =
      app.focusedInstanceFromSource().transformPosition(nextLine->startPosition).x;
  EXPECT_NEAR(chrome->caretTopDoc.x, expectedX, 1e-6);
}

TEST_F(TextToolExistingTextTest, FocusedUseFrameKeepsAuthoredBoxAndOccurrenceStroke) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="600" height="240">
      <defs><text id="t" x="10" y="50" font-family="sans-serif"
        data-donner-text-box-x="8" data-donner-text-box-y="12"
        data-donner-text-box-width="24" data-donner-text-box-height="18">MMMM</text></defs>
      <use id="plain" href="#t" x="100" font-size="40"/>
      <use id="stroked" href="#t" x="300" font-size="40" stroke="black" stroke-width="10"/>
    </svg>)svg";
  ASSERT_TRUE(app.loadFromString(kSvg));
  const auto source = app.document().document().querySelector("#t");
  const auto plain = app.document().document().querySelector("#plain");
  const auto stroked = app.document().document().querySelector("#stroked");
  ASSERT_THAT(source, testing::Ne(std::nullopt));
  ASSERT_THAT(plain, testing::Ne(std::nullopt));
  ASSERT_THAT(stroked, testing::Ne(std::nullopt));
  svg::DonnerController controller(app.document().document());
  const auto plainGeometry = controller.textOccurrenceGeometry(
      plain->cast<svg::SVGGraphicsElement>(), source->cast<svg::SVGTextElement>());
  const auto strokedGeometry = controller.textOccurrenceGeometry(
      stroked->cast<svg::SVGGraphicsElement>(), source->cast<svg::SVGTextElement>());
  ASSERT_THAT(plainGeometry, testing::Ne(std::nullopt));
  ASSERT_THAT(strokedGeometry, testing::Ne(std::nullopt));
  const auto plainReference = plain->cast<svg::SVGUseElement>().instanceReference();
  const auto strokedReference = stroked->cast<svg::SVGUseElement>().instanceReference();
  ASSERT_THAT(plainReference, testing::Ne(std::nullopt));
  ASSERT_THAT(strokedReference, testing::Ne(std::nullopt));
  const auto text = source->cast<svg::SVGTextElement>();
  const auto plainFrame = TextOccurrenceFrameLocal(
      text, *plainGeometry, text.elementFromWorld() * plainReference->instanceFromSource);
  const auto strokedFrame = TextOccurrenceFrameLocal(
      text, *strokedGeometry, text.elementFromWorld() * strokedReference->instanceFromSource);
  ASSERT_THAT(plainFrame, testing::Ne(std::nullopt));
  ASSERT_THAT(strokedFrame, testing::Ne(std::nullopt));

  EXPECT_TRUE(plainFrame->contains(Vector2d(8, 12)));
  EXPECT_TRUE(plainFrame->contains(Vector2d(32, 30)));
  EXPECT_GT(strokedFrame->width(), plainFrame->width());
  EXPECT_GT(strokedFrame->height(), plainFrame->height());
}

TEST_F(TextToolExistingTextTest, FocusedUseEmptyLineUsesOccurrenceLeadingAndHeight) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="500" height="300">
      <defs><text id="t" x="10" y="50" font-family="sans-serif">A</text></defs>
      <use id="instance" href="#t" x="100" y="35" font-size="40"/>
    </svg>)svg";
  ASSERT_TRUE(app.loadFromString(kSvg));
  const auto instance = app.document().document().querySelector("#instance");
  ASSERT_THAT(instance, testing::Ne(std::nullopt));
  ASSERT_TRUE(app.enterUseEdit(*instance));
  clickAt(pointInChar(0, /*rightHalf=*/true) + Vector2d(100, 35));
  ASSERT_TRUE(tool.isEditing());
  tool.moveCaret(app, TextTool::CaretMove::LineEnd);
  tool.insertNewline(app);
  tool.insertNewline(app);
  type("B");

  tool.moveCaret(app, TextTool::CaretMove::Up);
  const auto emptyLine = tool.editingChrome(app);
  ASSERT_THAT(emptyLine, testing::Ne(std::nullopt));
  tool.moveCaret(app, TextTool::CaretMove::Up);
  const auto firstLine = tool.editingChrome(app);
  ASSERT_THAT(firstLine, testing::Ne(std::nullopt));
  EXPECT_GT(emptyLine->caretTopDoc.y - firstLine->caretTopDoc.y, 30.0);
  EXPECT_GT(emptyLine->caretBottomDoc.y - emptyLine->caretTopDoc.y, 30.0);
}

TEST_F(TextToolExistingTextTest, FocusedUseCaretMapsSupplementaryTextAcrossAHardBreak) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="500" height="300">
      <defs><text id="t" x="10" y="50" font-family="sans-serif">M😀MM</text></defs>
      <use id="instance" href="#t" x="100" y="35" font-size="40"/>
    </svg>)svg";
  ASSERT_TRUE(app.loadFromString(kSvg));
  const auto instance = app.document().document().querySelector("#instance");
  const auto source = app.document().document().querySelector("#t");
  ASSERT_THAT(instance, testing::Ne(std::nullopt));
  ASSERT_THAT(source, testing::Ne(std::nullopt));
  ASSERT_TRUE(app.enterUseEdit(*instance));
  auto occurrence = svg::DonnerController(app.document().document())
                        .textOccurrenceGeometry(instance->cast<svg::SVGGraphicsElement>(),
                                                source->cast<svg::SVGTextElement>());
  ASSERT_THAT(occurrence, testing::Ne(std::nullopt));
  const auto& first = occurrence->characters.front();
  clickAt(app.focusedInstanceFromSource().transformPosition(
      (first.startPosition + first.endPosition) * 0.5));
  ASSERT_TRUE(tool.isEditing());
  tool.moveCaret(app, TextTool::CaretMove::LineStart);
  tool.moveCaret(app, TextTool::CaretMove::Right);
  tool.moveCaret(app, TextTool::CaretMove::Right);
  tool.insertNewline(app);
  occurrence = svg::DonnerController(app.document().document())
                   .textOccurrenceGeometry(instance->cast<svg::SVGGraphicsElement>(),
                                           source->cast<svg::SVGTextElement>());
  ASSERT_THAT(occurrence, testing::Ne(std::nullopt));
  ASSERT_GE(occurrence->characters.size(), 4u);
  const auto& afterBreak = occurrence->characters[3];
  clickAt(app.focusedInstanceFromSource().transformPosition(
      (afterBreak.startPosition + afterBreak.endPosition) * 0.5));

  EXPECT_EQ(tool.caretIndex(), 3u);
  const auto chrome = tool.editingChrome(app);
  ASSERT_THAT(chrome, testing::Ne(std::nullopt));
  const Vector2d expectedStart =
      app.focusedInstanceFromSource().transformPosition(afterBreak.startPosition);
  EXPECT_NEAR(chrome->caretTopDoc.x, expectedStart.x, 1e-6);

  tool.moveCaret(app, TextTool::CaretMove::LineEnd);
  tool.insertNewline(app);
  auto emptyLineChrome = tool.editingChrome(app);
  ASSERT_THAT(emptyLineChrome, testing::Ne(std::nullopt));
  const double expectedLineStartX =
      app.focusedInstanceFromSource().transformPosition(Vector2d(10, 0)).x;
  EXPECT_NEAR(emptyLineChrome->caretTopDoc.x, expectedLineStartX, 1e-6);
  tool.insertNewline(app);
  emptyLineChrome = tool.editingChrome(app);
  ASSERT_THAT(emptyLineChrome, testing::Ne(std::nullopt));
  EXPECT_NEAR(emptyLineChrome->caretTopDoc.x, expectedLineStartX, 1e-6);
}

TEST_F(TextToolExistingTextTest, BoxTextSoftWrapRoundTripsThroughReedit) {
  ASSERT_TRUE(app.loadFromString(kEmptySvg));

  // Author box text narrow enough to soft-wrap.
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(70.0, 120.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(70.0, 120.0));
  ASSERT_TRUE(tool.isEditing());
  type("MMMM MMMM");
  ASSERT_GE(tspanCount(), 2);
  ASSERT_TRUE(tool.commit(app));
  app.flushFrame();

  // Re-open the session by clicking the first glyph: soft-wrapped tspans
  // join back without hard breaks.
  clickAt(pointInChar(0, /*rightHalf=*/false));
  EXPECT_TRUE(tool.isEditing());
  EXPECT_EQ(tool.sessionContent(), U"MMMM MMMM");
}

TEST_F(TextToolTest, FrameHandleResizeReflowsBoxWithoutScalingGlyphs) {
  // Box text narrow enough to wrap: box (10,20)-(70,120).
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(70.0, 120.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(70.0, 120.0));
  ASSERT_TRUE(tool.isEditing());
  type("MMMM MMMM");
  ASSERT_GE(tspanCount(), 2);

  // Grab the bottom-right frame handle and drag it out to (410,140): with
  // the text tool this resizes the BOX (reflow), never the glyphs.
  tool.onMouseDown(app, Vector2d(70.0, 120.0), MouseModifiers{});
  EXPECT_TRUE(tool.isAdjustingFrame());
  tool.onMouseMove(app, Vector2d(410.0, 140.0), /*buttonHeld=*/true);
  // Pointer moves update only the local frame preview. DOM rewrap and source
  // writeback are deferred until release so the drag path stays cheap.
  EXPECT_THAT(attr(text(), "data-donner-text-box-width"), Eq("60"));
  EXPECT_FALSE(app.document().hasPendingMutations());
  const auto resizePreview = tool.editingChrome(app);
  ASSERT_TRUE(resizePreview.has_value());
  ASSERT_TRUE(resizePreview->frameCornersDoc.has_value());
  EXPECT_EQ((*resizePreview->frameCornersDoc)[2], Vector2d(410.0, 140.0));
  tool.onMouseUp(app, Vector2d(410.0, 140.0));
  EXPECT_FALSE(tool.isAdjustingFrame());
  EXPECT_TRUE(tool.isEditing());

  svg::SVGTextElement element = text();
  EXPECT_THAT(attr(element, "data-donner-text-box-width"), Eq("400"));
  EXPECT_THAT(attr(element, "data-donner-text-box-height"), Eq("120"));
  EXPECT_THAT(attr(element, "x"), Eq("10"));
  EXPECT_THAT(attr(element, "y"), Eq("52"));
  // No glyph scaling: font-size and transform untouched.
  EXPECT_THAT(attr(element, "font-size"), Eq("32"));
  EXPECT_THAT(attr(element, "transform"), Eq(""));
  // The wider frame no longer wraps the content.
  EXPECT_EQ(tspanCount(), 0);
  EXPECT_EQ(element.textContent(), "MMMM MMMM");
}

TEST_F(TextToolTest, TopEdgeFrameResizeKeepsTextBaselineFixed) {
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(70.0, 120.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(70.0, 120.0));
  ASSERT_TRUE(tool.isEditing());
  type("Hi");

  const std::optional<TextTool::EditingChrome> beforeResize = tool.editingChrome(app);
  ASSERT_TRUE(beforeResize.has_value());
  ASSERT_TRUE(beforeResize->frameCornersDoc.has_value());
  const Vector2d caretTopBefore = beforeResize->caretTopDoc;
  const Vector2d caretBottomBefore = beforeResize->caretBottomDoc;

  tool.onMouseDown(app, Vector2d(70.0, 20.0), MouseModifiers{});
  ASSERT_TRUE(tool.isResizingFrame());
  tool.onMouseMove(app, Vector2d(90.0, 10.0), /*buttonHeld=*/true);

  const std::optional<TextTool::EditingChrome> resizePreview = tool.editingChrome(app);
  ASSERT_TRUE(resizePreview.has_value());
  ASSERT_TRUE(resizePreview->frameCornersDoc.has_value());
  EXPECT_EQ(*resizePreview->frameCornersDoc,
            (std::array<Vector2d, 4>{Vector2d(10.0, 10.0), Vector2d(90.0, 10.0),
                                     Vector2d(90.0, 120.0), Vector2d(10.0, 120.0)}));
  EXPECT_EQ(resizePreview->caretTopDoc, caretTopBefore);
  EXPECT_EQ(resizePreview->caretBottomDoc, caretBottomBefore);

  tool.onMouseUp(app, Vector2d(90.0, 10.0));
  EXPECT_THAT(attr(text(), "x"), Eq("10"));
  EXPECT_THAT(attr(text(), "y"), Eq("52"));
  EXPECT_THAT(attr(text(), "data-donner-text-box-x"), Eq("10"));
  EXPECT_THAT(attr(text(), "data-donner-text-box-y"), Eq("10"));
  EXPECT_THAT(attr(text(), "data-donner-text-box-width"), Eq("80"));
  EXPECT_THAT(attr(text(), "data-donner-text-box-height"), Eq("110"));

  ASSERT_TRUE(tool.commit(app));
  app.flushFrame();
  svg::SVGTextElement resizedText = text();
  const Box2d firstGlyphExtent =
      resizedText.withWriteAccess([&resizedText](svg::DocumentWriteAccess&, EntityHandle) {
        return ValueOrTestFailure(resizedText.getExtentOfChar(0));
      });
  clickAt((firstGlyphExtent.topLeft + firstGlyphExtent.bottomRight) * 0.5);
  ASSERT_TRUE(tool.isEditing());
  const std::optional<TextTool::EditingChrome> reopened = tool.editingChrome(app);
  ASSERT_TRUE(reopened.has_value());
  ASSERT_TRUE(reopened->frameCornersDoc.has_value());
  EXPECT_EQ(*reopened->frameCornersDoc, *resizePreview->frameCornersDoc);
}

TEST_F(TextToolTest, FrameResizeConvertsPointTextToUserSizedBox) {
  doubleClickAt(Vector2d(50.0, 80.0));
  type("Hello");
  ASSERT_THAT(attr(text(), "data-donner-text-box-width"), Eq(""));

  // Point text: grab the stable font em-box frame's bottom-right corner and
  // drag outward. The text becomes user-sized box text.
  svg::SVGTextElement element = text();
  const auto chrome = tool.editingChrome(app);
  ASSERT_TRUE(chrome.has_value());
  ASSERT_TRUE(chrome->frameCornersDoc.has_value());
  const std::array<Vector2d, 4>& corners = *chrome->frameCornersDoc;
  const Box2d pointFrame(corners[0], corners[2]);

  tool.notifyPointerMoved(pointFrame.bottomRight);
  ASSERT_FLOAT_EQ(tool.editingChrome(app)->frameOpacity, 1.0f);
  tool.onMouseDown(app, pointFrame.bottomRight, MouseModifiers{});
  EXPECT_TRUE(tool.isAdjustingFrame());
  tool.onMouseMove(app, pointFrame.bottomRight + Vector2d(60.0, 40.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, pointFrame.bottomRight + Vector2d(60.0, 40.0));
  EXPECT_TRUE(tool.isEditing());

  const std::string widthAttr = attr(text(), "data-donner-text-box-width");
  const std::string heightAttr = attr(text(), "data-donner-text-box-height");
  ASSERT_FALSE(widthAttr.empty());
  ASSERT_FALSE(heightAttr.empty());
  EXPECT_NEAR(std::stod(widthAttr), pointFrame.size().x + 60.0, 1e-6);
  EXPECT_NEAR(std::stod(heightAttr), pointFrame.size().y + 40.0, 1e-6);
  EXPECT_EQ(text().textContent(), "Hello");
  EXPECT_THAT(attr(text(), "font-size"), Eq("32"));
  EXPECT_THAT(attr(text(), "transform"), Eq(""));
}

TEST_F(TextToolTest, RotateRingRotatesElementKeepingFrameAttributes) {
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(70.0, 120.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(70.0, 120.0));
  ASSERT_TRUE(tool.isEditing());
  type("Hi");

  // Press in the rotate ring outside the bottom-right corner (distance
  // ~19.8px at zoom 1: outside the resize handle, inside the ring).
  tool.onMouseDown(app, Vector2d(84.0, 134.0), MouseModifiers{});
  EXPECT_TRUE(tool.isAdjustingFrame());
  // Sweep the pointer around the frame center to rotate.
  tool.onMouseMove(app, Vector2d(10.0, 134.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(10.0, 134.0));
  EXPECT_TRUE(tool.isEditing());

  svg::SVGTextElement element = text();
  // `setTransform` writes the transform component (the attribute string is
  // reflected by the shell's source writeback, not at this layer).
  const Transform2d transform =
      element.withReadAccess([&element](svg::DocumentReadAccess&, EntityHandle) {
        return element.cast<svg::SVGGraphicsElement>().transform();
      });
  EXPECT_FALSE(transform.isIdentity()) << "rotate ring must rotate the element";
  // Rotate never rewrites the frame: box attributes and font-size stay.
  EXPECT_THAT(attr(element, "data-donner-text-box-width"), Eq("60"));
  EXPECT_THAT(attr(element, "data-donner-text-box-height"), Eq("100"));
  EXPECT_THAT(attr(element, "font-size"), Eq("32"));
}

// Regression coverage for a main-thread self-deadlock observed in the live editor. The rotate
// gesture used to hold a ConcurrentDom read guard while calling the lazy transform() accessor,
// which attempts to acquire the same document's write lock. Starting the gesture would then wait
// forever for its own read guard to drain.
TEST_F(TextToolTest, RotateRingStartsUnderConcurrentDomWithoutSelfDeadlock) {
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(70.0, 120.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(70.0, 120.0));
  ASSERT_TRUE(tool.isEditing());
  type("Hi");

  app.document().document().setThreadingMode(svg::ThreadingMode::ConcurrentDom);

  tool.onMouseDown(app, Vector2d(84.0, 134.0), MouseModifiers{});

  EXPECT_TRUE(tool.isRotatingFrame());
}

TEST_F(TextToolTest, RotatedFrameStaysOrientedAndResizesInLocalSpace) {
  // Box (10,20)-(70,120), center (40,70). Rotate ~45 degrees via the rotate
  // ring, then verify the hard invariant: the frame chrome and its handles
  // stay an oriented bounding box aligned to the text's rotation (never the
  // axis-aligned envelope), and a subsequent resize operates in the box's
  // local rotated space.
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(70.0, 120.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(70.0, 120.0));
  ASSERT_TRUE(tool.isEditing());
  type("Hi");

  // Press in the rotate ring outside the bottom-right corner, then sweep the
  // pointer 45 degrees around the frame center.
  const Vector2d center(40.0, 70.0);
  const Vector2d ringStart(84.0, 134.0);
  tool.onMouseDown(app, ringStart, MouseModifiers{});
  ASSERT_TRUE(tool.isRotatingFrame());
  const Vector2d startDelta = ringStart - center;
  const double startAngle = std::atan2(startDelta.y, startDelta.x);
  const double radius = startDelta.length();
  const double angle = startAngle + MathConstants<double>::kPi / 4.0;
  const Vector2d ringEnd = center + Vector2d(std::cos(angle), std::sin(angle)) * radius;
  tool.onMouseMove(app, ringEnd, /*buttonHeld=*/true);
  tool.onMouseUp(app, ringEnd);
  ASSERT_TRUE(tool.isEditing());

  // The frame chrome is an oriented quad: side lengths match the authored
  // box (60 x 100) and the edges are NOT axis-aligned. It must never snap
  // back to the axis-aligned envelope after the gesture ends.
  const auto chrome = tool.editingChrome(app);
  ASSERT_TRUE(chrome.has_value());
  ASSERT_TRUE(chrome->frameCornersDoc.has_value());
  const std::array<Vector2d, 4>& corners = *chrome->frameCornersDoc;
  const Vector2d topEdge = corners[1] - corners[0];
  const Vector2d sideEdge = corners[3] - corners[0];
  EXPECT_NEAR(topEdge.length(), 60.0, 1e-6);
  EXPECT_NEAR(sideEdge.length(), 100.0, 1e-6);
  EXPECT_GT(std::abs(topEdge.x), 1.0) << "rotated top edge must not be axis-aligned";
  EXPECT_GT(std::abs(topEdge.y), 1.0) << "rotated top edge must not be axis-aligned";

  // Handle hit-testing tracks the ORIENTED corners: the rotated bottom-right
  // corner reports a resize handle with its local corner identity...
  const auto intentAt = [&](const Vector2d& documentPoint) {
    return tool.frameHandleIntentAt(documentPoint, /*pixelsPerDocUnit=*/1.0,
                                    /*includeRotate=*/true);
  };
  EXPECT_EQ(intentAt(corners[2]).kind, SelectionTransformHandleKind::Resize);
  EXPECT_EQ(intentAt(corners[2]).corner, SelectionTransformCorner::BottomRight);
  // ...while the axis-aligned envelope's corner (which is NOT a corner of
  // the rotated quad) reports nothing.
  Box2d envelope = Box2d::CreateEmpty(corners[0]);
  for (const Vector2d& corner : corners) {
    envelope.addPoint(corner);
  }
  EXPECT_EQ(intentAt(envelope.bottomRight).kind, SelectionTransformHandleKind::None);

  // A subsequent resize operates in the box's LOCAL rotated space: drag the
  // rotated bottom-right corner to the document position of local point
  // (80, 140) - the local frame grows by (10, 20) and the box attributes
  // reflect the local size, unaffected by the rotation.
  const Vector2d exDoc = topEdge / 60.0;    // Doc direction of one local x unit.
  const Vector2d eyDoc = sideEdge / 100.0;  // Doc direction of one local y unit.
  const Vector2d resizeTargetDoc = corners[0] + exDoc * (80.0 - 10.0) + eyDoc * (140.0 - 20.0);
  tool.onMouseDown(app, corners[2], MouseModifiers{});
  ASSERT_TRUE(tool.isAdjustingFrame());
  ASSERT_FALSE(tool.isRotatingFrame());
  tool.onMouseMove(app, resizeTargetDoc, /*buttonHeld=*/true);
  tool.onMouseUp(app, resizeTargetDoc);
  ASSERT_TRUE(tool.isEditing());

  svg::SVGTextElement element = text();
  EXPECT_NEAR(std::stod(attr(element, "data-donner-text-box-width")), 70.0, 0.01);
  EXPECT_NEAR(std::stod(attr(element, "data-donner-text-box-height")), 120.0, 0.01);
  // The anchored top-left corner stays put in local space.
  EXPECT_NEAR(std::stod(attr(element, "x")), 10.0, 0.01);
  EXPECT_NEAR(std::stod(attr(element, "y")), 52.0, 0.01);

  // And the frame is STILL oriented after the resize - resizing never
  // flattens the rotation back to the axis-aligned envelope.
  const auto afterResize = tool.editingChrome(app);
  ASSERT_TRUE(afterResize.has_value());
  ASSERT_TRUE(afterResize->frameCornersDoc.has_value());
  const Vector2d topEdgeAfter =
      (*afterResize->frameCornersDoc)[1] - (*afterResize->frameCornersDoc)[0];
  EXPECT_NEAR(topEdgeAfter.length(), 70.0, 1e-6);
  EXPECT_GT(std::abs(topEdgeAfter.x), 1.0);
  EXPECT_GT(std::abs(topEdgeAfter.y), 1.0);
}

TEST_F(TextToolTest, FrameHandleIntentReportsResizeRotateAndNoneForHover) {
  // Box (10,20)-(70,120); the intent drives the shell's hover cursor.
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(70.0, 120.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(70.0, 120.0));
  ASSERT_TRUE(tool.isEditing());
  type("Hi");

  const auto intentAt = [&](const Vector2d& documentPoint) {
    return tool.frameHandleIntentAt(documentPoint, /*pixelsPerDocUnit=*/1.0,
                                    /*includeRotate=*/true);
  };

  // On the bottom-right corner handle.
  EXPECT_EQ(intentAt(Vector2d(70.0, 120.0)).kind, SelectionTransformHandleKind::Resize);
  EXPECT_EQ(intentAt(Vector2d(70.0, 120.0)).corner, SelectionTransformCorner::BottomRight);
  // In the rotate ring outside the corner.
  EXPECT_EQ(intentAt(Vector2d(84.0, 134.0)).kind, SelectionTransformHandleKind::Rotate);
  // Inside the frame, away from every handle.
  EXPECT_EQ(intentAt(Vector2d(40.0, 70.0)).kind, SelectionTransformHandleKind::None);
  // Far outside.
  EXPECT_EQ(intentAt(Vector2d(300.0, 300.0)).kind, SelectionTransformHandleKind::None);

  // No rotate intents when the ring is excluded (shift held).
  EXPECT_EQ(tool.frameHandleIntentAt(Vector2d(84.0, 134.0), 1.0, /*includeRotate=*/false).kind,
            SelectionTransformHandleKind::None);
}

TEST_F(TextToolTest, RotatingFrameExposesGestureForCursorLock) {
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(70.0, 120.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(70.0, 120.0));
  ASSERT_TRUE(tool.isEditing());
  type("Hi");

  tool.onMouseDown(app, Vector2d(84.0, 134.0), MouseModifiers{});
  ASSERT_TRUE(tool.isAdjustingFrame());
  EXPECT_TRUE(tool.isRotatingFrame());
  EXPECT_EQ(tool.frameCorner(), SelectionTransformCorner::BottomRight);
  tool.onMouseUp(app, Vector2d(84.0, 134.0));
  EXPECT_FALSE(tool.isRotatingFrame());
}

TEST_F(TextToolTest, ClickInsideFrameOffGlyphsParksCaretAtEnd) {
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(70.0, 120.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(70.0, 120.0));
  ASSERT_TRUE(tool.isEditing());
  type("Hi");
  tool.moveCaret(app, TextTool::CaretMove::LineStart);
  ASSERT_EQ(tool.caretIndex(), 0u);

  // Click in the empty lower half of the box: no glyph there, but the
  // session stays open with the caret parked at the end.
  clickAt(Vector2d(40.0, 100.0));

  EXPECT_TRUE(tool.isEditing());
  EXPECT_EQ(tool.caretIndex(), 2u);
  EXPECT_EQ(textElementCount(), 1);
}

TEST_F(TextToolTest, CancelResetsWithoutTouchingDocument) {
  doubleClickAt(Vector2d(20.0, 30.0));
  type("Hi");

  tool.cancel();

  EXPECT_FALSE(tool.isEditing());
  // Cancel is a state reset only (tool teardown); the element stays.
  EXPECT_TRUE(hasTextElement());
}

TEST_F(TextToolTest, DragPreviewChromeShowsFrameBaselineAndIbeam) {
  // No drag: no preview.
  EXPECT_FALSE(tool.dragPreviewChrome().has_value());

  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  // Before any movement there is no live rectangle yet.
  EXPECT_FALSE(tool.dragPreviewChrome().has_value());

  tool.onMouseMove(app, Vector2d(210.0, 120.0), /*buttonHeld=*/true);
  const auto preview = tool.dragPreviewChrome();
  ASSERT_TRUE(preview.has_value());
  EXPECT_EQ(preview->boxDoc.topLeft, Vector2d(10.0, 20.0));
  EXPECT_EQ(preview->boxDoc.bottomRight, Vector2d(210.0, 120.0));

  // The first baseline sits one default font size below the box top and is
  // inset from the frame edges.
  EXPECT_DOUBLE_EQ(preview->baselineStartDoc.y, 20.0 + TextTool::kDefaultFontSize);
  EXPECT_DOUBLE_EQ(preview->baselineEndDoc.y, preview->baselineStartDoc.y);
  EXPECT_GT(preview->baselineStartDoc.x, preview->boxDoc.topLeft.x);
  EXPECT_LT(preview->baselineEndDoc.x, preview->boxDoc.bottomRight.x);

  // The I-beam bar hangs on the baseline at the future caret position, inside
  // the box.
  EXPECT_DOUBLE_EQ(preview->ibeamTopDoc.x, preview->baselineStartDoc.x);
  EXPECT_DOUBLE_EQ(preview->ibeamBottomDoc.x, preview->ibeamTopDoc.x);
  EXPECT_LT(preview->ibeamTopDoc.y, preview->baselineStartDoc.y);
  EXPECT_GT(preview->ibeamBottomDoc.y, preview->baselineStartDoc.y);
  EXPECT_GE(preview->ibeamTopDoc.y, preview->boxDoc.topLeft.y);
  EXPECT_LE(preview->ibeamBottomDoc.y, preview->boxDoc.bottomRight.y);

  // A shallow drag clamps the baseline and I-beam into the box.
  tool.onMouseMove(app, Vector2d(210.0, 30.0), /*buttonHeld=*/true);
  const auto shallow = tool.dragPreviewChrome();
  ASSERT_TRUE(shallow.has_value());
  EXPECT_LE(shallow->baselineStartDoc.y, shallow->boxDoc.bottomRight.y);
  EXPECT_GE(shallow->ibeamTopDoc.y, shallow->boxDoc.topLeft.y);
  EXPECT_LE(shallow->ibeamBottomDoc.y, shallow->boxDoc.bottomRight.y);

  // Releasing (creating the session) clears the preview.
  tool.onMouseUp(app, Vector2d(210.0, 30.0));
  EXPECT_FALSE(tool.dragPreviewChrome().has_value());
}

TEST(TextToolCaretBlinkTest, VisibleDuringFirstHalfPeriodHiddenDuringSecond) {
  constexpr double kHalf = TextTool::kCaretBlinkHalfPeriodSeconds;

  // Phase start (and negative clock skew) is visible.
  EXPECT_TRUE(TextTool::CaretBlinkVisibleAtPhase(0.0));
  EXPECT_TRUE(TextTool::CaretBlinkVisibleAtPhase(-1.0));

  EXPECT_TRUE(TextTool::CaretBlinkVisibleAtPhase(kHalf * 0.5));
  EXPECT_FALSE(TextTool::CaretBlinkVisibleAtPhase(kHalf * 1.5));
  // The cycle repeats: visible again in the third half-period.
  EXPECT_TRUE(TextTool::CaretBlinkVisibleAtPhase(kHalf * 2.5));
  EXPECT_FALSE(TextTool::CaretBlinkVisibleAtPhase(kHalf * 3.5));
}

TEST(TextToolCaretBlinkTest, SecondsUntilFlipCountsDownWithinHalfPeriod) {
  constexpr double kHalf = TextTool::kCaretBlinkHalfPeriodSeconds;

  EXPECT_DOUBLE_EQ(TextTool::SecondsUntilCaretBlinkFlip(0.0), kHalf);
  EXPECT_DOUBLE_EQ(TextTool::SecondsUntilCaretBlinkFlip(kHalf * 0.25), kHalf * 0.75);
  // Just after a flip, nearly a full half-period remains.
  EXPECT_NEAR(TextTool::SecondsUntilCaretBlinkFlip(kHalf * 1.001), kHalf * 0.999, 1e-9);
  // The wake interval is always positive and never longer than a half-period,
  // and advancing by it always flips visibility.
  for (double t = 0.0; t < kHalf * 6.0; t += kHalf / 7.0) {
    const double untilFlip = TextTool::SecondsUntilCaretBlinkFlip(t);
    EXPECT_GT(untilFlip, 0.0) << "t=" << t;
    EXPECT_LE(untilFlip, kHalf) << "t=" << t;
    EXPECT_NE(TextTool::CaretBlinkVisibleAtPhase(t),
              TextTool::CaretBlinkVisibleAtPhase(t + untilFlip + 1e-9))
        << "t=" << t;
  }
}

TEST_F(TextToolTest, CaretBlinkVisibleImmediatelyAfterTypingAndSchedulesWake) {
  // No session: no blink wake, caret reported visible (nothing to hide).
  EXPECT_FALSE(tool.nextCaretBlinkWakeSeconds().has_value());
  EXPECT_TRUE(tool.caretBlinkVisible());

  doubleClickAt(Vector2d(20.0, 30.0));
  type("Hi");

  // Right after input the caret is in its visible phase, and a wake is
  // scheduled no further out than the half-period.
  EXPECT_TRUE(tool.caretBlinkVisible());
  const std::optional<float> wake = tool.nextCaretBlinkWakeSeconds();
  ASSERT_TRUE(wake.has_value());
  EXPECT_GT(*wake, 0.0f);
  EXPECT_LE(*wake, static_cast<float>(TextTool::kCaretBlinkHalfPeriodSeconds));

  tool.commit(app);
  EXPECT_FALSE(tool.nextCaretBlinkWakeSeconds().has_value());
}

TEST_F(TextToolTest, MultiByteCodepointsEncodeToUtf8) {
  doubleClickAt(Vector2d(20.0, 30.0));

  // One code point in each UTF-8 length class: ASCII (1 byte), Latin-1
  // supplement (2 bytes), a BMP symbol (3 bytes), and an astral emoji
  // (4 bytes, surrogate-free char32_t).
  constexpr std::array<char32_t, 4> kCodepoints{U'A', U'\u00E9', U'\u2713', U'\U0001F600'};
  tool.insertCodepoints(app, kCodepoints);

  EXPECT_EQ(tool.sessionContent(), U"A\u00E9\u2713\U0001F600");
  EXPECT_EQ(tool.caretIndex(), 4u);

  // The DOM text content is the UTF-8 encoding of those code points: the
  // encoder must emit the 2-, 3-, and 4-byte sequences.
  const std::string kExpectedUtf8 =
      std::string("A") + "\xC3\xA9" + "\xE2\x9C\x93" + "\xF0\x9F\x98\x80";
  EXPECT_EQ(text().textContent(), kExpectedUtf8);
}

// Existing document whose <text> content spans 1-, 2-, and 3-byte UTF-8
// sequences, so opening an edit session must decode each length class.
class TextToolMultiByteTextTest : public TextToolTest {
protected:
  void SetUp() override {
    const std::string svg =
        std::string(R"(<svg xmlns="http://www.w3.org/2000/svg" width="400" height="400">)"
                    R"(<text id="t" x="50" y="80" font-size="20" font-family="sans-serif">)") +
        "A" + "\xC3\xA9" + "\xE2\x9C\x93" + "B" + "</text></svg>";
    ASSERT_TRUE(app.loadFromString(svg));
  }

  /// A document point inside the glyph cell of character @p charIndex.
  Vector2d pointInChar(std::size_t charIndex) {
    svg::SVGTextElement element = text();
    const Box2d extent =
        element.withWriteAccess([&element, charIndex](svg::DocumentWriteAccess&, EntityHandle) {
          return ValueOrTestFailure(element.getExtentOfChar(charIndex));
        });
    EXPECT_FALSE(extent.isEmpty());
    return Vector2d(extent.topLeft.x + extent.size().x * 0.25,
                    extent.topLeft.y + extent.size().y * 0.5);
  }
};

TEST_F(TextToolMultiByteTextTest, EditingExistingMultiByteTextDecodesUtf8) {
  clickAt(pointInChar(1));

  ASSERT_TRUE(tool.isEditing());
  // The UTF-8 DOM content decoded back into four logical code points.
  EXPECT_EQ(tool.sessionContent(), U"A\u00E9\u2713B");
  // The caret landed on the clicked (second) character.
  EXPECT_EQ(tool.caretIndex(), 1u);

  // Editing preserves the surrounding multi-byte glyphs.
  type("Z");
  EXPECT_EQ(tool.sessionContent(), U"AZ\u00E9\u2713B");
}

TEST_F(TextToolTest, VerticalCaretMovesClampAtFirstAndLastLine) {
  doubleClickAt(Vector2d(20.0, 30.0));
  type("Hello");

  // Single line: moving up from the first line and down from the last line are
  // no-ops (targetLine == line), leaving the caret column unchanged.
  tool.moveCaret(app, TextTool::CaretMove::LineStart);
  ASSERT_EQ(tool.caretIndex(), 0u);
  tool.moveCaret(app, TextTool::CaretMove::Right);
  ASSERT_EQ(tool.caretIndex(), 1u);
  tool.moveCaret(app, TextTool::CaretMove::Up);
  EXPECT_EQ(tool.caretIndex(), 1u) << "Up on the first line must not move the caret.";
  tool.moveCaret(app, TextTool::CaretMove::Down);
  EXPECT_EQ(tool.caretIndex(), 1u) << "Down on the last line must not move the caret.";
}

}  // namespace
}  // namespace donner::editor
