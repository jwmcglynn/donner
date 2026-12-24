/// @file
/// Displaying a document through one of its `<view>` elements, selected on the document or by the
/// fragment of an image reference, renders like a document whose root has the view's attributes.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/Utils.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGSVGElement.h"
#include "donner/svg/SVGViewElement.h"
#include "donner/svg/compositor/CompositorController.h"
#include "donner/svg/core/PreserveAspectRatio.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/resources/ResourceLoaderInterface.h"

using testing::Eq;
using testing::HasSubstr;
using testing::Optional;

namespace donner::svg {
namespace {

using Files = std::map<std::string, std::string, std::less<>>;

/// Serves files from memory, and only under their exact names.
class InMemoryLoader final : public ResourceLoaderInterface {
public:
  explicit InMemoryLoader(Files files) : files_(std::move(files)) {}

  std::variant<std::vector<uint8_t>, ResourceLoaderError> fetchExternalResource(
      std::string_view url) override {
    const auto it = files_.find(url);
    if (it == files_.end()) {
      return ResourceLoaderError::NotFound;
    }
    return std::vector<uint8_t>(it->second.begin(), it->second.end());
  }

private:
  Files files_;
};

/// Four colored shapes in a 32x16 space, with views of its parts.
constexpr std::string_view kSpriteContent = R"(
  <view id="left" viewBox="0 0 16 16"/>
  <view id="right" viewBox="16 0 16 16"/>
  <view id="wide" viewBox="0 0 32 8"/>
  <view id="stretched" preserveAspectRatio="none"/>
  <view id="stretchedRight" viewBox="16 0 8 16" preserveAspectRatio="none"/>
  <view id="a b" viewBox="8 0 16 16"/>
  <view id="empty"/>
  <circle id="disc" cx="8" cy="8" r="6" fill="blue"/>
  <rect id="box" x="18" y="2" width="12" height="9" fill="green"/>
  <rect x="26" y="8" width="4" height="7" fill="red"/>
)";

/// A file with \ref kSpriteContent and \p rootAttributes on its root.
std::string SpriteFile(std::string_view rootAttributes) {
  return "<svg xmlns=\"http://www.w3.org/2000/svg\" " + std::string(rootAttributes) + ">" +
         std::string(kSpriteContent) + "</svg>";
}

constexpr std::string_view kRootAttributes = "viewBox=\"0 0 32 16\"";

SVGDocument Parse(std::string_view source, Files files = {}) {
  SVGDocument::Settings settings;
  settings.resourceLoader = std::make_unique<InMemoryLoader>(std::move(files));
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source, warnings, parser::SVGParser::Options(),
                                            std::move(settings));
  EXPECT_THAT(parsed, NoParseError());
  return std::move(parsed).result();
}

SVGDocument ParseSprites(std::string_view rootAttributes, int width = 32, int height = 32) {
  SVGDocument document = Parse(SpriteFile(rootAttributes));
  document.setCanvasSize(width, height);
  return document;
}

template <typename ElementT>
ElementT Get(SVGDocument& document, std::string_view selector) {
  std::optional<SVGElement> element = document.querySelector(selector);
  UTILS_RELEASE_ASSERT_MSG(element.has_value(), "test document is missing the queried element");
  return element->cast<ElementT>();
}

RendererBitmap Draw(SVGDocument& document) {
  Renderer renderer;
  renderer.draw(document);
  return renderer.takeSnapshot();
}

void ExpectSame(const RendererBitmap& actual, const RendererBitmap& expected,
                std::string_view label) {
  editor::tests::CompareBitmapToBitmap(actual, expected, std::string(label),
                                       editor::tests::PixelmatchIdentityParams());
}

/// Guards a comparison against passing because the view changes nothing. A view with another aspect
/// ratio also changes the size of the canvas.
void ExpectDifferent(const RendererBitmap& actual, const RendererBitmap& expected,
                     std::string_view label) {
  if (actual.dimensions != expected.dimensions) {
    return;
  }
  auto anyDifference = editor::tests::PixelmatchIdentityParams();
  anyDifference.maxMismatchedPixels = std::numeric_limits<int>::max();
  int changedPixels = 0;
  editor::tests::CompareBitmapToBitmap(actual, expected, std::string(label), anyDifference,
                                       &changedPixels);
  EXPECT_GT(changedPixels, 0) << label;
}

/// Draws a 32x32 document holding \p content, with \p spriteFile served as `sprites.svg`.
RendererBitmap DrawHost(std::string_view content, const std::string& spriteFile) {
  SVGDocument document =
      Parse("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"32\" height=\"32\">" +
                std::string(content) + "</svg>",
            {{"sprites.svg", spriteFile}});
  return Draw(document);
}

/// All views refer to string literals.
struct ViewCase {
  std::string_view id;              //!< ID of the view.
  std::string_view label;           //!< Label for the comparison outputs.
  std::string_view rootAttributes;  //!< Root attributes that display the same content.
};

constexpr ViewCase kViews[] = {
    {"left", "left", "viewBox=\"0 0 16 16\""},
    {"right", "right", "viewBox=\"16 0 16 16\""},
    // Only the attributes that the view specifies replace those of the root.
    {"stretched", "stretched", "viewBox=\"0 0 32 16\" preserveAspectRatio=\"none\""},
    {"stretchedRight", "stretched_right", "viewBox=\"16 0 8 16\" preserveAspectRatio=\"none\""},
    {"a b", "space_in_id", "viewBox=\"8 0 16 16\""},
};

TEST(ViewFragmentTests, CurrentViewReplacesRootAttributes) {
  for (const ViewCase& test : kViews) {
    SCOPED_TRACE(test.id);
    SVGDocument document = ParseSprites(kRootAttributes);
    const RendererBitmap before = Draw(document);
    document.setCurrentView(test.id);
    EXPECT_EQ(document.currentView(), test.id);
    const RendererBitmap viewed = Draw(document);

    SVGDocument expected = ParseSprites(test.rootAttributes);
    ExpectSame(viewed, Draw(expected), "view_document_" + std::string(test.label));
    ExpectDifferent(viewed, before, "view_document_changes_" + std::string(test.label));

    document.clearCurrentView();
    EXPECT_EQ(document.currentView(), "");
    ExpectSame(Draw(document), before, "view_document_cleared_" + std::string(test.label));
  }
}

/// The root's `preserveAspectRatio` stays in effect for a view that does not specify one.
TEST(ViewFragmentTests, ViewKeepsUnspecifiedRootAttributes) {
  SVGDocument document = ParseSprites("viewBox=\"0 0 32 16\" preserveAspectRatio=\"none\"");
  document.setCurrentView("wide");
  SVGDocument expected = ParseSprites("viewBox=\"0 0 32 8\" preserveAspectRatio=\"none\"");
  ExpectSame(Draw(document), Draw(expected), "view_keeps_root_aspect_ratio");
}

TEST(ViewFragmentTests, OtherIdsShowTheWholeDocument) {
  for (const std::string_view id : {"missing", "disc", "empty", "#left"}) {
    SCOPED_TRACE(id);
    SVGDocument document = ParseSprites(kRootAttributes);
    const RendererBitmap before = Draw(document);
    document.setCurrentView(id);
    ExpectSame(Draw(document), before, "view_not_a_view");
  }
}

/// The first of several elements with the ID is the view, and the next one once that is gone.
TEST(ViewFragmentTests, DuplicateIds) {
  SVGDocument document = ParseSprites(kRootAttributes);
  Get<SVGViewElement>(document, "#right").setId("left");
  document.setCurrentView("left");
  SVGDocument expected = ParseSprites("viewBox=\"0 0 16 16\"");
  ExpectSame(Draw(document), Draw(expected), "view_duplicate_id");

  std::optional<SVGViewElement> first = Get<SVGViewElement>(document, "#left");
  first->remove();
  SVGDocument expectedNext = ParseSprites("viewBox=\"16 0 16 16\"");
  const RendererBitmap next = Draw(expectedNext);
  ExpectSame(Draw(document), next, "view_duplicate_id_removed");
  first.reset();
  ExpectSame(Draw(document), next, "view_duplicate_id_collected");
}

/// The first view with the ID is displayed again once it is back in the document.
TEST(ViewFragmentTests, DuplicateIdsAfterReattaching) {
  SVGDocument document = ParseSprites(kRootAttributes);
  Get<SVGViewElement>(document, "#right").setId("left");
  document.setCurrentView("left");
  SVGViewElement first = Get<SVGViewElement>(document, "#left");
  first.remove();
  document.svgElement().insertBefore(first, document.svgElement().firstChild());
  SVGDocument expected = ParseSprites("viewBox=\"0 0 16 16\"");
  ExpectSame(Draw(document), Draw(expected), "view_duplicate_id_reattached");
}

/// A removed view that the caller still holds does not keep its ID from a new one.
TEST(ViewFragmentTests, NewViewWhileTheRemovedOneIsHeld) {
  SVGDocument document = ParseSprites(kRootAttributes);
  document.setCurrentView("left");
  SVGViewElement removed = Get<SVGViewElement>(document, "#left");
  removed.remove();
  SVGViewElement view = SVGViewElement::Create(document);
  view.setId("left");
  view.setViewBox(Box2d({16, 0}, {32, 16}));
  document.svgElement().appendChild(view);
  SVGDocument expected = ParseSprites("viewBox=\"16 0 16 16\"");
  ExpectSame(Draw(document), Draw(expected), "view_new_while_held");
}

TEST(ViewFragmentTests, CoordinateQueriesFollowTheView) {
  SVGDocument document = ParseSprites(kRootAttributes);
  document.setCurrentView("right");

  // The 16x16 view fills the 32x32 canvas.
  const Transform2d canvasFromDocument =
      Transform2d::Translate(Vector2d(-16, 0)) * Transform2d::Scale(2.0);
  EXPECT_THAT(document.canvasFromDocumentTransform(), TransformEq(canvasFromDocument));
  EXPECT_THAT(Get<SVGGraphicsElement>(document, "#box").getScreenCTM(),
              Optional(TransformEq(canvasFromDocument)));
  EXPECT_THAT(document.svgElement().viewBox(), Optional(Eq(Box2d({0, 0}, {32, 16}))));
}

/// Every edit that changes what the ID resolves to, or what the view specifies, reaches the next
/// frame of a document that was already drawn.
TEST(ViewFragmentTests, EditsReachTheNextFrame) {
  /// All views refer to string literals.
  struct Edit {
    std::string_view label;
    std::function<void(SVGDocument&)> apply;
    std::string_view rootAttributes;
  };
  const Edit edits[] = {
      {"view_box_attribute",
       [](SVGDocument& document) {
         Get<SVGViewElement>(document, "#left").setAttribute("viewBox", "4 4 8 8");
       },
       "viewBox=\"4 4 8 8\""},
      {"view_box_setter",
       [](SVGDocument& document) {
         Get<SVGViewElement>(document, "#left").setViewBox(Box2d({4, 4}, {12, 12}));
       },
       "viewBox=\"4 4 8 8\""},
      {"view_box_removed",
       [](SVGDocument& document) {
         Get<SVGViewElement>(document, "#left").removeAttribute("viewBox");
       },
       kRootAttributes},
      {"aspect_ratio",
       [](SVGDocument& document) {
         SVGViewElement view = Get<SVGViewElement>(document, "#left");
         view.setViewBox(Box2d({0, 0}, {32, 8}));
         view.setPreserveAspectRatio(PreserveAspectRatio::None());
       },
       "viewBox=\"0 0 32 8\" preserveAspectRatio=\"none\""},
      {"renamed",
       [](SVGDocument& document) { Get<SVGViewElement>(document, "#left").setId("other"); },
       kRootAttributes},
      {"removed", [](SVGDocument& document) { Get<SVGViewElement>(document, "#left").remove(); },
       kRootAttributes},
      {"replaced_by_rename",
       [](SVGDocument& document) {
         Get<SVGViewElement>(document, "#left").remove();
         Get<SVGViewElement>(document, "#right").setAttribute("id", "left");
       },
       "viewBox=\"16 0 16 16\""},
      {"inserted",
       [](SVGDocument& document) {
         Get<SVGViewElement>(document, "#left").remove();
         SVGViewElement view = SVGViewElement::Create(document);
         view.setId("left");
         view.setViewBox(Box2d({16, 0}, {32, 16}));
         document.svgElement().appendChild(view);
       },
       "viewBox=\"16 0 16 16\""},
      {"replaced",
       [](SVGDocument& document) {
         SVGViewElement view = SVGViewElement::Create(document);
         view.setId("left");
         view.setViewBox(Box2d({16, 0}, {32, 16}));
         document.svgElement().replaceChild(view, Get<SVGViewElement>(document, "#left"));
       },
       "viewBox=\"16 0 16 16\""},
      {"duplicate_after_rename",
       [](SVGDocument& document) {
         Get<SVGViewElement>(document, "#right").setId("left");
         Get<SVGViewElement>(document, "#left").setId("other");
       },
       "viewBox=\"16 0 16 16\""},
  };

  for (const Edit& edit : edits) {
    SCOPED_TRACE(edit.label);
    SVGDocument document = ParseSprites(kRootAttributes);
    document.setCurrentView("left");
    Renderer renderer;
    renderer.draw(document);
    const RendererBitmap before = renderer.takeSnapshot();

    edit.apply(document);
    renderer.draw(document);
    const RendererBitmap after = renderer.takeSnapshot();

    SVGDocument expected = ParseSprites(edit.rootAttributes);
    ExpectSame(after, Draw(expected), "view_edit_" + std::string(edit.label));
    ExpectDifferent(after, before, "view_edit_changes_" + std::string(edit.label));
  }
}

/// A frame composited from cached layers follows the view like a full render.
TEST(ViewFragmentTests, CompositedFramesFollowTheView) {
  const auto parseFiltered = [](std::string_view rootAttributes) {
    SVGDocument document = ParseSprites(rootAttributes);
    Get<SVGGraphicsElement>(document, "#disc").setAttribute("filter", "blur(0.5px)");
    return document;
  };
  SVGDocument document = parseFiltered(kRootAttributes);
  Renderer renderer;
  compositor::CompositorController compositor(document, renderer);
  // A filtered layer is retained between frames, unlike simple shapes, which are always redrawn.
  const Entity disc = Get<SVGGraphicsElement>(document, "#disc").entityHandle().entity();
  const auto renderFrame = [&]() {
    compositor.renderFrame(RenderViewport{.size = Vector2d(document.canvasSize())});
  };
  renderFrame();
  compositor.promoteEntity(disc);
  renderFrame();
  ASSERT_THAT(compositor::FallbackReasonToString(compositor.fallbackReasonsOf(disc)),
              HasSubstr("Filter"));

  const auto expectFrame = [&](std::string_view rootAttributes, std::string_view label) {
    renderFrame();
    SVGDocument expected = parseFiltered(rootAttributes);
    ExpectSame(renderer.takeSnapshot(), Draw(expected), label);
  };
  document.setCurrentView("left");
  expectFrame("viewBox=\"0 0 16 16\"", "view_composited");
  Get<SVGViewElement>(document, "#left").setViewBox(Box2d({2, 2}, {12, 12}));
  expectFrame("viewBox=\"2 2 10 10\"", "view_composited_edit");
  Get<SVGViewElement>(document, "#left").setId("other");
  expectFrame(kRootAttributes, "view_composited_renamed");
  Get<SVGViewElement>(document, "#right").setId("left");
  expectFrame("viewBox=\"16 0 16 16\"", "view_composited_other_renamed");
  document.clearCurrentView();
  expectFrame(kRootAttributes, "view_composited_cleared");
}

TEST(ViewFragmentTests, AnimatedViewReachesTheFrame) {
  const auto source = [](std::string_view rootAttributes) {
    return "<svg xmlns=\"http://www.w3.org/2000/svg\" " + std::string(rootAttributes) +
           "><view id=\"v\" viewBox=\"0 0 16 16\"><animate attributeName=\"viewBox\" "
           "from=\"0 0 16 16\" to=\"16 0 16 16\" dur=\"2s\"/></view>"
           "<rect x=\"10\" y=\"4\" width=\"9\" height=\"7\" fill=\"blue\"/></svg>";
  };
  SVGDocument document = Parse(source("viewBox=\"0 0 32 16\""));
  document.setCanvasSize(32, 32);
  document.setCurrentView("v");
  Renderer renderer;
  renderer.draw(document);
  document.setTime(1.0);
  renderer.draw(document);

  SVGDocument expected = Parse(source("viewBox=\"8 0 16 16\""));
  expected.setCanvasSize(32, 32);
  ExpectSame(renderer.takeSnapshot(), Draw(expected), "view_animated");
}

/// The viewBox of a view hides an animation of the root's viewBox, which continues without a view
/// and in a view that has no viewBox.
TEST(ViewFragmentTests, ViewsOverAnAnimatedRootViewBox) {
  const auto source = [](std::string_view rootAttributes, std::string_view animation) {
    return "<svg xmlns=\"http://www.w3.org/2000/svg\" " + std::string(rootAttributes) + ">" +
           std::string(animation) +
           "<view id=\"v\" viewBox=\"0 0 24 12\"/><view id=\"par\" preserveAspectRatio=\"none\"/>"
           "<rect x=\"10\" y=\"4\" width=\"9\" height=\"7\" fill=\"blue\"/></svg>";
  };
  SVGDocument document = Parse(source("viewBox=\"0 0 32 16\"",
                                      "<animate attributeName=\"viewBox\" from=\"0 0 32 16\" "
                                      "to=\"16 0 32 16\" dur=\"4s\"/>"));
  document.setCanvasSize(32, 32);
  Renderer renderer;
  const auto expectFrame = [&](std::string_view rootAttributes, std::string_view label) {
    renderer.draw(document);
    SVGDocument expected = Parse(source(rootAttributes, ""));
    expected.setCanvasSize(32, 32);
    ExpectSame(renderer.takeSnapshot(), Draw(expected), label);
  };

  document.setTime(1.0);
  document.setCurrentView("v");
  expectFrame("viewBox=\"0 0 24 12\"", "view_over_animated_root");
  document.setTime(2.0);
  expectFrame("viewBox=\"0 0 24 12\"", "view_over_animated_root_later");
  document.setCurrentView("par");
  expectFrame("viewBox=\"8 0 32 16\" preserveAspectRatio=\"none\"", "view_without_viewbox");
  document.setTime(3.0);
  expectFrame("viewBox=\"12 0 32 16\" preserveAspectRatio=\"none\"", "view_without_viewbox_later");
  document.clearCurrentView();
  expectFrame("viewBox=\"12 0 32 16\"", "view_over_animated_root_cleared");
}

/// Content for \ref AspectRatioFile, not square, so that every `preserveAspectRatio` differs.
constexpr std::string_view kAspectRatioContent =
    "<rect x=\"10\" y=\"4\" width=\"9\" height=\"7\" fill=\"blue\"/>";

/// A 32x32 file that shows a 32x16 area, with \p aspectRatio on the root and \p view in it.
std::string AspectRatioFile(std::string_view aspectRatio, std::string_view view = "") {
  return "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"32\" height=\"32\" "
         "viewBox=\"0 0 32 16\" preserveAspectRatio=\"" +
         std::string(aspectRatio) + "\">" + std::string(view) + std::string(kAspectRatioContent) +
         "</svg>";
}

void ExpectShowsAspectRatio(const RendererBitmap& actual, std::string_view aspectRatio,
                            std::string_view label) {
  SVGDocument expected = Parse(AspectRatioFile(aspectRatio));
  ExpectSame(actual, Draw(expected), label);
}

/// A view overrides the root with any value that it specifies, also with the initial one, and stops
/// when the attribute is removed.
TEST(ViewFragmentTests, InitialAspectRatioOverridesTheRoot) {
  /// All views refer to string literals.
  struct Case {
    std::string_view label;
    std::string_view view;
    std::function<void(SVGViewElement&)> specify;
  };
  const Case cases[] = {
      {"attribute", "<view id=\"v\" preserveAspectRatio=\"xMidYMid meet\"/>", {}},
      // The initial value replaces one that does not parse.
      {"empty_attribute", "<view id=\"v\" preserveAspectRatio=\"\"/>", {}},
      {"invalid_attribute", "<view id=\"v\" preserveAspectRatio=\"sideways\"/>", {}},
      {"set_attribute", "<view id=\"v\"/>",
       [](SVGViewElement& view) { view.setAttribute("preserveAspectRatio", "xMidYMid meet"); }},
      {"typed_setter", "<view id=\"v\"/>",
       [](SVGViewElement& view) { view.setPreserveAspectRatio(PreserveAspectRatio::Default()); }},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.label);
    const std::string label = "view_initial_aspect_ratio_" + std::string(test.label);
    SVGDocument document = Parse(AspectRatioFile("none", test.view));
    document.setCurrentView("v");
    SVGViewElement view = Get<SVGViewElement>(document, "#v");
    Renderer renderer;
    if (test.specify) {
      renderer.draw(document);
      ExpectShowsAspectRatio(renderer.takeSnapshot(), "none", label + "_before");
      test.specify(view);
    }
    renderer.draw(document);
    ExpectShowsAspectRatio(renderer.takeSnapshot(), "xMidYMid meet", label);

    view.setAttribute("preserveAspectRatio", "xMidYMid meet");
    view.removeAttribute("preserveAspectRatio");
    renderer.draw(document);
    ExpectShowsAspectRatio(renderer.takeSnapshot(), "none", label + "_removed");
  }
}

/// While an animation of the view runs, its value overrides the root, also if it is the initial
/// one. Afterwards the view's own value applies again, or the root's if it has none.
TEST(ViewFragmentTests, AnimatedAspectRatioOverridesTheRoot) {
  /// All views refer to string literals.
  struct Case {
    std::string_view label;
    std::string_view viewAttributes;
    std::string_view animated;
    std::string_view otherwise;  //!< Value before and after the animation.
  };
  const Case cases[] = {
      {"initial", "", "xMidYMid meet", "none"},
      {"other", "", "xMinYMin meet", "none"},
      {"over_attribute", "preserveAspectRatio=\"xMidYMid meet\"", "xMinYMin meet", "xMidYMid meet"},
      {"initial_over_attribute", "preserveAspectRatio=\"xMinYMin meet\"", "xMidYMid meet",
       "xMinYMin meet"},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.label);
    SVGDocument document = Parse(AspectRatioFile(
        "none", "<view id=\"v\" " + std::string(test.viewAttributes) +
                    "><set attributeName=\"preserveAspectRatio\" to=\"" +
                    std::string(test.animated) + "\" begin=\"1s\" dur=\"2s\"/></view>"));
    document.setCurrentView("v");
    Renderer renderer;
    const auto expectAt = [&](double time, std::string_view aspectRatio, std::string_view when) {
      document.setTime(time);
      renderer.draw(document);
      ExpectShowsAspectRatio(
          renderer.takeSnapshot(), aspectRatio,
          "view_animated_aspect_ratio_" + std::string(test.label) + "_" + std::string(when));
    };
    expectAt(0.0, test.otherwise, "before");
    expectAt(2.0, test.animated, "during");
    expectAt(4.0, test.otherwise, "after");
  }
}

/// The root's viewBox applies before and after an animation gives the view one.
TEST(ViewFragmentTests, AnimatedViewBoxEnds) {
  SVGDocument document =
      Parse("<svg xmlns=\"http://www.w3.org/2000/svg\" " + std::string(kRootAttributes) +
            "><view id=\"animated\"><set attributeName=\"viewBox\" to=\"16 0 16 16\" begin=\"1s\" "
            "dur=\"2s\"/></view>" +
            std::string(kSpriteContent) + "</svg>");
  document.setCanvasSize(32, 32);
  document.setCurrentView("animated");
  Renderer renderer;
  const auto expectAt = [&](double time, std::string_view rootAttributes, std::string_view label) {
    document.setTime(time);
    renderer.draw(document);
    SVGDocument expected = ParseSprites(rootAttributes);
    ExpectSame(renderer.takeSnapshot(), Draw(expected), label);
  };
  expectAt(0.0, kRootAttributes, "view_animated_view_box_before");
  expectAt(2.0, "viewBox=\"16 0 16 16\"", "view_animated_view_box_during");
  expectAt(4.0, kRootAttributes, "view_animated_view_box_after");
}

/// The view of an image file overrides that file's root with the initial aspect ratio too.
TEST(ViewFragmentTests, ImageFragmentWithInitialAspectRatio) {
  const std::string whole = "<image width=\"32\" height=\"32\" href=\"sprites.svg\"/>";
  const std::string viewed = "<image width=\"32\" height=\"32\" href=\"sprites.svg#v\"/>";
  const RendererBitmap stretched = DrawHost(whole, AspectRatioFile("none"));
  const RendererBitmap fitted = DrawHost(whole, AspectRatioFile("xMidYMid meet"));
  ExpectDifferent(fitted, stretched, "view_image_initial_aspect_ratio_changes");

  ExpectSame(DrawHost(viewed, AspectRatioFile("none", "<view id=\"v\"/>")), stretched,
             "view_image_unspecified_aspect_ratio");
  const std::string_view attribute = "<view id=\"v\" preserveAspectRatio=\"xMidYMid meet\"/>";
  ExpectSame(DrawHost(viewed, AspectRatioFile("none", attribute)), fitted,
             "view_image_initial_aspect_ratio");
  const std::string_view animated =
      "<view id=\"v\"><set attributeName=\"preserveAspectRatio\" to=\"xMidYMid meet\" "
      "begin=\"0s\"/></view>";
  // Image files do not animate, so this view specifies nothing.
  ExpectSame(DrawHost(viewed, AspectRatioFile("none", animated)), stretched,
             "view_image_animated_aspect_ratio");
}

TEST(ViewFragmentTests, ImageFragmentShowsTheView) {
  const std::string whole = "<image width=\"32\" height=\"32\" href=\"sprites.svg\"/>";
  const RendererBitmap wholeFile = DrawHost(whole, SpriteFile(kRootAttributes));
  for (const ViewCase& test : kViews) {
    SCOPED_TRACE(test.id);
    const std::string fragment = test.id == "a b" ? "a%20b" : std::string(test.id);
    const RendererBitmap viewed =
        DrawHost("<image width=\"32\" height=\"32\" href=\"sprites.svg#" + fragment + "\"/>",
                 SpriteFile(kRootAttributes));
    ExpectSame(viewed, DrawHost(whole, SpriteFile(test.rootAttributes)),
               "view_image_" + std::string(test.label));
    // The file has no size, so its canvas has the shape of its viewBox and nothing is stretched.
    if (test.id != "stretched") {
      ExpectDifferent(viewed, wholeFile, "view_image_changes_" + std::string(test.label));
    }
  }
}

TEST(ViewFragmentTests, ImageFragmentThatNamesNoViewShowsTheWholeFile) {
  const RendererBitmap whole = DrawHost("<image width=\"32\" height=\"32\" href=\"sprites.svg\"/>",
                                        SpriteFile(kRootAttributes));
  for (const std::string_view fragment : {"", "missing", "disc", "empty", "%00", "%FF"}) {
    SCOPED_TRACE(fragment);
    ExpectSame(DrawHost("<image width=\"32\" height=\"32\" href=\"sprites.svg#" +
                            std::string(fragment) + "\"/>",
                        SpriteFile(kRootAttributes)),
               whole, "view_image_no_view");
  }
}

/// One file can be shown whole and through several views at the same time.
TEST(ViewFragmentTests, ImagesOfOneFileKeepTheirOwnViews) {
  const RendererBitmap actual = DrawHost(R"(<image width="16" height="16" href="sprites.svg#left"/>
                  <image x="16" width="16" height="16" href="sprites.svg"/>
                  <image y="16" width="16" height="16" href="sprites.svg#right"/>
                  <image x="16" y="16" width="16" height="16" href="sprites.svg#left"/>)",
                                         SpriteFile(kRootAttributes));

  SVGDocument expected = Parse(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
           <image width="16" height="16" href="left.svg"/>
           <image x="16" width="16" height="16" href="whole.svg"/>
           <image y="16" width="16" height="16" href="right.svg"/>
           <image x="16" y="16" width="16" height="16" href="left.svg"/>
         </svg>)",
      {{"left.svg", SpriteFile("viewBox=\"0 0 16 16\"")},
       {"right.svg", SpriteFile("viewBox=\"16 0 16 16\"")},
       {"whole.svg", SpriteFile(kRootAttributes)}});
  ExpectSame(actual, Draw(expected), "view_images_together");
}

/// The view's viewBox gives the image its aspect ratio, unless the file has its own size.
TEST(ViewFragmentTests, ImageTakesItsNaturalSizeFromTheView) {
  const auto draw = [](std::string_view size, std::string_view fragment,
                       std::string_view rootAttributes) {
    // An image with neither size is 300 wide, so scale it to fit the canvas.
    const std::string transform = size.empty() ? "transform=\"scale(0.1)\" " : "";
    return DrawHost("<image " + transform + std::string(size) + " href=\"sprites.svg" +
                        std::string(fragment) + "\"/>",
                    SpriteFile(rootAttributes));
  };
  for (const std::string_view size : {"", "width=\"32\"", "height=\"8\""}) {
    SCOPED_TRACE(size);
    const RendererBitmap viewed = draw(size, "#wide", kRootAttributes);
    ExpectSame(viewed, draw(size, "", "viewBox=\"0 0 32 8\""), "view_natural_size");
    ExpectDifferent(viewed, draw(size, "", kRootAttributes), "view_natural_size_changes");
  }

  ExpectSame(draw("", "#left", "width=\"30\" height=\"10\" viewBox=\"0 0 32 16\""),
             draw("", "", "width=\"30\" height=\"10\" viewBox=\"0 0 16 16\""),
             "view_natural_size_of_sized_file");
}

TEST(ViewFragmentTests, FeImageFragmentShowsTheView) {
  const auto content = [](std::string_view fragment) {
    return "<filter id=\"f\" x=\"0\" y=\"0\" width=\"1\" height=\"1\"><feImage href=\"sprites.svg" +
           std::string(fragment) +
           "\"/></filter><rect width=\"32\" height=\"32\" filter=\"url(#f)\"/>";
  };
  const RendererBitmap viewed = DrawHost(content("#right"), SpriteFile(kRootAttributes));
  ExpectSame(viewed, DrawHost(content(""), SpriteFile("viewBox=\"16 0 16 16\"")), "view_fe_image");
  ExpectDifferent(viewed, DrawHost(content(""), SpriteFile(kRootAttributes)),
                  "view_fe_image_changes");
}

/// `<use>` references an element, so a view shown by an image of the same file does not affect it,
/// and its fragment is still compared without decoding.
TEST(ViewFragmentTests, ExternalUseIsUnchanged) {
  const std::string use = R"(<use href="sprites.svg#box"/><use href="sprites.svg#b%6Fx" y="16"/>)";
  const std::string image = R"(<image x="16" y="16" width="16" height="16" )";
  const RendererBitmap actual =
      DrawHost(image + "href=\"sprites.svg#right\"/>" + use, SpriteFile(kRootAttributes));
  const RendererBitmap expected =
      DrawHost(image + "href=\"sprites.svg#right\"/><use href=\"sprites.svg#box\"/>",
               SpriteFile(kRootAttributes));
  ExpectSame(actual, expected, "view_external_use");
  ExpectDifferent(actual,
                  DrawHost(image + "href=\"sprites.svg#right\"/>", SpriteFile(kRootAttributes)),
                  "view_external_use_draws");
}

/// Paint servers in other files are not supported, so the fallback paint applies. The fragment of a
/// paint is never taken for a view.
TEST(ViewFragmentTests, ExternalPaintServerIsUnchanged) {
  const auto content = [](std::string_view fill) {
    return "<image width=\"16\" height=\"16\" href=\"sprites.svg#right\"/><rect y=\"16\" "
           "width=\"16\" height=\"16\" fill=\"" +
           std::string(fill) + "\"/>";
  };
  ExpectSame(DrawHost(content("url(sprites.svg#right) green"), SpriteFile(kRootAttributes)),
             DrawHost(content("green"), SpriteFile(kRootAttributes)), "view_external_paint");
}

}  // namespace
}  // namespace donner::svg
