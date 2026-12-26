/// @file
/// One document drawn by renderers on two devices. Each device keeps its own GPU residence for the
/// document, so drawing on one device neither releases nor rebuilds the other's, nothing one device
/// owns is released on another device's thread, a document may outlive a device that drew it, and
/// a device that goes stops counting against the document's geometry budget. A renderer also lets
/// go of everything it borrowed from a document when the frame that drew it ends, while the
/// document is still held, so nothing it does afterwards touches a document another thread may be
/// changing or destroying.

#include <gmock/gmock.h>
#include <gtest/gtest-spi.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cinttypes>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/RcString.h"
#include "donner/base/Transform.h"
#include "donner/base/Vector2.h"
#include "donner/base/tests/Runfiles.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/gpu/Device.h"
#include "donner/gpu/tests/GpuTestUtils.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGImageElement.h"
#include "donner/svg/SVGPathElement.h"
#include "donner/svg/SVGPatternElement.h"
#include "donner/svg/SVGTextContentElement.h"
#include "donner/svg/components/resources/ImageComponent.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/RendererDriver.h"
#include "donner/svg/renderer/RendererGeode.h"
#include "donner/svg/renderer/RendererInterface.h"
#include "donner/svg/renderer/geode/GeodeCounters.h"
#include "donner/svg/renderer/geode/GeodeDevice.h"
#include "donner/svg/renderer/geode/GeodeHandleRetirement.h"
#include "donner/svg/renderer/geode/GeodeResidentPathComponent.h"
#include "donner/svg/renderer/geode/GeodeResourceBudget.h"
#include "donner/svg/renderer/tests/ImageComparisonTestFixture.h"

namespace donner::svg {
namespace {

using testing::ElementsAre;
using testing::Eq;
using testing::Ge;
using testing::Gt;
using testing::IsFalse;
using testing::IsTrue;
using testing::NotNull;

constexpr std::string_view kShapesSvg = R"(
  <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" width="200" height="200">
    <rect id="box" x="10" y="10" width="80" height="60" fill="#c33"/>
    <circle cx="140" cy="60" r="40" fill="#3a6" stroke="#036" stroke-width="6"/>
    <path id="curve" d="M20 180 C60 110 120 210 180 130" fill="none" stroke="#639"
          stroke-width="8"/>
    <ellipse cx="100" cy="150" rx="50" ry="20" fill="#fc3" opacity="0.8"/>
  </svg>)";

/// Two text runs, so a device's glyph cache and every text element's occurrence records hold
/// residence of their own.
constexpr std::string_view kTextSvg = R"(
  <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" width="200" height="200"
       font-family="Noto Sans" font-size="32">
    <text x="10" y="60" fill="black">eeee</text>
    <text x="10" y="140" fill="#36c">donner</text>
  </svg>)";

/// One rectangle and nothing else. With no other draw to batch with, its draw is still pending when
/// anything later in the frame runs, and it is given residence only when the frame flushes it at
/// its end.
constexpr std::string_view kLoneRectSvg = R"(
  <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" width="200" height="200">
    <rect x="10" y="10" width="80" height="60" fill="#c33"/>
  </svg>)";

/// One text element drawn three times, itself and twice through `<use>`. A repeat may not rewrite
/// the records that an earlier drawing's batch in the same frame reads, so each repeat borrows
/// records for the frame.
constexpr std::string_view kRepeatedTextSvg = R"(
  <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" width="200" height="200"
       font-family="Noto Sans" font-size="24">
    <text id="words" x="10" y="40" fill="black">repeated words</text>
    <use href="#words" y="50"/>
    <use href="#words" y="100"/>
  </svg>)";

/// One marker placed at seven vertices. Its content draws once for the first placement, through its
/// resident slot's own uniform, and six more times from records the slot keeps for its repeats.
constexpr std::string_view kMarkerSvg = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" width="200" height="200">
    <marker id="m" markerWidth="10" markerHeight="10" refX="5" refY="5">
      <path id="content" d="M0 0 L10 5 L0 10 Z" fill="#c33"/>
    </marker>
    <polyline points="10,180 40,20 70,160 100,40 130,150 160,30 190,170" fill="none"
              stroke="#036" stroke-width="2" marker-start="url(#m)" marker-mid="url(#m)"
              marker-end="url(#m)"/>
  </svg>)svg";

/// Placements of `kMarkerSvg`'s marker after the first.
constexpr size_t kMarkerRepeats = 6;

/// `kMarkerSvg` with the marker turned to each segment, its content spilling past the marker
/// viewport. Every placement's viewport clip turns with it and becomes a clip polygon, so each of
/// the `kMarkerRepeats` repeats keeps a clip uniform as well as a record.
constexpr std::string_view kTurnedMarkerSvg = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" width="200" height="200">
    <marker id="m" markerWidth="10" markerHeight="10" refX="5" refY="5" orient="auto">
      <path id="content" d="M-2 -2 L12 5 L-2 12 Z" fill="#c33"/>
    </marker>
    <polyline points="10,180 40,20 70,160 100,40 130,150 160,30 190,170" fill="none"
              stroke="#036" stroke-width="2" marker-start="url(#m)" marker-mid="url(#m)"
              marker-end="url(#m)"/>
  </svg>)svg";

/// `kTurnedMarkerSvg` without `orient`: the same placements, axis-aligned, so no clip polygon.
constexpr std::string_view kAxisAlignedSpillingMarkerSvg = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" width="200" height="200">
    <marker id="m" markerWidth="10" markerHeight="10" refX="5" refY="5">
      <path id="content" d="M-2 -2 L12 5 L-2 12 Z" fill="#c33"/>
    </marker>
    <polyline points="10,180 40,20 70,160 100,40 130,150 160,30 190,170" fill="none"
              stroke="#036" stroke-width="2" marker-start="url(#m)" marker-mid="url(#m)"
              marker-end="url(#m)"/>
  </svg>)svg";

/// One path stroked through `<use>` with four stroke styles, so the path keeps four stroke
/// outlines, each with residence of its own.
constexpr std::string_view kStrokeStylesSvg = R"(
  <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" width="200" height="200">
    <defs><path id="p" d="M20 40 C60 0 120 80 180 30" fill="none"/></defs>
    <use href="#p" stroke="#000" stroke-width="2"/>
    <use href="#p" y="40" stroke="#c00" stroke-width="6"/>
    <use href="#p" y="80" stroke="#0a0" stroke-width="4" stroke-dasharray="8,4"/>
    <use href="#p" y="120" stroke="#00c" stroke-width="4" stroke-linecap="round"/>
  </svg>)";

/// Hermetic test fonts, relative to the runfiles root, so glyph identity does not depend on the
/// host's installed fonts.
constexpr std::string_view kFontsRunfilesPath = "third_party/resvg-test-suite/fonts";

/// Parses \p svg, a document without text. @param svg Document source.
SVGDocument ParseShapes(std::string_view svg = kShapesSvg) {
  ParseWarningSink sink = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(svg, sink);
  EXPECT_FALSE(parsed.hasError()) << parsed.error().reason;
  return std::move(parsed.result());
}

/// Parses \p svg with the hermetic test fonts registered. @param svg Document source.
SVGDocument ParseText(std::string_view svg = kTextSvg) {
  ParseWarningSink sink = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(svg, sink);
  EXPECT_FALSE(parsed.hasError()) << parsed.error().reason;
  SVGDocument document = std::move(parsed.result());
  TrustDocumentFontFacesForTesting(document);
  RegisterFontsFromDirectoryForTesting(
      document, Runfiles::instance().Rlocation(std::string(kFontsRunfilesPath)));
  return document;
}

/// The GPU work a frame spends establishing residence: what a frame that finds its geometry,
/// records and bind groups already resident does not repeat.
struct ResidencyWork {
  uint64_t bufferCreates = 0;     //!< Buffers created, slab chunks among them.
  uint64_t bindgroupCreates = 0;  //!< Bind groups created.
  uint64_t bufferWrites = 0;      //!< Buffer uploads.
  uint64_t bufferWriteBytes = 0;  //!< Bytes those uploads carried.

  /// Equality operator. @param other Work to compare against.
  bool operator==(const ResidencyWork& other) const = default;
};

/// Prints \ref ResidencyWork field by field. @param value Work. @param os Output stream.
void PrintTo(const ResidencyWork& value, std::ostream* os) {
  *os << "{bufferCreates=" << value.bufferCreates << " bindgroupCreates=" << value.bindgroupCreates
      << " bufferWrites=" << value.bufferWrites << " bufferWriteBytes=" << value.bufferWriteBytes
      << "}";
}

/// Draws \p document once on \p renderer and returns the residence work that frame did.
ResidencyWork DrawAndMeasure(RendererGeode& renderer, SVGDocument& document) {
  renderer.draw(document);
  const geode::GeodeCounters counters = renderer.lastFrameTimings().counters;
  return ResidencyWork{counters.bufferCreates, counters.bindgroupCreates, counters.bufferWrites,
                       counters.bufferWriteBytes};
}

/// The viewport every document here is drawn at: the documents' own 200 by 200 pixels.
RenderViewport DocumentViewport() {
  RenderViewport viewport;
  viewport.size = Vector2d(200, 200);
  return viewport;
}

/// Draws \p document through the driver's interruptible entry point, as an editor's render worker
/// does, rather than through `RendererGeode::draw`.
///
/// @param driver Driver over the renderer to draw with.
/// @param document Document to draw, whole.
/// @return Whether the frame completed.
bool DrawLikeARenderWorker(RendererDriver& driver, SVGDocument& document) {
  return driver.drawInterruptibly(document, DocumentViewport(), Transform2d(),
                                  [] { return false; });
}

/// Admit one glyph outline to \p renderer's glyph cache, so each frame makes every other glyph
/// resident for that frame only. @param renderer Renderer to limit.
void AdmitOneCachedGlyph(RendererGeode& renderer) {
  renderer.setGlyphResidencyBudgetForTesting(1u, std::numeric_limits<uint64_t>::max());
}

/// The geometry budget of \p document, which every device's residence for it is charged to, or
/// null before any renderer has drawn it.
std::shared_ptr<geode::GeodeDocumentGeometryBudget> DocumentBudgetOf(SVGDocument& document) {
  auto* budget =
      document.registry().ctx().find<std::shared_ptr<geode::GeodeDocumentGeometryBudget>>();
  return budget != nullptr ? *budget : nullptr;
}

/// Cache plus resident geometry bytes charged to \p document's budget, or 0 before any renderer has
/// drawn it. @param document Document to measure.
uint64_t RetainedBytesOf(SVGDocument& document) {
  const std::shared_ptr<geode::GeodeDocumentGeometryBudget> budget = DocumentBudgetOf(document);
  return budget ? budget->cacheBytes() + budget->residentBytes() : 0;
}

/// Persistent repeat records held by every resident slot, on every device, in \p document.
/// @param document Document to inspect.
size_t RepeatRecordsOf(SVGDocument& document) {
  size_t records = 0;
  const auto count = [&](const geode::GeodeResidentSlot& slot) {
    if (slot.repeatRecords) {
      records += slot.repeatRecords->occurrences.size();
    }
  };
  for (auto&& [entity, residence] :
       document.registry().view<geode::GeodeResidentPathComponent>().each()) {
    residence.devices.forEach([&](geode::GeodeResidentPathSlots& slots) {
      for (const geode::GeodeResidentSlot& slot : slots.fillSlots) {
        count(slot);
      }
      for (const std::unique_ptr<geode::GeodeResidentStrokeSlots>& stroke : slots.strokeSlots) {
        if (stroke) {
          count(stroke->solid);
        }
      }
    });
  }
  return records;
}

/// Calls \p visit with the repeat records of every resident slot that keeps any, on every device,
/// in \p document. @param document Document to inspect. @param visit Visitor.
void ForEachRepeatRecords(SVGDocument& document,
                          const std::function<void(const geode::GeodeOccurrenceRecords&)>& visit) {
  const auto visitSlot = [&](const geode::GeodeResidentSlot& slot) {
    if (slot.repeatRecords) {
      visit(*slot.repeatRecords);
    }
  };
  for (auto&& [entity, residence] :
       document.registry().view<geode::GeodeResidentPathComponent>().each()) {
    residence.devices.forEach([&](geode::GeodeResidentPathSlots& slots) {
      for (const geode::GeodeResidentSlot& slot : slots.fillSlots) {
        visitSlot(slot);
      }
      for (const std::unique_ptr<geode::GeodeResidentStrokeSlots>& stroke : slots.strokeSlots) {
        if (stroke) {
          visitSlot(stroke->solid);
        }
      }
    });
  }
}

/// Repeat occurrences in \p document that keep a clip uniform range.
/// @param document Document to inspect.
size_t ClipUniformsOf(SVGDocument& document) {
  size_t uniforms = 0;
  ForEachRepeatRecords(document, [&](const geode::GeodeOccurrenceRecords& records) {
    for (const auto& occurrence : records.occurrences) {
      if (occurrence && occurrence->clipUniform && occurrence->clipUniform->size != 0) {
        ++uniforms;
      }
    }
  });
  return uniforms;
}

/// CPU bytes the clip uniforms of \p document's repeat occurrences take: each one's record and the
/// capacity of its copy of the uniform. @param document Document to inspect.
uint64_t ClipUniformBytesOf(SVGDocument& document) {
  uint64_t bytes = 0;
  ForEachRepeatRecords(document, [&](const geode::GeodeOccurrenceRecords& records) {
    for (const auto& occurrence : records.occurrences) {
      if (occurrence && occurrence->clipUniform) {
        bytes += sizeof(geode::GeodeClipUniform) + occurrence->clipUniform->lastBytes.capacity();
      }
    }
  });
  return bytes;
}

/// CPU bytes every slot's repeat records charge to \p document's budget.
/// @param document Document to inspect.
uint64_t RepeatRecordChargeOf(SVGDocument& document) {
  uint64_t bytes = 0;
  ForEachRepeatRecords(document, [&](const geode::GeodeOccurrenceRecords& records) {
    bytes += records.cpuRetainedBytesForTesting();
  });
  return bytes;
}

/// Persistent repeat records held by each solid stroke slot that holds any, on every device, in
/// \p document, in ascending order. @param document Document to inspect.
std::vector<size_t> StrokeRepeatRecordsPerSlot(SVGDocument& document) {
  std::vector<size_t> counts;
  for (auto&& [entity, residence] :
       document.registry().view<geode::GeodeResidentPathComponent>().each()) {
    residence.devices.forEach([&](geode::GeodeResidentPathSlots& slots) {
      for (const std::unique_ptr<geode::GeodeResidentStrokeSlots>& stroke : slots.strokeSlots) {
        if (stroke && stroke->solid.repeatRecords &&
            !stroke->solid.repeatRecords->occurrences.empty()) {
          counts.push_back(stroke->solid.repeatRecords->occurrences.size());
        }
      }
    });
  }
  std::sort(counts.begin(), counts.end());
  return counts;
}

/// Counts the repeat records held by every resident-path component the registry destroys.
struct DestroyedRepeatRecords {
  size_t records = 0;  ///< Repeat records released with destroyed components so far.

  /// `on_destroy` listener for `GeodeResidentPathComponent`.
  void onDestroy(Registry& registry, Entity entity) {
    registry.get<geode::GeodeResidentPathComponent>(entity).devices.forEach(
        [&](geode::GeodeResidentPathSlots& slots) {
          const auto count = [&](const geode::GeodeResidentSlot& slot) {
            if (slot.repeatRecords) {
              records += slot.repeatRecords->occurrences.size();
            }
          };
          for (const geode::GeodeResidentSlot& slot : slots.fillSlots) {
            count(slot);
          }
          for (const std::unique_ptr<geode::GeodeResidentStrokeSlots>& stroke : slots.strokeSlots) {
            if (stroke) {
              count(stroke->solid);
            }
          }
        });
  }
};

/// A marker placed at every vertex of the path \p d, in one unclipped run.
std::string MarkerOnEveryVertexSvg(const std::string& d) {
  return R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" width="200"
      height="200"><marker id="m" markerWidth="4" markerHeight="4" refX="2" refY="2"
      overflow="visible"><rect width="4" height="4" fill="#c33"/></marker>
    <path d=")svg" +
         d + R"svg(" fill="none" marker-start="url(#m)" marker-mid="url(#m)"
      marker-end="url(#m)"/></svg>)svg";
}

/// A marker placed at \p placements vertices of one unclipped run.
/// @param placements Number of vertices, each carrying the marker.
std::string ManyPlacementMarkerSvg(int placements) {
  std::string d = "M0 100";
  for (int i = 1; i < placements; ++i) {
    d += i % 2 == 0 ? " H0" : " H200";
  }
  return MarkerOnEveryVertexSvg(d);
}

/// Draws \p document into one frame of \p renderer, holding the document for the whole frame as a
/// multi-document frame does, and returns what the frame reports.
///
/// @param renderer Renderer to draw with.
/// @param document Document to draw, whole.
/// @param offscreenPassAfter Whether an offscreen pass, such as a filter's, opens and ends inside
/// the
///   frame after the document is drawn.
/// @return The frame's resource stats, read after it ended.
RendererResourceStats DrawOneFrame(RendererGeode& renderer, SVGDocument& document,
                                   bool offscreenPassAfter) {
  const RenderViewport viewport = DocumentViewport();
  const DocumentWriteAccess access = document.writeAccess();
  renderer.beginFrame(viewport);
  RendererDriver driver(renderer);
  driver.drawDocumentIntoCurrentFrame(document, viewport, Transform2d());
  if (offscreenPassAfter) {
    const std::unique_ptr<RendererInterface> offscreen = renderer.createOffscreenInstance();
    EXPECT_THAT(offscreen, NotNull());
    if (offscreen) {
      offscreen->beginFrame(viewport);
      offscreen->endFrame();
    }
  }
  renderer.endFrame();
  return renderer.resourceStats();
}

/// A second logical context over the physical root \p root holds, the way an editor's UI context
/// shares the root its render worker draws through.
std::shared_ptr<geode::GeodeDevice> LogicalContextOver(const geode::GeodeDevice& root) {
  return geode::GeodeDevice::CreateOverPhysicalDeviceOwner(root.physicalDeviceOwner(),
                                                           root.textureFormat());
}

/**
 * Draws \p document on \p worker from a second thread and on \p ui from this one, taking turns so
 * every worker frame lands between two UI frames, as a render worker's frames land between a UI
 * thread's thumbnail refreshes. The UI thread does not wait for the worker's frame to start: it
 * keeps using its device meanwhile, uploading and dropping geometry of its own.
 *
 * @param worker Device the second thread draws on.
 * @param ui Device this thread draws on.
 * @param document Document both draw.
 */
void DrawOnTwoThreads(const std::shared_ptr<geode::GeodeDevice>& worker,
                      const std::shared_ptr<geode::GeodeDevice>& ui, SVGDocument& document) {
  // Shared between threads the way the editor shares its document: every draw below takes the
  // document's write access, so the two threads only ever touch the document one at a time.
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  constexpr int kFrames = 8;

  std::mutex turnMutex;
  std::condition_variable turnChanged;
  int workerFramesAllowed = 0;
  int workerFramesDone = 0;
  std::atomic<int> workerIncompleteFrames = 0;

  std::thread workerThread([&] {
    RendererGeode onWorker(worker);
    RendererDriver driver(onWorker);
    for (int frame = 0; frame < kFrames; ++frame) {
      {
        std::unique_lock<std::mutex> lock(turnMutex);
        turnChanged.wait(lock, [&] { return workerFramesAllowed > frame; });
      }
      if (!DrawLikeARenderWorker(driver, document)) {
        ++workerIncompleteFrames;
      }
      {
        std::lock_guard<std::mutex> lock(turnMutex);
        ++workerFramesDone;
      }
      turnChanged.notify_all();
    }
  });

  RendererGeode onUi(ui);
  RendererDriver uiDriver(onUi);
  gpu::Device& uiRuntime = ui->runtimeDevice();
  int uiIncompleteFrames = 0;
  for (int frame = 0; frame < kFrames; ++frame) {
    // A thumbnail: drawn, then read, so the frame's work has finished on the GPU.
    if (!DrawLikeARenderWorker(uiDriver, document)) {
      ++uiIncompleteFrames;
    }
    EXPECT_THAT(onUi.takeSnapshot().empty(), IsFalse());
    {
      std::lock_guard<std::mutex> lock(turnMutex);
      ++workerFramesAllowed;
    }
    turnChanged.notify_all();

    for (int upload = 0; upload < 8; ++upload) {
      gpu::Result<gpu::Buffer> buffer = uiRuntime.createBuffer(gpu::BufferDescriptor{
          "uiGeometry", 256, gpu::BufferUsage::Vertex | gpu::BufferUsage::CopyDst});
      EXPECT_THAT(buffer, gpu::HasResult());
    }

    std::unique_lock<std::mutex> lock(turnMutex);
    turnChanged.wait(lock, [&] { return workerFramesDone > frame; });
  }
  workerThread.join();

  EXPECT_THAT(uiIncompleteFrames, Eq(0));
  EXPECT_THAT(workerIncompleteFrames.load(), Eq(0));
  EXPECT_THAT(onUi.deviceLost(), IsFalse());
}

/// Two contexts over two separate roots.
class GeodeDocumentResidencyTest : public testing::Test {
protected:
  void SetUp() override {
    first_ = geode::GeodeDevice::CreateHeadless();
    second_ = geode::GeodeDevice::CreateHeadless();
    ASSERT_THAT(first_, NotNull());
    ASSERT_THAT(second_, NotNull());
  }

  std::shared_ptr<geode::GeodeDevice> first_;
  std::shared_ptr<geode::GeodeDevice> second_;
};

/// The editor's shape: the context created with a root, which renders through the root's own
/// device and retires into the root owner's retirement, and a logical context over the same root
/// with a runtime device and a retirement of its own.
class GeodeSharedRootResidencyTest : public testing::Test {
protected:
  void SetUp() override {
    root_ = geode::GeodeDevice::CreateHeadless();
    ASSERT_THAT(root_, NotNull());
    logical_ = LogicalContextOver(*root_);
    ASSERT_THAT(logical_, NotNull());
  }

  std::shared_ptr<geode::GeodeDevice> root_;
  std::shared_ptr<geode::GeodeDevice> logical_;
};

TEST_F(GeodeDocumentResidencyTest, ADeviceKeepsItsResidenceWhenAnotherDeviceDrawsTheDocument) {
  SVGDocument document = ParseShapes();
  const int64_t firstBaseline = first_->liveResidentBytesForTesting();
  RendererGeode onFirst(first_);
  onFirst.draw(document);
  const int64_t firstResident = first_->liveResidentBytesForTesting();
  ASSERT_THAT(firstResident, Gt(firstBaseline)) << "the document must establish residence";

  RendererGeode onSecond(second_);
  onSecond.draw(document);

  EXPECT_THAT(first_->liveResidentBytesForTesting(), Eq(firstResident))
      << "drawing the document on another device must not release this device's residence";
  EXPECT_THAT(second_->liveResidentBytesForTesting(), Gt(int64_t{0}));
}

TEST_F(GeodeDocumentResidencyTest, AnotherDeviceDrawingTheDocumentCostsThisDeviceNothing) {
  SVGDocument document = ParseShapes();
  RendererGeode onFirst(first_);
  (void)DrawAndMeasure(onFirst, document);
  (void)DrawAndMeasure(onFirst, document);
  const ResidencyWork steady = DrawAndMeasure(onFirst, document);

  // Another device draws the same document in between, as a thumbnail pass on a UI device does
  // between two frames of a render worker.
  RendererGeode onSecond(second_);
  onSecond.draw(document);

  EXPECT_THAT(DrawAndMeasure(onFirst, document), Eq(steady))
      << "the next frame on this device must find its residence where it left it, not rebuild it";
}

TEST_F(GeodeDocumentResidencyTest, TwoDevicesOnTwoThreadsShareOneDocument) {
  SVGDocument document = ParseShapes();
  DrawOnTwoThreads(/*worker=*/second_, /*ui=*/first_, document);
}

TEST_F(GeodeDocumentResidencyTest, ADocumentDestroyedOnAnotherThreadHandsEachDeviceItsHandles) {
  std::optional<SVGDocument> document = ParseShapes();
  RendererGeode onFirst(first_);
  onFirst.draw(*document);
  RendererGeode onSecond(second_);
  onSecond.draw(*document);
  for (const std::shared_ptr<geode::GeodeDevice>& device : {first_, second_}) {
    ASSERT_THAT(device->retiredHandleCountsForTesting().buffers, Eq(0u));
    ASSERT_THAT(device->retiredHandleCountsForTesting().bindGroups, Eq(0u));
  }

  // The document goes on a thread that is neither device's.
  std::thread([&] { document.reset(); }).join();

  // Both kinds come back: the slabs' chunk buffers and the bind groups the slots had cached.
  for (const std::shared_ptr<geode::GeodeDevice>& device : {first_, second_}) {
    const geode::GeodeHandleRetirement::HeldCounts held = device->retiredHandleCountsForTesting();
    EXPECT_THAT(held.buffers, Gt(0u))
        << "the document's buffers on this device must come back to it, not be released on the "
           "thread that destroyed the document";
    EXPECT_THAT(held.bindGroups, Gt(0u)) << "so must its bind groups";
  }

  // Each device releases what came back at its next frame boundary, on its own thread.
  SVGDocument next = ParseShapes();
  onFirst.draw(next);
  onSecond.draw(next);
  for (const std::shared_ptr<geode::GeodeDevice>& device : {first_, second_}) {
    EXPECT_THAT(device->retiredHandleCountsForTesting().buffers, Eq(0u));
    EXPECT_THAT(device->retiredHandleCountsForTesting().bindGroups, Eq(0u));
  }
}

TEST_F(GeodeDocumentResidencyTest, ADocumentOutlivesADeviceThatDrewIt) {
  SVGDocument document = ParseShapes();
  {
    RendererGeode onFirst(first_);
    onFirst.draw(document);
  }
  // The device goes while the document still holds residence built on it.
  first_.reset();

  RendererGeode onSecond(second_);
  const ResidencyWork firstFrame = DrawAndMeasure(onSecond, document);
  EXPECT_THAT(firstFrame.bufferWrites, Gt(0u)) << "the surviving device builds its own residence";
  EXPECT_THAT(onSecond.deviceLost(), IsFalse());
  EXPECT_THAT(second_->liveResidentBytesForTesting(), Gt(int64_t{0}));
}

TEST_F(GeodeDocumentResidencyTest, TextKeepsItsResidenceWhenAnotherDeviceDrawsIt) {
  SVGDocument document = ParseText();
  RendererGeode onFirst(first_);
  (void)DrawAndMeasure(onFirst, document);
  (void)DrawAndMeasure(onFirst, document);
  const ResidencyWork steady = DrawAndMeasure(onFirst, document);
  const size_t firstGlyphs = onFirst.residentGlyphCountForTesting(document);
  ASSERT_THAT(firstGlyphs, Gt(0u)) << "the text must make its glyph outlines resident";

  RendererGeode onSecond(second_);
  onSecond.draw(document);
  EXPECT_THAT(onSecond.residentGlyphCountForTesting(document), Eq(firstGlyphs))
      << "the second device keeps glyph outlines of its own";

  EXPECT_THAT(onFirst.residentGlyphCountForTesting(document), Eq(firstGlyphs));
  EXPECT_THAT(DrawAndMeasure(onFirst, document), Eq(steady))
      << "the glyph cache and the text records on this device must survive another device "
         "drawing the text";
}

TEST_F(GeodeDocumentResidencyTest, AnEditOnOneDeviceReachesTheOtherDevicesResidence) {
  SVGDocument document = ParseShapes();
  RendererGeode onFirst(first_);
  RendererGeode onSecond(second_);
  onFirst.draw(document);
  onSecond.draw(document);

  std::optional<SVGElement> curve = document.querySelector("#curve");
  ASSERT_TRUE(curve.has_value());
  curve->cast<SVGPathElement>().setD(RcString("M20 20 L180 180"));

  // The first device draws the edit first; the second must not keep drawing its old upload.
  onFirst.draw(document);
  const RendererBitmap onFirstAfterEdit = onFirst.takeSnapshot();
  onSecond.draw(document);
  const RendererBitmap onSecondAfterEdit = onSecond.takeSnapshot();

  // Both devices must draw the edited path, pixel for pixel.
  ASSERT_FALSE(onFirstAfterEdit.empty());
  editor::tests::CompareBitmapToBitmap(onSecondAfterEdit, onFirstAfterEdit,
                                       "edit_reaches_the_other_devices_residence",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(GeodeDocumentResidencyTest, ADeviceThatGoesStopsCountingAgainstTheDocumentBudget) {
  SVGDocument document = ParseShapes();
  std::optional<SVGElement> box = document.querySelector("#box");
  ASSERT_TRUE(box.has_value());
  constexpr Vector2i kThumbnailSizePx(64, 64);

  // The first device draws only one element, as a thumbnail pass does.
  Renderer thumbnails(RendererOptions{.geodeDevice = first_});
  ASSERT_THAT(thumbnails.renderElement(*box, kThumbnailSizePx).empty(), IsFalse());
  const std::shared_ptr<geode::GeodeDocumentGeometryBudget> budget = DocumentBudgetOf(document);
  ASSERT_THAT(budget, NotNull());
  const uint64_t firstShare = budget->residentBytes();
  ASSERT_THAT(firstShare, Gt(0u));

  // The second device draws all of it, and then goes.
  {
    RendererGeode onSecond(second_);
    onSecond.draw(document);
  }
  ASSERT_THAT(budget->residentBytes(), Gt(firstShare));
  second_.reset();

  // The next draw finds the second device gone. Elements the first device never draws still held
  // the second device's slots; they must not keep its residence charged to the document.
  ASSERT_THAT(thumbnails.renderElement(*box, kThumbnailSizePx).empty(), IsFalse());
  EXPECT_THAT(budget->residentBytes(), Eq(firstShare));
}

/// A path's stroke outlines are charged to the document's cache budget and released when its
/// geometry changes; their residence on a device that goes stops counting against the document,
/// and the rest is released with the document.
TEST_F(GeodeDocumentResidencyTest, StrokeOutlinesGoWithTheirPathDeviceAndDocument) {
  const int64_t firstBaseline = first_->liveResidentBytesForTesting();
  {
    SVGDocument document = ParseShapes(kStrokeStylesSvg);
    RendererGeode onFirst(first_);
    onFirst.draw(document);
    const std::shared_ptr<geode::GeodeDocumentGeometryBudget> budget = DocumentBudgetOf(document);
    ASSERT_THAT(budget, NotNull());
    const uint64_t outlineBytes = budget->cacheBytes();
    const uint64_t firstShare = budget->residentBytes();
    ASSERT_THAT(outlineBytes, Gt(0u)) << "the four stroke outlines must be charged to the document";
    ASSERT_THAT(firstShare, Gt(0u));
    ASSERT_THAT(first_->liveResidentBytesForTesting(), Gt(firstBaseline));

    {
      RendererGeode onSecond(second_);
      onSecond.draw(document);
    }
    ASSERT_THAT(budget->residentBytes(), Gt(firstShare));
    second_.reset();
    onFirst.draw(document);
    EXPECT_THAT(budget->residentBytes(), Eq(firstShare))
        << "the stroke residence of a device that went must stop counting against the document";
    EXPECT_THAT(budget->cacheBytes(), Eq(outlineBytes))
        << "an unchanged frame keeps every outline it already cached, and caches nothing more";

    // An emptied path has no outline left to cache, so every byte it charged must come back.
    std::optional<SVGElement> path = document.querySelector("#p");
    ASSERT_TRUE(path.has_value());
    path->setAttribute("d", "");
    onFirst.draw(document);
    EXPECT_THAT(budget->cacheBytes(), Eq(0u))
        << "a geometry change must release every stroke outline the path cached";
  }
  EXPECT_THAT(first_->liveResidentBytesForTesting(), Eq(firstBaseline))
      << "the document's stroke residence must be released with the document";
}

/// One rectangle and one decoded 3x2 image, whose texture each drawing device keeps.
constexpr std::string_view kImageSvg = R"(
  <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" width="200" height="200">
    <rect x="10" y="10" width="80" height="60" fill="#c33"/>
    <image id="img" x="100" y="20" width="60" height="40"
           href="data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAMAAAACCAYAAACddGYaAAAAI0lEQVR42mP438Dwn2HB/wMaJwIaGE5oLPj//z+DAwMDw38Ari8MarxRuBEAAAAASUVORK5CYII="/>
  </svg>)";

/// An image's kept texture is charged to the document once per device that keeps one. A device
/// that goes stops counting; an image whose pixels are dropped releases its charge at the next
/// frame boundary;
/// and a document destroyed outside any frame hands its textures to their device's retirement
/// instead of releasing them on the destroying thread.
TEST_F(GeodeDocumentResidencyTest, ImageTexturesGoWithTheirElementDeviceAndDocument) {
  constexpr uint64_t kTextureBytes = 3u * 2u * 4u;
  RendererGeode onFirst(first_);
  {
    SVGDocument document = ParseShapes(kImageSvg);
    onFirst.draw(document);
    const std::shared_ptr<geode::GeodeDocumentGeometryBudget> budget = DocumentBudgetOf(document);
    ASSERT_THAT(budget, NotNull());
    EXPECT_THAT(budget->imageBytes(), Eq(kTextureBytes));

    {
      RendererGeode onSecond(second_);
      onSecond.draw(document);
    }
    EXPECT_THAT(budget->imageBytes(), Eq(2u * kTextureBytes))
        << "each device keeps and is charged for its own texture";
    second_.reset();
    onFirst.draw(document);
    EXPECT_THAT(budget->imageBytes(), Eq(kTextureBytes))
        << "the texture of a device that went must stop counting against the document";

    std::optional<SVGElement> image = document.querySelector("#img");
    ASSERT_THAT(image, testing::Optional(testing::_));
    image->cast<SVGImageElement>().setHref("");
    onFirst.draw(document);
    EXPECT_THAT(budget->imageBytes(), Eq(0u))
        << "an image that no longer loads must release its texture at the next frame boundary";

    // Every writer today removes and re-emplaces the component; one replaced in place reaches the
    // update listener instead.
    SVGDocument replaced = ParseShapes(kImageSvg);
    onFirst.draw(replaced);
    ASSERT_THAT(DocumentBudgetOf(replaced)->imageBytes(), Eq(kTextureBytes));
    std::optional<SVGElement> replacedImage = replaced.querySelector("#img");
    ASSERT_THAT(replacedImage, testing::Optional(testing::_));
    replacedImage->unsafeEntityHandle().replace<components::LoadedImageComponent>();
    onFirst.draw(replaced);
    EXPECT_THAT(DocumentBudgetOf(replaced)->imageBytes(), Eq(0u))
        << "an image component replaced in place must release its texture";

    SVGDocument kept = ParseShapes(kImageSvg);
    onFirst.draw(kept);
    EXPECT_THAT(DocumentBudgetOf(kept)->imageBytes(), Eq(kTextureBytes));
    first_->releaseRetiredHandles();
    ASSERT_THAT(first_->retiredHandleCountsForTesting().textures, Eq(0u));
  }
  EXPECT_THAT(first_->retiredHandleCountsForTesting().textures, Eq(1u))
      << "a document destroyed outside a frame must hand its texture to the device's retirement";
  first_->releaseRetiredHandles();
  EXPECT_THAT(first_->retiredHandleCountsForTesting().textures, Eq(0u));
}

/// A document whose only drawable is one decoded image.
constexpr std::string_view kOnlyImageSvg = R"(
  <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" width="200" height="200">
    <image id="img" x="20" y="20" width="60" height="40"
           href="data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAMAAAACCAYAAACddGYaAAAAI0lEQVR42mP438Dwn2HB/wMaJwIaGE5oLPj//z+DAwMDw38Ari8MarxRuBEAAAAASUVORK5CYII="/>
  </svg>)";

/// The same canvas with nothing to draw.
constexpr std::string_view kEmptySvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" width="200" height="200"/>)";

/// A document's texture of an image that goes away is released at the start of the next frame
/// drawn through `RendererGeode::draw`, even when that frame draws nothing that looks the
/// document's residence up: here the image was the document's only drawable. Both removals park
/// the texture before that frame opens, so one frame suffices.
TEST_F(GeodeDocumentResidencyTest, ImageTexturesGoWhenTheDocumentHasNothingElseToDraw) {
  constexpr uint64_t kTextureBytes = 3u * 2u * 4u;
  struct Removal {
    const char* name;
    void (*apply)(SVGElement& image);
  };
  constexpr std::array<Removal, 2> kRemovals = {{
      {"href_cleared", [](SVGElement& image) { image.cast<SVGImageElement>().setHref(""); }},
      {"element_removed", [](SVGElement& image) { image.remove(); }},
  }};

  RendererGeode renderer(first_);
  for (const Removal& removal : kRemovals) {
    SCOPED_TRACE(removal.name);
    SVGDocument document = ParseShapes(kOnlyImageSvg);
    renderer.draw(document);
    const std::shared_ptr<geode::GeodeDocumentGeometryBudget> budget = DocumentBudgetOf(document);
    ASSERT_THAT(budget, NotNull());
    ASSERT_THAT(budget->imageBytes(), Eq(kTextureBytes));
    {
      std::optional<SVGElement> image = document.querySelector("#img");
      ASSERT_THAT(image, testing::Optional(testing::_));
      removal.apply(*image);
    }
    first_->releaseRetiredHandles();

    renderer.draw(document);
    EXPECT_THAT(budget->imageBytes(), Eq(0u))
        << "the image's texture stayed charged after the next frame of a document with nothing "
           "else to draw";
    EXPECT_THAT(first_->retiredHandleCountsForTesting().textures, Eq(0u))
        << "the texture must be released, not left with the retirement";

    SVGDocument empty = ParseShapes(kEmptySvg);
    RendererGeode reference(first_);
    reference.draw(empty);
    editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), reference.takeSnapshot(),
                                         std::string("only_image_gone_") + removal.name,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

/// A concurrent-DOM document drawn through `RendererGeode::draw` is captured into a snapshot and
/// replayed, and replay must not touch the live document, so its frames leave the document's
/// residence alone: a texture parked before the draw is still parked, and charged, after it. A
/// later live draw takes it back.
TEST_F(GeodeDocumentResidencyTest, ConcurrentDomReplayLeavesTheDocumentsResidenceAlone) {
  constexpr uint64_t kTextureBytes = 3u * 2u * 4u;
  RendererGeode renderer(first_);
  SVGDocument document = ParseShapes(kOnlyImageSvg);
  renderer.draw(document);
  const std::shared_ptr<geode::GeodeDocumentGeometryBudget> budget = DocumentBudgetOf(document);
  ASSERT_THAT(budget, NotNull());
  ASSERT_THAT(budget->imageBytes(), Eq(kTextureBytes));
  {
    std::optional<SVGElement> image = document.querySelector("#img");
    ASSERT_THAT(image, testing::Optional(testing::_));
    image->cast<SVGImageElement>().setHref("");
  }

  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  renderer.draw(document);
  EXPECT_THAT(budget->imageBytes(), Eq(kTextureBytes))
      << "a snapshot replay settled the live document's residence";

  document.setThreadingMode(ThreadingMode::SingleThreaded);
  renderer.draw(document);
  EXPECT_THAT(budget->imageBytes(), Eq(0u)) << "the next live draw must take the texture back";
}

/// Records whether the drawing thread holds document access when a frame starts. If it does not,
/// changes the document from another thread there and waits for that change.
class MutateAtFrameStartGeode : public RendererGeode {
public:
  MutateAtFrameStartGeode(std::shared_ptr<geode::GeodeDevice> device, SVGDocument& document,
                          SVGElement element)
      : RendererGeode(std::move(device)), document_(document), element_(std::move(element)) {}

  void beginFrame(const RenderViewport& viewport) override {
    ++frames;
    heldAccess = document_.handle()->currentThreadHasAccess();
    if (!heldAccess) {
      std::thread([this] { element_.setAttribute("fill", "blue"); }).join();
    }
    RendererGeode::beginFrame(viewport);
  }

  int frames = 0;           ///< Frames begun.
  bool heldAccess = false;  ///< Whether the drawing thread held document access at frame start.

private:
  SVGDocument& document_;
  SVGElement element_;
};

/// `RendererGeode::draw` takes the access it needs and has released it when the frame is replayed:
/// another thread changes the document at that point, and the frame keeps what it captured.
TEST_F(GeodeDocumentResidencyTest, ConcurrentDomDrawReplaysWithoutDocumentAccess) {
  constexpr std::string_view kRed =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16"><rect width="9" height="9" fill="red"/></svg>)";
  SVGDocument expectedDocument = ParseShapes(kRed);
  RendererGeode reference(second_);
  reference.draw(expectedDocument);

  SVGDocument document = ParseShapes(kRed);
  std::optional<SVGElement> rect = document.querySelector("rect");
  ASSERT_THAT(rect, testing::Ne(std::nullopt));
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  MutateAtFrameStartGeode renderer(first_, document, *rect);
  renderer.draw(document);

  EXPECT_THAT(renderer.frames, Eq(1));
  EXPECT_THAT(renderer.heldAccess, IsFalse());
  EXPECT_THAT(rect->getAttribute("fill"), testing::Optional(RcString("blue")));
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), reference.takeSnapshot(),
                                       "concurrent_dom_draw_replays_without_access",
                                       editor::tests::PixelmatchIdentityParams());
}

/// A document whose path is stroked through `<use>` instances with the given stroke widths, one
/// instance per width, so the path keeps one stroke outline per width.
/// @param widths Stroke widths of the instances.
std::string StrokeWidthsSvg(std::span<const int> widths) {
  std::string svg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" width="200" height="200">)"
      R"(<defs><path id="p" d="M20 40 C60 0 120 80 180 30" fill="none"/></defs>)";
  for (const int width : widths) {
    svg += R"(<use href="#p" stroke="#c00" stroke-width=")" + std::to_string(width) + R"("/>)";
  }
  return svg + "</svg>";
}

/// A stroke key drawn once per frame, cycling through more keys than the path keeps outlines
/// for, replaces a cached outline every frame. Each replacement hands the evicted outline's
/// charge over, so the document is charged exactly what a fresh document holding the same eight
/// outlines is charged; the evicted outline's residence goes with it, so the device's resident
/// bytes stop growing once the cycle repeats; and every frame draws what a fresh document draws.
TEST_F(GeodeDocumentResidencyTest, ReplacedStrokeOutlinesHandOverTheirChargeAndResidence) {
  constexpr int kKeys = 12;
  constexpr std::size_t kCached = 8;
  const std::array<int, 1> firstWidth = {1};
  SVGDocument document = ParseShapes(StrokeWidthsSvg(firstWidth));
  std::optional<SVGElement> use = document.querySelector("use");
  ASSERT_TRUE(use.has_value());
  RendererGeode renderer(first_);

  int64_t firstCyclePeak = 0;
  std::vector<int> recent;
  for (int frame = 0; frame < 2 * kKeys; ++frame) {
    SCOPED_TRACE(testing::Message() << "frame " << frame);
    const int width = 1 + frame % kKeys;
    use->setAttribute("stroke-width", std::to_string(width));
    renderer.draw(document);
    const RendererBitmap actual = renderer.takeSnapshot();
    recent.push_back(width);
    if (recent.size() > kCached) {
      recent.erase(recent.begin());
    }

    const std::array<int, 1> onlyWidth = {width};
    SVGDocument fresh = ParseShapes(StrokeWidthsSvg(onlyWidth));
    RendererGeode reference(second_);
    reference.draw(fresh);
    editor::tests::CompareBitmapToBitmap(actual, reference.takeSnapshot(),
                                         "replaced_stroke_outline_frame_" + std::to_string(frame),
                                         editor::tests::PixelmatchIdentityParams());

    SVGDocument holdingTheSameOutlines = ParseShapes(StrokeWidthsSvg(recent));
    RendererGeode counter(second_);
    counter.draw(holdingTheSameOutlines);
    EXPECT_THAT(DocumentBudgetOf(document)->cacheBytes(),
                Eq(DocumentBudgetOf(holdingTheSameOutlines)->cacheBytes()))
        << "the document must be charged for exactly the eight outlines it holds";

    const int64_t resident = first_->liveResidentBytesForTesting();
    if (frame < kKeys) {
      firstCyclePeak = std::max(firstCyclePeak, resident);
    } else {
      EXPECT_THAT(resident, testing::Le(firstCyclePeak))
          << "replaced outlines must release their residence";
    }
  }

  std::optional<SVGElement> path = document.querySelector("#p");
  ASSERT_TRUE(path.has_value());
  path->setAttribute("d", "");
  renderer.draw(document);
  EXPECT_THAT(DocumentBudgetOf(document)->cacheBytes(), Eq(0u));
}

/// A stroked path with curves, so its outline depends on the device scale it is drawn at, inside
/// a group whose transform zooms it.
constexpr std::string_view kZoomedStrokeSvg = R"(
  <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" width="200" height="200">
    <g id="zoom"><path d="M2 4 C6 0 12 8 18 3" fill="none" stroke="#c00" stroke-width="1"/></g>
  </svg>)";

/// Cache bytes charged to \p document after drawing it once at each of \p scales.
uint64_t StrokeCacheBytesAfterZooming(const std::shared_ptr<geode::GeodeDevice>& device,
                                      SVGDocument& document, std::span<const double> scales) {
  std::optional<SVGElement> zoom = document.querySelector("#zoom");
  EXPECT_TRUE(zoom.has_value());
  RendererGeode renderer(device);
  for (const double scale : scales) {
    zoom->setAttribute("transform", "scale(" + std::to_string(scale) + ")");
    renderer.draw(document);
    std::fprintf(stderr, "[zoom] scale=%g cacheBytes=%" PRIu64 "\n", scale,
                 DocumentBudgetOf(document)->cacheBytes());
  }
  return DocumentBudgetOf(document)->cacheBytes();
}

/// Zooming one stroked element through five power-of-two scale buckets keeps only the outlines
/// of the last two buckets, as a fill keeps its last two tolerance buckets, so a zoom cannot fill
/// the element's stroke cache, or the document's budget, with one style's outlines.
TEST_F(GeodeDocumentResidencyTest, ZoomingKeepsTwoStrokeOutlinesPerStyle) {
  SVGDocument zoomed = ParseShapes(kZoomedStrokeSvg);
  const std::array<double, 5> buckets = {1.0, 2.0, 4.0, 8.0, 16.0};
  const uint64_t zoomedBytes = StrokeCacheBytesAfterZooming(first_, zoomed, buckets);

  SVGDocument lastTwo = ParseShapes(kZoomedStrokeSvg);
  const std::array<double, 2> lastTwoBuckets = {8.0, 16.0};
  const uint64_t lastTwoBytes = StrokeCacheBytesAfterZooming(first_, lastTwo, lastTwoBuckets);

  ASSERT_THAT(lastTwoBytes, Gt(0u));
  EXPECT_THAT(zoomedBytes, Eq(lastTwoBytes))
      << "a zoomed stroke must keep only the outlines of its last two scale buckets";
}

TEST_F(GeodeDocumentResidencyTest, ADocumentBudgetRefusalRecoversWhenTheDeviceHoldingItGoes) {
  SVGDocument document = ParseShapes();
  std::optional<RendererGeode> onFirst(std::in_place, first_);
  onFirst->draw(document);
  const std::shared_ptr<geode::GeodeDocumentGeometryBudget> budget = DocumentBudgetOf(document);
  ASSERT_THAT(budget, NotNull());
  const uint64_t firstShare = budget->residentBytes();
  ASSERT_THAT(firstShare, Gt(0u));
  // Room for exactly one device's residence.
  budget->setLimitsForTesting({.cacheBytes = geode::GeodeDocumentGeometryBudget::kMaximumCacheBytes,
                               .residentBytes = firstShare});

  // A second device finds the budget full and draws without residence.
  {
    RendererGeode onSecond(second_);
    onSecond.draw(document);
    EXPECT_THAT(onSecond.deviceLost(), IsFalse());
  }
  ASSERT_THAT(second_->liveResidentBytesForTesting(), Eq(int64_t{0}));
  ASSERT_THAT(budget->rejected(), IsTrue());

  // The device holding the budget goes, and a third device draws the document.
  onFirst.reset();
  first_.reset();
  const std::shared_ptr<geode::GeodeDevice> third = geode::GeodeDevice::CreateHeadless();
  ASSERT_THAT(third, NotNull());
  RendererGeode onThird(third);
  onThird.draw(document);

  EXPECT_THAT(third->liveResidentBytesForTesting(), Gt(int64_t{0}))
      << "an earlier refusal must not refuse residence once the budget has room again";
}

TEST_F(GeodeDocumentResidencyTest, MarkerRepeatRecordsAreKeptAcrossFramesAndGoWithTheDocument) {
  if (!RendererGeode::sceneBatchingEnabledForTesting()) {
    GTEST_SKIP() << "Without scene batching a repeat draws solo and keeps no records.";
  }
  std::optional<SVGDocument> document = ParseShapes(kMarkerSvg);
  RendererGeode renderer(first_);
  renderer.draw(*document);
  renderer.draw(*document);
  EXPECT_THAT(RepeatRecordsOf(*document), Eq(kMarkerRepeats))
      << "each placement after the first keeps one record, and an unchanged frame adds none";
  const std::shared_ptr<geode::GeodeDocumentGeometryBudget> budget = DocumentBudgetOf(*document);
  ASSERT_THAT(budget, NotNull());
  ASSERT_THAT(budget->residentBytes(), Gt(0u));
  ASSERT_THAT(budget->cacheBytes(), Gt(0u));

  document.reset();
  EXPECT_THAT(budget->residentBytes(), Eq(0u)) << "the records' slab must go with the document";
  EXPECT_THAT(budget->cacheBytes(), Eq(0u)) << "and so must the records' CPU bookkeeping";
}

TEST_F(GeodeDocumentResidencyTest, MarkerRepeatRecordsAreReplacedWhenTheContentChanges) {
  if (!RendererGeode::sceneBatchingEnabledForTesting()) {
    GTEST_SKIP() << "Without scene batching a repeat draws solo and keeps no records.";
  }
  SVGDocument document = ParseShapes(kMarkerSvg);
  RendererGeode renderer(first_);
  renderer.draw(document);
  ASSERT_THAT(RepeatRecordsOf(document), Eq(kMarkerRepeats));

  // New content geometry drops the content's residence, records included, and the next frame
  // builds a fresh set rather than adding to a stale one or keeping the old one.
  DestroyedRepeatRecords destroyed;
  document.registry()
      .on_destroy<geode::GeodeResidentPathComponent>()
      .connect<&DestroyedRepeatRecords::onDestroy>(destroyed);
  std::optional<SVGElement> content = document.querySelector("#content");
  ASSERT_THAT(content, testing::Optional(testing::_));
  content->setAttribute("d", "M0 0 L10 3 L0 10 Z");
  renderer.draw(document);
  renderer.draw(document);
  document.registry()
      .on_destroy<geode::GeodeResidentPathComponent>()
      .disconnect<&DestroyedRepeatRecords::onDestroy>(destroyed);
  EXPECT_THAT(destroyed.records, Eq(kMarkerRepeats)) << "the old records go with the old residence";
  EXPECT_THAT(RepeatRecordsOf(document), Eq(kMarkerRepeats)) << "and a fresh set replaces them";
}

TEST_F(GeodeDocumentResidencyTest, ADrawOfAnotherSlotOfThePathIsNotARepeat) {
  if (!RendererGeode::sceneBatchingEnabledForTesting()) {
    GTEST_SKIP() << "Without scene batching a repeat draws solo and keeps no records.";
  }
  // Each element is filled and stroked once, so its stroke draws while its own fill is still the
  // pending singleton. The stroke uses another slot of the same path, so it is that slot's first
  // draw, and nothing in the frame is a repeat.
  SVGDocument document = ParseShapes(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" width="200" height="200">
      <path d="M20 40 C60 0 120 80 180 30 Z" fill="#06c" stroke="#000" stroke-width="2"/>
      <rect x="20" y="100" width="80" height="60" fill="#c00" stroke="#0a0" stroke-width="6"/>
    </svg>)");
  RendererGeode renderer(first_);
  renderer.draw(document);
  renderer.draw(document);
  EXPECT_THAT(RepeatRecordsOf(document), Eq(0u))
      << "a stroke drawn after its own pending fill took a repeat record of the stroke slot";
}

TEST_F(GeodeDocumentResidencyTest, OnlyTheSolidRepeatsOfAPatternPaintedSlotKeepRecords) {
  if (!RendererGeode::sceneBatchingEnabledForTesting()) {
    GTEST_SKIP() << "Without scene batching a repeat draws solo and keeps no records.";
  }
  // One path's fill slot drawn six times a frame: first with a pattern, then solid and pattern
  // paint alternating. The three solid draws are repeats and keep a record each; the later
  // pattern draws take their own resident path and keep none. (The pattern's content rectangle is
  // drawn once per pattern-painted element, so it keeps repeat records of its own; only `#r` is
  // counted here.)
  SVGDocument document = ParseShapes(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <pattern id="pt" width="8" height="8" patternUnits="userSpaceOnUse">
        <rect width="4" height="4" fill="#c20"/>
      </pattern>
      <defs><rect id="r" width="16" height="16"/></defs>
      <use href="#r" x="8" y="8" fill="url(#pt)"/>
      <use href="#r" x="24" y="8" fill="#0a0"/>
      <use href="#r" x="40" y="8" fill="url(#pt)"/>
      <use href="#r" x="8" y="32" fill="#0a0"/>
      <use href="#r" x="24" y="32" fill="#a0a"/>
      <use href="#r" x="40" y="32" fill="url(#pt)"/>
    </svg>)svg");
  RendererGeode renderer(first_);
  renderer.draw(document);
  renderer.draw(document);
  std::optional<SVGElement> source = document.querySelector("#r");
  ASSERT_THAT(source, testing::Optional(testing::_));
  auto* residence = source->entityHandle().try_get<geode::GeodeResidentPathComponent>();
  ASSERT_THAT(residence, NotNull());
  size_t records = 0;
  residence->devices.forEach([&](geode::GeodeResidentPathSlots& slots) {
    for (const geode::GeodeResidentSlot& slot : slots.fillSlots) {
      records += slot.repeatRecords ? slot.repeatRecords->occurrences.size() : 0;
    }
  });
  EXPECT_THAT(records, Eq(3u));
}

TEST_F(GeodeDocumentResidencyTest, EachStrokeVariantKeepsTheRecordsOfItsOwnRepeats) {
  if (!RendererGeode::sceneBatchingEnabledForTesting()) {
    GTEST_SKIP() << "Without scene batching a repeat draws solo and keeps no records.";
  }
  // Two styles of one path, drawn interleaved: style A three times, style B twice. Each style's
  // repeats are counted against its own variant's slot, not against whichever slot drew last.
  SVGDocument document = ParseShapes(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" width="200" height="200">
      <defs><path id="p" d="M20 40 C60 0 120 80 180 30" fill="none"/></defs>
      <use href="#p" stroke="#000" stroke-width="2"/>
      <use href="#p" y="40" stroke="#c00" stroke-width="6"/>
      <use href="#p" y="80" stroke="#0a0" stroke-width="2"/>
      <use href="#p" y="120" stroke="#00c" stroke-width="6"/>
      <use href="#p" y="160" stroke="#0cc" stroke-width="2"/>
    </svg>)");
  RendererGeode renderer(first_);
  renderer.draw(document);
  renderer.draw(document);
  EXPECT_THAT(StrokeRepeatRecordsPerSlot(document), ElementsAre(1u, 2u))
      << "style B keeps one repeat record and style A two, each on its own variant's slot";
}

TEST_F(GeodeDocumentResidencyTest, MarkerRepeatRecordsStopAtTheSlotLimit) {
  if (!RendererGeode::sceneBatchingEnabledForTesting()) {
    GTEST_SKIP() << "Without scene batching a repeat draws solo and keeps no records.";
  }
  constexpr size_t kSlotLimit = 4096;
  SVGDocument document = ParseShapes(ManyPlacementMarkerSvg(kSlotLimit + 8));
  RendererGeode renderer(first_);
  renderer.draw(document);
  renderer.draw(document);
  EXPECT_THAT(RepeatRecordsOf(document), Eq(kSlotLimit))
      << "a slot keeps at most this many repeat records however many placements it draws";

  // The slot's records stay under 3 MiB: their GPU records plus their charged CPU bookkeeping.
  uint64_t retainedBytes = 0;
  for (auto&& [entity, residence] :
       document.registry().view<geode::GeodeResidentPathComponent>().each()) {
    residence.devices.forEach([&](geode::GeodeResidentPathSlots& slots) {
      for (const geode::GeodeResidentSlot& slot : slots.fillSlots) {
        if (slot.repeatRecords) {
          retainedBytes += slot.repeatRecords->cpuRetainedBytesForTesting() +
                           slot.repeatRecords->occurrences.size() * sizeof(geode::InstanceRecord);
        }
      }
    });
  }
  EXPECT_THAT(retainedBytes, testing::Le(uint64_t{3} << 20));
}

// The markers of repeated closepaths count against the same limit.
TEST_F(GeodeDocumentResidencyTest, MarkerRecordsOfRepeatedClosePathsStopAtTheSlotLimit) {
  if (!RendererGeode::sceneBatchingEnabledForTesting()) {
    GTEST_SKIP() << "Without scene batching a repeat draws solo and keeps no records.";
  }
  constexpr size_t kSlotLimit = 4096;
  SVGDocument document =
      ParseShapes(MarkerOnEveryVertexSvg("M0 100 H200" + std::string(kSlotLimit + 8, 'Z')));
  RendererGeode renderer(first_);
  renderer.draw(document);
  renderer.draw(document);
  EXPECT_THAT(RepeatRecordsOf(document), Eq(kSlotLimit));
}

TEST_F(GeodeDocumentResidencyTest, MarkerRepeatsFallBackWhenTheDocumentRefusesTheirRecords) {
  if (!RendererGeode::sceneBatchingEnabledForTesting()) {
    GTEST_SKIP() << "Without scene batching a repeat draws solo and keeps no records.";
  }
  constexpr uint64_t kUnlimited = 64u << 20;
  SVGDocument referenceDocument = ParseShapes(kMarkerSvg);
  RendererGeode reference(first_);
  reference.draw(referenceDocument);
  const RendererBitmap expected = reference.takeSnapshot();

  // Cache bytes the document holds without a single repeat record.
  SVGDocument probe = ParseShapes(kMarkerSvg);
  RendererGeode probeRenderer(first_);
  probeRenderer.setRepeatRecordLimitForTesting(0);
  probeRenderer.draw(probe);
  probeRenderer.draw(probe);
  const uint64_t cacheWithoutRecords = DocumentBudgetOf(probe)->cacheBytes();

  // Exactly that much cache: record reservations run out (slot mirrors charged later in the frame
  // take part of it), and each refused repeat takes a record for one frame instead, written every
  // frame.
  {
    SVGDocument document = ParseShapes(kMarkerSvg);
    RendererGeode renderer(first_);
    renderer.setGeometryBudgetForTesting(geode::GeodeFrameGeometryBudget::kMaximumDraws,
                                         geode::GeodeFrameGeometryBudget::kMaximumItems,
                                         geode::GeodeFrameGeometryBudget::kMaximumRetainedBytes,
                                         cacheWithoutRecords, kUnlimited);
    renderer.draw(document);
    renderer.draw(document);
    const size_t kept = RepeatRecordsOf(document);
    EXPECT_THAT(kept, testing::Lt(kMarkerRepeats));
    EXPECT_THAT(renderer.lastFrameTimings().counters.bufferWrites,
                Ge(uint64_t{kMarkerRepeats - kept}));
    editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), expected,
                                         "marker_records_refused",
                                         editor::tests::PixelmatchIdentityParams());
  }

  // No resident bytes at all: no record, temporary or kept, can be had, and the repeats draw
  // through the per-frame arena.
  {
    SVGDocument document = ParseShapes(kMarkerSvg);
    RendererGeode renderer(first_);
    renderer.setGeometryBudgetForTesting(geode::GeodeFrameGeometryBudget::kMaximumDraws,
                                         geode::GeodeFrameGeometryBudget::kMaximumItems,
                                         geode::GeodeFrameGeometryBudget::kMaximumRetainedBytes,
                                         kUnlimited, 0u);
    renderer.draw(document);
    renderer.draw(document);
    EXPECT_THAT(RepeatRecordsOf(document), Eq(0u));
    EXPECT_THAT(renderer.lastFrameTimings().counters.bufferWrites, Gt(0u));
    editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), expected, "marker_records_arena",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(GeodeDocumentResidencyTest, MarkerRepeatRecordsGoWithTheDeviceThatKeptThem) {
  if (!RendererGeode::sceneBatchingEnabledForTesting()) {
    GTEST_SKIP() << "Without scene batching a repeat draws solo and keeps no records.";
  }
  SVGDocument document = ParseShapes(kMarkerSvg);
  RendererGeode onFirst(first_);
  onFirst.draw(document);
  const std::shared_ptr<geode::GeodeDocumentGeometryBudget> budget = DocumentBudgetOf(document);
  ASSERT_THAT(budget, NotNull());
  const uint64_t firstResident = budget->residentBytes();
  const uint64_t firstCache = budget->cacheBytes();
  ASSERT_THAT(RepeatRecordsOf(document), Eq(kMarkerRepeats));

  {
    RendererGeode onSecond(second_);
    onSecond.draw(document);
  }
  ASSERT_THAT(RepeatRecordsOf(document), Eq(2 * kMarkerRepeats))
      << "each device keeps records in its own record slab";
  second_.reset();

  // The next draw finds the second device gone and drops its slots, records with them.
  onFirst.draw(document);
  EXPECT_THAT(RepeatRecordsOf(document), Eq(kMarkerRepeats));
  EXPECT_THAT(budget->residentBytes(), Eq(firstResident));
  EXPECT_THAT(budget->cacheBytes(), Eq(firstCache));
}

TEST_F(GeodeDocumentResidencyTest, TurnedMarkerClipUniformsAreChargedAndGoWithTheDocument) {
  if (!RendererGeode::sceneBatchingEnabledForTesting()) {
    GTEST_SKIP() << "Without scene batching a repeat draws solo and keeps no records.";
  }
  // The same placements, axis-aligned, keep the same records and no clip uniform.
  SVGDocument axisAligned = ParseShapes(kAxisAlignedSpillingMarkerSvg);
  RendererGeode axisAlignedRenderer(first_);
  axisAlignedRenderer.draw(axisAligned);
  axisAlignedRenderer.draw(axisAligned);
  ASSERT_THAT(RepeatRecordsOf(axisAligned), Eq(kMarkerRepeats));
  ASSERT_THAT(ClipUniformsOf(axisAligned), Eq(0u));
  const uint64_t axisAlignedRecordCharge = RepeatRecordChargeOf(axisAligned);
  ASSERT_THAT(axisAlignedRecordCharge, Gt(0u));

  std::optional<SVGDocument> document = ParseShapes(kTurnedMarkerSvg);
  RendererGeode renderer(first_);
  renderer.draw(*document);
  renderer.draw(*document);
  EXPECT_THAT(RepeatRecordsOf(*document), Eq(kMarkerRepeats));
  EXPECT_THAT(ClipUniformsOf(*document), Eq(kMarkerRepeats))
      << "each repeat under a clip polygon keeps one clip uniform, and an unchanged frame adds "
         "none";
  const std::shared_ptr<geode::GeodeDocumentGeometryBudget> budget = DocumentBudgetOf(*document);
  ASSERT_THAT(budget, NotNull());
  const uint64_t clipUniformBytes = ClipUniformBytesOf(*document);
  ASSERT_THAT(clipUniformBytes, Gt(0u));
  EXPECT_THAT(RepeatRecordChargeOf(*document), Eq(axisAlignedRecordCharge + clipUniformBytes))
      << "the repeat records charge their clip uniforms on top of what the same records charge "
         "without them";
  ASSERT_THAT(budget->cacheBytes(), Ge(RepeatRecordChargeOf(*document)));
  ASSERT_THAT(budget->residentBytes(), Gt(0u));

  document.reset();
  EXPECT_THAT(budget->residentBytes(), Eq(0u))
      << "the slab the clip uniforms' ranges come from must go with the document";
  EXPECT_THAT(budget->cacheBytes(), Eq(0u)) << "and so must their CPU copies";
}

TEST_F(GeodeDocumentResidencyTest, TurnedMarkerClipUniformsGoWithTheContentAndTheDevice) {
  if (!RendererGeode::sceneBatchingEnabledForTesting()) {
    GTEST_SKIP() << "Without scene batching a repeat draws solo and keeps no records.";
  }
  SVGDocument document = ParseShapes(kTurnedMarkerSvg);
  RendererGeode onFirst(first_);
  onFirst.draw(document);
  const std::shared_ptr<geode::GeodeDocumentGeometryBudget> budget = DocumentBudgetOf(document);
  ASSERT_THAT(budget, NotNull());
  ASSERT_THAT(ClipUniformsOf(document), Eq(kMarkerRepeats));
  const uint64_t firstResident = budget->residentBytes();
  const uint64_t firstCache = budget->cacheBytes();

  {
    RendererGeode onSecond(second_);
    onSecond.draw(document);
  }
  ASSERT_THAT(ClipUniformsOf(document), Eq(2 * kMarkerRepeats))
      << "each device keeps clip uniforms in its own geometry slab";
  second_.reset();
  onFirst.draw(document);
  EXPECT_THAT(ClipUniformsOf(document), Eq(kMarkerRepeats))
      << "the clip uniforms of a device that went go with its slots";
  EXPECT_THAT(budget->residentBytes(), Eq(firstResident));
  EXPECT_THAT(budget->cacheBytes(), Eq(firstCache));

  // New content geometry drops the content's residence, clip uniforms included, and the next
  // frame keeps a fresh set without growing the charge.
  std::optional<SVGElement> content = document.querySelector("#content");
  ASSERT_THAT(content, testing::Optional(testing::_));
  content->setAttribute("d", "M-2 -2 L12 4 L-2 12 Z");
  onFirst.draw(document);
  onFirst.draw(document);
  EXPECT_THAT(ClipUniformsOf(document), Eq(kMarkerRepeats)) << "a fresh set replaces them";
  EXPECT_THAT(budget->cacheBytes(), Eq(firstCache));
}

TEST_F(GeodeDocumentResidencyTest, TurnedMarkerRepeatsFallBackWhenTheDocumentRefusesClipUniforms) {
  if (!RendererGeode::sceneBatchingEnabledForTesting()) {
    GTEST_SKIP() << "Without scene batching a repeat draws solo and keeps no records.";
  }
  constexpr uint64_t kUnlimited = 64u << 20;
  SVGDocument referenceDocument = ParseShapes(kTurnedMarkerSvg);
  RendererGeode reference(first_);
  reference.draw(referenceDocument);
  const RendererBitmap expected = reference.takeSnapshot();

  // Cache bytes the turned placements hold without a single clip uniform: those of the same
  // placements axis-aligned. Under exactly that much, the records are kept and the clip uniforms
  // refused, so each turned repeat draws through the per-frame arena instead, every frame.
  SVGDocument probe = ParseShapes(kAxisAlignedSpillingMarkerSvg);
  RendererGeode probeRenderer(first_);
  probeRenderer.draw(probe);
  probeRenderer.draw(probe);
  const std::shared_ptr<geode::GeodeDocumentGeometryBudget> probeBudget = DocumentBudgetOf(probe);
  ASSERT_THAT(probeBudget, NotNull());
  const uint64_t cacheWithoutClipUniforms = probeBudget->cacheBytes();

  SVGDocument document = ParseShapes(kTurnedMarkerSvg);
  RendererGeode renderer(first_);
  renderer.setGeometryBudgetForTesting(geode::GeodeFrameGeometryBudget::kMaximumDraws,
                                       geode::GeodeFrameGeometryBudget::kMaximumItems,
                                       geode::GeodeFrameGeometryBudget::kMaximumRetainedBytes,
                                       cacheWithoutClipUniforms, kUnlimited);
  renderer.draw(document);
  renderer.draw(document);
  EXPECT_THAT(ClipUniformsOf(document), testing::Lt(kMarkerRepeats));
  EXPECT_THAT(renderer.lastFrameTimings().counters.bindgroupCreates, Gt(0u))
      << "a repeat refused its clip uniform draws through the arena";
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), expected,
                                       "turned_marker_clip_uniforms_refused",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(GeodeDocumentResidencyTest, ConcurrentDomReplayKeepsNoClipUniformOnTheDocument) {
  if (!RendererGeode::sceneBatchingEnabledForTesting()) {
    GTEST_SKIP() << "Without scene batching a repeat draws solo and keeps no records.";
  }
  SVGDocument direct = ParseShapes(kTurnedMarkerSvg);
  RendererGeode directRenderer(first_);
  directRenderer.draw(direct);
  directRenderer.draw(direct);
  ASSERT_THAT(ClipUniformsOf(direct), Eq(kMarkerRepeats))
      << "Premise: a live draw keeps clip uniforms on the document";

  // The driver's concurrent-DOM draw records a snapshot under document access and replays it
  // without holding access; a snapshot's paths carry no source entity.
  SVGDocument replayed = ParseShapes(kTurnedMarkerSvg);
  replayed.setThreadingMode(ThreadingMode::ConcurrentDom);
  RendererGeode replayRenderer(first_);
  RendererDriver driver(replayRenderer);
  driver.draw(replayed);
  driver.draw(replayed);
  size_t residentComponents = 0;
  size_t clipUniforms = 0;
  {
    const DocumentWriteAccess access = replayed.writeAccess();
    residentComponents = replayed.registry().view<geode::GeodeResidentPathComponent>().size();
    clipUniforms = ClipUniformsOf(replayed);
  }
  EXPECT_THAT(residentComponents, Eq(0u))
      << "a snapshot replay must not keep resident slots, or their repeats, on the document";
  EXPECT_THAT(clipUniforms, Eq(0u));
  editor::tests::CompareBitmapToBitmap(replayRenderer.takeSnapshot(), directRenderer.takeSnapshot(),
                                       "turned_marker_snapshot_replay",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(GeodeDocumentResidencyTest, RecordsARepeatBorrowedGoWithTheDocumentOnceItsFrameEnds) {
  if (!RendererGeode::sceneBatchingEnabledForTesting()) {
    GTEST_SKIP() << "Without scene batching a repeat draws solo and borrows no records.";
  }
  std::optional<SVGDocument> document = ParseText(kRepeatedTextSvg);
  RendererGeode renderer(first_);
  renderer.draw(*document);
  const std::shared_ptr<geode::GeodeDocumentGeometryBudget> budget = DocumentBudgetOf(*document);
  ASSERT_THAT(budget, NotNull());
  ASSERT_THAT(budget->residentBytes(), Gt(0u));

  // The renderer draws nothing more. Had it kept the records its repeats borrowed until its next
  // frame, they would keep the document's record slab, and its charge, after the document went.
  document.reset();
  EXPECT_THAT(budget->residentBytes(), Eq(0u))
      << "the records the repeats borrowed must go back when the frame ends";
}

TEST_F(GeodeDocumentResidencyTest, GlyphsPastTheCacheGoWithTheDocumentOnceItsFrameEnds) {
  std::optional<SVGDocument> document = ParseText();
  RendererGeode renderer(first_);
  AdmitOneCachedGlyph(renderer);
  renderer.draw(*document);
  ASSERT_THAT(renderer.residentGlyphCountForTesting(*document), Eq(1u))
      << "the text's other glyphs must be resident for the frame only";
  const std::shared_ptr<geode::GeodeDocumentGeometryBudget> budget = DocumentBudgetOf(*document);
  ASSERT_THAT(budget, NotNull());

  document.reset();
  EXPECT_THAT(budget->residentBytes(), Eq(0u))
      << "a glyph resident for one frame must give its geometry back when the frame ends";
  EXPECT_THAT(budget->cacheBytes(), Eq(0u)) << "and the bytes its encode was charged";
}

TEST_F(GeodeDocumentResidencyTest, ARendererKeepsNoDocumentBudgetOnceItsFrameEnds) {
  std::optional<SVGDocument> document = ParseShapes();
  RendererGeode renderer(first_);
  renderer.draw(*document);
  const std::weak_ptr<geode::GeodeDocumentGeometryBudget> budget = DocumentBudgetOf(*document);
  ASSERT_THAT(budget.expired(), IsFalse());
  const RendererResourceStats atFrameEnd = renderer.resourceStats();
  ASSERT_THAT(atFrameEnd.geometryRetainedBytes, Gt(0u));

  document.reset();
  EXPECT_THAT(budget.expired(), IsTrue())
      << "the renderer must not hold the budget of a document whose frame has ended";
  EXPECT_THAT(renderer.resourceStats().geometryRetainedBytes, Eq(atFrameEnd.geometryRetainedBytes))
      << "a frame's figures describe the frame, whatever becomes of its documents afterwards";
}

TEST_F(GeodeDocumentResidencyTest, ARenderWorkerReusesTheRecordsItsRepeatsBorrowed) {
  if (!RendererGeode::sceneBatchingEnabledForTesting()) {
    GTEST_SKIP() << "Without scene batching a repeat draws solo and borrows no records.";
  }
  SVGDocument document = ParseText(kRepeatedTextSvg);
  RendererGeode renderer(first_);
  RendererDriver driver(renderer);
  ASSERT_THAT(DrawLikeARenderWorker(driver, document), IsTrue());
  ASSERT_THAT(DrawLikeARenderWorker(driver, document), IsTrue());
  const std::shared_ptr<geode::GeodeDocumentGeometryBudget> budget = DocumentBudgetOf(document);
  ASSERT_THAT(budget, NotNull());
  const uint64_t steadyResidentBytes = budget->residentBytes();

  // The repeats borrow a record for each glyph they draw, every frame. Over this many frames that
  // is more records than the first record buffer holds.
  constexpr int kFrames = 64;
  for (int frame = 0; frame < kFrames; ++frame) {
    ASSERT_THAT(DrawLikeARenderWorker(driver, document), IsTrue());
  }
  EXPECT_THAT(budget->residentBytes(), Eq(steadyResidentBytes))
      << "each frame must reuse the records earlier frames borrowed, not keep borrowing more";
}

TEST_F(GeodeDocumentResidencyTest, ADocumentDestroyedWhileItsRendererDrawsTheNextIsLeftAlone) {
  std::optional<SVGDocument> document = ParseText(kRepeatedTextSvg);
  document->setThreadingMode(ThreadingMode::ConcurrentDom);
  RendererGeode renderer(first_);
  // Both kinds of per-frame loan: records for the repeats and glyphs past the cache.
  AdmitOneCachedGlyph(renderer);

  std::atomic<bool> drawn = false;
  std::thread worker([&] {
    RendererDriver driver(renderer);
    EXPECT_THAT(DrawLikeARenderWorker(driver, *document), IsTrue());
    drawn.store(true, std::memory_order_release);
    // The next document, drawn the ordinary way. Nothing of the first may be touched from here.
    SVGDocument next = ParseShapes();
    renderer.draw(next);
  });
  while (!drawn.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  // The editor's shape: the UI thread replaces the document while the render worker moves on.
  // Nothing orders the two, and nothing needs to.
  document.reset();
  worker.join();
  EXPECT_THAT(renderer.deviceLost(), IsFalse());
}

TEST_F(GeodeDocumentResidencyTest, AFramesResourceStatsNeedNoDocumentAccess) {
  SVGDocument document = ParseShapes();
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  RendererGeode onFirst(first_);
  RendererDriver firstDriver(onFirst);
  ASSERT_THAT(DrawLikeARenderWorker(firstDriver, document), IsTrue());

  // Another device draws the document, charging its residence to the document's budget, while
  // this renderer reports on its finished frame without holding the document.
  std::thread other([&] {
    RendererGeode onSecond(second_);
    RendererDriver secondDriver(onSecond);
    EXPECT_THAT(DrawLikeARenderWorker(secondDriver, document), IsTrue());
  });
  const RendererResourceStats stats = onFirst.resourceStats();
  other.join();
  EXPECT_THAT(stats.geometryRetainedBytes, Gt(0u));
}

TEST_F(GeodeDocumentResidencyTest, AnOffscreenPassEndingFirstLeavesTheFramesDocumentToTheFrame) {
  // Two copies of one document: a frame without the pass shows what a frame with it must report.
  SVGDocument alone = ParseShapes(kLoneRectSvg);
  SVGDocument withPass = ParseShapes(kLoneRectSvg);
  RendererGeode renderer(first_);

  const RendererResourceStats expected = DrawOneFrame(renderer, alone, false);
  const RendererResourceStats actual = DrawOneFrame(renderer, withPass, true);
  ASSERT_THAT(RetainedBytesOf(withPass), Eq(RetainedBytesOf(alone)))
      << "both copies must end their frames retaining the same bytes";

  // The pass ended while the frame's rectangle was still pending. The frame gave it residence at
  // its end, and must report its document as it left it, not as the pass saw it.
  EXPECT_THAT(actual.geometryRetainedBytes, Eq(expected.geometryRetainedBytes));
}

TEST_F(GeodeDocumentResidencyTest, AnOffscreenPassLetsGoOfTheDocumentItDrewWhenItEnds) {
  std::optional<SVGDocument> nested = ParseShapes();
  RendererGeode renderer(first_);
  const RenderViewport viewport = DocumentViewport();
  renderer.beginFrame(viewport);

  // An offscreen pass inside the frame draws another document while that document is held, as a
  // filter's feImage draws a nested SVG.
  const std::unique_ptr<RendererInterface> offscreen = renderer.createOffscreenInstance();
  ASSERT_THAT(offscreen, NotNull());
  std::weak_ptr<geode::GeodeDocumentGeometryBudget> nestedBudget;
  uint64_t nestedBytes = 0;
  {
    const DocumentWriteAccess access = nested->writeAccess();
    offscreen->beginFrame(viewport);
    RendererDriver driver(*offscreen);
    driver.drawDocumentIntoCurrentFrame(*nested, viewport, Transform2d());
    offscreen->endFrame();
    nestedBudget = DocumentBudgetOf(*nested);
    nestedBytes = RetainedBytesOf(*nested);
  }
  ASSERT_THAT(nestedBytes, Gt(0u));

  // The document goes while the outer frame is still open. The pass that drew it has ended, so
  // nothing may still hold its budget, the outer frame included.
  nested.reset();
  EXPECT_THAT(nestedBudget.expired(), IsTrue())
      << "the pass must settle the document it drew when it ends, not leave it to the outer frame";

  renderer.endFrame();
  EXPECT_THAT(renderer.resourceStats().geometryRetainedBytes, Ge(nestedBytes))
      << "the frame still reports what its offscreen pass drew";
}

/// Text whose glyph fills, glyph strokes and decoration lines are all painted shapes the text keeps
/// outside the glyph cache: pattern and gradient glyph fills in spans of their own, pattern,
/// gradient, solid and `currentColor` glyph strokes, and an underline filled with a pattern and
/// stroked with a gradient, all inside one group.
constexpr std::string_view kPaintedTextSvg = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" width="200" height="200"
       font-family="Noto Sans" font-size="30">
    <defs>
      <pattern id="p" patternUnits="userSpaceOnUse" width="6" height="6">
        <rect id="cell" width="3" height="3" fill="#2050c0"/>
        <rect x="3" y="3" width="3" height="3" fill="#c05020"/>
      </pattern>
      <linearGradient id="g">
        <stop offset="0" stop-color="#c02050"/>
        <stop id="g-end" offset="1" stop-color="#20a050"/>
      </linearGradient>
    </defs>
    <g id="group" color="#336699">
      <text id="fills" x="8" y="40" fill="url(#p)"><tspan id="a">Pat</tspan><tspan id="b"
        fill="url(#g)">Gr</tspan></text>
      <text id="strokes" x="8" y="90" fill="none" stroke="url(#p)" stroke-width="2"
        >St<tspan stroke="url(#g)">Gr</tspan><tspan id="solid" stroke="#208040">So</tspan><tspan
        stroke="currentColor">Cc</tspan></text>
      <text id="lines" x="8" y="140" fill="url(#p)" stroke="url(#g)" stroke-width="1"
            text-decoration="underline">Dec</text>
    </g>
  </svg>)svg";

/// Pixels in which \p actual and \p expected differ, counted by the canonical comparison with its
/// mismatch report captured, for premises that two renderings must differ.
int IdentityMismatchCount(const RendererBitmap& actual, const RendererBitmap& expected,
                          std::string_view label) {
  int mismatchedPixels = -1;
  testing::TestPartResultArray differences;
  {
    testing::ScopedFakeTestPartResultReporter capture(
        testing::ScopedFakeTestPartResultReporter::INTERCEPT_ONLY_CURRENT_THREAD, &differences);
    editor::tests::CompareBitmapToBitmap(
        actual, expected, label, editor::tests::PixelmatchIdentityParams(), &mismatchedPixels);
  }
  return mismatchedPixels;
}

/// Sets the text content of the text content element \p selector of \p document to \p text.
void SetTextOf(SVGDocument& document, const char* selector, std::string_view text) {
  std::optional<SVGElement> element = document.querySelector(selector);
  ASSERT_THAT(element, testing::Optional(testing::_)) << selector;
  element->cast<SVGTextContentElement>().setTextContent(text);
}

/// Sets attribute \p name of \p selector in \p document to \p value.
void SetAttributeOf(SVGDocument& document, const char* selector, const char* name,
                    const char* value) {
  std::optional<SVGElement> element = document.querySelector(selector);
  ASSERT_THAT(element, testing::Optional(testing::_)) << selector;
  element->setAttribute(name, value);
}

/// One edit of \ref kPaintedTextSvg.
struct TextPaintEdit {
  const char* name;                         //!< Names the case and its diff images.
  std::function<void(SVGDocument&)> apply;  //!< Applies the edit.
};

/// A renderer that drew painted text on earlier frames draws an edit of anything its shapes or
/// their paint depend on exactly as a fresh renderer draws it: the text content, the font size, the
/// pattern's content, size and transform, the gradient, the span boundaries, the decoration, the
/// device scale, a translation of the element, a rotation of its group, a solid stroke color,
/// fill opacity, opacity and `currentColor`. Each edit is checked to change the rendering first.
TEST_F(GeodeDocumentResidencyTest, TextPaintEditsReachTheNextFrameOfAWarmRenderer) {
  const TextPaintEdit edits[] = {
      {"text_content", [](SVGDocument& d) { SetTextOf(d, "#a", "Pot"); }},
      {"font_size", [](SVGDocument& d) { SetAttributeOf(d, "#fills", "font-size", "36"); }},
      {"pattern_content", [](SVGDocument& d) { SetAttributeOf(d, "#cell", "fill", "#f0a000"); }},
      {"pattern_size",
       [](SVGDocument& d) {
         std::optional<SVGElement> pattern = d.querySelector("#p");
         ASSERT_THAT(pattern, testing::Optional(testing::_));
         pattern->cast<SVGPatternElement>().setWidth(Lengthd(9.0));
       }},
      {"pattern_transform",
       [](SVGDocument& d) { SetAttributeOf(d, "#p", "patternTransform", "rotate(30)"); }},
      {"gradient", [](SVGDocument& d) { SetAttributeOf(d, "#g-end", "stop-color", "#f0f020"); }},
      {"span_boundaries",
       [](SVGDocument& d) {
         SetTextOf(d, "#a", "Pa");
         SetTextOf(d, "#b", "tGr");
       }},
      {"decoration",
       [](SVGDocument& d) {
         SetAttributeOf(d, "#lines", "text-decoration", "overline line-through");
       }},
      {"device_scale", [](SVGDocument& d) { d.setCanvasSize(400, 400); }},
      // Edits that change what is drawn while every shape's path, fill rule and tolerance can stay
      // the same, so they reach the frame only through the draws' uniforms and paint.
      {"element_translation",
       [](SVGDocument& d) { SetAttributeOf(d, "#fills", "transform", "translate(3 2)"); }},
      {"ancestor_rotation",
       [](SVGDocument& d) { SetAttributeOf(d, "#group", "transform", "rotate(5 100 100)"); }},
      {"solid_stroke_color",
       [](SVGDocument& d) { SetAttributeOf(d, "#solid", "stroke", "#c08020"); }},
      {"fill_opacity", [](SVGDocument& d) { SetAttributeOf(d, "#fills", "fill-opacity", "0.5"); }},
      {"opacity", [](SVGDocument& d) { SetAttributeOf(d, "#lines", "opacity", "0.6"); }},
      {"current_color", [](SVGDocument& d) { SetAttributeOf(d, "#group", "color", "#c03030"); }},
  };
  for (const TextPaintEdit& edit : edits) {
    SCOPED_TRACE(edit.name);
    SVGDocument document = ParseText(kPaintedTextSvg);
    SVGDocument reference = ParseText(kPaintedTextSvg);
    RendererGeode warm(first_);
    warm.draw(document);
    warm.draw(document);
    const RendererBitmap beforeEdit = warm.takeSnapshot();
    ASSERT_THAT(warm.textShapeResidencyForTesting(document).shapes, Gt(0u))
        << "Premise: the text keeps painted shapes before the edit";

    ASSERT_NO_FATAL_FAILURE(edit.apply(document));
    ASSERT_NO_FATAL_FAILURE(edit.apply(reference));
    warm.draw(document);
    const RendererBitmap afterEdit = warm.takeSnapshot();
    RendererGeode fresh(first_);
    fresh.draw(reference);
    const RendererBitmap expected = fresh.takeSnapshot();
    if (beforeEdit.dimensions == expected.dimensions) {
      ASSERT_THAT(IdentityMismatchCount(beforeEdit, expected,
                                        std::string("text_paint_edit_premise_") + edit.name),
                  Gt(0))
          << "Premise: the edit must change the rendering, or a stale shape would pass unnoticed";
    }
    editor::tests::CompareBitmapToBitmap(afterEdit, expected,
                                         std::string("text_paint_edit_") + edit.name,
                                         editor::tests::PixelmatchIdentityParams());
  }
}

/// A text element keeps at most its shape cap of painted shapes; the shapes past it are encoded for
/// each frame and still draw what a renderer without the cap draws, and the kept shapes stay
/// resident.
TEST_F(GeodeDocumentResidencyTest, TextShapesPastTheCapDrawFromPerFrameEncodes) {
  constexpr std::size_t kCap = 2;
  SVGDocument document = ParseText(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" width="200" height="200"
         font-family="Noto Sans" font-size="30">
      <linearGradient id="g"><stop offset="0" stop-color="#c02050"/>
        <stop offset="1" stop-color="#20a050"/></linearGradient>
      <text id="t" x="8" y="60" fill="url(#g)">ABCDEF</text>
    </svg>)svg");
  RendererGeode uncapped(first_);
  uncapped.draw(document);
  const std::size_t shapes = uncapped.textShapeResidencyForTesting(document).shapes;
  ASSERT_THAT(shapes, Gt(kCap)) << "Premise: the text paints more shapes than the cap";

  SVGDocument capped = ParseText(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" width="200" height="200"
         font-family="Noto Sans" font-size="30">
      <linearGradient id="g"><stop offset="0" stop-color="#c02050"/>
        <stop offset="1" stop-color="#20a050"/></linearGradient>
      <text id="t" x="8" y="60" fill="url(#g)">ABCDEF</text>
    </svg>)svg");
  RendererGeode renderer(first_);
  renderer.setTextShapeLimitForTesting(kCap);
  renderer.draw(capped);
  for (int frame = 2; frame <= 3; ++frame) {
    SCOPED_TRACE(testing::Message() << "frame " << frame);
    renderer.draw(capped);
    EXPECT_THAT(renderer.lastFrameTimings().counters.pathEncodes, Eq(shapes - kCap))
        << "only the shapes past the cap may encode on an unchanged frame";
    EXPECT_THAT(renderer.textShapeResidencyForTesting(capped).shapes, Eq(kCap));
  }
  uncapped.draw(document);
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), uncapped.takeSnapshot(),
                                       "text_shapes_past_the_cap",
                                       editor::tests::PixelmatchIdentityParams());
}

/// Painted text shapes are charged to the document's cache budget; shapes an element no longer
/// paints release their charge at its next draw; their residence on a device that goes stops
/// counting against the document; and the rest goes with the document.
TEST_F(GeodeDocumentResidencyTest, TextShapesGoWithTheirElementDeviceAndDocument) {
  const int64_t firstBaseline = first_->liveResidentBytesForTesting();
  {
    SVGDocument document = ParseText(kPaintedTextSvg);
    RendererGeode onFirst(first_);
    onFirst.draw(document);
    const std::shared_ptr<geode::GeodeDocumentGeometryBudget> budget = DocumentBudgetOf(document);
    ASSERT_THAT(budget, NotNull());
    const RendererGeode::TextShapeResidency kept = onFirst.textShapeResidencyForTesting(document);
    ASSERT_THAT(kept.shapes, Gt(0u));
    EXPECT_THAT(kept.chargedBytes, Gt(0u)) << "the kept shapes must be charged to the document";
    const uint64_t cacheBytes = budget->cacheBytes();
    const uint64_t firstShare = budget->residentBytes();
    ASSERT_THAT(cacheBytes, Ge(kept.chargedBytes));

    {
      RendererGeode onSecond(second_);
      onSecond.draw(document);
      EXPECT_THAT(onSecond.textShapeResidencyForTesting(document).shapes, Eq(kept.shapes))
          << "the second device keeps shapes of its own";
    }
    ASSERT_THAT(budget->residentBytes(), Gt(firstShare));
    second_.reset();
    onFirst.draw(document);
    EXPECT_THAT(budget->residentBytes(), Eq(firstShare))
        << "the text residence of a device that went must stop counting against the document";
    EXPECT_THAT(budget->cacheBytes(), Eq(cacheBytes))
        << "an unchanged frame keeps every shape it cached, and caches nothing more";

    // Solid glyph fills draw from the glyph cache, so the first element stops painting shapes of
    // its own, and its next draw drops them and their charge.
    const RendererGeode::TextShapeResidency before = onFirst.textShapeResidencyForTesting(document);
    SetAttributeOf(document, "#fills", "fill", "#000");
    SetAttributeOf(document, "#b", "fill", "#000");
    onFirst.draw(document);
    const RendererGeode::TextShapeResidency after = onFirst.textShapeResidencyForTesting(document);
    ASSERT_THAT(after.shapes, testing::Lt(before.shapes));
    const uint64_t releasedCharge = before.chargedBytes - after.chargedBytes;
    EXPECT_THAT(releasedCharge, Gt(0u));
    EXPECT_THAT(budget->cacheBytes(), testing::Le(cacheBytes - releasedCharge))
        << "shapes an element no longer paints must give back what they charged";
  }
  EXPECT_THAT(first_->liveResidentBytesForTesting(), Eq(firstBaseline))
      << "the text residence must be released with the document";
}

/// An offscreen pass on the same device inside an open frame that drew painted text draws the same
/// text at another scale. The pass must not replace or free shapes the outer frame's recorded draws
/// read: the outer frame still draws what a fresh renderer draws.
TEST_F(GeodeDocumentResidencyTest, NestedPassLeavesTheTextShapesAnOuterFrameDrew) {
  SVGDocument document = ParseText(kPaintedTextSvg);
  SVGDocument reference = ParseText(kPaintedTextSvg);
  RendererGeode fresh(first_);
  fresh.draw(reference);
  const RendererBitmap expected = fresh.takeSnapshot();

  RendererGeode outer(first_);
  outer.draw(document);  // The shapes exist before the frame under test.
  const RenderViewport viewport = DocumentViewport();
  {
    const DocumentWriteAccess access = document.writeAccess();
    outer.beginFrame(viewport);
    RendererDriver outerDriver(outer);
    outerDriver.drawDocumentIntoCurrentFrame(document, viewport, Transform2d());
    const std::unique_ptr<RendererInterface> inner = outer.createOffscreenInstance();
    ASSERT_THAT(inner, NotNull());
    inner->beginFrame(viewport);
    RendererDriver innerDriver(*inner);
    innerDriver.drawDocumentIntoCurrentFrame(document, viewport, Transform2d::Scale(3.0));
    inner->endFrame();
    outer.endFrame();
  }
  editor::tests::CompareBitmapToBitmap(outer.takeSnapshot(), expected,
                                       "nested_pass_leaves_text_shapes",
                                       editor::tests::PixelmatchIdentityParams());
  // The pass drew from per-frame encodes, so the outer renderer's shapes are still its own.
  outer.draw(document);
  EXPECT_THAT(outer.lastFrameTimings().counters.pathEncodes, Eq(0u))
      << "the offscreen pass replaced shapes the outer renderer keeps";
}

/// The same, for text whose shapes are first kept inside the frame under test: the frame that
/// creates the element's shapes claims them as it creates them, so the offscreen pass inside it
/// draws from per-frame encodes, and the outer renderer's next unchanged frame encodes nothing.
TEST_F(GeodeDocumentResidencyTest, NestedPassLeavesTheTextShapesTheOuterFrameJustKept) {
  SVGDocument document = ParseText(kPaintedTextSvg);
  SVGDocument reference = ParseText(kPaintedTextSvg);
  RendererGeode fresh(first_);
  fresh.draw(reference);
  const RendererBitmap expected = fresh.takeSnapshot();

  RendererGeode outer(first_);
  const RenderViewport viewport = DocumentViewport();
  {
    const DocumentWriteAccess access = document.writeAccess();
    outer.beginFrame(viewport);
    RendererDriver outerDriver(outer);
    outerDriver.drawDocumentIntoCurrentFrame(document, viewport, Transform2d());
    ASSERT_THAT(outer.textShapeResidencyForTesting(document).shapes, Gt(0u))
        << "Premise: the frame under test keeps the text's first shapes";
    const std::unique_ptr<RendererInterface> inner = outer.createOffscreenInstance();
    ASSERT_THAT(inner, NotNull());
    inner->beginFrame(viewport);
    RendererDriver innerDriver(*inner);
    innerDriver.drawDocumentIntoCurrentFrame(document, viewport, Transform2d::Scale(3.0));
    inner->endFrame();
    outer.endFrame();
  }
  editor::tests::CompareBitmapToBitmap(outer.takeSnapshot(), expected,
                                       "nested_pass_leaves_just_kept_text_shapes",
                                       editor::tests::PixelmatchIdentityParams());
  outer.draw(document);
  EXPECT_THAT(outer.lastFrameTimings().counters.pathEncodes, Eq(0u))
      << "the offscreen pass replaced shapes the outer frame had just kept";
}

TEST_F(GeodeSharedRootResidencyTest, EachRetirementOutlivesTheDeviceItReleasesInto) {
  // A retirement destroyed before its device would let a document destroyed on another thread
  // meanwhile drop that device's handles in place, into tables the device's own thread is using.
  EXPECT_THAT(logical_->retirementOutlivesOwnedRuntimeDeviceForTesting(), IsTrue());
  EXPECT_THAT(root_->physicalDeviceOwner()->rootRetirementOutlivesRootDeviceForTesting(), IsTrue());
}

TEST_F(GeodeSharedRootResidencyTest, TheEditorsTwoContextsShareOneDocumentOnTwoThreads) {
  SVGDocument document = ParseShapes();
  // The render worker draws through the root context, the UI through the logical one.
  DrawOnTwoThreads(/*worker=*/root_, /*ui=*/logical_, document);
}

TEST_F(GeodeSharedRootResidencyTest, TheEditorsTwoContextsShareOneTextDocumentOnTwoThreads) {
  SVGDocument document = ParseText();
  DrawOnTwoThreads(/*worker=*/root_, /*ui=*/logical_, document);
}

TEST_F(GeodeSharedRootResidencyTest, AContextGoesWhileAnotherThreadDestroysADocumentItDrew) {
  std::optional<SVGDocument> document = ParseShapes();
  {
    RendererGeode onRoot(root_);
    onRoot.draw(*document);
    RendererGeode onLogical(logical_);
    onLogical.draw(*document);
  }

  // One thread lets the logical context go while another destroys the document holding its
  // residence: the document's slabs retire into the logical context's retirement as it closes.
  std::atomic<int> started = 0;
  const auto startTogether = [&started] {
    started.fetch_add(1, std::memory_order_acq_rel);
    while (started.load(std::memory_order_acquire) < 2) {
      std::this_thread::yield();
    }
  };
  std::thread contextGoes([&] {
    startTogether();
    logical_.reset();
  });
  std::thread documentGoes([&] {
    startTogether();
    document.reset();
  });
  contextGoes.join();
  documentGoes.join();

  // The root context, which drew the same document, is unaffected.
  RendererGeode onRoot(root_);
  SVGDocument next = ParseShapes();
  onRoot.draw(next);
  EXPECT_THAT(onRoot.deviceLost(), IsFalse());
  EXPECT_THAT(onRoot.takeSnapshot().empty(), IsFalse());
}

TEST_F(GeodeSharedRootResidencyTest, TheRootContextGoingLeavesALogicalContextDrawing) {
  SVGDocument document = ParseShapes();
  const std::shared_ptr<geode::GeodePhysicalDeviceOwner> owner = root_->physicalDeviceOwner();
  {
    RendererGeode onRoot(root_);
    onRoot.draw(document);
  }
  RendererGeode onLogical(logical_);
  (void)DrawAndMeasure(onLogical, document);
  (void)DrawAndMeasure(onLogical, document);
  const ResidencyWork steady = DrawAndMeasure(onLogical, document);

  // The root context goes; the root device stays, held by the owner the logical context keeps.
  root_.reset();
  EXPECT_THAT(DrawAndMeasure(onLogical, document), Eq(steady))
      << "the logical context's residence is its own";
  EXPECT_THAT(onLogical.deviceLost(), IsFalse());

  // That draw dropped the gone context's residence. Its handles wait in the retirement the owner
  // holds, and go only with the owner, after the root device.
  EXPECT_THAT(owner->rootDeviceHandleRetirement()->closed(), IsTrue());
  EXPECT_THAT(owner->rootDeviceHandleRetirement()->heldCountsForTesting().buffers, Gt(0u));
}

}  // namespace
}  // namespace donner::svg
