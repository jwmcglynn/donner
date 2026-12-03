#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>

#include "donner/base/ParseWarningSink.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGGeometryElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/RendererImageIO.h"
#include "donner/svg/resources/FontManager.h"

namespace {

std::string ReplaceOnce(std::string text, std::string_view from, std::string_view to) {
  const size_t pos = text.find(from);
  if (pos != std::string::npos) {
    text.replace(pos, from.size(), to);
  }
  return text;
}

std::string FormatPx(double px) {
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.4fpx", px);
  return std::string(buf);
}

struct CliOptions {
  std::string svgPath;
  std::string pngOut;
  std::string fullPngOut;
  std::string jsonOut;
  std::string svgOut;
  std::string insetOverride;
  std::string iconOverride;
  std::string labelOverride;
};

CliOptions ParseArgs(int argc, char** argv) {
  CliOptions opts;
  for (int i = 1; i + 1 < argc; i += 2) {
    const std::string_view arg(argv[i]);
    const std::string val(argv[i + 1]);
    if (arg == "--svg") {
      opts.svgPath = val;
    } else if (arg == "--png-out") {
      opts.pngOut = val;
    } else if (arg == "--json-out") {
      opts.jsonOut = val;
    } else if (arg == "--full-png-out") {
      opts.fullPngOut = val;
    } else if (arg == "--svg-out") {
      opts.svgOut = val;
    } else if (arg == "--inset") {
      opts.insetOverride = val;
    } else if (arg == "--icon") {
      opts.iconOverride = val;
    } else if (arg == "--label") {
      opts.labelOverride = val;
    }
  }
  return opts;
}

bool WriteFullPng(donner::svg::SVGDocument& doc, const std::string& pngOut,
                  donner::Vector2i& outDimensions) {
  donner::svg::Renderer renderer;
  renderer.draw(doc);
  const donner::svg::RendererBitmap bitmap = renderer.takeSnapshot();
  if (bitmap.empty()) {
    std::cerr << "Full fixture rendered bitmap is empty\n";
    return false;
  }
  auto* manager = doc.unsafeRegistry().ctx().find<donner::svg::FontManager>();
  if (!manager || !manager->hasFamily("PillSans") || !manager->findFont("PillSans")) {
    std::cerr << "Embedded PillSans font was not loaded by Donner\n";
    return false;
  }
  outDimensions = bitmap.dimensions;
  return donner::svg::RendererImageIO::writeRgbaPixelsToPngFile(
      pngOut.c_str(), bitmap.pixels, bitmap.dimensions.x, bitmap.dimensions.y, bitmap.rowBytes / 4);
}

std::string ApplyOverrides(std::string source, const CliOptions& opts) {
  if (!opts.insetOverride.empty()) {
    source = ReplaceOnce(source, "--inset: 8px;", "--inset: " + opts.insetOverride + ";");
  }
  if (!opts.iconOverride.empty()) {
    source =
        ReplaceOnce(source, R"(data-icon="leading")", "data-icon=\"" + opts.iconOverride + "\"");
  }
  if (!opts.labelOverride.empty()) {
    source = ReplaceOnce(source, ">Continue</text>", ">" + opts.labelOverride + "</text>");
  }
  return source;
}

bool RefreshLabelAdvance(donner::svg::SVGDocument& doc, std::string& source,
                         donner::ParseWarningSink& warnings) {
  auto labelEl = doc.querySelector("#label");
  if (!labelEl.has_value()) {
    return true;
  }
  const double adv = labelEl->cast<donner::svg::SVGTextElement>().getComputedTextLength();
  const std::string_view prefix = "--label-advance: ";
  const size_t start = source.find(prefix);
  const size_t semi =
      start != std::string::npos ? source.find(';', start + prefix.size()) : std::string::npos;
  if (start == std::string::npos || semi == std::string::npos) {
    return true;
  }
  source.replace(start, semi - start, std::string(prefix) + FormatPx(adv));
  auto reparsed = donner::svg::parser::SVGParser::ParseSVG(source, warnings);
  if (reparsed.hasError()) {
    std::cerr << "Reparse failed: " << reparsed.error().reason << "\n";
    return false;
  }
  doc = std::move(reparsed.result());
  return true;
}

bool WriteShapeOnlyPng(const std::string& source, const std::string& pngOut,
                       donner::ParseWarningSink& warnings, donner::Vector2i& outDimensions) {
  const std::string shapeSource = ReplaceOnce(source, "#label {", "#label { visibility: hidden;");
  auto parsed = donner::svg::parser::SVGParser::ParseSVG(shapeSource, warnings);
  if (parsed.hasError()) {
    std::cerr << "Shape-only ParseSVG failed: " << parsed.error().reason << "\n";
    return false;
  }
  donner::svg::Renderer renderer;
  renderer.draw(parsed.result());
  const donner::svg::RendererBitmap bitmap = renderer.takeSnapshot();
  if (bitmap.empty()) {
    std::cerr << "Shape-only rendered bitmap is empty\n";
    return false;
  }
  outDimensions = bitmap.dimensions;
  if (!donner::svg::RendererImageIO::writeRgbaPixelsToPngFile(
          pngOut.c_str(), bitmap.pixels, bitmap.dimensions.x, bitmap.dimensions.y,
          bitmap.rowBytes / 4)) {
    std::cerr << "Failed to write PNG: " << pngOut << "\n";
    return false;
  }
  return true;
}

bool WriteOracleOutputs(donner::svg::SVGDocument& doc, const std::string& source,
                        const CliOptions& opts, donner::ParseWarningSink& warnings) {
  donner::Vector2i dimensions;
  donner::Vector2i fullDimensions;
  if (!WriteFullPng(doc, opts.fullPngOut, fullDimensions)) {
    return false;
  }
  if (!WriteShapeOnlyPng(source, opts.pngOut, warnings, dimensions)) {
    return false;
  }
  if (dimensions != fullDimensions) {
    std::cerr << "Shape-only and full fixture dimensions differ\n";
    return false;
  }

  const auto pillBox =
      doc.querySelector("#pill")->cast<donner::svg::SVGGeometryElement>().worldBounds().value();
  const auto icon = doc.querySelector("#icon");
  const bool iconVisible =
      icon.has_value() && icon->getComputedStyle().display.get() != donner::svg::Display::None;
  const auto iconBox = doc.querySelector("#icon-disc")
                           ->cast<donner::svg::SVGGeometryElement>()
                           .worldBounds()
                           .value();
  const auto arrowBox = doc.querySelector("#icon path")
                            ->cast<donner::svg::SVGGeometryElement>()
                            .worldBounds()
                            .value();
  const auto labelEl = doc.querySelector("#label")->cast<donner::svg::SVGTextElement>();
  const auto labelBox = labelEl.elementFromWorld().transformBox(labelEl.objectBoundingBox());
  const double labelAdvance = labelEl.getComputedTextLength();
  const double expectedLabelAdvance = opts.labelOverride.empty() ? 63.6016 : 98.5859;
  if (std::abs(labelAdvance - expectedLabelAdvance) > 0.0001) {
    std::cerr << "PillSans label advance changed: expected " << expectedLabelAdvance << ", got "
              << labelAdvance << "\n";
    return false;
  }

  std::ofstream outJson(opts.jsonOut);
  outJson << "{\n"
          << "  \"canvasWidth\": " << dimensions.x << ",\n"
          << "  \"canvasHeight\": " << dimensions.y << ",\n"
          << "  \"pillWidth\": " << pillBox.width() << ",\n"
          << "  \"pillHeight\": " << pillBox.height() << ",\n"
          << "  \"iconVisible\": " << (iconVisible ? "true" : "false") << ",\n"
          << "  \"iconX\": " << iconBox.topLeft.x << ",\n"
          << "  \"iconY\": " << iconBox.topLeft.y << ",\n"
          << "  \"iconWidth\": " << iconBox.width() << ",\n"
          << "  \"iconHeight\": " << iconBox.height() << ",\n"
          << "  \"arrowX\": " << arrowBox.topLeft.x << ",\n"
          << "  \"arrowY\": " << arrowBox.topLeft.y << ",\n"
          << "  \"arrowWidth\": " << arrowBox.width() << ",\n"
          << "  \"arrowHeight\": " << arrowBox.height() << ",\n"
          << "  \"labelX\": " << labelBox.topLeft.x << ",\n"
          << "  \"labelY\": " << labelBox.topLeft.y << ",\n"
          << "  \"labelWidth\": " << labelBox.width() << ",\n"
          << "  \"labelHeight\": " << labelBox.height() << ",\n"
          << "  \"labelAdvance\": " << labelAdvance << "\n"
          << "}\n";
  return outJson.good();
}

bool WriteOptionalSvgOut(const std::string& svgOut, const std::string& source) {
  if (svgOut.empty()) {
    return true;
  }
  std::ofstream outSvg(svgOut);
  outSvg << source;
  if (!outSvg.good()) {
    std::cerr << "Failed to write SVG out: " << svgOut << "\n";
    return false;
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  const CliOptions opts = ParseArgs(argc, argv);
  if (opts.svgPath.empty() || opts.pngOut.empty() || opts.fullPngOut.empty() ||
      opts.jsonOut.empty()) {
    std::cerr << "Usage: optical_pill_browser_oracle_helper --svg <in.svg> --png-out <out.png> "
                 "--full-png-out <out.png> --json-out <out.json> [--svg-out <out.svg>] "
                 "[--inset <val>] [--icon <val>] [--label <text>]\n";
    return 2;
  }

  std::ifstream in(opts.svgPath);
  if (!in.is_open()) {
    std::cerr << "Failed to open SVG: " << opts.svgPath << "\n";
    return 1;
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  std::string source = ApplyOverrides(buffer.str(), opts);

  donner::ParseWarningSink warnings = donner::ParseWarningSink::Disabled();
  auto parsed = donner::svg::parser::SVGParser::ParseSVG(source, warnings);
  if (parsed.hasError()) {
    std::cerr << "ParseSVG failed: " << parsed.error().reason << "\n";
    return 1;
  }
  donner::svg::SVGDocument doc = std::move(parsed.result());

  if (!opts.labelOverride.empty() && !RefreshLabelAdvance(doc, source, warnings)) {
    return 1;
  }
  if (!WriteOptionalSvgOut(opts.svgOut, source)) {
    return 1;
  }
  return WriteOracleOutputs(doc, source, opts, warnings) ? 0 : 1;
}
