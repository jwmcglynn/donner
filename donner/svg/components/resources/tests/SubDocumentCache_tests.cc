#include "donner/svg/components/resources/SubDocumentCache.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <functional>
#include <latch>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/ThreadingConfig.h"
#include "donner/base/encoding/Base64.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/css/CSS.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/ParsedPayloadResourceBudget.h"
#include "donner/svg/components/filter/FilterComponent.h"
#include "donner/svg/components/resources/ResourceManagerContext.h"
#include "donner/svg/components/resources/SubDocumentAdmission.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/resources/NullResourceLoader.h"
#include "donner/svg/resources/UrlLoader.h"

namespace donner::svg::components {

class ResourceManagerContextTestPeer {
public:
  static size_t remainingResourceBytes(const ResourceManagerContext& context) {
    return context.remainingResourceBytes_;
  }

  static void setRemainingResourceBytes(ResourceManagerContext& context, size_t bytes) {
    context.remainingResourceBytes_ = bytes;
  }

  static size_t remainingResourceFetchAttempts(const ResourceManagerContext& context) {
    return context.remainingResourceFetchAttempts_;
  }

  static const LoadedImageComponent* getLoadedImageComponent(const ResourceManagerContext& context,
                                                             Entity entity) {
    return context.getLoadedImageComponent(entity);
  }

  static std::shared_ptr<ResourceLoaderInterface> loader(const ResourceManagerContext& context) {
    return context.loader_;
  }

  static bool externalFetchCacheEmpty(const ResourceManagerContext& context) {
    return context.externalFetchCache_.empty();
  }

  static size_t prechargedExternalBytesCount(const ResourceManagerContext& context) {
    return context.prechargedExternalBytes_.size();
  }

  static size_t inFlightReservedFetchAttempts(const ResourceManagerContext& context) {
    return context.inFlightReservedFetchAttempts_;
  }

  static bool failedImageUrlsEmpty(const ResourceManagerContext& context) {
    return context.failedImageUrls_.empty();
  }
};

namespace {

FontSourceVerdict AcceptAnyFont(const css::FontFaceSource& /*source*/) {
  return FontSourceVerdict::Font;
}

SVGDocument MakeDocumentWithCanvas(int size) {
  SVGDocument document;
  document.setCanvasSize(size, size);
  return document;
}

SubDocumentCache::ParseCallback MakeDocumentCallback(int size) {
  return [size](const std::vector<uint8_t>& /*content*/,
                ParseWarningSink& /*warningSink*/) -> std::optional<SVGDocumentHandle> {
    return MakeDocumentWithCanvas(size).handle();
  };
}

SubDocumentCache::ParseCallback MakeFailingCallback() {
  return [](const std::vector<uint8_t>& /*content*/,
            ParseWarningSink& warningSink) -> std::optional<SVGDocumentHandle> {
    ParseDiagnostic err;
    err.reason = "Parse failed";
    warningSink.add(std::move(err));
    return std::nullopt;
  };
}

SubDocumentCache::ParseCallback MakeProductionSvgParseCallback(int& parseCount) {
  return [&parseCount](const std::vector<uint8_t>& data,
                       ParseWarningSink& warnings) -> std::optional<SVGDocumentHandle> {
    ++parseCount;
    SVGDocument::Settings settings;
    settings.processingMode = ProcessingMode::SecureStatic;
    const std::string_view source(reinterpret_cast<const char*>(data.data()), data.size());
    auto result = parser::SVGParser::ParseSVG(source, warnings, parser::SVGParser::Options(),
                                              std::move(settings));
    if (result.hasError()) {
      warnings.add(ParseDiagnostic(result.error()));
      return std::nullopt;
    }
    return result.result().handle();
  };
}

/// A file with \p count `<view>` elements, with the ids `v0`, `v1` and so on.
std::string SvgWithViews(int count) {
  std::string source = "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 8 8'>";
  for (int i = 0; i < count; ++i) {
    source += "<view id='v" + std::to_string(i) + "' viewBox='0 0 4 4'/>";
  }
  return source + "</svg>";
}

constexpr std::string_view kTinyPngDataUrl =
    "data:image/png;base64,"
    "iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAYAAABytg0kAAAAEUlEQVR42mP4z8DwH4QZYAwAR8oH+"
    "Rq28akAAAAASUVORK5CYII=";

// gzip-compressed "<svg xmlns='http://www.w3.org/2000/svg'></svg>"
constexpr std::array<uint8_t, 62> kGzipSvg = {
    0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x03, 0xb3, 0x29, 0x2e, 0x4b, 0x57, 0xa8,
    0xc8, 0xcd, 0xc9, 0x2b, 0xb6, 0x55, 0xcf, 0x28, 0x29, 0x29, 0xb0, 0xd2, 0xd7, 0x2f, 0x2f, 0x2f,
    0xd7, 0x2b, 0x37, 0xd6, 0xcb, 0x2f, 0x4a, 0xd7, 0x37, 0x32, 0x30, 0x30, 0xd0, 0x07, 0xaa, 0x50,
    0xb7, 0xb3, 0x01, 0x51, 0x76, 0x00, 0xf7, 0xa3, 0x84, 0x65, 0x2e, 0x00, 0x00, 0x00};

constexpr std::string_view kExpandedSvg = "<svg xmlns='http://www.w3.org/2000/svg'></svg>";

// gzip-compressed kGzipSvg. The outer layer expands to another gzip stream, not XML.
constexpr std::array<uint8_t, 81> kNestedGzipSvg = {
    0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0xff, 0x93, 0xef, 0xe6, 0x60,
    0x00, 0x01, 0x26, 0xe6, 0xcd, 0x9a, 0x7a, 0xde, 0xe1, 0x2b, 0x4e, 0x9c, 0x3d, 0xa9,
    0xbd, 0x2d, 0xf4, 0xbc, 0x86, 0xa6, 0xe6, 0x86, 0x4b, 0xd7, 0xf5, 0xf5, 0xf5, 0xaf,
    0x6b, 0x9b, 0x5f, 0x3b, 0xad, 0xef, 0x75, 0xdd, 0xdc, 0xc8, 0xc0, 0xe0, 0x02, 0xfb,
    0xaa, 0x80, 0xed, 0x9b, 0x19, 0x03, 0xcb, 0x18, 0xbe, 0x2f, 0x6e, 0x49, 0xd5, 0x03,
    0xea, 0x02, 0x00, 0xe6, 0x0f, 0x43, 0x99, 0x3e, 0x00, 0x00, 0x00};

std::vector<uint8_t> GzipSvgBytes() {
  return {kGzipSvg.begin(), kGzipSvg.end()};
}

constexpr std::string_view kValidWoffBase64 =
    "d09GRk9UVE8AAAVAAAkAAAAAB0AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAABDRkYgAAADXAAAAdEAAAIu"
    "idw6/09TLzIAAAFAAAAARQAAAGB9nYChY21hcAAAAvwAAABMAAAA5gCvAdxoZWFkAAAA4AAAADYAAAA2"
    "+lXhk2hoZWEAAAEYAAAAIAAAACQL+QhvaG10eAAABTAAAAAQAAAAEBfXAMhtYXhwAAABOAAAAAYAAAAG"
    "AARQAG5hbWUAAAGIAAABcQAAApcq8MrgcG9zdAAAA0gAAAATAAAAIP+4ADIAAQAAAAEAAETkSHhfDzz1"
    "AAMD6AAAAADJHRikAAAAAMkhhVMAZP/2CJwCxgAAAAMAAgAAAAAAAHicY2BkYGB695+NgZOTgSGFIYVj"
    "DgNQBAWwAABbPwN6AABQAAAEAAB4nGNgYf3KOIGBlYGBqYspgoGBwRtCM8YxGDHqMKACRmSOX35eKuMB"
    "BgWGAKZ3/9kYGJhfMAA5EDWMX5jeMYC5ACTpDDIAAAB4nI1SvU7CUBg95d9BF42Dg7mTkzSFhACpG7Q4"
    "QCFA6Ayk/AToJaUw+A4mvoO7b8AT+FKetleCxsF7k+Z85+9+QwFc4QMaoqPhMv5GJ4U8pwSncY8bhTNn"
    "niyeUVY4h2u8KFzALV6Z0jIXZO7wrnCKbx0VTuMJnwpn8KDlFc7iTSsqnDvjC3jUjm7XtsXQ24WiYdt9"
    "b75fj4OSbhiG6UjfMyM5UikWlTrygt1S+iJx9QbCMBK4kOFU+odI0CtVczNeeTKc6evlpEymXKrVK6Jp"
    "jax2t9exnOEf1a43saUf7oQrg9XSn4tWIPdbuOjC5hUYwsMOIVEjZvqc59hjjTEClKDDiK8JBxI+VfOU"
    "/s4myeKv7P9cI04B9WXcLn682MOATITP2QWdIaax/3BK6KigSnXD1hU7I8+M7JrNE/4AiadMdw11egWa"
    "sPi6hTb37KFD5HBXl9kJ94zaQ+4lyEhuuGKPz70FWpwk999+AX0lb34AAAB4nGNgYGBmgGAZBkYGEPAB"
    "8hjBfBYGAyDNAYRMQFqBwY0h4P9/BOv/w/97/m+G6gIBNoZZQJKTwQMuhpDDB4hTRRxgwiLGDABzRQyF"
    "eJxjYGYAg/9bGYwYsAAALMIB6gB4nGNkYGFhYGRkFAn3d3MLSS0ucXZz0w1KTS/NSSwCiSv+4Gf4Ic30"
    "Q4b5hyzL+25ZBgaOOT+bWL9z8E//sU3oO78gAzMjo5iyJki7Aki/AtAABagBKIJ++UW5iTkMQEOBmEGd"
    "wZCBhQnIYGJgZkhinM3Hp/pzudiq79ys3+PZVv8GUl1svzN/BrD+3gOk/waw/ikU+974veN753ez353f"
    "xb5v/m7xZwGbDJvR3wDRH7O+e/xe+2PO70a23w+A/O+NPwOA7D9uvyNEj/+uYP3Nw8an8EPu+zHR77oP"
    "735n/85ueve3rvzvXTXP/hoZ1HzfO0vt+3a2nzy/t4vWfF8xy4P996Sfbqz1bL/z/zxldSuKzQ+Qbqv5"
    "Pn1WIZtHxtpLS+W3fedg/V7DdvN3IeuP1z+9RfMb2lprS+PX2kr/FjBwUtTZ7/1d3U/+u1D4yngbKauQ"
    "SCsVs4vfbarkan5PnMW2sH/GrLk7Vqe9lf4u9vzud4572Wd/O16R/82zN2vbZalL+/bcfXpG/zf3DLlZ"
    "38vY/n36nSz6mzvKR1vO8gfDXbbXe3x+c8t/P3NA9DvD76OsvwvZZFh7fsTT0AV83d1sP5tEgBHPmSYK"
    "ANvV9+MAAAAC7gAAAu4AAAkAAGQI+wBk";

namespace {

std::string SvgContainingDataImage(std::string_view child) {
  const std::vector<uint8_t> bytes(child.begin(), child.end());
  return "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'>"
         "<image width='8' height='8' href='data:image/svg+xml;base64," +
         EncodeBase64Data(bytes) + "'/></svg>";
}

SVGDocument ParseSecureDataDocument(std::string_view source) {
  SVGDocument::Settings settings;
  settings.processingMode = ProcessingMode::SecureStatic;
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(source, warnings, parser::SVGParser::Options(),
                                            std::move(settings));
  if (parsed.hasError()) {
    ADD_FAILURE() << parsed.error();
    return SVGDocument();
  }
  return std::move(parsed.result());
}

SVGDocumentHandle LoadOnlySvgImage(SVGDocument& document, ParseWarningSink& warnings) {
  const DocumentWriteAccess access = document.writeAccess();
  document.registry().ctx().get<ResourceManagerContext>().loadResources(warnings, AcceptAnyFont);
  const auto image = document.querySelector("image");
  if (!image) {
    ADD_FAILURE() << "The fixture must retain its image element";
    return {};
  }
  const auto* loaded = image->entityHandle().try_get<LoadedSVGImageComponent>();
  return loaded ? loaded->subDocument : SVGDocumentHandle{};
}

constexpr std::string_view kEmptySvg = "<svg xmlns='http://www.w3.org/2000/svg'/>";

}  // namespace

TEST(SubDocumentCacheFamilyTest, RootDocumentLimitIncludesNestedDataDescendants) {
  auto root = ParseSecureDataDocument(SvgContainingDataImage(SvgContainingDataImage(kEmptySvg)));
  auto& rootCache = root.registry().ctx().emplace<SubDocumentCache>(SubDocumentCache::Limits{
      .maximumDocuments = 1,
  });
  ParseWarningSink warnings;
  auto first = LoadOnlySvgImage(root, warnings);
  ASSERT_TRUE(first);
  auto child = SVGDocument::CreateFromHandle(first);
  const DocumentWriteAccess access = child.writeAccess();
  EXPECT_EQ(child.registry().ctx().get<DocumentResourceFamilyContext>().budget,
            root.registry().ctx().get<DocumentResourceFamilyContext>().budget);
  EXPECT_EQ(rootCache.size(), 1u);
  EXPECT_FALSE(LoadOnlySvgImage(child, warnings));
  EXPECT_EQ(child.registry().ctx().get<SubDocumentCache>().size(), 0u);
}

TEST(SubDocumentCacheFamilyTest, RootEntityLimitIncludesRootAndNestedDataDescendants) {
  const std::string childSource = SvgContainingDataImage(kEmptySvg);
  auto root = ParseSecureDataDocument(SvgContainingDataImage(childSource));
  auto probe = ParseSecureDataDocument(childSource);
  const size_t rootEntities = root.registry().storage<Entity>().size();
  const size_t childEntities = probe.registry().storage<Entity>().size();
  ASSERT_GT(rootEntities, 0u);
  ASSERT_GT(childEntities, 0u);
  ASSERT_LT(rootEntities + childEntities, 16u);
  auto& rootCache = root.registry().ctx().emplace<SubDocumentCache>(SubDocumentCache::Limits{
      .maximumAggregateEntities = rootEntities + childEntities,
  });
  ParseWarningSink warnings;
  auto first = LoadOnlySvgImage(root, warnings);
  ASSERT_TRUE(first);
  EXPECT_EQ(rootCache.securityStats().entities, childEntities);
  auto child = SVGDocument::CreateFromHandle(first);
  const DocumentWriteAccess access = child.writeAccess();
  EXPECT_FALSE(LoadOnlySvgImage(child, warnings));
  EXPECT_EQ(child.registry().ctx().get<SubDocumentCache>().size(), 0u);
}

TEST(SubDocumentCacheFamilyTest, RootParseAttemptLimitAppliesBeforeNestedCallback) {
  auto root = ParseSecureDataDocument(SvgContainingDataImage(SvgContainingDataImage(kEmptySvg)));
  auto& rootCache = root.registry().ctx().emplace<SubDocumentCache>(SubDocumentCache::Limits{
      .maximumParseAttempts = 1,
  });
  ParseWarningSink warnings;
  auto first = LoadOnlySvgImage(root, warnings);
  ASSERT_TRUE(first);
  ASSERT_EQ(rootCache.securityStats().parseAttempts, 1u);
  ASSERT_FALSE(warnings.hasWarnings());
  auto child = SVGDocument::CreateFromHandle(first);
  const DocumentWriteAccess access = child.writeAccess();
  int nestedCalls = 0;
  child.registry().ctx().get<ResourceManagerContext>().setSvgParseCallback(
      [&nestedCalls](const std::vector<uint8_t>&,
                     ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        ++nestedCalls;
        return std::nullopt;
      });
  EXPECT_FALSE(LoadOnlySvgImage(child, warnings));
  EXPECT_EQ(nestedCalls, 0);
  EXPECT_EQ(child.registry().ctx().get<SubDocumentCache>().securityStats().parseAttempts, 0u);
}

TEST(SubDocumentCacheFamilyTest, CacheHitPreservesAttemptForNestedDataChild) {
  auto root = ParseSecureDataDocument(SvgContainingDataImage(SvgContainingDataImage(kEmptySvg)));
  auto& rootCache = root.registry().ctx().emplace<SubDocumentCache>(SubDocumentCache::Limits{
      .maximumParseAttempts = 2,
  });
  ParseWarningSink warnings;
  auto first = LoadOnlySvgImage(root, warnings);
  ASSERT_TRUE(first);
  const auto image = root.querySelector("image");
  ASSERT_TRUE(image);
  const auto& href = image->entityHandle().get<ImageComponent>().href;
  int cacheHitCalls = 0;
  const auto cached = rootCache.getOrParse(
      href, {},
      [&cacheHitCalls](const std::vector<uint8_t>&,
                       ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        ++cacheHitCalls;
        return std::nullopt;
      },
      warnings);
  ASSERT_TRUE(cached);
  EXPECT_EQ(*cached, first);
  EXPECT_EQ(cacheHitCalls, 0);
  EXPECT_EQ(rootCache.securityStats().parseAttempts, 1u);
  auto child = SVGDocument::CreateFromHandle(first);
  const DocumentWriteAccess access = child.writeAccess();
  EXPECT_TRUE(LoadOnlySvgImage(child, warnings));
  EXPECT_EQ(child.registry().ctx().get<SubDocumentCache>().securityStats().parseAttempts, 1u);
}

TEST(SubDocumentCacheFamilyTest, RootPayloadLimitIncludesNestedDataDescendants) {
  const std::string childSource = SvgContainingDataImage(kEmptySvg);
  auto root = ParseSecureDataDocument(SvgContainingDataImage(childSource));
  auto probe = ParseSecureDataDocument(childSource);
  const size_t rootPayload =
      root.registry().ctx().get<ParsedPayloadResourceBudget>().securityStats().retainedBytes;
  const size_t childPayload =
      probe.registry().ctx().get<ParsedPayloadResourceBudget>().securityStats().retainedBytes;
  ASSERT_GT(rootPayload, 0u);
  ASSERT_GT(childPayload, 0u);
  ASSERT_LT(rootPayload + childPayload, 128u * 1024u);
  auto& rootCache = root.registry().ctx().emplace<SubDocumentCache>(SubDocumentCache::Limits{
      .maximumAggregatePayloadBytes = rootPayload + childPayload,
  });
  ParseWarningSink warnings;
  auto first = LoadOnlySvgImage(root, warnings);
  ASSERT_TRUE(first);
  EXPECT_EQ(rootCache.securityStats().payloadBytes, childPayload);
  auto child = SVGDocument::CreateFromHandle(first);
  const DocumentWriteAccess access = child.writeAccess();
  EXPECT_FALSE(LoadOnlySvgImage(child, warnings));
  EXPECT_EQ(child.registry().ctx().get<SubDocumentCache>().size(), 0u);
}

TEST(SubDocumentCacheFamilyTest, AdmissionTakesTheAccessOfEveryNestedDocument) {
  if (!kThreadingEnabled) {
    GTEST_SKIP() << "Documents have no locks without threading";
  }
  auto root = ParseSecureDataDocument(SvgContainingDataImage(SvgContainingDataImage(kEmptySvg)));
  ParseWarningSink warnings;
  const SVGDocumentHandle child = LoadOnlySvgImage(root, warnings);
  ASSERT_THAT(child, testing::NotNull());
  auto childDocument = SVGDocument::CreateFromHandle(child);
  const SVGDocumentHandle nested = LoadOnlySvgImage(childDocument, warnings);
  ASSERT_THAT(nested, testing::NotNull());
  child->resetAccessDiagnostics();
  nested->resetAccessDiagnostics();
  const RcString href = root.querySelector("image")->entityHandle().get<ImageComponent>().href;
  EXPECT_THAT(root.registry().ctx().get<SubDocumentCache>().get(href),
              testing::Optional(testing::Eq(child)));
  EXPECT_THAT(child->accessDiagnostics().writeLocksAcquired, testing::Eq(1u));
  EXPECT_THAT(nested->accessDiagnostics().writeLocksAcquired, testing::Eq(1u));
}

TEST(SubDocumentCacheTest, GetOrParseCachesResult) {
  SubDocumentCache cache;
  const std::vector<uint8_t> content{'h', 'e', 'l', 'l', 'o'};

  int parseCount = 0;
  auto callback = [&parseCount](
                      const std::vector<uint8_t>& /*data*/,
                      ParseWarningSink& /*warningSink*/) -> std::optional<SVGDocumentHandle> {
    ++parseCount;
    return MakeDocumentWithCanvas(101).handle();
  };

  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  auto first = cache.getOrParse("test.svg", content, callback, disabledSink);
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(SVGDocument::CreateFromHandle(*first).canvasSize(), Vector2i(101, 101));
  EXPECT_EQ(parseCount, 1);

  auto second = cache.getOrParse("test.svg", content, callback, disabledSink);
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(*first, *second);
  EXPECT_EQ(parseCount, 1);
  EXPECT_EQ(cache.size(), 1u);
}

TEST(SubDocumentCacheTest, DifferentUrlsCachedSeparately) {
  SubDocumentCache cache;
  const std::vector<uint8_t> contentA{'a'};
  const std::vector<uint8_t> contentB{'b'};

  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  auto a = cache.getOrParse("a.svg", contentA, MakeDocumentCallback(201), disabledSink);
  auto b = cache.getOrParse("b.svg", contentB, MakeDocumentCallback(202), disabledSink);

  ASSERT_TRUE(a.has_value());
  ASSERT_TRUE(b.has_value());
  EXPECT_NE(*a, *b);
  EXPECT_EQ(SVGDocument::CreateFromHandle(*a).canvasSize(), Vector2i(201, 201));
  EXPECT_EQ(SVGDocument::CreateFromHandle(*b).canvasSize(), Vector2i(202, 202));
  EXPECT_EQ(cache.size(), 2u);
}

TEST(SubDocumentCacheTest, GetReturnsNullForMissing) {
  SubDocumentCache cache;
  EXPECT_FALSE(cache.get("nonexistent.svg").has_value());
}

TEST(SubDocumentCacheTest, GetReturnsCachedDocument) {
  SubDocumentCache cache;
  const std::vector<uint8_t> content{'x'};

  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  auto parsed = cache.getOrParse("x.svg", content, MakeDocumentCallback(301), disabledSink);
  ASSERT_TRUE(parsed.has_value());

  auto result = cache.get("x.svg");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(SVGDocument::CreateFromHandle(*result).canvasSize(), Vector2i(301, 301));
}

TEST(SubDocumentCacheTest, ParseFailureReturnsNull) {
  SubDocumentCache cache;
  const std::vector<uint8_t> content{'x'};

  ParseWarningSink warnings;
  auto result = cache.getOrParse("fail.svg", content, MakeFailingCallback(), warnings);

  EXPECT_FALSE(result.has_value());
  EXPECT_TRUE(warnings.hasWarnings());
  EXPECT_EQ(cache.size(), 0u);
}

TEST(SubDocumentCacheTest, ParseFailureIsNegativeCached) {
  SubDocumentCache cache;
  const std::vector<uint8_t> content{'x'};
  int parseCount = 0;
  const auto callback = [&parseCount](const std::vector<uint8_t>&,
                                      ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
    ++parseCount;
    return std::nullopt;
  };
  ParseWarningSink warnings;

  EXPECT_FALSE(cache.getOrParse("bad.svg", content, callback, warnings).has_value());
  EXPECT_FALSE(cache.getOrParse("bad.svg", content, callback, warnings).has_value());
  EXPECT_EQ(parseCount, 1);
  EXPECT_TRUE(cache.isRejected("bad.svg"));
  EXPECT_EQ(cache.securityStats().negativeCacheHits, 1u);
}

TEST(SubDocumentCacheTest, NegativeCacheLatchesAfterBoundedEntries) {
  SubDocumentCache cache;
  for (size_t index = 0; index <= 256; ++index) {
    const std::string url = "bad-" + std::to_string(index) + ".svg";
    cache.rememberFailure(RcString(std::string_view(url)));
  }

  EXPECT_TRUE(cache.isRejected("never-seen.svg"));
}

TEST(SubDocumentCacheTest, EnforcesAggregateEntityBudget) {
  SubDocumentCache cache(SubDocumentCache::Limits{
      .maximumDocuments = 4,
      .maximumParseAttempts = 4,
      .maximumAggregateEntities = 10,
  });
  cache.setRootEntityCount(4);
  const std::vector<uint8_t> content{'x'};
  int parseCount = 0;
  const SubDocumentCache::ParseCallback callback =
      [&parseCount](const std::vector<uint8_t>&,
                    ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
    ++parseCount;
    SVGDocument document;
    for (int i = 0; i < 4; ++i) {
      (void)document.registry().create();
    }
    return document.handle();
  };

  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  EXPECT_TRUE(cache.getOrParse("one.svg", content, callback, disabledSink).has_value());
  EXPECT_FALSE(cache.getOrParse("two.svg", content, callback, disabledSink).has_value());
  EXPECT_EQ(parseCount, 2);
  EXPECT_EQ(cache.securityStats().documents, 1u);
  EXPECT_EQ(cache.securityStats().entities, 5u);
  EXPECT_TRUE(cache.securityStats().rejected);
}

TEST(SubDocumentCacheTest, EnforcesAggregateParsedPayloadBudget) {
  SubDocumentCache cache(SubDocumentCache::Limits{
      .maximumDocuments = 4,
      .maximumParseAttempts = 4,
      .maximumAggregateEntities = 100,
      .maximumAggregatePayloadBytes = 10,
  });
  ParseWarningSink warnings;
  const SubDocumentCache::ParseCallback callback =
      [](const std::vector<uint8_t>&, ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
    SVGDocument document;
    auto& budget = document.registry().ctx().emplace<ParsedPayloadResourceBudget>(
        ParsedPayloadResourceBudget::Limits{.maximumRetainedBytes = 64});
    EXPECT_TRUE(budget.reserve(6, ParsedPayloadResourceBudget::Category::Attribute));
    return document.handle();
  };

  EXPECT_TRUE(cache.getOrParse("one.svg", {}, callback, warnings));
  EXPECT_FALSE(cache.getOrParse("two.svg", {}, callback, warnings));
  EXPECT_EQ(cache.securityStats().documents, 1u);
  EXPECT_EQ(cache.securityStats().payloadBytes, 6u);
  EXPECT_TRUE(cache.securityStats().rejected);
}

TEST(SubDocumentCacheTest, RecursionDetection) {
  SubDocumentCache cache;
  const std::vector<uint8_t> content{'r'};

  ParseWarningSink warnings;
  bool recursionDetected = false;

  SubDocumentCache::ParseCallback recursiveCallback =
      [&cache, &content, &recursionDetected](
          const std::vector<uint8_t>& /*data*/,
          ParseWarningSink& warningSink) -> std::optional<SVGDocumentHandle> {
    auto nested = cache.getOrParse("circular.svg", content, MakeDocumentCallback(401), warningSink);
    if (!nested.has_value()) {
      recursionDetected = true;
    }
    return MakeDocumentWithCanvas(402).handle();
  };

  auto result = cache.getOrParse("circular.svg", content, recursiveCallback, warnings);

  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(SVGDocument::CreateFromHandle(*result).canvasSize(), Vector2i(402, 402));
  EXPECT_TRUE(recursionDetected);

  bool hasCircularWarning = false;
  for (const auto& warning : warnings.warnings()) {
    if (std::string_view(warning.reason).find("Circular") != std::string_view::npos) {
      hasCircularWarning = true;
      break;
    }
  }
  EXPECT_TRUE(hasCircularWarning);
}

TEST(SubDocumentCacheTest, IsLoadingDuringParse) {
  SubDocumentCache cache;
  const std::vector<uint8_t> content{'t'};

  bool wasLoadingDuringParse = false;
  SubDocumentCache::ParseCallback callback =
      [&cache, &wasLoadingDuringParse](
          const std::vector<uint8_t>& /*data*/,
          ParseWarningSink& /*warningSink*/) -> std::optional<SVGDocumentHandle> {
    wasLoadingDuringParse = cache.isLoading("test.svg");
    return MakeDocumentWithCanvas(501).handle();
  };

  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  EXPECT_FALSE(cache.isLoading("test.svg"));
  cache.getOrParse("test.svg", content, callback, disabledSink);
  EXPECT_TRUE(wasLoadingDuringParse);
  EXPECT_FALSE(cache.isLoading("test.svg"));
}

TEST(SubDocumentCacheTest, IndirectRecursionDetection) {
  SubDocumentCache cache;
  const std::vector<uint8_t> contentA{'a'};
  const std::vector<uint8_t> contentB{'b'};

  ParseWarningSink warnings;
  bool bTriedToLoadA = false;

  SubDocumentCache::ParseCallback callbackA;
  SubDocumentCache::ParseCallback callbackB =
      [&cache, &contentA, &bTriedToLoadA, &callbackA](
          const std::vector<uint8_t>& /*data*/,
          ParseWarningSink& warningSink) -> std::optional<SVGDocumentHandle> {
    auto result = cache.getOrParse("a.svg", contentA, callbackA, warningSink);
    bTriedToLoadA = !result.has_value();
    return MakeDocumentWithCanvas(601).handle();
  };

  callbackA = [&cache, &contentB, &callbackB](
                  const std::vector<uint8_t>& /*data*/,
                  ParseWarningSink& warningSink) -> std::optional<SVGDocumentHandle> {
    cache.getOrParse("b.svg", contentB, callbackB, warningSink);
    return MakeDocumentWithCanvas(602).handle();
  };

  auto result = cache.getOrParse("a.svg", contentA, callbackA, warnings);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(SVGDocument::CreateFromHandle(*result).canvasSize(), Vector2i(602, 602));
  EXPECT_TRUE(bTriedToLoadA);
}

class TestResourceLoader : public ResourceLoaderInterface {
public:
  using FetchCallback = std::function<void()>;

  explicit TestResourceLoader(FetchCallback fetchCallback = {})
      : fetchCallback_(std::move(fetchCallback)) {}

  std::variant<std::vector<uint8_t>, ResourceLoaderError> fetchExternalResource(
      std::string_view url) override {
    if (fetchCallback_) {
      fetchCallback_();
    }

    auto it = files_.find(std::string(url));
    if (it != files_.end()) {
      return it->second;
    }
    return ResourceLoaderError::NotFound;
  }

  void addFile(std::string url, std::vector<uint8_t> content) {
    files_[std::move(url)] = std::move(content);
  }

private:
  FetchCallback fetchCallback_;
  std::unordered_map<std::string, std::vector<uint8_t>> files_;
};

class ResourceManagerContextTest : public testing::Test {
protected:
  void SetUp() override {
    resourceManager_ = &registry_.ctx().emplace<ResourceManagerContext>(registry_);
  }

  void setResourceLoader(std::unique_ptr<ResourceLoaderInterface> loader) {
    resourceManager_->setResourceLoader(std::move(loader));
  }

  void setSvgParseCallback(SubDocumentCache::ParseCallback callback) {
    resourceManager_->setSvgParseCallback(std::move(callback));
  }

  void setProcessingMode(ProcessingMode mode) { resourceManager_->setProcessingMode(mode); }

  Entity addImage(std::string_view href) {
    Entity entity = registry_.create();
    registry_.emplace<ImageComponent>(entity, ImageComponent{RcString(href)});
    return entity;
  }

  Registry registry_;
  ResourceManagerContext* resourceManager_ = nullptr;
};

TEST_F(ResourceManagerContextTest, LoadExternalSVGNoResourceLoader) {
  setSvgParseCallback(
      [](const std::vector<uint8_t>&, ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        return MakeDocumentWithCanvas(701).handle();
      });

  ParseWarningSink warnings;
  auto result = resourceManager_->loadExternalSVG("test.svg", warnings);

  EXPECT_FALSE(result.has_value());
  EXPECT_TRUE(warnings.hasWarnings());
}

TEST_F(ResourceManagerContextTest, LoadExternalSVGNoParseCallback) {
  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("test.svg", {'<', 's', 'v', 'g', '>'});
  setResourceLoader(std::move(loader));

  ParseWarningSink warnings;
  auto result = resourceManager_->loadExternalSVG("test.svg", warnings);

  EXPECT_FALSE(result.has_value());
  EXPECT_TRUE(warnings.hasWarnings());
}

TEST_F(ResourceManagerContextTest, LoadExternalSVGSecureModeBlocked) {
  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("test.svg", {'<', 's', 'v', 'g', '>'});
  setResourceLoader(std::move(loader));
  setSvgParseCallback(
      [](const std::vector<uint8_t>&, ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        return MakeDocumentWithCanvas(702).handle();
      });
  setProcessingMode(ProcessingMode::SecureStatic);

  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  auto result = resourceManager_->loadExternalSVG("test.svg", disabledSink);
  EXPECT_FALSE(result.has_value());
}

TEST_F(ResourceManagerContextTest, LoadExternalSVGFileNotFound) {
  auto loader = std::make_unique<TestResourceLoader>();
  setResourceLoader(std::move(loader));
  setSvgParseCallback(
      [](const std::vector<uint8_t>&, ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        return MakeDocumentWithCanvas(703).handle();
      });

  ParseWarningSink warnings;
  auto result = resourceManager_->loadExternalSVG("missing.svg", warnings);

  EXPECT_FALSE(result.has_value());
  EXPECT_TRUE(warnings.hasWarnings());
}

TEST_F(ResourceManagerContextTest, LoadExternalSVGFileFailureIsNegativeCached) {
  int fetchCount = 0;
  auto loader = std::make_unique<TestResourceLoader>([&fetchCount]() { ++fetchCount; });
  setResourceLoader(std::move(loader));
  setSvgParseCallback(MakeDocumentCallback(703));

  ParseWarningSink warnings;
  EXPECT_FALSE(resourceManager_->loadExternalSVG("missing.svg", warnings).has_value());
  EXPECT_FALSE(resourceManager_->loadExternalSVG("missing.svg", warnings).has_value());

  EXPECT_EQ(fetchCount, 1);
  EXPECT_TRUE(registry_.ctx().get<SubDocumentCache>().isRejected("missing.svg"));
}

TEST_F(ResourceManagerContextTest, ReplacingLoaderClearsNegativeResourceCache) {
  setResourceLoader(std::make_unique<TestResourceLoader>());
  setSvgParseCallback(MakeDocumentCallback(704));
  ParseWarningSink warnings;
  EXPECT_FALSE(resourceManager_->loadExternalSVG("later.svg", warnings).has_value());

  auto replacement = std::make_unique<TestResourceLoader>();
  replacement->addFile("later.svg", {'<', 's', 'v', 'g', '/', '>'});
  setResourceLoader(std::move(replacement));

  EXPECT_TRUE(resourceManager_->loadExternalSVG("later.svg", warnings).has_value());
}

TEST_F(ResourceManagerContextTest, FailedExternalSvgProbeDoesNotSuppressRasterImage) {
  NullResourceLoader nullLoader;
  UrlLoader dataUrlLoader(nullLoader);
  auto decoded = dataUrlLoader.fromUri(kTinyPngDataUrl);
  ASSERT_TRUE(std::holds_alternative<UrlLoader::Result>(decoded));

  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("shared.png", std::get<UrlLoader::Result>(std::move(decoded)).data);
  setResourceLoader(std::move(loader));
  int parseCount = 0;
  setSvgParseCallback(MakeProductionSvgParseCallback(parseCount));

  ParseWarningSink warnings;
  EXPECT_FALSE(resourceManager_->loadExternalSVG("shared.png", warnings).has_value());
  const Entity image = addImage("shared.png");
  resourceManager_->loadResources(warnings, AcceptAnyFont);

  EXPECT_EQ(parseCount, 1);
  ASSERT_TRUE(registry_.all_of<LoadedImageComponent>(image));
  EXPECT_TRUE(registry_.get<LoadedImageComponent>(image).image.has_value());
}

TEST_F(ResourceManagerContextTest, RejectsOversizedExternalSvgUrlBeforeCacheOrCallback) {
  int fetchCount = 0;
  setResourceLoader(std::make_unique<TestResourceLoader>([&fetchCount]() { ++fetchCount; }));
  setSvgParseCallback(
      [](const std::vector<uint8_t>&, ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        ADD_FAILURE() << "oversized URL reached the SVG parser callback";
        return std::nullopt;
      });

  ParseWarningSink warnings;
  const std::string oversized(UrlLoader::kMaximumExternalUriSize + 1, 'a');
  EXPECT_FALSE(resourceManager_->loadExternalSVG(oversized, warnings).has_value());
  EXPECT_EQ(fetchCount, 0);
  EXPECT_EQ(resourceManager_->fetchSecurityStats().attempts, 0u);
  EXPECT_TRUE(resourceManager_->fetchSecurityStats().rejected);
  ASSERT_TRUE(warnings.hasWarnings());
  EXPECT_LT(warnings.warnings().front().reason.size(), 256u);
}

TEST_F(ResourceManagerContextTest, LoadExternalSVGSuccess) {
  auto loader = std::make_unique<TestResourceLoader>();
  const std::vector<uint8_t> svgContent{'<', 's', 'v', 'g', '>'};
  loader->addFile("test.svg", svgContent);
  setResourceLoader(std::move(loader));
  setSvgParseCallback(
      [](const std::vector<uint8_t>& data, ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        return MakeDocumentWithCanvas(static_cast<int>(data.size()) + 700).handle();
      });

  ParseWarningSink warnings;
  auto result = resourceManager_->loadExternalSVG("test.svg", warnings);

  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(SVGDocument::CreateFromHandle(*result).canvasSize(), Vector2i(705, 705));
  EXPECT_FALSE(warnings.hasWarnings());
}

TEST(ResourceManagerContextAggregateBudgetTest, AppliesBudgetAcrossExternalSvgLoads) {
  Registry registry;
  auto& resourceManager = registry.ctx().emplace<ResourceManagerContext>(registry, 7);
  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("first.svg", {'<', 's', 'v', 'g'});
  loader->addFile("second.svg", {'<', 's', 'v', 'g'});
  resourceManager.setResourceLoader(std::move(loader));
  resourceManager.setSvgParseCallback(MakeDocumentCallback(704));

  ParseWarningSink warnings;
  EXPECT_TRUE(resourceManager.loadExternalSVG("first.svg", warnings).has_value());
  EXPECT_FALSE(resourceManager.loadExternalSVG("second.svg", warnings).has_value());
  EXPECT_TRUE(warnings.hasWarnings());
}

TEST(ResourceManagerContextAggregateBudgetTest, IncludesDecodedImageBytes) {
  NullResourceLoader nullLoader;
  UrlLoader urlLoader(nullLoader);
  auto loaded = urlLoader.fromUri(kTinyPngDataUrl);
  ASSERT_TRUE(std::holds_alternative<UrlLoader::Result>(loaded));
  const size_t encodedResourceBytes = std::get<UrlLoader::Result>(loaded).data.size();

  Registry registry;
  auto& resourceManager =
      registry.ctx().emplace<ResourceManagerContext>(registry, encodedResourceBytes);
  const Entity imageEntity = registry.create();
  registry.emplace<ImageComponent>(imageEntity, ImageComponent{RcString(kTinyPngDataUrl)});

  ParseWarningSink warnings;
  resourceManager.loadResources(warnings, AcceptAnyFont);

  const auto* image = registry.try_get<LoadedImageComponent>(imageEntity);
  ASSERT_NE(image, nullptr);
  EXPECT_FALSE(image->image.has_value());
  EXPECT_TRUE(warnings.hasWarnings());
}

TEST(ResourceManagerContextAggregateBudgetTest,
     SvgzImageSucceedsAtExactRawAndExpandedBoundaryAndCachesWithoutRecharging) {
  constexpr size_t kExactBudget = kGzipSvg.size() + kExpandedSvg.size();
  Registry registry;
  auto& resourceManager = registry.ctx().emplace<ResourceManagerContext>(registry, kExactBudget);

  int fetchCount = 0;
  auto loader = std::make_unique<TestResourceLoader>([&fetchCount]() { ++fetchCount; });
  loader->addFile("image.svgz", GzipSvgBytes());
  resourceManager.setResourceLoader(std::move(loader));

  int parseCount = 0;
  resourceManager.setSvgParseCallback(
      [&parseCount](const std::vector<uint8_t>& data,
                    ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        ++parseCount;
        EXPECT_EQ(data, std::vector<uint8_t>(kExpandedSvg.begin(), kExpandedSvg.end()));
        return MakeDocumentWithCanvas(1001).handle();
      });

  const Entity firstImage = registry.create();
  registry.emplace<ImageComponent>(firstImage, ImageComponent{RcString("image.svgz")});
  ParseWarningSink warnings;
  resourceManager.loadResources(warnings, AcceptAnyFont);

  ASSERT_TRUE(registry.all_of<LoadedSVGImageComponent>(firstImage));
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceBytes(resourceManager), 0u);

  const Entity cachedImage = registry.create();
  registry.emplace<ImageComponent>(cachedImage, ImageComponent{RcString("image.svgz")});
  resourceManager.loadResources(warnings, AcceptAnyFont);

  ASSERT_TRUE(registry.all_of<LoadedSVGImageComponent>(cachedImage));
  EXPECT_EQ(registry.get<LoadedSVGImageComponent>(cachedImage).subDocument,
            registry.get<LoadedSVGImageComponent>(firstImage).subDocument);
  EXPECT_EQ(fetchCount, 1);
  EXPECT_EQ(parseCount, 1);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceBytes(resourceManager), 0u);
  EXPECT_FALSE(warnings.hasWarnings());
}

TEST(ResourceManagerContextAggregateBudgetTest,
     ExternalSvgzRejectsOneByteBelowExpandedBoundaryBeforeParserCallback) {
  constexpr size_t kBudget = kGzipSvg.size() + kExpandedSvg.size() - 1;
  Registry registry;
  auto& resourceManager = registry.ctx().emplace<ResourceManagerContext>(registry, kBudget);
  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("external.svgz", GzipSvgBytes());
  resourceManager.setResourceLoader(std::move(loader));

  int parseCount = 0;
  resourceManager.setSvgParseCallback(
      [&parseCount](const std::vector<uint8_t>&,
                    ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        ++parseCount;
        return MakeDocumentWithCanvas(1002).handle();
      });

  ParseWarningSink warnings;
  const auto result = resourceManager.loadExternalSVG("external.svgz", warnings);

  EXPECT_FALSE(result.has_value());
  EXPECT_EQ(parseCount, 0);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceBytes(resourceManager), 0u);
  const auto& cache = registry.ctx().get<SubDocumentCache>();
  EXPECT_EQ(cache.size(), 0u);
  EXPECT_FALSE(cache.isLoading("external.svgz"));
  EXPECT_FALSE(cache.get("external.svgz").has_value());
  EXPECT_TRUE(warnings.hasWarnings());
}

TEST(ResourceManagerContextAggregateBudgetTest,
     DistinctSvgzExpansionSharesAggregateBudgetAndPreservesFirstDocumentOnRejection) {
  constexpr size_t kBudget = 2 * (kGzipSvg.size() + kExpandedSvg.size()) - 1;
  Registry registry;
  auto& resourceManager = registry.ctx().emplace<ResourceManagerContext>(registry, kBudget);
  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("first.svgz", GzipSvgBytes());
  loader->addFile("second.svgz", GzipSvgBytes());
  resourceManager.setResourceLoader(std::move(loader));

  int parseCount = 0;
  resourceManager.setSvgParseCallback(
      [&parseCount](const std::vector<uint8_t>& data,
                    ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        ++parseCount;
        EXPECT_EQ(data, std::vector<uint8_t>(kExpandedSvg.begin(), kExpandedSvg.end()));
        return MakeDocumentWithCanvas(1003).handle();
      });

  ParseWarningSink warnings;
  const auto first = resourceManager.loadExternalSVG("first.svgz", warnings);
  ASSERT_TRUE(first.has_value());
  const auto second = resourceManager.loadExternalSVG("second.svgz", warnings);

  EXPECT_FALSE(second.has_value());
  EXPECT_EQ(parseCount, 1);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceBytes(resourceManager), 0u);
  const auto& cache = registry.ctx().get<SubDocumentCache>();
  EXPECT_EQ(cache.size(), 1u);
  EXPECT_EQ(cache.get("first.svgz"), first);
  EXPECT_FALSE(cache.get("second.svgz").has_value());
  EXPECT_TRUE(warnings.hasWarnings());
}

TEST(ResourceManagerContextAggregateBudgetTest,
     ExternalSvgzChargesSuccessfulExpansionWhenParserRejectsDocument) {
  constexpr size_t kExactBudget = kGzipSvg.size() + kExpandedSvg.size();
  Registry registry;
  auto& resourceManager = registry.ctx().emplace<ResourceManagerContext>(registry, kExactBudget);
  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("rejected.svgz", GzipSvgBytes());
  resourceManager.setResourceLoader(std::move(loader));

  int parseCount = 0;
  resourceManager.setSvgParseCallback(
      [&parseCount](const std::vector<uint8_t>& data,
                    ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        ++parseCount;
        EXPECT_EQ(data, std::vector<uint8_t>(kExpandedSvg.begin(), kExpandedSvg.end()));
        return std::nullopt;
      });

  ParseWarningSink warnings;
  const auto result = resourceManager.loadExternalSVG("rejected.svgz", warnings);

  EXPECT_FALSE(result.has_value());
  EXPECT_EQ(parseCount, 1);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceBytes(resourceManager), 0u);
  EXPECT_EQ(registry.ctx().get<SubDocumentCache>().size(), 0u);
}

TEST(ResourceManagerContextAggregateBudgetTest,
     NestedSvgzRejectsBeforeProductionParserCanExpandAnUnchargedSecondLayer) {
  constexpr size_t kBudget = kNestedGzipSvg.size() + kGzipSvg.size();
  Registry registry;
  auto& resourceManager = registry.ctx().emplace<ResourceManagerContext>(registry, kBudget);
  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("nested.svgz",
                  std::vector<uint8_t>(kNestedGzipSvg.begin(), kNestedGzipSvg.end()));
  resourceManager.setResourceLoader(std::move(loader));

  int parseCount = 0;
  resourceManager.setSvgParseCallback(MakeProductionSvgParseCallback(parseCount));

  ParseWarningSink warnings;
  const auto result = resourceManager.loadExternalSVG("nested.svgz", warnings);

  EXPECT_FALSE(result.has_value());
  EXPECT_EQ(parseCount, 0);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceBytes(resourceManager), 0u);
  EXPECT_EQ(registry.ctx().get<SubDocumentCache>().size(), 0u);
  EXPECT_TRUE(warnings.hasWarnings());
}

TEST(ResourceManagerContextAggregateBudgetTest,
     NestedSvgzImageRejectsBeforeProductionParserCanExpandAnUnchargedSecondLayer) {
  constexpr size_t kBudget = kNestedGzipSvg.size() + kGzipSvg.size();
  Registry registry;
  auto& resourceManager = registry.ctx().emplace<ResourceManagerContext>(registry, kBudget);
  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("nested-image.svgz",
                  std::vector<uint8_t>(kNestedGzipSvg.begin(), kNestedGzipSvg.end()));
  resourceManager.setResourceLoader(std::move(loader));

  int parseCount = 0;
  resourceManager.setSvgParseCallback(MakeProductionSvgParseCallback(parseCount));
  const Entity image = registry.create();
  registry.emplace<ImageComponent>(image, ImageComponent{RcString("nested-image.svgz")});

  ParseWarningSink warnings;
  resourceManager.loadResources(warnings, AcceptAnyFont);

  EXPECT_EQ(parseCount, 0);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceBytes(resourceManager), 0u);
  EXPECT_TRUE(registry.all_of<LoadedImageComponent>(image));
  EXPECT_FALSE(registry.all_of<LoadedSVGImageComponent>(image));
  EXPECT_EQ(registry.ctx().get<SubDocumentCache>().size(), 0u);
  EXPECT_TRUE(warnings.hasWarnings());
}
TEST_F(ResourceManagerContextTest, UserCallbacksRunOutsideDocumentWriteAccess) {
  SVGDocument document;
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  auto& resourceManager = document.unsafeRegistry().ctx().get<ResourceManagerContext>();

  bool loaderSawWriteAccess = true;
  auto loader = std::make_unique<TestResourceLoader>([&document, &loaderSawWriteAccess]() {
    loaderSawWriteAccess = document.handle()->currentThreadHasWriteAccess();
  });
  loader->addFile("test.svg", {'<', 's', 'v', 'g', '>'});
  resourceManager.setResourceLoader(std::move(loader));

  bool parseCallbackSawWriteAccess = true;
  resourceManager.setSvgParseCallback(
      [&document, &parseCallbackSawWriteAccess](
          const std::vector<uint8_t>& data, ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        parseCallbackSawWriteAccess = document.handle()->currentThreadHasWriteAccess();
        return MakeDocumentWithCanvas(static_cast<int>(data.size()) + 900).handle();
      });

  ParseWarningSink warnings;
  auto result = resourceManager.loadExternalSVG("test.svg", warnings);

  ASSERT_TRUE(result.has_value());
  EXPECT_FALSE(loaderSawWriteAccess);
  EXPECT_FALSE(parseCallbackSawWriteAccess);
  EXPECT_FALSE(warnings.hasWarnings());
}

TEST_F(ResourceManagerContextTest, ResourceLoaderRejectedDuringDocumentWriteAccess) {
  SVGDocument document;
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  auto& resourceManager = document.unsafeRegistry().ctx().get<ResourceManagerContext>();

  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("test.svg", {'<', 's', 'v', 'g', '>'});
  resourceManager.setResourceLoader(std::move(loader));
  resourceManager.setSvgParseCallback(MakeDocumentCallback(910));

  EXPECT_DEATH(
      {
        DocumentWriteAccess access = document.writeAccess();
        ParseWarningSink warnings;
        (void)resourceManager.loadExternalSVG("test.svg", warnings);
      },
      "currentThreadHasWriteAccess");
}

TEST_F(ResourceManagerContextTest, LoadExternalSVGCachesResult) {
  int parseCount = 0;
  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("test.svg", {'x'});
  setResourceLoader(std::move(loader));
  setSvgParseCallback([&parseCount](const std::vector<uint8_t>& /*data*/,
                                    ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
    ++parseCount;
    return MakeDocumentWithCanvas(801).handle();
  });

  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  auto first = resourceManager_->loadExternalSVG("test.svg", disabledSink);
  auto second = resourceManager_->loadExternalSVG("test.svg", disabledSink);

  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(*first, *second);
  EXPECT_EQ(parseCount, 1);
}

TEST_F(ResourceManagerContextTest, LoadAdmittedExternalSvgAdmitsOncePerPass) {
  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("test.svg", {'x'});
  setResourceLoader(std::move(loader));
  setSvgParseCallback(
      [](const std::vector<uint8_t>&, ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        return MakeDocumentWithCanvas(801).handle();
      });

  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  resourceManager_->beginExternalSVGAdmissionPass();
  auto first = resourceManager_->loadAdmittedExternalSVG("test.svg", disabledSink);
  auto second = resourceManager_->loadAdmittedExternalSVG("test.svg", disabledSink);
  ASSERT_THAT(first, testing::Optional(testing::_));
  ASSERT_THAT(second, testing::Optional(testing::_));
  EXPECT_EQ(*first, *second);
  const auto& cache = registry_.ctx().get<SubDocumentCache>();
  EXPECT_EQ(cache.cachedDocumentAdmissions(), 0u);

  resourceManager_->beginExternalSVGAdmissionPass();
  ASSERT_THAT(resourceManager_->loadAdmittedExternalSVG("test.svg", disabledSink),
              testing::Optional(testing::_));
  EXPECT_EQ(cache.cachedDocumentAdmissions(), 1u);
}

TEST_F(ResourceManagerContextTest, LoadAdmittedExternalSvgAdmitsAgainWhenTheFamilyTightens) {
  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("test.svg", {'x'});
  setResourceLoader(std::move(loader));
  setSvgParseCallback(
      [](const std::vector<uint8_t>&, ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        return MakeDocumentWithCanvas(801).handle();
      });

  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  resourceManager_->beginExternalSVGAdmissionPass();
  ASSERT_THAT(resourceManager_->loadAdmittedExternalSVG("test.svg", disabledSink),
              testing::Optional(testing::_));
  const auto& cache = registry_.ctx().get<SubDocumentCache>();

  // Another document joins the family with tighter limits, which can refuse an earlier admission.
  Registry other;
  other.ctx().emplace<DocumentResourceFamilyContext>(
      registry_.ctx().get<DocumentResourceFamilyContext>());
  auto& otherCache =
      other.ctx().emplace<SubDocumentCache>(SubDocumentCache::Limits{.maximumDocuments = 32});
  ASSERT_TRUE(otherCache.bindFamily(other));

  ASSERT_THAT(resourceManager_->loadAdmittedExternalSVG("test.svg", disabledSink),
              testing::Optional(testing::_));
  EXPECT_EQ(cache.cachedDocumentAdmissions(), 1u);
  ASSERT_THAT(resourceManager_->loadAdmittedExternalSVG("test.svg", disabledSink),
              testing::Optional(testing::_));
  EXPECT_EQ(cache.cachedDocumentAdmissions(), 1u);
}

/// Makes \p registry reference \p document as an external `<use>` instance and binds its cache,
/// which admits \p document into \p registry's family.
void AdmitIntoNewFamily(Registry& registry, const SVGDocumentHandle& document) {
  registry.emplace<ExternalUseComponent>(registry.create(), document, RcString("x"));
  auto& cache = registry.ctx().emplace<SubDocumentCache>();
  ASSERT_TRUE(cache.bindFamily(registry));
}

TEST_F(ResourceManagerContextTest, LoadAdmittedExternalSvgAdmitsAgainWhenTheDocumentChanges) {
  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("test.svg", {'x'});
  setResourceLoader(std::move(loader));
  setSvgParseCallback(
      [](const std::vector<uint8_t>&, ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        return MakeDocumentWithCanvas(801).handle();
      });

  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  resourceManager_->beginExternalSVGAdmissionPass();
  std::optional<SVGDocumentHandle> admitted =
      resourceManager_->loadAdmittedExternalSVG("test.svg", disabledSink);
  ASSERT_THAT(admitted, testing::Optional(testing::_));
  const auto& cache = registry_.ctx().get<SubDocumentCache>();

  // The admitted document joins another family, whose budget its next admission must also fit.
  Registry other;
  AdmitIntoNewFamily(other, *admitted);
  ASSERT_THAT(resourceManager_->loadAdmittedExternalSVG("test.svg", disabledSink),
              testing::Optional(testing::_));
  EXPECT_EQ(cache.cachedDocumentAdmissions(), 1u);

  // The admitted document grows.
  (void)(*admitted)->registry().create();
  ASSERT_THAT(resourceManager_->loadAdmittedExternalSVG("test.svg", disabledSink),
              testing::Optional(testing::_));
  EXPECT_EQ(cache.cachedDocumentAdmissions(), 2u);

  // Nothing changed since.
  ASSERT_THAT(resourceManager_->loadAdmittedExternalSVG("test.svg", disabledSink),
              testing::Optional(testing::_));
  EXPECT_EQ(cache.cachedDocumentAdmissions(), 2u);
}

TEST(ResourceManagerContextFamilyTest, LoadAdmittedExternalSvgAdmitsAgainWhenTheHostJoinsAFamily) {
  SVGDocument host = MakeDocumentWithCanvas(16);
  auto& resourceManager = host.registry().ctx().get<ResourceManagerContext>();
  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("test.svg", {'x'});
  resourceManager.setResourceLoader(std::move(loader));
  resourceManager.setSvgParseCallback(
      [](const std::vector<uint8_t>&, ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        return MakeDocumentWithCanvas(801).handle();
      });

  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  resourceManager.beginExternalSVGAdmissionPass();
  ASSERT_THAT(resourceManager.loadAdmittedExternalSVG("test.svg", disabledSink),
              testing::Optional(testing::_));
  const auto& cache = host.registry().ctx().get<SubDocumentCache>();

  // The host is admitted into another document's family, which the sheet must now fit as well.
  Registry parent;
  AdmitIntoNewFamily(parent, host.handle());
  ASSERT_THAT(resourceManager.loadAdmittedExternalSVG("test.svg", disabledSink),
              testing::Optional(testing::_));
  EXPECT_EQ(cache.cachedDocumentAdmissions(), 1u);
}

TEST_F(ResourceManagerContextTest, SecureModesLoadDataImagesWithoutExternalRequests) {
  int requests = 0;
  setResourceLoader(std::make_unique<TestResourceLoader>([&requests]() { ++requests; }));
  for (const ProcessingMode mode : {ProcessingMode::SecureStatic, ProcessingMode::SecureAnimated}) {
    SCOPED_TRACE(static_cast<int>(mode));
    setProcessingMode(mode);
    const Entity dataImage = addImage(kTinyPngDataUrl);
    std::vector<Entity> denied;
    for (const std::string_view href :
         {"relative.png", "/absolute.png", "file:///image.png", "https://example.invalid/image.png",
          "//example.invalid/a.png"}) {
      denied.push_back(addImage(href));
    }
    ParseWarningSink warnings;
    resourceManager_->loadResources(warnings, AcceptAnyFont);
    const auto* loaded = registry_.try_get<LoadedImageComponent>(dataImage);
    ASSERT_NE(loaded, nullptr);
    EXPECT_TRUE(loaded->image.has_value());
    for (const Entity image : denied) {
      EXPECT_FALSE(registry_.all_of<LoadedImageComponent>(image));
      EXPECT_FALSE(registry_.all_of<LoadedSVGImageComponent>(image));
    }
    EXPECT_EQ(requests, 0);
    EXPECT_EQ(resourceManager_->fetchSecurityStats().attempts, 0u);
    EXPECT_FALSE(warnings.hasWarnings());
  }
}

TEST_F(ResourceManagerContextTest, SecureDataImageSupportsUrlEncodedPayload) {
  const auto decoded = DecodeBase64Data(kTinyPngDataUrl.substr(kTinyPngDataUrl.find(',') + 1));
  ASSERT_FALSE(decoded.hasError());
  constexpr char kHex[] = "0123456789ABCDEF";
  std::string href = "data:image/png,";
  for (const uint8_t value : decoded.result()) {
    href += '%';
    href += kHex[value >> 4];
    href += kHex[value & 15];
  }
  setProcessingMode(ProcessingMode::SecureAnimated);
  const Entity image = addImage(href);
  ParseWarningSink warnings;
  resourceManager_->loadResources(warnings, AcceptAnyFont);
  ASSERT_TRUE(registry_.all_of<LoadedImageComponent>(image));
  EXPECT_TRUE(registry_.get<LoadedImageComponent>(image).image.has_value());
  EXPECT_FALSE(warnings.hasWarnings());
}

TEST_F(ResourceManagerContextTest, SecureDataImagesStillConsumeAggregateBudget) {
  setProcessingMode(ProcessingMode::SecureStatic);
  ResourceManagerContextTestPeer::setRemainingResourceBytes(*resourceManager_, 1);
  const Entity image = addImage(kTinyPngDataUrl);
  ParseWarningSink warnings;
  resourceManager_->loadResources(warnings, AcceptAnyFont);
  const auto* loaded = registry_.try_get<LoadedImageComponent>(image);
  ASSERT_NE(loaded, nullptr);
  EXPECT_FALSE(loaded->image.has_value());
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceBytes(*resourceManager_), 0u);
  EXPECT_TRUE(warnings.hasWarnings());
}

TEST_F(ResourceManagerContextTest, SecureDataImageLoadingCannotReuseCachedExternalSvg) {
  int requests = 0;
  auto loader = std::make_unique<TestResourceLoader>([&requests]() { ++requests; });
  loader->addFile("external.svg", {'<', 's', 'v', 'g', '/', '>'});
  setResourceLoader(std::move(loader));
  setSvgParseCallback(MakeDocumentCallback(8));
  ParseWarningSink warnings;
  ASSERT_TRUE(resourceManager_->loadExternalSVG("external.svg", warnings).has_value());
  ASSERT_EQ(requests, 1);
  setProcessingMode(ProcessingMode::SecureStatic);
  const Entity external = addImage("external.svg");
  const Entity dataImage = addImage(kTinyPngDataUrl);
  resourceManager_->loadResources(warnings, AcceptAnyFont);
  EXPECT_FALSE(registry_.all_of<LoadedSVGImageComponent>(external));
  ASSERT_TRUE(registry_.all_of<LoadedImageComponent>(dataImage));
  EXPECT_TRUE(registry_.get<LoadedImageComponent>(dataImage).image.has_value());
  EXPECT_EQ(requests, 1);
}

Entity LoadDataImageInFamily(Registry& registry,
                             const std::shared_ptr<DocumentResourceFamilyBudget>& family) {
  registry.ctx().emplace<DocumentResourceFamilyContext>(family);
  auto& manager = registry.ctx().emplace<ResourceManagerContext>(registry);
  manager.setProcessingMode(ProcessingMode::SecureStatic);
  const Entity entity = registry.create();
  registry.emplace<ImageComponent>(entity, ImageComponent{RcString(kTinyPngDataUrl)});
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  manager.loadResources(disabled, AcceptAnyFont);
  return entity;
}

TEST(ResourceManagerContextFamilyBudgetTest, SecureDataImagesShareDecodedLimitAcrossDocuments) {
  DocumentResourceFamilyBudget::Limits limits;
  limits.maximumTotalRetainedBytes = 24;
  auto family = std::make_shared<DocumentResourceFamilyBudget>(limits);
  Registry first;
  const Entity firstImage = LoadDataImageInFamily(first, family);
  ASSERT_TRUE(first.get<LoadedImageComponent>(firstImage).image.has_value());
  EXPECT_EQ(first.get<LoadedImageComponent>(firstImage).image->data.size(), 16u);
  EXPECT_EQ(family->totalRetainedBytes(), 16u);
  Registry second;
  const Entity secondImage = LoadDataImageInFamily(second, family);
  EXPECT_FALSE(second.get<LoadedImageComponent>(secondImage).image.has_value());
  EXPECT_EQ(family->totalRetainedBytes(), 16u);
  first.remove<LoadedImageComponent>(firstImage);
  EXPECT_EQ(family->totalRetainedBytes(), 0u);
  ParseWarningSink retryWarnings = ParseWarningSink::Disabled();
  second.ctx().get<ResourceManagerContext>().loadResources(retryWarnings, AcceptAnyFont);
  ASSERT_TRUE(second.get<LoadedImageComponent>(secondImage).image.has_value());
  EXPECT_EQ(second.get<LoadedImageComponent>(secondImage).image->data.size(), 16u);
  EXPECT_EQ(family->totalRetainedBytes(), 16u);
  second.remove<LoadedImageComponent>(secondImage);
  EXPECT_EQ(family->totalRetainedBytes(), 0u);
  Registry replacement;
  const Entity replacementImage = LoadDataImageInFamily(replacement, family);
  EXPECT_TRUE(replacement.get<LoadedImageComponent>(replacementImage).image.has_value());
  EXPECT_EQ(family->totalRetainedBytes(), 16u);
}

TEST(ResourceManagerContextFamilyBudgetTest, SecureDataImageCopiesAndMovesAccountForOwnedPixels) {
  DocumentResourceFamilyBudget::Limits limits;
  limits.maximumTotalRetainedBytes = 32;
  auto family = std::make_shared<DocumentResourceFamilyBudget>(limits);
  {
    Registry registry;
    const Entity entity = LoadDataImageInFamily(registry, family);
    const auto& original = registry.get<LoadedImageComponent>(entity);
    ASSERT_TRUE(original.image.has_value());
    {
      LoadedImageComponent copy;
      copy = original;
      ASSERT_TRUE(copy.image.has_value());
      EXPECT_EQ(family->totalRetainedBytes(), 32u);
      LoadedImageComponent moved(std::move(copy));
      EXPECT_TRUE(moved.image.has_value());
      EXPECT_EQ(family->totalRetainedBytes(), 32u);
      LoadedImageComponent assigned;
      assigned = std::move(moved);
      ASSERT_TRUE(assigned.image.has_value());
      EXPECT_EQ(assigned.image->data, original.image->data);
      EXPECT_EQ(family->totalRetainedBytes(), 32u);
      LoadedImageComponent denied(original);
      EXPECT_FALSE(denied.image.has_value());
      EXPECT_EQ(family->totalRetainedBytes(), 32u);
    }
    EXPECT_EQ(family->totalRetainedBytes(), 16u);
  }
  EXPECT_EQ(family->totalRetainedBytes(), 0u);
}

TEST_F(ResourceManagerContextTest, SecureDataImageLookupCannotInvokeExternalLoader) {
  int requests = 0;
  setResourceLoader(std::make_unique<TestResourceLoader>([&requests]() { ++requests; }));
  setProcessingMode(ProcessingMode::SecureStatic);
  const Entity entity = addImage("https://example.invalid/image.png");
  EXPECT_EQ(ResourceManagerContextTestPeer::getLoadedImageComponent(*resourceManager_, entity),
            nullptr);
  EXPECT_EQ(requests, 0);
}

TEST_F(ResourceManagerContextTest, SecureImageLookupRejectsLoadedExternalComponent) {
  const auto decoded = DecodeBase64Data(kTinyPngDataUrl.substr(kTinyPngDataUrl.find(',') + 1));
  ASSERT_FALSE(decoded.hasError());
  int requests = 0;
  auto loader = std::make_unique<TestResourceLoader>([&requests]() { ++requests; });
  loader->addFile("external.png", decoded.result());
  setResourceLoader(std::move(loader));
  const Entity image = addImage("external.png");
  const auto* loaded =
      ResourceManagerContextTestPeer::getLoadedImageComponent(*resourceManager_, image);
  ASSERT_NE(loaded, nullptr);
  ASSERT_TRUE(loaded->image.has_value());
  setProcessingMode(ProcessingMode::SecureStatic);
  EXPECT_EQ(ResourceManagerContextTestPeer::getLoadedImageComponent(*resourceManager_, image),
            nullptr);
  EXPECT_EQ(requests, 1);
}

TEST_F(ResourceManagerContextTest, LoadResourcesWithoutLoaderWarnsForExternalImage) {
  const Entity imageEntity = addImage("missing.png");

  ParseWarningSink warnings;
  resourceManager_->loadResources(warnings, AcceptAnyFont);

  EXPECT_TRUE(registry_.all_of<LoadedImageComponent>(imageEntity));
  EXPECT_TRUE(warnings.hasWarnings());
}

TEST_F(ResourceManagerContextTest, CachesFailedExternalImageFetches) {
  int fetchCount = 0;
  setResourceLoader(std::make_unique<TestResourceLoader>([&fetchCount]() { ++fetchCount; }));
  addImage("same-missing.png");
  addImage("same-missing.png");

  ParseWarningSink warnings;
  resourceManager_->loadResources(warnings, AcceptAnyFont);

  EXPECT_EQ(fetchCount, 1);
  EXPECT_EQ(resourceManager_->fetchSecurityStats().attempts, 1u);
  EXPECT_EQ(resourceManager_->fetchSecurityStats().cacheHits, 1u);
}

/// Loads the font faces of a style sheet and records each request. The bytes of a font start
/// with 'F'.
class FontSourceLoadingTest : public testing::Test {
protected:
  /// Records the requested URLs. A URL without a file is not found.
  class RecordingLoader : public ResourceLoaderInterface {
  public:
    explicit RecordingLoader(std::vector<std::string>& requests) : requests_(requests) {}

    std::variant<std::vector<uint8_t>, ResourceLoaderError> fetchExternalResource(
        std::string_view url) override {
      requests_.emplace_back(url);
      if (url.starts_with("font")) {
        return std::vector<uint8_t>{'F'};
      }
      if (url.starts_with("text")) {
        return std::vector<uint8_t>{'T'};
      }
      return ResourceLoaderError::NotFound;
    }

  private:
    std::vector<std::string>& requests_;
  };

  /// Load one font face for each `src` list.
  void load(const std::vector<std::string>& lists, bool withLoader = true) {
    if (withLoader) {
      resourceManager_.setResourceLoader(std::make_unique<RecordingLoader>(requests_));
    }
    std::string css;
    for (const std::string& list : lists) {
      css += "@font-face { font-family: A; src: " + list + " }";
    }
    ParseWarningSink disabled = ParseWarningSink::Disabled();
    const css::Stylesheet sheet = css::CSS::ParseStylesheet(css, disabled);
    declared_.assign(sheet.fontFaces().begin(), sheet.fontFaces().end());
    reload();
  }

  /// Announce the same font faces again, as each style pass does, and load them.
  void reload() {
    ParseWarningSink disabled = ParseWarningSink::Disabled();
    resourceManager_.addFontFaces(declared_);
    resourceManager_.loadResources(disabled, [this](const css::FontFaceSource& source) {
      ++checks_;
      return budgetFull_            ? FontSourceVerdict::Unknown
             : bytes(source) == "F" ? FontSourceVerdict::Font
                                    : FontSourceVerdict::NotAFont;
    });
  }

  static std::string bytes(const css::FontFaceSource& source) {
    const auto* data = std::get_if<std::shared_ptr<const std::vector<uint8_t>>>(&source.payload);
    return data ? std::string((*data)->begin(), (*data)->end()) : std::string();
  }

  /// The bytes of the first entry of a face that has any.
  std::string loadedBytes(std::size_t face = 0) const {
    for (const css::FontFaceSource& source : resourceManager_.fontFaces().at(face).sources) {
      if (source.kind == css::FontFaceSource::Kind::Data) {
        return bytes(source);
      }
    }
    return "";
  }

  Registry registry_;
  ResourceManagerContext& resourceManager_ =
      registry_.ctx().emplace<ResourceManagerContext>(registry_);
  std::vector<css::FontFace> declared_;
  std::vector<std::string> requests_;
  int checks_ = 0;
  bool budgetFull_ = false;
};

TEST_F(FontSourceLoadingTest, FirstFontMakesTheOnlyRequest) {
  load({"url(font1), url(font2), url(font3)"});
  EXPECT_THAT(requests_, testing::ElementsAre("font1"));
  EXPECT_EQ(loadedBytes(), "F");
}

TEST_F(FontSourceLoadingTest, ListWithoutSpacesMakesOneRequest) {
  load({"url(font1),url(font2),url(font3)"});
  EXPECT_THAT(requests_, testing::ElementsAre("font1"));
  EXPECT_EQ(loadedBytes(), "F");
}

TEST_F(FontSourceLoadingTest, FailedFetchMovesOn) {
  load({"url(missing), url(font2), url(font3)"});
  EXPECT_THAT(requests_, testing::ElementsAre("missing", "font2"));
  EXPECT_EQ(loadedBytes(), "F");
}

TEST_F(FontSourceLoadingTest, DataThatIsNoFontMovesOn) {
  load({"url(text1), url(font2), url(font3)"});
  EXPECT_THAT(requests_, testing::ElementsAre("text1", "font2"));
  EXPECT_EQ(loadedBytes(), "F");
}

TEST_F(FontSourceLoadingTest, UnknownHintWithoutAFontMovesOn) {
  load({"url(text1) format(\"unknown\"), url(text2) tech(unknown), url(font3), url(font4)"});
  EXPECT_THAT(requests_, testing::ElementsAre("text1", "text2", "font3"));
  EXPECT_EQ(loadedBytes(), "F");
}

TEST_F(FontSourceLoadingTest, LocalFontMovesOn) {
  load({"local(Missing), url(font2), url(font3)"});
  EXPECT_THAT(requests_, testing::ElementsAre("font2"));
  EXPECT_EQ(loadedBytes(), "F");
}

TEST_F(FontSourceLoadingTest, FacesOfOneFamilyAreIndependent) {
  load({"url(missing), url(text1)", "url(text2), url(font1)", "url(font2), url(font3)"});
  EXPECT_THAT(requests_, testing::ElementsAre("missing", "text1", "text2", "font1", "font2"));
  EXPECT_EQ(loadedBytes(1), "F");
  EXPECT_EQ(loadedBytes(2), "F");
}

TEST_F(FontSourceLoadingTest, OnlyEntriesBeforeAnotherRequestAreChecked) {
  load({"url(font1)", "url(data:,F)", "url(missing), url(text1)"});
  EXPECT_EQ(checks_, 0);
  EXPECT_EQ(loadedBytes(2), "T");

  load({"url(data:,F), url(font2)"});
  EXPECT_EQ(checks_, 1);
}

TEST_F(FontSourceLoadingTest, LoadingAgainDoesNotCheckOrRequestAgain) {
  load({"url(missing), url(text1), url(font2), url(font3)"});
  EXPECT_THAT(requests_, testing::ElementsAre("missing", "text1", "font2"));
  EXPECT_EQ(checks_, 2);
  reload();
  EXPECT_THAT(requests_, testing::ElementsAre("missing", "text1", "font2"));
  EXPECT_EQ(checks_, 2);
}

TEST_F(FontSourceLoadingTest, FullFontBudgetStopsAndKeepsTheBytes) {
  budgetFull_ = true;
  load({"url(font1), url(font2)"});
  EXPECT_THAT(requests_, testing::ElementsAre("font1"));
  EXPECT_EQ(loadedBytes(), "F");
}

TEST_F(FontSourceLoadingTest, ExternalEntriesNeedALoader) {
  load({"url(font1), url(data:,F), url(font2)"}, /*withLoader=*/false);
  EXPECT_THAT(requests_, testing::IsEmpty());
  EXPECT_EQ(checks_, 0);
  EXPECT_EQ(loadedBytes(), "F");
}

/// A large last entry of a `src` list must not use up the budget for the resources after it.
TEST(ResourceManagerContextFetchBudgetTest, LargeLastFontSourceIsNotLoaded) {
  constexpr size_t kBudget = 1024;
  for (const std::string_view list : {"url(a.woff2), url(b.woff), url(large.ttf)",
                                      "url(a.woff2),url(b.woff),url(large.ttf)", "url(a.woff2)"}) {
    SCOPED_TRACE(list);
    Registry registry;
    auto& resourceManager = registry.ctx().emplace<ResourceManagerContext>(registry, kBudget);
    int fetchCount = 0;
    auto loader = std::make_unique<TestResourceLoader>([&fetchCount]() { ++fetchCount; });
    loader->addFile("a.woff2", std::vector<uint8_t>(5, 1));
    loader->addFile("b.woff", std::vector<uint8_t>(5, 2));
    loader->addFile("large.ttf", std::vector<uint8_t>(kBudget + 1, 3));
    loader->addFile("next.woff2", std::vector<uint8_t>(5, 4));
    resourceManager.setResourceLoader(std::move(loader));

    ParseWarningSink disabled = ParseWarningSink::Disabled();
    const css::Stylesheet sheet =
        css::CSS::ParseStylesheet("@font-face { font-family: A; src: " + std::string(list) +
                                      " } @font-face { font-family: B; src: url(next.woff2) }",
                                  disabled);
    resourceManager.addFontFaces(sheet.fontFaces());
    ParseWarningSink warnings;
    resourceManager.loadResources(warnings, AcceptAnyFont);

    const Entity laterImage = registry.create();
    registry.emplace<ImageComponent>(laterImage, ImageComponent{RcString(kTinyPngDataUrl)});
    resourceManager.loadResources(warnings, AcceptAnyFont);

    ASSERT_EQ(resourceManager.fontFaces().size(), 2u);
    EXPECT_EQ(resourceManager.fontFaces()[1].sources[0].kind, css::FontFaceSource::Kind::Data);
    const auto* image = registry.try_get<LoadedImageComponent>(laterImage);
    ASSERT_NE(image, nullptr);
    EXPECT_THAT(image->image, testing::Optional(testing::_));
    EXPECT_EQ(fetchCount, 2);
    EXPECT_FALSE(warnings.hasWarnings());
  }
}

TEST(ResourceManagerContextFetchBudgetTest, CapsUniqueExternalFetchAttempts) {
  Registry registry;
  auto& resourceManager = registry.ctx().emplace<ResourceManagerContext>(registry, 1024 * 1024, 2);
  int fetchCount = 0;
  resourceManager.setResourceLoader(
      std::make_unique<TestResourceLoader>([&fetchCount]() { ++fetchCount; }));
  for (std::string_view url : {"a.png", "b.png", "c.png"}) {
    const Entity entity = registry.create();
    registry.emplace<ImageComponent>(entity, ImageComponent{RcString(url)});
  }

  ParseWarningSink warnings;
  resourceManager.loadResources(warnings, AcceptAnyFont);

  EXPECT_EQ(fetchCount, 2);
  EXPECT_EQ(resourceManager.fetchSecurityStats().attempts, 2u);
  EXPECT_TRUE(resourceManager.fetchSecurityStats().rejected);
}

TEST_F(ResourceManagerContextTest, LoadResourcesSkipsEmptyImageHref) {
  const Entity imageEntity = addImage("");

  ParseWarningSink warnings;
  resourceManager_->loadResources(warnings, AcceptAnyFont);

  EXPECT_FALSE(registry_.all_of<LoadedImageComponent>(imageEntity));
  EXPECT_FALSE(warnings.hasWarnings());
}

TEST_F(ResourceManagerContextTest, LoadResourcesSkipsAlreadyLoadedImages) {
  const Entity imageEntity = addImage("missing.png");
  registry_.emplace<LoadedImageComponent>(imageEntity);

  ParseWarningSink warnings;
  resourceManager_->loadResources(warnings, AcceptAnyFont);

  // The image was already loaded, so it's skipped and no warning fires
  // for the missing resource loader - the `LoadedImageComponent` is
  // treated as authoritative.
  EXPECT_TRUE(registry_.all_of<LoadedImageComponent>(imageEntity));
  EXPECT_FALSE(warnings.hasWarnings());
}

TEST_F(ResourceManagerContextTest, LoadResourcesLoadsRasterImage) {
  setResourceLoader(std::make_unique<TestResourceLoader>());

  const Entity imageEntity = addImage(kTinyPngDataUrl);

  ParseWarningSink warnings;
  resourceManager_->loadResources(warnings, AcceptAnyFont);

  ASSERT_TRUE(registry_.all_of<LoadedImageComponent>(imageEntity));
  auto size = resourceManager_->getImageSize(imageEntity);
  ASSERT_TRUE(size.has_value());
  EXPECT_GT(size->x, 0);
  EXPECT_GT(size->y, 0);
  EXPECT_FALSE(warnings.hasWarnings());
}

TEST_F(ResourceManagerContextTest, GetImageSizeReturnsNulloptWithoutLoadedImage) {
  Entity entity = registry_.create();
  EXPECT_EQ(resourceManager_->getImageSize(entity), std::nullopt);
}

TEST_F(ResourceManagerContextTest, LoadResourcesLoadsSvgSubDocument) {
  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("image.svg", {'<', 's', 'v', 'g', '/', '>'});
  setResourceLoader(std::move(loader));
  setSvgParseCallback(
      [](const std::vector<uint8_t>&, ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        return MakeDocumentWithCanvas(901).handle();
      });

  const Entity imageEntity = addImage("image.svg");

  ParseWarningSink warnings;
  resourceManager_->loadResources(warnings, AcceptAnyFont);

  EXPECT_TRUE(registry_.all_of<LoadedSVGImageComponent>(imageEntity));
  EXPECT_FALSE(registry_.all_of<LoadedImageComponent>(imageEntity));
  EXPECT_FALSE(warnings.hasWarnings());
}

/// Views of one file are separate documents that share one fetch, and every other fragment shares
/// the plain document.
TEST_F(ResourceManagerContextTest, ImageViewsShareOneFetch) {
  int fetches = 0;
  auto loader = std::make_unique<TestResourceLoader>([&fetches]() { ++fetches; });
  const std::string source = SvgWithViews(2);
  loader->addFile("sprites.svg", {source.begin(), source.end()});
  setResourceLoader(std::move(loader));
  int parses = 0;
  setSvgParseCallback(MakeProductionSvgParseCallback(parses));

  const std::array images = {
      addImage("sprites.svg#v0"),   addImage("sprites.svg#v1"),      addImage("sprites.svg"),
      addImage("sprites.svg#%760"), addImage("sprites.svg#missing"),
  };
  ParseWarningSink warnings;
  resourceManager_->loadResources(warnings, AcceptAnyFont);
  EXPECT_THAT(warnings.warnings(), testing::IsEmpty());

  std::vector<SVGDocumentHandle> documents;
  for (const Entity image : images) {
    SCOPED_TRACE(registry_.get<ImageComponent>(image).href);
    const auto* loaded = registry_.try_get<LoadedSVGImageComponent>(image);
    ASSERT_THAT(loaded, testing::NotNull());
    documents.push_back(loaded->subDocument);
  }
  std::vector<RcString> views;
  std::vector<std::ptrdiff_t> firstUses;  // Index of the first image that shows the same document.
  for (const SVGDocumentHandle& document : documents) {
    views.push_back(SVGDocument::CreateFromHandle(document).currentView());
    firstUses.push_back(std::ranges::find(documents, document) - documents.begin());
  }
  EXPECT_THAT(views, testing::ElementsAre("v0", "v1", "", "v0", ""));
  EXPECT_THAT(firstUses, testing::ElementsAre(0, 1, 2, 0, 2));
  EXPECT_EQ(fetches, 1);
  EXPECT_EQ(parses, 3);
}

/// Thousands of views of one file stay inside the limits for sub-documents, and views past them
/// neither parse nor charge the file's bytes again.
TEST_F(ResourceManagerContextTest, ImageViewsCountAgainstSubDocumentLimits) {
  constexpr int kViews = 3000;
  constexpr std::size_t kMaximumDocuments = 8;
  registry_.ctx().emplace<SubDocumentCache>(
      SubDocumentCache::Limits{.maximumDocuments = kMaximumDocuments});
  auto loader = std::make_unique<TestResourceLoader>();
  const std::string source = SvgWithViews(kViews);
  loader->addFile("sprites.svg", {source.begin(), source.end()});
  setResourceLoader(std::move(loader));
  int parses = 0;
  setSvgParseCallback(MakeProductionSvgParseCallback(parses));
  for (int i = 0; i < kViews; ++i) {
    addImage("sprites.svg#v" + std::to_string(i));
  }

  const std::size_t bytesBefore =
      ResourceManagerContextTestPeer::remainingResourceBytes(*resourceManager_);
  ParseWarningSink warnings;
  resourceManager_->loadResources(warnings, AcceptAnyFont);

  const auto& cache = registry_.ctx().get<SubDocumentCache>();
  EXPECT_EQ(cache.size(), kMaximumDocuments);
  EXPECT_EQ(cache.securityStats().parseAttempts, kMaximumDocuments);
  EXPECT_EQ(parses, static_cast<int>(kMaximumDocuments));
  // One document is the plain file. The first refused view still reads the file.
  EXPECT_EQ(registry_.view<LoadedSVGImageComponent>().size(), kMaximumDocuments - 1);
  EXPECT_EQ(bytesBefore - ResourceManagerContextTestPeer::remainingResourceBytes(*resourceManager_),
            source.size() * kMaximumDocuments);

  // The refused views do not take the plain file or the loaded views with them.
  const Entity firstLoaded = *registry_.view<LoadedSVGImageComponent>().begin();
  const RcString loadedHref = registry_.get<ImageComponent>(firstLoaded).href;
  const Entity plain = addImage("sprites.svg");
  const Entity loadedView = addImage(loadedHref);
  resourceManager_->loadResources(warnings, AcceptAnyFont);
  EXPECT_EQ(registry_.view<LoadedSVGImageComponent>().size(), kMaximumDocuments + 1);
  EXPECT_THAT(registry_.try_get<LoadedSVGImageComponent>(plain), testing::NotNull());
  EXPECT_THAT(registry_.try_get<LoadedSVGImageComponent>(loadedView), testing::NotNull());
}

/// Running out of the resource budget for one view leaves the loaded documents of the file usable.
TEST(ResourceManagerContextAggregateBudgetTest, ImageViewPastBudgetKeepsLoadedDocuments) {
  const std::string source = SvgWithViews(3);
  Registry registry;
  auto& resourceManager =
      registry.ctx().emplace<ResourceManagerContext>(registry, source.size() + 1);
  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("sprites.svg", {source.begin(), source.end()});
  resourceManager.setResourceLoader(std::move(loader));
  int parses = 0;
  resourceManager.setSvgParseCallback(MakeProductionSvgParseCallback(parses));
  std::vector<std::string_view> loadedHrefs;
  for (const std::string_view href :
       {"sprites.svg#v0", "sprites.svg#v1", "sprites.svg#v0", "sprites.svg", "sprites.svg#v1"}) {
    const Entity image = registry.create();
    registry.emplace<ImageComponent>(image, ImageComponent{RcString(href)});
    ParseWarningSink warnings;
    resourceManager.loadResources(warnings, AcceptAnyFont);
    if (registry.all_of<LoadedSVGImageComponent>(image)) {
      loadedHrefs.push_back(href);
    }
  }

  EXPECT_THAT(loadedHrefs, testing::ElementsAre("sprites.svg#v0", "sprites.svg#v0", "sprites.svg"));
  EXPECT_EQ(parses, 2);
}

/// The same limit on retained size applies to views.
TEST_F(ResourceManagerContextTest, ImageViewsCountAgainstEntityLimit) {
  const std::string source = SvgWithViews(100);
  registry_.ctx().emplace<SubDocumentCache>(
      SubDocumentCache::Limits{.maximumAggregateEntities = 350});
  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("sprites.svg", {source.begin(), source.end()});
  setResourceLoader(std::move(loader));
  int parses = 0;
  setSvgParseCallback(MakeProductionSvgParseCallback(parses));
  for (int i = 0; i < 20; ++i) {
    addImage("sprites.svg#v" + std::to_string(i));
  }

  ParseWarningSink warnings;
  resourceManager_->loadResources(warnings, AcceptAnyFont);
  const auto& stats = registry_.ctx().get<SubDocumentCache>().securityStats();
  EXPECT_TRUE(stats.rejected);
  EXPECT_LE(stats.entities, 350u);
  EXPECT_LE(parses, 4);
}

TEST_F(ResourceManagerContextTest, LoadResourcesSvgWithoutParseCallbackWarns) {
  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("image.svg", {'<', 's', 'v', 'g', '/', '>'});
  setResourceLoader(std::move(loader));

  const Entity imageEntity = addImage("image.svg");

  ParseWarningSink warnings;
  resourceManager_->loadResources(warnings, AcceptAnyFont);

  EXPECT_TRUE(registry_.all_of<LoadedImageComponent>(imageEntity));
  EXPECT_FALSE(registry_.all_of<LoadedSVGImageComponent>(imageEntity));
  EXPECT_TRUE(warnings.hasWarnings());
}

TEST_F(ResourceManagerContextTest, LoadResourcesSvgParseFailureCreatesEmptyLoadedImage) {
  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("image.svg", {'<', 's', 'v', 'g', '/', '>'});
  setResourceLoader(std::move(loader));
  setSvgParseCallback([](const std::vector<uint8_t>&,
                         ParseWarningSink& warningSink) -> std::optional<SVGDocumentHandle> {
    ParseDiagnostic err;
    err.reason = "Parse failed";
    warningSink.add(std::move(err));
    return std::nullopt;
  });

  const Entity imageEntity = addImage("image.svg");

  ParseWarningSink warnings;
  resourceManager_->loadResources(warnings, AcceptAnyFont);

  EXPECT_TRUE(registry_.all_of<LoadedImageComponent>(imageEntity));
  EXPECT_FALSE(registry_.all_of<LoadedSVGImageComponent>(imageEntity));
  EXPECT_TRUE(warnings.hasWarnings());
}

TEST_F(ResourceManagerContextTest, RepeatedSvgParseFailureFetchesAndParsesOnce) {
  int fetchCount = 0;
  auto loader = std::make_unique<TestResourceLoader>([&fetchCount]() { ++fetchCount; });
  loader->addFile("broken.svg", {'<', 's', 'v', 'g', '/', '>'});
  setResourceLoader(std::move(loader));
  int parseCount = 0;
  setSvgParseCallback([&parseCount](const std::vector<uint8_t>&,
                                    ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
    ++parseCount;
    return std::nullopt;
  });
  const Entity first = addImage("broken.svg");
  const Entity second = addImage("broken.svg");

  ParseWarningSink warnings;
  resourceManager_->loadResources(warnings, AcceptAnyFont);

  EXPECT_EQ(fetchCount, 1);
  EXPECT_EQ(parseCount, 1);
  EXPECT_TRUE(registry_.all_of<LoadedImageComponent>(first));
  EXPECT_TRUE(registry_.all_of<LoadedImageComponent>(second));
  EXPECT_TRUE(registry_.ctx().get<SubDocumentCache>().isRejected("broken.svg"));
}

TEST_F(ResourceManagerContextTest, ExternalFetchAttemptCapLatchesBeforeCapPlusOne) {
  int fetchCount = 0;
  setResourceLoader(std::make_unique<TestResourceLoader>([&fetchCount]() { ++fetchCount; }));
  for (size_t index = 0; index <= ResourceManagerContext::kMaximumResourceFetchAttempts; ++index) {
    addImage("missing-" + std::to_string(index) + ".png");
  }

  ParseWarningSink warnings;
  resourceManager_->loadResources(warnings, AcceptAnyFont);

  EXPECT_EQ(fetchCount, ResourceManagerContext::kMaximumResourceFetchAttempts);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceFetchAttempts(*resourceManager_), 0u);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceBytes(*resourceManager_), 0u);
}

TEST_F(ResourceManagerContextTest, SvgzExpansionFailureLatchesBeforeAnotherDistinctFetch) {
  int fetchCount = 0;
  auto loader = std::make_unique<TestResourceLoader>([&fetchCount]() { ++fetchCount; });
  loader->addFile("first-broken.svgz", {0x1f, 0x8b, 0x00});
  loader->addFile("second-broken.svgz", {0x1f, 0x8b, 0x00});
  setResourceLoader(std::move(loader));
  int parseCount = 0;
  setSvgParseCallback(MakeProductionSvgParseCallback(parseCount));
  addImage("first-broken.svgz");
  addImage("second-broken.svgz");

  ParseWarningSink warnings;
  resourceManager_->loadResources(warnings, AcceptAnyFont);

  EXPECT_EQ(fetchCount, 1);
  EXPECT_EQ(parseCount, 0);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceBytes(*resourceManager_), 0u);
}

TEST_F(ResourceManagerContextTest, AddFontFacesHydratesUrlFontSources) {
  setResourceLoader(std::make_unique<TestResourceLoader>());
  auto maybeFontBytes = donner::DecodeBase64Data(kValidWoffBase64);
  ASSERT_TRUE(maybeFontBytes.hasResult());
  const auto& fontBytes = maybeFontBytes.result();

  css::FontFace urlFace;
  urlFace.familyName = "UrlFont";
  css::FontFaceSource urlSource;
  urlSource.kind = css::FontFaceSource::Kind::Url;
  urlSource.payload =
      RcString(std::string("data:application/x-font-woff;base64,") + std::string(kValidWoffBase64));
  urlFace.sources.push_back(urlSource);

  css::FontFace dataFace;
  dataFace.familyName = "DataFont";
  css::FontFaceSource dataSource;
  dataSource.kind = css::FontFaceSource::Kind::Data;
  dataSource.payload = std::make_shared<const std::vector<uint8_t>>(fontBytes);
  dataFace.sources.push_back(dataSource);

  const std::array<css::FontFace, 2> fontFaces{urlFace, dataFace};
  resourceManager_->addFontFaces(fontFaces);

  ParseWarningSink warnings;
  resourceManager_->loadResources(warnings, AcceptAnyFont);

  const auto& faces = resourceManager_->fontFaces();
  ASSERT_EQ(faces.size(), 2u);
  ASSERT_EQ(faces[0].sources.size(), 1u);
  EXPECT_EQ(faces[0].sources[0].kind, css::FontFaceSource::Kind::Data);

  const auto* hydratedData =
      std::get_if<std::shared_ptr<const std::vector<uint8_t>>>(&faces[0].sources[0].payload);
  ASSERT_NE(hydratedData, nullptr);
  ASSERT_NE(*hydratedData, nullptr);
  EXPECT_EQ(**hydratedData, fontBytes);

  ASSERT_EQ(faces[1].sources.size(), 1u);
  EXPECT_EQ(faces[1].sources[0].kind, css::FontFaceSource::Kind::Data);
  EXPECT_FALSE(warnings.hasWarnings());
}

TEST_F(ResourceManagerContextTest, EqualStylesheetFontFacesAreRegisteredOnce) {
  css::FontFace face;
  face.familyName = "StableFont";
  css::FontFaceSource source;
  source.kind = css::FontFaceSource::Kind::Local;
  source.payload = RcString("StableFont");
  face.sources.push_back(std::move(source));

  EXPECT_THAT(resourceManager_->registerStylesheetFontFace(face), testing::Optional(0u));
  EXPECT_THAT(resourceManager_->registerStylesheetFontFace(face), testing::Optional(0u));

  EXPECT_EQ(resourceManager_->fontFaces().size(), 1u);
  EXPECT_EQ(resourceManager_->pendingFontFaceCount(), 1u);
  EXPECT_FALSE(resourceManager_->stylesheetFontFaceLimitRejected());
}

TEST_F(ResourceManagerContextTest, LoadResourcesWarnsForUnsupportedAndMissingFontSources) {
  auto loader = std::make_unique<TestResourceLoader>();
  setResourceLoader(std::move(loader));

  css::FontFace invalidDataFace;
  invalidDataFace.familyName = "InvalidData";
  css::FontFaceSource invalidDataSource;
  invalidDataSource.kind = css::FontFaceSource::Kind::Data;
  invalidDataSource.payload =
      std::make_shared<const std::vector<uint8_t>>(std::vector<uint8_t>{0x00, 0x01, 0x02});
  invalidDataFace.sources.push_back(invalidDataSource);

  css::FontFace unsupportedFace;
  unsupportedFace.familyName = "Unsupported";
  css::FontFaceSource localSource;
  localSource.kind = css::FontFaceSource::Kind::Local;
  localSource.payload = RcString("Arial");
  unsupportedFace.sources.push_back(localSource);

  css::FontFace missingUrlFace;
  missingUrlFace.familyName = "MissingUrl";
  css::FontFaceSource missingUrlSource;
  missingUrlSource.kind = css::FontFaceSource::Kind::Url;
  missingUrlSource.payload = RcString("missing.woff");
  missingUrlFace.sources.push_back(missingUrlSource);

  const std::array<css::FontFace, 3> fontFaces{invalidDataFace, unsupportedFace, missingUrlFace};
  resourceManager_->addFontFaces(fontFaces);

  ParseWarningSink warnings;
  resourceManager_->loadResources(warnings, AcceptAnyFont);

  EXPECT_TRUE(warnings.hasWarnings());
  ASSERT_EQ(warnings.warnings().size(), 2u);
  EXPECT_NE(
      std::string_view(warnings.warnings()[0].reason).find("Unsupported font face source kind"),
      std::string_view::npos);
  EXPECT_NE(
      std::string_view(warnings.warnings()[1].reason).find("Could not load font missing.woff"),
      std::string_view::npos);
}

TEST_F(ResourceManagerContextTest, GetLoadedImageComponentReturnsExistingLoadedImage) {
  const Entity imageEntity = addImage("ignored");
  auto& loaded = registry_.emplace<LoadedImageComponent>(imageEntity);
  loaded.image = ImageResource{{0xFF, 0x00, 0x00, 0xFF}, 1, 1};

  const LoadedImageComponent* result =
      ResourceManagerContextTestPeer::getLoadedImageComponent(*resourceManager_, imageEntity);

  ASSERT_NE(result, nullptr);
  ASSERT_TRUE(result->image.has_value());
  EXPECT_EQ(result->image->width, 1);
  EXPECT_EQ(result->image->height, 1);
}

TEST_F(ResourceManagerContextTest, GetLoadedImageComponentReturnsNullWithoutImageComponent) {
  Entity entity = registry_.create();
  EXPECT_EQ(ResourceManagerContextTestPeer::getLoadedImageComponent(*resourceManager_, entity),
            nullptr);
}

TEST_F(ResourceManagerContextTest, GetLoadedImageComponentLoadsDataUriWithoutResourceLoader) {
  const Entity imageEntity = addImage(kTinyPngDataUrl);

  const LoadedImageComponent* result =
      ResourceManagerContextTestPeer::getLoadedImageComponent(*resourceManager_, imageEntity);

  ASSERT_NE(result, nullptr);
  ASSERT_TRUE(result->image.has_value());
  EXPECT_GT(result->image->width, 0);
  EXPECT_GT(result->image->height, 0);
}

TEST_F(ResourceManagerContextTest, GetLoadedImageComponentReturnsNullForSvgDataUri) {
  const Entity imageEntity = addImage(
      "data:image/svg+xml;base64,PHN2ZyB4bWxucz0iaHR0cDovL3d3dy53My5vcmcvMjAwMC9zdmciLz4=");

  EXPECT_EQ(ResourceManagerContextTestPeer::getLoadedImageComponent(*resourceManager_, imageEntity),
            nullptr);
}

}  // namespace
namespace {

SubDocumentCache& BindAdmissionCache(SVGDocument& document, SubDocumentCache::Limits limits = {}) {
  auto& registry = document.registry();
  auto& cache = registry.ctx().emplace<SubDocumentCache>(limits);
  EXPECT_TRUE(cache.bindFamily(registry));
  cache.setRootEntityCount(registry.storage<Entity>().size());
  return cache;
}

std::shared_ptr<DocumentResourceFamilyBudget> AdmissionFamily(SVGDocument& document) {
  return document.registry().ctx().get<DocumentResourceFamilyContext>().budget;
}

SubDocumentAdmission::Stats AdmissionStats(SVGDocument& document) {
  return SubDocumentAdmission::GetStats(*AdmissionFamily(document));
}

void AddFilterSvgReference(SVGDocument& document, const SVGDocumentHandle& referenced,
                           size_t count = 1) {
  auto& graph =
      document.svgElement().entityHandle().get_or_emplace<ComputedFilterComponent>().filterGraph;
  for (size_t index = 0; index < count; ++index) {
    filter_primitive::Image image;
    image.svgSubDocument = referenced;
    FilterNode node;
    node.primitive = std::move(image);
    graph.nodes.push_back(std::move(node));
  }
}

}  // namespace

TEST(SubDocumentAdmissionTest, FailedReentrantBindCannotPublishCallbackResult) {
  SVGDocument root;
  auto& cache = BindAdmissionCache(root, SubDocumentCache::Limits{
                                             .maximumAggregateEntities = 2,
                                         });
  ParseWarningSink warnings;
  const auto result = cache.getOrParse(
      "child.svg", {},
      [&](const std::vector<uint8_t>&, ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        EXPECT_EQ(AdmissionStats(root).pending, 1u);
        (void)root.registry().create();
        (void)root.registry().create();
        EXPECT_FALSE(cache.bindFamily(root.registry()));
        return MakeDocumentWithCanvas(8).handle();
      },
      warnings);
  EXPECT_FALSE(result);
  EXPECT_EQ(cache.size(), 0u);
  EXPECT_EQ(AdmissionStats(root).documents, 0u);
  EXPECT_EQ(AdmissionStats(root).pending, 0u);
  EXPECT_EQ(AdmissionStats(root).parseAttempts, 1u);
}

TEST(SubDocumentAdmissionTest, ReentrantRootCountsCannotUnderflowCandidateBounds) {
  SubDocumentCache cache(SubDocumentCache::Limits{
      .maximumAggregateEntities = 2,
      .maximumAggregatePayloadBytes = 4,
  });
  ParseWarningSink warnings;
  const auto result = cache.getOrParse(
      "child.svg", {},
      [&](const std::vector<uint8_t>&, ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        cache.setRootEntityCount(std::numeric_limits<size_t>::max());
        cache.setRootPayloadBytes(std::numeric_limits<size_t>::max());
        return MakeDocumentWithCanvas(8).handle();
      },
      warnings);
  EXPECT_FALSE(result);
  EXPECT_EQ(cache.size(), 0u);
}

TEST(SubDocumentAdmissionTest, FailedCallbacksRefundSlotsButRetainAttempts) {
  SVGDocument root;
  auto& cache = BindAdmissionCache(root, SubDocumentCache::Limits{
                                             .maximumDocuments = 1,
                                             .maximumParseAttempts = 3,
                                         });
  ParseWarningSink warnings;
  EXPECT_FALSE(cache.getOrParse("missing.svg", {}, MakeFailingCallback(), warnings));
  EXPECT_EQ(AdmissionStats(root).pending, 0u);
  EXPECT_EQ(AdmissionStats(root).parseAttempts, 1u);
  const auto nullHandle = [](const std::vector<uint8_t>&,
                             ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
    return SVGDocumentHandle{};
  };
  EXPECT_FALSE(cache.getOrParse("null.svg", {}, nullHandle, warnings));
  EXPECT_EQ(AdmissionStats(root).pending, 0u);
  EXPECT_EQ(AdmissionStats(root).documents, 0u);
  EXPECT_EQ(AdmissionStats(root).parseAttempts, 2u);
  EXPECT_TRUE(cache.getOrParse("valid.svg", {}, MakeDocumentCallback(8), warnings));
  EXPECT_EQ(AdmissionStats(root).documents, 1u);
  EXPECT_EQ(AdmissionStats(root).pending, 0u);
  EXPECT_EQ(AdmissionStats(root).parseAttempts, 3u);
}

TEST(SubDocumentAdmissionTest, ReentrantCallbackCannotSpendReservedDocumentSlot) {
  SVGDocument root;
  auto& cache = BindAdmissionCache(root, SubDocumentCache::Limits{
                                             .maximumDocuments = 1,
                                         });
  int nestedCalls = 0;
  ParseWarningSink warnings;
  const auto result = cache.getOrParse(
      "outer.svg", {},
      [&](const std::vector<uint8_t>&, ParseWarningSink& sink) -> std::optional<SVGDocumentHandle> {
        EXPECT_EQ(AdmissionStats(root).pending, 1u);
        EXPECT_FALSE(cache.getOrParse(
            "nested.svg", {},
            [&](const std::vector<uint8_t>&,
                ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
              ++nestedCalls;
              return MakeDocumentWithCanvas(9).handle();
            },
            sink));
        return MakeDocumentWithCanvas(8).handle();
      },
      warnings);
  ASSERT_TRUE(result);
  EXPECT_EQ(nestedCalls, 0);
  EXPECT_EQ(AdmissionStats(root).documents, 1u);
  EXPECT_EQ(AdmissionStats(root).pending, 0u);
  EXPECT_EQ(AdmissionStats(root).parseAttempts, 1u);
}

TEST(SubDocumentAdmissionTest, NewlyJoinedRequesterRejectsInFlightAndLaterUnreservedCalls) {
  SVGDocument root;
  auto& cache = BindAdmissionCache(root);
  SubDocumentCache sibling;
  ASSERT_TRUE(sibling.bindFamily(root.registry()));
  SVGDocument requester;
  auto& requesterCache = BindAdmissionCache(requester, SubDocumentCache::Limits{
                                                           .maximumDocuments = 1,
                                                       });
  ParseWarningSink warnings;
  const auto result = cache.getOrParse(
      "child.svg", {},
      [&](const std::vector<uint8_t>&, ParseWarningSink& sink) -> std::optional<SVGDocumentHandle> {
        EXPECT_TRUE(requesterCache.getOrParse(
            "root.svg", {},
            [&](const std::vector<uint8_t>&,
                ParseWarningSink&) -> std::optional<SVGDocumentHandle> { return root.handle(); },
            sink));
        return MakeDocumentWithCanvas(8).handle();
      },
      warnings);
  EXPECT_FALSE(result);
  EXPECT_EQ(cache.size(), 0u);
  EXPECT_EQ(AdmissionStats(root).pending, 0u);
  EXPECT_EQ(AdmissionStats(root).documents, 0u);
  EXPECT_EQ(AdmissionStats(requester).documents, 1u);
  int laterCalls = 0;
  EXPECT_FALSE(sibling.getOrParse(
      "later.svg", {},
      [&](const std::vector<uint8_t>&, ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        ++laterCalls;
        return MakeDocumentWithCanvas(9).handle();
      },
      warnings));
  EXPECT_EQ(laterCalls, 0);
}

TEST(SubDocumentAdmissionTest, CacheAliasesMovesAndRawRegistryOwnersRetainOneLease) {
  SVGDocument root;
  const Entity imageEntity = root.registry().create();
  auto& cache = BindAdmissionCache(root, SubDocumentCache::Limits{
                                             .maximumDocuments = 2,
                                         });
  auto child = MakeDocumentWithCanvas(8).handle();
  auto rawRegistry = child->sharedRegistry();
  const auto callback = [&](const std::vector<uint8_t>&,
                            ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
    return child;
  };
  ParseWarningSink warnings;
  auto first = cache.getOrParse("one.svg", {}, callback, warnings);
  auto alias = cache.getOrParse("two.svg", {}, callback, warnings);
  ASSERT_TRUE(first);
  ASSERT_TRUE(alias);
  EXPECT_EQ(*first, *alias);
  EXPECT_EQ(AdmissionStats(root).documents, 1u);
  EXPECT_EQ(AdmissionStats(root).parseAttempts, 2u);
  {
    auto facade = SVGDocument::CreateFromHandle(*first);
    auto copy = facade;
    EXPECT_EQ(copy.handle(), *first);
    EXPECT_EQ(AdmissionStats(root).documents, 1u);
  }
  root.registry().emplace<LoadedSVGImageComponent>(imageEntity, child);
  auto moved = std::move(cache);
  EXPECT_EQ(moved.get("one.svg"), first);
  moved = SubDocumentCache();
  root.registry().ctx().erase<SubDocumentCache>();
  child.reset();
  first.reset();
  alias.reset();
  EXPECT_EQ(AdmissionStats(root).documents, 1u);
  root.registry().remove<LoadedSVGImageComponent>(imageEntity);
  EXPECT_EQ(AdmissionStats(root).documents, 1u);
  rawRegistry.reset();
  EXPECT_EQ(AdmissionStats(root).documents, 0u);
  EXPECT_EQ(AdmissionStats(root).entities, 2u);
}

TEST(SubDocumentAdmissionTest, ForeignFilterOnlyGraphCannotEscapeDocumentAdmission) {
  SVGDocument root;
  auto& cache = BindAdmissionCache(root, SubDocumentCache::Limits{
                                             .maximumDocuments = 1,
                                         });
  SVGDocument::Settings settings;
  auto foreignFamily = std::make_shared<DocumentResourceFamilyBudget>();
  settings.resourceFamilyBudget = foreignFamily;
  SVGDocument foreign(std::move(settings));
  auto leaf = MakeDocumentWithCanvas(8).handle();
  AddFilterSvgReference(foreign, leaf);
  ParseWarningSink warnings;
  EXPECT_FALSE(cache.getOrParse(
      "foreign.svg", {},
      [&](const std::vector<uint8_t>&, ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        return foreign.handle();
      },
      warnings));
  EXPECT_EQ(AdmissionStats(root).documents, 0u);
  EXPECT_EQ(AdmissionStats(root).pending, 0u);
  EXPECT_EQ(foreign.registry().ctx().get<DocumentResourceFamilyContext>().budget, foreignFamily);
  EXPECT_EQ(foreign.registry().ctx().get<ResourceManagerContext>().processingMode(),
            ProcessingMode::DynamicInteractive);
}

TEST(SubDocumentAdmissionTest, CrossFamilyFailureLeavesNoPartialChargesOrMemberships) {
  SVGDocument root;
  auto& cache = BindAdmissionCache(root, SubDocumentCache::Limits{
                                             .maximumDocuments = 4,
                                         });
  SVGDocument requester;
  auto& requesterCache = BindAdmissionCache(requester, SubDocumentCache::Limits{
                                                           .maximumDocuments = 2,
                                                       });
  ParseWarningSink warnings;
  ASSERT_TRUE(requesterCache.getOrParse(
      "root.svg", {},
      [&](const std::vector<uint8_t>&, ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        return root.handle();
      },
      warnings));
  SVGDocument foreign;
  AddFilterSvgReference(foreign, MakeDocumentWithCanvas(8).handle());
  const auto callback = [&](const std::vector<uint8_t>&,
                            ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
    return foreign.handle();
  };
  EXPECT_FALSE(cache.getOrParse("foreign.svg", {}, callback, warnings));
  EXPECT_EQ(AdmissionStats(root).documents, 0u);
  EXPECT_EQ(AdmissionStats(root).pending, 0u);
  EXPECT_EQ(AdmissionStats(requester).documents, 1u);
  EXPECT_EQ(AdmissionStats(requester).pending, 0u);
  SVGDocument::Settings settings;
  settings.resourceFamilyBudget = AdmissionFamily(root);
  SVGDocument other(std::move(settings));
  auto& otherCache = BindAdmissionCache(other);
  EXPECT_TRUE(otherCache.getOrParse("foreign.svg", {}, callback, warnings));
  EXPECT_EQ(AdmissionStats(root).documents, 3u);
  EXPECT_EQ(AdmissionStats(requester).documents, 1u);
}

TEST(SubDocumentAdmissionTest, CyclicReturnedGraphAndOwnerReferenceAreRejected) {
  SVGDocument root;
  auto& cache = BindAdmissionCache(root);
  SVGDocument foreign;
  AddFilterSvgReference(foreign, foreign.handle());
  ParseWarningSink warnings;
  EXPECT_FALSE(cache.getOrParse(
      "cycle.svg", {},
      [&](const std::vector<uint8_t>&, ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        return foreign.handle();
      },
      warnings));
  foreign.svgElement().entityHandle().remove<ComputedFilterComponent>();
  SubDocumentCache other;
  ASSERT_TRUE(other.bindFamily(root.registry()));
  EXPECT_FALSE(other.getOrParse(
      "owner.svg", {},
      [&](const std::vector<uint8_t>&, ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        return root.handle();
      },
      warnings));
  EXPECT_EQ(AdmissionStats(root).documents, 0u);
  EXPECT_EQ(AdmissionStats(root).pending, 0u);
}

TEST(SubDocumentAdmissionTest, NestedReferenceToTheOwnerIsRejectedWithoutItsAccess) {
  if (!kThreadingEnabled) {
    GTEST_SKIP() << "Documents have no locks without threading";
  }
  SVGDocument root;
  auto& cache = BindAdmissionCache(root);
  SVGDocument foreign;
  AddFilterSvgReference(foreign, root.handle());
  root.setThreadingMode(ThreadingMode::ConcurrentDom);
  foreign.setThreadingMode(ThreadingMode::ConcurrentDom);
  ParseWarningSink warnings;
  EXPECT_THAT(
      cache.getOrParse(
          "cycle.svg", {},
          [&](const std::vector<uint8_t>&, ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
            return foreign.handle();
          },
          warnings),
      testing::Eq(std::nullopt));
  EXPECT_THAT(foreign.handle()->accessDiagnostics().writeAccesses, testing::Eq(1u));
  EXPECT_THAT(root.handle()->accessDiagnostics().writeAccesses, testing::Eq(0u));
}

TEST(SubDocumentAdmissionTest, WalkHoldsNoDocumentWhileItWaitsForAnother) {
  if (!kThreadingEnabled) {
    GTEST_SKIP() << "Documents have no locks without threading";
  }
  SVGDocument root;
  auto& cache = BindAdmissionCache(root);
  SVGDocument first;
  SVGDocument second;
  AddFilterSvgReference(first, second.handle());
  AddFilterSvgReference(second, first.handle());
  first.setThreadingMode(ThreadingMode::ConcurrentDom);
  second.setThreadingMode(ThreadingMode::ConcurrentDom);

  std::latch reading(1);
  std::latch checked(1);
  std::thread reader([&] {
    const DocumentReadAccess access(*second.handle());
    reading.count_down();
    checked.wait();
  });
  reading.wait();
  std::optional<SVGDocumentHandle> admitted;
  std::atomic<bool> finished = false;
  std::thread walker([&] {
    ParseWarningSink warnings;
    admitted = cache.getOrParse(
        "cycle.svg", {},
        [&](const std::vector<uint8_t>&, ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
          return first.handle();
        },
        warnings);
    finished = true;
  });
  // No reader can enter a document once a writer waits for it.
  while (!finished && DocumentReadAccess::tryAcquire(*second.handle())) {
    std::this_thread::yield();
  }
  EXPECT_THAT(finished.load(), testing::IsFalse()) << "The walk did not wait for the document";
  EXPECT_THAT(first.handle()->accessDiagnostics().writeLockHeld, testing::IsFalse());
  checked.count_down();
  reader.join();
  walker.join();
  EXPECT_THAT(admitted, testing::Eq(std::nullopt));
  // The documents own each other through their filters.
  const DocumentWriteAccess access = first.writeAccess();
  first.svgElement().entityHandle().remove<ComputedFilterComponent>();
}

TEST(SubDocumentAdmissionTest, TraversalBoundsAliasedEdgesAsWellAsDistinctDocuments) {
  SVGDocument root;
  auto& cache = BindAdmissionCache(root, SubDocumentCache::Limits{
                                             .maximumDocuments = 2,
                                             .maximumAggregateEntities = 3,
                                         });
  SVGDocument foreign;
  AddFilterSvgReference(foreign, MakeDocumentWithCanvas(8).handle(), 16);
  ParseWarningSink warnings;
  EXPECT_FALSE(cache.getOrParse(
      "aliases.svg", {},
      [&](const std::vector<uint8_t>&, ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        return foreign.handle();
      },
      warnings));
  EXPECT_EQ(AdmissionStats(root).documents, 0u);
  EXPECT_EQ(AdmissionStats(root).pending, 0u);
}

TEST(SubDocumentAdmissionTest, EntityHighWaterPersistsUntilRegistryRetirement) {
  SVGDocument root;
  auto& cache = BindAdmissionCache(root, SubDocumentCache::Limits{
                                             .maximumAggregateEntities = 3,
                                         });
  auto child = MakeDocumentWithCanvas(8).handle();
  ParseWarningSink warnings;
  auto retained = cache.getOrParse(
      "child.svg", {},
      [&](const std::vector<uint8_t>&, ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
        return child;
      },
      warnings);
  ASSERT_TRUE(retained);
  const Entity extra = child->registry().create();
  ASSERT_TRUE(cache.bindFamily(root.registry()));
  EXPECT_EQ(AdmissionStats(root).entities, 3u);
  child->registry().destroy(extra);
  ASSERT_TRUE(cache.bindFamily(root.registry()));
  EXPECT_EQ(AdmissionStats(root).entities, 3u);
  (void)child->registry().create();
  (void)child->registry().create();
  EXPECT_FALSE(cache.bindFamily(root.registry()));
  EXPECT_FALSE(cache.get("child.svg"));
  EXPECT_EQ(AdmissionStats(root).entities, 3u);
  root.registry().ctx().erase<SubDocumentCache>();
  retained.reset();
  child.reset();
  EXPECT_EQ(AdmissionStats(root).entities, 1u);
  EXPECT_EQ(AdmissionStats(root).documents, 0u);
}

TEST(SubDocumentAdmissionTest, ExpiredSecondaryFamilyDoesNotConstrainLaterForeignLoads) {
  SVGDocument foreign;
  std::weak_ptr<DocumentResourceFamilyBudget> retiredFamily;
  ParseWarningSink warnings;
  {
    SVGDocument root;
    auto& cache = BindAdmissionCache(root, SubDocumentCache::Limits{
                                               .maximumDocuments = 1,
                                           });
    retiredFamily = AdmissionFamily(root);
    ASSERT_TRUE(cache.getOrParse(
        "foreign.svg", {},
        [&](const std::vector<uint8_t>&, ParseWarningSink&) -> std::optional<SVGDocumentHandle> {
          return foreign.handle();
        },
        warnings));
    auto& foreignCache = BindAdmissionCache(foreign);
    EXPECT_EQ(AdmissionStats(root).documents, 1u);
    EXPECT_EQ(foreignCache.size(), 0u);
  }
  EXPECT_TRUE(retiredFamily.expired());
  auto& foreignCache = foreign.registry().ctx().get<SubDocumentCache>();
  ASSERT_TRUE(foreignCache.bindFamily(foreign.registry()));
  EXPECT_TRUE(foreignCache.getOrParse("child.svg", {}, MakeDocumentCallback(8), warnings));
  EXPECT_EQ(AdmissionStats(foreign).documents, 1u);
}

TEST(SubDocumentAdmissionTest, ReentrantLocalCacheCannotExceedDocumentLimit) {
  SubDocumentCache cache(SubDocumentCache::Limits{.maximumDocuments = 1});
  ParseWarningSink warnings;
  const auto outer = cache.getOrParse(
      "outer.svg", {},
      [&](const std::vector<uint8_t>&, ParseWarningSink& sink) -> std::optional<SVGDocumentHandle> {
        EXPECT_TRUE(cache.getOrParse("inner.svg", {}, MakeDocumentCallback(8), sink));
        return MakeDocumentWithCanvas(9).handle();
      },
      warnings);
  EXPECT_FALSE(outer);
  EXPECT_EQ(cache.size(), 1u);
  EXPECT_TRUE(cache.get("inner.svg"));
}

TEST_F(ResourceManagerContextTest, BatchPrefetchEnforcesPerResponseAndCumulativeByteBudget) {
  ResourceManagerContextTestPeer::setRemainingResourceBytes(*resourceManager_, 10);
  std::vector<std::string> requested;

  class TrackingLoader : public ResourceLoaderInterface {
  public:
    TrackingLoader(std::vector<std::string>& requested,
                   std::unordered_map<std::string, std::vector<uint8_t>> files)
        : requested_(requested), files_(std::move(files)) {}
    std::variant<std::vector<uint8_t>, ResourceLoaderError> fetchExternalResource(
        std::string_view url) override {
      requested_.emplace_back(url);
      if (const auto it = files_.find(std::string(url)); it != files_.end()) {
        return it->second;
      }
      return ResourceLoaderError::NotFound;
    }

  private:
    std::vector<std::string>& requested_;
    std::unordered_map<std::string, std::vector<uint8_t>> files_;
  };

  setResourceLoader(std::make_unique<TrackingLoader>(
      requested, std::unordered_map<std::string, std::vector<uint8_t>>{
                     {"one.png", std::vector<uint8_t>(6, 1)},
                     {"two.png", std::vector<uint8_t>(6, 2)},
                     {"three.png", std::vector<uint8_t>(6, 3)},
                 }));
  addImage("one.png");
  addImage("two.png");
  addImage("three.png");

  const auto pending = resourceManager_->collectPendingExternalFetches(
      /*includeImages=*/true, /*includeStylesheetImports=*/false, /*includeFonts=*/false);
  ASSERT_EQ(pending.urls.size(), 3u);
  EXPECT_EQ(pending.remainingBytes, 10u);

  size_t attemptedCount = 0;
  auto fetched =
      ResourceManagerContext::fetchPendingExternalResources(pending, {}, &attemptedCount);
  EXPECT_EQ(attemptedCount, 2u);
  EXPECT_EQ(requested.size(), 2u)
      << "Batch prefetch must stop after cumulative byte overflow without fetching later URLs";
  ASSERT_EQ(fetched.size(), 2u);
  EXPECT_EQ(fetched[0].first, requested[0]);
  EXPECT_EQ(fetched[1].first, requested[1]);
  EXPECT_THAT(fetched[0].second, testing::VariantWith<std::vector<uint8_t>>(testing::SizeIs(6)));
  EXPECT_THAT(fetched[1].second,
              testing::VariantWith<ResourceLoaderError>(ResourceLoaderError::TooLarge));

  resourceManager_->releaseUnusedFetchAttempts(
      pending.cacheGeneration, pending.urls.size() - attemptedCount, attemptedCount);
  resourceManager_->commitFetchedExternalResources(pending.cacheGeneration, pending.urls,
                                                   std::move(fetched), pending.attemptsReserved);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceBytes(*resourceManager_), 0u)
      << "Oversized non-import prefetch response must charge/latch remainingResourceBytes_";
  EXPECT_TRUE(resourceManager_->fetchSecurityStats().rejected);
  EXPECT_EQ(resourceManager_->fetchSecurityStats().cachedBytes, 6u);

  // Per-response cap check.
  requested.clear();
  ResourceManagerContext perResponse(registry_, 100, 10);
  perResponse.setResourceLoader(std::make_unique<TrackingLoader>(
      requested, std::unordered_map<std::string, std::vector<uint8_t>>{
                     {"big.png", std::vector<uint8_t>(5, 9)},
                     {"small.png", std::vector<uint8_t>(1, 1)},
                 }));
  ResourceManagerContext::PendingExternalFetches singleCap;
  singleCap.loader = ResourceManagerContextTestPeer::loader(perResponse);
  singleCap.maximumResourceSize = 4;
  singleCap.remainingBytes = 100;
  singleCap.remainingAttempts = 10;
  singleCap.urls = {{"big.png", false}, {"small.png", false}};
  const auto capped = ResourceManagerContext::fetchPendingExternalResources(singleCap);
  EXPECT_THAT(requested, testing::ElementsAre("big.png"));
  ASSERT_EQ(capped.size(), 1u);
  EXPECT_THAT(capped[0].second,
              testing::VariantWith<ResourceLoaderError>(ResourceLoaderError::TooLarge));
}

TEST_F(ResourceManagerContextTest, BatchPrefetchEnforcesAttemptBudget) {
  ResourceManagerContext limited(registry_, 1024, 1);
  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("a.png", {1, 2});
  loader->addFile("b.png", {3, 4});
  limited.setResourceLoader(std::move(loader));

  ResourceManagerContext::PendingExternalFetches pending;
  pending.loader = ResourceManagerContextTestPeer::loader(limited);
  pending.maximumResourceSize = 1024;
  pending.remainingBytes = 1024;
  pending.remainingAttempts = 1;
  pending.urls = {{"a.png", false}, {"b.png", false}};

  size_t attemptedCount = 0;
  const auto fetched =
      ResourceManagerContext::fetchPendingExternalResources(pending, {}, &attemptedCount);
  EXPECT_EQ(attemptedCount, 1u);
  ASSERT_EQ(fetched.size(), 2u);
  EXPECT_THAT(fetched[0].second, testing::VariantWith<std::vector<uint8_t>>(testing::_));
  EXPECT_THAT(fetched[1].second,
              testing::VariantWith<ResourceLoaderError>(ResourceLoaderError::TooLarge));
}

TEST_F(ResourceManagerContextTest, BatchPrefetchRejectsStaleCacheGenerationAndKeepsLoaderAlive) {
  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("a.png", {1, 2, 3});
  setResourceLoader(std::move(loader));
  addImage("a.png");

  const auto pending = resourceManager_->collectPendingExternalFetches(
      /*includeImages=*/true, /*includeStylesheetImports=*/false, /*includeFonts=*/false);
  ASSERT_EQ(pending.urls.size(), 1u);

  // Replace the loader mid-fetch; shared ownership must keep pending.loader alive, and the stale
  // cacheGeneration must prevent committing into the new loader's cache.
  setResourceLoader(nullptr);
  auto fetched = ResourceManagerContext::fetchPendingExternalResources(pending);
  ASSERT_EQ(fetched.size(), 1u);
  ASSERT_THAT(fetched[0].second, testing::VariantWith<std::vector<uint8_t>>(testing::_));

  resourceManager_->commitFetchedExternalResources(pending.cacheGeneration, pending.urls,
                                                   std::move(fetched), pending.attemptsReserved);
  EXPECT_TRUE(ResourceManagerContextTestPeer::externalFetchCacheEmpty(*resourceManager_));
  EXPECT_EQ(resourceManager_->fetchSecurityStats().attempts, 0u);
}

TEST_F(ResourceManagerContextTest, BatchPrefetchMismatchedUrlAborts) {
  std::vector<ResourceManagerContext::PendingExternalUrl> entries = {{"expected.png", false}};
  std::vector<std::pair<std::string, ResourceManagerContext::FetchedExternalResource>> fetched = {
      {"different.png", std::vector<uint8_t>{1}}};
  EXPECT_DEATH(resourceManager_->commitFetchedExternalResources(resourceManager_->cacheGeneration(),
                                                                entries, std::move(fetched)),
               "Fetched external resource batch does not match collected metadata");
}

TEST_F(ResourceManagerContextTest, BatchPrefetchCrossKindUrlChargesOnce) {
  const std::string css = "rect { fill: green; }";
  const std::vector<uint8_t> cssBytes(css.begin(), css.end());
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><style>@import url(shared.css);</style><rect/></svg>)",
      warnings);
  ASSERT_THAT(parsed, NoParseError());
  auto& doc = parsed.result();
  auto& rm = doc.registry().ctx().get<ResourceManagerContext>();
  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("shared.css", cssBytes);
  rm.setResourceLoader(std::move(loader));

  const size_t initialRemaining = ResourceManagerContextTestPeer::remainingResourceBytes(rm);
  std::vector<ResourceManagerContext::PendingExternalUrl> entries = {
      {"shared.css", /*isStylesheetImport=*/false}};
  std::vector<std::pair<std::string, ResourceManagerContext::FetchedExternalResource>> fetched = {
      {"shared.css", cssBytes}};
  rm.commitFetchedExternalResources(rm.cacheGeneration(), entries, std::move(fetched));
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceBytes(rm),
            initialRemaining - cssBytes.size());

  EXPECT_TRUE(rm.loadStylesheetImports(warnings));
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceBytes(rm),
            initialRemaining - cssBytes.size())
      << "Consuming a precharged entry via @import must neither double-charge nor bypass budget";
}

TEST_F(ResourceManagerContextTest, BatchPrefetchPrechargedFontCreditExactAccounting) {
  const std::vector<uint8_t> fontBytes(16, 0x42);
  ResourceManagerContext exact(registry_, fontBytes.size(), 4);
  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("exact.ttf", fontBytes);
  exact.setResourceLoader(std::move(loader));

  css::FontFace face;
  face.familyName = RcString("Exact");
  face.sources.push_back(
      css::FontFaceSource{css::FontFaceSource::Kind::Url, RcString("exact.ttf")});
  exact.addFontFaces(std::span<const css::FontFace>(&face, 1));

  const auto pending = exact.collectPendingExternalFetches(
      /*includeImages=*/false, /*includeStylesheetImports=*/false, /*includeFonts=*/true);
  ASSERT_EQ(pending.urls.size(), 1u);
  auto fetched = ResourceManagerContext::fetchPendingExternalResources(pending);
  exact.commitFetchedExternalResources(pending.cacheGeneration, pending.urls, std::move(fetched),
                                       pending.attemptsReserved);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceBytes(exact), 0u);
  EXPECT_EQ(ResourceManagerContextTestPeer::prechargedExternalBytesCount(exact), 1u);

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  exact.loadResources(warnings, AcceptAnyFont);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceBytes(exact), 0u);
  EXPECT_EQ(ResourceManagerContextTestPeer::prechargedExternalBytesCount(exact), 0u);
  EXPECT_EQ(exact.fontFaces()[0].sources[0].kind, css::FontFaceSource::Kind::Data)
      << "Precharged font bytes must not be rejected against the already-decremented budget";
}

TEST_F(ResourceManagerContextTest, BatchPrefetchScansPastDataAndFailedFontSources) {
  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("working.ttf", {1, 2, 3});
  setResourceLoader(std::move(loader));

  css::FontFace face;
  face.familyName = RcString("Fallback");
  face.sources.push_back(css::FontFaceSource{css::FontFaceSource::Kind::Url,
                                             RcString("data:font/ttf;base64,dGVzdA==")});
  face.sources.push_back(
      css::FontFaceSource{css::FontFaceSource::Kind::Url, RcString("broken.ttf")});
  face.sources.push_back(
      css::FontFaceSource{css::FontFaceSource::Kind::Url, RcString("working.ttf")});
  resourceManager_->addFontFaces(std::span<const css::FontFace>(&face, 1));

  const auto firstPending = resourceManager_->collectPendingExternalFetches(
      /*includeImages=*/false, /*includeStylesheetImports=*/false, /*includeFonts=*/true);
  ASSERT_EQ(firstPending.urls.size(), 1u);
  EXPECT_EQ(firstPending.urls[0].url, "broken.ttf");

  auto firstFetched = ResourceManagerContext::fetchPendingExternalResources(firstPending);
  resourceManager_->commitFetchedExternalResources(firstPending.cacheGeneration, firstPending.urls,
                                                   std::move(firstFetched),
                                                   firstPending.attemptsReserved);

  const auto secondPending = resourceManager_->collectPendingExternalFetches(
      /*includeImages=*/false, /*includeStylesheetImports=*/false, /*includeFonts=*/true);
  ASSERT_EQ(secondPending.urls.size(), 1u);
  EXPECT_EQ(secondPending.urls[0].url, "working.ttf");
}

TEST_F(ResourceManagerContextTest, BatchPrefetchReservesAttemptsAcrossConcurrentCollectors) {
  ResourceManagerContext limited(registry_, 1024, 3);
  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("a.png", {1, 2});
  loader->addFile("b.png", {3, 4});
  limited.setResourceLoader(std::move(loader));
  addImage("a.png");
  addImage("b.png");

  const auto first = limited.collectPendingExternalFetches(
      /*includeImages=*/true, /*includeStylesheetImports=*/false, /*includeFonts=*/false);
  ASSERT_EQ(first.urls.size(), 2u);
  EXPECT_TRUE(first.attemptsReserved);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceFetchAttempts(limited), 1u);

  // Before the first batch commits, a second collector sees only the remaining allowance.
  const auto second = limited.collectPendingExternalFetches(
      /*includeImages=*/true, /*includeStylesheetImports=*/false, /*includeFonts=*/false);
  ASSERT_EQ(second.urls.size(), 1u);
  EXPECT_TRUE(second.attemptsReserved);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceFetchAttempts(limited), 0u);

  // A third collector cannot reserve anything once the allowance is exhausted.
  const auto third = limited.collectPendingExternalFetches(
      /*includeImages=*/true, /*includeStylesheetImports=*/false, /*includeFonts=*/false);
  EXPECT_TRUE(third.urls.empty());

  auto firstFetched = ResourceManagerContext::fetchPendingExternalResources(first);
  auto secondFetched = ResourceManagerContext::fetchPendingExternalResources(second);
  ASSERT_EQ(firstFetched.size(), 2u);
  ASSERT_EQ(secondFetched.size(), 1u);
  EXPECT_THAT(firstFetched[0].second, testing::VariantWith<std::vector<uint8_t>>(testing::_));
  EXPECT_THAT(firstFetched[1].second, testing::VariantWith<std::vector<uint8_t>>(testing::_));
  EXPECT_THAT(secondFetched[0].second, testing::VariantWith<std::vector<uint8_t>>(testing::_));

  limited.releaseUnusedFetchAttempts(first.cacheGeneration, 0, first.urls.size());
  limited.commitFetchedExternalResources(first.cacheGeneration, first.urls, std::move(firstFetched),
                                         first.attemptsReserved);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceFetchAttempts(limited), 0u);
  EXPECT_EQ(ResourceManagerContextTestPeer::inFlightReservedFetchAttempts(limited), 1u);
  EXPECT_EQ(limited.fetchSecurityStats().attempts, 2u);

  // The second batch collides with the already-populated cache on commit and must NOT refund the
  // loader call that already ran.
  limited.releaseUnusedFetchAttempts(second.cacheGeneration, 0, second.urls.size());
  limited.commitFetchedExternalResources(second.cacheGeneration, second.urls,
                                         std::move(secondFetched), second.attemptsReserved);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceFetchAttempts(limited), 0u);
  EXPECT_EQ(ResourceManagerContextTestPeer::inFlightReservedFetchAttempts(limited), 0u);
  EXPECT_EQ(limited.fetchSecurityStats().attempts, 2u);
}

TEST_F(ResourceManagerContextTest, BatchPrefetchCancellationKeepsExecutedAttemptsCharged) {
  ResourceManagerContext limited(registry_, 1024, 2);
  std::atomic<int> loaderCalls = 0;
  std::atomic<bool> cancel = false;

  class CancellingLoader : public ResourceLoaderInterface {
  public:
    CancellingLoader(std::atomic<int>& calls, std::atomic<bool>& cancel)
        : calls_(calls), cancel_(cancel) {}
    std::variant<std::vector<uint8_t>, ResourceLoaderError> fetchExternalResource(
        std::string_view /*url*/) override {
      calls_.fetch_add(1, std::memory_order_relaxed);
      cancel_.store(true, std::memory_order_relaxed);
      return std::vector<uint8_t>{1, 2};
    }

  private:
    std::atomic<int>& calls_;
    std::atomic<bool>& cancel_;
  };

  limited.setResourceLoader(std::make_unique<CancellingLoader>(loaderCalls, cancel));
  addImage("a.png");
  addImage("b.png");

  // First cancelled batch invokes the loader once, then cancels before the second URL.
  const auto first = limited.collectPendingExternalFetches(
      /*includeImages=*/true, /*includeStylesheetImports=*/false, /*includeFonts=*/false);
  ASSERT_EQ(first.urls.size(), 2u);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceFetchAttempts(limited), 0u);
  size_t attempted = 0;
  const auto firstFetched = ResourceManagerContext::fetchPendingExternalResources(
      first, [&] { return cancel.load(std::memory_order_relaxed); }, &attempted);
  EXPECT_TRUE(firstFetched.empty());
  EXPECT_EQ(attempted, 1u);
  EXPECT_EQ(loaderCalls.load(std::memory_order_relaxed), 1);

  // Only the unattempted reservation is returned; the stale generation check is also enforced.
  limited.releaseUnusedFetchAttempts(first.cacheGeneration + 1, 1, 1);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceFetchAttempts(limited), 0u);
  EXPECT_EQ(ResourceManagerContextTestPeer::inFlightReservedFetchAttempts(limited), 2u);
  limited.releaseUnusedFetchAttempts(first.cacheGeneration, first.urls.size() - attempted,
                                     attempted);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceFetchAttempts(limited), 1u);
  EXPECT_EQ(ResourceManagerContextTestPeer::inFlightReservedFetchAttempts(limited), 0u);

  // Second cancelled batch exhausts the final remaining attempt. There is only one URL left, so
  // the loader returns just as cancel trips and the caller discards the result without committing.
  cancel.store(false, std::memory_order_relaxed);
  const auto second = limited.collectPendingExternalFetches(
      /*includeImages=*/true, /*includeStylesheetImports=*/false, /*includeFonts=*/false);
  ASSERT_EQ(second.urls.size(), 1u);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceFetchAttempts(limited), 0u);
  EXPECT_EQ(ResourceManagerContextTestPeer::inFlightReservedFetchAttempts(limited), 1u);
  attempted = 0;
  auto secondFetched = ResourceManagerContext::fetchPendingExternalResources(
      second, [&] { return cancel.load(std::memory_order_relaxed); }, &attempted);
  EXPECT_TRUE(cancel.load(std::memory_order_relaxed));
  EXPECT_THAT(secondFetched, testing::SizeIs(1));
  secondFetched.clear();
  EXPECT_EQ(attempted, 1u);
  EXPECT_EQ(loaderCalls.load(std::memory_order_relaxed), 2);
  limited.releaseUnusedFetchAttempts(second.cacheGeneration, second.urls.size() - attempted,
                                     attempted);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceFetchAttempts(limited), 0u);
  EXPECT_EQ(ResourceManagerContextTestPeer::inFlightReservedFetchAttempts(limited), 0u);

  // Repeated cancelled draws stop collecting once the attempt limit is exhausted.
  const auto third = limited.collectPendingExternalFetches(
      /*includeImages=*/true, /*includeStylesheetImports=*/false, /*includeFonts=*/false);
  EXPECT_TRUE(third.urls.empty());
  EXPECT_EQ(loaderCalls.load(std::memory_order_relaxed), 2);
}

TEST_F(ResourceManagerContextTest, ReleaseUnusedFetchAttemptsClampsToConfiguredMaximum) {
  ResourceManagerContext limited(registry_, 1024, 2);
  addImage("a.png");
  limited.setResourceLoader(std::make_unique<TestResourceLoader>());
  const auto pending = limited.collectPendingExternalFetches(
      /*includeImages=*/true, /*includeStylesheetImports=*/false, /*includeFonts=*/false);
  ASSERT_EQ(pending.urls.size(), 1u);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceFetchAttempts(limited), 1u);

  limited.releaseUnusedFetchAttempts(pending.cacheGeneration, 100);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceFetchAttempts(limited), 2u);
  EXPECT_EQ(ResourceManagerContextTestPeer::inFlightReservedFetchAttempts(limited), 0u);
}

TEST_F(ResourceManagerContextTest,
       BatchPrefetchInFlightReservationDefersOverlappingLoadWithoutPoisoningBudget) {
  constexpr std::string_view kPngBase64 =
      "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+"
      "A8AAQUBAScY42YAAAAASUVORK5CYII=";
  auto decoded = DecodeBase64Data(kPngBase64);
  ASSERT_THAT(decoded, NoParseError());

  ResourceManagerContext limited(registry_, 4096, 1);
  auto loader = std::make_unique<TestResourceLoader>();
  loader->addFile("a.png", decoded.result());
  loader->addFile("b.png", decoded.result());
  limited.setResourceLoader(std::move(loader));
  const Entity imgA = addImage("a.png");

  // Batch A reserves the entire remaining attempt allowance while in flight.
  const auto batchA = limited.collectPendingExternalFetches(
      /*includeImages=*/true, /*includeStylesheetImports=*/false, /*includeFonts=*/false);
  ASSERT_EQ(batchA.urls.size(), 1u);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceFetchAttempts(limited), 0u);
  EXPECT_EQ(ResourceManagerContextTestPeer::inFlightReservedFetchAttempts(limited), 1u);

  // Overlapping batch B sees no unreserved URLs and proceeds into loadResources() before batch A
  // commits; it must defer without zeroing remainingResourceBytes_ or poisoning failedImageUrls_.
  const auto batchB = limited.collectPendingExternalFetches(
      /*includeImages=*/true, /*includeStylesheetImports=*/false, /*includeFonts=*/false);
  EXPECT_TRUE(batchB.urls.empty());
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  limited.loadResources(warnings, AcceptAnyFont);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceBytes(limited), 4096u);
  EXPECT_TRUE(ResourceManagerContextTestPeer::failedImageUrlsEmpty(limited));
  EXPECT_FALSE(limited.fetchSecurityStats().rejected);
  EXPECT_FALSE(registry_.all_of<LoadedImageComponent>(imgA));

  // Once batch A finishes, it settles the in-flight reservation and commits cleanly.
  size_t attempted = 0;
  auto fetchedA = ResourceManagerContext::fetchPendingExternalResources(batchA, {}, &attempted);
  ASSERT_EQ(attempted, 1u);
  ASSERT_EQ(fetchedA.size(), 1u);
  EXPECT_THAT(fetchedA[0].second, testing::VariantWith<std::vector<uint8_t>>(testing::_));
  limited.releaseUnusedFetchAttempts(batchA.cacheGeneration, batchA.urls.size() - attempted,
                                     attempted);
  EXPECT_EQ(ResourceManagerContextTestPeer::inFlightReservedFetchAttempts(limited), 0u);
  limited.commitFetchedExternalResources(batchA.cacheGeneration, batchA.urls, std::move(fetchedA),
                                         batchA.attemptsReserved);

  limited.loadResources(warnings, AcceptAnyFont);
  EXPECT_TRUE(registry_.all_of<LoadedImageComponent>(imgA));
  EXPECT_THAT(limited.getImageSize(imgA), testing::Optional(Vector2i(1, 1)));
  EXPECT_GT(ResourceManagerContextTestPeer::remainingResourceBytes(limited), 0u);

  // Now that remaining == 0 AND inFlight == 0 (genuine terminal exhaustion), an uncached image
  // must still fail closed and latch remainingResourceBytes_ = 0.
  addImage("b.png");
  limited.loadResources(warnings, AcceptAnyFont);
  EXPECT_EQ(ResourceManagerContextTestPeer::remainingResourceBytes(limited), 0u);
  EXPECT_TRUE(limited.fetchSecurityStats().rejected);
  EXPECT_FALSE(ResourceManagerContextTestPeer::failedImageUrlsEmpty(limited));
}

}  // namespace donner::svg::components
