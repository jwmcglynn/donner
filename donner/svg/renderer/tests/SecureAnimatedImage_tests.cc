/// @file
/// Images with an animated `href` in `SecureAnimated` mode, which never reuses the decoded image of
/// such an element in a later frame. A `font-size` in `ex` or `ch` makes a frame apply its
/// animations twice, before and after the images are loaded. Such a frame must draw and load the
/// same as one with `em`.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/encoding/Base64.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/DocumentResourceFamilyBudget.h"
#include "donner/svg/components/resources/ImageComponent.h"
#include "donner/svg/components/resources/ResourceManagerContext.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/resources/ResourceLoaderInterface.h"

namespace donner::svg {
namespace {

using components::DocumentResourceFamilyBudget;
using components::LoadedImageComponent;
using components::ResourceManagerContext;

constexpr std::string_view kRed =
    "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAIAAAD91JpzAAAAEElEQVR4nGP4z8AARAwQCgAf"
    "7gP9i18U1AAAAABJRU5ErkJggg==";
constexpr std::string_view kBlue =
    "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAIAAAD91JpzAAAAD0lEQVR4nGNgYPgPRmAKABf2"
    "A/1+6zfzAAAAAElFTkSuQmCC";
constexpr std::string_view kSvg =
    "data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='9' height='9'%3E%3Ccircle "
    "r='9'/%3E%3C/svg%3E";

constexpr std::string_view kEmptySvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32"/>)";

enum class Element { Image, FeImage };

/// A document with one image. Its `href` is \p href, with \p animation as a child of the element.
std::string Document(Element element, std::string_view fontSize, std::string_view href,
                     std::string_view animation) {
  const std::string reference = " href=\"" + std::string(href) + "\">" + std::string(animation);
  return "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"32\" height=\"32\"><g font-size=\"" +
         std::string(fontSize) + "\"/>" +
         (element == Element::Image
              ? "<image width=\"32\" height=\"32\"" + reference + "</image>"
              : "<filter id=\"f\" x=\"0\" y=\"0\" width=\"1\" height=\"1\"><feImage" + reference +
                    "</feImage></filter><rect width=\"32\" height=\"32\" filter=\"url(#f)\"/>") +
         "</svg>";
}

/// Returns the blue image for every file, and records the requests.
class BlueImageLoader final : public ResourceLoaderInterface {
public:
  explicit BlueImageLoader(std::shared_ptr<std::vector<std::string>> requests)
      : requests_(std::move(requests)) {}

  std::variant<std::vector<std::uint8_t>, ResourceLoaderError> fetchExternalResource(
      std::string_view url) override {
    requests_->emplace_back(url);
    return DecodeBase64Data(kBlue.substr(kBlue.find(',') + 1)).result();
  }

private:
  std::shared_ptr<std::vector<std::string>> requests_;
};

SVGDocument Parse(std::string_view source, ProcessingMode mode = ProcessingMode::SecureAnimated,
                  std::unique_ptr<ResourceLoaderInterface> loader = nullptr) {
  SVGDocument::Settings settings;
  settings.processingMode = mode;
  settings.resourceLoader = std::move(loader);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source, warnings, {}, std::move(settings));
  EXPECT_FALSE(parsed.hasError()) << parsed.error();
  return std::move(parsed.result());
}

RendererBitmap Draw(SVGDocument& document) {
  Renderer renderer;
  renderer.draw(document);
  return renderer.takeSnapshot();
}

std::string Set(std::string_view href) {
  return "<set attributeName=\"href\" to=\"" + std::string(href) + "\"/>";
}

/// Shows \p first in every even second and \p second in every odd one. This does not use `values`,
/// because a data URL has a semicolon.
std::string Alternate(std::string_view first, std::string_view second) {
  return "<animate attributeName=\"href\" calcMode=\"discrete\" dur=\"2s\" "
         "repeatCount=\"indefinite\" from=\"" +
         std::string(first) + "\" to=\"" + std::string(second) + "\"/>";
}

/// Records the images that a document loads.
class LoadRecorder {
public:
  explicit LoadRecorder(SVGDocument& document) {
    document.registry().on_construct<LoadedImageComponent>().connect<&LoadRecorder::onLoad>(this);
  }

  LoadRecorder(const LoadRecorder&) = delete;
  LoadRecorder& operator=(const LoadRecorder&) = delete;

  /// Revisions of the images loaded since the last call. Each decoded image has its own.
  std::vector<std::uint64_t> take() { return std::exchange(revisions_, {}); }

private:
  void onLoad(Registry& registry, Entity entity) {
    revisions_.push_back(registry.get<LoadedImageComponent>(entity).revision());
  }

  std::vector<std::uint64_t> revisions_;
};

/// The font size is a string literal.
class SecureAnimatedImageTest
    : public testing::TestWithParam<std::tuple<Element, std::string_view>> {
protected:
  static Element TestElement() { return std::get<Element>(GetParam()); }
  static std::string_view FontSize() { return std::get<std::string_view>(GetParam()); }

  /// Names the images of a failed comparison, a different name for each test.
  static std::string Label(std::string_view draw) {
    std::string name = testing::UnitTest::GetInstance()->current_test_info()->name();
    std::ranges::replace(name, '/', '_');
    return "secure_animated_image_" + name + "_" + std::string(draw);
  }
};

TEST_P(SecureAnimatedImageTest, DrawsTheAnimatedImage) {
  for (const std::string_view href : {kBlue, kSvg}) {
    SVGDocument document = Parse(Document(TestElement(), FontSize(), kRed, Set(href)));
    SVGDocument expected = Parse(Document(TestElement(), "2em", href, ""));
    const RendererBitmap expectedBitmap = Draw(expected);
    editor::tests::CompareBitmapToBitmap(Draw(document), expectedBitmap, Label("first_draw"),
                                         editor::tests::PixelmatchIdentityParams());
    document.setTime(1.0);
    editor::tests::CompareBitmapToBitmap(Draw(document), expectedBitmap, Label("second_draw"),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

/// The frames at 0.25 and 0.5 show the same image, the one at 1.5 another, and the one at 2.5 the
/// first again. In a secure mode each of them decodes its image once, and keeps none of the others.
TEST_P(SecureAnimatedImageTest, LoadsTheImageOnceInEveryFrame) {
  SVGDocument document = Parse(Document(TestElement(), FontSize(), kRed, Alternate(kRed, kBlue)));
  LoadRecorder recorder(document);
  std::vector<std::uint64_t> earlier;
  for (const double time : {0.25, 0.5, 1.5, 2.5}) {
    SCOPED_TRACE(time);
    document.setTime(time);
    SVGDocument expected = Parse(Document(TestElement(), "2em", time == 1.5 ? kBlue : kRed, ""));
    editor::tests::CompareBitmapToBitmap(Draw(document), Draw(expected),
                                         Label(std::to_string(time)),
                                         editor::tests::PixelmatchIdentityParams());
    const std::vector<std::uint64_t> loaded = recorder.take();
    ASSERT_THAT(loaded, testing::SizeIs(1));
    EXPECT_THAT(earlier, testing::Not(testing::Contains(loaded.front())));
    earlier.push_back(loaded.front());
  }
}

/// Every frame charges its image to the limit for all resources. Both documents reach the limit in
/// the same frame, and hold the same number of decoded bytes until then.
TEST_P(SecureAnimatedImageTest, CountsAgainstTheLimitsLikeAnEmFontSize) {
  SVGDocument document = Parse(Document(TestElement(), FontSize(), kRed, Alternate(kRed, kBlue)));
  SVGDocument expected = Parse(Document(TestElement(), "2em", kRed, Alternate(kRed, kBlue)));
  const auto limitResources = [](SVGDocument& limited) {
    Registry& registry = limited.registry();
    registry.ctx().erase<ResourceManagerContext>();
    registry.ctx()
        .emplace<ResourceManagerContext>(registry, 512)
        .setProcessingMode(ProcessingMode::SecureAnimated);
    const auto family = std::make_shared<DocumentResourceFamilyBudget>();
    registry.ctx().get<components::DocumentResourceFamilyContext>().budget = family;
    return family;
  };
  const auto documentFamily = limitResources(document);
  const auto expectedFamily = limitResources(expected);
  constexpr auto kDecoded = DocumentResourceFamilyBudget::Kind::DecodedImage;

  std::vector<std::size_t> decodedBytes;
  for (int frame = 0; frame < 12; ++frame) {
    SCOPED_TRACE(frame);
    document.setTime(frame + 0.5);
    expected.setTime(frame + 0.5);
    editor::tests::CompareBitmapToBitmap(Draw(document), Draw(expected),
                                         Label(std::to_string(frame)),
                                         editor::tests::PixelmatchIdentityParams());
    decodedBytes.push_back(documentFamily->retainedBytes(kDecoded));
    EXPECT_THAT(decodedBytes.back(), testing::Eq(expectedFamily->retainedBytes(kDecoded)));
  }
  EXPECT_THAT(decodedBytes.front(), testing::Gt(0u));
  EXPECT_THAT(decodedBytes.back(), testing::Eq(0u)) << "The limit was not reached";
}

/// The loader has an image for every file. A secure mode never asks it, and does not show the
/// element's own image instead. The dynamic mode shows that the loader works.
TEST_P(SecureAnimatedImageTest, DoesNotLoadAnExternalImage) {
  for (const ProcessingMode mode :
       {ProcessingMode::SecureAnimated, ProcessingMode::DynamicInteractive}) {
    const bool secure = mode == ProcessingMode::SecureAnimated;
    SCOPED_TRACE(secure ? "SecureAnimated" : "DynamicInteractive");
    const auto requests = std::make_shared<std::vector<std::string>>();
    SVGDocument document =
        Parse(Document(TestElement(), FontSize(), kRed, Alternate(kRed, "other.png")), mode,
              std::make_unique<BlueImageLoader>(requests));
    document.setTime(0.5);
    std::ignore = Draw(document);
    EXPECT_THAT(*requests, testing::IsEmpty());

    document.setTime(1.5);
    SVGDocument expected =
        Parse(secure ? std::string(kEmptySvg) : Document(TestElement(), "2em", kBlue, ""));
    editor::tests::CompareBitmapToBitmap(Draw(document), Draw(expected),
                                         Label(secure ? "secure" : "dynamic"),
                                         editor::tests::PixelmatchIdentityParams());
    if (secure) {
      EXPECT_THAT(*requests, testing::IsEmpty());
    } else {
      EXPECT_THAT(*requests, testing::ElementsAre("other.png"));
    }
  }
}

INSTANTIATE_TEST_SUITE_P(
    FontSizes, SecureAnimatedImageTest,
    testing::Combine(testing::Values(Element::Image, Element::FeImage),
                     testing::Values(std::string_view("2em"), std::string_view("2ex"),
                                     std::string_view("2ch"))),
    [](const auto& info) {
      return std::string(std::get<Element>(info.param) == Element::Image ? "Image_" : "FeImage_") +
             std::string(std::get<std::string_view>(info.param));
    });

/// Outside the secure modes a decoded image is reused, with the same number of loads for each unit.
TEST(DynamicAnimatedImageTest, LoadsLikeAnEmFontSize) {
  const auto loadsPerFrame = [](std::string_view fontSize) {
    SVGDocument document = Parse(Document(Element::Image, fontSize, kRed, Alternate(kRed, kBlue)),
                                 ProcessingMode::DynamicInteractive);
    LoadRecorder recorder(document);
    std::vector<std::size_t> loads;
    for (const double time : {0.25, 0.5, 1.5, 2.5, 3.5}) {
      document.setTime(time);
      std::ignore = Draw(document);
      loads.push_back(recorder.take().size());
    }
    return loads;
  };
  // The frame at 0.5 has the same image as the one before it.
  const auto expected = testing::ElementsAre(1u, 0u, 1u, 1u, 1u);
  EXPECT_THAT(loadsPerFrame("2em"), expected);
  EXPECT_THAT(loadsPerFrame("2ex"), expected);
  EXPECT_THAT(loadsPerFrame("2ch"), expected);
}

}  // namespace
}  // namespace donner::svg
