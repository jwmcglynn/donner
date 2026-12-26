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
#include "donner/base/encoding/Base64.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGSVGElement.h"
#include "donner/svg/SVGViewElement.h"
#include "donner/svg/compositor/CompositorController.h"
#include "donner/svg/core/PreserveAspectRatio.h"
#include "donner/svg/graph/Reference.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/resources/ResourceLoaderInterface.h"

using testing::Eq;
using testing::Gt;
using testing::HasSubstr;
using testing::Optional;

namespace donner::svg {
namespace {

using editor::tests::BitmapGoldenCompareParams;
using editor::tests::CompareBitmapToBitmap;
using editor::tests::PixelmatchIdentityParams;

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

/// Compares \p actual against a transparent bitmap of the same non-empty dimensions.
void ExpectBlankBitmap(const RendererBitmap& actual, std::string_view label) {
  ASSERT_GT(actual.dimensions.x, 0);
  ASSERT_GT(actual.dimensions.y, 0);
  RendererBitmap blank;
  blank.dimensions = actual.dimensions;
  blank.rowBytes = static_cast<size_t>(actual.dimensions.x) * 4u;
  blank.pixels.assign(blank.rowBytes * static_cast<size_t>(actual.dimensions.y), 0u);
  CompareBitmapToBitmap(actual, blank, label, PixelmatchIdentityParams());
}

/// Accepts any number of changed pixels, for tests that check that a view changes the image at all.
constexpr BitmapGoldenCompareParams kCountChangedPixels{
    .threshold = 0.0f,
    .maxMismatchedPixels = std::numeric_limits<int>::max(),
    .includeAntiAliasing = true,
};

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
    const std::string label(test.label);
    SVGDocument document = ParseSprites(kRootAttributes);
    const RendererBitmap before = Draw(document);
    document.setCurrentView(test.id);
    EXPECT_EQ(document.currentView(), test.id);
    const RendererBitmap viewed = Draw(document);

    SVGDocument expected = ParseSprites(test.rootAttributes);
    CompareBitmapToBitmap(viewed, Draw(expected), "view_document_" + label,
                          PixelmatchIdentityParams());
    // The root's viewBox is half as high as the canvas. Each view fills the canvas.
    EXPECT_THAT(before.dimensions, Eq(Vector2i(32, 16)));
    EXPECT_THAT(viewed.dimensions, Eq(Vector2i(32, 32)));

    document.clearCurrentView();
    EXPECT_EQ(document.currentView(), "");
    CompareBitmapToBitmap(Draw(document), before, "view_document_cleared_" + label,
                          PixelmatchIdentityParams());
  }
}

/// The root's `preserveAspectRatio` stays in effect for a view that does not specify one.
TEST(ViewFragmentTests, ViewKeepsUnspecifiedRootAttributes) {
  SVGDocument document = ParseSprites("viewBox=\"0 0 32 16\" preserveAspectRatio=\"none\"");
  document.setCurrentView("wide");
  SVGDocument expected = ParseSprites("viewBox=\"0 0 32 8\" preserveAspectRatio=\"none\"");
  CompareBitmapToBitmap(Draw(document), Draw(expected), "view_keeps_root_aspect_ratio",
                        PixelmatchIdentityParams());
}

/// A zero-size viewBox disables rendering whether the view or the root has it. The usable viewBox
/// of a view replaces a zero-size one of the root, and an invalid one of a view is ignored.
TEST(ViewFragmentTests, ZeroSizeViewBoxOfTheViewDrawsNothing) {
  // A root with a size of its own does not take it from the viewBox.
  for (const std::string& rootSize : {std::string(), std::string("width=\"32\" height=\"32\" ")}) {
    SCOPED_TRACE(rootSize);
    const std::string label = rootSize.empty() ? "" : "_sized_root";
    SVGDocument leftDocument = ParseSprites(rootSize + "viewBox=\"0 0 16 16\"");
    const RendererBitmap left = Draw(leftDocument);
    SVGDocument wholeDocument = ParseSprites(rootSize + std::string(kRootAttributes));
    const RendererBitmap whole = Draw(wholeDocument);

    SVGDocument document = ParseSprites(rootSize + std::string(kRootAttributes));
    document.setCurrentView("left");
    SVGViewElement view = Get<SVGViewElement>(document, "#left");
    for (const std::string_view viewBox : {"0 0 0 16", "0 0 16 0", "0 0 0 0"}) {
      SCOPED_TRACE(viewBox);
      view.setAttribute("viewBox", viewBox);
      ExpectBlankBitmap(Draw(document), "view_zero_size" + label);
      view.setAttribute("viewBox", "0 0 16 16");
      CompareBitmapToBitmap(Draw(document), left, "view_after_zero_size" + label,
                            PixelmatchIdentityParams());
    }

    for (const std::string_view viewBox : {"0 0 -16 16", "0 0 16", "none"}) {
      SCOPED_TRACE(viewBox);
      view.setAttribute("viewBox", viewBox);
      CompareBitmapToBitmap(Draw(document), whole, "view_invalid_view_box" + label,
                            PixelmatchIdentityParams());
    }

    SVGDocument emptyRoot = ParseSprites(rootSize + "viewBox=\"0 0 0 16\"");
    ExpectBlankBitmap(Draw(emptyRoot), "view_zero_size_root" + label);
    emptyRoot.setCurrentView("left");
    CompareBitmapToBitmap(Draw(emptyRoot), left, "view_over_zero_size_root" + label,
                          PixelmatchIdentityParams());
  }
}

TEST(ViewFragmentTests, ImageOfAViewWithZeroSizeViewBoxDrawsNothing) {
  const std::string file =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"32\" height=\"32\" viewBox=\"0 0 32 16\">"
      "<view id=\"zero\" viewBox=\"0 0 0 16\"/><rect width=\"32\" height=\"16\"/></svg>";
  const std::string image = "<image width=\"32\" height=\"32\" href=\"sprites.svg";
  CompareBitmapToBitmap(DrawHost(image + "\"/>", file),
                        DrawHost("<rect y=\"8\" width=\"32\" height=\"16\"/>", file),
                        "view_image_before_zero_size", PixelmatchIdentityParams());
  ExpectBlankBitmap(DrawHost(image + "#zero\"/>", file), "view_image_zero_size");
}

TEST(ViewFragmentTests, OtherIdsShowTheWholeDocument) {
  for (const std::string_view id : {"missing", "disc", "empty", "#left"}) {
    SCOPED_TRACE(id);
    SVGDocument document = ParseSprites(kRootAttributes);
    const RendererBitmap before = Draw(document);
    document.setCurrentView(id);
    CompareBitmapToBitmap(Draw(document), before, "view_not_a_view_" + std::string(id),
                          PixelmatchIdentityParams());
  }
}

/// The first of several elements with the ID is the view, and the next one once that is gone.
TEST(ViewFragmentTests, DuplicateIds) {
  SVGDocument document = ParseSprites(kRootAttributes);
  Get<SVGViewElement>(document, "#right").setId("left");
  document.setCurrentView("left");
  SVGDocument expected = ParseSprites("viewBox=\"0 0 16 16\"");
  CompareBitmapToBitmap(Draw(document), Draw(expected), "view_duplicate_id",
                        PixelmatchIdentityParams());

  std::optional<SVGViewElement> first = Get<SVGViewElement>(document, "#left");
  first->remove();
  SVGDocument expectedNext = ParseSprites("viewBox=\"16 0 16 16\"");
  const RendererBitmap next = Draw(expectedNext);
  CompareBitmapToBitmap(Draw(document), next, "view_duplicate_id_removed",
                        PixelmatchIdentityParams());
  first.reset();
  CompareBitmapToBitmap(Draw(document), next, "view_duplicate_id_collected",
                        PixelmatchIdentityParams());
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
  CompareBitmapToBitmap(Draw(document), Draw(expected), "view_duplicate_id_reattached",
                        PixelmatchIdentityParams());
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
  CompareBitmapToBitmap(Draw(document), Draw(expected), "view_new_while_held",
                        PixelmatchIdentityParams());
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
    Vector2i size = Vector2i(32, 32);  //!< Size of the frame, 32x32 before the edit.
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
       kRootAttributes, Vector2i(32, 16)},
      {"aspect_ratio",
       [](SVGDocument& document) {
         SVGViewElement view = Get<SVGViewElement>(document, "#left");
         view.setViewBox(Box2d({0, 0}, {32, 8}));
         view.setPreserveAspectRatio(PreserveAspectRatio::None());
       },
       "viewBox=\"0 0 32 8\" preserveAspectRatio=\"none\""},
      {"renamed",
       [](SVGDocument& document) { Get<SVGViewElement>(document, "#left").setId("other"); },
       kRootAttributes, Vector2i(32, 16)},
      {"removed", [](SVGDocument& document) { Get<SVGViewElement>(document, "#left").remove(); },
       kRootAttributes, Vector2i(32, 16)},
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
    CompareBitmapToBitmap(after, Draw(expected), "view_edit_" + std::string(edit.label),
                          PixelmatchIdentityParams());
    EXPECT_THAT(before.dimensions, Eq(Vector2i(32, 32)));
    EXPECT_THAT(after.dimensions, Eq(edit.size));
    if (edit.size == before.dimensions) {
      int changedPixels = 0;
      CompareBitmapToBitmap(after, before, "view_edit_changes_" + std::string(edit.label),
                            kCountChangedPixels, &changedPixels);
      EXPECT_THAT(changedPixels, Gt(0));
    }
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

  /// All views refer to string literals.
  struct Step {
    std::string_view label;
    std::function<void()> apply;
    std::string_view rootAttributes;
  };
  const Step steps[] = {
      {"view_composited", [&]() { document.setCurrentView("left"); }, "viewBox=\"0 0 16 16\""},
      {"view_composited_edit",
       [&]() { Get<SVGViewElement>(document, "#left").setViewBox(Box2d({2, 2}, {12, 12})); },
       "viewBox=\"2 2 10 10\""},
      {"view_composited_renamed", [&]() { Get<SVGViewElement>(document, "#left").setId("other"); },
       kRootAttributes},
      {"view_composited_other_renamed",
       [&]() { Get<SVGViewElement>(document, "#right").setId("left"); }, "viewBox=\"16 0 16 16\""},
      {"view_composited_cleared", [&]() { document.clearCurrentView(); }, kRootAttributes},
  };
  for (const Step& step : steps) {
    SCOPED_TRACE(step.label);
    step.apply();
    renderFrame();
    SVGDocument expected = parseFiltered(step.rootAttributes);
    CompareBitmapToBitmap(renderer.takeSnapshot(), Draw(expected), step.label,
                          PixelmatchIdentityParams());
  }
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
  CompareBitmapToBitmap(renderer.takeSnapshot(), Draw(expected), "view_animated",
                        PixelmatchIdentityParams());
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
  /// All views refer to string literals.
  struct Step {
    std::string_view label;
    std::function<void()> apply;
    std::string_view rootAttributes;
  };
  const Step steps[] = {
      {"view_over_animated_root",
       [&]() {
         document.setTime(1.0);
         document.setCurrentView("v");
       },
       "viewBox=\"0 0 24 12\""},
      {"view_over_animated_root_later", [&]() { document.setTime(2.0); }, "viewBox=\"0 0 24 12\""},
      {"view_without_viewbox", [&]() { document.setCurrentView("par"); },
       "viewBox=\"8 0 32 16\" preserveAspectRatio=\"none\""},
      {"view_without_viewbox_later", [&]() { document.setTime(3.0); },
       "viewBox=\"12 0 32 16\" preserveAspectRatio=\"none\""},
      {"view_over_animated_root_cleared", [&]() { document.clearCurrentView(); },
       "viewBox=\"12 0 32 16\""},
  };
  for (const Step& step : steps) {
    SCOPED_TRACE(step.label);
    step.apply();
    renderer.draw(document);
    SVGDocument expected = Parse(source(step.rootAttributes, ""));
    expected.setCanvasSize(32, 32);
    CompareBitmapToBitmap(renderer.takeSnapshot(), Draw(expected), step.label,
                          PixelmatchIdentityParams());
  }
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

/// Draws an \ref AspectRatioFile without a view.
RendererBitmap DrawAspectRatio(std::string_view aspectRatio) {
  SVGDocument document = Parse(AspectRatioFile(aspectRatio));
  return Draw(document);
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
      CompareBitmapToBitmap(renderer.takeSnapshot(), DrawAspectRatio("none"), label + "_before",
                            PixelmatchIdentityParams());
      test.specify(view);
    }
    renderer.draw(document);
    CompareBitmapToBitmap(renderer.takeSnapshot(), DrawAspectRatio("xMidYMid meet"), label,
                          PixelmatchIdentityParams());

    view.setAttribute("preserveAspectRatio", "xMidYMid meet");
    view.removeAttribute("preserveAspectRatio");
    renderer.draw(document);
    CompareBitmapToBitmap(renderer.takeSnapshot(), DrawAspectRatio("none"), label + "_removed",
                          PixelmatchIdentityParams());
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
    /// All views refer to string literals.
    struct Frame {
      double time;
      std::string_view when;
      std::string_view aspectRatio;
    };
    const Frame frames[] = {
        {0.0, "before", test.otherwise},
        {2.0, "during", test.animated},
        {4.0, "after", test.otherwise},
    };
    for (const Frame& frame : frames) {
      document.setTime(frame.time);
      renderer.draw(document);
      CompareBitmapToBitmap(
          renderer.takeSnapshot(), DrawAspectRatio(frame.aspectRatio),
          "view_animated_aspect_ratio_" + std::string(test.label) + "_" + std::string(frame.when),
          PixelmatchIdentityParams());
    }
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
  /// All views refer to string literals.
  struct Frame {
    double time;
    std::string_view label;
    std::string_view rootAttributes;
  };
  const Frame frames[] = {
      {0.0, "view_animated_view_box_before", kRootAttributes},
      {2.0, "view_animated_view_box_during", "viewBox=\"16 0 16 16\""},
      {4.0, "view_animated_view_box_after", kRootAttributes},
  };
  for (const Frame& frame : frames) {
    document.setTime(frame.time);
    renderer.draw(document);
    SVGDocument expected = ParseSprites(frame.rootAttributes);
    CompareBitmapToBitmap(renderer.takeSnapshot(), Draw(expected), frame.label,
                          PixelmatchIdentityParams());
  }
}

/// The view of an image file overrides that file's root with the initial aspect ratio too.
TEST(ViewFragmentTests, ImageFragmentWithInitialAspectRatio) {
  const std::string whole = "<image width=\"32\" height=\"32\" href=\"sprites.svg\"/>";
  const std::string viewed = "<image width=\"32\" height=\"32\" href=\"sprites.svg#v\"/>";
  int changedPixels = 0;
  CompareBitmapToBitmap(
      DrawHost(whole, AspectRatioFile("xMidYMid meet")), DrawHost(whole, AspectRatioFile("none")),
      "view_image_initial_aspect_ratio_changes", kCountChangedPixels, &changedPixels);
  EXPECT_THAT(changedPixels, Gt(0));

  /// All views refer to string literals.
  struct Case {
    std::string_view label;
    std::string_view view;
    std::string_view aspectRatio;  //!< Value that the image shows. The root of the file has `none`.
  };
  const Case cases[] = {
      {"view_image_unspecified_aspect_ratio", "<view id=\"v\"/>", "none"},
      {"view_image_initial_aspect_ratio", "<view id=\"v\" preserveAspectRatio=\"xMidYMid meet\"/>",
       "xMidYMid meet"},
      // Image files do not animate, so this view specifies nothing.
      {"view_image_animated_aspect_ratio",
       "<view id=\"v\"><set attributeName=\"preserveAspectRatio\" to=\"xMidYMid meet\" "
       "begin=\"0s\"/></view>",
       "none"},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.label);
    CompareBitmapToBitmap(DrawHost(viewed, AspectRatioFile("none", test.view)),
                          DrawHost(whole, AspectRatioFile(test.aspectRatio)), test.label,
                          PixelmatchIdentityParams());
  }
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
    CompareBitmapToBitmap(viewed, DrawHost(whole, SpriteFile(test.rootAttributes)),
                          "view_image_" + std::string(test.label), PixelmatchIdentityParams());
    // The file has no size, so its canvas has the shape of its viewBox and nothing is stretched.
    if (test.id != "stretched") {
      int changedPixels = 0;
      CompareBitmapToBitmap(viewed, wholeFile, "view_image_changes_" + std::string(test.label),
                            kCountChangedPixels, &changedPixels);
      EXPECT_THAT(changedPixels, Gt(0));
    }
  }
}

TEST(ViewFragmentTests, ImageFragmentThatNamesNoViewShowsTheWholeFile) {
  const RendererBitmap whole = DrawHost("<image width=\"32\" height=\"32\" href=\"sprites.svg\"/>",
                                        SpriteFile(kRootAttributes));
  for (const std::string_view fragment : {"", "missing", "disc", "empty", "%00", "%FF"}) {
    SCOPED_TRACE(fragment);
    const RendererBitmap actual = DrawHost(
        "<image width=\"32\" height=\"32\" href=\"sprites.svg#" + std::string(fragment) + "\"/>",
        SpriteFile(kRootAttributes));
    CompareBitmapToBitmap(actual, whole, "view_image_no_view_" + std::string(fragment),
                          PixelmatchIdentityParams());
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
  CompareBitmapToBitmap(actual, Draw(expected), "view_images_together", PixelmatchIdentityParams());
}

/// Each image evaluates the file's media queries against its own size, also after it changes.
TEST(ViewFragmentTests, ViewsOfOneFileUseTheirOwnMediaViewports) {
  constexpr std::string_view kShapes =
      R"(<circle cx="8" cy="8" r="6"/><rect x="18" y="2" width="12" height="9"/>)";
  const std::string file = R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 32 16">
      <view id="left" viewBox="0 0 16 16"/><view id="right" viewBox="16 0 16 16"/>
      <style>circle, rect { fill: red }
        @media (width: 8px) { circle, rect { fill: green } }
        @media (width: 16px) { circle, rect { fill: blue } }</style>)" +
                           std::string(kShapes) + "</svg>";
  const auto expectedFile = [&](std::string_view viewBox, std::string_view fill) {
    return "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"" + std::string(viewBox) +
           "\" fill=\"" + std::string(fill) + "\">" + std::string(kShapes) + "</svg>";
  };

  const Files expectedFiles = {{"left8.svg", expectedFile("0 0 16 16", "green")},
                               {"left16.svg", expectedFile("0 0 16 16", "blue")},
                               {"right8.svg", expectedFile("16 0 16 16", "green")},
                               {"right16.svg", expectedFile("16 0 16 16", "blue")}};

  // The last image shares its view with the first one, at another size.
  SVGDocument document = Parse(R"(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
        <image id="a" width="16" height="16" href="file.svg#left"/>
        <image id="b" x="16" width="8" height="8" href="file.svg#right"/>
        <image y="16" width="8" height="8" href="file.svg#left"/></svg>)",
                               {{"file.svg", file}});
  SVGDocument expected = Parse(R"(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
        <image width="16" height="16" href="left16.svg"/>
        <image x="16" width="8" height="8" href="right8.svg"/>
        <image y="16" width="8" height="8" href="left8.svg"/></svg>)",
                               expectedFiles);
  CompareBitmapToBitmap(Draw(document), Draw(expected), "view_media_viewports",
                        PixelmatchIdentityParams());

  const auto setSize = [&](std::string_view selector, std::string_view size) {
    auto image = Get<SVGGraphicsElement>(document, selector);
    image.setAttribute("width", size);
    image.setAttribute("height", size);
  };
  setSize("#a", "8");
  setSize("#b", "16");
  SVGDocument expectedSwapped =
      Parse(R"(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
        <image width="8" height="8" href="left8.svg"/>
        <image x="16" width="16" height="16" href="right16.svg"/>
        <image y="16" width="8" height="8" href="left8.svg"/></svg>)",
            expectedFiles);
  CompareBitmapToBitmap(Draw(document), Draw(expectedSwapped), "view_media_viewports_swapped",
                        PixelmatchIdentityParams());
}

/// Percentages on a `<use>` refer to the viewBox of the current view, also inside a pattern.
TEST(ViewFragmentTests, PercentageSizedUseFollowsTheView) {
  /// All views refer to string literals.
  struct Case {
    std::string_view label;  //!< Label for the comparison outputs.
    std::string_view open;   //!< Markup before the `<use>`.
    std::string_view close;  //!< Markup after the `<use>`.
  };
  constexpr Case kCases[] = {
      {"plain", "", ""},
      {"pattern", R"svg(<pattern id="p" patternUnits="userSpaceOnUse" width="32" height="32">)svg",
       R"svg(</pattern><rect width="32" height="32" fill="url(#p)"/>)svg"},
  };
  for (const Case& testCase : kCases) {
    SCOPED_TRACE(testCase.label);
    const auto parse = [&](std::string_view viewBox, std::string_view useSize) {
      SVGDocument result =
          Parse("<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"" + std::string(viewBox) +
                R"svg("><view id="large" viewBox="0 0 32 32"/><view id="small" viewBox="8 8 16 16"/>
              <symbol id="s" viewBox="0 0 2 1" preserveAspectRatio="none">
                <rect width="1" height="1" fill="green"/>
                <rect x="1" width="1" height="1" fill="blue"/></symbol>)svg" +
                std::string(testCase.open) + "<use href=\"#s\" x=\"10\" y=\"10\" " +
                std::string(useSize) + "/>" + std::string(testCase.close) + "</svg>");
      result.setCanvasSize(32, 32);
      return result;
    };
    SVGDocument document = parse("0 0 64 64", R"(width="50%" height="25%")");
    SVGDocument large = parse("0 0 32 32", R"(width="16" height="8")");
    SVGDocument small = parse("8 8 16 16", R"(width="8" height="4")");
    const std::string label = "view_percentage_use_" + std::string(testCase.label);

    document.setCurrentView("large");
    CompareBitmapToBitmap(Draw(document), Draw(large), label + "_first",
                          PixelmatchIdentityParams());
    document.setCurrentView("small");
    CompareBitmapToBitmap(Draw(document), Draw(small), label + "_second",
                          PixelmatchIdentityParams());
    document.setCurrentView("large");
    CompareBitmapToBitmap(Draw(document), Draw(large), label + "_back", PixelmatchIdentityParams());
  }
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
  /// All views refer to string literals.
  struct Case {
    std::string_view label;
    std::string_view size;
  };
  const Case cases[] = {{"no_size", ""}, {"width", "width=\"32\""}, {"height", "height=\"8\""}};
  for (const Case& test : cases) {
    SCOPED_TRACE(test.label);
    const RendererBitmap viewed = draw(test.size, "#wide", kRootAttributes);
    CompareBitmapToBitmap(viewed, draw(test.size, "", "viewBox=\"0 0 32 8\""),
                          "view_natural_size_" + std::string(test.label),
                          PixelmatchIdentityParams());
    int changedPixels = 0;
    CompareBitmapToBitmap(viewed, draw(test.size, "", kRootAttributes),
                          "view_natural_size_changes_" + std::string(test.label),
                          kCountChangedPixels, &changedPixels);
    EXPECT_THAT(changedPixels, Gt(0));
  }

  CompareBitmapToBitmap(draw("", "#left", "width=\"30\" height=\"10\" viewBox=\"0 0 32 16\""),
                        draw("", "", "width=\"30\" height=\"10\" viewBox=\"0 0 16 16\""),
                        "view_natural_size_of_sized_file", PixelmatchIdentityParams());
}

TEST(ViewFragmentTests, FeImageFragmentShowsTheView) {
  const auto content = [](std::string_view fragment) {
    return "<filter id=\"f\" x=\"0\" y=\"0\" width=\"1\" height=\"1\"><feImage href=\"sprites.svg" +
           std::string(fragment) +
           "\"/></filter><rect width=\"32\" height=\"32\" filter=\"url(#f)\"/>";
  };
  const RendererBitmap viewed = DrawHost(content("#right"), SpriteFile(kRootAttributes));
  CompareBitmapToBitmap(viewed, DrawHost(content(""), SpriteFile("viewBox=\"16 0 16 16\"")),
                        "view_fe_image", PixelmatchIdentityParams());
  int changedPixels = 0;
  CompareBitmapToBitmap(viewed, DrawHost(content(""), SpriteFile(kRootAttributes)),
                        "view_fe_image_changes", kCountChangedPixels, &changedPixels);
  EXPECT_THAT(changedPixels, Gt(0));
}

/// \p file as a base64 `data:` URL.
std::string Base64Url(std::string_view file) {
  return "data:image/svg+xml;base64," +
         EncodeBase64Data(std::vector<uint8_t>(file.begin(), file.end()));
}

/// \p file as a percent-encoded `data:` URL.
std::string PercentEncodedUrl(std::string_view file) {
  std::string result = "data:image/svg+xml,";
  for (const char c : file) {
    switch (c) {
      case '"': result += "%22"; break;
      case '#': result += "%23"; break;
      case '%': result += "%25"; break;
      case '<': result += "%3C"; break;
      case '\n': result += "%0A"; break;
      default: result += c;
    }
  }
  return result;
}

/// A `data:` URL shows the same view as a file with the same fragment. The data here is longer than
/// any other URL may be.
TEST(ViewFragmentTests, DataUrlFragmentShowsTheView) {
  const std::string file =
      SpriteFile(kRootAttributes) + "<!--" + std::string(Reference::kMaximumHrefBytes, 'x') + "-->";
  const auto image = [](std::string_view href) {
    return "<image width=\"32\" height=\"32\" href=\"" + std::string(href) + "\"/>";
  };
  const RendererBitmap whole = DrawHost(image("sprites.svg"), file);
  int index = 0;
  for (const std::string& url : {Base64Url(file), PercentEncodedUrl(file)}) {
    SCOPED_TRACE(url.substr(0, 30));
    for (const std::string_view fragment : {"#right", "#a%20b", "#ri&#10;ght"}) {
      SCOPED_TRACE(fragment);
      const std::string label = "view_data_url_" + std::to_string(++index);
      const RendererBitmap viewed = DrawHost(image(url + std::string(fragment)), file);
      CompareBitmapToBitmap(viewed, DrawHost(image("sprites.svg" + std::string(fragment)), file),
                            label, PixelmatchIdentityParams());
      int changedPixels = 0;
      CompareBitmapToBitmap(viewed, whole, label + "_changes", kCountChangedPixels, &changedPixels);
      EXPECT_THAT(changedPixels, Gt(0));
    }
    for (const std::string_view fragment : {"", "#", "#missing", "#disc", "#,PHN2Zy8+"}) {
      SCOPED_TRACE(fragment);
      CompareBitmapToBitmap(DrawHost(image(url + std::string(fragment)), file), whole,
                            "view_data_url_" + std::to_string(++index) + "_no_view",
                            PixelmatchIdentityParams());
    }
  }
}

/// The host document has an element with the ID of the view, which the fragment does not name.
TEST(ViewFragmentTests, FeImageDataUrlFragmentShowsTheView) {
  const std::string file = SpriteFile(kRootAttributes);
  const auto content = [](std::string_view href) {
    return "<defs><rect id=\"right\" width=\"32\" height=\"32\" fill=\"purple\"/></defs>"
           "<filter id=\"f\" x=\"0\" y=\"0\" width=\"1\" height=\"1\"><feImage href=\"" +
           std::string(href) + "\"/></filter><rect width=\"32\" height=\"32\" filter=\"url(#f)\"/>";
  };
  const RendererBitmap viewed = DrawHost(content(Base64Url(file) + "#right"), file);
  CompareBitmapToBitmap(viewed, DrawHost(content("sprites.svg#right"), file),
                        "view_fe_image_data_url", PixelmatchIdentityParams());
  int changedPixels = 0;
  CompareBitmapToBitmap(viewed, DrawHost(content("sprites.svg"), file),
                        "view_fe_image_data_url_changes", kCountChangedPixels, &changedPixels);
  EXPECT_THAT(changedPixels, Gt(0));
}

TEST(ViewFragmentTests, ImagesOfOneDataUrlKeepTheirOwnViews) {
  const std::string file = SpriteFile(kRootAttributes);
  const auto images = [](const std::string& url) {
    const std::string start = "\" width=\"16\" height=\"16\" href=\"" + url;
    return "<image x=\"0" + start + "#left\"/><image x=\"16" + start + "\"/><image y=\"16" + start +
           "#right\"/>";
  };
  CompareBitmapToBitmap(DrawHost(images(Base64Url(file)), file),
                        DrawHost(images("sprites.svg"), file), "view_images_of_data_url",
                        PixelmatchIdentityParams());
}

/// `<use>` references an element, so a view shown by an image of the same file does not affect it.
/// Its fragment is percent-decoded before the lookup.
TEST(ViewFragmentTests, ExternalUseIgnoresTheViewAndDecodesItsFragment) {
  const std::string use = R"(<use href="sprites.svg#box"/><use href="sprites.svg#b%6Fx" y="16"/>)";
  const std::string image = R"(<image x="16" y="16" width="16" height="16" )";
  const RendererBitmap actual =
      DrawHost(image + "href=\"sprites.svg#right\"/>" + use, SpriteFile(kRootAttributes));
  const std::string plainUse =
      R"(<use href="sprites.svg#box"/><use href="sprites.svg#box" y="16"/>)";
  const RendererBitmap expected =
      DrawHost(image + "href=\"sprites.svg#right\"/>" + plainUse, SpriteFile(kRootAttributes));
  CompareBitmapToBitmap(actual, expected, "view_external_use", PixelmatchIdentityParams());
  for (const std::string_view fewerUses : {"", R"(<use href="sprites.svg#box"/>)"}) {
    SCOPED_TRACE(fewerUses);
    int changedPixels = 0;
    CompareBitmapToBitmap(actual,
                          DrawHost(image + "href=\"sprites.svg#right\"/>" + std::string(fewerUses),
                                   SpriteFile(kRootAttributes)),
                          "view_external_use_draws", kCountChangedPixels, &changedPixels);
    EXPECT_THAT(changedPixels, Gt(0));
  }
}

/// Paint servers in other files are not supported, so the fallback paint applies. The fragment of a
/// paint is never taken for a view.
TEST(ViewFragmentTests, ExternalPaintServerIsUnchanged) {
  const auto content = [](std::string_view fill) {
    return "<image width=\"16\" height=\"16\" href=\"sprites.svg#right\"/><rect y=\"16\" "
           "width=\"16\" height=\"16\" fill=\"" +
           std::string(fill) + "\"/>";
  };
  CompareBitmapToBitmap(
      DrawHost(content("url(sprites.svg#right) green"), SpriteFile(kRootAttributes)),
      DrawHost(content("green"), SpriteFile(kRootAttributes)), "view_external_paint",
      PixelmatchIdentityParams());
}

}  // namespace
}  // namespace donner::svg
