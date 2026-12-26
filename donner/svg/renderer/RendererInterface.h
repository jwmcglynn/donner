#pragma once
/// @file

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/EcsRegistry_fwd.h"
#include "donner/base/FillRule.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/Path.h"
#include "donner/base/RcString.h"
#include "donner/base/RelativeLengthMetrics.h"
#include "donner/base/SmallVector.h"
#include "donner/base/Transform.h"
#include "donner/base/Utils.h"
#include "donner/base/Vector2.h"
#include "donner/css/Color.h"
#include "donner/css/FontFace.h"
#include "donner/css/MediaEnvironment.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/components/filter/FilterEffect.h"
#include "donner/svg/components/filter/FilterGraph.h"
#include "donner/svg/components/style/StylePassScheduler.h"
#include "donner/svg/components/text/ComputedTextComponent.h"
#include "donner/svg/core/ColorInterpolation.h"
#include "donner/svg/core/Direction.h"
#include "donner/svg/core/ImageRendering.h"
#include "donner/svg/core/LengthAdjust.h"
#include "donner/svg/core/MaskType.h"
#include "donner/svg/core/MixBlendMode.h"
#include "donner/svg/core/TextAnchor.h"
#include "donner/svg/core/TextDecoration.h"
#include "donner/svg/core/WritingMode.h"
#include "donner/svg/renderer/PixelFormatUtils.h"
#include "donner/svg/renderer/RendererImage.h"
#include "donner/svg/renderer/StrokeParams.h"
#include "donner/svg/resources/ImageResource.h"

namespace donner::svg {

class SVGDocument;
struct PreparedTextDraw;
class OpenTypeSvgGlyphSelector;

/// Porter-Duff compositing operator for CSS Masking 1 `mask-composite` layers.
enum class MaskCompositeMode : uint8_t {
  Add,        ///< Source over destination (`src + dst * (1 - src)`).
  Subtract,   ///< Source out destination (`src * (1 - dst)`).
  Intersect,  ///< Source in destination (`src * dst`).
  Exclude,    ///< Source xor destination (`src * (1 - dst) + dst * (1 - src)`).
};

/**
 * Describes the viewport for a render pass.
 */
struct RenderViewport {
  /// Logical size in CSS/SVG units after layout.
  Vector2d size = Vector2d::Zero();
  /// Device pixel ratio used to map logical coordinates to device pixels.
  double devicePixelRatio = 1.0;
};

/**
 * Bounded CPU-blocks-on-GPU wait that exceeded its deadline and caused a
 * renderer backend to declare its device lost.
 *
 * Backend-neutral mirror of the GPU backend's own wait vocabulary, so a
 * consumer of \ref RendererReadbackStats can distinguish the two very
 * different hangs without depending on a graphics API. Backends that never
 * block on the GPU always report \ref GpuWaitTimeoutSite::None.
 */
enum class GpuWaitTimeoutSite : uint8_t {
  /// No bounded wait has timed out. A device reported lost with this site was
  /// reported by the driver, not by a deadline. This is a positive claim, so
  /// never use it as a fallback for a site that could not be translated - see
  /// \ref GpuWaitTimeoutSite::Unknown.
  None,
  /// A buffer-map wait for GPU-to-CPU readback.
  ReadbackMap,
  /// A wait for the GPU queue to drain.
  QueueIdle,
  /// A present's wait for its frame's own work before the frame is shown.
  Present,
  /// A backend wait this build cannot name. Reported rather than folded into
  /// \ref GpuWaitTimeoutSite::None so a report never claims the driver declared a loss that one of
  /// the backend's own deadlines actually did.
  Unknown,
};

/**
 * Aggregate diagnostics for CPU readbacks run by a renderer and any
 * offscreen instances that share its backend device, plus the device-health
 * outcome those readbacks observed.
 */
struct RendererReadbackStats {
  /// Readback buffer-map waits run since the last consume, including waits that were cancelled
  /// or timed out.
  int count = 0;
  /// Bounded wait iterations those readbacks ran. A wait cancelled or past its deadline before
  /// its first iteration adds none.
  int pollIterations = 0;
  /// True when any of those waits blocked on the map's completion event rather than only
  /// polling for it.
  bool usedTimedWaitAny = false;
  /// True once the backend device has been declared lost. Sticky: a device
  /// that hangs never recovers, and a caller whose frame produced nothing has
  /// no other evidence to report.
  bool deviceLost = false;
  /// Which bounded wait declared that loss, when a deadline did.
  GpuWaitTimeoutSite timedOutWaitSite = GpuWaitTimeoutSite::None;
  /// Wall time that wait spent before giving up, in milliseconds. Zero while
  /// \ref timedOutWaitSite is \ref GpuWaitTimeoutSite::None.
  int timedOutWaitMs = 0;
  /// Capture cancellation and total-budget expiry, independent of device loss.
  std::uint64_t captureCancellations = 0;
  std::uint64_t captureTimeouts = 0;
  /// Readback-only contexts and the allocation/submission work they performed.
  std::uint64_t contextCreates = 0;
  std::uint64_t bufferCreates = 0;
  std::uint64_t textureCreates = 0;
  std::uint64_t bindgroupCreates = 0;
  std::uint64_t submits = 0;
  /// Idle pooled readback sets and their logical backing bytes.
  std::uint64_t poolEntries = 0;
  std::uint64_t poolBytes = 0;
  /// Bytes of this renderer's released textures still resident because another context still
  /// reads them. Allocation accounting no longer counts them, so a working set adds these.
  std::uint64_t sharedTextureTailBytes = 0;
};

/** Aggregate budget for render targets, layers, masks, clips, and pattern tiles. */
class RendererSurfaceBudget {
public:
  /// Default upper bound on aggregate surface storage.
  static constexpr std::uint64_t kMaximumBytes = 256ULL * 1024 * 1024;
  /// Default upper bound on concurrently reserved surfaces.
  static constexpr std::size_t kMaximumSurfaces = 256;

  /// Per-frame limits, including any tighter limits installed by a test.
  struct Limits {
    std::uint64_t bytes = kMaximumBytes;      ///< Maximum aggregate surface bytes.
    std::size_t surfaces = kMaximumSurfaces;  ///< Maximum active surface count.
  };

  /// Clears usage counters and the sticky rejection state for a new frame.
  void reset() {
    bytes_ = 0;
    peakBytes_ = 0;
    surfaces_ = 0;
    rejected_ = false;
    refusedRequestBytes_ = 0;
  }

  /// Reserves matching surfaces; invalid dimensions or exhausted capacity latch rejection.
  [[nodiscard]] bool reserve(int width, int height, std::size_t surfaceCount = 1,
                             std::uint64_t bytesPerPixel = 4) {
    if (rejected_) {
      return false;
    }
    if (width < 0 || height < 0 || bytesPerPixel == 0 || surfaces_ > limits_.surfaces ||
        surfaceCount > limits_.surfaces - surfaces_) {
      rejected_ = true;
      return false;
    }
    if (width == 0 || height == 0 || surfaceCount == 0) {
      return true;
    }

    const std::uint64_t pixelWidth = static_cast<std::uint64_t>(width);
    const std::uint64_t pixelHeight = static_cast<std::uint64_t>(height);
    if (pixelWidth > limits_.bytes / pixelHeight ||
        pixelWidth * pixelHeight > limits_.bytes / bytesPerPixel ||
        pixelWidth * pixelHeight * bytesPerPixel > limits_.bytes / surfaceCount) {
      rejected_ = true;
      refusedRequestBytes_ = std::numeric_limits<std::uint64_t>::max();
      return false;
    }
    const std::uint64_t byteCount = pixelWidth * pixelHeight * bytesPerPixel * surfaceCount;
    if (bytes_ > limits_.bytes || byteCount > limits_.bytes - bytes_) {
      rejected_ = true;
      refusedRequestBytes_ = byteCount;
      return false;
    }

    bytes_ += byteCount;
    peakBytes_ = std::max(peakBytes_, bytes_);
    surfaces_ += surfaceCount;
    return true;
  }

  /// Tests additional capacity without changing counters or latching a rejection.
  /// @param bytes Additional allocation bytes. @param surfaces Additional texture count.
  [[nodiscard]] bool canReserveBytes(std::uint64_t bytes, std::size_t surfaces) const {
    return !rejected_ && bytes_ <= limits_.bytes && bytes <= limits_.bytes - bytes_ &&
           surfaces_ <= limits_.surfaces && surfaces <= limits_.surfaces - surfaces_;
  }

  /// Releases surfaces after their last submitted GPU use, restoring active-capacity accounting.
  [[nodiscard]] bool release(int width, int height, std::size_t surfaceCount = 1,
                             std::uint64_t bytesPerPixel = 4) {
    if (width < 0 || height < 0 || bytesPerPixel == 0) {
      rejected_ = true;
      return false;
    }
    if (width == 0 || height == 0 || surfaceCount == 0) {
      return true;
    }

    const std::uint64_t pixelWidth = static_cast<std::uint64_t>(width);
    const std::uint64_t pixelHeight = static_cast<std::uint64_t>(height);
    if (pixelWidth > limits_.bytes / pixelHeight ||
        pixelWidth * pixelHeight > limits_.bytes / bytesPerPixel ||
        pixelWidth * pixelHeight * bytesPerPixel > limits_.bytes / surfaceCount) {
      rejected_ = true;
      return false;
    }
    const std::uint64_t byteCount = pixelWidth * pixelHeight * bytesPerPixel * surfaceCount;
    if (surfaceCount > surfaces_ || byteCount > bytes_) {
      rejected_ = true;
      return false;
    }

    bytes_ -= byteCount;
    surfaces_ -= surfaceCount;
    return true;
  }

  /// Bytes currently reserved by active surfaces.
  [[nodiscard]] std::uint64_t bytes() const { return bytes_; }
  /// The frame's limits, including any tighter limits a test installed.
  [[nodiscard]] Limits limits() const { return limits_; }
  /// Most bytes reserved at once since the last \ref reset.
  [[nodiscard]] std::uint64_t peakBytes() const { return peakBytes_; }
  /// Number of active reserved surfaces.
  [[nodiscard]] std::size_t surfaces() const { return surfaces_; }
  /// Whether a reservation or release has failed in this frame.
  [[nodiscard]] bool rejected() const { return rejected_; }
  /// Bytes the reservation that latched this frame's refusal asked for (saturated when the request
  /// alone overflows the limit), or zero when no byte limit refused it.
  [[nodiscard]] std::uint64_t refusedRequestBytes() const { return refusedRequestBytes_; }
  /// The aggregate byte limit.
  [[nodiscard]] std::uint64_t limitBytes() const { return limits_.bytes; }

  /// Tightens limits for a test without raising an existing limit.
  void setLimitsForTesting(Limits limits) {
    limits_.bytes = std::min(limits_.bytes, limits.bytes);
    limits_.surfaces = std::min(limits_.surfaces, limits.surfaces);
  }

  /// Sets the limits for a test to \p limits, clamped to the production defaults: unlike
  /// \ref setLimitsForTesting it may raise a limit a test lowered earlier, but never above
  /// \ref kMaximumBytes or \ref kMaximumSurfaces.
  void replaceLimitsWithinDefaultsForTesting(Limits limits) {
    limits_.bytes = std::min(limits.bytes, kMaximumBytes);
    limits_.surfaces = std::min(limits.surfaces, kMaximumSurfaces);
  }

private:
  Limits limits_;
  std::uint64_t refusedRequestBytes_ = 0;
  std::uint64_t bytes_ = 0;
  std::uint64_t peakBytes_ = 0;
  std::size_t surfaces_ = 0;
  bool rejected_ = false;
};

namespace renderer_detail {

/// Revision identity of one document whose state contributes to a prepared filter image.
struct RendererFilterImageDocumentRevision {
  /// Weak document identity; cache entries never retain referenced documents.
  std::weak_ptr<const void> document;
  std::uint64_t mutation = 0;   //!< DOM, animation-time and canvas mutation revision.
  std::uint64_t fonts = 0;      //!< Resolved font resource revision.
  std::uint64_t hostFonts = 0;  //!< Font overlay borrowed by this occurrence.
  std::uint64_t resources = 0;  //!< Resource loader and processing-policy generation.

  /// Whether the source document has been destroyed.
  [[nodiscard]] bool expired() const { return document.expired(); }

  /// Same live document and revisions.
  [[nodiscard]] bool matches(const RendererFilterImageDocumentRevision& other) const {
    return !document.owner_before(other.document) && !other.document.owner_before(document) &&
           mutation == other.mutation && fonts == other.fonts && hostFonts == other.hostFonts &&
           resources == other.resources;
  }
};

/// Complete conservative identity of a renderer-prepared feImage raster.
struct RendererFilterImageCacheKey {
  /// Referenced source whose rendered pixels the cache holds.
  enum class Kind : std::uint8_t { SvgDocument, Fragment };

  Kind kind = Kind::Fragment;                  //!< SVG document or same-document fragment.
  bool textureCompositing = false;             //!< GPU texture form rather than CPU pixels.
  RendererFilterImageDocumentRevision host;    //!< Document containing the filtered element.
  RendererFilterImageDocumentRevision source;  //!< Document whose content is rasterized.
  std::uint64_t hostIdentity = 0;              //!< Filtered element owning this occurrence.
  std::uint64_t sourceIdentity = 0;            //!< Referenced root or fragment target.
  /// Live render-tree root of a fragment, including the entity generation. A missing
  /// branch cannot match a retained raster even if its target has not been edited.
  std::optional<std::uint64_t> fragmentRoot;
  Vector2i rasterSize = Vector2i::Zero();        //!< Prepared pixel extent.
  Vector2i windowOffset = Vector2i::Zero();      //!< Fragment window origin in canvas pixels.
  Vector2i windowSize = Vector2i::Zero();        //!< Unscaled fragment or SVG viewport extent.
  Transform2d sourceUserFromPixel;               //!< Referenced user space from raster pixels.
  Vector2d userToPixelScale = Vector2d::Zero();  //!< Filter graph scale.
  PreserveAspectRatio preserveAspectRatio =
      PreserveAspectRatio::Default();  //!< SVG-document viewport placement.
  /// What the media queries of the source are evaluated against. The viewport of an SVG document is
  /// the primitive subregion in user units, which \ref rasterSize does not determine.
  css::MediaEnvironment media;
  std::vector<RendererFilterImageDocumentRevision> activeDocuments;  //!< Recursion context.
  std::vector<std::uint64_t> activeFragments;                        //!< Fragment recursion chain.

  /// Whether any document identity needed to validate this raster has expired.
  [[nodiscard]] bool expired() const {
    return host.expired() || source.expired() ||
           std::ranges::any_of(activeDocuments, [](const auto& value) { return value.expired(); });
  }

  /// Exact cache identity; approximate transforms could reuse pixels from another raster window.
  [[nodiscard]] bool matches(const RendererFilterImageCacheKey& other) const {
    if (kind != other.kind || textureCompositing != other.textureCompositing ||
        !host.matches(other.host) || !source.matches(other.source) ||
        hostIdentity != other.hostIdentity || sourceIdentity != other.sourceIdentity ||
        fragmentRoot != other.fragmentRoot || rasterSize != other.rasterSize ||
        windowOffset != other.windowOffset || windowSize != other.windowSize ||
        sourceUserFromPixel != other.sourceUserFromPixel ||
        userToPixelScale != other.userToPixelScale ||
        !(preserveAspectRatio == other.preserveAspectRatio) || !(media == other.media) ||
        activeFragments != other.activeFragments ||
        activeDocuments.size() != other.activeDocuments.size()) {
      return false;
    }
    for (std::size_t i = 0; i < activeDocuments.size(); ++i) {
      if (!activeDocuments[i].matches(other.activeDocuments[i])) {
        return false;
      }
    }
    return true;
  }

  /// Same logical reference and backend form, irrespective of revision or raster window.
  [[nodiscard]] bool sameSubject(const RendererFilterImageCacheKey& other) const {
    return kind == other.kind && textureCompositing == other.textureCompositing &&
           !host.document.owner_before(other.host.document) &&
           !other.host.document.owner_before(host.document) &&
           !source.document.owner_before(other.source.document) &&
           !other.source.document.owner_before(source.document) &&
           hostIdentity == other.hostIdentity && sourceIdentity == other.sourceIdentity;
  }
};

/// Cached raster payload in the same CPU or GPU form a prepared FilterGraph consumes.
struct RendererFilterPreparedImage {
  std::shared_ptr<const std::vector<std::uint8_t>> pixels;
  std::shared_ptr<const RendererTextureSnapshot> texture;
  int width = 0;
  int height = 0;

  [[nodiscard]] bool empty() const {
    return width <= 0 || height <= 0 ||
           ((pixels == nullptr || pixels->empty()) && texture == nullptr);
  }
};

}  // namespace renderer_detail

/// Per-frame aggregate budget for CPU rasterization of CSS mask image layers, shared across
/// nested sub-documents and compositor tile drivers within one renderer family.
struct RendererCssMaskRasterWorkBudget {
  /// Default aggregate work ceiling per frame (`pixels * stopCount`).
  static constexpr std::uint64_t kMaxWorkUnitsPerFrame = 16ULL * 1024 * 1024;
  /// Default aggregate replayed `<mask>` subtree instance ceiling per frame across multi-layer
  /// mask stacks, bounding `hosts * layers * maskShapes` amplification (including snapshot
  /// capture).
  static constexpr std::uint64_t kMaxMaskReplayInstancesPerFrame = 64ULL * 1024;

  std::uint64_t remainingUnits = kMaxWorkUnitsPerFrame;  ///< Remaining work units in this frame.
  bool exhausted = false;                                ///< Latched true after a rejected reserve.
  /// Remaining `<mask>` subtree instance replays permitted in this frame.
  std::uint64_t remainingMaskReplayInstances = kMaxMaskReplayInstancesPerFrame;
  /// Latched true after a rejected mask-replay reservation.
  bool maskReplayExhausted = false;

  /// Reset the budget for a new top-level frame.
  void reset() {
    remainingUnits = kMaxWorkUnitsPerFrame;
    exhausted = false;
    remainingMaskReplayInstances = kMaxMaskReplayInstancesPerFrame;
    maskReplayExhausted = false;
  }

  /// Reserve \p units of CPU mask rasterization work, returning false and latching exhaustion if
  /// the frame budget would be exceeded.
  bool reserve(std::uint64_t units) {
    if (exhausted || units > remainingUnits) {
      exhausted = true;
      remainingUnits = 0;
      return false;
    }
    remainingUnits -= units;
    return true;
  }

  /// Reserve \p instanceCount replayed `<mask>` subtree instances, returning false and latching
  /// exhaustion if the frame replay budget would be exceeded.
  bool reserveMaskReplay(std::uint64_t instanceCount) {
    if (maskReplayExhausted || instanceCount > remainingMaskReplayInstances) {
      maskReplayExhausted = true;
      remainingMaskReplayInstances = 0;
      return false;
    }
    remainingMaskReplayInstances -= instanceCount;
    return true;
  }
};

/**
 * Aggregate filter preparation budget and bounded prepared-image cache for one renderer family.
 *
 * The renderer family owns cached payloads. Document identities in keys are
 * weak, while a backend texture snapshot retains the device needed to retire its backing safely.
 */
class RendererFilterPreparationBudget {
public:
  /// Maximum filter graph attempts in one frame.
  static constexpr std::size_t kMaximumGraphs =
      components::FilterExecutionBudget::kMaximumExecutions;
  /// Maximum aggregate nodes across those graph attempts.
  static constexpr std::size_t kMaximumNodes =
      kMaximumGraphs * components::kMaximumFilterGraphNodes;
  /// Maximum aggregate source-image bytes prepared in one frame.
  static constexpr std::uint64_t kMaximumImageBytes = 4ULL * 1024 * 1024;
  /// Maximum aggregate source-image materialization bytes.
  static constexpr std::uint64_t kMaximumMaterializationBytes = 2 * kMaximumImageBytes;
  /// Maximum aggregate retained filter payload bytes.
  static constexpr std::uint64_t kMaximumPayloadBytes = 16ULL * 1024 * 1024;
  /// Maximum entities introduced while preparing shadow/filter resources.
  static constexpr std::size_t kMaximumShadowEntities = 4096;
  /// Prepared image bytes retained across frames by one renderer family.
  static constexpr std::uint64_t kMaximumCachedImageBytes = kMaximumImageBytes;
  /// Entry ceiling independent of byte size, bounding tiny-raster lookup and pruning work.
  static constexpr std::size_t kMaximumCachedImages = 128;

  /// Per-frame capacity for filter preparation.
  struct Limits {
    std::size_t graphs = kMaximumGraphs;            ///< Graph attempts.
    std::size_t nodes = kMaximumNodes;              ///< Total graph nodes.
    std::uint64_t imageBytes = kMaximumImageBytes;  ///< Source-image bytes.
    std::uint64_t materializationBytes =
        kMaximumMaterializationBytes;                     ///< Materialized image bytes.
    std::uint64_t payloadBytes = kMaximumPayloadBytes;    ///< Retained payload bytes.
    std::size_t shadowEntities = kMaximumShadowEntities;  ///< Shadow entities.
  };

  /// Clears per-frame counters and the sticky rejection state.
  void reset() {
    pruneCachedImages();
    attempts_ = 0;
    graphs_ = 0;
    nodes_ = 0;
    imageBytes_ = 0;
    materializationBytes_ = 0;
    payloadBytes_ = 0;
    shadowEntities_ = 0;
    rejected_ = false;
    cacheHits_ = 0;
    cacheMisses_ = 0;
  }

  /// Number of exact prepared-image cache hits in this frame.
  [[nodiscard]] std::uint64_t cacheHits() const { return cacheHits_; }
  /// Number of prepared-image cache misses in this frame.
  [[nodiscard]] std::uint64_t cacheMisses() const { return cacheMisses_; }
  /// Bytes retained by the prepared-image cache.
  [[nodiscard]] std::uint64_t cachedImageBytes() const { return cachedImageBytes_; }
  /// Tighten the prepared-image cache byte limit and evict to it.
  void setCachedImageLimitForTesting(std::uint64_t bytes) {
    cachedImageLimitBytes_ = std::min(cachedImageLimitBytes_, bytes);
    pruneCachedImages();
    while (!cachedImages_.empty() && cachedImageBytes_ > cachedImageLimitBytes_) {
      const auto oldest = std::ranges::min_element(cachedImages_, {},
                                                   [](const auto& entry) { return entry.lastUse; });
      cachedImageBytes_ -= oldest->bytes;
      cachedImages_.erase(oldest);
    }
  }

  /// Records one graph attempt, or latches rejection when the attempt cap is exhausted.
  [[nodiscard]] bool beginGraph() {
    if (rejected_ || attempts_ >= limits_.graphs) {
      rejected_ = true;
      return false;
    }
    ++attempts_;
    return true;
  }

  /// Reserves graph nodes and counts a prepared graph on success.
  [[nodiscard]] bool reserveNodes(std::size_t count) {
    if (!reserveCounter(nodes_, count, limits_.nodes)) {
      return false;
    }
    ++graphs_;
    return true;
  }

  /// Reserves source-image bytes against the aggregate image limit.
  [[nodiscard]] bool reserveImageBytes(std::uint64_t count) {
    return reserveCounter(imageBytes_, count, limits_.imageBytes);
  }

  /// Reserves bytes for source-image materialization.
  [[nodiscard]] bool reserveMaterializationBytes(std::uint64_t count) {
    return reserveCounter(materializationBytes_, count, limits_.materializationBytes);
  }

  /// Reserves retained filter payload bytes.
  [[nodiscard]] bool reservePayloadBytes(std::uint64_t count) {
    return reserveCounter(payloadBytes_, count, limits_.payloadBytes);
  }

  /// Reserves entities created while preparing filter shadows.
  [[nodiscard]] bool reserveShadowEntities(std::size_t count) {
    return reserveCounter(shadowEntities_, count, limits_.shadowEntities);
  }

  /// Number of graph attempts in this frame.
  [[nodiscard]] std::size_t attempts() const { return attempts_; }
  /// Number of graphs whose nodes were successfully reserved.
  [[nodiscard]] std::size_t graphs() const { return graphs_; }
  /// Aggregate reserved graph nodes.
  [[nodiscard]] std::size_t nodes() const { return nodes_; }
  /// Aggregate reserved source-image bytes.
  [[nodiscard]] std::uint64_t imageBytes() const { return imageBytes_; }
  /// Aggregate reserved materialized-image bytes.
  [[nodiscard]] std::uint64_t materializationBytes() const { return materializationBytes_; }
  /// Aggregate reserved filter payload bytes.
  [[nodiscard]] std::uint64_t payloadBytes() const { return payloadBytes_; }
  /// Aggregate reserved shadow entities.
  [[nodiscard]] std::size_t shadowEntities() const { return shadowEntities_; }
  /// Whether a capacity check has failed in this frame.
  [[nodiscard]] bool rejected() const { return rejected_; }
  /// Source-image bytes that can still be reserved in this frame; zero once a check has failed.
  [[nodiscard]] std::uint64_t remainingImageBytes() const {
    return rejected_ || imageBytes_ >= limits_.imageBytes ? 0 : limits_.imageBytes - imageBytes_;
  }

  /// Tightens test limits without raising any existing capacity.
  void setLimitsForTesting(Limits limits) {
    limits_.graphs = std::min(limits_.graphs, limits.graphs);
    limits_.nodes = std::min(limits_.nodes, limits.nodes);
    limits_.imageBytes = std::min(limits_.imageBytes, limits.imageBytes);
    limits_.materializationBytes =
        std::min(limits_.materializationBytes, limits.materializationBytes);
    limits_.payloadBytes = std::min(limits_.payloadBytes, limits.payloadBytes);
    limits_.shadowEntities = std::min(limits_.shadowEntities, limits.shadowEntities);
  }

private:
  friend class RendererDriver;
  friend struct RendererFilterPreparationBudgetTestAccess;

  using RendererFilterImageCacheKey = renderer_detail::RendererFilterImageCacheKey;
  using RendererFilterPreparedImage = renderer_detail::RendererFilterPreparedImage;

  /// Return a prepared image with exactly @p key, or no value on a miss.
  std::optional<RendererFilterPreparedImage> findCachedImage(
      const RendererFilterImageCacheKey& key) {
    pruneCachedImages();
    const auto found = std::ranges::find_if(
        cachedImages_, [&](const auto& entry) { return entry.key.matches(key); });
    if (found == cachedImages_.end()) {
      std::erase_if(cachedImages_, [&](const CachedImageEntry& entry) {
        if (!entry.key.sameSubject(key)) {
          return false;
        }
        cachedImageBytes_ -= entry.bytes;
        return true;
      });
      ++cacheMisses_;
      return std::nullopt;
    }
    found->lastUse = ++cacheTick_;
    ++cacheHits_;
    return found->image;
  }

  /// Retain @p image under @p key, evicting least-recently-used entries to the cache limits.
  void storeCachedImage(RendererFilterImageCacheKey key, RendererFilterPreparedImage image,
                        std::uint64_t bytes) {
    if (image.empty() || bytes == 0 || bytes > cachedImageLimitBytes_) {
      return;
    }
    pruneCachedImages();
    std::erase_if(cachedImages_, [&](const CachedImageEntry& entry) {
      if (!entry.key.sameSubject(key)) {
        return false;
      }
      cachedImageBytes_ -= entry.bytes;
      return true;
    });
    while (!cachedImages_.empty() && (cachedImages_.size() >= kMaximumCachedImages ||
                                      bytes > cachedImageLimitBytes_ - cachedImageBytes_)) {
      const auto oldest = std::ranges::min_element(cachedImages_, {},
                                                   [](const auto& entry) { return entry.lastUse; });
      cachedImageBytes_ -= oldest->bytes;
      cachedImages_.erase(oldest);
    }
    cachedImageBytes_ += bytes;
    cachedImages_.push_back(
        CachedImageEntry{std::move(key), std::move(image), bytes, ++cacheTick_});
  }

  struct CachedImageEntry {
    RendererFilterImageCacheKey key;
    RendererFilterPreparedImage image;
    std::uint64_t bytes = 0;
    std::uint64_t lastUse = 0;
  };

  void pruneCachedImages() {
    std::erase_if(cachedImages_, [&](const CachedImageEntry& entry) {
      if (!entry.key.expired()) {
        return false;
      }
      cachedImageBytes_ -= entry.bytes;
      return true;
    });
  }

  template <typename T>
  [[nodiscard]] bool reserveCounter(T& consumed, T count, T limit) {
    if (rejected_ || consumed > limit || count > limit - consumed) {
      rejected_ = true;
      return false;
    }
    consumed += count;
    return true;
  }

  Limits limits_;
  std::size_t attempts_ = 0;
  std::size_t graphs_ = 0;
  std::size_t nodes_ = 0;
  std::uint64_t imageBytes_ = 0;
  std::uint64_t materializationBytes_ = 0;
  std::uint64_t payloadBytes_ = 0;
  std::size_t shadowEntities_ = 0;
  bool rejected_ = false;
  std::vector<CachedImageEntry> cachedImages_;
  std::uint64_t cachedImageBytes_ = 0;
  std::uint64_t cachedImageLimitBytes_ = kMaximumCachedImageBytes;
  std::uint64_t cacheTick_ = 0;
  std::uint64_t cacheHits_ = 0;
  std::uint64_t cacheMisses_ = 0;
};

/** Aggregate conversion, rasterization, and upload work shared by a render frame. */
class RendererDrawBudget {
public:
  /// Maximum draw operations admitted in one frame.
  static constexpr std::size_t kMaximumDrawCalls = 64 * 1024;
  /// Maximum path commands converted or drawn in one frame.
  static constexpr std::size_t kMaximumPathCommands = 256 * 1024;
  /// Maximum cumulative work spent measuring path geometry.
  static constexpr std::size_t kMaximumPathMeasurementWorkUnits = Path::kMaximumGeometryQueryWork;
  /// Maximum gradient stops processed in one frame.
  static constexpr std::size_t kMaximumGradientStops = 256 * 1024;
  /// Maximum image draw operations in one frame.
  static constexpr std::size_t kMaximumImageDraws = 128;
  /// Maximum image bytes admitted for drawing in one frame.
  static constexpr std::uint64_t kMaximumImageBytes = 256ULL * 1024 * 1024;
  /// Maximum outline points stroke expansions may emit in one frame. Each stroke is also bounded
  /// by Path::kMaximumStrokeOutputPoints; this bounds how many such strokes one frame runs. About
  /// 25 times what a dense page emits: 11,800 glyphs and 4,000 circles stroked 2 units wide emit
  /// about 650,000 points on the CPU backend.
  static constexpr std::size_t kMaximumStrokeOutputPoints = 16 * 1024 * 1024;

  /// Work charged to the shared budget by one draw operation or batch.
  struct Cost {
    std::size_t drawCalls = 0;                 ///< Draw operations.
    std::size_t pathCommands = 0;              ///< Path commands.
    std::size_t pathMeasurementWorkUnits = 0;  ///< Geometry-query work units.
    std::size_t gradientStops = 0;             ///< Gradient stops.
    std::size_t imageDraws = 0;                ///< Image draw operations.
    std::uint64_t imageBytes = 0;              ///< Source-image bytes.
  };

  /** Exclusive reservation for one bounded path-measurement query. */
  class PathMeasurementReservation {
  public:
    /// Maximum work the reserved query may consume.
    [[nodiscard]] std::size_t maximumWorkUnits() const { return maximumWorkUnits_; }

  private:
    friend class RendererDrawBudget;

    PathMeasurementReservation(std::size_t previousWorkUnits, std::size_t maximumWorkUnits)
        : previousWorkUnits_(previousWorkUnits), maximumWorkUnits_(maximumWorkUnits) {}

    std::size_t previousWorkUnits_ = 0;
    std::size_t maximumWorkUnits_ = 0;
  };

  /// Clears aggregate costs, any outstanding measurement reservation, and rejection.
  void reset() {
    drawCalls_ = 0;
    pathCommands_ = 0;
    strokeOutputPoints_ = 0;
    pathMeasurementWorkUnits_ = 0;
    gradientStops_ = 0;
    imageDraws_ = 0;
    imageBytes_ = 0;
    pathMeasurementReservationActive_ = false;
    rejected_ = false;
  }
  /// Latches rejection after an external draw-work failure.
  void reject() { rejected_ = true; }
  /// Tightens the gradient-stop cap for a test without raising it.
  void setGradientStopLimitForTesting(std::size_t maximum) {
    gradientStopLimit_ = std::min(gradientStopLimit_, maximum);
  }
  /// Tightens the frame's stroke-output cap for a test without raising it.
  void setStrokeOutputPointLimitForTesting(std::size_t maximum) {
    strokeOutputPointLimit_ = std::min(strokeOutputPointLimit_, maximum);
  }

  /// Stroke outline points the frame may still emit; zero once the budget is rejected.
  [[nodiscard]] std::size_t remainingStrokeOutputPoints() const {
    return rejected_ || strokeOutputPoints_ >= strokeOutputPointLimit_
               ? 0
               : strokeOutputPointLimit_ - strokeOutputPoints_;
  }

  /// Charges outline points a stroke expansion emitted, or latches rejection past the frame cap.
  [[nodiscard]] bool reserveStrokeOutputPoints(std::size_t points) {
    if (rejected_ || points > remainingStrokeOutputPoints()) {
      rejected_ = true;
      return false;
    }
    strokeOutputPoints_ += points;
    return true;
  }

  /// Charges a draw cost, or latches rejection if any aggregate cap is exceeded.
  [[nodiscard]] bool reserve(const Cost& cost) {
    if (rejected_ || pathMeasurementReservationActive_ ||
        cost.drawCalls > kMaximumDrawCalls - drawCalls_ ||
        cost.pathCommands > kMaximumPathCommands - pathCommands_ ||
        cost.pathMeasurementWorkUnits >
            kMaximumPathMeasurementWorkUnits - pathMeasurementWorkUnits_ ||
        gradientStops_ > gradientStopLimit_ ||
        cost.gradientStops > gradientStopLimit_ - gradientStops_ ||
        cost.imageDraws > kMaximumImageDraws - imageDraws_ ||
        cost.imageBytes > kMaximumImageBytes - imageBytes_) {
      rejected_ = true;
      return false;
    }
    drawCalls_ += cost.drawCalls;
    pathCommands_ += cost.pathCommands;
    pathMeasurementWorkUnits_ += cost.pathMeasurementWorkUnits;
    gradientStops_ += cost.gradientStops;
    imageDraws_ += cost.imageDraws;
    imageBytes_ += cost.imageBytes;
    return true;
  }

  /**
   * Reserves all remaining path-measurement work before a bounded query starts.
   *
   * The caller must pass the returned maximum to the query, then call
   * @ref reconcilePathMeasurement with the query's actual work and completion outcome.
   */
  [[nodiscard]] std::optional<PathMeasurementReservation> reservePathMeasurement() {
    if (rejected_ || pathMeasurementReservationActive_ ||
        pathMeasurementWorkUnits_ >= kMaximumPathMeasurementWorkUnits) {
      rejected_ = true;
      return std::nullopt;
    }

    const std::size_t previousWorkUnits = pathMeasurementWorkUnits_;
    const std::size_t maximumWorkUnits = kMaximumPathMeasurementWorkUnits - previousWorkUnits;
    pathMeasurementWorkUnits_ = kMaximumPathMeasurementWorkUnits;
    pathMeasurementReservationActive_ = true;
    return PathMeasurementReservation(previousWorkUnits, maximumWorkUnits);
  }

  /**
   * Reconciles an exclusive path-measurement reservation to work actually consumed.
   *
   * An incomplete query consumes its reported work and rejects the aggregate budget.
   */
  [[nodiscard]] bool reconcilePathMeasurement(const PathMeasurementReservation& reservation,
                                              std::size_t actualWorkUnits, bool completed) {
    const bool reservationMatches =
        pathMeasurementReservationActive_ &&
        reservation.previousWorkUnits_ <= kMaximumPathMeasurementWorkUnits &&
        reservation.maximumWorkUnits_ ==
            kMaximumPathMeasurementWorkUnits - reservation.previousWorkUnits_ &&
        pathMeasurementWorkUnits_ == kMaximumPathMeasurementWorkUnits;
    if (!reservationMatches || actualWorkUnits > reservation.maximumWorkUnits_) {
      pathMeasurementReservationActive_ = false;
      rejected_ = true;
      return false;
    }

    pathMeasurementWorkUnits_ = reservation.previousWorkUnits_ + actualWorkUnits;
    pathMeasurementReservationActive_ = false;
    if (!completed) {
      rejected_ = true;
      return false;
    }
    return true;
  }

  /// Draw operations charged in this frame.
  [[nodiscard]] std::size_t drawCalls() const { return drawCalls_; }
  /// Path commands charged in this frame.
  [[nodiscard]] std::size_t pathCommands() const { return pathCommands_; }
  /// Path-measurement work charged in this frame.
  [[nodiscard]] std::size_t pathMeasurementWorkUnits() const { return pathMeasurementWorkUnits_; }
  /// Gradient stops charged in this frame.
  [[nodiscard]] std::size_t gradientStops() const { return gradientStops_; }
  /// Image draw operations charged in this frame.
  [[nodiscard]] std::size_t imageDraws() const { return imageDraws_; }
  /// Image bytes charged in this frame.
  [[nodiscard]] std::uint64_t imageBytes() const { return imageBytes_; }
  /// Stroke outline points charged in this frame.
  [[nodiscard]] std::size_t strokeOutputPoints() const { return strokeOutputPoints_; }
  /// Whether any draw charge or external draw work failed.
  [[nodiscard]] bool rejected() const { return rejected_; }

private:
  std::size_t drawCalls_ = 0;
  std::size_t pathCommands_ = 0;
  std::size_t pathMeasurementWorkUnits_ = 0;
  std::size_t gradientStops_ = 0;
  std::size_t imageDraws_ = 0;
  std::uint64_t imageBytes_ = 0;
  std::size_t strokeOutputPoints_ = 0;
  std::size_t gradientStopLimit_ = kMaximumGradientStops;
  std::size_t strokeOutputPointLimit_ = kMaximumStrokeOutputPoints;
  bool pathMeasurementReservationActive_ = false;
  bool rejected_ = false;
};

/** Aggregate text outline, bitmap, path-copy, and cache-storage budget for one renderer frame. */
class RendererTextMaterializationBudget {
public:
  /// Default cap on glyph occurrences and unique glyph resources admitted per frame.
  static constexpr std::size_t kDefaultMaximumGlyphs = 64 * 1024;
  // The default aggregate limits admit about ten dense pages of text per frame on a backend that
  // charges every glyph occurrence its outline decode.
  /// Default cap on charged path-command bounds per frame.
  static constexpr std::size_t kMaximumCommands = 16 * 1024 * 1024;
  /// Default cap on charged path-point bounds per frame.
  static constexpr std::size_t kMaximumPoints = 32 * 1024 * 1024;
  /// Default cap on charged text storage and materialization bytes per frame.
  static constexpr std::uint64_t kMaximumBytes = 256ULL * 1024 * 1024;
  /// Default cap on charged outline-decode work per frame.
  static constexpr std::size_t kMaximumDecodeWork = 64 * 1024 * 1024;
  /// Default cap on text-decoration geometry work per frame, shared by every text draw so many
  /// decorated elements cannot each spend a full per-draw allowance.
  static constexpr std::size_t kMaximumDecorationWork = 4 * 1024 * 1024;

  /// Aggregate limits or conservative charges for text work and storage.
  struct Cost {
    std::size_t uniqueOutlines = 0;  ///< Charged unique glyph admissions, outline or bitmap.
    std::size_t commands = 0;        ///< Charged path-command bound.
    std::size_t points = 0;          ///< Charged path-point bound.
    std::uint64_t bytes = 0;         ///< Charged outline, bitmap, copy, and cache bytes.
    std::size_t decodeWork = 0;      ///< Charged outline-decode work bound.
  };

  /// Creates a text budget with the default glyph cap and aggregate limits.
  RendererTextMaterializationBudget() { setMaximumGlyphs(kDefaultMaximumGlyphs); }

  /**
   * Creates a budget with explicit limits.
   *
   * @param limits Per-frame limits; `limits.uniqueOutlines` also caps glyph occurrences.
   */
  explicit RendererTextMaterializationBudget(const Cost& limits) : limits_(limits) {
    setMaximumGlyphs(limits.uniqueOutlines);
  }

  /// Clears per-frame text costs and the sticky rejection state.
  void reset() {
    uniqueOutlines_ = 0;
    commands_ = 0;
    points_ = 0;
    bytes_ = 0;
    decodeWork_ = 0;
    glyphOccurrences_ = 0;
    decorationWork_ = 0;
    rejected_ = false;
  }

  /// Decoration geometry work still available in this frame. Exhausting it drops later
  /// decorations without rejecting the frame's text.
  [[nodiscard]] std::size_t remainingDecorationWork() const {
    return decorationWork_ >= decorationWorkLimit_ ? 0 : decorationWorkLimit_ - decorationWork_;
  }

  /// Charges decoration geometry work a text draw consumed, saturating at the frame limit.
  void consumeDecorationWork(std::size_t work) {
    decorationWork_ += std::min(work, remainingDecorationWork());
  }

  /// Tightens the decoration work cap for a test without raising it.
  void setDecorationWorkLimitForTesting(std::size_t maximum) {
    decorationWorkLimit_ = std::min(decorationWorkLimit_, maximum);
  }

  /// Charges bounded text work and storage, or latches rejection when a limit is exceeded.
  [[nodiscard]] bool reserve(const Cost& cost) {
    if (rejected_ || uniqueOutlines_ > limits_.uniqueOutlines || commands_ > limits_.commands ||
        points_ > limits_.points || bytes_ > limits_.bytes || decodeWork_ > limits_.decodeWork ||
        cost.uniqueOutlines > limits_.uniqueOutlines - uniqueOutlines_ ||
        cost.commands > limits_.commands - commands_ || cost.points > limits_.points - points_ ||
        cost.bytes > limits_.bytes - bytes_ || cost.decodeWork > limits_.decodeWork - decodeWork_) {
      rejected_ = true;
      return false;
    }
    uniqueOutlines_ += cost.uniqueOutlines;
    commands_ += cost.commands;
    points_ += cost.points;
    bytes_ += cost.bytes;
    decodeWork_ += cost.decodeWork;
    return true;
  }

  /// Latches rejection after an external text-materialization failure.
  void reject() { rejected_ = true; }

  /// Reserves drawn glyph occurrences independently of distinct outlines.
  [[nodiscard]] bool reserveGlyphOccurrences(std::size_t count) {
    if (rejected_ || glyphOccurrences_ > glyphOccurrenceLimit_ ||
        count > glyphOccurrenceLimit_ - glyphOccurrences_) {
      rejected_ = true;
      return false;
    }
    glyphOccurrences_ += count;
    return true;
  }

  /// Charges a copied path and its retained bytes to the aggregate budget.
  [[nodiscard]] bool reservePathCopy(const Path& path) {
    const std::size_t commands = path.commands().size();
    const std::size_t points = path.points().size();
    const std::optional<std::size_t> retainedBytes = path.retainedBytes();
    if (commands > kMaximumCommands || points > kMaximumPoints || !retainedBytes.has_value() ||
        *retainedBytes > kMaximumBytes / 2) {
      rejected_ = true;
      return false;
    }
    return reserve({.commands = commands, .points = points, .bytes = *retainedBytes * 2});
  }

  /// Tightens aggregate test limits without raising existing capacities.
  void setLimitsForTesting(Cost limits) {
    limits_.uniqueOutlines = std::min(limits_.uniqueOutlines, limits.uniqueOutlines);
    limits_.commands = std::min(limits_.commands, limits.commands);
    limits_.points = std::min(limits_.points, limits.points);
    limits_.bytes = std::min(limits_.bytes, limits.bytes);
    limits_.decodeWork = std::min(limits_.decodeWork, limits.decodeWork);
  }

  /// Tightens the glyph-occurrence cap for a test without raising it.
  void setGlyphOccurrenceLimitForTesting(std::size_t maximum) {
    glyphOccurrenceLimit_ = std::min(glyphOccurrenceLimit_, maximum);
  }

  /**
   * Sets the glyph cap, replacing any lower limit a test installed.
   *
   * @param maximumGlyphs Glyph occurrences and unique glyph resources admitted per frame.
   */
  void setMaximumGlyphs(std::size_t maximumGlyphs) {
    maximumGlyphs_ = maximumGlyphs;
    limits_.uniqueOutlines = maximumGlyphs;
    glyphOccurrenceLimit_ = maximumGlyphs;
  }

  /// The glyph cap set by \ref setMaximumGlyphs.
  [[nodiscard]] std::size_t maximumGlyphs() const { return maximumGlyphs_; }

  /// Active per-frame text-materialization limits.
  [[nodiscard]] const Cost& limits() const { return limits_; }
  /// Unique glyph resources charged in this frame, including bitmap glyphs.
  [[nodiscard]] std::size_t uniqueOutlines() const { return uniqueOutlines_; }
  /// Charged path-command bounds in this frame.
  [[nodiscard]] std::size_t commands() const { return commands_; }
  /// Charged path-point bounds in this frame.
  [[nodiscard]] std::size_t points() const { return points_; }
  /// Charged text materialization and storage bytes in this frame.
  [[nodiscard]] std::uint64_t bytes() const { return bytes_; }
  /// Charged outline-decode work bound in this frame.
  [[nodiscard]] std::size_t decodeWork() const { return decodeWork_; }
  /// Drawn glyph occurrences charged in this frame.
  [[nodiscard]] std::size_t glyphOccurrences() const { return glyphOccurrences_; }
  /// Whether a materialization charge or external operation failed.
  [[nodiscard]] bool rejected() const { return rejected_; }

private:
  Cost limits_{.commands = kMaximumCommands,
               .points = kMaximumPoints,
               .bytes = kMaximumBytes,
               .decodeWork = kMaximumDecodeWork};
  std::size_t maximumGlyphs_ = 0;
  std::size_t uniqueOutlines_ = 0;
  std::size_t commands_ = 0;
  std::size_t points_ = 0;
  std::uint64_t bytes_ = 0;
  std::size_t decodeWork_ = 0;
  std::size_t glyphOccurrences_ = 0;
  std::size_t glyphOccurrenceLimit_ = 0;
  std::size_t decorationWork_ = 0;
  std::size_t decorationWorkLimit_ = kMaximumDecorationWork;
  bool rejected_ = false;
};

/** Bounded-resource diagnostics for the most recently started render frame. */
struct RendererResourceStats {
  bool filterBudgetSupported = false;
  std::uint64_t filterExecutions = 0;
  std::uint64_t filterWorkUnits = 0;
  std::uint64_t filterRetainedBytes = 0;
  std::uint64_t filterCaptureBytesReserved = 0;
  /// Filter graphs refused this frame, up to and including the refusal that latched the frame;
  /// a latched frame counts no later graphs. A refusal for one graph's work leaves later graphs
  /// that fit admitted; see \ref components::FilterExecutionBudget. A graph dropped because a
  /// requested memory chunk could not start is not counted here, though \ref filterBudgetRejected
  /// reflects it.
  std::uint64_t filterGraphsRefused = 0;
  /// Whether any filter graph was refused or dropped this frame, latched or not.
  bool filterBudgetRejected = false;
  /// Whether the renderer runs a filter graph whose full-resolution execution does not fit the
  /// frame's limits on a reduced-resolution raster instead of refusing it.
  bool filterReducedRasterSupported = false;
  /// Filter graphs this frame ran on a reduced-resolution raster because their full-resolution
  /// execution did not fit the frame's limits.
  std::uint64_t filterReducedRasters = 0;
  /// Device pixels per raster pixel, along each axis, of the coarsest such raster this frame: 1
  /// when every filter ran at full resolution, otherwise 2, 4, 8 or 16.
  std::uint32_t filterRasterReduction = 1;
  /// Filter graphs this frame ran at full resolution split into more than one tile, each tile
  /// reading its sampling halo, so their pixels are the untiled graph's.
  std::uint64_t filterTiledGraphs = 0;
  bool geometryBudgetSupported = false;
  std::size_t geometryDraws = 0;
  std::size_t geometryItems = 0;
  std::size_t geometryRetainedBytes = 0;
  /// Bytes of gradient stop ramps kept across frames (their textures and stop keys), charged to
  /// the documents' resident limits and included in \ref geometryRetainedBytes.
  std::uint64_t gradientRampRetainedBytes = 0;
  bool geometryBudgetRejected = false;
  bool surfaceBudgetSupported = false;
  std::size_t surfaceCount = 0;
  std::uint64_t surfaceBytes = 0;
  /// Most surface bytes reserved at once during the frame.
  std::uint64_t surfacePeakBytes = 0;
  /// Bytes the surface reservation that was refused this frame asked for; see
  /// \ref RendererSurfaceBudget::refusedRequestBytes.
  std::uint64_t surfaceRefusedRequestBytes = 0;
  /// The per-frame surface byte limit.
  std::uint64_t surfaceLimitBytes = 0;
  bool surfaceBudgetRejected = false;
  bool drawBudgetSupported = false;
  std::size_t drawCalls = 0;
  std::size_t pathCommands = 0;
  bool pathMeasurementWorkSupported = false;
  std::size_t pathMeasurementWorkUnits = 0;
  std::size_t gradientStops = 0;
  std::size_t imageDraws = 0;
  std::uint64_t imageBytes = 0;
  std::size_t strokeOutputPoints = 0;
  /// Curve-measurement steps the CPU renderer's dashes took in this frame.
  std::size_t dashMeasureSteps = 0;
  bool drawBudgetRejected = false;
  bool textMaterializationBudgetSupported = false;
  std::size_t textUniqueOutlines = 0;
  std::size_t textMaterializationCommands = 0;
  std::size_t textMaterializationPoints = 0;
  std::uint64_t textMaterializationBytes = 0;
  std::size_t textGlyphDecodeWork = 0;
  std::size_t textGlyphOccurrences = 0;
  bool textMaterializationBudgetRejected = false;
};

/**
 * A path to draw, along with its fill rule and the entity it came from.
 *
 * This is a borrowed view, not an owner: `path` points at geometry the caller keeps alive.
 * Draw calls take it by const reference and must not retain it past the call, unless the
 * backend has separately established that the pointee stays valid and stays the same
 * geometry for as long as it is retained.
 *
 * When the geometry lives on a component, "stays valid" is stricter than it looks. Component
 * storage is paged, so inserting other components never moves an existing one, but ERASING
 * one is swap-and-pop: the last element is moved into the erased slot. A pointer into a
 * component that is erased while borrowed therefore does not dangle into freed memory, it
 * silently starts naming a different entity's geometry. That renders the wrong shape with no
 * crash, and neither ASAN nor a sanitizer build will flag it. The precondition for any borrow
 * held across statements is therefore: no erasure or geometry replacement between the borrow
 * and its last use. Occurrence-specific styles can recompute geometry within one frame; the
 * driver disables deferred geometry borrowing for those paths while preserving their cache key
 * (see \ref PathShape::allowDeferredGeometry), so the backend consumes those borrows during the
 * draw call.
 *
 * Passing a borrowed path instead of a copy is what keeps a steady-state frame free of
 * per-drawable path allocations: the driver hands every backend a pointer straight at the
 * entity's resolved geometry.
 */
struct PathShape {
  /// Geometry to draw. Non-owning: the pointee must outlive the draw call, and must not be
  /// erased from its storage while borrowed (see the note above this struct). Null is
  /// treated as an empty path so a default-constructed `PathShape` draws nothing.
  const Path* path = nullptr;
  /// Fill rule used for this path's interior.
  FillRule fillRule = FillRule::NonZero;
  /// Source entity this path was derived from. Set by the driver at the `drawPath` call
  /// site (`RendererDriver::traverseRange`). Backends that cache per-entity state key
  /// off this (see `GeodePathCacheComponent`). A null `EntityHandle` (the default) means
  /// "no persistent geometry key" - non-driver callers (overlay drawing, test harnesses) can
  /// leave it null to use the transient path. A key does not itself permit deferred borrowing.
  EntityHandle sourceEntity;

  /// Set when this geometry is a `vector-effect: non-scaling-stroke` centerline already
  /// transformed into host (root canvas) space, to the transform that produced it; unset for the
  /// element's own local-space geometry. Backends cache per-entity geometry, so they must keep
  /// this variant in a distinct slot from the local-space fill/stroke conversion of the same
  /// entity, and must treat the transform as part of that slot's key: the same entity is drawn
  /// with a different one after a transform-only mutation, a canvas resize, or from a second
  /// `<use>` instance in the same frame.
  std::optional<Transform2d> hostFromLocal;

  /// Whether the geometry and its cached derivatives remain stable until deferred draws flush.
  /// False requires consumption during drawPath, while sourceEntity can still identify a cache.
  bool allowDeferredGeometry = true;

  /// Whether a persistent source permits retaining this geometry until a deferred draw flushes.
  [[nodiscard]] bool canDeferGeometry() const {
    return allowDeferredGeometry && sourceEntity.entity() != entt::null;
  }

  /// Geometry to draw, with a null `path` reading as the empty path. The returned reference
  /// is not bound to this `PathShape`: it names either the pointee or a shared empty path
  /// with static storage, so it stays valid after the view itself goes away.
  [[nodiscard]] const Path& pathOrEmpty() const {
    static const Path kEmpty;
    return path != nullptr ? *path : kEmpty;
  }
};

/**
 * One resolved clip-path shape, owned by the \ref ResolvedClip that holds it.
 *
 * Unlike \ref PathShape this owns its geometry: a `ResolvedClip` is copied into render
 * snapshots that outlive the document registry, so it cannot borrow from the source
 * `ComputedClipPathsComponent`.
 */
struct ClipPathShape {
  Path path;
  FillRule fillRule = FillRule::NonZero;
  /// Transform from clip path child to the clip path's coordinate system.
  Transform2d parentFromEntity;
  /// Nested paths precede their referencing shape at a greater layer index. Their union
  /// intersects only that shape; resulting sibling shapes at the same layer are unioned.
  int layer = 0;
  /// Nonzero for a group marker whose geometry is the preceding counted record span.
  std::size_t groupPathCount = 0;
};

/**
 * Paint state derived from resolved style for the current node.
 */
struct PaintParams {
  /// Multiplicative opacity applied to all drawing.
  double opacity = 1.0;
  components::ResolvedPaintServer fill = PaintServer::None{};
  components::ResolvedPaintServer stroke = PaintServer::None{};
  /// For text, the paint a span whose fill is `context-fill` takes, see
  /// \ref components::RenderingInstanceComponent::spanContextFill.
  components::ResolvedPaintServer spanContextFill = PaintServer::None{};
  /// For text, the paint a span whose stroke is `context-stroke` takes.
  components::ResolvedPaintServer spanContextStroke = PaintServer::None{};
  double fillOpacity = 1.0;
  double strokeOpacity = 1.0;
  /// Computed `color` property, already resolved to RGBA, used to resolve `currentColor` paint.
  css::RGBA currentColor = css::RGBA();
  /// View box used for unit resolution and gradient coordinate conversion.
  Box2d viewBox;
  StrokeParams strokeParams;
  /// When `paint-order` reorders fill and stroke around markers, the driver issues a
  /// shape draw per paint component, restricting which of fill/stroke a single
  /// `drawPath`/`drawRect`/`drawEllipse` call emits. Defaults to drawing both in the
  /// usual fill-then-stroke order.
  bool drawFillComponent = true;
  /// @see drawFillComponent
  bool drawStrokeComponent = true;
};

/**
 * Clip stack entry combining rectangles, paths, and optional masks.
 */
struct ResolvedClip {
  std::optional<Box2d> clipRect;         ///< Optional axis-aligned clip rectangle.
  std::vector<ClipPathShape> clipPaths;  ///< Ordered list of clip path shapes to intersect.
  /// Transform applied to all clip paths (e.g., objectBoundingBox unit mapping).
  Transform2d clipPathUnitsTransform;  ///< Transform applied to the clip path coordinate system.
  std::optional<components::ResolvedMask> mask;  ///< Optional resolved mask reference.
  /// For a renderer that tests a single convex clip polygon: when this clip's rectangle is not
  /// axis-aligned in device space and its exact intersection with an enclosing polygon clip cannot
  /// be represented, keep the enclosing polygon and clip to this rectangle's device-space bounds,
  /// instead of replacing the enclosing polygon with this one.
  bool boundsFallbackWhenStacked = false;
  /// Entity whose computed clip paths produced \ref clipPaths, set by the driver. Backends that
  /// cache per-clip geometry key it off this entity and index into \ref clipPaths, and drop the
  /// cache when the entity's computed clip paths change. A null handle (the default) means
  /// nothing may be cached.
  EntityHandle sourceEntity;

  /// Default constructor.
  ResolvedClip() = default;
  /// Move constructor.
  ResolvedClip(ResolvedClip&&) = default;
  /// Move assignment operator.
  ResolvedClip& operator=(ResolvedClip&&) = default;

  /// Deep copy (clones mask chain).
  ResolvedClip(const ResolvedClip& other)
      : clipRect(other.clipRect),
        clipPaths(other.clipPaths),
        clipPathUnitsTransform(other.clipPathUnitsTransform),
        mask(other.mask ? std::optional<components::ResolvedMask>(other.mask->deepCopy())
                        : std::nullopt),
        boundsFallbackWhenStacked(other.boundsFallbackWhenStacked),
        sourceEntity(other.sourceEntity) {}

  /// Deep-copy assignment operator.
  ResolvedClip& operator=(const ResolvedClip& other) {
    if (this != &other) {
      clipRect = other.clipRect;
      clipPaths = other.clipPaths;
      clipPathUnitsTransform = other.clipPathUnitsTransform;
      mask = other.mask ? std::optional<components::ResolvedMask>(other.mask->deepCopy())
                        : std::nullopt;
      boundsFallbackWhenStacked = other.boundsFallbackWhenStacked;
      sourceEntity = other.sourceEntity;
    }
    return *this;
  }

  /// Returns true if the clip has no rect, paths, or mask.
  [[nodiscard]] bool empty() const { return !clipRect.has_value() && clipPaths.empty() && !mask; }
};

/**
 * Parameters describing how an image should be drawn.
 */
struct ImageParams {
  /// Destination rectangle in device-independent units.
  Box2d targetRect;
  /// Legacy source-compatibility switch. New callers set `imageRendering`.
  bool imageRenderingPixelated = false;
  /// Source entity the drawn image was loaded onto. Set by the driver at the `drawImage`
  /// call site. Backends that cache a converted form of the pixels key off this, the same
  /// way \ref PathShape::sourceEntity keys converted geometry. A null `EntityHandle` (the
  /// default) means "no associated entity" - non-driver callers leave it null and backends
  /// fall back to converting per draw.
  EntityHandle sourceEntity;
  /// Resolved CSS image sampling policy.
  ImageRendering imageRendering = ImageRendering::Auto;
  /// Opacity multiplier in `[0, 1]` applied when compositing the image or bitmap.
  double opacity = 1.0;
};

/**
 * Returns \p params with the sampling policy for a bitmap blit, such as a compositor layer or
 * tile raster. `auto` resolves to `smooth` there: the quality kernel applies to `<image>`
 * content, and bitmap blits keep bilinear sampling.
 *
 * @param params Placement parameters passed to `drawBitmap`.
 */
inline ImageParams BitmapBlitImageParams(ImageParams params) {
  if (params.imageRendering == ImageRendering::Auto && !params.imageRenderingPixelated) {
    params.imageRendering = ImageRendering::Smooth;
  }
  return params;
}

/**
 * Parameters describing how text is drawn and outlined.
 */
struct TextParams {
  css::Color fillColor = css::Color(css::RGBA());
  css::Color strokeColor = css::Color(css::RGBA());
  StrokeParams strokeParams;
  SmallVector<RcString, 1> fontFamilies;
  Lengthd fontSize;
  Box2d viewBox;
  FontMetrics fontMetrics;
  TextAnchor textAnchor = TextAnchor::Start;
  TextDecoration textDecoration = TextDecoration::None;
  /// CSS `writing-mode` for this text element. Controls horizontal vs vertical text flow.
  WritingMode writingMode = WritingMode::HorizontalTb;
  /// Extra spacing added after each character (CSS `letter-spacing`). 0 = normal.
  double letterSpacingPx = 0.0;
  /// Extra spacing added after each word/space character (CSS `word-spacing`). 0 = normal.
  double wordSpacingPx = 0.0;
  /// If set, stretches or compresses text to fill the given length.
  std::optional<Lengthd> textLength;
  LengthAdjust lengthAdjust = LengthAdjust::Default;
  /// SVG2 `inline-size` measure in pixels. > 0 wraps horizontal or vertical text to this measure;
  /// 0 = no wrapping area. @see https://www.w3.org/TR/SVG2/text.html#InlineSizeProperty
  double inlineSizePx = 0.0;
  /// `@font-face` declarations for custom font resolution.
  std::span<const css::FontFace> fontFaces;
  /// Entity of the text root element, for cached layout lookup. entt::null if unknown.
  entt::entity textRootEntity = entt::null;
  /// Paints only the spans whose `effectOwner` matches this entity. `entt::null` selects the spans
  /// that no span-level `clip-path`, `mask`, or `filter` claims, which is what the text root's own
  /// draw paints.
  entt::entity spanEffectOwner = entt::null;
  /// Optional driver-prepared runs for this draw. Shared ownership keeps them alive through the
  /// synchronous backend call; the runs align with the text spans passed to drawText.
  std::shared_ptr<const PreparedTextDraw> preparedTextDraw;
  /// Computed CSS first-line start margin for a positive inline-size area; paths ignore it.
  double textIndentPx = 0.0;

  // Later fields go last so positional initializers of the earlier fields stay valid.

  /// CSS `direction` of this text element, the base direction of its bidi paragraphs.
  Direction direction = Direction::Ltr;
  /// Whether this text element's own `unicode-bidi` overrides every character to `direction`.
  bool bidiOverride = false;
  /// Whether the `<text>` element's own `unicode-bidi` is `plaintext`, which detects each
  /// paragraph's base direction from its first strong character.
  bool bidiPlaintext = false;
  /// Resolved CSS `line-height` in pixels when explicitly specified (not `normal`).
  std::optional<double> lineHeightPx;
  /// Borrowed for the synchronous draw only. Snapshot commands must not retain this predicate.
  std::function<bool()> shouldCancel;
  /// SVG glyph choices of the whole text root, when the driver draws the root's spans in several
  /// effect groups. It has already selected every glyph of the root in glyph order, so each group
  /// draw sees the same choices, under the same per-root caps, as a single draw of the root.
  /// Null when this draw covers the whole root.
  std::shared_ptr<OpenTypeSvgGlyphSelector> svgGlyphSelector;
};

/**
 * Backend-agnostic rendering interface consumed by RendererDriver during document traversal.
 *
 * Implement this interface to create a custom rendering backend. The driver calls methods in the
 * following order:
 *
 * 1. **Frame lifecycle:** `draw()` → `beginFrame()` → (drawing calls) → `endFrame()`
 * 2. **State stacks:** `pushTransform()`/`popTransform()`, `pushClip()`/`popClip()`,
 *    `pushIsolatedLayer()`/`popIsolatedLayer()` are always paired (LIFO).
 * 3. **Paint:** `setPaint()` is called before each draw operation.
 * 4. **Masks:** `pushMask()` → (render mask shape) → `transitionMaskToContent()` →
 *    (render masked content) → `popMask()`. Masks may nest.
 *
 * Coordinates flow through three spaces: SVG user units → document coordinates (after viewBox
 * mapping) → device pixels (after `devicePixelRatio` scaling in \ref RenderViewport).
 */
class RendererInterface {
public:
  /// Scheduler borrowed by document preparation, when supplied by the renderer owner.
  StylePassScheduler preparationScheduler() const { return preparationScheduler_; }

  virtual ~RendererInterface() = default;

  /**
   * Renders the given SVG document. Implementations prepare the document, traverse the render
   * tree, and emit drawing commands.
   *
   * Warnings found while preparing the document are discarded, or printed to stderr by a backend
   * created in verbose mode. Use the overload taking a \ref ParseWarningSink to receive them.
   *
   * The caller needs no document access: a draw takes write access itself. For a document in
   * \ref ThreadingMode::ConcurrentDom it normally holds that access only while it prepares and
   * captures the frame, so other threads can change the document while the frame is drawn. A
   * caller that already holds access keeps it for the whole draw. Avoid calling this with only
   * read access: the draw has to upgrade it, and aborts if another thread holds access to the
   * document or waits for write access.
   */
  virtual void draw(SVGDocument& document) = 0;

  /// Returns the rendered width in device pixels.
  [[nodiscard]] virtual int width() const = 0;

  /// Returns the rendered height in device pixels.
  [[nodiscard]] virtual int height() const = 0;

  /**
   * Begins one aggregate resource-budget scope around a controller-managed frame.
   *
   * A controller may render several offscreen passes before the root render pass. Backends that
   * share frame budgets with their offscreen instances override this pair so every pass consumes
   * one budget epoch instead of resetting independently. Ordinary single-pass callers may omit
   * the scope and continue to rely on \ref beginFrame.
   */
  virtual void beginFrameResourceScope() {}

  /// Completes a scope opened by \ref beginFrameResourceScope.
  virtual void endFrameResourceScope() {}

  /**
   * Begins a render pass with the given viewport. Implementations may allocate or reset
   * backend-specific frame resources here.
   */
  virtual void beginFrame(const RenderViewport& viewport) = 0;

  /**
   * Completes the current render pass, flushing any pending work.
   */
  virtual void endFrame() = 0;

  /**
   * Preserve the current render target when the next frame begins.
   *
   * Backends that support append passes override this to use a load operation
   * instead of clearing. Other backends may ignore the request.
   */
  virtual void setPreserveTargetOnBeginFrame(bool preserve) { (void)preserve; }

  /**
   * Sets the absolute transform on the renderer, replacing the current matrix.
   * Unlike pushTransform, this does not interact with the save/restore stack.
   */
  virtual void setTransform(const Transform2d& transform) = 0;

  /**
   * Pushes a transform onto the renderer stack, composing with the current transform.
   */
  virtual void pushTransform(const Transform2d& transform) = 0;

  /**
   * Pops the most recent transform from the renderer stack.
   */
  virtual void popTransform() = 0;

  /**
   * Pushes a clip path/mask onto the renderer stack.
   */
  virtual void pushClip(const ResolvedClip& clip) = 0;

  /**
   * Pops the most recent clip from the renderer stack.
   */
  virtual void popClip() = 0;

  /**
   * Pushes an isolated compositing layer with the given opacity and blend mode. Content drawn
   * between pushIsolatedLayer and popIsolatedLayer is composited as a group at the specified
   * opacity using the specified blend mode.
   */
  virtual void pushIsolatedLayer(double opacity, MixBlendMode blendMode) = 0;

  /**
   * Pops the most recent isolated layer, compositing it with the given opacity.
   */
  virtual void popIsolatedLayer() = 0;

  /**
   * Pushes a filter layer that applies the given filter graph to all content drawn within it.
   *
   * @param filterGraph The filter graph describing primitives and their connections.
   * @param filterRegion The filter region bounds in local coordinates, used to clip the filter
   *   output. If nullopt, the filter operates on the full surface.
   */
  virtual void pushFilterLayer(const components::FilterGraph& filterGraph,
                               const std::optional<Box2d>& filterRegion) = 0;

  /**
   * Pops the most recent filter layer.
   */
  virtual void popFilterLayer() = 0;

  /**
   * Begins mask rendering. The driver renders the mask content between pushMask and
   * transitionMaskToContent, then renders the actual content between transitionMaskToContent
   * and popMask.
   *
   * This compatibility entry point begins a luminance mask. Existing embedders that implement this
   * pure virtual remain source-compatible. Override the typed overload to support alpha masks.
   *
   * @param maskBounds Optional clip rect for the mask region.
   */
  virtual void pushMask(const std::optional<Box2d>& maskBounds) = 0;

  /**
   * Transitions from rendering mask content to rendering masked content.
   * Must be called between pushMask and popMask.
   */
  virtual void transitionMaskToContent() = 0;

  /**
   * Pops the mask layer stack, compositing the masked content.
   */
  virtual void popMask() = 0;

  /**
   * Begins recording content into a pattern tile. Content drawn between beginPatternTile and
   * endPatternTile is captured as a repeating pattern.
   *
   * @param tileRect The tile rectangle in pattern coordinate space.
   * @param targetFromPattern Transform from pattern tile space to target element space.
   * @return True when recording started. False rejects the tile without allocating resources.
   */
  [[nodiscard]] virtual bool beginPatternTile(const Box2d& tileRect,
                                              const Transform2d& targetFromPattern) = 0;

  /**
   * Like \ref beginPatternTile, for the visible part of a pattern whose tile is too large. The
   * content drawn until \ref endPatternTile covers \p windowRect, not one tile.
   *
   * @param windowRect The window at the origin, in pattern units.
   * @param targetFromWindow Transform from the window to target element space.
   * @param rasterSize Raster size of the window; see \ref ComputePatternTileWindow.
   * @return True when recording started. False rejects the window without allocating resources.
   */
  [[nodiscard]] virtual bool beginPatternWindow(const Box2d& windowRect,
                                                const Transform2d& targetFromWindow,
                                                const Vector2i& rasterSize) = 0;

  /**
   * Ends pattern tile recording and sets the resulting tiled shader as the current fill or stroke
   * paint, or stores it in a text span pattern slot.
   *
   * @param forStroke If true, the tile is a stroke paint; otherwise a fill paint.
   * @param spanSlot The text span pattern slot that holds the tile for the next text draw (see
   *   \ref components::SpanPatternPaint), or nullopt for the element's own fill or stroke paint.
   */
  virtual void endPatternTile(bool forStroke, std::optional<std::uint64_t> spanSlot) = 0;

  /**
   * Sets the active paint parameters used by subsequent draw calls.
   */
  virtual void setPaint(const PaintParams& paint) = 0;

  /**
   * Draws an arbitrary path using the current paint state.
   */
  virtual void drawPath(const PathShape& path, const StrokeParams& stroke) = 0;

  /**
   * Convenience helper for drawing axis-aligned rectangles.
   */
  virtual void drawRect(const Box2d& rect, const StrokeParams& stroke) = 0;

  /**
   * Convenience helper for drawing ellipses bounded by the provided box.
   */
  virtual void drawEllipse(const Box2d& bounds, const StrokeParams& stroke) = 0;

  /**
   * Draws an image resource into the given target rectangle.
   */
  virtual void drawImage(const ImageResource& image, const ImageParams& params) = 0;

  /**
   * Draws a CPU bitmap (typically a compositor layer/segment raster) into the
   * given target rectangle.
   *
   * The `ImageResource` contract is tightly packed unpremultiplied RGBA, so the
   * default copies \p bitmap into that form, unpremultiplying premultiplied
   * pixels, and delegates to `drawImage`. That keeps every backend correct at
   * the cost of a full pixel-buffer copy per draw. Backends that can consume
   * the bitmap's pixels directly should override this with a zero-copy path.
   *
   * @param bitmap The bitmap to draw.
   * @param params Image placement parameters.
   */
  virtual void drawBitmap(const RendererBitmap& bitmap, const ImageParams& params) {
    if (bitmap.empty()) {
      return;
    }
    ImageResource image;
    image.width = bitmap.dimensions.x;
    image.height = bitmap.dimensions.y;
    image.data = bitmap.alphaType == AlphaType::Premultiplied
                     ? UnpremultiplyRgbaRows(bitmap.pixels, bitmap.dimensions.x,
                                             bitmap.dimensions.y, bitmap.rowBytes)
                     : CopyTightRgbaRows(bitmap.pixels, bitmap.dimensions.x, bitmap.dimensions.y,
                                         bitmap.rowBytes);
    if (image.data.empty()) {
      return;
    }
    drawImage(image, BitmapBlitImageParams(params));
  }

  /**
   * Draws a backend-owned texture snapshot into the given target rectangle.
   *
   * Backends that cannot consume \p texture directly return false. GPU presentation must
   * preserve a usable frame or report that failure; it must not read pixels back as a fallback.
   */
  virtual bool drawTextureSnapshot(const RendererTextureSnapshot& texture, const Box2d& targetRect,
                                   double opacity = 1.0, bool pixelated = false) {
    (void)texture;
    (void)targetRect;
    (void)opacity;
    (void)pixelated;
    return false;
  }

  /**
   * Draws pre-shaped text with the provided paint parameters.
   */
  virtual void drawText(Registry& registry, const components::ComputedTextComponent& text,
                        const TextParams& params) = 0;

  /**
   * Captures a CPU-readable snapshot of the current frame buffer for testing or downstream
   * consumers. The snapshot must remain valid after the render pass completes.
   */
  [[nodiscard]] virtual RendererBitmap takeSnapshot() const = 0;

  /**
   * Captures a CPU-readable snapshot while allowing a low-priority caller to abort the readback.
   *
   * Backends whose snapshots are already bounded may inherit this default. GPU backends should
   * override it and poll \p shouldCancel while waiting for mapped readback data.
   */
  [[nodiscard]] virtual RendererBitmap takeSnapshotInterruptibly(
      const std::function<bool()>& shouldCancel) const {
    if (shouldCancel && shouldCancel()) {
      return {};
    }
    RendererBitmap result = takeSnapshot();
    return shouldCancel && shouldCancel() ? RendererBitmap{} : std::move(result);
  }

  /**
   * Consume readback diagnostics accumulated by this renderer backend.
   * Backends without asynchronous GPU readback return zeroed stats.
   */
  [[nodiscard]] virtual RendererReadbackStats consumeReadbackStats() { return {}; }

  /// Observe readback diagnostics without clearing them.
  [[nodiscard]] virtual RendererReadbackStats peekReadbackStats() const { return {}; }

  /// Return resource-admission diagnostics for the current frame.
  [[nodiscard]] virtual RendererResourceStats resourceStats() const { return {}; }

  /// Shared driver-side filter preparation budget for this renderer family, when supported.
  [[nodiscard]] virtual RendererFilterPreparationBudget* filterPreparationBudget() {
    return nullptr;
  }

  /// Shared per-frame CSS mask rasterization work budget for this renderer family, when supported.
  [[nodiscard]] virtual RendererCssMaskRasterWorkBudget* cssMaskRasterWorkBudget() {
    return nullptr;
  }

  /// Cause the next local filter raster allocation to fail in a boundary test.
  virtual void injectFilterLocalRasterAllocationFailureForTesting() {}

  /**
   * Captures the current frame buffer as a backend-owned GPU texture.
   *
   * Returns nullptr for backends that cannot expose a directly-sampleable
   * texture. When non-null, the returned snapshot owns the texture lifetime
   * needed by downstream presentation code.
   */
  [[nodiscard]] virtual std::shared_ptr<const RendererTextureSnapshot> takeTextureSnapshot() {
    return nullptr;
  }

  /**
   * Borrows the current backend-owned GPU texture for a synchronous presentation operation.
   *
   * The returned view is invalidated by the next frame, by \ref takeTextureSnapshot, or by
   * renderer destruction. Callers that retain the texture after returning must use
   * \ref takeTextureSnapshot instead.
   */
  [[nodiscard]] virtual const RendererTextureSnapshot* borrowTextureSnapshot()
      UTILS_LIFETIME_BOUND {
    return nullptr;
  }

  /// Returns true when offscreen payloads can stay on the GPU for composition on this renderer's
  /// device. This does not imply that a texture can be handed to another thread or device.
  [[nodiscard]] virtual bool supportsTextureSnapshotCompositing() const {
    return requiresTextureSnapshotPresentation();
  }

  /// Returns true when existing presentation callers require direct \ref takeTextureSnapshot
  /// handoff. This legacy transport policy does not describe GPU composition capability. A false
  /// result does not authorize CPU readback during composition or qualify a GPU presentation path.
  [[nodiscard]] virtual bool requiresTextureSnapshotPresentation() const { return false; }

  /**
   * Creates an independent offscreen renderer instance of the same type as this one.
   * Used for rendering sub-documents into intermediate pixmaps when a backend needs an isolated
   * offscreen pass (e.g., for feImage with SVG content).
   * Returns nullptr if offscreen rendering is not supported.
   */
  [[nodiscard]] virtual std::unique_ptr<RendererInterface> createOffscreenInstance() const {
    return nullptr;
  }

  /// Install a zero-default hook entered from inside offscreen backend construction.
  virtual void setOffscreenCreationHookForTesting(std::function<void()> /*hook*/) {}

  /// Sets the per-frame surface budget this renderer shares with its offscreens to \p limits,
  /// clamped to the production defaults. Unlike the tighten-only budget hooks it can raise a
  /// limit lowered earlier, which tests of the budget-direct fallback need: a budget below one
  /// canvas-sized surface refuses every tile until the slots are drawn directly, and only a raised
  /// budget then holds the frame target that composes them. The limits apply to the next
  /// reservation; a refusal already latched this frame stays until the frame's budget resets.
  /// Renderers without a surface budget ignore it.
  virtual void replaceSurfaceBudgetLimitsForTesting(RendererSurfaceBudget::Limits /*limits*/) {}

  /// Number of filter-budget command-buffer chunks submitted by this renderer family.
  [[nodiscard]] virtual std::uint64_t filterBudgetChunksForTesting() const { return 0; }

  /**
   * Enable or disable the backend's geometry debug overlay.
   *
   * Geode observes geometry at the actual Slug GPU submission boundary and
   * renders the dynamically-dilated post-vertex convex fan represented by
   * each `EncodedPath::boundingVertices` array as one frame-final root-target
   * wireframe pass. Default off. Backends without a debug overlay ignore the call.
   */
  virtual void setDebugGeometryOverlay(bool /*enabled*/) {}

  /// Whether the backend's geometry debug overlay is enabled. Backends
  /// without an overlay always report false.
  [[nodiscard]] virtual bool debugGeometryOverlay() const { return false; }

  /**
   * Begins mask rendering with an explicit coverage mode.
   *
   * Appended after the legacy virtual surface to preserve existing vtable slot order. The default
   * compatibility implementation delegates to the one-argument luminance entry point. Backends
   * that support `MaskType::Alpha` override this overload.
   *
   * @param maskBounds Optional clip rect for the mask region.
   * @param maskType Whether mask coverage comes from luminance or alpha.
   */
  virtual void pushMask(const std::optional<Box2d>& maskBounds, MaskType maskType) {
    (void)maskType;
    pushMask(maskBounds);
  }

  /**
   * Sets the glyph cap: the most glyph occurrences one frame draws and the most unique glyph
   * resources it admits. Text past the cap is not drawn in that frame. Backends that keep glyph
   * outlines resident across frames also cap each document's resident outlines at this count.
   *
   * The aggregate budgets still apply and can be reached first. TinySkia charges every glyph
   * occurrence one draw call, two when the text is stroked, against
   * \ref RendererDrawBudget::kMaximumDrawCalls, and its outline decode against
   * \ref RendererTextMaterializationBudget::kMaximumBytes, which admits tens of thousands of glyphs
   * per frame depending on outline complexity. Geode charges that byte budget for each cache miss
   * (its decode and its entry) and for per-occurrence path copies of stroked, gradient, and
   * pattern text, and charges draws against its frame geometry budget. Lowering the cap bounds
   * per-frame text work for untrusted documents.
   *
   * Offscreen instances from \ref createOffscreenInstance share the cap. Backends and builds
   * without text ignore the call.
   *
   * The initial cap is \ref RendererTextMaterializationBudget::kDefaultMaximumGlyphs.
   *
   * @param maximumGlyphs Maximum glyph occurrences and unique glyph resources admitted per frame.
   */
  virtual void setMaximumGlyphs(std::size_t maximumGlyphs) { (void)maximumGlyphs; }

  /// The glyph cap set by \ref setMaximumGlyphs, or 0 for a backend or build without text.
  [[nodiscard]] virtual std::size_t maximumGlyphs() const { return 0; }

  /**
   * Begins a mask with an explicit luminance color space.
   *
   * Legacy implementations retain their sRGB behavior through the two-argument overload.
   * Backends supporting linearRGB masks override this entry point.
   *
   * @param maskBounds Optional mask region in local coordinates.
   * @param maskType Whether coverage comes from luminance or alpha.
   * @param colorInterpolation Color space for luminance conversion; auto chooses sRGB.
   */
  virtual void pushMask(const std::optional<Box2d>& maskBounds, MaskType maskType,
                        ColorInterpolation colorInterpolation) {
    (void)colorInterpolation;
    pushMask(maskBounds, maskType);
  }

  /**
   * Begin capturing an isolated alpha mask layer to be composited onto the active surface
   * when \ref popMaskCompositeLayer is called.
   *
   * @param mode Porter-Duff operator combining the captured layer (source) with the existing
   *   target surface (destination), replacing the target pixels.
   */
  virtual void pushMaskCompositeLayer(MaskCompositeMode mode) { (void)mode; }

  /// Composite the layer captured since \ref pushMaskCompositeLayer onto the previous surface.
  virtual void popMaskCompositeLayer() {}

  /**
   * Renders the given SVG document and reports the warnings found while preparing it.
   *
   * Preparation resolves references, loads external resources, and builds the render tree.
   * Recoverable problems found on the way, such as an unresolved `href` or the parse warnings of
   * an SVG document loaded for `<use href="other.svg#id">`, are appended to @p warningSink instead
   * of being printed, so the host decides how to surface them. A preparation step that reuses
   * cached results does not report its warnings again, so a document that has not changed since
   * the previous draw usually reports none.
   *
   * Every implementation must deliver the warnings of the preparation it performs to
   * @p warningSink; one that renders through \ref RendererDriver passes the sink to the driver's
   * constructor.
   *
   * The consumer of a \ref ParseWarningSink::Streaming sink runs on the calling thread at the end
   * of the draw, when the draw has released its access to the document. If the caller has access to
   * the document around this call, the consumer still runs with that access, and must not wait for
   * a thread that needs the document.
   *
   * @param document The SVG document to render.
   * @param warningSink Receives preparation warnings. Pass \ref ParseWarningSink::Disabled to
   *   discard them.
   */
  virtual void draw(SVGDocument& document, ParseWarningSink& warningSink) = 0;

  /**
   * Captures a CPU-readable snapshot preserving the backend's premultiplied alpha representation
   * when available, avoiding an unpremultiply/repremultiply round-trip for compositor tile blits.
   *
   * Backends that do not expose a premultiplied buffer inherit the default \ref takeSnapshot
   * implementation.
   */
  [[nodiscard]] virtual RendererBitmap takePremultipliedSnapshot() const { return takeSnapshot(); }

protected:
  /// Sets the scheduler that document preparation borrows; see \ref preparationScheduler.
  void setPreparationScheduler(StylePassScheduler scheduler) { preparationScheduler_ = scheduler; }

private:
  friend class Renderer;
  StylePassScheduler preparationScheduler_ = {};
};

}  // namespace donner::svg
