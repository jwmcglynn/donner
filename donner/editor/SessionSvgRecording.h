#pragma once
/// @file

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/Box.h"
#include "donner/editor/OverlayRenderer.h"
#include "donner/editor/PresentationPose.h"
#include "donner/editor/SessionShapeTimeline.h"
#include "donner/editor/ViewportState.h"
#include "donner/svg/SVGDocument.h"

namespace donner::editor {

/// Recording-owned copy of the artwork. Pure pose and pointer samples reuse the parsed tree.
class SessionArtworkCapture {
public:
  SessionArtworkCapture();
  ~SessionArtworkCapture();
  void clear();
  std::string capture(const svg::SVGDocument& document, const Box2d& bounds,
                      std::span<const PresentationPose> poses,
                      const SelectionChromeSnapshot::LivePathPreview* livePath,
                      std::uint64_t geometryRevision);

private:
  struct State;
  std::unique_ptr<State> state_;
};

/// Serialize the artwork for an edit-mode frame, including transient poses and pen geometry.
/// The returned SVG is its own resource so document-local styles and IDs retain their scope.
/// @param document Source document held under a write-access scope (layout lookups may cache).
/// @param bounds The document-space rectangle shown by the editor.
/// @param poses Absolute element poses from the presented frame.
/// @param livePath Temporary pen geometry in document coordinates, if the frame displays it.
/// @return Standalone SVG artwork.
std::string SerializeSessionArtwork(const svg::SVGDocument& document, const Box2d& bounds,
                                    std::span<const PresentationPose> poses,
                                    const SelectionChromeSnapshot::LivePathPreview* livePath);

/// Write vector canvas tool artwork as a reusable definition in the recording.
/// @param id Generated symbol ID in the recording document.
/// @param source Self-contained SVG artwork.
/// @return SVG definition that can be drawn with a `use` element scaled to the desired size.
std::string MakeSessionSvgAsset(std::string_view id, std::string_view source);

/// Collects vector samples of the editor canvas for a self-contained, looping SVG.
class SessionSvgRecording {
public:
  using Time = std::chrono::milliseconds;       //!< Time since the user started recording.
  static constexpr Time kFrameInterval{67};     //!< Target capture interval, approximately 15 fps.
  static constexpr Time kDurationLimit{30000};  //!< Maximum recording duration.
  static constexpr std::size_t kFrameBudget = 32 * 1024 * 1024;  //!< Maximum retained frame bytes.

  /// Pointer position in the editor window, with a visual cue for a pressed button.
  struct Pointer {
    Vector2d position;
    Vector2d hotspot;
    std::string asset;

    /// Compare positions and button state for frame deduplication.
    bool operator==(const Pointer&) const = default;
  };

  /// One frame's artwork, selection overlays, controls, and pointer.
  struct Sample {
    Box2d region;             //!< Intersection of the document, pane, and initial capture region.
    Box2d artworkScreenRect;  //!< Screen position of the entire artwork before clipping.
    std::shared_ptr<const std::string> artwork;  //!< Serialized SVG, shared by unchanged frames.
    std::string chrome;    //!< SVG markup for selection chrome, in screen coordinates.
    std::string controls;  //!< SVG markup for on-canvas controls, in screen coordinates.
    std::optional<Pointer> pointer;
    bool checkerboard = false;
  };

  /// Intersect the on-screen SVG bounds with the render pane and initial recording region.
  /// @param viewport Viewport used to present the current frame.
  /// @param recordingRegion Initial recording region, if established.
  /// @return An empty rectangle if no part of the artwork is visible.
  static Box2d CaptureRegion(const ViewportState& viewport,
                             const std::optional<Box2d>& recordingRegion);

  /// Set reusable SVG definitions, such as the toolbar tool icons.
  /// @param definitions SVG markup inside the recording's definitions.
  void setUiDefinitions(std::string definitions) { uiDefinitions_ = std::move(definitions); }

  /// Append the geometry of a newly observed native cursor.
  void appendUiDefinition(std::string definition) { uiDefinitions_ += definition; }

  /// Add a vector frame, or an empty frame if the artwork moved out of view.
  /// @param time Time when the frame was drawn.
  /// @param sample Owning vector frame data.
  /// @return False if the recording reached its storage budget.
  bool appendFrame(Time time, Sample sample);

  /// First captured region. It fixes the output SVG's coordinate space.
  [[nodiscard]] std::optional<Box2d> region() const { return region_; }

  /// Whether there is a frame available to export.
  [[nodiscard]] bool empty() const { return frames_.empty(); }

  /// Serialize the recording. Static viewers display the first frame.
  /// @param end Time when recording stopped.
  /// @return SVG text, or an empty string if no frame was captured.
  [[nodiscard]] std::string toSvg(Time end) const;

private:
  struct Frame {
    Time time;
    Box2d region;
    std::string contents;
  };

  bool storeFrame(Frame frame, std::shared_ptr<const std::string> newArtwork);

  std::optional<Box2d> region_;
  std::vector<Frame> frames_;
  std::vector<SessionCameraSample> cameras_;
  std::vector<SessionArtworkRevision> assets_;
  std::string uiDefinitions_;
  std::size_t frameBytes_ = 0;
  std::shared_ptr<const std::string> lastArtwork_;
};

}  // namespace donner::editor
