/**
 * @example svg_video.cc Play a video inside an SVG through `foreignObject`
 * @details Loads an SVG player with a decorative frame around a `<foreignObject>`, decodes an AV1
 * clip from an IVF file, binds each decoded frame to the element with
 * `SVGForeignObjectElement::setRenderTarget`, and renders. The `<foreignObject>` sits in a
 * `<switch>` ahead of a fallback that shows wherever no host supplies content.
 *
 * Headless, the default, renders every frame and writes PNGs for the chosen ones; it exits
 * non-zero if the clip cannot be read or decoded or a frame cannot be bound or saved. With
 * `--config=geode`, `--window` plays the clip in a window through the GPU path instead: the host
 * uploads each decoded frame into a texture it owns, lends it with `geode::WrapHostTexture`, and
 * reuses textures as their leases retire.
 *
 * ```sh
 * bazel run //examples:svg_video -- --png-frames=0,24 \
 *     examples/video/player.svg examples/video/clip.ivf
 * bazel run --config=geode //examples:svg_video -- --window \
 *     examples/video/player.svg examples/video/clip.ivf
 * ```
 *
 * The decoder is dav1d, an example-only dependency; `--notice` prints its license notice with
 * Donner's.
 */

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "donner/base/FileUtils.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/TerminalEscape.h"
#include "donner/svg/SVG.h"
#include "donner/svg/SVGForeignObjectElement.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/RendererImageIO.h"
#include "embedded/svg_video_notice_embedded.h"
#include "examples/svg_video_media.h"

#ifdef DONNER_EXAMPLE_VIDEO_WINDOW
#include <cmath>

#include "donner/gpu/Device.h"
#include "donner/svg/renderer/GeodeHostTexture.h"
#include "donner/svg/renderer/RendererGeode.h"
#include "donner/svg/renderer/geode/GeodeDevice.h"
#include "examples/geode_embed_surface.h"

extern "C" {
#include "GLFW/glfw3.h"
}
#endif

namespace {

using donner::svg::RendererBitmap;

/// Largest clip file the example reads.
constexpr std::size_t kMaxClipBytes = 64u * 1024u * 1024u;

struct Options {
  std::string playerPath;
  std::string clipPath;
  std::string outDir = ".";
  std::set<int> pngFrames = {0};
  bool window = false;
  bool oneFrame = false;
};

std::optional<std::set<int>> ParseFrameList(std::string_view list) {
  std::set<int> frames;
  while (!list.empty()) {
    const std::size_t comma = list.find(',');
    const std::string_view item = list.substr(0, comma);
    int value = 0;
    const auto [end, error] = std::from_chars(item.data(), item.data() + item.size(), value);
    if (error != std::errc() || end != item.data() + item.size() || value < 0) {
      return std::nullopt;
    }
    frames.insert(value);
    list = comma == std::string_view::npos ? std::string_view() : list.substr(comma + 1);
  }
  return frames;
}

std::optional<Options> ParseOptions(int argc, char* argv[]) {
  Options options;
  // Under `bazel test`, PNGs go where the test's outputs are kept.
  if (const char* testOutputs = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR")) {
    options.outDir = testOutputs;
  }
  std::vector<std::string_view> positional;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg.starts_with("--png-frames=")) {
      std::optional<std::set<int>> frames = ParseFrameList(arg.substr(13));
      if (!frames) {
        return std::nullopt;
      }
      options.pngFrames = std::move(*frames);
    } else if (arg.starts_with("--out-dir=")) {
      options.outDir = std::string(arg.substr(10));
    } else if (arg == "--window") {
      options.window = true;
    } else if (arg == "--one-frame") {
      options.oneFrame = true;
    } else if (arg.starts_with("--")) {
      return std::nullopt;
    } else {
      positional.push_back(arg);
    }
  }
  if (positional.size() != 2) {
    return std::nullopt;
  }
  options.playerPath = std::string(positional[0]);
  options.clipPath = std::string(positional[1]);
  return options;
}

std::optional<std::string> ReadFile(const std::string& path, std::size_t maximumSize) {
  donner::FileReadResult file = donner::ReadFileBounded(path, maximumSize);
  if (const auto* contents = std::get_if<std::string>(&file)) {
    return std::move(*contents);
  }
  std::cerr << donner::FileReadErrorMessage(std::get<donner::FileReadError>(file)) << ": "
            << donner::EscapeTerminalText(path) << "\n";
  return std::nullopt;
}

std::optional<donner::svg::SVGDocument> LoadPlayer(const std::string& path) {
  std::optional<std::string> source =
      ReadFile(path, donner::svg::parser::SVGParser::kDefaultMaximumInputSize);
  if (!source) {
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

/// The clip's frames as RGBA bitmaps, and its frame rate.
struct Clip {
  std::vector<RendererBitmap> frames;
  double framesPerSecond = 0.0;
};

//! [decode_clip]
std::optional<Clip> DecodeClip(const std::string& bytes) {
  const std::span<const std::uint8_t> data(reinterpret_cast<const std::uint8_t*>(bytes.data()),
                                           bytes.size());
  donner::example::IvfParseResult parsed = donner::example::ParseIvf(data);
  if (const auto* error = std::get_if<std::string>(&parsed)) {
    std::cerr << "Invalid IVF file: " << *error << "\n";
    return std::nullopt;
  }
  const donner::example::IvfFile& ivf = std::get<donner::example::IvfFile>(parsed);
  if (ivf.fourcc != "AV01") {
    std::cerr << "The clip is not AV1\n";
    return std::nullopt;
  }
  std::unique_ptr<donner::example::VideoDecoder> decoder =
      donner::example::CreateAv1Decoder(ivf.dimensions);
  std::vector<donner::example::DecodedPicture> pictures;
  bool decoded = decoder != nullptr;
  for (std::size_t i = 0; decoded && i < ivf.frames.size(); ++i) {
    decoded = decoder->decode(ivf.frames[i], pictures);
  }
  if (!decoded || !decoder->flush(pictures) || pictures.size() != ivf.frames.size()) {
    std::cerr << "The clip could not be decoded\n";
    return std::nullopt;
  }
  Clip clip;
  clip.framesPerSecond = static_cast<double>(ivf.rateNumerator) / ivf.rateDenominator;
  for (const donner::example::DecodedPicture& picture : pictures) {
    clip.frames.push_back(donner::example::ConvertToRgba(picture));
  }
  return clip;
}
//! [decode_clip]

std::optional<donner::svg::SVGForeignObjectElement> VideoElement(
    donner::svg::SVGDocument& document) {
  std::optional<donner::svg::SVGElement> element = document.querySelector("#video");
  if (!element || !element->isa<donner::svg::SVGForeignObjectElement>()) {
    std::cerr << "The player has no <foreignObject id=\"video\">\n";
    return std::nullopt;
  }
  return element->cast<donner::svg::SVGForeignObjectElement>();
}

int RunHeadless(donner::svg::SVGDocument& document, const Clip& clip, const Options& options) {
  std::optional<donner::svg::SVGForeignObjectElement> video = VideoElement(document);
  if (!video) {
    return 1;
  }
  donner::svg::Renderer renderer;
  //! [bind_frame]
  for (std::size_t index = 0; index < clip.frames.size(); ++index) {
    // The element keeps the frame until the next one replaces it; each draw shows the bound frame.
    if (!video->setRenderTarget(donner::svg::RendererImage(clip.frames[index]))) {
      std::cerr << "Frame " << index << " was refused\n";
      return 1;
    }
    renderer.draw(document);
    //! [bind_frame]
    if (options.pngFrames.contains(static_cast<int>(index))) {
      const std::filesystem::path path =
          std::filesystem::path(options.outDir) / ("frame_" + std::to_string(index) + ".png");
      const RendererBitmap snapshot = renderer.takeSnapshot();
      if (snapshot.empty() || !donner::svg::RendererImageIO::writeRgbaPixelsToPngFile(
                                  path.string().c_str(), snapshot.pixels, snapshot.dimensions.x,
                                  snapshot.dimensions.y, snapshot.rowBytes / 4)) {
        std::cerr << "Could not write " << donner::EscapeTerminalText(path.string()) << "\n";
        return 1;
      }
      std::cout << "Wrote " << path.string() << "\n";
    }
  }
  for (const int requested : options.pngFrames) {
    if (static_cast<std::size_t>(requested) >= clip.frames.size()) {
      std::cerr << "The clip has no frame " << requested << "\n";
      return 1;
    }
  }
  std::cout << "Rendered " << clip.frames.size() << " frames of "
            << clip.frames.front().dimensions.x << "x" << clip.frames.front().dimensions.y << "\n";
  return 0;
}

#ifdef DONNER_EXAMPLE_VIDEO_WINDOW
constexpr int kWindowWidth = 800;
constexpr int kWindowHeight = 480;
constexpr int kMaxOneFrameAttempts = 32;

//! [host_texture_pool]
/// Textures the host owns for video frames. Each frame is written into a free texture on the
/// device's queue, lent to Donner, and taken back through its lease once Donner stops sampling it.
class HostTexturePool {
public:
  HostTexturePool(donner::geode::GeodeDevice& device, donner::Vector2i size)
      : device_(device), size_(size) {}

  /// Uploads \p frame into a host texture and wraps it for `setRenderTarget`.
  std::optional<donner::svg::RendererImage> lend(const RendererBitmap& frame) {
    reclaimRetired();
    donner::gpu::Texture texture = takeFreeTexture();
    if (!texture.isValid() || !upload(texture, frame)) {
      return std::nullopt;
    }
    donner::geode::HostTextureFrame wrapped =
        donner::geode::WrapHostTexture(device_, std::move(texture), size_);
    lent_.push_back(std::move(wrapped.lease));
    return std::move(wrapped.frame);
  }

private:
  void reclaimRetired() {
    std::erase_if(lent_, [this](const std::shared_ptr<donner::geode::HostTextureLease>& lease) {
      if (!lease->retired()) {
        return false;
      }
      if (donner::gpu::Texture texture = lease->reclaimTexture(); texture.isValid()) {
        free_.push_back(std::move(texture));
      }
      return true;
    });
  }

  donner::gpu::Texture takeFreeTexture() {
    if (!free_.empty()) {
      donner::gpu::Texture texture = std::move(free_.back());
      free_.pop_back();
      return texture;
    }
    donner::gpu::Result<donner::gpu::Texture> created =
        device_.runtimeDevice().createTexture(donner::gpu::TextureDescriptor{
            "svg_video frame",
            donner::gpu::Extent2d{static_cast<std::uint32_t>(size_.x),
                                  static_cast<std::uint32_t>(size_.y)},
            donner::gpu::TextureFormat::RGBA8Unorm,
            donner::gpu::TextureUsage::Sampled | donner::gpu::TextureUsage::CopyDst});
    return created.hasError() ? donner::gpu::Texture() : std::move(created).result();
  }

  bool upload(donner::gpu::Texture& texture, const RendererBitmap& frame) {
    // Texture rows start on 256-byte boundaries.
    const std::uint32_t rowBytes = static_cast<std::uint32_t>(size_.x) * 4u;
    const std::uint32_t bytesPerRow = (rowBytes + 255u) / 256u * 256u;
    staging_.assign(static_cast<std::size_t>(bytesPerRow) * size_.y, 0);
    for (int row = 0; row < size_.y; ++row) {
      std::copy_n(frame.pixels.begin() + row * frame.rowBytes, rowBytes,
                  staging_.begin() + static_cast<std::ptrdiff_t>(row) * bytesPerRow);
    }
    return !device_.runtimeDevice()
                .writeTexture(texture, staging_,
                              donner::gpu::TexelCopyBufferLayout{
                                  .bytesPerRow = bytesPerRow,
                                  .rowsPerImage = static_cast<std::uint32_t>(size_.y)},
                              donner::gpu::Extent2d{static_cast<std::uint32_t>(size_.x),
                                                    static_cast<std::uint32_t>(size_.y)})
                .hasError();
  }

  donner::geode::GeodeDevice& device_;
  donner::Vector2i size_;
  std::vector<std::shared_ptr<donner::geode::HostTextureLease>> lent_;
  std::vector<donner::gpu::Texture> free_;
  std::vector<std::uint8_t> staging_;
};
//! [host_texture_pool]

/// Window, surface and Geode context of the windowed player.
struct WindowSession {
  GLFWwindow* window = nullptr;
  donner::example::NativeEmbedSurface native;
  std::shared_ptr<donner::geode::GeodeDevice> context;
  donner::gpu::Surface surface;
  donner::gpu::SurfaceConfiguration config;

  bool open() {
    if (!glfwInit()) {
      return false;
    }
    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    glfwWindowHint(GLFW_RESIZABLE, GLFW_FALSE);
    window = glfwCreateWindow(kWindowWidth, kWindowHeight, "Donner SVG Video", nullptr, nullptr);
    if (window == nullptr) {
      glfwTerminate();
      return false;
    }
    native = donner::example::PrepareNativeEmbedSurface(window);
    if (native.root == nullptr) {
      return false;
    }
    context = std::shared_ptr<donner::geode::GeodeDevice>(
        donner::geode::GeodeDevice::CreateOverSelectedRoot(native.root, native.format));
    if (context == nullptr) {
      return false;
    }
    donner::gpu::Device& device = context->runtimeDevice();
    donner::gpu::SurfaceDescriptor descriptor;
    descriptor.label = "SvgVideoSurface";
    descriptor.native = native.native;
    donner::gpu::Result<donner::gpu::Surface> created = device.createSurface(descriptor);
    if (created.hasError()) {
      return false;
    }
    surface = std::move(created).result();
    donner::gpu::Result<donner::gpu::SurfaceCapabilities> capabilities =
        device.surfaceCapabilities(surface);
    if (capabilities.hasError() || capabilities.result().presentModes.empty() ||
        capabilities.result().alphaModes.empty() ||
        std::find(capabilities.result().formats.begin(), capabilities.result().formats.end(),
                  native.format) == capabilities.result().formats.end()) {
      return false;
    }
    config.format = native.format;
    config.usage = donner::gpu::TextureUsage::RenderAttachment;
    config.size = {kWindowWidth, kWindowHeight};
    config.presentMode = capabilities.result().presentModes.front();
    config.alphaMode = capabilities.result().alphaModes.front();
    return !device.configureSurface(surface, config).hasError();
  }

  /// Draws \p document into the next window frame. @return 1 presented, 0 skipped, -1 failed.
  int present(donner::svg::RendererGeode& renderer, donner::svg::SVGDocument& document) {
    donner::gpu::Device& device = context->runtimeDevice();
    donner::gpu::Result<donner::gpu::SurfaceTexture> acquired =
        device.acquireCurrentTexture(surface);
    if (acquired.hasError()) {
      return -1;
    }
    donner::gpu::SurfaceTexture frame = std::move(acquired).result();
    if (frame.status != donner::gpu::SurfaceStatus::Success || !frame.texture.isValid()) {
      return skipUnavailable(device, frame);
    }
    renderer.setTargetTexture(frame.texture);
    renderer.draw(document);
    renderer.clearTargetTexture();
    donner::gpu::Result<donner::gpu::SurfaceStatus> presented = device.presentSurface(surface);
    if (presented.hasError() || presented.result() == donner::gpu::SurfaceStatus::Lost ||
        presented.result() == donner::gpu::SurfaceStatus::DeviceLost) {
      return -1;
    }
    return presented.result() == donner::gpu::SurfaceStatus::Success ? 1 : 0;
  }

  /// Gives back a frame the surface could not supply. @return 0 to try again, -1 failed.
  int skipUnavailable(donner::gpu::Device& device, const donner::gpu::SurfaceTexture& frame) {
    if (frame.texture.isValid()) {
      (void)device.abandonCurrentTexture(surface);
    }
    if (frame.status == donner::gpu::SurfaceStatus::Outdated) {
      return device.configureSurface(surface, config).hasError() ? -1 : 0;
    }
    return frame.status == donner::gpu::SurfaceStatus::Timeout ? 0 : -1;
  }

  int close(int code) {
    if (surface.isValid() && context != nullptr &&
        context->runtimeDevice().destroySurface(std::move(surface)).hasError()) {
      code = 1;
    }
    context.reset();
    native.root.reset();
    if (window == nullptr) {
      return code;
    }
    if (donner::example::RetireNativeEmbedSurface(native, window)) {
      glfwDestroyWindow(window);
      glfwTerminate();
    } else {
      code = 1;
    }
    return code;
  }
};

/// Binds the clip frame due at \p seconds of playback, unless it is already bound.
/// @return False if the frame could not be uploaded or bound.
bool BindDueFrame(HostTexturePool& pool, donner::svg::SVGForeignObjectElement& video,
                  const Clip& clip, double seconds, std::size_t& bound) {
  //! [lend_frame]
  const auto index =
      static_cast<std::size_t>(std::floor(seconds * clip.framesPerSecond)) % clip.frames.size();
  if (index == bound) {
    return true;
  }
  std::optional<donner::svg::RendererImage> frame = pool.lend(clip.frames[index]);
  if (!frame || !video.setRenderTarget(std::move(*frame))) {
    return false;
  }
  bound = index;
  return true;
  //! [lend_frame]
}

int RunWindow(donner::svg::SVGDocument& document, const Clip& clip, const Options& options) {
  std::optional<donner::svg::SVGForeignObjectElement> video = VideoElement(document);
  if (!video) {
    return 1;
  }
  WindowSession session;
  if (!session.open()) {
    std::cerr << "Could not open a window with a Geode surface\n";
    return session.close(1);
  }
  document.setCanvasSize(kWindowWidth, kWindowHeight);
  int code = 0;
  {
    donner::svg::RendererGeode renderer(session.context);
    HostTexturePool pool(*session.context, clip.frames.front().dimensions);
    std::size_t bound = clip.frames.size();
    int attempts = 0;
    const double start = glfwGetTime();
    while (!glfwWindowShouldClose(session.window)) {
      glfwPollEvents();
      if (!BindDueFrame(pool, *video, clip, glfwGetTime() - start, bound)) {
        code = 1;
        break;
      }
      const int presented = session.present(renderer, document);
      if (presented < 0) {
        code = 1;
        break;
      }
      if (options.oneFrame && presented == 1) {
        std::cout << "SVG_VIDEO_PRESENTED=1\n";
        break;
      }
      if (options.oneFrame && ++attempts > kMaxOneFrameAttempts) {
        code = 1;
        break;
      }
    }
    // Drop the binding before the renderer and device go, so every lease retires.
    video->clearRenderTarget();
  }
  return session.close(code);
}
#endif

}  // namespace

int main(int argc, char* argv[]) {
  if (const char* workingDirectory = std::getenv("BUILD_WORKING_DIRECTORY")) {
    std::filesystem::current_path(workingDirectory);
  }
  if (argc == 2 && std::string_view(argv[1]) == "--notice") {
    const std::span<const unsigned char> notice = donner::embedded::kSvgVideoNotice;
    std::cout.write(reinterpret_cast<const char*>(notice.data()),
                    static_cast<std::streamsize>(notice.size()));
    return 0;
  }
  std::optional<Options> options = ParseOptions(argc, argv);
  if (!options) {
    std::cerr << "USAGE: svg_video [--png-frames=N,M] [--out-dir=DIR] [--window [--one-frame]] "
                 "<player.svg> <clip.ivf>\n"
                 "       svg_video --notice\n";
    return 1;
  }

  //! [load_player]
  std::optional<donner::svg::SVGDocument> document = LoadPlayer(options->playerPath);
  std::optional<std::string> clipBytes = ReadFile(options->clipPath, kMaxClipBytes);
  if (!document || !clipBytes) {
    return 1;
  }
  std::optional<Clip> clip = DecodeClip(*clipBytes);
  if (!clip) {
    return 1;
  }
  //! [load_player]

  if (options->window) {
#ifdef DONNER_EXAMPLE_VIDEO_WINDOW
    return RunWindow(*document, *clip, *options);
#else
    std::cerr << "--window needs a build with --config=geode\n";
    return 1;
#endif
  }
  return RunHeadless(*document, *clip, *options);
}
