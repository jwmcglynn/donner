#include "donner/editor/SessionSvgRecording.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <span>
#include <unordered_map>
#include <utility>

#include "donner/base/xml/XMLDocument.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/XMLParser.h"
#include "donner/base/xml/XMLWriter.h"
#include "donner/editor/ShapeClipboardCommands.h"
#include "donner/editor/TextToOutlines.h"
#include "donner/svg/SVGGraphicsElement.h"

namespace donner::editor {
namespace {

Box2d Intersect(const Box2d& first, const Box2d& second) {
  const Box2d result(Vector2d(std::max(first.topLeft.x, second.topLeft.x),
                              std::max(first.topLeft.y, second.topLeft.y)),
                     Vector2d(std::min(first.bottomRight.x, second.bottomRight.x),
                              std::min(first.bottomRight.y, second.bottomRight.y)));
  if (!(result.width() > 0.0 && result.height() > 0.0)) {
    return {};
  }
  return result;
}

using Node = xml::XMLNode;
bool IsAnimationElement(const Node& node) {
  constexpr std::array<std::string_view, 5> kAnimations{"animate", "animateMotion",
                                                        "animateTransform", "animateColor", "set"};
  return std::ranges::find(kAnimations, std::string_view(node.tagName().name)) != kAnimations.end();
}

using ByOffset = std::unordered_map<std::size_t, Node>;

void IndexRecordingTree(Node node, ByOffset& nodes) {
  if (const auto start = node.sourceStartOffset(); start && start->offset) {
    nodes.emplace(*start->offset, node);
  }
  for (auto child = node.firstChild(); child;) {
    auto next = child->nextSibling();
    if (child->type() == Node::Type::Element) {
      if (IsAnimationElement(*child)) {
        child->remove();
      } else {
        IndexRecordingTree(*child, nodes);
      }
    }
    child = next;
  }
}

struct CaptureElement {
  svg::SVGElement live;
  Node output;
  std::optional<RcString> style;
  std::optional<RcString> path;
};
using Elements = std::unordered_map<Entity, CaptureElement>;

struct CaptureStyles {
  std::vector<Node> sheets;
  std::vector<RecordingTextOutline> outlines;
};

void BindCaptureElement(xml::XMLDocument& doc, const svg::SVGElement& element,
                        const ByOffset& nodes, Elements& elements, CaptureStyles& styles) {
  const auto xml = Node::TryCast(element.entityHandle());
  const auto start = xml ? xml->sourceStartOffset() : std::nullopt;
  if (!start || !start->offset) {
    return;
  }
  auto it = nodes.find(*start->offset);
  if (it == nodes.end()) {
    return;
  }
  Node output = it->second;
  if (element.isa<svg::SVGTextElement>()) {
    if (auto outlines = makeRecordingTextGroup(doc, output, element.cast<svg::SVGTextElement>())) {
      output.parentElement()->replaceChild(*outlines, output);
      output = *outlines;
      styles.outlines.push_back({element, output});
    }
  } else if (output.tagName().name == "style") {
    styles.sheets.push_back(output);
  }
  elements.emplace(element.entity(), CaptureElement{element, output, output.getAttribute("style"),
                                                    output.getAttribute("d")});
}

void BindCaptureTree(xml::XMLDocument& doc, const svg::SVGElement& element, const ByOffset& nodes,
                     Elements& elements, CaptureStyles& styles) {
  BindCaptureElement(doc, element, nodes, elements, styles);
  for (auto child = element.firstChild(); child; child = child->nextSibling()) {
    BindCaptureTree(doc, *child, nodes, elements, styles);
  }
}

void RestoreAttribute(Node node, const char* attr, const std::optional<RcString>& value) {
  if (value) {
    node.setAttribute(attr, *value);
  } else {
    node.removeAttribute(attr);
  }
}

std::optional<Node> FindArtworkRoot(const xml::XMLDocument& document) {
  for (auto node = document.root().firstChild(); node; node = node->nextSibling()) {
    if (node->type() == Node::Type::Element && node->tagName().name == "svg") {
      return node;
    }
  }
  return std::nullopt;
}

RcString ResolveLivePath(const SelectionChromeSnapshot::LivePathPreview* livePath,
                         std::span<const PresentationPose> poses) {
  if (livePath == nullptr) {
    return {};
  }
  const auto pose = std::ranges::find(poses, livePath->entity, &PresentationPose::entity);
  if (pose == poses.end() || pose->documentFromElement.determinant() == 0.0) {
    return {};
  }
  return livePath->pathDoc.transformed(pose->documentFromElement.inverse()).toSVGPathData();
}

std::string FrameContents(const SessionSvgRecording::Sample& sample) {
  if (!sample.artwork) {
    return {};
  }
  std::string contents = sample.chrome + sample.controls;
  return contents;
}

std::string FrameVisibility(std::size_t index, std::size_t count, double start, double end,
                            SessionSvgRecording::Time duration) {
  if (index == 0) {
    return std::format(
        "<animate attributeName=\"visibility\" calcMode=\"discrete\" dur=\"{}ms\" "
        "repeatCount=\"indefinite\" keyTimes=\"0;{:.12f}\" values=\"visible;hidden\"/>",
        duration.count(), end);
  }
  if (index + 1 == count) {
    return std::format(
        "<animate attributeName=\"visibility\" calcMode=\"discrete\" dur=\"{}ms\" "
        "repeatCount=\"indefinite\" keyTimes=\"0;{:.12f}\" values=\"hidden;visible\"/>",
        duration.count(), start);
  }
  return std::format(
      "<animate attributeName=\"visibility\" calcMode=\"discrete\" dur=\"{}ms\" "
      "repeatCount=\"indefinite\" keyTimes=\"0;{:.12f};{:.12f}\" "
      "values=\"hidden;visible;hidden\"/>",
      duration.count(), start, end);
}

}  // namespace

struct SessionArtworkCapture::State {
  svg::SVGDocumentHandle document;
  std::uint64_t sourceVersion;
  std::uint64_t geometryRevision;
  std::uint64_t fontRevision;
  xml::XMLDocument copy;
  Node root;
  Elements elements;

  bool matches(const svg::SVGDocument& svg, const Box2d& layoutBounds,
               std::uint64_t revision) const {
    return document == svg.handle() && sourceVersion == svg.sourceVersion() &&
           geometryRevision == revision && fontRevision == svg.fontResourceRevision() &&
           bounds == layoutBounds;
  }
  void applyPoses(std::span<const PresentationPose> poses) {
    for (const auto& pose : poses) {
      const auto it = elements.find(pose.entity);
      if (it == elements.end() || !it->second.live.isa<svg::SVGGraphicsElement>()) {
        continue;
      }
      const auto local =
          it->second.live.cast<svg::SVGGraphicsElement>().localTransformForDocumentPose(
              pose.documentFromElement);
      if (!local) {
        continue;
      }
      const auto& m = local->data;
      it->second.output.setAttribute(
          "style",
          it->second.style.value_or(RcString()).str() +
              std::format(
                  ";transform-origin:0 0!important;transform:matrix({},{},{},{},{},{})!important",
                  m[0], m[1], m[2], m[3], m[4], m[5]));
    }
  }
  void restorePoses(std::span<const PresentationPose> poses) {
    for (const auto& pose : poses) {
      auto it = elements.find(pose.entity);
      if (it != elements.end()) {
        RestoreAttribute(it->second.output, "style", it->second.style);
      }
    }
  }
  Box2d bounds;
  static std::unique_ptr<State> build(const svg::SVGDocument& document, const Box2d& bounds,
                                      std::uint64_t geometryRevision) {
    const xml::XMLDocument authored = document.xmlDocument();
    if (authored.sourceDiagnostic()) {
      return {};
    }
    auto parsed = xml::XMLParser::Parse(
        authored.source(),
        xml::XMLParser::SourceOptions(authored).value_or(xml::XMLParser::Options()));
    if (parsed.hasError()) {
      return {};
    }
    auto root = FindArtworkRoot(parsed.result());
    if (!root) {
      return {};
    }
    auto state = std::make_unique<State>(State{document.handle(),
                                               document.sourceVersion(),
                                               geometryRevision,
                                               document.fontResourceRevision(),
                                               std::move(parsed).result(),
                                               *root,
                                               {},
                                               bounds});
    ByOffset byOffset;
    IndexRecordingTree(*root, byOffset);
    CaptureStyles styles;
    BindCaptureTree(state->copy, document.svgElement(), byOffset, state->elements, styles);
    PreserveRecordingTextSelectors(*root, styles.outlines, styles.sheets);
    return state;
  }
};

SessionArtworkCapture::SessionArtworkCapture() = default;
SessionArtworkCapture::~SessionArtworkCapture() = default;
void SessionArtworkCapture::clear() {
  state_.reset();
}

std::string SessionArtworkCapture::capture(const svg::SVGDocument& document, const Box2d& bounds,
                                           std::span<const PresentationPose> poses,
                                           const SelectionChromeSnapshot::LivePathPreview* livePath,
                                           std::uint64_t geometryRevision) {
  if (!state_ || !state_->matches(document, bounds, geometryRevision)) {
    state_ = State::build(document, bounds, geometryRevision);
    if (!state_) {
      return {};
    }
  }
  state_->applyPoses(poses);
  const RcString path = ResolveLivePath(livePath, poses);
  auto pen = livePath ? state_->elements.find(livePath->entity) : state_->elements.end();
  if (!path.empty() && pen != state_->elements.end()) {
    pen->second.output.setAttribute("d", path);
  }
  Node artwork = state_->root;
  artwork.setAttribute("viewBox", std::format("{} {} {} {}", bounds.topLeft.x, bounds.topLeft.y,
                                              bounds.width(), bounds.height()));
  artwork.setAttribute("width", std::format("{}", bounds.width()));
  artwork.setAttribute("height", std::format("{}", bounds.height()));
  artwork.setAttribute("preserveAspectRatio", "none");
  if (artwork.tagName().namespacePrefix.empty() && !artwork.getAttribute("xmlns")) {
    artwork.setAttribute("xmlns", "http://www.w3.org/2000/svg");
  }
  auto written = xml::WriteXmlNode(artwork);
  std::string result = written.has_value() ? std::move(written).value() : std::string();
  state_->restorePoses(poses);
  if (pen != state_->elements.end()) {
    RestoreAttribute(pen->second.output, "d", pen->second.path);
  }
  return result;
}

std::string SerializeSessionArtwork(const svg::SVGDocument& document, const Box2d& bounds,
                                    std::span<const PresentationPose> poses,
                                    const SelectionChromeSnapshot::LivePathPreview* livePath) {
  return SessionArtworkCapture().capture(document, bounds, poses, livePath, 0);
}

Box2d SessionSvgRecording::CaptureRegion(const ViewportState& viewport,
                                         const std::optional<Box2d>& recordingRegion) {
  const Box2d pane(viewport.paneOrigin, viewport.paneOrigin + viewport.paneSize);
  const Box2d image = viewport.imageScreenRect();
  if (!std::isfinite(image.topLeft.x) || !std::isfinite(image.topLeft.y) ||
      !std::isfinite(image.bottomRight.x) || !std::isfinite(image.bottomRight.y)) {
    return {};
  }
  const Box2d visible = Intersect(pane, image);
  return recordingRegion ? Intersect(visible, *recordingRegion) : visible;
}

bool SessionSvgRecording::appendFrame(Time time, Sample sample) {
  if (empty() ? !sample.artwork : time <= cameras_.back().time) {
    return true;
  }
  const bool newAsset = sample.artwork && sample.artwork != lastArtwork_;
  const std::size_t assetIndex =
      assets_.size() - static_cast<std::size_t>(!newAsset && sample.artwork);
  std::string contents = FrameContents(sample);
  SessionCameraSample camera{time, sample.region, sample.artworkScreenRect,
                             sample.artwork ? std::optional<std::size_t>(assetIndex) : std::nullopt,
                             sample.checkerboard};
  if (sample.pointer) {
    camera.cursor = SessionCursorSample{sample.pointer->asset,
                                        sample.pointer->position - sample.pointer->hotspot};
  }
  if (!storeFrame({time, sample.region, std::move(contents)},
                  newAsset ? std::move(sample.artwork) : nullptr)) {
    return false;
  }
  cameras_.push_back(camera);
  return true;
}

bool SessionSvgRecording::storeFrame(Frame frame, std::shared_ptr<const std::string> newArtwork) {
  const std::size_t assetBytes = newArtwork ? newArtwork->size() : 0;
  if (assetBytes + frame.contents.size() > kFrameBudget - frameBytes_) {
    return false;
  }
  if (newArtwork) {
    assets_.push_back({frame.time, *newArtwork});
    lastArtwork_ = std::move(newArtwork);
  }
  if (empty()) {
    region_ = frame.region;
  }
  frameBytes_ += assetBytes;
  if (!frames_.empty() && frames_.back().region == frame.region &&
      frames_.back().contents == frame.contents) {
    return true;
  }
  frameBytes_ += frame.contents.size();
  frames_.push_back(std::move(frame));
  return true;
}

std::string SessionSvgRecording::toSvg(Time end) const {
  if (empty()) {
    return {};
  }
  const Time first = frames_.front().time;
  const Time duration = std::max(end, cameras_.back().time + Time(1)) - first;
  const Box2d& bounds = *region_;
  std::string svg;
  svg.reserve(frameBytes_ + 256 * frames_.size());
  svg += std::format(
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"{}\" height=\"{}\" "
      "viewBox=\"0 0 {} {}\" overflow=\"hidden\">\n"
      "<title>Donner editor session</title>\n<defs>\n",
      std::ceil(bounds.width()), std::ceil(bounds.height()), bounds.width(), bounds.height());
  svg += uiDefinitions_;
  svg += "</defs>\n";
  svg += AnimateSessionShapes(assets_, cameras_, bounds, first, duration);

  const auto fraction = [&](Time time) {
    return static_cast<double>((time - first).count()) / static_cast<double>(duration.count());
  };
  for (std::size_t i = 0; i < frames_.size(); ++i) {
    const Frame& frame = frames_[i];
    if (frame.contents.empty()) {
      continue;
    }
    const Vector2d offset = frame.region.topLeft - bounds.topLeft;
    svg += i == 0 ? "<g visibility=\"visible\">\n" : "<g visibility=\"hidden\">\n";
    if (frames_.size() > 1) {
      svg +=
          FrameVisibility(i, frames_.size(), fraction(frame.time),
                          i + 1 < frames_.size() ? fraction(frames_[i + 1].time) : 1.0, duration);
    }
    svg += std::format(
        "<svg x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\" overflow=\"hidden\">"
        "<g transform=\"translate({} {})\">{}</g></svg></g>\n",
        offset.x, offset.y, frame.region.width(), frame.region.height(), -frame.region.topLeft.x,
        -frame.region.topLeft.y, frame.contents);
  }
  svg += AnimateSessionPointers(cameras_, bounds, first, duration);
  svg += "</svg>\n";
  return svg;
}

}  // namespace donner::editor
