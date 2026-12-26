/**
 * Document-level tests for CSS `@import` in SVG `<style>` elements: fetches go through the
 * document's resource loader, relative URLs resolve as CSS specifies, cycles and limits are
 * bounded, and imported rules precede the importing sheet's rules in the cascade.
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/SVGStyleElement.h"
#include "donner/svg/SVGStyleQuery.h"
#include "donner/svg/components/StylesheetComponent.h"
#include "donner/svg/components/resources/ResourceManagerContext.h"
#include "donner/svg/components/resources/StylesheetImportLoader.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/renderer/RenderingContext.h"
#include "donner/svg/resources/ResourceLoaderInterface.h"
#include "donner/svg/resources/UrlLoader.h"

using testing::Contains;
using testing::ElementsAre;
using testing::Field;
using testing::HasSubstr;
using testing::IsEmpty;
using testing::Not;
using testing::Optional;

namespace donner::svg {
namespace {

using components::StylesheetImportBudget;

const PaintServer kGreen = PaintServer::Solid(css::Color(css::RGBA(0, 0x80, 0, 0xFF)));
const PaintServer kRed = PaintServer::Solid(css::Color(css::RGBA(0xFF, 0, 0, 0xFF)));
const PaintServer kBlue = PaintServer::Solid(css::Color(css::RGBA(0, 0, 0xFF, 0xFF)));

/// Serves fixed CSS bodies by exact URL and records every URL the document requests, in order.
class RecordingResourceLoader final : public ResourceLoaderInterface {
public:
  struct State {
    std::map<std::string, std::string, std::less<>> responses;
    std::vector<std::string> requests;
  };

  explicit RecordingResourceLoader(std::shared_ptr<State> state) : state_(std::move(state)) {}

  std::variant<std::vector<uint8_t>, ResourceLoaderError> fetchExternalResource(
      std::string_view url) override {
    state_->requests.emplace_back(url);
    const auto it = state_->responses.find(url);
    if (it == state_->responses.end()) {
      return ResourceLoaderError::NotFound;
    }
    return std::vector<uint8_t>(it->second.begin(), it->second.end());
  }

private:
  std::shared_ptr<State> state_;
};

class CssImportTest : public testing::Test {
protected:
  /// Parse \p body inside an `<svg>` root, with the recording loader unless \p withLoader is false.
  SVGDocument parse(std::string_view body, bool withLoader = true,
                    ProcessingMode mode = ProcessingMode::DynamicInteractive) {
    SVGDocument::Settings settings;
    if (withLoader) {
      settings.resourceLoader = std::make_unique<RecordingResourceLoader>(state_);
    }
    settings.processingMode = mode;
    ParseWarningSink parseWarnings;
    auto result = parser::SVGParser::ParseSVG(
        "<svg xmlns='http://www.w3.org/2000/svg' width='10' height='10'>" + std::string(body) +
            "</svg>",
        parseWarnings, parser::SVGParser::Options(), std::move(settings));
    EXPECT_FALSE(result.hasError());
    return std::move(result.result());
  }

  /// Prepare the document for rendering, which loads stylesheet imports.
  void prepare(SVGDocument& document) {
    components::RenderingContext(document.registry()).instantiateRenderTree(false, warnings_);
  }

  /// Parse a document whose sheet with \p bigAttributes uses up the import budget. The import that
  /// makes `#r` green is then refused, because stylesheets load in registry order, which places the
  /// big sheet first.
  SVGDocument parseWithRefusedImport(std::string_view bigAttributes) {
    std::string bigStyle = "<style " + std::string(bigAttributes) + ">";
    for (std::size_t i = 0; i < StylesheetImportBudget::kMaximumImports; ++i) {
      respond("s" + std::to_string(i) + ".css", "circle { fill: blue; }");
      bigStyle += "@import 's" + std::to_string(i) + ".css';";
    }
    respond("late.css", "#r { fill: green; }");
    return parse("<style>@import 'late.css';</style>" + bigStyle +
                 "</style><rect id='r' width='10' height='10' fill='red'/>");
  }

  static std::optional<PaintServer> fill(SVGDocument& document, std::string_view selector = "#r") {
    return document.querySelector(selector)->getComputedStyle().fill.get();
  }

  static std::optional<PaintServer> stroke(SVGDocument& document,
                                           std::string_view selector = "#r") {
    return document.querySelector(selector)->getComputedStyle().stroke.get();
  }

  std::vector<std::string> warningReasons() const {
    std::vector<std::string> reasons;
    for (const ParseDiagnostic& warning : warnings_.warnings()) {
      reasons.emplace_back(std::string_view(warning.reason));
    }
    return reasons;
  }

  static const components::StylesheetComponent& importingStylesheet(SVGDocument& document) {
    for (auto view = document.registry().view<components::StylesheetComponent>();
         const Entity entity : view) {
      const auto& stylesheet = view.get<components::StylesheetComponent>(entity);
      if (!stylesheet.stylesheet.imports().empty()) {
        return stylesheet;
      }
    }
    ADD_FAILURE() << "No importing stylesheet";
    static const components::StylesheetComponent kEmpty;
    return kEmpty;
  }

  void respond(std::string url, std::string css) {
    state_->responses.emplace(std::move(url), std::move(css));
  }

  std::shared_ptr<RecordingResourceLoader::State> state_ =
      std::make_shared<RecordingResourceLoader::State>();
  ParseWarningSink warnings_;
};

constexpr std::string_view kRect = "<rect id='r' width='10' height='10' fill='red'/>";

TEST_F(CssImportTest, ImportIsFetchedAndPrecedesLocalRules) {
  respond("theme.css", "rect { fill: green; stroke: red; }");
  SVGDocument document =
      parse("<style>@import 'theme.css'; rect { stroke: blue; }</style>" + std::string(kRect));
  prepare(document);

  EXPECT_THAT(state_->requests, ElementsAre("theme.css"));
  EXPECT_THAT(fill(document), Optional(kGreen));
  // Equal specificity: the importing sheet's own rule comes later in the cascade and wins.
  EXPECT_THAT(stroke(document), Optional(kBlue));
  EXPECT_THAT(warnings_.warnings(), IsEmpty());
}

TEST_F(CssImportTest, InactiveSheetDoesNotLoadItsImports) {
  respond("theme.css", "rect { fill: green; }");
  SVGDocument document =
      parse("<style id='sheet'>@import 'theme.css';</style>" + std::string(kRect));
  const auto element = document.querySelector("#sheet");
  ASSERT_THAT(element, Optional(testing::_));
  auto style = element->cast<SVGStyleElement>();

  style.setType("text/plain");
  prepare(document);
  EXPECT_THAT(state_->requests, IsEmpty());
  EXPECT_THAT(fill(document), Optional(kRed));

  style.setType("text/css");
  prepare(document);
  EXPECT_THAT(state_->requests, ElementsAre("theme.css"));
  EXPECT_THAT(fill(document), Optional(kGreen));
  EXPECT_THAT(warnings_.warnings(), IsEmpty());
}

TEST_F(CssImportTest, DisabledSheetTakesItsImportsOutOfTheCascade) {
  respond("theme.css", "rect { fill: green; }");
  SVGDocument document =
      parse("<style id='sheet'>@import 'theme.css';</style>" + std::string(kRect));
  const auto element = document.querySelector("#sheet");
  ASSERT_THAT(element, Optional(testing::_));
  auto style = element->cast<SVGStyleElement>();

  style.setDisabled(true);
  prepare(document);
  EXPECT_THAT(state_->requests, IsEmpty());
  EXPECT_THAT(fill(document), Optional(kRed));

  style.setDisabled(false);
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kGreen));

  style.setDisabled(true);
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kRed));

  style.setDisabled(false);
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kGreen));
  EXPECT_THAT(state_->requests, ElementsAre("theme.css"));
}

TEST_F(CssImportTest, ImportedCustomPropertyWinnerHasNoDocumentLocation) {
  respond("theme.css", "rect { --tone: green !important; --local: green; }");
  SVGDocument document = parse(R"svg(
    <style>@import 'theme.css'; rect { --tone: red; --local: red; }</style>
    <rect id="r" style="fill: var(--tone); stroke: var(--local)" />
  )svg");
  prepare(document);
  const auto element = document.querySelector("#r");
  ASSERT_THAT(element, Optional(testing::_));
  EXPECT_THAT(fill(document), Optional(kGreen));
  EXPECT_THAT(stroke(document), Optional(kRed));
  const std::vector<std::string_view> names{"--tone", "--local", "--tone", "--missing"};
  const auto batch = FindCustomPropertyDeclarations(*element, names, 1024 * 1024);
  ASSERT_TRUE(batch.complete);
  EXPECT_FALSE(batch.budgetExceeded);
  const auto start = document.source().find("--local: red");
  const auto local = Optional(
      testing::AllOf(testing::Field("start", &SourceRange::start, FileOffset::Offset(start)),
                     testing::Field("end", &SourceRange::end, FileOffset::Offset(start + 7))));
  const auto missing = testing::Eq(std::nullopt);
  EXPECT_THAT(batch.declarations, testing::ElementsAre(missing, local, missing, missing));
}

TEST_F(CssImportTest, LayerStatementEstablishesOrderBeforeImports) {
  respond("theme.css", "rect { fill: blue; stroke: blue !important; }");
  SVGDocument document = parse(R"(
    <style>
      @layer reset, theme;
      @import 'theme.css' layer(theme);
      @layer reset { #r { fill: red; stroke: red !important; } }
    </style>
  )" + std::string(kRect));
  prepare(document);

  EXPECT_THAT(fill(document), Optional(kBlue));
  EXPECT_THAT(stroke(document), Optional(kRed));
  EXPECT_THAT(warnings_.warnings(), IsEmpty());
}

TEST_F(CssImportTest, FailedLayeredImportStillEstablishesLayerOrder) {
  SVGDocument document = parse(R"(
    <style>
      @import 'missing.css' layer(early);
      @layer late { rect { fill: blue; } }
      @layer early { #r { fill: red; } }
    </style>
  )" + std::string(kRect));
  prepare(document);

  EXPECT_THAT(state_->requests, ElementsAre("missing.css"));
  EXPECT_THAT(fill(document), Optional(kBlue));
  EXPECT_THAT(warningReasons(), ElementsAre(HasSubstr("not loaded")));
}

TEST_F(CssImportTest, RepeatedAnonymousImportsKeepDistinctLayerOccurrences) {
  respond("red.css", "rect { fill: red; }");
  respond("blue.css", "rect { fill: blue; }");
  SVGDocument document = parse(R"(
    <style>
      @import 'red.css' layer;
      @import 'blue.css' layer;
      @import 'red.css' layer;
    </style>
  )" + std::string(kRect));
  prepare(document);

  EXPECT_THAT(fill(document), Optional(kRed));
  EXPECT_THAT(warnings_.warnings(), IsEmpty());
}

TEST_F(CssImportTest, NestedImportsReopenDottedLayersInTheirOwnScope) {
  respond("outer.css", "@import 'inner.css' layer(part); rect { fill: blue; }");
  respond("inner.css", "#r { fill: red; stroke: red !important; }");
  SVGDocument document = parse(R"(
    <style>
      @import 'outer.css' layer(theme);
      @layer theme.part { rect { stroke: blue !important; } }
    </style>
  )" + std::string(kRect));
  prepare(document);

  EXPECT_THAT(fill(document), Optional(kBlue));
  EXPECT_THAT(stroke(document), Optional(kRed));
  EXPECT_THAT(warnings_.warnings(), IsEmpty());
}

TEST_F(CssImportTest, EditingOrderingStatementRecomputesExistingStyles) {
  SVGDocument document = parse(R"(
    <style id="order">@layer early, late;</style>
    <style>@layer late { rect { fill: blue; } }</style>
    <style>@layer early { rect { fill: red; } }</style>
  )" + std::string(kRect));
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kBlue));

  const auto order = document.querySelector("#order");
  ASSERT_THAT(order, Optional(testing::_));
  order->cast<SVGStyleElement>().setContents("@layer late, early;");
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kRed));
}

TEST_F(CssImportTest, DetachedLayeredStylesheetDoesNotAffectLiveCascade) {
  SVGDocument document;
  auto rect = SVGRectElement::Create(document);
  rect.setId("r");
  document.svgElement().appendChild(rect);
  auto attached = SVGStyleElement::Create(document);
  attached.setContents("rect { fill: green; }");
  document.svgElement().appendChild(attached);
  auto detached = SVGStyleElement::Create(document);
  detached.setContents("@layer hidden { rect { fill: red !important; } }");

  prepare(document);
  EXPECT_THAT(fill(document), Optional(kGreen));

  document.svgElement().appendChild(detached);
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kRed));
}

TEST_F(CssImportTest, ImportedRulesStillCompeteBySpecificity) {
  respond("theme.css", "#r { fill: green; }");
  SVGDocument document =
      parse("<style>@import 'theme.css'; rect { fill: red; }</style>" + std::string(kRect));
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kGreen));
}

TEST_F(CssImportTest, LaterImportsFollowEarlierImports) {
  respond("a.css", "rect { fill: red; stroke: green; }");
  respond("b.css", "rect { fill: green; }");
  SVGDocument document =
      parse("<style>@import 'a.css'; @import url(b.css);</style>" + std::string(kRect));
  prepare(document);
  EXPECT_THAT(state_->requests, ElementsAre("a.css", "b.css"));
  EXPECT_THAT(fill(document), Optional(kGreen));
  EXPECT_THAT(stroke(document), Optional(kGreen));
}

TEST_F(CssImportTest, NestedImportsResolveAgainstTheImportingStylesheet) {
  respond("styles/main.css",
          "@import '../shared/base.css'; @import 'theme/colors.css'; rect { stroke: blue; }");
  respond("shared/base.css", "rect { fill: red; stroke: red; }");
  respond("styles/theme/colors.css", "rect { fill: green; stroke: red; }");
  SVGDocument document = parse("<style>@import 'styles/main.css';</style>" + std::string(kRect));
  prepare(document);

  EXPECT_THAT(state_->requests,
              ElementsAre("styles/main.css", "shared/base.css", "styles/theme/colors.css"));
  // Cascade order is base.css, colors.css, then main.css's own rules.
  EXPECT_THAT(fill(document), Optional(kGreen));
  EXPECT_THAT(stroke(document), Optional(kBlue));
}

TEST_F(CssImportTest, DocumentRelativeParentSegmentsAreKept) {
  respond("../../resources/green.css", "#r { fill: green; }");
  SVGDocument document =
      parse("<style>@import \"../../resources/green.css\"\n</style>" + std::string(kRect));
  prepare(document);
  EXPECT_THAT(state_->requests, ElementsAre("../../resources/green.css"));
  EXPECT_THAT(fill(document), Optional(kGreen));
}

TEST_F(CssImportTest, CyclesAreDiagnosedAndEachStylesheetLoadsOnce) {
  respond("a.css", "@import 'b.css'; @import './a.css'; rect { fill: green; }");
  respond("b.css", "@import 'a.css'; rect { stroke: green; }");
  SVGDocument document = parse("<style>@import 'a.css';</style>" + std::string(kRect));
  prepare(document);

  EXPECT_THAT(state_->requests, ElementsAre("a.css", "b.css"));
  EXPECT_THAT(fill(document), Optional(kGreen));
  EXPECT_THAT(stroke(document), Optional(kGreen));
  EXPECT_THAT(warningReasons(),
              ElementsAre(HasSubstr("cycle detected"), HasSubstr("cycle detected")));
}

TEST_F(CssImportTest, RepeatedNonCyclicImportsAreFetchedOnce) {
  respond("shared.css", "rect { fill: green; }");
  respond("a.css", "@import 'shared.css';");
  respond("b.css", "@import 'shared.css';");
  SVGDocument document =
      parse("<style>@import 'a.css'; @import 'b.css';</style>" + std::string(kRect));
  prepare(document);
  EXPECT_THAT(state_->requests, ElementsAre("a.css", "shared.css", "b.css"));
  EXPECT_THAT(fill(document), Optional(kGreen));
  EXPECT_THAT(warnings_.warnings(), IsEmpty());
}

TEST_F(CssImportTest, DepthLimitStopsDeepChains) {
  const std::size_t chainLength = StylesheetImportBudget::kMaximumDepth + 4;
  for (std::size_t i = 0; i < chainLength; ++i) {
    respond("level" + std::to_string(i) + ".css",
            "@import 'level" + std::to_string(i + 1) + ".css'; rect { fill: green; }");
  }
  SVGDocument document = parse("<style>@import 'level0.css';</style>" + std::string(kRect));
  prepare(document);

  ASSERT_EQ(state_->requests.size(), StylesheetImportBudget::kMaximumDepth);
  EXPECT_EQ(state_->requests.back(),
            "level" + std::to_string(StylesheetImportBudget::kMaximumDepth - 1) + ".css");
  EXPECT_THAT(fill(document), Optional(kGreen));
  EXPECT_THAT(warningReasons(), ElementsAre(HasSubstr("depth limit")));
}

TEST_F(CssImportTest, ImportCountIsBoundedAcrossTheDocument) {
  std::string firstStyle = "<style>";
  std::string secondStyle = "<style>";
  for (std::size_t i = 0; i < StylesheetImportBudget::kMaximumImports; ++i) {
    respond("s" + std::to_string(i) + ".css", "rect { fill: green; }");
    (i % 2 == 0 ? firstStyle : secondStyle) += "@import 's" + std::to_string(i) + ".css';";
  }
  respond("one-too-many.css", "rect { fill: green; }");
  secondStyle += "@import 'one-too-many.css';";
  SVGDocument document =
      parse(firstStyle + "</style>" + secondStyle + "</style>" + std::string(kRect));
  prepare(document);

  // Exactly the budgeted number of loads reach the loader, whichever stylesheet loads first.
  EXPECT_EQ(state_->requests.size(), StylesheetImportBudget::kMaximumImports);
  EXPECT_THAT(warningReasons(), ElementsAre(HasSubstr("count exceeds")));
}

TEST_F(CssImportTest, ImportBytesAreBoundedAcrossTheDocument) {
  const std::size_t half = StylesheetImportBudget::kMaximumBytes / 2;
  respond("a.css", "rect { fill: green; }" + std::string(half, ' '));
  respond("b.css", "rect { fill: red; }" + std::string(half, ' '));
  SVGDocument document =
      parse("<style>@import 'a.css'; @import 'b.css';</style>" + std::string(kRect));
  prepare(document);

  EXPECT_THAT(state_->requests, ElementsAre("a.css", "b.css"));
  EXPECT_THAT(fill(document), Optional(kGreen));
  EXPECT_THAT(warningReasons(), ElementsAre(HasSubstr("not loaded")));
}

TEST_F(CssImportTest, ParsedSizeIsBoundedAcrossImportedStylesheets) {
  // Each sheet stays within the per-stylesheet parser limits, but together they would exceed the
  // single-stylesheet parsed budget shared by all imports.
  std::string manyRules;
  for (std::size_t i = 0; i < 3000; ++i) {
    manyRules += "a{}";
  }
  respond("a.css", manyRules + "#r { fill: green; }");
  respond("b.css", manyRules + "#r { fill: blue; }");
  SVGDocument document =
      parse("<style>@import 'a.css'; @import 'b.css';</style>" + std::string(kRect));
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kGreen));
  EXPECT_THAT(warningReasons(), ElementsAre(HasSubstr("parsed size exceeds")));
}

TEST_F(CssImportTest, MissingLoaderIsDiagnosedWithoutFetching) {
  SVGDocument document = parse(
      "<style>@import 'theme.css'; rect { fill: green; }</style>" + std::string(kRect), false);
  prepare(document);
  EXPECT_THAT(state_->requests, IsEmpty());
  EXPECT_THAT(fill(document), Optional(kGreen));
  EXPECT_THAT(warningReasons(), ElementsAre(HasSubstr("no ResourceLoader provided")));
}

TEST_F(CssImportTest, SecureModesNeverFetchExternalImports) {
  for (const ProcessingMode mode : {ProcessingMode::SecureStatic, ProcessingMode::SecureAnimated}) {
    respond("theme.css", "rect { fill: red; }");
    SVGDocument document =
        parse("<style>@import 'theme.css'; rect { fill: green; }</style>" + std::string(kRect),
              true, mode);
    prepare(document);
    EXPECT_THAT(state_->requests, IsEmpty());
    EXPECT_THAT(fill(document), Optional(kGreen));
  }
  EXPECT_THAT(warningReasons(), ElementsAre(HasSubstr("secure processing mode"),
                                            HasSubstr("secure processing mode")));
}

TEST_F(CssImportTest, DataUrlImportsLoadWithoutTheLoader) {
  SVGDocument document = parse(
      "<style>@import url('data:text/css,%23r%7Bfill:green%7D');</style>" + std::string(kRect),
      false);
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kGreen));
  EXPECT_THAT(warnings_.warnings(), IsEmpty());
}

TEST_F(CssImportTest, DataUrlImportEndsAtTheFirstHash) {
  SVGDocument document = parse(
      "<style>@import url('data:text/css,rect%7Bfill:green%7D#r%7Bfill:red%7D');</style>"
      "<rect id='r' width='10' height='10'/>",
      false);
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kGreen));
  EXPECT_THAT(warningReasons(), ElementsAre(HasSubstr("must be written as '%23'")));
}

/// Base64 data has no '#', so a fragment there is not a mistake.
TEST_F(CssImportTest, Base64DataUrlImportWithFragment) {
  SVGDocument document = parse(
      "<style>@import url('data:text/css;base64,cmVjdHtmaWxsOmdyZWVufQ==#x');</style>"
      "<rect id='r' width='10' height='10'/>",
      false);
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kGreen));
  EXPECT_THAT(warnings_.warnings(), IsEmpty());
}

TEST_F(CssImportTest, RelativeImportsInsideDataUrlsAreUnresolvable) {
  respond("theme.css", "rect { fill: red; }");
  SVGDocument document = parse(
      "<style>@import url('data:text/css,@import \"theme.css\";%23r%7Bfill:green%7D');</style>" +
      std::string(kRect));
  prepare(document);
  EXPECT_THAT(state_->requests, IsEmpty());
  EXPECT_THAT(fill(document), Optional(kGreen));
  EXPECT_THAT(warningReasons(), ElementsAre(HasSubstr("cannot be resolved")));
}

TEST_F(CssImportTest, DataUrlImportsIgnoreWhiteSpace) {
  // The comment makes the URL longer than an external URL may be.
  const std::string data = "%23r%7Bfill:green%7D/*" + std::string(5000, 'x') + "*/";
  for (const std::string_view prefix : {"data:text/css,", " data:text/css,", "\\9 data:text/css,",
                                        "\\a data:text/css,", "da\\a ta:text/css,"}) {
    for (const std::string_view after : {"", " ", "\\9 ", "\\a "}) {
      SCOPED_TRACE(testing::Message() << "prefix '" << prefix << "', after '" << after << "'");
      SVGDocument document = parse("<style>@import url('" + std::string(prefix) + data +
                                       std::string(after) + "');</style>" + std::string(kRect),
                                   false);
      prepare(document);
      EXPECT_THAT(fill(document), Optional(kGreen));
    }
  }
}

TEST_F(CssImportTest, NonCssTargetsAreRejected) {
  respond("image.png", "#r { fill: green; }");
  SVGDocument document = parse(
      "<style>@import 'image.png'; @import url('data:image/svg+xml,%23r%7Bfill:green%7D');"
      "</style>" +
      std::string(kRect));
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kRed));
  EXPECT_THAT(warningReasons(),
              ElementsAre(HasSubstr("not a text/css"), HasSubstr("not a text/css")));
}

TEST_F(CssImportTest, FailedFetchesKeepLocalRulesAndDoNotEchoTargets) {
  SVGDocument document =
      parse("<style>@import 'https://example.test/private.css'; rect { fill: green; }</style>" +
            std::string(kRect));
  prepare(document);
  EXPECT_THAT(state_->requests, ElementsAre("https://example.test/private.css"));
  EXPECT_THAT(fill(document), Optional(kGreen));
  ASSERT_THAT(warningReasons(), ElementsAre(HasSubstr("not loaded")));
  EXPECT_THAT(warningReasons().front(), Not(HasSubstr("example.test")));
}

TEST_F(CssImportTest, WarningsPointAtTheImportInDocumentSource) {
  constexpr std::string_view kStyle = "<style>  @import 'missing.css';</style>";
  SVGDocument document = parse(std::string(kStyle) + std::string(kRect), false);
  prepare(document);
  ASSERT_EQ(warnings_.warnings().size(), 1u);
  const std::string prefix = "<svg xmlns='http://www.w3.org/2000/svg' width='10' height='10'>";
  EXPECT_EQ(warnings_.warnings().front().range.start.offset,
            prefix.size() + kStyle.find("@import"));
}

TEST_F(CssImportTest, RepeatedPreparationDoesNotReloadImports) {
  respond("theme.css", "rect { fill: green; }");
  SVGDocument document = parse("<style>@import 'theme.css';</style>" + std::string(kRect));
  prepare(document);
  const auto& stylesheet = importingStylesheet(document);
  const css::Stylesheet* loaded = stylesheet.importedStylesheets.data();
  ASSERT_NE(loaded, nullptr);

  document.querySelector("#r")->setAttribute("stroke", "blue");
  prepare(document);
  prepare(document);
  // A reload would replace the imported storage even though the fetch cache hides the request.
  EXPECT_EQ(importingStylesheet(document).importedStylesheets.data(), loaded);
  EXPECT_THAT(state_->requests, ElementsAre("theme.css"));
  EXPECT_THAT(fill(document), Optional(kGreen));
}

TEST_F(CssImportTest, StylesComputedBeforeTheFirstRenderIncludeImports) {
  respond("theme.css", "#r { fill: green; }");
  SVGDocument document = parse("<style>@import 'theme.css';</style>" + std::string(kRect));
  EXPECT_THAT(fill(document), Optional(kRed));
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kGreen));
}

TEST_F(CssImportTest, ImportRejectedByOnePassBudgetLoadsInALaterPass) {
  const std::size_t large = StylesheetImportBudget::kMaximumBytes * 3 / 4;
  respond("a.css", "rect { fill: red; }" + std::string(large, ' '));
  respond("b.css", "#r { fill: green; }" + std::string(large / 2, ' '));
  SVGDocument document =
      parse("<style id='s'>@import 'a.css'; @import 'b.css';</style>" + std::string(kRect));
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kRed));
  EXPECT_THAT(warningReasons(), ElementsAre(HasSubstr("not loaded")));

  // The refusal depended only on that pass's remaining allowance; it must not be cached.
  document.querySelector("#s")->cast<SVGStyleElement>().setContents("@import 'b.css';");
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kGreen));
}

TEST_F(CssImportTest, ImportsRefusedByThePassBudgetStillChargeTheDocumentBudget) {
  // Each response fits the per-resource cap but not one pass's import allowance. The bytes stay in
  // the shared fetch cache, so they must still drain the document's aggregate resource budget,
  // which then stops further requests from reaching the loader.
  const std::string oversized =
      "rect { fill: red; }" + std::string(StylesheetImportBudget::kMaximumBytes, ' ');
  constexpr std::size_t kImports = 40;
  std::string style = "<style>";
  for (std::size_t i = 0; i < kImports; ++i) {
    respond("big" + std::to_string(i) + ".css", oversized);
    style += "@import 'big" + std::to_string(i) + ".css';";
  }
  SVGDocument document = parse(style + "</style>" + std::string(kRect));
  prepare(document);

  const std::size_t aggregate =
      components::ResourceManagerContext::kDefaultMaximumAggregateResourceSize;
  EXPECT_LE(state_->requests.size(), aggregate / oversized.size() + 1);
  EXPECT_TRUE(document.registry()
                  .ctx()
                  .get<components::ResourceManagerContext>()
                  .fetchSecurityStats()
                  .rejected);
  EXPECT_THAT(fill(document), Optional(kRed));
}

TEST_F(CssImportTest, BudgetRefusedImportsRetryWhenAnotherSheetDropsItsImports) {
  std::string bigStyle = "<style id='big'>";
  for (std::size_t i = 0; i < StylesheetImportBudget::kMaximumImports; ++i) {
    respond("s" + std::to_string(i) + ".css", "circle { fill: blue; }");
    bigStyle += "@import 's" + std::to_string(i) + ".css';";
  }
  respond("late.css", "#r { fill: green; }");
  SVGDocument document =
      parse("<style>@import 'late.css';</style>" + bigStyle + "</style>" + std::string(kRect));
  prepare(document);
  // Together the sheets exceed the document budget. Stylesheets load in registry order, which
  // places the big sheet first here; the late import is the one refused.
  ASSERT_THAT(fill(document), Optional(kRed));
  EXPECT_THAT(warningReasons(), ElementsAre(HasSubstr("count exceeds")));

  // Dropping the first sheet's imports frees the budget; the result must not depend on history.
  document.querySelector("#big")->cast<SVGStyleElement>().setContents("circle {}");
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kGreen));
}

TEST_F(CssImportTest, LayeredImportCanLoadAfterTheFirstFrame) {
  std::string blocking = "<style id='blocking'>";
  for (std::size_t i = 0; i < StylesheetImportBudget::kMaximumImports; ++i) {
    respond("budget" + std::to_string(i) + ".css", "circle { fill: blue; }");
    blocking += "@import 'budget" + std::to_string(i) + ".css';";
  }
  respond("theme.css", "rect { fill: green; }");
  SVGDocument document = parse(R"(
    <style>
      @layer base, theme;
      @import 'theme.css' layer(theme);
      @layer base { #r { fill: blue; } }
    </style>
  )" + blocking + "</style>" + std::string(kRect));
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kBlue));
  EXPECT_THAT(warningReasons(), ElementsAre(HasSubstr("count exceeds")));

  const auto sheet = document.querySelector("#blocking");
  ASSERT_THAT(sheet, Optional(testing::_));
  sheet->cast<SVGStyleElement>().setContents("circle {}");
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kGreen));
}

TEST_F(CssImportTest, BudgetRefusedImportsRetryWhenAnotherSheetIsRemoved) {
  std::string bigStyle = "<style id='big'>";
  for (std::size_t i = 0; i < StylesheetImportBudget::kMaximumImports; ++i) {
    respond("s" + std::to_string(i) + ".css", "circle { fill: blue; }");
    bigStyle += "@import 's" + std::to_string(i) + ".css';";
  }
  respond("late.css", "#r { fill: green; }");
  SVGDocument document =
      parse("<style>@import 'late.css';</style>" + bigStyle + "</style>" + std::string(kRect));
  prepare(document);
  // Together the sheets exceed the document budget. Stylesheets load in registry order, which
  // places the big sheet first here; the late import is the one refused.
  ASSERT_THAT(fill(document), Optional(kRed));

  document.querySelector("#big")->remove();
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kGreen));
}

/// A sheet whose type stops being CSS gives its share of the document budget back, and takes it
/// again when it is CSS again, as in a document that always had that type.
TEST_F(CssImportTest, BudgetRefusedImportsRetryWhenAnotherSheetChangesType) {
  SVGDocument document = parseWithRefusedImport("id='big'");
  prepare(document);
  ASSERT_THAT(fill(document), Optional(kRed));

  auto big = document.querySelector("#big")->cast<SVGStyleElement>();
  big.setType("text/plain");
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kGreen));

  big.setType("text/css");
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kRed));

  big.setAttribute("type", "text/plain");
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kGreen));
}

TEST_F(CssImportTest, CachedImportsSurviveAnExhaustedDocumentBudget) {
  respond("theme.css", "#r { fill: green; }");
  respond("huge.css", std::string(UrlLoader::kDefaultMaximumResourceSize + 1, ' '));
  SVGDocument document = parse("<style id='s'>@import 'theme.css';</style>" + std::string(kRect));
  prepare(document);
  ASSERT_THAT(fill(document), Optional(kGreen));

  // The oversized fetch latches the document's aggregate budget closed. The theme bytes were
  // charged when first fetched, so reusing them from the cache must still succeed.
  document.querySelector("#s")->cast<SVGStyleElement>().setContents(
      "@import 'huge.css'; @import 'theme.css';");
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kGreen));
  EXPECT_THAT(warningReasons(), ElementsAre(HasSubstr("not loaded")));
}

TEST_F(CssImportTest, ImportedFontSourcesResolveAgainstTheImportedStylesheet) {
  respond("styles/a.css", "@font-face { font-family: A; src: url(fonts/a.woff); }");
  respond("b.css", "@font-face { font-family: B; src: url(b.woff); }");
  SVGDocument document =
      parse("<style id='s'>@import 'styles/a.css';</style>" + std::string(kRect));
  prepare(document);
  EXPECT_THAT(state_->requests, Contains("styles/fonts/a.woff"));

  // A replacement with the same number of font faces must still register the new face.
  document.querySelector("#s")->cast<SVGStyleElement>().setContents("@import 'b.css';");
  prepare(document);
  EXPECT_THAT(state_->requests, Contains("b.woff"));
}

TEST_F(CssImportTest, ImportOfTheDocumentDirectoryIsIgnored) {
  SVGDocument document = parse("<style>@import '.'; @import 'a/..';</style>" + std::string(kRect));
  prepare(document);
  EXPECT_THAT(state_->requests, IsEmpty());
  EXPECT_THAT(warningReasons(),
              ElementsAre(HasSubstr("document itself"), HasSubstr("document itself")));
}

TEST_F(CssImportTest, ImportedAttributeSelectorsInvalidateStyles) {
  respond("theme.css", "rect[data-on] { fill: green; }");
  SVGDocument document = parse("<style>@import 'theme.css';</style>" + std::string(kRect));
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kRed));

  document.querySelector("#r")->setAttribute("data-on", "");
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kGreen));
}

TEST_F(CssImportTest, ReplacingStylesheetTextReloadsImports) {
  respond("a.css", "rect { fill: red; }");
  respond("b.css", "rect { fill: green; }");
  SVGDocument document = parse("<style id='s'>@import 'a.css';</style>" + std::string(kRect));
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kRed));

  document.querySelector("#s")->cast<SVGStyleElement>().setContents("@import 'b.css';");
  prepare(document);
  EXPECT_THAT(state_->requests, ElementsAre("a.css", "b.css"));
  EXPECT_THAT(fill(document), Optional(kGreen));
}

TEST_F(CssImportTest, ImportConditionsDecideWhatIsFetched) {
  respond("screen.css", "rect { fill: green; }");
  respond("supported.css", "rect { stroke: green; }");
  for (const char* url : {"print.css", "unsupported.css", "unknown.css"}) {
    respond(url, "rect { fill: red; stroke: red; }");
  }
  SVGDocument document = parse(
      "<style>@import 'screen.css' screen; @import 'print.css' print;"
      "@import 'supported.css' supports(fill: red) (min-width: 1px);"
      "@import 'unsupported.css' supports(unknown: red);"
      "@import 'unknown.css' not (unknown);</style>" +
      std::string(kRect));
  prepare(document);
  EXPECT_THAT(state_->requests, ElementsAre("screen.css", "supported.css"));
  EXPECT_THAT(fill(document), Optional(kGreen));
  EXPECT_THAT(stroke(document), Optional(kGreen));
}

TEST_F(CssImportTest, ImportConditionsFollowTheCanvasSize) {
  respond("narrow.css", "rect { fill: green; }");
  respond("both.css", "@media (max-width: 50px) { rect { stroke: green; } }");
  SVGDocument document =
      parse("<style>@import 'narrow.css' (max-width: 50px); @import 'both.css';</style>" +
            std::string(kRect));
  document.setCanvasSize(100, 100);
  prepare(document);
  EXPECT_THAT(state_->requests, ElementsAre("both.css"));
  EXPECT_THAT(fill(document), Optional(kRed));

  document.setCanvasSize(50, 50);
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kGreen));
  EXPECT_THAT(stroke(document), Optional(kGreen));

  document.setCanvasSize(100, 100);
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kRed));
  EXPECT_THAT(stroke(document), Optional(PaintServer(PaintServer::None())));
  // Each URL is requested once, whatever the canvas size does.
  EXPECT_THAT(state_->requests, ElementsAre("both.css", "narrow.css"));
}

TEST_F(CssImportTest, SwitchingOtherRulesKeepsTheImportsThatStillApply) {
  respond("theme.css",
          "rect { fill: green; } @media (max-width: 50px) { rect { stroke: green; } }");
  SVGDocument document = parse(
      "<style>@import 'theme.css'; @media (max-width: 50px) { rect { opacity: 0.5 } }"
      "</style>" +
      std::string(kRect));
  document.setCanvasSize(100, 100);
  prepare(document);
  EXPECT_THAT(fill(document), Optional(kGreen));
  EXPECT_THAT(stroke(document), Optional(PaintServer(PaintServer::None())));

  // Styles read before the document is prepared again already use both switched rules.
  document.setCanvasSize(40, 40);
  EXPECT_THAT(fill(document), Optional(kGreen));
  EXPECT_THAT(stroke(document), Optional(kGreen));
  EXPECT_THAT(document.querySelector("#r")->getComputedStyle().opacity.get(), Optional(0.5));

  prepare(document);
  EXPECT_THAT(fill(document), Optional(kGreen));
  EXPECT_THAT(state_->requests, ElementsAre("theme.css"));
}

TEST_F(CssImportTest, StyleMediaAttributeKeepsImportsFromLoading) {
  respond("theme.css", "rect { fill: green; }");
  SVGDocument document =
      parse("<style id='s' media='print'>@import 'theme.css';</style>" + std::string(kRect));
  prepare(document);
  EXPECT_THAT(state_->requests, IsEmpty());
  EXPECT_THAT(fill(document), Optional(kRed));

  document.querySelector("#s")->setAttribute("media", "screen");
  prepare(document);
  EXPECT_THAT(state_->requests, ElementsAre("theme.css"));
  EXPECT_THAT(fill(document), Optional(kGreen));
}

/// A sheet whose media attribute stops matching gives its share of the document budget back, and
/// takes it again when it matches again.
TEST_F(CssImportTest, BudgetRefusedImportsRetryWhenAnotherSheetStopsMatchingItsMedia) {
  struct Case {
    std::string label;
    std::string media;
    std::function<void(SVGDocument&)> stopMatching;
    std::function<void(SVGDocument&)> matchAgain;
  };
  const Case cases[] = {
      {"media attribute", "screen",
       [](SVGDocument& document) {
         document.querySelector("#big")->setAttribute("media", "print");
       },
       [](SVGDocument& document) {
         document.querySelector("#big")->setAttribute("media", "screen");
       }},
      {"canvas size", "(min-width: 50px)",
       [](SVGDocument& document) { document.setCanvasSize(40, 40); },
       [](SVGDocument& document) { document.setCanvasSize(100, 100); }},
      {"media settings", "(prefers-color-scheme: light)",
       [](SVGDocument& document) {
         document.setMediaSettings({.colorScheme = css::ColorScheme::Dark});
       },
       [](SVGDocument& document) {
         document.setMediaSettings({.colorScheme = css::ColorScheme::Light});
       }},
  };
  for (const Case& testCase : cases) {
    SCOPED_TRACE(testCase.label);
    SVGDocument document = parseWithRefusedImport("id='big' media='" + testCase.media + "'");
    document.setCanvasSize(100, 100);
    prepare(document);
    EXPECT_THAT(fill(document), Optional(kRed));

    testCase.stopMatching(document);
    prepare(document);
    EXPECT_THAT(fill(document), Optional(kGreen));

    testCase.matchAgain(document);
    prepare(document);
    EXPECT_THAT(fill(document), Optional(kRed));
  }
}

TEST_F(CssImportTest, ImportsInsideConditionalBlocksAreNeverFetched) {
  respond("theme.css", "rect { fill: red; }");
  std::string css;
  for (std::size_t depth = 0; depth < 64; ++depth) {
    css += "@media all {";
  }
  css += "@import 'theme.css';";
  css.append(64, '}');
  SVGDocument document =
      parse("<style>" + css + " rect { fill: green; }</style>" + std::string(kRect));
  prepare(document);
  EXPECT_THAT(state_->requests, IsEmpty());
  EXPECT_THAT(fill(document), Optional(kGreen));
}

TEST_F(CssImportTest, XmlStylesheetAndHtmlLinkLoadInDocumentOrder) {
  respond("pi.css", "rect { fill: red; }");
  respond("link.css", "rect { fill: blue; }");
  respond("later.css", "rect { fill: green; }");

  auto parseFull = [&](std::string_view xml,
                       ProcessingMode mode = ProcessingMode::DynamicInteractive) {
    SVGDocument::Settings settings;
    settings.resourceLoader = std::make_unique<RecordingResourceLoader>(state_);
    settings.processingMode = mode;
    ParseWarningSink parseWarnings;
    auto result = parser::SVGParser::ParseSVG(xml, parseWarnings, parser::SVGParser::Options(),
                                              std::move(settings));
    EXPECT_FALSE(result.hasError());
    return std::move(result.result());
  };

  // 1. <?xml-stylesheet?> before <svg> loads and applies.
  {
    SVGDocument doc = parseFull(
        "<?xml-stylesheet type='text/css' href='pi.css'?>"
        "<svg xmlns='http://www.w3.org/2000/svg' width='10' height='10'>"
        "<rect id='r' width='10' height='10'/></svg>");
    prepare(doc);
    EXPECT_THAT(fill(doc), Optional(kRed));
  }

  // 2. HTML-namespace <link rel="stylesheet"> loads and overrides earlier <?xml-stylesheet?>.
  {
    SVGDocument doc = parseFull(
        "<?xml-stylesheet type='text/css' href='pi.css'?>"
        "<svg xmlns='http://www.w3.org/2000/svg' width='10' height='10'>"
        "<link xmlns='http://www.w3.org/1999/xhtml' rel='stylesheet' href='link.css'/>"
        "<rect id='r' width='10' height='10'/></svg>");
    prepare(doc);
    EXPECT_THAT(fill(doc), Optional(kBlue));
  }

  // 3. Inline <style> after <link> overrides <link>, and later <link> overrides <style>.
  {
    SVGDocument doc = parseFull(
        "<?xml-stylesheet type='text/css' href='pi.css'?>"
        "<svg xmlns='http://www.w3.org/2000/svg' width='10' height='10'>"
        "<link xmlns='http://www.w3.org/1999/xhtml' rel='stylesheet' href='link.css'/>"
        "<style>rect { fill: red; }</style>"
        "<link xmlns='http://www.w3.org/1999/xhtml' rel='stylesheet' href='later.css'/>"
        "<rect id='r' width='10' height='10'/></svg>");
    prepare(doc);
    EXPECT_THAT(fill(doc), Optional(kGreen));
  }

  // 4. Non-CSS type, alternate, non-matching media, and SecureStatic are ignored/refused.
  {
    state_->requests.clear();
    SVGDocument doc = parseFull(
        "<?xml-stylesheet type='text/xsl' href='pi.css'?>"
        "<?xml-stylesheet type='text/css' href='pi.css' alternate='yes'?>"
        "<?xml-stylesheet type='text/css' href='pi.css' media='print'?>"
        "<svg xmlns='http://www.w3.org/2000/svg' width='10' height='10'>"
        "<link xmlns='http://www.w3.org/1999/xhtml' rel='alternate stylesheet' href='link.css'/>"
        "<link xmlns='http://www.w3.org/1999/xhtml' rel='stylesheet' media='print' "
        "href='link.css'/>"
        "<rect id='r' width='10' height='10' fill='green'/></svg>");
    prepare(doc);
    EXPECT_THAT(state_->requests, IsEmpty());
    EXPECT_THAT(fill(doc), Optional(kGreen));
  }

  {
    state_->requests.clear();
    SVGDocument doc = parseFull(
        "<?xml-stylesheet type='text/css' href='pi.css'?>"
        "<svg xmlns='http://www.w3.org/2000/svg' width='10' height='10'>"
        "<link xmlns='http://www.w3.org/1999/xhtml' rel='stylesheet' href='link.css'/>"
        "<rect id='r' width='10' height='10' fill='green'/></svg>",
        ProcessingMode::SecureStatic);
    prepare(doc);
    EXPECT_THAT(state_->requests, IsEmpty());
    EXPECT_THAT(fill(doc), Optional(kGreen));
  }
}

TEST_F(CssImportTest, XmlStylesheetRejectsExcessivePseudoAttributes) {
  respond("pi.css", "rect { fill: red; }");

  std::string pi = "<?xml-stylesheet type='text/css' href='pi.css'";
  for (int i = 0; i < 200; ++i) {
    pi += " a" + std::to_string(i) + "='1'";
  }
  pi += "?>";

  SVGDocument::Settings settings;
  settings.resourceLoader = std::make_unique<RecordingResourceLoader>(state_);
  settings.processingMode = ProcessingMode::DynamicInteractive;
  ParseWarningSink parseWarnings;
  auto result = parser::SVGParser::ParseSVG(
      pi + "<svg xmlns='http://www.w3.org/2000/svg' width='10' height='10'>"
           "<rect id='r' width='10' height='10' fill='green'/></svg>",
      parseWarnings, parser::SVGParser::Options(), std::move(settings));
  ASSERT_FALSE(result.hasError());

  SVGDocument doc = std::move(result.result());
  prepare(doc);
  EXPECT_THAT(state_->requests, IsEmpty());
  EXPECT_THAT(fill(doc), Optional(kGreen));
}

TEST_F(CssImportTest, HtmlLinkStylesheetRefreshesAfterDomAttributeEdits) {
  respond("a.css", "rect { fill: red; }");
  respond("b.css", "rect { fill: blue; }");

  SVGDocument::Settings settings;
  settings.resourceLoader = std::make_unique<RecordingResourceLoader>(state_);
  settings.processingMode = ProcessingMode::DynamicInteractive;
  ParseWarningSink parseWarnings;
  auto result = parser::SVGParser::ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg' width='10' height='10'>"
      "<link id='lnk' xmlns='http://www.w3.org/1999/xhtml' rel='stylesheet' href='a.css'/>"
      "<rect id='r' width='10' height='10' fill='green'/></svg>",
      parseWarnings, parser::SVGParser::Options(), std::move(settings));
  ASSERT_FALSE(result.hasError());

  SVGDocument doc = std::move(result.result());
  prepare(doc);
  EXPECT_THAT(fill(doc), Optional(kRed));

  auto link = doc.querySelector("#lnk");
  ASSERT_THAT(link, Optional(testing::_));

  // Changing `href` replaces the linked stylesheet.
  link->setAttribute("href", "b.css");
  prepare(doc);
  EXPECT_THAT(fill(doc), Optional(kBlue));

  // Changing `media` to a non-matching query deactivates the sheet; restoring reactivates it.
  link->setAttribute("media", "print");
  prepare(doc);
  EXPECT_THAT(fill(doc), Optional(kGreen));

  link->setAttribute("media", "all");
  prepare(doc);
  EXPECT_THAT(fill(doc), Optional(kBlue));

  // Non-CSS `type` deactivates the sheet; removing `type` restores default CSS handling.
  link->setAttribute("type", "text/plain");
  prepare(doc);
  EXPECT_THAT(fill(doc), Optional(kGreen));

  link->removeAttribute("type");
  prepare(doc);
  EXPECT_THAT(fill(doc), Optional(kBlue));

  // Changing or removing `rel` removes the linked stylesheet; restoring `rel="stylesheet"` re-adds
  // it.
  link->setAttribute("rel", "icon");
  prepare(doc);
  EXPECT_THAT(fill(doc), Optional(kGreen));

  link->setAttribute("rel", "stylesheet");
  prepare(doc);
  EXPECT_THAT(fill(doc), Optional(kBlue));

  link->removeAttribute("rel");
  prepare(doc);
  EXPECT_THAT(fill(doc), Optional(kGreen));
}

TEST_F(CssImportTest, XmlStylesheetRefreshesAfterIncrementalSourceEdits) {
  respond("a.css", "rect { fill: red; }");
  respond("b.css", "rect { fill: blue; }");

  SVGDocument::Settings settings;
  settings.resourceLoader = std::make_unique<RecordingResourceLoader>(state_);
  settings.processingMode = ProcessingMode::DynamicInteractive;
  ParseWarningSink parseWarnings;
  auto result = parser::SVGParser::ParseSVG(
      "<?xml-stylesheet type='text/css' media='all' href='a.css'?>"
      "<svg xmlns='http://www.w3.org/2000/svg' width='10' height='10'>"
      "<rect id='r' width='10' height='10' fill='green'/></svg>",
      parseWarnings, parser::SVGParser::Options(), std::move(settings));
  ASSERT_FALSE(result.hasError());

  SVGDocument doc = std::move(result.result());
  prepare(doc);
  EXPECT_THAT(fill(doc), Optional(kRed));

  auto replaceSubstring = [&](std::string_view needle, std::string_view replacement) {
    const std::size_t pos = doc.source().find(needle);
    ASSERT_NE(pos, std::string_view::npos);
    const xml::ApplySourceEditResult edit = doc.applySourceEdit(xml::XMLEditIntent{
        .range = SourceRange{FileOffset::Offset(pos), FileOffset::Offset(pos + needle.size())},
        .replacement = std::string(replacement),
        .sourceVersion = doc.sourceVersion(),
    });
    ASSERT_TRUE(edit.applied);
    ASSERT_FALSE(edit.diagnostic.has_value());
  };

  // 1. Editing `href` in place replaces the active stylesheet.
  replaceSubstring("a.css", "b.css");
  prepare(doc);
  EXPECT_THAT(fill(doc), Optional(kBlue));

  // 2. Editing `media` toggles the PI stylesheet.
  replaceSubstring("media='all'", "media='print'");
  prepare(doc);
  EXPECT_THAT(fill(doc), Optional(kGreen));

  replaceSubstring("media='print'", "media='all'");
  prepare(doc);
  EXPECT_THAT(fill(doc), Optional(kBlue));

  // 3. Editing `type` to non-CSS removes the PI stylesheet; restoring `text/css` re-attaches it.
  replaceSubstring("text/css", "text/xsl");
  prepare(doc);
  EXPECT_THAT(fill(doc), Optional(kGreen));

  replaceSubstring("text/xsl", "text/css");
  prepare(doc);
  EXPECT_THAT(fill(doc), Optional(kBlue));

  // 4. Clearing `href` removes the PI stylesheet; restoring `a.css` activates it again.
  replaceSubstring("href='b.css'", "href=''");
  prepare(doc);
  EXPECT_THAT(fill(doc), Optional(kGreen));

  replaceSubstring("href=''", "href='a.css'");
  prepare(doc);
  EXPECT_THAT(fill(doc), Optional(kRed));

  // 5. Inserting a PI inside `<svg>` (not in the prolog) must not activate its stylesheet.
  replaceSubstring("<rect", "<?xml-stylesheet type='text/css' href='b.css'?><rect");
  prepare(doc);
  EXPECT_THAT(fill(doc), Optional(kRed));
}

TEST_F(CssImportTest, DescendantHtmlLinkResynchronizesOnNamespaceDeclarationEdit) {
  respond("a.css", "rect { fill: red; }");

  SVGDocument::Settings settings;
  settings.resourceLoader = std::make_unique<RecordingResourceLoader>(state_);
  settings.processingMode = ProcessingMode::DynamicInteractive;
  ParseWarningSink parseWarnings;
  auto result = parser::SVGParser::ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg' xmlns:h='http://www.w3.org/1999/xhtml' "
      "width='10' height='10'>"
      "<g><h:link rel='stylesheet' href='a.css'/></g>"
      "<rect id='r' width='10' height='10' fill='green'/></svg>",
      parseWarnings, parser::SVGParser::Options(), std::move(settings));
  ASSERT_FALSE(result.hasError());

  SVGDocument doc = std::move(result.result());
  prepare(doc);
  EXPECT_THAT(fill(doc), Optional(kRed));

  // Changing `xmlns:h` on `<svg>` away from XHTML deactivates the descendant `<h:link>`.
  doc.svgElement().setAttribute(xml::XMLQualifiedNameRef("xmlns", "h"), "urn:other");
  prepare(doc);
  EXPECT_THAT(fill(doc), Optional(kGreen));

  // Restoring `xmlns:h` to XHTML re-activates the descendant `<h:link>`.
  doc.svgElement().setAttribute(xml::XMLQualifiedNameRef("xmlns", "h"),
                                "http://www.w3.org/1999/xhtml");
  prepare(doc);
  EXPECT_THAT(fill(doc), Optional(kRed));

  // Removing `xmlns:h` deactivates the descendant `<h:link>`.
  doc.svgElement().removeAttribute(xml::XMLQualifiedNameRef("xmlns", "h"));
  prepare(doc);
  EXPECT_THAT(fill(doc), Optional(kGreen));
}

TEST_F(CssImportTest, PrologXmlStylesheetWithCommentsIgnoresEpilogAndUpdatesOnSourceEdit) {
  respond("a.css", "rect { fill: red; }");
  respond("b.css", "rect { fill: blue; }");

  SVGDocument::Settings settings;
  settings.resourceLoader = std::make_unique<RecordingResourceLoader>(state_);
  settings.processingMode = ProcessingMode::DynamicInteractive;
  ParseWarningSink parseWarnings;
  auto result = parser::SVGParser::ParseSVG(
      "<!-- before --><?xml-stylesheet type='text/css' href='a.css'?><!-- after -->"
      "<svg xmlns='http://www.w3.org/2000/svg' width='10' height='10'>"
      "<rect id='r' width='10' height='10' fill='green'/></svg>"
      "<?xml-stylesheet type='text/css' href='b.css'?>",
      parseWarnings, parser::SVGParser::Options(), std::move(settings));
  ASSERT_FALSE(result.hasError());

  SVGDocument doc = std::move(result.result());
  prepare(doc);
  EXPECT_THAT(fill(doc), Optional(kRed));
  EXPECT_THAT(state_->requests, ElementsAre("a.css"));

  const std::size_t pos = doc.source().find("a.css");
  ASSERT_NE(pos, std::string_view::npos);
  const xml::ApplySourceEditResult edit = doc.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(pos), FileOffset::Offset(pos + 5)},
      .replacement = "b.css",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(edit.applied);
  ASSERT_FALSE(edit.diagnostic.has_value());

  prepare(doc);
  EXPECT_THAT(fill(doc), Optional(kBlue));
}

}  // namespace
}  // namespace donner::svg
