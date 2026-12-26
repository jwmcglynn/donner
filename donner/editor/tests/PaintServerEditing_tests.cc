#include "donner/editor/PaintServerEditing.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <future>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "donner/base/FileOffset.h"
#include "donner/base/MathUtils.h"
#include "donner/base/tests/StallGuard.h"
#include "donner/base/xml/XMLDocument.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/EditorCommand.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGGradientElement.h"
#include "donner/svg/SVGStopElement.h"
#include "donner/svg/SVGStyleQuery.h"
#include "donner/svg/renderer/Renderer.h"

namespace donner::editor {
namespace {

using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::Ne;
using ::testing::Not;
using ::testing::Optional;

constexpr css::RGBA kGreen(0x00, 0x80, 0x00, 0xFF);

/// Replace the only occurrence of \p from in \p text.
std::string ReplaceOnce(std::string text, std::string_view from, std::string_view to) {
  const std::size_t at = text.find(from);
  EXPECT_NE(at, std::string::npos) << "missing '" << from << "' in\n" << text;
  if (at != std::string::npos) {
    text.replace(at, from.size(), to);
  }
  return text;
}

std::size_t CountOccurrences(std::string_view text, std::string_view needle) {
  std::size_t count = 0;
  for (std::size_t at = text.find(needle); at != std::string_view::npos;
       at = text.find(needle, at + needle.size())) {
    ++count;
  }
  return count;
}

class PaintServerEditingTest : public ::testing::Test {
protected:
  void load(std::string_view source) { ASSERT_TRUE(app_.loadFromString(source)); }

  std::string source() const { return std::string(app_.document().document().source()); }

  std::optional<svg::SVGElement> find(std::string_view id) {
    return app_.document().document().querySelector("#" + std::string(id));
  }

  svg::SVGElement element(std::string_view id) {
    const std::optional<svg::SVGElement> found = find(id);
    EXPECT_THAT(found, Ne(std::nullopt)) << "missing #" << id << " in\n" << source();
    return *found;
  }

  std::optional<std::string> attribute(std::string_view id, std::string_view name) {
    const std::optional<RcString> value = element(id).getAttribute(name);
    return value.has_value() ? std::optional<std::string>(std::string(std::string_view(*value)))
                             : std::nullopt;
  }

  void select(std::initializer_list<std::string_view> ids) {
    std::vector<svg::SVGElement> selection;
    for (const std::string_view id : ids) {
      selection.push_back(element(id));
    }
    app_.setSelection(std::move(selection));
  }

  /// Run \p edit, flush, and check it recorded exactly one undo entry that undoes to the prior
  /// source and redoes to the edited source.
  template <typename Edit>
  std::string applyWithUndoRoundTrip(Edit&& edit) {
    const std::string before = source();
    const std::size_t undoEntries = app_.undoTimeline().entryCount();
    EXPECT_EQ(edit(), PaintEditResult::Applied);
    EXPECT_TRUE(app_.flushFrame());
    const std::string after = source();
    EXPECT_EQ(app_.undoTimeline().entryCount(), undoEntries + 1u);
    app_.undo();
    app_.flushFrame();
    EXPECT_EQ(source(), before);
    app_.redo();
    app_.flushFrame();
    EXPECT_EQ(source(), after);
    return after;
  }

  /// The edited document renders the same live and after reopening its saved source.
  void expectReopenRendersSame(std::string_view label) {
    svg::Renderer liveRenderer;
    liveRenderer.draw(app_.document().document());
    EditorApp reopened;
    ASSERT_TRUE(reopened.loadFromString(source()));
    svg::Renderer reopenedRenderer;
    reopenedRenderer.draw(reopened.document().document());
    tests::CompareBitmapToBitmap(liveRenderer.takeSnapshot(), reopenedRenderer.takeSnapshot(),
                                 label, tests::PixelmatchIdentityParams());
  }

  svg::RendererBitmap render() { return RenderDocument(app_.document().document()); }

  static svg::RendererBitmap RenderDocument(svg::SVGDocument& document) {
    svg::Renderer renderer;
    renderer.draw(document);
    return renderer.takeSnapshot();
  }

  /// Render a separate document parsed from \p source.
  static svg::RendererBitmap RenderSource(std::string_view source) {
    EditorApp reference;
    EXPECT_TRUE(reference.loadFromString(source));
    return RenderDocument(reference.document().document());
  }

  /// The \p size region at \p origin renders the same now as in \p expected.
  void expectRegionUnchanged(const svg::RendererBitmap& expected, Vector2i origin, Vector2i size,
                             std::string_view label) {
    tests::CompareBitmapToBitmap(tests::CropBitmap(render(), origin, size),
                                 tests::CropBitmap(expected, origin, size), label,
                                 tests::PixelmatchIdentityParams());
  }

  EditorApp app_;
};

constexpr std::string_view kTwoStops =
    R"svg(<stop offset="0" stop-color="red"/><stop offset="1" stop-color="blue"/>)svg";

std::string Document(std::string_view body) {
  return R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="60">)svg" +
         std::string(body) + "</svg>";
}

// ---------------------------------------------------------------------------
// The sharing rule: an edit never changes an object outside the edit target.
// ---------------------------------------------------------------------------

TEST_F(PaintServerEditingTest, SharingRuleSoleUserEditsInPlace) {
  load(Document(
      R"svg(<defs><linearGradient id="g">)svg" + std::string(kTwoStops) +
      R"svg(</linearGradient></defs><rect id="a" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});
  const std::string before = source();

  const std::string after = applyWithUndoRoundTrip(
      [&] { return SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen); });

  EXPECT_EQ(after,
            ReplaceOnce(before, R"svg(stop-color="red")svg", R"svg(stop-color="#008000")svg"));
  expectReopenRendersSame("sole_user_in_place");
}

TEST_F(PaintServerEditingTest, SharingRuleOneOfTwoUsersForks) {
  load(Document(R"svg(<defs><linearGradient id="g">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"
                R"svg(<rect id="b" x="50" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});
  const svg::RendererBitmap before = render();

  const std::string after = applyWithUndoRoundTrip(
      [&] { return SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen); });

  EXPECT_THAT(after,
              HasSubstr(R"svg(<linearGradient id="g"><stop offset="0" stop-color="red"/>)svg"));
  EXPECT_EQ(attribute("b", "fill"), "url(#g)");
  EXPECT_EQ(attribute("a", "fill"), std::nullopt);
  EXPECT_EQ(attribute("a", "style"), "fill: url(#a-fill)");
  EXPECT_EQ(attribute("a-fill", "href"), std::nullopt);
  EXPECT_THAT(after, HasSubstr(R"svg(<stop offset="0" stop-color="#008000"/>)svg"));
  // The unselected rectangle renders exactly as before.
  tests::CompareBitmapToBitmap(tests::CropBitmap(render(), Vector2i(50, 0), Vector2i(40, 40)),
                               tests::CropBitmap(before, Vector2i(50, 0), Vector2i(40, 40)),
                               "one_of_two_other_user", tests::PixelmatchIdentityParams());
  expectReopenRendersSame("one_of_two_users_fork");
}

TEST_F(PaintServerEditingTest, SharingRuleAllUsersSelectedEditsInPlace) {
  load(Document(R"svg(<defs><linearGradient id="g">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"
                R"svg(<rect id="b" x="50" width="40" height="40" style="fill: url(#g)"/>)svg"));
  select({"a", "b"});
  const std::string before = source();

  const std::string after = applyWithUndoRoundTrip(
      [&] { return SetGradientStopColor(app_, PaintProperty::Fill, 1, kGreen); });

  EXPECT_EQ(after,
            ReplaceOnce(before, R"svg(stop-color="blue")svg", R"svg(stop-color="#008000")svg"));
}

TEST_F(PaintServerEditingTest, SharingRuleUserThroughHrefChainForksFlat) {
  load(Document(R"svg(<defs><linearGradient id="base" x1="0" x2="1" spreadMethod="reflect">)svg" +
                std::string(kTwoStops) +
                R"svg(</linearGradient><linearGradient id="g" href="#base" y2="1"/></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});

  const std::string after = applyWithUndoRoundTrip(
      [&] { return SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen); });

  // The copy carries the inherited geometry, spread and stops, and no template reference.
  EXPECT_EQ(attribute("a-fill", "href"), std::nullopt);
  EXPECT_EQ(attribute("a-fill", "y2"), "1");
  EXPECT_EQ(attribute("a-fill", "x1"), "0");
  EXPECT_EQ(attribute("a-fill", "x2"), "1");
  EXPECT_EQ(attribute("a-fill", "spreadMethod"), "reflect");
  EXPECT_EQ(CountOccurrences(after, "<stop"), 2u);
  EXPECT_EQ(attribute("a", "style"), "fill: url(#a-fill)");
  // Both old gradients lost their last user and are removed with the same undo entry.
  EXPECT_THAT(find("g"), Eq(std::nullopt));
  EXPECT_THAT(find("base"), Eq(std::nullopt)) << after;
  expectReopenRendersSame("href_chain_fork");
}

TEST_F(PaintServerEditingTest, SharingRuleStyleRuleUserIsLeftAloneAndTargetGetsInlineStyle) {
  load(Document(R"svg(<style>.painted { fill: url(#g) }</style><defs><linearGradient id="g">)svg" +
                std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" class="painted" width="40" height="40"/>)svg"
                R"svg(<rect id="b" class="painted" x="50" width="40" height="40"/>)svg"));
  select({"a"});

  const std::string after = applyWithUndoRoundTrip(
      [&] { return SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen); });

  EXPECT_THAT(after, HasSubstr("<style>.painted { fill: url(#g) }</style>"));
  EXPECT_THAT(after,
              HasSubstr(R"svg(<linearGradient id="g"><stop offset="0" stop-color="red"/>)svg"));
  EXPECT_EQ(attribute("a", "style"), "fill: url(#a-fill)");
  EXPECT_EQ(attribute("b", "style"), std::nullopt);
  expectReopenRendersSame("style_rule_user");
}

TEST_F(PaintServerEditingTest, SharingRuleImportantRuleIsReadOnly) {
  load(Document(
      R"svg(<style>#a { fill: url(#g) !important }</style><defs><linearGradient id="g">)svg" +
      std::string(kTwoStops) +
      R"svg(</linearGradient></defs><rect id="a" width="40" height="40"/>)svg"));
  select({"a"});
  const std::string before = source();

  EXPECT_THAT(ClassifySelectionPaint(app_, PaintProperty::Fill).readOnlyReason,
              Optional(PaintReadOnlyReason::ImportantStyleRule));
  EXPECT_EQ(SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen), PaintEditResult::ReadOnly);
  EXPECT_EQ(SetPaintType(app_, PaintProperty::Fill, PaintKind::Solid), PaintEditResult::ReadOnly);
  app_.flushFrame();
  EXPECT_EQ(source(), before);
  EXPECT_EQ(app_.undoTimeline().entryCount(), 0u);
}

TEST_F(PaintServerEditingTest, SharingRuleUserInHiddenLayerCounts) {
  load(Document(
      R"svg(<defs><linearGradient id="g">)svg" + std::string(kTwoStops) +
      R"svg(</linearGradient></defs><rect id="a" width="40" height="40" fill="url(#g)"/>)svg"
      R"svg(<g style="display: none"><rect id="hidden" width="9" height="9" )svg"
      R"svg(fill="url(#g)"/></g>)svg"));
  select({"a"});

  applyWithUndoRoundTrip(
      [&] { return SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen); });

  EXPECT_EQ(attribute("hidden", "fill"), "url(#g)");
  EXPECT_EQ(attribute("a", "style"), "fill: url(#a-fill)");
  EXPECT_THAT(source(),
              HasSubstr(R"svg(<linearGradient id="g"><stop offset="0" stop-color="red"/>)svg"));
}

TEST_F(PaintServerEditingTest, SharingRuleAnimationValueUserCounts) {
  load(Document(R"svg(<defs><linearGradient id="g">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"
                R"svg(<rect id="b" x="50" width="40" height="40" fill="red">)svg"
                R"svg(<set attributeName="fill" to="url(#g)" begin="1s"/></rect>)svg"));
  select({"a"});

  applyWithUndoRoundTrip(
      [&] { return SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen); });

  EXPECT_EQ(attribute("a", "style"), "fill: url(#a-fill)");
  EXPECT_THAT(source(),
              HasSubstr(R"svg(<linearGradient id="g"><stop offset="0" stop-color="red"/>)svg"));
}

TEST_F(PaintServerEditingTest, SharingRuleFillAndStrokeOfOneElementForkWhenOnlyOneIsTarget) {
  load(Document(R"svg(<defs><linearGradient id="g">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)" stroke="url(#g)"/>)svg"));
  select({"a"});

  applyWithUndoRoundTrip(
      [&] { return SetGradientStopColor(app_, PaintProperty::Stroke, 0, kGreen); });

  EXPECT_EQ(attribute("a", "fill"), "url(#g)");
  EXPECT_EQ(attribute("a", "stroke"), std::nullopt);
  EXPECT_EQ(attribute("a", "style"), "stroke: url(#a-stroke)");
  EXPECT_THAT(source(),
              HasSubstr(R"svg(<linearGradient id="g"><stop offset="0" stop-color="red"/>)svg"));
  expectReopenRendersSame("fill_and_stroke_share");
}

TEST_F(PaintServerEditingTest, SharingRulePaintInsideUseDefinitionIsReadOnlyFromInstance) {
  load(Document(R"svg(<defs><linearGradient id="g">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient><rect id="shape" width="20" height="20" fill="url(#g)"/>)svg"
                R"svg(</defs><use id="instance" href="#shape"/>)svg"
                R"svg(<use id="other" href="#shape" x="40"/>)svg"));
  select({"instance"});
  const std::string before = source();

  EXPECT_THAT(ClassifySelectionPaint(app_, PaintProperty::Fill).readOnlyReason,
              Optional(PaintReadOnlyReason::UseDefinition));
  EXPECT_EQ(SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen), PaintEditResult::ReadOnly);
  EXPECT_EQ(SetPaintType(app_, PaintProperty::Fill, PaintKind::RadialGradient),
            PaintEditResult::ReadOnly);
  app_.flushFrame();
  EXPECT_EQ(source(), before);
  // Stroke is not declared by the definition, so the instance's own stroke stays editable.
  EXPECT_EQ(ClassifySelectionPaint(app_, PaintProperty::Stroke).kind, PaintKind::None);
}

TEST_F(PaintServerEditingTest, SharingRuleGeometryRemapOnSharedGradientForksFirst) {
  load(Document(
      R"svg(<defs><linearGradient id="g" gradientUnits="userSpaceOnUse" x1="0" x2="40">)svg" +
      std::string(kTwoStops) +
      R"svg(</linearGradient></defs>)svg"
      R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"
      R"svg(<rect id="b" x="50" width="40" height="40" fill="url(#g)"/>)svg"));
  const svg::SVGElement a = element("a");

  const std::string after = applyWithUndoRoundTrip([&] {
    return RemapGradientForElement(app_, a, PaintProperty::Fill, Transform2d::Scale(2.0, 1.0));
  });

  EXPECT_EQ(attribute("g", "gradientTransform"), std::nullopt);
  EXPECT_EQ(attribute("b", "fill"), "url(#g)");
  EXPECT_EQ(attribute("a", "style"), "fill: url(#a-fill)");
  EXPECT_EQ(attribute("a-fill", "gradientTransform"), "scale(2, 1)") << after;
}

TEST_F(PaintServerEditingTest, SharingRuleLastUserDroppedRemovesGradientAndUndoRestoresIt) {
  load(Document(
      R"svg(<defs><linearGradient id="g">)svg" + std::string(kTwoStops) +
      R"svg(</linearGradient><linearGradient id="unused">)svg" + std::string(kTwoStops) +
      R"svg(</linearGradient></defs><rect id="a" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});
  const std::string before = source();

  const std::string after = applyWithUndoRoundTrip(
      [&] { return SetPaintType(app_, PaintProperty::Fill, PaintKind::Solid); });

  EXPECT_THAT(find("g"), Eq(std::nullopt)) << after;
  // A gradient that had no users before the edit is never removed.
  EXPECT_THAT(find("unused"), Ne(std::nullopt));
  EXPECT_EQ(attribute("a", "fill"), std::nullopt);
  EXPECT_EQ(attribute("a", "style"), "fill: #ff0000");
  app_.undo();
  app_.flushFrame();
  EXPECT_EQ(source(), before);
  EXPECT_THAT(find("g"), Ne(std::nullopt));
}

TEST_F(PaintServerEditingTest, SharingRuleReferenceCycleIsReadOnly) {
  load(Document(R"svg(<defs><linearGradient id="g" href="#h">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient><linearGradient id="h" href="#g"/></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});
  const std::string before = source();

  EXPECT_THAT(ClassifySelectionPaint(app_, PaintProperty::Fill).readOnlyReason,
              Optional(PaintReadOnlyReason::UsersUnknown));
  EXPECT_EQ(SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen), PaintEditResult::ReadOnly);
  app_.flushFrame();
  EXPECT_EQ(source(), before);
}

TEST_F(PaintServerEditingTest, MakeLocalCopyForksACycleIntoAnEditableGradient) {
  load(Document(R"svg(<defs><linearGradient id="g" href="#h">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient><linearGradient id="h" href="#g"/></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});
  const svg::RendererBitmap before = render();

  const std::string after =
      applyWithUndoRoundTrip([&] { return MakeLocalGradientCopy(app_, PaintProperty::Fill); });

  // The copy is flat and self-contained; the cycle stays, since users are unknown.
  EXPECT_EQ(attribute("a", "style"), "fill: url(#a-fill)");
  EXPECT_EQ(attribute("a-fill", "href"), std::nullopt);
  EXPECT_EQ(CountOccurrences(after, "<stop"), 4u);
  EXPECT_THAT(find("g"), Ne(std::nullopt));
  EXPECT_THAT(find("h"), Ne(std::nullopt));
  expectRegionUnchanged(before, Vector2i(0, 0), Vector2i(40, 40), "local_copy_of_cycle");
  EXPECT_EQ(ClassifySelectionPaint(app_, PaintProperty::Fill).kind, PaintKind::LinearGradient);
  EXPECT_EQ(SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen), PaintEditResult::Applied);
}

TEST_F(PaintServerEditingTest, MakeLocalCopyFlattensTheLocalPartOfAnExternalChain) {
  load(Document(R"svg(<defs><linearGradient id="g" href="other.svg#base">)svg" +
                std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});
  EXPECT_THAT(ClassifySelectionPaint(app_, PaintProperty::Fill).readOnlyReason,
              Optional(PaintReadOnlyReason::ExternalReference));

  applyWithUndoRoundTrip([&] { return MakeLocalGradientCopy(app_, PaintProperty::Fill); });

  EXPECT_EQ(attribute("a", "style"), "fill: url(#a-fill)");
  EXPECT_EQ(attribute("a-fill", "href"), std::nullopt);
  // The original lost its only user and is removed in the same undo entry.
  EXPECT_THAT(find("g"), Eq(std::nullopt));
  EXPECT_EQ(ClassifySelectionPaint(app_, PaintProperty::Fill).kind, PaintKind::LinearGradient);
}

TEST_F(PaintServerEditingTest, MakeLocalCopyRefusesOtherReadOnlyReasonsAndEditablePaint) {
  load(Document(R"svg(<style>#important { fill: red !important }</style>)svg"
                R"svg(<defs><linearGradient id="g">)svg" +
                std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="important" width="40" height="40" fill="url(#g)"/>)svg"
                R"svg(<rect id="plain" x="50" width="40" height="40" fill="url(#g)"/>)svg"
                R"svg(<rect id="external" y="45" width="10" height="10" )svg"
                R"svg(fill="url(other.svg#g)"/>)svg"));
  const std::string before = source();
  select({"important"});
  EXPECT_EQ(MakeLocalGradientCopy(app_, PaintProperty::Fill), PaintEditResult::ReadOnly);
  select({"plain"});
  EXPECT_EQ(MakeLocalGradientCopy(app_, PaintProperty::Fill), PaintEditResult::InvalidRequest);
  // A paint that names another document directly has no local gradient to copy.
  select({"external"});
  EXPECT_EQ(MakeLocalGradientCopy(app_, PaintProperty::Fill), PaintEditResult::ReadOnly);
  (void)app_.flushFrame();
  EXPECT_EQ(source(), before);
}

// The live editor keeps its document in ConcurrentDom once rendering starts, where element reads
// need a document access scope. Every entry point takes its own.
TEST_F(PaintServerEditingTest, OperationsReadTheDocumentUnderConcurrentDom) {
  load(Document(R"svg(<rect id="a" width="40" height="40" fill="green"/>)svg"));
  select({"a"});
  app_.document().document().setThreadingMode(svg::ThreadingMode::ConcurrentDom);

  EXPECT_EQ(ClassifySelectionPaint(app_, PaintProperty::Fill).kind, PaintKind::Solid);
  EXPECT_EQ(DescribeSelectionPaint(app_, PaintProperty::Fill).paint.kind, PaintKind::Solid);
  EXPECT_EQ(SetPaintType(app_, PaintProperty::Fill, PaintKind::LinearGradient),
            PaintEditResult::Applied);
  EXPECT_TRUE(app_.flushFrame());
  const SelectionPaintDescription linear = DescribeSelectionPaint(app_, PaintProperty::Fill);
  EXPECT_EQ(linear.paint.kind, PaintKind::LinearGradient);
  ASSERT_THAT(linear.gradient, Ne(std::nullopt));
  EXPECT_EQ(linear.gradient->stops.size(), 2u);
  EXPECT_EQ(AddGradientStop(app_, PaintProperty::Fill, 0.5), PaintEditResult::Applied);
  EXPECT_TRUE(app_.flushFrame());
  EXPECT_THAT(source(), HasSubstr(R"svg(offset="0.5")svg"));
}

/// Run \p operation on its own thread while another thread holds read access to \p document, as
/// the render worker does. The reader holds its access until this function releases it, which it
/// does only after the operation is seen waiting for write access: a read probe that never waits
/// is refused while a writer waits. Returns whether the operation had not returned before the
/// release, so it met the reader and waited for it.
bool RunWhileAnotherThreadReads(svg::SVGDocument& document,
                                const std::function<void()>& operation) {
  std::promise<void> readerHoldsAccess;
  std::promise<void> releaseReader;
  std::thread reader([&] {
    const svg::DocumentReadAccess access = document.readAccess();
    readerHoldsAccess.set_value();
    releaseReader.get_future().wait();
  });
  readerHoldsAccess.get_future().wait();

  std::atomic<bool> operationReturned = false;
  std::thread writer([&] {
    operation();
    operationReturned = true;
  });
  const std::optional<bool> writerWaits =
      donner::tests::PollForResult([&]() -> std::optional<bool> {
        if (operationReturned) {
          return false;
        }
        return document.tryReadAccess().has_value() ? std::nullopt : std::optional<bool>(true);
      });
  const bool waitedForReader = writerWaits.value_or(false) && !operationReturned;
  releaseReader.set_value();
  reader.join();
  writer.join();
  return waitedForReader;
}

// A paint edit that meets another reader waits for it instead of upgrading its own read access,
// which a second reader makes impossible.
TEST_F(PaintServerEditingTest, OperationsWaitForAReaderOnAnotherThread) {
  load(Document(R"svg(<defs><linearGradient id="g"><stop offset="0" stop-color="red"/>)svg"
                R"svg(<stop offset="1" stop-color="blue"/></linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"
                R"svg(<rect id="b" x="50" width="40" height="40" fill="green"/>)svg"));
  select({"a"});
  svg::SVGDocument& document = app_.document().document();
  document.setThreadingMode(svg::ThreadingMode::ConcurrentDom);

  SelectionPaintDescription description;
  EXPECT_TRUE(RunWhileAnotherThreadReads(
      document, [&] { description = DescribeSelectionPaint(app_, PaintProperty::Fill); }));
  ASSERT_THAT(description.gradient, Ne(std::nullopt));
  EXPECT_EQ(description.gradient->stops.size(), 2u);

  TargetPaint paint;
  EXPECT_TRUE(RunWhileAnotherThreadReads(
      document, [&] { paint = ClassifySelectionPaint(app_, PaintProperty::Fill); }));
  EXPECT_EQ(paint.kind, PaintKind::LinearGradient);

  PaintEditResult added = PaintEditResult::InvalidRequest;
  EXPECT_TRUE(RunWhileAnotherThreadReads(
      document, [&] { added = AddGradientStop(app_, PaintProperty::Fill, 0.5); }));
  EXPECT_EQ(added, PaintEditResult::Applied);
  EXPECT_TRUE(app_.flushFrame());

  select({"b"});
  PaintEditResult created = PaintEditResult::InvalidRequest;
  EXPECT_TRUE(RunWhileAnotherThreadReads(document, [&] {
    created = SetPaintType(app_, PaintProperty::Fill, PaintKind::LinearGradient);
  }));
  EXPECT_EQ(created, PaintEditResult::Applied);
  EXPECT_TRUE(app_.flushFrame());
  EXPECT_THAT(source(), HasSubstr(R"svg(id="b-fill")svg"));
}

TEST_F(PaintServerEditingTest, DescribeSelectionPaintResolvesTemplatesAndUnits) {
  load(Document(
      R"svg(<defs><linearGradient id="base" x2="50%" spreadMethod="reflect">)svg"
      R"svg(<stop offset="0.25" stop-color="red" stop-opacity="0.5"/>)svg"
      R"svg(<stop offset="0.1" stop-color="rgba(0, 0, 255, 0.5)"/></linearGradient>)svg"
      R"svg(<linearGradient id="g" href="#base" y2="1"/>)svg"
      R"svg(<radialGradient id="r" gradientUnits="userSpaceOnUse" cx="10" cy="20" r="5" fx="12"/>)svg"
      R"svg(<radialGradient id="viewport" gradientUnits="userSpaceOnUse"/></defs>)svg"
      R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"
      R"svg(<rect id="b" x="50" width="40" height="40" fill="url(#r)"/>)svg"
      R"svg(<rect id="c" y="45" width="10" height="10" fill="url(#viewport)"/>)svg"));

  select({"a", "b"});
  const SelectionPaintDescription mixed = DescribeSelectionPaint(app_, PaintProperty::Fill);
  EXPECT_EQ(mixed.paint.kind, PaintKind::Mixed);
  ASSERT_THAT(mixed.gradient, Ne(std::nullopt));
  const GradientDescription& linear = *mixed.gradient;
  EXPECT_EQ(linear.gradient, element("g"));
  EXPECT_FALSE(linear.radial);
  EXPECT_EQ(linear.units, svg::GradientUnits::ObjectBoundingBox);
  EXPECT_EQ(linear.spreadMethod, svg::GradientSpreadMethod::Reflect);
  EXPECT_THAT(linear.linearEndpoints,
              Optional(Eq(std::make_pair(Vector2d(0.0, 0.0), Vector2d(0.5, 1.0)))));
  ASSERT_EQ(linear.stops.size(), 2u);
  EXPECT_EQ(linear.stops[0].offset, 0.25);
  EXPECT_EQ(linear.stops[0].color, css::RGBA(0xFF, 0x00, 0x00, 0xFF));
  EXPECT_EQ(linear.stops[0].opacity, 0.5);
  // Offsets never decrease, and a translucent color keeps its alpha.
  EXPECT_EQ(linear.stops[1].offset, 0.25);
  EXPECT_EQ(linear.stops[1].color.a, 0x80);

  select({"b"});
  const SelectionPaintDescription radial = DescribeSelectionPaint(app_, PaintProperty::Fill);
  ASSERT_THAT(radial.gradient, Ne(std::nullopt));
  EXPECT_TRUE(radial.gradient->radial);
  ASSERT_THAT(radial.gradient->radialGeometry, Ne(std::nullopt));
  EXPECT_EQ(radial.gradient->radialGeometry->center, Vector2d(10.0, 20.0));
  EXPECT_EQ(radial.gradient->radialGeometry->radius, 5.0);
  EXPECT_THAT(radial.gradient->radialGeometry->focal, Optional(Vector2d(12.0, 20.0)));

  // User-space percentages depend on the viewport, so they have no number in gradient units.
  select({"c"});
  const SelectionPaintDescription viewport = DescribeSelectionPaint(app_, PaintProperty::Fill);
  ASSERT_THAT(viewport.gradient, Ne(std::nullopt));
  EXPECT_EQ(viewport.gradient->radialGeometry, std::nullopt);
}

/// A gradient `g` used by `a`, by `c` (which shows a solid color through its inline style), and by
/// enough other elements that indexing its users exceeds the traversal budget.
std::string OverBudgetFanOutDocument() {
  std::string body = R"svg(<defs><linearGradient id="g">)svg" + std::string(kTwoStops) +
                     R"svg(</linearGradient></defs><rect id="a" width="40" height="40" )svg"
                     R"svg(fill="url(#g)"/><rect id="c" width="9" height="9" fill="url(#g)" )svg"
                     R"svg(style="fill: red"/>)svg";
  // Each user costs one visit and one reference, so this fan-out exceeds the traversal budget.
  for (int i = 0; i < 34000; ++i) {
    body += R"svg(<rect fill="url(#g)"/>)svg";
  }
  return Document(body);
}

TEST_F(PaintServerEditingTest, SharingRuleOverBudgetFanOutClassifiesUsersAsUnknown) {
  load(OverBudgetFanOutDocument());

  select({"a"});
  EXPECT_THAT(ClassifySelectionPaint(app_, PaintProperty::Fill).readOnlyReason,
              Optional(PaintReadOnlyReason::UsersUnknown));
  // `c` shows a solid color, so it stays editable.
  select({"c"});
  EXPECT_EQ(ClassifySelectionPaint(app_, PaintProperty::Fill).kind, PaintKind::Solid);
}

TEST_F(PaintServerEditingTest, SharingRuleOverBudgetFanOutRefusesSharedEditsAndKeepsTheGradient) {
  load(OverBudgetFanOutDocument());

  select({"a"});
  EXPECT_EQ(SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen), PaintEditResult::ReadOnly);
  EXPECT_FALSE(app_.flushFrame());

  // Dropping `c`'s presentation attribute removes one reference to `g`, but with users unknown
  // the gradient is never deleted.
  select({"c"});
  EXPECT_EQ(SetPaintType(app_, PaintProperty::Fill, PaintKind::None), PaintEditResult::Applied);
  EXPECT_TRUE(app_.flushFrame());
  EXPECT_EQ(attribute("c", "style"), "fill: none");
  EXPECT_THAT(find("g"), Ne(std::nullopt));
  // A new gradient needs an id that an unindexed reference may name.
  EXPECT_EQ(SetPaintType(app_, PaintProperty::Fill, PaintKind::LinearGradient),
            PaintEditResult::ReadOnly);
}

TEST_F(PaintServerEditingTest, SharingRuleStylesheetRuleThatMatchesNothingPinsTheGradient) {
  load(Document(
      R"svg(<style>.later { stroke: url(#g) }</style><defs><linearGradient id="g">)svg" +
      std::string(kTwoStops) +
      R"svg(</linearGradient></defs><rect id="a" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});

  applyWithUndoRoundTrip(
      [&] { return SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen); });
  EXPECT_EQ(attribute("a", "style"), "fill: url(#a-fill)");
  EXPECT_THAT(source(),
              HasSubstr(R"svg(<linearGradient id="g"><stop offset="0" stop-color="red"/>)svg"));

  // The rule may match an element later, so the gradient is kept after its last element user goes.
  applyWithUndoRoundTrip([&] { return SetPaintType(app_, PaintProperty::Fill, PaintKind::Solid); });
  EXPECT_THAT(find("g"), Ne(std::nullopt));
}

TEST_F(PaintServerEditingTest, SharingRuleAnimatedHrefPinsTheGradient) {
  load(Document(
      R"svg(<defs><linearGradient id="g">)svg" + std::string(kTwoStops) +
      R"svg(</linearGradient><linearGradient id="h"><set attributeName="href" to="#g"/>)svg"
      R"svg(</linearGradient></defs><rect id="a" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});

  applyWithUndoRoundTrip([&] { return SetPaintType(app_, PaintProperty::Fill, PaintKind::Solid); });

  EXPECT_THAT(find("g"), Ne(std::nullopt));
}

TEST_F(PaintServerEditingTest, SharingRuleInheritedGradientForksForTheChildOnly) {
  load(Document(R"svg(<defs><linearGradient id="g">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient></defs><g id="group" fill="url(#g)">)svg"
                R"svg(<rect id="a" width="40" height="40"/><rect id="b" x="50" width="40" )svg"
                R"svg(height="40"/></g>)svg"));
  select({"a"});

  applyWithUndoRoundTrip(
      [&] { return SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen); });

  EXPECT_EQ(attribute("group", "fill"), "url(#g)");
  EXPECT_EQ(attribute("a", "style"), "fill: url(#a-fill)");
  EXPECT_EQ(attribute("b", "style"), std::nullopt);
  EXPECT_THAT(source(),
              HasSubstr(R"svg(<linearGradient id="g"><stop offset="0" stop-color="red"/>)svg"));
}

TEST_F(PaintServerEditingTest, CopiesCarryComputedStopValues) {
  load(Document(
      R"svg(<style>#g #s0 { stop-color: green }</style>)svg"
      R"svg(<defs><linearGradient id="g" color="blue">)svg"
      R"svg(<stop id="s0" offset="0"/><stop id="s1" offset="1" stop-color="currentColor" )svg"
      R"svg(style="stop-opacity: 0.5"/></linearGradient></defs>)svg"
      R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"
      R"svg(<rect id="b" x="50" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});

  applyWithUndoRoundTrip([&] { return AddGradientStop(app_, PaintProperty::Fill, 0.5); });

  const svg::SVGElement copy = element("a-fill");
  ASSERT_THAT(copy.firstChild(), Ne(std::nullopt));
  const svg::SVGElement first = *copy.firstChild();
  // A stylesheet rule styles stops, so the copy writes its stop values as inline style.
  EXPECT_EQ(first.getAttribute("style"), RcString("stop-color: #008000; stop-opacity: 1"));
  ASSERT_THAT(first.nextSibling(), Ne(std::nullopt));
  ASSERT_THAT(first.nextSibling()->nextSibling(), Ne(std::nullopt));
  const svg::SVGElement last = *first.nextSibling()->nextSibling();
  EXPECT_EQ(last.getAttribute("style"), RcString("stop-color: #0000ff; stop-opacity: 0.5"));
  EXPECT_EQ(last.getAttribute("stop-color"), std::nullopt);
  expectReopenRendersSame("computed_stop_copy");
}

TEST_F(PaintServerEditingTest, CopiesKeepTranslucentStopColors) {
  const auto documentWith = [](std::string_view spread) {
    return Document(
        R"svg(<defs><linearGradient id="g")svg" + std::string(spread) +
        R"svg(><stop offset="0" stop-color="transparent"/>)svg"
        R"svg(<stop offset="1" stop-color="rgba(0, 0, 255, 0.5)" stop-opacity="0.5"/>)svg"
        R"svg(</linearGradient></defs>)svg"
        R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"
        R"svg(<rect id="b" x="50" width="40" height="40" fill="url(#g)"/>)svg");
  };
  load(documentWith(""));
  select({"a"});

  applyWithUndoRoundTrip([&] {
    return SetGradientSpreadMethod(app_, PaintProperty::Fill, svg::GradientSpreadMethod::Reflect);
  });

  EXPECT_THAT(source(), HasSubstr(R"svg(<stop offset="0" stop-color="#00000000"/>)svg"));
  EXPECT_THAT(source(),
              HasSubstr(R"svg(<stop offset="1" stop-color="#0000ff80" stop-opacity="0.5"/>)svg"));
  // The copy renders like the original gradient with the same spread written in place.
  EditorApp reference;
  ASSERT_TRUE(reference.loadFromString(documentWith(R"svg( spreadMethod="reflect")svg")));
  svg::Renderer referenceRenderer;
  referenceRenderer.draw(reference.document().document());
  tests::CompareBitmapToBitmap(
      tests::CropBitmap(render(), Vector2i(0, 0), Vector2i(40, 40)),
      tests::CropBitmap(referenceRenderer.takeSnapshot(), Vector2i(0, 0), Vector2i(40, 40)),
      "translucent_stop_copy", tests::PixelmatchIdentityParams());
  // Making a transparent stop opaque is a change even when the color channels match.
  EXPECT_EQ(SetGradientStopColor(app_, PaintProperty::Fill, 0, css::RGBA(0, 0, 0, 0xFF)),
            PaintEditResult::Applied);
}

TEST_F(PaintServerEditingTest, CopiesStyleStopsInlineWhenRulesStyleStops) {
  load(Document(R"svg(<style>.styled stop { stop-color: red }</style>)svg"
                R"svg(<defs><linearGradient id="g" class="styled"><stop offset="0"/>)svg"
                R"svg(<stop offset="1"/></linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"
                R"svg(<rect id="b" x="50" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});

  applyWithUndoRoundTrip(
      [&] { return SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen); });

  const std::optional<svg::SVGElement> first = element("a-fill").firstChild();
  ASSERT_THAT(first, Ne(std::nullopt));
  ASSERT_THAT(first->nextSibling(), Ne(std::nullopt));
  // The copy keeps the class, so the rule matches its stops; inline style still wins.
  EXPECT_EQ(first->cast<svg::SVGStopElement>().computedStopColor(), css::Color(kGreen));
  EXPECT_EQ(first->nextSibling()->cast<svg::SVGStopElement>().computedStopColor(),
            css::Color(css::RGBA(0xFF, 0, 0, 0xFF)));
  expectReopenRendersSame("rule_styled_copy");
}

TEST_F(PaintServerEditingTest, CopiesOverrideRuleOpacityAndStyleAddedStops) {
  load(Document(R"svg(<style>.styled stop { stop-opacity: 0.5; stop-color: red }</style>)svg"
                R"svg(<defs><linearGradient id="g" class="styled">)svg"
                R"svg(<stop offset="0" style="stop-color: black; stop-opacity: 1"/>)svg"
                R"svg(<stop offset="1" style="stop-color: white; stop-opacity: 1"/>)svg"
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"
                R"svg(<rect id="b" x="50" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});

  applyWithUndoRoundTrip([&] { return AddGradientStop(app_, PaintProperty::Fill, 0.5); });

  std::vector<svg::SVGStopElement> stops;
  for (auto child = element("a-fill").firstChild(); child.has_value();
       child = child->nextSibling()) {
    stops.push_back(child->cast<svg::SVGStopElement>());
  }
  ASSERT_EQ(stops.size(), 3u);
  // The copied gradient keeps its class, so the rule matches every stop of the copy, and the
  // copied and added values still win.
  EXPECT_EQ(stops[0].computedStopOpacity(), 1.0);
  EXPECT_EQ(stops[0].computedStopColor(), css::Color(css::RGBA(0, 0, 0, 0xFF)));
  EXPECT_EQ(stops[1].computedStopOpacity(), 1.0);
  EXPECT_EQ(stops[1].computedStopColor(), css::Color(css::RGBA(0x80, 0x80, 0x80, 0xFF)));
  EXPECT_EQ(stops[2].computedStopColor(), css::Color(css::RGBA(0xFF, 0xFF, 0xFF, 0xFF)));
  expectReopenRendersSame("rule_opacity_copy");
}

TEST_F(PaintServerEditingTest, RemapWhileEditsArePendingIsRejected) {
  load(Document(
      R"svg(<defs><linearGradient id="g" gradientUnits="userSpaceOnUse" x2="40">)svg" +
      std::string(kTwoStops) +
      R"svg(</linearGradient></defs><rect id="a" width="40" height="40" fill="url(#g)"/>)svg"));
  app_.applyMutation(EditorCommand::SetAttributeCommand(element("a"), "width", "80"));

  EXPECT_EQ(RemapGradientForElement(app_, element("a"), PaintProperty::Fill,
                                    Transform2d::Scale(2.0, 1.0)),
            PaintEditResult::InvalidRequest);
}

TEST_F(PaintServerEditingTest, CopyOfAnimatedGradientIsRefused) {
  load(Document(R"svg(<defs><linearGradient id="g"><stop offset="0" stop-color="red">)svg"
                R"svg(<animate attributeName="stop-color" values="red;blue" dur="1s"/></stop>)svg"
                R"svg(<stop offset="1" stop-color="blue"/></linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"
                R"svg(<rect id="b" x="50" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});
  const std::string before = source();

  EXPECT_EQ(SetGradientStopColor(app_, PaintProperty::Fill, 1, kGreen), PaintEditResult::ReadOnly);
  app_.flushFrame();
  EXPECT_EQ(source(), before);

  // With every user selected the gradient is edited in place, keeping its animation.
  select({"a", "b"});
  applyWithUndoRoundTrip(
      [&] { return SetGradientStopColor(app_, PaintProperty::Fill, 1, kGreen); });
  EXPECT_THAT(source(), HasSubstr("<animate"));
}

TEST_F(PaintServerEditingTest, UnchangedValuesDoNotCopyOrWrite) {
  load(Document(R"svg(<defs><linearGradient id="g" spreadMethod="reflect">)svg" +
                std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"
                R"svg(<rect id="b" x="50" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});
  const std::string before = source();

  EXPECT_EQ(SetGradientSpreadMethod(app_, PaintProperty::Fill, svg::GradientSpreadMethod::Reflect),
            PaintEditResult::NoChange);
  EXPECT_EQ(SetGradientStopColor(app_, PaintProperty::Fill, 0, css::RGBA(0xFF, 0, 0, 0xFF)),
            PaintEditResult::NoChange);
  EXPECT_EQ(SetGradientTransform(app_, PaintProperty::Fill, Transform2d()),
            PaintEditResult::NoChange);
  EXPECT_EQ(MoveGradientStop(app_, PaintProperty::Fill, 1, 1.0), PaintEditResult::NoChange);
  EXPECT_FALSE(app_.flushFrame());
  EXPECT_EQ(source(), before);
  EXPECT_EQ(app_.undoTimeline().entryCount(), 0u);
}

TEST_F(PaintServerEditingTest, SecondEditBeforeFlushIsRejected) {
  load(Document(R"svg(<defs><linearGradient id="g">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"
                R"svg(<rect id="b" x="50" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});

  EXPECT_EQ(SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen), PaintEditResult::Applied);
  EXPECT_EQ(SetGradientStopColor(app_, PaintProperty::Fill, 1, kGreen),
            PaintEditResult::InvalidRequest);
  EXPECT_EQ(SetPaintType(app_, PaintProperty::Fill, PaintKind::Solid),
            PaintEditResult::InvalidRequest);
  ASSERT_TRUE(app_.flushFrame());
  EXPECT_EQ(app_.undoTimeline().entryCount(), 1u);
  EXPECT_EQ(CountOccurrences(source(), "<linearGradient"), 2u);
}

TEST_F(PaintServerEditingTest, SharingRuleNewIdNeverCapturesADanglingPaintReference) {
  load(Document(R"svg(<defs><linearGradient id="g">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" width="20" height="20" fill="url(#g)"/>)svg"
                R"svg(<rect id="b" x="25" width="20" height="20" fill="url(#g)"/>)svg"
                R"svg(<rect id="c" x="50" width="20" height="20" fill="url(#a-fill) green"/>)svg"));
  select({"a"});
  const svg::RendererBitmap before = render();

  applyWithUndoRoundTrip(
      [&] { return SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen); });

  EXPECT_EQ(attribute("a", "style"), "fill: url(#a-fill-2)");
  expectRegionUnchanged(before, Vector2i(50, 0), Vector2i(20, 20), "dangling_paint_reference");
}

TEST_F(PaintServerEditingTest, SharingRuleNewIdNeverCapturesADanglingTemplateReference) {
  load(Document(R"svg(<defs><linearGradient id="g">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient><linearGradient id="t" href="#a-fill"/></defs>)svg"
                R"svg(<rect id="a" width="20" height="20" fill="url(#g)"/>)svg"
                R"svg(<rect id="b" x="25" width="20" height="20" fill="url(#g)"/>)svg"
                R"svg(<rect id="c" x="50" width="20" height="20" fill="url(#t) green"/>)svg"));
  select({"a"});
  const svg::RendererBitmap before = render();

  applyWithUndoRoundTrip(
      [&] { return SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen); });

  EXPECT_EQ(attribute("a", "style"), "fill: url(#a-fill-2)");
  expectRegionUnchanged(before, Vector2i(50, 0), Vector2i(20, 20), "dangling_template_reference");
}

TEST_F(PaintServerEditingTest, SharingRuleNewIdNeverCapturesADanglingRuleReference) {
  load(Document(R"svg(<style>.later { fill: url(#a-fill) }</style>)svg"
                R"svg(<defs><linearGradient id="g">)svg" +
                std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" width="20" height="20" fill="url(#g)"/>)svg"
                R"svg(<rect id="b" x="25" width="20" height="20" fill="url(#g)"/>)svg"
                R"svg(<rect id="c" class="later" x="50" width="20" height="20"/>)svg"));
  select({"a"});
  const svg::RendererBitmap before = render();

  applyWithUndoRoundTrip(
      [&] { return SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen); });

  EXPECT_EQ(attribute("a", "style"), "fill: url(#a-fill-2)");
  expectRegionUnchanged(before, Vector2i(50, 0), Vector2i(20, 20), "dangling_rule_reference");
}

TEST_F(PaintServerEditingTest, SharingRuleNewIdSkipsDanglingAnimationAndCustomPropertyIds) {
  load(Document(R"svg(<defs><linearGradient id="g">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" width="20" height="20" fill="url(#g)"/>)svg"
                R"svg(<rect id="b" x="25" width="20" height="20" fill="url(#g)"/>)svg"
                R"svg(<rect id="c" x="50" width="20" height="20" fill="green">)svg"
                R"svg(<set attributeName="fill" to="url(#a-fill)" begin="5s"/></rect>)svg"
                R"svg(<rect id="d" x="75" width="20" height="20" )svg"
                R"svg(style="--paint: url(#a-fill-2); fill: green"/>)svg"));
  select({"a"});

  applyWithUndoRoundTrip(
      [&] { return SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen); });

  EXPECT_EQ(attribute("a", "style"), "fill: url(#a-fill-3)");
}

TEST_F(PaintServerEditingTest, SharingRuleImportedStylesheetRuleIsNeverMissed) {
  const std::string body = R"svg(<defs><linearGradient id="g">)svg" + std::string(kTwoStops) +
                           R"svg(</linearGradient></defs>)svg"
                           R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg";
  load(Document(R"svg(<style>@import url("data:text/css,.p%7Bfill:url(%23g)%7D");</style>)svg" +
                body + R"svg(<rect id="b" class="p" x="50" width="40" height="40"/>)svg"));

  // The engine applies the imported rule: `b` renders like a rectangle that names `g` directly.
  const svg::RendererBitmap reference = RenderSource(
      Document(body + R"svg(<rect x="50" width="40" height="40" fill="url(#g)"/>)svg"));
  const svg::RendererBitmap before = render();
  expectRegionUnchanged(reference, Vector2i(50, 0), Vector2i(40, 40), "imported_rule_applies");

  // The query cannot see imported rules, so their users are unknown and the paint is read-only.
  select({"a"});
  EXPECT_THAT(ClassifySelectionPaint(app_, PaintProperty::Fill).readOnlyReason,
              Optional(PaintReadOnlyReason::UsersUnknown));
  (void)SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen);
  app_.flushFrame();
  expectRegionUnchanged(before, Vector2i(50, 0), Vector2i(40, 40), "imported_rule_user");
  (void)SetPaintType(app_, PaintProperty::Fill, PaintKind::Solid);
  app_.flushFrame();
  EXPECT_THAT(find("g"), Ne(std::nullopt));
  expectRegionUnchanged(before, Vector2i(50, 0), Vector2i(40, 40), "imported_rule_user_kept");
}

TEST_F(PaintServerEditingTest, SharingRuleImportedRulesKeepSolidPaintEditable) {
  load(Document(R"svg(<style>@import url("data:text/css,.p%7Bfill:url(%23g)%7D");</style>)svg"
                R"svg(<defs><linearGradient id="g">)svg" +
                std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"
                R"svg(<rect id="b" class="p" x="50" width="40" height="40"/>)svg"
                R"svg(<rect id="s" y="45" width="10" height="10" fill="red"/>)svg"));
  const svg::RendererBitmap before = render();

  // A solid element reports its color and can switch to none.
  select({"s"});
  const TargetPaint solid = ClassifySelectionPaint(app_, PaintProperty::Fill);
  EXPECT_EQ(solid.kind, PaintKind::Solid);
  EXPECT_THAT(solid.readOnlyReason, Eq(std::nullopt));
  applyWithUndoRoundTrip([&] { return SetPaintType(app_, PaintProperty::Fill, PaintKind::None); });
  EXPECT_EQ(attribute("s", "style"), "fill: none");

  // A gradient stays read-only, but its user can switch to solid; the gradient is kept because the
  // imported rule may still use it, and the imported user renders the same.
  select({"a"});
  EXPECT_THAT(ClassifySelectionPaint(app_, PaintProperty::Fill).readOnlyReason,
              Optional(PaintReadOnlyReason::UsersUnknown));
  EXPECT_EQ(SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen), PaintEditResult::ReadOnly);
  applyWithUndoRoundTrip([&] { return SetPaintType(app_, PaintProperty::Fill, PaintKind::Solid); });
  EXPECT_EQ(attribute("a", "style"), "fill: #ff0000");
  EXPECT_THAT(find("g"), Ne(std::nullopt));
  expectRegionUnchanged(before, Vector2i(50, 0), Vector2i(40, 40), "imported_user_after_solid");

  // Creating a gradient allocates an id that unseen rules may name, so it stays refused.
  EXPECT_EQ(SetPaintType(app_, PaintProperty::Fill, PaintKind::LinearGradient),
            PaintEditResult::ReadOnly);
  EXPECT_FALSE(app_.flushFrame());
}

// A local copy needs a new id, and an imported rule the query cannot see may already name it.
TEST_F(PaintServerEditingTest, SharingRuleImportedRulesRefuseALocalCopy) {
  // The imported rule paints `b` with `a-fill`, the id a copy for `a` would take, or green.
  load(Document(
      R"svg(<style>@import url("data:text/css,.p%7Bfill:url(%23a-fill)%20green%7D");</style>)svg"
      R"svg(<defs><linearGradient id="g">)svg" +
      std::string(kTwoStops) +
      R"svg(</linearGradient></defs>)svg"
      R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"
      R"svg(<rect id="b" class="p" x="50" width="40" height="40"/>)svg"));
  const svg::RendererBitmap before = render();
  select({"a"});
  EXPECT_THAT(ClassifySelectionPaint(app_, PaintProperty::Fill).readOnlyReason,
              Optional(PaintReadOnlyReason::UsersUnknown));
  EXPECT_EQ(MakeLocalGradientCopy(app_, PaintProperty::Fill), PaintEditResult::ReadOnly);
  app_.flushFrame();
  EXPECT_THAT(find("a-fill"), Eq(std::nullopt));
  expectRegionUnchanged(before, Vector2i(50, 0), Vector2i(40, 40), "imported_rule_fallback");
}

TEST_F(PaintServerEditingTest, StylesheetSourceEditKeepsRulesVisibleToTheUsersQuery) {
  load(Document(R"svg(<style>.x { fill: url(#g) }</style><defs><linearGradient id="g">)svg" +
                std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"
                R"svg(<rect id="b" class="x" x="50" width="40" height="40"/>)svg"));
  const std::string text = source();
  const std::size_t start = text.find(".x {");
  ASSERT_NE(start, std::string::npos);
  const xml::ApplySourceEditResult edit = app_.document().applySourceEdit({
      .range = {FileOffset::Offset(start), FileOffset::Offset(start + 4)},
      .replacement = ".x, .y {",
      .sourceVersion = app_.document().document().sourceVersion(),
  });
  ASSERT_TRUE(edit.applied);
  EXPECT_EQ(edit.scope, xml::ReparseScope::TextNode);
  app_.flushFrame();

  // The reparsed rule keeps its source range, so the rule user `b` is still found.
  EXPECT_FALSE(svg::HasAuthorStyleRulesOutsideQueries(app_.document().document()));
  select({"a"});
  EXPECT_EQ(ClassifySelectionPaint(app_, PaintProperty::Fill).kind, PaintKind::LinearGradient);
  const svg::RendererBitmap before = render();
  applyWithUndoRoundTrip(
      [&] { return SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen); });
  EXPECT_EQ(attribute("a", "style"), "fill: url(#a-fill)");
  expectRegionUnchanged(before, Vector2i(50, 0), Vector2i(40, 40), "rule_user_after_css_edit");
}

TEST_F(PaintServerEditingTest, SharingRuleNewIdSkipsDanglingAnimationTargets) {
  load(Document(
      R"svg(<defs><linearGradient id="g">)svg" + std::string(kTwoStops) +
      R"svg(</linearGradient></defs>)svg"
      R"svg(<rect id="a" width="20" height="20" fill="url(#g)"/>)svg"
      R"svg(<rect id="b" x="25" width="20" height="20" fill="url(#g)"/>)svg"
      R"svg(<set href="#a-fill" attributeName="fill" to="red" begin="5s"/>)svg"
      R"svg(<animate href="#a-fill-2" attributeName="opacity" values="0;1" dur="1s"/>)svg"));
  select({"a"});

  applyWithUndoRoundTrip(
      [&] { return SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen); });

  EXPECT_EQ(attribute("a", "style"), "fill: url(#a-fill-3)");
}

TEST_F(PaintServerEditingTest, ForkWritesNoTransformWhenTheChainAuthorsNone) {
  // The rule styles other elements' transforms, not this gradient's.
  load(Document(R"svg(<style>.icon { transform: rotate(10deg) }</style>)svg"
                R"svg(<defs><linearGradient id="g">)svg" +
                std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"
                R"svg(<rect id="b" x="50" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});
  const svg::RendererBitmap before = render();

  applyWithUndoRoundTrip([&] {
    return SetGradientSpreadMethod(app_, PaintProperty::Fill, svg::GradientSpreadMethod::Reflect);
  });

  EXPECT_THAT(attribute("a-fill", "style"), Eq(std::nullopt));
  EXPECT_THAT(attribute("a-fill", "gradientTransform"), Eq(std::nullopt));
  expectRegionUnchanged(before, Vector2i(0, 0), Vector2i(100, 60), "fork_without_transform");
}

// ---------------------------------------------------------------------------
// Copies render like the original, following the engine's template rules.
// ---------------------------------------------------------------------------

TEST_F(PaintServerEditingTest, ForkFollowsEngineInheritanceThroughAnHrefChain) {
  // `t` takes stops past its `<desc>`, ignores its unparsable `x1` in favor of the template's,
  // and its invalid `gradientUnits` and `spreadMethod` select the defaults instead of inheriting.
  load(
      Document(R"svg(<defs><linearGradient id="base" gradientUnits="userSpaceOnUse" )svg"
               R"svg(x1="0.25" x2="40" gradientTransform="rotate(20)" spreadMethod="reflect">)svg" +
               std::string(kTwoStops) +
               R"svg(</linearGradient><linearGradient id="t" href="#base" x1="bogus" x2="0.5" )svg"
               R"svg(gradientUnits="bogus" spreadMethod="bogus"><desc>t</desc></linearGradient>)svg"
               R"svg(</defs><rect id="a" width="40" height="40" fill="url(#t)"/>)svg"
               R"svg(<rect id="b" x="50" width="40" height="40" fill="url(#t)"/>)svg"));
  select({"a"});
  const svg::RendererBitmap before = render();

  // `pad` is what `t` already shows, so the copy must not change anything visible.
  applyWithUndoRoundTrip([&] {
    return SetGradientSpreadMethod(app_, PaintProperty::Fill, svg::GradientSpreadMethod::Pad);
  });

  EXPECT_EQ(attribute("a", "style"), "fill: url(#a-fill)");
  expectRegionUnchanged(before, Vector2i(0, 0), Vector2i(100, 60), "href_chain_fork");
}

TEST_F(PaintServerEditingTest, ForkTakesStopsFromTheFirstGradientWithContent) {
  // `t` has content, so it is the stop source even though none of its children is a stop.
  load(
      Document(R"svg(<defs><linearGradient id="base">)svg" + std::string(kTwoStops) +
               R"svg(</linearGradient><linearGradient id="t" href="#base" spreadMethod="bogus">)svg"
               R"svg(<unknown/></linearGradient></defs>)svg"
               R"svg(<rect id="a" width="40" height="40" fill="url(#t)"/>)svg"
               R"svg(<rect id="b" x="50" width="40" height="40" fill="url(#t)"/>)svg"));
  select({"a"});
  const svg::RendererBitmap before = render();

  applyWithUndoRoundTrip([&] {
    return SetGradientSpreadMethod(app_, PaintProperty::Fill, svg::GradientSpreadMethod::Pad);
  });

  EXPECT_THAT(element("a-fill").firstChild(), Eq(std::nullopt));
  expectRegionUnchanged(before, Vector2i(0, 0), Vector2i(100, 60), "content_without_stops");
}

TEST_F(PaintServerEditingTest, ForkCarriesATransformFromAStylesheetRule) {
  load(Document(
      R"svg(<style>#g { transform: rotate(30deg); transform-origin: 20px 20px }</style>)svg"
      R"svg(<defs><linearGradient id="g" gradientUnits="userSpaceOnUse" x2="40" )svg"
      R"svg(spreadMethod="bogus">)svg" +
      std::string(kTwoStops) +
      R"svg(</linearGradient></defs>)svg"
      R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"
      R"svg(<rect id="b" x="50" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});
  const svg::RendererBitmap before = render();

  applyWithUndoRoundTrip([&] {
    return SetGradientSpreadMethod(app_, PaintProperty::Fill, svg::GradientSpreadMethod::Pad);
  });

  EXPECT_THAT(attribute("a-fill", "style"), Optional(HasSubstr("transform: matrix(")));
  expectRegionUnchanged(before, Vector2i(0, 0), Vector2i(100, 60), "css_transform_fork");
  expectReopenRendersSame("css_transform_fork_reopened");
}

TEST_F(PaintServerEditingTest, GradientTransformOverridesANormalStylesheetRule) {
  const std::string gradient =
      R"svg(<defs><linearGradient id="g" gradientUnits="userSpaceOnUse" x2="40">)svg" +
      std::string(kTwoStops) +
      R"svg(</linearGradient></defs><rect id="a" width="40" height="40" fill="url(#g)"/>)svg";
  load(Document(R"svg(<style>#g { transform: rotate(30deg) }</style>)svg" + gradient));
  select({"a"});

  applyWithUndoRoundTrip([&] {
    return SetGradientTransform(app_, PaintProperty::Fill, Transform2d::Scale(0.5, 0.5));
  });

  const svg::RendererBitmap expected = RenderSource(Document(ReplaceOnce(
      gradient, R"svg(x2="40")svg", R"svg(x2="40" gradientTransform="scale(0.5)")svg")));
  expectRegionUnchanged(expected, Vector2i(0, 0), Vector2i(100, 60), "transform_over_rule");
}

TEST_F(PaintServerEditingTest, GradientTransformUnderAnImportantRuleIsReadOnly) {
  load(Document(R"svg(<style>#g { transform: rotate(30deg) !important }</style>)svg"
                R"svg(<defs><linearGradient id="g" gradientUnits="userSpaceOnUse" x2="40">)svg" +
                std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});

  EXPECT_EQ(SetGradientTransform(app_, PaintProperty::Fill, Transform2d()),
            PaintEditResult::ReadOnly);
  EXPECT_EQ(RemapGradientForElement(app_, element("a"), PaintProperty::Fill,
                                    Transform2d::Translate(Vector2d(5, 0))),
            PaintEditResult::ReadOnly);
  EXPECT_FALSE(app_.flushFrame());
}

TEST_F(PaintServerEditingTest, RemapIsLimitedToGeometryElements) {
  load(Document(R"svg(<defs><linearGradient id="g" gradientUnits="userSpaceOnUse" x2="40">)svg" +
                std::string(kTwoStops) +
                R"svg(</linearGradient></defs><g id="group" fill="url(#g)">)svg"
                R"svg(<rect width="40" height="40"/></g>)svg"));

  EXPECT_EQ(RemapGradientForElement(app_, element("group"), PaintProperty::Fill,
                                    Transform2d::Translate(Vector2d(5, 0))),
            PaintEditResult::InvalidRequest);
  EXPECT_FALSE(app_.flushFrame());
  EXPECT_EQ(attribute("g", "gradientTransform"), std::nullopt);
}

// ---------------------------------------------------------------------------
// Paint type.
// ---------------------------------------------------------------------------

TEST_F(PaintServerEditingTest, NewGradientStartsWithTheHslColorOfTheElement) {
  load(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="60"><rect id="a" width="40" height="40" fill="hsl(240, 100%, 50%)"/></svg>)svg");
  select({"a"});

  applyWithUndoRoundTrip(
      [&] { return SetPaintType(app_, PaintProperty::Fill, PaintKind::LinearGradient); });

  EXPECT_THAT(source(), HasSubstr(R"svg(<stop offset="0" stop-color="#0000ff"/>)svg"));
}

TEST_F(PaintServerEditingTest, NewGradientStartsWithTheCurrentColorOfTheElement) {
  load(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="60"><rect id="a" color="#0000ff" width="40" height="40" fill="currentColor"/></svg>)svg");
  select({"a"});

  applyWithUndoRoundTrip(
      [&] { return SetPaintType(app_, PaintProperty::Fill, PaintKind::LinearGradient); });

  EXPECT_THAT(source(), HasSubstr(R"svg(<stop offset="0" stop-color="#0000ff"/>)svg"));
}

TEST_F(PaintServerEditingTest, NewGradientUsesTheInheritedColorAfterItChanged) {
  load(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="60"><g id="g" color="#0000ff"><rect id="a" width="40" height="40" fill="none" stroke="currentColor"/></g></svg>)svg");
  render();
  app_.applyMutation(EditorCommand::SetAttributeCommand(element("g"), "color", "#00ff00"));
  ASSERT_TRUE(app_.flushFrame());
  select({"a"});

  applyWithUndoRoundTrip(
      [&] { return SetPaintType(app_, PaintProperty::Stroke, PaintKind::LinearGradient); });

  EXPECT_THAT(source(), HasSubstr(R"svg(<stop offset="0" stop-color="#00ff00"/>)svg"));
}

TEST_F(PaintServerEditingTest, LinearGradientSpansLocalBoundsInUserSpace) {
  load(Document(R"svg(<rect id="a" x="10" y="5" width="40" height="20" fill="#2040c0" )svg"
                R"svg(transform="rotate(10)"/>)svg"));
  select({"a"});

  const std::string after = applyWithUndoRoundTrip(
      [&] { return SetPaintType(app_, PaintProperty::Fill, PaintKind::LinearGradient); });

  EXPECT_THAT(
      after, HasSubstr(R"svg(<defs><linearGradient gradientUnits="userSpaceOnUse" id="a-fill" )svg"
                       R"svg(x1="10" x2="50" y1="15" y2="15">)svg"
                       R"svg(<stop offset="0" stop-color="#2040c0"/>)svg"
                       R"svg(<stop offset="1" stop-color="#ffffff"/></linearGradient></defs>)svg"));
  EXPECT_EQ(attribute("a", "fill"), std::nullopt);
  EXPECT_EQ(attribute("a", "style"), "fill: url(#a-fill)");
  EXPECT_EQ(ClassifySelectionPaint(app_, PaintProperty::Fill).kind, PaintKind::LinearGradient);
  expectReopenRendersSame("new_linear");
}

TEST_F(PaintServerEditingTest, RadialGradientIsCenteredAndLightColorsFadeToBlack) {
  load(Document(R"svg(<defs><circle id="unrelated" r="1"/></defs>)svg"
                R"svg(<ellipse id="a" cx="50" cy="30" rx="30" ry="20" fill="#ffee88"/>)svg"));
  select({"a"});

  applyWithUndoRoundTrip(
      [&] { return SetPaintType(app_, PaintProperty::Fill, PaintKind::RadialGradient); });

  EXPECT_EQ(attribute("a-fill", "cx"), "50");
  EXPECT_EQ(attribute("a-fill", "cy"), "30");
  EXPECT_EQ(attribute("a-fill", "r"), "30");
  EXPECT_THAT(source(), HasSubstr(R"svg(<stop offset="1" stop-color="#000000"/>)svg"));
  // The existing root <defs> receives the gradient.
  EXPECT_EQ(CountOccurrences(source(), "<defs"), 1u);
  expectReopenRendersSame("new_radial");
}

TEST_F(PaintServerEditingTest, EachSelectedElementGetsItsOwnGradient) {
  load(Document(R"svg(<rect id="a" width="40" height="40" fill="red"/>)svg"
                R"svg(<rect id="b" x="50" width="20" height="40" fill="blue"/>)svg"
                R"svg(<rect id="a-fill" x="90" width="5" height="5"/>)svg"));
  select({"a", "b"});

  applyWithUndoRoundTrip(
      [&] { return SetPaintType(app_, PaintProperty::Fill, PaintKind::LinearGradient); });

  // The readable id is collision-checked against existing elements.
  EXPECT_EQ(attribute("a", "style"), "fill: url(#a-fill-2)");
  EXPECT_EQ(attribute("b", "style"), "fill: url(#b-fill)");
  EXPECT_EQ(attribute("a-fill-2", "x2"), "40");
  EXPECT_EQ(attribute("b-fill", "x1"), "50");
  EXPECT_EQ(attribute("b-fill", "x2"), "70");
}

TEST_F(PaintServerEditingTest, GeneratedGradientIdsAvoidVisibleSelectorsWithoutCurrentMatches) {
  load(Document(
      R"svg(<style>#lg-copy stop, [id="LG-COPY-2" i] stop { stop-color: magenta }</style>)svg"
      R"svg(<defs><linearGradient id="lg">)svg" +
      std::string(kTwoStops) +
      R"svg(</linearGradient></defs><rect width="40" height="40" fill="url(#lg)"/>)svg"
      R"svg(<rect x="50" width="40" height="40" fill="url(#lg)"/>)svg"));
  const std::optional<svg::SVGElement> target = app_.document().document().querySelector("rect");
  ASSERT_THAT(target, Ne(std::nullopt));
  app_.setSelection(*target);

  applyWithUndoRoundTrip(
      [&] { return SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen); });

  EXPECT_THAT(source(), HasSubstr(R"svg(style="fill: url(#lg-copy-3)")svg"));
  EXPECT_THAT(find("lg-copy"), Eq(std::nullopt));
  EXPECT_THAT(find("lg-copy-2"), Eq(std::nullopt));
  EXPECT_THAT(find("lg-copy-3"), Ne(std::nullopt));
}

TEST_F(PaintServerEditingTest, GeneratedGradientIdsAvoidImportOnlySelectors) {
  load(Document(
      R"svg(<style>@import url("data:text/css,%23lg-copy%20stop%7Bstop-color%3Amagenta%7D");)svg"
      R"svg(</style>)svg"
      R"svg(<defs><linearGradient id="lg">)svg" +
      std::string(kTwoStops) +
      R"svg(</linearGradient></defs><rect width="40" height="40" fill="url(#lg)"/>)svg"
      R"svg(<rect x="50" width="40" height="40" fill="url(#lg)"/>)svg"));
  EXPECT_THAT(app_.document()
                  .document()
                  .preflightFontResourcesForElement(app_.document().document().svgElement())
                  .status,
              Eq(svg::FontResourcePreflight::Status::Ready));
  const PaintServerUsageIndex index(app_.document().document());
  EXPECT_THAT(index.namesUnavailableId("lg-copy"), testing::IsTrue());
  EXPECT_THAT(index.complete(), testing::IsFalse())
      << "imports remain conservatively unavailable for editing";
  const std::optional<svg::SVGElement> target = app_.document().document().querySelector("rect");
  ASSERT_THAT(target, Ne(std::nullopt));
  app_.setSelection(*target);

  EXPECT_THAT(SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen),
              Eq(PaintEditResult::ReadOnly));
  EXPECT_THAT(find("lg-copy"), Eq(std::nullopt));
  EXPECT_THAT(find("lg-copy-2"), Eq(std::nullopt));
}

TEST_F(PaintServerEditingTest, SwitchingGradientTypeKeepsStopsAndRemovesTheOldGradient) {
  load(Document(
      R"svg(<defs><linearGradient id="g">)svg" + std::string(kTwoStops) +
      R"svg(</linearGradient></defs><rect id="a" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});

  applyWithUndoRoundTrip(
      [&] { return SetPaintType(app_, PaintProperty::Fill, PaintKind::RadialGradient); });

  EXPECT_THAT(find("g"), Eq(std::nullopt));
  EXPECT_THAT(
      source(),
      HasSubstr(
          R"svg(<radialGradient cx="20" cy="20" gradientUnits="userSpaceOnUse" )svg"
          R"svg(id="a-fill" r="20">)svg"
          R"svg(<stop offset="0" stop-color="#ff0000"/><stop offset="1" stop-color="#0000ff"/>)svg"
          "</radialGradient>"));
  EXPECT_EQ(SetPaintType(app_, PaintProperty::Fill, PaintKind::RadialGradient),
            PaintEditResult::NoChange);
}

TEST_F(PaintServerEditingTest, NoneOnStrokeLeavesFillAlone) {
  load(Document(R"svg(<rect id="a" width="40" height="40" fill="red" stroke="blue"/>)svg"));
  select({"a"});

  applyWithUndoRoundTrip(
      [&] { return SetPaintType(app_, PaintProperty::Stroke, PaintKind::None); });

  EXPECT_EQ(attribute("a", "fill"), "red");
  EXPECT_EQ(attribute("a", "stroke"), std::nullopt);
  EXPECT_EQ(attribute("a", "style"), "stroke: none");
  EXPECT_EQ(SetPaintType(app_, PaintProperty::Stroke, PaintKind::None), PaintEditResult::NoChange);
}

TEST_F(PaintServerEditingTest, CreatesRootDefsWhenMissing) {
  load(Document(R"svg(<g><defs/><rect id="a" width="40" height="40" fill="red"/></g>)svg"));
  select({"a"});

  applyWithUndoRoundTrip(
      [&] { return SetPaintType(app_, PaintProperty::Fill, PaintKind::LinearGradient); });

  const std::optional<svg::SVGElement> first = app_.document().document().svgElement().firstChild();
  ASSERT_THAT(first, Ne(std::nullopt));
  EXPECT_EQ(first->tryType(), svg::ElementType::Defs);
  EXPECT_EQ(first->firstChild(), find("a-fill"));
}

// ---------------------------------------------------------------------------
// Stops.
// ---------------------------------------------------------------------------

TEST_F(PaintServerEditingTest, AddStopInterpolatesNeighborsInOrder) {
  load(Document(
      R"svg(<defs><linearGradient id="g"><stop offset="0" stop-color="#000000"/>)svg"
      R"svg(<stop offset="1" stop-color="#ffffff" stop-opacity="0"/></linearGradient></defs>)svg"
      R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});
  const std::string before = source();

  const std::string after =
      applyWithUndoRoundTrip([&] { return AddGradientStop(app_, PaintProperty::Fill, 0.25); });

  EXPECT_EQ(after,
            ReplaceOnce(before, R"svg(<stop offset="1")svg",
                        R"svg(<stop offset="0.25" stop-color="#404040" stop-opacity="0.75"/>)svg"
                        R"svg(<stop offset="1")svg"));
}

TEST_F(PaintServerEditingTest, MoveStopReordersPastNeighbors) {
  load(Document(R"svg(<defs><linearGradient id="g"><stop id="s0" offset="0" stop-color="red"/>)svg"
                R"svg(<stop id="s1" offset="0.5" stop-color="lime"/>)svg"
                R"svg(<stop id="s2" offset="1" stop-color="blue"/></linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});

  applyWithUndoRoundTrip([&] { return MoveGradientStop(app_, PaintProperty::Fill, 0, 0.75); });

  EXPECT_EQ(attribute("s0", "offset"), "0.75");
  EXPECT_EQ(element("s1").nextSibling(), find("s0"));
  EXPECT_EQ(element("s0").nextSibling(), find("s2"));
  EXPECT_EQ(MoveGradientStop(app_, PaintProperty::Fill, 3, 0.5), PaintEditResult::InvalidRequest);
}

TEST_F(PaintServerEditingTest, RemoveStopKeepsAtLeastTwo) {
  load(Document(R"svg(<defs><linearGradient id="g"><stop offset="0" stop-color="red"/>)svg"
                R"svg(<stop offset="0.5" stop-color="lime"/>)svg"
                R"svg(<stop offset="1" stop-color="blue"/></linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});

  const std::string after =
      applyWithUndoRoundTrip([&] { return RemoveGradientStop(app_, PaintProperty::Fill, 1); });

  EXPECT_THAT(after, Not(HasSubstr("lime")));
  EXPECT_EQ(RemoveGradientStop(app_, PaintProperty::Fill, 0), PaintEditResult::InvalidRequest);
}

TEST_F(PaintServerEditingTest, StopColorAndOpacityAreWrittenWhereDeclared) {
  load(Document(
      R"svg(<style>.ruled { stop-opacity: 0.5 }</style>)svg"
      R"svg(<defs><linearGradient id="g">)svg"
      R"svg(<stop id="s0" offset="0" style="stop-color: red"/>)svg"
      R"svg(<stop id="s1" class="ruled" offset="1" stop-color="blue"/>)svg"
      R"svg(</linearGradient></defs><rect id="a" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});

  applyWithUndoRoundTrip(
      [&] { return SetGradientStopColor(app_, PaintProperty::Fill, 0, kGreen); });
  applyWithUndoRoundTrip(
      [&] { return SetGradientStopColor(app_, PaintProperty::Fill, 1, kGreen); });
  applyWithUndoRoundTrip(
      [&] { return SetGradientStopOpacity(app_, PaintProperty::Fill, 1, 0.25); });

  EXPECT_EQ(attribute("s0", "style"), "stop-color: #008000");
  EXPECT_EQ(attribute("s0", "stop-color"), std::nullopt);
  EXPECT_EQ(attribute("s1", "stop-color"), "#008000");
  EXPECT_EQ(attribute("s1", "style"), "stop-opacity: 0.25");
  expectReopenRendersSame("stop_writes");
}

TEST_F(PaintServerEditingTest, ReverseFlipsOffsetsAndOrder) {
  load(Document(R"svg(<defs><linearGradient id="g"><stop id="s0" offset="0" stop-color="red"/>)svg"
                R"svg(<stop id="s1" offset="0.25" stop-color="lime"/>)svg"
                R"svg(<stop id="s2" offset="1" stop-color="blue"/></linearGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#g)"/>)svg"));
  select({"a"});

  applyWithUndoRoundTrip([&] { return ReverseGradient(app_, PaintProperty::Fill); });

  EXPECT_EQ(element("g").firstChild(), find("s2"));
  EXPECT_EQ(element("s2").nextSibling(), find("s1"));
  EXPECT_EQ(element("s1").nextSibling(), find("s0"));
  EXPECT_EQ(attribute("s2", "offset"), "0");
  EXPECT_EQ(attribute("s1", "offset"), "0.75");
  EXPECT_EQ(attribute("s0", "offset"), "1");
}

// ---------------------------------------------------------------------------
// Geometry.
// ---------------------------------------------------------------------------

TEST_F(PaintServerEditingTest, GeometryOperationsWriteGradientAttributes) {
  load(Document(R"svg(<defs><linearGradient id="lin">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient><radialGradient id="rad" fx="0.2" fy="0.2">)svg" +
                std::string(kTwoStops) +
                R"svg(</radialGradient></defs>)svg"
                R"svg(<rect id="a" width="40" height="40" fill="url(#lin)"/>)svg"
                R"svg(<rect id="b" x="50" width="40" height="40" fill="url(#rad)"/>)svg"));
  select({"a"});
  applyWithUndoRoundTrip([&] {
    return SetLinearGradientEndpoints(app_, PaintProperty::Fill, Vector2d(0.1, 0.2),
                                      Vector2d(0.9, 0.8));
  });
  EXPECT_EQ(attribute("lin", "x1"), "0.1");
  EXPECT_EQ(attribute("lin", "y2"), "0.8");
  EXPECT_EQ(SetRadialGradientGeometry(app_, PaintProperty::Fill, {}),
            PaintEditResult::InvalidRequest);

  applyWithUndoRoundTrip([&] {
    return SetGradientSpreadMethod(app_, PaintProperty::Fill, svg::GradientSpreadMethod::Repeat);
  });
  EXPECT_EQ(attribute("lin", "spreadMethod"), "repeat");

  select({"b"});
  applyWithUndoRoundTrip([&] {
    return SetRadialGradientGeometry(
        app_, PaintProperty::Fill,
        RadialGradientGeometry{.center = Vector2d(0.4, 0.6), .radius = 0.3});
  });
  EXPECT_EQ(attribute("rad", "cx"), "0.4");
  EXPECT_EQ(attribute("rad", "r"), "0.3");
  EXPECT_EQ(attribute("rad", "fx"), std::nullopt);

  applyWithUndoRoundTrip([&] {
    return SetGradientTransform(app_, PaintProperty::Fill, Transform2d::Translate(0.1, 0));
  });
  EXPECT_EQ(attribute("rad", "gradientTransform"), "translate(0.1)");
  applyWithUndoRoundTrip(
      [&] { return SetGradientTransform(app_, PaintProperty::Fill, Transform2d()); });
  EXPECT_EQ(attribute("rad", "gradientTransform"), std::nullopt);
}

TEST_F(PaintServerEditingTest, RemapComposesIntoExistingUserSpaceTransform) {
  load(Document(
      R"svg(<defs><linearGradient id="g" gradientUnits="userSpaceOnUse" x2="40" )svg"
      R"svg(gradientTransform="translate(5 0)">)svg" +
      std::string(kTwoStops) +
      R"svg(</linearGradient></defs><rect id="a" width="40" height="40" fill="url(#g)"/>)svg"));

  applyWithUndoRoundTrip([&] {
    return RemapGradientForElement(app_, element("a"), PaintProperty::Fill,
                                   Transform2d::Scale(2.0, 1.0));
  });

  // Gradient space maps through the old transform, then the new local mapping.
  EXPECT_EQ(element("g").cast<svg::SVGGradientElement>().gradientTransform(),
            Transform2d::Translate(5, 0) * Transform2d::Scale(2.0, 1.0));
  EXPECT_EQ(RemapGradientForElement(app_, element("a"), PaintProperty::Stroke,
                                    Transform2d::Scale(2.0, 1.0)),
            PaintEditResult::NoChange);
}

TEST_F(PaintServerEditingTest, ObjectBoundingBoxGradientsKeepTheirUnits) {
  load(Document(R"svg(<defs><linearGradient id="g" x1="0" x2="1">)svg" + std::string(kTwoStops) +
                R"svg(</linearGradient></defs>)svg"
                R"svg(<rect id="a" x="10" y="10" width="40" height="20" fill="url(#g)"/>)svg"));
  select({"a"});

  applyWithUndoRoundTrip([&] { return AddGradientStop(app_, PaintProperty::Fill, 0.5); });
  applyWithUndoRoundTrip([&] {
    return SetLinearGradientEndpoints(app_, PaintProperty::Fill, Vector2d(0, 0), Vector2d(0, 1));
  });
  EXPECT_EQ(attribute("g", "gradientUnits"), std::nullopt);
  EXPECT_EQ(attribute("g", "y2"), "1");
  // Doubling the width maps the old box onto the new one, so the gradient needs no transform.
  EXPECT_EQ(
      RemapGradientForElement(app_, element("a"), PaintProperty::Fill,
                              Transform2d::Translate(-10, -10) * Transform2d::Scale(2.0, 1.0) *
                                  Transform2d::Translate(10, 10)),
      PaintEditResult::NoChange);
  EXPECT_EQ(attribute("g", "gradientTransform"), std::nullopt);
  // A rotation is not expressible by the box alone, so it lands in the gradient transform.
  applyWithUndoRoundTrip([&] {
    return RemapGradientForElement(app_, element("a"), PaintProperty::Fill,
                                   Transform2d::Rotate(MathConstants<double>::kPi / 2.0));
  });
  EXPECT_EQ(attribute("g", "gradientUnits"), std::nullopt);
  // Every gradient point lands where the rotation sends it, measured against the rotated box.
  const Transform2d rotation = Transform2d::Rotate(MathConstants<double>::kPi / 2.0);
  const Box2d oldBox(Vector2d(10, 10), Vector2d(50, 30));
  const Box2d newBox = rotation.transformBox(oldBox);
  const Transform2d oldLocalFromUnit =
      Transform2d::Scale(oldBox.size()) * Transform2d::Translate(oldBox.topLeft);
  const Transform2d newLocalFromUnit =
      Transform2d::Scale(newBox.size()) * Transform2d::Translate(newBox.topLeft);
  const Transform2d unitFromGradient =
      element("g").cast<svg::SVGGradientElement>().gradientTransform();
  for (const Vector2d point : {Vector2d(0, 0), Vector2d(1, 0), Vector2d(0, 1)}) {
    const Vector2d remapped = (unitFromGradient * newLocalFromUnit).transformPosition(point);
    const Vector2d expected = (oldLocalFromUnit * rotation).transformPosition(point);
    EXPECT_NEAR(remapped.x, expected.x, 1e-6) << point;
    EXPECT_NEAR(remapped.y, expected.y, 1e-6) << point;
  }
  expectReopenRendersSame("object_bounding_box");
}

TEST_F(PaintServerEditingTest, RenderedGradientMatchesAHandWrittenEquivalent) {
  load(Document(R"svg(<rect id="a" x="10" y="10" width="80" height="40" fill="#000000"/>)svg"));
  select({"a"});
  ASSERT_EQ(SetPaintType(app_, PaintProperty::Fill, PaintKind::LinearGradient),
            PaintEditResult::Applied);
  ASSERT_TRUE(app_.flushFrame());
  tests::CompareBitmapToBitmap(
      render(),
      RenderSource(Document(
          R"svg(<linearGradient id="r" gradientUnits="userSpaceOnUse" x1="10" y1="30" x2="90" )svg"
          R"svg(y2="30"><stop offset="0" stop-color="black"/><stop offset="1" stop-color="white"/>)svg"
          R"svg(</linearGradient><rect x="10" y="10" width="80" height="40" fill="url(#r)"/>)svg")),
      "hand_written_linear", tests::PixelmatchIdentityParams());
}

TEST_F(PaintServerEditingTest, RequestsWithoutSelectionOrGradientAreRejected) {
  load(Document(R"svg(<rect id="a" width="40" height="40" fill="red"/>)svg"));
  EXPECT_EQ(SetPaintType(app_, PaintProperty::Fill, PaintKind::LinearGradient),
            PaintEditResult::InvalidRequest);
  select({"a"});
  EXPECT_EQ(AddGradientStop(app_, PaintProperty::Fill, 0.5), PaintEditResult::InvalidRequest);
  EXPECT_EQ(SetPaintType(app_, PaintProperty::Fill, PaintKind::Mixed),
            PaintEditResult::InvalidRequest);
  EXPECT_EQ(SetPaintType(app_, PaintProperty::Fill, PaintKind::Solid), PaintEditResult::NoChange);
  EXPECT_FALSE(app_.flushFrame());
  EXPECT_EQ(app_.undoTimeline().entryCount(), 0u);
}

// Stop offsets are floats in the document; they are written and described as the short decimal
// they read back as, not as the float's binary expansion.
TEST_F(PaintServerEditingTest, StopOffsetsAreWrittenAndDescribedAsShortDecimals) {
  load(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="10" height="10"><defs>)svg"
      R"svg(<linearGradient id="g"><stop offset="0" stop-color="red"/>)svg"
      R"svg(<stop offset="0.8" stop-color="green"/><stop offset="1" stop-color="blue"/>)svg"
      R"svg(</linearGradient></defs><rect id="a" width="10" height="10" fill="url(#g)"/></svg>)svg");
  select({"a"});
  ASSERT_EQ(ReverseGradient(app_, PaintProperty::Fill), PaintEditResult::Applied);
  app_.flushFrame();
  EXPECT_THAT(source(), HasSubstr(R"svg(<stop offset="0.2" stop-color="green"/>)svg"));
  ASSERT_EQ(MoveGradientStop(app_, PaintProperty::Fill, 1, 0.3), PaintEditResult::Applied);
  app_.flushFrame();
  const std::optional<GradientDescription> gradient =
      DescribeSelectionPaint(app_, PaintProperty::Fill).gradient;
  ASSERT_THAT(gradient, Ne(std::nullopt));
  EXPECT_EQ(gradient->stops[1].offset, 0.3);
}

// A position that reads back as the stop's offset, such as a float control's 0.3, is no change.
TEST_F(PaintServerEditingTest, MovingAStopToTheOffsetItHasIsNoChange) {
  load(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="10" height="10"><defs>)svg"
      R"svg(<linearGradient id="g"><stop offset="0" stop-color="red"/>)svg"
      R"svg(<stop offset="0.3" stop-color="green"/><stop offset="1" stop-color="blue"/>)svg"
      R"svg(</linearGradient></defs><rect id="a" width="10" height="10" fill="url(#g)"/></svg>)svg");
  select({"a"});
  EXPECT_EQ(MoveGradientStop(app_, PaintProperty::Fill, 1, static_cast<double>(0.3f)),
            PaintEditResult::NoChange);
}

}  // namespace
}  // namespace donner::editor
