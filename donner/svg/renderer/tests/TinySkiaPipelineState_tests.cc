/// @file
/// Checks that the position of a batch in the shared state of tiny-skia's raster pipelines, and
/// each group of stage parameters, lies in one cache line wherever the caller's stack is.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>

#include "tiny_skia/Geom.h"
#include "tiny_skia/Pixmap.h"
#include "tiny_skia/pipeline/Highp.h"
#include "tiny_skia/pipeline/Lowp.h"
#include "tiny_skia/pipeline/Pipeline.h"

namespace donner::svg {
namespace {

/// Distance of the last recorded state from a 64 byte boundary.
std::uintptr_t recordedMisalignment = 0;

/// A stage that records where its state is and ends the run.
template <typename State>
void RecordMisalignment(State& state) {
  recordedMisalignment = reinterpret_cast<std::uintptr_t>(&state) % 64;
}

/// Runs \ref RecordMisalignment through the \p start function of a pipeline, with the stack moved
/// down by \p padding bytes.
template <typename State, typename Start>
[[gnu::noinline]] std::uintptr_t MisalignmentBelow(std::size_t padding, Start start) {
  // An array of a fixed size does not work here, because the compiler drops its unused part.
  volatile char* space = static_cast<volatile char*>(__builtin_alloca(padding + 16));
  space[0] = 1;
  std::array<void (*)(State&), tiny_skia::pipeline::kMaxStages> functions;
  functions.fill(&RecordMisalignment<State>);
  tiny_skia::pipeline::Context context;
  recordedMisalignment = 64;
  start(functions, context);
  return recordedMisalignment;
}

/// The misalignment at four stack positions, which are 16 bytes apart.
template <typename State, typename Start>
std::array<std::uintptr_t, 4> Misalignments(Start start) {
  return {MisalignmentBelow<State>(0, start), MisalignmentBelow<State>(16, start),
          MisalignmentBelow<State>(32, start), MisalignmentBelow<State>(48, start)};
}

// The loop over a row writes the position of each batch into the state and the first stage reads it
// back at once. Where such a write straddles two pages, every batch waits for it, and blending a
// layer takes several times as long. So the state must not depend on the caller's stack.
TEST(TinySkiaPipelineStateTest, HighpStateIsAlignedAtEveryStackPosition) {
  const auto rect = tiny_skia::ScreenIntRect::fromXYWH(0, 0, 8, 1).value();
  EXPECT_THAT(Misalignments<tiny_skia::pipeline::highp::Pipeline>(
                  [&](const auto& functions, auto& context) {
                    tiny_skia::pipeline::highp::start(
                        functions, functions, rect, tiny_skia::pipeline::AAMaskCtx{},
                        tiny_skia::pipeline::MaskCtx{}, context, tiny_skia::PixmapView{}, nullptr);
                  }),
              testing::Each(0u));
}

TEST(TinySkiaPipelineStateTest, LowpStateIsAlignedAtEveryStackPosition) {
  const auto rect = tiny_skia::ScreenIntRect::fromXYWH(0, 0, 16, 1).value();
  EXPECT_THAT(
      Misalignments<tiny_skia::pipeline::lowp::Pipeline>([&](const auto& functions, auto& context) {
        tiny_skia::pipeline::lowp::start(functions, functions, rect,
                                         tiny_skia::pipeline::AAMaskCtx{},
                                         tiny_skia::pipeline::MaskCtx{}, context, nullptr);
      }),
      testing::Each(0u));
}

/// Runs for each parameter type that the stages read for every batch or pixel.
template <typename T>
class TinySkiaPipelineDataTest : public testing::Test {};

using PipelineData = testing::Types<
    tiny_skia::PixmapView, tiny_skia::MutableSubPixmapView, tiny_skia::pipeline::AAMaskCtx,
    tiny_skia::pipeline::MaskCtx, tiny_skia::pipeline::SamplerCtx,
    tiny_skia::pipeline::UniformColorCtx, tiny_skia::pipeline::EvenlySpaced2StopGradientCtx,
    tiny_skia::pipeline::FusedLinearGradient2StopCtx,
    tiny_skia::pipeline::FusedRadialGradient2StopCtx, tiny_skia::pipeline::FusedBilinearPatternCtx,
    tiny_skia::pipeline::TwoPointConicalGradientCtx, tiny_skia::pipeline::TileCtx>;
TYPED_TEST_SUITE(TinySkiaPipelineDataTest, PipelineData);

// The stages read this data for every batch or pixel, in one load where the compiler joins the
// members. An object that is aligned to its size lies in one cache line, and so in one page.
TYPED_TEST(TinySkiaPipelineDataTest, IsAlignedToItsSize) {
  EXPECT_EQ(alignof(TypeParam), sizeof(TypeParam));
  EXPECT_THAT(sizeof(TypeParam), testing::Le(64u));
}

/// The distance of \p member from the start of \p context.
std::ptrdiff_t OffsetIn(const tiny_skia::pipeline::Context& context, const void* member) {
  return static_cast<const std::byte*>(member) - reinterpret_cast<const std::byte*>(&context);
}

TEST(TinySkiaPipelineStateTest, ContextKeepsTransformAndGradientStopsInCacheLines) {
  const tiny_skia::pipeline::Context context;
  EXPECT_THAT(alignof(tiny_skia::pipeline::Context), testing::Ge(64u));
  EXPECT_EQ(OffsetIn(context, &context.transform) % 32, 0);
  // A vector starts with its begin and end pointers.
  for (const void* stops : {static_cast<const void*>(&context.gradient.factors),
                            static_cast<const void*>(&context.gradient.biases),
                            static_cast<const void*>(&context.gradient.tValues)}) {
    EXPECT_THAT(OffsetIn(context, stops) % 64, testing::Le(48));
  }
}

}  // namespace
}  // namespace donner::svg
