#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <ostream>
#include <span>
#include <vector>

#include "tiny_skia/Geom.h"
#include "tiny_skia/Path.h"
#include "tiny_skia/PathBuilder.h"
#include "tiny_skia/scan/Hairline.h"
#include "tiny_skia/scan/HairlineAa.h"
#include "tiny_skia/scan/LinearPathAa.h"
#include "tiny_skia/scan/Path.h"
#include "tiny_skia/scan/PathAa.h"
#include "tiny_skia/scan/Scan.h"
#include "tiny_skia/tests/test_utils/GeomMatchers.h"
#include "tiny_skia/tests/test_utils/ScanMatchers.h"

namespace {

using tiny_skia::tests::matchers::ScreenIntRectEq;
using tiny_skia::tests::matchers::SpanWidthEq;
using tiny_skia::tests::matchers::SpanXYWidthEq;

struct ScanSpan {
  std::uint32_t x = 0;
  std::uint32_t y = 0;
  std::uint32_t width = 0;

  bool operator==(const ScanSpan&) const = default;
};

class RecordingBlitter final : public tiny_skia::Blitter {
 public:
  void blitH(std::uint32_t x, std::uint32_t y, tiny_skia::LengthU32 width) override {
    spans_.push_back(ScanSpan{x, y, width});
  }

  void blitRect(const tiny_skia::ScreenIntRect& rect) override { rects_.push_back(rect); }

  [[nodiscard]] const std::vector<ScanSpan>& spans() const { return spans_; }

  [[nodiscard]] const std::vector<tiny_skia::ScreenIntRect>& rects() const { return rects_; }

 private:
  std::vector<ScanSpan> spans_;
  std::vector<tiny_skia::ScreenIntRect> rects_;
};

struct ScanPathAaSpan {
  std::uint32_t x = 0;
  std::uint32_t y = 0;
  std::uint32_t width = 0;

  bool operator==(const ScanPathAaSpan&) const = default;
};

void PrintTo(const ScanPathAaSpan& span, std::ostream* os) {
  *os << "Span(x=" << span.x << ", y=" << span.y << ", width=" << span.width << ")";
}

class RecordingAntialiasBlitter final : public tiny_skia::Blitter {
 public:
  void blitH(std::uint32_t x, std::uint32_t y, tiny_skia::LengthU32 width) override {
    spans_.push_back(ScanPathAaSpan{x, y, width});
  }

  void blitRect(const tiny_skia::ScreenIntRect& rect) override {
    for (std::uint32_t y = rect.y(); y < rect.y() + rect.height(); ++y) {
      spans_.push_back(ScanPathAaSpan{rect.x(), y, rect.width()});
    }
  }

  void blitV(std::uint32_t x, std::uint32_t y, tiny_skia::LengthU32 height,
             std::uint8_t /*alpha*/) override {
    spans_.push_back(ScanPathAaSpan{x, y, height});
    if (height > 1) {
      spans_.push_back(ScanPathAaSpan{x, y + height - 1, 1});
    }
  }

  void blitAntiH(std::uint32_t x, std::uint32_t y, std::span<std::uint8_t> alpha,
                 std::span<tiny_skia::AlphaRun> runs) override {
    antiSpans_.push_back(ScanPathAaSpan{x, y, antiWidth(runs)});
  }

  void blitAntiH2(std::uint32_t x, std::uint32_t y, std::uint8_t alpha0,
                  std::uint8_t alpha1) override {
    std::array<std::uint8_t, 2> alpha{alpha0, alpha1};
    std::array<tiny_skia::AlphaRun, 3> runs{static_cast<std::uint16_t>(1),
                                            static_cast<std::uint16_t>(1), std::nullopt};
    blitAntiH(x, y, std::span<std::uint8_t>{alpha}, std::span<tiny_skia::AlphaRun>{runs});
  }

  void blitAntiV2(std::uint32_t x, std::uint32_t y, std::uint8_t alpha0,
                  std::uint8_t alpha1) override {
    antiSpans_.push_back(ScanPathAaSpan{x, y, static_cast<std::uint32_t>(alpha0 != 0)});
    antiSpans_.push_back(ScanPathAaSpan{x, y + 1, static_cast<std::uint32_t>(alpha1 != 0)});
  }

  [[nodiscard]] const std::vector<ScanPathAaSpan>& spans() const { return spans_; }

  [[nodiscard]] const std::vector<ScanPathAaSpan>& antiSpans() const { return antiSpans_; }

 private:
  static std::uint32_t antiWidth(std::span<tiny_skia::AlphaRun> runs) {
    std::uint32_t width = 0;
    for (std::size_t i = 0; i < runs.size();) {
      if (!runs[i].has_value()) {
        break;
      }
      const auto run = runs[i].value();
      width += static_cast<std::uint32_t>(run);
      i += static_cast<std::size_t>(run);
    }
    return width;
  }

  std::vector<ScanPathAaSpan> spans_;
  std::vector<ScanPathAaSpan> antiSpans_;
};

}  // namespace

TEST(ScanPathTest, FillPathWithNoEdgesProducesNoSpans) {
  const auto clip = tiny_skia::ScreenIntRect::fromXYWH(0, 0, 10, 10).value();
  tiny_skia::Path path;
  RecordingBlitter blitter;

  tiny_skia::scan::fillPath(path, tiny_skia::FillRule::Winding, clip, blitter);

  EXPECT_THAT(blitter.spans(), ::testing::IsEmpty());
}

TEST(ScanPathTest, FillPathFilledRectangleProducesExpectedSpans) {
  const auto clip = tiny_skia::ScreenIntRect::fromXYWH(0, 0, 20, 20).value();
  tiny_skia::Path path;
  path.addVerb(tiny_skia::PathVerb::Move);
  path.addPoint({2.0f, 2.0f});
  path.addVerb(tiny_skia::PathVerb::Line);
  path.addPoint({8.0f, 2.0f});
  path.addVerb(tiny_skia::PathVerb::Line);
  path.addPoint({8.0f, 8.0f});
  path.addVerb(tiny_skia::PathVerb::Line);
  path.addPoint({2.0f, 8.0f});

  RecordingBlitter blitter;
  tiny_skia::scan::fillPath(path, tiny_skia::FillRule::EvenOdd, clip, blitter);

  EXPECT_THAT(blitter.spans(),
              ::testing::ElementsAre(
                  SpanXYWidthEq<ScanSpan>(2u, 2u, 6u), SpanXYWidthEq<ScanSpan>(2u, 3u, 6u),
                  SpanXYWidthEq<ScanSpan>(2u, 4u, 6u), SpanXYWidthEq<ScanSpan>(2u, 5u, 6u),
                  SpanXYWidthEq<ScanSpan>(2u, 6u, 6u), SpanXYWidthEq<ScanSpan>(2u, 7u, 6u)));
}

TEST(ScanPathTest, FillPathOutsideClipCullsWithoutSpans) {
  const auto clip = tiny_skia::ScreenIntRect::fromXYWH(0, 0, 10, 10).value();
  tiny_skia::Path path;
  path.addVerb(tiny_skia::PathVerb::Move);
  path.addPoint({12.0f, 1.0f});
  path.addVerb(tiny_skia::PathVerb::Line);
  path.addPoint({20.0f, 1.0f});
  path.addVerb(tiny_skia::PathVerb::Line);
  path.addPoint({20.0f, 9.0f});
  path.addVerb(tiny_skia::PathVerb::Line);
  path.addPoint({12.0f, 9.0f});

  RecordingBlitter blitter;
  tiny_skia::scan::fillPath(path, tiny_skia::FillRule::Winding, clip, blitter);

  EXPECT_THAT(blitter.spans(), ::testing::IsEmpty());
}

TEST(ScanPathTest, FillPathAaProducesOutputForIntegerAlignedRect) {
  const auto clip = tiny_skia::ScreenIntRect::fromXYWH(0, 0, 20, 20).value();
  tiny_skia::Path path;
  path.addVerb(tiny_skia::PathVerb::Move);
  path.addPoint({2.0f, 2.0f});
  path.addVerb(tiny_skia::PathVerb::Line);
  path.addPoint({8.0f, 2.0f});
  path.addVerb(tiny_skia::PathVerb::Line);
  path.addPoint({8.0f, 8.0f});
  path.addVerb(tiny_skia::PathVerb::Line);
  path.addPoint({2.0f, 8.0f});

  RecordingAntialiasBlitter blitter;
  tiny_skia::scan::path_aa::fillPath(path, tiny_skia::FillRule::Winding, clip, blitter);

  // Analytic AA recognises integer-aligned edges as full coverage, so the path
  // is emitted via blitRect/blitH (spans) rather than blitAntiH (antiSpans).
  EXPECT_GT(blitter.spans().size() + blitter.antiSpans().size(), 0u);
}

TEST(ScanPathTest, FillPathAaClipOverflowAvoidsBlitting) {
  const auto clip = tiny_skia::ScreenIntRect::fromXYWH(0, 0, 40000, 2).value();
  tiny_skia::Path path;
  path.addVerb(tiny_skia::PathVerb::Move);
  path.addPoint({2.0f, 0.5f});
  path.addVerb(tiny_skia::PathVerb::Line);
  path.addPoint({6.0f, 0.5f});
  path.addVerb(tiny_skia::PathVerb::Line);
  path.addPoint({6.0f, 1.5f});
  path.addVerb(tiny_skia::PathVerb::Line);
  path.addPoint({2.0f, 1.5f});

  RecordingAntialiasBlitter blitter;
  tiny_skia::scan::path_aa::fillPath(path, tiny_skia::FillRule::Winding, clip, blitter);

  EXPECT_THAT(blitter.spans(), ::testing::IsEmpty());
  EXPECT_THAT(blitter.antiSpans(), ::testing::IsEmpty());
}

TEST(ScanPathTest, FillRectRoundsAndClipsToClipRect) {
  const auto clip = tiny_skia::ScreenIntRect::fromXYWH(0, 0, 20, 20).value();
  const auto rect = tiny_skia::Rect::fromLTRB(2.2f, 2.7f, 6.3f, 6.1f).value();

  RecordingBlitter blitter;
  tiny_skia::scan::fillRect(rect, clip, blitter);

  EXPECT_THAT(blitter.rects(), ::testing::SizeIs(1));
  EXPECT_THAT(blitter.rects()[0], ScreenIntRectEq(2u, 2u, 4u, 4u));
}

TEST(ScanPathTest, FillRectClipsOutOfRange) {
  const auto clip = tiny_skia::ScreenIntRect::fromXYWH(0, 0, 20, 20).value();
  const auto rect = tiny_skia::Rect::fromLTRB(18.2f, 18.8f, 25.1f, 27.9f).value();

  RecordingBlitter blitter;
  tiny_skia::scan::fillRect(rect, clip, blitter);

  EXPECT_THAT(blitter.rects(), ::testing::SizeIs(1));
  EXPECT_THAT(blitter.rects()[0], ScreenIntRectEq(18u, 18u, 2u, 2u));
}

TEST(ScanPathTest, FillRectClippedAwayWhenOutsideClip) {
  const auto clip = tiny_skia::ScreenIntRect::fromXYWH(0, 0, 10, 10).value();
  const auto rect = tiny_skia::Rect::fromLTRB(12.0f, 12.0f, 20.0f, 20.0f).value();

  RecordingBlitter blitter;
  tiny_skia::scan::fillRect(rect, clip, blitter);

  EXPECT_THAT(blitter.rects(), ::testing::IsEmpty());
}

TEST(ScanPathTest, FillRectAaUsesAntialiasingForFractionalCoordinates) {
  const auto clip = tiny_skia::ScreenIntRect::fromXYWH(0, 0, 20, 20).value();
  const auto rect = tiny_skia::Rect::fromLTRB(2.2f, 2.2f, 5.8f, 5.8f).value();

  RecordingAntialiasBlitter blitter;
  tiny_skia::scan::fillRectAa(rect, clip, blitter);

  EXPECT_THAT(blitter.antiSpans(), ::testing::Not(::testing::IsEmpty()));
  EXPECT_THAT(blitter.spans(), ::testing::Not(::testing::IsEmpty()));
}

TEST(ScanPathTest, FillRectAaIntegerRectUsesWholeRectBlit) {
  const auto clip = tiny_skia::ScreenIntRect::fromXYWH(0, 0, 20, 20).value();
  const auto rect = tiny_skia::Rect::fromLTRB(2.0f, 2.0f, 6.0f, 6.0f).value();

  RecordingAntialiasBlitter blitter;
  tiny_skia::scan::fillRectAa(rect, clip, blitter);

  EXPECT_THAT(blitter.antiSpans(), ::testing::IsEmpty());
  EXPECT_THAT(blitter.spans(), ::testing::ElementsAre(SpanXYWidthEq<ScanPathAaSpan>(2u, 2u, 4u),
                                                      SpanXYWidthEq<ScanPathAaSpan>(2u, 3u, 4u),
                                                      SpanXYWidthEq<ScanPathAaSpan>(2u, 4u, 4u),
                                                      SpanXYWidthEq<ScanPathAaSpan>(2u, 5u, 4u)));
}

TEST(ScanPathTest, FillRectAaClipsOutsideClipRect) {
  const auto clip = tiny_skia::ScreenIntRect::fromXYWH(0, 0, 10, 10).value();
  const auto rect = tiny_skia::Rect::fromLTRB(-2.5f, 8.5f, 12.7f, 14.2f).value();

  RecordingAntialiasBlitter blitter;
  tiny_skia::scan::fillRectAa(rect, clip, blitter);

  EXPECT_THAT(blitter.antiSpans(), ::testing::Not(::testing::IsEmpty()));
  EXPECT_THAT(blitter.spans(), ::testing::Not(::testing::IsEmpty()));
}

TEST(ScanPathTest, StrokePathButtHorizontalLine) {
  const auto clip = tiny_skia::ScreenIntRect::fromXYWH(0, 0, 20, 20).value();
  tiny_skia::Path path;
  path.addVerb(tiny_skia::PathVerb::Move);
  path.addPoint({2.0f, 2.0f});
  path.addVerb(tiny_skia::PathVerb::Line);
  path.addPoint({8.0f, 2.0f});

  RecordingBlitter blitter;
  tiny_skia::scan::strokePath(path, tiny_skia::LineCap::Butt, clip, blitter);

  EXPECT_THAT(blitter.spans(),
              ::testing::ElementsAre(
                  SpanXYWidthEq<ScanSpan>(2u, 2u, 1u), SpanXYWidthEq<ScanSpan>(3u, 2u, 1u),
                  SpanXYWidthEq<ScanSpan>(4u, 2u, 1u), SpanXYWidthEq<ScanSpan>(5u, 2u, 1u),
                  SpanXYWidthEq<ScanSpan>(6u, 2u, 1u), SpanXYWidthEq<ScanSpan>(7u, 2u, 1u)));
}

TEST(ScanPathTest, StrokePathButtVerticalLine) {
  const auto clip = tiny_skia::ScreenIntRect::fromXYWH(0, 0, 20, 20).value();
  tiny_skia::Path path;
  path.addVerb(tiny_skia::PathVerb::Move);
  path.addPoint({5.0f, 2.0f});
  path.addVerb(tiny_skia::PathVerb::Line);
  path.addPoint({5.0f, 8.0f});

  RecordingBlitter blitter;
  tiny_skia::scan::strokePath(path, tiny_skia::LineCap::Butt, clip, blitter);

  EXPECT_THAT(blitter.spans(),
              ::testing::ElementsAre(
                  SpanXYWidthEq<ScanSpan>(5u, 2u, 1u), SpanXYWidthEq<ScanSpan>(5u, 3u, 1u),
                  SpanXYWidthEq<ScanSpan>(5u, 4u, 1u), SpanXYWidthEq<ScanSpan>(5u, 5u, 1u),
                  SpanXYWidthEq<ScanSpan>(5u, 6u, 1u), SpanXYWidthEq<ScanSpan>(5u, 7u, 1u)));
}

TEST(ScanPathTest, StrokePathRoundCapExtendsSubpixelLine) {
  const auto clip = tiny_skia::ScreenIntRect::fromXYWH(0, 0, 20, 20).value();
  tiny_skia::Path path;
  path.addVerb(tiny_skia::PathVerb::Move);
  path.addPoint({2.6f, 2.0f});
  path.addVerb(tiny_skia::PathVerb::Line);
  path.addPoint({4.6f, 2.0f});

  RecordingBlitter blitter;
  tiny_skia::scan::strokePath(path, tiny_skia::LineCap::Round, clip, blitter);

  EXPECT_THAT(blitter.spans(), ::testing::ElementsAre(SpanXYWidthEq<ScanSpan>(2u, 2u, 1u),
                                                      SpanXYWidthEq<ScanSpan>(3u, 2u, 1u),
                                                      SpanXYWidthEq<ScanSpan>(4u, 2u, 1u)));
}

TEST(ScanPathTest, StrokePathQuadAsLineButt) {
  const auto clip = tiny_skia::ScreenIntRect::fromXYWH(0, 0, 20, 20).value();
  tiny_skia::Path path;
  path.addVerb(tiny_skia::PathVerb::Move);
  path.addPoint({2.0f, 2.0f});
  path.addVerb(tiny_skia::PathVerb::Quad);
  path.addPoint({5.0f, 2.0f});
  path.addPoint({8.0f, 2.0f});

  RecordingBlitter blitter;
  tiny_skia::scan::strokePath(path, tiny_skia::LineCap::Butt, clip, blitter);

  EXPECT_THAT(blitter.spans(), ::testing::ElementsAre(SpanXYWidthEq<ScanSpan>(2u, 2u, 1u),
                                                      SpanXYWidthEq<ScanSpan>(3u, 2u, 1u),
                                                      SpanXYWidthEq<ScanSpan>(4u, 2u, 1u)));
}

TEST(ScanPathTest, StrokePathCubicAsLineButt) {
  const auto clip = tiny_skia::ScreenIntRect::fromXYWH(0, 0, 20, 20).value();
  tiny_skia::Path path;
  path.addVerb(tiny_skia::PathVerb::Move);
  path.addPoint({2.0f, 2.0f});
  path.addVerb(tiny_skia::PathVerb::Cubic);
  path.addPoint({4.0f, 2.0f});
  path.addPoint({6.0f, 2.0f});
  path.addPoint({8.0f, 2.0f});

  RecordingBlitter blitter;
  tiny_skia::scan::strokePath(path, tiny_skia::LineCap::Butt, clip, blitter);

  EXPECT_THAT(blitter.spans(),
              ::testing::ElementsAre(
                  SpanXYWidthEq<ScanSpan>(2u, 2u, 1u), SpanXYWidthEq<ScanSpan>(3u, 2u, 1u),
                  SpanXYWidthEq<ScanSpan>(4u, 2u, 1u), SpanXYWidthEq<ScanSpan>(5u, 2u, 1u),
                  SpanXYWidthEq<ScanSpan>(6u, 2u, 1u), SpanXYWidthEq<ScanSpan>(7u, 2u, 1u)));
}

TEST(ScanPathTest, StrokePathQuadCurved) {
  const auto clip = tiny_skia::ScreenIntRect::fromXYWH(0, 0, 30, 30).value();
  tiny_skia::Path path;
  path.addVerb(tiny_skia::PathVerb::Move);
  path.addPoint({2.0f, 2.0f});
  path.addVerb(tiny_skia::PathVerb::Quad);
  path.addPoint({10.0f, 14.0f});
  path.addPoint({18.0f, 2.0f});

  RecordingBlitter blitter;
  tiny_skia::scan::strokePath(path, tiny_skia::LineCap::Butt, clip, blitter);

  ASSERT_GT(blitter.spans().size(), 0u);
  EXPECT_GE(blitter.spans().front().x, 2u);
  EXPECT_LE(blitter.spans().front().y, 14u);
  EXPECT_GE(blitter.spans().back().y, 2u);
}

TEST(ScanPathTest, StrokePathCubicCurved) {
  const auto clip = tiny_skia::ScreenIntRect::fromXYWH(0, 0, 30, 30).value();
  tiny_skia::Path path;
  path.addVerb(tiny_skia::PathVerb::Move);
  path.addPoint({2.0f, 2.0f});
  path.addVerb(tiny_skia::PathVerb::Cubic);
  path.addPoint({6.0f, 18.0f});
  path.addPoint({22.0f, 18.0f});
  path.addPoint({26.0f, 2.0f});

  RecordingBlitter blitter;
  tiny_skia::scan::strokePath(path, tiny_skia::LineCap::Butt, clip, blitter);

  ASSERT_GT(blitter.spans().size(), 0u);
  EXPECT_LE(blitter.spans().front().y, 18u);
  EXPECT_GE(blitter.spans().back().y, 2u);
  for (const auto& span : blitter.spans()) {
    EXPECT_THAT(span, SpanWidthEq<ScanSpan>(1u));
    EXPECT_GE(span.y, 0u);
  }
}

TEST(ScanPathTest, StrokePathAaButtHorizontalLine) {
  const auto clip = tiny_skia::ScreenIntRect::fromXYWH(0, 0, 20, 20).value();
  tiny_skia::Path path;
  path.addVerb(tiny_skia::PathVerb::Move);
  path.addPoint({2.0f, 2.0f});
  path.addVerb(tiny_skia::PathVerb::Line);
  path.addPoint({8.0f, 2.0f});

  RecordingAntialiasBlitter blitter;
  tiny_skia::scan::hairline_aa::strokePath(path, tiny_skia::LineCap::Butt, clip, blitter);

  EXPECT_THAT(blitter.spans(), ::testing::IsEmpty());
  EXPECT_GT(blitter.antiSpans().size(), 0u);
  EXPECT_LT(blitter.antiSpans()[0].y, 255u);
}

TEST(ScanPathTest, StrokePathAaQuadLine) {
  const auto clip = tiny_skia::ScreenIntRect::fromXYWH(0, 0, 24, 24).value();
  tiny_skia::Path path;
  path.addVerb(tiny_skia::PathVerb::Move);
  path.addPoint({2.0f, 2.0f});
  path.addVerb(tiny_skia::PathVerb::Quad);
  path.addPoint({8.0f, 14.0f});
  path.addPoint({14.0f, 2.0f});

  RecordingAntialiasBlitter blitter;
  tiny_skia::scan::hairline_aa::strokePath(path, tiny_skia::LineCap::Round, clip, blitter);

  EXPECT_TRUE(!blitter.antiSpans().empty());
  for (const auto& span : blitter.antiSpans()) {
    EXPECT_GT(span.width, 0u);
  }
}

TEST(ScanPathTest, StrokePathAaLineClippedOutside) {
  const auto clip = tiny_skia::ScreenIntRect::fromXYWH(0, 0, 10, 10).value();
  tiny_skia::Path path;
  path.addVerb(tiny_skia::PathVerb::Move);
  path.addPoint({12.0f, 2.0f});
  path.addVerb(tiny_skia::PathVerb::Line);
  path.addPoint({20.0f, 2.0f});

  RecordingAntialiasBlitter blitter;
  tiny_skia::scan::hairline_aa::strokePath(path, tiny_skia::LineCap::Butt, clip, blitter);

  EXPECT_THAT(blitter.spans(), ::testing::IsEmpty());
  EXPECT_THAT(blitter.antiSpans(), ::testing::IsEmpty());
}

TEST(ScanPathTest, StrokePathOutsideClipCullsWithoutSpans) {
  const auto clip = tiny_skia::ScreenIntRect::fromXYWH(0, 0, 10, 10).value();
  tiny_skia::Path path;
  path.addVerb(tiny_skia::PathVerb::Move);
  path.addPoint({12.0f, 1.0f});
  path.addVerb(tiny_skia::PathVerb::Line);
  path.addPoint({20.0f, 1.0f});

  RecordingBlitter blitter;
  tiny_skia::scan::strokePath(path, tiny_skia::LineCap::Butt, clip, blitter);

  EXPECT_THAT(blitter.spans(), ::testing::IsEmpty());
}

TEST(ScanPathTest, PolygonWorkIsReservedBeforeCrossingsAndBeforePainting) {
  tiny_skia::PathBuilder builder;
  builder.moveTo(1, 1);
  builder.lineTo(7, 6);
  builder.lineTo(3, 1);
  builder.close();
  const auto triangle = builder.finish();
  ASSERT_THAT(triangle, ::testing::Optional(::testing::_));
  const auto clip = tiny_skia::Rect::fromXYWH(0, 0, 8, 8);
  ASSERT_THAT(clip, ::testing::Optional(::testing::_));
  tiny_skia::LinearPathBudget frame;
  frame.limitChecks(1);
  const auto fill = [&](RecordingAntialiasBlitter& recorder) {
    return tiny_skia::scan::path_aa::tryFillLinearPath(
        *triangle, tiny_skia::FillRule::Winding, *clip, 0, 8, recorder, &frame);
  };

  RecordingAntialiasBlitter accepted;
  EXPECT_THAT(fill(accepted), ::testing::IsTrue());
  EXPECT_THAT(frame.checks(), ::testing::Eq(1u));
  EXPECT_THAT(accepted.spans().size() + accepted.antiSpans().size(), ::testing::Gt(0u));

  RecordingAntialiasBlitter declined;
  EXPECT_THAT(fill(declined), ::testing::IsFalse());
  EXPECT_THAT(frame.checks(), ::testing::Eq(1u));
  EXPECT_THAT(frame.declined(), ::testing::Eq(1u));
  EXPECT_THAT(declined.spans(), ::testing::IsEmpty());
  EXPECT_THAT(declined.antiSpans(), ::testing::IsEmpty());

  // A declined frame must stay on the old converter even for a zero-pair rectangle.
  const auto rectangle = tiny_skia::Path::fromRect(*clip);
  EXPECT_THAT(tiny_skia::scan::path_aa::tryFillLinearPath(
                  rectangle, tiny_skia::FillRule::Winding, *clip, 0, 8, declined, &frame),
              ::testing::IsFalse());
  EXPECT_THAT(frame.declined(), ::testing::Eq(2u));
  EXPECT_THAT(declined.spans(), ::testing::IsEmpty());
  EXPECT_THAT(declined.antiSpans(), ::testing::IsEmpty());
  frame.reset();
  ASSERT_THAT(frame.reserveRows(tiny_skia::LinearPathBudget::kMaxRowWork), ::testing::IsTrue());
  EXPECT_THAT(fill(declined), ::testing::IsFalse());
  EXPECT_THAT(frame.checks(), ::testing::Eq(1u));
  EXPECT_THAT(declined.spans(), ::testing::IsEmpty());
  EXPECT_THAT(declined.antiSpans(), ::testing::IsEmpty());
}

TEST(ScanPathTest, WideSparsePolygonChargesRowsBeforeAnyBlit) {
  tiny_skia::PathBuilder builder;
  builder.moveTo(0.25f, 0);
  builder.lineTo(3071.75f, 1024);
  builder.lineTo(0.25f, 2048);
  builder.close();
  const auto path = builder.finish();
  ASSERT_THAT(path, ::testing::Optional(::testing::_));
  const auto clip = tiny_skia::Rect::fromXYWH(0, 0, 3072, 2048);
  ASSERT_THAT(clip, ::testing::Optional(::testing::_));
  RecordingAntialiasBlitter recorder;
  EXPECT_THAT(tiny_skia::scan::path_aa::tryFillLinearPath(*path, tiny_skia::FillRule::Winding,
                                                          *clip, 0, 2048, recorder),
              ::testing::IsFalse());
  EXPECT_THAT(recorder.spans(), ::testing::IsEmpty());
  EXPECT_THAT(recorder.antiSpans(), ::testing::IsEmpty());

  // Only the clipped width needs storage and a coverage pass.
  const auto narrow = tiny_skia::Rect::fromXYWH(0, 0, 8, 2048);
  ASSERT_THAT(narrow, ::testing::Optional(::testing::_));
  EXPECT_THAT(tiny_skia::scan::path_aa::tryFillLinearPath(*path, tiny_skia::FillRule::Winding,
                                                          *narrow, 0, 2048, recorder),
              ::testing::IsTrue());
  EXPECT_THAT(recorder.spans(), ::testing::Not(::testing::IsEmpty()));
}

TEST(ScanPathTest, TallVerticalInteriorRemainsBatched) {
  tiny_skia::PathBuilder builder;
  builder.moveTo(1, 0.25f);
  builder.lineTo(3071, 0.25f);
  builder.lineTo(3071, 2047.75f);
  builder.lineTo(1, 2047.75f);
  builder.close();
  const auto path = builder.finish();
  ASSERT_THAT(path, ::testing::Optional(::testing::_));
  const auto clip = tiny_skia::Rect::fromXYWH(0, 0, 3072, 2048);
  ASSERT_THAT(clip, ::testing::Optional(::testing::_));
  RecordingAntialiasBlitter recorder;
  EXPECT_THAT(tiny_skia::scan::path_aa::tryFillLinearPath(*path, tiny_skia::FillRule::Winding,
                                                          *clip, 0, 2048, recorder),
              ::testing::IsTrue());
  EXPECT_THAT(recorder.spans(), ::testing::Not(::testing::IsEmpty()));
  EXPECT_THAT(recorder.antiSpans(), ::testing::Not(::testing::IsEmpty()));
}

TEST(ScanPathTest, SeparatedBandsChargeBoundarySortingBeforeAnyBlit) {
  // No crossing events, but every strip still sorts all the active boundaries.
  tiny_skia::PathBuilder builder;
  for (int i = 0; i < 1024; ++i) {
    const float x = static_cast<float>(2 * i);
    builder.moveTo(x, 0);
    builder.lineTo(x + 1, 0);
    builder.lineTo(x + 1, 768);
    builder.lineTo(x, 768);
    builder.close();
  }
  const auto path = builder.finish();
  ASSERT_THAT(path, ::testing::Optional(::testing::_));
  const auto clip = tiny_skia::Rect::fromXYWH(0, 0, 2048, 768);
  ASSERT_THAT(clip, ::testing::Optional(::testing::_));
  RecordingAntialiasBlitter recorder;
  EXPECT_THAT(tiny_skia::scan::path_aa::tryFillLinearPath(*path, tiny_skia::FillRule::Winding,
                                                          *clip, 0, 768, recorder),
              ::testing::IsFalse());
  EXPECT_THAT(recorder.spans(), ::testing::IsEmpty());
  EXPECT_THAT(recorder.antiSpans(), ::testing::IsEmpty());
}

TEST(ScanPathTest, TallDensePolygonFallsBackBeforeAnyBlit) {
  // The vertical edge visits alone exceed the analytical converter's work bound. No work
  // proportional to height times a fixed number of subrows may run before declining the path.
  tiny_skia::PathBuilder builder;
  for (int i = 0; i < 512; ++i) {
    const float x = static_cast<float>(i) / 512.0f;
    builder.moveTo(x, 0);
    builder.lineTo(x + 0.125f, 32760);
    builder.lineTo(x + 2.0f, 32760);
    builder.lineTo(x + 1.875f, 0);
    builder.close();
  }
  const auto path = builder.finish();
  ASSERT_THAT(path, ::testing::Optional(::testing::_));
  const auto clip = tiny_skia::Rect::fromXYWH(0, 0, 4, 32760);
  ASSERT_THAT(clip, ::testing::Optional(::testing::_));
  RecordingAntialiasBlitter recorder;
  EXPECT_THAT(tiny_skia::scan::path_aa::tryFillLinearPath(*path, tiny_skia::FillRule::Winding,
                                                          *clip, 0, 32760, recorder),
              ::testing::IsFalse());
  EXPECT_THAT(recorder.spans(), ::testing::IsEmpty());
  EXPECT_THAT(recorder.antiSpans(), ::testing::IsEmpty());
}
