/// @file
/// Rectangular overflow clips whose edges lie between device pixels. Such a clip covers part of the
/// pixels on its edges, so what it clips must fade there as the edge of a rectangle does.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <ostream>
#include <string>
#include <string_view>

#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/renderer/tests/ImageComparisonTestFixture.h"
#include "donner/svg/renderer/tests/RendererTestBackend.h"
#include "donner/svg/tests/ParserTestUtils.h"

namespace donner::svg {
namespace {

RendererBitmap Render(std::string_view body, RendererBackend backend) {
  SVGDocument document = instantiateSubtree(body, {}, Vector2i(64, 64));
  return RenderDocumentWithBackend(document, backend);
}

/// A clipped scene and the same picture drawn without the clip. All members refer to string
/// literals.
struct ClipScene {
  std::string_view name;
  std::string_view clipped;
  std::string_view reference;

  friend void PrintTo(const ClipScene& scene, std::ostream* os) { *os << scene.name; }
};

std::string SceneName(const testing::TestParamInfo<ClipScene>& info) {
  return std::string(info.param.name);
}

class FractionalClip : public testing::TestWithParam<ClipScene> {
protected:
  void SetUp() override {
    if (!IsRendererBackendAvailable(RendererBackend::Geode)) {
      GTEST_SKIP() << "Requires the Geode backend";
    }
  }
};

constexpr ClipScene kScenes[] = {
    {"RightAndBottomEdges",
     R"svg(<svg x="10" y="10" width="30.5" height="30.25">
             <rect x="-20" y="-20" width="90" height="90" fill="blue"/></svg>)svg",
     R"svg(<rect x="10" y="10" width="30.5" height="30.25" fill="blue"/>)svg"},
    {"AllEdges",
     R"svg(<svg x="10.25" y="9.5" width="30.5" height="30.25">
             <rect x="-20" y="-20" width="90" height="90" fill="blue"/></svg>)svg",
     R"svg(<rect x="10.25" y="9.5" width="30.5" height="30.25" fill="blue"/>)svg"},
    {"BothEdgesInOnePixel",
     R"svg(<svg x="20.25" y="9" width="0.5" height="30">
             <rect x="-20" y="-20" width="90" height="90" fill="blue"/></svg>)svg",
     R"svg(<rect x="20.25" y="9" width="0.5" height="30" fill="blue"/>)svg"},
    {"UnderScale",
     R"svg(<g transform="scale(1.5)"><svg x="7" y="7" width="15" height="20">
             <rect x="-20" y="-20" width="90" height="90" fill="blue"/></svg></g>)svg",
     R"svg(<rect x="10.5" y="10.5" width="22.5" height="30" fill="blue"/>)svg"},
    {"QuarterTurn",
     R"svg(<g transform="translate(50 0) rotate(90)">
             <svg x="10.25" y="9.5" width="30.5" height="30.25">
             <rect x="-20" y="-20" width="90" height="90" fill="blue"/></svg></g>)svg",
     R"svg(<rect x="10.25" y="10.25" width="30.25" height="30.5" fill="blue"/>)svg"},
    {"NestedInside",
     R"svg(<svg x="5.5" y="5.5" width="50" height="50">
             <svg x="5" y="5.25" width="20" height="20.5">
             <rect x="-20" y="-20" width="90" height="90" fill="blue"/></svg></svg>)svg",
     R"svg(<rect x="10.5" y="10.75" width="20" height="20.5" fill="blue"/>)svg"},
    {"NestedSharedEdgeCountsOnce",
     R"svg(<svg x="5.5" y="5.5" width="30" height="30">
             <svg width="30" height="12.75">
             <rect x="-20" y="-20" width="90" height="90" fill="blue"/></svg></svg>)svg",
     R"svg(<rect x="5.5" y="5.5" width="30" height="12.75" fill="blue"/>)svg"},
    {"NestedPartlyOutside",
     R"svg(<svg x="5.5" y="5.5" width="30" height="30">
             <svg x="10.25" y="10" width="40" height="40">
             <rect x="-20" y="-20" width="90" height="90" fill="blue"/></svg></svg>)svg",
     R"svg(<rect x="15.75" y="15.5" width="19.75" height="20" fill="blue"/>)svg"},
    {"HalfPixelInsideDeviceEdges",
     R"svg(<svg x="0.5" y="0.5" width="63" height="63">
             <rect x="-20" y="-20" width="120" height="120" fill="blue"/></svg>)svg",
     R"svg(<rect x="0.5" y="0.5" width="63" height="63" fill="blue"/>)svg"},
    {"BeyondDeviceEdges",
     R"svg(<svg x="-5.5" y="20.5" width="80" height="80">
             <rect x="-20" y="-20" width="120" height="120" fill="blue"/></svg>)svg",
     R"svg(<rect x="-5.5" y="20.5" width="80" height="80" fill="blue"/>)svg"},
    {"FillOnTheSameEdges",
     R"svg(<svg x="10.25" y="9.5" width="30.5" height="30.25">
             <rect width="100%" height="100%" fill="blue"/></svg>)svg",
     R"svg(<rect x="10.25" y="9.5" width="30.5" height="30.25" fill="blue"/>)svg"},
    {"FillEdgeInTheSamePixel",
     R"svg(<svg x="10.25" y="10" width="30.5" height="30">
             <rect x="0.25" width="60" height="60" fill="blue"/></svg>)svg",
     R"svg(<rect x="10.5" y="10" width="30.25" height="30" fill="blue"/>)svg"},
    {"StrokeAcrossTheEdgeWhereTheFillEnds",
     R"svg(<svg x="10.25" y="9.5" width="30.5" height="30.25">
             <path d="M0 -20 H30.5 V70 H0 Z" fill="blue" stroke="red" stroke-width="10"/>
             </svg>)svg",
     R"svg(<rect x="10.25" y="9.5" width="30.5" height="30.25" fill="blue"/>
             <path d="M10.25 9.5 h5 v30.25 h-5 Z M35.75 9.5 h5 v30.25 h-5 Z" fill="red"/>)svg"},
    {"Gradient",
     R"svg(<linearGradient id="g"><stop stop-color="blue"/><stop offset="1" stop-color="blue"/>
             </linearGradient><svg x="10.25" y="9.5" width="30.5" height="30.25">
             <rect x="-20" y="-20" width="90" height="90" fill="url(#g)"/></svg>)svg",
     R"svg(<rect x="10.25" y="9.5" width="30.5" height="30.25" fill="blue"/>)svg"},
    {"GradientStroke",
     R"svg(<linearGradient id="g" gradientUnits="userSpaceOnUse" x2="90">
             <stop stop-color="blue"/><stop offset="1" stop-color="blue"/></linearGradient>
             <svg x="10.25" y="9.5" width="30.5" height="30.25">
             <path d="M-20 15 H70" fill="none" stroke="url(#g)" stroke-width="90"/></svg>)svg",
     R"svg(<rect x="10.25" y="9.5" width="30.5" height="30.25" fill="blue"/>)svg"},
    {"Pattern",
     R"svg(<pattern id="p" patternUnits="userSpaceOnUse" width="8" height="8">
             <rect width="8" height="8" fill="blue"/></pattern>
             <svg x="10.25" y="9.5" width="30.5" height="30.25">
             <rect x="-20" y="-20" width="90" height="90" fill="url(#p)"/></svg>)svg",
     R"svg(<rect x="10.25" y="9.5" width="30.5" height="30.25" fill="blue"/>)svg"},
    {"OpacityLayer",
     R"svg(<svg x="10.25" y="9.5" width="30.5" height="30.25"><g opacity="0.5">
             <rect x="-20" y="-20" width="90" height="90" fill="blue"/>
             <rect x="-20" y="-20" width="1" height="1" fill="blue"/></g></svg>)svg",
     R"svg(<g opacity="0.5"><rect x="10.25" y="9.5" width="30.5" height="30.25" fill="blue"/>
             <rect x="-20" y="-20" width="1" height="1" fill="blue"/></g>)svg"},
    {"BlendLayer",
     R"svg(<rect width="64" height="64" fill="yellow"/>
             <svg x="10.25" y="9.5" width="30.5" height="30.25">
             <rect x="-20" y="-20" width="90" height="90" fill="red"
                   style="mix-blend-mode: multiply"/></svg>)svg",
     R"svg(<rect width="64" height="64" fill="yellow"/>
             <rect x="10.25" y="9.5" width="30.5" height="30.25" fill="red"
                   style="mix-blend-mode: multiply"/>)svg"},
    {"Mask",
     R"svg(<mask id="m" maskUnits="userSpaceOnUse" x="-20" y="-20" width="90" height="90">
             <rect x="-20" y="-20" width="90" height="90" fill="white"/></mask>
             <svg x="10.25" y="9.5" width="30.5" height="30.25">
             <rect x="-20" y="-20" width="90" height="90" fill="blue" mask="url(#m)"/></svg>)svg",
     R"svg(<rect x="10.25" y="9.5" width="30.5" height="30.25" fill="blue"/>)svg"},
    {"Filter",
     R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="-20" y="-20" width="90" height="90">
             <feOffset/></filter><svg x="10.25" y="9.5" width="30.5" height="30.25">
             <rect x="-20" y="-20" width="90" height="90" fill="blue" filter="url(#f)"/></svg>)svg",
     R"svg(<rect x="10.25" y="9.5" width="30.5" height="30.25" fill="blue"/>)svg"},
    {"Marker",
     R"svg(<marker id="m" markerUnits="userSpaceOnUse" markerWidth="30.5" markerHeight="30.25">
             <rect x="-20" y="-20" width="90" height="90" fill="blue"/></marker>
             <path d="M10.25 9.5 L60 9.5" fill="none" marker-start="url(#m)"/>)svg",
     R"svg(<rect x="10.25" y="9.5" width="30.5" height="30.25" fill="blue"/>)svg"},
    // A tile is drawn at twice the scale and averaged, and drivers round an average halfway between
    // two levels differently. No average of these edges in patterns is such a half.
    {"ViewportInPattern",
     R"svg(<pattern id="p" patternUnits="userSpaceOnUse"
             width="64" height="64">
             <svg x="10.125" y="9.125" width="30.75" height="30.75">
             <rect x="-20" y="-20" width="90" height="90" fill="blue"/></svg></pattern>
             <rect width="64" height="64" fill="url(#p)"/>)svg",
     R"svg(<pattern id="p" patternUnits="userSpaceOnUse"
             width="64" height="64">
             <rect x="10.125" y="9.125" width="30.75" height="30.75" fill="blue"/></pattern>
             <rect width="64" height="64" fill="url(#p)"/>)svg"},
    {"ViewportInScaledPattern",
     R"svg(<pattern id="p" patternUnits="userSpaceOnUse"
             width="20" height="20" patternTransform="scale(1.25)">
             <svg x="2.5" y="2.5" width="11" height="7">
             <rect x="-20" y="-20" width="90" height="90" fill="blue"/></svg></pattern>
             <rect width="64" height="64" fill="url(#p)"/>)svg",
     R"svg(<pattern id="p" patternUnits="userSpaceOnUse"
             width="20" height="20" patternTransform="scale(1.25)">
             <rect x="2.5" y="2.5" width="11" height="7" fill="blue"/></pattern>
             <rect width="64" height="64" fill="url(#p)"/>)svg"},
    {"ViewportInMarker",
     R"svg(<marker id="m" markerUnits="userSpaceOnUse"
             markerWidth="64" markerHeight="64">
             <svg x="10.25" y="9.5" width="30.5" height="30.25">
             <rect x="-20" y="-20" width="90" height="90" fill="blue"/></svg></marker>
             <path d="M0 0H1" fill="none" marker-start="url(#m)"/>)svg",
     R"svg(<marker id="m" markerUnits="userSpaceOnUse"
             markerWidth="64" markerHeight="64">
             <rect x="10.25" y="9.5" width="30.5" height="30.25" fill="blue"/></marker>
             <path d="M0 0H1" fill="none" marker-start="url(#m)"/>)svg"},
    {"ViewportSharesMarkerEdges",
     R"svg(<marker id="m" markerUnits="userSpaceOnUse"
             markerWidth="30.5" markerHeight="30.25">
             <svg width="30.5" height="20.75">
             <rect x="-20" y="-20" width="90" height="90" fill="blue"/></svg></marker>
             <path d="M0 0H1" fill="none" marker-start="url(#m)"/>)svg",
     R"svg(<rect width="30.5" height="20.75" fill="blue"/>)svg"},
    {"ViewportInMask",
     R"svg(<mask id="k" maskUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
             <svg x="10.25" y="9.5" width="30.5" height="30.25">
             <rect x="-20" y="-20" width="90" height="90" fill="white"/></svg></mask>
             <rect width="64" height="64" fill="blue" mask="url(#k)"/>)svg",
     R"svg(<mask id="k" maskUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
             <rect x="10.25" y="9.5" width="30.5" height="30.25" fill="white"/></mask>
             <rect width="64" height="64" fill="blue" mask="url(#k)"/>)svg"},
    {"ViewportWithOwnOpacityInPattern",
     R"svg(<pattern id="p" patternUnits="userSpaceOnUse"
             width="64" height="64">
             <svg x="10.25" y="9.5" width="30.5" height="30.25"
             opacity="0.5">
             <rect x="-20" y="-20" width="90" height="90" fill="blue"/>
             <rect x="-20" y="-20" width="1" height="1" fill="blue"/></svg></pattern>
             <rect width="64" height="64" fill="url(#p)"/>)svg",
     R"svg(<pattern id="p" patternUnits="userSpaceOnUse"
             width="64" height="64">
             <g opacity="0.5">
             <rect x="10.25" y="9.5" width="30.5" height="30.25" fill="blue"/></g></pattern>
             <rect width="64" height="64" fill="url(#p)"/>)svg"},
    {"ViewportWithOwnOpacityInMarker",
     R"svg(<marker id="m" markerUnits="userSpaceOnUse"
             markerWidth="64" markerHeight="64">
             <svg x="10.25" y="9.5" width="30.5" height="30.25"
             opacity="0.5">
             <rect x="-20" y="-20" width="90" height="90" fill="blue"/>
             <rect x="-20" y="-20" width="1" height="1" fill="blue"/></svg></marker>
             <path d="M0 0H1" fill="none" marker-start="url(#m)"/>)svg",
     R"svg(<marker id="m" markerUnits="userSpaceOnUse"
             markerWidth="64" markerHeight="64">
             <g opacity="0.5">
             <rect x="10.25" y="9.5" width="30.5" height="30.25" fill="blue"/></g></marker>
             <path d="M0 0H1" fill="none" marker-start="url(#m)"/>)svg"},
    {"ViewportWithOwnOpacityInMask",
     R"svg(<mask id="k" maskUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
             <svg x="10.25" y="9.5" width="30.5" height="30.25"
             opacity="0.5">
             <rect x="-20" y="-20" width="90" height="90" fill="white"/>
             <rect x="-20" y="-20" width="1" height="1" fill="white"/></svg></mask>
             <rect width="64" height="64" fill="blue" mask="url(#k)"/>)svg",
     R"svg(<mask id="k" maskUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
             <g opacity="0.5">
             <rect x="10.25" y="9.5" width="30.5" height="30.25" fill="white"/></g></mask>
             <rect width="64" height="64" fill="blue" mask="url(#k)"/>)svg"},
    {"ViewportWithOwnMaskInPattern",
     R"svg(<mask id="n" maskUnits="userSpaceOnUse" x="-20" y="-20" width="90" height="90">
             <rect x="-20" y="-20" width="90" height="90" fill="white"/></mask>
             <pattern id="p" patternUnits="userSpaceOnUse"
             width="64" height="64">
             <svg x="10.125" y="9.125" width="30.75" height="30.75"
             mask="url(#n)">
             <rect x="-20" y="-20" width="90" height="90" fill="blue"/>
             <rect x="-20" y="-20" width="1" height="1" fill="blue"/></svg></pattern>
             <rect width="64" height="64" fill="url(#p)"/>)svg",
     R"svg(<mask id="n" maskUnits="userSpaceOnUse" x="-20" y="-20" width="90" height="90">
             <rect x="-20" y="-20" width="90" height="90" fill="white"/></mask>
             <pattern id="p" patternUnits="userSpaceOnUse"
             width="64" height="64">
             <g mask="url(#n)">
             <rect x="10.125" y="9.125" width="30.75" height="30.75" fill="blue"/></g></pattern>
             <rect width="64" height="64" fill="url(#p)"/>)svg"},
    {"ViewportWithOwnMaskInMarker",
     R"svg(<mask id="n" maskUnits="userSpaceOnUse" x="-20" y="-20" width="90" height="90">
             <rect x="-20" y="-20" width="90" height="90" fill="white"/></mask>
             <marker id="m" markerUnits="userSpaceOnUse"
             markerWidth="64" markerHeight="64">
             <svg x="10.25" y="9.5" width="30.5" height="30.25"
             mask="url(#n)">
             <rect x="-20" y="-20" width="90" height="90" fill="blue"/>
             <rect x="-20" y="-20" width="1" height="1" fill="blue"/></svg></marker>
             <path d="M0 0H1" fill="none" marker-start="url(#m)"/>)svg",
     R"svg(<mask id="n" maskUnits="userSpaceOnUse" x="-20" y="-20" width="90" height="90">
             <rect x="-20" y="-20" width="90" height="90" fill="white"/></mask>
             <marker id="m" markerUnits="userSpaceOnUse"
             markerWidth="64" markerHeight="64">
             <g mask="url(#n)">
             <rect x="10.25" y="9.5" width="30.5" height="30.25" fill="blue"/></g></marker>
             <path d="M0 0H1" fill="none" marker-start="url(#m)"/>)svg"},
    {"ViewportWithOwnMaskInMask",
     R"svg(<mask id="n" maskUnits="userSpaceOnUse" x="-20" y="-20" width="90" height="90">
             <rect x="-20" y="-20" width="90" height="90" fill="white"/></mask>
             <mask id="k" maskUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
             <svg x="10.25" y="9.5" width="30.5" height="30.25"
             mask="url(#n)">
             <rect x="-20" y="-20" width="90" height="90" fill="white"/>
             <rect x="-20" y="-20" width="1" height="1" fill="white"/></svg></mask>
             <rect width="64" height="64" fill="blue" mask="url(#k)"/>)svg",
     R"svg(<mask id="n" maskUnits="userSpaceOnUse" x="-20" y="-20" width="90" height="90">
             <rect x="-20" y="-20" width="90" height="90" fill="white"/></mask>
             <mask id="k" maskUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
             <g mask="url(#n)">
             <rect x="10.25" y="9.5" width="30.5" height="30.25" fill="white"/></g></mask>
             <rect width="64" height="64" fill="blue" mask="url(#k)"/>)svg"},
    {"ViewportWithOwnFilterInPattern",
     R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="-20" y="-20" width="90" height="90">
             <feOffset/></filter>
             <pattern id="p" patternUnits="userSpaceOnUse"
             width="64" height="64">
             <svg x="10.125" y="9.125" width="30.75" height="30.75"
             filter="url(#f)">
             <rect x="-20" y="-20" width="90" height="90" fill="blue"/>
             <rect x="-20" y="-20" width="1" height="1" fill="blue"/></svg></pattern>
             <rect width="64" height="64" fill="url(#p)"/>)svg",
     R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="-20" y="-20" width="90" height="90">
             <feOffset/></filter>
             <pattern id="p" patternUnits="userSpaceOnUse"
             width="64" height="64">
             <g filter="url(#f)">
             <rect x="10.125" y="9.125" width="30.75" height="30.75" fill="blue"/></g></pattern>
             <rect width="64" height="64" fill="url(#p)"/>)svg"},
    {"ViewportWithOwnFilterInMarker",
     R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="-20" y="-20" width="90" height="90">
             <feOffset/></filter>
             <marker id="m" markerUnits="userSpaceOnUse"
             markerWidth="64" markerHeight="64">
             <svg x="10.25" y="9.5" width="30.5" height="30.25"
             filter="url(#f)">
             <rect x="-20" y="-20" width="90" height="90" fill="blue"/>
             <rect x="-20" y="-20" width="1" height="1" fill="blue"/></svg></marker>
             <path d="M0 0H1" fill="none" marker-start="url(#m)"/>)svg",
     R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="-20" y="-20" width="90" height="90">
             <feOffset/></filter>
             <marker id="m" markerUnits="userSpaceOnUse"
             markerWidth="64" markerHeight="64">
             <g filter="url(#f)">
             <rect x="10.25" y="9.5" width="30.5" height="30.25" fill="blue"/></g></marker>
             <path d="M0 0H1" fill="none" marker-start="url(#m)"/>)svg"},
    {"ViewportWithOwnFilterInMask",
     R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="-20" y="-20" width="90" height="90">
             <feOffset/></filter>
             <mask id="k" maskUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
             <svg x="10.25" y="9.5" width="30.5" height="30.25"
             filter="url(#f)">
             <rect x="-20" y="-20" width="90" height="90" fill="white"/>
             <rect x="-20" y="-20" width="1" height="1" fill="white"/></svg></mask>
             <rect width="64" height="64" fill="blue" mask="url(#k)"/>)svg",
     R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="-20" y="-20" width="90" height="90">
             <feOffset/></filter>
             <mask id="k" maskUnits="userSpaceOnUse" x="0" y="0" width="64" height="64">
             <g filter="url(#f)">
             <rect x="10.25" y="9.5" width="30.5" height="30.25" fill="white"/></g></mask>
             <rect width="64" height="64" fill="blue" mask="url(#k)"/>)svg"},
    {"ViewportWithOwnOpacity",
     R"svg(<svg x="10.25" y="9.5" width="30.5" height="30.25"
             opacity="0.5">
             <rect x="-20" y="-20" width="90" height="90" fill="blue"/>
             <rect x="-20" y="-20" width="1" height="1" fill="blue"/></svg>)svg",
     R"svg(<g opacity="0.5">
             <rect x="10.25" y="9.5" width="30.5" height="30.25" fill="blue"/></g>)svg"},
    {"ViewportWithOwnMask",
     R"svg(<mask id="n" maskUnits="userSpaceOnUse" x="-20" y="-20" width="90" height="90">
             <rect x="-20" y="-20" width="90" height="90" fill="white"/></mask>
             <svg x="10.25" y="9.5" width="30.5" height="30.25"
             mask="url(#n)">
             <rect x="-20" y="-20" width="90" height="90" fill="blue"/>
             <rect x="-20" y="-20" width="1" height="1" fill="blue"/></svg>)svg",
     R"svg(<mask id="n" maskUnits="userSpaceOnUse" x="-20" y="-20" width="90" height="90">
             <rect x="-20" y="-20" width="90" height="90" fill="white"/></mask>
             <g mask="url(#n)">
             <rect x="10.25" y="9.5" width="30.5" height="30.25" fill="blue"/></g>)svg"},
    {"ViewportWithOwnFilter",
     R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="-20" y="-20" width="90" height="90">
             <feOffset/></filter>
             <svg x="10.25" y="9.5" width="30.5" height="30.25"
             filter="url(#f)">
             <rect x="-20" y="-20" width="90" height="90" fill="blue"/>
             <rect x="-20" y="-20" width="1" height="1" fill="blue"/></svg>)svg",
     R"svg(<filter id="f" filterUnits="userSpaceOnUse" x="-20" y="-20" width="90" height="90">
             <feOffset/></filter>
             <g filter="url(#f)">
             <rect x="10.25" y="9.5" width="30.5" height="30.25" fill="blue"/></g>)svg"},
    {"RasterImage",
     R"svg(<image x="10.25" y="9.25" width="30.5" height="30.5" preserveAspectRatio="none"
             href="data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAIAAAD91JpzAAAAD0lEQVR4
             2mNgYPgPRmAKABf2A/3HkIu0AAAAAElFTkSuQmCC"/>)svg",
     R"svg(<rect x="10.25" y="9.25" width="30.5" height="30.5" fill="blue"/>)svg"},
    {"HalfTransparentMaskInsideNestedSvg",
     R"svg(<mask id="m" maskUnits="userSpaceOnUse" x="-20" y="-20" width="90" height="90">
             <rect x="-20" y="-20" width="90" height="90" fill="white" opacity="0.5"/></mask>
             <svg x="10.5" y="8" width="20" height="20">
             <g mask="url(#m)"><rect x="-20" y="-20" width="90" height="90" fill="blue"/></g>
             </svg>)svg",
     R"svg(<rect x="10.5" y="8" width="20" height="20" fill="blue" opacity="0.5"/>)svg"},
    {"HalfTransparentMaskInsideClipPath",
     R"svg(<defs><clipPath id="c"><rect x="10.5" y="8" width="20" height="20"/></clipPath>
             <mask id="m" maskUnits="userSpaceOnUse" x="-20" y="-20" width="90" height="90">
             <rect x="-20" y="-20" width="90" height="90" fill="white" opacity="0.5"/></mask>
             </defs><g clip-path="url(#c)"><g mask="url(#m)">
             <rect x="-20" y="-20" width="90" height="90" fill="blue"/></g></g>)svg",
     R"svg(<rect x="10.5" y="8" width="20" height="20" fill="blue" opacity="0.5"/>)svg"},
};

TEST(FractionalClipTinySkia, HalfTransparentMaskAndSharedClipEdgeMatchReference) {
  constexpr ClipScene kTinySkiaMaskScenes[] = {
      {"HalfTransparentMaskInsideNestedSvg",
       R"svg(<mask id="m" maskUnits="userSpaceOnUse" x="-20" y="-20" width="90" height="90">
               <rect x="-20" y="-20" width="90" height="90" fill="white" opacity="0.5"/></mask>
               <svg x="10.5" y="8" width="20" height="20">
               <g mask="url(#m)"><rect x="-20" y="-20" width="90" height="90" fill="blue"/></g>
               </svg>)svg",
       R"svg(<rect x="10.5" y="8" width="20" height="20" fill="blue" opacity="0.5"/>)svg"},
      {"HalfTransparentMaskInsideClipPath",
       R"svg(<defs><clipPath id="c"><rect x="10.5" y="8" width="20" height="20"/></clipPath>
               <mask id="m" maskUnits="userSpaceOnUse" x="-20" y="-20" width="90" height="90">
               <rect x="-20" y="-20" width="90" height="90" fill="white" opacity="0.5"/></mask>
               </defs><g clip-path="url(#c)"><g mask="url(#m)">
               <rect x="-20" y="-20" width="90" height="90" fill="blue"/></g></g>)svg",
       R"svg(<rect x="10.5" y="8" width="20" height="20" fill="blue" opacity="0.5"/>)svg"},
      {"OpaqueMaskSharedEdgeWithClip",
       R"svg(<mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="20" height="20">
               <rect x="-20" y="-20" width="90" height="90" fill="white"/></mask>
               <svg x="10.5" y="8" width="20" height="20">
               <g mask="url(#m)"><rect x="-20" y="-20" width="90" height="90" fill="blue"/></g>
               </svg>)svg",
       R"svg(<rect x="10.5" y="8" width="20" height="20" fill="blue"/>)svg"},
      {"OpaqueMaskArtworkSharedEdgeWithMaskRegion",
       R"svg(<mask id="m" maskUnits="userSpaceOnUse" x="10.5" y="8" width="20" height="20">
               <rect x="10.5" y="8" width="20" height="20" fill="white"/></mask>
               <g mask="url(#m)"><rect x="-20" y="-20" width="90" height="90" fill="blue"/></g>)svg",
       R"svg(<rect x="10.5" y="8" width="20" height="20" fill="blue"/>)svg"},
      {"OpaqueMaskArtworkSharedEdgeWithMaskRegionInsideOuterSvg",
       R"svg(<mask id="m" maskUnits="userSpaceOnUse" x="10.5" y="8" width="20" height="20">
               <rect x="10.5" y="8" width="20" height="20" fill="white"/></mask>
               <svg x="0" y="0" width="64" height="64">
               <g mask="url(#m)"><rect x="-20" y="-20" width="90" height="90" fill="blue"/></g>
               </svg>)svg",
       R"svg(<rect x="10.5" y="8" width="20" height="20" fill="blue"/>)svg"},
  };

  for (const ClipScene& scene : kTinySkiaMaskScenes) {
    editor::tests::CompareBitmapToBitmap(Render(scene.clipped, RendererBackend::TinySkia),
                                         Render(scene.reference, RendererBackend::TinySkia),
                                         std::string("tinyskia_mask_") + std::string(scene.name),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// TinySkia draws the shape, since Geode does not cover the corner pixels of a shape by their area.
TEST_P(FractionalClip, GeodeMatchesTheSameShapeWithoutAClip) {
  const ClipScene& scene = GetParam();
  editor::tests::CompareBitmapToBitmap(Render(scene.clipped, RendererBackend::Geode),
                                       Render(scene.reference, RendererBackend::TinySkia),
                                       std::string("clip_reference_") + std::string(scene.name),
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_P(FractionalClip, GeodeMatchesTinySkia) {
  const ClipScene& scene = GetParam();
  editor::tests::CompareBitmapToBitmap(Render(scene.clipped, RendererBackend::Geode),
                                       Render(scene.clipped, RendererBackend::TinySkia),
                                       std::string("clip_backends_") + std::string(scene.name),
                                       editor::tests::PixelmatchIdentityParams());
}

INSTANTIATE_TEST_SUITE_P(Scenes, FractionalClip, testing::ValuesIn(kScenes), SceneName);

}  // namespace
}  // namespace donner::svg
