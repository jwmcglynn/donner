/// @file
/// Renders the `svg_video` example's animated clip with Donner and writes the frames as a Y4M
/// stream for an AV1 encoder. `examples/video/make_clip.sh` runs it and records the encoder
/// command; the committed clip is its output.
///
/// ```sh
/// bazel run //examples:svg_video_clip_frames -- examples/video/clip.svg frames.y4m
/// ```

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "donner/base/FileUtils.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/TerminalEscape.h"
#include "donner/svg/SVG.h"
#include "donner/svg/renderer/Renderer.h"
#include "examples/svg_video_media.h"

namespace {

constexpr int kFramesPerSecond = 24;
constexpr int kFrameCount = 48;  // Two seconds, one loop of the clip's animations.

std::optional<donner::svg::SVGDocument> LoadDocument(const char* path) {
  auto file =
      donner::ReadFileBounded(path, donner::svg::parser::SVGParser::kDefaultMaximumInputSize);
  const auto* source = std::get_if<std::string>(&file);
  if (source == nullptr) {
    std::cerr << donner::FileReadErrorMessage(std::get<donner::FileReadError>(file)) << ": "
              << donner::EscapeTerminalText(path) << "\n";
    return std::nullopt;
  }
  donner::ParseWarningSink warnings;
  auto parsed = donner::svg::parser::SVGParser::ParseSVG(*source, warnings);
  if (parsed.hasError()) {
    std::ostringstream diagnostic;
    diagnostic << parsed.error();
    std::cerr << "Parse error: " << donner::EscapeTerminalText(diagnostic.str()) << "\n";
    return std::nullopt;
  }
  return std::move(parsed.result());
}

/// Renders \p frame of \p document and appends it to the Y4M stream \p out, writing the stream
/// header before the first frame. @return False if the frame did not render at an even size.
bool WriteFrame(std::ofstream& out, donner::svg::Renderer& renderer,
                donner::svg::SVGDocument& document, int frame) {
  document.setTime(static_cast<double>(frame) / kFramesPerSecond);
  renderer.draw(document);
  const donner::svg::RendererBitmap bitmap = renderer.takeSnapshot();
  if (bitmap.empty() || bitmap.dimensions.x % 2 != 0 || bitmap.dimensions.y % 2 != 0) {
    std::cerr << "Frame " << frame << " did not render at an even size\n";
    return false;
  }
  const donner::example::DecodedPicture picture = donner::example::ConvertToBt709Yuv420(bitmap);
  if (frame == 0) {
    out << "YUV4MPEG2 W" << bitmap.dimensions.x << " H" << bitmap.dimensions.y << " F"
        << kFramesPerSecond << ":1 Ip A1:1 C420jpeg XCOLORRANGE=LIMITED\n";
  }
  out << "FRAME\n";
  for (const std::vector<std::uint8_t>* plane : {&picture.y, &picture.u, &picture.v}) {
    out.write(reinterpret_cast<const char*>(plane->data()),
              static_cast<std::streamsize>(plane->size()));
  }
  return true;
}

}  // namespace

int main(int argc, char* argv[]) {
  if (const char* workingDirectory = std::getenv("BUILD_WORKING_DIRECTORY")) {
    std::filesystem::current_path(workingDirectory);
  }
  if (argc != 3) {
    std::cerr << "USAGE: svg_video_clip_frames <clip.svg> <output.y4m>\n";
    return 1;
  }
  std::optional<donner::svg::SVGDocument> loaded = LoadDocument(argv[1]);
  if (!loaded) {
    return 1;
  }
  donner::svg::SVGDocument& document = *loaded;

  std::ofstream out(argv[2], std::ios::binary);
  if (!out) {
    std::cerr << "Cannot write " << donner::EscapeTerminalText(argv[2]) << "\n";
    return 1;
  }
  donner::svg::Renderer renderer;
  for (int frame = 0; frame < kFrameCount; ++frame) {
    if (!WriteFrame(out, renderer, document, frame)) {
      return 1;
    }
  }
  out.close();
  if (!out) {
    std::cerr << "Writing " << donner::EscapeTerminalText(argv[2]) << " failed\n";
    return 1;
  }
  std::cout << "Wrote " << kFrameCount << " frames at " << kFramesPerSecond << " fps\n";
  return 0;
}
