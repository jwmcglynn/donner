/**
 * @file Tests of the document access that `draw()` takes. The caller needs none, a caller that
 * already holds access keeps it, and a concurrent-DOM frame is replayed without any.
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <latch>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/RcString.h"
#include "donner/base/encoding/Base64.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/tests/Runfiles.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/components/StylesheetComponent.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/RendererDriver.h"
#include "donner/svg/renderer/RendererTinySkia.h"
#include "donner/svg/resources/ResourceLoaderInterface.h"
#include "donner/svg/tests/ParserTestUtils.h"

namespace donner::svg {
namespace {

constexpr std::string_view kRedRect = R"(<rect width="9" height="9" fill="red"/>)";
constexpr std::string_view kBlueRect = R"(<rect width="9" height="9" fill="blue"/>)";
constexpr std::string_view kWideRect = R"(<rect width="14" height="9" fill="red"/>)";

/// What a single-threaded document with \p fragment draws.
RendererBitmap Reference(std::string_view fragment) {
  SVGDocument document = instantiateSubtree(fragment);
  Renderer renderer;
  renderer.draw(document);
  return renderer.takeSnapshot();
}

class RendererDrawAccessTest : public testing::TestWithParam<ThreadingMode> {
protected:
  /// A document with \p fragment in the threading mode under test.
  static SVGDocument MakeDocument(std::string_view fragment) {
    SVGDocument document = instantiateSubtree(fragment);
    document.setThreadingMode(GetParam());
    return document;
  }

  /// Whether the document tracks access at all in the threading mode under test.
  static bool TracksAccess() { return GetParam() == ThreadingMode::ConcurrentDom; }
};

TEST_P(RendererDrawAccessTest, CallerNeedsNoAccess) {
  SVGDocument document = MakeDocument(kRedRect);
  Renderer renderer;
  renderer.draw(document);
  EXPECT_FALSE(document.handle()->currentThreadHasAccess());
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), Reference(kRedRect),
                                       "draw_without_access",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_P(RendererDrawAccessTest, CallerWithAWarningSinkNeedsNoAccess) {
  SVGDocument document = MakeDocument(kRedRect);
  Renderer renderer;
  ParseWarningSink warnings;
  renderer.draw(document, warnings);
  EXPECT_FALSE(document.handle()->currentThreadHasAccess());
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), Reference(kRedRect),
                                       "draw_with_warning_sink_without_access",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_P(RendererDrawAccessTest, LaterDrawShowsAChangedOutline) {
  SVGDocument document = MakeDocument(kRedRect);
  std::optional<SVGElement> rect = document.querySelector("rect");
  ASSERT_THAT(rect, testing::Ne(std::nullopt));
  Renderer renderer;
  renderer.draw(document);
  rect->setAttribute("width", "14");
  renderer.draw(document);
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), Reference(kWideRect),
                                       "draw_after_outline_change",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_P(RendererDrawAccessTest, CallerKeepsItsWriteAccess) {
  SVGDocument document = MakeDocument(kRedRect);
  Renderer renderer;
  {
    const DocumentWriteAccess access = document.writeAccess();
    renderer.draw(document);
    EXPECT_EQ(document.handle()->currentThreadHasWriteAccess(), TracksAccess());
  }
  EXPECT_FALSE(document.handle()->currentThreadHasAccess());
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), Reference(kRedRect),
                                       "draw_under_write_access",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_P(RendererDrawAccessTest, OnlyReaderKeepsItsReadAccess) {
  SVGDocument document = MakeDocument(kRedRect);
  Renderer renderer;
  {
    const DocumentReadAccess access = document.readAccess();
    renderer.draw(document);
    EXPECT_FALSE(document.handle()->currentThreadHasWriteAccess());
    EXPECT_EQ(document.handle()->currentThreadHasAccess(), TracksAccess());
  }
  EXPECT_FALSE(document.handle()->currentThreadHasAccess());
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), Reference(kRedRect),
                                       "draw_under_read_access",
                                       editor::tests::PixelmatchIdentityParams());
}

INSTANTIATE_TEST_SUITE_P(ThreadingModes, RendererDrawAccessTest,
                         testing::Values(ThreadingMode::SingleThreaded,
                                         ThreadingMode::ConcurrentDom),
                         [](const testing::TestParamInfo<ThreadingMode>& info) {
                           return info.param == ThreadingMode::ConcurrentDom ? "ConcurrentDom"
                                                                             : "SingleThreaded";
                         });

/// Records whether the drawing thread holds document access when a frame starts. If it does not,
/// changes the document from another thread there and waits for that change.
class MutateAtFrameStart : public RendererTinySkia {
public:
  MutateAtFrameStart(SVGDocument& document, SVGElement element)
      : document_(document), element_(std::move(element)) {}

  void beginFrame(const RenderViewport& viewport) override {
    ++frames;
    heldAccess = document_.handle()->currentThreadHasAccess();
    if (!heldAccess) {
      std::thread([this] { element_.setAttribute("fill", "blue"); }).join();
    }
    RendererTinySkia::beginFrame(viewport);
  }

  int frames = 0;           ///< Frames begun.
  bool heldAccess = false;  ///< Whether the drawing thread held document access at frame start.

private:
  SVGDocument& document_;
  SVGElement element_;
};

TEST(RendererDrawAccessConcurrentTest, FrameIsReplayedWithoutDocumentAccess) {
  SVGDocument expectedDocument = instantiateSubtree(kRedRect);
  RendererTinySkia reference;
  reference.draw(expectedDocument);

  for (const bool retained : {false, true}) {
    SCOPED_TRACE(testing::Message() << "retained spans " << retained);
    SVGDocument document = instantiateSubtree(kRedRect);
    std::optional<SVGElement> rect = document.querySelector("rect");
    ASSERT_THAT(rect, testing::Ne(std::nullopt));
    document.setThreadingMode(ThreadingMode::ConcurrentDom);
    MutateAtFrameStart renderer(document, *rect);
    renderer.setRetainedSpansEnabled(retained);
    renderer.draw(document);

    EXPECT_EQ(renderer.frames, 1);
    EXPECT_FALSE(renderer.heldAccess);
    EXPECT_THAT(rect->getAttribute("fill"), testing::Optional(RcString("blue")));
    editor::tests::CompareBitmapToBitmap(
        renderer.takeSnapshot(), reference.takeSnapshot(),
        std::string("draw_replayed_without_access_") + (retained ? "retained" : "plain"),
        editor::tests::PixelmatchIdentityParams());
  }
}

/// Read access that cannot be upgraded aborts the draw with a message that names the cause.
TEST(RendererDrawAccessDeathTest, ReadAccessNextToAnotherReaderAborts) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  SVGDocument document = instantiateSubtree(kRedRect);
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  EXPECT_DEATH(
      {
        std::latch otherReads(1);
        std::latch drawn(1);
        std::thread other([&] {
          const DocumentReadAccess access = document.readAccess();
          otherReads.count_down();
          drawn.wait();
        });
        otherReads.wait();
        const DocumentReadAccess access = document.readAccess();
        Renderer renderer;
        renderer.draw(document);
        drawn.count_down();
        other.join();
      },
      "Cannot implicitly upgrade document read access");
}

/// Two threads draw one document while a third changes its fill. The changes start once both have
/// drawn a frame, and both go on drawing during the changes. Every frame shows the document before
/// or after a change, and a later draw shows the last change.
TEST(RendererDrawAccessConcurrentTest, SeveralThreadsDrawAndChangeOneDocument) {
  constexpr int kChanges = 20;
  // The document lock is not fair, so the drawing threads must not wait for the changes forever.
  constexpr int kMaxFrames = 200;
  const RendererBitmap red = Reference(kRedRect);
  const RendererBitmap blue = Reference(kBlueRect);

  SVGDocument document = instantiateSubtree(kRedRect);
  std::optional<SVGElement> rect = document.querySelector("rect");
  ASSERT_THAT(rect, testing::Ne(std::nullopt));
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  std::latch bothDrewAFrame(2);
  std::atomic<bool> changesDone = false;
  std::vector<RendererBitmap> frames[2];
  const auto drawFrames = [&](std::vector<RendererBitmap>& out) {
    Renderer renderer;
    renderer.draw(document);
    out.push_back(renderer.takeSnapshot());
    bothDrewAFrame.count_down();
    for (int i = 0; i < kMaxFrames && !changesDone.load(std::memory_order_acquire); ++i) {
      renderer.draw(document);
      out.push_back(renderer.takeSnapshot());
    }
  };
  std::thread first(drawFrames, std::ref(frames[0]));
  std::thread second(drawFrames, std::ref(frames[1]));
  std::thread writer([&] {
    bothDrewAFrame.wait();
    for (int i = 0; i < kChanges; ++i) {
      rect->setAttribute("fill", i % 2 == 0 ? "red" : "blue");
    }
    changesDone.store(true, std::memory_order_release);
  });
  first.join();
  second.join();
  writer.join();

  for (const std::vector<RendererBitmap>& threadFrames : frames) {
    for (const RendererBitmap& frame : threadFrames) {
      ASSERT_FALSE(frame.pixels.empty());
      const bool isBlue = frame.pixels[2] > frame.pixels[0];
      editor::tests::CompareBitmapToBitmap(frame, isBlue ? blue : red, "frame_during_changes",
                                           editor::tests::PixelmatchIdentityParams());
    }
  }

  Renderer renderer;
  renderer.draw(document);
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), blue, "frame_after_changes",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererDrawAccessConcurrentTest, AtlasRenderInOppositeOrdersDoesNotDeadlock) {
  auto makeDoc = [](std::string_view fragment) {
    SVGDocument document = instantiateSubtree(fragment, {}, Vector2i(16, 16));
    document.setThreadingMode(ThreadingMode::ConcurrentDom);
    return document;
  };

  struct SharedState {
    std::array<SVGDocument, 4> docs;
    SVGDocument* docLow = nullptr;
    SVGDocument* docMid1 = nullptr;
    SVGDocument* docMid2 = nullptr;
    SVGDocument* docHigh = nullptr;
    std::array<AtlasDocumentPlacement, 3> order1{};
    std::array<AtlasDocumentPlacement, 3> order2{};
    std::promise<RendererBitmap> p1;
    std::promise<RendererBitmap> p2;
    std::latch started{2};
  };

  auto state = std::make_shared<SharedState>();
  state->docs = {makeDoc(R"(<rect width="16" height="16" fill="red"/>)"),
                 makeDoc(R"(<rect width="16" height="16" fill="blue"/>)"),
                 makeDoc(R"(<rect width="16" height="16" fill="green"/>)"),
                 makeDoc(R"(<rect width="16" height="16" fill="yellow"/>)")};
  std::array<SVGDocument*, 4> sortedDocs = {&state->docs[0], &state->docs[1], &state->docs[2],
                                            &state->docs[3]};
  std::sort(sortedDocs.begin(), sortedDocs.end(),
            [](const SVGDocument* lhs, const SVGDocument* rhs) {
              return std::less<const DocumentState*>{}(lhs->handle().get(), rhs->handle().get());
            });
  state->docLow = sortedDocs[0];
  state->docMid1 = sortedDocs[1];
  state->docMid2 = sortedDocs[2];
  state->docHigh = sortedDocs[3];

  state->order1 = {{{state->docLow, Vector2i(0, 0)},
                    {state->docMid1, Vector2i(16, 0)},
                    {state->docHigh, Vector2i(32, 0)}}};
  state->order2 = {{{state->docHigh, Vector2i(0, 0)},
                    {state->docMid2, Vector2i(16, 0)},
                    {state->docLow, Vector2i(32, 0)}}};

  Renderer refRenderer1;
  const RendererBitmap expected1 =
      RenderDocumentsToAtlasBitmap(refRenderer1, state->order1, Vector2i(48, 16));
  Renderer refRenderer2;
  const RendererBitmap expected2 =
      RenderDocumentsToAtlasBitmap(refRenderer2, state->order2, Vector2i(48, 16));

  const std::uint64_t lowBefore = state->docLow->handle()->accessDiagnostics().writeLocksAcquired;

  std::future<RendererBitmap> f1 = state->p1.get_future();
  std::future<RendererBitmap> f2 = state->p2.get_future();
  std::thread t1;
  std::thread t2;

  {
    const DocumentReadAccess holdMid1 = state->docMid1->readAccess();
    const DocumentReadAccess holdMid2 = state->docMid2->readAccess();

    t1 = std::thread([state] {
      Renderer renderer;
      state->started.count_down();
      state->p1.set_value(RenderDocumentsToAtlasBitmap(renderer, state->order1, Vector2i(48, 16)));
    });
    t2 = std::thread([state] {
      Renderer renderer;
      state->started.count_down();
      state->p2.set_value(RenderDocumentsToAtlasBitmap(renderer, state->order2, Vector2i(48, 16)));
    });
    state->started.wait();

    // Wait for a thread to lock docLow and block on a reader guard before releasing.
    bool lowLocked = false;
    const auto waitDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < waitDeadline) {
      lowLocked = state->docLow->handle()->accessDiagnostics().writeLocksAcquired > lowBefore;
      if (lowLocked) {
        break;
      }
      std::this_thread::yield();
    }
    EXPECT_TRUE(lowLocked) << "thread 1 did not acquire docLow before releasing reader guards";
  }

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  const bool done1 = f1.wait_until(deadline) == std::future_status::ready;
  const bool done2 = f2.wait_until(deadline) == std::future_status::ready;
  EXPECT_TRUE(done1) << "atlas thread 1 deadlocked";
  EXPECT_TRUE(done2) << "atlas thread 2 deadlocked";
  if (!done1 || !done2) {
    // Shared state is owned by shared_ptr, so detaching on a deadlock regression cannot UAF.
    if (done1) {
      t1.join();
    } else {
      t1.detach();
    }
    if (done2) {
      t2.join();
    } else {
      t2.detach();
    }
    return;
  }

  t1.join();
  t2.join();
  editor::tests::CompareBitmapToBitmap(f1.get(), expected1, "atlas_order1",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(f2.get(), expected2, "atlas_order2",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererDrawAccessConcurrentTest, AtlasRenderDuplicateAndOppositeOrderSequentialForTsan) {
  auto makeDoc = [](std::string_view fragment) {
    SVGDocument document = instantiateSubtree(fragment, {}, Vector2i(16, 16));
    document.setThreadingMode(ThreadingMode::ConcurrentDom);
    return document;
  };
  SVGDocument docA = makeDoc(R"(<rect width="16" height="16" fill="red"/>)");
  SVGDocument docB = makeDoc(R"(<rect width="16" height="16" fill="blue"/>)");
  SVGDocument docACopy = docA;

  const AtlasDocumentPlacement orderAB[] = {{&docA, Vector2i(0, 0)}, {&docB, Vector2i(16, 0)}};
  const AtlasDocumentPlacement orderBA[] = {{&docB, Vector2i(0, 0)}, {&docA, Vector2i(16, 0)}};
  const AtlasDocumentPlacement orderAA[] = {{&docA, Vector2i(0, 0)}, {&docA, Vector2i(16, 0)}};
  const AtlasDocumentPlacement orderAliased[] = {{&docA, Vector2i(0, 0)},
                                                 {&docACopy, Vector2i(16, 0)}};

  Renderer r1;
  std::thread t1(
      [&] { EXPECT_FALSE(RenderDocumentsToAtlasBitmap(r1, orderAB, Vector2i(32, 16)).empty()); });
  t1.join();

  Renderer r2;
  std::thread t2(
      [&] { EXPECT_FALSE(RenderDocumentsToAtlasBitmap(r2, orderBA, Vector2i(32, 16)).empty()); });
  t2.join();

  Renderer r3;
  EXPECT_FALSE(RenderDocumentsToAtlasBitmap(r3, orderAA, Vector2i(32, 16)).empty());

  const std::uint64_t locksBefore = docA.handle()->accessDiagnostics().writeLocksAcquired;
  Renderer r4;
  EXPECT_FALSE(RenderDocumentsToAtlasBitmap(r4, orderAliased, Vector2i(32, 16)).empty());
  EXPECT_EQ(docA.handle()->accessDiagnostics().writeLocksAcquired - locksBefore, 1u);
}

namespace {

constexpr std::string_view kTinyPngBase64 =
    "iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAYAAABytg0kAAAAEUlEQVR42mP4z8DwH4QZYAwAR8oH+"
    "Rq28akAAAAASUVORK5CYII=";

std::vector<uint8_t> LoadAhemBytes() {
  std::ifstream file(
      Runfiles::instance().Rlocation("third_party/web-platform-tests/fonts/Ahem.ttf"),
      std::ios::binary);
  EXPECT_TRUE(file.good());
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

std::vector<uint8_t> LoadTinyPngBytes() {
  auto decoded = DecodeBase64Data(kTinyPngBase64);
  EXPECT_THAT(decoded, NoParseError());
  return decoded.hasResult() ? std::move(decoded.result()) : std::vector<uint8_t>{};
}

void TrustStylesheetFontSources(SVGDocument& document) {
  document.registry().view<components::StylesheetComponent>().each([](auto& sheet) {
    sheet.stylesheet.editFontFaces([](css::FontFace& face) {
      for (css::FontFaceSource& source : face.sources) {
        source.trusted = true;
      }
    });
  });
}

class MapResourceLoader : public ResourceLoaderInterface {
public:
  MapResourceLoader(std::vector<std::pair<std::string, std::vector<uint8_t>>> files,
                    std::function<void(std::string_view)> onFetch)
      : files_(std::move(files)), onFetch_(std::move(onFetch)) {}

  std::variant<std::vector<uint8_t>, ResourceLoaderError> fetchExternalResource(
      std::string_view url) override {
    onFetch_(url);
    for (const auto& [name, bytes] : files_) {
      if (name == url) {
        return bytes;
      }
    }
    return ResourceLoaderError::NotFound;
  }

private:
  std::vector<std::pair<std::string, std::vector<uint8_t>>> files_;
  std::function<void(std::string_view)> onFetch_;
};

SVGDocument ParseWithExternalResources(std::string_view source,
                                       std::unique_ptr<ResourceLoaderInterface> loader,
                                       ThreadingMode mode) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  SVGDocument::Settings settings;
  settings.resourceLoader = std::move(loader);
  auto parsed = parser::SVGParser::ParseSVG(source, warnings, parser::SVGParser::Options(),
                                            std::move(settings));
  EXPECT_THAT(parsed, NoParseError());
  SVGDocument doc = std::move(parsed.result());
  TrustStylesheetFontSources(doc);
  doc.setThreadingMode(mode);
  return doc;
}

}  // namespace

TEST(RendererDrawAccessConcurrentTest, DrawPathsLoadExternalFontAndImageOutsideWriteAccess) {
  constexpr std::string_view kSource = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="80" height="40">
      <style>@font-face { font-family: ExternalAhem; src: url(external.ttf); }</style>
      <image x="0" y="0" width="20" height="20" href="external.png"/>
      <text x="24" y="20" font-family="ExternalAhem" font-size="16">AA</text>
    </svg>
  )svg";

  const std::vector<uint8_t> ahem = LoadAhemBytes();
  const std::vector<uint8_t> png = LoadTinyPngBytes();
  const std::vector<std::pair<std::string, std::vector<uint8_t>>> files = {
      {"external.ttf", ahem},
      {"external.png", png},
  };

  SVGDocument reference = ParseWithExternalResources(
      kSource, std::make_unique<MapResourceLoader>(files, [](std::string_view) {}),
      ThreadingMode::SingleThreaded);
  Renderer refRenderer;
  refRenderer.draw(reference);
  const RendererBitmap expected = refRenderer.takeSnapshot();

  enum class DrawEntry {
    RendererDraw,
    DriverDraw,
    DriverDrawViewport,
  };
  for (const DrawEntry entry :
       {DrawEntry::RendererDraw, DrawEntry::DriverDraw, DrawEntry::DriverDrawViewport}) {
    SCOPED_TRACE(static_cast<int>(entry));
    std::atomic<bool> sawFont = false;
    std::atomic<bool> sawImage = false;
    std::atomic<bool> sawWriteAccess = false;
    SVGDocument document;
    auto loader = std::make_unique<MapResourceLoader>(files, [&](std::string_view url) {
      if (document.handle()->currentThreadHasWriteAccess()) {
        sawWriteAccess.store(true, std::memory_order_relaxed);
      }
      if (url == "external.ttf") {
        sawFont.store(true, std::memory_order_relaxed);
      } else if (url == "external.png") {
        sawImage.store(true, std::memory_order_relaxed);
      }
    });
    document = ParseWithExternalResources(kSource, std::move(loader), ThreadingMode::ConcurrentDom);

    RendererBitmap actual;
    if (entry == DrawEntry::RendererDraw) {
      Renderer renderer;
      renderer.draw(document);
      actual = renderer.takeSnapshot();
    } else if (entry == DrawEntry::DriverDraw) {
      RendererTinySkia backend;
      RendererDriver driver(backend);
      driver.draw(document);
      actual = backend.takeSnapshot();
    } else {
      RendererTinySkia backend;
      RendererDriver driver(backend);
      driver.draw(document, RenderViewport{.size = Vector2d(80, 40)}, Transform2d());
      actual = backend.takeSnapshot();
    }

    EXPECT_TRUE(sawFont.load(std::memory_order_relaxed))
        << "Expected external.ttf fetch outside document write access";
    EXPECT_TRUE(sawImage.load(std::memory_order_relaxed))
        << "Expected external.png fetch outside document write access";
    EXPECT_FALSE(sawWriteAccess.load(std::memory_order_relaxed))
        << "ResourceLoader must never run while document write access is held";
    EXPECT_FALSE(document.handle()->currentThreadHasAccess())
        << "draw() must release document access before returning";
    editor::tests::CompareBitmapToBitmap(actual, expected, "concurrent_external_resources",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererDrawAccessConcurrentTest, DrawLoadsImportedStylesheetAndItsFontOutsideWriteAccess) {
  constexpr std::string_view kSource = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="80" height="40">
      <style>@import url(imported.css);</style>
      <rect width="20" height="20"/>
      <text x="24" y="20" font-family="ImportedAhem" font-size="16">AA</text>
    </svg>
  )svg";
  const std::string css =
      "@font-face { font-family: ImportedAhem; src: url(imported.ttf); } "
      "rect { fill: rgb(0, 128, 0); }";
  const std::vector<uint8_t> cssBytes(css.begin(), css.end());
  const std::vector<std::pair<std::string, std::vector<uint8_t>>> files = {
      {"imported.css", cssBytes},
      {"imported.ttf", LoadAhemBytes()},
  };

  SVGDocument reference = ParseWithExternalResources(
      kSource, std::make_unique<MapResourceLoader>(files, [](std::string_view) {}),
      ThreadingMode::SingleThreaded);
  Renderer refRenderer;
  refRenderer.draw(reference);
  const RendererBitmap expected = refRenderer.takeSnapshot();

  std::atomic<bool> sawCss = false;
  std::atomic<bool> sawFont = false;
  std::atomic<bool> sawWriteAccess = false;
  SVGDocument document;
  auto loader = std::make_unique<MapResourceLoader>(files, [&](std::string_view url) {
    if (document.handle()->currentThreadHasWriteAccess()) {
      sawWriteAccess.store(true, std::memory_order_relaxed);
    }
    if (url == "imported.css") {
      sawCss.store(true, std::memory_order_relaxed);
    } else if (url == "imported.ttf") {
      sawFont.store(true, std::memory_order_relaxed);
    }
  });
  document = ParseWithExternalResources(kSource, std::move(loader), ThreadingMode::ConcurrentDom);

  Renderer renderer;
  renderer.draw(document);
  EXPECT_TRUE(sawCss.load(std::memory_order_relaxed))
      << "Expected imported.css fetch outside document write access";
  EXPECT_TRUE(sawFont.load(std::memory_order_relaxed))
      << "Expected imported.ttf fetch discovered after installing imported.css";
  EXPECT_FALSE(sawWriteAccess.load(std::memory_order_relaxed))
      << "ResourceLoader must never run while document write access is held";
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), expected,
                                       "concurrent_external_css_import",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(RendererDrawAccessConcurrentTest, DrawInterruptiblyCancelsDuringBatchPrefetch) {
  constexpr std::string_view kSource = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="40" height="20">
      <image x="0" y="0" width="20" height="20" href="first.png"/>
      <image x="20" y="0" width="20" height="20" href="second.png"/>
    </svg>
  )svg";
  const std::vector<uint8_t> png = LoadTinyPngBytes();
  const std::vector<std::pair<std::string, std::vector<uint8_t>>> files = {
      {"first.png", png},
      {"second.png", png},
  };

  std::atomic<bool> cancelled = false;
  std::atomic<int> fetchCount = 0;
  std::atomic<bool> sawWriteAccess = false;
  SVGDocument document;
  auto loader = std::make_unique<MapResourceLoader>(files, [&](std::string_view /*url*/) {
    if (document.handle()->currentThreadHasWriteAccess()) {
      sawWriteAccess.store(true, std::memory_order_relaxed);
    }
    fetchCount.fetch_add(1, std::memory_order_relaxed);
    cancelled.store(true, std::memory_order_relaxed);
  });
  document = ParseWithExternalResources(kSource, std::move(loader), ThreadingMode::ConcurrentDom);

  RendererTinySkia backend;
  RendererDriver driver(backend);
  const bool completed =
      driver.drawInterruptibly(document, RenderViewport{.size = Vector2d(40, 20)}, Transform2d(),
                               [&] { return cancelled.load(std::memory_order_relaxed); });
  EXPECT_FALSE(completed);
  EXPECT_EQ(fetchCount.load(std::memory_order_relaxed), 1)
      << "Batch prefetch must stop promptly when shouldCancel triggers between URLs";
  EXPECT_FALSE(sawWriteAccess.load(std::memory_order_relaxed));
  EXPECT_FALSE(document.handle()->currentThreadHasAccess());
}

TEST(RendererDrawAccessConcurrentTest, RepeatedCancelledDrawsExhaustAttemptLimit) {
  constexpr std::string_view kSource = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="40" height="20">
      <image x="0" y="0" width="20" height="20" href="first.png"/>
      <image x="20" y="0" width="20" height="20" href="second.png"/>
    </svg>
  )svg";
  const std::vector<uint8_t> png = LoadTinyPngBytes();
  const std::vector<std::pair<std::string, std::vector<uint8_t>>> files = {
      {"first.png", png},
      {"second.png", png},
  };

  std::atomic<bool> cancelled = false;
  std::atomic<size_t> fetchCount = 0;
  SVGDocument document = ParseWithExternalResources(
      kSource,
      std::make_unique<MapResourceLoader>(files,
                                          [&](std::string_view /*url*/) {
                                            fetchCount.fetch_add(1, std::memory_order_relaxed);
                                            cancelled.store(true, std::memory_order_relaxed);
                                          }),
      ThreadingMode::ConcurrentDom);

  RendererTinySkia backend;
  RendererDriver driver(backend);
  constexpr size_t kLimit = components::ResourceManagerContext::kMaximumResourceFetchAttempts;
  for (size_t i = 0; i < kLimit + 5; ++i) {
    cancelled.store(false, std::memory_order_relaxed);
    const bool completed =
        driver.drawInterruptibly(document, RenderViewport{.size = Vector2d(40, 20)}, Transform2d(),
                                 [&] { return cancelled.load(std::memory_order_relaxed); });
    EXPECT_EQ(completed, i >= kLimit);
  }
  EXPECT_EQ(fetchCount.load(std::memory_order_relaxed), kLimit)
      << "Repeated cancelled draws must not refund executed attempts";
}

TEST(RendererDrawAccessConcurrentTest,
     AtlasAndRenderElementLoadExternalResourcesOutsideWriteAccess) {
  constexpr std::string_view kSourceA = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="40" height="20">
      <style>@font-face { font-family: ExternalAhem; src: url(a.ttf); }</style>
      <image x="0" y="0" width="16" height="16" href="a.png"/>
      <text x="18" y="16" font-family="ExternalAhem" font-size="14">A</text>
    </svg>
  )svg";
  constexpr std::string_view kSourceB = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="40" height="20">
      <image x="0" y="0" width="16" height="16" href="b.png"/>
    </svg>
  )svg";
  const std::vector<uint8_t> ahem = LoadAhemBytes();
  const std::vector<uint8_t> png = LoadTinyPngBytes();
  const std::vector<std::pair<std::string, std::vector<uint8_t>>> files = {
      {"a.ttf", ahem},
      {"a.png", png},
      {"b.png", png},
  };

  SVGDocument refA = ParseWithExternalResources(
      kSourceA, std::make_unique<MapResourceLoader>(files, [](std::string_view) {}),
      ThreadingMode::SingleThreaded);
  SVGDocument refB = ParseWithExternalResources(
      kSourceB, std::make_unique<MapResourceLoader>(files, [](std::string_view) {}),
      ThreadingMode::SingleThreaded);
  Renderer refRenderer;
  const AtlasDocumentPlacement refPlacements[] = {{&refA, Vector2i(0, 0)},
                                                  {&refB, Vector2i(40, 0)}};
  const RendererBitmap expectedAtlas =
      RenderDocumentsToAtlasBitmap(refRenderer, refPlacements, Vector2i(80, 20));

  std::atomic<bool> sawAFont = false;
  std::atomic<bool> sawAImage = false;
  std::atomic<bool> sawBImage = false;
  std::atomic<bool> sawWriteAccess = false;
  SVGDocument docA;
  SVGDocument docB;
  docA = ParseWithExternalResources(
      kSourceA,
      std::make_unique<MapResourceLoader>(files,
                                          [&](std::string_view url) {
                                            if (docA.handle()->currentThreadHasWriteAccess() ||
                                                docB.handle()->currentThreadHasWriteAccess()) {
                                              sawWriteAccess.store(true, std::memory_order_relaxed);
                                            }
                                            if (url == "a.ttf") {
                                              sawAFont.store(true, std::memory_order_relaxed);
                                            } else if (url == "a.png") {
                                              sawAImage.store(true, std::memory_order_relaxed);
                                            }
                                          }),
      ThreadingMode::ConcurrentDom);
  docB = ParseWithExternalResources(
      kSourceB,
      std::make_unique<MapResourceLoader>(files,
                                          [&](std::string_view url) {
                                            if (docA.handle()->currentThreadHasWriteAccess() ||
                                                docB.handle()->currentThreadHasWriteAccess()) {
                                              sawWriteAccess.store(true, std::memory_order_relaxed);
                                            }
                                            if (url == "b.png") {
                                              sawBImage.store(true, std::memory_order_relaxed);
                                            }
                                          }),
      ThreadingMode::ConcurrentDom);

  Renderer atlasRenderer;
  const AtlasDocumentPlacement placements[] = {{&docA, Vector2i(0, 0)}, {&docB, Vector2i(40, 0)}};
  const RendererBitmap actualAtlas =
      RenderDocumentsToAtlasBitmap(atlasRenderer, placements, Vector2i(80, 20));
  EXPECT_TRUE(sawAFont.load(std::memory_order_relaxed));
  EXPECT_TRUE(sawAImage.load(std::memory_order_relaxed));
  EXPECT_TRUE(sawBImage.load(std::memory_order_relaxed));
  EXPECT_FALSE(sawWriteAccess.load(std::memory_order_relaxed));
  editor::tests::CompareBitmapToBitmap(actualAtlas, expectedAtlas, "concurrent_atlas_external",
                                       editor::tests::PixelmatchIdentityParams());

  std::atomic<bool> sawElemFont = false;
  std::atomic<bool> sawElemWriteAccess = false;
  SVGDocument elemDoc;
  elemDoc = ParseWithExternalResources(
      kSourceA,
      std::make_unique<MapResourceLoader>(files,
                                          [&](std::string_view url) {
                                            if (elemDoc.handle()->currentThreadHasWriteAccess()) {
                                              sawElemWriteAccess.store(true,
                                                                       std::memory_order_relaxed);
                                            }
                                            if (url == "a.ttf") {
                                              sawElemFont.store(true, std::memory_order_relaxed);
                                            }
                                          }),
      ThreadingMode::ConcurrentDom);
  Renderer elemRenderer;
  const RendererImage image =
      elemRenderer.renderElement(elemDoc.querySelector("text").value(), Vector2i(40, 20));
  EXPECT_FALSE(image.empty());
  EXPECT_TRUE(sawElemFont.load(std::memory_order_relaxed));
  EXPECT_FALSE(sawElemWriteAccess.load(std::memory_order_relaxed));
}

TEST(RendererDrawAccessConcurrentTest, DrawLoadsFallbackExternalFontSourcesOutsideWriteAccess) {
  const std::vector<uint8_t> ahem = LoadAhemBytes();
  const std::vector<std::pair<std::string, std::vector<uint8_t>>> files = {
      {"working.ttf", ahem},
  };
  const std::string sources[] = {
      "url(broken.ttf), url(working.ttf)",
      R"(url("data:font/ttf;base64,dGVzdA=="), url(working.ttf))",
  };
  for (const std::string& srcList : sources) {
    SCOPED_TRACE(srcList);
    const std::string svg =
        R"(<svg xmlns="http://www.w3.org/2000/svg" width="80" height="40"><style>@font-face { font-family: Fallback; src: )" +
        srcList +
        R"(; }</style><text x="10" y="24" font-family="Fallback" font-size="16">AA</text></svg>)";
    SVGDocument reference = ParseWithExternalResources(
        svg, std::make_unique<MapResourceLoader>(files, [](std::string_view) {}),
        ThreadingMode::SingleThreaded);
    Renderer refRenderer;
    refRenderer.draw(reference);
    const RendererBitmap expected = refRenderer.takeSnapshot();

    std::atomic<bool> sawWorking = false;
    std::atomic<bool> sawWriteAccess = false;
    SVGDocument document;
    document =
        ParseWithExternalResources(svg,
                                   std::make_unique<MapResourceLoader>(
                                       files,
                                       [&](std::string_view url) {
                                         if (document.handle()->currentThreadHasWriteAccess()) {
                                           sawWriteAccess.store(true, std::memory_order_relaxed);
                                         }
                                         if (url == "working.ttf") {
                                           sawWorking.store(true, std::memory_order_relaxed);
                                         }
                                       }),
                                   ThreadingMode::ConcurrentDom);

    Renderer renderer;
    renderer.draw(document);
    EXPECT_TRUE(sawWorking.load(std::memory_order_relaxed))
        << "Expected fallback external font source working.ttf to load";
    EXPECT_FALSE(sawWriteAccess.load(std::memory_order_relaxed));
    editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), expected,
                                         "concurrent_fallback_font_source",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(RendererDrawAccessConcurrentTest, AtlasRenderReleasesMultipleDocumentWriteLocks) {
  auto makeDoc = [](std::string_view fragment) {
    SVGDocument document = instantiateSubtree(fragment, {}, Vector2i(16, 16));
    document.setThreadingMode(ThreadingMode::ConcurrentDom);
    return document;
  };
  std::array<SVGDocument, 3> docs = {
      makeDoc(R"(<rect width="16" height="16" fill="red"/>)"),
      makeDoc(R"(<rect width="16" height="16" fill="green"/>)"),
      makeDoc(R"(<rect width="16" height="16" fill="blue"/>)"),
  };
  const AtlasDocumentPlacement placements[] = {
      {&docs[0], Vector2i(0, 0)},
      {&docs[1], Vector2i(16, 0)},
      {&docs[2], Vector2i(32, 0)},
  };

  Renderer renderer;
  const RendererBitmap bitmap =
      RenderDocumentsToAtlasBitmap(renderer, placements, Vector2i(48, 16));
  EXPECT_FALSE(bitmap.empty());
  EXPECT_EQ(bitmap.dimensions, Vector2i(48, 16));
  for (std::size_t i = 0; i < docs.size(); ++i) {
    SCOPED_TRACE(i);
    EXPECT_FALSE(docs[i].handle()->currentThreadHasWriteAccess());
    EXPECT_FALSE(docs[i].handle()->accessDiagnostics().writeLockHeld);
  }
}

}  // namespace
}  // namespace donner::svg
