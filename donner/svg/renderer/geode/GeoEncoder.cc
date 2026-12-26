#include "donner/svg/renderer/geode/GeoEncoder.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/VectorMap.h"
#include "donner/gpu/Device.h"
#include "donner/gpu/shader/LinkedProjection.h"
#include "donner/gpu/shader/programs/SlugFill.h"
#include "donner/gpu/shader/programs/SlugGradient.h"
#include "donner/gpu/shader/programs/SlugMask.h"
#include "donner/svg/renderer/ImageSampling.h"
#include "donner/svg/renderer/PixelFormatUtils.h"
#include "donner/svg/renderer/geode/GeodeBufferPool.h"
#include "donner/svg/renderer/geode/GeodeDevice.h"
#include "donner/svg/renderer/geode/GeodeFillTolerance.h"
#include "donner/svg/renderer/geode/GeodeGpuContext.h"
#include "donner/svg/renderer/geode/GeodeImagePipeline.h"
#include "donner/svg/renderer/geode/GeodePathEncoder.h"
#include "donner/svg/renderer/geode/GeodePipeline.h"
#include "donner/svg/renderer/geode/GeodeResidentPathComponent.h"
#include "donner/svg/renderer/geode/GeodeTextureEncoder.h"
#include "donner/svg/resources/ImageResource.h"

namespace donner::geode {

namespace {

/// Round size up to a multiple of 4 (WebGPU requires buffer sizes to be
/// multiples of 4 for COPY_SRC/COPY_DST operations).
constexpr uint64_t roundUp4(uint64_t size) {
  return (size + 3u) & ~uint64_t{3u};
}

/// Round `value` up to a multiple of `alignment` (a power of two).
constexpr uint64_t alignUp(uint64_t value, uint64_t alignment) {
  return (value + alignment - 1u) & ~(alignment - 1u);
}

// WebGPU binding offset alignment requirements for the per-draw arenas.
//
// Storage buffer bind-group offset: defaults to 256 in the WebGPU limits
// every Geode backend follows (the spec-mandated floor for portability). Querying the
// device's `minStorageBufferOffsetAlignment` would let us tighten this
// to 16 or 32 on modern adapters, but 256 is safe everywhere and the
// wasted-tail memory is negligible at typical path sizes.
constexpr uint64_t kStorageOffsetAlignment = 256u;
// The resident slab allocates slot ranges aligned only to
// kStorageOffsetAlignment, while the region layout inside a slot uses the
// per-region constant; absolute offsets stay valid for uniform bindings
// only while the slab's allocation alignment also satisfies the uniform
// alignment. Pin the coupling so a future divergence fails at compile time
// instead of as a device-dependent binding validation error.
static_assert(kStorageOffsetAlignment % kUniformOffsetAlignment == 0,
              "resident slab allocation alignment must satisfy uniform binding alignment");

// Size of the zero-filled slot bound in place of an empty storage class.
// WebGPU rejects a zero-sized storage binding, and it also rejects a binding
// smaller than ONE element of the WGSL array it feeds: a binding declared
// `array<T>` must expose at least `sizeof(T)` bytes even when the shader
// never indexes it. The widest element any of these bindings carries is the
// 8-byte `Band` struct, so anything below 8 fails bind-group validation at
// submit time and invalidates the whole command buffer. 16 keeps a margin
// for a future vec4-shaped element and still fits inside the 256-byte
// alignment padding every one of these allocations already reserves, so it
// costs no additional bytes anywhere.
constexpr uint64_t kStorageDummyBytes = 16u;
static_assert(kStorageDummyBytes % sizeof(uint32_t) == 0,
              "storage dummy must be a whole number of u32 elements");

using Uniforms = gpu::shader::programs::SlugFillParams;

uint32_t FillBinding(std::string_view name) {
  const auto* resource = DONNER_LINKED_SHADER_ARTIFACT(SlugFill).resource(name);
  UTILS_RELEASE_ASSERT(resource);
  return resource->binding;
}

static_assert(sizeof(Uniforms) == 448, "Uniforms struct layout mismatch");

/// Rows the stop ramp starts at inside a gradient paint block. Must match the
/// layout documented beside `paintData` in `donner/gpu/shader/programs/SlugFillSource.h`;
/// `kGradientPaintBlockRows` is the block's total row count.
constexpr uint32_t kPaintStopColorRow = 5u;
constexpr uint32_t kPaintStopOffsetRow = 21u;
constexpr uint32_t kPaintBlockRows = kGradientPaintBlockRows;
constexpr uint64_t kPaintBlockBytes = kPaintBlockRows * 16u;

/// Paint modes shared with `donner/gpu/shader/programs/SlugFillSource.h`.
constexpr uint32_t kPaintModeLinearGradient = 2u;
constexpr uint32_t kPaintModeRadialGradient = 3u;

/// Write the 4x4 identity matrix in column-major order.
void writeIdentityMvp(float* out16) {
  out16[0] = 1.0f;
  out16[1] = 0.0f;
  out16[2] = 0.0f;
  out16[3] = 0.0f;
  out16[4] = 0.0f;
  out16[5] = 1.0f;
  out16[6] = 0.0f;
  out16[7] = 0.0f;
  out16[8] = 0.0f;
  out16[9] = 0.0f;
  out16[10] = 1.0f;
  out16[11] = 0.0f;
  out16[12] = 0.0f;
  out16[13] = 0.0f;
  out16[14] = 0.0f;
  out16[15] = 1.0f;
}

/// Compose the orthographic target-pixel -> clip-space mapping with an
/// affine transform IN DOUBLE precision, returning the composed affine.
/// The record's two-row transform format carries the result; the vertex
/// stage then multiplies it by an identity uniform, so no float32
/// rounding enters the composition.
Transform2d composeOrthographicMvp(uint32_t targetWidth, uint32_t targetHeight,
                                   const Transform2d& t) {
  const double sx = 2.0 / static_cast<double>(targetWidth);
  const double sy = -2.0 / static_cast<double>(targetHeight);
  // clip = scale(sx, sy) * translate(-1, +1) * t  (row-major convention)
  Transform2d result;
  result.data[0] = sx * t.data[0];
  result.data[1] = sy * t.data[1];
  result.data[2] = sx * t.data[2];
  result.data[3] = sy * t.data[3];
  result.data[4] = sx * t.data[4] - 1.0;
  result.data[5] = sy * t.data[5] + 1.0;
  return result;
}

/// The Slug pixel-to-path mapping for a path-to-target-pixel transform; see
/// `gpu::shader::programs::ComputeSlugPixelMapping` for the precision contract.
/// @param targetFromPath Affine taking path space to target pixels.
gpu::shader::programs::SlugPixelMapping ComputePixelMapping(const Transform2d& targetFromPath) {
  return gpu::shader::programs::ComputeSlugPixelMapping(
      targetFromPath.data[0], targetFromPath.data[1], targetFromPath.data[2],
      targetFromPath.data[3], targetFromPath.data[4], targetFromPath.data[5]);
}

/// Writes the mapping for `targetFromPath` into a fill, gradient or mask parameter block.
template <typename ParamsT>
void writePixelMapping(ParamsT& params, const Transform2d& targetFromPath) {
  gpu::shader::programs::WriteSlugPixelMapping(params, ComputePixelMapping(targetFromPath));
}

/// Build a column-major 4x4 matrix from an affine `Transform2d` and write it
/// into the first 16 floats of the output array. Used for the `mvp` and
/// `patternFromPath` uniform fields - both expect mat4x4 layout even though
/// the 2D content only needs a 2x3 affine.
void affineToMat4(const Transform2d& t, float* out16) {
  const double a = t.data[0];
  const double b = t.data[1];
  const double c = t.data[2];
  const double d = t.data[3];
  const double e = t.data[4];
  const double f = t.data[5];
  // col0
  out16[0] = static_cast<float>(a);
  out16[1] = static_cast<float>(b);
  out16[2] = 0.0f;
  out16[3] = 0.0f;
  // col1
  out16[4] = static_cast<float>(c);
  out16[5] = static_cast<float>(d);
  out16[6] = 0.0f;
  out16[7] = 0.0f;
  // col2
  out16[8] = 0.0f;
  out16[9] = 0.0f;
  out16[10] = 1.0f;
  out16[11] = 0.0f;
  // col3
  out16[12] = static_cast<float>(e);
  out16[13] = static_cast<float>(f);
  out16[14] = 0.0f;
  out16[15] = 1.0f;
}

/// Most stops a gradient's draw parameters carry inline: the gradient uniform's stop arrays and a
/// fill slot's paint block both hold this many. Must match `kMaxStops` in
/// `donner/gpu/shader/programs/SlugGradientSource.h` and in
/// `donner/gpu/shader/programs/SlugFillSource.h`. A gradient with more stops draws through the
/// gradient pipeline, which then reads every stop from a stop ramp texture.
constexpr uint32_t kMaxGradientStops = gpu::shader::programs::kSlugGradientMaxStops;
static_assert(kPaintStopColorRow + kMaxGradientStops <= kPaintStopOffsetRow &&
                  kPaintStopOffsetRow + kMaxGradientStops / 4u <= kPaintBlockRows,
              "gradient paint block is too small for its stop ramp");

using GradientUniforms = gpu::shader::programs::SlugGradientParams;
static_assert(GeoEncoder::kMaxSceneGradientStops == kMaxGradientStops,
              "the scene batch's paint block carries the same stops as the gradient uniform");
static_assert(sizeof(EncodedPath::Band) == sizeof(gpu::shader::programs::SlugGradientBand));
static_assert(offsetof(EncodedPath::Band, curveStart) ==
              offsetof(gpu::shader::programs::SlugGradientBand, curveStart));
static_assert(offsetof(EncodedPath::Band, curveCount) ==
              offsetof(gpu::shader::programs::SlugGradientBand, curveCount));

/// Widest row of a gradient stop ramp, in texels. A ramp with more stops wraps onto further pairs
/// of rows (see `stopRamp` in `donner/gpu/shader/programs/SlugGradientSource.h`).
constexpr uint32_t kStopRampMaxWidth = 1024u;
/// Bytes per RGBA32Float ramp texel.
constexpr uint32_t kStopRampTexelBytes = 16u;
/// Ramp widths are a whole number of 256-byte rows, the row pitch a texture upload requires.
constexpr uint32_t kStopRampWidthGranule = 256u / kStopRampTexelBytes;
static_assert(GeoEncoder::kMaxGradientRampStops / kStopRampMaxWidth * 2u <= 8192u,
              "a full stop ramp must fit the smallest maximum texture extent a device reports");

using GradientStop = LinearGradientParams::Stop;
/// Floats per stop in a ramp's key: the offset, then straight-alpha RGBA.
constexpr size_t kStopKeyFloats = 5u;
static_assert(sizeof(GradientStop) == kStopKeyFloats * sizeof(float),
              "stop ramp keys copy and compare stops bytewise");

/// Whether a gradient with \p stops stops can be drawn: it has one, and no more than a ramp holds.
bool drawableStopCount(size_t stops) {
  return stops != 0u && stops <= GeoEncoder::kMaxGradientRampStops;
}

/// FNV-1a hash of the bytes of \p stops, which buckets the ramps an encoder has bound.
uint64_t hashStops(std::span<const GradientStop> stops) {
  uint64_t hash = 14695981039346656037ull;
  const auto* bytes = reinterpret_cast<const uint8_t*>(stops.data());
  for (size_t i = 0; i < stops.size_bytes(); ++i) {
    hash = (hash ^ bytes[i]) * 1099511628211ull;
  }
  return hash;
}

/// Whether \p ramp holds exactly \p stops.
bool rampHolds(const GeodeGradientRamp& ramp, std::span<const GradientStop> stops) {
  return ramp.stops.size() == stops.size() * kStopKeyFloats &&
         std::memcmp(ramp.stops.data(), stops.data(), stops.size_bytes()) == 0;
}

/// Lays \p stops out as `stopRamp` in `donner/gpu/shader/programs/SlugGradientSource.h` reads
/// them: stop i sits in column `i % width` of row pair `i / width`, its color in the pair's first
/// row and its offset in the red channel of the second.
/// @param stops More stops than the uniform carries inline, at most `kMaxGradientRampStops`.
/// @param extent Receives the ramp's extent.
/// @return RGBA32Float texels, row-major.
std::vector<float> layOutStopRamp(std::span<const GradientStop> stops, gpu::Extent2d& extent) {
  const auto count = static_cast<uint32_t>(stops.size());
  const uint32_t granules = (count + kStopRampWidthGranule - 1u) / kStopRampWidthGranule;
  extent.width = std::min(kStopRampMaxWidth, granules * kStopRampWidthGranule);
  extent.height = (count + extent.width - 1u) / extent.width * 2u;
  std::vector<float> texels(static_cast<size_t>(extent.width) * extent.height * 4u, 0.0f);
  for (uint32_t i = 0; i < count; ++i) {
    const size_t column = i % extent.width;
    const size_t colorRow = static_cast<size_t>(i / extent.width) * 2u;
    std::copy(std::begin(stops[i].rgba), std::end(stops[i].rgba),
              texels.data() + (colorRow * extent.width + column) * 4u);
    texels[((colorRow + 1u) * extent.width + column) * 4u] = stops[i].offset;
  }
  return texels;
}

/// Returns a binding from the verified process-lifetime gradient interface.
/// @param name Authored resource name.
uint32_t GradientBinding(std::string_view name) {
  const auto* resource = DONNER_LINKED_SHADER_ARTIFACT(SlugGradient).resource(name);
  UTILS_RELEASE_ASSERT(resource != nullptr);
  return resource->binding;
}

template <typename UniformT>
void writeBoundingPolygonUniforms(UniformT& uniforms, const EncodedPath& encoded) {
  if (encoded.isAxisAlignedRect) {
    uniforms.fillRule |= 2u;
  }
  uniforms.boundingVertexCount = encoded.boundingVertexCount;
  for (uint32_t i = 0; i < encoded.boundingVertexCount; ++i) {
    uniforms.boundingVertices[i * 2u] = encoded.boundingVertices[i].x;
    uniforms.boundingVertices[i * 2u + 1u] = encoded.boundingVertices[i].y;
  }
}

/// Mirror a record's paint / geometry parameters into the draw-level
/// uniform. Called for every draw whose instances share one paint and one
/// encoded path, which is every draw except a cross-entity batch: the
/// shader's shared-paint entry points read the uniform copy and the draw
/// binds no record of its own.
void copyRecordParamsToUniform(Uniforms& u, const InstanceRecord& r) {
  u.color[0] = r.color[0];
  u.color[1] = r.color[1];
  u.color[2] = r.color[2];
  u.color[3] = r.color[3];
  u.fillRule = r.fillRule;
  u.paintMode = r.paintMode;
  u.patternOpacity = r.patternOpacity;
  u.gridYBase = r.gridYBase;
  u.gridHStride = r.gridHStride;
  u.gridHBandCount = r.gridHBandCount;
  u.gridXBase = r.gridXBase;
  u.gridVStride = r.gridVStride;
  u.gridVBandCount = r.gridVBandCount;
  u.boundingVertexCount = r.boundingVertexCount;
  for (size_t i = 0; i < std::size(u.boundingVertices); ++i) {
    u.boundingVertices[i] = r.boundingVertices[i];
  }
  u.bandBase = r.bandBase;
  u.curveBase = r.curveBase;
  u.vBandBase = r.vBandBase;
  u.vCurveBase = r.vCurveBase;
  u.hGridBase = r.hGridBase;
  u.vGridBase = r.vGridBase;
  u.hRefsBase = r.hRefsBase;
  u.vRefsBase = r.vRefsBase;
  u.clipRect[0] = r.clipRect[0];
  u.clipRect[1] = r.clipRect[1];
  u.clipRect[2] = r.clipRect[2];
  u.clipRect[3] = r.clipRect[3];
  u.clipRectActive = r.clipRectActive;
  u.paintBase = r.paintBase;
  u.gradientSpread = r.gradientSpread;
  u.gradientStopCount = r.gradientStopCount;
}

/// Fill one gradient paint block from resolved gradient parameters. The two
/// gradient kinds share the block, each leaving the other's geometry rows
/// zeroed, so a change of kind rewrites the same region.
template <typename ParamsT>
void writeGradientPaintBlock(float (&rows)[kPaintBlockRows * 4], const ParamsT& params,
                             std::span<const typename ParamsT::Stop> stops) {
  const Transform2d& t = params.gradientFromPath;
  // Row-vector packing: gx = a*px + c*py + e, gy = b*px + d*py + f.
  rows[0] = static_cast<float>(t.data[0]);
  rows[1] = static_cast<float>(t.data[2]);
  rows[2] = static_cast<float>(t.data[4]);
  rows[3] = 0.0f;
  rows[4] = static_cast<float>(t.data[1]);
  rows[5] = static_cast<float>(t.data[3]);
  rows[6] = static_cast<float>(t.data[5]);
  rows[7] = 0.0f;

  const uint32_t stopCount =
      std::min<uint32_t>(kMaxGradientStops, static_cast<uint32_t>(stops.size()));
  for (uint32_t i = 0; i < stopCount; ++i) {
    const auto& s = stops[i];
    float* color = rows + (kPaintStopColorRow + i) * 4u;
    color[0] = s.rgba[0];
    color[1] = s.rgba[1];
    color[2] = s.rgba[2];
    color[3] = s.rgba[3];
    rows[kPaintStopOffsetRow * 4u + i] = s.offset;
  }
}

/// Byte range covering a resident slot's four grid classes, which share one
/// storage binding. Taken as the min/max over the four regions rather than
/// assuming which one is placed first or last, so reordering the layout can
/// never silently produce a range that omits a class or underflows.
struct GridRegionSpan {
  uint64_t offset = 0;
  uint64_t size = 0;
};

GridRegionSpan gridRegionSpan(const GeodeResidentSlot& slot) {
  const uint64_t start =
      std::min({slot.hGrid.offset, slot.vGrid.offset, slot.hRefs.offset, slot.vRefs.offset});
  const uint64_t end =
      std::max({slot.hGrid.offset + slot.hGrid.size, slot.vGrid.offset + slot.vGrid.size,
                slot.hRefs.offset + slot.hRefs.size, slot.vRefs.offset + slot.vRefs.size});
  return {start, end - start};
}

/// Rewrite the geometry and paint bases of a solo resident draw's uniform so
/// they are relative to the sub-ranges its bind group actually binds, rather
/// than to the slab chunk. Each single-class binding starts at its own region,
/// so its base is zero; the four grid classes share one binding covering all
/// of them, so their bases are offsets within that span.
void writeSoloGeometryBases(Uniforms& u, const GeodeResidentSlot& slot) {
  const GridRegionSpan grid = gridRegionSpan(slot);
  u.bandBase = 0u;
  u.curveBase = 0u;
  u.vBandBase = 0u;
  u.vCurveBase = 0u;
  u.hGridBase = static_cast<uint32_t>((slot.hGrid.offset - grid.offset) / sizeof(uint32_t));
  u.vGridBase = static_cast<uint32_t>((slot.vGrid.offset - grid.offset) / sizeof(uint32_t));
  u.hRefsBase = static_cast<uint32_t>((slot.hRefs.offset - grid.offset) / sizeof(uint32_t));
  u.vRefsBase = static_cast<uint32_t>((slot.vRefs.offset - grid.offset) / sizeof(uint32_t));
  // The paint block is bound as its own tight range too. A solo draw never
  // reads it - its entry point compiles in no gradient shading at all - but a
  // base that still pointed into the chunk would be a live lie in the uniform.
  u.paintBase = 0u;
}

/// Gradient kind values shared with `donner/gpu/shader/programs/SlugGradientSource.h`.
constexpr uint32_t kGradientKindLinear = 0u;
constexpr uint32_t kGradientKindRadial = 1u;

}  // namespace

struct GeoEncoder::Impl : public GeodeTextureEncoder::UniformScratch {
  GeodeDevice* device;
  /// The GPU runtime context this encoder records against; the device's, wired in `initImpl`.
  const GeodeGpuContext* gpuContext = nullptr;
  const GeodePipeline* pipeline;
  const GeodeGradientPipeline* gradientPipeline;
  const GeodeImagePipeline* imagePipeline;

  /// Pooled blit-uniform scratch: bump-allocate image-blit uniforms from
  /// the encoder's uniform arena instead of creating one buffer per blit.
  /// Consecutive image draws, and layer composites without a retained
  /// binding, share one growing buffer; a buffer is only created when the
  /// arena grows.
  GeodeTextureEncoder::UniformAllocation allocate(const void* data, uint64_t size,
                                                  uint64_t alignment) override {
    const Allocation alloc = allocInArena(uniformArena, data, size, alignment);
    return {alloc.buffer, alloc.offset, alloc.size};
  }

  /// Per-encoder growable GPU buffer used as a bump-allocation arena
  /// for per-draw data (vertex / band / curve). Replaces the per-fill
  /// `dev.createBuffer` pattern with a single long-lived buffer that each
  /// draw writes into at the current `offset`, then advances.
  ///
  /// Alignment: callers pass the required alignment for the binding.
  /// Vertex buffers need 4-byte offset alignment (WebGPU spec §23.8);
  /// storage buffers need `minStorageBufferOffsetAlignment` which
  /// defaults to 256 in the WebGPU limits every Geode backend follows.
  ///
  /// Lifetime: when the arena grows, the previous buffer is moved into
  /// `retired` and kept alive for the encoder's lifetime. Commands
  /// already recorded into the command encoder that reference the
  /// old buffer remain valid because the owning handle keeps the buffer
  /// alive until the `Arena` itself is destroyed (at encoder destruction,
  /// after `finish()` has submitted all work).
  struct Arena {
    gpu::Buffer buffer;
    uint64_t capacity = 0;
    uint64_t offset = 0;  // Next unused byte within `buffer`.
    /// Stable identity of `buffer` (see `GeodeDevice::AllocateBufferId`),
    /// re-stamped on every growth. Arena buffers are recycled through the
    /// device's buffer pool, so two arenas at different times can hold the
    /// same handle address with completely different contents; anything
    /// that caches across frames must compare this id instead.
    uint64_t bufferId = 0;
    std::vector<gpu::Buffer> retired;
    /// Owned geometry bytes awaiting one bounded upload before submission or buffer growth.
    std::vector<uint8_t> pendingBytes;
    uint64_t pendingOffset = 0;
    gpu::BufferUsage usage = gpu::BufferUsage::CopyDst;
    const char* label = "GeodeArena";
  };
  Arena bandArena;
  Arena curveArena;
  Arena uniformArena;
  /// Analytic dual-ray fill: vertical band/curve SSBOs, dense H/V band-grid lookup
  /// tables, and compact curve references. Bound at bindings 8-13 of the fill pipeline.
  Arena vBandArena;
  Arena vCurveArena;
  Arena gridArena;

  /// Per-instance affine transforms for `fillPathInstanced`.
  /// Packed as two vec4f rows per instance (32 bytes), matching the WGSL
  /// `InstanceTransform` struct. Alignment uses `kStorageOffsetAlignment`
  /// since the binding is storage read-only.
  Arena instanceRecordArena;

  /// Optional cross-frame buffer pool (owned by `RendererGeode::Impl`).
  /// When set, arena growth prefers recycled buffers and arena teardown
  /// returns the fully-grown buffers instead of destroying them. See
  /// `GeodeBufferPool`.
  GeodeBufferPool* bufferPool = nullptr;
  bool arenaWriteFailed = false;
  bool* frameArenaWriteFailed = nullptr;
  bool failNextArenaWriteForTesting = false;
  bool antialias = true;

  void releaseArenaResources(Arena& arena) {
    // With a pool installed, successful-frame buffers are recycled. Otherwise release the
    // handle without explicitly destroying its backing. Submitted WebGPU
    // commands retain their resources until completion; calling destroy()
    // here can invalidate those in-flight commands on some Vulkan drivers.
    if (bufferPool != nullptr && arena.buffer.isValid() && !arenaWriteFailed &&
        !(frameArenaWriteFailed != nullptr && *frameArenaWriteFailed)) {
      bufferPool->release(std::move(arena.buffer), arena.usage, arena.label, arena.capacity);
    }
    arena.buffer = gpu::Buffer();
    arena.retired.clear();
  }

  void releaseOwnedResources() {
    pass = nullptr;
    maskPass = nullptr;

    releaseArenaResources(bandArena);
    releaseArenaResources(curveArena);
    releaseArenaResources(uniformArena);
    releaseArenaResources(vBandArena);
    releaseArenaResources(vCurveArena);
    releaseArenaResources(gridArena);

    releaseArenaResources(instanceRecordArena);
    transientResources.clear();
  }

  // When true, this encoder owns its `commandEncoder` and `finish()`
  // calls `commandEncoder.finish()` + `queue().submit()`. When false
  // (shared-CommandEncoder mode), the encoder is borrowed from the
  // caller (`RendererGeode`) and `finish()` only ends any open pass.
  bool ownsCommandEncoder = true;

  /// Allocate `size` bytes in `arena` at an offset aligned to
  /// `alignment`, growing if necessary. Writes `size` bytes of `data`
  /// into the buffer via `queue.writeBuffer`. Returns the
  /// (buffer, offset) pair the draw should bind. The returned handle is a
  /// value snapshot so a later growth of the same arena cannot retarget an
  /// earlier allocation to the replacement buffer.
  struct Allocation {
    /// Identity snapshot of the arena buffer at allocation time: a later growth of the same
    /// arena installs a different buffer, and this reference still names the one written here.
    gpu::BufferRef buffer;
    uint64_t offset;
    uint64_t size;
    /// Stable identity of `buffer`; see `Arena::bufferId`.
    uint64_t bufferId = 0;
  };
  /// One shared uniform allocation for every scene-batch draw this encoder
  /// records while the uniform bytes stay unchanged (identity mvp plus
  /// frame-constant viewport / clip / antialias state, so in practice all
  /// batches of a frame). Sharing keeps the batch bind-group cache key
  /// stable across batches and frames and drops the per-batch uniform
  /// write.
  std::vector<uint8_t> sceneBatchUniformBytes;
  Allocation sceneBatchUniformAlloc = {};

  Allocation allocSceneBatchUniform(const Uniforms& u) {
    const auto* bytes = reinterpret_cast<const uint8_t*>(&u);
    if (sceneBatchUniformAlloc.buffer.isValid() &&
        sceneBatchUniformBytes.size() == sizeof(Uniforms) &&
        std::memcmp(sceneBatchUniformBytes.data(), bytes, sizeof(Uniforms)) == 0) {
      return sceneBatchUniformAlloc;
    }
    sceneBatchUniformAlloc =
        allocInArena(uniformArena, &u, sizeof(Uniforms), kUniformOffsetAlignment);
    sceneBatchUniformBytes.assign(bytes, bytes + sizeof(Uniforms));
    return sceneBatchUniformAlloc;
  }

  void recordArenaWriteFailure() {
    arenaWriteFailed = true;
    if (frameArenaWriteFailed != nullptr) {
      *frameArenaWriteFailed = true;
    }
  }

  bool writeFrameBytes(const gpu::Buffer& buffer, uint64_t offset, std::span<const uint8_t> bytes) {
    if (std::exchange(failNextArenaWriteForTesting, false)) {
      recordArenaWriteFailure();
    }
    if (!arenaWriteFailed && gpuContext->gpuDevice->writeBuffer(buffer, offset, bytes).hasError()) {
      recordArenaWriteFailure();
    }
    return !arenaWriteFailed;
  }

  void flushArena(Arena& arena) {
    if (!arena.pendingBytes.empty()) {
      writeFrameBytes(arena.buffer, arena.pendingOffset, arena.pendingBytes);
      arena.pendingBytes.clear();
    }
  }

  void stageArenaBytes(Arena& arena, uint64_t offset, std::span<const uint8_t> bytes) {
    constexpr std::size_t kMaximumStagedBytes = 64u * 1024u;
    if (bytes.size() >= kMaximumStagedBytes) {
      flushArena(arena);
      writeFrameBytes(arena.buffer, offset, bytes);
      return;
    }
    if (!arena.pendingBytes.empty() &&
        offset - arena.pendingOffset + bytes.size() > kMaximumStagedBytes) {
      flushArena(arena);
    }
    if (arena.pendingBytes.empty()) {
      arena.pendingOffset = offset;
    }
    if (arena.pendingBytes.capacity() == 0) {
      arena.pendingBytes.reserve(kMaximumStagedBytes);
    }
    const std::size_t relativeOffset = static_cast<std::size_t>(offset - arena.pendingOffset);
    arena.pendingBytes.resize(relativeOffset + bytes.size(), 0);
    std::copy(bytes.begin(), bytes.end(), arena.pendingBytes.begin() + relativeOffset);
  }

  void flushArenas() {
    for (Arena* arena : {&bandArena, &curveArena, &uniformArena, &vBandArena, &vCurveArena,
                         &gridArena, &instanceRecordArena}) {
      flushArena(*arena);
      std::vector<uint8_t>().swap(arena->pendingBytes);
    }
  }

  /// Grow `arena` so at least `size` bytes fit from offset 0: retire the
  /// current buffer (already-recorded commands keep referencing it through
  /// encoder submission) and install a pooled or fresh larger one. Returns
  /// with `arena.offset == 0`.
  void growArena(Arena& arena, uint64_t size) {
    flushArena(arena);
    {
      if (arena.buffer.isValid()) {
        arena.retired.push_back(std::move(arena.buffer));
      }
      constexpr uint64_t kMinGrow = uint64_t{64} * 1024;
      uint64_t newCap = std::max(arena.capacity * 2u, kMinGrow);
      while (newCap < size) {
        newCap *= 2;
      }
      // Prefer a pooled buffer recycled from a previous frame's encoder
      // (steady-state bufferCreates -> 0). Falls
      // back to a fresh allocation when the pool has no fit.
      if (bufferPool != nullptr) {
        uint64_t pooledCapacity = 0;
        gpu::Buffer pooled = bufferPool->acquire(arena.usage, arena.label, newCap, &pooledCapacity);
        if (pooled.isValid()) {
          arena.buffer = std::move(pooled);
          arena.capacity = pooledCapacity;
        }
      }
      if (!arena.buffer.isValid()) {
        gpu::Result<gpu::Buffer> created = gpuContext->gpuDevice->createBuffer(
            gpu::BufferDescriptor{arena.label, newCap, arena.usage});
        UTILS_RELEASE_ASSERT_MSG(!created.hasError(), "Geode arena buffer creation failed");
        arena.buffer = std::move(created).result();
        arena.capacity = newCap;
      }
      // Fresh identity for the new backing buffer, pooled or not: the
      // contents restart at offset 0 and share nothing with the retired
      // buffer, even when the pool hands back the same handle address.
      arena.bufferId = GeodeDevice::AllocateBufferId();
      arena.offset = 0;
    }
  }

  /// One packed grid-arena allocation holding the four dense grid classes
  /// back to back, plus each class's element base within it.
  struct GridSpan {
    Allocation alloc;
    uint32_t hGridBase = 0;
    uint32_t vGridBase = 0;
    uint32_t hRefsBase = 0;
    uint32_t vRefsBase = 0;
  };

  /// Staging buffer for `allocGridSpan`, kept across draws so packing a
  /// span does not allocate.
  std::vector<uint32_t> gridSpanScratch;

  /// Pack `hBandGrid | vBandGrid | curveIndices | vCurveIndices` into ONE
  /// grid-arena allocation.
  ///
  /// The solid-fill pipeline reaches all four classes through a single
  /// storage binding and indexes each one by element base, so inside the
  /// allocation they only need u32 packing - not the 256-byte binding
  /// alignment each would need as a binding of its own. Packing them also
  /// keeps the bound range free of bytes nobody writes: WebGPU has to
  /// zero-fill every byte a binding exposes before the first draw that
  /// could read it, so alignment padding inside the range would turn each
  /// cold draw into a clear of that padding.
  ///
  /// An empty class takes one zero element so its base stays inside the
  /// range; the shader's band-count gates never read it. The span always
  /// holds at least the four of them, so it clears WebGPU's one-element
  /// minimum for the `array<u32>` binding on its own.
  ///
  /// The tradeoff: this copies the four class arrays into one staging
  /// buffer, so the draw pays an O(grid bytes) CPU memcpy that four separate
  /// allocations did not, and saves three of its four `writeBuffer` calls.
  /// The scratch buffer is reused across draws, so the copy does not
  /// allocate.
  GridSpan allocGridSpan(const EncodedPath& encoded) {
    gridSpanScratch.clear();
    auto append = [&](const std::vector<uint32_t>& src) {
      const uint32_t base = static_cast<uint32_t>(gridSpanScratch.size());
      if (src.empty()) {
        gridSpanScratch.push_back(0u);
      } else {
        gridSpanScratch.insert(gridSpanScratch.end(), src.begin(), src.end());
      }
      return base;
    };
    GridSpan span;
    span.hGridBase = append(encoded.hBandGrid);
    span.vGridBase = append(encoded.vBandGrid);
    span.hRefsBase = append(encoded.curveIndices);
    span.vRefsBase = append(encoded.vCurveIndices);
    span.alloc = allocInArena(gridArena, gridSpanScratch.data(),
                              gridSpanScratch.size() * sizeof(uint32_t), kStorageOffsetAlignment);
    return span;
  }

  Allocation allocInArena(Arena& arena, const void* data, uint64_t size, uint64_t alignment) {
    uint64_t alignedOffset = (arena.offset + alignment - 1) & ~(alignment - 1);
    if (alignedOffset + size > arena.capacity) {
      growArena(arena, size);
      alignedOffset = 0;
    }
    if (std::exchange(failNextArenaWriteForTesting, false)) {
      recordArenaWriteFailure();
    }
    if (!arenaWriteFailed) {
      stageArenaBytes(arena, alignedOffset,
                      std::span<const uint8_t>(static_cast<const uint8_t*>(data), size));
    }
    arena.offset = alignedOffset + size;
    return {arena.buffer, alignedOffset, size, arena.bufferId};
  }

  /// Look up, or build, the bind group a scene batch draws with.
  ///
  /// A cacheable key is one whose every buffer has a stable identity, so a hit really names the
  /// same buffers; the device's cache owns those groups across frames. A group that cannot be
  /// keyed goes to the per-frame arena instead of being cached, so it is released at the frame
  /// boundary rather than matched by a later batch.
  ///
  /// @param cacheKey Identity of the batch's bindings.
  /// @param cacheable Whether every buffer in the key has a stable identity.
  /// @param entries Bind group entries to create the group from on a miss.
  /// @return The bind group, or null when creation failed.
  const gpu::BindGroup* resolveSceneBatchBindGroup(
      const GeodeDevice::SceneBatchBindGroupKey& cacheKey, bool cacheable,
      std::vector<gpu::BindGroupEntry> entries) {
    if (cacheable) {
      if (const gpu::BindGroup* cached = device->findSceneBatchBindGroup(cacheKey)) {
        return cached;
      }
    }

    gpu::Result<gpu::BindGroup> created =
        gpuContext->gpuDevice->createBindGroup(gpu::BindGroupDescriptor{
            "GeodeSceneBatchBindGroup", pipeline->bindGroupLayout(), std::move(entries)});
    if (created.hasError()) {
      return nullptr;
    }
    if (cacheable) {
      // The cache takes ownership of the handle.
      return &device->storeSceneBatchBindGroup(cacheKey, std::move(created).result());
    }
    // Defensive only: every buffer that can reach this call is stamped at creation, so no live
    // path produces a zero id today. Hand the handle to the encoder's per-frame arena so that if
    // one ever does, the bind group is released at the frame boundary instead of leaking.
    return &transientResources.retain(std::move(created).result());
  }

  /// Pack one instance record per instanced draw into the per-frame record arena.
  ///
  /// Each instance's own affine replaces the shared record's transform, composed with the
  /// orthographic target mapping the shader expects. Returns an empty allocation when the packed
  /// transform span does not carry exactly eight floats per instance, which leaves the caller on
  /// the shared identity record.
  ///
  /// @param record Record shared by every instance, supplying everything but the transform.
  /// @param instanceCount Number of instances in the draw.
  /// @param instanceTransforms Packed per-instance affines, eight floats each.
  Allocation packInstanceRecords(const InstanceRecord& record, uint32_t instanceCount,
                                 std::span<const float> instanceTransforms) {
    const size_t packedCount = static_cast<size_t>(instanceCount) * 8u;
    if (instanceTransforms.size() != packedCount) {
      return Allocation{};
    }

    std::vector<InstanceRecord> records(instanceCount, record);
    for (uint32_t i = 0; i < instanceCount; ++i) {
      Transform2d t;
      t.data[0] = instanceTransforms[i * 8u + 0u];
      t.data[1] = instanceTransforms[i * 8u + 4u];
      t.data[2] = instanceTransforms[i * 8u + 1u];
      t.data[3] = instanceTransforms[i * 8u + 5u];
      t.data[4] = instanceTransforms[i * 8u + 2u];
      t.data[5] = instanceTransforms[i * 8u + 6u];
      const Transform2d composed = composeOrthographicMvp(targetWidth, targetHeight, t);
      InstanceRecord& rec = records[i];
      writePixelMapping(rec, t);
      rec.pixelMappingSource = 1u;
      rec.transformRow0[0] = static_cast<float>(composed.data[0]);
      rec.transformRow0[1] = static_cast<float>(composed.data[2]);
      rec.transformRow0[2] = static_cast<float>(composed.data[4]);
      rec.transformRow0[3] = 0.0f;
      rec.transformRow1[0] = static_cast<float>(composed.data[1]);
      rec.transformRow1[1] = static_cast<float>(composed.data[3]);
      rec.transformRow1[2] = static_cast<float>(composed.data[5]);
      rec.transformRow1[3] = 0.0f;
    }
    const uint64_t recordBytes = static_cast<size_t>(instanceCount) * sizeof(InstanceRecord);
    return allocInArena(instanceRecordArena, records.data(), recordBytes, kStorageOffsetAlignment);
  }

  /// Allocate a read-only storage binding for `byteCount` bytes of `data`,
  /// rounding the size up to a multiple of 4. When `byteCount == 0` (a
  /// degenerate axis with no vertical band data, or an empty grid) a zeroed
  /// dummy slot of `kStorageDummyBytes` is bound instead, since WebGPU
  /// rejects zero-sized storage bindings. The shader gates on the band-count
  /// uniform so it never dereferences the dummy slot.
  Allocation allocStorageOrDummy(Arena& arena, const void* data, uint64_t byteCount) {
    if (byteCount == 0) {
      static const uint32_t kZero[kStorageDummyBytes / sizeof(uint32_t)] = {};
      return allocInArena(arena, kZero, sizeof(kZero), kStorageOffsetAlignment);
    }
    return allocInArena(arena, data, roundUp4(byteCount), kStorageOffsetAlignment);
  }

  // ---- GPU residence -------------------------------------------------
  // Defined out-of-line below `FillDrawArgs` (they reference it). See the
  // `GeodeResidentSlot` header and `submitResidentFillDraw` for the flow.

  /// Populate the batch-level Uniforms block from args. The single
  /// source of truth shared by the arena submitFillDraw and the resident
  /// submitResidentFillDraw, so a path that flips between the two paths
  /// (clip toggling) produces byte-identical uniforms.
  void populateBatchUniform(Uniforms& u, const FillDrawArgs& args, const Transform2d& mvpTransform,
                            bool identityMvp);

  /// Populate the draw-level uniform of a scene batch exactly as `fillPathSceneBatch` does: the
  /// identity mvp, so each record's transform maps on its own, and the target, clip and
  /// anti-aliasing state every instance of the batch shares. `populateBatchUniform` reads no
  /// paint from its arguments; a batch's paint and fill rule ride in its records.
  void populateSceneBatchUniform(Uniforms& u);

  /// The draw-level uniform a scene batch binds: the uniform its instances published for the clip
  /// polygon they are drawn under, else the record slab's shared batch uniform holding these bytes,
  /// else a per-frame arena copy.
  Allocation resolveSceneBatchUniform(const SceneBatchBinding& binding, const FillDrawArgs& args);

  /// Populate the per-instance InstanceRecord from args + encoded +
  /// transform. Same sharing contract as populateBatchUniform.
  void populateInstanceRecord(InstanceRecord& r, const EncodedPath& encoded,
                              const FillDrawArgs& args, const Transform2d& transform,
                              const Transform2d* targetFromPath = nullptr);

  /// Populate a resident entity's record. A solo record (\p bakeTransform)
  /// keeps the identity transform and no pixel mapping, so its draw reads
  /// both from the uniform; a scene-batch record carries \p recordTransform
  /// composed with the orthographic mapping, and the pixel mapping for it.
  void populateResidentRecord(InstanceRecord& r, const EncodedPath& encoded,
                              const FillDrawArgs& args, const Transform2d& recordTransform,
                              bool bakeTransform);

  /// (Re)upload `encoded` into `slot`'s persistent combined buffer and
  /// reset its cached bind group. Bumps `bufferCreates` + one `bufferWrite`
  /// covering the WHOLE slot, uniform region and trailing padding included,
  /// so the slot leaves no byte of the slab chunk unwritten. The draw path
  /// rewrites the uniform region right after.
  /// @param slot Slot to upload into.
  /// @param encoded Geometry to upload.
  /// @param uniformBytes Size of the uniform region: the fill uniform for a fill slot, the mask
  ///   uniform for a clip-mask slot.
  /// @param paintBlock Whether to reserve the gradient paint block; a clip-mask slot has no paint.
  void uploadResidentGeometry(GeodeResidentSlot& slot, const EncodedPath& encoded,
                              uint64_t uniformBytes = sizeof(Uniforms), bool paintBlock = true);

  /// Build + cache the eleven-entry fill bind group for `slot`. Every binding references
  /// `slot.buffer` sub-ranges or device dummies, except the pattern texture, which is
  /// \p patternView when it is non-null, and the clip-mask texture, which is \p clipMaskView.
  /// @param slot Slot whose cached bind group is replaced.
  /// @param patternView Pattern tile view to bind, or null for the dummy pattern texture.
  /// @param clipMaskView Clip mask the draw samples: the active clip mask, or the device's
  ///   identity-coverage dummy when none is active.
  void buildResidentBindGroup(GeodeResidentSlot& slot, gpu::TextureViewRef patternView,
                              gpu::TextureViewRef clipMaskView);

  /// Fill the mask uniform of a clip-mask fill of `encoded`. Shared by the arena and the resident
  /// mask fill, so a clip shape that moves between the two draws byte-identical coverage.
  void buildMaskParams(gpu::shader::programs::SlugMaskParams& u, const EncodedPath& encoded,
                       FillRule rule);

  /// Draw `encoded` into the open mask pass from per-frame arena storage, with a bind group of its
  /// own. The geometry must already be admitted.
  void submitMaskArenaDraw(const EncodedPath& encoded, FillRule rule);

  /// Resident clip-mask fill: ensure geometry residence, rewrite the mask uniform only if it
  /// changed, rebuild the cached mask bind group only if the nested clip mask view changed, and
  /// record the draw. @return False when residence could not be established.
  bool submitResidentMaskDraw(GeodeResidentSlot& slot, const EncodedPath& encoded, FillRule rule);

  /// Upload \p encoded into clip-mask slot \p slot unless it already holds it on this device.
  /// @return Whether the slot is resident.
  bool ensureResidentMaskGeometry(GeodeResidentSlot& slot, const EncodedPath& encoded);

  /// Write mask uniform \p u into \p slot, skipping the write when the slot holds these bytes.
  void publishResidentMaskUniform(GeodeResidentSlot& slot,
                                  const gpu::shader::programs::SlugMaskParams& u);

  /// Build \p slot's mask bind group unless the cached one binds the current nested clip mask.
  /// @return Whether the slot has a bind group to draw with.
  bool ensureResidentMaskBindGroup(GeodeResidentSlot& slot);

  /// Drop \p slot's cached gradient bind groups when they bind another clip mask than the one
  /// the next draw is clipped by, and record that mask as the one the rebuilt groups bind.
  void matchGradientBindGroupsToClipMask(GeodeResidentGradientSlot& slot);

  /// Resident solid or pattern fill draw: ensure geometry residence, rewrite
  /// the uniform only if it changed, reuse the cached bind group, and record
  /// the draw. Steady-state (unchanged) frame: zero writes, zero bind
  /// group creates.
  bool submitResidentFillDraw(GeodeResidentSlot& slot, const EncodedPath& encoded,
                              const FillDrawArgs& args);

  bool ensureResidentGeometry(GeodeResidentSlot& slot, const EncodedPath& encoded);
  SceneRecordState resolvedSceneState(GeodeResidentSlot& slot, const FillDrawArgs& args,
                                      SceneRecordState* captured, bool publishPaint);

  /// Shared ensure path: upload geometry if stale, then write the batch
  /// uniform and the instance record if changed. Used by the solo
  /// resident draw and the cross-entity batch path.
  bool ensureResidentSceneRecordImpl(GeodeResidentSlot& slot, const EncodedPath& encoded,
                                     const FillDrawArgs& args, const Transform2d& recordTransform,
                                     const GeodeRecordSlab::Slot* recordSlotOverride,
                                     std::vector<uint8_t>* overrideRecordCache, bool bakeTransform,
                                     SceneRecordState* recordState = nullptr,
                                     SceneRecordMode mode = SceneRecordMode::Publish,
                                     SceneRecordWrites* writes = nullptr);

  /// Publish `args`' paint into `slot`: write the gradient paint block when
  /// the paint is a gradient, and record the paint mode and gradient scalars
  /// the instance record reads back. Skipped when the bytes are unchanged, so
  /// a steady frame writes no paint at all.
  void publishSlotPaint(GeodeResidentSlot& slot, const FillDrawArgs& args);

  /// Publish the solo resident draw's uniform for `slot`, skipping the write
  /// when the bytes are unchanged. Only the solo path calls this: a scene
  /// batch binds a per-batch arena uniform instead.
  void publishSoloUniform(GeodeResidentSlot& slot, const FillDrawArgs& args,
                          const InstanceRecord& record);

  /// Publish `record` into the record slot backing this draw, skipping the
  /// write when the guarding cache already holds these bytes. Which slot and
  /// which cache apply depends on what the caller supplied:
  ///   - no override: the slot's own record, guarded by `slot.lastRecord`.
  ///   - override without a cache: a per-frame temporary slot (same-frame
  ///     repeat draws). Always fresh, so always written.
  ///   - override with a cache: a caller-owned slot whose last contents the
  ///     caller keeps (per-occurrence text records, which persist across
  ///     frames), guarded by that cache.
  /// Returns false when no record buffer backs the target slot.
  bool publishInstanceRecord(GeodeResidentSlot& slot, const InstanceRecord& record,
                             const GeodeRecordSlab::Slot* recordSlotOverride,
                             std::vector<uint8_t>* overrideRecordCache, SceneRecordWrites* writes);

  /// Gradient-paint extension: (re)upload `encoded` into the
  /// gradient slot's persistent combined buffer (same eight SSBO regions,
  /// uniform region sized for `GradientUniforms`) and reset its cached
  /// bind group.
  void uploadResidentGradientGeometry(GeodeResidentGradientSlot& slot, const EncodedPath& encoded);

  /// Build + cache the gradient bind group for `slot` (all bindings
  /// reference `slot.buffer` sub-ranges + the device-owned placeholder
  /// textures for the clip mask and the stop ramp).
  void buildResidentGradientBindGroup(GeodeResidentGradientSlot& slot);

  /// Create a gradient bind group over `slot`'s regions that binds `stopRamp` as the stop ramp.
  gpu::Result<gpu::BindGroup> createResidentGradientBindGroup(GeodeResidentGradientSlot& slot,
                                                              const gpu::TextureView& stopRamp);

  /// The bind group a resident draw of `slot` with uniform `u` binds: the slot's cached group,
  /// built on first use, or for a gradient with more stops than `u` carries inline, the slot's
  /// cached group that binds the gradient's stop ramp. Null when the ramp or its group cannot be
  /// made.
  const gpu::BindGroup* residentGradientBindGroup(GeodeResidentGradientSlot& slot,
                                                  const GradientUniforms& u);

  /// Charges keeping \p ramp across frames to \p slot's document resident limit, unless a slot
  /// already did. @return Whether the slot may keep it.
  bool chargeRetainedRamp(GeodeResidentGradientSlot& slot, const GeodeGradientRamp& ramp);

  /// Resident gradient draw: ensure geometry residence, rewrite only the
  /// gradient uniform when it changed, reuse the cached bind group (for a
  /// gradient with more stops than the uniform carries, the cached group that
  /// binds its stop ramp, which is uploaded only when the stops change), and
  /// record the draw. Steady-state (unchanged) frame: zero writes, zero
  /// bind group creates.
  bool submitResidentGradientDraw(GeodeResidentGradientSlot& slot, const EncodedPath& encoded,
                                  GradientUniforms& u);

  /// Write and retain one gradient uniform snapshot when it changed. A
  /// rejected CPU-mirror reservation keeps rendering but skips the cache.
  void publishGradientUniform(GeodeResidentGradientSlot& slot, const GradientUniforms& u);

  /// Fill the common prefix of a gradient uniform (mvp, viewport, stops,
  /// spread, kind, clip flags, AA) for the linear variant, plus the
  /// linear-specific endpoints. Shared by the arena and resident paths so
  /// a draw that flips between them stays byte-identical.
  void buildLinearGradientUniforms(GradientUniforms& u, const LinearGradientParams& params,
                                   FillRule rule);

  /// Radial variant of @ref buildLinearGradientUniforms.
  void buildRadialGradientUniforms(GradientUniforms& u, const RadialGradientParams& params,
                                   FillRule rule);

  /// Admit one scene-batch instance painted with \p paint. A slot's paint block holds
  /// `kMaxGradientStops` stops, so a gradient with more has no batched form and is refused before
  /// admission: the caller draws it through the gradient pipeline, which reads its stops from a
  /// stop ramp.
  bool admitSceneInstance(const EncodedPath& encoded, const ScenePaint& paint) {
    const size_t gradientStops =
        paint.linearGradient != nullptr   ? paint.linearGradient->stops.size()
        : paint.radialGradient != nullptr ? paint.radialGradient->stops.size()
                                          : 0u;
    return gradientStops <= kMaxGradientStops && admitResidentInstance(encoded);
  }

  /// Arena-path gradient submit (used as the fallback when a resident slot
  /// is gated off by a clip or a same-frame repeat).
  void submitGradientArenaFallback(GradientUniforms& u, const EncodedPath& encoded);

  /// Uploads \p stops as a new stop ramp. Null when the texture cannot be created or written.
  std::shared_ptr<const GeodeGradientRamp> uploadGradientRamp(std::span<const GradientStop> stops) {
    gpu::Extent2d extent;
    const std::vector<float> texels = layOutStopRamp(stops, extent);
    auto ramp = std::make_shared<GeodeGradientRamp>();
    gpu::Result<gpu::Texture> texture = gpuContext->gpuDevice->createTexture(
        gpu::TextureDescriptor{"GeodeGradientStopRamp", extent, gpu::TextureFormat::RGBA32Float,
                               gpu::TextureUsage::Sampled | gpu::TextureUsage::CopyDst});
    if (texture.hasError()) {
      return nullptr;
    }
    ramp->texture = std::move(texture).result();
    const auto* bytes = reinterpret_cast<const uint8_t*>(texels.data());
    if (gpuContext->gpuDevice
            ->writeTexture(
                ramp->texture, std::span<const uint8_t>(bytes, texels.size() * sizeof(float)),
                gpu::TexelCopyBufferLayout{0, extent.width * kStopRampTexelBytes, extent.height},
                extent)
            .hasError()) {
      return nullptr;
    }
    gpu::Result<gpu::TextureView> view = gpuContext->gpuDevice->createTextureView(
        ramp->texture, gpu::TextureViewDescriptor{"GeodeGradientStopRampView"});
    if (view.hasError()) {
      return nullptr;
    }
    ramp->view = std::move(view).result();
    ramp->textureBytes = static_cast<uint64_t>(extent.width) * extent.height * kStopRampTexelBytes;
    ramp->stops.resize(stops.size() * kStopKeyFloats);
    std::memcpy(ramp->stops.data(), stops.data(), stops.size_bytes());
    return ramp;
  }

  /// The most ramps of one `frameRamps` bucket a draw compares its stops with, besides the
  /// bucket's newest. Distinct stops whose hashes collide past it upload a ramp of their own, so a
  /// crafted run of colliding gradients costs each draw a bounded number of comparisons, while
  /// consecutive draws of one gradient, such as a text run's glyphs, still share the newest ramp.
  static constexpr size_t kMaxRampBucketCompares = 4;

  /// The ramp holding `rampStops`: \p candidate when it holds them (a resident slot's ramp from
  /// an earlier frame), else one an earlier draw of this encoder bound, else a new upload. Every
  /// draw of one gradient in this encoder therefore shares one ramp, short of hash collisions past
  /// `kMaxRampBucketCompares`, and a resident slot keeps its own even when an arena draw of the
  /// same stops uploaded another earlier in the frame. Null when the upload fails.
  /// @param candidate Ramp to reuse when it holds the same stops; may be null.
  std::shared_ptr<const GeodeGradientRamp> acquireGradientRamp(
      const std::shared_ptr<const GeodeGradientRamp>& candidate) {
    std::vector<std::shared_ptr<const GeodeGradientRamp>>& bucket = frameRamps[hashRampStops()];
    const size_t comparedCount = std::min(bucket.size(), kMaxRampBucketCompares);
    const auto compared = bucket.begin() + static_cast<std::ptrdiff_t>(comparedCount);
    if (candidate != nullptr && holdsRampStops(*candidate)) {
      // The bucket also keeps the ramp alive until submission; a duplicate entry is harmless.
      if (std::find(bucket.begin(), compared, candidate) == compared) {
        bucket.push_back(candidate);
      }
      return candidate;
    }
    const auto shared = std::find_if(bucket.begin(), compared,
                                     [this](const auto& ramp) { return holdsRampStops(*ramp); });
    if (shared != compared) {
      return *shared;
    }
    if (compared != bucket.end() && holdsRampStops(*bucket.back())) {
      return bucket.back();
    }
    std::shared_ptr<const GeodeGradientRamp> ramp = uploadGradientRamp(rampStops);
    if (ramp != nullptr) {
      bucket.push_back(ramp);
    }
    return ramp;
  }

  /// The ramp for an arena draw: the one `drawRampCache` holds when this encoder filled it, with
  /// no hashing or comparison, else `acquireGradientRamp`, remembered in `drawRampCache`.
  std::shared_ptr<const GeodeGradientRamp> acquireDrawRamp() {
    if (drawRampCache != nullptr && drawRampCache->encoderId == encoderId &&
        drawRampCache->ramp->stops.size() == rampStops.size() * kStopKeyFloats) {
      return drawRampCache->ramp;
    }
    std::shared_ptr<const GeodeGradientRamp> ramp = acquireGradientRamp(nullptr);
    if (ramp != nullptr && drawRampCache != nullptr) {
      *drawRampCache = GradientRampCache{encoderId, ramp};
    }
    return ramp;
  }

  /// This encoder's identity in a `GradientRampCache`; unique per encoder, never 0.
  uint64_t encoderId = 0;
  /// Stop ramp cache of the resolution the current arena gradient draw comes from; may be null.
  GradientRampCache* drawRampCache = nullptr;

  /// `hashStops` of `rampStops`, counted in the frame's counters.
  uint64_t hashRampStops() const {
    device->countGradientStopBytes(rampStops.size_bytes(), 0u);
    return hashStops(rampStops);
  }

  /// `rampHolds` for `rampStops`, counting the bytes compared in the frame's counters.
  bool holdsRampStops(const GeodeGradientRamp& ramp) const {
    if (ramp.stops.size() != rampStops.size() * kStopKeyFloats) {
      return false;
    }
    device->countGradientStopBytes(0u, rampStops.size_bytes());
    return rampHolds(ramp, rampStops);
  }

  /// Stops of the gradient the last `build*GradientUniforms` call saw, when it has more than the
  /// uniform carries inline. The draw that follows reads them from a stop ramp.
  std::span<const GradientStop> rampStops;
  /// Ramps this encoder's draws bound, bucketed by `hashStops`. Holding them
  /// here also keeps each one alive until the encoder's commands are submitted.
  VectorMap<uint64_t, std::vector<std::shared_ptr<const GeodeGradientRamp>>> frameRamps;

  /// Cheap size fingerprint of an encode, used alongside the
  /// `EncodedPath*` address to defend a resident slot against a missed
  /// invalidation (e.g. the in-place stroke-slot rebuild).
  static uint64_t residentFingerprint(const EncodedPath& e) {
    uint64_t h = e.boundingVertexCount;
    h = h * 1000003u + e.bands.size();
    h = h * 1000003u + e.curves.size();
    h = h * 1000003u + e.curveIndices.size();
    h = h * 1000003u + e.vBands.size();
    h = h * 1000003u + e.vCurves.size();
    h = h * 1000003u + e.vCurveIndices.size();
    h = h * 1000003u + e.hBandGrid.size();
    h = h * 1000003u + e.vBandGrid.size();
    return h;
  }

  /// Upload the analytic dual-ray buffers + grid params for a gradient draw,
  /// build the 11-binding bind group, and record the single-quad draw. Shared
  /// by the linear and radial gradient paths. `u` is filled in by the
  /// caller except for the grid params, which this writes from `encoded`.
  void submitGradientDraw(GradientUniforms& u, const EncodedPath& encoded) {
    // A gradient with more stops than the uniform carries binds its stop ramp; any other binds a
    // placeholder the shader never reads.
    std::shared_ptr<const GeodeGradientRamp> ramp;
    if (u.stopCount > kMaxGradientStops) {
      ramp = acquireDrawRamp();
      if (ramp == nullptr) {
        return;
      }
    }
    const gpu::TextureView& stopRamp =
        ramp != nullptr ? ramp->view : *gpuContext->dummyClipMaskTextureView;
    u.gridYBase = encoded.yBase;
    u.gridHStride = encoded.hStride;
    u.gridHBandCount = encoded.hBandCount;
    u.gridXBase = encoded.xBase;
    u.gridVStride = encoded.vStride;
    u.gridVBandCount = encoded.vBandCount;
    writeBoundingPolygonUniforms(u, encoded);

    const auto bandsAlloc = allocStorageOrDummy(bandArena, encoded.bands.data(),
                                                encoded.bands.size() * sizeof(EncodedPath::Band));
    const auto curvesAlloc = allocStorageOrDummy(curveArena, encoded.curves.data(),
                                                 encoded.curves.size() * 6u * sizeof(float));
    const auto vBandsAlloc = allocStorageOrDummy(vBandArena, encoded.vBands.data(),
                                                 encoded.vBands.size() * sizeof(EncodedPath::Band));
    const auto vCurvesAlloc = allocStorageOrDummy(vCurveArena, encoded.vCurves.data(),
                                                  encoded.vCurves.size() * 6u * sizeof(float));
    const auto hGridAlloc = allocStorageOrDummy(gridArena, encoded.hBandGrid.data(),
                                                encoded.hBandGrid.size() * sizeof(uint32_t));
    const auto vGridAlloc = allocStorageOrDummy(gridArena, encoded.vBandGrid.data(),
                                                encoded.vBandGrid.size() * sizeof(uint32_t));
    const auto hRefsAlloc = allocStorageOrDummy(gridArena, encoded.curveIndices.data(),
                                                encoded.curveIndices.size() * sizeof(uint32_t));
    const auto vRefsAlloc = allocStorageOrDummy(gridArena, encoded.vCurveIndices.data(),
                                                encoded.vCurveIndices.size() * sizeof(uint32_t));

    const auto uniAlloc =
        allocInArena(uniformArena, &u, sizeof(GradientUniforms), kUniformOffsetAlignment);

    gpu::Result<gpu::BindGroup> bindGroupResult =
        gpuContext->gpuDevice->createBindGroup(gpu::BindGroupDescriptor{
            "GeodeGradientBindGroup",
            gradientPipeline->bindGroupLayout(),
            {gpu::BindGroupEntry{
                 GradientBinding("uniforms"),
                 gpu::BufferBinding{uniAlloc.buffer, uniAlloc.offset, uniAlloc.size}},
             gpu::BindGroupEntry{
                 GradientBinding("bands"),
                 gpu::BufferBinding{bandsAlloc.buffer, bandsAlloc.offset, bandsAlloc.size}},
             gpu::BindGroupEntry{
                 GradientBinding("curveData"),
                 gpu::BufferBinding{curvesAlloc.buffer, curvesAlloc.offset, curvesAlloc.size}},
             gpu::BindGroupEntry{GradientBinding("clipMaskTexture"),
                                 gpu::TextureViewBinding{currentClipMaskView()}},
             gpu::BindGroupEntry{
                 GradientBinding("vBands"),
                 gpu::BufferBinding{vBandsAlloc.buffer, vBandsAlloc.offset, vBandsAlloc.size}},
             gpu::BindGroupEntry{
                 GradientBinding("vCurveData"),
                 gpu::BufferBinding{vCurvesAlloc.buffer, vCurvesAlloc.offset, vCurvesAlloc.size}},
             gpu::BindGroupEntry{
                 GradientBinding("hBandGrid"),
                 gpu::BufferBinding{hGridAlloc.buffer, hGridAlloc.offset, hGridAlloc.size}},
             gpu::BindGroupEntry{
                 GradientBinding("vBandGrid"),
                 gpu::BufferBinding{vGridAlloc.buffer, vGridAlloc.offset, vGridAlloc.size}},
             gpu::BindGroupEntry{
                 GradientBinding("hCurveIndices"),
                 gpu::BufferBinding{hRefsAlloc.buffer, hRefsAlloc.offset, hRefsAlloc.size}},
             gpu::BindGroupEntry{
                 GradientBinding("vCurveIndices"),
                 gpu::BufferBinding{vRefsAlloc.buffer, vRefsAlloc.offset, vRefsAlloc.size}},
             gpu::BindGroupEntry{GradientBinding("stopRamp"), gpu::TextureViewBinding{stopRamp}}}});
    if (bindGroupResult.hasError()) {
      return;
    }
    const gpu::BindGroup& bindGroup =
        transientResources.retain(std::move(bindGroupResult).result());

    recordGeometryDebugDraw(encoded);
    (void)pass->setBindGroup(0, bindGroup);
    (void)pass->draw(encoded.boundingDrawVertexCount(), 1, 0, 0);
  }
  gpu::TextureView targetView;
  std::unique_ptr<gpu::CommandEncoder> ownedCommandEncoder;
  gpu::CommandEncoder* commandEncoder = nullptr;
  uint32_t targetWidth;
  uint32_t targetHeight;
  // Dummy texture / sampler resources are now owned by `GeodeDevice`
  // and shared across every GeoEncoder - see
  // `GeodeDevice::dummyPatternTexture()`. Access them via
  // `*gpuContext->dummyPatternTextureView`, etc. The bind-group layout
  // always includes the pattern + clip-mask slots so the pipeline can
  // be shared between solid/pattern/gradient/masked draws; the device
  // dummies fill the unused slots.

  // Currently-bound clip mask state. When
  // `activeClipMaskView` is non-null, `hasClipMask == 1` in the
  // uniforms and draws sample `activeClipMaskView` through the
  // clip-mask binding. When null, the device's shared dummy is bound.
  //
  // `activeClipMaskTexture` keeps the VIEW's parent texture alive for
  // as long as the encoder holds the view. Without this keepalive,
  // when the clip-stack entry that originated the view is destroyed
  // (in `RendererGeode::popClip` - `clipStack.pop_back()` happens
  // BEFORE the follow-up `updateEncoderScissor`), the underlying
  // Vulkan `VkImage` / `VkImageView` are freed while our C++ handle
  // still points at them. A subsequent `createBindGroup` then passes
  // a stale `VkImageView` handle to the Vulkan driver, tripping
  // lvp's `vk_object_base_assert_valid` on debug Mesa and corrupting
  // the heap on release Mesa - see issue #551.
  gpu::TextureRef activeClipMaskTexture;
  const gpu::TextureView* activeClipMaskView = nullptr;

  // Non-owning pointer to the device's shared `GeodeMaskPipeline`.
  // Built on demand via `GeodeDevice::maskPipeline()` the first time
  // `beginMaskPass` fires on any encoder in the process; encoders that
  // never open a mask pass pay nothing. Sharing matters because
  // wgpu-native's internal pipeline cache never drains - constructing
  // `GeodeMaskPipeline` per-encoder used to leak alongside the main
  // render pipelines (issue #575).
  GeodeMaskPipeline* maskPipelineOwned = nullptr;

  // While a mask pass is open (`maskPassOpen == true`), the main
  // render pass is closed - draw calls that hit the mask pipeline go
  // through `maskPass`. `beginMaskPass` saves the current `transform`
  // so main-pass draw code picks back up exactly where it left off
  // when the mask pass ends.
  bool maskPassOpen = false;
  gpu::RenderPassEncoder* maskPass = nullptr;
  // Transform active when the mask pass was opened, so mask draws use
  // the same device-pixel space as the parent content. The mask pass
  // always renders into the mask texture the caller passed in, which
  // is the same size as the main target.
  Transform2d maskPassSavedTransform = Transform2d();

  // Pending draws are recorded into a render pass that's lazily opened.
  // The first clear/fill triggers `beginPass()`; finish() ends it.
  bool passOpen = false;
  gpu::RenderPassEncoder* pass = nullptr;

  // Per-encoder resources created while recording draw calls. They are
  // released together when the encoder is destroyed, after `finish()` has
  // ended the open pass and submitted the command buffer in owning mode.
  GeodeTransientResources transientResources;

  // Default load op = clear-to-transparent until clear() is called explicitly.
  std::array<double, 4> clearColor = {0.0, 0.0, 0.0, 0.0};
  bool hasExplicitClear = false;
  // When true, the next render pass uses LoadOp::Load so previously
  // submitted content is preserved. Set via `setLoadPreserve()`.
  bool loadPreserve = false;

  // Current transform - applied to MVP for the next draw.
  Transform2d transform = Transform2d();  // Identity.

  // Optional renderer-owned debug observer. Null in normal rendering;
  // `rootFromTarget` canonicalizes offscreen target pixels for that observer.
  GeometryDebugSink* geometryDebugSink = nullptr;
  Transform2d geometryDebugRootFromTarget;
  GeometryAdmission* geometryAdmission = nullptr;
  std::size_t pendingSceneAdmissions = 0;
  std::size_t patternGpuPreparations = 0;
  std::optional<std::size_t> scenePreparationFailureCountdown;

  bool admitGeometry(const EncodedPath& encoded, std::size_t logicalDraws) {
    if (geometryAdmission == nullptr) {
      return !encoded.rejected();
    }
    return geometryAdmission->admitGeometry(encoded, logicalDraws);
  }

  bool admitResidentInstance(const EncodedPath& encoded) {
    if (geometryAdmission == nullptr) {
      return !encoded.rejected();
    }
    return geometryAdmission->admitResidentInstance(encoded);
  }

  void releaseResidentInstance(const EncodedPath& encoded) {
    if (geometryAdmission != nullptr) {
      geometryAdmission->releaseResidentInstance(encoded);
    }
  }

  bool canEncodeGeometry() const {
    return geometryAdmission == nullptr || geometryAdmission->canEncodeGeometry();
  }

  const EncodedPath* resolveEncodedPath(const Path* path, FillRule rule,
                                        const EncodedPath* precomputedEncoded,
                                        EncodedPath& ownedEncoded) {
    if (precomputedEncoded != nullptr) {
      return precomputedEncoded;
    }
    if (path == nullptr || !canEncodeGeometry()) {
      return nullptr;
    }
    device->countPathEncode();
    ownedEncoded = GeodePathEncoder::encode(*path, rule, FillCubicToleranceFor(transform));
    return &ownedEncoded;
  }

  bool admitReadyGeometry(const EncodedPath& encoded, std::size_t logicalDraws) {
    return admitGeometry(encoded, logicalDraws) && !encoded.empty();
  }

  bool admitResidentRadialGeometry(const EncodedPath& encoded, const RadialGradientParams& params) {
    return drawableStopCount(params.stops.size()) && params.radius > 0.0 &&
           admitReadyGeometry(encoded, 1u);
  }

  void releaseGeometry(const EncodedPath& encoded, std::size_t logicalDraws) {
    if (geometryAdmission != nullptr) {
      geometryAdmission->releaseGeometry(encoded, logicalDraws);
    }
  }

  bool validateAndConsumeSceneBatch(const GeoEncoder::SceneBatchBinding& binding) {
    if (!binding.chunkBuffer.isValid() || !binding.recordBuffer.isValid() ||
        binding.instanceCount == 0u || binding.vertexCount == 0u) {
      return false;
    }
    if (geometryAdmission == nullptr) {
      return true;
    }
    if (binding.instanceCount > pendingSceneAdmissions) {
      return false;
    }
    pendingSceneAdmissions -= binding.instanceCount;
    return true;
  }

  void recordGeometryDebugDraw(const EncodedPath& encoded,
                               std::span<const float> instanceTransforms = {}) const {
    if (geometryDebugSink != nullptr) {
      geometryDebugSink->recordSlugDraw(encoded, transform, geometryDebugRootFromTarget,
                                        instanceTransforms);
    }
  }

  // Current scissor rectangle in target-pixel coords. An empty/unset
  // scissor means "no clipping" (full target extent). Applied to each
  // render pass as it opens via `SetScissorRect` - subsequent pushClip /
  // popClip updates also re-apply during the currently-active pass.
  //
  // `scissorActive == false` means the scissor has never been set OR was
  // popped back to the default, and draws should rasterize into the full
  // target. `scissorActive == true` means the current scissor is
  // `scissorX,scissorY,scissorW,scissorH` (all in target-pixel units).
  bool scissorActive = false;
  uint32_t scissorX = 0;
  uint32_t scissorY = 0;
  uint32_t scissorW = 0;
  uint32_t scissorH = 0;
  /// Exact edges of the active clip when one lies between pixels; the scissor then holds them
  /// rounded outward.
  std::optional<Box2d> fractionalClip;

  /// Convex polygon clipping state. When `clipPolygonActive` is true,
  /// the 4 planes in `clipPolygonPlanes` describe the inside half-plane
  /// of each edge of a convex 4-vertex clip polygon in VIEWPORT-PIXEL
  /// space. Each plane is `(a, b, c)` such that a fragment at
  /// `@builtin(position).xy` is inside when `a*x + b*y + c >= 0`. The
  /// fragment shader discards fragments outside these half-planes.
  ///
  /// Set via `setClipPolygon` from `RendererGeode::pushClip` when the
  /// current clip is a rectangular viewport with a non-axis-aligned
  /// ancestor transform (where WebGPU's scissor rect can only describe
  /// the AABB of the transformed rect, not the true parallelogram).
  /// Cleared via `clearClipPolygon` when popClip restores a clip with
  /// no active polygon.
  bool clipPolygonActive = false;

  /// Monotonic version bumped by every scissor / clip-polygon / clip-mask
  /// mutation. The ordered batch machinery snapshots this per batch so a
  /// batch never spans a clip change: a batch's instances all share the
  /// polygon and mask state its single draw carries, and all share the one
  /// clip rectangle their records were written with.
  uint64_t clipStateVersion = 0;
  float clipPolygonPlanes[16] = {0};  // 4 edges × vec4 (xyz + pad)

  /// Populate the `hasClipPolygon` + `clipPolygonPlanes` fields on an
  /// outgoing `Uniforms` / `GradientUniforms` struct. Keeps the
  /// encoding of the clip state centralised so every draw helper that
  /// writes a uniform picks up the same snapshot.
  void writeClipPolygonUniforms(uint32_t& outFlag, float (&outPlanes)[16]) const {
    outFlag = clipPolygonActive ? 1u : 0u;
    for (size_t i = 0; i < 16; ++i) {
      outPlanes[i] = clipPolygonPlanes[i];
    }
  }

  /// Clamp the requested scissor to the target. Out-of-bounds scissor rects
  /// would trip WebGPU validation, and a clip rect can legitimately fall
  /// outside the current viewport (a nested SVG positioned at the edge).
  void clampedScissor(uint32_t& x, uint32_t& y, uint32_t& w, uint32_t& h) const {
    x = std::min(scissorX, targetWidth);
    y = std::min(scissorY, targetHeight);
    w = std::min(scissorW, targetWidth - x);
    h = std::min(scissorH, targetHeight - y);
  }

  /// Publish the current scissor as the record/uniform clip rectangle: the
  /// half-open integer-pixel range `[x, x+w) x [y, y+h)` the shader tests.
  /// It is derived from the SAME clamped values `applyScissorIfPassOpen`
  /// hands the rasterizer, so the data-carried test and the raster test keep
  /// exactly the same pixels and a draw that uses one, the other, or both is
  /// pixel-identical.
  void writeClipRect(float (&outRect)[4], uint32_t& outActive) const {
    if (!scissorActive) {
      outRect[0] = 0.0f;
      outRect[1] = 0.0f;
      outRect[2] = 0.0f;
      outRect[3] = 0.0f;
      outActive = 0u;
      return;
    }
    uint32_t x = 0;
    uint32_t y = 0;
    uint32_t w = 0;
    uint32_t h = 0;
    clampedScissor(x, y, w, h);
    outRect[0] = static_cast<float>(x);
    outRect[1] = static_cast<float>(y);
    outRect[2] = static_cast<float>(x + w);
    outRect[3] = static_cast<float>(y + h);
    outActive = 1u;
    if (fractionalClip.has_value()) {
      copyFractionalClip(outRect);
      outActive = 2u;
    }
  }

  void copyFractionalClip(float (&outRect)[4]) const {
    outRect[0] = static_cast<float>(fractionalClip->topLeft.x);
    outRect[1] = static_cast<float>(fractionalClip->topLeft.y);
    outRect[2] = static_cast<float>(fractionalClip->bottomRight.x);
    outRect[3] = static_cast<float>(fractionalClip->bottomRight.y);
  }

  /// Fill the fractional clip of a gradient draw, which the scissor clips on whole pixels.
  void writeFractionalClip(GradientUniforms& u) const {
    if (fractionalClip.has_value()) {
      copyFractionalClip(u.clipRect);
      u.hasFractionalClip = 1u;
    }
  }

  /// Apply the current scissor to the open render pass. No-op if the
  /// pass isn't open yet - `ensurePassOpen` will call this on first
  /// open. Safe to call whenever `scissorActive` / `scissor*` changes.
  void applyScissorIfPassOpen() {
    if (!passOpen) {
      return;
    }
    if (scissorActive) {
      uint32_t x = 0;
      uint32_t y = 0;
      uint32_t w = 0;
      uint32_t h = 0;
      clampedScissor(x, y, w, h);
      (void)pass->setScissorRect(x, y, w, h);
    } else {
      (void)pass->setScissorRect(0, 0, targetWidth, targetHeight);
    }
  }

  /// Return the texture view that should be bound to the clip-mask
  /// slot for the next draw - the active mask if set, or the device's
  /// shared identity-mask dummy otherwise (see
  /// `GeodeDevice::dummyClipMaskTextureView()`).
  gpu::TextureViewRef currentClipMaskView() {
    if (activeClipMaskView != nullptr) {
      return *activeClipMaskView;
    }
    return *gpuContext->dummyClipMaskTextureView;
  }

  /// Open the render pass on demand.
  ///
  /// Opening it can fail - the backend refuses a target without render-attachment capability,
  /// among other reasons - and there is nothing to record against when it does, so every caller
  /// stops rather than reaching for a pass that was never opened.
  /// @return Whether a pass is open.
  [[nodiscard]] bool ensurePassOpen() {
    if (passOpen) {
      return true;
    }
    gpu::Result<gpu::RenderPassEncoder*> opened =
        commandEncoder->beginRenderPass(gpu::RenderPassDescriptor{
            "GeoEncoderPass",
            {gpu::RenderPassColorAttachment{targetView,
                                            loadPreserve ? gpu::LoadOp::Load : gpu::LoadOp::Clear,
                                            gpu::StoreOp::Store, clearColor}}});
    if (opened.hasError()) {
      return false;
    }
    pass = opened.result();
    // Pipelines are set per-draw - `fillPath` / `fillPathLinearGradient` /
    // `drawImage` each rebind their own pipeline before issuing a draw call.
    // Re-binding only happens when the bound pipeline differs from the next
    // one (see bindSolidPipeline / bindGradientPipeline / bindImagePipeline).
    currentPipeline = BoundPipeline::kNone;
    currentPipelineIsGradient = false;
    passOpen = true;
    // Install any deferred scissor that the renderer requested before the
    // pass was open (e.g., a `pushClip` made before the first draw of the
    // encoder). Also ensures a fresh pass re-applies the scissor if a
    // previous pass was finished and a new one opened.
    applyScissorIfPassOpen();
    return true;
  }

  /// Track which pipeline is currently bound so we can emit `SetPipeline`
  /// only when it actually changes.
  enum class BoundPipeline { kNone, kSolid, kSolidBatched, kGradient, kImage, kComposite };
  BoundPipeline currentPipeline = BoundPipeline::kNone;
  // Kept for backward compat with the gradient binding flag - see
  // bindGradientPipeline below.
  bool currentPipelineIsGradient = false;
  void bindSolidPipeline() {
    if (currentPipeline != BoundPipeline::kSolid) {
      (void)pass->setPipeline(pipeline->pipeline());
      device->countPipelineSwitch();
      currentPipeline = BoundPipeline::kSolid;
      currentPipelineIsGradient = false;
    }
  }
  /// Bind the cross-entity batch variant of the solid-fill pipeline: same
  /// bind-group layout and same shader module, but the entry points that
  /// read paint and geometry from each instance's record instead of from
  /// the draw-level uniform. Only a cross-entity batch needs it, so the
  /// pipeline object is created on first use.
  void bindSolidBatchedPipeline() {
    if (currentPipeline != BoundPipeline::kSolidBatched) {
      (void)pass->setPipeline(pipeline->batchedPipeline());
      device->countPipelineSwitch();
      currentPipeline = BoundPipeline::kSolidBatched;
      currentPipelineIsGradient = false;
    }
  }
  void bindGradientPipeline() {
    if (currentPipeline != BoundPipeline::kGradient) {
      (void)pass->setPipeline(gradientPipeline->pipeline());
      device->countPipelineSwitch();
      currentPipeline = BoundPipeline::kGradient;
      currentPipelineIsGradient = true;
    }
  }
  /// Draw a textured quad through \p retained when it can serve the draw, otherwise with a uniform
  /// and bind group allocated for this frame only.
  void drawRetainableQuad(const gpu::Texture& source, const float mvp[16],
                          const GeodeTextureEncoder::QuadParams& params,
                          GeodeTextureEncoder::RetainedQuadBinding* retained) {
    if (retained != nullptr &&
        GeodeTextureEncoder::drawRetainedQuad(*gpuContext, *imagePipeline, *pass, source, mvp,
                                              targetWidth, targetHeight, params, *retained)) {
      return;
    }
    GeodeTextureEncoder::drawTexturedQuad(*gpuContext, *imagePipeline, *pass, source, mvp,
                                          targetWidth, targetHeight, params, transientResources,
                                          this);
  }

  void bindImagePipeline(bool includesBackdrop = false) {
    const auto kind = includesBackdrop ? BoundPipeline::kComposite : BoundPipeline::kImage;
    if (currentPipeline != kind) {
      (void)pass->setPipeline(imagePipeline->pipeline(includesBackdrop));
      device->countPipelineSwitch();
      currentPipeline = kind;
      currentPipelineIsGradient = false;
    }
  }

  /// Build the MVP matrix for an explicit transform (identity = the
  /// orthographic target-pixel -> clip-space mapping only). Maps
  /// target-pixel coordinates to clip space (-1..+1 with Y down).
  void buildMvp(float* out16, const Transform2d& transform) const {
    GeodeTextureEncoder::BuildClipFromLocal(transform, targetWidth, targetHeight, out16);
  }

  /// Build the MVP matrix from the encoder's current transform.
  void buildMvp(float* out16) const { buildMvp(out16, transform); }
};

// Shared initialisation used by both constructors of GeoEncoder. Fills
// in everything on Impl except `commandEncoder` (which differs between
// the owning and shared-CommandEncoder flavours).
void GeoEncoder::initImpl(GeoEncoder::Impl& impl, GeodeDevice& device,
                          const GeodePipeline& fillPipeline,
                          const GeodeGradientPipeline& gradientPipeline,
                          const GeodeImagePipeline& imagePipeline, const gpu::Texture& target,
                          const gpu::Extent2d& targetSize) {
  static std::atomic<uint64_t> nextEncoderId{1};
  impl.encoderId = nextEncoderId.fetch_add(1, std::memory_order_relaxed);
  impl.device = &device;
  impl.gpuContext = &device.gpuContext();
  impl.pipeline = &fillPipeline;
  impl.gradientPipeline = &gradientPipeline;
  impl.imagePipeline = &imagePipeline;
  gpu::Result<gpu::TextureView> view = impl.gpuContext->gpuDevice->createTextureView(
      target, gpu::TextureViewDescriptor{"GeoEncoderTargetView"});
  if (!view.hasError()) {
    impl.targetView = std::move(view).result();
  }
  impl.targetWidth = targetSize.width;
  impl.targetHeight = targetSize.height;
}

// Post-init: configure per-draw arenas. Runs once `commandEncoder`
// has been installed. Called by both constructors.
void GeoEncoder::finalizeImpl(GeoEncoder::Impl& impl) {
  // Dummy pattern / clip-mask textures + samplers are now owned by
  // `GeodeDevice` and shared across encoders - no per-encoder create
  // needed.

  // Configure per-draw arenas (bump-allocated GPU buffers). They stay
  // empty here; the first draw
  // triggers lazy growth to 64 KiB and doubles from there.
  impl.bandArena.usage = gpu::BufferUsage::Storage | gpu::BufferUsage::CopyDst;
  impl.bandArena.label = "GeodeBandArena";
  impl.curveArena.usage = gpu::BufferUsage::Storage | gpu::BufferUsage::CopyDst;
  impl.curveArena.label = "GeodeCurveArena";
  impl.uniformArena.usage = gpu::BufferUsage::Uniform | gpu::BufferUsage::CopyDst;
  impl.uniformArena.label = "GeodeUniformArena";
  impl.instanceRecordArena.usage = gpu::BufferUsage::Storage | gpu::BufferUsage::CopyDst;
  impl.instanceRecordArena.label = "GeodeInstanceRecordArena";
  impl.vBandArena.usage = gpu::BufferUsage::Storage | gpu::BufferUsage::CopyDst;
  impl.vBandArena.label = "GeodeVBandArena";
  impl.vCurveArena.usage = gpu::BufferUsage::Storage | gpu::BufferUsage::CopyDst;
  impl.vCurveArena.label = "GeodeVCurveArena";
  impl.gridArena.usage = gpu::BufferUsage::Storage | gpu::BufferUsage::CopyDst;
  impl.gridArena.label = "GeodeGridArena";
}

GeoEncoder::GeoEncoder(GeodeDevice& device, const GeodePipeline& fillPipeline,
                       const GeodeGradientPipeline& gradientPipeline,
                       const GeodeImagePipeline& imagePipeline, const gpu::Texture& target,
                       const gpu::Extent2d& targetSize)
    : impl_(std::make_unique<Impl>()) {
  initImpl(*impl_, device, fillPipeline, gradientPipeline, imagePipeline, target, targetSize);

  gpu::Result<std::unique_ptr<gpu::CommandEncoder>> encoder =
      impl_->gpuContext->gpuDevice->createCommandEncoder();
  if (!encoder.hasError()) {
    impl_->ownedCommandEncoder = std::move(encoder).result();
    impl_->commandEncoder = impl_->ownedCommandEncoder.get();
  }
  impl_->ownsCommandEncoder = true;

  finalizeImpl(*impl_);
}

GeoEncoder::GeoEncoder(GeodeDevice& device, const GeodePipeline& fillPipeline,
                       const GeodeGradientPipeline& gradientPipeline,
                       const GeodeImagePipeline& imagePipeline, const gpu::Texture& target,
                       const gpu::Extent2d& targetSize, gpu::CommandEncoder& sharedCommandEncoder)
    : impl_(std::make_unique<Impl>()) {
  initImpl(*impl_, device, fillPipeline, gradientPipeline, imagePipeline, target, targetSize);
  impl_->commandEncoder = &sharedCommandEncoder;
  impl_->ownsCommandEncoder = false;
  finalizeImpl(*impl_);
}

GeoEncoder::~GeoEncoder() {
  if (impl_) {
    impl_->releaseOwnedResources();
  }
}
GeoEncoder::GeoEncoder(GeoEncoder&&) noexcept = default;
GeoEncoder& GeoEncoder::operator=(GeoEncoder&&) noexcept = default;

void GeoEncoder::clear(const css::RGBA& color) {
  // If the pass is already open, the clear has effectively been baked in;
  // recording a "clear" mid-pass is unsupported in this MVP. Document and
  // ignore - the right approach for mid-pass clears is to draw a fullscreen
  // quad, which we can add later if needed.
  if (impl_->passOpen) {
    return;
  }
  // Premultiply the clear color by alpha to match the pipeline's
  // premultiplied blend state. `fillPath` premultiplies its paint color the
  // same way, and the read-back in `RendererGeode::takeSnapshot` assumes the
  // texture contents are premultiplied throughout. Clearing with a straight-
  // alpha value would break that invariant for any semi-transparent clear.
  const double alpha = color.a / 255.0;
  impl_->clearColor = {(color.r / 255.0) * alpha, (color.g / 255.0) * alpha,
                       (color.b / 255.0) * alpha, alpha};
  impl_->hasExplicitClear = true;
}

void GeoEncoder::setTransform(const Transform2d& transform) {
  impl_->transform = transform;
}

void GeoEncoder::setScissorRect(int32_t x, int32_t y, int32_t w, int32_t h) {
  // Clamp negative / overflowing values in 64-bit arithmetic before narrowing
  // to u32 so neither signed 32-bit subtraction nor WebGPU validation can
  // overflow. A scissor with zero area is valid (clips everything).
  constexpr int64_t kMaxScissor = std::numeric_limits<int32_t>::max();
  const int64_t x0 = std::max<int64_t>(0, x);
  const int64_t y0 = std::max<int64_t>(0, y);
  const int64_t x1 = std::max<int64_t>(0, static_cast<int64_t>(x) + std::max<int64_t>(0, w));
  const int64_t y1 = std::max<int64_t>(0, static_cast<int64_t>(y) + std::max<int64_t>(0, h));
  const uint32_t clampedX = static_cast<uint32_t>(std::min(x0, kMaxScissor));
  const uint32_t clampedY = static_cast<uint32_t>(std::min(y0, kMaxScissor));
  const uint32_t clampedW =
      static_cast<uint32_t>(std::min(std::max<int64_t>(0, x1 - clampedX), kMaxScissor));
  const uint32_t clampedH =
      static_cast<uint32_t>(std::min(std::max<int64_t>(0, y1 - clampedY), kMaxScissor));
  impl_->scissorActive = true;
  impl_->fractionalClip.reset();
  ++impl_->clipStateVersion;
  impl_->scissorX = clampedX;
  impl_->scissorY = clampedY;
  impl_->scissorW = clampedW;
  impl_->scissorH = clampedH;
  impl_->applyScissorIfPassOpen();
}

void GeoEncoder::setScissorRect(const Box2d& pixelRect) {
  if (std::isnan(pixelRect.topLeft.x) || std::isnan(pixelRect.topLeft.y) ||
      std::isnan(pixelRect.bottomRight.x) || std::isnan(pixelRect.bottomRight.y)) {
    setScissorRect(0, 0, 0, 0);
    return;
  }
  constexpr double kMinCoord = 0.0;
  constexpr double kMaxCoord = static_cast<double>(std::numeric_limits<int32_t>::max());
  const int32_t x0 =
      static_cast<int32_t>(std::clamp(std::floor(pixelRect.topLeft.x), kMinCoord, kMaxCoord));
  const int32_t y0 =
      static_cast<int32_t>(std::clamp(std::floor(pixelRect.topLeft.y), kMinCoord, kMaxCoord));
  const int32_t x1 =
      static_cast<int32_t>(std::clamp(std::ceil(pixelRect.bottomRight.x), kMinCoord, kMaxCoord));
  const int32_t y1 =
      static_cast<int32_t>(std::clamp(std::ceil(pixelRect.bottomRight.y), kMinCoord, kMaxCoord));
  setScissorRect(x0, y0, std::max<int32_t>(0, x1 - x0), std::max<int32_t>(0, y1 - y0));
}

namespace {

/// \p edge, or the whole pixel next to it when 8-bit color cannot show the difference.
double SnapToWholePixel(double edge) {
  constexpr double kInvisible = 1.0 / 1024.0;
  const double whole = std::round(edge);
  return std::abs(edge - whole) < kInvisible ? whole : edge;
}

}  // namespace

void GeoEncoder::setClipRect(const Box2d& pixelRect) {
  // Without anti-aliasing a pixel is inside when its center is: the first center at or after an
  // edge belongs to pixel ceil(edge - 0.5).
  const auto place = [antialias = impl_->antialias](double edge) {
    return antialias ? SnapToWholePixel(edge) : std::ceil(edge - 0.5);
  };
  const Box2d placed(Vector2d(place(pixelRect.topLeft.x), place(pixelRect.topLeft.y)),
                     Vector2d(place(pixelRect.bottomRight.x), place(pixelRect.bottomRight.y)));
  setScissorRect(placed);

  // Edges outside the target cut no pixel of it.
  const double width = impl_->targetWidth;
  const double height = impl_->targetHeight;
  const Box2d visible(
      Vector2d(std::clamp(placed.topLeft.x, 0.0, width), std::clamp(placed.topLeft.y, 0.0, height)),
      Vector2d(std::clamp(placed.bottomRight.x, 0.0, width),
               std::clamp(placed.bottomRight.y, 0.0, height)));
  const auto isWhole = [](double edge) { return std::trunc(edge) == edge; };
  if (impl_->scissorW == 0 || impl_->scissorH == 0 ||
      (isWhole(visible.topLeft.x) && isWhole(visible.topLeft.y) && isWhole(visible.bottomRight.x) &&
       isWhole(visible.bottomRight.y))) {
    return;
  }
  impl_->fractionalClip = visible;
}

bool GeoEncoder::hasFractionalClip() const {
  return impl_->fractionalClip.has_value();
}

void GeoEncoder::clearScissorRect() {
  impl_->scissorActive = false;
  impl_->fractionalClip.reset();
  ++impl_->clipStateVersion;
  impl_->applyScissorIfPassOpen();
}

void GeoEncoder::setClipPolygon(const Vector2d corners[4]) {
  // Compute the inward-facing half-plane for each of the 4 edges of the
  // convex polygon. Edge i runs from `corners[i]` to `corners[(i+1)%4]`,
  // with direction `d = corners[(i+1)%4] - corners[i]`. The inward
  // normal is `n = (-d.y, d.x)` when the winding is counter-clockwise
  // in screen space (which in SVG's y-down coord system is "clockwise
  // when viewed on-screen"). We DETECT the winding by computing the
  // signed area of the polygon; if the area is negative we flip the
  // normals so the half-plane equations always point *inside*.
  //
  // Each plane is stored as (a, b, c, pad) where `a*x + b*y + c >= 0`
  // marks the inside half-plane. `c = -(a*corners[i].x + b*corners[i].y)`
  // offsets the plane to pass through the edge start.

  // Signed area (Shoelace formula / 2). Positive → CCW in standard math
  // (y-up) but in SVG (y-down) that maps to a CW visual winding.
  double signedArea = 0.0;
  for (size_t i = 0; i < 4; ++i) {
    const Vector2d& p0 = corners[i];
    const Vector2d& p1 = corners[(i + 1) % 4];
    signedArea += (p0.x * p1.y) - (p1.x * p0.y);
  }
  const double windingSign = signedArea >= 0.0 ? 1.0 : -1.0;

  for (size_t i = 0; i < 4; ++i) {
    const Vector2d& p0 = corners[i];
    const Vector2d& p1 = corners[(i + 1) % 4];
    const double dx = p1.x - p0.x;
    const double dy = p1.y - p0.y;
    // Inward normal: rotate (dx, dy) by +90° (= (-dy, dx)) and flip if
    // the overall polygon winding is negative.
    double nx = -dy * windingSign;
    double ny = dx * windingSign;
    // Normalise so the half-plane value is in viewport-pixel units
    // (makes the per-sample test resolution-independent).
    const double len = std::sqrt(nx * nx + ny * ny);
    if (len > 1e-12) {
      nx /= len;
      ny /= len;
    }
    const double c = -(nx * p0.x + ny * p0.y);
    impl_->clipPolygonPlanes[i * 4 + 0] = static_cast<float>(nx);
    impl_->clipPolygonPlanes[i * 4 + 1] = static_cast<float>(ny);
    impl_->clipPolygonPlanes[i * 4 + 2] = static_cast<float>(c);
    impl_->clipPolygonPlanes[i * 4 + 3] = 0.0f;
  }
  impl_->clipPolygonActive = true;
  ++impl_->clipStateVersion;
}

void GeoEncoder::clearClipPolygon() {
  impl_->clipPolygonActive = false;
  ++impl_->clipStateVersion;
  for (size_t i = 0; i < 16; ++i) {
    impl_->clipPolygonPlanes[i] = 0.0f;
  }
}

namespace {

/// True when \p a and \p b name the same texture view, or are both null. Slot and generation
/// together identify a view, so a recycled slot never compares equal to the view it replaced.
bool SameView(gpu::TextureViewRef a, gpu::TextureViewRef b) {
  return a.slotIndex() == b.slotIndex() && a.generation() == b.generation();
}

}  // namespace

// ============================================================================
// Clip mask pass
// ============================================================================

bool GeoEncoder::beginMaskPass(const gpu::Texture& mask, gpu::LoadOp loadOp) {
  if (!mask.isValid()) {
    return false;
  }
  // Mask fills are placed in this encoder's target pixels, and draws sample the mask at those
  // same pixels, so a mask of any other extent cannot hold the clip. Refuse it before anything is
  // recorded.
  const gpu::Result<gpu::TextureDescriptor> maskDescriptor =
      impl_->gpuContext->gpuDevice->textureDescriptor(mask);
  if (maskDescriptor.hasError() || maskDescriptor.result().size.width != impl_->targetWidth ||
      maskDescriptor.result().size.height != impl_->targetHeight) {
    return false;
  }

  // Close the current main render pass so the new mask pass can open
  // against the mask texture. A subsequent main draw will lazily
  // reopen the main pass with `LoadOp::Load` via `setLoadPreserve()`.
  // Only flip `loadPreserve` when the main pass was *actually* open:
  // if no main draw has landed yet the initial clear still needs to
  // run on the next open.
  const bool mainPassWasOpen = impl_->passOpen;
  if (mainPassWasOpen) {
    (void)impl_->pass->end();
    impl_->pass = nullptr;
    impl_->passOpen = false;
    impl_->loadPreserve = true;
  }

  // Fetch the device's shared mask pipeline - lazily built on first
  // `maskPipeline()` call.
  if (!impl_->maskPipelineOwned) {
    impl_->maskPipelineOwned = &impl_->device->maskPipeline();
  }

  impl_->maskPassSavedTransform = impl_->transform;

  gpu::Result<gpu::TextureView> maskViewResult = impl_->gpuContext->gpuDevice->createTextureView(
      mask, gpu::TextureViewDescriptor{"GeoEncoderMaskView"});
  if (maskViewResult.hasError()) {
    return false;
  }
  const gpu::TextureView& maskView =
      impl_->transientResources.retain(std::move(maskViewResult).result());

  gpu::Result<gpu::RenderPassEncoder*> opened = impl_->commandEncoder->beginRenderPass(
      gpu::RenderPassDescriptor{"GeoEncoderMaskPass",
                                {gpu::RenderPassColorAttachment{
                                    maskView, loadOp, gpu::StoreOp::Store, {0.0, 0.0, 0.0, 0.0}}}});
  if (opened.hasError()) {
    return false;
  }
  impl_->maskPass = opened.result();
  (void)impl_->maskPass->setPipeline(impl_->maskPipelineOwned->pipeline());
  impl_->device->countPipelineSwitch();
  // Whole-mask scissor so clip-path fills aren't clipped by any outer
  // scissor still cached in the encoder state. It is the mask's own
  // extent, the pass's only attachment, so it can never exceed the pass.
  const gpu::Extent2d maskExtent = maskDescriptor.result().size;
  (void)impl_->maskPass->setScissorRect(0, 0, maskExtent.width, maskExtent.height);
  impl_->maskPassOpen = true;
  return true;
}

void GeoEncoder::fillPathIntoMask(const Path& path, FillRule rule,
                                  const EncodedPath* precomputedEncoded) {
  if (!impl_->maskPassOpen) {
    return;
  }
  // The mask pipeline now samples a nested clip mask via bindings
  // Dummy resources are pre-created in the encoder constructor so
  // the bind group is always complete, even if `beginMaskPass` fires
  // before any main draw.
  EncodedPath ownedEncoded;
  const EncodedPath* encodedPtr =
      impl_->resolveEncodedPath(&path, rule, precomputedEncoded, ownedEncoded);
  if (encodedPtr == nullptr) {
    return;
  }
  const EncodedPath& encoded = *encodedPtr;
  if (!impl_->admitGeometry(encoded, 1u) || encoded.empty()) {
    return;
  }
  impl_->submitMaskArenaDraw(encoded, rule);
}

void GeoEncoder::fillPathIntoMaskResident(GeodeResidentSlot& slot, const EncodedPath& encoded,
                                          FillRule rule, uint64_t frameId) {
  if (!impl_->maskPassOpen) {
    return;
  }
  if (!impl_->admitGeometry(encoded, 1u) || encoded.empty()) {
    return;
  }
  // A slot's uniform carries one fill per frame. A slot an open frame on this device already
  // drew - this clip built a second time in the frame, or an outer frame an offscreen pass runs
  // inside - keeps that fill's uniform, and this fill takes the arena.
  if (slot.owningDeviceId == impl_->device->deviceId() &&
      impl_->device->frameStampClaimed(slot.lastResidentFrame)) {
    impl_->submitMaskArenaDraw(encoded, rule);
    return;
  }
  slot.lastResidentFrame = frameId;
  if (!impl_->submitResidentMaskDraw(slot, encoded, rule)) {
    impl_->submitMaskArenaDraw(encoded, rule);
  }
}

void GeoEncoder::Impl::buildMaskParams(gpu::shader::programs::SlugMaskParams& u,
                                       const EncodedPath& encoded, FillRule rule) {
  static_assert(sizeof(EncodedPath::Band) == sizeof(gpu::shader::programs::SlugMaskBand));
  static_assert(offsetof(EncodedPath::Band, curveStart) ==
                offsetof(gpu::shader::programs::SlugMaskBand, curveStart));
  static_assert(offsetof(EncodedPath::Band, curveCount) ==
                offsetof(gpu::shader::programs::SlugMaskBand, curveCount));
  u = {};
  buildMvp(u.mvp);
  writePixelMapping(u, transform);
  u.viewport[0] = static_cast<float>(targetWidth);
  u.viewport[1] = static_cast<float>(targetHeight);
  u.fillRule = (rule == FillRule::EvenOdd) ? 1u : 0u;
  u.hasClipMask = activeClipMaskView != nullptr ? 1u : 0u;
  u.antialias = antialias ? 1u : 0u;
  u.gridYBase = encoded.yBase;
  u.gridHStride = encoded.hStride;
  u.gridHBandCount = encoded.hBandCount;
  u.gridXBase = encoded.xBase;
  u.gridVStride = encoded.vStride;
  u.gridVBandCount = encoded.vBandCount;
  writeBoundingPolygonUniforms(u, encoded);
}

namespace {

/// Binding indices of the clip-mask pipeline, read once from its linked shader.
struct MaskBindings {
  uint32_t uniforms;
  uint32_t bands;
  uint32_t curves;
  uint32_t clipMask;
  uint32_t vBands;
  uint32_t vCurves;
  uint32_t hGrid;
  uint32_t vGrid;
  uint32_t hRefs;
  uint32_t vRefs;
};

const MaskBindings& MaskBindingIndices() {
  static const MaskBindings kBindings = [] {
    const auto& shader = DONNER_LINKED_SHADER_ARTIFACT(SlugMask);
    return MaskBindings{
        shader.resource("uniforms")->binding,      shader.resource("bands")->binding,
        shader.resource("curveData")->binding,     shader.resource("clipMaskTexture")->binding,
        shader.resource("vBands")->binding,        shader.resource("vCurveData")->binding,
        shader.resource("hBandGrid")->binding,     shader.resource("vBandGrid")->binding,
        shader.resource("hCurveIndices")->binding, shader.resource("vCurveIndices")->binding,
    };
  }();
  return kBindings;
}

}  // namespace

void GeoEncoder::Impl::submitMaskArenaDraw(const EncodedPath& encoded, FillRule rule) {
  // Analytic dual-ray buffers: H/V bands, curves, references, and grids. The
  // bounding fan is generated from vertex_index and uniform data.
  const auto bandsAlloc = allocStorageOrDummy(bandArena, encoded.bands.data(),
                                              encoded.bands.size() * sizeof(EncodedPath::Band));
  const auto curvesAlloc = allocStorageOrDummy(curveArena, encoded.curves.data(),
                                               encoded.curves.size() * 6u * sizeof(float));
  const auto vBandsAlloc = allocStorageOrDummy(vBandArena, encoded.vBands.data(),
                                               encoded.vBands.size() * sizeof(EncodedPath::Band));
  const auto vCurvesAlloc = allocStorageOrDummy(vCurveArena, encoded.vCurves.data(),
                                                encoded.vCurves.size() * 6u * sizeof(float));
  const auto hGridAlloc = allocStorageOrDummy(gridArena, encoded.hBandGrid.data(),
                                              encoded.hBandGrid.size() * sizeof(uint32_t));
  const auto vGridAlloc = allocStorageOrDummy(gridArena, encoded.vBandGrid.data(),
                                              encoded.vBandGrid.size() * sizeof(uint32_t));
  const auto hRefsAlloc = allocStorageOrDummy(gridArena, encoded.curveIndices.data(),
                                              encoded.curveIndices.size() * sizeof(uint32_t));
  const auto vRefsAlloc = allocStorageOrDummy(gridArena, encoded.vCurveIndices.data(),
                                              encoded.vCurveIndices.size() * sizeof(uint32_t));

  gpu::shader::programs::SlugMaskParams u;
  buildMaskParams(u, encoded, rule);
  const auto uniAlloc = allocInArena(uniformArena, &u, sizeof(u), kUniformOffsetAlignment);

  const MaskBindings& b = MaskBindingIndices();
  const auto entry = [](uint32_t binding, const Allocation& alloc) {
    return gpu::BindGroupEntry{binding, gpu::BufferBinding{alloc.buffer, alloc.offset, alloc.size}};
  };
  gpu::Result<gpu::BindGroup> bindGroupResult =
      gpuContext->gpuDevice->createBindGroup(gpu::BindGroupDescriptor{
          "GeodeMaskBindGroup",
          maskPipelineOwned->bindGroupLayout(),
          {entry(b.uniforms, uniAlloc), entry(b.bands, bandsAlloc), entry(b.curves, curvesAlloc),
           gpu::BindGroupEntry{b.clipMask, gpu::TextureViewBinding{currentClipMaskView()}},
           entry(b.vBands, vBandsAlloc), entry(b.vCurves, vCurvesAlloc), entry(b.hGrid, hGridAlloc),
           entry(b.vGrid, vGridAlloc), entry(b.hRefs, hRefsAlloc), entry(b.vRefs, vRefsAlloc)}});
  if (bindGroupResult.hasError()) {
    return;
  }
  const gpu::BindGroup& bindGroup = transientResources.retain(std::move(bindGroupResult).result());

  recordGeometryDebugDraw(encoded);
  (void)maskPass->setBindGroup(0, bindGroup);
  (void)maskPass->draw(encoded.boundingDrawVertexCount(), 1, 0, 0);
}

bool GeoEncoder::Impl::submitResidentMaskDraw(GeodeResidentSlot& slot, const EncodedPath& encoded,
                                              FillRule rule) {
  if (!ensureResidentMaskGeometry(slot, encoded)) {
    return false;
  }
  gpu::shader::programs::SlugMaskParams u;
  buildMaskParams(u, encoded, rule);
  publishResidentMaskUniform(slot, u);
  if (!ensureResidentMaskBindGroup(slot)) {
    return false;
  }
  recordGeometryDebugDraw(encoded);
  (void)maskPass->setBindGroup(0, slot.bindGroup);
  (void)maskPass->draw(slot.vertexCount, 1, 0, 0);
  return true;
}

bool GeoEncoder::Impl::ensureResidentMaskGeometry(GeodeResidentSlot& slot,
                                                  const EncodedPath& encoded) {
  // Same residence and invalidation guards as a resident fill.
  const uint64_t fingerprint = residentFingerprint(encoded);
  if (!slot.resident || !slot.buffer.isValid() || slot.encodedKey != &encoded ||
      slot.encodedFingerprint != fingerprint || slot.owningDeviceId != device->deviceId()) {
    uploadResidentGeometry(slot, encoded, sizeof(gpu::shader::programs::SlugMaskParams),
                           /*paintBlock=*/false);
    slot.encodedKey = &encoded;
    slot.encodedFingerprint = fingerprint;
  }
  return slot.resident && slot.buffer.isValid();
}

void GeoEncoder::Impl::publishResidentMaskUniform(GeodeResidentSlot& slot,
                                                  const gpu::shader::programs::SlugMaskParams& u) {
  const auto* uBytes = reinterpret_cast<const uint8_t*>(&u);
  if (slot.lastUniform.size() == sizeof(u) &&
      std::memcmp(slot.lastUniform.data(), uBytes, sizeof(u)) == 0) {
    return;
  }
  (void)gpuContext->gpuDevice->writeBuffer(slot.slab->bufferForId(slot.bufferId),
                                           slot.uniform.offset,
                                           std::span<const uint8_t>(uBytes, sizeof(u)));
  if (slot.reserveUniformMirror(sizeof(u))) {
    slot.lastUniform.assign(uBytes, uBytes + sizeof(u));
  }
}

bool GeoEncoder::Impl::ensureResidentMaskBindGroup(GeodeResidentSlot& slot) {
  // The bind group names the nested clip mask this fill is intersected with, the identity dummy
  // when there is none. The renderer keeps each clip-mask texture's view across frames, so an
  // unchanged frame binds the same view and reuses the group.
  const gpu::TextureViewRef clipMaskView = currentClipMaskView();
  if (slot.bindGroup.isValid() && SameView(slot.boundClipMaskView, clipMaskView)) {
    return true;
  }
  const MaskBindings& b = MaskBindingIndices();
  const gpu::BufferRef buf = slot.buffer;
  const auto region = [&buf](uint32_t binding, const GeodeResidentSlot::Region& r) {
    return gpu::BindGroupEntry{binding, gpu::BufferBinding{buf, r.offset, r.size}};
  };
  gpu::Result<gpu::BindGroup> created =
      gpuContext->gpuDevice->createBindGroup(gpu::BindGroupDescriptor{
          "GeodeResidentMaskBindGroup",
          maskPipelineOwned->bindGroupLayout(),
          {region(b.uniforms, slot.uniform), region(b.bands, slot.bands),
           region(b.curves, slot.curves),
           gpu::BindGroupEntry{b.clipMask, gpu::TextureViewBinding{clipMaskView}},
           region(b.vBands, slot.vBands), region(b.vCurves, slot.vCurves),
           region(b.hGrid, slot.hGrid), region(b.vGrid, slot.vGrid), region(b.hRefs, slot.hRefs),
           region(b.vRefs, slot.vRefs)}});
  if (created.hasError()) {
    return false;
  }
  // Draws recorded earlier in this frame may still name the group this replaces.
  device->deferDestroy(std::move(slot.bindGroup));
  slot.bindGroup = std::move(created).result();
  slot.boundClipMaskView = clipMaskView;
  return true;
}

void GeoEncoder::endMaskPass() {
  if (!impl_->maskPassOpen) {
    return;
  }
  (void)impl_->maskPass->end();
  impl_->maskPass = nullptr;
  impl_->maskPassOpen = false;
  // Rebind pipeline tracker - the main pass will need to re-select a
  // pipeline on its next draw.
  impl_->currentPipeline = Impl::BoundPipeline::kNone;
  impl_->currentPipelineIsGradient = false;
  // Restore encoder transform in case the caller trampled it with a
  // mask-local transform.
  impl_->transform = impl_->maskPassSavedTransform;
}

void GeoEncoder::setClipMask(const gpu::TextureView& maskView) {
  impl_->activeClipMaskView = &maskView;
  ++impl_->clipStateVersion;
  // activeClipMaskTexture keepalive is left empty by this overload; the
  // caller must guarantee the parent stays alive. The 2-arg overload
  // is preferred for any path that doesn't own the texture's lifetime
  // at the call site (e.g. `RendererGeode::updateEncoderScissor`
  // pulling the view off a clip-stack entry that may be destroyed
  // before the next draw).
  impl_->activeClipMaskTexture = gpu::TextureRef();
}

void GeoEncoder::setClipMask(const gpu::Texture& maskTexture, const gpu::TextureView& maskView) {
  impl_->activeClipMaskTexture = maskTexture;
  impl_->activeClipMaskView = &maskView;
  ++impl_->clipStateVersion;
}

void GeoEncoder::clearClipMask() {
  impl_->activeClipMaskView = nullptr;
  ++impl_->clipStateVersion;
  impl_->activeClipMaskTexture = gpu::TextureRef();
}

void GeoEncoder::setBufferPool(GeodeBufferPool* pool) {
  impl_->bufferPool = pool;
}

void GeoEncoder::setArenaWriteFailureFlag(bool* failed) {
  impl_->frameArenaWriteFailed = failed;
}

void GeoEncoder::injectNextArenaWriteFailureForTesting() {
  impl_->failNextArenaWriteForTesting = true;
}

void GeoEncoder::setGeometryAdmission(GeometryAdmission* admission) {
  impl_->geometryAdmission = admission;
}

std::size_t GeoEncoder::patternGpuPreparationsForTesting() const {
  return impl_->patternGpuPreparations;
}

std::size_t GeoEncoder::pendingSceneAdmissionsForTesting() const {
  return impl_->pendingSceneAdmissions;
}

void GeoEncoder::injectScenePreparationFailureAfterForTesting(std::size_t successfulPreparations) {
  impl_->scenePreparationFailureCountdown = successfulPreparations;
}

void GeoEncoder::recordGeometryDebugInstance(const EncodedPath& encoded,
                                             std::span<const float> instanceTransforms) {
  impl_->recordGeometryDebugDraw(encoded, instanceTransforms);
}

void GeoEncoder::setGeometryDebugSink(GeometryDebugSink* sink, const Transform2d& rootFromTarget) {
  impl_->geometryDebugSink = sink;
  impl_->geometryDebugRootFromTarget = rootFromTarget;
}

void GeoEncoder::setAntialias(bool antialias) {
  impl_->antialias = antialias;
}

bool GeoEncoder::hasActiveClipState() const {
  return impl_->clipPolygonActive || impl_->activeClipMaskView != nullptr;
}

bool GeoEncoder::hasClipPolygon() const {
  return impl_->clipPolygonActive;
}

bool GeoEncoder::hasActiveClipMask() const {
  return impl_->activeClipMaskView != nullptr;
}

uint64_t GeoEncoder::clipStateVersion() const {
  return impl_->clipStateVersion;
}

bool GeoEncoder::hasOpenMaskPass() const {
  return impl_->maskPassOpen;
}

void GeoEncoder::setLoadPreserve() {
  // No-op if a pass is already open - loadOp is a pass-construction
  // parameter and can't be changed mid-pass. The RendererGeode caller
  // always invokes this right after constructing a fresh encoder, so the
  // pass isn't open yet in practice.
  if (impl_->passOpen) {
    return;
  }
  impl_->loadPreserve = true;
}

/// Parameters for the shared `submitFillDraw` helper. Solid-color and
/// pattern-tile fills share the same encode → upload → draw pipeline; only
/// the uniform contents and bound texture differ.
struct GeoEncoder::FillDrawArgs {
  const Path* path;
  FillRule rule;

  /// Optional precomputed encode. When non-null, `submitFillDraw`
  /// uses this directly and skips `GeodePathEncoder::encode` +
  /// `countPathEncode`. Used by the `GeodePathCacheComponent` cache-hit
  /// path. When null, the encode runs inline (legacy behavior).
  const EncodedPath* precomputedEncoded = nullptr;

  // Paint mode selector. 0 = solid, 1 = pattern.
  uint32_t paintMode;

  // Solid-fill-only fields (ignored when paintMode == 1).
  float solidColor[4];  // Premultiplied.

  // Pattern-fill-only fields (ignored when paintMode == 0).
  gpu::TextureViewRef patternView;
  gpu::SamplerRef patternSampler;
  Transform2d patternFromPath;
  Vector2d tileSize;
  float patternOpacity;

  /// Instance count for this draw. The caller passes packed
  /// per-instance transforms (8 floats each) alongside `submitFillDraw`;
  /// the encoder copies its base record per instance and overwrites each
  /// transform, so one GPU draw covers all instances with shared geometry
  /// bases.
  uint32_t instanceCount = 1;

  /// Resolved gradient paint, for the record-sourced gradient path only
  /// (`paintMode` 2 or 3). At most one is set; both null means the paint
  /// rides in `solidColor` or in the pattern fields. Borrowed for the
  /// duration of the call - the encoder copies the parameters it needs into
  /// the residence slot's persistent paint block.
  const LinearGradientParams* linearGradient = nullptr;
  const RadialGradientParams* radialGradient = nullptr;
};

void GeoEncoder::fillPath(const Path& path, const css::RGBA& color, FillRule rule,
                          const EncodedPath* precomputedEncoded) {
  FillDrawArgs args = {};
  args.path = &path;
  args.rule = rule;
  args.precomputedEncoded = precomputedEncoded;
  args.paintMode = 0u;
  const float alpha = color.a / 255.0f;
  args.solidColor[0] = (color.r / 255.0f) * alpha;
  args.solidColor[1] = (color.g / 255.0f) * alpha;
  args.solidColor[2] = (color.b / 255.0f) * alpha;
  args.solidColor[3] = alpha;
  args.patternOpacity = 1.0f;

  // Solid-mode binds the pre-created dummy texture + sampler so the
  // bind group layout (which always includes pattern bindings) is
  // complete. Both are built once in the encoder constructor.
  args.patternView = *impl_->gpuContext->dummyPatternTextureView;
  args.patternSampler = *impl_->gpuContext->dummyPatternSampler;
  args.tileSize = Vector2d(1.0, 1.0);
  args.patternFromPath = Transform2d();

  submitFillDraw(args);
}

// ============================================================================
// GPU residence
// ============================================================================

void GeoEncoder::Impl::populateBatchUniform(Uniforms& u, const FillDrawArgs& args,
                                            const Transform2d& mvpTransform, bool identityMvp) {
  if (identityMvp) {
    // Scene-batch form: the vertex stage composes an IDENTITY uniform mvp
    // with each record's host-composed transform, so the float32 matrix
    // multiply is exact and the batch reproduces the double-precision
    // host composition of the solo path. Each record carries its own pixel
    // mapping too, so the uniform's stays zero.
    writeIdentityMvp(u.mvp);
  } else {
    buildMvp(u.mvp, mvpTransform);
    writePixelMapping(u, mvpTransform);
  }
  affineToMat4(args.patternFromPath, u.patternFromPath);
  u.viewport[0] = static_cast<float>(targetWidth);
  u.viewport[1] = static_cast<float>(targetHeight);
  u.tileSize[0] = static_cast<float>(args.tileSize.x);
  u.tileSize[1] = static_cast<float>(args.tileSize.y);
  writeClipPolygonUniforms(u.hasClipPolygon, u.clipPolygonPlanes);
  u.hasClipMask = activeClipMaskView != nullptr ? 1u : 0u;
  u.antialias = antialias ? 1u : 0u;
}

void GeoEncoder::Impl::populateSceneBatchUniform(Uniforms& u) {
  FillDrawArgs args = {};
  args.tileSize = Vector2d(1.0, 1.0);
  args.patternFromPath = Transform2d();
  populateBatchUniform(u, args, Transform2d(), /*identityMvp=*/true);
}

/// Pack an affine into the record's two vec4 transform rows (the same
/// wire format `RendererGeode::Impl::packTransform` uses and the WGSL
/// `InstanceTransform` struct expects: row0 = (a, c, e, 0),
/// row1 = (b, d, f, 0)).
void packRecordTransform(InstanceRecord& r, const Transform2d& xf) {
  r.transformRow0[0] = static_cast<float>(xf.data[0]);
  r.transformRow0[1] = static_cast<float>(xf.data[2]);
  r.transformRow0[2] = static_cast<float>(xf.data[4]);
  r.transformRow0[3] = 0.0f;
  r.transformRow1[0] = static_cast<float>(xf.data[1]);
  r.transformRow1[1] = static_cast<float>(xf.data[3]);
  r.transformRow1[2] = static_cast<float>(xf.data[5]);
  r.transformRow1[3] = 0.0f;
}

/// Populate the per-instance record. For single-draw (non-instanced)
/// calls, `transform` is identity: the full deviceFromLocal transform is
/// baked into `uniforms.mvp` by `buildMvp`, exactly like the pre-record
/// uniform. Instanced callers set the encoder transform to identity and
/// pass each instance's full transform here, so `uniforms.mvp * transform`
/// reproduces the per-draw composition.
void GeoEncoder::Impl::populateInstanceRecord(InstanceRecord& r, const EncodedPath& encoded,
                                              const FillDrawArgs& args,
                                              const Transform2d& transform,
                                              const Transform2d* targetFromPath) {
  packRecordTransform(r, transform);
  if (targetFromPath != nullptr) {
    writePixelMapping(r, *targetFromPath);
    r.pixelMappingSource = 1u;
  }
  r.color[0] = args.solidColor[0];
  r.color[1] = args.solidColor[1];
  r.color[2] = args.solidColor[2];
  r.color[3] = args.solidColor[3];
  r.fillRule = (args.rule == FillRule::EvenOdd) ? 1u : 0u;
  r.paintMode = args.paintMode;
  r.patternOpacity = args.patternOpacity;
  r.gridYBase = encoded.yBase;
  r.gridHStride = encoded.hStride;
  r.gridHBandCount = encoded.hBandCount;
  r.gridXBase = encoded.xBase;
  r.gridVStride = encoded.vStride;
  r.gridVBandCount = encoded.vBandCount;
  writeBoundingPolygonUniforms(r, encoded);
  // Geometry bases are element offsets relative to the bound buffer
  // range's start. Single-draw bind groups bind each arena allocation at
  // its own offset, so every base is zero; batched draws bind whole
  // scene-class regions and fill the bases in per instance.
  r.bandBase = 0u;
  r.curveBase = 0u;
  r.vBandBase = 0u;
  r.vCurveBase = 0u;
  r.hGridBase = 0u;
  r.vGridBase = 0u;
  r.hRefsBase = 0u;
  r.vRefsBase = 0u;
  // The clip rectangle is draw state, not geometry, so it is snapshotted
  // here for every draw form. A solo draw is additionally scissored by the
  // rasterizer and the two tests agree exactly; a batched draw runs with the
  // scissor opened to the full target and relies on this value alone.
  writeClipRect(r.clipRect, r.clipRectActive);
}

void GeoEncoder::Impl::populateResidentRecord(InstanceRecord& r, const EncodedPath& encoded,
                                              const FillDrawArgs& args,
                                              const Transform2d& recordTransform,
                                              bool bakeTransform) {
  if (bakeTransform) {
    populateInstanceRecord(r, encoded, args, Transform2d());
    return;
  }
  populateInstanceRecord(r, encoded, args,
                         composeOrthographicMvp(targetWidth, targetHeight, recordTransform),
                         &recordTransform);
}

void GeoEncoder::Impl::uploadResidentGeometry(GeodeResidentSlot& slot, const EncodedPath& encoded,
                                              uint64_t uniformBytes, bool paintBlock) {
  // Drop any previous residence (first upload, or a re-upload after the stroke
  // slot rebuilt in place or the encode changed). Releases the old handles and settles the
  // live-bytes gauge before we account the new allocation. `reset()` never
  // calls `Buffer::destroy()`: an earlier draw in the open command encoder
  // may still reference the old buffer, and releasing our handle lets WebGPU
  // retain that resource for exactly as long as the recorded work needs it.
  slot.reset();

  const uint64_t bandsBytes = encoded.bands.size() * sizeof(EncodedPath::Band);
  const uint64_t curvesBytes = encoded.curves.size() * 6u * sizeof(float);
  const uint64_t hRefsBytes = encoded.curveIndices.size() * sizeof(uint32_t);
  const uint64_t vBandsBytes = encoded.vBands.size() * sizeof(EncodedPath::Band);
  const uint64_t vCurvesBytes = encoded.vCurves.size() * 6u * sizeof(float);
  const uint64_t vRefsBytes = encoded.vCurveIndices.size() * sizeof(uint32_t);
  const uint64_t hGridBytes = encoded.hBandGrid.size() * sizeof(uint32_t);
  const uint64_t vGridBytes = encoded.vBandGrid.size() * sizeof(uint32_t);

  // Lay out the combined buffer. Each storage region's offset satisfies
  // `kStorageOffsetAlignment`; the uniform region needs `kUniformOffsetAlignment`. Empty storage
  // regions reserve a `kStorageDummyBytes` zero-filled dummy slot (the
  // shader's band-count gate never dereferences them), mirroring the arena
  // `allocStorageOrDummy` dummy.
  uint64_t cursor = 0;
  auto place = [&](GeodeResidentSlot::Region& r, uint64_t bytes, uint64_t alignment,
                   bool storageDummy) {
    cursor = alignUp(cursor, alignment);
    r.offset = cursor;
    r.size = (storageDummy && bytes == 0) ? kStorageDummyBytes : roundUp4(bytes);
    cursor += r.size;
  };
  // The four grid regions are placed adjacently so ONE combined storage
  // binding (binding 10) covers them. A solo draw's uniform carries bases
  // relative to that binding's range; a batched draw's record carries
  // chunk-relative bases, because its binding spans the whole chunk.
  place(slot.bands, bandsBytes, kStorageOffsetAlignment, /*storageDummy=*/true);
  place(slot.curves, curvesBytes, kStorageOffsetAlignment, /*storageDummy=*/true);
  place(slot.vBands, vBandsBytes, kStorageOffsetAlignment, /*storageDummy=*/true);
  place(slot.vCurves, vCurvesBytes, kStorageOffsetAlignment, /*storageDummy=*/true);
  place(slot.hGrid, hGridBytes, kStorageOffsetAlignment, /*storageDummy=*/true);
  place(slot.vGrid, vGridBytes, kStorageOffsetAlignment, /*storageDummy=*/true);
  place(slot.hRefs, hRefsBytes, kStorageOffsetAlignment, /*storageDummy=*/true);
  place(slot.vRefs, vRefsBytes, kStorageOffsetAlignment, /*storageDummy=*/true);
  // A fill slot reserves the gradient paint block unconditionally: paint can change
  // from solid to gradient without the geometry changing, and re-laying-out
  // the slot for that would move every region and invalidate the cached bind
  // group. It stays zero-filled for a solid fill, whose record never reads it.
  // A clip-mask slot has no paint and binds no paint block.
  if (paintBlock) {
    place(slot.paint, kPaintBlockBytes, kStorageOffsetAlignment, /*storageDummy=*/false);
  } else {
    slot.paint = {};
  }
  place(slot.uniform, uniformBytes, kUniformOffsetAlignment, /*storageDummy=*/false);

  // Round the slot up to the slab's allocation alignment so consecutive
  // slots leave no unwritten hole between them: a hole inside a chunk is a
  // byte the driver still owes a zero-fill to, and a cross-entity batch
  // binds whole chunks, so a hole would become clear work on the frame that
  // first binds past it.
  const uint64_t totalSize = alignUp(cursor, kStorageOffsetAlignment);

  // Suballocate from the document's resident slab (one growable buffer
  // chunk set instead of a buffer per slot). The slab is installed by the
  // renderer at slot creation and belongs to this device.
  GeodeResidentSlab::Allocation alloc;
  if (slot.slab == nullptr || slot.slab->owningDeviceId() != device->deviceId() ||
      !slot.slab->allocate(*device, totalSize, kStorageOffsetAlignment, alloc)) {
    return;
  }
  slot.buffer = alloc.buffer;
  slot.bufferId = alloc.bufferId;
  slot.allocationOffset = alloc.offset;
  slot.allocationSize = alloc.size;

  // Assemble the whole slot in one zero-filled staging blob so padding,
  // dummy regions, and the not-yet-written uniform all read as zero, then
  // upload it in a single `writeBuffer` at the allocation's absolute
  // offset. Region offsets are relative to the allocation start here and
  // are shifted to absolute buffer offsets below. The draw path rewrites
  // just the uniform region afterwards, so a camera/color-only change stays
  // a small write.
  std::vector<uint8_t> staging(totalSize, 0u);
  auto blit = [&](const GeodeResidentSlot::Region& r, const void* data, uint64_t bytes) {
    if (bytes > 0) {
      std::memcpy(staging.data() + r.offset, data, bytes);
    }
  };
  blit(slot.bands, encoded.bands.data(), bandsBytes);
  blit(slot.curves, encoded.curves.data(), curvesBytes);
  blit(slot.hRefs, encoded.curveIndices.data(), hRefsBytes);
  blit(slot.vBands, encoded.vBands.data(), vBandsBytes);
  blit(slot.vCurves, encoded.vCurves.data(), vCurvesBytes);
  blit(slot.vRefs, encoded.vCurveIndices.data(), vRefsBytes);
  blit(slot.hGrid, encoded.hBandGrid.data(), hGridBytes);
  blit(slot.vGrid, encoded.vBandGrid.data(), vGridBytes);

  (void)gpuContext->gpuDevice->writeBuffer(slot.slab->bufferForId(slot.bufferId), alloc.offset,
                                           std::span<const uint8_t>(staging.data(), totalSize));

  // Regions become absolute buffer offsets for the bind groups.
  auto shift = [&](GeodeResidentSlot::Region& r) {
    if (r.size != 0) {
      r.offset += alloc.offset;
    }
  };
  shift(slot.bands);
  shift(slot.curves);
  shift(slot.hRefs);
  shift(slot.vBands);
  shift(slot.vCurves);
  shift(slot.vRefs);
  shift(slot.hGrid);
  shift(slot.vGrid);
  shift(slot.paint);
  shift(slot.uniform);

  slot.vertexCount = encoded.boundingDrawVertexCount();
  slot.resident = true;
  slot.lastUniform.clear();  // Force the first uniform write below.
  slot.lastRecord.clear();   // Force the first record write below.
  slot.lastPaint.clear();    // The staging blob left the paint block zeroed.

  // Stamp the current device's identity so a later render by a different
  // device re-uploads instead of binding this device's buffer / bind group
  // into the other device's render pass (WebGPU rejects that).
  slot.owningDeviceId = device->deviceId();
}

void GeoEncoder::Impl::buildResidentBindGroup(GeodeResidentSlot& slot,
                                              gpu::TextureViewRef patternView,
                                              gpu::TextureViewRef clipMaskView) {
  const gpu::BufferRef buf = slot.buffer;
  const auto region = [&buf](uint32_t binding, const GeodeResidentSlot::Region& r) {
    return gpu::BindGroupEntry{binding, gpu::BufferBinding{buf, r.offset, r.size}};
  };
  // The four grid classes share one binding, so it spans them as a single range.
  // `uploadResidentGeometry` places them adjacently and the uniform's grid bases are relative to
  // this range's start.
  const GridRegionSpan grid = gridRegionSpan(slot);

  // Geometry classes bind this slot's own sub-ranges, not the whole slab chunk. A whole-chunk
  // view would also cover the chunk's not-yet-written bytes, and every byte a binding exposes has
  // to be zero-filled before the first draw that can read it: on a cold frame that turns each new
  // slot's first draw into a clear of the chunk's unwritten remainder, which is pure cost for a
  // draw that only ever reads its own regions. Tight ranges start every geometry class at element
  // zero, which is what the uniform's bases say for a solo draw. Cross-entity batches read several
  // slots through one binding and build their own whole-chunk bind group with chunk-relative bases
  // in each instance record.
  //
  // The clip-mask slot binds the active path-clip mask, or the identity coverage dummy when no
  // clip mask is active. The renderer keeps a clip-mask texture's view across frames, so a draw
  // under an unchanged clip binds the same view and keeps this group. A solo resident
  // draw reads its paint from the slot's uniform, so the record binding only has to supply the
  // vertex stage's identity transform; binding the shared identity record keeps this slot out of
  // the record slab entirely. The paint block binds on the same tight-range terms, so the
  // uniform's `paintBase` is zero. The sampler is the device's linear repeat sampler, the same
  // descriptor the arena pattern fill creates per draw.
  const gpu::TextureViewRef boundPatternView =
      patternView.isValid() ? patternView
                            : gpu::TextureViewRef(*gpuContext->dummyPatternTextureView);
  gpu::Result<gpu::BindGroup> created =
      gpuContext->gpuDevice->createBindGroup(gpu::BindGroupDescriptor{
          "GeodeResidentBindGroup",
          pipeline->bindGroupLayout(),
          {region(FillBinding("uniforms"), slot.uniform), region(FillBinding("bands"), slot.bands),
           region(FillBinding("curveData"), slot.curves),
           gpu::BindGroupEntry{FillBinding("patternTexture"),
                               gpu::TextureViewBinding{boundPatternView}},
           gpu::BindGroupEntry{FillBinding("patternSampler"),
                               gpu::SamplerBinding{*gpuContext->dummyPatternSampler}},
           gpu::BindGroupEntry{FillBinding("clipMaskTexture"),
                               gpu::TextureViewBinding{clipMaskView}},
           gpu::BindGroupEntry{FillBinding("instances"),
                               gpu::BufferBinding{*gpuContext->identityInstanceRecordBuffer, 0,
                                                  sizeof(InstanceRecord)}},
           region(FillBinding("vBands"), slot.vBands),
           region(FillBinding("vCurveData"), slot.vCurves),
           gpu::BindGroupEntry{FillBinding("gridData"),
                               gpu::BufferBinding{buf, grid.offset, grid.size}},
           region(FillBinding("paintData"), slot.paint)}});
  if (created.hasError()) {
    return;
  }
  // The group this replaces may still be named by draws recorded earlier in the frame that have
  // not reached the backend yet, so let the frame-boundary destroy pass reclaim it.
  device->deferDestroy(std::move(slot.bindGroup));
  slot.bindGroup = std::move(created).result();
  slot.boundPatternView = patternView;
  slot.boundClipMaskView = clipMaskView;
}

bool GeoEncoder::Impl::submitResidentFillDraw(GeodeResidentSlot& slot, const EncodedPath& encoded,
                                              const FillDrawArgs& args) {
  if (!ensurePassOpen()) {
    return false;
  }
  bindSolidPipeline();

  if (!ensureResidentSceneRecordImpl(slot, encoded, args, transform, nullptr, nullptr,
                                     /*bakeTransform=*/true)) {
    return false;
  }

  // ensureResidentSceneRecordImpl already wrote the uniform + record.

  // A pattern fill binds its tile; a solid fill binds the dummy pattern texture.
  const gpu::TextureViewRef patternView =
      args.paintMode == 1u ? args.patternView : gpu::TextureViewRef();
  const gpu::TextureViewRef clipMaskView = currentClipMaskView();
  const auto bindGroupMatches = [&] {
    return slot.bindGroup.isValid() && SameView(slot.boundPatternView, patternView) &&
           SameView(slot.boundClipMaskView, clipMaskView);
  };
  if (!bindGroupMatches()) {
    buildResidentBindGroup(slot, patternView, clipMaskView);
  }
  if (!bindGroupMatches()) {
    return false;
  }

  recordGeometryDebugDraw(encoded);
  (void)pass->setBindGroup(0, slot.bindGroup);
  (void)pass->draw(slot.vertexCount, 1, 0, 0);
  return true;
}

void GeoEncoder::Impl::publishSlotPaint(GeodeResidentSlot& slot, const FillDrawArgs& args) {
  if (args.linearGradient == nullptr && args.radialGradient == nullptr) {
    slot.paintMode = args.paintMode;
    slot.gradientSpread = 0u;
    slot.gradientStopCount = 0u;
    return;
  }

  float rows[kPaintBlockRows * 4] = {};
  uint32_t stopCount = 0;
  if (args.linearGradient != nullptr) {
    const LinearGradientParams& params = *args.linearGradient;
    writeGradientPaintBlock(rows, params, params.stops);
    rows[2 * 4 + 0] = static_cast<float>(params.startGrad.x);
    rows[2 * 4 + 1] = static_cast<float>(params.startGrad.y);
    rows[2 * 4 + 2] = static_cast<float>(params.endGrad.x);
    rows[2 * 4 + 3] = static_cast<float>(params.endGrad.y);
    slot.paintMode = kPaintModeLinearGradient;
    slot.gradientSpread = params.spreadMode;
    stopCount = static_cast<uint32_t>(params.stops.size());
  } else {
    const RadialGradientParams& params = *args.radialGradient;
    writeGradientPaintBlock(rows, params, params.stops);
    rows[3 * 4 + 0] = static_cast<float>(params.center.x);
    rows[3 * 4 + 1] = static_cast<float>(params.center.y);
    rows[3 * 4 + 2] = static_cast<float>(params.focalCenter.x);
    rows[3 * 4 + 3] = static_cast<float>(params.focalCenter.y);
    rows[4 * 4 + 0] = static_cast<float>(params.radius);
    rows[4 * 4 + 1] = static_cast<float>(params.focalRadius);
    slot.paintMode = kPaintModeRadialGradient;
    slot.gradientSpread = params.spreadMode;
    stopCount = static_cast<uint32_t>(params.stops.size());
  }
  slot.gradientStopCount = std::min<uint32_t>(kMaxGradientStops, stopCount);

  const auto* bytes = reinterpret_cast<const uint8_t*>(rows);
  if (slot.lastPaint.size() != sizeof(rows) ||
      std::memcmp(slot.lastPaint.data(), bytes, sizeof(rows)) != 0) {
    (void)gpuContext->gpuDevice->writeBuffer(
        slot.slab->bufferForId(slot.bufferId), slot.paint.offset,
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(rows), sizeof(rows)));
    if (slot.reservePaintMirror(sizeof(rows))) {
      slot.lastPaint.assign(bytes, bytes + sizeof(rows));
    }
  }
}

bool GeoEncoder::Impl::ensureResidentGeometry(GeodeResidentSlot& slot, const EncodedPath& encoded) {
  // Ensure the geometry is resident and current AND owned by THIS device.
  // Component removal is the primary invalidation; the pointer + fingerprint
  // guard catches the in-place stroke-slot rebuild (which replaces the encode
  // contents without removing the component). Every device keeps its own
  // slots, so the device-id guard no longer fires in normal operation; it is
  // a defensive cross-check, because WebGPU rejects cross-device buffers and
  // bind groups.
  const uint64_t fingerprint = residentFingerprint(encoded);
  const bool needUpload = !slot.resident || !slot.buffer.isValid() || slot.encodedKey != &encoded ||
                          slot.encodedFingerprint != fingerprint ||
                          slot.owningDeviceId != device->deviceId();
  if (needUpload) {
    uploadResidentGeometry(slot, encoded);
    slot.encodedKey = &encoded;
    slot.encodedFingerprint = fingerprint;
  }

  // The upload can fail (no slab, a device mismatch that the caller has
  // not re-wired yet, or a chunk allocation failure).
  return slot.resident && slot.buffer.isValid();
}

GeoEncoder::SceneRecordState GeoEncoder::Impl::resolvedSceneState(GeodeResidentSlot& slot,
                                                                  const FillDrawArgs& args,
                                                                  SceneRecordState* captured,
                                                                  bool publishPaint) {
  if (!publishPaint && captured) {
    return *captured;
  }
  if (publishPaint) {
    publishSlotPaint(slot, args);
  }
  SceneRecordState state;
  state.paintMode = slot.paintMode;
  state.gradientSpread = slot.gradientSpread;
  state.gradientStopCount = slot.gradientStopCount;
  writeClipRect(state.clipRect, state.clipRectActive);
  if (captured) {
    *captured = state;
  }
  return state;
}

bool GeoEncoder::Impl::ensureResidentSceneRecordImpl(
    GeodeResidentSlot& slot, const EncodedPath& encoded, const FillDrawArgs& args,
    const Transform2d& recordTransform, const GeodeRecordSlab::Slot* recordSlotOverride,
    std::vector<uint8_t>* overrideRecordCache, bool bakeTransform, SceneRecordState* recordState,
    SceneRecordMode mode, SceneRecordWrites* writes) {
  if (!ensureResidentGeometry(slot, encoded)) {
    return false;
  }
  const auto state = resolvedSceneState(slot, args, recordState, mode != SceneRecordMode::Replay);
  if (mode == SceneRecordMode::CaptureForBatch) {
    return (recordSlotOverride ? *recordSlotOverride : slot.recordSlot).buffer.isValid();
  }

  // The parameters are always computed in record form, so the solo and the
  // batch draw stay bit-identical by construction; only where they are
  // published differs.
  //   - Solo (bakeTransform): uniforms.mvp carries the full deviceFromLocal
  //     transform (double precision on the host, exactly like the per-frame
  //     arena path) and the parameters are mirrored into the slot's uniform.
  //     No record is written and none is allocated: the draw binds the
  //     device's shared identity record and reads its paint from the
  //     uniform, so a same-frame repeat of this entity can never overwrite
  //     an already-recorded draw's parameters.
  //   - Scene batch (orthographic uniform): uniforms.mvp is the orthographic
  //     mapping and the record carries the caller's per-instance transform,
  //     so one uniform serves every instance and the parameters must live
  //     per instance.
  // Either way the write is skipped when the bytes are unchanged, so a
  // static re-render emits zero buffer writes.
  InstanceRecord record = {};
  populateResidentRecord(record, encoded, args, recordTransform, bakeTransform);
  // Chunk-relative element offsets, which is what a cross-entity batch
  // needs: its one bind group spans the whole chunk so every instance can
  // reach its own slot. A solo draw binds its own sub-ranges instead and
  // overrides these with range-relative bases below.
  record.bandBase = static_cast<uint32_t>(slot.bands.offset / sizeof(EncodedPath::Band));
  record.curveBase = static_cast<uint32_t>(slot.curves.offset / sizeof(float));
  record.vBandBase = static_cast<uint32_t>(slot.vBands.offset / sizeof(EncodedPath::Band));
  record.vCurveBase = static_cast<uint32_t>(slot.vCurves.offset / sizeof(float));
  record.hGridBase = static_cast<uint32_t>(slot.hGrid.offset / sizeof(uint32_t));
  record.vGridBase = static_cast<uint32_t>(slot.vGrid.offset / sizeof(uint32_t));
  record.hRefsBase = static_cast<uint32_t>(slot.hRefs.offset / sizeof(uint32_t));
  record.vRefsBase = static_cast<uint32_t>(slot.vRefs.offset / sizeof(uint32_t));

  // Paint and clip. A gradient's parameters and stop ramp go into the slot's
  // own paint block, and the record only carries the index of that block plus
  // the two scalars the shader needs before it reads it.
  //
  // Both the paint scalars and the clip rectangle come from state OUTSIDE this
  // call's arguments - the slot and the encoder - and a batch re-derives an
  // instance's record when it flushes, arbitrarily far from its append. By then
  // the slot's paint can belong to a later draw of the same entity and the
  // encoder's clip can have moved on, so the flush replays exactly what the
  // append captured instead of re-reading either.
  record.paintMode = state.paintMode;
  // The block's own address is slot state, not append-time state: a re-upload
  // moves it and the batch's flush-time re-ensure has to bind where it is now.
  record.paintBase = static_cast<uint32_t>(slot.paint.offset / 16u);
  record.gradientSpread = state.gradientSpread;
  record.gradientStopCount = state.gradientStopCount;
  record.clipRectActive = state.clipRectActive;
  for (size_t i = 0; i < std::size(record.clipRect); ++i) {
    record.clipRect[i] = state.clipRect[i];
  }

  if (bakeTransform) {
    // The slot's uniform region belongs exclusively to the solo resident
    // draw: scene batches bind a per-batch arena uniform instead, so the
    // scene form must not write it. Buffer writes are queue-ordered ahead
    // of every draw in the frame's single submit, so a scene-form write
    // after a recorded solo draw would retroactively change that draw's
    // uniform (last write wins at submit time).
    publishSoloUniform(slot, args, record);
    return true;
  }

  return publishInstanceRecord(slot, record, recordSlotOverride, overrideRecordCache, writes);
}

void GeoEncoder::Impl::publishSoloUniform(GeodeResidentSlot& slot, const FillDrawArgs& args,
                                          const InstanceRecord& record) {
  Uniforms u = {};
  populateBatchUniform(u, args, transform, /*identityMvp=*/false);
  copyRecordParamsToUniform(u, record);
  writeSoloGeometryBases(u, slot);

  const auto* uBytes = reinterpret_cast<const uint8_t*>(&u);
  if (slot.lastUniform.size() == sizeof(Uniforms) &&
      std::memcmp(slot.lastUniform.data(), uBytes, sizeof(Uniforms)) == 0) {
    return;
  }

  (void)gpuContext->gpuDevice->writeBuffer(
      slot.slab->bufferForId(slot.bufferId), slot.uniform.offset,
      std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&u), sizeof(Uniforms)));
  if (slot.reserveUniformMirror(sizeof(Uniforms))) {
    slot.lastUniform.assign(uBytes, uBytes + sizeof(Uniforms));
  }
}

bool GeoEncoder::SceneRecordWrites::flush() {
  if (records_.empty()) {
    return true;
  }
  const auto* data = reinterpret_cast<const uint8_t*>(records_.data());
  const bool ok = encoder_.impl_->writeFrameBytes(*buffer_, offset_,
                                                  {data, records_.size() * sizeof(InstanceRecord)});
  if (ok) {
    for (std::size_t i = 0; i < mirrors_.size(); ++i) {
      if (mirrors_[i]) {
        const uint8_t* first = data + i * sizeof(InstanceRecord);
        mirrors_[i]->assign(first, first + sizeof(InstanceRecord));
      }
    }
  }
  records_.clear();
  mirrors_.clear();
  return ok;
}

bool GeoEncoder::SceneRecordWrites::append(const gpu::Buffer& buffer, uint64_t offset,
                                           const InstanceRecord& record,
                                           std::vector<uint8_t>* mirror) {
  constexpr std::size_t kMaximumRecords = 64 * 1024 / sizeof(InstanceRecord);
  if (buffer_ != &buffer || records_.size() == kMaximumRecords ||
      offset != offset_ + records_.size() * sizeof(InstanceRecord)) {
    if (!flush()) {
      return false;
    }
    buffer_ = &buffer;
    offset_ = offset;
  }
  records_.push_back(record);
  mirrors_.push_back(mirror);
  return true;
}

bool GeoEncoder::Impl::publishInstanceRecord(GeodeResidentSlot& slot, const InstanceRecord& record,
                                             const GeodeRecordSlab::Slot* recordSlotOverride,
                                             std::vector<uint8_t>* overrideRecordCache,
                                             SceneRecordWrites* writes) {
  const GeodeRecordSlab::Slot& recordSlot =
      recordSlotOverride != nullptr ? *recordSlotOverride : slot.recordSlot;
  if (!recordSlot.buffer.isValid()) {
    return false;
  }

  // The cache guarding this write, or null when nothing guards it. An
  // override slot without a caller-supplied cache is a per-frame temporary
  // (same-frame repeat draws): always fresh, so always written.
  std::vector<uint8_t>* cache =
      recordSlotOverride != nullptr ? overrideRecordCache : &slot.lastRecord;
  const auto* rBytes = reinterpret_cast<const uint8_t*>(&record);
  if (cache && std::ranges::equal(*cache, std::span(rBytes, sizeof(record)))) {
    return true;
  }

  const gpu::Buffer& buffer = slot.recordSlab->bufferForId(recordSlot.bufferId);
  if (!recordSlotOverride && !slot.reserveRecordMirror(sizeof(InstanceRecord))) {
    cache = nullptr;
  }
  if (writes) {
    return writes->append(buffer, recordSlot.offset, record, cache);
  }
  if (gpuContext->gpuDevice->writeBuffer(buffer, recordSlot.offset, {rBytes, sizeof(record)})
          .hasError()) {
    return false;
  }
  if (cache) {
    cache->assign(rBytes, rBytes + sizeof(record));
  }
  return true;
}

void GeoEncoder::fillPathResident(GeodeResidentSlot& slot, const EncodedPath& encoded,
                                  const css::RGBA& color, FillRule rule, uint64_t frameId) {
  if (!impl_->admitGeometry(encoded, 1u) || encoded.empty()) {
    return;
  }

  // Build the same solid-fill args fillPath would, so both paths share
  // populateBatchUniform / populateInstanceRecord and the fallback stays
  // bit-exact.
  FillDrawArgs args = {};
  args.path = nullptr;
  args.rule = rule;
  args.precomputedEncoded = &encoded;
  args.paintMode = 0u;
  const float alpha = color.a / 255.0f;
  args.solidColor[0] = (color.r / 255.0f) * alpha;
  args.solidColor[1] = (color.g / 255.0f) * alpha;
  args.solidColor[2] = (color.b / 255.0f) * alpha;
  args.solidColor[3] = alpha;
  args.patternOpacity = 1.0f;
  args.patternView = *impl_->gpuContext->dummyPatternTextureView;
  args.patternSampler = *impl_->gpuContext->dummyPatternSampler;
  args.tileSize = Vector2d(1.0, 1.0);
  args.patternFromPath = Transform2d();

  submitResidentOrArenaFill(slot, encoded, args, frameId);
}

void GeoEncoder::fillPathPatternResident(GeodeResidentSlot& slot, const EncodedPath& encoded,
                                         FillRule rule, const PatternPaint& paint,
                                         uint64_t frameId) {
  if (paint.tile == nullptr || !paint.tileView.isValid() || paint.tileSize.x <= 0.0 ||
      paint.tileSize.y <= 0.0) {
    return;
  }
  if (!impl_->admitGeometry(encoded, 1u) || encoded.empty()) {
    return;
  }

  // The tile view and the device's linear repeat sampler outlive the frame, so the resident bind
  // group can keep naming them. The sampler has the descriptor the arena fill creates per draw.
  submitResidentOrArenaFill(slot, encoded,
                            PatternFillArgs(nullptr, encoded, rule, paint, paint.tileView,
                                            *impl_->gpuContext->dummyPatternSampler),
                            frameId);
}

void GeoEncoder::submitResidentOrArenaFill(GeodeResidentSlot& slot, const EncodedPath& encoded,
                                           const FillDrawArgs& args, uint64_t frameId) {
  // A draw under a path clip mask or a clip polygon stays resident: its uniform carries the clip
  // flag and the polygon's planes exactly as the arena draw's does, compared before it is written,
  // and its bind group binds the mask's view, which the renderer keeps across frames. An open mask
  // pass still takes the per-frame arena path.
  if (impl_->maskPassOpen) {
    submitFillDraw(args, {}, /*requireAdmission=*/false);
    return;
  }
  // A slot's single uniform buffer can only carry one draw's uniform per
  // frame, and its cached bind group only one pattern tile. If a frame that
  // drew this slot resident is still open - an earlier draw in THIS frame,
  // when this repeat could not take a repeat record of its own (a clip mask,
  // gradient or pattern paint, a refused record), or an
  // outer renderer's frame on this device that recorded a draw against the
  // slot while an offscreen pass renders the same document - route this draw
  // through the arena path so it gets its
  // own uniform + bind group instead of clobbering the parameters that
  // recorded draw reads at submit. Frame stamps are device-scoped
  // generations, so the claim compares against the device's oldest open
  // generation; the gate still applies only when the slot is resident ON
  // THIS device. Every device keeps its own slots, so a slot resident on
  // another device is not reachable here; the check is a defensive
  // cross-check, and a mismatch re-uploads (submitResidentFillDraw
  // re-uploads on the device-id mismatch) rather than falling back.
  // A repeat whose slot was re-uploaded mid-frame (an in-place stroke
  // rebuild clears the device id) is NOT gated here: the re-upload took a
  // fresh slab range with its own uniform region, and a solo resident draw
  // publishes its paint through that uniform rather than through a shared
  // per-entity record, so the earlier recorded draw of this slot keeps its
  // own parameters at submit time.
  if (slot.owningDeviceId == impl_->device->deviceId() &&
      (impl_->device->frameStampClaimed(slot.lastResidentFrame) ||
       impl_->device->frameStampClaimed(slot.lastSceneFrame))) {
    submitFillDraw(args, {}, /*requireAdmission=*/false);
    return;
  }
  slot.lastResidentFrame = frameId;
  if (!impl_->submitResidentFillDraw(slot, encoded, args)) {
    submitFillDraw(args, {}, /*requireAdmission=*/false);
  }
}

void GeoEncoder::fillPathInstanced(const EncodedPath& encoded, const css::RGBA& color,
                                   FillRule rule, std::span<const float> instanceTransforms) {
  if (encoded.empty() || instanceTransforms.empty()) {
    return;
  }
  // Caller packs 8 floats per instance - two vec4f rows of a row-major
  // affine. Malformed inputs drop silently rather than tripping a
  // validation error mid-frame.
  const size_t totalFloats = instanceTransforms.size();
  const uint32_t instanceCount = static_cast<uint32_t>(totalFloats / 8u);
  if (instanceCount == 0u || totalFloats != static_cast<size_t>(instanceCount) * 8u) {
    return;
  }

  FillDrawArgs args = {};
  // `args.path` stays null - with a precomputed encode the submit path
  // never re-encodes, so the raw Path isn't needed. Gradient/pattern
  // variants aren't batchable in this PR; pure solid only.
  args.path = nullptr;
  args.rule = rule;
  args.precomputedEncoded = &encoded;
  args.paintMode = 0u;
  const float alpha = color.a / 255.0f;
  args.solidColor[0] = (color.r / 255.0f) * alpha;
  args.solidColor[1] = (color.g / 255.0f) * alpha;
  args.solidColor[2] = (color.b / 255.0f) * alpha;
  args.solidColor[3] = alpha;
  args.patternOpacity = 1.0f;
  args.patternView = *impl_->gpuContext->dummyPatternTextureView;
  args.patternSampler = *impl_->gpuContext->dummyPatternSampler;
  args.tileSize = Vector2d(1.0, 1.0);
  args.patternFromPath = Transform2d();

  // submitFillDraw builds the per-instance records itself: it copies the
  // base record (shared color / rule / grid / bounding polygon / geometry
  // bases) per instance and overwrites each copy's transform.
  args.instanceCount = instanceCount;

  submitFillDraw(args, instanceTransforms);
}

bool GeoEncoder::ensureResidentSceneRecord(GeodeResidentSlot& slot, const EncodedPath& encoded,
                                           const ScenePaint& paint, FillRule rule,
                                           const Transform2d& recordTransform,
                                           const GeodeRecordSlab::Slot* recordSlotOverride,
                                           std::vector<uint8_t>* overrideRecordCache,
                                           SceneRecordState* recordState, SceneRecordMode mode,
                                           SceneRecordWrites* writes) {
  const bool publishPaint = mode != SceneRecordMode::Replay;
  if (publishPaint && !impl_->admitSceneInstance(encoded, paint)) {
    return false;
  }
  if (encoded.empty()) {
    return false;
  }
  if (publishPaint && impl_->scenePreparationFailureCountdown.has_value()) {
    if (*impl_->scenePreparationFailureCountdown == 0u) {
      impl_->scenePreparationFailureCountdown.reset();
      impl_->releaseResidentInstance(encoded);
      return false;
    }
    --*impl_->scenePreparationFailureCountdown;
  }
  const css::RGBA& color = paint.color;
  // Build the same solid-fill args fillPath would, so the shared ensure
  // path produces byte-identical uniforms and records.
  FillDrawArgs args = {};
  args.path = nullptr;
  args.rule = rule;
  args.precomputedEncoded = &encoded;
  args.paintMode = 0u;
  const float alpha = color.a / 255.0f;
  args.solidColor[0] = (color.r / 255.0f) * alpha;
  args.solidColor[1] = (color.g / 255.0f) * alpha;
  args.solidColor[2] = (color.b / 255.0f) * alpha;
  args.solidColor[3] = alpha;
  args.patternOpacity = 1.0f;
  args.patternView = *impl_->gpuContext->dummyPatternTextureView;
  args.patternSampler = *impl_->gpuContext->dummyPatternSampler;
  args.tileSize = Vector2d(1.0, 1.0);
  args.patternFromPath = Transform2d();
  args.linearGradient = paint.linearGradient;
  args.radialGradient = paint.radialGradient;
  const bool prepared = impl_->ensureResidentSceneRecordImpl(
      slot, encoded, args, recordTransform, recordSlotOverride, overrideRecordCache,
      /*bakeTransform=*/false, recordState, mode, writes);
  if (publishPaint && !prepared) {
    impl_->releaseResidentInstance(encoded);
  } else if (publishPaint && impl_->geometryAdmission != nullptr) {
    ++impl_->pendingSceneAdmissions;
  }
  return prepared;
}

void GeoEncoder::releasePreparedSceneAdmission(const EncodedPath& encoded) {
  if (impl_->geometryAdmission == nullptr || impl_->pendingSceneAdmissions == 0u) {
    return;
  }
  --impl_->pendingSceneAdmissions;
  impl_->releaseResidentInstance(encoded);
}

std::optional<GeoEncoder::ClipUniformBinding> GeoEncoder::publishOccurrenceClipUniform(
    GeodeOccurrenceRecords& records, GeodeOccurrenceRecords::Occurrence& occurrence,
    const std::shared_ptr<GeodeResidentSlab>& slab) {
  if (!impl_->clipPolygonActive || slab == nullptr ||
      slab->owningDeviceId() != impl_->device->deviceId()) {
    return std::nullopt;
  }
  // Every range comes from the repeated slot's slab; when that slab is replaced, the ranges of
  // the old one go back to it.
  if (records.clipUniformSlab != slab) {
    records.releaseClipUniforms();
    records.clipUniformSlab = slab;
  }
  GeodeClipUniform* uniform = records.reserveClipUniform(occurrence, sizeof(Uniforms));
  if (uniform == nullptr) {
    return std::nullopt;
  }
  Uniforms u = {};
  impl_->populateSceneBatchUniform(u);
  const auto* bytes = reinterpret_cast<const uint8_t*>(&u);
  if (uniform->size == 0) {
    // A whole number of slab alignment units, so the range leaves no unwritten bytes between it
    // and the allocation after it; its first write covers all of it.
    const uint64_t rangeBytes = alignUp(sizeof(Uniforms), kStorageOffsetAlignment);
    GeodeResidentSlab::Allocation alloc;
    if (!slab->allocate(*impl_->device, rangeBytes, kStorageOffsetAlignment, alloc)) {
      return std::nullopt;
    }
    std::vector<uint8_t> staging(rangeBytes, 0u);
    std::memcpy(staging.data(), bytes, sizeof(Uniforms));
    (void)impl_->gpuContext->gpuDevice->writeBuffer(slab->bufferForId(alloc.bufferId), alloc.offset,
                                                    staging);
    uniform->buffer = alloc.buffer;
    uniform->bufferId = alloc.bufferId;
    uniform->offset = alloc.offset;
    uniform->size = alloc.size;
    uniform->lastBytes.assign(bytes, bytes + sizeof(Uniforms));
  } else if (uniform->lastBytes.size() != sizeof(Uniforms) ||
             std::memcmp(uniform->lastBytes.data(), bytes, sizeof(Uniforms)) != 0) {
    (void)impl_->gpuContext->gpuDevice->writeBuffer(
        slab->bufferForId(uniform->bufferId), uniform->offset,
        std::span<const uint8_t>(bytes, sizeof(Uniforms)));
    // The copy's capacity was reserved and charged with the uniform, so this assigns in place.
    uniform->lastBytes.assign(bytes, bytes + sizeof(Uniforms));
  }
  return ClipUniformBinding{uniform->buffer, uniform->bufferId, uniform->offset};
}

GeoEncoder::Impl::Allocation GeoEncoder::Impl::resolveSceneBatchUniform(
    const SceneBatchBinding& binding, const FillDrawArgs& args) {
  Allocation uniAlloc = {};
  // A batch under a clip polygon binds the uniform its instances published when they were
  // appended, which carries the polygon; every instance of a batch shares one clip state.
  if (binding.clipUniform.has_value()) {
    uniAlloc.buffer = binding.clipUniform->buffer;
    uniAlloc.bufferId = binding.clipUniform->bufferId;
    uniAlloc.offset = binding.clipUniform->offset;
    uniAlloc.size = sizeof(Uniforms);
    return uniAlloc;
  }

  // Batch uniforms are frame-constant, so they live in the document's
  // record slab and a steady frame rewrites nothing. The per-frame arena is
  // the fallback when no slab is supplied or its cache is full.
  Uniforms u = {};
  populateBatchUniform(u, args, Transform2d(), /*identityMvp=*/true);
  if (binding.recordSlab != nullptr) {
    const GeodeRecordSlab::BatchUniformHandle uniform =
        binding.recordSlab->acquireBatchUniform(*device, &u, sizeof(Uniforms));
    uniAlloc.buffer = uniform.buffer;
    uniAlloc.bufferId = uniform.bufferId;
    uniAlloc.offset = 0;
    uniAlloc.size = sizeof(Uniforms);
  }
  if (!uniAlloc.buffer.isValid()) {
    uniAlloc = allocSceneBatchUniform(u);
  }
  return uniAlloc;
}

void GeoEncoder::fillPathSceneBatch(const css::RGBA& color, FillRule rule,
                                    const SceneBatchBinding& binding) {
  if (!impl_->validateAndConsumeSceneBatch(binding)) {
    return;
  }
  if (!impl_->ensurePassOpen()) {
    return;
  }
  impl_->bindSolidBatchedPipeline();

  // Batch-level uniform: orthographic mapping only (the caller set the
  // encoder transform to identity). Pattern and clip-mask fields use the
  // device dummies and zero flags: batchable draws never carry patterns or
  // clip masks.
  FillDrawArgs args = {};
  args.rule = rule;
  args.paintMode = 0u;
  const float alpha = color.a / 255.0f;
  args.solidColor[0] = (color.r / 255.0f) * alpha;
  args.solidColor[1] = (color.g / 255.0f) * alpha;
  args.solidColor[2] = (color.b / 255.0f) * alpha;
  args.solidColor[3] = alpha;
  args.patternOpacity = 1.0f;
  args.patternView = *impl_->gpuContext->dummyPatternTextureView;
  args.patternSampler = *impl_->gpuContext->dummyPatternSampler;
  args.tileSize = Vector2d(1.0, 1.0);
  args.patternFromPath = Transform2d();
  args.instanceCount = binding.instanceCount;

  const Impl::Allocation uniAlloc = impl_->resolveSceneBatchUniform(binding, args);

  // Whole-chunk views: valid while a chunk stays under the device's
  // maxStorageBufferBindingSize (default 128 MiB); kInitialChunkBytes
  // doubling reaches that only for documents far beyond the current
  // corpus, and the failure is a loud bind-group validation error.
  const uint64_t chunkBytes = binding.chunkBytes;
  const uint64_t recordSpanStart = binding.firstRecordOffset;
  const uint64_t recordSpanBytes =
      static_cast<uint64_t>(binding.instanceCount) * sizeof(InstanceRecord);

  const auto chunkEntry = [&](uint32_t bindingIndex) {
    return gpu::BindGroupEntry{bindingIndex,
                               gpu::BufferBinding{binding.chunkBuffer, 0, chunkBytes}};
  };

  // Buffer IDENTITIES, never handle addresses: the cache lives on the device, which outlives the
  // documents drawn on it, and a destroyed document's slots are handed straight back out to the
  // next one. See `GeodeDevice::SceneBatchBindGroupKey`.
  GeodeDevice::SceneBatchBindGroupKey cacheKey = {};
  cacheKey.uniformBufferId = uniAlloc.bufferId;
  cacheKey.uniformOffset = uniAlloc.offset;
  cacheKey.uniformSize = uniAlloc.size;
  cacheKey.chunkBufferId = binding.chunkBufferId;
  cacheKey.chunkBytes = chunkBytes;
  cacheKey.recordBufferId = binding.recordBufferId;
  cacheKey.recordOffset = recordSpanStart;
  cacheKey.recordBytes = recordSpanBytes;

  // A zero id means some buffer in this binding has no stable identity, so no key can distinguish
  // it from a later buffer; skip the cache entirely rather than store an entry that a future batch
  // could match by accident.
  const bool cacheable =
      cacheKey.uniformBufferId != 0 && cacheKey.chunkBufferId != 0 && cacheKey.recordBufferId != 0;

  std::vector<gpu::BindGroupEntry> entries = {
      gpu::BindGroupEntry{FillBinding("uniforms"),
                          gpu::BufferBinding{uniAlloc.buffer, uniAlloc.offset, uniAlloc.size}},
      chunkEntry(FillBinding("bands")),
      chunkEntry(FillBinding("curveData")),
      gpu::BindGroupEntry{FillBinding("patternTexture"),
                          gpu::TextureViewBinding{*impl_->gpuContext->dummyPatternTextureView}},
      gpu::BindGroupEntry{FillBinding("patternSampler"),
                          gpu::SamplerBinding{*impl_->gpuContext->dummyPatternSampler}},
      gpu::BindGroupEntry{FillBinding("clipMaskTexture"),
                          gpu::TextureViewBinding{*impl_->gpuContext->dummyClipMaskTextureView}},
      gpu::BindGroupEntry{
          FillBinding("instances"),
          gpu::BufferBinding{binding.recordBuffer, recordSpanStart, recordSpanBytes}},
      chunkEntry(FillBinding("vBands")),
      chunkEntry(FillBinding("vCurveData")),
      chunkEntry(FillBinding("gridData")),
      chunkEntry(FillBinding("paintData"))};

  const gpu::BindGroup* bindGroup =
      impl_->resolveSceneBatchBindGroup(cacheKey, cacheable, std::move(entries));
  if (bindGroup == nullptr) {
    return;
  }

  // Open the rasterizer scissor to the whole target for the duration of this
  // draw. The batch is recorded when it flushes, which can be after the
  // encoder's scissor has already moved to the next clip, so pass state is
  // not a sound source for this draw's clipping. Each instance's record
  // instead carries the rectangle that was live when the instance was
  // appended, and the fragment stage applies it. Restoring afterwards leaves
  // the pass exactly as the surrounding solo draws expect to find it.
  const bool neutralizeScissor = impl_->scissorActive;
  if (neutralizeScissor) {
    (void)impl_->pass->setScissorRect(0, 0, impl_->targetWidth, impl_->targetHeight);
  }

  // The binding covers the span of consecutive record slots starting at
  // `firstInstance`; the shader's instance_index therefore runs 0..N-1
  // (the draw's firstInstance must NOT add the slot offset again).
  (void)impl_->pass->setBindGroup(0, *bindGroup);
  (void)impl_->pass->draw(binding.vertexCount, binding.instanceCount, 0, 0);

  if (neutralizeScissor) {
    impl_->applyScissorIfPassOpen();
  }
}

void GeoEncoder::fillPathPattern(const Path& path, FillRule rule, const PatternPaint& paint,
                                 const EncodedPath* precomputedEncoded) {
  if (paint.tile == nullptr || paint.tileSize.x <= 0.0 || paint.tileSize.y <= 0.0) {
    return;
  }

  EncodedPath ownedEncoded;
  const EncodedPath* encoded =
      impl_->resolveEncodedPath(&path, rule, precomputedEncoded, ownedEncoded);
  if (encoded == nullptr) {
    return;
  }
  if (!impl_->admitReadyGeometry(*encoded, 1u)) {
    return;
  }

  ++impl_->patternGpuPreparations;
  // Build a sampler for the tile. We use linear filtering with Repeat
  // wrap mode; the shader also performs explicit modulo-style wrapping
  // via `fract()` so texture sampling never steps outside [0,1] UVs, but
  // Repeat is still the right conceptual wrap mode for any implicit
  // derivative / mip work WebGPU might do on the sampler.
  gpu::Result<gpu::Sampler> samplerResult =
      impl_->gpuContext->gpuDevice->createSampler(gpu::SamplerDescriptor{
          "GeoEncoderPatternSampler", gpu::FilterMode::Linear, gpu::FilterMode::Linear,
          gpu::AddressMode::Repeat, gpu::AddressMode::Repeat});
  if (samplerResult.hasError()) {
    return;
  }
  const gpu::Sampler& sampler = impl_->transientResources.retain(std::move(samplerResult).result());

  gpu::Result<gpu::TextureView> tileView = impl_->gpuContext->gpuDevice->createTextureView(
      *paint.tile, gpu::TextureViewDescriptor{"GeoEncoderPatternTileView"});
  if (tileView.hasError()) {
    return;
  }
  const FillDrawArgs args =
      PatternFillArgs(&path, *encoded, rule, paint,
                      impl_->transientResources.retain(std::move(tileView).result()), sampler);
  submitFillDraw(args, {}, /*requireAdmission=*/false);
}

GeoEncoder::FillDrawArgs GeoEncoder::PatternFillArgs(const Path* path, const EncodedPath& encoded,
                                                     FillRule rule, const PatternPaint& paint,
                                                     gpu::TextureViewRef tileView,
                                                     gpu::SamplerRef sampler) {
  FillDrawArgs args = {};
  args.path = path;
  args.rule = rule;
  args.precomputedEncoded = &encoded;
  args.paintMode = 1u;
  args.patternView = tileView;
  args.patternSampler = sampler;
  args.patternFromPath = paint.patternFromPath;
  args.tileSize = paint.tileSize;
  args.patternOpacity = static_cast<float>(paint.opacity);
  return args;
}

void GeoEncoder::submitFillDraw(const FillDrawArgs& args, std::span<const float> instanceTransforms,
                                bool requireAdmission) {
  // Dummy resources are pre-created in the encoder constructor; no
  // per-draw ensure call is needed.
  if (!impl_->ensurePassOpen()) {
    return;
  }
  // `bindSolidPipeline` is the single source of truth for the current
  // pipeline - it issues `setPipeline` only when the tracker reports a
  // change (from image / gradient / None). Calling `setPipeline`
  // unconditionally here used to defeat the tracker on every solid
  // draw.
  impl_->bindSolidPipeline();

  // 1. CPU encode the path into Slug band data - unless the caller
  // already supplied a precomputed encode via the path-encode cache
  // (`GeodePathCacheComponent`). Cache hits skip both the encode
  // work and the `pathEncodes` counter bump.
  EncodedPath ownedEncoded;
  const EncodedPath* encodedPtr =
      impl_->resolveEncodedPath(args.path, args.rule, args.precomputedEncoded, ownedEncoded);
  if (encodedPtr == nullptr) {
    return;
  }
  const EncodedPath& encoded = *encodedPtr;
  if ((requireAdmission && !impl_->admitGeometry(encoded, args.instanceCount)) || encoded.empty()) {
    return;  // Nothing to draw.
  }

  // 2. Allocate and upload GPU buffers via the per-encoder arenas. The analytic dual-ray fill
  // generates one convex bounding fan from vertex_index and binds two band/curve
  // SSBO sets (horizontal + vertical) plus the dense H/V band grids.
  const auto bandsAlloc = impl_->allocStorageOrDummy(
      impl_->bandArena, encoded.bands.data(), encoded.bands.size() * sizeof(EncodedPath::Band));
  const auto curvesAlloc = impl_->allocStorageOrDummy(impl_->curveArena, encoded.curves.data(),
                                                      encoded.curves.size() * 6u * sizeof(float));
  const auto vBandsAlloc = impl_->allocStorageOrDummy(
      impl_->vBandArena, encoded.vBands.data(), encoded.vBands.size() * sizeof(EncodedPath::Band));
  const auto vCurvesAlloc = impl_->allocStorageOrDummy(impl_->vCurveArena, encoded.vCurves.data(),
                                                       encoded.vCurves.size() * 6u * sizeof(float));
  const auto gridSpan = impl_->allocGridSpan(encoded);

  // Batch-level uniform + per-instance record. The uniform is shared with
  // the resident fill path so both produce byte-identical bytes; the record
  // holds everything that varies per instance (transform, color, rule,
  // grid parameters, bounding polygon, geometry bases).
  const uint32_t instanceCount = args.instanceCount;
  const bool instanced = instanceCount >= 1 && !instanceTransforms.empty() &&
                         instanceTransforms.size() == static_cast<size_t>(instanceCount) * 8u;
  Uniforms u = {};
  impl_->populateBatchUniform(u, args, impl_->transform, /*identityMvp=*/instanced);
  InstanceRecord record = {};
  impl_->populateInstanceRecord(record, encoded, args, Transform2d());

  // The four grid classes live in one packed allocation; the record carries
  // each class's element base within it.
  record.hGridBase = gridSpan.hGridBase;
  record.vGridBase = gridSpan.vGridBase;
  record.hRefsBase = gridSpan.hRefsBase;
  record.vRefsBase = gridSpan.vRefsBase;

  // Every instance of this draw shares one paint and one encoded path, so
  // the parameters ride in the uniform and the fragment stage reads no
  // record at all.
  copyRecordParamsToUniform(u, record);

  const auto uniAlloc =
      impl_->allocInArena(impl_->uniformArena, &u, sizeof(Uniforms), kUniformOffsetAlignment);

  // The instanced path copies the base record and overwrites each copy's
  // transform so every instance still shares the geometry bases computed
  // above. Instanced records carry the HOST-COMPOSED orthographic transform
  // (double precision), and the uniform mvp becomes the identity matrix, so
  // the vertex stage's float32 multiply is exact and rotated instances
  // (markers) match the solo path's host-composed bake. A single draw needs
  // no record of its own: its transform is baked into uniforms.mvp, so it
  // binds the device's shared identity record and writes nothing.
  gpu::BufferRef recordBuf;
  uint64_t recordOffset = 0;
  uint64_t recordSize = 0;
  if (instanced) {
    const auto recordAlloc = impl_->packInstanceRecords(record, instanceCount, instanceTransforms);
    recordBuf = recordAlloc.buffer;
    recordOffset = recordAlloc.offset;
    recordSize = recordAlloc.size;
  }
  if (!recordBuf.isValid()) {
    recordBuf = *impl_->gpuContext->identityInstanceRecordBuffer;
    recordOffset = 0;
    recordSize = sizeof(InstanceRecord);
  }

  // 3. Bind group - twelve entries: uniforms, H bands SSBO, H curves SSBO,
  // pattern texture, pattern sampler, clip-mask texture, clip-mask sampler,
  // per-instance records SSBO, V bands SSBO, V curves SSBO, the combined
  // dense grid storage, and the gradient paint blocks.
  gpu::Result<gpu::BindGroup> bindGroupResult =
      impl_->gpuContext->gpuDevice->createBindGroup(gpu::BindGroupDescriptor{
          "GeodeBindGroup",
          impl_->pipeline->bindGroupLayout(),
          {gpu::BindGroupEntry{FillBinding("uniforms"),
                               gpu::BufferBinding{uniAlloc.buffer, uniAlloc.offset, uniAlloc.size}},
           gpu::BindGroupEntry{
               FillBinding("bands"),
               gpu::BufferBinding{bandsAlloc.buffer, bandsAlloc.offset, bandsAlloc.size}},
           gpu::BindGroupEntry{
               FillBinding("curveData"),
               gpu::BufferBinding{curvesAlloc.buffer, curvesAlloc.offset, curvesAlloc.size}},
           gpu::BindGroupEntry{FillBinding("patternTexture"),
                               gpu::TextureViewBinding{args.patternView}},
           gpu::BindGroupEntry{FillBinding("patternSampler"),
                               gpu::SamplerBinding{args.patternSampler}},
           gpu::BindGroupEntry{FillBinding("clipMaskTexture"),
                               gpu::TextureViewBinding{impl_->currentClipMaskView()}},
           gpu::BindGroupEntry{FillBinding("instances"),
                               gpu::BufferBinding{recordBuf, recordOffset, recordSize}},
           gpu::BindGroupEntry{
               FillBinding("vBands"),
               gpu::BufferBinding{vBandsAlloc.buffer, vBandsAlloc.offset, vBandsAlloc.size}},
           gpu::BindGroupEntry{
               FillBinding("vCurveData"),
               gpu::BufferBinding{vCurvesAlloc.buffer, vCurvesAlloc.offset, vCurvesAlloc.size}},
           gpu::BindGroupEntry{FillBinding("gridData"),
                               gpu::BufferBinding{gridSpan.alloc.buffer, gridSpan.alloc.offset,
                                                  gridSpan.alloc.size}},
           gpu::BindGroupEntry{FillBinding("paintData"),
                               gpu::BufferBinding{*impl_->gpuContext->dummyPaintDataBuffer, 0,
                                                  kGradientPaintBlockRows * 4u * sizeof(float)}}}});
  if (bindGroupResult.hasError()) {
    return;
  }
  const gpu::BindGroup& bindGroup =
      impl_->transientResources.retain(std::move(bindGroupResult).result());

  // 4. Record the draw call - one convex fan per path.
  impl_->recordGeometryDebugDraw(encoded, instanceTransforms);
  (void)impl_->pass->setBindGroup(0, bindGroup);
  (void)impl_->pass->draw(encoded.boundingDrawVertexCount(), instanceCount, 0, 0);
}

namespace {

/// Populate the non-kind-specific fields of a `GradientUniforms` struct from
/// the shared parameters (transform, spread mode, stops) passed to any
/// gradient-fill call. The caller fills in `gradientKind` and any
/// kind-specific fields (start/end for linear, center/focal/radii for
/// radial) afterwards.
template <typename StopT>
void populateSharedGradientUniforms(GradientUniforms& u, const Transform2d& gradientFromPath,
                                    uint32_t spreadMode, std::span<const StopT> stops,
                                    FillRule rule, std::span<const GradientStop>& rampStops) {
  u.fillRule = (rule == FillRule::EvenOdd) ? 1u : 0u;
  u.spreadMode = spreadMode;

  // Pack `gradientFromPath` as two row-vectors:
  //   row0 = (a, c, e, 0) → gx = a*px + c*py + e
  //   row1 = (b, d, f, 0) → gy = b*px + d*py + f
  // (Transform2d::data is column-major 2x3: [a, b, c, d, e, f].)
  u.row0[0] = static_cast<float>(gradientFromPath.data[0]);
  u.row0[1] = static_cast<float>(gradientFromPath.data[2]);
  u.row0[2] = static_cast<float>(gradientFromPath.data[4]);
  u.row0[3] = 0.0f;
  u.row1[0] = static_cast<float>(gradientFromPath.data[1]);
  u.row1[1] = static_cast<float>(gradientFromPath.data[3]);
  u.row1[2] = static_cast<float>(gradientFromPath.data[5]);
  u.row1[3] = 0.0f;

  // Upload stops in STRAIGHT (unpremultiplied) alpha. The shader's
  // `sample_stops` linearly interpolates between these values and then the
  // fragment stage premultiplies at output before the premultiplied-alpha
  // blend pipeline composites onto the framebuffer. This matches tiny-skia /
  // Skia gradient behavior - e.g. `a-stop-opacity-001` transitions from
  // white to black@0.2 and expects straight-space interpolation, not
  // premultiplied-space mix. A gradient with more stops than the uniform
  // carries inline leaves its stop arrays zero, and the shader reads every
  // stop from the ramp instead.
  if (stops.size() > kMaxGradientStops) {
    u.stopCount = static_cast<uint32_t>(stops.size());
    rampStops = stops;
    return;
  }
  const auto stopCount = static_cast<uint32_t>(stops.size());
  u.stopCount = stopCount;
  for (uint32_t i = 0; i < stopCount; ++i) {
    const StopT& s = stops[i];
    u.stopColors[i * 4 + 0] = s.rgba[0];
    u.stopColors[i * 4 + 1] = s.rgba[1];
    u.stopColors[i * 4 + 2] = s.rgba[2];
    u.stopColors[i * 4 + 3] = s.rgba[3];
    // Packed 4-per-vec4: stop i lives in stopOffsets[i/4].(x|y|z|w).
    u.stopOffsets[i] = s.offset;
  }
}

}  // namespace

void GeoEncoder::Impl::buildLinearGradientUniforms(GradientUniforms& u,
                                                   const LinearGradientParams& params,
                                                   FillRule rule) {
  buildMvp(u.mvp);
  writePixelMapping(u, transform);
  u.viewport[0] = static_cast<float>(targetWidth);
  u.viewport[1] = static_cast<float>(targetHeight);
  populateSharedGradientUniforms<LinearGradientParams::Stop>(
      u, params.gradientFromPath, params.spreadMode, params.stops, rule, rampStops);
  u.gradientKind = kGradientKindLinear;
  writeFractionalClip(u);
  writeClipPolygonUniforms(u.hasClipPolygon, u.clipPolygonPlanes);
  u.hasClipMask = activeClipMaskView != nullptr ? 1u : 0u;
  u.antialias = antialias ? 1u : 0u;
  u.startGrad[0] = static_cast<float>(params.startGrad.x);
  u.startGrad[1] = static_cast<float>(params.startGrad.y);
  u.endGrad[0] = static_cast<float>(params.endGrad.x);
  u.endGrad[1] = static_cast<float>(params.endGrad.y);
}

void GeoEncoder::Impl::buildRadialGradientUniforms(GradientUniforms& u,
                                                   const RadialGradientParams& params,
                                                   FillRule rule) {
  buildMvp(u.mvp);
  writePixelMapping(u, transform);
  u.viewport[0] = static_cast<float>(targetWidth);
  u.viewport[1] = static_cast<float>(targetHeight);
  populateSharedGradientUniforms<RadialGradientParams::Stop>(
      u, params.gradientFromPath, params.spreadMode, params.stops, rule, rampStops);
  u.gradientKind = kGradientKindRadial;
  writeFractionalClip(u);
  writeClipPolygonUniforms(u.hasClipPolygon, u.clipPolygonPlanes);
  u.hasClipMask = activeClipMaskView != nullptr ? 1u : 0u;
  u.antialias = antialias ? 1u : 0u;
  u.radialCenter[0] = static_cast<float>(params.center.x);
  u.radialCenter[1] = static_cast<float>(params.center.y);
  u.radialFocal[0] = static_cast<float>(params.focalCenter.x);
  u.radialFocal[1] = static_cast<float>(params.focalCenter.y);
  u.radialRadius = static_cast<float>(params.radius);
  u.radialFocalRadius = static_cast<float>(params.focalRadius);
}

void GeoEncoder::Impl::submitGradientArenaFallback(GradientUniforms& u,
                                                   const EncodedPath& encoded) {
  if (!ensurePassOpen()) {
    return;
  }
  bindGradientPipeline();
  submitGradientDraw(u, encoded);
}

void GeoEncoder::Impl::uploadResidentGradientGeometry(GeodeResidentGradientSlot& slot,
                                                      const EncodedPath& encoded) {
  // Same lifetime discipline as `uploadResidentGeometry`: release old
  // handles (never `destroy()`) so any earlier draw in the open encoder
  // keeps its resources alive through submission.
  slot.reset();

  const uint64_t bandsBytes = encoded.bands.size() * sizeof(EncodedPath::Band);
  const uint64_t curvesBytes = encoded.curves.size() * 6u * sizeof(float);
  const uint64_t hRefsBytes = encoded.curveIndices.size() * sizeof(uint32_t);
  const uint64_t vBandsBytes = encoded.vBands.size() * sizeof(EncodedPath::Band);
  const uint64_t vCurvesBytes = encoded.vCurves.size() * 6u * sizeof(float);
  const uint64_t vRefsBytes = encoded.vCurveIndices.size() * sizeof(uint32_t);
  const uint64_t hGridBytes = encoded.hBandGrid.size() * sizeof(uint32_t);
  const uint64_t vGridBytes = encoded.vBandGrid.size() * sizeof(uint32_t);

  uint64_t cursor = 0;
  auto place = [&](GeodeResidentGradientSlot::Region& r, uint64_t bytes, uint64_t alignment,
                   bool storageDummy) {
    cursor = alignUp(cursor, alignment);
    r.offset = cursor;
    r.size = (storageDummy && bytes == 0) ? kStorageDummyBytes : roundUp4(bytes);
    cursor += r.size;
  };
  // The gradient pipeline binds every class separately, so this layout only
  // has to keep each region at its binding's required alignment. It mirrors
  // the fill slot's order so both read the same way.
  place(slot.bands, bandsBytes, kStorageOffsetAlignment, /*storageDummy=*/true);
  place(slot.curves, curvesBytes, kStorageOffsetAlignment, /*storageDummy=*/true);
  place(slot.vBands, vBandsBytes, kStorageOffsetAlignment, /*storageDummy=*/true);
  place(slot.vCurves, vCurvesBytes, kStorageOffsetAlignment, /*storageDummy=*/true);
  place(slot.hGrid, hGridBytes, kStorageOffsetAlignment, /*storageDummy=*/true);
  place(slot.vGrid, vGridBytes, kStorageOffsetAlignment, /*storageDummy=*/true);
  place(slot.hRefs, hRefsBytes, kStorageOffsetAlignment, /*storageDummy=*/true);
  place(slot.vRefs, vRefsBytes, kStorageOffsetAlignment, /*storageDummy=*/true);
  place(slot.uniform, sizeof(GradientUniforms), kUniformOffsetAlignment, /*storageDummy=*/false);

  // Same no-hole rounding as `uploadResidentGeometry`: gradient slots share
  // the chunk with fill slots, so a gap here is a hole in the same chunk.
  const uint64_t totalSize = alignUp(cursor, kStorageOffsetAlignment);

  // Suballocate from the document's resident slab (same contract as
  // `uploadResidentGeometry`).
  GeodeResidentSlab::Allocation alloc;
  if (slot.slab == nullptr || slot.slab->owningDeviceId() != device->deviceId() ||
      !slot.slab->allocate(*device, totalSize, kStorageOffsetAlignment, alloc)) {
    return;
  }
  slot.buffer = alloc.buffer;
  slot.bufferId = alloc.bufferId;
  slot.allocationOffset = alloc.offset;
  slot.allocationSize = alloc.size;

  std::vector<uint8_t> staging(totalSize, 0u);
  auto blit = [&](const GeodeResidentGradientSlot::Region& r, const void* data, uint64_t bytes) {
    if (bytes > 0) {
      std::memcpy(staging.data() + r.offset, data, bytes);
    }
  };
  blit(slot.bands, encoded.bands.data(), bandsBytes);
  blit(slot.curves, encoded.curves.data(), curvesBytes);
  blit(slot.hRefs, encoded.curveIndices.data(), hRefsBytes);
  blit(slot.vBands, encoded.vBands.data(), vBandsBytes);
  blit(slot.vCurves, encoded.vCurves.data(), vCurvesBytes);
  blit(slot.vRefs, encoded.vCurveIndices.data(), vRefsBytes);
  blit(slot.hGrid, encoded.hBandGrid.data(), hGridBytes);
  blit(slot.vGrid, encoded.vBandGrid.data(), vGridBytes);

  (void)gpuContext->gpuDevice->writeBuffer(slot.slab->bufferForId(slot.bufferId), alloc.offset,
                                           std::span<const uint8_t>(staging.data(), totalSize));

  // Regions become absolute buffer offsets for the bind groups.
  auto shift = [&](GeodeResidentGradientSlot::Region& r) {
    if (r.size != 0) {
      r.offset += alloc.offset;
    }
  };
  shift(slot.bands);
  shift(slot.curves);
  shift(slot.hRefs);
  shift(slot.vBands);
  shift(slot.vCurves);
  shift(slot.vRefs);
  shift(slot.hGrid);
  shift(slot.vGrid);
  shift(slot.uniform);

  slot.vertexCount = encoded.boundingDrawVertexCount();
  slot.resident = true;
  slot.lastUniform.clear();  // Force the first uniform write below.
  slot.owningDeviceId = device->deviceId();
}

gpu::Result<gpu::BindGroup> GeoEncoder::Impl::createResidentGradientBindGroup(
    GeodeResidentGradientSlot& slot, const gpu::TextureView& stopRamp) {
  const gpu::BufferRef buf = slot.buffer;

  // The group binds the clip mask the slot's groups were built for: the active path-clip mask, or
  // the identity coverage dummy without one (see `residentGradientBindGroup`).
  const auto region = [&buf](uint32_t binding, const GeodeResidentGradientSlot::Region& r) {
    return gpu::BindGroupEntry{binding, gpu::BufferBinding{buf, r.offset, r.size}};
  };
  return gpuContext->gpuDevice->createBindGroup(gpu::BindGroupDescriptor{
      "GeodeResidentGradientBindGroup",
      gradientPipeline->bindGroupLayout(),
      {region(GradientBinding("uniforms"), slot.uniform),
       region(GradientBinding("bands"), slot.bands),
       region(GradientBinding("curveData"), slot.curves),
       gpu::BindGroupEntry{GradientBinding("clipMaskTexture"),
                           gpu::TextureViewBinding{slot.boundClipMaskView}},
       region(GradientBinding("vBands"), slot.vBands),
       region(GradientBinding("vCurveData"), slot.vCurves),
       region(GradientBinding("hBandGrid"), slot.hGrid),
       region(GradientBinding("vBandGrid"), slot.vGrid),
       region(GradientBinding("hCurveIndices"), slot.hRefs),
       region(GradientBinding("vCurveIndices"), slot.vRefs),
       gpu::BindGroupEntry{GradientBinding("stopRamp"), gpu::TextureViewBinding{stopRamp}}}});
}

const gpu::BindGroup* GeoEncoder::Impl::residentGradientBindGroup(GeodeResidentGradientSlot& slot,
                                                                  const GradientUniforms& u) {
  matchGradientBindGroupsToClipMask(slot);
  if (u.stopCount <= kMaxGradientStops) {
    // A gradient that no longer needs a ramp lets go of the one it held.
    if (slot.ramp != nullptr) {
      slot.replaceRamp(nullptr, gpu::BindGroup());
    }
    if (!slot.bindGroup.isValid()) {
      buildResidentGradientBindGroup(slot);
    }
    return &slot.bindGroup;
  }
  // A gradient with more stops than the uniform carries binds its stop ramp through a second
  // cached group, made again only when the ramp or the slot's geometry changes.
  std::shared_ptr<const GeodeGradientRamp> ramp = acquireGradientRamp(slot.ramp);
  if (ramp == nullptr) {
    return nullptr;
  }
  if (ramp == slot.ramp && slot.rampBindGroup.isValid()) {
    return &slot.rampBindGroup;
  }
  // Keeping the ramp is charged to the document's resident limit. Past it the slot keeps no ramp
  // and this draw binds this frame's, so the gradient still draws, uploading its ramp every frame.
  const bool retained = chargeRetainedRamp(slot, *ramp);
  if (!retained) {
    slot.replaceRamp(nullptr, gpu::BindGroup());
  }
  gpu::Result<gpu::BindGroup> created = createResidentGradientBindGroup(slot, ramp->view);
  if (created.hasError()) {
    return nullptr;
  }
  if (!retained) {
    return &transientResources.retain(std::move(created).result());
  }
  slot.replaceRamp(std::move(ramp), std::move(created).result());
  return &slot.rampBindGroup;
}

void GeoEncoder::Impl::matchGradientBindGroupsToClipMask(GeodeResidentGradientSlot& slot) {
  // Both cached groups bind the clip mask they were built for. A draw under a different clip mask
  // (or none, after one) drops them, and they are made again for its mask.
  const gpu::TextureViewRef clipMaskView = currentClipMaskView();
  if (SameView(slot.boundClipMaskView, clipMaskView)) {
    return;
  }
  device->deferDestroy(std::move(slot.bindGroup));
  slot.bindGroup = gpu::BindGroup();
  if (slot.rampBindGroup.isValid()) {
    // Keep the ramp itself; only the group binding it with the old mask goes.
    slot.replaceRamp(slot.ramp, gpu::BindGroup());
  }
  slot.boundClipMaskView = clipMaskView;
}

bool GeoEncoder::Impl::chargeRetainedRamp(GeodeResidentGradientSlot& slot,
                                          const GeodeGradientRamp& ramp) {
  if (ramp.chargedBudget != nullptr) {
    return true;  // Another slot already keeps it; one charge covers every holder.
  }
  std::shared_ptr<GeodeDocumentGeometryBudget> budget =
      slot.slab != nullptr ? slot.slab->documentBudget() : nullptr;
  if (budget == nullptr) {
    return true;  // A slab without a document budget keeps its residence unaccounted.
  }
  const uint64_t bytes = ramp.retainedBytes();
  if (!budget->reserveRampBytes(bytes)) {
    return false;
  }
  ramp.chargedBudget = std::move(budget);
  ramp.chargedBytes = bytes;
  return true;
}

void GeoEncoder::Impl::buildResidentGradientBindGroup(GeodeResidentGradientSlot& slot) {
  // The cached group serves gradients whose stops fit the uniform, so it binds the placeholder
  // ramp.
  gpu::Result<gpu::BindGroup> created =
      createResidentGradientBindGroup(slot, *gpuContext->dummyClipMaskTextureView);
  if (created.hasError()) {
    return;
  }
  // The group this replaces may still be named by draws recorded earlier in the frame that have
  // not reached the backend yet, so let the frame-boundary destroy pass reclaim it.
  device->deferDestroy(std::move(slot.bindGroup));
  slot.bindGroup = std::move(created).result();
}

bool GeoEncoder::Impl::submitResidentGradientDraw(GeodeResidentGradientSlot& slot,
                                                  const EncodedPath& encoded, GradientUniforms& u) {
  // The grid parameters and the bounding polygon are derived from the
  // encode, not the paint; fill them exactly like the arena path so a
  // draw that flips between the two stays byte-identical.
  u.gridYBase = encoded.yBase;
  u.gridHStride = encoded.hStride;
  u.gridHBandCount = encoded.hBandCount;
  u.gridXBase = encoded.xBase;
  u.gridVStride = encoded.vStride;
  u.gridVBandCount = encoded.vBandCount;
  writeBoundingPolygonUniforms(u, encoded);

  if (!ensurePassOpen()) {
    return false;
  }
  bindGradientPipeline();

  // Same residence / invalidation guards as `submitResidentFillDraw`.
  const uint64_t fingerprint = residentFingerprint(encoded);
  const bool needUpload = !slot.resident || !slot.buffer.isValid() || slot.encodedKey != &encoded ||
                          slot.encodedFingerprint != fingerprint ||
                          slot.owningDeviceId != device->deviceId();
  if (needUpload) {
    uploadResidentGradientGeometry(slot, encoded);
    slot.encodedKey = &encoded;
    slot.encodedFingerprint = fingerprint;
  }

  // Upload failure: report it so the caller routes the draw through the
  // per-frame arena path.
  if (!slot.resident || !slot.buffer.isValid()) {
    return false;
  }

  publishGradientUniform(slot, u);

  const gpu::BindGroup* bindGroup = residentGradientBindGroup(slot, u);
  if (bindGroup == nullptr) {
    return false;
  }

  recordGeometryDebugDraw(encoded);
  (void)pass->setBindGroup(0, *bindGroup);
  (void)pass->draw(slot.vertexCount, 1, 0, 0);
  return true;
}

void GeoEncoder::Impl::publishGradientUniform(GeodeResidentGradientSlot& slot,
                                              const GradientUniforms& u) {
  const auto* uBytes = reinterpret_cast<const uint8_t*>(&u);
  if (slot.lastUniform.size() == sizeof(GradientUniforms) &&
      std::memcmp(slot.lastUniform.data(), uBytes, sizeof(GradientUniforms)) == 0) {
    return;
  }
  (void)gpuContext->gpuDevice->writeBuffer(
      slot.slab->bufferForId(slot.bufferId), slot.uniform.offset,
      std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&u), sizeof(GradientUniforms)));
  if (slot.reserveUniformMirror(sizeof(GradientUniforms))) {
    slot.lastUniform.assign(uBytes, uBytes + sizeof(GradientUniforms));
  }
}

void GeoEncoder::fillPathLinearGradient(const Path& path, const LinearGradientParams& params,
                                        FillRule rule, const EncodedPath* precomputedEncoded,
                                        GradientRampCache* rampCache) {
  if (!drawableStopCount(params.stops.size())) {
    return;
  }

  // 1. CPU encode the path into Slug band data (same as fillPath) -
  // unless the path-encode cache already has a precomputed encode.
  EncodedPath ownedEncoded;
  const EncodedPath* encodedPtr =
      impl_->resolveEncodedPath(&path, rule, precomputedEncoded, ownedEncoded);
  if (encodedPtr == nullptr) {
    return;
  }
  const EncodedPath& encoded = *encodedPtr;
  if (!impl_->admitGeometry(encoded, 1u) || encoded.empty()) {
    return;
  }

  GradientUniforms u = {};
  impl_->buildLinearGradientUniforms(u, params, rule);
  impl_->drawRampCache = rampCache;
  impl_->submitGradientArenaFallback(u, encoded);
  impl_->drawRampCache = nullptr;
}

void GeoEncoder::fillPathRadialGradient(const Path& path, const RadialGradientParams& params,
                                        FillRule rule, const EncodedPath* precomputedEncoded,
                                        GradientRampCache* rampCache) {
  if (!drawableStopCount(params.stops.size())) {
    return;
  }
  // Degenerate radius: nothing to draw meaningfully - match tiny-skia's
  // early return. A radius of zero collapses the quadratic, and the caller
  // should have dropped the draw anyway.
  if (params.radius <= 0.0) {
    return;
  }

  EncodedPath ownedEncoded;
  const EncodedPath* encodedPtr =
      impl_->resolveEncodedPath(&path, rule, precomputedEncoded, ownedEncoded);
  if (encodedPtr == nullptr) {
    return;
  }
  const EncodedPath& encoded = *encodedPtr;
  if (!impl_->admitGeometry(encoded, 1u) || encoded.empty()) {
    return;
  }

  GradientUniforms u = {};
  impl_->buildRadialGradientUniforms(u, params, rule);
  impl_->drawRampCache = rampCache;
  impl_->submitGradientArenaFallback(u, encoded);
  impl_->drawRampCache = nullptr;
}

void GeoEncoder::fillPathLinearGradientResident(GeodeResidentGradientSlot& slot,
                                                const EncodedPath& encoded,
                                                const LinearGradientParams& params, FillRule rule,
                                                uint64_t frameId) {
  if (!drawableStopCount(params.stops.size()) || !impl_->admitReadyGeometry(encoded, 1u)) {
    return;
  }

  GradientUniforms u = {};
  impl_->buildLinearGradientUniforms(u, params, rule);

  // An open mask pass takes the per-frame arena path, as does a slot whose
  // single uniform an open frame already drew with (the stamp claim covers a
  // same-frame repeat and an offscreen pass drawing while an outer frame on
  // this device has recorded against the slot), mirroring `fillPathResident`.
  // A draw under a path clip mask or a clip polygon stays resident: the
  // uniform carries both, and the bind group binds the mask's view.
  if (impl_->maskPassOpen ||
      ((slot.owningDeviceId == impl_->device->deviceId() || slot.owningDeviceId == 0) &&
       impl_->device->frameStampClaimed(slot.lastResidentFrame))) {
    impl_->submitGradientArenaFallback(u, encoded);
    return;
  }
  slot.lastResidentFrame = frameId;
  if (!impl_->submitResidentGradientDraw(slot, encoded, u)) {
    impl_->submitGradientArenaFallback(u, encoded);
  }
}

void GeoEncoder::fillPathRadialGradientResident(GeodeResidentGradientSlot& slot,
                                                const EncodedPath& encoded,
                                                const RadialGradientParams& params, FillRule rule,
                                                uint64_t frameId) {
  if (!impl_->admitResidentRadialGeometry(encoded, params)) {
    return;
  }

  GradientUniforms u = {};
  impl_->buildRadialGradientUniforms(u, params, rule);

  if (impl_->maskPassOpen ||
      ((slot.owningDeviceId == impl_->device->deviceId() || slot.owningDeviceId == 0) &&
       impl_->device->frameStampClaimed(slot.lastResidentFrame))) {
    impl_->submitGradientArenaFallback(u, encoded);
    return;
  }
  slot.lastResidentFrame = frameId;
  if (!impl_->submitResidentGradientDraw(slot, encoded, u)) {
    impl_->submitGradientArenaFallback(u, encoded);
  }
}

void GeoEncoder::blitFullTarget(const gpu::Texture& src, double opacity,
                                GeodeTextureEncoder::RetainedQuadBinding* retained,
                                ClipEdges clipEdges) {
  if (!src.isValid()) {
    return;
  }
  if (!impl_->ensurePassOpen()) {
    return;
  }
  impl_->bindImagePipeline();

  // Identity MVP: map target-pixel coords (0..W, 0..H) directly to clip
  // space (-1..+1 with Y flipped). This is the same math
  // `Impl::buildMvp` does with `transform == identity`.
  const double sx = 2.0 / static_cast<double>(impl_->targetWidth);
  const double sy = -2.0 / static_cast<double>(impl_->targetHeight);
  float mvp[16] = {0};
  mvp[0] = static_cast<float>(sx);
  mvp[5] = static_cast<float>(sy);
  mvp[10] = 1.0f;
  mvp[12] = -1.0f;
  mvp[13] = 1.0f;
  mvp[15] = 1.0f;

  GeodeTextureEncoder::QuadParams qp;
  qp.destRect = Box2d(Vector2d(0.0, 0.0), Vector2d(static_cast<double>(impl_->targetWidth),
                                                   static_cast<double>(impl_->targetHeight)));
  qp.srcRect = Box2d({0.0, 0.0}, {1.0, 1.0});
  qp.opacity = opacity;
  qp.filter = GeodeTextureEncoder::Filter::Linear;
  // Layer textures are offscreen render targets produced by the Geode
  // premultiplied source-over pipeline, so their storage is already in
  // premultiplied-alpha form. The shader needs to skip its default
  // straight→premult conversion, otherwise nested `pushIsolatedLayer`
  // calls double-darken the RGB channel (e.g.
  // structure/use/opacity-inheritance where a use opacity=0.5 wraps a
  // rect opacity=0.5 and should composite to 0.25).
  qp.sourceIsPremultiplied = true;
  qp.clipMaskView = impl_->activeClipMaskView;
  if (clipEdges == ClipEdges::Cover) {
    qp.fractionalClip = impl_->fractionalClip;
  }

  impl_->drawRetainableQuad(src, mvp, qp, retained);
}

void GeoEncoder::blitFullTargetMasked(const gpu::Texture& content, const gpu::Texture& mask,
                                      svg::MaskType maskType,
                                      const std::optional<Box2d>& maskBounds,
                                      svg::ColorInterpolation colorInterpolation,
                                      GeodeTextureEncoder::RetainedQuadBinding* retained) {
  if (!content.isValid() || !mask.isValid()) {
    return;
  }
  if (!impl_->ensurePassOpen()) {
    return;
  }
  impl_->bindImagePipeline();

  // Identity MVP for target-pixel → clip space, same as blitFullTarget.
  const double sx = 2.0 / static_cast<double>(impl_->targetWidth);
  const double sy = -2.0 / static_cast<double>(impl_->targetHeight);
  float mvp[16] = {0};
  mvp[0] = static_cast<float>(sx);
  mvp[5] = static_cast<float>(sy);
  mvp[10] = 1.0f;
  mvp[12] = -1.0f;
  mvp[13] = 1.0f;
  mvp[15] = 1.0f;

  GeodeTextureEncoder::QuadParams qp;
  qp.destRect = Box2d(Vector2d(0.0, 0.0), Vector2d(static_cast<double>(impl_->targetWidth),
                                                   static_cast<double>(impl_->targetHeight)));
  qp.srcRect = Box2d({0.0, 0.0}, {1.0, 1.0});
  qp.opacity = 1.0;
  qp.filter = GeodeTextureEncoder::Filter::Linear;
  // Both content and mask are offscreen render targets produced by
  // Geode's premultiplied source-over pipeline, so they're already
  // in premultiplied alpha.
  qp.sourceIsPremultiplied = true;
  qp.maskTexture = &mask;
  qp.maskMode = maskType == svg::MaskType::Alpha                           ? 2u
                : colorInterpolation == svg::ColorInterpolation::LinearRGB ? 3u
                                                                           : 1u;
  qp.clipMaskView = impl_->activeClipMaskView;
  qp.fractionalClip = impl_->fractionalClip;
  qp.hasClipPolygon = impl_->clipPolygonActive;
  if (impl_->clipPolygonActive) {
    std::copy(impl_->clipPolygonPlanes, impl_->clipPolygonPlanes + 16,
              qp.clipPolygonPlanes.begin());
  }
  if (maskBounds.has_value()) {
    qp.applyMaskBounds = true;
    qp.maskBounds = *maskBounds;
  }

  impl_->drawRetainableQuad(content, mvp, qp, retained);
}

void GeoEncoder::blitFullTargetBlended(const gpu::Texture& layer, const gpu::Texture& dstSnapshot,
                                       uint32_t blendMode, double opacity,
                                       GeodeTextureEncoder::RetainedQuadBinding* retained) {
  if (!layer.isValid() || !dstSnapshot.isValid() || blendMode == 0u) {
    return;
  }
  if (!impl_->ensurePassOpen()) {
    return;
  }
  impl_->bindImagePipeline(/*includesBackdrop=*/true);

  // Identity MVP for target-pixel → clip space, same as blitFullTarget.
  const double sx = 2.0 / static_cast<double>(impl_->targetWidth);
  const double sy = -2.0 / static_cast<double>(impl_->targetHeight);
  float mvp[16] = {0};
  mvp[0] = static_cast<float>(sx);
  mvp[5] = static_cast<float>(sy);
  mvp[10] = 1.0f;
  mvp[12] = -1.0f;
  mvp[13] = 1.0f;
  mvp[15] = 1.0f;

  GeodeTextureEncoder::QuadParams qp;
  qp.destRect = Box2d(Vector2d(0.0, 0.0), Vector2d(static_cast<double>(impl_->targetWidth),
                                                   static_cast<double>(impl_->targetHeight)));
  qp.srcRect = Box2d({0.0, 0.0}, {1.0, 1.0});
  // Per W3C Compositing 1, group opacity scales the SOURCE colour
  // BEFORE the blend formula: `Cs_effective = Cs * groupOpacity` and
  // `αs_effective = αs * groupOpacity`. The shader's leading
  // multiply `color = sampled * uniforms.opacity` does exactly this
  // to the premultiplied layer texel before calling
  // `composite_with_blend`, so forwarding `opacity` here is enough.
  qp.opacity = opacity;
  qp.filter = GeodeTextureEncoder::Filter::Linear;
  // Both layer and dst_snapshot are offscreen render targets already
  // stored in premultiplied alpha.
  qp.sourceIsPremultiplied = true;
  qp.blendMode = blendMode;
  qp.dstSnapshotTexture = &dstSnapshot;
  qp.clipMaskView = impl_->activeClipMaskView;

  impl_->drawRetainableQuad(layer, mvp, qp, retained);
}

namespace {

/// Returns whether an image draw has a valid destination and upload-safe RGBA payload.
bool IsValidImageDraw(const svg::ImageResource& image, const Box2d& destRect,
                      const GeodeDevice& device) {
  if (image.data.empty() || image.width <= 0 || image.height <= 0) {
    return false;
  }
  if (destRect.isEmpty()) {
    return false;
  }

  const uint32_t maxTextureDimension = device.maxTextureDimension2D();
  if (static_cast<uint32_t>(image.width) > maxTextureDimension ||
      static_cast<uint32_t>(image.height) > maxTextureDimension) {
    return false;
  }

  return svg::HasExactRgbaPayload(image.data, image.width, image.height);
}

/// Maps a resampling kernel to the Geode sampler policy.
GeodeTextureEncoder::Filter ImageFilter(svg::ImageSamplingKernel kernel) {
  switch (kernel) {
    case svg::ImageSamplingKernel::Nearest: return GeodeTextureEncoder::Filter::Nearest;
    case svg::ImageSamplingKernel::PixelatedSmooth: return GeodeTextureEncoder::Filter::Pixelated;
    case svg::ImageSamplingKernel::Bilinear: return GeodeTextureEncoder::Filter::Linear;
    case svg::ImageSamplingKernel::MitchellCubic: return GeodeTextureEncoder::Filter::Cubic;
  }

  return GeodeTextureEncoder::Filter::Linear;
}

/// Computes four inward-facing normalized half-planes `(nx, ny, c, 0)` for a 4-vertex convex
/// polygon in viewport-pixel space.
void ComputeClipPolygonPlanes(const Vector2d corners[4], float outPlanes[16]) {
  double signedArea = 0.0;
  for (size_t i = 0; i < 4; ++i) {
    const Vector2d& p0 = corners[i];
    const Vector2d& p1 = corners[(i + 1) % 4];
    signedArea += (p0.x * p1.y) - (p1.x * p0.y);
  }
  const double windingSign = signedArea >= 0.0 ? 1.0 : -1.0;

  for (size_t i = 0; i < 4; ++i) {
    const Vector2d& p0 = corners[i];
    const Vector2d& p1 = corners[(i + 1) % 4];
    const double dx = p1.x - p0.x;
    const double dy = p1.y - p0.y;
    double nx = -dy * windingSign;
    double ny = dx * windingSign;
    const double len = std::sqrt(nx * nx + ny * ny);
    if (len > 1e-12) {
      nx /= len;
      ny /= len;
    }
    const double c = -(nx * p0.x + ny * p0.y);
    outPlanes[i * 4 + 0] = static_cast<float>(nx);
    outPlanes[i * 4 + 1] = static_cast<float>(ny);
    outPlanes[i * 4 + 2] = static_cast<float>(c);
    outPlanes[i * 4 + 3] = 0.0f;
  }
}

/// Returns true when \p transform maps axis-aligned rectangles to axis-aligned rectangles.
bool IsAxisAlignedTransform(const Transform2d& transform) {
  constexpr double kAxisAlignedEps = 1e-9;
  const double a = transform.data[0];
  const double b = transform.data[1];
  const double c = transform.data[2];
  const double d = transform.data[3];
  return (std::abs(b) < kAxisAlignedEps && std::abs(c) < kAxisAlignedEps) ||
         (std::abs(a) < kAxisAlignedEps && std::abs(d) < kAxisAlignedEps);
}

/// Returns true when all four edges of \p rect lie on whole device pixels.
bool HasWholePixelEdges(const Box2d& rect) {
  return std::trunc(rect.topLeft.x) == rect.topLeft.x &&
         std::trunc(rect.topLeft.y) == rect.topLeft.y &&
         std::trunc(rect.bottomRight.x) == rect.bottomRight.x &&
         std::trunc(rect.bottomRight.y) == rect.bottomRight.y;
}

/// Configures quad dilation and edge-coverage clip bounds for an image draw so fractional or
/// turned edges cover boundary pixels once without altering whole-pixel draws.
void ApplyImageEdgeCoverage(GeodeTextureEncoder::QuadParams& params, const Box2d& destRect,
                            const Transform2d& deviceFromLocalTransform,
                            const std::optional<Box2d>& fractionalClip, bool clipPolygonActive) {
  if (!IsAxisAlignedTransform(deviceFromLocalTransform)) {
    params.dilateQuad = true;
    if (!clipPolygonActive) {
      const Vector2d corners[4] = {
          deviceFromLocalTransform.transformPosition(
              Vector2d(destRect.topLeft.x, destRect.topLeft.y)),
          deviceFromLocalTransform.transformPosition(
              Vector2d(destRect.bottomRight.x, destRect.topLeft.y)),
          deviceFromLocalTransform.transformPosition(
              Vector2d(destRect.bottomRight.x, destRect.bottomRight.y)),
          deviceFromLocalTransform.transformPosition(
              Vector2d(destRect.topLeft.x, destRect.bottomRight.y)),
      };
      ComputeClipPolygonPlanes(corners, params.clipPolygonPlanes.data());
      params.hasClipPolygon = true;
    }
    return;
  }

  Box2d effectiveClip = deviceFromLocalTransform.transformBox(destRect);
  if (fractionalClip.has_value()) {
    const double x0 = std::max(effectiveClip.topLeft.x, fractionalClip->topLeft.x);
    const double y0 = std::max(effectiveClip.topLeft.y, fractionalClip->topLeft.y);
    const double x1 = std::min(effectiveClip.bottomRight.x, fractionalClip->bottomRight.x);
    const double y1 = std::min(effectiveClip.bottomRight.y, fractionalClip->bottomRight.y);
    effectiveClip = Box2d(Vector2d(x0, y0), Vector2d(std::max(x0, x1), std::max(y0, y1)));
  }
  if (!HasWholePixelEdges(effectiveClip)) {
    params.fractionalClip = effectiveClip;
    params.dilateQuad = true;
  } else if (clipPolygonActive) {
    params.dilateQuad = true;
  }
}

/// Builds textured-quad parameters for an uploaded image draw.
GeodeTextureEncoder::QuadParams MakeImageQuadParams(
    const Vector2i& imageSize, const Box2d& destRect, double opacity,
    svg::ImageRendering imageRendering, const Transform2d& deviceFromLocalTransform,
    const gpu::TextureView* clipMaskView, const std::optional<Box2d>& fractionalClip,
    bool clipPolygonActive, const float clipPolygonPlanes[16]) {
  GeodeTextureEncoder::QuadParams params;
  params.destRect = destRect;
  params.srcRect = Box2d({0.0, 0.0}, {1.0, 1.0});
  params.targetFromLocal = deviceFromLocalTransform;
  params.opacity = opacity;
  params.sourceIsPremultiplied = true;

  const Transform2d deviceFromImage =
      Transform2d::Scale(destRect.width() / static_cast<double>(imageSize.x),
                         destRect.height() / static_cast<double>(imageSize.y)) *
      Transform2d::Translate(destRect.topLeft) * deviceFromLocalTransform;
  params.filter = ImageFilter(svg::ImageSamplingKernelFor(imageRendering, deviceFromImage));
  params.pixelatedScaleX = deviceFromImage.transformVector(Vector2d(1.0, 0.0)).length();
  params.pixelatedScaleY = deviceFromImage.transformVector(Vector2d(0.0, 1.0)).length();
  params.clipMaskView = clipMaskView;
  params.fractionalClip = fractionalClip;
  params.hasClipPolygon = clipPolygonActive;
  if (clipPolygonActive) {
    std::copy(clipPolygonPlanes, clipPolygonPlanes + 16, params.clipPolygonPlanes.begin());
  }
  ApplyImageEdgeCoverage(params, destRect, deviceFromLocalTransform, fractionalClip,
                         clipPolygonActive);
  return params;
}

}  // namespace

void GeoEncoder::drawImage(const svg::ImageResource& image, const Box2d& destRect, double opacity,
                           svg::ImageRendering imageRendering) {
  if (!IsValidImageDraw(image, destRect, *impl_->device)) {
    return;
  }

  // Interpolation happens in premultiplied space so transparent colored texels cannot fringe.
  drawPremultipliedImage(
      svg::ImageResource{svg::PremultiplyRgba(image.data), image.width, image.height}, destRect,
      opacity, imageRendering);
}

void GeoEncoder::drawPremultipliedImage(const svg::ImageResource& image, const Box2d& destRect,
                                        double opacity, svg::ImageRendering imageRendering) {
  if (!IsValidImageDraw(image, destRect, *impl_->device)) {
    return;
  }

  if (!impl_->ensurePassOpen()) {
    return;
  }

  const gpu::Texture& texture =
      impl_->transientResources.retain(GeodeTextureEncoder::uploadRgba8Texture(
          *impl_->gpuContext, image.data.data(), static_cast<uint32_t>(image.width),
          static_cast<uint32_t>(image.height)));
  drawImageTexture(texture, Vector2i(image.width, image.height), destRect, opacity, imageRendering);
}

bool GeoEncoder::acceptsImage(const svg::ImageResource& image, const Box2d& destRect) const {
  return IsValidImageDraw(image, destRect, *impl_->device);
}

gpu::Texture GeoEncoder::uploadImageTexture(const svg::ImageResource& image) {
  if (!IsValidImageDraw(image, Box2d({0.0, 0.0}, {1.0, 1.0}), *impl_->device)) {
    return gpu::Texture();
  }
  // Interpolation happens in premultiplied space so transparent colored texels cannot fringe.
  const std::vector<uint8_t> premultiplied = svg::PremultiplyRgba(image.data);
  return GeodeTextureEncoder::uploadRgba8Texture(*impl_->gpuContext, premultiplied.data(),
                                                 static_cast<uint32_t>(image.width),
                                                 static_cast<uint32_t>(image.height));
}

void GeoEncoder::drawImageTexture(const gpu::Texture& texture, const Vector2i& imageSize,
                                  const Box2d& destRect, double opacity,
                                  svg::ImageRendering imageRendering,
                                  GeodeTextureEncoder::RetainedQuadBinding* retained) {
  if (!texture.isValid() || imageSize.x <= 0 || imageSize.y <= 0 || destRect.isEmpty()) {
    return;
  }
  if (!impl_->ensurePassOpen()) {
    return;
  }
  impl_->bindImagePipeline();

  // Build the same MVP the Slug-fill path uses, so the image's local-space
  // destination rectangle lands in the correct spot after the current
  // transform.
  float mvp[16];
  impl_->buildMvp(mvp);

  const GeodeTextureEncoder::QuadParams qp = MakeImageQuadParams(
      imageSize, destRect, opacity, imageRendering, impl_->transform, impl_->activeClipMaskView,
      impl_->fractionalClip, impl_->clipPolygonActive, impl_->clipPolygonPlanes);

  impl_->drawRetainableQuad(texture, mvp, qp, retained);
}

void GeoEncoder::drawTexture(const gpu::Texture& texture, const Box2d& destRect,
                             const Box2d& sourceUv, double opacity, bool pixelated,
                             bool sourceIsPremultiplied,
                             GeodeTextureEncoder::RetainedQuadBinding* retained) {
  drawTextureWithFilter(
      texture, destRect, sourceUv, opacity,
      pixelated ? GeodeTextureEncoder::Filter::Nearest : GeodeTextureEncoder::Filter::Linear,
      sourceIsPremultiplied, Vector2i::Zero(), retained);
}

void GeoEncoder::drawTextureAnchored(const gpu::Texture& texture, const Box2d& destRect,
                                     const Box2d& sourceUv, double opacity,
                                     bool sourceIsPremultiplied, const Vector2i& anchor) {
  drawTextureWithFilter(texture, destRect, sourceUv, opacity, GeodeTextureEncoder::Filter::Anchored,
                        sourceIsPremultiplied, anchor);
}

void GeoEncoder::drawTextureWithFilter(const gpu::Texture& texture, const Box2d& destRect,
                                       const Box2d& sourceUv, double opacity,
                                       GeodeTextureEncoder::Filter filter,
                                       bool sourceIsPremultiplied, const Vector2i& anchor,
                                       GeodeTextureEncoder::RetainedQuadBinding* retained) {
  if (!texture.isValid() || destRect.isEmpty() || sourceUv.isEmpty() || opacity <= 0.0) {
    return;
  }

  if (!impl_->ensurePassOpen()) {
    return;
  }
  impl_->bindImagePipeline();

  float mvp[16];
  impl_->buildMvp(mvp);

  GeodeTextureEncoder::QuadParams qp;
  qp.destRect = destRect;
  qp.srcRect = sourceUv;
  qp.targetFromLocal = impl_->transform;
  qp.opacity = opacity;
  qp.filter = filter;
  qp.anchor = anchor;
  // Texture snapshots produced by Geode render targets store premultiplied RGBA; sampling
  // those as straight-alpha would multiply RGB by alpha a second time and visibly darken
  // translucent cached layers. Snapshots wrapping a host-uploaded CPU bitmap are
  // straight-alpha and need the shader's straight-to-premultiplied conversion instead.
  qp.sourceIsPremultiplied = sourceIsPremultiplied;
  qp.clipMaskView = impl_->activeClipMaskView;
  qp.fractionalClip = impl_->fractionalClip;
  qp.hasClipPolygon = impl_->clipPolygonActive;
  if (impl_->clipPolygonActive) {
    std::copy(impl_->clipPolygonPlanes, impl_->clipPolygonPlanes + 16,
              qp.clipPolygonPlanes.begin());
  }

  impl_->drawRetainableQuad(texture, mvp, qp, retained);
}

void GeoEncoder::finish() {
  impl_->flushArenas();
  if (impl_->passOpen) {
    (void)impl_->pass->end();
    impl_->pass = nullptr;
    impl_->passOpen = false;
  } else if (impl_->hasExplicitClear && impl_->ensurePassOpen()) {
    // No draws but a clear was requested - open and immediately close a pass
    // so the clear actually happens.
    (void)impl_->pass->end();
    impl_->pass = nullptr;
    impl_->passOpen = false;
  }

  // In shared-CommandEncoder mode, the
  // caller owns the CommandEncoder and is responsible for finishing +
  // submitting it. We only ended the open pass above.
  if (!impl_->ownsCommandEncoder) {
    return;
  }

  if (impl_->arenaWriteFailed) {
    return;
  }

  gpu::Result<gpu::CommandBuffer> commands = impl_->commandEncoder->finish();
  if (!commands.hasError()) {
    // The runtime device forwards the submit counter itself.
    (void)impl_->gpuContext->gpuDevice->submit(std::move(commands).result());
  }
  impl_->ownedCommandEncoder.reset();
  impl_->commandEncoder = nullptr;
}

}  // namespace donner::geode
