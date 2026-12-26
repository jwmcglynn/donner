#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/Path.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/AllSVGElements.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/parser/ListParser.h"
#include "donner/svg/parser/PathParser.h"
#include "donner/svg/parser/PointsListParser.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/tests/DocumentParityCheck.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace donner::svg::tests {
namespace {

SVGDocument ParseOrFail(std::string_view source) {
  ParseWarningSink sink = ParseWarningSink::Disabled();
  auto result = parser::SVGParser::ParseSVG(source, sink);
  EXPECT_FALSE(result.hasError()) << (result.hasError() ? result.error().reason.str() : "");
  return std::move(result).result();
}

void ExpectParity(SVGDocument& document, std::string_view label) {
  DocumentParityOptions options;
  options.checkNodePositions = false;
  options.checkRevision = false;
  const ParityReport report = CompareEditedDocumentToFreshParse(document, 0, options);
  EXPECT_TRUE(report.ok()) << label << ":\n" << report;
}

TEST(TypedSetterParityTests, BasicShapeSettersMatchFreshParse) {
  SVGDocument doc =
      ParseOrFail(R"(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">)"
                  R"(<rect id="r" x="1" y="2" width="10" height="20" rx="3" ry="4"/>)"
                  R"(<circle id="c" cx="10" cy="20" r="5"/>)"
                  R"(<ellipse id="e" cx="10" cy="20" rx="5" ry="7"/>)"
                  R"(<line id="l" x1="1" y1="2" x2="3" y2="4"/>)"
                  R"(<polygon id="pg" points="0,0 10,0 10,10"/>)"
                  R"(<polyline id="pl" points="0,0 5,5 10,0"/>)"
                  R"(</svg>)");

  auto r = doc.querySelector("#r")->cast<SVGRectElement>();
  r.setX(Lengthd(5, Lengthd::Unit::Px));
  r.setY(Lengthd(6, Lengthd::Unit::Px));
  r.setWidth(Lengthd(30, Lengthd::Unit::Px));
  r.setHeight(Lengthd(40, Lengthd::Unit::Px));
  r.setRx(Lengthd(2, Lengthd::Unit::Px));
  r.setRy(std::nullopt);
  ExpectParity(doc, "rect");

  auto c = doc.querySelector("#c")->cast<SVGCircleElement>();
  c.setCx(Lengthd(15, Lengthd::Unit::Px));
  c.setCy(Lengthd(25, Lengthd::Unit::Px));
  c.setR(Lengthd(12, Lengthd::Unit::Px));
  ExpectParity(doc, "circle");

  auto e = doc.querySelector("#e")->cast<SVGEllipseElement>();
  e.setCx(Lengthd(20, Lengthd::Unit::Px));
  e.setCy(Lengthd(30, Lengthd::Unit::Px));
  e.setRx(Lengthd(9, Lengthd::Unit::Px));
  e.setRy(std::nullopt);
  ExpectParity(doc, "ellipse");

  auto l = doc.querySelector("#l")->cast<SVGLineElement>();
  l.setX1(Lengthd(10, Lengthd::Unit::Px));
  l.setY1(Lengthd(11, Lengthd::Unit::Px));
  l.setX2(Lengthd(50, Lengthd::Unit::Px));
  l.setY2(Lengthd(51, Lengthd::Unit::Px));
  ExpectParity(doc, "line");

  auto pg = doc.querySelector("#pg")->cast<SVGPolygonElement>();
  pg.setPoints({Vector2d(1, 2), Vector2d(30, 4), Vector2d(15, 40)});
  ExpectParity(doc, "polygon");

  auto pl = doc.querySelector("#pl")->cast<SVGPolylineElement>();
  pl.setPoints({Vector2d(2, 3), Vector2d(20, 25)});
  ExpectParity(doc, "polyline");
}

TEST(TypedSetterParityTests, PathSettersAndSplineRoundTrip) {
  SVGDocument doc =
      ParseOrFail(R"(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">)"
                  R"(<path id="p" d="M 0 0 L 10 10" fill="black"/>)"
                  R"(</svg>)");

  auto p = doc.querySelector("#p")->cast<SVGPathElement>();
  p.setD("M 5 5 L 25 25 L 5 45 Z");
  p.setPathLength(100.0);
  ExpectParity(doc, "path setD+pathLength");

  const Path spline = PathBuilder()
                          .moveTo(Vector2d(10.1234567, 20.7654321))
                          .curveTo(Vector2d(15, 5), Vector2d(25, 35), Vector2d(40, 20))
                          .closePath()
                          .moveTo(Vector2d(50, 50))
                          .lineTo(Vector2d(70, 60))
                          .build();
  p.setSpline(spline);
  ExpectParity(doc, "path setSpline multi-subpath");
  EXPECT_EQ(p.d(), spline.toSVGPathData());

  SVGDocument fresh = ParseOrFail(doc.source());
  Renderer docRenderer;
  docRenderer.draw(doc);
  Renderer freshRenderer;
  freshRenderer.draw(fresh);
  editor::tests::CompareBitmapToBitmap(docRenderer.takeSnapshot(), freshRenderer.takeSnapshot(),
                                       "path_setspline_pixels",
                                       editor::tests::PixelmatchIdentityParams());

  // Non-finite spline points must be ignored and leave the previous attribute intact.
  const RcString before = p.d();
  const Path bad = PathBuilder()
                       .moveTo(Vector2d(0, 0))
                       .lineTo(Vector2d(std::numeric_limits<double>::quiet_NaN(), 5))
                       .build();
  p.setSpline(bad);
  EXPECT_EQ(p.d(), before);

  // Empty spline clears path data.
  p.setSpline(Path());
  EXPECT_EQ(p.d(), "");
  ExpectParity(doc, "path empty setSpline");

  p.setPathLength(std::nullopt);
  ExpectParity(doc, "path clear pathLength");
}

TEST(TypedSetterParityTests, PathSetSplineTenThousandPointsBenchmark) {
  SVGDocument doc = ParseOrFail(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200"><path id="p"/></svg>)");
  auto p = doc.querySelector("#p")->cast<SVGPathElement>();
  PathBuilder builder;
  builder.moveTo(Vector2d(0.0, 0.0));
  for (int i = 1; i < 10000; ++i) {
    builder.lineTo(Vector2d(i * 0.02, std::sin(i * 0.05) * 20.0 + 100.0));
  }
  const Path path = builder.build();

  const auto start = std::chrono::steady_clock::now();
  p.setSpline(path);
  const auto end = std::chrono::steady_clock::now();
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();
  std::cout << "[BENCH] setSpline(10000 points): " << ms << " ms, d bytes=" << p.d().size() << "\n";
  EXPECT_FALSE(p.d().empty());
  EXPECT_EQ(p.computedSpline()->points().size(), 10000u);
}

TEST(TypedSetterParityTests, ViewportPaintTextAndFilterSettersMatchFreshParse) {
  SVGDocument doc = ParseOrFail(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 100 100">)"
      R"(<defs>)"
      R"(<linearGradient id="lg"><stop id="st" offset="0.1" stop-color="#ff0000" stop-opacity="0.5"/></linearGradient>)"
      R"(<radialGradient id="rg"/>)"
      R"(<pattern id="pt" width="10" height="10"/>)"
      R"(<marker id="mk" markerWidth="4" markerHeight="4"/>)"
      R"(<clipPath id="cp"/>)"
      R"(<mask id="ms"/>)"
      R"(<symbol id="sy"/>)"
      R"(<view id="vw"/>)"
      R"(<filter id="fl"><feOffset id="fo" dx="1" dy="2"/><feGaussianBlur id="fg" stdDeviation="2"/>)"
      R"(<feBlend id="fb" mode="normal"/><feComposite id="fc" operator="over"/></filter>)"
      R"(<path id="tp_path" d="M 0 20 L 80 20"/>)"
      R"(</defs>)"
      R"(<style id="style_el">rect { fill: red; }</style>)"
      R"(<use id="u" href="#sy"/>)"
      R"(<image id="im" width="10" height="10"/>)"
      R"(<foreignObject id="fo_el" width="20" height="20"/>)"
      R"(<a id="a_el" href="#top" target="_blank"><text id="tx" x="1" y="2"><textPath id="tp" href="#tp_path">hi</textPath></text></a>)"
      R"(<mpath id="mp" href="#tp_path"/>)"
      R"(<rect id="box" width="10" height="10"/>)"
      R"(</svg>)");

  auto root = doc.svgElement();
  root.setViewBox(Box2d::FromXYWH(10, 20, 80, 60));
  root.setPreserveAspectRatio(PreserveAspectRatio{PreserveAspectRatio::Align::XMinYMin,
                                                  PreserveAspectRatio::MeetOrSlice::Slice});
  root.setX(Lengthd(1, Lengthd::Unit::Px));
  root.setY(Lengthd(2, Lengthd::Unit::Px));
  root.setWidth(Lengthd(200, Lengthd::Unit::Px));
  root.setHeight(Lengthd(150, Lengthd::Unit::Px));

  auto lg = doc.querySelector("#lg")->cast<SVGLinearGradientElement>();
  lg.setX1(Lengthd(0.1, Lengthd::Unit::None));
  lg.setY1(Lengthd(0.2, Lengthd::Unit::None));
  lg.setX2(Lengthd(0.9, Lengthd::Unit::None));
  lg.setY2(Lengthd(0.8, Lengthd::Unit::None));
  lg.setGradientUnits(GradientUnits::UserSpaceOnUse);
  lg.setSpreadMethod(GradientSpreadMethod::Reflect);
  lg.setGradientTransform(Transform2d::Translate(5, 6));

  auto rg = doc.querySelector("#rg")->cast<SVGRadialGradientElement>();
  rg.setCx(Lengthd(0.5, Lengthd::Unit::None));
  rg.setCy(Lengthd(0.5, Lengthd::Unit::None));
  rg.setR(Lengthd(0.4, Lengthd::Unit::None));
  rg.setFx(Lengthd(0.2, Lengthd::Unit::None));
  rg.setFy(Lengthd(0.3, Lengthd::Unit::None));
  rg.setFr(Lengthd(0.1, Lengthd::Unit::None));

  auto st = doc.querySelector("#st")->cast<SVGStopElement>();
  st.setOffset(0.75f);
  st.setStopColor(css::Color(css::RGBA(0x11, 0x22, 0x33, 0xFF)));
  st.setStopOpacity(0.8);

  auto pt = doc.querySelector("#pt")->cast<SVGPatternElement>();
  pt.setPatternUnits(PatternUnits::UserSpaceOnUse);
  pt.setPatternContentUnits(PatternContentUnits::ObjectBoundingBox);
  pt.setViewBox(Box2d::FromXYWH(0, 0, 10, 10));
  pt.setPatternTransform(Transform2d::Scale(2, 3));
  pt.setHref(std::nullopt);

  auto mk = doc.querySelector("#mk")->cast<SVGMarkerElement>();
  mk.setMarkerWidth(Lengthd(8, Lengthd::Unit::None));
  mk.setMarkerHeight(Lengthd(6, Lengthd::Unit::None));
  mk.setRefX(Lengthd(2, Lengthd::Unit::None));
  mk.setRefY(Lengthd(3, Lengthd::Unit::None));
  mk.setMarkerUnits(MarkerUnits::UserSpaceOnUse);
  mk.setOrient(MarkerOrient::AutoStartReverse());

  auto cp = doc.querySelector("#cp")->cast<SVGClipPathElement>();
  cp.setClipPathUnits(ClipPathUnits::ObjectBoundingBox);

  auto ms = doc.querySelector("#ms")->cast<SVGMaskElement>();
  ms.setMaskUnits(MaskUnits::UserSpaceOnUse);
  ms.setMaskContentUnits(MaskContentUnits::ObjectBoundingBox);
  ms.setX(Lengthd(1, Lengthd::Unit::None));
  ms.setY(Lengthd(2, Lengthd::Unit::None));
  ms.setWidth(Lengthd(30, Lengthd::Unit::None));
  ms.setHeight(Lengthd(40, Lengthd::Unit::None));

  auto sy = doc.querySelector("#sy")->cast<SVGSymbolElement>();
  sy.setViewBox(Box2d::FromXYWH(0, 0, 20, 20));
  sy.setRefX(Lengthd(3, Lengthd::Unit::None));
  sy.setRefY(Lengthd(4, Lengthd::Unit::None));

  auto vw = doc.querySelector("#vw")->cast<SVGViewElement>();
  vw.setViewBox(Box2d::FromXYWH(5, 5, 50, 50));
  vw.setPreserveAspectRatio(PreserveAspectRatio::None());

  auto u = doc.querySelector("#u")->cast<SVGUseElement>();
  u.setHref("#mk");
  u.setX(Lengthd(5, Lengthd::Unit::Px));
  u.setY(Lengthd(6, Lengthd::Unit::Px));
  u.setWidth(Lengthd(12, Lengthd::Unit::Px));
  u.setHeight(Lengthd(14, Lengthd::Unit::Px));

  auto im = doc.querySelector("#im")->cast<SVGImageElement>();
  im.setHref("img.png");
  im.setX(Lengthd(3, Lengthd::Unit::Px));
  im.setY(Lengthd(4, Lengthd::Unit::Px));

  auto foEl = doc.querySelector("#fo_el")->cast<SVGForeignObjectElement>();
  foEl.setWidth(Lengthd(50, Lengthd::Unit::Px));
  foEl.setHeight(Lengthd(60, Lengthd::Unit::Px));

  auto styleEl = doc.querySelector("#style_el")->cast<SVGStyleElement>();
  styleEl.setMedia("screen");
  styleEl.setTitle("main");

  auto tx = doc.querySelector("#tx")->cast<SVGTextElement>();
  tx.setTextLength(Lengthd(60, Lengthd::Unit::Px));
  tx.setLengthAdjust(LengthAdjust::SpacingAndGlyphs);
  tx.setXList({Lengthd(5, Lengthd::Unit::Px), Lengthd(15, Lengthd::Unit::Px)});
  tx.setRotateList({10.0, 20.0});

  auto tp = doc.querySelector("#tp")->cast<SVGTextPathElement>();
  tp.setStartOffset(Lengthd(10, Lengthd::Unit::Percent));
  tp.setMethod(TextPathMethod::Stretch);
  tp.setSpacing(TextPathSpacing::Auto);
  tp.setSide(TextPathSide::Right);

  auto aEl = doc.querySelector("#a_el")->cast<SVGAElement>();
  aEl.setHref("#bottom");
  aEl.setTarget("_self");

  auto mp = doc.querySelector("#mp")->cast<SVGMPathElement>();
  mp.setHref("#tp_path");

  auto fl = doc.querySelector("#fl")->cast<SVGFilterElement>();
  fl.setFilterUnits(FilterUnits::UserSpaceOnUse);
  fl.setPrimitiveUnits(PrimitiveUnits::ObjectBoundingBox);
  fl.setX(Lengthd(0, Lengthd::Unit::Px));
  fl.setY(Lengthd(0, Lengthd::Unit::Px));
  fl.setWidth(Lengthd(80, Lengthd::Unit::Px));
  fl.setHeight(Lengthd(80, Lengthd::Unit::Px));

  auto fo = doc.querySelector("#fo")->cast<SVGFEOffsetElement>();
  fo.setOffset(3.0, 4.0);
  fo.setResult("off");

  auto fg = doc.querySelector("#fg")->cast<SVGFEGaussianBlurElement>();
  fg.setStdDeviation(1.5, 2.5);
  fg.setEdgeMode(FilterEdgeMode::Wrap);

  auto fb = doc.querySelector("#fb")->cast<SVGFEBlendElement>();
  fb.setMode(MixBlendMode::Multiply);

  auto fc = doc.querySelector("#fc")->cast<SVGFECompositeElement>();
  fc.setCompositeOperator(CompositeOperator::Arithmetic);
  fc.setK1(0.1);
  fc.setK2(0.2);

  auto box = doc.querySelector("#box")->cast<SVGGraphicsElement>();
  box.setClassName("cls");
  box.setStyle("fill: blue;");
  box.updateStyle("stroke: green;");
  box.setTransform(Transform2d::Translate(7, 8));
  ASSERT_TRUE(box.setRequiredExtensions(std::vector<RcString>{"ext1"}).has_value());
  ASSERT_TRUE(box.setSystemLanguage(std::vector<RcString>{"en", "fr"}).has_value());
  box.setId("box2");

  ExpectParity(doc, "all element families");

  // Verify clearing SVGAElement href clears xlink:href as well.
  SVGDocument xlinkDoc = ParseOrFail(
      R"(<svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink">)"
      R"(<a id="a" xlink:href="#old"/>)"
      R"(</svg>)");
  auto xlinkA = xlinkDoc.querySelector("#a")->cast<SVGAElement>();
  xlinkA.setHref(std::nullopt);
  EXPECT_FALSE(xlinkA.hasAttribute(xml::XMLQualifiedNameRef("href")));
  EXPECT_FALSE(xlinkA.hasAttribute(xml::XMLQualifiedNameRef("xlink", "href")));
  ExpectParity(xlinkDoc, "a clear xlink:href");
}

TEST(TypedSetterParityTests, Issue3679TextPathRefreshesAfterPathLengthSetter) {
  constexpr std::string_view kSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="160" height="80">)"
      R"(<defs><path id="p" d="M 10 50 L 150 50" pathLength="100"/></defs>)"
      R"(<text font-size="20" fill="black"><textPath href="#p" startOffset="50%">A</textPath></text>)"
      R"(</svg>)";

  SVGDocument edited = ParseOrFail(kSvg);
  Renderer renderer;
  renderer.draw(edited);

  auto p = edited.querySelector("#p")->cast<SVGPathElement>();
  p.setPathLength(200.0);
  ExpectParity(edited, "issue 3679 pathLength");

  SVGDocument fresh = ParseOrFail(edited.source());
  Renderer editedRenderer;
  editedRenderer.draw(edited);
  Renderer freshRenderer;
  freshRenderer.draw(fresh);
  editor::tests::CompareBitmapToBitmap(editedRenderer.takeSnapshot(), freshRenderer.takeSnapshot(),
                                       "issue_3679_pixels",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(TypedSetterParityTests, SetHrefNulloptClearsHrefAndXlinkHref) {
  auto expectCleared = [](SVGDocument& doc, SVGElement& element, std::string_view label,
                          bool hasHref) {
    EXPECT_FALSE(hasHref) << label;
    EXPECT_FALSE(element.hasAttribute(xml::XMLQualifiedNameRef("href"))) << label;
    EXPECT_FALSE(element.hasAttribute(xml::XMLQualifiedNameRef("xlink", "href"))) << label;
    const std::string source(doc.source());
    EXPECT_EQ(source.find("xlink:href"), std::string::npos) << label << ": " << source;
    EXPECT_EQ(source.find(" href="), std::string::npos) << label << ": " << source;
    ExpectParity(doc, label);
  };

  auto pixelAtCenter = [](SVGDocument& doc) {
    Renderer renderer;
    renderer.draw(doc);
    const RendererBitmap bitmap = renderer.takeSnapshot();
    const std::size_t idx = (static_cast<std::size_t>(bitmap.dimensions.y / 2) * bitmap.rowBytes) +
                            (static_cast<std::size_t>(bitmap.dimensions.x / 2) * 4u);
    return std::array<std::uint8_t, 4>{bitmap.pixels[idx], bitmap.pixels[idx + 1],
                                       bitmap.pixels[idx + 2], bitmap.pixels[idx + 3]};
  };

  for (const std::string_view attrs : {std::string_view(R"(xlink:href="#tmpl")"),
                                       std::string_view(R"(href="#tmpl" xlink:href="#tmpl")")}) {
    // Gradient: template provides the red stop.
    {
      const std::string svg =
          R"(<svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink" )"
          R"(width="20" height="20"><defs><linearGradient id="tmpl">)"
          R"(<stop offset="0" stop-color="red"/></linearGradient><linearGradient id="g" )" +
          std::string(attrs) +
          R"svg(/></defs><rect width="20" height="20" fill="url(#g)"/></svg>)svg";
      SVGDocument doc = ParseOrFail(svg);
      const auto before = pixelAtCenter(doc);
      EXPECT_EQ(before[0], 255u) << attrs;
      EXPECT_EQ(before[3], 255u) << attrs;

      auto grad = doc.querySelector("#g")->cast<SVGGradientElement>();
      grad.setHref(std::nullopt);
      expectCleared(doc, grad, "gradient", grad.href().has_value());
      const auto after = pixelAtCenter(doc);
      EXPECT_EQ(after[3], 0u) << attrs;
    }

    // Pattern: template provides the red tile.
    {
      const std::string svg =
          R"(<svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink" )"
          R"(width="20" height="20"><defs><pattern id="tmpl" width="10" height="10" )"
          R"(patternUnits="userSpaceOnUse"><rect width="10" height="10" fill="red"/></pattern>)"
          R"(<pattern id="p" )" +
          std::string(attrs) +
          R"svg(/></defs><rect width="20" height="20" fill="url(#p)"/></svg>)svg";
      SVGDocument doc = ParseOrFail(svg);
      const auto before = pixelAtCenter(doc);
      EXPECT_EQ(before[0], 255u) << attrs;
      EXPECT_EQ(before[3], 255u) << attrs;

      auto pat = doc.querySelector("#p")->cast<SVGPatternElement>();
      pat.setHref(std::nullopt);
      expectCleared(doc, pat, "pattern", pat.href().has_value());
      const auto after = pixelAtCenter(doc);
      EXPECT_EQ(after[3], 0u) << attrs;
    }

    // Filter: template provides the inherited href reference.
    {
      const std::string svg =
          R"(<svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink" )"
          R"(width="20" height="20"><defs><filter id="tmpl" x="0%" y="0%" width="100%" height="100%">)"
          R"(<feFlood flood-color="red"/></filter><filter id="f" )" +
          std::string(attrs) +
          R"svg(/></defs><rect width="20" height="20" fill="blue" filter="url(#f)"/></svg>)svg";
      SVGDocument doc = ParseOrFail(svg);
      auto fl = doc.querySelector("#f")->cast<SVGFilterElement>();
      ASSERT_EQ(fl.href(), "#tmpl") << attrs;
      fl.setHref(std::nullopt);
      expectCleared(doc, fl, "filter", fl.href().has_value());
    }

    // MPath: template reference cleared across both attributes.
    {
      const std::string svg =
          R"(<svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink">)"
          R"(<defs><path id="tmpl" d="M 0 0 L 10 10"/></defs>)"
          R"(<mpath id="mp" )" +
          std::string(attrs) + R"(/></svg>)";
      SVGDocument doc = ParseOrFail(svg);
      auto mp = doc.querySelector("#mp")->cast<SVGMPathElement>();
      ASSERT_EQ(mp.href(), "#tmpl") << attrs;
      mp.setHref(std::nullopt);
      expectCleared(doc, mp, "mpath", mp.href().has_value());
    }
  }
}

TEST(TypedSetterParityTests, ListAndPathSettersRejectOverLimitWithoutModifying) {
  // Polygon and Polyline: PointsListParser::kMaximumPoints.
  {
    SVGDocument doc =
        ParseOrFail(R"(<svg xmlns="http://www.w3.org/2000/svg"><polygon id="pg" points="1,2 3,4"/>)"
                    R"(<polyline id="pl" points="5,6 7,8"/></svg>)");
    std::vector<Vector2d> atLimit;
    atLimit.reserve(parser::PointsListParser::kMaximumPoints);
    for (std::size_t i = 0; i < parser::PointsListParser::kMaximumPoints; ++i) {
      atLimit.emplace_back(static_cast<double>(i % 100), static_cast<double>(i / 100));
    }
    std::vector<Vector2d> overLimit = atLimit;
    overLimit[0] = Vector2d(999.0, 999.0);
    overLimit.emplace_back(1.0, 2.0);

    auto pg = doc.querySelector("#pg")->cast<SVGPolygonElement>();
    pg.setPoints(atLimit);
    EXPECT_EQ(pg.points().size(), parser::PointsListParser::kMaximumPoints);
    const Vector2d pgFirstBefore = pg.points().front();
    pg.setPoints(overLimit);
    EXPECT_EQ(pg.points().size(), parser::PointsListParser::kMaximumPoints);
    EXPECT_EQ(pg.points().front(), pgFirstBefore);

    auto pl = doc.querySelector("#pl")->cast<SVGPolylineElement>();
    pl.setPoints(atLimit);
    EXPECT_EQ(pl.points().size(), parser::PointsListParser::kMaximumPoints);
    const Vector2d plFirstBefore = pl.points().front();
    pl.setPoints(overLimit);
    EXPECT_EQ(pl.points().size(), parser::PointsListParser::kMaximumPoints);
    EXPECT_EQ(pl.points().front(), plFirstBefore);
  }

  // Text positioning lists: ListParser::kMaximumItems.
  {
    SVGDocument doc = ParseOrFail(
        R"(<svg xmlns="http://www.w3.org/2000/svg"><text id="tx" x="1" rotate="5">hi</text></svg>)");
    auto tx = doc.querySelector("#tx")->cast<SVGTextElement>();

    SmallVector<Lengthd, 1> lengthsAtLimit;
    SmallVector<double, 1> rotatesAtLimit;
    for (std::size_t i = 0; i < parser::ListParser::kMaximumItems; ++i) {
      lengthsAtLimit.push_back(Lengthd(static_cast<double>(i % 50), Lengthd::Unit::Px));
      rotatesAtLimit.push_back(static_cast<double>(i % 360));
    }
    SmallVector<Lengthd, 1> lengthsOverLimit = lengthsAtLimit;
    lengthsOverLimit[0] = Lengthd(999.0, Lengthd::Unit::Px);
    lengthsOverLimit.push_back(Lengthd(9.0, Lengthd::Unit::Px));
    SmallVector<double, 1> rotatesOverLimit = rotatesAtLimit;
    rotatesOverLimit[0] = 777.0;
    rotatesOverLimit.push_back(9.0);

    tx.setXList(SmallVector<Lengthd, 1>(lengthsAtLimit));
    EXPECT_EQ(tx.xList().size(), parser::ListParser::kMaximumItems);
    const Lengthd xFirstBefore = tx.xList().front();
    tx.setXList(std::move(lengthsOverLimit));
    EXPECT_EQ(tx.xList().size(), parser::ListParser::kMaximumItems);
    EXPECT_EQ(tx.xList().front(), xFirstBefore);

    tx.setRotateList(SmallVector<double, 1>(rotatesAtLimit));
    EXPECT_EQ(tx.rotateList().size(), parser::ListParser::kMaximumItems);
    const double rotateFirstBefore = tx.rotateList().front();
    tx.setRotateList(std::move(rotatesOverLimit));
    EXPECT_EQ(tx.rotateList().size(), parser::ListParser::kMaximumItems);
    EXPECT_DOUBLE_EQ(tx.rotateList().front(), rotateFirstBefore);
  }

  // Path::setSpline: PathParser::kMaximumCommands and kMaximumPoints.
  {
    SVGDocument doc = ParseOrFail(
        R"(<svg xmlns="http://www.w3.org/2000/svg"><path id="p" d="M 1 2 L 3 4"/></svg>)");
    auto p = doc.querySelector("#p")->cast<SVGPathElement>();
    const RcString initialD = p.d();

    PathBuilder tooManyCommands;
    tooManyCommands.moveTo(Vector2d(0.0, 0.0));
    for (std::size_t i = 0; i < parser::PathParser::kMaximumCommands; ++i) {
      tooManyCommands.lineTo(Vector2d(static_cast<double>(i % 10), 1.0));
    }
    p.setSpline(tooManyCommands.build());
    EXPECT_EQ(p.d(), initialD);

    PathBuilder tooManyPoints;
    tooManyPoints.moveTo(Vector2d(0.0, 0.0));
    const std::size_t curvesNeeded = (parser::PathParser::kMaximumPoints / 3u) + 1u;
    for (std::size_t i = 0; i < curvesNeeded; ++i) {
      tooManyPoints.curveTo(Vector2d(1.0, 2.0), Vector2d(3.0, 4.0), Vector2d(5.0, 6.0));
    }
    p.setSpline(tooManyPoints.build());
    EXPECT_EQ(p.d(), initialD);
  }
}

TEST(TypedSetterParityTests, NumericSettersRejectNonFiniteValuesWithoutModifying) {
  const double kNaN = std::numeric_limits<double>::quiet_NaN();
  const double kInf = std::numeric_limits<double>::infinity();

  SVGDocument doc = ParseOrFail(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">)svg"
      R"svg(<defs>)svg"
      R"svg(<linearGradient id="lg" gradientTransform="translate(2 3)">)svg"
      R"svg(<stop id="st" offset="0.25" stop-color="red" stop-opacity="0.5"/>)svg"
      R"svg(</linearGradient>)svg"
      R"svg(<pattern id="pt" patternTransform="scale(2 3)"/>)svg"
      R"svg(<marker id="mk" orient="30"/>)svg"
      R"svg(<filter id="fl"><feOffset id="fo" x="10%" y="10%" width="80%" height="80%"/></filter>)svg"
      R"svg(</defs>)svg"
      R"svg(<circle id="c" cx="10" cy="20" r="15"/>)svg"
      R"svg(<polygon id="pg" points="0,0 10,0 10,10"/>)svg"
      R"svg(<text id="tx" x="1 2 3" rotate="10 20 30">abc</text>)svg"
      R"svg(<g id="grp" transform="translate(4 5)"/>)svg"
      R"svg(<path id="p" d="M 0 0 L 10 10"/>)svg"
      R"svg(</svg>)svg");

  auto root = doc.svgElement();
  const std::optional<Box2d> beforeViewBox = root.viewBox();
  root.setViewBox(Box2d::FromXYWH(0, 0, kNaN, 100));
  EXPECT_EQ(root.viewBox(), beforeViewBox);
  root.setViewBox(Box2d::FromXYWH(0, 0, kInf, 100));
  EXPECT_EQ(root.viewBox(), beforeViewBox);
  root.setViewBox(Box2d(Vector2d(-1e308, 0.0), Vector2d(1e308, 100.0)));
  EXPECT_EQ(root.viewBox(), beforeViewBox);

  auto fo = doc.querySelector("#fo")->cast<SVGFEOffsetElement>();
  const Lengthd beforeFoX = fo.x();
  fo.setX(Lengthd(kNaN, Lengthd::Unit::Percent));
  EXPECT_EQ(fo.x(), beforeFoX);
  fo.setX(Lengthd(kInf, Lengthd::Unit::Percent));
  EXPECT_EQ(fo.x(), beforeFoX);

  auto c = doc.querySelector("#c")->cast<SVGCircleElement>();
  const Lengthd beforeR = c.r();
  c.setR(Lengthd(kNaN, Lengthd::Unit::Px));
  EXPECT_EQ(c.r(), beforeR);
  c.setR(Lengthd(kInf, Lengthd::Unit::Px));
  EXPECT_EQ(c.r(), beforeR);

  auto pg = doc.querySelector("#pg")->cast<SVGPolygonElement>();
  const std::vector<Vector2d> beforePoints = pg.points();
  pg.setPoints({Vector2d(1, 2), Vector2d(kNaN, 4), Vector2d(5, 6)});
  EXPECT_EQ(pg.points(), beforePoints);
  pg.setPoints({Vector2d(1, 2), Vector2d(3, kInf), Vector2d(5, 6)});
  EXPECT_EQ(pg.points(), beforePoints);

  auto tx = doc.querySelector("#tx")->cast<SVGTextElement>();
  const SmallVector<double, 1> beforeRotate = tx.rotateList();
  tx.setRotateList({10.0, kNaN, 30.0});
  EXPECT_THAT(tx.rotateList(), testing::ElementsAreArray(beforeRotate));
  tx.setRotateList({10.0, kInf, 30.0});
  EXPECT_THAT(tx.rotateList(), testing::ElementsAreArray(beforeRotate));

  const SmallVector<Lengthd, 1> beforeX = tx.xList();
  tx.setXList({Lengthd(1, Lengthd::Unit::Px), Lengthd(kNaN, Lengthd::Unit::Px),
               Lengthd(3, Lengthd::Unit::Px)});
  EXPECT_THAT(tx.xList(), testing::ElementsAreArray(beforeX));
  tx.setXList({Lengthd(1, Lengthd::Unit::Px), Lengthd(kInf, Lengthd::Unit::Px),
               Lengthd(3, Lengthd::Unit::Px)});
  EXPECT_THAT(tx.xList(), testing::ElementsAreArray(beforeX));

  auto mk = doc.querySelector("#mk")->cast<SVGMarkerElement>();
  const MarkerOrient beforeOrient = mk.orient();
  mk.setOrient(MarkerOrient::AngleRadians(kNaN));
  EXPECT_EQ(mk.orient(), beforeOrient);
  mk.setOrient(MarkerOrient::AngleRadians(kInf));
  EXPECT_EQ(mk.orient(), beforeOrient);

  auto grp = doc.querySelector("#grp")->cast<SVGGraphicsElement>();
  const Transform2d beforeTransform = grp.transform();
  Transform2d badTransform;
  badTransform.data[4] = kNaN;
  grp.setTransform(badTransform);
  EXPECT_EQ(grp.transform(), beforeTransform);
  badTransform.data[4] = kInf;
  grp.setTransform(badTransform);
  EXPECT_EQ(grp.transform(), beforeTransform);

  auto lg = doc.querySelector("#lg")->cast<SVGGradientElement>();
  const Transform2d beforeGradTransform = lg.gradientTransform();
  lg.setGradientTransform(badTransform);
  EXPECT_EQ(lg.gradientTransform(), beforeGradTransform);

  auto pt = doc.querySelector("#pt")->cast<SVGPatternElement>();
  const Transform2d beforePatTransform = pt.patternTransform();
  pt.setPatternTransform(badTransform);
  EXPECT_EQ(pt.patternTransform(), beforePatTransform);

  auto st = doc.querySelector("#st")->cast<SVGStopElement>();
  const float beforeOffset = st.offset();
  const double beforeOpacity = st.stopOpacity();
  st.setOffset(static_cast<float>(kNaN));
  EXPECT_FLOAT_EQ(st.offset(), beforeOffset);
  st.setOffset(static_cast<float>(kInf));
  EXPECT_FLOAT_EQ(st.offset(), beforeOffset);
  st.setStopOpacity(kNaN);
  EXPECT_DOUBLE_EQ(st.stopOpacity(), beforeOpacity);
  st.setStopOpacity(kInf);
  EXPECT_DOUBLE_EQ(st.stopOpacity(), beforeOpacity);

  auto p = doc.querySelector("#p")->cast<SVGPathElement>();
  const RcString beforeD = p.d();
  p.setSpline(PathBuilder().moveTo(Vector2d(0, 0)).lineTo(Vector2d(kInf, 5)).build());
  EXPECT_EQ(p.d(), beforeD);
}

TEST(TypedSetterParityTests, AttributePayloadBudgetRejectsOversizedEditsBeforeMutation) {
  // 1x1 semi-transparent red PNG as a data URL.
  constexpr std::string_view kRedPixelDataUrl =
      "data:image/png;base64,"
      "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJg"
      "gg==";
  SVGDocument doc = ParseOrFail(
      std::string(R"(<svg xmlns="http://www.w3.org/2000/svg" width="10" height="10">)") +
      R"(<image id="im" width="10" height="10" href=")" + std::string(kRedPixelDataUrl) +
      R"("/></svg>)");

  auto pixelAtCenter = [](SVGDocument& document) {
    Renderer renderer;
    renderer.draw(document);
    const RendererBitmap bitmap = renderer.takeSnapshot();
    const std::size_t idx = (static_cast<std::size_t>(bitmap.dimensions.y / 2) * bitmap.rowBytes) +
                            (static_cast<std::size_t>(bitmap.dimensions.x / 2) * 4u);
    return std::array<std::uint8_t, 4>{bitmap.pixels[idx], bitmap.pixels[idx + 1],
                                       bitmap.pixels[idx + 2], bitmap.pixels[idx + 3]};
  };

  auto image = doc.querySelector("#im")->cast<SVGImageElement>();
  const RcString sourceBefore(doc.source());
  const std::optional<RcString> attrBefore = image.getAttribute("href");
  const RcString hrefBefore = image.href();
  const auto pixelBefore = pixelAtCenter(doc);
  EXPECT_EQ(pixelBefore[0], 255u);
  EXPECT_GT(pixelBefore[3], 0u);

  const std::string twoMiBDataUrl = "data:image/png;base64," + std::string(2u * 1024u * 1024u, 'A');
  const Expected<void, DomError> err = image.setAttribute("href", twoMiBDataUrl);
  ASSERT_FALSE(err.has_value());
  EXPECT_EQ(err.error().type, DomErrorType::OperationError);
  EXPECT_EQ(doc.source(), sourceBefore);
  EXPECT_EQ(image.getAttribute("href"), attrBefore);
  EXPECT_EQ(image.href(), hrefBefore);
  EXPECT_EQ(pixelAtCenter(doc), pixelBefore);

  image.setHref(std::string_view(twoMiBDataUrl));
  EXPECT_EQ(doc.source(), sourceBefore);
  EXPECT_EQ(image.getAttribute("href"), attrBefore);
  EXPECT_EQ(image.href(), hrefBefore);
  EXPECT_EQ(pixelAtCenter(doc), pixelBefore);

  // Find the exact maximum accepted `data-pad` size under the default 64 MiB payload budget.
  std::size_t lo = 900u * 1024u;
  std::size_t hi = 1048576u;
  while (lo < hi) {
    const std::size_t mid = lo + (hi - lo + 1u) / 2u;
    const std::string candidate(mid, 'x');
    if (image.setAttribute("data-pad", candidate).has_value()) {
      lo = mid;
    } else {
      hi = mid - 1u;
    }
  }
  const std::string maxAccepted(lo, 'x');
  ASSERT_TRUE(image.setAttribute("data-pad", maxAccepted).has_value());
  ASSERT_EQ(image.getAttribute("data-pad")->size(), lo);

  // One byte above the limit must fail without changing the existing attribute.
  const std::string oneOver(lo + 1u, 'y');
  const Expected<void, DomError> overErr = image.setAttribute("data-pad", oneOver);
  ASSERT_FALSE(overErr.has_value());
  EXPECT_EQ(overErr.error().type, DomErrorType::OperationError);
  EXPECT_EQ(image.getAttribute("data-pad")->size(), lo);

  // Shrinking at the limit must succeed.
  ASSERT_TRUE(image.setAttribute("data-pad", "small").has_value());
  EXPECT_EQ(image.getAttribute("data-pad"), RcString("small"));

  // Restoring to the exact limit and removing must succeed.
  ASSERT_TRUE(image.setAttribute("data-pad", maxAccepted).has_value());
  image.removeAttribute("data-pad");
  EXPECT_FALSE(image.hasAttribute("data-pad"));
}

}  // namespace
}  // namespace donner::svg::tests
